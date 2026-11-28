#include "platform/win32/app_container_access.h"
#include <aclapi.h>
#include <sddl.h>
#include <winioctl.h>
#include <array>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <random>
#include <stdexcept>
#include <vector>

namespace {
int checks{}, failures{};
void require(bool value, const char* name) {
    ++checks;
    if (!value) ++failures;
    std::cout << (value ? "PASS " : "FAIL ") << name << '\n';
}
void must(bool value, const char* name) {
    if (!value) throw std::runtime_error(name);
}
struct Handle {
    HANDLE value{INVALID_HANDLE_VALUE};
    ~Handle() { if (value && value != INVALID_HANDLE_VALUE) CloseHandle(value); }
};
struct LocalMemory {
    HLOCAL value{};
    ~LocalMemory() { if (value) LocalFree(value); }
};
struct AclSnapshot {
    bool null_acl{};
    bool protected_acl{};
    std::vector<std::byte> bytes;
    friend bool operator==(const AclSnapshot&, const AclSnapshot&) = default;
};
AclSnapshot snapshot(const std::filesystem::path& path) {
    PACL acl{};
    PSECURITY_DESCRIPTOR descriptor{};
    const DWORD result = GetNamedSecurityInfoW(path.c_str(), SE_FILE_OBJECT,
        DACL_SECURITY_INFORMATION, nullptr, nullptr, &acl, nullptr, &descriptor);
    LocalMemory memory{descriptor};
    must(result == ERROR_SUCCESS, "cannot query fixture DACL");
    SECURITY_DESCRIPTOR_CONTROL control{};
    DWORD revision{};
    must(GetSecurityDescriptorControl(descriptor, &control, &revision) != FALSE,
        "cannot query fixture DACL control");
    AclSnapshot value{acl == nullptr, (control & SE_DACL_PROTECTED) != 0};
    if (acl) {
        ACL_SIZE_INFORMATION size{};
        must(GetAclInformation(acl, &size, sizeof(size), AclSizeInformation) != FALSE,
            "cannot query fixture ACL size");
        const auto* first = reinterpret_cast<const std::byte*>(acl);
        value.bytes.assign(first, first + size.AclBytesInUse);
    }
    return value;
}
std::vector<std::byte> copy_sid(PSID sid) {
    std::vector<std::byte> result(GetLengthSid(sid));
    must(CopySid(static_cast<DWORD>(result.size()), result.data(), sid) != FALSE,
        "cannot copy fixture SID");
    return result;
}
std::vector<std::byte> current_user_sid() {
    Handle token;
    must(OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token.value) != FALSE,
        "cannot query test process token");
    DWORD size{};
    GetTokenInformation(token.value, TokenUser, nullptr, 0, &size);
    std::vector<std::byte> buffer(size);
    must(GetTokenInformation(token.value, TokenUser, buffer.data(), size, &size) != FALSE,
        "cannot query test process owner");
    return copy_sid(reinterpret_cast<TOKEN_USER*>(buffer.data())->User.Sid);
}
std::vector<std::byte> random_container_sid() {
    // A random S-1-15-2-<seven DWORDs>. No AppContainer profile is registered.
    SID_IDENTIFIER_AUTHORITY authority = SECURITY_APP_PACKAGE_AUTHORITY;
    std::vector<std::byte> result(GetSidLengthRequired(8));
    must(InitializeSid(result.data(), &authority, 8) != FALSE, "cannot initialize test package SID");
    *GetSidSubAuthority(result.data(), 0) = SECURITY_APP_PACKAGE_BASE_RID;
    std::random_device random;
    for (DWORD index = 1; index != 8; ++index) *GetSidSubAuthority(result.data(), index) = random();
    return result;
}
std::vector<std::byte> well_known_sid(WELL_KNOWN_SID_TYPE type) {
    std::vector<std::byte> result(SECURITY_MAX_SID_SIZE);
    DWORD size = static_cast<DWORD>(result.size());
    must(CreateWellKnownSid(type, nullptr, result.data(), &size) != FALSE, "cannot initialize known fixture SID");
    result.resize(size);
    return result;
}
std::vector<std::byte> sid_from_text(const wchar_t* text) {
    PSID sid{};
    must(ConvertStringSidToSidW(text, &sid) != FALSE, "cannot initialize literal fixture SID");
    LocalMemory memory{sid};
    return copy_sid(sid);
}
struct Ace {
    BYTE type{};
    BYTE flags{};
    DWORD mask{};
    std::vector<std::byte> sid;
};
std::vector<Ace> aces(const AclSnapshot& value) {
    std::vector<Ace> result;
    if (value.null_acl) return result;
    auto* acl = reinterpret_cast<PACL>(const_cast<std::byte*>(value.bytes.data()));
    for (DWORD index = 0; index < acl->AceCount; ++index) {
        void* raw{};
        must(GetAce(acl, index, &raw) != FALSE, "cannot query fixture ACE");
        const auto* header = static_cast<ACE_HEADER*>(raw);
        must(header->AceType == ACCESS_ALLOWED_ACE_TYPE || header->AceType == ACCESS_DENIED_ACE_TYPE,
            "unexpected ACE type in isolated fixture");
        const auto* entry = static_cast<ACCESS_ALLOWED_ACE*>(raw);
        result.push_back({header->AceType, header->AceFlags, entry->Mask,
            copy_sid(const_cast<DWORD*>(&entry->SidStart))});
    }
    return result;
}
void set_acl(HANDLE file, const std::vector<Ace>& entries) {
    DWORD size = sizeof(ACL);
    for (const auto& entry : entries) size += static_cast<DWORD>(sizeof(ACCESS_ALLOWED_ACE) - sizeof(DWORD) + entry.sid.size());
    std::vector<std::byte> bytes(size);
    auto* acl = reinterpret_cast<PACL>(bytes.data());
    must(InitializeAcl(acl, size, ACL_REVISION) != FALSE, "cannot initialize fixture ACL");
    for (const auto& entry : entries) {
        auto* sid = const_cast<std::byte*>(entry.sid.data());
        const BOOL added = entry.type == ACCESS_DENIED_ACE_TYPE
            ? AddAccessDeniedAceEx(acl, ACL_REVISION, entry.flags, entry.mask, sid)
            : AddAccessAllowedAceEx(acl, ACL_REVISION, entry.flags, entry.mask, sid);
        must(added != FALSE, "cannot initialize fixture ACE");
    }
    must(SetSecurityInfo(file, SE_FILE_OBJECT, DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION,
        nullptr, nullptr, acl, nullptr) == ERROR_SUCCESS, "cannot set isolated fixture ACL");
}
Handle open_acl(const std::filesystem::path& path) {
    return Handle{CreateFileW(path.c_str(), READ_CONTROL | WRITE_DAC,
        FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr)};
}
void make_file(const std::filesystem::path& path, const std::vector<std::byte>& owner) {
    Handle file{CreateFileW(path.c_str(), GENERIC_WRITE | WRITE_DAC,
        FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, CREATE_NEW, 0, nullptr)};
    must(file.value != INVALID_HANDLE_VALUE, "cannot create fixture file");
    constexpr char marker[] = "isolated bridge/config fixture";
    DWORD written{};
    must(WriteFile(file.value, marker, sizeof(marker), &written, nullptr) && written == sizeof(marker),
        "cannot write fixture file");
    set_acl(file.value, {{ACCESS_ALLOWED_ACE_TYPE, 0, FILE_ALL_ACCESS, owner}});
}
std::string read_file(const std::filesystem::path& path) {
    std::ifstream input(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}
bool junction(const std::filesystem::path& link, const std::filesystem::path& target) {
    if (!CreateDirectoryW(link.c_str(), nullptr)) return false;
    Handle directory{CreateFileW(link.c_str(), GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
        FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, nullptr)};
    if (directory.value == INVALID_HANDLE_VALUE) return false;
    struct MountPoint {
        DWORD tag;
        WORD size, reserved, substitute_offset, substitute_size, print_offset, print_size;
    };
    const std::wstring substitute = L"\\??\\" + target.wstring();
    const std::wstring print = target.wstring();
    const auto strings_size = (substitute.size() + print.size() + 2) * sizeof(wchar_t);
    std::vector<std::byte> buffer(sizeof(MountPoint) + strings_size);
    auto* point = reinterpret_cast<MountPoint*>(buffer.data());
    point->tag = IO_REPARSE_TAG_MOUNT_POINT;
    point->size = static_cast<WORD>(sizeof(MountPoint) - 8 + strings_size);
    point->substitute_size = static_cast<WORD>(substitute.size() * sizeof(wchar_t));
    point->print_offset = static_cast<WORD>((substitute.size() + 1) * sizeof(wchar_t));
    point->print_size = static_cast<WORD>(print.size() * sizeof(wchar_t));
    auto* strings = buffer.data() + sizeof(MountPoint);
    std::memcpy(strings, substitute.c_str(), (substitute.size() + 1) * sizeof(wchar_t));
    std::memcpy(strings + point->print_offset, print.c_str(), (print.size() + 1) * sizeof(wchar_t));
    DWORD returned{};
    return DeviceIoControl(directory.value, FSCTL_SET_REPARSE_POINT, buffer.data(),
        static_cast<DWORD>(buffer.size()), nullptr, 0, &returned, nullptr) != FALSE;
}
}

int wmain(int argc, wchar_t** argv) {
    using yig::win32::allow_bridge_read;
    using yig::win32::app_container_sid;
    if (argc != 2 || !std::filesystem::path(argv[1]).is_absolute()) {
        std::cerr << "Usage: app_container_access_tests <absolute task test directory>\n";
        return 2;
    }
    try {
        const auto root = std::filesystem::path(argv[1]) /
            (L"app-container-" + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetTickCount64()));
        must(std::filesystem::create_directories(root), "cannot create isolated test directory");
        const auto owner = current_user_sid();
        const auto package = random_container_sid();
        const auto other_package = random_container_sid();
        const auto all_packages = well_known_sid(WinBuiltinAnyPackageSid);
        const auto all_restricted = sid_from_text(L"S-1-15-2-2");
        const auto owner_rights = well_known_sid(WinCreatorOwnerRightsSid);
        constexpr DWORD rx = FILE_GENERIC_READ | FILE_GENERIC_EXECUTE;
        std::wstring error;
        std::vector<std::byte> queried{std::byte{1}};
        require(!app_container_sid(nullptr, queried, error) && queried.empty() && !error.empty(),
            "invalid process reports failure and clears the output SID");
        require(app_container_sid(GetCurrentProcess(), queried, error) && queried.empty(),
            "ordinary test process needs no AppContainer grant");
        const auto file = root / L"bridge.dll";
        const auto config = root / L"settings.ini";
        make_file(file, owner);
        make_file(config, owner);
        const auto directory_before = snapshot(root);
        const auto config_before = snapshot(config);
        const auto config_bytes = read_file(config);
        const auto original = snapshot(file);
        const auto original_bytes = read_file(file);
        require(allow_bridge_read(file.wstring(), {}, error) && snapshot(file) == original,
            "ordinary process path does not change the DLL DACL");
        const std::array<std::byte, 7> truncated{};
        require(!allow_bridge_read(file.wstring(), truncated, error) && !error.empty() && snapshot(file) == original,
            "truncated SID fails without changing the DLL DACL");
        require(!allow_bridge_read((root / L"missing.dll").wstring(), package, error) && !error.empty(),
            "missing DLL reports failure without creating a file");
        require(!allow_bridge_read(root.wstring(), package, error) && snapshot(root) == directory_before,
            "directory input is rejected without changing its DACL");
        require(allow_bridge_read(file.wstring(), package, error), "grants read/execute to a specific package SID");
        const auto granted = snapshot(file);
        const auto entries = aces(granted);
        const auto matches = [&](const std::vector<std::byte>& sid) {
            std::size_t count{};
            for (const auto& entry : entries) if (entry.sid == sid) ++count;
            return count;
        };
        bool exact{};
        bool owner_preserved{};
        for (const auto& entry : entries) {
            if (entry.sid == package) exact = entry.type == ACCESS_ALLOWED_ACE_TYPE && entry.flags == 0 && entry.mask == rx;
            if (entry.sid == owner) owner_preserved = entry.type == ACCESS_ALLOWED_ACE_TYPE && entry.flags == 0 && entry.mask == FILE_ALL_ACCESS;
        }
        require(matches(package) == 1 && exact && granted.protected_acl,
            "new package ACE grants exactly RX without inheritance");
        require(owner_preserved && matches(other_package) == 0 && matches(all_packages) == 0 && matches(all_restricted) == 0,
            "existing owner access survives and no other package or package-wide ACE is added");
        require(snapshot(root) == directory_before && snapshot(config) == config_before && read_file(config) == config_bytes && read_file(file) == original_bytes,
            "grant leaves the directory, configuration and DLL contents unchanged");
        require(allow_bridge_read(file.wstring(), package, error) && snapshot(file) == granted,
            "repeating the grant is byte-for-byte idempotent");
        {
            auto writable = open_acl(file);
            must(writable.value != INVALID_HANDLE_VALUE, "cannot hold fixture ACL restore handle");
            set_acl(writable.value, {{ACCESS_DENIED_ACE_TYPE, 0, WRITE_DAC, owner_rights},
                {ACCESS_ALLOWED_ACE_TYPE, 0, FILE_ALL_ACCESS, owner}, {ACCESS_ALLOWED_ACE_TYPE, 0, rx, package}});
            const auto readonly = snapshot(file);
            Handle denied{CreateFileW(file.c_str(), WRITE_DAC, FILE_SHARE_READ | FILE_SHARE_WRITE,
                nullptr, OPEN_EXISTING, 0, nullptr)};
            require(denied.value == INVALID_HANDLE_VALUE && GetLastError() == ERROR_ACCESS_DENIED,
                "fixture really denies new WRITE_DAC handles");
            require(allow_bridge_read(file.wstring(), package, error) && snapshot(file) == readonly,
                "an existing RX grant succeeds without WRITE_DAC or any DACL rewrite");
            require(!allow_bridge_read(file.wstring(), other_package, error) && !error.empty() && snapshot(file) == readonly,
                "a missing grant without WRITE_DAC fails and preserves the entire DACL");
            set_acl(writable.value, {{ACCESS_ALLOWED_ACE_TYPE, 0, FILE_ALL_ACCESS, owner},
                {ACCESS_ALLOWED_ACE_TYPE, 0, rx, package}});
        }
        {
            const auto denied_file = root / L"explicit-deny.dll";
            make_file(denied_file, owner);
            auto writable = open_acl(denied_file);
            must(writable.value != INVALID_HANDLE_VALUE, "cannot prepare deny fixture");
            set_acl(writable.value, {{ACCESS_DENIED_ACE_TYPE, 0, FILE_EXECUTE, package},
                {ACCESS_ALLOWED_ACE_TYPE, 0, FILE_ALL_ACCESS, owner}, {ACCESS_ALLOWED_ACE_TYPE, 0, rx, package}});
            const auto before = snapshot(denied_file);
            require(!allow_bridge_read(denied_file.wstring(), package, error) && !error.empty(),
                "an explicit package execute deny cannot be reported as usable RX");
            require(snapshot(denied_file) == before, "an explicit deny is never removed or weakened");
        }
        const auto target = root / L"external-target.dll";
        make_file(target, owner);
        const auto target_before = snapshot(target);
        const auto hard_link = root / L"hard-linked-bridge.dll";
        must(CreateHardLinkW(hard_link.c_str(), target.c_str(), nullptr) != FALSE, "cannot create isolated hard link");
        require(!allow_bridge_read(hard_link.wstring(), package, error) && snapshot(target) == target_before,
            "hard-linked DLL is rejected without changing its other pathname's DACL");
        const auto symlink = root / L"symbolic-bridge.dll";
        if (CreateSymbolicLinkW(symlink.c_str(), target.c_str(), SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE)) {
            const auto before = snapshot(target);
            require(!allow_bridge_read(symlink.wstring(), other_package, error) && snapshot(target) == before,
                "symbolic DLL link is rejected without changing its target");
        } else {
            std::cout << "SKIP symbolic file link fixture unavailable (error " << GetLastError() << ")\n";
        }
        const auto external_directory = root / L"external-directory";
        must(std::filesystem::create_directory(external_directory), "cannot create junction target fixture");
        const auto nested_file = external_directory / L"bridge.dll";
        make_file(nested_file, owner);
        const auto nested_before = snapshot(nested_file);
        const auto linked_directory = root / L"linked-directory";
        must(junction(linked_directory, external_directory), "cannot create isolated junction");
        require(!allow_bridge_read((linked_directory / L"bridge.dll").wstring(), package, error) && snapshot(nested_file) == nested_before,
            "an ancestor junction cannot redirect the ACL grant to another directory");
        DWORD handles_before{}, handles_after{};
        must(GetProcessHandleCount(GetCurrentProcess(), &handles_before) != FALSE, "cannot query test handle count");
        bool repeats_ok = true;
        for (int index = 0; index != 128; ++index) {
            repeats_ok = app_container_sid(GetCurrentProcess(), queried, error) && queried.empty() && repeats_ok;
            repeats_ok = allow_bridge_read(file.wstring(), package, error) && repeats_ok;
        }
        must(GetProcessHandleCount(GetCurrentProcess(), &handles_after) != FALSE, "cannot query final test handle count");
        require(repeats_ok && handles_after <= handles_before, "repeated token and ACL queries release every process handle");
        std::cout << "RESULT " << (checks - failures) << " passed, " << failures << " failed\n";
        return failures == 0 ? 0 : 1;
    } catch (const std::exception& error) {
        std::cerr << "Fixture error: " << error.what() << " (Windows error " << GetLastError() << ")\n";
        return 2;
    }
}
