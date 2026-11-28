#include "bridge_fixture.h"
#include "platform/win32/bridge_client.h"
#include <TlHelp32.h>
#include <array>
#include <chrono>
#include <filesystem>
#include <iostream>
#include <limits>
#include <memory>
#include <string>
#include <thread>
#include <vector>

// These tests never acquire the production instance lease, activate a window,
// send input, read text, or issue a mode write. Every hooked PID/HWND belongs to
// a child created here, allowing read-only routing checks on an active desktop.
namespace {
using namespace yig::win32;
using namespace yig::test;
using namespace std::chrono;
struct Handle {
    HANDLE value{};
    Handle() = default;
    explicit Handle(HANDLE handle) : value(handle) {}
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
    ~Handle() { if (value && value != INVALID_HANDLE_VALUE) CloseHandle(value); }
};

std::filesystem::path executable_path() {
    std::array<wchar_t, 32768> path{};
    const auto length = GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
    if (!length || length >= path.size()) return {};
    return std::wstring(path.data(), length);
}

class HiddenFixture {
public:
    ~HiddenFixture() {
        if (release_.value) SetEvent(release_.value);
        if (process_.value) {
            if (valid_) PostMessageW(window(), WM_CLOSE, 0, 0);
            if (WaitForSingleObject(process_.value, 2000) != WAIT_OBJECT_0) {
                TerminateProcess(process_.value, 3); // Only this CreateProcess child.
                WaitForSingleObject(process_.value, 1000);
            }
        }
        if (channel_) UnmapViewOfFile(channel_);
    }
    bool start(bool x86) {
        const auto fixture = executable_path().parent_path() /
            (x86 ? L"YinputGuard.Fixture32.exe" : L"YinputGuard.Fixture.exe");
        SECURITY_ATTRIBUTES security{sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};
        section_.value = CreateFileMappingW(INVALID_HANDLE_VALUE, &security, PAGE_READWRITE, 0, sizeof(FixtureChannel), nullptr);
        ready_.value = CreateEventW(&security, TRUE, FALSE, nullptr);
        blocked_.value = CreateEventW(&security, TRUE, FALSE, nullptr);
        waiting_.value = CreateEventW(&security, TRUE, FALSE, nullptr);
        release_.value = CreateEventW(&security, TRUE, FALSE, nullptr);
        if (!section_.value || !ready_.value || !blocked_.value || !waiting_.value || !release_.value) return false;
        channel_ = static_cast<FixtureChannel*>(MapViewOfFile(section_.value, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(FixtureChannel)));
        if (!channel_) return false;
        std::construct_at(channel_);
        channel_->controller_pid = GetCurrentProcessId();
        const auto class_name = L"YinputGuard.HiddenRouting." + std::to_wstring(GetCurrentProcessId()) +
            L"." + std::to_wstring(GetTickCount64());
        if (wcscpy_s(channel_->class_name, class_name.c_str()) != 0) return false;
        const std::array inherited{section_.value, ready_.value, blocked_.value, waiting_.value, release_.value};
        std::wstring command = L"\"" + fixture.native() + L"\" --fixture-hidden";
        for (const HANDLE handle : inherited) command += L" " + std::to_wstring(reinterpret_cast<std::uintptr_t>(handle));
        SIZE_T size{};
        InitializeProcThreadAttributeList(nullptr, 1, 0, &size);
        std::vector<std::byte> storage(size);
        STARTUPINFOEXW startup{};
        startup.StartupInfo.cb = sizeof(startup);
        startup.lpAttributeList = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(storage.data());
        if (!InitializeProcThreadAttributeList(startup.lpAttributeList, 1, 0, &size)) return false;
        if (!UpdateProcThreadAttribute(startup.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                                       const_cast<HANDLE*>(inherited.data()), sizeof(inherited), nullptr, nullptr)) {
            DeleteProcThreadAttributeList(startup.lpAttributeList);
            return false;
        }
        PROCESS_INFORMATION child{};
        const BOOL created = CreateProcessW(fixture.c_str(), command.data(), nullptr, nullptr, TRUE,
            CREATE_NO_WINDOW | EXTENDED_STARTUPINFO_PRESENT, nullptr,
            fixture.parent_path().c_str(), &startup.StartupInfo, &child);
        DeleteProcThreadAttributeList(startup.lpAttributeList);
        if (!created) return false;
        process_.value = child.hProcess;
        pid_ = child.dwProcessId;
        CloseHandle(child.hThread);
        if (WaitForSingleObject(ready_.value, 5000) != WAIT_OBJECT_0) return false;
        DWORD owner{}, edit_owner{};
        const auto thread = GetWindowThreadProcessId(window(), &owner);
        const auto edit_thread = GetWindowThreadProcessId(edit(), &edit_owner);
        wchar_t actual_class[96]{};
        GetClassNameW(window(), actual_class, static_cast<int>(std::size(actual_class)));
        USHORT process_machine{}, native_machine{};
        valid_ = channel_->magic == fixture_magic && owner == pid_ && edit_owner == pid_ &&
            channel_->pid == pid_ && channel_->thread == thread && thread == edit_thread &&
            class_name == actual_class && GetAncestor(edit(), GA_ROOT) == window() &&
            !IsWindowVisible(window()) && IsWow64Process2(process_.value, &process_machine, &native_machine) &&
            process_machine == (x86 ? IMAGE_FILE_MACHINE_I386 : IMAGE_FILE_MACHINE_UNKNOWN) &&
            native_machine == IMAGE_FILE_MACHINE_AMD64;
        return valid_;
    }
    std::optional<InputContext> context() const { return valid_ ? context_for(edit()) : std::nullopt; }
    std::optional<Snapshot> sample() const {
        if (!valid_) return std::nullopt;
        const auto response = send_bounded(window(), sample_edit, 0, 0, steady_clock::now() + milliseconds(250));
        if (response.status != Access::ok || response.value != 1) return std::nullopt;
        InterlockedCompareExchange(&channel_->sample_sequence, 0, 0);
        return channel_->sample;
    }
    HWND window() const { return channel_ ? fixture_decode(channel_->window) : nullptr; }
    HWND edit() const { return channel_ ? fixture_decode(channel_->edits[0]) : nullptr; }
    DWORD pid() const { return pid_; }
private:
    Handle section_, ready_, blocked_, waiting_, release_, process_;
    FixtureChannel* channel_{};
    DWORD pid_{};
    bool valid_{};
};

int checks{}, failures{};
void require(bool value, const char* description) {
    ++checks;
    if (!value) ++failures;
    std::cout << (value ? "PASS " : "FAIL ") << description << '\n';
}

std::vector<DWORD> own_helpers() {
    std::vector<DWORD> result;
    Handle snapshot(CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0));
    PROCESSENTRY32W process{sizeof(process)};
    if (snapshot.value == INVALID_HANDLE_VALUE || !Process32FirstW(snapshot.value, &process)) return result;
    do {
        if (process.th32ParentProcessID == GetCurrentProcessId() &&
            _wcsicmp(process.szExeFile, L"YinputGuard.BridgeHost32.exe") == 0) result.push_back(process.th32ProcessID);
    } while (Process32NextW(snapshot.value, &process));
    return result;
}

bool child_process(DWORD pid, DWORD parent, const wchar_t* name) {
    Handle snapshot(CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0));
    PROCESSENTRY32W process{sizeof(process)};
    if (snapshot.value == INVALID_HANDLE_VALUE || !Process32FirstW(snapshot.value, &process)) return false;
    do {
        if (process.th32ProcessID == pid)
            return process.th32ParentProcessID == parent && _wcsicmp(process.szExeFile, name) == 0;
    } while (Process32NextW(snapshot.value, &process));
    return false;
}

bool loaded_bridge(DWORD pid, bool x86) {
    Handle snapshot;
    for (unsigned attempt = 0; attempt < 5; ++attempt) {
        snapshot.value = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32, pid);
        if (snapshot.value != INVALID_HANDLE_VALUE || GetLastError() != ERROR_BAD_LENGTH) break;
        Sleep(10);
    }
    MODULEENTRY32W module{sizeof(module)};
    if (snapshot.value == INVALID_HANDLE_VALUE || !Module32FirstW(snapshot.value, &module)) return false;
    const auto expected = executable_path().parent_path() /
        (x86 ? L"YinputGuard.ImeBridge32.dll" : L"YinputGuard.ImeBridge.dll");
    do {
        if (_wcsicmp(module.szExePath, expected.c_str()) == 0) return true;
    } while (Module32NextW(snapshot.value, &module));
    return false;
}

bool unchanged(const Snapshot& first, const Snapshot& second) {
    return first.pinyin == second.pinyin && first.open == second.open && first.conversion_ok == second.conversion_ok &&
        first.conversion == second.conversion && first.sentence == second.sentence &&
        first.composition_bytes == second.composition_bytes;
}

// The real hook is installed by BridgeClient. This helper supplies only an
// owned read-only protocol mapping, so hidden-window rejection still exercises
// cross-bitness mapping/dispatch without granting a mode write or activation.
class ReadOnlyProbe {
public:
    ~ReadOnlyProbe() {
        if (remote_ && process_.value) {
            HANDLE duplicate{};
            if (DuplicateHandle(process_.value, remote_, GetCurrentProcess(), &duplicate, 0, FALSE,
                                DUPLICATE_CLOSE_SOURCE | DUPLICATE_SAME_ACCESS)) CloseHandle(duplicate);
        }
        if (channel_) UnmapViewOfFile(channel_);
    }
    bool connect(const InputContext& context, DWORD expected_pid) {
        if (context.process != expected_pid) return false;
        target_ = context;
        process_.value = OpenProcess(PROCESS_DUP_HANDLE, FALSE, expected_pid);
        section_.value = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(bridge::Channel), nullptr);
        if (!process_.value || !section_.value) return false;
        channel_ = static_cast<bridge::Channel*>(MapViewOfFile(section_.value, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(bridge::Channel)));
        if (!channel_) return false;
        std::construct_at(channel_);
        channel_->controller_pid = GetCurrentProcessId();
        channel_->target_pid = expected_pid;
        channel_->target_thread = context.thread;
        channel_->foreground = bridge::encode_window(context.foreground);
        channel_->focus = bridge::encode_window(context.focus);
        channel_->cookie = 0xf173a6d2u;
        return DuplicateHandle(GetCurrentProcess(), section_.value, process_.value, &remote_, 0, FALSE, DUPLICATE_SAME_ACCESS) != FALSE;
    }
    struct Result { Access transport{Access::failed}; LONG state{}; bridge::Status status{}; };
    Result query(bool wrong_cookie = false, bool unknown_version = false) {
        channel_->version = bridge::protocol_version + (unknown_version ? 1u : 0u);
        channel_->command = bridge::Command::query;
        channel_->deadline = GetTickCount64() + 500;
        channel_->sequence = 0x1234567800000001ull;
        channel_->response = {};
        InterlockedExchange(&channel_->valid, 1);
        InterlockedExchange(&channel_->state, bridge::pending);
        const auto sent = send_bounded(target_.focus, RegisterWindowMessageW(bridge::message_name),
            channel_->cookie + (wrong_cookie ? 1u : 0u), reinterpret_cast<LPARAM>(remote_),
            steady_clock::now() + milliseconds(500));
        return {sent.status, InterlockedCompareExchange(&channel_->state, 0, 0), channel_->response.status};
    }
private:
    InputContext target_{};
    Handle process_, section_;
    HANDLE remote_{};
    bridge::Channel* channel_{};
};

void test_read_only_protocol(const InputContext& context, DWORD pid) {
    ReadOnlyProbe probe;
    const bool connected = probe.connect(context, pid);
    require(connected, "duplicates a read-only probe mapping only into the verified fixture");
    if (!connected) return;
    auto response = probe.query();
    require(response.transport == Access::ok && response.state == bridge::complete && response.status == bridge::Status::stale,
            "production hook reads the shared wire layout and rejects a hidden target as stale");
    response = probe.query(true);
    require(response.transport == Access::ok && response.state == bridge::pending,
            "the target hook ignores a mismatched 32-bit cookie");
    response = probe.query(false, true);
    require(response.transport == Access::ok && response.state == bridge::pending,
            "the target hook ignores an unknown protocol version");
}

enum class Missing { none, helper, library };
void test_route(bool x86, Missing missing) {
    std::cout << "ROUTE " << (x86 ? "x86" : "x64") <<
        (missing == Missing::helper ? " missing-helper" : missing == Missing::library ? " missing-library" : "") << '\n';
    HiddenFixture fixture;
    require(fixture.start(x86), "starts an owned hidden fixture with verified architecture and window ownership");
    const auto context = fixture.context();
    if (!context) return;
    const auto before = fixture.sample();
    require(before.has_value(), "independent target-thread observation is available without activation");
    require(GetForegroundWindow() != fixture.window(), "routing fixture has not taken foreground focus");
    BridgeClient client;
    std::wstring error;
    const bool connected = client.connect(*context, error);
    if (missing != Missing::none) {
        require(!connected && !error.empty(), "a missing 32-bit companion fails closed with a diagnostic");
        require(own_helpers().empty(), "failed helper startup leaves no helper child running");
    } else {
        require(connected, "automatically connects the correct bridge architecture to an owned target");
        if (!connected) {
            std::wcerr << L"CONNECT_DIAGNOSTIC " << error << L'\n';
            return;
        }
        const auto ping = send_bounded(fixture.edit(), WM_NULL, 0, 0, steady_clock::now() + milliseconds(500));
        require(ping.status == Access::ok && loaded_bridge(fixture.pid(), x86),
                "owned target loads the matching production DLL when its hook dispatches");
        test_read_only_protocol(*context, fixture.pid());
        const auto helpers = own_helpers();
        require(helpers.size() == (x86 ? 1u : 0u), "only a 32-bit connection owns one scoped helper");
        require(client.connect(*context, error) && own_helpers() == helpers,
                "reconnecting the same target reuses its existing scoped helper");
        auto revoked = std::make_shared<std::atomic<bool>>(true);
        error.clear();
        require(!client.request(bridge::Command::query, error, revoked) && error == L"操作已撤销",
                "a pre-cancelled read reports cancellation before evaluating the hidden target's stale focus");
        client.cancel_pending();
        require(client.quiescent(), "cancelling an idle connection leaves it quiescent");
        error.clear();
        require(!client.request(bridge::Command::query, error) && !error.empty(),
                "a hidden stale-focus target cannot be queried through the foreground bridge");
        Handle helper(helpers.empty() ? nullptr : OpenProcess(SYNCHRONIZE, FALSE, helpers.front()));
        client.disconnect();
        require(!x86 || (helper.value && WaitForSingleObject(helper.value, 3000) == WAIT_OBJECT_0),
                "disconnect terminates the connection's helper within a bounded wait");
        require(client.quiescent() && own_helpers().empty(), "disconnect leaves no owned helper and no executing request");
        if (x86) {
            Handle scoped_helper;
            {
                BridgeClient scoped;
                const bool reconnected = scoped.connect(*context, error);
                require(reconnected, "a new connection can start a helper after clean disconnect");
                const auto scoped_helpers = own_helpers();
                if (scoped_helpers.size() == 1)
                    scoped_helper.value = OpenProcess(SYNCHRONIZE, FALSE, scoped_helpers.front());
            }
            require(scoped_helper.value && WaitForSingleObject(scoped_helper.value, 3000) == WAIT_OBJECT_0 && own_helpers().empty(),
                    "destroying BridgeClient releases its scoped helper without explicit disconnect");
        }
    }
    error.clear();
    require(!client.request(bridge::Command::query, error) && !error.empty(),
            "a disconnected or unavailable bridge cannot issue a request");
    const auto after = fixture.sample();
    require(before && after && unchanged(*before, *after), "routing and cancellation preserve independently observed target state");
    require(!IsWindowVisible(fixture.window()) && GetForegroundWindow() != fixture.window(),
            "the owned fixture stays hidden through all routing and cleanup checks");
}

void test_architecture_switch() {
    HiddenFixture native, wow64;
    require(native.start(false) && wow64.start(true), "starts two independently owned hidden architectures for reconnect testing");
    const auto native_context = native.context(), wow64_context = wow64.context();
    if (!native_context || !wow64_context) return;
    const auto native_before = native.sample(), wow64_before = wow64.sample();
    BridgeClient client;
    std::wstring error;
    require(client.connect(*native_context, error) && own_helpers().empty(),
            "the reusable client initially connects natively without a helper");
    const bool switched = client.connect(*wow64_context, error);
    const auto helpers = own_helpers();
    require(switched && helpers.size() == 1, "the same client automatically switches from native to a 32-bit helper");
    Handle helper(helpers.size() == 1 ? OpenProcess(SYNCHRONIZE, FALSE, helpers.front()) : nullptr);
    require(client.connect(*native_context, error), "the same client switches back to its native target");
    require(helper.value && WaitForSingleObject(helper.value, 3000) == WAIT_OBJECT_0 && own_helpers().empty(),
            "switching architecture releases the previous 32-bit helper");
    const auto native_after = native.sample(), wow64_after = wow64.sample();
    require(native_before && native_after && wow64_before && wow64_after &&
            unchanged(*native_before, *native_after) && unchanged(*wow64_before, *wow64_after),
            "switching architectures leaves both independently observed target states unchanged");
    client.disconnect();
}

struct LifetimeChannel {
    DWORD magic{0x5949474c}, controller_pid{}, child_pid{}, success{}, fixture_pid{}, helper_pid{};
    std::uint32_t fixture_window{};
};

int run_lifetime_owner(HANDLE section, HANDLE ready, HANDLE release) {
    Handle section_owner(section), ready_owner(ready), release_owner(release);
    auto* report = static_cast<LifetimeChannel*>(MapViewOfFile(section, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(LifetimeChannel)));
    if (!report) return 3;
    const bool valid = report->magic == 0x5949474c && report->child_pid == GetCurrentProcessId() &&
        child_process(GetCurrentProcessId(), report->controller_pid, L"YinputGuard.exe");
    if (!valid) { UnmapViewOfFile(report); return 3; }
    {
        HiddenFixture fixture;
        BridgeClient client;
        std::wstring error;
        if (fixture.start(true)) {
            const auto context = fixture.context();
            if (context && client.connect(*context, error)) {
                const auto helpers = own_helpers();
                if (helpers.size() == 1) {
                    report->fixture_pid = fixture.pid();
                    report->fixture_window = fixture_encode(fixture.window());
                    report->helper_pid = helpers.front();
                    report->success = 1;
                }
            }
        }
        SetEvent(ready);
        if (report->success) WaitForSingleObject(release, 10000);
    }
    UnmapViewOfFile(report);
    return 0;
}

class LifetimeController {
public:
    ~LifetimeController() {
        if (release_.value) SetEvent(release_.value);
        if (process_.value && WaitForSingleObject(process_.value, 1000) != WAIT_OBJECT_0) {
            TerminateProcess(process_.value, 3); // Only this CreateProcess child.
            WaitForSingleObject(process_.value, 1000);
        }
        if (fixture_.value) {
            // Recorded by our child and independently validated before it died.
            DWORD owner{};
            GetWindowThreadProcessId(fixture_window_, &owner);
            if (owner == fixture_pid_) PostMessageW(fixture_window_, WM_CLOSE, 0, 0);
            if (WaitForSingleObject(fixture_.value, 2000) != WAIT_OBJECT_0) {
                TerminateProcess(fixture_.value, 3); // Only the verified owned descendant.
                WaitForSingleObject(fixture_.value, 1000);
            }
        }
        if (report_) UnmapViewOfFile(report_);
    }
    bool start() {
        SECURITY_ATTRIBUTES security{sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};
        section_.value = CreateFileMappingW(INVALID_HANDLE_VALUE, &security, PAGE_READWRITE, 0, sizeof(LifetimeChannel), nullptr);
        ready_.value = CreateEventW(&security, TRUE, FALSE, nullptr);
        release_.value = CreateEventW(&security, TRUE, FALSE, nullptr);
        if (!section_.value || !ready_.value || !release_.value) return false;
        report_ = static_cast<LifetimeChannel*>(MapViewOfFile(section_.value, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(LifetimeChannel)));
        if (!report_) return false;
        std::construct_at(report_);
        report_->controller_pid = GetCurrentProcessId();
        const auto executable = executable_path();
        const std::array inherited{section_.value, ready_.value, release_.value};
        std::wstring command = L"\"" + executable.native() + L"\" --lifetime-owner";
        for (const HANDLE handle : inherited) command += L" " + std::to_wstring(reinterpret_cast<std::uintptr_t>(handle));
        SIZE_T size{};
        InitializeProcThreadAttributeList(nullptr, 1, 0, &size);
        std::vector<std::byte> storage(size);
        STARTUPINFOEXW startup{};
        startup.StartupInfo.cb = sizeof(startup);
        startup.lpAttributeList = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(storage.data());
        if (!InitializeProcThreadAttributeList(startup.lpAttributeList, 1, 0, &size)) return false;
        if (!UpdateProcThreadAttribute(startup.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                                       const_cast<HANDLE*>(inherited.data()), sizeof(inherited), nullptr, nullptr)) {
            DeleteProcThreadAttributeList(startup.lpAttributeList);
            return false;
        }
        PROCESS_INFORMATION child{};
        const BOOL created = CreateProcessW(executable.c_str(), command.data(), nullptr, nullptr, TRUE,
            CREATE_NO_WINDOW | CREATE_SUSPENDED | EXTENDED_STARTUPINFO_PRESENT, nullptr,
            executable.parent_path().c_str(), &startup.StartupInfo, &child);
        DeleteProcThreadAttributeList(startup.lpAttributeList);
        if (!created) return false;
        process_.value = child.hProcess;
        report_->child_pid = child.dwProcessId;
        ResumeThread(child.hThread);
        CloseHandle(child.hThread);
        const std::array waits{ready_.value, process_.value};
        if (WaitForMultipleObjects(static_cast<DWORD>(waits.size()), waits.data(), FALSE, 5000) != WAIT_OBJECT_0 ||
            report_->success != 1) return false;
        fixture_window_ = fixture_decode(report_->fixture_window);
        fixture_pid_ = report_->fixture_pid;
        DWORD window_owner{};
        GetWindowThreadProcessId(fixture_window_, &window_owner);
        if (window_owner != fixture_pid_ || IsWindowVisible(fixture_window_) ||
            !child_process(fixture_pid_, child.dwProcessId, L"YinputGuard.Fixture32.exe") ||
            !child_process(report_->helper_pid, child.dwProcessId, L"YinputGuard.BridgeHost32.exe")) return false;
        fixture_.value = OpenProcess(SYNCHRONIZE | PROCESS_TERMINATE, FALSE, fixture_pid_);
        helper_.value = OpenProcess(SYNCHRONIZE, FALSE, report_->helper_pid);
        return fixture_.value && helper_.value;
    }
    bool crash() const {
        return process_.value && TerminateProcess(process_.value, 19) &&
            WaitForSingleObject(process_.value, 1000) == WAIT_OBJECT_0;
    }
    bool helper_exited() const { return helper_.value && WaitForSingleObject(helper_.value, 3000) == WAIT_OBJECT_0; }
    bool fixture_still_hidden() const { return fixture_.value && IsWindow(fixture_window_) && !IsWindowVisible(fixture_window_); }
private:
    Handle section_, ready_, release_, process_, fixture_, helper_;
    LifetimeChannel* report_{};
    HWND fixture_window_{};
    DWORD fixture_pid_{};
};

void test_controller_crash() {
    LifetimeController owner;
    const bool started = owner.start();
    require(started, "starts an owned disposable controller with its own hidden fixture and scoped helper");
    if (!started) return;
    require(owner.crash(), "simulates a crash by terminating only the controller created by this test");
    require(owner.helper_exited(), "the 32-bit helper exits when its owning controller dies without cleanup");
    require(owner.fixture_still_hidden(), "controller-crash cleanup leaves the owned target hidden and independently alive");
}

class SuspendedHelper {
public:
    ~SuspendedHelper() {
        for (const auto thread : threads_) {
            ResumeThread(thread); // Balances only the suspension made here.
            CloseHandle(thread);
        }
    }
    bool suspend(DWORD pid) {
        if (!child_process(pid, GetCurrentProcessId(), L"YinputGuard.BridgeHost32.exe")) return false;
        process_.value = OpenProcess(SYNCHRONIZE, FALSE, pid);
        if (!process_.value) return false;
        Handle snapshot(CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0));
        THREADENTRY32 thread{sizeof(thread)};
        if (snapshot.value == INVALID_HANDLE_VALUE || !Thread32First(snapshot.value, &thread)) return false;
        do {
            if (thread.th32OwnerProcessID != pid) continue;
            const auto handle = OpenThread(THREAD_SUSPEND_RESUME, FALSE, thread.th32ThreadID);
            if (!handle) return false;
            if (SuspendThread(handle) == static_cast<DWORD>(-1)) { CloseHandle(handle); return false; }
            threads_.push_back(handle);
        } while (Thread32Next(snapshot.value, &thread));
        return !threads_.empty() && alive();
    }
    bool alive() const { return process_.value && WaitForSingleObject(process_.value, 0) == WAIT_TIMEOUT; }
private:
    Handle process_;
    std::vector<HANDLE> threads_;
};

void test_cancellation_latency() {
    HiddenFixture fixture;
    require(fixture.start(true), "starts an owned hidden 32-bit fixture for cancellation latency");
    const auto context = fixture.context();
    if (!context) return;
    BridgeClient client;
    std::wstring error;
    const bool connected = client.connect(*context, error);
    const auto helpers = own_helpers();
    require(connected && helpers.size() == 1, "the latency test owns exactly one ready helper");
    if (!connected || helpers.size() != 1) return;
    SuspendedHelper suspended;
    const bool held = suspended.suspend(helpers.front());
    require(held, "suspends only the verified owned helper to hold its shutdown path");
    if (!held) return;
    Handle entered(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    require(entered.value != nullptr, "creates private synchronization for concurrent disconnect");
    if (!entered.value) return;
    std::atomic<bool> finished{};
    std::thread disconnecting([&] {
        SetEvent(entered.value);
        client.disconnect();
        finished.store(true, std::memory_order_release);
    });
    const bool began = WaitForSingleObject(entered.value, 1000) == WAIT_OBJECT_0;
    Sleep(30);
    require(began && !finished.load(std::memory_order_acquire) && suspended.alive(),
            "disconnect is still waiting for the suspended owned helper");
    const auto started = steady_clock::now();
    client.cancel_pending();
    const auto elapsed = duration_cast<milliseconds>(steady_clock::now() - started);
    std::cout << "CANCELLATION_LATENCY_MS " << elapsed.count() << '\n';
    require(elapsed < milliseconds(100), "UI cancellation stays responsive while helper shutdown is blocked");
    disconnecting.join();
    require(client.quiescent() && own_helpers().empty(), "the delayed disconnect ultimately reaps only its owned helper");
    require(!IsWindowVisible(fixture.window()), "the cancellation-latency fixture remains hidden");
}
}

int wmain(int argc, wchar_t** argv) {
    if (argc == 5 && std::wstring_view(argv[1]) == L"--lifetime-owner") {
        try {
            std::array<HANDLE, 3> handles{};
            for (std::size_t index = 0; index < handles.size(); ++index) {
                std::size_t used{};
                const auto value = std::stoull(argv[index + 2], &used);
                if (used != std::wstring_view(argv[index + 2]).size() || !value ||
                    value > (std::numeric_limits<std::uintptr_t>::max)()) return 2;
                handles[index] = reinterpret_cast<HANDLE>(static_cast<std::uintptr_t>(value));
            }
            return run_lifetime_owner(handles[0], handles[1], handles[2]);
        } catch (...) { return 2; }
    }
    if (argc == 2 && std::wstring_view(argv[1]) == L"--cancellation-latency" &&
        executable_path().filename() == L"YinputGuard.exe") {
        test_cancellation_latency();
        std::cout << "RESULT " << checks - failures << " passed, " << failures << " failed; hidden owned fixture only\n";
        return failures ? 1 : 0;
    }
    const auto missing = argc == 2 && std::wstring_view(argv[1]) == L"--missing-helper" ? Missing::helper :
        argc == 2 && std::wstring_view(argv[1]) == L"--missing-library" ? Missing::library : Missing::none;
    if ((argc != 1 && missing == Missing::none) || executable_path().filename() != L"YinputGuard.exe") {
        std::cerr << "Run the isolated YinputGuard.exe with no arguments, --missing-helper, or --missing-library. No external PID/HWND accepted.\n";
        return 2;
    }
    if (missing != Missing::none) {
        const auto directory = executable_path().parent_path();
        const bool helper_present = std::filesystem::is_regular_file(directory / L"YinputGuard.BridgeHost32.exe");
        const bool library_present = std::filesystem::is_regular_file(directory / L"YinputGuard.ImeBridge32.dll");
        require(missing == Missing::helper ? !helper_present && library_present : helper_present && !library_present,
                "negative fixture omits exactly the requested 32-bit companion");
        if (failures) return 2;
    }
    if (missing == Missing::none) test_route(false, Missing::none);
    test_route(true, missing);
    if (missing == Missing::none) test_architecture_switch();
    if (missing == Missing::none) test_controller_crash();
    if (missing == Missing::none) test_cancellation_latency();
    std::cout << "RESULT " << checks - failures << " passed, " << failures
              << " failed; hidden owned fixtures only, no input or mode writes\n";
    return failures ? 1 : 0;
}
