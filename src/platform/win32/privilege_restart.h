#pragma once
#include "platform/win32/instance_handoff.h"

namespace yig::win32 {
// elevated=true uses ShellExecuteEx("runas"). false uses the existing desktop
// Explorer's automation object, after checking same user/session and a normal
// token. The launched candidate's actual token and image are verified by IPC.
// UAC interaction itself is user-controlled; handshake waits are bounded.
HandoffResult restart_with_privilege(bool elevated, const RuntimeSnapshot& snapshot,
                                     InstanceLease& lease, const ControlCallbacks& callbacks,
                                     const HandoffTimeouts& timeouts = {});
}
