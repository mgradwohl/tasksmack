#pragma once

// The one set of RAII owners for posix_spawn (#4402): its file actions, its attributes and the child it starts, for
// every runner that spawns a program and waits for it (CommandOutput's runForOutput(), the core dump's gcore run).

#if defined(__linux__) && __has_include(<spawn.h>)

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
/// it, so no process is left running unwatched and no zombie stays behind.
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

    explicit ChildGuard(pid_t child, Kill kill = Kill::Child, WaitFunction wait = &::waitpid) noexcept
        : m_Child(child), m_Kill(kill), m_Wait(wait)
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
    /// Kills it (its whole group, for Kill::Group) and reaps it now, if it is still owned; then owns nothing.
    void killAndReap() noexcept;

  private:
    pid_t m_Child;
    Kill m_Kill;
    WaitFunction m_Wait;
};

} // namespace Platform::Posix

#endif
