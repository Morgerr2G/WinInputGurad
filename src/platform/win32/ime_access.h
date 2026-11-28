#pragma once
#include "core/pinyin_mode.h"
#include <Windows.h>
#include <chrono>
#include <optional>

namespace yig::win32 {
using Deadline = std::chrono::steady_clock::time_point;
enum class Access { ok, timeout, invalid_window, denied, failed };
struct MessageResult {
    Access status{Access::failed};
    DWORD_PTR value{};
    DWORD error{};
};
MessageResult send_bounded(HWND window, UINT message, WPARAM command, LPARAM argument,
                           Deadline deadline);
struct InputContext {
    HWND foreground{}, focus{}, ime{};
    DWORD process{}, thread{};
    HKL layout{};
};
std::optional<InputContext> context_for(HWND window);
std::optional<InputContext> foreground_context();
struct ImmObservation {
    bool context_available{}, conversion_available{}, open{};
    DWORD conversion{}, sentence{}, error{};
    Composition composition{Composition::unknown};
    bool foreign_process{};
    std::optional<LONG> raw_composition_bytes;
};
// Diagnostic only. Foreign HIMC observations must never authorize a write.
// No composition buffer is allocated and no text is read.
ImmObservation inspect_imm(HWND window);
}
