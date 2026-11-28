#include "platform/win32/privilege_restart.h"
#include <objbase.h>
#include <oleauto.h>
#include <exdisp.h>
#include <servprov.h>
#include <shellapi.h>
#include <shldisp.h>
#include <shlobj.h>
#include <wrl/client.h>

namespace yig::win32 {
namespace {
using Microsoft::WRL::ComPtr;
class ComApartment {
public:
    ComApartment() : result(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE)) {}
    ~ComApartment() { if (SUCCEEDED(result)) CoUninitialize(); }
    HRESULT result;
};
class Variant {
public:
    Variant() { VariantInit(&value); }
    ~Variant() { VariantClear(&value); }
    Variant(const Variant&) = delete;
    Variant& operator=(const Variant&) = delete;
    bool text(std::wstring_view text) {
        value.vt = VT_BSTR;
        value.bstrVal = SysAllocStringLen(text.data(), static_cast<UINT>(text.size()));
        return value.bstrVal != nullptr;
    }
    VARIANT value{};
};
CandidateLaunch failure(std::wstring_view operation, HRESULT result) {
    return {false, false, static_cast<DWORD>(result), windows_error(operation, static_cast<DWORD>(result)), nullptr};
}
CandidateLaunch elevated_launch(std::wstring_view arguments, const std::wstring& executable) {
    const std::wstring parameters(arguments);
    const auto directory = executable.substr(0, executable.find_last_of(L"\\/"));
    SHELLEXECUTEINFOW execute{sizeof(execute)};
    execute.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC | SEE_MASK_FLAG_NO_UI;
    execute.lpVerb = L"runas";
    execute.lpFile = executable.c_str();
    execute.lpParameters = parameters.c_str();
    execute.lpDirectory = directory.c_str();
    execute.nShow = SW_SHOWNORMAL;
    if (!ShellExecuteExW(&execute)) {
        const DWORD code = GetLastError();
        return {false, code == ERROR_CANCELLED, code, windows_error(L"请求管理员权限", code), nullptr};
    }
    if (!execute.hProcess) return {false, false, ERROR_INVALID_HANDLE, L"系统未返回候选实例句柄，已取消交接。", nullptr};
    return {true, false, 0, {}, execute.hProcess};
}
CandidateLaunch normal_launch(std::wstring_view arguments, const ProcessIdentity& original) {
    // Authenticate the existing desktop Shell BEFORE using its COM object. In an
    // over-the-shoulder UAC session this detects the different administrator SID.
    std::wstring error;
    const HWND desktop = GetShellWindow();
    DWORD shell_pid{};
    if (!desktop || !GetWindowThreadProcessId(desktop, &shell_pid) || !shell_pid) {
        return {false, false, ERROR_NOT_FOUND, L"未找到当前桌面的普通权限 Explorer，无法降权重启。", nullptr};
    }
    UniqueHandle shell_process(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, shell_pid));
    const auto shell = shell_process ? process_identity(shell_process.get(), error) : std::nullopt;
    wchar_t windows_directory[MAX_PATH]{};
    const UINT windows_length = GetWindowsDirectoryW(windows_directory, MAX_PATH);
    ProcessIdentity expected_shell;
    if (windows_length != 0 && windows_length < MAX_PATH) {
        expected_shell.executable = std::wstring(windows_directory, windows_length) + L"\\explorer.exe";
    }
    if (!shell || !same_user_session(original, *shell) || shell->elevated ||
        shell->integrity < SECURITY_MANDATORY_MEDIUM_RID || shell->integrity >= SECURITY_MANDATORY_HIGH_RID ||
        !same_executable(*shell, expected_shell)) {
        return {false, false, ERROR_ACCESS_DENIED,
            L"当前桌面 Shell 不是同一用户、同一会话的普通权限 Explorer；原实例保持运行。", nullptr};
    }
    ComApartment apartment;
    if (FAILED(apartment.result)) return failure(L"初始化桌面 Shell COM 环境", apartment.result);
    // This is the Windows ShellWindows collection, not a newly-created
    // Shell.Application object (which could inherit the caller's elevation).
    ComPtr<IShellWindows> windows;
    HRESULT status = CoCreateInstance(CLSID_ShellWindows, nullptr, CLSCTX_LOCAL_SERVER,
                                      IID_PPV_ARGS(windows.GetAddressOf()));
    if (FAILED(status)) return failure(L"连接桌面 Shell 窗口集合", status);
    VARIANT location{};
    VariantInit(&location);
    LONG desktop_handle{};
    ComPtr<IDispatch> desktop_dispatch;
    status = windows->FindWindowSW(&location, &location, SWC_DESKTOP, &desktop_handle,
                                   SWFO_NEEDDISPATCH, desktop_dispatch.GetAddressOf());
    if (status != S_OK || !desktop_dispatch) return failure(L"查找现有桌面 Shell", FAILED(status) ? status : E_FAIL);
    DWORD automation_pid{};
    const HWND automation_window = reinterpret_cast<HWND>(static_cast<LONG_PTR>(desktop_handle));
    GetWindowThreadProcessId(automation_window, &automation_pid);
    if (automation_pid != shell_pid) return failure(L"核验桌面 Shell 进程", E_ACCESSDENIED);
    ComPtr<IServiceProvider> provider;
    status = desktop_dispatch.As(&provider);
    if (FAILED(status)) return failure(L"连接桌面 Shell 服务", status);
    ComPtr<IShellBrowser> browser;
    status = provider->QueryService(SID_STopLevelBrowser, IID_PPV_ARGS(browser.GetAddressOf()));
    if (FAILED(status)) return failure(L"读取桌面 Shell 浏览器", status);
    ComPtr<IShellView> view;
    status = browser->QueryActiveShellView(view.GetAddressOf());
    if (FAILED(status)) return failure(L"读取现有桌面视图", status);
    HWND view_window{};
    status = view->GetWindow(&view_window);
    if (FAILED(status)) return failure(L"读取桌面视图窗口", status);
    GetWindowThreadProcessId(view_window, &automation_pid);
    if (automation_pid != shell_pid || WaitForSingleObject(shell_process.get(), 0) != WAIT_TIMEOUT) {
        return failure(L"核验现有桌面视图所属进程", E_ACCESSDENIED);
    }
    ComPtr<IDispatch> view_dispatch;
    status = view->GetItemObject(SVGIO_BACKGROUND, IID_PPV_ARGS(view_dispatch.GetAddressOf()));
    if (FAILED(status)) return failure(L"读取桌面自动化对象", status);
    ComPtr<IShellFolderViewDual> folder_view;
    status = view_dispatch.As(&folder_view);
    if (FAILED(status)) return failure(L"连接桌面文件夹视图", status);
    ComPtr<IDispatch> application;
    status = folder_view->get_Application(application.GetAddressOf());
    if (FAILED(status)) return failure(L"连接现有 Explorer 应用对象", status);
    ComPtr<IShellDispatch2> shell_dispatch;
    status = application.As(&shell_dispatch);
    if (FAILED(status)) return failure(L"连接 Explorer 启动接口", status);
    Variant file, parameters, directory, operation, show;
    if (!file.text(original.executable) || !parameters.text(arguments) ||
        !directory.text(original.executable.substr(0, original.executable.find_last_of(L"\\/"))) ||
        !operation.text(L"open")) return failure(L"准备普通权限启动参数", E_OUTOFMEMORY);
    show.value.vt = VT_I4;
    show.value.lVal = SW_SHOWNORMAL;
    status = shell_dispatch->ShellExecute(file.value.bstrVal, parameters.value, directory.value,
                                          operation.value, show.value);
    if (FAILED(status)) return failure(L"通过现有 Explorer 启动普通实例", status);
    // COM gives no process handle. The handshake independently checks the PID,
    // creation time, same executable/user/session and actual non-elevated token.
    return {true, false, 0, {}, nullptr};
}
}

HandoffResult restart_with_privilege(bool elevated, const RuntimeSnapshot& snapshot, InstanceLease& lease,
                                     const ControlCallbacks& callbacks, const HandoffTimeouts& timeouts) {
    if (!lease.owns_control()) return {HandoffStatus::paused_error, false, L"当前实例没有控制权，不能切换权限。"};
    std::wstring error;
    const auto identity = current_identity(error);
    if (!identity) return {HandoffStatus::kept_original, false, std::move(error)};
    if (identity->elevated == elevated) return {};
    return perform_handoff(elevated, snapshot, lease, callbacks,
        [&](std::wstring_view arguments) {
            return elevated ? elevated_launch(arguments, identity->executable) : normal_launch(arguments, *identity);
        }, timeouts);
}
}
