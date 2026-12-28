#pragma once

// Whose process it is, worked out where Windows won't say (#4786): a standard user can't open another account's
// process, or its token, so the User column had no name for SYSTEM's, the services', DWM's and the font driver's.
//
// - A process that hosts services runs as their configured account, which the Service Control Manager tells anyone.
// - dwm.exe and fontdrvhost.exe run as DWM-<session> and UMFD-<session>, whose SIDs follow from the session. Anyone can
//   name a program dwm.exe, so it and its parent must be the files in System32: Windows tells anyone where any
//   process's file is.
//
// Anything else stays unnamed. A name is the one LookupAccountSidW gives, as a process that can be read has, so both
// group and sort together.

#ifdef _WIN32
// clang-format off
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
// clang-format on

#include "WindowsHandles.h"
#include "WindowsNtQuery.h"
#include "WindowsProcessProbeMath.h"
#include "WindowsServiceConfig.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <initializer_list>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace Platform::Windows
{

/// The bytes of the SID S-1-5-<@p subAuthorities>.
[[nodiscard]] std::vector<std::byte> ntAuthoritySid(std::initializer_list<DWORD> subAuthorities);

/// The account a SID names; nullopt when it names none.
using NameOfSid = std::function<std::optional<AccountName>(const std::vector<std::byte>& sid)>;

/// The SID of the account a name ("CORP\backup", "backup@corp.example") is for; nullopt when it is for none.
using SidOfName = std::function<std::optional<std::vector<std::byte>>(const std::wstring& name)>;

/// LookupAccountNameW's signature, so tests can fake it.
using AccountNameLookupFn = BOOL(WINAPI*)(LPCWSTR, LPCWSTR, PSID, LPDWORD, LPWSTR, LPDWORD, PSID_NAME_USE);
/// A SidOfName through @p lookUp. Any kind of account: a service's own ("NT SERVICE\MSSQLSERVER") isn't a user's.
[[nodiscard]] std::optional<std::vector<std::byte>> sidOfAccountName(AccountNameLookupFn lookUp, const std::wstring& name);

/// The account QUERY_SERVICE_CONFIGW's lpServiceStartName, @p startName, names, as LookupAccountSidW would: the three
/// well-known ones by their SIDs; "." as @p computer; any other through @p sidOf, as one account can be written in
/// several ways. nullopt for one that can't be found, and for an empty one (a per-user service's).
[[nodiscard]] std::optional<AccountName>
serviceAccount(const NameOfSid& nameOf, const SidOfName& sidOf, std::wstring_view startName, std::wstring_view computer);

/// The path of @p pid's program, as the kernel writes it ("\Device\HarddiskVolume3\Windows\System32\dwm.exe"), read
/// without opening the process, so for one this user can't open too. nullopt when it can't be read.
[[nodiscard]] std::optional<std::wstring> kernelImagePath(NtQuerySystemInformationFn query, std::uint32_t pid);
/// System32's path, written the same way; nullopt when it can't be read.
[[nodiscard]] std::optional<std::wstring> kernelSystemDirectory();

/// The SID of the account the program at @p imagePath runs as in @p session, given its parent's path: DWM's or the font
/// driver host's, which winlogon.exe (or wininit.exe, in session 0) starts. nullopt for any other program, and unless
/// both are the files in @p systemDirectory. The paths are kernelImagePath()'s and kernelSystemDirectory()'s.
[[nodiscard]] std::optional<std::vector<std::byte>>
sessionAccountSid(std::wstring_view imagePath, std::wstring_view parentImagePath, std::wstring_view systemDirectory, DWORD session);

/// Whether a program of this name could have a session account, so is worth finding the paths for.
[[nodiscard]] bool hasSessionAccount(std::wstring_view imageName) noexcept;

/// The accounts of the processes that host services. Not thread-safe: WindowsProcessProbe's enumerate() owns it.
///
/// The running services' list and each service's account are kept between samples (#5228), since each is a call to the
/// Service Control Manager. The list is read again, at most once a sample and only when accountOf() needs it, and each
/// time it is, the accounts are read anew too, as a service whose account changed may have restarted since:
/// - when it is Domain::Sampling::SERVICE_LIST_REFRESH_SECONDS old, or was never read whole, or the system clock has
///   been moved back since it was read;
/// - when the process asked about started after the list was read, so may be a service started since, or another
///   process with a number the list gave a service that has stopped. Once read again, the list is newer than that
///   process, so one that hosts no service causes one list, not one each time it is asked about.
class ServiceHostAccounts
{
  public:
    /// GetSystemTimePreciseAsFileTime's signature: the clock process creation times are in.
    using SystemTimeFn = VOID(WINAPI*)(LPFILETIME);

    explicit ServiceHostAccounts(const ServiceConfigFunctions& api, SystemTimeFn systemTime = &::GetSystemTimePreciseAsFileTime)
        : m_Api(api), m_SystemTime(systemTime)
    {}

    /// Called once a sample, at @p now: lets accountOf() read the list again in it, if it needs to.
    void startSample(std::chrono::steady_clock::time_point now) noexcept
    {
        m_Now = now;
        m_ListedThisSample = false;
        // The system clock was moved back since the list was read: a process started since may have a creation time
        // before the list's, so wouldn't have it read again, and could be given the account of a stopped service whose
        // number it got. The list is stale then, so the next accountOf() reads it, and the accounts, anew.
        FILETIME systemNow{};
        m_SystemTime(&systemNow);
        if (fileTimeTicks(systemNow) < m_ListedAtTicks)
        {
            m_RefreshedAt.reset();
        }
    }

    /// The account the services in @p pid run as; nullopt when it hosts none, or none whose account can be read.
    /// @p createTime is the process's creation time, as FILETIME's 100 ns ticks. Reads the list only as the class says.
    [[nodiscard]] std::optional<AccountName>
    accountOf(std::uint32_t pid, std::int64_t createTime, const NameOfSid& nameOf, const SidOfName& sidOf);

  private:
    /// A FILETIME as one count of 100 ns ticks.
    [[nodiscard]] static std::int64_t fileTimeTicks(const FILETIME& time) noexcept
    {
        return static_cast<std::int64_t>((static_cast<std::uint64_t>(time.dwHighDateTime) << 32U) | time.dwLowDateTime);
    }
    /// Reads the list; false if it couldn't be read whole.
    [[nodiscard]] bool list();
    /// Its lpServiceStartName, from the cache or read; nullopt when it can't be read.
    [[nodiscard]] const std::optional<std::wstring>& startName(const std::wstring& service);
    [[nodiscard]] std::optional<std::wstring> readStartName(const std::wstring& service) const;

    ServiceConfigFunctions m_Api;
    SystemTimeFn m_SystemTime;
    InjectableServiceHandle m_Scm;
    std::wstring m_Computer; ///< This computer's name, read with the first list
    std::chrono::steady_clock::time_point m_Now;
    bool m_ListedThisSample = false;
    /// When the list and the accounts were last read anew; nullopt until one is read whole, after one that wasn't, and
    /// after the system clock was moved back.
    std::optional<std::chrono::steady_clock::time_point> m_RefreshedAt;
    std::int64_t m_ListedAtTicks = 0; ///< The system time the list was last read from, as FILETIME's ticks
    std::unordered_map<std::uint32_t, std::vector<std::wstring>> m_ServicesByPid;
    std::unordered_map<std::wstring, std::optional<std::wstring>> m_StartNames; ///< By service name; nullopt: can't be read
};

} // namespace Platform::Windows

#endif // _WIN32
