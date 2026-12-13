// Exercise Application's actual Shell boundary without registering the
// production GUID in Explorer or creating persistent test tray history.
#include <Windows.h>
#include <shellapi.h>
#include "platform/win32/privilege_restart.h"
#include <deque>
#include <iostream>
#include <vector>
namespace {
struct Call { DWORD action; NOTIFYICONDATAW data; };
std::vector<Call> calls;
std::deque<BOOL> responses;
HWND shell_owner{};
bool reject_deletion{};
BOOL WINAPI capture_icon(DWORD action, PNOTIFYICONDATAW data) {
    calls.push_back({action, *data});
    if (!responses.empty()) {
        const auto response = responses.front(); responses.pop_front();
        if (!response) return FALSE;
    }
    if (action == NIM_ADD) {
        if (shell_owner) return FALSE;
        shell_owner = data->hWnd;
    } else if (action == NIM_DELETE) {
        if (reject_deletion || !shell_owner) return FALSE;
        shell_owner = nullptr;
    } else if (action == NIM_MODIFY && !shell_owner) return FALSE;
    return TRUE;
}
std::function<yig::win32::HandoffResult(const yig::win32::RuntimeSnapshot&,
    yig::win32::InstanceLease&, const yig::win32::ControlCallbacks&)> handoff;
}
namespace yig::win32 {
HandoffResult capture_restart(bool, const RuntimeSnapshot& state, InstanceLease& lease,
                               const ControlCallbacks& callbacks, const HandoffTimeouts& = {}) {
    return handoff(state, lease, callbacks);
}
}
#define Shell_NotifyIconW capture_icon
#define restart_with_privilege capture_restart
#define YIG_APPLICATION_TESTS
#include "../src/app/main.cpp"
#undef Shell_NotifyIconW
#undef restart_with_privilege

namespace {
int checks{}, failures{};
void require(bool value, const char* name) {
    ++checks; if (!value) ++failures;
    std::cout << (value ? "PASS " : "FAIL ") << name << '\n';
}
constexpr GUID expected_guid{0x9977c400, 0xa20e, 0x45b6, {0x86, 0x52, 0x1e, 0x83, 0x32, 0xb6, 0x1b, 0x3b}};
bool identified(const Call& call) {
    return (call.data.uFlags & NIF_GUID) != 0 && IsEqualGUID(call.data.guidItem, expected_guid);
}
std::size_t count(DWORD action) {
    return static_cast<std::size_t>(std::count_if(calls.begin(), calls.end(),
        [=](const auto& call) { return call.action == action; }));
}
struct ApplicationChecks {
    static void initialize(Application& app, std::wstring_view name) {
        app.window_ = CreateWindowExW(0, L"STATIC", L"Tray boundary fixture", 0,
            0, 0, 0, 0, HWND_MESSAGE, nullptr, GetModuleHandleW(nullptr), nullptr);
        app.hotkey_ = std::make_unique<win32::Hotkey>(app.window_);
        app.paused_ = true;
        std::wstring error;
        app.lease_ = win32::InstanceLease::create(error, name);
        require(app.window_ && app.lease_.acquire(std::chrono::milliseconds(0), error),
                "create an isolated paused controller with its own lease");
    }
    static void run() {
        const auto name = L"YinputGuard.TrayTest." + std::to_wstring(GetCurrentProcessId());
        Application app;
        initialize(app, name);
        calls.clear();
        app.tray(true);
        require(count(NIM_ADD) == 1 && identified(calls.front()), "initial icon uses the persistent application GUID");
        // Neither notification source can resume the other. Keep this fixture
        // manually paused so even the final wake never controls a real window.
        app.policy_.choose(Mode::chinese);
        app.handle(WM_WTSSESSION_CHANGE, WTS_SESSION_LOCK, 0);
        app.handle(WM_POWERBROADCAST, PBT_APMSUSPEND, 0);
        app.handle(WM_POWERBROADCAST, PBT_APMRESUMEAUTOMATIC, 0);
        require(app.suspended_, "resuming power cannot reactivate a locked session");
        app.handle(WM_WTSSESSION_CHANGE, WTS_SESSION_UNLOCK, 0);
        require(!app.suspended_ && app.paused_ && app.policy_.target() == Mode::chinese,
                "the last resume preserves manual pause and the original IME target");
        app.handle(WM_POWERBROADCAST, PBT_APMSUSPEND, 0);
        app.handle(WM_WTSSESSION_CHANGE, WTS_SESSION_LOCK, 0);
        app.handle(WM_WTSSESSION_CHANGE, WTS_SESSION_UNLOCK, 0);
        app.handle(WM_WTSSESSION_CHANGE, WTS_SESSION_UNLOCK, 0);
        require(app.suspended_, "even a duplicate unlock cannot resume a sleeping controller");
        app.handle(WM_POWERBROADCAST, PBT_APMRESUMEAUTOMATIC, 0);
        require(!app.suspended_ && app.paused_, "matching power resume clears only the remaining suspension");
        calls.clear();
        app.detail_ = L"changed state"; app.tray();
        require(count(NIM_MODIFY) == 1 && identified(calls.front()), "state changes modify the same GUID icon");
        calls.clear(); app.notify(L"fixture notification");
        require(calls.size() == 1 && identified(calls.front()) && (calls.front().data.uFlags & NIF_INFO),
                "notifications target the same GUID icon");
        calls.clear();
        app.detail_ = L"retry state"; responses.push_back(FALSE); app.tray();
        app.next_exclusion_check_ = GetTickCount64() + 10000;
        Sleep(1100); app.handle(WM_TIMER, 1, 0);
        require(count(NIM_MODIFY) == 2, "the timer retries a failed status update while control is paused");
        calls.clear();
        app.taskbar_created_ = RegisterWindowMessageW(L"TaskbarCreated");
        shell_owner = nullptr; // Explorer discarded its live registrations.
        app.handle(app.taskbar_created_, 0, 0);
        require(count(NIM_ADD) == 1 && identified(calls.front()), "Explorer restart restores the same persistent identity");
        calls.clear(); responses.push_back(FALSE); shell_owner = nullptr;
        app.handle(app.taskbar_created_, 0, 0);
        app.next_exclusion_check_ = GetTickCount64() + 5000;
        Sleep(1100); app.handle(WM_TIMER, 1, 0);
        require(count(NIM_ADD) == 2, "a temporarily unavailable Explorer does not leave the controller permanently without an icon");
        calls.clear();
        handoff = [&](const auto& state, auto&, const auto& callbacks) {
            callbacks.freeze();
            require(count(NIM_DELETE) == 1 && identified(calls.back()), "handoff releases the old icon before yielding control");
            std::wstring error;
            require(callbacks.activate(state, error), "failed handoff can restore paused controller and tray");
            require(count(NIM_ADD) == 1 && identified(calls.back()), "handoff rollback restores the same GUID");
            return win32::HandoffResult{win32::HandoffStatus::kept_original, true, {}};
        };
        app.change_privilege(true);
        calls.clear();
        Application successor;
        handoff = [&](const auto&, auto& lease, const auto& callbacks) {
            callbacks.freeze();
            std::wstring error;
            require(callbacks.ready_to_release(error) && lease.release(error), "old controller releases a quiet lease");
            initialize(successor, name);
            successor.tray(true);
            return win32::HandoffResult{win32::HandoffStatus::switched, false, {}};
        };
        app.change_privilege(true);
        calls.clear(); app.cleanup();
        require(count(NIM_DELETE) == 0, "exiting the old controller cannot delete its successor's GUID icon");
        MSG quit{}; PeekMessageW(&quit, nullptr, WM_QUIT, WM_QUIT, PM_REMOVE);
        calls.clear(); successor.cleanup();
        require(count(NIM_DELETE) == 1 && identified(calls.front()), "the current owner removes exactly its own GUID icon");
        calls.clear();
        Application dormant;
        initialize(dormant, name + L".dormant");
        calls.clear(); dormant.cleanup();
        require(count(NIM_DELETE) == 0, "a never-registered instance cannot delete another process's icon");
        Application candidate;
        initialize(candidate, name + L".candidate");
        calls.clear(); responses.push_back(FALSE);
        auto callbacks = candidate.handoff_callbacks();
        std::wstring error;
        require(!callbacks.activate({std::nullopt, true}, error) && !error.empty(),
                "a candidate cannot report successful takeover without registering its tray icon");
        callbacks.freeze(); candidate.cleanup();
        require(count(NIM_DELETE) == 0, "failed candidate activation never deletes an existing GUID owner");
        Application rejected;
        initialize(rejected, name + L".rejected");
        calls.clear(); responses.push_back(FALSE); rejected.tray(true);
        rejected.notify(L"must not affect another owner"); rejected.cleanup();
        require(calls.size() == 1 && calls.front().action == NIM_ADD,
                "a failed GUID registration cannot send notifications or delete the existing owner");
        Application blocked;
        initialize(blocked, name + L".delete-failure");
        blocked.tray(true);
        calls.clear(); reject_deletion = true;
        auto blocked_callbacks = blocked.handoff_callbacks();
        blocked_callbacks.freeze();
        require(!blocked_callbacks.ready_to_release(error) && blocked.lease_.owns_control() &&
                blocked.tray_registered_ && shell_owner == blocked.window_,
                "failed icon deletion preserves ownership and refuses control transfer for parent or candidate");
        reject_deletion = false;
        calls.clear();
        require(blocked_callbacks.activate({std::nullopt, true}, error) && count(NIM_ADD) == 0 && count(NIM_MODIFY) == 1,
                "rollback after failed deletion updates the retained icon instead of colliding with its GUID");
        blocked.cleanup();
        require(!shell_owner, "cleanup can still delete a retained icon after the transient failure ends");
    }
};
}
int main() {
    ApplicationChecks::run();
    std::cout << "RESULT " << checks - failures << " passed, " << failures << " failed\n";
    return failures ? 1 : 0;
}
