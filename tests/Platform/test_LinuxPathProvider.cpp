/// @file test_LinuxPathProvider.cpp
/// @brief Integration tests for Platform::LinuxPathProvider
///
/// These tests verify path provider behavior on Linux systems.

#include <gtest/gtest.h>

#if defined(__linux__) && __has_include(<unistd.h>)

#include "Platform/ConfigDirectory.h"
#include "Platform/Linux/LinuxPathProvider.h"
#include "Platform/Linux/SessionUser.h"
#include "Support/ScopedEnv.h"

#include <array>
#include <cstdlib>
#include <filesystem>
#include <optional>
#include <string>

#include <pwd.h>
#include <unistd.h>

namespace Platform
{
namespace
{

// =============================================================================
// Construction and Basic Operations
// =============================================================================

TEST(LinuxPathProviderTest, ConstructsSuccessfully)
{
    EXPECT_NO_THROW({ LinuxPathProvider provider; });
}

// =============================================================================
// Executable Directory Tests
// =============================================================================

TEST(LinuxPathProviderTest, GetExecutableDirReturnsNonEmpty)
{
    LinuxPathProvider provider;
    const auto dir = provider.getExecutableDir();

    EXPECT_FALSE(dir.empty());
    EXPECT_TRUE(std::filesystem::exists(dir));
    EXPECT_TRUE(std::filesystem::is_directory(dir));
}

TEST(LinuxPathProviderTest, GetExecutableDirIsAbsolute)
{
    LinuxPathProvider provider;
    const auto dir = provider.getExecutableDir();

    EXPECT_TRUE(dir.is_absolute());
}

TEST(LinuxPathProviderTest, GetExecutableDirContainsTestExecutable)
{
    LinuxPathProvider provider;
    const auto dir = provider.getExecutableDir();

    // The test executable should be in this directory
    // Look for any file in the directory (test executable or related files)
    EXPECT_TRUE(std::filesystem::exists(dir));
    EXPECT_FALSE(std::filesystem::is_empty(dir));
}

// =============================================================================
// User Config Directory Tests
// =============================================================================

TEST(LinuxPathProviderTest, GetUserConfigDirReturnsNonEmpty)
{
    LinuxPathProvider provider;
    const auto dir = provider.getUserConfigDir();

    EXPECT_FALSE(dir.empty());
}

TEST(LinuxPathProviderTest, GetUserConfigDirIsAbsolute)
{
    LinuxPathProvider provider;
    const auto dir = provider.getUserConfigDir();

    EXPECT_TRUE(dir.is_absolute());
}

TEST(LinuxPathProviderTest, GetUserConfigDirEndsWithTasksmack)
{
    LinuxPathProvider provider;
    const auto dir = provider.getUserConfigDir();

    // Should end with "tasksmack" subdirectory
    EXPECT_EQ(dir.filename().string(), "tasksmack");
}

TEST(LinuxPathProviderTest, GetUserConfigDirRespectsXDG_CONFIG_HOME)
{
    // The environment's rule for a normal session. A capabilities session (a setcap'd test binary) keeps its own
    // user's settings whatever XDG_CONFIG_HOME and HOME say (#4802): ACapabilitiesSessionsEnvironmentNamesSettingsOnly-
    // InsideItsOwnHome tests that rule.
    if (SessionUser::capabilitiesOnlySession())
    {
        GTEST_SKIP() << "a capabilities session ignores the environment's folder outside the user's home (#4802)";
    }
    LinuxPathProvider provider;

    // Restored however the test ends (#4361)
    const std::string testPath = "/tmp/test_config";
    const ::TestSupport::ScopedEnv xdg("XDG_CONFIG_HOME", testPath);
    ASSERT_TRUE(xdg.applied());

    const auto dir = provider.getUserConfigDir();

    // Should use XDG_CONFIG_HOME
    EXPECT_TRUE(dir.string().find(testPath) != std::string::npos);
    EXPECT_EQ(dir.filename().string(), "tasksmack");
}

TEST(LinuxPathProviderTest, GetUserConfigDirFallsBackToHome)
{
    LinuxPathProvider provider;

    // Unset to test the fallback, and restored however the test ends (#4361)
    const ::TestSupport::ScopedEnv xdg("XDG_CONFIG_HOME", std::nullopt);
    ASSERT_TRUE(xdg.applied());
    const char* const home = std::getenv("HOME"); // NOLINT(concurrency-mt-unsafe) - test thread

    const auto dir = provider.getUserConfigDir();

    // Should fall back to $HOME/.config/tasksmack
    if (home != nullptr && home[0] != '\0')
    {
        EXPECT_TRUE(dir.string().contains(home));
        EXPECT_TRUE(dir.string().contains(".config"));
    }
    EXPECT_EQ(dir.filename().string(), "tasksmack");
}

TEST(LinuxPathProviderTest, GetUserConfigDirHandlesEmptyXDG)
{
    LinuxPathProvider provider;

    // Set but empty, and restored however the test ends (#4361)
    const ::TestSupport::ScopedEnv xdg("XDG_CONFIG_HOME", "");
    ASSERT_TRUE(xdg.applied());

    const auto dir = provider.getUserConfigDir();

    // Should fall back to HOME or current directory
    EXPECT_FALSE(dir.empty());
}

// =============================================================================
// Consistency Tests
// =============================================================================

TEST(LinuxPathProviderTest, MultipleCallsReturnSamePaths)
{
    LinuxPathProvider provider;

    const auto dir1 = provider.getExecutableDir();
    const auto dir2 = provider.getExecutableDir();
    EXPECT_EQ(dir1, dir2);

    const auto config1 = provider.getUserConfigDir();
    const auto config2 = provider.getUserConfigDir();
    EXPECT_EQ(config1, config2);
}

TEST(LinuxPathProviderTest, GetUserConfigDirFallsBackToThePasswdHome_WhenBothEnvVarsEmpty)
{
    // When XDG_CONFIG_HOME and HOME are both set to empty strings, getUserConfigDir() uses the passwd
    // entry's home, as UserConfig does for config.toml (#2438) -- not the working directory.

    // Both set but empty while the provider reads them, then put back exactly as found, set or not (#4361)
    const std::filesystem::path dir = []
    {
        const ::TestSupport::ScopedEnv xdg("XDG_CONFIG_HOME", "");
        const ::TestSupport::ScopedEnv home("HOME", "");
        EXPECT_TRUE(xdg.applied() && home.applied());
        const LinuxPathProvider provider;
        return provider.getUserConfigDir();
    }();

    struct passwd entry = {};
    struct passwd* result = nullptr;
    std::array<char, 1024> buffer{};
    ASSERT_EQ(::getpwuid_r(::getuid(), &entry, buffer.data(), buffer.size(), &result), 0);
    ASSERT_NE(result, nullptr);
    EXPECT_EQ(dir, std::filesystem::path(result->pw_dir) / ".config" / "tasksmack");
}

// #2438: the user themes' directory is config.toml's, by the same rules: a relative XDG_CONFIG_HOME is
// ignored, as the XDG spec says, for ~/.config/tasksmack.
TEST(LinuxPathProviderTest, GetUserConfigDirIgnoresARelativeXdgConfigHomeAsUserConfigDoes)
{
    // The environment's rule for a normal session. A capabilities session (a setcap'd test binary) keeps its own
    // user's settings whatever XDG_CONFIG_HOME and HOME say (#4802): ACapabilitiesSessionsEnvironmentNamesSettingsOnly-
    // InsideItsOwnHome tests that rule.
    if (SessionUser::capabilitiesOnlySession())
    {
        GTEST_SKIP() << "a capabilities session ignores the environment's folder outside the user's home (#4802)";
    }
    const std::filesystem::path relative = []
    {
        // Restored however the test ends (#4361)
        const ::TestSupport::ScopedEnv home("HOME", "/home/someone");
        const ::TestSupport::ScopedEnv xdg("XDG_CONFIG_HOME", "relative/cfg");
        EXPECT_TRUE(home.applied() && xdg.applied());
        const LinuxPathProvider provider;
        return provider.getUserConfigDir();
    }();
    const ConfigDirectory::ConfigDirectoryChoice userConfigs =
        ConfigDirectory::configDirectoryFrom(std::string("relative/cfg"), std::string("/home/someone"), nullptr, "/cwd");

    EXPECT_EQ(relative, std::filesystem::path("/home/someone/.config/tasksmack"));
    EXPECT_EQ(relative, userConfigs.directory) << "the directory UserConfig's rules give";
}

} // namespace
} // namespace Platform

#endif // __linux__
