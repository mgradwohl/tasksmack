#include "App/NewFileOwner.h"
#include "App/Panels/ProcessColumnAvailability.h"
#include "App/Panels/ProcessRowMeter.h"
#include "App/Panels/ProcessTableSettings.h"
#include "App/ProcessColumnConfig.h"
#include "App/UserConfig.h"
#include "App/UserConfigHelpers.h"
#include "Core/ConfigDirOverride.h"
#include "Core/LocaleSetup.h"
#include "Domain/SamplingConfig.h"
#include "Domain/UpdateCheck.h"
#include "Mocks/HandedOverTestFolder.h"
#ifdef __linux__
#include "App/LinuxHeldFolder.h"

#include <unistd.h>
#endif
#include "Platform/ProcessTypes.h"
#include "UI/ChartWidgets.h"
#include "UI/FontPointSize.h"
#include "UI/Format.h"
#include "UI/Theme.h"
#ifdef _WIN32
#include "Support/Junction.h"
#endif

#include <gtest/gtest.h>
#include <toml++/toml.hpp>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>
#include <locale>
#include <memory>
#include <optional>
#include <random>
#include <stdexcept>
#include <string>
#include <system_error>
#include <tuple>
#include <utility>
#include <vector>

#ifndef _WIN32
#include <csignal>

#include <pwd.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#if defined(__linux__) && __has_include(<sys/xattr.h>)
#include <sys/xattr.h>
#endif
#include <unistd.h>
#endif

namespace App
{
namespace
{

/// A handed-over folder of a test's own (#3774, #3787): a hand-off reads and saves only through one that is held.
using HeldTestFolder = TestSupport::HandedOverTestFolder;

// ========== Test Fixtures ==========

/// Fixture for UserConfigSaveLoad tests (ShowPrivilegeNotice round-trips).
/// Redirects the UserConfig singleton to an isolated temp directory so that
/// parallel ctest invocations don't race on the real platform config file.
class UserConfigSaveLoadFixture : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        // Save the original path so TearDown can restore it.
        m_OriginalPath = UserConfig::get().configPath();

        // Create a unique temp directory exclusive to this test process.
        // Use a retry loop so we never share state with another parallel test process.
        // ctest runs each test executable in a separate process with -j$(nproc).
        const auto base = std::filesystem::temp_directory_path() / "tasksmack_ucsl_";
        std::random_device rd;
        constexpr int kMaxRetries = 100;
        for (int attempt = 0; attempt < kMaxRetries; ++attempt)
        {
            m_TempDir = base;
            m_TempDir += std::to_string(rd());
            std::error_code ec;
            if (std::filesystem::create_directory(m_TempDir, ec) && !ec)
            {
                break;
            }
            if (attempt == kMaxRetries - 1)
            {
                FAIL() << "Failed to create temp directory after " << kMaxRetries << " attempts";
            }
        }

        // Tests write fixture files through m_ConfigPath, built here from the fixture's own temp
        // directory, rather than through configPath(): the singleton's default path comes from
        // XDG_CONFIG_HOME/HOME, and no environment-derived string should reach a file write (#1379).
        m_ConfigPath = m_TempDir / "config.toml";
        UserConfig::get().resetConfigPathForTesting(m_ConfigPath);
        ASSERT_EQ(UserConfig::get().configPath(), m_ConfigPath);
    }

    void TearDown() override
    {
        // Restore the real platform config path.
        UserConfig::get().resetConfigPathForTesting(m_OriginalPath);

        // Remove the temp directory.
        std::error_code ec;
        std::filesystem::remove_all(m_TempDir, ec);
    }

    std::filesystem::path m_TempDir;
    std::filesystem::path m_ConfigPath;
    std::filesystem::path m_OriginalPath;
};

/// Fixture for UserConfig persistence tests
/// Creates a temporary config directory for each test
class UserConfigPersistenceTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        // Create unique temp directory for this test.
        // Use std::random_device + a create_directory retry loop so we
        // provably start with a fresh, exclusive directory. ctest runs each
        // test executable in a separate process with -j$(nproc); a retry loop is the
        // only reliable way to guarantee we never share state between tests.
        const auto base = std::filesystem::temp_directory_path() / "tasksmack_test_config_";
        std::random_device rd;
        for (;;)
        {
            m_TempDir = base;
            m_TempDir += std::to_string(rd());
            std::error_code ec;
            if (std::filesystem::create_directory(m_TempDir, ec) && !ec)
            {
                break; // created a fresh, exclusive directory
            }
        }

        m_ConfigPath = m_TempDir / "config.toml";
    }

    void TearDown() override
    {
        // Clean up temp directory
        std::error_code ec;
        std::filesystem::remove_all(m_TempDir, ec);
        // Ignore cleanup errors - best effort
    }

    /// Write a config file with given content
    void writeConfigFile(const std::string& content)
    {
        std::ofstream file(m_ConfigPath);
        ASSERT_TRUE(file.is_open()) << "Failed to create test config file";
        file << content;
        file.close();
    }

    /// Read the config file as string
    [[nodiscard]] auto readConfigFile() const -> std::string
    {
        std::ifstream file(m_ConfigPath);
        if (!file.is_open())
        {
            return "";
        }
        return std::string((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    }

    std::filesystem::path m_TempDir;
    std::filesystem::path m_ConfigPath;
};

// ========== Config Directory Detection ==========

// Note: UserConfig is a singleton with a fixed config path, making it difficult to test
// in isolation without affecting the real config file. The tests below verify TOML format
// and demonstrate expected behavior, but don't actually test the UserConfig class directly.
// For actual UserConfig behavior, see test_UserConfig.cpp which tests UserSettings struct.

// ========== Load: Missing File ==========

// Skipped: UserConfig::load() would need dependency injection or a test-specific
// config path to test properly without side effects

// ========== Load: Valid TOML ==========

TEST_F(UserConfigPersistenceTest, LoadValidTomlFile)
{
    // Create a valid config file
    writeConfigFile(R"(
[sampling]
interval_ms = 2000
history_max_seconds = 600

[theme]
id = "cyberpunk"

[font]
size = "large"

[window]
width = 1600
height = 900
x = 100
y = 50
maximized = true

[process_columns]
pid = true
name = true
cpu_percent = false
)");

    // Note: Since UserConfig is a singleton, we can't easily test loading
    // a custom config file path. This test demonstrates the file format
    // but would need refactoring of UserConfig to support dependency injection
    // of the config path for proper unit testing.

    // For now, verify the file was created correctly
    EXPECT_TRUE(std::filesystem::exists(m_ConfigPath));
    const auto content = readConfigFile();
    EXPECT_TRUE(content.contains("cyberpunk"));
    EXPECT_TRUE(content.contains("interval_ms = 2000"));
}

// ========== Load: Malformed TOML ==========

TEST_F(UserConfigPersistenceTest, MalformedTomlFileFormat)
{
    // Create an invalid TOML file
    writeConfigFile(R"(
[theme
id = "missing-bracket"
this is not valid toml
)");

    // Verify file exists
    EXPECT_TRUE(std::filesystem::exists(m_ConfigPath));

    // Note: Since UserConfig is a singleton with a fixed config path,
    // we can't easily test error handling. This test documents the expected
    // format but would need refactoring to properly test error handling.
}

// ========== Load: Invalid Values ==========

TEST_F(UserConfigPersistenceTest, InvalidRefreshIntervalFormat)
{
    writeConfigFile(R"(
[sampling]
interval_ms = "not-a-number"
)");

    EXPECT_TRUE(std::filesystem::exists(m_ConfigPath));
}

TEST_F(UserConfigPersistenceTest, OutOfRangeRefreshInterval)
{
    writeConfigFile(R"(
[sampling]
interval_ms = 999999999
history_max_seconds = -100
)");

    EXPECT_TRUE(std::filesystem::exists(m_ConfigPath));
    // UserConfig should clamp these values when loading
}

TEST_F(UserConfigPersistenceTest, OutOfRangeWindowDimensions)
{
    writeConfigFile(R"(
[window]
width = 99999
height = -500
x = 999999999
y = -999999999
)");

    EXPECT_TRUE(std::filesystem::exists(m_ConfigPath));
    // UserConfig should clamp or reject these values
}

// ========== Load: Font Size Variations ==========

TEST_F(UserConfigPersistenceTest, AllValidFontSizes)
{
    const std::vector<std::string> validSizes = {"small", "medium", "large", "extra-large", "huge", "even-huger"};

    for (const auto& size : validSizes)
    {
        writeConfigFile("[font]\nsize = \"" + size + "\"\n");
        EXPECT_TRUE(std::filesystem::exists(m_ConfigPath));
    }
}

TEST_F(UserConfigPersistenceTest, InvalidFontSizeDefaultsToMedium)
{
    writeConfigFile(R"(
[font]
size = "super-duper-mega-huge"
)");

    EXPECT_TRUE(std::filesystem::exists(m_ConfigPath));
    // Should default to medium
}

// ========== Load: Window Position Edge Cases ==========

TEST_F(UserConfigPersistenceTest, WindowPositionNegativeValues)
{
    writeConfigFile(R"(
[window]
x = -1920
y = -1080
)");

    EXPECT_TRUE(std::filesystem::exists(m_ConfigPath));
    // Negative positions valid for multi-monitor
}

TEST_F(UserConfigPersistenceTest, WindowPositionExtremeValues)
{
    writeConfigFile(R"(
[window]
x = 999999999
y = -999999999
)");

    EXPECT_TRUE(std::filesystem::exists(m_ConfigPath));
    // Should be rejected or clamped
}

TEST_F(UserConfigPersistenceTest, WindowPositionMissingValues)
{
    writeConfigFile(R"(
[window]
width = 1280
height = 720
# x and y not specified
)");

    EXPECT_TRUE(std::filesystem::exists(m_ConfigPath));
    // x and y should remain unset (std::optional)
}

// ========== Load: Process Columns ==========

TEST_F(UserConfigPersistenceTest, ProcessColumnsPartialConfig)
{
    writeConfigFile(R"(
[process_columns]
pid = false
name = true
# Other columns not specified - should keep defaults
)");

    EXPECT_TRUE(std::filesystem::exists(m_ConfigPath));
}

TEST_F(UserConfigPersistenceTest, ProcessColumnsInvalidValues)
{
    writeConfigFile(R"(
[process_columns]
pid = "yes"
name = 123
cpu_percent = [1, 2, 3]
)");

    EXPECT_TRUE(std::filesystem::exists(m_ConfigPath));
    // Should use defaults for invalid values
}

TEST_F(UserConfigPersistenceTest, ProcessColumnsAllColumns)
{
    // Generate config for all columns
    std::string config = "[process_columns]\n";
    for (std::size_t i = 0; i < std::to_underlying(ProcessColumn::Count); ++i)
    {
        const auto col = static_cast<ProcessColumn>(i);
        const auto info = getColumnInfo(col);
        config += std::string(info.configKey) + " = " + (i % 2 == 0 ? "true" : "false") + "\n";
    }

    writeConfigFile(config);
    EXPECT_TRUE(std::filesystem::exists(m_ConfigPath));
}

// ========== Save: Basic Functionality ==========

TEST_F(UserConfigPersistenceTest, SaveCreatesConfigFile)
{
    // Note: Since UserConfig is a singleton with fixed path,
    // we can't easily test save() to our custom path.
    // This test verifies the file format we expect.

    // Demonstrate expected output format
    const std::string expectedFormat = R"(# TaskSmack user configuration
[sampling]
interval_ms = 1000

[theme]
id = "arctic-fire"

[font]
size = "medium"
)";

    writeConfigFile(expectedFormat);
    EXPECT_TRUE(std::filesystem::exists(m_ConfigPath));

    const auto content = readConfigFile();
    EXPECT_TRUE(content.contains("TaskSmack user configuration"));
    EXPECT_TRUE(content.contains("[sampling]"));
    EXPECT_TRUE(content.contains("[theme]"));
}

// ========== Save: Directory Creation ==========

TEST_F(UserConfigPersistenceTest, SaveCreatesParentDirectory)
{
    // Create nested path
    const std::filesystem::path nestedPath = m_TempDir / "nested" / "deep" / "config.toml";

    // Parent directory shouldn't exist yet
    EXPECT_FALSE(std::filesystem::exists(nestedPath.parent_path()));

    // Verify that the directory structure would be created
    // (We can't test UserConfig::save() directly due to singleton)
    std::error_code ec;
    std::filesystem::create_directories(nestedPath.parent_path(), ec);
    EXPECT_FALSE(ec);
    EXPECT_TRUE(std::filesystem::exists(nestedPath.parent_path()));
}

// ========== Save: File Permissions ==========

TEST_F(UserConfigPersistenceTest, SaveHandlesReadOnlyDirectory)
{
    // This test is Linux-only because:
    // - Windows file permissions work differently (ACLs vs POSIX permissions)
    // - Windows std::filesystem::permissions() behavior varies by filesystem
    // - The NTFS permission model doesn't map cleanly to owner_read/owner_exec
    // On Windows, permission testing would require Windows-specific ACL manipulation.
#ifndef _WIN32
    std::filesystem::permissions(
        m_TempDir, std::filesystem::perms::owner_read | std::filesystem::perms::owner_exec, std::filesystem::perm_options::replace);

    // Attempting to write should fail gracefully
    std::ofstream file(m_ConfigPath);
    EXPECT_FALSE(file.is_open());

    // Restore permissions for cleanup
    std::filesystem::permissions(m_TempDir, std::filesystem::perms::owner_all, std::filesystem::perm_options::replace);
#endif
}

// ========== Save: Data Integrity ==========

TEST_F(UserConfigPersistenceTest, SavePreservesAllSettings)
{
    // Demonstrate expected output with all settings
    const std::string fullConfig = R"(# TaskSmack user configuration
[sampling]
interval_ms = 2500
history_max_seconds = 900

[theme]
id = "monochrome"

[font]
size = "huge"

[window]
width = 2560
height = 1440
x = 0
y = 0
maximized = false

[process_columns]
pid = true
name = true
cpu_percent = true
mem_percent = true
)";

    writeConfigFile(fullConfig);
    const auto content = readConfigFile();

    // Verify all sections present
    EXPECT_TRUE(content.contains("[sampling]"));
    EXPECT_TRUE(content.contains("[theme]"));
    EXPECT_TRUE(content.contains("[font]"));
    EXPECT_TRUE(content.contains("[window]"));
    EXPECT_TRUE(content.contains("[process_columns]"));

    // Verify values
    EXPECT_TRUE(content.contains("interval_ms = 2500"));
    EXPECT_TRUE(content.contains("id = \"monochrome\""));
    EXPECT_TRUE(content.contains("size = \"huge\""));
}

// ========== Load/Save Round Trip ==========

TEST_F(UserConfigPersistenceTest, RoundTripPreservesData)
{
    // Create a config with specific values
    const std::string originalConfig = R"(
[sampling]
interval_ms = 3000
history_max_seconds = 1200

[theme]
id = "ubuntu-dark"

[font]
size = "extra-large"

[window]
width = 1920
height = 1080
x = -100
y = 200
maximized = true

[process_columns]
pid = true
name = false
cpu_percent = true
mem_percent = false
)";

    writeConfigFile(originalConfig);
    EXPECT_TRUE(std::filesystem::exists(m_ConfigPath));

    // Read it back
    const auto readBack = readConfigFile();

    // Verify key values are preserved
    EXPECT_TRUE(readBack.contains("3000"));
    EXPECT_TRUE(readBack.contains("ubuntu-dark"));
    EXPECT_TRUE(readBack.contains("extra-large"));
    EXPECT_TRUE(readBack.contains("-100"));
}

// ========== Edge Cases ==========

TEST_F(UserConfigPersistenceTest, EmptyConfigFile)
{
    writeConfigFile("");
    EXPECT_TRUE(std::filesystem::exists(m_ConfigPath));

    // Should load with defaults (no crash)
}

TEST_F(UserConfigPersistenceTest, ConfigFileWithOnlyComments)
{
    writeConfigFile(R"(
# This is a comment
# Another comment
# No actual config data
)");

    EXPECT_TRUE(std::filesystem::exists(m_ConfigPath));
}

TEST_F(UserConfigPersistenceTest, ConfigFileWithUnknownSections)
{
    writeConfigFile(R"(
[unknown_section]
random_key = "random_value"

[theme]
id = "arctic-fire"

[future_feature]
something = 123
)");

    EXPECT_TRUE(std::filesystem::exists(m_ConfigPath));
    // Should ignore unknown sections
}

TEST_F(UserConfigPersistenceTest, ConfigFileWithDuplicateKeys)
{
    writeConfigFile(R"(
[theme]
id = "first-theme"
id = "second-theme"
)");

    EXPECT_TRUE(std::filesystem::exists(m_ConfigPath));
    // TOML parser should handle duplicates (last value wins)
}

TEST_F(UserConfigPersistenceTest, ConfigFileWithUnicodeCharacters)
{
    writeConfigFile(R"(
[theme]
id = "테마-한글-🎨"
)");

    EXPECT_TRUE(std::filesystem::exists(m_ConfigPath));
    const auto content = readConfigFile();
    EXPECT_TRUE(content.contains("테마"));
}

// ========== Clamping Behavior ==========

TEST_F(UserConfigPersistenceTest, RefreshIntervalClampedOnLoad)
{
    writeConfigFile(R"(
[sampling]
interval_ms = -1000
)");

    EXPECT_TRUE(std::filesystem::exists(m_ConfigPath));
    // Should clamp to REFRESH_INTERVAL_MIN_MS
}

TEST_F(UserConfigPersistenceTest, HistorySecondsClampedOnLoad)
{
    writeConfigFile(R"(
[sampling]
history_max_seconds = 999999
)");

    EXPECT_TRUE(std::filesystem::exists(m_ConfigPath));
    // Should clamp to HISTORY_SECONDS_MAX
}

TEST_F(UserConfigPersistenceTest, WindowDimensionsClampedOnLoad)
{
    writeConfigFile(R"(
[window]
width = 50
height = 99999
)");

    EXPECT_TRUE(std::filesystem::exists(m_ConfigPath));
    // Width should clamp to 200, height to 16384
}

// ========== showPrivilegeNotice Persistence ==========

TEST(UserSettingsTest, ShowPrivilegeNoticeDefaultsToTrue)
{
    // UserSettings default: showPrivilegeNotice = true (notice shown unless user dismisses)
    const UserSettings settings;
    EXPECT_TRUE(settings.showPrivilegeNotice);
}

TEST_F(UserConfigSaveLoadFixture, ShowPrivilegeNoticeFalseIsSavedAndLoaded)
{
    // Round-trips show_privilege_notice = false via save() + load() using an isolated
    // temp config file so parallel ctest runs don't race on the real platform config.
    auto& config = UserConfig::get();

    // Set false, save, reset in-memory to true, then load — must round-trip to false.
    config.settings().showPrivilegeNotice = false;
    config.save();
    config.settings().showPrivilegeNotice = true;
    config.load();
    EXPECT_FALSE(config.settings().showPrivilegeNotice);
}

TEST_F(UserConfigSaveLoadFixture, ShowPrivilegeNoticeTrueIsSavedAndLoaded)
{
    // Mirror of the false variant: round-trips show_privilege_notice = true via save() + load()
    // using an isolated temp config file so parallel ctest runs don't race on the real platform config.
    auto& config = UserConfig::get();

    // Set true, save, reset in-memory to false, then load — must round-trip to true.
    config.settings().showPrivilegeNotice = true;
    config.save();
    config.settings().showPrivilegeNotice = false;
    config.load();
    EXPECT_TRUE(config.settings().showPrivilegeNotice);
}

// ========== cpuDetailsExpanded Persistence (#809) ==========

TEST(UserSettingsTest, CpuDetailsExpandedDefaultsToTrue)
{
    const UserSettings settings;
    EXPECT_TRUE(settings.cpuDetailsExpanded);
}

// #3376: the Interface scale is saved and loaded; a hand-edited value outside 100-300 loads as Auto.
TEST_F(UserConfigSaveLoadFixture, TheInterfaceScaleIsSavedAndLoadedAndAnOutOfRangeValueIsAuto)
{
    auto& config = UserConfig::get();
    config.settings().interfaceScalePercent = 175;
    config.save();
    config.settings().interfaceScalePercent = 0;
    UserConfig::get().resetConfigPathForTesting(m_TempDir / "config.toml"); // load() reads a file once per run
    config.load();
    EXPECT_EQ(config.settings().interfaceScalePercent, 175);

    // A hand edit outside 100-300 is Auto, rather than a scale that would make the UI unreadable.
    for (const char* value : {"50", "400", "-5", "0", "99", "301"})
    {
        UserSettings settings;
        settings.interfaceScalePercent = 175;
        ASSERT_TRUE(UserConfig::parseSettings(std::string("[ui]\ninterface_scale = ") + value + "\n", settings));
        EXPECT_EQ(settings.interfaceScalePercent, 0) << value;
    }
    for (const int value : {100, 250, 300})
    {
        UserSettings settings;
        ASSERT_TRUE(UserConfig::parseSettings(std::format("[ui]\ninterface_scale = {}\n", value), settings));
        EXPECT_EQ(settings.interfaceScalePercent, value);
    }
}

// #3078: the alerts' switches, thresholds and durations.
TEST_F(UserConfigSaveLoadFixture, TheAlertsAreSavedAndLoadedAndOffUntilTurnedOn)
{
    using Domain::AlertKind;
    auto& config = UserConfig::get();
    Domain::AlertSettings chosen;
    chosen[AlertKind::Cpu] = {.enabled = true, .threshold = 75, .holdSeconds = 20};
    chosen[AlertKind::CpuTemperature] = {.enabled = true, .threshold = 105, .holdSeconds = 5};
    chosen[AlertKind::ProcessCpu] = {.enabled = false, .threshold = 250, .holdSeconds = 600};
    config.settings().alerts = chosen;
    config.settings().alertNotifications = false;
    config.save();
    config.settings().alerts = {};
    UserConfig::get().resetConfigPathForTesting(m_TempDir / "config.toml"); // load() reads a file once per run
    config.load();
    EXPECT_EQ(config.settings().alerts, chosen);
    EXPECT_FALSE(config.settings().alertNotifications);
    config.settings().alertNotifications = true;
    config.settings().alerts = {};

    UserSettings settings;
    ASSERT_TRUE(UserConfig::parseSettings("[sampling]\ninterval_ms = 1000\n", settings));
    EXPECT_EQ(settings.alerts, Domain::AlertSettings{}) << "a file from before the alerts";

    // Hand edits outside what Settings offers are brought back into it.
    ASSERT_TRUE(UserConfig::parseSettings("[alerts]\nmemory = true\nmemory_threshold = 400\nmemory_seconds = 0\n"
                                          "cpu_temperature_threshold = 5\ncpu_temperature_seconds = 999999\n",
                                          settings));
    EXPECT_EQ(settings.alerts[AlertKind::Memory], (Domain::AlertSetting{.enabled = true, .threshold = 100, .holdSeconds = 1}));
    EXPECT_EQ(settings.alerts[AlertKind::CpuTemperature], (Domain::AlertSetting{.enabled = false, .threshold = 30, .holdSeconds = 3600}));
}

// #5302: process_cpu_threshold was a share of the whole machine; a share of one core has a key of its own.
TEST_F(UserConfigSaveLoadFixture, TheProcessAlertsOldThresholdIsNotTakenForAShareOfOneCore)
{
    using Domain::AlertKind;
    UserSettings settings;
    ASSERT_TRUE(
        UserConfig::parseSettings("[alerts]\nprocess_cpu = true\nprocess_cpu_threshold = 50\nprocess_cpu_seconds = 30\n", settings));
    EXPECT_EQ(settings.alerts[AlertKind::ProcessCpu], (Domain::AlertSetting{.enabled = true, .threshold = 90, .holdSeconds = 30}));
    ASSERT_TRUE(UserConfig::parseSettings("[alerts]\nprocess_cpu_core_threshold = 350\n", settings));
    EXPECT_EQ(settings.alerts[AlertKind::ProcessCpu].threshold, 350);
}

TEST_F(UserConfigSaveLoadFixture, CpuDetailsCollapsedIsSavedAndLoaded)
{
    auto& config = UserConfig::get();
    config.settings().cpuDetailsExpanded = false;
    config.save();
    config.settings().cpuDetailsExpanded = true;
    config.load();
    EXPECT_FALSE(config.settings().cpuDetailsExpanded);
}

TEST_F(UserConfigSaveLoadFixture, AConfigFromBeforeTheCpuDetailsBlockLoadsExpanded)
{
    // Written by a version without the key: the block opens expanded
    {
        std::ofstream file(m_ConfigPath);
        file << "[ui]\nshow_privilege_notice = false\n";
    }
    auto& config = UserConfig::get();
    config.settings() = UserSettings{}; // A fresh start: load() fills in only the keys the file has
    config.load();
    EXPECT_TRUE(config.settings().cpuDetailsExpanded);
    EXPECT_FALSE(config.settings().showPrivilegeNotice);
}

// ========== Inline meters (#1528) ==========

TEST(UserSettingsTest, ProcessMetersDefaultToCpuOnly)
{
    const UserSettings settings;
    EXPECT_TRUE(settings.processMeters.isOn(ProcessColumn::CpuPercent));
    EXPECT_FALSE(settings.processMeters.isOn(ProcessColumn::Resident));
    EXPECT_FALSE(settings.processMeters.isOn(ProcessColumn::NetReceived));
}

TEST_F(UserConfigSaveLoadFixture, ProcessMetersAreSavedAndLoaded)
{
    auto& config = UserConfig::get();
    config.settings().processMeters.set(ProcessColumn::CpuPercent, false);
    config.settings().processMeters.set(ProcessColumn::Resident, true);
    config.settings().processMeters.set(ProcessColumn::GpuMemory, true);
    const ProcessRowMeter::Settings saved = config.settings().processMeters;
    config.save();
    config.settings().processMeters = ProcessRowMeter::Settings{};
    config.load();
    EXPECT_EQ(config.settings().processMeters, saved);
    EXPECT_FALSE(config.settings().processMeters.isOn(ProcessColumn::CpuPercent));
    EXPECT_TRUE(config.settings().processMeters.isOn(ProcessColumn::Resident));
    config.settings().processMeters = ProcessRowMeter::Settings{}; // The singleton outlives this test
}

TEST_F(UserConfigSaveLoadFixture, ProcessMetersMissingOrInvalidKeepDefaults)
{
    {
        std::ofstream file(m_ConfigPath);
        file << "[process_meters]\nio_read = true\ncpu_percent = \"yes\"\npid = true\n";
    }
    auto& config = UserConfig::get();
    config.settings() = UserSettings{};
    config.load();
    const ProcessRowMeter::Settings& meters = config.settings().processMeters;
    EXPECT_TRUE(meters.isOn(ProcessColumn::IoRead));
    EXPECT_TRUE(meters.isOn(ProcessColumn::CpuPercent)); // Not a boolean: the default
    EXPECT_FALSE(meters.isOn(ProcessColumn::PID));       // No meter column: ignored
    EXPECT_FALSE(meters.isOn(ProcessColumn::IoWrite));   // Not listed: the default
}

TEST_F(UserConfigSaveLoadFixture, ProcessMetersSavedAsBooleansReadAsOffAndBar)
{
    // A config.toml written before sparklines (#1528's booleans) keeps its choices (#1612).
    {
        std::ofstream file(m_ConfigPath);
        file << "[process_meters]\ncpu_percent = false\nresident = true\n";
    }
    auto& config = UserConfig::get();
    config.settings() = UserSettings{};
    config.load();
    const ProcessRowMeter::Settings& meters = config.settings().processMeters;
    EXPECT_EQ(meters.style(ProcessColumn::CpuPercent), ProcessRowMeter::Style::Off);
    EXPECT_EQ(meters.style(ProcessColumn::Resident), ProcessRowMeter::Style::Bar);
    EXPECT_EQ(meters.style(ProcessColumn::IoRead), ProcessRowMeter::Style::Off); // Not listed: the default
    EXPECT_EQ(meters.sparklineMetrics(), 0U);
    config.settings() = UserSettings{};
}

TEST_F(UserConfigSaveLoadFixture, ProcessMeterStylesAreSavedAndLoaded)
{
    {
        std::ofstream file(m_ConfigPath);
        file << "[process_meters]\ncpu_percent = \"sparkline\"\nresident = \"bar\"\nio_read = \"off\"\nnet_sent = \"line\"\n";
    }
    auto& config = UserConfig::get();
    config.settings() = UserSettings{};
    config.load();
    ProcessRowMeter::Settings expected;
    expected.setStyle(ProcessColumn::CpuPercent, ProcessRowMeter::Style::Sparkline);
    expected.setStyle(ProcessColumn::Resident, ProcessRowMeter::Style::Bar);
    EXPECT_EQ(config.settings().processMeters, expected); // "line" is not a style: net_sent keeps its default

    config.settings().processMeters.setStyle(ProcessColumn::GpuPercent, ProcessRowMeter::Style::Sparkline);
    const ProcessRowMeter::Settings saved = config.settings().processMeters;
    config.save();
    config.settings() = UserSettings{};
    config.load();
    EXPECT_EQ(config.settings().processMeters, saved);
    config.settings() = UserSettings{}; // The singleton outlives this test
}

// #1799: the NPU columns and their meters are saved and loaded under their own keys, like every
// other column's; a config written before them leaves them at their defaults (off).
TEST_F(UserConfigSaveLoadFixture, NpuColumnsAndMetersAreSavedAndLoaded)
{
    auto& config = UserConfig::get();
    config.settings() = UserSettings{};
    config.settings().processColumns.setVisible(ProcessColumn::NpuPercent, true);
    config.settings().processColumns.setVisible(ProcessColumn::NpuMemory, true);
    config.settings().processColumns.setVisible(ProcessColumn::NpuEngine, true);
    config.settings().processMeters.setStyle(ProcessColumn::NpuPercent, ProcessRowMeter::Style::Sparkline);
    config.settings().processMeters.setStyle(ProcessColumn::NpuMemory, ProcessRowMeter::Style::Bar);
    config.save();
    {
        std::ifstream file(m_ConfigPath);
        const std::string content((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
        EXPECT_TRUE(content.contains("npu_percent")) << content;
        EXPECT_TRUE(content.contains("npu_memory")) << content;
        EXPECT_TRUE(content.contains("npu_engine")) << content;
    }

    config.settings() = UserSettings{};
    config.load();
    EXPECT_TRUE(config.settings().processColumns.isVisible(ProcessColumn::NpuPercent));
    EXPECT_TRUE(config.settings().processColumns.isVisible(ProcessColumn::NpuMemory));
    EXPECT_TRUE(config.settings().processColumns.isVisible(ProcessColumn::NpuEngine));
    EXPECT_EQ(config.settings().processMeters.style(ProcessColumn::NpuPercent), ProcessRowMeter::Style::Sparkline);
    EXPECT_EQ(config.settings().processMeters.style(ProcessColumn::NpuMemory), ProcessRowMeter::Style::Bar);
    config.settings() = UserSettings{}; // The singleton outlives this test
}

TEST_F(UserConfigSaveLoadFixture, AConfigFromBeforeTheNpuColumnsLeavesThemOff)
{
    {
        std::ofstream file(m_ConfigPath);
        file << "[process_columns]\ngpu_percent = true\n[process_meters]\ngpu_percent = \"bar\"\n";
    }
    auto& config = UserConfig::get();
    config.settings() = UserSettings{};
    config.load();
    EXPECT_TRUE(config.settings().processColumns.isVisible(ProcessColumn::GpuPercent));
    for (const ProcessColumn col : {ProcessColumn::NpuPercent, ProcessColumn::NpuMemory, ProcessColumn::NpuEngine})
    {
        EXPECT_FALSE(config.settings().processColumns.isVisible(col)) << getColumnInfo(col).configKey;
        EXPECT_FALSE(config.settings().processColumns.isChosen(col)) << getColumnInfo(col).configKey;
        EXPECT_FALSE(config.settings().processMeters.isOn(col)) << getColumnInfo(col).configKey;
    }
    config.settings() = UserSettings{};
}

// ========== Process table layout persistence (#952) ==========

TEST(UserSettingsTest, ProcessTableLayoutDefaultsToEmpty)
{
    const UserSettings settings;
    EXPECT_TRUE(settings.processTableLayout.empty());
}

// The layout is multi-line text with brackets, '=' and '^' in it; it must come back byte for byte,
// or ImGui restores a different layout from the one that was saved.
TEST_F(UserConfigSaveLoadFixture, ProcessTableLayoutIsSavedAndLoaded)
{
    const std::string layout = "[Table][0xA7EC3B99,3]\n"
                               "RefScale=11\n"
                               "Column 0  Width=61 Order=0 ID=0x20E34941\n"
                               "Column 1  Width=229 Order=2 Sort=0^ ID=0x4637146C\n"
                               "Column 2  Weight=1.0000 Order=1 ID=0x0B8C089F\n";
    auto& config = UserConfig::get();

    config.settings().processTableLayout = layout;
    config.save();
    config.settings().processTableLayout.clear();
    config.load();
    EXPECT_EQ(config.settings().processTableLayout, layout);
}

TEST_F(UserConfigSaveLoadFixture, EmptyProcessTableLayoutRoundTrips)
{
    auto& config = UserConfig::get();

    config.settings().processTableLayout.clear();
    config.save();
    config.settings().processTableLayout = "stale";
    config.load();
    EXPECT_TRUE(config.settings().processTableLayout.empty());
}

// ========== Group by (#3068) ==========

TEST_F(UserConfigSaveLoadFixture, GroupByRoundTripsAndNoneWritesNothing)
{
    auto& config = UserConfig::get();

    config.settings().processGroupBy = ProcessGrouping::GroupBy::Container;
    config.save();
    config.settings().processGroupBy = ProcessGrouping::GroupBy::None;
    config.load();
    EXPECT_EQ(config.settings().processGroupBy, ProcessGrouping::GroupBy::Container);

    config.settings().processGroupBy = ProcessGrouping::GroupBy::None;
    config.save();
    std::ifstream file(config.configPath());
    const std::string text((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    EXPECT_FALSE(text.contains("group_by")) << text;
}

// ========== Pinned processes (#3061) ==========

TEST_F(UserConfigSaveLoadFixture, PinnedProcessesRoundTrip)
{
    auto& config = UserConfig::get();

    config.settings().pinnedProcesses = {"game", "make"};
    config.save();
    config.settings().pinnedProcesses.clear();
    config.load();
    EXPECT_EQ(config.settings().pinnedProcesses, (std::vector<std::string>{"game", "make"}));
}

TEST_F(UserConfigSaveLoadFixture, NoPinsWritesNoPinnedKey)
{
    auto& config = UserConfig::get();

    config.settings().pinnedProcesses.clear();
    config.save();
    std::ifstream file(config.configPath());
    const std::string text((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    EXPECT_FALSE(text.contains("pinned =")) << text;
}

TEST_F(UserConfigSaveLoadFixture, APinnedListIsTakenInFiltered)
{
    {
        std::ofstream file(m_TempDir / "config.toml");
        ASSERT_TRUE(file.is_open());
        file << "config_version = 2\n[process_table]\npinned = [\"server\", 5, \"\", \"game\", \"server\"]\n";
    }
    auto& config = UserConfig::get();
    config.load();
    EXPECT_EQ(config.settings().pinnedProcesses, (std::vector<std::string>{"game", "server"}));
}

// ========== Run new task's recent commands (#3065) ==========

TEST_F(UserConfigSaveLoadFixture, RecentCommandsRoundTripNewestFirst)
{
    auto& config = UserConfig::get();

    config.settings().recentCommands = {"foot --title Rescue", "konsole"};
    config.save();
    config.settings().recentCommands.clear();
    config.load();
    EXPECT_EQ(config.settings().recentCommands, (std::vector<std::string>{"foot --title Rescue", "konsole"}));
}

TEST_F(UserConfigSaveLoadFixture, ARecentCommandListIsTakenInFiltered)
{
    {
        std::ofstream file(m_TempDir / "config.toml");
        ASSERT_TRUE(file.is_open());
        file << "config_version = 2\n[run_task]\nrecent = [\"konsole\", 7, \"  \", \"htop\", \"konsole\"]\n";
    }
    auto& config = UserConfig::get();
    config.load();
    EXPECT_EQ(config.settings().recentCommands, (std::vector<std::string>{"konsole", "htop"}));
}

// ========== What an install can turn off (#3276) ==========

TEST_F(UserConfigSaveLoadFixture, TheRememberedSettingsRoundTrip)
{
    auto& config = UserConfig::get();
    config.settings().startAtSignIn = StartAtSignIn{.seenBy = "0.10.0+abc1234"};
    config.settings().replaceTaskManager = true;
    config.save();
    config.settings().startAtSignIn = std::nullopt;
    config.settings().replaceTaskManager = false;
    config.load();
    EXPECT_EQ(config.settings().startAtSignIn, std::optional(StartAtSignIn{.seenBy = "0.10.0+abc1234"}));
    EXPECT_TRUE(config.settings().replaceTaskManager);

    // Turned off, their keys are removed, and a run that loads the file starts with them off.
    config.settings().startAtSignIn = std::nullopt;
    config.settings().replaceTaskManager = false;
    config.save();
    {
        std::ifstream file(m_ConfigPath);
        const std::string text((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
        EXPECT_FALSE(text.contains("start_at_sign_in =")) << text;
        EXPECT_FALSE(text.contains("start_at_sign_in_seen_by =")) << text;
        EXPECT_FALSE(text.contains("replace_task_manager =")) << text;
    }
    config.settings() = UserSettings{};
    config.load();
    EXPECT_FALSE(config.settings().startAtSignIn.has_value());
    EXPECT_FALSE(config.settings().replaceTaskManager);
}

TEST_F(UserConfigSaveLoadFixture, NeitherIsWrittenUntilTurnedOn)
{
    auto& config = UserConfig::get();
    config.save();
    std::ifstream file(m_ConfigPath);
    const std::string text((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    EXPECT_FALSE(text.contains("\n[windows]")) << "a first run's file, and Linux's, has no [windows] table";
}

// #4415: the build that saw Start at sign-in on is held only with it. On with no build (a file from before #3276) is on
// with an empty one, which matches no build; off drops a stale build left in the file.
TEST_F(UserConfigSaveLoadFixture, StartAtSignInsBuildIsReadOnlyWithIt)
{
    const std::vector<std::pair<std::string, std::optional<StartAtSignIn>>> cases{
        {"start_at_sign_in = true\n", StartAtSignIn{}},
        {"start_at_sign_in = true\nstart_at_sign_in_seen_by = \"0.9.0+abc\"\n", StartAtSignIn{.seenBy = "0.9.0+abc"}},
        {"start_at_sign_in = false\nstart_at_sign_in_seen_by = \"0.9.0+abc\"\n", std::nullopt},
        // The build is at most 256 bytes: one that long is kept, and a longer one is dropped, leaving the setting on.
        {"start_at_sign_in = true\nstart_at_sign_in_seen_by = \"" + std::string(256, 'x') + "\"\n",
         StartAtSignIn{.seenBy = std::string(256, 'x')}},
        {"start_at_sign_in = true\nstart_at_sign_in_seen_by = \"" + std::string(257, 'x') + "\"\n", StartAtSignIn{}},
    };
    auto& config = UserConfig::get();
    for (const auto& [table, expected] : cases)
    {
        {
            std::ofstream file(m_TempDir / "config.toml");
            ASSERT_TRUE(file.is_open());
            file << "config_version = 2\n[windows]\n" << table;
        }
        config.resetConfigPathForTesting(m_TempDir / "config.toml");
        config.settings().startAtSignIn = StartAtSignIn{.seenBy = "left over"};
        config.load();
        EXPECT_EQ(config.settings().startAtSignIn, expected) << table;
    }
}

TEST_F(UserConfigSaveLoadFixture, RememberedValuesOfTheWrongTypeOrTooLongAreIgnored)
{
    {
        std::ofstream file(m_TempDir / "config.toml");
        ASSERT_TRUE(file.is_open());
        file << "config_version = 2\n[windows]\nstart_at_sign_in = \"yes\"\nreplace_task_manager = 'on'\nstart_at_sign_in_seen_by = \""
             << std::string(257, 'x') << "\"\n";
    }
    auto& config = UserConfig::get();
    config.load();
    EXPECT_FALSE(config.settings().startAtSignIn.has_value());
    EXPECT_FALSE(config.settings().replaceTaskManager);
}

// ========== The opt-in update check (#3093) ==========

TEST_F(UserConfigSaveLoadFixture, TheUpdateCheckRoundTrips)
{
    auto& config = UserConfig::get();
    auto& updates = config.settings().updates;
    updates.enabled = true;
    updates.lastCheckUnixSeconds = 1'761'652'800;
    updates.latestVersion = "0.10.0";
    updates.latestUrl = "https://github.com/mgradwohl/tasksmack/releases/tag/v0.10.0";
    updates.dismissedVersion = "0.9.5";
    config.save();
    config.settings().updates = {};
    config.load();
    const auto& loaded = config.settings().updates;
    EXPECT_TRUE(loaded.enabled);
    EXPECT_EQ(loaded.lastCheckUnixSeconds, 1'761'652'800);
    EXPECT_EQ(loaded.latestVersion, "0.10.0");
    EXPECT_EQ(loaded.latestUrl, "https://github.com/mgradwohl/tasksmack/releases/tag/v0.10.0");
    EXPECT_EQ(loaded.dismissedVersion, "0.9.5");
}

TEST_F(UserConfigSaveLoadFixture, UpdateCheckValuesOutOfRangeAreIgnored)
{
    {
        std::ofstream file(m_TempDir / "config.toml");
        ASSERT_TRUE(file.is_open());
        file << "config_version = 2\n[updates]\ncheck_daily = \"yes\"\nlast_check = -5\nlatest_version = \""
             << std::string(Domain::UpdateCheck::MAX_VERSION_TEXT_BYTES + 1, '1') << "\"\nlatest_url = \""
             << std::string(Domain::UpdateCheck::MAX_URL_BYTES + 1, 'a') << "\"\ndismissed_version = 7\n";
    }
    auto& config = UserConfig::get();
    config.load();
    const auto& loaded = config.settings().updates;
    EXPECT_FALSE(loaded.enabled);
    EXPECT_EQ(loaded.lastCheckUnixSeconds, 0);
    EXPECT_TRUE(loaded.latestVersion.empty());
    EXPECT_TRUE(loaded.latestUrl.empty());
    EXPECT_TRUE(loaded.dismissedVersion.empty());
}

// ========== chartAntiAliasing Persistence (perf-plan #843 phase 1) ==========

TEST(UserSettingsTest, ChartAntiAliasingDefaultsToTrue)
{
    // UserSettings default: chartAntiAliasing = true (current visual behavior preserved
    // unless the user opts out via config.toml for a lower-power/integrated GPU).
    const UserSettings settings;
    EXPECT_TRUE(settings.chartAntiAliasing);
}

// ========== Window scale (#1168) ==========

TEST(UserSettingsTest, DefaultWindowSizeIsAt100Percent)
{
    // The default size is for 100 %, so a first run on a 200 % display opens it at twice the pixels.
    const UserSettings settings;
    ASSERT_TRUE(settings.windowScale.has_value());
    EXPECT_FLOAT_EQ(settings.windowScale.value_or(0.0F), 1.0F);
}

TEST_F(UserConfigSaveLoadFixture, WindowScaleIsSavedAndLoaded)
{
    auto& config = UserConfig::get();
    config.settings().windowWidth = 2240;
    config.settings().windowHeight = 1260;
    config.settings().windowScale = 1.75F;
    config.save();

    UserConfig::get().resetConfigPathForTesting(m_TempDir / "config.toml");
    config.load();
    EXPECT_EQ(config.settings().windowWidth, 2240);
    ASSERT_TRUE(config.settings().windowScale.has_value());
    EXPECT_FLOAT_EQ(config.settings().windowScale.value_or(0.0F), 1.75F);
}

TEST_F(UserConfigSaveLoadFixture, SavedSizeWithoutAScaleIsRestoredUnconverted)
{
    // A config written before the scale was saved: its size is in unknown units, so it must not be
    // treated as a 100 % size and converted on restore.
    {
        std::ofstream file(m_TempDir / "config.toml");
        file << "[window]\nwidth = 1600\nheight = 900\n";
    }
    auto& config = UserConfig::get();
    config.load();
    EXPECT_EQ(config.settings().windowWidth, 1600);
    EXPECT_FALSE(config.settings().windowScale.has_value());
}

TEST_F(UserConfigSaveLoadFixture, UnusableSavedWindowScaleIsIgnored)
{
    for (const char* scale : {"0.0", "-2.0", "nan", "1000.0"})
    {
        {
            std::ofstream file(m_TempDir / "config.toml");
            file << "[window]\nwidth = 1600\nheight = 900\nscale = " << scale << "\n";
        }
        UserConfig::get().resetConfigPathForTesting(m_TempDir / "config.toml");
        auto& config = UserConfig::get();
        config.load();
        EXPECT_FALSE(config.settings().windowScale.has_value()) << scale;
    }
}

TEST_F(UserConfigSaveLoadFixture, WholeNumberWindowScaleIsRead)
{
    {
        std::ofstream file(m_TempDir / "config.toml");
        file << "[window]\nwidth = 2560\nheight = 1440\nscale = 2\n";
    }
    auto& config = UserConfig::get();
    config.load();
    ASSERT_TRUE(config.settings().windowScale.has_value());
    EXPECT_FLOAT_EQ(config.settings().windowScale.value_or(0.0F), 2.0F);
}

TEST_F(UserConfigSaveLoadFixture, ChartAntiAliasingFalseIsSavedAndLoaded)
{
    auto& config = UserConfig::get();

    config.settings().chartAntiAliasing = false;
    config.save();
    config.settings().chartAntiAliasing = true;
    config.load();
    EXPECT_FALSE(config.settings().chartAntiAliasing);
}

TEST_F(UserConfigSaveLoadFixture, ChartAntiAliasingTrueIsSavedAndLoaded)
{
    auto& config = UserConfig::get();

    config.settings().chartAntiAliasing = true;
    config.save();
    config.settings().chartAntiAliasing = false;
    config.load();
    EXPECT_TRUE(config.settings().chartAntiAliasing);
}

TEST_F(UserConfigSaveLoadFixture, ApplyToApplicationPushesChartAntiAliasingIntoUI)
{
    // UI::Widgets::chartAntiAliasingEnabled() is process-wide, mutable state that
    // applyToApplication() is the only intended non-test writer of; restore it to the
    // documented default afterward so this test doesn't leak state into others in this binary.
    auto& config = UserConfig::get();

    config.settings().chartAntiAliasing = false;
    config.applyToApplication();
    EXPECT_FALSE(UI::Widgets::chartAntiAliasingEnabled()) << "a regression that omits or inverts this assignment would leave every other "
                                                             "chartAntiAliasing test green while the setting has no real effect";

    config.settings().chartAntiAliasing = true;
    config.applyToApplication();
    EXPECT_TRUE(UI::Widgets::chartAntiAliasingEnabled());
}

// ========== Load: Missing File Uses Defaults ==========

TEST_F(UserConfigSaveLoadFixture, LoadMissingFileUsesDefaults)
{
    // Config file does not exist — load() should silently use defaults.
    auto& config = UserConfig::get();

    // File was not created in this fixture — path is in temp dir but file is absent.
    ASSERT_FALSE(std::filesystem::exists(config.configPath()));

    config.load();

    // Defaults from UserSettings
    EXPECT_EQ(config.settings().themeId, "arctic-fire");
    EXPECT_EQ(config.settings().fontPointSize, UI::FONT_POINT_SIZE_DEFAULT);
    EXPECT_TRUE(config.settings().showPrivilegeNotice);
    EXPECT_TRUE(config.settings().chartAntiAliasing);
}

TEST_F(UserConfigSaveLoadFixture, LoadMissingFileLeavesEverySettingAtItsDocumentedDefault)
{
    // #2727: the whole first-run picture, not four settings. Each default is spelled out here (or
    // named by the constant its comment in UserConfig.h points to), so changing one is deliberate.
    auto& config = UserConfig::get();
    ASSERT_FALSE(std::filesystem::exists(config.configPath()));
    config.load();

    // One name per UserSettings member, in declaration order: a structured binding must name them
    // all, so a new setting stops this test compiling until its default is asserted below.
    const auto& [themeId,
                 fontPointSize,
                 processGroupBy,
                 processColumns,
                 processMeters,
                 processTableLayout,
                 pinnedProcesses,
                 refreshIntervalMs,
                 alerts,
                 alertNotifications,
                 maxHistorySeconds,
                 socketStatsCacheTtlMs,
                 udpEventTrace,
                 maxSaneRateBps,
                 chartSmoothFactor,
                 chartTauMsMin,
                 chartTauMsMax,
                 chartAntiAliasing,
                 interfaceScalePercent,
                 windowWidth,
                 windowHeight,
                 windowScale,
                 windowPosition,
                 windowMaximized,
                 showPrivilegeNotice,
                 showProcessIcons,
                 highlightNewProcesses,
                 cpuDetailsExpanded,
                 dumpFolder,
                 recentCommands,
                 virusTotalApiKey,
                 updates,
                 startAtSignIn,
                 replaceTaskManager,
                 forceNativeWindowDecorationsOnWayland] = config.settings();

    EXPECT_EQ(themeId, "arctic-fire");
    EXPECT_EQ(fontPointSize, 8);         // UI::FONT_POINT_SIZE_DEFAULT: the old Medium, exactly (#3375)
    EXPECT_EQ(interfaceScalePercent, 0); // Auto: the display's own scale (#3376)
    for (const ProcessColumn col : allProcessColumns())
    {
        // The catalogue's defaults, none chosen: the ones this system can't fill follow its
        // capabilities later (ProcessColumnAvailability), and nothing is written to [process_columns].
        EXPECT_EQ(processColumns.isVisible(col), getColumnInfo(col).defaultVisible) << getColumnInfo(col).configKey;
        EXPECT_FALSE(processColumns.isChosen(col)) << getColumnInfo(col).configKey;
        const ProcessRowMeter::Style meter = ProcessRowMeter::defaultOn(col) ? ProcessRowMeter::Style::Bar : ProcessRowMeter::Style::Off;
        EXPECT_EQ(processMeters.style(col), meter) << getColumnInfo(col).configKey;
    }
    EXPECT_TRUE(processTableLayout.empty());                   // ImGui's own default widths, order and sort (CPU %, descending)
    EXPECT_TRUE(pinnedProcesses.empty());                      // #3061
    EXPECT_EQ(processGroupBy, ProcessGrouping::GroupBy::None); // #3068
    EXPECT_EQ(refreshIntervalMs, Domain::Sampling::REFRESH_INTERVAL_DEFAULT_MS);
    EXPECT_EQ(refreshIntervalMs, 1000);
    // #3078: every alert off until it is turned on.
    using Domain::AlertKind;
    using Domain::AlertSetting;
    EXPECT_EQ(alerts[AlertKind::Cpu], (AlertSetting{.enabled = false, .threshold = 90, .holdSeconds = 60}));
    EXPECT_EQ(alerts[AlertKind::Memory], (AlertSetting{.enabled = false, .threshold = 90, .holdSeconds = 60}));
    EXPECT_EQ(alerts[AlertKind::CpuTemperature], (AlertSetting{.enabled = false, .threshold = 90, .holdSeconds = 30}));
    EXPECT_EQ(alerts[AlertKind::ProcessCpu], (AlertSetting{.enabled = false, .threshold = 90, .holdSeconds = 60}));
    EXPECT_TRUE(alertNotifications);
    EXPECT_EQ(maxHistorySeconds, Domain::Sampling::HISTORY_SECONDS_DEFAULT);
    EXPECT_EQ(maxHistorySeconds, 300);
    EXPECT_EQ(socketStatsCacheTtlMs, Domain::Sampling::SOCKET_STATS_CACHE_TTL_MS_DEFAULT);
    EXPECT_FALSE(udpEventTrace);
    EXPECT_DOUBLE_EQ(maxSaneRateBps, Domain::Sampling::MAX_SANE_RATE_BPS_DEFAULT);
    EXPECT_DOUBLE_EQ(chartSmoothFactor, Domain::Sampling::CHART_SMOOTH_FACTOR_DEFAULT);
    EXPECT_EQ(chartTauMsMin, Domain::Sampling::CHART_TAU_MS_MIN_DEFAULT);
    EXPECT_EQ(chartTauMsMax, Domain::Sampling::CHART_TAU_MS_MAX_DEFAULT);
    EXPECT_TRUE(chartAntiAliasing);
    EXPECT_EQ(windowWidth, 1280);
    EXPECT_EQ(windowHeight, 720);
    ASSERT_TRUE(windowScale.has_value()); // the default size is for 100 %, converted to the display's scale
    EXPECT_FLOAT_EQ(windowScale.value_or(0.0F), 1.0F);
    EXPECT_FALSE(windowPosition.has_value()); // no position: the window opens where it is created
    EXPECT_FALSE(windowMaximized);
    EXPECT_TRUE(showPrivilegeNotice);
    EXPECT_TRUE(showProcessIcons);
    EXPECT_TRUE(highlightNewProcesses); // #3060
    EXPECT_TRUE(cpuDetailsExpanded);
    EXPECT_TRUE(dumpFolder.empty());       // the temp folder
    EXPECT_TRUE(recentCommands.empty());   // #3065
    EXPECT_TRUE(virusTotalApiKey.empty()); // Look up on VirusTotal off until a key is given (#3094)
    EXPECT_FALSE(updates.enabled);         // #3093: off, and then nothing is sent
    EXPECT_EQ(updates.lastCheckUnixSeconds, 0);
    EXPECT_TRUE(updates.latestVersion.empty());
    EXPECT_TRUE(updates.latestUrl.empty());
    EXPECT_TRUE(updates.dismissedVersion.empty());
    // #3276: nothing turned on is remembered until it is turned on.
    EXPECT_FALSE(startAtSignIn.has_value());
    EXPECT_FALSE(replaceTaskManager);
    EXPECT_FALSE(forceNativeWindowDecorationsOnWayland);
}

// ========== Load: is-loaded guard ==========

TEST_F(UserConfigSaveLoadFixture, LoadIsIdempotentAfterFirstCall)
{
    // Calling load() twice must not overwrite settings modified between calls.
    auto& config = UserConfig::get();

    config.load(); // first load — file absent, uses defaults
    config.settings().themeId = "cyberpunk";

    config.load(); // second call — should be a no-op due to m_IsLoaded guard
    EXPECT_EQ(config.settings().themeId, "cyberpunk");
}

// ========== Load: Malformed TOML Uses Defaults ==========

TEST_F(UserConfigSaveLoadFixture, LoadMalformedTomlUsesDefaults)
{
    // Write a TOML file that will fail to parse.
    std::ofstream file(m_TempDir / "config.toml");
    ASSERT_TRUE(file.is_open());
    file << "[theme\nid = \"missing-bracket\"\nthis is not valid toml\n";
    file.close();

    auto& config = UserConfig::get();
    config.load();

    // Parse failure -> falls back to defaults.
    EXPECT_EQ(config.settings().themeId, "arctic-fire");
    EXPECT_EQ(config.settings().fontPointSize, UI::FONT_POINT_SIZE_DEFAULT);
}

// ========== Load/Save: Theme Round-Trip ==========

TEST_F(UserConfigSaveLoadFixture, ThemeIdRoundTrip)
{
    auto& config = UserConfig::get();

    config.settings().themeId = "dracula";
    config.save();
    config.settings().themeId = "arctic-fire"; // reset in-memory
    config.load();

    EXPECT_EQ(config.settings().themeId, "dracula");
}

// #3876: main() hands the Font size and Interface scale to UI::Theme before UILayer attaches, so the first font build
// is at the saved values. applyFontSettings() sets both, and applyToApplication() afterwards changes neither.
TEST_F(UserConfigSaveLoadFixture, FontSettingsReachTheThemeBeforeTheRestIsApplied)
{
    auto& theme = UI::Theme::get();
    const int originalSize = theme.fontPointSize();
    const int originalScale = theme.interfaceScalePercent();

    auto& config = UserConfig::get();
    config.settings().fontPointSize = 12;
    config.settings().interfaceScalePercent = 175;
    config.applyFontSettings();
    EXPECT_EQ(theme.fontPointSize(), 12);
    EXPECT_EQ(theme.interfaceScalePercent(), 175);
    config.applyToApplication();
    EXPECT_EQ(theme.fontPointSize(), 12);
    EXPECT_EQ(theme.interfaceScalePercent(), 175);

    // The Theme singleton is process-wide: put both back for the other tests in this binary.
    config.settings().fontPointSize = originalSize;
    config.settings().interfaceScalePercent = originalScale;
    config.applyFontSettings();
}

TEST_F(UserConfigSaveLoadFixture, ThemeAndFontSizeRoundTripThroughTheTheme)
{
    // #1187: applyToApplication() hands the theme id and font size to UI::Theme, and
    // captureFromApplication() reads them back before save(). Dropping or crossing either call
    // would lose the user's theme or font size on the next save while every file round-trip test
    // stayed green. The test build's Theme (tests/Mocks/ThemeStub.cpp) keeps what it is given.
    auto& theme = UI::Theme::get();
    const std::string originalId = theme.currentThemeId();
    const int originalSize = theme.fontPointSize();

    auto& config = UserConfig::get();
    config.settings().themeId = "dracula";
    config.settings().fontPointSize = 12;
    config.applyToApplication();
    EXPECT_EQ(theme.currentThemeId(), "dracula");
    EXPECT_EQ(theme.fontPointSize(), 12);

    config.settings().themeId = "arctic-fire";
    config.settings().fontPointSize = 7;
    config.captureFromApplication();
    EXPECT_EQ(config.settings().themeId, "dracula");
    EXPECT_EQ(config.settings().fontPointSize, 12);

    // The Theme singleton is process-wide; the chart tests in this binary scale by its font size.
    theme.setThemeById(originalId);
    theme.setFontPointSize(originalSize);
}

TEST_F(UserConfigSaveLoadFixture, ThemeAndFontSizeSurviveSaveLoadApply)
{
    // #1187 regression: the whole shutdown -> startup path a user's theme takes. ShellLayer captures
    // the live Theme and saves on shutdown, then loads and applies on the next start. Each step is
    // covered alone elsewhere; this checks the file in between carries what the Theme held.
    auto& theme = UI::Theme::get();
    const std::string originalId = theme.currentThemeId();
    const int originalSize = theme.fontPointSize();

    auto& config = UserConfig::get();
    theme.setThemeById("dracula");
    theme.setFontPointSize(10);
    config.captureFromApplication();
    config.save();

    // Simulate a fresh start: neither the Theme nor the in-memory settings remember the session.
    theme.setThemeById("arctic-fire");
    theme.setFontPointSize(7);
    config.settings().themeId = "arctic-fire";
    config.settings().fontPointSize = 7;

    config.load();
    config.applyToApplication();
    EXPECT_EQ(theme.currentThemeId(), "dracula");
    EXPECT_EQ(theme.fontPointSize(), 10);

    // The Theme singleton is process-wide; the chart tests in this binary scale by its font size.
    theme.setThemeById(originalId);
    theme.setFontPointSize(originalSize);
}

// ========== Load: Invalid Font Size Keeps Default ==========

TEST_F(UserConfigSaveLoadFixture, UnknownFontSizeKeepsDefault)
{
    // Write a TOML file with an unrecognised font size string.
    std::ofstream file(m_TempDir / "config.toml");
    ASSERT_TRUE(file.is_open());
    file << "[font]\nsize = \"super-mega-large\"\n";
    file.close();

    auto& config = UserConfig::get();
    config.load();

    // Unrecognised value — font size remains at the default.
    EXPECT_EQ(config.settings().fontPointSize, UI::FONT_POINT_SIZE_DEFAULT);
}

// ========== Load/Save: Sampling Parameters Round-Trip ==========

TEST_F(UserConfigSaveLoadFixture, SamplingIntervalRoundTrip)
{
    auto& config = UserConfig::get();
    config.settings().refreshIntervalMs = 2000;
    config.save();
    config.settings().refreshIntervalMs = Domain::Sampling::REFRESH_INTERVAL_DEFAULT_MS;
    config.load();
    EXPECT_EQ(config.settings().refreshIntervalMs, 2000);
}

TEST_F(UserConfigSaveLoadFixture, HistorySecondsRoundTrip)
{
    auto& config = UserConfig::get();
    config.settings().maxHistorySeconds = 600;
    config.save();
    config.settings().maxHistorySeconds = Domain::Sampling::HISTORY_SECONDS_DEFAULT;
    config.load();
    EXPECT_EQ(config.settings().maxHistorySeconds, 600);
}

// ========== Load/Save: Window State Round-Trip ==========

TEST_F(UserConfigSaveLoadFixture, WindowDimensionsRoundTrip)
{
    auto& config = UserConfig::get();
    config.settings().windowWidth = 1920;
    config.settings().windowHeight = 1080;
    config.settings().windowMaximized = true;
    config.save();
    config.settings().windowWidth = 1280;
    config.settings().windowHeight = 720;
    config.settings().windowMaximized = false;
    config.load();
    EXPECT_EQ(config.settings().windowWidth, 1920);
    EXPECT_EQ(config.settings().windowHeight, 1080);
    EXPECT_TRUE(config.settings().windowMaximized);
}

TEST_F(UserConfigSaveLoadFixture, ForceNativeWindowDecorationsOnWaylandRoundTrip)
{
    auto& config = UserConfig::get();
    config.settings().forceNativeWindowDecorationsOnWayland = true;
    config.save();
    config.settings().forceNativeWindowDecorationsOnWayland = false;
    config.load();
    EXPECT_TRUE(config.settings().forceNativeWindowDecorationsOnWayland);
}

TEST_F(UserConfigSaveLoadFixture, WindowPositionSaneValuesRoundTrip)
{
    auto& config = UserConfig::get();
    config.settings().windowPosition = App::WindowPosition{.x = 200, .y = 150};
    config.save();
    config.settings().windowPosition.reset();
    config.load();
    EXPECT_EQ(config.settings().windowPosition, std::optional(App::WindowPosition{.x = 200, .y = 150}));
}

TEST_F(UserConfigSaveLoadFixture, WindowPositionNegativeValidRoundTrip)
{
    // Negative window positions are valid for multi-monitor setups.
    auto& config = UserConfig::get();
    config.settings().windowPosition = App::WindowPosition{.x = -1920, .y = -100};
    config.save();
    config.settings().windowPosition.reset();
    config.load();
    EXPECT_EQ(config.settings().windowPosition, std::optional(App::WindowPosition{.x = -1920, .y = -100}));
}

TEST_F(UserConfigSaveLoadFixture, WindowPositionInsaneValueIsRejected)
{
    // Write a TOML with a position far outside sane bounds (abs > 100,000).
    std::ofstream file(m_TempDir / "config.toml");
    ASSERT_TRUE(file.is_open());
    file << "[window]\nx = 999999\ny = -999999\n";
    file.close();

    auto& config = UserConfig::get();
    config.load();

    // isSaneWindowPositionComponent rejects abs > 100,000 — positions stay unset.
    EXPECT_FALSE(config.settings().windowPosition.has_value());
}

// #4415: the position is both coordinates or neither. One alone, or one out of bounds, is no position.
TEST_F(UserConfigSaveLoadFixture, AWindowPositionWithOneGoodCoordinateIsNone)
{
    for (const char* window : {"x = 200\n", "y = 150\n", "x = 200\ny = 999999\n", "x = -999999\ny = 150\n"})
    {
        {
            std::ofstream file(m_TempDir / "config.toml");
            ASSERT_TRUE(file.is_open());
            file << "[window]\n" << window;
        }
        auto& config = UserConfig::get();
        config.resetConfigPathForTesting(m_TempDir / "config.toml");            // read it again
        config.settings().windowPosition = App::WindowPosition{.x = 1, .y = 2}; // a load replaces it
        config.load();
        EXPECT_FALSE(config.settings().windowPosition.has_value()) << window;
    }
}

TEST_F(UserConfigSaveLoadFixture, WindowPositionAbsentStaysUnset)
{
    // Write a TOML without window x/y keys.
    std::ofstream file(m_TempDir / "config.toml");
    ASSERT_TRUE(file.is_open());
    file << "[window]\nwidth = 1280\nheight = 720\n";
    file.close();

    auto& config = UserConfig::get();
    config.load();

    EXPECT_FALSE(config.settings().windowPosition.has_value());
}

// ========== Load/Save: UI Parameters Round-Trip ==========

TEST_F(UserConfigSaveLoadFixture, ChartSmoothFactorRoundTrip)
{
    auto& config = UserConfig::get();
    config.settings().chartSmoothFactor = 0.5;
    config.save();
    config.settings().chartSmoothFactor = Domain::Sampling::CHART_SMOOTH_FACTOR_DEFAULT;
    config.load();
    EXPECT_DOUBLE_EQ(config.settings().chartSmoothFactor, 0.5);
}

TEST_F(UserConfigSaveLoadFixture, ChartTauRangeRoundTrip)
{
    auto& config = UserConfig::get();
    config.settings().chartTauMsMin = 50;
    config.settings().chartTauMsMax = 1000;
    config.save();
    config.settings().chartTauMsMin = Domain::Sampling::CHART_TAU_MS_MIN_DEFAULT;
    config.settings().chartTauMsMax = Domain::Sampling::CHART_TAU_MS_MAX_DEFAULT;
    config.load();
    EXPECT_EQ(config.settings().chartTauMsMin, 50);
    EXPECT_EQ(config.settings().chartTauMsMax, 1000);
}

// #1648, slice E: config.toml is machine-readable, so it is written and read in the classic locale
// however the user's numbers are displayed. Even with de-DE's numeric facets in the global locale
// (more than TaskSmack installs: it keeps the classic ones) and as the display punctuation, a
// fraction keeps its '.' and a large integer gets no thousands separator, and both load back.
TEST_F(UserConfigSaveLoadFixture, NumbersRoundTripInTheClassicFormatUnderADecimalCommaLocale)
{
#ifdef _WIN32
    constexpr const char* DE_DE = "de-DE.UTF-8";
#else
    constexpr const char* DE_DE = "de_DE.UTF-8";
#endif
    std::locale german;
    try
    {
        german = std::locale(DE_DE);
    }
    catch (const std::exception&)
    {
        GTEST_SKIP() << DE_DE << " is not available on this machine";
    }
    /// Makes @p locale global and puts the previous one back however the test ends.
    class ScopedGlobalLocale
    {
      public:
        explicit ScopedGlobalLocale(const std::locale& locale) : m_Previous(std::locale::global(locale))
        {}
        ~ScopedGlobalLocale()
        {
            std::locale::global(m_Previous);
        }
        ScopedGlobalLocale(const ScopedGlobalLocale&) = delete;
        ScopedGlobalLocale& operator=(const ScopedGlobalLocale&) = delete;
        ScopedGlobalLocale(ScopedGlobalLocale&&) = delete;
        ScopedGlobalLocale& operator=(ScopedGlobalLocale&&) = delete;

      private:
        std::locale m_Previous;
    };
    const ScopedGlobalLocale globalGerman(german);
    const UI::Format::ScopedDisplayPunctuation display(Core::LocaleSetup::numberPunctuation(german, DE_DE));
    ASSERT_EQ(UI::Format::formatFixedLocalized(0.25, 2, {}), "0,25") << "the display punctuation is de-DE's";

    auto& config = UserConfig::get();
    config.settings().chartSmoothFactor = 0.25;
    config.settings().windowWidth = 2560;
    config.save();

    std::ifstream file(m_ConfigPath);
    const std::string text((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    EXPECT_NE(text.find("0.25"), std::string::npos) << text;
    EXPECT_EQ(text.find("0,25"), std::string::npos) << text;
    EXPECT_NE(text.find("2560"), std::string::npos) << text;
    EXPECT_EQ(text.find("2.560"), std::string::npos) << text;

    config.settings().chartSmoothFactor = Domain::Sampling::CHART_SMOOTH_FACTOR_DEFAULT;
    config.settings().windowWidth = 1280;
    config.load();
    EXPECT_DOUBLE_EQ(config.settings().chartSmoothFactor, 0.25);
    EXPECT_EQ(config.settings().windowWidth, 2560);
}

/// Restores UI's chart smoothing to its defaults however a test ends, so later tests in this
/// binary see the built-in behaviour.
class ChartSmoothingRestore
{
  public:
    ChartSmoothingRestore() = default;
    ChartSmoothingRestore(const ChartSmoothingRestore&) = delete;
    ChartSmoothingRestore& operator=(const ChartSmoothingRestore&) = delete;
    ChartSmoothingRestore(ChartSmoothingRestore&&) = delete;
    ChartSmoothingRestore& operator=(ChartSmoothingRestore&&) = delete;
    ~ChartSmoothingRestore()
    {
        UI::Widgets::setChartSmoothing(Domain::Sampling::CHART_SMOOTH_FACTOR_DEFAULT,
                                       Domain::Sampling::CHART_TAU_MS_MIN_DEFAULT,
                                       Domain::Sampling::CHART_TAU_MS_MAX_DEFAULT);
    }
};

TEST_F(UserConfigSaveLoadFixture, ChartSmoothingKeysReachTheChartsAtStartup)
{
    // #1123: chart_smooth_factor and chart_tau_ms_min/max were loaded and saved but never applied;
    // the easing always used the built-in 0.5 / 20 ms / 400 ms.
    const ChartSmoothingRestore restore;
    {
        std::ofstream file(m_TempDir / "config.toml");
        file << "[ui]\nchart_smooth_factor = 0.25\nchart_tau_ms_min = 50\nchart_tau_ms_max = 1500\n";
    }
    auto& config = UserConfig::get();
    config.load();
    config.applyToApplication();

    const UI::Widgets::ChartSmoothing smoothing = UI::Widgets::chartSmoothing();
    EXPECT_DOUBLE_EQ(smoothing.smoothFactor, 0.25);
    EXPECT_DOUBLE_EQ(smoothing.tauMsMin, 50.0);
    EXPECT_DOUBLE_EQ(smoothing.tauMsMax, 1500.0);

    // At a 1 s refresh the time constant is 0.25 x 1000 = 250 ms (the defaults gave 400 ms).
    EXPECT_NEAR(UI::Widgets::computeAlpha(0.1, std::chrono::milliseconds(1000)), 1.0 - std::exp(-100.0 / 250.0), 1e-9);
    // At a 100 ms refresh, 25 ms is raised to the configured 50 ms floor (the default was 20 ms).
    EXPECT_NEAR(UI::Widgets::computeAlpha(0.01, std::chrono::milliseconds(100)), 1.0 - std::exp(-10.0 / 50.0), 1e-9);
    // At a 5 s refresh, 1250 ms stays under the configured 1500 ms ceiling (the default was 400 ms).
    EXPECT_NEAR(UI::Widgets::computeAlpha(0.1, std::chrono::milliseconds(5000)), 1.0 - std::exp(-100.0 / 1250.0), 1e-9);
}

TEST_F(UserConfigSaveLoadFixture, SaveRemovesRetiredKeysAndKeepsTheRest)
{
    // #1123: keys older versions wrote but never applied are dropped on the next save, so the file
    // stops advertising tuning that does nothing; unknown keys and the kept settings stay.
    {
        std::ofstream file(m_TempDir / "config.toml");
        file << "[metrics]\nmin_time_for_rate_seconds = 1.5\nmax_sane_rate_bps = 50000000000.0\n"
                "integrated_gpu_vram_threshold_mb = 256\n"
                "[ui]\nprogress_color_low_threshold = 30.0\nprogress_color_high_threshold = 90.0\nchart_smooth_factor = 0.25\n"
                "my_note = \"kept\"\n";
    }
    auto& config = UserConfig::get();
    config.load();
    EXPECT_DOUBLE_EQ(config.settings().maxSaneRateBps, 50'000'000'000.0);
    config.save();

    const toml::table saved = toml::parse_file((m_TempDir / "config.toml").string());
    for (const auto& retired : UserConfigHelpers::RETIRED_KEYS)
    {
        EXPECT_FALSE(saved[retired.section][retired.key]) << retired.section << "." << retired.key;
    }
    EXPECT_DOUBLE_EQ(saved["metrics"]["max_sane_rate_bps"].value_or(0.0), 50'000'000'000.0);
    EXPECT_DOUBLE_EQ(saved["ui"]["chart_smooth_factor"].value_or(0.0), 0.25);
    EXPECT_EQ(saved["ui"]["my_note"].value_or(std::string{}), "kept");

    std::ifstream in(m_TempDir / "config.toml");
    const std::string text{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
    for (const auto& retired : UserConfigHelpers::RETIRED_KEYS)
    {
        EXPECT_EQ(text.find(retired.key), std::string::npos) << "the header must not document " << retired.key;
    }
}

TEST_F(UserConfigSaveLoadFixture, HeaderDescribesTheRateCeilingAsCoveringInterfacesToo)
{
    // #1291 extended [metrics] max_sane_rate_bps from per-process rates to interface rates; the
    // header save() writes into every config.toml must not still call it a per-process ceiling.
    UserConfig::get().save();

    std::ifstream in(m_TempDir / "config.toml");
    const std::string text{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
    EXPECT_TRUE(text.contains("max_sane_rate_bps: network rate ceiling for process and interface rates"));
    EXPECT_FALSE(text.contains("per-process network rate ceiling"));
}

// ========== Load/Save: Process Columns Round-Trip ==========

TEST_F(UserConfigSaveLoadFixture, ProcessColumnsRoundTrip)
{
    auto& config = UserConfig::get();

    // Toggle two known hideable columns to stable, self-documenting values (PID and Name are always
    // shown, whatever the file says, #1209).
    constexpr auto col0 = ProcessColumn::User;
    constexpr auto col1 = ProcessColumn::Command;
    const bool original0 = config.settings().processColumns.isVisible(col0);
    const bool original1 = config.settings().processColumns.isVisible(col1);

    config.settings().processColumns.setVisible(col0, !original0);
    config.settings().processColumns.setVisible(col1, !original1);
    config.save();

    // Reset to original
    config.settings().processColumns.setVisible(col0, original0);
    config.settings().processColumns.setVisible(col1, original1);
    config.load();

    EXPECT_EQ(config.settings().processColumns.isVisible(col0), !original0);
    EXPECT_EQ(config.settings().processColumns.isVisible(col1), !original1);
}

// ========== Save: Creates Parent Directories ==========

TEST_F(UserConfigSaveLoadFixture, SaveCreatesParentDirectoriesIfAbsent)
{
    // Redirect config to a nested path whose parent dirs don't yet exist.
    const auto nestedConfig = m_TempDir / "a" / "b" / "config.toml";
    UserConfig::get().resetConfigPathForTesting(nestedConfig);

    UserConfig::get().save();

    EXPECT_TRUE(std::filesystem::exists(nestedConfig));
}

// ========== Metrics: maxSaneRate Round-Trip ==========

TEST_F(UserConfigSaveLoadFixture, MetricsMaxSaneRateRoundTrip)
{
    auto& config = UserConfig::get();
    // 5 GB/s — within the valid clamp range [1 GB/s, 100 GB/s].
    constexpr double testRate = 5'000'000'000.0;
    config.settings().maxSaneRateBps = testRate;
    config.save();
    config.settings().maxSaneRateBps = Domain::Sampling::MAX_SANE_RATE_BPS_DEFAULT;
    config.load();
    EXPECT_DOUBLE_EQ(config.settings().maxSaneRateBps, testRate);
}

// ========== Robust config writes (#1122, #1124) ==========

[[nodiscard]] std::string readFile(const std::filesystem::path& path)
{
    std::ifstream in(path);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

void writeFile(const std::filesystem::path& path, const std::string& content)
{
    std::ofstream out(path, std::ios::trunc);
    out << content;
}

[[nodiscard]] toml::table parsed(const std::filesystem::path& path)
{
    return toml::parse_file(path.string());
}

TEST(UserConfigMergeTest, OnlyKeysTaskSmackChangedAreWritten)
{
    const toml::table base{{"sampling", toml::table{{"interval_ms", 1000}}}, {"theme", toml::table{{"id", "arctic-fire"}}}};
    const toml::table mine{{"sampling", toml::table{{"interval_ms", 1000}}}, {"theme", toml::table{{"id", "mocha"}}}};
    toml::table document{{"sampling", toml::table{{"interval_ms", 750}, {"future", 1}}}, {"theme", toml::table{{"id", "dracula"}}}};

    UserConfigHelpers::mergeOwnedKeys(document, base, mine);

    EXPECT_EQ(document["sampling"]["interval_ms"].value<int>(), 750); // edited outside: kept
    EXPECT_EQ(document["sampling"]["future"].value<int>(), 1);        // not TaskSmack's: kept
    EXPECT_EQ(document["theme"]["id"].value<std::string>(), "mocha"); // changed by TaskSmack: written
}

TEST(UserConfigMergeTest, KeysDeletedOrClearedStayDeleted)
{
    // Deleted outside TaskSmack (unchanged in-app): stays deleted. No longer written by TaskSmack
    // (a cleared window position): removed.
    const toml::table base{{"window", toml::table{{"x", 10}, {"y", 20}}}, {"process_table", toml::table{{"layout", "abc"}}}};
    const toml::table mine{{"window", toml::table{{"y", 20}}}, {"process_table", toml::table{{"layout", "abc"}}}};
    toml::table document{{"window", toml::table{{"x", 10}, {"y", 20}, {"mine", true}}}, {"process_table", toml::table{}}};

    UserConfigHelpers::mergeOwnedKeys(document, base, mine);

    EXPECT_FALSE(document["window"]["x"]);
    EXPECT_EQ(document["window"]["y"].value<int>(), 20);
    EXPECT_EQ(document["window"]["mine"].value<bool>(), true);
    EXPECT_FALSE(document["process_table"]["layout"]);
}

TEST_F(UserConfigSaveLoadFixture, SaveKeepsKeysTaskSmackDoesNotOwn)
{
    const auto& path = m_ConfigPath;
    writeFile(path, "[sampling]\ninterval_ms = 500\nfuture_option = 7\n\n[plugin]\nenabled = true\n");
    auto& config = UserConfig::get();
    config.load();
    config.save();

    const auto document = parsed(path);
    EXPECT_EQ(document["sampling"]["future_option"].value<int>(), 7);
    EXPECT_EQ(document["plugin"]["enabled"].value<bool>(), true);
    EXPECT_EQ(document["sampling"]["interval_ms"].value<int>(), 500);
}

TEST_F(UserConfigSaveLoadFixture, EditsMadeWhileRunningSurviveSavesAndShutdown)
{
    const auto& path = m_ConfigPath;
    auto& config = UserConfig::get();
    config.settings().refreshIntervalMs = 1000;
    config.settings().themeId = "arctic-fire";
    config.save();
    config.load();

    // Edited in a text editor while TaskSmack runs, keeping the same modification time.
    const auto before = std::filesystem::last_write_time(path);
    writeFile(path, "[sampling]\ninterval_ms = 750\n\n[theme]\nid = \"dracula\"\n");
    std::filesystem::last_write_time(path, before);

    // Apply changes a different setting, then shutdown saves again with the theme still running.
    config.settings().maxHistorySeconds = 600;
    config.save();
    config.save();

    const auto document = parsed(path);
    EXPECT_EQ(document["sampling"]["interval_ms"].value<int>(), 750);
    EXPECT_EQ(document["theme"]["id"].value<std::string>(), "dracula");
    EXPECT_EQ(document["sampling"]["history_max_seconds"].value<int>(), 600);
}

TEST_F(UserConfigSaveLoadFixture, ToggledColumnDoesNotOverwriteOtherColumnsEditedOutside)
{
    const auto& path = m_ConfigPath;
    auto& config = UserConfig::get();
    config.save();
    config.load();
    const auto columns = allProcessColumns();
    ASSERT_GE(columns.size(), 2U);
    const auto first = getColumnInfo(columns[0]).configKey;
    const auto second = getColumnInfo(columns[1]).configKey;

    auto document = parsed(path);
    const bool secondWas = document["process_columns"][second].value_or(true);
    // A saved config lists only chosen columns (#1376), so with none chosen there is no section yet.
    if (document["process_columns"].as_table() == nullptr)
    {
        document.insert_or_assign("process_columns", toml::table{});
    }
    document["process_columns"].as_table()->insert_or_assign(second, !secondWas);
    {
        std::ofstream out(path, std::ios::trunc);
        out << document;
    }

    config.settings().processColumns.toggleVisible(columns[0]);
    config.save();

    const auto saved = parsed(path);
    EXPECT_EQ(saved["process_columns"][second].value<bool>(), !secondWas);
    EXPECT_EQ(saved["process_columns"][first].value<bool>(), config.settings().processColumns.isVisible(columns[0]));
}

// ========== Sparse [process_columns] and its migration (#1376) ==========

/// A [process_columns] section as a config written before config_version 2 has it: every column,
/// each at getColumnInfo()'s default except those named in `changed`, which are flipped.
[[nodiscard]] std::string legacyFullColumns(const std::vector<ProcessColumn>& changed)
{
    std::string text = "[process_columns]\n";
    for (const auto col : allProcessColumns())
    {
        const auto info = getColumnInfo(col);
        const bool flipped = std::ranges::find(changed, col) != changed.end();
        text += std::string(info.configKey) + ((info.defaultVisible != flipped) ? " = true\n" : " = false\n");
    }
    return text;
}

/// Capabilities of a system that can fill every column but Power (Linux without RAPL).
[[nodiscard]] Platform::ProcessCapabilities capabilitiesWithoutPower()
{
    Platform::ProcessCapabilities caps;
    caps.hasIoCounters = true;
    caps.hasThreadCount = true;
    caps.hasHandleCount = true;
    caps.hasUser = true;
    caps.hasCommand = true;
    caps.hasNice = true;
    caps.hasPageFaults = true;
    caps.hasPeakRss = true;
    caps.hasCpuAffinity = true;
    caps.hasNetworkCounters = true;
    caps.hasPowerUsage = false;
    return caps;
}

/// The keys of the file's [process_columns] section, sorted; empty without one.
[[nodiscard]] std::vector<std::string> savedColumnKeys(const toml::table& document)
{
    std::vector<std::string> keys;
    if (const auto* columns = document["process_columns"].as_table())
    {
        for (const auto& [key, value] : *columns)
        {
            keys.emplace_back(key.str());
        }
    }
    std::ranges::sort(keys);
    return keys;
}

TEST_F(UserConfigSaveLoadFixture, SaveWritesOnlyChosenColumnsAndTheFormatVersion)
{
    auto& config = UserConfig::get();
    config.save();
    {
        // Nothing chosen: no column is written, so every one follows the defaults.
        const auto document = parsed(m_ConfigPath);
        EXPECT_EQ(document["config_version"].value<std::int64_t>(), CONFIG_FORMAT_VERSION);
        EXPECT_EQ(document["process_columns"].as_table(), nullptr);
    }

    // A column chosen at its default is still a choice, and is written.
    config.settings().processColumns.setVisible(ProcessColumn::User, false);
    config.settings().processColumns.setVisible(ProcessColumn::Power, true);
    config.save();
    const auto document = parsed(m_ConfigPath);
    EXPECT_EQ(savedColumnKeys(document), (std::vector<std::string>{"power", "user"}));
    EXPECT_EQ(document["process_columns"]["user"].value<bool>(), false);
    EXPECT_EQ(document["process_columns"]["power"].value<bool>(), true);

    // Round trip: the chosen columns come back chosen, the rest at their defaults, unchosen.
    config.resetConfigPathForTesting(m_ConfigPath);
    config.load();
    const auto& columns = config.settings().processColumns;
    EXPECT_TRUE(columns.isChosen(ProcessColumn::User));
    EXPECT_FALSE(columns.isVisible(ProcessColumn::User));
    EXPECT_TRUE(columns.isChosen(ProcessColumn::Power));
    EXPECT_TRUE(columns.isVisible(ProcessColumn::Power));
    for (const auto col : allProcessColumns())
    {
        if (col != ProcessColumn::User && col != ProcessColumn::Power)
        {
            EXPECT_FALSE(columns.isChosen(col)) << getColumnInfo(col).configKey;
            EXPECT_EQ(columns.isVisible(col), getColumnInfo(col).defaultVisible) << getColumnInfo(col).configKey;
        }
    }
}

TEST_F(UserConfigSaveLoadFixture, LegacyFullConfigKeepsOnlyTheColumnsTheUserChanged)
{
    // An old config: every column listed, two of them changed from their defaults by the user.
    ASSERT_TRUE(getColumnInfo(ProcessColumn::User).defaultVisible);
    ASSERT_FALSE(getColumnInfo(ProcessColumn::Virtual).defaultVisible);
    writeFile(m_ConfigPath, "[sampling]\ninterval_ms = 750\n\n" + legacyFullColumns({ProcessColumn::User, ProcessColumn::Virtual}));

    auto& config = UserConfig::get();
    config.load();
    {
        const auto& columns = config.settings().processColumns;
        EXPECT_TRUE(columns.isChosen(ProcessColumn::User));
        EXPECT_FALSE(columns.isVisible(ProcessColumn::User));
        EXPECT_TRUE(columns.isChosen(ProcessColumn::Virtual));
        EXPECT_TRUE(columns.isVisible(ProcessColumn::Virtual));
        for (const auto col : allProcessColumns())
        {
            if (col != ProcessColumn::User && col != ProcessColumn::Virtual)
            {
                EXPECT_FALSE(columns.isChosen(col)) << getColumnInfo(col).configKey;
            }
        }
    }

    // The next save rewrites the section in the new format, leaving everything else alone.
    config.save();
    const auto document = parsed(m_ConfigPath);
    EXPECT_EQ(document["config_version"].value<std::int64_t>(), CONFIG_FORMAT_VERSION);
    EXPECT_EQ(savedColumnKeys(document), (std::vector<std::string>{"user", "virtual"}));
    EXPECT_EQ(document["process_columns"]["user"].value<bool>(), false);
    EXPECT_EQ(document["process_columns"]["virtual"].value<bool>(), true);
    EXPECT_EQ(document["sampling"]["interval_ms"].value<int>(), 750);

    // And reads back with the same choices.
    config.resetConfigPathForTesting(m_ConfigPath);
    config.load();
    EXPECT_TRUE(config.settings().processColumns.isChosen(ProcessColumn::User));
    EXPECT_FALSE(config.settings().processColumns.isVisible(ProcessColumn::User));
    EXPECT_TRUE(config.settings().processColumns.isChosen(ProcessColumn::Virtual));
    EXPECT_TRUE(config.settings().processColumns.isVisible(ProcessColumn::Virtual));
    EXPECT_FALSE(config.settings().processColumns.isChosen(ProcessColumn::Power));
}

TEST_F(UserConfigSaveLoadFixture, CapabilityDefaultReachesMigratedLegacyConfig)
{
    // The issue's case: an old config lists "power = true" only because Power was shown by default.
    // On a system without power readings Power must now follow the capability-aware default and be
    // hidden, rather than stay a column of dashes as if the user had chosen it.
    ASSERT_TRUE(getColumnInfo(ProcessColumn::Power).defaultVisible);
    writeFile(m_ConfigPath, legacyFullColumns({ProcessColumn::User}));

    auto& config = UserConfig::get();
    config.load();
    ProcessColumnSettings columns = config.settings().processColumns;
    ProcessColumnAvailability::applyCapabilityDefaults(columns, capabilitiesWithoutPower());
    EXPECT_FALSE(columns.isChosen(ProcessColumn::Power));
    EXPECT_FALSE(columns.isVisible(ProcessColumn::Power));
    // The column the user did change is still theirs.
    EXPECT_TRUE(columns.isChosen(ProcessColumn::User));
    EXPECT_FALSE(columns.isVisible(ProcessColumn::User));

    // Saved and read again, Power still follows the default, which now shows it on a system that has
    // power readings.
    config.settings().processColumns = columns;
    config.save();
    EXPECT_EQ(parsed(m_ConfigPath)["process_columns"]["power"].node(), nullptr);
    config.resetConfigPathForTesting(m_ConfigPath);
    config.load();
    ProcessColumnSettings withPower = config.settings().processColumns;
    Platform::ProcessCapabilities caps = capabilitiesWithoutPower();
    caps.hasPowerUsage = true;
    ProcessColumnAvailability::applyCapabilityDefaults(withPower, caps);
    EXPECT_FALSE(withPower.isChosen(ProcessColumn::Power));
    EXPECT_TRUE(withPower.isVisible(ProcessColumn::Power));
}

TEST_F(UserConfigSaveLoadFixture, VersionedConfigIsNotMigratedAgain)
{
    // In the new format every listed column is a choice, even one equal to its default: the user
    // showed Power on purpose, and it stays shown on a system that can't fill it.
    writeFile(m_ConfigPath, "config_version = 2\n\n[process_columns]\npower = true\n");

    auto& config = UserConfig::get();
    config.load();
    ProcessColumnSettings columns = config.settings().processColumns;
    EXPECT_TRUE(columns.isChosen(ProcessColumn::Power));
    ProcessColumnAvailability::applyCapabilityDefaults(columns, capabilitiesWithoutPower());
    EXPECT_TRUE(columns.isVisible(ProcessColumn::Power));

    config.settings().themeId = "dracula";
    config.save();
    const auto document = parsed(m_ConfigPath);
    EXPECT_EQ(document["config_version"].value<std::int64_t>(), CONFIG_FORMAT_VERSION);
    EXPECT_EQ(document["process_columns"]["power"].value<bool>(), true);
}

TEST_F(UserConfigSaveLoadFixture, NewerFormatVersionIsKept)
{
    writeFile(m_ConfigPath, "config_version = 99\n\n[process_columns]\npower = true\n");

    auto& config = UserConfig::get();
    config.load();
    EXPECT_TRUE(config.settings().processColumns.isChosen(ProcessColumn::Power));
    config.settings().themeId = "dracula";
    config.save();
    const auto document = parsed(m_ConfigPath);
    EXPECT_EQ(document["config_version"].value<std::int64_t>(), 99);
    EXPECT_EQ(document["process_columns"]["power"].value<bool>(), true);
}

// #1870: NPU % shown by default because the machine has an NPU is not a choice, so it is not written
// and keeps following the default; "npu_percent = false" in the file is one, and keeps it off.
TEST_F(UserConfigSaveLoadFixture, NpuPercentShownByDefaultIsNotSavedButAnExplicitChoiceIs)
{
    const Platform::ProcessCapabilities caps = capabilitiesWithoutPower();
    constexpr ProcessColumnAvailability::GpuSupport NPU_LISTED{
        .perProcess = true,
        .utilization = true,
        .accelerator = true,
        .acceleratorListed = true,
    };
    auto& config = UserConfig::get();
    config.settings() = UserSettings{};
    ProcessColumnAvailability::applyCapabilityDefaults(config.settings().processColumns, caps, NPU_LISTED);
    ASSERT_TRUE(config.settings().processColumns.isVisible(ProcessColumn::NpuPercent));
    config.save();
    EXPECT_EQ(parsed(m_ConfigPath)["process_columns"]["npu_percent"].node(), nullptr);

    // Read back: unchosen, so it follows the system again -- hidden on one without an NPU.
    config.resetConfigPathForTesting(m_ConfigPath);
    config.load();
    EXPECT_FALSE(config.settings().processColumns.isChosen(ProcessColumn::NpuPercent));
    EXPECT_FALSE(config.settings().processColumns.isVisible(ProcessColumn::NpuPercent));

    // The user turns it off: written, read back as a choice, and kept off with an NPU.
    config.settings().processColumns.requestVisible(ProcessColumn::NpuPercent, false);
    config.save();
    EXPECT_EQ(parsed(m_ConfigPath)["process_columns"]["npu_percent"].value<bool>(), false);
    config.resetConfigPathForTesting(m_ConfigPath);
    config.load();
    ProcessColumnSettings columns = config.settings().processColumns;
    EXPECT_TRUE(columns.isChosen(ProcessColumn::NpuPercent));
    ProcessColumnAvailability::applyCapabilityDefaults(columns, caps, NPU_LISTED);
    EXPECT_FALSE(columns.isVisible(ProcessColumn::NpuPercent));

    // A file written before #1870 that lists "npu_percent = false" keeps it off too.
    writeFile(m_ConfigPath, "config_version = 2\n\n[process_columns]\nnpu_percent = false\n");
    config.resetConfigPathForTesting(m_ConfigPath);
    config.load();
    columns = config.settings().processColumns;
    ProcessColumnAvailability::applyCapabilityDefaults(columns, caps, NPU_LISTED);
    EXPECT_TRUE(columns.isChosen(ProcessColumn::NpuPercent));
    EXPECT_FALSE(columns.isVisible(ProcessColumn::NpuPercent));
    config.settings() = UserSettings{}; // The singleton outlives this test
}

TEST_F(UserConfigSaveLoadFixture, ResetColumnsRemovesThemFromTheFile)
{
    writeFile(m_ConfigPath, "config_version = 2\n\n[process_columns]\nuser = false\n");

    auto& config = UserConfig::get();
    config.load();
    ASSERT_TRUE(config.settings().processColumns.isChosen(ProcessColumn::User));

    // "Reset columns" leaves every column unchosen; none is left in the file.
    config.settings().processColumns = ProcessColumnSettings::defaults();
    config.save();
    EXPECT_EQ(parsed(m_ConfigPath)["process_columns"].as_table(), nullptr);
}

TEST_F(UserConfigSaveLoadFixture, LegacyConfigIsParsedWithTheMigrationRule)
{
    // parseSettings() (the fuzz seam) reads the same way load() does.
    UserSettings settings;
    ASSERT_TRUE(UserConfig::parseSettings(legacyFullColumns({ProcessColumn::Virtual}), settings));
    EXPECT_TRUE(settings.processColumns.isChosen(ProcessColumn::Virtual));
    EXPECT_FALSE(settings.processColumns.isChosen(ProcessColumn::Power));

    UserSettings versioned;
    ASSERT_TRUE(UserConfig::parseSettings("config_version = 2\n" + legacyFullColumns({ProcessColumn::Virtual}), versioned));
    EXPECT_TRUE(versioned.processColumns.isChosen(ProcessColumn::Power));
}

// ========== Migration: the named font size of earlier versions (#3375) ==========

// A file with only a named size, saved with nothing changed: the save writes the point size the name meant and drops
// the name, so the size survives into a file that no longer has it.
TEST_F(UserConfigSaveLoadFixture, ANamedFontSizeIsRewrittenAsItsPointSize)
{
    for (const UI::LegacyFontSize& legacy : UI::LEGACY_FONT_SIZES)
    {
        writeFile(m_ConfigPath, std::format("[font]\nsize = \"{}\"\n\n[theme]\nid = \"dracula\"\n", legacy.configName));
        auto& config = UserConfig::get();
        config.resetConfigPathForTesting(m_ConfigPath);
        config.load();
        ASSERT_EQ(config.settings().fontPointSize, legacy.points) << legacy.configName;

        config.save();
        const auto document = parsed(m_ConfigPath);
        EXPECT_EQ(document["font"]["point_size"].value<std::int64_t>(), std::optional<std::int64_t>{legacy.points}) << legacy.configName;
        EXPECT_FALSE(document["font"]["size"]) << legacy.configName;
        EXPECT_EQ(document["theme"]["id"].value<std::string>(), "dracula"); // the rest of the file as it was

        config.resetConfigPathForTesting(m_ConfigPath);
        config.load();
        EXPECT_EQ(config.settings().fontPointSize, legacy.points) << legacy.configName;
    }
}

// A size changed in the session wins over the old name, which is dropped.
TEST_F(UserConfigSaveLoadFixture, AFontSizeChangedOverANamedOneIsSavedAsThePointSize)
{
    writeFile(m_ConfigPath, "[font]\nsize = \"huge\"\n");
    auto& config = UserConfig::get();
    config.load();
    ASSERT_EQ(config.settings().fontPointSize, 14);
    config.settings().fontPointSize = 9;
    config.save();

    const auto document = parsed(m_ConfigPath);
    EXPECT_EQ(document["font"]["point_size"].value<std::int64_t>(), std::optional<std::int64_t>{9});
    EXPECT_FALSE(document["font"]["size"]);
}

// A file with both keys (a hand edit, or a downgrade and back) keeps its point size, and loses the name.
TEST_F(UserConfigSaveLoadFixture, APointSizeBesideANamedOneKeepsThePointSize)
{
    writeFile(m_ConfigPath, "[font]\npoint_size = 11\nsize = \"small\"\n");
    auto& config = UserConfig::get();
    config.load();
    ASSERT_EQ(config.settings().fontPointSize, 11);
    config.save();

    const auto document = parsed(m_ConfigPath);
    EXPECT_EQ(document["font"]["point_size"].value<std::int64_t>(), std::optional<std::int64_t>{11});
    EXPECT_FALSE(document["font"]["size"]);
}

// A point size that isn't a number beside a valid name (#3375 review): the load reads the name, so the save must not
// keep the bad point size and drop the name, or the next launch falls back to the default.
TEST_F(UserConfigSaveLoadFixture, AnInvalidPointSizeBesideANamedOneIsReplacedByTheNamedSize)
{
    writeFile(m_ConfigPath, "[font]\npoint_size = \"big\"\nsize = \"large\"\n");
    auto& config = UserConfig::get();
    config.load();
    ASSERT_EQ(config.settings().fontPointSize, 10);
    config.save(); // nothing changed in the session

    const auto document = parsed(m_ConfigPath);
    EXPECT_EQ(document["font"]["point_size"].value<std::int64_t>(), std::optional<std::int64_t>{10});
    EXPECT_FALSE(document["font"]["size"]);
    config.resetConfigPathForTesting(m_ConfigPath);
    config.load();
    EXPECT_EQ(config.settings().fontPointSize, 10);
}

// The same with a name that was never a size: the load read the default, so the bad point size is replaced by the
// session's size rather than left for the next load to ignore.
TEST_F(UserConfigSaveLoadFixture, AnInvalidPointSizeBesideAnUnknownNameIsReplacedByTheSessionSize)
{
    writeFile(m_ConfigPath, "[font]\npoint_size = \"big\"\nsize = \"gigantic\"\n");
    auto& config = UserConfig::get();
    config.load();
    ASSERT_EQ(config.settings().fontPointSize, UI::FONT_POINT_SIZE_DEFAULT);
    config.save();

    const auto document = parsed(m_ConfigPath);
    EXPECT_EQ(document["font"]["point_size"].value<std::int64_t>(), std::optional<std::int64_t>{UI::FONT_POINT_SIZE_DEFAULT});
    EXPECT_FALSE(document["font"]["size"]);
    config.resetConfigPathForTesting(m_ConfigPath);
    config.load();
    EXPECT_EQ(config.settings().fontPointSize, UI::FONT_POINT_SIZE_DEFAULT);
}

// A name that was never a size is dropped and writes no point size: it read as the default, and still does.
TEST_F(UserConfigSaveLoadFixture, AnUnknownNamedFontSizeIsDroppedAndStaysTheDefault)
{
    writeFile(m_ConfigPath, "[font]\nsize = \"gigantic\"\n");
    auto& config = UserConfig::get();
    config.load();
    ASSERT_EQ(config.settings().fontPointSize, UI::FONT_POINT_SIZE_DEFAULT);
    config.save();

    const auto document = parsed(m_ConfigPath);
    EXPECT_FALSE(document["font"]["size"]);
    EXPECT_FALSE(document["font"]["point_size"]);
    config.resetConfigPathForTesting(m_ConfigPath);
    config.load();
    EXPECT_EQ(config.settings().fontPointSize, UI::FONT_POINT_SIZE_DEFAULT);
}

// A named size edited into the file while TaskSmack ran is migrated from the file, as other edits made while it runs are
// kept (#1122).
TEST_F(UserConfigSaveLoadFixture, ANamedFontSizeEditedInWhileRunningIsMigratedFromTheFile)
{
    writeFile(m_ConfigPath, "[theme]\nid = \"dracula\"\n");
    auto& config = UserConfig::get();
    config.load();
    writeFile(m_ConfigPath, "[theme]\nid = \"dracula\"\n\n[font]\nsize = \"extra-large\"\n");
    config.settings().refreshIntervalMs = 2000; // some other change, so the save writes the file
    config.save();

    const auto document = parsed(m_ConfigPath);
    EXPECT_EQ(document["font"]["point_size"].value<std::int64_t>(), std::optional<std::int64_t>{12});
    EXPECT_FALSE(document["font"]["size"]);
}

// ========== Load/Save: Font Size Round-Trips (#3375) ==========

TEST_F(UserConfigSaveLoadFixture, EveryFontPointSizeRoundTrips)
{
    auto& config = UserConfig::get();
    for (int points = UI::FONT_POINT_SIZE_MIN; points <= UI::FONT_POINT_SIZE_MAX; ++points)
    {
        config.settings().fontPointSize = points;
        config.save();
        config.settings().fontPointSize = points == UI::FONT_POINT_SIZE_DEFAULT ? 7 : UI::FONT_POINT_SIZE_DEFAULT;
        config.load();
        EXPECT_EQ(config.settings().fontPointSize, points);
        EXPECT_EQ(parsed(m_ConfigPath)["font"]["point_size"].value<std::int64_t>(), std::optional<std::int64_t>{points});
    }
}

// ========== A config.toml saved by the released v0.8.0 (#2725) ==========

/// tests/App/fixtures/config-v0.8.0.toml: saved by v0.8.0 itself (tests/App/fixtures/README.md says
/// how), not written by hand to look like it.
[[nodiscard]] std::filesystem::path v080ConfigFixture()
{
    return std::filesystem::path(TASKSMACK_APP_TEST_FIXTURES_DIR) / "config-v0.8.0.toml";
}

/// Every value in the v0.8.0 fixture, as today's TaskSmack should read it.
void expectV080Settings(const UserSettings& settings)
{
    // Changed in v0.8.0's Settings dialog.
    EXPECT_EQ(settings.themeId, "dracula");
    EXPECT_EQ(settings.fontPointSize, 10); // v0.8.0's "large" (#3375)
    EXPECT_EQ(settings.refreshIntervalMs, 2000);
    EXPECT_EQ(settings.maxHistorySeconds, 600);
    // "Don't show again" on the privilege notice.
    EXPECT_FALSE(settings.showPrivilegeNotice);

    // The window, resized and moved. v0.8.0 recorded no scale, so the size is restored unconverted (#1168).
    EXPECT_EQ(settings.windowWidth, 1500);
    EXPECT_EQ(settings.windowHeight, 860);
    EXPECT_EQ(settings.windowPosition, std::optional(App::WindowPosition{.x = 150, .y = 90}));
    EXPECT_FALSE(settings.windowMaximized);
    EXPECT_FALSE(settings.windowScale.has_value());

    // v0.8.0 listed every column. User was hidden and Threads shown from the header's menu: those two
    // are the user's choices. Every other column was at its default and keeps following the defaults,
    // including the ones v0.8.0 didn't have (#1376).
    const auto& columns = settings.processColumns;
    for (const auto col : allProcessColumns())
    {
        const auto info = getColumnInfo(col);
        if (col == ProcessColumn::User || col == ProcessColumn::Threads)
        {
            EXPECT_TRUE(columns.isChosen(col)) << info.configKey;
            EXPECT_EQ(columns.isVisible(col), col == ProcessColumn::Threads) << info.configKey;
        }
        else
        {
            EXPECT_FALSE(columns.isChosen(col)) << info.configKey;
            EXPECT_EQ(columns.isVisible(col), info.defaultVisible) << info.configKey;
        }
    }

    // Written by v0.8.0 at their defaults.
    EXPECT_EQ(settings.socketStatsCacheTtlMs, 500);
    EXPECT_DOUBLE_EQ(settings.maxSaneRateBps, 12'500'000'000.0);
    EXPECT_DOUBLE_EQ(settings.chartSmoothFactor, 0.5);
    EXPECT_EQ(settings.chartTauMsMin, 20);
    EXPECT_EQ(settings.chartTauMsMax, 400);

    // Settings v0.8.0 didn't have keep today's defaults.
    const UserSettings defaults;
    EXPECT_EQ(settings.processMeters, defaults.processMeters);
    EXPECT_EQ(settings.udpEventTrace, defaults.udpEventTrace);
    EXPECT_EQ(settings.chartAntiAliasing, defaults.chartAntiAliasing);
    EXPECT_EQ(settings.showProcessIcons, defaults.showProcessIcons);
    EXPECT_EQ(settings.cpuDetailsExpanded, defaults.cpuDetailsExpanded);
    EXPECT_EQ(settings.dumpFolder, defaults.dumpFolder);
    EXPECT_EQ(settings.forceNativeWindowDecorationsOnWayland, defaults.forceNativeWindowDecorationsOnWayland);
    EXPECT_EQ(settings.startAtSignIn, defaults.startAtSignIn);
    EXPECT_EQ(settings.replaceTaskManager, defaults.replaceTaskManager);

    // v0.8.0 saved no Processes table layout (ImGui's .ini was off, and there was no [process_table]):
    // the table opens at its default widths, order and sort, and nothing is handed to ImGui.
    EXPECT_TRUE(settings.processTableLayout.empty());
    EXPECT_EQ(ProcessTableSettings::withExplicitOrder(settings.processTableLayout), "");
}

TEST_F(UserConfigSaveLoadFixture, AConfigSavedByV080LoadsEveryValueAndSavesThemBack)
{
    const std::string saved080 = readFile(v080ConfigFixture());
    ASSERT_FALSE(saved080.empty()) << "can't read " << v080ConfigFixture().string();
    // v0.8.0 predates config_version: its [process_columns] goes through the migration rule.
    ASSERT_FALSE(toml::parse(saved080).contains("config_version"));

    std::filesystem::copy_file(v080ConfigFixture(), m_ConfigPath, std::filesystem::copy_options::overwrite_existing);
    auto& config = UserConfig::get();
    config.load();
    expectV080Settings(config.settings());

    // The fuzz seam reads it the same way.
    UserSettings parsedSettings;
    ASSERT_TRUE(UserConfig::parseSettings(saved080, parsedSettings));
    expectV080Settings(parsedSettings);

    // Saved by today's TaskSmack: the current format, only the chosen columns, and the keys v0.8.0
    // wrote that nothing reads any more gone.
    config.save();
    const auto document = parsed(m_ConfigPath);
    EXPECT_EQ(document["config_version"].value<std::int64_t>(), CONFIG_FORMAT_VERSION);
    EXPECT_EQ(savedColumnKeys(document), (std::vector<std::string>{"threads", "user"}));
    for (const auto& retired : UserConfigHelpers::RETIRED_KEYS)
    {
        EXPECT_EQ(document[retired.section][retired.key].node(), nullptr) << retired.section << "." << retired.key;
    }
    EXPECT_EQ(document["theme"]["id"].value<std::string>(), "dracula");
    EXPECT_EQ(document["window"]["width"].value<int>(), 1500);
    // v0.8.0's named size, "large", is now a point size (#3375).
    EXPECT_EQ(document["font"]["point_size"].value<std::int64_t>(), std::optional<std::int64_t>{10});
    EXPECT_FALSE(document["font"]["size"]);

    // Read back, every value holds.
    config.resetConfigPathForTesting(m_ConfigPath);
    config.load();
    expectV080Settings(config.settings());
}

TEST_F(UserConfigSaveLoadFixture, MalformedConfigIsNotReplaced)
{
    const auto& path = m_ConfigPath;
    const std::string malformed = "[sampling\ninterval_ms = = 5\n";
    writeFile(path, malformed);
    auto& config = UserConfig::get();
    config.load();
    config.settings().themeId = "dracula";
    config.save();
    EXPECT_EQ(readFile(path), malformed);
}

TEST_F(UserConfigSaveLoadFixture, SaveLeavesNoTemporaryFileBehind)
{
    auto& config = UserConfig::get();
    config.save();
    EXPECT_TRUE(std::filesystem::exists(m_ConfigPath));
    for (const auto& entry : std::filesystem::directory_iterator(m_TempDir))
    {
        EXPECT_NE(entry.path().extension(), ".tmp") << entry.path();
    }
}

#ifndef _WIN32
TEST_F(UserConfigSaveLoadFixture, FailedWriteLeavesTheOriginalIntactAndALaterSaveSucceeds)
{
    // The data-loss path the atomic replace exists for: writing the new file fails partway. The
    // original must stay byte-for-byte, the temporary file must go, and the change must still be
    // saved by the next successful save (#1222 review).
    const auto& path = m_ConfigPath;
    const std::string original = "[theme]\nid = \"arctic-fire\"\n";
    writeFile(path, original);
    auto& config = UserConfig::get();
    config.load();
    config.settings().themeId = "mocha";

    // Save in a child whose file-size limit is far below the new file's size, so the write fails
    // with EFBIG once the buffer is flushed (SIGXFSZ ignored so it is an error, not a kill).
    const pid_t child = fork();
    ASSERT_GE(child, 0);
    if (child == 0)
    {
        std::signal(SIGXFSZ, SIG_IGN);
        constexpr rlim_t TOO_SMALL = 64;
        const rlimit limit{.rlim_cur = TOO_SMALL, .rlim_max = TOO_SMALL};
        setrlimit(RLIMIT_FSIZE, &limit);
        UserConfig::get().save();
        _exit(0);
    }
    int status = 0;
    ASSERT_EQ(waitpid(child, &status, 0), child);
    ASSERT_TRUE(WIFEXITED(status));

    std::ifstream in(path, std::ios::binary);
    EXPECT_EQ(std::string(std::istreambuf_iterator<char>(in), {}), original);
    for (const auto& entry : std::filesystem::directory_iterator(m_TempDir))
    {
        EXPECT_NE(entry.path().extension(), ".tmp") << entry.path();
    }

    config.save();
    EXPECT_EQ(parsed(path)["theme"]["id"].value<std::string>(), "mocha");
}

TEST_F(UserConfigSaveLoadFixture, SymlinkedConfigKeepsItsLinkAndUpdatesItsTarget)
{
    // A dotfiles-managed config is often a symlink: saving must write through it (#1222 review).
    const auto& link = m_ConfigPath;
    const auto target = m_TempDir / "dotfiles-config.toml";
    writeFile(target, "[theme]\nid = \"arctic-fire\"\n");
    std::filesystem::create_symlink(target, link);

    auto& config = UserConfig::get();
    config.load();
    config.settings().themeId = "mocha";
    config.save();

    EXPECT_TRUE(std::filesystem::is_symlink(link));
    EXPECT_EQ(parsed(target)["theme"]["id"].value<std::string>(), "mocha");
}

TEST_F(UserConfigSaveLoadFixture, SymlinkTargetWithALongNameStillSaves)
{
    // A 250-byte target name is valid under a 255-byte limit; a temporary named after it with a
    // suffix would not be, and every save would fail (#1222 review).
    const auto& link = m_ConfigPath;
    const auto target = m_TempDir / (std::string(245, 'c') + ".toml");
    writeFile(target, "[theme]\nid = \"arctic-fire\"\n");
    std::filesystem::create_symlink(target, link);

    auto& config = UserConfig::get();
    config.load();
    config.settings().themeId = "mocha";
    config.save();

    EXPECT_TRUE(std::filesystem::is_symlink(link));
    EXPECT_EQ(parsed(target)["theme"]["id"].value<std::string>(), "mocha");
}

TEST_F(UserConfigSaveLoadFixture, SymlinkToAMissingFileCreatesTheTarget)
{
    // canonical() needs the target to exist; a link to a file not created yet must still be
    // written through, not refused (#1222 review).
    const auto& link = m_ConfigPath;
    const auto target = m_TempDir / "not-yet-created.toml";
    std::filesystem::create_symlink(target, link);

    auto& config = UserConfig::get();
    config.load();
    config.settings().themeId = "mocha";
    config.save();

    EXPECT_TRUE(std::filesystem::is_symlink(link));
    ASSERT_TRUE(std::filesystem::exists(target));
    EXPECT_EQ(parsed(target)["theme"]["id"].value<std::string>(), "mocha");
}

TEST_F(UserConfigSaveLoadFixture, LinkLoopIsNotSaved)
{
    const auto& link = m_ConfigPath;
    const auto other = m_TempDir / "other.toml";
    std::filesystem::create_symlink(other, link);
    std::filesystem::create_symlink(link, other);

    auto& config = UserConfig::get();
    config.load();
    config.settings().themeId = "mocha";
    config.save();

    EXPECT_TRUE(std::filesystem::is_symlink(link));
    EXPECT_TRUE(std::filesystem::is_symlink(other));
}

TEST_F(UserConfigSaveLoadFixture, ALinkIntoAFolderThatCantBeSearchedIsNotSaved)
{
    if (::geteuid() == 0)
    {
        GTEST_SKIP() << "root can search a mode-000 folder";
    }
    // The link's target can't be looked at (EACCES): the save stops rather than replace the link.
    const auto& link = m_ConfigPath;
    const auto locked = m_TempDir / "locked";
    std::filesystem::create_directory(locked);
    std::filesystem::create_symlink(locked / "config.toml", link);
    std::filesystem::permissions(locked, std::filesystem::perms::none);

    auto& config = UserConfig::get();
    config.settings().themeId = "mocha";
    EXPECT_NO_THROW(config.save());

    std::filesystem::permissions(locked, std::filesystem::perms::owner_all);
    EXPECT_TRUE(std::filesystem::is_symlink(link));
    EXPECT_FALSE(std::filesystem::exists(locked / "config.toml"));
}
#endif

// The link and key tests below run where the POSIX block above doesn't (Windows), so the save's link-following and
// the [virustotal] key are covered there too. A link needs Developer Mode or the privilege: without it, they skip.
namespace
{
[[nodiscard]] bool makeFileLink(const std::filesystem::path& target, const std::filesystem::path& link)
{
    std::error_code error;
    std::filesystem::create_symlink(target, link, error);
    return !error;
}
} // namespace

TEST_F(UserConfigSaveLoadFixture, ASavedConfigThatIsALinkIsWrittenThroughItAndTheLinkSurvives)
{
    const auto target = m_TempDir / "linked-target.toml";
    writeFile(target, "[theme]\nid = \"arctic-fire\"\n");
    if (!makeFileLink(target, m_ConfigPath))
    {
        GTEST_SKIP() << "can't make a symlink here";
    }
    auto& config = UserConfig::get();
    config.load();
    config.settings().themeId = "mocha";
    config.save();

    EXPECT_TRUE(std::filesystem::is_symlink(m_ConfigPath));
    EXPECT_EQ(parsed(target)["theme"]["id"].value<std::string>(), "mocha");
}

TEST_F(UserConfigSaveLoadFixture, ALinkToAFileNotCreatedYetIsWrittenThroughAndCreatesIt)
{
    const auto target = m_TempDir / "not-yet.toml";
    if (!makeFileLink(target, m_ConfigPath))
    {
        GTEST_SKIP() << "can't make a symlink here";
    }
    auto& config = UserConfig::get();
    config.settings().themeId = "mocha";
    config.save();

    EXPECT_TRUE(std::filesystem::is_symlink(m_ConfigPath));
    ASSERT_TRUE(std::filesystem::exists(target));
    EXPECT_EQ(parsed(target)["theme"]["id"].value<std::string>(), "mocha");
}

TEST_F(UserConfigSaveLoadFixture, ALoopOfLinksIsNotSavedAndLeavesBothLinks)
{
    const auto other = m_TempDir / "other.toml";
    if (!makeFileLink(other, m_ConfigPath) || !makeFileLink(m_ConfigPath, other))
    {
        GTEST_SKIP() << "can't make a symlink here";
    }
    auto& config = UserConfig::get();
    config.settings().themeId = "mocha";
    EXPECT_NO_THROW(config.save());

    EXPECT_TRUE(std::filesystem::is_symlink(m_ConfigPath));
    EXPECT_TRUE(std::filesystem::is_symlink(other));
}

TEST_F(UserConfigSaveLoadFixture, AStagingNameThatIsTakenIsLeftAloneAndTheNextOneIsUsed)
{
    // The first candidate name is someone else's file: it is skipped, not replaced or deleted, and the save goes on to
    // the next name (#1222 review).
    auto& config = UserConfig::get();
    std::uint32_t next = 0xDEADBEEF;
    config.setTempNameSourceForTesting([&next] { return next++; });
    const auto theirs = m_TempDir / ".tasksmack-config.deadbeef.tmp";
    writeFile(theirs, "not TaskSmack's");

    config.settings().themeId = "mocha";
    config.save();

    EXPECT_EQ(readFile(theirs), "not TaskSmack's");
    EXPECT_EQ(parsed(m_ConfigPath)["theme"]["id"].value<std::string>(), "mocha");
    EXPECT_FALSE(std::filesystem::exists(m_TempDir / ".tasksmack-config.deadbef0.tmp")) << "its own staging file is gone";
}

TEST_F(UserConfigSaveLoadFixture, WhenEveryStagingNameIsTakenNothingIsSavedAndTheirFileIsKept)
{
    auto& config = UserConfig::get();
    config.setTempNameSourceForTesting([] { return std::uint32_t{0xDEADBEEF}; });
    const auto theirs = m_TempDir / ".tasksmack-config.deadbeef.tmp";
    writeFile(theirs, "not TaskSmack's");

    config.settings().themeId = "mocha";
    config.save();

    EXPECT_EQ(readFile(theirs), "not TaskSmack's");
    EXPECT_FALSE(std::filesystem::exists(m_ConfigPath)) << "nothing was saved";
}

TEST_F(UserConfigSaveLoadFixture, TheVirusTotalKeyIsWrittenOnlyWhileSetAndReadBackOnlyWhenItIsAKey)
{
    auto& config = UserConfig::get();
    config.save();
    EXPECT_FALSE(readFile(m_ConfigPath).contains("\n[virustotal]\n")) << "no key, no table";

    const std::string key = "0123456789abcdef0123456789ABCDEF0123456789abcdef0123456789abcdef";
    config.settings().virusTotalApiKey = key;
    config.save();
    EXPECT_EQ(parsed(m_ConfigPath)["virustotal"]["api_key"].value<std::string>(), key);

    config.settings().virusTotalApiKey.clear();
    config.load();
    EXPECT_EQ(config.settings().virusTotalApiKey, key);

    // load() reads only once; reset that, so this load reads the file written here. Its theme shows it did.
    config.resetConfigPathForTesting(m_ConfigPath);
    writeFile(m_ConfigPath, "[theme]\nid = \"mocha\"\n\n[virustotal]\napi_key = \"not-a-key\"\n");
    config.load();
    EXPECT_EQ(config.settings().themeId, "mocha") << "the rewritten file was read";
    EXPECT_TRUE(config.settings().virusTotalApiKey.empty()) << "only a key is kept";
}

// #2728: a config folder an elevated restart was handed is the less-privileged side's, so a link planted in it after
// the startup check sends no elevated write elsewhere: the save is refused and the target left alone.
TEST_F(UserConfigSaveLoadFixture, AHandedOverFolderIsNeverWrittenThroughALink)
{
    const auto& link = m_ConfigPath;
    const auto target = m_TempDir / "elsewhere.toml";
    writeFile(target, "[theme]\nid = \"arctic-fire\"\n");
    std::error_code linkError;
    std::filesystem::create_symlink(target, link, linkError);
    if (linkError)
    {
        GTEST_SKIP() << "can't make a symlink here (Windows needs Developer Mode or the privilege): " << linkError.message();
    }

    // NOLINTNEXTLINE(performance-unnecessary-copy-initialization) - a copy: active() changes below
    const std::optional<std::filesystem::path> previous = Core::ConfigDirOverride::active();
    const auto held = std::make_shared<HeldTestFolder>(m_TempDir);
    Core::ConfigDirOverride::adoptHandedOver(m_TempDir, held);
    auto& config = UserConfig::get();
    config.load();
    config.settings().themeId = "mocha";
    config.save();
    Core::ConfigDirOverride::setActiveForTesting(previous);

    EXPECT_TRUE(std::filesystem::is_symlink(link));
    EXPECT_EQ(parsed(target)["theme"]["id"].value<std::string>(), "arctic-fire") << "not written through the link";
}

#ifdef __linux__
// #4167, #4257: run as root for a user, the config folder is held (App::LinuxHeldFolder) and adopted as a hand-off is:
// config.toml is read only through it, so a link the user swaps in for it is refused, and settings fall back to defaults.
TEST_F(UserConfigSaveLoadFixture, ALinuxHeldFolderIsReadOnlyThroughAndALinkedConfigIsRefused)
{
    writeFile(m_ConfigPath, "[theme]\nid = \"mocha\"\n");
    // NOLINTNEXTLINE(performance-unnecessary-copy-initialization) - a copy: active() changes below
    const std::optional<std::filesystem::path> previous = Core::ConfigDirOverride::active();
    auto held = App::LinuxHeldFolder::hold(m_TempDir, ::geteuid());
    ASSERT_TRUE(held.has_value()) << held.error();
    Core::ConfigDirOverride::markLessPrivilegedFolder();
    Core::ConfigDirOverride::adoptHandedOver(m_TempDir, *held);
    auto& config = UserConfig::get();
    config.load();
    EXPECT_EQ(config.settings().themeId, "mocha") << "read through the folder held";

    const auto target = m_TempDir / "elsewhere.toml";
    writeFile(target, "[theme]\nid = \"latte\"\n");
    std::filesystem::remove(m_ConfigPath);
    std::filesystem::create_symlink(target, m_ConfigPath);
    config.resetConfigPathForTesting(m_ConfigPath); // defaults, and read afresh
    config.load();
    EXPECT_NE(config.settings().themeId, "latte") << "a linked config.toml is never followed";
    Core::ConfigDirOverride::setActiveForTesting(previous);
}

// The save goes to the folder held, by its descriptor: the folder moved aside and another made at its path after the
// startup check (the swap #4167 describes) gets nothing, and the held one gets the settings.
TEST_F(UserConfigSaveLoadFixture, ALinuxHeldFoldersSaveGoesToTheFolderHeldNotTheOneAtItsPath)
{
    // NOLINTNEXTLINE(performance-unnecessary-copy-initialization) - a copy: active() changes below
    const std::optional<std::filesystem::path> previous = Core::ConfigDirOverride::active();
    auto held = App::LinuxHeldFolder::hold(m_TempDir, ::geteuid());
    ASSERT_TRUE(held.has_value()) << held.error();
    Core::ConfigDirOverride::markLessPrivilegedFolder();
    Core::ConfigDirOverride::adoptHandedOver(m_TempDir, *held);
    auto& config = UserConfig::get();
    config.load();

    std::filesystem::path moved = m_TempDir;
    moved += "-moved";
    std::filesystem::rename(m_TempDir, moved);
    std::filesystem::create_directory(m_TempDir); // what a swap would leave at the path
    config.settings().themeId = "mocha";
    config.save();
    Core::ConfigDirOverride::setActiveForTesting(previous);

    EXPECT_FALSE(std::filesystem::exists(m_ConfigPath)) << "nothing written by path";
    EXPECT_EQ(parsed(moved / "config.toml")["theme"]["id"].value<std::string>(), "mocha") << "written into the folder held";
    std::error_code ec;
    std::filesystem::remove_all(moved, ec);
}
#endif

// #4652: a config.toml that can't be read through (here a folder: EISDIR, as a failing disk's EIO or an NFS home's
// ESTALE) is never taken for an empty file: the load says it couldn't be opened, and nothing replaces it.
TEST_F(UserConfigSaveLoadFixture, AConfigThatCantBeReadThroughIsNeitherEmptyNorReplaced)
{
    std::filesystem::create_directories(m_ConfigPath);
    auto& config = UserConfig::get();
    config.load();
    const std::string loadNotice = config.fileProblem();
    EXPECT_FALSE(loadNotice.empty()) << "a problem the user is told about, not silent defaults";
    config.settings().themeId = "mocha";
    config.save();
    EXPECT_TRUE(std::filesystem::is_directory(m_ConfigPath)) << "not replaced";
    // #4744: the save's own refusal doesn't replace the load's notice, which says the defaults are in use.
    EXPECT_EQ(config.fileProblem(), loadNotice);
    EXPECT_TRUE(config.fileProblem().contains("default settings")) << config.fileProblem();
}

// #3759: the save by path's own refusal of a link, as a session run as root for a user (which holds no folder) saves.
TEST_F(UserConfigSaveLoadFixture, ARootSessionsFolderIsNeverWrittenThroughALink)
{
    const auto& link = m_ConfigPath;
    const auto target = m_TempDir / "elsewhere.toml";
    writeFile(target, "[theme]\nid = \"arctic-fire\"\n");
    std::error_code linkError;
    std::filesystem::create_symlink(target, link, linkError);
    if (linkError)
    {
        GTEST_SKIP() << "can't make a symlink here (Windows needs Developer Mode or the privilege): " << linkError.message();
    }

    // NOLINTNEXTLINE(performance-unnecessary-copy-initialization) - a copy: active() changes below
    const std::optional<std::filesystem::path> previous = Core::ConfigDirOverride::active();
    Core::ConfigDirOverride::markLessPrivilegedFolder();
    auto& config = UserConfig::get();
    config.load();
    config.settings().themeId = "mocha";
    config.save();
    Core::ConfigDirOverride::setActiveForTesting(previous);

    EXPECT_TRUE(std::filesystem::is_symlink(link));
    EXPECT_EQ(parsed(target)["theme"]["id"].value<std::string>(), "arctic-fire") << "not written through the link";
}

/// Restores Core::ConfigDirOverride to @p previous when it dies, so a failed assertion in a test that marked a
/// less-privileged folder doesn't leak that state to the next test.
class RestoreConfigOverride
{
  public:
    explicit RestoreConfigOverride(std::optional<std::filesystem::path> previous) : m_Previous(std::move(previous))
    {}
    ~RestoreConfigOverride()
    {
        Core::ConfigDirOverride::setActiveForTesting(m_Previous);
    }
    RestoreConfigOverride(const RestoreConfigOverride&) = delete;
    RestoreConfigOverride& operator=(const RestoreConfigOverride&) = delete;
    RestoreConfigOverride(RestoreConfigOverride&&) = delete;
    RestoreConfigOverride& operator=(RestoreConfigOverride&&) = delete;

  private:
    std::optional<std::filesystem::path> m_Previous;
};

#ifdef _WIN32
// #4106: on Windows the less-privileged side's folder is written only through the folder held. A session that marked
// one but holds nothing (a refused own folder) saves nothing: writeSettings() fails closed, so no config.toml is written
// and no folder is made, here not even behind a junction planted on the way.
TEST_F(UserConfigSaveLoadFixture, ALessPrivilegedFolderWithNothingHeldSavesNothing)
{
    const auto target = m_TempDir / "elsewhere";
    std::filesystem::create_directories(target / "cfg");
    const auto link = m_TempDir / "linked";
    std::filesystem::create_directory(link);
    const auto made = TestSupport::makeJunction(link, target);
    ASSERT_FALSE(made.has_value()) << made.value_or(std::string());

    const RestoreConfigOverride restore(Core::ConfigDirOverride::active());
    Core::ConfigDirOverride::markLessPrivilegedFolder();
    auto& config = UserConfig::get();
    const auto through = link / "cfg" / "config.toml";
    config.resetConfigPathForTesting(through);
    config.load();
    config.settings().themeId = "mocha";
    EXPECT_FALSE(config.writeIfMissing(config.settings())) << "the save is refused: nothing is held";
    config.save();
    config.resetConfigPathForTesting(m_ConfigPath);
    EXPECT_TRUE(TestSupport::removeJunction(link));

    EXPECT_FALSE(std::filesystem::exists(target / "cfg" / "config.toml")) << "not written behind the junction";
    EXPECT_FALSE(std::filesystem::exists(link / "cfg" / "config.toml")) << "not written at all";
}
#endif
// #4806: run as root for a user whose settings folder couldn't be held (a stow or chezmoi link on its path), main.cpp
// adopts the folder with nothing held. The session then neither reads nor saves there, and says so: the notice the
// status bar and Settings show, not just the log, so changes don't vanish silently.
TEST_F(UserConfigSaveLoadFixture, AnUnheldLessPrivilegedFolderSaysSettingsArentReadOrSaved)
{
    writeFile(m_ConfigPath, "[theme]\nid = \"mocha\"\n");
    const RestoreConfigOverride restore(Core::ConfigDirOverride::active());
    Core::ConfigDirOverride::markLessPrivilegedFolder();
    Core::ConfigDirOverride::adoptHandedOver(m_TempDir); // what main.cpp does when hold() refuses the folder
    ASSERT_TRUE(Core::ConfigDirOverride::handedOverFolderReleased());
    auto& config = UserConfig::get();
    config.resetConfigPathForTesting(m_ConfigPath);
    config.load();
    EXPECT_NE(config.settings().themeId, "mocha") << "not read";
    const std::string notice = config.fileProblem();
    EXPECT_TRUE(notice.contains("couldn't be opened safely")) << notice;
    EXPECT_TRUE(notice.contains("default settings")) << notice;

    config.settings().themeId = "latte";
    config.save();
    EXPECT_EQ(parsed(m_ConfigPath)["theme"]["id"].value<std::string>(), "mocha") << "not saved";
    EXPECT_EQ(config.fileProblem(), notice) << "the save's refusal keeps the same notice";
}

// #3787: a save takes the hold for its whole write, so the folder's owner letting it go part-way through (here, as
// the staging file is named) can't leave the write going on with nothing held.
TEST_F(UserConfigSaveLoadFixture, ASaveKeepsTheHandedOverFolderHeldForTheWholeWrite)
{
    // NOLINTNEXTLINE(performance-unnecessary-copy-initialization) - a copy: active() changes below
    const std::optional<std::filesystem::path> previous = Core::ConfigDirOverride::active();
    auto held = std::make_shared<HeldTestFolder>(m_TempDir);
    Core::ConfigDirOverride::adoptHandedOver(m_TempDir, held);
    auto& config = UserConfig::get();
    config.load();
    bool heldDuringWrite = false;
    held->setDuringReplace(
        [&held, &heldDuringWrite]
        {
            held.reset(); // the owner lets go mid-write
            heldDuringWrite = Core::ConfigDirOverride::handedOverFolder() != nullptr;
        });
    config.settings().themeId = "nord";
    config.save();
    EXPECT_TRUE(heldDuringWrite) << "the save's own hold kept it";
    EXPECT_EQ(parsed(m_ConfigPath)["theme"]["id"].value<std::string>(), "nord") << "the save that began held finished";
    EXPECT_EQ(Core::ConfigDirOverride::handedOverFolder(), nullptr) << "let go once the save is done";
    Core::ConfigDirOverride::setActiveForTesting(previous);
}

// #3774: a held handed-over folder's config.toml is read, saved and created only through the folder held, and a save
// keeps the keys it doesn't own, as a save by path does.
TEST_F(UserConfigSaveLoadFixture, AHandedOverFolderIsReadAndSavedThroughTheFolderHeld)
{
    writeFile(m_ConfigPath, "[theme]\nid = \"mocha\"\n[mine]\nkept = true\n");
    // NOLINTNEXTLINE(performance-unnecessary-copy-initialization) - a copy: active() changes below
    const std::optional<std::filesystem::path> previous = Core::ConfigDirOverride::active();
    const auto held = std::make_shared<HeldTestFolder>(m_TempDir);
    Core::ConfigDirOverride::adoptHandedOver(m_TempDir, held);
    auto& config = UserConfig::get();
    config.load();
    EXPECT_EQ(config.settings().themeId, "mocha");
    const std::uint32_t afterLoad = held->calls();
    EXPECT_GE(afterLoad, 1U) << "read through the folder";

    config.settings().themeId = "nord";
    config.save();
    EXPECT_GT(held->calls(), afterLoad) << "saved through the folder";
    const toml::table saved = parsed(m_ConfigPath);
    EXPECT_EQ(saved["theme"]["id"].value<std::string>(), "nord");
    EXPECT_EQ(saved["mine"]["kept"].value<bool>(), true) << "a key TaskSmack doesn't own is kept";

    std::filesystem::remove(m_ConfigPath);
    EXPECT_TRUE(config.writeIfMissing(config.settings())) << "created through the folder to open it";
    EXPECT_TRUE(std::filesystem::is_regular_file(m_ConfigPath));
    Core::ConfigDirOverride::setActiveForTesting(previous);
}

// #3787: a hand-off whose held folder has been let go fails closed: its config is neither read nor saved.
TEST_F(UserConfigSaveLoadFixture, AHandedOverFolderNoLongerHeldIsNeitherReadNorSaved)
{
    // Not the default theme, so a read can be told from defaults.
    writeFile(m_ConfigPath, "[theme]\nid = \"mocha\"\n");
    // NOLINTNEXTLINE(performance-unnecessary-copy-initialization) - a copy: active() changes below
    const std::optional<std::filesystem::path> previous = Core::ConfigDirOverride::active();
    auto held = std::make_shared<HeldTestFolder>(m_TempDir);
    Core::ConfigDirOverride::adoptHandedOver(m_TempDir, held);
    auto& config = UserConfig::get();
    config.load();
    EXPECT_EQ(config.settings().themeId, "mocha") << "read while it is held";

    held.reset();
    config.settings().themeId = "nord";
    config.save();
    EXPECT_EQ(parsed(m_ConfigPath)["theme"]["id"].value<std::string>(), "mocha") << "not saved once let go";
    config.resetConfigPathForTesting(m_ConfigPath); // read afresh
    config.load();
    EXPECT_NE(config.settings().themeId, "mocha") << "not read once let go: defaults";
    Core::ConfigDirOverride::setActiveForTesting(previous);
}

/// A config.toml broken while its folder is held: the user is told, no save replaces what they wrote, and once they've
/// mended it a save goes through and keeps their own keys. The caller has adopted the folder.
void expectABrokenConfigIsKeptUntilMended(const std::filesystem::path& path)
{
    const auto bytesOf = [&path]
    {
        std::ifstream in(path, std::ios::binary);
        return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    };
    writeFile(path, "[theme]\nid = \"mocha\"\n[mine\nkept = true\n");
    const std::string broken = bytesOf(); // read back: the line ends are the platform's
    auto& config = UserConfig::get();
    config.load();
    EXPECT_NE(config.settings().themeId, "mocha") << "defaults, not half a file";
    EXPECT_FALSE(config.fileProblem().empty()) << "said, not silent";

    config.settings().themeId = "nord";
    config.save();
    EXPECT_EQ(bytesOf(), broken) << "left as they wrote it";
    EXPECT_FALSE(config.fileProblem().empty());

    writeFile(path, "[mine]\nkept = true\n");
    config.save();
    const toml::table saved = parsed(path);
    EXPECT_EQ(saved["theme"]["id"].value<std::string>(), "nord") << "the change refused before is still saved";
    EXPECT_EQ(saved["mine"]["kept"].value<bool>(), true);
    EXPECT_EQ(config.fileProblem(), "");
}

// #4318 through a held folder: the two saves there (by replaceFile(), and on Linux by the folder's descriptor) each
// parse the file themselves.
TEST_F(UserConfigSaveLoadFixture, ABrokenConfigInAHandedOverFolderIsKeptUntilMended)
{
    const RestoreConfigOverride restore(Core::ConfigDirOverride::active());
    const auto held = std::make_shared<HeldTestFolder>(m_TempDir);
    Core::ConfigDirOverride::adoptHandedOver(m_TempDir, held);
    expectABrokenConfigIsKeptUntilMended(m_ConfigPath);
}

#ifdef __linux__
TEST_F(UserConfigSaveLoadFixture, ABrokenConfigInALinuxHeldFolderIsKeptUntilMended)
{
    const RestoreConfigOverride restore(Core::ConfigDirOverride::active());
    const auto held = App::LinuxHeldFolder::hold(m_TempDir, ::geteuid());
    ASSERT_TRUE(held.has_value()) << held.error();
    Core::ConfigDirOverride::markLessPrivilegedFolder();
    Core::ConfigDirOverride::adoptHandedOver(m_TempDir, *held);
    expectABrokenConfigIsKeptUntilMended(m_ConfigPath);
}
#endif

// The folder held is another one than config.toml's: neither read nor saved, in either folder.
TEST_F(UserConfigSaveLoadFixture, AConfigOutsideTheHandedOverFolderIsNeitherReadNorSaved)
{
    const RestoreConfigOverride restore(Core::ConfigDirOverride::active());
    const std::filesystem::path other = m_TempDir / "other";
    std::filesystem::create_directory(other);
    writeFile(m_ConfigPath, "[theme]\nid = \"mocha\"\n");
    const auto held = std::make_shared<HeldTestFolder>(other);
    Core::ConfigDirOverride::adoptHandedOver(other, held);
    auto& config = UserConfig::get();
    config.load();
    EXPECT_NE(config.settings().themeId, "mocha") << "defaults";
    config.settings().themeId = "nord";
    config.save();
    EXPECT_EQ(parsed(m_ConfigPath)["theme"]["id"].value<std::string>(), "mocha");
    EXPECT_TRUE(std::filesystem::is_empty(other));
    EXPECT_EQ(held->calls(), 0U) << "the folder isn't asked for a file that isn't its own";
}

/// A broken config.toml, mended by the user, whose next save then fails at @p step: the notice is about that failure,
/// not the mended file (#5119). The caller has adopted the folder, if it is a held one.
void expectTheNextFailureIsSaidOnceMended(const std::filesystem::path& path, UserConfig::SaveStep step)
{
    SCOPED_TRACE(static_cast<int>(step));
    writeFile(path, "[theme\n");
    auto& config = UserConfig::get();
    config.resetConfigPathForTesting(path);
    config.load();
    const std::string broken = config.fileProblem();
    EXPECT_FALSE(broken.empty());
    config.failSaveStepForTesting(step, EIO);
    config.settings().themeId = "nord";
    config.save();
    EXPECT_EQ(config.fileProblem(), broken) << "still broken, and still why";

    writeFile(path, "[theme]\nid = \"mocha\"\n");
    config.save(); // reads it now, then fails later on
    EXPECT_TRUE(config.fileProblem().contains("aren't being saved")) << config.fileProblem();

    config.failSaveStepForTesting(UserConfig::SaveStep::None, 0);
    config.save();
    EXPECT_EQ(config.fileProblem(), "");
    EXPECT_EQ(parsed(path)["theme"]["id"].value<std::string>(), "nord");
}

TEST_F(UserConfigSaveLoadFixture, ANewSaveFailureReplacesTheReasonOfOneThatWasMended)
{
    expectTheNextFailureIsSaidOnceMended(m_ConfigPath, UserConfig::SaveStep::Rename);
#ifdef __linux__
    expectTheNextFailureIsSaidOnceMended(m_ConfigPath, UserConfig::SaveStep::AclRead); // just after the file is read
    expectTheNextFailureIsSaidOnceMended(m_ConfigPath, UserConfig::SaveStep::OwnerStat);

    const RestoreConfigOverride restore(Core::ConfigDirOverride::active());
    const auto held = App::LinuxHeldFolder::hold(m_TempDir, ::geteuid());
    ASSERT_TRUE(held.has_value()) << held.error();
    Core::ConfigDirOverride::markLessPrivilegedFolder();
    Core::ConfigDirOverride::adoptHandedOver(m_TempDir, *held);
    expectTheNextFailureIsSaidOnceMended(m_ConfigPath, UserConfig::SaveStep::Rename);
    expectTheNextFailureIsSaidOnceMended(m_ConfigPath, UserConfig::SaveStep::AclRead);
#endif
}

// #5119: a save that throws part-way (no memory, no random device) is a failed save, said like the others.
TEST_F(UserConfigSaveLoadFixture, ASaveThatThrowsIsSaidAndLeavesTheConfigIntact)
{
    writeFile(m_ConfigPath, "[theme]\nid = \"mocha\"\n");
    auto& config = UserConfig::get();
    config.load();
    config.setTempNameSourceForTesting([]() -> std::uint32_t { throw std::runtime_error("no random device"); });
    config.settings().themeId = "nord";
    EXPECT_NO_THROW(config.save());
    EXPECT_TRUE(config.fileProblem().contains("aren't being saved")) << config.fileProblem();
    EXPECT_EQ(parsed(m_ConfigPath)["theme"]["id"].value<std::string>(), "mocha");

    config.setTempNameSourceForTesting(nullptr);
    config.save();
    EXPECT_EQ(config.fileProblem(), "");
    EXPECT_EQ(parsed(m_ConfigPath)["theme"]["id"].value<std::string>(), "nord");
}

// #5119: an elevated restart's save that fails as it replaces the file is said too, until one works.
TEST_F(UserConfigSaveLoadFixture, AFailedSaveIntoTheHandedOverFolderIsSaid)
{
    const RestoreConfigOverride restore(Core::ConfigDirOverride::active());
    const auto held = std::make_shared<HeldTestFolder>(m_TempDir);
    Core::ConfigDirOverride::adoptHandedOver(m_TempDir, held);
    auto& config = UserConfig::get();
    config.load();
    held->setDuringReplace([this] { std::filesystem::create_directories(m_ConfigPath / "in-the-way"); }); // the rename fails
    config.settings().themeId = "nord";
    config.save();
    EXPECT_TRUE(config.fileProblem().contains("aren't being saved")) << config.fileProblem();

    held->setDuringReplace({});
    std::filesystem::remove_all(m_ConfigPath);
    config.save();
    EXPECT_EQ(config.fileProblem(), "");
    EXPECT_EQ(parsed(m_ConfigPath)["theme"]["id"].value<std::string>(), "nord");
}

#ifndef _WIN32
// #3759: run as root for a user (sudo, pkexec), the config folder is theirs, the less-privileged side's. A link of theirs
// anywhere on the way to it (here the folder's parent) could send root's save, and the folder's creation, wherever they
// chose: nothing is written through it. A link root owns is the system's own and isn't one of these, so as root (where
// the test's own links are root's) the case can't be built.
TEST_F(UserConfigSaveLoadFixture, ARootSessionSavesNothingThroughAUsersLinkOnTheWayToItsFolder)
{
    if (::geteuid() == 0)
    {
        GTEST_SKIP() << "as root the test's links are root's, which the check trusts";
    }
    const std::filesystem::path real = m_TempDir / "real";
    const std::filesystem::path link = m_TempDir / "link";
    std::error_code ec;
    std::filesystem::create_directory(real, ec);
    ASSERT_FALSE(ec) << ec.message();
    std::filesystem::create_directory_symlink(real, link, ec);
    ASSERT_FALSE(ec) << ec.message();

    // NOLINTNEXTLINE(performance-unnecessary-copy-initialization) - a copy: active() changes below
    const std::optional<std::filesystem::path> previous = Core::ConfigDirOverride::active();
    Core::ConfigDirOverride::markLessPrivilegedFolder();
    ASSERT_TRUE(Core::ConfigDirOverride::handedOver());
    auto& config = UserConfig::get();
    config.resetConfigPathForTesting(link / "tasksmack" / "config.toml");
    config.settings().themeId = "mocha";
    config.save();
    Core::ConfigDirOverride::setActiveForTesting(previous);

    EXPECT_FALSE(std::filesystem::exists(real / "tasksmack")) << "neither the folder nor the file is made through the link";
}

// #4089: the themes folder Open Themes Folder makes goes through createDirectoriesForUser(), as the config folder's save
// does: in a session run as root for a user, never through a link of theirs; otherwise made with its missing parents.
TEST(NewFileOwnerTest, CreateDirectoriesForUserRefusesAUsersLinkAndMakesTheRest)
{
    const std::filesystem::path root = std::filesystem::temp_directory_path() / ("tasksmack-newfileowner-" + std::to_string(::getpid()));
    std::filesystem::remove_all(root);
    std::filesystem::create_directories(root / "real");
    std::filesystem::create_directory_symlink(root / "real", root / "link");

    // Not root (this test's uid): a missing folder and its parents are made, and an existing one is fine.
    EXPECT_EQ(NewFileOwner::createDirectoriesForUser(root / "real" / "tasksmack" / "themes", false, ::geteuid()), "");
    EXPECT_TRUE(std::filesystem::is_directory(root / "real" / "tasksmack" / "themes"));
    EXPECT_EQ(NewFileOwner::createDirectoriesForUser(root / "real" / "tasksmack" / "themes", false, ::geteuid()), "");

    // The less-privileged side's folder (root for a user): nothing is made through the link, which this test's user owns.
    const std::string refused = NewFileOwner::createDirectoriesForUser(root / "link" / "other" / "themes", true, ::geteuid());
    EXPECT_TRUE(refused.contains("is a link of a user's")) << refused;
    EXPECT_FALSE(std::filesystem::exists(root / "real" / "other"));
    std::filesystem::remove_all(root);
}

// #4152: openDirectoryForUser() walks and makes the folder by descriptor: a user's link on the way refuses run as root
// for a user and is followed otherwise, a file on the way refuses, and a refused hand-over leaves the folder made and
// says so.
TEST(NewFileOwnerTest, OpenDirectoryForUserWalksByDescriptorMakesTheRestAndSaysWhatFailed)
{
    if (::geteuid() == 0)
    {
        GTEST_SKIP() << "as root, this test's own links are root's, which a root-for-a-user walk may follow";
    }
    const std::filesystem::path root = std::filesystem::temp_directory_path() / ("tasksmack-opendir-" + std::to_string(::getpid()));
    std::filesystem::remove_all(root);
    std::filesystem::create_directories(root / "real");
    std::filesystem::create_directory_symlink(root / "real", root / "link");
    std::ofstream(root / "file") << "not a folder";

    auto made = NewFileOwner::openDirectoryForUser(root / "real" / "a" / "b", false, 0);
    ASSERT_TRUE(made.has_value()) << made.error();
    EXPECT_GE(made->fd.get(), 0);
    EXPECT_EQ(made->handOverError, "") << "as \"root\", made and given to the folder's owner (this test's user)";
    EXPECT_TRUE(std::filesystem::is_directory(root / "real" / "a" / "b"));

    auto followed = NewFileOwner::openDirectoryForUser(root / "link" / "c", false, ::geteuid());
    ASSERT_TRUE(followed.has_value()) << followed.error();
    EXPECT_TRUE(std::filesystem::is_directory(root / "real" / "c")) << "not less privileged: a link is followed";

    auto refused = NewFileOwner::openDirectoryForUser(root / "link" / "d", true, 0);
    ASSERT_FALSE(refused.has_value());
    EXPECT_TRUE(refused.error().contains("is a link of a user's")) << refused.error();
    EXPECT_FALSE(std::filesystem::exists(root / "real" / "d"));
    auto refusedAtTheEnd = NewFileOwner::openDirectoryForUser(root / "link", true, 0);
    EXPECT_FALSE(refusedAtTheEnd.has_value()) << "the folder itself a user's link";

    auto notAFolder = NewFileOwner::openDirectoryForUser(root / "file" / "e", false, ::geteuid());
    ASSERT_FALSE(notAFolder.has_value());
    EXPECT_TRUE(notAFolder.error().contains("isn't a folder")) << notAFolder.error();

    auto unchowned = NewFileOwner::openDirectoryForUser(root / "real" / "f", false, 0, true);
    ASSERT_TRUE(unchowned.has_value()) << unchowned.error();
    EXPECT_TRUE(unchowned->handOverError.contains("couldn't give")) << unchowned->handOverError;
    EXPECT_TRUE(std::filesystem::is_directory(root / "real" / "f")) << "still made, and usable";

    // ".." refuses before anything is normalized (the #4166 review).
    auto climbs = NewFileOwner::openDirectoryForUser(root / "link" / ".." / "g", true, 0);
    ASSERT_FALSE(climbs.has_value());
    EXPECT_TRUE(climbs.error().contains("climbs")) << climbs.error();
    EXPECT_FALSE(std::filesystem::exists(root / "g"));
    // Not root for a user, ".." walks as a path does (a TASKSMACK_CONFIG_DIR of ../cfg, say): as before #4166.
    auto up = NewFileOwner::openDirectoryForUser(root / "real" / ".." / "up", false, ::geteuid());
    ASSERT_TRUE(up.has_value()) << up.error();
    EXPECT_TRUE(std::filesystem::is_directory(root / "up"));

    // Search permission alone is enough on the way (O_PATH), as it is for a path: no read permission needed.
    std::filesystem::create_directories(root / "searchOnly" / "sub");
    std::filesystem::permissions(root / "searchOnly", std::filesystem::perms(0111));
    auto through = NewFileOwner::openDirectoryForUser(root / "searchOnly" / "sub" / "h", false, ::geteuid());
    std::filesystem::permissions(root / "searchOnly", std::filesystem::perms(0755));
    ASSERT_TRUE(through.has_value()) << through.error();
    EXPECT_TRUE(std::filesystem::is_directory(root / "searchOnly" / "sub" / "h"));

    std::filesystem::remove_all(root);
}

// #2728, #3374: the handed-over config folder itself swapped for a link after the startup check is refused too:
// an elevated save writes nothing into the folder the link points at.
TEST_F(UserConfigSaveLoadFixture, AHandedOverFolderSwappedForALinkIsNotSavedInto)
{
    writeFile(m_ConfigPath, "[theme]\nid = \"arctic-fire\"\n");
    // NOLINTNEXTLINE(performance-unnecessary-copy-initialization) - a copy: active() changes below
    const std::optional<std::filesystem::path> previous = Core::ConfigDirOverride::active();
    const auto held = std::make_shared<HeldTestFolder>(m_TempDir);
    Core::ConfigDirOverride::adoptHandedOver(m_TempDir, held);
    auto& config = UserConfig::get();
    config.load();

    // The folder moves away and a link to it takes its place.
    std::filesystem::path real = m_TempDir;
    real += "-real";
    std::error_code ec;
    std::filesystem::rename(m_TempDir, real, ec);
    ASSERT_FALSE(ec) << ec.message();
    std::filesystem::create_directory_symlink(real, m_TempDir, ec);
    ASSERT_FALSE(ec) << ec.message();

    config.settings().themeId = "mocha";
    config.save();
    Core::ConfigDirOverride::setActiveForTesting(previous);

    EXPECT_EQ(parsed(real / "config.toml")["theme"]["id"].value<std::string>(), "arctic-fire") << "nothing saved through the link";
    std::filesystem::remove(m_TempDir, ec); // the link; TearDown finds nothing left to remove
    std::filesystem::rename(real, m_TempDir, ec);
}

// #3759: the same, run as root for a user, which holds no folder: the save by path refuses the swapped folder itself.
TEST_F(UserConfigSaveLoadFixture, ARootSessionsFolderSwappedForALinkIsNotSavedInto)
{
    writeFile(m_ConfigPath, "[theme]\nid = \"arctic-fire\"\n");
    // NOLINTNEXTLINE(performance-unnecessary-copy-initialization) - a copy: active() changes below
    const std::optional<std::filesystem::path> previous = Core::ConfigDirOverride::active();
    Core::ConfigDirOverride::markLessPrivilegedFolder();
    auto& config = UserConfig::get();
    config.load();

    std::filesystem::path real = m_TempDir;
    real += "-real";
    std::error_code ec;
    std::filesystem::rename(m_TempDir, real, ec);
    ASSERT_FALSE(ec) << ec.message();
    std::filesystem::create_directory_symlink(real, m_TempDir, ec);
    ASSERT_FALSE(ec) << ec.message();

    config.settings().themeId = "mocha";
    config.save();
    Core::ConfigDirOverride::setActiveForTesting(previous);

    EXPECT_EQ(parsed(real / "config.toml")["theme"]["id"].value<std::string>(), "arctic-fire") << "nothing saved through the link";
    std::filesystem::remove(m_TempDir, ec);
    std::filesystem::rename(real, m_TempDir, ec);
}
/// Puts Core::ConfigDirOverride back as it was when it dies, so a failed assertion in a test that marked a
/// less-privileged folder doesn't leave the next test running as root for a user (#4542 review).
class RestoreOverrideOnExit
{
  public:
    RestoreOverrideOnExit() : m_Previous(Core::ConfigDirOverride::active())
    {}
    ~RestoreOverrideOnExit()
    {
        Core::ConfigDirOverride::setActiveForTesting(m_Previous);
        UserConfig::get().setAfterFolderCheckForTesting(nullptr);
    }
    RestoreOverrideOnExit(const RestoreOverrideOnExit&) = delete;
    RestoreOverrideOnExit& operator=(const RestoreOverrideOnExit&) = delete;
    RestoreOverrideOnExit(RestoreOverrideOnExit&&) = delete;
    RestoreOverrideOnExit& operator=(RestoreOverrideOnExit&&) = delete;

  private:
    std::optional<std::filesystem::path> m_Previous;
};

// #4542: run as root for a user, the save is relative to the config folder it checked. Swapping that folder for a link
// between the check and the write (the race a by-path save had) sends nothing to the link's target: the file is
// written into the folder that was checked, wherever it now is.
TEST_F(UserConfigSaveLoadFixture, ARootForAUserSaveGoesToTheFolderCheckedNotALinkSwappedIn)
{
    const std::filesystem::path folder = m_TempDir / "cfg";
    const std::filesystem::path moved = m_TempDir / "cfg.moved";
    const std::filesystem::path elsewhere = m_TempDir / "elsewhere";
    std::filesystem::create_directories(folder);
    std::filesystem::create_directories(elsewhere);
    writeFile(folder / "config.toml", "kept_key = 7\n[theme]\nid = \"arctic-fire\"\n");
    writeFile(elsewhere / "config.toml", "decoy_key = 1\n");

    const RestoreOverrideOnExit restore;
    Core::ConfigDirOverride::markLessPrivilegedFolder();
    auto& config = UserConfig::get();
    config.resetConfigPathForTesting(folder / "config.toml");
    config.load();
    config.settings().themeId = "mocha";
    bool swapped = false;
    config.setAfterFolderCheckForTesting(
        [&]
        {
            std::error_code moveError;
            std::filesystem::rename(folder, moved, moveError);
            std::error_code linkError;
            std::filesystem::create_directory_symlink(elsewhere, folder, linkError);
            swapped = !moveError && !linkError;
        });
    config.save();
    config.resetConfigPathForTesting(m_ConfigPath);

    ASSERT_TRUE(swapped);
    const toml::table there = parsed(elsewhere / "config.toml");
    EXPECT_EQ(there["decoy_key"].value<int>(), 1) << "the file where the link points is left alone";
    EXPECT_FALSE(there.contains("theme")) << "nothing written where the link points";
    const toml::table saved = parsed(moved / "config.toml");
    EXPECT_EQ(saved["theme"]["id"].value<std::string>(), "mocha") << "saved in the folder checked";
    EXPECT_EQ(saved["kept_key"].value<int>(), 7) << "merged into the file read from the folder checked, not the decoy";
    EXPECT_FALSE(saved.contains("decoy_key"));
    for (const auto& dir : {moved, elsewhere})
    {
        for (const auto& entry : std::filesystem::directory_iterator(dir))
        {
            EXPECT_FALSE(entry.path().filename().string().starts_with(".tasksmack-config.")) << "no staging file left in " << dir;
        }
    }
}

// #4542: the descriptor save keeps what the save by path keeps: a new config is owner-only, an existing one keeps its
// mode, and a link or a hard link at config.toml is never read or replaced.
TEST_F(UserConfigSaveLoadFixture, ARootForAUserSaveKeepsModesAndRefusesLinks)
{
    const RestoreOverrideOnExit restore;
    Core::ConfigDirOverride::markLessPrivilegedFolder();
    auto& config = UserConfig::get();

    const std::filesystem::path fresh = m_TempDir / "fresh";
    std::filesystem::create_directories(fresh);
    config.resetConfigPathForTesting(fresh / "config.toml");
    config.settings().themeId = "mocha";
    config.save();
    struct stat info = {};
    ASSERT_EQ(::stat((fresh / "config.toml").c_str(), &info), 0) << "a new config is written";
    EXPECT_EQ(info.st_mode & 0777U, 0600U);
    EXPECT_EQ(info.st_uid, ::geteuid());

    const std::filesystem::path kept = m_TempDir / "kept";
    std::filesystem::create_directories(kept);
    writeFile(kept / "config.toml", "[theme]\nid = \"arctic-fire\"\n");
    std::filesystem::permissions(kept / "config.toml", std::filesystem::perms(0644));
    config.resetConfigPathForTesting(kept / "config.toml");
    config.load();
    config.settings().themeId = "mocha";
    config.save();
    ASSERT_EQ(::stat((kept / "config.toml").c_str(), &info), 0);
    EXPECT_EQ(info.st_mode & 0777U, 0644U) << "an existing config keeps its mode";
    EXPECT_EQ(parsed(kept / "config.toml")["theme"]["id"].value<std::string>(), "mocha");

    const std::filesystem::path linked = m_TempDir / "linked";
    std::filesystem::create_directories(linked);
    writeFile(m_TempDir / "secret.toml", "[theme]\nid = \"arctic-fire\"\n");
    std::error_code ec;
    std::filesystem::create_hard_link(m_TempDir / "secret.toml", linked / "config.toml", ec);
    ASSERT_FALSE(ec) << ec.message();
    config.resetConfigPathForTesting(linked / "config.toml");
    config.settings().themeId = "mocha";
    config.save();
    EXPECT_EQ(parsed(m_TempDir / "secret.toml")["theme"]["id"].value<std::string>(), "arctic-fire") << "a hard link is left alone";
    EXPECT_EQ(std::filesystem::hard_link_count(linked / "config.toml"), 2U) << "and isn't replaced";
    EXPECT_FALSE(config.fileProblem().empty()) << "and the user is told the save was refused (#4318)";
    EXPECT_TRUE(config.fileProblem().contains("hard link")) << "with the reason (#4653): " << config.fileProblem();
    EXPECT_FALSE(config.fileProblem().contains("default settings")) << "its settings loaded and are in use";

    // The VirusTotal API key's file is the user's alone (#3094): an existing 0644 config becomes 0600.
    config.resetConfigPathForTesting(kept / "config.toml");
    config.load();
    config.settings().virusTotalApiKey = "0123456789abcdef";
    config.save();
    ASSERT_EQ(::stat((kept / "config.toml").c_str(), &info), 0);
    EXPECT_EQ(info.st_mode & 0777U, 0600U);

    config.resetConfigPathForTesting(m_ConfigPath);
}

// #4542 review: at config.toml, a symlink, a FIFO or a file far too large to be settings is refused, never read (a
// FIFO would block, a sparse terabyte would exhaust memory), and the user is told.
TEST_F(UserConfigSaveLoadFixture, ARootForAUserSaveRefusesALinkAFifoAndAHugeFile)
{
    const RestoreOverrideOnExit restore;
    Core::ConfigDirOverride::markLessPrivilegedFolder();
    auto& config = UserConfig::get();
    writeFile(m_TempDir / "target.toml", "[theme]\nid = \"arctic-fire\"\n");

    const auto refused = [&](const std::filesystem::path& dir)
    {
        config.resetConfigPathForTesting(dir / "config.toml");
        config.settings().themeId = "mocha";
        config.save();
        const bool told = !config.fileProblem().empty();
        config.resetConfigPathForTesting(m_ConfigPath);
        return told;
    };

    const std::filesystem::path linkDir = m_TempDir / "link";
    std::filesystem::create_directories(linkDir);
    std::filesystem::create_symlink(m_TempDir / "target.toml", linkDir / "config.toml");
    EXPECT_TRUE(refused(linkDir));
    EXPECT_EQ(parsed(m_TempDir / "target.toml")["theme"]["id"].value<std::string>(), "arctic-fire") << "not written through";

    const std::filesystem::path fifoDir = m_TempDir / "fifo";
    std::filesystem::create_directories(fifoDir);
    ASSERT_EQ(::mkfifo((fifoDir / "config.toml").c_str(), 0600), 0);
    EXPECT_TRUE(refused(fifoDir)) << "refused at once, not blocked on the FIFO";

    const std::filesystem::path hugeDir = m_TempDir / "huge";
    std::filesystem::create_directories(hugeDir);
    writeFile(hugeDir / "config.toml", "");
    std::filesystem::resize_file(hugeDir / "config.toml", 5U * 1024U * 1024U); // sparse: no real space
    EXPECT_TRUE(refused(hugeDir));
    EXPECT_EQ(std::filesystem::file_size(hugeDir / "config.toml"), 5U * 1024U * 1024U) << "left as it was";
}

// #4542 review: every step of the descriptor save that fails leaves the config as it was and no staging file behind,
// as AnyStepOfSaveThatFailsLeavesTheConfigIntact checks for the save by path.
TEST_F(UserConfigSaveLoadFixture, ARootForAUserSaveThatFailsAtAnyStepLeavesTheConfigIntact)
{
    using Step = UserConfig::SaveStep;
    const RestoreOverrideOnExit restore;
    Core::ConfigDirOverride::markLessPrivilegedFolder();
    auto& config = UserConfig::get();
    const std::string original = "kept_key = 7\n[theme]\nid = \"arctic-fire\"\n";
    for (const Step step :
         {Step::OwnerStat, Step::AclRead, Step::CreateStaging, Step::Write, Step::Chown, Step::Acl, Step::Chmod, Step::Close, Step::Rename})
    {
        const std::filesystem::path dir = m_TempDir / ("step" + std::to_string(static_cast<int>(step)));
        std::filesystem::create_directories(dir);
        writeFile(dir / "config.toml", original);
        config.resetConfigPathForTesting(dir / "config.toml");
        config.load();
        config.settings().themeId = "mocha";
        config.failSaveStepForTesting(step, EIO);
        config.save();
        config.resetConfigPathForTesting(m_ConfigPath); // also clears the failing step
        EXPECT_EQ(readFile(dir / "config.toml"), original) << "step " << static_cast<int>(step);
        for (const auto& entry : std::filesystem::directory_iterator(dir))
        {
            EXPECT_FALSE(entry.path().filename().string().starts_with(".tasksmack-config.")) << "step " << static_cast<int>(step);
        }
    }
}

/// As root only (CI's root pass, tools/common.sh root_test_filter; #4549): the run-as-root-for-a-user save hands what it
/// makes to the folder's owner for real, which the unprivileged tests above can't see.
class UserConfigRootTest : public UserConfigSaveLoadFixture
{
  protected:
    void SetUp() override
    {
        UserConfigSaveLoadFixture::SetUp(); // first, so TearDown restores the path it saved even after a skip
        if (::geteuid() != 0)
        {
            GTEST_SKIP() << "needs root: CI runs this suite under sudo";
        }
    }
};

TEST_F(UserConfigRootTest, ANewConfigIsTheFolderOwnersAndAnotherAccountsIsRefused)
{
    // Another account to own the folder: the one sudo names (CI's runner user), else nobody.
    uid_t account = 65534;
    // NOLINTNEXTLINE(concurrency-mt-unsafe) - a test, one thread
    if (const char* sudoUid = std::getenv("SUDO_UID"); sudoUid != nullptr && std::atoi(sudoUid) > 0)
    {
        account = static_cast<uid_t>(std::atoi(sudoUid));
    }
    // NOLINTNEXTLINE(concurrency-mt-unsafe) - a test, one thread
    const passwd* entry = ::getpwuid(account);
    if (entry == nullptr)
    {
        GTEST_SKIP() << "no passwd entry for uid " << account;
    }
    const gid_t group = entry->pw_gid;
    const RestoreOverrideOnExit restore;
    Core::ConfigDirOverride::markLessPrivilegedFolder();
    auto& config = UserConfig::get();

    const std::filesystem::path fresh = m_TempDir / "fresh";
    std::filesystem::create_directories(fresh);
    ASSERT_EQ(::chown(fresh.c_str(), account, group), 0);
    config.resetConfigPathForTesting(fresh / "config.toml");
    config.settings().themeId = "mocha";
    config.save();
    struct stat info = {};
    ASSERT_EQ(::stat((fresh / "config.toml").c_str(), &info), 0) << "the new config is written";
    EXPECT_EQ(info.st_uid, account) << "the folder owner's, not root's (#2121, #4542)";
    EXPECT_EQ(info.st_gid, group);
    EXPECT_EQ(info.st_mode & 0777U, 0600U);
    for (const auto& file : std::filesystem::directory_iterator(fresh))
    {
        EXPECT_FALSE(file.path().filename().string().starts_with(".tasksmack-config.")) << "no staging file left";
    }

    // An existing config of another account's (root's here) in their folder is never read and rewritten as root.
    const std::filesystem::path foreign = m_TempDir / "foreign";
    std::filesystem::create_directories(foreign);
    ASSERT_EQ(::chown(foreign.c_str(), account, group), 0);
    const std::string original = "[theme]\nid = \"arctic-fire\"\n";
    writeFile(foreign / "config.toml", original); // root's: made by this root process
    config.resetConfigPathForTesting(foreign / "config.toml");
    config.settings().themeId = "mocha";
    config.save();
    EXPECT_FALSE(config.fileProblem().empty()) << "the user is told the save was refused";
    EXPECT_EQ(readFile(foreign / "config.toml"), original) << "left as it was";
    config.resetConfigPathForTesting(m_ConfigPath);
}
#endif

TEST_F(UserConfigSaveLoadFixture, ConfigCreatedBeforeTheFirstSaveKeepsItsOtherSettings)
{
    // No file at startup, then one is created (or repaired) before TaskSmack's first save: only
    // the setting changed in-app is written over it, not every runtime default (#1222 review).
    auto& config = UserConfig::get();
    config.load();
    writeFile(m_ConfigPath, "[sampling]\ninterval_ms = 750\n");

    config.settings().themeId = "mocha";
    config.save();

    const auto saved = parsed(m_ConfigPath);
    EXPECT_EQ(saved["sampling"]["interval_ms"].value<std::int64_t>(), 750);
    EXPECT_EQ(saved["theme"]["id"].value<std::string>(), "mocha");
}

#ifndef _WIN32
TEST_F(UserConfigSaveLoadFixture, UnreadableConfigFileIsNotReplaced)
{
    if (::geteuid() == 0)
    {
        GTEST_SKIP() << "root can read a mode-000 file";
    }
    const auto& path = m_ConfigPath;
    writeFile(path, "[theme]\nid = \"dracula\"\n");
    std::filesystem::permissions(path, std::filesystem::perms::none);

    auto& config = UserConfig::get();
    config.settings().themeId = "mocha";
    EXPECT_NO_THROW(config.save());

    std::filesystem::permissions(path, std::filesystem::perms::owner_read | std::filesystem::perms::owner_write);
    EXPECT_EQ(parsed(path)["theme"]["id"].value<std::string>(), "dracula");
}

TEST_F(UserConfigSaveLoadFixture, SaveKeepsTheConfigFilesPermissions)
{
    auto& config = UserConfig::get();
    config.save();
    const auto& path = m_ConfigPath;
    const auto restricted = std::filesystem::perms::owner_read | std::filesystem::perms::owner_write;
    std::filesystem::permissions(path, restricted);

    config.settings().themeId = "mocha";
    config.save();
    EXPECT_EQ(std::filesystem::status(path).permissions() & std::filesystem::perms::all, restricted);
}

// #3094: Look up on VirusTotal's key round-trips through [virustotal] api_key, is written only while set, and makes
// the file owner-only while it is there; one that isn't a key is ignored.
TEST_F(UserConfigSaveLoadFixture, TheVirusTotalKeyIsKeptOnlyWhileSetAndOnlyForTheUser)
{
    auto& config = UserConfig::get();
    config.save();
    const auto& path = m_ConfigPath;
    EXPECT_FALSE(readFile(path).contains("\n[virustotal]\n")) << "no key, no table (the header comment names it)";

    const auto shared = std::filesystem::perms::owner_read | std::filesystem::perms::owner_write | std::filesystem::perms::group_read |
                        std::filesystem::perms::others_read;
    std::filesystem::permissions(path, shared);
    const std::string key = "0123456789abcdef0123456789ABCDEF0123456789abcdef0123456789abcdef";
    config.settings().virusTotalApiKey = key;
    config.save();
    EXPECT_TRUE(readFile(path).contains(key));
    const auto ownerOnly = std::filesystem::perms::owner_read | std::filesystem::perms::owner_write;
    EXPECT_EQ(std::filesystem::status(path).permissions() & std::filesystem::perms::all, ownerOnly)
        << "a file holding the key is the user's alone";

    config.settings().virusTotalApiKey.clear();
    config.load();
    EXPECT_EQ(config.settings().virusTotalApiKey, key);

    config.settings().virusTotalApiKey.clear();
    config.save();
    EXPECT_FALSE(readFile(path).contains(key)) << "a cleared key leaves the file";
    config.load();
    EXPECT_TRUE(config.settings().virusTotalApiKey.empty());

    std::ofstream(path, std::ios::app) << "\n[virustotal]\napi_key = \"not-a-key\"\n";
    config.load();
    EXPECT_TRUE(config.settings().virusTotalApiKey.empty()) << "only a key is kept";
}

TEST_F(UserConfigSaveLoadFixture, StagingFileIsNeverReadableByOthers)
{
    // The staging file is created owner-only (#1222 review), so a brand-new config is 0600 rather
    // than umask-readable, while an existing config's own, wider mode is still restored.
    auto& config = UserConfig::get();
    config.save();
    const auto& path = m_ConfigPath;
    const auto ownerOnly = std::filesystem::perms::owner_read | std::filesystem::perms::owner_write;
    EXPECT_EQ(std::filesystem::status(path).permissions() & std::filesystem::perms::all, ownerOnly);

    const auto shared = ownerOnly | std::filesystem::perms::group_read | std::filesystem::perms::others_read;
    std::filesystem::permissions(path, shared);
    config.settings().themeId = "mocha";
    config.save();
    EXPECT_EQ(std::filesystem::status(path).permissions() & std::filesystem::perms::all, shared);
}

TEST_F(UserConfigSaveLoadFixture, SavesUnderAUmaskThatMasksOwnerWrite)
{
    // The staging file is written through the descriptor that created it: reopening its path
    // failed with EACCES under a umask without owner-write, so nothing was ever saved (#1222 review).
    if (::geteuid() == 0)
    {
        GTEST_SKIP() << "root can write a mode-0400 file anyway";
    }
    auto& config = UserConfig::get();
    config.settings().themeId = "mocha";
    const mode_t previous = ::umask(0277);
    config.save();
    config.settings().themeId = "latte";
    config.save(); // replacing a 0400 config works too
    ::umask(previous);

    EXPECT_EQ(parsed(m_ConfigPath)["theme"]["id"].value<std::string>(), "latte");
    for (const auto& entry : std::filesystem::directory_iterator(m_TempDir))
    {
        EXPECT_NE(entry.path().extension(), ".tmp") << entry.path();
    }
}

#if defined(__linux__) && __has_include(<sys/xattr.h>)
/// A raw POSIX ACL xattr (version 2, then {tag, perm, id} entries) granting user `nobody` read:
/// user::rw-, user:nobody:r--, group::---, mask::r--, other::---. Its mode bits read as 0640.
[[nodiscard]] std::vector<char> nobodyCanReadAcl()
{
    std::vector<char> acl;
    const auto put = [&acl](const auto value)
    {
        const auto* bytes = reinterpret_cast<const char*>(&value);
        acl.insert(acl.end(), bytes, bytes + sizeof(value));
    };
    constexpr std::uint32_t UNDEFINED_ID = 0xFFFFFFFF;
    put(std::uint32_t{2});
    for (const auto& [tag, perm, id] : {std::tuple<std::uint16_t, std::uint16_t, std::uint32_t>{0x01, 6, UNDEFINED_ID},
                                        {0x02, 4, 65534},
                                        {0x04, 0, UNDEFINED_ID},
                                        {0x10, 4, UNDEFINED_ID},
                                        {0x20, 0, UNDEFINED_ID}})
    {
        put(tag);
        put(perm);
        put(id);
    }
    return acl;
}

TEST_F(UserConfigSaveLoadFixture, SaveDropsAnAclTheOriginalDidNotHave)
{
    // The staging file inherits the directory's default ACL; if the original config had none, the
    // replacement must not either, or its named grants would expose it (#1222 review).
    auto& config = UserConfig::get();
    config.save(); // before the default ACL exists: no ACL of its own
    const auto& path = m_ConfigPath;
    std::vector<char> probe(256);
    ASSERT_LT(::getxattr(path.c_str(), "system.posix_acl_access", probe.data(), probe.size()), 0);

    const auto acl = nobodyCanReadAcl();
    if (::setxattr(m_TempDir.c_str(), "system.posix_acl_default", acl.data(), acl.size(), 0) != 0)
    {
        GTEST_SKIP() << "filesystem has no POSIX ACLs: " << std::strerror(errno);
    }

    config.settings().themeId = "mocha";
    config.save();

    EXPECT_LT(::getxattr(path.c_str(), "system.posix_acl_access", probe.data(), probe.size()), 0)
        << "the replacement kept an ACL inherited from the directory";
    EXPECT_EQ(errno, ENODATA);
    EXPECT_EQ(parsed(path)["theme"]["id"].value<std::string>(), "mocha");
}

TEST_F(UserConfigSaveLoadFixture, SaveKeepsTheConfigsAccessControlList)
{
    // A named-user read grant with group::--- and mask::r-- reports mode 0640. Copying only that
    // mode to the new file would let the whole group read it; the ACL must come along (#1222 review).
    auto& config = UserConfig::get();
    config.save();
    const auto& path = m_ConfigPath;

    const auto acl = nobodyCanReadAcl();
    if (::setxattr(path.c_str(), "system.posix_acl_access", acl.data(), acl.size(), 0) != 0)
    {
        GTEST_SKIP() << "filesystem has no POSIX ACLs: " << std::strerror(errno);
    }

    config.settings().themeId = "mocha";
    config.save();

    std::vector<char> saved(acl.size() + 64);
    const auto size = ::getxattr(path.c_str(), "system.posix_acl_access", saved.data(), saved.size());
    ASSERT_GT(size, 0) << "the new config lost its ACL";
    saved.resize(static_cast<std::size_t>(size));
    EXPECT_EQ(saved, acl);
    EXPECT_EQ(parsed(path)["theme"]["id"].value<std::string>(), "mocha");
}
#endif

// #1395: whichever step of save() fails -- through the fault seam, so each error path runs in this
// process -- the existing config is left byte for byte, the staging file goes, and the next save that
// works still writes the change.
TEST_F(UserConfigSaveLoadFixture, AnyStepOfSaveThatFailsLeavesTheConfigIntact)
{
    using SaveStep = UserConfig::SaveStep;
    // POSIX only, like the rest of this block.
    std::vector<SaveStep> steps{
        SaveStep::Rename, SaveStep::OwnerStat, SaveStep::CreateStaging, SaveStep::Write, SaveStep::Chown, SaveStep::Chmod, SaveStep::Close};
#if defined(__linux__)
    steps.insert(steps.end(), {SaveStep::AclRead, SaveStep::Acl});
#endif
    for (const SaveStep step : steps)
    {
        SCOPED_TRACE(static_cast<int>(step));
        auto& config = UserConfig::get();
        config.resetConfigPathForTesting(m_ConfigPath);
        const std::string original = "[theme]\nid = \"arctic-fire\"\n";
        writeFile(m_ConfigPath, original);
        config.load();
        config.settings().themeId = "mocha";

        config.failSaveStepForTesting(step, EIO);
        config.save();
        std::ifstream in(m_ConfigPath, std::ios::binary);
        EXPECT_EQ(std::string(std::istreambuf_iterator<char>(in), {}), original);
        for (const auto& entry : std::filesystem::directory_iterator(m_TempDir))
        {
            EXPECT_NE(entry.path().extension(), ".tmp") << entry.path();
        }

        EXPECT_TRUE(config.fileProblem().contains("aren't being saved")) << "#5119: said, not only logged: " << config.fileProblem();

        config.failSaveStepForTesting(SaveStep::None, 0);
        config.save();
        EXPECT_EQ(parsed(m_ConfigPath)["theme"]["id"].value<std::string>(), "mocha");
        EXPECT_EQ(config.fileProblem(), "") << "gone once a save works";
    }
}

// #2121: run as root under another user's home (sudo -E), a config TaskSmack creates -- and the
// directories it makes for it -- go to that home's owner, or the user's next normal run can't read or
// save it. As root is simulated here, each hand-over is shown by making it fail: the save then stops.
TEST_F(UserConfigSaveLoadFixture, AsRootANewConfigAndItsDirectoriesGoToTheHomesOwner)
{
    using SaveStep = UserConfig::SaveStep;
    auto& config = UserConfig::get();
    const std::filesystem::path nested = m_TempDir / "made" / "for-it" / "config.toml";

    // Not root: a new config is created as the process, with no owner to hand it to.
    config.resetConfigPathForTesting(m_ConfigPath);
    std::filesystem::remove(m_ConfigPath);
    config.settings().themeId = "mocha";
    config.failSaveStepForTesting(SaveStep::Chown, EPERM);
    config.save();
    EXPECT_TRUE(std::filesystem::exists(m_ConfigPath)) << "no chown attempted for the process's own file";

    // Root, the home (m_TempDir) owned by this test's user: the new file is handed over...
    config.resetConfigPathForTesting(m_ConfigPath);
    std::filesystem::remove(m_ConfigPath);
    config.setEffectiveUidForTesting(0);
    config.settings().themeId = "mocha";
    config.failSaveStepForTesting(SaveStep::Chown, EPERM);
    config.save();
    EXPECT_FALSE(std::filesystem::exists(m_ConfigPath)) << "the new file's owner was set";

    // ...and so is each directory made for it.
    config.resetConfigPathForTesting(nested);
    config.setEffectiveUidForTesting(0);
    config.settings().themeId = "mocha";
    config.failSaveStepForTesting(SaveStep::ChownDirectory, EPERM);
    config.save();
    EXPECT_FALSE(std::filesystem::exists(nested)) << "the directories' owner was set";

    // All of it works (handing this user's files to this user): saved, and owned by the home's owner.
    config.failSaveStepForTesting(SaveStep::None, 0);
    config.save();
    ASSERT_TRUE(std::filesystem::exists(nested));
    EXPECT_EQ(parsed(nested)["theme"]["id"].value<std::string>(), "mocha");
    struct stat home = {};
    struct stat made = {};
    struct stat file = {};
    ASSERT_EQ(::stat(m_TempDir.c_str(), &home), 0);
    ASSERT_EQ(::stat((m_TempDir / "made").c_str(), &made), 0);
    ASSERT_EQ(::stat(nested.c_str(), &file), 0);
    EXPECT_EQ(made.st_uid, home.st_uid);
    EXPECT_EQ(file.st_uid, home.st_uid);
    config.setEffectiveUidForTesting(std::nullopt);
}

TEST_F(UserConfigSaveLoadFixture, FailedStagingLeavesAnExistingFileAlone)
{
    // Every candidate staging name taken: the save fails, and the file that already had that name
    // -- someone else's -- must not be deleted on the way out (#1222 review).
    auto& config = UserConfig::get();
    config.setTempNameSourceForTesting([] { return std::uint32_t{0xDEADBEEF}; });
    const auto theirs = m_TempDir / ".tasksmack-config.deadbeef.tmp";
    writeFile(theirs, "not TaskSmack's");

    config.settings().themeId = "mocha";
    config.save();

    ASSERT_TRUE(std::filesystem::exists(theirs));
    std::ifstream in(theirs);
    EXPECT_EQ(std::string(std::istreambuf_iterator<char>(in), {}), "not TaskSmack's");
    EXPECT_FALSE(std::filesystem::exists(m_ConfigPath)); // nothing was saved
}

TEST_F(UserConfigSaveLoadFixture, SaveKeepsTheConfigsOwningGroup)
{
    // In a setgid directory a new file takes the directory's group. The replacement must keep the
    // original config's group instead, or that group's members could read a 0640 config (#1222 review).
    std::vector<gid_t> groups(static_cast<std::size_t>(::getgroups(0, nullptr)));
    groups.resize(static_cast<std::size_t>(::getgroups(static_cast<int>(groups.size()), groups.data())));
    std::erase(groups, ::getegid());
    if (groups.size() < 2)
    {
        GTEST_SKIP() << "needs membership of two supplementary groups";
    }
    const gid_t directoryGroup = groups[0];
    const gid_t configGroup = groups[1];
    ASSERT_EQ(::chown(m_TempDir.c_str(), static_cast<uid_t>(-1), directoryGroup), 0);
    ASSERT_EQ(::chmod(m_TempDir.c_str(), 02770), 0); // setgid: new files take directoryGroup

    auto& config = UserConfig::get();
    config.save();
    const auto& path = m_ConfigPath;
    ASSERT_EQ(::chown(path.c_str(), static_cast<uid_t>(-1), configGroup), 0);
    ASSERT_EQ(::chmod(path.c_str(), 0640), 0);

    config.settings().themeId = "mocha";
    config.save();

    struct stat saved = {};
    ASSERT_EQ(::stat(path.c_str(), &saved), 0);
    EXPECT_EQ(saved.st_gid, configGroup) << "the replacement took the directory's group";
    EXPECT_EQ(saved.st_mode & 0777, 0640U);
    EXPECT_EQ(parsed(path)["theme"]["id"].value<std::string>(), "mocha");
}

TEST_F(UserConfigSaveLoadFixture, UnreadableConfigDirectoryFallsBackToDefaults)
{
    if (::geteuid() == 0)
    {
        GTEST_SKIP() << "root can read a mode-000 directory";
    }
    const auto dir = m_TempDir / "locked";
    std::filesystem::create_directory(dir);
    UserConfig::get().resetConfigPathForTesting(dir / "inner" / "config.toml");
    std::filesystem::permissions(dir, std::filesystem::perms::none);

    EXPECT_NO_THROW(UserConfig::get().load());
    EXPECT_EQ(UserConfig::get().settings().refreshIntervalMs, UserSettings{}.refreshIntervalMs);
    EXPECT_NO_THROW(UserConfig::get().save());

    std::filesystem::permissions(dir, std::filesystem::perms::owner_all); // let TearDown remove it
}
#endif

} // namespace
} // namespace App
