#pragma once

// The process actions' pure helpers: the ProcessAction enum, its verbs and labels, the confirm
// dialog's title and body, and the dispatch to IProcessActions and its result message, so the
// mocked-IProcessActions tests (#415) reach them without ProcessDetailsPanel's private members.

#include "Domain/PriorityConfig.h"
#include "Domain/ProcessSnapshot.h"
#include "Domain/ProcessState.h"
#include "Platform/IProcessActions.h"
#include "Platform/ProcessTypes.h"

#include <algorithm>
#include <cstdint>
#include <format>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace App::Detail
{

/// Action pending confirmation in the "Confirm Action" popup. An enum instead of a
/// free-form string gives compiler-checked exhaustiveness in the dispatch switch and
/// avoids a string-compare per confirmation-popup frame.
enum class ProcessAction : std::uint8_t
{
    None,
    Terminate,
    Kill,
    Stop,
    Resume,
    // The other signals (#3063, Linux): each its own action, so the confirm, run and result paths need no
    // extra parameter. signalFor() maps them to Platform::ProcessSignal.
    SignalHangup,
    SignalInterrupt,
    SignalQuit,
    SignalUser1,
    SignalUser2,
    // Efficiency mode on and off (#3071, Windows): one action each, so the run, result and retry paths
    // need no extra parameter. Only "on" is confirmed, as Task Manager does.
    EfficiencyModeOn,
    EfficiencyModeOff,
    // The Realtime priority class (#3429, Windows): setPriority() with classNice(Realtime), always
    // confirmed with a warning, since a busy Realtime process can make the desktop unresponsive.
    SetRealtimePriority,
};

/// The nice value SetRealtimePriority passes setPriority(): Realtime's (Domain::Priority::classNice()).
inline constexpr std::int32_t REALTIME_PRIORITY_NICE = Domain::Priority::classNice(Domain::Priority::PriorityClass::Realtime);

/// Whether @p action turns Efficiency mode on or off (#3071).
[[nodiscard]] constexpr bool isEfficiencyModeAction(ProcessAction action) noexcept
{
    return action == ProcessAction::EfficiencyModeOn || action == ProcessAction::EfficiencyModeOff;
}

/// Whether @p action changes the process's priority, so it must not overlap another priority change of
/// the same process (#3429, #3467): Set Realtime priority, and Efficiency mode, which sets Idle on Windows
/// (nice 19 on Linux) and restores a class when turned off.
[[nodiscard]] constexpr bool changesPriority(ProcessAction action) noexcept
{
    return action == ProcessAction::SetRealtimePriority || isEfficiencyModeAction(action);
}

/// Whether the authorized retry @p kind changes the process's priority (#3467): a priority change
/// (the slider's, F7/F8, Set Realtime priority) or an Efficiency mode change.
[[nodiscard]] constexpr bool changesPriority(Platform::AuthorizedAction::Kind kind) noexcept
{
    return kind == Platform::AuthorizedAction::Kind::SetPriority || kind == Platform::AuthorizedAction::Kind::SetEfficiencyMode;
}

/// Whether the authorized retry @p kind changes the process's state (#4757): Suspend or Resume.
[[nodiscard]] constexpr bool changesState(Platform::AuthorizedAction::Kind kind) noexcept
{
    return kind == Platform::AuthorizedAction::Kind::Stop || kind == Platform::AuthorizedAction::Kind::Resume;
}

/// Whether @p action changes the process's state (#4757, #5232): Suspend or Resume.
[[nodiscard]] constexpr bool changesState(ProcessAction action) noexcept
{
    return action == ProcessAction::Stop || action == ProcessAction::Resume;
}

/// Why @p action can't do anything to a process in state @p stateCode (Domain::processStateCode(), #4757), as its
/// disabled button's or menu item's tooltip says, or null while it can. Suspend only for one not suspended yet, and
/// Resume not for one that plainly runs. Any other state leaves Resume on: a process in disk sleep may have a stop
/// waiting for it, and a traced or unreadable one may be stopped.
[[nodiscard]] constexpr const char* stateRefusal(ProcessAction action, char stateCode) noexcept
{
    if (action == ProcessAction::Stop && stateCode == 'T')
    {
        return "Already suspended";
    }
    if (action == ProcessAction::Resume && (stateCode == 'R' || stateCode == 'S' || stateCode == 'I'))
    {
        return "Not suspended";
    }
    return nullptr;
}

/// The state stateRefusal() judges @p snapshot by (#4757): its own, or unknown for a process some of whose threads are
/// suspended while others run or wait (Windows), where both Suspend and Resume have threads to act on.
[[nodiscard]] inline char actionStateCode(const Domain::ProcessSnapshot& snapshot) noexcept
{
    const char state = Domain::processStateCode(snapshot.displayState);
    return (snapshot.someThreadsSuspended && state != 'T') ? Domain::UNKNOWN_PROCESS_STATE.code : state;
}

/// actionStateCode() of @p shown as @p latest has it now: a row's menu holds the copy it opened on (#1365), whose state
/// may have changed since (#4757). @p shown's own when @p latest no longer has the process.
[[nodiscard]] inline char latestActionStateCode(const Domain::ProcessSnapshot& shown,
                                                std::span<const Domain::ProcessSnapshot> latest) noexcept
{
    const auto now = std::ranges::find(latest, shown.uniqueKey, &Domain::ProcessSnapshot::uniqueKey);
    return actionStateCode(now != latest.end() ? *now : shown);
}

/// Samples still to come before a process's state can be trusted after a Suspend or Resume that worked: until then,
/// both stay on (#4757). Two, since the first to arrive may have been read before the action. Process Details' Actions
/// card and the Processes table's row menu (#5232) wait the same.
inline constexpr int OLD_STATE_SAMPLES = 2;

/// The processes a row or batch Suspend or Resume has just worked on (#5232), each by its identity (PID and start time),
/// so a reused PID is another process: their state, as stateRefusal() judges it, is unknown until OLD_STATE_SAMPLES
/// newer samples have been taken in. The row menu reads the newest one it has, which may predate the action.
class FreshStateWait
{
  public:
    /// A Suspend or Resume of @p target worked: its state waits for OLD_STATE_SAMPLES newer samples again.
    void start(const Platform::ProcessTarget& target)
    {
        const auto found = std::ranges::find(m_Waits, target, &Wait::target);
        if (found != m_Waits.end())
        {
            found->samplesLeft = OLD_STATE_SAMPLES;
            return;
        }
        m_Waits.push_back({.target = target, .samplesLeft = OLD_STATE_SAMPLES});
    }

    /// A newer sample was taken in: each wait has one fewer to go, and those with none left end.
    void onSample() noexcept
    {
        for (Wait& wait : m_Waits)
        {
            --wait.samplesLeft;
        }
        std::erase_if(m_Waits, [](const Wait& wait) { return wait.samplesLeft <= 0; });
    }

    /// Whether @p target's state is still waited for.
    [[nodiscard]] bool waitsFor(const Platform::ProcessTarget& target) const noexcept
    {
        return std::ranges::find(m_Waits, target, &Wait::target) != m_Waits.end();
    }

    /// @p code, @p target's state as last sampled, or unknown while its state is waited for.
    [[nodiscard]] char stateCodeFor(const Platform::ProcessTarget& target, char code) const noexcept
    {
        return waitsFor(target) ? Domain::UNKNOWN_PROCESS_STATE.code : code;
    }

    void clear() noexcept
    {
        m_Waits.clear();
    }

  private:
    struct Wait
    {
        Platform::ProcessTarget target;
        int samplesLeft = 0;
    };
    std::vector<Wait> m_Waits;
};

/// Whether @p action on one process asks first (#4757). Resume doesn't: it does no harm, and Suspend undoes it.
[[nodiscard]] constexpr bool confirmsFirst(ProcessAction action) noexcept
{
    return action != ProcessAction::Resume;
}

/// Whether @p snapshot's process is in Efficiency mode, as its Status says (#3071): what checks the toggle.
[[nodiscard]] inline bool isInEfficiencyMode(const Domain::ProcessSnapshot& snapshot) noexcept
{
    // Last in the Status, after "Not responding" when its window has hung too (#3084)
    return snapshot.status.ends_with(Platform::EFFICIENCY_MODE_STATUS);
}

/// The signal a Signal* action sends (#3063), or nullopt for the other actions.
[[nodiscard]] constexpr std::optional<Platform::ProcessSignal> signalFor(ProcessAction action) noexcept
{
    switch (action)
    {
    case ProcessAction::SignalHangup:
        return Platform::ProcessSignal::Hangup;
    case ProcessAction::SignalInterrupt:
        return Platform::ProcessSignal::Interrupt;
    case ProcessAction::SignalQuit:
        return Platform::ProcessSignal::Quit;
    case ProcessAction::SignalUser1:
        return Platform::ProcessSignal::User1;
    case ProcessAction::SignalUser2:
        return Platform::ProcessSignal::User2;
    case ProcessAction::None:
    case ProcessAction::Terminate:
    case ProcessAction::Kill:
    case ProcessAction::Stop:
    case ProcessAction::Resume:
    case ProcessAction::EfficiencyModeOn:
    case ProcessAction::EfficiencyModeOff:
    case ProcessAction::SetRealtimePriority:
        break;
    }
    return std::nullopt;
}

/// The signal's name, "SIGHUP": a Signal* action's label (#3063); empty for the other actions.
[[nodiscard]] constexpr const char* signalName(ProcessAction action) noexcept
{
    switch (action)
    {
    case ProcessAction::SignalHangup:
        return "SIGHUP";
    case ProcessAction::SignalInterrupt:
        return "SIGINT";
    case ProcessAction::SignalQuit:
        return "SIGQUIT";
    case ProcessAction::SignalUser1:
        return "SIGUSR1";
    case ProcessAction::SignalUser2:
        return "SIGUSR2";
    case ProcessAction::None:
    case ProcessAction::Terminate:
    case ProcessAction::Kill:
    case ProcessAction::Stop:
    case ProcessAction::Resume:
    case ProcessAction::EfficiencyModeOn:
    case ProcessAction::EfficiencyModeOff:
    case ProcessAction::SetRealtimePriority:
        break;
    }
    return "";
}

/// Human-readable verb for ProcessAction, used in confirmation/result messages.
/// Returns a `const char*` (not std::string_view) since callers need a null-terminated
/// string for both ImGui::Text()'s printf-style "%s" and std::string concatenation.
///
/// ProcessAction::Stop is "suspend": it is the Suspend button, so the dialog and the result say
/// the same word instead of "stop" -- which reads as ending the process (#1203).
[[nodiscard]] inline const char* actionVerb(ProcessAction action)
{
    switch (action)
    {
    case ProcessAction::Terminate:
        return "terminate";
    case ProcessAction::Kill:
        return "kill";
    case ProcessAction::Stop:
        return "suspend";
    case ProcessAction::Resume:
        return "resume";
    case ProcessAction::SignalHangup:
        return "send SIGHUP to";
    case ProcessAction::SignalInterrupt:
        return "send SIGINT to";
    case ProcessAction::SignalQuit:
        return "send SIGQUIT to";
    case ProcessAction::SignalUser1:
        return "send SIGUSR1 to";
    case ProcessAction::SignalUser2:
        return "send SIGUSR2 to";
    case ProcessAction::EfficiencyModeOn:
        return "turn Efficiency mode on for";
    case ProcessAction::EfficiencyModeOff:
        return "turn Efficiency mode off for";
    case ProcessAction::SetRealtimePriority:
        return "set Realtime priority for";
    case ProcessAction::None:
        break;
    }
    return "";
}

/// How long a result line offering "Authenticate and retry" stays up: long enough to read it and decide (#2308).
inline constexpr float AUTHORIZE_RESULT_SECONDS = 30.0F;

/// @p action on @p target as an administrator would redo it (#2308): "Authenticate and retry" after a
/// permission refusal. Nullopt for None, and for a POSIX signal, which only Linux sends and which has no helper to
/// retry it (#3784, #4433).
[[nodiscard]] inline std::optional<Platform::AuthorizedAction> authorizedActionFor(ProcessAction action,
                                                                                   const Platform::ProcessTarget& target)
{
    using Kind = Platform::AuthorizedAction::Kind;
    Platform::AuthorizedAction authorized;
    authorized.target = target;
    switch (action)
    {
    case ProcessAction::Terminate:
        authorized.kind = Kind::Terminate;
        return authorized;
    case ProcessAction::Kill:
        authorized.kind = Kind::Kill;
        return authorized;
    case ProcessAction::Stop:
        authorized.kind = Kind::Stop;
        return authorized;
    case ProcessAction::Resume:
        authorized.kind = Kind::Resume;
        return authorized;
    case ProcessAction::SignalHangup:
    case ProcessAction::SignalInterrupt:
    case ProcessAction::SignalQuit:
    case ProcessAction::SignalUser1:
    case ProcessAction::SignalUser2:
        break;
    case ProcessAction::EfficiencyModeOn:
    case ProcessAction::EfficiencyModeOff:
        authorized.kind = Kind::SetEfficiencyMode;
        authorized.efficiencyMode = action == ProcessAction::EfficiencyModeOn;
        return authorized;
    case ProcessAction::SetRealtimePriority:
        // The helper sets it as any priority change (#3429): running elevated, it gets Realtime, not High.
        authorized.kind = Kind::SetPriority;
        authorized.nice = REALTIME_PRIORITY_NICE;
        return authorized;
    case ProcessAction::None:
        break;
    }
    return std::nullopt;
}

/// The action as the result line says it while it runs (#2305): "Terminating", "Suspending".
[[nodiscard]] inline const char* actionProgressLabel(ProcessAction action)
{
    switch (action)
    {
    case ProcessAction::Terminate:
        return "Terminating";
    case ProcessAction::Kill:
        return "Killing";
    case ProcessAction::Stop:
        return "Suspending";
    case ProcessAction::Resume:
        return "Resuming";
    case ProcessAction::SignalHangup:
        return "Sending SIGHUP to";
    case ProcessAction::SignalInterrupt:
        return "Sending SIGINT to";
    case ProcessAction::SignalQuit:
        return "Sending SIGQUIT to";
    case ProcessAction::SignalUser1:
        return "Sending SIGUSR1 to";
    case ProcessAction::SignalUser2:
        return "Sending SIGUSR2 to";
    case ProcessAction::EfficiencyModeOn:
        return "Turning Efficiency mode on for";
    case ProcessAction::EfficiencyModeOff:
        return "Turning Efficiency mode off for";
    case ProcessAction::SetRealtimePriority:
        return "Setting Realtime priority for";
    case ProcessAction::None:
        break;
    }
    return "Acting on";
}

/// The action's name as its button, the confirm dialog's title and its confirm button show it:
/// actionVerb() capitalised ("Kill", "Suspend"), so all three use one word (#1203).
[[nodiscard]] inline const char* actionLabel(ProcessAction action)
{
    switch (action)
    {
    case ProcessAction::Terminate:
        return "Terminate";
    case ProcessAction::Kill:
        return "Kill";
    case ProcessAction::Stop:
        return "Suspend";
    case ProcessAction::Resume:
        return "Resume";
    case ProcessAction::SignalHangup:
    case ProcessAction::SignalInterrupt:
    case ProcessAction::SignalQuit:
    case ProcessAction::SignalUser1:
    case ProcessAction::SignalUser2:
        return signalName(action); // "SIGHUP sent to PID 1234"
    case ProcessAction::EfficiencyModeOn:
        return "Turn on Efficiency mode"; // the confirm's button, as Task Manager's
    case ProcessAction::EfficiencyModeOff:
        return "Turn off Efficiency mode";
    case ProcessAction::SetRealtimePriority:
        return "Set Realtime priority";
    case ProcessAction::None:
        break;
    }
    return "";
}

/// True for the actions that end the process (Terminate, Kill), which can lose its unsaved work and
/// cannot be undone. Their buttons are drawn in the theme's danger colour; Suspend and Resume, which
/// undo each other, are not (#1273).
[[nodiscard]] constexpr bool isDestructiveAction(ProcessAction action) noexcept
{
    return action == ProcessAction::Terminate || action == ProcessAction::Kill;
}

/// Whether the confirm dialog's button for @p action takes the danger fill: the destructive actions, and
/// Set Realtime priority (#3429), which can make the whole desktop unresponsive.
[[nodiscard]] constexpr bool confirmsInDanger(ProcessAction action) noexcept
{
    return isDestructiveAction(action) || action == ProcessAction::SetRealtimePriority;
}

/// Confirm dialog title, "Kill firefox (PID 1234)?": the action, then the process it hits (#1203).
[[nodiscard]] inline std::string confirmTitle(ProcessAction action, std::string_view processName, std::int32_t pid)
{
    if (signalFor(action).has_value())
    {
        return std::format("Send {} to {} (PID {})?", signalName(action), processName, pid); // #3063
    }
    if (isEfficiencyModeAction(action) || action == ProcessAction::SetRealtimePriority)
    {
        return std::format("{} for {} (PID {})?", actionLabel(action), processName, pid); // #3071, #3429
    }
    return std::format("{} {} (PID {})?", actionLabel(action), processName, pid);
}

/// The end of Linux's Efficiency mode confirm (#3202), and what it says instead where the session can't raise a priority
/// again (#4793): an unprivileged user may lower a process's priority but not raise it (RLIMIT_NICE is 0 unless one was
/// granted), so turning it off there needs an Administrator session.
inline constexpr std::string_view EFFICIENCY_MODE_RESTORES_TEXT = "Turning Efficiency mode off restores both.";
inline constexpr std::string_view EFFICIENCY_MODE_ONE_WAY_TEXT =
    "This session can lower a priority but not raise it again, so turning Efficiency mode off needs TaskSmack (Administrator): "
    "until then, or until the process restarts, it stays on.";
inline constexpr std::string_view EFFICIENCY_MODE_OFF_NEEDS_TEXT =
    "This session usually can't raise one: that needs TaskSmack (Administrator).";

/// Confirm dialog body: what the action does to this process, so the outcome of a destructive
/// action is stated rather than hidden behind "Are you sure?" (#1203). @p canRaisePriority: this session may raise a
/// priority it lowered (Linux: CAP_SYS_NICE; sessionCanRaisePriority()). Without it, Linux's Efficiency mode is one-way,
/// and its confirms say so rather than promise a restore the kernel refuses (#4793).
[[nodiscard]] inline std::string
confirmBody(ProcessAction action, std::string_view processName, std::int32_t pid, bool canRaisePriority = true)
{
    static_cast<void>(canRaisePriority); // Windows restores a priority class without a privilege
    switch (action)
    {
    case ProcessAction::Terminate:
#ifdef _WIN32
        // Windows asks through the process's windows (WM_CLOSE): say so before the confirm, not only when it fails (#4755).
        return std::format("{} (PID {}) will be asked to exit. It can save its work first, or refuse. Windows asks through its "
                           "windows, so a process with no window can't be asked: use Kill to end it.",
                           processName,
                           pid);
#else
        return std::format("{} (PID {}) will be asked to exit. It can save its work first, or refuse.", processName, pid);
#endif
    case ProcessAction::Kill:
        return std::format("{} (PID {}) will end immediately, without saving its work.", processName, pid);
    case ProcessAction::Stop:
        return std::format("{} (PID {}) will stop running until it is resumed.", processName, pid);
    case ProcessAction::Resume:
        return std::format("{} (PID {}) will continue running.", processName, pid);
    case ProcessAction::SignalHangup:
        return std::format("{} (PID {}) gets SIGHUP. A daemon usually reloads its configuration; a program with no handler for it ends.",
                           processName,
                           pid);
    case ProcessAction::SignalInterrupt:
        return std::format("{} (PID {}) gets SIGINT, as Ctrl+C sends: most programs stop what they're doing and exit.", processName, pid);
    case ProcessAction::SignalQuit:
        return std::format("{} (PID {}) gets SIGQUIT: most programs exit and leave a core dump.", processName, pid);
    case ProcessAction::SignalUser1:
    case ProcessAction::SignalUser2:
        return std::format("{} (PID {}) gets {}, which runs its own handler for it if it has one; a program with none ends.",
                           processName,
                           pid,
                           signalName(action));
    case ProcessAction::EfficiencyModeOn:
#ifdef _WIN32
        return std::format("{} (PID {}) will run at Idle priority on Windows' power-saving scheduling (EcoQoS): it uses less power "
                           "and may run slower, and some programs become unstable. Turning Efficiency mode off restores its priority.",
                           processName,
                           pid);
#else
        // Linux (#3202): nice 19, and the cgroup's lowest CPU weight where it is alone in its cgroup.
        return std::format("{} (PID {}) will run at nice 19, the lowest priority, and if it is alone in its cgroup, at the lowest CPU "
                           "weight: it gets CPU time when other work leaves some, so it may run much slower. {}",
                           processName,
                           pid,
                           canRaisePriority ? EFFICIENCY_MODE_RESTORES_TEXT : EFFICIENCY_MODE_ONE_WAY_TEXT);
#endif
    case ProcessAction::EfficiencyModeOff:
#ifndef _WIN32
        if (!canRaisePriority)
        {
            return std::format("{} (PID {}) will leave Efficiency mode if its priority can be raised again. {}",
                               processName,
                               pid,
                               EFFICIENCY_MODE_OFF_NEEDS_TEXT);
        }
#endif
        return std::format("{} (PID {}) will leave Efficiency mode, and its priority will be restored.", processName, pid);
    case ProcessAction::SetRealtimePriority:
        // The warning #3429 asks for: what Realtime does, and that it can make the desktop unresponsive.
        return std::format("{} (PID {}) will run at the Realtime priority class, ahead of Windows' own work, the mouse and "
                           "keyboard included. If it keeps the CPU busy, it can make the desktop unresponsive until it ends. "
                           "Without administrator rights, Windows sets High instead.",
                           processName,
                           pid);
    case ProcessAction::None:
        break;
    }
    return {};
}

/// The process an action on the current selection is meant for.
///
/// The start time comes only from a snapshot already confirmed to be of the selected process (the
/// pane checks the unique key before caching one). Without such a snapshot it is left unknown, and
/// the platform refuses the action rather than send it to whatever holds the PID (#973).
///
/// @param selectedPid        PID of the selected process.
/// @param confirmedSnapshot  Latest snapshot of that same process, or nullptr if there is none.
[[nodiscard]] inline Platform::ProcessTarget targetForSelection(std::int32_t selectedPid, const Domain::ProcessSnapshot* confirmedSnapshot)
{
    return {.pid = selectedPid, .startTimeTicks = (confirmedSnapshot != nullptr) ? confirmedSnapshot->startTimeTicks : 0};
}

/// Dispatch a confirmed process action to the given IProcessActions implementation.
/// Pure aside from the call through `actions` - no ProcessDetailsPanel state is touched -
/// so it's directly testable with a mock IProcessActions.
[[nodiscard]] inline Platform::ProcessActionResult
dispatchProcessAction(Platform::IProcessActions& actions, ProcessAction action, const Platform::ProcessTarget& target)
{
    switch (action)
    {
    case ProcessAction::Terminate:
        return actions.terminate(target);
    case ProcessAction::Kill:
        return actions.kill(target);
    case ProcessAction::Stop:
        return actions.stop(target);
    case ProcessAction::Resume:
        return actions.resume(target);
    case ProcessAction::SignalHangup:
    case ProcessAction::SignalInterrupt:
    case ProcessAction::SignalQuit:
    case ProcessAction::SignalUser1:
    case ProcessAction::SignalUser2:
        if (const std::optional<Platform::ProcessSignal> signal = signalFor(action))
        {
            return actions.sendSignal(target, *signal);
        }
        break;
    case ProcessAction::EfficiencyModeOn:
        return actions.setEfficiencyMode(target, true);
    case ProcessAction::EfficiencyModeOff:
        return actions.setEfficiencyMode(target, false);
    case ProcessAction::SetRealtimePriority:
        return actions.setPriority(target, REALTIME_PRIORITY_NICE);
    case ProcessAction::None:
        break;
    }
    // ProcessAction::None can't be reached today (ProcessDetailsPanel always sets the
    // confirmation action and the show-dialog flag together), but this keeps that
    // invariant from being a silent "reports success" bug if that ever changes.
    return Platform::ProcessActionResult::error("No action selected");
}

/// The feedback line ProcessDetailsPanel shows after a dispatched action. The outcome travels as
/// `ok` rather than being recovered by searching the text for "Error"/"Failed", which a platform
/// error message or a process name could make wrong either way (#1203).
struct ActionResultMessage
{
    bool ok = false;
    std::string text; ///< Empty when there is nothing to show.
    /// Neither a success nor a failure: the user called it off at a system prompt (Run new task's dismissed
    /// UAC prompt, #3427). ok is false, since nothing was done, but the line is drawn in the normal text
    /// colour, not the error colour.
    bool neutral = false;

    [[nodiscard]] bool empty() const noexcept
    {
        return text.empty();
    }

    /// Whether it says something went wrong: such a line stays until it is dismissed or replaced (ResultLine.h, #4757).
    [[nodiscard]] bool failed() const noexcept
    {
        return !ok && !neutral && !empty();
    }
};

/// What a dialog's Apply runs (#3886): the line shown meanwhile, the platform call, the result line, and the action
/// a refusal may retry as an administrator (none when no helper can). The row menu (ProcessesPanel::runRowAction())
/// and Process Details' Actions card (ProcessActionsView::runAction()) each run it on their own worker, so the call
/// is put together once (affinityApply(), schedPolicyApply()).
struct DialogApply
{
    std::string pending;
    std::function<Platform::ProcessActionResult()> work;
    std::function<ActionResultMessage(const Platform::ProcessActionResult&)> format;
    std::optional<Platform::AuthorizedAction> retry;
};

/// "Suspend sent to PID 321" / "Could not suspend PID 321: Operation not permitted", as a pure
/// function of the action, pid, and result. An Efficiency mode success adds the platform's note when it
/// has one: "Efficiency mode off for PID 321 (its priority was set to Normal, ...)" (#3281).
[[nodiscard]] inline ActionResultMessage
formatActionResultMessage(ProcessAction action, std::int32_t pid, const Platform::ProcessActionResult& result)
{
    if (result.success && isEfficiencyModeAction(action))
    {
        std::string text = std::format("Efficiency mode {} for PID {}", action == ProcessAction::EfficiencyModeOn ? "on" : "off", pid);
        if (!result.successNote.empty())
        {
            text += std::format(" ({})", result.successNote); // its priority set to Normal, not restored (#3281)
        }
        return {.ok = true, .text = std::move(text)};
    }
    if (result.success && action == ProcessAction::SetRealtimePriority)
    {
        std::string text = std::format("Priority of PID {} set to Realtime", pid); // #3429
        if (!result.successNote.empty())
        {
            text += std::format(" ({})", result.successNote); // its class couldn't be read back
        }
        return {.ok = true, .text = std::move(text)};
    }
    if (result.success)
    {
        return {.ok = true, .text = std::format("{} sent to PID {}", actionLabel(action), pid)};
    }
    return {.ok = false, .text = std::format("Could not {} PID {}: {}", actionVerb(action), pid, result.errorMessage)};
}

} // namespace App::Detail
