/// @file test_SettingsDialogRender.cpp
/// @brief The Settings dialog, headless (#1547): loading the stored settings into the controls,
/// Reset to defaults, and the dialog itself -- centred and inside the window at any size, Cancel and
/// Escape closing it without saving, Save, About and the two folder buttons reported to the layer,
/// which carries them out.

#include "App/SettingsDialog.h"
#include "App/SettingsLayerDetail.h"
#include "App/UserConfig.h"
#include "Domain/AlertMonitor.h"
#include "Domain/StartAtLogin.h"
#include "UI/DialogMetrics.h"
#include "UI/Theme.h"

#include <gtest/gtest.h>
#include <imgui.h>
#include <imgui_internal.h> // GetTopMostPopupModal(), ImHashStr(), ActivateItemByID(): the modal and its controls

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace App
{
namespace
{

using SettingsAction = SettingsDialog::Action; // its own name: a unity batch can bring in another Action (#4783)

std::vector<UI::DiscoveredTheme> themes()
{
    return {
        UI::DiscoveredTheme{.id = "arctic-fire", .name = "Arctic Fire", .description = {}, .path = {}},
        UI::DiscoveredTheme{.id = "cyberpunk", .name = "Cyberpunk", .description = {}, .path = {}},
    };
}

TEST(SettingsDialogStateTest, LoadPicksTheStoredValuesWithoutTouchingThem)
{
    UserSettings settings;
    settings.themeId = "cyberpunk";
    settings.fontPointSize = 10;
    settings.refreshIntervalMs = 500;
    settings.maxHistorySeconds = 120;
    settings.showPrivilegeNotice = false;
    SettingsDialog::State state;
    SettingsDialog::load(state, settings, themes());
    EXPECT_EQ(state.themes.size(), 2U);
    EXPECT_EQ(state.themeChoice.index, std::optional<std::size_t>(1));
    EXPECT_EQ(state.fontSizeChoice.index, std::optional<std::size_t>(3)); // 7, 8, 9, then 10 pt (#3375)
    EXPECT_EQ(state.refreshRateChoice.index, std::optional<std::size_t>(2));
    EXPECT_EQ(state.historyChoice.index, std::optional<std::size_t>(1));
    EXPECT_FALSE(state.themeChoice.touched); // Nothing is written until the user picks it (#1120)
    EXPECT_FALSE(state.fontSizeChoice.touched);
    EXPECT_FALSE(state.showPrivilegeNotice);
}

TEST(SettingsDialogStateTest, LoadOffersACustomPreviewForAValueThatIsNoOption)
{
    UserSettings settings;
    settings.themeId = "deleted-theme";
    settings.refreshIntervalMs = 750;
    SettingsDialog::State state;
    SettingsDialog::load(state, settings, themes());
    EXPECT_FALSE(state.themeChoice.index.has_value());
    EXPECT_FALSE(state.refreshRateChoice.index.has_value());
    EXPECT_EQ(state.customThemePreview, "Custom (deleted-theme)");
    EXPECT_FALSE(state.customRefreshPreview.empty());
}

TEST(SettingsDialogStateTest, ResetToDefaultsPicksEveryDefault)
{
    UserSettings settings;
    settings.themeId = "cyberpunk";
    settings.fontPointSize = 14;
    settings.showPrivilegeNotice = false;
    SettingsDialog::State state;
    SettingsDialog::load(state, settings, themes());
    SettingsDialog::resetToDefaults(state);
    const UserSettings defaults;
    EXPECT_EQ(state.themeChoice.index, std::optional<std::size_t>(0)); // arctic-fire
    EXPECT_TRUE(state.themeChoice.touched);                            // Save writes it
    EXPECT_EQ(state.fontSizeChoice.index,
              Detail::optionIndexOf(Detail::FONT_SIZE_OPTIONS, defaults.fontPointSize, &Detail::FontSizeOption::points));
    EXPECT_EQ(Detail::FONT_SIZE_OPTIONS[state.fontSizeChoice.index.value_or(0)].points, 8); // the old Medium (#3375)
    EXPECT_TRUE(state.fontSizeChoice.touched);
    EXPECT_TRUE(state.refreshRateChoice.touched);
    EXPECT_TRUE(state.historyChoice.touched);
    EXPECT_EQ(state.showPrivilegeNotice, defaults.showPrivilegeNotice);
}

TEST(SettingsDialogStateTest, ResetLeavesTheThemeWhenTheDefaultThemeIsMissing)
{
    SettingsDialog::State state;
    UserSettings settings;
    settings.themeId = "cyberpunk";
    SettingsDialog::load(state, settings, {UI::DiscoveredTheme{.id = "cyberpunk", .name = "Cyberpunk", .description = {}, .path = {}}});
    SettingsDialog::resetToDefaults(state);
    EXPECT_EQ(state.themeChoice.index, std::optional<std::size_t>(0));
    EXPECT_FALSE(state.themeChoice.touched);
}

/// The open modal's geometry at the end of a frame, and what render() returned.
struct Measured
{
    bool open = false;
    SettingsAction action = SettingsAction::None;
    ImVec2 pos;
    ImVec2 size;
};

class SettingsDialogRenderTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        m_Context = ImGui::CreateContext();
        ImGuiIO& io = ImGui::GetIO();
        io.IniFilename = nullptr;
        io.LogFilename = nullptr;
        io.DisplaySize = ImVec2(1600.0F, 900.0F);
        io.DeltaTime = 1.0F / 60.0F;
        io.BackendFlags |= ImGuiBackendFlags_RendererHasTextures; // ImGui owns the font atlas
        io.Fonts->AddFontDefault();
        SettingsDialog::load(m_State, UserSettings{}, themes());
    }

    void TearDown() override
    {
        ImGui::DestroyContext(m_Context);
    }

    Measured runFrame()
    {
        Measured measured;
        ImGui::NewFrame();
        ImGui::SetNextWindowPos(ImVec2(0.0F, 0.0F));
        ImGui::SetNextWindowSize(ImGui::GetIO().DisplaySize);
        ImGui::Begin("Main", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoSavedSettings);
        ImGui::End();
        measured.action = SettingsDialog::render(m_State);
        measured.open = ImGui::IsPopupOpen(SettingsDialog::POPUP_ID);
        if (const ImGuiWindow* modal = ImGui::GetTopMostPopupModal(); modal != nullptr)
        {
            measured.pos = modal->Pos;
            measured.size = modal->Size;
        }
        ImGui::Render();
        return measured;
    }

    /// One frame's text, as ImGui's log captures it (#3376).
    std::string runFrameText()
    {
        ImGui::NewFrame();
        ImGui::LogToBuffer();
        ImGui::SetNextWindowPos(ImVec2(0.0F, 0.0F));
        ImGui::SetNextWindowSize(ImGui::GetIO().DisplaySize);
        ImGui::Begin("Main", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoSavedSettings);
        ImGui::End();
        static_cast<void>(SettingsDialog::render(m_State));
        std::string text = GImGui->LogBuffer.c_str();
        ImGui::LogFinish();
        ImGui::Render();
        return text;
    }

    Measured settle()
    {
        Measured measured;
        for (int frame = 0; frame < SETTLE_FRAMES; ++frame)
        {
            measured = runFrame();
        }
        return measured;
    }

    Measured openAndSettle()
    {
        m_State.openRequested = true;
        return settle();
    }

    /// The modal's scrolling body, where the Advanced section's buttons are.
    static const ImGuiWindow* body()
    {
        const ImGuiWindow* modal = ImGui::GetTopMostPopupModal();
        if (modal == nullptr)
        {
            return nullptr;
        }
        for (const ImGuiWindow* window : GImGui->Windows)
        {
            if (window->ParentWindow == modal && std::string_view{window->Name}.contains("##SettingsBody"))
            {
                return window;
            }
        }
        return nullptr;
    }

    /// Presses a footer button (on the modal itself) on the next frame.
    static void pressFooter(const char* label)
    {
        const ImGuiWindow* modal = ImGui::GetTopMostPopupModal();
        ASSERT_NE(modal, nullptr);
        ImGui::ActivateItemByID(ImHashStr(label, 0, modal->ID));
    }

    /// Presses the filled (primary) footer button on the next frame: UI::Widgets::filledButton's
    /// "##filled" under the label's ID.
    static void pressFilledFooter(const char* label)
    {
        const ImGuiWindow* modal = ImGui::GetTopMostPopupModal();
        ASSERT_NE(modal, nullptr);
        ImGui::ActivateItemByID(ImHashStr("##filled", 0, ImHashStr(label, 0, modal->ID)));
    }

    /// Presses an item in the scrolling body on the next frame.
    static void pressInBody(const char* label)
    {
        const ImGuiWindow* window = body();
        ASSERT_NE(window, nullptr);
        ImGui::ActivateItemByID(ImHashStr(label, 0, window->ID));
    }

    /// Opens the body's combo @p comboId and picks its entry @p entry (under @p entryScope's ID, when
    /// the entries are scoped), a frame or two apiece, as a click on each would.
    void pickFromCombo(const char* comboId, const char* entry, const char* entryScope = nullptr)
    {
        pressInBody(comboId);
        static_cast<void>(runFrame());
        static_cast<void>(runFrame());
        ASSERT_FALSE(GImGui->OpenPopupStack.empty());
        const ImGuiWindow* combo = GImGui->OpenPopupStack.back().Window;
        ASSERT_NE(combo, nullptr);
        ASSERT_TRUE(std::string_view(combo->Name).contains("Combo")) << combo->Name;
        const ImGuiID scope = entryScope != nullptr ? ImHashStr(entryScope, 0, combo->ID) : combo->ID;
        ImGui::ActivateItemByID(ImHashStr(entry, 0, scope));
        static_cast<void>(runFrame());
        static_cast<void>(runFrame());
    }

    static void expectInsideDisplay(const Measured& measured)
    {
        const ImVec2 display = ImGui::GetIO().DisplaySize;
        EXPECT_GE(measured.pos.x, 0.0F);
        EXPECT_GE(measured.pos.y, 0.0F);
        EXPECT_LE(measured.pos.x + measured.size.x, display.x);
        EXPECT_LE(measured.pos.y + measured.size.y, display.y);
    }

    static constexpr int SETTLE_FRAMES = 6;

    SettingsDialog::State m_State;

  private:
    ImGuiContext* m_Context = nullptr;
};

TEST_F(SettingsDialogRenderTest, EachComboPicksAnEntryAndMarksItTouched)
{
    static_cast<void>(openAndSettle());
    ASSERT_FALSE(m_State.themeChoice.touched);

    // The theme's entries are scoped by theme id: two themes may share a display name.
    pickFromCombo("##Theme", "Cyberpunk", "cyberpunk");
    EXPECT_EQ(m_State.themeChoice.index, std::optional<std::size_t>(1));
    EXPECT_TRUE(m_State.themeChoice.touched);

    pickFromCombo("##FontSize", "12 pt"); // #3375: a point size, not a name
    EXPECT_EQ(m_State.fontSizeChoice.index, std::optional<std::size_t>(5));
    EXPECT_TRUE(m_State.fontSizeChoice.touched);

    pickFromCombo("##InterfaceScale", "175%"); // #3376
    EXPECT_EQ(m_State.interfaceScaleChoice.index, std::optional<std::size_t>(4));
    EXPECT_TRUE(m_State.interfaceScaleChoice.touched);

    pickFromCombo("##RefreshRate", "250 ms");
    EXPECT_EQ(m_State.refreshRateChoice.index, std::optional<std::size_t>(1));
    EXPECT_TRUE(m_State.refreshRateChoice.touched);

    pickFromCombo("##History", "10 minutes");
    EXPECT_EQ(m_State.historyChoice.index, std::optional<std::size_t>(3));
    EXPECT_TRUE(m_State.historyChoice.touched);

    // Picking only edits the dialog's state: still open, nothing saved.
    EXPECT_TRUE(runFrame().open);
}

// #3376: under WSL, with the Interface scale on Auto, the dialog says WSLg reports 100% and where Windows' scale is;
// elsewhere, or with a scale picked, it says nothing. Auto's own text shows the scale it picked.
TEST_F(SettingsDialogRenderTest, UnderWslAutoExplainsWslgsHundredPercent)
{
    static_cast<void>(openAndSettle());
    std::string text = runFrameText();
    EXPECT_TRUE(text.contains("Interface scale")) << text;
    EXPECT_TRUE(text.contains("Auto (")) << text;
    EXPECT_FALSE(text.contains("WSLg reports")) << "not under WSL";

    m_State.underWsl = true;
    text = runFrameText();
    EXPECT_TRUE(text.contains("WSLg reports every display at 100%")) << text;
    EXPECT_TRUE(text.contains("Windows Settings > Display > Scale")) << text;

    pickFromCombo("##InterfaceScale", "175%");
    text = runFrameText();
    EXPECT_FALSE(text.contains("WSLg reports")) << "a picked scale needs no explanation";
}

// #4318: why config.toml couldn't be used is said in the Advanced section, above Edit Config File; nothing without one.
TEST_F(SettingsDialogRenderTest, AConfigProblemIsSaidAboveEditConfigFile)
{
    static_cast<void>(openAndSettle());
    std::string text = runFrameText();
    EXPECT_FALSE(text.contains("line 2, column 7")) << text;

    m_State.configProblem = "config.toml: line 2, column 7";
    text = runFrameText();
    const std::size_t problem = text.find("config.toml: line 2, column 7");
    ASSERT_NE(problem, std::string::npos) << text;
    const std::size_t button = text.find("Edit Config File");
    ASSERT_NE(button, std::string::npos) << text;
    EXPECT_LT(problem, button) << "said above the button that opens the file";
}

// #5124: each theme file that couldn't be loaded is said in the Advanced section, above Open Themes Folder; nothing
// without one.
TEST_F(SettingsDialogRenderTest, ThemeFilesThatCouldntBeLoadedAreSaidAboveOpenThemesFolder)
{
    static_cast<void>(openAndSettle());
    std::string text = runFrameText();
    EXPECT_FALSE(text.contains("couldn't be loaded")) << text;
    EXPECT_FALSE(text.contains("restart it after fixing one")) << text;

    m_State.themeProblems = {"mine.toml couldn't be loaded: line 12: expected a value",
                             "other.toml couldn't be loaded: the file couldn't be opened"};
    text = runFrameText();
    const std::size_t first = text.find("mine.toml couldn't be loaded: line 12: expected a value");
    const std::size_t second = text.find("other.toml couldn't be loaded: the file couldn't be opened");
    const std::size_t button = text.find("Open Themes Folder");
    ASSERT_NE(first, std::string::npos) << text;
    ASSERT_NE(second, std::string::npos) << text;
    ASSERT_NE(button, std::string::npos) << text;
    EXPECT_LT(first, second) << "in the order the files were read";
    EXPECT_LT(second, button) << "said above the button that opens the folder";
    EXPECT_TRUE(text.contains("restart it after fixing one")) << "a fix shows after a restart: " << text;
}

// #3376 review: a hand-edited scale with no preset (interface_scale = 180) reads Custom (180%), not Auto, and under WSL
// gets no Auto note, since the setting is in force.
TEST_F(SettingsDialogRenderTest, AHandEditedScaleReadsCustomAndGetsNoAutoNote)
{
    auto& settings = UserConfig::get().settings();
    const int saved = settings.interfaceScalePercent;
    settings.interfaceScalePercent = 180;
    SettingsDialog::load(m_State, settings, themes());
    m_State.underWsl = true;
    static_cast<void>(openAndSettle());
    const std::string text = runFrameText();
    EXPECT_TRUE(text.contains("Custom (180%)")) << text;
    EXPECT_FALSE(text.contains("WSLg reports")) << text;
    settings.interfaceScalePercent = saved;
}

// The Escape that closes an open combo must not also close the dialog (SettingsDialog's
// comboOpenLastFrame guard): with a combo open, the dialog stays, unsaved and unchanged.
TEST_F(SettingsDialogRenderTest, EscapeWithAComboOpenKeepsTheDialog)
{
    static_cast<void>(openAndSettle());
    pressInBody("##RefreshRate");
    static_cast<void>(runFrame());
    static_cast<void>(runFrame());
    ASSERT_GE(GImGui->OpenPopupStack.Size, 2); // the dialog, and the combo over it

    ImGui::GetIO().AddKeyEvent(ImGuiKey_Escape, true);
    static_cast<void>(runFrame());
    ImGui::GetIO().AddKeyEvent(ImGuiKey_Escape, false);
    const Measured after = settle();
    EXPECT_TRUE(after.open);
    EXPECT_FALSE(m_State.refreshRateChoice.touched);
}

TEST_F(SettingsDialogRenderTest, StaysClosedUntilRequested)
{
    const Measured measured = settle();
    EXPECT_FALSE(measured.open);
    EXPECT_EQ(measured.action, SettingsAction::None);
}

TEST_F(SettingsDialogRenderTest, OpensCentredInsideTheWindow)
{
    const Measured measured = openAndSettle();
    ASSERT_TRUE(measured.open);
    EXPECT_FALSE(m_State.openRequested);
    const ImVec2 display = ImGui::GetIO().DisplaySize;
    EXPECT_NEAR(measured.pos.x + (measured.size.x * 0.5F), display.x * 0.5F, 1.0F);
    EXPECT_NEAR(measured.pos.y + (measured.size.y * 0.5F), display.y * 0.5F, 1.0F);
    expectInsideDisplay(measured);
    EXPECT_NE(body(), nullptr);
}

// #1891: a refresh rate and history length that are no option show as "Custom (...)" previews, and the
// combos are sized for them too, so the dialog is at least as wide and still inside the window.
TEST_F(SettingsDialogRenderTest, CustomValuesAreMeasuredForTheCombos)
{
    const Measured standard = openAndSettle();
    ASSERT_TRUE(standard.open);
    pressFooter(SettingsDialog::CANCEL_LABEL);
    ASSERT_FALSE(settle().open);

    UserSettings custom;
    custom.refreshIntervalMs = 750; // no option
    custom.maxHistorySeconds = 777; // no option
    SettingsDialog::load(m_State, custom, themes());
    ASSERT_FALSE(m_State.customRefreshPreview.empty());
    ASSERT_FALSE(m_State.customHistoryPreview.empty());
    const Measured measured = openAndSettle();
    ASSERT_TRUE(measured.open);
    EXPECT_GE(measured.size.x, standard.size.x);
    expectInsideDisplay(measured);
}

TEST_F(SettingsDialogRenderTest, StaysInsideASmallWindowAtALargeFont)
{
    ImGui::GetIO().DisplaySize = ImVec2(480.0F, 320.0F);
    ImGui::GetStyle().FontScaleMain = 2.0F;
    const Measured measured = openAndSettle();
    ASSERT_TRUE(measured.open);
    EXPECT_LE(measured.size.x, UI::DialogMetrics::computeDialogMaxExtent(480.0F) + 1.0F);
    EXPECT_LE(measured.size.y, UI::DialogMetrics::computeDialogMaxExtent(320.0F) + 1.0F);
    expectInsideDisplay(measured);
}

TEST_F(SettingsDialogRenderTest, CancelClosesWithoutSaving)
{
    ASSERT_TRUE(openAndSettle().open);
    pressFooter(SettingsDialog::CANCEL_LABEL);
    EXPECT_EQ(runFrame().action, SettingsAction::None);
    EXPECT_FALSE(settle().open);
}

TEST_F(SettingsDialogRenderTest, EscapeClosesWithoutSaving)
{
    ASSERT_TRUE(openAndSettle().open);
    ImGui::GetIO().AddKeyEvent(ImGuiKey_Escape, true);
    EXPECT_EQ(runFrame().action, SettingsAction::None);
    ImGui::GetIO().AddKeyEvent(ImGuiKey_Escape, false);
    EXPECT_FALSE(settle().open);
}

// #2827: a close request (a CloseDialogEvent, TASKSMACK_DEMO's close=dialog) closes the dialog as Cancel
// does and is spent by it; one made while the dialog is closed is dropped, not kept for the next opening.
TEST_F(SettingsDialogRenderTest, ACloseRequestClosesWithoutSaving)
{
    ASSERT_TRUE(openAndSettle().open);
    m_State.closeRequested = true;
    EXPECT_EQ(runFrame().action, SettingsAction::None);
    EXPECT_FALSE(settle().open);
    EXPECT_FALSE(m_State.closeRequested);
}

TEST_F(SettingsDialogRenderTest, ACloseRequestWhileClosedIsDropped)
{
    m_State.closeRequested = true;
    EXPECT_FALSE(settle().open);
    EXPECT_FALSE(m_State.closeRequested);
    EXPECT_TRUE(openAndSettle().open);
}

TEST_F(SettingsDialogRenderTest, SaveIsReportedAndCloses)
{
    ASSERT_TRUE(openAndSettle().open);
    pressFilledFooter(SettingsDialog::SAVE_LABEL);
    EXPECT_EQ(runFrame().action, SettingsAction::Save);
    EXPECT_FALSE(settle().open);
}

TEST_F(SettingsDialogRenderTest, ResetToDefaultsChangesTheControlsAndStaysOpen)
{
    UserSettings settings;
    settings.themeId = "cyberpunk";
    SettingsDialog::load(m_State, settings, themes());
    ASSERT_TRUE(openAndSettle().open);
    pressFooter(SettingsDialog::RESET_LABEL);
    EXPECT_EQ(runFrame().action, SettingsAction::None);
    EXPECT_EQ(m_State.themeChoice.index, std::optional<std::size_t>(0));
    EXPECT_TRUE(m_State.themeChoice.touched);
    EXPECT_TRUE(settle().open);
}

TEST_F(SettingsDialogRenderTest, TheFolderButtonsAreReportedAndKeepItOpen)
{
    ASSERT_TRUE(openAndSettle().open);
    pressInBody(SettingsDialog::EDIT_CONFIG_LABEL);
    EXPECT_EQ(runFrame().action, SettingsAction::EditConfig);
    pressInBody(SettingsDialog::OPEN_THEMES_LABEL);
    EXPECT_EQ(runFrame().action, SettingsAction::OpenThemesFolder);
    EXPECT_TRUE(settle().open);
}

TEST_F(SettingsDialogRenderTest, AboutIsReportedAndClosesSettings)
{
    ASSERT_TRUE(openAndSettle().open);
    pressInBody(SettingsDialog::ABOUT_LABEL);
    EXPECT_EQ(runFrame().action, SettingsAction::OpenAbout);
    EXPECT_FALSE(settle().open);
}

// #3078: each alert's checkbox edits the state, under its kind's ID; loaded from the settings, and Reset puts them off.
TEST_F(SettingsDialogRenderTest, TheAlertsAreLoadedEditedAndReset)
{
    using Domain::AlertKind;
    UserSettings stored;
    stored.alerts[AlertKind::Memory] = {.enabled = true, .threshold = 70, .holdSeconds = 15};
    stored.alertNotifications = false;
    SettingsDialog::load(m_State, stored, themes());
    EXPECT_EQ(m_State.alerts, stored.alerts);
    ASSERT_TRUE(openAndSettle().open);
    const ImGuiWindow* window = body();
    ASSERT_NE(window, nullptr);
    const int kind = static_cast<int>(AlertKind::ProcessCpu);
    const ImGuiID row = ImHashData(&kind, sizeof(kind), window->ID);
    ImGui::ActivateItemByID(ImHashStr("One process's CPU", 0, row));
    static_cast<void>(runFrame());
    EXPECT_TRUE(m_State.alerts[AlertKind::ProcessCpu].enabled);
    EXPECT_FALSE(m_State.alerts[AlertKind::Cpu].enabled);
    EXPECT_FALSE(m_State.alertNotifications);
    pressInBody(SettingsDialog::ALERT_NOTIFY_LABEL); // on both platforms (#5109)
    static_cast<void>(runFrame());
    EXPECT_TRUE(m_State.alertNotifications);

    const std::string text = runFrameText();
    EXPECT_TRUE(text.contains("at or over")) << text;
    EXPECT_TRUE(text.contains(SettingsDialog::ALERTS_NOTE)) << text;

    SettingsDialog::resetToDefaults(m_State);
    EXPECT_EQ(m_State.alerts, Domain::AlertSettings{});
    EXPECT_TRUE(m_State.alertNotifications);
}

// Review of #5108: with text doubled in a 480x320 window the whole rule didn't fit on a line, and the body doesn't
// scroll sideways, so the seconds were out of reach.
TEST_F(SettingsDialogRenderTest, EveryAlertFieldIsInsideASmallWindowWithLargeText)
{
    for (Domain::AlertSetting& alert : m_State.alerts.byKind)
    {
        alert.enabled = true;
    }
    for (const bool small : {false, true})
    {
        SCOPED_TRACE(small);
        if (small)
        {
            ImGui::GetIO().DisplaySize = ImVec2(480.0F, 320.0F);
            ImGui::GetStyle().FontScaleMain = 2.0F;
        }
        ASSERT_TRUE(openAndSettle().open);
        for (int kind = 0; kind < static_cast<int>(Domain::ALERT_KIND_COUNT); ++kind)
        {
            for (const char* field : {SettingsDialog::ALERT_THRESHOLD_ID, SettingsDialog::ALERT_SECONDS_ID})
            {
                const ImGuiWindow* window = body();
                ASSERT_NE(window, nullptr);
                const ImGuiID id = ImHashStr(field, 0, ImHashData(&kind, sizeof(kind), window->ID));
                ImGui::ActivateItemByID(id);
                static_cast<void>(runFrame());
                static_cast<void>(runFrame());
                ASSERT_EQ(GImGui->NavId, id) << field << " of kind " << kind << " wasn't drawn";
                ImGuiWindow* drawn = ImGui::FindWindowByID(window->ID);
                ASSERT_NE(drawn, nullptr);
                const ImRect bounds = ImGui::WindowRectRelToAbs(drawn, drawn->NavRectRel[ImGuiNavLayer_Main]);
                EXPECT_GE(bounds.Min.x, drawn->InnerRect.Min.x) << field << " of kind " << kind;
                EXPECT_LE(bounds.Max.x, drawn->InnerRect.Max.x) << field << " of kind " << kind;
            }
        }
    }
}

TEST(SettingsDialogStateTest, AnAlertsNumbersAreBroughtInsideWhatIsOffered)
{
    using Domain::AlertKind;
    Domain::AlertSettings typed;
    typed[AlertKind::Cpu] = {.enabled = true, .threshold = 0, .holdSeconds = 0};
    typed[AlertKind::CpuTemperature] = {.enabled = true, .threshold = 500, .holdSeconds = 100000};
    const Domain::AlertSettings saved = SettingsDialog::clampedAlerts(typed);
    EXPECT_EQ(saved[AlertKind::Cpu], (Domain::AlertSetting{.enabled = true, .threshold = 1, .holdSeconds = 1}));
    EXPECT_EQ(saved[AlertKind::CpuTemperature], (Domain::AlertSetting{.enabled = true, .threshold = 120, .holdSeconds = 3600}));
    EXPECT_EQ(saved[AlertKind::Memory], typed[AlertKind::Memory]);
}

TEST_F(SettingsDialogRenderTest, TheLimitedDataNoticeCheckboxEditsTheState)
{
    ASSERT_TRUE(m_State.showPrivilegeNotice);
    ASSERT_TRUE(openAndSettle().open);
    pressInBody(SettingsDialog::PRIVILEGE_NOTICE_LABEL);
    (void) runFrame();
    EXPECT_FALSE(m_State.showPrivilegeNotice);
}

// #2040: the checkbox edits the state, which Save hands the layer; the stored value is loaded into it, and Reset to
// defaults puts it back off. On both platforms since #3366.
TEST_F(SettingsDialogRenderTest, TheUdpCheckboxEditsTheState)
{
    ASSERT_FALSE(m_State.udpEventTrace);
    ASSERT_TRUE(openAndSettle().open);
    pressInBody(SettingsDialog::UDP_EVENT_TRACE_LABEL);
    (void) runFrame();
    EXPECT_TRUE(m_State.udpEventTrace);
    pressInBody(SettingsDialog::UDP_EVENT_TRACE_LABEL);
    (void) runFrame();
    EXPECT_FALSE(m_State.udpEventTrace);
}

// #3366, both platforms since #3879: a counter this system can't load isn't offered: off, the checkbox doesn't turn on; on (the setting
// stored before the counter failed), it still turns off.
TEST_F(SettingsDialogRenderTest, AnUnsupportedUdpCounterCanBeTurnedOffButNotOn)
{
    m_State.udpUnsupported = true;
    m_State.udpProblem = "fexit: loading failed: Operation not permitted";
    ASSERT_TRUE(openAndSettle().open);
    pressInBody(SettingsDialog::UDP_EVENT_TRACE_LABEL);
    (void) runFrame();
    EXPECT_FALSE(m_State.udpEventTrace) << "disabled while off";

    m_State.udpEventTrace = true;
    (void) runFrame();
    pressInBody(SettingsDialog::UDP_EVENT_TRACE_LABEL);
    (void) runFrame();
    EXPECT_FALSE(m_State.udpEventTrace) << "an enabled preference can still be turned off";
}

TEST(SettingsDialogStateTest, TheUdpTraceIsLoadedAndResetToOff)
{
    UserSettings settings;
    settings.udpEventTrace = true;
    SettingsDialog::State state;
    SettingsDialog::load(state, settings, themes());
    EXPECT_TRUE(state.udpEventTrace);
    SettingsDialog::resetToDefaults(state);
    EXPECT_EQ(state.udpEventTrace, UserSettings{}.udpEventTrace);
}

// #3093: "Check for updates daily" is off by default, loaded from the stored setting and reset to off;
// what the shell says about the check (offered, running, the last result) is the layer's, so load() and
// Reset leave it alone.
TEST(SettingsDialogStateTest, TheUpdateCheckIsLoadedAndResetToOff)
{
    EXPECT_FALSE(UserSettings{}.updates.enabled);
    UserSettings settings;
    settings.updates.enabled = true;
    SettingsDialog::State state;
    state.updateCheckOffered = true;
    state.updateSummary = "Up to date";
    SettingsDialog::load(state, settings, themes());
    EXPECT_TRUE(state.checkForUpdates);
    SettingsDialog::resetToDefaults(state);
    EXPECT_FALSE(state.checkForUpdates);
    EXPECT_TRUE(state.updateCheckOffered);
    EXPECT_EQ(state.updateSummary, "Up to date");
}

// #3093: the rows are there only where the check is offered; the checkbox edits the state Save hands the
// layer.
TEST_F(SettingsDialogRenderTest, TheUpdateCheckRowsShowOnlyWhereItIsOffered)
{
    ASSERT_TRUE(openAndSettle().open);
    pressInBody(SettingsDialog::CHECK_UPDATES_LABEL);
    static_cast<void>(runFrame());
    EXPECT_FALSE(m_State.checkForUpdates); // not drawn, so not pressed

    m_State.updateCheckOffered = true;
    static_cast<void>(settle());
    pressInBody(SettingsDialog::CHECK_UPDATES_LABEL);
    static_cast<void>(runFrame());
    EXPECT_TRUE(m_State.checkForUpdates);
    pressInBody(SettingsDialog::CHECK_UPDATES_LABEL);
    static_cast<void>(runFrame());
    EXPECT_FALSE(m_State.checkForUpdates);
}

// #3093: Check now asks only while the box is ticked (an unticked box means no request) and not while a
// check runs; it is reported to the layer and keeps the dialog open.
TEST_F(SettingsDialogRenderTest, CheckNowIsReportedOnlyWhileTickedAndIdle)
{
    m_State.updateCheckOffered = true;
    ASSERT_TRUE(openAndSettle().open);
    pressInBody(SettingsDialog::CHECK_NOW_LABEL);
    EXPECT_EQ(runFrame().action, SettingsAction::None); // unticked: disabled

    m_State.checkForUpdates = true;
    static_cast<void>(settle());
    pressInBody(SettingsDialog::CHECK_NOW_LABEL);
    EXPECT_EQ(runFrame().action, SettingsAction::CheckForUpdates);
    EXPECT_TRUE(settle().open);

    m_State.updateChecking = true;
    m_State.updateSummary = "Checking for updates\xE2\x80\xA6";
    static_cast<void>(settle());
    pressInBody(SettingsDialog::CHECK_NOW_LABEL);
    EXPECT_EQ(runFrame().action, SettingsAction::None); // one at a time
    EXPECT_TRUE(settle().open);
}

// #4757: hovering a disabled Check now says why it is, and an enabled one has nothing to explain.
TEST_F(SettingsDialogRenderTest, ADisabledCheckNowSaysWhy)
{
    ImGui::GetIO().DisplaySize = ImVec2(1600.0F, 1600.0F); // The whole body in view, unscrolled
    ImGui::GetStyle().HoverStationaryDelay = 0.0F;
    ImGui::GetStyle().HoverDelayShort = 0.0F;
    ImGui::GetStyle().HoverDelayNormal = 0.0F;
    m_State.updateCheckOffered = true;
    ASSERT_TRUE(openAndSettle().open);

    // The pointer down the body's left edge, where the buttons start, until @p reason shows
    const auto hoverShows = [&](const char* reason)
    {
        const ImGuiWindow* window = body();
        if (window == nullptr)
        {
            return false;
        }
        const float x = window->DC.CursorStartPos.x + ImGui::GetFontSize();
        for (float y = window->InnerRect.Min.y; y < window->InnerRect.Max.y; y += ImGui::GetFontSize() * 0.5F)
        {
            ImGui::GetIO().AddMousePosEvent(x, y);
            static_cast<void>(runFrame());
            static_cast<void>(runFrame());
            if (runFrameText().contains(reason))
            {
                return true;
            }
        }
        return false;
    };
    EXPECT_TRUE(hoverShows(SettingsDialog::CHECK_NOW_NEEDS_DAILY));

    m_State.checkForUpdates = true;
    EXPECT_FALSE(hoverShows(SettingsDialog::CHECK_NOW_NEEDS_DAILY));
    m_State.updateChecking = true;
    EXPECT_TRUE(hoverShows(SettingsDialog::CHECK_NOW_RUNNING));
}

// #3093 part 2: the sign-in entry is the setting, not config.toml, so load() and Reset to defaults leave
// its rows' state alone; the layer sets it.
TEST(SettingsDialogStateTest, StartAtLoginIsTheLayersNotLoadedOrReset)
{
    SettingsDialog::State state;
    state.startAtLoginOffered = true;
    state.startAtLoginStatus = Domain::StartAtLogin::classify(std::nullopt, R"(C:\TaskSmack.exe)", true, true);
    state.startAtLogin = true;
    SettingsDialog::load(state, UserSettings{}, themes());
    SettingsDialog::resetToDefaults(state);
    EXPECT_TRUE(state.startAtLoginOffered);
    EXPECT_TRUE(state.startAtLogin);
    EXPECT_EQ(state.startAtLoginStatus.state, Domain::StartAtLogin::State::Off);
}

class SettingsDialogStartAtLoginTest : public SettingsDialogRenderTest
{
  protected:
    static constexpr const char* THIS_COPY = R"(C:\Program Files\TaskSmack\TaskSmack.exe)";

    void show(const std::optional<std::string>& command, bool installed = true)
    {
        m_State.startAtLoginOffered = true;
        m_State.startAtLoginStatus = Domain::StartAtLogin::classify(command, THIS_COPY, installed, true);
        m_State.startAtLogin = m_State.startAtLoginStatus.enabled();
    }
};

// #3093 part 2: the row is there only where it is offered (Windows), and the checkbox edits the state that
// Save hands the layer once the entry is read.
TEST_F(SettingsDialogStartAtLoginTest, TheRowShowsOnlyWhereItIsOffered)
{
    ASSERT_TRUE(openAndSettle().open);
    pressInBody(SettingsDialog::START_AT_LOGIN_LABEL);
    static_cast<void>(runFrame());
    EXPECT_FALSE(m_State.startAtLogin); // not drawn, so not pressed

    show(std::nullopt);
    static_cast<void>(settle());
    pressInBody(SettingsDialog::START_AT_LOGIN_LABEL);
    EXPECT_EQ(runFrame().action, SettingsAction::None) << "Save carries it out";
    EXPECT_TRUE(m_State.startAtLogin);
    pressInBody(SettingsDialog::START_AT_LOGIN_LABEL);
    static_cast<void>(runFrame());
    EXPECT_FALSE(m_State.startAtLogin);
}

// #3093 part 2: before the entry is read, while it is read or changed, and after a failure, the box can't
// be changed: what Save would do is unknown, or about to be undone.
TEST_F(SettingsDialogStartAtLoginTest, TheCheckboxWaitsForTheEntry)
{
    m_State.startAtLoginOffered = true; // State::Unknown
    ASSERT_TRUE(openAndSettle().open);
    pressInBody(SettingsDialog::START_AT_LOGIN_LABEL);
    static_cast<void>(runFrame());
    EXPECT_FALSE(m_State.startAtLogin);

    show(std::nullopt);
    m_State.startAtLoginBusy = true;
    static_cast<void>(settle());
    pressInBody(SettingsDialog::START_AT_LOGIN_LABEL);
    static_cast<void>(runFrame());
    EXPECT_FALSE(m_State.startAtLogin);

    m_State.startAtLoginBusy = false;
    m_State.startAtLoginStatus = Domain::StartAtLogin::failed("Access is denied.");
    static_cast<void>(settle());
    pressInBody(SettingsDialog::START_AT_LOGIN_LABEL);
    static_cast<void>(runFrame());
    EXPECT_FALSE(m_State.startAtLogin);
    EXPECT_TRUE(settle().open);
}

// #3093 part 2: an entry for another copy is ticked and offers Repair, which the layer carries out at once;
// the dialog stays open. Not while a change runs.
TEST_F(SettingsDialogStartAtLoginTest, AnotherCopysEntryOffersRepair)
{
    show(std::nullopt);
    ASSERT_TRUE(openAndSettle().open);
    pressInBody(SettingsDialog::REPAIR_START_AT_LOGIN_LABEL);
    EXPECT_EQ(runFrame().action, SettingsAction::None) << "no Repair while it is off";

    show(Domain::StartAtLogin::runCommand(R"(E:\Moved\TaskSmack.exe)"));
    EXPECT_TRUE(m_State.startAtLogin);
    static_cast<void>(settle());
    pressInBody(SettingsDialog::REPAIR_START_AT_LOGIN_LABEL);
    EXPECT_EQ(runFrame().action, SettingsAction::RepairStartAtLogin);
    EXPECT_TRUE(settle().open);

    m_State.startAtLoginBusy = true;
    static_cast<void>(settle());
    pressInBody(SettingsDialog::REPAIR_START_AT_LOGIN_LABEL);
    EXPECT_EQ(runFrame().action, SettingsAction::None) << "one change at a time";
}

// #3093 part 2: a long path in the status line wraps rather than widening the dialog past the window, and
// the portable copy's note draws too.
TEST_F(SettingsDialogStartAtLoginTest, ALongPathWrapsInsideTheWindow)
{
    ImGui::GetIO().DisplaySize = ImVec2(900.0F, 700.0F);
    show(std::nullopt);
    const Measured before = openAndSettle();
    ASSERT_TRUE(before.open);

    show(Domain::StartAtLogin::runCommand(R"(D:\)" + std::string(300, 'x') + R"(\TaskSmack.exe)"));
    const Measured other = settle();
    expectInsideDisplay(other);
    EXPECT_FLOAT_EQ(other.size.x, before.size.x) << "the path wraps";

    show(Domain::StartAtLogin::runCommand(THIS_COPY), /*installed=*/false);
    ASSERT_TRUE(Domain::StartAtLogin::showPortableNote(m_State.startAtLoginStatus));
    const Measured portable = settle();
    expectInsideDisplay(portable);
    EXPECT_GT(portable.size.y, before.size.y - 1.0F);
}

} // namespace
} // namespace App
