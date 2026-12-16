#include "Platform/Windows/PDHGPUProbe.h"

#include "Platform/GPUTypes.h"
#include "Platform/Windows/PDHGPUProbeImpl.h"
#include "Platform/Windows/PerfProviderApartment.h"

#include <spdlog/spdlog.h>

#include <memory>
#include <utility>

// Windows headers
// clang-format off
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <pdh.h>
#include <pdhmsg.h>  // PDH_MORE_DATA, PDH_CSTATUS_NEW_DATA, etc.
// clang-format on

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace Platform
{

using PDHGPUProbeImplDetail::addEngineUtilization;
using PDHGPUProbeImplDetail::busiestEngineUtilization;

namespace
{

/// Whether a formatted counter item holds a value (PDH_CSTATUS_NEW_DATA is a good status too).
[[nodiscard]] bool isReadable(const PDH_FMT_COUNTERVALUE_ITEM_W& item) noexcept
{
    return item.FmtValue.CStatus == ERROR_SUCCESS || item.FmtValue.CStatus == PDH_CSTATUS_NEW_DATA;
}

} // namespace

PDHGPUProbe::PDHGPUProbe() : m_Impl(std::make_unique<Impl>())
{
    m_Impl->initialize();
    // Initialising connected PDH, which may have loaded perf providers holding COM objects (#1898).
    Windows::keepComForPerfProviders();
}

PDHGPUProbe::PDHGPUProbe(std::unique_ptr<Impl> impl) : m_Impl(std::move(impl))
{}

// Impl's own destructor calls shutdown(); the unique_ptr<Impl> member destructor below
// (implicit) is the single teardown point, so no explicit shutdown() call is needed here.
PDHGPUProbe::~PDHGPUProbe() = default;

PDHGPUProbe::PDHGPUProbe(PDHGPUProbe&&) noexcept = default;
PDHGPUProbe& PDHGPUProbe::operator=(PDHGPUProbe&&) noexcept = default;

bool PDHGPUProbe::isAvailable() const
{
    return m_Impl && m_Impl->initialized;
}

std::vector<ProcessGPUCounters> PDHGPUProbe::readProcessGPUCounters()
{
    if (!m_Impl || !m_Impl->initialized)
    {
        return {};
    }

    // Retry any counters that failed to add previously; bail out only if none
    // are active even after the retry.
    if (!m_Impl->ensureCounters())
    {
        // Nothing was read, so the adapter figures are unread: a gap, not the last reading repeated
        // as if fresh (#1166).
        m_Impl->clearAdapterReadings();
        // Cached results stand in only while recent; after that, no data rather than a frozen
        // repeat of an old reading (#1034).
        spdlog::debug("PDHGPUProbe: No counters active; returning recent cached results if any");
        return m_Impl->freshCachedResults();
    }

    // Collect query data BEFORE checking warm-up: the warm-up call's collect is the baseline sample
    // PDH needs before the next collect can produce rates. This is the read's only collect: the
    // adapter and per-process figures below all come from it (#5178).
    PDH_STATUS status = m_Impl->pdhCollectQueryData(m_Impl->query);
    if (status != ERROR_SUCCESS)
    {
        spdlog::debug("PDHGPUProbe: PdhCollectQueryData failed: 0x{:x}", static_cast<unsigned>(status));
        // The adapter figures are unread on every failed collect, however recent the per-process
        // cache: the previous reading published again would look fresh (#1166).
        m_Impl->clearAdapterReadings();
        // Cached results stand in only while recent; after that, no data rather than a frozen
        // repeat of an old reading (#1034).
        return m_Impl->freshCachedResults();
    }

    // Before any read, so no sample of this one holds an index from before a reset.
    m_Impl->resetParsedNamesIfOversized();
    readAdapterMemory();

    // Handle warm-up: the first collected sample cannot produce utilization values
    // because PDH needs two samples to compute deltas
    if (!m_Impl->warmedUp)
    {
        m_Impl->warmedUp = true;
        // No rates yet, so no adapter utilization: a gap, not 0% or a reading from before a
        // counter re-add (#1166).
        m_Impl->lastAdapterUtilization.clear();
        m_Impl->adapterUtilizationCurrent = false;
        spdlog::debug("PDHGPUProbe: Warm-up sample collected, returning recent cached results if any");
        // Cached results stand in during warm-up only while recent. Refreshing their timestamp here
        // made results from before a counter re-add count as fresh for another staleness window.
        return m_Impl->freshCachedResults();
    }

    // The "GPU Engine" array is formatted and walked once; the adapter and per-process figures are
    // both built from its samples.
    if (readEngineSamples())
    {
        aggregateAdapterUtilization();
    }
    else
    {
        // The array itself was not read: nothing is known about any adapter -- unread, a gap, not an
        // idle 0% (#1166).
        m_Impl->lastAdapterUtilization.clear();
        m_Impl->adapterUtilizationUnread.clear();
        m_Impl->adapterUtilizationCurrent = false;
    }
    readProcessMemorySamples();
    std::vector<ProcessGPUCounters> result = aggregateProcesses();

    m_Impl->pruneInstanceCache(); // the instances of processes that exited since (#3215)

    if (!result.empty())
    {
        spdlog::debug("PDHGPUProbe: Got {} per-process GPU entries (util + memory)", result.size());
        // Cache valid results for use during warm-up periods and for staleness checks
        m_Impl->lastValidResults = result;
        m_Impl->lastValidTimestamp = std::chrono::steady_clock::now();
    }

    return result;
}

bool PDHGPUProbe::readEngineSamples()
{
    auto& samples = m_Impl->engineSamples;
    samples.clear();
    DWORD itemCount = 0;
    auto* items = m_Impl->readCounterArray(m_Impl->utilizationCounter, PDH_FMT_DOUBLE | PDH_FMT_NOCAP100, itemCount);
    m_Impl->noteListed(m_Impl->utilizationPositional, itemCount);
    if (!m_Impl->lastArrayReadOk)
    {
        return false;
    }
    if (items == nullptr)
    {
        return true; // No instances: nothing is using any GPU
    }
    const std::span itemSpan{items, itemCount};
    for (std::size_t idx = 0; idx < itemSpan.size(); ++idx)
    {
        const auto& item = itemSpan[idx];
        const auto& inst = m_Impl->instanceForAt(item.szName, idx, m_Impl->utilizationPositional);
        if (!inst.valid || inst.pid <= 0)
        {
            continue;
        }
        const bool readable = isReadable(item);
        samples.push_back({
            .gpuId = inst.gpuId,
            .engineKey = inst.engineKey,
            .engineType = inst.engineType,
            .pid = inst.pid,
            .order = static_cast<std::uint32_t>(idx),
            // NOLINTNEXTLINE(cppcoreguidelines-pro-type-union-access) - PDH_FMT_DOUBLE selects doubleValue
            .utilization = readable ? item.FmtValue.doubleValue : 0.0,
            .readable = readable,
        });
    }
    return true;
}

void PDHGPUProbe::readProcessMemorySamples()
{
    auto& samples = m_Impl->memorySamples;
    samples.clear();
    const auto readMemory = [&](PDH_HCOUNTER counter, Impl::PositionalCache& posCache, bool dedicated)
    {
        DWORD itemCount = 0;
        auto* items = m_Impl->readCounterArray(counter, PDH_FMT_LARGE, itemCount);
        m_Impl->noteListed(posCache, itemCount);
        if (items == nullptr)
        {
            return;
        }
        const std::span itemSpan{items, itemCount};
        for (std::size_t idx = 0; idx < itemSpan.size(); ++idx)
        {
            const auto& item = itemSpan[idx];
            if (!isReadable(item))
            {
                continue;
            }
            const auto& inst = m_Impl->instanceForAt(item.szName, idx, posCache);
            if (!inst.valid || inst.pid <= 0)
            {
                continue;
            }
            // NOLINTNEXTLINE(cppcoreguidelines-pro-type-union-access) - PDH_FMT_LARGE selects largeValue
            const auto bytes = static_cast<std::uint64_t>(item.FmtValue.largeValue);
            samples.push_back({
                .gpuId = inst.gpuId,
                .pid = inst.pid,
                .order = static_cast<std::uint32_t>(samples.size()),
                .dedicatedBytes = dedicated ? bytes : 0,
                .sharedBytes = dedicated ? 0 : bytes,
            });
        }
    };
    readMemory(m_Impl->dedicatedMemoryCounter, m_Impl->dedicatedMemoryPositional, /*dedicated=*/true);
    readMemory(m_Impl->sharedMemoryCounter, m_Impl->sharedMemoryPositional, /*dedicated=*/false);
}

void PDHGPUProbe::aggregateAdapterUtilization()
{
    // For each engine of each adapter the sum over processes, then the busiest engine -- Task
    // Manager's definition (#1033). Sorted by adapter and engine, each engine's instances stay in
    // PDH's order, so they add up in the order they always did.
    auto& samples = m_Impl->engineSamples;
    std::ranges::sort(samples,
                      [](const Impl::EngineSample& lhs, const Impl::EngineSample& rhs)
                      { return std::tie(lhs.gpuId, lhs.engineKey, lhs.order) < std::tie(rhs.gpuId, rhs.engineKey, rhs.order); });

    m_Impl->lastAdapterUtilization.clear();
    m_Impl->adapterUtilizationUnread.clear();
    std::size_t first = 0;
    while (first < samples.size())
    {
        const std::uint32_t gpuId = samples[first].gpuId;
        bool anyReadable = false;
        double busiest = 0.0;
        while (first < samples.size() && samples[first].gpuId == gpuId)
        {
            const std::uint32_t engineKey = samples[first].engineKey;
            double total = 0.0;
            for (; first < samples.size() && samples[first].gpuId == gpuId && samples[first].engineKey == engineKey; ++first)
            {
                if (samples[first].readable)
                {
                    total += samples[first].utilization;
                    anyReadable = true;
                }
            }
            busiest = std::max(busiest, total);
        }
        const std::string& id = m_Impl->gpuIds.at(gpuId);
        if (anyReadable)
        {
            // Capped at 100: per-process readings of one engine are sampled independently and can
            // add up to slightly more than the engine's capacity.
            m_Impl->lastAdapterUtilization.emplace(id, std::clamp(busiest, 0.0, 100.0));
        }
        else
        {
            // Engine items, none of them readable: unread, not idle (#1166).
            m_Impl->adapterUtilizationUnread.insert(id);
        }
    }
    m_Impl->adapterUtilizationCurrent = true;
}

std::vector<ProcessGPUCounters> PDHGPUProbe::aggregateProcesses()
{
    // Per process and adapter: its engines' utilization (readable items only), its memory, and the
    // engine types it ran, in the order PDH listed them. Both sample lists are sorted by adapter,
    // process and place in the array, then walked together one {adapter, process} at a time.
    const auto byProcess = [](const auto& lhs, const auto& rhs)
    {
        return std::tie(lhs.gpuId, lhs.pid, lhs.order) < std::tie(rhs.gpuId, rhs.pid, rhs.order);
    };
    auto& engines = m_Impl->engineSamples;
    auto& memory = m_Impl->memorySamples;
    std::ranges::sort(engines, byProcess);
    std::ranges::sort(memory, byProcess);

    std::vector<ProcessGPUCounters> result;
    auto& byEngine = m_Impl->processEngines;
    auto& engineTypes = m_Impl->processEngineTypes;
    std::size_t engineIdx = 0;
    std::size_t memoryIdx = 0;
    while (engineIdx < engines.size() || memoryIdx < memory.size())
    {
        // The next {adapter, process} either list has
        std::tuple<std::uint32_t, std::int32_t> key;
        if (memoryIdx >= memory.size() || (engineIdx < engines.size() && std::tie(engines[engineIdx].gpuId, engines[engineIdx].pid) <
                                                                             std::tie(memory[memoryIdx].gpuId, memory[memoryIdx].pid)))
        {
            key = {engines[engineIdx].gpuId, engines[engineIdx].pid};
        }
        else
        {
            key = {memory[memoryIdx].gpuId, memory[memoryIdx].pid};
        }
        const auto [gpuId, pid] = key;

        byEngine.clear();
        engineTypes.clear();
        for (; engineIdx < engines.size() && engines[engineIdx].gpuId == gpuId && engines[engineIdx].pid == pid; ++engineIdx)
        {
            const auto& sample = engines[engineIdx];
            if (!sample.readable)
            {
                continue;
            }
            addEngineUtilization(byEngine, sample.engineKey, sample.utilization);
            // Each engine type once, unnamed ones left out
            if (!m_Impl->engineTypes.at(sample.engineType).empty() &&
                std::ranges::find(engineTypes, sample.engineType) == engineTypes.end())
            {
                engineTypes.push_back(sample.engineType);
            }
        }
        std::uint64_t dedicatedBytes = 0;
        std::uint64_t sharedBytes = 0;
        for (; memoryIdx < memory.size() && memory[memoryIdx].gpuId == gpuId && memory[memoryIdx].pid == pid; ++memoryIdx)
        {
            dedicatedBytes += memory[memoryIdx].dedicatedBytes;
            sharedBytes += memory[memoryIdx].sharedBytes;
        }

        // A process's GPU % is its busiest engine, as Task Manager reports it: engines run in
        // parallel, so their sum is not a utilization and overstated mixed loads (#1033).
        const double busiestEngine = busiestEngineUtilization(byEngine);
        // Include processes with either GPU utilization or GPU memory usage
        if (busiestEngine <= 0.0 && dedicatedBytes == 0 && sharedBytes == 0)
        {
            continue; // Skip processes with no GPU activity
        }

        ProcessGPUCounters counter;
        counter.pid = pid;
        // The instance name's LUID with "GPU_" before it, DXGI's luidId format
        // ("GPU_0x00000000_0x0000F78E"), which ProcessModel matches against the gpuIdToName map.
        counter.gpuId = m_Impl->gpuIds.at(gpuId);
        counter.gpuUtilPercent = busiestEngine;
        // Kept apart, as the adapter figures are: summed, a process could show more "GPU memory"
        // than the adapter's dedicated usage beside it (#1164).
        counter.gpuMemoryBytes = dedicatedBytes;
        counter.gpuSharedMemoryBytes = sharedBytes;
        counter.activeEngines.reserve(engineTypes.size());
        for (const std::uint32_t engineType : engineTypes)
        {
            counter.activeEngines.push_back(m_Impl->engineTypes.at(engineType));
        }
        result.push_back(std::move(counter));
    }
    return result;
}

void PDHGPUProbe::readAdapterMemory()
{
    // Adapter-wide memory in use (#1029). These are gauges, not rates, so they are read on the
    // warm-up collect too -- otherwise the first GPU refresh published every non-NVML adapter with
    // 0 bytes in use. One instance per adapter and physical node, each parsed once
    // (Impl::adapterGpuIdFor()) rather than through the per-process instance caches.
    DWORD itemCount = 0;
    auto& adapterMemory = m_Impl->adapterMemoryScratch;
    adapterMemory.clear();
    // Every good item counts, 0 bytes included, and marks its segment read for the adapter: an
    // idle adapter's real 0 B used to be dropped and so showed as N/A, indistinguishable from a
    // segment whose counter array failed (#1246).
    const auto accumulateAdapterMemory =
        [&](PDH_HCOUNTER counter, std::uint64_t AdapterMemoryUsage::* bytesMember, bool AdapterMemoryUsage::* readMember)
    {
        auto* items = m_Impl->readCounterArray(counter, PDH_FMT_LARGE, itemCount);
        if (items == nullptr)
        {
            return; // This segment is unread for every adapter
        }
        for (const auto& item : std::span{items, itemCount})
        {
            if (!isReadable(item))
            {
                continue;
            }
            const std::optional<std::uint32_t> gpuId = m_Impl->adapterGpuIdFor(item.szName);
            // NOLINTNEXTLINE(cppcoreguidelines-pro-type-union-access) - PDH_FMT_LARGE selects largeValue
            const LONGLONG bytes = item.FmtValue.largeValue;
            if (!gpuId.has_value() || bytes < 0)
            {
                continue;
            }
            // A handful of adapters: a linear search beats hashing.
            auto it = std::ranges::find(adapterMemory, *gpuId, &std::pair<std::uint32_t, AdapterMemoryUsage>::first);
            if (it == adapterMemory.end())
            {
                it = adapterMemory.insert(adapterMemory.end(), {*gpuId, AdapterMemoryUsage{}});
            }
            it->second.*bytesMember += static_cast<std::uint64_t>(bytes);
            it->second.*readMember = true;
        }
    };
    accumulateAdapterMemory(m_Impl->adapterDedicatedCounter, &AdapterMemoryUsage::dedicatedBytes, &AdapterMemoryUsage::dedicatedRead);
    accumulateAdapterMemory(m_Impl->adapterSharedCounter, &AdapterMemoryUsage::sharedBytes, &AdapterMemoryUsage::sharedRead);
    m_Impl->lastAdapterMemory.clear();
    for (const auto& [gpuId, usage] : adapterMemory)
    {
        m_Impl->lastAdapterMemory.emplace(m_Impl->gpuIds.at(gpuId), usage);
    }
}

std::unordered_map<std::string, double> PDHGPUProbe::adapterUtilization() const
{
    return m_Impl ? m_Impl->lastAdapterUtilization : std::unordered_map<std::string, double>{};
}

std::unordered_set<std::string> PDHGPUProbe::adapterUtilizationUnread() const
{
    return m_Impl ? m_Impl->adapterUtilizationUnread : std::unordered_set<std::string>{};
}

bool PDHGPUProbe::adapterUtilizationCurrent() const
{
    return m_Impl && m_Impl->adapterUtilizationCurrent;
}

std::unordered_map<std::string, AdapterMemoryUsage> PDHGPUProbe::adapterMemory() const
{
    return m_Impl ? m_Impl->lastAdapterMemory : std::unordered_map<std::string, AdapterMemoryUsage>{};
}

PDHGPUProbe::CacheStats PDHGPUProbe::instanceCacheStats() const
{
    if (!m_Impl)
    {
        return {};
    }
    return {
        .hits = m_Impl->instanceCacheHits,
        .misses = m_Impl->instanceCacheMisses,
        .clears = m_Impl->instanceCacheClears,
        .cachedEntries = m_Impl->instanceCache.size(),
        .positionalHits = m_Impl->positionalHits,
        .positionalMisses = m_Impl->positionalMisses,
    };
}

GPUCapabilities PDHGPUProbe::capabilities() const
{
    GPUCapabilities caps{};

    if (m_Impl && m_Impl->initialized)
    {
        caps.hasPerProcessMetrics = true;
        caps.hasPerProcessUtilization = true; // GPU Engine counters: the busiest engine per process
        // The same counters are per adapter LUID and cover every WDDM/MCDM adapter, so an NPU's or
        // compute accelerator's engines and memory come with them (WindowsGPUProbe tags those
        // samples with the adapter's kind, #1799): per-process NPU data and utilization (#1973).
        caps.hasPerProcessNpuMetrics = true;
        caps.hasPerProcessNpuUtilization = true;
        caps.hasEngineUtilization = true;
        caps.supportsMultiGPU = true;
    }

    // PDH provides utilization but not system-level GPU metrics
    caps.hasTemperature = false;
    caps.hasPowerMetrics = false;
    caps.hasClockSpeeds = false;
    caps.hasFanSpeed = false;

    return caps;
}

} // namespace Platform
