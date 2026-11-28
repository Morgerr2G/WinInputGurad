#include "platform/win32/bridge_host_process.h"
#include <array>
#include <vector>

namespace yig::win32 {
namespace {
struct Handle {
    HANDLE value{};
    ~Handle() { if (value) CloseHandle(value); }
};
struct Attributes {
    std::vector<std::byte> storage;
    LPPROC_THREAD_ATTRIBUTE_LIST value{};
    ~Attributes() { if (value) DeleteProcThreadAttributeList(value); }
    bool initialize() {
        SIZE_T bytes{};
        InitializeProcThreadAttributeList(nullptr, 2, 0, &bytes);
        if (!bytes) return false;
        storage.resize(bytes);
        auto* list = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(storage.data());
        if (!InitializeProcThreadAttributeList(list, 2, 0, &bytes)) return false;
        value = list;
        return true;
    }
};
}
BridgeHostProcess::~BridgeHostProcess() { stop(); }
bool BridgeHostProcess::alive() const noexcept {
    return process_ && WaitForSingleObject(process_, 0) == WAIT_TIMEOUT;
}
void BridgeHostProcess::stop() noexcept {
    if (channel_) InterlockedExchange(&channel_->valid, 0);
    if (stop_) SetEvent(stop_);
    if (process_) WaitForSingleObject(process_, 500);
    // Atomic job assignment at creation also cleans up a helper if the parent
    // crashes during startup. Closing this job can kill only our own helper.
    if (job_) { CloseHandle(job_); job_ = nullptr; }
    if (process_) { WaitForSingleObject(process_, 200); CloseHandle(process_); process_ = nullptr; }
    if (stop_) { CloseHandle(stop_); stop_ = nullptr; }
    channel_ = nullptr;
}
bool BridgeHostProcess::start(std::wstring_view directory, HANDLE section, bridge::Channel& channel,
                              std::wstring& error) {
    stop();
    channel_ = &channel;
    const auto fail = [&](std::wstring_view message, DWORD code) {
        error = std::wstring(message) + L"（" + std::to_wstring(code) + L"）";
        stop();
        return false;
    };
    const std::wstring helper = std::wstring(directory) + L"YinputGuard.BridgeHost32.exe";
    DWORD binary_type{};
    if (!GetBinaryTypeW(helper.c_str(), &binary_type))
        return fail(L"无法读取 32 位辅助程序，请保留完整发布目录", GetLastError());
    if (binary_type != SCS_32BIT_BINARY) return fail(L"32 位辅助程序架构不匹配", ERROR_BAD_EXE_FORMAT);

    Handle shared, controller, ready, inherited_stop;
    SECURITY_ATTRIBUTES security{sizeof(security), nullptr, TRUE};
    ready.value = CreateEventW(&security, TRUE, FALSE, nullptr);
    stop_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!ready.value || !stop_) return fail(L"无法建立辅助程序事件", GetLastError());
    if (!DuplicateHandle(GetCurrentProcess(), section, GetCurrentProcess(), &shared.value, 0, TRUE, DUPLICATE_SAME_ACCESS) ||
        !DuplicateHandle(GetCurrentProcess(), GetCurrentProcess(), GetCurrentProcess(), &controller.value,
            PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, TRUE, 0) ||
        !DuplicateHandle(GetCurrentProcess(), stop_, GetCurrentProcess(), &inherited_stop.value, SYNCHRONIZE, TRUE, 0))
        return fail(L"无法建立辅助程序私有通道", GetLastError());

    job_ = CreateJobObjectW(nullptr, nullptr);
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (!job_ || !SetInformationJobObject(job_, JobObjectExtendedLimitInformation, &limits, sizeof(limits)))
        return fail(L"无法建立辅助程序生命周期保护", GetLastError());
    std::array handles{shared.value, controller.value, ready.value, inherited_stop.value};
    Attributes attributes;
    if (!attributes.initialize() ||
        !UpdateProcThreadAttribute(attributes.value, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
            handles.data(), sizeof(handles), nullptr, nullptr) ||
        !UpdateProcThreadAttribute(attributes.value, 0, PROC_THREAD_ATTRIBUTE_JOB_LIST,
            &job_, sizeof(job_), nullptr, nullptr))
        return fail(L"无法限制辅助程序继承句柄", GetLastError());
    std::wstring command = L"\"" + helper + L"\" --bridge";
    for (const auto handle : handles)
        command += L" " + std::to_wstring(static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(handle)));
    STARTUPINFOEXW startup{};
    startup.StartupInfo.cb = sizeof(startup);
    startup.StartupInfo.dwFlags = STARTF_USESHOWWINDOW;
    startup.StartupInfo.wShowWindow = SW_HIDE;
    startup.lpAttributeList = attributes.value;
    PROCESS_INFORMATION process{};
    const std::wstring working_directory(directory);
    if (!CreateProcessW(helper.c_str(), command.data(), nullptr, nullptr, TRUE,
        CREATE_NO_WINDOW | EXTENDED_STARTUPINFO_PRESENT, nullptr, working_directory.c_str(),
        &startup.StartupInfo, &process)) return fail(L"无法启动 32 位辅助程序", GetLastError());
    process_ = process.hProcess;
    CloseHandle(process.hThread);
    const std::array wait{ready.value, process_};
    const DWORD result = WaitForMultipleObjects(static_cast<DWORD>(wait.size()), wait.data(), FALSE, 2000);
    if (result != WAIT_OBJECT_0 ||
        InterlockedCompareExchange(&channel.helper_state, 0, 0) != bridge::host_ready || !alive()) {
        const DWORD code = channel.helper_error ? channel.helper_error :
            result == WAIT_TIMEOUT ? ERROR_TIMEOUT : ERROR_PROCESS_ABORTED;
        return fail(L"32 位桥接未能就绪", code);
    }
    return true;
}
}
