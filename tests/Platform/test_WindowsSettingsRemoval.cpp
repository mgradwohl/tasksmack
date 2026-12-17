// Tests for the uninstaller's "also remove my settings" (#4115), in a folder of this test's own under the temp folder
// that stands for a profile: what goes, what is the user's and stays, and what refuses before anything is deleted.
// No real settings folder is touched.

#include "Platform/SessionAccount.h"
#include "Platform/Windows/HandleRelativeFile.h"
#include "Platform/Windows/WindowsHandles.h"
#include "Platform/Windows/WindowsSettingsRemoval.h"
#include "Support/Junction.h"

#include <gtest/gtest.h>

#include <array>
#include <cstddef>
#include <cstring>
#include <expected>
#include <filesystem>
#include <format>
#include <fstream>
#include <ios>
#include <optional>
#include <string>
#include <system_error>

// clang-format off
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
// clang-format on

namespace Platform::Windows::SettingsRemoval
{
namespace
{

class WindowsSettingsRemovalTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        // canonical(): the temp folder's path may be a short (8.3) one, and the code under test compares long ones.
        m_Root = std::filesystem::canonical(std::filesystem::temp_directory_path()) /
                 std::format("tasksmack-settings-removal-{}-{}", GetCurrentProcessId(), GetTickCount64());
        m_Temp = m_Root / "profile" / "Temp";
        m_Folders = {
            .roaming = m_Root / "profile" / "Roaming",
            .profile = m_Root / "profile",
            .temp = m_Temp,
            .programData = std::nullopt,
        };
        std::filesystem::create_directories(settings() / "themes");
        std::filesystem::create_directories(m_Temp);
        write(settings() / "config.toml");
        write(settings() / "tasksmack.lock");
        write(settings() / ".tasksmack-config.0123abcd.tmp");
        write(settings() / "themes" / "mine.toml");
        write(settings() / "themes" / "OTHER.TOML");
        write(m_Temp / "tasksmack-debug.log");
    }

    void TearDown() override
    {
        std::error_code error;
        std::filesystem::remove_all(m_Root, error);
    }

    [[nodiscard]] std::filesystem::path settings() const
    {
        return m_Folders.roaming / "TaskSmack";
    }

    static void write(const std::filesystem::path& file)
    {
        std::ofstream(file, std::ios::binary) << "x\n";
        ASSERT_TRUE(std::filesystem::exists(file)) << file;
    }

    /// Nothing the setup made is gone.
    void expectUntouched() const
    {
        for (const std::filesystem::path& file : {
                 settings() / "config.toml",
                 settings() / "tasksmack.lock",
                 settings() / ".tasksmack-config.0123abcd.tmp",
                 settings() / "themes" / "mine.toml",
                 m_Temp / "tasksmack-debug.log",
             })
        {
            EXPECT_TRUE(std::filesystem::exists(file)) << file;
        }
    }

    static std::optional<bool> acceptOwner(HANDLE /*folder*/)
    {
        return true;
    }

    std::filesystem::path m_Root;
    std::filesystem::path m_Temp;
    Folders m_Folders;
};

TEST_F(WindowsSettingsRemovalTest, RemovesTheSettingsThemesLockAndLog)
{
    const auto removed = removeSettings(m_Folders, &acceptOwner);
    EXPECT_TRUE(removed.has_value()) << removed.error();
    EXPECT_FALSE(std::filesystem::exists(settings()));
    EXPECT_FALSE(std::filesystem::exists(m_Temp / "tasksmack-debug.log"));
    EXPECT_TRUE(std::filesystem::exists(m_Folders.roaming));
    EXPECT_TRUE(removeSettings(m_Folders, &acceptOwner).has_value()) << "nothing left to remove is no failure";
}

TEST_F(WindowsSettingsRemovalTest, KeepsWhatTaskSmackDidntMake)
{
    write(settings() / "notes.txt");
    write(settings() / "themes" / "palette.png");
    std::filesystem::create_directory(settings() / "themes" / "old.toml"); // a folder of that name
    write(m_Temp / "other.log");
    const auto removed = removeSettings(m_Folders, &acceptOwner);
    EXPECT_TRUE(removed.has_value()) << removed.error();
    EXPECT_TRUE(std::filesystem::exists(settings() / "notes.txt"));
    EXPECT_TRUE(std::filesystem::exists(settings() / "themes" / "palette.png"));
    EXPECT_TRUE(std::filesystem::exists(settings() / "themes" / "old.toml"));
    EXPECT_TRUE(std::filesystem::exists(m_Temp / "other.log"));
    EXPECT_FALSE(std::filesystem::exists(settings() / "config.toml"));
    EXPECT_FALSE(std::filesystem::exists(settings() / "themes" / "mine.toml"));
    EXPECT_FALSE(std::filesystem::exists(settings() / "tasksmack.lock"));
}

TEST_F(WindowsSettingsRemovalTest, AReadOnlyFileGoesToo)
{
    ASSERT_NE(SetFileAttributesW((settings() / "config.toml").c_str(), FILE_ATTRIBUTE_READONLY), FALSE);
    const auto removed = removeSettings(m_Folders, &acceptOwner);
    EXPECT_TRUE(removed.has_value()) << removed.error();
    EXPECT_FALSE(std::filesystem::exists(settings()));
}

TEST_F(WindowsSettingsRemovalTest, ARunningTaskSmackKeepsEverything)
{
    // As App::InstanceLock holds it: read and write shared, deletion not.
    const UniqueHandle held(CreateFileW((settings() / "tasksmack.lock").c_str(),
                                        GENERIC_READ | GENERIC_WRITE,
                                        FILE_SHARE_READ | FILE_SHARE_WRITE,
                                        nullptr,
                                        OPEN_EXISTING,
                                        FILE_ATTRIBUTE_NORMAL,
                                        nullptr));
    ASSERT_TRUE(held);
    EXPECT_EQ(removeSettings(m_Folders, &acceptOwner), std::unexpected(std::string("TaskSmack is running")));
    expectUntouched();
}

// All or nothing: a file another program has open, without sharing its deletion, stops it before anything goes.
TEST_F(WindowsSettingsRemovalTest, AFileOpenInAnotherProgramKeepsEverything)
{
    for (const std::filesystem::path& file : {settings() / "config.toml", settings() / "themes" / "mine.toml"})
    {
        const UniqueHandle held(
            CreateFileW(file.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
        ASSERT_TRUE(held) << file;
        const auto removed = removeSettings(m_Folders, &acceptOwner);
        ASSERT_FALSE(removed.has_value()) << file;
        EXPECT_EQ(removed.error(), std::format("{} is open in another program", file.filename().string()));
        expectUntouched();
    }
}

TEST_F(WindowsSettingsRemovalTest, AnotherAccountsFolderIsRefused)
{
    EXPECT_FALSE(removeSettings(m_Folders, [](HANDLE) -> std::optional<bool> { return false; }).has_value());
    EXPECT_FALSE(removeSettings(m_Folders, [](HANDLE) -> std::optional<bool> { return std::nullopt; }).has_value());
    expectUntouched();
}

TEST_F(WindowsSettingsRemovalTest, AFolderOutsideTheProfileIsRefused)
{
    m_Folders.profile = m_Root / "another profile";
    EXPECT_FALSE(removeSettings(m_Folders, &acceptOwner).has_value());
    expectUntouched();
}

// The folders are the less-privileged side's: a junction at any of them must never turn the deletes on its target.
TEST_F(WindowsSettingsRemovalTest, AJunctionIsNeverFollowed)
{
    const std::filesystem::path victim = m_Root / "victim";
    std::filesystem::create_directories(victim / "themes");
    std::filesystem::create_directories(victim / "TaskSmack" / "themes");
    for (const std::filesystem::path& file : {victim / "config.toml", victim / "mine.toml", victim / "TaskSmack" / "config.toml"})
    {
        write(file);
    }
    const std::array links{settings() / "themes", settings(), m_Folders.roaming};
    for (const std::filesystem::path& link : links)
    {
        std::filesystem::remove_all(link);
        std::filesystem::create_directories(link);
        const std::optional<std::string> notMade = ::TestSupport::makeJunction(link, victim);
        ASSERT_FALSE(notMade.has_value()) << notMade.value_or(std::string{});
        EXPECT_FALSE(removeSettings(m_Folders, &acceptOwner).has_value()) << link;
        EXPECT_TRUE(::TestSupport::removeJunction(link)) << link;
        EXPECT_TRUE(std::filesystem::exists(victim / "config.toml")) << link;
        EXPECT_TRUE(std::filesystem::exists(victim / "mine.toml")) << link;
        EXPECT_TRUE(std::filesystem::exists(victim / "TaskSmack" / "config.toml")) << link;
    }
}

TEST_F(WindowsSettingsRemovalTest, AJunctionForATempFolderLeavesItsTargetAlone)
{
    const std::filesystem::path victim = m_Root / "victim";
    std::filesystem::create_directories(victim);
    write(victim / "tasksmack-debug.log");
    std::filesystem::remove_all(m_Temp);
    std::filesystem::create_directories(m_Temp);
    const std::optional<std::string> notMade = ::TestSupport::makeJunction(m_Temp, victim);
    ASSERT_FALSE(notMade.has_value()) << notMade.value_or(std::string{});
    EXPECT_TRUE(removeSettings(m_Folders, &acceptOwner).has_value()) << "a log that stays is no failure";
    EXPECT_TRUE(::TestSupport::removeJunction(m_Temp));
    EXPECT_TRUE(std::filesystem::exists(victim / "tasksmack-debug.log"));
}

// This test owns the folder, not an administrator, so it isn't the one an elevated session makes.
TEST_F(WindowsSettingsRemovalTest, AnElevatedLogFolderAUserMadeIsLeftAlone)
{
    const std::filesystem::path programData = m_Root / "ProgramData";
    m_Folders.programData = programData;
    const std::filesystem::path log = programData / "TaskSmack" / "Logs" / "tasksmack-debug.log";
    std::filesystem::create_directories(log.parent_path());
    write(log);
    const auto folder = openFolderByPath(log.parent_path(), READ_CONTROL);
    ASSERT_TRUE(folder.has_value()) << folder.error();
    const bool administrators = ownerIsSystemOrAdministratorsOrTrustedInstaller(folder->get()) == std::optional<bool>{true};
    EXPECT_TRUE(removeSettings(m_Folders, &acceptOwner).has_value());
    // An elevated test run (CI's) makes the folder as Administrators, and then it goes, when nothing holds it.
    EXPECT_TRUE(administrators || std::filesystem::exists(log));
}

/// Keys of this test's own in HKEY_CURRENT_USER\\Software, never TaskSmack's.
class WindowsUninstallMarkRemovalTest : public ::testing::Test
{
  protected:
    static constexpr const wchar_t* MARK = L"Uninstalled";

    void TearDown() override
    {
        deleteLink(m_Key + L"\\link");
        RegDeleteTreeW(HKEY_CURRENT_USER, m_Key.c_str());
    }

    /// The key @p path, made with the mark and another value if asked; it is closed again.
    static void make(const std::wstring& path, bool another = false)
    {
        UniqueRegistryKey key;
        ASSERT_EQ(RegCreateKeyExW(HKEY_CURRENT_USER, path.c_str(), 0, nullptr, 0, KEY_SET_VALUE, nullptr, key.put(), nullptr),
                  ERROR_SUCCESS);
        const DWORD one = 1;
        ASSERT_EQ(RegSetValueExW(key.get(), MARK, 0, REG_DWORD, reinterpret_cast<const BYTE*>(&one), sizeof(one)), ERROR_SUCCESS);
        if (another)
        {
            ASSERT_EQ(RegSetValueExW(key.get(), L"Other", 0, REG_DWORD, reinterpret_cast<const BYTE*>(&one), sizeof(one)), ERROR_SUCCESS);
        }
    }

    /// The key @p path made a registry link to this user's key @p target.
    static void makeLink(const std::wstring& path, const std::wstring& target)
    {
        UniqueRegistryKey user;
        ASSERT_EQ(RegOpenKeyExW(HKEY_CURRENT_USER, target.c_str(), 0, KEY_QUERY_VALUE, user.put()), ERROR_SUCCESS);
        std::array<std::byte, 1024> buffer{};
        ULONG needed = 0;
        using NtQueryKeyFn = LONG(NTAPI*)(HANDLE, int, PVOID, ULONG, PULONG);
        const auto ntQueryKey = reinterpret_cast<NtQueryKeyFn>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQueryKey"));
        ASSERT_NE(ntQueryKey, nullptr);
        constexpr int KEY_NAME_INFORMATION_CLASS = 3; // a ULONG length in bytes, then the full path
        ASSERT_EQ(ntQueryKey(user.get(), KEY_NAME_INFORMATION_CLASS, buffer.data(), static_cast<ULONG>(buffer.size()), &needed), 0);
        ULONG bytes = 0;
        std::memcpy(&bytes, buffer.data(), sizeof(bytes));
        UniqueRegistryKey link;
        ASSERT_EQ(RegCreateKeyExW(HKEY_CURRENT_USER,
                                  path.c_str(),
                                  0,
                                  nullptr,
                                  REG_OPTION_CREATE_LINK | REG_OPTION_VOLATILE,
                                  KEY_SET_VALUE | KEY_CREATE_LINK,
                                  nullptr,
                                  link.put(),
                                  nullptr),
                  ERROR_SUCCESS);
        ASSERT_EQ(RegSetValueExW(
                      link.get(), L"SymbolicLinkValue", 0, REG_LINK, reinterpret_cast<const BYTE*>(buffer.data() + sizeof(bytes)), bytes),
                  ERROR_SUCCESS);
    }

    /// The link itself, not what it names.
    static void deleteLink(const std::wstring& path)
    {
        UniqueRegistryKey link;
        if (RegOpenKeyExW(HKEY_CURRENT_USER, path.c_str(), REG_OPTION_OPEN_LINK, DELETE, link.put()) == ERROR_SUCCESS)
        {
            RegDeleteKeyExW(link.get(), L"", 0, 0);
        }
    }

    [[nodiscard]] static bool hasValue(const std::wstring& path, const wchar_t* value)
    {
        return RegGetValueW(HKEY_CURRENT_USER, path.c_str(), value, RRF_RT_REG_DWORD, nullptr, nullptr, nullptr) == ERROR_SUCCESS;
    }

    [[nodiscard]] static bool exists(const std::wstring& path)
    {
        UniqueRegistryKey key;
        return RegOpenKeyExW(HKEY_CURRENT_USER, path.c_str(), 0, KEY_QUERY_VALUE, key.put()) == ERROR_SUCCESS;
    }

    std::wstring m_Key = std::format(L"Software\\TaskSmackTests-mark-{}-{}", GetCurrentProcessId(), GetTickCount64());
};

TEST_F(WindowsUninstallMarkRemovalTest, TheMarkGoesAndTheKeyOnceItIsEmpty)
{
    make(m_Key);
    removeUninstallMark(HKEY_CURRENT_USER, m_Key);
    EXPECT_FALSE(exists(m_Key));
    removeUninstallMark(HKEY_CURRENT_USER, m_Key); // nothing there
    removeUninstallMark(HKEY_CURRENT_USER, L"");
    EXPECT_TRUE(exists(L"Software"));
}

TEST_F(WindowsUninstallMarkRemovalTest, AKeyWithAnythingElseInItStays)
{
    make(m_Key, true);
    removeUninstallMark(HKEY_CURRENT_USER, m_Key);
    EXPECT_FALSE(hasValue(m_Key, MARK));
    EXPECT_TRUE(hasValue(m_Key, L"Other"));

    make(m_Key + L"\\parent");
    make(m_Key + L"\\parent\\child");
    removeUninstallMark(HKEY_CURRENT_USER, m_Key + L"\\parent");
    EXPECT_FALSE(hasValue(m_Key + L"\\parent", MARK));
    EXPECT_TRUE(hasValue(m_Key + L"\\parent\\child", MARK));
}

// The user can plant a link at either key; the elevated delete must not reach what it names.
TEST_F(WindowsUninstallMarkRemovalTest, ARegistryLinkIsNeverFollowed)
{
    const std::wstring victim = m_Key + L"\\victim";
    make(victim);
    make(victim + L"\\TaskSmack");
    ASSERT_NO_FATAL_FAILURE(makeLink(m_Key + L"\\link", victim));
    ASSERT_TRUE(hasValue(m_Key + L"\\link", MARK)) << "the link works, so a plain delete would follow it";

    removeUninstallMark(HKEY_CURRENT_USER, m_Key + L"\\link");
    removeUninstallMark(HKEY_CURRENT_USER, m_Key + L"\\link\\TaskSmack");

    EXPECT_TRUE(hasValue(victim, MARK));
    EXPECT_TRUE(hasValue(victim + L"\\TaskSmack", MARK));
}

// #5221: elevated over the shoulder, the uninstaller runs as the administrator who typed the password. Their settings
// aren't the ones the user asked to remove, so it refuses before anything is read or deleted, and says whose they are.
TEST(WindowsSettingsRemovalAccountTest, AnotherAccountThanTheSignedInUserIsRefusedNamingIt)
{
    const auto removed = removeThisAccountsSettings([] { return SessionAccount{.otherAccount = true, .account = "admin"}; });

    ASSERT_FALSE(removed.has_value());
    EXPECT_NE(removed.error().find("runs as admin"), std::string::npos) << removed.error();
    EXPECT_NE(removed.error().find("Nothing was removed"), std::string::npos) << removed.error();
}

TEST(WindowsSettingsRemovalArgumentTest, OnlyTheOneArgumentAsksForIt)
{
    EXPECT_TRUE(isRequested(std::array<std::string, 2>{"TaskSmack.exe", "--remove-settings"}));
    EXPECT_FALSE(isRequested(std::array<std::string, 1>{"TaskSmack.exe"}));
    EXPECT_FALSE(isRequested(std::array<std::string, 2>{"--remove-settings", "--minimized"}));
    EXPECT_FALSE(isRequested(std::array<std::string, 3>{"TaskSmack.exe", "--remove-settings", "--minimized"}));
}

} // namespace
} // namespace Platform::Windows::SettingsRemoval
