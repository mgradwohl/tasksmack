#pragma once

#include "DeferredProbe.h"
#include "Domain/StorageSnapshot.h"
#include "ISamplable.h"
#include "Platform/IDiskProbe.h"
#include "PublicationSlot.h"
#include "SamplingConfig.h"
#include "SharedHistory.h"
#include "ThreadSafety.h"

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace Domain
{

/// Per-device I/O history for charting: views of the model's shared history (#1412), each one
/// immutable and convertible to std::span<const double>.
struct PerDiskHistory
{
    std::string deviceName;
    HistoryView<double> readBytesPerSec;  ///< Aligned to the timestamps it was published with
    HistoryView<double> writeBytesPerSec; ///< Aligned to the timestamps it was published with
};

/// One immutable generation of the storage model's state. The histories are views of the model's
/// shared history (#1412): a publish shares their samples rather than copying them, so it costs
/// O(series), not O(history x series). Every series is aligned sample for sample with timestamps.
struct StoragePublication
{
    std::uint64_t version = 0;
    StorageSnapshot snapshot;
    HistoryView<double> timestamps;
    HistoryView<double> totalReadHistory;  ///< NaN where the total was not a measurement (#1102, #1291)
    HistoryView<double> totalWriteHistory; ///< Likewise
    std::vector<PerDiskHistory> perDiskHistory;
};

/// Manages disk/storage metrics: samples probe, computes rates, maintains history.
/// Thread-safe (allows background sampling + UI reads). Writers (sampleAt(), setMaxHistorySeconds())
/// are serialised on m_WriterMutex; each builds its publication outside every lock a reader takes
/// and swaps it in through m_Publication, so publication() never waits for a history copy (#868).
class StorageModel : public ISamplable
{
  public:
    explicit StorageModel(std::unique_ptr<Platform::IDiskProbe> probe);
    /// A model whose probe arrives later, through setProbe() (#2731): nothing is published until it does.
    explicit StorageModel(DeferredProbeTag /*tag*/);
    ~StorageModel() override = default;

    StorageModel(const StorageModel&) = delete;
    StorageModel& operator=(const StorageModel&) = delete;
    StorageModel(StorageModel&&) = delete;
    StorageModel& operator=(StorageModel&&) = delete;

    /// Sample the probe and compute new snapshot (call from background thread).
    void sample() override;

    /// Same as sample(), but with an explicit "now" instead of reading
    /// std::chrono::steady_clock::now(), so time-dependent behavior (e.g. history pruning,
    /// #777) can be tested deterministically without waiting out the real interval. Mirrors
    /// SystemModel's updateFromCounters(counters, nowSeconds) test-injection pattern.
    void sampleAt(std::chrono::steady_clock::time_point now) TS_EXCLUDES(m_WriterMutex, m_Mutex);

    /// Fills in the next sample of a series: its counters and when they were read, returning false
    /// when there are no more.
    using CounterSeriesSource = std::function<bool(Platform::SystemDiskCounters& counters, std::chrono::steady_clock::time_point& now)>;

    /// Applies a series of samples, oldest first, as sampleAt() would one at a time with these
    /// counters in place of the probe's, but with one publish at the end: a history preload (the
    /// synthetic scenario fills the whole window at startup, #1413), which one publish per sample
    /// would make O(N^2). A sample not later than the newest one held is skipped, so the history
    /// stays in time order. Call it from the sampling thread, or before sampling starts.
    void sampleSeries(const CounterSeriesSource& next) TS_EXCLUDES(m_WriterMutex, m_Mutex);

    /// The latest generation: the snapshot and the history for charting. Each per-disk series is
    /// strictly aligned to its timestamps: every one has the same length. Samples where a disk was
    /// absent (disappeared or not yet seen) are NaN: no reading, drawn as a gap.
    [[nodiscard]] std::shared_ptr<const StoragePublication> publication() const noexcept;
    [[nodiscard]] std::uint64_t publicationVersion() const noexcept;

    /// Configure history retention, clamped to SamplingConfig's range. Trims the history to the new
    /// window and republishes it at once, once anything has been published (#1145).
    void setMaxHistorySeconds(double seconds) TS_EXCLUDES(m_WriterMutex, m_Mutex);

    /// Test seam (#2155): nothing in the app reads it. The underlying probe's capabilities; the
    /// defaults without a probe.
    [[nodiscard]] Platform::DiskCapabilities capabilities() const TS_EXCLUDES(m_WriterMutex);

    /// Gives a model built with DeferredProbeTag its probe (#2731), or null for no disks, on the sampler
    /// thread before its first sample (the sampler's start hook). The probe is not read here.
    /// Sampler thread only (#4434): the sampling path reads the probe outside the model's lock, so a call from another thread while it
    /// samples would race. A probe already held is replaced.
    void setProbe(std::unique_ptr<Platform::IDiskProbe> probe) TS_EXCLUDES(m_WriterMutex);

  private:
    struct DiskState
    {
        std::string deviceName;
        Platform::DiskCounters prevCounters;
        std::chrono::steady_clock::time_point prevTime;
        bool hasPrev = false;
        bool isSeedTransition = false;
    };

    /// One sample's changes, staged: everything it allocates is made here, so applying it cannot
    /// fail part way (#1412).
    struct PendingSample
    {
        StorageSnapshot latest;                                               // the next m_LatestSnapshot
        std::unordered_map<std::string, DiskState> diskStates;                // the next m_DiskStates, swapped in
        std::unordered_set<std::string> present;                              // device names in this sample
        std::unordered_map<std::string, SharedHistoryBuffer<double>> newRead; // new disks, backfilled
        std::unordered_map<std::string, SharedHistoryBuffer<double>> newWrite;
        std::vector<std::string> newOrder; // new disks, in the order they appear
        std::unordered_map<std::string, double> newLastSeen;
    };

    static DiskSnapshot
    computeDiskSnapshot(const Platform::DiskCounters& current, DiskState& state, std::chrono::steady_clock::time_point now);
    /// The snapshot of one sample, advancing the per-disk rate state in @p diskStates. Lists each device
    /// name once, from its first entry in @p counters (#1467).
    static StorageSnapshot computeSnapshot(const Platform::SystemDiskCounters& counters,
                                           const Platform::DiskCapabilities& caps,
                                           std::chrono::steady_clock::time_point now,
                                           std::unordered_map<std::string, DiskState>& diskStates);
    /// One sample from @p counters: the shared body of sampleAt() and sampleSeries(). Publishes it
    /// when @p publishNow. Requires m_WriterMutex held and m_Mutex not held.
    /// Exception guarantee (#1412): the history append is a transaction with the strong guarantee --
    /// a throw (std::bad_alloc) before its commit leaves the history, rate state and snapshot as they
    /// were, every series aligned. After the commit, publish() can still throw while building the
    /// publication; that leaves the history one sample ahead of an unchanged publication and version,
    /// which the next successful publish catches up.
    void applySample(const Platform::SystemDiskCounters& counters,
                     const Platform::DiskCapabilities& caps,
                     std::chrono::steady_clock::time_point now,
                     bool publishNow) TS_REQUIRES(m_WriterMutex) TS_EXCLUDES(m_Mutex);
    /// Create and backfill the series of disks new in @p snapshot in @p pending, and reserve room for
    /// one more sample in every existing series and the buckets and slots the append will use. May
    /// throw; changes nothing observable. Requires m_Mutex held exclusively.
    void stageHistoryAppend(PendingSample& pending, const StorageSnapshot& snapshot, double nowSeconds) TS_REQUIRES(m_WriterMutex, m_Mutex);
    /// Apply a staged sample: adopt the staged series and state, append the sample's snapshot
    /// (pending.latest) to every series, prune long-absent disks and trim. Uses only what
    /// stageHistoryAppend() reserved, so it does not allocate or throw. Requires m_Mutex held exclusively.
    void commitHistoryAppend(PendingSample& pending, double nowSeconds) noexcept TS_REQUIRES(m_WriterMutex, m_Mutex);
    /// Forget disks absent for longer than the history window (#777).
    void pruneAbsentDisks(double nowSeconds) noexcept TS_REQUIRES(m_WriterMutex, m_Mutex);
    void trimHistory(double nowSeconds) noexcept TS_REQUIRES(m_Mutex);
    void applyHistoryCapacity() TS_REQUIRES(m_Mutex);

    // Set by the constructor or setProbe() (under m_WriterMutex); read by the sampling path, which is one
    // thread (the sampler's, which also runs setProbe() from its start hook) and reads outside any lock
    // as before.
    std::unique_ptr<Platform::IDiskProbe> m_Probe;

    // Serialises the writers, sampleAt(), sampleSeries() and setMaxHistorySeconds(), from the counter processing
    // through the publication commit, so generations are numbered and committed in order. Readers
    // never take it. Taken before m_Mutex, never while holding it.
    mutable std::mutex
        m_WriterMutex TS_ACQUIRED_BEFORE(m_Mutex); // mutable for capabilities(), a const test seam that reads the probe under it
    // Guards the state below: writers mutate it exclusively, and publish() reads it under a shared
    // lock, so publication() never waits on a publication's copy.
    mutable std::shared_mutex m_Mutex;
    StorageSnapshot m_LatestSnapshot TS_GUARDED_BY(m_Mutex);
    // The published series: shared append-only buffers that publish() hands out views of instead of
    // copies (#1412), trimmed by time window in lockstep.
    SharedHistoryBuffer<double> m_Timestamps TS_GUARDED_BY(m_Mutex);       // Seconds since start
    SharedHistoryBuffer<double> m_TotalReadHistory TS_GUARDED_BY(m_Mutex); // totalRateOrNaN() of each sample
    SharedHistoryBuffer<double> m_TotalWriteHistory TS_GUARDED_BY(m_Mutex);

    // Per-device state for delta calculations
    std::unordered_map<std::string, DiskState> m_DiskStates TS_GUARDED_BY(m_WriterMutex);

    // Per-device I/O history for per-disk charting. Newly discovered disks are
    // backfilled with NaN (clamped to ring capacity) and absent disks receive NaN
    // placeholders, so every series stays index-aligned with m_Timestamps and a
    // sample where nothing was measured is a gap, not a false zero (#1015).
    std::unordered_map<std::string, SharedHistoryBuffer<double>> m_DiskReadHistory TS_GUARDED_BY(m_Mutex);
    std::unordered_map<std::string, SharedHistoryBuffer<double>> m_DiskWriteHistory TS_GUARDED_BY(m_Mutex);
    std::vector<std::string> m_DiskOrder TS_GUARDED_BY(m_Mutex); ///< Insertion-order disk names for consistent display
    // Wall-clock time (nowSeconds, same clock as m_Timestamps) each device name was last seen
    // in a live sample, so a name absent for longer than the configured history window (at
    // which point its histories hold nothing but NaN padding) can be pruned instead of
    // retained forever -- otherwise a machine with churning removable/USB storage leaks one
    // entry per distinct device name ever seen, across
    // m_DiskStates/m_DiskReadHistory/m_DiskWriteHistory/m_DiskOrder (#777). Deliberately
    // time-based, matching trimHistory()'s own cutoff, rather than counting sample() calls:
    // historyCapacityForSeconds() sizes ring buffers for the fastest *supported* refresh
    // cadence, not the actual one, so a call-count threshold could retain stale entries far
    // longer than m_MaxHistorySeconds at any slower cadence.
    std::unordered_map<std::string, double> m_DiskLastSeenSeconds TS_GUARDED_BY(m_WriterMutex);
    PublicationSlot<StoragePublication> m_Publication;
    std::uint64_t m_PublicationVersion TS_GUARDED_BY(m_WriterMutex) = 0; // the last committed generation

    double m_MaxHistorySeconds TS_GUARDED_BY(m_Mutex) = Sampling::HISTORY_SECONDS_DEFAULT; // 5 minutes default

    /// Build the next generation from the history state under a shared lock, then commit it.
    /// Strong guarantee: a throw while building leaves the publication and its version unchanged.
    /// Requires m_WriterMutex held and m_Mutex not held.
    void publish() TS_REQUIRES(m_WriterMutex) TS_EXCLUDES(m_Mutex);
};

} // namespace Domain
