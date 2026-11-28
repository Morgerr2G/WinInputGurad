#include "core/pinyin_mode.h"
namespace yig {
Mode decode_mode(bool open, std::uint32_t conversion) noexcept {
    return open && (conversion & 1U) != 0 ? Mode::chinese : Mode::english;
}
std::uint32_t conversion_for(Mode desired, std::uint32_t previous) noexcept {
    return desired == Mode::chinese ? previous | 1U : previous & ~1U;
}
Decision decide(Mode desired, Mode actual, Composition composition, bool manual_cancel) noexcept {
    if (composition == Composition::active) {
        return manual_cancel ? Decision::cancel_once : Decision::wait;
    }
    if (desired == actual && !manual_cancel) return Decision::verified;
    if (composition == Composition::unknown) return Decision::blocked;
    return desired == actual ? Decision::verified : Decision::write;
}
}
