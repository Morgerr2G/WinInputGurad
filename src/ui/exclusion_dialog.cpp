#include "ui/exclusion_dialog.h"
#include "storage/exclusion_store.h"
#include <commdlg.h>
#include <algorithm>
#include <array>
#include <string_view>
#include <vector>

namespace yig::ui {
namespace {
constexpr WORD name_id = 1101, add_id = 1102, browse_id = 1103, list_id = 1104;
constexpr WORD remove_id = 1105, status_id = 1106;
constexpr WORD button_class = 0x0080, edit_class = 0x0081, static_class = 0x0082, list_class = 0x0083;

class DialogTemplate {
public:
    explicit DialogTemplate(std::wstring_view title) {
        dword(WS_POPUP | WS_CAPTION | WS_SYSMENU | DS_MODALFRAME | DS_SETFONT);
        dword(WS_EX_CONTROLPARENT);
        word(0);
        word(0); word(0); word(360); word(255);
        word(0); word(0);
        string(title);
        word(9);
        string(L"Microsoft YaHei UI");
    }
    void control(WORD kind, WORD id, std::wstring_view title, DWORD style,
                 short x, short y, short width, short height) {
        if (words_.size() % 2) word(0);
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

DialogTemplate make_template(storage::ExclusionKind kind) {
    const bool paths = kind == storage::ExclusionKind::executable;
    DialogTemplate dialog(paths ? L"YinputGuard 可执行文件名单" : L"YinputGuard 进程名名单");
    const auto description = std::wstring(
        L"两份名单均为免控制名单；命中任一名单即排除。\r\n"
        L"名单独立保存，取消主设置不会撤销已保存的名单。\r\n"
        L"手动修改 data/") + (paths ? L"WhiteListExecute.json" : L"WhiteListProcess.json") +
        L" 后约 1 秒自动生效。";
    dialog.control(static_class, 0xffff,
        description, SS_LEFT, 12, 8, 336, 29);
    dialog.control(static_class, 0xffff, paths ? L"可执行文件绝对路径(&N)：" : L"程序 EXE 名称(&N)：",
                   SS_LEFT, 12, 44, 210, 12);
    dialog.control(edit_class, name_id, L"", ES_AUTOHSCROLL | WS_BORDER | WS_TABSTOP | WS_GROUP,
                   12, 60, 216, 18);
    dialog.control(button_class, add_id, L"添加(&A)", BS_PUSHBUTTON | WS_TABSTOP, 236, 60, 52, 18);
    dialog.control(button_class, browse_id, L"选择…(&B)", BS_PUSHBUTTON | WS_TABSTOP, 294, 60, 54, 18);
    dialog.control(static_class, 0xffff, paths ? L"当前不控制的可执行文件(&L)：" : L"当前不控制的程序(&L)：",
                   SS_LEFT, 12, 86, 276, 12);
    dialog.control(list_class, list_id, L"", LBS_NOTIFY | LBS_NOINTEGRALHEIGHT | WS_BORDER |
                   WS_VSCROLL | WS_HSCROLL | WS_TABSTOP | WS_GROUP, 12, 100, 276, 84);
    dialog.control(button_class, remove_id, L"移除(&R)", BS_PUSHBUTTON | WS_TABSTOP, 294, 100, 54, 18);
    dialog.control(static_class, status_id, L"", SS_LEFT, 12, 192, 336, 22);
    dialog.control(button_class, IDOK, L"保存名单(&S)", BS_DEFPUSHBUTTON | WS_TABSTOP | WS_GROUP,
                   218, 225, 70, 19);
    dialog.control(button_class, IDCANCEL, L"取消", BS_PUSHBUTTON | WS_TABSTOP, 294, 225, 54, 19);
    return dialog;
}

struct DialogState {
    std::filesystem::path path;
    storage::ExclusionList list;
    std::string loaded_bytes;
    storage::ExclusionKind kind{storage::ExclusionKind::process};
    bool saved{}, failed{};
};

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

void update_controls(HWND dialog, const DialogState& state) {
    const auto status = L"共 " + std::to_wstring(state.list.entries.size()) +
        L" 项；添加和移除在“保存名单”后生效。\r\n" +
        (state.kind == storage::ExclusionKind::executable ?
            L"本名单按完整路径匹配，不影响其他位置的同名程序。" :
            L"按 EXE 文件名匹配，同名程序都会排除；不保存完整路径。");
    SetDlgItemTextW(dialog, status_id, status.c_str());
    EnableWindow(GetDlgItem(dialog, add_id), GetWindowTextLengthW(GetDlgItem(dialog, name_id)) > 0);
    EnableWindow(GetDlgItem(dialog, remove_id), SendDlgItemMessageW(dialog, list_id, LB_GETCURSEL, 0, 0) != LB_ERR);
}

bool populate_list(HWND dialog, const DialogState& state, LRESULT selected = LB_ERR) {
    const HWND list = GetDlgItem(dialog, list_id);
    SendMessageW(list, LB_RESETCONTENT, 0, 0);
    LONG longest{};
    const HDC dc = GetDC(list);
    HGDIOBJ previous{};
    if (dc) previous = SelectObject(dc, reinterpret_cast<HFONT>(SendMessageW(list, WM_GETFONT, 0, 0)));
    bool okay = true;
    for (const auto& name : state.list.entries) {
        const auto index = SendMessageW(list, LB_ADDSTRING, 0, reinterpret_cast<LPARAM>(name.c_str()));
        if (index == LB_ERR || index == LB_ERRSPACE) { okay = false; break; }
        SIZE extent{};
        if (dc && GetTextExtentPoint32W(dc, name.c_str(), static_cast<int>(name.size()), &extent))
            longest = std::max(longest, extent.cx);
    }
    if (dc) {
        if (previous && previous != HGDI_ERROR) SelectObject(dc, previous);
        ReleaseDC(list, dc);
    }
    SendMessageW(list, LB_SETHORIZONTALEXTENT, static_cast<WPARAM>(longest + 16), 0);
    if (selected != LB_ERR) SendMessageW(list, LB_SETCURSEL, static_cast<WPARAM>(selected), 0);
    update_controls(dialog, state);
    return okay;
}

bool add_name(HWND dialog, DialogState& state) {
    const int length = GetWindowTextLengthW(GetDlgItem(dialog, name_id));
    if (length == 0) return true;
    std::wstring input(static_cast<std::size_t>(length) + 1, L'\0');
    const int copied = GetDlgItemTextW(dialog, name_id, input.data(), length + 1);
    input.resize(static_cast<std::size_t>(copied));
    std::wstring normalized, error;
    if (!storage::normalize_exclusion_entry(input, normalized, error, state.kind)) {
        MessageBoxW(dialog, error.c_str(), L"无法添加排除程序", MB_OK | MB_ICONWARNING);
        SetFocus(GetDlgItem(dialog, name_id));
        return false;
    }
    LRESULT selected{};
    if (storage::is_excluded(state.list, normalized, state.kind)) {
        const auto match = std::find_if(state.list.entries.begin(), state.list.entries.end(),
            [&](const std::wstring& existing) {
                return CompareStringOrdinal(existing.c_str(), -1, normalized.c_str(), -1, TRUE) == CSTR_EQUAL;
            });
        selected = static_cast<LRESULT>(std::distance(state.list.entries.begin(), match));
    } else {
        state.list.entries.push_back(std::move(normalized));
        selected = static_cast<LRESULT>(state.list.entries.size() - 1);
    }
    SetDlgItemTextW(dialog, name_id, L"");
    if (!populate_list(dialog, state, selected)) {
        state.failed = true;
        EndDialog(dialog, IDCANCEL);
        return false;
    }
    return true;
}

void remove_name(HWND dialog, DialogState& state) {
    const auto selected = SendDlgItemMessageW(dialog, list_id, LB_GETCURSEL, 0, 0);
    if (selected == LB_ERR || static_cast<std::size_t>(selected) >= state.list.entries.size()) return;
    state.list.entries.erase(state.list.entries.begin() + selected);
    const auto next = state.list.entries.empty() ? LB_ERR :
        std::min(selected, static_cast<LRESULT>(state.list.entries.size() - 1));
    if (!populate_list(dialog, state, next)) {
        state.failed = true;
        EndDialog(dialog, IDCANCEL);
    }
}

void browse_name(HWND dialog, DialogState& state) {
    std::array<wchar_t, 32768> path{};
    OPENFILENAMEW selection{sizeof(OPENFILENAMEW)};
    selection.hwndOwner = dialog;
    selection.lpstrFilter = L"可执行程序 (*.exe)\0*.exe\0所有文件 (*.*)\0*.*\0\0";
    selection.lpstrFile = path.data();
    selection.nMaxFile = static_cast<DWORD>(path.size());
    selection.lpstrTitle = state.kind == storage::ExclusionKind::executable ?
        L"选择要排除的可执行文件（保存完整路径）" : L"选择要排除的程序（仅保存文件名）";
    selection.Flags = OFN_EXPLORER | OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR | OFN_DONTADDTORECENT;
    if (GetOpenFileNameW(&selection)) {
        const auto selected = std::filesystem::path(path.data());
        const auto entry = state.kind == storage::ExclusionKind::executable ? selected.native() : selected.filename().native();
        SetDlgItemTextW(dialog, name_id, entry.c_str());
        add_name(dialog, state);
    } else {
        const auto code = CommDlgExtendedError();
        if (code) {
            const auto error = L"无法打开文件选择窗口（错误 " + std::to_wstring(code) +
                (state.kind == storage::ExclusionKind::executable ?
                    L"）。也可以直接输入可执行文件绝对路径。" : L"）。也可以直接输入 EXE 名称。");
            MessageBoxW(dialog, error.c_str(), L"无法选择程序", MB_OK | MB_ICONWARNING);
        }
    }
}

INT_PTR CALLBACK dialog_proc(HWND dialog, UINT message, WPARAM wparam, LPARAM lparam) {
    auto* state = reinterpret_cast<DialogState*>(GetWindowLongPtrW(dialog, DWLP_USER));
    if (message == WM_INITDIALOG) {
        state = reinterpret_cast<DialogState*>(lparam);
        SetWindowLongPtrW(dialog, DWLP_USER, reinterpret_cast<LONG_PTR>(state));
    }
    if (!state) return FALSE;
    try {
        if (message == WM_INITDIALOG) {
            SendDlgItemMessageW(dialog, name_id, EM_SETLIMITTEXT,
                                state->kind == storage::ExclusionKind::executable ? 32767 : 512, 0);
            if (!populate_list(dialog, *state)) {
                state->failed = true;
                EndDialog(dialog, IDCANCEL);
            } else center_dialog(dialog);
            return TRUE;
        }
        if (message == WM_CLOSE) { EndDialog(dialog, IDCANCEL); return TRUE; }
        if (message != WM_COMMAND) return FALSE;
        switch (LOWORD(wparam)) {
        case name_id:
            if (HIWORD(wparam) == EN_CHANGE) update_controls(dialog, *state);
            return TRUE;
        case list_id:
            if (HIWORD(wparam) == LBN_SELCHANGE) update_controls(dialog, *state);
            return TRUE;
        case add_id: add_name(dialog, *state); return TRUE;
        case browse_id: browse_name(dialog, *state); return TRUE;
        case remove_id: remove_name(dialog, *state); return TRUE;
        case IDCANCEL: EndDialog(dialog, IDCANCEL); return TRUE;
        case IDOK: {
            if (!add_name(dialog, *state)) return TRUE;
            std::wstring error;
            if (!storage::save_exclusions(state->path, state->list, error, state->loaded_bytes, state->kind)) {
                error += L"\r\n\r\n本窗口尚未保存。请关闭后重新打开，以加载最新名单再重试。";
                MessageBoxW(dialog, error.c_str(), L"无法保存排除名单", MB_OK | MB_ICONWARNING);
                return TRUE;
            }
            state->saved = true;
            EndDialog(dialog, IDOK);
            return TRUE;
        }
        }
    } catch (...) {
        state->failed = true;
        EndDialog(dialog, IDCANCEL);
        return TRUE;
    }
    return FALSE;
}
}

bool show_exclusions(HWND owner, const std::filesystem::path& path, storage::ExclusionKind kind) {
    try {
        auto loaded = storage::load_exclusions(path, kind);
        if (loaded.status != storage::LoadStatus::loaded) {
            const auto error = loaded.error.empty() ? std::wstring(L"未找到名单文件，请确认 data/") +
                (kind == storage::ExclusionKind::executable ? L"WhiteListExecute.json" : L"WhiteListProcess.json") +
                L" 存在后重新打开。" : loaded.error;
            MessageBoxW(owner, error.c_str(), L"无法加载排除名单", MB_OK | MB_ICONERROR);
            return false;
        }
        DialogState state{path, std::move(loaded.list), std::move(loaded.bytes), kind};
        const auto dialog = make_template(kind);
        const auto result = DialogBoxIndirectParamW(GetModuleHandleW(nullptr), dialog.data(), owner,
                                                    dialog_proc, reinterpret_cast<LPARAM>(&state));
        if (result == IDOK && state.saved && !state.failed) return true;
        if (result == -1 || state.failed)
            MessageBoxW(owner, L"无法创建或更新排除名单窗口，原文件保持不变。", L"YinputGuard", MB_OK | MB_ICONERROR);
    } catch (...) {
        MessageBoxW(owner, L"无法打开排除名单，原文件保持不变。", L"YinputGuard", MB_OK | MB_ICONERROR);
    }
    return false;
}
}
