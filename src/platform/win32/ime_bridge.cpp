#include "platform/win32/bridge_protocol.h"
#include "platform/win32/tsf_composition.h"
#include <imm.h>
#include <msctf.h>
#include <wrl/client.h>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace {
using namespace yig::win32::bridge;
using Microsoft::WRL::ComPtr;
HMODULE module{};
constexpr GUID pinyin_class{0x81d4e9c9,0x1d3b,0x41bc,{0x9e,0x6c,0x4b,0x40,0xbf,0x79,0xe3,0x5e}};
constexpr GUID pinyin_profile{0xfa550b04,0x5ad7,0x411f,{0xa5,0xac,0xca,0x03,0x8e,0xc5,0x15,0xd7}};
struct Handle {
    HANDLE value{};
    ~Handle() { if (value) CloseHandle(value); }
};
struct Apartment {
    HRESULT status{CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED)};
    ~Apartment() { if (SUCCEEDED(status)) CoUninitialize(); }
};
struct Context {
    HWND window{}; HIMC value{};
    explicit Context(HWND w) : window(w), value(ImmGetContext(w)) {}
    ~Context() { if (value) ImmReleaseContext(window, value); }
};
bool same_user_and_session(HANDLE caller_token) {
    Handle own_token;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &own_token.value)) return false;
    TOKEN_TYPE type{};
    DWORD caller_session{}, own_session{}, returned{};
    if (!GetTokenInformation(caller_token, TokenType, &type, sizeof(type), &returned) || type != TokenPrimary ||
        !GetTokenInformation(caller_token, TokenSessionId, &caller_session, sizeof(caller_session), &returned) ||
        !GetTokenInformation(own_token.value, TokenSessionId, &own_session, sizeof(own_session), &returned) ||
        caller_session != own_session) return false;
    auto user = [](HANDLE token) {
        DWORD size{}; GetTokenInformation(token, TokenUser, nullptr, 0, &size);
        if (!size || size > 65536) return std::vector<std::byte>{};
        std::vector<std::byte> bytes(size);
        if (!GetTokenInformation(token, TokenUser, bytes.data(), size, &size)) bytes.clear();
        return bytes;
    };
    const auto a = user(caller_token), b = user(own_token.value);
    return !a.empty() && !b.empty() && EqualSid(reinterpret_cast<const TOKEN_USER*>(a.data())->User.Sid,
                                               reinterpret_cast<const TOKEN_USER*>(b.data())->User.Sid);
}
bool valid_controller(const Channel& channel) {
    Handle owned_process, owned_token;
    HANDLE process{}, token{};
    if (channel.controller_process_handle || channel.controller_token_handle) {
        if (!channel.controller_process_handle || !channel.controller_token_handle) return false;
        process = decode_handle(channel.controller_process_handle);
        token = decode_handle(channel.controller_token_handle);
    } else {
        owned_process.value = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, channel.controller_pid);
        process = owned_process.value;
        if (!process || !OpenProcessToken(process, TOKEN_QUERY, &owned_token.value)) return false;
        token = owned_token.value;
    }
    if (!process || GetProcessId(process) != channel.controller_pid ||
        WaitForSingleObject(process, 0) != WAIT_TIMEOUT || !same_user_and_session(token)) return false;
    // This callback borrows the target's stack (only 128 KiB on UE's splash
    // thread). Reuse one uninitialized heap buffer for all three path queries.
    constexpr DWORD capacity = 32768;
    auto path = std::make_unique_for_overwrite<wchar_t[]>(capacity);
    const DWORD module_length = GetModuleFileNameW(module, path.get(), capacity);
    if (!module_length || module_length >= capacity) return false;
    // AppContainer may return an NT device path even for a Win32-path query.
    // Resolve the actual DLL file and compare both sides in the same native
    // namespace, including installations reached through a directory alias.
    Handle file{CreateFileW(path.get(), FILE_READ_ATTRIBUTES,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr)};
    if (file.value == INVALID_HANDLE_VALUE) { file.value = nullptr; return false; }
    const DWORD native_length = GetFinalPathNameByHandleW(file.value, path.get(), capacity,
        VOLUME_NAME_NT | FILE_NAME_NORMALIZED);
    if (!native_length || native_length >= capacity) return false;
    const std::wstring_view native(path.get(), native_length);
    const auto separator = native.find_last_of(L"\\/");
    if (separator == native.npos) return false;
    std::wstring expected(native.substr(0, separator + 1));
    expected += L"YinputGuard.exe";
    DWORD length = capacity;
    if (!QueryFullProcessImageNameW(process, PROCESS_NAME_NATIVE, path.get(), &length) ||
        !length || length >= capacity) return false;
    return CompareStringOrdinal(expected.c_str(), -1, path.get(), static_cast<int>(length), TRUE) == CSTR_EQUAL;
}
bool current(Channel& channel) {
    const auto now = GetTickCount64();
    if (InterlockedCompareExchange(&channel.valid, 0, 0) == 0 || now >= channel.deadline ||
        channel.deadline - now > 1000 || encode_window(GetForegroundWindow()) != channel.foreground) return false;
    Handle owned_controller;
    HANDLE controller = decode_handle(channel.controller_process_handle);
    if (!controller) {
        owned_controller.value = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, channel.controller_pid);
        controller = owned_controller.value;
    }
    if (!controller || GetProcessId(controller) != channel.controller_pid || WaitForSingleObject(controller, 0) != WAIT_TIMEOUT) return false;
    DWORD pid{};
    const auto thread = GetWindowThreadProcessId(decode_window(channel.focus), &pid);
    GUITHREADINFO info{sizeof(GUITHREADINFO)};
    return pid == channel.target_pid && pid == GetCurrentProcessId() && thread == channel.target_thread &&
        thread == GetCurrentThreadId() && GetGUIThreadInfo(thread, &info) && encode_window(info.hwndFocus) == channel.focus;
}
Response observe(HWND window) {
    Response r{};
    Apartment apartment;
    if (FAILED(apartment.status) && apartment.status != RPC_E_CHANGED_MODE) return r;
    ComPtr<ITfInputProcessorProfileMgr> profiles;
    TF_INPUTPROCESSORPROFILE profile{};
    if (FAILED(CoCreateInstance(CLSID_TF_InputProcessorProfiles, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&profiles))) ||
        profiles->GetActiveProfile(GUID_TFCAT_TIP_KEYBOARD, &profile) != S_OK || profile.langid != 0x0804 ||
        !IsEqualGUID(profile.clsid, pinyin_class) || !IsEqualGUID(profile.guidProfile, pinyin_profile)) {
        r.status = Status::unsupported; return r;
    }
    r.pinyin = TRUE;
    Context context(window);
    if (!context.value) return r;
    r.open = ImmGetOpenStatus(context.value);
    r.conversion_ok = ImmGetConversionStatus(context.value, &r.conversion, &r.sentence);
    const LONG bytes = ImmGetCompositionStringW(context.value, GCS_COMPSTR, nullptr, 0);
    if (!r.conversion_ok || bytes < 0) { r.status = Status::composition_unknown; return r; }
    r.composition = bytes > 0 ? 1 : -1;
    // TSF controls can have a composition not reflected in the IMM buffer.
    // Enumerate only composition objects; never inspect ranges or text.
    ComPtr<ITfThreadMgr> manager;
    ComPtr<ITfDocumentMgr> document;
    ComPtr<ITfContext> top;
    if (SUCCEEDED(CoCreateInstance(CLSID_TF_ThreadMgr, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&manager))) &&
        manager->GetFocus(&document) == S_OK && document && document->GetTop(&top) == S_OK && top) {
        r.composition = yig::win32::composition_from_context(top.Get(), bytes);
    }
    r.status = r.composition < 0 ? Status::composition_unknown : Status::ok;
    return r;
}
Response execute(Channel& channel) {
    if (!current(channel)) { Response r{}; r.status = Status::stale; return r; }
    const auto window = decode_window(channel.focus);
    auto r = observe(window);
    if (r.status != Status::ok || channel.command == Command::query) return r;
    if (!current(channel)) { r.status = Status::stale; return r; }
    Context context(window);
    if (!context.value) { r.status = Status::unavailable; return r; }
    if (channel.command == Command::cancel) {
        if (r.composition == 0) return r;
        if (!current(channel)) { r.status = Status::stale; return r; }
        ImmNotifyIME(context.value, NI_COMPOSITIONSTR, CPS_CANCEL, 0);
        r = observe(window);
        if (r.status == Status::ok && r.composition != 0) r.status = Status::unverified;
        return r;
    }
    if (channel.command != Command::english && channel.command != Command::chinese) {
        r.status = Status::unsupported; return r;
    }
    if (r.composition != 0) { r.status = Status::composing; return r; }
    const bool chinese = channel.command == Command::chinese;
    if (!current(channel)) { r.status = Status::stale; return r; }
    ImmSetOpenStatus(context.value, chinese ? TRUE : FALSE);
    if (chinese && current(channel)) ImmSetConversionStatus(context.value, r.conversion | IME_CMODE_NATIVE, r.sentence);
    // The caller must verify on a subsequent message; immediate echo is not synchronization.
    r = observe(window);
    if (r.status == Status::ok) r.status = Status::unverified;
    return r;
}
}

#if defined(_MSC_VER) && defined(_M_IX86)
// WINAPI uses stdcall decoration on x86; both hosts request the same stable name.
#pragma comment(linker, "/EXPORT:YigImeHook=_YigImeHook@12")
#endif
extern "C" __declspec(dllexport) LRESULT CALLBACK YigImeHook(int code, WPARAM wparam, LPARAM lparam) {
    static thread_local bool executing{};
    if (code >= 0 && !executing) {
        const auto* call = reinterpret_cast<const CWPSTRUCT*>(lparam);
        if (call->message == RegisterWindowMessageW(yig::win32::bridge::message_name)) {
            auto* channel = static_cast<yig::win32::bridge::Channel*>(MapViewOfFile(
                reinterpret_cast<HANDLE>(call->lParam), FILE_MAP_ALL_ACCESS, 0, 0, sizeof(yig::win32::bridge::Channel)));
            if (channel) {
                using namespace yig::win32::bridge;
                if (channel->magic == signature && channel->version == protocol_version && channel->cookie == call->wParam &&
                    channel->focus == encode_window(call->hwnd) && channel->target_pid == GetCurrentProcessId() &&
                    channel->target_thread == GetCurrentThreadId() &&
                    InterlockedCompareExchange(&channel->state, working, pending) == pending) {
                    executing = true;
                    try {
                        channel->response = valid_controller(*channel) ? execute(*channel) : Response{};
                    } catch (...) { channel->response = {}; }
                    InterlockedExchange(&channel->state, complete);
                    executing = false;
                }
                UnmapViewOfFile(channel);
            }
        }
    }
    return CallNextHookEx(nullptr, code, wparam, lparam);
}

BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) module = instance;
    return TRUE;
}
