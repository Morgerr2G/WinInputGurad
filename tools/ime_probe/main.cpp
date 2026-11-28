#include "platform/win32/ime_access.h"
#include <imm.h>
#include <msctf.h>
#include <wrl/client.h>
#include <array>
#include <iostream>
#include <string>
#include <string_view>
#include <thread>

namespace {
using namespace yig::win32;
constexpr UINT owner_observation = WM_APP + 20;
constexpr WPARAM get_conversion = 1;
constexpr WPARAM get_open = 5;
HWND edit{};

const char* access_name(Access status) {
    switch (status) {
    case Access::ok: return "ok";
    case Access::timeout: return "timeout";
    case Access::invalid_window: return "invalid_window";
    case Access::denied: return "denied";
    default: return "failed";
    }
}
void print_imm(const ImmObservation& o) {
    std::cout << "imm.context=" << o.context_available << " imm.conversion_ok=" << o.conversion_available
              << " imm.open=" << o.open << " imm.conversion=" << o.conversion
              << " imm.foreign=" << o.foreign_process << " imm.error=" << o.error
              << " raw_composition_bytes=" << (o.raw_composition_bytes ? std::to_string(*o.raw_composition_bytes) : "unavailable")
              << " composition=" << (o.composition == yig::Composition::unknown ? "unknown" :
                  o.composition == yig::Composition::none ? "none" : "active") << '\n';
}
void inspect(HWND window) {
    const auto context = context_for(window);
    if (!context) { std::cout << "context=unavailable\n"; return; }
    std::cout << "process=" << context->process << " thread=" << context->thread
              << " hkl=0x" << std::hex << reinterpret_cast<std::uintptr_t>(context->layout)
              << std::dec << " default_ime=" << (context->ime != nullptr) << '\n';
    print_imm(inspect_imm(window));
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(150);
    const auto open = send_bounded(context->ime, WM_IME_CONTROL, get_open, 0, deadline);
    const auto mode = send_bounded(context->ime, WM_IME_CONTROL, get_conversion, 0, deadline);
    std::cout << "message.open.status=" << access_name(open.status) << " value=" << open.value << " error=" << open.error << '\n';
    std::cout << "message.conversion.status=" << access_name(mode.status) << " value=" << mode.value << " error=" << mode.error << '\n';
    std::cout << "trusted_target_identity=unverified write_enabled=false\n";
}

LRESULT CALLBACK fixture_proc(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
    if (message == WM_CREATE) {
        edit = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"", WS_CHILD | WS_VISIBLE | ES_MULTILINE,
                              16, 16, 580, 240, window, nullptr, GetModuleHandleW(nullptr), nullptr);
        ImmAssociateContextEx(edit, nullptr, IACE_DEFAULT);
        return 0;
    }
    if (message == WM_SETFOCUS) { SetFocus(edit); return 0; }
    if (message == owner_observation) {
        const auto observation = inspect_imm(edit);
        return (observation.context_available ? 1 : 0) |
               (observation.conversion_available ? 2 : 0) |
               (observation.composition != yig::Composition::unknown ? 4 : 0);
    }
    if (message == WM_CLOSE) { DestroyWindow(window); return 0; }
    if (message == WM_DESTROY) { PostQuitMessage(0); return 0; }
    return DefWindowProcW(window, message, wparam, lparam);
}
int fixture(bool visible) {
    WNDCLASSW wc{};
    wc.lpfnWndProc = fixture_proc; wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"YinputGuard.ImeFixture"; wc.hCursor = LoadCursorW(nullptr, IDC_IBEAM);
    RegisterClassW(&wc);
    HWND window = CreateWindowW(wc.lpszClassName, L"YinputGuard - disposable IME test",
        WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT, 640, 340, nullptr, nullptr, wc.hInstance, nullptr);
    if (!window || !edit) return 3;
    std::cout << reinterpret_cast<std::uintptr_t>(window) << ' '
              << reinterpret_cast<std::uintptr_t>(edit) << std::endl;
    if (visible) { ShowWindow(window, SW_SHOW); SetForegroundWindow(window); SetFocus(edit); }
    SetTimer(window, 1, 60000, nullptr);
    MSG message{};
    while (GetMessageW(&message, nullptr, 0, 0) > 0) {
        if (message.message == WM_TIMER) { DestroyWindow(window); continue; }
        TranslateMessage(&message); DispatchMessageW(&message);
    }
    UnregisterClassW(wc.lpszClassName, wc.hInstance);
    return 0;
}

struct Handle {
    HANDLE value{};
    ~Handle() { if (value && value != INVALID_HANDLE_VALUE) CloseHandle(value); }
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
    Handle() = default;
};
int compare_processes() {
    SECURITY_ATTRIBUTES attributes{sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};
    Handle reader, writer;
    if (!CreatePipe(&reader.value, &writer.value, &attributes, 0)) return 3;
    if (!SetHandleInformation(reader.value, HANDLE_FLAG_INHERIT, 0)) return 3;
    std::array<wchar_t, 32768> executable{};
    if (!GetModuleFileNameW(nullptr, executable.data(), static_cast<DWORD>(executable.size()))) return 3;
    std::wstring command = L"\"" + std::wstring(executable.data()) + L"\" --fixture";
    STARTUPINFOW startup{sizeof(STARTUPINFOW)};
    startup.dwFlags = STARTF_USESTDHANDLES; startup.hStdOutput = writer.value; startup.hStdError = writer.value;
    PROCESS_INFORMATION process{};
    if (!CreateProcessW(executable.data(), command.data(), nullptr, nullptr, TRUE,
                        CREATE_NO_WINDOW, nullptr, nullptr, &startup, &process)) return 3;
    Handle child, thread;
    child.value = process.hProcess; thread.value = process.hThread;
    CloseHandle(writer.value); writer.value = nullptr;
    std::string line;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (line.find('\n') == std::string::npos && std::chrono::steady_clock::now() < deadline) {
        DWORD bytes{};
        if (!PeekNamedPipe(reader.value, nullptr, 0, nullptr, &bytes, nullptr)) break;
        if (bytes) {
            std::array<char, 128> data{};
            DWORD count{};
            if (!ReadFile(reader.value, data.data(), static_cast<DWORD>(data.size()), &count, nullptr)) break;
            line.append(data.data(), count);
        } else {
            if (WaitForSingleObject(child.value, 10) == WAIT_OBJECT_0) break;
        }
    }
    std::uintptr_t parent_id{}, edit_id{};
    if (sscanf_s(line.c_str(), "%llu %llu", &parent_id, &edit_id) != 2) {
        std::cerr << "fixture_handshake=failed\n";
        TerminateProcess(child.value, 3); // Only the disposable child created above.
        WaitForSingleObject(child.value, 2000);
        return 3;
    }
    HWND parent = reinterpret_cast<HWND>(parent_id);
    HWND child_edit = reinterpret_cast<HWND>(edit_id);
    const auto owner = send_bounded(parent, owner_observation, 0, 0,
        std::chrono::steady_clock::now() + std::chrono::milliseconds(200));
    std::cout << "owner_query=" << access_name(owner.status) << " owner_context=" << ((owner.value & 1) != 0)
              << " owner_conversion=" << ((owner.value & 2) != 0) << " owner_composition_known=" << ((owner.value & 4) != 0) << '\n';
    inspect(child_edit);
    const auto external = inspect_imm(child_edit);
    PostMessageW(parent, WM_CLOSE, 0, 0);
    if (WaitForSingleObject(child.value, 3000) != WAIT_OBJECT_0) {
        TerminateProcess(child.value, 3);
        WaitForSingleObject(child.value, 2000);
        return 3;
    }
    if (owner.status != Access::ok || (owner.value & 7) != 7) {
        std::cout << "feasibility_gate=INCONCLUSIVE_OWNER_BASELINE\n";
        return 3;
    }
    const bool blocked = !external.context_available || !external.conversion_available ||
                         !external.raw_composition_bytes || *external.raw_composition_bytes < 0;
    std::cout << "feasibility_gate=" << (blocked ? "DIRECT_IMM_ACCESS_BLOCKED" : "REQUIRES_ACTUAL_INPUT_TEST") << '\n';
    return blocked ? 2 : 0;
}
void profiles() {
    const HRESULT initialized = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    if (FAILED(initialized)) { std::cout << "tsf_init=failed\n"; return; }
    {
        Microsoft::WRL::ComPtr<ITfInputProcessorProfileMgr> manager;
        const auto result = CoCreateInstance(CLSID_TF_InputProcessorProfiles, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&manager));
        if (SUCCEEDED(result)) {
            Microsoft::WRL::ComPtr<IEnumTfInputProcessorProfiles> enumeration;
            if (SUCCEEDED(manager->EnumProfiles(0x0804, &enumeration))) {
                TF_INPUTPROCESSORPROFILE profile{};
                ULONG fetched{};
                while (enumeration->Next(1, &profile, &fetched) == S_OK) {
                    std::array<wchar_t, 40> clsid{}, guid{};
                    StringFromGUID2(profile.clsid, clsid.data(), static_cast<int>(clsid.size()));
                    StringFromGUID2(profile.guidProfile, guid.data(), static_cast<int>(guid.size()));
                    std::wcout << L"profile.clsid=" << clsid.data() << L" guid=" << guid.data()
                        << L" substitute=0x" << std::hex << reinterpret_cast<std::uintptr_t>(profile.hklSubstitute)
                        << L" hkl=0x" << reinterpret_cast<std::uintptr_t>(profile.hkl) << std::dec << L" flags=" << profile.dwFlags << L'\n';
                }
            }
        }
    }
    CoUninitialize();
    std::cout << "Profiles are inventory only, not proof of another process's active TSF profile.\n";
}
}

int wmain(int argc, wchar_t** argv) {
    const std::wstring_view option = argc > 1 ? argv[1] : L"--inspect";
    if (option == L"--fixture") return fixture(false);
    if (option == L"--fixture-ui") return fixture(true);
    if (option == L"--compare-processes") return compare_processes();
    if (option == L"--profiles") { profiles(); return 0; }
    if (option == L"--hotkey-check") {
        const BOOL registered = RegisterHotKey(nullptr, 1, MOD_CONTROL | MOD_NOREPEAT, VK_SPACE);
        const DWORD error = registered ? 0 : GetLastError();
        if (registered) UnregisterHotKey(nullptr, 1);
        std::cout << "ctrl_space_registration=" << (registered ? "available" : "unavailable")
                  << " error=" << error << " actual_key_delivery=untested\n";
        return registered ? 0 : 2;
    }
    if (option == L"--inspect") {
        const auto context = foreground_context();
        if (!context) { std::cout << "foreground_context=unavailable\n"; return 2; }
        inspect(context->focus); return 0;
    }
    std::cout << "ImeProbe [--inspect|--profiles|--compare-processes|--hotkey-check|--fixture-ui]\n"
                 "Read-only feasibility probe. Never changes an external application's mode or reads its text.\n";
    return option == L"--help" ? 0 : 1;
}
