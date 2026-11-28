#pragma once
#include "core/pinyin_mode.h"
#include <cstdint>
#include <optional>

namespace yig {
struct Token {
    std::uint64_t run{}, context{}, intent{}, operation{};
    bool operator==(const Token&) const = default;
};
struct Operation {
    Token token;
    std::optional<Mode> desired;
    bool cancel_allowed{};
};
enum class Sync { waiting, verified, unsynchronized, unsupported, paused };
class Policy {
public:
    void context_changed(std::uint64_t id);
    void choose(Mode mode);
    void toggle();
    void pause();
    void resume();
    std::optional<Operation> begin();
    bool complete(Token token, std::optional<Mode> observed, Sync result);
    [[nodiscard]] std::optional<Mode> target() const { return target_; }
    [[nodiscard]] Sync sync() const { return sync_; }
    [[nodiscard]] bool current(Token token) const;
private:
    Token version_{};
    std::uint64_t context_id_{};
    std::optional<Mode> target_;
    std::uint64_t pending_toggles_{};
    bool cancel_pending_{};
    bool paused_{};
    Sync sync_{Sync::waiting};
};
}
