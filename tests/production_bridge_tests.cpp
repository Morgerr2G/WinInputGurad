#include "bridge_fixture.h"
#ifndef YIG_FIXTURE_ONLY
#include "platform/win32/bridge_client.h"
#include "platform/win32/process_lifecycle.h"
#include "runtime/ime_worker.h"
#endif
#include <imm.h>
#include <msctf.h>
#include <wrl/client.h>
#include <array>
#include <atomic>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <memory>
#include <limits>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

// This executable is deliberately named YinputGuard.exe in a private test
// directory. A copy named YinputGuard.Fixture.exe runs its disposable child.
// No arbitrary PID/HWND is accepted. Default tests never read text or send input.
// --interactive alone types fixed test keys and inspects only its own EDIT.
namespace {
using namespace std::chrono;
#ifndef YIG_FIXTURE_ONLY
using namespace yig;
using namespace yig::win32;
#endif
using namespace yig::test;
using Microsoft::WRL::ComPtr;
constexpr UINT focus_edit = WM_APP + 71;
constexpr UINT block_dispatch = WM_APP + 73;
constexpr UINT worker_notification = WM_APP + 74;
constexpr UINT clear_fixture_edit = WM_APP + 75;
constexpr UINT validate_fixture_a = WM_APP + 76;
constexpr UINT fixture_text_length = WM_APP + 77;
constexpr GUID pinyin_class{0x81d4e9c9, 0x1d3b, 0x41bc, {0x9e, 0x6c, 0x4b, 0x40, 0xbf, 0x79, 0xe3, 0x5e}};
constexpr GUID pinyin_profile{0xfa550b04, 0x5ad7, 0x411f, {0xa5, 0xac, 0xca, 0x03, 0x8e, 0xc5, 0x15, 0xd7}};

struct Handle {
    HANDLE value{};
    Handle() = default;
    explicit Handle(HANDLE handle) : value(handle) {}
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
    ~Handle() { if (value && value != INVALID_HANDLE_VALUE) CloseHandle(value); }
};
struct FixtureMap {
    FixtureChannel* value{};
    ~FixtureMap() { if (value) UnmapViewOfFile(value); }
};
struct FixtureRuntime {
    FixtureChannel* channel{};
    HANDLE blocked{}, waiting{}, release{};
    unsigned active_edit{};
};
FixtureRuntime* fixture_runtime{};

Snapshot independent_snapshot(HWND edit) {
    Snapshot sample;
    ComPtr<ITfInputProcessorProfileMgr> profiles;
    TF_INPUTPROCESSORPROFILE profile{};
    if (SUCCEEDED(CoCreateInstance(CLSID_TF_InputProcessorProfiles, nullptr, CLSCTX_INPROC_SERVER,
                                   IID_PPV_ARGS(&profiles))) &&
        profiles->GetActiveProfile(GUID_TFCAT_TIP_KEYBOARD, &profile) == S_OK) {
        sample.pinyin = profile.langid == 0x0804 && IsEqualGUID(profile.clsid, pinyin_class) &&
            IsEqualGUID(profile.guidProfile, pinyin_profile);
    }
    const HIMC context = ImmGetContext(edit);
    if (context) {
        sample.open = ImmGetOpenStatus(context);
        sample.conversion_ok = ImmGetConversionStatus(context, &sample.conversion, &sample.sentence);
        // Query the length only. No composition/committed text buffer is read.
        sample.composition_bytes = ImmGetCompositionStringW(context, GCS_COMPSTR, nullptr, 0);
        ImmReleaseContext(edit, context);
    }
    return sample;
}

LRESULT CALLBACK fixture_proc(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
    auto& runtime = *fixture_runtime;
    auto& channel = *runtime.channel;
    if (message == WM_CREATE) {
        channel.window = fixture_encode(window);
        channel.pid = GetCurrentProcessId();
        channel.thread = GetCurrentThreadId();
        for (unsigned index = 0; index < 2; ++index) {
            const auto edit = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"",
                WS_CHILD | WS_VISIBLE | ES_MULTILINE, 16, 48 + static_cast<int>(index) * 100, 480, 80,
                window, nullptr, GetModuleHandleW(nullptr), nullptr);
            channel.edits[index] = fixture_encode(edit);
            ImmAssociateContextEx(edit, nullptr, IACE_DEFAULT);
        }
        CreateWindowW(L"STATIC", L"YinputGuard 独立验证窗口：不输入文字，测试后自动关闭。",
                      WS_CHILD | WS_VISIBLE, 16, 14, 480, 24, window, nullptr, GetModuleHandleW(nullptr), nullptr);
        return 0;
    }
    if (message == WM_SETFOCUS) { SetFocus(fixture_decode(channel.edits[runtime.active_edit])); return 0; }
    if (message == focus_edit && wparam < 2) {
        runtime.active_edit = static_cast<unsigned>(wparam);
        SetFocus(fixture_decode(channel.edits[runtime.active_edit]));
        return GetFocus() == fixture_decode(channel.edits[runtime.active_edit]);
    }
    if (message == sample_edit && wparam < 2) {
        channel.sample = independent_snapshot(fixture_decode(channel.edits[wparam]));
        InterlockedIncrement(&channel.sample_sequence);
        return 1;
    }
    if (message == clear_fixture_edit) return SetWindowTextW(fixture_decode(channel.edits[0]), L"");
    if (message == fixture_text_length) return GetWindowTextLengthW(fixture_decode(channel.edits[0]));
    if (message == validate_fixture_a) {
        // Reached only by --interactive. This is our disposable test field;
        // its contents are compared locally and never copied into any log.
        wchar_t text[16]{};
        GetWindowTextW(fixture_decode(channel.edits[0]), text, static_cast<int>(std::size(text)));
        return std::wstring_view(text) == L"a";
    }
    if (message == block_dispatch) {
        SetEvent(runtime.blocked);
        const auto deadline = GetTickCount64() + 2000;
        while (WaitForSingleObject(runtime.release, 5) == WAIT_TIMEOUT && GetTickCount64() < deadline) {
            if ((HIWORD(GetQueueStatus(QS_SENDMESSAGE)) & QS_SENDMESSAGE) != 0)
                SetEvent(runtime.waiting);
        }
        return 0;
    }
    if (message == WM_CLOSE || message == WM_TIMER) { DestroyWindow(window); return 0; }
    if (message == WM_DESTROY) { PostQuitMessage(0); return 0; }
    return DefWindowProcW(window, message, wparam, lparam);
}

int run_fixture(HANDLE section, HANDLE ready, HANDLE blocked, HANDLE waiting, HANDLE release, bool hidden) {
    Handle section_owner(section), ready_owner(ready), blocked_owner(blocked), waiting_owner(waiting), release_owner(release);
    FixtureMap mapping{static_cast<FixtureChannel*>(MapViewOfFile(section, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(FixtureChannel)))};
    if (!mapping.value || mapping.value->magic != fixture_magic || !mapping.value->controller_pid) return 3;
    const HRESULT initialized = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    if (FAILED(initialized)) return 3;
    FixtureRuntime runtime{mapping.value, blocked, waiting, release};
    fixture_runtime = &runtime;
    WNDCLASSW wc{};
    wc.lpfnWndProc = fixture_proc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = mapping.value->class_name;
    wc.hCursor = LoadCursorW(nullptr, IDC_IBEAM);
    if (!RegisterClassW(&wc)) { CoUninitialize(); return 3; }
    const auto window = CreateWindowW(wc.lpszClassName, L"YinputGuard production bridge fixture",
        WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT, 540, 310,
        nullptr, nullptr, wc.hInstance, nullptr);
    if (!window || !mapping.value->edits[0] || !mapping.value->edits[1]) {
        if (window) DestroyWindow(window);
        UnregisterClassW(wc.lpszClassName, wc.hInstance);
        CoUninitialize();
        return 3;
    }
    if (!hidden) {
        ShowWindow(window, SW_SHOW);
        SetForegroundWindow(window);
        SetFocus(fixture_decode(mapping.value->edits[0]));
    }
    SetTimer(window, 1, 120000, nullptr);
    SetEvent(ready);
    MSG message{};
    while (GetMessageW(&message, nullptr, 0, 0) > 0) {
        TranslateMessage(&message);
        DispatchMessageW(&message);
    }
    UnregisterClassW(wc.lpszClassName, wc.hInstance);
    fixture_runtime = nullptr;
    CoUninitialize();
    return 0;
}

// Match the UE splash thread's stack reservation in a disposable child.
// Only constrain the window thread, never the controller or the test runner.
DWORD WINAPI small_stack_fixture(void* argument) {
    const auto& handles = *static_cast<const std::array<HANDLE, 5>*>(argument);
    return run_fixture(handles[0], handles[1], handles[2], handles[3], handles[4], true);
}

#ifndef YIG_FIXTURE_ONLY
std::filesystem::path executable_path() {
    std::array<wchar_t, 32768> path{};
    const auto count = GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
    if (count == 0 || count >= path.size()) return {};
    return std::wstring(path.data(), count);
}

class Session {
public:
    ~Session() {
        if (release_.value) SetEvent(release_.value);
        if (process_.value) {
            if (validated_) PostMessageW(fixture_decode(mapping_.value->window), WM_CLOSE, 0, 0);
            if (WaitForSingleObject(process_.value, 2000) != WAIT_OBJECT_0) {
                TerminateProcess(process_.value, 3); // Only this CreateProcess child.
                WaitForSingleObject(process_.value, 1000);
            }
        }
    }
    bool start(bool x86) {
        const auto executable = executable_path();
        const auto fixture = executable.parent_path() / (x86 ? L"YinputGuard.Fixture32.exe" : L"YinputGuard.Fixture.exe");
        SECURITY_ATTRIBUTES attributes{sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};
        section_.value = CreateFileMappingW(INVALID_HANDLE_VALUE, &attributes, PAGE_READWRITE, 0, sizeof(FixtureChannel), nullptr);
        ready_.value = CreateEventW(&attributes, TRUE, FALSE, nullptr);
        blocked_.value = CreateEventW(&attributes, TRUE, FALSE, nullptr);
        waiting_.value = CreateEventW(&attributes, TRUE, FALSE, nullptr);
        release_.value = CreateEventW(&attributes, TRUE, FALSE, nullptr);
        if (!section_.value || !ready_.value || !blocked_.value || !waiting_.value || !release_.value) return false;
        mapping_.value = static_cast<FixtureChannel*>(MapViewOfFile(section_.value, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(FixtureChannel)));
        if (!mapping_.value) return false;
        std::construct_at(mapping_.value);
        mapping_.value->controller_pid = GetCurrentProcessId();
        const auto class_name = L"YinputGuard.ProductionFixture." + std::to_wstring(GetCurrentProcessId()) +
            L"." + std::to_wstring(GetTickCount64());
        if (wcscpy_s(mapping_.value->class_name, class_name.c_str()) != 0) return false;
        const std::array inherited{section_.value, ready_.value, blocked_.value, waiting_.value, release_.value};
        std::wstring command = L"\"" + fixture.native() + L"\" --fixture";
        for (const HANDLE handle : inherited) command += L" " + std::to_wstring(reinterpret_cast<std::uintptr_t>(handle));
        SIZE_T size{};
        InitializeProcThreadAttributeList(nullptr, 1, 0, &size);
        std::vector<std::byte> storage(size);
        STARTUPINFOEXW startup{};
        startup.StartupInfo.cb = sizeof(startup);
        startup.lpAttributeList = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(storage.data());
        if (!InitializeProcThreadAttributeList(startup.lpAttributeList, 1, 0, &size)) return false;
        if (!UpdateProcThreadAttribute(startup.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                                       const_cast<HANDLE*>(inherited.data()), sizeof(inherited), nullptr, nullptr)) {
            DeleteProcThreadAttributeList(startup.lpAttributeList);
            return false;
        }
        PROCESS_INFORMATION child{};
        const BOOL created = CreateProcessW(fixture.c_str(), command.data(), nullptr, nullptr, TRUE,
            CREATE_NO_WINDOW | CREATE_SUSPENDED | EXTENDED_STARTUPINFO_PRESENT, nullptr,
            executable.parent_path().c_str(), &startup.StartupInfo, &child);
        DeleteProcThreadAttributeList(startup.lpAttributeList);
        if (!created) return false;
        process_.value = child.hProcess;
        pid_ = child.dwProcessId;
        AllowSetForegroundWindow(pid_);
        ResumeThread(child.hThread);
        CloseHandle(child.hThread);
        if (WaitForSingleObject(ready_.value, 5000) != WAIT_OBJECT_0) return false;
        auto& channel = *mapping_.value;
        DWORD window_pid{}, first_pid{}, second_pid{};
        const auto window_thread = GetWindowThreadProcessId(fixture_decode(channel.window), &window_pid);
        const auto first_thread = GetWindowThreadProcessId(fixture_decode(channel.edits[0]), &first_pid);
        const auto second_thread = GetWindowThreadProcessId(fixture_decode(channel.edits[1]), &second_pid);
        wchar_t actual_class[96]{};
        GetClassNameW(fixture_decode(channel.window), actual_class, static_cast<int>(std::size(actual_class)));
        USHORT process_machine{}, native_machine{};
        const bool architecture = IsWow64Process2(process_.value, &process_machine, &native_machine) &&
            process_machine == (x86 ? IMAGE_FILE_MACHINE_I386 : IMAGE_FILE_MACHINE_UNKNOWN) &&
            native_machine == IMAGE_FILE_MACHINE_AMD64;
        validated_ = window_pid == pid_ && first_pid == pid_ && second_pid == pid_ &&
            channel.pid == pid_ && channel.thread == window_thread && window_thread == first_thread &&
            window_thread == second_thread && class_name == actual_class &&
            GetAncestor(fixture_decode(channel.edits[0]), GA_ROOT) == fixture_decode(channel.window) &&
            GetAncestor(fixture_decode(channel.edits[1]), GA_ROOT) == fixture_decode(channel.window) && architecture;
        return validated_;
    }
    bool focused(unsigned index = 0) const {
        if (!validated_) return false;
        const auto current = foreground_context();
        return current && current->process == pid_ && current->foreground == fixture_decode(mapping_.value->window) &&
            current->focus == fixture_decode(mapping_.value->edits[index]) && current->thread == mapping_.value->thread;
    }
    std::optional<InputContext> context(unsigned index = 0) const {
        if (!focused(index)) return std::nullopt;
        return context_for(fixture_decode(mapping_.value->edits[index]));
    }
    bool focus(unsigned index) const {
        if (!validated_ || index > 1 || GetForegroundWindow() != fixture_decode(mapping_.value->window)) return false;
        const auto result = send_bounded(fixture_decode(mapping_.value->window), focus_edit, index, 0, steady_clock::now() + milliseconds(200));
        return result.status == Access::ok && result.value == 1 && focused(index);
    }
    std::optional<Snapshot> sample(unsigned index = 0) const {
        if (!validated_ || index > 1) return std::nullopt;
        const auto result = send_bounded(fixture_decode(mapping_.value->window), sample_edit, index, 0, steady_clock::now() + milliseconds(200));
        if (result.status != Access::ok || result.value != 1) return std::nullopt;
        InterlockedCompareExchange(&mapping_.value->sample_sequence, 0, 0);
        return mapping_.value->sample;
    }
    bool block() const {
        if (!validated_) return false;
        ResetEvent(blocked_.value);
        ResetEvent(waiting_.value);
        ResetEvent(release_.value);
        return PostMessageW(fixture_decode(mapping_.value->window), block_dispatch, 0, 0) &&
            WaitForSingleObject(blocked_.value, 1000) == WAIT_OBJECT_0;
    }
    bool wait_for_request() const { return WaitForSingleObject(waiting_.value, 180) == WAIT_OBJECT_0; }
    void unblock() const { SetEvent(release_.value); }
    DWORD pid() const { return pid_; }
    bool own_edit_command(UINT message, DWORD_PTR expected) const {
        if (!focused() || (message != clear_fixture_edit && message != validate_fixture_a &&
                            message != fixture_text_length)) return false;
        const auto result = send_bounded(fixture_decode(mapping_.value->window), message, 0, 0, steady_clock::now() + milliseconds(200));
        return result.status == Access::ok && result.value == expected;
    }
private:
    Handle section_, ready_, blocked_, waiting_, release_, process_;
    FixtureMap mapping_;
    DWORD pid_{};
    bool validated_{};
};

// Exercise the production DLL's validation directly, using handles duplicated
// exclusively into the verified fixture. The implementation under test is not
// replaced or mocked; this helper only constructs malformed protocol requests.
class RawBridge {
public:
    ~RawBridge() {
        if (hook_) UnhookWindowsHookEx(hook_);
        if (remote_ && process_.value) {
            HANDLE duplicate{};
            if (DuplicateHandle(process_.value, remote_, GetCurrentProcess(), &duplicate, 0, FALSE,
                                 DUPLICATE_CLOSE_SOURCE | DUPLICATE_SAME_ACCESS)) CloseHandle(duplicate);
        }
        if (channel_) UnmapViewOfFile(channel_);
        if (module_) FreeLibrary(module_);
    }
    bool connect(const InputContext& context, DWORD expected_pid) {
        if (context.process != expected_pid || GetWindowThreadProcessId(context.focus, nullptr) != context.thread) return false;
        target_ = context;
        process_.value = OpenProcess(PROCESS_DUP_HANDLE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, expected_pid);
        section_.value = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(bridge::Channel), nullptr);
        if (!process_.value || !section_.value) return false;
        channel_ = static_cast<bridge::Channel*>(MapViewOfFile(section_.value, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(bridge::Channel)));
        if (!channel_) return false;
        std::construct_at(channel_);
        channel_->controller_pid = GetCurrentProcessId();
        channel_->target_pid = expected_pid;
        channel_->target_thread = context.thread;
        channel_->foreground = bridge::encode_window(context.foreground);
        channel_->focus = bridge::encode_window(context.focus);
        channel_->cookie = static_cast<std::uint32_t>(GetTickCount64()) ^ GetCurrentProcessId();
        if (!DuplicateHandle(GetCurrentProcess(), section_.value, process_.value, &remote_, 0, FALSE, DUPLICATE_SAME_ACCESS)) return false;
        const auto library = executable_path().parent_path() / L"YinputGuard.ImeBridge.dll";
        module_ = LoadLibraryExW(library.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!module_) return false;
        const FARPROC symbol = GetProcAddress(module_, "YigImeHook");
        HOOKPROC procedure{};
        static_assert(sizeof(symbol) == sizeof(procedure));
        std::memcpy(&procedure, &symbol, sizeof(procedure));
        if (!procedure) return false;
        hook_ = SetWindowsHookExW(WH_CALLWNDPROC, procedure, module_, target_.thread);
        return hook_ != nullptr;
    }
    struct Result { Access transport{Access::failed}; LONG state{}; bridge::Response response; };
    Result query(bool wrong_cookie = false, bool expired = false) {
        channel_->command = bridge::Command::query;
        channel_->deadline = expired ? GetTickCount64() - 1 : GetTickCount64() + 250;
        ++channel_->sequence;
        channel_->response = {};
        InterlockedExchange(&channel_->state, bridge::pending);
        const auto sent = send_bounded(target_.focus, RegisterWindowMessageW(bridge::message_name),
            channel_->cookie + (wrong_cookie ? 1 : 0), reinterpret_cast<LPARAM>(remote_), steady_clock::now() + milliseconds(250));
        const LONG state = InterlockedCompareExchange(&channel_->state, bridge::idle, bridge::complete);
        return {sent.status, state, channel_->response};
    }
    bridge::Channel& channel() { return *channel_; }
private:
    InputContext target_{};
    Handle process_, section_;
    HANDLE remote_{};
    bridge::Channel* channel_{};
    HMODULE module_{};
    HHOOK hook_{};
};

int checks{}, failures{};
std::ostringstream diagnostic_trace;
void require(bool value, const char* name) {
    ++checks;
    std::cout << (value ? "PASS " : "FAIL ") << name << std::endl;
    if (!value) ++failures;
}
void report(const char* name, const std::optional<bridge::Response>& result) {
    std::cout << name << " transport=" << (result ? "ok" : "failed");
    if (result) std::cout << " status=" << static_cast<unsigned>(result->status) << " pinyin=" << result->pinyin
        << " open=" << result->open << " conversion=" << result->conversion << " composition=" << result->composition;
    std::cout << std::endl;
}
void report_snapshot(const char* name, const std::optional<Snapshot>& result) {
    diagnostic_trace << name << " tick=" << GetTickCount64() << " independent=" << (result ? "ok" : "failed");
    if (result) diagnostic_trace << " pinyin=" << result->pinyin << " open=" << result->open
        << " conversion_ok=" << result->conversion_ok << " conversion=" << result->conversion
        << " composition_bytes=" << result->composition_bytes;
    diagnostic_trace << '\n';
}
void trace_response(const char* name, const std::optional<bridge::Response>& result) {
    diagnostic_trace << name << " tick=" << GetTickCount64() << " transport=" << (result ? "ok" : "failed");
    if (result) diagnostic_trace << " status=" << static_cast<unsigned>(result->status) << " pinyin=" << result->pinyin
        << " open=" << result->open << " conversion=" << result->conversion << " composition=" << result->composition;
    diagnostic_trace << '\n';
}
void report_worker(const char* name, const std::optional<WorkResult>& result) {
    diagnostic_trace << name << " tick=" << GetTickCount64() << " result=" << (result ? "available" : "missing");
    if (result) diagnostic_trace << " sync=" << static_cast<unsigned>(result->sync)
        << " observed=" << (result->observed ? static_cast<int>(*result->observed) : -1)
        << " serial=" << result->serial << " operation=" << result->token.operation;
    diagnostic_trace << '\n';
}
bool observed(const std::optional<bridge::Response>& response, Mode mode) {
    return response && response->status == bridge::Status::ok && response->pinyin && response->conversion_ok &&
        response->composition == 0 && decode_mode(response->open != FALSE, response->conversion) == mode;
}

std::optional<bridge::Response> request_with_fence(BridgeClient& client, bridge::Command command,
    std::wstring& error, const std::shared_ptr<std::atomic<bool>>& fence) {
#ifdef YIG_TEST_LEGACY_BRIDGE
    // Only for reproducing the regression against the pre-cancellation snapshot.
    (void)fence;
    return client.request(command, error);
#else
    return client.request(command, error, fence);
#endif
}

void cancel_queued_request(BridgeClient& client) {
#ifdef YIG_TEST_LEGACY_BRIDGE
    (void)client;
#else
    client.cancel_pending();
#endif
}

void test_queued_write_cancellation(const Session& fixture, const InputContext& context) {
    const auto before = fixture.sample();
    if (!before || !fixture.focused()) {
        require(false, "queued-write cancellation fixture is still focused and independently readable");
        return;
    }
    const auto original = decode_mode(before->open != FALSE, before->conversion);
    const auto change = original == Mode::chinese ? bridge::Command::english : bridge::Command::chinese;
    BridgeClient client;
    std::wstring error;
    if (!client.connect(context, error)) {
        require(false, "cancellable client connects before its write is queued");
        return;
    }
    const bool blocked = fixture.block();
    require(blocked, "holds fixture dispatch before the cancellable mode write is sent");
    if (!blocked) return;
    auto fence = std::make_shared<std::atomic<bool>>(false);
    std::optional<bridge::Response> result;
    std::wstring request_error;
    const auto write_started = steady_clock::now();
    std::thread sender([&] { result = request_with_fence(client, change, request_error, fence); });
    // QS_SENDMESSAGE confirms an incoming synchronous send is waiting while the
    // fixture remains inside its posted blocking message. ISMEX_SEND describes
    // a sent message only once dispatch has begun; it cannot prove queueing.
    const bool queued = fixture.wait_for_request();
    require(queued, "observes the mode write queued before the fixture can execute it");
    fence->store(true, std::memory_order_release);
    cancel_queued_request(client); // Called on controller/UI thread during request.
    require(steady_clock::now() - write_started < milliseconds(200),
            "UI-thread cancellation returns before the queued request's 250 ms expiry");
    fixture.unblock();
    sender.join();
    report("cancelled_queued_write", result);
    const auto after = fixture.sample();
    require(queued && after && after->conversion_ok &&
            decode_mode(after->open != FALSE, after->conversion) == original,
            "cancelling an already queued mode write leaves the target mode unchanged");

    // Restore only the owned fixture, so the legacy RED reproduction does not
    // contaminate the following worker assertions with its expected bad write.
    BridgeClient restore;
    if (fixture.focused() && restore.connect(context, error)) {
        restore.request(original == Mode::chinese ? bridge::Command::chinese : bridge::Command::english, error);
        for (unsigned attempt = 0; attempt < 10; ++attempt) {
            const auto readback = restore.request(bridge::Command::query, error);
            if (observed(readback, original)) break;
            Sleep(20);
        }
    }
    const auto restored = fixture.sample();
    report_snapshot("cancel_regression_restored", restored);
    require(restored && restored->conversion_ok && decode_mode(restored->open != FALSE, restored->conversion) == original,
            "restores the disposable fixture baseline after the cancellation regression");
}

bool send_fixed_key(const Session& fixture, WORD key) {
    if (!fixture.focused()) return false;
    for (const int modifier : {VK_CONTROL, VK_MENU, VK_SHIFT, VK_LWIN, VK_RWIN}) {
        if ((GetAsyncKeyState(modifier) & 0x8000) != 0) return false;
    }
    INPUT down{};
    down.type = INPUT_KEYBOARD;
    down.ki.wVk = key;
    INPUT up = down;
    up.ki.dwFlags = KEYEVENTF_KEYUP;
    std::array input{down, up};
    // Focus checks and SendInput are not atomic. This explicit opt-in test
    // requires a briefly idle desktop; it cannot guarantee desktop isolation.
    return SendInput(static_cast<UINT>(input.size()), input.data(), sizeof(INPUT)) == input.size();
}

bool run_interactive(const Session& fixture, const InputContext& context) {
    BridgeClient client;
    std::wstring error;
    if (!fixture.focused() || !client.connect(context, error) ||
        !fixture.own_edit_command(clear_fixture_edit, 1)) return false;
    auto response = client.request(bridge::Command::chinese, error);
    if (!response) return false;
    for (unsigned attempt = 0; attempt < 10; ++attempt) {
        response = client.request(bridge::Command::query, error);
        if (observed(response, Mode::chinese)) break;
        Sleep(20);
    }
    require(observed(response, Mode::chinese), "interactive fixture starts in verified idle Chinese mode");
    if (!observed(response, Mode::chinese)) return false;
    for (const WORD key : {WORD('N'), WORD('I'), WORD('H'), WORD('A'), WORD('O')}) {
        if (!send_fixed_key(fixture, key)) {
            std::cout << "INCONCLUSIVE interactive focus/modifier check failed; input stopped\n";
            return false;
        }
        Sleep(35);
    }
    Sleep(80);
    response = client.request(bridge::Command::query, error);
    report("interactive_composing", response);
    const bool composing = response && response->status == bridge::Status::ok && response->pinyin && response->composition == 1;
    require(composing, "fixed nihao creates an observed composition inside the owned fixture");
    if (!composing) return false;
    response = client.request(bridge::Command::english, error);
    require(response && response->status == bridge::Status::composing && response->composition == 1,
            "production bridge refuses a mode write while the fixed composition is active");
    if (!response || response->status != bridge::Status::composing) return false;
    response = client.request(bridge::Command::cancel, error);
    require(response && response->status == bridge::Status::ok && response->composition == 0 &&
            fixture.own_edit_command(fixture_text_length, 0),
            "production cancel removes the composition without committing fixture text");
    if (!response || response->status != bridge::Status::ok || response->composition != 0) return false;
    response = client.request(bridge::Command::english, error);
    require(response && response->status == bridge::Status::unverified,
            "post-cancel English setter still requires independent readback");
    if (!response) return false;
    response = client.request(bridge::Command::query, error);
    const bool english = observed(response, Mode::english);
    require(english, "immediate subsequent message reads English after cancellation");
    // No settle delay is inserted between the successful readback and next key.
    if (!english || !send_fixed_key(fixture, WORD('A'))) return false;
    Sleep(150);
    response = client.request(bridge::Command::query, error);
    report("interactive_next_key", response);
    const bool committed_a = observed(response, Mode::english) && fixture.own_edit_command(validate_fixture_a, 1);
    require(committed_a, "the immediate next a is committed as English with no leftover nihao or composition");
    return committed_a;
}
std::optional<WorkResult> wait_result(ImeWorker& worker, HWND notification, milliseconds duration) {
    const auto deadline = steady_clock::now() + duration;
    do {
        MSG message{};
        while (PeekMessageW(&message, notification, 0, 0, PM_REMOVE)) DispatchMessageW(&message);
        auto results = worker.take_results();
        if (!results.empty()) return std::move(results.back());
        Sleep(5);
    } while (steady_clock::now() < deadline);
    return std::nullopt;
}

int run_tests(bool interactive, bool x86, bool wait_for_focus) {
    if (executable_path().filename() != L"YinputGuard.exe") {
        std::cerr << "Controller must be named YinputGuard.exe beside the production DLL\n";
        return 2;
    }
    Session fixture;
    require(fixture.start(x86), "starts an isolated child and verifies its PID, architecture, class, thread, and EDIT ownership");
    if (failures) return 2;
    const auto focus_wait = wait_for_focus ? seconds(60) : seconds(2);
    if (wait_for_focus && !fixture.focused()) {
        std::cout << "FOCUS_WAIT fixture_pid=" << fixture.pid() << " architecture=" << (x86 ? "x86" : "x64")
                  << " timeout_ms=60000; activate only the owned production bridge fixture\n" << std::flush;
    }
    const auto focus_deadline = steady_clock::now() + focus_wait;
    while (!fixture.focused() && steady_clock::now() < focus_deadline) Sleep(10);
    if (!fixture.focused()) { std::cout << "INCONCLUSIVE fixture did not obtain foreground focus; no mode writes sent\n"; return 77; }
    const auto context = fixture.context();
    if (!context) return 77;
    if (!x86) {
        RawBridge raw;
        require(raw.connect(*context, fixture.pid()), "loads the production hook only into the verified fixture thread");
        if (failures) return 2;
        raw.channel().controller_pid = fixture.pid();
        auto result = raw.query();
        require(result.transport == Access::ok && result.state == bridge::complete && result.response.status == bridge::Status::unavailable,
                "production DLL rejects controller identity from the differently named fixture executable");
        raw.channel().controller_pid = GetCurrentProcessId();
        result = raw.query(true);
        require(result.transport == Access::ok && result.state == bridge::pending,
                "production DLL refuses a channel cookie mismatch");
        const auto supported_version = raw.channel().version;
        raw.channel().version = supported_version + 1;
        result = raw.query();
        require(result.transport == Access::ok && result.state == bridge::pending,
                "production DLL refuses an unknown protocol version");
        raw.channel().version = supported_version;
        result = raw.query(false, true);
        require(result.transport == Access::ok && result.state == bridge::complete && result.response.status == bridge::Status::stale,
                "production DLL refuses an expired request before observing or writing IME state");
    }

    BridgeClient client;
    std::wstring error;
    require(client.connect(*context, error), "production BridgeClient connects to the isolated EDIT");
    auto query = client.request(bridge::Command::query, error);
    report("initial_query", query);
    const auto independent = fixture.sample();
    report_snapshot("initial_independent", independent);
    require(query.has_value() && independent.has_value(), "production query and independent fixture observation both return");
    if (!query || !independent) return 1;
    require((query->pinyin != FALSE) == (independent->pinyin != FALSE), "bridge Pinyin identity agrees with independent target-thread TSF profile inspection");
    if (!independent->pinyin || !independent->conversion_ok || independent->composition_bytes != 0) {
        std::cout << "INCONCLUSIVE fixture is not idle Microsoft Pinyin; no mode writes sent\n";
        return failures ? 1 : 77;
    }
    require(query->status == bridge::Status::ok && query->composition == 0 && query->conversion_ok &&
            query->open == independent->open && query->conversion == independent->conversion,
            "query reads actual idle target-thread state without reading any text");
    const auto initial_mode = decode_mode(independent->open != FALSE, independent->conversion);
    if (!fixture.focused()) return 77;
    auto request = client.request(bridge::Command::english, error);
    report("request_english", request);
    require(request && request->status == bridge::Status::unverified,
            "mode setter reports unverified instead of claiming synchronous success");
    for (unsigned attempt = 0; attempt < 10; ++attempt) {
        query = client.request(bridge::Command::query, error);
        if (observed(query, Mode::english)) break;
        Sleep(20);
    }
    const auto english_sample = fixture.sample();
    trace_response("english_readback", query);
    report_snapshot("english_independent", english_sample);
    require(observed(query, Mode::english) && english_sample &&
            decode_mode(english_sample->open != FALSE, english_sample->conversion) == Mode::english,
            "English request is confirmed by later bridge query and independent fixture readback");
    if (!fixture.focused()) return 77;
    request = client.request(bridge::Command::chinese, error);
    trace_response("request_chinese", request);
    require(request && request->status == bridge::Status::unverified,
            "Chinese setter also requires later verification");
    for (unsigned attempt = 0; attempt < 10; ++attempt) {
        query = client.request(bridge::Command::query, error);
        trace_response("chinese_readback_attempt", query);
        if (observed(query, Mode::chinese)) break;
        Sleep(20);
    }
    const auto chinese_sample = fixture.sample();
    trace_response("chinese_readback", query);
    report_snapshot("chinese_independent", chinese_sample);
    require(observed(query, Mode::chinese) && chinese_sample &&
            decode_mode(chinese_sample->open != FALSE, chinese_sample->conversion) == Mode::chinese,
            "Chinese request is confirmed by later bridge query and independent fixture readback");

    require(fixture.focus(1), "moves focus only to the fixture's second owned EDIT");
    if (!fixture.focused(1)) return 77;
    const auto before_stale = fixture.sample(0);
    error.clear();
    require(!client.request(bridge::Command::english, error) && !error.empty(),
            "old BridgeClient context refuses a mode request after focus changes");
    const auto after_stale = fixture.sample(0);
    require(before_stale && after_stale && before_stale->open == after_stale->open &&
            before_stale->conversion == after_stale->conversion,
            "rejected stale-context request leaves the original EDIT mode unchanged");
    require(fixture.focus(0), "restores focus to the fixture's original EDIT");
    if (!fixture.focused()) return 77;
    client.disconnect();
    test_queued_write_cancellation(fixture, *context);

    WNDCLASSW wc{};
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"YinputGuard.ProductionWorkerNotification";
    RegisterClassW(&wc);
    const auto notification = CreateWindowW(wc.lpszClassName, L"", 0, 0, 0, 0, 0,
                                            HWND_MESSAGE, nullptr, wc.hInstance, nullptr);
    require(notification != nullptr, "creates a private worker notification window");
    if (notification) {
        {
            ImeWorker worker(notification, worker_notification);
            const Token first{1, 1, 1, 1};
            worker.submit(*context, Operation{first, std::nullopt, false});
            auto result = wait_result(worker, notification, seconds(2));
            report_worker("worker_initial", result);
            const auto independent_after_worker = fixture.sample();
            report_snapshot("after_worker_independent", independent_after_worker);
            // Initialization is read-only. Switching EDIT controls can restore
            // either mode, independently of the earlier setter test.
            require(result && independent_after_worker && independent_after_worker->pinyin &&
                    independent_after_worker->conversion_ok && independent_after_worker->composition_bytes == 0 &&
                    result->token == first && result->sync == Sync::verified &&
                    result->observed == decode_mode(independent_after_worker->open != FALSE, independent_after_worker->conversion) &&
                    result->serial > 0,
                    "worker initializes, queries real bridge, and returns the correct operation token and mode");
            const bool blocked = fixture.block();
            require(blocked, "temporarily blocks only the fixture dispatch for an in-flight invalidation test");
            if (blocked) {
                worker.submit(*context, Operation{Token{1, 1, 2, 2}, std::nullopt, false});
                const bool waiting = fixture.wait_for_request();
                require(waiting, "observes the worker's synchronous request queued in the fixture thread");
                worker.invalidate();
                fixture.unblock();
                result = wait_result(worker, notification, milliseconds(350));
                require(!result, "worker discards an invalidated in-flight result");
                const Token fresh{1, 1, 3, 3};
                worker.submit(*context, Operation{fresh, std::nullopt, false});
                result = wait_result(worker, notification, seconds(2));
                require(result && result->token == fresh && result->sync == Sync::verified,
                        "worker reconnects and returns a fresh result after invalidation");
            }
        }
        DestroyWindow(notification);
    }
    UnregisterClassW(wc.lpszClassName, wc.hInstance);
    if (interactive && failures == 0) {
        const bool complete = run_interactive(fixture, *context);
        if (!complete && failures == 0) {
            std::cout << "INCONCLUSIVE interactive fixture focus/state changed; no further keys sent\n";
            return 77;
        }
    }
    if (fixture.focused()) {
        BridgeClient restore;
        if (restore.connect(*context, error)) {
            restore.request(initial_mode == Mode::chinese ? bridge::Command::chinese : bridge::Command::english, error);
        }
    }
    std::cout << "RESULT " << checks - failures << " passed, " << failures << " failed; "
        << (interactive ? "explicit fixed-key interactive test" : "no keyboard/mouse input sent") << '\n';
    return failures ? 1 : 0;
}
#endif
}

int wmain(int argc, wchar_t** argv) {
    if (argc == 7 && (std::wstring_view(argv[1]) == L"--fixture" ||
                      std::wstring_view(argv[1]) == L"--fixture-hidden" ||
                      std::wstring_view(argv[1]) == L"--fixture-small-stack")) {
        try {
            std::array<HANDLE, 5> handles{};
            for (std::size_t index = 0; index < handles.size(); ++index) {
                std::size_t used{};
                const auto value = std::stoull(argv[index + 2], &used);
                if (used != std::wstring_view(argv[index + 2]).size() || !value ||
                    value > (std::numeric_limits<std::uintptr_t>::max)()) return 2;
                handles[index] = reinterpret_cast<HANDLE>(static_cast<std::uintptr_t>(value));
            }
            if (std::wstring_view(argv[1]) == L"--fixture-small-stack") {
                SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
                Handle thread(CreateThread(nullptr, 128 * 1024, small_stack_fixture, &handles,
                                          STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr));
                DWORD result{};
                if (!thread.value || WaitForSingleObject(thread.value, INFINITE) != WAIT_OBJECT_0 ||
                    !GetExitCodeThread(thread.value, &result)) return 3;
                return static_cast<int>(result);
            }
            return run_fixture(handles[0], handles[1], handles[2], handles[3], handles[4],
                               std::wstring_view(argv[1]) == L"--fixture-hidden");
        } catch (...) { return 2; }
    }
#ifdef YIG_FIXTURE_ONLY
    return 2;
#else
    bool interactive{}, x86{}, wait_for_focus{};
    for (int index = 1; index < argc; ++index) {
        const std::wstring_view argument(argv[index]);
        if (argument == L"--interactive" && !interactive) interactive = true;
        else if (argument == L"--x86" && !x86) x86 = true;
        else if (argument == L"--wait-for-focus" && !wait_for_focus) wait_for_focus = true;
        else {
            std::cerr << "Use --x86 for a 32-bit fixture; explicitly opt in to fixed keys with --interactive.\n"
                         "Use --wait-for-focus to allow 60 seconds for activation of the owned fixture.\n"
                         "No external PID/HWND is accepted.\n";
            return 2;
        }
    }
    if (interactive) {
        std::cout << "INTERACTIVE: sends fixed nihao/a to the owned fixture; leave the desktop idle briefly.\n"
                     "Focus checks and SendInput are not atomic; this is not full-desktop input isolation.\n" << std::flush;
    }
    std::wstring lease_error;
    auto lease = yig::win32::InstanceLease::create(lease_error);
    if (!lease.valid()) {
        std::wcerr << L"FAIL cannot initialize the production instance lease: " << lease_error << L'\n';
        return 2;
    }
    if (!lease.acquire(std::chrono::milliseconds(0), lease_error)) {
        std::cout << "INCONCLUSIVE another production instance owns control; no fixture was started\n";
        return 77;
    }
    const int result = run_tests(interactive, x86, wait_for_focus);
    std::cout << diagnostic_trace.str();
    return result;
#endif
}
