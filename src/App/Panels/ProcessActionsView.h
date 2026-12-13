#pragma once

// Process Details' process-control buttons: Terminate / Kill / Suspend / Resume, the confirm dialog
// and its dispatch, the "Trace system calls (strace)" button (Linux, #182), "Create dump file..."
// (Windows, #807; ProcessDumpView), and the result line above them (#1179, slice 3). Drawn in the
// Overview's Actions block (ProcessActionsBlock, #1493), beside the priority control (ProcessPriorityView).
//
// The view owns only its UI state. The IProcessActions it dispatches to stays owned by the panel (the
// composition root's Platform::makeProcessActions() result) and is passed in each frame, with the
// capabilities and the target, so this class never creates a probe.
//
// Everything but render() is defined here, free of ImGui, so the confirm and result state can be
// tested against a mock IProcessActions without an ImGui context (test_ProcessActionsView.cpp).

#include "App/Panels/AffinityLayoutRead.h"
#include "App/Panels/ProcessActionRun.h"
#include "App/Panels/ProcessAffinityDialog.h"
#include "App/Panels/ProcessDumpView.h"
#include "App/Panels/ProcessSchedPolicyDialog.h"
#include "App/Panels/ProcessWaitChainDialog.h"
#include "App/Panels/RefusalOffer.h"
#include "App/Panels/ResultLine.h"
#include "App/Panels/VirusTotalLookup.h"
#include "Domain/ProcessState.h"
#include "Platform/CpuAffinity.h"
#include "Platform/CurrentProcess.h"
#include "Platform/IProcessActions.h"
#include "Platform/SchedPolicy.h"
#include "ProcessDetailsPanel_ActionHelpers.h"
#include "UI/IconsFontAwesome6.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <format>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>

namespace App
{

namespace Detail
{

/// Whether this session may raise a process's priority again after lowering it (#4793), for the confirms' text
/// (Detail::confirmBody()). Linux: only with CAP_SYS_NICE, which canSetRealtimeSchedPolicy reads from TaskSmack's own
/// effective set; an unprivileged user can lower a priority but not raise it. Windows restores a priority class freely.
[[nodiscard]] constexpr bool sessionCanRaisePriority(const Platform::ProcessActionCapabilities& capabilities) noexcept
{
#ifdef _WIN32
    static_cast<void>(capabilities);
    return true;
#else
    return capabilities.canSetRealtimeSchedPolicy;
#endif
}

/// Whether the platform can run @p action, from its ProcessActionCapabilities. A button whose action
/// it cannot run is not drawn; its grid cell is left empty. ProcessAction::None is never available.
[[nodiscard]] constexpr bool isActionAvailable(const Platform::ProcessActionCapabilities& capabilities, ProcessAction action) noexcept
{
    switch (action)
    {
    case ProcessAction::Terminate:
        return capabilities.canTerminate;
    case ProcessAction::Kill:
        return capabilities.canKill;
    case ProcessAction::Stop:
        return capabilities.canStop;
    case ProcessAction::Resume:
        return capabilities.canContinue;
    case ProcessAction::SignalHangup:
    case ProcessAction::SignalInterrupt:
    case ProcessAction::SignalQuit:
    case ProcessAction::SignalUser1:
    case ProcessAction::SignalUser2:
        return capabilities.canSendSignals;
    case ProcessAction::EfficiencyModeOn:
    case ProcessAction::EfficiencyModeOff:
        return capabilities.canSetEfficiencyMode;
    case ProcessAction::SetRealtimePriority:
        return capabilities.canSetRealtimePriority;
    case ProcessAction::None:
        break;
    }
    return false;
}

/// Whether F9 may ask to confirm Kill on @p target (#170): the platform can kill, there is a target
/// (PID > 0), and no confirm is pending (@p confirmPending: requested, open, or holding a captured action
/// and target), so the shortcut never replaces an action already being confirmed. Shared by the Actions
/// block and the Processes table's row-menu confirm.
[[nodiscard]] constexpr bool killShortcutAllowed(const Platform::ProcessActionCapabilities& capabilities,
                                                 const Platform::ProcessTarget& target,
                                                 bool confirmPending) noexcept
{
    return isActionAvailable(capabilities, ProcessAction::Kill) && target.pid > 0 && !confirmPending;
}

/// One button of the Actions block's button row. The label is also the button's ImGui ID.
struct ActionButtonSpec
{
    ProcessAction action = ProcessAction::None;
    const char* label = "";
    const char* tooltip = "";
};

/// The Actions block's buttons in row order: Terminate and Kill, then Suspend and Resume.
/// Terminate and Kill are drawn in the danger colour (isDestructiveAction(), #1273).
/// "Suspend", not "Pause": the same word as the confirm dialog and the result line (#1203).
inline constexpr std::array<ActionButtonSpec, 4> ACTION_BUTTONS{
    {
        {
            .action = ProcessAction::Terminate,
            .label = ICON_FA_XMARK " Terminate",
            .tooltip = "Ask the process to exit: it can save its work first, or refuse",
        },
        {.action = ProcessAction::Kill, .label = ICON_FA_SKULL " Kill", .tooltip = "Force terminate (cannot be caught or ignored)"},
        {.action = ProcessAction::Stop, .label = ICON_FA_PAUSE " Suspend", .tooltip = "Suspend the process until it is resumed"},
        {.action = ProcessAction::Resume, .label = ICON_FA_PLAY " Resume", .tooltip = "Resume a suspended process"},
    },
};

/// How long a success's result line stays up, in seconds; a failure's stays (ResultLine.h, #4757).
inline constexpr float ACTION_RESULT_SECONDS = 5.0F;

/// The "Trace system calls (strace)" button's label, also its ImGui ID.
inline constexpr const char* SYSCALL_TRACE_LABEL = ICON_FA_TERMINAL " Trace system calls (strace)";
/// The Actions card's Set affinity... button (#1887), opening ProcessAffinityDialog.
inline constexpr const char* SET_AFFINITY_LABEL = ICON_FA_MICROCHIP " Set affinity...";
/// The Actions card's Set scheduling policy... button (#3086, Linux), opening ProcessSchedPolicyDialog.
inline constexpr const char* SET_SCHED_POLICY_LABEL = ICON_FA_CLOCK " Set scheduling policy...";

/// How the trace button is drawn.
enum class SyscallTraceButtonState : std::uint8_t
{
    Hidden,   ///< The platform has no such action (Windows): nothing is drawn.
    Disabled, ///< Drawn greyed out; the tooltip says why.
    Enabled,
};

struct SyscallTraceButton
{
    SyscallTraceButtonState state = SyscallTraceButtonState::Hidden;
    const char* tooltip = "";
};

/// The trace button for @p capabilities (found once, when the platform's actions were made) and the
/// selected @p target: hidden where the platform has no tracer at all, disabled with the reason when
/// strace or a terminal is missing or nothing is selected, otherwise enabled. It asks for no confirm:
/// tracing only watches the process (pausing it just for the instant strace attaches).
[[nodiscard]] constexpr SyscallTraceButton syscallTraceButton(const Platform::ProcessActionCapabilities& capabilities,
                                                              const Platform::ProcessTarget& target) noexcept
{
    switch (capabilities.syscallTrace)
    {
    case Platform::SyscallTraceAvailability::Unsupported:
        return {.state = SyscallTraceButtonState::Hidden, .tooltip = ""};
    case Platform::SyscallTraceAvailability::NoTracer:
    case Platform::SyscallTraceAvailability::NoTerminal:
        return {.state = SyscallTraceButtonState::Disabled, .tooltip = Platform::syscallTraceUnavailableReason(capabilities.syscallTrace)};
    case Platform::SyscallTraceAvailability::Available:
        break;
    }
    if (target.pid <= 0)
    {
        return {.state = SyscallTraceButtonState::Disabled, .tooltip = "Select a process to trace"};
    }
    return {
        .state = SyscallTraceButtonState::Enabled,
        .tooltip = "Open a terminal running strace attached to this process, showing each system call it makes. "
                   "Close the window or press Ctrl+C there to stop tracing; the process keeps running.",
    };
}

/// The Efficiency mode toggle's label (#3071), also its ImGui ID: a checkbox in Process Details' Actions
/// card, a checked menu item in the Processes table's row menu.
inline constexpr const char* EFFICIENCY_MODE_LABEL = ICON_FA_LEAF " Efficiency mode###EfficiencyMode";

/// How the Efficiency mode toggle is drawn (#3071).
enum class EfficiencyModeToggleState : std::uint8_t
{
    Hidden,   ///< The platform has no Efficiency mode (Linux, the synthetic scenario): nothing is drawn.
    Disabled, ///< Drawn greyed out; the tooltip says why.
    Enabled,
};

struct EfficiencyModeToggle
{
    EfficiencyModeToggleState state = EfficiencyModeToggleState::Hidden;
    const char* tooltip = "";
};

/// The Efficiency mode toggle for @p capabilities and @p target (#3071), checked when @p on: hidden where
/// the platform has none, disabled with the reason for a selection of several processes (@p batchCount,
/// the row menu's: it is set one process at a time, as in Task Manager), no process, one whose identity
/// isn't confirmed yet, or while another action runs (@p actionRunning); otherwise enabled, its tooltip
/// saying what a click does.
[[nodiscard]] constexpr EfficiencyModeToggle efficiencyModeToggle(const Platform::ProcessActionCapabilities& capabilities,
                                                                  const Platform::ProcessTarget& target,
                                                                  bool on,
                                                                  bool actionRunning,
                                                                  std::size_t batchCount = 0) noexcept
{
    if (!capabilities.canSetEfficiencyMode)
    {
        return {.state = EfficiencyModeToggleState::Hidden, .tooltip = ""};
    }
    if (batchCount > 1)
    {
        return {.state = EfficiencyModeToggleState::Disabled, .tooltip = "Efficiency mode is turned on or off for one process at a time"};
    }
    if (target.pid <= 0)
    {
        return {.state = EfficiencyModeToggleState::Disabled, .tooltip = "Select a process to put in Efficiency mode"};
    }
    if (target.startTimeTicks == 0)
    {
        return {
            .state = EfficiencyModeToggleState::Disabled,
            .tooltip = "TaskSmack can't confirm which process this is yet, so it won't change its Efficiency mode",
        };
    }
    if (actionRunning)
    {
        return {.state = EfficiencyModeToggleState::Disabled, .tooltip = "Another action is still running"};
    }
#ifdef _WIN32
    if (on)
    {
        return {
            .state = EfficiencyModeToggleState::Enabled,
            .tooltip = "Turn Efficiency mode off: Windows schedules the process as before, and its priority is restored",
        };
    }
    return {
        .state = EfficiencyModeToggleState::Enabled,
        .tooltip = "Run the process at Idle priority on Windows' power-saving scheduling (EcoQoS), as Task Manager's "
                   "Efficiency mode does: it uses less power, and may run slower",
    };
#else
    // Linux (#3202): nice 19 and, where it can, the cgroup's lowest CPU weight. A session that can't raise a priority
    // again says so both ways (#4793): there, turning it off needs an Administrator session.
    const bool canRaise = sessionCanRaisePriority(capabilities);
    if (on)
    {
        return {
            .state = EfficiencyModeToggleState::Enabled,
            .tooltip = canRaise ? "Turn Efficiency mode off: the process's priority, and its cgroup's CPU weight, are restored"
                                : "Turn Efficiency mode off: that raises the process's priority again, which this session "
                                  "usually can't do; it needs TaskSmack (Administrator)",
        };
    }
    return {
        .state = EfficiencyModeToggleState::Enabled,
        .tooltip = canRaise ? "Run the process at nice 19, the lowest priority, as Task Manager's Efficiency mode does on Windows: it "
                              "yields the CPU to other work, and may run slower"
                            : "Run the process at nice 19, the lowest priority, as Task Manager's Efficiency mode does on Windows: it "
                              "yields the CPU to other work, and may run slower. This session can't raise a priority again, so "
                              "turning it off needs TaskSmack (Administrator)",
    };
#endif
}

/// Set Realtime priority (#3429, Windows): the row menu's item, also its ImGui ID.
inline constexpr const char* SET_REALTIME_PRIORITY_LABEL = ICON_FA_TRIANGLE_EXCLAMATION " Set Realtime priority...###SetRealtimePriority";
/// The same, as the button under Process Details' priority slider.
inline constexpr const char* SET_REALTIME_PRIORITY_BUTTON_LABEL = ICON_FA_TRIANGLE_EXCLAMATION " Set Realtime...###SetRealtimePriority";

/// How Set Realtime priority is drawn (#3429).
enum class RealtimePriorityState : std::uint8_t
{
    Hidden,   ///< The platform can't set it (Linux, the synthetic scenario), or a selection of several: nothing is drawn.
    Disabled, ///< Drawn greyed out; the tooltip says why.
    Enabled,
};

struct RealtimePriorityItem
{
    RealtimePriorityState state = RealtimePriorityState::Hidden;
    const char* tooltip = "";
};

/// Set Realtime priority for @p capabilities and @p target, whose class is Realtime already when
/// @p isRealtime (#3429): hidden where the platform can't set it and for a selection of several
/// (@p batchCount, the row menu's), disabled with the reason for no process, one whose identity isn't
/// confirmed yet, one already at Realtime, while another action runs (@p actionRunning), or while
/// Process Details' priority slider applies a change to it (@p priorityApplying: the two would race, and
/// the older could land last); otherwise enabled, its tooltip warning what it does. A press always asks
/// to confirm, with the warning.
[[nodiscard]] constexpr RealtimePriorityItem realtimePriorityItem(const Platform::ProcessActionCapabilities& capabilities,
                                                                  const Platform::ProcessTarget& target,
                                                                  bool isRealtime,
                                                                  bool actionRunning,
                                                                  std::size_t batchCount = 0,
                                                                  bool priorityApplying = false) noexcept
{
    if (!capabilities.canSetRealtimePriority || batchCount > 1)
    {
        return {.state = RealtimePriorityState::Hidden, .tooltip = ""};
    }
    if (target.pid <= 0)
    {
        return {.state = RealtimePriorityState::Disabled, .tooltip = "Select a process to set its priority"};
    }
    if (target.startTimeTicks == 0)
    {
        return {
            .state = RealtimePriorityState::Disabled,
            .tooltip = "TaskSmack can't confirm which process this is yet, so it won't change its priority",
        };
    }
    if (isRealtime)
    {
        return {.state = RealtimePriorityState::Disabled, .tooltip = "The process already runs at Realtime"};
    }
    if (actionRunning)
    {
        return {.state = RealtimePriorityState::Disabled, .tooltip = "Another action is still running"};
    }
    if (priorityApplying)
    {
        return {.state = RealtimePriorityState::Disabled, .tooltip = "Waiting for the priority change being applied to finish"};
    }
    return {
        .state = RealtimePriorityState::Enabled,
        .tooltip = "Run the process at the Realtime priority class, ahead of Windows' own work. A busy Realtime process "
                   "can make the desktop unresponsive, so TaskSmack asks first. Needs administrator rights.",
    };
}

/// @p toggle, held while another priority change for the same process runs (#3467): Efficiency mode sets
/// the priority too. An enabled toggle is greyed out with @p heldReason; any other, and every toggle when
/// @p heldReason is null, is left as it is.
[[nodiscard]] constexpr EfficiencyModeToggle holdEfficiencyModeToggle(EfficiencyModeToggle toggle, const char* heldReason) noexcept
{
    if (toggle.state == EfficiencyModeToggleState::Enabled && heldReason != nullptr)
    {
        return {.state = EfficiencyModeToggleState::Disabled, .tooltip = heldReason};
    }
    return toggle;
}

/// @p item, held while a priority change for the same process runs in another panel (#3467): an enabled
/// item is greyed out with @p heldReason (PriorityChangesInFlight::holdReason()); any other, and every
/// item when @p heldReason is null, is left as it is.
[[nodiscard]] constexpr RealtimePriorityItem holdRealtimePriorityItem(RealtimePriorityItem item, const char* heldReason) noexcept
{
    if (item.state == RealtimePriorityState::Enabled && heldReason != nullptr)
    {
        return {.state = RealtimePriorityState::Disabled, .tooltip = heldReason};
    }
    return item;
}

/// "Opened strace for PID 321 in a new terminal" / "Could not trace PID 321: ...".
[[nodiscard]] inline ActionResultMessage formatSyscallTraceResult(std::int32_t pid, const Platform::ProcessActionResult& result)
{
    if (result.success)
    {
        return {.ok = true, .text = std::format("Opened strace for PID {} in a new terminal", pid)};
    }
    return {.ok = false, .text = std::format("Could not trace PID {}: {}", pid, result.errorMessage)};
}

} // namespace Detail

/// The Actions block's buttons, confirm dialog and result line for the process Process Details shows.
///
/// The process a confirm asks about is captured when its button is pressed: the dialog names that
/// process and the confirm acts only on it, never on whatever is selected by then. A selection
/// change, or a target that no longer matches the capture, closes the dialog unconfirmed.
class ProcessActionsView
{
  public:
    ProcessActionsView() = default;
    ~ProcessActionsView() = default;
    // Immovable (#4383): the work in flight holds a callback that captures this, so a moved view would
    // have its finish written through a dangling pointer. The panel holds it in place.
    ProcessActionsView(const ProcessActionsView&) = delete;
    ProcessActionsView& operator=(const ProcessActionsView&) = delete;
    ProcessActionsView(ProcessActionsView&&) = delete;
    ProcessActionsView& operator=(ProcessActionsView&&) = delete;

    /// Look up on VirusTotal's client and key (#3094), from Process Details each frame: the button shows only when
    /// VirusTotalLookup::offered() says so.
    void setVirusTotal(const VirusTotalLookup::Context& context)
    {
        m_VirusTotal = context;
    }

    /// The process a pending confirm is about, as it was when its button was pressed.
    struct ConfirmTarget
    {
        Platform::ProcessTarget target{.pid = -1, .startTimeTicks = 0};
        std::string processName;
    };

    /// Draws the result line, the confirm dialog while it is open, and the buttons @p capabilities
    /// allow: renderControls() and renderConfirmation() together, for a caller that draws both in one
    /// place. A button captures @p target and @p processName for its confirm; a confirmed action is
    /// dispatched to @p actions (which may be null: the result then says actions are unavailable) for
    /// that captured target.
    void render(Platform::IProcessActions* actions,
                const Platform::ProcessActionCapabilities& capabilities,
                const std::string& processName,
                const Platform::ProcessTarget& target);

    /// Draws the buttons @p capabilities allow, on one row at their labels' width, without the
    /// result line or the confirm dialog. The caller draws the header and names the process (the
    /// Overview's Actions block, #1493), draws renderResultLine() under its last row, and calls
    /// renderConfirmation() every frame from a scope that always runs.
    ///
    /// The row ends with "Trace system calls (strace)" where the platform has it (#182), at its own
    /// label's width; like any button that does not fit, it starts a new row. It has no confirm, so a
    /// press launches through @p actions at once (null: the result says actions are unavailable).
    ///
    /// Then "Set affinity..." where the platform can (#1887), placed the same way; it opens the affinity
    /// dialog with @p currentAffinity's CPUs ticked (null: every CPU), for the process captured now.
    ///
    /// Then "Set scheduling policy..." where the platform can (#3086, Linux), placed the same way; it opens
    /// the policy dialog with @p currentSchedPolicy chosen when it offers that one (FIFO and RR at
    /// @p currentRtPriority, #3219), for the process captured now.
    ///
    /// Then "Create dump file..." where the platform can write one (#807), placed the same way; it asks
    /// to confirm a dump of the process captured now, into the temp folder.
    ///
    /// Then "Analyze wait chain..." where the platform can read one (#3084), placed the same way; it opens
    /// the wait chain dialog for the process captured now, which reads its chains on a worker.
    ///
    /// Then the Efficiency mode checkbox where the platform has it (#3071), placed the same way and
    /// checked when @p efficiencyMode: ticking it asks to confirm, as Task Manager does; unticking it
    /// turns Efficiency mode off at once (requestEfficiencyModeToggle()).
    ///
    /// @p stateCode (Domain::processStateCode()) disables Suspend or Resume where it would do nothing (#4757).
    void renderControls(Platform::IProcessActions* actions,
                        const Platform::ProcessActionCapabilities& capabilities,
                        const std::string& processName,
                        const Platform::ProcessTarget& target,
                        const Platform::CpuAffinity* currentAffinity = nullptr,
                        bool efficiencyMode = false,
                        Platform::SchedPolicy currentSchedPolicy = Platform::SchedPolicy::Unknown,
                        std::uint32_t currentRtPriority = 0,
                        char stateCode = Domain::UNKNOWN_PROCESS_STATE.code);

    /// Draws the last action's result line, when there is one, with "Authenticate and retry" beside a
    /// permission refusal the platform can retry as an administrator (#2308).
    void renderResultLine()
    {
        renderResultFeedback();
    }

    /// Whether the result line offers "Authenticate and retry" (#2308).
    /// Not for a refused priority change (Set Realtime priority, Efficiency mode) while another priority
    /// change for the process runs (holdPriorityChanges(), #3429, #3467): the two would race.
    [[nodiscard]] bool offersAuthenticateAndRetry() const noexcept
    {
        return refusalOffer() == RefusalOfferKind::Retry;
    }

    /// Whether the result line offers "Restart as administrator..." (#3658): the action was refused for want of
    /// permission, and there is no helper to retry it, but TaskSmack can restart elevated.
    [[nodiscard]] bool offersRestartAsAdministrator() const noexcept
    {
        return refusalOffer() == RefusalOfferKind::Restart;
    }

    /// What the result line offers beside it now (drawRefusalOffer()): nothing while an action runs, and no
    /// "Authenticate and retry" for a priority change held for another (offersAuthenticateAndRetry()).
    [[nodiscard]] RefusalOfferKind refusalOffer() const noexcept
    {
        const Retry* retry = m_Offer.retry();
        const bool retryHeld = retry != nullptr && m_PriorityHoldReason != nullptr && Detail::changesPriority(retry->action.kind);
        return m_Offer.shown(m_ActionRun.busy(), retryHeld);
    }

    /// Why this view's priority changes for the shown process wait, or null when they needn't (#3429,
    /// #3467): the Priority card's Apply (or its retry) runs, or the Processes table has a priority change
    /// for the process in flight. The Efficiency mode checkbox is greyed out with @p reason meanwhile, and
    /// "Authenticate and retry" for a refused Set Realtime priority or Efficiency mode change isn't offered,
    /// so the two never set the priority at once and the older can't land last. The caller sets it each
    /// frame, before rendering.
    void holdPriorityChanges(const char* reason) noexcept
    {
        m_PriorityHoldReason = reason;
    }

    /// Presses "Authenticate and retry", for tests.
    void retryAuthorizedForTesting()
    {
        retryAuthorized();
    }

    /// Width the buttons renderControls() draws for @p capabilities need, at the current font (needs
    /// an ImGui frame): the process-control row, or the widest button after it when that is wider --
    /// each of those starts a row of its own whenever it does not fit after the others, so the block
    /// never needs two on one line. @p virusTotalOffered counts Look up on VirusTotal
    /// (virusTotalOffered(), #3813). 0 when the platform has none of the buttons.
    [[nodiscard]] static float buttonsRowWidth(const Platform::ProcessActionCapabilities& capabilities, bool virusTotalOffered);

    /// Whether renderControls() draws Look up on VirusTotal for @p capabilities, with setVirusTotal()'s
    /// client and key (VirusTotalLookup::offered()).
    [[nodiscard]] bool virusTotalOffered(const Platform::ProcessActionCapabilities& capabilities) const noexcept
    {
        return VirusTotalLookup::offered(capabilities, m_VirusTotal);
    }

    /// Width of the Look up on VirusTotal button at the current font, or 0 where it is not @p offered (#3813).
    [[nodiscard]] static float virusTotalButtonWidth(bool offered);

    /// Width of the trace button for @p capabilities at the current font (needs an ImGui frame), or 0
    /// where it is hidden (Detail::SyscallTraceButtonState::Hidden).
    [[nodiscard]] static float syscallTraceButtonWidth(const Platform::ProcessActionCapabilities& capabilities);

    /// Width of the Set affinity... button for @p capabilities at the current font, or 0 where the
    /// platform can't set affinity (#1887).
    [[nodiscard]] static float setAffinityButtonWidth(const Platform::ProcessActionCapabilities& capabilities);

    /// Width of the Set scheduling policy... button for @p capabilities at the current font, or 0 where the
    /// platform can't set a scheduling policy (#3086).
    [[nodiscard]] static float setSchedPolicyButtonWidth(const Platform::ProcessActionCapabilities& capabilities);

    /// Width of the Create dump file... button for @p capabilities at the current font, or 0 where the
    /// platform can't write a dump (#807).
    [[nodiscard]] static float createDumpButtonWidth(const Platform::ProcessActionCapabilities& capabilities);

    /// Width of the Analyze wait chain... button for @p capabilities at the current font, or 0 where the
    /// platform can't read a wait chain (#3084).
    [[nodiscard]] static float analyzeWaitChainButtonWidth(const Platform::ProcessActionCapabilities& capabilities);

    /// Width of the Efficiency mode checkbox, box and label, for @p capabilities at the current font, or 0
    /// where the platform has no Efficiency mode (#3071).
    [[nodiscard]] static float efficiencyModeToggleWidth(const Platform::ProcessActionCapabilities& capabilities);

    /// Submits the confirm dialog while a confirm is pending, and closes it unconfirmed after a
    /// selection change or when @p liveTarget is no longer the captured process; a confirmed action is
    /// dispatched to @p actions. Kept apart from the buttons so it runs even when they are not drawn:
    /// ProcessDetailsPanel calls it at panel scope, since the Actions block's child is skipped while it
    /// is scrolled out of view, and F9 must still open its Kill confirm then (#1493).
    /// The affinity dialog (#1887) and the scheduling policy dialog (#3086) run here too, each closed unapplied
    /// when @p liveTarget is no longer the process it was opened for; and the dump's confirm, progress and result (#807), its
    /// confirm closed unconfirmed the same way. And the wait chain dialog (#3084), which names its own
    /// process, so it stays up whatever is selected.
    void renderConfirmation(Platform::IProcessActions* actions, const Platform::ProcessTarget& liveTarget)
    {
        m_ActionRun.update(); // a confirmed action, trace launch or affinity change that has finished (#2305)
        renderConfirmDialog(actions, liveTarget);
        renderAffinityDialog(actions, liveTarget);
        renderSchedPolicyDialog(actions, liveTarget);
        m_DumpView.render(actions, &liveTarget);
        m_WaitChainDialog->render();
    }

    /// The dump's state (#807), for tests.
    [[nodiscard]] ProcessDumpView& dumpView() noexcept
    {
        return m_DumpView;
    }

    /// The wait chain dialog (#3084), for tests: open after Analyze wait chain... is pressed.
    [[nodiscard]] ProcessWaitChainDialog& waitChainDialog() noexcept
    {
        return *m_WaitChainDialog;
    }

    /// Before the panel's IProcessActions goes away: a wait chain read still running is stopped and waited for.
    void shutdownWaitChainDialog()
    {
        m_WaitChainDialog->shutdown();
    }

    /// The affinity dialog, for tests: open after Set affinity... is pressed.
    [[nodiscard]] ProcessAffinityDialog& affinityDialog() noexcept
    {
        return m_AffinityDialog;
    }

    /// The scheduling policy dialog, for tests: open after Set scheduling policy... is pressed (#3086).
    [[nodiscard]] ProcessSchedPolicyDialog& schedPolicyDialog() noexcept
    {
        return m_SchedPolicyDialog;
    }

    /// The update path (#3182): starts the one read of @p actions' CPU layout on its worker, early, so
    /// Set affinity... normally finds it read (null @p actions: none), and hands a layout that has
    /// arrived to a dialog opened before it did. @p actions must outlive this view.
    void updateAffinityLayout(const Platform::IProcessActions* actions)
    {
        m_AffinityLayout.start(actions);
        takeAffinityLayout(false);
    }

    /// Waits for the CPU layout's read, if one was started, and hands the layout to a dialog awaiting it,
    /// as a later frame would: for tests, which press Set affinity... and then tick its boxes.
    void waitForAffinityLayoutForTesting()
    {
        takeAffinityLayout(true);
    }

    /// Advances the result line's timeout by @p deltaSeconds, clearing the line once it runs out.
    void tick(float deltaSeconds) noexcept
    {
        if (m_Offer.tick(deltaSeconds))
        {
            m_LastResult = {};
        }
    }

    /// A new sample of the process was taken in: the state it was given before a Suspend or Resume ages out (#4757).
    void onSample() noexcept
    {
        if (m_OldStateSamples > 0)
        {
            --m_OldStateSamples;
        }
    }

    /// A different process was selected: drop the pending confirm and its captured target, have the
    /// next render() close the dialog if ImGui still has it open, and drop the result line. A dismissal
    /// is queued only when a confirm was pending or open: queued with nothing to close, it would wait
    /// for the next render() and close the next confirm requested before it, such as F9's (#170).
    void onSelectionChanged() noexcept
    {
        m_DismissPending = m_DismissPending || confirmPending();
        cancelConfirm();
        m_AffinityDialog.dismiss();
        m_SchedPolicyDialog.dismiss();
        m_OldStateSamples = 0;
        m_DumpView.onSelectionChanged(); // its confirm only: a dump already running goes on
        m_LastResult = {};
        m_Offer.clear(); // never offer to retry an action on a process no longer shown
        ++m_Generation;  // an action still running reports to nobody: its process is no longer shown (#2389)
    }

    /// Whether a confirm is requested, open, or holds a captured action and target.
    [[nodiscard]] bool confirmPending() const noexcept
    {
        return m_ShowConfirmDialog || m_ConfirmAction != Detail::ProcessAction::None;
    }

    /// The dialog closed without acting (Cancel, or dismissed): nothing is pending any more, so
    /// pendingAction() is None, confirmTarget() has PID -1, and dispatchConfirmed() does nothing.
    void cancelConfirm() noexcept
    {
        m_ShowConfirmDialog = false;
        m_ConfirmAction = Detail::ProcessAction::None;
        m_ConfirmTarget = {};
    }

    /// A button was pressed: ask to confirm @p action on @p target, named @p processName.
    void requestAction(Detail::ProcessAction action, const Platform::ProcessTarget& target, std::string processName)
    {
        m_ConfirmAction = action;
        m_ConfirmTarget = {.target = target, .processName = std::move(processName)};
        m_ShowConfirmDialog = true;
    }

    /// One of the block's buttons was pressed for @p target: asks to confirm @p action, or runs it at once through
    /// @p actions (null: unavailable) when it needs no confirm (Detail::confirmsFirst(), #4757).
    void pressAction(Platform::IProcessActions* actions,
                     Detail::ProcessAction action,
                     const Platform::ProcessTarget& target,
                     std::string processName)
    {
        if (Detail::confirmsFirst(action))
        {
            requestAction(action, target, std::move(processName));
            return;
        }
        runProcessAction(actions, action, target);
    }

    /// F9 (#170): ask to confirm Kill on @p target, as the Kill button does, capturing it now. Refused
    /// (returns false, nothing changes) when Detail::killShortcutAllowed() says no: the platform cannot
    /// kill, there is no target (PID <= 0), or another confirm is pending -- requested, open, or holding
    /// a captured action, so the shortcut never replaces it -- or a dump's dialog is up (#807). Only ever
    /// opens the dialog: the kill itself still needs the dialog's own button (dispatchConfirmed()).
    bool requestKillShortcut(const Platform::ProcessActionCapabilities& capabilities,
                             const Platform::ProcessTarget& target,
                             std::string processName)
    {
        // Not while an action runs either: the Kill button is disabled then, and a confirmed kill would only
        // be refused with "Another action is still running" (#2390)
        if (!Detail::killShortcutAllowed(capabilities, target, confirmPending() || m_DumpView.active() || m_ActionRun.busy()))
        {
            return false;
        }
        // Nothing is pending, so a dismissal still queued has no dialog of its own to close; left
        // queued, the next render() would close this confirm as soon as it opens.
        m_DismissPending = false;
        requestAction(Detail::ProcessAction::Kill, target, std::move(processName));
        return true;
    }

    /// Whether the dialog must be closed unconfirmed this frame, given the selection's @p liveTarget:
    /// after a selection change (once; the request is consumed), or while a confirm is pending for a
    /// different process than the one now selected.
    [[nodiscard]] bool takeDismiss(const Platform::ProcessTarget& liveTarget) noexcept
    {
        const bool selectionChanged = std::exchange(m_DismissPending, false);
        const bool targetMoved = m_ShowConfirmDialog && !Platform::mayStillBe(m_ConfirmTarget.target, liveTarget);
        if (targetMoved)
        {
            cancelConfirm();
        }
        return selectionChanged || targetMoved;
    }

    /// The confirm dialog's action was pressed: run the pending action on the captured target through
    /// @p actions (null gives an "unavailable" error rather than a dereference) on the action worker
    /// (#2305), and clear the pending confirm, so it runs once; the result line shows its progress, then
    /// its result. With nothing pending this does nothing at all: no platform call, and the result line
    /// is left as it is.
    void dispatchConfirmed(Platform::IProcessActions* actions)
    {
        if (m_ConfirmAction == Detail::ProcessAction::None)
        {
            return;
        }
        const Detail::ProcessAction action = m_ConfirmAction;
        const Platform::ProcessTarget target = m_ConfirmTarget.target;
        cancelConfirm();
        runProcessAction(actions, action, target);
    }

    /// The Efficiency mode checkbox was clicked for @p target, in Efficiency mode now when @p on (#3071):
    /// off asks to confirm turning it on, as Task Manager does; on turns it off at once through @p actions
    /// (null: unavailable), on the action worker, with the result line and a retry as any action's.
    void
    requestEfficiencyModeToggle(Platform::IProcessActions* actions, const Platform::ProcessTarget& target, std::string processName, bool on)
    {
        if (!on)
        {
            requestAction(Detail::ProcessAction::EfficiencyModeOn, target, std::move(processName));
            return;
        }
        runProcessAction(actions, Detail::ProcessAction::EfficiencyModeOff, target);
    }

    /// The trace button was pressed: open strace on @p target through @p actions (null gives an
    /// "unavailable" error) on the action worker, and show the outcome in the result line. The worker
    /// returns once the terminal has started; it never waits for the trace.
    void launchSyscallTrace(Platform::IProcessActions* actions, const Platform::ProcessTarget& target)
    {
        runAction(
            actions,
            std::format("Starting a trace of PID {}...", target.pid),
            [actions, target] { return actions->launchSyscallTrace(target); },
            [pid = target.pid](const Platform::ProcessActionResult& result) { return Detail::formatSyscallTraceResult(pid, result); },
            std::nullopt); // a trace runs as the user, in a terminal: not one the helper does
    }

    /// Whether an action runs on the worker now (#2305): the action buttons are disabled meanwhile.
    [[nodiscard]] bool actionRunning() const noexcept
    {
        return m_ActionRun.busy();
    }

    /// Waits for the running action and takes its result in, as the next frame would: for tests, which
    /// read the result line straight after dispatching.
    void waitForActionForTesting()
    {
        m_ActionRun.update(/*wait=*/true);
    }

    /// Whether the confirm dialog is open, or requested to open this frame.
    [[nodiscard]] bool confirmRequested() const noexcept
    {
        return m_ShowConfirmDialog;
    }

    /// The action the confirm dialog asks about (None when nothing is pending).
    [[nodiscard]] Detail::ProcessAction pendingAction() const noexcept
    {
        return m_ConfirmAction;
    }

    /// The process the pending confirm is about (PID -1 when nothing is pending).
    [[nodiscard]] const ConfirmTarget& confirmTarget() const noexcept
    {
        return m_ConfirmTarget;
    }

    /// Whether a priority change is asked about or running here (#3429): Set Realtime priority or Efficiency
    /// mode (#3467, Detail::changesPriority()) pending its confirm, running, or retried as an administrator.
    /// The Priority card holds its own Apply meanwhile, so
    /// the two never set the same process's priority at once and the older one can't land last.
    [[nodiscard]] bool priorityChangeInFlight() const noexcept
    {
        return priorityChangeTarget().has_value();
    }

    /// The process priorityChangeInFlight()'s change is for (#3467): the confirm's captured process, or the
    /// one the running change was started for, which a selection change since doesn't move. Process Details
    /// publishes it, so the Processes table holds its own priority controls for that process meanwhile.
    [[nodiscard]] std::optional<Platform::ProcessTarget> priorityChangeTarget() const noexcept
    {
        if (Detail::changesPriority(m_ConfirmAction))
        {
            return m_ConfirmTarget.target;
        }
        if (m_ActionRun.busy())
        {
            return m_RunPriorityTarget;
        }
        return std::nullopt;
    }

    /// Takes a finished action's result in, as renderConfirmation() does: from the panel's update path too
    /// (#3467), so a change that finished while the tab was hidden no longer holds the Processes table's
    /// priority controls until the tab is shown again. Never waits.
    void updateActionRun()
    {
        m_ActionRun.update();
    }

    /// The result line's Dismiss (#4757): the line goes, with what it offered.
    void dismissResult() noexcept
    {
        m_LastResult = {};
        m_Offer.showLine(0.0F);
    }

    /// The result line, empty when there is nothing to show.
    [[nodiscard]] const Detail::ActionResultMessage& lastResult() const noexcept
    {
        return m_LastResult;
    }

  private:
    /// Turns an action's result into the result line.
    using ResultFormat = std::function<Detail::ActionResultMessage(const Platform::ProcessActionResult&)>;

    /// Runs @p action on @p target through @p actions on the action worker, worded as its result line and
    /// retried as an administrator as any ProcessAction is.
    void runProcessAction(Platform::IProcessActions* actions, Detail::ProcessAction action, const Platform::ProcessTarget& target)
    {
        runAction(
            actions,
            std::format("{} PID {}...", Detail::actionProgressLabel(action), target.pid),
            [actions, action, target] { return Detail::dispatchProcessAction(*actions, action, target); },
            [action, pid = target.pid](const Platform::ProcessActionResult& result)
            { return Detail::formatActionResultMessage(action, pid, result); },
            Detail::authorizedActionFor(action, target));
    }

    /// Runs @p work (a platform call through @p actions) on the action worker, showing @p pending until it
    /// finishes; @p format turns its result into the result line. Null @p actions is the "unavailable"
    /// result at once, without a worker. A permission refusal of @p retry, where the platform can ask
    /// for authorization, offers "Authenticate and retry" beside the result line (#2308).
    template<typename Work>
    void runAction(Platform::IProcessActions* actions,
                   std::string pending,
                   Work work,
                   ResultFormat format,
                   std::optional<Platform::AuthorizedAction> retry)
    {
        if (actions == nullptr)
        {
            showResult(format(Platform::ProcessActionResult::error("Process actions unavailable")));
            return;
        }
        if (m_ActionRun.busy())
        {
            showResult(format(Platform::ProcessActionResult::error("Another action is still running")));
            return;
        }
        // Set Realtime priority (#3429) and Efficiency mode set the priority, as the Priority card's Apply
        // does: never while another change for the process runs (holdPriorityChanges()), and the card holds
        // its Apply while this runs (priorityChangeInFlight()), and so does the Processes table (#3467).
        const bool setsPriority = retry.has_value() && Detail::changesPriority(retry->kind);
        if (setsPriority && m_PriorityHoldReason != nullptr)
        {
            showResult(format(Platform::ProcessActionResult::error(m_PriorityHoldReason)));
            return;
        }
        m_RunGeneration = m_Generation;
        m_RunPriorityTarget = setsPriority ? std::optional<Platform::ProcessTarget>{retry->target} : std::nullopt;
        m_RunChangesState = retry.has_value() && Detail::changesState(retry->kind);
        static_cast<void>(m_ActionRun.start(
            std::move(pending),
            std::move(work),
            // NOLINTNEXTLINE(clang-analyzer-cplusplus.NewDeleteLeaks) - the std::function moved into the finish is owned by it, not leaked
            [this, actions, generation = m_Generation, format = std::move(format), retry = std::move(retry)](
                const Platform::ProcessActionResult& result)
            {
                if (generation != m_Generation)
                {
                    return; // the selection changed while it ran: not this process's result to show (#2389)
                }
                showResult(format(result));
                if (m_RunChangesState && result.success)
                {
                    m_OldStateSamples = OLD_STATE_SAMPLES;
                }
                // Authenticate and retry through the helper, or with none, Restart as administrator... (#3658).
                std::optional<Retry> redo;
                if (retry.has_value())
                {
                    redo = Retry{.action = *retry, .actions = actions, .format = format};
                }
                static_cast<void>(
                    m_Offer.offer(result.permissionDenied, std::move(redo), actions->actionCapabilities().canAuthorizeInteractively));
            }));
    }

    /// The result line's "Authenticate and retry" was pressed: the refused action again, as an
    /// administrator, after the password prompt (IProcessActions::runAuthorized(), #2308).
    void retryAuthorized()
    {
        if (!offersAuthenticateAndRetry())
        {
            return;
        }
        std::optional<Retry> taken = m_Offer.takeRetry();
        if (!taken.has_value())
        {
            return;
        }
        Retry retry = std::move(*taken);
        const std::optional<Platform::ProcessTarget> priorityTarget =
            Detail::changesPriority(retry.action.kind) ? std::optional<Platform::ProcessTarget>{retry.action.target} : std::nullopt;
        const bool changesState = Detail::changesState(retry.action.kind);
        runAction(
            retry.actions,
            std::format("Waiting for authorization to act on PID {}...", retry.action.target.pid),
            [actions = retry.actions, action = retry.action](const std::stop_token& stopToken)
            { return actions->runAuthorized(action, stopToken); },
            std::move(retry.format),
            std::nullopt);                    // a refusal to the administrator isn't offered again
        m_RunPriorityTarget = priorityTarget; // runAction() can't tell from the retry it was given, which is none
        m_RunChangesState = changesState;
    }

    /// Takes in the CPU layout's read once it has finished, and hands the layout to an affinity dialog
    /// awaiting it. Never waits, unless @p wait (tests).
    void takeAffinityLayout(bool wait)
    {
        const Platform::CpuAffinityLayout* layout = m_AffinityLayout.layout(wait);
        if (layout != nullptr && m_AffinityDialog.awaitingLayout())
        {
            m_AffinityDialog.setLayout(*layout);
        }
    }

    void showResult(Detail::ActionResultMessage message) noexcept
    {
        m_LastResult = std::move(message);
        m_Offer.showLine(
            ResultLine::secondsFor(m_LastResult.failed(), Detail::ACTION_RESULT_SECONDS)); // the last action's offer goes with its line
    }

    void renderResultFeedback();
    void renderConfirmDialog(Platform::IProcessActions* actions, const Platform::ProcessTarget& liveTarget);
    /// Returns whether any button was drawn, so the trace button knows whether to follow on the row.
    bool renderButtons(Platform::IProcessActions* actions,
                       const Platform::ProcessActionCapabilities& capabilities,
                       const std::string& processName,
                       const Platform::ProcessTarget& target,
                       char stateCode);
    /// Set affinity... (#1887): at the row's end at its own width, as the trace button is. A press opens
    /// the dialog with @p actions' CPU layout (null: none) to group its boxes by (#1881), as read once on
    /// its worker; before that has arrived, the dialog opens awaiting it (#3182).
    void renderSetAffinityButton(const Platform::IProcessActions* actions,
                                 const Platform::ProcessActionCapabilities& capabilities,
                                 const std::string& processName,
                                 const Platform::ProcessTarget& target,
                                 const Platform::CpuAffinity* currentAffinity,
                                 bool afterButtons);
    /// The affinity dialog while it is open; closed unapplied once @p liveTarget moves on. Apply sets
    /// the CPUs through @p actions (null: unavailable) and shows the result line.
    void renderAffinityDialog(Platform::IProcessActions* actions, const Platform::ProcessTarget& liveTarget);
    /// The process's policy and real-time priority, as the snapshot has them, for the dialog to open with.
    struct CurrentSchedPolicy
    {
        Platform::SchedPolicy policy = Platform::SchedPolicy::Unknown;
        std::uint32_t rtPriority = 0;
    };
    /// Set scheduling policy... (#3086): at the row's end at its own width, as the affinity button is. A press
    /// opens the dialog for @p target, with @p current chosen when the dialog offers it (any but Deadline).
    void renderSetSchedPolicyButton(const Platform::ProcessActionCapabilities& capabilities,
                                    const std::string& processName,
                                    const Platform::ProcessTarget& target,
                                    CurrentSchedPolicy current,
                                    bool afterButtons);
    /// The scheduling policy dialog while it is open; closed unapplied once @p liveTarget moves on. Apply sets
    /// the policy through @p actions (null: unavailable) and shows the result line.
    void renderSchedPolicyDialog(Platform::IProcessActions* actions, const Platform::ProcessTarget& liveTarget);
    void renderSyscallTraceButton(Platform::IProcessActions* actions,
                                  const Platform::ProcessActionCapabilities& capabilities,
                                  const Platform::ProcessTarget& target,
                                  bool afterButtons);
    /// Create dump file... (#807): at the row's end at its own width, as the trace button is. A press
    /// asks to confirm a dump of @p target into the remembered folder (else the temp folder), its free
    /// space read through @p actions (#2001).
    void renderCreateDumpButton(Platform::IProcessActions* actions,
                                const Platform::ProcessActionCapabilities& capabilities,
                                const std::string& processName,
                                const Platform::ProcessTarget& target,
                                bool afterButtons);
    /// Analyze wait chain... (#3084): at the row's end at its own width, as the trace button is. A press
    /// opens the wait chain dialog for @p target, read through @p actions.
    /// Look up on VirusTotal (#3094), on the row when it fits: hashes the image and asks on the action worker.
    void renderVirusTotalButton(Platform::IProcessActions* actions,
                                const Platform::ProcessActionCapabilities& capabilities,
                                const std::string& processName,
                                const Platform::ProcessTarget& target,
                                bool afterButtons);
    void renderAnalyzeWaitChainButton(Platform::IProcessActions* actions,
                                      const Platform::ProcessActionCapabilities& capabilities,
                                      const std::string& processName,
                                      const Platform::ProcessTarget& target,
                                      bool afterButtons);
    /// The Efficiency mode checkbox (#3071): at the row's end at its own width, as the trace button is,
    /// checked when @p on; disabled with the reason while it can't be used (Detail::efficiencyModeToggle()).
    void renderEfficiencyModeToggle(Platform::IProcessActions* actions,
                                    const Platform::ProcessActionCapabilities& capabilities,
                                    const std::string& processName,
                                    const Platform::ProcessTarget& target,
                                    bool on,
                                    bool afterButtons);

    /// A permission refusal "Authenticate and retry" would redo (#2308): the action, the actions it was
    /// refused through (the panel's, which outlive this view), and its result line's wording.
    struct Retry
    {
        Platform::AuthorizedAction action;
        Platform::IProcessActions* actions = nullptr;
        ResultFormat format;
    };
    // First: among the most-aligned members, and one that can go anywhere, so nothing pads before it (the padding check).
    RefusalOffer<Retry> m_Offer; ///< The result line's countdown, and its Retry or Restart as administrator (#2308, #3658)
    bool m_ShowConfirmDialog = false;
    /// Detail::sessionCanRaisePriority() of the capabilities last rendered with, for the confirm's text (#4793).
    bool m_CanRaisePriority = true;
    bool m_DismissPending = false; // A selection change asked to close a dialog ImGui may still have open
    Detail::ProcessAction m_ConfirmAction = Detail::ProcessAction::None;
    ConfirmTarget m_ConfirmTarget;
    Detail::ActionResultMessage m_LastResult;
    std::uint64_t m_Generation = 0;    // bumped by onSelectionChanged() (#2389)
    std::uint64_t m_RunGeneration = 0; // m_Generation when the running action started
    // The process the running action sets the priority of: Set Realtime priority (#3429, #3467). None for any other.
    std::optional<Platform::ProcessTarget> m_RunPriorityTarget;
    bool m_RunChangesState = false; // the running action is a Suspend or Resume (#4757)
    // Samples still to come before the state can be trusted after a Suspend or Resume that worked: until then, both stay
    // on (#4757). Two, since the first to arrive may have been read before the action.
    static constexpr int OLD_STATE_SAMPLES = 2;
    int m_OldStateSamples = 0;
    const char* m_PriorityHoldReason = nullptr;           // Another priority change runs: this view's wait, saying why (#3429, #3467)
    ProcessAffinityDialog m_AffinityDialog;               // Set affinity... (#1887)
    ProcessSchedPolicyDialog m_SchedPolicyDialog;         // Set scheduling policy... (#3086)
    std::int32_t m_OwnPid = Platform::currentProcessId(); // TaskSmack's own PID, taken once: never real time (#3219)
    // The dialog's CPU layout, read once on its worker (#3182). Its worker uses the panel's IProcessActions
    // until it finishes: the panel declares this view after its actions, so its destructor's wait goes first.
    AffinityLayoutRead m_AffinityLayout;
    // Create dump file... (#807). Its worker uses the panel's IProcessActions until it finishes: the
    // panel declares this view after its actions, so the view (and its destructor's wait) goes first.
    ProcessDumpView m_DumpView;
    // Analyze wait chain... (#3084). Its workers use the panel's IProcessActions until they finish, as the dump's does.
    // Held by pointer: the dialog's End process finish refers to the dialog itself, so it never moves. This view
    // doesn't move either (#4383): its own finish captures it.
    std::unique_ptr<ProcessWaitChainDialog> m_WaitChainDialog = std::make_unique<ProcessWaitChainDialog>();
    // The confirmed action, trace launch or affinity change in flight (#2305). Its worker calls the
    // panel's IProcessActions until it finishes: last, so it is destroyed (and waited for) first, and the
    // panel declares this view after its actions.
    ProcessActionRun m_ActionRun;
    VirusTotalLookup::Context m_VirusTotal; ///< setVirusTotal()'s (#3094)
};

} // namespace App
