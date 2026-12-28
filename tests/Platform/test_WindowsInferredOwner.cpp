/// @file test_WindowsInferredOwner.cpp
/// @brief The accounts worked out for processes Windows won't let a standard user read (#4786), against a fake
/// Service Control Manager. No service is opened or changed.

#include "Domain/SamplingConfig.h"
#include "Platform/Windows/WindowsImageFile.h"
#include "Platform/Windows/WindowsInferredOwner.h"
#include "Platform/Windows/WindowsNtQuery.h"
#include "Platform/Windows/WindowsProcessProbeMath.h"
#include "Platform/Windows/WindowsServiceConfig.h"

#include <gtest/gtest.h>

// clang-format off
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <winsvc.h>
// clang-format on

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

// NOLINTBEGIN(misc-include-cleaner,performance-no-int-to-ptr,readability-non-const-parameter)
// Win32 types, handles that are only numbers, and fakes with the exact Win32 signatures.
namespace Platform::Windows
{
namespace
{

struct FakeService
{
    std::wstring name;
    DWORD pid = 0;
    std::wstring account;
    bool denied = false;
    DWORD state = SERVICE_RUNNING;
};

struct FakeScm
{
    std::vector<FakeService> services;
    bool denyManager = false;
    bool failList = false;
    bool pageByPage = false; ///< One service a call, with ERROR_MORE_DATA until the last
    int managerOpens = 0;
    int lists = 0;        ///< EnumServicesStatusExW calls
    int serviceOpens = 0; ///< OpenServiceW calls, granted or not
    int queries = 0;      ///< QueryServiceConfigW calls
    int closes = 0;
    LONGLONG systemTime = 2'000; ///< What GetSystemTimePreciseAsFileTime says, in FILETIME's ticks
    DWORD needed = 0;            ///< What a call that fails with ERROR_MORE_DATA asks for
    DWORD largestBuffer = 0;     ///< The most bytes a call was given
    bool stuck = false;          ///< ERROR_MORE_DATA with nothing listed, always
};

FakeScm& fake()
{
    static FakeScm state;
    return state;
}

constexpr std::uintptr_t MANAGER = 1;

SC_HANDLE WINAPI fakeOpenSCManager(LPCWSTR /*machine*/, LPCWSTR /*database*/, DWORD /*access*/)
{
    if (fake().denyManager)
    {
        return nullptr;
    }
    ++fake().managerOpens;
    return reinterpret_cast<SC_HANDLE>(MANAGER);
}

SC_HANDLE WINAPI fakeOpenService(SC_HANDLE /*scm*/, LPCWSTR name, DWORD /*access*/)
{
    ++fake().serviceOpens;
    for (std::size_t i = 0; i < fake().services.size(); ++i)
    {
        if (fake().services[i].name == name && !fake().services[i].denied)
        {
            return reinterpret_cast<SC_HANDLE>(MANAGER + 1 + i);
        }
    }
    return nullptr;
}

BOOL WINAPI fakeClose(SC_HANDLE /*handle*/)
{
    ++fake().closes;
    return TRUE;
}

BOOL WINAPI fakeQueryConfig(SC_HANDLE service, LPQUERY_SERVICE_CONFIGW config, DWORD /*size*/, LPDWORD /*needed*/)
{
    ++fake().queries;
    *config = {};
    config->lpServiceStartName = fake().services.at(reinterpret_cast<std::uintptr_t>(service) - MANAGER - 1).account.data();
    return TRUE;
}

BOOL WINAPI fakeEnum(SC_HANDLE /*scm*/,
                     SC_ENUM_TYPE /*info*/,
                     DWORD /*type*/,
                     DWORD /*state*/,
                     LPBYTE buffer,
                     DWORD size,
                     LPDWORD needed,
                     LPDWORD returned,
                     LPDWORD resume,
                     LPCWSTR /*group*/)
{
    ++fake().lists;
    fake().largestBuffer = std::max(fake().largestBuffer, size);
    *needed = fake().needed;
    *returned = 0;
    if (fake().stuck)
    {
        SetLastError(ERROR_MORE_DATA);
        return FALSE;
    }
    if (fake().failList)
    {
        SetLastError(ERROR_INVALID_HANDLE);
        return FALSE;
    }
    auto* const out = reinterpret_cast<ENUM_SERVICE_STATUS_PROCESSW*>(buffer);
    while (*resume < fake().services.size())
    {
        FakeService& service = fake().services[*resume];
        out[*returned] = {};
        out[*returned].lpServiceName = service.name.data();
        out[*returned].ServiceStatusProcess.dwProcessId = service.pid;
        out[*returned].ServiceStatusProcess.dwCurrentState = service.state;
        ++*returned;
        ++*resume;
        if (fake().pageByPage && *resume < fake().services.size())
        {
            SetLastError(ERROR_MORE_DATA);
            return FALSE;
        }
    }
    return TRUE;
}

ServiceConfigFunctions fakeScm()
{
    return {
        .openService = &fakeOpenService,
        .queryServiceConfig = &fakeQueryConfig,
        .closeServiceHandle = &fakeClose,
        .openSCManager = &fakeOpenSCManager,
        .enumServicesStatusEx = &fakeEnum,
    };
}

VOID WINAPI fakeSystemTime(LPFILETIME time)
{
    const auto ticks = static_cast<std::uint64_t>(fake().systemTime);
    time->dwLowDateTime = static_cast<DWORD>(ticks & 0xFFFF'FFFFU);
    time->dwHighDateTime = static_cast<DWORD>(ticks >> 32U);
}

/// A process started before the fake clock's first reading, so in any list.
constexpr std::int64_t OLD_PROCESS = 1'000;
/// The process sampler's clock at the first sample.
const std::chrono::steady_clock::time_point START{};

ServiceHostAccounts fakeAccounts()
{
    return ServiceHostAccounts(fakeScm(), &fakeSystemTime);
}

/// Names the three well-known accounts' SIDs, in another language than English.
std::optional<AccountName> nameOf(const std::vector<std::byte>& sid)
{
    if (sid == ntAuthoritySid({18}))
    {
        return AccountName{.user = "SYSTEM", .domain = "NT-AUTORITÄT"};
    }
    if (sid == ntAuthoritySid({19}))
    {
        return AccountName{.user = "Lokaler Dienst", .domain = "NT-AUTORITÄT"};
    }
    if (sid == ntAuthoritySid({21, 7}))
    {
        return AccountName{.user = "backup", .domain = "CORP"};
    }
    if (sid == ntAuthoritySid({21, 8}))
    {
        return AccountName{.user = "backup", .domain = "PC"};
    }
    return std::nullopt;
}

/// CORP's account, however it is written, and this computer's.
std::optional<std::vector<std::byte>> sidOf(const std::wstring& name)
{
    if (name == L"CORP\\backup" || name == L"corp.example\\Backup" || name == L"backup@corp.example")
    {
        return ntAuthoritySid({21, 7});
    }
    return name == L"PC\\backup" ? std::optional(ntAuthoritySid({21, 8})) : std::nullopt;
}

AccountName systemAccount()
{
    return {.user = "SYSTEM", .domain = "NT-AUTORITÄT"};
}

class ServiceHostAccountsTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        fake() = FakeScm{};
    }
};

TEST(WindowsInferredOwnerTest, AnNtAuthoritySidIsWrittenAsWindowsWritesIt)
{
    std::vector<std::byte> bytes = ntAuthoritySid({90, 0, 1});
    ASSERT_NE(IsValidSid(bytes.data()), FALSE);
    EXPECT_EQ(GetLengthSid(bytes.data()), bytes.size());
    EXPECT_EQ(*GetSidSubAuthorityCount(bytes.data()), 3);
    EXPECT_EQ(*GetSidSubAuthority(bytes.data(), 0), 90U);
    EXPECT_EQ(*GetSidSubAuthority(bytes.data(), 2), 1U);

    std::vector<std::byte> system = ntAuthoritySid({18});
    EXPECT_NE(IsWellKnownSid(system.data(), WinLocalSystemSid), FALSE);
}

TEST(WindowsInferredOwnerTest, AWellKnownServiceAccountIsNamedByItsSid)
{
    EXPECT_EQ(serviceAccount(nameOf, sidOf, L"LocalSystem", L"PC"), systemAccount());
    EXPECT_EQ(serviceAccount(nameOf, sidOf, L"localSystem", L"PC"), systemAccount());
    EXPECT_EQ(serviceAccount(nameOf, sidOf, L"NT AUTHORITY\\LocalService", L"PC"),
              (AccountName{.user = "Lokaler Dienst", .domain = "NT-AUTORITÄT"}));
    // One whose SID couldn't be named stays unnamed, not shown in the registry's words.
    EXPECT_EQ(serviceAccount(nameOf, sidOf, L"NT AUTHORITY\\NetworkService", L"PC"), std::nullopt);
}

TEST(WindowsInferredOwnerTest, AnyOtherServiceAccountIsNamedAsItsProcessesOwnerIs)
{
    // One account, so one group in the Processes table, however the service's configuration writes it.
    const AccountName corp{.user = "backup", .domain = "CORP"};
    EXPECT_EQ(serviceAccount(nameOf, sidOf, L"CORP\\backup", L"PC"), corp);
    EXPECT_EQ(serviceAccount(nameOf, sidOf, L"corp.example\\Backup", L"PC"), corp);
    EXPECT_EQ(serviceAccount(nameOf, sidOf, L"backup@corp.example", L"PC"), corp);
    EXPECT_EQ(serviceAccount(nameOf, sidOf, L".\\backup", L"PC"), (AccountName{.user = "backup", .domain = "PC"}));
}

TEST(WindowsInferredOwnerTest, AnAccountThatCantBeFoundIsNoAccount)
{
    for (const wchar_t* const name : {L"", L"CORP\\gone", L"\\backup", L"CORP\\"})
    {
        EXPECT_EQ(serviceAccount(nameOf, sidOf, name, L"PC"), std::nullopt);
    }
}

BOOL WINAPI refusedLookup(LPCWSTR /*system*/,
                          LPCWSTR /*name*/,
                          PSID /*sid*/,
                          LPDWORD /*sidSize*/,
                          LPWSTR /*domain*/,
                          LPDWORD /*domainLength*/,
                          PSID_NAME_USE /*use*/)
{
    return FALSE;
}

TEST(WindowsInferredOwnerTest, AnAccountNamesSidIsTheOneWindowsHas)
{
    // SYSTEM, by whatever this language of Windows calls it.
    std::vector<std::byte> system = ntAuthoritySid({18});
    std::array<wchar_t, 256> name{};
    std::array<wchar_t, 256> domain{};
    auto nameLength = static_cast<DWORD>(name.size());
    auto domainLength = static_cast<DWORD>(domain.size());
    SID_NAME_USE use = SidTypeUnknown;
    ASSERT_NE(LookupAccountSidW(nullptr, system.data(), name.data(), &nameLength, domain.data(), &domainLength, &use), FALSE);
    EXPECT_EQ(sidOfAccountName(&LookupAccountNameW, std::wstring(domain.data()) + L"\\" + name.data()), system);
    EXPECT_EQ(sidOfAccountName(&refusedLookup, L"CORP\\gone"), std::nullopt);
}

constexpr std::wstring_view SYSTEM32 = L"\\Device\\HarddiskVolume3\\Windows\\System32";

std::wstring inSystem32(std::wstring_view name)
{
    return std::wstring(SYSTEM32) + L"\\" + std::wstring(name);
}

TEST(WindowsInferredOwnerTest, DwmAndTheFontDriverHostRunAsTheirSessionsAccounts)
{
    EXPECT_EQ(sessionAccountSid(inSystem32(L"dwm.exe"), inSystem32(L"winlogon.exe"), SYSTEM32, 2), ntAuthoritySid({90, 0, 2}));
    EXPECT_EQ(sessionAccountSid(inSystem32(L"DWM.EXE"), L"\\DEVICE\\HarddiskVolume3\\WINDOWS\\system32\\WinLogon.exe", SYSTEM32, 2),
              ntAuthoritySid({90, 0, 2}));
    EXPECT_EQ(sessionAccountSid(inSystem32(L"fontdrvhost.exe"), inSystem32(L"wininit.exe"), SYSTEM32, 0), ntAuthoritySid({96, 0, 0}));
}

TEST(WindowsInferredOwnerTest, AProgramThatOnlyHasTheNameGetsNoSessionAccount)
{
    const std::wstring dwm = inSystem32(L"dwm.exe");
    const std::wstring winlogon = inSystem32(L"winlogon.exe");
    EXPECT_EQ(sessionAccountSid(dwm, inSystem32(L"explorer.exe"), SYSTEM32, 1), std::nullopt);
    EXPECT_EQ(sessionAccountSid(dwm, L"", SYSTEM32, 1), std::nullopt);
    EXPECT_EQ(sessionAccountSid(inSystem32(L"csrss.exe"), inSystem32(L"wininit.exe"), SYSTEM32, 0), std::nullopt);

    // Another user's own programs, named as Windows' are.
    EXPECT_EQ(sessionAccountSid(L"\\Device\\HarddiskVolume3\\Users\\eve\\dwm.exe", winlogon, SYSTEM32, 1), std::nullopt);
    EXPECT_EQ(sessionAccountSid(dwm, L"\\Device\\HarddiskVolume3\\Users\\eve\\winlogon.exe", SYSTEM32, 1), std::nullopt);
    EXPECT_EQ(sessionAccountSid(inSystem32(L"spool\\dwm.exe"), winlogon, SYSTEM32, 1), std::nullopt) << "a folder in System32";
    EXPECT_EQ(sessionAccountSid(std::wstring(SYSTEM32) + L"-eve\\dwm.exe", winlogon, SYSTEM32, 1), std::nullopt);
    // Not checked, so not named.
    EXPECT_EQ(sessionAccountSid(dwm, winlogon, L"", 1), std::nullopt);
    EXPECT_EQ(sessionAccountSid(L"", winlogon, SYSTEM32, 1), std::nullopt);
}

TEST(WindowsInferredOwnerTest, AProcesssPathIsWrittenAsSystem32sIs)
{
    const std::wstring own = kernelImagePath(ntQuerySystemInformation(), GetCurrentProcessId()).value_or(L"");
    EXPECT_TRUE(own.starts_with(L"\\Device\\")) << "a path of " << own.size() << " characters";
    EXPECT_TRUE(own.ends_with(L".exe"));
    const std::wstring system = kernelSystemDirectory().value_or(L"");
    EXPECT_TRUE(system.starts_with(L"\\Device\\")) << "a path of " << system.size() << " characters";

    EXPECT_EQ(kernelImagePath(ntQuerySystemInformation(), 0xFFFF'FFF1U), std::nullopt) << "no such process";
    EXPECT_EQ(kernelImagePath(nullptr, GetCurrentProcessId()), std::nullopt);
}

// System32's NT name comes from the device ntdll.dll was mapped from, never from a drive letter (#5346).
TEST(WindowsInferredOwnerTest, System32sNtNameIsTheDeviceNtdllWasMappedFrom)
{
    constexpr std::wstring_view SYSTEM = L"C:\\WINDOWS\\system32";
    EXPECT_EQ(systemDirectoryNtName(SYSTEM, L"\\Device\\HarddiskVolume3\\Windows\\System32\\ntdll.dll"),
              L"\\Device\\HarddiskVolume3\\WINDOWS\\system32");
    // A drive mapping that says C: is elsewhere changes nothing: only ntdll's name is read, so ntdll's device is the answer.
    EXPECT_EQ(systemDirectoryNtName(SYSTEM, L"\\Device\\HarddiskVolume7\\Windows\\System32\\ntdll.dll"),
              L"\\Device\\HarddiskVolume7\\WINDOWS\\system32");
    // The path it builds is the one sessionAccountSid() trusts.
    const std::optional<std::wstring> named = systemDirectoryNtName(SYSTEM, L"\\Device\\HarddiskVolume3\\Windows\\System32\\ntdll.dll");
    EXPECT_TRUE(named.has_value());
    const std::wstring system32 = named.value_or(std::wstring{});
    EXPECT_TRUE(sessionAccountSid(system32 + L"\\dwm.exe", system32 + L"\\winlogon.exe", system32, 1).has_value());
    EXPECT_EQ(sessionAccountSid(L"\\Device\\HarddiskVolume9\\Windows\\System32\\dwm.exe", system32 + L"\\winlogon.exe", system32, 1),
              std::nullopt)
        << "a fake System32 on another volume";
}

TEST(WindowsInferredOwnerTest, System32sNtNameIsNotGuessedFromBadInput)
{
    constexpr std::wstring_view NTDLL = L"\\Device\\HarddiskVolume3\\Windows\\System32\\ntdll.dll";
    EXPECT_FALSE(systemDirectoryNtName(L"", NTDLL).has_value());
    EXPECT_FALSE(systemDirectoryNtName(L"\\\\?\\C:\\Windows\\System32", NTDLL).has_value());
    EXPECT_FALSE(systemDirectoryNtName(L"C:Windows", NTDLL).has_value());
    EXPECT_FALSE(systemDirectoryNtName(L"D:\\Other\\system32", NTDLL).has_value()) << "not where ntdll is";
    EXPECT_FALSE(systemDirectoryNtName(L"C:\\Windows\\System32", L"").has_value());
    EXPECT_FALSE(systemDirectoryNtName(L"C:\\Windows\\System32", L"\\??\\C:\\Windows\\System32\\ntdll.dll").has_value());
    EXPECT_FALSE(systemDirectoryNtName(L"C:\\Windows\\System32", L"\\Device\\\\Windows\\System32\\ntdll.dll").has_value());
}

TEST_F(ServiceHostAccountsTest, AHostRunsAsItsServicesAccountAndTheListIsReadOnlyWhenNeeded)
{
    fake().services = {
        {.name = L"Dnscache", .pid = 10, .account = L"LocalSystem"},
        {.name = L"Backup", .pid = 20, .account = L"CORP\\backup"},
    };
    {
        ServiceHostAccounts accounts = fakeAccounts();
        accounts.startSample(START);
        EXPECT_EQ(fake().lists, 0) << "nothing is read until it's asked for";
        EXPECT_EQ(accounts.accountOf(10, OLD_PROCESS, nameOf, sidOf), systemAccount());
        EXPECT_EQ(accounts.accountOf(20, OLD_PROCESS, nameOf, sidOf), (AccountName{.user = "backup", .domain = "CORP"}));
        EXPECT_EQ(accounts.accountOf(30, OLD_PROCESS, nameOf, sidOf), std::nullopt);
        EXPECT_EQ(fake().lists, 1);

        // Dnscache's account was changed and it restarted, in a new process 30, well within the refresh; process 10 is
        // gone. The list read for the new process reads the account anew too.
        fake().services[0].pid = 30;
        fake().services[0].account = L"CORP\\backup";
        fake().systemTime = 4'000;
        accounts.startSample(START + std::chrono::seconds{1});
        EXPECT_EQ(accounts.accountOf(30, 3'000, nameOf, sidOf), (AccountName{.user = "backup", .domain = "CORP"}));
        EXPECT_EQ(accounts.accountOf(10, OLD_PROCESS, nameOf, sidOf), std::nullopt);
        EXPECT_EQ(fake().lists, 2);
        EXPECT_EQ(fake().managerOpens, 1);
        EXPECT_EQ(fake().queries, 3) << "Dnscache's account read again with the list";
    }
    EXPECT_EQ(fake().closes, 4) << "Dnscache twice, Backup once, and the manager";
}

TEST_F(ServiceHostAccountsTest, SamplesWithinTheRefreshReadTheListAndEachAccountOnce)
{
    fake().services = {
        {.name = L"Dnscache", .pid = 10, .account = L"LocalSystem"},
        {.name = L"Backup", .pid = 20, .account = L"CORP\\backup"},
        {.name = L"Denied", .pid = 30, .account = L"LocalSystem", .denied = true},
    };
    ServiceHostAccounts accounts = fakeAccounts();
    for (int second = 0; second < Domain::Sampling::SERVICE_LIST_REFRESH_SECONDS; ++second)
    {
        accounts.startSample(START + std::chrono::seconds{second});
        EXPECT_EQ(accounts.accountOf(10, OLD_PROCESS, nameOf, sidOf), systemAccount());
        EXPECT_EQ(accounts.accountOf(20, OLD_PROCESS, nameOf, sidOf), (AccountName{.user = "backup", .domain = "CORP"}));
        EXPECT_EQ(accounts.accountOf(30, OLD_PROCESS, nameOf, sidOf), std::nullopt);
        EXPECT_EQ(accounts.accountOf(40, OLD_PROCESS, nameOf, sidOf), std::nullopt) << "hosts no service";
    }
    EXPECT_EQ(fake().lists, 1);
    EXPECT_EQ(fake().queries, 2);
    EXPECT_EQ(fake().serviceOpens, 3) << "the one that can't be read is asked once too";
}

TEST_F(ServiceHostAccountsTest, AProcessStartedAfterTheListHasItReadAgainOnceASample)
{
    fake().services = {{.name = L"Dnscache", .pid = 10, .account = L"LocalSystem"}};
    ServiceHostAccounts accounts = fakeAccounts();
    accounts.startSample(START);
    EXPECT_EQ(accounts.accountOf(10, OLD_PROCESS, nameOf, sidOf), systemAccount());
    EXPECT_EQ(fake().lists, 1); // Read at 2'000

    // A service started since, in process 50, and two other new processes that
    // host none.
    fake().services.push_back({.name = L"Backup", .pid = 50, .account = L"CORP\\backup"});
    fake().systemTime = 3'000;
    accounts.startSample(START + std::chrono::seconds{1});
    EXPECT_EQ(accounts.accountOf(60, 2'600, nameOf, sidOf), std::nullopt);
    EXPECT_EQ(fake().lists, 2);
    EXPECT_EQ(accounts.accountOf(50, 2'500, nameOf, sidOf), (AccountName{.user = "backup", .domain = "CORP"}));
    EXPECT_EQ(accounts.accountOf(70, 2'700, nameOf, sidOf), std::nullopt);
    EXPECT_EQ(fake().lists, 2) << "once a sample at most";

    // The list is newer than all of them now, so asking about them again reads
    // nothing.
    for (int second = 2; second < 10; ++second)
    {
        accounts.startSample(START + std::chrono::seconds{second});
        EXPECT_EQ(accounts.accountOf(60, 2'600, nameOf, sidOf), std::nullopt);
        EXPECT_EQ(accounts.accountOf(70, 2'700, nameOf, sidOf), std::nullopt);
        EXPECT_EQ(accounts.accountOf(10, OLD_PROCESS, nameOf, sidOf), systemAccount());
    }
    EXPECT_EQ(fake().lists, 2);
    EXPECT_EQ(fake().queries, 3) << "Dnscache's account read again after the second list, Backup's once";

    // Dnscache stopped and another process got its number: that one isn't given
    // its account.
    fake().services.erase(fake().services.begin());
    fake().systemTime = 5'000;
    accounts.startSample(START + std::chrono::seconds{10});
    EXPECT_EQ(accounts.accountOf(10, 4'000, nameOf, sidOf), std::nullopt);
    EXPECT_EQ(fake().lists, 3);
}

TEST_F(ServiceHostAccountsTest, AClockMovedBackMakesTheListStale)
{
    constexpr auto HOUR = std::int64_t{36'000'000'000}; // in FILETIME's 100 ns ticks
    constexpr std::int64_t LISTED = 100 * HOUR;
    fake().services = {
        {.name = L"Dnscache", .pid = 10, .account = L"LocalSystem"},
        {.name = L"Backup", .pid = 20, .account = L"CORP\\backup"},
    };
    fake().systemTime = LISTED;
    ServiceHostAccounts accounts = fakeAccounts();
    accounts.startSample(START);
    EXPECT_EQ(accounts.accountOf(10, OLD_PROCESS, nameOf, sidOf), systemAccount());
    EXPECT_EQ(fake().lists, 1);

    // The clock is moved back an hour, Dnscache stops, and another process gets its number, with a creation time
    // before the list's: the list is read again all the same, and it isn't given Dnscache's account.
    fake().services.erase(fake().services.begin());
    fake().systemTime = LISTED - HOUR;
    accounts.startSample(START + std::chrono::seconds{1});
    EXPECT_EQ(accounts.accountOf(10, LISTED - (HOUR / 2), nameOf, sidOf), std::nullopt);
    EXPECT_EQ(fake().lists, 2);
    EXPECT_EQ(accounts.accountOf(20, OLD_PROCESS, nameOf, sidOf), (AccountName{.user = "backup", .domain = "CORP"}));

    // Read at the clock's new time, the list is kept as before.
    fake().systemTime = LISTED - HOUR + 1;
    accounts.startSample(START + std::chrono::seconds{2});
    EXPECT_EQ(accounts.accountOf(30, OLD_PROCESS, nameOf, sidOf), std::nullopt);
    EXPECT_EQ(fake().lists, 2);
}

TEST_F(ServiceHostAccountsTest, TheListAndAccountsAreReadAgainAfterTheRefresh)
{
    fake().services = {{.name = L"Backup", .pid = 20, .account = L"CORP\\backup"}};
    ServiceHostAccounts accounts = fakeAccounts();
    accounts.startSample(START);
    EXPECT_EQ(accounts.accountOf(20, OLD_PROCESS, nameOf, sidOf), (AccountName{.user = "backup", .domain = "CORP"}));

    fake().services[0].account = L"LocalSystem"; // its account changed
    const auto refresh = std::chrono::seconds{Domain::Sampling::SERVICE_LIST_REFRESH_SECONDS};
    accounts.startSample(START + refresh - std::chrono::seconds{1});
    EXPECT_EQ(accounts.accountOf(20, OLD_PROCESS, nameOf, sidOf), (AccountName{.user = "backup", .domain = "CORP"}));
    EXPECT_EQ(fake().lists, 1);
    EXPECT_EQ(fake().queries, 1);

    accounts.startSample(START + refresh);
    EXPECT_EQ(accounts.accountOf(20, OLD_PROCESS, nameOf, sidOf), systemAccount());
    EXPECT_EQ(fake().lists, 2);
    EXPECT_EQ(fake().queries, 2);
}

TEST_F(ServiceHostAccountsTest, AServiceThatCantBeReadLeavesItToTheNextInTheSameProcess)
{
    fake().services = {
        {.name = L"Denied", .pid = 10, .account = L"LocalSystem", .denied = true},
        {.name = L"Readable", .pid = 10, .account = L"LocalSystem"},
        {.name = L"AlsoDenied", .pid = 20, .account = L"LocalSystem", .denied = true},
    };
    fake().pageByPage = true;
    ServiceHostAccounts accounts = fakeAccounts();
    EXPECT_EQ(accounts.accountOf(10, OLD_PROCESS, nameOf, sidOf), systemAccount());
    EXPECT_EQ(accounts.accountOf(20, OLD_PROCESS, nameOf, sidOf), std::nullopt);
    EXPECT_EQ(fake().lists, 3) << "one for each page";
    const int opens = fake().serviceOpens;
    EXPECT_EQ(accounts.accountOf(20, OLD_PROCESS, nameOf, sidOf), std::nullopt);
    EXPECT_EQ(fake().serviceOpens, opens) << "that it can't be read is kept too, until the list is read again";
}

TEST_F(ServiceHostAccountsTest, AServiceThatIsStartingOrStoppingNamesNoProcess)
{
    // Its process ID may not be its own.
    fake().services = {
        {.name = L"Starting", .pid = 10, .account = L"LocalSystem", .state = SERVICE_START_PENDING},
        {.name = L"Stopping", .pid = 20, .account = L"LocalSystem", .state = SERVICE_STOP_PENDING},
        {.name = L"Paused", .pid = 30, .account = L"LocalSystem", .state = SERVICE_PAUSED},
        {.name = L"Pausing", .pid = 40, .account = L"LocalSystem", .state = SERVICE_PAUSE_PENDING},
        {.name = L"Continuing", .pid = 50, .account = L"LocalSystem", .state = SERVICE_CONTINUE_PENDING},
    };
    ServiceHostAccounts accounts = fakeAccounts();
    EXPECT_EQ(accounts.accountOf(10, OLD_PROCESS, nameOf, sidOf), std::nullopt);
    EXPECT_EQ(accounts.accountOf(20, OLD_PROCESS, nameOf, sidOf), std::nullopt);
    EXPECT_EQ(accounts.accountOf(30, OLD_PROCESS, nameOf, sidOf), systemAccount());
    EXPECT_EQ(accounts.accountOf(40, OLD_PROCESS, nameOf, sidOf), systemAccount());
    EXPECT_EQ(accounts.accountOf(50, OLD_PROCESS, nameOf, sidOf), systemAccount());
}

TEST_F(ServiceHostAccountsTest, AListTooLongForOneBufferIsReadInPartsOfTheLargestAllowed)
{
    constexpr DWORD MOST = 256 * 1024; // EnumServicesStatusExW's documented maximum
    fake().services = {
        {.name = L"First", .pid = 10, .account = L"LocalSystem"},
        {.name = L"Last", .pid = 20, .account = L"LocalSystem"},
    };
    fake().pageByPage = true;
    fake().needed = MOST;
    {
        ServiceHostAccounts accounts = fakeAccounts();
        EXPECT_EQ(accounts.accountOf(20, OLD_PROCESS, nameOf, sidOf), systemAccount());
    }
    EXPECT_GT(fake().largestBuffer, MOST / 2);
    EXPECT_LE(fake().largestBuffer, MOST);

    // One that lists nothing, even into that, ends, and is read whole again next
    // sample.
    fake().stuck = true;
    fake().lists = 0;
    ServiceHostAccounts accounts = fakeAccounts();
    accounts.startSample(START);
    EXPECT_EQ(accounts.accountOf(10, OLD_PROCESS, nameOf, sidOf), std::nullopt);
    EXPECT_EQ(fake().lists, 2) << "the first buffer, then the largest";
    fake().stuck = false;
    accounts.startSample(START + std::chrono::seconds{1});
    EXPECT_EQ(accounts.accountOf(10, OLD_PROCESS, nameOf, sidOf), systemAccount());
}

TEST_F(ServiceHostAccountsTest, AManagerThatCantBeOpenedOrListedIsTriedAgainNextSample)
{
    fake().services = {{.name = L"Dnscache", .pid = 10, .account = L"LocalSystem"}};
    fake().denyManager = true;
    ServiceHostAccounts accounts = fakeAccounts();
    accounts.startSample(START);
    EXPECT_EQ(accounts.accountOf(10, OLD_PROCESS, nameOf, sidOf), std::nullopt);

    fake().denyManager = false;
    EXPECT_EQ(accounts.accountOf(10, OLD_PROCESS, nameOf, sidOf), std::nullopt) << "not again in the same sample";
    fake().failList = true;
    accounts.startSample(START + std::chrono::seconds{1});
    EXPECT_EQ(accounts.accountOf(10, OLD_PROCESS, nameOf, sidOf), std::nullopt);
    EXPECT_EQ(fake().closes, 1) << "the handle that failed";

    fake().failList = false;
    accounts.startSample(START + std::chrono::seconds{2});
    EXPECT_EQ(accounts.accountOf(10, OLD_PROCESS, nameOf, sidOf), systemAccount());
    EXPECT_EQ(fake().managerOpens, 2);
}

} // namespace
} // namespace Platform::Windows
// NOLINTEND(misc-include-cleaner,performance-no-int-to-ptr,readability-non-const-parameter)
