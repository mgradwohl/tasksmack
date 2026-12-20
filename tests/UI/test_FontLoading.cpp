/// @file test_FontLoading.cpp
/// @brief The app's fonts (#1547), loaded into a headless ImGui atlas and registered with the real
/// UI::Theme (TaskSmackThemeTests): the Font size setting (#3375) from the bundled Inter, bold and Sixtyfour
/// faces with Font Awesome merged in, sized from the display scale, with tabular digits (#1201);
/// ImGui's embedded font when the files are missing; and loadFallbackFonts() merging the icons in only
/// when it can read them (#1169).

#include "UI/DpiScale.h"
#include "UI/FontFileCache.h"
#include "UI/FontLoading.h"
#include "UI/FontPointSize.h"
#include "UI/IconsFontAwesome6.h"
#include "UI/Theme.h"

#include <gtest/gtest.h>
#include <imgui.h>
#include <imgui_internal.h> // ImTextCharFromUtf8()

#include <cmath>
#include <filesystem>
#include <limits>
#include <memory>
#include <string_view>

namespace UI
{
namespace
{

/// The repository's assets directory (Inter, Noto Sans's U+FFFD subsets, Sixtyfour, Font Awesome).
[[nodiscard]] std::filesystem::path assetsDir()
{
    return {TASKSMACK_SOURCE_ASSETS_DIR};
}

/// The code point of a one-glyph UTF-8 string such as an ICON_FA_* macro.
[[nodiscard]] ImWchar codepoint(const char* utf8)
{
    unsigned int c = 0;
    ImTextCharFromUtf8(&c, utf8, nullptr);
    return static_cast<ImWchar>(c);
}

/// U+FFFD REPLACEMENT CHARACTER: what the UTF-8 sanitizer puts in place of a malformed byte (#4489).
constexpr ImWchar REPLACEMENT_CHARACTER = 0xFFFD;

[[nodiscard]] bool namedLike(const ImFont* font, std::string_view name)
{
    return font != nullptr && std::string_view(font->GetDebugName()).contains(name);
}

class FontLoadingTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        m_Context = ImGui::CreateContext();
        ImGuiIO& io = ImGui::GetIO();
        io.IniFilename = nullptr;
        io.LogFilename = nullptr;
        io.DisplaySize = ImVec2(800.0F, 600.0F);
        io.DeltaTime = 1.0F / 60.0F;
        io.BackendFlags |= ImGuiBackendFlags_RendererHasTextures; // ImGui owns the atlas
        m_SavedSize = Theme::get().fontPointSize();
    }

    void TearDown() override
    {
        // Theme is a process-wide singleton: leave it at the size it had, with fonts from no atlas.
        Theme::get().setFontPointSize(m_SavedSize);
        Theme::get().clearFontRegistrations();
        ImGui::DestroyContext(m_Context);
        m_Files.reset();
    }

    /// The cache must outlive the atlas, so it lives until TearDown().
    FontFileCache& files()
    {
        return *m_Files;
    }

  private:
    ImGuiContext* m_Context = nullptr;
    std::unique_ptr<FontFileCache> m_Files = std::make_unique<FontFileCache>();
    int m_SavedSize = FONT_POINT_SIZE_DEFAULT;
};

// #3375: one set of fonts, at the Font size setting, every size from it.
TEST_F(FontLoadingTest, LoadsTheFontSizeSettingFromTheBundledFonts)
{
    for (const int points : {FONT_POINT_SIZE_MIN, FONT_POINT_SIZE_DEFAULT, 10, 12, FONT_POINT_SIZE_MAX})
    {
        ImGui::GetIO().Fonts->ClearFonts();
        Theme& theme = Theme::get();
        theme.clearFontRegistrations();
        theme.setFontPointSize(points);
        loadAllFonts(files(), assetsDir(), 1.0F);

        const FontPointSizes sizes = fontPointSizesFor(points);
        EXPECT_EQ(theme.fontsBuiltPointSize(), points);
        EXPECT_FALSE(theme.fontsNeedRebuild()) << points;
        EXPECT_TRUE(namedLike(theme.regularFont(), "Inter-Regular")) << points;
        EXPECT_TRUE(namedLike(theme.largeFont(), "Inter-Regular")) << points;
        EXPECT_TRUE(namedLike(theme.boldFont(), "Inter-Bold")) << points;
        EXPECT_TRUE(namedLike(theme.chartFont(), "Inter-Regular")) << points;
        EXPECT_FLOAT_EQ(theme.regularFont()->LegacySize, computePointsToPixels(sizes.regularPt, 1.0F)) << points;
        EXPECT_FLOAT_EQ(theme.largeFont()->LegacySize, computePointsToPixels(sizes.largePt, 1.0F)) << points;
        EXPECT_FLOAT_EQ(theme.boldFont()->LegacySize, computePointsToPixels(sizes.regularPt, 1.0F)) << points;
        EXPECT_FLOAT_EQ(theme.chartFont()->LegacySize, computePointsToPixels(sizes.chartPt, 1.0F)) << points;
        EXPECT_TRUE(theme.chartFont()->IsGlyphInFont(codepoint(ICON_FA_GEAR))) << points;
        // U+FFFD, merged from the Noto Sans subsets, in every text font (#4573).
        for (ImFont* font : {theme.regularFont(), theme.largeFont(), theme.boldFont(), theme.chartFont()})
        {
            EXPECT_TRUE(font->IsGlyphInFont(REPLACEMENT_CHARACTER)) << points << " " << font->GetDebugName();
        }
        // At 7 and 8 pt the charts draw in the body font itself; above, in one of their own.
        const bool ownChartFont = chartFontPointSize(points) != points;
        EXPECT_EQ(theme.chartFont() != theme.regularFont(), ownChartFont) << points;
        EXPECT_TRUE(namedLike(theme.titleFont(), "Sixtyfour")) << points;
        EXPECT_NE(theme.chromeIconFont(), nullptr) << points;
        // Regular, large and bold (the icons merged into them), the chart font when it differs, then the
        // title font and the chrome icons: no face nothing draws. Six monospace faces were baked into every
        // atlas, and every display-scale rebuild, without ever being used (#2160); and every named size's
        // fonts, used or not, until #3375.
        EXPECT_EQ(ImGui::GetIO().Fonts->Fonts.Size, (ownChartFont ? 4 : 3) + 2) << points;
    }
    const Theme& theme = Theme::get();
    EXPECT_FLOAT_EQ(theme.titleBarHeightPx(), computeTitleBarHeightPx(1.0F));
    EXPECT_FLOAT_EQ(theme.chromeIconFontSizePx(), computeChromeIconPx(theme.titleBarHeightPx()));
    // Each file read once, however many fonts are made from it and however many times they are rebuilt (#1170).
    EXPECT_GE(files().fileCount(), 4U);
}

TEST_F(FontLoadingTest, SizesFollowTheDisplayScale)
{
    Theme& theme = Theme::get();
    theme.setFontPointSize(FONT_POINT_SIZE_DEFAULT);
    loadAllFonts(files(), assetsDir(), 2.0F);

    const float regularPt = theme.fontConfig().regularPt;
    EXPECT_FLOAT_EQ(theme.regularFont()->LegacySize, computePointsToPixels(regularPt, 2.0F));
    EXPECT_FLOAT_EQ(theme.regularFont()->LegacySize, 2.0F * computePointsToPixels(regularPt, 1.0F));
    EXPECT_FLOAT_EQ(theme.titleBarHeightPx(), computeTitleBarHeightPx(2.0F));
}

TEST_F(FontLoadingTest, TheBodyFontHasTheIconsAndTabularDigits)
{
    Theme& theme = Theme::get();
    theme.setFontPointSize(FONT_POINT_SIZE_DEFAULT);
    loadAllFonts(files(), assetsDir(), 1.0F);
    ImFont* body = theme.regularFont();
    ASSERT_NE(body, nullptr);
    EXPECT_TRUE(body->IsGlyphInFont(codepoint(ICON_FA_GEAR)));
    EXPECT_TRUE(body->IsGlyphInFont(codepoint(ICON_FA_LIST)));
    EXPECT_FALSE(namedLike(theme.boldFont(), "Inter-Regular"));

    // Every digit as wide as the widest, so a changing number does not jitter (#1201).
    ImGui::NewFrame();
    ImGui::PushFont(body, 0.0F);
    const float zero = ImGui::CalcTextSize("0").x;
    EXPECT_GT(zero, 0.0F);
    for (const char* digit : {"1", "2", "3", "4", "5", "6", "7", "8", "9"})
    {
        EXPECT_FLOAT_EQ(ImGui::CalcTextSize(digit).x, zero) << digit;
    }
    // Only the digits: a narrow letter keeps its own width.
    EXPECT_LT(ImGui::CalcTextSize("i").x, zero);
    ImGui::PopFont();
    ImGui::EndFrame();
}

// #4762: each tabular digit is centred in its wider advance by a whole pixel (PixelSnapH), so its quad starts on a
// pixel and never samples the atlas padding beside it, which after a font-size change held the old glyphs' pixels and
// drew a faint mark beside every digit at 9 pt. Every size a user can pick.
TEST_F(FontLoadingTest, TheTabularDigitsStartOnAWholePixelAtEverySize)
{
    Theme& theme = Theme::get();
    for (int points = FONT_POINT_SIZE_MIN; points <= FONT_POINT_SIZE_MAX; ++points)
    {
        theme.setFontPointSize(points);
        loadAllFonts(files(), assetsDir(), 1.0F);
        ImFont* body = theme.regularFont();
        ASSERT_NE(body, nullptr);
        ImGui::NewFrame();
        ImGui::PushFont(body, 0.0F);
        ImFontBaked* baked = ImGui::GetFontBaked();
        for (ImWchar digit = '0'; digit <= '9'; ++digit)
        {
            const ImFontGlyph* glyph = baked->FindGlyphNoFallback(digit);
            ASSERT_NE(glyph, nullptr) << points << " pt, " << static_cast<char>(digit);
            EXPECT_FLOAT_EQ(glyph->X0, std::floor(glyph->X0)) << points << " pt, '" << static_cast<char>(digit) << "'";
        }
        ImGui::PopFont();
        ImGui::EndFrame();
    }
    theme.setFontPointSize(FONT_POINT_SIZE_DEFAULT);
}

// #4573: Inter has no U+FFFD, and ImGui draws a missing glyph as its fallback character, '?' for Inter, so a
// sanitized name looked like it held a real question mark. The body font now bakes a glyph of its own for it.
TEST_F(FontLoadingTest, TheReplacementCharacterDrawsAsItselfNotAsAQuestionMark)
{
    Theme& theme = Theme::get();
    theme.setFontPointSize(FONT_POINT_SIZE_DEFAULT);
    loadAllFonts(files(), assetsDir(), 1.0F);
    ImFont* body = theme.regularFont();
    ASSERT_NE(body, nullptr);
    ASSERT_TRUE(body->IsGlyphInFont(REPLACEMENT_CHARACTER));

    ImGui::NewFrame();
    ImGui::PushFont(body, 0.0F);
    ImFontBaked* baked = ImGui::GetFontBaked();
    const ImFontGlyph* replacement = baked->FindGlyphNoFallback(REPLACEMENT_CHARACTER);
    ASSERT_NE(replacement, nullptr) << "U+FFFD has a glyph of its own, not ImGui's fallback";
    EXPECT_EQ(replacement->Codepoint, static_cast<unsigned int>(REPLACEMENT_CHARACTER));
    EXPECT_GT(replacement->AdvanceX, 0.0F);
    const ImFontGlyph* question = baked->FindGlyphNoFallback(static_cast<ImWchar>('?'));
    ASSERT_NE(question, nullptr);
    EXPECT_NE(replacement, question) << "'\xEF\xBF\xBD' and '?' must not be the same glyph";
    ImGui::PopFont();
    ImGui::EndFrame();
}

TEST_F(FontLoadingTest, MissingFontFilesFallBackToTheEmbeddedFont)
{
    const std::filesystem::path nowhere = assetsDir() / "no-such-assets-dir";
    for (const int points : {FONT_POINT_SIZE_DEFAULT, 14})
    {
        ImGui::GetIO().Fonts->ClearFonts();
        Theme& theme = Theme::get();
        theme.clearFontRegistrations();
        theme.setFontPointSize(points);
        loadAllFonts(files(), nowhere, 1.0F);

        ASSERT_NE(theme.regularFont(), nullptr) << points;
        EXPECT_FALSE(namedLike(theme.regularFont(), "Inter")) << points;
        EXPECT_NE(theme.largeFont(), nullptr) << points;
        EXPECT_NE(theme.chartFont(), nullptr) << points;
        // No bold face: the header falls back to the body font.
        EXPECT_EQ(theme.boldFont(), theme.regularFont()) << points;
        EXPECT_FALSE(theme.regularFont()->IsGlyphInFont(codepoint(ICON_FA_GEAR))) << points;
        EXPECT_EQ(theme.fontsBuiltPointSize(), points);
    }
}

TEST_F(FontLoadingTest, TheFallbackFontsMergeTheIconsWhenTheyCanBeRead)
{
    Theme& theme = Theme::get();
    theme.setFontPointSize(10);
    loadFallbackFonts(files(), assetsDir(), 1.0F);
    ASSERT_NE(theme.regularFont(), nullptr);
    EXPECT_EQ(theme.fontsBuiltPointSize(), 10);
    EXPECT_FLOAT_EQ(theme.regularFont()->LegacySize, computePointsToPixels(10.0F, 1.0F));
    EXPECT_FLOAT_EQ(theme.chartFont()->LegacySize, computePointsToPixels(8.0F, 1.0F));
    EXPECT_FALSE(namedLike(theme.regularFont(), "Inter"));
    EXPECT_TRUE(theme.regularFont()->IsGlyphInFont(codepoint(ICON_FA_GEAR)));
    EXPECT_TRUE(theme.largeFont()->IsGlyphInFont(codepoint(ICON_FA_GEAR)));
    // The embedded font has no U+FFFD either: merged in from the Noto Sans subset when it can be read (#4573).
    EXPECT_TRUE(theme.regularFont()->IsGlyphInFont(REPLACEMENT_CHARACTER));
    EXPECT_TRUE(theme.largeFont()->IsGlyphInFont(REPLACEMENT_CHARACTER));
    EXPECT_FLOAT_EQ(theme.titleBarHeightPx(), computeTitleBarHeightPx(1.0F));
}

TEST_F(FontLoadingTest, TheFallbackFontsDrawWithoutTheIconsWhenThereAreNone)
{
    Theme& theme = Theme::get();
    theme.setFontPointSize(FONT_POINT_SIZE_DEFAULT);
    loadFallbackFonts(files(), {}, 1.5F);
    ASSERT_NE(theme.regularFont(), nullptr);
    EXPECT_FALSE(theme.regularFont()->IsGlyphInFont(codepoint(ICON_FA_GEAR)));
    EXPECT_FALSE(theme.regularFont()->IsGlyphInFont(REPLACEMENT_CHARACTER)) << "no assets, no subset to merge";
    EXPECT_FLOAT_EQ(theme.regularFont()->LegacySize, computePointsToPixels(theme.fontConfig().regularPt, 1.5F));
    EXPECT_FLOAT_EQ(theme.titleBarHeightPx(), computeTitleBarHeightPx(1.5F));
    EXPECT_EQ(files().fileCount(), 0U);
}

// ImGui 1.93.1: the embedded font is named by the size asked for, vector from 15 px and pixel below, not picked by the
// style at load time (which then asserts in a debug build once a scale change moves it).
TEST(EmbeddedFontTest, IsTheVectorFontFrom15PixelsAndThePixelFontBelow)
{
    EXPECT_FALSE(embeddedFontIsVector(13.0F));
    EXPECT_FALSE(embeddedFontIsVector(14.99F));
    EXPECT_TRUE(embeddedFontIsVector(EMBEDDED_VECTOR_FONT_MIN_PX));
    EXPECT_TRUE(embeddedFontIsVector(24.0F));
}

// Native Wayland at 200%: a font asked for at 10.67 window units renders at 21.33 pixels (#1096), so it's the vector
// one; a density no real window has counts as 1.
TEST(EmbeddedFontTest, GoesByTheRenderedSizeAtTheWindowsPixelDensity)
{
    EXPECT_FALSE(embeddedFontIsVector(10.67F));
    EXPECT_TRUE(embeddedFontIsVector(10.67F, 2.0F));
    EXPECT_FALSE(embeddedFontIsVector(10.67F, 0.0F));
    EXPECT_FALSE(embeddedFontIsVector(10.67F, std::numeric_limits<float>::quiet_NaN()));
}

TEST_F(FontLoadingTest, TheFallbackFontIsChosenByItsOwnSizeNotTheStyle)
{
    Theme& theme = Theme::get();
    theme.setFontPointSize(FONT_POINT_SIZE_DEFAULT);
    ImGui::GetStyle().FontSizeBase = 13.0F; // the style AddFontDefault() would have read: the pixel font, at any size
    for (const float scale : {1.0F, 2.0F})
    {
        ImGui::GetIO().Fonts->ClearFonts();
        theme.clearFontRegistrations();
        loadFallbackFonts(files(), {}, scale);
        ASSERT_NE(theme.regularFont(), nullptr) << scale;
        const float sizePx = computePointsToPixels(theme.fontConfig().regularPt, scale);
        EXPECT_EQ(namedLike(theme.regularFont(), "ProggyForever"), embeddedFontIsVector(sizePx)) << sizePx << " px";
        EXPECT_EQ(namedLike(theme.regularFont(), "ProggyClean"), !embeddedFontIsVector(sizePx)) << sizePx << " px";
    }
}

TEST_F(FontLoadingTest, TheFallbackFontAtDensityTwoIsChosenByItsRenderedSize)
{
    Theme& theme = Theme::get();
    theme.setFontPointSize(FONT_POINT_SIZE_DEFAULT);
    loadFallbackFonts(files(), {}, 1.0F, 2.0F);
    ASSERT_NE(theme.regularFont(), nullptr);
    const float sizeUnits = computePointsToPixels(theme.fontConfig().regularPt, 1.0F);
    ASSERT_LT(sizeUnits, EMBEDDED_VECTOR_FONT_MIN_PX) << "the case only means something below the threshold in units";
    EXPECT_TRUE(namedLike(theme.regularFont(), "ProggyForever")) << sizeUnits << " units at density 2";
}

} // namespace
} // namespace UI
