#pragma once

#include "App/KeyboardShortcuts.h"
#include "App/Panel.h"
#include "App/PanelPlatformTypes.h"
#include "App/Panels/ExitingProcessRows.h"
#include "App/Panels/FindHandlesDialog.h"
#include "App/Panels/NiceStep.h"
#include "App/Panels/PriorityChangesInFlight.h"
#include "App/Panels/ProcessActionRun.h"
#include "App/Panels/ProcessAffinityDialog.h"
#include "App/Panels/ProcessBatchAction.h"
#include "App/Panels/ProcessBatchIoPriorityDialog.h"
#include "App/Panels/ProcessBatchPriorityDialog.h"
#include "App/Panels/ProcessBatchRun.h"
#include "App/Panels/ProcessColumnAvailability.h"
#include "App/Panels/ProcessDetailsPanel_ActionHelpers.h"
#include "App/Panels/ProcessDisplayFreeze.h"
#include "App/Panels/ProcessDumpView.h"
#include "App/Panels/ProcessGrouping.h"
#include "App/Panels/ProcessIconView.h"
#include "App/Panels/ProcessPins.h"
#include "App/Panels/ProcessRowFormat.h"
#include "App/Panels/ProcessRowMeter.h"
#include "App/Panels/ProcessRowMeterView.h"
#include "App/Panels/ProcessSchedPolicyDialog.h"
#include "App/Panels/ProcessSelection.h"
#include "App/Panels/ProcessTableNavigation.h"
#include "App/Panels/ProcessTreeFlatten.h"
#include "App/Panels/ProcessWaitChainDialog.h"
#include "App/Panels/RefusalOffer.h"
#include "App/Panels/RunTaskDialog.h"
#include "App/Panels/StuckProcesses.h"
#include "App/Panels/UdpTraceSwitch.h"
#include "App/Panels/UserSessionsFeed.h"
#include "App/Panels/VirusTotalLookup.h"
#include "App/ProcessColumnConfig.h"
#include "App/SelectOverride.h"
#include "App/UdpCountingStatus.h"
#include "Core/Event.h"
#include "Domain/AlertMonitor.h"
#include "Domain/BackgroundSampler.h"
#include "Domain/PriorityConfig.h"
#include "Domain/ProcessModel.h"
#include "Domain/ProcessRowHistory.h"
#include "Domain/ProcessSnapshot.h"
#include "Domain/SamplingConfig.h"
#include "Domain/ThreadSafety.h"
#include "Domain/UsersModel.h"
#include "Platform/IHttpsClient.h"
#include "Platform/IProcessActions.h"
#include "Platform/IProcessIconSource.h"
#include "Platform/IProcessModules.h"
#include "Platform/IProcessOpenFiles.h"
#include "Platform/IProcessProbe.h"
#include "Platform/IUdpTrafficCollector.h"
#include "Platform/IUserSessions.h"
#include "Platform/ProcessTypes.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

struct ImFont; // Forward declaration for TextSizeCache

namespace Domain
{
class GPUModel;
} // namespace Domain

namespace App
{

/// Pulled in from ProcessRowFormat.h so existing bare references throughout this header and
/// ProcessesPanel.cpp keep compiling unchanged after the row-formatting logic moved to a
/// standalone, ImGui-free, unit-testable header (see ProcessRowFormat.h's doc comment).
using ProcessRowFormat::AlignedCellText;
using ProcessRowFormat::RowFormatCache;

/// Domain::Priority::getProcessPriorityLabel()'s complete fixed set of possible return values, taken
/// from Domain rather than duplicated here -- a hand-duplicated copy would silently drift (and make
/// TextSizeCache::priorityLabelWidth() fall back to a wrong width of 0, misplacing the cell) if
/// Domain ever renamed a label. Namespace-scope (not nested in ProcessesPanel) for the same reason as
/// AlignedCellText: both ProcessesPanel::TextSizeCache (header) and the free helper functions in
/// ProcessesPanel.cpp's anonymous namespace need to see it, and it must be visible wherever
/// TextSizeCache::priorityLabelWidths is sized.
inline constexpr auto PRIORITY_LABELS = Domain::Priority::PROCESS_PRIORITY_LABELS;

/// The font-measured widths the Processes table's per-column cell renderers read (#1382): each
/// decimal-aligned column's unit slot, the widest unit it can show as its cells print it (#1201),
/// and PRIORITY_LABELS' widths. Measured by ProcessesPanel::TextSizeCache::populate().
/// Namespace-scope, like PRIORITY_LABELS, so the renderers in ProcessesPanel.cpp's anonymous
/// namespace can take it.
struct ProcessCellWidths
{
    float unitBytes = 0.0F;       // " MiB", " GiB", etc.
    float unitBytesPerSec = 0.0F; // " MiB/s", " GiB/s", etc.
    float unitPower = 0.0F;       // " W", " mW", " µW"
    float unavailableText = 0.0F; // ProcessRowFormat::UNAVAILABLE_CELL_TEXT, for free-text cells (#1210)

    // Widths for PRIORITY_LABELS (Domain::Priority::getProcessPriorityLabel()'s fixed label set), in the
    // same order. That column isn't backed by RowFormatCache (it's a live std::string_view lookup,
    // not a per-row formatted string), so its width can't ride along with RowFormatCache's per-row
    // AlignedCellText widths -- cached here instead, alongside the other small fixed-string widths.
    std::array<float, PRIORITY_LABELS.size()> priorityLabels{};
    float widestPriorityLabel = 0.0F; // The Priority column's default width fits it (#1280)

    /// The cached width of one of Domain::Priority::getProcessPriorityLabel()'s fixed labels. Returns 0
    /// for any other string (getProcessPriorityLabel never returns anything else).
    [[nodiscard]] float priorityLabelWidth(std::string_view label) const noexcept
    {
        for (std::size_t i = 0; i < PRIORITY_LABELS.size(); ++i)
        {
            if (PRIORITY_LABELS[i] == label)
            {
                return priorityLabels[i];
            }
        }
        return 0.0F; // Unreachable in practice: getProcessPriorityLabel() only returns PRIORITY_LABELS entries.
    }
};

/// Panel for displaying and managing the process list.
/// Refresh cadence is driven by the main loop via onUpdate().
class ProcessesPanel : public Panel
{
  public:
    /// Tests (#3094): the client Look up on VirusTotal asks through, in place of the one onAttach() makes.
    void setLookupClient(std::shared_ptr<Platform::IHttpsClient> client)
    {
        m_LookupClient = std::move(client);
    }
    /// The probe and actions come from the synthetic scenario when TASKSMACK_SYNTHETIC selects one,
    /// else the platform's (Synthetic::makeProcessProbe(), makeProcessActions()).
    ProcessesPanel();

    /// Test seam (#1546): onAttach() takes its probe and actions from @p makePlatform instead (tests:
    /// mocks), with no synthetic scenario. The App layer stays the only place platform probes are made.
    explicit ProcessesPanel(std::function<ProcessesPanelPlatform()> makePlatform);

    /// Test seam (#1546): as above, and the events the panel raises (a selection, Details) go to
    /// @p raiseEvent instead of Core::Application, so selection can be driven without an Application.
    ProcessesPanel(std::function<ProcessesPanelPlatform()> makePlatform, std::function<void(Core::Event&)> raiseEvent);
    ~ProcessesPanel() override;

    ProcessesPanel(const ProcessesPanel&) = delete;
    ProcessesPanel& operator=(const ProcessesPanel&) = delete;
    ProcessesPanel(ProcessesPanel&&) = delete;
    ProcessesPanel& operator=(ProcessesPanel&&) = delete;

    /// Initialize the panel: makes the ProcessModel and starts its sampler, whose thread builds the
    /// platform (probe, actions, icons, UDP collector) and seeds the model (#2731). Returns without a
    /// probe call or a read: the table has no rows until onUpdate() adopts the seed.
    void onAttach() override;

    /// Waits until the sampler thread has built the platform and seeded the model, then adopts the
    /// platform and the seed generation as onUpdate() would (#2731). For tests, which used to find the
    /// seed in place when onAttach() returned; the app never waits. False on timeout, or before onAttach().
    [[nodiscard]] bool waitForFirstSample(std::chrono::milliseconds timeout = std::chrono::seconds(10));

    /// Whether a snapshot generation has been adopted yet: false until the first frame after the seed
    /// (#2731). Until then processCapabilities() is the defaults, so a reader that acts on them once at
    /// startup (the privilege notice) waits for this.
    [[nodiscard]] bool firstSnapshotAdopted() const noexcept
    {
        return m_CachedSnapshotVersion != std::numeric_limits<std::uint64_t>::max();
    }

    /// Cleanup (stops sampler).
    void onDetach() override;

    /// Adopts the sampler's newest publication and runs the per-frame bookkeeping. It never sets the
    /// sampling cadence: that is the Settings value alone (#2731).
    void onUpdate(float deltaTime) override;

    /// Render content only (for embedding in tab, without window wrapper).
    void renderContent() override;
    /// Handle application events (theme/font changes)
    void onEvent(Core::Event& event) override;

    /// The primary selected process's PID: the row last clicked or moved to, which Process Details
    /// shows. With several rows selected (#804) it is one of them; selectionCount() counts them all.
    /// @return Selected PID, or -1 if none selected.
    [[nodiscard]] std::int32_t selectedPid() const
    {
        return m_SelectedPid;
    }

    /// How many processes are selected in the table (#804): 0, 1, or more after a Ctrl/Shift+click or
    /// Ctrl+A. Selected processes that exit drop out.
    [[nodiscard]] std::size_t selectionCount() const noexcept
    {
        return m_Selection.size();
    }

    /// The interval the sampler runs at: the refresh setting from Settings, in every UI state (#2731);
    /// before onAttach(), the setting itself.
    [[nodiscard]] std::chrono::milliseconds samplingInterval() const;

    /// Get the process count.
    [[nodiscard]] size_t processCount() const;

    /// The process count of the snapshot generation this panel last adopted (in onUpdate()), for a
    /// per-frame reader such as the status bar (#1200): the adopted vector is immutable and owned
    /// here, so this takes no lock, unlike processCount(), which locks the model's mutex.
    [[nodiscard]] std::size_t adoptedProcessCount() const noexcept
    {
        return m_CachedRenderSnapshots->size();
    }

    /// The model's latest published snapshot of @p pid (Domain::ProcessModel::findSnapshot()), shared, not copied;
    /// nullptr if not found or detached.
    [[nodiscard]] std::shared_ptr<const Domain::ProcessSnapshot> findSnapshot(std::int32_t pid) const;

    /// The App group process @p pid, started at @p startTicks, is in within the table's latest generation, as
    /// Group: App puts it (#3457): its own app or the one it follows from a parent. For Process Details' App
    /// row, so it agrees with the table. Worked out once a generation, and once a selection; empty for a
    /// process the generation doesn't list.
    [[nodiscard]] const ProcessGrouping::AppMembership& appMembership(std::int32_t pid, std::uint64_t startTicks);

    /// Have the process model keep a sample of process @p pid from every generation it publishes
    /// (Domain::ProcessModel::watchProcess()). pid <= 0 stops watching.
    void watchProcess(std::int32_t pid);

    /// The test hook's startup selection (#1559, App/SelectOverride.h): the first snapshot that holds
    /// @p target's process selects it like a click and, with @p showDetails, opens Process Details.
    /// Set once by ShellLayer.
    void requestStartupSelection(std::optional<SelectOverride::Target> target, bool showDetails);

    /// A selection asked for while running (TASKSMACK_DEMO's select=, #2827): the first snapshot that
    /// holds @p target's process selects it like a click, as the startup selection does, but Process
    /// Details is not brought forward and startupSelectionPending() does not count it, so the screenshot
    /// hook never waits for it. A new request replaces one still waiting for its process.
    void requestSelection(SelectOverride::Target target);

    /// Whether the startup selection is still waiting for its process: false once it fired or gave
    /// up, and when there was none (#2827).
    [[nodiscard]] bool startupSelectionPending() const noexcept
    {
        return m_StartupSelection.pending();
    }

    /// The watched process's samples newer than @p lastSeenVersion, oldest first, appended to
    /// @p outSamples; see Domain::ProcessModel::watchedSamplesSince(). Like findSnapshot(), this
    /// bypasses the render cache, so it follows every publish whichever tab is showing.
    [[nodiscard]] bool watchedSamplesSince(std::uint64_t lastSeenVersion, std::vector<Domain::ProcessSample>& outSamples) const;

    /// Get column settings (for persistence)
    [[nodiscard]] const ProcessColumnSettings& columnSettings() const
    {
        return m_ColumnSettings;
    }

    /// What the table is grouped by (#3068); on Windows, Unit needs the service list (#3386).
    [[nodiscard]] ProcessGrouping::GroupBy groupBy() const noexcept
    {
        return m_GroupBy;
    }

    /// Set the refresh interval the sampler runs at. It is the Settings value, whatever the UI state
    /// (#2731): no tab change, resize, move or minimize rescales or pauses it.
    void setSamplingInterval(std::chrono::milliseconds interval, bool forceSample = true);

    /// Request an immediate refresh.
    void requestRefresh();

    /// Hands a saved column layout (widths, order, sort) back to ImGui. Call before the table is
    /// first rendered; the text is filtered first, so anything that is not a table layout is
    /// ignored. See ProcessTableSettings.h (#952).
    static void restoreTableLayout(std::string_view stored);

    /// The table's current column layout as text for the config, or empty if the table has not been
    /// rendered this session (in which case the caller should keep whatever it already has).
    [[nodiscard]] std::string captureTableLayout() const;

    /// The process model this panel owns, null before onAttach() and after onDetach(). Other panels
    /// should keep it as a weak_ptr, so they never outlive it (#1176).
    [[nodiscard]] std::shared_ptr<Domain::ProcessModel> processModel() const
    {
        return m_ProcessModel;
    }

    /// The process icons (#1800), shared with the Process Details tab, which ShellLayer draws, and
    /// with the Services and Startup tabs (one cache and texture set for every tab).
    [[nodiscard]] ProcessIconView& iconView() noexcept
    {
        return m_IconView;
    }

    /// Narrowest the toolbar row (filter, clear button, the paused indicator's icon-only form (#928),
    /// process count or a row action's result, the Columns button and the List | Tree control) can be
    /// without overlapping, at the current font and style, for the window's content minimum (#1207).
    /// Measured with a worst-case process count so it does not change as processes come and go.
    /// Needs a frame.
    [[nodiscard]] static float measureToolbarMinimumWidth();

    /// What the process probe can report (all false without a model), as of the latest snapshot
    /// generation this panel has fetched: a probe can withdraw a capability after the first sample
    /// (#1254). UI thread; takes no lock once a generation is cached.
    [[nodiscard]] Platform::ProcessCapabilities processCapabilities() const;

    /// The priority changes in flight the table shares with Process Details (#3467), from the composition
    /// root (ShellPanels), which keeps it alive longer than the panel: the table publishes the processes its
    /// own changes are for (F7/F8, Set Realtime priority..., a batch priority change), and holds its
    /// priority controls for a process Process Details has one running for. Null (the default, a panel on
    /// its own) holds nothing.
    void setPriorityChanges(PriorityChangesInFlight* changes) noexcept
    {
        m_PriorityChanges = changes;
    }

    /// The signed-in sessions (#3377), from the composition root (ShellPanels), which keeps the feed alive
    /// longer than the panel: grouped by User, each account's sessions are drawn under its header, with their
    /// Lock, Disconnect and Sign out. The panel starts the feed at onAttach() and stops it at onDetach(), hands
    /// it the Settings interval, and tells it when it needs them read (ProcessGrouping::sessionsDemand()). Set
    /// before onAttach(). Null (the default, a panel on its own): no sessions.
    void setUserSessions(UserSessionsFeed* feed) noexcept
    {
        m_UserSessions = feed;
    }

    /// The alerts (#3078) this panel's sampler hands its readings to, from the composition root (ShellPanels). Set
    /// before onAttach(); none by default.
    void setAlertMonitor(std::shared_ptr<Domain::AlertMonitor> alerts) noexcept
    {
        m_Alerts = std::move(alerts);
    }

    /// The GPU model whose probe decides whether per-process GPU usage can be observed (#1210). Set
    /// by ShellLayer, which shares it with the process model; kept weakly.
    void setGpuModel(const std::shared_ptr<const Domain::GPUModel>& gpuModel);

    /// What per-process GPU data can be observed: metrics at all, and utilization among them (#1210),
    /// and whether an NPU or compute accelerator is listed (#1799), or known to be (#1870).
    [[nodiscard]] ProcessColumnAvailability::GpuSupport gpuSupport() const;

    /// Whether the GPU model is known to list an NPU or compute accelerator: gpuSupport().acceleratorListed,
    /// the machine view's NPU tab's condition (GpuSection::showAcceleratorTab()), false before its first
    /// publication, unlike gpuSupport().accelerator, which counts unknown as listed. Process Details' NPU
    /// tab follows it (#1869), as NPU %'s default does (#1870).
    [[nodiscard]] bool hasAccelerator() const;

    /// Whether the table shows the process tree rather than the flat list.
    [[nodiscard]] bool treeViewEnabled() const noexcept
    {
        return m_TreeViewEnabled;
    }

    /// How many group header names have been formatted (#3807): once per groups rebuild, not once per frame.
    [[nodiscard]] std::size_t groupHeaderTextBuildsForTesting() const noexcept
    {
        return m_GroupHeaderTextBuilds;
    }

    /// How often the UDP collector's problem text has been read (#4382): once per change of its version, not once per frame.
    [[nodiscard]] std::size_t udpProblemReadsForTesting() const noexcept
    {
        return m_UdpProblemReads;
    }

    /// How many session sign-in times have been formatted (#4382): once per session per groups rebuild.
    [[nodiscard]] std::size_t sessionSignInBuildsForTesting() const noexcept
    {
        return m_SessionSignInBuilds;
    }

    /// How many session rows' "name · status" texts have been built (#5002): once per session per groups rebuild or
    /// minute, and only while the Status column is hidden.
    [[nodiscard]] std::size_t sessionNameStatusBuildsForTesting() const noexcept
    {
        return m_SessionNameStatusBuilds;
    }

    /// Test seam: the group and session rows' statuses tell idle times from @p nowUsec instead of the system clock (#5002).
    void setNowUsecForTesting(std::function<std::uint64_t()> nowUsec)
    {
        m_NowUsecForTesting = std::move(nowUsec);
    }

    /// The filter box's text, for the UI scenarios driving it through the whole shell (#2711).
    [[nodiscard]] const std::string& searchTextForTesting() const noexcept
    {
        return m_SearchBuffer;
    }

    /// The row menu's popup ID (#2711): a scenario tells the row menu from another popup by it.
    [[nodiscard]] unsigned int rowMenuPopupIdForTesting() const noexcept
    {
        return m_RowMenuPopupId;
    }

    /// How many tree branches are collapsed, the filter's own set included (#2711).
    [[nodiscard]] std::size_t collapsedBranchCountForTesting() const noexcept
    {
        return m_CollapsedKeys.size() + m_FilterCollapsedKeys.size();
    }

    /// Switches between list and tree view, as the toolbar's List | Tree control does (F5, #170).
    void toggleTreeView()
    {
        setTreeView(!m_TreeViewEnabled);
    }

    /// F9 (#170): on this frame's render, ask to kill the selected process through the same confirm
    /// dialog as the row menu's Kill, its target captured then. Nothing happens when no process is
    /// selected, the selection is not a visible row, or the platform cannot kill. With several rows
    /// selected (#804) it asks to kill all of them, in the batch confirm. Never kills directly.
    /// Lives for this frame only: expireFrameRequests() drops it if the table was not drawn.
    void requestKillSelected() noexcept
    {
        m_KillShortcut.request();
    }

    /// F7 / F8 (#3097): on this frame's render, set the selected process's priority one step higher or
    /// lower at once, through the row action worker (and the helper's Authenticate and retry when
    /// refused). Only with one visible selected row, where the platform can set priorities, and no row
    /// action pending. Lives for this frame only, as requestKillSelected().
    void requestPriorityStep(NiceStep::Direction direction) noexcept
    {
        m_PriorityStepRequest = direction;
    }

    /// F6 (#3097): on this frame's render, open the table's "Sort by" menu of its visible columns.
    /// Lives for this frame only, as requestKillSelected().
    void requestSortMenu() noexcept
    {
        m_SortMenuShortcut.request();
    }

    /// Waits for a single-process row action running on its worker (#2305) and takes its result in, as
    /// the next frame would: for tests, which check the platform call straight after confirming.
    void waitForRowActionForTesting()
    {
        m_RowActionRun.update(/*wait=*/true);
    }

    /// Whether the row menu still waits for a newer state of @p target after a row Suspend or Resume (#5232), for tests.
    [[nodiscard]] bool rowStateWaitsForTesting(const Platform::ProcessTarget& target) const noexcept
    {
        return m_RowStateWait.waitsFor(target);
    }

    /// The row menu's batch I/O priority dialog (#3551), for tests: open after Set I/O priority for N processes...
    [[nodiscard]] const ProcessBatchIoPriorityDialog& batchIoPriorityDialogForTesting() const noexcept
    {
        return m_BatchIoPriorityDialog;
    }

    /// The row menu's dump view (#4269), for tests: they pin its default folder to %TEMP% (setNoDefaultFolder(false),
    /// setDefaultFolder(&DumpDetail::tempDumpDirectory)), so an elevated run never makes the admin-only folder.
    [[nodiscard]] ProcessDumpView& dumpViewForTesting() noexcept
    {
        return m_DumpView;
    }

    /// The row menu's wait chain dialog (#3084), for tests: open after Analyze wait chain... is chosen.
    [[nodiscard]] ProcessWaitChainDialog& waitChainDialogForTesting() noexcept
    {
        return m_WaitChainDialog;
    }

    /// Whether the toolbar offers "Authenticate and retry" after a refused row action (#2308). Not for a
    /// refused priority change (Efficiency mode included) while Process Details has one running for that process (#3467).
    [[nodiscard]] bool offersAuthenticateAndRetry() const noexcept
    {
        return rowRefusalOffer() == RefusalOfferKind::Retry;
    }

    /// Whether the toolbar offers "Restart as administrator..." after a refused row action (#3658): refused for
    /// want of permission, with no helper to retry it, where TaskSmack can restart elevated.
    [[nodiscard]] bool offersRestartAsAdministrator() const noexcept
    {
        return rowRefusalOffer() == RefusalOfferKind::Restart;
    }

    /// What the toolbar offers beside a refused row action's line now (drawRefusalOffer()): nothing while a row
    /// action runs, and no "Authenticate and retry" for a priority change held elsewhere (offersAuthenticateAndRetry()).
    [[nodiscard]] RefusalOfferKind rowRefusalOffer() const noexcept
    {
        const RowRetry* retry = m_RowOffer.retry();
        const bool retryHeld =
            retry != nullptr && Detail::changesPriority(retry->action.kind) && priorityHeldElsewhere(retry->action.target);
        return m_RowOffer.shown(rowActionRunning(), retryHeld);
    }

    /// The file an elevated TaskSmack's Open file location didn't show (#3669), while its result is up: the toolbar
    /// offers Copy beside it, for the user to open it. Empty for none.
    [[nodiscard]] const std::string& rowWithheldPath() const noexcept
    {
        static const std::string none;
        return (m_RowOffer.lineShown() && !rowActionRunning()) ? m_RowWithheldPath : none;
    }

    /// Presses the toolbar's "Authenticate and retry", for tests.
    void retryRowActionAuthorizedForTesting()
    {
        retryRowActionAuthorized();
    }

    /// End of frame: drop a shortcut request this frame's render did not take (#170).
    void expireFrameRequests() noexcept
    {
        m_KillShortcut.expire();
        m_PriorityStepRequest.reset();
        m_SortMenuShortcut.expire();
    }

  private:
    std::function<ProcessesPanelPlatform()> m_MakePlatform; ///< Set by the test seam only
    std::function<void(Core::Event&)> m_RaiseEvent;         ///< Set by the test seam only; else the Application
    // shared_ptr (not unique_ptr): BackgroundSampler observes this model via a weak_ptr rather
    // than a raw pointer, so the sampler thread can never outlive-dereference it regardless of
    // destructor ordering.
    std::shared_ptr<Domain::ProcessModel> m_ProcessModel;
    std::shared_ptr<Domain::AlertMonitor> m_Alerts; ///< The alerts (#3078), or none
    std::shared_ptr<Domain::AlertTap> m_AlertTap;   ///< Held here: the sampler keeps only a weak_ptr
    std::unique_ptr<Domain::BackgroundSampler> m_Sampler;

    /// What the sampler thread's start hook built besides the probe (#2731), on its way to this panel:
    /// the row menu's actions, the UDP collector and the icon source are the UI thread's to own, so the
    /// hook leaves them here and adoptPlatform() takes them on the next frame. Shared between the hook
    /// and the panel, so neither depends on the other's lifetime.
    struct PlatformHandoff
    {
        struct Contents
        {
            std::unique_ptr<Platform::IProcessActions> actions;
            Platform::ProcessActionCapabilities actionCapabilities; ///< actions->actionCapabilities(), asked on the hook's thread
            /// actions->affinityLayout() where they can set affinity, read once on the hook's thread (#3182):
            /// the Set affinity dialog's groups and core kinds, never read on the UI thread.
            Platform::CpuAffinityLayout affinityLayout;
            std::shared_ptr<Platform::IUdpTrafficCollector> udpCollector;
            std::unique_ptr<Platform::IProcessIconSource> icons;
            std::unique_ptr<Platform::IProcessOpenFilesReader> openFiles; ///< Find handles' readers (#3067)
            std::unique_ptr<Platform::IProcessModulesReader> modules;
            FindHandlesDialog::Capabilities findCapabilities; ///< Asked on the hook's thread
        };
        std::mutex mutex;
        std::optional<Contents> contents TS_GUARDED_BY(mutex); ///< empty once taken
        std::atomic<bool> seeded{false};                       ///< set last: the probe is in place and the model has its seed
        /// Set when the hook failed before the model had a probe (#4412): what the panel shows instead of an empty table.
        std::string failed TS_GUARDED_BY(mutex);
        std::atomic<bool> hasFailed{false}; ///< set after failed
    };
    std::string m_PlatformFailure; ///< PlatformHandoff::failed, once adopted; UI thread
    std::shared_ptr<PlatformHandoff> m_Handoff;
    /// The hook's contents, once: empty when nothing is waiting or it was taken already.
    [[nodiscard]] std::optional<PlatformHandoff::Contents> takePlatformHandoff();
    /// Takes the hook's contents into this panel (actions, collector, icon view). UI thread.
    void adoptPlatform();
    /// The column defaults for this system's capabilities, from the first generation adopted (#1210, #2731).
    void applyStartupColumnDefaults();
    bool m_ColumnDefaultsApplied = false;
    // ImGui's ID for the process table, recorded when it is rendered; 0 until then. Needed to pick
    // this table's section out of ImGui's settings text (#952).
    std::uint32_t m_TableId = 0;

    // The table's layout as captured on last entering tree view. Its sort is restored onto any
    // later capture that has none, which tree view causes and which persists after leaving it.
    // Empty until tree view is first entered.
    std::string m_SortBackupLayout;

    // The primary process: last clicked or moved to, shown by Process Details.
    std::int32_t m_SelectedPid = -1;
    // With m_SelectedPid, the primary process's exact identity: a PID can be reused, and the uniqueKey
    // hash could collide (#1503).
    std::uint64_t m_SelectedStartTicks = 0;
    // Every selected row, by PID and start time (#804, #1503): the rows drawn highlighted, and what a
    // batch action is for. A plain click or keyboard move makes it the primary alone.
    ProcessSelection::Selection m_Selection;
    // A row click, applied after the rows are drawn (#804): a Shift+click's range needs the visible
    // order, which must not be rebuilt while the tree rows are iterated.
    struct PendingClick
    {
        ProcessSelection::Identity id;
        ProcessSelection::ClickKind kind = ProcessSelection::ClickKind::Replace;
    };
    std::optional<PendingClick> m_PendingClick;
    // TaskSmack's own PID (Platform::currentProcessId(), at attach): a batch naming it says so and
    // acts on it last (#804).
    std::int32_t m_OwnPid = 0;

    std::chrono::milliseconds m_RefreshInterval{Domain::Sampling::REFRESH_INTERVAL_DEFAULT_MS};
    bool m_ForceRefresh = false;
    bool m_IsActiveTab = false;

    // Column visibility
    ProcessColumnSettings m_ColumnSettings;
    // Visibility asked for in the toolbar's Columns menu (#1209), handed to ImGui inside the table on
    // the same frame; the menu shows it until then.
    std::optional<ProcessColumnSettings> m_RequestedColumns;
    bool m_ResetColumnOrderRequested = false; // "Reset columns" also restores the default order
    bool m_TableHasDefaultOrder = true;       // As of the last frame, for enabling "Reset columns"
    // The capabilities the columns' defaults were last applied for: when the probe's change, the
    // columns whose visibility was not chosen follow them (#1210).
    Platform::ProcessCapabilities m_ColumnDefaultsCapabilities;
    ProcessColumnAvailability::GpuSupport m_ColumnDefaultsGpuSupport; // gpuSupport() when they were last applied
    // gpuSupport(), read once a frame for the GPU columns (#1210)
    ProcessColumnAvailability::GpuSupport m_GpuSupport;
    std::weak_ptr<const Domain::GPUModel> m_GpuModel;
    // Whether the table has been drawn with m_ColumnSettings: from then on, a column ImGui shows or
    // hides differently is the user's toggle in its header menu; before, it is a restored layout.
    bool m_TableShowsColumnSettings = false;

    // Inline meters (#1528): what each column draws (Columns > Show meter, saved in config.toml), the
    // absolute columns' maxima for the adopted generation (rebuilt once per generation, not per frame),
    // and this frame's heat colours. m_MetersShown is false on a frame with no meter on, so the rows
    // skip the per-cell check entirely.
    ProcessRowMeter::Settings m_MeterSettings;
    ProcessRowMeter::ColumnMaxima m_MeterMaxima;
    std::uint64_t m_MeterMaximaVersion = std::numeric_limits<std::uint64_t>::max();
    ProcessRowMeter::Colors m_MeterColors;
    bool m_MetersShown = false;
    // The sparklines' rings published with m_CachedRenderSnapshots' generation (#1612), row-aligned
    // with it; null while no column shows a sparkline, when the model keeps none.
    std::shared_ptr<const Domain::ProcessRowHistory::Generation> m_CachedRowHistory;

    // Tree view gives the Name column room (#1209): adjusted once when the view mode changes. The
    // width it had before, and the width tree view set (0 when it left it alone), so leaving tree
    // view can restore a width the user did not change in the meantime.
    bool m_NameWidthSyncPending = false;
    float m_NameWidthBeforeTree = 0.0F;
    float m_NameWidthSetForTree = 0.0F;

    // Process actions from the row menu (#1209), confirmed in the same dialog as Process Details'
    // Actions block. Created at attach, like that panel's: this panel is part of the composition root.
    std::unique_ptr<Platform::IProcessActions> m_ProcessActions;
    /// Look up on VirusTotal's client (#3094), made in onAttach(); none in a synthetic run or a test run, and the
    /// tests' setLookupClient().
    VirusTotalLookup::ContextCache m_LookupContext; ///< The Context made once, refreshed on a key change (#3802)
    std::shared_ptr<Platform::IHttpsClient> m_LookupClient;
    Platform::ProcessActionCapabilities m_ActionCapabilities;
    Platform::CpuAffinityLayout m_AffinityLayout; // The Set affinity dialog's, read on the sampler thread (#3182)

    // The opt-in UDP event trace (#1492), shared with the probe the model owns. Started at attach
    // when Settings has it on, and on UdpEventTraceChangedEvent; stopped when it is turned off and at
    // detach. Null where the platform has none.
    std::shared_ptr<Platform::IUdpTrafficCollector> m_UdpCollector;
    // Starts and stops it on a worker when the toggle changes (#3155), never on the UI thread.
    UdpTraceSwitch m_UdpSwitch;
    UdpCountingStatus m_UdpStatus;         // what was last raised for Settings (#3366)
    std::uint64_t m_UdpProblemVersion = 0; // the collector's problemVersion() when m_UdpStatus.problem was read (#4382)
    std::size_t m_UdpProblemReads = 0;     // how often the problem text was read from the collector (#4382)
    /// Raises m_UdpStatus as a Core::UdpCountingStatusChangedEvent (#4603): called only when it changes.
    void raiseUdpStatus();
    void applyUdpEventTrace(bool enabled);
    /// Logs a switch that failed to run (it threw, or had no thread).
    static void logUdpSwitch(const std::optional<UdpTraceSwitch::Outcome>& outcome);
    // The icon beside each name (#1800): its source is created at attach, with the probe.
    ProcessIconView m_IconView;
    // The action awaiting confirmation: one target from a row (or F9), several from the selection
    // (#804). Each target is a PID and start time, so a reused PID is refused (#973). The dialog's
    // text is built once, here, when the action is requested. A batch priority change (#1484) is
    // confirmed in its own dialog (m_BatchPriorityDialog, #1539), not here.
    struct RowAction
    {
        Detail::ProcessAction action = Detail::ProcessAction::None;
        std::vector<ProcessBatch::BatchTarget> targets;
        std::string title;
        std::string question;

        /// Whether an action is awaiting confirmation.
        [[nodiscard]] bool pending() const noexcept
        {
            return action != Detail::ProcessAction::None;
        }
    } m_RowAction;
    bool m_ShowRowActionConfirm = false;
    // The row menu's "Set priority for N processes..." (#1484): picks the value, then the batch
    // confirmation above sets it.
    ProcessBatchPriorityDialog m_BatchPriorityDialog;
    // The row menu's "Set I/O priority for N processes..." (#3551): its own confirmation, as the one above.
    ProcessBatchIoPriorityDialog m_BatchIoPriorityDialog;
    ProcessAffinityDialog m_AffinityDialog;       // The row menu's Set affinity... (#1887)
    ProcessSchedPolicyDialog m_SchedPolicyDialog; // The row menu's Set scheduling policy... (#3086)
    RunTaskDialog m_RunTaskDialog;                // The toolbar's Run new task... (#3065)
    FindHandlesDialog m_FindHandlesDialog;        // The toolbar's Find handles (#3067), with its own readers and worker
    // The row menu's Create dump file... (#807). Declared after m_ProcessActions, which its worker uses
    // until it finishes, so it is destroyed (cancelling and waiting for a dump in flight) first.
    ProcessDumpView m_DumpView;
    // The row menu's Analyze wait chain... (#3084). Declared after m_ProcessActions, which its workers use
    // until they finish, so it is destroyed (stopping and waiting for them) first.
    ProcessWaitChainDialog m_WaitChainDialog;
    // A confirmed batch action or batch priority change, run on its worker (#2142). Declared after
    // m_ProcessActions, which the worker uses, so it is destroyed (stopping and waiting for it) first.
    ProcessBatch::BatchRun m_BatchRun;
    // A confirmed single-process action or affinity change, run on its worker (#2305) so a password
    // prompt or a privileged helper's round trip never holds the frame. Declared after m_ProcessActions
    // for the same reason as m_BatchRun.
    ProcessActionRun m_RowActionRun;
    /// Whether a row action runs on a worker (a batch, or one process): no other starts meanwhile.
    [[nodiscard]] bool rowActionRunning() const noexcept
    {
        return m_BatchRun.busy() || m_RowActionRun.busy();
    }
    /// Turns a row action's result into the toolbar's line.
    using RowResultFormat = std::function<Detail::ActionResultMessage(const Platform::ProcessActionResult&)>;
    /// Starts @p work (a platform call through m_ProcessActions) on the row action worker, the toolbar
    /// showing @p pending until it finishes; @p format turns its result into the toolbar's line. A
    /// permission refusal of @p retry, where the actions can ask for authorization, offers
    /// "Authenticate and retry" beside the line (#2308).
    /// A priority change (@p retry a SetPriority, or @p setsPriorityOf for an authorized retry, which has no
    /// @p retry of its own) is refused while Process Details has one running for the process (#3467), and
    /// is published for it while it runs.
    /// A Suspend or Resume that works (@p retry a Stop or Resume, or @p changesStateOf for an authorized retry) has the
    /// row menu wait for newer samples of the process before judging its state again (m_RowStateWait, #5232).
    template<typename Work>
    void runRowAction(std::string pending,
                      Work work,
                      RowResultFormat format,
                      std::optional<Platform::AuthorizedAction> retry,
                      std::optional<Platform::ProcessTarget> setsPriorityOf = std::nullopt,
                      std::optional<Platform::ProcessTarget> changesStateOf = std::nullopt);
    // The process the running single-process action sets the priority of (#3467); none for any other.
    std::optional<Platform::ProcessTarget> m_RowRunPriorityTarget;
    // The processes a row or batch Suspend or Resume just worked on (#5232): the newest generation adopted may have been
    // sampled before the action, so the row menu turns neither off for them until two newer ones are adopted.
    Detail::FreshStateWait m_RowStateWait;
    // The processes the running batch sets the priority of (#3467); empty for any other batch.
    std::vector<Platform::ProcessTarget> m_BatchPriorityTargets;
    // How many of the selection the running batch priority change left out, for a change running for
    // each of them in Process Details (#3467); its result line says so.
    std::size_t m_BatchPrioritySkipped = 0;
    // The same two for a running batch I/O priority change (#3884): published as I/O priority claims, apart from
    // the nice ones, since only another I/O priority change races it.
    std::vector<Platform::ProcessTarget> m_BatchIoPriorityTargets;
    std::size_t m_BatchIoPrioritySkipped = 0;
    // Shared with Process Details by ShellPanels (#3467), which outlives this panel; null on its own.
    PriorityChangesInFlight* m_PriorityChanges = nullptr;
    std::vector<Platform::ProcessTarget> m_PublishedPriorityChanges;   // publishPriorityChanges()' buffer, reused
    std::vector<Platform::ProcessTarget> m_PublishedIoPriorityChanges; // ... and its I/O priority one (#3884)
    /// Whether Process Details has a priority change for @p target asked about or running (#3467).
    [[nodiscard]] bool priorityHeldElsewhere(const Platform::ProcessTarget& target) const noexcept
    {
        return m_PriorityChanges != nullptr && m_PriorityChanges->heldElsewhere(PriorityChangesInFlight::Panel::Processes, target);
    }
    /// Whether Process Details has an I/O priority change for @p target running (#3884).
    [[nodiscard]] bool ioPriorityHeldElsewhere(const Platform::ProcessTarget& target) const noexcept
    {
        return m_PriorityChanges != nullptr && m_PriorityChanges->heldElsewhere(PriorityChangesInFlight::Panel::Processes,
                                                                                target,
                                                                                PriorityChangesInFlight::Change::IoPriority);
    }
    /// Publishes the processes a priority change here is asked about or running for (#3467): Set Realtime
    /// priority's confirm, the batch priority dialog's, and the running row action or batch, when it sets
    /// the priority. Its I/O priority ones apart (#3884): the batch I/O priority dialog's, and its batch while it
    /// runs. Called from onUpdate(), after each frame's render, and empty at detach.
    void publishPriorityChanges();
    void showRowActionResult(Detail::ActionResultMessage message, bool succeeded);
    /// Puts @p message on the toolbar's line: a success goes after a few seconds, a failure stays (#4757).
    void setRowResultLine(Detail::ActionResultMessage message);
    /// The toolbar line's Dismiss (#4757): the line goes, with what it offered.
    void dismissRowResult();
    /// The toolbar's "Authenticate and retry" was pressed: the refused action again, as an
    /// administrator, after the password prompt (IProcessActions::runAuthorized(), #2308).
    void retryRowActionAuthorized();
    /// A refused single-process action "Authenticate and retry" would redo, and its line's wording.
    struct RowRetry
    {
        Platform::AuthorizedAction action;
        RowResultFormat format;
    };
    // The toolbar result line's countdown, and its Retry or Restart as administrator (#2308, #3658).
    RefusalOffer<RowRetry> m_RowOffer;
    std::string m_RowWithheldPath;                 // rowWithheldPath(): the last row action's withheld file (#3669)
    Detail::ActionResultMessage m_RowActionResult; // Shown in the toolbar for a few seconds
    // The process the row menu was opened on, copied on the same right-press that selected it: the
    // table re-sorts every sample, so by the button's release another row can be under the pointer
    // and the menu would act on a process other than the highlighted one (#1365).
    std::optional<Domain::ProcessSnapshot> m_RowMenuTarget;
    unsigned int m_RowMenuPopupId = 0; // ImGuiID of ROW_MENU_POPUP_ID at the panel's ID stack

    // Keyboard navigation (#160) and F9 (#170). A move scrolls the newly selected row into view on the
    // frame it is drawn; the clipper is told to draw that row even when it is off-screen.
    KeyboardShortcuts::FrameRequest m_KillShortcut;
    std::optional<NiceStep::Direction> m_PriorityStepRequest; // F7 / F8 (#3097), taken by the table this frame
    KeyboardShortcuts::FrameRequest m_SortMenuShortcut;       // F6 (#3097), taken by the table this frame
    bool m_ScrollSelectedIntoView = false;
    std::size_t m_ScrollTargetRow = 0; // Index of the selected row in the visible order

    // Search/filter state - using std::string for dynamic sizing
    std::string m_SearchBuffer;
    // "/" incremental search (#3097): the Find box beside the filter, what it holds, and the jump it asked
    // for this frame, applied with the keyboard's moves once the visible order is known.
    enum class IncrementalSearchStep : std::uint8_t
    {
        None,
        Refine, ///< The text changed: the first match from the selected row, itself included
        Next,   ///< Enter: the match after the selected row
    };
    bool m_IncrementalSearchOpen = false;
    bool m_IncrementalSearchFocus = false;
    bool m_IncrementalSearchMissed = false; ///< The last jump found no row
    std::string m_IncrementalSearchText;
    IncrementalSearchStep m_IncrementalSearchStep = IncrementalSearchStep::None;
    bool m_FocusFilter = false; ///< Ctrl+F was pressed: the filter box takes the keyboard on its next draw

    // Tree view state
    bool m_TreeViewEnabled = false;
    // m_CachedSortedIndices is in natural order and must be sorted again on the next frame, even
    // though ImGui's SpecsDirty is not set (the filter result was rebuilt, #1174).
    bool m_SortPending = true;
    // Pinned processes (#3061): kept first in either view and through the filter. Loaded in onAttach();
    // a change in the row menu is written back to the settings and refilters on the next frame.
    ProcessPins::Pins m_Pins;
    bool m_PinsChanged = false;
    // Group by (#3068): processes under collapsible group header rows with Σ totals. A mode of the List
    // view: choosing a group switches Tree off, and choosing Tree sets the group back to None.
    enum class GroupedRowKind : std::uint8_t
    {
        Header,
        Session,   ///< Group: User's sign-in session (#3377): not a process, so never selected or moved to
        Process,   ///< A member
        NoMatches, ///< Under an account with sessions and no process the filter matches (#3377 decision)
    };
    struct GroupedRow
    {
        GroupedRowKind kind = GroupedRowKind::Process;
        std::size_t group = 0; ///< Index into m_Groups
        /// A member's index into the drawn snapshots, or a session's into its group's sessions
        std::size_t procIdx = 0;
    };
    struct GroupsKey
    {
        std::uint64_t displayVersion = 0;
        std::uint64_t filterGeneration = 0;
        std::uint64_t sortGeneration = 0;
        std::uint64_t collapseGeneration = 0;
        std::uint64_t sessionsVersion = 0; ///< The sessions' publication Group: User was built with (#3377)
        ProcessGrouping::GroupBy groupBy = ProcessGrouping::GroupBy::None;
        bool operator==(const GroupsKey&) const = default;
    };
    ProcessGrouping::GroupBy m_GroupBy = ProcessGrouping::GroupBy::None;
    std::vector<ProcessGrouping::Group> m_Groups;
    std::vector<GroupedRow> m_GroupedRows;
    std::unordered_set<std::string> m_CollapsedGroups; // by group key; "" is Ungrouped
    std::uint64_t m_GroupCollapseGeneration = 0;
    std::optional<GroupsKey> m_GroupsBuiltFor;
    /// A group header's and its sessions' text, built once per groups rebuild rather than every frame (#3807): the
    /// header's name and its totals per column, and the time-dependent statuses (idle minutes) once a minute. Parallel
    /// to m_Groups, and cleared with it, since GroupsKey covers everything else they read.
    struct GroupRowTexts
    {
        std::string headerName;
        std::array<std::optional<std::string>, static_cast<std::size_t>(ProcessColumn::Count)> totals{};
        std::uint64_t statusMinute = UINT64_MAX; ///< The minute the statuses, sessionNameStatus' too, were built in
        std::string headerStatus;
        std::vector<std::string> sessionStatus;
        std::vector<std::string> sessionName;
        std::vector<std::string> sessionSignIn; ///< Each session's sign-in time, empty for none (#4382)
        /// Each session's "name · status", drawn with the Status column hidden (#5002): empty until it first is, and again
        /// whenever sessionStatus is rebuilt. Its name changes only with the groups, which clear all of this.
        std::vector<std::string> sessionNameStatus;
    };
    std::vector<GroupRowTexts> m_GroupRowTexts;
    std::size_t m_GroupHeaderTextBuilds = 0;            ///< How many header names were formatted (tests: once per rebuild)
    std::size_t m_SessionSignInBuilds = 0;              ///< How many session sign-in times were formatted (#4382)
    std::size_t m_SessionNameStatusBuilds = 0;          ///< How many sessionNameStatus texts were built (#5002)
    std::function<std::uint64_t()> m_NowUsecForTesting; ///< Set by the test seam only; else UserGrouping::nowUsec()
    /// m_GroupRowTexts[@p groupIndex], its statuses rebuilt when the minute has changed.
    GroupRowTexts& groupRowTexts(std::size_t groupIndex);
    ProcessColumn m_SortColumn = ProcessColumn::CpuPercent; // the table's sort, for ordering the groups
    bool m_SortAscending = false;
    // Group: User's sessions (#3377): the feed ShellPanels shares (null on its own), its newest publication,
    // taken once a frame while grouped by User, and the session a session menu was opened on, copied at the
    // right-click so a regroup under the menu can't change what it acts on (#1365).
    UserSessionsFeed* m_UserSessions = nullptr;
    std::shared_ptr<const Domain::UsersPublication> m_SessionsPublication;
    std::optional<Platform::UserSession> m_SessionMenuTarget;
    unsigned int m_SessionMenuPopupId = 0; // ImGuiID of SESSION_MENU_POPUP_ID at the panel's ID stack

    // Previous frame's table layout, feeding ProcessTableLayout::computeInnerWidth() (#924)
    float m_OtherColumnsWidth = 0.0F;                  // Everything but the Command column's own content
    float m_TableVisibleWidth = 0.0F;                  // Visible width of the table's scrolling area
    std::unordered_set<std::uint64_t> m_CollapsedKeys; // uniqueKeys that are collapsed in tree view
    // Those collapsed while a filter is on (#838). It starts empty, so a filtered tree opens with every
    // match's ancestors expanded, and is cleared with the filter, so m_CollapsedKeys comes back as it was.
    std::unordered_set<std::uint64_t> m_FilterCollapsedKeys;
    std::uint64_t m_CollapseGeneration = 0; // Advanced whenever either set changes (#1138)

    // Snapshot cache: only re-fetch from ProcessModel when version changes (data updates at 1Hz,
    // but render runs at 60fps). A shared_ptr to ProcessModel's immutable published vector, not
    // an owned copy: tryCopySnapshotsIfNewer() hands out the same vector every reader shares,
    // so re-fetching is an O(1) refcount bump rather than a deep copy of 50-100+
    // ProcessSnapshot objects (see #843 Phase 3b). Default-constructed to an empty (never null)
    // vector so callers can dereference it before the first successful fetch.
    std::shared_ptr<const std::vector<Domain::ProcessSnapshot>> m_CachedRenderSnapshots =
        std::make_shared<const std::vector<Domain::ProcessSnapshot>>();
    std::uint64_t m_CachedSnapshotVersion = std::numeric_limits<std::uint64_t>::max();
    // appMembership()'s generation (#3457): its own reference to the model's latest, not the render cache,
    // which follows the model only while this tab shows; then its answer and what it was worked out for.
    std::shared_ptr<const std::vector<Domain::ProcessSnapshot>> m_AppGeneration;
    std::uint64_t m_AppGenerationVersion = std::numeric_limits<std::uint64_t>::max();
    ProcessGrouping::AppMembership m_AppMembership;
    std::uint64_t m_AppMembershipVersion = std::numeric_limits<std::uint64_t>::max();
    std::int32_t m_AppMembershipPid = -1;
    std::uint64_t m_AppMembershipStartTicks = 0;
    // Processes that just exited, kept as dimmed rows for a moment (#3060): the generation before
    // m_CachedRenderSnapshots' (to tell which exited), and those still shown.
    std::shared_ptr<const std::vector<Domain::ProcessSnapshot>> m_PreviousGeneration;
    double m_PreviousGenerationAdoptedAt = 0.0; ///< When m_PreviousGeneration was adopted (Application::getTime())
    ExitingProcessRows::Tracker m_ExitingRows;
    StuckProcesses::Tracker m_StuckProcesses; // Processes in uninterruptible sleep for a while (#3097)
    // What the table draws: m_CachedRenderSnapshots, followed by the exited processes when there are
    // any (ExitingProcessRows::displayRows()). An index at or past m_LiveRowCount is an exited row.
    // m_DisplayVersion changes whenever it is rebuilt; the filter, sort and tree caches are keyed on it.
    std::shared_ptr<const std::vector<Domain::ProcessSnapshot>> m_DisplaySnapshots = m_CachedRenderSnapshots;
    std::size_t m_LiveRowCount = 0;
    std::uint64_t m_DisplayVersion = 0;
    std::uint64_t m_DisplayBuiltForVersion = std::numeric_limits<std::uint64_t>::max();
    SelectOverride::Pending m_StartupSelection;   // TASKSMACK_SELECT_PID/_NAME (#1559); idle once fired
    bool m_StartupSelectionShowsDetails = true;   // false when TASKSMACK_TAB picks the tab instead
    SelectOverride::Pending m_RequestedSelection; // TASKSMACK_DEMO's select= (#2827); idle once fired
    // The probe's capabilities published with m_CachedRenderSnapshots' generation (#1254).
    Platform::ProcessCapabilities m_CachedCapabilities;
    // The GPU support m_CachedRenderSnapshots' GPU fields were read under (#1210), copied with them:
    // the cells are formatted by it, not by the GPU model's current state (m_GpuSupport), which can
    // differ while GPU merges are throttled. Column defaults and headers follow m_GpuSupport.
    Domain::ProcessModel::GpuSupport m_CachedGpuSupport;
    // Hold Ctrl to freeze the pane (#928): while frozen, adoptNewerSnapshots() keeps the generation
    // above, so the rows, their values and their order stay put. Evaluated once per frame in
    // renderContent(); onUpdate() sees the previous frame's state.
    ProcessDisplayFreeze::Tracker m_DisplayFreeze;

    // Per-frame filter cache: filtered indices, running count, and summary string are rebuilt
    // only when the snapshot version or search term changes (O(1) skip in 59/60 frames).
    // m_CachedFilteredIndices is always in natural (snapshot) order; list view uses
    // m_CachedSortedIndices so tree view never sees a sorted ordering.
    std::vector<std::size_t> m_CachedFilteredIndices;
    std::vector<std::size_t> m_CachedSortedIndices;
    std::size_t m_CachedRunningCount = 0;
    std::uint64_t m_CachedFilterVersion = std::numeric_limits<std::uint64_t>::max();
    std::string m_CachedSearchTerm;
    std::string m_CachedSummaryStr;
    std::uint64_t m_FilterGeneration = 0; // Advanced whenever m_CachedFilteredIndices is rebuilt (#1138)
    std::uint64_t m_SortGeneration = 0;   // Advanced whenever m_CachedSortedIndices is sorted (#838)

    // The tree view's flattened rows, rebuilt only when the snapshot version, m_FilterGeneration,
    // m_SortGeneration or m_CollapseGeneration changes rather than every frame (#1138).
    ProcessTreeFlatten::ProcessTreeRowsCache m_TreeRowsCache;

    /// Cache for text size measurements to avoid repeated ImGui::CalcTextSize calls.
    /// Invalidated when the font changes: a different ImFont pointer, or a rebuilt font atlas
    /// (UI::Theme::fontGeneration()), which can reuse the old pointer (#943).
    struct TextSizeCache
    {
        // Column header widths (indexed by ProcessColumn enum)
        std::array<float, processColumnCount()> columnHeaderWidths{};

        // The unit slots and priority label widths the table's cell renderers read (#1201, #1382)
        ProcessCellWidths cells;

        // Static label widths
        float treeViewLabelWidth = 0.0F;
        float listViewLabelWidth = 0.0F;
        float columnsLabelWidth = 0.0F;
        float caretRightWidth = 0.0F; // Tree expanders (#1209)
        float caretDownWidth = 0.0F;
        float foldIconWidth = 0.0F; // The wider of Expand all's and Collapse all's icons (#838)

        // Font pointer and font-atlas generation used when cache was populated (for invalidation)
        const ImFont* fontPtr = nullptr;
        std::uint64_t fontGeneration = 0;

        // Changes on every populate(): the identity RowFormatCache entries are stamped with, so a
        // repopulate for any reason rebuilds their widths, even if the font kept its address.
        std::uintptr_t stamp = 0;

        /// Check if cache is valid for current font
        [[nodiscard]] bool isValid() const noexcept;

        /// Populate cache with current font measurements
        void populate();

        /// Get column header width (returns 0 if cache invalid)
        [[nodiscard]] float getHeaderWidth(ProcessColumn col) const noexcept
        {
            return columnHeaderWidths[toIndex(col)];
        }
    };

    TextSizeCache m_TextSizeCache;

    /// Cache of pre-formatted strings per process row, keyed by uniqueKey. Unlike a version-only
    /// cache, each entry is built lazily (only when that specific row is actually rendered) and
    /// stamps its own `generation`/`fontPtr` (see ProcessRowFormat.h's RowFormatCache doc
    /// comment) so renderProcessRow() can detect a stale entry (new snapshot data, or a font/
    /// size/DPI change) and rebuild just that one row on demand -- cost scales with visible
    /// rows, not total process count (perf-plan #843). An entry also records the exact process (pid
    /// and start time) it was built for, so a uniqueKey hash collision rebuilds it rather than
    /// showing another process's cells (#2115).
    std::unordered_map<std::uint64_t, RowFormatCache> m_RowFormatCache;
    // Generation m_RowFormatCache was last pruned at (entries for processes no longer present
    // are erased once per new snapshot generation, not per frame, to bound the map's size
    // without adding per-frame cost).
    std::uint64_t m_RowFormatCachePrunedVersion = std::numeric_limits<std::uint64_t>::max();
    // The user names two accounts share in that generation (UserGrouping::sharedUserNames(), #3328): their
    // User cells write DOMAIN\user. Computed with the prune, so it changes only with the generation.
    std::vector<std::string> m_SharedUserNames;

    /// Ensure text size cache is populated for current font
    void ensureTextSizeCacheValid();

    /// Adopts the model's latest snapshot generation and its capabilities into the render cache if
    /// it is newer than the cached one (onAttach(), onUpdate() and renderContent(), #1180). Does
    /// nothing while the pane is frozen by a held Ctrl (#928), except to load the first generation.
    void adoptNewerSnapshots();

    /// At detach (#4417): drops every generation adopted from the model, and what was worked out from them and keyed on
    /// its versions, so a later attach's new model, counting from 0 again, is adopted from its seed on.
    void forgetAdoptedGenerations();

    /// Offers the adopted generation to @p pending (the startup or the requested selection); selects its
    /// process when it appears and, with @p showDetails, opens Process Details. With @p sendsTab (the startup
    /// selection's TASKSMACK_DETAILS_TAB), the Process Details tab its target names goes in the same event (#4603); a
    /// requested selection (a demo's select=) leaves the shown tab alone. @p what names it in the log.
    void applyPendingSelection(SelectOverride::Pending& pending, bool showDetails, bool sendsTab, std::string_view what);

    /// Feeds this frame's keyboard and window state to m_DisplayFreeze (#928). Must be called inside
    /// the window the pane renders into, since it asks ImGui whether that window is hovered/focused.
    void updateDisplayFreeze();

    /// Render process rows in tree view mode. Takes the filtered/expanded tree in render order
    /// from m_TreeRowsCache, which flattens it (ProcessTreeFlatten::buildProcessTreeRows(), a pure,
    /// separately-tested traversal) only when its inputs change (#1138), then applies
    /// ImGuiListClipper to that flat list so only visible rows reach the expensive part,
    /// renderProcessRow() -- see perf-plan #843's tree-view virtualization item.
    /// @param snapshots The full list of process snapshots.
    /// @param filteredIndices Indices into snapshots for processes matching the current filter.
    void renderTreeView(const std::vector<Domain::ProcessSnapshot>& snapshots, const std::vector<std::size_t>& sortedIndices);
    /// What the tree view's cached rows are built from this frame.
    [[nodiscard]] ProcessTreeFlatten::ProcessTreeRowsKey treeRowsKey() const noexcept;

    /// The collapsed set the tree draws and folds: m_FilterCollapsedKeys while a filter is on, else
    /// m_CollapsedKeys (#838).
    [[nodiscard]] std::unordered_set<std::uint64_t>& activeCollapsedKeys() noexcept
    {
        return m_CachedSearchTerm.empty() ? m_CollapsedKeys : m_FilterCollapsedKeys;
    }

    /// The toolbar's Expand all and Collapse all, beside the List | Tree control in tree view (#838).
    void renderTreeFoldButtons(const std::vector<Domain::ProcessSnapshot>& snapshots, float buttonWidth);

    /// The toolbar's Columns menu: a check per column and "Reset columns" (#1209).
    void renderColumnsMenu();

    /// The Columns menu's "Show meter" submenu (#1528): off, bar or sparkline (#1612) per meter column.
    void renderMeterMenu();

    /// Readies this frame's meters (#1528): the maxima for a newly adopted generation, the theme's
    /// colours. Before the rows are drawn.
    void prepareRowMeters(const std::vector<Domain::ProcessSnapshot>& snapshots);

    /// Hands the Columns menu's requests to ImGui. Inside the table, after its columns are set up and
    /// before the first row. Returns true when column visibility was changed this frame.
    bool applyColumnRequests();

    /// Gives the Name column tree view's width, or back the list's, after a view-mode change (#1209).
    /// Inside the table, after its columns are set up and before the first row.
    void syncNameWidthForViewMode();

    /// Switches between list and tree view.
    void setTreeView(bool enabled);

    /// Applies this frame's navigation key and a pending F9 to the visible rows (#160, #170): moves the
    /// selection, collapses or expands in tree view, or opens the Kill confirm for the selected row.
    /// Inside the table, after sorting and before the rows are drawn.
    /// Ctrl+A (#804) selects every visible row.
    void applyKeyboardInput(const std::vector<Domain::ProcessSnapshot>& snapshots,
                            ProcessTableNavigation::NavCommand command,
                            bool killRequested,
                            bool selectAllRequested);

    /// The visible rows in drawn order, as indices into `snapshots`: the sorted list, or the flattened
    /// tree. With `shapes`, also each tree row's shape (left empty in list view, or if any index had to
    /// be dropped). Not while the tree rows are being iterated: it can rebuild them.
    /// Rebuilds m_DisplaySnapshots when a generation was adopted or an exited row expired (#3060).
    void updateDisplaySnapshots();
    /// Whether @p procIdx, an index into m_DisplaySnapshots, is a process that has exited (#3060).
    [[nodiscard]] bool isExitedRow(std::size_t procIdx) const noexcept
    {
        return procIdx >= m_LiveRowCount;
    }

    void collectVisibleRows(const std::vector<Domain::ProcessSnapshot>& snapshots,
                            std::vector<std::size_t>& visible,
                            std::vector<ProcessTableNavigation::TreeRowShape>* shapes);

    /// The identities (PID and start time) of the visible rows, in drawn order.
    [[nodiscard]] std::vector<ProcessSelection::Identity> visibleIdentities(const std::vector<Domain::ProcessSnapshot>& snapshots);

    /// The primary process's identity (m_SelectedPid, m_SelectedStartTicks).
    [[nodiscard]] ProcessSelection::Identity primaryIdentity() const noexcept
    {
        return {.pid = m_SelectedPid, .startTimeTicks = m_SelectedStartTicks};
    }

    /// Applies this frame's row click (m_PendingClick) to the selection, after the rows are drawn.
    void applyPendingClick(const std::vector<Domain::ProcessSnapshot>& snapshots);

    /// Makes `proc` the primary process -- what Process Details shows -- and tells the other panels.
    /// Leaves the multi-selection alone.
    void selectProcess(const Domain::ProcessSnapshot& proc);
    void selectProcess(const ProcessSelection::Identity& id);
    /// Raise @p event to the other panels: through the test seam's sink, else Core::Application.
    void raiseEvent(Core::Event& event);

    /// The right-click menu of a process row (#1209): Details, Copy, and the actions the platform has.
    void renderRowContextMenu(const Domain::ProcessSnapshot& proc);

    /// "Open file location" (#3064): the row's executable in the file manager, on the row action worker.
    void openRowFileLocation(const Domain::ProcessSnapshot& proc);
    /// The row menu's Efficiency mode item (#3071) for @p proc, in Efficiency mode now when @p on: turning
    /// it on is confirmed first, as Task Manager does; turning it off runs at once on the row action worker.
    void toggleRowEfficiencyMode(const Domain::ProcessSnapshot& proc, bool on);
    /// "Search online" (#3064): a web search for the row's name only, opened on the row action worker.
    void searchRowOnline(const Domain::ProcessSnapshot& proc);
    /// Look up on VirusTotal (#3094) for the row, on the action worker: its image's SHA-256, with the user's key.
    void lookUpRowOnVirusTotal(const Domain::ProcessSnapshot& proc);
    /// Group by (#3068): sets the mode, switching Tree view off for a group, and saves it in the settings.
    void setGroupBy(ProcessGrouping::GroupBy groupBy);
    /// Rebuilds m_Groups and m_GroupedRows from the sorted, filtered rows when anything they depend on changed.
    void rebuildGroupsIfStale(const std::vector<Domain::ProcessSnapshot>& snapshots);
    /// Draws the grouped rows (headers and their members) with a clipper.
    void renderGroupedRows(const std::vector<Domain::ProcessSnapshot>& snapshots);
    /// One group's header row: a click toggles it; its name and count, and Σ totals in the summable columns.
    /// Under Group: User, a signed-in account's icon, "(you)" and its sessions' status, and a right-click
    /// opens its one session's menu (#3377).
    void renderGroupHeaderRow(std::size_t groupIndex);
    /// One of Group: User's sign-in sessions (#3377), under its account's header: where it is and how, its
    /// status and sign-in time, its tooltip, and its menu on a right-click. Not a process: a click selects nothing.
    void renderSessionRow(std::size_t groupIndex, std::size_t sessionIndex);
    /// The line under an account whose processes the filter hides all of (#3377).
    static void renderNoMatchesRow();
    bool m_SessionActionSeen = false; ///< refreshSessions() has seen the running session action start (#4757)
    /// The last session action started while a row action ran: that row action's result doesn't clear its line (#4757).
    bool m_SessionStartedDuringRowAction = false;
    /// The sessions' newest publication while grouped by User, and the feed told what the table needs (#3377).
    void refreshSessions();
    /// The sessions' read failure above the table, while grouped by User (#3377).
    void renderSessionsReadFailure() const;
    /// The session menu for m_SessionMenuTarget, and the action chosen in it.
    void renderSessionMenu();

    /// Pins or unpins processes named as @p proc (#3061), saving the list in the settings.
    void togglePin(const Domain::ProcessSnapshot& proc);

    /// Asks to run `action` on `proc`, through the confirmation dialog.
    void requestRowAction(Detail::ProcessAction action, const Domain::ProcessSnapshot& proc);
    /// Runs @p action on @p proc at once on the row action worker, with no confirm: Resume (#4757), Efficiency mode off.
    void runRowProcessAction(Detail::ProcessAction action, const Domain::ProcessSnapshot& proc);

    /// Asks to run `action` on every selected process still listed, through the batch confirmation
    /// (#804). One process left: the single-process dialog. None: nothing happens.
    void requestSelectionAction(Detail::ProcessAction action);
    /// End process tree (#3059): @p action for @p proc and every process descended from it, leaves first,
    /// confirmed and run as a batch. Just @p proc when it has no descendants listed any more.
    void requestTreeAction(Detail::ProcessAction action, const Domain::ProcessSnapshot& proc);

    /// Opens the batch priority dialog for every selected process still listed (#1484). None left:
    /// nothing happens.
    void requestSelectionPriority();

    /// The batch priority dialog (#1484), which lists the processes and is its own confirmation
    /// (#1539); on Apply, sets the picked value on each of them by identity.
    void renderBatchPriorityDialog();

    /// Opens the batch I/O priority dialog for every selected process still listed (#3551). None left:
    /// nothing happens.
    void requestSelectionIoPriority();

    /// The batch I/O priority dialog (#3551), its own confirmation as the batch priority dialog is; on
    /// Apply, sets the picked I/O priority on each listed process by identity.
    void renderBatchIoPriorityDialog();
    /// Shows a batch's one-line result in the toolbar, refreshing at once when any process was acted on (#2142).
    void showBatchOutcome(ProcessBatch::BatchRunOutcome outcome);

    /// The row menu's Set affinity... dialog (#1887), its own confirmation; on Apply, sets the chosen
    /// CPUs on the process it was opened for, by identity, and shows the result in the toolbar.
    void renderAffinityDialog();
    /// The row menu's Set scheduling policy... dialog (#3086), its own confirmation; on Apply, sets the chosen
    /// policy on the process it was opened for, by identity, and shows the result in the toolbar.
    void renderSchedPolicyDialog();
    /// Run new task (#3065): the dialog while open, and the program it asks for started on the row action worker.
    void renderRunTaskDialog();
    /// "/" (#3097): the Find box beside the filter while it is open; what is typed, and Enter, ask
    /// applyKeyboardInput() to jump to the matching row.
    void renderIncrementalSearchBox();
    /// Find handles (#3067): the dialog while open, searching @p snapshots' processes; a clicked result
    /// selects its process, and a double-click shows it in Process Details.
    void renderFindHandlesDialog(const std::vector<Domain::ProcessSnapshot>& snapshots);

    /// The confirmation dialog for a row-menu action, and the action once confirmed.
    void renderRowActionConfirm();

    /// Render a single process row
    /// @param proc The process to render.
    /// @param row Its place in the tree (depth, children, expanded) and its index in the adopted
    ///            generation, which its sparklines are found by; a list row is a root without children.
    void renderProcessRow(const Domain::ProcessSnapshot& proc, const ProcessTreeFlatten::ProcessTreeRow& row);
    /// The wall clock new-process highlighting compares start times with (#3060), read once a frame.
    double m_HighlightNowEpochSeconds = 0.0;
    int m_HighlightClockFrame = -1;

    /// The PID cell: the row's selectable (entered even when the column is scrolled out of view, so
    /// the row stays clickable, #962) and, when `columnVisible`, the right-aligned PID.
    void renderPidCell(const Domain::ProcessSnapshot& proc, const RowFormatCache& fmt, bool columnVisible);
    /// An exited row's PID cell (#3060): the PID text alone, with no selectable, menu or click.
    static void renderExitedPidCell(const Domain::ProcessSnapshot& proc, const RowFormatCache& fmt, bool columnVisible);

    /// The Name cell: the tree indent and expand/collapse control in tree view, then the name (#906),
    /// then, after a collapsed parent's name, its child count (#838).
    void renderNameCell(const Domain::ProcessSnapshot& proc, const RowFormatCache& fmt, const ProcessTreeFlatten::ProcessTreeRow& row);
};

} // namespace App
