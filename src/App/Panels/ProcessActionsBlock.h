#pragma once

// The Overview's Actions, Priority and I/O priority cards (#1493, #1789, #3741): the process-control
// buttons (ProcessActionsView) and their result line in the Actions card, the priority control
// (ProcessPriorityView) in the Priority card, and the I/O priority control in a card of its own under it,
// beside the Identity and Runtime cards where the pane has room. They had a tab of their own before
// (#1493), then shared one Actions card that was too tall for the Identity/Runtime row on Windows and so
// always wrapped below it (#1789); the I/O priority control was a row of the Priority card until #3741.
// This only places the views; their behaviour -- the confirm dialog, the disabled states, the result and
// error lines, Apply -- is theirs.
//
// Where the cards go is ProcessDetailsLayout::layoutOverview()'s decision (#4029), from the widths
// measure() reports; render() draws them there. Neither creates a probe: the IProcessActions stays
// owned by ProcessDetailsPanel and is passed in each frame.

#include "Domain/ProcessState.h"
#include "Platform/CpuAffinity.h"
#include "Platform/IProcessActions.h"
#include "Platform/SchedPolicy.h"
#include "ProcessDetailsLayout.h"

#include <array>
#include <cmath>
#include <cstdint>
#include <optional>
#include <string>

namespace App
{

class ProcessActionsView;
class ProcessPriorityView;

namespace ProcessActionsBlock
{

/// Whether there is anything to offer: the platform can run at least one action, set priority, I/O
/// priority, affinity, scheduling policy or Efficiency mode, write a dump file, analyze a wait chain, or trace system calls
/// (shown even greyed out). Without, neither card is drawn.
[[nodiscard]] constexpr bool hasAnyAction(const Platform::ProcessActionCapabilities& capabilities) noexcept
{
    return capabilities.canTerminate || capabilities.canKill || capabilities.canStop || capabilities.canContinue ||
           capabilities.canSetPriority || capabilities.canSetIoPriority || capabilities.canSetAffinity || capabilities.canSetSchedPolicy ||
           capabilities.canCreateDump || capabilities.canSetEfficiencyMode || capabilities.canAnalyzeWaitChain ||
           capabilities.syscallTrace != Platform::SyscallTraceAvailability::Unsupported;
}

/// What the cards' rows need across, in pixels, at the current font (needs an ImGui frame).
struct Widths
{
    float buttons = 0.0F;  ///< The process-control buttons' row; 0 when the platform has none.
    float priority = 0.0F; ///< The widest Priority or I/O priority card row; 0 when the platform can set neither.
    float padding = 0.0F;  ///< A card's own horizontal padding, both sides together.

    /// The Actions card's width: its button row, padded; 0 when there are no buttons (no card).
    [[nodiscard]] float actionsCard() const noexcept
    {
        return buttons > 0.0F ? buttons + padding : 0.0F;
    }

    /// The width of the Priority and I/O priority cards' column, both cards its width (#3741): their
    /// widest row, padded, in whole pixels up; 0 when there is neither priority (no cards). ImGui
    /// truncates a window's size, which could leave the card a fraction short of the row it was measured
    /// for, and the class slider then dropped its stop names (#1984).
    [[nodiscard]] float priorityCard() const noexcept
    {
        return priority > 0.0F ? std::ceil(priority + padding) : 0.0F;
    }
};

/// Why the Actions card's priority changes (Efficiency mode, a refused Set Realtime priority's or Efficiency
/// mode's retry) wait for the shown process, or null when they needn't (#3429, #3467): the slider's Apply
/// runs (@p sliderApplying), or the Processes table has a change for it in flight (@p priorityHeldElsewhere,
/// Context::priorityHeldElsewhere). For ProcessActionsView::holdPriorityChanges().
[[nodiscard]] const char* actionsHoldReason(bool sliderApplying, const char* priorityHeldElsewhere) noexcept;

/// Measures the widths layoutOverview() lays the cards out from; @p virusTotalOffered counts the
/// Look up on VirusTotal button (ProcessActionsView::virusTotalOffered(), #3813).
[[nodiscard]] Widths measure(const Platform::ProcessActionCapabilities& capabilities, bool virusTotalOffered);

/// What render() draws with: the views, and the process they act on this frame.
struct Context
{
    ProcessActionsView* actionsView = nullptr;
    ProcessPriorityView* priorityView = nullptr;
    Platform::IProcessActions* actions = nullptr; ///< May be null: the views then report actions unavailable
    Platform::ProcessActionCapabilities capabilities;
    const std::string* processName = nullptr;
    Platform::ProcessTarget target{.pid = -1, .startTimeTicks = 0};
    std::optional<std::int32_t> currentNice;
    const Platform::CpuAffinity* currentAffinity = nullptr; ///< Ticks the affinity dialog's boxes (#1887); null: every CPU
    bool efficiencyMode = false;                            ///< The process is in Efficiency mode: its checkbox is ticked (#3071)
    char stateCode =
        Domain::UNKNOWN_PROCESS_STATE.code; ///< The process's state: Suspend or Resume is off where it would do nothing (#4757)
    /// The process's scheduling policy, chosen in the Set scheduling policy dialog when it offers it (#3086)
    Platform::SchedPolicy currentSchedPolicy = Platform::SchedPolicy::Unknown;
    std::uint32_t currentRtPriority = 0; ///< FIFO's or RR's priority, the slider's start (#3219)
    /// Why the priority controls wait for a priority change of this process in the Processes table, or
    /// null when none runs there (#3467, PriorityChangesInFlight::holdReason()): the slider's Apply, its
    /// retry, Set Realtime... and Set Realtime priority's retry are held meanwhile.
    const char* priorityHeldElsewhere = nullptr;
};

/// Draws the cards where @p layout puts them (#4029), each a ProcessOverviewCard (#1537) its slot's width wide
/// (a card of width 0 is not drawn), after ImGui::SameLine() when its slot says so: Actions -- the "Actions"
/// header, the button row and the result line --, Priority -- the "Priority" header and the priority slider,
/// where the platform can set priority --, and I/O priority -- the "I/O priority" header and the I/O slider,
/// where it can set that (#3741). Each header is its control's label and shows the current value on hover
/// (#1874). The caller has drawn Identity and Runtime from the same layout, so the cursor is after Runtime.
///
/// Each card is at least @p rowHeightsPx's height for it, its row's tallest (rowHeights()), so a row reads as
/// one band; it grows past that at once while a result or error line shows, whose text wraps at the card's
/// edge rather than being clipped. @p measuredHeightsPx gets each drawn card's own content height this frame,
/// which the caller feeds back as next frame's natural heights; a card scrolled out of view keeps its last.
///
/// The confirm dialog is not drawn here, since a card, and all in it, is skipped while scrolled out
/// of view. The caller submits it every frame with ProcessActionsView::renderConfirmation().
void render(const Context& context,
            const ProcessDetailsLayout::OverviewLayout& layout,
            const std::array<float, ProcessDetailsLayout::OVERVIEW_CARD_COUNT>& rowHeightsPx,
            std::array<float, ProcessDetailsLayout::OVERVIEW_CARD_COUNT>& measuredHeightsPx);

} // namespace ProcessActionsBlock

} // namespace App
