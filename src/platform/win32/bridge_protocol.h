#pragma once
#include <Windows.h>
#include <cstdint>

namespace yig::win32::bridge {
inline constexpr wchar_t message_name[] = L"YinputGuard.ImeBridge.1";
inline constexpr std::uint32_t signature = 0x59494732;
enum class Command : std::uint32_t { query, cancel, english, chinese };
enum class Status : std::uint32_t { unavailable, ok, stale, unsupported, composition_unknown, composing, unverified };
enum State : LONG { idle, pending, working, complete };
struct Response {
    Status status{Status::unavailable};
    BOOL pinyin{}, open{}, conversion_ok{};
    DWORD conversion{}, sentence{};
    // -1 = unknown, 0 = none, 1 = active. No text crosses the channel.
    LONG composition{-1};
};
struct Channel {
    std::uint32_t magic{signature}, version{1};
    DWORD controller_pid{}, target_pid{}, target_thread{};
    HWND foreground{}, focus{};
    std::uintptr_t cookie{};
    std::uint64_t deadline{}, sequence{};
    volatile LONG state{idle};
    volatile LONG valid{1}; // Revoked by the controller before replacing an intent.
    Command command{Command::query};
    Response response{};
};
}
