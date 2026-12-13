#include "core/policy.h"
#include "runtime/ime_worker.h"
#include "platform/win32/hotkey.h"
#include "platform/win32/search_ime.h"
#include "platform/win32/privilege_restart.h"
#include "storage/settings_store.h"
#include "storage/exclusion_store.h"
#include "ui/settings_dialog.h"
#include <shellapi.h>
#include <objbase.h>
#include <wtsapi32.h>
#include <array>
#include <atomic>
#include <filesystem>
#include <fstream>
#include <memory>
#include <algorithm>
#include <string>
#include <vector>

namespace {
using namespace yig;
constexpr wchar_t window_class[] = L"YinputGuard.Controller.1";
constexpr UINT tray_message = WM_APP + 1, focus_message = WM_APP + 2, result_message = WM_APP + 3;
// Persistent application identity. Do not regenerate this for a release, mode
// change, or elevation restart. All Shell operations must use NIF_GUID.
constexpr GUID tray_guid{0x9977c400, 0xa20e, 0x45b6, {0x86, 0x52, 0x1e, 0x83, 0x32, 0xb6, 0x1b, 0x3b}};
constexpr UINT cmd_english = 101, cmd_chinese = 102, cmd_pause = 103, cmd_settings = 104,
               cmd_admin = 105, cmd_exclude = 106, cmd_exit = 107, cmd_exclude_execute = 108;
std::atomic<HWND> event_window{};
void CALLBACK focus_event(HWINEVENTHOOK, DWORD event, HWND window, LONG, LONG, DWORD, DWORD timestamp) {
    if (const auto target = event_window.load())
        PostMessageW(target, focus_message, (static_cast<WPARAM>(timestamp) << 32) | event,
                     reinterpret_cast<LPARAM>(window));
}
std::wstring process_image_path(DWORD pid) {
    win32::UniqueHandle process(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid));
    if (!process) return {};
    std::wstring path(32768, L'\0');
    DWORD size = static_cast<DWORD>(path.size());
    if (!QueryFullProcessImageNameW(process.get(), 0, path.data(), &size)) return {};
    path.resize(size);
    return path;
}
std::wstring mode_name(std::optional<Mode> mode) {
    return !mode ? L"待识别" : *mode == Mode::chinese ? L"中文" : L"英文";
}
class Application {
#ifdef YIG_APPLICATION_TESTS
    friend struct ApplicationChecks;
#endif
public:
    int run(const win32::StartupArguments& arguments) {
        std::wstring error;
        auto identity = win32::current_identity(error);
        if (!identity) return failure(error);
        elevated_ = identity->elevated;
        directory_ = std::filesystem::path(identity->executable).parent_path();
        refresh_exclusions(true);
        const auto loaded = storage::load_settings(directory_ / L"YinputGuard.ini");
        if (loaded.status == storage::LoadStatus::invalid || loaded.status == storage::LoadStatus::io_error) {
            settings_ = {}; config_problem_ = loaded.error; paused_ = true;
        } else settings_ = loaded.settings;
        lease_ = win32::InstanceLease::create(error);
        if (!lease_.valid()) return failure(error);
        WNDCLASSW wc{}; wc.lpfnWndProc = window_proc; wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = window_class;
        if (!RegisterClassW(&wc)) return failure(L"无法创建消息窗口类");
        window_ = CreateWindowW(window_class, L"YinputGuard", WS_OVERLAPPED, 0, 0, 0, 0,
            nullptr, nullptr, wc.hInstance, this);
        if (!window_) return failure(L"无法创建消息窗口");
        hotkey_ = std::make_unique<win32::Hotkey>(window_);
        taskbar_created_ = RegisterWindowMessageW(L"TaskbarCreated");
        win32::RuntimeSnapshot restored{};
        const auto callbacks = handoff_callbacks();
        if (arguments.handoff) {
            if (!win32::accept_handoff(*arguments.handoff, lease_, callbacks, restored, error)) {
                cleanup(); return 3;
            }
        } else {
            if (!lease_.acquire(std::chrono::milliseconds(0), error)) { cleanup(); return 2; }
            if (!activate({std::nullopt, paused_}, error)) {
                paused_ = true; policy_.pause(); detail_ = error;
            }
        }
        event_window.store(window_);
        foreground_hook_ = SetWinEventHook(EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_FOREGROUND, nullptr, focus_event,
            0, 0, WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
        focus_hook_ = SetWinEventHook(EVENT_OBJECT_FOCUS, EVENT_OBJECT_FOCUS, nullptr, focus_event,
            0, 0, WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
        WTSRegisterSessionNotification(window_, NOTIFY_FOR_THIS_SESSION);
        SetTimer(window_, 1, 100, nullptr);
        if (!tray_registered_ && !tray(true)) {
            cleanup();
            return failure(L"无法创建 YinputGuard 托盘图标。请确认没有其他实例；更换安装目录时请使用安装包处理旧记录。");
        }
        if (!config_problem_.empty()) notify(L"配置未加载，已暂停。请打开设置修复。");
        else if (!exclusions_ready_) notify(exclusion_error_);
        else notify(L"已启动。右键托盘查看状态和设置；默认 Ctrl + 空格切换。");
        if (arguments.settings) PostMessageW(window_, tray_message, 0, WM_LBUTTONDBLCLK);
        MSG message{};
        while (GetMessageW(&message, nullptr, 0, 0) > 0) {
            TranslateMessage(&message); DispatchMessageW(&message);
        }
        cleanup();
        UnregisterClassW(window_class, wc.hInstance);
        return 0;
    }
private:
    static LRESULT CALLBACK window_proc(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
        auto* self = reinterpret_cast<Application*>(GetWindowLongPtrW(window, GWLP_USERDATA));
        if (message == WM_NCCREATE) {
            self = static_cast<Application*>(reinterpret_cast<CREATESTRUCTW*>(lparam)->lpCreateParams);
            self->window_ = window;
            SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        }
        return self ? self->handle(message, wparam, lparam) : DefWindowProcW(window, message, wparam, lparam);
    }
    int failure(const std::wstring& error) {
        MessageBoxW(nullptr, error.c_str(), L"YinputGuard", MB_OK | MB_ICONERROR); return 1;
    }
    void freeze() {
        if (hotkey_) hotkey_->release();
        policy_.pause();
        if (worker_) worker_->stop();
        current_.reset(); active_context_ = false; busy_ = false;
        deferred_choice_.reset();
        MSG stale{};
        while (PeekMessageW(&stale, window_, WM_HOTKEY, WM_HOTKEY, PM_REMOVE)) {}
    }
    bool ready_to_release(std::wstring& error) {
        if (handoff_uncertain_) {
            error = L"候选实例的远端操作未确认结束；保持暂停，请等待目标应用恢复后退出并重新启动";
            return false;
        }
        if (!worker_ || worker_->quiescent()) return true;
        error = L"目标应用仍在执行输入法调用；已暂停，暂不能交接控制权";
        return false;
    }
    win32::ControlCallbacks handoff_callbacks() {
        return {
            [this] { freeze(); remove_tray(); },
            [this](const auto& snapshot, auto& error) {
                if (!activate(snapshot, error)) return false;
                if (tray(true)) return true;
                error = L"无法恢复托盘图标，控制权交接未完成。";
                freeze();
                return false;
            },
            [this](auto& error) {
                if (!ready_to_release(error)) return false;
                if (remove_tray()) return true;
                error = L"尚未释放原托盘图标，已暂停控制权交接。";
                return false;
            }
        };
    }
    bool activate(const win32::RuntimeSnapshot& snapshot, std::wstring& error) {
        if (!lease_.owns_control()) { error = L"尚未取得控制权"; freeze(); paused_ = true; return false; }
        if (!ready_to_release(error)) { freeze(); paused_ = true; return false; }
        worker_.reset();
        paused_ = snapshot.paused;
        policy_.resume(); policy_.context_changed(0);
        if (snapshot.target) policy_.choose(*snapshot.target);
        if (paused_) { hotkey_->release(); policy_.pause(); detail_ = L"已暂停"; return true; }
        worker_ = std::make_unique<ImeWorker>(window_, result_message);
        refresh_exclusions(true);
        capture();
        if (!sync_hotkey_scope(error)) { freeze(); paused_ = true; return false; }
        next_check_ = 0; failures_ = 0;
        detail_ = exclusions_ready_ ? L"等待前台输入框" : exclusion_error_;
        return true;
    }
    void cleanup() {
        event_window.store(nullptr);
        if (foreground_hook_) { UnhookWinEvent(foreground_hook_); foreground_hook_ = nullptr; }
        if (focus_hook_) { UnhookWinEvent(focus_hook_); focus_hook_ = nullptr; }
        freeze();
        if (window_) {
            KillTimer(window_, 1); WTSUnRegisterSessionNotification(window_);
            remove_tray();
            DestroyWindow(window_); window_ = nullptr;
        }
        if (icon_) { DestroyIcon(icon_); icon_ = nullptr; }
        hotkey_.reset();
    }
    void capture(bool force = false) {
        if (menu_open_) return;
        const auto now = win32::foreground_context();
        std::array<wchar_t, 80> foreground_class{};
        if (now) GetClassNameW(now->foreground, foreground_class.data(), static_cast<int>(foreground_class.size()));
        const bool shell = std::wstring_view(foreground_class.data()) == L"Shell_TrayWnd" ||
            std::wstring_view(foreground_class.data()) == L"NotifyIconOverflowWindow";
        update_context(now, shell, force);
    }
    void update_context(const std::optional<win32::InputContext>& now, bool shell, bool force = false) {
        if (!now || now->process == GetCurrentProcessId()) {
            if (current_) { current_.reset(); policy_.context_changed(0); if (worker_) worker_->invalidate(); busy_ = false; }
            active_context_ = false; current_application_.clear(); current_executable_.clear(); release_hotkey();
            return;
        }
        if (shell) {
            // Retain the editor only for explicit tray-menu commands. The shell
            // itself must not inherit that editor's hotkey or IME permission.
            if (active_context_) { policy_.context_changed(0); if (worker_) worker_->invalidate(); busy_ = false; }
            active_context_ = false; release_hotkey();
            return;
        }
        if (!current_ || !active_context_ || force || now->foreground != current_->foreground || now->focus != current_->focus ||
            now->thread != current_->thread || now->process != current_->process || now->layout != current_->layout) {
            current_ = now; active_context_ = true; policy_.context_changed(++context_epoch_);
            context_captured_at_ = GetTickCount64();
            if (worker_) worker_->invalidate();
            busy_ = false; failures_ = 0; next_check_ = 0;
            current_executable_ = process_image_path(now->process);
            current_application_ = std::filesystem::path(current_executable_).filename().wstring();
        }
        if (!allowed()) release_hotkey();
    }
    std::filesystem::path exclusion_path(storage::ExclusionKind kind = storage::ExclusionKind::process) const {
        return directory_ / L"data" / (kind == storage::ExclusionKind::process ? L"WhiteListProcess.json" : L"WhiteListExecute.json");
    }
    void refresh_exclusions(bool force = false) {
        const auto now = GetTickCount64();
        if (!force && now < next_exclusion_check_) return;
        next_exclusion_check_ = now + 1000;
        std::wstring error;
        if (!exclusions_prepared_)
            exclusions_prepared_ = storage::ensure_exclusion_files(directory_ / L"data", error);
        auto loaded = exclusions_prepared_ ? storage::load_exclusions(exclusion_path()) : storage::ExclusionLoadResult{};
        auto executables = exclusions_prepared_ ? storage::load_exclusions(exclusion_path(storage::ExclusionKind::executable),
            storage::ExclusionKind::executable) : storage::ExclusionLoadResult{};
        const bool ready = exclusions_prepared_ && loaded.status == storage::LoadStatus::loaded &&
            executables.status == storage::LoadStatus::loaded;
        if (!ready) {
            if (exclusions_prepared_) {
                const bool process_error = loaded.status != storage::LoadStatus::loaded;
                const auto& problem = process_error ? loaded : executables;
                const auto filename = process_error ? L"WhiteListProcess.json" : L"WhiteListExecute.json";
                error = std::wstring(filename) + L"：" + (problem.status == storage::LoadStatus::not_found ?
                    L"文件缺失，请恢复该文件。" : problem.error);
            }
            error = L"排除名单未加载，控制已暂缓：" + error;
        }
        const bool changed = ready != exclusions_ready_ ||
            (ready && (loaded.list != exclusions_ || executables.list != executable_exclusions_));
        const bool error_changed = error != exclusion_error_;
        if (ready) { exclusions_ = std::move(loaded.list); executable_exclusions_ = std::move(executables.list); }
        exclusions_ready_ = ready; exclusion_error_ = error;
        if (changed) {
            release_hotkey();
            if (worker_) worker_->invalidate();
            current_.reset(); active_context_ = false; policy_.context_changed(0);
            deferred_choice_.reset(); busy_ = false; failures_ = 0; next_check_ = 0;
        }
        if (!ready) {
            release_hotkey();
            detail_ = error;
            if (error_changed && window_) notify(error);
        } else if (changed) {
            detail_ = paused_ ? L"已暂停；热键已释放" : L"排除名单已加载，等待前台输入框";
        }
        if ((changed || error_changed) && window_) tray();
    }
    void release_hotkey() {
        if (hotkey_) hotkey_->release();
        if (window_) {
            MSG stale{};
            while (PeekMessageW(&stale, window_, WM_HOTKEY, WM_HOTKEY, PM_REMOVE)) {}
        }
    }
    bool allowed() const {
        return current_ && exclusions_ready_ && !current_application_.empty() && !current_executable_.empty() &&
            !current_excluded();
    }
    bool current_excluded() const {
        return current_ && exclusions_ready_ && (storage::is_excluded(exclusions_, current_application_) ||
            storage::is_excluded(executable_exclusions_, current_executable_, storage::ExclusionKind::executable));
    }
    bool sync_hotkey_scope(std::wstring& error) {
        if (!active_context_ || !allowed()) { release_hotkey(); return true; }
        if (hotkey_->registered()) return true;
        if (!hotkey_->bind(settings_.modifiers, settings_.key, error)) return false;
        hotkey_since_ = GetTickCount64();
        return true;
    }
    void schedule(bool immediate = false) {
        refresh_exclusions();
        if (paused_ || suspended_ || editing_ || menu_open_ || !worker_) return;
        capture();
        std::wstring hotkey_error;
        if (!sync_hotkey_scope(hotkey_error)) {
            freeze(); paused_ = true; detail_ = hotkey_error; notify(hotkey_error); tray(); return;
        }
        if (!exclusions_ready_) { detail_ = exclusion_error_; tray(); return; }
        if (deferred_choice_) {
            if (GetTickCount64() < deferred_choice_->after) return;
            const auto command = *deferred_choice_;
            deferred_choice_.reset();
            if (active_context_ && current_ && current_->foreground == command.context.foreground &&
                current_->focus == command.context.focus && current_->thread == command.context.thread &&
                current_->process == command.context.process && current_->layout == command.context.layout) {
                choose(command.mode); return;
            }
            current_.reset(); policy_.context_changed(0); policy_.choose(command.mode);
            capture();
        }
        if (!active_context_ || !current_) { detail_ = L"等待外部输入框"; tray(); return; }
        if (!allowed()) {
            detail_ = current_application_.empty() ? L"无法识别当前程序，未执行控制" :
                L"已排除：" + current_application_ + L"；不控制输入法，热键已释放";
            tray(); return;
        }
        const auto now = GetTickCount64();
        if (!immediate && (busy_ || now < next_check_)) return;
        if (auto operation = policy_.begin()) {
            worker_->submit(*current_, *operation, win32::is_search_host(current_executable_));
            busy_ = true; next_check_ = now + 500;
        }
    }
    void choose(std::optional<Mode> mode) {
        if (paused_) return;
        deferred_choice_.reset();
        refresh_exclusions(true);
        capture();
        // A queued global hotkey must not act after focus entered an exclusion.
        if (!mode && (!active_context_ || !allowed())) { schedule(); return; }
        if (worker_) worker_->invalidate();
        busy_ = false;
        context_captured_at_ = GetTickCount64();
        if (!active_context_ || !allowed()) policy_.context_changed(0);
        if (mode) policy_.choose(*mode); else policy_.toggle(settings_.key);
        failures_ = 0; schedule(true); tray();
    }
    void complete() {
        if (!worker_ || menu_open_) return;
        refresh_exclusions();
        // Focus notifications can be queued behind this completion message.
        capture();
        for (const auto& result : worker_->take_results()) {
            if (!policy_.complete(result.token, result.observed, result.sync)) continue;
            busy_ = false; detail_ = result.detail;
            if (result.sync == Sync::verified) { failures_ = 0; next_check_ = GetTickCount64() + 500; }
            else if (result.sync == Sync::waiting) next_check_ = GetTickCount64() + 300;
            else { ++failures_; next_check_ = GetTickCount64() + (failures_ >= 3 ? 8000 : 300); }
            if (result.sync == Sync::unsupported) next_check_ = GetTickCount64() + 8000;
            // Initialization may resolve a queued toggle into a new, unapplied target.
            if (policy_.sync() == Sync::waiting && result.sync == Sync::verified) next_check_ = 0;
            log(result);
        }
        tray();
    }
    void log(const WorkResult& result) {
        if (!settings_.diagnostics) return;
        try {
            const auto path = directory_ / L"YinputGuard.log";
            std::error_code error;
            if (std::filesystem::exists(path, error) && std::filesystem::file_size(path, error) > 128 * 1024)
                MoveFileExW(path.c_str(), (directory_ / L"YinputGuard.previous.log").c_str(), MOVEFILE_REPLACE_EXISTING);
            std::ofstream output(path, std::ios::app);
            output << GetTickCount64() << " sync=" << static_cast<int>(result.sync)
                << " context=" << result.token.context << " intent=" << result.token.intent << '\n';
        } catch (...) {} // Diagnostics never control the IME or crash the application.
    }
    void pause_toggle() {
        if (!paused_) { freeze(); paused_ = true; detail_ = L"已暂停；热键已释放"; }
        else { std::wstring error; if (!activate({std::nullopt, false}, error)) detail_ = error; }
        tray();
    }
    void change_privilege(bool elevate) {
        if (elevate == elevated_ || restarting_) return;
        restarting_ = true;
        const win32::RuntimeSnapshot snapshot{policy_.target(), paused_};
        detail_ = L"正在切换运行权限"; tray();
        const auto result = win32::restart_with_privilege(elevate, snapshot, lease_, handoff_callbacks());
        restarting_ = false;
        if (result.status == win32::HandoffStatus::switched) { PostQuitMessage(0); return; }
        if (result.status == win32::HandoffStatus::paused_error) {
            handoff_uncertain_ = true; freeze(); paused_ = true;
        }
        detail_ = result.cancelled ? L"已取消权限切换，继续原模式" : result.error;
        if (!tray_registered_ && lease_.owns_control()) tray(true);
        if (!result.cancelled && !result.error.empty()) {
            if (tray_registered_) notify(result.error);
            else MessageBoxW(window_, result.error.c_str(), L"YinputGuard 控制权交接未完成", MB_OK | MB_ICONWARNING);
        }
        tray();
    }
    void settings() {
        if (editing_ || restarting_) return;
        if (!lease_.owns_control() || handoff_uncertain_) { notify(L"控制权尚未恢复，请等待目标应用恢复后退出并重新启动。"); return; }
        std::wstring error;
        auto startup = win32::read_startup_registration();
        auto displayed = settings_;
        displayed.autostart = startup.enabled().value_or(settings_.autostart);
        const win32::RuntimeSnapshot snapshot{policy_.target(), paused_};
        editing_ = true; freeze();
        auto draft = ui::show_settings(nullptr, displayed, elevated_, startup, exclusion_path(), exclusion_path(storage::ExclusionKind::executable));
        const auto actual_startup = startup.enabled(); // Includes an explicit, already-saved path repair.
        bool request_admin = elevated_;
        if (draft) {
            if (hotkey_->prepare(draft->settings.modifiers, draft->settings.key, error)) {
                bool startup_changed = false;
                const bool startup_ok = !actual_startup || draft->settings.autostart == *actual_startup ||
                    (startup_changed = win32::set_startup_enabled(draft->settings.autostart, error));
                if (startup_ok && storage::save_settings(directory_ / L"YinputGuard.ini", draft->settings, error)) {
                    settings_ = draft->settings; request_admin = draft->admin_compatibility;
                    if (!hotkey_->commit(error)) hotkey_->rollback();
                    config_problem_.clear();
                } else if (startup_changed) {
                    std::wstring rollback_error;
                    if (!win32::set_startup_enabled(*actual_startup, rollback_error)) error += L"；自启动回滚失败：" + rollback_error;
                }
                hotkey_->rollback(); // Drops only an uncommitted candidate after a save failure.
            }
            if (!error.empty()) MessageBoxW(window_, error.c_str(), L"设置未完整保存", MB_OK | MB_ICONWARNING);
        }
        editing_ = false;
        refresh_exclusions(true);
        std::wstring activation_error;
        if (!activate(snapshot, activation_error)) { detail_ = activation_error; notify(activation_error); }
        tray();
        if (request_admin != elevated_) change_privilege(request_admin);
    }
    NOTIFYICONDATAW tray_data(UINT flags = 0) const noexcept {
        NOTIFYICONDATAW data{sizeof(data)};
        data.hWnd = window_; data.uID = 1;
        data.guidItem = tray_guid; data.uFlags = flags | NIF_GUID;
        return data;
    }
    bool remove_tray() {
        // NIM_DELETE by GUID can delete another process's icon. An instance
        // that never registered, or already yielded its icon, must not call it.
        if (tray_registered_) {
            auto data = tray_data();
            if (!Shell_NotifyIconW(NIM_DELETE, &data)) return false;
        }
        tray_requested_ = false;
        next_tray_retry_ = 0;
        tray_registered_ = false;
        last_tray_.clear();
        return true;
    }
    void notify(const std::wstring& text) {
        if (!tray_registered_) return;
        auto data = tray_data(NIF_INFO);
        wcsncpy_s(data.szInfoTitle, L"YinputGuard", _TRUNCATE); wcsncpy_s(data.szInfo, text.c_str(), _TRUNCATE);
        data.dwInfoFlags = NIIF_INFO; Shell_NotifyIconW(NIM_MODIFY, &data);
    }
    HICON state_icon() const {
        constexpr int size = 32;
        BITMAPINFO bitmap{};
        bitmap.bmiHeader.biSize = sizeof(BITMAPINFOHEADER); bitmap.bmiHeader.biWidth = size;
        bitmap.bmiHeader.biHeight = -size; bitmap.bmiHeader.biPlanes = 1; bitmap.bmiHeader.biBitCount = 32;
        void* pixels{};
        HDC dc = CreateCompatibleDC(nullptr);
        HBITMAP color = CreateDIBSection(dc, &bitmap, DIB_RGB_COLORS, &pixels, nullptr, 0);
        if (!dc || !color || !pixels) { if (color) DeleteObject(color); if (dc) DeleteDC(dc); return CopyIcon(LoadIconW(nullptr, IDI_APPLICATION)); }
        const auto previous_bitmap = SelectObject(dc, color);
        const bool excluded = current_excluded();
        const COLORREF background = paused_ || excluded ? RGB(95,101,110) : policy_.sync() == Sync::verified ? RGB(22,116,87) : RGB(167,95,13);
        HBRUSH brush = CreateSolidBrush(background);
        RECT bounds{0,0,size,size}; FillRect(dc, &bounds, brush); DeleteObject(brush);
        HFONT font = CreateFontW(-24,0,0,0,FW_BOLD,FALSE,FALSE,FALSE,DEFAULT_CHARSET,
            OUT_DEFAULT_PRECIS,CLIP_DEFAULT_PRECIS,ANTIALIASED_QUALITY,DEFAULT_PITCH,L"Microsoft YaHei UI");
        const auto previous_font = SelectObject(dc, font);
        SetBkMode(dc, TRANSPARENT); SetTextColor(dc, RGB(255,255,255));
        const wchar_t* label = paused_ ? L"停" : !exclusions_ready_ ? L"!" : excluded ? L"免" :
            !policy_.target() ? L"?" : *policy_.target() == Mode::chinese ? L"中" : L"英";
        DrawTextW(dc, label, -1, &bounds, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        for (int i = 0; i < size * size; ++i) static_cast<DWORD*>(pixels)[i] |= 0xff000000U;
        SelectObject(dc, previous_font); DeleteObject(font);
        SelectObject(dc, previous_bitmap); DeleteDC(dc);
        std::array<std::byte, size * size / 8> mask_data{};
        HBITMAP mask = CreateBitmap(size,size,1,1,mask_data.data());
        ICONINFO info{}; info.fIcon = TRUE; info.hbmColor = color; info.hbmMask = mask;
        HICON icon = CreateIconIndirect(&info);
        DeleteObject(color); DeleteObject(mask);
        return icon ? icon : CopyIcon(LoadIconW(nullptr, IDI_APPLICATION));
    }
    bool tray(bool add = false) {
        if (!window_) return false;
        if (add) {
            if (!lease_.owns_control()) return false;
            tray_requested_ = true;
        }
        if (!tray_requested_) return false;
        if (!add && GetTickCount64() < next_tray_retry_) return false;
        const std::wstring status = L"YinputGuard · " + mode_name(policy_.target()) + (paused_ ? L" · 已暂停" : L"") +
            (elevated_ ? L" · 管理员" : L"") + L"\n" + detail_;
        if (tray_registered_ && !add && status == last_tray_) {
            next_tray_retry_ = 0;
            return true;
        }
        if (icon_) DestroyIcon(icon_);
        icon_ = state_icon();
        auto data = tray_data(NIF_ICON | NIF_MESSAGE | NIF_TIP);
        data.hIcon = icon_; data.uCallbackMessage = tray_message;
        wcsncpy_s(data.szTip, status.c_str(), _TRUNCATE);
        if (!Shell_NotifyIconW(!tray_registered_ ? NIM_ADD : NIM_MODIFY, &data)) {
            next_tray_retry_ = GetTickCount64() + 1000;
            return false;
        }
        tray_registered_ = true;
        next_tray_retry_ = 0;
        last_tray_ = status;
        return true;
    }
    void menu() {
        refresh_exclusions(true);
        capture();
        const auto prior_context = current_;
        const auto prior_application = current_ ? current_application_ : std::wstring{};
        const auto prior_executable = current_ ? current_executable_ : std::wstring{};
        const bool should_exclude = !storage::is_excluded(exclusions_, prior_application);
        const bool should_exclude_execute = !storage::is_excluded(executable_exclusions_, prior_executable, storage::ExclusionKind::executable);
        menu_open_ = true;
        release_hotkey();
        if (worker_) worker_->invalidate();
        busy_ = false;
        HMENU menu = CreatePopupMenu();
        const UINT control_disabled = lease_.owns_control() && !handoff_uncertain_ ? 0 : MF_GRAYED;
        const auto label = L"目标：" + mode_name(policy_.target()) + L"  |  " + detail_;
        AppendMenuW(menu, MF_STRING | MF_DISABLED, 0, label.c_str());
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(menu, MF_STRING | (paused_ ? MF_GRAYED : 0), cmd_chinese, L"切到中文");
        AppendMenuW(menu, MF_STRING | (paused_ ? MF_GRAYED : 0), cmd_english, L"切到英文");
        AppendMenuW(menu, MF_STRING | control_disabled, cmd_pause, paused_ ? L"恢复控制" : L"暂停控制（释放热键）");
        AppendMenuW(menu, MF_STRING | control_disabled | (elevated_ ? MF_CHECKED : 0), cmd_admin, L"管理员程序兼容");
        AppendMenuW(menu, MF_STRING | control_disabled, cmd_settings, L"设置…");
        const auto exclude_label = (should_exclude ? L"按进程名排除: " : L"取消进程名排除: ") + prior_application;
        AppendMenuW(menu, MF_STRING | (prior_application.empty() || !exclusions_ready_ ? MF_DISABLED : 0),
            cmd_exclude, exclude_label.c_str());
        AppendMenuW(menu, MF_STRING | (prior_executable.empty() || !exclusions_ready_ ? MF_DISABLED : 0),
            cmd_exclude_execute, should_exclude_execute ? L"按路径排除当前可执行文件" : L"取消当前可执行文件的路径排除");
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(menu, MF_STRING, cmd_exit, L"退出");
        POINT point{}; GetCursorPos(&point); SetForegroundWindow(window_);
        const UINT command = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON, point.x, point.y, 0, window_, nullptr);
        DestroyMenu(menu); PostMessageW(window_, WM_NULL, 0, 0);
        menu_open_ = false;
        if (command == cmd_chinese || command == cmd_english) {
            const auto mode = command == cmd_chinese ? Mode::chinese : Mode::english;
            if (prior_context) SetForegroundWindow(prior_context->foreground);
            const auto restored = win32::foreground_context();
            if (exclusions_ready_ && allowed() && prior_context && restored && restored->foreground == prior_context->foreground &&
                restored->focus == prior_context->focus && restored->process == prior_context->process &&
                restored->thread == prior_context->thread && restored->layout == prior_context->layout) {
                // Let this UI turn and its restoration events drain first. A
                // later timer rechecks the exact context before manual cancel.
                deferred_choice_ = DeferredChoice{mode, *prior_context, GetTickCount64() + 50};
            }
            else {
                // Set the global target, but grant no cancellation to a different editor.
                current_.reset(); policy_.context_changed(0); policy_.choose(mode);
                schedule(true); tray();
            }
        }
        else if (command == cmd_pause) pause_toggle();
        else if (command == cmd_settings) settings();
        else if (command == cmd_admin) change_privilege(!elevated_);
        else if (command == cmd_exclude) set_exclusion(prior_application, should_exclude);
        else if (command == cmd_exclude_execute) set_exclusion(prior_executable, should_exclude_execute, storage::ExclusionKind::executable);
        else if (command == cmd_exit) PostQuitMessage(0);
    }
    void set_exclusion(const std::wstring& application, bool exclude, storage::ExclusionKind kind = storage::ExclusionKind::process) {
        if (application.empty()) return;
        auto loaded = storage::load_exclusions(exclusion_path(kind), kind);
        std::wstring error;
        if (loaded.status != storage::LoadStatus::loaded) {
            notify(L"排除名单无法加载，请先修复配置文件。"); refresh_exclusions(true); return;
        }
        std::wstring normalized;
        if (!storage::normalize_exclusion_entry(application, normalized, error, kind)) { notify(error); return; }
        if (!exclude) {
            std::erase_if(loaded.list.entries, [&](const auto& name) {
                return CompareStringOrdinal(name.c_str(), -1, normalized.c_str(), -1, TRUE) == CSTR_EQUAL;
            });
        } else if (!storage::is_excluded(loaded.list, normalized, kind)) loaded.list.entries.push_back(normalized);
        if (!storage::save_exclusions(exclusion_path(kind), loaded.list, error, loaded.bytes, kind)) notify(error);
        refresh_exclusions(true); schedule(true); tray();
    }
    LRESULT handle(UINT message, WPARAM wparam, LPARAM lparam) {
        if (taskbar_created_ && message == taskbar_created_) {
            // Explorer lost its live registrations. Only the current
            // controller may restore the persistent identity.
            tray_registered_ = false; last_tray_.clear();
            if (tray_requested_ && lease_.owns_control() && !restarting_) tray(true);
            return 0;
        }
        switch (message) {
        case WM_TIMER:
            if (tray_requested_ && (!tray_registered_ || next_tray_retry_) &&
                lease_.owns_control() && !restarting_) tray();
            schedule();
            return 0;
        case focus_message: {
            const auto source = reinterpret_cast<HWND>(lparam);
            const auto event = static_cast<DWORD>(wparam);
            const auto timestamp = static_cast<DWORD>(wparam >> 32);
            // WinEvent callbacks can arrive after an explicit capture/command.
            // Ignore historical same-HWND events already represented by that
            // fresh capture (notably the menu's own focus restoration).
            const auto now = GetTickCount64();
            const auto age = static_cast<DWORD>(static_cast<DWORD>(now) - timestamp);
            const bool newer = now >= context_captured_at_ && now - context_captured_at_ >= age;
            const bool logical_change = current_ && event == EVENT_OBJECT_FOCUS && source == current_->focus && newer;
            capture(logical_change); schedule(); return 0;
        }
        case result_message: complete(); return 0;
        case WM_HOTKEY:
            if (hotkey_ && hotkey_->matches(wparam, lparam) && !paused_ && !editing_ && !suspended_ && !menu_open_ &&
                win32::hotkey_message_is_current(static_cast<DWORD>(GetMessageTime()), GetTickCount64(), hotkey_since_)) choose(std::nullopt);
            return 0;
        case tray_message:
            if (lparam == WM_RBUTTONUP || lparam == WM_LBUTTONUP) menu();
            if (lparam == WM_LBUTTONDBLCLK) settings();
            return 0;
        case WM_WTSSESSION_CHANGE:
            if (wparam == WTS_SESSION_LOCK) suspend(session_lock);
            if (wparam == WTS_SESSION_UNLOCK) wake(session_lock);
            return 0;
        case WM_POWERBROADCAST:
            if (wparam == PBT_APMSUSPEND) suspend(system_sleep);
            if (wparam == PBT_APMRESUMEAUTOMATIC) wake(system_sleep);
            return TRUE;
        case WM_CLOSE: PostQuitMessage(0); return 0;
        }
        return DefWindowProcW(window_, message, wparam, lparam);
    }
    // Session and power notifications can overlap or repeat. Save the target
    // once and restore it only after both reasons have cleared.
    enum SuspendReason : unsigned { session_lock = 1, system_sleep = 2 };
    void suspend(SuspendReason reason) {
        const bool already_suspended = suspended_ != 0;
        suspended_ |= reason;
        if (already_suspended) return;
        before_suspend_ = {policy_.target(), paused_}; freeze(); detail_ = L"会话暂停"; tray();
    }
    void wake(SuspendReason reason) {
        if (!(suspended_ & reason)) return;
        suspended_ &= ~reason;
        if (suspended_) return;
        std::wstring error;
        if (!activate(before_suspend_, error)) detail_ = error;
        tray();
    }
    HWND window_{};
    HICON icon_{};
    HWINEVENTHOOK foreground_hook_{}, focus_hook_{};
    UINT taskbar_created_{};
    std::uint64_t hotkey_since_{};
    bool elevated_{}, paused_{}, editing_{}, restarting_{}, busy_{}, menu_open_{}, handoff_uncertain_{}, exclusions_ready_{}, exclusions_prepared_{}, active_context_{}, tray_registered_{}, tray_requested_{};
    unsigned suspended_{}, failures_{};
    std::uint64_t context_epoch_{}, next_check_{}, context_captured_at_{}, next_exclusion_check_{}, next_tray_retry_{};
    std::wstring detail_{L"正在初始化"}, config_problem_, last_tray_, current_application_, current_executable_, exclusion_error_;
    std::filesystem::path directory_;
    storage::ExclusionList exclusions_, executable_exclusions_;
    storage::Settings settings_;
    Policy policy_;
    win32::RuntimeSnapshot before_suspend_;
    win32::InstanceLease lease_;
    std::unique_ptr<win32::Hotkey> hotkey_;
    std::unique_ptr<ImeWorker> worker_;
    std::optional<win32::InputContext> current_;
    struct DeferredChoice { Mode mode; win32::InputContext context; std::uint64_t after; };
    std::optional<DeferredChoice> deferred_choice_;
};
}

#ifndef YIG_APPLICATION_TESTS
_Use_decl_annotations_
int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int) {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    const auto initialized = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    int argc{}; auto** argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (!argv) return 1;
    std::vector<std::wstring_view> arguments;
    for (int i = 1; i < argc; ++i) arguments.emplace_back(argv[i]);
    const auto parsed = yig::win32::parse_startup_arguments(arguments);
    LocalFree(argv);
    int result{};
    if (!parsed.error.empty()) result = 1;
    else { Application application; result = application.run(parsed); }
    if (SUCCEEDED(initialized)) CoUninitialize();
    return result;
}
#endif
