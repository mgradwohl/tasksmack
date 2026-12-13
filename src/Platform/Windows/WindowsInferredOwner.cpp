#include "WindowsInferredOwner.h"

#ifdef _WIN32

#include "OrdinalCase.h"
#include "WinString.h"
#include "WindowsHandles.h"
#include "WindowsProcessProbeMath.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <initializer_list>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace Platform::Windows
{

std::vector<std::byte> ntAuthoritySid(std::initializer_list<DWORD> subAuthorities)
{
    // Revision 1, how many sub-authorities, the 6-byte authority (5, NT's, highest byte first), then each as a DWORD.
    std::vector<std::byte> sid{
        std::byte{1},
        static_cast<std::byte>(subAuthorities.size()),
        std::byte{0},
        std::byte{0},
        std::byte{0},
        std::byte{0},
        std::byte{0},
        std::byte{5},
    };
    const std::size_t header = sid.size();
    sid.resize(header + (subAuthorities.size() * sizeof(DWORD)));
    std::memcpy(std::span(sid).subspan(header).data(), subAuthorities.begin(), subAuthorities.size() * sizeof(DWORD));
    return sid;
}

std::optional<AccountName> serviceAccount(const NameOfSid& nameOf, std::wstring_view startName, std::wstring_view computer)
{
    struct WellKnown
    {
        std::wstring_view name;
        DWORD rid;
    };
    constexpr std::array WELL_KNOWN{
        WellKnown{.name = L"LocalSystem", .rid = 18},
        WellKnown{.name = L".\\LocalSystem", .rid = 18},
        WellKnown{.name = L"NT AUTHORITY\\SYSTEM", .rid = 18},
        WellKnown{.name = L"NT AUTHORITY\\LocalService", .rid = 19},
        WellKnown{.name = L"NT AUTHORITY\\Local Service", .rid = 19},
        WellKnown{.name = L"NT AUTHORITY\\NetworkService", .rid = 20},
        WellKnown{.name = L"NT AUTHORITY\\Network Service", .rid = 20},
    };
    for (const WellKnown& known : WELL_KNOWN)
    {
        if (equalsOrdinalIgnoreCase(known.name, startName))
        {
            return nameOf(ntAuthoritySid({known.rid}));
        }
    }
    const std::size_t separator = startName.find(L'\\');
    if (separator == std::wstring_view::npos || separator == 0 || separator + 1 == startName.size())
    {
        return std::nullopt;
    }
    std::wstring_view domain = startName.substr(0, separator);
    if (domain == L".")
    {
        domain = computer;
    }
    return AccountName{.user = WinString::wideToUtf8(startName.substr(separator + 1)), .domain = WinString::wideToUtf8(domain)};
}

namespace
{

constexpr std::wstring_view DESKTOP_WINDOW_MANAGER = L"dwm.exe";
constexpr std::wstring_view FONT_DRIVER_HOST = L"fontdrvhost.exe";

} // namespace

bool hasSessionAccount(std::wstring_view imageName) noexcept
{
    return equalsOrdinalIgnoreCase(imageName, DESKTOP_WINDOW_MANAGER) || equalsOrdinalIgnoreCase(imageName, FONT_DRIVER_HOST);
}

std::vector<std::byte> sessionAccountSid(std::wstring_view imageName, std::wstring_view parentImageName, DWORD session)
{
    if (!hasSessionAccount(imageName) ||
        (!equalsOrdinalIgnoreCase(parentImageName, L"winlogon.exe") && !equalsOrdinalIgnoreCase(parentImageName, L"wininit.exe")))
    {
        return {};
    }
    constexpr DWORD WINDOW_MANAGER_RID = 90;   // S-1-5-90-0-<session>: "Window Manager\DWM-1"
    constexpr DWORD FONT_DRIVER_HOST_RID = 96; // S-1-5-96-0-<session>: "Font Driver Host\UMFD-1"
    return ntAuthoritySid(
        {equalsOrdinalIgnoreCase(imageName, DESKTOP_WINDOW_MANAGER) ? WINDOW_MANAGER_RID : FONT_DRIVER_HOST_RID, 0, session});
}

std::optional<AccountName> ServiceHostAccounts::accountOf(std::uint32_t pid, const NameOfSid& nameOf)
{
    if (!m_Listed)
    {
        m_Listed = true; // once a sample, whether or not it can be read
        list();
    }
    const auto services = m_ServicesByPid.find(pid);
    if (services == m_ServicesByPid.end())
    {
        return std::nullopt;
    }
    // Services share a process only when they share an account, so the first one that can be read answers.
    for (const std::wstring& service : services->second)
    {
        if (std::optional<AccountName> account = serviceAccount(nameOf, startName(service), m_Computer); account.has_value())
        {
            return account;
        }
    }
    return std::nullopt;
}

void ServiceHostAccounts::list()
{
    m_ServicesByPid.clear();
    if (!m_Scm)
    {
        m_Scm = InjectableServiceHandle(m_Api.openSCManager(nullptr, nullptr, SC_MANAGER_CONNECT | SC_MANAGER_ENUMERATE_SERVICE),
                                        InjectedServiceHandleCloser{.close = m_Api.closeServiceHandle});
        if (!m_Scm)
        {
            return;
        }
    }
    if (m_Computer.empty())
    {
        std::array<wchar_t, MAX_COMPUTERNAME_LENGTH + 1> name{};
        DWORD length = MAX_COMPUTERNAME_LENGTH + 1;
        if (GetComputerNameW(name.data(), &length) != FALSE)
        {
            m_Computer.assign(name.data(), length);
        }
    }
    DWORD resume = 0;
    std::vector<ENUM_SERVICE_STATUS_PROCESSW> buffer(256);
    for (;;)
    {
        DWORD needed = 0;
        DWORD count = 0;
        const DWORD from = resume;
        const BOOL ok = m_Api.enumServicesStatusEx(m_Scm.get(),
                                                   SC_ENUM_PROCESS_INFO,
                                                   SERVICE_WIN32,
                                                   SERVICE_ACTIVE,
                                                   reinterpret_cast<LPBYTE>(buffer.data()),
                                                   static_cast<DWORD>(buffer.size() * sizeof(ENUM_SERVICE_STATUS_PROCESSW)),
                                                   &needed,
                                                   &count,
                                                   &resume,
                                                   nullptr);
        if (ok == FALSE && GetLastError() != ERROR_MORE_DATA)
        {
            m_Scm.reset(); // opened again next time: the Service Control Manager may have restarted
            return;
        }
        for (const ENUM_SERVICE_STATUS_PROCESSW& service : std::span(buffer).first(std::min<std::size_t>(count, buffer.size())))
        {
            if (service.ServiceStatusProcess.dwProcessId != 0 && service.lpServiceName != nullptr)
            {
                m_ServicesByPid[service.ServiceStatusProcess.dwProcessId].emplace_back(service.lpServiceName);
            }
        }
        if (ok != FALSE || (count == 0 && resume == from && needed <= buffer.size() * sizeof(ENUM_SERVICE_STATUS_PROCESSW)))
        {
            return; // all of them, or a list that isn't getting anywhere
        }
        buffer.resize(std::max(buffer.size(), (needed / sizeof(ENUM_SERVICE_STATUS_PROCESSW)) + 1));
    }
}

std::wstring ServiceHostAccounts::startName(const std::wstring& service) const
{
    const InjectableServiceHandle opened(m_Api.openService(m_Scm.get(), service.c_str(), SERVICE_QUERY_CONFIG),
                                         InjectedServiceHandleCloser{.close = m_Api.closeServiceHandle});
    if (!opened)
    {
        return {};
    }
    constexpr std::size_t MAX_CONFIG_BYTES = std::size_t{8} * 1024; // QueryServiceConfigW's documented maximum
    alignas(QUERY_SERVICE_CONFIGW) std::array<std::byte, MAX_CONFIG_BYTES> bytes{};
    auto* const config = reinterpret_cast<QUERY_SERVICE_CONFIGW*>(bytes.data());
    DWORD needed = 0;
    if (m_Api.queryServiceConfig(opened.get(), config, static_cast<DWORD>(bytes.size()), &needed) == FALSE ||
        config->lpServiceStartName == nullptr)
    {
        return {};
    }
    return config->lpServiceStartName;
}

} // namespace Platform::Windows

#endif // _WIN32
