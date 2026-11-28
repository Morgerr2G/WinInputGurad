#pragma once
#include "platform/win32/hook_cleanup.h"
#include <memory>
#include <mutex>
#include <string>
#include <string_view>

namespace yig::win32 {
// One installer thread per connection. The connection serializes start with
// other operations; alive() is read-only once start() has returned.
class HookOwner {
public:
    HookOwner() = default;
    ~HookOwner();
    HookOwner(const HookOwner&) = delete;
    HookOwner& operator=(const HookOwner&) = delete;
    bool start(std::wstring_view library, const HookTarget& target, std::wstring& error);
    bool stop(Deadline deadline) noexcept;
    bool alive() const noexcept;
private:
    struct State;
    std::shared_ptr<State> state_;
    HANDLE thread_{};
    std::timed_mutex cleanup_mutex_;
};
}
