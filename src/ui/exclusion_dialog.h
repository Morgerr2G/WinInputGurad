#pragma once
#include "storage/exclusion_store.h"
#include <Windows.h>
#include <filesystem>

namespace yig::ui {
// The list is saved independently of the main settings dialog. Returns true
// only when this window saved it. Load errors never turn into an empty list.
bool show_exclusions(HWND owner, const std::filesystem::path& path,
                     storage::ExclusionKind kind = storage::ExclusionKind::process);
}
