// Exercise the actual settings entry point against an isolated HKCU. No real
// startup entry, controller lease, input hook, or external application is used.
#define YIG_APPLICATION_TESTS
#include "../src/app/main.cpp"
#include <sddl.h>
#include <iostream>

namespace {
int checks{}, failures{};
void require(bool value, const char* name) {
    ++checks;
    if (!value) ++failures;
    std::cout << (value ? "PASS " : "FAIL ") << name << '\n';
}
constexpr wchar_t run_key[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
constexpr wchar_t old_command[] = L"\"C:\\Old Version\\YinputGuard.exe\" --startup";
constexpr wchar_t changed_command[] = L"\"D:\\Another Version\\YinputGuard.exe\" --startup";
constexpr int autostart_id = 1006, diagnostics_id = 1007;
constexpr int startup_command_id = 1013, startup_repair_id = 1014;
class RegistrySandbox {
public:
    bool start() {
        if (RegOpenKeyExW(HKEY_CURRENT_USER, L"", 0, KEY_WRITE, &user_) != ERROR_SUCCESS) return false;
        name_ = L"Software\\YinputGuard.StartupTest." + std::to_wstring(GetCurrentProcessId()) +
            L"." + std::to_wstring(GetTickCount64());
        DWORD disposition{};
        if (RegCreateKeyExW(user_, name_.c_str(), 0, nullptr, REG_OPTION_VOLATILE,
                            KEY_ALL_ACCESS, nullptr, &root_, &disposition) != ERROR_SUCCESS) return false;
        if (disposition != REG_CREATED_NEW_KEY) return false;
        created_ = true;
        if (RegCreateKeyExW(root_, run_key, 0, nullptr, REG_OPTION_VOLATILE,
                            KEY_ALL_ACCESS, nullptr, &run_, nullptr) != ERROR_SUCCESS) return false;
        redirected_ = RegOverridePredefKey(HKEY_CURRENT_USER, root_) == ERROR_SUCCESS;
        return redirected_;
    }
    ~RegistrySandbox() {
        restore_access();
        if (redirected_) require(RegOverridePredefKey(HKEY_CURRENT_USER, nullptr) == ERROR_SUCCESS,
                                 "restore the process HKCU mapping");
        if (run_) RegCloseKey(run_);
        if (created_) require(RegDeleteTreeW(root_, nullptr) == ERROR_SUCCESS, "remove only the volatile test keys");
        if (root_) RegCloseKey(root_);
        if (created_) require(RegDeleteKeyW(user_, name_.c_str()) == ERROR_SUCCESS, "remove the unique sandbox root");
        if (user_) RegCloseKey(user_);
    }
    bool write(std::wstring_view command, DWORD type = REG_SZ, const wchar_t* name = L"YinputGuard") const {
        const std::wstring terminated(command);
        return RegSetValueExW(run_, name, 0, type, reinterpret_cast<const BYTE*>(terminated.c_str()),
            static_cast<DWORD>((terminated.size() + 1) * sizeof(wchar_t))) == ERROR_SUCCESS;
    }
    std::wstring read(const wchar_t* name = L"YinputGuard") const {
        std::wstring text(32768, L'\0');
        DWORD size = static_cast<DWORD>(text.size() * sizeof(wchar_t));
        if (RegQueryValueExW(run_, name, nullptr, nullptr, reinterpret_cast<BYTE*>(text.data()), &size) != ERROR_SUCCESS)
            return {};
        text.resize(size / sizeof(wchar_t) - 1);
        return text;
    }
    bool deny_access(DWORD access) {
        DWORD size{};
        RegGetKeySecurity(run_, DACL_SECURITY_INFORMATION, nullptr, &size);
        security_.resize(size);
        if (RegGetKeySecurity(run_, DACL_SECURITY_INFORMATION, security_.data(), &size) != ERROR_SUCCESS) return false;
        const auto sddl = access == KEY_QUERY_VALUE ? L"D:(D;;0x1;;;WD)(A;;KA;;;WD)" : L"D:(D;;0x2;;;WD)(A;;KA;;;WD)";
        PSECURITY_DESCRIPTOR denied{};
        if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl, SDDL_REVISION_1, &denied, nullptr)) return false;
        const auto result = RegSetKeySecurity(run_, DACL_SECURITY_INFORMATION, denied);
        LocalFree(denied);
        return result == ERROR_SUCCESS;
    }
    void restore_access() {
        if (!security_.empty()) {
            require(RegSetKeySecurity(run_, DACL_SECURITY_INFORMATION, security_.data()) == ERROR_SUCCESS,
                    "restore only the sandbox Run key access rights");
            security_.clear();
        }
    }
private:
    HKEY user_{}, root_{}, run_{};
    bool created_{}, redirected_{};
    std::wstring name_;
    std::vector<BYTE> security_;
};
enum class Action { cancel, save_other, repair_cancel, stale_repair, denied_repair, disable, unavailable };
Action action{};
RegistrySandbox* registry{};
bool saw_dialog{}, conflict_visible{}, repaired{}, stale_preserved{}, startup_disabled{};
int save_errors{};
std::wstring text_of(HWND dialog, int id) {
    const auto item = GetDlgItem(dialog, id);
    const int size = GetWindowTextLengthW(item);
    std::wstring text(static_cast<std::size_t>(size) + 1, L'\0');
    text.resize(GetWindowTextW(item, text.data(), size + 1));
    return text;
}
void CALLBACK inspect(HWND dialog, UINT, UINT_PTR timer, DWORD) {
    KillTimer(dialog, timer);
    saw_dialog = true;
    const auto repair = GetDlgItem(dialog, startup_repair_id);
    const auto automatic = GetDlgItem(dialog, autostart_id);
    conflict_visible = text_of(dialog, startup_command_id) == old_command &&
        repair && IsWindowEnabled(repair) && !IsWindowEnabled(automatic);
    startup_disabled = !IsWindowEnabled(automatic) && !IsWindowEnabled(repair);
    if (action == Action::repair_cancel || action == Action::stale_repair || action == Action::denied_repair) {
        if (action == Action::stale_repair) registry->write(changed_command);
        SendMessageW(dialog, WM_COMMAND, MAKEWPARAM(startup_repair_id, BN_CLICKED), 0);
        repaired = IsDlgButtonChecked(dialog, autostart_id) == BST_CHECKED &&
            IsWindowEnabled(automatic) && !IsWindowEnabled(repair);
        stale_preserved = registry->read() == changed_command &&
            text_of(dialog, startup_command_id) == changed_command;
    }
    if (action == Action::save_other || action == Action::unavailable)
        CheckDlgButton(dialog, diagnostics_id, BST_CHECKED);
    if (action == Action::disable) CheckDlgButton(dialog, autostart_id, BST_UNCHECKED);
    const bool save = action == Action::save_other || action == Action::disable || action == Action::unavailable;
    SendMessageW(dialog, WM_COMMAND, MAKEWPARAM(save ? IDOK : IDCANCEL, BN_CLICKED), 0);
}
LRESULT CALLBACK hook(int code, WPARAM wparam, LPARAM lparam) {
    if (code == HCBT_ACTIVATE) {
        wchar_t title[64]{};
        const auto window = reinterpret_cast<HWND>(wparam);
        GetWindowTextW(window, title, static_cast<int>(std::size(title)));
        if (std::wstring_view(title) == L"YinputGuard 设置") SetTimer(window, 1, 1, inspect);
        if (std::wstring_view(title) == L"设置未完整保存") {
            SetTimer(window, 1, 1, [](HWND box, UINT, UINT_PTR timer, DWORD) {
                KillTimer(box, timer);
                // Activation may be delivered more than once for one box.
                // Count the actual dismissal, not focus notifications.
                ++save_errors;
                EndDialog(box, IDOK);
            });
        }
    }
    return CallNextHookEx(nullptr, code, wparam, lparam);
}
struct ApplicationChecks {
    static void run(const std::filesystem::path& directory, RegistrySandbox& sandbox) {
        Application app;
        app.directory_ = directory;
        app.paused_ = true;
        app.settings_.modifiers = MOD_CONTROL | MOD_ALT | MOD_SHIFT;
        app.settings_.key = VK_F9;
        app.window_ = CreateWindowExW(0, L"STATIC", L"Startup settings test", 0,
            0, 0, 0, 0, HWND_MESSAGE, nullptr, GetModuleHandleW(nullptr), nullptr);
        app.hotkey_ = std::make_unique<win32::Hotkey>(app.window_);
        std::wstring error;
        app.lease_ = win32::InstanceLease::create(error, L"YinputGuard.StartupTest." + std::to_wstring(GetCurrentProcessId()));
        require(app.window_ && app.lease_.acquire(std::chrono::milliseconds(0), error), "create an isolated paused controller");
        if (!app.window_ || !app.lease_.owns_control()) return;
        auto open = [&](Action next) {
            action = next;
            saw_dialog = conflict_visible = repaired = stale_preserved = startup_disabled = false;
            app.settings();
        };
        require(sandbox.write(L"untouched", REG_SZ, L"UnrelatedFixture") && sandbox.write(old_command),
                "seed the old startup path only inside the sandbox");
        open(Action::cancel);
        require(saw_dialog && conflict_visible, "old startup path does not block settings and exposes an explicit repair action");
        require(sandbox.read() == old_command && !std::filesystem::exists(directory / L"YinputGuard.ini"),
                "opening and cancelling settings preserves the old startup command and preferences");
        open(Action::save_other);
        require(saw_dialog && app.settings_.diagnostics && sandbox.read() == old_command,
                "other preferences can be saved without replacing the old startup command");
        open(Action::repair_cancel);
        const auto expected = L"\"" + win32::executable_path(error) + L"\" --startup";
        require(saw_dialog && repaired && sandbox.read() == expected,
                "one click registers the current executable and survives cancelling other settings");
        require(sandbox.read(L"UnrelatedFixture") == L"untouched", "repair preserves unrelated Run values");
        const auto ini = directory / L"YinputGuard.ini";
        const DWORD attributes = GetFileAttributesW(ini.c_str());
        require(attributes != INVALID_FILE_ATTRIBUTES && SetFileAttributesW(ini.c_str(), attributes | FILE_ATTRIBUTE_READONLY),
                "make only the fixture settings file read-only");
        open(Action::disable);
        require(saw_dialog && save_errors == 1, "failed preference save displays one error dialog");
        require(sandbox.read() == expected,
                "a failed preference save rolls the checkbox change back to the repaired startup command");
        require(SetFileAttributesW(ini.c_str(), attributes), "restore the fixture settings attributes");
        open(Action::disable);
        require(saw_dialog && sandbox.read().empty(), "reopening after repair supports the ordinary disable action");
        require(sandbox.write(old_command), "restore the old-path fixture for a concurrent edit");
        open(Action::stale_repair);
        require(saw_dialog && stale_preserved && !repaired,
                "repair refuses a startup command changed since display and refreshes the displayed path");
        require(sandbox.write(old_command) && sandbox.deny_access(KEY_SET_VALUE), "deny writes only to the sandbox Run key");
        open(Action::denied_repair);
        require(saw_dialog && conflict_visible && !repaired && sandbox.read() == old_command,
                "a denied update leaves the old startup entry intact and never reports success");
        sandbox.restore_access();
        require(sandbox.deny_access(KEY_QUERY_VALUE), "deny queries only to the sandbox Run key");
        app.settings_.diagnostics = false;
        open(Action::unavailable);
        require(saw_dialog && startup_disabled && app.settings_.diagnostics,
                "a registry read failure still permits opening settings and saving other preferences");
        sandbox.restore_access();
        require(sandbox.write(old_command, REG_BINARY), "seed an unsupported registry value");
        app.settings_.diagnostics = false;
        open(Action::unavailable);
        require(saw_dialog && startup_disabled && app.settings_.diagnostics && sandbox.read() == old_command,
                "unreadable startup configuration only disables startup controls, not other settings");
        const auto embedded_null = std::wstring(old_command) + L'\0' + L"unexpected suffix";
        require(sandbox.write(embedded_null), "seed a malformed command with an embedded NUL");
        open(Action::unavailable);
        require(saw_dialog && startup_disabled && sandbox.read() == embedded_null,
                "malformed command cannot be displayed as a truncated valid repair candidate");
        app.cleanup();
    }
};
}
int wmain(int argc, wchar_t** argv) {
    std::cout << std::unitbuf;
    if (argc != 2 || !std::filesystem::path(argv[1]).is_absolute()) return 2;
    {
        RegistrySandbox sandbox;
        if (!sandbox.start()) { std::cerr << "Cannot isolate HKCU\n"; return 2; }
        registry = &sandbox;
        const auto handle = SetWindowsHookExW(WH_CBT, hook, nullptr, GetCurrentThreadId());
        if (!handle) return 2;
        const auto directory = std::filesystem::path(argv[1]) /
            (std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetTickCount64()));
        std::filesystem::create_directories(directory);
        ApplicationChecks::run(directory, sandbox);
        UnhookWindowsHookEx(handle);
    }
    std::cout << "RESULT " << checks - failures << " passed, " << failures << " failed\n";
    return failures ? 1 : 0;
}
