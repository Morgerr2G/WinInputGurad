#include "platform/win32/bridge_protocol.h"
#include <imm.h>
#include <msctf.h>
#include <wrl/client.h>
#include <array>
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
bool same_user(HANDLE process) {
    Handle caller_token, own_token;
    if (!OpenProcessToken(process, TOKEN_QUERY, &caller_token.value) ||
        !OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &own_token.value)) return false;
    auto user = [](HANDLE token) {
        DWORD size{}; GetTokenInformation(token, TokenUser, nullptr, 0, &size);
        std::vector<std::byte> bytes(size);
        if (!size || !GetTokenInformation(token, TokenUser, bytes.data(), size, &size)) bytes.clear();
        return bytes;
    };
    const auto a = user(caller_token.value), b = user(own_token.value);
    return !a.empty() && !b.empty() && EqualSid(reinterpret_cast<const TOKEN_USER*>(a.data())->User.Sid,
                                               reinterpret_cast<const TOKEN_USER*>(b.data())->User.Sid);
}
bool valid_controller(DWORD pid) {
    Handle process{OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, pid)};
    if (!process.value || WaitForSingleObject(process.value, 0) != WAIT_TIMEOUT || !same_user(process.value)) return false;
    DWORD session{}, current_session{};
    if (!ProcessIdToSessionId(pid, &session) || !ProcessIdToSessionId(GetCurrentProcessId(), &current_session) ||
        session != current_session) return false;
    std::array<wchar_t, 32768> own_path{}, controller_path{};
    DWORD length = static_cast<DWORD>(controller_path.size());
    if (!GetModuleFileNameW(module, own_path.data(), static_cast<DWORD>(own_path.size())) ||
        !QueryFullProcessImageNameW(process.value, 0, controller_path.data(), &length)) return false;
    const std::wstring path(own_path.data());
    const auto expected = path.substr(0, path.find_last_of(L"\\/") + 1) + L"YinputGuard.exe";
    return CompareStringOrdinal(expected.c_str(), -1, controller_path.data(), -1, TRUE) == CSTR_EQUAL;
}
bool current(Channel& channel) {
    const auto now = GetTickCount64();
    if (InterlockedCompareExchange(&channel.valid, 0, 0) == 0 || now >= channel.deadline ||
        channel.deadline - now > 1000 || encode_window(GetForegroundWindow()) != channel.foreground) return false;
    Handle controller{OpenProcess(SYNCHRONIZE, FALSE, channel.controller_pid)};
    if (!controller.value || WaitForSingleObject(controller.value, 0) != WAIT_TIMEOUT) return false;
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
    ComPtr<ITfContextComposition> compositions;
    ComPtr<IEnumITfCompositionView> enumeration;
    if (SUCCEEDED(CoCreateInstance(CLSID_TF_ThreadMgr, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&manager))) &&
        manager->GetFocus(&document) == S_OK && document && document->GetTop(&top) == S_OK && top &&
        SUCCEEDED(top.As(&compositions)) && compositions->EnumCompositions(&enumeration) == S_OK) {
        ComPtr<ITfCompositionView> composition;
        ULONG count{};
        const HRESULT status = enumeration->Next(1, &composition, &count);
        if (status == S_OK && count != 0) r.composition = 1;
        else if (status == S_FALSE) r.composition = bytes > 0 ? 1 : 0;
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
                        channel->response = valid_controller(channel->controller_pid) ? execute(*channel) : Response{};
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
