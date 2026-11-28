#include "platform/win32/bridge_protocol.h"
#include "platform/win32/hook_cleanup.h"
#include <shellapi.h>
#include <array>
#include <cstring>
#include <limits>
#include <string>
#include <string_view>

namespace {
using namespace yig::win32::bridge;
static_assert(sizeof(void*) == 4, "The hook installer must be built as x86");
struct Handle {
    HANDLE value{};
    ~Handle() { if (value) CloseHandle(value); }
};
struct Library {
    HMODULE value{};
    ~Library() { if (value) FreeLibrary(value); }
};
struct Hook {
    HHOOK value{};
    HMODULE& library;
    yig::win32::HookTarget target{};
    ~Hook() {
        if (!yig::win32::unhook_and_wake(value, library, target,
                std::chrono::steady_clock::now() + std::chrono::milliseconds(50))) {
            // The helper is exiting. Let process teardown release this DLL;
            // never explicitly unload it while its hook could still be live.
            library = nullptr;
        }
    }
};
struct Mapping {
    Channel* value{};
    ~Mapping() { if (value) UnmapViewOfFile(value); }
};
std::wstring directory() {
    std::array<wchar_t, 32768> path{};
    const auto count = GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
    if (!count || count >= path.size()) return {};
    const std::wstring executable(path.data(), count);
    return executable.substr(0, executable.find_last_of(L"\\/") + 1);
}
bool valid_controller(HANDLE process, const Channel& channel, const std::wstring& folder) {
    if (GetProcessId(process) != channel.controller_pid || WaitForSingleObject(process, 0) != WAIT_TIMEOUT) return false;
    DWORD own_session{}, parent_session{};
    if (!ProcessIdToSessionId(GetCurrentProcessId(), &own_session) ||
        !ProcessIdToSessionId(channel.controller_pid, &parent_session) || own_session != parent_session) return false;
    std::array<wchar_t, 32768> path{};
    DWORD length = static_cast<DWORD>(path.size());
    if (!QueryFullProcessImageNameW(process, 0, path.data(), &length)) return false;
    const auto expected = folder + L"YinputGuard.exe";
    return CompareStringOrdinal(expected.c_str(), -1, path.data(), -1, TRUE) == CSTR_EQUAL;
}
int run(const std::array<HANDLE, 4>& arguments) {
    Handle section{arguments[0]}, controller{arguments[1]}, ready{arguments[2]}, stop{arguments[3]};
    Mapping mapping{static_cast<Channel*>(MapViewOfFile(section.value, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(Channel)))};
    if (!mapping.value) { SetEvent(ready.value); return 3; }
    auto& channel = *mapping.value;
    const auto fail = [&](DWORD error) {
        channel.helper_error = error;
        InterlockedExchange(&channel.valid, 0);
        InterlockedExchange(&channel.helper_state, host_failed);
        SetEvent(ready.value);
        return 3;
    };
    const auto folder = directory();
    if (channel.magic != signature || channel.version != protocol_version || folder.empty() ||
        !valid_controller(controller.value, channel, folder)) return fail(ERROR_ACCESS_DENIED);
    Handle target{OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, channel.target_pid)};
    USHORT machine{}, native{};
    DWORD window_pid{};
    if (!target.value || !IsWow64Process2(target.value, &machine, &native) ||
        machine != IMAGE_FILE_MACHINE_I386 || native != IMAGE_FILE_MACHINE_AMD64 ||
        GetWindowThreadProcessId(decode_window(channel.focus), &window_pid) != channel.target_thread ||
        window_pid != channel.target_pid || channel.target_pid == GetCurrentProcessId()) return fail(ERROR_INVALID_PARAMETER);
    Handle target_thread{OpenThread(SYNCHRONIZE | THREAD_QUERY_LIMITED_INFORMATION, FALSE, channel.target_thread)};
    if (!target_thread.value || GetProcessIdOfThread(target_thread.value) != channel.target_pid ||
        WaitForSingleObject(target_thread.value, 0) != WAIT_TIMEOUT) return fail(ERROR_INVALID_THREAD_ID);
    if (WaitForSingleObject(stop.value, 0) != WAIT_TIMEOUT ||
        InterlockedCompareExchange(&channel.valid, 0, 0) == 0) return fail(ERROR_CANCELLED);
    Library library{LoadLibraryExW((folder + L"YinputGuard.ImeBridge32.dll").c_str(), nullptr,
        LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32)};
    if (!library.value) return fail(GetLastError());
    const auto symbol = GetProcAddress(library.value, "YigImeHook");
    HOOKPROC procedure{};
    static_assert(sizeof(procedure) == sizeof(symbol));
    std::memcpy(&procedure, &symbol, sizeof(procedure));
    if (!procedure) return fail(ERROR_PROC_NOT_FOUND);
    Hook hook{SetWindowsHookExW(WH_CALLWNDPROC, procedure, library.value, channel.target_thread),
        library.value, {decode_window(channel.focus), decode_window(channel.foreground),
            channel.target_pid, channel.target_thread, target_thread.value}};
    if (!hook.value) return fail(GetLastError());
    InterlockedExchange(&channel.helper_state, host_ready);
    SetEvent(ready.value);
    const std::array wait{controller.value, stop.value, target.value};
    bool quit{};
    while (!quit) {
        const DWORD result = MsgWaitForMultipleObjects(static_cast<DWORD>(wait.size()), wait.data(), FALSE,
            INFINITE, QS_ALLINPUT);
        if (result != WAIT_OBJECT_0 + wait.size()) break;
        MSG message{};
        while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
            if (message.message == WM_QUIT) { quit = true; break; }
            TranslateMessage(&message);
            DispatchMessageW(&message);
        }
    }
    InterlockedExchange(&channel.valid, 0);
    InterlockedExchange(&channel.helper_state, host_stopped);
    return 0;
}
}
int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int) {
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
    int count{};
    auto** argv = CommandLineToArgvW(GetCommandLineW(), &count);
    if (!argv) return 2;
    std::array<HANDLE, 4> handles{};
    bool valid = count == 6 && std::wstring_view(argv[1]) == L"--bridge";
    try {
        for (std::size_t index = 0; valid && index < handles.size(); ++index) {
            const std::wstring_view text(argv[index + 2]);
            if (text.empty() || text.find_first_not_of(L"0123456789") != std::wstring_view::npos) { valid = false; break; }
            std::size_t used{};
            const auto value = std::stoull(std::wstring(text), &used);
            if (used != text.size() || !value || value >= (std::numeric_limits<std::uint32_t>::max)()) { valid = false; break; }
            handles[index] = reinterpret_cast<HANDLE>(static_cast<std::uintptr_t>(value));
        }
    } catch (...) { valid = false; }
    LocalFree(argv);
    if (!valid) return 2;
    try { return run(handles); } catch (...) { return 3; }
}
