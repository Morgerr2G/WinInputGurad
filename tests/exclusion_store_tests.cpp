#include "storage/exclusion_store.h"
#include <array>
#include <barrier>
#include <fstream>
#include <iostream>
#include <iterator>
#include <thread>
#include <utility>

namespace {
int checks{}, failures{};
void require(bool value, const char* name) {
    ++checks;
    if (!value) ++failures;
    std::cout << (value ? "PASS " : "FAIL ") << name << '\n';
}
bool write_fixture(const std::filesystem::path& path, std::string_view bytes) {
    std::ofstream stream(path, std::ios::binary | std::ios::trunc);
    stream.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    return static_cast<bool>(stream);
}
std::string read_fixture(const std::filesystem::path& path) {
    std::ifstream stream(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>()};
}
constexpr std::string_view empty_json = R"({"version":1,"excluded_processes":[]})";
}

int wmain(int argc, wchar_t** argv) {
    using namespace yig::storage;
    if (argc != 2 || !std::filesystem::path(argv[1]).is_absolute()) {
        std::cerr << "Usage: exclusion_store_tests <absolute task test directory>\n";
        return 2;
    }
    const auto root = std::filesystem::path(argv[1]) /
        (L"exclusions-" + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetTickCount64()));
    std::error_code ec;
    std::filesystem::create_directories(root, ec);
    if (ec) return 2;
    std::wstring normalized, error;
    require(normalize_exclusion_name(L" \tNotepad.EXE\r\n", normalized, error) && normalized == L"Notepad.EXE" && error.empty(),
            "name normalization trims whitespace and preserves display casing");
    require(normalize_exclusion_name(L"\u3000编辑器.exe\u00a0", normalized, error) && normalized == L"编辑器.exe",
            "legal Unicode names and Unicode edge whitespace are supported");
    const std::vector<std::wstring> bad_names{L"", L".exe", L"a.txt", L"C:\\a.exe", L"../a.exe", L"*.exe",
        L"a?.exe", L"a|b.exe", L"a:b.exe", L"a\"b.exe", L"a\nb.exe", L"CON.exe", L"COM1.exe",
        std::wstring(252, L'x') + L".exe", std::wstring(1, static_cast<wchar_t>(0xd800)) + L".exe"};
    bool all_rejected = true;
    for (const auto& name : bad_names) {
        normalized = L"stale";
        if (normalize_exclusion_name(name, normalized, error) || error.empty() || !normalized.empty()) all_rejected = false;
    }
    require(all_rejected, "invalid path pattern reserved control overlong and unpaired-surrogate names are rejected");
    normalized = std::wstring(251, L'x') + L".exe";
    require(normalize_exclusion_name(normalized, normalized, error) && normalized.size() == 255,
            "maximum legal filename length and in-place normalization are supported");
    const ExclusionList selected{{L"Notepad.exe", L"编辑器.exe", L"Äpp.exe"}};
    require(is_excluded(selected, L"C:\\Tools\\NOTEPAD.EXE") && is_excluded(selected, L"编辑器.EXE") &&
            is_excluded(selected, L"äpp.EXE") && !is_excluded(selected, L"WordPad.exe") && !is_excluded({}, L"notepad.exe"),
            "exclusion uses case-insensitive filename matching and unlisted apps stay enabled");

    const auto path = root / L"data" / L"whitelist.json";
    auto loaded = load_exclusions(path);
    require(loaded.status == LoadStatus::not_found && loaded.list.entries.empty() && loaded.error.empty(),
            "missing exclusion file is distinguishable from a loaded empty list");
    require(ensure_exclusion_file(path, error), "first run creates data directory and a default file");
    loaded = load_exclusions(path);
    require(loaded.status == LoadStatus::loaded && loaded.list.entries.empty() && !loaded.bytes.empty(),
            "first-run default parses as an empty exclusion list");
    if (!std::filesystem::exists(path)) {
        std::filesystem::create_directories(path.parent_path(), ec);
        write_fixture(path, empty_json);
    }
    require(save_exclusions(path, selected, error), "saves real Unicode exclusion data atomically");
    loaded = load_exclusions(path);
    require(loaded.status == LoadStatus::loaded && loaded.list == selected && loaded.bytes == read_fixture(path),
            "Unicode exclusions roundtrip and original bytes are available for reload conflict detection");
    const std::string escaped = "\xef\xbb\xbf" R"( {"excluded_processes":["Notepad.EXE","notepad.exe","\u7f16\u8f91\u5668.exe","\uD83D\uDE00.exe"],"version":1} )";
    write_fixture(path, escaped);
    loaded = load_exclusions(path);
    const ExclusionList decoded{{L"Notepad.EXE", L"编辑器.exe", L"\U0001f600.exe"}};
    require(loaded.status == LoadStatus::loaded && loaded.list == decoded && loaded.bytes == escaped,
            "BOM field order Unicode escapes and surrogate pairs load while duplicate filenames collapse");
    require(ensure_exclusion_file(path, error) && read_fixture(path) == escaped,
            "ensuring an existing manually edited file never rewrites its contents");
    write_fixture(path, std::string(empty_json) + std::string(65536 - empty_json.size(), ' '));
    require(load_exclusions(path).status == LoadStatus::loaded, "a valid file exactly at the size boundary is accepted");

    const std::vector<std::pair<std::string, const char*>> bad_json{
        {"", "empty JSON is invalid"},
        {R"({"version":2,"excluded_processes":[]})", "unknown version is invalid"},
        {R"({"version":1.0,"excluded_processes":[]})", "version must use supported integer syntax"},
        {R"({"version":01,"excluded_processes":[]})", "leading-zero JSON numbers are invalid"},
        {R"({"version":1,"excluded_processes":[],"extra":0})", "unknown fields are invalid"},
        {R"({"version":1,"version":1,"excluded_processes":[]})", "duplicate version fields are invalid"},
        {R"({"version":1,"vers\u0069on":1,"excluded_processes":[]})", "Unicode-escaped duplicate field names are still duplicates"},
        {R"({"version":1,"excluded_processes":[],"excluded_processes":[]})", "duplicate list fields are invalid"},
        {R"({"version":1})", "missing required list is invalid"},
        {R"({"version":"1","excluded_processes":[]})", "version strings are invalid"},
        {R"({"version":true,"excluded_processes":[]})", "version booleans are invalid"},
        {R"({"version":1,"excluded_processes":null})", "null list is invalid"},
        {R"({"version":1,"excluded_processes":[1]})", "non-string array entries are invalid"},
        {R"({"version":1,"excluded_processes":["good.exe","../bad.exe"]})", "bad names reject the entire list without partial success"},
        {R"({"version":1,"excluded_processes":["a.exe",]})", "array trailing commas are invalid"},
        {R"({"version":1,"excluded_processes":[],})", "object trailing commas are invalid"},
        {R"({"version":1,"excluded_processes":[]} null)", "trailing JSON data is invalid"},
        {R"({"version":1,/*comment*/"excluded_processes":[]})", "JSON comments are invalid"},
        {R"({"version":1,"excluded_processes":["\uD800.exe"]})", "unpaired escaped high surrogate is invalid"},
        {R"({"version":1,"excluded_processes":["\uDC00.exe"]})", "unpaired escaped low surrogate is invalid"},
        {R"({"version":1,"excluded_processes":["\u0000.exe"]})", "escaped NUL filename is invalid"},
        {R"({"version":1,"excluded_processes":["\x41.exe"]})", "unknown JSON string escapes are invalid"},
        {"{\"version\":1,\"excluded_processes\":[\"bad\nname.exe\"]}", "unescaped control bytes inside JSON strings are invalid"},
        {std::string(R"({"version":1,"excluded_processes":["bad)") + "\xc0\xaf" + R"(.exe"]})", "invalid UTF-8 inside an otherwise valid filename is not replaced silently"},
        {std::string(R"({"version":1,"excluded_processes":["bad)") + "\xf0\x9f\x98" + R"(.exe"]})", "truncated UTF-8 scalar inside a filename is rejected"},
        {std::string(R"({"version":1,"excluded_processes":["bad)") + "\xed\xa0\x80" + R"(.exe"]})", "UTF-8 surrogate inside a filename is rejected"},
        {std::string(empty_json) + std::string(1, '\0'), "raw NUL bytes are invalid"},
        {std::string("\xc0\xaf") + std::string(empty_json), "overlong UTF-8 is invalid"},
        {std::string("\xed\xa0\x80") + std::string(empty_json), "UTF-8 encoding of a surrogate is invalid"},
        {std::string(65537, ' '), "oversized files are rejected before allocation or parsing"},
    };
    for (const auto& [bytes, name] : bad_json) {
        if (!write_fixture(path, bytes)) return 2;
        loaded = load_exclusions(path);
        require(loaded.status == LoadStatus::invalid && loaded.list.entries.empty() && !loaded.error.empty(), name);
    }
    write_fixture(path, empty_json);
    const auto original = read_fixture(path);
    require(save_exclusions(path, selected, error, original), "matching original bytes permit an edited save");
    const auto replaced = read_fixture(path);
    require(!save_exclusions(path, {}, error, original) && !error.empty() && read_fixture(path) == replaced,
            "external byte changes cause a conflict instead of being overwritten");
    const auto missing = root / L"missing.json";
    require(!save_exclusions(missing, {}, error, std::string(empty_json)) && !std::filesystem::exists(missing),
            "an expected existing file cannot silently become a new file");
    require(!save_exclusions(path, ExclusionList{{L"../unsafe.exe"}}, error) && read_fixture(path) == replaced,
            "invalid save input preserves existing bytes");
    const DWORD attributes = GetFileAttributesW(path.c_str());
    require(SetFileAttributesW(path.c_str(), attributes | FILE_ATTRIBUTE_READONLY), "creates a read-only save failure fixture");
    require(!save_exclusions(path, {}, error) && !error.empty() && read_fixture(path) == replaced,
            "read-only destination reports failure and preserves prior bytes");
    SetFileAttributesW(path.c_str(), attributes);
    const HANDLE locked = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    require(locked != INVALID_HANDLE_VALUE, "creates a destination without delete sharing");
    require(!save_exclusions(path, {}, error) && read_fixture(path) == replaced,
            "locked atomic replacement preserves prior file");
    if (locked != INVALID_HANDLE_VALUE) CloseHandle(locked);
    std::size_t sibling_files{};
    for (const auto& entry : std::filesystem::directory_iterator(path.parent_path())) if (entry.is_regular_file()) ++sibling_files;
    require(sibling_files == 1, "failed saves remove their temporary files");
    require(save_exclusions(path, ExclusionList{{L" App.EXE ", L"app.exe"}}, error) &&
            load_exclusions(path).list == ExclusionList{{L"App.EXE"}},
            "saving trims names and removes case-insensitive duplicates without changing first-entry display casing");
    write_fixture(path, "invalid manual edit");
    require(ensure_exclusion_file(path, error) && read_fixture(path) == "invalid manual edit",
            "first-run ensuring never repairs or overwrites an existing malformed manual file");
    require(!save_exclusions(root / L"absent" / L"list.json", {}, error), "ordinary save does not create missing parent directories");
    const auto blocked_parent = root / L"parent-is-a-file";
    write_fixture(blocked_parent, "preserve parent bytes");
    require(!ensure_exclusion_file(blocked_parent / L"whitelist.json", error) && !error.empty() &&
            read_fixture(blocked_parent) == "preserve parent bytes", "first-run parent creation reports a file obstruction without replacing it");
    require(!ensure_exclusion_file(root, error) && !error.empty(), "first-run ensuring refuses a directory destination");
    const auto raced_path = root / L"concurrent" / L"data" / L"whitelist.json";
    std::array<bool, 8> ensured{};
    std::barrier gate(9);
    std::vector<std::jthread> creators;
    for (std::size_t i = 0; i < ensured.size(); ++i) {
        creators.emplace_back([&, i] {
            std::wstring thread_error;
            gate.arrive_and_wait();
            ensured[i] = ensure_exclusion_file(raced_path, thread_error);
        });
    }
    gate.arrive_and_wait();
    creators.clear();
    bool all_ensured = true;
    for (const bool value : ensured) if (!value) all_ensured = false;
    require(all_ensured && load_exclusions(raced_path).status == LoadStatus::loaded &&
            load_exclusions(raced_path).list.entries.empty(), "concurrent first-run creators produce one complete valid file without overwrite failures");
    std::size_t race_files{};
    for (const auto& entry : std::filesystem::directory_iterator(raced_path.parent_path())) if (entry.is_regular_file()) ++race_files;
    require(race_files == 1, "concurrent create losers clean up their private temporary files");
    require(!ensure_exclusion_file(L"relative.json", error) && !save_exclusions(L"relative.json", {}, error) &&
            load_exclusions(L"relative.json").status == LoadStatus::io_error, "all file operations reject relative paths");
    require(load_exclusions(root).status == LoadStatus::io_error, "reading a directory is an I/O error");

    const auto executable_kind = ExclusionKind::executable;
    require(normalize_exclusion_path(L" C:/Apps/./Editor/../app.exe ", normalized, error) &&
            normalized == L"C:\\Apps\\app.exe" && error.empty(),
            "absolute executable paths normalize separators dot segments and surrounding whitespace");
    require(normalize_exclusion_path(L"\\\\Server\\Share\\tools\\..\\编辑器.exe", normalized, error) &&
            normalized == L"\\\\Server\\Share\\编辑器.exe",
            "UNC executable paths preserve their server and share root");
    require(normalize_exclusion_path(L"\\\\?\\C:\\Apps\\Editor.exe", normalized, error) &&
            normalized == L"C:\\Apps\\Editor.exe" &&
            normalize_exclusion_path(L"\\\\?\\UNC\\Server\\Share\\Editor.exe", normalized, error) &&
            normalized == L"\\\\Server\\Share\\Editor.exe",
            "ordinary extended drive and UNC paths normalize to the same matching representation");
    require(normalize_exclusion_path(L"C:\\Discount 100%\\Editor.exe", normalized, error) &&
            normalized == L"C:\\Discount 100%\\Editor.exe",
            "a literal percent in an absolute path is not mistaken for an environment variable");
    require(normalize_exclusion_path(L"C:\\Literal\\%NAME%\\Editor.exe", normalized, error) &&
            normalized == L"C:\\Literal\\%NAME%\\Editor.exe" &&
            is_excluded(ExclusionList{{L"C:\\Literal\\%NAME%\\Editor.exe"}}, L"c:\\literal\\%name%\\EDITOR.EXE", executable_kind),
            "paired percent characters in absolute paths stay literal and are never expanded");
    require(normalize_exclusion_path(L"C:\\..\\Apps\\\\Editor.exe", normalized, error) && normalized == L"C:\\Apps\\Editor.exe" &&
            normalize_exclusion_path(L"\\\\Server\\Share\\..\\Apps\\Editor.exe", normalized, error) &&
            normalized == L"\\\\Server\\Share\\Apps\\Editor.exe",
            "parent segments cannot escape a drive or UNC share root and repeated separators normalize");
    std::wstring longest_path = L"C:\\";
    while (longest_path.size() + 260 < 32767) longest_path += std::wstring(254, L'x') + L'\\';
    longest_path += std::wstring(32767 - longest_path.size() - 4, L'y') + L".exe";
    require(longest_path.size() == 32767 && normalize_exclusion_path(longest_path, normalized, error) && normalized == longest_path,
            "maximum supported complete path length is accepted without touching the filesystem");
    require(!normalize_exclusion_path(longest_path + L"x", normalized, error) && normalized.empty() && !error.empty(),
            "paths longer than the supported UTF-16 bound are rejected");
    const std::vector<std::wstring> bad_paths{
        L"editor.exe", L"..\\editor.exe", L"C:editor.exe", L"\\Apps\\editor.exe", L"/Apps/editor.exe",
        L"%ProgramFiles%\\Apps\\editor.exe", L"C:\\Apps\\*.exe", L"C:\\Apps\\?.exe",
        L"\\\\.\\C:\\Apps\\editor.exe", L"\\\\?\\GLOBALROOT\\Device\\HarddiskVolume1\\editor.exe",
        L"\\Device\\HarddiskVolume1\\editor.exe", L"\\\\Server\\editor.exe", L"C:\\Apps\\editor.txt",
        L"C:\\Apps\\bad:editor.exe", L"C:\\CON\\editor.exe", L"C:\\Apps.\\editor.exe", L"C:\\Apps \\editor.exe",
        L"C:\\Apps\\editor.exe\\", L"C:\\Apps\\editor.exe\\..", std::wstring(L"C:\\Apps\\") + wchar_t(0xd800) + L".exe"
    };
    bool all_paths_rejected = true;
    for (const auto& value : bad_paths) {
        normalized = L"stale";
        if (normalize_exclusion_path(value, normalized, error) || !normalized.empty() || error.empty()) all_paths_rejected = false;
    }
    require(all_paths_rejected, "relative variable wildcard device ambiguous and malformed executable paths are rejected");
    normalized = L"C:\\Apps\\.\\editor.exe";
    require(normalize_exclusion_entry(normalized, normalized, error, executable_kind) && normalized == L"C:\\Apps\\editor.exe" &&
            normalize_exclusion_entry(L" Editor.EXE ", normalized, error) && normalized == L"Editor.EXE",
            "entry normalization dispatches by list kind and supports input output aliasing");
    const ExclusionList executables{{L"C:\\Apps\\Editor.exe", L"\\\\Server\\Share\\编辑器.exe"}};
    require(is_excluded(executables, L"c:/apps/./EDITOR.EXE", executable_kind) &&
            is_excluded(executables, L"\\\\?\\UNC\\server\\share\\编辑器.EXE", executable_kind),
            "path exclusion compares normalized full absolute paths using ordinal case-insensitive matching");
    require(!is_excluded(executables, L"D:\\Apps\\Editor.exe", executable_kind) &&
            !is_excluded(executables, L"C:\\Other\\Editor.exe", executable_kind) &&
            !is_excluded(executables, L"Editor.exe", executable_kind) && !is_excluded({}, L"C:\\Apps\\Editor.exe", executable_kind),
            "path exclusion never falls back to basename matching or excludes an empty list");
    const auto executable_file = root / L"data" / L"WhiteListExecute.json";
    require(ensure_exclusion_file(executable_file, error, executable_kind) &&
            load_exclusions(executable_file, executable_kind).status == LoadStatus::loaded &&
            load_exclusions(executable_file, executable_kind).list.entries.empty() &&
            read_fixture(executable_file).find("\"excluded_executables\"") != std::string::npos,
            "first-run executable file has the independent executable schema");
    require(save_exclusions(executable_file, executables, error, std::nullopt, executable_kind),
            "saves paths without opening or requiring the target executable");
    auto executable_loaded = load_exclusions(executable_file, executable_kind);
    require(executable_loaded.status == LoadStatus::loaded && executable_loaded.list == executables &&
            executable_loaded.bytes.find(R"(C:\\Apps\\Editor.exe)") != std::string::npos &&
            executable_loaded.bytes.find(R"(\\\\Server\\Share\\)") != std::string::npos,
            "path JSON strictly escapes drive and UNC backslashes while roundtripping UTF-8");
    const std::string escaped_paths = "\xef\xbb\xbf" R"({"version":1,"excluded_executables":["C:\\Apps\\Editor.exe","c:/apps/./editor.EXE","\\\\Server\\Share\\\u7f16\u8f91\u5668.exe"]})";
    write_fixture(executable_file, escaped_paths);
    executable_loaded = load_exclusions(executable_file, executable_kind);
    require(executable_loaded.status == LoadStatus::loaded && executable_loaded.list == executables &&
            executable_loaded.bytes == escaped_paths,
            "executable JSON supports BOM Unicode escapes and normalized case-insensitive deduplication");
    require(load_exclusions(executable_file).status == LoadStatus::invalid,
            "process loader rejects executable list schema instead of mixing the lists");
    write_fixture(executable_file, empty_json);
    require(load_exclusions(executable_file, executable_kind).status == LoadStatus::invalid,
            "executable loader rejects process list schema");
    const std::vector<std::pair<std::string, const char*>> bad_path_json{
        {R"({"version":1,"excluded_executables":["C:\\Apps\\ok.exe","editor.exe"]})", "relative path rejects the complete executable JSON list"},
        {R"({"version":1,"excluded_executables":["C:\Apps\editor.exe"]})", "literal unescaped path backslashes are invalid JSON"},
        {R"({"version":1,"excluded_executables":["C:\\Apps\\\uD800.exe"]})", "executable JSON rejects unpaired Unicode surrogate"},
        {R"({"version":1,"excluded_executables":[],"excluded_executables":[]})", "duplicate executable list fields are invalid"},
        {std::string(R"({"version":1,"excluded_executables":["C:\\Apps\\bad)") + "\xc0\xaf" + R"(.exe"]})", "executable JSON rejects invalid UTF-8"}
    };
    for (const auto& [bytes, name] : bad_path_json) {
        write_fixture(executable_file, bytes);
        const auto invalid = load_exclusions(executable_file, executable_kind);
        require(invalid.status == LoadStatus::invalid && invalid.list.entries.empty() && !invalid.error.empty(), name);
    }
    write_fixture(executable_file, escaped_paths);
    require(save_exclusions(executable_file, executables, error, escaped_paths, executable_kind),
            "path save accepts unchanged original bytes");
    const auto path_saved = read_fixture(executable_file);
    require(!save_exclusions(executable_file, {}, error, escaped_paths, executable_kind) &&
            !error.empty() && read_fixture(executable_file) == path_saved,
            "path save detects external byte conflicts without replacing content");
    const DWORD path_attributes = GetFileAttributesW(executable_file.c_str());
    SetFileAttributesW(executable_file.c_str(), path_attributes | FILE_ATTRIBUTE_READONLY);
    require(!save_exclusions(executable_file, {}, error, std::nullopt, executable_kind) &&
            !error.empty() && read_fixture(executable_file) == path_saved,
            "read-only path configuration preserves original data and reports save failure");
    SetFileAttributesW(executable_file.c_str(), path_attributes);

    const auto new_data = root / L"new-install" / L"data";
    require(ensure_exclusion_files(new_data, error) &&
            load_exclusions(new_data / L"WhiteListProcess.json").status == LoadStatus::loaded &&
            load_exclusions(new_data / L"WhiteListExecute.json", executable_kind).status == LoadStatus::loaded &&
            !std::filesystem::exists(new_data / L"whitelist.json"),
            "fresh startup creates both new exclusion files and no legacy file");
    const auto migration_data = root / L"upgrade" / L"data";
    std::filesystem::create_directories(migration_data, ec);
    const auto legacy_file = migration_data / L"whitelist.json";
    const auto process_file = migration_data / L"WhiteListProcess.json";
    write_fixture(legacy_file, escaped);
    require(ensure_exclusion_files(migration_data, error) && !std::filesystem::exists(legacy_file) &&
            read_fixture(process_file) == escaped && load_exclusions(process_file).list == decoded &&
            load_exclusions(migration_data / L"WhiteListExecute.json", executable_kind).status == LoadStatus::loaded,
            "upgrade atomically renames legacy process file preserving exact BOM formatting and content");
    write_fixture(legacy_file, empty_json);
    require(!ensure_exclusion_files(migration_data, error) && !error.empty() &&
            read_fixture(legacy_file) == empty_json && read_fixture(process_file) == escaped,
            "legacy and new process file conflict preserves both files and fails visibly");
    const auto locked_data = root / L"locked-upgrade";
    std::filesystem::create_directories(locked_data, ec);
    const auto locked_legacy = locked_data / L"whitelist.json";
    write_fixture(locked_legacy, escaped);
    const HANDLE legacy_lock = CreateFileW(locked_legacy.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    require(legacy_lock != INVALID_HANDLE_VALUE && !ensure_exclusion_files(locked_data, error) && !error.empty() &&
            read_fixture(locked_legacy) == escaped && !std::filesystem::exists(locked_data / L"WhiteListProcess.json") &&
            !std::filesystem::exists(locked_data / L"WhiteListExecute.json"),
            "migration rename failure preserves legacy data and cannot create empty replacement lists");
    if (legacy_lock != INVALID_HANDLE_VALUE) CloseHandle(legacy_lock);
    const auto invalid_data = root / L"invalid-upgrade";
    std::filesystem::create_directories(invalid_data, ec);
    write_fixture(invalid_data / L"whitelist.json", "malformed legacy contents");
    require(ensure_exclusion_files(invalid_data, error) &&
            read_fixture(invalid_data / L"WhiteListProcess.json") == "malformed legacy contents" &&
            load_exclusions(invalid_data / L"WhiteListProcess.json").status == LoadStatus::invalid,
            "migration keeps invalid legacy bytes for visible validation instead of silently repairing them");
    require(!ensure_exclusion_files(L"relative-data", error) && !error.empty(),
            "startup migration rejects a relative data directory");
    const auto concurrent_data = root / L"concurrent-upgrade";
    std::filesystem::create_directories(concurrent_data, ec);
    write_fixture(concurrent_data / L"whitelist.json", escaped);
    std::array<bool, 8> migrated{};
    std::barrier migration_gate(9);
    std::vector<std::jthread> migrators;
    for (std::size_t i = 0; i < migrated.size(); ++i) {
        migrators.emplace_back([&, i] {
            std::wstring thread_error;
            migration_gate.arrive_and_wait();
            migrated[i] = ensure_exclusion_files(concurrent_data, thread_error);
        });
    }
    migration_gate.arrive_and_wait();
    migrators.clear();
    bool all_migrated = true;
    for (const bool value : migrated) if (!value) all_migrated = false;
    require(all_migrated && !std::filesystem::exists(concurrent_data / L"whitelist.json") &&
            read_fixture(concurrent_data / L"WhiteListProcess.json") == escaped &&
            load_exclusions(concurrent_data / L"WhiteListExecute.json", executable_kind).status == LoadStatus::loaded,
            "concurrent startup migrations preserve one exact process file and initialize the executable file");
    std::size_t migrated_files{};
    for (const auto& entry : std::filesystem::directory_iterator(concurrent_data)) if (entry.is_regular_file()) ++migrated_files;
    require(migrated_files == 2, "concurrent startup migration leaves only the two complete configuration files");
    std::cout << "RESULT " << (checks - failures) << " passed, " << failures << " failed\n";
    return failures == 0 ? 0 : 1;
}
