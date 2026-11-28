#include "ui/exclusion_dialog.h"
#include "ui/settings_dialog.h"
#include "storage/exclusion_store.h"
#include <objidl.h>
#include <gdiplus.h>
#include <algorithm>
#include <fstream>
#include <iostream>
#include <iterator>
#include <string_view>
#include <unordered_set>

namespace {
constexpr int name_id = 1101, add_id = 1102, list_id = 1104, remove_id = 1105;
constexpr int manage_id = 1010, manage_executables_id = 1011;
constexpr std::string_view empty_json = "{\"version\":1,\"excluded_processes\":[]}\n";
constexpr std::string_view initial_json = "{\"version\":1,\"excluded_processes\":[\"Alpha.exe\"]}\n";
constexpr std::string_view external_json = "{\"version\":1,\"excluded_processes\":[\"External.exe\"]}\n";
constexpr std::string_view empty_executables_json = "{\"version\":1,\"excluded_executables\":[]}\n";
constexpr std::string_view external_executables_json =
    "{\"version\":1,\"excluded_executables\":[\"C:\\\\External\\\\Editor.exe\"]}\n";
enum class Scenario { empty, edit_save, edit_cancel, clear_all, invalid_load, conflict, readonly_save,
                      disabled_entry, nested_save, path_edit_save, path_cancel, path_conflict,
                      nested_path_save, path_only_entry, preview_exclusions, preview_executables, preview_settings };
Scenario scenario{};
std::filesystem::path current_path, executable_path;
std::unordered_set<HWND> handled;
int checks{}, failures{}, error_count{};
bool saw_exclusions{}, saw_settings{}, saw_empty{}, duplicate_ignored{}, invalid_rejected{};
bool remove_worked{}, manage_enabled{}, manage_disabled{}, external_written{};
bool manage_executables_disabled{}, manage_executables_enabled{}, horizontal_scroll{};
bool preview_saved{};

void require(bool condition, const char* name) {
    ++checks;
    if (!condition) ++failures;
    std::cout << (condition ? "PASS " : "FAIL ") << name << std::endl;
}
bool write_fixture(const std::filesystem::path& path, std::string_view bytes) {
    std::ofstream stream(path, std::ios::binary | std::ios::trunc);
    stream.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    return static_cast<bool>(stream);
}
std::string read_fixture(const std::filesystem::path& path) {
    std::ifstream stream(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>()};
}
void reset(Scenario next) {
    scenario = next;
    handled.clear();
    error_count = 0;
    saw_exclusions = saw_settings = saw_empty = duplicate_ignored = invalid_rejected = false;
    remove_worked = manage_enabled = manage_disabled = external_written = false;
    manage_executables_disabled = manage_executables_enabled = horizontal_scroll = false;
    preview_saved = false;
}
void click(HWND dialog, int id) {
    SendMessageW(dialog, WM_COMMAND, MAKEWPARAM(id, BN_CLICKED), reinterpret_cast<LPARAM>(GetDlgItem(dialog, id)));
}
void add_name(HWND dialog, const wchar_t* name) {
    SetDlgItemTextW(dialog, name_id, name);
    click(dialog, add_id);
}
void CALLBACK dismiss_error(HWND window, UINT, UINT_PTR timer, DWORD) {
    KillTimer(window, timer);
    ++error_count;
    // MessageBox implementations need not expose a child with the IDOK ID.
    // End only this test thread's own modal error window; never send input.
    EndDialog(window, IDOK);
}

bool capture_own_window(HWND window, const std::filesystem::path& path) {
    DWORD process{};
    if (GetWindowThreadProcessId(window, &process) != GetCurrentThreadId() || process != GetCurrentProcessId()) return false;
    RECT bounds{};
    if (!GetWindowRect(window, &bounds)) return false;
    const HDC source = GetWindowDC(window);
    const HDC memory = CreateCompatibleDC(source);
    const HBITMAP bitmap = CreateCompatibleBitmap(source, bounds.right - bounds.left, bounds.bottom - bounds.top);
    if (!source || !memory || !bitmap) {
        if (bitmap) DeleteObject(bitmap);
        if (memory) DeleteDC(memory);
        if (source) ReleaseDC(window, source);
        return false;
    }
    const HGDIOBJ previous = SelectObject(memory, bitmap);
    const bool rendered = PrintWindow(window, memory, PW_RENDERFULLCONTENT) != FALSE;
    SelectObject(memory, previous);
    DeleteDC(memory);
    ReleaseDC(window, source);
    Gdiplus::GdiplusStartupInput startup;
    ULONG_PTR token{};
    bool saved = false;
    if (rendered && Gdiplus::GdiplusStartup(&token, &startup, nullptr) == Gdiplus::Ok) {
        {
            UINT count{}, size{};
            if (Gdiplus::GetImageEncodersSize(&count, &size) == Gdiplus::Ok && size != 0) {
                std::vector<std::byte> bytes(size);
                auto* encoders = reinterpret_cast<Gdiplus::ImageCodecInfo*>(bytes.data());
                if (Gdiplus::GetImageEncoders(count, size, encoders) == Gdiplus::Ok) {
                    for (UINT index = 0; index < count; ++index) {
                        if (std::wstring_view(encoders[index].MimeType) == L"image/png") {
                            Gdiplus::Bitmap image(bitmap, nullptr);
                            saved = image.Save(path.c_str(), &encoders[index].Clsid, nullptr) == Gdiplus::Ok;
                            break;
                        }
                    }
                }
            }
        }
        Gdiplus::GdiplusShutdown(token);
    }
    DeleteObject(bitmap);
    return saved;
}

void CALLBACK inspect_dialog(HWND dialog, UINT, UINT_PTR timer, DWORD) {
    KillTimer(dialog, timer);
    if (scenario == Scenario::preview_exclusions || scenario == Scenario::preview_executables || scenario == Scenario::preview_settings) {
        const auto filename = scenario == Scenario::preview_exclusions ? L"exclusions.png" :
            scenario == Scenario::preview_executables ? L"executables.png" : L"settings.png";
        preview_saved = capture_own_window(dialog, current_path.parent_path() / filename);
        click(dialog, IDCANCEL);
        return;
    }
    wchar_t title[80]{};
    GetWindowTextW(dialog, title, static_cast<int>(std::size(title)));
    if (std::wstring_view(title) == L"YinputGuard 设置") {
        saw_settings = true;
        const HWND manage = GetDlgItem(dialog, manage_id);
        manage_enabled = manage && IsWindowEnabled(manage);
        manage_disabled = manage && !IsWindowEnabled(manage);
        const HWND manage_executables = GetDlgItem(dialog, manage_executables_id);
        manage_executables_disabled = manage_executables && !IsWindowEnabled(manage_executables);
        manage_executables_enabled = manage_executables && IsWindowEnabled(manage_executables);
        if (scenario == Scenario::nested_save && manage_enabled) click(dialog, manage_id);
        if (scenario == Scenario::nested_path_save && manage_executables_enabled) click(dialog, manage_executables_id);
        click(dialog, IDCANCEL);
        return;
    }
    saw_exclusions = true;
    const HWND list = GetDlgItem(dialog, list_id);
    saw_empty = SendMessageW(list, LB_GETCOUNT, 0, 0) == 0;
    switch (scenario) {
    case Scenario::empty:
        click(dialog, IDCANCEL);
        break;
    case Scenario::edit_save:
        add_name(dialog, L"Beta.EXE");
        add_name(dialog, L"beta.exe");
        duplicate_ignored = SendMessageW(list, LB_GETCOUNT, 0, 0) == 2;
        add_name(dialog, L"..\\unsafe.exe");
        invalid_rejected = error_count > 0 && SendMessageW(list, LB_GETCOUNT, 0, 0) == 2;
        SetDlgItemTextW(dialog, name_id, L"");
        SendMessageW(list, LB_SETCURSEL, 0, 0);
        click(dialog, remove_id);
        remove_worked = SendMessageW(list, LB_GETCOUNT, 0, 0) == 1;
        // A typed name must not be silently discarded when Save is clicked.
        SetDlgItemTextW(dialog, name_id, L"  Gamma.exe  ");
        click(dialog, IDOK);
        break;
    case Scenario::edit_cancel:
        add_name(dialog, L"Temporary.exe");
        SendMessageW(list, LB_SETCURSEL, 0, 0);
        click(dialog, remove_id);
        click(dialog, IDCANCEL);
        break;
    case Scenario::clear_all:
        SendMessageW(list, LB_SETCURSEL, 0, 0);
        click(dialog, remove_id);
        saw_empty = SendMessageW(list, LB_GETCOUNT, 0, 0) == 0;
        click(dialog, IDOK);
        break;
    case Scenario::conflict:
        add_name(dialog, L"Local.exe");
        external_written = write_fixture(current_path, external_json);
        click(dialog, IDOK);
        click(dialog, IDCANCEL);
        break;
    case Scenario::readonly_save:
        add_name(dialog, L"Local.exe");
        click(dialog, IDOK);
        click(dialog, IDCANCEL);
        break;
    case Scenario::nested_save:
        add_name(dialog, L"Saved.exe");
        click(dialog, IDOK);
        break;
    case Scenario::path_edit_save: {
        add_name(dialog, L"C:\\Apps\\Alpha\\Editor.exe");
        add_name(dialog, L"c:\\apps\\ALPHA\\EDITOR.EXE");
        duplicate_ignored = SendMessageW(list, LB_GETCOUNT, 0, 0) == 1;
        add_name(dialog, L"C:\\Apps\\Beta\\Editor.exe");
        const auto errors_before = error_count;
        add_name(dialog, L"Editor.exe");
        invalid_rejected = error_count > errors_before && SendMessageW(list, LB_GETCOUNT, 0, 0) == 2;
        SetDlgItemTextW(dialog, name_id, L"");
        SendMessageW(list, LB_SETCURSEL, 0, 0);
        click(dialog, remove_id);
        remove_worked = SendMessageW(list, LB_GETCOUNT, 0, 0) == 1;
        const auto long_path = L"C:\\" + std::wstring(200, L'A') + L"\\" + std::wstring(200, L'B') +
            L"\\" + std::wstring(200, L'C') + L"\\Editor.exe";
        add_name(dialog, long_path.c_str());
        RECT bounds{};
        GetClientRect(list, &bounds);
        horizontal_scroll = SendMessageW(list, LB_GETHORIZONTALEXTENT, 0, 0) > bounds.right - bounds.left &&
            SendMessageW(list, LB_GETCOUNT, 0, 0) == 2 &&
            SendDlgItemMessageW(dialog, name_id, EM_GETLIMITTEXT, 0, 0) >= 32767;
        SendMessageW(list, LB_SETCURSEL, 1, 0);
        click(dialog, remove_id);
        SetDlgItemTextW(dialog, name_id, L"  \\\\server\\share\\Saved.exe  ");
        const auto errors_before_save = error_count;
        click(dialog, IDOK);
        if (error_count != errors_before_save) click(dialog, IDCANCEL);
        break;
    }
    case Scenario::path_cancel:
        add_name(dialog, L"C:\\Temporary\\Editor.exe");
        click(dialog, IDCANCEL);
        break;
    case Scenario::path_conflict:
        add_name(dialog, L"C:\\Local\\Editor.exe");
        external_written = write_fixture(executable_path, external_executables_json);
        click(dialog, IDOK);
        click(dialog, IDCANCEL);
        break;
    case Scenario::nested_path_save: {
        add_name(dialog, L"C:\\Saved\\Editor.exe");
        const auto errors_before_save = error_count;
        click(dialog, IDOK);
        if (error_count != errors_before_save) click(dialog, IDCANCEL);
        break;
    }
    default:
        click(dialog, IDCANCEL);
        break;
    }
}
LRESULT CALLBACK hook(int code, WPARAM wparam, LPARAM lparam) {
    if (code == HCBT_ACTIVATE) {
        const HWND window = reinterpret_cast<HWND>(wparam);
        wchar_t title[80]{};
        GetWindowTextW(window, title, static_cast<int>(std::size(title)));
        const std::wstring_view caption(title);
        if (caption == L"YinputGuard 排除名单" || caption == L"YinputGuard 进程名名单" ||
            caption == L"YinputGuard 可执行文件名单" || caption == L"YinputGuard 设置") {
            if (handled.insert(window).second)
                SetTimer(window, 1, scenario == Scenario::preview_exclusions || scenario == Scenario::preview_executables ||
                    scenario == Scenario::preview_settings ? 250 : 1, inspect_dialog);
        } else {
            // The hook is restricted to this test thread. These are only our
            // own modal error dialogs; no user application window is queried.
            SetTimer(window, 1, 1, dismiss_error);
        }
    }
    return CallNextHookEx(nullptr, code, wparam, lparam);
}
}

int wmain(int argc, wchar_t** argv) {
    using namespace yig;
    const bool preview = argc == 3 && std::wstring_view(argv[2]) == L"--preview";
    if ((argc != 2 && !preview) || !std::filesystem::path(argv[1]).is_absolute()) {
        std::cerr << "Usage: exclusion_dialog_tests <absolute task test directory> [--preview]\n";
        return 2;
    }
    const auto root = std::filesystem::path(argv[1]) /
        (L"exclusion-ui-" + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetTickCount64()));
    std::error_code error;
    std::filesystem::create_directories(root, error);
    if (error) return 2;
    current_path = root / L"WhiteListProcess.json";
    executable_path = root / L"WhiteListExecute.json";
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    const HHOOK local_hook = SetWindowsHookExW(WH_CBT, hook, nullptr, GetCurrentThreadId());
    if (!local_hook) return 2;
    if (preview) {
        require(write_fixture(current_path,
            "{\"version\":1,\"excluded_processes\":[\"Code.exe\",\"WindowsTerminal.exe\",\"Example-Long-Executable-Name-For-Horizontal-Scrolling.exe\"]}\n"),
            "creates only a disposable preview configuration");
        reset(Scenario::preview_exclusions);
        ui::show_exclusions(nullptr, current_path);
        require(preview_saved, "captures only the owned exclusion dialog and closes it automatically");
        require(write_fixture(executable_path,
            "{\"version\":1,\"excluded_executables\":[\"C:\\\\Apps\\\\Editor.exe\",\"D:\\\\Tools\\\\Editor.exe\",\"C:\\\\Program Files\\\\Example Application With A Long Install Directory\\\\Editor.exe\"]}\n"),
            "creates only a disposable executable-path preview configuration");
        reset(Scenario::preview_executables);
        ui::show_exclusions(nullptr, executable_path, storage::ExclusionKind::executable);
        require(preview_saved, "captures only the owned executable-path dialog and closes it automatically");
        reset(Scenario::preview_settings);
        win32::StartupRegistration startup{win32::StartupState::disabled, {}, {}};
        ui::show_settings(nullptr, storage::Settings{}, false, startup, current_path, executable_path);
        require(preview_saved, "captures only the owned main settings dialog and closes it automatically");
        UnhookWindowsHookEx(local_hook);
        std::cout << "PREVIEW " << root.string() << '\n';
        return failures ? 1 : 0;
    }

    reset(Scenario::empty);
    require(write_fixture(current_path, empty_json), "creates an empty-list fixture only in the task cache");
    bool saved = ui::show_exclusions(nullptr, current_path);
    require(saw_exclusions && saw_empty, "empty exclusion list is displayed without adding any default exclusions");
    require(!saved && read_fixture(current_path) == empty_json, "cancelling an empty list leaves its exact bytes unchanged");

    reset(Scenario::edit_save);
    require(write_fixture(current_path, initial_json), "writes a known list fixture");
    saved = ui::show_exclusions(nullptr, current_path);
    require(saw_exclusions && duplicate_ignored, "case-insensitive duplicate addition does not create a second entry");
    require(invalid_rejected, "an invalid executable path is rejected visibly without changing the list");
    require(remove_worked, "removing the selected entry updates the draft list");
    const auto loaded = storage::load_exclusions(current_path);
    require(saved && loaded.status == storage::LoadStatus::loaded &&
            loaded.list.entries == std::vector<std::wstring>{L"Beta.EXE", L"Gamma.exe"},
            "save persists only the edited list, preserves casing, and includes a pending typed name");

    reset(Scenario::edit_cancel);
    require(write_fixture(current_path, initial_json), "restores the baseline before draft cancellation");
    saved = ui::show_exclusions(nullptr, current_path);
    require(saw_exclusions && !saved && read_fixture(current_path) == initial_json,
            "cancelling edited entries never writes the draft");

    reset(Scenario::clear_all);
    require(write_fixture(current_path, initial_json), "restores a one-entry list before removing every exclusion");
    saved = ui::show_exclusions(nullptr, current_path);
    const auto cleared = storage::load_exclusions(current_path);
    require(saved && saw_empty && cleared.status == storage::LoadStatus::loaded && cleared.list.entries.empty(),
            "saving after removing the last entry produces an empty exclusion list");

    reset(Scenario::invalid_load);
    constexpr std::string_view broken = "{broken-json";
    require(write_fixture(current_path, broken), "writes an intentionally invalid task fixture");
    saved = ui::show_exclusions(nullptr, current_path);
    require(!saved && !saw_exclusions && error_count > 0 && read_fixture(current_path) == broken,
            "invalid JSON shows an error instead of an empty editable list and is never overwritten");

    reset(Scenario::invalid_load);
    require(std::filesystem::remove(current_path, error), "removes only the disposable configuration to test a missing file");
    saved = ui::show_exclusions(nullptr, current_path);
    require(!saved && !saw_exclusions && error_count > 0 && !std::filesystem::exists(current_path),
            "a missing configuration is reported and never becomes an implicitly saved empty list");

    reset(Scenario::conflict);
    require(write_fixture(current_path, empty_json), "restores a baseline for the external-edit conflict");
    saved = ui::show_exclusions(nullptr, current_path);
    require(saw_exclusions && external_written && !saved && error_count > 0 && read_fixture(current_path) == external_json,
            "save detects external edits and preserves the externally changed bytes");

    reset(Scenario::readonly_save);
    require(write_fixture(current_path, initial_json), "restores a baseline for a read-only destination");
    const DWORD attributes = GetFileAttributesW(current_path.c_str());
    require(SetFileAttributesW(current_path.c_str(), attributes | FILE_ATTRIBUTE_READONLY), "marks only the task fixture read-only");
    saved = ui::show_exclusions(nullptr, current_path);
    require(saw_exclusions && !saved && error_count > 0 && read_fixture(current_path) == initial_json,
            "save failure is visible and retains the original file");
    SetFileAttributesW(current_path.c_str(), attributes);

    reset(Scenario::disabled_entry);
    win32::StartupRegistration startup{win32::StartupState::disabled, {}, {}};
    auto settings = ui::show_settings(nullptr, storage::Settings{}, false, startup);
    require(saw_settings && manage_disabled && !settings, "existing settings callers keep working with a disabled list entry when no path is supplied");
    require(manage_executables_disabled, "settings without list paths exposes a separate disabled executable-path list entry");

    reset(Scenario::nested_save);
    require(write_fixture(current_path, empty_json), "writes a baseline for nested settings management");
    settings = ui::show_settings(nullptr, storage::Settings{}, false, startup, current_path);
    const auto nested = storage::load_exclusions(current_path);
    require(saw_settings && manage_enabled && saw_exclusions && !settings &&
            nested.status == storage::LoadStatus::loaded && nested.list.entries == std::vector<std::wstring>{L"Saved.exe"},
            "saving the independent list remains effective when the main settings dialog is cancelled");
    require(manage_executables_disabled, "a process-only settings caller leaves the executable-path entry disabled");

    reset(Scenario::path_edit_save);
    require(write_fixture(executable_path, empty_executables_json), "writes an empty executable-path list fixture");
    saved = ui::show_exclusions(nullptr, executable_path, storage::ExclusionKind::executable);
    require(saw_exclusions && duplicate_ignored, "path list accepts an absolute path and ignores a case-only duplicate");
    require(invalid_rejected, "path list rejects bare executable names without changing either distinct absolute path");
    require(remove_worked, "path list removes only the selected executable location");
    require(horizontal_scroll, "long absolute paths remain editable and scroll horizontally in the list");
    const auto paths = storage::load_exclusions(executable_path, storage::ExclusionKind::executable);
    require(saved && paths.status == storage::LoadStatus::loaded && paths.list.entries ==
            std::vector<std::wstring>{L"C:\\Apps\\Beta\\Editor.exe", L"\\\\server\\share\\Saved.exe"},
            "saving executable exclusions preserves complete distinct paths and includes a pending UNC path");

    reset(Scenario::path_cancel);
    const auto before_cancel = read_fixture(executable_path);
    saved = ui::show_exclusions(nullptr, executable_path, storage::ExclusionKind::executable);
    require(saw_exclusions && !saved && read_fixture(executable_path) == before_cancel,
            "cancelling executable-path edits preserves exact file bytes");

    reset(Scenario::path_conflict);
    saved = ui::show_exclusions(nullptr, executable_path, storage::ExclusionKind::executable);
    require(saw_exclusions && external_written && !saved && error_count > 0 &&
            read_fixture(executable_path) == external_executables_json,
            "executable-path save detects external edits without overwriting them");

    reset(Scenario::invalid_load);
    saved = ui::show_exclusions(nullptr, current_path, storage::ExclusionKind::executable);
    require(!saved && !saw_exclusions && error_count > 0,
            "executable-path manager rejects process-list JSON instead of editing it as an empty list");

    reset(Scenario::path_only_entry);
    settings = ui::show_settings(nullptr, storage::Settings{}, false, startup, {}, executable_path);
    require(saw_settings && manage_disabled && manage_executables_enabled && !settings,
            "executable-only settings callers independently enable only their available list");

    reset(Scenario::nested_path_save);
    require(write_fixture(executable_path, empty_executables_json), "restores a baseline for nested executable-path management");
    const auto before_nested = read_fixture(current_path);
    settings = ui::show_settings(nullptr, storage::Settings{}, false, startup, current_path, executable_path);
    const auto nested_paths = storage::load_exclusions(executable_path, storage::ExclusionKind::executable);
    require(saw_settings && manage_enabled && manage_executables_enabled && saw_exclusions && !settings &&
            nested_paths.status == storage::LoadStatus::loaded &&
            nested_paths.list.entries == std::vector<std::wstring>{L"C:\\Saved\\Editor.exe"} &&
            read_fixture(current_path) == before_nested,
            "saving the executable-path list survives main-settings cancellation and leaves the process list unchanged");

    UnhookWindowsHookEx(local_hook);
    std::cout << "RESULT " << checks - failures << " passed, " << failures << " failed\n";
    return failures ? 1 : 0;
}
