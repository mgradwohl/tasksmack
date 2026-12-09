#include "WindowsStartupImpact.h"

#include "WindowsElevation.h"
#include "WindowsHandles.h"

// clang-format off
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
// clang-format on

#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <format>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Platform::WindowsStartupImpact
{

namespace
{

/// %SystemRoot%\System32\wdi\LogFiles\StartupInfo\<SID>_StartupInfo<index>.xml.
[[nodiscard]] std::expected<std::wstring, std::uint32_t> startupInfoPath(int index)
{
    std::array<wchar_t, MAX_PATH> system{};
    const UINT length = GetSystemDirectoryW(system.data(), static_cast<UINT>(system.size()));
    if (length == 0 || length >= system.size())
    {
        return std::unexpected(static_cast<std::uint32_t>(GetLastError()));
    }
    // The current process's user SID as text ("S-1-5-21-...").
    const std::expected<std::wstring, DWORD> sid = Windows::currentUserSidText();
    if (!sid.has_value())
    {
        return std::unexpected(static_cast<std::uint32_t>(sid.error()));
    }
    return std::format(L"{}\\wdi\\LogFiles\\StartupInfo\\{}_StartupInfo{}.xml", std::wstring_view(system.data(), length), *sid, index);
}

/// Reads one StartupInfo file whole. Opened for reading only, sharing everything, so Windows can go on
/// writing or replacing it.
[[nodiscard]] std::expected<std::vector<std::uint8_t>, std::uint32_t> readFile(int index)
{
    const std::expected<std::wstring, std::uint32_t> path = startupInfoPath(index);
    if (!path.has_value())
    {
        return std::unexpected(path.error());
    }
    const Windows::UniqueHandle file(CreateFileW(path->c_str(),
                                                 GENERIC_READ,
                                                 FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                                 nullptr,
                                                 OPEN_EXISTING,
                                                 FILE_ATTRIBUTE_NORMAL,
                                                 nullptr));
    if (!file)
    {
        return std::unexpected(static_cast<std::uint32_t>(GetLastError()));
    }
    LARGE_INTEGER size{};
    if (GetFileSizeEx(file.get(), &size) == FALSE)
    {
        return std::unexpected(static_cast<std::uint32_t>(GetLastError()));
    }
    if (size.QuadPart < 0 || std::cmp_greater(size.QuadPart, MAX_FILE_BYTES))
    {
        return std::unexpected(static_cast<std::uint32_t>(ERROR_FILE_TOO_LARGE));
    }
    std::vector<std::uint8_t> bytes(static_cast<std::size_t>(size.QuadPart));
    std::size_t total = 0;
    while (total < bytes.size())
    {
        DWORD read = 0;
        if (ReadFile(file.get(), bytes.data() + total, static_cast<DWORD>(bytes.size() - total), &read, nullptr) == FALSE)
        {
            return std::unexpected(static_cast<std::uint32_t>(GetLastError()));
        }
        if (read == 0)
        {
            break; // it shrank while being read: what was read is all there is
        }
        total += read;
    }
    bytes.resize(total);
    return bytes;
}

} // namespace

Functions systemFunctions()
{
    return {.readFile = &readFile};
}

} // namespace Platform::WindowsStartupImpact
