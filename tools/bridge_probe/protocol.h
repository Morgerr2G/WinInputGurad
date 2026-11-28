#pragma once
#include <Windows.h>
#include <cstdint>

namespace yig::probe {
inline constexpr wchar_t fixture_class[] = L"YinputGuard.BridgeFixture.v1";
inline constexpr wchar_t channel_property[] = L"YinputGuard.BridgeFixture.Channel";
inline constexpr wchar_t message_name[] = L"YinputGuard.BridgeProbe.v1";
inline constexpr UINT validate_english = WM_APP + 50;
inline constexpr std::uint32_t magic = 0x59494731;
enum class Command : std::uint32_t { query, cancel, english, chinese };
enum class Result : std::uint32_t { not_implemented, ok, bad_request, stale_context, no_context,
    identity_unknown, unknown_composition, composing, api_failed, not_verified };
enum State : LONG { idle, pending, working, complete, expired };
struct Response {
    Result result{Result::not_implemented};
    bool pinyin{}, open{}, conversion_ok{}, api_ok{};
    DWORD conversion{}, sentence{};
    LONG composition_bytes{-1};
    LONG tsf_open{-1}, tsf_conversion{-1};
};
inline bool confirmed_idle(const Response& response) {
    return response.result == Result::ok && response.pinyin && response.conversion_ok && response.composition_bytes == 0;
}
// Anonymous mapping inherited only by the disposable child. No named IPC,
// arbitrary HWND targets, text payloads, paths, or commands are accepted.
struct Channel {
    std::uint32_t signature{magic};
    std::uint32_t version{1};
    DWORD controller_pid{}, fixture_pid{};
    HWND fixture{}, edit{};
    volatile LONG state{idle};
    std::uint64_t sequence{}, deadline{};
    Command command{Command::query};
    Response response{};
};
}
