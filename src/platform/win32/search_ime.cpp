#include "platform/win32/search_ime.h"
#include <imm.h>
#include <ole2.h>
#include <UIAutomation.h>
#include <wrl/client.h>
#include <array>
#include <chrono>
#include <thread>

namespace yig::win32 {
namespace {
using Microsoft::WRL::ComPtr;
using namespace std::chrono_literals;

struct Apartment {
    HRESULT hr{CoInitializeEx(nullptr, COINIT_MULTITHREADED)};
    ~Apartment() { if (SUCCEEDED(hr)) CoUninitialize(); }
};
struct StringProperty {
    BSTR value{};
    ~StringProperty() { SysFreeString(value); }
    std::wstring_view view() const { return value ? std::wstring_view(value, SysStringLen(value)) : std::wstring_view{}; }
};
bool equal_name(std::wstring_view a, std::wstring_view b) {
    return a.size() == b.size() && CompareStringOrdinal(a.data(), static_cast<int>(a.size()),
        b.data(), static_cast<int>(b.size()), TRUE) == CSTR_EQUAL;
}
std::optional<Mode> label_mode(std::wstring_view label) {
    // Only the mode button has this accessible name. Other system buttons and
    // the language/layout picker share its automation ID and control class.
    for (std::wstring_view prefix : {L"任务栏输入指示器", L"任务栏输入指示", L"Taskbar input indicator", L"Input indicator"}) {
        if (!equal_name(label.substr(0, prefix.size()), prefix)) continue;
        label.remove_prefix(prefix.size());
        const auto first = label.find_first_not_of(L" \r\n\t,:：，-");
        if (first == label.npos) return {};
        label = label.substr(first);
        label = label.substr(0, label.find_first_of(L"\r\n"));
        label = label.substr(0, label.find_last_not_of(L" \t") + 1);
        if (label == L"中文模式" || equal_name(label, L"Chinese mode")) return Mode::chinese;
        if (label == L"英语模式" || label == L"英文模式" || equal_name(label, L"English mode")) return Mode::english;
        return {};
    }
    return {};
}
class Taskbar {
public:
    explicit Taskbar(IUIAutomation& automation) : automation_(automation) {}
    std::optional<Mode> find_indicator() {
        const HWND tray = FindWindowW(L"Shell_TrayWnd", nullptr);
        DWORD shell{};
        if (!tray || !GetWindowThreadProcessId(tray, &pid_) ||
            !GetWindowThreadProcessId(GetShellWindow(), &shell) || pid_ != shell) return {};
        VARIANT property{};
        property.vt = VT_BSTR; property.bstrVal = SysAllocString(L"SystemTray.NormalButton");
        if (!property.bstrVal) return {};
        const HRESULT hr = automation_.CreatePropertyCondition(UIA_ClassNamePropertyId, property, &buttons_);
        VariantClear(&property);
        if (FAILED(hr) || !buttons_) return {};
        // With Search open, the root taskbar can expose zero UIA children.
        // Bind directly to its XAML input site, which owns the same mode button.
        EnumChildWindows(tray, visit_site, reinterpret_cast<LPARAM>(this));
        if (!indicator_) inspect(tray);
        return indicator_;
    }
private:
    static BOOL CALLBACK visit_site(HWND hwnd, LPARAM data) {
        auto& self = *reinterpret_cast<Taskbar*>(data);
        wchar_t cls[96]{};
        DWORD pid{};
        if (GetWindowThreadProcessId(hwnd, &pid) && pid == self.pid_ &&
            GetClassNameW(hwnd, cls, 96) && std::wstring_view(cls) == L"Windows.UI.Input.InputSite.WindowClass")
            self.inspect(hwnd);
        return !self.indicator_;
    }
    void inspect(HWND hwnd) {
        ComPtr<IUIAutomationElement> root;
        ComPtr<IUIAutomationElementArray> candidates;
        if (FAILED(automation_.ElementFromHandle(hwnd, &root)) || !root ||
            FAILED(root->FindAll(TreeScope_Descendants, buttons_.Get(), &candidates)) || !candidates) return;
        int count{};
        if (FAILED(candidates->get_Length(&count))) return;
        for (int i = 0; i < count; ++i) {
            ComPtr<IUIAutomationElement> item;
            StringProperty id, name;
            int pid{}; BOOL enabled{};
            if (FAILED(candidates->GetElement(i, &item)) || !item ||
                FAILED(item->get_CurrentProcessId(&pid)) || static_cast<DWORD>(pid) != pid_ ||
                FAILED(item->get_CurrentAutomationId(&id.value)) || id.view() != L"SystemTrayIcon" ||
                FAILED(item->get_CurrentIsEnabled(&enabled)) || !enabled ||
                FAILED(item->get_CurrentName(&name.value))) continue;
            if (const auto mode = label_mode(name.view())) { indicator_ = mode; return; }
        }
    }
    IUIAutomation& automation_;
    DWORD pid_{};
    ComPtr<IUIAutomationCondition> buttons_;
    std::optional<Mode> indicator_;
};

class SearchEdit {
public:
    SearchEdit(IUIAutomation& automation, const InputContext& expected, const std::atomic<bool>& cancelled)
        : automation_(automation), expected_(expected), cancelled_(cancelled) {}
    bool bind() {
        int pid{}; CONTROLTYPEID type{}; StringProperty id;
        return window_current() && SUCCEEDED(automation_.GetFocusedElement(&element_)) && element_ &&
            SUCCEEDED(element_->get_CurrentProcessId(&pid)) && static_cast<DWORD>(pid) == expected_.process &&
            SUCCEEDED(element_->get_CurrentControlType(&type)) && type == UIA_EditControlTypeId &&
            SUCCEEDED(element_->get_CurrentAutomationId(&id.value)) &&
            (id.view() == L"SearchTextBox" || id.view() == L"StartMenuSearchBox") &&
            SUCCEEDED(element_->GetCurrentPatternAs(UIA_TextEditPatternId, IID_PPV_ARGS(&text_edit_))) && text_edit_ &&
            window_current();
    }
    bool window_current() const {
        if (cancelled_.load() || GetForegroundWindow() != expected_.foreground) return false;
        DWORD pid{};
        GUITHREADINFO info{sizeof(info)};
        return GetWindowThreadProcessId(expected_.focus, &pid) == expected_.thread && pid == expected_.process &&
            GetGUIThreadInfo(expected_.thread, &info) && info.hwndFocus == expected_.focus &&
            GetKeyboardLayout(expected_.thread) == expected_.layout;
    }
    bool current() const {
        ComPtr<IUIAutomationElement> now; BOOL same{};
        return window_current() && SUCCEEDED(automation_.GetFocusedElement(&now)) && now &&
            SUCCEEDED(automation_.CompareElements(element_.Get(), now.Get(), &same)) && same && window_current();
    }
    Composition composition() const {
        ComPtr<IUIAutomationTextRange> range;
        if (!current() || text_edit_->GetActiveComposition(&range) != S_OK || !window_current())
            return Composition::unknown;
        // Only ask whether a range exists. Never request its text or select it.
        return range ? Composition::active : Composition::none;
    }
private:
    IUIAutomation& automation_;
    const InputContext& expected_;
    const std::atomic<bool>& cancelled_;
    ComPtr<IUIAutomationElement> element_;
    ComPtr<IUIAutomationTextEditPattern> text_edit_;
};
bool keys_released(UINT shortcut) {
    for (const UINT key : std::array<UINT, 7>{shortcut, VK_CONTROL, VK_MENU, VK_SHIFT, VK_LWIN, VK_RWIN, VK_ESCAPE})
        if (GetAsyncKeyState(static_cast<int>(key)) & 0x8000) return false;
    return true;
}
bool prepare_switch(const SearchEdit& edit, UINT shortcut, const std::function<bool()>& confirm_pinyin) {
    if (shortcut == 0 || shortcut > 255) return false;
    // Only Escape sends keyboard input and must wait for the physical shortcut to be released.
    const auto initial = edit.composition();
    if (initial != Composition::active) return initial == Composition::none;
    const auto release_by = std::chrono::steady_clock::now() + 800ms;
    while (!keys_released(shortcut)) {
        if (!edit.window_current() || std::chrono::steady_clock::now() >= release_by) return false;
        std::this_thread::sleep_for(10ms);
    }
    if (!confirm_pinyin()) return false;
    const auto composition = edit.composition();
    if (composition != Composition::active) return composition == Composition::none;
    // One cancellation per physical hotkey. Ctrl+Esc would open Start, so
    // recheck the physical modifiers immediately before delivering the pair.
    INPUT escape[2]{};
    for (auto& key : escape) { key.type = INPUT_KEYBOARD; key.ki.wVk = VK_ESCAPE; }
    escape[1].ki.dwFlags = KEYEVENTF_KEYUP;
    if (!edit.current() || !keys_released(shortcut) || !edit.window_current() ||
        SendInput(2, escape, sizeof(INPUT)) != 2) return false;
    const auto cancelled_by = std::chrono::steady_clock::now() + 400ms;
    do {
        const auto after = edit.composition();
        if (after != Composition::active) return after == Composition::none;
        std::this_thread::sleep_for(15ms);
    } while (std::chrono::steady_clock::now() < cancelled_by);
    return false;
}

bool set_search_mode(const InputContext& context, const SearchEdit& edit, Mode desired,
                     const std::function<bool()>& confirm_pinyin) {
    // WM_IME_CONTROL commands understood by the input thread's default IME window.
    constexpr WPARAM get_conversion = 0x0001, set_conversion = 0x0002;
    constexpr WPARAM get_open = 0x0005, set_open = 0x0006;
    const auto deadline = std::chrono::steady_clock::now() + 350ms;
    const auto control = [&](WPARAM command, LPARAM value = 0) -> MessageResult {
        DWORD pid{};
        if (!context.ime || GetWindowThreadProcessId(context.ime, &pid) != context.thread ||
            pid != context.process || ImmGetDefaultIMEWnd(context.focus) != context.ime ||
            edit.composition() != Composition::none || std::chrono::steady_clock::now() >= deadline) return {};
        return send_bounded(context.ime, WM_IME_CONTROL, command, value, deadline);
    };
    if (!confirm_pinyin()) return false;
    if (desired == Mode::chinese) {
        const auto open = control(get_open);
        if (open.status != Access::ok) return false;
        if (!open.value && control(set_open, TRUE).status != Access::ok) return false;
    }
    // Opening the IME can change its flags. Preserve width, punctuation and
    // other conversion settings from the same input thread.
    const auto conversion = control(get_conversion);
    if (conversion.status != Access::ok) return false;
    const auto flags = conversion_for(desired, static_cast<DWORD>(conversion.value));
    const auto set = control(set_conversion, static_cast<LPARAM>(flags));
    return set.status == Access::ok && set.value == 0;
}
}

bool is_search_host(std::wstring_view executable) {
    const auto base = executable.substr(executable.find_last_of(L"\\/") + 1);
    if (!equal_name(base, L"SearchHost.exe") && !equal_name(base, L"StartMenuExperienceHost.exe")) return false;
    wchar_t windows[MAX_PATH]{};
    const UINT length = GetWindowsDirectoryW(windows, MAX_PATH);
    if (!length || length >= MAX_PATH || !equal_name(executable.substr(0, length), {windows, length})) return false;
    const auto relative = executable.substr(length);
    return equal_name(relative, L"\\SystemApps\\MicrosoftWindows.Client.CBS_cw5n1h2txyewy\\SearchHost.exe") ||
        equal_name(relative, L"\\SystemApps\\Microsoft.Windows.StartMenuExperienceHost_cw5n1h2txyewy\\StartMenuExperienceHost.exe");
}

Sync sync_search_ime(const InputContext& context, const Operation& operation, const std::atomic<bool>& cancelled,
                     const std::function<bool()>& confirm_pinyin, std::optional<Mode>& observed, std::wstring& detail) {
    observed.reset();
    detail = L"未识别搜索输入框或微软拼音的系统模式按钮";
    Apartment apartment;
    ComPtr<IUIAutomation2> automation;
    if (FAILED(apartment.hr) || FAILED(CoCreateInstance(CLSID_CUIAutomation8, nullptr, CLSCTX_INPROC_SERVER,
                                                       IID_PPV_ARGS(&automation)))) return Sync::unsupported;
    automation->put_ConnectionTimeout(350);
    automation->put_TransactionTimeout(350);
    SearchEdit edit(*automation.Get(), context, cancelled);
    if (!edit.bind()) return Sync::unsupported;
    auto indicator = Taskbar(*automation.Get()).find_indicator();
    if (!indicator || !edit.current()) return Sync::unsupported;
    observed = indicator;
    if (!operation.desired || !operation.hotkey_vk || !operation.cancel_allowed) {
        const auto composition = edit.composition();
        if (composition == Composition::unknown) { observed.reset(); return Sync::unsupported; }
        if (composition == Composition::active) {
            detail = L"等待搜索框中的拼音组合结束"; return Sync::waiting;
        }
        if (!operation.desired || observed == operation.desired) {
            detail = L"已读回系统搜索的微软拼音模式"; return Sync::verified;
        }
        detail = L"系统搜索保留当前输入，按快捷键切换"; return Sync::unsynchronized;
    }
    if (!prepare_switch(edit, operation.hotkey_vk, confirm_pinyin)) {
        detail = L"搜索焦点、按键释放或候选取消未确认，未切换"; return Sync::unsynchronized;
    }
    indicator = Taskbar(*automation.Get()).find_indicator();
    if (!indicator || edit.composition() != Composition::none) {
        detail = L"未确认当前搜索框和系统输入模式"; return Sync::unsynchronized;
    }
    if (indicator != operation.desired && !set_search_mode(context, edit, *operation.desired, confirm_pinyin)) {
        detail = L"搜索输入框未完成模式切换"; return Sync::unsynchronized;
    }
    // Read the indicator without activating Explorer. Typing can already
    // have started a new composition when the requested mode becomes visible.
    const auto verify_by = std::chrono::steady_clock::now() + 500ms;
    do {
        if (!edit.current()) break;
        indicator = Taskbar(*automation.Get()).find_indicator();
        if (indicator == operation.desired && edit.current() && confirm_pinyin()) {
            observed = indicator; detail = L"已验证系统搜索的微软拼音模式"; return Sync::verified;
        }
        std::this_thread::sleep_for(20ms);
    } while (std::chrono::steady_clock::now() < verify_by);
    detail = L"系统搜索的模式切换未获确认"; return Sync::unsynchronized;
}
}
