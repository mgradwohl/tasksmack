#pragma once

#include "Domain/KeyedLookup.h"
#include "Platform/CpuAffinity.h"
#include "Platform/IProcessProbe.h"
#include "Platform/IUdpTrafficCollector.h"
#include "Platform/IoPriorityTypes.h"
#include "Platform/ProcessTypes.h"
#include "WindowsProcessProbeMath.h"

#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00 // NOLINT(cppcoreguidelines-macro-usage) - Windows platform requirement
#endif

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WINVER
#define WINVER _WIN32_WINNT
#endif

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

// Windows headers must be in correct order:
// winsock2.h must come before windows.h
// windows.h must come before iphlpapi.h
// clang-format off
#include <winsock2.h>
#include <ws2ipdef.h>
#include <windows.h>
#include <iphlpapi.h>
#include <mstcpip.h>
// clang-format on

#include "WindowsAppIdentity.h"
#include "WindowsEnergyMeter.h"
#include "WindowsHandles.h"
#include "WindowsInferredOwner.h"
#include "WindowsMemoryCompressionSlot.h"
#include "WindowsNtQuery.h"
#include "WindowsProcessSnapshot.h"
#include "WindowsServiceConfig.h"
#include "WindowsSignatureWorker.h"

namespace Platform
{

/// The Win32/NT calls WindowsProcessProbe makes (#1718): the system's by default
/// (WindowsProcessProbe::systemFunctions()), fakes in tests, so the EStats network counters,
/// processor-group affinity and per-process detail reads, and their failures, can be tested
/// without elevation, a multi-group machine or a process that refuses them. Grouped by area.
/// Every member must be set, except those noted as nullable.
struct WindowsProcessProbeFunctions
{
    /// iphlpapi.dll's TCP EStats exports. Any may be null: without the IPv4 pair network counters
    /// are off; without the IPv6 pair (#1100) only IPv4 connections are walked.
    struct TcpEStats
    {
        using GetFn = DWORD(WINAPI*)(PMIB_TCPROW, TCP_ESTATS_TYPE, PUCHAR, ULONG, ULONG, PUCHAR, ULONG, ULONG, PUCHAR, ULONG, ULONG);
        using SetFn = DWORD(WINAPI*)(PMIB_TCPROW, TCP_ESTATS_TYPE, PUCHAR, ULONG, ULONG, ULONG);
        using Get6Fn = DWORD(WINAPI*)(PMIB_TCP6ROW, TCP_ESTATS_TYPE, PUCHAR, ULONG, ULONG, PUCHAR, ULONG, ULONG, PUCHAR, ULONG, ULONG);
        using Set6Fn = DWORD(WINAPI*)(PMIB_TCP6ROW, TCP_ESTATS_TYPE, PUCHAR, ULONG, ULONG, ULONG);

        GetFn getPerTcpConnectionEStats = nullptr;
        SetFn setPerTcpConnectionEStats = nullptr;
        Get6Fn getPerTcp6ConnectionEStats = nullptr;
        Set6Fn setPerTcp6ConnectionEStats = nullptr;
    };

    struct Network
    {
        /// Resolve the EStats exports, loading iphlpapi.dll into @p ownedModule (freed with the
        /// probe) if no one has loaded it. Called only when elevated.
        TcpEStats (*loadTcpEStats)(Windows::UniqueModule& ownedModule) = nullptr;
        DWORD(WINAPI* getExtendedTcpTable)(PVOID, PDWORD, BOOL, ULONG, TCP_TABLE_CLASS, ULONG) = nullptr;
    } network;

    struct System
    {
        Windows::NtQuerySystemInformationFn ntQuerySystemInformation = nullptr; // Nullable: nothing is enumerated
        WORD(WINAPI* getMaximumProcessorGroupCount)() = nullptr;
        DWORD(WINAPI* getMaximumProcessorCount)(WORD) = nullptr;
        BOOL(WINAPI* getLogicalProcessorInformationEx)(LOGICAL_PROCESSOR_RELATIONSHIP,
                                                       PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX,
                                                       PDWORD) = nullptr;
        std::uint32_t (*windowsBuildNumber)() = nullptr; // 0 if unknown
        /// The detail caches' clock (steady_clock::now()), so tests can hold time still or move it on
        /// rather than depend on how fast they run (#2054).
        std::chrono::steady_clock::time_point (*steadyNow)() = nullptr;
        /// The machine Windows runs as (Windows::nativeMachine()), read once at construction, against which
        /// a process's architecture is emulated or not (#2394). Nullable: every process's is then named alone.
        std::uint16_t (*nativeMachine)() = nullptr;
        /// The desktop's visible top-level windows, into its argument (WindowsProcessDetailReads::topLevelWindows()):
        /// the one window walk a sample (#3705), from which the Not responding check (#3084) and the window
        /// AppUserModelID lookup (#3457) both read. Nullable: no process is ever Not responding, and no window
        /// gives an AppUserModelID.
        void (*topLevelWindows)(std::vector<Windows::TopLevelWindow>& windows) = nullptr;
        /// Windows::kernelSystemDirectory(), against which dwm.exe's and fontdrvhost.exe's paths are checked (#4786).
        /// Nullable: neither's account is then worked out.
        std::optional<std::wstring> (*kernelSystemDirectory)() = nullptr;
        /// The machine's total physical memory in bytes, which picks the detail caches' TTLs
        /// (calculateDetailTTLsFromTotalRAMBytes()), read once at construction. Nullable: GlobalMemoryStatusEx is
        /// read. A test pins it, so its TTLs (and the heavy refreshes' stagger, #5180) are the same on every machine.
        std::uint64_t (*totalPhysicalMemory)() = nullptr;
    } system;

    struct Token
    {
        BOOL(WINAPI* openProcessToken)(HANDLE, DWORD, PHANDLE) = nullptr;
        BOOL(WINAPI* getTokenInformation)(HANDLE, TOKEN_INFORMATION_CLASS, LPVOID, DWORD, PDWORD) = nullptr;
        BOOL(WINAPI* lookupAccountSidW)(LPCWSTR, PSID, LPWSTR, LPDWORD, LPWSTR, LPDWORD, PSID_NAME_USE) = nullptr;
        /// A service's configured account, by name (#4786). Nullable: only the well-known ones are then named.
        Windows::AccountNameLookupFn lookupAccountNameW = nullptr;
    } token;

    struct Process
    {
        HANDLE(WINAPI* openProcess)(DWORD, BOOL, DWORD) = nullptr;
        /// GetProcessTimes: the open process's creation time, compared with the snapshot's start time so a process
        /// opened by a reused PID is not read as the row's (#4183). Nullable: no process is then confirmed, so none is read.
        BOOL(WINAPI* getProcessTimes)(HANDLE, LPFILETIME, LPFILETIME, LPFILETIME, LPFILETIME) = nullptr;
        DWORD(WINAPI* getPriorityClass)(HANDLE) = nullptr;
        BOOL(WINAPI* queryFullProcessImageNameW)(HANDLE, DWORD, LPWSTR, PDWORD) = nullptr;
        /// ntdll's NtQueryInformationProcess, its class passed as a ULONG. Nullable: status and
        /// command line are then not read.
        LONG(NTAPI* ntQueryInformationProcess)(HANDLE, ULONG, PVOID, ULONG, PULONG) = nullptr;
        /// GetProcessInformation: the power-throttling state behind Efficiency Mode (#2312).
        BOOL(WINAPI* getProcessInformation)(HANDLE, PROCESS_INFORMATION_CLASS, LPVOID, DWORD) = nullptr;
        DWORD(WINAPI* getGuiResources)(HANDLE, DWORD) = nullptr;
        BOOL(WINAPI* getProcessAffinityMask)(HANDLE, PDWORD_PTR, PDWORD_PTR) = nullptr;
        BOOL(WINAPI* getProcessGroupAffinity)(HANDLE, PUSHORT, PUSHORT) = nullptr;
        DWORD(WINAPI* getProcessId)(HANDLE) = nullptr;
        HANDLE(WINAPI* openThread)(DWORD, BOOL, DWORD) = nullptr;
        DWORD(WINAPI* getProcessIdOfThread)(HANDLE) = nullptr;
        BOOL(WINAPI* getThreadGroupAffinity)(HANDLE, PGROUP_AFFINITY) = nullptr;
        /// The machine a process runs as (Windows::processMachine(): ProcessMachineTypeInfo, else
        /// IsWow64Process2), read once per process for its architecture (#2394). Nullable: not read.
        std::uint16_t (*processMachine)(HANDLE) = nullptr;
        /// GetExitCodeProcess: whether the process a kept handle holds has exited (#5179). Nullable: a kept handle is
        /// then not checked, and its entry goes when the snapshot stops listing the process.
        BOOL(WINAPI* getExitCodeProcess)(HANDLE, LPDWORD) = nullptr;
        /// CloseHandle for the process handles the probe opens and keeps (#5179): kernel32's, or a test's counting one.
        Windows::InjectedHandleCloser::CloseHandleFn closeHandle = &::CloseHandle;
    } process;

    /// The app a process belongs to (#3457, WindowsAppIdentity.h), for Group: App. Each is nullable: that
    /// part of the app identity is then not read.
    struct App
    {
        /// The package a process runs in, read once per process with its first handle.
        Windows::PackageIdentity (*packageIdentity)(HANDLE) = nullptr;
        /// The AppUserModelIDs the processes asked about set on their top-level windows, from this sample's
        /// windows (System::topLevelWindows; no walk of its own, #3705): asked when an unpackaged process's
        /// heavy TTL has passed since it was last looked for.
        void (*windowAppIds)(std::span<const Windows::TopLevelWindow> windows,
                             std::span<const std::uint32_t> pids,
                             std::vector<Windows::WindowAppId>& found) = nullptr;
        /// The Start menu's name for an AppUserModelID, asked once per ID.
        std::string (*appDisplayName)(const std::string& appUserModelId) = nullptr;
    };
    App app{}; // NOLINT(readability-redundant-member-init) - keeps the tables that leave it out warning-free

    /// The EMI energy meter device calls behind per-process power (#2587), opened on the probe's
    /// one-shot opener thread. Nullable (nullopt): no energy meter is looked for, and power is not
    /// claimed, so a test's fake probe starts no thread and touches no device.
    std::optional<Windows::EnergyMeterFunctions> energyMeter = std::nullopt;

    /// The Service Control Manager calls that name the account of a service's process Windows won't let this one
    /// read (#4786). Nullable (nullopt): such a process then has no user name, as a fake probe's hasn't.
    std::optional<Windows::ServiceConfigFunctions> services = std::nullopt;

    /// The image signature check behind the Signature column (#3070): WinVerifyTrust, embedded and through
    /// the catalogs (Windows::systemSignatureFunctions()), run on the probe's ts-sig-check worker, paced by
    /// signatureWorker. Nullable (nullopt): no signature is checked, hasSignature stays false, and a test's
    /// fake probe starts no thread.
    std::optional<WindowsSignature::SignatureFunctions> signature = std::nullopt;
    // The initializer keeps the tables that leave it out free of -Wmissing-designated-field-initializers.
    WindowsSignature::WorkerOptions signatureWorker{}; // NOLINT(readability-redundant-member-init)

    /// Where each snapshot's Memory Compression entry is published for the system probe (#5181): the
    /// process-wide slot (Windows::sharedMemoryCompressionSlot()), or a test's. Nullable: nothing is published.
    std::shared_ptr<Windows::MemoryCompressionSlot> memoryCompression = nullptr;
};

/// A process's executable path and the publisher named in it, which can't change while the process
/// runs: read once per process, keyed by {pid, start time}, rather than on every heavy refresh (#2982).
/// Unread until a read succeeds, so a failed one (access denied, the process gone) is tried again.
struct ProcessImage
{
    std::string path;      // UTF-8, for the classification and the command line's fallback
    std::string publisher; // CompanyName from the executable's version info; may be empty once read
    bool read = false;
};

/// The reads WindowsProcessProbe makes for one process on its heavy detail cadence, each callable
/// alone so the heavy pass can be timed read by read (benchmarks, #2982). The probe makes these same
/// calls; each takes a handle opened with PROCESS_QUERY_LIMITED_INFORMATION and returns empty when
/// its read fails.
namespace WindowsProcessDetailReads
{
/// The account that owns the process: its token's user SID, named by LookupAccountSidW.
[[nodiscard]] std::string owner(const WindowsProcessProbeFunctions::Token& fns, HANDLE hProcess);
/// The same, as the probe reads it: a SID @p names named less than its TTL before @p now isn't
/// looked up again, and a lookup that succeeds is stored in it.
[[nodiscard]] std::string
owner(const WindowsProcessProbeFunctions::Token& fns, HANDLE hProcess, AccountNameCache& names, std::chrono::steady_clock::time_point now);
/// The executable's full path (QueryFullProcessImageNameW).
[[nodiscard]] std::wstring imagePath(const WindowsProcessProbeFunctions::Process& fns, HANDLE hProcess);
/// The command line, from the process's PEB (NtQueryInformationProcess).
[[nodiscard]] std::string commandLine(const WindowsProcessProbeFunctions::Process& fns, HANDLE hProcess);
/// The CompanyName from the executable's version info, cached by path for the life of the program.
[[nodiscard]] std::string publisher(const std::wstring& imagePath);
/// The image path and publisher as the probe reads them: @p cached is filled from imagePath() and
/// publisher() while it is unread, and returned as it is once a read has succeeded.
const ProcessImage& image(const WindowsProcessProbeFunctions::Process& fns, HANDLE hProcess, ProcessImage& cached);
/// "App", "Background Process" or "Windows Process" (hQuery may be null: the USER objects aren't counted).
[[nodiscard]] std::string_view
processType(const WindowsProcessProbeFunctions::Process& fns, HANDLE hQuery, DWORD pid, std::string_view imagePath);
/// The desktop's visible top-level windows, into @p windows (cleared first): one EnumWindows pass, every
/// sample (#3705), with each window's IsHungAppWindow and the process it shows as not responding (#3084), a ghost window (DWM's "(Not
/// Responding)" stand-in) followed back to the hung window it replaced. Its cost is the desktop's window count, not the process count. A
/// walk cut short (out of memory) leaves the list empty: nothing hung, no window IDs, for that sample.
void topLevelWindows(std::vector<Windows::TopLevelWindow>& windows);
/// The processes in @p windows shown as not responding, sorted and unique, into @p pids (cleared first).
void hungWindowProcesses(std::span<const Windows::TopLevelWindow> windows, std::vector<std::uint32_t>& pids);
} // namespace WindowsProcessDetailReads

/// Windows implementation of IProcessProbe.
/// Uses a single bulk NtQuerySystemInformation(SystemProcessInformation) snapshot per sample
/// (PIDs, names, CPU times, memory, I/O, handle/thread counts, thread states), plus TTL-cached
/// per-process details (owner, command line, classification, priority) refreshed through one handle
/// per process, opened and confirmed once and kept while the snapshot lists it (#5179). What can't change while a process runs (its
/// architecture, image path and publisher) is read once per {pid, start time}. The image's Authenticode signature (#3070) is checked on the
/// probe's own worker (WindowsSignatureWorker.h), never in a sample: a process is listed at once, its signature not checked yet until the
/// worker answers on a later sample. Per-process power (#2587) is the CPU packages' energy from the EMI energy meters
/// (WindowsEnergyMeter.h), read raw each sample by readPackageEnergy() and shared out by CPU time
/// in Domain, as Linux's RAPL counter is. The meters are enumerated and opened once, on the
/// ts-emi-open worker started at construction (SetupAPI can stall on a slow ACPI call, so never on
/// the thread that builds the probe); hasPowerUsage turns true once it finds a package channel, and
/// stays false where there is none.
class WindowsProcessProbe : public IProcessProbe
{
  public:
    WindowsProcessProbe();
    /// Make every Win32/NT call through @p functions rather than the system's (tests, #1718).
    explicit WindowsProcessProbe(const WindowsProcessProbeFunctions& functions);
    ~WindowsProcessProbe() override;

    /// The real calls: the Win32 APIs themselves, and ntdll's exports resolved once.
    [[nodiscard]] static WindowsProcessProbeFunctions systemFunctions();

    WindowsProcessProbe(const WindowsProcessProbe&) = delete;
    WindowsProcessProbe& operator=(const WindowsProcessProbe&) = delete;
    WindowsProcessProbe(WindowsProcessProbe&&) = delete;
    WindowsProcessProbe& operator=(WindowsProcessProbe&&) = delete;

    [[nodiscard]] std::vector<ProcessCounters> enumerate() override;
    [[nodiscard]] ProcessCapabilities capabilities() const override;
    [[nodiscard]] uint64_t totalCpuTime() const override;
    [[nodiscard]] long ticksPerSecond() const override;
    [[nodiscard]] uint64_t systemTotalMemory() const override;
    /// Keeps no per-connection traffic state between calls: a connection whose EStats read fails
    /// is reported unreadable and Domain keeps its baseline (#1256). It updates the set of
    /// connections whose EStats collection it already enabled (#1418, m_EStatsEnabled, under
    /// m_EStatsEnableMutex) and the one-time EStats verification (#1161, verifyEStats()), whose
    /// inconclusive-sample streak assumes one caller at a time: ProcessModel::refresh() is the only
    /// caller, under its sampling lock. Concurrent calls stay data-race-free (atomics and the
    /// mutex), but each would extend the streak.
    /// While the opt-in UDP collector (#1492) delivers, a complete reading also carries each
    /// process's UDP bytes as one synthetic connection (UdpTraffic::appendSamples(), #3869).
    [[nodiscard]] SocketTrafficReading readSocketTraffic() const override;

    /// The CPU packages' cumulative energy from the EMI meters (#2587), with the busy CPU ticks read
    /// alongside, or nullopt while no package channel is open (none found, or the opener still running).
    /// A read that fails (a meter gone) is a reading with no energy, so the interval reads as 0 W and
    /// the baseline restarts, as on Linux; it is logged once, not per sample.
    [[nodiscard]] std::optional<PackageEnergyReading> readPackageEnergy() const override;

    /// The opt-in UDP collector (#1492), which App starts and stops; may be null.
    void setUdpTrafficCollector(const std::shared_ptr<IUdpTrafficCollector>& collector) override;

    /// Test and benchmark seam (#4281): blocks until the probe's start-up workers, the app-name lookup (#3718)
    /// and the signature checker (#3070), have an empty queue and no lookup in progress, or @p timeout (shared
    /// by both) runs out. True when both were idle. A worker the probe doesn't have counts as idle, so it
    /// returns at once then. Only waits, never starts work: the app names are first asked for by the second
    /// enumerate() (#3714), so a caller that wants steady state enumerates twice first. Never call it from
    /// the UI thread; the app doesn't.
    [[nodiscard]] bool waitForStartupWorkersIdle(std::chrono::milliseconds timeout);

  private:
    /// The UDP collector, if one is set (#1492).
    [[nodiscard]] std::shared_ptr<IUdpTrafficCollector> udpCollector() const;

    WindowsProcessProbeFunctions m_Fns; // Every Win32/NT call below goes through these (#1718)
    bool m_IsElevated = false;          // Process token elevation, queried once at construction (constant for the process lifetime)
    std::uint16_t m_NativeMachine = 0;  // The machine Windows runs as (IMAGE_FILE_MACHINE_*), read once at construction (#2394)
    // The network flags can flip after construction when the first real sample proves EStats
    // unusable (#1161). readSocketTraffic()'s const EStats walk writes them and capabilities() may read
    // them from another thread, hence mutable atomics.
    mutable std::atomic<bool> m_HasNetworkCounters{false};
    mutable std::atomic<bool> m_NetworkCountersAccessDenied{
        false};                                        // True when EStats failed specifically due to access denied (privilege issue)
    mutable std::atomic<bool> m_EStatsVerified{false}; // A real sample has classified EStats (no more checks)
    std::chrono::milliseconds m_LightDetailTTL{1000};  // Default; tuned by total physical RAM in constructor
    std::chrono::milliseconds m_HeavyDetailTTL{5000};  // Default; tuned by total physical RAM in constructor
    Windows::UniqueModule m_IphlpModule;               // Non-null only when this class loaded iphlpapi.dll (freed on destruction)

    // Samples in a row whose established EStats reads were only NOT_FOUND / garbage (#1161)
    mutable std::atomic<std::size_t> m_EStatsInconclusiveSamples{0};

    // Connections whose EStats collection is already enabled, so each is enabled once rather than
    // every sample (#1418). readSocketTraffic() is const and documented safe to call concurrently,
    // so the tracker is mutable and guarded: one lock covers both table walks and the prune.
    mutable std::mutex m_EStatsEnableMutex;
    mutable EStatsEnableTracker m_EStatsEnabled; // Guarded by m_EStatsEnableMutex
    mutable std::vector<std::byte> m_TcpTable;   // Reused by each walk, as it grows to fit; guarded by m_EStatsEnableMutex

    // Resolved by detectNetworkCounters(). A null IPv6 pair skips IPv6 (#1100).
    WindowsProcessProbeFunctions::TcpEStats m_EStats;

    // The opt-in UDP collector (#1492): set from the App thread, read on the sampler's.
    mutable std::mutex m_UdpCollectorMutex;
    std::shared_ptr<IUdpTrafficCollector> m_UdpCollector; // Guarded by m_UdpCollectorMutex

    struct DetailCacheKey
    {
        std::uint32_t pid = 0;
        std::uint64_t startTimeTicks = 0;

        [[nodiscard]] bool operator==(const DetailCacheKey& other) const noexcept = default;
    };

    struct DetailCacheKeyHash
    {
        [[nodiscard]] std::size_t operator()(const DetailCacheKey& key) const noexcept
        {
            const std::size_t pidHash = std::hash<std::uint32_t>{}(key.pid);
            const std::size_t startHash = std::hash<std::uint64_t>{}(key.startTimeTicks);
            return pidHash ^ (startHash + 0x9e3779b9U + (pidHash << 6U) + (pidHash >> 2U));
        }
    };

    struct DetailCacheEntry
    {
        std::string name; // Cached UTF-8 conversion of the image name (immutable per process)
        std::string user;
        std::string userDomain;
        bool userInferred = false; // user was worked out (#4786), not read from the process
        // The token gave the owner's SID, kept in ownerSidKey (#5180): the SID is final, as a primary token's user can't
        // change, so the token isn't read again; later heavy refreshes name the SID through m_AccountNames. A failed read,
        // or an owner only worked out, leaves it false and the next heavy refresh reads the token.
        bool ownerRead = false;
        int ownerLooks = 0; // How often inferOwner() has looked for it
        std::chrono::steady_clock::time_point nextOwnerLook;
        std::string ownerSidKey; // AccountNameCache::keyOf() of the owner's SID, once ownerRead (#5180)
        std::string command;
        // When the command line is next read (#5180): at once for a process first seen, then
        // PROCESS_COMMAND_LINE_REFRESH_SECONDS after each read that succeeds. A failed one waits for the next heavy refresh.
        std::chrono::steady_clock::time_point nextCommandLineRead;
        std::string status;
        ProcessImage image; // Image path and publisher (#2982): read once, with the first heavy read that succeeds
        std::string processType;
        std::string architecture; // MachineMath::windowsArchitectureLabel() (#2394): read once, it never changes
        // The image's signature (#3070), once the worker has answered; it can't change while the process runs
        std::optional<SharedSignatureCheck> signature; // shared with the counters each sample hands out (#3244)
        bool architectureRead = false;                 // Whether architecture above was read (with the first handle opened)
        bool signatureRequested = false;               // Whether the worker was asked to check the image (#3070)
        bool openRefused = false;                      // The last open was refused, so its image path is unknown (#5169)
        bool pathUnread = false;                       // The last heavy read opened it but Windows wouldn't name its image (#5169)
        std::optional<std::int32_t> gdiObjectCount;    // GetGuiResources (light TTL, #1156)
        std::optional<IoPriority> ioPriority;          // The I/O priority hint (light TTL, #3563)
        // SignatureWorker::keyFor() of the image and process, made when the check is asked for and passed to every
        // find() until the answer is in, then freed (#4276): no sample makes it again.
        std::string signatureKey;
        // The app it belongs to (#3457): the package read once, with the first handle; an unpackaged process's
        // window AppUserModelID looked for until one is found, backing off after each look that finds none (#5180,
        // lookForWindowAppIds()).
        std::string packageFamily;
        std::string appUserModelId;
        std::string appName;
        bool packageRead = false;                                  // Whether the package was read
        bool appNameRead = false;                                  // Whether appUserModelId was named (an empty name is asked again)
        int windowAppIdMisses = 0;                                 // Looks in a row that found no ID since the last new window (#5180)
        std::chrono::steady_clock::time_point nextWindowAppIdLook; // When its windows are next looked at
        // The most windows the lookup reads (visible, unowned, answering) it has shown since its back-off last started
        // over (#5180): only more than that starts it over again, so a popup that comes and goes doesn't.
        std::size_t idWindowsHighWater = 0;

        /// Take @p id as the process's AppUserModelID; a different one than before drops the name read for the
        /// old one, so the name follows the ID (updateAppIdentity() reads it again).
        void setAppUserModelId(std::string id)
        {
            if (id != appUserModelId)
            {
                appUserModelId = std::move(id);
                appName.clear();
                appNameRead = false;
            }
        }
        // Slow-changing fields cached with light/heavy TTL to avoid redundant Win32 calls.
        CpuAffinity cpuAffinity;       // readCpuAffinity() (heavy TTL)
        std::int32_t nice = 0;         // GetPriorityClass → nice value (heavy TTL, or when the base priority changes)
        std::int32_t basePriority = 0; // Snapshot base priority last seen; a change re-reads the class (#1156)
        // GetPriorityClass, beside nice: Realtime and High share a nice bucket (#1280)
        PriorityClass priorityClass = PriorityClass::None;
        std::chrono::steady_clock::time_point nextLightRefresh;
        std::chrono::steady_clock::time_point nextHeavyRefresh;
        std::uint64_t generation = 0;
        // The process's handle (#5179): opened with PROCESS_QUERY_LIMITED_INFORMATION and confirmed by its start time
        // (#4183) once, then kept for every later light and heavy read while the snapshot lists the process. Closed
        // when the entry is erased (the process left the snapshot) or the probe is destroyed. Swapped once for a
        // PROCESS_QUERY_INFORMATION handle where the limited one can't answer GetGuiResources.
        Windows::InjectableHandle handle;
        bool handleIsFuller = false;    // handle was opened with PROCESS_QUERY_INFORMATION, for GetGuiResources (#5179)
        bool limitedRefusesGdi = false; // GetGuiResources refused the PROCESS_QUERY_LIMITED_INFORMATION handle (#5179)
        bool exited = false;            // The kept handle saw the process exit: nothing more is read of it (#5179)
        bool heavyPhased = false;       // Its second heavy refresh was put at its place in the TTL (heavyRefreshPhase(), #5180)
        // When a refused PROCESS_QUERY_INFORMATION open (for GetGuiResources) may be tried again (#5179)
        std::chrono::steady_clock::time_point nextFullerOpen;
    };

    /// Fill @p counters' signature from @p cache, asking the signature worker for it while it isn't in yet
    /// (#3070): once the image path is read, the first call requests the check, later ones take the answer
    /// when the worker has it. No-op without a worker, or before the path is known; a process whose open or path
    /// Windows refused is Unknown, with SIGNATURE_PATH_REFUSED_NOTE (#5169), never left "not checked yet".
    void updateSignature(DetailCacheEntry& cache, ProcessCounters& counters);

    /// Fill @p counters' app from @p cache (#3457), reading the package with @p hProcess the first time one
    /// is open, and the app's name while it is unread and this sample's name lookups last.
    void updateAppIdentity(DetailCacheEntry& cache, ProcessCounters& counters, HANDLE hProcess);

    /// One window walk for the processes seen last sample that are unpackaged, have no AppUserModelID yet,
    /// and are due to be looked for (#3457); found IDs go into their cache entries. No walk when none is due. One that
    /// finds none waits a heavy TTL, then WINDOW_APP_ID_SECOND_RETRY_SECONDS, then WINDOW_APP_ID_LATER_RETRY_SECONDS each
    /// time, until the process shows more of the windows the lookup reads (visible, unowned, answering) than it has since its
    /// back-off last started over, which makes it due again (#5180).
    void lookForWindowAppIds(std::chrono::steady_clock::time_point now);

    /// Refresh TTL-cached details for a single process (opens a handle only when a TTL expired, or
    /// the base priority changed: planDetailRefresh()).
    /// @param imageName Wide image name from the system snapshot (may be empty for pseudo-processes)
    /// @param basePriority The process's base priority from the system snapshot
    /// @param threadRecords The process's SYSTEM_THREAD_INFORMATION array from the snapshot (empty
    ///                      if it overran the entry); read only for a multi-group affinity.
    [[nodiscard]] bool getProcessDetails(uint32_t pid,
                                         ProcessCounters& counters,
                                         std::wstring_view imageName,
                                         std::int32_t basePriority,
                                         std::span<const std::byte> threadRecords);

    /// Works out the account of @p entry's process when it couldn't be read (#4786, WindowsInferredOwner.h), and keeps
    /// it in the detail cache. One it can't name is looked at in its first samples, as a service may be listed a moment
    /// after its process starts, then every OPEN_REFUSED_RETRY_SECONDS. @p snapshot is the list @p entry is in.
    void inferOwner(const Windows::ProcessSnapshotEntry& entry, std::span<const std::byte> snapshot, ProcessCounters& counters);
    /// The account the SID whose AccountNameCache::keyOf() is @p sidKey names, through m_AccountNames (#5180): the cached
    /// name while it is fresh, else accountOfSid()'s lookup; nullopt without one.
    [[nodiscard]] std::optional<AccountName> accountOfSidKey(const std::string& sidKey, std::chrono::steady_clock::time_point now);
    /// The account @p sid names, through m_AccountNames; nullopt without one.
    [[nodiscard]] std::optional<AccountName> accountOfSid(const std::vector<std::byte>& sid, std::chrono::steady_clock::time_point now);
    /// The SID of the account called @p name, through m_AccountSids; nullopt when it can't be found.
    [[nodiscard]] std::optional<std::vector<std::byte>> sidOfAccount(const std::wstring& name, std::chrono::steady_clock::time_point now);

    /// The process's CPU affinity, numbered as the per-core CPU figures are (#1247). One processor
    /// group: GetProcessAffinityMask, as ever. Several: GetProcessGroupAffinity's groups with
    /// their masks (groupMasksFromProcess(); the threads' GetThreadGroupAffinity only when that
    /// can't tell), mapped by cpuAffinityFromGroupMasks(). Empty if it can't be read, including
    /// when the processor topology couldn't be (affinityTopology()). Refreshes the groups' active
    /// masks when a heavy TTL has passed since the last read.
    [[nodiscard]] CpuAffinity readCpuAffinity(HANDLE hProcess, std::span<const std::byte> threadRecords);

    /// Read total system CPU time
    [[nodiscard]] static uint64_t readTotalCpuTime();
    /// The system-wide CPU time spent running processes (kernel less idle, plus user), in FILETIME
    /// ticks: the energy attribution's share denominator (#2587). nullopt if GetSystemTimes failed.
    [[nodiscard]] static std::optional<std::uint64_t> readBusyCpuTicks();
    // The highest total totalCpuTime() has returned, so it never steps backwards (#1303).
    mutable std::atomic<std::uint64_t> m_HighestTotalCpuTime{0};

    /// Calculate detail cache TTLs based on total physical RAM
    static void calculateDetailTTLsFromTotalRAM(std::chrono::milliseconds& lightTTL, std::chrono::milliseconds& heavyTTL) noexcept;

    /// Detect ETW/EStats availability for per-process network counters
    [[nodiscard]] bool detectNetworkCounters();

    /// Walk one address family's TCP table, appending each ESTABLISHED connection's EStats read to
    /// reads and tallying the Set/Get results into counts (debug line and #1161 detection).
    /// Returns false if the table could not be read this time: the walk is then incomplete
    /// (#1256). A family whose EStats functions are unavailable is not walked and returns true, as does
    /// one this machine doesn't run (#4377).
    /// @param enabled The enable tracker (#1418), passed in so the caller's m_EStatsEnableMutex
    ///                lock visibly covers every use of it.
    /// @param table The buffer the table is copied into (m_TcpTable), passed in for the same reason.
    [[nodiscard]] bool collectTcp4Reads(EStatsEnableTracker& enabled,
                                        std::vector<std::byte>& table,
                                        std::vector<EStatsConnectionRead>& reads,
                                        EStatsSampleCounts& counts) const;
    [[nodiscard]] bool collectTcp6Reads(EStatsEnableTracker& enabled,
                                        std::vector<std::byte>& table,
                                        std::vector<EStatsConnectionRead>& reads,
                                        EStatsSampleCounts& counts) const;

    /// Log the periodic EStats debug line and, until a real sample has, decide whether EStats
    /// works (#1161). Returns false if this sample proved it unusable (network counters now off).
    [[nodiscard]] bool verifyEStats(const EStatsSampleCounts& counts) const;

    std::unordered_map<DetailCacheKey, DetailCacheEntry, DetailCacheKeyHash> m_DetailCache;
    std::uint64_t m_DetailCacheGeneration = 0;
    std::size_t m_LastEnumeratedProcessCount = 256;
    // Every processor group (#1247): maximum sizes read at construction, active masks re-read by
    // readCpuAffinity() each heavy TTL. More than one switches it to the group-aware reads; empty if
    // discovery failed (affinity then unreadable).
    std::vector<ProcessorGroupLayout> m_ProcessorGroups;
    bool m_ActiveMasksRead = false; // The last readActiveProcessorMasks() succeeded
    std::chrono::steady_clock::time_point m_NextActiveMasksRead;
    bool m_ThreadsMaySpanGroups = true;             // threadsMaySpanGroups() for this Windows build
    std::vector<std::byte> m_SnapshotBuffer;        // Reused buffer for NtQuerySystemInformation snapshots
    std::vector<Windows::TopLevelWindow> m_Windows; // This sample's visible top-level windows (#3705); reused
    std::vector<std::uint32_t> m_HungWindowPids;    // This sample's processes with a hung window (#3084), sorted; reused
    AccountNameCache m_AccountNames;                // Owners' account names by SID, for the heavy reads (#2982)
    // The accounts of the processes that host services (#4786); empty without the calls.
    std::optional<Windows::ServiceHostAccounts> m_ServiceAccounts;
    std::optional<std::wstring> m_KernelSystemDirectory; // nullopt when it can't be read
    bool m_KernelSystemDirectoryRead = false;            // Read once, when inferOwner() first needs it, whether or not it could be
    /// The services' configured accounts already looked up. One that wasn't found isn't looked up again for
    /// OPEN_REFUSED_RETRY_SECONDS, however many processes have it: an unreachable domain controller takes seconds.
    struct AccountSid
    {
        std::optional<std::vector<std::byte>> sid; ///< nullopt: not found
        std::chrono::steady_clock::time_point retry;
    };
    std::unordered_map<std::wstring, AccountSid> m_AccountSids;
    // The Start menu's names by AppUserModelID (#3457), looked up on a worker of their own (#3718); null without
    // the call. m_AskAppNames is false on the first sample, which asks for none (#3714).
    std::unique_ptr<Domain::KeyedLookup<std::string>> m_AppNameLookup;
    bool m_AskAppNames = false;
    std::vector<std::uint32_t> m_WindowAppIdPids;     // lookForWindowAppIds()' processes; reused
    std::vector<Windows::WindowAppId> m_WindowAppIds; // and what their windows set; reused
    std::vector<std::uint32_t> m_WindowPids;          // The processes of this sample's windows, sorted (#5180); reused

    // The EMI package energy meters (#2587). The opener thread stores the opened meter under the
    // mutex and then raises m_HasPackageEnergy; readPackageEnergy() (const, on the sampler thread)
    // reads under the same mutex, so both are mutable. capabilities() reads only the atomic.
    mutable std::mutex m_EnergyMeterMutex;
    mutable Windows::EnergyMeter m_EnergyMeter;           // Guarded by m_EnergyMeterMutex
    mutable std::vector<std::uint64_t> m_PackageEnergyUj; // Guarded by m_EnergyMeterMutex; reused scratch
    mutable std::atomic<bool> m_HasPackageEnergy{false};
    mutable std::atomic<bool> m_PackageEnergyReadFailed{false}; // A failed measurement read was logged
    // The image signature worker (#3070): null without SignatureFunctions. Its own thread checks; this
    // probe's sampling thread only queues and takes answers. Stopped and joined before the members above.
    std::unique_ptr<WindowsSignature::SignatureWorker> m_Signatures;
    // The worker's calls, for its publisher read (SignatureFunctions::readPublisher, through the same binding,
    // WindowsSignature::readImagePublisher()), made on the sample instead once the worker has ended (#3862, #4021).
    WindowsSignature::SignatureFunctions m_SignatureFunctions{};
    std::jthread m_EnergyMeterOpener; // Last: joined first, while the meter and the mutex are alive
};

} // namespace Platform
