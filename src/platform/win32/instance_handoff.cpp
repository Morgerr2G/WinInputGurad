#include "platform/win32/instance_handoff.h"
#include <objbase.h>
#include <algorithm>
#include <array>
#include <cstring>
#include <limits>

namespace yig::win32 {
namespace {
using Clock = std::chrono::steady_clock;
constexpr DWORD protocol_magic = 0x59494748; // YIGH
constexpr DWORD protocol_version = 2;
enum class CandidateControl : LONG { dormant, activation_started, quiescent, uncertain };
struct Wire {
    DWORD magic{}, version{}, bytes{}, parent_pid{}, session{}, elevated{}, target{}, paused{};
    ULONGLONG parent_created{};
    LONG candidate_pid{};
    DWORD candidate_error{};
    ULONGLONG candidate_created{};
    LONG activated{};
    LONG candidate_control{};
};
enum Event : std::size_t { ready, grant, active, commit, cancel, stopped, event_count };
constexpr std::array<const wchar_t*, event_count> event_names{
    L"Ready", L"Grant", L"Active", L"Commit", L"Cancel", L"Stopped"};

DWORD milliseconds(std::chrono::milliseconds value) {
    return static_cast<DWORD>(std::clamp<std::int64_t>(value.count(), 0, MAXDWORD - 1));
}
std::chrono::milliseconds remaining(Clock::time_point deadline) {
    return std::max(std::chrono::milliseconds(0),
        std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now()));
}
bool running(HANDLE process) { return WaitForSingleObject(process, 0) == WAIT_TIMEOUT; }
bool set(HANDLE event, std::wstring& error) {
    if (SetEvent(event)) return true;
    error = windows_error(L"发送交接通知", GetLastError()); return false;
}
class Channel {
public:
    ~Channel() { if (wire) UnmapViewOfFile(wire); }
    Channel() = default;
    Channel(const Channel&) = delete;
    Channel& operator=(const Channel&) = delete;
    bool initialize(std::wstring_view id, bool create, std::wstring& error) {
        if (!valid_handoff_id(id)) { error = L"交接通道标识无效。"; return false; }
        UserObjectSecurity security;
        if (create && !security.initialize(error)) return false;
        const auto prefix = L"Local\\YinputGuard.Handoff." + std::wstring(id) + L".";
        if (create) {
            mapping.reset(CreateFileMappingW(INVALID_HANDLE_VALUE, security.attributes(), PAGE_READWRITE,
                                             0, sizeof(Wire), (prefix + L"State").c_str()));
            const DWORD code = GetLastError();
            if (!mapping || code == ERROR_ALREADY_EXISTS) {
                error = windows_error(L"创建独立交接通道", code); return false;
            }
        } else {
            mapping.reset(OpenFileMappingW(FILE_MAP_READ | FILE_MAP_WRITE, FALSE, (prefix + L"State").c_str()));
            if (!mapping) { error = windows_error(L"打开本次交接通道", GetLastError()); return false; }
        }
        wire = static_cast<Wire*>(MapViewOfFile(mapping.get(), FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, sizeof(Wire)));
        if (!wire) { error = windows_error(L"映射本次交接状态", GetLastError()); return false; }
        for (std::size_t i = 0; i < event_count; ++i) {
            if (create) {
                events[i].reset(CreateEventW(security.attributes(), TRUE, FALSE, (prefix + event_names[i]).c_str()));
                const DWORD code = GetLastError();
                if (!events[i] || code == ERROR_ALREADY_EXISTS) {
                    error = windows_error(L"创建独立交接事件", code); return false;
                }
            } else {
                events[i].reset(OpenEventW(SYNCHRONIZE | EVENT_MODIFY_STATE, FALSE, (prefix + event_names[i]).c_str()));
                if (!events[i]) { error = windows_error(L"打开本次交接事件", GetLastError()); return false; }
            }
        }
        return true;
    }
    HANDLE event(Event index) const { return events[index].get(); }
    Wire* wire{};
private:
    UniqueHandle mapping;
    std::array<UniqueHandle, event_count> events;
};
std::wstring new_id(std::wstring& error) {
    GUID guid{};
    const HRESULT result = CoCreateGuid(&guid);
    if (FAILED(result)) { error = windows_error(L"生成随机交接标识", static_cast<DWORD>(result)); return {}; }
    wchar_t buffer[40]{};
    if (StringFromGUID2(guid, buffer, 40) != 39) { error = L"生成交接标识失败。"; return {}; }
    return std::wstring(buffer + 1, 36);
}
bool privilege_matches(const ProcessIdentity& identity, bool elevated) {
    return identity.elevated == elevated && identity.integrity >= SECURITY_MANDATORY_MEDIUM_RID &&
        (elevated || identity.integrity < SECURITY_MANDATORY_HIGH_RID);
}
bool activate(const ControlCallbacks& callbacks, const RuntimeSnapshot& snapshot, std::wstring& error) {
    try { return callbacks.activate(snapshot, error); }
    catch (...) { error = L"初始化控制功能时发生异常。"; return false; }
}
bool freeze(const ControlCallbacks& callbacks, std::wstring& error) {
    try { callbacks.freeze(); return true; }
    catch (...) { error = L"停止控制功能时发生异常，无法确认后台操作已停止。"; return false; }
}
bool ready_to_release(const ControlCallbacks& callbacks, std::wstring& error) {
    if (!callbacks.ready_to_release) return true;
    std::wstring detail;
    try {
        if (callbacks.ready_to_release(detail)) return true;
    } catch (...) { detail = L"检查远端操作是否结束时发生异常。"; }
    if (!error.empty()) error += L" ";
    error += detail.empty() ? L"尚不能确认全部远端操作已经结束；保持暂停并保留控制权。" : detail;
    return false;
}
std::wstring candidate_error(const Channel& channel, std::wstring_view fallback) {
    const DWORD code = channel.wire->candidate_error;
    return code ? windows_error(L"候选实例初始化", code) : std::wstring(fallback);
}
bool valid_snapshot(const RuntimeSnapshot& snapshot) {
    return !snapshot.target || *snapshot.target == Mode::english || *snapshot.target == Mode::chinese;
}
}

HandoffResult perform_handoff(bool elevated, const RuntimeSnapshot& snapshot, InstanceLease& lease,
                              const ControlCallbacks& callbacks, const CandidateLauncher& launch,
                              const HandoffTimeouts& timeouts) {
    HandoffResult result;
    if (!lease.owns_control()) {
        result.status = HandoffStatus::paused_error;
        result.error = L"当前实例没有控制权，不能切换权限。"; return result;
    }
    if (!callbacks.freeze || !callbacks.activate || !launch || !valid_snapshot(snapshot)) {
        result.error = L"交接回调或运行状态无效。"; return result;
    }
    const auto identity = current_identity(result.error);
    if (!identity) return result;
    Channel channel;
    const auto id = new_id(result.error);
    if (id.empty() || !channel.initialize(id, true, result.error)) return result;
    *channel.wire = Wire{protocol_magic, protocol_version, sizeof(Wire), GetCurrentProcessId(),
        identity->session, elevated ? 1u : 0u,
        snapshot.target ? (*snapshot.target == Mode::chinese ? 2u : 1u) : 0u,
        snapshot.paused ? 1u : 0u, identity->created, 0, 0, 0, 0, 0};
    MemoryBarrier();
    CandidateLaunch launched;
    try { launched = launch(L"--handoff " + id); }
    catch (...) { result.error = L"启动候选实例时发生异常。"; return result; }
    UniqueHandle launched_process(launched.process);
    if (!launched.started) {
        SetEvent(channel.event(cancel));
        result.cancelled = launched.cancelled || launched.error == ERROR_CANCELLED;
        result.error = !launched.detail.empty() ? launched.detail :
            (result.cancelled ? L"已取消权限切换，原实例继续运行。" :
             windows_error(L"启动候选实例", launched.error ? launched.error : ERROR_GEN_FAILURE));
        return result;
    }
    // A candidate is dormant at this point. Ready alone grants no authority.
    const HANDLE ready_handles[]{channel.event(ready), channel.event(stopped), launched_process.get()};
    const DWORD ready_wait = WaitForMultipleObjects(launched_process ? 3u : 2u, ready_handles, FALSE, milliseconds(timeouts.ready));
    if (ready_wait != WAIT_OBJECT_0) {
        SetEvent(channel.event(cancel));
        result.error = ready_wait == WAIT_TIMEOUT ? L"候选实例准备超时，原实例继续运行。" :
            candidate_error(channel, L"候选实例在准备完成前退出，原实例继续运行。");
        return result;
    }
    MemoryBarrier();
    const DWORD candidate_pid = static_cast<DWORD>(InterlockedCompareExchange(&channel.wire->candidate_pid, 0, 0));
    UniqueHandle candidate(OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, candidate_pid));
    const auto candidate_identity = candidate ? process_identity(candidate.get(), result.error) : std::nullopt;
    if (!candidate || !candidate_identity || candidate_pid == GetCurrentProcessId() ||
        !same_user_session(*identity, *candidate_identity) || !same_executable(*identity, *candidate_identity) ||
        !privilege_matches(*candidate_identity, elevated) ||
        candidate_identity->created != channel.wire->candidate_created || !running(candidate.get()) ||
        (launched_process && GetProcessId(launched_process.get()) != candidate_pid)) {
        SetEvent(channel.event(cancel));
        result.error = L"候选实例身份、会话、程序路径或实际权限不符合要求；原实例继续运行。";
        return result;
    }
    if (!freeze(callbacks, result.error) || !ready_to_release(callbacks, result.error)) {
        SetEvent(channel.event(cancel));
        result.status = HandoffStatus::paused_error;
        return result;
    }
    const auto recover = [&]() -> HandoffResult {
        SetEvent(channel.event(cancel));
        std::wstring recovery_error;
        // The mutex excludes another local controller, but cannot prove a hook
        // inside a target process has returned. Candidate cleanup must also
        // acknowledge quiescence once activation was attempted.
        if (!lease.acquire(timeouts.rollback, recovery_error)) {
            result.status = HandoffStatus::paused_error;
            result.error += L" 无法确认候选实例已释放控制权；原实例保持暂停，请退出候选实例后重启。";
            return result;
        }
        const auto candidate_control = static_cast<CandidateControl>(
            InterlockedCompareExchange(&channel.wire->candidate_control, 0, 0));
        if (candidate_control != CandidateControl::dormant && candidate_control != CandidateControl::quiescent) {
            result.status = HandoffStatus::paused_error;
            result.error += L" 已重新取得互斥，但未确认候选实例的远端操作已经结束；原实例保持暂停。";
            return result;
        }
        if (!activate(callbacks, snapshot, recovery_error)) {
            freeze(callbacks, recovery_error);
            result.status = HandoffStatus::paused_error;
            result.error += L" 已重新取得控制权，但恢复控制功能失败：" + recovery_error;
            return result;
        }
        result.status = HandoffStatus::kept_original;
        result.error += L" 已恢复原实例。";
        return result;
    };
    if (!lease.release(result.error)) return recover();
    if (!set(channel.event(grant), result.error)) return recover();
    const HANDLE active_handles[]{channel.event(active), channel.event(stopped), candidate.get()};
    const DWORD active_wait = WaitForMultipleObjects(3, active_handles, FALSE, milliseconds(timeouts.transfer));
    if (active_wait != WAIT_OBJECT_0 ||
        InterlockedCompareExchange(&channel.wire->activated, 0, 0) != 1 || !running(candidate.get())) {
        result.error = active_wait == WAIT_TIMEOUT ? L"候选实例接管超时。" :
            candidate_error(channel, L"候选实例未能完成控制初始化。");
        return recover();
    }
    if (!set(channel.event(commit), result.error)) return recover();
    result.status = HandoffStatus::switched;
    result.error.clear();
    return result;
}

bool accept_handoff(std::wstring_view id, InstanceLease& lease, const ControlCallbacks& callbacks,
                    RuntimeSnapshot& restored, std::wstring& error, std::chrono::milliseconds timeout) {
    error.clear();
    if (!lease.valid() || lease.owns_control() || !callbacks.activate || !callbacks.freeze) {
        error = L"候选实例必须在启用控制功能之前进入交接。"; return false;
    }
    Channel channel;
    if (!channel.initialize(id, false, error)) return false;
    MemoryBarrier();
    // Copy header before trusting it. No executable, command, HWND, registry path,
    // or other arbitrary action is accepted through the channel.
    const Wire header = *channel.wire;
    const auto fail_dormant = [&](DWORD code, std::wstring_view message) {
        channel.wire->candidate_error = code;
        MemoryBarrier();
        SetEvent(channel.event(stopped));
        if (error.empty()) error = message;
        return false;
    };
    if (header.magic != protocol_magic || header.version != protocol_version || header.bytes != sizeof(Wire) ||
        header.elevated > 1 || header.target > 2 || header.paused > 1 ||
        header.parent_pid == 0 || header.parent_pid == GetCurrentProcessId()) {
        return fail_dormant(ERROR_INVALID_DATA, L"交接协议或运行状态无效。");
    }
    const auto identity = current_identity(error);
    UniqueHandle parent(OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, header.parent_pid));
    const auto parent_identity = parent ? process_identity(parent.get(), error) : std::nullopt;
    if (!identity || !parent_identity || !same_user_session(*identity, *parent_identity) ||
        !same_executable(*identity, *parent_identity) || header.session != identity->session ||
        header.parent_created != parent_identity->created || !running(parent.get()) ||
        !privilege_matches(*identity, header.elevated != 0)) {
        return fail_dormant(ERROR_ACCESS_DENIED, L"原实例身份或候选实例实际权限不符合要求。");
    }
    const auto deadline = Clock::now() + timeout;
    if (InterlockedCompareExchange(&channel.wire->candidate_pid, static_cast<LONG>(GetCurrentProcessId()), 0) != 0) {
        error = L"该交接通道已经有候选实例。"; return false;
    }
    channel.wire->candidate_created = identity->created;
    MemoryBarrier();
    if (!set(channel.event(ready), error)) return false;
    const HANDLE grant_handles[]{channel.event(cancel), parent.get(), channel.event(grant)};
    if (WaitForMultipleObjects(3, grant_handles, FALSE, milliseconds(remaining(deadline))) != WAIT_OBJECT_0 + 2) {
        return fail_dormant(ERROR_CANCELLED, L"原实例已取消交接或交接超时。");
    }
    const auto cancelled = [&] {
        return WaitForSingleObject(channel.event(cancel), 0) != WAIT_TIMEOUT || !running(parent.get());
    };
    bool acquired{};
    while (!cancelled() && Clock::now() < deadline) {
        if (lease.acquire(std::min(remaining(deadline), std::chrono::milliseconds(25)), error)) { acquired = true; break; }
    }
    if (!acquired) return fail_dormant(ERROR_TIMEOUT, L"未能取得原实例释放的控制权。");
    bool activation_attempted{};
    const auto stop_candidate = [&](DWORD code, std::wstring_view message) {
        channel.wire->candidate_error = code;
        if (activation_attempted) {
            if (!freeze(callbacks, error) || !ready_to_release(callbacks, error)) {
                // A remote hook can outlive this process. Retain the mutex now
                // and publish a sticky refusal so parent exit/crash recovery
                // cannot mistake an abandoned mutex for remote quiescence.
                InterlockedExchange(&channel.wire->candidate_control, static_cast<LONG>(CandidateControl::uncertain));
                return false;
            }
            InterlockedExchange(&channel.wire->candidate_control, static_cast<LONG>(CandidateControl::quiescent));
        }
        if (!lease.release(error)) return false;
        MemoryBarrier();
        SetEvent(channel.event(stopped));
        if (error.empty()) error = message;
        return false;
    };
    if (cancelled()) return stop_candidate(ERROR_CANCELLED, L"交接已取消。");
    restored.target = header.target == 0 ? std::nullopt :
        std::optional<Mode>{header.target == 2 ? Mode::chinese : Mode::english};
    restored.paused = header.paused != 0;
    activation_attempted = true;
    InterlockedExchange(&channel.wire->candidate_control, static_cast<LONG>(CandidateControl::activation_started));
    error.clear();
    if (!activate(callbacks, restored, error)) return stop_candidate(ERROR_GEN_FAILURE, L"候选实例无法初始化控制功能。");
    if (cancelled() || Clock::now() >= deadline) return stop_candidate(ERROR_CANCELLED, L"初始化完成时交接已经取消或超时。");
    InterlockedExchange(&channel.wire->activated, 1);
    if (!set(channel.event(active), error)) return stop_candidate(ERROR_GEN_FAILURE, L"无法确认候选实例已接管。");
    // Commit wins over parent exit: a committed parent may terminate immediately.
    const HANDLE commit_handles[]{channel.event(commit), channel.event(cancel), parent.get()};
    if (WaitForMultipleObjects(3, commit_handles, FALSE, milliseconds(remaining(deadline))) != WAIT_OBJECT_0) {
        return stop_candidate(ERROR_CANCELLED, L"原实例未提交交接，候选实例已停止控制。");
    }
    error.clear();
    return true;
}
}
