#pragma once

#include "DeferredProbe.h"
#include "History.h"
#include "ISamplable.h"
#include "OneCoreCpuWindow.h"
#include "Platform/IProcessProbe.h"
#include "Platform/ProcessTypes.h"
#include "ProcessEnergyAttribution.h"
#include "ProcessGeneration.h"
#include "ProcessRowHistory.h"
#include "ProcessSnapshot.h"
#include "SamplingConfig.h"
#include "SharedHistory.h"
#include "SingleLineText.h"
#include "SocketTrafficAccumulator.h"
#include "ThreadSafety.h"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace Domain
{

// Forward declarations
class GPUModel;
class ServiceModel;
struct ProcessGPUPublication;

/// One generation of the aggregated system histories, aligned by timestamps. Each series is a view of
/// the model's shared, append-only storage (#1412, #2156): taking a generation copies five shared_ptrs,
/// not the samples, and a view stays valid and unchanged for as long as the reader holds it.
struct ProcessSystemHistories
{
    std::uint64_t version = 0;
    HistoryView<double> timestamps;
    HistoryView<double> power;
    HistoryView<double> pageFaults;
    HistoryView<double> threadCount;
    HistoryView<double> handleCount;
    // The probe's capabilities as of the latest published generation (#1254): a probe can withdraw
    // one after the first sample (Windows' EStats check, #1161), so they aren't fixed at startup.
    Platform::ProcessCapabilities capabilities;
};

/// One sample of the aggregated system histories (ProcessSystemHistories), for
/// ProcessModel::appendSystemHistory().
struct ProcessSystemHistorySample
{
    double timeSeconds = 0.0; ///< steady_clock seconds since its epoch, as the histories' timestamps
    double pageFaultsPerSec = 0.0;
    double threadCount = 0.0;
    double handleCount = 0.0;
    double powerWatts = 0.0;
};

/// Owns a process probe, caches previous counters, and computes CPU% deltas.
/// Call refresh() periodically; snapshots() returns the latest computed data.
/// Thread-safe: can receive updates from background sampler.
class ProcessModel : public ISamplable
{
  public:
    using Clock = std::chrono::steady_clock;
    using NowFunction = std::function<Clock::time_point()>;

    /// What the GPU probe supplied per process for a snapshot generation (#1210): the support its
    /// per-process GPU counters were read under, published with the generation.
    struct GpuSupport
    {
        bool perProcess = false;     ///< Per-process GPU data at all
        bool utilization = false;    ///< Per-process utilization among it
        bool npuPerProcess = false;  ///< Per-process NPU / compute-accelerator data at all (#1827)
        bool npuUtilization = false; ///< Per-process NPU utilization among it
        /// The probe supports per-process GPU or NPU data, but reading it failed for this generation:
        /// its GPU and NPU fields are a gap, not a measurement -- and not "not available on this system".
        bool readFailed = false;

        friend bool operator==(const GpuSupport&, const GpuSupport&) = default;
    };

    explicit ProcessModel(std::unique_ptr<Platform::IProcessProbe> probe, NowFunction now = [] { return Clock::now(); });
    /// A model whose probe arrives later, through setProbe() (#2731): nothing is published and the
    /// capabilities are the defaults until it does.
    explicit ProcessModel(DeferredProbeTag /*tag*/, NowFunction now = [] { return Clock::now(); });
    ~ProcessModel() override = default;

    /// Gives a model built with DeferredProbeTag its probe (#2731). Reads the probe's capabilities, ticks
    /// per second and total memory, as the constructor did; the probe is not otherwise read. Called on
    /// the sampler thread, before its first sample (the sampler's start hook).
    /// Sampler thread only (#4434): the sampling path reads the probe outside the model's lock, so a call from another thread while it
    /// samples would race. A probe already held is replaced.
    void setProbe(std::unique_ptr<Platform::IProcessProbe> probe) TS_EXCLUDES(m_SamplingMutex, m_Mutex);

    ProcessModel(const ProcessModel&) = delete;
    ProcessModel& operator=(const ProcessModel&) = delete;
    ProcessModel(ProcessModel&&) = delete;
    ProcessModel& operator=(ProcessModel&&) = delete;

    /// Perform one sampling iteration (ISamplable implementation).
    void sample() override
    {
        refresh();
    }

    /// Refresh process data from the probe and compute new snapshots.
    /// Thread-safe.
    void refresh() TS_EXCLUDES(m_SamplingMutex, m_Mutex);

    /// Test and benchmark seam (#2155): the app samples through refresh(). Applies externally
    /// provided counters as one sample. Thread-safe.
    void updateFromCounters(const std::vector<Platform::ProcessCounters>& counters, std::uint64_t totalCpuTime)
        TS_EXCLUDES(m_SamplingMutex, m_Mutex);

    /// Get latest computed snapshots (copy for thread safety).
    [[nodiscard]] std::vector<ProcessSnapshot> snapshots() const TS_EXCLUDES(m_Mutex);

    /// The latest published snapshot of process @p pid, or nullptr when it isn't listed. Always reflects the latest
    /// published data, unlike a version-gated render cache. The lookup goes through the generation's PID index, and
    /// the result is an aliasing pointer into that immutable generation, so nothing is copied (#3601): a copy of the
    /// row cost a heap allocation for each of its long strings. Holding the pointer keeps that generation alive. A
    /// PID listed twice in one read maps to its last listing.
    [[nodiscard]] std::shared_ptr<const ProcessSnapshot> findSnapshot(std::int32_t pid) const TS_EXCLUDES(m_Mutex);

    /// Copy the snapshot generation only when a newer version exists. "Copy" is a shared_ptr
    /// assignment (an O(1) refcount bump), not a deep copy of the underlying vector: the
    /// vector is immutable once published, so readers can share it directly instead of each
    /// duplicating every process's data under the lock. Returns true and updates outSnapshots
    /// when a newer generation is available; otherwise returns false and leaves outSnapshots
    /// untouched. With @p outCapabilities, the probe's capabilities published with that generation
    /// are copied into it under the same lock (#1254), so a reader keeps them current at no extra cost.
    /// With @p outGpuSupport, likewise the GPU support that generation's GPU fields were read under
    /// (#1210): not the GPU model's current state, which can have moved on since its last
    /// per-process publication (#1417). With @p outRowHistory, likewise the per-process histories
    /// published with that generation (#1612), row-aligned with it; nullptr while none are kept.
    [[nodiscard]] bool tryCopySnapshotsIfNewer(std::uint64_t lastSeenVersion,
                                               std::shared_ptr<const std::vector<ProcessSnapshot>>& outSnapshots,
                                               std::uint64_t& outVersion,
                                               Platform::ProcessCapabilities* outCapabilities = nullptr,
                                               GpuSupport* outGpuSupport = nullptr,
                                               std::shared_ptr<const ProcessRowHistory::Generation>* outRowHistory = nullptr) const
        TS_EXCLUDES(m_Mutex);

    /// Which per-process histories to keep for the Processes table's sparklines (#1612): from the next
    /// generation on, each publishes a ring per process per metric in @p metrics, row-aligned with its
    /// snapshots (tryCopySnapshotsIfNewer()'s @p outRowHistory). An empty set -- the default -- keeps
    /// none: the next generation drops every ring and publishes none. Thread-safe and lock-free.
    void setRowHistoryMetrics(ProcessRowHistory::MetricSet metrics) noexcept;

    /// Test seam (#2155): what setRowHistoryMetrics() last set, for tests of the panels that set it.
    [[nodiscard]] ProcessRowHistory::MetricSet rowHistoryMetrics() const noexcept;

    /// How many of the watched process's samples are kept for watchedSamplesSince(): every generation
    /// for 6.4 s at the fastest refresh interval, so a reader that polls once per UI frame -- or once
    /// per wake, at most 1 s apart, while the hidden window draws no frames (#3156) -- misses none
    /// unless the UI stalls for longer than that.
    static constexpr std::size_t WATCHED_SAMPLE_CAPACITY = 64;

    /// Keep a sample of process @p pid from every generation published from now on, for
    /// watchedSamplesSince() (#1098). Replaces any earlier watch and drops its samples; the process
    /// as the current generation lists it (if one has been published) becomes the first sample, so
    /// a reader needn't wait for the next refresh. pid <= 0 stops watching.
    /// Thread-safe; meant for the UI thread (ProcessDetailsPanel's selection).
    void watchProcess(std::int32_t pid) TS_EXCLUDES(m_Mutex);

    /// Appends to @p outSamples, oldest first, the watched process's samples from generations newer
    /// than @p lastSeenVersion that are still kept, and returns whether it appended any. Each carries
    /// the generation's own sample time, so a reader stamps history with when the data was sampled,
    /// not when it looked, and records generations published between two of its polls rather than
    /// only the latest (#1098). When nothing new has been published it returns without locking or
    /// copying anything, and a sample is a shared pointer, so polling every frame never deep-copies
    /// a snapshot (#1172). A gap between @p lastSeenVersion and the first sample's version means
    /// generations were published while more than WATCHED_SAMPLE_CAPACITY newer ones arrived
    /// unread.
    [[nodiscard]] bool watchedSamplesSince(std::uint64_t lastSeenVersion, std::vector<ProcessSample>& outSamples) const
        TS_EXCLUDES(m_Mutex);

    /// Monotonically increasing counter, incremented each time snapshots are updated.
    /// UI can compare against a cached value to skip redundant copies when data hasn't changed.
    [[nodiscard]] std::uint64_t snapshotVersion() const;
    /// Copies the aggregated system histories into @p outHistories when their generation differs from
    /// @p lastSeenVersion (a previous ProcessSystemHistories::version) and returns whether it did. Their
    /// generation advances with every snapshot generation and when setMaxHistorySeconds() trims them,
    /// so it is not a snapshotVersion(). The series are shared views, not copies (#2156): this is
    /// O(series) under the shared lock, whatever the history length, and consecutive generations'
    /// views share their storage.
    [[nodiscard]] bool tryCopySystemHistoriesIfNewer(std::uint64_t lastSeenVersion, ProcessSystemHistories& outHistories) const
        TS_EXCLUDES(m_Mutex);

    /// Sets the history window, clamped to SamplingConfig's range, and trims the system histories to
    /// it at once, advancing their generation (tryCopySystemHistoriesIfNewer()) when it has one (#1145).
    /// Changing the histories' capacity never allocates (#2156), so the five series always keep the
    /// same capacity and length.
    void setMaxHistorySeconds(double seconds) TS_EXCLUDES(m_Mutex);

    /// Fills in the next sample of a series, returning false when there are no more.
    using SystemHistorySource = std::function<bool(ProcessSystemHistorySample& sample)>;

    /// Appends samples to the aggregated system histories, oldest first, trims them to the window
    /// and advances their generation once: a history preload (the synthetic scenario fills the whole
    /// window at startup, #1413). These histories are sums over every process, so preloading them by
    /// running thousands of processes through refresh() 18k times would take minutes. A sample not
    /// later than the newest one held is skipped, so the histories stay in time order. @p next runs
    /// under the model's lock and must not call back into it. Thread-safe.
    void appendSystemHistory(const SystemHistorySource& next) TS_EXCLUDES(m_Mutex);

    /// The per-process network rate ceiling, bytes/s ([metrics] max_sane_rate_bps, #1123). A rate
    /// above it is taken for a bad reading and shown as 0. Clamped to SamplingConfig's range.
    /// Thread-safe; takes effect from the next refresh.
    void setMaxSaneNetworkRate(double bytesPerSecond) noexcept;

    /// Number of processes in latest snapshot.
    [[nodiscard]] std::size_t processCount() const TS_EXCLUDES(m_Mutex);

    /// What the underlying probe supports, as of the latest published generation. Re-read from the
    /// probe every sample: a probe can withdraw a capability after the first one (#1254). Takes the
    /// shared lock, so a per-frame reader should take them from tryCopySnapshotsIfNewer() or
    /// tryCopySystemHistoriesIfNewer() instead.
    [[nodiscard]] Platform::ProcessCapabilities capabilities() const TS_EXCLUDES(m_Mutex);

    /// Set GPU model for per-process GPU data. When set, refresh() merges the per-process GPU
    /// counters the GPU model's own sampler last published (GPUModel::processGPUPublication()); it
    /// never calls the GPU probe, so a slow GPU driver read doesn't hold up the process list (#1417).
    void setGPUModel(std::shared_ptr<GPUModel> gpuModel) TS_EXCLUDES(m_Mutex);

    /// Set the service list that says which services each process hosts (#1880). When set, refresh()
    /// fills each snapshot's services from the list the service model last published, if it is current
    /// (ProcessServices::isCurrent()); it never samples the service model itself, whose own sampler
    /// keeps it current while something needs it. Its PIDs also make ProcessCapabilities::hasServices
    /// true. The Linux unit from the probe is merged whether or not one is set.
    void setServiceModel(std::shared_ptr<const ServiceModel> serviceModel) TS_EXCLUDES(m_Mutex);

  private:
    // Set by the constructor or setProbe() (under m_SamplingMutex); refresh()'s null check reads it outside
    // the lock, on the one sampling thread (the sampler's, which also runs setProbe() from its start
    // hook), as before. So only what it points to is checked (#4346): every call through it holds the lock.
    std::unique_ptr<Platform::IProcessProbe> m_Probe TS_PT_GUARDED_BY(m_SamplingMutex);
    NowFunction m_Now;
    std::shared_ptr<GPUModel> m_GPUModel TS_GUARDED_BY(m_Mutex);               // For per-process GPU data
    std::shared_ptr<const ServiceModel> m_ServiceModel TS_GUARDED_BY(m_Mutex); // For the services each process hosts (#1880)
    // The probe's capabilities as of the sample being computed: sampling thread only, under
    // m_SamplingMutex. m_PublishedCapabilities is the copy readers see, guarded by m_Mutex.
    Platform::ProcessCapabilities m_Capabilities TS_GUARDED_BY(m_SamplingMutex);
    Platform::ProcessCapabilities m_PublishedCapabilities TS_GUARDED_BY(m_Mutex);
    // What the GPU probe supplied per process for the published generation (ProcessSample, #1210),
    // guarded by m_Mutex like m_PublishedCapabilities.
    GpuSupport m_PublishedGpuSupport TS_GUARDED_BY(m_Mutex);

    // Per-process tracking state.  Consolidating previous counters and
    // peak-RSS into one struct reduces per-process map lookups
    // in computeSnapshotsLocked() from 3-4 separate finds/inserts to a single
    // try_emplace, improving cache locality and reducing map overhead.
    struct PerProcessState
    {
        Platform::ProcessCounters counters{}; // counters from last refresh (for delta)
        std::uint64_t peakRss = 0;            // tracked peak RSS
        double netSentBytesPerSec = 0.0;      // last network rates, held while the probe's read is cached
        double netReceivedBytesPerSec = 0.0;
        std::uint64_t generation = 0; // refresh generation when last seen
        OneCoreCpuWindow oneCoreCpu;  // its share of one core, for its alert (#5302)
        Clock::time_point firstSeen;  // sample time of the generation that first listed it (#1417)
        // Single-line forms of counters.name / counters.command, re-derived only when those change (#1624).
        SingleLineMemo name;
        SingleLineMemo command;
    };

    // Key for m_PerProcessState: the exact (pid, startTime) identity, distinct from the
    // combined hash stored in ProcessSnapshot::uniqueKey (a display/collapse-state id that
    // is unlikely to collide since #2115, but not collision-free). Using the actual pair as the map key means a hash collision
    // only costs a bucket collision, not silently merging two unrelated processes' state.
    struct ProcessIdentity
    {
        std::int32_t pid = 0;
        std::uint64_t startTime = 0;

        friend bool operator==(const ProcessIdentity&, const ProcessIdentity&) = default;
    };

    struct ProcessIdentityHash
    {
        [[nodiscard]] std::size_t operator()(const ProcessIdentity& id) const noexcept
        {
            return static_cast<std::size_t>(makeUniqueKey(id.pid, id.startTime));
        }
    };

    // Single map replaces m_PrevCounters + m_PeakRss + m_ActiveKeys.
    std::unordered_map<ProcessIdentity, PerProcessState, ProcessIdentityHash> m_PerProcessState TS_GUARDED_BY(m_SamplingMutex);
    // Monotonically increasing counter; bumped each computeSnapshotsLocked() call.
    // Entries with generation != m_CurrentGeneration belong to dead processes.
    std::uint64_t m_CurrentGeneration TS_GUARDED_BY(m_SamplingMutex) = 0;
    // Set while computeSnapshotsLocked() walks the processes. Still set at the next call means the
    // last one threw part way, possibly between a process's SingleLineMemo update and its counters
    // being stored, so that call re-derives every single-line form rather than trust them (#1624).
    bool m_SnapshotBuildInterrupted TS_GUARDED_BY(m_SamplingMutex) = false;
    // The processes carried over (ProcessCounters::heldOver) since their counters were read (#3031), with the
    // system CPU total and sample time of that read: their next real read's rates are taken over the whole
    // time since. Empty nearly always; kept apart from PerProcessState so every other process pays nothing.
    struct HeldOverSince
    {
        std::uint64_t totalCpuTime = 0;
        Clock::time_point sampleTime;
        /// The package energy read of that sample (#3344), when there was one: its power on recovery is over the
        /// time since that read, not since the enumeration.
        std::optional<Clock::time_point> energyTime;
        /// Carried over first in a re-seed refresh (#4405), whose baselines are the last whole refresh's while the
        /// process's stored counters may be from the one that threw after it: the read they came from isn't known,
        /// so the next real read re-seeds this process and shows no rate (#4747), rather than a rate over the wrong
        /// interval.
        bool noBaseline = false;
    };
    std::unordered_map<ProcessIdentity, HeldOverSince, ProcessIdentityHash> m_HeldOver TS_GUARDED_BY(m_SamplingMutex);

    std::uint64_t m_PrevTotalCpuTime TS_GUARDED_BY(m_SamplingMutex) = 0;
    std::uint64_t m_SystemTotalMemory TS_GUARDED_BY(m_SamplingMutex) = 0; // For memoryPercent calculation
    long m_TicksPerSecond TS_GUARDED_BY(m_SamplingMutex) = 100;           // For cpuTimeSeconds calculation
    Clock::time_point m_PrevSampleTime TS_GUARDED_BY(m_SamplingMutex);    // For rate calculations (network, I/O, power)
    bool m_HasPrevSampleTime TS_GUARDED_BY(m_SamplingMutex) = false;
    std::optional<Clock::time_point> m_PrevEnergyAt TS_GUARDED_BY(m_SamplingMutex); // the last package energy read's acquisition (#3344)

    // Aggregated system histories (aligned by timestamps), guarded by m_Mutex. Capacity is set from
    // the configured window; time-based trimming via discardFront keeps them in the window. Shared,
    // append-only storage (#2156), so tryCopySystemHistoriesIfNewer() hands out views rather than
    // copying every sample. An append reserves room in all five before pushing to any
    // (appendSystemHistoryLocked()), so a std::bad_alloc leaves them aligned.
    SharedHistoryBuffer<double> m_SystemPageFaultsHistory TS_GUARDED_BY(m_Mutex);
    SharedHistoryBuffer<double> m_SystemThreadCountHistory TS_GUARDED_BY(m_Mutex);
    SharedHistoryBuffer<double> m_SystemHandleCountHistory TS_GUARDED_BY(m_Mutex);
    SharedHistoryBuffer<double> m_SystemPowerHistory TS_GUARDED_BY(m_Mutex);
    SharedHistoryBuffer<double> m_Timestamps TS_GUARDED_BY(m_Mutex);
    double m_MaxHistorySeconds TS_GUARDED_BY(m_Mutex) = Sampling::HISTORY_SECONDS_DEFAULT; // Align with Storage/System defaults

    // Latest computed snapshots. Immutable once published (replaced wholesale by the writer,
    // never mutated in place), so it's handed to readers as a shared_ptr<const ...> instead of
    // being deep-copied under the lock -- see tryCopySnapshotsIfNewer()'s doc comment.
    // The rows and the PID index over them travel together (ProcessGeneration, #3345): a reader's rows are an
    // aliasing pointer into it (rowsOf()), and a held-over lookup goes through the generation, never a table kept
    // apart from it (#3334).
    std::shared_ptr<const ProcessGeneration> m_Generation TS_GUARDED_BY(m_Mutex) = std::make_shared<const ProcessGeneration>();
    std::uint64_t m_SnapshotVersion TS_GUARDED_BY(m_Mutex) = 0;
    std::atomic<std::uint64_t> m_PublishedSnapshotVersion{0};
    // The aggregated system histories' generation (ProcessSystemHistories::version): advanced with
    // every snapshot generation and also when a history-window change trims them (#1145). Kept apart
    // from m_SnapshotVersion, whose generations each have a watched sample (watchedSamplesSince()).
    std::uint64_t m_SystemHistoryVersion TS_GUARDED_BY(m_Mutex) = 0;
    std::atomic<std::uint64_t> m_PublishedSystemHistoryVersion{0};
    std::atomic<double> m_MaxSaneNetworkRateBps{Sampling::MAX_SANE_RATE_BPS_DEFAULT};
    bool m_GpuMergeFailing TS_GUARDED_BY(m_SamplingMutex) = false;            // logs a failing GPU merge once per streak (#1142)
    bool m_GpuDataStale TS_GUARDED_BY(m_SamplingMutex) = false;               // logs stale per-process GPU data once per streak (#1417)
    bool m_SystemHistoryAppendFailing TS_GUARDED_BY(m_SamplingMutex) = false; // logs a failing history append once per streak (#2156)

    // The watched process (watchProcess()) and its latest samples, oldest first. A fixed ring --
    // m_WatchedSampleStart is the oldest slot -- so recording a sample never allocates while the
    // writer holds m_Mutex. m_WatchedPid is written under m_Mutex and also read without it by the
    // writer, which looks the process up before taking the lock.
    std::atomic<std::int32_t> m_WatchedPid{0};
    std::vector<ProcessSample> m_WatchedSamples TS_GUARDED_BY(m_Mutex) = std::vector<ProcessSample>(WATCHED_SAMPLE_CAPACITY);
    std::size_t m_WatchedSampleStart TS_GUARDED_BY(m_Mutex) = 0;
    std::size_t m_WatchedSampleCount TS_GUARDED_BY(m_Mutex) = 0;
    double m_SnapshotSampleTimeSeconds TS_GUARDED_BY(m_Mutex) = 0.0; // m_Generation's sample time (ProcessSample)

    // Thread safety
    mutable std::shared_mutex m_Mutex;
    std::mutex m_SamplingMutex TS_ACQUIRED_BEFORE(m_Mutex);
    ProcessEnergy::Attributor m_EnergyAttributor TS_GUARDED_BY(m_SamplingMutex);
    SocketTrafficAccumulator m_NetTraffic TS_GUARDED_BY(m_SamplingMutex); // per-process network bytes (#1099)

    // Per-process histories for the sparklines (#1612): which metrics to keep (set from the UI
    // thread), the rings carried between generations (sampling thread only), and the generation's
    // published rings (guarded by m_Mutex, replaced with m_Generation so the two always match).
    std::atomic<ProcessRowHistory::MetricSet> m_RowHistoryMetrics{0};
    ProcessRowHistory::Tracker m_RowHistoryTracker TS_GUARDED_BY(m_SamplingMutex);
    std::shared_ptr<const ProcessRowHistory::Generation> m_RowHistory TS_GUARDED_BY(m_Mutex);

    // Helpers
    /// Requires m_SamplingMutex held. @p acquiredAt is when @p counters were read (#3344): every rate's interval is
    /// between two samples' acquisitions, so the reads that follow enumerate() (socket traffic, package energy)
    /// and the computing itself don't change any rate's denominator. Power shared out from a package energy
    /// counter is the exception: that counter is read after the others, so its interval is its own.
    /// @p energyAcquiredAt, when the package energy counter was read this sample, times package-derived power.
    void computeSnapshotsLocked(const std::vector<Platform::ProcessCounters>& counters,
                                std::uint64_t totalCpuTime,
                                Clock::time_point cpuReadAt, ///< Just before the read, for OneCoreCpuWindow
                                Clock::time_point acquiredAt,
                                std::optional<Clock::time_point> energyAcquiredAt) TS_REQUIRES(m_SamplingMutex) TS_EXCLUDES(m_Mutex);

    /// For a carried-over process (ProcessCounters::heldOver, #3031), appends its last row to @p newSnapshots,
    /// taking the last generation into @p previousGeneration the first time, and notes when its counters were
    /// last read (@p lastSampleTime and @p lastEnergyTime, the package energy read of that sample if any, and
    /// m_PrevTotalCpuTime) unless already noted. In a re-seed refresh (@p reseed, #4405) that read isn't known: the
    /// process's stored counters may be from the refresh that threw or the one before it, so its next read is noted as
    /// having no baseline (HeldOverSince::noBaseline, #4747). False when it has no last row.
    /// Out of line, never inlined: computeSnapshotsLocked()'s loop runs for every process, and this for
    /// nearly none. Requires m_SamplingMutex held.
    [[gnu::noinline]] [[nodiscard]] bool appendHeldOverLocked(const Platform::ProcessCounters& current,
                                                              const ProcessIdentity& key,
                                                              Clock::time_point lastSampleTime,
                                                              std::optional<Clock::time_point> lastEnergyTime,
                                                              bool reseed,
                                                              std::shared_ptr<const ProcessGeneration>& previousGeneration,
                                                              std::vector<ProcessSnapshot>& newSnapshots) TS_REQUIRES(m_SamplingMutex)
        TS_EXCLUDES(m_Mutex);

    /// @p generation's rows, as the shared pointer readers take: it shares the generation's ownership.
    [[nodiscard]] static std::shared_ptr<const std::vector<ProcessSnapshot>>
    rowsOf(const std::shared_ptr<const ProcessGeneration>& generation) noexcept
    {
        return {generation, &generation->rows()};
    }

    /// The interval a process's rates are taken over (#3031), as the system CPU ticks, seconds and
    /// microseconds since its counters were last read.
    struct RateInterval
    {
        std::uint64_t totalCpuDelta = 0;
        double elapsedSeconds = 0.0;
        std::uint64_t timeDeltaUs = 0;
    };

    /// @p interval, or, for a process carried over since its counters were last read, the interval since
    /// that read, forgetting it (#3031); an empty interval, so no rate, when that read isn't known
    /// (HeldOverSince::noBaseline, #4747). @p energyNow is this sample's package energy read, if any: package-derived
    /// power then runs from the held sample's package read to it (#3344). Never inlined, as appendHeldOverLocked().
    /// Requires m_SamplingMutex held.
    [[gnu::noinline]] [[nodiscard]] RateInterval rateIntervalAfterHeldOverLocked(const ProcessIdentity& key,
                                                                                 RateInterval interval,
                                                                                 std::uint64_t totalCpuTime,
                                                                                 Clock::time_point now,
                                                                                 std::optional<Clock::time_point> energyNow)
        TS_REQUIRES(m_SamplingMutex);

    /// Merges @p publication's per-process GPU counters into @p snapshots. @p firstSeen holds, for
    /// each snapshot, when this model first listed that process: a process first listed after the
    /// publication was read has GPU fields that were never read (#1210, #1417): an entry for its
    /// pid belongs to an exited process that held the pid at the read, and is not merged.
    static void mergeGPUData(std::vector<ProcessSnapshot>& snapshots,
                             const std::vector<Clock::time_point>& firstSeen,
                             const ProcessGPUPublication& publication);

    /// The per-process GPU fields of the generation sampled at @p now, from @p gpuModel's newest
    /// publication (#1417) -- never a probe call -- and the support they were read under (#1210).
    /// Nothing published yet: no fields read. Older than Sampling::PROCESS_GPU_DATA_MAX_AGE_MS, or a
    /// failed read: published without GPU fields and marked readFailed, so the cells read as
    /// unreadable rather than as measured zeros or as unsupported. Contained: a throwing merge
    /// (bad_alloc) must not stop process publication (#1142). Requires m_SamplingMutex held.
    GpuSupport mergeGPUDataContained(std::vector<ProcessSnapshot>& snapshots,
                                     const std::vector<Clock::time_point>& firstSeen,
                                     const GPUModel& gpuModel,
                                     Clock::time_point now) TS_REQUIRES(m_SamplingMutex);

    /// Records @p sample as the newest watched sample, returning the one it displaced from the ring
    /// (for the caller to destroy after releasing the lock). Requires m_Mutex held exclusively.
    [[nodiscard]] ProcessSample pushWatchedSampleLocked(ProcessSample sample) TS_REQUIRES(m_Mutex);

    /// A shared copy of process @p pid's row in @p generation, found through its PID index as findSnapshot() finds it
    /// (#3789: the same row when a read lists a PID twice, and no scan of every row), or nullptr when it isn't listed.
    [[nodiscard]] static std::shared_ptr<const ProcessSnapshot> copyProcess(const ProcessGeneration& generation, std::int32_t pid);

    [[nodiscard]] static ProcessSnapshot computeSnapshot(const Platform::ProcessCounters& current,
                                                         const Platform::ProcessCounters* previous,
                                                         std::uint64_t totalCpuDelta,
                                                         std::uint64_t systemTotalMemory,
                                                         long ticksPerSecond,
                                                         double elapsedSeconds,
                                                         std::uint64_t timeDeltaUs,
                                                         unsigned pageFaultCountBits);

    void trimHistory() TS_REQUIRES(m_Mutex);
    void applyHistoryCapacity() noexcept TS_REQUIRES(m_Mutex);
    /// Appends @p sample to all five system histories, or on std::bad_alloc to none of them: room is
    /// reserved in every series before any is pushed to. Requires m_Mutex held exclusively.
    void appendSystemHistoryLocked(const ProcessSystemHistorySample& sample) TS_REQUIRES(m_Mutex);

    [[nodiscard]] static std::uint64_t makeUniqueKey(std::int32_t pid, std::uint64_t startTime);
    [[nodiscard]] static std::string translateState(char rawState);
};

} // namespace Domain
