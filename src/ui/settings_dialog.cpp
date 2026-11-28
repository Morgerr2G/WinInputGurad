#include "ui/settings_dialog.h"
#include "ui/exclusion_dialog.h"
#include <algorithm>
#include <string_view>
#include <vector>

namespace yig::ui {
namespace {
constexpr WORD ctrl_id = 1001, alt_id = 1002, shift_id = 1003, win_id = 1004;
constexpr WORD key_id = 1005, autostart_id = 1006, diagnostics_id = 1007, admin_id = 1008;
constexpr WORD status_id = 1009, exclusions_id = 1010, executable_exclusions_id = 1011;
constexpr WORD startup_status_id = 1012, startup_command_id = 1013, startup_repair_id = 1014;
constexpr WORD static_class = 0x0082, button_class = 0x0080, combo_class = 0x0085, edit_class = 0x0081;

// A standard dialog template uses dialog units, so Windows scales the font,
// controls and spacing together. No pixel-sized controls or custom painting.
class DialogTemplate {
public:
    DialogTemplate() {
        dword(WS_POPUP | WS_CAPTION | WS_SYSMENU | DS_MODALFRAME | DS_SETFONT);
        dword(WS_EX_CONTROLPARENT);
        word(0); // Control count, patched by control().
        word(0); word(0); word(400); word(312);
        word(0); word(0);
        string(L"YinputGuard 设置");
        word(9);
        string(L"Microsoft YaHei UI");
    }
    void control(WORD kind, WORD id, std::wstring_view title, DWORD style,
                 short x, short y, short width, short height) {
        if (words_.size() % 2) word(0); // DLGITEMTEMPLATE is DWORD aligned.
        dword(WS_CHILD | WS_VISIBLE | style);
        dword(0);
        word(static_cast<WORD>(x)); word(static_cast<WORD>(y));
        word(static_cast<WORD>(width)); word(static_cast<WORD>(height));
        word(id);
        word(0xffff); word(kind);
        string(title);
        word(0);
        ++words_[4];
    }
    const DLGTEMPLATE* data() const noexcept {
        return reinterpret_cast<const DLGTEMPLATE*>(words_.data());
    }
private:
    void word(WORD value) { words_.push_back(value); }
    void dword(DWORD value) {
        word(static_cast<WORD>(value & 0xffff));
        word(static_cast<WORD>(value >> 16));
    }
    void string(std::wstring_view value) {
        for (const wchar_t character : value) word(static_cast<WORD>(character));
        word(0);
    }
    std::vector<WORD> words_;
};

DialogTemplate make_template() {
    DialogTemplate dialog;
    dialog.control(static_class, 0xffff,
        L"设置切换中英文的快捷键，以及启动和诊断选项。\r\n主设置点“保存”生效；名单独立保存，启动路径更新即时生效。",
        SS_LEFT, 12, 8, 376, 24);
    dialog.control(button_class, 0xffff, L"切换快捷键", BS_GROUPBOX, 10, 35, 380, 62);
    dialog.control(button_class, ctrl_id, L"Ctrl(&C)", BS_AUTOCHECKBOX | WS_TABSTOP | WS_GROUP, 20, 49, 64, 12);
    dialog.control(button_class, alt_id, L"Alt(&A)", BS_AUTOCHECKBOX | WS_TABSTOP, 110, 49, 64, 12);
    dialog.control(button_class, shift_id, L"Shift(&H)", BS_AUTOCHECKBOX | WS_TABSTOP, 200, 49, 64, 12);
    dialog.control(button_class, win_id, L"Win(&W)", BS_AUTOCHECKBOX | WS_TABSTOP, 290, 49, 64, 12);
    dialog.control(static_class, 0xffff, L"主键(&K)：", SS_LEFT, 20, 69, 45, 12);
    dialog.control(combo_class, key_id, L"", CBS_DROPDOWNLIST | WS_VSCROLL | WS_TABSTOP, 66, 66, 156, 144);
    dialog.control(static_class, 0xffff, L"至少选择一个修饰键；F12 为系统保留键。", SS_LEFT, 20, 85, 296, 10);
    dialog.control(button_class, 0xffff, L"启动与诊断", BS_GROUPBOX, 10, 103, 380, 82);
    dialog.control(button_class, autostart_id, L"登录 Windows 后自动启动(&L)",
                   BS_AUTOCHECKBOX | WS_TABSTOP | WS_GROUP, 20, 118, 240, 12);
    dialog.control(button_class, diagnostics_id, L"启用诊断记录(&D)",
                   BS_AUTOCHECKBOX | WS_TABSTOP, 270, 118, 110, 12);
    dialog.control(static_class, startup_status_id, L"", SS_LEFT, 20, 135, 360, 22);
    dialog.control(edit_class, startup_command_id, L"", ES_READONLY | ES_MULTILINE | ES_AUTOVSCROLL |
                   WS_BORDER | WS_VSCROLL | WS_TABSTOP, 20, 159, 224, 20);
    dialog.control(button_class, startup_repair_id, L"更新为当前程序(&U)", BS_PUSHBUTTON | WS_TABSTOP,
                   252, 159, 128, 20);
    dialog.control(button_class, 0xffff, L"管理员兼容", BS_GROUPBOX, 10, 191, 380, 56);
    dialog.control(button_class, admin_id, L"以管理员权限运行（需重启确认）(&M)",
                   BS_AUTOCHECKBOX | WS_TABSTOP | WS_GROUP, 20, 206, 360, 12);
    dialog.control(static_class, status_id, L"", SS_LEFT, 20, 222, 360, 20);
    dialog.control(button_class, exclusions_id, L"进程名名单…(&P)", BS_PUSHBUTTON | WS_TABSTOP | WS_GROUP,
                   12, 253, 183, 19);
    dialog.control(button_class, executable_exclusions_id, L"可执行文件名单…(&E)", BS_PUSHBUTTON | WS_TABSTOP,
                   203, 253, 183, 19);
    dialog.control(button_class, IDOK, L"保存(&S)", BS_DEFPUSHBUTTON | WS_TABSTOP | WS_GROUP,
                   254, 282, 62, 19);
    dialog.control(button_class, IDCANCEL, L"取消", BS_PUSHBUTTON | WS_TABSTOP,
                   324, 282, 62, 19);
    return dialog;
}

struct DialogState {
    SettingsDraft draft;
    win32::StartupRegistration& startup;
    std::filesystem::path exclusion_path;
    std::filesystem::path executable_exclusion_path;
    bool failed{};
};

void populate_startup(HWND dialog, const win32::StartupRegistration& startup) {
    const auto enabled = startup.enabled();
    EnableWindow(GetDlgItem(dialog, autostart_id), enabled.has_value());
    CheckDlgButton(dialog, autostart_id, enabled.value_or(false) ? BST_CHECKED : BST_UNCHECKED);
    EnableWindow(GetDlgItem(dialog, startup_repair_id), startup.state == win32::StartupState::conflict);
    SetDlgItemTextW(dialog, startup_command_id, startup.command.c_str());
    const auto message = startup.state == win32::StartupState::current ? L"现有自启动命令（当前程序）：" :
        startup.state == win32::StartupState::disabled ? L"尚未设置自启动。勾选上方选项并保存后启用。" : startup.problem.c_str();
    SetDlgItemTextW(dialog, startup_status_id, message);
}

void center_dialog(HWND dialog) {
    const auto owner = GetWindow(dialog, GW_OWNER);
    const auto anchor = owner && IsWindowVisible(owner) ? owner : GetForegroundWindow();
    MONITORINFO monitor{sizeof(MONITORINFO)};
    RECT bounds{};
    if (!GetMonitorInfoW(MonitorFromWindow(anchor, MONITOR_DEFAULTTONEAREST), &monitor) ||
        !GetWindowRect(dialog, &bounds)) return;
    const LONG width = bounds.right - bounds.left;
    const LONG height = bounds.bottom - bounds.top;
    const LONG x = monitor.rcWork.left + std::max<LONG>(0, (monitor.rcWork.right - monitor.rcWork.left - width) / 2);
    const LONG y = monitor.rcWork.top + std::max<LONG>(0, (monitor.rcWork.bottom - monitor.rcWork.top - height) / 2);
    SetWindowPos(dialog, nullptr, x, y, 0, 0, SWP_NOZORDER | SWP_NOSIZE | SWP_NOACTIVATE);
}

bool populate(HWND dialog, const DialogState& state) {
    const auto& settings = state.draft.settings;
    CheckDlgButton(dialog, ctrl_id, settings.modifiers & MOD_CONTROL ? BST_CHECKED : BST_UNCHECKED);
    CheckDlgButton(dialog, alt_id, settings.modifiers & MOD_ALT ? BST_CHECKED : BST_UNCHECKED);
    CheckDlgButton(dialog, shift_id, settings.modifiers & MOD_SHIFT ? BST_CHECKED : BST_UNCHECKED);
    CheckDlgButton(dialog, win_id, settings.modifiers & MOD_WIN ? BST_CHECKED : BST_UNCHECKED);
    populate_startup(dialog, state.startup);
    CheckDlgButton(dialog, diagnostics_id, settings.diagnostics ? BST_CHECKED : BST_UNCHECKED);
    CheckDlgButton(dialog, admin_id, state.draft.admin_compatibility ? BST_CHECKED : BST_UNCHECKED);
    EnableWindow(GetDlgItem(dialog, exclusions_id), !state.exclusion_path.empty());
    EnableWindow(GetDlgItem(dialog, executable_exclusions_id), !state.executable_exclusion_path.empty());
    SetDlgItemTextW(dialog, status_id, state.draft.admin_compatibility ?
        L"当前：管理员权限。\r\n取消勾选后，将请求以普通权限重新启动。" :
        L"当前：普通权限。\r\n开启后可兼容以管理员身份运行的应用。" );
    const auto combo = GetDlgItem(dialog, key_id);
    const auto add_key = [&](UINT key, const wchar_t* label) {
        const auto index = SendMessageW(combo, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(label));
        if (index == CB_ERR || index == CB_ERRSPACE) return false;
        if (SendMessageW(combo, CB_SETITEMDATA, static_cast<WPARAM>(index), key) == CB_ERR) return false;
        if (key == settings.key) SendMessageW(combo, CB_SETCURSEL, static_cast<WPARAM>(index), 0);
        return true;
    };
    if (!add_key(VK_SPACE, L"Space（空格）")) return false;
    for (UINT key = 'A'; key <= 'Z'; ++key) {
        const wchar_t label[]{static_cast<wchar_t>(key), 0};
        if (!add_key(key, label)) return false;
    }
    for (UINT key = '0'; key <= '9'; ++key) {
        const wchar_t label[]{static_cast<wchar_t>(key), 0};
        if (!add_key(key, label)) return false;
    }
    for (UINT key = VK_F1; key <= VK_F11; ++key) {
        const auto label = L"F" + std::to_wstring(key - VK_F1 + 1);
        if (!add_key(key, label.c_str())) return false;
    }
    return true;
}

bool collect(HWND dialog, DialogState& state) {
    const auto combo = GetDlgItem(dialog, key_id);
    const auto index = SendMessageW(combo, CB_GETCURSEL, 0, 0);
    const auto key = index == CB_ERR ? CB_ERR : SendMessageW(combo, CB_GETITEMDATA, static_cast<WPARAM>(index), 0);
    storage::Settings settings;
    settings.modifiers = 0;
    if (IsDlgButtonChecked(dialog, ctrl_id) == BST_CHECKED) settings.modifiers |= MOD_CONTROL;
    if (IsDlgButtonChecked(dialog, alt_id) == BST_CHECKED) settings.modifiers |= MOD_ALT;
    if (IsDlgButtonChecked(dialog, shift_id) == BST_CHECKED) settings.modifiers |= MOD_SHIFT;
    if (IsDlgButtonChecked(dialog, win_id) == BST_CHECKED) settings.modifiers |= MOD_WIN;
    settings.key = key == CB_ERR ? 0 : static_cast<UINT>(key);
    settings.autostart = state.startup.enabled().has_value() ?
        IsDlgButtonChecked(dialog, autostart_id) == BST_CHECKED : state.draft.settings.autostart;
    settings.diagnostics = IsDlgButtonChecked(dialog, diagnostics_id) == BST_CHECKED;
    std::wstring error;
    if (!storage::validate_settings(settings, error)) {
        MessageBoxW(dialog, error.c_str(), L"无法保存设置", MB_OK | MB_ICONWARNING);
        return false;
    }
    state.draft.settings = settings;
    state.draft.admin_compatibility = IsDlgButtonChecked(dialog, admin_id) == BST_CHECKED;
    return true;
}

INT_PTR CALLBACK dialog_proc(HWND dialog, UINT message, WPARAM wparam, LPARAM lparam) {
    auto state = reinterpret_cast<DialogState*>(GetWindowLongPtrW(dialog, DWLP_USER));
    if (message == WM_INITDIALOG) {
        state = reinterpret_cast<DialogState*>(lparam);
        SetWindowLongPtrW(dialog, DWLP_USER, reinterpret_cast<LONG_PTR>(state));
    }
    if (!state) return FALSE;
    try {
        switch (message) {
        case WM_INITDIALOG:
            if (!populate(dialog, *state)) {
                state->failed = true;
                EndDialog(dialog, IDCANCEL);
            } else {
                center_dialog(dialog);
            }
            return TRUE;
        case WM_COMMAND:
            if (LOWORD(wparam) == startup_repair_id) {
                if (state->startup.state != win32::StartupState::conflict) return TRUE;
                std::wstring error;
                const bool updated = win32::repair_startup_registration(state->startup.command, error);
                state->startup = win32::read_startup_registration();
                populate_startup(dialog, state->startup);
                SetDlgItemTextW(dialog, startup_status_id, updated && state->startup.state == win32::StartupState::current ?
                    L"已更新为当前程序并立即生效；取消其他设置不会撤销。" :
                    !error.empty() ? error.c_str() : L"自启动项再次发生变化，请核对当前内容。");
                return TRUE;
            }
            if (LOWORD(wparam) == exclusions_id) {
                if (!state->exclusion_path.empty()) show_exclusions(dialog, state->exclusion_path);
                return TRUE;
            }
            if (LOWORD(wparam) == executable_exclusions_id) {
                if (!state->executable_exclusion_path.empty())
                    show_exclusions(dialog, state->executable_exclusion_path, storage::ExclusionKind::executable);
                return TRUE;
            }
            if (LOWORD(wparam) == IDOK) {
                if (collect(dialog, *state)) EndDialog(dialog, IDOK);
                return TRUE;
            }
            if (LOWORD(wparam) == IDCANCEL) {
                EndDialog(dialog, IDCANCEL);
                return TRUE;
            }
            break;
        case WM_CLOSE:
            EndDialog(dialog, IDCANCEL);
            return TRUE;
        }
    } catch (...) {
        state->failed = true;
        EndDialog(dialog, IDCANCEL);
        return TRUE;
    }
    return FALSE;
}
}

std::optional<SettingsDraft> show_settings(HWND owner, const storage::Settings& current, bool elevated,
                                          win32::StartupRegistration& startup,
                                          const std::filesystem::path& exclusion_path,
                                          const std::filesystem::path& executable_exclusion_path) {
    try {
        const auto dialog = make_template();
        DialogState state{{current, elevated}, startup, exclusion_path, executable_exclusion_path};
        const auto result = DialogBoxIndirectParamW(GetModuleHandleW(nullptr), dialog.data(), owner,
                                                    dialog_proc, reinterpret_cast<LPARAM>(&state));
        if (result == IDOK && !state.failed) return state.draft;
        if (result == -1 || state.failed)
            MessageBoxW(owner, L"无法创建设置窗口，当前设置保持不变。", L"YinputGuard", MB_OK | MB_ICONERROR);
    } catch (...) {
        MessageBoxW(owner, L"无法创建设置窗口，当前设置保持不变。", L"YinputGuard", MB_OK | MB_ICONERROR);
    }
    return std::nullopt;
}
}
