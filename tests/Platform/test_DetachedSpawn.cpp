/// @file test_DetachedSpawn.cpp
/// @brief Live tests for Platform::DetachedSpawn (#182): a fake "terminal" (a shell script that records
/// its argv, its PID and whether it inherited a descriptor) is started detached, and the tests check
/// what it received, that the call did not wait for it, and that it was never left as our zombie.
/// strace itself is never run.

#include "Platform/Linux/DetachedSpawn.h"
#include "Platform/Linux/RootTools.h"
#include "Platform/Linux/SyscallTrace.h"
#include "ScopedTempDir.h"
#include "Support/ScopedEnv.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdlib>
#include <expected>
#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>
#include <optional>
#include <sstream>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

// NOLINTBEGIN(misc-include-cleaner) - POSIX headers: include-cleaner lacks mappings for pid_t, wait macros
#include <fcntl.h>
#include <sys/poll.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
// NOLINTEND(misc-include-cleaner)

namespace Platform::DetachedSpawn
{
namespace
{

using TestSupport::ScopedTempDir;

/// waitpid(@p pid) without blocking: -1 with errno ECHILD when there is no such child of ours.
[[nodiscard]] pid_t waitNoHang(pid_t pid)
{
    int status = 0;
    // NOLINTNEXTLINE(misc-include-cleaner) - WNOHANG is provided by <sys/wait.h>
    return ::waitpid(pid, &status, WNOHANG);
}

/// Reads @p path whole, or nullopt if it does not exist (yet).
[[nodiscard]] std::optional<std::string> readFile(const std::filesystem::path& path)
{
    std::ifstream in(path);
    if (!in)
    {
        return std::nullopt;
    }
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

/// Waits up to 10 s for @p path to appear (the script renames it into place once it is complete).
[[nodiscard]] std::optional<std::string> waitForFile(const std::filesystem::path& path)
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (std::chrono::steady_clock::now() < deadline)
    {
        if (std::optional<std::string> contents = readFile(path))
        {
            return contents;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return std::nullopt;
}

[[nodiscard]] std::vector<std::string> lines(const std::string& text)
{
    std::vector<std::string> result;
    std::istringstream in(text);
    for (std::string line; std::getline(in, line);)
    {
        result.push_back(line);
    }
    return result;
}

/// Writes an executable /bin/sh script to @p path.
void writeScript(const std::filesystem::path& path, const std::string& body)
{
    {
        std::ofstream out(path);
        out << "#!/bin/sh\n" << body;
    }
    std::filesystem::permissions(path, std::filesystem::perms::owner_all);
}

/// A fake terminal in @p dir: records its argv (one per line) in argv.txt, its PID in pid.txt, and in
/// fds.txt "clean", or "leaked N" for each of @p probeFds open in it, then sleeps @p sleepSeconds.
/// Each file is renamed into place once written, so a reader never sees half of one.
[[nodiscard]] std::filesystem::path writeFakeTerminal(const std::filesystem::path& dir, const std::vector<int>& probeFds, int sleepSeconds)
{
    std::string fdChecks;
    for (const int fd : probeFds)
    {
        fdChecks += std::format("[ -e /proc/self/fd/{0} ] && echo 'leaked {0}'\n", fd);
    }
    const std::filesystem::path script = dir / "fake-terminal";
    writeScript(script,
                std::format("out='{0}'\n"
                            "for a in \"$@\"; do printf '%s\\n' \"$a\"; done > \"$out/argv.tmp\"\n"
                            "echo $$ > \"$out/pid.tmp\"\n"
                            "{{ {1} true; }} > \"$out/fds.tmp\"\n"
                            "[ -s \"$out/fds.tmp\" ] || echo clean > \"$out/fds.tmp\"\n"
                            "mv \"$out/pid.tmp\" \"$out/pid.txt\"\n"
                            "mv \"$out/fds.tmp\" \"$out/fds.txt\"\n"
                            "mv \"$out/argv.tmp\" \"$out/argv.txt\"\n"
                            "sleep {2}\n"
                            "touch \"$out/slept\"\n",
                            dir.string(),
                            fdChecks,
                            sleepSeconds));
    return script;
}

/// Inheritable (no FD_CLOEXEC) descriptors for the leak checks: one at 100, and one at 70000 -- above
/// 65535, where the old fallback stopped -- when RLIMIT_NOFILE allows it.
class LeakableFds
{
  public:
    LeakableFds()
    {
        for (const int minimum : {100, 70000})
        {
            const int fd = ::fcntl(STDERR_FILENO, F_DUPFD, minimum);
            if (fd >= 0)
            {
                m_Fds.push_back(fd);
            }
        }
    }
    ~LeakableFds()
    {
        for (const int fd : m_Fds)
        {
            ::close(fd);
        }
    }
    LeakableFds(const LeakableFds&) = delete;
    LeakableFds& operator=(const LeakableFds&) = delete;
    LeakableFds(LeakableFds&&) = delete;
    LeakableFds& operator=(LeakableFds&&) = delete;

    [[nodiscard]] const std::vector<int>& fds() const noexcept
    {
        return m_Fds;
    }

  private:
    std::vector<int> m_Fds;
};

TEST(DetachedSpawnTest, RunsTheProgramWithExactlyTheArgvGivenAndLeavesNoZombie)
{
    const ScopedTempDir dir("tasksmack_detached_spawn");
    // Descriptors deliberately left inheritable: the detached program must not get them.
    const LeakableFds leakable;
    ASSERT_FALSE(leakable.fds().empty());
    const std::filesystem::path terminal = writeFakeTerminal(dir.path, leakable.fds(), 10);

    // The real argv for a process whose name is shell syntax: it must arrive as one plain argument.
    const SyscallTrace::Terminal fake{.path = terminal.string(), .syntax = SyscallTrace::TerminalSyntax::DashE};
    std::vector<std::string> command = SyscallTrace::tracerCommand("/usr/bin/strace", 4242);
    command.emplace_back("$(touch injected); `id` \"quoted\" 'single' ;|&");
    const std::vector<std::string> argv = SyscallTrace::buildTerminalArgv(fake, command);

    const auto result = spawnDetached(argv);
    // The script sleeps 10 s after recording, then leaves "slept": the call returns once the program has exec'd, so
    // it is still asleep. Asserted on the program's state, not a time the call took (#4359).
    const bool programFinished = std::filesystem::exists(dir.path / "slept");
    ASSERT_TRUE(result.has_value()) << spawnFailureMessage(result.error(), terminal.string());
    EXPECT_FALSE(programFinished) << "the call waited for the program to finish";

    const std::optional<std::string> recorded = waitForFile(dir.path / "argv.txt");
    ASSERT_TRUE(recorded.has_value()) << "the fake terminal never ran";
    // argv[0] is the shell's own; $@ is everything after it.
    const std::vector<std::string> expected(argv.begin() + 1, argv.end());
    EXPECT_EQ(lines(recorded.value_or("")), expected);
    EXPECT_FALSE(std::filesystem::exists(dir.path / "injected"));
    EXPECT_EQ(readFile(dir.path / "fds.txt").value_or(""), "clean\n");

    // The program is not our child, so it can never become our zombie: waitpid() has nothing to wait
    // for, whether it is still sleeping or has exited.
    const std::string pidText = readFile(dir.path / "pid.txt").value_or("");
    pid_t programPid = 0;
    ASSERT_EQ(std::from_chars(pidText.data(), pidText.data() + pidText.size(), programPid).ec, std::errc{});
    errno = 0;
    EXPECT_EQ(waitNoHang(programPid), -1);
    EXPECT_EQ(errno, ECHILD);
    // Nor is the intermediate child left behind: there is no child of ours to reap at all.
    errno = 0;
    EXPECT_EQ(waitNoHang(-1), -1);
    EXPECT_EQ(errno, ECHILD);
}

TEST(DetachedSpawnTest, FallbackWithoutCloseRangeLeaksNoDescriptorEvenAbove65535)
{
    const ScopedTempDir dir("tasksmack_detached_spawn_fallback");
    const LeakableFds leakable;
    ASSERT_FALSE(leakable.fds().empty());
    const std::filesystem::path terminal = writeFakeTerminal(dir.path, leakable.fds(), 0);

    const std::vector<std::string> argv{terminal.string(), "fallback"};
    const auto result = Detail::spawnDetached(
        argv, Detail::SpawnHooks{.useCloseRange = false, .poll = nullptr, .useProcFdList = true, .setsid = nullptr, .beforeFork = nullptr});
    ASSERT_TRUE(result.has_value()) << spawnFailureMessage(result.error(), terminal.string());

    ASSERT_TRUE(waitForFile(dir.path / "argv.txt").has_value()) << "the fake terminal never ran";
    EXPECT_EQ(readFile(dir.path / "fds.txt").value_or(""), "clean\n");
    if (leakable.fds().size() < 2)
    {
        GTEST_SKIP() << "RLIMIT_NOFILE does not allow a descriptor at 70000; only the low one was checked";
    }
}

/// Runs @p body with descriptors 0, 1 and 2 closed, as when TaskSmack is started with them closed,
/// and restores them afterwards. @p body must not use gtest assertions (they print to stdout).
template<typename Body> void withStdioClosed(const Body& body)
{
    std::array<int, 3> saved{-1, -1, -1};
    for (int fd = 0; fd <= STDERR_FILENO; ++fd)
    {
        // POSIX fcntl() is variadic by definition
        saved.at(static_cast<std::size_t>(fd)) = ::fcntl(fd, F_DUPFD_CLOEXEC, 3);
    }
    for (int fd = 0; fd <= STDERR_FILENO; ++fd)
    {
        ::close(fd);
    }
    body();
    for (int fd = 0; fd <= STDERR_FILENO; ++fd)
    {
        const int copy = saved.at(static_cast<std::size_t>(fd));
        if (copy >= 0)
        {
            ::dup2(copy, fd);
            ::close(copy);
        }
    }
}

TEST(DetachedSpawnTest, ReportsAnExecFailureEvenWithStandardDescriptorsClosed)
{
    // With 0-2 closed, /dev/null and the report pipe would land on them, and the child's dup2() onto
    // 0-2 would overwrite the pipe, turning this failure into a reported success.
    const ScopedTempDir dir("tasksmack_detached_spawn_nostdio");
    const std::vector<std::string> missing{(dir.path / "no-such-terminal").string()};
    std::optional<std::expected<void, SpawnFailure>> result;
    withStdioClosed([&] { result = spawnDetached(missing); });
    ASSERT_TRUE(result.has_value());
    const std::expected<void, SpawnFailure> spawned = result.value_or(std::expected<void, SpawnFailure>{});
    ASSERT_FALSE(spawned.has_value());
    EXPECT_EQ(spawned.error().stage, SpawnFailure::Stage::Exec);
    EXPECT_EQ(spawned.error().error, ENOENT);
}

TEST(DetachedSpawnTest, StartsTheProgramWithStandardDescriptorsClosed)
{
    const ScopedTempDir dir("tasksmack_detached_spawn_nostdio_ok");
    const std::filesystem::path terminal = writeFakeTerminal(dir.path, {}, 0);
    const std::vector<std::string> argv{terminal.string(), "no-stdio"};
    std::optional<std::expected<void, SpawnFailure>> result;
    withStdioClosed([&] { result = spawnDetached(argv); });
    ASSERT_TRUE(result.has_value());
    EXPECT_TRUE(result.value_or(std::unexpected(SpawnFailure{})).has_value());
    const std::optional<std::string> recorded = waitForFile(dir.path / "argv.txt");
    ASSERT_TRUE(recorded.has_value()) << "the fake terminal never ran";
    EXPECT_EQ(lines(recorded.value_or("")), std::vector<std::string>{"no-stdio"});
}

/// A poll() that fails outright, as after ENOMEM; counts its calls.
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables) - a plain function pointer hook can't capture
int g_FailingPollCalls = 0;
int failingPoll(pollfd* /*fds*/, nfds_t /*count*/, int /*timeout*/)
{
    ++g_FailingPollCalls;
    errno = ENOMEM;
    return -1;
}

TEST(DetachedSpawnTest, AFailedPollIsTreatedAsATimeoutAndNeverBlocksOnRead)
{
    // The program does not exist, so its exec fails and a report would be waiting -- but with poll()
    // failing nothing may be read: the result is "assumed started", as for a timeout, never a block.
    const ScopedTempDir dir("tasksmack_detached_spawn_pollfail");
    const std::vector<std::string> missing{(dir.path / "no-such-terminal").string()};
    g_FailingPollCalls = 0;
    const auto result = Detail::spawnDetached(
        missing,
        Detail::SpawnHooks{.useCloseRange = true, .poll = &failingPoll, .useProcFdList = true, .setsid = nullptr, .beforeFork = nullptr});
    // No time bound (#4359): "assumed started" for a program that doesn't exist means the waiting report was never
    // read, and one poll() call means it wasn't retried until the deadline.
    EXPECT_TRUE(result.has_value());
    EXPECT_EQ(g_FailingPollCalls, 1);
}

/// A poll() whose time runs out with nothing readable, as when the program takes past the deadline to exec.
int timedOutPoll(pollfd* /*fds*/, nfds_t /*count*/, int /*timeout*/)
{
    return 0;
}

TEST(DetachedSpawnTest, NoReportByTheDeadlineIsAssumedStarted)
{
    // A report would be waiting (the program does not exist), but a poll that times out reads nothing:
    // the program may still exec, so it is not reported as failed and the user doesn't start a second.
    const ScopedTempDir dir("tasksmack_detached_spawn_polltimeout");
    const std::vector<std::string> missing{(dir.path / "no-such-terminal").string()};
    const auto result = Detail::spawnDetached(
        missing,
        Detail::SpawnHooks{.useCloseRange = true, .poll = &timedOutPoll, .useProcFdList = true, .setsid = nullptr, .beforeFork = nullptr});
    EXPECT_TRUE(result.has_value());
}

TEST(DetachedSpawnTest, LastResortDescriptorWalkLeaksNoDescriptor)
{
    // Neither close_range() nor /proc/self/fd: every descriptor up to RLIMIT_NOFILE is marked.
    const ScopedTempDir dir("tasksmack_detached_spawn_rlimit");
    const LeakableFds leakable;
    ASSERT_FALSE(leakable.fds().empty());
    const std::filesystem::path terminal = writeFakeTerminal(dir.path, leakable.fds(), 0);

    const std::vector<std::string> argv{terminal.string(), "rlimit-walk"};
    const auto result = Detail::spawnDetached(
        argv,
        Detail::SpawnHooks{.useCloseRange = false, .poll = nullptr, .useProcFdList = false, .setsid = nullptr, .beforeFork = nullptr});
    ASSERT_TRUE(result.has_value()) << spawnFailureMessage(result.error(), terminal.string());
    ASSERT_TRUE(waitForFile(dir.path / "argv.txt").has_value()) << "the fake terminal never ran";
    EXPECT_EQ(readFile(dir.path / "fds.txt").value_or(""), "clean\n");
}

/// The descriptor beforeFork opens: what another thread might open, without O_CLOEXEC, after any
/// pre-fork snapshot of /proc/self/fd was taken.
constexpr int LATE_FD = 150;
void openLateInheritableFd()
{
    ::dup2(STDERR_FILENO, LATE_FD);
}

TEST(DetachedSpawnTest, ADescriptorOpenedJustBeforeForkIsNotInherited)
{
    // The fallback lists /proc/self/fd in the child itself, so even a descriptor opened immediately
    // before fork() is marked close-on-exec.
    const ScopedTempDir dir("tasksmack_detached_spawn_late_fd");
    const std::filesystem::path terminal = writeFakeTerminal(dir.path, {LATE_FD}, 0);
    const std::vector<std::string> argv{terminal.string(), "late-fd"};
    const auto result = Detail::spawnDetached(
        argv,
        Detail::SpawnHooks{
            .useCloseRange = false, .poll = nullptr, .useProcFdList = true, .setsid = nullptr, .beforeFork = &openLateInheritableFd});
    ::close(LATE_FD);
    ASSERT_TRUE(result.has_value()) << spawnFailureMessage(result.error(), terminal.string());
    ASSERT_TRUE(waitForFile(dir.path / "argv.txt").has_value()) << "the fake terminal never ran";
    EXPECT_EQ(readFile(dir.path / "fds.txt").value_or(""), "clean\n");
}

/// A setsid() that fails, as it does for a process-group leader. Async-signal-safe.
pid_t failingSetsid()
{
    errno = EPERM;
    return -1;
}

TEST(DetachedSpawnTest, ReportsASetsidFailureAndStartsNothing)
{
    const ScopedTempDir dir("tasksmack_detached_spawn_setsid");
    const std::filesystem::path terminal = writeFakeTerminal(dir.path, {}, 0);
    const std::vector<std::string> argv{terminal.string()};
    const auto result = Detail::spawnDetached(
        argv,
        Detail::SpawnHooks{.useCloseRange = true, .poll = nullptr, .useProcFdList = true, .setsid = &failingSetsid, .beforeFork = nullptr});
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error().stage, SpawnFailure::Stage::Setup);
    EXPECT_EQ(result.error().error, EPERM);
    errno = 0;
    EXPECT_EQ(waitNoHang(-1), -1);
    EXPECT_EQ(errno, ECHILD);
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    EXPECT_FALSE(std::filesystem::exists(dir.path / "argv.txt"));
}

/// A setsid() that never returns: an intermediate child stuck before it can fork the program.
pid_t stallingSetsid()
{
    for (;;)
    {
        ::pause();
    }
}

TEST(DetachedSpawnTest, AStuckIntermediateChildIsKilledAtTheDeadline)
{
    const ScopedTempDir dir("tasksmack_detached_spawn_stuck");
    const std::filesystem::path terminal = writeFakeTerminal(dir.path, {}, 0);
    const std::vector<std::string> argv{terminal.string()};
    const auto started = std::chrono::steady_clock::now();
    const auto result = Detail::spawnDetached(
        argv,
        Detail::SpawnHooks{
            .useCloseRange = true, .poll = nullptr, .useProcFdList = true, .setsid = &stallingSetsid, .beforeFork = nullptr});
    const auto elapsed = std::chrono::steady_clock::now() - started;
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error().stage, SpawnFailure::Stage::Fork);
    EXPECT_EQ(result.error().error, ETIMEDOUT);
    // Killed at the two-second deadline, not before it. No upper bound (#4359): ETIMEDOUT and the reap below say it was
    // killed, and a slow runner can only make the call longer, never shorter.
    EXPECT_GE(elapsed, std::chrono::milliseconds(1900));
    // Killed and reaped: no zombie of ours is left.
    errno = 0;
    EXPECT_EQ(waitNoHang(-1), -1);
    EXPECT_EQ(errno, ECHILD);
}

/// A poll() interrupted by a signal three times (each after 100 ms) before really polling; records the
/// timeout it was given each time.
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables) - a plain function pointer hook can't capture
std::vector<int> g_InterruptedPollTimeouts;
int interruptedPoll(pollfd* fds, nfds_t count, int timeout)
{
    g_InterruptedPollTimeouts.push_back(timeout);
    if (g_InterruptedPollTimeouts.size() <= 3)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        errno = EINTR;
        return -1;
    }
    return ::poll(fds, count, timeout);
}

TEST(DetachedSpawnTest, PollRetriesAfterEintrUseOnlyTheTimeLeft)
{
    const ScopedTempDir dir("tasksmack_detached_spawn_eintr");
    const std::filesystem::path terminal = writeFakeTerminal(dir.path, {}, 0);
    const std::vector<std::string> argv{terminal.string()};
    g_InterruptedPollTimeouts.clear();
    const auto result = Detail::spawnDetached(
        argv,
        Detail::SpawnHooks{
            .useCloseRange = true, .poll = &interruptedPoll, .useProcFdList = true, .setsid = nullptr, .beforeFork = nullptr});
    ASSERT_TRUE(result.has_value()) << spawnFailureMessage(result.error(), terminal.string());
    ASSERT_EQ(g_InterruptedPollTimeouts.size(), 4U);
    EXPECT_LE(g_InterruptedPollTimeouts.front(), 2000);
    for (std::size_t i = 1; i < g_InterruptedPollTimeouts.size(); ++i)
    {
        // Each retry is given what is left of the one deadline, not a fresh two seconds.
        EXPECT_LE(g_InterruptedPollTimeouts[i], g_InterruptedPollTimeouts[i - 1] - 90) << "retry " << i;
    }
    ASSERT_TRUE(waitForFile(dir.path / "argv.txt").has_value()) << "the fake terminal never ran";
}

TEST(DetachedSpawnTest, ReportsAProgramThatDoesNotExist)
{
    const ScopedTempDir dir("tasksmack_detached_spawn_missing");
    const std::vector<std::string> argv{(dir.path / "no-such-terminal").string(), "-e", "true"};
    const auto result = spawnDetached(argv);
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error().stage, SpawnFailure::Stage::Exec);
    EXPECT_EQ(result.error().error, ENOENT);
    errno = 0;
    EXPECT_EQ(waitNoHang(-1), -1);
    EXPECT_EQ(errno, ECHILD);
}

TEST(DetachedSpawnTest, ReportsAProgramThatIsNotExecutable)
{
    const ScopedTempDir dir("tasksmack_detached_spawn_noexec");
    const std::filesystem::path file = dir.path / "not-executable";
    {
        std::ofstream out(file);
        out << "#!/bin/sh\n";
    }
    std::filesystem::permissions(file, std::filesystem::perms::owner_read | std::filesystem::perms::owner_write);
    if (::geteuid() == 0)
    {
        GTEST_SKIP() << "root may exec any file with an execute bit; this one has none, but root's DAC override is not tested here";
    }
    const std::vector<std::string> argv{file.string()};
    const auto result = spawnDetached(argv);
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error().stage, SpawnFailure::Stage::Exec);
    EXPECT_EQ(result.error().error, EACCES);
}

TEST(DetachedSpawnTest, RefusesAnEmptyOrRelativeArgv)
{
    EXPECT_FALSE(spawnDetached(std::vector<std::string>{}).has_value());
    const auto relative = spawnDetached(std::vector<std::string>{"xterm", "-e", "true"});
    ASSERT_FALSE(relative.has_value());
    EXPECT_EQ(relative.error().stage, SpawnFailure::Stage::Setup);
    EXPECT_EQ(relative.error().error, EINVAL);
}

// #2461: as a RunAs, the program gets exactly the environment given, and runs as that user. Switching to
// oneself is all a test that isn't root may do; becoming another user needs root.
TEST(DetachedSpawnTest, AsARunAsTheProgramGetsOnlyItsEnvironment)
{
    const ScopedTempDir dir("tasksmack_detached_runas");
    const std::filesystem::path out = dir.path / "env.txt";
    const std::array<std::string, 3> argv{
        "/bin/sh", "-c", std::format("{{ env; id -u; id -g; }} > '{0}.tmp' && mv '{0}.tmp' '{0}'", out.string())};
    const RunAs self{.uid = ::getuid(), .gid = ::getgid(), .environment = {"ONLY=this", "PATH=/usr/bin:/bin"}, .groups = {}};
    const auto result = [&]
    {
        // TaskSmack's own, only while the program is spawned (#4361): it must not reach the program
        const ::TestSupport::ScopedEnv leak("TASKSMACK_RUNAS_LEAK", "1");
        EXPECT_TRUE(leak.applied());
        return spawnDetached(argv, self);
    }();
    ASSERT_TRUE(result.has_value()) << spawnFailureMessage(result.error(), argv[0]);

    const std::string recorded = waitForFile(out).value_or("");
    const std::vector<std::string> got = lines(recorded);
    EXPECT_NE(std::ranges::find(got, "ONLY=this"), got.end()) << recorded;
    EXPECT_EQ(recorded.find("TASKSMACK_RUNAS_LEAK"), std::string::npos) << recorded;
    EXPECT_EQ(recorded.find("HOME="), std::string::npos) << recorded;
    ASSERT_GE(got.size(), 2U);
    EXPECT_EQ(got[got.size() - 2], std::to_string(::getuid()));
    EXPECT_EQ(got.back(), std::to_string(::getgid()));
}

// #3298: run as root (sudo tasksmack), a RunAs's program gets every group the RunAs lists, not only its
// primary; an empty list gives the primary alone. Only root may set supplementary groups, so this needs root
// (CI's root coverage pass), and it becomes nobody (65534) to show the switch.
TEST(DetachedSpawnTest, AsRootARunAsGetsItsWholeGroupListOrThePrimaryAlone)
{
    if (::geteuid() != 0)
    {
        GTEST_SKIP() << "only root sets supplementary groups";
    }
    constexpr uid_t NOBODY = 65534;
    constexpr gid_t NOGROUP = 65534;
    const ScopedTempDir dir("tasksmack_detached_runas_groups");
    std::filesystem::permissions(dir.path, std::filesystem::perms::all); // nobody writes its answer here
    const auto groupsOf = [&dir](const RunAs& runAs, const char* name) -> std::vector<std::string>
    {
        const std::filesystem::path out = dir.path / name;
        const std::array<std::string, 3> argv{"/bin/sh", "-c", std::format("id -G > '{0}.tmp' && mv '{0}.tmp' '{0}'", out.string())};
        const auto result = spawnDetached(argv, runAs);
        EXPECT_TRUE(result.has_value()) << (result.has_value() ? std::string{} : spawnFailureMessage(result.error(), argv[0]));
        std::vector<std::string> groups;
        std::istringstream words(waitForFile(out).value_or(""));
        for (std::string word; words >> word;)
        {
            groups.push_back(word);
        }
        std::ranges::sort(groups);
        return groups;
    };
    const RunAs withGroups{.uid = NOBODY, .gid = NOGROUP, .environment = {"PATH=/usr/bin:/bin"}, .groups = {NOGROUP, 4, 100}};
    std::vector<std::string> expected{"100", "4", "65534"};
    std::ranges::sort(expected);
    EXPECT_EQ(groupsOf(withGroups, "with-groups.txt"), expected);

    const RunAs primaryOnly{.uid = NOBODY, .gid = NOGROUP, .environment = {"PATH=/usr/bin:/bin"}, .groups = {}};
    EXPECT_EQ(groupsOf(primaryOnly, "primary-only.txt"), std::vector<std::string>{"65534"});
}

// #3855: as root and as itself, the program gets the system's PATH, not the one TaskSmack was started with (sudo -E keeps
// the user's), so a script it runs can't pick up a helper of the user's.
TEST(DetachedSpawnTest, AsRootAProgramGetsTheSystemsPath)
{
    if (::geteuid() != 0)
    {
        GTEST_SKIP() << "only a root TaskSmack's children get the system's PATH";
    }
    const ScopedTempDir dir("tasksmack_detached_root_path");
    const std::filesystem::path out = dir.path / "path.txt";
    const std::array<std::string, 3> argv{
        "/bin/sh", "-c", std::format("printf '%s' \"$PATH\" > '{0}.tmp' && mv '{0}.tmp' '{0}'", out.string())};
    const auto result = [&]
    {
        // A planted PATH only while the program is spawned, and the real one back however the test ends (#4361)
        const ::TestSupport::ScopedEnv path("PATH", "/tmp/tasksmack-3855-planted:/usr/bin:/bin");
        EXPECT_TRUE(path.applied());
        return spawnDetached(argv);
    }();
    ASSERT_TRUE(result.has_value()) << spawnFailureMessage(result.error(), argv[0]);
    EXPECT_EQ(waitForFile(out).value_or(""), Platform::RootTools::trustedRootPath()); // ROOT_TOOL_PATH's root-only folders (#4396)
}

TEST(DetachedSpawnTest, AUserItCantBecomeIsReportedAndStartsNothing)
{
    if (::geteuid() == 0)
    {
        GTEST_SKIP() << "root can become any user";
    }
    const ScopedTempDir dir("tasksmack_detached_runas_refused");
    const std::filesystem::path marker = dir.path / "ran";
    const std::array<std::string, 3> argv{"/bin/sh", "-c", std::format("touch '{}'", marker.string())};
    const RunAs other{.uid = ::getuid() + 1, .gid = ::getgid(), .environment = {}, .groups = {}};
    const auto result = spawnDetached(argv, other);
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error().stage, SpawnFailure::Stage::SwitchUser);
    EXPECT_EQ(result.error().error, EPERM);
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    EXPECT_FALSE(std::filesystem::exists(marker));
    EXPECT_EQ(spawnFailureMessage(result.error(), "/usr/bin/xdg-open"),
              "Could not start /usr/bin/xdg-open as the user TaskSmack was started for: " + std::system_category().message(EPERM));
}

TEST(DetachedSpawnTest, FailureMessagesNameTheProgramAndTheCause)
{
    EXPECT_EQ(spawnFailureMessage({.stage = SpawnFailure::Stage::Exec, .error = ENOENT}, "/usr/bin/xterm"),
              "Could not start /usr/bin/xterm: it no longer exists");
    EXPECT_EQ(spawnFailureMessage({.stage = SpawnFailure::Stage::Exec, .error = EACCES}, "/usr/bin/xterm"),
              "Could not start /usr/bin/xterm: permission denied");
    EXPECT_EQ(spawnFailureMessage({.stage = SpawnFailure::Stage::Fork, .error = EAGAIN}, "/usr/bin/xterm"),
              "Could not start a process for /usr/bin/xterm: " + std::system_category().message(EAGAIN));
    EXPECT_EQ(spawnFailureMessage({.stage = SpawnFailure::Stage::Setup, .error = EMFILE}, "/usr/bin/xterm"),
              "Could not prepare to start /usr/bin/xterm: " + std::system_category().message(EMFILE));
}

// --- Setup and fork failures no real system gives on demand, through SpawnHooks (#3374) ---

int failingOpenDevNull()
{
    errno = EMFILE;
    return -1;
}

int failingPipe2(int* /*fds*/, int /*flags*/)
{
    errno = ENFILE;
    return -1;
}

pid_t failingFork()
{
    errno = EAGAIN;
    return -1;
}

/// Counts fork calls in this process image: the intermediate child inherits the count, so its own fork (the
/// second) fails while TaskSmack's (the first) is real. Async-signal-safe: a plain int and fork(2).
int g_ForkCalls = 0;

pid_t secondForkFails()
{
    if (++g_ForkCalls == 2)
    {
        errno = EAGAIN;
        return -1;
    }
    return ::fork();
}

int failingDup2(int /*from*/, int /*to*/)
{
    errno = EBADF;
    return -1;
}

/// How many descriptors this process has open now.
[[nodiscard]] std::size_t openDescriptorCount()
{
    std::size_t count = 0;
    for ([[maybe_unused]] const auto& entry : std::filesystem::directory_iterator("/proc/self/fd"))
    {
        ++count;
    }
    return count;
}

/// Runs spawnDetached() on a fake terminal with @p hooks; checks it started nothing and left no child.
[[nodiscard]] SpawnFailure spawnThatFails(const Detail::SpawnHooks& hooks, const char* dirName)
{
    const ScopedTempDir dir(dirName);
    const std::filesystem::path terminal = writeFakeTerminal(dir.path, {}, 0);
    const std::vector<std::string> argv{terminal.string()};
    const auto result = Detail::spawnDetached(argv, hooks);
    errno = 0;
    EXPECT_EQ(waitNoHang(-1), -1) << "no child left to reap";
    EXPECT_EQ(errno, ECHILD);
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    EXPECT_FALSE(std::filesystem::exists(dir.path / "argv.txt")) << "nothing ran";
    return result.has_value() ? SpawnFailure{.stage = SpawnFailure::Stage::Setup, .error = 0} : result.error();
}

TEST(DetachedSpawnTest, NoDevNullOrNoPipeFailsSetupAndLeaksNoDescriptor)
{
    const std::size_t before = openDescriptorCount();
    Detail::SpawnHooks noDevNull;
    noDevNull.openDevNull = &failingOpenDevNull;
    const SpawnFailure open = spawnThatFails(noDevNull, "tasksmack_detached_spawn_open");
    EXPECT_EQ(open.stage, SpawnFailure::Stage::Setup);
    EXPECT_EQ(open.error, EMFILE);

    Detail::SpawnHooks noPipe;
    noPipe.pipe2 = &failingPipe2;
    const SpawnFailure pipe = spawnThatFails(noPipe, "tasksmack_detached_spawn_pipe");
    EXPECT_EQ(pipe.stage, SpawnFailure::Stage::Setup);
    EXPECT_EQ(pipe.error, ENFILE);
    EXPECT_EQ(openDescriptorCount(), before) << "/dev/null closed again when the pipe failed";
}

TEST(DetachedSpawnTest, AFailedForkInTaskSmackOrInTheIntermediateChildIsAForkFailure)
{
    Detail::SpawnHooks first;
    first.fork = &failingFork;
    const SpawnFailure taskSmacks = spawnThatFails(first, "tasksmack_detached_spawn_fork1");
    EXPECT_EQ(taskSmacks.stage, SpawnFailure::Stage::Fork);
    EXPECT_EQ(taskSmacks.error, EAGAIN);

    g_ForkCalls = 0;
    Detail::SpawnHooks second;
    second.fork = &secondForkFails;
    const SpawnFailure intermediates = spawnThatFails(second, "tasksmack_detached_spawn_fork2");
    EXPECT_EQ(intermediates.stage, SpawnFailure::Stage::Fork) << "reported through the pipe by the intermediate child";
    EXPECT_EQ(intermediates.error, EAGAIN);
    EXPECT_EQ(g_ForkCalls, 1) << "TaskSmack's own count: the second call was the child's";
    EXPECT_EQ(spawnFailureMessage(intermediates, "/usr/bin/xterm"),
              std::format("Could not start a process for /usr/bin/xterm: {}", std::system_category().message(EAGAIN)));
}

TEST(DetachedSpawnTest, StandardDescriptorsThatCantBeReplacedAreAnExecFailure)
{
    Detail::SpawnHooks hooks;
    hooks.dup2 = &failingDup2;
    const SpawnFailure failure = spawnThatFails(hooks, "tasksmack_detached_spawn_dup2");
    EXPECT_EQ(failure.stage, SpawnFailure::Stage::Exec) << "reported by the detached child before execve()";
    EXPECT_EQ(failure.error, EBADF);
}

} // namespace
} // namespace Platform::DetachedSpawn
