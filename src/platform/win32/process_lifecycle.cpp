#include "platform/win32/process_lifecycle.h"
#include <sddl.h>
#include <algorithm>
#include <array>
#include <limits>
#include <utility>
namespace yig::win32 {
namespace {
constexpr wchar_t run_key[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
constexpr wchar_t run_value[] = L"YinputGuard";
DWORD wait_milliseconds(std::chrono::milliseconds timeout) {
    return static_cast<DWORD>(std::clamp<std::int64_t>(timeout.count(), 0, MAXDWORD - 1));
}
std::wstring sid_string(PSID sid) {
    LPWSTR text{};
    if (!ConvertSidToStringSidW(sid, &text)) return {};
    std::wstring result(text);
    LocalFree(text);
    return result;
}
bool equal_text(std::wstring_view a, std::wstring_view b) noexcept {
    if (a.size() > INT_MAX || b.size() > INT_MAX) return false;
    return CompareStringOrdinal(a.data(), static_cast<int>(a.size()),
                                b.data(), static_cast<int>(b.size()), TRUE) == CSTR_EQUAL;
}
std::wstring image_path(HANDLE process, std::wstring& error) {
    std::wstring path(32768, L'\0');
    DWORD length = static_cast<DWORD>(path.size());
    if (!QueryFullProcessImageNameW(process, 0, path.data(), &length)) {
        error = windows_error(L"读取进程路径", GetLastError());
        return {};
    }
    path.resize(length);
    return path;
}
bool token_buffer(HANDLE token, TOKEN_INFORMATION_CLASS kind,
                  std::vector<std::byte>& buffer, std::wstring& error) {
    DWORD bytes{};
    GetTokenInformation(token, kind, nullptr, 0, &bytes);
    if (GetLastError() != ERROR_INSUFFICIENT_BUFFER || bytes == 0 || bytes > 65536) {
        error = windows_error(L"查询进程身份元数据长度", GetLastError());
        return false;
    }
    buffer.resize(bytes);
    if (!GetTokenInformation(token, kind, buffer.data(), bytes, &bytes)) {
        error = windows_error(L"查询进程身份元数据", GetLastError());
        return false;
    }
    return true;
}
}
UniqueHandle::~UniqueHandle() { reset(); }
UniqueHandle::UniqueHandle(UniqueHandle&& other) noexcept : value_(other.release()) {}
UniqueHandle& UniqueHandle::operator=(UniqueHandle&& other) noexcept { if (this != &other) reset(other.release()); return *this; }
HANDLE UniqueHandle::release() noexcept { return std::exchange(value_, nullptr); }
void UniqueHandle::reset(HANDLE value) noexcept { if (*this) CloseHandle(value_); value_ = value; }
std::wstring windows_error(std::wstring_view operation, DWORD code) {
    wchar_t* message{};
    const DWORD length = FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM |
        FORMAT_MESSAGE_IGNORE_INSERTS, nullptr, code, 0, reinterpret_cast<wchar_t*>(&message), 0, nullptr);
    std::wstring result(operation);
    result += L"失败（" + std::to_wstring(code) + L"）";
    if (length && message) { result += L"："; result.append(message, length); }
    if (message) LocalFree(message);
    while (!result.empty() && (result.back() == L'\r' || result.back() == L'\n')) result.pop_back();
    return result;
}
std::wstring executable_path(std::wstring& error) { return image_path(GetCurrentProcess(), error); }
std::wstring quote_argument(std::wstring_view argument) {
    std::wstring quoted = L"\"";
    std::size_t slashes{};
    for (const wchar_t character : argument) {
        if (character == L'\\') { ++slashes; continue; }
        if (character == L'\"') {
            quoted.append(slashes * 2 + 1, L'\\');
            quoted.push_back(character);
        } else {
            quoted.append(slashes, L'\\');
            quoted.push_back(character);
        }
        slashes = 0;
    }
    quoted.append(slashes * 2, L'\\');
    quoted.push_back(L'\"');
    return quoted;
}
std::optional<ProcessIdentity> process_identity(HANDLE process, std::wstring& error) {
    error.clear();
    HANDLE raw_token{};
    if (!OpenProcessToken(process, TOKEN_QUERY, &raw_token)) {
        error = windows_error(L"读取进程权限元数据", GetLastError());
        return std::nullopt;
    }
    UniqueHandle token(raw_token);
    ProcessIdentity identity;
    std::vector<std::byte> buffer;
    if (!token_buffer(token.get(), TokenUser, buffer, error)) return std::nullopt;
    const PSID user = reinterpret_cast<TOKEN_USER*>(buffer.data())->User.Sid;
    if (!IsValidSid(user)) { error = L"进程用户 SID 无效。"; return std::nullopt; }
    identity.user_sid.resize(GetLengthSid(user));
    if (!CopySid(static_cast<DWORD>(identity.user_sid.size()), identity.user_sid.data(), user)) {
        error = windows_error(L"复制进程用户 SID", GetLastError()); return std::nullopt;
    }
    DWORD bytes{};
    TOKEN_ELEVATION elevation{};
    if (!GetTokenInformation(token.get(), TokenElevation, &elevation, sizeof(elevation), &bytes) ||
        !GetTokenInformation(token.get(), TokenSessionId, &identity.session, sizeof(identity.session), &bytes)) {
        error = windows_error(L"查询进程提权或会话状态", GetLastError()); return std::nullopt;
    }
    identity.elevated = elevation.TokenIsElevated != 0;
    if (!token_buffer(token.get(), TokenIntegrityLevel, buffer, error)) return std::nullopt;
    const PSID integrity = reinterpret_cast<TOKEN_MANDATORY_LABEL*>(buffer.data())->Label.Sid;
    if (!IsValidSid(integrity) || *GetSidSubAuthorityCount(integrity) == 0) {
        error = L"进程完整性级别无效。"; return std::nullopt;
    }
    identity.integrity = *GetSidSubAuthority(integrity, *GetSidSubAuthorityCount(integrity) - 1);
    FILETIME created{}, exited{}, kernel{}, user_time{};
    if (!GetProcessTimes(process, &created, &exited, &kernel, &user_time)) {
        error = windows_error(L"查询进程创建时间", GetLastError()); return std::nullopt;
    }
    identity.created = (static_cast<ULONGLONG>(created.dwHighDateTime) << 32) | created.dwLowDateTime;
    identity.executable = image_path(process, error);
    if (identity.executable.empty()) return std::nullopt;
    return identity;
}
std::optional<ProcessIdentity> current_identity(std::wstring& error) { return process_identity(GetCurrentProcess(), error); }
bool same_user_session(const ProcessIdentity& a, const ProcessIdentity& b) noexcept {
    return a.session == b.session && !a.user_sid.empty() && !b.user_sid.empty() &&
        EqualSid(const_cast<std::byte*>(a.user_sid.data()), const_cast<std::byte*>(b.user_sid.data())) != FALSE;
}
bool same_executable(const ProcessIdentity& a, const ProcessIdentity& b) noexcept {
    return !a.executable.empty() && !b.executable.empty() && equal_text(a.executable, b.executable);
}
bool valid_handoff_id(std::wstring_view id) noexcept {
    if (id.size() != 36) return false;
    for (std::size_t i = 0; i < id.size(); ++i) {
        if (i == 8 || i == 13 || i == 18 || i == 23) { if (id[i] != L'-') return false; }
        else if (!((id[i] >= L'0' && id[i] <= L'9') || (id[i] >= L'a' && id[i] <= L'f') ||
                   (id[i] >= L'A' && id[i] <= L'F'))) return false;
    }
    return true;
}
StartupArguments parse_startup_arguments(std::span<const std::wstring_view> arguments) {
    StartupArguments result;
    if (arguments.empty()) return result;
    if (arguments.size() == 1 && arguments[0] == L"--startup") { result.startup = true; return result; }
    if (arguments.size() == 1 && arguments[0] == L"--settings") { result.settings = true; return result; }
    if (arguments.size() == 2 && arguments[0] == L"--handoff" && valid_handoff_id(arguments[1])) {
        result.handoff = arguments[1]; return result;
    }
    result.error = L"启动参数无效；仅支持 --startup、--settings 或内部 --handoff GUID。";
    return result;
}
UserObjectSecurity::~UserObjectSecurity() { if (descriptor_) LocalFree(descriptor_); }
bool UserObjectSecurity::initialize(std::wstring& error) {
    const auto identity = current_identity(error);
    if (!identity) return false;
    const auto sid = sid_string(const_cast<std::byte*>(identity->user_sid.data()));
    if (sid.empty()) { error = windows_error(L"转换用户 SID", GetLastError()); return false; }
    // Medium label permits the same user to communicate across medium/high IL,
    // while no-write-up excludes low-integrity processes from altering control.
    const std::wstring sddl = L"D:P(A;;GA;;;" + sid + L")S:(ML;;NW;;;ME)";
    if (descriptor_) { LocalFree(descriptor_); descriptor_ = nullptr; }
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl.c_str(), SDDL_REVISION_1, &descriptor_, nullptr)) {
        error = windows_error(L"创建同用户 IPC 安全描述符", GetLastError()); return false;
    }
    attributes_ = {sizeof(SECURITY_ATTRIBUTES), descriptor_, FALSE};
    return true;
}
InstanceLease::~InstanceLease() { if (owner_thread_ == GetCurrentThreadId()) ReleaseMutex(mutex_.get()); }
InstanceLease::InstanceLease(InstanceLease&& other) noexcept : mutex_(std::move(other.mutex_)), owner_thread_(std::exchange(other.owner_thread_,0)) {}
InstanceLease& InstanceLease::operator=(InstanceLease&& other) noexcept {
    if (this != &other) {
        if (owner_thread_ == GetCurrentThreadId()) ReleaseMutex(mutex_.get());
        mutex_ = std::move(other.mutex_); owner_thread_ = std::exchange(other.owner_thread_, 0);
    }
    return *this;
}
InstanceLease InstanceLease::create(std::wstring& error, std::wstring_view application_id) {
    error.clear();
    InstanceLease lease;
    if (application_id.empty() || application_id.size() > 100 ||
        !std::all_of(application_id.begin(), application_id.end(), [](wchar_t c) {
            return (c >= L'A' && c <= L'Z') || (c >= L'a' && c <= L'z') ||
                (c >= L'0' && c <= L'9') || c == L'.' || c == L'-';
        })) { error = L"单实例标识无效。"; return lease; }
    const auto identity = current_identity(error);
    if (!identity) return lease;
    const auto sid = sid_string(const_cast<std::byte*>(identity->user_sid.data()));
    UserObjectSecurity security;
    if (sid.empty() || !security.initialize(error)) return lease;
    const auto name = L"Local\\" + std::wstring(application_id) + L".Instance." + sid + L"." + std::to_wstring(identity->session);
    lease.mutex_.reset(CreateMutexExW(security.attributes(), name.c_str(), 0, SYNCHRONIZE | MUTEX_MODIFY_STATE));
    if (!lease.mutex_) error = windows_error(L"创建单实例互斥", GetLastError());
    return lease;
}
bool InstanceLease::acquire(std::chrono::milliseconds timeout, std::wstring& error) {
    error.clear();
    if (owner_thread_) {
        if (owner_thread_ == GetCurrentThreadId()) return true;
        error = L"必须由同一线程管理单实例控制权。"; return false;
    }
    if (!mutex_) { error = L"单实例互斥未初始化。"; return false; }
    const DWORD result = WaitForSingleObject(mutex_.get(), wait_milliseconds(timeout));
    if (result == WAIT_OBJECT_0 || result == WAIT_ABANDONED) { owner_thread_ = GetCurrentThreadId(); return true; }
    error = result == WAIT_TIMEOUT ? L"同一用户会话中已有 YinputGuard 实例持有控制权。" : windows_error(L"取得单实例控制权", GetLastError());
    return false;
}
bool InstanceLease::release(std::wstring& error) noexcept {
    if (!owner_thread_) return true;
    if (owner_thread_ != GetCurrentThreadId()) { error = L"释放控制权的线程与取得控制权的线程不一致。"; return false; }
    if (!ReleaseMutex(mutex_.get())) { error = windows_error(L"释放单实例控制权", GetLastError()); return false; }
    owner_thread_ = 0;
    return true;
}
namespace {
struct RegistryKey {
    HKEY value{};
    ~RegistryKey() { if (value) RegCloseKey(value); }
};
StartupRegistration query_startup_registration(HKEY key) {
    DWORD type{}, bytes{};
    auto status = RegQueryValueExW(key, run_value, nullptr, &type, nullptr, &bytes);
    if (status == ERROR_FILE_NOT_FOUND) return {StartupState::disabled, {}, {}};
    if (status != ERROR_SUCCESS)
        return {StartupState::unavailable, {}, windows_error(L"读取自启动项", status)};
    if (type != REG_SZ || bytes > 65536 || bytes < sizeof(wchar_t) || bytes % sizeof(wchar_t) != 0) {
        return {StartupState::unavailable, {}, L"自启动项格式无效；其他设置仍可修改。"};
    }
    std::wstring value(bytes / sizeof(wchar_t), L'\0');
    status = RegQueryValueExW(key, run_value, nullptr, &type, reinterpret_cast<BYTE*>(value.data()), &bytes);
    if (status != ERROR_SUCCESS)
        return {StartupState::unavailable, {}, windows_error(L"读取自启动项", status)};
    if (type != REG_SZ || bytes < sizeof(wchar_t) || bytes % sizeof(wchar_t) != 0) {
        return {StartupState::unavailable, {}, L"自启动项格式无效；其他设置仍可修改。"};
    }
    value.resize(bytes / sizeof(wchar_t));
    if (value.back() != L'\0' || value.find(L'\0') != value.size() - 1)
        return {StartupState::unavailable, {}, L"自启动项包含无效字符；其他设置仍可修改。"};
    value.pop_back();
    std::wstring error;
    const auto path = executable_path(error);
    if (path.empty()) return {StartupState::unavailable, {}, std::move(error)};
    if (value != quote_argument(path) + L" --startup")
        return {StartupState::conflict, std::move(value),
                L"现有自启动项指向其他位置或使用不同命令。可更新为当前程序，或保留原样。"};
    return {StartupState::current, std::move(value), {}};
}
}
StartupRegistration read_startup_registration() {
    RegistryKey key;
    const auto status = RegOpenKeyExW(HKEY_CURRENT_USER, run_key, 0, KEY_QUERY_VALUE, &key.value);
    if (status == ERROR_FILE_NOT_FOUND) return {StartupState::disabled, {}, {}};
    if (status != ERROR_SUCCESS)
        return {StartupState::unavailable, {}, windows_error(L"读取自启动设置", status)};
    return query_startup_registration(key.value);
}
bool repair_startup_registration(std::wstring_view expected_command, std::wstring& error) {
    error.clear();
    RegistryKey key;
    auto status = RegOpenKeyExW(HKEY_CURRENT_USER, run_key, 0, KEY_QUERY_VALUE | KEY_SET_VALUE, &key.value);
    if (status != ERROR_SUCCESS) { error = windows_error(L"打开自启动项", status); return false; }
    const auto latest = query_startup_registration(key.value);
    if (latest.state == StartupState::unavailable) { error = latest.problem; return false; }
    if (latest.state != StartupState::conflict || latest.command != expected_command) {
        error = L"自启动项已发生变化，未覆盖。请核对刷新后的内容再操作。";
        return false;
    }
    const auto path = executable_path(error);
    if (path.empty()) return false;
    const auto command = quote_argument(path) + L" --startup";
    status = RegSetValueExW(key.value, run_value, 0, REG_SZ, reinterpret_cast<const BYTE*>(command.c_str()),
                           static_cast<DWORD>((command.size() + 1) * sizeof(wchar_t)));
    if (status != ERROR_SUCCESS) { error = windows_error(L"更新自启动路径", status); return false; }
    return true;
}
std::optional<bool> startup_enabled(std::wstring& error) {
    const auto registration = read_startup_registration();
    error = registration.problem;
    return registration.enabled();
}
bool set_startup_enabled(bool enabled, std::wstring& error) {
    error.clear();
    const auto current = startup_enabled(error);
    if (!current) return false;
    if (*current == enabled) return true;
    HKEY key{};
    LSTATUS status{};
    if (!enabled) {
        status = RegOpenKeyExW(HKEY_CURRENT_USER, run_key, 0, KEY_SET_VALUE, &key);
        if (status == ERROR_FILE_NOT_FOUND) return true;
        if (status == ERROR_SUCCESS) { status = RegDeleteValueW(key, run_value); RegCloseKey(key); }
        if (status == ERROR_FILE_NOT_FOUND) return true;
    } else {
        const auto path = executable_path(error);
        if (path.empty()) return false;
        const auto command = quote_argument(path) + L" --startup";
        status = RegCreateKeyExW(HKEY_CURRENT_USER, run_key, 0, nullptr, 0, KEY_SET_VALUE, nullptr, &key, nullptr);
        if (status == ERROR_SUCCESS) {
            status = RegSetValueExW(key, run_value, 0, REG_SZ, reinterpret_cast<const BYTE*>(command.c_str()),
                                   static_cast<DWORD>((command.size() + 1) * sizeof(wchar_t)));
            RegCloseKey(key);
        }
    }
    if (status != ERROR_SUCCESS) { error = windows_error(L"更新本工具自启动设置", status); return false; }
    return true;
}
}
