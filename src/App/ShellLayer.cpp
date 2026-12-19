#include "ShellLayer.h"

#include "ActiveTabChangedEvent.h"
#include "AlertText.h"
#include "AlertsDialog.h"
#include "Core/ApplicationEvents.h"
#include "Core/EnvRead.h"
#include "Core/Event.h"
#include "Core/Layer.h"
#include "Core/Utf8Path.h"
#include "Core/WindowConstants.h"
#include "Core/WindowGeometry.h"
#include "Domain/AlertMonitor.h"
#include "Domain/ProcessSnapshot.h"
#include "Domain/UpdateCheck.h"
#include "FontSizeChange.h"
#include "KeyboardInput.h"
#include "KeyboardShortcuts.h"
#include "MainTabBarView.h"
#include "MainTabId.h"
#include "Panels/NiceStep.h"
#include "Panels/ProcessDetailsPanel.h"
#include "Panels/ProcessIconView.h"
#include "Platform/IHttpsClient.h"
#include "Platform/ProcessTypes.h"
#include "RenderMetricsOverride.h"
#include "SelectOverride.h"
#include "ShellHost.h"
#include "ShellMetrics.h"
#include "StatusBarText.h"
#include "StatusBarView.h"
#include "SyntheticScenario.h"
#include "TabLabel.h"
#include "TitleBarButtons.h"
#include "TitleBarGeometry.h"
#include "TitleBarLayer.h"
#include "UI/Clipboard.h"
#include "UI/DpiScale.h"
#include "UI/Format.h"
#include "UI/HistoryPlotHeight.h"
#include "UI/IconsFontAwesome6.h"
#include "UI/RenderMetrics.h"
#include "UI/Theme.h"
#include "UpdateChecker.h"
#include "UserConfig.h"
#include "WindowOverride.h"
#include "WithheldOpenNotice.h"
#include "version.h"

#include <SDL3/SDL.h>
#include <imgui.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#ifdef __linux__
#include "Platform/Linux/SessionUser.h"
#endif

namespace App
{

namespace
{
// A literal, so the tab's label provider can hand it out with no storage of its own. Identified by its
// "###" suffix like the other main tabs (see TabLabel.h, #1140).
// Its visible text, unescaped, for TASKSMACK_TAB (#1559).
constexpr const char* PROCESSES_TAB_TEXT = "Processes";
constexpr const char* PROCESSES_TAB_LABEL = ICON_FA_LIST "  Processes###ProcessesTab";
static_assert(TabLabel::idPart(PROCESSES_TAB_LABEL) == TabLabel::PROCESSES_TAB_ID);
constexpr const char* SERVICES_TAB_TEXT = "Services";                                                 // #800
constexpr const char* SERVICES_TAB_LABEL = ICON_FA_GEARS "  Services###ServicesTab";                  // #800
constexpr const char* STARTUP_TAB_TEXT = "Startup";                                                   // #801
constexpr const char* STARTUP_TAB_LABEL = ICON_FA_POWER_OFF "  Startup###StartupTab";                 // #801
constexpr const char* CONNECTIONS_TAB_TEXT = "Connections";                                           // #3066
constexpr const char* CONNECTIONS_TAB_LABEL = ICON_FA_NETWORK_WIRED "  Connections###ConnectionsTab"; // #3066
// #1399. Last: static reference facts, visited least often, and the tabs before it keep their places.
constexpr const char* SYSTEM_INFO_TAB_TEXT = "System";
constexpr const char* SYSTEM_INFO_TAB_LABEL = ICON_FA_SERVER "  System###SystemInfoTab";

// The visible text follows the process's name, but the tab's ImGui ID does not: it comes from the
// fixed "###" suffix (see TabLabel.h). Hashed from the visible text, the ID changed whenever the name
// did -- an exec keeps the PID, so the selection survives it -- and ImGui, no longer finding the
// selected tab, switched to another one (#1140). A "#" in the name is shown as is (#1244).
[[nodiscard]] std::string makeDetailsTabLabel(std::string_view labelText)
{
    return TabLabel::make(ICON_FA_CIRCLE_INFO, labelText, TabLabel::PROCESS_DETAILS_TAB_ID);
}
} // namespace

ShellLayer::ShellLayer(std::unique_ptr<IShellHost> host,
                       std::shared_ptr<Platform::IHttpsClient> updateClient,
                       UpdateChecker::Clock updateClock)
    : Layer("ShellLayer"),
      m_Host(std::move(host)),
      m_Updates(std::move(updateClient), tasksmack::Version::FULL, std::move(updateClock)),
      m_Tabs({
          {
              .panel = *m_Panels.inTabOrder().at(0),
              .id = MainTab::SystemOverview,
              .label = [this] { return m_CachedSystemTabLabel.c_str(); },
              .text = [this] { return std::string_view(m_Panels.hostname()); },
          },
          {
              .panel = *m_Panels.inTabOrder().at(1),
              .id = MainTab::Processes,
              .label = [] { return PROCESSES_TAB_LABEL; },
              .text = [] { return std::string_view(PROCESSES_TAB_TEXT); },
          },
          {
              .panel = *m_Panels.inTabOrder().at(2),
              .id = MainTab::ProcessDetails,
              .label = [this]
              { return (m_DetailsTabIcon != ImTextureID_Invalid ? m_DetailsTabIconLabel : m_DetailsTabLabel).label().c_str(); },
              .text = [this] { return std::string_view(m_ProcessDetailsPanel.tabLabel()); },
          },
          {
              .panel = *m_Panels.inTabOrder().at(3),
              .id = MainTab::Services,
              .label = [] { return SERVICES_TAB_LABEL; },
              .text = [] { return std::string_view(SERVICES_TAB_TEXT); },
          },
          {
              .panel = *m_Panels.inTabOrder().at(4),
              .id = MainTab::Startup,
              .label = [] { return STARTUP_TAB_LABEL; },
              .text = [] { return std::string_view(STARTUP_TAB_TEXT); },
          },
          {
              .panel = *m_Panels.inTabOrder().at(5),
              .id = MainTab::Connections,
              .label = [] { return CONNECTIONS_TAB_LABEL; },
              .text = [] { return std::string_view(CONNECTIONS_TAB_TEXT); },
          },
          {
              .panel = *m_Panels.inTabOrder().at(6),
              .id = MainTab::SystemInfo,
              .label = [] { return SYSTEM_INFO_TAB_LABEL; },
              .text = [] { return std::string_view(SYSTEM_INFO_TAB_TEXT); },
          },
      })
{
    // One icon cache and texture set for every tab's program icons (#1800): ShellPanels hands the
    // Processes panel's to the Services and Startup tabs.
}

std::vector<std::pair<MainTab, std::string>> ShellLayer::tabPanelsForTesting() const
{
    std::vector<std::pair<MainTab, std::string>> pairs;
    for (const auto& tab : m_Tabs.tabs())
    {
        pairs.emplace_back(tab.id, tab.panel.get().name());
    }
    return pairs;
}

bool ShellLayer::processesTreeViewForTesting() const noexcept
{
    return m_Panels.processesTreeViewEnabled();
}

bool ShellLayer::startupSelectionPending() const noexcept
{
    return m_StartupTab.pending() || m_Panels.processesStartupSelectionPending();
}

void ShellLayer::onAttach()
{
    spdlog::info("ShellLayer attached");

    // Load user configuration and apply to theme
    auto& config = UserConfig::get();
    config.load();
    config.applyToApplication();

    // The window may not be made smaller than the base minimum at this display's scale. Set here
    // because the shell is always present: TitleBarLayer widens the minimum to cover its own
    // content, but it is not created when native decorations are in use (#745), and without this
    // the window would have no SDL-level minimum at all in that mode. UILayer attaches first, so
    // the display scale is already known (#970).
    applyBaseMinimumWindowSize();

    // The recent crashes and hangs the System tab and Process Details share (#1675), before the panels
    // attach so the System tab's model is built with them.
    m_Panels.prepareAttach();

    // Initialize panels
    m_Tabs.onAttach();

    // The test hook's startup selection (#1559): read once here, applied when the process appears.
    // TASKSMACK_TAB wins over the Details tab the selection would bring forward.
    // An unknown TASKSMACK_TAB is ignored, with one warning, and changes nothing.
    const SelectOverride::MainTabChoice mainTab =
        SelectOverride::resolveMainTab(Core::readEnv(SelectOverride::MAIN_TAB_ENV_VAR), tabInfos());
    if (!mainTab.warning.empty())
    {
        spdlog::warn("{}", mainTab.warning);
    }
    m_StartupTab = SelectOverride::PendingMainTab(mainTab.id);
    if (const std::optional<SelectOverride::Target>& select = SelectOverride::active(); select.has_value())
    {
        m_Panels.requestStartupSelection(select, SelectOverride::selectionShowsDetails(mainTab));
    }
    // TASKSMACK_MACHINE_TAB (#2869): the machine tab's sub-tab, asked for until it shows; an unknown
    // name is ignored with one warning. It picks no main tab: that stays TASKSMACK_TAB's, or the default.
    const SelectOverride::MachineTabChoice machineTab =
        SelectOverride::parseStartupMachineTab(Core::readEnv(SelectOverride::MACHINE_TAB_ENV_VAR));
    if (!machineTab.warning.empty())
    {
        spdlog::warn("{}", machineTab.warning);
    }
    if (machineTab.tab.has_value())
    {
        spdlog::info("{} (test hook): bringing the machine tab's {} sub-tab forward",
                     SelectOverride::MACHINE_TAB_ENV_VAR,
                     SelectOverride::machineTabName(*machineTab.tab));
        requestMachineTab(*machineTab.tab);
    }
    // TASKSMACK_RENDER_METRICS (#2923): the Render Metrics overlay from the first frame, as Ctrl+Shift+M
    // shows it; its CSV is written to the named file on detach, with the config. main() read and logged it.
    if (RenderMetricsOverride::active().has_value())
    {
        m_ShowRenderMetrics = true;
    }

    // Give ImGui back the Processes table's saved column layout before it is first drawn (#952).
    ShellPanels::restoreProcessTableLayout(config.settings().processTableLayout);

    // Share the process model, the GPU model and the Services tab's list between the panels (#1880).
    m_Panels.connectModels();

    spdlog::info("Panels initialized");

    buildTabLabels();

    // Trigger the startup notice if wanted. The status bar's lock icon reads the live value instead
    // (#1254); the notice itself is a one-off at startup. Whether the probe has reduced privileges is
    // known with its first generation, which the sampler thread is still building (#2731), so onUpdate()
    // decides once that has been adopted, after all layers are stacked (ElevationNoticeLayer hasn't been
    // pushed yet here).
    // Not while any test hook is set (#1559, #1569): the modal would cover the unattended capture,
    // and dismissing it needs input.
    m_PendingPrivilegeNotice = UserConfig::get().settings().showPrivilegeNotice && !SelectOverride::testHookActive();

    // TASKSMACK_OPEN=alerts (#5170): the Alerts dialog at startup, as Help, About and Settings open theirs.
    if (SelectOverride::startupDialog() == SelectOverride::StartupDialog::Alerts)
    {
        AlertsDialog::requestOpen(m_AlertsDialog, UserConfig::get().settings());
    }
}

bool ShellLayer::isAdministratorSession(const Platform::ProcessCapabilities& capabilities)
{
    return !capabilities.hasReducedPrivileges && Synthetic::activeScenario() == nullptr;
}

void ShellLayer::buildTabLabels()
{
    // Build stable tab labels. The system tab's carries the hostname, which the System panel learns
    // from its first sample, on its sampler thread (#2731): "System" now, the hostname once it is
    // adopted (updateSystemTabLabel() in onUpdate()), and unchanged for the rest of the process.
    m_DetailsTabLabel.get(m_ProcessDetailsPanel.tabLabel(), makeDetailsTabLabel);
    m_DetailsTabNoSelectionLabel = makeDetailsTabLabel(ProcessDetailsPanel::NO_SELECTION_TAB_TEXT);
    // The minimum labels point into the string just assigned, whose old buffer is gone (#4417): rebuilt with the
    // system tab's label even when the hostname is the one it was built from, as on a second attach.
    m_SystemTabLabelBuilt = false;
    updateSystemTabLabel();
}

void ShellLayer::updateSystemTabLabel()
{
    const std::string& hostname = m_Panels.hostname();
    if (m_SystemTabLabelBuilt && hostname == m_SystemTabLabelHostname)
    {
        return; // one string compare per frame, no allocation
    }
    m_CachedSystemTabLabel = TabLabel::make(ICON_FA_COMPUTER, hostname, TabLabel::SYSTEM_TAB_ID);
    m_SystemTabLabelHostname = hostname;
    m_SystemTabLabelBuilt = true;

    // The labels the window's minimum width is measured with (#1939): every tab's own, but the Process
    // Details tab's as it reads with nothing selected, so the minimum does not move with the selection.
    // A longer process name shrinks the tabs to fit instead. Rebuilt with the system tab's label, whose
    // storage they point into.
    m_TabBarMinimumLabels.clear();
    for (const auto& tab : m_Tabs.tabs())
    {
        m_TabBarMinimumLabels.push_back(tab.id == MainTab::ProcessDetails ? m_DetailsTabNoSelectionLabel.c_str() : tab.label());
    }
}

std::vector<SelectOverride::TabInfo> ShellLayer::tabInfos() const
{
    std::vector<SelectOverride::TabInfo> infos;
    for (const auto& tab : m_Tabs.tabs())
    {
        infos.push_back({.id = tab.id, .text = tab.text ? tab.text() : std::string_view{}});
    }
    return infos;
}

bool ShellLayer::requestMainTab(const std::string_view name)
{
    // Resolved now, against the tabs as they are (the hostname tab's and the Process Details tab's
    // texts change), to the registered id the tab bar finds the tab by (#1575).
    const std::vector<SelectOverride::TabInfo> infos = tabInfos();
    const std::optional<std::size_t> index = SelectOverride::findTab(name, infos);
    if (!index.has_value())
    {
        return false;
    }
    m_DemoTab = SelectOverride::PendingMainTab(infos[*index].id);
    return true;
}

void ShellLayer::requestSelection(const SelectOverride::Target& target)
{
    m_Panels.requestProcessSelection(target);
}

void ShellLayer::requestMachineTab(const SelectOverride::MachineTab tab)
{
    m_Panels.requestMachineTab(tab);
}

void ShellLayer::requestDetailsSection(const SelectOverride::DetailsSection section)
{
    m_ProcessDetailsPanel.requestSection(section);
}

void ShellLayer::requestRenderMetrics(const bool show) noexcept
{
    m_ShowRenderMetrics = show;
    // Synced now as well as in onUpdate(): a demo step is issued after this layer's onUpdate() ran, so
    // without this the charts of the frame the step lands on would not record.
    UI::RenderMetrics::get().setEnabled(show);
}

void ShellLayer::applyBaseMinimumWindowSize()
{
    m_MinimumSizeDisplayScale = UI::Theme::get().displayScale();
    m_MinimumSizeDisplayId = m_Host->displayId();
    if (m_Host->hasWindow())
    {
        // Held inside the display's usable bounds, so a large font on a small display cannot leave
        // a window that does not fit on-screen (#1207).
        const auto [usableWidth, usableHeight] = m_Host->usableDisplaySize().value_or(std::pair{0, 0});
        const auto minimumFor = [&](const int contentHeightPx)
        {
            return capMinimumToUsable(
                computeMinimumWindowSize(
                    m_MinimumSizeDisplayScale, 0.0F, static_cast<float>(m_ContentMinimumWidthPx), static_cast<float>(contentHeightPx)),
                usableWidth,
                usableHeight);
        };
        const WindowMinimumSize baseMinimum = minimumFor(m_ContentMinimumHeightPx);
        // Grows the window at startup and when the font, the scale or the display moved the minimum;
        // keeps its size when a tab's measurement alone did (#1945).
        const WindowMinimumSize growMinimum = minimumFor(m_ContentEstimatedHeightPx);
        const Core::WindowGeometry::MinimumSizeChange change = minimumSizeChangeFor(m_GrowMinimumSize, growMinimum);
        m_GrowMinimumSize = growMinimum;
        m_Host->setMinimumWindowSize(baseMinimum.width, baseMinimum.height, change);
    }
}

void ShellLayer::applyContentMinimumSize(float widthPx, float heightPx, float estimatedHeightPx)
{
    // With the custom title bar, it owns the minimum: hand it over, it re-derives the minimum every
    // frame and calls SDL only on a change. Otherwise apply it here when the whole-pixel width moves.
    if (m_TitleBar != nullptr)
    {
        m_TitleBar->setContentMinimumSize(widthPx, heightPx, estimatedHeightPx);
        return;
    }
    const auto toWholePx = [](const float px)
    {
        // NaN fails both comparisons in std::clamp and would pass straight through: treat it as unknown.
        return std::isfinite(px) ? static_cast<int>(std::ceil(std::clamp(px, 0.0F, static_cast<float>(Core::WINDOW_MAX_DIMENSION)))) : 0;
    };
    const int wholeWidth = toWholePx(widthPx);
    const int wholeHeight = toWholePx(heightPx);
    const int wholeEstimatedHeight = toWholePx(estimatedHeightPx);
    if (wholeWidth != m_ContentMinimumWidthPx || wholeHeight != m_ContentMinimumHeightPx ||
        wholeEstimatedHeight != m_ContentEstimatedHeightPx)
    {
        m_ContentMinimumWidthPx = wholeWidth;
        m_ContentMinimumHeightPx = wholeHeight;
        m_ContentEstimatedHeightPx = wholeEstimatedHeight;
        applyBaseMinimumWindowSize();
    }
}

void ShellLayer::prepareForExit()
{
    // Once: on AppExitingEvent, which Application::detachAllLayers() raises before any layer detaches, or else
    // here at onDetach() (a test detaching the layer directly).
    if (m_ExitPrepared)
    {
        return;
    }
    m_ExitPrepared = true;

    // Save user configuration
    auto& config = UserConfig::get();
    config.captureFromApplication();

    // Capture the window's normal (restored) geometry plus whether it is maximized. While it is
    // maximized its live size and position are the maximized ones; saving those made them the
    // restore target on the next launch, so Restore did nothing (#1121). When the normal rectangle
    // is unknown (maximized by the OS/compositor rather than by Window::maximize()), the geometry
    // saved last time is kept. The normal scale is, for a maximized window, the one captured with
    // its restore rectangle, not the live maximized one (#1168). With TASKSMACK_WINDOW set (#1453)
    // none of it is captured, so a measurement run leaves the saved geometry as it was.
    auto& settings = config.settings();
    WindowOverride::captureWindowGeometry(settings, m_Host->captureWindow(), WindowOverride::active());

    // Column widths, order and sort of the Processes table (#952). Empty means the table was never
    // drawn this session, so whatever was loaded is kept.
    if (std::string layout = m_Panels.captureProcessTableLayout(); !layout.empty())
    {
        settings.processTableLayout = std::move(layout);
    }

    // Everything read from the window is captured above, so the window goes now (#4590): stopping the panels
    // joins their workers, which can take seconds, and with the event loop already gone a window still on the
    // screen couldn't answer the window system, which on Windows marked it Not Responding until the app closed.
    if (m_Host->hasWindow())
    {
        m_Host->hideWindowForExit();
    }
}

void ShellLayer::onDetach()
{
    // Normally done already, at AppExitingEvent (#4590).
    prepareForExit();
    auto& config = UserConfig::get();

    // Stop the panels first: their samplers are torn down in order before the save, and anything
    // a panel writes back into the settings on detach is included in it (#1124, #1177).
    const auto panelsStopping = std::chrono::steady_clock::now();
    m_Tabs.onDetach();
    // How long the panels took to stop, the part of the exit the user used to wait on (#4590).
    spdlog::info("Exit: the panels stopped in {} ms",
                 std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - panelsStopping).count());
    // Nothing points into the tab labels once detached (#4417): a later onAttach() builds them, and the minimum labels
    // into them, again. And that attach's detach prepares the exit again: it reads the window and the table then.
    m_TabBarMinimumLabels.clear();
    m_SystemTabLabelBuilt = false;
    m_ExitPrepared = false;

    // Synchronous, as nothing draws after it. save() first waits for a background save still in
    // flight or queued (a click just before exit), then writes these settings over it: nothing is
    // lost, and the last state wins (#2916).
    config.save();

    // TASKSMACK_RENDER_METRICS (#2923): the overlay's CSV -- the last completed frame's rows, the bytes its
    // Copy CSV button puts on the clipboard -- to the named file, here with the config save: the one
    // place the UI thread writes a file, at exit, when no frame waits on it.
    if (const std::optional<std::filesystem::path>& csvPath = RenderMetricsOverride::active(); csvPath.has_value())
    {
        const std::string csv = UI::RenderMetrics::get().toCsv();
        if (const auto written = RenderMetricsOverride::writeCsv(*csvPath, csv); written.has_value())
        {
            spdlog::info("{}: Render Metrics CSV written: {} ({} rows)",
                         RenderMetricsOverride::ENV_VAR,
                         Core::pathToUtf8(*csvPath),
                         RenderMetricsOverride::csvRowCount(csv));
        }
        else
        {
            spdlog::error("{}: {}", RenderMetricsOverride::ENV_VAR, written.error());
        }
    }
    spdlog::info("ShellLayer detached");
}

void ShellLayer::onEvent(Core::Event& event)
{
    // A request to see a process's details, from the Processes table's row menu (#1209): the
    // selection itself travels as the ProcessSelectedEvent raised before it.
    Core::EventDispatcher dispatcher(event);
    dispatcher.dispatch<Core::ShowProcessDetailsEvent>(
        [this](Core::ShowProcessDetailsEvent& e)
        {
            if (e.bringForward())
            {
                m_ShowDetailsTabRequested = true;
            }
            return false; // Process Details picks the tab it names from the same event
        });
    // A request to see a service, from Process Details' Services section (#1886): the Services panel
    // selects it from the same event.
    dispatcher.dispatch<Core::ShowServiceEvent>(
        [this](Core::ShowServiceEvent& /*e*/)
        {
            m_ShowServicesTabRequested = true;
            return false;
        });
    // The status bar says how often TaskSmack updates (#1200): the refresh rate every sampler follows.
    dispatcher.dispatch<Core::RefreshRateChangedEvent>(
        [this](Core::RefreshRateChangedEvent& e)
        {
            m_RefreshIntervalMs = e.getIntervalMs();
            return false;
        });
    // The Alerts dialog (#5170), from F3, the title bar's warning button and the status bar's alerts button: it opens on the
    // stored settings, read from memory.
    dispatcher.dispatch<Core::OpenAlertsEvent>(
        [this](Core::OpenAlertsEvent& /*e*/)
        {
            AlertsDialog::requestOpen(m_AlertsDialog, UserConfig::get().settings());
            return false;
        });
    // TASKSMACK_DEMO's close=dialog (#2827) closes the Alerts dialog as Cancel does.
    dispatcher.dispatch<Core::CloseDialogEvent>(
        [this](Core::CloseDialogEvent& /*e*/)
        {
            m_AlertsDialog.closeRequested = true;
            return false;
        });
    // Settings' Check now (#3093): the next update starts the check.
    dispatcher.dispatch<Core::CheckForUpdatesEvent>(
        [this](Core::CheckForUpdatesEvent& /*e*/)
        {
            m_Updates.checkNow();
            return false;
        });
    // The title bar's active update button (#3373): the newer release's page, as the status bar's notice
    // opens it -- in the browser, on a worker (#3155); a second click while it opens is ignored.
    dispatcher.dispatch<Core::OpenUpdatePageEvent>(
        [this](Core::OpenUpdatePageEvent& /*e*/)
        {
            if (m_UpdateButton.active && !m_UpdateButton.url.empty() &&
                m_UpdateLinkOpen.start(m_OpenUpdateLink(m_UpdateButton.url), m_UpdateButton.url))
            {
                m_UpdateOpenFromTitleBar = true; // withheld, it is named under the bar (#3917)
            }
            return false;
        });

    // The app is exiting (#4590): save what's read from the window and hide it, before any layer detaches. Not
    // handled, so the panels below still hear it and start stopping their samplers.
    dispatcher.dispatch<Core::AppExitingEvent>(
        [this](Core::AppExitingEvent& /*e*/)
        {
            prepareForExit();
            return false;
        });

    // Forward events to all panels; each handles the settings events it needs itself
    m_Tabs.onEvent(event);
}

void ShellLayer::onSDLEvent(SDL_Event* event)
{
    // A display changed mode or its work area moved -- possibly the same display, at the same scale --
    // so re-read the usable bounds the native-decorated minimum is capped to on the next update, as
    // TitleBarLayer does for the borderless bar (#1207).
    if (event != nullptr && invalidatesUsableBounds(event->type))
    {
        m_MinimumSizeDisplayId = 0;
    }
    // The focus going is passed on as it happens, not at the next frame (#5289): frames can pause while events still come
    // (graphics recovery, a long frame), and a banner ending in that gap would otherwise count as seen. SDL updates the
    // window's focus before it sends the event, so the host's answer is already the new one. A gain waits for onUpdate(),
    // where it also says the alerts are seen: late, that only keeps an icon a moment longer.
    if (event != nullptr && event->type == SDL_EVENT_WINDOW_FOCUS_LOST && m_HadInputFocus && !m_Host->windowHasInputFocus())
    {
        m_HadInputFocus = false;
        m_Panels.alertWindowFocusChanged(false);
    }
}

void ShellLayer::onHiddenUpdate()
{
    // The alerts' notifications and the watched process's samples. Nothing else of onUpdate() has to happen without
    // frames (#3156): the startup settings and notice
    // wait for the first frame, which the loop always draws; the panels adopt the newest publication
    // when they next draw; and the rest follows input, which a hidden window doesn't get.
    m_Panels.updateWhileHidden();
    // A hidden window's alerts aren't seen, whatever SDL says of its focus: a window minimized while it had the focus can
    // come here before onUpdate() sees the focus go, and turning the display off hides it with SDL's focus left set.
    // Restoring it to the front must still count as gaining it, so an alert that came while it was hidden is seen then
    // (#5240), and the notifier must not keep "focused" while the window is away: an alert's banner ending now is one the
    // user has not seen (#5289).
    if (m_HadInputFocus)
    {
        m_HadInputFocus = false;
        m_Panels.alertWindowFocusChanged(false);
    }
}

void ShellLayer::onUpdate(float deltaTime)
{
    // Publish the loaded settings on the first update, after all layers are stacked, through the
    // same events the Settings dialog raises when they change (#1079). Panels start from the
    // SamplingConfig defaults and take their configured values from these.
    if (m_PendingStartupSettings)
    {
        m_PendingStartupSettings = false;
        ShellPanels::raiseStartupSettings([this](Core::Event& event) { m_Host->raiseEvent(event); });
    }

    // "TaskSmack (Administrator)" while the session is (#2728), as the access chip says; set only when that
    // changes.
    if (m_Panels.processesFirstSnapshotAdopted())
    {
        const bool administrator = isAdministratorSession(m_Panels.processCapabilities());
        if (m_TitleSaysAdministrator != administrator)
        {
            m_TitleSaysAdministrator = administrator;
            m_Host->setWindowTitle(administrator ? "TaskSmack (Administrator)" : "TaskSmack");
        }
    }

    // Dispatch the startup privilege notice on the first update after the process probe's first
    // generation (#2731), with all layers stacked: that generation says whether the probe runs with
    // reduced privileges, which onAttach() could not know.
    if (m_PendingPrivilegeNotice && m_Panels.processesFirstSnapshotAdopted())
    {
        m_PendingPrivilegeNotice = false;
        if (const Platform::ProcessCapabilities capabilities = m_Panels.processCapabilities(); capabilities.hasReducedPrivileges)
        {
            Core::OpenElevationNoticeEvent evt(capabilities.missingPrivileges);
            m_Host->raiseEvent(evt);
        }
    }

    // The user coming to TaskSmack's window has seen its alerts, so a notification Windows keeps for them can go (#5240).
    // Only on the change: it posts to the notifier's thread, which needn't hear it every frame.
    if (const bool focused = m_Host->windowHasInputFocus(); focused != m_HadInputFocus)
    {
        m_HadInputFocus = focused;
        // First, so a banner that ends after the seen() below, or any time while focused, takes its icon away (#5289).
        m_Panels.alertWindowFocusChanged(focused);
        if (focused)
        {
            m_Panels.alertNotificationsSeen();
        }
    }

    // The frame's real duration, not deltaTime: deltaTime is capped at 0.1 s for animation, which made a
    // 6.7 FPS stall read "10.0 FPS (100.00 ms)" (#1152).
    m_FpsCounter.update(UI::Format::toFloatNarrow(m_Host->lastFrameIntervalSeconds()));

    // With native decorations, follow a display-scale change (#943), or a move to another display,
    // whose usable bounds the minimum is capped to (#1207). Not with the borderless title bar:
    // TitleBarLayer re-derives a wider minimum from the scale every frame, and re-applying the base
    // here would overwrite it.
    if (!m_Host->isBorderless() && (UI::displayScaleChanged(m_MinimumSizeDisplayScale, UI::Theme::get().displayScale()) ||
                                    m_Host->displayId() != m_MinimumSizeDisplayId))
    {
        applyBaseMinimumWindowSize();
    }

    // Update panels
    m_Tabs.onUpdate(deltaTime);

    // The hand-offs between the panels: capabilities, the selection count, Process Details' new
    // samples and the Services sampler's background demand (ShellPanels::update(), #2136).
    m_Panels.update(deltaTime);

    // The system tab's label takes the hostname when the System panel's first sample brings it (#2731).
    updateSystemTabLabel();

    // Rebuild the cached details tab label only when its text actually changes. Rebuilding on
    // every frame would allocate three std::string objects per frame at 60 fps; comparing the
    // panel's label against the cached text allocates nothing.
    //
    // Keyed on the text itself, not on the selection's identity. Identity is the wrong key: the
    // label also changes when nothing about the selection does -- most simply when the selected
    // process's first snapshot arrives a frame after the selection, which used to leave the tab
    // titled "Select a process" for as long as that process stayed selected.
    //
    // The cache builds the new label before it records the text it was built from, so a throw while
    // building leaves the old label and text together and the next frame tries again.
    m_DetailsTabLabel.get(m_ProcessDetailsPanel.tabLabel(), makeDetailsTabLabel);

    // Handle keyboard shortcuts for font size
    const ImGuiIO& io = ImGui::GetIO();
    if (io.KeyCtrl && !io.KeyShift && !io.KeyAlt)
    {
        // Theme steps a point up or down (#3375); changeFontSize() then records it in the settings (#1076).
        auto& theme = UI::Theme::get();
        const bool grow = ImGui::IsKeyPressed(ImGuiKey_Equal) || ImGui::IsKeyPressed(ImGuiKey_KeypadAdd);
        const bool shrink = ImGui::IsKeyPressed(ImGuiKey_Minus) || ImGui::IsKeyPressed(ImGuiKey_KeypadSubtract);
        if ((grow && theme.increaseFontSize()) || (shrink && theme.decreaseFontSize()))
        {
            changeFontSize(theme.fontPointSize());
        }
    }

    // The status bar's text (#1200), rebuilt only when what it says changes: the process count moves
    // once a sample at most, the interval only from Settings.
    // From the generation ProcessesPanel adopted this update: no lock in the render path.
    const std::size_t processCount = m_Panels.adoptedProcessCount();
    if (processCount != m_StatusProcessCount)
    {
        // Each segment leads with an icon (#977); the fitting below measures the whole string, icon included.
        m_StatusProcessText = ICON_FA_LIST "  " + StatusBarText::processCountText(processCount);
        m_StatusProcessCount = processCount;
    }
    if (m_RefreshIntervalMs != m_StatusIntervalMs)
    {
        // No interval yet reads as no segment at all (empty), so the icon goes on only when there is text.
        const std::string intervalText = StatusBarText::updateIntervalText(m_RefreshIntervalMs);
        m_StatusIntervalText = intervalText.empty() ? std::string{} : ICON_FA_ARROWS_ROTATE "  " + intervalText;
        m_StatusIntervalMs = m_RefreshIntervalMs;
    }

    updateUpdateCheck();

    // Ctrl+Shift+M: toggle the Render Metrics overlay (per-chart vertex count and CPU cost)
    if (io.KeyCtrl && io.KeyShift && !io.KeyAlt && ImGui::IsKeyPressed(ImGuiKey_M, false))
    {
        m_ShowRenderMetrics = !m_ShowRenderMetrics;
    }
    // Sync capture state before any charts render this frame; renderOverlay runs at the
    // end of onRender, so relying on it alone leaves capture one frame out of phase.
    UI::RenderMetrics::get().setEnabled(m_ShowRenderMetrics);
}

void ShellLayer::onRender()
{
    // Publish the previous frame's totals unconditionally, before any chart has a chance to
    // render this frame. Doing this here (not leaving it to record(), which only runs when a
    // chart actually renders) means a frame with zero chart activity still correctly publishes
    // an empty "last frame" instead of leaving the previous chart-bearing frame's totals in
    // place (see #875). Must run in onRender, not onUpdate: Application::run() calls onUpdate()
    // for every layer before onRender() for any layer, and ImGui::GetFrameCount() only advances
    // inside UILayer::onRender()'s call to ImGui::NewFrame() -- calling this from onUpdate reads
    // the *previous* frame's count, making it a no-op against the already-equal m_CurrentFrame
    // and silently reintroducing the exact bug this is meant to fix. This relies on UILayer
    // being pushed (and therefore rendered) before ShellLayer -- see main.cpp's pushLayer order.
    UI::RenderMetrics::get().beginFrame(ImGui::GetFrameCount());

    // The function keys, read once. F1, F2, F3 and F10 act now; F5 and F9 depend on the tab on show, so
    // they wait for the tab bar to take this frame's tab click (#170).
    const KeyboardShortcuts::ShortcutAction shortcut = KeyboardInput::pollFunctionKeys();
    handleGlobalShortcut(shortcut);

    const ImGuiViewport* viewport = ImGui::GetMainViewport();

    // Get dynamic title bar height (matches tab bars). Zero when native OS decorations are in
    // use instead of the custom title bar (see #745) -- TitleBarLayer isn't pushed in that case.
    const float titleBarHeight = m_Host->isBorderless() ? m_Host->titleBarHeight() : 0.0F;

    // Calculate status bar height
    const float statusBarHeight = ImGui::GetFrameHeight() + (ImGui::GetStyle().WindowPadding.y * 2.0F);

    // Create fullscreen window that covers the viewport minus title bar and status bar
    ImGui::SetNextWindowPos(ImVec2(viewport->WorkPos.x, viewport->WorkPos.y + titleBarHeight));
    ImGui::SetNextWindowSize(ImVec2(viewport->WorkSize.x, viewport->WorkSize.y - statusBarHeight - titleBarHeight));
    ImGui::SetNextWindowViewport(viewport->ID);

    // Deliberately without ImGuiWindowFlags_NoSavedSettings. A table inherits that flag from its
    // top-level window, and with it ImGui neither records nor restores the table's column layout --
    // which is what stopped the Processes table's widths and order surviving a restart (#952).
    // Nothing of this window's own is persisted as a result: its position and size are set every
    // frame above, and ImGui's ini file is disabled, so its settings entry only ever lives in memory.
    const ImGuiWindowFlags windowFlags = ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoResize |
                                         ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoBringToFrontOnFocus | ImGuiWindowFlags_NoNavFocus |
                                         ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse;

    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0F);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0F);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0F, 0.0F));

    if (ImGui::Begin("##MainWindow", nullptr, windowFlags))
    {
        ImGui::PopStyleVar(3);

        renderTabBar();
        // After the tab bar, before the tabs draw: F5 and F9 go to the tab drawn this frame, and its
        // render takes the request in this same frame.
        handleTabShortcut(shortcut);
        // This window has no padding, so the cursor now sits exactly the main tab strip's height down.
        const float mainTabsHeight = ImGui::GetCursorPosY();

        // Render content area with padding. Authored at the reference configuration and scaled
        // like the style it overrides, so the gutter keeps its proportion to the text (#971).
        const float styleScale = UI::Theme::get().styleScale();
        const float contentPaddingH = ShellMetrics::CONTENT_PADDING_H * styleScale;
        const float contentPaddingV = ShellMetrics::CONTENT_PADDING_V * styleScale;

        // Add padding by using a child window with border that provides internal padding
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(contentPaddingH, contentPaddingV));

        // Let ImGui own child sizing so each panel can consume full available height without
        // shell-level scrollbar reservations that affect non-process tabs.
        if (ImGui::BeginChild("##ContentArea", ImVec2(0.0F, 0.0F), ImGuiChildFlags_AlwaysUseWindowPadding))
        {
            m_Tabs.renderContent();
        }
        ImGui::EndChild();
        ImGui::PopStyleVar();

        // The window may not be narrower than the panels' content: the Processes toolbar row, or the
        // Overview's NowBar column beside MIN_PLOT_WIDTH_EM of plot (#1207). Nor shorter than the
        // title bar, the tab strips, one chart at its minimum height and the status bar (#1278).
        // Measured with the body font, after the panels have drawn with it -- so the tab on show has
        // measured its first chart at this frame's width (#1370 review); a few text measurements a frame.
        const ImGuiStyle& style = ImGui::GetStyle();
        const float fontSize = ImGui::GetFontSize();
        const float plotMinHeight = std::floor(UI::Widgets::historyPlotMinHeight(fontSize, UI::chartEmPx()));
        // The tallest tab's lead-in and first chart, at its floor (UI/HistoryPlotHeight.h): estimated
        // from the style -- the tab bodies draw with the theme's FramePadding (TabContentScope), which
        // is what is pushed here, outside the tab bars -- or as the tabs last measured it, which also
        // counts a value strip wrapped onto extra rows at this width. Only measurements taken at this
        // window width and font size count: a hidden tab's goes stale when either changes (#1370 review).
        const float estimatedFirstChartBlock = computeTallestFirstChartBlock({
            .textLineWithSpacingPx = ImGui::GetTextLineHeightWithSpacing(),
            .frameHeightWithSpacingPx = ImGui::GetFrameHeightWithSpacing(),
            .itemSpacingYPx = style.ItemSpacing.y,
            .cellPaddingYPx = style.CellPadding.y,
            .plotMinHeightPx = plotMinHeight,
        });
        const auto contentHeightFor = [&](const float firstChartBudget)
        {
            return computeContentMinimumHeight({
                .titleBarPx = titleBarHeight,
                .mainTabsPx = mainTabsHeight,
                // As the panels draw them: a tab bar at SUB_TAB_PADDING_Y, then the item spacing below it.
                .subTabsPx = fontSize + (ShellMetrics::SUB_TAB_PADDING_Y * styleScale * 2.0F) + style.ItemSpacing.y,
                .chartPx = firstChartBudget,
                .statusBarPx = statusBarHeight,
                .chromePx = contentPaddingV * 2.0F,
            });
        };
        // Nor narrower than the main tab bar with every tab whole, inside its insets (#1939): measured
        // from fixed labels, so like the panels' width it moves only with the font and the scale.
        const float mainTabBarWidth = MainTabBarView::measureWidth(m_TabBarMinimumLabels);
        // Also from the estimate alone: the tab-independent height, whose changes (font, scale) may
        // grow the window, where a tab's measurement may not (#1945).
        applyContentMinimumSize(std::max(computeContentMinimumWidth(ShellPanels::processesToolbarMinimumWidth(),
                                                                    m_Panels.overviewNowBarColumnWidth(),
                                                                    fontSize,
                                                                    (contentPaddingH * 2.0F) + style.ScrollbarSize),
                                         mainTabBarWidth),
                                contentHeightFor(computeFirstChartBudget(
                                    estimatedFirstChartBlock, m_Panels.firstChartNonPlotHeight(viewport->Size.x, fontSize), plotMinHeight)),
                                contentHeightFor(computeFirstChartBudget(estimatedFirstChartBlock, 0.0F, plotMinHeight)));
    }
    else
    {
        ImGui::PopStyleVar(3);
    }
    ImGui::End();

    renderStatusBar();
    renderUpdateWithheld(titleBarHeight); // after the status bar's poll(), which sets withheld()

    UI::RenderMetrics::get().renderOverlay(&m_ShowRenderMetrics);

    // A shortcut request no render took this frame is dropped, never kept for a later one (#170).
    m_Panels.expireProcessesFrameRequests();
    m_ProcessDetailsPanel.expireFrameRequests();
}

void ShellLayer::handleGlobalShortcut(KeyboardShortcuts::ShortcutAction action)
{
    // KeyboardInput::pollFunctionKeys() already returns None while a text field has the keyboard, a
    // popup or modal (Settings, About, a confirm, a menu) is open, or a modifier is held.
    using KeyboardShortcuts::ShortcutAction;
    switch (action)
    {
    case ShortcutAction::ShowHelp:
    {
        // The Help window (#172); About is reached from its footer and from Settings.
        Core::OpenHelpEvent event;
        m_Host->raiseEvent(event);
        break;
    }
    case ShortcutAction::OpenSettings:
    {
        Core::OpenSettingsEvent event;
        m_Host->raiseEvent(event);
        break;
    }
    case ShortcutAction::OpenAlerts:
    {
        Core::OpenAlertsEvent event; // #5170
        m_Host->raiseEvent(event);
        break;
    }
    case ShortcutAction::ToggleTreeView:
    case ShortcutAction::SortMenu:
    case ShortcutAction::RaisePriority:
    case ShortcutAction::LowerPriority:
    case ShortcutAction::KillSelected:
        break; // Tab-sensitive: handleTabShortcut(), after the tab bar
    case ShortcutAction::Quit:
        // The title bar Close button's path: a close request, vetoable, and onDetach() saves settings.
        m_Host->requestClose();
        break;
    case ShortcutAction::None:
        break;
    }
}

void ShellLayer::handleTabShortcut(KeyboardShortcuts::ShortcutAction action)
{
    // F5 only where the table is on screen (a hidden view change would be a surprise later); F9 to the
    // panel showing the selection, which opens its own confirm dialog -- neither kills without the
    // dialog's own Kill button. The request is taken by that panel's render this frame.
    switch (KeyboardShortcuts::tabShortcutTarget(action, m_Tabs.activeTab().id))
    {
    case KeyboardShortcuts::ShortcutTarget::Processes:
        if (action == KeyboardShortcuts::ShortcutAction::ToggleTreeView)
        {
            m_Panels.toggleProcessesTreeView();
        }
        else if (action == KeyboardShortcuts::ShortcutAction::SortMenu)
        {
            m_Panels.requestProcessSortMenu();
        }
        else if (action == KeyboardShortcuts::ShortcutAction::RaisePriority)
        {
            m_Panels.requestProcessPriorityStep(NiceStep::Direction::Raise);
        }
        else if (action == KeyboardShortcuts::ShortcutAction::LowerPriority)
        {
            m_Panels.requestProcessPriorityStep(NiceStep::Direction::Lower);
        }
        else
        {
            m_Panels.requestKillSelectedProcesses();
        }
        break;
    case KeyboardShortcuts::ShortcutTarget::ProcessDetails:
        m_ProcessDetailsPanel.requestKillSelected();
        break;
    case KeyboardShortcuts::ShortcutTarget::None:
        break;
    }
}

void ShellLayer::updateDetailsTabIcon()
{
    m_DetailsTabIcon = ImTextureID_Invalid;
    ProcessIconView& icons = m_Panels.processIconView();
    icons.setEnabled(UserConfig::get().settings().showProcessIcons);
    const Domain::ProcessSnapshot* shown = m_ProcessDetailsPanel.displayedSnapshot();
    if (shown == nullptr || !icons.enabled())
    {
        return;
    }
    icons.beginFrame();
    const ImTextureID texture = icons.textureFor(*shown);
    // A program without an icon (or one still loading) keeps the tab's own glyph.
    const float spaceWidth = ImGui::CalcTextSize(" ").x;
    if (texture == ImTextureID_Invalid || spaceWidth <= 0.0F)
    {
        return;
    }
    // Spaces as wide as the icon at least: the label's text starts after them, and the icon is drawn
    // over them (MainTabBarView).
    const auto spaces = static_cast<std::size_t>(std::ceil(icons.iconSize() / spaceWidth));
    if (spaces != m_DetailsTabIconSpaces)
    {
        m_DetailsTabIconLabel = {};
        m_DetailsTabIconSpaces = spaces;
    }
    m_DetailsTabIconLabel.get(m_ProcessDetailsPanel.tabLabel(),
                              [spaces](std::string_view text)
                              { return TabLabel::make(std::string(spaces, ' '), text, TabLabel::PROCESS_DETAILS_TAB_ID); });
    m_DetailsTabIcon = texture;
    m_DetailsTabIconSize = icons.iconSize();
}

void ShellLayer::renderTabBar()
{
    // Track previous tab to emit change event if selection changes
    const auto* previousTab = &m_Tabs.activeTab();

    updateDetailsTabIcon();

    // TASKSMACK_TAB's tab (and TASKSMACK_DEMO's, #2827) is found by its registered id, not its position,
    // and asked for on every frame until BeginTabItem() reports it selected (#1575).
    m_TabBarItems.clear();
    for (const auto& tab : m_Tabs.tabs())
    {
        const bool details = tab.id == MainTab::ProcessDetails;
        m_TabBarItems.push_back({
            .label = tab.label(),
            .selectRequested = (m_ShowDetailsTabRequested && details) || (m_ShowServicesTabRequested && tab.id == MainTab::Services) ||
                               m_StartupTab.wantsSelected(tab.id) || m_DemoTab.wantsSelected(tab.id),
            .icon = details ? m_DetailsTabIcon : ImTextureID_Invalid,
            .iconSize = details ? m_DetailsTabIconSize : 0.0F,
        });
    }
    const MainTabBarView::Result bar = MainTabBarView::render(m_TabBarItems);
    if (!bar.drawn)
    {
        return;
    }

    std::size_t index = 0;
    for (const auto& tab : m_Tabs.tabs())
    {
        m_StartupTab.onTabSubmitted(tab.id, bar.selected == index);
        m_DemoTab.onTabSubmitted(tab.id, bar.selected == index);
        ++index;
    }
    if (bar.selected.has_value())
    {
        m_Tabs.select(*bar.selected);
    }
    m_ShowDetailsTabRequested = false;
    m_ShowServicesTabRequested = false;
    if (const std::optional<MainTab> dropped = m_StartupTab.onFrameEnd(); dropped.has_value())
    {
        spdlog::warn("{}: tab '{}' was not selected after {} frames; ignored",
                     SelectOverride::MAIN_TAB_ENV_VAR,
                     mainTabName(*dropped),
                     SelectOverride::MAX_MAIN_TAB_FRAMES);
    }
    if (const std::optional<MainTab> dropped = m_DemoTab.onFrameEnd(); dropped.has_value())
    {
        spdlog::warn(
            "Requested tab '{}' was not selected after {} frames; ignored", mainTabName(*dropped), SelectOverride::MAX_MAIN_TAB_FRAMES);
    }

    // Emit ActiveTabChangedEvent when tab selection changes
    if (previousTab != &m_Tabs.activeTab())
    {
        ActiveTabChangedEvent evt(m_Tabs.activeTab().id);
        m_Host->raiseEvent(evt);
    }
}

void ShellLayer::updateUpdateCheck()
{
    auto& config = UserConfig::get();
    Domain::UpdateCheck::Persisted& state = config.settings().updates;
    const bool checkChanged = m_Updates.update(state);
    if (checkChanged)
    {
        config.saveInBackground(); // the last check's time and what it saw, never written on this thread (#2916)
    }

    // The title bar's update button (#3373), decided again only when what it is decided from may have moved. The
    // title bar hears it in the UpdateCheckStatusEvent below (#4603).
    bool buttonChanged = false;
    if (const UpdateButtonKey key{.enabled = state.enabled, .checking = m_Updates.checking()}; checkChanged || m_UpdateButtonKey != key)
    {
        m_UpdateButtonKey = key;
        TitleBarButtons::UpdateButton button = m_Updates.titleBarButton(state);
        buttonChanged = button != m_UpdateButton;
        m_UpdateButton = std::move(button);
    }

    // The notice (a URL string and two version parses) is decided again only when the persisted fields it is decided
    // from move (#4382): Settings and the dismiss X change them outside a check, so they are compared each frame, which
    // allocates nothing. Its label is rebuilt only when what it offers changes.
    if (!m_UpdateNoticeKey.has_value() || m_UpdateNoticeKey->enabled != state.enabled ||
        m_UpdateNoticeKey->latestVersion != state.latestVersion || m_UpdateNoticeKey->latestUrl != state.latestUrl ||
        m_UpdateNoticeKey->dismissedVersion != state.dismissedVersion)
    {
        m_UpdateNoticeKey = UpdateNoticeKey{
            .enabled = state.enabled,
            .latestVersion = state.latestVersion,
            .latestUrl = state.latestUrl,
            .dismissedVersion = state.dismissedVersion,
        };
        m_UpdateNotice = m_Updates.notice(state);
        ++m_UpdateNoticeBuilds;
    }
    if (const std::optional<Domain::UpdateCheck::Notice>& notice = m_UpdateNotice; notice.has_value())
    {
        if (m_UpdateNoticeLabel.empty() || m_UpdateNoticeUrl != notice->url || m_UpdateNoticeVersion != notice->version)
        {
            m_UpdateNoticeLabel =
                std::string(ICON_FA_ARROW_UP "  ") + Domain::UpdateCheck::noticeText(notice->version) + StatusBarView::UPDATE_NOTICE_ID;
            m_UpdateNoticeUrl = notice->url;
            m_UpdateNoticeVersion = notice->version;
        }
    }
    else if (!m_UpdateNoticeLabel.empty())
    {
        m_UpdateNoticeLabel.clear();
        m_UpdateNoticeUrl.clear();
        m_UpdateNoticeVersion.clear();
    }

    // Settings' rows and Check now follow the checker, and the title bar its button: one event, raised only when
    // either changes (#4603). The summary (a std::format once a check has finished) is built only when what it is
    // built from moved (#3882).
    const bool offered = m_Updates.offered();
    const bool checking = m_Updates.checking();
    const std::uint64_t outcomeGeneration = m_Updates.outcomeGeneration();
    const bool statusMoved = !m_RaisedUpdateStatus.has_value() || m_RaisedUpdateStatus->offered != offered ||
                             m_RaisedUpdateStatus->checking != checking || m_RaisedUpdateStatus->outcomeGeneration != outcomeGeneration;
    if (!buttonChanged && !statusMoved)
    {
        return;
    }
    UpdateStatus status{
        .summary = statusMoved ? m_Updates.summary() : m_RaisedUpdateStatus->summary,
        .offered = offered,
        .checking = checking,
        .outcomeGeneration = outcomeGeneration,
    };
    if (buttonChanged || !m_RaisedUpdateStatus.has_value() || m_RaisedUpdateStatus->summary != status.summary ||
        m_RaisedUpdateStatus->offered != status.offered || m_RaisedUpdateStatus->checking != status.checking)
    {
        Core::UpdateCheckStatusEvent event(status.offered, status.checking, status.summary, m_UpdateButton);
        m_RaisedUpdateStatus = std::move(status);
        m_Host->raiseEvent(event);
    }
    else
    {
        m_RaisedUpdateStatus->outcomeGeneration = outcomeGeneration; // the same line again: not raised, nor rebuilt
    }
}

void ShellLayer::renderStatusBar()
{
    // Live, not a startup copy: a probe can withdraw a capability after the first sample (#1254).
    // ProcessesPanel keeps it with its cached snapshot generation, so reading it takes no lock.
    const Platform::ProcessCapabilities capabilities = m_Panels.processCapabilities();
    // When native OS decorations replace the custom title bar (see #745), its Settings/Help buttons
    // don't exist, so the status bar carries them.
    // Standard or Administrator (#2728): Administrator when nothing is limited (Linux: root, or every capability
    // granted; Windows: elevated). Standard's chip opens the startup notice, whose Restart as administrator...
    // is Windows' way to Administrator.
    const std::optional<StatusBarView::AccessChip> access = [&capabilities]
    {
        if (!isAdministratorSession(capabilities))
        {
            return StatusBarView::AccessChip::Standard;
        }
#ifdef __linux__
        // A capabilities session (the FAQ's setcap, #4766): Administrator, with a tooltip that says services still need
        // root.
        if (Platform::SessionUser::capabilitiesOnlySession())
        {
            return StatusBarView::AccessChip::Capabilities;
        }
#endif
        return StatusBarView::AccessChip::Administrator;
    }();
    // config.toml's problem (#4318): a load or a save on its worker may set or clear it; copied only when it changed.
    if (const std::uint64_t version = UserConfig::get().fileProblemVersion(); version != m_ConfigProblemVersion)
    {
        m_ConfigProblemVersion = version;
        m_ConfigProblem = UserConfig::get().fileProblem();
    }
    const std::shared_ptr<const Domain::AlertPublication> alerts = m_Panels.alerts();
    if (alerts->version != m_AlertsLabelVersion)
    {
        m_AlertsLabelVersion = alerts->version;
        m_AlertsLabel = AlertText::statusLabel(*alerts);
    }
    const StatusBarView::Action action = StatusBarView::render({
        .access = access,
        .networkCountersBlocked = capabilities.networkCountersBlocked,
        .configProblem = m_ConfigProblem,
        .alerts = m_AlertsLabel.empty() ? nullptr : m_AlertsLabel.c_str(),
        .alertActive = alerts->activeCount > 0,
        .processText = m_StatusProcessText,
        .intervalText = m_StatusIntervalText,
        .showControls = !m_Host->isBorderless(),
        .fps = m_ShowRenderMetrics ? std::optional<float>(m_FpsCounter.displayedFps()) : std::nullopt,
        .frameTimeSeconds = m_FpsCounter.displayedFrameTime(),
        .updateNotice = m_UpdateNoticeLabel.empty() ? nullptr : m_UpdateNoticeLabel.c_str(),
        .updateWithheld = m_UpdateLinkOpen.withheld(),
    });
    // A finished link open frees the notice for the next click.
    static_cast<void>(m_UpdateLinkOpen.poll());
    if (action == StatusBarView::Action::OpenUpdate && !m_UpdateLinkOpen.withheld().empty())
    {
        // An elevated TaskSmack didn't open it (#3658): the tooltip said so, and this click copies the link for the
        // user to open, on the UI thread, as ImGui's clipboard asks.
        UI::setClipboardUtf8(m_UpdateLinkOpen.withheld());
        m_UpdateLinkOpen.clearWithheld();
    }
    else if (action == StatusBarView::Action::OpenUpdate && !m_UpdateNoticeUrl.empty())
    {
        // In the browser, on a worker (#3155); a second click while it opens is ignored.
        if (m_UpdateLinkOpen.start(m_OpenUpdateLink(m_UpdateNoticeUrl), m_UpdateNoticeUrl))
        {
            m_UpdateOpenFromTitleBar = false; // withheld, the notice's own tooltip names it
        }
    }
    else if (action == StatusBarView::Action::DismissUpdate)
    {
        auto& config = UserConfig::get();
        if (UpdateChecker::dismiss(config.settings().updates))
        {
            config.saveInBackground();
        }
        m_UpdateNoticeLabel.clear(); // gone from this frame on
        m_UpdateNoticeUrl.clear();
        m_UpdateNoticeVersion.clear();
    }
    if (action == StatusBarView::Action::Settings)
    {
        Core::OpenSettingsEvent event;
        m_Host->raiseEvent(event);
    }
    else if (action == StatusBarView::Action::Help)
    {
        Core::OpenHelpEvent event;
        m_Host->raiseEvent(event);
    }
    else if (action == StatusBarView::Action::Alerts)
    {
        Core::OpenAlertsEvent event; // the same dialog as F3 and the title bar's button (#5170)
        m_Host->raiseEvent(event);
    }
    else if (action == StatusBarView::Action::Access)
    {
        // The startup notice again, whatever its "Don't show this again": the user asked for it.
        Core::OpenElevationNoticeEvent event(capabilities.missingPrivileges);
        m_Host->raiseEvent(event);
    }
    if (AlertsDialog::render(m_AlertsDialog, *alerts) == AlertsDialog::Action::Save)
    {
        // Only the alerts' fields are written, so nothing Settings saved is undone (#5170). ShellPanels hands them to the
        // monitor on its next update; the file is written on the settings worker (#2916). Every Save writes it, edits or
        // not, as Settings' does: a write that failed before is tried again, though the live settings already match.
        auto& config = UserConfig::get();
        if (AlertsDialog::apply(m_AlertsDialog, config.settings()))
        {
            spdlog::info("Alerts: settings changed");
        }
        config.saveInBackground();
    }
}

void ShellLayer::renderUpdateWithheld(float titleBarHeight)
{
    // The release page the title bar's update button didn't open (#3917, #3658): named under the bar's right end,
    // where the button is, with the Copy every withheld open has, until Close or the next open. The status bar's
    // notice can't be relied on to say it: it may be dismissed (the button stays lit) or left out of a narrow bar.
    const std::string& withheld = m_UpdateLinkOpen.withheld();
    if (!m_UpdateOpenFromTitleBar || withheld.empty())
    {
        return;
    }
    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    const float em = ImGui::GetFontSize();
    const float margin = em * 0.5F;
    ImGui::SetNextWindowPos(ImVec2(viewport->WorkPos.x + viewport->WorkSize.x - margin, viewport->WorkPos.y + titleBarHeight + margin),
                            ImGuiCond_Always,
                            ImVec2(1.0F, 0.0F));
    ImGui::SetNextWindowViewport(viewport->ID);
    const ImGuiWindowFlags flags = ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove |
                                   ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_AlwaysAutoResize;
    bool close = false;
    if (ImGui::Begin(UPDATE_WITHHELD_WINDOW, nullptr, flags))
    {
        // Wrapped at a fixed width: an auto-sized window has no edge of its own to wrap at.
        constexpr float WRAP_EM = 28.0F;
        ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + std::min(em * WRAP_EM, std::max(em, viewport->WorkSize.x - (em * 3.0F))));
        WithheldOpenNotice::draw(withheld);
        ImGui::PopTextWrapPos();
        ImGui::SameLine();
        close = ImGui::SmallButton(UPDATE_WITHHELD_CLOSE_LABEL);
    }
    ImGui::End();
    if (close)
    {
        m_UpdateLinkOpen.clearWithheld();
    }
}

} // namespace App
