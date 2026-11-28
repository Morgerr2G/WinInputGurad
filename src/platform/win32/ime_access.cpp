#include "platform/win32/ime_access.h"
#include <imm.h>
#include <algorithm>
#include <limits>
namespace yig::win32 {
MessageResult send_bounded(HWND window, UINT message, WPARAM command, LPARAM argument, Deadline deadline) {
    if (!window || !IsWindow(window)) return {Access::invalid_window, 0, ERROR_INVALID_WINDOW_HANDLE};
    if (GetWindowThreadProcessId(window, nullptr) == GetCurrentThreadId()) {
        // Same-thread SendMessageTimeout invokes the procedure directly and ignores its timeout.
        return {Access::failed, 0, ERROR_INVALID_THREAD_ID};
    }
    const auto remaining = std::chrono::ceil<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()).count();
    if (remaining <= 0) return {Access::timeout, 0, ERROR_TIMEOUT};
    const auto budget = static_cast<UINT>((std::min)(remaining, static_cast<decltype(remaining)>(1000)));
    DWORD_PTR value{};
    SetLastError(ERROR_SUCCESS);
    const auto sent = SendMessageTimeoutW(window, message, command, argument,
        SMTO_ABORTIFHUNG | SMTO_BLOCK | SMTO_ERRORONEXIT, budget, &value);
    if (sent) return {Access::ok, value, 0};
    const DWORD error = GetLastError();
    if (error == ERROR_ACCESS_DENIED) return {Access::denied, 0, error};
    if (error == ERROR_TIMEOUT || error == ERROR_SUCCESS) return {Access::timeout, 0, error};
    if (error == ERROR_INVALID_WINDOW_HANDLE) return {Access::invalid_window, 0, error};
    return {Access::failed, 0, error};
}

std::optional<InputContext> context_for(HWND window) {
    if (!window || !IsWindow(window)) return std::nullopt;
    InputContext result{};
    result.focus = window;
    result.foreground = GetAncestor(window, GA_ROOT);
    result.thread = GetWindowThreadProcessId(window, &result.process);
    if (!result.thread || !result.process) return std::nullopt;
    result.layout = GetKeyboardLayout(result.thread);
    result.ime = ImmGetDefaultIMEWnd(window);
    return result;
}

std::optional<InputContext> foreground_context() {
    HWND foreground = GetForegroundWindow();
    if (!foreground) return std::nullopt;
    const DWORD thread = GetWindowThreadProcessId(foreground, nullptr);
    GUITHREADINFO info{sizeof(GUITHREADINFO)};
    if (!thread || !GetGUIThreadInfo(thread, &info) || !info.hwndFocus) return std::nullopt;
    auto result = context_for(info.hwndFocus);
    if (!result || GetForegroundWindow() != foreground) return std::nullopt;
    result->foreground = foreground;
    return result;
}

ImmObservation inspect_imm(HWND window) {
    ImmObservation result{};
    DWORD process{};
    if (!window || !GetWindowThreadProcessId(window, &process)) {
        result.error = ERROR_INVALID_WINDOW_HANDLE;
        return result;
    }
    result.foreign_process = process != GetCurrentProcessId();
    SetLastError(ERROR_SUCCESS);
    const HIMC context = ImmGetContext(window);
    result.error = GetLastError();
    if (!context) return result;
    result.context_available = true;
    result.open = ImmGetOpenStatus(context) != FALSE;
    result.conversion_available = ImmGetConversionStatus(context, &result.conversion, &result.sentence) != FALSE;
    // Query size only, never composition or committed text. A foreign HIMC is
    // not proof of usable cross-process access, even if an API returns zero.
    const LONG bytes = ImmGetCompositionStringW(context, GCS_COMPSTR, nullptr, 0);
    result.raw_composition_bytes = bytes;
    if (!result.foreign_process && result.conversion_available && bytes >= 0) {
        result.composition = bytes == 0 ? Composition::none : Composition::active;
    }
    ImmReleaseContext(window, context);
    return result;
}
}
