#include "WindowsInferredOwner.h"

#ifdef _WIN32

#include "Domain/SamplingConfig.h"
#include "OrdinalCase.h"
#include "WindowsHandles.h"
#include "WindowsNtQuery.h"
#include "WindowsProcessProbeMath.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <initializer_list>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <winternl.h> // UNICODE_STRING; after windows.h, which it needs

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

std::vector<std::byte> sidOfAccountName(AccountNameLookupFn lookUp, const std::wstring& name)
{
    std::vector<std::byte> sid(SECURITY_MAX_SID_SIZE);
    auto sidSize = static_cast<DWORD>(sid.size());
    std::array<wchar_t, 256> domain{}; // not used, but the call fails without room for it: DNS names are shorter
    auto domainLength = static_cast<DWORD>(domain.size());
    SID_NAME_USE use = SidTypeUnknown;
    if (lookUp(nullptr, name.c_str(), sid.data(), &sidSize, domain.data(), &domainLength, &use) == FALSE || IsValidSid(sid.data()) == FALSE)
    {
        return {};
    }
    sid.resize(GetLengthSid(sid.data()));
    return sid;
}

std::optional<AccountName>
serviceAccount(const NameOfSid& nameOf, const SidOfName& sidOf, std::wstring_view startName, std::wstring_view computer)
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
    if (startName.empty())
    {
        return std::nullopt;
    }
    std::wstring name(startName);
    if (startName.starts_with(L".\\"))
    {
        name.replace(0, 1, computer);
    }
    const std::vector<std::byte> sid = sidOf(name);
    return sid.empty() ? std::nullopt : nameOf(sid);
}

namespace
{

constexpr std::wstring_view DESKTOP_WINDOW_MANAGER = L"dwm.exe";
constexpr std::wstring_view FONT_DRIVER_HOST = L"fontdrvhost.exe";

/// NtQuerySystemInformation's SystemProcessIdInformation: a process's image path by its ID.
constexpr ULONG SYSTEM_PROCESS_ID_INFORMATION_CLASS = 88;
struct SystemProcessIdInformation
{
    HANDLE processId;
    UNICODE_STRING imageName; ///< The caller's buffer
};

/// The file name in @p path when it is directly in @p directory, else empty.
std::wstring_view nameIn(std::wstring_view directory, std::wstring_view path)
{
    if (directory.empty() || path.size() <= directory.size() + 1 || path[directory.size()] != L'\\' ||
        !equalsOrdinalIgnoreCase(path.substr(0, directory.size()), directory))
    {
        return {};
    }
    return path.substr(directory.size() + 1);
}

} // namespace

bool hasSessionAccount(std::wstring_view imageName) noexcept
{
    return equalsOrdinalIgnoreCase(imageName, DESKTOP_WINDOW_MANAGER) || equalsOrdinalIgnoreCase(imageName, FONT_DRIVER_HOST);
}

std::wstring kernelImagePath(NtQuerySystemInformationFn query, std::uint32_t pid)
{
    if (query == nullptr)
    {
        return {};
    }
    std::array<wchar_t, 1024> path{}; // a longer one isn't in System32, so isn't of interest
    SystemProcessIdInformation information{
        .processId = reinterpret_cast<HANDLE>(static_cast<std::uintptr_t>(pid)), // NOLINT(performance-no-int-to-ptr)
        .imageName = {.Length = 0, .MaximumLength = static_cast<USHORT>(sizeof(path)), .Buffer = path.data()},
    };
    ULONG returned = 0;
    if (query(SYSTEM_PROCESS_ID_INFORMATION_CLASS, &information, sizeof(information), &returned) < 0)
    {
        return {};
    }
    return {path.data(), std::min<std::size_t>(information.imageName.Length / sizeof(wchar_t), path.size())};
}

std::wstring kernelSystemDirectory()
{
    std::array<wchar_t, MAX_PATH> directory{};
    const UINT length = GetSystemDirectoryW(directory.data(), static_cast<UINT>(directory.size()));
    if (length < 3 || length >= directory.size() || directory[1] != L':')
    {
        return {};
    }
    const std::array<wchar_t, 3> drive{directory[0], L':', L'\0'};
    std::array<wchar_t, MAX_PATH> device{}; // several strings, each with its NUL: the first is the mapping in force
    if (QueryDosDeviceW(drive.data(), device.data(), static_cast<DWORD>(device.size())) == 0)
    {
        return {};
    }
    std::wstring path(device.data());
    path.append(std::wstring_view(directory.data(), length).substr(2)); // after the drive
    return path;
}

std::vector<std::byte>
sessionAccountSid(std::wstring_view imagePath, std::wstring_view parentImagePath, std::wstring_view systemDirectory, DWORD session)
{
    const std::wstring_view imageName = nameIn(systemDirectory, imagePath);
    const std::wstring_view parentImageName = nameIn(systemDirectory, parentImagePath);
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

std::optional<AccountName>
ServiceHostAccounts::accountOf(std::uint32_t pid, std::int64_t createTime, const NameOfSid& nameOf, const SidOfName& sidOf)
{
    const bool stale =
        !m_RefreshedAt.has_value() || m_Now - *m_RefreshedAt >= std::chrono::seconds{Domain::Sampling::SERVICE_LIST_REFRESH_SECONDS};
    // A process created after the time the clock now reads (it was moved back since) needs no check of its own: once
    // startSample() sees the clock behind the list, the list is stale and read again, so m_ListedAtTicks is never after
    // the clock's reading when this compares, and such a process is newer than the list.
    const bool newerThanList = createTime >= m_ListedAtTicks;
    if (!m_ListedThisSample && (stale || newerThanList))
    {
        m_ListedThisSample = true; // once a sample at most, whether or not it can be read
        // Every list reads the accounts anew, not only a stale one: a service whose account changed may have restarted
        // in the process this list was read for, and an inferred owner is kept for the process's life.
        m_StartNames.clear();
        if (list())
        {
            m_RefreshedAt = m_Now;
        }
        else
        {
            m_RefreshedAt.reset(); // read whole next sample
        }
    }
    const auto services = m_ServicesByPid.find(pid);
    if (services == m_ServicesByPid.end())
    {
        return std::nullopt;
    }
    // Services share a process only when they share an account, so the first one that can be read answers.
    for (const std::wstring& service : services->second)
    {
        if (std::optional<AccountName> account = serviceAccount(nameOf, sidOf, startName(service), m_Computer); account.has_value())
        {
            return account;
        }
    }
    return std::nullopt;
}

bool ServiceHostAccounts::list()
{
    m_ServicesByPid.clear();
    if (!m_Scm)
    {
        m_Scm = InjectableServiceHandle(m_Api.openSCManager(nullptr, nullptr, SC_MANAGER_CONNECT | SC_MANAGER_ENUMERATE_SERVICE),
                                        InjectedServiceHandleCloser{.close = m_Api.closeServiceHandle});
        if (!m_Scm)
        {
            return false;
        }
    }
    // Taken before the list is read: a process started before this is in it, if it hosts a service.
    FILETIME listedAt{};
    m_SystemTime(&listedAt);
    m_ListedAtTicks = fileTimeTicks(listedAt);
    if (m_Computer.empty())
    {
        std::array<wchar_t, MAX_COMPUTERNAME_LENGTH + 1> name{};
        DWORD length = MAX_COMPUTERNAME_LENGTH + 1;
        if (GetComputerNameW(name.data(), &length) != FALSE)
        {
            m_Computer.assign(name.data(), length);
        }
    }
    constexpr std::size_t MAX_BUFFER_BYTES = std::size_t{256} * 1024; // EnumServicesStatusExW's documented maximum
    constexpr std::size_t MAX_BUFFER_ENTRIES = MAX_BUFFER_BYTES / sizeof(ENUM_SERVICE_STATUS_PROCESSW);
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
            return false;
        }
        for (const ENUM_SERVICE_STATUS_PROCESSW& service : std::span(buffer).first(std::min<std::size_t>(count, buffer.size())))
        {
            // One that is starting or stopping may carry a process ID that isn't its own.
            const DWORD state = service.ServiceStatusProcess.dwCurrentState;
            const bool ownsProcess = state != SERVICE_START_PENDING && state != SERVICE_STOP_PENDING && state != SERVICE_STOPPED;
            if (ownsProcess && service.ServiceStatusProcess.dwProcessId != 0 && service.lpServiceName != nullptr)
            {
                m_ServicesByPid[service.ServiceStatusProcess.dwProcessId].emplace_back(service.lpServiceName);
            }
        }
        // More than the largest buffer holds is read in parts, from the resume handle on.
        const std::size_t size = std::clamp((needed / sizeof(ENUM_SERVICE_STATUS_PROCESSW)) + 1, buffer.size(), MAX_BUFFER_ENTRIES);
        if (ok != FALSE || (count == 0 && resume == from && size == buffer.size()))
        {
            return ok != FALSE; // all of them, or a list that isn't getting anywhere: read again next sample
        }
        buffer.resize(size);
    }
}

const std::wstring& ServiceHostAccounts::startName(const std::wstring& service)
{
    // One that can't be read is kept too, as empty: asked again with the next refresh, not each time.
    const auto known = m_StartNames.find(service);
    if (known != m_StartNames.end())
    {
        return known->second;
    }
    return m_StartNames.emplace(service, readStartName(service)).first->second;
}

std::wstring ServiceHostAccounts::readStartName(const std::wstring& service) const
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
