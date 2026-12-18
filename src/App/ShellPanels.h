#pragma once

// The shell's panels and the wiring between them that does not touch the window (#2136): the
// crash history they share, the signed-in sessions' feed (#3377), the priority changes in flight that
// the Processes table and Process Details hold each other's priority controls by (#3467), the models
// handed from one panel to another, and the per-update hand-offs (capabilities, the selection count, Process Details' new
// samples, the Services sampler's background demand) and startup settings. ShellLayer adds the window,
// the tab bar, the status bar and input around it; the headless PGO training driver
// (src/Training/UiTrainingDriver.cpp) its own tab bar. One copy of the wiring, so training runs what
// the app runs: hand-copied, it had drifted (no service model, crash history, selection count,
// background demand or shared icon view).

#include "Platform/ProcessTypes.h"
#include "SelectOverride.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

namespace Core
{
class Event;
}

namespace Domain
{
class AlertMonitor;
struct AlertPublication;
} // namespace Domain

namespace Platform
{
class IDesktopNotifier;
}

namespace App
{

namespace NiceStep
{
enum class Direction : std::uint8_t; // NiceStep.h
}
class ProcessIconView;
struct ProcessesPanelPlatform; // PanelPlatformTypes.h

class ConnectionsPanel;
class Panel;
class ProcessDetailsPanel;
class ProcessesPanel;
class ServicesPanel;
class StartupPanel;
class SystemInfoPanel;
class SystemMetricsPanel;

// The panels live in ShellPanels.cpp (Impl), so this header pulls no panel header into the shell's includers: their
// translation units cost about 0.3 GB to compile, not 1.1-1.3 GB (#3717).
class ShellPanels
{
  public:
    /// The panels, with one icon cache for every tab's program icons (#1800): the Processes panel's.
    ShellPanels();
    /// Test seam (#5015): the Processes panel takes its probe and actions from @p makeProcessesPlatform at each attach
    /// and raises its events through @p raiseProcessesEvent (ProcessesPanel's own seams), where an empty one is the real
    /// platform's or the application's.
    ShellPanels(std::function<ProcessesPanelPlatform()> makeProcessesPlatform, std::function<void(Core::Event&)> raiseProcessesEvent);
    ~ShellPanels();

    ShellPanels(const ShellPanels&) = delete;
    ShellPanels& operator=(const ShellPanels&) = delete;
    ShellPanels(ShellPanels&&) = delete;
    ShellPanels& operator=(ShellPanels&&) = delete;

    [[nodiscard]] ProcessesPanel& processes() noexcept;
    [[nodiscard]] const ProcessesPanel& processes() const noexcept;
    [[nodiscard]] ProcessDetailsPanel& processDetails() noexcept;
    [[nodiscard]] SystemMetricsPanel& systemMetrics() noexcept;
    [[nodiscard]] ServicesPanel& services() noexcept;
    [[nodiscard]] StartupPanel& startup() noexcept;
    [[nodiscard]] ConnectionsPanel& connections() noexcept;
    [[nodiscard]] SystemInfoPanel& systemInfo() noexcept;

    /// In tab order: System, Processes, Process Details, Services, Startup, Connections, System Information.
    [[nodiscard]] std::array<Panel*, 7> inTabOrder() noexcept;

    // What the shell asks of the Processes and System panels, forwarded so that ShellLayer.cpp includes neither
    // panel's header: the two cost 0.7 GB of compile memory together (#3717). Each is the panel's method of the
    // same meaning.
    [[nodiscard]] bool processesFirstSnapshotAdopted() const noexcept;
    [[nodiscard]] Platform::ProcessCapabilities processCapabilities() const;
    [[nodiscard]] std::size_t adoptedProcessCount() const noexcept;
    [[nodiscard]] bool processesTreeViewEnabled() const noexcept;
    void toggleProcessesTreeView();
    [[nodiscard]] bool processesStartupSelectionPending() const noexcept;
    void requestStartupSelection(std::optional<SelectOverride::Target> target, bool showDetails);
    void requestProcessSelection(SelectOverride::Target target);
    [[nodiscard]] std::string captureProcessTableLayout() const;
    [[nodiscard]] ProcessIconView& processIconView() noexcept;
    void requestKillSelectedProcesses() noexcept;
    void requestProcessPriorityStep(NiceStep::Direction direction) noexcept;
    void requestProcessSortMenu() noexcept;
    void expireProcessesFrameRequests() noexcept;
    [[nodiscard]] const std::string& hostname() const;
    void requestMachineTab(SelectOverride::MachineTab tab) noexcept;
    [[nodiscard]] float overviewNowBarColumnWidth() const;
    [[nodiscard]] float firstChartNonPlotHeight(float windowWidth, float fontSize) const noexcept;
    /// ProcessesPanel::restoreTableLayout(): the Processes table's saved column layout, before it is first drawn.
    static void restoreProcessTableLayout(std::string_view layout);
    /// ProcessesPanel::measureToolbarMinimumWidth().
    [[nodiscard]] static float processesToolbarMinimumWidth();

    /// This session's alerts (#3078): AlertMonitor's published list, never null.
    [[nodiscard]] std::shared_ptr<const Domain::AlertPublication> alerts() const noexcept;
    /// AlertNotifications::seen(): the user has come to TaskSmack's window, so its alerts' notifications are seen (#5240).
    void alertNotificationsSeen() noexcept;
    /// AlertNotifications::windowFocusChanged(): the window gained or lost the input focus (#5289).
    void alertWindowFocusChanged(bool focused) noexcept;

    /// Test seams (#3078): what notifications are sent with from now on, and the monitor they are read from.
    void setDesktopNotifierForTesting(std::shared_ptr<Platform::IDesktopNotifier> notifier);
    [[nodiscard]] Domain::AlertMonitor& alertMonitorForTesting() noexcept;

    /// Before the panels attach: the recent crashes and hangs the System tab's reads fill and Process
    /// Details' Recent crashes line reads (#1675), so the System tab's model is built with them. Not in
    /// synthetic runs: their processes are made up, and a real crash list would match them by accident.
    void prepareAttach();

    /// After the panels attach: the process model shared with the System tab, the GPU model with the
    /// process model and the Processes table, and (not in synthetic runs) the Services tab's list with
    /// the process model and Process Details (#1880), then Process Details' first capabilities.
    void connectModels();

    /// Each update, after the panels' own onUpdate(): the startup Details tab (#1559), the process
    /// capabilities and accelerator (#1254, #1869), the selection count (#1926), the selected process's
    /// new samples into Process Details (#1098, #1172), and the Services sampler's background demand
    /// (#1880).
    void update(float deltaTime);

    /// On each wake of the frame loop while the window is hidden and draws no frames (#3156): only
    /// the desktop notifications of alerts that started (#3078), and the selected process's new samples
    /// into Process Details (ProcessDetailsPanel::takeSamples()), which the process model keeps for a few
    /// dozen generations. Every other hand-off follows what
    /// the user does in a frame, so it waits for the next one.
    void updateWhileHidden();

    /// Publishes the loaded refresh interval and history window through @p raise, as the first update
    /// does (#1079): the same events the Settings dialog raises, or the synthetic scenario's (#1413).
    static void raiseStartupSettings(const std::function<void(Core::Event&)>& raise);

  private:
    struct Impl;
    std::unique_ptr<Impl> m_Impl;
};

} // namespace App
