#include "protocol.h"
#include <imm.h>
#include <msctf.h>
#include <wrl/client.h>
#include <array>
#include <string_view>

namespace {
using namespace yig::probe;
constexpr GUID pinyin_class{0x81d4e9c9, 0x1d3b, 0x41bc, {0x9e,0x6c,0x4b,0x40,0xbf,0x79,0xe3,0x5e}};
constexpr GUID pinyin_profile{0xfa550b04, 0x5ad7, 0x411f, {0xa5,0xac,0xca,0x03,0x8e,0xc5,0x15,0xd7}};
struct InputContext {
    HWND window{};
    HIMC value{};
    explicit InputContext(HWND target) : window(target), value(ImmGetContext(target)) {}
    ~InputContext() { if (value) ImmReleaseContext(window, value); }
};
bool pinyin_active_here() {
    // The fixture initializes COM. This code runs on its input thread, not on
    // the controller's thread: its TSF profile therefore describes the target.
    Microsoft::WRL::ComPtr<ITfInputProcessorProfileMgr> manager;
    if (FAILED(CoCreateInstance(CLSID_TF_InputProcessorProfiles, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&manager)))) return false;
    TF_INPUTPROCESSORPROFILE profile{};
    return manager->GetActiveProfile(GUID_TFCAT_TIP_KEYBOARD, &profile) == S_OK &&
           profile.langid == 0x0804 && IsEqualGUID(profile.clsid, pinyin_class) &&
           IsEqualGUID(profile.guidProfile, pinyin_profile);
}
LONG compartment(ITfCompartmentMgr* manager, const GUID& id) {
    Microsoft::WRL::ComPtr<ITfCompartment> value;
    if (FAILED(manager->GetCompartment(id, &value))) return -1;
    VARIANT data{};
    if (FAILED(value->GetValue(&data))) return -1;
    const LONG result = data.vt == VT_I4 ? data.lVal : -1;
    VariantClear(&data);
    return result;
}
Response observe(HWND window) {
    Response response{};
    response.pinyin = pinyin_active_here();
    InputContext context(window);
    if (!context.value) { response.result = Result::no_context; return response; }
    response.open = ImmGetOpenStatus(context.value) != FALSE;
    response.conversion_ok = ImmGetConversionStatus(context.value, &response.conversion, &response.sentence) != FALSE;
    response.composition_bytes = ImmGetCompositionStringW(context.value, GCS_COMPSTR, nullptr, 0);
    Microsoft::WRL::ComPtr<ITfThreadMgr> thread_manager;
    if (SUCCEEDED(CoCreateInstance(CLSID_TF_ThreadMgr, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&thread_manager)))) {
        Microsoft::WRL::ComPtr<ITfCompartmentMgr> compartments;
        if (SUCCEEDED(thread_manager.As(&compartments))) {
            response.tsf_open = compartment(compartments.Get(), GUID_COMPARTMENT_KEYBOARD_OPENCLOSE);
            response.tsf_conversion = compartment(compartments.Get(), GUID_COMPARTMENT_KEYBOARD_INPUTMODE_CONVERSION);
        }
    }
    response.result = !response.pinyin ? Result::identity_unknown :
        !response.conversion_ok || response.composition_bytes < 0 ? Result::unknown_composition : Result::ok;
    return response;
}
bool current(const Channel& channel) {
    if (GetTickCount64() >= channel.deadline || GetForegroundWindow() != channel.fixture) return false;
    GUITHREADINFO info{sizeof(GUITHREADINFO)};
    DWORD pid{};
    const DWORD thread = GetWindowThreadProcessId(channel.edit, &pid);
    return pid == GetCurrentProcessId() && thread == GetCurrentThreadId() &&
           GetGUIThreadInfo(thread, &info) && info.hwndFocus == channel.edit;
}
Response execute(Channel& channel) {
    auto response = observe(channel.edit);
    if (channel.command == Command::query || response.result != Result::ok) return response;
    if (!current(channel)) { response.result = Result::stale_context; return response; }
    InputContext context(channel.edit);
    if (!context.value) { response.result = Result::no_context; return response; }
    if (channel.command == Command::cancel) {
        if (response.composition_bytes == 0) { response.api_ok = true; return response; }
        const bool canceled = ImmNotifyIME(context.value, NI_COMPOSITIONSTR, CPS_CANCEL, 0) != FALSE;
        response = observe(channel.edit);
        response.api_ok = canceled;
        if (response.result == Result::ok && response.composition_bytes != 0) response.result = Result::not_verified;
        return response;
    }
    if (channel.command != Command::chinese && channel.command != Command::english) {
        response.result = Result::bad_request; return response;
    }
    if (response.composition_bytes != 0) { response.result = Result::composing; return response; }
    const bool desired_chinese = channel.command == Command::chinese;
    // The IMM view may change again after this hook returns. The controller
    // samples it after message processing and verifies actual input as well.
    bool applied = ImmSetOpenStatus(context.value, desired_chinese ? TRUE : FALSE) != FALSE;
    if (desired_chinese && current(channel)) {
        applied = (ImmSetConversionStatus(context.value, response.conversion | IME_CMODE_NATIVE, response.sentence) != FALSE) && applied;
    }
    response = observe(channel.edit);
    response.api_ok = applied;
    const bool actual_chinese = response.open && (response.conversion & IME_CMODE_NATIVE) != 0;
    if (response.result == Result::ok && actual_chinese != desired_chinese) response.result = Result::not_verified;
    return response;
}
}

extern "C" __declspec(dllexport) LRESULT CALLBACK YigProbeHook(int code, WPARAM wparam, LPARAM lparam) {
    if (code >= 0) {
        const auto* call = reinterpret_cast<const CWPSTRUCT*>(lparam);
        if (call->message == RegisterWindowMessageW(yig::probe::message_name)) {
            const auto section = reinterpret_cast<HANDLE>(call->lParam);
            std::array<wchar_t, 128> name{};
            GetClassNameW(call->hwnd, name.data(), static_cast<int>(name.size()));
            if (std::wstring_view(name.data()) == yig::probe::fixture_class &&
                GetPropW(call->hwnd, yig::probe::channel_property) == section) {
                auto* channel = static_cast<yig::probe::Channel*>(MapViewOfFile(section, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(yig::probe::Channel)));
                if (channel) {
                    if (channel->signature == yig::probe::magic && channel->version == 1 &&
                        channel->fixture_pid == GetCurrentProcessId() && channel->fixture == call->hwnd &&
                        InterlockedCompareExchange(&channel->state, yig::probe::working, yig::probe::pending) == yig::probe::pending) {
                        static thread_local std::uint64_t last_sequence{};
                        if (channel->sequence <= last_sequence || GetTickCount64() >= channel->deadline) {
                            channel->response = {};
                            channel->response.result = yig::probe::Result::bad_request;
                        } else {
                            last_sequence = channel->sequence;
                            channel->response = execute(*channel);
                        }
                        InterlockedExchange(&channel->state, yig::probe::complete);
                    }
                    UnmapViewOfFile(channel);
                }
            }
        }
    }
    return CallNextHookEx(nullptr, code, wparam, lparam);
}
