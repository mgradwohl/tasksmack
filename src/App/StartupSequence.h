#pragma once

// The order TaskSmack starts in, from the command line to the configuration (#4362). main.cpp gives each step and
// runStartup() runs them, so a test can check the order, which no test of one step can: main.cpp is in no test binary.
//
// Each step needs the one before it:
//   1. With an environment the less-privileged side may have set (elevated, or root for a user), the test hooks that
//      write files are ignored before anything reads one: each hook keeps its first answer for the whole run (#4104).
//   2. The config folder is chosen, and held where it must be, before the lock and the configuration look in it.
//   3. The instance lock is taken before the debug log is opened, which truncates it: a second TaskSmack, turned away
//      here, must not erase the running one's log (#1230).
//   4. The log is open before the other hooks and the configuration are read, so what they say reaches it. Its step reads
//      the log level's hooks, and the config folder's step reads that folder's.
//   5. The configuration is read last: an elevated restart has the lock only once the copy it replaces has saved (#2728).

#include <functional>
#include <optional>

namespace App
{

/// main.cpp's steps. All are needed.
struct StartupSteps
{
    std::function<bool()> environmentMayBeLessPrivileged;
    std::function<void()> ignoreWritingHooks; ///< Only when environmentMayBeLessPrivileged() says so
    std::function<void()> chooseConfigFolder;
    std::function<std::optional<int>()> takeInstanceLock; ///< The exit code, when another TaskSmack holds it
    std::function<void()> openLog;
    std::function<void()> readHooks;
    std::function<void()> loadConfig;
};

/// Runs @p steps in order. The exit code when takeInstanceLock() gave one, with no step after it run; otherwise nullopt,
/// and the app goes on to its window. A step that throws ends the start: the exception is the caller's.
[[nodiscard]] inline std::optional<int> runStartup(const StartupSteps& steps)
{
    if (steps.environmentMayBeLessPrivileged())
    {
        steps.ignoreWritingHooks();
    }
    steps.chooseConfigFolder();
    if (const std::optional<int> exitCode = steps.takeInstanceLock(); exitCode.has_value())
    {
        return exitCode;
    }
    steps.openLog();
    steps.readHooks();
    steps.loadConfig();
    return std::nullopt;
}

} // namespace App
