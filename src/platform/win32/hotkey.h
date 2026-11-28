#pragma once
#include <Windows.h>
#include <string>
#include <cstdint>

namespace yig::win32 {
// GetMessageTime is a wrapping 32-bit timestamp, independent of binding age.
constexpr bool hotkey_message_is_current(DWORD message, std::uint64_t now, std::uint64_t bound) noexcept {
    const auto age = static_cast<DWORD>(static_cast<DWORD>(now) - message);
    return age <= 60000 && now >= bound && now - bound >= age;
}
// All operations and destruction must run on the owner's UI thread.
// Reserve both IDs for this object; neither ID may be reused by the caller.
class Hotkey {
public:
    explicit Hotkey(HWND owner, int first_id = 0x5901, int second_id = 0x5902) noexcept;
    ~Hotkey();
    Hotkey(const Hotkey&) = delete;
    Hotkey& operator=(const Hotkey&) = delete;
    Hotkey(Hotkey&&) = delete;
    Hotkey& operator=(Hotkey&&) = delete;

    // Registers the candidate with MOD_NOREPEAT while retaining the old binding.
    // Repeating the current binding succeeds without unregistering it.
    bool prepare(UINT modifiers, UINT key, std::wstring& error);
    bool commit(std::wstring& error);
    void rollback() noexcept;
    bool bind(UINT modifiers, UINT key, std::wstring& error);
    void release() noexcept;
    bool registered() const noexcept { return active_id_ != 0; }
    int id() const noexcept { return active_id_; }
    // Rejects queued messages for old or uncommitted bindings.
    bool matches(WPARAM id, LPARAM combination) const noexcept;

private:
    HWND owner_{};
    DWORD thread_{};
    int first_id_{}, second_id_{};
    int active_id_{}, candidate_id_{};
    UINT active_modifiers_{}, active_key_{};
    UINT candidate_modifiers_{}, candidate_key_{};
    bool check_context(std::wstring& error) const;
};
}
