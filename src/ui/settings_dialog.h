#pragma once
#include "storage/settings_store.h"
#include <optional>

namespace yig::ui {
struct SettingsDraft {
    storage::Settings settings;
    bool admin_compatibility{};
};
// Cancel returns nullopt. The administrator checkbox reflects the current
// process state; the caller handles any requested privilege change and save.
std::optional<SettingsDraft> show_settings(HWND owner,
                                          const storage::Settings& current,
                                          bool elevated,
                                          const std::filesystem::path& exclusion_path = {},
                                          const std::filesystem::path& executable_exclusion_path = {});
}
