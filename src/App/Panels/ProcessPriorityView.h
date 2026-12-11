#pragma once

// Process Details' priority control, the Overview's Priority card (#1179, slice 4; #1493): the nice-value
// slider on Linux, the same slider with a stop per priority class on Windows (#1204, #1538), the Apply
// button, and the error line under it. It also owns the I/O priority control (#803; Windows, #3362,
// ProcessIoPriorityView), which renderIoPriority() draws in a card of its own under the Priority card (#3741).
//
// The view owns only its UI state. The IProcessActions it applies through stays owned by the panel (the
// composition root's Platform::makeProcessActions() result) and is passed in each frame, with the
// capabilities, the process's current nice value and the target, so this class never creates a probe.
//
// Everything but render() is defined here, free of ImGui, so the edit and apply state can be tested
// against a mock IProcessActions without an ImGui context (test_ProcessPriorityView.cpp).
//
// Apply runs on a worker of its own (ProcessActionRun, #2305), so a password prompt or a privileged
// helper's round trip never holds the frame: render() takes the result in on a later frame through
// update(). The panel declares the IProcessActions it passes in before this view, so the view (and its
// worker, waited for) is destroyed first.

#include "App/Panels/ProcessActionRun.h"
#include "App/Panels/RefusalOffer.h"
#include "Domain/PriorityConfig.h"
#include "Platform/IProcessActions.h"
#include "Platform/SchedPolicy.h"
#include "PriorityEditTarget.h"
#include "ProcessDetailsPanel_PriorityHelpers.h"
#include "ProcessIoPriorityView.h"

#include <chrono>
#include <cstdint>
#include <format>
#include <limits>
#include <optional>
#include <stop_token>
#include <string>

namespace App
{

namespace Detail
{

/// @p current moved by @p delta steps (negative is a higher priority), held to the nice range: the
/// slider's arrow and page keys.
[[nodiscard]] constexpr std::int32_t stepNice(std::int32_t current, std::int32_t delta) noexcept
{
    return Domain::Priority::clampNice(current + delta);
}

/// What renderPriorityPicker() drew this frame.
struct PriorityPick
{
    std::int32_t nice = 0;  ///< The value picked this frame, or the one shown when nothing was picked
    float rightEdge = 0.0F; ///< Where the control ends, from the cursor's x, for right-aligning a button under it
};

/// Draws the priority picker showing @p shown, without a header: the gradient nice slider and its
/// keyboard shortcuts, or on Windows the same slider with a stop per settable priority class
/// (WINDOWS_PRIORITY_SLIDER, #1204, #1538). Shared by Process Details' control and the Processes
/// table's batch priority dialog (#1484), so both pick a priority the same way.
[[nodiscard]] PriorityPick renderPriorityPicker(std::int32_t shown);

/// What renderDiscretePrioritySlider() drew this frame.
struct DiscretePick
{
    std::int32_t index = 0;   ///< The stop picked this frame, or @p shown when nothing was picked
    float rightEdge = 0.0F;   ///< Where the control ends, from the cursor's x, for right-aligning a button under it
    bool labelsShown = false; ///< Whether the stops' scale labels were drawn (fitDiscreteTrack())
    /// Whether the user chose a stop this frame (a click on the track, or a pick that moved), even the one
    /// already shown: a caller showing a stand-in for an unknown value (Windows' I/O priority, #3362) takes
    /// that as a choice of it.
    bool selected = false;
};

/// Draws @p slider's discrete mode (#1538) showing stop @p shown (PRIORITY_STOP_BEYOND_START for its
/// beyondStart state), as wide as the content region allows up to the slider's authored width, or up to
/// discretePrioritySliderMinWidth() where that is wider (fitDiscreteTrack(), #1984): the
/// stop's name on the badge, the shared gradient through the stops' colours, a tick and a scale label
/// under each stop (the labels only when the track has room for them all), and the thumb, hollow in
/// the beyond-start state. A drag snaps to the nearest stop; while the track is focused Left/Up step one
/// stop toward the high end, Right/Down one toward the low end, and Home/End jump to the ends
/// (stepDiscreteStop()).
/// @p inherited draws the thumb hollow at a stop the value was not set to but follows (the I/O slider's
/// default, derived from nice, #1540); picking any stop makes it explicit. A divider is drawn across the
/// track before each of @p slider's bandStarts.
[[nodiscard]] DiscretePick renderDiscretePrioritySlider(const DiscretePrioritySlider& slider, std::int32_t shown, bool inherited = false);

/// The narrowest width renderDiscretePrioritySlider() needs for @p slider's scale labels to show, at
/// the current font: the beyond-start lead and discreteStopLabelsMinWidth(). For measuring a container;
/// size it in whole pixels up from this (ImGui truncates a window's size), or the labels can miss by
/// the fraction lost (#1984).
[[nodiscard]] float discretePrioritySliderMinWidth(const DiscretePrioritySlider& slider);

} // namespace Detail

/// The priority control for the process Process Details shows.
///
/// An edit remembers the process it was made for. Apply acts only on that process: it is refused, and
/// the edit dropped, when the live target is a different process by then. A selection change drops the
/// edit and the error line, so an edited value can never be applied to another process.
class ProcessPriorityView
{
  public:
    ProcessPriorityView() = default;
    ~ProcessPriorityView() = default;
    // Immovable (#4383): the work in flight holds a callback that captures this, so a moved view would
    // have its finish written through a dangling pointer. The panel holds it in place.
    ProcessPriorityView(const ProcessPriorityView&) = delete;
    ProcessPriorityView& operator=(const ProcessPriorityView&) = delete;
    ProcessPriorityView(ProcessPriorityView&&) = delete;
    ProcessPriorityView& operator=(ProcessPriorityView&&) = delete;

    /// Draws the priority control when @p capabilities allow setting priority, and nothing otherwise; the
    /// I/O priority control is renderIoPriority()'s, in a card of its own (#3741). Either way it takes in an
    /// apply finished since the last frame, its own and the I/O priority control's (update()).
    /// @p currentNice is the process's nice value from its latest snapshot, or nullopt before the first
    /// snapshot (the control then shows 0 and Apply stays disabled). Apply also stays disabled while
    /// @p target's start time is unknown (0), which no platform will act on. An edit is made for @p target, and
    /// Apply sets it on @p target through @p actions (null gives an "unavailable" error).
    void render(Platform::IProcessActions* actions,
                const Platform::ProcessActionCapabilities& capabilities,
                std::optional<std::int32_t> currentNice,
                const Platform::ProcessTarget& target);

    /// Draws the I/O priority control (ProcessIoPriorityView::render()) when @p capabilities allow setting
    /// I/O priority, and nothing otherwise: the I/O priority card's content, under its header (#3741).
    /// @p currentNice and @p target as for render(); @p schedPolicy, the process's CPU policy, says which
    /// I/O class a class never set is served in (#3565).
    void renderIoPriority(Platform::IProcessActions* actions,
                          const Platform::ProcessActionCapabilities& capabilities,
                          std::optional<std::int32_t> currentNice,
                          const Platform::ProcessTarget& target,
                          Platform::SchedPolicy schedPolicy = Platform::SchedPolicy::Unknown);

    /// Gives the last item drawn the process's current priority as its tooltip: the priority class on
    /// Windows, the nice value elsewhere (from @p currentNice, 0 before the first snapshot). The Priority
    /// card's header takes it, since the header is the control's label (#1874). Needs an ImGui frame.
    static void setCurrentPriorityTooltip(std::optional<std::int32_t> currentNice);

    /// A different process was selected: drop the edit, its target and the error line, and the I/O
    /// priority control's.
    void onSelectionChanged() noexcept
    {
        ++m_Generation; // an apply still running reports to nobody: its process is no longer shown
        m_Offer.clear();
        m_NiceValue = Domain::Priority::NORMAL_NICE;
        m_Changed = false;
        m_EditTarget = NO_TARGET;
        m_AppliedNice.reset();
        m_Error.clear();
        m_IoPriorityView.onSelectionChanged();
    }

    /// While nothing is edited, the control follows the process's own nice value (@p currentNice, when
    /// a snapshot has one), except that a value just applied (appliedNice()) is shown in its place until a
    /// sample taken after the apply confirms or contradicts it (takeProcessSample(), #4379): until the sampler
    /// publishes again the snapshot still holds the old value, which put the slider back for up to an interval.
    void syncToProcess(std::optional<std::int32_t> currentNice) noexcept
    {
        if (m_Changed)
        {
            return;
        }
        if (m_AppliedNice.has_value())
        {
            m_NiceValue = *m_AppliedNice;
        }
        else if (currentNice.has_value())
        {
            m_NiceValue = *currentNice;
        }
    }

    /// From the panel's sample intake: a sample of the shown process, its nice value @p nice, stamped
    /// @p sampleTimeSeconds (Domain::ProcessSample::sampleTimeSeconds, steady_clock seconds since its epoch).
    /// One stamped after the last apply succeeded that shows the applied value confirms it and ends
    /// appliedNice(). One that shows another value contradicts it only from the second such sample on: a
    /// sample is stamped once its process list is read, so the first can hold counters read before the change.
    /// Either way the control then follows the process's value again. A sample stamped before the apply
    /// finished changes nothing.
    void takeProcessSample(double sampleTimeSeconds, std::int32_t nice) noexcept
    {
        if (!m_AppliedNice.has_value() || sampleTimeSeconds <= m_AppliedAtSeconds)
        {
            return;
        }
        if (nice == *m_AppliedNice || ++m_ContradictingSamples >= CONTRADICTING_SAMPLES_TO_REVERT)
        {
            m_AppliedNice.reset();
        }
    }

    /// The value an apply set (or is setting), shown in place of the snapshot's until a sample taken after
    /// it (takeProcessSample()); nullopt otherwise (#4379).
    [[nodiscard]] std::optional<std::int32_t> appliedNice() const noexcept
    {
        return m_AppliedNice;
    }

    /// The user picked @p nice (held to the nice range) for @p target. A value other than the shown one
    /// becomes a pending edit for @p target and clears the error line, for fresher feedback than a stale
    /// error; the same value changes nothing.
    void editNice(std::int32_t nice, const Platform::ProcessTarget& target)
    {
        const std::int32_t clamped = Domain::Priority::clampNice(nice);
        if (clamped == m_NiceValue)
        {
            return;
        }
        m_NiceValue = clamped;
        m_Changed = true;
        m_EditTarget = target;
        m_Error.clear();
        m_Offer.clear(); // a new edit replaces the refused one
    }

    /// Drops a pending edit that may be for a process other than @p liveTarget, which the panel can
    /// show without a selection change (the selected PID's process replaced), including an edit made
    /// before the start time was known once @p liveTarget knows it (Detail::isSameEditTarget()).
    /// Returns whether it did.
    bool dropEditIfTargetMoved(const Platform::ProcessTarget& liveTarget) noexcept
    {
        if (!m_Changed || Detail::isSameEditTarget(m_EditTarget, liveTarget))
        {
            return false;
        }
        m_Changed = false;
        m_EditTarget = NO_TARGET;
        return true;
    }

    /// Whether Apply is enabled for @p liveTarget: there is a pending edit, a snapshot of the process,
    /// both the edit's target and @p liveTarget know the start time, and they are the same process
    /// (Detail::isSameEditTarget()). An action on a start time of 0 is refused by every IProcessActions
    /// (checkProcessIdentity()), so it is not offered.
    [[nodiscard]] bool canApply(std::optional<std::int32_t> currentNice, const Platform::ProcessTarget& liveTarget) const noexcept
    {
        // Self-contained: an edit for another process is never applicable, whether or not the caller
        // has dropped it with dropEditIfTargetMoved() first.
        return m_Changed && currentNice.has_value() && m_EditTarget.startTimeTicks != 0 && liveTarget.startTimeTicks != 0 &&
               Detail::isSameEditTarget(m_EditTarget, liveTarget);
    }

    /// Whether there is a pending edit that Apply cannot send yet for want of process details (a
    /// snapshot, or the start time that confirms the process's identity): Apply's tooltip then says so.
    [[nodiscard]] bool waitingForProcessDetails(std::optional<std::int32_t> currentNice,
                                                const Platform::ProcessTarget& liveTarget) const noexcept
    {
        return m_Changed && !canApply(currentNice, liveTarget);
    }

    /// Apply was pressed with @p liveTarget selected: set the edited value on that target through
    /// @p actions, captured now and checked against the process the edit was made for, on the apply
    /// worker (#2305); update() takes the result in on a later frame. The control shows the value meanwhile,
    /// and after a success until a newer sample (takeProcessSample(), #4379). Success clears the error line;
    /// failure shows the platform's message and, unless the value has been edited again meanwhile, puts
    /// the control back at @p currentNice. Either way the edit is finished, so a second apply does
    /// nothing until the next edit. With no pending edit, one made for another process (dropped), a
    /// start time not yet known (kept, but not applicable: canApply()), or an apply still running (kept),
    /// there is no platform call. Null @p actions is the "unavailable" error at once.
    void apply(Platform::IProcessActions* actions, const Platform::ProcessTarget& liveTarget, std::optional<std::int32_t> currentNice)
    {
        if (dropEditIfTargetMoved(liveTarget) || !canApply(currentNice, liveTarget) || applying() || heldForOtherPriorityChange())
        {
            return;
        }
        // The edit's own target, which the checks above matched to @p liveTarget: the same PID and the
        // same, known start time.
        const Platform::ProcessTarget target = m_EditTarget;
        const std::int32_t nice = m_NiceValue;
        const std::int32_t revertTo = currentNice.value_or(Domain::Priority::NORMAL_NICE);
        m_Changed = false;
        m_EditTarget = NO_TARGET;
        holdApplied(nice);
        if (actions == nullptr)
        {
            finishApply(Platform::ProcessActionResult::error("Process actions unavailable"), revertTo);
            return;
        }
        m_Offer.clear();
        m_ApplyTarget = target;
        Platform::AuthorizedAction retry;
        retry.kind = Platform::AuthorizedAction::Kind::SetPriority;
        retry.target = target;
        retry.nice = nice;
        static_cast<void>(m_ApplyRun.start(
            std::format("Setting the priority of PID {}...", target.pid),
            [actions, target, nice] { return actions->setPriority(target, nice); },
            [this, generation = m_Generation, revertTo, actions, retry](const Platform::ProcessActionResult& result)
            {
                if (generation == m_Generation)
                {
                    finishApply(result, revertTo);
                    offerRetry(result, actions, retry, revertTo);
                }
            }));
    }

    /// Whether the error line offers "Authenticate and retry" (#2308): the last apply was refused for want
    /// of permission, the platform can ask for authorization, and nothing has changed since.
    [[nodiscard]] bool offersAuthenticateAndRetry() const noexcept
    {
        return refusalOffer() == RefusalOfferKind::Retry;
    }

    /// Whether the error line offers "Restart as administrator..." in its place (#3669): the last apply was
    /// refused for want of permission, there is no helper to retry it, and TaskSmack can restart elevated
    /// (decideRefusalOffer()). Gone with the next edit, apply or selection change.
    [[nodiscard]] bool offersRestartAsAdministrator() const noexcept
    {
        return refusalOffer() == RefusalOfferKind::Restart;
    }

    /// What the error line offers beside it now (drawRefusalOffer()): nothing while an apply runs, and no
    /// "Authenticate and retry" while another priority change is held (heldForOtherPriorityChange()).
    [[nodiscard]] RefusalOfferKind refusalOffer() const noexcept
    {
        return m_Offer.shown(applying(), heldForOtherPriorityChange());
    }

    /// Whether another priority change for this process is asked about or running elsewhere, and why
    /// (@p reason, Apply's tooltip; null when there is none): the Actions card's Set Realtime priority
    /// (#3429), or a change in the Processes table (#3467). Apply and "Retry as administrator" are held
    /// until it is done, so the two never race and the older one can't overwrite the newer. The caller
    /// sets it each frame, before render().
    void holdForOtherPriorityChange(const char* reason) noexcept
    {
        m_HoldReason = reason;
    }

    /// Whether Apply is held for another priority change (holdForOtherPriorityChange()).
    [[nodiscard]] bool heldForOtherPriorityChange() const noexcept
    {
        return m_HoldReason != nullptr;
    }

    /// Why Apply is held (holdForOtherPriorityChange()), or null when it isn't.
    [[nodiscard]] const char* holdReason() const noexcept
    {
        return m_HoldReason;
    }

    /// "Authenticate and retry" was pressed: the refused change again, as an administrator, after the
    /// password prompt (IProcessActions::runAuthorized()), on the apply worker.
    void retryAuthorized()
    {
        if (!offersAuthenticateAndRetry())
        {
            return;
        }
        const std::optional<Retry> taken = m_Offer.takeRetry();
        if (!taken.has_value())
        {
            return;
        }
        const Retry& retry = *taken;
        m_ApplyTarget = retry.action.target;
        holdApplied(retry.action.nice);
        static_cast<void>(m_ApplyRun.start(
            std::format("Waiting for authorization to set the priority of PID {}...", retry.action.target.pid),
            [actions = retry.actions, action = retry.action](const std::stop_token& stopToken)
            { return actions->runAuthorized(action, stopToken); },
            [this, generation = m_Generation, revertTo = retry.revertTo](const Platform::ProcessActionResult& result)
            {
                if (generation == m_Generation)
                {
                    finishApply(result, revertTo); // a refusal to the administrator isn't offered again
                }
            }));
    }

    /// Each frame, before drawing: a finished apply's result, its own and the I/O priority control's,
    /// goes to the error line. @p wait blocks until a running apply finishes (the tests' way to take it
    /// in deterministically).
    void update(bool wait = false)
    {
        m_ApplyRun.update(wait);
        m_IoPriorityView.update(wait);
    }

    /// From the panel's update path: the I/O priority control's read of @p target's current value,
    /// on its worker (ProcessIoPriorityView::updateRead(), #2734).
    bool updateReads(Platform::IProcessActions* actions, const Platform::ProcessTarget& target, float deltaSeconds, bool wait = false)
    {
        return m_IoPriorityView.updateRead(actions, target, deltaSeconds, wait);
    }

    /// Whether an apply runs on the worker now: Apply is disabled and the line under it says so.
    [[nodiscard]] bool applying() const noexcept
    {
        return m_ApplyRun.busy();
    }

    /// The process the running apply (or its retry) sets the priority of, while applying() (#3467): the
    /// edit's own target, which a selection change since doesn't move. Process Details publishes it, so
    /// the Processes table holds its own priority controls for that process meanwhile.
    [[nodiscard]] std::optional<Platform::ProcessTarget> applyingTarget() const noexcept
    {
        return applying() ? std::optional<Platform::ProcessTarget>{m_ApplyTarget} : std::nullopt;
    }

    /// What the line under Apply says while applying(): "Setting the priority of PID 1234...".
    [[nodiscard]] const std::string& applyingText() const noexcept
    {
        return m_ApplyRun.pendingText();
    }

    /// The value the control shows: the edit, or the process's own nice value.
    [[nodiscard]] std::int32_t niceValue() const noexcept
    {
        return m_NiceValue;
    }

    /// Whether the shown value is an edit not yet applied.
    [[nodiscard]] bool hasPendingEdit() const noexcept
    {
        return m_Changed;
    }

    /// The process the pending edit was made for (PID -1 when nothing is pending).
    [[nodiscard]] const Platform::ProcessTarget& editTarget() const noexcept
    {
        return m_EditTarget;
    }

    /// The last failed apply's message, empty when there is none to show.
    [[nodiscard]] const std::string& error() const noexcept
    {
        return m_Error;
    }

    /// The I/O priority control, drawn by renderIoPriority() where the platform can set it (#803).
    [[nodiscard]] ProcessIoPriorityView& ioPriorityView() noexcept
    {
        return m_IoPriorityView;
    }
    [[nodiscard]] const ProcessIoPriorityView& ioPriorityView() const noexcept
    {
        return m_IoPriorityView;
    }

  private:
    static constexpr Platform::ProcessTarget NO_TARGET{.pid = -1, .startTimeTicks = 0};
    /// Samples after a successful apply that must show another value before the control shows it (#4379).
    static constexpr int CONTRADICTING_SAMPLES_TO_REVERT = 2;

    /// Draws the priority slider (a stop per class on Windows); returns where it ends, for right-aligning Apply.
    float renderSlider(std::optional<std::int32_t> currentNice, const Platform::ProcessTarget& target);
    /// Draws the priority slider, its Apply button and its error line.
    void
    renderNiceControl(Platform::IProcessActions* actions, std::optional<std::int32_t> currentNice, const Platform::ProcessTarget& target);
    void renderApplyButton(Platform::IProcessActions* actions,
                           std::optional<std::int32_t> currentNice,
                           const Platform::ProcessTarget& target,
                           float controlRightEdge);

    /// A permission refusal the platform can ask to redo (#2308): what "Authenticate and retry" sends,
    /// through the panel's actions (which outlive this view), and where a failure puts the control.
    struct Retry
    {
        Platform::AuthorizedAction action;
        Platform::IProcessActions* actions = nullptr;
        std::int32_t revertTo = Domain::Priority::NORMAL_NICE;
    };

    /// After an apply's result: offer "Authenticate and retry" when it was refused for want of
    /// permission and @p actions can ask for authorization; with no helper to ask, "Restart as
    /// administrator..." where TaskSmack can restart elevated (#3669).
    void offerRetry(const Platform::ProcessActionResult& result,
                    Platform::IProcessActions* actions,
                    const Platform::AuthorizedAction& action,
                    std::int32_t revertTo)
    {
        static_cast<void>(m_Offer.offer(result.permissionDenied,
                                        Retry{.action = action, .actions = actions, .revertTo = revertTo},
                                        actions->actionCapabilities().canAuthorizeInteractively));
    }

    /// An apply of @p nice starts: shown until a sample taken after it succeeds (syncToProcess(), #4379).
    void holdApplied(std::int32_t nice) noexcept
    {
        m_AppliedNice = nice;
        m_AppliedAtSeconds = std::numeric_limits<double>::infinity(); // no sample ends it while it runs
        m_ContradictingSamples = 0;
    }

    /// An apply's result, on the UI thread.
    void finishApply(const Platform::ProcessActionResult& result, std::int32_t revertTo)
    {
        if (result.success)
        {
            m_Error.clear();
            // A sample acquired from now on was taken after the change, so it says what the priority is.
            m_AppliedAtSeconds = std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
            return;
        }
        m_AppliedNice.reset();
        m_Error = result.errorMessage; // Stays until the next edit, apply or selection change
        if (!m_Changed)
        {
            m_NiceValue = revertTo; // Back to the process's actual priority, since the change failed
        }
    }

    std::int32_t m_NiceValue = Domain::Priority::NORMAL_NICE;
    bool m_Changed = false;
    Platform::ProcessTarget m_EditTarget = NO_TARGET;
    std::optional<std::int32_t> m_AppliedNice; // An applied value, shown until a newer sample (#4379)
    double m_AppliedAtSeconds = 0.0;           // When its apply succeeded, on the samples' steady_clock timebase
    int m_ContradictingSamples = 0;            // Samples since then showing another value (takeProcessSample())
    std::string m_Error;                       // Persistent error message for priority changes
    std::uint64_t m_Generation = 0;            // Bumped by a selection change: a running apply's result is then dropped
    ProcessIoPriorityView m_IoPriorityView;
    RefusalOffer<Retry> m_Offer;                       // The error line's Retry or Restart as administrator (#2308, #3669); no timeout
    const char* m_HoldReason = nullptr;                // Another priority change runs elsewhere: Apply waits, saying why (#3429, #3467)
    Platform::ProcessTarget m_ApplyTarget = NO_TARGET; // The process the running apply is for (applyingTarget())
    // Last, so it is destroyed (waiting for a running apply) before the state its finish writes.
    ProcessActionRun m_ApplyRun;
};

} // namespace App
