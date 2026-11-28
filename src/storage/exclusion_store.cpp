#include "storage/exclusion_store.h"
#include <algorithm>
#include <atomic>
#include <set>

namespace yig::storage {
namespace {
constexpr std::size_t maximum_file_bytes = 65536;
constexpr std::size_t maximum_name_units = 255;
constexpr std::size_t maximum_path_units = 32767;
constexpr std::string_view list_field(ExclusionKind kind) {
    return kind == ExclusionKind::process ? "excluded_processes" : "excluded_executables";
}
constexpr std::wstring_view wide_list_field(ExclusionKind kind) {
    return kind == ExclusionKind::process ? L"excluded_processes" : L"excluded_executables";
}

std::wstring system_error(std::wstring_view action, DWORD code) {
    wchar_t detail[512]{};
    FormatMessageW(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr, code, 0,
                   detail, static_cast<DWORD>(std::size(detail)), nullptr);
    std::wstring error(action);
    error += L"（错误 " + std::to_wstring(code) + L"）";
    if (*detail) { error += L"："; error += detail; }
    while (!error.empty() && (error.back() == L'\r' || error.back() == L'\n')) error.pop_back();
    return error;
}
bool valid_path(const std::filesystem::path& path, std::wstring& error) {
    if (!path.is_absolute() || path.filename().empty() || path.filename() == L"." || path.filename() == L".." ||
        path.native().find(L'\0') != std::wstring::npos) {
        error = L"排除名单必须使用完整的绝对文件路径。";
        return false;
    }
    return true;
}
bool whitespace(wchar_t c) {
    return (c >= L'\t' && c <= L'\r') || c == L' ' || c == 0x85 || c == 0xa0 || c == 0x1680 ||
        (c >= 0x2000 && c <= 0x200a) || c == 0x2028 || c == 0x2029 || c == 0x202f || c == 0x205f || c == 0x3000;
}
bool high_surrogate(wchar_t c) { return c >= 0xd800 && c <= 0xdbff; }
bool low_surrogate(wchar_t c) { return c >= 0xdc00 && c <= 0xdfff; }
int ordinal_compare(std::wstring_view a, std::wstring_view b) {
    return CompareStringOrdinal(a.data(), static_cast<int>(a.size()), b.data(), static_cast<int>(b.size()), TRUE);
}
struct NameLess {
    bool operator()(const std::wstring& a, const std::wstring& b) const { return ordinal_compare(a, b) == CSTR_LESS_THAN; }
};
bool reserved_name(std::wstring_view name) {
    auto stem = name.substr(0, name.find(L'.'));
    while (!stem.empty() && stem.back() == L' ') stem.remove_suffix(1);
    if (stem.empty()) return false;
    for (const auto reserved : {L"CON", L"PRN", L"AUX", L"NUL", L"CLOCK$", L"CONIN$", L"CONOUT$"})
        if (ordinal_compare(stem, reserved) == CSTR_EQUAL) return true;
    if (stem.size() != 4 || (ordinal_compare(stem.substr(0, 3), L"COM") != CSTR_EQUAL &&
                            ordinal_compare(stem.substr(0, 3), L"LPT") != CSTR_EQUAL)) return false;
    return (stem[3] >= L'1' && stem[3] <= L'9') || stem[3] == 0xb9 || stem[3] == 0xb2 || stem[3] == 0xb3;
}
bool decode_utf8(std::string_view bytes, std::wstring& text, std::wstring& error) {
    if (bytes.starts_with("\xef\xbb\xbf")) bytes.remove_prefix(3);
    if (bytes.empty()) { error = L"排除名单 JSON 为空。"; return false; }
    const int length = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, bytes.data(), static_cast<int>(bytes.size()), nullptr, 0);
    if (!length) { error = L"排除名单不是有效的 UTF-8 编码。"; return false; }
    text.resize(static_cast<std::size_t>(length));
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, bytes.data(), static_cast<int>(bytes.size()), text.data(), length) != length) {
        error = L"无法解码排除名单的 UTF-8 内容。"; return false;
    }
    return true;
}
bool encode_utf8(std::wstring_view text, std::string& bytes, std::wstring& error) {
    const int length = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, text.data(), static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr);
    if (!length) { error = L"排除名单包含无法编码的 Unicode 名称。"; return false; }
    bytes.resize(static_cast<std::size_t>(length));
    if (WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, text.data(), static_cast<int>(text.size()), bytes.data(), length, nullptr, nullptr) != length) {
        error = L"无法编码排除名单。"; return false;
    }
    return true;
}

// Deliberately bounded schema: one object, one integer token and one string
// array. No recursive general-purpose JSON tree or permissive coercions.
class JsonParser {
public:
    JsonParser(std::wstring_view text, ExclusionKind kind) : text_(text), kind_(kind) {}
    bool parse(ExclusionList& list, std::wstring& error) {
        bool version_seen{}, list_seen{};
        ExclusionList candidate;
        if (!take(L'{')) return fail(error, L"根节点必须是 JSON 对象。");
        for (;;) {
            std::wstring name;
            if (!string(name, error) || !take(L':')) return fail(error, L"JSON 字段格式无效。");
            if (name == L"version") {
                if (version_seen) return fail(error, L"version 字段重复。");
                version_seen = true;
                skip();
                if (offset_ >= text_.size() || text_[offset_++] != L'1') return fail(error, L"仅支持整数 version: 1。");
                if (offset_ < text_.size() && text_[offset_] != L',' && text_[offset_] != L'}' && !json_space(text_[offset_]))
                    return fail(error, L"version 必须使用整数 1，不能使用小数或其他数字格式。");
            } else if (name == wide_list_field(kind_)) {
                if (list_seen) return fail(error, L"排除名单数组字段重复。");
                list_seen = true;
                if (!array(candidate, error)) return false;
            } else return fail(error, L"排除名单含有未知字段。");
            if (take(L'}')) break;
            if (!take(L',')) return fail(error, L"JSON 对象缺少逗号或结束符。");
        }
        skip();
        if (offset_ != text_.size()) return fail(error, L"JSON 结束后仍有多余内容。");
        if (!version_seen || !list_seen) return fail(error, L"排除名单缺少 version 或对应的名单数组字段。");
        list = std::move(candidate);
        return true;
    }
private:
    static bool json_space(wchar_t c) { return c == L' ' || c == L'\t' || c == L'\r' || c == L'\n'; }
    void skip() { while (offset_ < text_.size() && json_space(text_[offset_])) ++offset_; }
    bool take(wchar_t expected) {
        skip();
        if (offset_ == text_.size() || text_[offset_] != expected) return false;
        ++offset_; return true;
    }
    bool fail(std::wstring& error, std::wstring_view message) const {
        if (error.empty()) error = std::wstring(message) + L"（位置 " + std::to_wstring(offset_ + 1) + L"）";
        return false;
    }
    bool hex_unit(wchar_t& unit, std::wstring& error) {
        if (text_.size() - offset_ < 4) return fail(error, L"Unicode 转义不完整。");
        unsigned value{};
        for (int i = 0; i < 4; ++i) {
            const wchar_t c = text_[offset_++];
            unsigned digit{};
            if (c >= L'0' && c <= L'9') digit = c - L'0';
            else if (c >= L'a' && c <= L'f') digit = c - L'a' + 10;
            else if (c >= L'A' && c <= L'F') digit = c - L'A' + 10;
            else return fail(error, L"Unicode 转义含有非十六进制字符。");
            value = value * 16 + digit;
        }
        unit = static_cast<wchar_t>(value);
        return true;
    }
    bool string(std::wstring& value, std::wstring& error) {
        if (!take(L'"')) return fail(error, L"此处必须是 JSON 字符串。");
        while (offset_ < text_.size()) {
            wchar_t c = text_[offset_++];
            if (c == L'"') return true;
            if (c < 0x20) return fail(error, L"JSON 字符串含有未转义的控制字符。");
            if (c != L'\\') { value.push_back(c); continue; }
            if (offset_ == text_.size()) return fail(error, L"JSON 转义不完整。");
            c = text_[offset_++];
            switch (c) {
            case L'"': case L'\\': case L'/': value.push_back(c); break;
            case L'b': value.push_back(L'\b'); break;
            case L'f': value.push_back(L'\f'); break;
            case L'n': value.push_back(L'\n'); break;
            case L'r': value.push_back(L'\r'); break;
            case L't': value.push_back(L'\t'); break;
            case L'u': {
                wchar_t first{};
                if (!hex_unit(first, error)) return false;
                if (low_surrogate(first)) return fail(error, L"Unicode 低代理项缺少配对。");
                value.push_back(first);
                if (high_surrogate(first)) {
                    if (text_.size() - offset_ < 6 || text_[offset_] != L'\\' || text_[offset_ + 1] != L'u')
                        return fail(error, L"Unicode 高代理项缺少配对。");
                    offset_ += 2;
                    wchar_t second{};
                    if (!hex_unit(second, error) || !low_surrogate(second)) return fail(error, L"Unicode 代理项配对无效。");
                    value.push_back(second);
                }
                break;
            }
            default: return fail(error, L"JSON 字符串包含未知转义。");
            }
        }
        return fail(error, L"JSON 字符串缺少结束引号。");
    }
    bool array(ExclusionList& list, std::wstring& error) {
        if (!take(L'[')) return fail(error, L"排除名单字段必须是字符串数组。");
        if (take(L']')) return true;
        std::set<std::wstring, NameLess> seen;
        for (;;) {
            std::wstring name, normalized;
            if (!string(name, error) || !normalize_exclusion_entry(name, normalized, error, kind_)) return false;
            if (seen.insert(normalized).second) list.entries.push_back(std::move(normalized));
            if (take(L']')) return true;
            if (!take(L',')) return fail(error, L"JSON 数组缺少逗号或结束符。");
        }
    }
    std::wstring_view text_;
    ExclusionKind kind_;
    std::size_t offset_{};
};

struct File {
    explicit File(HANDLE value = INVALID_HANDLE_VALUE) : handle(value) {}
    File(const File&) = delete;
    File& operator=(const File&) = delete;
    ~File() { close(); }
    void close() noexcept { if (handle != INVALID_HANDLE_VALUE) { CloseHandle(handle); handle = INVALID_HANDLE_VALUE; } }
    HANDLE handle;
};
struct TemporaryFile {
    ~TemporaryFile() {
        file.close();
        if (!committed && !path.empty()) DeleteFileW(path.c_str());
    }
    File file;
    std::filesystem::path path;
    bool committed{};
};
struct RawFile {
    LoadStatus status{LoadStatus::io_error};
    std::string bytes;
    std::wstring error;
};
RawFile read_raw(const std::filesystem::path& path) {
    File file(CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE,
                          nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr));
    if (file.handle == INVALID_HANDLE_VALUE) {
        const DWORD code = GetLastError();
        if (code == ERROR_FILE_NOT_FOUND || code == ERROR_PATH_NOT_FOUND) return {LoadStatus::not_found, {}, {}};
        return {LoadStatus::io_error, {}, system_error(L"无法读取排除名单", code)};
    }
    LARGE_INTEGER size{};
    if (!GetFileSizeEx(file.handle, &size)) return {LoadStatus::io_error, {}, system_error(L"无法读取排除名单大小", GetLastError())};
    if (size.QuadPart < 0 || size.QuadPart > static_cast<LONGLONG>(maximum_file_bytes))
        return {LoadStatus::invalid, {}, L"排除名单超过 64 KiB 大小限制。"};
    std::string bytes(static_cast<std::size_t>(size.QuadPart), '\0');
    DWORD read{};
    if (!ReadFile(file.handle, bytes.data(), static_cast<DWORD>(bytes.size()), &read, nullptr))
        return {LoadStatus::io_error, {}, system_error(L"读取排除名单失败", GetLastError())};
    if (read != bytes.size()) return {LoadStatus::io_error, {}, L"排除名单未能完整读取。"};
    return {LoadStatus::loaded, std::move(bytes), {}};
}
bool unchanged(const std::filesystem::path& path, const std::optional<std::string>& expected, std::wstring& error) {
    if (!expected) return true;
    const auto current = read_raw(path);
    if (current.status == LoadStatus::loaded && current.bytes == *expected) return true;
    error = L"排除名单已被外部修改、删除或无法读取；未覆盖文件，请重新加载后再保存。";
    return false;
}
bool write_atomic(const std::filesystem::path& path, std::string_view bytes, bool create_only,
                  const std::optional<std::string>& expected, std::wstring& error) {
    if (!unchanged(path, expected, error)) return false;
    static std::atomic<unsigned long long> sequence{};
    TemporaryFile temporary;
    for (unsigned attempt = 0; attempt < 32; ++attempt) {
        const auto candidate = path.parent_path() / (L".yig-exclusions." + std::to_wstring(GetCurrentProcessId()) +
            L"." + std::to_wstring(sequence.fetch_add(1, std::memory_order_relaxed)) + L".tmp");
        temporary.file.handle = CreateFileW(candidate.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (temporary.file.handle != INVALID_HANDLE_VALUE) { temporary.path = candidate; break; }
        const DWORD code = GetLastError();
        if (code != ERROR_FILE_EXISTS && code != ERROR_ALREADY_EXISTS) {
            error = system_error(L"无法创建排除名单临时文件", code); return false;
        }
    }
    if (temporary.file.handle == INVALID_HANDLE_VALUE) { error = L"无法创建唯一的排除名单临时文件。"; return false; }
    DWORD written{};
    if (!WriteFile(temporary.file.handle, bytes.data(), static_cast<DWORD>(bytes.size()), &written, nullptr) || written != bytes.size()) {
        error = system_error(L"写入排除名单临时文件失败，原文件已保留", GetLastError()); return false;
    }
    if (!FlushFileBuffers(temporary.file.handle)) { error = system_error(L"刷新排除名单临时文件失败", GetLastError()); return false; }
    temporary.file.close();
    // Recheck after preparing/flushing, immediately before the atomic rename.
    // This is optimistic conflict detection, not a cross-process transaction.
    if (!unchanged(path, expected, error)) return false;
    const DWORD flags = MOVEFILE_WRITE_THROUGH | (create_only ? 0u : MOVEFILE_REPLACE_EXISTING);
    if (!MoveFileExW(temporary.path.c_str(), path.c_str(), flags)) {
        const DWORD code = GetLastError();
        if (create_only && (code == ERROR_FILE_EXISTS || code == ERROR_ALREADY_EXISTS)) return true;
        error = system_error(L"原子保存排除名单失败，原文件已保留", code); return false;
    }
    temporary.committed = true;
    return true;
}
bool existing_file(const std::filesystem::path& path, bool& exists, std::wstring& error) {
    const DWORD attributes = GetFileAttributesW(path.c_str());
    exists = attributes != INVALID_FILE_ATTRIBUTES;
    if (exists) {
        if (attributes & FILE_ATTRIBUTE_DIRECTORY) {
            error = L"排除名单路径指向目录，不能作为 JSON 文件：" + path.wstring();
            return false;
        }
        return true;
    }
    const DWORD code = GetLastError();
    if (code == ERROR_FILE_NOT_FOUND || code == ERROR_PATH_NOT_FOUND) return true;
    error = system_error(L"无法检查排除名单文件", code);
    return false;
}
}

bool normalize_exclusion_name(std::wstring_view input, std::wstring& normalized, std::wstring& error) {
    error.clear();
    // Permit the same string as input and output without invalidating the view.
    std::wstring name(input);
    normalized.clear();
    input = name;
    while (!input.empty() && whitespace(input.front())) input.remove_prefix(1);
    while (!input.empty() && whitespace(input.back())) input.remove_suffix(1);
    if (input.size() <= 4 || input.size() > maximum_name_units) {
        error = L"请输入带有 .exe 扩展名的进程文件名，长度不能超过 255 个 UTF-16 单元。"; return false;
    }
    for (std::size_t i = 0; i < input.size(); ++i) {
        const wchar_t c = input[i];
        if (c < 0x20 || (c >= 0x7f && c <= 0x9f) || std::wstring_view(L"<>:\"/\\|?*").find(c) != std::wstring_view::npos) {
            error = L"排除名单只接受进程文件名；不能包含路径、通配符、非法字符或控制字符。"; return false;
        }
        if (low_surrogate(c) || (high_surrogate(c) && (i + 1 == input.size() || !low_surrogate(input[++i])))) {
            error = L"进程文件名包含无效的 Unicode 代理项。"; return false;
        }
    }
    if (ordinal_compare(input.substr(input.size() - 4), L".exe") != CSTR_EQUAL) {
        error = L"进程文件名必须以 .exe 结尾。"; return false;
    }
    if (reserved_name(input)) { error = L"进程文件名不能使用 Windows 保留设备名称。"; return false; }
    normalized = input;
    return true;
}
bool normalize_exclusion_path(std::wstring_view input, std::wstring& normalized, std::wstring& error) {
    error.clear();
    // Work on a private copy so callers may normalize in place. This routine is
    // strictly lexical: it does not open the executable or resolve aliases.
    std::wstring path(input);
    normalized.clear();
    input = path;
    while (!input.empty() && whitespace(input.front())) input.remove_prefix(1);
    while (!input.empty() && whitespace(input.back())) input.remove_suffix(1);
    if (input.empty() || input.size() > maximum_path_units) {
        error = L"请输入完整的可执行文件绝对路径，长度不能超过 32767 个 UTF-16 单元。";
        return false;
    }
    std::wstring value(input);
    std::replace(value.begin(), value.end(), L'/', L'\\');
    if (value.starts_with(L"\\\\?\\")) {
        if (value.size() >= 8 && ordinal_compare(std::wstring_view(value).substr(4, 4), L"UNC\\") == CSTR_EQUAL)
            value = L"\\\\" + value.substr(8);
        else if (value.size() >= 7 && value[5] == L':' && value[6] == L'\\')
            value.erase(0, 4);
        else { error = L"不支持此设备路径；请使用盘符绝对路径或 UNC 文件路径。"; return false; }
    }
    if (value.starts_with(L"\\\\.\\")) {
        error = L"排除名单不接受 Windows 设备路径。";
        return false;
    }
    const auto component_valid = [&](std::wstring_view component, bool root_component) {
        if (component.empty() || component.size() > maximum_name_units || component.back() == L'.' || component.back() == L' ') {
            error = L"路径组成部分不能为空、超过 255 个 UTF-16 单元，或以空格、句点结尾。";
            return false;
        }
        for (std::size_t i = 0; i < component.size(); ++i) {
            const wchar_t c = component[i];
            if (c < 0x20 || (c >= 0x7f && c <= 0x9f) || std::wstring_view(L"<>:\"|?*").find(c) != std::wstring_view::npos) {
                error = L"可执行文件路径不能包含通配符、非法字符或控制字符。";
                return false;
            }
            if (low_surrogate(c) || (high_surrogate(c) && (i + 1 == component.size() || !low_surrogate(component[++i])))) {
                error = L"可执行文件路径包含无效的 Unicode 代理项。";
                return false;
            }
        }
        if (!root_component && reserved_name(component)) {
            error = L"可执行文件路径不能包含 Windows 保留设备名称。";
            return false;
        }
        return true;
    };
    std::wstring root;
    std::size_t offset{};
    if (value.size() >= 3 && ((value[0] >= L'A' && value[0] <= L'Z') || (value[0] >= L'a' && value[0] <= L'z')) &&
        value[1] == L':' && value[2] == L'\\') {
        root = value.substr(0, 3);
        offset = 3;
    } else if (value.starts_with(L"\\\\")) {
        const auto server_end = value.find(L'\\', 2);
        const auto share_end = server_end == std::wstring::npos ? std::wstring::npos : value.find(L'\\', server_end + 1);
        if (server_end == std::wstring::npos || share_end == std::wstring::npos ||
            !component_valid(std::wstring_view(value).substr(2, server_end - 2), true) ||
            !component_valid(std::wstring_view(value).substr(server_end + 1, share_end - server_end - 1), true)) {
            if (error.empty()) error = L"UNC 路径必须包含服务器、共享名及完整可执行文件路径。";
            return false;
        }
        root = value.substr(0, share_end + 1);
        offset = share_end + 1;
    } else {
        error = L"请使用带盘符的绝对路径或 UNC 路径；不接受相对路径或驱动器相对路径，也不会展开环境变量。";
        return false;
    }
    const auto last_separator = value.find_last_of(L'\\');
    const auto final_component = std::wstring_view(value).substr(last_separator + 1);
    if (final_component.empty() || final_component == L"." || final_component == L"..") {
        error = L"路径必须指向具体的 .exe 文件，不能指向目录。";
        return false;
    }
    std::vector<std::wstring_view> components;
    while (offset < value.size()) {
        const auto end = value.find(L'\\', offset);
        const auto component = std::wstring_view(value).substr(offset, end == std::wstring::npos ? value.size() - offset : end - offset);
        if (component == L"..") {
            if (!components.empty()) components.pop_back();
        } else if (!component.empty() && component != L".") {
            if (!component_valid(component, false)) return false;
            components.push_back(component);
        }
        if (end == std::wstring::npos) break;
        offset = end + 1;
    }
    if (components.empty() || components.back().size() <= 4 ||
        ordinal_compare(components.back().substr(components.back().size() - 4), L".exe") != CSTR_EQUAL) {
        error = L"可执行文件路径必须以 .exe 文件名结尾。";
        return false;
    }
    normalized = std::move(root);
    for (std::size_t i = 0; i < components.size(); ++i) {
        if (i) normalized += L'\\';
        normalized += components[i];
    }
    return true;
}
bool normalize_exclusion_entry(std::wstring_view input, std::wstring& normalized, std::wstring& error, ExclusionKind kind) {
    return kind == ExclusionKind::process ? normalize_exclusion_name(input, normalized, error) :
        normalize_exclusion_path(input, normalized, error);
}
bool is_excluded(const ExclusionList& list, std::wstring_view executable, ExclusionKind kind) {
    if (kind == ExclusionKind::executable) {
        std::wstring normalized, error;
        if (!normalize_exclusion_path(executable, normalized, error)) return false;
        return std::any_of(list.entries.begin(), list.entries.end(), [&](const std::wstring& path) {
            std::wstring entry;
            return normalize_exclusion_path(path, entry, error) && ordinal_compare(entry, normalized) == CSTR_EQUAL;
        });
    }
    const auto separator = executable.find_last_of(L"/\\");
    if (separator != std::wstring_view::npos) executable.remove_prefix(separator + 1);
    std::wstring normalized, error;
    if (!normalize_exclusion_name(executable, normalized, error)) return false;
    return std::any_of(list.entries.begin(), list.entries.end(), [&](const std::wstring& name) {
        return name.size() <= maximum_name_units && ordinal_compare(name, normalized) == CSTR_EQUAL;
    });
}
ExclusionLoadResult load_exclusions(const std::filesystem::path& path, ExclusionKind kind) {
    ExclusionLoadResult result;
    if (!valid_path(path, result.error)) return result;
    auto raw = read_raw(path);
    result.status = raw.status;
    result.error = std::move(raw.error);
    result.bytes = std::move(raw.bytes);
    if (result.status != LoadStatus::loaded) return result;
    std::wstring text;
    if (!decode_utf8(result.bytes, text, result.error) || !JsonParser(text, kind).parse(result.list, result.error)) {
        result.status = LoadStatus::invalid;
        result.list = {};
    }
    return result;
}
bool save_exclusions(const std::filesystem::path& path, const ExclusionList& list, std::wstring& error,
                     const std::optional<std::string>& expected_bytes, ExclusionKind kind) {
    error.clear();
    if (!valid_path(path, error)) return false;
    std::string bytes = "{\n  \"version\": 1,\n  \"" + std::string(list_field(kind)) + "\": [";
    std::set<std::wstring, NameLess> seen;
    bool first = true;
    for (const auto& input : list.entries) {
        std::wstring normalized;
        if (!normalize_exclusion_entry(input, normalized, error, kind)) return false;
        if (!seen.insert(normalized).second) continue;
        std::string encoded;
        if (!encode_utf8(normalized, encoded, error)) return false;
        bytes += first ? "\n    \"" : ",\n    \"";
        for (const char c : encoded) {
            if (c == '\\' || c == '"') bytes += '\\';
            bytes += c;
        }
        bytes += '"';
        first = false;
        if (bytes.size() + 8 > maximum_file_bytes) { error = L"排除名单超过 64 KiB 大小限制，未保存。"; return false; }
    }
    bytes += first ? "]\n}\n" : "\n  ]\n}\n";
    return write_atomic(path, bytes, false, expected_bytes, error);
}
bool ensure_exclusion_file(const std::filesystem::path& path, std::wstring& error, ExclusionKind kind) {
    error.clear();
    if (!valid_path(path, error)) return false;
    bool exists{};
    if (!existing_file(path, exists, error)) return false;
    if (exists) return true;
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    if (ec) { error = L"无法创建排除名单目录（错误 " + std::to_wstring(ec.value()) + L"）。"; return false; }
    const auto default_json = "{\n  \"version\": 1,\n  \"" + std::string(list_field(kind)) + "\": []\n}\n";
    return write_atomic(path, default_json, true, std::nullopt, error);
}
bool ensure_exclusion_files(const std::filesystem::path& directory, std::wstring& error) {
    error.clear();
    if (!directory.is_absolute() || directory.native().find(L'\0') != std::wstring::npos) {
        error = L"排除名单数据目录必须使用完整绝对路径。";
        return false;
    }
    const auto legacy = directory / L"whitelist.json";
    const auto process = directory / L"WhiteListProcess.json";
    const auto executable = directory / L"WhiteListExecute.json";
    bool legacy_exists{}, process_exists{};
    if (!existing_file(legacy, legacy_exists, error) || !existing_file(process, process_exists, error)) return false;
    if (legacy_exists && process_exists) {
        // Another starter may have renamed between the two attribute checks.
        if (!existing_file(legacy, legacy_exists, error)) return false;
        if (legacy_exists) {
            error = L"旧 whitelist.json 与 WhiteListProcess.json 同时存在；为避免丢失名单，未覆盖或删除任何文件。请先合并并处理冲突。";
            return false;
        }
    }
    if (legacy_exists && !process_exists && !MoveFileExW(legacy.c_str(), process.c_str(), MOVEFILE_WRITE_THROUGH)) {
        const DWORD code = GetLastError();
        // A concurrent successful migration is acceptable, but every other
        // rename failure must stop before an empty replacement can be created.
        if (!existing_file(legacy, legacy_exists, error) || !existing_file(process, process_exists, error)) return false;
        if (legacy_exists || !process_exists) {
            error = system_error(L"迁移旧排除名单失败；未创建空名单，旧内容已保留", code);
            return false;
        }
    }
    return ensure_exclusion_file(process, error, ExclusionKind::process) &&
        ensure_exclusion_file(executable, error, ExclusionKind::executable);
}
}
