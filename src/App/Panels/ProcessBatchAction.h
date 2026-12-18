#pragma once

// Batch process actions over the Processes table's multi-selection (#804): the confirmation's text,
// the run over every selected process, and the one-line summary of how it went. Pure aside from the
// calls through IProcessActions, so it is unit-tested with MockProcessActions
// (test_ProcessBatchAction.cpp). The single-process wording and dispatch it builds on are in
// ProcessDetailsPanel_ActionHelpers.h. A batch priority change (#1484) runs the same way, with the
// nice value carried alongside (runBatchPriority()), and a batch I/O priority change (#3551) with the
// class and level (runBatchIoPriority()).
//
// Each process is acted on by its ProcessTarget (PID and start time), exactly as a single action is:
// the platform refuses any whose PID now belongs to another process (#973), and that refusal is
// reported as one of the batch's failures.
//
// A confirmed batch runs on a worker (ProcessBatchRun.h, #2142), not the frame: a run takes a stop
// token, checked before each target, and counts the targets it has done for the toolbar's progress.

#include "App/Panels/IoPriorityText.h"
#include "App/Panels/ProcessDetailsPanel_ActionHelpers.h"
#include "App/Panels/ProcessDetailsPanel_PriorityHelpers.h"
#include "Domain/PriorityConfig.h"
#include "Platform/IProcessActions.h"
#include "Platform/IoPriorityTypes.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <format>
#include <iterator>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace App::ProcessBatch
{

/// At most this many processes are named in the confirmation; the rest are counted ("and 12 more").
/// TaskSmack itself and PID 1 are named whatever the count (isNotableTarget()).
inline constexpr std::size_t CONFIRM_LIST_LIMIT = 8;

/// At most this many failures are quoted in the result line; the rest are counted.
inline constexpr std::size_t RESULT_FAILURE_LIMIT = 3;

/// The system's init process (systemd and the like) on Linux.
inline constexpr std::int32_t INIT_PID = 1;

/// One process a batch action is for: its identity, its name for the dialog and the result, and the
/// priority the dialog lists for it when it was picked: its priority for the batch priority dialog
/// (#1539), its I/O priority for the batch I/O priority dialog (#3551); empty when not known.
struct BatchTarget
{
    Platform::ProcessTarget target;
    std::string name;
    std::string priority;
};

/// Whether @p pid is one the confirmation must always name, never fold into "and N more": TaskSmack's
/// own process (@p ownPid) or PID 1. Neither is refused -- the single-process actions are not -- but
/// acting on either has consequences the user must see before confirming.
[[nodiscard]] constexpr bool isNotableTarget(std::int32_t pid, std::int32_t ownPid) noexcept
{
    return pid == INIT_PID || (ownPid > 0 && pid == ownPid);
}

/// The selected processes still listed in @p snapshots, as targets, in @p snapshots' order. @p isSelected
/// is asked with each snapshot's exact identity, PID and start time (an O(1) set lookup in
/// ProcessesPanel). A selected process that has exited is simply not found, so it is never acted on,
/// and no other process can stand in for it: not one given its PID, and not one whose uniqueKey hash
/// happens to match, since the hash is never what is compared (#1503).
template<typename SnapshotRange, typename SelectedPredicate>
[[nodiscard]] std::vector<BatchTarget> resolveTargets(const SnapshotRange& snapshots, SelectedPredicate isSelected)
{
    std::vector<BatchTarget> targets;
    for (const auto& snapshot : snapshots)
    {
        const Platform::ProcessTarget target{.pid = snapshot.pid, .startTimeTicks = snapshot.startTimeTicks};
        if (isSelected(target))
        {
            targets.push_back({
                .target = target,
                .name = snapshot.name,
                .priority = std::string(Domain::Priority::getProcessPriorityLabel(snapshot.priorityClass, snapshot.nice)),
            });
        }
    }
    return targets;
}

/// As resolveTargets(), with each target's current I/O priority (#3551) for the batch I/O priority
/// dialog's list, in the words of the Processes table's I/O Priority column; empty when not known.
template<typename SnapshotRange, typename SelectedPredicate>
[[nodiscard]] std::vector<BatchTarget> resolveIoPriorityTargets(const SnapshotRange& snapshots, SelectedPredicate isSelected)
{
    std::vector<BatchTarget> targets;
    for (const auto& snapshot : snapshots)
    {
        const Platform::ProcessTarget target{.pid = snapshot.pid, .startTimeTicks = snapshot.startTimeTicks};
        if (isSelected(target))
        {
            targets.push_back({
                .target = target,
                .name = snapshot.name,
                .priority = snapshot.ioPriority.has_value()
                              ? std::string(Detail::ioPriorityText(*snapshot.ioPriority, snapshot.nice, snapshot.schedPolicy).view())
                              : std::string(),
            });
        }
    }
    return targets;
}

/// "Kill 5 processes?"
/// @p root and every process descended from it in @p snapshots, as targets, leaves first (#3059): a child
/// is ended before its parent, so none is re-parented and left running when its parent goes first. The
/// descendants are the snapshots' childrenIndices, which the tree build links only where the parent
/// started no later than the child, so a process that reused a PID is never taken for a child. Empty
/// when @p root (by PID and start time) is no longer listed.
template<typename SnapshotVector>
[[nodiscard]] std::vector<BatchTarget> resolveTreeTargets(const SnapshotVector& snapshots, const Platform::ProcessTarget& root)
{
    std::size_t rootRow = snapshots.size();
    for (std::size_t row = 0; row < snapshots.size(); ++row)
    {
        if (snapshots[row].pid == root.pid && snapshots[row].startTimeTicks == root.startTimeTicks)
        {
            rootRow = row;
            break;
        }
    }
    std::vector<BatchTarget> targets;
    if (rootRow == snapshots.size())
    {
        return targets;
    }
    // An iterative post-order walk (a deep tree can't overflow the stack): each entry is a row and the
    // next of its children to visit. visited guards against a malformed index list visiting a row twice.
    std::vector<bool> visited(snapshots.size(), false);
    std::vector<std::pair<std::size_t, std::size_t>> stack{{rootRow, 0}};
    visited[rootRow] = true;
    while (!stack.empty())
    {
        const std::size_t row = stack.back().first;
        const auto& children = snapshots[row].childrenIndices;
        if (stack.back().second < children.size())
        {
            const std::size_t child = children[stack.back().second++];
            if (child < snapshots.size() && !visited[child])
            {
                visited[child] = true;
                stack.emplace_back(child, 0);
            }
            continue;
        }
        const auto& snapshot = snapshots[row];
        targets.push_back({
            .target = {.pid = snapshot.pid, .startTimeTicks = snapshot.startTimeTicks},
            .name = snapshot.name,
            .priority = std::string(Domain::Priority::getProcessPriorityLabel(snapshot.priorityClass, snapshot.nice)),
        });
        stack.pop_back();
    }
    return targets;
}

/// The title of End process tree's confirmation (#3059): the process it starts from, and how many it
/// ends in all.
[[nodiscard]] inline std::string treeConfirmTitle(std::string_view rootName, std::int32_t rootPid, std::size_t count)
{
    return std::format("End {} (PID {}) and its {} descendant process{}?", rootName, rootPid, count - 1, count == 2 ? "" : "es");
}

[[nodiscard]] inline std::string confirmTitle(Detail::ProcessAction action, std::size_t count)
{
    return std::format("{} {} processes?", Detail::actionLabel(action), count);
}

/// What the action does to these processes, as the single confirmation states it for one (#1203). @p canRaisePriority
/// as Detail::confirmBody() takes it (#4793).
[[nodiscard]] inline std::string confirmSummary(Detail::ProcessAction action, std::size_t count, bool canRaisePriority = true)
{
    static_cast<void>(canRaisePriority); // Windows restores a priority class without a privilege
    switch (action)
    {
    case Detail::ProcessAction::Terminate:
#ifdef _WIN32
        // Windows asks through each process's windows (#4755): one with none can't be asked.
        return std::format("{} processes will be asked to exit. Each can save its work first, or refuse. Windows asks through their "
                           "windows, so one with no window can't be asked: use Kill to end it.",
                           count);
#else
        return std::format("{} processes will be asked to exit. Each can save its work first, or refuse.", count);
#endif
    case Detail::ProcessAction::Kill:
        return std::format("{} processes will end immediately, without saving their work.", count);
    case Detail::ProcessAction::Stop:
        return std::format("{} processes will stop running until they are resumed.", count);
    case Detail::ProcessAction::Resume:
        return std::format("{} processes will continue running.", count);
    case Detail::ProcessAction::SignalHangup:
    case Detail::ProcessAction::SignalInterrupt:
    case Detail::ProcessAction::SignalQuit:
    case Detail::ProcessAction::SignalUser1:
    case Detail::ProcessAction::SignalUser2:
        return std::format("{} processes get {}.", count, Detail::signalName(action));
    case Detail::ProcessAction::EfficiencyModeOn:
#ifdef _WIN32
        return std::format("{} processes will run at Idle priority on Windows' power-saving scheduling (EcoQoS).", count);
#else
        // #3202; one-way where the session can't raise a priority again (#4793)
        return canRaisePriority
                 ? std::format("{} processes will run at nice 19, the lowest priority.", count)
                 : std::format("{} processes will run at nice 19, the lowest priority. {}", count, Detail::EFFICIENCY_MODE_ONE_WAY_TEXT);
#endif
    case Detail::ProcessAction::EfficiencyModeOff:
#ifndef _WIN32
        if (!canRaisePriority)
        {
            return std::format("{} processes will leave Efficiency mode if their priorities can be raised again. {}",
                               count,
                               Detail::EFFICIENCY_MODE_OFF_NEEDS_TEXT);
        }
#endif
        return std::format("{} processes will leave Efficiency mode, and their priorities will be restored.", count);
    case Detail::ProcessAction::SetRealtimePriority: // one process at a time (#3429), never a batch: said for completeness
        return std::format("{} processes will run at the Realtime priority class, which can make the desktop unresponsive.", count);
    case Detail::ProcessAction::None:
        break;
    }
    return {};
}

/// Which of TaskSmack itself and PID 1 appendTargetList() listed (null: not among the targets).
struct NotableTargets
{
    const BatchTarget* self = nullptr;
    const BatchTarget* init = nullptr;
};

/// Appends the processes to @p body by name and PID, a line each -- TaskSmack itself and PID 1 first
/// and always, then the others up to CONFIRM_LIST_LIMIT names in all, then "and N more" -- and returns
/// which of TaskSmack itself and PID 1 are among them. @p ownPid is TaskSmack's own PID (0 when
/// unknown).
inline NotableTargets appendTargetList(std::string& body, std::span<const BatchTarget> targets, std::int32_t ownPid)
{
    std::size_t listed = 0;
    NotableTargets notable;
    for (const BatchTarget& t : targets)
    {
        if (isNotableTarget(t.target.pid, ownPid))
        {
            std::format_to(std::back_inserter(body), "\n    {} (PID {})", t.name, t.target.pid);
            ++listed;
            // Independent: TaskSmack can itself be PID 1 (the init of a PID namespace), and then
            // both warnings apply (#804 review).
            if (t.target.pid == INIT_PID)
            {
                notable.init = &t;
            }
            if (ownPid > 0 && t.target.pid == ownPid)
            {
                notable.self = &t;
            }
        }
    }
    for (const BatchTarget& t : targets)
    {
        if (listed >= CONFIRM_LIST_LIMIT)
        {
            break;
        }
        if (!isNotableTarget(t.target.pid, ownPid))
        {
            std::format_to(std::back_inserter(body), "\n    {} (PID {})", t.name, t.target.pid);
            ++listed;
        }
    }
    if (listed < targets.size())
    {
        std::format_to(std::back_inserter(body), "\n    and {} more", targets.size() - listed);
    }
    return notable;
}

/// The processes a list names, in order -- TaskSmack itself and PID 1 first and always, then the
/// others up to @p limit in all -- and how many it leaves out: the batch priority dialog's list (#1539),
/// the same choice appendTargetList() makes for a confirmation's text.
struct ListedTargets
{
    std::vector<const BatchTarget*> listed;
    std::size_t more = 0;
    NotableTargets notable;
};

[[nodiscard]] inline ListedTargets
listTargets(std::span<const BatchTarget> targets, std::int32_t ownPid, std::size_t limit = CONFIRM_LIST_LIMIT)
{
    ListedTargets out;
    for (const BatchTarget& t : targets)
    {
        if (isNotableTarget(t.target.pid, ownPid))
        {
            out.listed.push_back(&t);
            if (t.target.pid == INIT_PID)
            {
                out.notable.init = &t;
            }
            if (ownPid > 0 && t.target.pid == ownPid)
            {
                out.notable.self = &t;
            }
        }
    }
    for (const BatchTarget& t : targets)
    {
        if (out.listed.size() >= limit)
        {
            break;
        }
        if (!isNotableTarget(t.target.pid, ownPid))
        {
            out.listed.push_back(&t);
        }
    }
    out.more = targets.size() - out.listed.size();
    return out;
}

/// Appends a paragraph for each of TaskSmack itself and PID 1 that @p notable has: "This includes
/// TaskSmack itself (PID 4000). It is {selfDone} last." and "This includes PID 1 (systemd), ...".
inline void appendNotableWarnings(std::string& body, const NotableTargets& notable, std::string_view selfDone)
{
    if (notable.self != nullptr)
    {
        std::format_to(
            std::back_inserter(body), "\n\nThis includes TaskSmack itself (PID {}). It is {} last.", notable.self->target.pid, selfDone);
    }
    if (notable.init != nullptr)
    {
        std::format_to(std::back_inserter(body), "\n\nThis includes PID 1 ({}), the system's init process.", notable.init->name);
    }
}

/// The confirmation's body: the summary, then the processes by name and PID (appendTargetList()), then
/// a line for each of TaskSmack itself and PID 1 that is among them. @p ownPid is TaskSmack's own PID
/// (0 when unknown).
[[nodiscard]] inline std::string
confirmBody(Detail::ProcessAction action, std::span<const BatchTarget> targets, std::int32_t ownPid, bool canRaisePriority = true)
{
    std::string body = confirmSummary(action, targets.size(), canRaisePriority);
    body += '\n';
    const NotableTargets notable = appendTargetList(body, targets, ownPid);
    appendNotableWarnings(body, notable, action == Detail::ProcessAction::Resume ? "resumed" : "acted on");
    return body;
}

/// One process the action could not be sent to, and why.
struct BatchFailure
{
    std::int32_t pid = 0;
    std::string name;
    std::string error;
};

/// How a batch went: how many were attempted and succeeded, and the first RESULT_FAILURE_LIMIT
/// failures (failed() counts them all).
struct BatchResult
{
    std::size_t attempted = 0;
    std::size_t succeeded = 0;
    std::vector<BatchFailure> firstFailures;
    /// Every process the action worked on, by identity, in the order acted on: a batch Suspend or Resume has the row
    /// menu wait for newer samples of each (#5232).
    // NOLINTNEXTLINE(readability-redundant-member-init) - {} lets designated initializers omit it without a warning
    std::vector<Platform::ProcessTarget> succeededTargets{};

    [[nodiscard]] std::size_t failed() const noexcept
    {
        return attempted - succeeded;
    }
};

/// Calls @p actOnTarget (a ProcessTarget in, a ProcessActionResult out) for every target, one
/// ProcessTarget at a time, each checked by the platform exactly as a single action is, and tallies
/// the results. TaskSmack's own process (@p ownPid) goes last, so an action that ends TaskSmack has
/// reached every other target first. Once @p stopToken is requested no further target is acted on (the
/// result counts only those attempted); @p done, when given, counts each target as it is finished, for
/// a progress line read on another thread (#2142).
template<typename ActOnTarget>
[[nodiscard]] BatchResult runBatch(std::span<const BatchTarget> targets,
                                   std::int32_t ownPid,
                                   const ActOnTarget& actOnTarget,
                                   const std::stop_token& stopToken = {},
                                   std::atomic<std::size_t>* done = nullptr)
{
    BatchResult result;
    const auto runOne = [&](const BatchTarget& t)
    {
        if (stopToken.stop_requested())
        {
            return;
        }
        ++result.attempted;
        const Platform::ProcessActionResult r = actOnTarget(t.target);
        if (r.success)
        {
            ++result.succeeded;
            result.succeededTargets.push_back(t.target);
        }
        else if (result.firstFailures.size() < RESULT_FAILURE_LIMIT)
        {
            result.firstFailures.push_back({.pid = t.target.pid, .name = t.name, .error = r.errorMessage});
        }
        if (done != nullptr)
        {
            done->fetch_add(1, std::memory_order_relaxed); // a count for display only: orders nothing else
        }
    };
    const auto isSelf = [ownPid](const BatchTarget& t)
    {
        return ownPid > 0 && t.target.pid == ownPid;
    };
    for (const BatchTarget& t : targets)
    {
        if (!isSelf(t))
        {
            runOne(t);
        }
    }
    for (const BatchTarget& t : targets)
    {
        if (isSelf(t))
        {
            runOne(t);
        }
    }
    return result;
}

/// Sends @p action to every target through @p actions (runBatch()): a Kill or Terminate that ends
/// TaskSmack has reached every other target first. @p stopToken and @p done as runBatch()'s.
[[nodiscard]] inline BatchResult runBatchAction(Platform::IProcessActions& actions,
                                                Detail::ProcessAction action,
                                                std::span<const BatchTarget> targets,
                                                std::int32_t ownPid,
                                                const std::stop_token& stopToken = {},
                                                std::atomic<std::size_t>* done = nullptr)
{
    return runBatch(
        targets,
        ownPid,
        [&actions, action](const Platform::ProcessTarget& target) { return Detail::dispatchProcessAction(actions, action, target); },
        stopToken,
        done);
}

/// Appends @p result's quoted failures to @p text -- ": PID 1 (systemd): Operation not permitted;
/// ..." -- and counts the rest ("; and 2 more").
inline void appendFailures(std::string& text, const BatchResult& result)
{
    std::string_view separator = ": ";
    for (const BatchFailure& f : result.firstFailures)
    {
        std::format_to(std::back_inserter(text), "{}PID {} ({}): {}", separator, f.pid, f.name, f.error);
        separator = "; ";
    }
    if (result.failed() > result.firstFailures.size())
    {
        std::format_to(std::back_inserter(text), "; and {} more", result.failed() - result.firstFailures.size());
    }
}

/// The toolbar's one-line result: "Kill sent to 5 processes", or "Kill sent to 3 of 5 processes; 2
/// failed: PID 1 (systemd): Operation not permitted; ...", or "Could not kill 5 processes: ...". The
/// first RESULT_FAILURE_LIMIT failures are quoted and the rest counted. `ok` only when every one
/// succeeded.
[[nodiscard]] inline Detail::ActionResultMessage formatBatchResultMessage(Detail::ProcessAction action, const BatchResult& result)
{
    if (result.failed() == 0)
    {
        return {.ok = true, .text = std::format("{} sent to {} processes", Detail::actionLabel(action), result.attempted)};
    }
    std::string text = (result.succeeded == 0) ? std::format("Could not {} {} processes", Detail::actionVerb(action), result.attempted)
                                               : std::format("{} sent to {} of {} processes; {} failed",
                                                             Detail::actionLabel(action),
                                                             result.succeeded,
                                                             result.attempted,
                                                             result.failed());
    appendFailures(text, result);
    return {.ok = false, .text = std::move(text)};
}

// ---------------------------------------------------------------------------------------------------
// Batch priority (#1484): one nice value -- a priority class on Windows -- set on every selected
// process, picked and confirmed in one dialog that lists them (ProcessBatchPriorityDialog, #1539), and
// summarised in the same one line as the actions above.
// ---------------------------------------------------------------------------------------------------

/// Whether the Processes table's row menu offers "Set priority for N processes...": only for a row of a
/// multi-selection (@p batchCount, 0 for a single row, whose priority stays in Process Details), and only
/// where the platform can set priority.
[[nodiscard]] constexpr bool offersBatchPriority(const Platform::ProcessActionCapabilities& capabilities, std::size_t batchCount) noexcept
{
    return batchCount > 1 && capabilities.canSetPriority;
}

/// "1 process", "5 processes".
[[nodiscard]] inline std::string processCountText(std::size_t count)
{
    return std::format("{} {}", count, count == 1 ? "process" : "processes");
}

/// The priority a batch sets, as it will be applied: the class name on Windows, where setPriority()
/// maps the nice value to a priority class (#1204), so that class is what the processes get; the label
/// with its nice value elsewhere ("Below Normal (nice: 10)"). @p nice is held to the nice range first,
/// as runBatchPriority() holds it.
[[nodiscard]] inline std::string priorityValueText(std::int32_t nice, bool windowsClasses = Detail::PRIORITY_USES_WINDOWS_CLASSES)
{
    return Detail::priorityDisplayText(Domain::Priority::clampNice(nice), windowsClasses);
}

/// Sets @p nice, held to the nice range, on every target through @p actions (runBatch()), TaskSmack's
/// own process last. @p stopToken and @p done as runBatch()'s.
[[nodiscard]] inline BatchResult runBatchPriority(Platform::IProcessActions& actions,
                                                  std::span<const BatchTarget> targets,
                                                  std::int32_t nice,
                                                  std::int32_t ownPid,
                                                  const std::stop_token& stopToken = {},
                                                  std::atomic<std::size_t>* done = nullptr)
{
    const std::int32_t clamped = Domain::Priority::clampNice(nice);
    return runBatch(
        targets,
        ownPid,
        [&actions, clamped](const Platform::ProcessTarget& target) { return actions.setPriority(target, clamped); },
        stopToken,
        done);
}

/// The toolbar's one-line result for a batch priority change, naming what was applied: "Priority set to
/// Below Normal (nice: 10) for 5 processes", or "Priority set to ... for 3 of 5 processes; 2 failed:
/// PID 1 (systemd): Permission denied; ...", or "Could not set priority to High (nice: -15) for 5
/// processes: ...". The first RESULT_FAILURE_LIMIT failures are quoted and the rest counted. `ok` only
/// when every one succeeded.
[[nodiscard]] inline Detail::ActionResultMessage
formatBatchPriorityResultMessage(std::int32_t nice, const BatchResult& result, bool windowsClasses = Detail::PRIORITY_USES_WINDOWS_CLASSES)
{
    const std::string value = priorityValueText(nice, windowsClasses);
    if (result.failed() == 0)
    {
        return {.ok = true, .text = std::format("Priority set to {} for {}", value, processCountText(result.attempted))};
    }
    std::string text = (result.succeeded == 0)
                         ? std::format("Could not set priority to {} for {}", value, processCountText(result.attempted))
                         : std::format("Priority set to {} for {} of {}; {} failed",
                                       value,
                                       result.succeeded,
                                       processCountText(result.attempted),
                                       result.failed());
    appendFailures(text, result);
    return {.ok = false, .text = std::move(text)};
}

// ---------------------------------------------------------------------------------------------------
// Batch I/O priority (#3551): one I/O priority -- an ionice class and level on Linux, a hint on Windows
// -- set on every selected process, picked and confirmed in one dialog that lists them
// (ProcessBatchIoPriorityDialog), and summarised in the same one line as the batch priority above.
// ---------------------------------------------------------------------------------------------------

/// Whether the Processes table's row menu offers "Set I/O priority for N processes...": only for a row
/// of a multi-selection (@p batchCount, 0 for a single row, whose I/O priority stays in Process
/// Details), and only where the platform can set I/O priority.
[[nodiscard]] constexpr bool offersBatchIoPriority(const Platform::ProcessActionCapabilities& capabilities, std::size_t batchCount) noexcept
{
    return batchCount > 1 && capabilities.canSetIoPriority;
}

/// The I/O priority a batch sets, in the I/O Priority column's words: "best-effort 4", "idle", "High";
/// "default (from nice)" for the class never set, which follows each process's own nice value.
[[nodiscard]] inline std::string ioPriorityValueText(const Platform::IoPriority& priority)
{
    return std::string(Detail::ioPriorityText(priority, std::nullopt).view());
}

/// Sets @p priority on every target through @p actions (runBatch()), TaskSmack's own process last. The
/// platform refuses what it always refuses for one process: on Linux PID 1 and kernel threads, on
/// Windows the System and critical processes. @p stopToken and @p done as runBatch()'s.
[[nodiscard]] inline BatchResult runBatchIoPriority(Platform::IProcessActions& actions,
                                                    std::span<const BatchTarget> targets,
                                                    const Platform::IoPriority& priority,
                                                    std::int32_t ownPid,
                                                    const std::stop_token& stopToken = {},
                                                    std::atomic<std::size_t>* done = nullptr)
{
    return runBatch(
        targets,
        ownPid,
        [&actions, priority](const Platform::ProcessTarget& target)
        { return actions.setIoPriority(target, priority.ioClass, priority.level); },
        stopToken,
        done);
}

/// The toolbar's one-line result for a batch I/O priority change, naming what was applied: "I/O
/// priority set to idle for 5 processes", or "I/O priority set to idle for 3 of 5 processes; 2 failed:
/// PID 1 (systemd): ...", or "Could not set I/O priority to realtime 0 for 5 processes: ...". The first
/// RESULT_FAILURE_LIMIT failures are quoted and the rest counted. `ok` only when every one succeeded.
[[nodiscard]] inline Detail::ActionResultMessage formatBatchIoPriorityResultMessage(const Platform::IoPriority& priority,
                                                                                    const BatchResult& result)
{
    const std::string value = ioPriorityValueText(priority);
    if (result.failed() == 0)
    {
        return {.ok = true, .text = std::format("I/O priority set to {} for {}", value, processCountText(result.attempted))};
    }
    std::string text = (result.succeeded == 0)
                         ? std::format("Could not set I/O priority to {} for {}", value, processCountText(result.attempted))
                         : std::format("I/O priority set to {} for {} of {}; {} failed",
                                       value,
                                       result.succeeded,
                                       processCountText(result.attempted),
                                       result.failed());
    appendFailures(text, result);
    return {.ok = false, .text = std::move(text)};
}

} // namespace App::ProcessBatch
