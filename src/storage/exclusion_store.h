#pragma once
#include "storage/settings_store.h"
#include <optional>
#include <string_view>
#include <vector>

namespace yig::storage {
enum class ExclusionKind { process, executable };
struct ExclusionList {
    std::vector<std::wstring> entries;
    bool operator==(const ExclusionList&) const = default;
};
struct ExclusionLoadResult {
    LoadStatus status{LoadStatus::io_error};
    ExclusionList list;
    std::wstring error;
    // Original bytes, including optional BOM and formatting, for conflict checks.
    std::string bytes;
};

// Trims surrounding Unicode whitespace, preserves display casing, validates a
// Windows .exe filename (not a path/pattern), at most 255 UTF-16 code units.
bool normalize_exclusion_name(std::wstring_view input, std::wstring& normalized,
                              std::wstring& error);
// Canonicalizes a drive-absolute or UNC .exe path lexically without opening the
// executable. Relative paths, patterns and device paths are rejected.
// Environment variables are never expanded; percent characters stay literal.
bool normalize_exclusion_path(std::wstring_view input, std::wstring& normalized,
                              std::wstring& error);
bool normalize_exclusion_entry(std::wstring_view input, std::wstring& normalized,
                               std::wstring& error, ExclusionKind kind = ExclusionKind::process);
// Process lists compare filenames; executable lists compare normalized absolute
// paths only. Comparison is ordinal and case-insensitive; empty lists exclude nothing.
bool is_excluded(const ExclusionList& list, std::wstring_view executable,
                 ExclusionKind kind = ExclusionKind::process);
// Strict UTF-8 JSON (optional UTF-8 BOM), version 1, at most 64 KiB. Invalid data
// never yields a partial list or a successful empty-list result.
ExclusionLoadResult load_exclusions(const std::filesystem::path& absolute_path,
                                    ExclusionKind kind = ExclusionKind::process);
// Atomic replacement via a flushed sibling temporary file; does not create
// parents. expected_bytes checks the original bytes and rejects a missing or
// changed file. Callers should reload after a reported external-edit conflict.
bool save_exclusions(const std::filesystem::path& absolute_path, const ExclusionList& list,
                     std::wstring& error,
                     const std::optional<std::string>& expected_bytes = std::nullopt,
                     ExclusionKind kind = ExclusionKind::process);
// Creates parents and an empty list only if the target does not exist. Existing
// content is left untouched; load_exclusions performs its validation separately.
bool ensure_exclusion_file(const std::filesystem::path& absolute_path, std::wstring& error,
                           ExclusionKind kind = ExclusionKind::process);
// Startup-only initialization. Migrates whitelist.json without rewriting bytes
// or replacing an existing WhiteListProcess.json, then ensures both new files.
bool ensure_exclusion_files(const std::filesystem::path& absolute_data_directory, std::wstring& error);
}
