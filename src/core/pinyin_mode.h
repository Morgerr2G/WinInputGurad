#pragma once
#include <cstdint>

namespace yig {
enum class Mode { english, chinese };
enum class Composition { none, active, unknown };
enum class Decision { verified, wait, cancel_once, write, blocked };

Mode decode_mode(bool open, std::uint32_t conversion) noexcept;
std::uint32_t conversion_for(Mode desired, std::uint32_t previous) noexcept;
Decision decide(Mode desired, Mode actual, Composition composition,
                bool manual_cancel) noexcept;
}
