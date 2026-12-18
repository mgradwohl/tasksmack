#include "Core/Utf8Path.h"
#include "FallbackTheme.h" // The built-in fallback theme, whose accents fill a theme's missing ones (#4427)
#include "UI/ColorContrast.h"
#include "UI/Theme.h"
#include "UI/ThemeLoader.h"

#include <gtest/gtest.h>
#include <spdlog/logger.h>
#include <spdlog/sinks/ostream_sink.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <filesystem>
#include <format>
#include <fstream>
#include <ios>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#ifndef _WIN32
#include <unistd.h>
#endif

namespace UI
{
namespace
{

// Helper to compare ImVec4 with tolerance
void expectColorNear(const ImVec4& actual, const ImVec4& expected, float tolerance = 0.01F)
{
    EXPECT_NEAR(actual.x, expected.x, tolerance) << "Red channel mismatch";
    EXPECT_NEAR(actual.y, expected.y, tolerance) << "Green channel mismatch";
    EXPECT_NEAR(actual.z, expected.z, tolerance) << "Blue channel mismatch";
    EXPECT_NEAR(actual.w, expected.w, tolerance) << "Alpha channel mismatch";
}

// Shared minimal-valid theme body (all required sections, no [meta]).
// Used by tests that need a complete theme without a meta section, or that
// prepend their own [meta] block on top of this body.
// Note: this body intentionally omits net_tx/net_rx so tests can verify the
// fallback behavior when those keys are absent.
constexpr const char* k_FullThemeTomlBody = R"(
[accents]
colors = ["#0078D4", "#E74856", "#10893E", "#8E8CD8", "#F7630C", "#00B7C3", "#FFB900", "#E3008C"]

[semantic]
text_primary = "#FFFFFF"
text_disabled = "#808080"
text_muted = "#CCCCCC"
text_error = "#FF0000"
text_warning = "#FFA500"
text_success = "#00FF00"
text_info = "#00FFFF"

[status]
running = "#00FF00"
sleeping = "#0000FF"
disk_sleep = "#FFA500"
zombie = "#FF0000"
stopped = "#FF00FF"
idle = "#808080"

[charts]
cpu = "#0078D4"
memory = "#10893E"
io = "#E74856"
io_write = "#F7630C"

[cpu_breakdown]
user = "#0078D4"
system = "#E74856"
iowait = "#FFB900"
idle = "#808080"

[charts.gpu]
utilization = "#0078D4"
memory = "#10893E"
temperature = "#E74856"
power = "#FFB900"
encoder = "#00B7C3"
decoder = "#8E8CD8"
clock = "#E3008C"
fan = "#808080"

[buttons.success]
normal = "#10893E"
hovered = "#2AA84E"
active = "#0A6B2E"

[ui.window]
background = "#1E1E1E"
child_background = "#252526"
popup_background = "#2D2D30"
border = "#3F3F46"

[ui.frame]
background = "#333337"
background_hovered = "#3E3E42"
background_active = "#0078D4"

[ui.title]
background = "#2D2D30"
background_active = "#0078D4"
background_collapsed = "#3F3F46"

[ui.bars]
menu = "#2D2D30"
status = "#2D2D30"

[ui.scrollbar]
background = "#1E1E1E"
grab = "#5A5A5A"
grab_hovered = "#808080"
grab_active = "#0078D4"

[ui.controls]
check_mark = "#FFFFFF"
slider_grab = "#5A5A5A"
slider_grab_active = "#0078D4"

[ui.button]
normal = "#333337"
hovered = "#3E3E42"
active = "#0078D4"

[ui.header]
normal = "#333337"
hovered = "#3E3E42"
active = "#0078D4"

[ui.separator]
normal = "#3F3F46"
hovered = "#5A5A5A"
active = "#0078D4"

[ui.resize_grip]
normal = "#3F3F46"
hovered = "#5A5A5A"
active = "#0078D4"

[ui.tab]
normal = "#2D2D30"
hovered = "#3E3E42"
active = "#0078D4"
active_overline = "#FFFFFF"
unfocused = "#252526"
unfocused_active = "#3F3F46"
unfocused_active_overline = "#808080"

[ui.docking]
preview = "#0078D480"
empty_background = "#1E1E1E"

[ui.plot]
lines = "#0078D4"
lines_hovered = "#60CDFF"
histogram = "#10893E"
histogram_hovered = "#6CCB5F"

[ui.table]
header_background = "#333337"
border_strong = "#3F3F46"
border_light = "#2D2D30"
row_background = "#00000000"
row_background_alt = "#FFFFFF0D"

[ui.misc]
text_selected_background = "#0078D480"
drag_drop_target = "#FFB900"
nav_highlight = "#0078D4"
nav_windowing_highlight = "#FFFFFFB3"
nav_windowing_dim_background = "#0000004D"
modal_window_dim_background = "#0000004D"
)";

// Build a full-valid theme body that also includes net_tx and net_rx in [charts].
// Used by tests that need a complete theme WITH network chart color keys present.
// The keys are injected before [cpu_breakdown] (which immediately follows [charts]).
[[nodiscard]] auto buildFullThemeWithNet(std::string_view netTx = "#FFC107", std::string_view netRx = "#AB47BC") -> std::string
{
    std::string body = k_FullThemeTomlBody;
    const std::size_t insertPos = body.find("[cpu_breakdown]");
    // k_FullThemeTomlBody must contain [cpu_breakdown] — fail fast if it's been removed.
    if (insertPos == std::string::npos)
    {
        throw std::runtime_error("buildFullThemeWithNet: k_FullThemeTomlBody is missing [cpu_breakdown]");
    }
    const std::string netLines = std::string("net_tx = \"") + std::string(netTx) + "\"\n" + "net_rx = \"" + std::string(netRx) + "\"\n";
    body.insert(insertPos, netLines);
    return body;
}

// Build a full-valid theme body with the [charts].cpu value replaced by cpuValue.
// Accepts any valid TOML value for cpu, e.g. a quoted hex string ("#FF0000")
// or an array ([0.0, 0.47, 0.83]).
// Used by tests that exercise the array-format color parsing path for chart colors.
[[nodiscard]] auto buildFullThemeWithCpuColor(std::string_view cpuValue) -> std::string
{
    std::string body = k_FullThemeTomlBody;
    // Replace the cpu line — it appears exactly once in [charts].
    const std::string oldLine = "cpu = \"#0078D4\"";
    const std::size_t pos = body.find(oldLine);
    if (pos == std::string::npos)
    {
        throw std::runtime_error("buildFullThemeWithCpuColor: cpu key not found in k_FullThemeTomlBody");
    }
    body.replace(pos, oldLine.size(), std::string("cpu = ") + std::string(cpuValue));
    return body;
}

// Build a full-valid theme body with the [accents].colors value replaced by accentsValue.
// Accepts any TOML array value, e.g. a mixed array of hex strings and inline [r,g,b] arrays.
// Used by tests that exercise the array-element color parsing path for accents.
[[nodiscard]] auto buildFullThemeWithAccents(std::string_view accentsValue) -> std::string
{
    std::string body = k_FullThemeTomlBody;
    // Replace the colors line — it appears exactly once in [accents].
    const std::string oldLine = R"(colors = ["#0078D4", "#E74856", "#10893E", "#8E8CD8", "#F7630C", "#00B7C3", "#FFB900", "#E3008C"])";
    const std::size_t pos = body.find(oldLine);
    if (pos == std::string::npos)
    {
        throw std::runtime_error("buildFullThemeWithAccents: colors key not found in k_FullThemeTomlBody");
    }
    body.replace(pos, oldLine.size(), std::string("colors = ") + std::string(accentsValue));
    return body;
}

// ========== hexToImVec4 Tests ==========

TEST(ThemeLoaderTest, HexToImVec4_ValidSixDigit)
{
    // Pure red
    auto red = ThemeLoader::hexToImVec4("#FF0000");
    expectColorNear(red, ImVec4(1.0F, 0.0F, 0.0F, 1.0F));

    // Pure green
    auto green = ThemeLoader::hexToImVec4("#00FF00");
    expectColorNear(green, ImVec4(0.0F, 1.0F, 0.0F, 1.0F));

    // Pure blue
    auto blue = ThemeLoader::hexToImVec4("#0000FF");
    expectColorNear(blue, ImVec4(0.0F, 0.0F, 1.0F, 1.0F));

    // White
    auto white = ThemeLoader::hexToImVec4("#FFFFFF");
    expectColorNear(white, ImVec4(1.0F, 1.0F, 1.0F, 1.0F));

    // Black
    auto black = ThemeLoader::hexToImVec4("#000000");
    expectColorNear(black, ImVec4(0.0F, 0.0F, 0.0F, 1.0F));
}

TEST(ThemeLoaderTest, HexToImVec4_RejectsPartiallyHexFields)
{
    // from_chars reports success once it has consumed at least one digit, so "FZ" parses as 0x0F
    // and stops at 'Z'. Checking only the error code therefore accepted these, silently turning
    // "#FZ0000" into 0x0F0000 instead of flagging it. Each two-character field must be fully
    // consumed, which is why the parse result's pointer is compared against the field's end.
    const ImVec4 errorMagenta(1.0F, 0.0F, 1.0F, 1.0F);

    expectColorNear(ThemeLoader::hexToImVec4("#FZ0000"), errorMagenta);
    expectColorNear(ThemeLoader::hexToImVec4("#00FZ00"), errorMagenta);
    expectColorNear(ThemeLoader::hexToImVec4("#0000FZ"), errorMagenta);
    // Eight-digit form: the alpha field has the same requirement.
    expectColorNear(ThemeLoader::hexToImVec4("#FF0000FZ"), errorMagenta);
    // A trailing space is not a hex digit either, and must not pass as a partial field.
    expectColorNear(ThemeLoader::hexToImVec4("#FF00 0"), errorMagenta);
}

TEST(ThemeLoaderTest, HexToImVec4_StillAcceptsLowercaseAndMixedCase)
{
    // Guard against the full-consumption check over-rejecting: every valid digit must still parse.
    expectColorNear(ThemeLoader::hexToImVec4("#ff8040"), ImVec4(1.0F, 0.502F, 0.251F, 1.0F));
    expectColorNear(ThemeLoader::hexToImVec4("#Ff8040"), ImVec4(1.0F, 0.502F, 0.251F, 1.0F));
    expectColorNear(ThemeLoader::hexToImVec4("#abcdef80"), ImVec4(0.671F, 0.804F, 0.937F, 0.502F));
}

TEST(ThemeLoaderTest, HexToImVec4_ValidEightDigit)
{
    // Red with 50% alpha (80 hex = 128 decimal = ~0.502)
    auto redHalfAlpha = ThemeLoader::hexToImVec4("#FF000080");
    expectColorNear(redHalfAlpha, ImVec4(1.0F, 0.0F, 0.0F, 128.0F / 255.0F));

    // Fully transparent
    auto transparent = ThemeLoader::hexToImVec4("#FFFFFF00");
    expectColorNear(transparent, ImVec4(1.0F, 1.0F, 1.0F, 0.0F));

    // Fully opaque (explicit FF alpha)
    auto opaque = ThemeLoader::hexToImVec4("#000000FF");
    expectColorNear(opaque, ImVec4(0.0F, 0.0F, 0.0F, 1.0F));
}

TEST(ThemeLoaderTest, HexToImVec4_WithoutHashPrefix)
{
    // Should work without # prefix
    auto red = ThemeLoader::hexToImVec4("FF0000");
    expectColorNear(red, ImVec4(1.0F, 0.0F, 0.0F, 1.0F));

    auto withAlpha = ThemeLoader::hexToImVec4("00FF0080");
    expectColorNear(withAlpha, ImVec4(0.0F, 1.0F, 0.0F, 128.0F / 255.0F));
}

TEST(ThemeLoaderTest, HexToImVec4_LowercaseHex)
{
    auto lower = ThemeLoader::hexToImVec4("#ff8040");
    auto upper = ThemeLoader::hexToImVec4("#FF8040");
    expectColorNear(lower, upper);
}

TEST(ThemeLoaderTest, HexToImVec4_MixedCaseHex)
{
    auto mixed = ThemeLoader::hexToImVec4("#Ff80aB");
    // 0xFF = 255, 0x80 = 128, 0xAB = 171
    expectColorNear(mixed, ImVec4(1.0F, 128.0F / 255.0F, 171.0F / 255.0F, 1.0F));
}

TEST(ThemeLoaderTest, HexToImVec4_GrayValues)
{
    // Test some gray values
    auto gray50 = ThemeLoader::hexToImVec4("#808080");
    expectColorNear(gray50, ImVec4(128.0F / 255.0F, 128.0F / 255.0F, 128.0F / 255.0F, 1.0F));

    auto gray25 = ThemeLoader::hexToImVec4("#404040");
    expectColorNear(gray25, ImVec4(64.0F / 255.0F, 64.0F / 255.0F, 64.0F / 255.0F, 1.0F));
}

TEST(ThemeLoaderTest, HexToImVec4_InvalidLength_ReturnsMagenta)
{
    // Too short
    auto tooShort = ThemeLoader::hexToImVec4("#FFF");
    expectColorNear(tooShort, ImVec4(1.0F, 0.0F, 1.0F, 1.0F)); // Magenta error color

    // Too long
    auto tooLong = ThemeLoader::hexToImVec4("#FFFFFFFFFF");
    expectColorNear(tooLong, ImVec4(1.0F, 0.0F, 1.0F, 1.0F));

    // 7 digits (between 6 and 8)
    auto seven = ThemeLoader::hexToImVec4("#FFFFFFF");
    expectColorNear(seven, ImVec4(1.0F, 0.0F, 1.0F, 1.0F));

    // 5 digits
    auto five = ThemeLoader::hexToImVec4("#FFFFF");
    expectColorNear(five, ImVec4(1.0F, 0.0F, 1.0F, 1.0F));
}

TEST(ThemeLoaderTest, HexToImVec4_InvalidCharacters_ReturnsMagenta)
{
    // Contains non-hex characters
    auto invalid1 = ThemeLoader::hexToImVec4("#GGGGGG");
    expectColorNear(invalid1, ImVec4(1.0F, 0.0F, 1.0F, 1.0F));

    auto invalid2 = ThemeLoader::hexToImVec4("#XY1234");
    expectColorNear(invalid2, ImVec4(1.0F, 0.0F, 1.0F, 1.0F));

    // Space in string
    auto withSpace = ThemeLoader::hexToImVec4("#FF 000");
    expectColorNear(withSpace, ImVec4(1.0F, 0.0F, 1.0F, 1.0F));
}

TEST(ThemeLoaderTest, HexToImVec4_EmptyString_ReturnsMagenta)
{
    auto empty = ThemeLoader::hexToImVec4("");
    expectColorNear(empty, ImVec4(1.0F, 0.0F, 1.0F, 1.0F));

    auto justHash = ThemeLoader::hexToImVec4("#");
    expectColorNear(justHash, ImVec4(1.0F, 0.0F, 1.0F, 1.0F));
}

TEST(ThemeLoaderTest, HexToImVec4_InvalidAlpha_ReturnsMagenta)
{
    // Valid RGB but invalid alpha characters
    auto badAlpha = ThemeLoader::hexToImVec4("#FFFFFFGG");
    expectColorNear(badAlpha, ImVec4(1.0F, 0.0F, 1.0F, 1.0F));
}

TEST(ThemeLoaderTest, HexToImVec4_BoundaryValues)
{
    // Minimum values
    auto min = ThemeLoader::hexToImVec4("#000000");
    expectColorNear(min, ImVec4(0.0F, 0.0F, 0.0F, 1.0F));

    // Maximum values
    auto max = ThemeLoader::hexToImVec4("#FFFFFF");
    expectColorNear(max, ImVec4(1.0F, 1.0F, 1.0F, 1.0F));

    // Single increment from zero
    auto oneStep = ThemeLoader::hexToImVec4("#010101");
    expectColorNear(oneStep, ImVec4(1.0F / 255.0F, 1.0F / 255.0F, 1.0F / 255.0F, 1.0F));

    // Single decrement from max
    auto almostMax = ThemeLoader::hexToImVec4("#FEFEFE");
    expectColorNear(almostMax, ImVec4(254.0F / 255.0F, 254.0F / 255.0F, 254.0F / 255.0F, 1.0F));
}

TEST(ThemeLoaderTest, HexToImVec4_CommonUIColors)
{
    // Material Design colors
    auto materialRed = ThemeLoader::hexToImVec4("#F44336");
    EXPECT_GT(materialRed.x, 0.9F); // Red-ish
    EXPECT_LT(materialRed.y, 0.3F);
    EXPECT_LT(materialRed.z, 0.3F);

    auto materialBlue = ThemeLoader::hexToImVec4("#2196F3");
    EXPECT_LT(materialBlue.x, 0.2F);
    EXPECT_GT(materialBlue.y, 0.5F);
    EXPECT_GT(materialBlue.z, 0.9F); // Blue-ish
}

// ========== discoverThemes Tests ==========

class ThemeLoaderDiscoveryTest : public ::testing::Test
{
  protected:
    std::filesystem::path m_TempDir;

    void SetUp() override
    {
        // Create a unique temporary directory per test to avoid conflicts
        // Use a combination of temp path + test name + time-based suffix
        auto basePath = std::filesystem::temp_directory_path() / "tasksmack_theme_test";
        auto testInfo = ::testing::UnitTest::GetInstance()->current_test_info();
        auto timestamp = std::chrono::steady_clock::now().time_since_epoch().count();
        std::string uniqueName = std::string(testInfo->test_suite_name()) + "_" + testInfo->name() + "_" + std::to_string(timestamp);
        m_TempDir = basePath / uniqueName;
        std::filesystem::create_directories(m_TempDir);
    }

    void TearDown() override
    {
        // Clean up temporary directory with retry logic for Windows
        // Windows may hold file handles briefly after close
        std::error_code errorCode;
        for (int attempt = 0; attempt < 3; ++attempt)
        {
            std::filesystem::remove_all(m_TempDir, errorCode);
            if (!errorCode)
            {
                break;
            }
            // Brief delay before retry on Windows
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        // Ignore final error - CI cleanup will handle any stragglers
    }

    void createThemeFile(const std::string& filename, const std::string& content)
    {
        std::ofstream file(m_TempDir / filename);
        file << content;
        // RAII handles flush and close automatically
    }
};

// #4429: a directory load returns each theme's metadata with its colours, from one read and one parse of its file,
// sorted by name as discoverThemes() sorts; a file that isn't valid TOML is left out of both.
TEST_F(ThemeLoaderDiscoveryTest, LoadDirectoryReturnsEachThemesMetadataWithItsColours)
{
    createThemeFile("zulu.toml", R"(
[meta]
name = "Alpha Theme"
description = "Named first, filed last"

[semantic]
text_error = "#FF0000"
)");
    createThemeFile("alpha.toml", R"(
[meta]
name = "Zulu Theme"

[semantic]
text_error = "#00FF00"
)");
    createThemeFile("broken.toml", "[meta\nname = ");

    const std::vector<LoadedTheme> themes = ThemeLoader::loadDirectory(m_TempDir);
    ASSERT_EQ(themes.size(), 2U);
    EXPECT_EQ(themes[0].info.id, "zulu");
    EXPECT_EQ(themes[0].info.name, "Alpha Theme");
    EXPECT_EQ(themes[0].info.description, "Named first, filed last");
    EXPECT_EQ(themes[0].info.path, m_TempDir / "zulu.toml");
    EXPECT_EQ(themes[0].scheme.name, "Alpha Theme");
    EXPECT_FLOAT_EQ(themes[0].scheme.textError.x, 1.0F);
    EXPECT_FLOAT_EQ(themes[0].scheme.textError.y, 0.0F);
    EXPECT_EQ(themes[1].info.id, "alpha");
    EXPECT_EQ(themes[1].scheme.name, "Zulu Theme");
    EXPECT_FLOAT_EQ(themes[1].scheme.textError.y, 1.0F);
}

// #5124: a directory load also says which files it left out and why, in words Settings can show: the file's name,
// not its whole path, and the line the TOML went wrong on. The themes it did load are the same.
TEST_F(ThemeLoaderDiscoveryTest, LoadDirectoryWithProblemsSaysWhichFilesWereLeftOutAndWhy)
{
    createThemeFile("good.toml", "[meta]\nname = \"Good\"\n");
    createThemeFile("broken.toml", "[meta]\nname = \"Broken\"\n[semantic\n");

    const ThemeDirectoryLoad load = ThemeLoader::loadDirectoryWithProblems(m_TempDir);
    ASSERT_EQ(load.themes.size(), 1U);
    EXPECT_EQ(load.themes[0].info.id, "good");
    ASSERT_EQ(load.problems.size(), 1U);
    const ThemeLoadProblem& problem = load.problems[0];
    EXPECT_EQ(problem.path, m_TempDir / "broken.toml");
    EXPECT_EQ(problem.kind, ThemeLoadProblem::Kind::Unparsable);
    EXPECT_TRUE(problem.reason.starts_with("line 3: ")) << problem.reason;

    const std::string shown = ThemeLoader::problemText(problem);
    EXPECT_TRUE(shown.starts_with("broken.toml couldn't be loaded: line 3: ")) << shown;
    EXPECT_FALSE(shown.contains(Core::pathToUtf8(m_TempDir))) << "the file's name, not its folder: " << shown;
    const std::string logged = ThemeLoader::problemLogText(problem);
    EXPECT_TRUE(logged.starts_with("Failed to parse theme ")) << logged;
    EXPECT_TRUE(logged.contains(Core::pathToUtf8(m_TempDir / "broken.toml"))) << "the log names the whole path: " << logged;

    EXPECT_EQ(ThemeLoader::loadDirectory(m_TempDir).size(), 1U) << "loadDirectory() loads the same themes";
    EXPECT_FALSE(load.folderProblem.has_value()) << "the folder was listed";
    EXPECT_FALSE(ThemeLoader::loadDirectoryWithProblems(m_TempDir / "not-there").folderProblem.has_value())
        << "a folder that isn't there is normal and stays quiet";
}

// #5124: a file that can't be opened is said as one, in Settings' words and the log's.
TEST(ThemeLoadProblemTest, AnUnreadableFileIsSaidAsOne)
{
    const ThemeLoadProblem problem{
        .path = std::filesystem::path("themes") / "locked.toml",
        .kind = ThemeLoadProblem::Kind::Unreadable,
        .reason = "the file couldn't be opened",
    };
    EXPECT_EQ(ThemeLoader::problemText(problem), "locked.toml couldn't be loaded: the file couldn't be opened");
    EXPECT_TRUE(ThemeLoader::problemLogText(problem).starts_with("Failed to read theme ")) << ThemeLoader::problemLogText(problem);
    EXPECT_TRUE(ThemeLoader::problemLogText(problem).ends_with(": it couldn't be opened")) << ThemeLoader::problemLogText(problem);
}

TEST_F(ThemeLoaderDiscoveryTest, LoadDirectoryOfAMissingFolderIsEmpty)
{
    EXPECT_TRUE(ThemeLoader::loadDirectory(m_TempDir / "nonexistent").empty());
}

// loadFromString() gives what the two separate reads gave: discoverThemes()'s metadata and loadTheme()'s colours.
TEST_F(ThemeLoaderDiscoveryTest, LoadFromStringMatchesTheMetadataAndTheColoursReadApart)
{
    const std::string toml = R"(
[meta]
name = "Same Theme"
description = "Read both ways"

[semantic]
text_error = "#336699"
)";
    createThemeFile("same.toml", toml);

    const auto whole = ThemeLoader::loadFromString(toml, m_TempDir / "same.toml");
    const auto info = ThemeLoader::loadThemeInfo(m_TempDir / "same.toml");
    const auto scheme = ThemeLoader::loadTheme(m_TempDir / "same.toml");
    ASSERT_TRUE(whole.has_value());
    ASSERT_TRUE(info.has_value());
    ASSERT_TRUE(scheme.has_value());
    EXPECT_EQ(whole->info.id, info->id);
    EXPECT_EQ(whole->info.name, info->name);
    EXPECT_EQ(whole->info.description, info->description);
    EXPECT_EQ(whole->info.path, info->path);
    EXPECT_EQ(whole->scheme.name, scheme->name);
    EXPECT_FLOAT_EQ(whole->scheme.textError.x, scheme->textError.x);
    EXPECT_FLOAT_EQ(whole->scheme.textError.y, scheme->textError.y);
    EXPECT_FLOAT_EQ(whole->scheme.textError.z, scheme->textError.z);
    const auto bad = ThemeLoader::loadFromString("[meta\nname = ", m_TempDir / "bad.toml");
    ASSERT_FALSE(bad.has_value());
    EXPECT_NE(bad.error().find("bad.toml"), std::string::npos) << bad.error(); // The reason names the file
}

TEST_F(ThemeLoaderDiscoveryTest, DiscoverThemes_EmptyDirectory)
{
    auto themes = ThemeLoader::discoverThemes(m_TempDir);
    EXPECT_TRUE(themes.empty());
}

TEST_F(ThemeLoaderDiscoveryTest, DiscoverThemes_NonExistentDirectory)
{
    auto themes = ThemeLoader::discoverThemes(m_TempDir / "nonexistent");
    EXPECT_TRUE(themes.empty());
}

TEST_F(ThemeLoaderDiscoveryTest, DiscoverThemes_ValidThemeFile)
{
    createThemeFile("test-theme.toml", R"(
[meta]
name = "Test Theme"
description = "A test theme"

[colors]
windowBg = "#1E1E1E"
)");

    auto themes = ThemeLoader::discoverThemes(m_TempDir);
    ASSERT_EQ(themes.size(), 1U);
    EXPECT_EQ(themes[0].id, "test-theme");
    EXPECT_EQ(themes[0].name, "Test Theme");
    EXPECT_EQ(themes[0].description, "A test theme");
}

TEST_F(ThemeLoaderDiscoveryTest, DiscoverThemes_MultipleThemes)
{
    createThemeFile("dark.toml", R"(
[meta]
name = "Dark Theme"
description = "Dark colors"

[colors]
windowBg = "#1E1E1E"
)");

    createThemeFile("light.toml", R"(
[meta]
name = "Light Theme"
description = "Light colors"

[colors]
windowBg = "#FFFFFF"
)");

    auto themes = ThemeLoader::discoverThemes(m_TempDir);
    EXPECT_EQ(themes.size(), 2U);

    // Check both themes are found (order may vary)
    bool foundDark = false;
    bool foundLight = false;
    for (const auto& theme : themes)
    {
        if (theme.id == "dark")
        {
            foundDark = true;
        }
        if (theme.id == "light")
        {
            foundLight = true;
        }
    }
    EXPECT_TRUE(foundDark);
    EXPECT_TRUE(foundLight);
}

TEST_F(ThemeLoaderDiscoveryTest, DiscoverThemes_IgnoresNonTomlFiles)
{
    createThemeFile("valid.toml", R"(
[meta]
name = "Valid"
description = "Valid theme"

[colors]
windowBg = "#1E1E1E"
)");

    createThemeFile("readme.txt", "This is not a theme file");
    createThemeFile("config.json", "{}");

    auto themes = ThemeLoader::discoverThemes(m_TempDir);
    EXPECT_EQ(themes.size(), 1U);
    EXPECT_EQ(themes[0].id, "valid");
}

// ========== loadThemeInfo Tests ==========

TEST_F(ThemeLoaderDiscoveryTest, LoadThemeInfo_ValidFile)
{
    createThemeFile("info-test.toml", R"(
[meta]
name = "Info Test"
description = "Testing info loading"

[colors]
windowBg = "#1E1E1E"
)");

    auto info = ThemeLoader::loadThemeInfo(m_TempDir / "info-test.toml");
    ASSERT_TRUE(info.has_value());
    EXPECT_EQ(info->id, "info-test");
    EXPECT_EQ(info->name, "Info Test");
    EXPECT_EQ(info->description, "Testing info loading");
}

TEST_F(ThemeLoaderDiscoveryTest, LoadThemeInfo_MissingMetaSection)
{
    createThemeFile("no-meta.toml", R"(
[colors]
windowBg = "#1E1E1E"
)");

    auto info = ThemeLoader::loadThemeInfo(m_TempDir / "no-meta.toml");
    // Should still return info with filename as id
    ASSERT_TRUE(info.has_value());
    EXPECT_EQ(info->id, "no-meta");
}

// A [meta] table missing a key used to dereference the nullptr table::get() returns, which
// crashed TaskSmack at startup for a user theme (#1095).
TEST_F(ThemeLoaderDiscoveryTest, LoadThemeInfo_MetaWithoutDescription)
{
    createThemeFile("no-description.toml", "[meta]\nname = \"Mine\"\n");

    auto info = ThemeLoader::loadThemeInfo(m_TempDir / "no-description.toml");
    ASSERT_TRUE(info.has_value());
    EXPECT_EQ(info->name, "Mine");
    EXPECT_TRUE(info->description.empty());
}

TEST_F(ThemeLoaderDiscoveryTest, LoadThemeInfo_MetaWithoutName)
{
    createThemeFile("no-name.toml", "[meta]\ndescription = \"Unnamed\"\n");

    auto info = ThemeLoader::loadThemeInfo(m_TempDir / "no-name.toml");
    ASSERT_TRUE(info.has_value());
    EXPECT_EQ(info->name, "no-name"); // falls back to the file's id
    EXPECT_EQ(info->description, "Unnamed");
}

TEST_F(ThemeLoaderDiscoveryTest, LoadThemeInfo_EmptyMeta)
{
    createThemeFile("empty-meta.toml", "[meta]\n");

    auto info = ThemeLoader::loadThemeInfo(m_TempDir / "empty-meta.toml");
    ASSERT_TRUE(info.has_value());
    EXPECT_EQ(info->name, "empty-meta");
    EXPECT_TRUE(info->description.empty());
}

TEST_F(ThemeLoaderDiscoveryTest, LoadTheme_MetaWithoutName)
{
    createThemeFile("unnamed-theme.toml", std::string("[meta]\ndescription = \"No name\"\n") + k_FullThemeTomlBody);

    auto theme = ThemeLoader::loadTheme(m_TempDir / "unnamed-theme.toml");
    ASSERT_TRUE(theme.has_value());
    EXPECT_EQ(theme->name, "Unknown");
}

// A theme without [buttons.danger] still gets red Terminate/Kill buttons; one with it gets its own (#1273).
TEST_F(ThemeLoaderDiscoveryTest, LoadTheme_DangerButtonsDefaultToRedAndCanBeThemed)
{
    createThemeFile("no-danger.toml", std::string("[meta]\nname = \"No Danger\"\n") + k_FullThemeTomlBody);
    const auto plain = ThemeLoader::loadTheme(m_TempDir / "no-danger.toml");
    ASSERT_TRUE(plain.has_value());
    expectColorNear(plain.value().dangerButton, ImVec4(0.64F, 0.08F, 0.08F, 1.0F));
    expectColorNear(plain.value().dangerButtonHovered, ImVec4(0.8F, 0.1F, 0.1F, 1.0F));
    expectColorNear(plain.value().dangerButtonActive, ImVec4(0.9F, 0.2F, 0.2F, 1.0F));

    createThemeFile("danger.toml",
                    std::string("[meta]\nname = \"Danger\"\n") + k_FullThemeTomlBody +
                        "\n[buttons.danger]\nnormal = \"#0000FF\"\nhovered = \"#00FF00\"\nactive = \"#FFFFFF\"\n");
    const auto themed = ThemeLoader::loadTheme(m_TempDir / "danger.toml");
    ASSERT_TRUE(themed.has_value());
    expectColorNear(themed.value().dangerButton, ImVec4(0.0F, 0.0F, 1.0F, 1.0F));
    expectColorNear(themed.value().dangerButtonHovered, ImVec4(0.0F, 1.0F, 0.0F, 1.0F));
    expectColorNear(themed.value().dangerButtonActive, ImVec4(1.0F, 1.0F, 1.0F, 1.0F));
}

#ifndef _WIN32
// An unreadable themes directory is skipped, not thrown out of UILayer::onAttach (#1127).
TEST_F(ThemeLoaderDiscoveryTest, DiscoverThemes_UnreadableDirectoryIsEmpty)
{
    if (::geteuid() == 0)
    {
        GTEST_SKIP() << "root can read a mode-000 directory";
    }
    createThemeFile("hidden.toml", "[meta]\nname = \"Hidden\"\n");
    std::filesystem::permissions(m_TempDir, std::filesystem::perms::none);

    std::vector<ThemeInfo> themes;
    EXPECT_NO_THROW(themes = ThemeLoader::discoverThemes(m_TempDir));
    EXPECT_TRUE(themes.empty());

    // #5124: and said, since the folder is there: Settings would otherwise stay silent with every theme missing.
    const ThemeDirectoryLoad load = ThemeLoader::loadDirectoryWithProblems(m_TempDir);
    ASSERT_TRUE(load.folderProblem.has_value()) << "a folder that's there but can't be listed is a problem";
    EXPECT_TRUE(ThemeLoader::folderProblemText(*load.folderProblem).starts_with("Your themes folder couldn't be read: "));

    std::filesystem::permissions(m_TempDir, std::filesystem::perms::owner_all); // let TearDown remove it
}
#endif

TEST_F(ThemeLoaderDiscoveryTest, LoadThemeInfo_NonExistentFile)
{
    auto info = ThemeLoader::loadThemeInfo(m_TempDir / "does-not-exist.toml");
    EXPECT_FALSE(info.has_value());
}

TEST_F(ThemeLoaderDiscoveryTest, LoadThemeInfo_InvalidToml)
{
    createThemeFile("invalid.toml", R"(
[meta
name = "Broken"
)");

    auto info = ThemeLoader::loadThemeInfo(m_TempDir / "invalid.toml");
    EXPECT_FALSE(info.has_value());
}

// Malformed theme files the fuzzers found that crashed inside toml++ instead of throwing
// toml::parse_error: a debug assert (abort) and, with NDEBUG, __builtin_assume/__builtin_unreachable
// (UB). Every theme load path must log the parse failure and skip the file, in debug and release alike.
class ThemeLoaderMalformedTomlTest : public ThemeLoaderDiscoveryTest
{
  protected:
    struct MalformedTheme
    {
        const char* name;
        std::string_view content;
    };

    // Each input crashed toml++ before #1387/#1388/#1389/#1659/#2427 were fixed.
    static constexpr std::array<MalformedTheme, 13> kTomlppCrashInputs = {{
        {.name = "TableHeaderThenNewline", .content = "[\n"},                                  // #1387
        {.name = "TableHeaderThenEquals", .content = "[="},                                    // #1387
        {.name = "ArrayClosedWithBrace", .content = "m=[}"},                                   // #1388
        {.name = "CommaThenBrace", .content = "m=[1,}"},                                       // #1388
        {.name = "CodePointFEBF", .content = "\xEF\xBA\xBF"},                                  // #1389
        {.name = "CodePointFEFB", .content = "\xEF\xBB\xBB"},                                  // #1389
        {.name = "DateBadDayThenValues", .content = "h=2000-02-1a 1 1"},                       // #1659
        {.name = "DateSpaceDigitNewline", .content = "h=2000-02-01 1\n"},                      // #1659
        {.name = "DateSpaceDigitInArray", .content = "h=[2000-02-01 1]"},                      // #1659
        {.name = "DateTimeLowerTThenLetter", .content = "2h=0200-02-10thexxxxxxxxxxWq\x7f:t"}, // #2427 (the fuzzer's input)
        {.name = "DateTimeUpperTThenLetter", .content = "h=2000-02-10Tx:"},                    // #2427
        {.name = "DateTimeTThenSign", .content = "h=2000-02-10T+1:"},                          // #2427
        {.name = "DateTimeTThenColonInArray", .content = "h=[2000-02-10t:00]"},                // #2427
    }};

    void SetUp() override
    {
        ThemeLoaderDiscoveryTest::SetUp();
        m_PreviousLogger = spdlog::default_logger();
        spdlog::set_default_logger(
            std::make_shared<spdlog::logger>("malformed-theme-test", std::make_shared<spdlog::sinks::ostream_sink_st>(m_Log)));
    }

    void TearDown() override
    {
        spdlog::set_default_logger(m_PreviousLogger);
        ThemeLoaderDiscoveryTest::TearDown();
    }

    /// Writes the input to broken.toml and clears the captured log, so each input's checks see only its own output.
    [[nodiscard]] auto writeMalformedTheme(const MalformedTheme& input) -> std::filesystem::path
    {
        m_Log.str({});
        m_Log.clear();
        auto path = m_TempDir / "broken.toml";
        std::ofstream file(path, std::ios::binary | std::ios::trunc);
        file << input.content;
        return path;
    }

    std::ostringstream m_Log;

  private:
    std::shared_ptr<spdlog::logger> m_PreviousLogger;
};

TEST_F(ThemeLoaderMalformedTomlTest, LoadThemeInfoLogsParseFailureForTomlppCrashInputs)
{
    for (const auto& input : kTomlppCrashInputs)
    {
        SCOPED_TRACE(input.name);
        const auto path = writeMalformedTheme(input);
        EXPECT_FALSE(ThemeLoader::loadThemeInfo(path).has_value()) << input.name;
        EXPECT_NE(m_Log.str().find("Failed to parse theme"), std::string::npos) << input.name << ": " << m_Log.str();
    }
}

TEST_F(ThemeLoaderMalformedTomlTest, LoadThemeLogsParseFailureForTomlppCrashInputs)
{
    for (const auto& input : kTomlppCrashInputs)
    {
        SCOPED_TRACE(input.name);
        const auto path = writeMalformedTheme(input);
        EXPECT_FALSE(ThemeLoader::loadTheme(path).has_value()) << input.name;
        EXPECT_NE(m_Log.str().find("Failed to parse theme"), std::string::npos) << input.name << ": " << m_Log.str();
    }
}

TEST_F(ThemeLoaderMalformedTomlTest, DiscoverThemesSkipsMalformedFileAndKeepsTheRestForTomlppCrashInputs)
{
    createThemeFile("good.toml", "[meta]\nname = \"Good\"\n");
    for (const auto& input : kTomlppCrashInputs)
    {
        SCOPED_TRACE(input.name);
        static_cast<void>(writeMalformedTheme(input));

        const auto themes = ThemeLoader::discoverThemes(m_TempDir);
        ASSERT_EQ(themes.size(), 1U) << input.name;
        EXPECT_EQ(themes[0].id, "good") << input.name;
        EXPECT_NE(m_Log.str().find("Failed to parse theme"), std::string::npos) << input.name << ": " << m_Log.str();
    }
}

// ========== loadTheme Tests ==========

TEST_F(ThemeLoaderDiscoveryTest, LoadTheme_ValidFile)
{
    // Use actual TOML structure that ThemeLoader expects
    createThemeFile("full-theme.toml", R"(
[meta]
name = "Full Theme"
description = "A complete theme"

[accents]
colors = ["#0078D4", "#E74856", "#10893E", "#8E8CD8", "#F7630C", "#00B7C3", "#FFB900", "#E3008C"]

[semantic]
text_primary = "#FFFFFF"
text_disabled = "#808080"
text_muted = "#CCCCCC"
text_error = "#FF0000"
text_warning = "#FFA500"
text_success = "#00FF00"
text_info = "#00FFFF"

[status]
running = "#00FF00"
sleeping = "#0000FF"
disk_sleep = "#FFA500"
zombie = "#FF0000"
stopped = "#FF00FF"
idle = "#808080"

[charts]
cpu = "#0078D4"
memory = "#10893E"
io = "#E74856"
io_write = "#F7630C"

[cpu_breakdown]
user = "#0078D4"
system = "#E74856"
iowait = "#FFB900"
idle = "#808080"

[charts.gpu]
utilization = "#0078D4"
memory = "#10893E"
temperature = "#E74856"
power = "#FFB900"
encoder = "#00B7C3"
decoder = "#8E8CD8"
clock = "#E3008C"
fan = "#808080"

[buttons.success]
normal = "#10893E"
hovered = "#2AA84E"
active = "#0A6B2E"

[ui.window]
background = "#1E1E1E"
child_background = "#252526"
popup_background = "#2D2D30"
border = "#3F3F46"

[ui.frame]
background = "#333337"
background_hovered = "#3E3E42"
background_active = "#0078D4"

[ui.title]
background = "#2D2D30"
background_active = "#0078D4"
background_collapsed = "#3F3F46"

[ui.bars]
menu = "#2D2D30"
status = "#2D2D30"

[ui.scrollbar]
background = "#1E1E1E"
grab = "#5A5A5A"
grab_hovered = "#808080"
grab_active = "#0078D4"

[ui.controls]
check_mark = "#FFFFFF"
slider_grab = "#5A5A5A"
slider_grab_active = "#0078D4"

[ui.button]
normal = "#333337"
hovered = "#3E3E42"
active = "#0078D4"

[ui.header]
normal = "#333337"
hovered = "#3E3E42"
active = "#0078D4"

[ui.separator]
normal = "#3F3F46"
hovered = "#5A5A5A"
active = "#0078D4"

[ui.resize_grip]
normal = "#3F3F46"
hovered = "#5A5A5A"
active = "#0078D4"

[ui.tab]
normal = "#2D2D30"
hovered = "#3E3E42"
active = "#0078D4"
active_overline = "#FFFFFF"
unfocused = "#252526"
unfocused_active = "#3F3F46"
unfocused_active_overline = "#808080"

[ui.docking]
preview = "#0078D480"
empty_background = "#1E1E1E"

[ui.plot]
lines = "#0078D4"
lines_hovered = "#60CDFF"
histogram = "#10893E"
histogram_hovered = "#6CCB5F"

[ui.table]
header_background = "#333337"
border_strong = "#3F3F46"
border_light = "#2D2D30"
row_background = "#00000000"
row_background_alt = "#FFFFFF0D"

[ui.misc]
text_selected_background = "#0078D480"
drag_drop_target = "#FFB900"
nav_highlight = "#0078D4"
nav_windowing_highlight = "#FFFFFFB3"
nav_windowing_dim_background = "#0000004D"
modal_window_dim_background = "#0000004D"
)");

    auto theme = ThemeLoader::loadTheme(m_TempDir / "full-theme.toml");
    ASSERT_TRUE(theme.has_value());
    EXPECT_EQ(theme->name, "Full Theme");

    // Check that semantic text_primary was parsed correctly
    expectColorNear(theme->textPrimary, ImVec4(1.0F, 1.0F, 1.0F, 1.0F));

    // Check I/O chart colors (read vs write must be distinct)
    // #E74856 = (231/255, 72/255, 86/255, 1.0)
    expectColorNear(theme->chartIo, ImVec4(0xE7 / 255.0F, 0x48 / 255.0F, 0x56 / 255.0F, 1.0F));
    // #F7630C = (247/255, 99/255, 12/255, 1.0)
    expectColorNear(theme->chartIoWrite, ImVec4(0xF7 / 255.0F, 0x63 / 255.0F, 0x0C / 255.0F, 1.0F));
    // Read and write must not be the same color
    EXPECT_FALSE(theme->chartIo.x == theme->chartIoWrite.x && theme->chartIo.y == theme->chartIoWrite.y &&
                 theme->chartIo.z == theme->chartIoWrite.z)
        << "I/O read and write chart colors must be visually distinct";
}

TEST_F(ThemeLoaderDiscoveryTest, LoadTheme_NonExistentFile)
{
    auto theme = ThemeLoader::loadTheme(m_TempDir / "does-not-exist.toml");
    EXPECT_FALSE(theme.has_value());
}

TEST_F(ThemeLoaderDiscoveryTest, LoadTheme_InvalidToml)
{
    createThemeFile("broken.toml", "this is not valid toml {{{");

    auto theme = ThemeLoader::loadTheme(m_TempDir / "broken.toml");
    EXPECT_FALSE(theme.has_value());
}

TEST_F(ThemeLoaderDiscoveryTest, LoadTheme_ArrayColorFormat)
{
    // Note: ThemeLoader primarily uses hex strings, but let's test that
    // it at least loads a valid theme file. Array format testing would
    // require understanding how the parser handles inline tables/arrays.
    // For now, just verify the loader handles a complete theme file.
    createThemeFile("array-colors.toml", R"(
[meta]
name = "Array Colors"

[accents]
colors = ["#0078D4", "#E74856", "#10893E", "#8E8CD8", "#F7630C", "#00B7C3", "#FFB900", "#E3008C"]

[semantic]
text_primary = "#FFFFFF"
text_disabled = "#808080"
text_muted = "#CCCCCC"
text_error = "#FF0000"
text_warning = "#FFA500"
text_success = "#00FF00"
text_info = "#00FFFF"

[status]
running = "#00FF00"
sleeping = "#0000FF"
disk_sleep = "#FFA500"
zombie = "#FF0000"
stopped = "#FF00FF"
idle = "#808080"

[charts]
cpu = "#0078D4"
memory = "#10893E"
io = "#E74856"

[cpu_breakdown]
user = "#0078D4"
system = "#E74856"
iowait = "#FFB900"
idle = "#808080"

[charts.gpu]
utilization = "#0078D4"
memory = "#10893E"
temperature = "#E74856"
power = "#FFB900"
encoder = "#00B7C3"
decoder = "#8E8CD8"
clock = "#E3008C"
fan = "#808080"

[buttons.success]
normal = "#10893E"
hovered = "#2AA84E"
active = "#0A6B2E"

[ui.window]
background = "#1E1E1E"
child_background = "#252526"
popup_background = "#2D2D30"
border = "#3F3F46"

[ui.frame]
background = "#333337"
background_hovered = "#3E3E42"
background_active = "#0078D4"

[ui.title]
background = "#2D2D30"
background_active = "#0078D4"
background_collapsed = "#3F3F46"

[ui.bars]
menu = "#2D2D30"
status = "#2D2D30"

[ui.scrollbar]
background = "#1E1E1E"
grab = "#5A5A5A"
grab_hovered = "#808080"
grab_active = "#0078D4"

[ui.controls]
check_mark = "#FFFFFF"
slider_grab = "#5A5A5A"
slider_grab_active = "#0078D4"

[ui.button]
normal = "#333337"
hovered = "#3E3E42"
active = "#0078D4"

[ui.header]
normal = "#333337"
hovered = "#3E3E42"
active = "#0078D4"

[ui.separator]
normal = "#3F3F46"
hovered = "#5A5A5A"
active = "#0078D4"

[ui.resize_grip]
normal = "#3F3F46"
hovered = "#5A5A5A"
active = "#0078D4"

[ui.tab]
normal = "#2D2D30"
hovered = "#3E3E42"
active = "#0078D4"
active_overline = "#FFFFFF"
unfocused = "#252526"
unfocused_active = "#3F3F46"
unfocused_active_overline = "#808080"

[ui.docking]
preview = "#0078D480"
empty_background = "#1E1E1E"

[ui.plot]
lines = "#0078D4"
lines_hovered = "#60CDFF"
histogram = "#10893E"
histogram_hovered = "#6CCB5F"

[ui.table]
header_background = "#333337"
border_strong = "#3F3F46"
border_light = "#2D2D30"
row_background = "#00000000"
row_background_alt = "#FFFFFF0D"

[ui.misc]
text_selected_background = "#0078D480"
drag_drop_target = "#FFB900"
nav_highlight = "#0078D4"
nav_windowing_highlight = "#FFFFFFB3"
nav_windowing_dim_background = "#0000004D"
modal_window_dim_background = "#0000004D"
)");

    auto theme = ThemeLoader::loadTheme(m_TempDir / "array-colors.toml");
    ASSERT_TRUE(theme.has_value());
    EXPECT_EQ(theme->name, "Array Colors");

    // Verify accent colors from the array
    expectColorNear(theme->accents[0], ImVec4(0x00 / 255.0F, 0x78 / 255.0F, 0xD4 / 255.0F, 1.0F)); // Windows Blue
}

// ========== Missing Meta Section Tests ==========

TEST_F(ThemeLoaderDiscoveryTest, LoadTheme_MissingMetaSection_NameIsEmpty)
{
    // k_FullThemeTomlBody has all required sections but no [meta] section.
    // scheme.name should remain empty (default) since the meta block is absent.
    createThemeFile("no-meta-theme.toml", k_FullThemeTomlBody);

    auto theme = ThemeLoader::loadTheme(m_TempDir / "no-meta-theme.toml");
    ASSERT_TRUE(theme.has_value());
    // No [meta] section → name stays default-constructed (empty)
    EXPECT_TRUE(theme->name.empty());
    // Colors should still parse correctly from the rest of the file
    expectColorNear(theme->textPrimary, ImVec4(1.0F, 1.0F, 1.0F, 1.0F)); // #FFFFFF
}

// ========== Missing Required Color Keys Tests ==========

TEST_F(ThemeLoaderDiscoveryTest, LoadTheme_MissingRequiredColors_FallsBackToErrorColor)
{
    // A TOML file with [meta] and [charts] but missing required semantic/status/etc.
    // Missing required keys (those without explicit C++ fallbacks) → errorColor (magenta).
    createThemeFile("sparse-theme.toml", R"(
[meta]
name = "Sparse Theme"

[accents]
colors = ["#0078D4", "#E74856", "#10893E", "#8E8CD8", "#F7630C", "#00B7C3", "#FFB900", "#E3008C"]

[charts]
cpu = "#0078D4"
memory = "#10893E"
io = "#E74856"
# io_write intentionally absent — falls back to chartMemory (#10893E)

[cpu_breakdown]
user = "#0078D4"
system = "#E74856"
iowait = "#FFB900"
idle = "#808080"
)");

    auto theme = ThemeLoader::loadTheme(m_TempDir / "sparse-theme.toml");
    ASSERT_TRUE(theme.has_value());
    EXPECT_EQ(theme->name, "Sparse Theme");

    // Required colors that are absent without a default should be errorColor (magenta)
    const ImVec4 magenta{1.0F, 0.0F, 1.0F, 1.0F};
    expectColorNear(theme->textError, magenta);
    expectColorNear(theme->textWarning, magenta);
    expectColorNear(theme->textSuccess, magenta);

    // Optional colors with explicit C++ defaults should NOT be magenta
    // io_write falls back to chartMemory (#10893E = 16/255, 137/255, 62/255)
    expectColorNear(theme->chartIoWrite, theme->chartMemory);
}

// ========== Invalid Color Values Tests ==========

TEST_F(ThemeLoaderDiscoveryTest, LoadTheme_InvalidColorValue_FallsBackToErrorColor)
{
    // A theme file where one required color has an invalid hex string.
    // The invalid entry should produce magenta; valid entries should parse normally.
    createThemeFile("invalid-color-theme.toml", R"(
[meta]
name = "Invalid Color Theme"

[accents]
colors = ["#0078D4", "#E74856", "#10893E", "#8E8CD8", "#F7630C", "#00B7C3", "#FFB900", "#E3008C"]

[semantic]
text_primary = "#FFFFFF"
text_disabled = "#808080"
text_muted = "not-a-color"
text_error = "#FF0000"
text_warning = "#FFA500"
text_success = "#00FF00"
text_info = "#00FFFF"

[status]
running = "#00FF00"
sleeping = "#0000FF"
disk_sleep = "#FFA500"
zombie = "#FF0000"
stopped = "#FF00FF"
idle = "#808080"

[charts]
cpu = "#0078D4"
memory = "#10893E"
io = "#E74856"
io_write = "#F7630C"

[cpu_breakdown]
user = "#0078D4"
system = "#E74856"
iowait = "#FFB900"
idle = "#808080"

[charts.gpu]
utilization = "#0078D4"
memory = "#10893E"
temperature = "#E74856"
power = "#FFB900"
encoder = "#00B7C3"
decoder = "#8E8CD8"
clock = "#E3008C"
fan = "#808080"

[buttons.success]
normal = "#10893E"
hovered = "#2AA84E"
active = "#0A6B2E"

[ui.window]
background = "#1E1E1E"
child_background = "#252526"
popup_background = "#2D2D30"
border = "#3F3F46"

[ui.frame]
background = "#333337"
background_hovered = "#3E3E42"
background_active = "#0078D4"

[ui.title]
background = "#2D2D30"
background_active = "#0078D4"
background_collapsed = "#3F3F46"

[ui.bars]
menu = "#2D2D30"
status = "#2D2D30"

[ui.scrollbar]
background = "#1E1E1E"
grab = "#5A5A5A"
grab_hovered = "#808080"
grab_active = "#0078D4"

[ui.controls]
check_mark = "#FFFFFF"
slider_grab = "#5A5A5A"
slider_grab_active = "#0078D4"

[ui.button]
normal = "#333337"
hovered = "#3E3E42"
active = "#0078D4"

[ui.header]
normal = "#333337"
hovered = "#3E3E42"
active = "#0078D4"

[ui.separator]
normal = "#3F3F46"
hovered = "#5A5A5A"
active = "#0078D4"

[ui.resize_grip]
normal = "#3F3F46"
hovered = "#5A5A5A"
active = "#0078D4"

[ui.tab]
normal = "#2D2D30"
hovered = "#3E3E42"
active = "#0078D4"
active_overline = "#FFFFFF"
unfocused = "#252526"
unfocused_active = "#3F3F46"
unfocused_active_overline = "#808080"

[ui.docking]
preview = "#0078D480"
empty_background = "#1E1E1E"

[ui.plot]
lines = "#0078D4"
lines_hovered = "#60CDFF"
histogram = "#10893E"
histogram_hovered = "#6CCB5F"

[ui.table]
header_background = "#333337"
border_strong = "#3F3F46"
border_light = "#2D2D30"
row_background = "#00000000"
row_background_alt = "#FFFFFF0D"

[ui.misc]
text_selected_background = "#0078D480"
drag_drop_target = "#FFB900"
nav_highlight = "#0078D4"
nav_windowing_highlight = "#FFFFFFB3"
nav_windowing_dim_background = "#0000004D"
modal_window_dim_background = "#0000004D"
)");

    auto theme = ThemeLoader::loadTheme(m_TempDir / "invalid-color-theme.toml");
    ASSERT_TRUE(theme.has_value());
    EXPECT_EQ(theme->name, "Invalid Color Theme");

    // The invalid color "not-a-color" should produce magenta error color
    expectColorNear(theme->textMuted, ImVec4(1.0F, 0.0F, 1.0F, 1.0F));

    // Valid entries should parse correctly
    expectColorNear(theme->textPrimary, ImVec4(1.0F, 1.0F, 1.0F, 1.0F));                             // #FFFFFF
    expectColorNear(theme->textDisabled, ImVec4(0x80 / 255.0F, 0x80 / 255.0F, 0x80 / 255.0F, 1.0F)); // #808080
}

// ========== Duplicate Theme Names Tests ==========

TEST_F(ThemeLoaderDiscoveryTest, DiscoverThemes_DuplicateNames_BothReturned)
{
    // Two theme files with the same display name but different filenames.
    // discoverThemes should find and return both.
    createThemeFile("theme-a.toml", R"(
[meta]
name = "Same Name"
description = "First theme"
)");

    createThemeFile("theme-b.toml", R"(
[meta]
name = "Same Name"
description = "Second theme"
)");

    auto themes = ThemeLoader::discoverThemes(m_TempDir);
    EXPECT_EQ(themes.size(), 2U);

    // Both IDs are distinct even though names are the same
    bool foundA = false;
    bool foundB = false;
    for (const auto& t : themes)
    {
        EXPECT_EQ(t.name, "Same Name");
        if (t.id == "theme-a")
        {
            foundA = true;
        }
        if (t.id == "theme-b")
        {
            foundB = true;
        }
    }
    EXPECT_TRUE(foundA);
    EXPECT_TRUE(foundB);
}

// ========== Sort-Order Test ==========

TEST_F(ThemeLoaderDiscoveryTest, DiscoverThemes_SortedAlphabeticallyByName)
{
    createThemeFile("z-theme.toml", R"(
[meta]
name = "Zebra"
description = "Sorts last"
)");

    createThemeFile("a-theme.toml", R"(
[meta]
name = "Apple"
description = "Sorts first"
)");

    createThemeFile("m-theme.toml", R"(
[meta]
name = "Mango"
description = "Sorts middle"
)");

    auto themes = ThemeLoader::discoverThemes(m_TempDir);
    ASSERT_EQ(themes.size(), 3U);

    // discoverThemes sorts by name ascending
    EXPECT_EQ(themes[0].name, "Apple");
    EXPECT_EQ(themes[1].name, "Mango");
    EXPECT_EQ(themes[2].name, "Zebra");
}

// ========== I/O Write Color Tests ==========

TEST_F(ThemeLoaderDiscoveryTest, LoadTheme_IoWriteColor_FallsBackToMemoryWhenAbsent)
{
    // When io_write is not specified, chartIoWrite should fall back to chartMemory
    createThemeFile("no-io-write.toml", R"(
[meta]
name = "No IO Write"

[accents]
colors = ["#0078D4", "#E74856", "#10893E", "#8E8CD8", "#F7630C", "#00B7C3", "#FFB900", "#E3008C"]

[semantic]
text_primary = "#FFFFFF"
text_disabled = "#808080"
text_muted = "#CCCCCC"
text_error = "#FF0000"
text_warning = "#FFA500"
text_success = "#00FF00"
text_info = "#00FFFF"

[status]
running = "#00FF00"
sleeping = "#0000FF"
disk_sleep = "#FFA500"
zombie = "#FF0000"
stopped = "#FF00FF"
idle = "#808080"

[charts]
cpu = "#0078D4"
memory = "#10893E"
io = "#E74856"
# io_write intentionally absent — should fall back to chartMemory

[cpu_breakdown]
user = "#0078D4"
system = "#E74856"
iowait = "#FFB900"
idle = "#808080"

[charts.gpu]
utilization = "#0078D4"
memory = "#10893E"
temperature = "#E74856"
power = "#FFB900"
encoder = "#00B7C3"
decoder = "#8E8CD8"
clock = "#E3008C"
fan = "#808080"

[buttons.success]
normal = "#10893E"
hovered = "#2AA84E"
active = "#0A6B2E"

[ui.window]
background = "#1E1E1E"
child_background = "#252526"
popup_background = "#2D2D30"
border = "#3F3F46"

[ui.frame]
background = "#333337"
background_hovered = "#3E3E42"
background_active = "#0078D4"

[ui.title]
background = "#2D2D30"
background_active = "#0078D4"
background_collapsed = "#3F3F46"

[ui.bars]
menu = "#2D2D30"
status = "#2D2D30"

[ui.scrollbar]
background = "#1E1E1E"
grab = "#5A5A5A"
grab_hovered = "#808080"
grab_active = "#0078D4"

[ui.controls]
check_mark = "#FFFFFF"
slider_grab = "#5A5A5A"
slider_grab_active = "#0078D4"

[ui.button]
normal = "#333337"
hovered = "#3E3E42"
active = "#0078D4"

[ui.header]
normal = "#333337"
hovered = "#3E3E42"
active = "#0078D4"

[ui.separator]
normal = "#3F3F46"
hovered = "#5A5A5A"
active = "#0078D4"

[ui.resize_grip]
normal = "#3F3F46"
hovered = "#5A5A5A"
active = "#0078D4"

[ui.tab]
normal = "#2D2D30"
hovered = "#3E3E42"
active = "#0078D4"
active_overline = "#FFFFFF"
unfocused = "#252526"
unfocused_active = "#3F3F46"
unfocused_active_overline = "#808080"

[ui.docking]
preview = "#0078D480"
empty_background = "#1E1E1E"

[ui.plot]
lines = "#0078D4"
lines_hovered = "#60CDFF"
histogram = "#10893E"
histogram_hovered = "#6CCB5F"

[ui.table]
header_background = "#333337"
border_strong = "#3F3F46"
border_light = "#2D2D30"
row_background = "#00000000"
row_background_alt = "#FFFFFF0D"

[ui.misc]
text_selected_background = "#0078D480"
drag_drop_target = "#FFB900"
nav_highlight = "#0078D4"
nav_windowing_highlight = "#FFFFFFB3"
nav_windowing_dim_background = "#0000004D"
modal_window_dim_background = "#0000004D"
)");

    auto theme = ThemeLoader::loadTheme(m_TempDir / "no-io-write.toml");
    ASSERT_TRUE(theme.has_value());

    // chartIoWrite falls back to chartMemory (#10893E) when io_write is absent
    expectColorNear(theme->chartIoWrite, theme->chartMemory);
}

// ========== Network Chart Color Tests ==========

TEST_F(ThemeLoaderDiscoveryTest, LoadTheme_NetTxRx_ParsedWhenPresent)
{
    // Use a fully-valid theme body (all required sections) and inject net_tx/net_rx
    // into the existing [charts] block to avoid the incomplete-theme warnings that
    // a minimal [meta]+[charts] stub would trigger.
    const std::string toml = std::string("[meta]\nname = \"Net Color Theme\"\ndescription = \"Tests net_tx/net_rx parsing\"\n\n") +
                             buildFullThemeWithNet("#FFC107", "#AB47BC");
    createThemeFile("net-colors.toml", toml);

    auto theme = ThemeLoader::loadTheme(m_TempDir / "net-colors.toml");
    ASSERT_TRUE(theme.has_value());

    // #FFC107 = (255/255, 193/255, 7/255)
    expectColorNear(theme->chartNetTx, ImVec4(0xFF / 255.0F, 0xC1 / 255.0F, 0x07 / 255.0F, 1.0F));
    // #AB47BC = (171/255, 71/255, 188/255)
    expectColorNear(theme->chartNetRx, ImVec4(0xAB / 255.0F, 0x47 / 255.0F, 0xBC / 255.0F, 1.0F));

    // net_tx and net_rx must be distinct from each other (epsilon-based, all 4 channels)
    constexpr float k_DistinctTolerance = 0.01F;
    const bool sameColor = (std::abs(theme->chartNetTx.x - theme->chartNetRx.x) < k_DistinctTolerance &&
                            std::abs(theme->chartNetTx.y - theme->chartNetRx.y) < k_DistinctTolerance &&
                            std::abs(theme->chartNetTx.z - theme->chartNetRx.z) < k_DistinctTolerance &&
                            std::abs(theme->chartNetTx.w - theme->chartNetRx.w) < k_DistinctTolerance);
    EXPECT_FALSE(sameColor) << "chartNetTx and chartNetRx must be visually distinct";
}

TEST_F(ThemeLoaderDiscoveryTest, LoadTheme_NetTxRx_FallsBackToCpuMemoryWhenAbsent)
{
    // k_FullThemeTomlBody has no net_tx/net_rx entries.
    // chartNetTx should fall back to chartCpu; chartNetRx to chartMemory.
    const std::string toml = std::string("[meta]\nname = \"Fallback Net\"\n\n") + k_FullThemeTomlBody;
    createThemeFile("fallback-net.toml", toml);

    auto theme = ThemeLoader::loadTheme(m_TempDir / "fallback-net.toml");
    ASSERT_TRUE(theme.has_value());

    // When absent, net_tx falls back to chartCpu (#0078D4)
    expectColorNear(theme->chartNetTx, theme->chartCpu);
    // When absent, net_rx falls back to chartMemory (#10893E)
    expectColorNear(theme->chartNetRx, theme->chartMemory);
}

TEST_F(ThemeLoaderDiscoveryTest, LoadTheme_PlotGrid_FallsBackToBorderWhenAbsent)
{
    // k_FullThemeTomlBody has no ui.plot.grid. A theme written before the key existed keeps the grid
    // it had: the window border (#1191).
    const std::string toml = std::string("[meta]\nname = \"Fallback Grid\"\n\n") + k_FullThemeTomlBody;
    createThemeFile("fallback-grid.toml", toml);

    auto theme = ThemeLoader::loadTheme(m_TempDir / "fallback-grid.toml");
    ASSERT_TRUE(theme.has_value());
    expectColorNear(theme->plotGrid, theme->border);
}

TEST_F(ThemeLoaderDiscoveryTest, LoadTheme_PlotGrid_ReadsTheKeyWhenPresent)
{
    std::string body = k_FullThemeTomlBody;
    const auto plotSection = body.find("[ui.plot]\n");
    ASSERT_NE(plotSection, std::string::npos);
    body.insert(plotSection + std::string_view("[ui.plot]\n").size(), "grid = \"#123456\"\n");
    createThemeFile("explicit-grid.toml", std::string("[meta]\nname = \"Explicit Grid\"\n\n") + body);

    auto theme = ThemeLoader::loadTheme(m_TempDir / "explicit-grid.toml");
    ASSERT_TRUE(theme.has_value());
    expectColorNear(theme->plotGrid, ThemeLoader::hexToImVec4("#123456"));
}

TEST_F(ThemeLoaderDiscoveryTest, LoadTheme_NetTxRxFill_FallsBackToAlphaScaledLineColorWhenAbsent)
{
    // Provide net_tx/net_rx line colors but omit the fill variants (net_tx_fill / net_rx_fill).
    // ThemeLoader defaults to the line color scaled to ~0.35 alpha, matching plotLineWithFill.
    // Use a fully-valid base theme to avoid spurious "required key missing" warnings.
    const std::string toml = std::string("[meta]\nname = \"Net Fill Fallback\"\n\n") + buildFullThemeWithNet("#FFC107", "#AB47BC");
    createThemeFile("net-fill-fallback.toml", toml);

    auto theme = ThemeLoader::loadTheme(m_TempDir / "net-fill-fallback.toml");
    ASSERT_TRUE(theme.has_value());

    // Fill RGB matches the line color; alpha is scaled to ~0.35 (line alpha * 0.35).
    constexpr float k_AlphaScale = 0.35F;
    constexpr float k_Tolerance = 0.01F;
    EXPECT_NEAR(theme->chartNetTxFill.x, theme->chartNetTx.x, k_Tolerance);
    EXPECT_NEAR(theme->chartNetTxFill.y, theme->chartNetTx.y, k_Tolerance);
    EXPECT_NEAR(theme->chartNetTxFill.z, theme->chartNetTx.z, k_Tolerance);
    EXPECT_NEAR(theme->chartNetTxFill.w, (theme->chartNetTx.w * k_AlphaScale), k_Tolerance);

    EXPECT_NEAR(theme->chartNetRxFill.x, theme->chartNetRx.x, k_Tolerance);
    EXPECT_NEAR(theme->chartNetRxFill.y, theme->chartNetRx.y, k_Tolerance);
    EXPECT_NEAR(theme->chartNetRxFill.z, theme->chartNetRx.z, k_Tolerance);
    EXPECT_NEAR(theme->chartNetRxFill.w, (theme->chartNetRx.w * k_AlphaScale), k_Tolerance);
}

TEST_F(ThemeLoaderDiscoveryTest, LoadTheme_GpuFills_FallBackToAlphaScaledLineColorWhenAbsent)
{
    // k_FullThemeTomlBody's [charts.gpu] sets the line colours but none of utilization_fill,
    // memory_fill or clock_fill. Each fill falls back to its line colour at 0.35x alpha, like the
    // other chart fills -- it used to be the opaque line colour, which covered the chart (#1022).
    const std::string toml = std::string("[meta]\nname = \"GPU Fill Fallback\"\n\n") + k_FullThemeTomlBody;
    createThemeFile("gpu-fill-fallback.toml", toml);

    auto theme = ThemeLoader::loadTheme(m_TempDir / "gpu-fill-fallback.toml");
    ASSERT_TRUE(theme.has_value());

    constexpr float k_AlphaScale = 0.35F;
    constexpr float k_Tolerance = 0.01F;
    const auto expectScaled = [&](const ImVec4& fill, const ImVec4& line, const char* name)
    {
        EXPECT_NEAR(fill.x, line.x, k_Tolerance) << name;
        EXPECT_NEAR(fill.y, line.y, k_Tolerance) << name;
        EXPECT_NEAR(fill.z, line.z, k_Tolerance) << name;
        EXPECT_NEAR(fill.w, line.w * k_AlphaScale, k_Tolerance) << name;
    };
    const auto scheme = theme.value_or(decltype(theme)::value_type{});
    expectScaled(scheme.gpuUtilizationFill, scheme.gpuUtilization, "utilization");
    expectScaled(scheme.gpuMemoryFill, scheme.gpuMemory, "memory");
    expectScaled(scheme.gpuClockFill, scheme.gpuClock, "clock");
}

// ========== Priority Badge Text Color Tests ==========

TEST_F(ThemeLoaderDiscoveryTest, LoadTheme_PriorityBadgeTextColor_ParsedWhenPresent)
{
    const std::string toml = std::string("[meta]\nname = \"Badge Color\"\n\n") + k_FullThemeTomlBody + R"(
[priority]
high   = "#E74856"
normal = "#10893E"
low    = "#8E8CD8"
badge_text_color = "#1A1A1A"
)";
    createThemeFile("badge-color.toml", toml);

    auto theme = ThemeLoader::loadTheme(m_TempDir / "badge-color.toml");
    ASSERT_TRUE(theme.has_value());

    // #1A1A1A = (26/255, 26/255, 26/255) — near-black for light themes
    expectColorNear(theme->priorityBadgeTextColor, ImVec4(0x1A / 255.0F, 0x1A / 255.0F, 0x1A / 255.0F, 1.0F));
}

TEST_F(ThemeLoaderDiscoveryTest, LoadTheme_PriorityBadgeTextColor_DefaultsToWhiteWhenAbsent)
{
    // k_FullThemeTomlBody has no [priority] section, so badge_text_color is absent.
    // It should default to white (1,1,1,1).
    const std::string toml = std::string("[meta]\nname = \"No Badge Color\"\n\n") + k_FullThemeTomlBody;
    createThemeFile("no-badge-color.toml", toml);

    auto theme = ThemeLoader::loadTheme(m_TempDir / "no-badge-color.toml");
    ASSERT_TRUE(theme.has_value());

    // Default badge text color must be fully opaque white
    expectColorNear(theme->priorityBadgeTextColor, ImVec4(1.0F, 1.0F, 1.0F, 1.0F));
}

// ========== Array-format color parsing ==========

TEST_F(ThemeLoaderDiscoveryTest, LoadTheme_ArrayColorRgbForChartCpu)
{
    // [r, g, b] array exercises parseColorView array path; alpha defaults to 1.0
    const std::string toml = std::string("[meta]\nname = \"Array RGB Charts\"\n\n") + buildFullThemeWithCpuColor("[0.0, 0.47, 0.83]");
    createThemeFile("array-rgb-charts.toml", toml);

    auto theme = ThemeLoader::loadTheme(m_TempDir / "array-rgb-charts.toml");
    ASSERT_TRUE(theme.has_value());

    // cpu = [0.0, 0.47, 0.83] → approximately Windows Blue
    EXPECT_NEAR(theme->chartCpu.x, 0.0F, 0.02F);
    EXPECT_NEAR(theme->chartCpu.y, 0.47F, 0.02F);
    EXPECT_NEAR(theme->chartCpu.z, 0.83F, 0.02F);
    EXPECT_NEAR(theme->chartCpu.w, 1.0F, 0.01F); // alpha defaults to 1.0
}

TEST_F(ThemeLoaderDiscoveryTest, LoadTheme_ArrayColorRgbaForChartCpu)
{
    // [r, g, b, a] array exercises parseColorView with explicit alpha
    const std::string toml =
        std::string("[meta]\nname = \"Array RGBA Charts\"\n\n") + buildFullThemeWithCpuColor("[0.0, 0.47, 0.83, 0.75]");
    createThemeFile("array-rgba-charts.toml", toml);

    auto theme = ThemeLoader::loadTheme(m_TempDir / "array-rgba-charts.toml");
    ASSERT_TRUE(theme.has_value());

    // cpu = [0.0, 0.47, 0.83, 0.75] — explicit alpha 0.75
    EXPECT_NEAR(theme->chartCpu.x, 0.0F, 0.02F);
    EXPECT_NEAR(theme->chartCpu.y, 0.47F, 0.02F);
    EXPECT_NEAR(theme->chartCpu.z, 0.83F, 0.02F);
    EXPECT_NEAR(theme->chartCpu.w, 0.75F, 0.02F);
}

TEST_F(ThemeLoaderDiscoveryTest, LoadTheme_AccentsInArrayColorFormat)
{
    // Mixed [[r,g,b], [r,g,b,a], "#hex", ...] accents exercises parseColorNode array path
    // via loadColorArray<N>: each element dispatches through parseColorNode.
    constexpr std::string_view accentsValue = R"([
  [1.0, 0.0, 0.0],
  [0.0, 1.0, 0.0, 0.8],
  "#10893E", "#8E8CD8", "#F7630C", "#00B7C3", "#FFB900", "#E3008C"
])";
    const std::string toml = std::string("[meta]\nname = \"Accents Array Format\"\n\n") + buildFullThemeWithAccents(accentsValue);
    createThemeFile("accents-array-format.toml", toml);

    auto theme = ThemeLoader::loadTheme(m_TempDir / "accents-array-format.toml");
    ASSERT_TRUE(theme.has_value());

    // accents[0] = [1.0, 0.0, 0.0] → red, alpha defaults to 1.0
    EXPECT_NEAR(theme->accents[0].x, 1.0F, 0.02F);
    EXPECT_NEAR(theme->accents[0].y, 0.0F, 0.02F);
    EXPECT_NEAR(theme->accents[0].z, 0.0F, 0.02F);
    EXPECT_NEAR(theme->accents[0].w, 1.0F, 0.02F);

    // accents[1] = [0.0, 1.0, 0.0, 0.8] → green with alpha 0.8
    EXPECT_NEAR(theme->accents[1].x, 0.0F, 0.02F);
    EXPECT_NEAR(theme->accents[1].y, 1.0F, 0.02F);
    EXPECT_NEAR(theme->accents[1].z, 0.0F, 0.02F);
    EXPECT_NEAR(theme->accents[1].w, 0.8F, 0.02F);
}

// ========== loadThemeFromString (a thin wrapper over parseTheme(), which the theme fuzz target drives, #5223) ==========

// #5223: one TOML parse. Text that doesn't parse is one Unparsable problem naming its line through parseTheme(), and is
// refused the same way by the info-only read and by loadThemeFromString().
TEST_F(ThemeLoaderDiscoveryTest, EveryStringReadRefusesTextThatDoesntParseThroughTheOneParser)
{
    const std::string broken = "[meta]\nname = \"Broken\"\n[accents\n";
    const auto parsed = ThemeLoader::parseTheme(broken, "broken.toml");
    ASSERT_FALSE(parsed.has_value());
    EXPECT_EQ(parsed.error().kind, ThemeLoadProblem::Kind::Unparsable);
    EXPECT_TRUE(parsed.error().reason.starts_with("line 3: ")) << parsed.error().reason;
    EXPECT_FALSE(ThemeLoader::loadThemeInfoFromString(broken, "broken.toml").has_value());
    EXPECT_FALSE(ThemeLoader::loadThemeFromString(broken, "broken.toml").has_value());

    const std::string fine = "[meta]\nname = \"Fine\"\n";
    const auto info = ThemeLoader::loadThemeInfoFromString(fine, "fine.toml");
    ASSERT_TRUE(info.has_value());
    EXPECT_EQ(info->id, "fine");
    EXPECT_EQ(info->name, "Fine");
    ASSERT_TRUE(ThemeLoader::parseTheme(fine, "fine.toml").has_value());
    EXPECT_EQ(ThemeLoader::parseTheme(fine, "fine.toml")->info.name, info->name) << "the same metadata either way";
}

TEST_F(ThemeLoaderDiscoveryTest, LoadThemeFromString_MatchesLoadThemeOnTheSameText)
{
    const std::string toml = R"(
[meta]
name = "Same Either Way"

[accents]
colors = ["#0078D4", [0.0, 1.0, 0.0, 0.5]]

[charts]
cpu = "#336699"
memory = [0.2, 0.4, 0.6]

[ui.window]
border = "#11223344"
)";
    createThemeFile("same.toml", toml);

    const auto fromFile = ThemeLoader::loadTheme(m_TempDir / "same.toml");
    const auto fromString = ThemeLoader::loadThemeFromString(toml, "same.toml");
    ASSERT_TRUE(fromFile.has_value());
    ASSERT_TRUE(fromString.has_value());

    EXPECT_EQ(fromString->name, fromFile->name);
    const auto expectSameColour = [](const ImVec4& a, const ImVec4& b)
    {
        EXPECT_FLOAT_EQ(a.x, b.x);
        EXPECT_FLOAT_EQ(a.y, b.y);
        EXPECT_FLOAT_EQ(a.z, b.z);
        EXPECT_FLOAT_EQ(a.w, b.w);
    };
    expectSameColour(fromString->accents[0], fromFile->accents[0]);
    expectSameColour(fromString->accents[1], fromFile->accents[1]);
    expectSameColour(fromString->chartCpu, fromFile->chartCpu);
    expectSameColour(fromString->chartMemory, fromFile->chartMemory);
    // Fallbacks derived from other colours, and a missing required colour (error magenta).
    expectSameColour(fromString->chartCpuFill, fromFile->chartCpuFill);
    expectSameColour(fromString->plotGrid, fromFile->plotGrid);
    expectSameColour(fromString->windowBg, fromFile->windowBg);
}

TEST(ThemeLoaderTest, LoadThemeFromString_AColourOfTheWrongTypeIsErrorMagenta)
{
    // A number, or an array of fewer than three components, is no colour: each reads as error magenta
    // (as an invalid hex string does) instead of failing the whole theme.
    const auto scheme = ThemeLoader::loadThemeFromString(R"(
[meta]
name = "Wrong Types"

[accents]
colors = [7, [0.5, 0.5]]

[charts]
cpu = 42
memory = [0.1]
)",
                                                         "wrong-types.toml");
    ASSERT_TRUE(scheme.has_value());
    const auto expectMagenta = [](const ImVec4& colour)
    {
        EXPECT_FLOAT_EQ(colour.x, 1.0F);
        EXPECT_FLOAT_EQ(colour.y, 0.0F);
        EXPECT_FLOAT_EQ(colour.z, 1.0F);
        EXPECT_FLOAT_EQ(colour.w, 1.0F);
    };
    // value_or, not ->: clang-tidy's optional check does not model ASSERT_TRUE's early return.
    const ColorScheme loaded = scheme.value_or(ColorScheme{});
    expectMagenta(loaded.accents[0]);
    expectMagenta(loaded.accents[1]);
    expectMagenta(loaded.chartCpu);
    expectMagenta(loaded.chartMemory);
}

// #2318: TOML accepts nan and inf, and ImGui's float-to-byte colour conversion is undefined for them.
// An array colour with a non-finite (or non-numeric) component is error magenta, in both array paths
// (a single colour and an accents entry); a finite component outside [0, 1] -- including one too big
// for a float -- is clamped into it.
TEST(ThemeLoaderTest, LoadThemeFromString_NonFiniteArrayColourIsErrorMagentaAndOutOfRangeIsClamped)
{
    const auto scheme = ThemeLoader::loadThemeFromString(R"(
[meta]
name = "Non-finite"

[accents]
colors = [[nan, 0.5, 0.5], [0.5, inf, 0.5], [0.5, 0.5, -inf], [0.5, 0.5, 0.5, nan], [1, 0, 0]]

[semantic]
text_primary = [nan, 0.5, 0.5, 1.0]
text_error = [0.5, 0.5, 0.5, inf]
text_warning = ["red", 0.5, 0.5]

[charts]
cpu = [1e300, -1e300, 0.5, 2.0]
memory = [-0.25, 1.5, 0.25]
)",
                                                         "non-finite.toml");
    ASSERT_TRUE(scheme.has_value());
    // value_or, not ->: clang-tidy's optional check does not model ASSERT_TRUE's early return.
    const ColorScheme loaded = scheme.value_or(ColorScheme{});
    const auto expectColour = [](const ImVec4& colour, float r, float g, float b, float a)
    {
        EXPECT_FLOAT_EQ(colour.x, r);
        EXPECT_FLOAT_EQ(colour.y, g);
        EXPECT_FLOAT_EQ(colour.z, b);
        EXPECT_FLOAT_EQ(colour.w, a);
    };
    const auto expectMagenta = [&expectColour](const ImVec4& colour)
    {
        expectColour(colour, 1.0F, 0.0F, 1.0F, 1.0F);
    };

    expectMagenta(loaded.accents[0]);
    expectMagenta(loaded.accents[1]);
    expectMagenta(loaded.accents[2]);
    expectMagenta(loaded.accents[3]);
    expectColour(loaded.accents[4], 1.0F, 0.0F, 0.0F, 1.0F); // integer components still read
    expectMagenta(loaded.textPrimary);
    expectMagenta(loaded.textError);
    expectMagenta(loaded.textWarning);
    expectColour(loaded.chartCpu, 1.0F, 0.0F, 0.5F, 1.0F);
    expectColour(loaded.chartMemory, 0.0F, 1.0F, 0.25F, 1.0F);
}

TEST(ThemeLoaderTest, LoadThemeFromString_InvalidTomlReturnsNullopt)
{
    EXPECT_FALSE(ThemeLoader::loadThemeFromString("[meta\nname = \"Broken\"\n").has_value());
}

// #1196: a theme written before the metric roles existed draws exactly as it did -- each role falls back
// to the field it used to borrow, line and fill.
TEST(ThemeLoaderTest, MetricRolesFallBackToTheFieldsTheyBorrowed)
{
    const auto scheme = ThemeLoader::loadThemeFromString(k_FullThemeTomlBody, "no-roles.toml");
    ASSERT_TRUE(scheme.has_value());
    const auto expectSame = [](const ImVec4& actual, const ImVec4& expected, const char* role)
    {
        EXPECT_FLOAT_EQ(actual.x, expected.x) << role;
        EXPECT_FLOAT_EQ(actual.y, expected.y) << role;
        EXPECT_FLOAT_EQ(actual.z, expected.z) << role;
        EXPECT_FLOAT_EQ(actual.w, expected.w) << role;
    };
    expectSame(scheme->chartCpuTotal, scheme->chartCpu, "cpu_total");
    expectSame(scheme->chartMemoryCached, scheme->chartCpu, "memory_cached");
    expectSame(scheme->chartMemoryCachedFill, scheme->chartCpuFill, "memory_cached_fill");
    expectSame(scheme->chartMemoryShared, scheme->chartCpu, "memory_shared");
    expectSame(scheme->chartSwap, scheme->chartIo, "swap");
    expectSame(scheme->chartSwapFill, scheme->chartIoFill, "swap_fill");
    expectSame(scheme->chartMemoryVirtual, scheme->chartIo, "memory_virtual");
    expectSame(scheme->chartMemoryVirtualFill, scheme->chartIoFill, "memory_virtual_fill");
    expectSame(scheme->chartMemoryPrivate, scheme->chartCpu, "memory_private");
    expectSame(scheme->chartMemorySwap, scheme->chartIo, "memory_swap");
    expectSame(scheme->chartMemorySwapFill, scheme->chartIoFill, "memory_swap_fill");
    expectSame(scheme->chartPower, scheme->chartCpu, "power");
    expectSame(scheme->chartPowerFill, scheme->chartCpuFill, "power_fill");
    expectSame(scheme->chartBattery, scheme->chartMemory, "battery");
    expectSame(scheme->chartBatteryFill, scheme->chartMemoryFill, "battery_fill");
    expectSame(scheme->chartThreads, scheme->chartCpu, "threads");
    expectSame(scheme->chartThreadsFill, scheme->chartCpuFill, "threads_fill");
    expectSame(scheme->chartHandles, scheme->chartMemory, "handles");
    expectSame(scheme->chartHandlesFill, scheme->chartMemoryFill, "handles_fill");
    expectSame(scheme->chartPageFaults, scheme->accents[3], "page_faults");
    expectSame(scheme->chartGdi, scheme->accents[4], "gdi");
}

// #1196: a role's own colour is read; without its own fill it gets a translucent one, and Shared and
// Virtual follow Cached and Swap unless they are set too.
TEST(ThemeLoaderTest, MetricRolesAreReadAndDeriveTheirFills)
{
    const auto scheme = ThemeLoader::loadThemeFromString(buildFullThemeWithCpuColor("\"#0078D4\"\n"
                                                                                    "memory_cached = \"#00FF80\"\n"
                                                                                    "swap = \"#8000FF\"\n"
                                                                                    "swap_fill = \"#8000FF40\"\n"
                                                                                    "memory_virtual = \"#A040FF\"\n"
                                                                                    "power = \"#FFE000\"\n"
                                                                                    "page_faults = \"#FF80C0\""),
                                                         "roles.toml");
    ASSERT_TRUE(scheme.has_value());
    expectColorNear(scheme->chartMemoryCached, ThemeLoader::hexToImVec4("#00FF80"));
    expectColorNear(scheme->chartMemoryCachedFill, ThemeLoader::hexToImVec4("#00FF8059")); // 0.35 alpha
    expectColorNear(scheme->chartMemoryShared, scheme->chartMemoryCached);
    expectColorNear(scheme->chartSwap, ThemeLoader::hexToImVec4("#8000FF"));
    expectColorNear(scheme->chartSwapFill, ThemeLoader::hexToImVec4("#8000FF40"));
    expectColorNear(scheme->chartMemoryVirtual, ThemeLoader::hexToImVec4("#A040FF"));
    // Process Private and Swap (#1885) borrow Shared and system Swap when they are left out.
    expectColorNear(scheme->chartMemoryPrivate, scheme->chartMemoryShared);
    expectColorNear(scheme->chartMemorySwap, scheme->chartSwap);
    expectColorNear(scheme->chartMemorySwapFill, scheme->chartSwapFill);
    expectColorNear(scheme->chartPower, ThemeLoader::hexToImVec4("#FFE000"));
    expectColorNear(scheme->chartPageFaults, ThemeLoader::hexToImVec4("#FF80C0"));
    // Roles left out still borrow.
    expectColorNear(scheme->chartThreads, scheme->chartCpu);
    expectColorNear(scheme->chartGdi, scheme->accents[4]);
}

// #1885: process Private and Swap are read like the other roles, with fills derived from their lines.
TEST(ThemeLoaderTest, ProcessPrivateAndSwapRolesAreRead)
{
    const auto scheme = ThemeLoader::loadThemeFromString(buildFullThemeWithCpuColor("\"#0078D4\"\n"
                                                                                    "memory_private = \"#40C080\"\n"
                                                                                    "memory_swap = \"#9060D0\"\n"
                                                                                    "memory_swap_fill = \"#9060D040\""),
                                                         "private-swap.toml");
    ASSERT_TRUE(scheme.has_value());
    expectColorNear(scheme->chartMemoryPrivate, ThemeLoader::hexToImVec4("#40C080"));
    expectColorNear(scheme->chartMemoryPrivateFill, ThemeLoader::hexToImVec4("#40C08059")); // 0.35 alpha
    expectColorNear(scheme->chartMemorySwap, ThemeLoader::hexToImVec4("#9060D0"));
    expectColorNear(scheme->chartMemorySwapFill, ThemeLoader::hexToImVec4("#9060D040"));
}

// ========== frameBorder: the outline of checkboxes, text fields and combos (#1923) ==========

/// The test theme body with @p line added to its [ui.frame] table.
std::string withFrameLine(std::string_view line)
{
    std::string toml = k_FullThemeTomlBody;
    const std::string_view table = "[ui.frame]\n";
    const auto at = toml.find(table);
    EXPECT_NE(at, std::string::npos);
    toml.insert(at + table.size(), std::string(line) + "\n");
    return toml;
}

/// The surfaces a frame-drawn control sits on: the window, a card and a popup, opaque.
std::array<ImVec4, 3> controlSurfaces(const ColorScheme& scheme)
{
    const ImVec4 window = ColorContrast::flattenOver(scheme.windowBg, scheme.windowBg);
    return {window,
            ColorContrast::flattenOver(scheme.childBg, window),
            ColorContrast::flattenOver(scheme.popupBg, ColorContrast::flattenOver(scheme.modalWindowDimBg, window))};
}

// A theme without ui.frame.border gets its window border, moved toward its text until the outline
// reaches 3:1 on every surface, opaque.
TEST(ThemeLoaderTest, FrameBorderIsTheWindowBorderRaisedToTheOutlineFloor)
{
    const auto scheme = ThemeLoader::loadThemeFromString(k_FullThemeTomlBody, "frame-border.toml");
    ASSERT_TRUE(scheme.has_value());
    ASSERT_LT(ColorContrast::contrastRatio(scheme->border, scheme->windowBg), ColorContrast::FRAME_BORDER_CONTRAST_MIN);
    for (const ImVec4& surface : controlSurfaces(*scheme))
    {
        EXPECT_GE(ColorContrast::contrastRatio(scheme->frameBorder, surface), ColorContrast::FRAME_BORDER_CONTRAST_MIN);
    }
    EXPECT_FLOAT_EQ(scheme->frameBorder.w, 1.0F);
    // Lighter than the border it started from (a dark theme), toward the white text, but short of it.
    EXPECT_GT(scheme->frameBorder.x, scheme->border.x);
    EXPECT_LT(scheme->frameBorder.x, scheme->textPrimary.x);
}

// A theme's own ui.frame.border is used as it is when it already stands out...
TEST(ThemeLoaderTest, FrameBorderFromTheThemeIsKeptWhenItStandsOut)
{
    const auto scheme = ThemeLoader::loadThemeFromString(withFrameLine("border = \"#A0A0A0\""), "frame-border.toml");
    ASSERT_TRUE(scheme.has_value());
    expectColorNear(scheme->frameBorder, ThemeLoader::hexToImVec4("#A0A0A0"));
}

// ...and raised to the floor, like the window border, when it does not.
TEST(ThemeLoaderTest, FrameBorderFromTheThemeIsRaisedWhenTooFaint)
{
    const auto scheme = ThemeLoader::loadThemeFromString(withFrameLine("border = \"#2A2A2A\""), "frame-border.toml");
    ASSERT_TRUE(scheme.has_value());
    for (const ImVec4& surface : controlSurfaces(*scheme))
    {
        EXPECT_GE(ColorContrast::contrastRatio(scheme->frameBorder, surface), ColorContrast::FRAME_BORDER_CONTRAST_MIN);
    }
}

// ========== Button fills: a button stands out from the window, cards and dialogs (#1976) ==========

/// The test theme body with its [ui.button] fills replaced by @p normal, @p hovered and @p active.
std::string withButtonFills(std::string_view normal, std::string_view hovered, std::string_view active)
{
    std::string toml = k_FullThemeTomlBody;
    const std::string_view fills = "[ui.button]\nnormal = \"#333337\"\nhovered = \"#3E3E42\"\nactive = \"#0078D4\"\n";
    const auto at = toml.find(fills);
    EXPECT_NE(at, std::string::npos);
    toml.replace(at,
                 fills.size(),
                 "[ui.button]\nnormal = \"" + std::string(normal) + "\"\nhovered = \"" + std::string(hovered) + "\"\nactive = \"" +
                     std::string(active) + "\"\n");
    return toml;
}

/// The test theme body with its text_primary replaced by @p text.
std::string withTextPrimary(std::string_view text)
{
    std::string toml = k_FullThemeTomlBody;
    const std::string_view line = "text_primary = \"#FFFFFF\"";
    const auto at = toml.find(line);
    EXPECT_NE(at, std::string::npos);
    toml.replace(at, line.size(), "text_primary = \"" + std::string(text) + "\"");
    return toml;
}

/// The lowest contrast @p fill has on any of the surfaces a button is drawn on.
float weakestButtonContrast(const ImVec4& fill, const ColorScheme& scheme)
{
    float weakest = 21.0F;
    for (const ImVec4& surface : controlSurfaces(scheme))
    {
        weakest = std::min(weakest, ColorContrast::contrastRatio(ColorContrast::flattenOver(fill, surface), surface));
    }
    return weakest;
}

// The test theme fills its buttons with #333337, 1.05:1 on its popup: the fill is moved toward the
// white text until it reaches the floor on every surface, opaque, with the label still readable.
TEST(ThemeLoaderTest, ButtonFillIsRaisedUntilItStandsOutOnEverySurface)
{
    const auto loaded = ThemeLoader::loadThemeFromString(k_FullThemeTomlBody, "button-fill.toml");
    ASSERT_TRUE(loaded.has_value());
    const ColorScheme scheme = loaded.value_or(ColorScheme{});
    const ImVec4 themed = ThemeLoader::hexToImVec4("#333337");
    ASSERT_LT(weakestButtonContrast(themed, scheme), ColorContrast::BUTTON_FILL_CONTRAST_MIN);

    EXPECT_GE(weakestButtonContrast(scheme.button, scheme), ColorContrast::BUTTON_FILL_CONTRAST_MIN);
    EXPECT_FLOAT_EQ(scheme.button.w, 1.0F);
    EXPECT_GE(ColorContrast::contrastRatio(scheme.textPrimary, scheme.button), ColorContrast::TEXT_CONTRAST_MIN);
    // Lighter than the theme's fill, toward the white text, but nowhere near it.
    EXPECT_GT(scheme.button.x, themed.x);
    EXPECT_LT(scheme.button.x, 0.5F);
}

// Hovering and pressing stay visibly different from the raised resting fill, and stand out too.
TEST(ThemeLoaderTest, ButtonHoverAndPressStayDistinctFromTheRaisedFill)
{
    const auto loaded = ThemeLoader::loadThemeFromString(k_FullThemeTomlBody, "button-fill.toml");
    ASSERT_TRUE(loaded.has_value());
    const ColorScheme scheme = loaded.value_or(ColorScheme{});
    const ImVec4 window = ColorContrast::flattenOver(scheme.windowBg, scheme.windowBg);
    const ImVec4 resting = ColorContrast::flattenOver(scheme.button, window);
    for (const ImVec4& state : std::array{scheme.buttonHovered, scheme.buttonActive})
    {
        EXPECT_GE(weakestButtonContrast(state, scheme), ColorContrast::BUTTON_FILL_CONTRAST_MIN);
        EXPECT_GE(ColorContrast::contrastRatio(ColorContrast::flattenOver(state, window), resting),
                  ColorContrast::BUTTON_STATE_CONTRAST_MIN);
    }
    // The pressed fill (#0078D4) already stood out from everything, so it is the theme's own.
    expectColorNear(scheme.buttonActive, ThemeLoader::hexToImVec4("#0078D4"));
}

// Fills that already stand out are the theme's own, exactly.
TEST(ThemeLoaderTest, ButtonFillsThatStandOutAreKept)
{
    const auto loaded = ThemeLoader::loadThemeFromString(withButtonFills("#5A5A5A", "#6A6A6A", "#0078D4"), "button-fill.toml");
    ASSERT_TRUE(loaded.has_value());
    const ColorScheme scheme = loaded.value_or(ColorScheme{});
    expectColorNear(scheme.button, ThemeLoader::hexToImVec4("#5A5A5A"), 0.0F);
    expectColorNear(scheme.buttonHovered, ThemeLoader::hexToImVec4("#6A6A6A"), 0.0F);
    expectColorNear(scheme.buttonActive, ThemeLoader::hexToImVec4("#0078D4"), 0.0F);
}

// A translucent hovered fill is judged against the resting fill on every surface, not only the window:
// white at 20% is 1.27:1 from #5A5A5A over the window but blends to 1.05:1 on the popup, so it is
// replaced by an opaque fill that stays apart everywhere.
TEST(ThemeLoaderTest, ATranslucentHoverIsKeptApartFromRestingOnEverySurface)
{
    const auto loaded = ThemeLoader::loadThemeFromString(withButtonFills("#5A5A5A", "#FFFFFF33", "#0078D4"), "button-fill.toml");
    ASSERT_TRUE(loaded.has_value());
    const ColorScheme scheme = loaded.value_or(ColorScheme{});
    const ImVec4 themedHover = ThemeLoader::hexToImVec4("#FFFFFF33");
    const ImVec4 window = ColorContrast::flattenOver(scheme.windowBg, scheme.windowBg);
    ASSERT_GE(
        ColorContrast::contrastRatio(ColorContrast::flattenOver(themedHover, window), ColorContrast::flattenOver(scheme.button, window)),
        ColorContrast::BUTTON_STATE_CONTRAST_MIN); // what the window-only check accepted

    EXPECT_FLOAT_EQ(scheme.buttonHovered.w, 1.0F); // derived, not the theme's translucent fill
    for (const ImVec4& surface : controlSurfaces(scheme))
    {
        EXPECT_GE(ColorContrast::contrastRatio(ColorContrast::flattenOver(scheme.buttonHovered, surface),
                                               ColorContrast::flattenOver(scheme.button, surface)),
                  ColorContrast::BUTTON_STATE_CONTRAST_MIN);
    }
}

// The label comes first: with a dim grey text, raising the fill to the floor would take the label
// below 4.5:1, so the fill moves only as far as the label allows.
TEST(ThemeLoaderTest, ButtonFillStopsBeforeTheLabelBecomesHardToRead)
{
    const auto loaded = ThemeLoader::loadThemeFromString(withTextPrimary("#A8A8A8"), "button-fill.toml");
    ASSERT_TRUE(loaded.has_value());
    const ColorScheme scheme = loaded.value_or(ColorScheme{});
    const ImVec4 themed = ThemeLoader::hexToImVec4("#333337");
    EXPECT_GE(ColorContrast::contrastRatio(scheme.textPrimary, scheme.button), ColorContrast::TEXT_CONTRAST_MIN);
    EXPECT_GT(scheme.button.x, themed.x);                                                             // moved as far as it could...
    EXPECT_LT(weakestButtonContrast(scheme.button, scheme), ColorContrast::BUTTON_FILL_CONTRAST_MIN); // ...short of the floor
}

// ========== selectionPrimary: the marker of a multi-selection's primary row (#1926) ==========

/// The test theme body with @p line added to its [ui.table] table.
std::string withTableLine(std::string_view line)
{
    std::string toml = k_FullThemeTomlBody;
    const std::string_view table = "[ui.table]\n";
    const auto at = toml.find(table);
    EXPECT_NE(at, std::string::npos);
    toml.insert(at + table.size(), std::string(line) + "\n");
    return toml;
}

/// The selection fill of a plain and of a striped row, opaque: what the marker is drawn on.
std::array<ImVec4, 2> selectedRows(const ColorScheme& scheme)
{
    const ImVec4 window = ColorContrast::flattenOver(scheme.windowBg, scheme.windowBg);
    return {
        ColorContrast::flattenOver(scheme.header, ColorContrast::flattenOver(scheme.tableRowBg, window)),
        ColorContrast::flattenOver(scheme.header, ColorContrast::flattenOver(scheme.tableRowBgAlt, window)),
    };
}

// A theme without ui.table.selection_primary gets its focus colour (nav_highlight), moved toward its
// text until it reaches 3:1 on the selected rows, opaque, keeping its hue.
TEST(ThemeLoaderTest, SelectionPrimaryIsTheFocusColourRaisedToTheFloor)
{
    const auto loaded = ThemeLoader::loadThemeFromString(k_FullThemeTomlBody, "selection-primary.toml");
    ASSERT_TRUE(loaded.has_value());
    const ColorScheme scheme = loaded.value_or(ColorScheme{});
    ASSERT_LT(ColorContrast::contrastRatio(scheme.navHighlight, selectedRows(scheme)[0]), ColorContrast::SELECTION_PRIMARY_CONTRAST_MIN);
    for (const ImVec4& row : selectedRows(scheme))
    {
        EXPECT_GE(ColorContrast::contrastRatio(scheme.selectionPrimary, row), ColorContrast::SELECTION_PRIMARY_CONTRAST_MIN);
    }
    EXPECT_FLOAT_EQ(scheme.selectionPrimary.w, 1.0F);
    // Still blue (#0078D4 lightened toward the white text), not the text colour itself.
    EXPECT_GT(scheme.selectionPrimary.z, scheme.selectionPrimary.x);
    EXPECT_GT(scheme.selectionPrimary.x, scheme.navHighlight.x);
}

// A theme's own ui.table.selection_primary is used as it is when it already stands out...
TEST(ThemeLoaderTest, SelectionPrimaryFromTheThemeIsKeptWhenItStandsOut)
{
    const auto loaded = ThemeLoader::loadThemeFromString(withTableLine("selection_primary = \"#FFB900\""), "selection-primary.toml");
    ASSERT_TRUE(loaded.has_value());
    const ColorScheme scheme = loaded.value_or(ColorScheme{});
    expectColorNear(scheme.selectionPrimary, ThemeLoader::hexToImVec4("#FFB900"));
}

// ...and raised to the floor when it does not.
TEST(ThemeLoaderTest, SelectionPrimaryFromTheThemeIsRaisedWhenTooFaint)
{
    const auto loaded = ThemeLoader::loadThemeFromString(withTableLine("selection_primary = \"#3A3A3A\""), "selection-primary.toml");
    ASSERT_TRUE(loaded.has_value());
    const ColorScheme scheme = loaded.value_or(ColorScheme{});
    for (const ImVec4& row : selectedRows(scheme))
    {
        EXPECT_GE(ColorContrast::contrastRatio(scheme.selectionPrimary, row), ColorContrast::SELECTION_PRIMARY_CONTRAST_MIN);
    }
}

// ========== loadThemeInfoFromString (a hand-off's user themes, read through the folder held, #3774, #4094) ==========

/// spdlog's default logger captured for the test's length, so a test can read what was logged.
class ThemeInfoFromStringTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        m_PreviousLogger = spdlog::default_logger();
        spdlog::set_default_logger(
            std::make_shared<spdlog::logger>("theme-info-from-string-test", std::make_shared<spdlog::sinks::ostream_sink_st>(m_Log)));
    }

    void TearDown() override
    {
        spdlog::set_default_logger(m_PreviousLogger);
    }

    [[nodiscard]] std::string log() const
    {
        return m_Log.str();
    }

  private:
    std::ostringstream m_Log;
    std::shared_ptr<spdlog::logger> m_PreviousLogger;
};

#ifndef _WIN32
// #4327: a theme's id is its file name, saved in config.toml when it's chosen. One that isn't valid UTF-8 gets U+FFFD,
// as a lone surrogate does on Windows (#4315): valid to save, the same id next run, and the theme read by its own path.
TEST_F(ThemeInfoFromStringTest, AThemeWhoseFileNameIsntValidUtf8HasAReplacementInItsId)
{
    const std::filesystem::path path("themes/caf\xE9.toml");
    const auto info = ThemeLoader::loadThemeInfoFromString("[meta]\nname = \"Caf\"\n", path);
    ASSERT_TRUE(info.has_value());
    EXPECT_EQ(info->id, "caf\xEF\xBF\xBD");
    EXPECT_EQ(info->path, path) << "still read by its own path";
}
#endif

TEST_F(ThemeInfoFromStringTest, AValidThemeIsNamedByItsMetaAndIdentifiedByItsFile)
{
    const std::filesystem::path path = std::filesystem::path("handed-over") / "themes" / "my-theme.toml";
    const auto info = ThemeLoader::loadThemeInfoFromString("[meta]\nname = \"My Theme\"\ndescription = \"From a hand-off\"\n", path);
    ASSERT_TRUE(info.has_value());
    EXPECT_EQ(info->id, "my-theme") << "the file's stem";
    EXPECT_EQ(info->name, "My Theme");
    EXPECT_EQ(info->description, "From a hand-off");
    EXPECT_EQ(info->path, path) << "the file it came from, though nothing is opened";
}

TEST_F(ThemeInfoFromStringTest, AnIdIsReadFromANonAsciiFileNameAsUtf8)
{
    const auto info = ThemeLoader::loadThemeInfoFromString("[meta]\nname = \"Th\xC3\xA8me\"\n", std::filesystem::path(u8"thème.toml"));
    ASSERT_TRUE(info.has_value());
    EXPECT_EQ(info->id, "th\xC3\xA8me");
    EXPECT_EQ(info->name, "Th\xC3\xA8me");
}

TEST_F(ThemeInfoFromStringTest, MissingMetaFieldsFallBackToTheFilesId)
{
    const auto noMeta = ThemeLoader::loadThemeInfoFromString(k_FullThemeTomlBody, "no-meta.toml");
    ASSERT_TRUE(noMeta.has_value());
    EXPECT_EQ(noMeta->name, "no-meta");
    EXPECT_TRUE(noMeta->description.empty());

    const auto noName = ThemeLoader::loadThemeInfoFromString("[meta]\ndescription = \"Unnamed\"\n", "no-name.toml");
    ASSERT_TRUE(noName.has_value());
    EXPECT_EQ(noName->name, "no-name");
    EXPECT_EQ(noName->description, "Unnamed");

    const auto noDescription = ThemeLoader::loadThemeInfoFromString("[meta]\nname = \"Mine\"\n", "no-description.toml");
    ASSERT_TRUE(noDescription.has_value());
    EXPECT_EQ(noDescription->name, "Mine");
    EXPECT_TRUE(noDescription->description.empty());

    const auto empty = ThemeLoader::loadThemeInfoFromString("", "empty.toml");
    ASSERT_TRUE(empty.has_value()) << "an empty file is valid TOML";
    EXPECT_EQ(empty->name, "empty");

    // A [meta] that isn't a table, or a name that isn't a string, is no name at all.
    const auto metaNotATable = ThemeLoader::loadThemeInfoFromString("meta = 3\n", "meta-not-a-table.toml");
    ASSERT_TRUE(metaNotATable.has_value());
    EXPECT_EQ(metaNotATable->name, "meta-not-a-table");
    const auto nameNotAString = ThemeLoader::loadThemeInfoFromString("[meta]\nname = 7\n", "name-not-a-string.toml");
    ASSERT_TRUE(nameNotAString.has_value());
    EXPECT_EQ(nameNotAString->name, "name-not-a-string");
    EXPECT_TRUE(log().empty()) << log();
}

// Invalid TOML is no theme, and the failure names the file the text came from, so a user can find it.
TEST_F(ThemeInfoFromStringTest, InvalidTomlIsNoThemeAndTheMessageNamesItsFile)
{
    const std::filesystem::path path = std::filesystem::path("handed-over") / "themes" / "broken.toml";
    EXPECT_FALSE(ThemeLoader::loadThemeInfoFromString("[meta\nname = \"Broken\"\n", path).has_value());
    const std::string logged = log();
    EXPECT_TRUE(logged.contains("Failed to parse theme")) << logged;
    EXPECT_TRUE(logged.contains(Core::pathToUtf8(path))) << logged;
}

TEST_F(ThemeInfoFromStringTest, MatchesLoadThemeInfoOnTheSameText)
{
    const std::filesystem::path dir = std::filesystem::temp_directory_path() / "tasksmack_theme_info_from_string";
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    ASSERT_FALSE(ec) << ec.message();
    const std::string toml = "[meta]\nname = \"Same Either Way\"\ndescription = \"Both readers\"\n";
    const std::filesystem::path path = dir / "same.toml";
    {
        std::ofstream file(path, std::ios::binary | std::ios::trunc);
        file << toml;
    }
    const auto fromFile = ThemeLoader::loadThemeInfo(path);
    const auto fromString = ThemeLoader::loadThemeInfoFromString(toml, path);
    std::filesystem::remove_all(dir, ec);
    ASSERT_TRUE(fromFile.has_value());
    ASSERT_TRUE(fromString.has_value());
    EXPECT_EQ(fromString->id, fromFile->id);
    EXPECT_EQ(fromString->name, fromFile->name);
    EXPECT_EQ(fromString->description, fromFile->description);
    EXPECT_EQ(fromString->path, fromFile->path);
}

// ========== Accents a theme doesn't give (#4427) ==========

/// The log captured, as for loadThemeInfoFromString.
class ThemeAccentsTest : public ThemeInfoFromStringTest
{};

/// k_FullThemeTomlBody under a [meta] naming it @p name, with no `accents.colors` key at all.
[[nodiscard]] auto namedThemeWithoutAccents(std::string_view name) -> std::string
{
    std::string body = k_FullThemeTomlBody;
    const std::size_t start = body.find("colors = [");
    const std::size_t end = body.find('\n', start);
    if (start == std::string::npos || end == std::string::npos)
    {
        throw std::runtime_error("namedThemeWithoutAccents: colors key not found in k_FullThemeTomlBody");
    }
    body.erase(start, end - start);
    return std::format("[meta]\nname = \"{}\"\n{}", name, body);
}

// #4427: a missing, short or non-array accents.colors left the accents a theme didn't give as a zero ImVec4,
// transparent: invisible title and status bar text, Network interface lines, and Page Faults and GDI series
// (which fall back to accents 3 and 4). Each is now the fallback theme's, and a warning names the theme.
TEST_F(ThemeAccentsTest, AccentsAThemeDoesntGiveAreTheFallbackThemesWithAWarning)
{
    const auto fallback = ThemeLoader::loadThemeFromString(FALLBACK_THEME_TOML, "fallback");
    ASSERT_TRUE(fallback.has_value());
    const ColorScheme reference = fallback.value_or(ColorScheme{});

    struct Case
    {
        const char* name;
        std::string toml;
        std::size_t given;
    };
    const std::vector<Case> cases{
        {
            .name = "Short Accents",
            .toml = "[meta]\nname = \"Short Accents\"\n" + buildFullThemeWithAccents(R"(["#42A5F5", "#FF7043"])"),
            .given = 2,
        },
        {
            .name = "Accents Not An Array",
            .toml = "[meta]\nname = \"Accents Not An Array\"\n" + buildFullThemeWithAccents(R"("#42A5F5")"),
            .given = 0,
        },
        {.name = "No Accents", .toml = namedThemeWithoutAccents("No Accents"), .given = 0},
    };
    for (const Case& themeCase : cases)
    {
        SCOPED_TRACE(themeCase.name);
        const auto loaded = ThemeLoader::loadThemeFromString(themeCase.toml, "accents.toml");
        ASSERT_TRUE(loaded.has_value());
        const ColorScheme scheme = loaded.value_or(ColorScheme{});
        for (std::size_t i = 0; i < scheme.accents.size(); ++i)
        {
            EXPECT_GT(scheme.accents[i].w, 0.0F) << "accent " << i;
            if (i >= themeCase.given)
            {
                expectColorNear(scheme.accents[i], reference.accents[i]);
            }
        }
        if (themeCase.given > 0)
        {
            expectColorNear(scheme.accents[0], ImVec4(0x42 / 255.0F, 0xA5 / 255.0F, 0xF5 / 255.0F, 1.0F)); // its own, kept
        }
        EXPECT_GT(scheme.chartPageFaults.w, 0.0F);
        EXPECT_GT(scheme.chartGdi.w, 0.0F);
        const std::string logged = log();
        EXPECT_TRUE(
            logged.contains(std::format("Theme '{}' gives {} of the 8 colors in 'accents.colors'", themeCase.name, themeCase.given)))
            << logged;
    }
}

// #4427: a theme that gives all 8 accents logs no accents warning.
TEST_F(ThemeAccentsTest, AThemeWithEveryAccentLogsNoAccentsWarning)
{
    ASSERT_TRUE(ThemeLoader::loadThemeFromString(k_FullThemeTomlBody, "full.toml").has_value());
    EXPECT_FALSE(log().contains("accents.colors")) << log();
}

} // namespace
} // namespace UI
