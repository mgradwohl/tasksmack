#pragma once

#include "Platform/CpuAffinity.h"
#include "Platform/IoPriorityTypes.h"
#include "Platform/SchedPolicy.h"
#include "Platform/WaitChain.h"

#include <array>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <format>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Platform
{

/// Result of a process action (kill, terminate, etc.)
struct ProcessActionResult
{
    bool success = false;
    std::string errorMessage;
    /// On success, how the action was carried out when that differs from what its name promises, as a
    /// phrase the result line appends: Windows affinity across processor groups is only a preference
    /// (#2173). Empty for a plain success and on failure.
    std::string successNote;
    /// On failure, whether the OS refused it for want of permission over the process (Windows: access denied;
    /// Linux: EPERM or EACCES), which acting as an administrator could cure: on Windows, BrokeredProcessActions
    /// retries such a failure through the elevated helper (#2308); Linux has no helper (#3580). False for every
    /// other failure.
    bool permissionDenied = false;
    /// On failure, whether the user called it off at a prompt of the system's (Windows: the UAC consent
    /// prompt dismissed, ERROR_CANCELLED), so the UI says it was cancelled rather than that it failed
    /// (Run new task, #3427). False for every other failure.
    bool cancelled = false;
    /// On a successful Efficiency mode on (Windows, #3327), the priority class it replaced with Idle (GetPriorityClass's
    /// value), so TaskSmack remembers it wherever the on ran: the elevated helper's reply carries it back. 0 for every
    /// other result, and when the class couldn't be read.
    std::uint32_t priorityClassBefore = 0;
    /// On failure, the file an elevated TaskSmack didn't show, so that no Explorer window runs as administrator
    /// (Open file location, #3669): the UI names it, with Copy, for the user to open. UTF-8. Empty for every other
    /// result, and never sent by the helper (it never opens anything).
    std::string withheldPath;

    static ProcessActionResult ok(std::string note = {})
    {
        return {
            .success = true,
            .errorMessage = {},
            .successNote = std::move(note),
            .permissionDenied = false,
            .cancelled = false,
            .withheldPath = {},
        };
    }
    static ProcessActionResult error(std::string msg)
    {
        return {
            .success = false,
            .errorMessage = std::move(msg),
            .successNote = {},
            .permissionDenied = false,
            .cancelled = false,
            .withheldPath = {},
        };
    }
    /// A failure for want of permission over the process (permissionDenied).
    static ProcessActionResult denied(std::string msg)
    {
        return {
            .success = false,
            .errorMessage = std::move(msg),
            .successNote = {},
            .permissionDenied = true,
            .cancelled = false,
            .withheldPath = {},
        };
    }
    /// Called off by the user at a system prompt (cancelled); @p msg says which.
    static ProcessActionResult cancelledByUser(std::string msg)
    {
        return {
            .success = false,
            .errorMessage = std::move(msg),
            .successNote = {},
            .permissionDenied = false,
            .cancelled = true,
            .withheldPath = {},
        };
    }
};

/// The process an action is meant for: its PID, and the start time that tells it apart from any
/// later process given the same PID.
///
/// A PID alone names a process only while that process is alive. Once it exits the system may hand
/// the PID to a new process, and an action dispatched by PID alone would land on that one instead
/// (#973). The start time is the same raw value the probe reports in
/// ProcessCounters::startTimeTicks -- creation time in 100ns FILETIME units on Windows, clock ticks
/// since boot from /proc/[pid]/stat on Linux -- so the platform can compare it against the process
/// it is about to act on.
struct ProcessTarget
{
    std::int32_t pid = 0;
    std::uint64_t startTimeTicks = 0; ///< 0 means unknown; an action on an unknown identity is refused.

    /// The same process: the same PID and the same start time. The Processes table's selection is
    /// keyed on this exact identity, never on a hash of it (#1503). An unknown start time (0) matches only
    /// another unknown one; mayStillBe() is the looser rule (#4385).
    [[nodiscard]] friend constexpr bool operator==(const ProcessTarget&, const ProcessTarget&) noexcept = default;
};

/// Whether a dialog or confirm opened for @p captured may stay open while @p live is shown: the same PID and,
/// when both know it, the same start time, so a reused PID is not taken for it (#973). A start time of 0 on either
/// side matches any. This decides only whether the dialog stays; it never authorizes an action. The action goes
/// to @p captured, and the platform checks that identity against the process it is about to act on: every
/// IProcessActions refuses a captured start time of 0, and checks a known one (#4385). Use == where identity
/// must be exact.
[[nodiscard]] constexpr bool mayStillBe(const ProcessTarget& captured, const ProcessTarget& live) noexcept
{
    if (captured.pid != live.pid)
    {
        return false;
    }
    return captured.startTimeTicks == 0 || live.startTimeTicks == 0 || captured.startTimeTicks == live.startTimeTicks;
}

/// An IPv4 TCP connection, by its endpoints: what closeTcpConnection() closes (#3358). Windows names no socket by
/// an inode, and SetTcpEntry() takes the four endpoint values, so they are the connection's name. Addresses in
/// network byte order, ports as host-order numbers.
struct TcpConnectionToClose
{
    std::array<std::uint8_t, 4> localAddress{};
    std::uint16_t localPort = 0;
    std::array<std::uint8_t, 4> remoteAddress{};
    std::uint16_t remotePort = 0;

    [[nodiscard]] friend constexpr bool operator==(const TcpConnectionToClose&, const TcpConnectionToClose&) noexcept = default;
};

/// How the platform names the socket Close connection closes (#3358): ProcessActionCapabilities::connectionCloseKey.
enum class ConnectionCloseKey : std::uint8_t
{
    SocketInode,   ///< closeConnection(), by the socket's inode (Linux, #3066)
    Tcp4Endpoints, ///< closeTcpConnection(), by an IPv4 TCP connection's endpoints (Windows: SetTcpEntry, with no IPv6 twin)
};

/// Whether the process found at a target's PID is the process the target names.
///
/// Refuses an unknown expected start time rather than skipping the check: acting on a PID that cannot
/// be confirmed is exactly the exposure this exists to close. Only kernel pseudo-processes (Windows'
/// Idle and System) report no start time, and those cannot be acted on anyway.
///
/// @param target            The process the caller meant.
/// @param actualStartTicks  Start time of the process holding the PID now, read by the platform.
/// @return ok() when they match; otherwise an error the UI can show as it stands.
[[nodiscard]] inline ProcessActionResult checkProcessIdentity(const ProcessTarget& target, std::uint64_t actualStartTicks)
{
    if (target.startTimeTicks == 0)
    {
        return ProcessActionResult::error(std::format("Cannot confirm the identity of process {}; action not sent", target.pid));
    }
    if (actualStartTicks != target.startTimeTicks)
    {
        return ProcessActionResult::error(
            std::format("Process {} has exited and its PID now belongs to a different process; action not sent", target.pid));
    }
    return ProcessActionResult::ok();
}

/// The I/O priority read for a process, or the message saying why it could not be read.
using IoPriorityReadResult = std::expected<IoPriority, std::string>;

/// How a read the OS refused for want of access begins (Windows, #3362): another user's or an elevated
/// process. The set may still succeed through the elevated helper, so the control lets Apply go ahead
/// with the current value unknown (ProcessIoPriorityView).
inline constexpr std::string_view IO_PRIORITY_READ_DENIED = "Access denied: can't read the I/O priority of process ";

/// The message for a read of @p pid's I/O priority refused for want of access.
[[nodiscard]] inline std::string ioPriorityReadDeniedMessage(std::int32_t pid)
{
    return std::format("{}{}", IO_PRIORITY_READ_DENIED, pid);
}

/// Whether @p error is ioPriorityReadDeniedMessage()'s.
[[nodiscard]] constexpr bool isIoPriorityReadDenied(std::string_view error) noexcept
{
    return error.starts_with(IO_PRIORITY_READ_DENIED);
}
/// Whether IProcessActions::launchSyscallTrace() can open a system call tracer on this machine (#182).
enum class SyscallTraceAvailability : std::uint8_t
{
    Unsupported, ///< No such action here (Windows, or the synthetic scenario): the UI hides it.
    Available,   ///< A tracer and a terminal to show it in were found.
    NoTracer,    ///< The platform supports it, but no tracer (strace) was found on PATH.
    NoTerminal,  ///< The platform supports it, but no terminal emulator was found to run it in.
};

/// Why the trace action cannot run, for the tooltip of its disabled button; empty when it can.
[[nodiscard]] constexpr const char* syscallTraceUnavailableReason(SyscallTraceAvailability availability) noexcept
{
    switch (availability)
    {
    case SyscallTraceAvailability::Unsupported:
        // Windows, and the synthetic scenario on any platform.
        return "Tracing system calls is not available here";
    case SyscallTraceAvailability::NoTracer:
        return "strace is not installed (or not on PATH). Install it (e.g. sudo apt install strace) and restart TaskSmack.";
    case SyscallTraceAvailability::NoTerminal:
        return "No terminal emulator was found to run strace in. Set $TERMINAL to one (a program name or absolute path), or "
               "install one such as gnome-terminal, konsole or xterm, and restart TaskSmack.";
    case SyscallTraceAvailability::Available:
        break;
    }
    return "";
}

/// How the machine's logical processors are grouped, for the Set affinity dialog (#1881): read on
/// demand, when the dialog opens, never per frame. Each part may be empty, meaning unknown; the dialog
/// then offers CPUs 0 to N-1 in one plain grid.
struct CpuAffinityLayout
{
    /// Windows processor groups' sizes (their maximum processor counts), in CPU order: group 0's CPUs
    /// come first, numbered as CpuAffinity numbers them. Empty (Linux) or one entry: no groups to show.
    std::vector<std::uint32_t> groupSizes;
    /// The CPUs that exist now, numbered as CpuAffinity numbers them; empty when unknown.
    CpuAffinity online;
    /// Each CPU's efficiency class on a hybrid CPU (higher is more performant), as
    /// CpuDetails::efficiencyClassByCoreId has it; empty on a CPU with one kind of core.
    std::vector<std::uint8_t> efficiencyClassByCpu;
    /// setAffinity() sets the choice as the process's default CPU sets rather than a hard affinity:
    /// Windows with more than one processor group, where one affinity mask can't span groups.
    bool appliedAsCpuSets = false;
};

/// A dump file IProcessActions::createDump() wrote (#807).
struct ProcessDump
{
    std::filesystem::path file;  ///< The file written.
    std::uint64_t sizeBytes = 0; ///< Its size on disk.
    std::string note;            ///< Something worth knowing about the dump (a 32-bit process's); empty when nothing.
    /// Written from a snapshot of the process (Windows: PssCaptureSnapshot's clone, #2001), so the
    /// process paused only while the snapshot was taken, not for the whole write.
    bool fromSnapshot = false;
    /// Why it was written from the running process instead, or, where the platform never takes a
    /// snapshot (ProcessActionCapabilities::dumpsFromSnapshot false), how; empty when fromSnapshot.
    std::string liveReason;
};

/// The dump file written, or the message saying why there is none.
using ProcessDumpResult = std::expected<ProcessDump, std::string>;

/// What createDump() says where the platform cannot write a dump.
inline constexpr const char* DUMP_UNSUPPORTED_MESSAGE = "Creating a dump file isn't available on this system";

/// What a dump's free-space check is made from (#2001): raw readings, each empty when it couldn't be
/// read. The estimate and the warning are the UI's (App::DumpDetail).
struct DumpSpace
{
    /// Bytes free to TaskSmack's user on the volume holding the folder.
    std::optional<std::uint64_t> freeBytes;
    /// The process's private bytes (its commit charge): a full dump holds at least that much.
    std::optional<std::uint64_t> processBytes;
};

/// Who can open a dump's folder (#4164; the folder, not the file, since the file is admin-only, #4188), as
/// IProcessActions::dumpFolderAccess() finds it.
enum class DumpFolderAccess : std::uint8_t
{
    NotChecked, ///< Not read: an unelevated session's folder, or a platform that doesn't check
    /// None of the less-privileged accounts the check looks for can list, read or change the folder (Windows, elevated);
    /// on Linux as root run for a user, that user can't open it (#4765)
    AdministratorsOnly,
    ReadableByUser, ///< Programs running as the signed-in user can list or read the folder, or can change who may
    Unknown,        ///< Its permissions couldn't be read
    Refused,        ///< The dump would refuse the folder: a junction or link, or not where its path says (problem)
    /// Linux, not root (#4761): the folder's filesystem may ignore Linux permissions (a Windows drive under WSL, a share,
    /// a FAT, exFAT or NTFS disk), so others who can read that drive could read a dump there. A hint: the dump is kept.
    MayIgnorePermissions,
};

/// What dumpFolderAccess() found, and why the folder is refused when it is.
struct DumpFolderCheck
{
    DumpFolderAccess access = DumpFolderAccess::NotChecked;
    std::string problem; ///< Why it is Refused; empty otherwise
};

/// The folder chosen in IProcessActions::chooseDumpFolder(), nullopt when the dialog was cancelled, or
/// the message saying why it couldn't be shown.
using FolderChoice = std::expected<std::optional<std::filesystem::path>, std::string>;

/// What chooseDumpFolder() says where the platform has no folder dialog.
inline constexpr const char* FOLDER_CHOICE_UNSUPPORTED_MESSAGE = "Choosing a folder isn't available on this system";

/// The signals beyond terminate, kill, suspend and resume that TaskSmack can send (#3063): what reloads a
/// daemon (Hangup), interrupts a tool as Ctrl+C does (Interrupt), asks for a core dump (Quit), or triggers
/// a program's own handler (User1, User2). Linux only (ProcessActionCapabilities::canSendSignals).
enum class ProcessSignal : std::uint8_t
{
    Hangup,    ///< SIGHUP
    Interrupt, ///< SIGINT
    Quit,      ///< SIGQUIT
    User1,     ///< SIGUSR1
    User2,     ///< SIGUSR2
};

/// What can be done to one thread of a process (#3069): Windows only (ProcessActionCapabilities::canActOnThreads).
/// Linux has no such call: a stop signal sent to one thread stops its whole thread group, and a fatal one ends the
/// whole process.
enum class ThreadAction : std::uint8_t
{
    Suspend, ///< SuspendThread: one more suspension; Windows counts them
    Resume,  ///< ResumeThread: one suspension fewer; the thread runs again once none are left
    End,     ///< TerminateThread: ended at once, with no chance to clean up
};

/// An action to retry as an administrator (IProcessActions::runAuthorized(), #2308): which one, its
/// target, and its argument where it has one.
struct AuthorizedAction
{
    enum class Kind : std::uint8_t
    {
        Terminate,
        Kill,
        Stop,
        Resume,
        SetPriority,       ///< nice
        SetIoPriority,     ///< ioClass and level
        SetAffinity,       ///< cpus
        SetEfficiencyMode, ///< efficiencyMode (#3071)
        CloseConnection,   ///< tcpConnection (#3358); the helper closes by IPv4 TCP endpoints only
        ThreadAction,      ///< tid and threadAction (#3069)
    };
    Kind kind = Kind::Terminate;
    ProcessTarget target;
    bool efficiencyMode = false;   ///< SetEfficiencyMode: on (true) or off
    std::uint64_t socketInode = 0; ///< CloseConnection, Linux (#3066): the socket, by inode. Never sent to the helper (#3784).
    /// CloseConnection on Windows (#3358): the IPv4 TCP connection, by its endpoints, which is all the helper closes
    /// by; all zero for one named by inode.
    // NOLINTNEXTLINE(readability-redundant-member-init) - {} lets designated initializers omit it without a warning
    TcpConnectionToClose tcpConnection{};
    std::int32_t tid = 0;               ///< ThreadAction: the thread
    std::uint64_t threadCreateTime = 0; ///< ThreadAction: when the thread confirmed was created (ProcessThread::createTime)
    ThreadAction threadAction = ThreadAction::Suspend;
    std::int32_t nice = 0;
    IoPriorityClass ioClass = IoPriorityClass::BestEffort;
    std::int32_t level = 4;
    // NOLINTNEXTLINE(readability-redundant-member-init) - {} lets designated initializers omit it without a warning
    CpuAffinity cpus{};
    // No SetSchedPolicy (#3886): the policy is Linux's, and Linux has no helper to redo a refused one (#3580).
};

/// Run new task (#3065): a program to start, as Task Manager's File > Run new task.
struct RunProgramRequest
{
    /// The program and its arguments: split as CommandWords::split() does on Linux, and as
    /// CommandWords::splitProgram() does on Windows (#3427), where the rest is the program's to parse.
    std::string commandLine;
    bool asAdministrator = false; ///< Started with administrator rights (Linux: through pkexec; Windows: the runas verb, UAC)
};

/// Capabilities for process actions.
struct ProcessActionCapabilities
{
    bool canTerminate = false;   // SIGTERM
    bool canKill = false;        // SIGKILL
    bool canStop = false;        // SIGSTOP
    bool canContinue = false;    // SIGCONT
    bool canSendSignals = false; // sendSignal(): HUP, INT, QUIT, USR1, USR2 (Linux, #3063)
    bool canSetPriority = false; // setpriority/SetPriorityClass
    /// setPriority() with Domain::Priority::classNice(Realtime) sets the Realtime priority class, read back
    /// to confirm it (Windows, #3429): the UI offers it behind a warning. False on Linux, where that value is
    /// nice -20.
    bool canSetRealtimePriority = false;
    bool canSetIoPriority = false; // ioprio_set (Linux), NtSetInformationProcess(ProcessIoPriority) (Windows, #3362)
    /// The Realtime I/O class too: ioprio_set(IOPRIO_CLASS_RT) needs CAP_SYS_NICE (or CAP_SYS_ADMIN) in
    /// TaskSmack's own effective set, read once at construction (Linux only, #1540).
    bool canSetRealtimeIoPriority = false;
    /// getIoPriority() and setIoPriority() speak Windows' I/O priority hints (IoPriorityClass::WindowsHint,
    /// #3362) rather than Linux's classes and levels, so the control offers Very low, Low, Normal and High.
    bool ioPriorityHints = false;
    /// setAffinity(): which processors the process may run on (#1887 Linux: sched_setaffinity;
    /// #1881 Windows).
    bool canSetAffinity = false;
    /// setSchedPolicy(): the CPU scheduling policy, Normal, Batch, Idle, FIFO or RR (#3086, #3219 Linux: sched_setscheduler).
    bool canSetSchedPolicy = false;
    /// The real-time FIFO and round robin policies too, without a refusal for want of privilege (#3219): CAP_SYS_NICE in
    /// TaskSmack's own effective set, read once at construction. False doesn't hide them: a user with an
    /// RLIMIT_RTPRIO (the audio group, say) may set them unprivileged, and the OS's refusal is shown as the result. Linux only; there is no
    /// helper to retry it (#3580).
    bool canSetRealtimeSchedPolicy = false;
    /// launchSyscallTrace(): found once, when the implementation is constructed, never per frame.
    SyscallTraceAvailability syscallTrace = SyscallTraceAvailability::Unsupported;
    /// createDump(): a full-memory dump file of the process (#807; Windows: MiniDumpWriteDump).
    bool canCreateDump = false;
    /// chooseDumpFolder(): a folder dialog for where dumps go (#2001; Windows: IFileOpenDialog).
    bool canChooseDumpFolder = false;
    /// createDump() first tries a snapshot of the process, so it pauses only while that is taken, and
    /// writes from the running process only when none can be (Windows: PssCaptureSnapshot, #2001).
    /// False: every dump is written from the running process, stopped for the whole write (Linux:
    /// gdb's gcore), and that is the normal case, not a fallback (#2241).
    bool dumpsFromSnapshot = false;
    /// runAuthorized() can retry a permissionDenied failure as an administrator, after a password
    /// prompt (Windows only: TaskSmackHelper.exe, #2308; Linux runs as Administrator instead, #3580). The UI then offers "Authenticate and
    /// retry".
    bool canAuthorizeInteractively = false;
    /// openFileLocation(): the file manager can be asked to show a process's executable (#3064; Linux:
    /// FileManager1 over D-Bus or xdg-open; Windows: SHOpenFolderAndSelectItems or explorer.exe /select, #3426).
    bool canOpenFileLocation = false;
    /// imageSha256(): the SHA-256 of a process's executable can be read (#3094, Look up on VirusTotal; Linux:
    /// /proc/<pid>/exe; Windows: the file its image was mapped from, as GetMappedFileNameW names it, #3646, #3861).
    bool canHashImage = false;
    /// runProgram(): Run new task can start a program (#3065), and with administrator rights too where
    /// canRunProgramAsAdministrator says so (Linux: pkexec is installed, or TaskSmack runs as root; Windows,
    /// #3427: TaskSmack isn't elevated, so the runas verb's UAC prompt can elevate it, while an elevated
    /// TaskSmack's tasks are elevated already).
    bool canRunProgram = false;
    bool canRunProgramAsAdministrator = false;
    /// Run as administrator runs the program directly, with no password asked (#4091): Linux, when TaskSmack itself runs
    /// as root (euid 0), as runProgram() decides it; false elsewhere. Run new task's tooltip says which it will do, from
    /// this rather than from the capability set, which a root container or a non-root process with capabilities splits.
    bool runsProgramsAsRootDirectly = false;
    /// runProgram() as administrator: the prompt asks for an administrator's name and password, and the program runs
    /// as that administrator (Windows, #4108: a standard user, whose runas verb has no consent prompt to give), not for
    /// the user's own approval. Read once, at construction.
    bool runAsAdministratorAsksCredentials = false;
    /// setEfficiencyMode(): Efficiency mode on or off, as Task Manager's (#3071; Windows: EcoQoS power
    /// throttling and the Idle priority class; Linux: nice 19 and a low cgroup cpu.weight, #3202).
    bool canSetEfficiencyMode = false;
    /// readWaitChains(): what each of a process's threads waits on, as Task Manager's "Analyze wait chain"
    /// (#3084; Windows: the Wait Chain Traversal API). False on Linux, where the UI offers no such item.
    bool canAnalyzeWaitChain = false;
    /// closeConnection(): shut down one of a process's sockets (#3066; Linux: pidfd_getfd() and shutdown()), or
    /// closeTcpConnection(): reset an IPv4 TCP connection (#3358; Windows: SetTcpEntry(MIB_TCP_STATE_DELETE_TCB)).
    bool canCloseConnections = false;
    /// Which of the two closes a connection, and so what names it (#3358): its inode, or its IPv4 TCP endpoints.
    ConnectionCloseKey connectionCloseKey = ConnectionCloseKey::SocketInode;
    /// actOnThread(): suspend, resume or end one thread of a process (#3069; Windows: SuspendThread, ResumeThread,
    /// TerminateThread). False on Linux, where Process Details' Threads section offers no row menu.
    bool canActOnThreads = false;
};

/// Interface for platform-specific process actions.
///
/// Every action takes a ProcessTarget rather than a bare PID, and an implementation must refuse the
/// action unless checkProcessIdentity() accepts the process it would act on.
class IProcessActions
{
  public:
    virtual ~IProcessActions() = default;

    IProcessActions() = default;
    IProcessActions(const IProcessActions&) = default;
    IProcessActions& operator=(const IProcessActions&) = default;
    IProcessActions(IProcessActions&&) = default;
    IProcessActions& operator=(IProcessActions&&) = default;

    /// What actions this platform supports. Cheap and non-blocking: Process Details asks every frame, on
    /// the UI thread, so it reports what was found at construction and never reads a file, asks the
    /// system for a list, or looks at a helper's channel (#3182).
    [[nodiscard]] virtual ProcessActionCapabilities actionCapabilities() const = 0;

    /// Send SIGTERM (graceful termination request).
    [[nodiscard]] virtual ProcessActionResult terminate(const ProcessTarget& target) = 0;

    /// Send SIGKILL (forceful kill).
    [[nodiscard]] virtual ProcessActionResult kill(const ProcessTarget& target) = 0;

    /// Send SIGSTOP (pause process).
    [[nodiscard]] virtual ProcessActionResult stop(const ProcessTarget& target) = 0;

    /// Send SIGCONT (resume paused process).
    [[nodiscard]] virtual ProcessActionResult resume(const ProcessTarget& target) = 0;

    /// Set process priority (nice value on Unix, priority class on Windows).
    /// @param target Process to change
    /// @param nice Nice value (-20 to 19 on Unix, mapped to priority class on Windows: -20, which
    ///             Domain::Priority::classNice() gives Realtime, sets the Realtime class where
    ///             actionCapabilities().canSetRealtimePriority says so, #3429)
    [[nodiscard]] virtual ProcessActionResult setPriority(const ProcessTarget& target, int32_t nice) = 0;

    /// Set the process's I/O priority (ioprio_set on Linux, for every thread; the ProcessIoPriority hint on
    /// Windows, #3362). Refused where actionCapabilities().canSetIoPriority is false, and for a class the
    /// platform doesn't have (WindowsHint on Linux, any other on Windows).
    /// @param target  Process to change
    /// @param ioClass Scheduling class
    /// @param level   Level within Realtime or BestEffort (0 highest to 7 lowest); the IoPriorityHint for
    ///                WindowsHint; ignored otherwise
    [[nodiscard]] virtual ProcessActionResult setIoPriority(const ProcessTarget& target, IoPriorityClass ioClass, int32_t level) = 0;

    /// Read the process's current I/O priority (ioprio_get on Linux, NtQueryInformationProcess's
    /// ProcessIoPriority on Windows), on demand for one process: it
    /// is not part of the sampled counters. Refused, as the actions are, unless the process at the
    /// target's PID is the target.
    [[nodiscard]] virtual IoPriorityReadResult getIoPriority(const ProcessTarget& target) = 0;
    /// Open a terminal window running a system call tracer (strace) attached to the target (#182).
    ///
    /// Returns once the terminal has been started, never waiting for it or the tracer to finish; the
    /// trace itself is shown and ended in that window. Like every action it refuses a target whose
    /// identity cannot be confirmed. Only LinuxProcessActions implements it. The default refuses it as
    /// unsupported, matching ProcessActionCapabilities' default syscallTrace (Unsupported), which an
    /// implementation that does not override this must leave as it is.
    [[nodiscard]] virtual ProcessActionResult launchSyscallTrace(const ProcessTarget& target)
    {
        static_cast<void>(target);
        return ProcessActionResult::error(syscallTraceUnavailableReason(SyscallTraceAvailability::Unsupported));
    }

    /// Opens the file manager on the target's executable, selected where the file manager can do that
    /// (#3064), as Task Manager's "Open file location". Returns once the file manager has been asked,
    /// never waiting for it. Refused, as every action is, unless the process at the target's PID is the
    /// target. The default refuses it as unsupported, matching
    /// ProcessActionCapabilities::canOpenFileLocation's default (false), which an implementation that
    /// does not override this must leave as it is.
    [[nodiscard]] virtual ProcessActionResult openFileLocation(const ProcessTarget& target)
    {
        static_cast<void>(target);
        return ProcessActionResult::error("Opening a file location isn't available on this system");
    }

    /// The SHA-256 of the program file the target runs (#3094), as 64 lowercase hex digits: what Look up on
    /// VirusTotal sends, never the file. Refused, as every action is, unless the process at the target's PID is
    /// the target. Blocking: it reads the whole file, so call it off the UI thread; @p stop abandons it. The
    /// default refuses it as unsupported, matching ProcessActionCapabilities::canHashImage's default (false),
    /// which an implementation that does not override this must leave as it is.
    [[nodiscard]] virtual std::expected<std::string, std::string> imageSha256(const ProcessTarget& target, const std::stop_token& stop)
    {
        static_cast<void>(target);
        static_cast<void>(stop);
        return std::unexpected(std::string("Hashing a process's executable isn't available on this system"));
    }

    /// Starts the program @p request names, detached from TaskSmack (#3065), and returns once it has been
    /// started, never waiting for it. Linux: its first word is looked up on PATH unless it holds a '/'.
    /// Windows (#3427): ShellExecuteExW opens it, so a document, a folder or a web address works too, and
    /// a dismissed UAC prompt is a cancelled result (ProcessActionResult::cancelled). The
    /// default refuses it as unsupported, matching ProcessActionCapabilities::canRunProgram's default
    /// (false), which an implementation that does not override this must leave as it is.
    [[nodiscard]] virtual ProcessActionResult runProgram(const RunProgramRequest& request)
    {
        static_cast<void>(request);
        return ProcessActionResult::error("Running a program isn't available on this system");
    }

    /// Lets the target run only on @p cpus (#1887), numbered as CpuAffinity and the per-core figures
    /// number them; refused when @p cpus is empty. Refused, as every action is, unless the process at
    /// the target's PID is the target. Where the choice is applied as a preference rather than a hard
    /// affinity (Windows CPU sets, #2173), the success carries a ProcessActionResult::successNote that
    /// says so. The default refuses it as unsupported, matching
    /// ProcessActionCapabilities::canSetAffinity's default (false), which an implementation that does
    /// not override this must leave as it is.
    [[nodiscard]] virtual ProcessActionResult setAffinity(const ProcessTarget& target, const CpuAffinity& cpus)
    {
        static_cast<void>(target);
        static_cast<void>(cpus);
        return ProcessActionResult::error("Setting CPU affinity isn't available on this system");
    }

    /// Sets the target's CPU scheduling policy (#3086) on every one of its threads: Normal, Batch or Idle with
    /// @p rtPriority 0, or the real-time FIFO or round robin with @p rtPriority from 1 to 99 (#3219); any other
    /// pair (Deadline included) is refused before the OS is asked (isValidSchedPolicySetting()), as is real time
    /// for the calling process itself. Setting Normal, Batch or Idle changes a thread under a real-time policy only
    /// with RealtimeThreads::Change, which the dialog passes only when it warned that the process runs real time;
    /// with Keep it is left as it is and the result says so. Refused, as every action is, unless the process at
    /// the target's PID is the target. The default refuses it as unsupported, matching
    /// ProcessActionCapabilities::canSetSchedPolicy's default (false), which an implementation that does not
    /// override this must leave as it is.
    [[nodiscard]] virtual ProcessActionResult
    setSchedPolicy(const ProcessTarget& target, SchedPolicy policy, std::int32_t rtPriority, RealtimeThreads realtimeThreads)
    {
        static_cast<void>(target);
        static_cast<void>(policy);
        static_cast<void>(rtPriority);
        static_cast<void>(realtimeThreads);
        return ProcessActionResult::error("Setting the scheduling policy isn't available on this system");
    }

    /// Writes a full-memory dump of the target into @p directory (#807), as Task Manager's "Create dump
    /// file" does, and returns the file written: from a snapshot of the process where the platform can
    /// take one (ProcessDump::fromSnapshot), else from the running process. Blocking, for seconds or minutes with a large process,
    /// so it is called on a worker thread, never the UI thread; it may run there while the UI thread
    /// calls the other actions, so an implementation keeps no state that this changes. Once
    /// @p stopToken is requested it stops at its next chance and deletes the partial file. Refused, as
    /// every action is, unless the process at the target's PID is the target. The default refuses it
    /// as unsupported, matching ProcessActionCapabilities::canCreateDump's default (false), which an
    /// implementation that does not override this must leave as it is.
    [[nodiscard]] virtual ProcessDumpResult
    createDump(const ProcessTarget& target, const std::filesystem::path& directory, const std::stop_token& stopToken)
    {
        static_cast<void>(target);
        static_cast<void>(directory);
        static_cast<void>(stopToken);
        return std::unexpected(std::string(DUMP_UNSUPPORTED_MESSAGE));
    }

    /// The free space on @p directory's volume and the target's private bytes, for the dump's confirm
    /// to warn when the dump may not fit (#2001). Reads the system each call: call it when the confirm
    /// opens or its folder changes, not per frame. The default knows neither.
    [[nodiscard]] virtual DumpSpace dumpSpace(const ProcessTarget& target, const std::filesystem::path& directory)
    {
        static_cast<void>(target);
        static_cast<void>(directory);
        return {};
    }

    /// Whether less-privileged programs can open @p directory itself, for the dump's confirm to hint
    /// (#4164); or why createDump() would refuse the folder. Read where createDump() holds and checks the folder
    /// (Windows, elevated); on Linux as root run for a user, whether that user can open it (#4765); and on Linux, not
    /// root, whether its filesystem may ignore permissions (#4761). NotChecked elsewhere. Reads the file system: on
    /// the confirm's worker, never the UI thread.
    /// The default checks nothing.
    [[nodiscard]] virtual DumpFolderCheck dumpFolderAccess(const std::filesystem::path& directory)
    {
        static_cast<void>(directory);
        return {};
    }

    /// Shows the platform's folder dialog, starting in @p initial, for where dump files go (#2001), and
    /// returns the folder chosen (nullopt: cancelled). Blocks until the user answers, so it is called
    /// on a worker thread, never the UI thread. @p ownerWindow is the native window the dialog is
    /// modal to (an HWND on Windows), or null. The default refuses it as unsupported, matching
    /// ProcessActionCapabilities::canChooseDumpFolder's default (false).
    [[nodiscard]] virtual FolderChoice chooseDumpFolder(const std::filesystem::path& initial, void* ownerWindow)
    {
        static_cast<void>(initial);
        static_cast<void>(ownerWindow);
        return std::unexpected(std::string(FOLDER_CHOICE_UNSUPPORTED_MESSAGE));
    }

    /// Sends @p signal to the process (#3063), with the same identity check and refusals as terminate():
    /// never to init or a kernel thread, and never to a reused PID. The default refuses it, matching
    /// canSendSignals' default (false).
    [[nodiscard]] virtual ProcessActionResult sendSignal(const ProcessTarget& target, ProcessSignal signal)
    {
        static_cast<void>(target);
        static_cast<void>(signal);
        return ProcessActionResult::error("Sending this signal isn't available on this system");
    }

    /// Turns Efficiency mode on (@p on) or off for the process (#3071), as Task Manager's toggle: on runs it
    /// at the lowest priority on the power-saving scheduler (Windows: EcoQoS and the Idle priority class);
    /// off hands that back and restores the priority it had before. Refused, as every action is, unless the
    /// process at the target's PID is the target, and for a protected or critical system process. The
    /// default refuses it, matching canSetEfficiencyMode's default (false).
    [[nodiscard]] virtual ProcessActionResult setEfficiencyMode(const ProcessTarget& target, bool on)
    {
        static_cast<void>(target);
        static_cast<void>(on);
        return ProcessActionResult::error("Efficiency mode isn't available on this system");
    }

    /// For BrokeredProcessActions' retry of a refused Efficiency mode off (Windows; #3868): a priority, as a nice, that
    /// the elevated helper should set instead of a plain off. Windows answers REALTIME_CLASS_NICE while an off is
    /// waiting to put back a Realtime class the in-process off couldn't (#3590, #3606); nullopt otherwise, and by
    /// default, when the off is retried as a plain off. Linux has no helper since #3580 and keeps the default.
    [[nodiscard]] virtual std::optional<std::int32_t> efficiencyNiceToRestore(const ProcessTarget& target) const
    {
        static_cast<void>(target);
        return std::nullopt;
    }

    /// The priority class Efficiency mode's on replaced for @p target, as this TaskSmack remembers it (#3327, Windows):
    /// an off the elevated helper finishes carries it, since the helper may never have seen the on (it ran here, or in
    /// an earlier helper), so the helper restores it rather than Normal. Still remembered afterwards. nullopt when none
    /// is, and by default.
    [[nodiscard]] virtual std::optional<std::uint32_t> efficiencyPriorityClassToRestore(const ProcessTarget& target) const
    {
        static_cast<void>(target);
        return std::nullopt;
    }

    /// Remembers @p priorityClass as the class Efficiency mode's on replaced for @p target (#3327, Windows), as this
    /// object's own on does: an on the helper ran, from its reply (ProcessActionResult::priorityClassBefore). As an on
    /// does, Idle (an on again) keeps a class already remembered. 0, or a value that isn't a priority class,
    /// remembers nothing. By default nothing is remembered.
    virtual void rememberEfficiencyPriorityClass(const ProcessTarget& target, std::uint32_t priorityClass)
    {
        static_cast<void>(target);
        static_cast<void>(priorityClass);
    }

    /// In the helper (#3327, Windows): @p priorityClass, carried by an off's request, is what that off restores for
    /// @p target, replacing whatever this helper remembers, Idle included. TaskSmack has seen every on since, while
    /// this helper may hold a class from an earlier on whose off ran elsewhere. Realtime is never taken from a request
    /// (#3776): an approved off would set it without Realtime's own warning, so the off restores the class this helper
    /// remembers, or else Normal. 0, or a value that isn't a priority class, changes nothing. By default nothing is
    /// remembered.
    virtual void setEfficiencyPriorityClassToRestore(const ProcessTarget& target, std::uint32_t priorityClass)
    {
        static_cast<void>(target);
        static_cast<void>(priorityClass);
    }

    /// Forgets the class remembered for @p target (#3327, Windows): the helper turned Efficiency mode off, so it is spent.
    virtual void forgetEfficiencyPriorityClass(const ProcessTarget& target)
    {
        static_cast<void>(target);
    }

    /// Shuts down the socket with inode @p socketInode that the process holds (#3066), as Process Explorer's and
    /// TCPView's Close Connection: both directions, so the peer sees the connection end, and the process gets an
    /// error on its next use of it. The process's own descriptor stays open. The same identity check as
    /// terminate(); a socket the process doesn't hold is refused. The default refuses it, matching
    /// canCloseConnections' default (false).
    [[nodiscard]] virtual ProcessActionResult closeConnection(const ProcessTarget& target, std::uint64_t socketInode)
    {
        static_cast<void>(target);
        static_cast<void>(socketInode);
        return ProcessActionResult::error("Closing a connection isn't available on this system");
    }

    /// Resets the IPv4 TCP connection @p connection that the process holds (#3358), as TCPView's Close Connection:
    /// Windows deletes its control block (SetTcpEntry(MIB_TCP_STATE_DELETE_TCB)) and sends the peer a reset, and
    /// the process gets an error on its next use of the socket. The same identity check as terminate(); the
    /// connection is looked up again just before, and refused when the process no longer holds it, when it is a
    /// listener, or when it has no remote end. Used where connectionCloseKey is Tcp4Endpoints; the default refuses
    /// it, matching canCloseConnections' default (false).
    [[nodiscard]] virtual ProcessActionResult closeTcpConnection(const ProcessTarget& target, const TcpConnectionToClose& connection)
    {
        static_cast<void>(target);
        static_cast<void>(connection);
        return ProcessActionResult::error("Closing a connection isn't available on this system");
    }

    /// Suspends, resumes or ends the thread @p tid of the process (#3069), as Process Explorer's Threads tab does.
    /// Refused, as every action is, unless the process at the target's PID is the target; for a thread that isn't the
    /// target's, or whose creation time isn't @p threadCreateTime (the thread the user confirmed, ProcessThread::createTime:
    /// a TID reused since, or an unknown 0, is refused); never for the System process, a critical process, or TaskSmack's own threads. The
    /// default refuses it, matching canActOnThreads' default (false).
    [[nodiscard]] virtual ProcessActionResult
    actOnThread(const ProcessTarget& target, std::int32_t tid, std::uint64_t threadCreateTime, ThreadAction action)
    {
        static_cast<void>(target);
        static_cast<void>(tid);
        static_cast<void>(threadCreateTime);
        static_cast<void>(action);
        return ProcessActionResult::error("Acting on one thread isn't available on this system");
    }

    /// Reads what each thread of the target waits on (#3084), as Task Manager's "Analyze wait chain": per
    /// thread, the chain from the thread through the object it waits on to the thread or process that owns
    /// it, and whether the chain is a cycle (a deadlock). Bounded: at most WAIT_CHAIN_MAX_THREADS threads,
    /// WAIT_CHAIN_MAX_NODES nodes each, and WAIT_CHAIN_TIME_BUDGET_MS in all. Blocking (each thread's chain
    /// may wait on another process), so it is called on a worker thread, never the UI thread; once
    /// @p stopToken is requested it stops before the next thread. Only reads: it changes nothing. Refused,
    /// as every action is, unless the process at the target's PID is the target. The default refuses it as
    /// unsupported, matching canAnalyzeWaitChain's default (false).
    [[nodiscard]] virtual WaitChainReadResult readWaitChains(const ProcessTarget& target, const std::stop_token& stopToken)
    {
        static_cast<void>(target);
        static_cast<void>(stopToken);
        return {
            .threads = {},
            .detail = WAIT_CHAIN_UNSUPPORTED_MESSAGE,
            .threadCount = 0,
            .status = WaitChainReadStatus::Unsupported,
            .threadsTruncated = false,
        };
    }

    /// Retries @p request (a signal, priority, I/O priority, affinity, scheduling policy or Efficiency mode change) as an administrator,
    /// asking for the password first if need be (#2308): what "Authenticate and retry" does after a
    /// permissionDenied failure. Blocks for as long as the prompt is up, so it runs on a worker, never
    /// the UI thread. The default refuses it, matching ProcessActionCapabilities'
    /// canAuthorizeInteractively default (false).
    [[nodiscard]] virtual ProcessActionResult runAuthorized(const AuthorizedAction& action, const std::stop_token& stopToken)
    {
        static_cast<void>(action);
        static_cast<void>(stopToken);
        return ProcessActionResult::error("Acting as an administrator isn't available");
    }

    /// The processor groups, the CPUs online and the core kinds, for the Set affinity dialog (#1881).
    /// Reads the system each call (GetLogicalProcessorInformationEx, sysfs), so it is called on a worker,
    /// once, and kept: the layout doesn't change while TaskSmack runs (#3182). Never on the UI thread. The
    /// default knows nothing (every part empty).
    [[nodiscard]] virtual CpuAffinityLayout affinityLayout() const
    {
        return {};
    }
};

} // namespace Platform
