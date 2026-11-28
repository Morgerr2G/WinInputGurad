#pragma once
#include "platform/win32/ime_access.h"

namespace yig::win32 {
struct HookTarget {
    HWND window{}, fallback{};
    DWORD process{}, thread{};
    // Borrowed handle captured and PID-checked when the hook was installed.
    HANDLE original_thread{};
};
// TRUE means the hook has been removed (or was already empty), not that the
// target accepted the wake-up. A failed unhook retains ownership in `hook`.
bool unhook_and_wake(HHOOK& hook, HMODULE& module, const HookTarget& target, Deadline deadline) noexcept;
void wake_hook_target(const HookTarget& target, Deadline deadline) noexcept;
}
