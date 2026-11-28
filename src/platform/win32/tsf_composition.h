#pragma once
#include <windows.h>
#include <msctf.h>

namespace yig::win32 {
// Returns 1 for a composition, 0 for a confirmed empty context, and -1 when
// the focused context cannot provide reliable composition state.
LONG composition_from_context(ITfContext* context, LONG imm_bytes);
}
