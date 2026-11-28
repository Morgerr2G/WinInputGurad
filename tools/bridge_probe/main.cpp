#include "protocol.h"
#include "platform/win32/ime_access.h"
#include "platform/win32/process_lifecycle.h"
#include <imm.h>
#include <msctf.h>
#include <wrl/client.h>
#include <array>
#include <chrono>
#include <cstring>
#include <iostream>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace {
using namespace yig::probe;
using namespace std::chrono;
struct Handle {
    HANDLE value{};
    Handle() = default;
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
    ~Handle() { if (value && value != INVALID_HANDLE_VALUE) CloseHandle(value); }
};
struct Mapping {
    Channel* value{};
    ~Mapping() { if (value) UnmapViewOfFile(value); }
};
struct Hook {
    HHOOK value{};
    ~Hook() { if (value) UnhookWindowsHookEx(value); }
};
struct Module {
    HMODULE value{};
    ~Module() { if (value) FreeLibrary(value); }
};
Channel* fixture_channel{};
HANDLE fixture_section{};
LRESULT CALLBACK fixture_proc(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
    if (message == WM_CREATE) {
        fixture_channel->fixture = window;
        fixture_channel->fixture_pid = GetCurrentProcessId();
        fixture_channel->edit = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"", WS_CHILD | WS_VISIBLE | ES_MULTILINE,
            20, 52, 550, 180, window, nullptr, GetModuleHandleW(nullptr), nullptr);
        CreateWindowW(L"STATIC", L"自动化输入法测试：仅使用 nihao 和 a，完成后窗口自动关闭。", WS_CHILD | WS_VISIBLE,
            20, 16, 550, 28, window, nullptr, GetModuleHandleW(nullptr), nullptr);
        ImmAssociateContextEx(fixture_channel->edit, nullptr, IACE_DEFAULT);
        SetPropW(window, channel_property, fixture_section);
        return 0;
    }
    if (message == WM_SETFOCUS) { SetFocus(fixture_channel->edit); return 0; }
    if (message == validate_english) {
        std::array<wchar_t, 16> text{};
        // This reads only the disposable test field, never another application's text.
        GetWindowTextW(fixture_channel->edit, text.data(), static_cast<int>(text.size()));
        return std::wstring_view(text.data()) == L"a" ? 1 : 0;
    }
    if (message == WM_CLOSE || message == WM_TIMER) { DestroyWindow(window); return 0; }
    if (message == WM_DESTROY) { RemovePropW(window, channel_property); PostQuitMessage(0); return 0; }
    return DefWindowProcW(window, message, wparam, lparam);
}

int fixture(HANDLE section, HANDLE ready) {
    Mapping mapping{static_cast<Channel*>(MapViewOfFile(section, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(Channel)))};
    if (!mapping.value || mapping.value->signature != magic) return 3;
    fixture_channel = mapping.value; fixture_section = section;
    const HRESULT initialized = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    if (FAILED(initialized)) return 3;
    WNDCLASSW wc{}; wc.lpfnWndProc = fixture_proc; wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = fixture_class; wc.hCursor = LoadCursorW(nullptr, IDC_IBEAM);
    RegisterClassW(&wc);
    HWND window = CreateWindowW(fixture_class, L"YinputGuard - isolated bridge test", WS_OVERLAPPEDWINDOW,
        CW_USEDEFAULT, CW_USEDEFAULT, 620, 310, nullptr, nullptr, wc.hInstance, nullptr);
    if (!window || !fixture_channel->edit) { CoUninitialize(); return 3; }
    ShowWindow(window, SW_SHOW);
    SetForegroundWindow(window);
    SetFocus(fixture_channel->edit);
    SetTimer(window, 1, 20000, nullptr);
    SetEvent(ready);
    MSG message{};
    while (GetMessageW(&message, nullptr, 0, 0) > 0) {
        TranslateMessage(&message); DispatchMessageW(&message);
    }
    UnregisterClassW(fixture_class, wc.hInstance);
    CoUninitialize();
    return 0;
}

class Session {
public:
    bool start() {
        SECURITY_ATTRIBUTES attributes{sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};
        section_.value = CreateFileMappingW(INVALID_HANDLE_VALUE, &attributes, PAGE_READWRITE, 0, sizeof(Channel), nullptr);
        ready_.value = CreateEventW(&attributes, TRUE, FALSE, nullptr);
        if (!section_.value || !ready_.value) return false;
        mapping_.value = static_cast<Channel*>(MapViewOfFile(section_.value, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(Channel)));
        if (!mapping_.value) return false;
        std::construct_at(mapping_.value);
        mapping_.value->controller_pid = GetCurrentProcessId();
        std::array<wchar_t, 32768> path{};
        const DWORD length = GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
        if (length == 0 || length >= path.size()) return false;
        std::wstring executable(path.data(), length);
        std::wstring command = L"\"" + executable + L"\" --fixture " +
            std::to_wstring(reinterpret_cast<std::uintptr_t>(section_.value)) + L" " +
            std::to_wstring(reinterpret_cast<std::uintptr_t>(ready_.value));
        STARTUPINFOEXW startup{}; startup.StartupInfo.cb = sizeof(startup);
        SIZE_T bytes{};
        InitializeProcThreadAttributeList(nullptr, 1, 0, &bytes);
        std::vector<std::byte> storage(bytes);
        startup.lpAttributeList = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(storage.data());
        if (!InitializeProcThreadAttributeList(startup.lpAttributeList, 1, 0, &bytes)) return false;
        const std::array<HANDLE, 2> inherited{section_.value, ready_.value};
        if (!UpdateProcThreadAttribute(startup.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                const_cast<HANDLE*>(inherited.data()), sizeof(inherited), nullptr, nullptr)) {
            DeleteProcThreadAttributeList(startup.lpAttributeList); return false;
        }
        PROCESS_INFORMATION child{};
        const BOOL created = CreateProcessW(executable.c_str(), command.data(), nullptr, nullptr, TRUE,
            CREATE_NO_WINDOW | EXTENDED_STARTUPINFO_PRESENT, nullptr, nullptr, &startup.StartupInfo, &child);
        DeleteProcThreadAttributeList(startup.lpAttributeList);
        if (!created) return false;
        process_.value = child.hProcess;
        CloseHandle(child.hThread);
        if (WaitForSingleObject(ready_.value, 5000) != WAIT_OBJECT_0) return false;
        const auto& c = *mapping_.value;
        DWORD pid{};
        const DWORD thread = GetWindowThreadProcessId(c.fixture, &pid);
        if (pid != child.dwProcessId || pid != c.fixture_pid || !thread) return false;
        const auto directory = executable.substr(0, executable.find_last_of(L"\\/") + 1);
        module_.value = LoadLibraryExW((directory + L"YinputGuard.ProbeBridge.dll").c_str(), nullptr,
            LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!module_.value) return false;
        const FARPROC address = GetProcAddress(module_.value, "YigProbeHook");
        HOOKPROC procedure{};
        static_assert(sizeof(procedure) == sizeof(address));
        std::memcpy(&procedure, &address, sizeof(procedure));
        if (!procedure) return false;
        hook_.value = SetWindowsHookExW(WH_CALLWNDPROC, procedure, module_.value, thread);
        return hook_.value != nullptr;
    }
    ~Session() {
        if (hook_.value) { UnhookWindowsHookEx(hook_.value); hook_.value = nullptr; }
        if (process_.value) {
            if (mapping_.value && mapping_.value->fixture) PostMessageW(mapping_.value->fixture, WM_CLOSE, 0, 0);
            if (WaitForSingleObject(process_.value, 3000) != WAIT_OBJECT_0) {
                TerminateProcess(process_.value, 3); // Only our own disposable child, never an external target.
                WaitForSingleObject(process_.value, 2000);
            }
        }
    }
    std::optional<Response> request(Command command) {
        if (faulted_) return std::nullopt;
        auto& c = *mapping_.value;
        c.command = command; ++c.sequence; c.deadline = GetTickCount64() + 500; c.response = {};
        InterlockedExchange(&c.state, pending);
        const auto sent = yig::win32::send_bounded(c.fixture, RegisterWindowMessageW(message_name), 0,
            reinterpret_cast<LPARAM>(section_.value), steady_clock::now() + milliseconds(500));
        if (sent.status != yig::win32::Access::ok || InterlockedCompareExchange(&c.state, idle, complete) != complete) {
            // Never recycle the channel while an old request could still be writing it.
            faulted_ = true;
            return std::nullopt;
        }
        return c.response;
    }
    bool focused() const {
        const auto context = yig::win32::foreground_context();
        return context && context->foreground == mapping_.value->fixture && context->focus == mapping_.value->edit;
    }
    HWND window() const { return mapping_.value->fixture; }
    HWND edit() const { return mapping_.value->edit; }
    bool key(WORD code) const {
        if (!focused()) return false;
        for (const int modifier : {VK_CONTROL, VK_MENU, VK_SHIFT, VK_LWIN, VK_RWIN}) {
            if ((GetAsyncKeyState(modifier) & 0x8000) != 0) return false;
        }
        INPUT down{}; down.type = INPUT_KEYBOARD; down.ki.wVk = code;
        INPUT up = down; up.ki.dwFlags = KEYEVENTF_KEYUP;
        const std::array<INPUT, 2> input{down, up};
        return SendInput(static_cast<UINT>(input.size()), const_cast<INPUT*>(input.data()), sizeof(INPUT)) == input.size();
    }
    bool shortcut() const {
        if (!focused()) return false;
        for (const int modifier : {VK_CONTROL, VK_MENU, VK_SHIFT, VK_LWIN, VK_RWIN}) {
            if ((GetAsyncKeyState(modifier) & 0x8000) != 0) return false;
        }
        std::array<INPUT, 6> input{};
        for (auto& value : input) value.type = INPUT_KEYBOARD;
        input[0].ki.wVk = VK_CONTROL;
        for (std::size_t i = 1; i < 5; ++i) input[i].ki.wVk = VK_SPACE;
        input[4].ki.dwFlags = KEYEVENTF_KEYUP;
        input[5].ki.wVk = VK_CONTROL; input[5].ki.dwFlags = KEYEVENTF_KEYUP;
        return SendInput(static_cast<UINT>(input.size()), input.data(), sizeof(INPUT)) == input.size();
    }
private:
    Handle section_, ready_, process_;
    Mapping mapping_;
    Module module_;
    Hook hook_;
    bool faulted_{};
};

void report(const char* stage, const std::optional<Response>& response) {
    if (!response) { std::cout << stage << " transport=failed\n"; return; }
    const auto& r = *response;
    std::cout << stage << " result=" << static_cast<unsigned>(r.result) << " pinyin=" << r.pinyin
        << " open=" << r.open << " conversion_ok=" << r.conversion_ok << " conversion=" << r.conversion
        << " composition_bytes=" << r.composition_bytes << " api_ok=" << r.api_ok << '\n';
    std::cout << stage << " tsf_open=" << r.tsf_open << " tsf_conversion=" << r.tsf_conversion << '\n';
}
bool chinese(const Response& r) { return r.pinyin && r.conversion_ok && r.open && (r.conversion & IME_CMODE_NATIVE) != 0; }
int run(DWORD settle_ms) {
    std::wstring lease_error;
    auto lease = yig::win32::InstanceLease::create(lease_error);
    if (!lease.valid() || !lease.acquire(milliseconds(0), lease_error)) {
        std::cerr << "INCONCLUSIVE another YinputGuard controller is active\n"; return 3;
    }
    Session session;
    if (!session.start()) { std::cerr << "FAIL bridge_fixture_start error=" << GetLastError() << '\n'; return 3; }
    auto result = session.request(Command::query);
    report("query", result);
    if (!result || result->result != Result::ok || !result->pinyin || result->composition_bytes < 0) {
        std::cerr << "FAIL target_thread_cannot_verify_pinyin_and_composition\n"; return 2;
    }
    std::cout << "waiting_for_fixture_focus (15 seconds; keep exclusive interaction with the test window)" << std::endl;
    for (int retry = 0; retry < 150 && !session.focused(); ++retry) Sleep(100);
    if (!session.focused()) { std::cerr << "INCONCLUSIVE fixture_not_focused; no keys sent\n"; return 3; }
    result = session.request(Command::chinese); report("set_chinese", result);
    Sleep(150);
    result = session.request(Command::query); report("settled_chinese", result);
    for (int retry = 0; retry < 10 && result && !chinese(*result); ++retry) {
        Sleep(30); result = session.request(Command::query);
    }
    if (!result || !chinese(*result)) { std::cerr << "FAIL chinese_readback\n"; return 2; }
    for (WORD key : {WORD('N'), WORD('I'), WORD('H'), WORD('A'), WORD('O')}) {
        if (!session.key(key)) { std::cerr << "INCONCLUSIVE focus_or_keyboard_changed\n"; return 3; }
        Sleep(35);
    }
    Sleep(100);
    result = session.request(Command::query); report("composing", result);
    const auto composed_length = yig::win32::send_bounded(session.edit(), WM_GETTEXTLENGTH, 0, 0,
        steady_clock::now() + milliseconds(100));
    std::cout << "fixture_text_length_before_cancel=" << composed_length.value << '\n';
    if (!result || result->composition_bytes <= 0) { std::cerr << "FAIL composition_not_observed\n"; return 2; }
    result = session.request(Command::english); report("guard_active_composition", result);
    if (!result || result->result != Result::composing || result->composition_bytes <= 0 || !chinese(*result)) {
        std::cerr << "FAIL active_composition_must_block_mode_write\n"; return 2;
    }
    std::cout << "PASS active_composition_blocks_mode_write\n";
    if (!RegisterHotKey(nullptr, 1, MOD_CONTROL | MOD_NOREPEAT, VK_SPACE)) {
        std::cerr << "INCONCLUSIVE ctrl_space_conflict error=" << GetLastError() << '\n'; return 3;
    }
    const bool sent = session.shortcut();
    if (!sent) { UnregisterHotKey(nullptr, 1); std::cerr << "INCONCLUSIVE shortcut_not_sent\n"; return 3; }
    unsigned hotkeys = 0;
    const auto hotkey_deadline = steady_clock::now() + milliseconds(180);
    do {
        MSG event{};
        while (PeekMessageW(&event, nullptr, WM_HOTKEY, WM_HOTKEY, PM_REMOVE)) {
            if (event.wParam == 1) ++hotkeys;
        }
        Sleep(5);
    } while (steady_clock::now() < hotkey_deadline && session.focused());
    UnregisterHotKey(nullptr, 1);
    result = session.request(Command::query); report("after_hotkey", result);
    if (!session.focused() || hotkeys != 1 || !result || !chinese(*result) || result->composition_bytes <= 0) {
        std::cerr << "FAIL hotkey_must_deliver_once_without_native_toggle events=" << hotkeys << '\n'; return 2;
    }
    std::cout << "PASS ctrl_space_once_no_native_toggle events=1\n";
    result = session.request(Command::cancel); report("cancel", result);
    for (int retry = 0; retry < 10 && result && result->composition_bytes != 0; ++retry) {
        Sleep(30); result = session.request(Command::query);
    }
    const auto text_length = yig::win32::send_bounded(session.edit(), WM_GETTEXTLENGTH, 0, 0,
        steady_clock::now() + milliseconds(100));
    if (!result || !confirmed_idle(*result) || text_length.status != yig::win32::Access::ok || text_length.value != 0) {
        std::cerr << "FAIL cancel_must_leave_empty_fixture_text\n"; return 2;
    }
    std::cout << "PASS cancellation_confirmed_without_committing_text\n";
    result = session.request(Command::english); report("set_english", result);
    Sleep(settle_ms);
    result = session.request(Command::query); report("settled_english", result);
    for (int retry = 0; retry < 10 && result && chinese(*result); ++retry) {
        Sleep(30); result = session.request(Command::query);
    }
    if (!result || !confirmed_idle(*result) || chinese(*result) || !session.key('A')) {
        std::cerr << "FAIL english_readback_or_focus\n"; return 2;
    }
    Sleep(100);
    const auto validated = yig::win32::send_bounded(session.window(), validate_english, 0, 0,
        steady_clock::now() + milliseconds(100));
    result = session.request(Command::query);
    if (validated.status != yig::win32::Access::ok || validated.value != 1 || !result || !confirmed_idle(*result) || chinese(*result)) {
        std::cerr << "FAIL first_english_key\n"; return 2;
    }
    std::cout << "PASS first_english_key settle_ms=" << settle_ms << "\nRESULT isolated_bridge_flow=PASS\n";
    return 0;
}
}
int wmain(int argc, wchar_t** argv) {
    if (argc == 4 && std::wstring_view(argv[1]) == L"--fixture") {
        try {
            Handle section, ready;
            section.value = reinterpret_cast<HANDLE>(std::stoull(argv[2]));
            ready.value = reinterpret_cast<HANDLE>(std::stoull(argv[3]));
            return fixture(section.value, ready.value);
        } catch (...) { return 3; }
    }
    if (argc == 2 && std::wstring_view(argv[1]) == L"--run-isolated") return run(150);
    if (argc == 4 && std::wstring_view(argv[1]) == L"--run-isolated" && std::wstring_view(argv[2]) == L"--settle-ms") {
        try {
            std::size_t parsed{};
            const unsigned long delay = std::stoul(argv[3], &parsed);
            if (parsed != std::wstring_view(argv[3]).size() || delay > 1000) return 1;
            return run(static_cast<DWORD>(delay));
        } catch (...) { return 1; }
    }
    std::cout << "BridgeProbe --run-isolated [--settle-ms 0..1000]\n"
                 "Creates its own temporary input window and loads the probe DLL ONLY there.\n"
                 "Types fixed test keys with best-effort focus checks; use exclusive desktop interaction.\n"
                 "SendInput and global-hotkey registration are not isolated from this desktop. No arbitrary PID/HWND accepted.\n";
    return argc == 1 ? 0 : 1;
}
