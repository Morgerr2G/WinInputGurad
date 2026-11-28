#pragma once
#include "core/policy.h"
#include "platform/win32/bridge_client.h"
#include <atomic>
#include <condition_variable>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace yig {
struct WorkResult {
    Token token;
    std::optional<Mode> observed;
    Sync sync{Sync::unsynchronized};
    std::wstring detail;
    std::uint64_t serial{};
};
class ImeWorker {
public:
    ImeWorker(HWND notification_window, UINT notification_message);
    ~ImeWorker();
    void submit(win32::InputContext context, Operation operation, bool shell_search = false);
    void invalidate();
    void stop();
    bool quiescent();
    std::vector<WorkResult> take_results();
private:
    struct Job {
        win32::InputContext context;
        Operation operation;
        std::uint64_t serial{};
        std::shared_ptr<std::atomic<bool>> cancelled;
        bool shell_search{};
    };
    WorkResult execute(const Job& job, win32::BridgeClient& bridge);
    void loop();
    HWND window_{}; UINT message_{};
    std::mutex mutex_;
    std::condition_variable condition_;
    std::optional<Job> pending_;
    std::vector<WorkResult> results_;
    std::atomic<std::uint64_t> serial_{};
    std::shared_ptr<std::atomic<bool>> active_cancellation_;
    bool stopping_{};
    bool reset_connection_{};
    win32::BridgeClient client_;
    std::thread thread_;
};
}
