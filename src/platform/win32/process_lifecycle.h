#pragma once
#include <Windows.h>
#include <chrono>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace yig::win32 {
class UniqueHandle {
public:
    explicit UniqueHandle(HANDLE value = nullptr) noexcept : value_(value) {}
    ~UniqueHandle();
    UniqueHandle(UniqueHandle&& other) noexcept;
    UniqueHandle& operator=(UniqueHandle&& other) noexcept;
    UniqueHandle(const UniqueHandle&) = delete;
    UniqueHandle& operator=(const UniqueHandle&) = delete;
    [[nodiscard]] HANDLE get() const noexcept { return value_; }
    explicit operator bool() const noexcept { return value_ && value_ != INVALID_HANDLE_VALUE; }
    HANDLE release() noexcept;
    void reset(HANDLE value = nullptr) noexcept;
private:
    HANDLE value_{};
};

struct ProcessIdentity {
    std::vector<std::byte> user_sid;
    DWORD session{}, integrity{};
    bool elevated{};
    ULONGLONG created{};
    std::wstring executable;
};
// Reads OS identity/privilege metadata only; never reads token credentials.
std::optional<ProcessIdentity> process_identity(HANDLE process, std::wstring& error);
std::optional<ProcessIdentity> current_identity(std::wstring& error);
bool same_user_session(const ProcessIdentity& a, const ProcessIdentity& b) noexcept;
bool same_executable(const ProcessIdentity& a, const ProcessIdentity& b) noexcept;
std::wstring executable_path(std::wstring& error);
std::wstring windows_error(std::wstring_view operation, DWORD error);
std::wstring quote_argument(std::wstring_view argument);

// Move-only. Acquisition and release must occur on the same OS thread. The
// caller must stop all hotkeys/IME work before release or destruction.
class InstanceLease {
public:
    InstanceLease() = default;
    ~InstanceLease();
    InstanceLease(InstanceLease&& other) noexcept;
    InstanceLease& operator=(InstanceLease&& other) noexcept;
    InstanceLease(const InstanceLease&) = delete;
    InstanceLease& operator=(const InstanceLease&) = delete;
    static InstanceLease create(std::wstring& error,
                                std::wstring_view application_id = L"YinputGuard");
    bool acquire(std::chrono::milliseconds timeout, std::wstring& error);
    bool release(std::wstring& error) noexcept;
    [[nodiscard]] bool valid() const noexcept { return static_cast<bool>(mutex_); }
    [[nodiscard]] bool owns_control() const noexcept { return owner_thread_ != 0; }
private:
    UniqueHandle mutex_;
    DWORD owner_thread_{};
};

struct StartupArguments {
    bool startup{};
    bool settings{};
    std::optional<std::wstring> handoff;
    std::wstring error;
};
// Arguments exclude argv[0]. Unknown/duplicate/conflicting arguments fail closed.
StartupArguments parse_startup_arguments(std::span<const std::wstring_view> arguments);
bool valid_handoff_id(std::wstring_view id) noexcept;

// Reads/writes ONLY this application's HKCU Run value. No enumeration of other
// values, no startup task/service, and never invoked implicitly by this module.
enum class StartupState { disabled, current, conflict, unavailable };
struct StartupRegistration {
    StartupState state{StartupState::unavailable};
    std::wstring command;
    std::wstring problem;
    [[nodiscard]] std::optional<bool> enabled() const noexcept {
        if (state == StartupState::disabled) return false;
        if (state == StartupState::current) return true;
        return std::nullopt;
    }
};
StartupRegistration read_startup_registration();
// Explicit user repair only. Rechecks the displayed command immediately before
// replacing it; stale snapshots, malformed values and read failures are refused.
bool repair_startup_registration(std::wstring_view expected_command, std::wstring& error);
// Ordinary checkbox changes still refuse to overwrite/delete a conflicting or
// malformed value. Absence and the exact current command support bool rollback.
std::optional<bool> startup_enabled(std::wstring& error);
bool set_startup_enabled(bool enabled, std::wstring& error);

// Same-user DACL and medium mandatory integrity label, for both elevation levels.
class UserObjectSecurity {
public:
    UserObjectSecurity() = default;
    ~UserObjectSecurity();
    UserObjectSecurity(const UserObjectSecurity&) = delete;
    UserObjectSecurity& operator=(const UserObjectSecurity&) = delete;
    bool initialize(std::wstring& error);
    SECURITY_ATTRIBUTES* attributes() noexcept { return &attributes_; }
private:
    PSECURITY_DESCRIPTOR descriptor_{};
    SECURITY_ATTRIBUTES attributes_{};
};
}
