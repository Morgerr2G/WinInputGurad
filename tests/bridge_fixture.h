#pragma once
#include <Windows.h>
#include <cstdint>
#include <type_traits>

namespace yig::test {
inline constexpr DWORD fixture_magic = 0x59494754;
inline constexpr UINT sample_edit = WM_APP + 72;

struct Snapshot {
    BOOL pinyin{}, open{}, conversion_ok{};
    DWORD conversion{}, sentence{};
    LONG composition_bytes{-1};
};

// Both fixture architectures map these exact bytes. Native HWND/HANDLE values
// must never appear in this structure; Windows USER handles occupy 32 bits.
struct FixtureChannel {
    DWORD magic{fixture_magic}, controller_pid{}, pid{}, thread{};
    std::uint32_t window{}, edits[2]{};
    wchar_t class_name[96]{};
    Snapshot sample{};
    volatile LONG sample_sequence{};
};
static_assert(std::is_standard_layout_v<FixtureChannel>);
static_assert(sizeof(FixtureChannel) == 248);

inline std::uint32_t fixture_encode(HWND window) {
    return static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(window));
}
inline HWND fixture_decode(std::uint32_t window) {
    return reinterpret_cast<HWND>(static_cast<std::intptr_t>(static_cast<std::int32_t>(window)));
}
}
