#include "core/policy.h"
#include <utility>
namespace yig {
namespace {
Mode opposite(Mode mode) { return mode == Mode::english ? Mode::chinese : Mode::english; }
}
void Policy::context_changed(std::uint64_t id) {
    if (context_id_ == id) return;
    context_id_ = id;
    ++version_.context;
    pending_toggles_ = 0;
    cancel_pending_ = false;
    if (!paused_) sync_ = Sync::waiting;
}
void Policy::choose(Mode mode) {
    ++version_.intent;
    target_ = mode;
    pending_toggles_ = 0;
    cancel_pending_ = !paused_ && context_id_ != 0;
    if (!paused_) sync_ = Sync::waiting;
}
void Policy::toggle() {
    if (paused_) return;
    ++version_.intent;
    if (target_) target_ = opposite(*target_);
    else if (context_id_ != 0) ++pending_toggles_;
    cancel_pending_ = context_id_ != 0;
    sync_ = Sync::waiting;
}
void Policy::pause() {
    ++version_.run;
    paused_ = true;
    pending_toggles_ = 0;
    cancel_pending_ = false;
    sync_ = Sync::paused;
}
void Policy::resume() {
    ++version_.run;
    paused_ = false;
    target_.reset();
    pending_toggles_ = 0;
    cancel_pending_ = false;
    sync_ = Sync::waiting;
}
std::optional<Operation> Policy::begin() {
    if (paused_ || context_id_ == 0) return std::nullopt;
    ++version_.operation;
    // Initialization only reads; preserve the one-shot intent until its target is known.
    const bool cancel = target_ ? std::exchange(cancel_pending_, false) : false;
    return Operation{version_, target_, cancel};
}
bool Policy::complete(Token token, std::optional<Mode> observed, Sync result) {
    if (!current(token)) return false;
    ++version_.operation; // Completion consumes the operation; duplicate delivery is stale.
    sync_ = result;
    if (!target_) {
        if (observed) {
            target_ = (pending_toggles_ % 2 != 0) ? opposite(*observed) : *observed;
            if (pending_toggles_ != 0) sync_ = Sync::waiting;
        } else {
            cancel_pending_ = false;
        }
        pending_toggles_ = 0;
    }
    if (sync_ == Sync::verified && (!observed || observed != target_)) sync_ = Sync::unsynchronized;
    return true;
}
bool Policy::current(Token token) const {
    return !paused_ && context_id_ != 0 && token == version_;
}
}
