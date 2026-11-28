#pragma once
#include "core/pinyin_mode.h"
#include "platform/win32/process_lifecycle.h"
#include <functional>

namespace yig::win32 {
struct RuntimeSnapshot {
    std::optional<Mode> target;
    bool paused{};
};
struct ControlCallbacks {
    // Must synchronously stop/join IME work and unregister hotkeys; must not throw.
    std::function<void()> freeze;
    // Called only while owning InstanceLease, including restoration after failure.
    // Failure must leave control inactive; freeze() is called defensively as well.
    std::function<bool(const RuntimeSnapshot&, std::wstring&)> activate;
    // Optional for controllers whose freeze() alone proves all work has stopped.
    // Called after freeze(), while still owning the lease, before releasing it.
    // A false result (or exception) means remote work may still run: stay frozen,
    // retain the lease, and never reactivate as part of this failed handoff.
    std::function<bool(std::wstring&)> ready_to_release;
};
struct CandidateLaunch {
    bool started{}, cancelled{};
    DWORD error{};
    std::wstring detail;
    // Optional owned handle, transferred to perform_handoff. Explorer provides
    // no handle, so the candidate is authenticated from its IPC announcement.
    HANDLE process{};
};
using CandidateLauncher = std::function<CandidateLaunch(std::wstring_view arguments)>;
struct HandoffTimeouts {
    std::chrono::milliseconds ready{15000};
    std::chrono::milliseconds transfer{10000};
    std::chrono::milliseconds rollback{3000};
};
enum class HandoffStatus { switched, kept_original, paused_error };
struct HandoffResult {
    HandoffStatus status{HandoffStatus::kept_original};
    bool cancelled{};
    std::wstring error;
};

// Launches a dormant candidate. Only after authentication, freeze() and the
// optional ready_to_release() check does it release the lease. On a late failure
// it restores only after reacquiring the lease AND confirming the candidate's
// attempted activation has stopped, including remote work. A candidate crash
// after activation begins is uncertain and leaves the original paused.
HandoffResult perform_handoff(bool elevated, const RuntimeSnapshot& snapshot,
                              InstanceLease& lease, const ControlCallbacks& callbacks,
                              const CandidateLauncher& launch,
                              const HandoffTimeouts& timeouts = {});

// Startup-only: call BEFORE registering any hotkey or starting IME work. On false
// the candidate MUST exit, never fall back to ordinary startup. A failed cleanup
// keeps the lease until process termination and marks uncertainty so even an
// abandoned mutex cannot incorrectly authorize the original to reactivate.
bool accept_handoff(std::wstring_view id, InstanceLease& lease,
                    const ControlCallbacks& callbacks, RuntimeSnapshot& restored,
                    std::wstring& error,
                    std::chrono::milliseconds timeout = std::chrono::seconds(30));
}
