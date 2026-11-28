#pragma once
#include <Windows.h>
#include <cstdint>
#include <cstddef>
#include <type_traits>

namespace yig::win32::bridge {
inline constexpr wchar_t message_name[] = L"YinputGuard.ImeBridge.3";
inline constexpr std::uint32_t signature = 0x59494733;
inline constexpr std::uint32_t protocol_version = 3;
// Windows user handles use the low 32 bits across WOW64. Never put a native
// pointer, size_t, WPARAM or HANDLE in the shared wire layout.
inline std::uint32_t encode_window(HWND window) noexcept {
    return static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(window));
}
inline HWND decode_window(std::uint32_t window) noexcept {
    return reinterpret_cast<HWND>(static_cast<std::intptr_t>(static_cast<std::int32_t>(window)));
}
inline HANDLE decode_handle(std::uint32_t handle) noexcept {
    return reinterpret_cast<HANDLE>(static_cast<std::uintptr_t>(handle));
}
enum class Command : std::uint32_t { query, cancel, english, chinese };
enum class Status : std::uint32_t { unavailable, ok, stale, unsupported, composition_unknown, composing, unverified };
enum State : LONG { idle, pending, working, complete };
enum HostState : LONG { host_starting, host_ready, host_stopped, host_failed };
struct Response {
    Status status{Status::unavailable};
    BOOL pinyin{}, open{}, conversion_ok{};
    DWORD conversion{}, sentence{};
    // -1 = unknown, 0 = none, 1 = active. No text crosses the channel.
    LONG composition{-1};
};
struct alignas(8) Channel {
    std::uint32_t magic{signature}, version{protocol_version};
    DWORD controller_pid{}, target_pid{}, target_thread{};
    std::uint32_t foreground{}, focus{}, cookie{};
    std::uint64_t deadline{}, sequence{};
    volatile LONG state{idle};
    volatile LONG valid{1}; // Revoked by the controller before replacing an intent.
    Command command{Command::query};
    Response response{};
    volatile LONG helper_state{host_starting};
    DWORD helper_error{};
    // AppContainer cannot reopen the controller. The controller duplicates
    // its own process (QUERY_LIMITED_INFORMATION | SYNCHRONIZE) and primary
    // token (TOKEN_QUERY only) into the target. These are borrowed handles,
    // never pseudo-handles, SID assertions, or impersonation capabilities.
    // Ordinary desktop targets leave both fields zero and use OpenProcess.
    std::uint32_t controller_process_handle{}, controller_token_handle{};
};
static_assert(std::is_standard_layout_v<Channel> && std::is_trivially_copyable_v<Channel>);
static_assert(sizeof(Response) == 28 && sizeof(Channel) == 104 && alignof(Channel) == 8);
static_assert(offsetof(Channel, foreground) == 20 && offsetof(Channel, cookie) == 28);
static_assert(offsetof(Channel, deadline) == 32 && offsetof(Channel, sequence) == 40);
static_assert(offsetof(Channel, state) == 48 && offsetof(Channel, valid) == 52);
static_assert(offsetof(Channel, response) == 60 && offsetof(Channel, helper_state) == 88);
static_assert(offsetof(Channel, controller_process_handle) == 96 && offsetof(Channel, controller_token_handle) == 100);
}
