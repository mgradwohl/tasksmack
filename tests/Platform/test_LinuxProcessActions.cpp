/// @file test_LinuxProcessActions.cpp
/// @brief Integration tests for Platform::LinuxProcessActions and its process-control half, LinuxProcessControl
///
/// These tests verify the capabilities reporting and error handling
/// of process actions. We avoid actually terminating processes to keep
/// tests safe and non-destructive.

#include "Domain/AllocationFailureHook.h"
#include "Platform/CommandWords.h"
#include "Platform/CpuAffinity.h"
#include "Platform/Factory.h"
#include "Platform/IProcessActions.h"
#include "Platform/Linux/FileManagerReveal.h"
#include "Platform/Linux/IoPriority.h"
#include "Platform/Linux/LinuxCoreDump.h"
#include "Platform/Linux/LinuxEfficiencyMode.h"
#include "Platform/Linux/LinuxProcessActions.h"
#include "Platform/Linux/LinuxProcessActionsDetail.h"
#include "Platform/Linux/LinuxProcessControl.h"
#include "Platform/Linux/PosixGuards.h"
#include "Platform/Linux/PosixSpawn.h"
#include "Platform/Linux/ProcParsing.h"
#include "Platform/Linux/ProcPrivileges.h"
#include "Platform/Linux/SessionUser.h"
#include "Platform/Linux/SyscallTrace.h"
#include "Platform/Sha256.h"
#include "ScopedTempDir.h"
#include "Support/ScopedEnv.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <clocale>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <expected>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <future>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <sstream>
#include <stop_token>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#include <fcntl.h>
#include <netinet/in.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h> // NOLINT(modernize-deprecated-headers) - POSIX signal.h provides kill(), csignal does not
#include <sys/poll.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#ifdef TASKSMACK_HAS_SDBUS
#include "FakeSystemBus.h"

#include <systemd/sd-bus.h>
#endif

namespace Platform
{
namespace
{

/// A PID no process can have: above PID_MAX_LIMIT (4194304, the most kernel.pid_max allows), so the
/// "non-existent process" tests reach the no-such-process path and can never signal a real process --
/// a PID like 99999 is often in use on a machine that has been up a while (#2132).
constexpr std::int32_t IMPOSSIBLE_PID = std::numeric_limits<std::int32_t>::max();

/// This test process as an action target, with the start time read the same way the probe reads it.
[[nodiscard]] ProcessTarget ownTarget()
{
    std::ifstream stat("/proc/self/stat");
    const std::string line((std::istreambuf_iterator<char>(stat)), std::istreambuf_iterator<char>());
    return {.pid = static_cast<std::int32_t>(getpid()), .startTimeTicks = ProcParsing::parseStatStartTime(line).value_or(0)};
}

/// A forked child that sleeps until signalled, killed and reaped on scope exit if still running.
class SleepingChild
{
  public:
    /// `extraThreads` threads besides the main one, all sleeping. With extra threads, the
    /// constructor returns once every one of them is running (threadsReady()), so a test sees a
    /// fixed thread set rather than racing their start (#1307).
    explicit SleepingChild(int extraThreads = 0)
    {
        std::array<int, 2> ready{-1, -1};
        if (extraThreads > 0 && pipe(ready.data()) != 0)
        {
            return; // started() is false
        }
        m_Pid = fork();
        if (m_Pid == 0)
        {
            // The child's main thread never returns, so its locals outlive every worker.
            int readyFd = ready[1];
            for (int i = 0; i < extraThreads; ++i)
            {
                // NOLINTNEXTLINE(misc-include-cleaner) - pthread_t is provided by <pthread.h>
                pthread_t thread{};
                pthread_create(
                    &thread,
                    nullptr,
                    [](void* arg) -> void*
                    {
                        const char started = 1;
                        [[maybe_unused]] const auto written = write(*static_cast<const int*>(arg), &started, 1);
                        for (;;)
                        {
                            pause();
                        }
                    },
                    &readyFd);
            }
            for (;;)
            {
                pause();
            }
        }
        if (extraThreads > 0)
        {
            close(ready[1]);
            m_ThreadsReady = (m_Pid > 0) && readStartedThreads(ready[0], extraThreads);
            close(ready[0]);
        }
    }
    SleepingChild(const SleepingChild&) = delete;
    SleepingChild& operator=(const SleepingChild&) = delete;
    SleepingChild(SleepingChild&&) = delete;
    SleepingChild& operator=(SleepingChild&&) = delete;
    ~SleepingChild()
    {
        if (m_Pid > 0 && !m_Reaped)
        {
            ::kill(m_Pid, SIGKILL);
            waitpid(m_Pid, nullptr, 0);
        }
    }

    [[nodiscard]] bool started() const
    {
        return m_Pid > 0;
    }
    /// Whether every extra thread asked for is running (always false without extra threads).
    [[nodiscard]] bool threadsReady() const
    {
        return m_ThreadsReady;
    }
    [[nodiscard]] bool alive()
    {
        // NOLINTNEXTLINE(misc-include-cleaner) - WNOHANG is provided by <sys/wait.h>
        return !reap(WNOHANG);
    }
    [[nodiscard]] bool exitsSoon()
    {
        for (int attempt = 0; attempt < 500; ++attempt)
        {
            // NOLINTNEXTLINE(misc-include-cleaner) - WNOHANG is provided by <sys/wait.h>
            if (reap(WNOHANG))
            {
                return true;
            }
            usleep(10'000);
        }
        return false;
    }
    [[nodiscard]] ProcessTarget target() const
    {
        std::ifstream stat("/proc/" + std::to_string(m_Pid) + "/stat");
        const std::string line((std::istreambuf_iterator<char>(stat)), std::istreambuf_iterator<char>());
        return {.pid = static_cast<std::int32_t>(m_Pid), .startTimeTicks = ProcParsing::parseStatStartTime(line).value_or(0)};
    }

  private:
    /// Reads one byte per started worker from `fd`, waiting at most a few seconds for each.
    static bool readStartedThreads(int fd, int expected)
    {
        constexpr int TIMEOUT_MS = 10'000;
        int received = 0;
        while (received < expected)
        {
            pollfd waitFor{.fd = fd, .events = POLLIN, .revents = 0};
            if (poll(&waitFor, 1, TIMEOUT_MS) <= 0)
            {
                return false;
            }
            std::array<char, 16> bytes{};
            const auto got = read(fd, bytes.data(), bytes.size());
            if (got <= 0)
            {
                return false; // EOF: the child died before all its workers started
            }
            received += static_cast<int>(got);
        }
        return true;
    }

    bool reap(int options)
    {
        if (!m_Reaped && waitpid(m_Pid, nullptr, options) == m_Pid)
        {
            m_Reaped = true;
        }
        return m_Reaped;
    }

    pid_t m_Pid = -1;
    bool m_Reaped = false;
    bool m_ThreadsReady = false;
};

// =============================================================================
// Construction and Capabilities
// =============================================================================

TEST(LinuxProcessActionsTest, ConstructsSuccessfully)
{
    EXPECT_NO_THROW({ const LinuxProcessActions actions; });
}

TEST(LinuxProcessActionsTest, CapabilitiesReportedCorrectly)
{
    const LinuxProcessActions actions;
    auto caps = actions.actionCapabilities();

    // Linux should support all standard process actions
    EXPECT_TRUE(caps.canTerminate);
    EXPECT_TRUE(caps.canKill);
    EXPECT_TRUE(caps.canStop);
    EXPECT_TRUE(caps.canContinue);      // resume is called canContinue in the interface
    EXPECT_TRUE(caps.canSetPriority);   // setpriority() is available on Linux
    EXPECT_TRUE(caps.canSetIoPriority); // ioprio_set() too (#803)
}

// #3069: no call acts on one thread on Linux (a stop signal stops the whole group), so the Threads section's rows
// have no menu, and a thread action, asked for anyway, is refused without anything being sent.
TEST(LinuxProcessActionsTest, ThreadActionsArentOffered)
{
    LinuxProcessActions actions;
    EXPECT_FALSE(actions.actionCapabilities().canActOnThreads);
    const ProcessActionResult result = actions.actOnThread({.pid = 1, .startTimeTicks = 1}, 1, 1, ThreadAction::End);
    EXPECT_FALSE(result.success);
    EXPECT_EQ(result.errorMessage, "Acting on one thread isn't available on this system");
    EXPECT_FALSE(result.permissionDenied);
}

// =============================================================================
// Error Handling Tests
// =============================================================================

// #1881, #1891: the Set affinity dialog's layout, read from this machine's sysfs when it opens: the online
// CPUs (at least the one this test runs on), and a class for each only where the CPU is hybrid.
TEST(LinuxProcessActionsTest, TheAffinityLayoutListsThisMachinesOnlineCpus)
{
    const LinuxProcessActions actions;
    const CpuAffinityLayout layout = actions.affinityLayout();
    if (!std::filesystem::exists("/sys/devices/system/cpu/online"))
    {
        EXPECT_TRUE(layout.online.empty());
        GTEST_SKIP() << "No /sys/devices/system/cpu/online here";
    }
    EXPECT_FALSE(layout.online.empty());
    const int cpu = ::sched_getcpu();
    ASSERT_GE(cpu, 0);
    EXPECT_TRUE(layout.online.test(static_cast<std::size_t>(cpu))) << "the CPU this test runs on is online";
    EXPECT_TRUE(layout.groupSizes.empty()) << "no processor groups on Linux";
    EXPECT_FALSE(layout.appliedAsCpuSets);
}

TEST(LinuxProcessActionsTest, TerminateNonExistentProcess)
{
    LinuxProcessActions actions;

    const int32_t nonExistentPid = IMPOSSIBLE_PID;
    const auto result = actions.terminate({.pid = nonExistentPid, .startTimeTicks = 1});

    // The no-such-process path, not the identity check: no process can hold this PID.
    EXPECT_FALSE(result.success);
    EXPECT_EQ(result.errorMessage, "Process not found - may have already exited");
}

TEST(LinuxProcessActionsTest, KillNonExistentProcess)
{
    LinuxProcessActions actions;

    const int32_t nonExistentPid = IMPOSSIBLE_PID;
    const auto result = actions.kill({.pid = nonExistentPid, .startTimeTicks = 1});

    // The no-such-process path, not the identity check: no process can hold this PID.
    EXPECT_FALSE(result.success);
    EXPECT_EQ(result.errorMessage, "Process not found - may have already exited");
}

// #3063: the other signals reach the process (SIGUSR1's default action ends a child with no handler), go
// only to the process the start time names, and are refused for init as terminate is.
TEST(LinuxProcessActionsTest, SendSignalReachesTheProcessTheStartTimeNames)
{
    LinuxProcessActions actions;
    EXPECT_TRUE(actions.actionCapabilities().canSendSignals);

    SleepingChild child;
    ASSERT_TRUE(child.started());
    ProcessTarget reused = child.target();
    ++reused.startTimeTicks; // the PID, but another process's start time
    EXPECT_FALSE(actions.sendSignal(reused, ProcessSignal::User1).success);
    EXPECT_TRUE(child.alive()) << "a reused PID never gets the signal";

    const auto sent = actions.sendSignal(child.target(), ProcessSignal::User1);
    EXPECT_TRUE(sent.success) << sent.errorMessage;
    EXPECT_TRUE(child.exitsSoon()) << "SIGUSR1 with no handler ends the process";

    const auto init = actions.sendSignal({.pid = 1, .startTimeTicks = 0}, ProcessSignal::Hangup);
    EXPECT_FALSE(init.success) << "init is refused, as for terminate";
}

// #3221: every signal the menu offers is mapped to its own number. SIGINT and SIGUSR2 end a child with no
// handler; SIGQUIT's default action dumps core, so it goes only to a reused PID, which refuses it. A value
// outside the enum is refused before anything is sent.
TEST(LinuxProcessActionsTest, EverySignalIsSentAsItsOwnNumber)
{
    LinuxProcessActions actions;
    for (const ProcessSignal signal : {ProcessSignal::Interrupt, ProcessSignal::User2})
    {
        SleepingChild child;
        ASSERT_TRUE(child.started());
        const auto sent = actions.sendSignal(child.target(), signal);
        EXPECT_TRUE(sent.success) << sent.errorMessage;
        EXPECT_TRUE(child.exitsSoon()) << "signal " << static_cast<int>(signal) << " with no handler ends the process";
    }

    SleepingChild child;
    ASSERT_TRUE(child.started());
    ProcessTarget reused = child.target();
    ++reused.startTimeTicks;
    EXPECT_FALSE(actions.sendSignal(reused, ProcessSignal::Quit).success);
    EXPECT_TRUE(child.alive()) << "a reused PID never gets the signal";

    constexpr auto NOT_A_SIGNAL = static_cast<ProcessSignal>(0xFF);
    const auto unknown = actions.sendSignal(child.target(), NOT_A_SIGNAL);
    EXPECT_FALSE(unknown.success);
    EXPECT_EQ(unknown.errorMessage, "Unknown signal");
    EXPECT_TRUE(child.alive());
}

TEST(LinuxProcessActionsTest, StopNonExistentProcess)
{
    LinuxProcessActions actions;

    const int32_t nonExistentPid = IMPOSSIBLE_PID;
    const auto result = actions.stop({.pid = nonExistentPid, .startTimeTicks = 1});

    // The no-such-process path, not the identity check: no process can hold this PID.
    EXPECT_FALSE(result.success);
    EXPECT_EQ(result.errorMessage, "Process not found - may have already exited");
}

TEST(LinuxProcessActionsTest, ResumeNonExistentProcess)
{
    LinuxProcessActions actions;

    const int32_t nonExistentPid = IMPOSSIBLE_PID;
    const auto result = actions.resume({.pid = nonExistentPid, .startTimeTicks = 1});

    // The no-such-process path, not the identity check: no process can hold this PID.
    EXPECT_FALSE(result.success);
    EXPECT_EQ(result.errorMessage, "Process not found - may have already exited");
}

TEST(LinuxProcessActionsTest, TerminateInvalidPid)
{
    LinuxProcessActions actions;

    // pid=0 is invalid (sendSignal() guards pid <= 0)
    const auto resultZero = actions.terminate({.pid = 0, .startTimeTicks = 1});
    EXPECT_FALSE(resultZero.success);
    EXPECT_GT(resultZero.errorMessage.size(), 0ULL);

    // Negative pid is also invalid
    const auto resultNeg = actions.terminate({.pid = -1, .startTimeTicks = 1});
    EXPECT_FALSE(resultNeg.success);
    EXPECT_GT(resultNeg.errorMessage.size(), 0ULL);
}

TEST(LinuxProcessActionsTest, KillInvalidPid)
{
    LinuxProcessActions actions;

    const auto resultZero = actions.kill({.pid = 0, .startTimeTicks = 1});
    EXPECT_FALSE(resultZero.success);
    EXPECT_GT(resultZero.errorMessage.size(), 0ULL);

    const auto resultNeg = actions.kill({.pid = -1, .startTimeTicks = 1});
    EXPECT_FALSE(resultNeg.success);
    EXPECT_GT(resultNeg.errorMessage.size(), 0ULL);
}

TEST(LinuxProcessActionsTest, StopInvalidPid)
{
    LinuxProcessActions actions;

    const auto resultZero = actions.stop({.pid = 0, .startTimeTicks = 1});
    EXPECT_FALSE(resultZero.success);
    EXPECT_GT(resultZero.errorMessage.size(), 0ULL);

    const auto resultNeg = actions.stop({.pid = -1, .startTimeTicks = 1});
    EXPECT_FALSE(resultNeg.success);
    EXPECT_GT(resultNeg.errorMessage.size(), 0ULL);
}

TEST(LinuxProcessActionsTest, ResumeInvalidPid)
{
    LinuxProcessActions actions;

    const auto resultZero = actions.resume({.pid = 0, .startTimeTicks = 1});
    EXPECT_FALSE(resultZero.success);
    EXPECT_GT(resultZero.errorMessage.size(), 0ULL);

    const auto resultNeg = actions.resume({.pid = -1, .startTimeTicks = 1});
    EXPECT_FALSE(resultNeg.success);
    EXPECT_GT(resultNeg.errorMessage.size(), 0ULL);
}

// =============================================================================
// Priority Adjustment Tests
// =============================================================================

TEST(LinuxProcessActionsTest, SetPriorityNonExistentProcess)
{
    LinuxProcessActions actions;

    const int32_t nonExistentPid = IMPOSSIBLE_PID;
    const auto result = actions.setPriority({.pid = nonExistentPid, .startTimeTicks = 1}, 0);

    // The no-such-process path, not the identity check: no process can hold this PID.
    EXPECT_FALSE(result.success);
    EXPECT_EQ(result.errorMessage, "Process not found - may have already exited");
}

TEST(LinuxProcessActionsTest, SetPriorityInvalidPid)
{
    LinuxProcessActions actions;

    // Test with invalid PIDs
    const auto result1 = actions.setPriority({.pid = 0, .startTimeTicks = 1}, 0);
    EXPECT_FALSE(result1.success);
    EXPECT_GT(result1.errorMessage.size(), 0ULL);

    const auto result2 = actions.setPriority({.pid = -1, .startTimeTicks = 1}, 0);
    EXPECT_FALSE(result2.success);
    EXPECT_GT(result2.errorMessage.size(), 0ULL);
}

TEST(LinuxProcessActionsTest, SetPriorityOfAChildSucceeds)
{
    // Against a disposable child, not this test process: an unprivileged process can raise its own
    // niceness but never lower it again, and every child forked afterwards would inherit it, so a
    // later priority test running in the same process would start at 19 (#1228 review).
    const SleepingChild child;
    ASSERT_TRUE(child.started());

    // The child inherits the runner's niceness, which may already be above 10 (say under nice -n 15),
    // and an unprivileged process can only raise it: pick a value above the child's current one.
    errno = 0;
    const int before = getpriority(PRIO_PROCESS, static_cast<id_t>(child.target().pid));
    ASSERT_EQ(errno, 0);
    if (before >= 19)
    {
        GTEST_SKIP() << "child already at the lowest priority";
    }
    const int raised = std::min(before + 5, 19);

    LinuxProcessActions actions;
    const auto result = actions.setPriority(child.target(), raised);
    EXPECT_TRUE(result.success) << result.errorMessage;
    EXPECT_EQ(getpriority(PRIO_PROCESS, static_cast<id_t>(child.target().pid)), raised);
}

TEST(LinuxProcessActionsTest, SetPriorityClampsBoundaryValues)
{
    const SleepingChild child;
    ASSERT_TRUE(child.started());

    // Out-of-range values are clamped to [-20, 19]. Lowering niceness needs privilege, so the
    // first may be refused; it must still fail cleanly, with a message.
    LinuxProcessActions actions;
    const auto belowRange = actions.setPriority(child.target(), -100);
    if (!belowRange.success)
    {
        EXPECT_FALSE(belowRange.errorMessage.empty());
    }
    const auto aboveRange = actions.setPriority(child.target(), 100);
    EXPECT_TRUE(aboveRange.success) << aboveRange.errorMessage;
    EXPECT_EQ(getpriority(PRIO_PROCESS, static_cast<id_t>(child.target().pid)), 19);
}

// =============================================================================
// Success Path Tests
// =============================================================================

TEST(LinuxProcessActionsTest, ResumeOwnProcess_Succeeds)
{
    // Send SIGCONT to our own process - safe because it's a no-op on a running process
    // but exercises the whole sendSignal() success path: pidfd, identity check, send.
    // (See also the child-process tests below, which check the refusal path leaves a process alone.)
    LinuxProcessActions actions;

    const auto result = actions.resume(ownTarget());

    EXPECT_TRUE(result.success);
    EXPECT_TRUE(result.errorMessage.empty());
}

// =============================================================================
// Identity (#973), against a real child process that only waits to be killed.
// =============================================================================

TEST(LinuxProcessActionsTest, KillWithADifferentStartTimeLeavesTheProcessRunning)
{
    SleepingChild child;
    ASSERT_TRUE(child.started());
    ProcessTarget reused = child.target();
    ASSERT_NE(reused.startTimeTicks, 0ULL);
    reused.startTimeTicks += 1; // Same PID, a different process as far as the action can tell.

    LinuxProcessActions actions;
    const auto result = actions.kill(reused);

    EXPECT_FALSE(result.success);
    EXPECT_NE(result.errorMessage.find("different process"), std::string::npos) << result.errorMessage;
    EXPECT_TRUE(child.alive());
}

TEST(LinuxProcessActionsTest, SetPriorityReachesTheProcessOnlyWhenTheStartTimeMatches)
{
    // Raising niceness needs no privilege, so this runs anywhere. The refused call must leave the
    // child's niceness alone; the matching call must change it, which also exercises the check
    // made after setpriority(2) that the target was not reaped in between.
    const SleepingChild child;
    ASSERT_TRUE(child.started());
    const ProcessTarget target = child.target();
    ASSERT_NE(target.startTimeTicks, 0ULL);
    errno = 0;
    const int before = getpriority(PRIO_PROCESS, static_cast<id_t>(target.pid));
    ASSERT_EQ(errno, 0);
    const int raised = std::min(before + 5, 19);
    if (raised == before)
    {
        GTEST_SKIP() << "child already at the lowest priority (the test runner is at nice 19)";
    }

    LinuxProcessActions actions;
    ProcessTarget reused = target;
    reused.startTimeTicks += 1;
    const auto refused = actions.setPriority(reused, raised);
    EXPECT_FALSE(refused.success);
    EXPECT_EQ(getpriority(PRIO_PROCESS, static_cast<id_t>(target.pid)), before);

    const auto applied = actions.setPriority(target, raised);
    EXPECT_TRUE(applied.success) << applied.errorMessage;
    EXPECT_EQ(getpriority(PRIO_PROCESS, static_cast<id_t>(target.pid)), raised);
}

/// The thread IDs in /proc/<pid>/task.
std::vector<id_t> listThreads(pid_t pid)
{
    std::vector<id_t> tids;
    std::error_code ec;
    for (const auto& entry : std::filesystem::directory_iterator(std::format("/proc/{}/task", pid), ec))
    {
        tids.push_back(static_cast<id_t>(std::stoul(entry.path().filename().string())));
    }
    return tids;
}

TEST(LinuxProcessActionsTest, SetPriorityChangesEveryThread)
{
    // Nice is per thread on Linux: setpriority(PRIO_PROCESS, pid) alone changes only the main
    // thread, leaving a multithreaded process's workers at the old priority (#1104).
    //
    // The child's workers are all running before its threads are listed, so the set is fixed while
    // it is measured (#1307). It can hold more than the main thread and the two workers: a
    // sanitizer runtime may start a thread of its own in the child (TSan's background thread
    // starts with the first pthread_create), and the renice must reach that one too.
    const SleepingChild child(2);
    ASSERT_TRUE(child.started());
    ASSERT_TRUE(child.threadsReady());
    const ProcessTarget target = child.target();
    const std::vector<id_t> tids = listThreads(target.pid);
    ASSERT_GE(tids.size(), 3U);

    errno = 0;
    const int before = getpriority(PRIO_PROCESS, static_cast<id_t>(target.pid));
    ASSERT_EQ(errno, 0);
    const int raised = std::min(before + 5, 19);
    if (raised == before)
    {
        GTEST_SKIP() << "child already at the lowest priority (the test runner is at nice 19)";
    }

    LinuxProcessActions actions;
    const auto result = actions.setPriority(target, raised);
    ASSERT_TRUE(result.success) << result.errorMessage;
    for (const id_t tid : tids)
    {
        EXPECT_EQ(getpriority(PRIO_PROCESS, tid), raised) << "thread " << tid;
    }
}

// =============================================================================
// CPU affinity (#1887), against a real child process: narrowing its own user's process needs no
// privilege. The CPU chosen is one this test may run on, so a cpuset or taskset around the test
// doesn't refuse it.
// =============================================================================

TEST(LinuxProcessActionsTest, SetAffinityChangesEveryThread)
{
    cpu_set_t own;
    CPU_ZERO(&own);
    ASSERT_EQ(sched_getaffinity(0, sizeof(own), &own), 0);
    int cpu = -1;
    for (int i = 0; i < CPU_SETSIZE && cpu < 0; ++i)
    {
        if (CPU_ISSET(i, &own))
        {
            cpu = i;
        }
    }
    ASSERT_GE(cpu, 0);

    const SleepingChild child(2);
    ASSERT_TRUE(child.started());
    ASSERT_TRUE(child.threadsReady());
    const ProcessTarget target = child.target();
    const std::vector<id_t> tids = listThreads(target.pid);
    ASSERT_GE(tids.size(), 3U);

    CpuAffinity only;
    only.set(static_cast<std::size_t>(cpu));
    LinuxProcessActions actions;
    EXPECT_TRUE(actions.actionCapabilities().canSetAffinity);
    const auto result = actions.setAffinity(target, only);
    ASSERT_TRUE(result.success) << result.errorMessage;
    for (const id_t tid : tids)
    {
        cpu_set_t now;
        CPU_ZERO(&now);
        ASSERT_EQ(sched_getaffinity(static_cast<pid_t>(tid), sizeof(now), &now), 0) << "thread " << tid;
        EXPECT_EQ(CPU_COUNT(&now), 1) << "thread " << tid;
        EXPECT_TRUE(CPU_ISSET(cpu, &now)) << "thread " << tid;
    }
}

TEST(LinuxProcessActionsTest, SetAffinityRefusesAnEmptySetAndAnInvalidPid)
{
    LinuxProcessActions actions;
    const SleepingChild child;
    ASSERT_TRUE(child.started());
    EXPECT_EQ(actions.setAffinity(child.target(), CpuAffinity{}).errorMessage, "Choose at least one CPU");
    EXPECT_EQ(actions.setAffinity({.pid = 0, .startTimeTicks = 1}, CpuAffinity::fromMask(1)).errorMessage, "Invalid PID");
    // A different start time: the PID now names another process, and nothing is changed.
    const ProcessTarget other{.pid = child.target().pid, .startTimeTicks = child.target().startTimeTicks + 1};
    EXPECT_FALSE(actions.setAffinity(other, CpuAffinity::fromMask(1)).success);
}

// =============================================================================
// Scheduling policy (#3086), against a real child process: Batch and Idle on its own user's process, and
// Batch back to Normal, need no privilege (only leaving Idle does).
// =============================================================================

[[nodiscard]] int schedulerOf(id_t tid)
{
    return sched_getscheduler(static_cast<pid_t>(tid)) & ~SCHED_RESET_ON_FORK;
}

TEST(LinuxProcessActionsTest, SetSchedPolicyChangesEveryThread)
{
    const SleepingChild child(2);
    ASSERT_TRUE(child.started());
    ASSERT_TRUE(child.threadsReady());
    const ProcessTarget target = child.target();
    const std::vector<id_t> tids = listThreads(target.pid);
    ASSERT_GE(tids.size(), 3U);
    if (schedulerOf(tids.front()) != SCHED_OTHER)
    {
        GTEST_SKIP() << "the test runner isn't under SCHED_OTHER";
    }

    LinuxProcessActions actions;
    EXPECT_TRUE(actions.actionCapabilities().canSetSchedPolicy);
    for (const auto& [policy, expected] : {std::pair{SchedPolicy::Batch, SCHED_BATCH},
                                           std::pair{SchedPolicy::Normal, SCHED_OTHER},
                                           std::pair{SchedPolicy::Idle, SCHED_IDLE}})
    {
        const auto result = actions.setSchedPolicy(target, policy, 0, Platform::RealtimeThreads::Keep);
        ASSERT_TRUE(result.success) << result.errorMessage;
        for (const id_t tid : tids)
        {
            EXPECT_EQ(schedulerOf(tid), expected) << "thread " << tid;
        }
    }
}

TEST(LinuxProcessActionsTest, SetSchedPolicyRefusesDeadlineABadPriorityAnInvalidPidAndAReusedOne)
{
    LinuxProcessActions actions;
    const SleepingChild child;
    ASSERT_TRUE(child.started());
    // The child inherits the runner's policy (Batch or Idle under some CI runners): it must stay as it started.
    const int initial = schedulerOf(static_cast<id_t>(child.target().pid));
    ASSERT_GE(initial, 0);
    for (const SchedPolicy policy : {SchedPolicy::Deadline, SchedPolicy::Unknown})
    {
        const ProcessActionResult refused = actions.setSchedPolicy(child.target(), policy, 0, Platform::RealtimeThreads::Keep);
        EXPECT_FALSE(refused.success);
        EXPECT_FALSE(refused.permissionDenied) << "no password helps: the helper refuses it too";
        EXPECT_EQ(refused.errorMessage, "Only the Normal, Batch, Idle, FIFO and round robin scheduling policies can be set");
    }
    // #3219: real time needs a priority from 1 to 99, and the others take none.
    for (const auto& [policy, priority] : {std::pair{SchedPolicy::Fifo, 0}, std::pair{SchedPolicy::RoundRobin, 100}})
    {
        const ProcessActionResult refused = actions.setSchedPolicy(child.target(), policy, priority, Platform::RealtimeThreads::Keep);
        EXPECT_FALSE(refused.success);
        EXPECT_FALSE(refused.permissionDenied);
        EXPECT_EQ(refused.errorMessage, std::format("A real-time priority runs from 1 to 99, not {}", priority));
    }
    EXPECT_EQ(actions.setSchedPolicy(child.target(), SchedPolicy::Normal, 5, Platform::RealtimeThreads::Keep).errorMessage,
              "The Normal policy takes no real-time priority (asked for 5)");
    EXPECT_EQ(schedulerOf(static_cast<id_t>(child.target().pid)), initial);
    EXPECT_EQ(actions.setSchedPolicy({.pid = 0, .startTimeTicks = 1}, SchedPolicy::Batch, 0, Platform::RealtimeThreads::Keep).errorMessage,
              "Invalid PID");
    // A different start time: the PID now names another process, and nothing is changed.
    const ProcessTarget other{.pid = child.target().pid, .startTimeTicks = child.target().startTimeTicks + 1};
    EXPECT_FALSE(actions.setSchedPolicy(other, SchedPolicy::Batch, 0, Platform::RealtimeThreads::Keep).success);
    EXPECT_EQ(schedulerOf(static_cast<id_t>(child.target().pid)), initial);
}

/// Round Robin at priority 1 set on a sleeping child, and on every one of its threads (#3219). @p hasCap: whether this
/// run has CAP_SYS_NICE, which canSetRealtimeSchedPolicy reports. A kernel that refuses real time to this cgroup (RT
/// group scheduling with no budget) skips.
void expectRoundRobinOnEveryThread(bool hasCap)
{
    const SleepingChild child(2);
    ASSERT_TRUE(child.started());
    ASSERT_TRUE(child.threadsReady());
    const ProcessTarget target = child.target();
    const std::vector<id_t> tids = listThreads(target.pid);
    ASSERT_GE(tids.size(), 3U);

    LinuxProcessActions actions;
    EXPECT_EQ(actions.actionCapabilities().canSetRealtimeSchedPolicy, hasCap);
    const ProcessActionResult result = actions.setSchedPolicy(target, SchedPolicy::RoundRobin, 1, Platform::RealtimeThreads::Keep);
    if (!result.success && result.permissionDenied)
    {
        // A cgroup with RT group scheduling and no real-time budget refuses it however privileged the caller.
        GTEST_SKIP() << "the kernel refused real time here: " << result.errorMessage;
    }
    ASSERT_TRUE(result.success) << result.errorMessage;
    for (const id_t tid : tids)
    {
        EXPECT_EQ(schedulerOf(tid), SCHED_RR) << "thread " << tid;
        sched_param param{};
        ASSERT_EQ(sched_getparam(static_cast<pid_t>(tid), &param), 0);
        EXPECT_EQ(param.sched_priority, 1) << "thread " << tid;
    }
    // Back to time sharing: leaving real time for Normal needs no privilege. The dialog warned (Change): every thread.
    ASSERT_TRUE(actions.setSchedPolicy(target, SchedPolicy::Normal, 0, Platform::RealtimeThreads::Change).success);
    for (const id_t tid : tids)
    {
        EXPECT_EQ(schedulerOf(tid), SCHED_OTHER) << "thread " << tid;
    }
}

// #3219: a child set to round robin at priority 1, the least real time there is, on every thread, then back to
// Normal. Only where this user may: CAP_SYS_NICE, or an RLIMIT_RTPRIO of at least 1 (the audio group often has
// one); else skipped, since an unprivileged real-time request is refused by design.
TEST(LinuxProcessActionsTest, SetSchedPolicySetsRoundRobinWhereThisUserMay)
{
    const std::optional<std::string> status = [] -> std::optional<std::string>
    {
        std::ifstream file("/proc/self/status");
        if (!file)
        {
            return std::nullopt;
        }
        return std::string((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    }();
    const bool hasCap = ProcPrivileges::canSetRealtimeSchedPolicy(status ? ProcPrivileges::parseCapEff(*status) : std::nullopt);
    rlimit rtprio{};
    const bool hasLimit = ::getrlimit(RLIMIT_RTPRIO, &rtprio) == 0 && rtprio.rlim_cur >= 1;
    if (!hasCap && !hasLimit)
    {
        GTEST_SKIP() << "this user may not set real time: no CAP_SYS_NICE and RLIMIT_RTPRIO is 0";
    }
    expectRoundRobinOnEveryThread(hasCap);
}

// =============================================================================
// I/O priority (#803), against real child processes. Lowering a process of this user to the Idle
// class or to a lower best-effort level needs no privilege.
// =============================================================================

constexpr IoPriority IDLE_PRIORITY{.ioClass = IoPriorityClass::Idle, .level = 0};

/// The thread's I/O priority straight from ioprio_get(2), or nullopt if it can't be read.
std::optional<IoPriority> rawIoPriority(id_t tid)
{
    const auto value = static_cast<int>(::syscall(SYS_ioprio_get, IoPrio::WHO_PROCESS, static_cast<pid_t>(tid)));
    return IoPrio::decode(value);
}

TEST(LinuxProcessActionsTest, SetIoPriorityToIdleChangesEveryThreadOfAChild)
{
    // As nice, I/O priority is per thread: ioprio_set(IOPRIO_WHO_PROCESS, pid) alone reaches only the
    // main thread, so every thread must be set.
    const SleepingChild child(2);
    ASSERT_TRUE(child.started());
    ASSERT_TRUE(child.threadsReady());
    const ProcessTarget target = child.target();
    const std::vector<id_t> tids = listThreads(target.pid);
    ASSERT_GE(tids.size(), 3U);

    LinuxProcessActions actions;
    const auto result = actions.setIoPriority(target, IoPriorityClass::Idle, 0);
    ASSERT_TRUE(result.success) << result.errorMessage;
    for (const id_t tid : tids)
    {
        EXPECT_EQ(rawIoPriority(tid), std::optional<IoPriority>{IDLE_PRIORITY}) << "thread " << tid;
    }

    const IoPriorityReadResult current = actions.getIoPriority(target);
    ASSERT_TRUE(current.has_value()) << current.error();
    EXPECT_EQ(current->ioClass, IoPriorityClass::Idle);
}

TEST(LinuxProcessActionsTest, GetIoPriorityReadsAnotherUsersLiveProcess)
{
    // PID 1 belongs to root. Reading its I/O priority needs no privilege, so a non-root test run must
    // not take the EPERM that signal 0 gets from it for "exited" (#803 review).
    if (geteuid() == 0)
    {
        GTEST_SKIP() << "running as root: PID 1 is not another user's process";
    }
    std::ifstream stat("/proc/1/stat");
    const std::string line((std::istreambuf_iterator<char>(stat)), std::istreambuf_iterator<char>());
    const std::uint64_t startTicks = ProcParsing::parseStatStartTime(line).value_or(0);
    if (startTicks == 0)
    {
        GTEST_SKIP() << "PID 1's start time is not readable here (hidepid)";
    }

    LinuxProcessActions actions;
    const IoPriorityReadResult current = actions.getIoPriority({.pid = 1, .startTimeTicks = startTicks});
    ASSERT_TRUE(current.has_value()) << current.error();
}

/// A process found under /proc for which @p wanted(stat fields, its status's real UID) holds -- other
/// than this one -- as a target, or nullopt (hidepid, a container showing none).
template<typename Wanted> [[nodiscard]] std::optional<ProcessTarget> findProcess(Wanted wanted)
{
    for (const auto& entry : std::filesystem::directory_iterator("/proc"))
    {
        const std::string name = entry.path().filename().string();
        if (name.empty() || name.find_first_not_of("0123456789") != std::string::npos || std::stoi(name) == getpid())
        {
            continue;
        }
        std::ifstream statFile(entry.path() / "stat");
        const std::string stat((std::istreambuf_iterator<char>(statFile)), std::istreambuf_iterator<char>());
        std::ifstream statusFile(entry.path() / "status");
        std::string line;
        long uid = -1;
        while (std::getline(statusFile, line))
        {
            if (line.starts_with("Uid:"))
            {
                uid = std::stol(line.substr(4));
                break;
            }
        }
        const std::optional<ProcParsing::StatFields> fields = ProcParsing::parseStatFields(stat);
        if (fields.has_value() && fields->startTime != 0 && wanted(*fields, uid))
        {
            return ProcessTarget{.pid = std::stoi(name), .startTimeTicks = fields->startTime};
        }
    }
    return std::nullopt;
}

TEST(LinuxProcessActionsTest, SignallingAnotherUsersProcessSaysPermissionDenied)
{
    // A root process (not init or a kernel thread, which no signal reaches, #2447): a confirmed identity,
    // then EPERM from the signal itself, reported in words rather than as errno text (#1548). SIGCONT
    // ("resume") so that even a misdetected run could do no harm: resuming a running process changes nothing.
    if (geteuid() == 0)
    {
        GTEST_SKIP() << "running as root: no process is another user's";
    }
    const std::optional<ProcessTarget> rootProcess =
        findProcess([](const ProcParsing::StatFields& fields, long uid)
                    { return uid == 0 && (fields.flags & ProcParsing::PF_KTHREAD_FLAG) == 0 && fields.parentPid != 0; });
    if (!rootProcess.has_value())
    {
        GTEST_SKIP() << "no root process is visible here (hidepid, a container)";
    }

    LinuxProcessActions actions;
    const ProcessActionResult result = actions.resume(*rootProcess);
    EXPECT_FALSE(result.success);
    // #3768: no helper redoes it since #3580, so the message says what can (this test skips as root, below).
    EXPECT_EQ(result.errorMessage, "Permission denied - process belongs to another user (TaskSmack (Administrator) can do this)");
    EXPECT_TRUE(result.permissionDenied); // what an administrator could do
}

// #2447: as root the kernel accepts a signal to init or a kernel thread and drops it, so TaskSmack would
// say it worked. Refused instead, before the signal, as an error no password helps with.
TEST(LinuxProcessActionsTest, InitAndKernelThreadsAreNotSignalled)
{
    LinuxProcessActions actions;
    std::ifstream stat("/proc/1/stat");
    const std::string line((std::istreambuf_iterator<char>(stat)), std::istreambuf_iterator<char>());
    if (const std::uint64_t startTicks = ProcParsing::parseStatStartTime(line).value_or(0); startTicks != 0)
    {
        const ProcessActionResult init = actions.resume({.pid = 1, .startTimeTicks = startTicks});
        EXPECT_FALSE(init.success);
        EXPECT_FALSE(init.permissionDenied);
        EXPECT_TRUE(init.errorMessage.contains("init")) << init.errorMessage;
    }

    const std::optional<ProcessTarget> kernelThread =
        findProcess([](const ProcParsing::StatFields& fields, long /*uid*/) { return (fields.flags & ProcParsing::PF_KTHREAD_FLAG) != 0; });
    if (!kernelThread.has_value())
    {
        GTEST_SKIP() << "no kernel thread is visible here (a container)";
    }
    const ProcessActionResult result = actions.resume(*kernelThread);
    EXPECT_FALSE(result.success);
    EXPECT_FALSE(result.permissionDenied) << "no password helps";
    EXPECT_TRUE(result.errorMessage.contains("kernel thread")) << result.errorMessage;
}

// #2641: priority, I/O priority and affinity are refused for init and kernel threads, as signals are, so
// the root helper can't put kswapd or a journal thread in the Idle I/O class. No password helps.
TEST(LinuxProcessActionsTest, InitAndKernelThreadsKeepTheirPriorityAndAffinity)
{
    LinuxProcessActions actions;
    const auto expectRefused = [&actions](const ProcessTarget& target, std::string_view because)
    {
        for (const ProcessActionResult& result : {actions.setPriority(target, 19),
                                                  actions.setIoPriority(target, IoPriorityClass::Idle, 0),
                                                  actions.setAffinity(target, CpuAffinity::fromMask(1)),
                                                  actions.setSchedPolicy(target, SchedPolicy::Idle, 0, Platform::RealtimeThreads::Keep)})
        {
            EXPECT_FALSE(result.success);
            EXPECT_FALSE(result.permissionDenied) << "no password helps";
            EXPECT_TRUE(result.errorMessage.contains(because)) << result.errorMessage;
        }
    };
    expectRefused({.pid = 1, .startTimeTicks = 1}, "init");

    const std::optional<ProcessTarget> kernelThread =
        findProcess([](const ProcParsing::StatFields& fields, long /*uid*/) { return (fields.flags & ProcParsing::PF_KTHREAD_FLAG) != 0; });
    if (!kernelThread.has_value())
    {
        GTEST_SKIP() << "no kernel thread is visible here (a container)";
    }
    expectRefused(*kernelThread, "kernel thread");
}

// #2641: a process never suspends itself: the root helper would stay stopped, out of the user's reach.
TEST(LinuxProcessActionsTest, ThisProcessIsNotSuspended)
{
    std::ifstream stat("/proc/self/stat");
    const std::string line((std::istreambuf_iterator<char>(stat)), std::istreambuf_iterator<char>());
    const ProcessTarget self{.pid = static_cast<std::int32_t>(::getpid()),
                             .startTimeTicks = ProcParsing::parseStatStartTime(line).value_or(0)};
    ASSERT_NE(self.startTimeTicks, 0U);
    LinuxProcessActions actions;
    const ProcessActionResult result = actions.stop(self);
    EXPECT_FALSE(result.success);
    EXPECT_FALSE(result.permissionDenied);
    EXPECT_TRUE(result.errorMessage.contains("this process")) << result.errorMessage;
}

TEST(LinuxProcessActionsTest, OtherFailuresAreNotPermissionRefusals)
{
    LinuxProcessActions actions;
    const ProcessActionResult result = actions.resume({.pid = IMPOSSIBLE_PID, .startTimeTicks = 1});
    EXPECT_FALSE(result.success);
    EXPECT_FALSE(result.permissionDenied);
}

TEST(LinuxProcessActionsTest, SetIoPriorityBestEffortLevelIsReadBack)
{
    const SleepingChild child;
    ASSERT_TRUE(child.started());

    LinuxProcessActions actions;
    const auto result = actions.setIoPriority(child.target(), IoPriorityClass::BestEffort, 7);
    ASSERT_TRUE(result.success) << result.errorMessage;
    const IoPriorityReadResult current = actions.getIoPriority(child.target());
    ASSERT_TRUE(current.has_value()) << current.error();
    EXPECT_EQ(*current, (IoPriority{.ioClass = IoPriorityClass::BestEffort, .level = 7}));
}

TEST(LinuxProcessActionsTest, SetIoPriorityDefaultRestoresTheNiceDerivedClass)
{
    // "Default" is IOPRIO_CLASS_NONE with level 0, which ioprio_set(2) accepts (only a non-zero
    // level with NONE is EINVAL) and which hands the process back to nice-derived I/O priority, as
    // `ionice -c 0` does (#803 review).
    const SleepingChild child;
    ASSERT_TRUE(child.started());

    LinuxProcessActions actions;
    ASSERT_TRUE(actions.setIoPriority(child.target(), IoPriorityClass::Idle, 0).success);
    const auto result = actions.setIoPriority(child.target(), IoPriorityClass::None, 0);
    ASSERT_TRUE(result.success) << result.errorMessage;
    const IoPriorityReadResult current = actions.getIoPriority(child.target());
    ASSERT_TRUE(current.has_value()) << current.error();
    EXPECT_EQ(current->ioClass, IoPriorityClass::None);
}

TEST(LinuxProcessActionsTest, SetIoPriorityReachesTheProcessOnlyWhenTheStartTimeMatches)
{
    const SleepingChild child;
    ASSERT_TRUE(child.started());
    const ProcessTarget target = child.target();
    ASSERT_NE(target.startTimeTicks, 0ULL);
    const std::optional<IoPriority> before = rawIoPriority(static_cast<id_t>(target.pid));
    ASSERT_TRUE(before.has_value());
    if (before == std::optional<IoPriority>{IDLE_PRIORITY})
    {
        GTEST_SKIP() << "the test runner already runs at the Idle I/O class";
    }

    LinuxProcessActions actions;
    ProcessTarget reused = target;
    reused.startTimeTicks += 1;
    const auto refused = actions.setIoPriority(reused, IoPriorityClass::Idle, 0);
    EXPECT_FALSE(refused.success);
    EXPECT_NE(refused.errorMessage.find("different process"), std::string::npos) << refused.errorMessage;
    EXPECT_EQ(rawIoPriority(static_cast<id_t>(target.pid)), before);

    const auto unknown = actions.setIoPriority({.pid = target.pid, .startTimeTicks = 0}, IoPriorityClass::Idle, 0);
    EXPECT_FALSE(unknown.success);
    EXPECT_NE(unknown.errorMessage.find("Cannot confirm the identity"), std::string::npos) << unknown.errorMessage;
    EXPECT_EQ(rawIoPriority(static_cast<id_t>(target.pid)), before);

    const auto applied = actions.setIoPriority(target, IoPriorityClass::Idle, 0);
    EXPECT_TRUE(applied.success) << applied.errorMessage;
    EXPECT_EQ(rawIoPriority(static_cast<id_t>(target.pid)), std::optional<IoPriority>{IDLE_PRIORITY});
}

TEST(LinuxProcessActionsTest, GetIoPriorityRefusesAnotherOrUnknownIdentity)
{
    const SleepingChild child;
    ASSERT_TRUE(child.started());
    ProcessTarget reused = child.target();
    reused.startTimeTicks += 1;

    LinuxProcessActions actions;
    const IoPriorityReadResult mismatched = actions.getIoPriority(reused);
    ASSERT_FALSE(mismatched.has_value());
    EXPECT_NE(mismatched.error().find("different process"), std::string::npos) << mismatched.error();

    const IoPriorityReadResult unknown = actions.getIoPriority({.pid = child.target().pid, .startTimeTicks = 0});
    EXPECT_FALSE(unknown.has_value());
    EXPECT_FALSE(actions.getIoPriority({.pid = -1, .startTimeTicks = 1}).has_value());
}

TEST(LinuxProcessActionsTest, SetIoPriorityOfAMissingOrInvalidProcessFails)
{
    LinuxProcessActions actions;
    const auto missing = actions.setIoPriority({.pid = IMPOSSIBLE_PID, .startTimeTicks = 1}, IoPriorityClass::Idle, 0);
    EXPECT_FALSE(missing.success);
    EXPECT_FALSE(missing.errorMessage.empty());

    const auto invalid = actions.setIoPriority({.pid = 0, .startTimeTicks = 1}, IoPriorityClass::Idle, 0);
    EXPECT_FALSE(invalid.success);
    EXPECT_EQ(invalid.errorMessage, "Invalid PID");
}

TEST(LinuxProcessActionsTest, SetIoPriorityRealtimeWithoutPrivilegeSaysWhy)
{
    // Realtime needs CAP_SYS_NICE or CAP_SYS_ADMIN. Unprivileged, the refusal
    // names the capability rather than blaming another user; privileged, it simply succeeds.
    const SleepingChild child;
    ASSERT_TRUE(child.started());

    LinuxProcessActions actions;
    const auto result = actions.setIoPriority(child.target(), IoPriorityClass::Realtime, 4);
    if (result.success)
    {
        GTEST_SKIP() << "running with the privilege to set the Realtime I/O class";
    }
    EXPECT_NE(result.errorMessage.find("CAP_SYS_NICE"), std::string::npos) << result.errorMessage;
    EXPECT_EQ(result.errorMessage.find("another user"), std::string::npos) << result.errorMessage;
}

TEST(LinuxProcessActionsTest, KillWithTheMatchingStartTimeEndsTheProcess)
{
    SleepingChild child;
    ASSERT_TRUE(child.started());

    LinuxProcessActions actions;
    const auto result = actions.kill(child.target());

    EXPECT_TRUE(result.success) << result.errorMessage;
    EXPECT_TRUE(child.exitsSoon());
}

// --- Trace system calls (#182) ---------------------------------------------------------------------
// strace is never run: the "terminal" is a script that records its argv, and the "tracer" path only
// has to exist and be executable.

/// Writes an executable /bin/sh script to @p path.
void writeScript(const std::filesystem::path& path, const std::string& body)
{
    {
        std::ofstream out(path);
        out << "#!/bin/sh\n" << body;
    }
    std::filesystem::permissions(path, std::filesystem::perms::owner_all);
}

/// Tools whose terminal records its argv to @p dir/argv.txt and whose tracer is a no-op script.
[[nodiscard]] SyscallTrace::Tools fakeTraceTools(const std::filesystem::path& dir)
{
    const std::filesystem::path terminal = dir / "fake-terminal";
    writeScript(
        terminal,
        std::format("for a in \"$@\"; do printf '%s\\n' \"$a\"; done > '{0}/argv.tmp'\nmv '{0}/argv.tmp' '{0}/argv.txt'\n", dir.string()));
    const std::filesystem::path tracer = dir / "fake-strace";
    writeScript(tracer, "exit 0\n");
    return {.tracerPath = tracer.string(),
            .terminal = SyscallTrace::Terminal{.path = terminal.string(), .syntax = SyscallTrace::TerminalSyntax::DashE},
            .coreDumperPath = {},
            .folderOpenerPath = {},
            .elevatorPath = {}};
}

TEST(LinuxProcessActionsTest, SyscallTraceAvailabilityFollowsTheToolsFound)
{
    const TestSupport::ScopedTempDir dir("tasksmack_trace_caps");
    const SyscallTrace::Tools tools = fakeTraceTools(dir.path);
    EXPECT_EQ(LinuxProcessActions(tools).actionCapabilities().syscallTrace, SyscallTraceAvailability::Available);
    EXPECT_EQ(LinuxProcessActions(
                  SyscallTrace::Tools{
                      .tracerPath = {}, .terminal = tools.terminal, .coreDumperPath = {}, .folderOpenerPath = {}, .elevatorPath = {}})
                  .actionCapabilities()
                  .syscallTrace,
              SyscallTraceAvailability::NoTracer);
    EXPECT_EQ(
        LinuxProcessActions(
            SyscallTrace::Tools{
                .tracerPath = tools.tracerPath, .terminal = std::nullopt, .coreDumperPath = {}, .folderOpenerPath = {}, .elevatorPath = {}})
            .actionCapabilities()
            .syscallTrace,
        SyscallTraceAvailability::NoTerminal);
}

TEST(LinuxProcessActionsTest, SyscallTraceIsRefusedWithTheReasonWhenToolsAreMissing)
{
    LinuxProcessActions actions(SyscallTrace::Tools{});
    const auto result = actions.launchSyscallTrace(ownTarget());
    EXPECT_FALSE(result.success);
    EXPECT_EQ(result.errorMessage, syscallTraceUnavailableReason(SyscallTraceAvailability::NoTracer));
}

TEST(LinuxProcessActionsTest, SyscallTraceRefusesAnInvalidOrUnconfirmedTarget)
{
    const TestSupport::ScopedTempDir dir("tasksmack_trace_refuse");
    LinuxProcessActions actions(fakeTraceTools(dir.path));

    EXPECT_EQ(actions.launchSyscallTrace({.pid = 0, .startTimeTicks = 1}).errorMessage, "Invalid PID");
    EXPECT_EQ(actions.launchSyscallTrace({.pid = -5, .startTimeTicks = 1}).errorMessage, "Invalid PID");

    ProcessTarget unknown = ownTarget();
    unknown.startTimeTicks = 0;
    EXPECT_FALSE(actions.launchSyscallTrace(unknown).success);

    ProcessTarget reused = ownTarget();
    reused.startTimeTicks += 1;
    const auto result = actions.launchSyscallTrace(reused);
    EXPECT_FALSE(result.success);
    EXPECT_NE(result.errorMessage.find("different process"), std::string::npos) << result.errorMessage;

    // None of those opened a terminal.
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    EXPECT_FALSE(std::filesystem::exists(dir.path / "argv.txt"));
}

TEST(LinuxProcessActionsTest, SyscallTraceOpensTheTerminalWithStraceOrExplainsPtrace)
{
    const TestSupport::ScopedTempDir dir("tasksmack_trace_launch");
    const SyscallTrace::Tools tools = fakeTraceTools(dir.path);
    LinuxProcessActions actions(tools);
    const ProcessTarget self = ownTarget();
    const auto result = actions.launchSyscallTrace(self);

    std::ifstream scopeFile("/proc/sys/kernel/yama/ptrace_scope");
    int scope = 0;
    scopeFile >> scope;
    // What decides Yama's verdict is CAP_SYS_PTRACE, not EUID 0: a root container can run with it
    // dropped. The fake tracer carries no file capability, so only root's effective set can grant it;
    // an unreadable CapEff is treated as not having it, as the implementation does.
    std::ifstream statusFile("/proc/self/status");
    const std::string status((std::istreambuf_iterator<char>(statusFile)), std::istreambuf_iterator<char>());
    const bool hasSysPtrace = SyscallTrace::rootTracerHasSysPtrace(geteuid() == 0, ProcPrivileges::parseCapEff(status));
    if (!hasSysPtrace && (scope == 1 || scope == 2))
    {
        // Yama would refuse strace's attach, so no terminal is opened and the message says why.
        EXPECT_FALSE(result.success);
        EXPECT_NE(result.errorMessage.find("/proc/sys/kernel/yama/ptrace_scope"), std::string::npos) << result.errorMessage;
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        EXPECT_FALSE(std::filesystem::exists(dir.path / "argv.txt"));
        return;
    }
    if (scope == 3)
    {
        EXPECT_FALSE(result.success);
        return;
    }

    ASSERT_TRUE(result.success) << result.errorMessage;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (!std::filesystem::exists(dir.path / "argv.txt") && std::chrono::steady_clock::now() < deadline)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    std::ifstream recorded(dir.path / "argv.txt");
    std::vector<std::string> args;
    for (std::string line; std::getline(recorded, line);)
    {
        args.push_back(line);
    }
    EXPECT_EQ(args, (std::vector<std::string>{"-e", tools.tracerPath, "-f", "-tt", "-p", std::to_string(self.pid)}));
}

// ============================================================================
// Create dump file with gcore (#807)
// ============================================================================
// A fake gcore stands in for gdb's: it records its arguments and writes (or doesn't) the "<prefix>.<pid>"
// file gcore would. ptrace is faked to allow the attach, so what runs after the check is reached under
// any Yama scope; the refusals themselves are tested through the same seam.

/// ptrace would let gcore attach: as if TaskSmack held CAP_SYS_PTRACE.
SyscallTrace::PtraceContext ptraceAllowed(std::int32_t /*pid*/, const std::string& /*toolPath*/)
{
    return {.ptraceScope = 1, .sameCredentials = true, .privileged = true};
}

/// ptrace would refuse: Yama's "descendants only", without the capability.
SyscallTrace::PtraceContext ptraceDescendantsOnly(std::int32_t /*pid*/, const std::string& /*toolPath*/)
{
    return {.ptraceScope = 1, .sameCredentials = true, .privileged = false};
}

/// The real syscalls, with ptrace's verdict replaced by @p context.
[[nodiscard]] LinuxProcessSyscalls syscallsWithPtrace(SyscallTrace::PtraceContext (*context)(std::int32_t, const std::string&))
{
    LinuxProcessSyscalls syscalls = realProcessSyscalls();
    syscalls.ptraceContext = context;
    return syscalls;
}

/// Tools with only a gcore: the script at @p dir/fake-gcore running @p body, after recording its
/// arguments (one per line) in @p dir/gcore-args.txt.
[[nodiscard]] SyscallTrace::Tools fakeDumpTools(const std::filesystem::path& dir, const std::string& body)
{
    const std::filesystem::path gcore = dir / "fake-gcore";
    writeScript(gcore, std::format("for a in \"$@\"; do printf '%s\\n' \"$a\"; done > '{}/gcore-args.txt'\n{}", dir.string(), body));
    return {.tracerPath = {}, .terminal = std::nullopt, .coreDumperPath = gcore.string(), .folderOpenerPath = {}, .elevatorPath = {}};
}

/// The files in @p dir, by name.
[[nodiscard]] std::vector<std::string> filesIn(const std::filesystem::path& dir)
{
    std::vector<std::string> names;
    for (const auto& entry : std::filesystem::directory_iterator(dir))
    {
        names.push_back(entry.path().filename().string());
    }
    std::ranges::sort(names);
    return names;
}

/// A thread that requests @p stop once gcore's "<name>.partial.<pid>" for @p pid shows in @p dir (or after
/// ten seconds): the dump is under way. The final name is reserved before gcore starts (#2147), so any
/// file at all would show too soon, before the fake gcore has done what comes before its write (#2479).
[[nodiscard]] std::jthread cancelOncePartialShows(std::stop_source& stop, const std::filesystem::path& dir, std::int32_t pid)
{
    return std::jthread(
        // NOLINTNEXTLINE(bugprone-exception-escape) - a test's helper thread: what escapes it ends the run, as a failed test should
        [&stop, dir, pid]
        {
            const std::string suffix = std::format(".partial.{}", pid);
            const auto partialShows = [&dir, &suffix]
            {
                return std::ranges::any_of(filesIn(dir), [&suffix](const std::string& name) { return name.ends_with(suffix); });
            };
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
            while (!partialShows() && std::chrono::steady_clock::now() < deadline)
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
            stop.request_stop();
        });
}

/// ptrace would allow strace only through TaskSmack's own root privilege (Yama mode 1).
SyscallTrace::PtraceContext ptraceAllowedAsRoot(std::int32_t /*pid*/, const std::string& /*toolPath*/)
{
    return {.ptraceScope = 1, .sameCredentials = true, .privileged = true, .privilegeIsInherited = true};
}

// #2140: gnome-terminal (here reached through an x-terminal-emulator link, as on Ubuntu) has its
// server start strace, as the desktop user, so a trace that needs TaskSmack's root is refused up front
// rather than reported as opened; a terminal that runs strace itself is used as before.
TEST(LinuxProcessActionsTest, SyscallTraceNeedingRootRefusesATerminalThatHandsItToItsServer)
{
    const TestSupport::ScopedTempDir dir("tasksmack_trace_server_terminal");
    SyscallTrace::Tools tools = fakeTraceTools(dir.path);
    const std::filesystem::path server = dir.path / "gnome-terminal";
    std::filesystem::copy_file(dir.path / "fake-terminal", server); // fakeTraceTools()'s terminal
    const std::filesystem::path link = dir.path / "x-terminal-emulator";
    std::filesystem::create_symlink(server, link);
    tools.terminal = SyscallTrace::Terminal{.path = link.string(), .syntax = SyscallTrace::TerminalSyntax::DashE};

    LinuxProcessActions viaServer(tools, syscallsWithPtrace(&ptraceAllowedAsRoot));
    const auto refused = viaServer.launchSyscallTrace(ownTarget());
    EXPECT_FALSE(refused.success);
    EXPECT_TRUE(refused.errorMessage.starts_with("gnome-terminal opens its windows from your desktop session")) << refused.errorMessage;
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    EXPECT_FALSE(std::filesystem::exists(dir.path / "argv.txt"));

    // The same privilege through a terminal that runs the command itself: opened.
    LinuxProcessActions viaChild(fakeTraceTools(dir.path), syscallsWithPtrace(&ptraceAllowedAsRoot));
    EXPECT_TRUE(viaChild.launchSyscallTrace(ownTarget()).success);
}

TEST(LinuxProcessActionsDumpTest, DumpsAreOfferedOnlyWhereGcoreIsInstalled)
{
    const TestSupport::ScopedTempDir dir("tasksmack_dump_caps");
    EXPECT_TRUE(LinuxProcessActions(fakeDumpTools(dir.path, "exit 0\n")).actionCapabilities().canCreateDump);
    EXPECT_FALSE(LinuxProcessActions(SyscallTrace::Tools{}).actionCapabilities().canCreateDump);

    // And refused as unsupported where it isn't.
    LinuxProcessActions without(SyscallTrace::Tools{});
    const std::stop_source stop;
    const ProcessDumpResult refused = without.createDump(ownTarget(), dir.path, stop.get_token());
    ASSERT_FALSE(refused.has_value());
    EXPECT_EQ(refused.error(), DUMP_UNSUPPORTED_MESSAGE);
}

// #2640: LinuxProcessControl, the process-control half, starts no other program: no system call
// trace and no dump files, however the machine is set up, and both refused as unsupported. Everything
// else it reports as LinuxProcessActions does, with strace, a terminal and gcore all found.
TEST(LinuxProcessControlTest, OffersNoTraceOrDumpButTheSameControlAsLinuxProcessActions)
{
    const TestSupport::ScopedTempDir dir("tasksmack_control_caps");
    SyscallTrace::Tools tools = fakeTraceTools(dir.path);
    tools.coreDumperPath = fakeDumpTools(dir.path, "exit 0\n").coreDumperPath;
    const ProcessActionCapabilities full = LinuxProcessActions(tools).actionCapabilities();
    ASSERT_EQ(full.syscallTrace, SyscallTraceAvailability::Available);
    ASSERT_TRUE(full.canCreateDump);

    LinuxProcessControl control;
    const ProcessActionCapabilities caps = control.actionCapabilities();
    EXPECT_EQ(caps.syscallTrace, SyscallTraceAvailability::Unsupported);
    EXPECT_FALSE(caps.canCreateDump);
    EXPECT_EQ(caps.canTerminate, full.canTerminate);
    EXPECT_EQ(caps.canKill, full.canKill);
    EXPECT_EQ(caps.canStop, full.canStop);
    EXPECT_EQ(caps.canContinue, full.canContinue);
    EXPECT_EQ(caps.canSetPriority, full.canSetPriority);
    EXPECT_EQ(caps.canSetIoPriority, full.canSetIoPriority);
    EXPECT_EQ(caps.canSetRealtimeIoPriority, full.canSetRealtimeIoPriority);
    EXPECT_EQ(caps.canSetAffinity, full.canSetAffinity);
    EXPECT_EQ(caps.canSetSchedPolicy, full.canSetSchedPolicy);
    EXPECT_TRUE(caps.canSetSchedPolicy) << "the helper links only this, and sets a policy (#3086)";

    EXPECT_FALSE(control.launchSyscallTrace(ownTarget()).success);
    const std::stop_source stop;
    const ProcessDumpResult refused = control.createDump(ownTarget(), dir.path, stop.get_token());
    ASSERT_FALSE(refused.has_value());
    EXPECT_EQ(refused.error(), DUMP_UNSUPPORTED_MESSAGE);
}

TEST(LinuxProcessActionsDumpTest, GcoreWritesTheCoreUnderItsFinalName)
{
    const TestSupport::ScopedTempDir work("tasksmack_dump_tools");
    const TestSupport::ScopedTempDir dumps("tasksmack_dump_out");
    // As gcore does: writes "<prefix>.<pid>" ($2 and $3 after -o).
    LinuxProcessActions actions(fakeDumpTools(work.path, "printf 'CORE' > \"$2.$3\"\n"), syscallsWithPtrace(&ptraceAllowed));
    const ProcessTarget self = ownTarget();
    const std::stop_source stop;
    const ProcessDumpResult dump = actions.createDump(self, dumps.path, stop.get_token());
    ASSERT_TRUE(dump.has_value()) << dump.error();

    const std::string name = dump->file.filename().string();
    EXPECT_EQ(dump->file.parent_path(), dumps.path);
    EXPECT_TRUE(name.contains(std::format("_{}_", self.pid))) << name;
    EXPECT_TRUE(name.ends_with(".core")) << name;
    EXPECT_EQ(dump->sizeBytes, 4U);
    EXPECT_FALSE(dump->fromSnapshot);
    EXPECT_FALSE(dump->liveReason.empty());
    EXPECT_EQ(filesIn(dumps.path), (std::vector<std::string>{name})) << "the partial name was renamed away";

    // gcore was asked for the core of this process, under a partial name beside the final one.
    std::ifstream recorded(work.path / "gcore-args.txt");
    std::vector<std::string> args;
    for (std::string line; std::getline(recorded, line);)
    {
        args.push_back(line);
    }
    EXPECT_EQ(args, (std::vector<std::string>{"-o", dump->file.string() + ".partial", std::to_string(self.pid)}));
}

// #2147: the final name is reserved (created, empty) before gcore runs, so two dumps of one process
// started in the same second get different names and never share a ".partial" file.
TEST(LinuxProcessActionsDumpTest, TheFinalNameIsReservedWhileGcoreRuns)
{
    const TestSupport::ScopedTempDir work("tasksmack_dump_reserve_tools");
    const TestSupport::ScopedTempDir dumps("tasksmack_dump_reserve_out");
    // Fails unless the name it will be renamed to is already there ($2 is "<final>.partial").
    LinuxProcessActions actions(fakeDumpTools(work.path, "test -e \"${2%.partial}\" || exit 3\nprintf 'CORE' > \"$2.$3\"\n"),
                                syscallsWithPtrace(&ptraceAllowed));
    const std::stop_source stop;
    const ProcessDumpResult first = actions.createDump(ownTarget(), dumps.path, stop.get_token());
    ASSERT_TRUE(first.has_value()) << first.error();
    const ProcessDumpResult second = actions.createDump(ownTarget(), dumps.path, stop.get_token());
    ASSERT_TRUE(second.has_value()) << second.error();
    EXPECT_NE(first->file, second->file);
    EXPECT_EQ(filesIn(dumps.path).size(), 2U);
}

// #2148: gcore (and the gdb it runs) inherits only stdin, stdout and stderr: a descriptor TaskSmack holds
// open without close-on-exec doesn't pass into it.
TEST(LinuxProcessActionsDumpTest, GcoreInheritsNoneOfTaskSmacksDescriptors)
{
    const TestSupport::ScopedTempDir work("tasksmack_dump_fds_tools");
    const TestSupport::ScopedTempDir dumps("tasksmack_dump_fds_out");
    // Lists its own descriptors into the core it "writes".
    LinuxProcessActions actions(fakeDumpTools(work.path, "ls /proc/$$/fd > \"$2.$3\"\n"), syscallsWithPtrace(&ptraceAllowed));
    const int opened = ::open("/dev/null", O_RDONLY); // no O_CLOEXEC, on purpose
    ASSERT_GE(opened, 0);
    const int leaky = ::fcntl(opened, F_DUPFD, 200); // a number the shell's own won't reach: dash holds its script open as 10
    ::close(opened);
    ASSERT_GE(leaky, 200);
    const std::stop_source stop;
    const ProcessDumpResult dump = actions.createDump(ownTarget(), dumps.path, stop.get_token());
    ::close(leaky);
    ASSERT_TRUE(dump.has_value()) << dump.error();
    std::ifstream listing(dump->file);
    for (std::string fd; listing >> fd;)
    {
        EXPECT_NE(fd, std::to_string(leaky));
    }
}

TEST(LinuxProcessActionsDumpTest, AGcoreThatFailsSaysWhyAndLeavesNothing)
{
    const TestSupport::ScopedTempDir work("tasksmack_dump_fail_tools");
    const TestSupport::ScopedTempDir dumps("tasksmack_dump_fail_out");
    // A partial file, then the error gdb prints when the attach is refused.
    LinuxProcessActions actions(
        fakeDumpTools(work.path, "printf 'PART' > \"$2.$3\"\necho 'ptrace: Operation not permitted.' >&2\nexit 1\n"),
        syscallsWithPtrace(&ptraceAllowed));
    const std::stop_source stop;
    const ProcessDumpResult dump = actions.createDump(ownTarget(), dumps.path, stop.get_token());
    ASSERT_FALSE(dump.has_value());
    EXPECT_TRUE(dump.error().ends_with(": ptrace: Operation not permitted.")) << dump.error();
    EXPECT_TRUE(filesIn(dumps.path).empty()) << "the partial file was deleted";

    // Exit status 0 with no core written is a failure too.
    LinuxProcessActions silent(fakeDumpTools(work.path, "exit 0\n"), syscallsWithPtrace(&ptraceAllowed));
    const ProcessDumpResult none = silent.createDump(ownTarget(), dumps.path, stop.get_token());
    ASSERT_FALSE(none.has_value());
    EXPECT_TRUE(none.error().contains("exit status 0")) << none.error();
}

// #4402: an exception while gcore runs (what it writes on stderr is kept, which allocates) kills its whole group and
// reaps it, as runForOutput() does its child (CommandOutputTest.AnAllocationFailureLeavesNoChildBehind): no gdb is left
// attached to the target, and no zombie behind.
TEST(LinuxProcessActionsDumpTest, AnAllocationFailureLeavesNoToolBehind)
{
#ifdef TASKSMACK_NO_ALLOCATOR_HOOK
    GTEST_SKIP() << TASKSMACK_NO_ALLOCATOR_HOOK;
#else
    const LinuxProcessSyscalls syscalls = realProcessSyscalls();
    const std::vector<std::string> argv{"/bin/sh", "-c", "head -c 200000 /dev/zero >&2; exit 1"};
    const std::stop_source stop;
    int failures = 0;
    // Until the run makes fewer allocations than nth, however many come before the spawn (as root, the environment is
    // copied first, one string per entry): so the ones after it, the guard's, are always reached.
    for (std::int64_t nth = 0;; ++nth)
    {
        bool threw = false;
        {
            const ::TestSupport::FailAllocationAfter failing(nth);
            try
            {
                static_cast<void>(LinuxProcessDetail::runCancellable(syscalls, argv, stop.get_token()));
            }
            catch (const std::bad_alloc&)
            {
                threw = true;
            }
            if (!threw && ::TestSupport::allocationFailurePending())
            {
                break; // the run made fewer than nth allocations: every one has been failed in turn
            }
        }
        if (threw)
        {
            ++failures;
            int status = 0;
            errno = 0;
            EXPECT_EQ(::waitpid(-1, &status, WNOHANG), -1) << "allocation " << nth << " left a child behind";
            EXPECT_EQ(errno, ECHILD) << "allocation " << nth;
        }
    }
    EXPECT_GT(failures, 1) << "the arguments before the spawn, and at least one stderr append after it";
#endif
}

// #4931: a dump that would succeed, with each of its allocations failed in turn. Every throw leaves the dumps folder
// empty, before gcore starts and after it wrote the core alike, and a run that returns a dump left exactly that file.
TEST(LinuxProcessActionsDumpTest, AnAllocationFailureInASuccessfulDumpLeavesNoFileBehind)
{
#ifdef TASKSMACK_NO_ALLOCATOR_HOOK
    GTEST_SKIP() << TASKSMACK_NO_ALLOCATOR_HOOK;
#else
    const TestSupport::ScopedTempDir work("tasksmack_dump_alloc_tools");
    const TestSupport::ScopedTempDir dumps("tasksmack_dump_alloc_out");
    LinuxProcessActions actions(fakeDumpTools(work.path, "printf 'CORE' > \"$2.$3\"\n"), syscallsWithPtrace(&ptraceAllowed));
    const std::stop_source stop;
    int failures = 0;
    for (std::int64_t nth = 0;; ++nth)
    {
        bool threw = false;
        std::optional<ProcessDumpResult> dump;
        {
            const ::TestSupport::FailAllocationAfter failing(nth);
            try
            {
                dump.emplace(actions.createDump(ownTarget(), dumps.path, stop.get_token()));
            }
            catch (const std::bad_alloc&)
            {
                threw = true;
            }
            if (!threw && ::TestSupport::allocationFailurePending())
            {
                break; // the dump made fewer than nth allocations: every one has been failed in turn
            }
        }
        if (threw)
        {
            ++failures;
            EXPECT_EQ(filesIn(dumps.path), std::vector<std::string>{}) << "allocation " << nth << " left files in the dumps folder";
        }
        else if (dump.has_value() && dump->has_value())
        {
            EXPECT_EQ(filesIn(dumps.path), (std::vector<std::string>{(*dump)->file.filename().string()})) << "allocation " << nth;
        }
        std::error_code ec;
        for (const auto& entry : std::filesystem::directory_iterator(dumps.path, ec))
        {
            std::filesystem::remove(entry.path(), ec);
        }
    }
    EXPECT_GT(failures, 1);
#endif
}

TEST(LinuxProcessActionsDumpTest, ACancelledDumpKillsGcoreAndDeletesThePartialFile)
{
    const TestSupport::ScopedTempDir work("tasksmack_dump_cancel_tools");
    const TestSupport::ScopedTempDir dumps("tasksmack_dump_cancel_out");
    // Writes part of the core, then hangs as a long dump would (sleep runs in gcore's process group).
    LinuxProcessActions actions(fakeDumpTools(work.path, "printf 'PART' > \"$2.$3\"\nsleep 30\n"), syscallsWithPtrace(&ptraceAllowed));
    std::stop_source stop;
    std::jthread canceller = cancelOncePartialShows(stop, dumps.path, ownTarget().pid);
    const auto started = std::chrono::steady_clock::now();
    const ProcessDumpResult dump = actions.createDump(ownTarget(), dumps.path, stop.get_token());
    canceller.join();
    ASSERT_FALSE(dump.has_value());
    EXPECT_EQ(dump.error(), "Cancelled; the partial dump file was deleted");
    EXPECT_LT(std::chrono::steady_clock::now() - started, std::chrono::seconds(20)) << "didn't wait for the sleep";
    EXPECT_TRUE(filesIn(dumps.path).empty());
}

/// A fake gcore's first lines: the target stopped as gdb's attach stops it, and waited for until it has taken the stop,
/// as gdb waits for it before going on (#5189). Without the wait, a dump ended in the moment between the SIGSTOP and the
/// target taking it finds the target still running, and it stops a moment later: real gdb's window is that short.
constexpr std::string_view STOP_TARGET_AS_GDB_DOES =
    "kill -STOP \"$3\"\nuntil grep -q '^State:[[:space:]]*[Tt]' \"/proc/$3/status\"; do sleep 0.01; done\n";

// #4402 (the #4926 review): an exception while gcore runs puts the target back as a cancel does. One the dump left
// stopped (gdb's attach stop, here sent by the fake gcore itself) is woken before the exception goes on.
TEST(LinuxProcessActionsDumpTest, AnAllocationFailureWhileGcoreRunsWakesTheTarget)
{
#ifdef TASKSMACK_NO_ALLOCATOR_HOOK
    GTEST_SKIP() << TASKSMACK_NO_ALLOCATOR_HOOK;
#else
    const SleepingChild child;
    ASSERT_TRUE(child.started());
    const std::int32_t pid = child.target().pid;
    const TestSupport::ScopedTempDir work("tasksmack_dump_oom_tools");
    const TestSupport::ScopedTempDir dumps("tasksmack_dump_oom_out");
    // Stops the target and marks that it has taken the stop, then writes enough on stderr that the kept text grows
    // (allocates) while it runs, and marks that it got to the end.
    const std::filesystem::path stoppedMark = work.path / "gcore-stopped";
    const std::filesystem::path finishedMark = work.path / "gcore-finished";
    LinuxProcessActions actions(fakeDumpTools(work.path,
                                              std::format("{}: > '{}'\nhead -c 200000 /dev/zero >&2\n: > '{}'\nexit 1\n",
                                                          STOP_TARGET_AS_GDB_DOES,
                                                          stoppedMark.string(),
                                                          finishedMark.string())),
                                syscallsWithPtrace(&ptraceAllowed));
    const auto stopped = [pid]
    {
        std::ifstream stat(std::format("/proc/{}/stat", pid));
        const std::string line((std::istreambuf_iterator<char>(stat)), std::istreambuf_iterator<char>());
        return LinuxCoreDump::isStoppedState(LinuxCoreDump::stateFromStat(line).value_or('?'));
    };
    // Whether the fake gcore was still running, with the target stopped, when the allocation failed: past the stop (the
    // target has taken it) but not finished. A throw before then is no test of the wake: one in the moment between the
    // SIGSTOP and the target taking it is real gdb's window too (#5189). Nor is one after it exits on its own, when the
    // stop is the fake's alone (a real gdb's detach would have undone its own).
    const auto gcoreWasRunning = [&stoppedMark, &finishedMark]
    {
        std::error_code ec;
        return std::filesystem::exists(stoppedMark, ec) && !std::filesystem::exists(finishedMark, ec);
    };
    const std::stop_source stop;
    int failures = 0;
    int failuresWhileGcoreRan = 0;
    // What the last dump that didn't throw said. One that fails early, before gcore starts, ends the sweep too soon.
    std::string lastResult = "no dump returned";
    for (std::int64_t nth = 0;; ++nth)
    {
        bool threw = false;
        {
            const ::TestSupport::FailAllocationAfter failing(nth);
            try
            {
                ProcessDumpResult dump = actions.createDump(child.target(), dumps.path, stop.get_token());
                lastResult = dump.has_value() ? std::string() : std::move(dump).error(); // neither allocates
            }
            catch (const std::bad_alloc&)
            {
                threw = true;
            }
            if (!threw && ::TestSupport::allocationFailurePending())
            {
                break; // the dump made fewer than nth allocations: every one has been failed in turn
            }
        }
        if (threw)
        {
            ++failures;
            // Neither the reserved name nor gdb's working file stays behind (#4931); a dump that succeeds is swept by
            // AnAllocationFailureInASuccessfulDumpLeavesNoFileBehind
            EXPECT_TRUE(filesIn(dumps.path).empty()) << "allocation " << nth << " left files in the dumps folder";
            if (gcoreWasRunning())
            {
                ++failuresWhileGcoreRan;
                EXPECT_FALSE(stopped()) << "allocation " << nth << " left the target stopped";
            }
        }
        // A gcore that failed on its own leaves the fake's stop in place (gdb's own would be undone by its detach): woken
        // here, so each run starts from a running target.
        ::kill(pid, SIGCONT);
        for (int wait = 0; wait < 100 && stopped(); ++wait)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        // And from an empty folder, should a run leave a file there after all (the check above fails then): enough of
        // those would use up every name, so no later run would reach gcore at all.
        std::error_code ec;
        for (const auto& entry : std::filesystem::directory_iterator(dumps.path, ec))
        {
            std::filesystem::remove(entry.path(), ec);
        }
        std::filesystem::remove(work.path / "gcore-args.txt", ec);
        std::filesystem::remove(stoppedMark, ec);
        std::filesystem::remove(finishedMark, ec);
    }
    EXPECT_GT(failures, 1);
    EXPECT_GT(failuresWhileGcoreRan, 0) << "at least one allocation failed while gcore ran, after its stop. " << failures
                                        << " allocations failed in all; the dump that ended the sweep said: " << lastResult;
#endif
}

// #2122: a cancelled dump wakes a target that was running before and that the dump left stopped (gdb's
// attach stop, here sent by the fake gcore itself).
TEST(LinuxProcessActionsDumpTest, ACancelledDumpWakesATargetItLeftStopped)
{
    const SleepingChild child;
    ASSERT_TRUE(child.started());
    const TestSupport::ScopedTempDir work("tasksmack_dump_wake_tools");
    const TestSupport::ScopedTempDir dumps("tasksmack_dump_wake_out");
    LinuxProcessActions actions(fakeDumpTools(work.path, std::format("{}printf 'PART' > \"$2.$3\"\nsleep 30\n", STOP_TARGET_AS_GDB_DOES)),
                                syscallsWithPtrace(&ptraceAllowed));
    const auto stateOf = [pid = child.target().pid]
    {
        std::ifstream stat(std::format("/proc/{}/stat", pid));
        const std::string line((std::istreambuf_iterator<char>(stat)), std::istreambuf_iterator<char>());
        return LinuxCoreDump::stateFromStat(line).value_or('?');
    };
    std::stop_source stop;
    // Not before the partial file shows (#2479): the reserved name shows at once, before the SIGSTOP.
    std::jthread canceller = cancelOncePartialShows(stop, dumps.path, child.target().pid);
    const ProcessDumpResult dump = actions.createDump(child.target(), dumps.path, stop.get_token());
    canceller.join();
    ASSERT_FALSE(dump.has_value());
    EXPECT_EQ(dump.error(), "Cancelled; the partial dump file was deleted");
    EXPECT_FALSE(LinuxCoreDump::isStoppedState(stateOf())) << "state " << stateOf();
}

/// A thread that requests @p stop once @p mark exists (or after ten seconds), and records when in @p cancelledAt: for a
/// fake gcore that writes the mark only once it is ready to be cancelled (#5273 review: the partial file is made before
/// gcore starts, so it shows too soon for a test of how gcore's group is ended).
[[nodiscard]] std::jthread
cancelOnceMarkShows(std::stop_source& stop, const std::filesystem::path& mark, std::chrono::steady_clock::time_point& cancelledAt)
{
    return std::jthread(
        [&stop, mark, &cancelledAt]
        {
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
            std::error_code ec;
            while (!std::filesystem::exists(mark, ec) && std::chrono::steady_clock::now() < deadline)
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
            cancelledAt = std::chrono::steady_clock::now();
            stop.request_stop();
        });
}

/// Whether process @p pid is stopped, from its /proc/<pid>/stat.
[[nodiscard]] bool processStopped(std::int32_t pid)
{
    std::ifstream stat(std::format("/proc/{}/stat", pid));
    const std::string line((std::istreambuf_iterator<char>(stat)), std::istreambuf_iterator<char>());
    return LinuxCoreDump::isStoppedState(LinuxCoreDump::stateFromStat(line).value_or('?'));
}

// #5201: a cancel asks gcore's group to end first, so gdb can detach and put the target back itself, instead of being
// killed while attached. This fake does what gdb's SIGTERM handler does: wakes the target and exits.
TEST(LinuxProcessActionsDumpTest, ACancelledDumpLetsGcoreEndOnSigtermFirst)
{
    const SleepingChild child;
    ASSERT_TRUE(child.started());
    const TestSupport::ScopedTempDir work("tasksmack_dump_term_tools");
    const TestSupport::ScopedTempDir dumps("tasksmack_dump_term_out");
    const std::filesystem::path ready = work.path / "gcore-ready";
    const std::filesystem::path termed = work.path / "gcore-termed";
    // The trap first, then the stop, then the mark: cancelled only once all three are in place. The sleep runs in the
    // background so the trap runs at once, not after it.
    LinuxProcessActions actions(
        fakeDumpTools(work.path,
                      std::format("trap 'kill -CONT \"$3\"; : > \"{}\"; exit 1' TERM\n{}printf 'PART' > \"$2.$3\"\n: > \"{}\"\nsleep 30 "
                                  "&\nwait $!\n",
                                  termed.string(),
                                  STOP_TARGET_AS_GDB_DOES,
                                  ready.string())),
        syscallsWithPtrace(&ptraceAllowed));
    std::stop_source stop;
    std::chrono::steady_clock::time_point cancelledAt{};
    std::jthread canceller = cancelOnceMarkShows(stop, ready, cancelledAt);
    const ProcessDumpResult dump = actions.createDump(child.target(), dumps.path, stop.get_token());
    const auto ended = std::chrono::steady_clock::now();
    canceller.join();
    ASSERT_TRUE(std::filesystem::exists(ready)) << "the fake gcore never got ready";
    ASSERT_FALSE(dump.has_value());
    EXPECT_EQ(dump.error(), "Cancelled; the partial dump file was deleted");
    EXPECT_TRUE(std::filesystem::exists(termed)) << "gcore was killed without being asked to end";
    EXPECT_LT(ended - cancelledAt, std::chrono::milliseconds(LinuxCoreDump::GCORE_TERM_GRACE_MS))
        << "the group ended on SIGTERM, so the grace isn't waited out";
    EXPECT_FALSE(processStopped(child.target().pid));
    EXPECT_TRUE(filesIn(dumps.path).empty());
}

// #5201: a gcore (or gdb) that doesn't end on SIGTERM is killed once the grace is over, not before and not much after,
// and the wake still puts the target back.
TEST(LinuxProcessActionsDumpTest, AGcoreThatIgnoresSigtermIsKilledAfterTheGraceAndTheTargetWoken)
{
    const SleepingChild child;
    ASSERT_TRUE(child.started());
    const TestSupport::ScopedTempDir work("tasksmack_dump_noterm_tools");
    const TestSupport::ScopedTempDir dumps("tasksmack_dump_noterm_out");
    const std::filesystem::path ready = work.path / "gcore-ready";
    // Ignored, and so ignored by the sleep it runs too: the whole group outlives SIGTERM. Ready once the target has
    // taken the stop.
    LinuxProcessActions actions(
        fakeDumpTools(
            work.path,
            std::format("trap '' TERM\n{}printf 'PART' > \"$2.$3\"\n: > \"{}\"\nsleep 30\n", STOP_TARGET_AS_GDB_DOES, ready.string())),
        syscallsWithPtrace(&ptraceAllowed));
    std::stop_source stop;
    std::chrono::steady_clock::time_point cancelledAt{};
    std::jthread canceller = cancelOnceMarkShows(stop, ready, cancelledAt);
    const ProcessDumpResult dump = actions.createDump(child.target(), dumps.path, stop.get_token());
    const auto ended = std::chrono::steady_clock::now();
    canceller.join();
    ASSERT_TRUE(std::filesystem::exists(ready)) << "the fake gcore never got ready";
    ASSERT_FALSE(dump.has_value());
    EXPECT_EQ(dump.error(), "Cancelled; the partial dump file was deleted");
    // Not killed at once (the grace is waited out), and not left to the fake's 30 s sleep either (SIGKILL came). A grace
    // too short to measure would let an immediate SIGKILL pass.
    static_assert(LinuxCoreDump::GCORE_TERM_GRACE_MS >= 500);
    EXPECT_GE(ended - cancelledAt, std::chrono::milliseconds(LinuxCoreDump::GCORE_TERM_GRACE_MS));
    EXPECT_LT(ended - cancelledAt, std::chrono::seconds(15));
    EXPECT_FALSE(processStopped(child.target().pid));
    EXPECT_TRUE(filesIn(dumps.path).empty());
}

// #5201: the group scan the grace waits on sees this test's own group, and no members in a group that doesn't exist.
TEST(PosixChildGuardTest, GroupHasRunningMemberSeesARunningGroupAndNotAMissingOne)
{
    EXPECT_TRUE(Platform::Posix::groupHasRunningMember(::getpgrp()));
    EXPECT_FALSE(Platform::Posix::groupHasRunningMember(0x3FFFFFF0));
}

/// The tool path the last ptrace check was asked about, by ptraceAllowedRecordingTool.
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables) - a plain function pointer hook can't capture
std::string g_PtraceCheckedTool;

/// ptraceAllowed, recording which tool's privilege was asked about in g_PtraceCheckedTool.
SyscallTrace::PtraceContext ptraceAllowedRecordingTool(std::int32_t pid, const std::string& toolPath)
{
    g_PtraceCheckedTool = toolPath;
    return ptraceAllowed(pid, toolPath);
}

// #2148 (#2479): gcore is a script, and a file capability on a script is never applied, so createDump must
// ask whether the gdb beside it may attach, not the gcore script itself.
TEST(LinuxProcessActionsDumpTest, ThePtraceCheckIsForTheGdbGcoreRuns)
{
    const TestSupport::ScopedTempDir work("tasksmack_dump_gdb_tools");
    const TestSupport::ScopedTempDir dumps("tasksmack_dump_gdb_out");
    const SyscallTrace::Tools tools = fakeDumpTools(work.path, "printf 'CORE' > \"$2.$3\"\n");
    LinuxProcessActions actions(tools, syscallsWithPtrace(&ptraceAllowedRecordingTool));
    g_PtraceCheckedTool.clear();
    const std::stop_source stop;
    const ProcessDumpResult dump = actions.createDump(ownTarget(), dumps.path, stop.get_token());
    ASSERT_TRUE(dump.has_value()) << dump.error();
    EXPECT_EQ(g_PtraceCheckedTool, (work.path / "gdb").string());
    EXPECT_NE(g_PtraceCheckedTool, tools.coreDumperPath);
}

/// The child the last waitpid was asked about, by waitPidFailingOnce: gcore, which leads its process group.
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables) - a plain function pointer hook can't capture
pid_t g_WaitedChild = -1;
/// Whether waitPidFailingOnce has failed yet.
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables) - a plain function pointer hook can't capture
bool g_WaitFailed = false;

/// waitpid() that fails once with ECHILD, as if the child were lost to another reaper, then is the real one.
pid_t waitPidFailingOnce(pid_t pid, int* status, int options)
{
    g_WaitedChild = pid;
    if (!g_WaitFailed)
    {
        g_WaitFailed = true;
        errno = ECHILD;
        return -1;
    }
    return ::waitpid(pid, status, options);
}

// #2148 (#2479): when waiting on gcore fails, its process group (gcore and the gdb it runs, maybe attached to
// the target) is killed and reaped, not left running.
TEST(LinuxProcessActionsDumpTest, AFailedWaitOnGcoreStillKillsItsProcessGroup)
{
    const TestSupport::ScopedTempDir work("tasksmack_dump_wait_tools");
    const TestSupport::ScopedTempDir dumps("tasksmack_dump_wait_out");
    LinuxProcessSyscalls syscalls = syscallsWithPtrace(&ptraceAllowed);
    syscalls.waitPid = &waitPidFailingOnce;
    g_WaitedChild = -1;
    g_WaitFailed = false;
    // Hangs as a long dump would; exec, so the group is that one process, which only this test can reap.
    LinuxProcessActions actions(fakeDumpTools(work.path, "exec sleep 30\n"), syscalls);
    const std::stop_source stop;
    const ProcessDumpResult dump = actions.createDump(ownTarget(), dumps.path, stop.get_token());
    EXPECT_FALSE(dump.has_value());
    ASSERT_TRUE(g_WaitFailed);
    ASSERT_GT(g_WaitedChild, 0);
    errno = 0;
    const bool groupGone = ::kill(-g_WaitedChild, 0) != 0 && errno == ESRCH;
    EXPECT_TRUE(groupGone) << "gcore's process group " << g_WaitedChild << " is still there";
    if (!groupGone)
    {
        ::kill(-g_WaitedChild, SIGKILL);
        ::waitpid(g_WaitedChild, nullptr, 0);
    }
    EXPECT_TRUE(filesIn(dumps.path).empty());
}

TEST(LinuxProcessActionsDumpTest, ADumpPtraceWouldRefuseIsRefusedBeforeGcoreRuns)
{
    const TestSupport::ScopedTempDir work("tasksmack_dump_refused_tools");
    const TestSupport::ScopedTempDir dumps("tasksmack_dump_refused_out");
    LinuxProcessActions actions(fakeDumpTools(work.path, "exit 0\n"), syscallsWithPtrace(&ptraceDescendantsOnly));
    const std::stop_source stop;
    const ProcessDumpResult dump = actions.createDump(ownTarget(), dumps.path, stop.get_token());
    ASSERT_FALSE(dump.has_value());
    EXPECT_TRUE(dump.error().contains("so gcore cannot attach to process")) << dump.error();
    EXPECT_FALSE(std::filesystem::exists(work.path / "gcore-args.txt")) << "gcore never ran";
}

TEST(LinuxProcessActionsDumpTest, ADumpIsRefusedForAnInvalidTargetOrAMissingFolder)
{
    const TestSupport::ScopedTempDir work("tasksmack_dump_bad_tools");
    LinuxProcessActions actions(fakeDumpTools(work.path, "exit 0\n"), syscallsWithPtrace(&ptraceAllowed));
    const std::stop_source stop;
    const ProcessDumpResult invalid = actions.createDump({.pid = 0, .startTimeTicks = 1}, work.path, stop.get_token());
    ASSERT_FALSE(invalid.has_value());
    EXPECT_EQ(invalid.error(), "Invalid PID");

    ProcessTarget reused = ownTarget();
    reused.startTimeTicks += 1;
    const ProcessDumpResult other = actions.createDump(reused, work.path, stop.get_token());
    ASSERT_FALSE(other.has_value());
    EXPECT_TRUE(other.error().contains("different process")) << other.error();

    const ProcessDumpResult nowhere = actions.createDump(ownTarget(), work.path / "missing", stop.get_token());
    ASSERT_FALSE(nowhere.has_value());
    EXPECT_TRUE(nowhere.error().contains("doesn't exist")) << nowhere.error();
    EXPECT_FALSE(std::filesystem::exists(work.path / "gcore-args.txt")) << "gcore never ran";
}

TEST(LinuxProcessActionsDumpTest, DumpSpaceReadsTheFolderAndTheProcess)
{
    // The confirm's free-space check (#2001): this process has anonymous memory, and the temp folder free space.
    const TestSupport::ScopedTempDir dumps("tasksmack_dump_space");
    LinuxProcessActions actions(SyscallTrace::Tools{});
    const DumpSpace space = actions.dumpSpace(ownTarget(), dumps.path);
    EXPECT_GT(space.freeBytes.value_or(0), 0U);
    EXPECT_GT(space.processBytes.value_or(0), 0U);

    // Not the target any more: its memory isn't counted. No folder: no free space.
    ProcessTarget reused = ownTarget();
    reused.startTimeTicks += 1;
    EXPECT_EQ(actions.dumpSpace(reused, dumps.path).processBytes, std::nullopt);
    EXPECT_EQ(actions.dumpSpace(ownTarget(), {}).freeBytes, std::nullopt);
    EXPECT_EQ(actions.dumpSpace(ownTarget(), dumps.path / "missing").freeBytes, std::nullopt);
}

// #4761: the confirm's hint. A folder on a drive that keeps permissions (the temp folder) needs none; WSL's Windows drive
// (9p drvfs, where chmod does nothing) gets MayIgnorePermissions, checked where such a drive is mounted.
TEST(LinuxProcessActionsDumpTest, AFolderOnADriveThatMayIgnorePermissionsIsHintedNotRefused)
{
    if (::geteuid() == 0)
    {
        GTEST_SKIP() << "root refuses such a folder before the dump; the hint is a normal session's";
    }
    const TestSupport::ScopedTempDir dumps("tasksmack_dump_folder_access");
    LinuxProcessActions actions(SyscallTrace::Tools{});
    struct statfs stats{};
    ASSERT_EQ(::statfs(dumps.path.c_str(), &stats), 0);
    const DumpFolderAccess expected = LinuxCoreDump::mayIgnorePermissions(static_cast<std::uint64_t>(stats.f_type))
                                        ? DumpFolderAccess::MayIgnorePermissions
                                        : DumpFolderAccess::NotChecked;
    EXPECT_EQ(actions.dumpFolderAccess(dumps.path).access, expected);
    EXPECT_EQ(actions.dumpFolderAccess(dumps.path / "missing").access, DumpFolderAccess::NotChecked) << "unreadable: no hint";
    if (struct statfs windowsDrive{}; ::statfs("/mnt/c", &windowsDrive) == 0 && windowsDrive.f_type == 0x01021997)
    {
        EXPECT_EQ(actions.dumpFolderAccess("/mnt/c").access, DumpFolderAccess::MayIgnorePermissions);
    }
}

// ============================================================================
// Kernel failures, through LinuxProcessActions' syscall table (#1548)
// ============================================================================
// The actions still check the target's start time against the real /proc, so these aim at this test
// process; the fake calls answer for the kernel, so nothing is ever actually signalled or reniced.

/// What the fake system calls do, and what they were asked.
struct FaultPlan
{
    int openErrno = 0;                     ///< pidfd_open fails with this, when set
    int sendErrno = 0;                     ///< pidfd_send_signal fails with this, when set
    int pollEintrs = 0;                    ///< poll() is interrupted this many times first
    int pollErrno = 0;                     ///< then fails with this, when set
    int pollResult = 0;                    ///< else 1 (the process exited) or 0
    int setErrno = 0;                      ///< setpriority / ioprio_set / sched_setaffinity fail with this, when set
    std::vector<std::size_t> lastAffinity; ///< The CPUs the last sched_setaffinity was given
    int ioprioGetValue = 0;                ///< ioprio_get returns this
    int ioprioGetErrno = 0;                ///< or fails with this, when set
    int sendCalls = 0;
    int lastSignal = 0;
    int setCalls = 0;
    int lastSetValue = 0;            ///< What the last setpriority / ioprio_set was given
    std::function<void()> duringSet; ///< Run once inside the next setpriority / ioprio_set (#3330)
    int pollCalls = 0;
    int schedulerNow = 0;                    ///< What sched_getscheduler returns (#3086): a policy, SCHED_RESET_ON_FORK, or -1 (fails)
    std::function<int(id_t)> schedulerByTid; ///< Or, when set, what it returns for each thread
    int lastSetPriority = -1;                ///< The sched_priority the last sched_setscheduler was given (#3219)
};

FaultPlan& plan()
{
    static FaultPlan state;
    return state;
}

int fail(int err)
{
    errno = err;
    return -1;
}

int fakePidfdOpen(pid_t /*pid*/)
{
    // A real descriptor, so the action's FdGuard closes something that is ours.
    // POSIX open() is variadic by definition
    return plan().openErrno != 0 ? fail(plan().openErrno) : ::open("/dev/null", O_RDONLY | O_CLOEXEC);
}

int fakePidfdSendSignal(int /*pidfd*/, int signal)
{
    ++plan().sendCalls;
    plan().lastSignal = signal;
    return plan().sendErrno != 0 ? fail(plan().sendErrno) : 0;
}

int fakePollPidfd(int /*pidfd*/)
{
    ++plan().pollCalls;
    if (plan().pollEintrs > 0)
    {
        --plan().pollEintrs;
        return fail(EINTR);
    }
    return plan().pollErrno != 0 ? fail(plan().pollErrno) : plan().pollResult;
}

int fakeSet(id_t /*tid*/, int value)
{
    ++plan().setCalls;
    plan().lastSetValue = value;
    if (const std::function<void()> during = std::exchange(plan().duringSet, nullptr); during)
    {
        during();
    }
    return plan().setErrno != 0 ? fail(plan().setErrno) : 0;
}

int fakeSetAffinity(id_t /*tid*/, std::size_t setSize, const cpu_set_t* set)
{
    ++plan().setCalls;
    plan().lastAffinity.clear();
    for (std::size_t cpu = 0; cpu < setSize * 8; ++cpu)
    {
        if (CPU_ISSET_S(cpu, setSize, set))
        {
            plan().lastAffinity.push_back(cpu);
        }
    }
    return plan().setErrno != 0 ? fail(plan().setErrno) : 0;
}

int fakeSetScheduler(id_t tid, int policy, int priority)
{
    plan().lastSetPriority = priority;
    return fakeSet(tid, policy);
}

int fakeGetScheduler(id_t tid)
{
    if (plan().schedulerByTid)
    {
        return plan().schedulerByTid(tid);
    }
    return plan().schedulerNow < 0 ? fail(ESRCH) : plan().schedulerNow;
}

int fakeIoprioGet(pid_t /*pid*/)
{
    return plan().ioprioGetErrno != 0 ? fail(plan().ioprioGetErrno) : plan().ioprioGetValue;
}

class LinuxProcessActionsFaultTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        plan() = FaultPlan{};
    }

    LinuxProcessActions m_Actions{SyscallTrace::Tools{},
                                  LinuxProcessSyscalls{.pidfdOpen = &fakePidfdOpen,
                                                       .pidfdSendSignal = &fakePidfdSendSignal,
                                                       .pollPidfd = &fakePollPidfd,
                                                       .setPriority = &fakeSet,
                                                       .ioprioSet = &fakeSet,
                                                       .ioprioGet = &fakeIoprioGet,
                                                       .setAffinity = &fakeSetAffinity,
                                                       .setScheduler = &fakeSetScheduler,
                                                       .getScheduler = &fakeGetScheduler}};
};

TEST_F(LinuxProcessActionsFaultTest, SignalsGoThroughThePidfd)
{
    EXPECT_TRUE(m_Actions.terminate(ownTarget()).success);
    EXPECT_EQ(plan().lastSignal, SIGTERM);
    EXPECT_TRUE(m_Actions.kill(ownTarget()).success);
    EXPECT_EQ(plan().lastSignal, SIGKILL);
    // Not this process: it is never suspended, even through fake system calls (#2641).
    const SleepingChild other;
    ASSERT_TRUE(other.started());
    EXPECT_TRUE(m_Actions.stop(other.target()).success);
    EXPECT_EQ(plan().lastSignal, SIGSTOP);
    EXPECT_TRUE(m_Actions.resume(ownTarget()).success);
    EXPECT_EQ(plan().lastSignal, SIGCONT);
    EXPECT_EQ(plan().sendCalls, 4);
}

// #1483 (#2479): with CAP_SYS_NICE but not CAP_KILL, signal 0 to another user's process fails with EPERM,
// so the priority actions must confirm the target through the pidfd's poll, never a signal.
TEST_F(LinuxProcessActionsFaultTest, PriorityChangesNeverNeedASignalToConfirmTheTarget)
{
    plan().sendErrno = EPERM;
    plan().pollResult = 0; // still running
    const ProcessActionResult priority = m_Actions.setPriority(ownTarget(), 5);
    EXPECT_TRUE(priority.success) << priority.errorMessage;
    const ProcessActionResult ioPriority = m_Actions.setIoPriority(ownTarget(), IoPriorityClass::BestEffort, 4);
    EXPECT_TRUE(ioPriority.success) << ioPriority.errorMessage;
    EXPECT_EQ(plan().sendCalls, 0);
    EXPECT_GE(plan().pollCalls, 2);
}

TEST_F(LinuxProcessActionsFaultTest, WithoutPidfdsEveryActionIsRefused)
{
    // ENOSYS: a kernel before 5.3. EPERM/EACCES: a seccomp filter, not "another user".
    for (const int err : {ENOSYS, EPERM, EACCES})
    {
        plan().openErrno = err;
        const ProcessActionResult kill = m_Actions.kill(ownTarget());
        EXPECT_FALSE(kill.success);
        EXPECT_TRUE(kill.errorMessage.contains("pidfd")) << kill.errorMessage;
        EXPECT_FALSE(m_Actions.setPriority(ownTarget(), 5).success);
        EXPECT_FALSE(m_Actions.setIoPriority(ownTarget(), IoPriorityClass::BestEffort, 4).success);
        EXPECT_FALSE(m_Actions.getIoPriority(ownTarget()).has_value());
    }
    EXPECT_EQ(plan().sendCalls, 0); // Never sent to the bare PID instead
    EXPECT_EQ(plan().setCalls, 0);
}

TEST_F(LinuxProcessActionsFaultTest, AProcessGoneBeforeThePidfdOpensIsNotFound)
{
    plan().openErrno = ESRCH;
    EXPECT_EQ(m_Actions.kill(ownTarget()).errorMessage, "Process not found - may have already exited");
}

TEST_F(LinuxProcessActionsFaultTest, ASignalTheKernelRefusesSaysWhy)
{
    plan().sendErrno = ESRCH;
    EXPECT_EQ(m_Actions.terminate(ownTarget()).errorMessage, "Process not found - may have already exited");
    plan().sendErrno = EPERM;
    const std::string refused = m_Actions.kill(ownTarget()).errorMessage;
    EXPECT_TRUE(refused.starts_with("Permission denied - process belongs to another user")) << refused;
    // #3768: not run as root, it says what can do it, no helper since #3580; as root (the CI root pass) it says nothing more.
    EXPECT_EQ(refused.ends_with(" (TaskSmack (Administrator) can do this)"), ::geteuid() != 0) << refused;
    plan().sendErrno = EINVAL;
    const SleepingChild other; // not this process, which is never suspended (#2641)
    ASSERT_TRUE(other.started());
    EXPECT_EQ(m_Actions.stop(other.target()).errorMessage, "Invalid signal");
    // Anything else: the system's own words for it.
    plan().sendErrno = EIO;
    EXPECT_EQ(m_Actions.resume(ownTarget()).errorMessage, std::system_category().message(EIO));
}

TEST_F(LinuxProcessActionsFaultTest, AProcessWhoseStartTimeCantBeReadIsNotFound)
{
    // The pidfd opens (the fake's), but there is no /proc/<pid>/stat to confirm the start time against
    // (#1395): the PID is above any pid_max.
    const ProcessTarget gone{.pid = 0x3FFFFFFF, .startTimeTicks = 12345};
    EXPECT_EQ(m_Actions.kill(gone).errorMessage, "Process not found - may have already exited");
    EXPECT_EQ(plan().sendCalls, 0);
}

/// How many descriptors this process has open now (the listing's own included, the same each time).
[[nodiscard]] std::size_t openDescriptorCount()
{
    std::size_t count = 0;
    std::error_code ec;
    for (std::filesystem::directory_iterator entry("/proc/self/fd", ec), end; !ec && entry != end; entry.increment(ec))
    {
        ++count;
    }
    return count;
}

// #4401: the one open-then-verify every action uses. The pidfd comes first, then the identity check; each refusal says
// why, and the descriptor is owned from the start, so neither refusal leaks it.
TEST_F(LinuxProcessActionsFaultTest, OpenVerifiedTargetOpensThePidfdThenChecksTheTarget)
{
    const LinuxProcessSyscalls syscalls{.pidfdOpen = &fakePidfdOpen};
    const std::size_t before = openDescriptorCount();

    plan().openErrno = ENOSYS;
    const auto noPidfd = LinuxProcessDetail::openVerifiedTarget(syscalls, ownTarget());
    ASSERT_FALSE(noPidfd.has_value());
    EXPECT_TRUE(noPidfd.error().errorMessage.contains("pidfd")) << noPidfd.error().errorMessage;

    // The pidfd opens (the fake's /dev/null), but the PID is above any pid_max: not the target, and closed again.
    plan().openErrno = 0;
    const auto notTarget = LinuxProcessDetail::openVerifiedTarget(syscalls, ProcessTarget{.pid = 0x3FFFFFFF, .startTimeTicks = 12345});
    ASSERT_FALSE(notTarget.has_value());
    EXPECT_EQ(notTarget.error().errorMessage, "Process not found - may have already exited");
    EXPECT_EQ(openDescriptorCount(), before) << "the refused pidfd was closed";

    const auto verified = LinuxProcessDetail::openVerifiedTarget(syscalls, ownTarget());
    ASSERT_TRUE(verified.has_value()) << verified.error().errorMessage;
    EXPECT_TRUE(verified->valid());
}

TEST_F(LinuxProcessActionsFaultTest, AnIoPriorityClassOutOfRangeIsRefused)
{
    // Out of range on purpose: the guard against a class no enumerator names is what is under test.
    // NOLINTNEXTLINE(clang-analyzer-optin.core.EnumCastOutOfRange)
    const auto outOfRange = static_cast<IoPriorityClass>(200);
    const ProcessActionResult result = m_Actions.setIoPriority(ownTarget(), outOfRange, 0);
    EXPECT_FALSE(result.success);
    EXPECT_EQ(result.errorMessage, "Invalid I/O priority class");
    EXPECT_EQ(plan().setCalls, 0);

    // Windows' hint (#3362), which the broker protocol carries since v18, isn't a Linux class.
    const ProcessActionResult hint = m_Actions.setIoPriority(ownTarget(), IoPriorityClass::WindowsHint, 1);
    EXPECT_FALSE(hint.success);
    EXPECT_EQ(hint.errorMessage, "Invalid I/O priority class");
    EXPECT_EQ(plan().setCalls, 0);
}

TEST_F(LinuxProcessActionsFaultTest, ATraceWithoutAPidfdIsRefusedBeforeAnythingOpens)
{
    const TestSupport::ScopedTempDir dir("tasksmack_trace_nopidfd");
    LinuxProcessActions actions(fakeTraceTools(dir.path),
                                LinuxProcessSyscalls{.pidfdOpen = &fakePidfdOpen,
                                                     .pidfdSendSignal = &fakePidfdSendSignal,
                                                     .pollPidfd = &fakePollPidfd,
                                                     .setPriority = &fakeSet,
                                                     .ioprioSet = &fakeSet,
                                                     .ioprioGet = &fakeIoprioGet});
    plan().openErrno = ESRCH;
    EXPECT_EQ(actions.launchSyscallTrace(ownTarget()).errorMessage, "Process not found - may have already exited");
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    EXPECT_FALSE(std::filesystem::exists(dir.path / "argv.txt"));
}

TEST_F(LinuxProcessActionsFaultTest, PriorityReachesEveryThreadAndIsConfirmed)
{
    EXPECT_TRUE(m_Actions.setPriority(ownTarget(), 5).success);
    EXPECT_GE(plan().setCalls, 1); // One per thread of this process
    EXPECT_EQ(plan().pollCalls, 1);
    EXPECT_TRUE(m_Actions.setIoPriority(ownTarget(), IoPriorityClass::Idle, 0).success);
}

TEST_F(LinuxProcessActionsFaultTest, ATargetThatExitedDuringTheChangeIsReported)
{
    plan().pollResult = 1;
    const ProcessActionResult result = m_Actions.setPriority(ownTarget(), 5);
    EXPECT_FALSE(result.success);
    EXPECT_TRUE(result.errorMessage.contains("exited while its priority was being changed")) << result.errorMessage;
    const ProcessActionResult io = m_Actions.setIoPriority(ownTarget(), IoPriorityClass::BestEffort, 2);
    EXPECT_TRUE(io.errorMessage.contains("exited while its I/O priority was being changed")) << io.errorMessage;
}

TEST_F(LinuxProcessActionsFaultTest, AConfirmationThatFailsLeavesTheChangeUnconfirmed)
{
    plan().pollErrno = EBADF;
    const ProcessActionResult result = m_Actions.setPriority(ownTarget(), 5);
    EXPECT_FALSE(result.success);
    EXPECT_TRUE(result.errorMessage.contains("could not be confirmed")) << result.errorMessage;
}

TEST_F(LinuxProcessActionsFaultTest, AnInterruptedConfirmationIsRetried)
{
    plan().pollEintrs = 2;
    EXPECT_TRUE(m_Actions.setPriority(ownTarget(), 5).success);
    EXPECT_EQ(plan().pollCalls, 3);
}

TEST_F(LinuxProcessActionsFaultTest, APriorityTheKernelRefusesIsAnError)
{
    plan().setErrno = EPERM;
    const ProcessActionResult nice = m_Actions.setPriority(ownTarget(), -5);
    EXPECT_FALSE(nice.success);
    EXPECT_FALSE(nice.errorMessage.empty());
    plan().setErrno = EINVAL;
    EXPECT_FALSE(m_Actions.setIoPriority(ownTarget(), IoPriorityClass::BestEffort, 2).success);
}

TEST_F(LinuxProcessActionsFaultTest, ReadingTheIoPriority)
{
    plan().ioprioGetValue = IoPrio::encode({.ioClass = IoPriorityClass::BestEffort, .level = 4});
    const IoPriorityReadResult read = m_Actions.getIoPriority(ownTarget());
    ASSERT_TRUE(read.has_value());
    EXPECT_EQ(read.value_or(IoPriority{}).ioClass, IoPriorityClass::BestEffort);
    EXPECT_EQ(read.value_or(IoPriority{}).level, 4);

    plan().ioprioGetErrno = ESRCH;
    EXPECT_EQ(m_Actions.getIoPriority(ownTarget()).error_or(""), "Process not found - may have already exited");
    plan().ioprioGetErrno = EINVAL;
    EXPECT_TRUE(m_Actions.getIoPriority(ownTarget()).error_or("").starts_with("Can't read the I/O priority"));

    plan().ioprioGetErrno = 0;
    plan().pollResult = 1;
    EXPECT_TRUE(m_Actions.getIoPriority(ownTarget()).error_or("").contains("exited while its I/O priority was being read"));
    plan().pollResult = 0;
    plan().pollErrno = EBADF;
    EXPECT_TRUE(m_Actions.getIoPriority(ownTarget()).error_or("").starts_with("Can't confirm"));

    plan().pollErrno = 0;
    plan().ioprioGetValue = 0x7FFF'0000; // no class TaskSmack knows
    EXPECT_TRUE(m_Actions.getIoPriority(ownTarget()).error_or("").contains("does not recognise"));
}

// ============================================================================
// Thread listings, through the same table (#1395): what reniceThreads() meets on a busy process
// ============================================================================

/// What the fake thread listing answers, call by call (the last answer repeats), and which threads fail.
struct ListPlan
{
    std::vector<std::expected<std::vector<id_t>, std::error_code>> answers;
    bool newThreadEachCall = false; ///< every listing adds a thread not seen before
    id_t nextTid = 900100;
    std::vector<id_t> gone; ///< threads isThreadOf() no longer finds (exited, TID maybe reused)
    id_t failTid = 0;       ///< setpriority / ioprio_set on this thread fails with failErrno
    int failErrno = 0;
    std::size_t calls = 0;
};

ListPlan& listPlan()
{
    static ListPlan state;
    return state;
}

std::expected<std::vector<id_t>, std::error_code> fakeListThreads(pid_t /*pid*/)
{
    ListPlan& p = listPlan();
    auto answer = p.answers.at(std::min(p.calls, p.answers.size() - 1));
    ++p.calls;
    if (answer.has_value() && p.newThreadEachCall)
    {
        answer->push_back(p.nextTid++);
    }
    return answer;
}

bool fakeIsThreadOf(pid_t /*pid*/, id_t tid)
{
    return !std::ranges::contains(listPlan().gone, tid);
}

int fakeSetPerThread(id_t tid, int /*value*/)
{
    ++plan().setCalls;
    return (tid == listPlan().failTid && listPlan().failErrno != 0) ? fail(listPlan().failErrno) : 0;
}

class LinuxProcessActionsThreadListTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        plan() = FaultPlan{};
        listPlan() = ListPlan{};
    }

    /// The target's own PID (its leader thread) and one worker, as /proc would list them.
    [[nodiscard]] static std::vector<id_t> leaderAndWorker()
    {
        return {static_cast<id_t>(ownTarget().pid), WORKER};
    }

    static constexpr id_t WORKER = 900001;

    LinuxProcessActions m_Actions{SyscallTrace::Tools{},
                                  LinuxProcessSyscalls{.pidfdOpen = &fakePidfdOpen,
                                                       .pidfdSendSignal = &fakePidfdSendSignal,
                                                       .pollPidfd = &fakePollPidfd,
                                                       .setPriority = &fakeSetPerThread,
                                                       .ioprioSet = &fakeSetPerThread,
                                                       .ioprioGet = &fakeIoprioGet,
                                                       .listThreads = &fakeListThreads,
                                                       .isThreadOf = &fakeIsThreadOf}};
};

TEST_F(LinuxProcessActionsThreadListTest, AFirstListingThatFailsIsReportedForEitherChange)
{
    // Gone before the listing: "not found", as for a process that exited.
    listPlan().answers = {std::unexpected(std::make_error_code(std::errc::no_such_file_or_directory))};
    const ProcessActionResult gone = m_Actions.setPriority(ownTarget(), 5);
    EXPECT_FALSE(gone.success);
    EXPECT_TRUE(gone.errorMessage.contains("Process not found")) << gone.errorMessage;
    // Any other reason is named.
    listPlan() = ListPlan{};
    listPlan().answers = {std::unexpected(std::make_error_code(std::errc::permission_denied))};
    const ProcessActionResult refused = m_Actions.setIoPriority(ownTarget(), IoPriorityClass::BestEffort, 4);
    EXPECT_FALSE(refused.success);
    EXPECT_TRUE(refused.errorMessage.contains("Can't list the threads of process")) << refused.errorMessage;
    EXPECT_EQ(plan().setCalls, 0); // nothing was changed
}

TEST_F(LinuxProcessActionsThreadListTest, AWorkerThatLeftDuringTheChangeLeavesItUnconfirmed)
{
    listPlan().answers = {leaderAndWorker()};
    listPlan().gone = {WORKER}; // set, then no longer listed under the target: its TID may be another process's now
    const ProcessActionResult result = m_Actions.setPriority(ownTarget(), 5);
    EXPECT_FALSE(result.success);
    EXPECT_TRUE(result.errorMessage.contains("exited during the change")) << result.errorMessage;
}

TEST_F(LinuxProcessActionsThreadListTest, ARelistingThatFailsSaysNewThreadsMayKeepTheOldValue)
{
    listPlan().answers = {leaderAndWorker(), std::unexpected(std::make_error_code(std::errc::io_error))};
    const ProcessActionResult result = m_Actions.setIoPriority(ownTarget(), IoPriorityClass::Idle, 0);
    EXPECT_FALSE(result.success);
    EXPECT_TRUE(result.errorMessage.contains("couldn't be listed again")) << result.errorMessage;
    EXPECT_TRUE(result.errorMessage.contains("old I/O priority")) << result.errorMessage;
}

TEST_F(LinuxProcessActionsThreadListTest, AProcessThatKeepsStartingThreadsIsReported)
{
    listPlan().answers = {leaderAndWorker()};
    listPlan().newThreadEachCall = true; // every pass finds one it hasn't set: the passes run out
    const ProcessActionResult result = m_Actions.setPriority(ownTarget(), 5);
    EXPECT_FALSE(result.success);
    EXPECT_TRUE(result.errorMessage.contains("kept starting new ones")) << result.errorMessage;
}

TEST_F(LinuxProcessActionsThreadListTest, AThreadTheKernelRefusesMakesAPartialChange)
{
    listPlan().answers = {leaderAndWorker()};
    listPlan().failTid = WORKER;
    listPlan().failErrno = EPERM;
    const ProcessActionResult result = m_Actions.setPriority(ownTarget(), 5);
    EXPECT_FALSE(result.success);
    EXPECT_TRUE(result.errorMessage.contains("changed for only 1 of 2 threads")) << result.errorMessage;
}

TEST_F(LinuxProcessActionsThreadListTest, EveryListedThreadChangedIsASuccess)
{
    listPlan().answers = {leaderAndWorker()};
    EXPECT_TRUE(m_Actions.setPriority(ownTarget(), 5).success);
    EXPECT_EQ(plan().setCalls, 2);
}

TEST(LinuxProcessSyscallsTest, TheRealTableIsComplete)
{
    const LinuxProcessSyscalls real = realProcessSyscalls();
    EXPECT_NE(real.pidfdOpen, nullptr);
    EXPECT_NE(real.pidfdSendSignal, nullptr);
    EXPECT_NE(real.pollPidfd, nullptr);
    EXPECT_NE(real.setPriority, nullptr);
    EXPECT_NE(real.ioprioSet, nullptr);
    EXPECT_NE(real.ioprioGet, nullptr);
    EXPECT_NE(real.listThreads, nullptr);
    EXPECT_NE(real.isThreadOf, nullptr);
    EXPECT_NE(real.waitPid, nullptr);
}

TEST(LinuxProcessSyscallsTest, TheRealThreadListingOfAMissingProcessSaysWhy)
{
    const auto listed = realProcessSyscalls().listThreads(0x3FFFFFFF); // above any pid_max
    ASSERT_FALSE(listed.has_value());
    EXPECT_TRUE(static_cast<bool>(listed.error()));
    EXPECT_FALSE(realProcessSyscalls().isThreadOf(0x3FFFFFFF, 1));
}

// #1887: affinity goes to every thread as one dynamically sized set -- a CPU past the fixed
// cpu_set_t's 1024 kept -- and is confirmed through the pidfd like the other per-thread changes.
TEST_F(LinuxProcessActionsFaultTest, AffinityReachesEveryThreadWithEveryCpu)
{
    CpuAffinity cpus;
    cpus.set(0);
    cpus.set(2);
    cpus.set(1100);
    const ProcessActionResult result = m_Actions.setAffinity(ownTarget(), cpus);
    EXPECT_TRUE(result.success) << result.errorMessage;
    EXPECT_GE(plan().setCalls, 1); // One per thread of this process
    EXPECT_EQ(plan().pollCalls, 1);
    EXPECT_EQ(plan().lastAffinity, (std::vector<std::size_t>{0, 2, 1100}));
    EXPECT_TRUE(m_Actions.actionCapabilities().canSetAffinity);
}

TEST_F(LinuxProcessActionsFaultTest, AffinityErrorsSayWhy)
{
    plan().setErrno = EPERM;
    const ProcessActionResult denied = m_Actions.setAffinity(ownTarget(), CpuAffinity::fromMask(1));
    EXPECT_FALSE(denied.success);
    EXPECT_TRUE(denied.errorMessage.contains("CAP_SYS_NICE")) << denied.errorMessage;
    plan().setErrno = EINVAL;
    const ProcessActionResult invalid = m_Actions.setAffinity(ownTarget(), CpuAffinity::fromMask(1));
    EXPECT_TRUE(invalid.errorMessage.contains("cgroup")) << invalid.errorMessage;
    plan().setErrno = 0;
    plan().openErrno = ENOSYS;
    const int callsBefore = plan().setCalls;
    EXPECT_TRUE(m_Actions.setAffinity(ownTarget(), CpuAffinity::fromMask(1)).errorMessage.contains("pidfd"));
    EXPECT_EQ(plan().setCalls, callsBefore) << "never sent to the bare PID";
}

TEST_F(LinuxProcessActionsFaultTest, AffinityWithoutTheCallIsUnavailable)
{
    LinuxProcessActions actions{SyscallTrace::Tools{},
                                LinuxProcessSyscalls{.pidfdOpen = &fakePidfdOpen,
                                                     .pidfdSendSignal = &fakePidfdSendSignal,
                                                     .pollPidfd = &fakePollPidfd,
                                                     .setPriority = &fakeSet,
                                                     .ioprioSet = &fakeSet,
                                                     .ioprioGet = &fakeIoprioGet}};
    EXPECT_FALSE(actions.actionCapabilities().canSetAffinity);
    // #1891: and asked anyway, it refuses rather than calling a missing function.
    EXPECT_EQ(actions.setAffinity(ownTarget(), CpuAffinity::fromMask(1)).errorMessage,
              "Setting CPU affinity isn't available on this system");
}

// #3086: a scheduling policy goes to every thread as its SCHED_* value, and is confirmed through the pidfd
// like the other per-thread changes.
// #3086: a thread's SCHED_RESET_ON_FORK (rtkit sets it on the real-time threads it grants) is kept, never cleared:
// the kernel refuses an unprivileged caller that clears it, and it decides what the thread's children start with.
TEST_F(LinuxProcessActionsFaultTest, SchedPolicyKeepsAThreadsResetOnFork)
{
    plan().schedulerNow = SCHED_RR | SCHED_RESET_ON_FORK; // the dialog warned: real-time threads change
    ASSERT_TRUE(m_Actions.setSchedPolicy(ownTarget(), SchedPolicy::Normal, 0, Platform::RealtimeThreads::Change).success);
    EXPECT_EQ(plan().lastSetValue, SCHED_OTHER | SCHED_RESET_ON_FORK);

    plan().schedulerNow = SCHED_BATCH; // no flag: none added
    ASSERT_TRUE(m_Actions.setSchedPolicy(ownTarget(), SchedPolicy::Idle, 0, Platform::RealtimeThreads::Keep).success);
    EXPECT_EQ(plan().lastSetValue, SCHED_IDLE);

    // A policy that can't be read isn't guessed at: the change fails with why, and nothing is set.
    plan().schedulerNow = -1;
    const int callsBefore = plan().setCalls;
    const ProcessActionResult unread = m_Actions.setSchedPolicy(ownTarget(), SchedPolicy::Batch, 0, Platform::RealtimeThreads::Keep);
    EXPECT_FALSE(unread.success);
    EXPECT_EQ(unread.errorMessage, "Process not found - may have already exited") << "the read's ESRCH";
    EXPECT_EQ(plan().setCalls, callsBefore);
}

// #3086: the dialog shows the main thread's policy, so under a Normal main thread a real-time worker (an audio
// thread) keeps its policy and the result says so; when the main thread itself is real time (the dialog warned:
// RealtimeThreads::Change), every thread changes.
TEST_F(LinuxProcessActionsFaultTest, RealTimeWorkersUnderANormalMainThreadKeepTheirPolicy)
{
    const pid_t self = ::getpid();
    plan().schedulerByTid = [self](id_t tid)
    {
        return static_cast<pid_t>(tid) == self ? SCHED_OTHER : SCHED_FIFO;
    };
    // A worker of our own, so the mixed case always has one (the runner may have no other thread).
    const std::jthread worker(
        [](const std::stop_token& stop)
        {
            while (!stop.stop_requested())
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
        });
    std::size_t threads = listThreads(self).size();
    for (int tries = 0; threads < 2 && tries < 200; ++tries)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        threads = listThreads(self).size();
    }
    ASSERT_GE(threads, 2U);
    const ProcessActionResult mixed = m_Actions.setSchedPolicy(ownTarget(), SchedPolicy::Batch, 0, Platform::RealtimeThreads::Keep);
    ASSERT_TRUE(mixed.success) << mixed.errorMessage;
    EXPECT_EQ(static_cast<std::size_t>(plan().setCalls), 1U) << "only the main thread";
    EXPECT_TRUE(mixed.successNote.contains("real-time thread")) << mixed.successNote;

    plan() = FaultPlan{};
    plan().schedulerByTid = [](id_t /*tid*/)
    {
        return SCHED_RR | SCHED_RESET_ON_FORK;
    };
    ASSERT_TRUE(m_Actions.setSchedPolicy(ownTarget(), SchedPolicy::Normal, 0, Platform::RealtimeThreads::Change).success);
    EXPECT_EQ(static_cast<std::size_t>(plan().setCalls), threads) << "a real-time main thread: every thread, as chosen";
    EXPECT_EQ(plan().lastSetValue, SCHED_OTHER | SCHED_RESET_ON_FORK);
}

// #3219: a request for real time is an explicit, confirmed choice of real time for the process, so under a Normal
// main thread every thread gets it, the real-time workers too (they aren't kept, and no note says so). Aimed at a
// child, since this process is never set real time.
TEST_F(LinuxProcessActionsFaultTest, ARealtimeRequestSetsRealtimeWorkersToo)
{
    const SleepingChild child(2);
    ASSERT_TRUE(child.started());
    ASSERT_TRUE(child.threadsReady());
    const pid_t main = child.target().pid;
    plan().schedulerByTid = [main](id_t tid)
    {
        return static_cast<pid_t>(tid) == main ? SCHED_OTHER : SCHED_FIFO;
    };
    const std::size_t threads = listThreads(main).size();
    ASSERT_GE(threads, 3U);
    const ProcessActionResult result =
        m_Actions.setSchedPolicy(child.target(), SchedPolicy::RoundRobin, 10, Platform::RealtimeThreads::Keep);
    ASSERT_TRUE(result.success) << result.errorMessage;
    EXPECT_EQ(static_cast<std::size_t>(plan().setCalls), threads) << "every thread, the FIFO workers included";
    EXPECT_EQ(plan().lastSetValue, SCHED_RR);
    EXPECT_EQ(plan().lastSetPriority, 10);
    EXPECT_FALSE(result.successNote.contains("real-time thread")) << result.successNote;
}

// #3086: a process that turned real time after the dialog opened on Normal (no warning shown: Keep) keeps every
// real-time thread, its main thread included, and the result says how many kept their policy.
TEST_F(LinuxProcessActionsFaultTest, RealTimeAfterTheDialogOpenedIsNeverDemotedWithoutTheWarning)
{
    const std::size_t threads = listThreads(::getpid()).size();
    ASSERT_GE(threads, 1U);
    plan().schedulerByTid = [](id_t /*tid*/)
    {
        return SCHED_FIFO;
    };
    const ProcessActionResult kept = m_Actions.setSchedPolicy(ownTarget(), SchedPolicy::Normal, 0, Platform::RealtimeThreads::Keep);
    ASSERT_TRUE(kept.success) << kept.errorMessage;
    EXPECT_EQ(plan().setCalls, 0) << "no thread is taken off real time";
    EXPECT_TRUE(kept.successNote.contains("real-time thread")) << kept.successNote;
}

TEST_F(LinuxProcessActionsFaultTest, SchedPolicyReachesEveryThread)
{
    EXPECT_TRUE(m_Actions.actionCapabilities().canSetSchedPolicy);
    for (const auto& [policy, expected] : {std::pair{SchedPolicy::Normal, SCHED_OTHER},
                                           std::pair{SchedPolicy::Batch, SCHED_BATCH},
                                           std::pair{SchedPolicy::Idle, SCHED_IDLE}})
    {
        plan() = FaultPlan{};
        const ProcessActionResult result = m_Actions.setSchedPolicy(ownTarget(), policy, 0, Platform::RealtimeThreads::Keep);
        EXPECT_TRUE(result.success) << result.errorMessage;
        EXPECT_GE(static_cast<std::size_t>(plan().setCalls), listThreads(ownTarget().pid).size()) << "one per thread of this process";
        EXPECT_EQ(plan().pollCalls, 1);
        EXPECT_EQ(plan().lastSetValue, expected);
        EXPECT_EQ(plan().lastSetPriority, 0);
    }
}

// #3219: FIFO and round robin reach every thread with their priority. Aimed at a sleeping child, since this
// process itself is never set real time; the fake calls answer for the kernel, so the child isn't changed.
TEST_F(LinuxProcessActionsFaultTest, RealtimeSchedPolicyReachesEveryThreadWithItsPriority)
{
    const SleepingChild child(2);
    ASSERT_TRUE(child.started());
    ASSERT_TRUE(child.threadsReady());
    for (const auto& [policy, expected, priority] :
         {std::tuple{SchedPolicy::Fifo, SCHED_FIFO, 1}, std::tuple{SchedPolicy::RoundRobin, SCHED_RR, 99}})
    {
        plan() = FaultPlan{};
        const ProcessActionResult result = m_Actions.setSchedPolicy(child.target(), policy, priority, Platform::RealtimeThreads::Keep);
        EXPECT_TRUE(result.success) << result.errorMessage;
        EXPECT_GE(plan().setCalls, 3) << "one per thread of the child";
        EXPECT_EQ(plan().lastSetValue, expected);
        EXPECT_EQ(plan().lastSetPriority, priority);
    }
    // A thread's SCHED_RESET_ON_FORK is kept for real time too.
    plan() = FaultPlan{};
    plan().schedulerNow = SCHED_OTHER | SCHED_RESET_ON_FORK;
    ASSERT_TRUE(m_Actions.setSchedPolicy(child.target(), SchedPolicy::RoundRobin, 10, Platform::RealtimeThreads::Keep).success);
    EXPECT_EQ(plan().lastSetValue, SCHED_RR | SCHED_RESET_ON_FORK);
}

// #3219: this process is never set real time (TaskSmack's UI thread, or the root helper itself), before any call;
// the time-sharing policies stay allowed for it.
TEST_F(LinuxProcessActionsFaultTest, RealtimeForThisProcessIsRefusedBeforeTheCall)
{
    for (const SchedPolicy policy : {SchedPolicy::Fifo, SchedPolicy::RoundRobin})
    {
        const ProcessActionResult refused = m_Actions.setSchedPolicy(ownTarget(), policy, 50, Platform::RealtimeThreads::Keep);
        EXPECT_FALSE(refused.success);
        EXPECT_FALSE(refused.permissionDenied) << "no password helps: the helper refuses it too";
        EXPECT_TRUE(refused.errorMessage.contains("never runs under a real-time policy")) << refused.errorMessage;
    }
    EXPECT_EQ(plan().setCalls, 0);
    EXPECT_TRUE(m_Actions.setSchedPolicy(ownTarget(), SchedPolicy::Batch, 0, Platform::RealtimeThreads::Keep).success);
}

// #3219: one of this process's thread IDs names this process too (and every thread would be changed), so it is
// refused by its thread group, not let through because the TID isn't getpid().
TEST_F(LinuxProcessActionsFaultTest, RealtimeForAThreadOfThisProcessIsRefused)
{
    std::promise<pid_t> started;
    std::promise<void> done;
    std::thread worker(
        [&started, finished = done.get_future()]() mutable
        {
            started.set_value(::gettid());
            finished.wait();
        });
    const pid_t tid = started.get_future().get();
    ASSERT_NE(tid, ::getpid());
    std::ifstream stat(std::format("/proc/self/task/{}/stat", tid));
    const std::string line((std::istreambuf_iterator<char>(stat)), std::istreambuf_iterator<char>());
    const ProcessTarget thread{.pid = static_cast<std::int32_t>(tid), .startTimeTicks = ProcParsing::parseStatStartTime(line).value_or(0)};
    const ProcessActionResult refused = m_Actions.setSchedPolicy(thread, SchedPolicy::RoundRobin, 10, Platform::RealtimeThreads::Keep);
    done.set_value();
    worker.join();
    EXPECT_FALSE(refused.success);
    EXPECT_FALSE(refused.permissionDenied);
    EXPECT_TRUE(refused.errorMessage.contains(std::format("is a thread of PID {}", ::getpid()))) << refused.errorMessage;
    EXPECT_EQ(plan().setCalls, 0);
}

// #3086, #3219: Deadline, an unread policy and a priority the policy doesn't take are refused before
// sched_setscheduler(2) is reached, so the helper, which links this, can't be made to set one.
TEST_F(LinuxProcessActionsFaultTest, SchedPolicyRefusesWhatItCantSetBeforeTheCall)
{
    const SleepingChild child;
    ASSERT_TRUE(child.started());
    for (const SchedPolicy policy : {SchedPolicy::Deadline, SchedPolicy::Unknown})
    {
        const ProcessActionResult refused = m_Actions.setSchedPolicy(child.target(), policy, 0, Platform::RealtimeThreads::Keep);
        EXPECT_FALSE(refused.success);
        EXPECT_FALSE(refused.permissionDenied);
    }
    for (const auto& [policy, priority] : {std::pair{SchedPolicy::Fifo, 0},
                                           std::pair{SchedPolicy::RoundRobin, 100},
                                           std::pair{SchedPolicy::Fifo, -1},
                                           std::pair{SchedPolicy::Normal, 5},
                                           std::pair{SchedPolicy::Idle, 1},
                                           std::pair{SchedPolicy::Deadline, 10}})
    {
        const ProcessActionResult refused = m_Actions.setSchedPolicy(child.target(), policy, priority, Platform::RealtimeThreads::Keep);
        EXPECT_FALSE(refused.success) << static_cast<int>(policy) << " " << priority;
        EXPECT_FALSE(refused.permissionDenied);
    }
    // NOLINTNEXTLINE(clang-analyzer-optin.core.EnumCastOutOfRange) - the out-of-range value is the point
    EXPECT_FALSE(m_Actions.setSchedPolicy(ownTarget(), static_cast<SchedPolicy>(0xEE), 0, Platform::RealtimeThreads::Keep).success);
    EXPECT_EQ(plan().setCalls, 0);
    EXPECT_EQ(plan().pollCalls, 0);
}

TEST_F(LinuxProcessActionsFaultTest, SchedPolicyErrorsSayWhy)
{
    plan().setErrno = EPERM;
    const ProcessActionResult denied = m_Actions.setSchedPolicy(ownTarget(), SchedPolicy::Normal, 0, Platform::RealtimeThreads::Keep);
    EXPECT_FALSE(denied.success);
    EXPECT_TRUE(denied.permissionDenied) << "an administrator may: Authenticate and retry";
    EXPECT_TRUE(denied.errorMessage.contains("CAP_SYS_NICE")) << denied.errorMessage;
    EXPECT_TRUE(denied.errorMessage.contains("Idle")) << "leaving Idle is one reason: " << denied.errorMessage;
    plan().setErrno = EINVAL;
    const ProcessActionResult invalid = m_Actions.setSchedPolicy(ownTarget(), SchedPolicy::Batch, 0, Platform::RealtimeThreads::Keep);
    EXPECT_FALSE(invalid.permissionDenied);
    EXPECT_TRUE(invalid.errorMessage.contains("Batch")) << invalid.errorMessage;
    // #3219: real time refused names what lets it: CAP_SYS_NICE or an RLIMIT_RTPRIO; and a priority the kernel won't take.
    const SleepingChild child;
    ASSERT_TRUE(child.started());
    plan().setErrno = EPERM;
    const ProcessActionResult realtimeDenied =
        m_Actions.setSchedPolicy(child.target(), SchedPolicy::Fifo, 50, Platform::RealtimeThreads::Keep);
    EXPECT_TRUE(realtimeDenied.permissionDenied) << "the helper may: Authenticate and retry";
    EXPECT_TRUE(realtimeDenied.errorMessage.contains("CAP_SYS_NICE")) << realtimeDenied.errorMessage;
    EXPECT_TRUE(realtimeDenied.errorMessage.contains("RLIMIT_RTPRIO of at least 50")) << realtimeDenied.errorMessage;
    EXPECT_TRUE(realtimeDenied.errorMessage.contains("another user")) << realtimeDenied.errorMessage;
    EXPECT_TRUE(realtimeDenied.errorMessage.contains("cpu.rt_runtime_us")) << realtimeDenied.errorMessage;
    EXPECT_TRUE(realtimeDenied.errorMessage.contains("FIFO 50")) << realtimeDenied.errorMessage;
    plan().setErrno = EINVAL;
    const ProcessActionResult realtimeInvalid =
        m_Actions.setSchedPolicy(child.target(), SchedPolicy::RoundRobin, 7, Platform::RealtimeThreads::Keep);
    EXPECT_FALSE(realtimeInvalid.permissionDenied);
    EXPECT_TRUE(realtimeInvalid.errorMessage.contains("priority 7")) << realtimeInvalid.errorMessage;
    plan().setErrno = 0;
    plan().openErrno = ENOSYS;
    const int callsBefore = plan().setCalls;
    EXPECT_TRUE(
        m_Actions.setSchedPolicy(ownTarget(), SchedPolicy::Batch, 0, Platform::RealtimeThreads::Keep).errorMessage.contains("pidfd"));
    EXPECT_EQ(plan().setCalls, callsBefore) << "never sent to the bare PID";
}

TEST_F(LinuxProcessActionsFaultTest, SchedPolicyWithoutTheCallIsUnavailable)
{
    LinuxProcessActions actions{SyscallTrace::Tools{},
                                LinuxProcessSyscalls{.pidfdOpen = &fakePidfdOpen,
                                                     .pidfdSendSignal = &fakePidfdSendSignal,
                                                     .pollPidfd = &fakePollPidfd,
                                                     .setPriority = &fakeSet,
                                                     .ioprioSet = &fakeSet,
                                                     .ioprioGet = &fakeIoprioGet}};
    EXPECT_FALSE(actions.actionCapabilities().canSetSchedPolicy);
    EXPECT_EQ(actions.setSchedPolicy(ownTarget(), SchedPolicy::Batch, 0, Platform::RealtimeThreads::Keep).errorMessage,
              "Setting the scheduling policy isn't available on this system");
    EXPECT_EQ(plan().setCalls, 0);
}

/// A thread listing that fails with the error in g_ListThreadsError (#1891).
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables) - a plain function pointer hook can't capture
std::errc g_ListThreadsError = std::errc::no_such_file_or_directory;
std::expected<std::vector<id_t>, std::error_code> failingListThreads(pid_t /*pid*/)
{
    return std::unexpected(std::make_error_code(g_ListThreadsError));
}

// #1891: when the target's threads can't be listed, affinity says so -- a vanished /proc entry as a process
// gone, anything else naming the reason -- and nothing is set.
TEST_F(LinuxProcessActionsFaultTest, AffinityWhenTheThreadsCantBeListedSaysWhy)
{
    LinuxProcessActions actions{SyscallTrace::Tools{},
                                LinuxProcessSyscalls{.pidfdOpen = &fakePidfdOpen,
                                                     .pidfdSendSignal = &fakePidfdSendSignal,
                                                     .pollPidfd = &fakePollPidfd,
                                                     .setPriority = &fakeSet,
                                                     .ioprioSet = &fakeSet,
                                                     .ioprioGet = &fakeIoprioGet,
                                                     .setAffinity = &fakeSetAffinity,
                                                     .listThreads = &failingListThreads}};
    g_ListThreadsError = std::errc::no_such_file_or_directory;
    EXPECT_EQ(actions.setAffinity(ownTarget(), CpuAffinity::fromMask(1)).errorMessage, "Process not found - may have already exited");
    g_ListThreadsError = std::errc::permission_denied;
    const std::string denied = actions.setAffinity(ownTarget(), CpuAffinity::fromMask(1)).errorMessage;
    EXPECT_TRUE(denied.starts_with("Can't list the threads of process")) << denied;
    EXPECT_EQ(plan().setCalls, 0);
}

// #3374: when the target's threads can't be listed, setting a scheduling policy says so, as affinity does, and
// nothing is set.
TEST_F(LinuxProcessActionsFaultTest, SchedPolicyWhenTheThreadsCantBeListedSaysWhy)
{
    LinuxProcessActions actions{SyscallTrace::Tools{},
                                LinuxProcessSyscalls{.pidfdOpen = &fakePidfdOpen,
                                                     .pidfdSendSignal = &fakePidfdSendSignal,
                                                     .pollPidfd = &fakePollPidfd,
                                                     .setPriority = &fakeSet,
                                                     .ioprioSet = &fakeSet,
                                                     .ioprioGet = &fakeIoprioGet,
                                                     .setScheduler = &fakeSetScheduler,
                                                     .getScheduler = &fakeGetScheduler,
                                                     .listThreads = &failingListThreads}};
    g_ListThreadsError = std::errc::no_such_file_or_directory;
    EXPECT_EQ(actions.setSchedPolicy(ownTarget(), SchedPolicy::Batch, 0, Platform::RealtimeThreads::Keep).errorMessage,
              "Process not found - may have already exited");
    g_ListThreadsError = std::errc::permission_denied;
    const std::string denied = actions.setSchedPolicy(ownTarget(), SchedPolicy::Batch, 0, Platform::RealtimeThreads::Keep).errorMessage;
    EXPECT_TRUE(denied.starts_with("Can't list the threads of process")) << denied;
    EXPECT_EQ(plan().setCalls, 0);
}

// #3374: Close connection opens the process's pidfd and checks its identity before it touches a descriptor: a
// pidfd that can't be opened, and a PID whose start time no longer matches, are both refused with why.
TEST_F(LinuxProcessActionsFaultTest, CloseConnectionRefusesAnUnopenablePidfdAndAReusedPid)
{
    LinuxProcessSyscalls syscalls = realProcessSyscalls();
    syscalls.pidfdOpen = &fakePidfdOpen;
    // Neither refusal may reach the socket scan: it fails the test if called.
    syscalls.socketDescriptor = [](std::int32_t, std::uint64_t) -> std::expected<int, int>
    {
        ADD_FAILURE() << "the socket scan ran before the refusal";
        return std::unexpected(ENOENT);
    };
    LinuxProcessControl control(syscalls);
    plan().openErrno = ESRCH;
    const ProcessActionResult gone = control.closeConnection(ownTarget(), 42);
    EXPECT_FALSE(gone.success);
    EXPECT_FALSE(gone.errorMessage.empty());

    plan().openErrno = 0;
    const ProcessTarget reused{.pid = ownTarget().pid, .startTimeTicks = ownTarget().startTimeTicks + 1};
    const ProcessActionResult other = control.closeConnection(reused, 42);
    EXPECT_FALSE(other.success);
    EXPECT_TRUE(other.errorMessage.contains("different process")) << other.errorMessage;
}

// #1891: a trace aimed at a PID whose start time no longer matches is refused before anything is opened.
TEST_F(LinuxProcessActionsFaultTest, ATraceOfAReusedPidIsRefused)
{
    const TestSupport::ScopedTempDir dir("tasksmack_trace_reused");
    LinuxProcessActions actions(fakeTraceTools(dir.path),
                                LinuxProcessSyscalls{.pidfdOpen = &fakePidfdOpen,
                                                     .pidfdSendSignal = &fakePidfdSendSignal,
                                                     .pollPidfd = &fakePollPidfd,
                                                     .setPriority = &fakeSet,
                                                     .ioprioSet = &fakeSet,
                                                     .ioprioGet = &fakeIoprioGet});
    ProcessTarget reused = ownTarget();
    reused.startTimeTicks += 1;
    const ProcessActionResult result = actions.launchSyscallTrace(reused);
    EXPECT_FALSE(result.success);
    EXPECT_TRUE(result.errorMessage.contains("different process")) << result.errorMessage;
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    EXPECT_FALSE(std::filesystem::exists(dir.path / "argv.txt"));
}

/// A target that a cancelled dump's gdb holds, as /proc shows it (#2122): running ('S', untraced) before the
/// dump; once it is cancelled, still traced by gdb (TracerPid tracedPolls more times) in a tracing stop
/// ('t'), and once gdb has let go, left stopped ('T').
struct TracedTargetPlan
{
    int stateReads = 0;
    int tracerReads = 0;
    int tracedPolls = 3;          ///< TracerPid reads after the dump that still show gdb
    bool untraced = false;        ///< TracerPid has read 0 since the dump
    int sigcontsWhileTraced = 0;  ///< SIGCONTs sent before TracerPid read 0 (too soon: gdb's stop is to come)
    int sigcontsOnceUntraced = 0; ///< SIGCONTs sent after
};

TracedTargetPlan& tracedPlan()
{
    static TracedTargetPlan state;
    return state;
}

char tracedTargetState(std::int32_t /*pid*/)
{
    TracedTargetPlan& target = tracedPlan();
    if (target.stateReads++ == 0)
    {
        return 'S';
    }
    return target.untraced ? 'T' : 't';
}

std::optional<std::int32_t> tracedTargetTracer(std::int32_t /*pid*/)
{
    TracedTargetPlan& target = tracedPlan();
    if (target.tracerReads++ == 0)
    {
        return 0;
    }
    if (target.tracedPolls > 0)
    {
        --target.tracedPolls;
        return 777;
    }
    target.untraced = true;
    return 0;
}

int tracedTargetSignal(int pidfd, int signal)
{
    if (signal == SIGCONT && tracedPlan().untraced)
    {
        ++tracedPlan().sigcontsOnceUntraced;
    }
    else if (signal == SIGCONT)
    {
        ++tracedPlan().sigcontsWhileTraced;
    }
    return fakePidfdSendSignal(pidfd, signal);
}

// #2751: when waiting on gcore fails, it is killed as a cancel kills it, and the same follows: the dump waits
// for gdb to let go and wakes the target it left stopped, and the error says TaskSmack lost track of gcore
// rather than that gcore failed.
TEST_F(LinuxProcessActionsFaultTest, AFailedWaitOnGcoreWakesTheTargetAndSaysTaskSmackLostTrack)
{
    tracedPlan() = TracedTargetPlan{};
    g_WaitedChild = -1;
    g_WaitFailed = false;
    const TestSupport::ScopedTempDir work("tasksmack_dump_lost_tools");
    const TestSupport::ScopedTempDir dumps("tasksmack_dump_lost_out");
    // The pidfd and its signals are faked, so nothing is really sent to this test process.
    LinuxProcessActions actions(fakeDumpTools(work.path, "exec sleep 30\n"),
                                LinuxProcessSyscalls{.pidfdOpen = &fakePidfdOpen,
                                                     .pidfdSendSignal = &tracedTargetSignal,
                                                     .pollPidfd = &fakePollPidfd,
                                                     .ptraceContext = &ptraceAllowed,
                                                     .waitPid = &waitPidFailingOnce,
                                                     .processState = &tracedTargetState,
                                                     .tracerPid = &tracedTargetTracer});
    const std::stop_source stop;
    const ProcessDumpResult dump = actions.createDump(ownTarget(), dumps.path, stop.get_token());
    ASSERT_TRUE(g_WaitFailed);
    ASSERT_FALSE(dump.has_value());
    EXPECT_TRUE(dump.error().starts_with("TaskSmack lost track of ")) << dump.error();
    EXPECT_FALSE(dump.error().contains("gcore failed")) << dump.error();
    EXPECT_TRUE(tracedPlan().untraced) << "waited for TracerPid to read 0";
    EXPECT_EQ(tracedPlan().sigcontsWhileTraced, 0);
    EXPECT_EQ(tracedPlan().sigcontsOnceUntraced, 1);
    EXPECT_TRUE(filesIn(dumps.path).empty());
}

// #2122 (#2479): a cancelled dump whose killed gdb hasn't let go yet leaves the target in a tracing stop ('t',
// TracerPid set) -- which turns into 'T' once gdb exits. The dump waits until TracerPid is back to what it was,
// then wakes the target with one SIGCONT. Unlike ACancelledDumpWakesATargetItLeftStopped's SIGSTOP, which the
// code before the fix already woke, this is the ptrace stop it missed.
TEST_F(LinuxProcessActionsFaultTest, ACancelledDumpWakesAPtraceStoppedTargetOnceItsTracerIsGone)
{
    tracedPlan() = TracedTargetPlan{};
    const TestSupport::ScopedTempDir work("tasksmack_dump_traced_tools");
    const TestSupport::ScopedTempDir dumps("tasksmack_dump_traced_out");
    // The pidfd and its signals are faked, so nothing is really sent to this test process.
    LinuxProcessActions actions(fakeDumpTools(work.path, "printf 'PART' > \"$2.$3\"\nsleep 30\n"),
                                LinuxProcessSyscalls{.pidfdOpen = &fakePidfdOpen,
                                                     .pidfdSendSignal = &tracedTargetSignal,
                                                     .pollPidfd = &fakePollPidfd,
                                                     .ptraceContext = &ptraceAllowed,
                                                     .processState = &tracedTargetState,
                                                     .tracerPid = &tracedTargetTracer});
    std::stop_source stop;
    std::jthread canceller = cancelOncePartialShows(stop, dumps.path, ownTarget().pid);
    const ProcessDumpResult dump = actions.createDump(ownTarget(), dumps.path, stop.get_token());
    canceller.join();
    ASSERT_FALSE(dump.has_value());
    EXPECT_EQ(dump.error(), "Cancelled; the partial dump file was deleted");
    EXPECT_TRUE(tracedPlan().untraced) << "waited for TracerPid to read 0";
    EXPECT_EQ(tracedPlan().sigcontsWhileTraced, 0);
    EXPECT_EQ(tracedPlan().sigcontsOnceUntraced, 1);
    EXPECT_EQ(plan().sendCalls, 1);
}

// --- Open file location (#3064) --------------------------------------------------------------------
// No file manager opens: ShowItems is faked, and the "xdg-open" is a script that records its argv.

/// What the faked ShowItems was asked for, and whether it says a file manager took it.
struct ShowItemsFake
{
    std::vector<std::string> uris;
    bool answers = true;
};

ShowItemsFake& showItems()
{
    static ShowItemsFake fake;
    return fake;
}

bool fakeShowItems(const std::string& uri)
{
    showItems().uris.push_back(uri);
    return showItems().answers;
}

/// The errno the faked link read fails with.
int& linkError()
{
    static int error = 0;
    return error;
}

std::expected<std::string, int> failingExecutableLink(std::int32_t /*pid*/)
{
    return std::unexpected(linkError());
}

std::expected<std::string, int> sandboxedExecutableLink(std::int32_t /*pid*/)
{
    return std::string("/app/bin/gnome-calculator"); // a Flatpak's path: none of it here
}

std::expected<std::string, int> hostPathExecutableLink(std::int32_t /*pid*/)
{
    return std::string("/bin/sh"); // a container's path that names a different file here
}

std::expected<std::string, int> deletedExecutableLink(std::int32_t /*pid*/)
{
    return std::string("/opt/old app/bin/tool (deleted)");
}

/// Actions whose ShowItems is faked (answering as @p answers) and whose xdg-open records its argv to
/// @p dir/argv.txt.
[[nodiscard]] LinuxProcessActions
fileLocationActions(const std::filesystem::path& dir, bool answers, LinuxProcessSyscalls syscalls = realProcessSyscalls())
{
    showItems() = ShowItemsFake{.uris = {}, .answers = answers};
    const std::filesystem::path opener = dir / "fake-xdg-open";
    writeScript(
        opener,
        std::format("for a in \"$@\"; do printf '%s\\n' \"$a\"; done > '{0}/argv.tmp'\nmv '{0}/argv.tmp' '{0}/argv.txt'\n", dir.string()));
    syscalls.showItemInFileManager = &fakeShowItems;
    return LinuxProcessActions(
        SyscallTrace::Tools{
            .tracerPath = {}, .terminal = std::nullopt, .coreDumperPath = {}, .folderOpenerPath = opener.string(), .elevatorPath = {}},
        syscalls);
}

/// The argv the fake xdg-open recorded, waiting up to 5 s for it (it runs detached).
[[nodiscard]] std::vector<std::string> recordedArgv(const std::filesystem::path& dir)
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!std::filesystem::exists(dir / "argv.txt") && std::chrono::steady_clock::now() < deadline)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    std::ifstream recorded(dir / "argv.txt");
    std::vector<std::string> argv;
    for (std::string line; std::getline(recorded, line);)
    {
        argv.push_back(line);
    }
    return argv;
}

TEST(FileManagerRevealTest, FileUriPercentEncodesAllButUnreservedAndSlash)
{
    EXPECT_EQ(FileManagerReveal::fileUri("/usr/bin/bash"), "file:///usr/bin/bash");
    EXPECT_EQ(FileManagerReveal::fileUri("/opt/My App,1/50%"), "file:///opt/My%20App%2C1/50%25");
    EXPECT_EQ(FileManagerReveal::fileUri("/home/z\xC3\xBC/a#b?c"), "file:///home/z%C3%BC/a%23b%3Fc");
    EXPECT_EQ(FileManagerReveal::fileUri("/x/\xFF"), "file:///x/%FF"); // a path need not be UTF-8
}

TEST(FileManagerRevealTest, DeletedSuffixAndParentFolder)
{
    EXPECT_EQ(FileManagerReveal::withoutDeletedSuffix("/usr/bin/vim (deleted)"), "/usr/bin/vim");
    EXPECT_EQ(FileManagerReveal::withoutDeletedSuffix("/usr/bin/vim"), "/usr/bin/vim");
    EXPECT_EQ(FileManagerReveal::parentFolder("/usr/bin/vim"), "/usr/bin");
    EXPECT_EQ(FileManagerReveal::parentFolder("/init"), "/");
    EXPECT_EQ(FileManagerReveal::parentFolder("relative"), "/");
}

// #3094: the image's SHA-256 is what /proc/<pid>/exe holds, read through the identity check; a stale identity or
// a stopped read is refused, and nothing is read for a target that isn't the process at its PID. The target is a
// small program (sleep), not this test binary, which is hundreds of MB in a debug build.
TEST(LinuxProcessActionsTest, ImageSha256IsTheDigestOfTheProcesssOwnExecutable)
{
    const pid_t child = ::fork();
    ASSERT_GE(child, 0);
    if (child == 0)
    {
        ::execl("/bin/sleep", "sleep", "30", static_cast<char*>(nullptr));
        ::_exit(127);
    }
    const std::string exeLink = "/proc/" + std::to_string(child) + "/exe";
    std::error_code ec;
    for (int attempt = 0; attempt < 500 && std::filesystem::read_symlink(exeLink, ec).filename() != "sleep"; ++attempt)
    {
        usleep(10'000);
    }
    std::ifstream stat("/proc/" + std::to_string(child) + "/stat");
    const std::string line((std::istreambuf_iterator<char>(stat)), std::istreambuf_iterator<char>());
    const ProcessTarget target{.pid = static_cast<std::int32_t>(child),
                               .startTimeTicks = ProcParsing::parseStatStartTime(line).value_or(0)};

    LinuxProcessActions actions;
    EXPECT_TRUE(actions.actionCapabilities().canHashImage);
    const auto image = actions.imageSha256(target, std::stop_token{});
    const auto expected = Sha256::hashFile(std::filesystem::canonical("/bin/sleep"), std::stop_token{});
    ProcessTarget stale = target;
    stale.startTimeTicks += 1;
    const auto refused = actions.imageSha256(stale, std::stop_token{});
    std::stop_source stop;
    stop.request_stop();
    const auto stopped = actions.imageSha256(target, stop.get_token());
    ::kill(child, SIGKILL);
    ::waitpid(child, nullptr, 0);

    ASSERT_TRUE(image.has_value()) << image.error();
    ASSERT_TRUE(expected.has_value()) << expected.error();
    EXPECT_EQ(*image, Sha256::toHex(*expected));
    EXPECT_EQ(image->size(), 64U);
    EXPECT_FALSE(refused.has_value()) << "a reused PID's image is never read";
    EXPECT_FALSE(actions.imageSha256({.pid = 0, .startTimeTicks = 0}, std::stop_token{}).has_value());
    ASSERT_FALSE(stopped.has_value());
    EXPECT_TRUE(stopped.error().contains("Stopped")) << stopped.error();
}

/// @p pid's identity as an action targets it: its PID and its start time from /proc/<pid>/stat; nullopt when unreadable.
[[nodiscard]] std::optional<ProcessTarget> targetOf(pid_t pid)
{
    std::ifstream stat("/proc/" + std::to_string(pid) + "/stat");
    const std::string line((std::istreambuf_iterator<char>(stat)), std::istreambuf_iterator<char>());
    const std::optional<std::uint64_t> start = ProcParsing::parseStatStartTime(line);
    if (!start.has_value())
    {
        return std::nullopt;
    }
    return ProcessTarget{.pid = static_cast<std::int32_t>(pid), .startTimeTicks = *start};
}

// #3723: as a standard user, another user's process (PID 1, root's) is refused as another user's, not called a kernel
// thread: /proc/1/exe exists, and only following it is refused (EACCES).
TEST(LinuxProcessActionsTest, ImageSha256OfAnotherUsersProcessSaysWhoseItIs)
{
    struct stat init{};
    if (::geteuid() == 0 || ::stat("/proc/1", &init) != 0 || init.st_uid == ::geteuid())
    {
        GTEST_SKIP() << "needs PID 1 to be another user's, and not to run as root";
    }
    const std::optional<ProcessTarget> target = targetOf(1);
    ASSERT_TRUE(target.has_value());
    LinuxProcessActions actions;
    const auto refused = actions.imageSha256(*target, std::stop_token{});
    ASSERT_FALSE(refused.has_value());
    EXPECT_EQ(refused.error(), "Its executable can't be read: it belongs to another user");
}

// #3857: in a session whose language translates strerror (German here), another user's image is still said to be
// theirs: the refusal is told by the open's errno, not by matching English text.
TEST(LinuxProcessActionsTest, ImageSha256OfAnotherUsersProcessSaysWhoseItIsInAnyLanguage)
{
    struct stat init{};
    if (::geteuid() == 0 || ::stat("/proc/1", &init) != 0 || init.st_uid == ::geteuid())
    {
        GTEST_SKIP() << "needs PID 1 to be another user's, and not to run as root";
    }
    const std::string previous = std::setlocale(LC_MESSAGES, nullptr); // NOLINT(concurrency-mt-unsafe) - test thread
    if (std::setlocale(LC_MESSAGES, "de_DE.UTF-8") == nullptr)         // NOLINT(concurrency-mt-unsafe) - test thread
    {
        GTEST_SKIP() << "no de_DE.UTF-8 locale here";
    }
    const std::optional<ProcessTarget> target = targetOf(1);
    LinuxProcessActions actions;
    const auto refused = target.has_value() ? actions.imageSha256(*target, std::stop_token{})
                                            : std::expected<std::string, std::string>(std::unexpected(std::string{}));
    std::setlocale(LC_MESSAGES, previous.c_str()); // NOLINT(concurrency-mt-unsafe) - test thread
    ASSERT_TRUE(target.has_value());
    ASSERT_FALSE(refused.has_value());
    EXPECT_EQ(refused.error(), "Its executable can't be read: it belongs to another user");
}

// #3723: a kernel thread (PF_KTHREAD in its stat flags), which has no /proc/<pid>/exe, says so. There are none to
// see inside some containers and WSL's PID namespace; CI's runners have kthreadd's.
TEST(LinuxProcessActionsTest, ImageSha256OfAKernelThreadSaysItHasNoExecutable)
{
    constexpr std::uint64_t PF_KTHREAD = 0x00200000;
    std::optional<ProcessTarget> kthread;
    for (const auto& entry : std::filesystem::directory_iterator("/proc"))
    {
        const std::string name = entry.path().filename().string();
        if (name.empty() || !std::ranges::all_of(name, [](char c) { return c >= '0' && c <= '9'; }))
        {
            continue;
        }
        std::ifstream stat(entry.path() / "stat");
        const std::string line((std::istreambuf_iterator<char>(stat)), std::istreambuf_iterator<char>());
        const std::size_t close = line.rfind(')');
        if (close == std::string::npos)
        {
            continue;
        }
        // After "pid (comm) ": state, ppid, pgrp, session, tty_nr, tpgid, then flags.
        std::istringstream rest(line.substr(close + 2));
        std::string field;
        for (int i = 0; i < 6 && rest >> field; ++i)
        {
        }
        std::uint64_t flags = 0;
        if (rest >> flags && (flags & PF_KTHREAD) != 0)
        {
            kthread = targetOf(static_cast<pid_t>(std::stoi(name)));
            if (kthread.has_value())
            {
                break;
            }
        }
    }
    if (!kthread.has_value())
    {
        GTEST_SKIP() << "no kernel thread is visible here (a container or WSL's PID namespace)";
    }
    LinuxProcessActions actions;
    const auto refused = actions.imageSha256(*kthread, std::stop_token{});
    ASSERT_FALSE(refused.has_value());
    EXPECT_EQ(refused.error(), "It has no executable file (a kernel thread)");
}

TEST(LinuxProcessActionsTest, OpenFileLocationAsksTheFileManagerToShowTheExecutable)
{
    if (::geteuid() == 0)
    {
        GTEST_SKIP() << "As root for another user, ShowItems isn't tried and xdg-open runs as them";
    }
    const TestSupport::ScopedTempDir dir("tasksmack_open_location");
    LinuxProcessActions actions = fileLocationActions(dir.path, true);
    EXPECT_TRUE(actions.actionCapabilities().canOpenFileLocation);

    const auto result = actions.openFileLocation(ownTarget());

    ASSERT_TRUE(result.success) << result.errorMessage;
    EXPECT_TRUE(result.successNote.empty());
    const std::filesystem::path self = std::filesystem::read_symlink("/proc/self/exe");
    ASSERT_EQ(showItems().uris.size(), 1U);
    EXPECT_EQ(showItems().uris.front(), FileManagerReveal::fileUri(self.string()));
    EXPECT_FALSE(std::filesystem::exists(dir.path / "argv.txt")); // ShowItems answered: no xdg-open
}

#ifdef TASKSMACK_HAS_SDBUS
// #3491 item 4 (#3064): the real ShowItems call, not the seam. A fake org.freedesktop.FileManager1 on a private
// session bus gets ShowItems(as, s) with the executable's file:// URI and an empty startup ID; with nothing
// answering, Open file location falls back to xdg-open.
TEST(LinuxProcessActionsTest, OpenFileLocationCallsShowItemsOnTheSessionBus)
{
    if (::geteuid() == 0 || !::TestSupport::FakeSystemBus::available())
    {
        GTEST_SKIP() << "Needs dbus-daemon, and not root (root for another user doesn't use D-Bus)";
    }
    std::vector<std::pair<std::vector<std::string>, std::string>> calls; // (uris, startup ID), on the bus thread
    std::mutex callsMutex;
    // Declared after what its thread writes, so that thread is joined before either is destroyed.
    ::TestSupport::FakeSystemBus bus;
    bus.addRawMethod("/org/freedesktop/FileManager1",
                     "org.freedesktop.FileManager1",
                     "ShowItems",
                     [&calls, &callsMutex](sd_bus_message* call) -> int
                     {
                         char** uris = nullptr;
                         const char* startup = nullptr;
                         // Exactly (as, s), as FileManager1 requires: a call without the startup ID must fail here.
                         const char* signature = sd_bus_message_get_signature(call, 1);
                         if (signature == nullptr || std::string_view(signature) != "ass" || sd_bus_message_read_strv(call, &uris) < 0 ||
                             sd_bus_message_read(call, "s", &startup) <= 0)
                         {
                             return sd_bus_reply_method_errorf(call, "org.freedesktop.DBus.Error.InvalidArgs", "bad arguments");
                         }
                         std::vector<std::string> list;
                         for (char** uri = uris; uri != nullptr && *uri != nullptr; ++uri)
                         {
                             list.emplace_back(*uri);
                             std::free(*uri); // NOLINT(cppcoreguidelines-no-malloc,cppcoreguidelines-owning-memory) - sd-bus strv
                         }
                         std::free(static_cast<void*>(uris)); // NOLINT(cppcoreguidelines-no-malloc,cppcoreguidelines-owning-memory)
                         {
                             const std::scoped_lock lock(callsMutex);
                             calls.emplace_back(std::move(list), startup != nullptr ? startup : "");
                         }
                         return sd_bus_reply_method_return(call, "");
                     });
    ASSERT_TRUE(bus.start("org.freedesktop.FileManager1")) << bus.error();
    const char* fake = std::getenv("DBUS_SYSTEM_BUS_ADDRESS"); // NOLINT(concurrency-mt-unsafe) - set by bus.start()
    ASSERT_NE(fake, nullptr);
    const ::TestSupport::ScopedEnv userBus("DBUS_SESSION_BUS_ADDRESS", fake); // restored however the test ends (#4361)
    ASSERT_TRUE(userBus.applied());

    // The real showItemInFileManager: left null, so LinuxProcessActions fills in the session-bus call.
    LinuxProcessSyscalls syscalls = realProcessSyscalls();
    syscalls.showItemInFileManager = nullptr;
    const TestSupport::ScopedTempDir dir("tasksmack_show_items_real");
    LinuxProcessActions actions(
        SyscallTrace::Tools{.tracerPath = {}, .terminal = std::nullopt, .coreDumperPath = {}, .folderOpenerPath = {}, .elevatorPath = {}},
        syscalls);
    const auto result = actions.openFileLocation(ownTarget());

    ASSERT_TRUE(result.success) << result.errorMessage;
    const std::scoped_lock lock(callsMutex);
    ASSERT_EQ(calls.size(), 1U);
    EXPECT_EQ(calls.front().first,
              (std::vector<std::string>{FileManagerReveal::fileUri(std::filesystem::read_symlink("/proc/self/exe").string())}));
    EXPECT_EQ(calls.front().second, "") << "no startup notification ID";
}
#endif

TEST(LinuxProcessActionsTest, OpenFileLocationOpensTheFolderWhenNoFileManagerAnswers)
{
    if (::geteuid() == 0)
    {
        GTEST_SKIP() << "As root for another user, ShowItems isn't tried and xdg-open runs as them";
    }
    const TestSupport::ScopedTempDir dir("tasksmack_open_folder");
    LinuxProcessActions actions = fileLocationActions(dir.path, false);

    const auto result = actions.openFileLocation(ownTarget());

    ASSERT_TRUE(result.success) << result.errorMessage;
    const std::vector<std::string> argv = recordedArgv(dir.path);
    ASSERT_EQ(argv.size(), 1U);
    EXPECT_EQ(argv.front(), std::filesystem::read_symlink("/proc/self/exe").parent_path().string());
}

TEST(LinuxProcessActionsTest, OpenFileLocationOfADeletedExecutableOpensItsOldFolderWithANote)
{
    if (::geteuid() == 0)
    {
        GTEST_SKIP() << "As root for another user, ShowItems isn't tried and xdg-open runs as them";
    }
    const TestSupport::ScopedTempDir dir("tasksmack_open_deleted");
    LinuxProcessSyscalls syscalls = realProcessSyscalls();
    syscalls.executableLink = &deletedExecutableLink;
    LinuxProcessActions actions = fileLocationActions(dir.path, true, syscalls);

    const auto result = actions.openFileLocation(ownTarget());

    ASSERT_TRUE(result.success) << result.errorMessage;
    EXPECT_FALSE(result.successNote.empty());
    ASSERT_EQ(showItems().uris.size(), 1U);
    EXPECT_EQ(showItems().uris.front(), "file:///opt/old%20app/bin/tool");
}

// #4650: a deleted executable can't be compared with the running file, so its path is opened only when the process
// shares TaskSmack's mount namespace: a container's upgraded /usr/sbin/nginx (deleted) isn't the host's /usr/sbin.
std::optional<bool> inAnotherMountNamespace(std::int32_t /*pid*/)
{
    return false;
}

std::optional<bool> mountNamespaceUnreadable(std::int32_t /*pid*/)
{
    return std::nullopt;
}

TEST(LinuxProcessActionsTest, OpenFileLocationOfADeletedExecutableInAnotherMountNamespaceOpensNothing)
{
    if (::geteuid() == 0)
    {
        GTEST_SKIP() << "As root for another user, ShowItems isn't tried and xdg-open runs as them";
    }
    const TestSupport::ScopedTempDir dir("tasksmack_open_deleted_namespace");
    LinuxProcessSyscalls syscalls = realProcessSyscalls();
    syscalls.executableLink = &deletedExecutableLink;
    syscalls.sharesMountNamespace = &inAnotherMountNamespace;
    LinuxProcessActions actions = fileLocationActions(dir.path, true, syscalls);

    const auto result = actions.openFileLocation(ownTarget());

    EXPECT_FALSE(result.success);
    EXPECT_EQ(result.errorMessage, "Its executable is inside a sandbox or container, and has no folder on this system");
    EXPECT_TRUE(showItems().uris.empty()) << "no folder was opened";
}

TEST(LinuxProcessActionsTest, OpenFileLocationOfADeletedExecutableWhoseNamespaceCantBeReadOpensItsOldFolder)
{
    if (::geteuid() == 0)
    {
        GTEST_SKIP() << "As root for another user, ShowItems isn't tried and xdg-open runs as them";
    }
    const TestSupport::ScopedTempDir dir("tasksmack_open_deleted_unreadable");
    LinuxProcessSyscalls syscalls = realProcessSyscalls();
    syscalls.executableLink = &deletedExecutableLink;
    syscalls.sharesMountNamespace = &mountNamespaceUnreadable;
    LinuxProcessActions actions = fileLocationActions(dir.path, true, syscalls);

    const auto result = actions.openFileLocation(ownTarget());

    ASSERT_TRUE(result.success) << result.errorMessage;
    ASSERT_EQ(showItems().uris.size(), 1U) << "as before #4650, when it can't tell";
}

// #4397: /proc/<pid>/exe's text is the path in the process's own mount namespace. A path that names nothing here (a
// Flatpak's /app/bin/x), or another file than the running one (a container's /usr/sbin/nginx), opens nothing: the
// file manager would be shown the wrong file, or none.
TEST(LinuxProcessActionsTest, OpenFileLocationOfAnExecutableInAnotherMountNamespaceOpensNothing)
{
    if (::geteuid() == 0)
    {
        GTEST_SKIP() << "As root for another user, ShowItems isn't tried and xdg-open runs as them";
    }
    for (const auto link : {&sandboxedExecutableLink, &hostPathExecutableLink})
    {
        const TestSupport::ScopedTempDir dir("tasksmack_open_namespace");
        LinuxProcessSyscalls syscalls = realProcessSyscalls();
        syscalls.executableLink = link;
        LinuxProcessActions actions = fileLocationActions(dir.path, true, syscalls);

        const auto result = actions.openFileLocation(ownTarget());

        EXPECT_FALSE(result.success);
        EXPECT_EQ(result.errorMessage, "Its executable is inside a sandbox or container, and has no folder on this system");
        EXPECT_TRUE(showItems().uris.empty());
        EXPECT_FALSE(std::filesystem::exists(dir.path / "argv.txt"));
    }
}

// #4630: a stat that fails for another reason than "nothing there" can't tell whether the path is the running file
// (root on a user's FUSE mount gets EACCES), so the folder is opened as before, not refused as a sandbox.
std::string g_UnreadableExecutable; // NOLINT(cppcoreguidelines-avoid-non-const-global-variables) - the seam takes a function pointer

std::expected<std::string, int> unreadableExecutableLink(std::int32_t /*pid*/)
{
    return g_UnreadableExecutable;
}

TEST(LinuxProcessActionsTest, OpenFileLocationOpensTheFolderWhenStatCantTell)
{
    if (::geteuid() == 0)
    {
        GTEST_SKIP() << "root reads through a closed folder, and as root for another user ShowItems isn't tried";
    }
    const TestSupport::ScopedTempDir dir("tasksmack_open_cant_tell");
    const std::filesystem::path closed = dir.path / "closed";
    std::filesystem::create_directories(closed);
    std::ofstream(closed / "tool") << "";
    std::filesystem::permissions(closed, std::filesystem::perms::none); // stat inside it: EACCES
    g_UnreadableExecutable = (closed / "tool").string();
    LinuxProcessSyscalls syscalls = realProcessSyscalls();
    syscalls.executableLink = &unreadableExecutableLink;
    LinuxProcessActions actions = fileLocationActions(dir.path, true, syscalls);

    const auto result = actions.openFileLocation(ownTarget());

    std::filesystem::permissions(closed, std::filesystem::perms::owner_all); // so the folder can be removed
    ASSERT_TRUE(result.success) << result.errorMessage;
    ASSERT_EQ(showItems().uris.size(), 1U);
    EXPECT_EQ(showItems().uris.front(), FileManagerReveal::fileUri(g_UnreadableExecutable));
}

TEST(LinuxProcessActionsTest, OpenFileLocationSaysWhyTheExecutableCantBeRead)
{
    const TestSupport::ScopedTempDir dir("tasksmack_open_unreadable");
    LinuxProcessSyscalls syscalls = realProcessSyscalls();
    syscalls.executableLink = &failingExecutableLink;
    LinuxProcessActions actions = fileLocationActions(dir.path, true, syscalls);

    linkError() = ENOENT;
    auto result = actions.openFileLocation(ownTarget());
    EXPECT_FALSE(result.success);
    EXPECT_NE(result.errorMessage.find("kernel thread"), std::string::npos) << result.errorMessage;

    // ownTarget() is this user's own process: refused, it is a protected one of theirs, not another user's (#4271).
    linkError() = EACCES;
    result = actions.openFileLocation(ownTarget());
    EXPECT_FALSE(result.success);
    EXPECT_FALSE(result.permissionDenied); // nothing the helper could do better
    EXPECT_NE(result.errorMessage.find("protected from inspection"), std::string::npos) << result.errorMessage;
    EXPECT_EQ(result.errorMessage.find("another user"), std::string::npos) << result.errorMessage;
    EXPECT_TRUE(showItems().uris.empty());
}

namespace
{
std::optional<uid_t> anotherUsersRealUid(std::int32_t /*pid*/)
{
    return ::geteuid() + 1;
}
} // namespace

// #4271: a refused link of another user's process says whose it is.
TEST(LinuxProcessActionsTest, OpenFileLocationOfAnotherUsersProcessSaysWhoseItIs)
{
    const TestSupport::ScopedTempDir dir("tasksmack_open_another");
    LinuxProcessSyscalls syscalls = realProcessSyscalls();
    syscalls.executableLink = &failingExecutableLink;
    syscalls.processRealUid = &anotherUsersRealUid;
    LinuxProcessActions actions = fileLocationActions(dir.path, true, syscalls);
    linkError() = EACCES;
    const auto result = actions.openFileLocation(ownTarget());
    EXPECT_FALSE(result.success);
    EXPECT_EQ(result.errorMessage, "Its executable can't be read: it belongs to another user");
}

// #4271: this user's own process that isn't dumpable (as ssh-agent and gpg-agent make themselves) has its
// /proc/<pid>/exe refused by ptrace_may_access, and the hash says it is protected, not another user's.
TEST(LinuxProcessActionsTest, ImageSha256OfOwnProtectedProcessSaysItIsProtected)
{
    if (::geteuid() == 0)
    {
        GTEST_SKIP() << "root (CAP_SYS_PTRACE) reads a non-dumpable process's image";
    }
    std::array<int, 2> ready{-1, -1};
    ASSERT_EQ(::pipe(ready.data()), 0);
    const pid_t child = ::fork();
    ASSERT_GE(child, 0);
    if (child == 0)
    {
        ::close(ready[0]);
        ::prctl(PR_SET_DUMPABLE, 0, 0, 0, 0); // prctl is variadic
        const char byte = 1;
        static_cast<void>(::write(ready[1], &byte, 1));
        ::pause();
        ::_exit(0);
    }
    ::close(ready[1]);
    char byte = 0;
    static_cast<void>(::read(ready[0], &byte, 1));
    ::close(ready[0]);
    const std::optional<ProcessTarget> target = targetOf(child);
    LinuxProcessActions actions;
    const auto refused = target.has_value() ? actions.imageSha256(*target, std::stop_token{})
                                            : std::expected<std::string, std::string>(std::unexpected(std::string{}));
    ::kill(child, SIGKILL);
    ::waitpid(child, nullptr, 0);
    ASSERT_TRUE(target.has_value());
    ASSERT_FALSE(refused.has_value()) << "a non-dumpable process's image was readable";
    EXPECT_EQ(refused.error(),
              "Its executable can't be read: this process of yours is protected from inspection (TaskSmack "
              "(Administrator) can read it)");
}

TEST(LinuxProcessActionsTest, OpenFileLocationRefusesAnInvalidOrUnconfirmedTarget)
{
    const TestSupport::ScopedTempDir dir("tasksmack_open_refuse");
    LinuxProcessActions actions = fileLocationActions(dir.path, true);
    ProcessTarget reused = ownTarget();
    reused.startTimeTicks += 1; // the PID now names another process

    EXPECT_FALSE(actions.openFileLocation({.pid = 0, .startTimeTicks = 1}).success);
    EXPECT_FALSE(actions.openFileLocation(reused).success);
    EXPECT_TRUE(showItems().uris.empty());
    EXPECT_FALSE(std::filesystem::exists(dir.path / "argv.txt"));
}

TEST(LinuxProcessActionsTest, ProcessControlAloneDoesNotOpenFileLocations)
{
    LinuxProcessControl control;
    EXPECT_FALSE(control.actionCapabilities().canOpenFileLocation);
    EXPECT_FALSE(control.openFileLocation(ownTarget()).success);
}

// --- Run new task (#3065) ----------------------------------------------------------------------------
// The "program" is a script that records its argv; the "pkexec" another, which records its own.

/// A script at @p dir/@p name that writes its arguments, one per line, to @p dir/@p name.txt.
[[nodiscard]] std::filesystem::path recordingScript(const std::filesystem::path& dir, const std::string& name)
{
    const std::filesystem::path script = dir / name;
    writeScript(script,
                std::format("for a in \"$@\"; do printf '%s\\n' \"$a\"; done > '{0}/{1}.tmp'\nmv '{0}/{1}.tmp' '{0}/{1}.txt'\n",
                            dir.string(),
                            name));
    return script;
}

/// The lines @p file got, waiting up to 5 s for it (the program runs detached).
[[nodiscard]] std::vector<std::string> recordedLines(const std::filesystem::path& file)
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!std::filesystem::exists(file) && std::chrono::steady_clock::now() < deadline)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    std::ifstream recorded(file);
    std::vector<std::string> lines;
    for (std::string line; std::getline(recorded, line);)
    {
        lines.push_back(line);
    }
    return lines;
}

TEST(LinuxProcessActionsTest, RunProgramStartsTheProgramWithItsArguments)
{
    if (::geteuid() == 0)
    {
        GTEST_SKIP() << "As root for another user, the program would run as them";
    }
    const TestSupport::ScopedTempDir dir("tasksmack_run_task");
    const std::filesystem::path program = recordingScript(dir.path, "prog");
    LinuxProcessActions actions(SyscallTrace::Tools{});
    EXPECT_TRUE(actions.actionCapabilities().canRunProgram);

    const auto result = actions.runProgram(
        {.commandLine = Platform::CommandWords::quote(program.string()) + " --title 'Res cue' $HOME", .asAdministrator = false});

    ASSERT_TRUE(result.success) << result.errorMessage;
    EXPECT_EQ(recordedLines(dir.path / "prog.txt"), (std::vector<std::string>{"--title", "Res cue", "$HOME"}));
}

TEST(LinuxProcessActionsTest, RunProgramAsAdministratorGoesThroughPkexec)
{
    if (::geteuid() == 0)
    {
        GTEST_SKIP() << "Already root: pkexec isn't used";
    }
    const TestSupport::ScopedTempDir dir("tasksmack_run_admin");
    const std::filesystem::path program = recordingScript(dir.path, "prog");
    const std::filesystem::path pkexec = recordingScript(dir.path, "pkexec");
    LinuxProcessActions actions(SyscallTrace::Tools{
        .tracerPath = {}, .terminal = std::nullopt, .coreDumperPath = {}, .folderOpenerPath = {}, .elevatorPath = pkexec.string()});
    EXPECT_TRUE(actions.actionCapabilities().canRunProgramAsAdministrator);
    EXPECT_FALSE(actions.actionCapabilities().runsProgramsAsRootDirectly) << "not root: the tooltip says a password comes (#4091)";

    const auto result = actions.runProgram({.commandLine = program.string() + " -x", .asAdministrator = true});

    ASSERT_TRUE(result.success) << result.errorMessage;
    // pkexec is given the program's absolute path, then its arguments.
    EXPECT_EQ(recordedLines(dir.path / "pkexec.txt"), (std::vector<std::string>{program.string(), "-x"}));
    EXPECT_FALSE(std::filesystem::exists(dir.path / "prog.txt"));
}

// #4091: whether Run as administrator runs the program directly follows the euid, as runProgram() decides it, not the
// capability set: root with capabilities taken away (a container) still runs it as root, with no password.
TEST(LinuxProcessActionsTest, RunsProgramsAsRootDirectlyIsTheEuidTest)
{
    LinuxProcessActions actions(SyscallTrace::Tools{});
    EXPECT_EQ(actions.actionCapabilities().runsProgramsAsRootDirectly, ::geteuid() == 0);
}

TEST(LinuxProcessActionsTest, RunProgramSaysWhatIsWrongWithTheCommand)
{
    LinuxProcessActions actions(SyscallTrace::Tools{});
    EXPECT_FALSE(actions.runProgram({.commandLine = "   ", .asAdministrator = false}).success);
    const auto unclosed = actions.runProgram({.commandLine = "gedit 'notes", .asAdministrator = false});
    EXPECT_FALSE(unclosed.success);
    EXPECT_NE(unclosed.errorMessage.find("quote"), std::string::npos) << unclosed.errorMessage;
    const auto missing = actions.runProgram({.commandLine = "tasksmack-no-such-program-3065 --x", .asAdministrator = false});
    EXPECT_FALSE(missing.success);
    EXPECT_NE(missing.errorMessage.find("wasn't found"), std::string::npos) << missing.errorMessage;
    // A path that isn't a full one is never looked up in PATH or the current folder: it says to type one.
    const auto relative = actions.runProgram({.commandLine = "bin/tasksmack-no-such-program-3065", .asAdministrator = false});
    EXPECT_FALSE(relative.success);
    EXPECT_NE(relative.errorMessage.find("isn't a full path"), std::string::npos) << relative.errorMessage;
    if (::geteuid() != 0)
    {
        const auto noPkexec = actions.runProgram({.commandLine = "true", .asAdministrator = true});
        EXPECT_FALSE(noPkexec.success);
        EXPECT_FALSE(actions.actionCapabilities().canRunProgramAsAdministrator);
    }
}

// --- Failures on the way, for each tool (#3221) ------------------------------------------------------

/// An executable file whose interpreter doesn't exist: found and executable, but exec fails (ENOENT).
[[nodiscard]] std::filesystem::path brokenProgram(const std::filesystem::path& dir, const std::string& name)
{
    const std::filesystem::path path = dir / name;
    {
        std::ofstream out(path);
        out << "#!/nonexistent/tasksmack-interpreter\n";
    }
    std::filesystem::permissions(path, std::filesystem::perms::owner_all);
    return path;
}

/// What waitPidInterrupted() does: its first non-blocking wait fails with ECHILD (TaskSmack lost track
/// of gcore), its first ones are interrupted (EINTR), or its first blocking ones are.
struct WaitPlan
{
    bool loseFirstPoll = false;
    int pollInterrupts = 0;
    int blockingInterrupts = 0;
};

WaitPlan& waitPlan()
{
    static WaitPlan state;
    return state;
}

pid_t waitPidInterrupted(pid_t pid, int* status, int options)
{
    WaitPlan& next = waitPlan();
    const bool polling = (options & WNOHANG) != 0;
    if (polling && next.loseFirstPoll)
    {
        next.loseFirstPoll = false;
        errno = ECHILD;
        return -1;
    }
    int& interrupts = polling ? next.pollInterrupts : next.blockingInterrupts;
    if (interrupts > 0)
    {
        --interrupts;
        errno = EINTR;
        return -1;
    }
    return ::waitpid(pid, status, options);
}

[[nodiscard]] LinuxProcessSyscalls syscallsWithInterruptedWaits(const WaitPlan& waits)
{
    waitPlan() = waits;
    LinuxProcessSyscalls syscalls = syscallsWithPtrace(&ptraceAllowed);
    syscalls.waitPid = &waitPidInterrupted;
    return syscalls;
}

// An interrupted wait on gcore is tried again, and of all it wrote on stderr the end is what's kept.
TEST(LinuxProcessActionsDumpTest, AnInterruptedWaitIsRetriedAndGcoresLastWordsAreKept)
{
    const TestSupport::ScopedTempDir work("tasksmack_dump_eintr_tools");
    const TestSupport::ScopedTempDir dumps("tasksmack_dump_eintr_out");
    LinuxProcessActions actions(
        fakeDumpTools(work.path, "head -c 6000 /dev/zero | tr '\\0' x >&2\necho >&2\necho 'last line' >&2\nexit 1\n"),
        syscallsWithInterruptedWaits({.pollInterrupts = 1}));
    const std::stop_source stop;
    const ProcessDumpResult dump = actions.createDump(ownTarget(), dumps.path, stop.get_token());
    ASSERT_FALSE(dump.has_value());
    EXPECT_TRUE(dump.error().ends_with("last line")) << dump.error();
    EXPECT_LT(dump.error().size(), 4096U + 200U) << "only the end of stderr";
    EXPECT_EQ(waitPlan().pollInterrupts, 0);
    EXPECT_TRUE(filesIn(dumps.path).empty());
}

// Once the wait on gcore fails, its group is killed and reaped, and an interrupted reap is tried again.
TEST(LinuxProcessActionsDumpTest, AFailedWaitOnGcoreRetriesAnInterruptedReap)
{
    const TestSupport::ScopedTempDir work("tasksmack_dump_lost_tools");
    const TestSupport::ScopedTempDir dumps("tasksmack_dump_lost_out");
    LinuxProcessActions actions(fakeDumpTools(work.path, "exec sleep 30\n"),
                                syscallsWithInterruptedWaits({.loseFirstPoll = true, .blockingInterrupts = 1}));
    const std::stop_source stop;
    const ProcessDumpResult dump = actions.createDump(ownTarget(), dumps.path, stop.get_token());
    ASSERT_FALSE(dump.has_value());
    EXPECT_TRUE(dump.error().contains("lost track")) << dump.error();
    EXPECT_EQ(waitPlan().blockingInterrupts, 0);
    EXPECT_TRUE(filesIn(dumps.path).empty());
}

// A cancel kills gcore's group and reaps it, trying an interrupted reap again.
TEST(LinuxProcessActionsDumpTest, ACancelledDumpRetriesAnInterruptedReap)
{
    const TestSupport::ScopedTempDir work("tasksmack_dump_cancel_eintr_tools");
    const TestSupport::ScopedTempDir dumps("tasksmack_dump_cancel_eintr_out");
    LinuxProcessActions actions(fakeDumpTools(work.path, "printf 'PART' > \"$2.$3\"\nsleep 30\n"),
                                syscallsWithInterruptedWaits({.blockingInterrupts = 1}));
    std::stop_source stop;
    std::jthread canceller = cancelOncePartialShows(stop, dumps.path, ownTarget().pid);
    const ProcessDumpResult dump = actions.createDump(ownTarget(), dumps.path, stop.get_token());
    canceller.join();
    ASSERT_FALSE(dump.has_value());
    EXPECT_EQ(dump.error(), "Cancelled; the partial dump file was deleted");
    EXPECT_EQ(waitPlan().blockingInterrupts, 0);
    EXPECT_TRUE(filesIn(dumps.path).empty());
}

TEST(LinuxProcessActionsDumpTest, ADumpSaysWhenGcoreIsGoneOrCantStartOrThePidfdCantOpen)
{
    const TestSupport::ScopedTempDir work("tasksmack_dump_nostart_tools");
    const TestSupport::ScopedTempDir dumps("tasksmack_dump_nostart_out");
    const std::stop_source stop;

    // Found at construction, removed since.
    const SyscallTrace::Tools gone = fakeDumpTools(work.path, "exit 0\n");
    LinuxProcessActions goneActions(gone, syscallsWithPtrace(&ptraceAllowed));
    std::filesystem::remove(gone.coreDumperPath);
    const ProcessDumpResult missing = goneActions.createDump(ownTarget(), dumps.path, stop.get_token());
    ASSERT_FALSE(missing.has_value());
    EXPECT_TRUE(missing.error().contains("no longer there")) << missing.error();

    // There, but exec fails.
    const SyscallTrace::Tools broken{.tracerPath = {},
                                     .terminal = std::nullopt,
                                     .coreDumperPath = brokenProgram(work.path, "broken-gcore").string(),
                                     .folderOpenerPath = {},
                                     .elevatorPath = {}};
    LinuxProcessActions brokenActions(broken, syscallsWithPtrace(&ptraceAllowed));
    const ProcessDumpResult unstarted = brokenActions.createDump(ownTarget(), dumps.path, stop.get_token());
    ASSERT_FALSE(unstarted.has_value());
    EXPECT_TRUE(unstarted.error().starts_with("Couldn't start")) << unstarted.error();
    EXPECT_TRUE(filesIn(dumps.path).empty()) << "the reserved name was given back";

    // No pidfd: refused before anything runs.
    plan() = FaultPlan{};
    plan().openErrno = ENOSYS;
    LinuxProcessSyscalls noPidfd = syscallsWithPtrace(&ptraceAllowed);
    noPidfd.pidfdOpen = &fakePidfdOpen;
    LinuxProcessActions noPidfdActions(fakeDumpTools(work.path, "exit 0\n"), noPidfd);
    EXPECT_FALSE(noPidfdActions.createDump(ownTarget(), dumps.path, stop.get_token()).has_value());
    EXPECT_FALSE(std::filesystem::exists(work.path / "gcore-args.txt")) << "gcore never ran";
}

// #4175, #4176: gdb writes into a file TaskSmack made first, owner-only from the start, and the dump published is that
// file, owner-only; one swapped for a link while gcore ran isn't published.
TEST(LinuxProcessActionsDumpTest, GdbWritesIntoAnOwnerOnlyFileTaskSmackMadeAndNoSwappedOneIsPublished)
{
    const TestSupport::ScopedTempDir work("tasksmack_dump_mode_tools");
    const TestSupport::ScopedTempDir dumps("tasksmack_dump_mode_out");
    const std::stop_source stop;
    // gcore refuses to write unless the file it's given is already there, 0600.
    LinuxProcessActions checked(fakeDumpTools(work.path, "[ \"$(stat -c %a \"$2.$3\")\" = 600 ] || exit 9\nprintf 'CORE' > \"$2.$3\"\n"),
                                syscallsWithPtrace(&ptraceAllowed));
    const ProcessDumpResult dump = checked.createDump(ownTarget(), dumps.path, stop.get_token());
    ASSERT_TRUE(dump.has_value()) << dump.error();
    EXPECT_EQ(std::filesystem::status(dump->file).permissions() & std::filesystem::perms::all,
              std::filesystem::perms::owner_read | std::filesystem::perms::owner_write);

    // A link put where gdb's file was, to a file with the core in it: refused, and the link's target left alone.
    const std::filesystem::path elsewhere = work.path / "elsewhere";
    std::ofstream(elsewhere) << "CORE";
    LinuxProcessActions swapped(fakeDumpTools(work.path, std::format("rm -f \"$2.$3\" && ln -s '{}' \"$2.$3\"\n", elsewhere.string())),
                                syscallsWithPtrace(&ptraceAllowed));
    const ProcessDumpResult refused = swapped.createDump(ownTarget(), dumps.path, stop.get_token());
    ASSERT_FALSE(refused.has_value());
    EXPECT_TRUE(refused.error().contains("isn't the file TaskSmack made")) << refused.error();
    EXPECT_TRUE(std::filesystem::exists(elsewhere));
}

// #4931 review: a core that is still TaskSmack's own but can't be reopened to make it private is removed, not left
// behind with only its reserved name given back.
TEST(LinuxProcessActionsDumpTest, ADumpThatCantBeReopenedIsRemovedNotLeftBehind)
{
    if (::geteuid() == 0)
    {
        GTEST_SKIP() << "root opens a mode-000 file anyway";
    }
    const TestSupport::ScopedTempDir work("tasksmack_dump_reopen_tools");
    const TestSupport::ScopedTempDir dumps("tasksmack_dump_reopen_out");
    const std::stop_source stop;
    // gcore writes the core, then takes every permission away, so TaskSmack can't reopen it.
    LinuxProcessActions unreadable(fakeDumpTools(work.path, "printf 'CORE' > \"$2.$3\" && chmod 000 \"$2.$3\"\n"),
                                   syscallsWithPtrace(&ptraceAllowed));
    const ProcessDumpResult refused = unreadable.createDump(ownTarget(), dumps.path, stop.get_token());
    ASSERT_FALSE(refused.has_value());
    EXPECT_TRUE(refused.error().contains("so it was removed")) << refused.error();
    EXPECT_EQ(filesIn(dumps.path), std::vector<std::string>{}) << "neither the core nor its reserved name is left";
}

TEST(LinuxProcessActionsDumpTest, ADumpSaysWhenItsFileCantBeCreatedOrNamed)
{
    const TestSupport::ScopedTempDir work("tasksmack_dump_name_tools");
    const TestSupport::ScopedTempDir dumps("tasksmack_dump_name_out");
    const std::stop_source stop;

    // gcore leaves a directory where its working file was (#4176: TaskSmack makes that file first): not the plain file
    // made, so it isn't published.
    LinuxProcessActions dirWriter(fakeDumpTools(work.path, "rm -f \"$2.$3\" && mkdir \"$2.$3\"\n"), syscallsWithPtrace(&ptraceAllowed));
    const ProcessDumpResult unnamed = dirWriter.createDump(ownTarget(), dumps.path, stop.get_token());
    ASSERT_FALSE(unnamed.has_value());
    EXPECT_TRUE(unnamed.error().contains("couldn't write a dump")) << unnamed.error() << ": no core was written into it";
    EXPECT_TRUE(filesIn(dumps.path).empty());

    if (::geteuid() == 0)
    {
        GTEST_SKIP() << "root writes into a read-only folder";
    }
    std::filesystem::permissions(dumps.path, std::filesystem::perms::owner_read | std::filesystem::perms::owner_exec);
    LinuxProcessActions actions(fakeDumpTools(work.path, "exit 0\n"), syscallsWithPtrace(&ptraceAllowed));
    const ProcessDumpResult readOnly = actions.createDump(ownTarget(), dumps.path, stop.get_token());
    std::filesystem::permissions(dumps.path, std::filesystem::perms::owner_all);
    ASSERT_FALSE(readOnly.has_value());
    EXPECT_TRUE(readOnly.error().starts_with("Couldn't create the dump file")) << readOnly.error();
}

TEST(LinuxProcessActionsTest, SyscallTraceSaysWhenStraceIsGoneOrTheTerminalCantStart)
{
    const TestSupport::ScopedTempDir dir("tasksmack_trace_gone");
    const SyscallTrace::Tools tools = fakeTraceTools(dir.path);
    LinuxProcessActions actions(tools, syscallsWithPtrace(&ptraceAllowed));
    std::filesystem::remove(tools.tracerPath);
    const auto gone = actions.launchSyscallTrace(ownTarget());
    EXPECT_FALSE(gone.success);
    EXPECT_NE(gone.errorMessage.find("no longer there"), std::string::npos) << gone.errorMessage;

    SyscallTrace::Tools brokenTerminal = fakeTraceTools(dir.path);
    brokenTerminal.terminal->path = brokenProgram(dir.path, "broken-terminal").string();
    LinuxProcessActions brokenActions(brokenTerminal, syscallsWithPtrace(&ptraceAllowed));
    const auto unstarted = brokenActions.launchSyscallTrace(ownTarget());
    EXPECT_FALSE(unstarted.success);
    EXPECT_NE(unstarted.errorMessage.find("broken-terminal"), std::string::npos) << unstarted.errorMessage;
    EXPECT_FALSE(std::filesystem::exists(dir.path / "argv.txt"));
}

TEST(LinuxProcessActionsTest, RunProgramSaysWhenTheProgramCantStart)
{
    if (::geteuid() == 0)
    {
        GTEST_SKIP() << "As root for another user, the program would run as them";
    }
    const TestSupport::ScopedTempDir dir("tasksmack_run_broken");
    LinuxProcessActions actions(SyscallTrace::Tools{});
    const auto result = actions.runProgram({.commandLine = brokenProgram(dir.path, "prog").string(), .asAdministrator = false});
    EXPECT_FALSE(result.success);
    EXPECT_NE(result.errorMessage.find("prog"), std::string::npos) << result.errorMessage;
}

TEST(LinuxProcessActionsTest, OpenFileLocationSaysWhenThePidfdCantOpenOrTheProcessExited)
{
    const TestSupport::ScopedTempDir dir("tasksmack_open_pidfd");
    LinuxProcessSyscalls syscalls = realProcessSyscalls();
    syscalls.pidfdOpen = &fakePidfdOpen;
    syscalls.pollPidfd = &fakePollPidfd;

    plan() = FaultPlan{};
    plan().openErrno = ENOSYS;
    LinuxProcessActions noPidfd = fileLocationActions(dir.path, true, syscalls);
    EXPECT_FALSE(noPidfd.openFileLocation(ownTarget()).success);
    EXPECT_EQ(plan().pollCalls, 0);

    // The poll is interrupted once, then says the process exited: the link read may not be its own.
    plan() = FaultPlan{};
    plan().pollEintrs = 1;
    plan().pollResult = 1;
    LinuxProcessActions exited = fileLocationActions(dir.path, true, syscalls);
    const auto result = exited.openFileLocation(ownTarget());
    EXPECT_FALSE(result.success);
    EXPECT_EQ(result.errorMessage, "The process exited");
    EXPECT_EQ(plan().pollCalls, 2);
    EXPECT_TRUE(showItems().uris.empty());
}

// A zombie: its pidfd opens, its executable link can't be read any more, and its pidfd says it exited.
TEST(LinuxProcessActionsTest, OpenFileLocationOfAProcessThatHasExitedSaysSo)
{
    const pid_t child = fork();
    ASSERT_GE(child, 0);
    if (child == 0)
    {
        _exit(0);
    }
    // Exited but not reaped: /proc/<pid>/stat stays until the waitpid below.
    siginfo_t info{};
    ASSERT_EQ(::waitid(P_PID, static_cast<id_t>(child), &info, WEXITED | WNOWAIT), 0);
    std::ifstream stat(std::format("/proc/{}/stat", child));
    const std::string line((std::istreambuf_iterator<char>(stat)), std::istreambuf_iterator<char>());
    const ProcessTarget zombie{.pid = child, .startTimeTicks = ProcParsing::parseStatStartTime(line).value_or(0)};
    const TestSupport::ScopedTempDir dir("tasksmack_open_zombie");
    LinuxProcessActions actions = fileLocationActions(dir.path, true);

    const auto result = actions.openFileLocation(zombie);
    ::waitpid(child, nullptr, 0);

    EXPECT_FALSE(result.success);
    EXPECT_TRUE(showItems().uris.empty());
}

TEST(LinuxProcessActionsTest, OpenFileLocationSaysWhyWhenNeitherTheFileManagerNorXdgOpenCan)
{
    if (::geteuid() == 0)
    {
        GTEST_SKIP() << "As root for another user, ShowItems isn't tried and xdg-open runs as them";
    }
    const TestSupport::ScopedTempDir dir("tasksmack_open_nothing");

    // Any other reason the link can't be read is named.
    LinuxProcessSyscalls looping = realProcessSyscalls();
    looping.executableLink = &failingExecutableLink;
    linkError() = ELOOP;
    LinuxProcessActions loopActions = fileLocationActions(dir.path, true, looping);
    const auto unreadable = loopActions.openFileLocation(ownTarget());
    EXPECT_FALSE(unreadable.success);
    EXPECT_EQ(unreadable.errorMessage, std::format("Its executable can't be read: {}", std::system_category().message(ELOOP)));

    // No file manager answers and there is no xdg-open.
    showItems() = ShowItemsFake{.uris = {}, .answers = false};
    LinuxProcessSyscalls syscalls = realProcessSyscalls();
    syscalls.showItemInFileManager = &fakeShowItems;
    LinuxProcessActions noOpener(SyscallTrace::Tools{}, syscalls);
    const auto nothing = noOpener.openFileLocation(ownTarget());
    EXPECT_FALSE(nothing.success);
    if (noOpener.actionCapabilities().canOpenFileLocation) // built with D-Bus: ShowItems was tried
    {
        EXPECT_EQ(nothing.errorMessage, "No file manager answered, and xdg-open isn't installed");
    }

    // An xdg-open that can't start.
    LinuxProcessActions brokenOpener(SyscallTrace::Tools{.tracerPath = {},
                                                         .terminal = std::nullopt,
                                                         .coreDumperPath = {},
                                                         .folderOpenerPath = brokenProgram(dir.path, "xdg-open").string(),
                                                         .elevatorPath = {}},
                                     syscalls);
    const auto unstarted = brokenOpener.openFileLocation(ownTarget());
    EXPECT_FALSE(unstarted.success);
    EXPECT_NE(unstarted.errorMessage.find("xdg-open"), std::string::npos) << unstarted.errorMessage;
}

// #3066: Close connection on this process's own socket: the descriptor is found by inode, copied with
// pidfd_getfd() and shut down, so the other end of the pair reads end-of-file at once; this process's own
// descriptor stays open.
TEST(LinuxProcessActionsTest, CloseConnectionShutsDownTheSocketTheProcessHolds)
{
    std::array<int, 2> pair{-1, -1};
    ASSERT_EQ(::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair.data()), 0);
    const Posix::FdGuard first(pair[0]);
    const Posix::FdGuard second(pair[1]);
    struct stat info{};
    ASSERT_EQ(::fstat(pair[0], &info), 0);

    LinuxProcessControl control;
    EXPECT_TRUE(control.actionCapabilities().canCloseConnections);
    const ProcessActionResult result = control.closeConnection(ownTarget(), info.st_ino);
    if (!result.success && result.errorMessage.contains("Linux 5.6"))
    {
        GTEST_SKIP() << "pidfd_getfd() needs Linux 5.6";
    }
    ASSERT_TRUE(result.success) << result.errorMessage;
    std::array<char, 1> byte{};
    EXPECT_EQ(::recv(pair[1], byte.data(), byte.size(), MSG_DONTWAIT), 0) << "the peer sees the connection end";
    EXPECT_GE(::fcntl(pair[0], F_GETFD), 0) << "the process's own descriptor stays open";

    // A socket the process doesn't hold, and no socket at all, are refused.
    const ProcessActionResult notHeld = control.closeConnection(ownTarget(), 1);
    EXPECT_FALSE(notHeld.success);
    EXPECT_TRUE(notHeld.errorMessage.contains("no longer holds")) << notHeld.errorMessage;
    EXPECT_FALSE(control.closeConnection(ownTarget(), 0).success);
    const ProcessActionResult noPid = control.closeConnection({.pid = 0, .startTimeTicks = 0}, info.st_ino);
    EXPECT_FALSE(noPid.success);
    EXPECT_EQ(noPid.errorMessage, "Invalid PID");
}

/// The descriptor a fake /proc scan finds, standing in for one the process reused since (#3295).
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables) - a plain function pointer hook can't capture
int g_ScannedFd = -1;

// #3295: the descriptor copied is checked before it's shut down. One the process closed and reused for another
// socket since the scan isn't shut down in the picked one's place; a listening socket is refused, as is init.
TEST(LinuxProcessActionsTest, CloseConnectionShutsDownOnlyTheSocketPickedAndNeverAListener)
{
    std::array<int, 2> picked{-1, -1};
    std::array<int, 2> reused{-1, -1};
    ASSERT_EQ(::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, picked.data()), 0);
    ASSERT_EQ(::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, reused.data()), 0);
    const Posix::FdGuard pickedA(picked[0]);
    const Posix::FdGuard pickedB(picked[1]);
    const Posix::FdGuard reusedA(reused[0]);
    const Posix::FdGuard reusedB(reused[1]);
    struct stat pickedInfo{};
    ASSERT_EQ(::fstat(picked[0], &pickedInfo), 0);

    // The scan found the picked socket's number, but by the copy it holds the other socket.
    LinuxProcessSyscalls syscalls = realProcessSyscalls();
    syscalls.socketDescriptor = [](std::int32_t, std::uint64_t) -> std::expected<int, int>
    {
        return g_ScannedFd;
    };
    g_ScannedFd = reused[0];
    LinuxProcessControl control(syscalls);
    const ProcessActionResult moved = control.closeConnection(ownTarget(), pickedInfo.st_ino);
    if (!moved.success && moved.errorMessage.contains("Linux 5.6"))
    {
        GTEST_SKIP() << "pidfd_getfd() needs Linux 5.6";
    }
    EXPECT_FALSE(moved.success);
    EXPECT_TRUE(moved.errorMessage.contains("no longer holds")) << moved.errorMessage;
    std::array<char, 1> byte{};
    EXPECT_EQ(::recv(reused[1], byte.data(), byte.size(), MSG_DONTWAIT), -1) << "the other socket is still connected";
    EXPECT_EQ(errno, EAGAIN);

    // A listening socket: refused, and still accepting afterwards.
    const Posix::FdGuard listener(::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0));
    ASSERT_GE(listener.get(), 0);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    ASSERT_EQ(::bind(listener.get(), reinterpret_cast<const sockaddr*>(&address), sizeof(address)),
              0); // the sockets API
    ASSERT_EQ(::listen(listener.get(), 1), 0);
    struct stat listenerInfo{};
    ASSERT_EQ(::fstat(listener.get(), &listenerInfo), 0);
    g_ScannedFd = listener.get();
    const ProcessActionResult listening = control.closeConnection(ownTarget(), listenerInfo.st_ino);
    EXPECT_FALSE(listening.success);
    EXPECT_TRUE(listening.errorMessage.contains("listening")) << listening.errorMessage;
    int stillListening = 0;
    socklen_t size = sizeof(stillListening);
    ASSERT_EQ(::getsockopt(listener.get(), SOL_SOCKET, SO_ACCEPTCONN, &stillListening, &size), 0);
    EXPECT_NE(stillListening, 0) << "the listener wasn't shut down";

    // Init is refused before anything is looked up.
    const ProcessActionResult init = control.closeConnection({.pid = 1, .startTimeTicks = 1}, pickedInfo.st_ino);
    EXPECT_FALSE(init.success);
    EXPECT_TRUE(init.errorMessage.contains("init")) << init.errorMessage;
}

// #3066: pidfd_getfd() refused (another user's process, without CAP_SYS_PTRACE) is a permission refusal, so
// BrokeredProcessActions retries it through the helper.
TEST(LinuxProcessActionsTest, CloseConnectionWithoutPtraceAccessIsAPermissionRefusal)
{
    LinuxProcessSyscalls syscalls = realProcessSyscalls();
    syscalls.socketDescriptor = [](std::int32_t, std::uint64_t) -> std::expected<int, int>
    {
        return 5;
    };
    syscalls.pidfdGetfd = [](int, int)
    {
        errno = EPERM;
        return -1;
    };
    LinuxProcessControl control(syscalls);
    const ProcessActionResult result = control.closeConnection(ownTarget(), 42);
    EXPECT_FALSE(result.success);
    EXPECT_TRUE(result.permissionDenied);
}

/// The descriptor the faked pidfd_getfd() hands back, and the errno it or shutdown() fails with (#3374).
// NOLINTBEGIN(cppcoreguidelines-avoid-non-const-global-variables) - plain function pointer hooks can't capture
int g_CopiedFd = -1;
int g_ScanErrno = 0;
int g_GetfdErrno = 0;
int g_ShutdownErrno = 0;
// NOLINTEND(cppcoreguidelines-avoid-non-const-global-variables)

// #3374: every way closing a connection can fail after the identity check says what it was, and only a permission
// error reads as a refusal (which BrokeredProcessActions retries through the helper).
TEST(LinuxProcessActionsTest, CloseConnectionSaysWhichStepFailedAndOnlyPermissionIsARefusal)
{
    LinuxProcessSyscalls syscalls = realProcessSyscalls();
    syscalls.socketDescriptor = [](std::int32_t, std::uint64_t) -> std::expected<int, int>
    {
        if (g_ScanErrno != 0)
        {
            return std::unexpected(g_ScanErrno);
        }
        return 5;
    };
    syscalls.pidfdGetfd = [](int, int)
    {
        if (g_GetfdErrno != 0)
        {
            errno = g_GetfdErrno;
            return -1;
        }
        return ::fcntl(g_CopiedFd, F_DUPFD_CLOEXEC, 0); // a copy of a real connected socket
    };
    syscalls.shutdownSocket = [](int)
    {
        errno = g_ShutdownErrno;
        return g_ShutdownErrno == 0 ? 0 : -1;
    };
    LinuxProcessControl control(syscalls);
    const auto close = [&control](std::uint64_t inode, int scanErrno, int getfdErrno, int shutdownErrno)
    {
        g_ScanErrno = scanErrno;
        g_GetfdErrno = getfdErrno;
        g_ShutdownErrno = shutdownErrno;
        return control.closeConnection(ownTarget(), inode);
    };

    // The /proc scan: the socket is gone, the scan was refused, or it failed some other way.
    ProcessActionResult result = close(42, ENOENT, 0, 0);
    EXPECT_FALSE(result.success);
    EXPECT_TRUE(result.errorMessage.contains("no longer holds this socket")) << result.errorMessage;
    EXPECT_FALSE(result.permissionDenied);
    result = close(42, EACCES, 0, 0);
    EXPECT_FALSE(result.success);
    EXPECT_TRUE(result.permissionDenied);
    result = close(42, EIO, 0, 0);
    EXPECT_FALSE(result.success);
    EXPECT_FALSE(result.permissionDenied);
    EXPECT_EQ(result.errorMessage, std::system_category().message(EIO));

    // pidfd_getfd(): missing before Linux 5.6, or failing other than by permission.
    result = close(42, 0, ENOSYS, 0);
    EXPECT_FALSE(result.success);
    EXPECT_TRUE(result.errorMessage.contains("Linux 5.6")) << result.errorMessage;
    EXPECT_FALSE(result.permissionDenied);
    result = close(42, 0, EBADF, 0);
    EXPECT_FALSE(result.success);
    EXPECT_FALSE(result.permissionDenied);
    EXPECT_EQ(result.errorMessage, std::system_category().message(EBADF));

    // shutdown() on the copy of a real connected socket: not connected, or another error.
    std::array<int, 2> pair{-1, -1};
    ASSERT_EQ(::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair.data()), 0);
    const Posix::FdGuard pairA(pair[0]);
    const Posix::FdGuard pairB(pair[1]);
    struct stat info{};
    ASSERT_EQ(::fstat(pair[0], &info), 0);
    g_CopiedFd = pair[0];
    result = close(info.st_ino, 0, 0, ENOTCONN);
    EXPECT_FALSE(result.success);
    EXPECT_TRUE(result.errorMessage.contains("isn't connected")) << result.errorMessage;
    result = close(info.st_ino, 0, 0, EIO);
    EXPECT_FALSE(result.success);
    EXPECT_EQ(result.errorMessage, std::system_category().message(EIO));
    result = close(info.st_ino, 0, 0, 0);
    EXPECT_TRUE(result.success) << result.errorMessage;
    g_CopiedFd = -1;
}

// --- Efficiency mode (#3202) ---------------------------------------------------------------------------

TEST(LinuxEfficiencyModeTest, TheCgroupFilesAndTheRestoreRules)
{
    using namespace LinuxEfficiency;
    EXPECT_EQ(unifiedCgroupPath("12:cpu:/x\n0::/user.slice/app-x.scope\n"), std::optional<std::string>("user.slice/app-x.scope"));
    EXPECT_EQ(unifiedCgroupPath("0::/\n"), std::optional<std::string>(""));
    EXPECT_EQ(unifiedCgroupPath("12:cpu:/x\n"), std::nullopt);
    EXPECT_EQ(parseCpuWeight("100\n"), std::optional<int>(100));
    EXPECT_EQ(parseCpuWeight("0"), std::nullopt);
    EXPECT_EQ(parseCpuWeight("10001"), std::nullopt);
    EXPECT_EQ(parseCpuWeight("max"), std::nullopt);
    EXPECT_TRUE(onlyProcessIn("4242\n", 4242));
    EXPECT_FALSE(onlyProcessIn("4242\n4343\n", 4242));
    EXPECT_FALSE(onlyProcessIn("4343\n", 4242));
    EXPECT_FALSE(onlyProcessIn("", 4242));
    EXPECT_FALSE(onlyProcessIn("x\n", 4242));
    EXPECT_EQ(niceToRestore(19, 5), std::optional<std::int32_t>(5));
    EXPECT_EQ(niceToRestore(19, std::nullopt), std::optional<std::int32_t>(0));
    EXPECT_EQ(niceToRestore(10, 5), std::nullopt) << "changed since: left alone";
    EXPECT_EQ(weightToRestore(1, 80), std::optional<int>(80));
    EXPECT_EQ(weightToRestore(1, std::nullopt), std::optional<int>(DEFAULT_CPU_WEIGHT));
    EXPECT_EQ(weightToRestore(50, 80), std::nullopt);
    EXPECT_EQ(weightToRestore(std::nullopt, 80), std::nullopt);
    EXPECT_TRUE(isEfficiencyNice(19));
    EXPECT_FALSE(isEfficiencyNice(10));

    // #3330: a remembered process is forgotten only when its exit is certain.
    EXPECT_FALSE(rememberedProcessExited(500, false, 500)) << "the same process";
    EXPECT_TRUE(rememberedProcessExited(501, false, 500)) << "its PID now holds another process";
    EXPECT_TRUE(rememberedProcessExited(std::nullopt, true, 500)) << "its /proc entry is gone";
    EXPECT_FALSE(rememberedProcessExited(std::nullopt, false, 500)) << "a read that failed otherwise says nothing";
}

/// What the faked nice and cgroup calls see and do, for Efficiency mode.
struct EfficiencyPlan
{
    std::optional<std::int32_t> nice = 5;
    std::optional<std::string> procCgroup = std::string("0::/user.slice/app-test.scope\n");
    std::map<std::string, std::string> files{{"cgroup.procs", "self\n"}, {"cpu.weight", "100\n"}};
    int writeErrno = 0;
    std::vector<std::pair<std::string, std::string>> writes;  ///< {file, value}
    std::string readableCgroup = "user.slice/app-test.scope"; ///< The one cgroup whose files exist (#3331)
    std::string lastWriteCgroup;                              ///< The cgroup the last write went to
    std::uint64_t readableCgroupId = 1;                       ///< readableCgroup's identity (#3331)
    int identityErrno = 0;                                    ///< Set: reading a cgroup's identity fails with this (#3331)
    bool replaceAtWrite = false; ///< The cgroup is replaced at its path just as a checked write opens it (#3331)
};

EfficiencyPlan& efficiency()
{
    static EfficiencyPlan state;
    return state;
}

std::optional<std::int32_t> fakeCurrentNice(std::int32_t /*pid*/)
{
    return efficiency().nice;
}

std::optional<std::string> fakeProcCgroup(std::int32_t /*pid*/)
{
    return efficiency().procCgroup;
}

std::optional<std::string> fakeReadCgroupFile(const std::string& cgroup, std::string_view file)
{
    if (cgroup != efficiency().readableCgroup)
    {
        return std::nullopt;
    }
    const auto found = efficiency().files.find(std::string(file));
    return found == efficiency().files.end() ? std::nullopt : std::optional(found->second);
}

std::expected<std::uint64_t, int> fakeCgroupIdentity(const std::string& cgroup)
{
    if (efficiency().identityErrno != 0)
    {
        return std::unexpected(efficiency().identityErrno);
    }
    if (cgroup != efficiency().readableCgroup)
    {
        return std::unexpected(ENOENT);
    }
    return efficiency().readableCgroupId;
}

int fakeWriteCgroupFile(const std::string& cgroup, std::string_view file, const std::string& value);

int fakeWriteCgroupFileOf(const std::string& cgroup, std::uint64_t identity, std::string_view file, const std::string& value)
{
    if (std::exchange(efficiency().replaceAtWrite, false))
    {
        ++efficiency().readableCgroupId;
    }
    if (cgroup != efficiency().readableCgroup || identity != efficiency().readableCgroupId)
    {
        return ESTALE;
    }
    return fakeWriteCgroupFile(cgroup, file, value);
}

int fakeWriteCgroupFile(const std::string& cgroup, std::string_view file, const std::string& value)
{
    efficiency().lastWriteCgroup = cgroup;
    if (efficiency().writeErrno != 0)
    {
        return efficiency().writeErrno;
    }
    efficiency().writes.emplace_back(file, value);
    efficiency().files[std::string(file)] = value + "\n";
    return 0;
}

/// The faked calls Efficiency mode makes, as LinuxEfficiencyModeActionTest's objects have them.
LinuxProcessSyscalls fakeEfficiencySyscalls()
{
    return LinuxProcessSyscalls{.pidfdOpen = &fakePidfdOpen,
                                .pidfdSendSignal = &fakePidfdSendSignal,
                                .pollPidfd = &fakePollPidfd,
                                .setPriority = &fakeSet,
                                .ioprioSet = &fakeSet,
                                .ioprioGet = &fakeIoprioGet,
                                .setAffinity = &fakeSetAffinity,
                                .currentNice = &fakeCurrentNice,
                                .procCgroup = &fakeProcCgroup,
                                .readCgroupFile = &fakeReadCgroupFile,
                                .writeCgroupFile = &fakeWriteCgroupFile,
                                .cgroupIdentity = &fakeCgroupIdentity,
                                .writeCgroupFileOf = &fakeWriteCgroupFileOf};
}

class LinuxEfficiencyModeActionTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        plan() = FaultPlan{};
        efficiency() = EfficiencyPlan{};
        efficiency().files["cgroup.procs"] = std::to_string(ownTarget().pid) + "\n"; // alone in its cgroup
    }

    LinuxProcessControl m_Control{fakeEfficiencySyscalls()};
};

TEST_F(LinuxEfficiencyModeActionTest, OnSetsNice19AndTheMinimumWeightAndOffPutsBothBack)
{
    EXPECT_TRUE(m_Control.actionCapabilities().canSetEfficiencyMode);
    const ProcessActionResult on = m_Control.setEfficiencyMode(ownTarget(), true);
    ASSERT_TRUE(on.success) << on.errorMessage;
    EXPECT_TRUE(on.successNote.empty()) << on.successNote;
    EXPECT_GT(plan().setCalls, 0) << "every thread reniced";
    EXPECT_EQ(efficiency().writes, (std::vector<std::pair<std::string, std::string>>{{"cpu.weight", "1"}}));

    // Off: the nice it had (5) and the weight (100), the process still at nice 19 and weight 1.
    efficiency().nice = 19;
    plan().setCalls = 0;
    const ProcessActionResult off = m_Control.setEfficiencyMode(ownTarget(), false);
    ASSERT_TRUE(off.success) << off.errorMessage;
    EXPECT_GT(plan().setCalls, 0);
    EXPECT_EQ(efficiency().writes.back(), (std::pair<std::string, std::string>{"cpu.weight", "100"}));
}

TEST_F(LinuxEfficiencyModeActionTest, OnlyTheNiceChangesWhereTheWeightCantOrShouldnt)
{
    // Shared with other processes: their weight would drop too.
    efficiency().files["cgroup.procs"] = std::to_string(ownTarget().pid) + "\n1\n";
    ProcessActionResult result = m_Control.setEfficiencyMode(ownTarget(), true);
    ASSERT_TRUE(result.success);
    EXPECT_TRUE(result.successNote.contains("shares its cgroup")) << result.successNote;
    EXPECT_TRUE(efficiency().writes.empty());

    // No CPU controller in its cgroup.
    efficiency().files["cgroup.procs"] = std::to_string(ownTarget().pid) + "\n";
    efficiency().files.erase("cpu.weight");
    result = m_Control.setEfficiencyMode(ownTarget(), true);
    EXPECT_TRUE(result.successNote.contains("no CPU controller")) << result.successNote;

    // The weight can't be written (the helper's sandbox, another user's cgroup).
    efficiency().files["cpu.weight"] = "100\n";
    efficiency().writeErrno = EACCES;
    result = m_Control.setEfficiencyMode(ownTarget(), true);
    ASSERT_TRUE(result.success);
    EXPECT_TRUE(result.successNote.contains("can't be changed")) << result.successNote;

    // In the root cgroup, or in none TaskSmack can read.
    efficiency().procCgroup = std::string("0::/\n");
    EXPECT_TRUE(m_Control.setEfficiencyMode(ownTarget(), true).successNote.contains("cgroup of its own"));
    efficiency().procCgroup = std::nullopt;
    EXPECT_TRUE(m_Control.setEfficiencyMode(ownTarget(), true).successNote.contains("cgroup of its own"));
    EXPECT_TRUE(efficiency().writes.empty());

    // Already at the minimum: nothing to write, nothing to say.
    efficiency().procCgroup = std::string("0::/user.slice/app-test.scope\n");
    efficiency().writeErrno = 0;
    efficiency().files["cpu.weight"] = "1\n";
    result = m_Control.setEfficiencyMode(ownTarget(), true);
    EXPECT_TRUE(result.successNote.empty()) << result.successNote;
    EXPECT_TRUE(efficiency().writes.empty());
}

TEST_F(LinuxEfficiencyModeActionTest, OffWithoutMemoryRestoresTheDefaultsAndLeavesAChangedNiceAlone)
{
    // TaskSmack restarted since on: nice 19 goes back to 0, the minimum weight to the default.
    efficiency().nice = 19;
    efficiency().files["cpu.weight"] = "1\n";
    ProcessActionResult off = m_Control.setEfficiencyMode(ownTarget(), false);
    ASSERT_TRUE(off.success) << off.errorMessage;
    EXPECT_GT(plan().setCalls, 0);
    EXPECT_EQ(efficiency().writes.back(), (std::pair<std::string, std::string>{"cpu.weight", "100"}));

    // A nice someone changed since is left alone; a weight not at the minimum too.
    plan().setCalls = 0;
    efficiency().writes.clear();
    efficiency().nice = 10;
    efficiency().files["cpu.weight"] = "50\n";
    off = m_Control.setEfficiencyMode(ownTarget(), false);
    ASSERT_TRUE(off.success) << off.errorMessage;
    EXPECT_EQ(plan().setCalls, 0);
    EXPECT_TRUE(efficiency().writes.empty());

    // Shared, and not remembered: the cgroup's weight isn't this process's to put back.
    efficiency().files["cpu.weight"] = "1\n";
    efficiency().files["cgroup.procs"] = std::to_string(ownTarget().pid) + "\n1\n";
    EXPECT_TRUE(m_Control.setEfficiencyMode(ownTarget(), false).success);
    EXPECT_TRUE(efficiency().writes.empty());

    // A weight that can't be put back is said.
    efficiency().files["cgroup.procs"] = std::to_string(ownTarget().pid) + "\n";
    efficiency().writeErrno = EACCES;
    efficiency().nice = 19;
    off = m_Control.setEfficiencyMode(ownTarget(), false);
    ASSERT_TRUE(off.success);
    EXPECT_TRUE(off.successNote.contains("still the minimum")) << off.successNote;
}

TEST_F(LinuxEfficiencyModeActionTest, ARefusedNiceIsAPermissionRefusalAndTouchesNoCgroup)
{
    plan().setErrno = EPERM;
    const ProcessActionResult result = m_Control.setEfficiencyMode(ownTarget(), true);
    EXPECT_FALSE(result.success);
    EXPECT_TRUE(result.permissionDenied) << result.errorMessage;
    EXPECT_TRUE(efficiency().writes.empty());

    EXPECT_FALSE(m_Control.setEfficiencyMode({.pid = 0, .startTimeTicks = 1}, true).success);
    ProcessTarget reused = ownTarget();
    reused.startTimeTicks += 1;
    efficiency().nice = 10; // off with a changed nice still confirms the target
    EXPECT_FALSE(m_Control.setEfficiencyMode(reused, false).success);
}

TEST_F(LinuxEfficiencyModeActionTest, OffAfterAnOnThatKeptTheWeightPutsBackOnlyTheNice)
{
    efficiency().files["cgroup.procs"] = std::to_string(ownTarget().pid) + "\n1\n"; // shared: weight kept
    ASSERT_TRUE(m_Control.setEfficiencyMode(ownTarget(), true).success);
    efficiency().files["cgroup.procs"] = std::to_string(ownTarget().pid) + "\n"; // alone by now
    efficiency().files["cpu.weight"] = "1\n";                                    // and someone set the minimum
    efficiency().nice = 19;
    const ProcessActionResult off = m_Control.setEfficiencyMode(ownTarget(), false);
    ASSERT_TRUE(off.success) << off.errorMessage;
    EXPECT_TRUE(efficiency().writes.empty()) << "on didn't lower it, so off doesn't raise it";
}

// #3296: the on remembered nice 10 and weight 50, and the off was refused (raising the priority back from
// nice 19 needs CAP_SYS_NICE). The memory still says 10 is what off puts back; once something with the
// privilege (an Administrator session, since #3580 removed the helper) has set it, the in-process off puts
// back only the weight and forgets the on.
TEST_F(LinuxEfficiencyModeActionTest, ARefusedOffKeepsTheNiceToPutBack)
{
    efficiency().nice = 10;
    efficiency().files["cpu.weight"] = "50\n";
    EXPECT_EQ(m_Control.efficiencyNiceToRestoreForTesting(ownTarget()), std::nullopt) << "nothing remembered before the on";
    ASSERT_TRUE(m_Control.setEfficiencyMode(ownTarget(), true).success);
    efficiency().nice = 19;
    plan().setErrno = EPERM;
    const ProcessActionResult refused = m_Control.setEfficiencyMode(ownTarget(), false);
    ASSERT_TRUE(refused.permissionDenied) << refused.errorMessage;
    EXPECT_EQ(m_Control.efficiencyNiceToRestoreForTesting(ownTarget()), std::optional<std::int32_t>(10))
        << "a refused off keeps the memory";

    // Someone changed the nice since: off would leave it, so there's nothing to put back.
    efficiency().nice = 15;
    EXPECT_EQ(m_Control.efficiencyNiceToRestoreForTesting(ownTarget()), std::nullopt);

    // Something with the privilege set nice 10; the in-process off then puts back only the weight, and forgets the on.
    plan().setErrno = 0;
    plan().setCalls = 0;
    efficiency().nice = 10;
    efficiency().writes.clear();
    const ProcessActionResult rest = m_Control.setEfficiencyMode(ownTarget(), false);
    ASSERT_TRUE(rest.success) << rest.errorMessage;
    EXPECT_EQ(plan().setCalls, 0);
    EXPECT_EQ(efficiency().writes, (std::vector<std::pair<std::string, std::string>>{{"cpu.weight", "50"}}));
    efficiency().nice = 19;
    EXPECT_EQ(m_Control.efficiencyNiceToRestoreForTesting(ownTarget()), std::nullopt) << "forgotten";
}

// #3330: the Processes tab and Process Details each have their own actions object. On through one is remembered
// for an off through the other: objects with faked calls share it when given one memory, and the real ones share
// the process-wide one.
TEST_F(LinuxEfficiencyModeActionTest, AnOnThroughOneObjectIsPutBackByAnOffThroughAnother)
{
    const std::shared_ptr<LinuxProcessControl::EfficiencyMemory> memory = LinuxProcessControl::makeEfficiencyMemory();
    const LinuxProcessSyscalls fakes = fakeEfficiencySyscalls();
    LinuxProcessControl processesTab(fakes, memory);
    LinuxProcessControl processDetails(fakes, memory);
    efficiency().files["cpu.weight"] = "50\n";
    ASSERT_TRUE(processesTab.setEfficiencyMode(ownTarget(), true).success);
    efficiency().nice = 19;
    plan().setCalls = 0;
    const ProcessActionResult off = processDetails.setEfficiencyMode(ownTarget(), false);
    ASSERT_TRUE(off.success) << off.errorMessage;
    EXPECT_EQ(plan().lastSetValue, 5) << "the nice on found, not 0";
    EXPECT_EQ(efficiency().writes.back(), (std::pair<std::string, std::string>{"cpu.weight", "50"})) << "and its weight, not 100";
    EXPECT_EQ(processesTab.efficiencyNiceToRestoreForTesting(ownTarget()), std::nullopt) << "forgotten by both";

    // An object with a memory of its own (the fixture's) never sees another's on.
    ASSERT_TRUE(processesTab.setEfficiencyMode(ownTarget(), true).success);
    EXPECT_EQ(m_Control.efficiencyNiceToRestoreForTesting(ownTarget()), std::nullopt);
    EXPECT_EQ(processDetails.efficiencyNiceToRestoreForTesting(ownTarget()), std::optional<std::int32_t>(19));
}

// #3332: an off that can't find, read or write the weight on lowered says so and keeps the memory, so turning it
// off again (once it can) puts the remembered weight back rather than leaving it at the minimum unannounced.
TEST_F(LinuxEfficiencyModeActionTest, AnOffThatCantPutTheWeightBackSaysSoAndKeepsTheMemory)
{
    efficiency().files["cpu.weight"] = "50\n";
    ASSERT_TRUE(m_Control.setEfficiencyMode(ownTarget(), true).success); // weight 50 lowered to 1
    efficiency().nice = 19;

    // Its cgroup's weight can't be read.
    efficiency().files.erase("cpu.weight");
    ProcessActionResult off = m_Control.setEfficiencyMode(ownTarget(), false);
    ASSERT_TRUE(off.success) << off.errorMessage;
    EXPECT_EQ(off.successNote, "its cgroup's CPU weight wasn't put back: it can't be read");
    EXPECT_EQ(m_Control.rememberedEfficiencyCount(), 1U) << "kept for another try";

    // The weight can't be written.
    efficiency().nice = 5; // put back by the off above
    efficiency().files["cpu.weight"] = "1\n";
    efficiency().writeErrno = EACCES;
    off = m_Control.setEfficiencyMode(ownTarget(), false);
    EXPECT_TRUE(off.successNote.contains("still the minimum")) << off.successNote;
    EXPECT_EQ(m_Control.rememberedEfficiencyCount(), 1U);

    // Once it can: the remembered weight, and the memory goes.
    efficiency().writeErrno = 0;
    efficiency().writes.clear();
    off = m_Control.setEfficiencyMode(ownTarget(), false);
    EXPECT_TRUE(off.successNote.empty()) << off.successNote;
    EXPECT_EQ(efficiency().writes, (std::vector<std::pair<std::string, std::string>>{{"cpu.weight", "50"}}));
    EXPECT_EQ(m_Control.rememberedEfficiencyCount(), 0U);
}

// #3332, #3374: after an off that couldn't put the weight back, the weight was raised by someone else and on lowers it
// again: that on's weight is the one now owed, so the next off puts it back rather than the older one.
TEST_F(LinuxEfficiencyModeActionTest, AnOnAfterAnUnfinishedOffThatLowersAgainOwesItsOwnWeight)
{
    efficiency().files["cpu.weight"] = "50\n";
    ASSERT_TRUE(m_Control.setEfficiencyMode(ownTarget(), true).success); // 50 lowered to 1
    efficiency().nice = 19;
    efficiency().writeErrno = EACCES;
    const ProcessActionResult unfinished = m_Control.setEfficiencyMode(ownTarget(), false);
    ASSERT_TRUE(unfinished.success) << unfinished.errorMessage;
    ASSERT_TRUE(unfinished.successNote.contains("still the minimum")) << unfinished.successNote;
    ASSERT_EQ(m_Control.rememberedEfficiencyCount(), 1U);

    // Raised to 80 meanwhile; on lowers it again.
    efficiency().writeErrno = 0;
    efficiency().files["cpu.weight"] = "80\n";
    efficiency().nice = 5;
    ASSERT_TRUE(m_Control.setEfficiencyMode(ownTarget(), true).success);
    EXPECT_EQ(efficiency().writes.back(), (std::pair<std::string, std::string>{"cpu.weight", "1"}));
    efficiency().nice = 19;
    EXPECT_EQ(m_Control.efficiencyNiceToRestoreForTesting(ownTarget()), std::optional<std::int32_t>(5)) << "the nice this on found";
    efficiency().writes.clear();
    const ProcessActionResult off = m_Control.setEfficiencyMode(ownTarget(), false);
    ASSERT_TRUE(off.success) << off.errorMessage;
    EXPECT_TRUE(off.successNote.empty()) << off.successNote;
    EXPECT_EQ(efficiency().writes, (std::vector<std::pair<std::string, std::string>>{{"cpu.weight", "80"}}));
    EXPECT_EQ(m_Control.rememberedEfficiencyCount(), 0U);
}

// #3331: on lowered its cgroup's weight; the process has moved to another cgroup since. Off puts the weight back on
// the cgroup on lowered, not on the one the process is in now; and with that one gone, it says so and forgets.
TEST_F(LinuxEfficiencyModeActionTest, OffPutsTheWeightBackOnTheCgroupOnLoweredNotTheOneItMovedTo)
{
    efficiency().files["cpu.weight"] = "50\n";
    ASSERT_TRUE(m_Control.setEfficiencyMode(ownTarget(), true).success); // app-test.scope: 50 lowered to 1
    efficiency().nice = 19;
    efficiency().procCgroup = std::string("0::/user.slice/other.scope\n"); // moved
    efficiency().writes.clear();
    ProcessActionResult off = m_Control.setEfficiencyMode(ownTarget(), false);
    ASSERT_TRUE(off.success) << off.errorMessage;
    EXPECT_TRUE(off.successNote.empty()) << off.successNote;
    EXPECT_EQ(efficiency().lastWriteCgroup, "user.slice/app-test.scope") << "the cgroup on lowered";
    EXPECT_EQ(efficiency().writes, (std::vector<std::pair<std::string, std::string>>{{"cpu.weight", "50"}}));

    // Again, with the old cgroup gone: said, and nothing kept to retry.
    efficiency().procCgroup = std::string("0::/user.slice/app-test.scope\n");
    efficiency().nice = 5;
    efficiency().files["cpu.weight"] = "50\n";
    ASSERT_TRUE(m_Control.setEfficiencyMode(ownTarget(), true).success);
    efficiency().nice = 19;
    efficiency().procCgroup = std::string("0::/user.slice/other.scope\n");
    efficiency().readableCgroup = "user.slice/other.scope"; // app-test.scope has gone
    efficiency().writes.clear();
    off = m_Control.setEfficiencyMode(ownTarget(), false);
    ASSERT_TRUE(off.success) << off.errorMessage;
    EXPECT_EQ(off.successNote, "its old cgroup's CPU weight wasn't put back: that cgroup is gone");
    EXPECT_TRUE(efficiency().writes.empty()) << "the cgroup it moved to is left alone";
    EXPECT_EQ(m_Control.rememberedEfficiencyCount(), 0U);

    // The process's cgroup can't be read now (it hasn't necessarily moved): the cgroup on lowered gets its weight.
    efficiency().readableCgroup = "user.slice/app-test.scope";
    efficiency().procCgroup = std::string("0::/user.slice/app-test.scope\n");
    efficiency().nice = 5;
    efficiency().files["cpu.weight"] = "50\n";
    ASSERT_TRUE(m_Control.setEfficiencyMode(ownTarget(), true).success);
    efficiency().nice = 19;
    efficiency().procCgroup = std::nullopt;
    efficiency().writes.clear();
    off = m_Control.setEfficiencyMode(ownTarget(), false);
    EXPECT_TRUE(off.successNote.empty()) << off.successNote;
    EXPECT_EQ(efficiency().lastWriteCgroup, "user.slice/app-test.scope");
    EXPECT_EQ(efficiency().writes, (std::vector<std::pair<std::string, std::string>>{{"cpu.weight", "50"}}));
}

// #3374: on lowered its cgroup's weight, the process has moved since, and the old cgroup is still there but its weight
// can't be written. A process that left it won't bring it back, so off says why and forgets it rather than keeping
// it for a retry that can't succeed.
TEST_F(LinuxEfficiencyModeActionTest, AnOffAfterAMoveThatCantWriteTheOldCgroupSaysSoAndForgets)
{
    efficiency().files["cpu.weight"] = "50\n";
    ASSERT_TRUE(m_Control.setEfficiencyMode(ownTarget(), true).success); // app-test.scope: 50 lowered to 1
    ASSERT_EQ(m_Control.rememberedEfficiencyCount(), 1U);
    efficiency().nice = 19;
    efficiency().procCgroup = std::string("0::/user.slice/other.scope\n"); // moved; app-test.scope stays readable
    efficiency().writeErrno = EACCES;
    efficiency().writes.clear();
    efficiency().lastWriteCgroup.clear(); // so the check below sees off's write, not on's
    const ProcessActionResult off = m_Control.setEfficiencyMode(ownTarget(), false);
    ASSERT_TRUE(off.success) << off.errorMessage;
    EXPECT_EQ(off.successNote,
              "its old cgroup's CPU weight wasn't put back: it has moved to another cgroup, and the old one can't be changed");
    EXPECT_EQ(efficiency().lastWriteCgroup, "user.slice/app-test.scope") << "it tried the cgroup on lowered, not the new one";
    EXPECT_TRUE(efficiency().writes.empty());
    EXPECT_EQ(m_Control.rememberedEfficiencyCount(), 0U) << "nothing kept to retry";
}

// #3331: the cgroup on lowered was deleted and another made at its path, at weight 1, perhaps holding other
// processes. Off writes nothing into it: it says the old cgroup is gone and forgets.
TEST_F(LinuxEfficiencyModeActionTest, OffWritesNothingIntoAnotherCgroupMadeAtTheSamePath)
{
    efficiency().files["cpu.weight"] = "50\n";
    ASSERT_TRUE(m_Control.setEfficiencyMode(ownTarget(), true).success); // lowered, identity 1
    efficiency().nice = 19;
    efficiency().readableCgroupId = 2; // deleted and made again
    efficiency().files["cpu.weight"] = "1\n";
    efficiency().writes.clear();
    const ProcessActionResult off = m_Control.setEfficiencyMode(ownTarget(), false);
    ASSERT_TRUE(off.success) << off.errorMessage;
    EXPECT_EQ(off.successNote, "its old cgroup's CPU weight wasn't put back: that cgroup is gone");
    EXPECT_TRUE(efficiency().writes.empty());
    EXPECT_EQ(m_Control.rememberedEfficiencyCount(), 0U);
}

// #3331: an off left cgroup A's weight owed; the process moved to B and Efficiency mode was turned on again. That on
// lowers no second cgroup (one of the two would go unrecorded): it says only the priority was lowered.
TEST_F(LinuxEfficiencyModeActionTest, AnOnWhileAnotherCgroupsWeightIsOwedLowersNoSecondOne)
{
    efficiency().files["cpu.weight"] = "50\n";
    ASSERT_TRUE(m_Control.setEfficiencyMode(ownTarget(), true).success); // A: 50 lowered to 1
    efficiency().nice = 19;
    efficiency().writeErrno = EACCES;
    ASSERT_TRUE(m_Control.setEfficiencyMode(ownTarget(), false).successNote.contains("still the minimum"));

    efficiency().writeErrno = 0;
    efficiency().procCgroup = std::string("0::/user.slice/other.scope\n"); // moved to B
    efficiency().readableCgroup = "user.slice/other.scope";
    efficiency().files["cpu.weight"] = "80\n";
    efficiency().nice = 5;
    efficiency().writes.clear();
    const ProcessActionResult on = m_Control.setEfficiencyMode(ownTarget(), true);
    ASSERT_TRUE(on.success) << on.errorMessage;
    EXPECT_EQ(on.successNote, "only its priority was lowered: its earlier cgroup's CPU weight is still to be put back");
    EXPECT_TRUE(efficiency().writes.empty()) << "B's weight is left";
    EXPECT_EQ(m_Control.rememberedEfficiencyCount(), 1U) << "A's weight still owed";

    // And on again: still no second cgroup, the first on having cleared nothing that would let it through.
    EXPECT_EQ(m_Control.setEfficiencyMode(ownTarget(), true).successNote, on.successNote);
    EXPECT_TRUE(efficiency().writes.empty());
}

// #3331: on lowered cgroup A; A was replaced at the same path (at weight 100), and Efficiency mode turned on again with
// no off between. The old record is stale: it is dropped, the replacement lowered and recorded, and off puts its 100 back.
TEST_F(LinuxEfficiencyModeActionTest, AnOnAfterTheCgroupWasReplacedRecordsTheReplacement)
{
    efficiency().files["cpu.weight"] = "50\n";
    ASSERT_TRUE(m_Control.setEfficiencyMode(ownTarget(), true).success); // A, identity 1: 50 lowered to 1
    efficiency().readableCgroupId = 2;                                   // replaced at the same path
    efficiency().files["cpu.weight"] = "100\n";
    efficiency().nice = 19;
    efficiency().writes.clear();
    ASSERT_TRUE(m_Control.setEfficiencyMode(ownTarget(), true).success);
    EXPECT_EQ(efficiency().writes, (std::vector<std::pair<std::string, std::string>>{{"cpu.weight", "1"}})) << "the replacement, lowered";
    efficiency().writes.clear();
    const ProcessActionResult off = m_Control.setEfficiencyMode(ownTarget(), false);
    ASSERT_TRUE(off.success) << off.errorMessage;
    EXPECT_TRUE(off.successNote.empty()) << off.successNote;
    EXPECT_EQ(efficiency().writes, (std::vector<std::pair<std::string, std::string>>{{"cpu.weight", "100"}})) << "and put back";
    EXPECT_EQ(plan().lastSetValue, 5) << "the nice from before the first on, still owed";
    EXPECT_EQ(m_Control.rememberedEfficiencyCount(), 0U);
}

// #3331: the cgroup is replaced at its path after off's identity check but before its write. The write checks the
// identity on the directory it writes through, so the replacement gets nothing: off says the old cgroup is gone.
TEST_F(LinuxEfficiencyModeActionTest, ACgroupReplacedBetweenTheCheckAndTheWriteGetsNothing)
{
    efficiency().files["cpu.weight"] = "50\n";
    ASSERT_TRUE(m_Control.setEfficiencyMode(ownTarget(), true).success);
    efficiency().nice = 19;
    efficiency().writes.clear();
    efficiency().replaceAtWrite = true;
    const ProcessActionResult off = m_Control.setEfficiencyMode(ownTarget(), false);
    ASSERT_TRUE(off.success) << off.errorMessage;
    EXPECT_EQ(off.successNote, "its old cgroup's CPU weight wasn't put back: that cgroup is gone");
    EXPECT_TRUE(efficiency().writes.empty());
    EXPECT_EQ(m_Control.rememberedEfficiencyCount(), 0U);

    // And on: replaced just as it lowers, the replacement keeps its weight and nothing is recorded to put back.
    efficiency().nice = 5;
    efficiency().files["cpu.weight"] = "80\n";
    efficiency().replaceAtWrite = true;
    const ProcessActionResult on = m_Control.setEfficiencyMode(ownTarget(), true);
    ASSERT_TRUE(on.success) << on.errorMessage;
    EXPECT_EQ(on.successNote, "only its priority was lowered: its cgroup was replaced");
    EXPECT_TRUE(efficiency().writes.empty());
}

// #3331: on can't read its cgroup's identity: it lowers no weight (one it couldn't tell apart from a replacement later),
// only the priority, and says why; off then has no weight to put anywhere.
TEST_F(LinuxEfficiencyModeActionTest, AnOnThatCantCheckItsCgroupLowersOnlyThePriority)
{
    efficiency().files["cpu.weight"] = "50\n";
    efficiency().identityErrno = EACCES;
    const ProcessActionResult on = m_Control.setEfficiencyMode(ownTarget(), true);
    ASSERT_TRUE(on.success) << on.errorMessage;
    EXPECT_EQ(on.successNote, "only its priority was lowered: its cgroup can't be checked");
    EXPECT_TRUE(efficiency().writes.empty());

    efficiency().identityErrno = 0;
    efficiency().nice = 19;
    const ProcessActionResult off = m_Control.setEfficiencyMode(ownTarget(), false);
    ASSERT_TRUE(off.success) << off.errorMessage;
    EXPECT_TRUE(efficiency().writes.empty()) << "no weight was lowered, so none is put back";
    EXPECT_EQ(plan().lastSetValue, 5);
}

// #3331: the first on couldn't read its cgroup's identity, so it lowered no weight; a second on, once it can, lowers
// the weight. That weight is recorded, so off puts it back rather than leaving it at the minimum.
TEST_F(LinuxEfficiencyModeActionTest, ASecondOnThatLowersTheWeightRecordsIt)
{
    efficiency().files["cpu.weight"] = "50\n";
    efficiency().identityErrno = EACCES;
    ASSERT_EQ(m_Control.setEfficiencyMode(ownTarget(), true).successNote, "only its priority was lowered: its cgroup can't be checked");
    efficiency().identityErrno = 0;
    efficiency().nice = 19;
    ASSERT_TRUE(m_Control.setEfficiencyMode(ownTarget(), true).success);
    EXPECT_EQ(efficiency().writes, (std::vector<std::pair<std::string, std::string>>{{"cpu.weight", "1"}})) << "lowered by the second on";
    efficiency().writes.clear();
    const ProcessActionResult off = m_Control.setEfficiencyMode(ownTarget(), false);
    ASSERT_TRUE(off.success) << off.errorMessage;
    EXPECT_EQ(efficiency().writes, (std::vector<std::pair<std::string, std::string>>{{"cpu.weight", "50"}})) << "and put back";
    EXPECT_EQ(plan().lastSetValue, 5) << "the nice from before the first on";
}

// #3331: off can't check the cgroup on lowered (no permission now, say). That isn't "gone": the weight may still be
// owed, so the memory is kept, and an off once it can puts the weight back.
TEST_F(LinuxEfficiencyModeActionTest, OffThatCantCheckTheCgroupKeepsTheMemory)
{
    efficiency().files["cpu.weight"] = "50\n";
    ASSERT_TRUE(m_Control.setEfficiencyMode(ownTarget(), true).success);
    efficiency().nice = 19;
    efficiency().identityErrno = EACCES;
    ProcessActionResult off = m_Control.setEfficiencyMode(ownTarget(), false);
    ASSERT_TRUE(off.success) << off.errorMessage;
    EXPECT_TRUE(off.successNote.starts_with("its cgroup's CPU weight wasn't put back: its cgroup can't be checked")) << off.successNote;
    EXPECT_EQ(m_Control.rememberedEfficiencyCount(), 1U);

    efficiency().identityErrno = 0;
    efficiency().writes.clear();
    off = m_Control.setEfficiencyMode(ownTarget(), false);
    EXPECT_TRUE(off.successNote.empty()) << off.successNote;
    EXPECT_EQ(efficiency().writes, (std::vector<std::pair<std::string, std::string>>{{"cpu.weight", "50"}}));
    EXPECT_EQ(m_Control.rememberedEfficiencyCount(), 0U);
}

// #3332: an off that put the nice back but not the weight keeps the memory; the user then changes the nice and turns
// Efficiency mode on again. That on records the nice it finds (10), not the spent one (5), and keeps the weight still
// owed (50): the next off puts back 10 and 50.
TEST_F(LinuxEfficiencyModeActionTest, AnOnAfterAPartialOffRecordsTheNiceItFindsAndKeepsTheWeightOwed)
{
    efficiency().files["cpu.weight"] = "50\n";
    ASSERT_TRUE(m_Control.setEfficiencyMode(ownTarget(), true).success); // nice 5, weight 50 lowered to 1
    efficiency().nice = 19;
    efficiency().writeErrno = EACCES;
    ASSERT_TRUE(m_Control.setEfficiencyMode(ownTarget(), false).successNote.contains("still the minimum"));
    EXPECT_EQ(plan().lastSetValue, 5);
    EXPECT_EQ(m_Control.efficiencyNiceToRestoreForTesting(ownTarget()), std::nullopt) << "its nice is spent";

    efficiency().writeErrno = 0;
    efficiency().nice = 10; // the user's change
    ASSERT_TRUE(m_Control.setEfficiencyMode(ownTarget(), true).success);
    efficiency().nice = 19;
    EXPECT_EQ(m_Control.efficiencyNiceToRestoreForTesting(ownTarget()), std::optional<std::int32_t>(10));
    efficiency().writes.clear();
    ASSERT_TRUE(m_Control.setEfficiencyMode(ownTarget(), false).success);
    EXPECT_EQ(plan().lastSetValue, 10) << "the nice the second on found";
    EXPECT_EQ(efficiency().writes, (std::vector<std::pair<std::string, std::string>>{{"cpu.weight", "50"}})) << "the weight still owed";
    EXPECT_EQ(m_Control.rememberedEfficiencyCount(), 0U);
}

// #3332: a process already at nice 19 before on. The first off puts back 19 but not the weight; a second off, once it
// can, puts back only the weight: it doesn't take the spent record's nice 19 for Efficiency mode's and move it to 0.
TEST_F(LinuxEfficiencyModeActionTest, ARetriedOffLeavesAPriorityTheFirstOffAlreadyPutBack)
{
    efficiency().nice = 19; // its own nice, before on
    efficiency().files["cpu.weight"] = "50\n";
    ASSERT_TRUE(m_Control.setEfficiencyMode(ownTarget(), true).success);
    efficiency().writeErrno = EACCES;
    ASSERT_TRUE(m_Control.setEfficiencyMode(ownTarget(), false).successNote.contains("still the minimum"));
    EXPECT_EQ(plan().lastSetValue, 19) << "its own nice, put back";

    efficiency().writeErrno = 0;
    efficiency().writes.clear();
    plan().setCalls = 0;
    const ProcessActionResult retried = m_Control.setEfficiencyMode(ownTarget(), false);
    ASSERT_TRUE(retried.success) << retried.errorMessage;
    EXPECT_EQ(plan().setCalls, 0) << "the priority is left as it is";
    EXPECT_EQ(efficiency().writes, (std::vector<std::pair<std::string, std::string>>{{"cpu.weight", "50"}}));
    EXPECT_EQ(m_Control.rememberedEfficiencyCount(), 0U);
}

// #3330: an on or off for a process that another one, sharing the memory, is still changing is refused rather than
// interleaved with it: here Process Details' off arrives while the Processes tab's on is setting the nice.
TEST_F(LinuxEfficiencyModeActionTest, AnOnOrOffWhileAnotherIsChangingTheProcessIsRefused)
{
    const std::shared_ptr<LinuxProcessControl::EfficiencyMemory> memory = LinuxProcessControl::makeEfficiencyMemory();
    LinuxProcessControl processesTab(fakeEfficiencySyscalls(), memory);
    LinuxProcessControl processDetails(fakeEfficiencySyscalls(), memory);
    ProcessActionResult meanwhile;
    plan().duringSet = [&]
    {
        meanwhile = processDetails.setEfficiencyMode(ownTarget(), false);
    };
    ASSERT_TRUE(processesTab.setEfficiencyMode(ownTarget(), true).success);
    EXPECT_FALSE(meanwhile.success);
    EXPECT_EQ(meanwhile.errorMessage, "Efficiency mode is already being changed for this process");
    EXPECT_EQ(processDetails.rememberedEfficiencyCount(), 1U) << "the on's memory is intact";

    // Once it has returned, the claim is given back: the off runs.
    efficiency().nice = 19;
    EXPECT_TRUE(processDetails.setEfficiencyMode(ownTarget(), false).success);
    EXPECT_EQ(plan().lastSetValue, 5);
}

// #3330, with the real calls: two real objects sharing a memory (as makeProcessActions() makes them). On through one,
// on a child (raising its nice needs no privilege), and the other knows what off would put back. A child that has
// exited is forgotten at the next on, so the memory doesn't grow for TaskSmack's lifetime.
TEST(LinuxEfficiencyModeRealTest, RealObjectsSharingAMemorySeeEachOthersOnAndForgetAnExitedProcess)
{
    const std::shared_ptr<LinuxProcessControl::EfficiencyMemory> memory = LinuxProcessControl::makeEfficiencyMemory();
    LinuxProcessActions processesTab(memory);
    LinuxProcessActions processDetails(memory);
    ProcessTarget exitedTarget;
    {
        const SleepingChild first;
        ASSERT_TRUE(first.started());
        exitedTarget = first.target();
        const std::optional<std::int32_t> before = realProcessSyscalls().currentNice(first.target().pid);
        ASSERT_TRUE(before.has_value());
        ASSERT_TRUE(processesTab.setEfficiencyMode(first.target(), true).success);
        EXPECT_EQ(processDetails.efficiencyNiceToRestoreForTesting(first.target()), before);
        EXPECT_EQ(processDetails.rememberedEfficiencyCount(), 1U);
    } // ended and reaped
    const SleepingChild second;
    ASSERT_TRUE(second.started());
    ASSERT_NE(second.target().pid, exitedTarget.pid);
    ASSERT_TRUE(processDetails.setEfficiencyMode(second.target(), true).success);
    EXPECT_EQ(processesTab.rememberedEfficiencyCount(), 1U) << "the exited child is forgotten";
}

// #3330: the wiring itself. Each actions object makeProcessActions() makes (one per panel) shares the memory.
TEST(LinuxEfficiencyModeRealTest, TheFactorysActionsObjectsShareWhatOnRemembered)
{
    const SleepingChild child;
    ASSERT_TRUE(child.started());
    const std::unique_ptr<IProcessActions> processesTab = makeProcessActions();
    const std::unique_ptr<IProcessActions> processDetails = makeProcessActions();
    const std::optional<std::int32_t> before = realProcessSyscalls().currentNice(child.target().pid);
    ASSERT_TRUE(before.has_value());
    ASSERT_TRUE(processesTab->setEfficiencyMode(child.target(), true).success);
    const auto* details = dynamic_cast<const LinuxProcessControl*>(processDetails.get());
    ASSERT_NE(details, nullptr) << "Linux's factory makes the Linux actions, undecorated (no broker since #3580)";
    EXPECT_EQ(details->efficiencyNiceToRestoreForTesting(child.target()), before);
}

// #3331, the real calls on this process's own cgroup, writing nothing: a checked write with another identity is refused
// (ESTALE) before it opens anything; with the cgroup's own identity it gets past the check, to a file that isn't there.
TEST(LinuxEfficiencyModeRealTest, TheCheckedWriteRefusesAnotherCgroupsIdentity)
{
    const LinuxProcessSyscalls real = realProcessSyscalls();
    const std::optional<std::string> text = real.procCgroup(static_cast<std::int32_t>(::getpid()));
    const std::optional<std::string> cgroup = text.has_value() ? LinuxEfficiency::unifiedCgroupPath(*text) : std::nullopt;
    if (!cgroup.has_value() || cgroup->empty())
    {
        GTEST_SKIP() << "not in a cgroup of its own here";
    }
    const std::expected<std::uint64_t, int> identity = real.cgroupIdentity(*cgroup);
    ASSERT_TRUE(identity.has_value()) << identity.error();
    EXPECT_EQ(real.writeCgroupFileOf(*cgroup, *identity + 1, LinuxEfficiency::CPU_WEIGHT_FILE, "100"), ESTALE);
    EXPECT_EQ(real.writeCgroupFileOf(*cgroup, *identity, "tasksmack-no-such-file", "1"), ENOENT);
    EXPECT_EQ(real.writeCgroupFileOf(*cgroup, *identity, "../cpu.weight", "1"), EINVAL) << "a name, never a path";
}

// The real calls, on a child: nice 19 reaches it, its cgroup (the test's, shared) keeps its weight, and
// putting nice 0 back needs CAP_SYS_NICE, which a permission refusal the helper can finish says.
TEST(LinuxEfficiencyModeRealTest, TheRealCallsOnAChildProcess)
{
    const SleepingChild child;
    ASSERT_TRUE(child.started());
    LinuxProcessControl control;
    const ProcessActionResult on = control.setEfficiencyMode(child.target(), true);
    ASSERT_TRUE(on.success) << on.errorMessage;
    EXPECT_FALSE(on.successNote.empty()) << "a cgroup shared with this test, or none of its own";
    EXPECT_EQ(realProcessSyscalls().currentNice(child.target().pid), std::optional<std::int32_t>(19));

    const ProcessActionResult off = control.setEfficiencyMode(child.target(), false);
    if (::geteuid() == 0)
    {
        EXPECT_TRUE(off.success) << off.errorMessage;
    }
    else
    {
        EXPECT_FALSE(off.success);
        EXPECT_TRUE(off.permissionDenied) << off.errorMessage;
    }
}

TEST(LinuxEfficiencyModeRealTest, TheRealCgroupFileCallsStayUnderTheCgroupRoot)
{
    const LinuxProcessSyscalls real = realProcessSyscalls();
    EXPECT_EQ(real.writeCgroupFile("../../etc", "passwd", "x"), EINVAL) << "outside the cgroup root: refused unopened";
    EXPECT_EQ(real.readCgroupFile("../../etc", "passwd"), std::nullopt);
    EXPECT_EQ(real.writeCgroupFile("tasksmack-no-such-cgroup-3202", "cpu.weight", "1"), ENOENT);
    EXPECT_EQ(real.readCgroupFile("tasksmack-no-such-cgroup-3202", "cpu.weight"), std::nullopt);
    EXPECT_EQ(real.currentNice(std::numeric_limits<std::int32_t>::max()), std::nullopt);
    const std::optional<std::string> own = real.procCgroup(static_cast<std::int32_t>(::getpid()));
    ASSERT_TRUE(own.has_value());
    EXPECT_FALSE(own->empty());
}

// #3836: Round Robin, which LinuxProcessActionsTest skips wherever the user may not set real time (every CI runner
// as a user), set as root, which may. Only as root: CI's PR root step and the coverage job's root pass run this suite,
// so a skip there (a kernel refusing real time) fails the step.
TEST(LinuxProcessActionsRootTest, AsRootSetSchedPolicySetsRoundRobin)
{
    if (::geteuid() != 0)
    {
        GTEST_SKIP() << "needs root: CI runs this suite under sudo";
    }
    expectRoundRobinOnEveryThread(true);
}

// #5275 (#5201): a dump cancelled while the real gdb that gcore runs is attached and copying the target's memory ends
// with gdb ending on SIGTERM, within the grace: never SIGKILLed, the target left running and untraced, no file left.
// The real gcore script runs from a folder of its own, beside a gdb wrapper that runs the real gdb and records how it
// ended: the wrapper outlives SIGTERM (gdb itself keeps the default handling), and a SIGKILL to the group kills it too,
// so no record means gdb was killed. Only as root (gdb may then attach to any process); CI installs gdb for this
// suite's root passes, so a skip there (gdb missing) fails the step.
TEST(LinuxProcessActionsRootTest, AsRootACancelledRealGcoreEndsOnSigtermAndLeavesTheTargetRunning)
{
    if (::geteuid() != 0)
    {
        GTEST_SKIP() << "needs root: CI runs this suite under sudo";
    }
    const SyscallTrace::Tools found = LinuxProcessActions::discoverSyscallTraceTools();
    const std::filesystem::path systemGcore = found.coreDumperPath;
    const std::filesystem::path systemGdb = systemGcore.parent_path() / "gdb";
    std::error_code ec;
    if (systemGcore.empty() || !std::filesystem::exists(systemGdb, ec))
    {
        GTEST_SKIP() << "gcore or gdb isn't installed: CI installs gdb for this suite";
    }

    // Everything the test makes goes when it ends, a failed assertion included: the target (512 MiB) and the folder
    // under /root, where a root dump must go (#4176), with the tools and any core in it.
    struct Cleanup
    {
        pid_t target = -1;
        std::filesystem::path folder;
        Cleanup() = default;
        Cleanup(const Cleanup&) = delete;
        Cleanup& operator=(const Cleanup&) = delete;
        Cleanup(Cleanup&&) = delete;
        Cleanup& operator=(Cleanup&&) = delete;
        ~Cleanup()
        {
            if (target > 0)
            {
                ::kill(target, SIGKILL);
                int status = 0;
                ::waitpid(target, &status, 0);
            }
            std::error_code ignored;
            std::filesystem::remove_all(folder, ignored);
        }
    } cleanup;
    cleanup.folder = std::filesystem::path("/root") / std::format("tasksmack-5275-{}", ::getpid());
    const std::filesystem::path tools = cleanup.folder / "tools";
    const std::filesystem::path dumps = cleanup.folder / "dumps";
    std::filesystem::create_directories(tools, ec);
    std::filesystem::create_directories(dumps, ec);
    std::filesystem::permissions(cleanup.folder, std::filesystem::perms::owner_all, ec);
    std::filesystem::permissions(dumps, std::filesystem::perms::owner_all, ec);
    ASSERT_TRUE(std::filesystem::copy_file(systemGcore, tools / "gcore", ec)) << ec.message();
    const std::filesystem::path gdbExit = cleanup.folder / "gdb-exit";
    // ':' as the trap, not '': an ignored signal stays ignored across exec, a handled one goes back to the default. A
    // trapped signal ends a wait early, so it waits again until gdb is gone.
    std::ofstream(tools / "gdb") << std::format("#!/bin/sh\ntrap ':' TERM\n'{}' \"$@\" &\ngdb=$!\nwait \"$gdb\"; status=$?\n"
                                                "while kill -0 \"$gdb\" 2>/dev/null; do wait \"$gdb\"; status=$?; done\n"
                                                "echo \"$status\" > '{}'\n",
                                                systemGdb.string(),
                                                gdbExit.string());
    std::filesystem::permissions(tools / "gdb", std::filesystem::perms::owner_all, ec);
    std::filesystem::permissions(tools / "gcore", std::filesystem::perms::owner_all, ec);

    // A target big enough that gdb is still copying it when the cancel comes: 512 MiB, every page touched.
    std::array<int, 2> ready{-1, -1};
    ASSERT_EQ(::pipe(ready.data()), 0);
    cleanup.target = ::fork();
    ASSERT_GE(cleanup.target, 0);
    if (cleanup.target == 0)
    {
        ::close(ready[0]);
        constexpr std::size_t SIZE = std::size_t{512} * 1024 * 1024;
        auto* memory = static_cast<char*>(std::malloc(SIZE)); // NOLINT(cppcoreguidelines-no-malloc) - a forked child's
        for (std::size_t offset = 0; memory != nullptr && offset < SIZE; offset += 4096)
        {
            memory[offset] = 1; // every page
        }
        const char done = 1;
        [[maybe_unused]] const auto written = ::write(ready[1], &done, 1);
        for (;;)
        {
            ::pause();
        }
    }
    const pid_t target = cleanup.target;
    ::close(ready[1]);
    char done = 0;
    const bool started = ::read(ready[0], &done, 1) == 1;
    ::close(ready[0]);
    ASSERT_TRUE(started) << "the target didn't start";

    const auto field = [target](std::string_view key) -> std::string
    {
        std::ifstream status(std::format("/proc/{}/status", target));
        for (std::string line; std::getline(status, line);)
        {
            if (line.starts_with(key))
            {
                const std::size_t value = line.find_first_not_of(" \t", key.size());
                return value == std::string::npos ? std::string{} : line.substr(value);
            }
        }
        return {};
    };
    const auto traced = [&field]
    {
        return field("TracerPid:") != "0";
    };
    const auto state = [&field]
    {
        const std::string text = field("State:");
        return text.empty() ? '?' : text.front();
    };

    SyscallTrace::Tools dumpTools = found;
    dumpTools.coreDumperPath = (tools / "gcore").string();
    LinuxProcessActions actions(dumpTools);
    const ProcessTarget processTarget = [target]
    {
        std::ifstream stat(std::format("/proc/{}/stat", target));
        const std::string line((std::istreambuf_iterator<char>(stat)), std::istreambuf_iterator<char>());
        return ProcessTarget{.pid = static_cast<std::int32_t>(target), .startTimeTicks = ProcParsing::parseStatStartTime(line).value_or(0)};
    }();
    std::stop_source stop;
    std::chrono::steady_clock::time_point cancelledAt{};
    bool sawGdbAttached = false;
    // Cancels once gdb has attached and the target has taken its stop (or after 30 s, which fails the test below).
    std::jthread canceller(
        [&]
        {
            const auto attached = [&]
            {
                return traced() && (state() == 't' || state() == 'T');
            };
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
            while (!attached() && std::chrono::steady_clock::now() < deadline)
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
            sawGdbAttached = attached();
            cancelledAt = std::chrono::steady_clock::now();
            stop.request_stop();
        });
    const ProcessDumpResult dump = actions.createDump(processTarget, dumps, stop.get_token());
    const auto ended = std::chrono::steady_clock::now();
    canceller.join();

    EXPECT_TRUE(sawGdbAttached) << "gdb never attached to the target";
    ASSERT_FALSE(dump.has_value()) << "the dump finished before the cancel";
    EXPECT_EQ(dump.error(), "Cancelled; the partial dump file was deleted");
    // How gdb ended, from the wrapper: no record means the group was SIGKILLed, wrapper and all.
    std::string gdbStatus;
    std::ifstream(gdbExit) >> gdbStatus;
    ASSERT_FALSE(gdbStatus.empty()) << "gdb was killed (no exit was recorded), so it never got to detach";
    EXPECT_NE(gdbStatus, "137") << "gdb was SIGKILLed";
    EXPECT_LT(ended - cancelledAt, std::chrono::milliseconds(LinuxCoreDump::GCORE_TERM_GRACE_MS))
        << "the group didn't end within the grace";
    // Still alive, not a zombie (which has no tracer and isn't stopped either), and neither traced nor stopped.
    siginfo_t exited{};
    ASSERT_EQ(::waitid(P_PID, static_cast<id_t>(target), &exited, WEXITED | WNOHANG | WNOWAIT), 0);
    EXPECT_EQ(exited.si_pid, 0) << "the target exited";
    EXPECT_NE(state(), 'Z');
    EXPECT_FALSE(traced()) << "gdb is still attached";
    EXPECT_NE(state(), 't');
    EXPECT_NE(state(), 'T') << "the target was left stopped";
    std::size_t left = 0;
    for ([[maybe_unused]] const auto& entry : std::filesystem::directory_iterator(dumps, ec))
    {
        ++left;
    }
    EXPECT_EQ(left, 0U) << "a dump file was left behind";
}

// #3620, #3374: as root, a tool TaskSmack runs as root comes only from the system's own directories. A fake strace,
// gcore, pkexec and terminal first on PATH, and an absolute $TERMINAL, all in a temp directory, are each passed
// over. Only as root: CI's PR root step and the coverage job's root pass run this suite.
// #4176: as root, gcore writes by path as root, so a dump goes only into a folder only root may change. One under /tmp,
// which any user may add to, is refused before gcore starts, and nothing is left in it.
TEST(LinuxProcessActionsRootTest, AsRootADumpIntoAFolderOthersMayChangeIsRefusedBeforeGcore)
{
    if (::geteuid() != 0)
    {
        GTEST_SKIP() << "needs root: CI runs this suite under sudo";
    }
    const SyscallTrace::Tools found = LinuxProcessActions::discoverSyscallTraceTools();
    if (found.coreDumperPath.empty())
    {
        GTEST_SKIP() << "gcore isn't installed: CI installs gdb for this suite";
    }
    // A child to dump, gone when the test ends, a failed assertion included.
    struct Child
    {
        pid_t pid = -1;
        Child() = default;
        Child(const Child&) = delete;
        Child& operator=(const Child&) = delete;
        Child(Child&&) = delete;
        Child& operator=(Child&&) = delete;
        ~Child()
        {
            if (pid > 0)
            {
                ::kill(pid, SIGKILL);
                int status = 0;
                ::waitpid(pid, &status, 0);
            }
        }
    } child;
    child.pid = ::fork();
    ASSERT_GE(child.pid, 0);
    if (child.pid == 0)
    {
        for (;;)
        {
            ::pause();
        }
    }
    std::string stat;
    for (int attempt = 0; attempt < 100 && stat.empty(); ++attempt) // until the child's /proc entry reads
    {
        std::ifstream in(std::format("/proc/{}/stat", child.pid));
        stat.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    }
    const ProcessTarget target{.pid = static_cast<std::int32_t>(child.pid),
                               .startTimeTicks = ProcParsing::parseStatStartTime(stat).value_or(0)};

    // Under /tmp itself, not TMPDIR (which could be a root-only folder): others may add to /tmp, so root refuses it.
    const std::filesystem::path dumps = std::filesystem::path("/tmp") / std::format("tasksmack-root-dump-refused-{}", ::getpid());
    std::error_code ec;
    ASSERT_TRUE(std::filesystem::create_directory(dumps, ec)) << ec.message();
    const auto removeDumps = std::unique_ptr<const std::filesystem::path, void (*)(const std::filesystem::path*)>(
        &dumps,
        [](const std::filesystem::path* path)
        {
            std::error_code ignored;
            std::filesystem::remove_all(*path, ignored);
        });
    std::filesystem::permissions(dumps, std::filesystem::perms::owner_all, ec);
    LinuxProcessActions actions(found);
    const std::stop_source stop;
    const auto result = actions.createDump(target, dumps, stop.get_token());
    ASSERT_FALSE(result.has_value()) << "dumped into a folder others may change";
    EXPECT_TRUE(result.error().contains("a folder only root may change")) << result.error();
    EXPECT_TRUE(std::filesystem::is_empty(dumps, ec)) << "nothing is made before the refusal";
}

// #4765: root run for a user names a dump folder that user can't open (root's own) as administrators-only, so the result
// offers Copy rather than the user's file manager. A folder anyone may open gets no hint, nor does any folder when no
// user started this root session.
TEST(LinuxProcessActionsRootTest, AsRootTheFolderHintNamesOnlyAFolderTheInvokingUserCantOpen)
{
    if (::geteuid() != 0)
    {
        GTEST_SKIP() << "needs root: CI runs this suite under sudo";
    }
    const std::filesystem::path rootOnly = std::filesystem::path("/root") / std::format("tasksmack-folder-hint-{}", ::getpid());
    std::error_code ec;
    ASSERT_TRUE(std::filesystem::create_directory(rootOnly, ec)) << ec.message();
    const auto removeRootOnly = std::unique_ptr<const std::filesystem::path, void (*)(const std::filesystem::path*)>(
        &rootOnly,
        [](const std::filesystem::path* path)
        {
            std::error_code ignored;
            std::filesystem::remove_all(*path, ignored);
        });
    std::filesystem::permissions(rootOnly, std::filesystem::perms::owner_all, ec);
    // Under /tmp itself, not TMPDIR, which could be a folder the user can't reach: then no leaf mode would let them in.
    const std::filesystem::path anyoneMayOpen = std::filesystem::path("/tmp") / std::format("tasksmack-folder-hint-open-{}", ::getpid());
    ASSERT_TRUE(std::filesystem::create_directory(anyoneMayOpen, ec)) << ec.message();
    const auto removeAnyoneMayOpen = std::unique_ptr<const std::filesystem::path, void (*)(const std::filesystem::path*)>(
        &anyoneMayOpen,
        [](const std::filesystem::path* path)
        {
            std::error_code ignored;
            std::filesystem::remove_all(*path, ignored);
        });
    std::filesystem::permissions(anyoneMayOpen,
                                 std::filesystem::perms::owner_all | std::filesystem::perms::group_read |
                                     std::filesystem::perms::group_exec | std::filesystem::perms::others_read |
                                     std::filesystem::perms::others_exec,
                                 ec);

    LinuxProcessActions actions(SyscallTrace::Tools{});
    const bool forAUser = SessionUser::invokingUserSession().has_value();
    EXPECT_EQ(actions.dumpFolderAccess(rootOnly).access, forAUser ? DumpFolderAccess::AdministratorsOnly : DumpFolderAccess::NotChecked)
        << (forAUser ? "run for a user, who can't open root's folder" : "no invoking user: nothing to hint");
    EXPECT_EQ(actions.dumpFolderAccess(anyoneMayOpen).access, DumpFolderAccess::NotChecked) << "a folder the user can open";
}

TEST(LinuxProcessActionsRootTest, AsRootToolsComeOnlyFromTheSystemsOwnDirectories)
{
    if (::geteuid() != 0)
    {
        GTEST_SKIP() << "needs root: CI runs this suite under sudo";
    }
    const TestSupport::ScopedTempDir planted("tasksmack-3620-tools");
    for (const char* name : {"strace", "gcore", "pkexec", "xterm", "xdg-open"})
    {
        const std::filesystem::path fake = planted.path / name;
        std::ofstream(fake) << "#!/bin/sh\nexit 0\n";
        std::filesystem::permissions(fake,
                                     std::filesystem::perms::owner_all | std::filesystem::perms::group_read |
                                         std::filesystem::perms::group_exec | std::filesystem::perms::others_read |
                                         std::filesystem::perms::others_exec);
    }
    const SyscallTrace::Tools tools = [&]
    {
        // The planted folder first on PATH, and the planted terminal, only while the tools are found (#4361)
        const char* const oldPath = std::getenv("PATH"); // NOLINT(concurrency-mt-unsafe) - the test's own thread
        // No PATH before: the system's folders, not an empty entry, which would search the working directory
        const ::TestSupport::ScopedEnv path("PATH", planted.path.string() + ":" + (oldPath != nullptr ? oldPath : "/usr/bin:/bin"));
        const ::TestSupport::ScopedEnv terminal("TERMINAL", (planted.path / "xterm").string());
        EXPECT_TRUE(path.applied() && terminal.applied());
        return LinuxProcessActions::discoverSyscallTraceTools();
    }();

    const std::string plantedDir = planted.path.string();
    const auto fromSystem = [&plantedDir](const std::string& path)
    {
        if (path.empty())
        {
            return true; // not installed on this runner: nothing was taken from the planted directory either
        }
        if (path.starts_with(plantedDir))
        {
            return false;
        }
        const std::string dir = std::filesystem::path(path).parent_path().string();
        return std::string_view(SyscallTrace::ROOT_TOOL_PATH).contains(dir);
    };
    EXPECT_TRUE(fromSystem(tools.tracerPath)) << tools.tracerPath;
    EXPECT_TRUE(fromSystem(tools.coreDumperPath)) << tools.coreDumperPath;
    EXPECT_TRUE(fromSystem(tools.elevatorPath)) << tools.elevatorPath;
    EXPECT_TRUE(fromSystem(tools.folderOpenerPath)) << tools.folderOpenerPath;
    if (tools.terminal.has_value())
    {
        EXPECT_TRUE(fromSystem(tools.terminal->path)) << tools.terminal->path;
    }
}

} // namespace
} // namespace Platform
