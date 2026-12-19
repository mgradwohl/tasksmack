#include "SystemModel.h"

#include "BatteryTime.h"
#include "DeferredProbe.h"
#include "History.h"
#include "NumaNodes.h"
#include "Numeric.h"
#include "Platform/IPowerProbe.h"
#include "Platform/ISystemProbe.h"
#include "Platform/PowerTypes.h"
#include "Platform/SystemTypes.h"
#include "PublicationSlot.h"
#include "SamplingConfig.h"
#include "SharedHistory.h"
#include "SystemSnapshot.h"
#include "ThreadSafety.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

namespace Domain
{

namespace
{

/// Per-core slots are indexed by core id, so an id bounds the vectors' size. Linux's largest
/// NR_CPUS (MAXSMP) is 8192 and Windows tops out at 2048 logical processors: a larger id is
/// malformed input, not a core, and is dropped rather than sizing every per-core vector to it.
constexpr std::size_t MAX_CORE_SLOTS = 8192;

/// Slots needed to index these cores by id: the highest plausible core id plus one.
[[nodiscard]] std::size_t coreSlotCount(const std::vector<Platform::CpuCounters>& cores) noexcept
{
    std::size_t slots = 0;
    for (const auto& core : cores)
    {
        if (core.coreId < MAX_CORE_SLOTS)
        {
            slots = std::max(slots, core.coreId + 1);
        }
    }
    return slots;
}

/// Fill `index` with the positions of `interfaces`, sorted by name (ties by position, so a lookup
/// finds the first of a repeated name, as a linear scan would). Reuses the vector's capacity, and
/// std::ranges::sort, unlike stable_sort, needs no buffer: no allocation per sample once warm (#1415).
void buildInterfaceIndex(const std::vector<Platform::SystemCounters::InterfaceCounters>& interfaces, std::vector<std::size_t>& index)
{
    index.resize(interfaces.size());
    for (std::size_t i = 0; i < index.size(); ++i)
    {
        index[i] = i;
    }
    std::ranges::sort(index,
                      [&interfaces](std::size_t lhs, std::size_t rhs)
                      {
                          const int order = interfaces[lhs].name.compare(interfaces[rhs].name);
                          return (order != 0) ? (order < 0) : (lhs < rhs);
                      });
}

/// The first interface named `name`, by binary search of an index from buildInterfaceIndex().
[[nodiscard]] const Platform::SystemCounters::InterfaceCounters*
findInterface(const std::vector<Platform::SystemCounters::InterfaceCounters>& interfaces,
              const std::vector<std::size_t>& index,
              const std::string& name)
{
    const auto it = std::ranges::lower_bound(
        index, name, std::less<>{}, [&interfaces](std::size_t position) -> const std::string& { return interfaces[position].name; });
    return (it != index.end() && interfaces[*it].name == name) ? &interfaces[*it] : nullptr;
}

/// A per-core slot with no reading this sample: NaN, drawn as a gap and shown as N/A (#1146).
[[nodiscard]] CpuUsage noCpuReading() noexcept
{
    constexpr double NO_READING = std::numeric_limits<double>::quiet_NaN();
    return CpuUsage{
        .totalPercent = NO_READING,
        .userPercent = NO_READING,
        .systemPercent = NO_READING,
        .idlePercent = NO_READING,
        .iowaitPercent = NO_READING,
        .stealPercent = NO_READING,
    };
}

} // namespace

SystemModel::SystemModel(std::unique_ptr<Platform::ISystemProbe> probe, std::unique_ptr<Platform::IPowerProbe> powerProbe)
    : SystemModel(DEFERRED_PROBE)
{
    const std::scoped_lock writerLock(m_WriterMutex);
    installProbes(std::move(probe), std::move(powerProbe));
}

SystemModel::SystemModel(DeferredProbeTag /*tag*/)
{
    applyHistoryCapacity();
}

void SystemModel::setProbes(std::unique_ptr<Platform::ISystemProbe> probe, std::unique_ptr<Platform::IPowerProbe> powerProbe)
{
    // Serialised with the sampling path (updateFromCountersLocked() takes the writer mutex), so a
    // probe is never replaced under a sample in progress.
    const std::scoped_lock writerLock(m_WriterMutex);
    installProbes(std::move(probe), std::move(powerProbe));
}

void SystemModel::installProbes(std::unique_ptr<Platform::ISystemProbe> probe, std::unique_ptr<Platform::IPowerProbe> powerProbe)
{
    // The probes' capabilities are read before any lock a reader takes: a probe may answer slowly.
    Platform::SystemCapabilities capabilities;
    Platform::PowerCapabilities powerCapabilities;
    if (probe)
    {
        capabilities = probe->capabilities();
        spdlog::debug("SystemModel: initialized with probe (perCore={}, swap={})", capabilities.hasPerCoreCpu, capabilities.hasSwap);
    }
    else
    {
        spdlog::warn("SystemModel: initialized without probe");
    }
    if (powerProbe)
    {
        powerCapabilities = powerProbe->capabilities();
        spdlog::debug("SystemModel: initialized with power probe (hasBattery={})", powerCapabilities.hasBattery);
    }

    m_Probe = std::move(probe);
    m_PowerProbe = std::move(powerProbe);
    m_PowerCapabilities = powerCapabilities;
    const std::scoped_lock lock(m_Mutex);
    m_Capabilities = capabilities;
}

void SystemModel::applyHistoryCapacity()
{
    // Size every ring so the configured time window fits even at the fastest
    // supported refresh cadence; time-based trimming governs actual retention.
    const std::size_t capacity = Sampling::historyCapacityForSeconds(m_MaxHistorySeconds);
    m_Timestamps.setCapacity(capacity);
    m_CpuHistory.setCapacity(capacity);
    m_CpuUserHistory.setCapacity(capacity);
    m_CpuSystemHistory.setCapacity(capacity);
    m_CpuIowaitHistory.setCapacity(capacity);
    m_CpuIdleHistory.setCapacity(capacity);
    m_MemoryHistory.setCapacity(capacity);
    m_MemoryCachedHistory.setCapacity(capacity);
    m_SwapHistory.setCapacity(capacity);
    m_CompressionRatioHistory.setCapacity(capacity);
    m_BatteryChargeHistory.setCapacity(capacity);
    m_NetRxHistory.setCapacity(capacity);
    m_NetTxHistory.setCapacity(capacity);
    for (auto& [name, history] : m_PerInterfaceRxHistory)
    {
        history.setCapacity(capacity);
    }
    for (auto& [name, history] : m_PerInterfaceTxHistory)
    {
        history.setCapacity(capacity);
    }
    for (auto& coreHistory : m_PerCoreHistory)
    {
        coreHistory.setCapacity(capacity);
    }
}

void SystemModel::trimHistory(double nowSeconds) noexcept
{
    // Drop entries older than the configured time window, except the newest of them while a newer
    // sample remains: the anchor that lets a chart's line run off the window's left edge (see
    // HistoryUtils::discardBefore, #1016). All rings are pushed in lockstep with m_Timestamps, so a
    // single discard count keeps them aligned. discardFront is O(1): no copies, rebuilds, or allocations.
    const double cutoff = nowSeconds - m_MaxHistorySeconds;
    const std::size_t removeCount = HistoryUtils::discardBefore(m_Timestamps,
                                                                cutoff,
                                                                m_CpuHistory,
                                                                m_CpuUserHistory,
                                                                m_CpuSystemHistory,
                                                                m_CpuIowaitHistory,
                                                                m_CpuIdleHistory,
                                                                m_MemoryHistory,
                                                                m_MemoryCachedHistory,
                                                                m_SwapHistory,
                                                                m_CompressionRatioHistory,
                                                                m_BatteryChargeHistory,
                                                                m_NetRxHistory,
                                                                m_NetTxHistory);

    for (auto& [name, history] : m_PerInterfaceRxHistory)
    {
        history.discardFront(removeCount);
    }
    for (auto& [name, history] : m_PerInterfaceTxHistory)
    {
        history.discardFront(removeCount);
    }
    for (auto& coreHistory : m_PerCoreHistory)
    {
        coreHistory.discardFront(removeCount);
    }
}

void SystemModel::stageHistoryAppend(
    PendingHistory& pending, const Platform::SystemCounters& counters, const SystemSnapshot& snap, std::size_t coreSlots, double nowSeconds)
{
    // A new series is backfilled with NaN -- no reading, drawn as a gap (#1015, #1146) -- to the
    // length of m_Timestamps (clamped to its capacity), so it is aligned before this sample is added.
    const std::size_t capacity = Sampling::historyCapacityForSeconds(m_MaxHistorySeconds);
    const std::size_t backfillCount = std::min(m_Timestamps.size(), capacity - 1);
    const auto makeBackfilled = [capacity, backfillCount]
    {
        SharedHistoryBuffer<float> history(capacity);
        history.reserve(backfillCount + 1); // room for this sample too
        for (std::size_t j = 0; j < backfillCount; ++j)
        {
            history.push(std::numeric_limits<float>::quiet_NaN());
        }
        return history;
    };

    // Per-core slots for every core id seen (#1229).
    if (m_PerCoreHistory.size() < coreSlots)
    {
        pending.newCores.reserve(coreSlots - m_PerCoreHistory.size());
        while (m_PerCoreHistory.size() + pending.newCores.size() < coreSlots)
        {
            pending.newCores.push_back(makeBackfilled());
        }
        m_PerCoreHistory.reserve(coreSlots);
    }

    // Interfaces new this sample, the first entry of a repeated name only (as findInterface() finds).
    for (std::size_t i = 0; i < snap.networkInterfaces.size(); ++i)
    {
        const std::string& name = snap.networkInterfaces[i].name;
        if (findInterface(counters.networkInterfaces, m_InterfaceIndex, name) != &counters.networkInterfaces[i])
        {
            continue;
        }
        if (!m_PerInterfaceRxHistory.contains(name))
        {
            pending.newRx.emplace(name, makeBackfilled());
            pending.newTx.emplace(name, makeBackfilled());
        }
        if (!m_InterfaceLastSeenSeconds.contains(name))
        {
            pending.newLastSeen.emplace(name, nowSeconds);
        }
    }
    // Buckets for the staged entries, so moving their nodes in below cannot rehash.
    m_PerInterfaceRxHistory.reserve(m_PerInterfaceRxHistory.size() + pending.newRx.size());
    m_PerInterfaceTxHistory.reserve(m_PerInterfaceTxHistory.size() + pending.newTx.size());
    m_InterfaceLastSeenSeconds.reserve(m_InterfaceLastSeenSeconds.size() + pending.newLastSeen.size());

    // Room for this sample in every existing series.
    for (auto* history : {
             &m_CpuHistory,
             &m_CpuUserHistory,
             &m_CpuSystemHistory,
             &m_CpuIowaitHistory,
             &m_CpuIdleHistory,
             &m_MemoryHistory,
             &m_MemoryCachedHistory,
             &m_SwapHistory,
             &m_CompressionRatioHistory,
             &m_BatteryChargeHistory,
             &m_NetRxHistory,
             &m_NetTxHistory,
         })
    {
        history->reserve(1);
    }
    m_Timestamps.reserve(1);
    for (auto& [name, history] : m_PerInterfaceRxHistory)
    {
        history.reserve(1);
    }
    for (auto& [name, history] : m_PerInterfaceTxHistory)
    {
        history.reserve(1);
    }
    for (auto& coreHistory : m_PerCoreHistory)
    {
        coreHistory.reserve(1);
    }
}

// The calls below that could allocate in general (push, push_back, node insert) cannot here: each
// uses capacity stageHistoryAppend() reserved, which the checker can't see.
// NOLINTNEXTLINE(bugprone-exception-escape)
void SystemModel::commitHistoryAppend(PendingHistory& pending,
                                      const Platform::SystemCounters& counters,
                                      const SystemSnapshot& snap,
                                      double nowSeconds) noexcept
{
    // Everything below uses room stageHistoryAppend() reserved: vector capacity, hash buckets, and a
    // slot per series. Nothing allocates, so nothing throws, and every series advances together.
    constexpr float NO_READING = std::numeric_limits<float>::quiet_NaN();

    // Adopt the staged series: moved in (noexcept), map nodes spliced in without allocating.
    for (auto& core : pending.newCores)
    {
        m_PerCoreHistory.push_back(std::move(core));
    }
    while (!pending.newRx.empty())
    {
        m_PerInterfaceRxHistory.insert(pending.newRx.extract(pending.newRx.begin()));
    }
    while (!pending.newTx.empty())
    {
        m_PerInterfaceTxHistory.insert(pending.newTx.extract(pending.newTx.begin()));
    }
    while (!pending.newLastSeen.empty())
    {
        m_InterfaceLastSeenSeconds.insert(pending.newLastSeen.extract(pending.newLastSeen.begin()));
    }

    m_CpuHistory.push(Numeric::clampPercentToFloat(snap.cpuTotal.totalPercent));
    m_CpuUserHistory.push(Numeric::clampPercentToFloat(snap.cpuTotal.userPercent));
    m_CpuSystemHistory.push(Numeric::clampPercentToFloat(snap.cpuTotal.systemPercent));
    m_CpuIowaitHistory.push(Numeric::clampPercentToFloat(snap.cpuTotal.iowaitPercent));
    m_CpuIdleHistory.push(Numeric::clampPercentToFloat(snap.cpuTotal.idlePercent));
    m_MemoryHistory.push(Numeric::clampPercentToFloat(snap.memoryUsedPercent));
    m_MemoryCachedHistory.push(Numeric::clampPercentToFloat(snap.memoryCachedPercent));
    m_SwapHistory.push(Numeric::clampPercentToFloat(snap.swapUsedPercent));
    // Compressed swap's ratio (#3087): NaN, a gap, while nothing compressed is stored.
    m_CompressionRatioHistory.push(snap.compressionRatio > 0.0 ? static_cast<float>(snap.compressionRatio) : NO_READING);
    // Battery charge % (0-100), or NaN -- a gap, like every other unread value -- when there is no
    // battery or it gave no reading (the probe's -1). It used to be -1 here, which every reader had to
    // know to convert (#2159).
    m_BatteryChargeHistory.push(snap.power.chargePercent ? static_cast<float>(*snap.power.chargePercent) : NO_READING);
    m_NetRxHistory.push(pending.netRx);
    m_NetTxHistory.push(pending.netTx);

    // Per-interface history: this sample's rate for each interface present (the first entry of a
    // repeated name), and a NaN placeholder for a known interface absent from it, so every series
    // stays index-aligned with m_Timestamps. NaN, not 0: nothing was measured (#1015).
    // snap.networkInterfaces mirrors counters.networkInterfaces one for one, so the sorted index
    // answers "present this sample?" in O(log n), without allocating (#1415).
    for (std::size_t i = 0; i < snap.networkInterfaces.size(); ++i)
    {
        const std::string& name = snap.networkInterfaces[i].name;
        if (findInterface(counters.networkInterfaces, m_InterfaceIndex, name) != &counters.networkInterfaces[i])
        {
            continue;
        }
        const auto rx = m_PerInterfaceRxHistory.find(name);
        const auto tx = m_PerInterfaceTxHistory.find(name);
        const auto seen = m_InterfaceLastSeenSeconds.find(name);
        if (rx != m_PerInterfaceRxHistory.end() && tx != m_PerInterfaceTxHistory.end())
        {
            rx->second.push(pending.interfaceRx[i]);
            tx->second.push(pending.interfaceTx[i]);
        }
        if (seen != m_InterfaceLastSeenSeconds.end())
        {
            seen->second = nowSeconds;
        }
    }
    // Both maps always have the same key set (they are staged and adopted together).
    for (auto& [name, rxBuf] : m_PerInterfaceRxHistory)
    {
        if (findInterface(counters.networkInterfaces, m_InterfaceIndex, name) == nullptr)
        {
            rxBuf.push(NO_READING);
            if (const auto tx = m_PerInterfaceTxHistory.find(name); tx != m_PerInterfaceTxHistory.end())
            {
                tx->second.push(NO_READING);
            }
        }
    }

    // Prune interfaces absent for longer than the configured history window: by that point their
    // buffers hold nothing but the NaN padding just pushed above, so removing the entry changes
    // nothing observable (a fully NaN-padded buffer and a missing key both present as "no recent
    // data"), but retaining it forever would grow these maps without bound on a machine with
    // churning interfaces (#776). Matches trimHistory()'s own wall-clock cutoff below. Erases in
    // place rather than collecting stale names first, which would allocate.
    for (auto it = m_InterfaceLastSeenSeconds.begin(); it != m_InterfaceLastSeenSeconds.end();)
    {
        if ((nowSeconds - it->second) > m_MaxHistorySeconds)
        {
            m_PerInterfaceRxHistory.erase(it->first);
            m_PerInterfaceTxHistory.erase(it->first);
            it = m_InterfaceLastSeenSeconds.erase(it);
        }
        else
        {
            ++it;
        }
    }

    m_Timestamps.push(nowSeconds);

    // Advance each core id's series with its own reading; NaN (a gap, not a fake 0%) for a core id
    // with no reading this sample, such as an offlined core (#1146, #1229).
    for (std::size_t i = 0; i < m_PerCoreHistory.size(); ++i)
    {
        const bool hasReading = i < snap.cpuPerCore.size() && !std::isnan(snap.cpuPerCore[i].totalPercent);
        m_PerCoreHistory[i].push(hasReading ? Numeric::clampPercentToFloat(snap.cpuPerCore[i].totalPercent) : NO_READING);
    }

    trimHistory(nowSeconds);
}

double SystemModel::maxHistorySeconds() const
{
    const SharedLock lock(m_Mutex);
    return m_MaxHistorySeconds;
}

void SystemModel::setMaxHistorySeconds(double seconds)
{
    const std::scoped_lock writerLock(m_WriterMutex);
    {
        const std::scoped_lock lock(m_Mutex);
        m_MaxHistorySeconds = Domain::Sampling::clampHistorySeconds(seconds);
        applyHistoryCapacity();

        if (!m_Timestamps.empty())
        {
            trimHistory(m_Timestamps.latest());
        }
    }
    // Republish the trimmed history now rather than at the next sample, which can be several
    // seconds away while sampling is throttled: until then the charts kept the old window's data,
    // scale and peaks (#1145). Nothing is published before the first sample.
    if (m_PublicationVersion != 0)
    {
        publish();
    }
}

void SystemModel::setMaxSaneNetworkRate(double bytesPerSecond) noexcept
{
    m_MaxSaneNetworkRateBps.store(Sampling::clampMaxSaneRateBps(bytesPerSecond), std::memory_order_relaxed);
}

void SystemModel::refresh()
{
    if (!m_Probe)
    {
        return;
    }

    const auto counters = m_Probe->read();
    // Stamped as soon as the counters are read, as StorageModel does: the power read below has
    // its own, variable latency (sysfs, WMI), which would otherwise jitter the rate interval (#1144).
    const double nowSeconds = std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();

    // Also read power data if probe is available (outside mutex - it's I/O). Applied to
    // the snapshot inside updateFromCountersLocked() below, under the same lock as the
    // counter-derived fields, so a reader never observes this cycle's power paired with
    // the previous cycle's CPU/memory/network data.
    std::optional<PowerStatus> powerStatus;
    if (m_PowerProbe)
    {
        const Platform::PowerCounters power = m_PowerProbe->read();
        // A battery inserted or removed since the last read changes what the probe offers (#2380). Read
        // and used on this thread only.
        m_PowerCapabilities = m_PowerProbe->capabilities();
        powerStatus = computePowerStatus(power);
    }

    updateFromCountersLocked(counters, nowSeconds, powerStatus);
}

void SystemModel::updateFromCounters(const Platform::SystemCounters& counters)
{
    const double nowSeconds = std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
    updateFromCounters(counters, nowSeconds);
}

void SystemModel::updateFromCounters(const Platform::SystemCounters& counters, double nowSeconds)
{
    updateFromCountersLocked(counters, nowSeconds, std::nullopt);
}

void SystemModel::updateFromCounterSeries(const CounterSeriesSource& next)
{
    // The whole series is one write (#868): no other writer interleaves, its samples mutate the state
    // under the exclusive lock, and its single publish is built under a shared lock and committed
    // through the publication slot after the last of them.
    const std::scoped_lock writerLock(m_WriterMutex);
    Platform::SystemCounters counters;
    double nowSeconds = 0.0;
    bool applied = false;
    {
        const std::scoped_lock lock(m_Mutex);
        while (next(counters, nowSeconds))
        {
            // Against the previous reading, not the history: after a lone seed reading the history is
            // still empty, but a reading at or before it would give a zero or negative interval.
            if (m_HasPrevious && nowSeconds <= m_PrevTimestamp)
            {
                continue;
            }
            // As in updateFromCountersLocked(): copy the next baseline before committing anything, then
            // make counters and their interface index the previous pair by non-throwing swaps (#1415).
            Platform::SystemCounters nextPrevious = counters;
            computeSnapshot(counters, nowSeconds);
            std::swap(m_PrevCounters, nextPrevious);
            std::swap(m_PrevInterfaceIndex, m_InterfaceIndex);
            m_HasPrevious = true;
            applied = true;
        }
    }
    if (applied)
    {
        ++m_SampleVersion;
        publish();
    }
}

void SystemModel::updateFromCountersLocked(const Platform::SystemCounters& counters,
                                           double nowSeconds,
                                           const std::optional<PowerStatus>& powerStatus)
{
    // The next delta baseline is copied up front, outside every lock, and committed below together
    // with its interface index by non-throwing swaps. Assigning m_PrevCounters in place could throw
    // (std::bad_alloc) part way through -- interface names or the whole interface vector replaced
    // and the rest not -- leaving m_PrevInterfaceIndex sorted for the old counters, so the next
    // sample's lookups would use wrong or out-of-range positions (#1415 review). Build first, commit
    // last: a throw anywhere before the swaps leaves the previous pair untouched and consistent.
    static_assert(std::is_nothrow_swappable_v<Platform::SystemCounters>);
    static_assert(std::is_nothrow_swappable_v<std::vector<std::size_t>>);
    Platform::SystemCounters nextPrevious = counters;

    const std::scoped_lock writerLock(m_WriterMutex);
    {
        const std::scoped_lock lock(m_Mutex);
        computeSnapshot(counters, nowSeconds, powerStatus);
        // computeSnapshot() indexed these counters' interfaces; counters and index become the
        // previous pair together, without throwing.
        std::swap(m_PrevCounters, nextPrevious);
        std::swap(m_PrevInterfaceIndex, m_InterfaceIndex);
        m_HasPrevious = true;
    }
    ++m_SampleVersion;
    // Outside the exclusive lock: the history copies take a shared lock only (#868).
    publish();
}

SystemSnapshot SystemModel::snapshot() const
{
    const SharedLock lock(m_Mutex);
    return m_Snapshot;
}

std::shared_ptr<const SystemPublication> SystemModel::publication() const noexcept
{
    return m_Publication.load();
}

std::uint64_t SystemModel::publicationVersion() const noexcept
{
    return m_Publication.version();
}

void SystemModel::publish()
{
    // Build contents first, commit validity keys last: the version comes from a local candidate and
    // m_PublicationVersion only advances once the generation is committed, so a throw while building
    // (std::bad_alloc from the per-core vector or interface maps) leaves the published generation, its
    // version and m_PublicationVersion consistent. The histories are shared, not copied (#1412): each
    // series is one view of its append-only buffer, so this is O(series) whatever the history length.
    // It runs under a shared lock: snapshot() still reads alongside, and
    // publication() doesn't take m_Mutex at all (#868). Nothing else can write this state meanwhile;
    // the caller holds m_WriterMutex.
    auto publication = std::make_shared<SystemPublication>();
    {
        const SharedLock stateLock(m_Mutex);
        publication->version = m_PublicationVersion + 1;
        publication->sampleVersion = m_SampleVersion;
        publication->snapshot = m_Snapshot;
        publication->timestamps = m_Timestamps.view();
        publication->cpuHistory = m_CpuHistory.view();
        publication->cpuUserHistory = m_CpuUserHistory.view();
        publication->cpuSystemHistory = m_CpuSystemHistory.view();
        publication->cpuIowaitHistory = m_CpuIowaitHistory.view();
        publication->cpuIdleHistory = m_CpuIdleHistory.view();
        publication->memoryHistory = m_MemoryHistory.view();
        publication->memoryCachedHistory = m_MemoryCachedHistory.view();
        publication->swapHistory = m_SwapHistory.view();
        publication->compressionRatioHistory = m_CompressionRatioHistory.view();
        publication->batteryChargeHistory = m_BatteryChargeHistory.view();
        publication->netRxHistory = m_NetRxHistory.view();
        publication->netTxHistory = m_NetTxHistory.view();
        publication->perCoreHistory.reserve(m_PerCoreHistory.size());
        for (const auto& history : m_PerCoreHistory)
        {
            publication->perCoreHistory.push_back(history.view());
        }
        publication->perInterfaceRxHistory.reserve(m_PerInterfaceRxHistory.size());
        for (const auto& [name, history] : m_PerInterfaceRxHistory)
        {
            publication->perInterfaceRxHistory.emplace(name, history.view());
        }
        publication->perInterfaceTxHistory.reserve(m_PerInterfaceTxHistory.size());
        for (const auto& [name, history] : m_PerInterfaceTxHistory)
        {
            publication->perInterfaceTxHistory.emplace(name, history.view());
        }
    }
    const std::uint64_t version = publication->version;
    m_Publication.commit(std::move(publication));
    m_PublicationVersion = version;
}

Platform::SystemCapabilities SystemModel::capabilities() const
{
    // By value, under the shared lock: setProbes() can write it from the sampler thread while the UI
    // reads it (#2731).
    const SharedLock lock(m_Mutex);
    return m_Capabilities;
}

void SystemModel::computeSnapshot(const Platform::SystemCounters& counters,
                                  double nowSeconds,
                                  const std::optional<PowerStatus>& powerStatus)
{
    SystemSnapshot snap;

    // Core count: the cores reported this sample, not counting an implausible id coreSlotCount()
    // drops, so the UI never shows a core that has no slot (#1229).
    snap.coreCount = static_cast<int>(
        std::ranges::count_if(counters.cpuPerCore, [](const Platform::CpuCounters& core) { return core.coreId < MAX_CORE_SLOTS; }));

    // The core ids seen this session: only these get a chart, not every slot up to the highest id
    // (#1262). Never pruned, so a CPU that goes offline keeps its chart, with a gap (#1229).
    // Built in the snapshot and committed with it at the end (#1412).
    snap.seenCoreIds = m_SeenCoreIds;
    for (const auto& core : counters.cpuPerCore)
    {
        if (core.coreId >= MAX_CORE_SLOTS)
        {
            continue;
        }
        if (const auto at = std::ranges::lower_bound(snap.seenCoreIds, core.coreId); at == snap.seenCoreIds.end() || *at != core.coreId)
        {
            snap.seenCoreIds.insert(at, core.coreId);
        }
    }

    // Memory (always available)
    snap.memoryTotalBytes = counters.memory.totalBytes;
    snap.memoryAvailableBytes = counters.memory.availableBytes;
    snap.memoryCachedBytes = counters.memory.cachedBytes;
    snap.memoryBuffersBytes = counters.memory.buffersBytes;

    // Used = total - available (MemAvailable accounts for cache/buffers that can be freed). A
    // MemAvailable of 0 is memory exhausted, not missing, so only a kernel without it takes the
    // legacy formula. Both subtractions saturate at 0: a container (LXCFS) can report available
    // above total, which wrapped to about 16 EiB used (#1143).
    const auto saturatingSub = [](std::uint64_t a, std::uint64_t b) -> std::uint64_t
    {
        return (a > b) ? a - b : 0;
    };
    if (counters.memory.hasAvailableBytes)
    {
        snap.memoryUsedBytes = saturatingSub(counters.memory.totalBytes, counters.memory.availableBytes);
    }
    else
    {
        // Subtract each part in turn: summing them first could wrap (#1232 review).
        snap.memoryUsedBytes =
            saturatingSub(saturatingSub(saturatingSub(counters.memory.totalBytes, counters.memory.freeBytes), counters.memory.cachedBytes),
                          counters.memory.buffersBytes);
    }

    // Memory percentage
    if (counters.memory.totalBytes > 0)
    {
        const double totalBytes = Numeric::toDouble(counters.memory.totalBytes);
        snap.memoryUsedPercent = 100.0 * (Numeric::toDouble(snap.memoryUsedBytes) / totalBytes);
        snap.memoryCachedPercent = 100.0 * (Numeric::toDouble(snap.memoryCachedBytes) / totalBytes);
    }

    // Swap
    snap.swapTotalBytes = counters.memory.swapTotalBytes;
    // Guarded: a probe reporting more free than total must read as 0 used, not wrap to ~2^64
    // (the Windows probe once did exactly that, pinning swap at 100 %, #1026).
    snap.swapUsedBytes = (counters.memory.swapFreeBytes < counters.memory.swapTotalBytes)
                           ? (counters.memory.swapTotalBytes - counters.memory.swapFreeBytes)
                           : 0;
    if (counters.memory.swapTotalBytes > 0)
    {
        const double totalSwapBytes = Numeric::toDouble(counters.memory.swapTotalBytes);
        snap.swapUsedPercent = 100.0 * (Numeric::toDouble(snap.swapUsedBytes) / totalSwapBytes);
    }

    // Commit charge (#1627): only when the probe supports it and read it this sample. A limit of 0
    // has no percentage to show, so it reads as not available too.
    if (m_Capabilities.hasCommitCharge && counters.memory.hasCommitCharge && counters.memory.commitLimitBytes > 0)
    {
        snap.hasCommitCharge = true;
        snap.commitChargeBytes = counters.memory.commitChargeBytes;
        snap.commitLimitBytes = counters.memory.commitLimitBytes;
        snap.commitPeakBytes = counters.memory.commitPeakBytes;
    }

    // Compressed swap (#3087)
    snap.hasZram = counters.memory.hasZram;
    snap.zramOriginalBytes = counters.memory.zramOriginalBytes;
    snap.zramCompressedBytes = counters.memory.zramCompressedBytes;
    snap.zramMemoryUsedBytes = counters.memory.zramMemoryUsedBytes;
    snap.hasZswap = counters.memory.hasZswap;
    snap.zswapOriginalBytes = counters.memory.zswapOriginalBytes;
    snap.zswapCompressedBytes = counters.memory.zswapCompressedBytes;
    snap.compressionRatio = compressionRatio(snap);
    // Compressed memory (#3363, Windows): a size only, no ratio
    snap.hasMemoryCompression = counters.memory.hasMemoryCompression;
    snap.memoryCompressionBytes = counters.memory.hasMemoryCompression ? counters.memory.memoryCompressionBytes : 0;

    // Uptime
    snap.uptimeSeconds = counters.uptimeSeconds;

    // Static info
    snap.hostname = counters.hostname;
    snap.cpuModel = counters.cpuModel;
    snap.cpuDetails = counters.cpuDetails;

    // Load average and CPU frequency
    snap.loadAvg1 = counters.loadAvg1;
    snap.loadAvg5 = counters.loadAvg5;
    snap.loadAvg15 = counters.loadAvg15;
    snap.cpuPressure = counters.cpuPressure;
    snap.memoryPressure = counters.memoryPressure;
    snap.ioPressure = counters.ioPressure;
    snap.cpuFreqMHz = counters.cpuFreqMHz;

    // Per-interface network - always populate metadata, compute rates only with previous data
    double timeDelta = m_HasPrevious ? (nowSeconds - m_PrevTimestamp) : 0.0;

    // Suppress delta-based rates for implausibly short intervals to prevent
    // large startup rate spikes (e.g. from the immediate first background poll)
    if (m_HasPrevious && timeDelta < Sampling::MIN_ELAPSED_FOR_RATES_SECONDS)
    {
        timeDelta = 0.0;
    }

    // A rate above the configured ceiling ([metrics] max_sane_rate_bps) is a counter glitch -- a
    // driver reset, a reinitialised or re-registered counter -- not traffic: it reads 0 here and is
    // a gap in the history, so one bogus sample can't blow out the chart's scale (#1291).
    const double maxSaneRate = m_MaxSaneNetworkRateBps.load(std::memory_order_relaxed);
    struct RateGap
    {
        bool rx = false;
        bool tx = false;
    };
    RateGap totalGap;
    const auto saneRate = [maxSaneRate](double rate, bool& gap)
    {
        gap = rate > maxSaneRate;
        return gap ? 0.0 : rate;
    };

    // Name lookups into this sample's interfaces and the previous sample's go through sorted
    // indexes, not linear scans: container hosts run hundreds of veth/bridge interfaces, and a scan
    // per interface made each sample quadratic in their number (#1415). The previous sample's index
    // is this one's, kept from the last call (see updateFromCountersLocked()).
    buildInterfaceIndex(counters.networkInterfaces, m_InterfaceIndex);

    snap.networkInterfaces.reserve(counters.networkInterfaces.size());
    for (const auto& iface : counters.networkInterfaces)
    {
        RateGap gap; // set by saneRate(); the rate status below carries it on
        SystemSnapshot::InterfaceSnapshot ifaceSnap;
        ifaceSnap.name = iface.name;
        ifaceSnap.displayName = iface.displayName;
        ifaceSnap.isUp = iface.isUp;
        ifaceSnap.linkSpeedMbps = iface.linkSpeedMbps;
        ifaceSnap.isVirtual = iface.isVirtual;
        ifaceSnap.isVirtualKnown = iface.isVirtualKnown;
        ifaceSnap.kind = iface.kind;

        // Compute rates only if we have previous data and positive time delta. A rate that isn't
        // computed stays 0, and its status says why, so the UI can tell it from a measured 0 (#1375).
        ifaceSnap.rxRateStatus = InterfaceRateStatus::NotYetSampled;
        ifaceSnap.txRateStatus = InterfaceRateStatus::NotYetSampled;
        if (m_HasPrevious && timeDelta > 0.0)
        {
            const auto* prevIface = findPreviousInterface(iface.name);
            if (prevIface != nullptr)
            {
                const auto rateStatus = [](bool counterAdvanced, bool aboveCeiling)
                {
                    if (!counterAdvanced)
                    {
                        return InterfaceRateStatus::CounterReset;
                    }
                    return aboveCeiling ? InterfaceRateStatus::AboveCeiling : InterfaceRateStatus::Measured;
                };
                if (iface.rxBytes >= prevIface->rxBytes)
                {
                    ifaceSnap.rxBytesPerSec = saneRate(Numeric::counterRate(iface.rxBytes, prevIface->rxBytes, timeDelta), gap.rx);
                }
                if (iface.txBytes >= prevIface->txBytes)
                {
                    ifaceSnap.txBytesPerSec = saneRate(Numeric::counterRate(iface.txBytes, prevIface->txBytes, timeDelta), gap.tx);
                }
                ifaceSnap.rxRateStatus = rateStatus(iface.rxBytes >= prevIface->rxBytes, gap.rx);
                ifaceSnap.txRateStatus = rateStatus(iface.txBytes >= prevIface->txBytes, gap.tx);
            }
        }

        snap.networkInterfaces.push_back(std::move(ifaceSnap));
    }

    // CPU usage (requires previous sample for delta)
    std::size_t coreSlots = 0;
    if (m_HasPrevious)
    {
        // Total CPU
        snap.cpuTotal = computeCpuUsage(counters.cpuTotal, m_PrevCounters.cpuTotal);

        // Per-core CPU, matched by core id (the Linux cpuN), never by list position. The kernel
        // lists online CPUs only, so with cpu2 offline cpu3 is third in the list: matching by
        // position diffed cpu3 against the previous sample's cpu2 and charted every later core
        // under the wrong label (#1229). Slots are indexed by core id; a core missing from either
        // sample has no delta and keeps the NaN "no reading" slot.
        const std::size_t slotCount = std::max(coreSlotCount(counters.cpuPerCore), coreSlotCount(m_PrevCounters.cpuPerCore));

        std::vector<const Platform::CpuCounters*> previousById(slotCount, nullptr);
        for (const auto& core : m_PrevCounters.cpuPerCore)
        {
            if (core.coreId < slotCount && previousById[core.coreId] == nullptr)
            {
                previousById[core.coreId] = &core;
            }
        }

        snap.cpuPerCore.assign(slotCount, noCpuReading());
        for (const auto& core : counters.cpuPerCore)
        {
            if (core.coreId >= slotCount)
            {
                continue;
            }
            const Platform::CpuCounters* previous = previousById[core.coreId];
            // Skip a core with no previous sample, and a repeated id (the first entry wins).
            if (previous == nullptr || !std::isnan(snap.cpuPerCore[core.coreId].totalPercent))
            {
                continue;
            }
            snap.cpuPerCore[core.coreId] = computeCpuUsage(core, *previous);
        }

        // Per-core history grows to cover every core id seen; the new slots are staged with the
        // rest of this sample's history append below.
        coreSlots = slotCount;

        // Total network rate is the sum of the per-interface rates computed above, not the change in
        // the summed lifetime counters. With the summed counters, an interface appearing (a VPN
        // connecting, WSL starting a vEthernet adapter) delivered its whole lifetime byte count in
        // one sample -- single-sample spikes of 50-110 MB/s on an idle Wi-Fi link that then pinned
        // the axis for the history window -- and one disappearing read as a counter rollback, 0
        // (#1030). Per interface, a new one has no rate until its second sample. The aggregate
        // counters remain the fallback for a probe that reports no per-interface data.
        // Virtual interfaces (bridges, veth, VPN tunnels) are left out: their traffic also crosses a
        // hardware interface, and counting both doubled the Total on machines running Docker, WSL or
        // a VPN (#1106). If every interface is virtual (inside a container) they all count.
        if (timeDelta > 0.0 && !snap.networkInterfaces.empty())
        {
            const bool anyHardware =
                std::ranges::any_of(snap.networkInterfaces, [](const auto& ifaceSnap) { return !ifaceSnap.isVirtual; });
            // A Total missing a counted interface's dropped sample -- a glitch above the ceiling, or a
            // counter that went backwards -- isn't a measurement either (#1291, #2129). A counted
            // interface new this sample doesn't make it one: it wasn't in the previous Total, so the
            // sum of the others is still one, as StorageModel's totals are (totalsMeasured). A Total
            // with no counted interface measured at all is no reading, not 0.
            const auto dropped = [](InterfaceRateStatus status)
            {
                return status == InterfaceRateStatus::CounterReset || status == InterfaceRateStatus::AboveCeiling;
            };
            bool anyMeasuredRx = false;
            bool anyMeasuredTx = false;
            for (const auto& ifaceSnap : snap.networkInterfaces)
            {
                if (anyHardware && ifaceSnap.isVirtual)
                {
                    continue;
                }
                snap.netRxBytesPerSec += ifaceSnap.rxBytesPerSec;
                snap.netTxBytesPerSec += ifaceSnap.txBytesPerSec;
                totalGap.rx = totalGap.rx || dropped(ifaceSnap.rxRateStatus);
                totalGap.tx = totalGap.tx || dropped(ifaceSnap.txRateStatus);
                anyMeasuredRx = anyMeasuredRx || ifaceSnap.rxRateStatus == InterfaceRateStatus::Measured;
                anyMeasuredTx = anyMeasuredTx || ifaceSnap.txRateStatus == InterfaceRateStatus::Measured;
            }
            totalGap.rx = totalGap.rx || !anyMeasuredRx;
            totalGap.tx = totalGap.tx || !anyMeasuredTx;
        }
        else if (timeDelta > 0.0)
        {
            // Only compute if counters increased; one that went backwards (overflow/restart) is a gap
            // in the history, not a 0 (#2129). The next sample rates from this one's counters.
            if (counters.netRxBytes >= m_PrevCounters.netRxBytes)
            {
                snap.netRxBytesPerSec =
                    saneRate(Numeric::counterRate(counters.netRxBytes, m_PrevCounters.netRxBytes, timeDelta), totalGap.rx);
            }
            else
            {
                totalGap.rx = true;
            }
            if (counters.netTxBytes >= m_PrevCounters.netTxBytes)
            {
                snap.netTxBytesPerSec =
                    saneRate(Numeric::counterRate(counters.netTxBytes, m_PrevCounters.netTxBytes, timeDelta), totalGap.tx);
            }
            else
            {
                totalGap.tx = true;
            }
        }
        else
        {
            // Too short an interval to rate (MIN_ELAPSED_FOR_RATES_SECONDS): nothing was measured (#2129).
            totalGap.rx = true;
            totalGap.tx = true;
        }
    }

    // The power status is read separately, in refresh(): this cycle's reading if there is one, else
    // the last one.
    snap.power = powerStatus.value_or(m_Snapshot.power);

    // NUMA nodes (#3088): after the per-core figures, which give each node's CPU use
    if (m_Capabilities.hasNumaNodes)
    {
        snap.numaNodes = numaNodeSnapshots(counters.numaNodes, snap.cpuPerCore, m_Capabilities.hasNumaNodeTotals);
        snap.numaNodeTotalsKnown = m_Capabilities.hasNumaNodeTotals;
    }

    // Update history (only after we have valid deltas). Staged first -- everything that allocates,
    // so a std::bad_alloc leaves the model untouched -- then committed without throwing, so every
    // series advances together or none does (#1412).
    PendingHistory pending;
    if (m_HasPrevious)
    {
        // A rate that wasn't measured is a gap (NaN) in the history, not the 0 the snapshot shows:
        // a glitch above the ceiling (#1291), and an interface's first sample or a counter that went
        // backwards, whose rate status says so (#1375, #2129). Only a Measured rate is a point.
        const auto historyRate = [](double rate, bool gap)
        {
            return gap ? std::numeric_limits<float>::quiet_NaN() : static_cast<float>(rate);
        };
        pending.netRx = historyRate(snap.netRxBytesPerSec, totalGap.rx);
        pending.netTx = historyRate(snap.netTxBytesPerSec, totalGap.tx);
        pending.interfaceRx.reserve(snap.networkInterfaces.size());
        pending.interfaceTx.reserve(snap.networkInterfaces.size());
        for (const auto& ifaceSnap : snap.networkInterfaces)
        {
            pending.interfaceRx.push_back(historyRate(ifaceSnap.rxBytesPerSec, ifaceSnap.rxRateStatus != InterfaceRateStatus::Measured));
            pending.interfaceTx.push_back(historyRate(ifaceSnap.txBytesPerSec, ifaceSnap.txRateStatus != InterfaceRateStatus::Measured));
        }
        stageHistoryAppend(pending, counters, snap, coreSlots, nowSeconds);
    }

    std::vector<std::size_t> seenCoreIds = snap.seenCoreIds; // the model's copy, swapped in below

    // Commit: nothing below throws.
    if (m_HasPrevious)
    {
        commitHistoryAppend(pending, counters, snap, nowSeconds);
    }
    static_assert(std::is_nothrow_move_assignable_v<SystemSnapshot>);
    m_SeenCoreIds.swap(seenCoreIds);
    m_Snapshot = std::move(snap);
    m_PrevTimestamp = nowSeconds;
}

CpuUsage SystemModel::computeCpuUsage(const Platform::CpuCounters& current, const Platform::CpuCounters& previous)
{
    CpuUsage usage;

    // counterDelta() clamps to 0 instead of wrapping if a field regresses (a transiently stale
    // counter, a probe restarting its counts, etc.) - without it, an unsigned underflow here would
    // silently pin the reported percentage at 100%. The denominator is the sum of the same guarded
    // per-field deltas (guest excluded, as in total()), so a regressed field counts as 0 in both the
    // numerators and the denominator, rather than also cancelling other fields' growth (#1157).
    const auto fieldDelta = [&current, &previous](std::uint64_t Platform::CpuCounters::* field)
    {
        return Numeric::counterDelta(current.*field, previous.*field);
    };
    const std::uint64_t totalDelta = fieldDelta(&Platform::CpuCounters::user) + fieldDelta(&Platform::CpuCounters::nice) +
                                     fieldDelta(&Platform::CpuCounters::system) + fieldDelta(&Platform::CpuCounters::idle) +
                                     fieldDelta(&Platform::CpuCounters::iowait) + fieldDelta(&Platform::CpuCounters::irq) +
                                     fieldDelta(&Platform::CpuCounters::softirq) + fieldDelta(&Platform::CpuCounters::steal);
    if (totalDelta == 0)
    {
        // No CPU time passed (a stalled or failing probe repeating its counters): no reading, a gap,
        // not 0% busy (#2534)
        return noCpuReading();
    }

    const double totalDeltaDouble = Numeric::toDouble(totalDelta);

    const auto percent = [totalDeltaDouble](std::uint64_t curr, std::uint64_t prev) -> double
    {
        const std::uint64_t delta = Numeric::counterDelta(curr, prev);
        return 100.0 * (Numeric::toDouble(delta) / totalDeltaDouble);
    };

    usage.userPercent =
        100.0 * (Numeric::toDouble(fieldDelta(&Platform::CpuCounters::user) + fieldDelta(&Platform::CpuCounters::nice)) / totalDeltaDouble);
    usage.systemPercent = percent(current.system, previous.system);
    usage.idlePercent = percent(current.idle, previous.idle);
    usage.iowaitPercent = percent(current.iowait, previous.iowait);
    usage.stealPercent = percent(current.steal, previous.steal);

    // Total = 100% - (idle + iowait). iowait is idle time spent waiting on I/O: shown as its own
    // breakdown band, but not busy, which also matches Windows, where that time is plain idle
    // (#1157). Built from the two rollback-guarded percentages, not from one delta of their sum: a
    // regressing iowait would otherwise cancel real idle growth and report the core 100% busy.
    usage.totalPercent = 100.0 - (usage.idlePercent + usage.iowaitPercent);

    // Clamp to valid range
    usage.totalPercent = std::clamp(usage.totalPercent, 0.0, 100.0);
    usage.userPercent = std::clamp(usage.userPercent, 0.0, 100.0);
    usage.systemPercent = std::clamp(usage.systemPercent, 0.0, 100.0);
    usage.idlePercent = std::clamp(usage.idlePercent, 0.0, 100.0);
    usage.iowaitPercent = std::clamp(usage.iowaitPercent, 0.0, 100.0);
    usage.stealPercent = std::clamp(usage.stealPercent, 0.0, 100.0);

    return usage;
}

PowerStatus SystemModel::computePowerStatus(const Platform::PowerCounters& counters) const
{
    PowerStatus status;

    // A probe can offer a battery whose reading says none is in: an empty bay the driver still lists,
    // or a battery removed after start. That reads as no battery, not as one at -1% (#2408).
    status.hasBattery = m_PowerCapabilities.hasBattery && counters.state != Platform::BatteryState::NotPresent;
    // Before the no-battery return: on a battery-less machine isOnAc is still the adapter's report
    // (#1109), which consumers need.
    status.isOnAc = counters.isOnAc;

    if (!status.hasBattery)
    {
        return status;
    }

    // The probe's counters mark a value they don't have as -1 (a percentage) or 0 (a time); a snapshot has none
    const auto percent = [](int value)
    {
        return value >= 0 ? std::optional(value) : std::nullopt;
    };
    const auto seconds = [](std::uint64_t value)
    {
        return value > 0 ? std::optional(value) : std::nullopt;
    };
    // The probe's computed time, when the reading it came from passes the shared check
    const auto computeValidTime = [&seconds](std::uint64_t value, BatteryTimeKind kind, const BatteryTimeInputs& inputs)
    {
        return computeBatteryTimeSec(kind, inputs).has_value() ? seconds(value) : std::nullopt;
    };

    // Basic state
    status.isCharging = (counters.state == Platform::BatteryState::Charging);
    status.isDischarging = (counters.state == Platform::BatteryState::Discharging);
    status.isFull = (counters.state == Platform::BatteryState::Full);
    status.isNotCharging = (counters.state == Platform::BatteryState::NotCharging);

    // Charge percentage
    status.chargePercent = percent(counters.chargePercent);

    // The live rate, charge and voltage
    if (counters.gaveRate)
    {
        status.powerWatts = counters.powerNowW;
        status.rateDirectionKnown = counters.rateDirectionKnown;
    }
    status.reportsRate = m_PowerCapabilities.hasPowerRate;
    status.reportsRemaining = m_PowerCapabilities.hasChargeCapacity;
    status.reportsVoltage = m_PowerCapabilities.hasVoltage;
    if (counters.gaveCharge)
    {
        status.remainingWh = counters.chargeNowWh;
    }
    if (status.reportsVoltage && counters.voltageNowMv > 0)
    {
        status.voltageV = Numeric::toDouble(counters.voltageNowMv) / 1000.0;
        status.voltageBattery = counters.voltageBattery;
    }

    // Health percentage
    status.healthPercent = percent(counters.healthPercent);

    // Time estimates
    // A time the probe worked out from the charge and the rate holds only while that reading was whole (#5315); one the
    // OS gave is kept as it is. Time to full is re-checked against the capacity the probe worked it out with, every
    // battery's, not chargeFullWh's display sum, which can leave a pack out and be less than the charge.
    const BatteryTimeInputs timeInputs{
        .gaveCharge = counters.gaveCharge,
        .gaveRate = counters.gaveRate,
        .rateDirectionKnown = counters.rateDirectionKnown,
        .chargeNowWh = counters.chargeNowWh,
        .chargeFullWh = counters.timeToFullCapacityWh,
        .powerNowW = counters.powerNowW,
    };
    status.timeToEmptySec = counters.timeToEmptyComputed ? computeValidTime(counters.timeToEmptySec, BatteryTimeKind::ToEmpty, timeInputs)
                                                         : seconds(counters.timeToEmptySec);
    status.timeToFullSec = counters.timeToFullComputed ? computeValidTime(counters.timeToFullSec, BatteryTimeKind::ToFull, timeInputs)
                                                       : seconds(counters.timeToFullSec);

    // Battery details
    status.technology = counters.technology;
    status.model = counters.model;
    status.manufacturer = counters.manufacturer;
    status.reportsCapacity = m_PowerCapabilities.hasDesignCapacity;
    status.reportsCycleCount = m_PowerCapabilities.hasCycleCount;
    status.reportsTechnology = m_PowerCapabilities.hasTechnology;
    if (status.reportsCapacity)
    {
        status.designCapacityWh = counters.chargeDesignWh;
        status.fullChargeCapacityWh = counters.chargeFullWh;
    }
    if (status.reportsCycleCount)
    {
        status.cycleCount = counters.cycleCount;
    }

    return status;
}

const Platform::SystemCounters::InterfaceCounters* SystemModel::findPreviousInterface(const std::string& name) const
{
    return findInterface(m_PrevCounters.networkInterfaces, m_PrevInterfaceIndex, name);
}

} // namespace Domain
