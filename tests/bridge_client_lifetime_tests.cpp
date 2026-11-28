// Exercise the real private connection lifetime; do not substitute its logic.
// CMake links the supporting sources without a second bridge_client.cpp object.
#include "platform/win32/bridge_client.cpp"
#include <iostream>

namespace yig::win32 {
struct BridgeClientLifetimeTest {
    static std::weak_ptr<void> attach(BridgeClient& client, HANDLE section, HANDLE thread) {
        auto state = std::make_shared<BridgeClient::Impl>();
        if (!DuplicateHandle(GetCurrentProcess(), section, GetCurrentProcess(), &state->section,
                0, FALSE, DUPLICATE_SAME_ACCESS) ||
            !DuplicateHandle(GetCurrentProcess(), thread, GetCurrentProcess(), &state->original_thread,
                0, FALSE, DUPLICATE_SAME_ACCESS)) return {};
        state->channel = static_cast<bridge::Channel*>(MapViewOfFile(state->section,
            FILE_MAP_ALL_ACCESS, 0, 0, sizeof(bridge::Channel)));
        if (!state->channel) return {};
        state->target.process = GetCurrentProcessId();
        state->target.thread = GetThreadId(thread);
        const std::weak_ptr<void> lifetime = state;
        client.impl_ = std::move(state);
        return lifetime;
    }
    static bool empty(const BridgeClient& client) {
        return !client.impl_ && client.retired_.empty();
    }
};
}

namespace {
using namespace yig::win32;
int checks{}, failures{};
void require(bool condition, const char* message) {
    ++checks;
    if (!condition) ++failures;
    std::cout << (condition ? "PASS " : "FAIL ") << message << '\n';
}

class WorkingFixture {
public:
    ~WorkingFixture() {
        if (stop_) SetEvent(stop_);
        const bool thread_finished = !thread_ || WaitForSingleObject(thread_, 2000) == WAIT_OBJECT_0;
        if (thread_) CloseHandle(thread_);
        // If the scheduler could not finish this private thread, keep its event
        // valid until this test process exits; never terminate the thread.
        if (stop_ && thread_finished) CloseHandle(stop_);
        if (channel_) UnmapViewOfFile(channel_);
        if (section_) CloseHandle(section_);
    }
    bool start() {
        stop_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        section_ = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE,
            0, sizeof(bridge::Channel), nullptr);
        if (!stop_ || !section_) return false;
        channel_ = static_cast<bridge::Channel*>(MapViewOfFile(section_, FILE_MAP_ALL_ACCESS,
            0, 0, sizeof(bridge::Channel)));
        if (!channel_) return false;
        std::construct_at(channel_);
        InterlockedExchange(&channel_->state, bridge::working);
        thread_ = CreateThread(nullptr, 0, [](void* argument) -> DWORD {
            return WaitForSingleObject(static_cast<HANDLE>(argument), INFINITE) == WAIT_OBJECT_0 ? 0 : 1;
        }, stop_, 0, nullptr);
        return thread_ && WaitForSingleObject(thread_, 0) == WAIT_TIMEOUT;
    }
    bool finish() {
        return SetEvent(stop_) && WaitForSingleObject(thread_, 2000) == WAIT_OBJECT_0;
    }
    LONG callback_state() const {
        return InterlockedCompareExchange(&channel_->state, 0, 0);
    }
    HANDLE section() const { return section_; }
    HANDLE thread() const { return thread_; }
private:
    HANDLE stop_{}, section_{}, thread_{};
    bridge::Channel* channel_{};
};

void test_working_callback_thread_exit(bool retire_while_alive) {
    std::cout << "CASE " << (retire_while_alive ? "retired" : "active") << '\n';
    WorkingFixture fixture;
    const bool started = fixture.start();
    require(started, "creates only a private waiting thread and a real shared Channel mapping");
    if (!started) return;
    BridgeClient client;
    const auto lifetime = BridgeClientLifetimeTest::attach(client, fixture.section(), fixture.thread());
    require(!lifetime.expired(), "production Impl owns duplicated original-thread and mapping handles");
    if (lifetime.expired()) return;
    require(fixture.callback_state() == bridge::working && !client.quiescent(),
            "a live original thread with a working callback is not quiescent");
    if (retire_while_alive) {
        client.disconnect();
        require(!lifetime.expired() && !client.quiescent(),
                "disconnect preserves an executing callback while its original thread is alive");
    }
    const bool finished = fixture.finish();
    require(finished, "the original thread exits normally through its private stop event");
    if (!finished) return;
    require(fixture.callback_state() == bridge::working,
            "the dead thread did not publish complete or mutate the shared callback state");
    require(client.quiescent(), "the signaled original-thread handle proves the working callback has stopped");
    client.disconnect();
    require(lifetime.expired() && BridgeClientLifetimeTest::empty(client),
            "disconnect releases the dead callback's production Impl instead of retaining it forever");
    require(fixture.callback_state() == bridge::working,
            "cleanup does not fake callback completion to make the lifetime assertion pass");
}
}

int main() {
    test_working_callback_thread_exit(false);
    test_working_callback_thread_exit(true);
    std::cout << "RESULT " << checks - failures << " passed, " << failures
              << " failed; private threads and mappings only, no hooks or DLL injection\n";
    return failures ? 1 : 0;
}
