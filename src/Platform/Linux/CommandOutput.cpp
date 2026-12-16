#include "CommandOutput.h"

#include "PosixGuards.h"
#include "PosixSpawn.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <fcntl.h>
#include <signal.h> // NOLINT(modernize-deprecated-headers) - POSIX sigemptyset and sigaddset, which <csignal> lacks
#include <spawn.h>
#include <sys/poll.h>
#include <sys/types.h> // NOLINT(misc-include-cleaner) - pid_t; clang-tidy 23 maps it to no header
#include <sys/wait.h>
#include <unistd.h>

extern char**
    environ; // NOLINT(readability-redundant-declaration,cppcoreguidelines-avoid-non-const-global-variables) - POSIX: the process environment, for posix_spawn

namespace Platform
{

namespace
{

/// How often a child that has closed its output is checked for having exited, until the deadline.
constexpr std::chrono::milliseconds EXIT_POLL_STEP{5};

/// Waits for @p child without blocking. Sets @p reaped and returns its status once it has exited; returns nullopt
/// while it still runs. A failed wait (ECHILD: nothing left to wait for) sets @p reaped with no status.
// NOLINTNEXTLINE(misc-include-cleaner) - pid_t is from <sys/types.h>, which clang-tidy 23 doesn't map
[[nodiscard]] std::optional<int> reapIfExited(pid_t child, bool& reaped) noexcept
{
    int status = 0;
    for (;;)
    {
        // NOLINTNEXTLINE(misc-include-cleaner) - pid_t from <sys/types.h>, WNOHANG from <sys/wait.h>
        const pid_t got = ::waitpid(child, &status, WNOHANG);
        if (got == child)
        {
            reaped = true;
            return status;
        }
        if (got == 0)
        {
            return std::nullopt;
        }
        if (errno != EINTR)
        {
            reaped = true; // nothing left to wait for
            return std::nullopt;
        }
    }
}

} // namespace

CommandOutput runForOutput(const std::vector<std::string>& argv,
                           std::chrono::milliseconds timeout,
                           std::size_t maxBytes,
                           const std::vector<std::string>* environment)
{
    CommandOutput result;
    if (argv.empty())
    {
        return result;
    }
    std::vector<char*> args; // made first, with env below: the allocations before the spawn
    args.reserve(argv.size() + 1);
    for (const std::string& arg : argv)
    {
        args.push_back(const_cast<char*>(arg.c_str())); // NOLINT(cppcoreguidelines-pro-type-const-cast) - posix_spawn's char* const[]
    }
    args.push_back(nullptr);
    std::vector<char*> env; // the given environment, when there is one; made before the spawn too
    if (environment != nullptr)
    {
        env.reserve(environment->size() + 1);
        for (const std::string& entry : *environment)
        {
            env.push_back(const_cast<char*>(entry.c_str())); // NOLINT(cppcoreguidelines-pro-type-const-cast) - posix_spawn's char* const[]
        }
        env.push_back(nullptr);
    }

    std::array<int, 2> pipeFds{-1, -1};
    if (::pipe2(pipeFds.data(), O_CLOEXEC) != 0)
    {
        return result;
    }
    const Posix::FdGuard readEnd(pipeFds[0]);
    Posix::FdGuard writeEnd(pipeFds[1]);

    Posix::SpawnFileActions actions;
    Posix::SpawnAttributes attributes;
    if (!actions.ready() || !attributes.ready())
    {
        return result;
    }
    ::posix_spawn_file_actions_addopen(actions.get(), STDIN_FILENO, "/dev/null", O_RDONLY, 0);
    ::posix_spawn_file_actions_adddup2(actions.get(), writeEnd.get(), STDOUT_FILENO);
    ::posix_spawn_file_actions_addopen(actions.get(), STDERR_FILENO, "/dev/null", O_WRONLY, 0);
    Posix::addCloseEverythingAboveStderr(actions.get()); // nothing else of TaskSmack's
    // An empty signal mask and default dispositions, whatever this thread blocks or ignores.
    sigset_t signals{}; // NOLINT(misc-include-cleaner) - sigset_t is provided by <signal.h>
    sigemptyset(&signals);
    ::posix_spawnattr_setsigmask(attributes.get(), &signals);
    sigaddset(&signals, SIGPIPE);
    ::posix_spawnattr_setsigdefault(attributes.get(), &signals);
    ::posix_spawnattr_setflags(attributes.get(), POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_SETSIGDEF);

    pid_t spawnedChild = -1; // NOLINT(misc-include-cleaner) - from <sys/types.h>, which clang-tidy 23 doesn't map
    const int spawned = ::posix_spawnp(
        &spawnedChild, argv.front().c_str(), actions.get(), attributes.get(), args.data(), environment != nullptr ? env.data() : environ);
    {
        const Posix::FdGuard closing(std::move(writeEnd)); // only the child writes: end of file once it is gone
    }
    if (spawned != 0)
    {
        return result;
    }
    Posix::ChildGuard child(spawnedChild); // from here, every way out kills and reaps it unless it was reaped below
    result.started = true;

    const auto deadline = std::chrono::steady_clock::now() + timeout;
    const auto timeLeft = [deadline]
    {
        return std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now());
    };
    std::array<char, 4096> chunk{};
    for (;;)
    {
        const std::chrono::milliseconds left = timeLeft();
        if (left.count() <= 0)
        {
            result.timedOut = true;
            break;
        }
        pollfd ready{.fd = readEnd.get(), .events = POLLIN, .revents = 0};
        const int polled = ::poll(&ready, 1, static_cast<int>(left.count()));
        if (polled < 0 && errno == EINTR)
        {
            continue;
        }
        if (polled <= 0)
        {
            result.timedOut = polled == 0;
            break;
        }
        // NOLINTNEXTLINE(misc-include-cleaner) - ssize_t is from <sys/types.h>, which clang-tidy 23 doesn't map
        const ssize_t got = ::read(readEnd.get(), chunk.data(), chunk.size());
        if (got < 0 && errno == EINTR)
        {
            continue;
        }
        if (got <= 0)
        {
            break; // end of file: it closed its output, normally by exiting
        }
        const std::size_t room = maxBytes > result.output.size() ? maxBytes - result.output.size() : 0;
        result.output.append(chunk.data(), std::min(room, static_cast<std::size_t>(got)));
    }

    // Closing its output isn't exiting (`exec >&-; sleep 30`): it gets until the same deadline to exit, checked
    // without blocking, and is killed (ChildGuard) if it hasn't by then.
    std::optional<int> status;
    bool reaped = false;
    while (!result.timedOut)
    {
        status = reapIfExited(child.get(), reaped);
        if (reaped)
        {
            break;
        }
        const std::chrono::milliseconds left = timeLeft();
        if (left.count() <= 0)
        {
            result.timedOut = true;
            break;
        }
        std::this_thread::sleep_for(std::min(left, EXIT_POLL_STEP));
    }
    if (reaped)
    {
        child.release();
    }
    if (!result.timedOut && status.has_value() && WIFEXITED(*status)) // NOLINT(misc-include-cleaner) - from <sys/wait.h>
    {
        result.exitCode = WEXITSTATUS(*status); // NOLINT(misc-include-cleaner) - from <sys/wait.h>
    }
    return result; // a child still running here (timed out, or an error) is killed and reaped by ChildGuard
}

namespace Detail
{

void useListedClosesForTesting(bool on) noexcept
{
    Posix::useListedClosesForTesting(on);
}

} // namespace Detail

} // namespace Platform
