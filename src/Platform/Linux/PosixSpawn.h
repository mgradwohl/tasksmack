#pragma once

// The one set of RAII owners for posix_spawn (#4402): its file actions, its attributes and the child it starts, for
// every runner that spawns a program and waits for it (CommandOutput's runForOutput(), the core dump's gcore run).

#if defined(__linux__) && __has_include(<spawn.h>)

#include <chrono>
#include <cstdint>

#include <spawn.h>
#include <sys/types.h> // NOLINT(misc-include-cleaner) - pid_t; clang-tidy 23 maps it to no header
#include <sys/wait.h>

namespace Platform::Posix
{

/// posix_spawn's file actions, destroyed on every path once initialised (an allocation after them may throw).
class [[nodiscard]] SpawnFileActions
{
  public:
    SpawnFileActions() noexcept;
    ~SpawnFileActions();
    SpawnFileActions(const SpawnFileActions&) = delete;
    SpawnFileActions& operator=(const SpawnFileActions&) = delete;
    SpawnFileActions(SpawnFileActions&&) = delete;
    SpawnFileActions& operator=(SpawnFileActions&&) = delete;

    /// Whether posix_spawn_file_actions_init() succeeded: spawn nothing with it if not.
    [[nodiscard]] bool ready() const noexcept
    {
        return m_Ready;
    }
    [[nodiscard]] posix_spawn_file_actions_t* get() noexcept
    {
        return &m_Actions;
    }

  private:
    posix_spawn_file_actions_t m_Actions{};
    bool m_Ready;
};

/// posix_spawn's attributes, destroyed on every path once initialised.
class [[nodiscard]] SpawnAttributes
{
  public:
    SpawnAttributes() noexcept;
    ~SpawnAttributes();
    SpawnAttributes(const SpawnAttributes&) = delete;
    SpawnAttributes& operator=(const SpawnAttributes&) = delete;
    SpawnAttributes(SpawnAttributes&&) = delete;
    SpawnAttributes& operator=(SpawnAttributes&&) = delete;

    /// Whether posix_spawnattr_init() succeeded: spawn nothing with it if not.
    [[nodiscard]] bool ready() const noexcept
    {
        return m_Ready;
    }
    [[nodiscard]] posix_spawnattr_t* get() noexcept
    {
        return &m_Attributes;
    }

  private:
    posix_spawnattr_t m_Attributes{};
    bool m_Ready;
};

/// Closes in the child every descriptor of TaskSmack's above stderr: with posix_spawn_file_actions_addclosefrom_np()
/// where glibc has it (2.34 and later), else one close per descriptor /proc/self/fd lists (#3762, #2148). Without it,
/// a descriptor a driver or library opened without close-on-exec would pass into the program.
void addCloseEverythingAboveStderr(posix_spawn_file_actions_t* actions);

/// Tests only (#3762): close the child's inherited descriptors one by one, from /proc/self/fd, as a glibc older than
/// 2.34 has to, even where posix_spawn_file_actions_addclosefrom_np() is there. Off by default.
void useListedClosesForTesting(bool on) noexcept;

/// Owns a spawned child until it is reaped: on any early exit, an exception included, kills it (SIGKILL) and reaps
/// it, so no process is left running unwatched and no zombie stays behind. A group guard given a grace period asks the
/// group to end first (#5201): see killAndReap().
class [[nodiscard]] ChildGuard
{
  public:
    /// Who the kill reaches: the child alone, or the process group it leads (POSIX_SPAWN_SETPGROUP with 0), so the
    /// programs it ran go too (gcore's gdb, which may be attached to a process it would leave stopped, #2148).
    enum class Kill : std::uint8_t
    {
        Child,
        Group,
    };
    /// waitpid(2), or a test's stand-in for it.
    using WaitFunction = pid_t (*)(pid_t pid, int* status, int options);

    /// @p grace: for Kill::Group, how long the group has to end after SIGTERM before SIGKILL; zero sends SIGKILL at once.
    explicit ChildGuard(pid_t child,
                        Kill kill = Kill::Child,
                        WaitFunction wait = &::waitpid,
                        std::chrono::milliseconds grace = std::chrono::milliseconds::zero()) noexcept
        : m_Child(child), m_Kill(kill), m_Wait(wait), m_Grace(grace)
    {}
    ~ChildGuard()
    {
        killAndReap();
    }
    ChildGuard(const ChildGuard&) = delete;
    ChildGuard& operator=(const ChildGuard&) = delete;
    ChildGuard(ChildGuard&&) = delete;
    ChildGuard& operator=(ChildGuard&&) = delete;

    [[nodiscard]] pid_t get() const noexcept
    {
        return m_Child;
    }
    /// It has been reaped: nothing left to do.
    void release() noexcept
    {
        m_Child = -1;
    }
    /// Kills it (its whole group, for Kill::Group) and reaps it now, if it is still owned; then owns nothing. A group
    /// with a grace period gets SIGTERM first, and SIGKILL only if a member is still running when the grace ends: a
    /// tracer such as gdb detaches from its target on SIGTERM, where SIGKILL can leave the target stopped (#5201).
    void killAndReap() noexcept;

  private:
    pid_t m_Child;
    Kill m_Kill;
    WaitFunction m_Wait;
    std::chrono::milliseconds m_Grace;
};

/// Whether a process in group @p group is still running: any but a zombie, which has already let go of everything it
/// held (#5201). Read from /proc with fixed buffers, so it can't throw or allocate. True when it can't tell: /proc
/// can't be listed, or a process's stat can't be read for any reason but its being gone.
[[nodiscard]] bool groupHasRunningMember(pid_t group) noexcept;

} // namespace Platform::Posix

#endif
