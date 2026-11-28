#include "storage/settings_store.h"
#include <array>
#include <atomic>
#include <charconv>
#include <string_view>

namespace yig::storage {
namespace {
constexpr UINT allowed_modifiers = MOD_CONTROL | MOD_ALT | MOD_SHIFT | MOD_WIN;
constexpr std::size_t maximum_file_bytes = 4096;

std::wstring system_error(std::wstring_view action, DWORD code) {
    wchar_t detail[512]{};
    FormatMessageW(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
                   nullptr, code, 0, detail, static_cast<DWORD>(std::size(detail)), nullptr);
    std::wstring message(action);
    message += L"（错误 " + std::to_wstring(code) + L"）";
    if (*detail) {
        message += L"：";
        message += detail;
        while (!message.empty() && (message.back() == L'\r' || message.back() == L'\n'))
            message.pop_back();
    }
    return message;
}

bool valid_path(const std::filesystem::path& path, std::wstring& error) {
    if (!path.is_absolute() || path.filename().empty() ||
        path.native().find(L'\0') != std::wstring::npos) {
        error = L"配置路径必须是本应用配置文件的完整绝对路径。";
        return false;
    }
    return true;
}

struct File {
    HANDLE handle{INVALID_HANDLE_VALUE};
    ~File() { close(); }
    void close() noexcept {
        if (handle != INVALID_HANDLE_VALUE) {
            CloseHandle(handle);
            handle = INVALID_HANDLE_VALUE;
        }
    }
};

struct TemporaryFile {
    std::filesystem::path path;
    File file;
    bool committed{};
    ~TemporaryFile() {
        file.close();
        if (!committed && !path.empty()) DeleteFileW(path.c_str());
    }
};

LoadResult invalid(std::wstring error) {
    return {LoadStatus::invalid, {}, std::move(error)};
}

LoadResult parse(std::string_view bytes) {
    constexpr std::array names{"version", "modifiers", "key", "autostart", "diagnostics"};
    std::array<UINT, names.size()> values{};
    std::array<bool, names.size()> seen{};
    for (const unsigned char byte : bytes) {
        if ((byte < 32 && byte != '\n' && byte != '\r') || byte > 126)
            return invalid(L"配置文件含有非法字符或损坏的编码。请使用本应用重新保存设置。");
    }
    std::size_t offset = 0;
    while (offset < bytes.size()) {
        const auto newline = bytes.find('\n', offset);
        const auto end = newline == std::string_view::npos ? bytes.size() : newline;
        auto line = bytes.substr(offset, end - offset);
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        const auto separator = line.find('=');
        if (separator == std::string_view::npos || separator == 0)
            return invalid(L"配置文件格式损坏：每行必须是一个字段和值。");
        const auto name = line.substr(0, separator);
        const auto value = line.substr(separator + 1);
        std::size_t index = 0;
        while (index < names.size() && name != names[index]) ++index;
        if (index == names.size()) return invalid(L"配置文件含有未知字段。");
        if (seen[index]) return invalid(L"配置文件含有重复字段。");
        UINT number{};
        const auto converted = std::from_chars(value.data(), value.data() + value.size(), number);
        if (value.empty() || converted.ec != std::errc{} ||
            converted.ptr != value.data() + value.size())
            return invalid(L"配置文件中的值必须是有效的非负十进制整数。");
        seen[index] = true;
        values[index] = number;
        offset = newline == std::string_view::npos ? bytes.size() : newline + 1;
    }
    for (const bool present : seen)
        if (!present) return invalid(L"配置文件缺少必需字段。");
    if (values[0] != 1) return invalid(L"不支持此配置文件版本。当前仅支持 version=1。");
    if (values[3] > 1 || values[4] > 1) return invalid(L"配置文件中的开关值只能是 0 或 1。");
    const Settings settings{values[1], values[2], values[3] != 0, values[4] != 0};
    std::wstring error;
    if (!validate_settings(settings, error)) return invalid(std::move(error));
    return {LoadStatus::loaded, settings, {}};
}
}

bool is_supported_key(UINT key) noexcept {
    return key == VK_SPACE || (key >= 'A' && key <= 'Z') ||
           (key >= '0' && key <= '9') || (key >= VK_F1 && key <= VK_F11);
}

bool validate_settings(const Settings& settings, std::wstring& error) {
    error.clear();
    if (settings.modifiers == 0 || (settings.modifiers & ~allowed_modifiers) != 0) {
        error = L"快捷键至少需要一个 Ctrl、Alt、Shift 或 Win 修饰键。";
        return false;
    }
    if (!is_supported_key(settings.key)) {
        error = settings.key == VK_F12 ? L"F12 是系统调试器保留键，请选择其他快捷键。" :
            L"快捷键主键只能是空格、A–Z、0–9 或 F1–F11。";
        return false;
    }
    return true;
}

LoadResult load_settings(const std::filesystem::path& path) {
    std::wstring error;
    if (!valid_path(path, error)) return {LoadStatus::io_error, {}, std::move(error)};
    File file{CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE,
                          nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr)};
    if (file.handle == INVALID_HANDLE_VALUE) {
        const DWORD code = GetLastError();
        if (code == ERROR_FILE_NOT_FOUND || code == ERROR_PATH_NOT_FOUND)
            return {LoadStatus::not_found, {}, {}};
        return {LoadStatus::io_error, {}, system_error(L"无法读取设置文件", code)};
    }
    LARGE_INTEGER length{};
    if (!GetFileSizeEx(file.handle, &length))
        return {LoadStatus::io_error, {}, system_error(L"无法读取设置文件大小", GetLastError())};
    if (length.QuadPart <= 0 || length.QuadPart > static_cast<LONGLONG>(maximum_file_bytes))
        return invalid(L"设置文件为空或大小异常。");
    std::array<char, maximum_file_bytes> bytes{};
    DWORD read{};
    const auto expected = static_cast<DWORD>(length.QuadPart);
    if (!ReadFile(file.handle, bytes.data(), expected, &read, nullptr))
        return {LoadStatus::io_error, {}, system_error(L"读取设置文件失败", GetLastError())};
    if (read != expected)
        return {LoadStatus::io_error, {}, L"设置文件未能完整读取。"};
    return parse(std::string_view(bytes.data(), read));
}

bool save_settings(const std::filesystem::path& path, const Settings& settings, std::wstring& error) {
    error.clear();
    if (!valid_path(path, error) || !validate_settings(settings, error)) return false;
    const std::string bytes = "version=1\nmodifiers=" + std::to_string(settings.modifiers) +
        "\nkey=" + std::to_string(settings.key) + "\nautostart=" + (settings.autostart ? "1" : "0") +
        "\ndiagnostics=" + (settings.diagnostics ? "1" : "0") + "\n";
    static std::atomic<unsigned long long> sequence{};
    TemporaryFile temporary;
    for (unsigned attempt = 0; attempt < 32; ++attempt) {
        const auto candidate = path.parent_path() /
            (path.filename().native() + L".tmp." + std::to_wstring(GetCurrentProcessId()) +
             L"." + std::to_wstring(sequence.fetch_add(1, std::memory_order_relaxed)));
        temporary.file.handle = CreateFileW(candidate.c_str(), GENERIC_WRITE, 0, nullptr,
                                             CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (temporary.file.handle != INVALID_HANDLE_VALUE) {
            temporary.path = candidate;
            break;
        }
        const DWORD code = GetLastError();
        if (code != ERROR_FILE_EXISTS && code != ERROR_ALREADY_EXISTS) {
            error = system_error(L"无法在配置目录创建临时文件", code);
            return false;
        }
    }
    if (temporary.file.handle == INVALID_HANDLE_VALUE) {
        error = L"无法创建唯一的配置临时文件，请稍后重试。";
        return false;
    }
    DWORD written{};
    if (!WriteFile(temporary.file.handle, bytes.data(), static_cast<DWORD>(bytes.size()), &written, nullptr)) {
        error = system_error(L"写入设置临时文件失败", GetLastError());
        return false;
    }
    if (written != bytes.size()) {
        error = L"设置文件未能完整写入，原设置已保留。";
        return false;
    }
    if (!FlushFileBuffers(temporary.file.handle)) {
        error = system_error(L"刷新设置临时文件失败", GetLastError());
        return false;
    }
    temporary.file.close();
    if (!MoveFileExW(temporary.path.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        error = system_error(L"替换设置文件失败，原设置已保留", GetLastError());
        return false;
    }
    temporary.committed = true;
    return true;
}
}
