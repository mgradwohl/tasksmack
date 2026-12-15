/// @file test_SettingsLayerRender.cpp
/// @brief The Settings layer (#1395), run headless through its test seam: Core::OpenSettingsEvent opens
/// the dialog, Save writes only what the user picked, raises the refresh-rate and history events and
/// saves the config, and the Advanced buttons hand their paths to the opener, on the layer's open
/// worker (#3155), or raise Core::OpenAboutEvent. UserConfig is redirected to a temporary directory,
/// never the user's config.

#include "App/PlatformOpen.h"
#include "App/SessionAccountCheck.h"
#include "App/SettingsDialog.h"
#include "App/SettingsLayer.h"
#include "App/StartAtLoginSetting.h"
#include "App/TaskManagerReplacementController.h"
#include "App/TaskManagerReplacementText.h"
#include "App/UserConfig.h"
#include "Core/ApplicationEvents.h"
#include "Core/Event.h"
#include "Core/Utf8Path.h"
#include "Domain/AlertMonitor.h"
#include "Domain/StartAtLogin.h"
#include "Mocks/FakeStartAtLogin.h"
#include "Mocks/FakeTaskManagerReplacement.h"
#include "Platform/BrokerProtocol.h"
#include "Platform/SessionAccount.h"
#include "Platform/TaskManagerReplacement.h"
#include "UI/FontPointSize.h"
#include "UI/Theme.h"

#include <gtest/gtest.h>
#include <imgui.h>
#include <imgui_internal.h> // GetTopMostPopupModal(), ImHashStr(), ActivateItemByID(): the modal and its controls

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <future>
#include <iterator>
#include <memory>
#include <optional>
#include <random>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

namespace App
{
namespace
{

/// What the layer handed to its seams.
struct Seen
{
    std::vector<int> refreshIntervalsMs;
    std::vector<int> historySeconds;
    int aboutRequests = 0;
    std::vector<bool> udpEventTrace;
    std::vector<std::filesystem::path> opened;
};

class SettingsLayerRenderTest : public ::testing::Test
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

        m_OriginalPath = UserConfig::get().configPath();
        m_OriginalSettings = UserConfig::get().settings();
        m_OriginalFontSize = UI::Theme::get().fontPointSize();
        std::error_code ec;
        const std::filesystem::path base = std::filesystem::temp_directory_path(ec);
        ASSERT_FALSE(ec);
        std::random_device random;
        for (int attempt = 0; attempt < 100 && m_TempDir.empty(); ++attempt)
        {
            std::filesystem::path candidate = base / ("tasksmack_settings_layer_" + std::to_string(random()));
            if (std::filesystem::create_directory(candidate, ec) && !ec)
            {
                m_TempDir = std::move(candidate);
            }
        }
        ASSERT_FALSE(m_TempDir.empty());
        m_ConfigPath = m_TempDir / "config.toml";
        UserConfig::get().resetConfigPathForTesting(m_ConfigPath);
        ASSERT_EQ(UserConfig::get().configPath(), m_ConfigPath);

        m_Layer = std::make_unique<SettingsLayer>(
            [this](Core::Event& event)
            {
                Core::EventDispatcher dispatcher(event);
                dispatcher.dispatch<Core::RefreshRateChangedEvent>(
                    [this](Core::RefreshRateChangedEvent& e)
                    {
                        m_Seen.refreshIntervalsMs.push_back(e.getIntervalMs());
                        return false;
                    });
                dispatcher.dispatch<Core::HistoryDurationChangedEvent>(
                    [this](Core::HistoryDurationChangedEvent& e)
                    {
                        m_Seen.historySeconds.push_back(e.getSeconds());
                        return false;
                    });
                dispatcher.dispatch<Core::UdpEventTraceChangedEvent>(
                    [this](Core::UdpEventTraceChangedEvent& e)
                    {
                        m_Seen.udpEventTrace.push_back(e.isEnabled());
                        return false;
                    });
                dispatcher.dispatch<Core::OpenAboutEvent>(
                    [this](Core::OpenAboutEvent&)
                    {
                        ++m_Seen.aboutRequests;
                        return false;
                    });
            },
            // On the layer's open worker (#3155): read m_Seen.opened only after waitForOpen().
            [this](const std::filesystem::path& path)
            {
                if (m_HoldOpens.has_value())
                {
                    // Bounded, so a test that fails before releasing it still tears down.
                    static_cast<void>(m_HoldOpens->wait_for(std::chrono::seconds(30)));
                }
                m_Seen.opened.push_back(path);
                return m_OpenResult.load();
            },
            [this] { return m_TempDir; });
    }

    void TearDown() override
    {
        m_Layer.reset();
        UI::Theme::get().setFontPointSize(m_OriginalFontSize);
        UserConfig::get().resetConfigPathForTesting(m_OriginalPath);
        UserConfig::get().settings() = m_OriginalSettings;
        std::error_code ec;
        std::filesystem::remove_all(m_TempDir, ec);
        ImGui::DestroyContext(m_Context);
    }

    /// One frame of the layer over a full-window main window; whether the dialog is open after it.
    bool runFrame()
    {
        ImGui::NewFrame();
        ImGui::SetNextWindowPos(ImVec2(0.0F, 0.0F));
        ImGui::SetNextWindowSize(ImGui::GetIO().DisplaySize);
        ImGui::Begin("Main", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoSavedSettings);
        ImGui::End();
        m_Layer->onRender();
        const bool open = ImGui::IsPopupOpen(SettingsDialog::POPUP_ID);
        ImGui::Render();
        return open;
    }

    bool settle()
    {
        bool open = false;
        for (int frame = 0; frame < SETTLE_FRAMES; ++frame)
        {
            open = runFrame();
        }
        return open;
    }

    /// Raises Core::OpenSettingsEvent at the layer, as the title bar's gear button does, and lets the
    /// dialog appear. False if the layer consumed the event (other layers may want it too).
    bool openDialog()
    {
        Core::OpenSettingsEvent event;
        m_Layer->onEvent(event);
        EXPECT_FALSE(event.isHandled());
        return settle();
    }

    /// Raises Core::CloseDialogEvent at the layer, as TASKSMACK_DEMO's close=dialog does (#2827), and lets
    /// the dialog go; whether it is still open. The event is left for the Help and About layers.
    bool closeDialog()
    {
        Core::CloseDialogEvent event;
        m_Layer->onEvent(event);
        EXPECT_FALSE(event.isHandled());
        return settle();
    }

    /// The modal's scrolling body, where the combos and the Advanced section's buttons are.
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

    /// Presses an item in the scrolling body, then lets it take effect.
    void pressInBody(const char* label)
    {
        const ImGuiWindow* window = body();
        ASSERT_NE(window, nullptr);
        ImGui::ActivateItemByID(ImHashStr(label, 0, window->ID));
        static_cast<void>(runFrame());
        static_cast<void>(runFrame());
    }

    /// Opens the body's combo @p comboId and picks its entry @p entry, a frame or two apiece.
    void pickFromCombo(const char* comboId, const char* entry)
    {
        pressInBody(comboId);
        ASSERT_FALSE(GImGui->OpenPopupStack.empty());
        const ImGuiWindow* combo = GImGui->OpenPopupStack.back().Window;
        ASSERT_NE(combo, nullptr);
        ASSERT_TRUE(std::string_view(combo->Name).contains("Combo")) << combo->Name;
        ImGui::ActivateItemByID(ImHashStr(entry, 0, combo->ID));
        static_cast<void>(runFrame());
        static_cast<void>(runFrame());
    }

    /// Presses a footer button (Reset to defaults): a plain button under the modal's ID.
    void pressFooter(const char* label)
    {
        const ImGuiWindow* modal = ImGui::GetTopMostPopupModal();
        ASSERT_NE(modal, nullptr);
        ImGui::ActivateItemByID(ImHashStr(label, 0, modal->ID));
        static_cast<void>(runFrame());
    }

    /// Presses Save: UI::Widgets::filledButton's "##filled" under the label's ID, on the modal.
    void pressSave()
    {
        const ImGuiWindow* modal = ImGui::GetTopMostPopupModal();
        ASSERT_NE(modal, nullptr);
        ImGui::ActivateItemByID(ImHashStr("##filled", 0, ImHashStr(SettingsDialog::SAVE_LABEL, 0, modal->ID)));
        static_cast<void>(runFrame());
    }

    /// One frame, as runFrame() draws it, and the text it drew (ImGui's own logging).
    std::string frameText()
    {
        ImGui::NewFrame();
        ImGui::SetNextWindowPos(ImVec2(0.0F, 0.0F));
        ImGui::SetNextWindowSize(ImGui::GetIO().DisplaySize);
        ImGui::Begin("Main", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoSavedSettings);
        ImGui::End();
        ImGui::LogToBuffer(); // after the main window, as test_AccessNoticeDialogRender.cpp logs a layer's modal
        m_Layer->onRender();
        std::string captured = GImGui->LogBuffer.c_str();
        ImGui::LogFinish();
        ImGui::Render();
        return captured;
    }

    /// Waits for an open the layer started on its worker, and takes it in (#3155).
    void waitForOpen()
    {
        m_Layer->waitForPendingOpen();
    }

    /// The layer, for the tests that hand it a fake sign-in entry (#3093 part 2).
    [[nodiscard]] SettingsLayer& layer()
    {
        return *m_Layer;
    }

    static constexpr int SETTLE_FRAMES = 6;

    Seen m_Seen;
    /// Set before a press: the opener waits for it, as a slow shell extension would (#3155).
    std::optional<std::shared_future<void>> m_HoldOpens;
    /// What the opener answers: Withheld, as an elevated TaskSmack's open that Windows' shell refused (#3658).
    std::atomic<PlatformOpen::OpenResult> m_OpenResult{PlatformOpen::OpenResult::Opened};
    std::filesystem::path m_ConfigPath;
    std::filesystem::path m_TempDir;

  private:
    ImGuiContext* m_Context = nullptr;
    std::unique_ptr<SettingsLayer> m_Layer;
    std::filesystem::path m_OriginalPath;
    UserSettings m_OriginalSettings;
    int m_OriginalFontSize = UI::FONT_POINT_SIZE_DEFAULT;
};

TEST_F(SettingsLayerRenderTest, StaysClosedUntilOpenSettingsIsRaised)
{
    EXPECT_FALSE(settle());
    EXPECT_TRUE(openDialog());
}

// #2827: Core::CloseDialogEvent (TASKSMACK_DEMO's close=dialog) closes the dialog as Cancel does: nothing
// is saved, and the dialog opens again on the next request.
TEST_F(SettingsLayerRenderTest, CloseDialogEventClosesItWithoutSaving)
{
    EXPECT_FALSE(closeDialog()); // nothing to close yet, and the request is not kept
    ASSERT_TRUE(openDialog());
    EXPECT_FALSE(closeDialog());
    std::error_code ec;
    EXPECT_FALSE(std::filesystem::exists(m_ConfigPath, ec));
    EXPECT_TRUE(openDialog());
}

TEST_F(SettingsLayerRenderTest, SaveWritesThePickedChoicesRaisesTheirEventsAndSaves)
{
    UserSettings& settings = UserConfig::get().settings();
    settings.refreshIntervalMs = 1000;
    settings.maxHistorySeconds = 300;
    settings.fontPointSize = UI::FONT_POINT_SIZE_DEFAULT;
    settings.showPrivilegeNotice = true;
    UI::Theme::get().setFontPointSize(UI::FONT_POINT_SIZE_DEFAULT);
    ASSERT_TRUE(openDialog());

    pickFromCombo("##RefreshRate", "250 ms");
    pickFromCombo("##History", "10 minutes");
    pickFromCombo("##FontSize", "12 pt");                // #3375
    pressInBody(SettingsDialog::PRIVILEGE_NOTICE_LABEL); // unticks it
    pressSave();

    EXPECT_FALSE(settle());
    EXPECT_EQ(settings.refreshIntervalMs, 250);
    EXPECT_EQ(settings.maxHistorySeconds, 600);
    EXPECT_EQ(settings.fontPointSize, 12);
    EXPECT_EQ(UI::Theme::get().fontPointSize(), 12);
    EXPECT_FALSE(settings.showPrivilegeNotice);
    EXPECT_EQ(m_Seen.refreshIntervalsMs, std::vector<int>{250});
    EXPECT_EQ(m_Seen.historySeconds, std::vector<int>{600});
    UserConfig::get().flushPendingSave(); // Save is written by the settings worker (#2916)
    std::error_code ec;
    EXPECT_TRUE(std::filesystem::exists(m_ConfigPath, ec)); // saved to the redirected config

    // The saved file reads back as what was picked.
    UserConfig::get().settings() = UserSettings{};
    UserConfig::get().load();
    EXPECT_EQ(UserConfig::get().settings().refreshIntervalMs, 250);
    EXPECT_EQ(UserConfig::get().settings().maxHistorySeconds, 600);
    EXPECT_EQ(UserConfig::get().settings().fontPointSize, 12);
}

// #1395: the process-icons choice (#1800) is saved when it changes.
TEST_F(SettingsLayerRenderTest, SaveWritesTheProcessIconsChoice)
{
    UserSettings& settings = UserConfig::get().settings();
    settings.showProcessIcons = true;
    ASSERT_TRUE(openDialog());
    pressInBody(SettingsDialog::PROCESS_ICONS_LABEL); // unticks it
    pressSave();
    EXPECT_FALSE(settle());
    EXPECT_FALSE(settings.showProcessIcons);

    ASSERT_TRUE(openDialog());
    pressInBody(SettingsDialog::PROCESS_ICONS_LABEL); // and back on
    pressSave();
    EXPECT_FALSE(settle());
    EXPECT_TRUE(settings.showProcessIcons);
}

TEST_F(SettingsLayerRenderTest, SaveWithNothingPickedRaisesNothing)
{
    UserSettings& settings = UserConfig::get().settings();
    settings.refreshIntervalMs = 500;
    settings.maxHistorySeconds = 120;
    ASSERT_TRUE(openDialog());
    pressSave();

    EXPECT_FALSE(settle());
    // Only the combos the user picked are written (#1120): the stored values stay.
    EXPECT_EQ(settings.refreshIntervalMs, 500);
    EXPECT_EQ(settings.maxHistorySeconds, 120);
    EXPECT_TRUE(m_Seen.refreshIntervalsMs.empty());
    EXPECT_TRUE(m_Seen.historySeconds.empty());
}

TEST_F(SettingsLayerRenderTest, PickingTheStoredValueAgainRaisesNothing)
{
    UserConfig::get().settings().refreshIntervalMs = 250;
    ASSERT_TRUE(openDialog());
    pickFromCombo("##RefreshRate", "250 ms");
    pressSave();
    EXPECT_TRUE(m_Seen.refreshIntervalsMs.empty());
}

TEST_F(SettingsLayerRenderTest, EditConfigOpensTheConfigFile)
{
    // #2145: a first run has no config file yet; it is written before it is opened, or the editor
    // would be handed a path that doesn't exist and nothing would open.
    ASSERT_FALSE(std::filesystem::exists(m_ConfigPath));
    ASSERT_TRUE(openDialog());
    pressInBody(SettingsDialog::EDIT_CONFIG_LABEL);
    waitForOpen(); // written and opened on the worker (#3155)
    ASSERT_EQ(m_Seen.opened.size(), 1U);
    EXPECT_EQ(m_Seen.opened.front(), m_ConfigPath);
    EXPECT_TRUE(std::filesystem::exists(m_ConfigPath)) << "the file is there to open";
}

TEST_F(SettingsLayerRenderTest, EditConfigLeavesAnExistingFileAsItIs)
{
    {
        std::ofstream existing(m_ConfigPath);
        existing << "# edited by hand\n";
    }
    std::error_code ec;
    const auto writtenAt = std::filesystem::last_write_time(m_ConfigPath, ec);
    ASSERT_FALSE(ec);
    ASSERT_TRUE(openDialog());
    pressInBody(SettingsDialog::EDIT_CONFIG_LABEL);
    waitForOpen();
    ASSERT_EQ(m_Seen.opened.size(), 1U);
    EXPECT_EQ(m_Seen.opened.front(), m_ConfigPath);
    EXPECT_EQ(std::filesystem::last_write_time(m_ConfigPath, ec), writtenAt) << "only a missing file is written";
}

// #3155: the open runs on a worker, so a slow one (a shell extension, a network folder) never holds up
// a frame; while it runs both buttons are disabled, so a double click, or the other button, opens
// nothing more. Once it is done, they open again.
TEST_F(SettingsLayerRenderTest, AnOpenStillRunningHoldsNoFrameAndRefusesASecond)
{
    std::promise<void> release;
    m_HoldOpens = release.get_future().share();
    ASSERT_TRUE(openDialog());
    const auto started = std::chrono::steady_clock::now();
    pressInBody(SettingsDialog::OPEN_THEMES_LABEL); // frames run while the open waits
    pressInBody(SettingsDialog::OPEN_THEMES_LABEL); // the double click's second
    pressInBody(SettingsDialog::EDIT_CONFIG_LABEL); // and the other button
    EXPECT_LT(std::chrono::steady_clock::now() - started, std::chrono::seconds(5)) << "no frame waited for the open";
    release.set_value();
    waitForOpen();
    ASSERT_EQ(m_Seen.opened.size(), 1U) << "one open for all three presses";
    EXPECT_EQ(m_Seen.opened.front(), m_TempDir / "themes");

    m_HoldOpens.reset();
    static_cast<void>(runFrame()); // takes the finished open in: the buttons are enabled again
    pressInBody(SettingsDialog::EDIT_CONFIG_LABEL);
    waitForOpen();
    ASSERT_EQ(m_Seen.opened.size(), 2U);
    EXPECT_EQ(m_Seen.opened.back(), m_ConfigPath);
}

// #3658: an elevated TaskSmack never opens the editor or Explorer as administrator. When Windows' shell
// can't open the file as the signed-in user, the dialog names it under the buttons, for the user to open.
TEST_F(SettingsLayerRenderTest, AWithheldOpenIsNamedInTheDialog)
{
    m_OpenResult = PlatformOpen::OpenResult::Withheld;
    ImGui::GetIO().DisplaySize = ImVec2(1600.0F, 4000.0F); // tall enough that the Advanced section isn't scrolled out
    ASSERT_TRUE(openDialog());
    EXPECT_FALSE(frameText().contains("Open it yourself")) << "nothing withheld yet";
    pressInBody(SettingsDialog::EDIT_CONFIG_LABEL);
    waitForOpen();
    ASSERT_EQ(m_Seen.opened.size(), 1U);
    const std::string text = frameText();
    EXPECT_TRUE(text.contains("Open it yourself: " + Core::pathToUtf8(m_ConfigPath))) << text;

    m_OpenResult = PlatformOpen::OpenResult::Opened;
    pressInBody(SettingsDialog::OPEN_THEMES_LABEL);
    waitForOpen();
    EXPECT_FALSE(frameText().contains("Open it yourself")) << "an open that worked clears it";
}

TEST_F(SettingsLayerRenderTest, OpenThemesFolderMakesAndOpensTheUserThemesDirectory)
{
    ASSERT_TRUE(openDialog());
    pressInBody(SettingsDialog::OPEN_THEMES_LABEL);
    waitForOpen(); // made and opened on the worker (#3155)
    ASSERT_EQ(m_Seen.opened.size(), 1U);
    EXPECT_EQ(m_Seen.opened.front(), m_TempDir / "themes");
    std::error_code ec;
    EXPECT_TRUE(std::filesystem::is_directory(m_TempDir / "themes", ec)); // created so the button always opens something
}

TEST_F(SettingsLayerRenderTest, AboutRaisesOpenAbout)
{
    ASSERT_TRUE(openDialog());
    pressInBody(SettingsDialog::ABOUT_LABEL);
    EXPECT_EQ(m_Seen.aboutRequests, 1);
}

TEST_F(SettingsLayerRenderTest, ResetThenSaveWritesTheDefaultsAndRaisesTheirEvents)
{
    // Every setting away from its default, the ones without a control on this platform included
    // (native decorations show only on Wayland, the UDP trace only on Windows): Reset still moves them.
    const UserSettings defaults;
    UserSettings& settings = UserConfig::get().settings();
    settings.refreshIntervalMs = 250;
    settings.forceNativeWindowDecorationsOnWayland = !defaults.forceNativeWindowDecorationsOnWayland;
    settings.showPrivilegeNotice = !defaults.showPrivilegeNotice;
    settings.udpEventTrace = !defaults.udpEventTrace;
    settings.showProcessIcons = !defaults.showProcessIcons;
    ASSERT_TRUE(openDialog());

    pressFooter(SettingsDialog::RESET_LABEL);
    pressSave();

    EXPECT_FALSE(settle());
    EXPECT_EQ(settings.refreshIntervalMs, defaults.refreshIntervalMs);
    EXPECT_EQ(settings.forceNativeWindowDecorationsOnWayland, defaults.forceNativeWindowDecorationsOnWayland);
    EXPECT_EQ(settings.showPrivilegeNotice, defaults.showPrivilegeNotice);
    EXPECT_EQ(settings.udpEventTrace, defaults.udpEventTrace);
    EXPECT_EQ(settings.showProcessIcons, defaults.showProcessIcons);
    EXPECT_EQ(m_Seen.refreshIntervalsMs, std::vector<int>{defaults.refreshIntervalMs});
    EXPECT_EQ(m_Seen.udpEventTrace, std::vector<bool>{defaults.udpEventTrace}); // the Processes panel starts or stops it now
}

// #2040: ticking the checkbox and saving raises the event the Processes panel starts counting on; unticking it and
// saving raises it again, to stop it. On both platforms since #3366.
// #3374: Reset to defaults then Save puts back the settings the defaults test doesn't move: new-process highlighting
// (#3060), the update check (#3093) and a VirusTotal key (#3094, cleared: the default is none).
TEST_F(SettingsLayerRenderTest, ResetThenSavePutsBackHighlightingTheUpdateCheckAndTheKey)
{
    const UserSettings defaults{};
    UserSettings& settings = UserConfig::get().settings();
    settings.highlightNewProcesses = !defaults.highlightNewProcesses;
    settings.updates.enabled = !defaults.updates.enabled;
    settings.virusTotalApiKey = std::string(64, 'a');
    ASSERT_TRUE(openDialog());
    pressFooter(SettingsDialog::RESET_LABEL);
    pressSave();
    EXPECT_FALSE(settle());
    EXPECT_EQ(settings.highlightNewProcesses, defaults.highlightNewProcesses);
    EXPECT_EQ(settings.updates.enabled, defaults.updates.enabled);
    EXPECT_TRUE(settings.virusTotalApiKey.empty());
}

// #5170: the alerts are the Alerts dialog's. Settings' Save, after Reset to defaults too, leaves them as they are in
// memory, even when they changed after Settings opened, and the file it writes keeps them.
TEST_F(SettingsLayerRenderTest, SaveAndResetLeaveTheAlertsAsTheAlertsDialogSavedThem)
{
    UserSettings& settings = UserConfig::get().settings();
    settings.alerts[Domain::AlertKind::Cpu] = {.enabled = true, .threshold = 80, .holdSeconds = 30};
    settings.alertNotifications = false;
    ASSERT_TRUE(openDialog());
    Domain::AlertSettings saved = settings.alerts; // as if the Alerts dialog saved again while Settings was loaded
    saved[Domain::AlertKind::Memory] = {.enabled = true, .threshold = 70, .holdSeconds = 15};
    settings.alerts = saved;
    pressFooter(SettingsDialog::RESET_LABEL);
    pressSave();
    EXPECT_FALSE(settle());
    EXPECT_EQ(settings.alerts, saved);
    EXPECT_FALSE(settings.alertNotifications);

    UserConfig::get().flushPendingSave();
    UserConfig::get().settings() = UserSettings{};
    UserConfig::get().load();
    EXPECT_EQ(UserConfig::get().settings().alerts, saved);
    EXPECT_FALSE(UserConfig::get().settings().alertNotifications);
}

// #3376, #3374: an Interface scale picked in the combo is saved and handed to the theme at once.
TEST_F(SettingsLayerRenderTest, APickedInterfaceScaleIsSavedAndReachesTheTheme)
{
    UserSettings& settings = UserConfig::get().settings();
    settings.interfaceScalePercent = 0;
    UI::Theme::get().setInterfaceScalePercent(0);
    ASSERT_TRUE(openDialog());
    pickFromCombo("##InterfaceScale", "150%");
    pressSave();
    EXPECT_FALSE(settle());
    EXPECT_EQ(settings.interfaceScalePercent, 150);
    EXPECT_EQ(UI::Theme::get().interfaceScalePercent(), 150);
    UI::Theme::get().setInterfaceScalePercent(0); // the fixture restores the settings, not the theme
}

TEST_F(SettingsLayerRenderTest, TheUdpCheckboxIsSavedAndRaisesItsEvent)
{
    UserSettings& settings = UserConfig::get().settings();
    settings.udpEventTrace = false;
    ASSERT_TRUE(openDialog());
    pressInBody(SettingsDialog::UDP_EVENT_TRACE_LABEL); // ticks it
    pressSave();
    EXPECT_FALSE(settle());
    EXPECT_TRUE(settings.udpEventTrace);
    EXPECT_EQ(m_Seen.udpEventTrace, std::vector<bool>{true});

    ASSERT_TRUE(openDialog());
    pressInBody(SettingsDialog::UDP_EVENT_TRACE_LABEL); // and off again
    pressSave();
    EXPECT_FALSE(settle());
    EXPECT_FALSE(settings.udpEventTrace);
    EXPECT_EQ(m_Seen.udpEventTrace, (std::vector<bool>{true, false}));

    // Saved to the redirected config: it reads back off.
    UserConfig::get().settings().udpEventTrace = true;
    UserConfig::get().load();
    EXPECT_FALSE(UserConfig::get().settings().udpEventTrace);
}

TEST_F(SettingsLayerRenderTest, TheUdpCheckboxPutBackBeforeSaveRaisesNothing)
{
    UserSettings& settings = UserConfig::get().settings();
    settings.udpEventTrace = false;
    ASSERT_TRUE(openDialog());
    pressInBody(SettingsDialog::UDP_EVENT_TRACE_LABEL); // ticked...
    pressInBody(SettingsDialog::UDP_EVENT_TRACE_LABEL); // ...and unticked before Save
    pressSave();
    EXPECT_FALSE(settle());
    EXPECT_FALSE(settings.udpEventTrace);
    EXPECT_TRUE(m_Seen.udpEventTrace.empty()); // unchanged: the trace is left as it is
}

// #3366, #4603: what the Processes panel's collector last said, raised as an event, reaches the dialog, and outlasts
// the dialog opening (load() leaves it alone).
TEST_F(SettingsLayerRenderTest, TheUdpCountersStatusEventReachesTheDialog)
{
    Core::UdpCountingStatusChangedEvent unsupported(false, true, "kretprobe: loading failed: no BTF");
    layer().onEvent(unsupported);
    EXPECT_FALSE(unsupported.isHandled()) << "not consumed";
    ASSERT_TRUE(openDialog());
    EXPECT_TRUE(layer().dialogState().udpUnsupported);
    EXPECT_EQ(layer().dialogState().udpProblem, "kretprobe: loading failed: no BTF");

    Core::UdpCountingStatusChangedEvent delivering(true, false, {});
    layer().onEvent(delivering);
    static_cast<void>(settle());
    EXPECT_TRUE(layer().dialogState().udpDelivering);
    EXPECT_FALSE(layer().dialogState().udpUnsupported);
    EXPECT_TRUE(layer().dialogState().udpProblem.empty());
    ASSERT_FALSE(closeDialog());
}

// #3072: Replace Task Manager's rows show only with a controller, it is read again as the dialog opens, and
// a click on the toggle starts the change at once, on the controller's worker, without Save.
TEST_F(SettingsLayerRenderTest, ReplaceTaskManagerActsAtOnceThroughItsController)
{
    ASSERT_TRUE(openDialog());
    EXPECT_EQ(layer().dialogState().taskManager, nullptr) << "no controller: no rows";
    ASSERT_FALSE(closeDialog());

    const auto fake = std::make_shared<Mocks::FakeTaskManagerReplacement>();
    const auto controller = std::make_shared<TaskManagerReplacementController>(fake);
    layer().setTaskManagerReplacement(controller);
    ASSERT_TRUE(openDialog());
    controller->waitForWork();
    EXPECT_EQ(fake->reads, 1) << "read as the dialog opened";
    static_cast<void>(settle());
    ASSERT_NE(layer().dialogState().taskManager, nullptr);

    const ImGuiWindow* window = body();
    ASSERT_NE(window, nullptr);
    ImGui::ActivateItemByID(ImHashStr(TaskManagerReplacementText::TOGGLE_LABEL, 0, ImHashStr("TaskManagerReplacement", 0, window->ID)));
    static_cast<void>(runFrame());
    static_cast<void>(runFrame());
    controller->waitForWork();
    ASSERT_EQ(fake->changes.size(), 1U);
    EXPECT_EQ(fake->changes.front().first, Platform::Broker::TaskManagerChange::Set);
    EXPECT_FALSE(fake->changes.front().second);
    EXPECT_EQ(layer().dialogState().taskManagerRequest, TaskManagerRequest::None) << "handed on";
    EXPECT_EQ(controller->view().info.transform([](const auto& info) { return info.status.state; }),
              std::optional{Platform::TaskManagerReplacement::State::ThisCopy});
    EXPECT_TRUE(settle()) << "still open: the change needs no Save";

    layer().setTaskManagerReplacement(nullptr);
    EXPECT_EQ(layer().dialogState().taskManager, nullptr);
}

TEST_F(SettingsLayerRenderTest, OpenThemesFolderStillOpensWhenItCantBeCreated)
{
    // A file where the folder belongs: create_directories fails, and the path is opened anyway (the
    // handler says what it can't open).
    {
        std::ofstream blocker(m_TempDir / "themes");
        blocker << "not a folder";
    }
    ASSERT_TRUE(openDialog());
    pressInBody(SettingsDialog::OPEN_THEMES_LABEL);
    waitForOpen();
    ASSERT_EQ(m_Seen.opened.size(), 1U);
    EXPECT_EQ(m_Seen.opened.front(), m_TempDir / "themes");
    std::error_code ec;
    EXPECT_TRUE(std::filesystem::is_regular_file(m_TempDir / "themes", ec));
}

// #3093 part 2: start at sign-in, through a fake entry (never the registry).
class SettingsLayerStartAtLoginTest : public SettingsLayerRenderTest
{
  protected:
    static constexpr const char* THIS_COPY_COMMAND = R"("C:\Program Files\TaskSmack\TaskSmack.exe" --minimized)";

    void SetUp() override
    {
        SettingsLayerRenderTest::SetUp();
        layer().setStartAtLoginEntry(m_Entry);
    }

    /// Opens the dialog and lets the entry's read come in.
    void openAndRead()
    {
        ASSERT_TRUE(openDialog());
        layer().waitForStartAtLoginForTesting();
        static_cast<void>(settle());
    }

    [[nodiscard]] TestSupport::FakeStartAtLogin::Data data()
    {
        return m_Entry->with([](const TestSupport::FakeStartAtLogin::Data& d) { return d; });
    }

    std::shared_ptr<TestSupport::FakeStartAtLogin> m_Entry = std::make_shared<TestSupport::FakeStartAtLogin>();
};

// The test seam's layer has no entry: nothing is offered, so nothing can be written.
TEST_F(SettingsLayerRenderTest, StartAtLoginIsHiddenWithoutAnEntry)
{
    ASSERT_TRUE(openDialog());
    pressInBody(SettingsDialog::START_AT_LOGIN_LABEL);
    pressSave();
    EXPECT_FALSE(settle());
}

// Opening reads the entry; ticking the box and saving writes this copy's quoted path and --minimized,
// read back after; unticking and saving deletes it; a Save that changes nothing writes nothing.
TEST_F(SettingsLayerStartAtLoginTest, SaveTurnsTheEntryOnAndOffOnlyWhenChanged)
{
    openAndRead();
    EXPECT_EQ(data().reads, 1);
    pressInBody(SettingsDialog::START_AT_LOGIN_LABEL); // ticks it
    pressSave();
    EXPECT_FALSE(settle());
    layer().waitForStartAtLoginForTesting();
    EXPECT_EQ(data().command, std::optional<std::string>(THIS_COPY_COMMAND));

    openAndRead();
    pressSave(); // nothing changed
    layer().waitForStartAtLoginForTesting();
    EXPECT_EQ(data().writes, 1);
    EXPECT_EQ(data().removes, 0);

    openAndRead();
    pressInBody(SettingsDialog::START_AT_LOGIN_LABEL); // unticks it
    pressSave();
    layer().waitForStartAtLoginForTesting();
    EXPECT_EQ(data().command, std::nullopt);
    EXPECT_EQ(data().removes, 1);

    // Nothing of it is kept in config.toml where the platform doesn't write a missing entry back (#3276).
    UserConfig::get().flushPendingSave();
    std::ifstream file(m_ConfigPath);
    const std::string text((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    EXPECT_FALSE(text.contains("sign in"));
    EXPECT_FALSE(text.contains("--minimized"));
}

// Cancel, or a box put back before Save, leaves the entry as it is.
TEST_F(SettingsLayerStartAtLoginTest, CancelLeavesTheEntry)
{
    openAndRead();
    pressInBody(SettingsDialog::START_AT_LOGIN_LABEL);
    EXPECT_FALSE(closeDialog());
    layer().waitForStartAtLoginForTesting();
    EXPECT_EQ(data().writes, 0);

    openAndRead();
    pressInBody(SettingsDialog::START_AT_LOGIN_LABEL);
    pressInBody(SettingsDialog::START_AT_LOGIN_LABEL);
    pressSave();
    layer().waitForStartAtLoginForTesting();
    EXPECT_EQ(data().writes, 0);
    EXPECT_EQ(data().removes, 0);
}

// An entry for another copy (a zip copy that moved) reads as ticked and offers Repair, which rewrites it
// for this copy at once, with the dialog open; the box follows the new status.
TEST_F(SettingsLayerStartAtLoginTest, RepairPointsAnotherCopysEntryAtThisOne)
{
    m_Entry->with([](TestSupport::FakeStartAtLogin::Data& d) { d.command = R"("E:\Moved\TaskSmack.exe" --minimized)"; });
    openAndRead();
    pressInBody(SettingsDialog::REPAIR_START_AT_LOGIN_LABEL);
    layer().waitForStartAtLoginForTesting();
    EXPECT_EQ(data().command, std::optional<std::string>(THIS_COPY_COMMAND));
    EXPECT_TRUE(settle()) << "the dialog stays open";
    pressSave(); // the box is ticked, as the entry is: nothing more to do
    layer().waitForStartAtLoginForTesting();
    EXPECT_EQ(data().writes, 1);
}

// A failing read leaves the box disabled, so Save can't change an entry it couldn't read.
TEST_F(SettingsLayerStartAtLoginTest, AFailedReadChangesNothing)
{
    m_Entry->with([](TestSupport::FakeStartAtLogin::Data& d) { d.readError = "Access is denied."; });
    openAndRead();
    pressInBody(SettingsDialog::START_AT_LOGIN_LABEL);
    pressSave();
    layer().waitForStartAtLoginForTesting();
    EXPECT_EQ(data().writes, 0);
    EXPECT_EQ(data().removes, 0);
}

// #3276: where an install can remove the entry (a fake that restores as Windows' Run value does, never the
// registry), config.toml remembers that it was turned on, and the startup check writes it back.
class SettingsLayerRememberedStartAtLoginTest : public SettingsLayerRenderTest
{
  protected:
    static constexpr const char* THIS_COPY_COMMAND = R"("C:\Program Files\TaskSmack\TaskSmack.exe" --minimized)";

    void SetUp() override
    {
        SettingsLayerRenderTest::SetUp();
        layer().setStartAtLoginEntry(m_Entry);
    }

    /// The layer's onAttach(), as main.cpp's pushLayer() runs it, and the startup check's result taken in.
    void attach()
    {
        layer().onAttach();
        layer().waitForStartAtLoginForTesting();
    }

    [[nodiscard]] TestSupport::FakeStartAtLogin::Data data()
    {
        return m_Entry->with([](const TestSupport::FakeStartAtLogin::Data& d) { return d; });
    }

    [[nodiscard]] std::string savedFile()
    {
        UserConfig::get().flushPendingSave();
        std::ifstream file(m_ConfigPath);
        return {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
    }

    std::shared_ptr<TestSupport::FakeStartAtLogin> m_Entry = std::make_shared<TestSupport::FakeStartAtLogin>(true);
};

// An upgrade to another folder (or from a build whose uninstaller removed it): turned on, last seen by another
// build, and gone. The startup check writes it back for this copy, and notes this build saw it.
TEST_F(SettingsLayerRememberedStartAtLoginTest, StartupWritesBackWhatAnInstallRemoved)
{
    UserConfig::get().settings().startAtSignIn = StartAtSignIn{.seenBy = "0.0.1+older"};
    attach();
    EXPECT_EQ(data().command, std::optional<std::string>(THIS_COPY_COMMAND));
    EXPECT_EQ(layer().dialogState().startAtLoginStatus.state, Domain::StartAtLogin::State::On);
    EXPECT_EQ(UserConfig::get().settings().startAtSignIn, std::optional(StartAtSignIn{.seenBy = buildIdentity()}));
    EXPECT_TRUE(savedFile().contains("start_at_sign_in_seen_by = '" + buildIdentity() + "'"));
}

// An entry that is on, from before this was remembered, is noted as on.
TEST_F(SettingsLayerRememberedStartAtLoginTest, StartupNotesAnEntryThatIsOn)
{
    m_Entry->with([](TestSupport::FakeStartAtLogin::Data& d) { d.command = THIS_COPY_COMMAND; });
    attach();
    EXPECT_EQ(data().writes, 0);
    EXPECT_TRUE(UserConfig::get().settings().startAtSignIn.has_value());
    EXPECT_TRUE(savedFile().contains("start_at_sign_in = true"));
}

// Deleted by hand while this build ran it (the user guide's reg delete): it stays off, and is forgotten.
TEST_F(SettingsLayerRememberedStartAtLoginTest, StartupLeavesOffWhatWasRemovedByHand)
{
    UserConfig::get().settings().startAtSignIn = StartAtSignIn{.seenBy = buildIdentity()};
    attach();
    EXPECT_EQ(data().writes, 0);
    EXPECT_EQ(data().command, std::nullopt);
    EXPECT_FALSE(UserConfig::get().settings().startAtSignIn.has_value());
}

// Never turned on: the startup check only reads, and nothing is written to config.toml.
TEST_F(SettingsLayerRememberedStartAtLoginTest, StartupLeavesAnEntryNeverTurnedOnAlone)
{
    attach();
    EXPECT_EQ(data().reads, 1);
    EXPECT_EQ(data().writes, 0);
    EXPECT_FALSE(UserConfig::get().settings().startAtSignIn.has_value());
    EXPECT_FALSE(savedFile().contains("start_at_sign_in ="));
}

// Settings turning it on and off is remembered too: on, seen by this build; off, forgotten.
TEST_F(SettingsLayerRememberedStartAtLoginTest, TurningItOnAndOffInSettingsIsRemembered)
{
    attach();
    ASSERT_TRUE(openDialog());
    layer().waitForStartAtLoginForTesting();
    static_cast<void>(settle());
    pressInBody(SettingsDialog::START_AT_LOGIN_LABEL); // ticks it
    pressSave();
    layer().waitForStartAtLoginForTesting();
    EXPECT_EQ(data().command, std::optional<std::string>(THIS_COPY_COMMAND));
    EXPECT_EQ(UserConfig::get().settings().startAtSignIn, std::optional(StartAtSignIn{.seenBy = buildIdentity()}));

    ASSERT_TRUE(openDialog());
    layer().waitForStartAtLoginForTesting();
    static_cast<void>(settle());
    pressInBody(SettingsDialog::START_AT_LOGIN_LABEL); // unticks it
    pressSave();
    layer().waitForStartAtLoginForTesting();
    EXPECT_EQ(data().command, std::nullopt);
    EXPECT_FALSE(UserConfig::get().settings().startAtSignIn.has_value());
    EXPECT_FALSE(savedFile().contains("start_at_sign_in ="));
}

// #3671: a TaskSmack elevated as another account (an over-the-shoulder approval) leaves the entry alone: the startup
// check neither takes the mark nor writes anything back, what the user chose stays in config.toml, and the box is
// disabled, with the line saying why, so Save changes nothing either.
TEST_F(SettingsLayerRememberedStartAtLoginTest, AnotherAccountsTaskSmackLeavesTheEntryAlone)
{
    layer().setStartAtLoginEntry(m_Entry, SessionAccountCheck::known({.otherAccount = true, .account = "admin"}));
    auto& settings = UserConfig::get().settings();
    settings.startAtSignIn = StartAtSignIn{.seenBy = "0.0.1+older"}; // would be written back for the user's own copy
    m_Entry->with([](TestSupport::FakeStartAtLogin::Data& d) { d.uninstallMark = true; });
    attach();
    EXPECT_EQ(data().reads, 0);
    EXPECT_EQ(data().writes, 0);
    EXPECT_EQ(data().markTakes, 0);
    EXPECT_TRUE(data().uninstallMark) << "the mark is the user's own TaskSmack's to take";
    EXPECT_EQ(settings.startAtSignIn, std::optional(StartAtSignIn{.seenBy = "0.0.1+older"}));

    ASSERT_TRUE(openDialog());
    layer().waitForStartAtLoginForTesting();
    static_cast<void>(settle());
    const Domain::StartAtLogin::Status& status = layer().dialogState().startAtLoginStatus;
    EXPECT_EQ(status.state, Domain::StartAtLogin::State::OtherAccount);
    EXPECT_TRUE(Domain::StartAtLogin::statusLine(status, false).contains("runs as admin, not as you"));
    pressInBody(SettingsDialog::START_AT_LOGIN_LABEL); // disabled: nothing ticks
    pressSave();
    layer().waitForStartAtLoginForTesting();
    EXPECT_EQ(data().writes, 0);
    EXPECT_EQ(data().removes, 0);
    EXPECT_TRUE(settings.startAtSignIn.has_value());
}

// #3276: uninstalled, then installed again. The uninstaller's mark makes the startup check forget both
// remembered settings instead of writing the Run value back; nothing else in config.toml changes.
TEST_F(SettingsLayerRememberedStartAtLoginTest, AfterAnUninstallAReinstallTurnsNothingBackOn)
{
    auto& settings = UserConfig::get().settings();
    settings.startAtSignIn = StartAtSignIn{.seenBy = "0.0.1+older"};
    settings.replaceTaskManager = true;
    settings.showProcessIcons = false; // something else the user set, which stays
    m_Entry->with([](TestSupport::FakeStartAtLogin::Data& d) { d.uninstallMark = true; });
    attach();
    EXPECT_EQ(data().writes, 0);
    EXPECT_EQ(data().command, std::nullopt);
    EXPECT_FALSE(settings.startAtSignIn.has_value());
    EXPECT_FALSE(settings.replaceTaskManager);
    EXPECT_FALSE(settings.showProcessIcons);
    const std::string file = savedFile();
    EXPECT_FALSE(file.contains("start_at_sign_in =")) << file;
    EXPECT_FALSE(file.contains("replace_task_manager =")) << file;
}

// The same, as an upgrade: no mark, so the Run value an upgrade into another folder removed is written back.
TEST_F(SettingsLayerRememberedStartAtLoginTest, AnUpgradeStillWritesItBack)
{
    UserConfig::get().settings().startAtSignIn = StartAtSignIn{.seenBy = "0.0.1+older"};
    UserConfig::get().settings().replaceTaskManager = true;
    attach();
    EXPECT_EQ(data().command, std::optional<std::string>(THIS_COPY_COMMAND));
    EXPECT_TRUE(UserConfig::get().settings().replaceTaskManager) << "the Task Manager notice asks about that one";
}

// A minimized start draws nothing (#3276): a startup check that finishes after the last frame is still taken
// in, by onHiddenUpdate(), so what config.toml remembers is written.
TEST_F(SettingsLayerRememberedStartAtLoginTest, AHiddenWindowStillTakesTheStartupCheckIn)
{
    m_Entry->with([](TestSupport::FakeStartAtLogin::Data& d) { d.command = THIS_COPY_COMMAND; });
    std::promise<void> release;
    m_Entry->with([future = release.get_future().share()](TestSupport::FakeStartAtLogin::Data& d) { d.hold = future; });
    layer().onAttach();
    static_cast<void>(runFrame()); // the last frame before the window is hidden: still reading
    EXPECT_FALSE(UserConfig::get().settings().startAtSignIn.has_value());
    release.set_value();
    // Hidden from here on: no frame renders, only onHiddenUpdate() runs, as Application's hidden loop does.
    for (int wake = 0; wake < 200 && !UserConfig::get().settings().startAtSignIn.has_value(); ++wake)
    {
        layer().onHiddenUpdate();
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    EXPECT_EQ(UserConfig::get().settings().startAtSignIn, std::optional(StartAtSignIn{.seenBy = buildIdentity()}));
}

// The Task Manager controller hears the startup check's word on an uninstall (#3276): its restore notice
// waits for it, and after an uninstall what it remembered is forgotten.
TEST_F(SettingsLayerRememberedStartAtLoginTest, TheTaskManagerControllerWaitsForTheUninstallCheck)
{
    UserConfig::get().settings().replaceTaskManager = true;
    m_Entry->with([](TestSupport::FakeStartAtLogin::Data& d) { d.uninstallMark = true; });
    std::promise<void> release;
    m_Entry->with([future = release.get_future().share()](TestSupport::FakeStartAtLogin::Data& d) { d.hold = future; });
    layer().onAttach(); // main.cpp pushes the layer, then hands it the controller
    const auto fake = std::make_shared<Mocks::FakeTaskManagerReplacement>();
    const auto controller = std::make_shared<TaskManagerReplacementController>(fake);
    controller->rememberIntent(true, [](bool intended) { UserConfig::get().settings().replaceTaskManager = intended; });
    layer().setTaskManagerReplacement(controller);
    EXPECT_FALSE(controller->view().intentChecked) << "the check still runs";
    release.set_value();
    layer().waitForStartAtLoginForTesting();
    EXPECT_TRUE(controller->view().intentChecked);
    EXPECT_FALSE(controller->view().intended);
    EXPECT_FALSE(UserConfig::get().settings().replaceTaskManager);

    // A controller handed over after the check answered hears it at once.
    const auto late = std::make_shared<TaskManagerReplacementController>(fake);
    late->rememberIntent(true, {});
    layer().setTaskManagerReplacement(late);
    EXPECT_TRUE(late->view().intentChecked);
    EXPECT_FALSE(late->view().intended);
}

// #5136: a startup check that couldn't tell in time whose TaskSmack this is says nothing about an uninstall: the
// controller still waits, and hears the real answer once there is one.
TEST_F(SettingsLayerRememberedStartAtLoginTest, TheTaskManagerControllerWaitsWhileTheAccountIsUnknown)
{
    UserConfig::get().settings().replaceTaskManager = true;
    m_Entry->with([](TestSupport::FakeStartAtLogin::Data& d) { d.uninstallMark = true; });
    std::promise<void> release;
    const auto account = std::make_shared<SessionAccountCheck>(
        [released = release.get_future().share()]
        {
            released.wait();
            return Platform::SessionAccount{};
        },
        std::chrono::milliseconds{20});
    layer().setStartAtLoginEntry(m_Entry, account);
    layer().onAttach();
    const auto controller = std::make_shared<TaskManagerReplacementController>(std::make_shared<Mocks::FakeTaskManagerReplacement>());
    controller->rememberIntent(true, [](bool intended) { UserConfig::get().settings().replaceTaskManager = intended; });
    layer().setTaskManagerReplacement(controller);
    layer().waitForStartAtLoginForTesting();
    EXPECT_FALSE(controller->view().intentChecked) << "refused, so not an answer";
    EXPECT_TRUE(UserConfig::get().settings().replaceTaskManager);

    release.set_value();
    while (!account->result().has_value())
    {
        std::this_thread::yield();
    }
    layer().waitForStartAtLoginForTesting();
    EXPECT_TRUE(controller->view().intentChecked);
    EXPECT_FALSE(UserConfig::get().settings().replaceTaskManager) << "the uninstall is taken in now";
}

// Where the platform doesn't write it back (Linux), there is no startup check and nothing is remembered.
TEST_F(SettingsLayerStartAtLoginTest, APlatformThatDoesntRestoreHasNoStartupCheck)
{
    UserConfig::get().settings().startAtSignIn = StartAtSignIn{};
    layer().onAttach();
    layer().waitForStartAtLoginForTesting();
    EXPECT_EQ(data().reads, 0);
    EXPECT_EQ(data().writes, 0);
}

} // namespace
} // namespace App
