#include "platform/win32/bridge_client.h"
#include "platform/win32/bridge_host_process.h"
#include <bcrypt.h>
#include <array>
#include <cstring>
#include <algorithm>
#include <utility>

namespace yig::win32 {
struct BridgeClient::Impl {
    InputContext target{};
    HANDLE process{}, section{}, remote_section{};
    bridge::Channel* channel{};
    HHOOK hook{};
    HMODULE module{};
    BridgeHostProcess host;
    bool uses_host{};
    bool failed{};
    ~Impl() {
        if (channel) InterlockedExchange(&channel->valid, 0);
        host.stop();
        if (hook) UnhookWindowsHookEx(hook);
        if (remote_section && process) {
            HANDLE local{};
            if (DuplicateHandle(process, remote_section, GetCurrentProcess(), &local, 0, FALSE,
                                DUPLICATE_CLOSE_SOURCE | DUPLICATE_SAME_ACCESS)) CloseHandle(local);
        }
        if (channel) UnmapViewOfFile(channel);
        if (section) CloseHandle(section);
        if (process) CloseHandle(process);
        if (module) FreeLibrary(module);
    }
};
BridgeClient::BridgeClient() = default;
BridgeClient::~BridgeClient() { disconnect(); }
void BridgeClient::cancel_pending() {
    std::lock_guard lock(mutex_);
    if (impl_) InterlockedExchange(&impl_->channel->valid, 0);
    for (const auto& state : retired_) InterlockedExchange(&state->channel->valid, 0);
}
bool BridgeClient::quiescent() {
    std::lock_guard lock(mutex_);
    const auto working = [](const auto& state) {
        return InterlockedCompareExchange(&state->channel->state, 0, 0) == bridge::working;
    };
    // Called from the UI during handoff. Observe only: destroying a completed
    // connection may wait for its helper and must stay on the worker path.
    return (!impl_ || !working(impl_)) && std::none_of(retired_.begin(), retired_.end(), working);
}
void BridgeClient::disconnect() {
    std::vector<std::shared_ptr<Impl>> released;
    {
        std::lock_guard lock(mutex_);
        if (impl_) {
            InterlockedExchange(&impl_->channel->valid, 0);
            // Keep a timed-out, executing callback observable until it finishes.
            if (InterlockedCompareExchange(&impl_->channel->state, 0, 0) == bridge::working)
                retired_.push_back(std::move(impl_));
            else released.push_back(std::move(impl_));
        }
        for (auto iterator = retired_.begin(); iterator != retired_.end();) {
            if (InterlockedCompareExchange(&(*iterator)->channel->state, 0, 0) == bridge::working) {
                ++iterator;
            } else {
                released.push_back(std::move(*iterator));
                iterator = retired_.erase(iterator);
            }
        }
    }
    // The mutex is released before helper stop/join. cancel_pending() remains
    // available to the UI even when a helper has stopped responding.
}
bool BridgeClient::connect(const InputContext& context, std::wstring& error) {
    error.clear();
    {
        std::lock_guard lock(mutex_);
        if (impl_ && !impl_->failed && impl_->target.focus == context.focus && impl_->target.thread == context.thread &&
            impl_->target.foreground == context.foreground && impl_->target.process == context.process &&
            impl_->target.layout == context.layout && (!impl_->uses_host || impl_->host.alive())) return true;
    }
    disconnect();
    if (context.process == GetCurrentProcessId()) { error = L"工具自身窗口不受控制"; return false; }
    auto state = std::make_shared<Impl>(); state->target = context;
    state->process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_DUP_HANDLE, FALSE, context.process);
    if (!state->process) { error = L"无法访问目标进程（权限不足或受保护）"; return false; }
    USHORT process_machine{}, native_machine{};
    if (!IsWow64Process2(state->process, &process_machine, &native_machine) ||
        native_machine != IMAGE_FILE_MACHINE_AMD64 ||
        (process_machine != IMAGE_FILE_MACHINE_UNKNOWN && process_machine != IMAGE_FILE_MACHINE_I386)) {
        error = L"当前版本支持 x86 和 x64 应用；目标架构不受支持"; return false;
    }
    state->uses_host = process_machine == IMAGE_FILE_MACHINE_I386;
    std::array<wchar_t, 32768> executable{};
    const DWORD length = GetModuleFileNameW(nullptr, executable.data(), static_cast<DWORD>(executable.size()));
    if (!length || length >= executable.size()) { error = L"无法确定程序目录"; return false; }
    const std::wstring path(executable.data(), length);
    const auto directory = path.substr(0, path.find_last_of(L"\\/") + 1);
    state->section = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(bridge::Channel), nullptr);
    if (!state->section) { error = L"无法建立桥接通道"; return false; }
    state->channel = static_cast<bridge::Channel*>(MapViewOfFile(state->section, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(bridge::Channel)));
    if (!state->channel) { error = L"无法映射桥接通道"; return false; }
    std::construct_at(state->channel);
    auto& channel = *state->channel;
    channel.controller_pid = GetCurrentProcessId(); channel.target_pid = context.process; channel.target_thread = context.thread;
    channel.foreground = bridge::encode_window(context.foreground); channel.focus = bridge::encode_window(context.focus);
    if (BCryptGenRandom(nullptr, reinterpret_cast<PUCHAR>(&channel.cookie), sizeof(channel.cookie), BCRYPT_USE_SYSTEM_PREFERRED_RNG) < 0) {
        error = L"无法初始化通道标识"; return false;
    }
    if (!DuplicateHandle(GetCurrentProcess(), state->section, state->process, &state->remote_section, 0, FALSE, DUPLICATE_SAME_ACCESS)) {
        error = L"目标不允许建立桥接通道"; return false;
    }
    if (state->uses_host) {
        if (!state->host.start(directory, state->section, channel, error)) return false;
    } else {
        const auto library = directory + L"YinputGuard.ImeBridge.dll";
        state->module = LoadLibraryExW(library.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!state->module) { error = L"无法加载 YinputGuard.ImeBridge.dll"; return false; }
        const auto symbol = GetProcAddress(state->module, "YigImeHook");
        HOOKPROC procedure{}; static_assert(sizeof(procedure) == sizeof(symbol));
        std::memcpy(&procedure, &symbol, sizeof(procedure));
        if (!procedure) { error = L"桥接版本不匹配"; return false; }
        state->hook = SetWindowsHookExW(WH_CALLWNDPROC, procedure, state->module, context.thread);
        if (!state->hook) { error = L"无法连接目标输入线程"; return false; }
    }
    { std::lock_guard lock(mutex_); impl_ = std::move(state); }
    return true;
}
std::optional<bridge::Response> BridgeClient::request(bridge::Command command, std::wstring& error,
    const std::shared_ptr<std::atomic<bool>>& cancelled) {
    std::unique_lock lock(mutex_);
    if (cancelled && cancelled->load()) { error = L"操作已撤销"; return std::nullopt; }
    const auto retained = impl_;
    if (!retained || retained->failed) { error = L"桥接通道不可用"; return std::nullopt; }
    auto& state = *retained;
    if (state.uses_host && !state.host.alive()) {
        InterlockedExchange(&state.channel->valid, 0);
        state.failed = true;
        error = L"32 位辅助程序已退出，等待重新连接";
        return std::nullopt;
    }
    const auto current = foreground_context();
    if (!current || current->focus != state.target.focus || current->thread != state.target.thread ||
        current->process != state.target.process || current->layout != state.target.layout ||
        current->foreground != state.target.foreground) { error = L"输入焦点已改变"; return std::nullopt; }
    auto& channel = *state.channel;
    channel.command = command; channel.deadline = GetTickCount64() + 250; ++channel.sequence; channel.response = {};
    InterlockedExchange(&channel.valid, 1);
    InterlockedExchange(&channel.state, bridge::pending);
    lock.unlock();
    const auto result = send_bounded(state.target.focus, RegisterWindowMessageW(bridge::message_name), channel.cookie,
        reinterpret_cast<LPARAM>(state.remote_section), std::chrono::steady_clock::now() + std::chrono::milliseconds(250));
    if (result.status != Access::ok || InterlockedCompareExchange(&channel.state, bridge::idle, bridge::complete) != bridge::complete) {
        InterlockedExchange(&channel.valid, 0);
        state.failed = true;
        error = L"输入法操作超时或目标拒绝响应";
        return std::nullopt;
    }
    if ((cancelled && cancelled->load()) || InterlockedCompareExchange(&channel.valid, 0, 0) == 0) {
        error = L"操作已撤销"; return std::nullopt;
    }
    return channel.response;
}
}
