/// @file test_ProcessActionHelpers.cpp
/// @brief Mock-IProcessActions integration tests for App::Detail::dispatchProcessAction() and
/// formatActionResultMessage(), which Process Details' and the Processes table's actions run.
///
/// This is the "integration tests for process actions (with mock IProcessActions)" item from
/// #415. ProcessDetailsPanel.cpp itself is not linked into TaskSmackTests - it pulls in real
/// ImGui/ImPlot calls that aren't satisfiable in this test binary, the same reason
/// test_ProcessesPanel.cpp doesn't link ProcessesPanel.cpp either - so these tests exercise the
/// actual dispatch decision logic directly against a mock, which is the part #415 cared about.

#include "App/Panels/ProcessActionsView.h"
#include "App/Panels/ProcessBatchAction.h"
#include "App/Panels/ProcessDetailsPanel_ActionHelpers.h"
#include "Domain/PriorityConfig.h"
#include "Domain/ProcessSnapshot.h"
#include "Mocks/MockProbes.h"
#include "Platform/IProcessActions.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <format>
#include <initializer_list>
#include <optional>
#include <string>
#include <tuple>
#include <vector>

namespace App::Detail
{
namespace
{

TEST(ProcessActionHelpersTest, TerminateCallsTerminateWithPid)
{
    TestMocks::MockProcessActions mock;
    const auto result = dispatchProcessAction(mock, ProcessAction::Terminate, {.pid = 4242, .startTimeTicks = 1000});

    EXPECT_EQ(mock.terminateCount(), 1);
    EXPECT_EQ(mock.lastTerminatePid(), 4242);
    EXPECT_EQ(mock.killCount(), 0);
    EXPECT_EQ(mock.stopCount(), 0);
    EXPECT_EQ(mock.resumeCount(), 0);
    EXPECT_TRUE(result.success);
}

TEST(ProcessActionHelpersTest, DispatchPassesTheStartTimeThrough)
{
    // The start time is what lets the platform tell the selected process from a later one given
    // the same PID (#973); dropping it on the way would quietly turn every action back into PID-only.
    TestMocks::MockProcessActions mock;
    const auto result = dispatchProcessAction(mock, ProcessAction::Kill, {.pid = 4242, .startTimeTicks = 133'000'000'000ULL});

    EXPECT_TRUE(result.success);
    EXPECT_EQ(mock.lastTarget().pid, 4242);
    EXPECT_EQ(mock.lastTarget().startTimeTicks, 133'000'000'000ULL);
}

TEST(ProcessActionHelpersTest, TargetForSelectionTakesTheConfirmedSnapshotsStartTime)
{
    Domain::ProcessSnapshot snapshot;
    snapshot.pid = 4242;
    snapshot.startTimeTicks = 987'654'321ULL;

    const Platform::ProcessTarget target = targetForSelection(4242, &snapshot);

    EXPECT_EQ(target.pid, 4242);
    EXPECT_EQ(target.startTimeTicks, 987'654'321ULL);
}

TEST(ProcessActionHelpersTest, TargetForSelectionWithoutASnapshotLeavesTheStartTimeUnknown)
{
    // No snapshot has confirmed the selection yet, so there is nothing to vouch for the process
    // behind the PID. Unknown makes the platform refuse rather than act on the PID alone.
    const Platform::ProcessTarget target = targetForSelection(4242, nullptr);

    EXPECT_EQ(target.pid, 4242);
    EXPECT_EQ(target.startTimeTicks, 0ULL);
}

TEST(ProcessActionHelpersTest, KillCallsKillWithPid)
{
    TestMocks::MockProcessActions mock;
    const auto result = dispatchProcessAction(mock, ProcessAction::Kill, {.pid = 777, .startTimeTicks = 1000});

    EXPECT_EQ(mock.killCount(), 1);
    EXPECT_EQ(mock.lastKillPid(), 777);
    EXPECT_EQ(mock.terminateCount(), 0);
    EXPECT_TRUE(result.success);
}

TEST(ProcessActionHelpersTest, StopCallsStopWithPid)
{
    TestMocks::MockProcessActions mock;
    const auto result = dispatchProcessAction(mock, ProcessAction::Stop, {.pid = 88, .startTimeTicks = 1000});

    EXPECT_EQ(mock.stopCount(), 1);
    EXPECT_EQ(mock.lastStopPid(), 88);
    EXPECT_TRUE(result.success);
}

// #3063: each Signal* action sends its own signal and says it plainly. It has no administrator retry: only Linux
// sends one, and Linux has no helper (#3784, #4433).
TEST(ProcessActionHelpersTest, EachOtherSignalSendsItsSignalAndIsWordedForIt)
{
    TestMocks::MockProcessActions mock;
    const Platform::ProcessTarget target{.pid = 321, .startTimeTicks = 1000};
    for (const auto& [action, signal, name] : {std::tuple{ProcessAction::SignalHangup, Platform::ProcessSignal::Hangup, "SIGHUP"},
                                               std::tuple{ProcessAction::SignalInterrupt, Platform::ProcessSignal::Interrupt, "SIGINT"},
                                               std::tuple{ProcessAction::SignalQuit, Platform::ProcessSignal::Quit, "SIGQUIT"},
                                               std::tuple{ProcessAction::SignalUser1, Platform::ProcessSignal::User1, "SIGUSR1"},
                                               std::tuple{ProcessAction::SignalUser2, Platform::ProcessSignal::User2, "SIGUSR2"}})
    {
        EXPECT_TRUE(dispatchProcessAction(mock, action, target).success) << name;
        EXPECT_EQ(mock.lastSignal(), signal) << name;
        EXPECT_STREQ(actionLabel(action), name);
        EXPECT_EQ(confirmTitle(action, "nginx", 321), std::format("Send {} to nginx (PID 321)?", name));
        EXPECT_FALSE(confirmBody(action, "nginx", 321).empty()) << name;
        EXPECT_FALSE(authorizedActionFor(action, target).has_value()) << name;
        EXPECT_FALSE(isDestructiveAction(action)) << name;
    }
    EXPECT_EQ(mock.sendSignalCount(), 5);
    EXPECT_EQ(formatActionResultMessage(ProcessAction::SignalHangup, 321, Platform::ProcessActionResult::ok()).text,
              "SIGHUP sent to PID 321");
    EXPECT_EQ(formatActionResultMessage(ProcessAction::SignalQuit, 321, Platform::ProcessActionResult::error("No such process")).text,
              "Could not send SIGQUIT to PID 321: No such process");
    EXPECT_FALSE(signalFor(ProcessAction::Kill).has_value());
}

// #3071: Efficiency mode on and off reach setEfficiencyMode(), are worded for it, and retry as
// SetEfficiencyMode; neither is destructive, and only a Windows Status of "Efficiency Mode" reads as on.
TEST(ProcessActionHelpersTest, EfficiencyModeOnAndOffSetItAndAreWordedForIt)
{
    TestMocks::MockProcessActions mock;
    const Platform::ProcessTarget target{.pid = 321, .startTimeTicks = 1000};
    for (const auto& [action, on, word] :
         {std::tuple{ProcessAction::EfficiencyModeOn, true, "on"}, std::tuple{ProcessAction::EfficiencyModeOff, false, "off"}})
    {
        EXPECT_TRUE(isEfficiencyModeAction(action));
        EXPECT_TRUE(dispatchProcessAction(mock, action, target).success) << word;
        EXPECT_EQ(mock.lastEfficiencyMode(), on);
        EXPECT_EQ(mock.lastTarget(), target);
        EXPECT_EQ(confirmTitle(action, "chrome.exe", 321), std::format("Turn {} Efficiency mode for chrome.exe (PID 321)?", word));
        EXPECT_NE(confirmBody(action, "chrome.exe", 321).find("chrome.exe (PID 321)"), std::string::npos) << word;
        EXPECT_EQ(std::string(actionProgressLabel(action)), std::format("Turning Efficiency mode {} for", word));
        EXPECT_EQ(formatActionResultMessage(action, 321, Platform::ProcessActionResult::ok()).text,
                  std::format("Efficiency mode {} for PID 321", word));
        EXPECT_EQ(formatActionResultMessage(action, 321, Platform::ProcessActionResult::error("Access denied")).text,
                  std::format("Could not turn Efficiency mode {} for PID 321: Access denied", word));
        const auto authorized = authorizedActionFor(action, target);
        ASSERT_TRUE(authorized.has_value()) << word;
        EXPECT_EQ(authorized->kind, Platform::AuthorizedAction::Kind::SetEfficiencyMode);
        EXPECT_EQ(authorized->efficiencyMode, on);
        EXPECT_EQ(authorized->target, target);
        EXPECT_FALSE(isDestructiveAction(action));
        EXPECT_FALSE(signalFor(action).has_value());
        EXPECT_STREQ(signalName(action), "");
    }
    EXPECT_EQ(mock.efficiencyModeCount(), 2);
    EXPECT_STREQ(actionLabel(ProcessAction::EfficiencyModeOn), "Turn on Efficiency mode"); // the confirm's button
    EXPECT_FALSE(isEfficiencyModeAction(ProcessAction::Kill));

    Domain::ProcessSnapshot snapshot;
    EXPECT_FALSE(isInEfficiencyMode(snapshot));
    snapshot.status = "Efficiency Mode";
    EXPECT_TRUE(isInEfficiencyMode(snapshot));
    snapshot.status = "Suspended";
    EXPECT_FALSE(isInEfficiencyMode(snapshot));
    // Still in Efficiency mode while its window has hung (#3084)
    snapshot.status = "Not responding \xC2\xB7 Efficiency Mode";
    EXPECT_TRUE(isInEfficiencyMode(snapshot));
    snapshot.status = "Not responding";
    EXPECT_FALSE(isInEfficiencyMode(snapshot));
}

// #4757: Suspend is off only for a suspended process, and Resume only for one that plainly runs.
TEST(ProcessActionHelpersTest, SuspendAndResumeAreRefusedWhereTheyWouldDoNothing)
{
    EXPECT_STREQ(stateRefusal(ProcessAction::Stop, 'T'), "Already suspended");
    EXPECT_EQ(stateRefusal(ProcessAction::Resume, 'T'), nullptr);
    for (const char running : {'R', 'S', 'I'})
    {
        EXPECT_EQ(stateRefusal(ProcessAction::Stop, running), nullptr) << running;
        EXPECT_STREQ(stateRefusal(ProcessAction::Resume, running), "Not suspended") << running;
    }
    for (const char unclear : {'D', 't', 'Z', 'X', '?'}) // a stop may be waiting, or the state can't tell
    {
        EXPECT_EQ(stateRefusal(ProcessAction::Stop, unclear), nullptr) << unclear;
        EXPECT_EQ(stateRefusal(ProcessAction::Resume, unclear), nullptr) << unclear;
    }
    for (const char state : {'R', 'T', '?'})
    {
        EXPECT_EQ(stateRefusal(ProcessAction::Terminate, state), nullptr) << state;
        EXPECT_EQ(stateRefusal(ProcessAction::Kill, state), nullptr) << state;
    }
}

// #4757: Windows' state says Suspended only when every thread is, so a partly suspended process turns neither off.
TEST(ProcessActionHelpersTest, APartlySuspendedProcessCanBeSuspendedOrResumed)
{
    Domain::ProcessSnapshot process;
    process.displayState = "Sleeping";
    EXPECT_EQ(actionStateCode(process), 'S');
    process.someThreadsSuspended = true;
    EXPECT_EQ(stateRefusal(ProcessAction::Resume, actionStateCode(process)), nullptr);
    EXPECT_EQ(stateRefusal(ProcessAction::Stop, actionStateCode(process)), nullptr);
    process.displayState = std::string(Domain::processStateName('T'));
    EXPECT_STREQ(stateRefusal(ProcessAction::Stop, actionStateCode(process)), "Already suspended");
}

// #5232: after a row Suspend, the sample the menu has may be from before it: Resume stays on until OLD_STATE_SAMPLES newer
// samples are taken in, then the state they show turns it off again.
TEST(ProcessActionHelpersTest, TheRowMenuWaitsForNewerSamplesAfterASuspendOrResume)
{
    const Platform::ProcessTarget suspended{.pid = 4242, .startTimeTicks = 1000};
    FreshStateWait wait;
    EXPECT_EQ(wait.stateCodeFor(suspended, 'S'), 'S') << "nothing done yet: the state as sampled";
    wait.start(suspended);
    for (int sample = 0; sample < OLD_STATE_SAMPLES; ++sample)
    {
        ASSERT_TRUE(wait.waitsFor(suspended)) << sample;
        EXPECT_EQ(stateRefusal(ProcessAction::Resume, wait.stateCodeFor(suspended, 'S')), nullptr) << sample;
        wait.onSample();
    }
    EXPECT_FALSE(wait.waitsFor(suspended));
    EXPECT_STREQ(stateRefusal(ProcessAction::Resume, wait.stateCodeFor(suspended, 'S')), "Not suspended")
        << "two newer samples that still show it running: it isn't suspended";
    EXPECT_EQ(wait.stateCodeFor(suspended, 'T'), 'T');
}

// #5232: the wait is for the process acted on, by PID and start time: another one with its PID reused isn't covered.
TEST(ProcessActionHelpersTest, TheRowMenuWaitIsForTheProcessActedOnOnly)
{
    const Platform::ProcessTarget suspended{.pid = 4242, .startTimeTicks = 1000};
    const Platform::ProcessTarget reused{.pid = 4242, .startTimeTicks = 2000};
    const Platform::ProcessTarget other{.pid = 99, .startTimeTicks = 1000};
    FreshStateWait wait;
    wait.start(suspended);
    EXPECT_TRUE(wait.waitsFor(suspended));
    EXPECT_FALSE(wait.waitsFor(reused));
    EXPECT_FALSE(wait.waitsFor(other));
    EXPECT_STREQ(stateRefusal(ProcessAction::Resume, wait.stateCodeFor(reused, 'S')), "Not suspended");
    EXPECT_STREQ(stateRefusal(ProcessAction::Stop, wait.stateCodeFor(other, 'T')), "Already suspended");

    // A second process acted on waits on its own count; the first one's goes on.
    wait.onSample();
    wait.start(other);
    wait.onSample();
    EXPECT_FALSE(wait.waitsFor(suspended));
    EXPECT_TRUE(wait.waitsFor(other));
    // Acting on it again waits from the start again.
    wait.start(other);
    wait.onSample();
    EXPECT_TRUE(wait.waitsFor(other));
    wait.onSample();
    EXPECT_FALSE(wait.waitsFor(other));

    wait.start(suspended);
    wait.clear();
    EXPECT_FALSE(wait.waitsFor(suspended));
}

// #4757: a row's menu keeps the copy it opened on, but the state it goes by is the newest sample's of that process.
TEST(ProcessActionHelpersTest, AnOpenMenuGoesByTheNewestSamplesState)
{
    Domain::ProcessSnapshot shown;
    shown.uniqueKey = 7;
    shown.displayState = "Running";
    Domain::ProcessSnapshot other = shown;
    other.uniqueKey = 8;
    Domain::ProcessSnapshot now = shown;
    now.displayState = std::string(Domain::processStateName('T'));
    EXPECT_EQ(latestActionStateCode(shown, std::vector{other, now}), 'T');
    EXPECT_EQ(latestActionStateCode(shown, std::vector{other}), 'R') << "exited: what the menu shows";
}

TEST(ProcessActionHelpersTest, OnlyResumeNeedsNoConfirm)
{
    EXPECT_FALSE(confirmsFirst(ProcessAction::Resume));
    for (const auto action : {ProcessAction::Terminate, ProcessAction::Kill, ProcessAction::Stop})
    {
        EXPECT_TRUE(confirmsFirst(action)) << actionLabel(action);
    }
}

TEST(ProcessActionHelpersTest, ResumeCallsResumeWithPid)
{
    TestMocks::MockProcessActions mock;
    const auto result = dispatchProcessAction(mock, ProcessAction::Resume, {.pid = 99, .startTimeTicks = 1000});

    EXPECT_EQ(mock.resumeCount(), 1);
    EXPECT_EQ(mock.lastResumePid(), 99);
    EXPECT_TRUE(result.success);
}

TEST(ProcessActionHelpersTest, NoneCallsNothingAndReturnsError)
{
    TestMocks::MockProcessActions mock;
    const auto result = dispatchProcessAction(mock, ProcessAction::None, {.pid = 1, .startTimeTicks = 1000});

    EXPECT_EQ(mock.terminateCount(), 0);
    EXPECT_EQ(mock.killCount(), 0);
    EXPECT_EQ(mock.stopCount(), 0);
    EXPECT_EQ(mock.resumeCount(), 0);
    EXPECT_FALSE(result.success);
    EXPECT_EQ(result.errorMessage, "No action selected");
}

TEST(ProcessActionHelpersTest, PropagatesMockFailureResult)
{
    TestMocks::MockProcessActions mock;
    mock.setKillResult(Platform::ProcessActionResult::error("Access is denied."));

    const auto result = dispatchProcessAction(mock, ProcessAction::Kill, {.pid = 5, .startTimeTicks = 1000});

    EXPECT_FALSE(result.success);
    EXPECT_EQ(result.errorMessage, "Access is denied.");
}

TEST(ProcessActionHelpersTest, ActionVerbsAreLowercase)
{
    EXPECT_STREQ(actionVerb(ProcessAction::Terminate), "terminate");
    EXPECT_STREQ(actionVerb(ProcessAction::Kill), "kill");
    EXPECT_STREQ(actionVerb(ProcessAction::Stop), "suspend"); // The Suspend button's word, not "stop" (#1203)
    EXPECT_STREQ(actionVerb(ProcessAction::Resume), "resume");
    EXPECT_STREQ(actionVerb(ProcessAction::None), "");
}

TEST(ProcessActionHelpersTest, ActionLabelsMatchTheButtons)
{
    EXPECT_STREQ(actionLabel(ProcessAction::Terminate), "Terminate");
    EXPECT_STREQ(actionLabel(ProcessAction::Kill), "Kill");
    EXPECT_STREQ(actionLabel(ProcessAction::Stop), "Suspend");
    EXPECT_STREQ(actionLabel(ProcessAction::Resume), "Resume");
    EXPECT_STREQ(actionLabel(ProcessAction::None), "");
}

TEST(ProcessActionHelpersTest, ConfirmTitleNamesTheActionAndTheProcess)
{
    EXPECT_EQ(confirmTitle(ProcessAction::Kill, "firefox", 1234), "Kill firefox (PID 1234)?");
    EXPECT_EQ(confirmTitle(ProcessAction::Stop, "make", 7), "Suspend make (PID 7)?");
}

// #4793: an unprivileged Linux session can lower a priority but not raise it again, so Efficiency mode is one-way there:
// its confirms say what turning it off needs, and never promise a restore the kernel refuses. Windows restores a priority
// class freely, and a session with CAP_SYS_NICE reads as before.
TEST(ProcessActionHelpersTest, EfficiencyModesConfirmSaysWhenItCantBeTurnedOffAgain)
{
    const std::string restores = confirmBody(ProcessAction::EfficiencyModeOn, "make", 7);
    const std::string oneWay = confirmBody(ProcessAction::EfficiencyModeOn, "make", 7, false);
    const std::string offRestores = confirmBody(ProcessAction::EfficiencyModeOff, "make", 7);
    const std::string offNeeds = confirmBody(ProcessAction::EfficiencyModeOff, "make", 7, false);
    const std::string batchOn = ProcessBatch::confirmSummary(ProcessAction::EfficiencyModeOn, 3, false);
    const std::string batchOff = ProcessBatch::confirmSummary(ProcessAction::EfficiencyModeOff, 3, false);
#ifdef _WIN32
    EXPECT_EQ(oneWay, restores);
    EXPECT_EQ(offNeeds, offRestores);
    EXPECT_EQ(batchOn, ProcessBatch::confirmSummary(ProcessAction::EfficiencyModeOn, 3));
    EXPECT_EQ(batchOff, ProcessBatch::confirmSummary(ProcessAction::EfficiencyModeOff, 3));
#else
    EXPECT_TRUE(restores.ends_with(EFFICIENCY_MODE_RESTORES_TEXT)) << restores;
    EXPECT_TRUE(oneWay.ends_with(EFFICIENCY_MODE_ONE_WAY_TEXT)) << oneWay;
    EXPECT_FALSE(oneWay.contains("restores")) << oneWay;
    EXPECT_TRUE(oneWay.contains("nice 19")) << "still says what it does";
    EXPECT_TRUE(offRestores.contains("its priority will be restored")) << offRestores;
    EXPECT_FALSE(offNeeds.contains("will be restored")) << offNeeds;
    EXPECT_TRUE(offNeeds.ends_with(EFFICIENCY_MODE_OFF_NEEDS_TEXT)) << offNeeds;
    EXPECT_TRUE(batchOn.ends_with(EFFICIENCY_MODE_ONE_WAY_TEXT)) << batchOn;
    EXPECT_TRUE(batchOff.ends_with(EFFICIENCY_MODE_OFF_NEEDS_TEXT)) << batchOff;
    EXPECT_FALSE(ProcessBatch::confirmSummary(ProcessAction::EfficiencyModeOn, 3).contains("Administrator"));
#endif
    // Every other action reads the same whatever the session may do.
    for (const auto action : {ProcessAction::Terminate, ProcessAction::Kill, ProcessAction::Stop, ProcessAction::Resume})
    {
        EXPECT_EQ(confirmBody(action, "make", 7, false), confirmBody(action, "make", 7));
    }
}

// The session's right to raise a priority again (#4793): Linux's CAP_SYS_NICE, which canSetRealtimeSchedPolicy reads.
TEST(ProcessActionHelpersTest, OnlyASessionWithSysNiceCanRaiseAPriorityAgainOnLinux)
{
    Platform::ProcessActionCapabilities capabilities;
#ifdef _WIN32
    EXPECT_TRUE(sessionCanRaisePriority(capabilities));
#else
    EXPECT_FALSE(sessionCanRaisePriority(capabilities));
    capabilities.canSetRealtimeSchedPolicy = true;
    EXPECT_TRUE(sessionCanRaisePriority(capabilities));
#endif
}

TEST(ProcessActionHelpersTest, ConfirmBodyStatesTheOutcome)
{
    EXPECT_EQ(confirmBody(ProcessAction::Kill, "firefox", 1234), "firefox (PID 1234) will end immediately, without saving its work.");
    for (const auto action : {ProcessAction::Terminate, ProcessAction::Kill, ProcessAction::Stop, ProcessAction::Resume})
    {
        const auto body = confirmBody(action, "proc", 42);
        EXPECT_TRUE(body.contains("proc (PID 42)")) << body;
        EXPECT_FALSE(body.contains("Are you sure")) << body;
    }
}

// #4755: Windows asks a process to exit through its windows, so Terminate's confirmation says, before it is sent,
// that one with no window can't be asked and Kill ends it; Linux sends SIGTERM, which needs no window.
TEST(ProcessActionHelpersTest, TerminatesConfirmationSaysAWindowlessProcessNeedsKillOnWindows)
{
    const std::string body = confirmBody(ProcessAction::Terminate, "worker.exe", 77);
    EXPECT_TRUE(body.starts_with("worker.exe (PID 77) will be asked to exit. It can save its work first, or refuse.")) << body;
#ifdef _WIN32
    EXPECT_TRUE(body.contains("no window can't be asked: use Kill to end it.")) << body;
    EXPECT_TRUE(ProcessBatch::confirmSummary(ProcessAction::Terminate, 3).contains("no window can't be asked: use Kill to end it."));
#else
    EXPECT_FALSE(body.contains("window")) << body;
    EXPECT_FALSE(ProcessBatch::confirmSummary(ProcessAction::Terminate, 3).contains("window"));
#endif
}

// The outcome is a flag, not a word to search for: neither a success whose text happens to
// contain "Error"/"Failed" nor a failure without those words may be coloured wrongly (#1203).
TEST(ProcessActionHelpersTest, FormatSuccessMessage)
{
    const auto result = Platform::ProcessActionResult::ok();
    const auto terminate = formatActionResultMessage(ProcessAction::Terminate, 123, result);
    EXPECT_TRUE(terminate.ok);
    EXPECT_EQ(terminate.text, "Terminate sent to PID 123");
    const auto suspend = formatActionResultMessage(ProcessAction::Stop, 456, result);
    EXPECT_TRUE(suspend.ok);
    EXPECT_EQ(suspend.text, "Suspend sent to PID 456");
}

TEST(ProcessActionHelpersTest, FormatErrorMessage)
{
    const auto result = Platform::ProcessActionResult::error("Process not found");
    const auto message = formatActionResultMessage(ProcessAction::Kill, 789, result);
    EXPECT_FALSE(message.ok);
    EXPECT_EQ(message.text, "Could not kill PID 789: Process not found");
}

TEST(ProcessActionHelpersTest, FailureIsFlaggedWhateverItsWording)
{
    const auto message = formatActionResultMessage(ProcessAction::Kill, 5, Platform::ProcessActionResult::error("Access is denied."));
    EXPECT_FALSE(message.ok);
    EXPECT_FALSE(message.text.contains("Error"));
    EXPECT_FALSE(message.empty());

    const ActionResultMessage none{};
    EXPECT_TRUE(none.empty());
}

TEST(ProcessActionHelpersTest, DispatchThenFormatEndToEnd)
{
    // Exercises the two-call sequence ProcessActionsView and ProcessesPanel run (dispatch, then
    // format), end to end against a mock, without needing to link ProcessDetailsPanel.cpp itself.
    TestMocks::MockProcessActions mock;
    mock.setStopResult(Platform::ProcessActionResult::error("Operation not permitted"));

    const auto result = dispatchProcessAction(mock, ProcessAction::Stop, {.pid = 321, .startTimeTicks = 1000});
    const auto message = formatActionResultMessage(ProcessAction::Stop, 321, result);

    EXPECT_EQ(mock.lastStopPid(), 321);
    EXPECT_FALSE(message.ok);
    EXPECT_EQ(message.text, "Could not suspend PID 321: Operation not permitted");
}

// Only the actions that end the process get the danger style (#1273).
TEST(ProcessActionHelpersTest, OnlyTerminateAndKillAreDestructive)
{
    EXPECT_TRUE(isDestructiveAction(ProcessAction::Terminate));
    EXPECT_TRUE(isDestructiveAction(ProcessAction::Kill));
    EXPECT_FALSE(isDestructiveAction(ProcessAction::Stop));
    EXPECT_FALSE(isDestructiveAction(ProcessAction::Resume));
    EXPECT_FALSE(isDestructiveAction(ProcessAction::None));
}

// #3063: each signal's verb, as the failure line says it.
TEST(ProcessActionHelpersTest, EachSignalsVerbSaysWhichSignalWasSent)
{
    EXPECT_STREQ(actionVerb(ProcessAction::SignalHangup), "send SIGHUP to");
    EXPECT_STREQ(actionVerb(ProcessAction::SignalInterrupt), "send SIGINT to");
    EXPECT_STREQ(actionVerb(ProcessAction::SignalQuit), "send SIGQUIT to");
    EXPECT_STREQ(actionVerb(ProcessAction::SignalUser1), "send SIGUSR1 to");
    EXPECT_STREQ(actionVerb(ProcessAction::SignalUser2), "send SIGUSR2 to");
    EXPECT_EQ(formatActionResultMessage(ProcessAction::SignalUser1, 9, Platform::ProcessActionResult::error("No such process")).text,
              "Could not send SIGUSR1 to PID 9: No such process");
}

// #2305: the result line while each action runs.
TEST(ProcessActionHelpersTest, EachActionHasItsOwnProgressLabel)
{
    EXPECT_STREQ(actionProgressLabel(ProcessAction::Terminate), "Terminating");
    EXPECT_STREQ(actionProgressLabel(ProcessAction::Kill), "Killing");
    EXPECT_STREQ(actionProgressLabel(ProcessAction::Stop), "Suspending");
    EXPECT_STREQ(actionProgressLabel(ProcessAction::Resume), "Resuming");
    EXPECT_STREQ(actionProgressLabel(ProcessAction::SignalHangup), "Sending SIGHUP to");
    EXPECT_STREQ(actionProgressLabel(ProcessAction::SignalInterrupt), "Sending SIGINT to");
    EXPECT_STREQ(actionProgressLabel(ProcessAction::SignalQuit), "Sending SIGQUIT to");
    EXPECT_STREQ(actionProgressLabel(ProcessAction::SignalUser1), "Sending SIGUSR1 to");
    EXPECT_STREQ(actionProgressLabel(ProcessAction::SignalUser2), "Sending SIGUSR2 to");
    EXPECT_STREQ(actionProgressLabel(ProcessAction::EfficiencyModeOn), "Turning Efficiency mode on for");
    EXPECT_STREQ(actionProgressLabel(ProcessAction::EfficiencyModeOff), "Turning Efficiency mode off for");
    EXPECT_STREQ(actionProgressLabel(ProcessAction::None), "Acting on");
}

// #3429: Set Realtime priority sets Realtime's nice through setPriority(), warns that it can make the desktop
// unresponsive, confirms in the danger fill, says Windows' quiet High as the platform words it, and retries
// through the helper as a priority change.
TEST(ProcessActionHelpersTest, SetRealtimePriorityWarnsSetsRealtimesNiceAndRetriesAsAPriorityChange)
{
    TestMocks::MockProcessActions mock;
    const Platform::ProcessTarget target{.pid = 321, .startTimeTicks = 1000};
    constexpr ProcessAction ACTION = ProcessAction::SetRealtimePriority;

    EXPECT_TRUE(dispatchProcessAction(mock, ACTION, target).success);
    EXPECT_EQ(mock.setPriorityCount(), 1);
    EXPECT_EQ(mock.lastSetPriorityNice(), Domain::Priority::classNice(Domain::Priority::PriorityClass::Realtime));
    EXPECT_EQ(REALTIME_PRIORITY_NICE, Domain::Priority::MIN_NICE);
    EXPECT_EQ(mock.lastTarget(), target);

    EXPECT_EQ(confirmTitle(ACTION, "game.exe", 321), "Set Realtime priority for game.exe (PID 321)?");
    const std::string body = confirmBody(ACTION, "game.exe", 321);
    EXPECT_TRUE(body.starts_with("game.exe (PID 321) will run at the Realtime priority class")) << body;
    EXPECT_TRUE(body.contains("can make the desktop unresponsive")) << body;
    EXPECT_TRUE(body.contains("Without administrator rights, Windows sets High instead")) << body;
    EXPECT_STREQ(actionLabel(ACTION), "Set Realtime priority"); // the confirm's button
    EXPECT_STREQ(actionProgressLabel(ACTION), "Setting Realtime priority for");
    EXPECT_FALSE(isDestructiveAction(ACTION)) << "it doesn't end the process";
    EXPECT_TRUE(confirmsInDanger(ACTION)) << "but its confirm is in the danger fill";
    EXPECT_FALSE(confirmsInDanger(ProcessAction::Stop));
    EXPECT_TRUE(confirmsInDanger(ProcessAction::Kill));
    EXPECT_FALSE(signalFor(ACTION).has_value());

    EXPECT_EQ(formatActionResultMessage(ACTION, 321, Platform::ProcessActionResult::ok()).text, "Priority of PID 321 set to Realtime");
    EXPECT_EQ(formatActionResultMessage(ACTION, 321, Platform::ProcessActionResult::ok("not read back")).text,
              "Priority of PID 321 set to Realtime (not read back)");
    const ActionResultMessage high = formatActionResultMessage(
        ACTION, 321, Platform::ProcessActionResult::denied("Windows set High: Realtime needs administrator rights."));
    EXPECT_FALSE(high.ok);
    EXPECT_EQ(high.text, "Could not set Realtime priority for PID 321: Windows set High: Realtime needs administrator rights.");

    const std::optional<Platform::AuthorizedAction> authorized = authorizedActionFor(ACTION, target);
    ASSERT_TRUE(authorized.has_value());
    const Platform::AuthorizedAction retry = authorized.value_or(Platform::AuthorizedAction{});
    EXPECT_EQ(retry.kind, Platform::AuthorizedAction::Kind::SetPriority);
    EXPECT_EQ(retry.nice, Domain::Priority::MIN_NICE);
    EXPECT_EQ(retry.target, target);
}

// The actions that aren't signals have no signal, and None has nothing to retry or confirm.
TEST(ProcessActionHelpersTest, TheOtherActionsHaveNoSignalAndNoneHasNoRetryOrBody)
{
    for (const ProcessAction action : {ProcessAction::None,
                                       ProcessAction::Terminate,
                                       ProcessAction::Kill,
                                       ProcessAction::Stop,
                                       ProcessAction::Resume,
                                       ProcessAction::EfficiencyModeOn,
                                       ProcessAction::EfficiencyModeOff})
    {
        EXPECT_FALSE(signalFor(action).has_value()) << actionLabel(action);
        EXPECT_STREQ(signalName(action), "") << actionLabel(action);
    }
    EXPECT_FALSE(authorizedActionFor(ProcessAction::None, {.pid = 1, .startTimeTicks = 1000}).has_value());
    EXPECT_TRUE(confirmBody(ProcessAction::None, "proc", 42).empty());
}

} // namespace
} // namespace App::Detail
