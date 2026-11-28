#pragma once
#include "core/policy.h"
#include "platform/win32/ime_access.h"
#include <atomic>
#include <functional>
#include <string>
#include <string_view>

namespace yig::win32 {
bool is_search_host(std::wstring_view executable);
Sync sync_search_ime(const InputContext& context, const Operation& operation, const std::atomic<bool>& cancelled,
                     const std::function<bool()>& confirm_pinyin, std::optional<Mode>& observed, std::wstring& detail);
}
