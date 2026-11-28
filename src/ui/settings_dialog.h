#pragma once
#include "storage/settings_store.h"
#include "platform/win32/process_lifecycle.h"
#include <optional>

namespace yig::ui {
struct SettingsDraft {
    storage::Settings settings;
    bool admin_compatibility{};
};
// Cancel returns nullopt. The administrator checkbox reflects the current
// process state; the caller handles any requested privilege change and save.
// An explicit startup-path repair is applied immediately and updates startup,
// independently of saving/cancelling the other preferences.
std::optional<SettingsDraft> show_settings(HWND owner,
                                          const storage::Settings& current,
                                          bool elevated,
                                          win32::StartupRegistration& startup,
                                          const std::filesystem::path& exclusion_path = {},
                                          const std::filesystem::path& executable_exclusion_path = {});
}
