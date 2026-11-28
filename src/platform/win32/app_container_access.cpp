#include "platform/win32/app_container_access.h"
#include <aclapi.h>
#include <algorithm>
#include <filesystem>
#include <utility>

namespace yig::win32 {
namespace {
struct Handle {
    HANDLE value{};
    Handle() = default;
    explicit Handle(HANDLE handle) : value(handle) {}
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
    Handle(Handle&& other) noexcept : value(std::exchange(other.value, nullptr)) {}
    ~Handle() { if (value && value != INVALID_HANDLE_VALUE) CloseHandle(value); }
};
struct LocalMemory {
    HLOCAL value{};
    ~LocalMemory() { if (value) LocalFree(value); }
};
bool fail(std::wstring& error, const wchar_t* action, DWORD code) {
    error = std::wstring(action) + L"（错误 " + std::to_wstring(code) + L"）";
    return false;
}
bool valid_sid(std::span<const std::byte> bytes) {
    if (bytes.size() < 8) return false;
    const auto* sid = reinterpret_cast<const SID*>(bytes.data());
    return sid->SubAuthorityCount <= SID_MAX_SUB_AUTHORITIES &&
        bytes.size() >= 8 + static_cast<std::size_t>(sid->SubAuthorityCount) * sizeof(DWORD) &&
        IsValidSid(const_cast<SID*>(sid));
}
enum class Permission { missing, allowed, denied };
Permission existing_permission(PACL acl, PSID sid) {
    if (!acl) return Permission::allowed; // Do not replace a null DACL.
    GENERIC_MAPPING mapping{FILE_GENERIC_READ, FILE_GENERIC_WRITE, FILE_GENERIC_EXECUTE, FILE_ALL_ACCESS};
    constexpr DWORD desired = FILE_GENERIC_READ | FILE_GENERIC_EXECUTE;
    DWORD granted{};
    for (DWORD index = 0; index < acl->AceCount; ++index) {
        void* raw{};
        if (!GetAce(acl, index, &raw)) return Permission::denied;
        const auto* header = static_cast<const ACE_HEADER*>(raw);
        if ((header->AceType != ACCESS_ALLOWED_ACE_TYPE && header->AceType != ACCESS_DENIED_ACE_TYPE) ||
            (header->AceFlags & INHERIT_ONLY_ACE) != 0) continue;
        const auto* ace = static_cast<const ACCESS_ALLOWED_ACE*>(raw);
        auto* trustee = const_cast<DWORD*>(&ace->SidStart);
        // Existing package-wide access is also sufficient. We never add such
        // an entry ourselves; a new entry names only the actual target package.
        if (EqualSid(trustee, sid) || IsWellKnownSid(trustee, WinBuiltinAnyPackageSid)) {
            DWORD mask = ace->Mask;
            MapGenericMask(&mask, &mapping);
            if (header->AceType == ACCESS_DENIED_ACE_TYPE) {
                if (mask & desired) return Permission::denied;
            } else granted |= mask;
        }
    }
    return (granted & desired) == desired ? Permission::allowed : Permission::missing;
}
bool lock_directories(const std::wstring& library, std::vector<Handle>& held, std::wstring& error) {
    const std::filesystem::path path(library);
    if (!path.is_absolute()) return fail(error, L"桥接 DLL 路径必须是绝对路径", ERROR_BAD_PATHNAME);
    std::vector<std::filesystem::path> parents;
    for (auto current = path.parent_path(); !current.empty();) {
        parents.push_back(current);
        const auto parent = current.parent_path();
        if (parent == current) break;
        current = parent;
    }
    if (parents.empty()) return fail(error, L"无法确认桥接 DLL 所在目录", ERROR_BAD_PATHNAME);
    std::reverse(parents.begin(), parents.end());
    for (const auto& parent : parents) {
        Handle directory{CreateFileW(parent.c_str(), FILE_READ_ATTRIBUTES,
            FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
            FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr)};
        if (directory.value == INVALID_HANDLE_VALUE)
            return fail(error, L"无法检查桥接 DLL 所在目录", GetLastError());
        FILE_ATTRIBUTE_TAG_INFO attributes{};
        if (!GetFileInformationByHandleEx(directory.value, FileAttributeTagInfo, &attributes, sizeof(attributes)))
            return fail(error, L"无法检查桥接 DLL 所在目录", GetLastError());
        if (!(attributes.FileAttributes & FILE_ATTRIBUTE_DIRECTORY) ||
            (attributes.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT))
            return fail(error, L"系统搜索兼容不接受带目录链接的桥接路径", ERROR_REPARSE_TAG_INVALID);
        held.push_back(std::move(directory));
    }
    return true;
}
}

bool app_container_sid(HANDLE process, std::vector<std::byte>& sid, std::wstring& error) {
    sid.clear();
    Handle token;
    if (!OpenProcessToken(process, TOKEN_QUERY, &token.value))
        return fail(error, L"无法读取目标进程的隔离信息", GetLastError());
    DWORD container{}, returned{};
    if (!GetTokenInformation(token.value, TokenIsAppContainer, &container, sizeof(container), &returned))
        return fail(error, L"无法确认目标进程的隔离方式", GetLastError());
    if (!container) return true;
    DWORD size{};
    GetTokenInformation(token.value, TokenAppContainerSid, nullptr, 0, &size);
    if (!size || size > 65536) return fail(error, L"目标进程的隔离标识无效", ERROR_INVALID_DATA);
    std::vector<std::byte> buffer(size);
    if (!GetTokenInformation(token.value, TokenAppContainerSid, buffer.data(), size, &returned))
        return fail(error, L"无法读取目标进程的隔离标识", GetLastError());
    const auto* information = reinterpret_cast<const TOKEN_APPCONTAINER_INFORMATION*>(buffer.data());
    if (!information->TokenAppContainer || !IsValidSid(information->TokenAppContainer))
        return fail(error, L"目标进程的隔离标识无效", ERROR_INVALID_SID);
    sid.resize(GetLengthSid(information->TokenAppContainer));
    if (!CopySid(static_cast<DWORD>(sid.size()), sid.data(), information->TokenAppContainer)) {
        sid.clear();
        return fail(error, L"无法复制目标进程的隔离标识", GetLastError());
    }
    return true;
}

bool allow_bridge_read(const std::wstring& library, std::span<const std::byte> sid, std::wstring& error) {
    if (sid.empty()) return true;
    if (!valid_sid(sid)) return fail(error, L"目标进程的隔离标识无效", ERROR_INVALID_SID);
    std::vector<Handle> directories;
    if (!lock_directories(library, directories, error)) return false;
    Handle file{CreateFileW(library.c_str(), READ_CONTROL | FILE_READ_ATTRIBUTES,
        FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr)};
    if (file.value == INVALID_HANDLE_VALUE)
        return fail(error, L"无法检查桥接 DLL 的读取权限", GetLastError());
    FILE_ATTRIBUTE_TAG_INFO attributes{};
    if (!GetFileInformationByHandleEx(file.value, FileAttributeTagInfo, &attributes, sizeof(attributes)))
        return fail(error, L"无法检查桥接 DLL 文件", GetLastError());
    if (attributes.FileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT))
        return fail(error, L"桥接 DLL 必须是普通文件", ERROR_REPARSE_TAG_INVALID);
    FILE_STANDARD_INFO standard{};
    if (!GetFileInformationByHandleEx(file.value, FileStandardInfo, &standard, sizeof(standard)))
        return fail(error, L"无法确认桥接 DLL 的文件链接", GetLastError());
    if (standard.NumberOfLinks != 1)
        return fail(error, L"系统搜索兼容不接受硬链接桥接 DLL", ERROR_NOT_SUPPORTED);
    PACL acl{};
    PSECURITY_DESCRIPTOR descriptor{};
    const DWORD queried = GetSecurityInfo(file.value, SE_FILE_OBJECT, DACL_SECURITY_INFORMATION,
        nullptr, nullptr, &acl, nullptr, &descriptor);
    LocalMemory descriptor_memory{descriptor};
    if (queried != ERROR_SUCCESS) return fail(error, L"无法读取桥接 DLL 权限", queried);
    auto* trustee = const_cast<std::byte*>(sid.data());
    const auto permission = existing_permission(acl, trustee);
    if (permission == Permission::denied)
        return fail(error, L"现有权限拒绝目标进程读取桥接 DLL", ERROR_ACCESS_DENIED);
    if (permission == Permission::allowed) return true;
    // Reopen the same file object, so a path replacement cannot redirect the
    // permission update. The original handle also disallows deletion/renaming.
    Handle writable{ReOpenFile(file.value, READ_CONTROL | WRITE_DAC,
        FILE_SHARE_READ | FILE_SHARE_WRITE, 0)};
    if (writable.value == INVALID_HANDLE_VALUE)
        return fail(error, L"无法为系统搜索授予桥接 DLL 读取权限", GetLastError());
    EXPLICIT_ACCESSW access{};
    access.grfAccessPermissions = FILE_GENERIC_READ | FILE_GENERIC_EXECUTE;
    access.grfAccessMode = GRANT_ACCESS;
    access.grfInheritance = NO_INHERITANCE;
    access.Trustee.TrusteeForm = TRUSTEE_IS_SID;
    access.Trustee.TrusteeType = TRUSTEE_IS_UNKNOWN;
    access.Trustee.ptstrName = reinterpret_cast<LPWSTR>(trustee);
    PACL updated{};
    const DWORD composed = SetEntriesInAclW(1, &access, acl, &updated);
    LocalMemory updated_memory{updated};
    if (composed != ERROR_SUCCESS) return fail(error, L"无法准备桥接 DLL 权限", composed);
    const DWORD written = SetSecurityInfo(writable.value, SE_FILE_OBJECT, DACL_SECURITY_INFORMATION,
        nullptr, nullptr, updated, nullptr);
    if (written != ERROR_SUCCESS) return fail(error, L"无法保存桥接 DLL 权限", written);
    return true;
}
}
