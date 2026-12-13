/// @file test_WindowsInferredOwner.cpp
/// @brief The accounts worked out for processes Windows won't let a standard user read (#4786), against a fake
/// Service Control Manager. No service is opened or changed.

#include "Platform/Windows/WindowsInferredOwner.h"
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

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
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
};

struct FakeScm
{
    std::vector<FakeService> services;
    bool denyManager = false;
    bool failList = false;
    bool pageByPage = false; ///< One service a call, with ERROR_MORE_DATA until the last
    int managerOpens = 0;
    int lists = 0;
    int closes = 0;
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
    *config = {};
    config->lpServiceStartName = fake().services.at(reinterpret_cast<std::uintptr_t>(service) - MANAGER - 1).account.data();
    return TRUE;
}

BOOL WINAPI fakeEnum(SC_HANDLE /*scm*/,
                     SC_ENUM_TYPE /*info*/,
                     DWORD /*type*/,
                     DWORD /*state*/,
                     LPBYTE buffer,
                     DWORD /*size*/,
                     LPDWORD needed,
                     LPDWORD returned,
                     LPDWORD resume,
                     LPCWSTR /*group*/)
{
    ++fake().lists;
    *needed = 0;
    *returned = 0;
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
    return std::nullopt;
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
    EXPECT_EQ(serviceAccount(nameOf, L"LocalSystem", L"PC"), systemAccount());
    EXPECT_EQ(serviceAccount(nameOf, L"localSystem", L"PC"), systemAccount());
    EXPECT_EQ(serviceAccount(nameOf, L"NT AUTHORITY\\LocalService", L"PC"),
              (AccountName{.user = "Lokaler Dienst", .domain = "NT-AUTORITÄT"}));
    // One whose SID couldn't be named stays unnamed, not shown in the registry's words.
    EXPECT_EQ(serviceAccount(nameOf, L"NT AUTHORITY\\NetworkService", L"PC"), std::nullopt);
}

TEST(WindowsInferredOwnerTest, AnyOtherServiceAccountIsSplitAtItsBackslash)
{
    EXPECT_EQ(serviceAccount(nameOf, L"CORP\\backup", L"PC"), (AccountName{.user = "backup", .domain = "CORP"}));
    EXPECT_EQ(serviceAccount(nameOf, L".\\backup", L"PC"), (AccountName{.user = "backup", .domain = "PC"}));
    EXPECT_EQ(serviceAccount(nameOf, L"NT SERVICE\\MSSQLSERVER", L"PC"), (AccountName{.user = "MSSQLSERVER", .domain = "NT SERVICE"}));
}

TEST(WindowsInferredOwnerTest, AnAccountThatNamesNobodyIsNoAccount)
{
    for (const wchar_t* const name : {L"", L"backup@corp.example", L"\\backup", L"CORP\\"})
    {
        EXPECT_EQ(serviceAccount(nameOf, name, L"PC"), std::nullopt);
    }
}

TEST(WindowsInferredOwnerTest, DwmAndTheFontDriverHostRunAsTheirSessionsAccounts)
{
    EXPECT_EQ(sessionAccountSid(L"dwm.exe", L"winlogon.exe", 2), ntAuthoritySid({90, 0, 2}));
    EXPECT_EQ(sessionAccountSid(L"DWM.EXE", L"WinLogon.exe", 2), ntAuthoritySid({90, 0, 2}));
    EXPECT_EQ(sessionAccountSid(L"fontdrvhost.exe", L"wininit.exe", 0), ntAuthoritySid({96, 0, 0}));
}

TEST(WindowsInferredOwnerTest, AProgramThatOnlyHasTheNameGetsNoSessionAccount)
{
    EXPECT_TRUE(sessionAccountSid(L"dwm.exe", L"explorer.exe", 1).empty());
    EXPECT_TRUE(sessionAccountSid(L"dwm.exe", L"", 1).empty());
    EXPECT_TRUE(sessionAccountSid(L"csrss.exe", L"wininit.exe", 0).empty());
}

TEST_F(ServiceHostAccountsTest, AHostRunsAsItsServicesAccountAndTheListIsReadOnceASample)
{
    fake().services = {{.name = L"Dnscache", .pid = 10, .account = L"LocalSystem"}, {.name = L"Backup", .pid = 20, .account = L"CORP\\b"}};
    {
        ServiceHostAccounts accounts(fakeScm());
        accounts.startSample();
        EXPECT_EQ(fake().lists, 0) << "nothing is read until it's asked for";
        EXPECT_EQ(accounts.accountOf(10, nameOf), systemAccount());
        EXPECT_EQ(accounts.accountOf(20, nameOf), (AccountName{.user = "b", .domain = "CORP"}));
        EXPECT_EQ(accounts.accountOf(30, nameOf), std::nullopt);
        EXPECT_EQ(fake().lists, 1);

        fake().services[0].pid = 30;
        accounts.startSample();
        EXPECT_EQ(accounts.accountOf(30, nameOf), systemAccount());
        EXPECT_EQ(accounts.accountOf(10, nameOf), std::nullopt);
        EXPECT_EQ(fake().lists, 2);
        EXPECT_EQ(fake().managerOpens, 1);
    }
    EXPECT_EQ(fake().closes, 4) << "three services and the manager";
}

TEST_F(ServiceHostAccountsTest, AServiceThatCantBeReadLeavesItToTheNextInTheSameProcess)
{
    fake().services = {
        {.name = L"Denied", .pid = 10, .account = L"LocalSystem", .denied = true},
        {.name = L"Readable", .pid = 10, .account = L"LocalSystem"},
        {.name = L"AlsoDenied", .pid = 20, .account = L"LocalSystem", .denied = true},
    };
    fake().pageByPage = true;
    ServiceHostAccounts accounts(fakeScm());
    EXPECT_EQ(accounts.accountOf(10, nameOf), systemAccount());
    EXPECT_EQ(accounts.accountOf(20, nameOf), std::nullopt);
    EXPECT_EQ(fake().lists, 3) << "one for each page";
}

TEST_F(ServiceHostAccountsTest, AManagerThatCantBeOpenedOrListedIsTriedAgainNextSample)
{
    fake().services = {{.name = L"Dnscache", .pid = 10, .account = L"LocalSystem"}};
    fake().denyManager = true;
    ServiceHostAccounts accounts(fakeScm());
    EXPECT_EQ(accounts.accountOf(10, nameOf), std::nullopt);

    fake().denyManager = false;
    EXPECT_EQ(accounts.accountOf(10, nameOf), std::nullopt) << "not again in the same sample";
    fake().failList = true;
    accounts.startSample();
    EXPECT_EQ(accounts.accountOf(10, nameOf), std::nullopt);
    EXPECT_EQ(fake().closes, 1) << "the handle that failed";

    fake().failList = false;
    accounts.startSample();
    EXPECT_EQ(accounts.accountOf(10, nameOf), systemAccount());
    EXPECT_EQ(fake().managerOpens, 2);
}

} // namespace
} // namespace Platform::Windows
// NOLINTEND(misc-include-cleaner,performance-no-int-to-ptr,readability-non-const-parameter)
