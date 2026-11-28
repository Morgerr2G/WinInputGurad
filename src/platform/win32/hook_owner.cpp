#include "platform/win32/hook_owner.h"
#include <process.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <limits>

namespace yig::win32 {
namespace {
DWORD wait_budget(Deadline deadline) noexcept {
    const auto remaining = std::chrono::ceil<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()).count();
    if (remaining <= 0) return 0;
    return static_cast<DWORD>((std::min)(remaining,
        static_cast<decltype(remaining)>((std::numeric_limits<DWORD>::max)() - 1)));
}
}

struct HookOwner::State {
    std::wstring library;
    HookTarget target{};
    HANDLE ready{}, stop{};
    std::atomic<DWORD> startup_error{ERROR_IO_PENDING};
    std::atomic<HMODULE> retained_module{};
    std::atomic<bool> needs_wake{};
    ~State() {
        if (target.original_thread) CloseHandle(target.original_thread);
        if (ready) CloseHandle(ready);
        if (stop) CloseHandle(stop);
        // A caller that timed out can disappear before this thread returns.
        // Never unload a failed hook's retained module from this destructor:
        // the installer thread may still be executing its final CRT teardown.
    }
    bool stopping() const noexcept {
        return WaitForSingleObject(stop, 0) != WAIT_TIMEOUT ||
            WaitForSingleObject(target.original_thread, 0) != WAIT_TIMEOUT;
    }
    static unsigned __stdcall run(void* argument) noexcept {
        auto parameter = std::unique_ptr<std::shared_ptr<State>>(static_cast<std::shared_ptr<State>*>(argument));
        auto state = std::move(*parameter);
        parameter.reset();
        HMODULE module{};
        HHOOK hook{};
        DWORD error = ERROR_CANCELLED;
        if (!state->stopping()) {
            module = LoadLibraryExW(state->library.c_str(), nullptr,
                LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
            error = module ? ERROR_SUCCESS : GetLastError();
        }
        if (module && !state->stopping()) {
            const auto symbol = GetProcAddress(module, "YigImeHook");
            HOOKPROC procedure{};
            static_assert(sizeof(procedure) == sizeof(symbol));
            std::memcpy(&procedure, &symbol, sizeof(procedure));
            if (procedure) {
                hook = SetWindowsHookExW(WH_CALLWNDPROC, procedure, module, state->target.thread);
                error = hook ? ERROR_SUCCESS : GetLastError();
            } else error = ERROR_PROC_NOT_FOUND;
        } else if (module) error = ERROR_CANCELLED;
        if (!hook && error == ERROR_SUCCESS) error = ERROR_GEN_FAILURE;
        state->startup_error.store(error, std::memory_order_release);
        SetEvent(state->ready);
        if (hook) {
            const std::array wait{state->stop, state->target.original_thread};
            WaitForMultipleObjects(static_cast<DWORD>(wait.size()), wait.data(), FALSE, INFINITE);
        }
        if (!unhook_and_wake(hook, module, state->target,
                std::chrono::steady_clock::now() + std::chrono::milliseconds(50))) {
            state->retained_module.store(module, std::memory_order_release);
            state->needs_wake.store(true, std::memory_order_release);
        }
        // The installer actually exits here. stop() waits on its thread HANDLE,
        // because an early 'done' event would precede Windows hook/TLS cleanup.
        return 0;
    }
};

HookOwner::~HookOwner() {
    stop(std::chrono::steady_clock::now() + std::chrono::milliseconds(100));
    if (thread_) CloseHandle(thread_);
}

bool HookOwner::start(std::wstring_view library, const HookTarget& target, std::wstring& error) {
    error.clear();
    if (state_ || thread_) { error = L"桥接安装线程已存在，需先完成回收"; return false; }
    if (!target.original_thread || !target.process || !target.thread || library.empty() ||
        GetThreadId(target.original_thread) != target.thread ||
        GetProcessIdOfThread(target.original_thread) != target.process ||
        WaitForSingleObject(target.original_thread, 0) != WAIT_TIMEOUT) {
        error = L"目标输入线程已退出或归属已改变";
        return false;
    }
    auto state = std::make_shared<State>();
    state->library = library;
    state->target = target;
    state->target.original_thread = nullptr;
    if (!DuplicateHandle(GetCurrentProcess(), target.original_thread, GetCurrentProcess(),
            &state->target.original_thread, 0, FALSE, DUPLICATE_SAME_ACCESS)) {
        error = L"无法保留目标线程身份";
        return false;
    }
    state->ready = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    state->stop = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!state->ready || !state->stop) { error = L"无法创建桥接线程事件"; return false; }
    auto parameter = std::make_unique<std::shared_ptr<State>>(state);
    const auto thread = _beginthreadex(nullptr, 0, State::run, parameter.get(), 0, nullptr);
    if (!thread) { error = L"无法启动桥接安装线程"; return false; }
    parameter.release();
    state_ = std::move(state);
    thread_ = reinterpret_cast<HANDLE>(thread);
    const std::array wait{state_->ready, thread_};
    const DWORD result = WaitForMultipleObjects(static_cast<DWORD>(wait.size()), wait.data(), FALSE, 2000);
    const DWORD startup_error = state_->startup_error.load(std::memory_order_acquire);
    if (result != WAIT_OBJECT_0 || startup_error != ERROR_SUCCESS || !alive()) {
        error = L"桥接安装线程未能就绪（" + std::to_wstring(
            result == WAIT_TIMEOUT ? ERROR_TIMEOUT : startup_error == ERROR_SUCCESS ? ERROR_PROCESS_ABORTED : startup_error) + L"）";
        stop(std::chrono::steady_clock::now() + std::chrono::milliseconds(100));
        return false;
    }
    return true;
}

bool HookOwner::alive() const noexcept {
    return thread_ && state_ && state_->startup_error.load(std::memory_order_acquire) == ERROR_SUCCESS &&
        WaitForSingleObject(thread_, 0) == WAIT_TIMEOUT && WaitForSingleObject(state_->stop, 0) == WAIT_TIMEOUT;
}

bool HookOwner::stop(Deadline deadline) noexcept {
    if (!thread_) return true;
    SetEvent(state_->stop);
    if (WaitForSingleObject(thread_, wait_budget(deadline)) != WAIT_OBJECT_0) return false;
    std::unique_lock lock(cleanup_mutex_, std::defer_lock);
    if (!lock.try_lock() && !lock.try_lock_until(deadline)) return false;
    if (const auto module = state_->retained_module.exchange(nullptr, std::memory_order_acq_rel)) {
        // Thread termination proves its remaining hooks cannot execute. This
        // is local release only, never FreeLibrary in a target application.
        if (!FreeLibrary(module)) {
            state_->retained_module.store(module, std::memory_order_release);
            return false;
        }
    }
    if (state_->needs_wake.exchange(false, std::memory_order_acq_rel)) wake_hook_target(state_->target, deadline);
    return true;
}
}
