#include "PosixSpawn.h"

#include <atomic>
#include <cerrno>
#include <charconv>
#include <filesystem>
#include <string>
#include <system_error>
#include <vector>

#include <features.h>
#include <signal.h> // NOLINT(modernize-deprecated-headers) - POSIX kill, which <csignal> lacks
#include <spawn.h>
#include <sys/types.h> // NOLINT(misc-include-cleaner) - pid_t; clang-tidy 23 maps it to no header
#include <unistd.h>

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

void ChildGuard::killAndReap() noexcept
{
    if (m_Child <= 0)
    {
        return;
    }
    ::kill(m_Kill == Kill::Group ? -m_Child : m_Child, SIGKILL);
    int status = 0;
    while (m_Wait(m_Child, &status, 0) < 0 && errno == EINTR)
    {
    }
    m_Child = -1;
}

} // namespace Platform::Posix
