#include "PosixSpawn.h"

#include "PosixGuards.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <filesystem>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include <dirent.h>
#include <features.h>
#include <signal.h> // NOLINT(modernize-deprecated-headers) - POSIX kill, which <csignal> lacks
#include <spawn.h>
#include <sys/types.h> // NOLINT(misc-include-cleaner) - pid_t; clang-tidy 23 maps it to no header
#include <time.h>      // NOLINT(modernize-deprecated-headers) - POSIX nanosleep, which <ctime> lacks
#include <unistd.h>

// NOLINTBEGIN(misc-include-cleaner) - POSIX: include-cleaner lacks mappings for the open flags
#include <fcntl.h>
// NOLINTEND(misc-include-cleaner)

namespace Platform::Posix
{

namespace
{

/// Whether a test asked for the listed closes even where posix_spawn_file_actions_addclosefrom_np() is there.
[[nodiscard]] std::atomic<bool>& listedClosesForTesting() noexcept
{
    static std::atomic<bool> on{false};
    return on;
}

/// Every descriptor above STDERR_FILENO this process has open now, from /proc/self/fd: what the child would inherit
/// of those opened without O_CLOEXEC (#3762: libbpf's or sd-bus's, as root ones only root could open). Empty when
/// /proc can't be read. A descriptor another thread opens after the listing isn't in it, and one it closes since is
/// harmless: glibc's posix_spawn ignores a close of a descriptor that is no longer open.
[[nodiscard]] std::vector<int> openDescriptorsAboveStderr()
{
    std::vector<int> fds;
    std::error_code ec;
    for (std::filesystem::directory_iterator entry("/proc/self/fd", ec), end; !ec && entry != end; entry.increment(ec))
    {
        const std::string name = entry->path().filename().string();
        int fd = -1;
        const auto [last, error] = std::from_chars(name.data(), name.data() + name.size(), fd);
        if (error == std::errc{} && last == name.data() + name.size() && fd > STDERR_FILENO)
        {
            fds.push_back(fd); // the listing's own descriptor too, which is closed by then: harmless, as above
        }
    }
    return fds;
}

} // namespace

SpawnFileActions::SpawnFileActions() noexcept : m_Ready(::posix_spawn_file_actions_init(&m_Actions) == 0)
{}

SpawnFileActions::~SpawnFileActions()
{
    if (m_Ready)
    {
        ::posix_spawn_file_actions_destroy(&m_Actions);
    }
}

SpawnAttributes::SpawnAttributes() noexcept : m_Ready(::posix_spawnattr_init(&m_Attributes) == 0)
{}

SpawnAttributes::~SpawnAttributes()
{
    if (m_Ready)
    {
        ::posix_spawnattr_destroy(&m_Attributes);
    }
}

void addCloseEverythingAboveStderr(posix_spawn_file_actions_t* actions)
{
#if defined(__GLIBC__) && (__GLIBC__ > 2 || (__GLIBC__ == 2 && __GLIBC_MINOR__ >= 34))
    if (!listedClosesForTesting().load(std::memory_order_relaxed))
    {
        ::posix_spawn_file_actions_addclosefrom_np(actions, STDERR_FILENO + 1);
        return;
    }
#endif
    for (const int fd : openDescriptorsAboveStderr())
    {
        ::posix_spawn_file_actions_addclose(actions, fd);
    }
}

void useListedClosesForTesting(bool on) noexcept
{
    listedClosesForTesting().store(on, std::memory_order_relaxed);
}

bool groupHasRunningMember(pid_t group) noexcept
{
    DIR* const proc = ::opendir("/proc");
    if (proc == nullptr)
    {
        return true; // can't tell: the caller kills
    }
    const DirGuard closing(proc);
    bool running = false;
    while (const dirent* entry = ::readdir(proc)) // NOLINT(concurrency-mt-unsafe) - a DIR of its own
    {
        const std::string_view name(static_cast<const char*>(entry->d_name));
        if (name.empty() || name.front() < '0' || name.front() > '9')
        {
            continue;
        }
        // "/proc/<pid>/stat" built by hand: nothing here may throw or allocate (a destructor's path).
        constexpr std::string_view PREFIX = "/proc/";
        constexpr std::string_view SUFFIX = "/stat";
        std::array<char, 64> path{};
        if (PREFIX.size() + name.size() + SUFFIX.size() >= path.size())
        {
            continue;
        }
        auto* out = std::ranges::copy(PREFIX, path.data()).out;
        out = std::ranges::copy(name, out).out;
        std::ranges::copy(SUFFIX, out);
        // NOLINTNEXTLINE(misc-include-cleaner) - the open flags are from <fcntl.h>, which clang-tidy 23 doesn't map
        const FdGuard stat(::open(path.data(), O_RDONLY | O_CLOEXEC));
        // Only a process gone since it was listed is skipped. Any other failure (out of descriptors, say) can't tell, so
        // it counts as running: a scan that can't read must not cut the grace short (the #5273 review).
        if (!stat.valid())
        {
            if (errno == ENOENT || errno == ESRCH)
            {
                continue;
            }
            running = true;
            break;
        }
        std::array<char, 512> text{};
        // NOLINTNEXTLINE(misc-include-cleaner) - ssize_t is from <sys/types.h>
        const ssize_t got = ::read(stat.get(), text.data(), text.size() - 1);
        if (got == 0 || (got < 0 && errno == ESRCH))
        {
            continue; // gone between the open and the read
        }
        if (got < 0)
        {
            running = true;
            break;
        }
        // "pid (comm) S ppid pgrp ...": comm may hold ')' and spaces, so the fields start after the last ')'.
        const std::string_view line(text.data(), static_cast<std::size_t>(got));
        const std::size_t close = line.rfind(')');
        if (close == std::string_view::npos || close + 2 >= line.size())
        {
            continue;
        }
        std::string_view rest = line;
        rest.remove_prefix(close + 2); // in range: checked above; remove_prefix, unlike substr, doesn't throw
        const char state = rest.front();
        // State, ppid, then pgrp.
        for (int field = 0; field < 2 && !rest.empty(); ++field)
        {
            const std::size_t space = rest.find(' ');
            if (space == std::string_view::npos)
            {
                rest = {};
            }
            else
            {
                rest.remove_prefix(space + 1);
            }
        }
        pid_t pgrp = 0;
        if (std::from_chars(rest.data(), rest.data() + rest.size(), pgrp).ec == std::errc{} && pgrp == group && state != 'Z' &&
            state != 'X')
        {
            running = true;
            break;
        }
    }
    return running;
}

void ChildGuard::killAndReap() noexcept
{
    if (m_Child <= 0)
    {
        return;
    }
    if (m_Kill == Kill::Group && m_Grace > std::chrono::milliseconds::zero())
    {
        // Asked to end first (#5201): gdb detaches from its target on SIGTERM, which SIGKILL can leave stopped. The
        // leader isn't reaped until the end, so its group id can't be reused while this waits.
        ::kill(-m_Child, SIGTERM);
        const auto deadline = std::chrono::steady_clock::now() + m_Grace;
        constexpr timespec POLL{.tv_sec = 0, .tv_nsec = 20'000'000};
        while (groupHasRunningMember(m_Child) && std::chrono::steady_clock::now() < deadline)
        {
            ::nanosleep(&POLL, nullptr);
        }
    }
    ::kill(m_Kill == Kill::Group ? -m_Child : m_Child, SIGKILL);
    int status = 0;
    while (m_Wait(m_Child, &status, 0) < 0 && errno == EINTR)
    {
    }
    m_Child = -1;
}

} // namespace Platform::Posix
