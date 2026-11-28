#include "platform/win32/hook_cleanup.h"

namespace yig::win32 {
bool unhook_and_wake(HHOOK& hook, HMODULE& module, const HookTarget& target, Deadline deadline) noexcept {
    const bool had_hook = hook != nullptr;
    if (hook) {
        SetLastError(ERROR_SUCCESS);
        if (!UnhookWindowsHookEx(hook)) {
            const DWORD error = GetLastError();
            const bool thread_exited = target.original_thread &&
                WaitForSingleObject(target.original_thread, 0) == WAIT_OBJECT_0;
            if (error != ERROR_INVALID_HOOK_HANDLE && !thread_exited) return false;
        }
    }
    // Windows also invalidates a hook when its target thread exits. Only the
    // invalid-hook result or signaled original-thread handle proves it is gone;
    // a vanished HWND alone
    // would not prove that the original thread's hook had been removed.
    hook = nullptr;
    // Finish the installer's local lifetime before asking the target to process
    // the removal. This also handles connections that failed before hook setup.
    if (module) {
        if (!FreeLibrary(module)) return false;
        module = nullptr;
    }
    if (!had_hook) return true;
    wake_hook_target(target, deadline);
    return true;
}
void wake_hook_target(const HookTarget& target, Deadline deadline) noexcept {
    const auto same_target = [&](HWND window) {
        DWORD actual_process{};
        return window && target.process && target.thread &&
            GetWindowThreadProcessId(window, &actual_process) == target.thread && actual_process == target.process;
    };
    const auto current_window = [&] {
        if (same_target(target.window)) return target.window;
        return same_target(target.fallback) ? target.fallback : nullptr;
    };
    const auto window = current_window();
    if (!window) return;
    const auto per_target_deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(50);
    if (deadline > per_target_deadline) deadline = per_target_deadline;
    // An idle target can keep the hook DLL mapped after a successful unhook.
    // A harmless dispatch lets Windows perform its deferred hook cleanup.
    // Never use SMTO_NOTIMEOUTIFNOTHUNG: exit must remain bounded even when
    // an accessible target is busy, hung, or protected from our message.
    if (send_bounded(window, WM_NULL, 0, 0, deadline).status == Access::ok) return;
    if (const auto fallback = current_window()) PostMessageW(fallback, WM_NULL, 0, 0);
}
}
