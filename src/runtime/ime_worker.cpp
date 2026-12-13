#include "runtime/ime_worker.h"
#include "platform/win32/search_ime.h"
#include <chrono>
#include <utility>

namespace yig {
ImeWorker::ImeWorker(HWND window, UINT message) : window_(window), message_(message), thread_([this] { loop(); }) {}
ImeWorker::~ImeWorker() { stop(); }
void ImeWorker::stop() {
    {
        std::lock_guard lock(mutex_);
        if (active_cancellation_) active_cancellation_->store(true);
        client_.cancel_pending();
        stopping_ = true; pending_.reset(); results_.clear(); ++serial_;
    }
    condition_.notify_one();
    if (thread_.joinable()) thread_.join();
}
bool ImeWorker::quiescent() { return client_.quiescent(); }
void ImeWorker::submit(win32::InputContext context, Operation operation, bool shell_search) {
    {
        std::lock_guard lock(mutex_);
        if (stopping_) return;
        if (active_cancellation_) active_cancellation_->store(true);
        client_.cancel_pending();
        active_cancellation_ = std::make_shared<std::atomic<bool>>(false);
        results_.clear(); pending_ = Job{context, operation, ++serial_, active_cancellation_, shell_search};
    }
    condition_.notify_one();
}
void ImeWorker::invalidate() {
    {
        std::lock_guard lock(mutex_);
        if (active_cancellation_) active_cancellation_->store(true);
        client_.cancel_pending();
        pending_.reset(); results_.clear(); reset_connection_ = true; ++serial_;
    }
    condition_.notify_one();
}
std::vector<WorkResult> ImeWorker::take_results() {
    std::lock_guard lock(mutex_);
    return std::exchange(results_, {});
}
WorkResult ImeWorker::execute(const Job& job, win32::BridgeClient& client) {
    using namespace win32::bridge;
    WorkResult result{job.operation.token, std::nullopt, Sync::unsynchronized, {}, job.serial};
    const auto valid = [&] { return serial_.load() == job.serial; };
    if (!valid()) return result;
    if (!client.connect(job.context, result.detail)) { result.sync = Sync::unsupported; return result; }
    auto response = client.request(Command::query, result.detail, job.cancelled);
    if (job.shell_search) {
        // The bridge can identify the active profile on the input thread.
        // Its IMM composition and conversion flags cannot describe this XAML editor.
        if (!valid()) return result;
        if (!response || !response->pinyin) {
            result.sync = Sync::unsupported;
            if (result.detail.empty()) result.detail = L"无法确认搜索框正在使用微软拼音";
            return result;
        }
        const auto confirm_pinyin = [&] {
            if (!valid()) return false;
            auto current = client.request(Command::query, result.detail, job.cancelled);
            return valid() && current && current->pinyin;
        };
        result.sync = win32::sync_search_ime(job.context, job.operation, *job.cancelled, confirm_pinyin,
                                             result.observed, result.detail);
        return result;
    }
    const auto observe = [&]() {
        if (!response || response->status != Status::ok || !response->pinyin || !response->conversion_ok || response->composition < 0) {
            if (result.detail.empty()) result.detail = L"当前控件或输入法无法安全控制";
            result.sync = Sync::unsupported;
            return false;
        }
        result.observed = decode_mode(response->open != FALSE, response->conversion);
        return true;
    };
    if (!observe() || !valid()) return result;
    if (!job.operation.desired) { result.sync = Sync::verified; result.detail = L"已读取当前微软拼音状态"; return result; }
    auto decision = decide(*job.operation.desired, *result.observed,
        response->composition == 0 ? Composition::none : Composition::active, job.operation.cancel_allowed);
    if (decision == Decision::wait) { result.sync = Sync::waiting; result.detail = L"等待当前拼音组合结束"; return result; }
    if (decision == Decision::cancel_once) {
        if (!valid()) return result;
        response = client.request(Command::cancel, result.detail, job.cancelled);
        if (!response || response->status != Status::ok || response->composition != 0) {
            result.detail = L"未确认组合已取消；保留目标，未强行切换"; return result;
        }
        if (!valid()) return result;
        response = client.request(Command::query, result.detail, job.cancelled);
        if (!observe() || response->composition != 0) return result;
        decision = decide(*job.operation.desired, *result.observed, Composition::none, false);
    }
    if (decision == Decision::blocked) { result.detail = L"组合状态未知，未执行模式写入"; return result; }
    if (decision == Decision::write) {
        if (!valid()) return result;
        const auto command = *job.operation.desired == Mode::chinese ? Command::chinese : Command::english;
        response = client.request(command, result.detail, job.cancelled);
        if (!response || (response->status != Status::ok && response->status != Status::unverified)) return result;
        // Observe again after the target's message dispatch, never trust the setter echo.
        for (int attempt = 0; attempt < 3 && valid(); ++attempt) {
            if (attempt != 0) std::this_thread::sleep_for(std::chrono::milliseconds(20));
            response = client.request(Command::query, result.detail, job.cancelled);
            if (!observe()) return result;
            if (result.observed == job.operation.desired && response->composition == 0) break;
        }
    }
    if (valid() && result.observed == job.operation.desired) {
        result.sync = Sync::verified; result.detail = L"已读回验证";
    } else result.detail = L"当前窗口未同步；全局目标保持不变";
    return result;
}
void ImeWorker::loop() {
    while (true) {
        std::optional<Job> job;
        bool reset{};
        {
            std::unique_lock lock(mutex_);
            condition_.wait(lock, [&] { return stopping_ || pending_.has_value() || reset_connection_; });
            if (stopping_) break;
            reset = std::exchange(reset_connection_, false);
            job = std::exchange(pending_, std::nullopt);
        }
        if (reset) client_.disconnect();
        if (!job) continue;
        auto result = execute(*job, client_);
        {
            std::lock_guard lock(mutex_);
            if (result.serial != serial_.load()) continue;
            results_.clear(); // At most the newest completion is useful.
            results_.push_back(std::move(result));
        }
        PostMessageW(window_, message_, 0, 0);
    }
    // Pausing retains this worker to observe callbacks that are still running.
    // Detach idle hooks and helpers now, outside the queue mutex, even if stop
    // won the race with a pending reset.
    client_.disconnect();
}
}
