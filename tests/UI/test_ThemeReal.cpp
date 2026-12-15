/// @file test_ThemeReal.cpp
/// @brief The real UI::Theme (#1547), in its own test executable (TaskSmackThemeTests): the main one
/// links tests/Mocks/ThemeStub.cpp, which defines the same symbols. Covers theme discovery and loading
/// from the bundled themes, switching by id (deferred to the frame boundary), font-size and display-scale
/// changes, and applyImGuiStyle() against a live headless ImGui/ImPlot context.

#include "UI/ColorContrast.h"
#include "UI/FrameOutline.h"
#include "UI/Theme.h"

#include <gtest/gtest.h>
#include <imgui.h>
#include <implot.h>
#include <spdlog/logger.h>
#include <spdlog/sinks/ostream_sink.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <filesystem>
#include <format>
#include <memory>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace UI
{
namespace
{

class ThemeRealTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        m_ImGui = ImGui::CreateContext();
        m_ImPlot = ImPlot::CreateContext();
        Theme::get().loadThemes(std::filesystem::path(TASKSMACK_SOURCE_THEMES_DIR));
    }

    void TearDown() override
    {
        ImPlot::DestroyContext(m_ImPlot);
        ImGui::DestroyContext(m_ImGui);
    }

  private:
    ImGuiContext* m_ImGui = nullptr;
    ImPlotContext* m_ImPlot = nullptr;
};

TEST_F(ThemeRealTest, DiscoversTheBundledThemes)
{
    const auto& themes = Theme::get().discoveredThemes();
    ASSERT_GE(themes.size(), 2U);
    bool foundMocha = false;
    for (const DiscoveredTheme& theme : themes)
    {
        EXPECT_FALSE(theme.name.empty()) << theme.id;
        foundMocha = foundMocha || theme.id == "mocha";
    }
    EXPECT_TRUE(foundMocha);
}

TEST_F(ThemeRealTest, SwitchingThemesChangesTheSchemeAtTheFrameBoundary)
{
    Theme& theme = Theme::get();
    theme.setThemeById("mocha");
    static_cast<void>(theme.applyPendingStyleChanges());
    ASSERT_EQ(theme.currentThemeId(), "mocha");
    const ImVec4 mochaBackground = theme.scheme().windowBg;

    theme.setThemeById("latte");
    // Deferred: nothing changes mid-frame until the boundary applies it.
    EXPECT_TRUE(theme.applyPendingStyleChanges());
    EXPECT_EQ(theme.currentThemeId(), "latte");
    const ImVec4 latteBackground = theme.scheme().windowBg;
    // A dark and a light theme differ in their window background.
    EXPECT_NE(mochaBackground.x + mochaBackground.y + mochaBackground.z, latteBackground.x + latteBackground.y + latteBackground.z);

    EXPECT_FALSE(theme.applyPendingStyleChanges()); // nothing left pending
}

TEST_F(ThemeRealTest, ApplyImGuiStyleWritesTheSchemeIntoTheStyle)
{
    Theme& theme = Theme::get();
    theme.setThemeById("mocha");
    static_cast<void>(theme.applyPendingStyleChanges());
    theme.applyImGuiStyle();
    const ImVec4 windowBg = ImGui::GetStyle().Colors[ImGuiCol_WindowBg];
    const ImVec4& scheme = theme.scheme().windowBg;
    EXPECT_FLOAT_EQ(windowBg.x, scheme.x);
    EXPECT_FLOAT_EQ(windowBg.y, scheme.y);
    EXPECT_FLOAT_EQ(windowBg.z, scheme.z);
}

// #1923: frames stay borderless by default (buttons, headers, charts); a FrameOutlineScope outlines
// the controls drawn inside it in the scheme's frameBorder, and puts the style back after.
TEST_F(ThemeRealTest, FrameOutlineScopeOutlinesOnlyWhileAlive)
{
    Theme& theme = Theme::get();
    theme.setThemeById("windows-light");
    static_cast<void>(theme.applyPendingStyleChanges());
    theme.applyImGuiStyle();
    const ImGuiStyle& style = ImGui::GetStyle();
    const ImVec4 windowBorder = style.Colors[ImGuiCol_Border];
    EXPECT_FLOAT_EQ(style.FrameBorderSize, 0.0F);
    {
        const Widgets::FrameOutlineScope outline;
        EXPECT_FLOAT_EQ(style.FrameBorderSize, Widgets::FRAME_OUTLINE_SIZE);
        EXPECT_FLOAT_EQ(style.Colors[ImGuiCol_Border].x, theme.scheme().frameBorder.x);
        EXPECT_FLOAT_EQ(style.Colors[ImGuiCol_Border].w, 1.0F);
        EXPECT_GE(ColorContrast::contrastRatio(style.Colors[ImGuiCol_Border], style.Colors[ImGuiCol_WindowBg]),
                  ColorContrast::FRAME_BORDER_CONTRAST_MIN);
    }
    EXPECT_FLOAT_EQ(style.FrameBorderSize, 0.0F);
    EXPECT_FLOAT_EQ(style.Colors[ImGuiCol_Border].x, windowBorder.x);
    EXPECT_FLOAT_EQ(style.Colors[ImGuiCol_Border].w, windowBorder.w);
}

TEST_F(ThemeRealTest, FontSizeAndDisplayScaleScaleTheStyle)
{
    Theme& theme = Theme::get();
    theme.setDisplayScale(1.0F);
    theme.setFontPointSize(FONT_POINT_SIZE_DEFAULT);
    static_cast<void>(theme.applyPendingStyleChanges());
    const float defaultScale = theme.styleScale();
    EXPECT_FLOAT_EQ(defaultScale, 1.0F); // the reference configuration: the style as authored
    const float defaultRegular = theme.fontConfig().regularPt;

    theme.setFontPointSize(10);
    static_cast<void>(theme.applyPendingStyleChanges());
    EXPECT_EQ(theme.fontPointSize(), 10);
    EXPECT_GT(theme.fontConfig().regularPt, defaultRegular);
    EXPECT_FLOAT_EQ(theme.styleScale(), 10.0F / 8.0F);

    theme.setDisplayScale(2.0F);
    static_cast<void>(theme.applyPendingStyleChanges());
    EXPECT_FLOAT_EQ(theme.displayScale(), 2.0F);
    theme.setDisplayScale(1.0F);
    theme.setFontPointSize(FONT_POINT_SIZE_DEFAULT);
    static_cast<void>(theme.applyPendingStyleChanges());
}

// #3375: a size outside the setting's range is clamped to it.
TEST_F(ThemeRealTest, AnOutOfRangeFontSizeIsClamped)
{
    Theme& theme = Theme::get();
    const int original = theme.fontPointSize();
    theme.setFontPointSize(FONT_POINT_SIZE_MAX + 10);
    EXPECT_EQ(theme.fontPointSize(), FONT_POINT_SIZE_MAX);
    theme.setFontPointSize(0);
    EXPECT_EQ(theme.fontPointSize(), FONT_POINT_SIZE_MIN);
    theme.setFontPointSize(original);
    static_cast<void>(theme.applyPendingStyleChanges());
}

TEST_F(ThemeRealTest, AnUnknownThemeIdKeepsTheCurrentOne)
{
    Theme& theme = Theme::get();
    theme.setThemeById("mocha");
    static_cast<void>(theme.applyPendingStyleChanges());
    theme.setThemeById("no-such-theme");
    static_cast<void>(theme.applyPendingStyleChanges());
    EXPECT_EQ(theme.currentThemeId(), "mocha");
}

// Ctrl+= and Ctrl+- (#3375): a point at a time, stopping at the ends of the range.
TEST_F(ThemeRealTest, TheFontSizeStepsAPointAtATimeAndStopsAtTheEnds)
{
    Theme& theme = Theme::get();
    const int original = theme.fontPointSize();
    theme.setFontPointSize(FONT_POINT_SIZE_MIN);
    for (int expected = FONT_POINT_SIZE_MIN + 1; expected <= FONT_POINT_SIZE_MAX; ++expected)
    {
        EXPECT_TRUE(theme.increaseFontSize());
        EXPECT_EQ(theme.fontPointSize(), expected);
    }
    EXPECT_FALSE(theme.increaseFontSize());
    EXPECT_EQ(theme.fontPointSize(), FONT_POINT_SIZE_MAX);
    for (int expected = FONT_POINT_SIZE_MAX - 1; expected >= FONT_POINT_SIZE_MIN; --expected)
    {
        EXPECT_TRUE(theme.decreaseFontSize());
        EXPECT_EQ(theme.fontPointSize(), expected);
    }
    EXPECT_FALSE(theme.decreaseFontSize());
    EXPECT_EQ(theme.fontPointSize(), FONT_POINT_SIZE_MIN);
    theme.setFontPointSize(original);
    static_cast<void>(theme.applyPendingStyleChanges());
}

// #3375: the registered fonts remember the size they were built at, so UILayer can tell when the setting has moved
// away from it and the atlas needs rebuilding.
TEST_F(ThemeRealTest, TheFontsNeedARebuildOnlyWhenTheSettingMovesAwayFromTheirSize)
{
    Theme& theme = Theme::get();
    const int original = theme.fontPointSize();
    theme.clearFontRegistrations();
    EXPECT_EQ(theme.fontsBuiltPointSize(), 0);
    EXPECT_FALSE(theme.fontsNeedRebuild()); // nothing built yet: the first build is UILayer's onAttach()

    ImFont* font = ImGui::GetIO().Fonts->AddFontDefault();
    theme.setFontPointSize(10);
    theme.registerFonts(10, font, font);
    EXPECT_EQ(theme.fontsBuiltPointSize(), 10);
    EXPECT_FALSE(theme.fontsNeedRebuild());

    theme.setFontPointSize(14);
    EXPECT_TRUE(theme.fontsNeedRebuild());
    theme.setFontPointSize(10); // back before the next frame: nothing to rebuild
    EXPECT_FALSE(theme.fontsNeedRebuild());

    theme.clearFontRegistrations();
    EXPECT_FALSE(theme.fontsNeedRebuild());
    theme.setFontPointSize(original);
    static_cast<void>(theme.applyPendingStyleChanges());
}

TEST_F(ThemeRealTest, AnOutOfRangeThemeIndexChangesNothing)
{
    Theme& theme = Theme::get();
    const std::string before = theme.currentThemeId();
    const std::size_t count = theme.discoveredThemes().size();
    theme.setTheme(count + 5);
    static_cast<void>(theme.applyPendingStyleChanges());
    EXPECT_EQ(theme.currentThemeId(), before);
}

TEST_F(ThemeRealTest, AccentColorsWrapAround)
{
    const Theme& theme = Theme::get();
    for (std::size_t i = 0; i < Theme::accentCount(); ++i)
    {
        const ImVec4 first = theme.accentColor(i);
        const ImVec4 wrapped = theme.accentColor(i + Theme::accentCount());
        EXPECT_FLOAT_EQ(first.x, wrapped.x) << i;
        EXPECT_FLOAT_EQ(first.y, wrapped.y) << i;
        EXPECT_FLOAT_EQ(first.z, wrapped.z) << i;
        EXPECT_FLOAT_EQ(first.w, wrapped.w) << i;
    }
}

TEST_F(ThemeRealTest, ClearingTheFontRegistrationsForgetsThemAndBumpsTheGeneration)
{
    Theme& theme = Theme::get();
    ImFont* font = ImGui::GetIO().Fonts->AddFontDefault();
    theme.registerFonts(theme.fontPointSize(), font, font);
    theme.registerTitleFont(font);
    EXPECT_EQ(theme.chartFont(), font); // no chart font of its own: the regular one
    const auto generation = theme.fontGeneration();

    // UILayer's onDetach(): the atlas the fonts lived in is about to go, so nothing may keep them.
    theme.clearFontRegistrations();
    EXPECT_EQ(theme.chartFont(), nullptr);
    EXPECT_EQ(theme.fontsBuiltPointSize(), 0);
    EXPECT_GT(theme.fontGeneration(), generation); // font-dependent caches rebuild
}

// #2338: the headless UI training driver pushed the body font with PushFont(font, 0.0F), which keeps
// the size current at the start of the frame -- the atlas's first font -- so a run drew its text at
// that font's size. UILayer and the driver both go through pushRegularFont(), which must select the
// registered body font's own size.
TEST_F(ThemeRealTest, PushRegularFontSelectsTheBodyFontsSizeNotTheFramesStartingSize)
{
    constexpr float SMALL_PX = 10.0F;
    constexpr float MEDIUM_PX = 20.0F;
    Theme& theme = Theme::get();
    const int original = theme.fontPointSize();

    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.LogFilename = nullptr;
    io.DisplaySize = ImVec2(800.0F, 600.0F);
    io.DeltaTime = 1.0F / 60.0F;
    io.BackendFlags |= ImGuiBackendFlags_RendererHasTextures; // no renderer: ImGui owns the atlas
    // A smaller font first, so it is the frame's default, then the body font.
    ImFontConfig smallConfig;
    smallConfig.SizePixels = SMALL_PX;
    static_cast<void>(io.Fonts->AddFontDefault(&smallConfig));
    ImFontConfig mediumConfig;
    mediumConfig.SizePixels = MEDIUM_PX;
    ImFont* medium = io.Fonts->AddFontDefault(&mediumConfig);
    theme.setFontPointSize(FONT_POINT_SIZE_DEFAULT);
    theme.registerFonts(FONT_POINT_SIZE_DEFAULT, medium, medium);
    static_cast<void>(theme.applyPendingStyleChanges());

    ImGui::NewFrame();
    EXPECT_FLOAT_EQ(ImGui::GetFontSize(), SMALL_PX); // what PushFont(font, 0.0F) would have kept
    const ImFont* pushed = theme.pushRegularFont();
    EXPECT_EQ(pushed, medium);
    EXPECT_EQ(ImGui::GetFont(), medium);
    EXPECT_FLOAT_EQ(ImGui::GetFontSize(), MEDIUM_PX);
    EXPECT_FLOAT_EQ(ImGui::GetStyle().FontSizeBase, medium->LegacySize);
    if (pushed != nullptr)
    {
        ImGui::PopFont();
    }
    ImGui::EndFrame();

    // No font registered: nothing is pushed, and the caller has nothing to pop.
    theme.clearFontRegistrations();
    ImGui::NewFrame();
    const ImFont* fontBefore = ImGui::GetFont();
    const float sizeBefore = ImGui::GetFontSize();
    EXPECT_EQ(theme.pushRegularFont(), nullptr);
    EXPECT_EQ(ImGui::GetFont(), fontBefore);
    EXPECT_FLOAT_EQ(ImGui::GetFontSize(), sizeBefore);
    ImGui::EndFrame();

    theme.setFontPointSize(original);
    static_cast<void>(theme.applyPendingStyleChanges());
}

/// The first discovered theme with id @p id, or null.
[[nodiscard]] const DiscoveredTheme* findTheme(std::string_view id)
{
    const auto& themes = Theme::get().discoveredThemes();
    const auto it = std::ranges::find(themes, id, &DiscoveredTheme::id);
    return it != themes.end() ? &*it : nullptr;
}

/// spdlog's default logger captured while it lives; the previous one is put back after.
class ScopedLogCapture
{
  public:
    ScopedLogCapture() : m_Previous(spdlog::default_logger())
    {
        spdlog::set_default_logger(
            std::make_shared<spdlog::logger>("theme-real-test", std::make_shared<spdlog::sinks::ostream_sink_st>(m_Log)));
    }
    // NOLINTNEXTLINE(bugprone-exception-escape) - a test fixture: what escapes it ends the run, as a failed test should
    ~ScopedLogCapture()
    {
        spdlog::set_default_logger(m_Previous);
    }
    ScopedLogCapture(const ScopedLogCapture&) = delete;
    ScopedLogCapture& operator=(const ScopedLogCapture&) = delete;
    ScopedLogCapture(ScopedLogCapture&&) = delete;
    ScopedLogCapture& operator=(ScopedLogCapture&&) = delete;

    [[nodiscard]] std::string text() const
    {
        return m_Log.str();
    }

  private:
    std::ostringstream m_Log;
    std::shared_ptr<spdlog::logger> m_Previous;
};

// #4094: a hand-off's user themes arrive already read, through the folder held (#3774). Each good one is offered beside
// the bundled ones, and a bad one is skipped, saying which file and why. The ids are this test's own, so no bundled
// theme is replaced for the tests after it.
TEST_F(ThemeRealTest, ThemesFromSourcesAreOfferedAndABadOneIsSkippedWithItsReason)
{
    const std::size_t bundled = Theme::get().discoveredThemes().size();
    const std::filesystem::path themesDir = std::filesystem::path("handed-over") / "themes";
    const std::filesystem::path broken = themesDir / "handoff-4094-broken.toml";
    const std::vector<Theme::ThemeSource> sources{
        {.path = themesDir / "handoff-4094-zebra.toml", .text = "[meta]\nname = \"Hand-off Zebra\"\ndescription = \"Last\"\n"},
        {.path = broken, .text = "[meta\nname = \"Broken\"\n"},
        {.path = themesDir / "handoff-4094-aardvark.toml", .text = "[meta]\nname = \"Hand-off Aardvark\"\n[charts]\ncpu = \"#336699\"\n"},
    };
    const ScopedLogCapture log;
    Theme::get().loadThemes(sources, themesDir);

    EXPECT_EQ(Theme::get().discoveredThemes().size(), bundled + 2) << "the two good ones, added to the bundled";
    const DiscoveredTheme* const zebra = findTheme("handoff-4094-zebra");
    const DiscoveredTheme* const aardvark = findTheme("handoff-4094-aardvark");
    ASSERT_NE(zebra, nullptr);
    ASSERT_NE(aardvark, nullptr);
    EXPECT_EQ(zebra->name, "Hand-off Zebra");
    EXPECT_EQ(zebra->description, "Last");
    EXPECT_EQ(zebra->path, themesDir / "handoff-4094-zebra.toml") << "the file each came from";
    EXPECT_EQ(aardvark->name, "Hand-off Aardvark");
    EXPECT_EQ(findTheme("handoff-4094-broken"), nullptr) << "a theme that doesn't parse isn't offered";

    // Its colours are the source's, read from the text, never from a file.
    Theme::get().setThemeById("handoff-4094-aardvark");
    static_cast<void>(Theme::get().applyPendingStyleChanges());
    ASSERT_EQ(Theme::get().currentThemeId(), "handoff-4094-aardvark");
    EXPECT_NEAR(Theme::get().scheme().chartCpu.x, 0x33 / 255.0F, 0.01F);
    EXPECT_NEAR(Theme::get().scheme().chartCpu.y, 0x66 / 255.0F, 0.01F);
    EXPECT_NEAR(Theme::get().scheme().chartCpu.z, 0x99 / 255.0F, 0.01F);

    const std::string logged = log.text();
    EXPECT_TRUE(logged.contains("Failed to parse theme")) << logged;
    EXPECT_TRUE(logged.contains("handoff-4094-broken.toml")) << "the skipped file is named: " << logged;
    // #5124: and kept for Settings, by the file's name.
    const auto brokenProblems = [&themesDir]
    {
        return std::ranges::count_if(Theme::get().loadProblems(themesDir),
                                     [](const std::string& problem)
                                     { return problem.starts_with("handoff-4094-broken.toml couldn't be loaded: line "); });
    };
    EXPECT_EQ(brokenProblems(), 1) << "the skipped file is kept for Settings";
    Theme::get().loadThemes(sources, themesDir);
    EXPECT_EQ(brokenProblems(), 1) << "loading the folder again replaces its problems, never lists one twice";
    EXPECT_TRUE(Theme::get().loadProblems(std::filesystem::path("another") / "themes").empty()) << "only that folder's";
    Theme::get().noteLoadProblem(themesDir, "x.toml couldn't be loaded: it is hard-linked");
    EXPECT_EQ(brokenProblems(), 1) << "a problem noted is added to the load's";
    EXPECT_EQ(Theme::get().loadProblems(themesDir).size(), 2U);
    Theme::get().clearLoadProblems(themesDir);
    EXPECT_TRUE(Theme::get().loadProblems(themesDir).empty()) << "cleared for a load that may not call loadThemes()";
    Theme::get().setThemeById("mocha");
    static_cast<void>(Theme::get().applyPendingStyleChanges());
}

TEST_F(ThemeRealTest, NoGoodThemeFromSourcesKeepsTheThemesLoaded)
{
    const std::size_t bundled = Theme::get().discoveredThemes().size();
    const std::filesystem::path themesDir = std::filesystem::path("handed-over") / "themes";
    const ScopedLogCapture log;
    Theme::get().loadThemes(std::vector<Theme::ThemeSource>{}, themesDir);
    EXPECT_EQ(Theme::get().discoveredThemes().size(), bundled) << "an empty themes folder changes nothing";

    Theme::get().loadThemes(std::vector<Theme::ThemeSource>{{.path = themesDir / "handoff-4094-bad.toml", .text = "=\n"}}, themesDir);
    EXPECT_EQ(Theme::get().discoveredThemes().size(), bundled);
    EXPECT_EQ(findTheme("handoff-4094-bad"), nullptr);
    EXPECT_TRUE(log.text().contains("handoff-4094-bad.toml")) << log.text();
    EXPECT_TRUE(log.text().contains("Failed to load any themes from")) << log.text();
}

// #4427: an empty user themes folder (Settings' Open Themes Folder makes one) beside the bundled themes is
// normal: it is logged at info as no user themes, not as a warning that the fallback is in use, which it isn't.
TEST_F(ThemeRealTest, AnEmptyUserThemesFolderIsNoWarning)
{
    const std::size_t bundled = Theme::get().discoveredThemes().size();
    ASSERT_GT(bundled, 1U);
    const std::filesystem::path emptyDir =
        std::filesystem::temp_directory_path() /
        std::format("tasksmack-4427-empty-themes-{}", std::chrono::steady_clock::now().time_since_epoch().count());
    std::filesystem::create_directories(emptyDir);
    std::string logged;
    {
        const ScopedLogCapture log;
        Theme::get().loadThemes(emptyDir);
        logged = log.text();
    }
    std::error_code ec;
    std::filesystem::remove_all(emptyDir, ec);

    EXPECT_EQ(Theme::get().discoveredThemes().size(), bundled);
    EXPECT_TRUE(logged.contains("No user themes in")) << logged;
    EXPECT_FALSE(logged.contains("using fallback")) << logged;
    EXPECT_FALSE(logged.contains("[warning]")) << logged;
}

} // namespace
} // namespace UI
