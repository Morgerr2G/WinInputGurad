#include "platform/win32/ime_access.h"
#include "../tools/bridge_probe/protocol.h"
#include <future>
#include <iostream>
#include <thread>

namespace {
constexpr UINT query_zero = WM_APP + 1;
constexpr UINT query_slow = WM_APP + 2;
LRESULT CALLBACK procedure(HWND w, UINT m, WPARAM a, LPARAM b) {
    if (m == query_zero) return 0;
    if (m == query_slow) { Sleep(200); return 17; }
    if (m == WM_CLOSE) { DestroyWindow(w); return 0; }
    if (m == WM_DESTROY) { PostQuitMessage(0); return 0; }
    return DefWindowProcW(w, m, a, b);
}
}
int main() {
    using namespace yig::win32;
    using namespace std::chrono;
    std::promise<HWND> ready;
    auto future = ready.get_future();
    std::jthread target([&] {
        WNDCLASSW wc{}; wc.lpfnWndProc = procedure; wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = L"YinputGuard.TransportTest";
        RegisterClassW(&wc);
        HWND w = CreateWindowW(wc.lpszClassName, L"", 0, 0, 0, 10, 10, nullptr, nullptr, wc.hInstance, nullptr);
        ready.set_value(w);
        if (!w) return;
        MSG message{};
        while (GetMessageW(&message, nullptr, 0, 0) > 0) DispatchMessageW(&message);
        UnregisterClassW(wc.lpszClassName, wc.hInstance);
    });
    HWND w = future.get();
    if (!w) { std::cerr << "Fixture creation failed\n"; return 2; }
    int failed = 0;
    const auto require = [&](bool value, const char* name) {
        std::cout << (value ? "PASS " : "FAIL ") << name << '\n';
        if (!value) ++failed;
    };
    auto result = send_bounded(w, query_zero, 0, 0, steady_clock::now() + milliseconds(100));
    require(result.status == Access::ok && result.value == 0, "zero response is valid data, not transport failure");
    const auto start = steady_clock::now();
    result = send_bounded(w, query_slow, 0, 0, start + milliseconds(25));
    require(result.status == Access::timeout && steady_clock::now() - start < milliseconds(180), "unresponsive window has a bounded wait");
    result = send_bounded(w, query_zero, 0, 0, steady_clock::now() - milliseconds(1));
    require(result.status == Access::timeout, "expired deadline does not send a message");
    result = send_bounded(nullptr, query_zero, 0, 0, steady_clock::now() + milliseconds(25));
    require(result.status == Access::invalid_window, "null target is not a successful English observation");
    WNDCLASSW local_class{};
    local_class.lpfnWndProc = procedure; local_class.hInstance = GetModuleHandleW(nullptr);
    local_class.lpszClassName = L"YinputGuard.SameThreadTest";
    RegisterClassW(&local_class);
    const HWND local = CreateWindowW(local_class.lpszClassName, L"", 0, 0, 0, 10, 10,
                                    nullptr, nullptr, local_class.hInstance, nullptr);
    const auto same_thread_start = steady_clock::now();
    result = send_bounded(local, query_slow, 0, 0, same_thread_start + milliseconds(25));
    require(result.status == Access::failed && result.error == ERROR_INVALID_THREAD_ID &&
            steady_clock::now() - same_thread_start < milliseconds(180), "same-thread dispatch is refused because Win32 cannot bound it");
    yig::probe::Response sample{};
    sample.result = yig::probe::Result::ok; sample.pinyin = true; sample.conversion_ok = true; sample.composition_bytes = 0;
    require(yig::probe::confirmed_idle(sample), "valid Pinyin idle observation is usable");
    sample.pinyin = false;
    require(!yig::probe::confirmed_idle(sample), "losing Pinyin identity cannot count as English success");
    sample.pinyin = true; sample.result = yig::probe::Result::stale_context;
    require(!yig::probe::confirmed_idle(sample), "stale result cannot confirm cancellation");
    DestroyWindow(local);
    UnregisterClassW(local_class.lpszClassName, local_class.hInstance);
    PostMessageW(w, WM_CLOSE, 0, 0);
    target.join();
    std::cout << "RESULT " << (8 - failed) << " passed, " << failed << " failed\n";
    return failed == 0 ? 0 : 1;
}
