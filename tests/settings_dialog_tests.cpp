#include "ui/settings_dialog.h"
#include <iostream>

namespace {
int failures = 0;
int checks = 0;
bool saw_dialog = false;
bool controls_match = false;
bool save_changes = false;
bool expected_elevated = false;
bool supported_keys_match = false;
constexpr int ctrl_id = 1001, alt_id = 1002, shift_id = 1003, win_id = 1004;
constexpr int key_id = 1005, autostart_id = 1006, diagnostics_id = 1007, admin_id = 1008;
void require(bool value, const char* name) {
    ++checks;
    std::cout << (value ? "PASS " : "FAIL ") << name << '\n';
    if (!value) ++failures;
}
void CALLBACK inspect_dialog(HWND dialog, UINT, UINT_PTR timer, DWORD) {
    KillTimer(dialog, timer);
    saw_dialog = true;
    const auto combo = GetDlgItem(dialog, key_id);
    const auto selected = SendMessageW(combo, CB_GETCURSEL, 0, 0);
    controls_match = IsDlgButtonChecked(dialog, ctrl_id) == BST_CHECKED &&
        IsDlgButtonChecked(dialog, alt_id) == BST_UNCHECKED &&
        IsDlgButtonChecked(dialog, shift_id) == BST_UNCHECKED &&
        IsDlgButtonChecked(dialog, win_id) == BST_UNCHECKED &&
        IsDlgButtonChecked(dialog, autostart_id) == BST_UNCHECKED &&
        IsDlgButtonChecked(dialog, diagnostics_id) == BST_UNCHECKED &&
        IsDlgButtonChecked(dialog, admin_id) == static_cast<UINT>(expected_elevated ? BST_CHECKED : BST_UNCHECKED) &&
        selected != CB_ERR && SendMessageW(combo, CB_GETITEMDATA, selected, 0) == VK_SPACE;
    const auto count = SendMessageW(combo, CB_GETCOUNT, 0, 0);
    bool found_space = false, found_letter = false, found_digit = false, found_f11 = false, found_f12 = false;
    LRESULT chosen = CB_ERR;
    for (LRESULT index = 0; index < count; ++index) {
        const auto key = SendMessageW(combo, CB_GETITEMDATA, index, 0);
        found_space |= key == VK_SPACE;
        found_letter |= key == 'Z';
        found_digit |= key == '9';
        found_f11 |= key == VK_F11;
        found_f12 |= key == VK_F12;
        if (key == 'J') chosen = index;
    }
    supported_keys_match = found_space && found_letter && found_digit && found_f11 && !found_f12;
    if (save_changes) {
        CheckDlgButton(dialog, alt_id, BST_CHECKED);
        CheckDlgButton(dialog, shift_id, BST_CHECKED);
        CheckDlgButton(dialog, autostart_id, BST_CHECKED);
        CheckDlgButton(dialog, diagnostics_id, BST_CHECKED);
        CheckDlgButton(dialog, admin_id, expected_elevated ? BST_UNCHECKED : BST_CHECKED);
        SendMessageW(combo, CB_SETCURSEL, chosen, 0);
        SendMessageW(dialog, WM_COMMAND, MAKEWPARAM(IDOK, BN_CLICKED), 0);
    } else {
        SendMessageW(dialog, WM_COMMAND, MAKEWPARAM(IDCANCEL, BN_CLICKED), 0);
    }
}
LRESULT CALLBACK hook(int code, WPARAM wparam, LPARAM lparam) {
    if (code == HCBT_ACTIVATE) {
        const auto window = reinterpret_cast<HWND>(wparam);
        wchar_t title[64]{};
        GetWindowTextW(window, title, static_cast<int>(std::size(title)));
        if (std::wstring_view(title) == L"YinputGuard 设置")
            SetTimer(window, 1, 1, inspect_dialog);
    }
    return CallNextHookEx(nullptr, code, wparam, lparam);
}
}

int main() {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    const auto hook_handle = SetWindowsHookExW(WH_CBT, hook, nullptr, GetCurrentThreadId());
    if (!hook_handle) { std::cerr << "Cannot create local dialog test hook\n"; return 2; }
    const yig::storage::Settings original;
    yig::win32::StartupRegistration startup{yig::win32::StartupState::disabled, {}, {}};
    auto result = yig::ui::show_settings(nullptr, original, false, startup);
    require(saw_dialog && controls_match, "dialog shows current shortcut, preferences, and ordinary privilege state");
    require(supported_keys_match, "key selector supports space, letters, numbers, and F1-F11 without reserved F12");
    require(!result && original == yig::storage::Settings{}, "cancel returns no draft and leaves caller settings unchanged");

    saw_dialog = controls_match = supported_keys_match = false;
    save_changes = true;
    result = yig::ui::show_settings(nullptr, original, false, startup);
    require(saw_dialog && controls_match, "ordinary process initializes administrator option as unchecked");
    require(result && result->settings == yig::storage::Settings{MOD_CONTROL | MOD_ALT | MOD_SHIFT, 'J', true, true} &&
            result->admin_compatibility,
            "save returns edited preferences and administrator request without persisting them");

    saw_dialog = controls_match = false;
    expected_elevated = true;
    result = yig::ui::show_settings(nullptr, original, true, startup);
    require(saw_dialog && controls_match, "elevated process initializes administrator option as checked");
    require(result && !result->admin_compatibility, "save can request leaving administrator compatibility");
    UnhookWindowsHookEx(hook_handle);
    std::cout << "RESULT " << (checks - failures) << " passed, " << failures << " failed\n";
    return failures == 0 ? 0 : 1;
}
