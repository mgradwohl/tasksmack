/// @file test_ShellLayerRender.cpp
/// @brief The shell's frame, headless with a fake host (#1547): the main window, its tab bar and the
/// status bar drawn over the (unattached) panels; the main window below the custom title bar only when
/// there is one; F1, F2, F3 and F10 raising Help, Settings, Alerts and a close request; the Alerts dialog's Save and
/// Cancel (#5170); the status bar's Settings
/// button with native decorations; and the window's minimum size handed to the host from the panels'
/// measurements.

#include "App/AlertsDialog.h"
#include "App/BackgroundOpen.h"
#include "App/MainTabId.h"
#include "App/PanelPlatformTypes.h"
#include "App/Panels/ProcessDetailsPanel.h"
#include "App/Panels/ProcessesPanel.h"
#include "App/PlatformOpen.h"
#include "App/SelectOverride.h"
#include "App/ShellHost.h"
#include "App/ShellLayer.h"
#include "App/ShellPanels.h"
#include "App/StatusBarView.h"
#include "App/UserConfig.h"
#include "App/WindowOverride.h"
#include "App/WithheldOpenNotice.h"
#include "Core/ApplicationEvents.h"
#include "Core/Event.h"
#include "Core/WindowGeometry.h"
#include "Domain/AlertMonitor.h"
#include "Domain/ProcessSnapshot.h"
#include "Mocks/FakeClipboard.h"
#include "Mocks/MockProbes.h"
#include "Platform/IDesktopNotifier.h"
#include "Platform/IHttpsClient.h"

#include <SDL3/SDL_events.h>
#include <SDL3/SDL_video.h>
#include <gtest/gtest.h>
#include <imgui.h>
#include <imgui_internal.h> // FindWindowByName(), ImHashStr(), ActivateItemByID()
#include <implot.h>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <memory>
#include <optional>
#include <random>
#include <stop_token>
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

constexpr float SHELL_DISPLAY_WIDTH = 1280.0F;
constexpr float SHELL_DISPLAY_HEIGHT = 800.0F;
constexpr float TITLE_BAR_HEIGHT = 32.0F;

/// What the shell asked of its host, for the test to read.
struct HostLog
{
    std::vector<Core::EventType> events;
    int closeRequests = 0;
    std::string title; ///< The last setWindowTitle() (#2728)
    std::vector<std::pair<int, int>> minimumSizes;
    std::vector<Core::WindowGeometry::MinimumSizeChange> minimumSizeChanges;
    WindowOverride::CapturedWindow window;               // what captureWindow() reports
    std::vector<std::string> windowCalls;                ///< "capture" and "hide", in the order onDetach() made them (#4590)
    std::optional<Core::UpdateButtonState> updateButton; ///< The title bar's button, as the last UpdateCheckStatusEvent carried it
    bool inputFocus = false;                             ///< What windowHasInputFocus() says (#5240)
};

class FakeShellHost final : public IShellHost
{
  public:
    FakeShellHost(HostLog& log, bool borderless) : m_Log(log), m_Borderless(borderless)
    {}

    void raiseEvent(Core::Event& event) override
    {
        m_Log.events.push_back(event.getEventType());
        if (const auto* status = dynamic_cast<const Core::UpdateCheckStatusEvent*>(&event); status != nullptr)
        {
            m_Log.updateButton = status->button();
        }
    }
    [[nodiscard]] double lastFrameIntervalSeconds() const override
    {
        return 1.0 / 60.0;
    }
    [[nodiscard]] bool isBorderless() const override
    {
        return m_Borderless;
    }
    [[nodiscard]] float titleBarHeight() const override
    {
        return TITLE_BAR_HEIGHT;
    }
    void requestClose() override
    {
        ++m_Log.closeRequests;
    }
    void setWindowTitle(const std::string& title) override
    {
        m_Log.title = title;
    }
    [[nodiscard]] SDL_DisplayID displayId() const override
    {
        return 1;
    }
    [[nodiscard]] std::optional<std::pair<int, int>> usableDisplaySize() const override
    {
        return std::pair{3840, 2160};
    }
    [[nodiscard]] bool hasWindow() const override
    {
        return true;
    }
    [[nodiscard]] bool windowHasInputFocus() const override
    {
        return m_Log.inputFocus;
    }
    void setMinimumWindowSize(int width, int height, Core::WindowGeometry::MinimumSizeChange change) override
    {
        m_Log.minimumSizes.emplace_back(width, height);
        m_Log.minimumSizeChanges.push_back(change);
    }
    [[nodiscard]] WindowOverride::CapturedWindow captureWindow() const override
    {
        m_Log.windowCalls.emplace_back("capture");
        return m_Log.window;
    }
    void hideWindowForExit() override
    {
        m_Log.windowCalls.emplace_back("hide");
    }

  private:
    HostLog& m_Log;
    bool m_Borderless;
};

class ShellLayerRenderTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        m_Context = ImGui::CreateContext();
        m_PlotContext = ImPlot::CreateContext();
        ImGuiIO& io = ImGui::GetIO();
        io.IniFilename = nullptr;
        io.LogFilename = nullptr;
        io.DisplaySize = ImVec2(SHELL_DISPLAY_WIDTH, SHELL_DISPLAY_HEIGHT);
        io.DeltaTime = 1.0F / 60.0F;
        io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard; // as UILayer runs it
        io.BackendFlags |= ImGuiBackendFlags_RendererHasTextures;
        io.Fonts->AddFontDefault();
    }

    void TearDown() override
    {
        m_Shell.reset(); // before the contexts its panels drew into
        ImPlot::DestroyContext(m_PlotContext);
        ImGui::DestroyContext(m_Context);
    }

    void makeShell(bool borderless)
    {
        m_Shell = std::make_unique<ShellLayer>(std::make_unique<FakeShellHost>(m_Log, borderless));
    }

    /// One frame of the shell, as UILayer's NewFrame()/Render() bracket it.
    void frame()
    {
        ImGui::NewFrame();
        m_Shell->onRender();
        ImGui::Render();
    }

    /// Presses and releases @p key over two frames.
    void pressKey(ImGuiKey key)
    {
        ImGuiIO& io = ImGui::GetIO();
        io.AddKeyEvent(key, true);
        frame();
        io.AddKeyEvent(key, false);
        frame();
    }

    [[nodiscard]] int count(Core::EventType type) const
    {
        int n = 0;
        for (const Core::EventType raised : m_Log.events)
        {
            n += raised == type ? 1 : 0;
        }
        return n;
    }

    HostLog m_Log;
    std::unique_ptr<ShellLayer> m_Shell;

  private:
    ImGuiContext* m_Context = nullptr;
    ImPlotContext* m_PlotContext = nullptr;
};

TEST_F(ShellLayerRenderTest, DrawsTheMainWindowTheTabBarAndTheStatusBar)
{
    makeShell(false);
    frame();
    frame();

    const ImGuiWindow* main = ImGui::FindWindowByName("##MainWindow");
    ASSERT_NE(main, nullptr);
    EXPECT_TRUE(main->WasActive);
    const ImGuiWindow* status = ImGui::FindWindowByName("##StatusBar");
    ASSERT_NE(status, nullptr);
    EXPECT_TRUE(status->WasActive);
    // The main window and the status bar share the display between them, without overlapping.
    EXPECT_FLOAT_EQ(main->Pos.y, 0.0F);
    EXPECT_LE(main->Pos.y + main->Size.y, status->Pos.y + 0.5F);
    EXPECT_GT(main->Size.y, SHELL_DISPLAY_HEIGHT / 2.0F);
}

TEST_F(ShellLayerRenderTest, TheMainWindowStartsBelowTheCustomTitleBar)
{
    makeShell(true);
    frame();
    frame();

    const ImGuiWindow* main = ImGui::FindWindowByName("##MainWindow");
    ASSERT_NE(main, nullptr);
    EXPECT_FLOAT_EQ(main->Pos.y, TITLE_BAR_HEIGHT);
}

TEST_F(ShellLayerRenderTest, TheGlobalFunctionKeysRaiseHelpSettingsAlertsAndAClose)
{
    makeShell(false);
    frame();

    pressKey(ImGuiKey_F1);
    EXPECT_EQ(count(Core::EventType::OpenHelp), 1);
    pressKey(ImGuiKey_F2);
    EXPECT_EQ(count(Core::EventType::OpenSettings), 1);
    pressKey(ImGuiKey_F3); // #5170
    EXPECT_EQ(count(Core::EventType::OpenAlerts), 1);
    EXPECT_EQ(m_Log.closeRequests, 0);
    pressKey(ImGuiKey_F10);
    EXPECT_EQ(m_Log.closeRequests, 1); // a request, vetoable, not a close
}

TEST_F(ShellLayerRenderTest, TheStatusBarsSettingsButtonRaisesOpenSettingsWithNativeDecorations)
{
    makeShell(false);
    frame();

    const ImGuiWindow* status = ImGui::FindWindowByName("##StatusBar");
    ASSERT_NE(status, nullptr);
    ImGui::ActivateItemByID(ImHashStr(StatusBarView::SETTINGS_LABEL, 0, status->ID));
    frame();
    frame();
    EXPECT_EQ(count(Core::EventType::OpenSettings), 1);
}

// #5170: with native decorations the status bar's Alerts button raises OpenAlerts, as F3 and the title bar's button do,
// whether or not any alert has started.
TEST_F(ShellLayerRenderTest, TheStatusBarsAlertsButtonRaisesOpenAlertsWithNativeDecorations)
{
    makeShell(false);
    frame();

    const ImGuiWindow* status = ImGui::FindWindowByName("##StatusBar");
    ASSERT_NE(status, nullptr);
    ImGui::ActivateItemByID(ImHashStr(StatusBarView::ALERTS_LABEL, 0, status->ID));
    frame();
    frame();
    EXPECT_EQ(count(Core::EventType::OpenAlerts), 1);
}

// #3221: the status bar's Help button raises Help, as F1 does.
TEST_F(ShellLayerRenderTest, TheStatusBarsHelpButtonRaisesOpenHelp)
{
    makeShell(false);
    frame();

    const ImGuiWindow* status = ImGui::FindWindowByName("##StatusBar");
    ASSERT_NE(status, nullptr);
    ImGui::ActivateItemByID(ImHashStr(StatusBarView::HELP_LABEL, 0, status->ID));
    frame();
    frame();
    EXPECT_EQ(count(Core::EventType::OpenHelp), 1);
}

// #3221: F6 to F9 on the Processes tab and F9 on Process Details go to the panel showing it, and
// nothing else is raised: each opens that panel's own menu or confirm, never acts at once. The panels
// here aren't attached, so each request is dropped at the frame's end.
TEST_F(ShellLayerRenderTest, TheTabShortcutsGoToThePanelShowingThem)
{
    makeShell(false);
    frame();
    for (const ImGuiKey key : {ImGuiKey_F6, ImGuiKey_F7, ImGuiKey_F8, ImGuiKey_F9})
    {
        pressKey(key);
    }
    ASSERT_TRUE(m_Shell->requestMainTab("ProcessDetails"));
    frame();
    frame();
    pressKey(ImGuiKey_F9);
    EXPECT_EQ(count(Core::EventType::OpenHelp), 0);
    EXPECT_EQ(count(Core::EventType::OpenSettings), 0);
    EXPECT_EQ(count(Core::EventType::OpenAlerts), 0);
    EXPECT_EQ(m_Log.closeRequests, 0);
}

// #3221: a tab no name matches isn't requested. The selection, machine tab and section requests a demo script
// makes (#2827) are handed to their panels (its Process Details tab travels in a ShowProcessDetailsEvent, #4603), unattached here, and the
// frames after draw with them pending; none of them is the startup selection the screenshot hook waits for.
TEST_F(ShellLayerRenderTest, RequestsForATabSelectionOrSectionReachTheirPanels)
{
    makeShell(false);
    frame();
    EXPECT_FALSE(m_Shell->requestMainTab("No Such Tab"));
    m_Shell->requestSelection(SelectOverride::Target{.pid = 4242, .name = {}});
    m_Shell->requestMachineTab(SelectOverride::MachineTab::Cores);
    m_Shell->requestDetailsSection(SelectOverride::DetailsSection::Modules);
    frame();
    frame();
    EXPECT_FALSE(m_Shell->startupSelectionPending()) << "the demo's requests aren't the startup selection the screenshot waits for";
}

// #3717: the tabs take their panels by position in ShellPanels::inTabOrder(), so each tab's id must still
// name the panel it shows; a reordered inTabOrder() would put a panel under another tab's name.
TEST_F(ShellLayerRenderTest, EachTabShowsThePanelItIsNamedFor)
{
    makeShell(false);
    const std::vector<std::pair<MainTab, std::string>> expected{
        {MainTab::SystemOverview, "System"},
        {MainTab::Processes, "Processes"},
        {MainTab::ProcessDetails, "Process Details"},
        {MainTab::Services, "Services"},
        {MainTab::Startup, "Startup"},
        {MainTab::Connections, "Connections"},
        {MainTab::SystemInfo, "System Information"},
    };
    EXPECT_EQ(m_Shell->tabPanelsForTesting(), expected);
}

TEST_F(ShellLayerRenderTest, TheWindowsMinimumSizeFollowsThePanelsMeasurements)
{
    makeShell(false);
    frame();
    frame();

    // No title bar to hand it to: the shell sets it on the window itself, once the panels have
    // measured their content, and not again while that is unchanged.
    ASSERT_FALSE(m_Log.minimumSizes.empty());
    const auto [width, height] = m_Log.minimumSizes.back();
    EXPECT_GT(width, 0);
    EXPECT_GT(height, 0);
    EXPECT_LE(width, 3840);
    EXPECT_LE(height, 2160);
    const std::size_t applied = m_Log.minimumSizes.size();
    frame();
    EXPECT_EQ(m_Log.minimumSizes.size(), applied);

    // At startup there is no size of the user's to keep: the first minimum may grow the window (#1945).
    ASSERT_FALSE(m_Log.minimumSizeChanges.empty());
    EXPECT_EQ(m_Log.minimumSizeChanges.front(), Core::WindowGeometry::MinimumSizeChange::AllowGrow);
}

/// onDetach() against a config file of the test's own: UserConfig is redirected to a fresh temporary
/// directory, never the user's config.toml.
class ShellLayerDetachTest : public ShellLayerRenderTest
{
  protected:
    void SetUp() override
    {
        ShellLayerRenderTest::SetUp();
        m_OriginalPath = UserConfig::get().configPath();
        m_Settings = UserConfig::get().settings();
        std::error_code ec;
        const std::filesystem::path base = std::filesystem::temp_directory_path(ec);
        ASSERT_FALSE(ec);
        std::random_device random;
        for (int attempt = 0; attempt < 100 && m_TempDir.empty(); ++attempt)
        {
            std::filesystem::path candidate = base / ("tasksmack_shell_detach_" + std::to_string(random()));
            if (std::filesystem::create_directory(candidate, ec) && !ec)
            {
                m_TempDir = std::move(candidate);
            }
        }
        ASSERT_FALSE(m_TempDir.empty());
        m_ConfigPath = m_TempDir / "config.toml";
        UserConfig::get().resetConfigPathForTesting(m_ConfigPath);
        ASSERT_EQ(UserConfig::get().configPath(), m_ConfigPath);
    }

    void TearDown() override
    {
        UserConfig::get().resetConfigPathForTesting(m_OriginalPath);
        UserConfig::get().settings() = m_Settings;
        std::error_code ec;
        std::filesystem::remove_all(m_TempDir, ec);
        ShellLayerRenderTest::TearDown();
    }

    std::filesystem::path m_ConfigPath;

  private:
    std::filesystem::path m_OriginalPath;
    std::filesystem::path m_TempDir;
    UserSettings m_Settings;
};

TEST_F(ShellLayerDetachTest, SavesTheWindowsNormalGeometryFromTheHost)
{
    // Maximized: what Restore returns to is saved, with the scale it was measured at (#1121, #1168).
    m_Log.window = {
        .normal = Core::WindowGeometry::Rect{.x = 120, .y = 80, .width = 1111, .height = 777},
        .normalScale = 1.5F,
        .canPosition = true,
        .maximized = true,
    };
    makeShell(false);
    frame();
    m_Shell->onDetach();

    const UserSettings& settings = UserConfig::get().settings();
    EXPECT_EQ(settings.windowWidth, 1111);
    EXPECT_EQ(settings.windowHeight, 777);
    EXPECT_EQ(settings.windowPosition, std::optional(App::WindowPosition{.x = 120, .y = 80}));
    EXPECT_EQ(settings.windowScale, std::optional<float>{1.5F});
    EXPECT_TRUE(settings.windowMaximized);

    // And written out: a fresh load reads the same back.
    ASSERT_TRUE(std::filesystem::exists(m_ConfigPath));
    UserConfig::get().settings() = UserSettings{};
    UserConfig::get().load();
    EXPECT_EQ(UserConfig::get().settings().windowWidth, 1111);
    EXPECT_EQ(UserConfig::get().settings().windowHeight, 777);
    EXPECT_TRUE(UserConfig::get().settings().windowMaximized);
}

// #4590: the window is hidden on exit once its geometry is read, and before the panels stop, which joins their
// workers: closing with X no longer leaves a window on screen that Windows marks Not Responding.
TEST_F(ShellLayerDetachTest, TheWindowIsHiddenAfterItsGeometryIsReadAndBeforeThePanelsStop)
{
    m_Log.window = {
        .normal = Core::WindowGeometry::Rect{.x = 10, .y = 20, .width = 1000, .height = 700},
        .normalScale = 1.0F,
        .canPosition = true,
        .maximized = false,
    };
    makeShell(false);
    frame();
    m_Log.windowCalls.clear();
    m_Shell->onDetach();

    EXPECT_EQ(m_Log.windowCalls, (std::vector<std::string>{"capture", "hide"})) << "read first, hidden once, after it";
    EXPECT_EQ(UserConfig::get().settings().windowWidth, 1000) << "the geometry read before the hide is the one saved";
}

// #4590: Application::detachAllLayers() raises AppExitingEvent before any layer detaches. The shell saves what it
// reads from the window and hides it then, passes the event on (unhandled, for the panels), and its onDetach()
// later neither reads the hidden window again nor hides it twice.
TEST_F(ShellLayerDetachTest, AppExitingHidesTheWindowOnceBeforeTheDetach)
{
    m_Log.window = {
        .normal = Core::WindowGeometry::Rect{.x = 5, .y = 6, .width = 1234, .height = 567},
        .normalScale = 1.0F,
        .canPosition = true,
        .maximized = false,
    };
    makeShell(false);
    frame();
    m_Log.windowCalls.clear();

    Core::AppExitingEvent exiting;
    m_Shell->onEvent(exiting);
    EXPECT_FALSE(exiting.isHandled()) << "every layer and panel hears it";
    EXPECT_EQ(m_Log.windowCalls, (std::vector<std::string>{"capture", "hide"}));

    m_Shell->onDetach();
    EXPECT_EQ(m_Log.windowCalls, (std::vector<std::string>{"capture", "hide"})) << "nothing read from or done to it again";
    EXPECT_EQ(UserConfig::get().settings().windowWidth, 1234) << "the geometry read at the event is the one saved";
}

// #4417: the labels the tab bar's minimum width is measured with every frame point into the tabs' labels and the
// Process Details tab's no-selection label, which each attach builds afresh. A second attach rebuilds them too, even
// with the hostname unchanged, so none points at the buffer the first attach's label had. (The label step alone: a
// whole onAttach() attaches every panel on the real platform.)
TEST_F(ShellLayerDetachTest, AReattachRebuildsTheTabBarsMinimumLabels)
{
    makeShell(false);
    const std::vector<std::pair<MainTab, std::string>> tabs = m_Shell->tabPanelsForTesting();
    const auto labelTexts = [this]
    {
        std::vector<std::string> texts;
        for (const char* label : m_Shell->tabBarMinimumLabelsForTesting())
        {
            texts.emplace_back(label);
        }
        return texts;
    };
    const auto expectLive = [this, &tabs]
    {
        const std::vector<const char*>& labels = m_Shell->tabBarMinimumLabelsForTesting();
        ASSERT_EQ(labels.size(), tabs.size());
        for (std::size_t i = 0; i < tabs.size(); ++i)
        {
            if (tabs[i].first == MainTab::ProcessDetails)
            {
                EXPECT_EQ(labels[i], m_Shell->detailsTabNoSelectionLabelForTesting().c_str())
                    << "the Process Details tab's minimum label doesn't point at its live no-selection label";
            }
        }
    };

    m_Shell->buildTabLabelsForTesting(); // the first attach's
    frame();
    expectLive();
    const std::vector<std::string> first = labelTexts();
    EXPECT_FALSE(m_Shell->detailsTabNoSelectionLabelForTesting().empty());

    m_Shell->onDetach();
    EXPECT_TRUE(m_Shell->tabBarMinimumLabelsForTesting().empty()) << "a detached shell keeps pointers into its labels";

    m_Shell->buildTabLabelsForTesting(); // the second attach's: the same hostname
    frame();
    expectLive();
    EXPECT_EQ(labelTexts(), first);
}

TEST_F(ShellLayerDetachTest, AnUnknownNormalRectangleKeepsTheSavedSize)
{
    UserConfig::get().settings().windowWidth = 900;
    UserConfig::get().settings().windowHeight = 650;
    // Maximized by the compositor: no normal rectangle to save, so the loaded one stays.
    m_Log.window = {.normal = std::nullopt, .normalScale = 0.0F, .canPosition = false, .maximized = true};
    makeShell(false);
    m_Shell->onDetach();

    EXPECT_EQ(UserConfig::get().settings().windowWidth, 900);
    EXPECT_EQ(UserConfig::get().settings().windowHeight, 650);
    EXPECT_TRUE(UserConfig::get().settings().windowMaximized);
}

/// The update check's request answered here, never by the network (#3093): a newer release.
class NewerReleaseClient final : public Platform::IHttpsClient
{
  public:
    [[nodiscard]] std::expected<Platform::HttpsResponse, std::string> get(const Platform::HttpsRequest& /*request*/,
                                                                          const std::stop_token& /*stop*/) override
    {
        return Platform::HttpsResponse{
            .body = R"({"tag_name":"v99.0.0","html_url":"https://github.com/mgradwohl/tasksmack/releases/tag/v99.0.0"})",
            .status = 200,
        };
    }
};

/// One update and one frame of the shell, and the text the frame drew.
std::string updateAndCapture(ShellLayer& shell)
{
    shell.onUpdate(1.0F / 60.0F);
    ImGui::NewFrame();
    ImGui::Begin("##Capture", nullptr, ImGuiWindowFlags_NoSavedSettings);
    ImGui::LogToBuffer(); // logs what the shell's windows draw while this one is open, as the status bar's test does
    shell.onRender();
    std::string captured = GImGui->LogBuffer.c_str();
    ImGui::LogFinish();
    ImGui::End();
    ImGui::Render();
    return captured;
}

// #3093: with "Check for updates daily" on, the shell's first update starts the check, the status bar
// then offers the newer release, Settings is told what the check is doing, and the notice's X dismisses
// that version for good.
TEST_F(ShellLayerDetachTest, TheUpdateNoticeShowsAfterACheckAndCanBeDismissed)
{
    UserConfig::get().settings().updates.enabled = true;
    const auto now = std::chrono::system_clock::time_point(std::chrono::seconds(1'761'652'800));
    m_Shell = std::make_unique<ShellLayer>(
        std::make_unique<FakeShellHost>(m_Log, false), std::make_shared<NewerReleaseClient>(), [now] { return now; });

    EXPECT_FALSE(updateAndCapture(*m_Shell).contains("is available"));
    EXPECT_GE(count(Core::EventType::UpdateCheckStatus), 1); // offered, and checking
    m_Shell->updateCheckerForTesting().waitForCheck();
    static_cast<void>(updateAndCapture(*m_Shell));
    const std::string text = updateAndCapture(*m_Shell);
    EXPECT_TRUE(text.contains("TaskSmack v99.0.0 is available")) << text;
    EXPECT_EQ(UserConfig::get().settings().updates.latestVersion, "99.0.0");
    EXPECT_GE(count(Core::EventType::UpdateCheckStatus), 2); // and done
    // The title bar's update button (#3373) is lit with the same version, and the title bar hears it in the event
    // (#4603): no other path reaches it.
    EXPECT_TRUE(m_Shell->updateButtonForTesting().active);
    EXPECT_EQ(m_Shell->updateButtonForTesting().tooltip, "TaskSmack v99.0.0 is available");
    ASSERT_TRUE(m_Log.updateButton.has_value());
    if (m_Log.updateButton.has_value())
    {
        EXPECT_EQ(*m_Log.updateButton, m_Shell->updateButtonForTesting());
    }

    const ImGuiWindow* status = ImGui::FindWindowByName("##StatusBar");
    ASSERT_NE(status, nullptr);
    ImGui::ActivateItemByID(ImHashStr(StatusBarView::DISMISS_UPDATE_LABEL, 0, status->ID));
    static_cast<void>(updateAndCapture(*m_Shell));
    static_cast<void>(updateAndCapture(*m_Shell));
    EXPECT_EQ(UserConfig::get().settings().updates.dismissedVersion, "99.0.0");
    EXPECT_FALSE(updateAndCapture(*m_Shell).contains("is available"));
    EXPECT_TRUE(m_Shell->updateButtonForTesting().active); // the notice is dismissed, not the news

    // Check now, from Settings: the next update starts another check.
    Core::CheckForUpdatesEvent checkNow;
    m_Shell->onEvent(checkNow);
    EXPECT_TRUE(m_Shell->updateCheckerForTesting().checking());
    static_cast<void>(updateAndCapture(*m_Shell));
    m_Shell->updateCheckerForTesting().waitForCheck();
    static_cast<void>(updateAndCapture(*m_Shell));
    EXPECT_FALSE(m_Shell->updateCheckerForTesting().checking());
}

// #3917: an elevated TaskSmack's title-bar update button whose open Windows' shell couldn't make as the user. With the
// status bar's notice dismissed (the button stays lit), the withheld release page is still named, under the title bar,
// with the Copy every withheld open has, until Close.
TEST_F(ShellLayerDetachTest, AWithheldOpenFromTheTitleBarsUpdateButtonNamesTheLinkWithACopy)
{
    TestMocks::FakeClipboard clipboard; // never the machine's own clipboard (#1890)
    clipboard.install();
    UserConfig::get().settings().updates.enabled = true;
    const auto now = std::chrono::system_clock::time_point(std::chrono::seconds(1'761'652'800));
    m_Shell = std::make_unique<ShellLayer>(
        std::make_unique<FakeShellHost>(m_Log, true), std::make_shared<NewerReleaseClient>(), [now] { return now; });
    std::vector<std::string> opened;
    m_Shell->setUpdateLinkOpenerForTesting(
        [&opened](const std::string& target)
        {
            opened.push_back(target);
            return BackgroundOpen::Job([] { return PlatformOpen::OpenResult::Withheld; }); // no browser is started
        });
    static_cast<void>(updateAndCapture(*m_Shell));
    m_Shell->updateCheckerForTesting().waitForCheck();
    static_cast<void>(updateAndCapture(*m_Shell));
    static_cast<void>(updateAndCapture(*m_Shell));
    ASSERT_TRUE(m_Shell->updateButtonForTesting().active);

    const ImGuiWindow* status = ImGui::FindWindowByName("##StatusBar");
    ASSERT_NE(status, nullptr);
    ImGui::ActivateItemByID(ImHashStr(StatusBarView::DISMISS_UPDATE_LABEL, 0, status->ID));
    static_cast<void>(updateAndCapture(*m_Shell));
    static_cast<void>(updateAndCapture(*m_Shell));
    ASSERT_FALSE(updateAndCapture(*m_Shell).contains("is available")) << "the notice is dismissed";
    EXPECT_EQ(ImGui::FindWindowByName(ShellLayer::UPDATE_WITHHELD_WINDOW), nullptr) << "nothing withheld yet";

    Core::OpenUpdatePageEvent click; // as the title bar raises it
    m_Shell->onEvent(click);
    m_Shell->waitForUpdateLinkForTesting();
    const std::string url = "https://github.com/mgradwohl/tasksmack/releases/tag/v99.0.0";
    EXPECT_EQ(opened, (std::vector<std::string>{url}));
    const std::string text = updateAndCapture(*m_Shell);
    EXPECT_TRUE(text.contains("Not opened, so that it doesn't run as administrator")) << text;
    EXPECT_TRUE(text.contains("Open it yourself: " + url)) << text;
    const ImGuiWindow* notice = ImGui::FindWindowByName(ShellLayer::UPDATE_WITHHELD_WINDOW);
    ASSERT_NE(notice, nullptr);

    ImGui::ActivateItemByID(ImHashStr(WithheldOpenNotice::COPY_LABEL, 0, notice->ID));
    static_cast<void>(updateAndCapture(*m_Shell));
    static_cast<void>(updateAndCapture(*m_Shell));
    EXPECT_EQ(clipboard.text(), url);
    EXPECT_TRUE(updateAndCapture(*m_Shell).contains("Open it yourself")) << "Copy leaves the notice up";

    ImGui::ActivateItemByID(ImHashStr(ShellLayer::UPDATE_WITHHELD_CLOSE_LABEL, 0, notice->ID));
    static_cast<void>(updateAndCapture(*m_Shell));
    static_cast<void>(updateAndCapture(*m_Shell));
    EXPECT_FALSE(updateAndCapture(*m_Shell).contains("Open it yourself")) << "Close takes it down";
}

// #4382: the notice (a URL string and two version parses) is decided when the persisted fields it reads change, not
// every frame: a hundred frames with the same fields decide it no more often, and dismissing it decides it once more.
TEST_F(ShellLayerDetachTest, TheUpdateNoticeIsDecidedWhenItsFieldsChangeNotEveryFrame)
{
    UserConfig::get().settings().updates.enabled = true;
    const auto now = std::chrono::system_clock::time_point(std::chrono::seconds(1'761'652'800));
    m_Shell = std::make_unique<ShellLayer>(
        std::make_unique<FakeShellHost>(m_Log, false), std::make_shared<NewerReleaseClient>(), [now] { return now; });
    static_cast<void>(updateAndCapture(*m_Shell));
    m_Shell->updateCheckerForTesting().waitForCheck();
    static_cast<void>(updateAndCapture(*m_Shell));
    ASSERT_TRUE(updateAndCapture(*m_Shell).contains("TaskSmack v99.0.0 is available"));
    const std::size_t builds = m_Shell->updateNoticeBuildsForTesting();
    EXPECT_GT(builds, 0U);
    std::string text;
    for (int frame = 0; frame < 100; ++frame)
    {
        text = updateAndCapture(*m_Shell);
    }
    EXPECT_TRUE(text.contains("TaskSmack v99.0.0 is available")) << text;
    EXPECT_EQ(m_Shell->updateNoticeBuildsForTesting(), builds) << "a hundred frames, the same fields";

    UserConfig::get().settings().updates.dismissedVersion = "99.0.0"; // as the notice's X does
    EXPECT_FALSE(updateAndCapture(*m_Shell).contains("is available"));
    EXPECT_EQ(m_Shell->updateNoticeBuildsForTesting(), builds + 1);
}

// #3093: without a client nothing is offered: no notice, whatever config.toml says it saw.
TEST_F(ShellLayerDetachTest, WithoutAClientNoUpdateNoticeShows)
{
    UserConfig::get().settings().updates.enabled = true;
    UserConfig::get().settings().updates.latestVersion = "99.0.0";
    UserConfig::get().settings().updates.latestUrl = "https://github.com/mgradwohl/tasksmack/releases/tag/v99.0.0";
    makeShell(false);
    EXPECT_FALSE(m_Shell->updateCheckerForTesting().offered());
    EXPECT_FALSE(updateAndCapture(*m_Shell).contains("is available"));
    EXPECT_FALSE(m_Shell->updateButtonForTesting().shown); // no title-bar button either (#3373)
}

// #5015: the process selected before a detach keeps updating after the next attach. The new process model counts its
// generations from 1 again and has been told to watch nothing: ShellPanels must tell it to watch the unchanged
// selection, and Process Details must take in its first sample though that is numbered as the old model's last was.
TEST_F(ShellLayerDetachTest, AReattachedShellWatchesTheSelectionAndTakesTheNewModelsSamples)
{
    constexpr std::int32_t PID = 1234;
    constexpr std::uint64_t START_TICKS = 1000;
    const auto attaches = std::make_shared<std::atomic<int>>(0);
    ShellPanels panels(
        [attaches]
        {
            const int attach = ++*attaches;
            auto probe = std::make_unique<TestMocks::MockProcessProbe>();
            probe->withProcess(TestMocks::makeProcessCounters(PID, attach == 1 ? "first-model" : "second-model", 'S', 10, 5, START_TICKS));
            return ProcessesPanelPlatform{
                .probe = std::move(probe),
                .actions = std::make_unique<TestMocks::MockProcessActions>(),
                .icons = nullptr,
            };
        },
        [](Core::Event&) {}); // Linux's panel reports its UDP counting status at attach, and there is no application here
    // One generation per model, the seed: the sampler's first sample waits a whole interval after it.
    panels.processes().setSamplingInterval(std::chrono::hours(1), false);
    panels.processDetails().setSelectedPid(PID, START_TICKS);

    for (int attach = 1; attach <= 2; ++attach)
    {
        SCOPED_TRACE(attach);
        panels.processes().onAttach();
        panels.connectModels();
        ASSERT_TRUE(panels.processes().waitForFirstSample()) << "the sampler thread did not seed the model in time";
        panels.update(1.0F / 60.0F);

        std::vector<Domain::ProcessSample> watched;
        EXPECT_TRUE(panels.processes().watchedSamplesSince(0, watched)) << "the model was not told to watch the selection";
        const Domain::ProcessSnapshot* shown = panels.processDetails().displayedSnapshot();
        ASSERT_NE(shown, nullptr) << "Process Details took in none of the model's samples";
        EXPECT_EQ(shown->name, attach == 1 ? "first-model" : "second-model");
        EXPECT_EQ(panels.processDetails().lastSampleVersion(), 1U);
        panels.processes().onDetach();
    }
}

/// The Alerts dialog's modal while it is open, else null (#5170).
[[nodiscard]] const ImGuiWindow* alertsDialog()
{
    const ImGuiWindow* modal = ImGui::GetTopMostPopupModal();
    return (modal != nullptr && std::string_view{modal->Name}.contains("AlertsDialog")) ? modal : nullptr;
}

/// The Alerts dialog's scrolling body, where its settings are.
[[nodiscard]] const ImGuiWindow* alertsBody()
{
    const ImGuiWindow* modal = alertsDialog();
    for (const ImGuiWindow* window : GImGui->Windows)
    {
        if (modal != nullptr && window->ParentWindow == modal && std::string_view{window->Name}.contains("##AlertsBody"))
        {
            return window;
        }
    }
    return nullptr;
}

// #5170: Core::OpenAlertsEvent (F3, the title bar's warning button, the status bar's alerts button) opens the Alerts
// dialog on the stored settings; Save writes the edited alerts into the settings and config.toml, leaving the rest.
TEST_F(ShellLayerDetachTest, TheAlertsDialogSavesTheAlertsAndNothingElse)
{
    UserSettings& settings = UserConfig::get().settings();
    settings.alerts = Domain::AlertSettings{};
    settings.alertNotifications = true;
    settings.refreshIntervalMs = 250;
    makeShell(false);
    frame();
    EXPECT_EQ(alertsDialog(), nullptr);

    Core::OpenAlertsEvent open;
    m_Shell->onEvent(open);
    EXPECT_FALSE(open.isHandled()) << "left for any other layer";
    frame();
    frame();
    ASSERT_NE(alertsDialog(), nullptr);
    const ImGuiWindow* body = alertsBody();
    ASSERT_NE(body, nullptr);
    const int memory = static_cast<int>(Domain::AlertKind::Memory);
    ImGui::ActivateItemByID(ImHashStr("Memory", 0, ImHashData(&memory, sizeof(memory), body->ID)));
    frame();
    frame();
    ImGui::ActivateItemByID(ImHashStr("##filled", 0, ImHashStr(AlertsDialog::SAVE_LABEL, 0, alertsDialog()->ID)));
    frame();
    frame();
    EXPECT_EQ(alertsDialog(), nullptr);
    EXPECT_TRUE(settings.alerts[Domain::AlertKind::Memory].enabled);
    EXPECT_FALSE(settings.alerts[Domain::AlertKind::Cpu].enabled);
    EXPECT_TRUE(settings.alertNotifications);
    EXPECT_EQ(settings.refreshIntervalMs, 250);

    UserConfig::get().flushPendingSave(); // written on the settings worker (#2916)
    const Domain::AlertSettings saved = settings.alerts;
    UserConfig::get().settings() = UserSettings{};
    UserConfig::get().load();
    EXPECT_EQ(UserConfig::get().settings().alerts, saved);
    EXPECT_EQ(UserConfig::get().settings().refreshIntervalMs, 250);
}

// #5170 review: Save with no edits still writes config.toml, as Settings' Save does, so a write that failed before
// is tried again even though the live settings already hold what was saved.
TEST_F(ShellLayerDetachTest, TheAlertsDialogsSaveWritesTheFileWithNoEdits)
{
    UserConfig::get().settings().alerts = Domain::AlertSettings{};
    makeShell(false);
    frame();
    std::error_code ec;
    ASSERT_FALSE(std::filesystem::exists(m_ConfigPath, ec)) << "no file before the Save";

    Core::OpenAlertsEvent open;
    m_Shell->onEvent(open);
    frame();
    frame();
    ASSERT_NE(alertsDialog(), nullptr);
    ImGui::ActivateItemByID(ImHashStr("##filled", 0, ImHashStr(AlertsDialog::SAVE_LABEL, 0, alertsDialog()->ID)));
    frame();
    frame();
    EXPECT_EQ(alertsDialog(), nullptr);
    UserConfig::get().flushPendingSave();
    EXPECT_TRUE(std::filesystem::exists(m_ConfigPath, ec)) << "Save wrote the file";
}

// #5170: Cancel, and TASKSMACK_DEMO's close=dialog, close it saving nothing.
TEST_F(ShellLayerDetachTest, TheAlertsDialogsCancelSavesNothing)
{
    UserConfig::get().settings().alerts = Domain::AlertSettings{};
    makeShell(false);
    frame();
    for (const bool closeEvent : {false, true})
    {
        SCOPED_TRACE(closeEvent);
        Core::OpenAlertsEvent open;
        m_Shell->onEvent(open);
        frame();
        frame();
        ASSERT_NE(alertsDialog(), nullptr);
        const ImGuiWindow* body = alertsBody();
        ASSERT_NE(body, nullptr);
        const int cpu = static_cast<int>(Domain::AlertKind::Cpu);
        ImGui::ActivateItemByID(ImHashStr("CPU", 0, ImHashData(&cpu, sizeof(cpu), body->ID)));
        frame();
        frame();
        if (closeEvent)
        {
            Core::CloseDialogEvent close;
            m_Shell->onEvent(close);
        }
        else
        {
            ImGui::ActivateItemByID(ImHashStr(AlertsDialog::CANCEL_LABEL, 0, alertsDialog()->ID));
        }
        frame();
        frame();
        EXPECT_EQ(alertsDialog(), nullptr);
        EXPECT_EQ(UserConfig::get().settings().alerts, Domain::AlertSettings{});
    }
    UserConfig::get().flushPendingSave();
    std::error_code ec;
    EXPECT_FALSE(std::filesystem::exists(m_ConfigPath, ec)) << "nothing was saved";
}

/// Counts what it is asked to show.
class CountingNotifier final : public Platform::IDesktopNotifier
{
  public:
    std::expected<void, std::string> notify(const Platform::DesktopNotification& /*notification*/) override
    {
        ++m_Shown;
        return {};
    }
    void seen() noexcept override
    {
        ++m_Seen;
    }
    void windowFocusChanged(bool focused) noexcept override
    {
        m_Focused = focused;
    }
    [[nodiscard]] int shown() const noexcept
    {
        return m_Shown;
    }
    [[nodiscard]] int seenCount() const noexcept
    {
        return m_Seen;
    }
    [[nodiscard]] bool focused() const noexcept
    {
        return m_Focused;
    }

  private:
    std::atomic<bool> m_Focused = false;
    std::atomic<int> m_Shown = 0;
    std::atomic<int> m_Seen = 0;
};

// Review of #3078: a minimized window draws no frames, so only updateWhileHidden() runs, and that is when a
// notification is worth the most.
TEST_F(ShellLayerDetachTest, AnAlertThatStartsWhileTheWindowIsHiddenIsToldOf)
{
    const auto notifier = std::make_shared<CountingNotifier>();
    ShellPanels panels([] { return ProcessesPanelPlatform{}; }, [](Core::Event&) {});
    panels.setDesktopNotifierForTesting(notifier);
    Domain::AlertSettings on;
    on[Domain::AlertKind::Memory] = {.enabled = true, .threshold = 50, .holdSeconds = 0};
    panels.alertMonitorForTesting().setSettings(on);
    ASSERT_TRUE(panels.alertMonitorForTesting().observe(Domain::AlertKind::Memory, std::chrono::steady_clock::now(), 60.0));

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (notifier->shown() == 0 && std::chrono::steady_clock::now() < deadline)
    {
        panels.updateWhileHidden();
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    EXPECT_EQ(notifier->shown(), 1);
}

// #5240: Windows keeps an alert's notification until the user has seen TaskSmack. The window gaining the input focus is
// that, once each time: not every focused frame, and not while it is elsewhere.
TEST_F(ShellLayerDetachTest, TheWindowGainingTheFocusSaysTheAlertsAreSeen)
{
    const auto notifier = std::make_shared<CountingNotifier>();
    makeShell(false);
    m_Shell->setDesktopNotifierForTesting(notifier);
    m_Shell->onUpdate(1.0F / 60.0F);
    EXPECT_EQ(notifier->seenCount(), 0) << "not focused";
    m_Log.inputFocus = true;
    m_Shell->onUpdate(1.0F / 60.0F);
    m_Shell->onUpdate(1.0F / 60.0F);
    EXPECT_EQ(notifier->seenCount(), 1);
    m_Log.inputFocus = false;
    m_Shell->onUpdate(1.0F / 60.0F);
    EXPECT_EQ(notifier->seenCount(), 1);
    m_Log.inputFocus = true;
    m_Shell->onUpdate(1.0F / 60.0F);
    EXPECT_EQ(notifier->seenCount(), 2);
}

// Minimized while focused, the loop goes to onHiddenUpdate() before onUpdate() sees the focus go: restoring the window
// to the front still counts as gaining it.
TEST_F(ShellLayerDetachTest, RestoringAWindowMinimizedWhileFocusedSaysTheAlertsAreSeen)
{
    const auto notifier = std::make_shared<CountingNotifier>();
    makeShell(false);
    m_Shell->setDesktopNotifierForTesting(notifier);
    m_Log.inputFocus = true;
    m_Shell->onUpdate(1.0F / 60.0F);
    ASSERT_EQ(notifier->seenCount(), 1);
    m_Log.inputFocus = false; // minimized: the next pass is a hidden one
    m_Shell->onHiddenUpdate();
    m_Log.inputFocus = true; // restored to the front
    m_Shell->onUpdate(1.0F / 60.0F);
    EXPECT_EQ(notifier->seenCount(), 2);
}

// #5289: the notifier is told of the focus as it changes, so a banner that ends while the window has it counts as seen.
TEST_F(ShellLayerDetachTest, TheNotifierKnowsWhetherTheWindowHasTheFocus)
{
    const auto notifier = std::make_shared<CountingNotifier>();
    makeShell(false);
    m_Shell->setDesktopNotifierForTesting(notifier);
    m_Shell->onUpdate(1.0F / 60.0F);
    EXPECT_FALSE(notifier->focused());
    m_Log.inputFocus = true;
    m_Shell->onUpdate(1.0F / 60.0F);
    EXPECT_TRUE(notifier->focused());
    m_Log.inputFocus = false;
    m_Shell->onUpdate(1.0F / 60.0F);
    EXPECT_FALSE(notifier->focused());
}

// #5289: a window minimized while focused draws no more frames, so only onHiddenUpdate() can say the focus is gone: a flag
// left true would clear an alert's icon that the user never saw.
TEST_F(ShellLayerDetachTest, AMinimizedWindowDoesNotLeaveTheNotifierFocused)
{
    const auto notifier = std::make_shared<CountingNotifier>();
    makeShell(false);
    m_Shell->setDesktopNotifierForTesting(notifier);
    m_Log.inputFocus = true;
    m_Shell->onUpdate(1.0F / 60.0F);
    ASSERT_TRUE(notifier->focused());
    m_Log.inputFocus = false; // minimized
    m_Shell->onHiddenUpdate();
    EXPECT_FALSE(notifier->focused());
    m_Log.inputFocus = true; // restored
    m_Shell->onUpdate(1.0F / 60.0F);
    EXPECT_TRUE(notifier->focused());
}

// #5289: turning the display off hides the window but can leave SDL's focus set; hidden, its alerts still aren't seen, and
// showing it again counts as coming to it.
TEST_F(ShellLayerDetachTest, AHiddenWindowThatStillReportsTheFocusDoesNotLeaveTheNotifierFocused)
{
    const auto notifier = std::make_shared<CountingNotifier>();
    makeShell(false);
    m_Shell->setDesktopNotifierForTesting(notifier);
    m_Log.inputFocus = true;
    m_Shell->onUpdate(1.0F / 60.0F);
    ASSERT_TRUE(notifier->focused());
    ASSERT_EQ(notifier->seenCount(), 1);
    m_Shell->onHiddenUpdate(); // the display off: hidden, the focus still reported
    EXPECT_FALSE(notifier->focused());
    m_Shell->onHiddenUpdate();
    EXPECT_FALSE(notifier->focused());
    m_Shell->onUpdate(1.0F / 60.0F); // shown again
    EXPECT_TRUE(notifier->focused());
    EXPECT_EQ(notifier->seenCount(), 2) << "showing it again counts as coming to it";
}

// #5289: losing the focus reaches the notifier with the event, before any frame, so a banner ending before the next frame
// isn't counted as seen.
TEST_F(ShellLayerDetachTest, LosingTheFocusReachesTheNotifierWithoutAFrame)
{
    const auto notifier = std::make_shared<CountingNotifier>();
    makeShell(false);
    m_Shell->setDesktopNotifierForTesting(notifier);
    m_Log.inputFocus = true;
    m_Shell->onUpdate(1.0F / 60.0F);
    ASSERT_TRUE(notifier->focused());
    m_Log.inputFocus = false;
    SDL_Event lost{};
    lost.type = SDL_EVENT_WINDOW_FOCUS_LOST;
    m_Shell->onSDLEvent(&lost);
    EXPECT_FALSE(notifier->focused()) << "no onUpdate() since";

    m_Log.inputFocus = true; // a loss event while the window still has the focus (another window's): nothing changes
    m_Shell->onUpdate(1.0F / 60.0F);
    ASSERT_TRUE(notifier->focused());
    m_Shell->onSDLEvent(&lost);
    EXPECT_TRUE(notifier->focused());
}

} // namespace
} // namespace App
