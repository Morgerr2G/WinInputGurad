#include "storage/settings_store.h"
#include <fstream>
#include <iostream>
#include <iterator>
#include <string_view>
#include <vector>

namespace {
int failures = 0;
int checks = 0;
void require(bool value, const char* name) {
    ++checks;
    std::cout << (value ? "PASS " : "FAIL ") << name << '\n';
    if (!value) ++failures;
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
constexpr std::string_view valid =
    "version=1\nmodifiers=2\nkey=32\nautostart=0\ndiagnostics=0\n";
}

int wmain(int argc, wchar_t** argv) {
    using namespace yig::storage;
    if (argc != 2 || !std::filesystem::path(argv[1]).is_absolute()) {
        std::cerr << "Usage: settings_tests <absolute task test directory>\n";
        return 2;
    }
    const auto root = std::filesystem::path(argv[1]) /
        (L"settings-" + std::to_wstring(GetCurrentProcessId()) + L"-" +
         std::to_wstring(GetTickCount64()));
    std::error_code ec;
    std::filesystem::create_directories(root, ec);
    if (ec) { std::cerr << "Cannot create test directory\n"; return 2; }
    const auto path = root / L"settings.conf";
    auto loaded = load_settings(path);
    require(loaded.status == LoadStatus::not_found && loaded.settings == Settings{} &&
            loaded.error.empty(), "missing file reports first-run defaults without an error");

    std::wstring error;
    const Settings chosen{MOD_CONTROL | MOD_ALT | MOD_SHIFT, 'J', true, true};
    require(save_settings(path, chosen, error) && error.empty(), "saves a custom setting to a real file");
    loaded = load_settings(path);
    require(loaded.status == LoadStatus::loaded && loaded.settings == chosen && loaded.error.empty(),
            "custom settings survive a real-file roundtrip");
    require(save_settings(path, Settings{}, error), "replaces an existing configuration");
    loaded = load_settings(path);
    require(loaded.status == LoadStatus::loaded && loaded.settings == Settings{},
            "replacement loads all default fields");

    require(write_fixture(path, "diagnostics=1\r\nkey=121\r\nversion=1\r\nautostart=1\r\nmodifiers=9"),
            "writes independent CRLF fixture");
    loaded = load_settings(path);
    require(loaded.status == LoadStatus::loaded &&
            loaded.settings == Settings{MOD_ALT | MOD_WIN, VK_F10, true, true},
            "loads known fields in any order with CRLF or no final newline");

    const std::vector<std::pair<std::string, const char*>> invalid{
        {"", "rejects empty configuration"},
        {"version=2\nmodifiers=2\nkey=32\nautostart=0\ndiagnostics=0\n", "rejects unknown version"},
        {std::string(valid) + "other=1\n", "rejects unknown fields"},
        {std::string(valid) + "key=65\n", "rejects duplicate fields"},
        {"version=1\nmodifiers=2\nkey=32\nautostart=0\n", "rejects missing fields"},
        {"version=1\nmodifiers=0\nkey=32\nautostart=0\ndiagnostics=0\n", "rejects keys without a modifier"},
        {"version=1\nmodifiers=16386\nkey=32\nautostart=0\ndiagnostics=0\n", "rejects persisted MOD_NOREPEAT"},
        {"version=1\nmodifiers=16\nkey=32\nautostart=0\ndiagnostics=0\n", "rejects unknown modifier bits"},
        {"version=1\nmodifiers=2\nkey=13\nautostart=0\ndiagnostics=0\n", "rejects unsupported virtual keys"},
        {"version=1\nmodifiers=2\nkey=123\nautostart=0\ndiagnostics=0\n", "rejects debugger-reserved F12"},
        {"version=1\nmodifiers=2\nkey=4294967296\nautostart=0\ndiagnostics=0\n", "rejects integer overflow"},
        {"version=1\nmodifiers=2\nkey=+32\nautostart=0\ndiagnostics=0\n", "rejects signed integer syntax"},
        {"version=1\nmodifiers=2\nkey=32x\nautostart=0\ndiagnostics=0\n", "rejects integer trailing garbage"},
        {"version=1\nmodifiers=2\nkey=32\nautostart=2\ndiagnostics=0\n", "rejects out-of-range Boolean"},
        {"version=1\nmodifiers=2\nkey=32\nautostart=false\ndiagnostics=0\n", "rejects unsupported Boolean syntax"},
        {" version=1\nmodifiers=2\nkey=32\nautostart=0\ndiagnostics=0\n", "rejects whitespace in field names"},
        {std::string(valid) + "\n", "rejects blank extra lines"},
        {std::string(valid) + std::string(1, '\0'), "rejects embedded NUL bytes"},
        {std::string(valid) + "\xc3\x28", "rejects corrupt UTF-8 bytes"},
        {std::string(5000, 'x'), "rejects oversized files before parsing"},
    };
    for (const auto& [bytes, name] : invalid) {
        if (!write_fixture(path, bytes)) { std::cerr << "Cannot write fixture\n"; return 2; }
        loaded = load_settings(path);
        require(loaded.status == LoadStatus::invalid && !loaded.error.empty() &&
                loaded.settings == Settings{}, name);
    }

    require(write_fixture(path, valid), "restores independent valid baseline");
    Settings bad = chosen;
    bad.key = VK_RETURN;
    require(!save_settings(path, bad, error) && !error.empty() && read_fixture(path) == valid,
            "invalid save leaves prior file byte-for-byte unchanged");
    const DWORD attributes = GetFileAttributesW(path.c_str());
    require(attributes != INVALID_FILE_ATTRIBUTES &&
            SetFileAttributesW(path.c_str(), attributes | FILE_ATTRIBUTE_READONLY),
            "makes destination read-only for failure test");
    require(!save_settings(path, chosen, error) && !error.empty() && read_fixture(path) == valid,
            "read-only save fails visibly without changing prior configuration");
    SetFileAttributesW(path.c_str(), attributes);

    const HANDLE locked = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ,
                                     nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    require(locked != INVALID_HANDLE_VALUE, "holds destination without delete sharing");
    require(!save_settings(path, chosen, error) && !error.empty(),
            "locked replacement returns a visible failure");
    if (locked != INVALID_HANDLE_VALUE) CloseHandle(locked);
    require(read_fixture(path) == valid, "locked replacement preserves original bytes");
    std::size_t file_count = 0;
    for (const auto& entry : std::filesystem::directory_iterator(root)) {
        if (entry.is_regular_file()) ++file_count;
    }
    require(file_count == 1, "failed saves clean up their temporary files");
    require(!save_settings(root / L"missing-parent" / L"settings.conf", chosen, error) && !error.empty(),
            "missing parent reports failure instead of creating unrelated directories");
    require(!save_settings(L"relative.conf", chosen, error) && !error.empty(),
            "relative save paths are rejected");
    loaded = load_settings(root);
    require(loaded.status == LoadStatus::io_error && !loaded.error.empty(),
            "directory read reports an I/O error");
    std::cout << "RESULT " << (checks - failures) << " passed, " << failures << " failed\n";
    return failures == 0 ? 0 : 1;
}
