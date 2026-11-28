#include "core/policy.h"
#include <iostream>
#include <stdexcept>
#include <string>

namespace {
int passed{}, failed{};
void check(bool condition, const char* detail) {
    if (!condition) throw std::runtime_error(detail);
}
template<class F> void test(const char* name, F action) {
    try { action(); ++passed; std::cout << "PASS " << name << '\n'; }
    catch (const std::exception& e) { ++failed; std::cerr << "FAIL " << name << ": " << e.what() << '\n'; }
}
}

int main() {
    using namespace yig;
    test("open alone does not mean Chinese", [] {
        check(decode_mode(true, 0x408) == Mode::english, "non-native mode");
        check(decode_mode(true, 0x409) == Mode::chinese, "native mode");
        check(decode_mode(false, 0x409) == Mode::english, "closed IME");
    });
    test("mode writes preserve punctuation and full width bits", [] {
        check(conversion_for(Mode::english, 0x409) == 0x408, "only native bit removed");
        check(conversion_for(Mode::chinese, 0x408) == 0x409, "only native bit added");
    });
    test("automatic correction never cancels composition", [] {
        check(decide(Mode::english, Mode::chinese, Composition::active, false) == Decision::wait, "must wait");
    });
    test("manual command cancels active composition even if mode already matches", [] {
        check(decide(Mode::chinese, Mode::chinese, Composition::active, true) == Decision::cancel_once, "cancel before matching");
    });
    test("unknown composition never permits a mode write", [] {
        check(decide(Mode::english, Mode::chinese, Composition::unknown, true) == Decision::blocked, "manual guard");
        check(decide(Mode::english, Mode::chinese, Composition::unknown, false) == Decision::blocked, "automatic guard");
    });
    test("known idle composition permits a write", [] {
        check(decide(Mode::english, Mode::chinese, Composition::none, false) == Decision::write, "idle write");
        check(decide(Mode::chinese, Mode::chinese, Composition::none, false) == Decision::verified, "readback match");
    });
    test("startup initializes only from a successful observation", [] {
        Policy p; p.context_changed(1);
        auto first = p.begin().value();
        p.complete(first.token, std::nullopt, Sync::unsynchronized);
        check(!p.target(), "failure must not mean English");
        auto second = p.begin().value();
        p.complete(second.token, Mode::chinese, Sync::verified);
        check(p.target() == Mode::chinese, "initialize from actual");
    });
    test("foreign changes and failures cannot overwrite user target", [] {
        Policy p; p.context_changed(1); p.choose(Mode::english);
        auto op = p.begin().value(); p.complete(op.token, Mode::chinese, Sync::unsynchronized);
        check(p.target() == Mode::english, "observation is not intent");
        check(p.sync() == Sync::unsynchronized, "failure visible");
    });
    test("verified requires actual readback matching the target", [] {
        Policy p; p.context_changed(1); p.choose(Mode::english);
        auto op = p.begin().value(); p.complete(op.token, Mode::chinese, Sync::verified);
        check(p.sync() == Sync::unsynchronized, "mismatched readback cannot be verified");
        op = p.begin().value(); p.complete(op.token, std::nullopt, Sync::verified);
        check(p.sync() == Sync::unsynchronized, "missing readback cannot be verified");
    });
    test("an operation result is accepted only once", [] {
        Policy p; p.context_changed(1); p.choose(Mode::english);
        auto op = p.begin().value();
        check(p.complete(op.token, Mode::english, Sync::verified), "first completion accepted");
        check(!p.current(op.token), "completion consumes token");
        check(!p.complete(op.token, std::nullopt, Sync::unsynchronized), "duplicate completion rejected");
        check(p.sync() == Sync::verified, "duplicate cannot downgrade status");
    });
    test("two toggles preserve intent even while one operation is in flight", [] {
        Policy p; p.context_changed(1); p.choose(Mode::english);
        p.toggle(); auto old = p.begin().value(); p.toggle();
        check(p.target() == Mode::english, "toggle twice");
        check(!p.complete(old.token, Mode::chinese, Sync::verified), "old result rejected");
    });
    test("initialization toggles use parity", [] {
        Policy p; p.context_changed(1); p.toggle(); p.toggle(); p.toggle();
        auto op = p.begin().value(); p.complete(op.token, Mode::english, Sync::verified);
        check(p.target() == Mode::chinese, "three toggles invert initial");
        check(p.sync() != Sync::verified, "new target still needs apply");
    });
    test("initialization failure discards pending toggles", [] {
        Policy p; p.context_changed(1); p.toggle();
        auto op = p.begin().value(); p.complete(op.token, std::nullopt, Sync::unsynchronized);
        op = p.begin().value(); p.complete(op.token, Mode::english, Sync::verified);
        check(p.target() == Mode::english, "failed intent must not replay later");
    });
    test("a Search hotkey survives initial mode discovery and is consumed once", [] {
        Policy p; p.context_changed(1); p.toggle(0x20);
        const auto read = p.begin().value();
        check(!read.desired && !read.hotkey_vk, "initial discovery is read-only");
        p.complete(read.token, Mode::chinese, Sync::verified);
        const auto manual = p.begin().value();
        check(manual.desired == Mode::english && manual.hotkey_vk == 0x20, "apply the original shortcut");
        check(!p.begin()->hotkey_vk, "background polls cannot repeat it");
        p.toggle(0x71); p.context_changed(2);
        check(!p.begin()->hotkey_vk, "a shortcut cannot follow focus");
        p.toggle(0x71); p.choose(Mode::chinese);
        check(!p.begin()->hotkey_vk, "a menu command cannot inherit the previous shortcut");
    });
    test("an even number of shortcuts before discovery does not cancel new input", [] {
        Policy p; p.context_changed(1); p.toggle(0x20); p.toggle(0x20);
        const auto read = p.begin().value(); p.complete(read.token, Mode::chinese, Sync::verified);
        const auto next = p.begin().value();
        check(next.desired == Mode::chinese && !next.hotkey_vk && !next.cancel_allowed,
              "no net switch must not send an Escape");
    });
    test("context change preserves target but invalidates cancellation", [] {
        Policy p; p.context_changed(1); p.choose(Mode::chinese);
        auto old = p.begin().value(); check(old.cancel_allowed, "explicit command authorized");
        p.context_changed(2);
        check(!p.current(old.token), "old context invalidated");
        check(!p.begin()->cancel_allowed, "cancellation cannot transfer");
        check(p.target() == Mode::chinese, "retain target");
    });
    test("cancellation is consumed once and cannot be retried", [] {
        Policy p; p.context_changed(1); p.choose(Mode::english);
        auto first = p.begin().value(); check(first.cancel_allowed, "initial cancellation");
        p.complete(first.token, std::nullopt, Sync::unsynchronized);
        check(!p.begin()->cancel_allowed, "no retry");
    });
    test("latest operation wins within the same intent and context", [] {
        Policy p; p.context_changed(1); p.choose(Mode::english);
        auto old = p.begin().value(); auto latest = p.begin().value();
        check(!p.complete(old.token, Mode::english, Sync::verified), "older validation rejected");
        check(p.complete(latest.token, Mode::english, Sync::verified), "latest accepted");
    });
    test("pause cancels operations and resume reinitializes", [] {
        Policy p; p.context_changed(1); p.choose(Mode::chinese);
        auto old = p.begin().value(); p.pause();
        check(!p.begin(), "paused has no work");
        check(!p.complete(old.token, Mode::chinese, Sync::verified), "old run rejected");
        p.resume(); check(!p.target(), "resume must read fresh state");
    });
    test("no context never grants cancellation for the next window", [] {
        Policy p; p.choose(Mode::chinese);
        check(!p.begin(), "no target window");
        p.context_changed(2);
        check(!p.begin()->cancel_allowed, "new window has no old cancellation");
    });
    std::cout << "RESULT " << passed << " passed, " << failed << " failed\n";
    return failed == 0 ? 0 : 1;
}
