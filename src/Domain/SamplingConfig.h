#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <type_traits>

namespace Domain::Sampling
{

// =============================================================================
// SAMPLING / CACHING CONSTANTS (SUMMARY)
// =============================================================================
//
// This header centralizes sampling guardrails used across Domain and UI:
//   1) User-configurable refresh interval (ms)
//   2) Platform-level optimization cache TTLs
//   3) Instance-enumeration intervals/TTLs (e.g., GPU, socket stats)
//
// Detailed rationale and architecture notes live in the docs
// (see tasksmack.md and related sampling documentation).
// The comments below are intentionally brief to keep this header lightweight.
//
// =============================================================================
//
// IMPORTANT (#2731, AGENTS.md): every metric is sampled on a worker of its own (a BackgroundSampler or a
// Domain::Worker) at the refresh interval the user chose in Settings, and nothing rescales it. The UI
// thread only reads the published snapshots and draws: it never calls a probe (#4434).
//
// =============================================================================

// -----------------------------------------------------------------------------
// User-Configurable Refresh Interval
// -----------------------------------------------------------------------------
// Controls how often panels refresh their data. This is the primary user-facing
// setting that affects data freshness vs. CPU usage tradeoff.

inline constexpr int REFRESH_INTERVAL_DEFAULT_MS = 1000;
inline constexpr int REFRESH_INTERVAL_MIN_MS = 100;
inline constexpr int REFRESH_INTERVAL_MAX_MS = 5000;

/// The shortest interval, in seconds, a delta is turned into a rate over: half the fastest refresh interval, so a
/// near-zero denominator can't make a startup spike (an immediate first background poll, say). The one copy (#4783,
/// #4408). ProcessModel and SystemModel treat every shorter interval as "no previous data". StorageModel suppresses
/// only its seed transition, the sampler's first pass straight after the synchronous seed read, and rates any later
/// interval: BackgroundSampler holds a forced refresh until REFRESH_INTERVAL_MIN_MS after a pass starts, so a later
/// one is never shorter in the app.
inline constexpr double MIN_ELAPSED_FOR_RATES_SECONDS = static_cast<double>(REFRESH_INTERVAL_MIN_MS) / 2000.0;

// -----------------------------------------------------------------------------
// History Window Configuration
// -----------------------------------------------------------------------------
// Controls how much timeline data is retained and shown in plots.

inline constexpr int HISTORY_SECONDS_DEFAULT = 300; // 5 minutes
inline constexpr int HISTORY_SECONDS_MIN = 10;
inline constexpr int HISTORY_SECONDS_MAX = 1800; // 30 minutes

// -----------------------------------------------------------------------------
// Platform-Level Optimization Caches (Fixed TTL)
// -----------------------------------------------------------------------------
// These are internal optimization caches, not user-configurable.
// They prevent redundant expensive operations within/between refresh cycles.

// Cache TTL for network interface link speed (seconds)
// Link speed rarely changes (only on cable replug or driver reload), so we
// cache it for 60 seconds to avoid repeated sysfs reads.
inline constexpr int64_t LINK_SPEED_CACHE_TTL_SECONDS = 60;

// How long WindowsSystemProbe trusts what it last learned about a down network interface's adapter
// device (seconds) (#1284, #2731): the registry's device instance id when the read came back empty,
// and whether the device is still in the system (CM_Locate_DevNodeW, a PnP call). The presence is
// dropped sooner when the interface list's set or an interface's status changes; this is the
// backstop, so a device that comes or goes with no table change is still noticed. Hyper-V and WSL add
// several down vEthernet rows, so without the cache that was several PnP calls per pass.
inline constexpr int NETWORK_ADAPTER_DEVICE_CACHE_TTL_SECONDS = 30;

// How often the battery's static facts -- design and full-charge capacity, cycle count, chemistry,
// manufacturer and model -- are read again from the battery device (seconds) (#1523). They barely
// change. The read (a SetupAPI enumeration and the battery IOCTLs) can stall on a slow ACPI call, so
// WindowsPowerProbe runs it on a one-shot worker (ts-battery-read, #2731), never in the sampling pass,
// which reads only the live state each pass: GetSystemPowerStatus, and IOCTL_BATTERY_QUERY_STATUS on
// the battery devices the last re-read left open and tagged (#4030).
inline constexpr int BATTERY_INFO_REFRESH_SECONDS = 300;

// The same while a battery is missing from that read: one taken out or swapped since, or one that was there but
// didn't answer (#4054). One put into an empty bay later waits for the read above, unless the power source changes.
inline constexpr int BATTERY_INFO_RETRY_SECONDS = 10;

// How long WindowsProcessProbe reuses the account name LookupAccountSidW gave for a SID (seconds)
// (#2982). The probe asks the LSA to name each process's token user SID on every heavy detail pass (the
// token itself is read once a process, #5180); that call was most of the pass, though a machine's processes are owned by a handful of
// accounts whose names barely change. A failed lookup is never kept, and a renamed account shows its
// new name within this long.
inline constexpr int ACCOUNT_NAME_CACHE_TTL_SECONDS = 300;

// How long WindowsProcessProbe waits before it asks OpenProcess again for a process that refused it
// (seconds) (#3704). Without elevation about half a desktop's processes refuse (other users', services,
// protected ones), and a process's protection and security descriptor are fixed when it starts, so
// asking every light TTL only repeated the refusal, about 0.1 ms a sample. The retry covers a refusal
// for a passing reason; a reused PID is a new process, asked at once. TaskSmack's own token doesn't
// change while it runs: running elevated is a new TaskSmack, with a new probe that asks everything anew.
inline constexpr int OPEN_REFUSED_RETRY_SECONDS = 30;

// How long WindowsProcessProbe keeps the running services' list and their accounts, by which it names the owner of
// a process it can't open (seconds) (#4786, #5228). Each list and each account read is a call to the Service Control
// Manager, and a busy unelevated machine has a process that needs one in most samples. A process started after the
// list was read has it read again at once, at most once a sample, so a service started since is found; a service
// whose account was changed shows it within this long.
inline constexpr int SERVICE_LIST_REFRESH_SECONDS = 60;

// How often, and when, Domain::KeyedLookup asks again for a key whose lookup threw or answered empty (#3794):
// KEYED_LOOKUP_FIRST_RETRY_SECONDS after the first answer, then KEYED_LOOKUP_LATER_RETRY_SECONDS after each
// retry's, KEYED_LOOKUP_EMPTY_RETRIES times in all; then the answer is kept for the session. The shell's Apps
// folder may not be ready when TaskSmack starts at sign-in, so an app's Start-menu name can be missing at
// first, and a retry finds it. But an empty name is the usual answer (most processes have no Start-menu
// entry), so the retries are bounded: hundreds of keys asked forever would be a steady stream of shell calls.
inline constexpr int KEYED_LOOKUP_EMPTY_RETRIES = 2;
inline constexpr int KEYED_LOOKUP_FIRST_RETRY_SECONDS = 30;
inline constexpr int KEYED_LOOKUP_LATER_RETRY_SECONDS = 300;

// How often WindowsProcessProbe reads a process's command line again after its first read (seconds) (#5180,
// the maintainer's decision of 2026-12-15). It is read when the process is first seen, then this often rather
// than on every heavy detail refresh (4-15 s): a process can rewrite its PEB's command line, but few do, and the
// read copies it out of the process's memory. A read that fails is tried again on the next heavy refresh.
inline constexpr int PROCESS_COMMAND_LINE_REFRESH_SECONDS = 60;

// How WindowsProcessProbe backs off looking at an unpackaged process's windows for an AppUserModelID (#5180, the
// maintainer's decision of 2026-12-15): one heavy detail TTL after the first look that finds none, then
// WINDOW_APP_ID_SECOND_RETRY_SECONDS, then every WINDOW_APP_ID_LATER_RETRY_SECONDS. Most processes never set one,
// and each look asks every one of their windows. A new visible top-level window starts the steps over, since a
// window that sets one is usually new. The steps are KeyedLookup's (above), which waits the same way on the shell.
inline constexpr int WINDOW_APP_ID_SECOND_RETRY_SECONDS = KEYED_LOOKUP_FIRST_RETRY_SECONDS;
inline constexpr int WINDOW_APP_ID_LATER_RETRY_SECONDS = KEYED_LOOKUP_LATER_RETRY_SECONDS;

// The pause WindowsProcessProbe's signature worker (ts-sig-check, #3070) takes after checking each
// process image's Authenticode signature (milliseconds). A check costs about 5-35 ms a file (a 100 MB
// unsigned one, hashed whole for the catalog lookup, about 300 ms), and the first sample asks for every
// distinct image at once: the pause keeps that burst a gentle background trickle. Never a sample's cost.
inline constexpr int SIGNATURE_CHECK_PAUSE_MS = 25;

// How many distinct image files (by path, file ID, change time and size; #3292) the signature worker keeps answers
// for, and how many paths it tracks (#3070): far more than a machine runs at once, so a long session's
// churn of short-lived executables can't grow either without end.
inline constexpr int SIGNATURE_CACHE_MAX_FILES = 4096;

// A system-probe sub-read -- the CPU times, memory, the PDH clock counter, the interface table -- that
// takes this long or longer is logged by name at debug level (#2731), so an overrun names "pdh-freq"
// or "ifTable" rather than "system". The fastest Settings interval: a sub-read that long overruns it
// on its own.
inline constexpr int SYSTEM_PROBE_SLOW_SUB_READ_MS = REFRESH_INTERVAL_MIN_MS;

// How often each BackgroundSampler logs its timing summary (passes, p50/p95/max per samplable, named
// by its thread) at debug level while it runs (#3153); it logs one more when it stops. Five minutes
// keeps a long run's log readable: a handful of lines per sampler per half hour.
inline constexpr int SAMPLER_TIMING_SUMMARY_PERIOD_MS = 5 * 60 * 1000;

// Cache TTL for inode-to-PID mapping (milliseconds) - Linux only
// buildInodeToPidMap() scans /proc/[pid]/fd/* for all processes to resolve socket
// inodes to owning PIDs. At 1Hz sampling this scan adds measurable latency on busy
// systems. A 3-second TTL cuts rebuilds to ~once every 3 calls; short-lived staleness
// is acceptable for network attribution since the mapping drifts slowly.
inline constexpr int INODE_PID_CACHE_TTL_MS = 3000;

// Earliest rebuild of the inode-to-PID map (milliseconds) - Linux only
// A socket that shows up with no owner after the map was built may have been opened since; the
// probe then rebuilds the map ahead of its TTL so the new connection is attributed in the reading
// it first appears in (#1259), but no more often than this, so a burst of short-lived connections
// (or other users' connections, which never resolve) can't turn the /proc scan into a per-refresh one.
inline constexpr int INODE_PID_CACHE_EARLY_REBUILD_MS = 1000;

// How long a connection seen with no owner holds its growth for the owner it gets (milliseconds)
// SocketTrafficAccumulator credits the bytes an unattributed connection moves to the process it is
// attributed to later (#1259). An attributable connection gets its owner at the next map rebuild:
// within one map TTL plus one refresh of its first sighting. One still unattributed after that
// belongs to a process we can't read; it stops holding, so if it is ever attributed it can't land
// hours of traffic in one interval.
inline constexpr int UNATTRIBUTED_SOCKET_HOLD_MS = INODE_PID_CACHE_TTL_MS + REFRESH_INTERVAL_MAX_MS;

// Longest a process's cached command line is reused (milliseconds) - Linux only
// A command line is set at exec, so LinuxProcessProbe reads /proc/[pid]/cmdline once per process
// (pid + start time, and the comm exec sets) instead of every sample (#1425). A process may still
// rewrite its argv (a process title: postgres, sshd, browsers), so each entry is re-read after at
// most this long -- the same staleness bound as network attribution's inode map. Entries expire
// spread over the second half of it, so the processes cached on one sample aren't all re-read on
// the same later one.
inline constexpr int PROCESS_CMDLINE_CACHE_TTL_MS = 3000;

// How often Process Details re-reads the selected process's environment (milliseconds) (#179)
// Read on demand, never in the per-sample enumeration: only for the selected process, only while its
// Environment section is open, once when it opens or the selection changes and then at this cadence.
// An environment rarely changes after exec, so a slow re-read is enough to notice one that does.
inline constexpr int PROCESS_ENVIRONMENT_REFRESH_MS = 3000;

// How often Process Details re-reads the selected process's TCP/UDP connections (milliseconds) (#799)
// Read on demand, never in the per-sample enumeration: only for the selected process, only while its
// Connections section is open, once when it opens or the selection changes and then at this cadence.
// Each read walks the process's fd links and dumps the system's socket tables, so it is kept slower
// than the sample rate; connections come and go faster than an environment, so faster than that.
inline constexpr int PROCESS_CONNECTIONS_REFRESH_MS = 2000;

// Process Details' I/O priority control (#803) reads the shown process's I/O priority on a worker while
// the control is drawn, once when it shows, after the selection changes or an apply, and then at this
// cadence, so a change made outside TaskSmack (ionice) shows up. Off the UI thread: on Linux each read
// is a pidfd open, a /proc read and ioprio_get (#2734).
inline constexpr int PROCESS_IO_PRIORITY_REFRESH_MS = 2000;

// How often Process Details re-reads the selected process's loaded modules (milliseconds) (#802)
// Read on demand, never in the per-sample enumeration: only for the selected process, only while its
// Modules section is open, once when it opens or the selection changes and then at this cadence. A
// process loads and unloads modules rarely after startup, so a slow re-read is enough to notice one.
inline constexpr int PROCESS_MODULES_REFRESH_MS = 3000;

// How often Process Details re-reads the selected process's memory map (milliseconds) (#3089)
// On demand, like the modules: only for the selected process, only while its Memory map section is open.
// A read walks the whole address space (VirtualQueryEx region by region on Windows; smaps, which walks the
// page tables, on Linux), so it is slower than the other sections' and its re-read slower to match.
inline constexpr int PROCESS_MEMORY_MAP_REFRESH_MS = 5000;

// How often Process Details re-reads the selected process's security context (milliseconds) (#1526)
// On demand, like the modules: only for the selected process, only while its Security section is open.
// Credentials change rarely (setuid(), a capability drop), so a slow re-read is enough to notice one.
inline constexpr int PROCESS_SECURITY_REFRESH_MS = 3000;

// How old Process Details lets the shared crash history get before it reads it again (milliseconds)
// (#1675). Read on demand, never per frame or per selection change: only while the Overview's Recent
// crashes line is drawn, once when it is first shown and then when the newest read (Process Details' own
// or the System tab's) is this old. Each read queries the Application event log (Windows) or lists the
// core dumps and their journal entries (Linux), and crashes are rare, so a minute is enough.
inline constexpr int PROCESS_CRASH_HISTORY_REFRESH_MS = 60000;

// How often the sensors were read before they followed the Settings interval (milliseconds) (#1522, #2737):
// now only the pause a sensor history's line breaks at is derived from it (SENSOR_HISTORY_GAP_MIN_SECONDS).
inline constexpr int SYSTEM_INFO_SENSOR_REFRESH_MS = 2000;

// How often the Services tab re-reads the service list (milliseconds) (#800). Sampled only while the
// tab is shown; a service changes state far less often than a process's counters do.
inline constexpr int SERVICES_REFRESH_MS = 2000;

// How old a service list may be and still say which services each process hosts (#1880): three
// refreshes. The list is re-read at SERVICES_REFRESH_MS while the Services tab, the Processes table's
// Services column or Process Details' Services section needs it; once none does, it stops being read,
// and an older list is not passed off as current in the column.
inline constexpr int SERVICES_DATA_MAX_AGE_MS = 3 * SERVICES_REFRESH_MS;

// How often the Startup tab re-reads the startup entries (milliseconds) (#801). Sampled only while the
// tab is shown; entries change only when something installs, removes or toggles one, so this is slow.
// Within the BackgroundSampler's interval range, which clamps anything longer.
inline constexpr int STARTUP_REFRESH_MS = 5000;
static_assert(STARTUP_REFRESH_MS <= REFRESH_INTERVAL_MAX_MS);

// How often the Startup tab re-reads the last sign-in's startup measurement, for its Startup impact
// column (seconds) (#3073) - fixed, not configurable. Read with the first sample after the tab first
// shows, then on the Startup sampler at most this often. The figures change once per sign-in, but
// Windows writes a sign-in's file some minutes after it, so a TaskSmack started at sign-in picks it up
// within this long. Each read parses up to five files of a few hundred KB.
inline constexpr int STARTUP_IMPACT_REFRESH_SECONDS = 600;

// How often the Linux Startup tab re-reads the user's crontab (#3425), at most. Reading it runs `crontab -l` (only the
// setgid crontab program can read the spool), so it isn't done on every Startup sample; a crontab changes only when
// its owner edits it. The system tables are files: /etc/crontab and the files /etc/cron.d holds are listed and read
// with each sample, on the sampler thread, so a table added or removed shows at the next one.
inline constexpr int STARTUP_CRON_REFRESH_SECONDS = 60;

// How often the Windows Startup tab walks Task Scheduler's folders for the tasks that start at sign-in or boot
// (#3424), at most. A walk reads every task's definition through the Task Scheduler API, a few hundred
// milliseconds, so it isn't done on every Startup sample; the cached tasks' programs are still resolved with
// each one. A task TaskSmack switches on or off is read again at the next sample, without waiting for this.
inline constexpr int STARTUP_SCHEDULED_TASKS_REFRESH_SECONDS = 60;

// The opt-in update check (#3093) - fixed, not configurable. With "Check for updates daily" on,
// TaskSmack asks GitHub's releases API for the latest release at most once per this many hours,
// measured on the wall clock from the last check, which config.toml keeps across restarts. A failed
// check counts as a check. Settings' "Check now" is the only way to ask sooner.
inline constexpr int UPDATE_CHECK_INTERVAL_HOURS = 24;

// How long that request may take (milliseconds): each of its steps (name lookup, connect, send,
// receive) gets at most this long. A check that runs out of time is a failed check, logged at debug.
inline constexpr int UPDATE_CHECK_TIMEOUT_MS = 10000;

// -----------------------------------------------------------------------------
// Instance Enumeration Caches (fixed unless an entry names its config.toml key, #4434)
// -----------------------------------------------------------------------------
// These control how often we discover NEW entities. They are separate from the
// main refresh interval because discovery operations are often more expensive
// than updating known entities.

// GPU re-enumeration interval (seconds) - fixed, not configurable
// How often GPUModel asks its probe for a full rescan of the GPU set (IGPUProbe::rescanGPUs with
// GPURescan::Full): a hot-plugged eGPU, a GPU removed or lost after a driver reset (#1116). The
// Linux probes check sysfs, which never wakes a sleeping GPU, and only re-initialise a vendor
// library when something changed, so this costs a directory scan per interval.
inline constexpr int GPU_RESCAN_INTERVAL_SECONDS = 10;

// zram device re-enumeration interval (seconds) - fixed, not configurable (#3087)
// How often the Linux system probe lists /sys/block for zram devices (zramctl or a swap service adding
// or removing one). Each sample reads the known devices' mm_stat; only the listing waits for this.
inline constexpr int ZRAM_RESCAN_INTERVAL_SECONDS = 10;

// Whole disk re-enumeration interval (seconds) - fixed, not configurable (#4697)
// How often the Linux disk probe lists /sys/block again (each device's size and slaves/: whole devices, media, stacking,
// #4391, #4628) with no change in /proc/diskstats' device names; a name added or gone lists it in that sample. Each
// sample reads /proc/diskstats; only the listing waits for this (a card put in an empty reader shows within it).
inline constexpr int DISK_DEVICE_RESCAN_INTERVAL_SECONDS = 10;

// NUMA node re-enumeration interval (seconds) - fixed, not configurable (#3088)
// How often the Linux system probe lists /sys/devices/system/node and re-reads each node's cpulist: the
// layout only changes on CPU or memory hotplug. Each sample reads the known nodes' meminfo; only the
// listing and the CPU lists wait for this.
inline constexpr int NUMA_RESCAN_INTERVAL_SECONDS = 10;

// Sensor link re-read interval (seconds) - fixed, not configurable (#4876)
// How often the Linux sensor read re-reads what ties each sensor to its component: the disks under each hwmon chip,
// each chip's PCI function, and each processor's package and core (/sys/devices/system/cpu/cpu*/topology). They
// change only on hotplug; a new hwmon chip re-reads them in that sample. Each sample reads the sensors' values.
// On Windows, how often that read looks for the disks again (#4893).
inline constexpr int SENSOR_LINKS_RESCAN_INTERVAL_SECONDS = 10;

// Network interface re-enumeration interval (seconds) - fixed, not configurable (#3713)
// How often the Windows system probe lists the network interfaces (GetIfTable2Ex, without their
// counters), so an added one -- a dock's adapter, a VPN's tunnel -- is found. Each sample reads the
// listed counted interfaces' counters (GetIfEntry2); one gone, or one whose status changed, lists them
// again in that sample. The counters on every row cost a context switch per NDIS filter row (#3713).
inline constexpr int NETWORK_INTERFACE_RESCAN_INTERVAL_SECONDS = 10;

// Memory Compression process search interval (seconds) - fixed, not configurable (#3483)
// While the Windows system probe knows no "Memory Compression" process (compression is off, or the last
// search failed), how often it looks for one in a whole SystemProcessInformation snapshot, so compression
// turned on is noticed. Once found, each sample reads its working set from its session's process list
// alone; only the search, the costly whole snapshot, waits for this.
inline constexpr int MEMORY_COMPRESSION_SEARCH_INTERVAL_SECONDS = 10;

// How old the process sampler's Memory Compression reading may be, in the system sampler's own intervals,
// for the system probe to use it rather than list the process's session itself (#5181). Both samplers run at
// the Settings interval, so a healthy process sampler's reading is at most one interval old; two leave room
// for a pass that runs late. Older, the process sampler is stopped or stalled, and the system probe reads
// the value itself, so it never waits on the other sampler. The limit is counted in the interval the probe
// last saw: in the first sample after Settings shortens the interval sharply, a reading up to about one
// old interval old can still be used; from the next sample on, the new interval bounds it.
inline constexpr int MEMORY_COMPRESSION_SHARED_MAX_AGE_INTERVALS = 2;

// How many samples in a row the system probe must use the process sampler's Memory Compression reading
// before it frees the process-list buffer its own read keeps (about 270 KB, #5181). A reading that
// alternates between fresh and stale (a process sampler running late) then keeps the buffer, rather than
// freeing and growing it again each sample.
inline constexpr int MEMORY_COMPRESSION_FRESH_READS_BEFORE_FREE = 10;

// Oldest per-process GPU publication ProcessModel still merges (#1417). The GPU sampler reads the
// per-process GPU counters and publishes them; the process sampler, on its own cadence, merges the
// newest publication. Normally that is at most one system-sampler interval old (capped at
// REFRESH_INTERVAL_MAX_MS, also while its tab is hidden), and a sampler pass that overruns waits at
// most another REFRESH_INTERVAL_MAX_MS before the next (BackgroundSampler's nextSampleTime()), so
// three of the slowest interval cover a healthy sampler with room to spare. Older than this, the GPU
// sampler has stalled (a hung driver read, say): the process generation shows its GPU fields as a
// failed read rather than present long-gone figures as current.
inline constexpr int PROCESS_GPU_DATA_MAX_AGE_MS = 3 * REFRESH_INTERVAL_MAX_MS;

// Socket stats cache TTL (milliseconds) - Linux only
// Controls how long per-process network stats (via Netlink INET_DIAG) are cached.
// This is an optimization cache: if multiple calls happen within the TTL, the
// cached result is returned instead of querying the kernel again.
// Shorter TTL = fresher data but more kernel queries (higher CPU cost).
// A TTL of ~50% of refresh interval balances freshness vs. cost.
// Configurable via [sampling] socket_stats_cache_ttl_ms in config.toml.
inline constexpr int SOCKET_STATS_CACHE_TTL_MS_DEFAULT = 500;
inline constexpr int SOCKET_STATS_CACHE_TTL_MS_MIN = 0;    // 0 = disable caching
inline constexpr int SOCKET_STATS_CACHE_TTL_MS_MAX = 5000; // Cap at max refresh interval

// -----------------------------------------------------------------------------
// Metrics Calculation Parameters (fixed unless an entry names its config.toml key, #4434)
// -----------------------------------------------------------------------------
// These control how metrics are computed from raw counter data.
// They affect data freshness, responsiveness, and sanity checking.

// Network rate ceiling (bytes per second)
// A per-process network rate above this is treated as a bad reading (e.g. on Windows, a connection
// first attributed with traffic from before it was seen) and shown as 0 (ProcessModel); a
// per-interface rate above it is a counter glitch, shown as 0 and charted as a gap (SystemModel,
// #1291). Default is 100 Gbps (12.5 billion bytes/sec).
// Configurable via [metrics] max_sane_rate_bps in config.toml (read at startup, #1123).
inline constexpr double MAX_SANE_RATE_BPS_DEFAULT = 12'500'000'000.0; // 100 Gbps in bytes/sec
inline constexpr double MAX_SANE_RATE_BPS_MIN = 1'000'000'000.0;      // 8 Gbps (minimum reasonable)
inline constexpr double MAX_SANE_RATE_BPS_MAX = 100'000'000'000.0;    // 800 Gbps (upper bound)

// Per-disk I/O rate ceiling (bytes per second) - fixed, not configurable
// A disk read or write rate above this is a counter glitch (a reinitialised or re-registered
// device counter), not I/O: the sample has no rates and its history records a gap (StorageModel,
// #1291). Not max_sane_rate_bps: its 100 Gbps (12.5 GB/s) default is below what a single PCIe 5.0
// NVMe drive reads, so a network-sized ceiling would drop real samples. 1 TB/s is far beyond any
// block device while still catching a counter that jumps by a disk's lifetime bytes.
inline constexpr double MAX_SANE_DISK_RATE_BPS = 1'000'000'000'000.0;

// -----------------------------------------------------------------------------
// UI Behavior Parameters (User-Configurable via TOML)
// -----------------------------------------------------------------------------
// These control how the UI renders data and responds to user interaction.

// Easing of live values and the "now" bars beside charts toward each new sample
// (UI::Widgets::computeAlpha): alpha = 1 - exp(-dt / tau), with
// tau = clamp(refresh interval * CHART_SMOOTH_FACTOR, CHART_TAU_MS_MIN, CHART_TAU_MS_MAX).
// Higher = smoother but slower to follow changes; 0 = tau is CHART_TAU_MS_MIN (barely eased).
// Configurable via [ui] chart_smooth_factor in config.toml (read at startup, #1123).
inline constexpr double CHART_SMOOTH_FACTOR_DEFAULT = 0.5;
inline constexpr double CHART_SMOOTH_FACTOR_MIN = 0.0;
inline constexpr double CHART_SMOOTH_FACTOR_MAX = 0.95;

// Range the easing time constant above is kept within (milliseconds), so a very fast or very slow
// refresh interval neither disables easing nor makes it sluggish.
// TAU_MIN = shortest easing time; TAU_MAX = longest.
// Configurable via [ui] chart_tau_ms_min and chart_tau_ms_max in config.toml (read at startup, #1123).
inline constexpr int CHART_TAU_MS_MIN_DEFAULT = 20;
inline constexpr int CHART_TAU_MS_MIN_BOUND = 5;
inline constexpr int CHART_TAU_MS_MIN_MAX = 100;

inline constexpr int CHART_TAU_MS_MAX_DEFAULT = 400;
inline constexpr int CHART_TAU_MS_MAX_BOUND = 100;
inline constexpr int CHART_TAU_MS_MAX_MAX = 2000;

// Clamp helpers
// -------------
// These functions provide common guardrails for numeric sampling settings that are directly
// represented as min/max constants in this header (e.g., refresh interval, history window).

template<typename T> [[nodiscard]] constexpr T clampRefreshInterval(T value) noexcept
{
    return std::clamp(value, static_cast<T>(REFRESH_INTERVAL_MIN_MS), static_cast<T>(REFRESH_INTERVAL_MAX_MS));
}

/// NaN maps to HISTORY_SECONDS_MIN, as in historyCapacityForSeconds(), so a model's window and its ring
/// capacity agree; std::clamp would pass NaN through (#1325).
template<typename T> [[nodiscard]] constexpr T clampHistorySeconds(T value) noexcept
{
    if constexpr (std::is_floating_point_v<T>)
    {
        // +inf → MAX; NaN and -inf → MIN.
        if (!std::isfinite(value))
        {
            return (std::isinf(value) && (value > T{0})) ? static_cast<T>(HISTORY_SECONDS_MAX) : static_cast<T>(HISTORY_SECONDS_MIN);
        }
    }
    return std::clamp(value, static_cast<T>(HISTORY_SECONDS_MIN), static_cast<T>(HISTORY_SECONDS_MAX));
}

/// Number of ring-buffer slots needed to retain `historySeconds` of data at the
/// fastest supported refresh cadence (REFRESH_INTERVAL_MIN_MS), plus two slots: one of
/// headroom so time-based trimming (not capacity) governs the retention window, and one
/// for the sample trimming keeps just before the window (HistoryUtils::discardBefore).
///
/// NaN and non-finite inputs are normalised to the supported range before
/// conversion so the cast to std::size_t is always well-defined.
[[nodiscard]] inline std::size_t historyCapacityForSeconds(double historySeconds) noexcept
{
    // Guard against NaN / infinity before any arithmetic.
    if (!std::isfinite(historySeconds))
    {
        historySeconds = (std::isinf(historySeconds) && historySeconds > 0.0) ? static_cast<double>(HISTORY_SECONDS_MAX)
                                                                              : static_cast<double>(HISTORY_SECONDS_MIN);
    }
    const double seconds = std::clamp(historySeconds, static_cast<double>(HISTORY_SECONDS_MIN), static_cast<double>(HISTORY_SECONDS_MAX));
    const double samplesPerSecond = 1000.0 / static_cast<double>(REFRESH_INTERVAL_MIN_MS);
    const auto samples = static_cast<std::size_t>(std::ceil(seconds * samplesPerSecond));
    return samples + 2;
}

template<typename T> [[nodiscard]] constexpr T clampSocketStatsCacheTtlMs(T value) noexcept
{
    return std::clamp(value, static_cast<T>(SOCKET_STATS_CACHE_TTL_MS_MIN), static_cast<T>(SOCKET_STATS_CACHE_TTL_MS_MAX));
}

template<typename T> [[nodiscard]] constexpr T clampMaxSaneRateBps(T value) noexcept
{
    if constexpr (std::is_floating_point_v<T>)
    {
        // Guard against NaN and infinity: std::clamp has undefined behavior with NaN.
        // +inf → MAX; NaN and -inf → MIN.
        if (!std::isfinite(value))
        {
            return (std::isinf(value) && (value > T{0})) ? static_cast<T>(MAX_SANE_RATE_BPS_MAX) : static_cast<T>(MAX_SANE_RATE_BPS_MIN);
        }
    }
    return std::clamp(value, static_cast<T>(MAX_SANE_RATE_BPS_MIN), static_cast<T>(MAX_SANE_RATE_BPS_MAX));
}

template<typename T> [[nodiscard]] constexpr T clampChartSmoothFactor(T value) noexcept
{
    if constexpr (std::is_floating_point_v<T>)
    {
        // Guard against NaN and infinity: std::clamp has undefined behavior with NaN.
        // +inf → MAX; NaN and -inf → MIN.
        if (!std::isfinite(value))
        {
            return (std::isinf(value) && (value > T{0})) ? static_cast<T>(CHART_SMOOTH_FACTOR_MAX)
                                                         : static_cast<T>(CHART_SMOOTH_FACTOR_MIN);
        }
    }
    return std::clamp(value, static_cast<T>(CHART_SMOOTH_FACTOR_MIN), static_cast<T>(CHART_SMOOTH_FACTOR_MAX));
}

template<typename T> [[nodiscard]] constexpr T clampChartTauMsMin(T value) noexcept
{
    return std::clamp(value, static_cast<T>(CHART_TAU_MS_MIN_BOUND), static_cast<T>(CHART_TAU_MS_MIN_MAX));
}

template<typename T> [[nodiscard]] constexpr T clampChartTauMsMax(T value) noexcept
{
    return std::clamp(value, static_cast<T>(CHART_TAU_MS_MAX_BOUND), static_cast<T>(CHART_TAU_MS_MAX_MAX));
}

/// The longest time between two readings that still counts as the value staying where it was, for an alert's duration
/// (#3078): three of the slowest refresh intervals. Longer, sampling stalled or (on Windows, whose steady_clock counts
/// it) the machine slept.
inline constexpr int ALERT_MAX_READING_GAP_MS = 3 * REFRESH_INTERVAL_MAX_MS;

/// An alert that is on ends after this many samples in a row with no reading (#5301): a sensor that went away, a read that
/// keeps failing. Fewer is a blip, which leaves it on.
inline constexpr int ALERT_MISSED_READINGS_TO_END = 3;

/// The least time a process's share of one core is measured over, for its alert (#5302). Long enough that neither a clock
/// tick (10 to 16 ms) nor reaching the process 150 ms later in one scan than in the last takes a busy thread under the
/// default 90%, and short enough that a burst isn't spread over many seconds.
inline constexpr int ONE_CORE_CPU_WINDOW_MS = 1900;

} // namespace Domain::Sampling
