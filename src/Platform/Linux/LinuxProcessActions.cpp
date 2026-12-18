#include "LinuxProcessActions.h"

#include "DetachedSpawn.h"
#include "ErrnoText.h"
#include "FileManagerReveal.h"
#include "LinuxCoreDump.h"
#include "LinuxProcessActionsDetail.h"
#include "LinuxProcessControl.h"
#include "Platform/CommandWords.h"
#include "Platform/IProcessActions.h"
#include "Platform/Sha256.h"
#include "PosixGuards.h"
#include "PosixSpawn.h"
#include "ProcParsing.h"
#include "ProcPrivileges.h"
#include "RootDumpFolder.h"
#include "RootTools.h"
#include "RunProgramLookup.h"
#include "SessionUser.h"
#include "SyscallTrace.h"
#include "UserFolderAccess.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <expected>
#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>
#include <memory>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#ifdef TASKSMACK_HAS_SDBUS
#include "Platform/Linux/SdBusCall.h"
#include "Platform/Linux/SystemdBus.h"

#include <systemd/sd-bus.h>
#endif

#include <fcntl.h>

// NOLINTNEXTLINE(modernize-deprecated-headers) - POSIX signal.h provides kill() function, csignal does not
#include <signal.h>
#include <spawn.h>
#include <sys/poll.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/statvfs.h>
#include <sys/types.h> // NOLINT(misc-include-cleaner) - pid_t; clang-tidy 23 maps it to no header
// NOLINTNEXTLINE(misc-include-cleaner) - WNOHANG, WIFEXITED and WEXITSTATUS, which tidy maps elsewhere (see their uses)
#include <sys/wait.h>
#include <sys/xattr.h>
#include <unistd.h>

namespace Platform
{

namespace
{

using LinuxProcessDetail::openVerifiedTarget;
using LinuxProcessDetail::readSmallFile;
using LinuxProcessDetail::runCancellable;
using LinuxProcessDetail::sendThroughPidfd;
using LinuxProcessDetail::ToolRun;
using LinuxProcessDetail::verifyIdentity;
using Posix::FdGuard;

using RootTools::isExecutableFile;

/// The value of environment variable @p name, or empty when unset.
[[nodiscard]] std::string_view environmentValue(const char* name)
{
    // NOLINTNEXTLINE(concurrency-mt-unsafe) - nothing changes the environment once main() starts its threads, so getenv() on a worker is safe (#4434)
    const char* const value = std::getenv(name);
    return value != nullptr ? std::string_view(value) : std::string_view{};
}

/// Whether TaskSmack runs as root with CAP_SYS_PTRACE in its effective set, which strace exec'd from it
/// keeps (root keeps its effective capabilities across exec). An unreadable or malformed CapEff does
/// not count as having it (fail closed).
[[nodiscard]] bool rootWithSysPtrace()
{
    if (::geteuid() != 0)
    {
        return false;
    }
    const std::optional<std::string> status = readSmallFile("/proc/self/status");
    const std::optional<std::uint64_t> capEff = status ? ProcPrivileges::parseCapEff(*status) : std::nullopt;
    return SyscallTrace::rootTracerHasSysPtrace(true, capEff);
}

/// Whether the tool at @p tracerPath carries CAP_SYS_PTRACE as a file capability, whoever runs it.
[[nodiscard]] bool tracerHasFileCapability(const std::string& tracerPath)
{
    std::array<std::uint8_t, 64> xattr{};
    const auto len = ::getxattr(tracerPath.c_str(), "security.capability", xattr.data(), xattr.size());
    return len > 0 && SyscallTrace::fileCapsGrantSysPtrace(std::span<const std::uint8_t>(xattr.data(), static_cast<std::size_t>(len)));
}

/// What ptrace(2) will check when strace attaches to @p pid, read from /proc.
[[nodiscard]] SyscallTrace::PtraceContext ptraceContextFor(std::int32_t pid, const std::string& tracerPath)
{
    SyscallTrace::PtraceContext context;
    if (const std::optional<std::string> scope = readSmallFile("/proc/sys/kernel/yama/ptrace_scope"))
    {
        context.ptraceScope = SyscallTrace::parsePtraceScope(*scope);
    }
    const bool fileCapability = tracerHasFileCapability(tracerPath);
    const bool rootPrivilege = rootWithSysPtrace();
    context.privileged = fileCapability || rootPrivilege;
    context.privilegeIsInherited = rootPrivilege && !fileCapability;

    // ptrace requires the target's real, effective and saved IDs all to be the tracer's. A process
    // that is not dumpable (it changed credentials, or asked not to be) cannot be attached to either;
    // the kernel shows that by making root the owner of its /proc directory.
    const std::string procDir = "/proc/" + std::to_string(pid);
    const std::optional<std::string> status = readSmallFile(procDir + "/status");
    const auto uids = status ? SyscallTrace::parseStatusIds(*status, "Uid") : std::nullopt;
    const auto gids = status ? SyscallTrace::parseStatusIds(*status, "Gid") : std::nullopt;
    struct stat dirInfo{};
    const bool ownsProcDir = ::stat(procDir.c_str(), &dirInfo) == 0 && dirInfo.st_uid == ::geteuid();
    const auto allEqual = [](const std::optional<std::array<std::uint32_t, 3>>& ids, std::uint32_t expected)
    {
        return ids.has_value() && std::ranges::all_of(*ids, [expected](std::uint32_t id) { return id == expected; });
    };
    context.sameCredentials = ownsProcDir && allEqual(uids, ::geteuid()) && allEqual(gids, ::getegid());
    return context;
}

/// The name the kernel gives @p pid (/proc/<pid>/comm) without its newline; empty when it can't be read.
[[nodiscard]] std::string processComm(std::int32_t pid)
{
    std::string comm = readSmallFile(std::format("/proc/{}/comm", pid)).value_or(std::string{});
    while (!comm.empty() && (comm.back() == '\n' || comm.back() == '\r'))
    {
        comm.pop_back();
    }
    return comm;
}

/// The state letter of @p pid in /proc/<pid>/stat ('T' or 't' when stopped, by a signal or a tracer), so a
/// cancelled dump knows whether to wake it; '\0' when it can't be read.
[[nodiscard]] char processStateFromProc(std::int32_t pid)
{
    const std::string stat = readSmallFile(std::format("/proc/{}/stat", pid)).value_or(std::string{});
    return LinuxCoreDump::stateFromStat(stat).value_or('\0');
}

/// Whether @p pid is stopped, by a signal or a tracer, as @p syscalls reads its state.
[[nodiscard]] bool processIsStopped(const LinuxProcessSyscalls& syscalls, std::int32_t pid)
{
    return LinuxCoreDump::isStoppedState(syscalls.processState(pid));
}

/// Who traces @p pid (its TracerPid; 0 for nobody), or nullopt once its status can't be read (it is gone).
[[nodiscard]] std::optional<std::int32_t> tracerPidFromProc(std::int32_t pid)
{
    const std::optional<std::string> status = readSmallFile(std::format("/proc/{}/status", pid));
    return status.has_value() ? LinuxCoreDump::tracerPidFromStatus(*status) : std::nullopt;
}

/// Waits, up to LinuxCoreDump::DETACH_WAIT_MS, until @p pid is traced by @p tracerBefore again (whoever
/// traced it before the dump; usually nobody): the killed gdb has exited and let go of it (#2122).
void waitForDumperToDetach(const LinuxProcessSyscalls& syscalls, std::int32_t pid, std::int32_t tracerBefore)
{
    constexpr auto STEP = std::chrono::milliseconds(10);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(LinuxCoreDump::DETACH_WAIT_MS);
    for (;;)
    {
        const std::optional<std::int32_t> tracer = syscalls.tracerPid(pid);
        if (!tracer.has_value() || *tracer == tracerBefore || std::chrono::steady_clock::now() >= deadline)
        {
            return;
        }
        std::this_thread::sleep_for(STEP);
    }
}

constexpr std::size_t MAX_STDERR_KEPT = 4096;
constexpr int TOOL_POLL_MS = 50;

/// Appends what @p fd has ready to @p text, keeping its last MAX_STDERR_KEPT bytes. False at end of file.
bool readAvailable(int fd, std::string& text)
{
    std::array<char, 1024> chunk{};
    const ssize_t got = ::read(fd, chunk.data(), chunk.size()); // NOLINT(misc-include-cleaner) - ssize_t is from <sys/types.h>
    if (got <= 0)
    {
        return got < 0 && errno == EINTR;
    }
    text.append(chunk.data(), static_cast<std::size_t>(got));
    if (text.size() > MAX_STDERR_KEPT)
    {
        text.erase(0, text.size() - MAX_STDERR_KEPT);
    }
    return true;
}

} // namespace

namespace LinuxProcessDetail
{

ToolRun runCancellable(const LinuxProcessSyscalls& syscalls, const std::vector<std::string>& argv, const std::stop_token& stopToken)
{
    ToolRun run;
    std::array<int, 2> pipeFds{-1, -1};
    if (::pipe2(pipeFds.data(), O_CLOEXEC) != 0)
    {
        run.spawnError = std::error_code(errno, std::generic_category());
        return run;
    }
    const FdGuard readEnd(pipeFds[0]);
    FdGuard writeEnd(pipeFds[1]);

    // Owned from here (#4402): every allocation below can throw, and none leaks them.
    Posix::SpawnFileActions actions;
    Posix::SpawnAttributes attributes;
    if (!actions.ready() || !attributes.ready())
    {
        run.spawnError = std::make_error_code(std::errc::not_enough_memory); // the only way either init fails
        return run;
    }
    ::posix_spawn_file_actions_addopen(actions.get(), STDIN_FILENO, "/dev/null", O_RDONLY, 0);
    ::posix_spawn_file_actions_addopen(actions.get(), STDOUT_FILENO, "/dev/null", O_WRONLY, 0);
    ::posix_spawn_file_actions_adddup2(actions.get(), writeEnd.get(), STDERR_FILENO);
    // Nothing else of TaskSmack's: a descriptor a driver or library opened without close-on-exec would
    // otherwise pass into gcore and the gdb it runs, which ptraces another process (#2148).
    Posix::addCloseEverythingAboveStderr(actions.get());
    // Its own process group, so a cancel reaches the gdb gcore runs; an empty signal mask and default
    // dispositions, whatever this thread blocks or ignores.
    sigset_t signals{}; // NOLINT(misc-include-cleaner) - sigset_t is provided by <signal.h>
    sigemptyset(&signals);
    ::posix_spawnattr_setsigmask(attributes.get(), &signals);
    sigaddset(&signals, SIGPIPE);
    ::posix_spawnattr_setsigdefault(attributes.get(), &signals);
    ::posix_spawnattr_setpgroup(attributes.get(), 0);
    ::posix_spawnattr_setflags(attributes.get(), POSIX_SPAWN_SETPGROUP | POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_SETSIGDEF);

    std::vector<char*> args;
    args.reserve(argv.size() + 1);
    for (const std::string& arg : argv)
    {
        args.push_back(const_cast<char*>(arg.c_str())); // NOLINT(cppcoreguidelines-pro-type-const-cast) - posix_spawn's char* const[]
    }
    args.push_back(nullptr);
    // As root (#3855), gcore (a script that runs which, dirname and gdb by name) gets TaskSmack's environment with PATH
    // set to the system's tool directories, so none of a helper it runs comes from the invoking user's PATH.
    const bool root = ::geteuid() == 0;
    const std::vector<std::string> rootEnvironment = root ? RootTools::withRootPath(environ) : std::vector<std::string>{};
    std::vector<char*> envPointers;
    if (root)
    {
        envPointers.reserve(rootEnvironment.size() + 1);
        for (const std::string& entry : rootEnvironment)
        {
            envPointers.push_back(
                const_cast<char*>(entry.c_str())); // NOLINT(cppcoreguidelines-pro-type-const-cast) - posix_spawn's char* const[]
        }
        envPointers.push_back(nullptr);
    }
    pid_t spawnedChild = -1; // NOLINT(misc-include-cleaner) - from <sys/types.h>, which clang-tidy 23 doesn't map
    const int spawned = ::posix_spawn(
        &spawnedChild, argv.front().c_str(), actions.get(), attributes.get(), args.data(), root ? envPointers.data() : environ);
    {
        const FdGuard closing(std::move(writeEnd)); // Only the child writes: end of file once it is gone.
    }
    if (spawned != 0)
    {
        run.spawnError = std::error_code(spawned, std::generic_category());
        return run;
    }
    // From here every way out, an exception included (the stderr kept below grows), ends its whole group and reaps it
    // unless it was reaped below: gdb may be attached to the target, which would stay stopped (#2148, #4402). SIGTERM
    // first, so gdb detaches itself, and SIGKILL only for a group still running after the grace (#5201).
    Posix::ChildGuard child(
        spawnedChild, Posix::ChildGuard::Kill::Group, syscalls.waitPid, std::chrono::milliseconds(LinuxCoreDump::GCORE_TERM_GRACE_MS));

    for (;;)
    {
        pollfd ready{.fd = readEnd.get(), .events = POLLIN, .revents = 0};
        if (::poll(&ready, 1, TOOL_POLL_MS) > 0 && (ready.revents & (POLLIN | POLLHUP)) != 0)
        {
            static_cast<void>(readAvailable(readEnd.get(), run.stderrText));
        }
        int status = 0;
        // NOLINTNEXTLINE(misc-include-cleaner) - WNOHANG is provided by <sys/wait.h>
        const pid_t waited = syscalls.waitPid(child.get(), &status, WNOHANG);
        if (waited == child.get())
        {
            child.release();
            // Whatever it wrote last, up to the end of the pipe (or until nothing more is ready).
            pollfd rest{.fd = readEnd.get(), .events = POLLIN, .revents = 0};
            while (::poll(&rest, 1, 0) > 0 && readAvailable(readEnd.get(), run.stderrText))
            {
            }
            // NOLINTNEXTLINE(misc-include-cleaner) - WIFEXITED/WEXITSTATUS are provided by <sys/wait.h>
            run.exitStatus = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
            return run;
        }
        if (waited < 0 && errno != EINTR)
        {
            run.waitError = std::error_code(errno, std::generic_category());
            child.killAndReap(); // not left running: gdb may be attached to the target
            return run;
        }
        if (stopToken.stop_requested())
        {
            child.killAndReap();
            run.cancelled = true;
            return run;
        }
    }
}

} // namespace LinuxProcessDetail

namespace
{

/// Where /proc/<pid>/exe points, or the errno readlink gave (#3064).
[[nodiscard]] std::expected<std::string, int> executableLinkFromProc(std::int32_t pid)
{
    std::error_code error;
    const std::filesystem::path link = std::filesystem::read_symlink(std::format("/proc/{}/exe", pid), error);
    if (error)
    {
        return std::unexpected(error.value());
    }
    return link.string();
}

/// Whether @p path may be the file /proc/<pid>/exe is (#4397): false only when this system shows it isn't, that is
/// nothing at that path (ENOENT, ENOTDIR) or another file (a different device or inode). A stat that fails for any other
/// reason can't tell, so the answer is yes (#4630): root reading a user's AppImage on a FUSE mount without allow_other
/// gets EACCES from both, and opens its folder as before.
[[nodiscard]] bool isProcessExecutableFromProc(std::int32_t pid, const std::string& path)
{
    struct stat named{};
    if (::stat(path.c_str(), &named) != 0)
    {
        return errno != ENOENT && errno != ENOTDIR;
    }
    struct stat running{};
    if (::stat(std::format("/proc/{}/exe", pid).c_str(), &running) != 0)
    {
        return true; // can't tell
    }
    return named.st_dev == running.st_dev && named.st_ino == running.st_ino;
}

/// Whether the process is in this one's mount namespace (#4650); nullopt when either namespace link can't be read.
[[nodiscard]] std::optional<bool> sharesMountNamespaceFromProc(std::int32_t pid)
{
    struct stat theirs{};
    struct stat ours{};
    if (::stat(std::format("/proc/{}/ns/mnt", pid).c_str(), &theirs) != 0 || ::stat("/proc/self/ns/mnt", &ours) != 0)
    {
        return std::nullopt;
    }
    return theirs.st_dev == ours.st_dev && theirs.st_ino == ours.st_ino;
}

/// The real uid on /proc/<pid>/status's "Uid:" line (#4271): readable by anyone, dumpable or not.
[[nodiscard]] std::optional<uid_t> processRealUidFromProc(std::int32_t pid)
{
    const std::optional<std::string> status = readSmallFile(std::format("/proc/{}/status", pid));
    if (!status.has_value())
    {
        return std::nullopt;
    }
    const std::size_t at = status->find("\nUid:");
    if (at == std::string::npos)
    {
        return std::nullopt;
    }
    std::string_view rest = std::string_view(*status).substr(at + 5);
    while (!rest.empty() && (rest.front() == ' ' || rest.front() == '\t'))
    {
        rest.remove_prefix(1);
    }
    uid_t uid = 0;
    const auto [end, error] = std::from_chars(rest.data(), rest.data() + rest.size(), uid);
    if (error != std::errc{} || end == rest.data())
    {
        return std::nullopt;
    }
    return uid;
}

/// Why the executable of @p pid couldn't be read when the kernel refused it (EACCES/EPERM, #4271): another user's
/// process, or one of this user's own that the kernel protects from inspection (not dumpable: ssh-agent, gpg-agent,
/// a set-id program, a sandbox helper), which an Administrator session (CAP_SYS_PTRACE) can read.
[[nodiscard]] std::string_view refusedExecutableMessage(const LinuxProcessSyscalls& syscalls, std::int32_t pid)
{
    const std::optional<uid_t> owner = syscalls.processRealUid(pid);
    if (owner.has_value() && *owner == ::geteuid())
    {
        return "Its executable can't be read: this process of yours is protected from inspection (TaskSmack (Administrator) "
               "can read it)";
    }
    return "Its executable can't be read: it belongs to another user";
}

/// org.freedesktop.FileManager1.ShowItems([uri], "") on this user's session bus: Nautilus, Dolphin,
/// Nemo, Caja, Thunar and PCManFM answer it with the file selected (#3064). False when there is no
/// session bus or nothing answers in time.
// Tested against a fake FileManager1 on a private session bus (OpenFileLocationCallsShowItemsOnTheSessionBus, #3491).
[[nodiscard]] bool showItemOverSessionBus(const std::string& uri)
{
#ifdef TASKSMACK_HAS_SDBUS
    namespace Bus = SystemdBus::Detail;
    Bus::Bus bus;
    int result = sd_bus_open_user(bus.out());
    if (result < 0)
    {
        spdlog::debug("Open file location: no session bus ({})", Posix::errnoText(-result));
        return false;
    }
    (void) sd_bus_set_method_call_timeout(bus.get(), SystemdBus::CALL_TIMEOUT_USEC);
    Bus::BusError error;
    result = sd_bus_call_method(bus.get(),
                                "org.freedesktop.FileManager1",
                                "/org/freedesktop/FileManager1",
                                "org.freedesktop.FileManager1",
                                "ShowItems",
                                error.get(),
                                nullptr,
                                "ass",
                                1,
                                uri.c_str(),
                                ""); // no startup notification ID
    if (result < 0)
    {
        spdlog::debug("Open file location: ShowItems failed ({})", error.text(result));
        return false;
    }
    return true;
#else
    static_cast<void>(uri);
    return false;
#endif
}

/// @p syscalls with the trace and dump calls a test left null filled in with the real ones;
/// LinuxProcessControl fills in the thread listing the same way.
[[nodiscard]] LinuxProcessSyscalls withTraceAndDumpDefaults(LinuxProcessSyscalls syscalls)
{
    if (syscalls.ptraceContext == nullptr)
    {
        syscalls.ptraceContext = &ptraceContextFor;
    }
    if (syscalls.waitPid == nullptr)
    {
        syscalls.waitPid = realProcessSyscalls().waitPid;
    }
    if (syscalls.processState == nullptr)
    {
        syscalls.processState = &processStateFromProc;
    }
    if (syscalls.tracerPid == nullptr)
    {
        syscalls.tracerPid = &tracerPidFromProc;
    }
    if (syscalls.executableLink == nullptr)
    {
        syscalls.executableLink = &executableLinkFromProc;
    }
    if (syscalls.processRealUid == nullptr)
    {
        syscalls.processRealUid = &processRealUidFromProc;
    }
    if (syscalls.isProcessExecutable == nullptr)
    {
        syscalls.isProcessExecutable = &isProcessExecutableFromProc;
    }
    if (syscalls.sharesMountNamespace == nullptr)
    {
        syscalls.sharesMountNamespace = &sharesMountNamespaceFromProc;
    }
    if (syscalls.showItemInFileManager == nullptr)
    {
        syscalls.showItemInFileManager = &showItemOverSessionBus;
    }
    return syscalls;
}

} // namespace

LinuxProcessActions::LinuxProcessActions() : LinuxProcessActions(makeEfficiencyMemory())
{}

LinuxProcessActions::LinuxProcessActions(std::shared_ptr<LinuxProcessControl::EfficiencyMemory> efficiency)
    : LinuxProcessActions(discoverSyscallTraceTools(), realProcessSyscalls(), std::move(efficiency))
{}

LinuxProcessActions::LinuxProcessActions(SyscallTrace::Tools traceTools)
    : LinuxProcessActions(std::move(traceTools), realProcessSyscalls(), makeEfficiencyMemory())
{}

LinuxProcessActions::LinuxProcessActions(SyscallTrace::Tools traceTools, const LinuxProcessSyscalls& syscalls)
    : LinuxProcessActions(std::move(traceTools), syscalls, makeEfficiencyMemory())
{}

LinuxProcessActions::LinuxProcessActions(SyscallTrace::Tools traceTools,
                                         const LinuxProcessSyscalls& syscalls,
                                         std::shared_ptr<LinuxProcessControl::EfficiencyMemory> efficiency)
    : LinuxProcessControl(withTraceAndDumpDefaults(syscalls), std::move(efficiency)), m_TraceTools(std::move(traceTools))
{}

ProcessActionCapabilities LinuxProcessActions::actionCapabilities() const
{
    SyscallTraceAvailability syscallTrace = SyscallTraceAvailability::Available;
    if (m_TraceTools.tracerPath.empty())
    {
        syscallTrace = SyscallTraceAvailability::NoTracer;
    }
    else if (!m_TraceTools.terminal.has_value())
    {
        syscallTrace = SyscallTraceAvailability::NoTerminal;
    }
    ProcessActionCapabilities capabilities = LinuxProcessControl::actionCapabilities();
    capabilities.syscallTrace = syscallTrace;
    capabilities.canCreateDump = !m_TraceTools.coreDumperPath.empty(); // gdb's gcore (#807)
#ifdef TASKSMACK_HAS_SDBUS
    capabilities.canOpenFileLocation = true; // ShowItems is tried first; xdg-open, if found, is the fallback
#else
    capabilities.canOpenFileLocation = !m_TraceTools.folderOpenerPath.empty();
#endif
    capabilities.canHashImage = true;  // /proc/<pid>/exe (#3094)
    capabilities.canRunProgram = true; // Run new task (#3065)
    capabilities.canRunProgramAsAdministrator = ::geteuid() == 0 || !m_TraceTools.elevatorPath.empty();
    capabilities.runsProgramsAsRootDirectly = ::geteuid() == 0; // runProgram()'s own test: root runs it as it is (#4091)
    return capabilities;
}

SyscallTrace::Tools LinuxProcessActions::discoverSyscallTraceTools()
{
    // As root, these run as root: only from the system's own directories, and only files root put there (#3605).
    const bool root = ::geteuid() == 0;
    const std::string_view pathEnv = environmentValue("PATH");
    const auto find = [root, pathEnv](std::string_view name)
    {
        return RootTools::find(name, root, pathEnv);
    };
    SyscallTrace::Tools tools;
    tools.tracerPath = find("strace").value_or(std::string{});
    tools.terminal = SyscallTrace::selectTerminal(environmentValue("TERMINAL"), find);
    tools.coreDumperPath = find("gcore").value_or(std::string{});
    tools.folderOpenerPath = find("xdg-open").value_or(std::string{});
    tools.elevatorPath = find("pkexec").value_or(std::string{});
    spdlog::debug("System call tracing: strace {}, terminal {}; dump files: gcore {}; file locations: xdg-open {}; run as "
                  "administrator: pkexec {}",
                  tools.tracerPath.empty() ? std::string("not found") : tools.tracerPath,
                  tools.terminal ? tools.terminal->path : std::string("not found"),
                  tools.coreDumperPath.empty() ? std::string("not found") : tools.coreDumperPath,
                  tools.folderOpenerPath.empty() ? std::string("not found") : tools.folderOpenerPath,
                  tools.elevatorPath.empty() ? std::string("not found") : tools.elevatorPath);
    return tools;
}

ProcessActionResult LinuxProcessActions::launchSyscallTrace(const ProcessTarget& target)
{
    if (target.pid <= 0)
    {
        return ProcessActionResult::error("Invalid PID");
    }
    const SyscallTraceAvailability availability = actionCapabilities().syscallTrace;
    if (availability != SyscallTraceAvailability::Available || !m_TraceTools.terminal.has_value())
    {
        return ProcessActionResult::error(syscallTraceUnavailableReason(availability));
    }
    const SyscallTrace::Terminal& terminal = *m_TraceTools.terminal;

    // The same identity check as every other action: the pidfd is opened first, then the start time
    // compared, so the process checked is the one holding the PID now. strace then attaches by PID a
    // moment later -- it has no pidfd form -- so a target that exits in that instant and whose PID is
    // reused at once could still be the one traced; tracing only observes, and strace names the
    // process it attached to.
    std::expected<FdGuard, ProcessActionResult> verified = openVerifiedTarget(syscalls(), target);
    if (!verified.has_value())
    {
        spdlog::warn("Not tracing PID {}: {}", target.pid, verified.error().errorMessage);
        return std::move(verified.error());
    }
    const FdGuard pidfd = std::move(*verified);

    const SyscallTrace::PtraceContext context = syscalls().ptraceContext(target.pid, m_TraceTools.tracerPath);
    if (const std::optional<std::string> refusal = SyscallTrace::ptraceRefusal(target.pid, context))
    {
        spdlog::info("Not tracing PID {}: {}", target.pid, *refusal);
        return ProcessActionResult::error(*refusal);
    }
    // x-terminal-emulator and the like are links: what they resolve to decides who runs strace (#2140).
    std::error_code resolveError;
    const std::filesystem::path resolvedTerminal = std::filesystem::canonical(terminal.path, resolveError);
    if (const std::optional<std::string> refusal =
            SyscallTrace::serverTerminalRefusal(target.pid, context, resolveError ? terminal.path : resolvedTerminal.string()))
    {
        spdlog::info("Not tracing PID {}: {}", target.pid, *refusal);
        return ProcessActionResult::error(*refusal);
    }
    // Found at construction; make sure it has not been removed since, or the terminal would open and
    // close again at once.
    if (!isExecutableFile(m_TraceTools.tracerPath))
    {
        return ProcessActionResult::error(std::format("{} is no longer there or not executable", m_TraceTools.tracerPath));
    }

    const std::vector<std::string> command = SyscallTrace::tracerCommand(m_TraceTools.tracerPath, target.pid);
    const std::vector<std::string> argv = SyscallTrace::buildTerminalArgv(terminal, command);
    const auto spawned = DetachedSpawn::spawnDetached(argv);
    if (!spawned.has_value())
    {
        std::string message = DetachedSpawn::spawnFailureMessage(spawned.error(), terminal.path);
        spdlog::warn("Failed to open strace for PID {}: {}", target.pid, message);
        return ProcessActionResult::error(std::move(message));
    }
    spdlog::info("Opened {} running strace on PID {}", terminal.path, target.pid);
    return ProcessActionResult::ok();
}

std::expected<std::string, std::string> LinuxProcessActions::imageSha256(const ProcessTarget& target, const std::stop_token& stop)
{
    if (target.pid <= 0)
    {
        return std::unexpected(std::string("Invalid PID"));
    }
    // The identity check every action makes, then the read, then the pidfd asked whether the process survived
    // it: if it did, its PID never changed hands, so /proc/<pid>/exe opened its own image.
    std::expected<FdGuard, ProcessActionResult> verified = openVerifiedTarget(syscalls(), target);
    if (!verified.has_value())
    {
        return std::unexpected(std::move(verified.error().errorMessage));
    }
    const FdGuard pidfd = std::move(*verified);
    const std::filesystem::path image = std::filesystem::path("/proc") / std::to_string(target.pid) / "exe";
    // A kernel thread has no image: PF_KTHREAD in its stat, which anyone can read. Not by the exe link, whose check a
    // standard user fails with EACCES for a kernel thread and another user's process alike (#3723); another user's
    // falls through to the read, which words it.
    const std::optional<std::string> stat = readSmallFile("/proc/" + std::to_string(target.pid) + "/stat");
    const std::optional<ProcParsing::StatFields> fields = stat ? ProcParsing::parseStatFields(*stat) : std::nullopt;
    if (fields.has_value() && (fields->flags & ProcParsing::PF_KTHREAD_FLAG) != 0)
    {
        return std::unexpected(std::string("It has no executable file (a kernel thread)"));
    }
    // Another user's image is told by the open's errno (#3857), not by hashFile()'s message, which is strerror's text
    // in the session's language: a German one never matched "Permission denied". A process that exits meanwhile is
    // caught by the poll below either way.
    // POSIX open() is variadic
    const int probe = ::open(image.c_str(), O_RDONLY | O_CLOEXEC);
    const int probeError = errno;
    const FdGuard probeGuard(probe);
    const bool refused = probe < 0 && (probeError == EACCES || probeError == EPERM);
    std::expected<Sha256::Digest, std::string> digest = refused ? std::unexpected(std::string("refused")) : Sha256::hashFile(image, stop);
    int exited = syscalls().pollPidfd(pidfd.get());
    while (exited < 0 && errno == EINTR)
    {
        exited = syscalls().pollPidfd(pidfd.get());
    }
    if (exited != 0)
    {
        return std::unexpected(std::string("The process exited"));
    }
    if (!digest.has_value())
    {
        if (refused)
        {
            return std::unexpected(std::string(refusedExecutableMessage(syscalls(), target.pid)));
        }
        return std::unexpected(std::format("Its executable can't be read: {}", digest.error()));
    }
    return Sha256::toHex(*digest);
}

ProcessActionResult LinuxProcessActions::openFileLocation(const ProcessTarget& target)
{
    if (target.pid <= 0)
    {
        return ProcessActionResult::error("Invalid PID");
    }
    if (!actionCapabilities().canOpenFileLocation)
    {
        return IProcessActions::openFileLocation(target);
    }
    // The identity check every action makes, then the link read, then the pidfd asked whether the
    // process survived the read: if it did, its PID never changed hands, so the link was its own.
    std::expected<FdGuard, ProcessActionResult> verified = openVerifiedTarget(syscalls(), target);
    if (!verified.has_value())
    {
        return std::move(verified.error());
    }
    const FdGuard pidfd = std::move(*verified);
    const std::expected<std::string, int> link = syscalls().executableLink(target.pid);
    // The link's text is the path in the process's mount namespace (#4397): check that it names the running file here
    // too, before the pidfd says the process lasted. A deleted or replaced file can't be compared, so its path counts
    // only when the process shares this mount namespace (#4650): a container's upgraded /usr/sbin/nginx isn't the
    // host's /usr/sbin. A namespace that can't be read keeps the old answer.
    const bool deleted = link.has_value() && FileManagerReveal::withoutDeletedSuffix(*link).size() != link->size();
    const bool namesItHere = !link.has_value() || (deleted ? syscalls().sharesMountNamespace(target.pid).value_or(true)
                                                           : syscalls().isProcessExecutable(target.pid, *link));
    int exited = syscalls().pollPidfd(pidfd.get());
    while (exited < 0 && errno == EINTR)
    {
        exited = syscalls().pollPidfd(pidfd.get());
    }
    if (exited != 0)
    {
        return ProcessActionResult::error("The process exited");
    }
    if (!link.has_value())
    {
        if (link.error() == ENOENT)
        {
            return ProcessActionResult::error("It has no executable file (a kernel thread)");
        }
        if (link.error() == EACCES || link.error() == EPERM)
        {
            return ProcessActionResult::error(std::string(refusedExecutableMessage(syscalls(), target.pid)));
        }
        return ProcessActionResult::error(std::format("Its executable can't be read: {}", std::system_category().message(link.error())));
    }
    if (!namesItHere)
    {
        // A Flatpak's /app/bin/x, a container's /usr/sbin/nginx: nothing, or another file, at that path here.
        spdlog::info("PID {}'s executable {} is not that file on this system (another mount namespace)", target.pid, *link);
        return ProcessActionResult::error("Its executable is inside a sandbox or container, and has no folder on this system");
    }
    const std::string_view path = FileManagerReveal::withoutDeletedSuffix(*link);
    // Deleted or replaced since it started (an upgraded package): its folder is still worth opening.
    std::string note = deleted ? std::string("its file has since been deleted or replaced") : std::string{};

    // Root for another user (sudo, pkexec): xdg-open as them, in their session (#2461), and no D-Bus.
    const std::optional<DetachedSpawn::RunAs> user = SessionUser::invokingUserSession();
    if (!user.has_value() && syscalls().showItemInFileManager(FileManagerReveal::fileUri(path)))
    {
        spdlog::info("Asked the file manager to show {} (PID {})", path, target.pid);
        return ProcessActionResult::ok(std::move(note));
    }
    const std::string& opener = m_TraceTools.folderOpenerPath;
    if (opener.empty())
    {
        return ProcessActionResult::error("No file manager answered, and xdg-open isn't installed");
    }
    const std::array<std::string, 2> argv{opener, std::string(FileManagerReveal::parentFolder(path))};
    const auto spawned = user.has_value() ? DetachedSpawn::spawnDetached(argv, *user) : DetachedSpawn::spawnDetached(argv);
    if (!spawned.has_value())
    {
        std::string message = DetachedSpawn::spawnFailureMessage(spawned.error(), opener);
        spdlog::warn("Failed to open the folder of PID {}'s executable: {}", target.pid, message);
        return ProcessActionResult::error(std::move(message));
    }
    spdlog::info("Opened {} on {} (PID {})", opener, argv[1], target.pid);
    return ProcessActionResult::ok(std::move(note));
}

ProcessActionResult LinuxProcessActions::runProgram(const RunProgramRequest& request)
{
    const std::expected<std::vector<std::string>, std::string> words = CommandWords::split(request.commandLine);
    if (!words.has_value())
    {
        return ProcessActionResult::error(words.error());
    }
    if (words->empty())
    {
        return ProcessActionResult::error("Type the program to run");
    }
    const bool root = ::geteuid() == 0;
    // Root for another user (sudo, pkexec) and not asked for administrator: as that user, in their
    // session (#2461), so the program isn't root's by accident.
    const std::optional<DetachedSpawn::RunAs> user = request.asAdministrator ? std::nullopt : SessionUser::invokingUserSession();
    using RunProgramLookup::RunsAs;
    const RunsAs runsAs = RunProgramLookup::runsAsFor(root, request.asAdministrator, user.has_value());
    // The program as the account it runs as would find it (#4532, #4400), looked up here so a typo is said at once
    // rather than lost in the detached child.
    const std::optional<std::string> program = RunProgramLookup::findProgram(
        words->front(),
        runsAs,
        environmentValue("PATH"),
        user.has_value() ? RunProgramLookup::pathIn(user->environment) : std::string_view{},
        [](std::string_view name) { return RootTools::find(name, true, {}); },
        [&user](const std::string& path)
        { return user.has_value() && RunProgramLookup::executableBy(path, user->uid, user->gid, user->groups); });
    if (!program.has_value())
    {
        if (words->front().contains('/') && !words->front().starts_with('/'))
        {
            return ProcessActionResult::error(std::format("{} isn't a full path: type one starting with /", words->front()));
        }
        return ProcessActionResult::error(
            runsAs == RunsAs::Root
                ? std::format("{} wasn't found in the system's folders: type its full path, which is run as typed", words->front())
                : std::format("{} wasn't found, or isn't a program", words->front()));
    }
    std::vector<std::string> argv = *words;
    argv.front() = *program;

    // As administrator: through pkexec, which asks for the password itself; already root, as it is.
    if (request.asAdministrator && !root)
    {
        if (m_TraceTools.elevatorPath.empty())
        {
            return ProcessActionResult::error("pkexec isn't installed, so nothing can be run as administrator");
        }
        argv.insert(argv.begin(), m_TraceTools.elevatorPath);
    }
    const auto spawned = user.has_value() ? DetachedSpawn::spawnDetached(argv, *user) : DetachedSpawn::spawnDetached(argv);
    if (!spawned.has_value())
    {
        std::string message = DetachedSpawn::spawnFailureMessage(spawned.error(), argv.front());
        spdlog::warn("Run new task: {}", message);
        return ProcessActionResult::error(std::move(message));
    }
    spdlog::info("Run new task: started {}{}", *program, request.asAdministrator ? " as administrator" : "");
    return ProcessActionResult::ok();
}

ProcessDumpResult
LinuxProcessActions::createDump(const ProcessTarget& target, const std::filesystem::path& directory, const std::stop_token& stopToken)
{
    const std::string& gcore = m_TraceTools.coreDumperPath;
    if (gcore.empty())
    {
        return std::unexpected(std::string(DUMP_UNSUPPORTED_MESSAGE));
    }
    if (target.pid <= 0)
    {
        return std::unexpected(std::string("Invalid PID"));
    }
    // The identity check every action makes. gcore then attaches by PID -- it has no pidfd form -- so, as
    // with strace, a target that exits in that instant and whose PID is reused at once could be the one
    // dumped; the core names the process it was taken from.
    std::expected<FdGuard, ProcessActionResult> verified = openVerifiedTarget(syscalls(), target);
    if (!verified.has_value())
    {
        spdlog::warn("Not dumping PID {}: {}", target.pid, verified.error().errorMessage);
        return std::unexpected(verified.error().errorMessage);
    }
    const FdGuard pidfd = std::move(*verified);
    if (const std::optional<std::string> refusal = SyscallTrace::ptraceRefusal(
            target.pid, syscalls().ptraceContext(target.pid, LinuxCoreDump::gcoreDebuggerPath(gcore)), SyscallTrace::GCORE_TOOL))
    {
        spdlog::info("Not dumping PID {}: {}", target.pid, *refusal);
        return std::unexpected(*refusal);
    }
    if (!isExecutableFile(gcore))
    {
        return std::unexpected(std::format("{} is no longer there or not executable", gcore));
    }
    std::error_code ec;
    if (!std::filesystem::is_directory(directory, ec))
    {
        return std::unexpected(std::format("The folder {} doesn't exist", directory.string()));
    }
    // Run as root, gcore writes the dump by path as root (#4176): only into a folder only root may change, so no link
    // can be planted in it, nor the folder swapped. Not root, it writes as this account, into its own files.
    if (::geteuid() == 0)
    {
        const std::optional<std::string> refusal = RootDumpFolder::rootDumpRefusal(directory); // #4176, #4177
        if (refusal.has_value())
        {
            spdlog::warn("Not dumping PID {}: {}", target.pid, *refusal);
            return std::unexpected(std::format("TaskSmack runs as root, so a dump goes only into a folder only root may change, "
                                               "such as root's home folder: {}",
                                               *refusal));
        }
    }

    // A name not taken yet: the process name, PID and local time, then " (2)" and on. Reserved by
    // creating it (O_EXCL), an empty placeholder until the dump is renamed over it (#2147): two dumps
    // started in the same second -- the Processes menu and Process Details each have one -- get
    // different names, and so different ".partial" files, and nothing made there meanwhile is replaced.
    const std::string comm = processComm(target.pid);
    const std::time_t now = std::time(nullptr);
    std::tm local{};
    ::localtime_r(&now, &local);
    std::filesystem::path file;
    for (int attempt = 1; attempt <= LinuxCoreDump::MAX_NAME_ATTEMPTS && file.empty(); ++attempt)
    {
        std::filesystem::path candidate = directory / LinuxCoreDump::dumpFileName(comm, target.pid, local, attempt);
        // POSIX open() is variadic
        const int reserved = ::open(candidate.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, S_IRUSR | S_IWUSR);
        if (reserved >= 0)
        {
            ::close(reserved);
            file = std::move(candidate);
        }
        else if (errno != EEXIST)
        {
            return std::unexpected(
                std::format("Couldn't create the dump file in {}: {}", directory.string(), std::system_category().message(errno)));
        }
    }
    if (file.empty())
    {
        return std::unexpected(std::format("Couldn't find a free name for the dump file in {}", directory.string()));
    }
    // Every way out but success gives the reserved name back and removes gdb's working file, a throw included (#4931):
    // one before gcore starts (building its command line allocates) left the empty placeholder in the folder.
    struct ReservedFiles
    {
        const std::filesystem::path* file; // not a copy: making the guard must not allocate, so it can't throw
        std::filesystem::path written;     // set once it's named, below; cleared when the file there isn't this dump's
        bool published = false;            // the dump was renamed over the placeholder: keep it

        explicit ReservedFiles(const std::filesystem::path& reservedFile) noexcept : file(&reservedFile)
        {}
        ReservedFiles(const ReservedFiles&) = delete;
        ReservedFiles& operator=(const ReservedFiles&) = delete;
        ReservedFiles(ReservedFiles&&) = delete;
        ReservedFiles& operator=(ReservedFiles&&) = delete;
        ~ReservedFiles()
        {
            if (published)
            {
                return;
            }
            std::error_code removeError;
            if (!written.empty())
            {
                std::filesystem::remove(written, removeError);
            }
            std::filesystem::remove(*file, removeError);
        }
    };
    ReservedFiles reserved(file);

    // gcore writes "<prefix>.<pid>"; the prefix marks it partial until it is renamed into place.
    const std::filesystem::path prefix = file.string() + ".partial";
    reserved.written = LinuxCoreDump::gcoreOutputFile(prefix, target.pid);
    const std::filesystem::path& written = reserved.written;
    struct stat workingFile = {}; // its identity, to know it's still this file after gdb (the second #4177 review)
    // gdb's file, made first by this process: owner-only from the start (#4175), so no one opens it mid-write and keeps
    // reading, and the name reserved (O_EXCL, O_NOFOLLOW) against a link planted where gdb writes by path (#4176). gdb
    // writes into it (fopen "w" truncates an empty file, and bfd doesn't remove one first).
    {
        // POSIX open() is variadic
        const int partial = ::open(written.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, S_IRUSR | S_IWUSR);
        if (partial < 0)
        {
            const int error = errno;
            // Not this dump's file: taken from the guard first, so it never removes whatever is at that name, even if
            // the message below throws
            const std::filesystem::path taken = std::exchange(reserved.written, {});
            return std::unexpected(
                std::format("Couldn't make the dump's working file {}: {}", taken.string(), std::system_category().message(error)));
        }
        if (::fstat(partial, &workingFile) != 0)
        {
            const int error = errno;
            ::close(partial);
            return std::unexpected(
                std::format("Couldn't read the dump's working file {}: {}", written.string(), std::system_category().message(error)));
        }
        ::close(partial);
    }
    const bool wasStopped = processIsStopped(syscalls(), target.pid);
    const std::int32_t tracerBefore = syscalls().tracerPid(target.pid).value_or(0);
    spdlog::info("Writing a dump of PID {} with {} to {}", target.pid, gcore, file.string());
    // Under umask 077, so a file gdb makes anew (one swapped out of a shared folder: bfd recreates a non-empty one) is
    // owner-only too (the second #4177 review). Process-wide for the run, which only narrows what anything else makes;
    // counted, so two dumps at once (the Processes panel's and Process Details') neither undo nor keep it (#4258).
    // gdb was killed while attached (cancelled, TaskSmack lost track of gcore and killed it, #2751, or an exception
    // while it ran, #4402): the kernel detaches it, but a process its attach stopped may stay stopped. Killing gcore's
    // group doesn't wait for gdb (gcore's child) to exit, and until it has, the process shows 't' and its stop is still
    // to come (#2122): wait for gdb to let go first. One that was running before is then woken, through the pidfd, so
    // it is still the target.
    const auto wakeTargetGdbLeftStopped = [&]
    {
        waitForDumperToDetach(syscalls(), target.pid, tracerBefore);
        if (!wasStopped && processIsStopped(syscalls(), target.pid))
        {
            static_cast<void>(sendThroughPidfd(syscalls(), pidfd, SIGCONT));
        }
    };
    ToolRun run;
    try
    {
        const LinuxCoreDump::OwnerOnlyUmask ownerOnly;
        run = runCancellable(syscalls(), LinuxCoreDump::gcoreArgv(gcore, prefix.string(), target.pid), stopToken);
    }
    catch (...)
    {
        // runCancellable() killed and reaped gcore's group on the way out; the target is put back as a cancel puts it,
        // and the exception goes on (the guard removes the files). Should the wake throw too (it allocates), that one
        // goes on instead.
        wakeTargetGdbLeftStopped();
        throw;
    }
    if (run.spawnError)
    {
        return std::unexpected(std::format("Couldn't start {}: {}", gcore, run.spawnError.message()));
    }
    if (run.cancelled || run.waitError)
    {
        wakeTargetGdbLeftStopped();
        if (run.waitError)
        {
            // TaskSmack's failure, not gcore's: say so rather than "gcore failed".
            std::string message = std::format(
                "TaskSmack lost track of {} ({}), so it was stopped; the partial dump file was deleted", gcore, run.waitError.message());
            spdlog::warn("Dump of PID {} failed: {}", target.pid, message);
            return std::unexpected(std::move(message));
        }
        spdlog::info("Dump of PID {} cancelled", target.pid);
        return std::unexpected(std::string(LinuxCoreDump::CANCELLED_MESSAGE));
    }
    // The working file was made empty above (#4176): a core is one gdb wrote into, not merely one that exists.
    if (run.exitStatus != 0 || !std::filesystem::exists(written, ec) || std::filesystem::file_size(written, ec) == 0 || ec)
    {
        std::string message = LinuxCoreDump::gcoreFailureMessage(target.pid, run.exitStatus, run.stderrText);
        spdlog::warn("Dump of PID {} failed: {}", target.pid, message);
        return std::unexpected(std::move(message));
    }
    bool permissionsIgnored = false; // a normal session's dump on a drive that ignores Linux permissions (#4761)
    // Still the file made above, this account's, opened without following a link (a shared folder's member could swap
    // one in), and made owner-only through that descriptor before it's published (#4175, the second #4177 review).
    {
        // POSIX open() is variadic
        const int finished = ::open(written.c_str(), LinuxCoreDump::FINISHED_DUMP_OPEN_FLAGS);
        const int openError = errno;
        struct stat current = {};
        const bool opened = finished >= 0 && ::fstat(finished, &current) == 0;
        if (!opened && ::lstat(written.c_str(), &current) != 0)
        {
            current = {}; // nothing at that name
        }
        // Whether the name still holds the file made above, asked apart from whether it could be made private (#4931
        // review): one that is still ours stays the guard's to remove whatever fails next, so no core is left behind.
        const bool ours = S_ISREG(current.st_mode) && current.st_dev == workingFile.st_dev && current.st_ino == workingFile.st_ino &&
                          current.st_uid == ::geteuid();
        // And owner-only as the filesystem now says (#4648): one that ignores the fchmod (cifs without unix extensions)
        // returns 0 and leaves the file readable by everyone, with the process's memory in it.
        const bool same = opened && ours && ::fchmod(finished, S_IRUSR | S_IWUSR) == 0;
        // Why one of ours couldn't be made private: the reopen's error, or fchmod's, which ran because it's ours. Not used
        // for a file that isn't ours, where fchmod never ran and errno is whatever came before (#5295).
        const int error = opened ? errno : openError;
        struct stat made = {};
        const bool ownerOnly = same && ::fstat(finished, &made) == 0 && (made.st_mode & static_cast<mode_t>(S_IRWXG | S_IRWXO)) == 0;
        if (finished >= 0)
        {
            ::close(finished);
        }
        if (same && !ownerOnly)
        {
            if (::geteuid() == 0)
            {
                // Root writes into a folder only root may change (#4176), so its dump is never left for others to read.
                std::string message = std::format("Couldn't make the dump file {} private: its filesystem keeps it readable by "
                                                  "others (it ignores Linux permissions), so it was removed. TaskSmack runs as root: "
                                                  "choose a folder on a drive that keeps Linux permissions",
                                                  file.string());
                spdlog::warn("Not keeping the dump of PID {}: {}", target.pid, message);
                return std::unexpected(std::move(message));
            }
            // Not root (#4761): the user's own process, in a folder they chose, which the confirm said may ignore
            // permissions. Kept, and the result says who else can read it.
            spdlog::info(
                "The dump of PID {} at {} is readable by others: its filesystem ignores Linux permissions", target.pid, file.string());
            permissionsIgnored = true;
        }
        if (!same && ours)
        {
            // The file made above, which couldn't be reopened or made private: the guard removes it with the reserved name.
            return std::unexpected(std::format(
                "Couldn't make the dump file {} private, so it was removed: {}", file.string(), std::system_category().message(error)));
        }
        if (!same)
        {
            // Whatever is at that name now isn't the file made above (a shared folder's member could have swapped one
            // in): the guard leaves it alone and gives back only the reserved name
            const std::filesystem::path taken = std::exchange(reserved.written, {});
            return std::unexpected(
                std::format("Couldn't make the dump file {} private: it isn't the file TaskSmack made for it", taken.string()));
        }
    }
    // The result is built before the rename, so nothing after it can throw (#4931): a dump on disk is always one the
    // caller is told about.
    const std::uintmax_t size = std::filesystem::file_size(written, ec);
    ProcessDump result{
        .file = file,
        .sizeBytes = ec ? 0 : static_cast<std::uint64_t>(size),
        .note = permissionsIgnored ? std::string(LinuxCoreDump::PERMISSIONS_IGNORED_NOTE) : std::string{},
        .fromSnapshot = false,
        .liveReason = LinuxCoreDump::LIVE_REASON,
    };
    // Over the placeholder reserved above, which only this dump made.
    std::filesystem::rename(written, file, ec);
    if (ec)
    {
        return std::unexpected(std::format("Couldn't name the dump file {}: {}", file.string(), ec.message()));
    }
    reserved.published = true;
    // native(), not string(): a copy made here could throw after the dump is published (spdlog catches its own errors)
    spdlog::info("Wrote a dump of PID {} to {}", target.pid, file.native());
    return result;
}

DumpFolderCheck LinuxProcessActions::dumpFolderAccess(const std::filesystem::path& directory)
{
    if (::geteuid() == 0)
    {
        // Root refuses a folder on a drive that ignores permissions before the dump (RootDumpFolder::rootDumpRefusal()).
        // Run for a user (#4765): a folder they can't open (root's own TaskSmack-dumps) is named in the result with Copy,
        // as Windows' admin-only folder is (#4188), never handed to their file manager, which couldn't open it.
        const std::optional<DetachedSpawn::RunAs> user = SessionUser::invokingUserSession();
        if (user.has_value() &&
            !UserFolderAccess::canOpenFolder(directory, user->uid, user->gid, user->groups, &UserFolderAccess::statPath))
        {
            return {.access = DumpFolderAccess::AdministratorsOnly, .problem = {}};
        }
        return {};
    }
    struct statfs stats{};
    if (::statfs(directory.c_str(), &stats) == 0 && LinuxCoreDump::mayIgnorePermissions(static_cast<std::uint64_t>(stats.f_type)))
    {
        return {.access = DumpFolderAccess::MayIgnorePermissions, .problem = {}};
    }
    return {};
}

DumpSpace LinuxProcessActions::dumpSpace(const ProcessTarget& target, const std::filesystem::path& directory)
{
    DumpSpace space;
    struct statvfs stats{};
    if (!directory.empty() && ::statvfs(directory.c_str(), &stats) == 0)
    {
        space.freeBytes = static_cast<std::uint64_t>(stats.f_bavail) * static_cast<std::uint64_t>(stats.f_frsize);
    }
    if (target.pid > 0)
    {
        // Read first, then confirmed to have been the target's: a PID reused in between is not counted.
        std::ifstream file(std::format("/proc/{}/status", target.pid));
        const std::string status{std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
        if (!status.empty() && verifyIdentity(target).success)
        {
            space.processBytes = LinuxCoreDump::coreBytesFromStatus(status);
        }
    }
    return space;
}

} // namespace Platform
