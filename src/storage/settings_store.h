#pragma once
#include <Windows.h>
#include <filesystem>
#include <string>

namespace yig::storage {
struct Settings {
    UINT modifiers{MOD_CONTROL};
    UINT key{VK_SPACE};
    bool autostart{};
    bool diagnostics{};
    bool operator==(const Settings&) const = default;
};

enum class LoadStatus { loaded, not_found, invalid, io_error };
struct LoadResult {
    LoadStatus status{LoadStatus::io_error};
    Settings settings{};
    std::wstring error;
};

bool is_supported_key(UINT key) noexcept;
bool validate_settings(const Settings& settings, std::wstring& error);
// The caller supplies this application's absolute configuration path.
// An invalid or unreadable file never produces partially loaded settings.
LoadResult load_settings(const std::filesystem::path& path);
// Writes a temporary file beside path, flushes it, then atomically renames it.
// Failure leaves the existing file unchanged and returns a visible error.
bool save_settings(const std::filesystem::path& path, const Settings& settings,
                   std::wstring& error);
}
