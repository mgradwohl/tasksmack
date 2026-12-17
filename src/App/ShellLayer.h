#pragma once

#include "AlertsDialog.h"
#include "BackgroundOpen.h"
#include "Core/Layer.h"
#include "FpsCounter.h"
#include "KeyboardShortcuts.h"
#include "MainTabBarView.h"
#include "MainTabId.h"
#include "PanelTabs.h"
#include "Platform/IDesktopNotifier.h"
#include "Platform/IHttpsClient.h"
#include "Platform/ProcessTypes.h"
#include "SelectOverride.h"
#include "ShellHost.h"
#include "ShellPanels.h"
#include "TabLabel.h"
#include "TitleBarButtons.h"
#include "TitleBarGeometry.h"
#include "UI/IconsFontAwesome6.h"
#include "UpdateChecker.h"

#include <SDL3/SDL_video.h>
#include <imgui.h>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace App
{

class ProcessDetailsPanel;
class ProcessesPanel;
class TitleBarLayer;

class ShellLayer : public Core::Layer
{
  public:
    /// With the real host: Core::Application and its window (ShellHost.cpp).
    ShellLayer();
    /// With the given host; a headless test's fake (#1547). The update check (#3093) sends its request
    /// through @p updateClient, null for none (then it is not offered), and measures its daily limit on
    /// @p updateClock (the system clock when empty).
    explicit ShellLayer(std::unique_ptr<IShellHost> host,
                        std::shared_ptr<Platform::IHttpsClient> updateClient = nullptr,
                        UpdateChecker::Clock updateClock = {});
    ~ShellLayer() override = default;

    ShellLayer(const ShellLayer&) = delete;
    ShellLayer& operator=(const ShellLayer&) = delete;
    ShellLayer(ShellLayer&&) = delete;
    ShellLayer& operator=(ShellLayer&&) = delete;

    void onAttach() override;
    /// Stops the panels and saves the settings, after prepareForExit() (normally run already, at AppExitingEvent).
    void onDetach() override;
    void onUpdate(float deltaTime) override;
    /// While the hidden window draws no frames (#3156): ShellPanels::updateWhileHidden().
    void onHiddenUpdate() override;
    void onRender() override;
    void onEvent(Core::Event& event) override;
    void onSDLEvent(SDL_Event* event) override;

    /// The custom title bar, when there is one (not with native decorations, #745). It owns the
    /// window's minimum size then, and is handed the panels' share of it each frame (#1207).
    /// Non-owning; the application's layer stack outlives both layers' use of it.
    void setTitleBar(TitleBarLayer* titleBar) noexcept
    {
        m_TitleBar = titleBar;
    }

    /// Whether the Processes tab shows its tree, for tests driving F5 through the whole shell (#1891).
    [[nodiscard]] bool processesTreeViewForTesting() const noexcept;

    /// The Processes tab's panel, for the UI scenarios that check its state after driving it (#2711).
    [[nodiscard]] const ProcessesPanel& processesPanelForTesting() const noexcept
    {
        return m_Panels.processes();
    }

    /// Each tab's id and the name of the panel it shows, in tab order: the tabs take their panels by position in
    /// ShellPanels::inTabOrder() (#3717), so a test checks the two lists still agree.
    [[nodiscard]] std::vector<std::pair<MainTab, std::string>> tabPanelsForTesting() const;

    /// The Process Details tab's panel, for tests that check what it took in while hidden (#3156).
    [[nodiscard]] const ProcessDetailsPanel& processDetailsPanelForTesting() const noexcept
    {
        return m_ProcessDetailsPanel;
    }

    /// Whether a startup selection is still waiting to take effect: TASKSMACK_TAB's tab not yet shown,
    /// or TASKSMACK_SELECT_PID/_NAME's process not yet seen in a snapshot (#1559). ScreenshotLayer
    /// captures only once it is false (#2827).
    [[nodiscard]] bool startupSelectionPending() const noexcept;

    // TASKSMACK_DEMO's requests (#2827, DemoLayer), through the paths the startup hooks and the UI take.
    // None of them is counted by startupSelectionPending(): the screenshot hook's settle is for startup.

    /// Selects the main tab @p name names, as TASKSMACK_TAB resolves one (a registered id, a documented
    /// alias or a visible label, in that order, SelectOverride::findTab()), asked for until ImGui shows
    /// it selected. False, and nothing requested, when no tab matches.
    [[nodiscard]] bool requestMainTab(std::string_view name);

    /// Selects @p target's process in the Processes table when it next appears in a snapshot, as a
    /// click does; the main tab stays (ProcessesPanel::requestSelection()).
    void requestSelection(const SelectOverride::Target& target);

    /// Brings @p tab of the machine (hostname) tab forward, asked for until it shows, as
    /// TASKSMACK_MACHINE_TAB does (#2869); the machine tab itself is requestMainTab("machine")'s.
    void requestMachineTab(SelectOverride::MachineTab tab);

    /// Draws @p section of Process Details' Overview open the next time the Overview is drawn.
    void requestDetailsSection(SelectOverride::DetailsSection section);

    /// Shows (@p show) or hides the Render Metrics overlay, as Ctrl+Shift+M does (#2923): recording starts
    /// with this frame, and the status bar's FPS readout follows the overlay.
    void requestRenderMetrics(bool show) noexcept;

    /// The update check (#3093), for tests that wait for its request or read what it saw.
    [[nodiscard]] UpdateChecker& updateCheckerForTesting() noexcept
    {
        return m_Updates;
    }

    /// ShellPanels::setDesktopNotifierForTesting(): what the alerts' notifications go through, and are seen on (#5240).
    void setDesktopNotifierForTesting(std::shared_ptr<Platform::IDesktopNotifier> notifier)
    {
        m_Panels.setDesktopNotifierForTesting(std::move(notifier));
    }

    /// How often the update notice has been decided (#4382): when its persisted fields change, not every frame.
    [[nodiscard]] std::size_t updateNoticeBuildsForTesting() const noexcept
    {
        return m_UpdateNoticeBuilds;
    }

    /// What the title bar's update button was last told (#3373), for tests; hidden before the first update.
    [[nodiscard]] const TitleBarButtons::UpdateButton& updateButtonForTesting() const noexcept
    {
        return m_UpdateButton;
    }

    /// Waits for the update notice's link still being opened on its worker (tests).
    void waitForUpdateLinkForTesting()
    {
        m_UpdateLinkOpen.wait();
        static_cast<void>(m_UpdateLinkOpen.poll());
    }

    /// What opens the release page (tests): BackgroundOpen::openUtf8() unless replaced, so a test can withhold the
    /// open (#3917) without starting a browser.
    using UpdateLinkOpener = std::function<BackgroundOpen::Job(std::string)>;
    void setUpdateLinkOpenerForTesting(UpdateLinkOpener opener)
    {
        m_OpenUpdateLink = std::move(opener);
    }

    /// The window that names a release page the title bar's update button didn't open (#3917), and its Close.
    static constexpr const char* UPDATE_WITHHELD_WINDOW = "##UpdateWithheld";
    static constexpr const char* UPDATE_WITHHELD_CLOSE_LABEL = ICON_FA_XMARK " Close##UpdateWithheld";

    /// onAttach()'s tab label step alone (#4417), for tests: a whole onAttach() attaches every panel on the real
    /// platform, which the tests don't.
    void buildTabLabelsForTesting()
    {
        buildTabLabels();
    }

    /// The labels the tab bar's minimum width is measured with each frame (#1939), for tests: each points into a tab's
    /// own label, or the Process Details tab's no-selection one (detailsTabNoSelectionLabelForTesting()).
    [[nodiscard]] const std::vector<const char*>& tabBarMinimumLabelsForTesting() const noexcept
    {
        return m_TabBarMinimumLabels;
    }

    /// The Process Details tab's label as it reads with no process selected, which the minimum labels point into.
    [[nodiscard]] const std::string& detailsTabNoSelectionLabelForTesting() const noexcept
    {
        return m_DetailsTabNoSelectionLabel;
    }

    /// Whether the Render Metrics overlay is shown: by the chord, TASKSMACK_RENDER_METRICS or a metrics= step.
    [[nodiscard]] bool renderMetricsShown() const noexcept
    {
        return m_ShowRenderMetrics;
    }

  private:
    /// Every registered tab's id and visible text, for TASKSMACK_TAB and the demo's tab= to resolve against.
    [[nodiscard]] std::vector<SelectOverride::TabInfo> tabInfos() const;
    /// The htop-style function keys (#170) that do not depend on the tab: F1 Help (with the shortcut
    /// list, #172), F2 Settings, F3 Alerts (#5170), F10 Quit (the normal close request). At the start of onRender().
    void handleGlobalShortcut(KeyboardShortcuts::ShortcutAction action);
    /// F5 (tree view) and F9 (Kill, confirm dialog only), to the tab drawn this frame: called after
    /// renderTabBar() and before the tabs draw, whose render takes the request this frame.
    void handleTabShortcut(KeyboardShortcuts::ShortcutAction action);
    void renderTabBar();
    /// The Process Details tab's program icon for this frame, and the label that makes room for it (#1800).
    void updateDetailsTabIcon();
    void renderStatusBar();
    void renderUpdateWithheld(float titleBarHeight);
    /// The update check's frame (#3093): takes in a finished check, starts a due one, saves what changed in
    /// the background, keeps the notice's label, and tells Settings when its status changes.
    void updateUpdateCheck();
    void applyBaseMinimumWindowSize();
    void applyContentMinimumSize(float widthPx, float heightPx, float estimatedHeightPx);

    // Panels
    // The application and window it runs in (#1547). Never null.
    std::unique_ptr<IShellHost> m_Host;

    // The opt-in update check (#3093): its worker and what this session saw. Driven from onUpdate().
    UpdateChecker m_Updates;

    // The panels and the window-independent wiring between them, shared with the PGO training driver (#2136). The shell
    // reaches the Processes and System panels through ShellPanels' forwarders (#3717); Process Details it names directly.
    ShellPanels m_Panels;
    ProcessDetailsPanel& m_ProcessDetailsPanel = m_Panels.processDetails();

    // Frame timing / FPS display
    FpsCounter m_FpsCounter;

    // Deferred startup settings: the first onUpdate() raises RefreshRateChangedEvent and
    // HistoryDurationChangedEvent with the loaded config, so panels get their starting values the
    // same way they get later changes (#1079).
    bool m_PendingStartupSettings = true;

    // Deferred startup notice: set in onAttach() when Settings wants the privilege notice. Decided and
    // dispatched in the first onUpdate() after the process probe's first generation (which says whether
    // privileges are reduced, #2731), with all layers stacked.
    bool m_PendingPrivilegeNotice = false;
    /// Whether the window had the input focus at the last update: its gaining it says the alerts' notifications are
    /// seen (#5240).
    bool m_HadInputFocus = false;
    /// The window title last set (#2728): whether it says "(Administrator)", nullopt before the first.
    std::optional<bool> m_TitleSaysAdministrator;
    /// Whether the title and the access chip say Administrator (#2728): nothing is limited on a real machine, as when
    /// TaskSmack was started as root (#3580). A synthetic run never is (#3004): its probe limits nothing
    /// because its machine is a stand-in, and its process actions are all refused.
    [[nodiscard]] static bool isAdministratorSession(const Platform::ProcessCapabilities& capabilities);

    // Display scale the base minimum window size was last set for. With native decorations nothing
    // else sets the minimum, so it is re-applied when the scale changes (#943).
    float m_MinimumSizeDisplayScale = 0.0F;
    // Display the minimum was last capped to the usable bounds of; re-applied on a move to another
    // display (#1207).
    SDL_DisplayID m_MinimumSizeDisplayId = 0;
    // Size the panels need (#1207, #1278): handed to the title bar, or with native decorations part
    // of the minimum applied here. Whole pixels, so it is re-applied only when it really changes.
    int m_ContentMinimumWidthPx = 0;
    int m_ContentMinimumHeightPx = 0;
    // The height without what the tabs measured, and the capped tab-independent minimum the window's
    // minimum was last set with: only a change in it may grow the window (minimumSizeChangeFor(), #1945).
    int m_ContentEstimatedHeightPx = 0;
    std::optional<WindowMinimumSize> m_GrowMinimumSize;
    TitleBarLayer* m_TitleBar = nullptr;

    // Render Metrics overlay (per-chart vertex count and CPU cost). Toggled with Ctrl+Shift+M; on from
    // the first frame with TASKSMACK_RENDER_METRICS set, and set by the demo script's metrics= step
    // (#2923). The status bar's FPS readout is shown only while it is on (#1200).
    bool m_ShowRenderMetrics = false;

    // The status bar's live text (#1200), rebuilt in onUpdate() only when the count or the interval
    // it was built from changes. The interval is the refresh rate from RefreshRateChangedEvent.
    int m_RefreshIntervalMs = 0;
    std::size_t m_StatusProcessCount = static_cast<std::size_t>(-1);
    int m_StatusIntervalMs = -1;
    std::string m_StatusProcessText;
    std::string m_StatusIntervalText;
    // Why config.toml couldn't be used (#4318), copied from UserConfig only when its version moves.
    std::uint64_t m_ConfigProblemVersion = 0;
    std::string m_ConfigProblem;

    // The alerts (#3078): their dialog (settings and list, #5170), and the status bar button's label, made again when the
    // list changes.
    AlertsDialog::State m_AlertsDialog;
    std::string m_AlertsLabel;
    std::uint64_t m_AlertsLabelVersion = 0;

    // Set by a ShowProcessDetailsEvent (#1209): the next tab bar selects the Process Details tab.
    /// What the exit needs from the window before it goes (#4590): the settings captured from the app, the window's
    /// geometry and the Processes table's layout, then the window hidden. Once, at AppExitingEvent or else onDetach().
    void prepareForExit();
    bool m_ExitPrepared = false;

    bool m_ShowDetailsTabRequested = false;
    bool m_ShowServicesTabRequested = false; // A ShowServiceEvent (#1886): bring the Services tab forward
    // TASKSMACK_TAB (#1559): the tab the tab bar selects at startup, resolved once in onAttach() to the
    // tab's registered id and kept until that tab reports selected (#1575).
    SelectOverride::PendingMainTab m_StartupTab;
    // TASKSMACK_DEMO's tab= (#2827): the same, requested while running (requestMainTab()). Its own slot,
    // so startupSelectionPending() -- the screenshot hook's settle -- never waits for it.
    SelectOverride::PendingMainTab m_DemoTab;

    // Cached tab labels — rebuilt only when the underlying data changes, not every frame.
    // Avoids per-frame heap allocations from string concatenation in renderTabBar().
    // Both carry a fixed "###" ID suffix (TabLabel.h), so a new name never changes which tab ImGui
    // thinks is selected (#1140).
    // ICON + hostname: built in onAttach() ("System") and again when the System panel's first sample
    // brings the hostname (#2731), by updateSystemTabLabel(); m_TabBarMinimumLabels point into it, so
    // they are rebuilt with it.
    std::string m_CachedSystemTabLabel;
    std::string m_SystemTabLabelHostname; // The hostname m_CachedSystemTabLabel was built from
    bool m_SystemTabLabelBuilt = false;
    /// Rebuilds m_CachedSystemTabLabel and m_TabBarMinimumLabels when the hostname differs from the one
    /// the label shows; otherwise one string compare.
    void updateSystemTabLabel();
    /// onAttach()'s tab labels: the Process Details tab's two, then the system tab's and the minimum labels, always
    /// rebuilt, since they point into the strings this assigns (#4417).
    void buildTabLabels();
    TabLabel::CachedLabel m_DetailsTabLabel; // ICON + process name: rebuilt when the name changes
    // The Process Details tab with the program's own icon (#1800): spaces the icon is drawn over, then
    // the name. Rebuilt when the name, or the number of spaces the icon takes, changes.
    TabLabel::CachedLabel m_DetailsTabIconLabel;
    std::size_t m_DetailsTabIconSpaces = 0;
    ImTextureID m_DetailsTabIcon = ImTextureID_Invalid; // This frame's; ImTextureID_Invalid: the glyph label
    float m_DetailsTabIconSize = 0.0F;

    // The tab bar's items, rebuilt each frame into the same storage (no per-frame allocation once grown).
    std::vector<MainTabBarView::Tab> m_TabBarItems;
    // The tab labels the minimum window width covers (#1939), built with the system tab's label
    // (updateSystemTabLabel()): the Process Details tab's as it reads with no process selected, so the
    // minimum stays tab- and selection-independent.
    std::string m_DetailsTabNoSelectionLabel;
    std::vector<const char*> m_TabBarMinimumLabels;

    // The opt-in update check (#3093) and its notice: the label it was last built for (empty: no notice),
    // and the status Settings was last told, so it is raised only when it changes. The summary is built only when
    // what it is built from moved (#3882): the checker's outcome generation, offered() or checking().
    struct UpdateStatus
    {
        std::string summary;
        bool offered = false;
        bool checking = false;
        std::uint64_t outcomeGeneration = 0;
    };
    // What the notice was last decided from (#4382): the persisted fields noticeFor() reads.
    struct UpdateNoticeKey
    {
        bool enabled = false;
        std::string latestVersion;
        std::string latestUrl;
        std::string dismissedVersion;
    };
    std::optional<UpdateNoticeKey> m_UpdateNoticeKey;
    std::optional<Domain::UpdateCheck::Notice> m_UpdateNotice;
    std::size_t m_UpdateNoticeBuilds = 0;
    std::string m_UpdateNoticeLabel;
    std::string m_UpdateNoticeUrl;
    std::string m_UpdateNoticeVersion;
    std::optional<UpdateStatus> m_RaisedUpdateStatus;
    // The title bar's update button (#3373), and what it was last decided from: decided again only when
    // a check starts or ends, or the setting or the checking state moves.
    struct UpdateButtonKey
    {
        bool enabled = false;
        bool checking = false;

        friend bool operator==(const UpdateButtonKey&, const UpdateButtonKey&) = default;
    };
    TitleBarButtons::UpdateButton m_UpdateButton;
    std::optional<UpdateButtonKey> m_UpdateButtonKey;
    // The notice's link, opened on a worker (#3155), and the checker's own worker: both waited for when
    // destroyed, and both own what their jobs use.
    BackgroundOpen m_UpdateLinkOpen;
    UpdateLinkOpener m_OpenUpdateLink = &BackgroundOpen::openUtf8;
    // The open was the title bar's update button's (#3917): a withheld one is named under the bar, where the click
    // was, since the status bar's notice that names it otherwise may be dismissed or left out.
    bool m_UpdateOpenFromTitleBar = false;

    // Declared last so panels and cached labels outlive the non-owning registry.
    PanelTabs m_Tabs;
};

} // namespace App
