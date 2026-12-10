#pragma once

// What LinuxProcessControl (the process-control half) and
// LinuxProcessActions (which adds the system call trace and dump files) both need (#2640). Internal to
// those two (and LinuxProcessControlEfficiency.cpp, #3772); defined in LinuxProcessControl.cpp, but runCancellable() in
// LinuxProcessActions.cpp.

#include "LinuxProcessControl.h"
#include "Platform/IProcessActions.h"
#include "PosixGuards.h"

#include <cstdint>
#include <expected>
#include <optional>
#include <stop_token>
#include <string>
#include <system_error>
#include <vector>

namespace Platform::LinuxProcessDetail
{

/// The target's pidfd, opened and then checked to be the target's (#4401): the descriptor first, then the start time.
/// Whatever process the pidfd refers to held the PID when it was opened; if the start time read afterwards is the
/// target's, that process is the target, because the target is older than any process that could take the PID after
/// it. From then on the pidfd keeps referring to it, so a reuse of the PID can't redirect what is done through it, and
/// an action with no pidfd form can ask it afterwards whether the target lasted.
///
/// Refused, with the message to return: no pidfd (it fails closed rather than act on the bare PID, as it refuses an
/// unknown start time, #973: only an old kernel or a seccomp filter lacks pidfd_open), or a process that isn't the
/// target. Owned from the moment it is opened.
[[nodiscard]] std::expected<Posix::FdGuard, ProcessActionResult> openVerifiedTarget(const LinuxProcessSyscalls& syscalls,
                                                                                    const ProcessTarget& target);

/// Confirm the process holding the target's PID now is the one the target names.
[[nodiscard]] ProcessActionResult verifyIdentity(const ProcessTarget& target);

/// Send `signal` through `pidfd`; 0 on success, -1 with errno set on failure.
[[nodiscard]] inline int sendThroughPidfd(const LinuxProcessSyscalls& syscalls, const Posix::FdGuard& pidfd, int signal)
{
    return syscalls.pidfdSendSignal(pidfd.get(), signal);
}

/// Start time of whatever process holds @p pid right now, or nullopt if there is none.
[[nodiscard]] std::optional<std::uint64_t> processStartTicks(std::int32_t pid);

/// Whether /proc has no entry for @p pid (ENOENT): the process has exited (#3330).
[[nodiscard]] bool processGone(std::int32_t pid);

/// Up to 4 KiB of a small /proc or /sys file, or nullopt when it can't be read.
[[nodiscard]] std::optional<std::string> readSmallFile(const std::string& path);

/// How a tool run by runCancellable() ended.
struct ToolRun
{
    std::error_code spawnError; ///< Set when it couldn't be started.
    bool cancelled = false;     ///< Killed because the stop token was requested.
    std::error_code waitError;  ///< Set when waiting on it failed, so it was killed (#2148, #2751).
    int exitStatus = -1;        ///< Its exit status when it exited on its own; -1 when a signal ended it.
    std::string stderrText;     ///< The last of what it wrote on stderr (4096 bytes at most).
};

/// Runs @p argv in a process group of its own, stdin and stdout on /dev/null and stderr kept, until it
/// exits or @p stopToken is requested; then the whole group is killed (gcore runs gdb under it) and
/// reaped, waited on through @p syscalls. On every other way out, an exception included, the group is killed and
/// reaped too (#4402). Blocking: called on createDump()'s worker thread.
[[nodiscard]] ToolRun
runCancellable(const LinuxProcessSyscalls& syscalls, const std::vector<std::string>& argv, const std::stop_token& stopToken);

} // namespace Platform::LinuxProcessDetail
