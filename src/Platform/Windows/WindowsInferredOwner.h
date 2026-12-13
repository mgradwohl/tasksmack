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

/// The SID of the account a name ("CORP\backup", "backup@corp.example") is for; empty when it is for none.
using SidOfName = std::function<std::vector<std::byte>(const std::wstring& name)>;

/// LookupAccountNameW's signature, so tests can fake it.
using AccountNameLookupFn = BOOL(WINAPI*)(LPCWSTR, LPCWSTR, PSID, LPDWORD, LPWSTR, LPDWORD, PSID_NAME_USE);
/// A SidOfName through @p lookUp. Any kind of account: a service's own ("NT SERVICE\MSSQLSERVER") isn't a user's.
[[nodiscard]] std::vector<std::byte> sidOfAccountName(AccountNameLookupFn lookUp, const std::wstring& name);

/// The account QUERY_SERVICE_CONFIGW's lpServiceStartName, @p startName, names, as LookupAccountSidW would: the three
/// well-known ones by their SIDs; "." as @p computer; any other through @p sidOf, as one account can be written in
/// several ways. nullopt for one that can't be found, and for an empty one (a per-user service's).
[[nodiscard]] std::optional<AccountName>
serviceAccount(const NameOfSid& nameOf, const SidOfName& sidOf, std::wstring_view startName, std::wstring_view computer);

/// The path of @p pid's program, as the kernel writes it ("\Device\HarddiskVolume3\Windows\System32\dwm.exe"), read
/// without opening the process, so for one this user can't open too. Empty when it can't be read.
[[nodiscard]] std::wstring kernelImagePath(NtQuerySystemInformationFn query, std::uint32_t pid);
/// System32's path, written the same way; empty when it can't be read.
[[nodiscard]] std::wstring kernelSystemDirectory();

/// The SID of the account the program at @p imagePath runs as in @p session, given its parent's path: DWM's or the font
/// driver host's, which winlogon.exe (or wininit.exe, in session 0) starts. Empty for any other program, and unless
/// both are the files in @p systemDirectory. The paths are kernelImagePath()'s and kernelSystemDirectory()'s.
[[nodiscard]] std::vector<std::byte>
sessionAccountSid(std::wstring_view imagePath, std::wstring_view parentImagePath, std::wstring_view systemDirectory, DWORD session);

/// Whether a program of this name could have a session account, so is worth finding the paths for.
[[nodiscard]] bool hasSessionAccount(std::wstring_view imageName) noexcept;

/// The accounts of the processes that host services. Not thread-safe: WindowsProcessProbe's enumerate() owns it.
class ServiceHostAccounts
{
  public:
    explicit ServiceHostAccounts(const ServiceConfigFunctions& api) : m_Api(api)
    {}

    /// Lists the running services again before the next accountOf(): called once a sample.
    void startSample() noexcept
    {
        m_Listed = false;
    }

    /// The account the services in @p pid run as; nullopt when it hosts none, or none whose account can be read. The
    /// list is read at most once a sample, and only when this asks for it.
    [[nodiscard]] std::optional<AccountName> accountOf(std::uint32_t pid, const NameOfSid& nameOf, const SidOfName& sidOf);

  private:
    void list();
    /// Its lpServiceStartName; empty when it can't be read.
    [[nodiscard]] std::wstring startName(const std::wstring& service) const;

    ServiceConfigFunctions m_Api;
    InjectableServiceHandle m_Scm;
    std::wstring m_Computer; ///< This computer's name, read with the first list
    bool m_Listed = false;
    std::unordered_map<std::uint32_t, std::vector<std::wstring>> m_ServicesByPid;
};

} // namespace Platform::Windows

#endif // _WIN32
