#pragma once
#include "platform/win32/bridge_protocol.h"
#include <string>
#include <string_view>

namespace yig::win32 {
// Owns only our private hook installer, never the target application.
class BridgeHostProcess {
public:
    BridgeHostProcess() = default;
    ~BridgeHostProcess();
    BridgeHostProcess(const BridgeHostProcess&) = delete;
    BridgeHostProcess& operator=(const BridgeHostProcess&) = delete;
    bool start(std::wstring_view directory, HANDLE section, bridge::Channel&, std::wstring& error);
    bool alive() const noexcept;
    void stop() noexcept;
private:
    HANDLE process_{}, stop_{}, job_{};
    bridge::Channel* channel_{};
};
}
