#include "platform/win32/hotkey.h"
#include "storage/settings_store.h"

namespace yig::win32 {
Hotkey::Hotkey(HWND owner, int first_id, int second_id) noexcept
    : owner_(owner), thread_(GetCurrentThreadId()), first_id_(first_id), second_id_(second_id) {}
Hotkey::~Hotkey() { release(); }
bool Hotkey::check_context(std::wstring& error) const {
    error.clear();
    if (GetCurrentThreadId() != thread_ || !IsWindow(owner_) ||
        GetWindowThreadProcessId(owner_, nullptr) != thread_) {
        error = L"快捷键必须由所属窗口的界面线程管理。";
        return false;
    }
    if (first_id_ <= 0 || second_id_ <= 0 || first_id_ > 0xbfff ||
        second_id_ > 0xbfff || first_id_ == second_id_) {
        error = L"快捷键注册标识无效。";
        return false;
    }
    return true;
}
bool Hotkey::prepare(UINT modifiers, UINT key, std::wstring& error) {
    if (!check_context(error) ||
        !storage::validate_settings(storage::Settings{modifiers, key}, error)) return false;
    if (active_id_ != 0 && active_modifiers_ == modifiers && active_key_ == key) {
        rollback();
        return true;
    }
    if (candidate_id_ != 0 && candidate_modifiers_ == modifiers && candidate_key_ == key)
        return true;
    rollback();
    const int candidate = active_id_ == first_id_ ? second_id_ : first_id_;
    if (!RegisterHotKey(owner_, candidate, modifiers | MOD_NOREPEAT, key)) {
        const DWORD code = GetLastError();
        error = L"无法注册快捷键：组合键可能已被其他程序占用或由 Windows 保留（错误 " +
            std::to_wstring(code) + L"）。请改用其他组合键。";
        return false;
    }
    candidate_id_ = candidate;
    candidate_modifiers_ = modifiers;
    candidate_key_ = key;
    return true;
}
bool Hotkey::commit(std::wstring& error) {
    if (!check_context(error)) return false;
    if (candidate_id_ == 0) {
        if (active_id_ != 0) return true;
        error = L"没有可提交的快捷键设置。";
        return false;
    }
    if (active_id_ != 0 && !UnregisterHotKey(owner_, active_id_)) {
        error = L"释放原快捷键失败（错误 " + std::to_wstring(GetLastError()) + L"）。";
        return false;
    }
    active_id_ = candidate_id_;
    active_modifiers_ = candidate_modifiers_;
    active_key_ = candidate_key_;
    candidate_id_ = 0;
    candidate_modifiers_ = candidate_key_ = 0;
    return true;
}
void Hotkey::rollback() noexcept {
    if (candidate_id_ != 0) UnregisterHotKey(owner_, candidate_id_);
    candidate_id_ = 0;
    candidate_modifiers_ = candidate_key_ = 0;
}
bool Hotkey::bind(UINT modifiers, UINT key, std::wstring& error) {
    if (!prepare(modifiers, key, error)) return false;
    if (commit(error)) return true;
    rollback();
    return false;
}
void Hotkey::release() noexcept {
    rollback();
    if (active_id_ != 0) UnregisterHotKey(owner_, active_id_);
    active_id_ = 0;
    active_modifiers_ = active_key_ = 0;
}
bool Hotkey::matches(WPARAM id, LPARAM combination) const noexcept {
    return active_id_ != 0 && id == static_cast<WPARAM>(active_id_) &&
           LOWORD(combination) == active_modifiers_ && HIWORD(combination) == active_key_;
}
}
