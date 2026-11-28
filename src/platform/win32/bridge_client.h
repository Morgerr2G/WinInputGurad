#pragma once
#include "platform/win32/bridge_protocol.h"
#include "platform/win32/ime_access.h"
#include <memory>
#include <atomic>
#include <mutex>
#include <string>
#include <vector>

namespace yig::win32 {
class BridgeClient {
public:
    BridgeClient();
    ~BridgeClient();
    BridgeClient(const BridgeClient&) = delete;
    BridgeClient& operator=(const BridgeClient&) = delete;
    bool connect(const InputContext&, std::wstring& error);
    std::optional<bridge::Response> request(bridge::Command, std::wstring& error,
        const std::shared_ptr<std::atomic<bool>>& cancelled = {});
    // May be called by the UI while the worker is in SendMessageTimeout.
    void cancel_pending();
    bool quiescent();
    void disconnect();
private:
    friend struct BridgeClientLifetimeTest;
    struct Impl;
    std::mutex mutex_;
    std::shared_ptr<Impl> impl_;
    std::vector<std::shared_ptr<Impl>> retired_;
};
}
