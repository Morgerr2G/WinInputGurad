#include "platform/win32/instance_handoff.h"
#include "platform/win32/privilege_restart.h"
#include <iostream>
#include <string>
#include <thread>

namespace {
int checks{}, failures{};
void require(bool condition, const char* name) {
    ++checks;
    if (!condition) ++failures;
    std::cout << (condition ? "PASS " : "FAIL ") << name << '\n';
}
std::wstring fixture_key;
std::wstring self;
HANDLE child_handle{};
yig::win32::CandidateLaunch fixture_launch(std::wstring_view arguments,
                                          std::wstring_view behavior) {
    using namespace yig::win32;
    auto command = quote_argument(self) + L" --fixture " + std::wstring(behavior) + L" " +
        quote_argument(fixture_key) + L" " + std::wstring(arguments);
    STARTUPINFOW startup{sizeof(startup)};
    PROCESS_INFORMATION process{};
    if (!CreateProcessW(self.c_str(), command.data(), nullptr, nullptr, FALSE,
                        CREATE_NO_WINDOW, nullptr, nullptr, &startup, &process)) {
        return {false, false, GetLastError(), L"fixture CreateProcess failed", nullptr};
    }
    CloseHandle(process.hThread);
    DuplicateHandle(GetCurrentProcess(), process.hProcess, GetCurrentProcess(),
                    &child_handle, SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, 0);
    return {true, false, 0, {}, process.hProcess};
}
DWORD join_fixture() {
    DWORD code = MAXDWORD;
    if (child_handle) {
        if (WaitForSingleObject(child_handle, 5000) != WAIT_OBJECT_0) ++failures;
        GetExitCodeProcess(child_handle, &code);
        CloseHandle(child_handle);
        child_handle = nullptr;
    }
    return code;
}
constexpr wchar_t test_run_key[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
class RegistrySandbox {
public:
    bool start() {
        // Only this process is redirected. No actual Windows Run value is read
        // or changed, and all sandbox keys are volatile and removed on exit.
        if (RegOpenKeyExW(HKEY_CURRENT_USER, L"", 0, KEY_WRITE, &real_user_) != ERROR_SUCCESS) return false;
        name_ = L"Software\\YinputGuard.LifecycleTest." + std::to_wstring(GetCurrentProcessId()) +
            L"." + std::to_wstring(GetTickCount64());
        DWORD disposition{};
        if (RegCreateKeyExW(real_user_, name_.c_str(), 0, nullptr, REG_OPTION_VOLATILE, KEY_ALL_ACCESS,
                            nullptr, &root_, &disposition) != ERROR_SUCCESS) return false;
        if (disposition != REG_CREATED_NEW_KEY) return false;
        created_ = true;
        HKEY run{};
        const auto status = RegCreateKeyExW(root_, test_run_key, 0, nullptr, REG_OPTION_VOLATILE,
                                            KEY_ALL_ACCESS, nullptr, &run, nullptr);
        if (status != ERROR_SUCCESS) return false;
        RegCloseKey(run);
        redirected_ = RegOverridePredefKey(HKEY_CURRENT_USER, root_) == ERROR_SUCCESS;
        return redirected_;
    }
    ~RegistrySandbox() {
        if (redirected_) require(RegOverridePredefKey(HKEY_CURRENT_USER, nullptr) == ERROR_SUCCESS,
                                 "registry test restores the process HKCU mapping");
        if (created_) require(RegDeleteTreeW(root_, nullptr) == ERROR_SUCCESS,
                              "registry test removes only its volatile sandbox contents");
        if (root_) RegCloseKey(root_);
        if (created_) require(RegDeleteKeyW(real_user_, name_.c_str()) == ERROR_SUCCESS,
                              "registry test removes its unique volatile sandbox root");
        if (real_user_) RegCloseKey(real_user_);
    }
private:
    HKEY real_user_{}, root_{};
    bool created_{}, redirected_{};
    std::wstring name_;
};
struct RegistryValue {
    DWORD type{};
    std::vector<BYTE> bytes;
    bool operator==(const RegistryValue&) const = default;
};
std::optional<RegistryValue> read_sandbox_value(const wchar_t* name) {
    HKEY key{};
    if (RegOpenKeyExW(HKEY_CURRENT_USER, test_run_key, 0, KEY_QUERY_VALUE, &key) != ERROR_SUCCESS) return std::nullopt;
    RegistryValue value;
    DWORD bytes{};
    auto status = RegQueryValueExW(key, name, nullptr, &value.type, nullptr, &bytes);
    if (status == ERROR_SUCCESS) {
        value.bytes.resize(bytes);
        status = RegQueryValueExW(key, name, nullptr, &value.type, value.bytes.data(), &bytes);
        value.bytes.resize(bytes);
    }
    RegCloseKey(key);
    return status == ERROR_SUCCESS ? std::optional<RegistryValue>{std::move(value)} : std::nullopt;
}
bool write_sandbox_value(const wchar_t* name, const std::wstring& text, DWORD type = REG_SZ) {
    HKEY key{};
    if (RegOpenKeyExW(HKEY_CURRENT_USER, test_run_key, 0, KEY_SET_VALUE, &key) != ERROR_SUCCESS) return false;
    const auto status = RegSetValueExW(key, name, 0, type, reinterpret_cast<const BYTE*>(text.c_str()),
                                     static_cast<DWORD>((text.size() + 1) * sizeof(wchar_t)));
    RegCloseKey(key);
    return status == ERROR_SUCCESS;
}
void startup_registry_tests() {
    using namespace yig::win32;
    RegistrySandbox sandbox;
    const bool sandbox_ready = sandbox.start();
    require(sandbox_ready, "startup tests redirect HKCU to a disposable process-only registry sandbox");
    if (!sandbox_ready) return;
    std::wstring error;
    require(startup_enabled(error) == false && error.empty(), "missing tool Run value is a supported disabled state");
    const auto expected_command = L"\"" + self + L"\" --startup";
    require(write_sandbox_value(L"UnrelatedFixture", L"leave this value unchanged"), "startup test creates unrelated sentinel only inside sandbox");
    const auto unrelated = read_sandbox_value(L"UnrelatedFixture");
    require(set_startup_enabled(true, error) && startup_enabled(error) == true,
            "enabling startup stores the supported ordinary startup command");
    const auto original = read_sandbox_value(L"YinputGuard");
    RegistryValue expected{REG_SZ, {}};
    const auto* expected_bytes = reinterpret_cast<const BYTE*>(expected_command.c_str());
    expected.bytes.assign(expected_bytes, expected_bytes + (expected_command.size() + 1) * sizeof(wchar_t));
    require(original == expected, "enabled startup has exact command bytes and REG_SZ type");
    require(set_startup_enabled(false, error) && startup_enabled(error) == false &&
            !read_sandbox_value(L"YinputGuard") && read_sandbox_value(L"UnrelatedFixture") == unrelated,
            "disabling startup removes only the tool value and preserves unrelated values");
    require(set_startup_enabled(true, error) && read_sandbox_value(L"YinputGuard") == original,
            "supported enabled state can be restored byte-for-byte from a boolean snapshot");
    require(write_sandbox_value(L"YinputGuard", L"\"C:\\OtherTool\\different.exe\" --startup"),
            "startup test installs a foreign command only inside sandbox");
    const auto foreign = read_sandbox_value(L"YinputGuard");
    require(!startup_enabled(error).has_value() && !error.empty(),
            "an existing command for another executable is rejected rather than reported disabled");
    require(!set_startup_enabled(false, error) && !error.empty() && read_sandbox_value(L"YinputGuard") == foreign,
            "disabling refuses to delete a pre-existing foreign Run command");
    require(!set_startup_enabled(true, error) && !error.empty() && read_sandbox_value(L"YinputGuard") == foreign,
            "enabling refuses to overwrite a pre-existing foreign Run command");
    write_sandbox_value(L"YinputGuard", L"\"" + self + L"\" --STARTUP");
    require(!startup_enabled(error).has_value() && !error.empty(),
            "different argument casing is not misclassified as a working startup command");
    write_sandbox_value(L"YinputGuard", expected_command, REG_EXPAND_SZ);
    const auto different_type = read_sandbox_value(L"YinputGuard");
    require(!startup_enabled(error).has_value() && !set_startup_enabled(false, error) &&
            read_sandbox_value(L"YinputGuard") == different_type,
            "unsupported Run value types are rejected without loss of the original value");
}
}

int wmain(int argc, wchar_t** argv) {
    using namespace yig;
    using namespace yig::win32;
    using namespace std::chrono_literals;
    if (argc == 6 && std::wstring_view(argv[1]) == L"--fixture") {
        if (std::wstring_view(argv[4]) != L"--handoff") return 20;
        const std::wstring_view behavior(argv[2]);
        std::wstring error;
        auto lease = InstanceLease::create(error, argv[3]);
        RuntimeSnapshot restored;
        bool active{};
        int candidate_release_checks{};
        if (behavior == L"duplicate") return lease.acquire(std::chrono::milliseconds(0), error) ? 40 : 0;
        if (behavior == L"silent") Sleep(200);
        ControlCallbacks callbacks{
            [&] { active = false; },
            [&](const RuntimeSnapshot& snapshot, std::wstring&) {
                if (!lease.owns_control()) return false;
                if (behavior == L"never-activate") ExitProcess(41);
                if (behavior == L"crash") ExitProcess(32);
                if (behavior == L"slow") Sleep(700);
                if (behavior == L"reject" || behavior == L"unquiet") return false;
                if (behavior == L"empty") {
                    if (snapshot.target || snapshot.paused) return false;
                } else if (behavior == L"english") {
                    if (snapshot.target != Mode::english || snapshot.paused) return false;
                } else if (snapshot.target != Mode::chinese || !snapshot.paused) return false;
                active = true;
                return true;
            },
            [&](std::wstring& release_error) {
                ++candidate_release_checks;
                if (active || !lease.owns_control()) ExitProcess(42);
                if (behavior == L"unquiet") {
                    release_error = L"fixture remote IMM operation has not returned";
                    return false;
                }
                return true;
            }};
        const bool accepted = accept_handoff(argv[5], lease, callbacks, restored, error, 3000ms);
        if (accepted) {
            if (!active || !lease.owns_control()) return 31;
            Sleep(100);
            callbacks.freeze();
        }
        if (behavior == L"unquiet") {
            return !accepted && !active && lease.owns_control() && candidate_release_checks == 1 ? 33 : 43;
        }
        return accepted ? 0 : 30;
    }
    std::wstring error;
    self = executable_path(error);
    fixture_key = L"YinputGuard.LifecycleTest." + std::to_wstring(GetCurrentProcessId());
    const auto ordinary = parse_startup_arguments({});
    require(ordinary.error.empty() && !ordinary.startup && !ordinary.handoff,
            "ordinary startup never requests elevation or a restored target");
    const std::wstring_view startup[]{L"--startup"};
    require(parse_startup_arguments(startup).startup, "startup option is parsed explicitly");
    const std::wstring_view settings[]{L"--settings"};
    const auto settings_arguments = parse_startup_arguments(settings);
    require(settings_arguments.settings && !settings_arguments.startup && !settings_arguments.handoff && settings_arguments.error.empty(),
            "settings entry requests only the ordinary settings dialog");
    const std::wstring_view bad[]{L"--handoff", L"../../arbitrary"};
    require(!parse_startup_arguments(bad).error.empty(), "handoff name rejects paths and arbitrary object names");
    const std::wstring_view conflict[]{L"--startup", L"--handoff", L"00112233-4455-6677-8899-aabbccddeeff"};
    require(!parse_startup_arguments(conflict).error.empty(), "startup and handoff flags cannot be mixed");
    require(quote_argument(L"C:\\a b\\") == L"\"C:\\a b\\\\\"", "command line quoting preserves a trailing backslash");
    auto identity = current_identity(error);
    require(identity && same_user_session(*identity, *identity) && same_executable(*identity, *identity),
            "OS identity supplies SID session privilege and executable metadata");
    auto lease = InstanceLease::create(error, fixture_key);
    require(lease.acquire(0ms, error), "first instance acquires exclusive control");
    if (!lease.owns_control() || !identity) return 2;
    {
        auto duplicate = fixture_launch(L"--handoff 00112233-4455-6677-8899-aabbccddeeff", L"duplicate");
        UniqueHandle handle(duplicate.process);
        require(duplicate.started && join_fixture() == 0, "a separate ordinary process cannot acquire an occupied session lease");
    }
    {
        auto expired = fixture_launch(L"--handoff 00112233-4455-6677-8899-aabbccddeeff", L"ok");
        UniqueHandle handle(expired.process);
        require(expired.started && join_fixture() == 30 && lease.owns_control(),
                "expired or invented handoff cannot activate or fall back to normal startup");
    }
    bool original_active = true;
    int freeze_count{}, restore_count{};
    ControlCallbacks callbacks{
        [&] { original_active = false; ++freeze_count; },
        [&](const RuntimeSnapshot& snapshot, std::wstring&) {
            ++restore_count;
            original_active = lease.owns_control() && snapshot.target == Mode::chinese && snapshot.paused;
            return original_active;
        }};
    const RuntimeSnapshot snapshot{Mode::chinese, true};
    const HandoffTimeouts timeouts{1500ms, 1000ms, 1000ms};
    auto unchanged = restart_with_privilege(identity->elevated, snapshot, lease, callbacks, timeouts);
    require(unchanged.status == HandoffStatus::kept_original && unchanged.error.empty() &&
            original_active && freeze_count == 0, "requesting current privilege never launches a replacement or UAC");
    InstanceLease no_lease;
    unchanged = restart_with_privilege(!identity->elevated, snapshot, no_lease, callbacks, timeouts);
    require(unchanged.status == HandoffStatus::paused_error && !unchanged.error.empty(),
            "an instance without control cannot initiate a privilege change");
    auto result = perform_handoff(identity->elevated, snapshot, lease, callbacks,
        [](std::wstring_view) { return CandidateLaunch{false, true, ERROR_CANCELLED, {}, nullptr}; }, timeouts);
    require(result.status == HandoffStatus::kept_original && result.cancelled && original_active &&
            lease.owns_control() && freeze_count == 0, "UAC cancellation leaves original controls untouched");
    result = perform_handoff(identity->elevated, snapshot, lease, callbacks,
        [](std::wstring_view) { return CandidateLaunch{false, false, ERROR_FILE_NOT_FOUND, {}, nullptr}; }, timeouts);
    require(result.status == HandoffStatus::kept_original && !result.error.empty() && original_active &&
            freeze_count == 0, "launch failure leaves original controls untouched and reports an error");
    result = perform_handoff(!identity->elevated, snapshot, lease, callbacks,
        [](std::wstring_view args) { return fixture_launch(args, L"ok"); }, timeouts);
    const auto rejected_exit = join_fixture();
    require(result.status == HandoffStatus::kept_original && original_active && freeze_count == 0 && rejected_exit == 30,
            "candidate with wrong actual elevation never receives control");
    result = perform_handoff(identity->elevated, snapshot, lease, callbacks,
        [](std::wstring_view args) { return fixture_launch(args, L"reject"); }, timeouts);
    const auto failed_exit = join_fixture();
    require(result.status == HandoffStatus::kept_original && original_active && lease.owns_control() &&
            freeze_count == 1 && restore_count == 1 && failed_exit == 30, "activation failure cancels candidate and restores exclusive original control");
    result = perform_handoff(identity->elevated, snapshot, lease, callbacks,
        [](std::wstring_view args) { return fixture_launch(args, L"slow"); }, {1500ms, 50ms, 50ms});
    require(result.status == HandoffStatus::paused_error && !original_active && !lease.owns_control() &&
            restore_count == 1, "unconfirmed candidate shutdown cannot resume the old controller");
    require(join_fixture() == 30, "late activation observes cancellation and exits without a committed controller");
    require(lease.acquire(500ms, error), "timed out candidate eventually cancels and releases its lease");
    callbacks.activate(snapshot, error);
    result = perform_handoff(identity->elevated, snapshot, lease, callbacks,
        [](std::wstring_view args) { return fixture_launch(args, L"ok"); }, timeouts);
    require(result.status == HandoffStatus::switched && !original_active && !lease.owns_control(),
            "successful handoff freezes original and confirms candidate activation with restored snapshot");
    require(join_fixture() == 0, "successfully committed candidate retains control until its orderly shutdown");
    require(lease.acquire(500ms, error), "candidate process exit releases the session lease");
    result = perform_handoff(identity->elevated, RuntimeSnapshot{Mode::english, false}, lease, callbacks,
        [](std::wstring_view args) { return fixture_launch(args, L"english"); }, timeouts);
    const auto english_exit = join_fixture();
    require(result.status == HandoffStatus::switched && english_exit == 0,
            "English target and unpaused state survive a one-time handoff");
    require(lease.acquire(500ms, error), "English fixture releases control on exit");
    result = perform_handoff(identity->elevated, RuntimeSnapshot{}, lease, callbacks,
        [](std::wstring_view args) { return fixture_launch(args, L"empty"); }, timeouts);
    const auto empty_exit = join_fixture();
    require(result.status == HandoffStatus::switched && empty_exit == 0,
            "an unchosen target stays unchosen rather than being converted to English");
    require(lease.acquire(500ms, error), "empty-target fixture releases control on exit");
    callbacks.activate(snapshot, error);
    const int before_silent = freeze_count;
    result = perform_handoff(identity->elevated, snapshot, lease, callbacks,
        [](std::wstring_view args) { return fixture_launch(args, L"silent"); }, {20ms, 1000ms, 1000ms});
    const auto silent_exit = join_fixture();
    require(result.status == HandoffStatus::kept_original && original_active && lease.owns_control() &&
            freeze_count == before_silent && silent_exit == 30,
            "ready timeout leaves original controls active and a delayed candidate fails closed");
    result = perform_handoff(identity->elevated, snapshot, lease, callbacks,
        [](std::wstring_view args) { return fixture_launch(args, L"crash"); }, timeouts);
    const auto crash_exit = join_fixture();
    require(result.status == HandoffStatus::paused_error && !original_active && lease.owns_control() && crash_exit == 32,
            "candidate death cannot prove remote operations stopped even after reclaiming the abandoned mutex");
    callbacks.activate(snapshot, error);
    const ControlCallbacks failed_restore{callbacks.freeze,
        [](const RuntimeSnapshot&, std::wstring& restore_error) {
            restore_error = L"fixture hotkey registration failure"; return false;
        }};
    result = perform_handoff(identity->elevated, snapshot, lease, failed_restore,
        [](std::wstring_view args) { return fixture_launch(args, L"reject"); }, timeouts);
    const auto failed_restore_exit = join_fixture();
    require(result.status == HandoffStatus::paused_error && !original_active && lease.owns_control() &&
            !result.error.empty() && failed_restore_exit == 30,
            "failed old-instance reactivation stays paused despite having regained the mutex");
    callbacks.activate(snapshot, error);
    int release_checks{};
    bool frozen_at_check{}, owned_at_check{};
    const int before_unquiet_restore = restore_count;
    const ControlCallbacks original_unquiet{callbacks.freeze, callbacks.activate,
        [&](std::wstring& release_error) {
            ++release_checks;
            frozen_at_check = !original_active;
            owned_at_check = lease.owns_control();
            release_error = L"fixture original remote operation has not returned";
            return false;
        }};
    result = perform_handoff(identity->elevated, snapshot, lease, original_unquiet,
        [](std::wstring_view args) { return fixture_launch(args, L"never-activate"); }, timeouts);
    const auto dormant_exit = join_fixture();
    require(result.status == HandoffStatus::paused_error && !original_active && lease.owns_control() &&
            release_checks == 1 && frozen_at_check && owned_at_check && restore_count == before_unquiet_restore &&
            !result.error.empty() && dormant_exit == 30,
            "unquiet original retains its lease after freeze and cancels dormant candidate without any reactivation");
    callbacks.activate(snapshot, error);
    const int before_candidate_unquiet_restore = restore_count;
    result = perform_handoff(identity->elevated, snapshot, lease, callbacks,
        [](std::wstring_view args) { return fixture_launch(args, L"unquiet"); }, timeouts);
    const auto unquiet_exit = join_fixture();
    require(result.status == HandoffStatus::paused_error && !original_active && lease.owns_control() &&
            restore_count == before_candidate_unquiet_restore && !result.error.empty() && unquiet_exit == 33,
            "unquiet candidate retains its lease until exit and old instance never treats exit as proof of remote quiescence");
    callbacks.activate(snapshot, error);
    const ControlCallbacks original_quiet{callbacks.freeze, callbacks.activate,
        [&](std::wstring&) {
            ++release_checks;
            frozen_at_check = !original_active;
            owned_at_check = lease.owns_control();
            return true;
        }};
    result = perform_handoff(identity->elevated, snapshot, lease, original_quiet,
        [](std::wstring_view args) { return fixture_launch(args, L"ok"); }, timeouts);
    const auto quiet_exit = join_fixture();
    require(result.status == HandoffStatus::switched && !original_active && !lease.owns_control() &&
            release_checks == 2 && frozen_at_check && owned_at_check && quiet_exit == 0,
            "positive quiescence check runs after freeze and before successful lease transfer");
    require(lease.acquire(500ms, error), "quiescence fixture releases control on exit");
    startup_registry_tests();
    std::cout << "RESULT " << (checks - failures) << " passed, " << failures << " failed\n";
    return failures == 0 ? 0 : 1;
}
