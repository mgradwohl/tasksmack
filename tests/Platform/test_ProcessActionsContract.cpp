/// @file test_ProcessActionsContract.cpp
/// @brief Cross-platform contract tests for Platform::IProcessActions via Platform::makeProcessActions()

#include "Platform/CpuAffinity.h"
#include "Platform/Factory.h"
#include "Platform/IProcessActions.h"
#include "Platform/IProcessProbe.h"
#include "Platform/IoPriorityTypes.h"
#include "Platform/ProcessTypes.h"
#include "Platform/SchedPolicy.h"
#include "Platform/WaitChain.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <expected>
#include <limits>
#include <stop_token>
#include <string>
#include <string_view>

#ifdef _WIN32
// clang-format off
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
// clang-format on
#else
#include <unistd.h>
#endif

namespace Platform
{
namespace
{

[[nodiscard]] std::int32_t ownPid()
{
#ifdef _WIN32
    return static_cast<std::int32_t>(GetCurrentProcessId());
#else
    return static_cast<std::int32_t>(getpid());
#endif
}

/// This test process as the platform's own probe reports it: the start time the UI would pass.
/// A default ProcessCounters (pid 0) if the probe did not list it.
[[nodiscard]] ProcessCounters ownCountersFromProbe()
{
    const auto probe = makeProcessProbe();
    if (!probe)
    {
        return {};
    }
    const auto counters = probe->enumerate();
    const auto it = std::ranges::find(counters, ownPid(), &ProcessCounters::pid);
    return (it != counters.end()) ? *it : ProcessCounters{};
}

TEST(ProcessActionsContractTest, FactoryConstructs)
{
    const auto actions = makeProcessActions();
    ASSERT_NE(actions, nullptr);
}

TEST(ProcessActionsContractTest, DumpsFromSnapshotOnlyWhereThePlatformTakesOne)
{
    // How long a dump pauses the process, which the confirm and result say (#2241): Windows takes a
    // snapshot first (PssCaptureSnapshot, #2001); Linux's gcore stops it for the whole write.
    const auto actions = makeProcessActions();
    ASSERT_NE(actions, nullptr);
#ifdef _WIN32
    EXPECT_TRUE(actions->actionCapabilities().dumpsFromSnapshot);
#else
    EXPECT_FALSE(actions->actionCapabilities().dumpsFromSnapshot);
#endif
}

TEST(ProcessActionsContractTest, NonExistentPidFailsGracefully)
{
    const auto actions = makeProcessActions();
    ASSERT_NE(actions, nullptr);

    const auto caps = actions->actionCapabilities();
    const ProcessTarget nonExistent{.pid = std::numeric_limits<int32_t>::max(), .startTimeTicks = 1};

    if (caps.canTerminate)
    {
        const auto result = actions->terminate(nonExistent);
        EXPECT_FALSE(result.success);
        EXPECT_GT(result.errorMessage.size(), 0ULL);
    }

    if (caps.canKill)
    {
        const auto result = actions->kill(nonExistent);
        EXPECT_FALSE(result.success);
        EXPECT_GT(result.errorMessage.size(), 0ULL);
    }

    if (caps.canStop)
    {
        const auto result = actions->stop(nonExistent);
        EXPECT_FALSE(result.success);
        EXPECT_GT(result.errorMessage.size(), 0ULL);
    }

    if (caps.canContinue)
    {
        const auto result = actions->resume(nonExistent);
        EXPECT_FALSE(result.success);
        EXPECT_GT(result.errorMessage.size(), 0ULL);
    }

    if (caps.canSetPriority)
    {
        const auto result = actions->setPriority(nonExistent, 0);
        EXPECT_FALSE(result.success);
        EXPECT_GT(result.errorMessage.size(), 0ULL);
    }
}

// =============================================================================
// Identity (#973): an action reaches a process only if it is the one the target names. These act
// on this test process with its current priority, and restore it where that may not round-trip.
// =============================================================================

TEST(ProcessActionsContractTest, ActsWhenTheStartTimeMatchesTheProbes)
{
    // The real probe's start time must be accepted by the real actions. If the two ever read the
    // start time from different sources or in different units, every action from the UI would be
    // refused, and this is the test that would say so.
    const auto actions = makeProcessActions();
    ASSERT_NE(actions, nullptr);
    ASSERT_TRUE(actions->actionCapabilities().canSetPriority);
    const auto own = ownCountersFromProbe();
    ASSERT_NE(own.pid, 0);
    ASSERT_NE(own.startTimeTicks, 0ULL);

#ifdef _WIN32
    // own.nice round-trips to the same class for Normal and the other ordinary classes, but not
    // for Realtime (probe -20, set as High) or before the probe has filled nice in (0, Normal);
    // restore the class exactly so a runner started at either keeps it.
    const DWORD originalClass = GetPriorityClass(GetCurrentProcess());
#endif

    const auto result = actions->setPriority({.pid = own.pid, .startTimeTicks = own.startTimeTicks}, own.nice);

#ifdef _WIN32
    if (originalClass != 0)
    {
        SetPriorityClass(GetCurrentProcess(), originalClass);
    }
#endif
    EXPECT_TRUE(result.success) << result.errorMessage;
}

TEST(ProcessActionsContractTest, RefusesWhenThePidBelongsToADifferentProcess)
{
    // A start time one tick off stands in for a reused PID: same number, different process.
    const auto actions = makeProcessActions();
    ASSERT_NE(actions, nullptr);
    const auto own = ownCountersFromProbe();
    ASSERT_NE(own.pid, 0);
    const ProcessTarget reused{.pid = own.pid, .startTimeTicks = own.startTimeTicks + 1};

    const auto priority = actions->setPriority(reused, own.nice);
    EXPECT_FALSE(priority.success);
    EXPECT_NE(priority.errorMessage.find("different process"), std::string::npos) << priority.errorMessage;

    if (actions->actionCapabilities().canContinue)
    {
        const auto resume = actions->resume(reused);
        EXPECT_FALSE(resume.success);
        EXPECT_NE(resume.errorMessage.find("different process"), std::string::npos) << resume.errorMessage;
    }

    if (actions->actionCapabilities().canSetAffinity && !own.cpuAffinity.empty())
    {
        // Its own affinity, so even a wrongly accepted call would change nothing (#1881).
        const auto affinity = actions->setAffinity(reused, own.cpuAffinity);
        EXPECT_FALSE(affinity.success);
        EXPECT_NE(affinity.errorMessage.find("different process"), std::string::npos) << affinity.errorMessage;
    }

    if (actions->actionCapabilities().canSetSchedPolicy && own.schedPolicy == Platform::SchedPolicy::Normal)
    {
        // Its own policy, so even a wrongly accepted call would change nothing (#3086).
        const auto policy = actions->setSchedPolicy(reused, Platform::SchedPolicy::Normal, 0, Platform::RealtimeThreads::Keep);
        EXPECT_FALSE(policy.success);
        EXPECT_NE(policy.errorMessage.find("different process"), std::string::npos) << policy.errorMessage;
    }
}

TEST(ProcessActionsContractTest, RefusesWhenTheStartTimeIsUnknown)
{
    const auto actions = makeProcessActions();
    ASSERT_NE(actions, nullptr);
    const ProcessTarget unknown{.pid = ownPid(), .startTimeTicks = 0};

    const auto priority = actions->setPriority(unknown, 0);
    EXPECT_FALSE(priority.success);
    EXPECT_NE(priority.errorMessage.find("Cannot confirm"), std::string::npos) << priority.errorMessage;

    if (actions->actionCapabilities().canContinue)
    {
        const auto resume = actions->resume(unknown);
        EXPECT_FALSE(resume.success);
        EXPECT_NE(resume.errorMessage.find("Cannot confirm"), std::string::npos) << resume.errorMessage;
    }
}

TEST(ProcessActionsContractTest, ResumeReachesTheProcessWhenTheStartTimeMatches)
{
    // SIGCONT to a running process is a no-op, so this exercises the whole signal path (pidfd,
    // identity check, send) on this process without disturbing it.
    const auto actions = makeProcessActions();
    ASSERT_NE(actions, nullptr);
    if (!actions->actionCapabilities().canContinue)
    {
        GTEST_SKIP() << "Resume is not supported on this platform";
    }
    const auto own = ownCountersFromProbe();
    ASSERT_NE(own.pid, 0);

    const auto result = actions->resume({.pid = own.pid, .startTimeTicks = own.startTimeTicks});

    EXPECT_TRUE(result.success) << result.errorMessage;
}

/// Only what IProcessActions requires: every other action is left to the interface's defaults.
class BareProcessActions final : public IProcessActions
{
  public:
    [[nodiscard]] ProcessActionCapabilities actionCapabilities() const override
    {
        return {};
    }
    [[nodiscard]] ProcessActionResult terminate(const ProcessTarget& /*target*/) override
    {
        return ProcessActionResult::error("bare");
    }
    [[nodiscard]] ProcessActionResult kill(const ProcessTarget& /*target*/) override
    {
        return ProcessActionResult::error("bare");
    }
    [[nodiscard]] ProcessActionResult stop(const ProcessTarget& /*target*/) override
    {
        return ProcessActionResult::error("bare");
    }
    [[nodiscard]] ProcessActionResult resume(const ProcessTarget& /*target*/) override
    {
        return ProcessActionResult::error("bare");
    }
    [[nodiscard]] ProcessActionResult setPriority(const ProcessTarget& /*target*/, int32_t /*nice*/) override
    {
        return ProcessActionResult::error("bare");
    }
    [[nodiscard]] ProcessActionResult
    setIoPriority(const ProcessTarget& /*target*/, IoPriorityClass /*ioClass*/, int32_t /*level*/) override
    {
        return ProcessActionResult::error("bare");
    }
    [[nodiscard]] IoPriorityReadResult getIoPriority(const ProcessTarget& /*target*/) override
    {
        return std::unexpected(std::string("bare"));
    }
};

/// A refusal: not done, not cancelled, not something an administrator could do, and saying why.
void expectRefused(const ProcessActionResult& result, std::string_view what)
{
    EXPECT_FALSE(result.success) << what;
    EXPECT_FALSE(result.permissionDenied) << what << ": acting as an administrator wouldn't help";
    EXPECT_FALSE(result.cancelled) << what;
    EXPECT_TRUE(result.errorMessage.contains("available")) << what << ": " << result.errorMessage;
}

// What a platform doesn't implement, IProcessActions refuses as unsupported, matching the capability defaults that
// keep the menus from offering it: nothing is acted on, and nothing is remembered.
TEST(ProcessActionsContractTest, ThePlatformDefaultsRefuseWhatAPlatformDoesntImplement)
{
    BareProcessActions actions;
    const ProcessTarget target{.pid = 4242, .startTimeTicks = 7};
    const std::stop_source stop;

    expectRefused(actions.launchSyscallTrace(target), "syscall trace");
    expectRefused(actions.openFileLocation(target), "open file location");
    expectRefused(actions.runProgram({}), "run program");
    expectRefused(actions.setAffinity(target, CpuAffinity{}), "affinity");
    expectRefused(actions.setSchedPolicy(target, SchedPolicy::Batch, 0, RealtimeThreads::Keep), "scheduling policy");
    expectRefused(actions.sendSignal(target, ProcessSignal::Hangup), "signal");
    expectRefused(actions.setEfficiencyMode(target, true), "efficiency mode");
    expectRefused(actions.closeConnection(target, 99), "close connection");
    expectRefused(actions.closeTcpConnection(target, {}), "close TCP connection");
    expectRefused(actions.actOnThread(target, 1, 2, ThreadAction::Suspend), "thread action");
    expectRefused(actions.runAuthorized({}, stop.get_token()), "run as administrator");

    const auto hash = actions.imageSha256(target, stop.get_token());
    ASSERT_FALSE(hash.has_value());
    EXPECT_TRUE(hash.error().contains("isn't available")) << hash.error();

    const ProcessDumpResult dump = actions.createDump(target, "dumps", stop.get_token());
    ASSERT_FALSE(dump.has_value());
    EXPECT_EQ(dump.error(), DUMP_UNSUPPORTED_MESSAGE);
    const DumpSpace space = actions.dumpSpace(target, "dumps");
    EXPECT_FALSE(space.freeBytes.has_value()) << "nothing read";
    EXPECT_EQ(actions.dumpFolderAccess("dumps").access, DumpFolderAccess::NotChecked);
    const FolderChoice folder = actions.chooseDumpFolder("dumps", nullptr);
    ASSERT_FALSE(folder.has_value());
    EXPECT_EQ(folder.error(), FOLDER_CHOICE_UNSUPPORTED_MESSAGE);

    const WaitChainReadResult chains = actions.readWaitChains(target, stop.get_token());
    EXPECT_EQ(chains.status, WaitChainReadStatus::Unsupported);
    EXPECT_EQ(chains.detail, WAIT_CHAIN_UNSUPPORTED_MESSAGE);
    EXPECT_TRUE(chains.threads.empty());

    actions.rememberEfficiencyPriorityClass(target, 0x20);
    actions.setEfficiencyPriorityClassToRestore(target, 0x20);
    EXPECT_FALSE(actions.efficiencyPriorityClassToRestore(target).has_value()) << "nothing is remembered";
    actions.forgetEfficiencyPriorityClass(target);
    EXPECT_FALSE(actions.efficiencyNiceToRestore(target).has_value());

    const CpuAffinityLayout layout = actions.affinityLayout();
    EXPECT_TRUE(layout.groupSizes.empty());
    EXPECT_TRUE(layout.online.empty());
    EXPECT_TRUE(layout.efficiencyClassByCpu.empty());
}

} // namespace
} // namespace Platform
