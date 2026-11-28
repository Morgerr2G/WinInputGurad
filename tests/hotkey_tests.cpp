#include "platform/win32/hotkey.h"
#include <iostream>

namespace {
int failures = 0;
int checks = 0;
void require(bool value, const char* name) {
    ++checks;
    std::cout << (value ? "PASS " : "FAIL ") << name << '\n';
    if (!value) ++failures;
}
}
int main() {
    using yig::win32::Hotkey;
    using yig::win32::hotkey_message_is_current;
    require(hotkey_message_is_current(0x80000011, 0x80000012ULL, 1), "binding older than 24 days accepts fresh key");
    require(hotkey_message_is_current(0xfffffff0, 0x100000010ULL, 0xffffff00), "message timestamp wrap is accepted");
    require(!hotkey_message_is_current(99, 110, 100), "message before latest binding is rejected");
    require(!hotkey_message_is_current(1, 70000, 0), "excessively delayed hotkey is rejected");
    constexpr UINT modifiers = MOD_CONTROL | MOD_ALT | MOD_SHIFT;
    const auto instance = GetModuleHandleW(nullptr);
    WNDCLASSW wc{};
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = instance;
    wc.lpszClassName = L"YinputGuard.HotkeyTest";
    if (!RegisterClassW(&wc)) return 2;
    const HWND window = CreateWindowW(wc.lpszClassName, L"", 0, 0, 0, 0, 0,
                                     HWND_MESSAGE, nullptr, instance, nullptr);
    if (!window) return 2;
    std::wstring error;
    UINT first = 0, second = 0;
    // Reserve only unused combinations briefly; never send keyboard input.
    for (UINT key = VK_F5; key <= VK_F11; ++key) {
        const int id = first ? 0x5914 : 0x5913;
        if (RegisterHotKey(window, id, modifiers | MOD_NOREPEAT, key)) {
            if (!first) first = key;
            else { second = key; break; }
        }
    }
    if (!first || !second) {
        if (first) UnregisterHotKey(window, 0x5913);
        DestroyWindow(window);
        UnregisterClassW(wc.lpszClassName, instance);
        std::cerr << "Hotkey fixture unavailable; two unused test combinations are required\n";
        return 2;
    }
    UnregisterHotKey(window, 0x5913);
    {
        Hotkey binding(window);
        require(binding.bind(modifiers, first, error) && error.empty() && binding.registered(),
                "binds an unused combination");
        const int original_id = binding.id();
        require(binding.matches(static_cast<WPARAM>(original_id), MAKELPARAM(modifiers, first)),
                "accepts the active hotkey message");
        require(binding.bind(modifiers, first, error) && binding.id() == original_id,
                "same combination is retained without re-registering");
        require(!binding.prepare(modifiers, second, error) && !error.empty() &&
                binding.id() == original_id && binding.registered(),
                "conflict leaves old binding active");
        require(!RegisterHotKey(window, 0x5915, modifiers | MOD_NOREPEAT, first),
                "old combination remains registered after conflict");
        UnregisterHotKey(window, 0x5915);
        UnregisterHotKey(window, 0x5914);
        require(binding.prepare(modifiers, second, error) && binding.id() == original_id,
                "prepares a free candidate without committing it");
        require(!RegisterHotKey(window, 0x5915, modifiers | MOD_NOREPEAT, first),
                "prepare keeps the original reservation");
        UnregisterHotKey(window, 0x5915);
        require(!binding.matches(static_cast<WPARAM>(original_id), MAKELPARAM(modifiers, second)),
                "uncommitted candidate cannot trigger the action");
        binding.rollback();
        require(RegisterHotKey(window, 0x5914, modifiers | MOD_NOREPEAT, second) &&
                binding.id() == original_id,
                "rollback frees the candidate and retains the old binding");
        UnregisterHotKey(window, 0x5914);
        require(binding.prepare(modifiers, second, error) && binding.commit(error) &&
                binding.id() != original_id,
                "commit promotes the candidate under a new ID");
        require(!binding.matches(static_cast<WPARAM>(original_id), MAKELPARAM(modifiers, first)),
                "queued old hotkey messages are ignored after commit");
        require(RegisterHotKey(window, 0x5913, modifiers | MOD_NOREPEAT, first),
                "commit releases the old combination");
        UnregisterHotKey(window, 0x5913);
        require(!binding.prepare(0, 'A', error) && !error.empty() && binding.registered(),
                "invalid candidate leaves the active combination intact");
    }
    require(RegisterHotKey(window, 0x5914, modifiers | MOD_NOREPEAT, second),
            "destruction releases the active hotkey");
    UnregisterHotKey(window, 0x5914);
    DestroyWindow(window);
    UnregisterClassW(wc.lpszClassName, instance);
    std::cout << "RESULT " << (checks - failures) << " passed, " << failures << " failed\n";
    return failures == 0 ? 0 : 1;
}
