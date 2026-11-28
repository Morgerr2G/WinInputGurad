#pragma once
#include <Windows.h>
#include <cstddef>
#include <span>
#include <string>
#include <vector>

namespace yig::win32 {
// An empty SID means an ordinary desktop process. No SID is persisted or logged.
bool app_container_sid(HANDLE process, std::vector<std::byte>& sid, std::wstring& error);
// Grant only this container read/execute access to the bridge file itself.
// Never alter the directory, inherit access to data, or change an existing deny.
bool allow_bridge_read(const std::wstring& library, std::span<const std::byte> sid, std::wstring& error);
}
