#pragma once

// Internal implementation detail of PDHGPUProbe, split into its own header (rather than being
// defined inline in PDHGPUProbe.cpp) so test code can construct a PDHGPUProbe::Impl directly,
// with a fake PdhXxx function table injected in place of the real pdh.dll exports. This is not
// part of PDHGPUProbe's public API - normal consumers should include only PDHGPUProbe.h.

#include "Platform/GPUTypes.h"
#include "Platform/Windows/PDHGPUProbe.h"
#include "Platform/Windows/WinString.h"
#include "Platform/Windows/WindowsHandles.h"
#include "Platform/Windows/WindowsProcAddress.h"

#include <spdlog/spdlog.h>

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
#include <array>
#include <cctype>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace Platform::PDHGPUProbeImplDetail
{

/// @brief Parse a GPU Engine or GPU Process Memory instance name to extract PID and engine type
/// GPU Engine format: pid_1234_luid_0x00000000_0x0000D3A0_phys_0_eng_0_engtype_3D
/// GPU Process Memory format: pid_1234_luid_0x00000000_0x0000D3A0_phys_0
/// Simplified format (some drivers): pid_1234_luid_0x00000000_0x0000_engtype_3D
struct ParsedInstance
{
    std::int32_t pid = 0;
    std::string engineType;
    std::string gpuLuid; // LUID as string for GPU identification
    /// Which engine of the adapter this instance measures: "phys_<n>_eng_<m>" for the full format,
    /// "engtype_<type>" for the simplified one, empty for memory instances. Utilization is per
    /// engine, so this is the key aggregation groups by (#1033).
    std::string engineKey;
    bool valid = false;
};

inline ParsedInstance parseInstanceName(const std::string& instanceName)
{
    ParsedInstance result;
    constexpr std::string_view luidHexPrefix{"0x"};

    // Instance names always start with the pid_ token; searching mid-string would let
    // malformed names like "garbage_pid_200_..." slip through as valid.
    const std::string pidPrefix = "pid_";
    if (!instanceName.starts_with(pidPrefix))
    {
        return result;
    }
    constexpr std::size_t pidPos = 0;

    // Extract PID (ends at next underscore)
    auto pidStart = pidPos + pidPrefix.length();
    const auto pidEnd = instanceName.find('_', pidStart);
    if (pidEnd == std::string::npos)
    {
        return result;
    }

    std::string pidStr = instanceName.substr(pidStart, pidEnd - pidStart);
    auto [ptr, ec] = std::from_chars(pidStr.data(), pidStr.data() + pidStr.size(), result.pid);
    if (ec != std::errc{} || ptr != (pidStr.data() + pidStr.size()))
    {
        return result;
    }

    // Extract LUID (for GPU identification)
    // Format: luid_0x00000000_0x0000D3A0 or luid_0x00000000_0x0000
    // luid_ must immediately follow the PID token's trailing underscore; searching further
    // ahead would accept malformed names like "pid_123_junk_luid_...".
    const std::string luidPrefix = "luid_";
    const auto luidPos = pidEnd + 1;
    if (instanceName.compare(luidPos, luidPrefix.length(), luidPrefix) != 0)
    {
        return result;
    }

    const auto luidStart = luidPos + luidPrefix.length();
    // LUID ends at _phys_, _engtype_, or end of string
    auto luidEnd = instanceName.find("_phys_", luidStart);
    if (luidEnd == std::string::npos)
    {
        luidEnd = instanceName.find("_engtype_", luidStart);
    }
    if (luidEnd == std::string::npos)
    {
        luidEnd = instanceName.length();
    }
    result.gpuLuid = instanceName.substr(luidStart, luidEnd - luidStart);
    if (result.gpuLuid.empty())
    {
        return result;
    }
    const auto luidSeparator = result.gpuLuid.find('_');
    if (luidSeparator == std::string::npos)
    {
        return result;
    }
    const std::string_view luidHigh{result.gpuLuid.data(), luidSeparator};
    const std::string_view luidLow{result.gpuLuid.data() + luidSeparator + 1, result.gpuLuid.size() - luidSeparator - 1};
    if (!luidHigh.starts_with(luidHexPrefix) || !luidLow.starts_with(luidHexPrefix))
    {
        return result;
    }
    // Require both halves to be complete hex integers (not just "0x"-prefixed text) so
    // malformed values like "0xGG_0x1junk" are rejected rather than emitted as GPU IDs.
    const std::string_view luidHighDigits = luidHigh.substr(luidHexPrefix.size());
    const std::string_view luidLowDigits = luidLow.substr(luidHexPrefix.size());
    unsigned long long luidHighValue = 0;
    unsigned long long luidLowValue = 0;
    const auto [luidHighPtr, luidHighEc] =
        std::from_chars(luidHighDigits.data(), luidHighDigits.data() + luidHighDigits.size(), luidHighValue, 16);
    const auto [luidLowPtr, luidLowEc] =
        std::from_chars(luidLowDigits.data(), luidLowDigits.data() + luidLowDigits.size(), luidLowValue, 16);
    if (luidHighEc != std::errc{} || luidHighPtr != luidHighDigits.data() + luidHighDigits.size() || luidLowEc != std::errc{} ||
        luidLowPtr != luidLowDigits.data() + luidLowDigits.size())
    {
        return result;
    }
    // The text after the LUID must fully match one of the three documented forms - merely
    // containing "_phys_" or "_engtype_" somewhere would still accept incomplete suffixes
    // like "..._phys_" or "..._engtype_" (no digits / no engine type) as valid.
    std::string_view suffix{instanceName};
    suffix.remove_prefix(luidEnd);

    constexpr std::string_view physToken{"_phys_"};
    constexpr std::string_view engToken{"_eng_"};
    constexpr std::string_view engtypeToken{"_engtype_"};

    const auto consumeDigits = [](std::string_view& sv) -> bool
    {
        std::size_t count = 0;
        while (count < sv.size() && sv[count] >= '0' && sv[count] <= '9')
        {
            ++count;
        }
        if (count == 0)
        {
            return false;
        }
        sv.remove_prefix(count);
        return true;
    };

    if (suffix.starts_with(physToken))
    {
        const std::string_view engineKeyStart = suffix.substr(1); // "phys_<n>..." without the leading '_'
        suffix.remove_prefix(physToken.size());
        if (!consumeDigits(suffix))
        {
            return result;
        }
        if (!suffix.empty())
        {
            // GPU Engine format continues with _eng_<digits>_engtype_<type>; GPU Process
            // Memory format ends here (suffix already empty).
            if (!suffix.starts_with(engToken))
            {
                return result;
            }
            suffix.remove_prefix(engToken.size());
            if (!consumeDigits(suffix))
            {
                return result;
            }
            if (!suffix.starts_with(engtypeToken))
            {
                return result;
            }
            result.engineKey = std::string(engineKeyStart.substr(0, engineKeyStart.size() - suffix.size()));
            suffix.remove_prefix(engtypeToken.size());
            // Some drivers (observed on Intel Arc) leave the type blank for engine indices
            // they haven't assigned a name to yet, e.g. "..._eng_10_engtype_" with nothing
            // after the trailing underscore. That's still a well-formed, valid instance -
            // just one PDH hasn't given an engine-type label to - so it stays valid with an
            // empty engineType rather than being dropped entirely.
            result.engineType = std::string(suffix);
        }
    }
    else if (suffix.starts_with(engtypeToken))
    {
        // Simplified format: pid_1234_luid_..._engtype_<type> with no _phys_ segment.
        // An empty type after the prefix is treated the same as the _phys_ branch above:
        // valid instance, unnamed engine type.
        suffix.remove_prefix(engtypeToken.size());
        result.engineType = std::string(suffix);
        // No engine index in this format; the type is the closest thing to an engine identity.
        result.engineKey = "engtype_" + result.engineType;
    }
    else
    {
        return result;
    }

    // Instance is valid if we got a PID (engine type is optional for memory counters)
    result.valid = (result.pid > 0);
    return result;
}

/// @brief Map raw engine type to display name
inline std::string normalizeEngineType(const std::string& rawType)
{
    // Map common engine types to friendly names
    static const std::unordered_map<std::string, std::string> ENGINE_MAP = {
        {"3D", "3D"},
        {"Copy", "Copy"},
        {"VideoEncode", "VideoEncode"},
        {"VideoDecode", "VideoDecode"},
        {"VideoProcessing", "VideoProcessing"},
        {"Compute", "Compute"},
        {"Compute_0", "Compute"},
        {"Compute_1", "Compute"},
        {"Graphics_0", "3D"},
        {"Graphics_1", "3D"},
    };

    const auto it = ENGINE_MAP.find(rawType);
    if (it != ENGINE_MAP.end())
    {
        return it->second;
    }
    return rawType; // Return as-is if unknown
}

/// The LUID in a "GPU Adapter Memory" instance name, "luid_0x<hi>_0x<lo>_phys_<n>", in the same
/// "0x<hi>_0x<lo>" form parseInstanceName() produces, or empty if the name is not of that form.
[[nodiscard]] inline std::string parseAdapterInstanceLuid(std::string_view name)
{
    constexpr std::string_view luidPrefix{"luid_"};
    constexpr std::string_view physToken{"_phys_"};
    if (!name.starts_with(luidPrefix))
    {
        return {};
    }
    name.remove_prefix(luidPrefix.size());
    const auto physPos = name.find(physToken);
    if (physPos == std::string_view::npos)
    {
        return {};
    }
    const std::string_view luid = name.substr(0, physPos);
    const std::string_view phys = name.substr(physPos + physToken.size());
    const auto isHexHalf = [](std::string_view half)
    {
        if (!half.starts_with("0x") || half.size() <= 2)
        {
            return false;
        }
        return std::ranges::all_of(half.substr(2), [](char ch) { return std::isxdigit(static_cast<unsigned char>(ch)) != 0; });
    };
    const auto sep = luid.find('_');
    if (sep == std::string_view::npos || !isHexHalf(luid.substr(0, sep)) || !isHexHalf(luid.substr(sep + 1)) || phys.empty() ||
        !std::ranges::all_of(phys, [](char ch) { return ch >= '0' && ch <= '9'; }))
    {
        return {};
    }
    return std::string(luid);
}

/// Add one counter instance's utilization to a process's per-engine totals. Instances of the same
/// engine (the same engine key: its text, or its index in the probe's engine-key table) add up;
/// different engines are kept apart.
template<typename Key>
void addEngineUtilization(std::vector<std::pair<Key, double>>& byEngine, const std::type_identity_t<Key>& engineKey, double utilization)
{
    const auto it = std::ranges::find(byEngine, engineKey, &std::pair<Key, double>::first);
    if (it != byEngine.end())
    {
        it->second += utilization;
    }
    else
    {
        byEngine.emplace_back(engineKey, utilization);
    }
}

/// A process's GPU utilization: its busiest engine. Engines run in parallel, so summing them is
/// not a utilization -- a video call with decode 40 %, 3D 20 % and copy 10 % used to read 70 %
/// where Task Manager reads 40 % (#1033).
template<typename Key> [[nodiscard]] double busiestEngineUtilization(const std::vector<std::pair<Key, double>>& byEngine) noexcept
{
    double busiest = 0.0;
    for (const auto& [engineKey, utilization] : byEngine)
    {
        busiest = std::max(busiest, utilization);
    }
    return busiest;
}

/// Distinct strings, each stored once and named by its index (#5178). The parsed instance caches
/// hold these indices rather than strings, so a sample's aggregation compares and copies integers
/// and allocates nothing per counter instance; the strings are looked up only for the rows a read
/// returns. An index stays valid until clear().
class StringTable
{
  public:
    /// The index of @p text, added if new. Strong guarantee: if adding it throws, the table is as it was,
    /// so no index is ever left without its string.
    [[nodiscard]] std::uint32_t intern(std::string_view text)
    {
        if (const auto it = m_Index.find(text); it != m_Index.end())
        {
            return it->second;
        }
        const auto index = static_cast<std::uint32_t>(m_Strings.size());
        m_Strings.emplace_back(text); // strong guarantee: on a throw nothing was added
        try
        {
            m_Index.emplace(std::string(text), index);
        }
        catch (...)
        {
            m_Strings.pop_back();
            throw;
        }
        return index;
    }

    [[nodiscard]] const std::string& at(std::uint32_t index) const
    {
        return m_Strings.at(index);
    }

    [[nodiscard]] std::size_t size() const noexcept
    {
        return m_Strings.size();
    }

    void clear() noexcept
    {
        m_Index.clear();
        m_Strings.clear();
    }

  private:
    struct StringHash
    {
        using is_transparent = void; // NOLINT(readability-identifier-naming) - the standard library's name
        [[nodiscard]] std::size_t operator()(std::string_view value) const noexcept
        {
            return std::hash<std::string_view>{}(value);
        }
    };

    std::vector<std::string> m_Strings;
    std::unordered_map<std::string, std::uint32_t, StringHash, std::equal_to<>> m_Index;
};

} // namespace Platform::PDHGPUProbeImplDetail

namespace Platform
{

struct PDHGPUProbe::Impl
{
    // PDH function pointers (loaded dynamically, or injected by tests)
    using PdhOpenQueryFn = PDH_STATUS(WINAPI*)(LPCWSTR, DWORD_PTR, PDH_HQUERY*);
    using PdhCloseQueryFn = PDH_STATUS(WINAPI*)(PDH_HQUERY);
    using PdhAddEnglishCounterFn = PDH_STATUS(WINAPI*)(PDH_HQUERY, LPCWSTR, DWORD_PTR, PDH_HCOUNTER*);
    using PdhCollectQueryDataFn = PDH_STATUS(WINAPI*)(PDH_HQUERY);
    using PdhGetFormattedCounterArrayFn = PDH_STATUS(WINAPI*)(PDH_HCOUNTER, DWORD, LPDWORD, LPDWORD, PPDH_FMT_COUNTERVALUE_ITEM_W);

    /// Guard against unbounded instance-name cache growth from PID churn over long sessions.
    static constexpr std::size_t MAX_INSTANCE_CACHE_ENTRIES = 16384;
    /// How many more names instanceCache may hold than the last reads listed before
    /// pruneInstanceCache() drops the ones no longer listed (#3215). Every GPU-using process that
    /// exits leaves its engine and memory instances' names behind, about 450 bytes each and some
    /// twenty per process; without this they stayed until MAX_INSTANCE_CACHE_ENTRIES, megabytes later.
    static constexpr std::size_t INSTANCE_CACHE_SLACK = 256;

    // Wildcard counter paths. PDH expands the '*' instance wildcard on every collect.
    static constexpr const wchar_t* UTILIZATION_COUNTER_PATH = L"\\GPU Engine(*)\\Utilization Percentage";
    static constexpr const wchar_t* DEDICATED_MEMORY_COUNTER_PATH = L"\\GPU Process Memory(*)\\Dedicated Usage";
    static constexpr const wchar_t* SHARED_MEMORY_COUNTER_PATH = L"\\GPU Process Memory(*)\\Shared Usage";
    // Adapter-wide memory in use, for the GPU tab's Memory line (#1029). Instances are per adapter
    // ("luid_0x..._0x..._phys_0"), so a handful at most.
    static constexpr const wchar_t* ADAPTER_DEDICATED_COUNTER_PATH = L"\\GPU Adapter Memory(*)\\Dedicated Usage";
    static constexpr const wchar_t* ADAPTER_SHARED_COUNTER_PATH = L"\\GPU Adapter Memory(*)\\Shared Usage";

    Windows::UniqueModule pdhModule;
    PdhOpenQueryFn pdhOpenQuery = nullptr;
    PdhCloseQueryFn pdhCloseQuery = nullptr;
    PdhAddEnglishCounterFn pdhAddEnglishCounter = nullptr;
    PdhCollectQueryDataFn pdhCollectQueryData = nullptr;
    PdhGetFormattedCounterArrayFn pdhGetFormattedCounterArray = nullptr;

    PDH_HQUERY query = nullptr;
    bool initialized = false;

    // Warm-up tracking - the first PdhCollectQueryData sample cannot produce utilization
    // values because PDH needs two samples to compute deltas.
    bool warmedUp = false;

    // Persistent wildcard counters. PDH expands the '*' instance wildcard on every
    // PdhCollectQueryData call, so new GPU-using processes are discovered automatically
    // each sample - no periodic PdhEnumObjectItems re-enumeration or counter rebuilds.
    // Measured on a 651-instance system: wildcard collect + array read is ~1 ms total vs
    // ~8-30 ms per collect for per-instance counters plus ~140 ms per re-enumeration.
    PDH_HCOUNTER utilizationCounter = nullptr;      // "\GPU Engine(*)\Utilization Percentage"
    PDH_HCOUNTER dedicatedMemoryCounter = nullptr;  // "\GPU Process Memory(*)\Dedicated Usage"
    PDH_HCOUNTER sharedMemoryCounter = nullptr;     // "\GPU Process Memory(*)\Shared Usage"
    PDH_HCOUNTER adapterDedicatedCounter = nullptr; // "\GPU Adapter Memory(*)\Dedicated Usage"
    PDH_HCOUNTER adapterSharedCounter = nullptr;    // "\GPU Adapter Memory(*)\Shared Usage"

    // Scratch buffer reused across PdhGetFormattedCounterArray calls to avoid
    // per-sample allocation churn.
    std::vector<std::byte> arrayBuffer;

    // Cache of last valid results - returned during warm-up to avoid data gaps
    std::vector<ProcessGPUCounters> lastValidResults;
    std::chrono::steady_clock::time_point lastValidTimestamp;

    /// How long a cached result may stand in for a failed collect. Beyond this the probe reports
    /// no data rather than repeating an old busy reading as a frozen flat line (#1034).
    static constexpr std::chrono::seconds MAX_STALE_RESULTS_AGE{2};

    /// Per-adapter utilization from the most recent successful collect, keyed by "GPU_<luid>": for
    /// each engine the sum over processes, then the busiest engine -- Task Manager's definition
    /// (#1033). Empty until a collect has produced utilization, and again after a warm-up collect or
    /// a failed one (#1166).
    std::unordered_map<std::string, double> lastAdapterUtilization;
    // Whether lastAdapterUtilization comes from a successful, warmed-up collect. An adapter missing
    // from it then had no engine activity -- idle, 0% -- rather than unread (#1166).
    bool adapterUtilizationCurrent = false;
    // Adapters (keyed "GPU_<luid>") that had GPU Engine items this collect but none readable: unread,
    // not idle, even when adapterUtilizationCurrent is set (#1166).
    std::unordered_set<std::string> adapterUtilizationUnread;
    // Whether the last readCounterArray() call succeeded (an empty array included).
    bool lastArrayReadOk = false;

    /// Adapter-wide memory in use from the most recent collect, keyed by "GPU_<luid>".
    std::unordered_map<std::string, AdapterMemoryUsage> lastAdapterMemory;

    /// Forget the adapter readings after a read that produced none (no counters, a failed
    /// collect), so callers see them as unread rather than the previous reading again (#1166).
    void clearAdapterReadings() noexcept
    {
        lastAdapterUtilization.clear();
        adapterUtilizationCurrent = false;
        adapterUtilizationUnread.clear();
        lastAdapterMemory.clear();
    }

    // What the parsed instance caches name by index (#5178): each adapter as its "GPU_<luid>" id, in
    // the instance name's own text (so the ids match DXGI's luidId and the figures returned before),
    // each engine of an adapter by its ParsedInstance::engineKey, and each engine type by its
    // normalized display name ("" for a memory instance or an unnamed engine). A handful of each: an
    // adapter has tens of engines and a few dozen types between them, whatever the process count.
    PDHGPUProbeImplDetail::StringTable gpuIds;
    PDHGPUProbeImplDetail::StringTable engineKeys;
    PDHGPUProbeImplDetail::StringTable engineTypes;
    /// More strings than a table could hold from real instance names: past it the tables and every
    /// cache holding their indices start again, at the start of a read (resetParsedNames()).
    static constexpr std::size_t MAX_STRING_TABLE_ENTRIES = 4096;

    /// lastValidResults if it is recent enough to stand in for a failed collect, else nothing.
    [[nodiscard]] std::vector<ProcessGPUCounters> freshCachedResults() const
    {
        if (lastValidTimestamp.time_since_epoch().count() == 0 ||
            (std::chrono::steady_clock::now() - lastValidTimestamp) > MAX_STALE_RESULTS_AGE)
        {
            return {};
        }
        return lastValidResults;
    }

    /// Parsed metadata for a counter instance name. Cached because instance names repeat
    /// every sample and wide->UTF-8 conversion plus parsing is per-name work.
    /// Plain integers, so copying one into a positional cache slot, or a sample, allocates nothing.
    struct CachedInstance
    {
        std::int32_t pid = 0;
        std::uint32_t gpuId = 0;      // Index in gpuIds: "GPU_" + ParsedInstance::gpuLuid
        std::uint32_t engineKey = 0;  // Index in engineKeys: ParsedInstance::engineKey
        std::uint32_t engineType = 0; // Index in engineTypes: normalized display name, "" for memory instances
        bool valid = false;
    };

    struct WideStringHash
    {
        using is_transparent = void; // NOLINT(readability-identifier-naming) - the standard library's name
        [[nodiscard]] std::size_t operator()(std::wstring_view value) const noexcept
        {
            return std::hash<std::wstring_view>{}(value);
        }
    };

    std::unordered_map<std::wstring, CachedInstance, WideStringHash, std::equal_to<>> instanceCache;

    // Diagnostic counters for instanceFor()'s cache behavior, added while investigating
    // perf-plan-574 / issue #583 (instanceFor was measured as ~61% of TaskSmack's own CPU
    // time in a GPU-heavy benchmark). Cheap to maintain (a handful of increments per call)
    // and read via PDHGPUProbe::instanceCacheStats() - not gated behind a build flag since
    // the cost of keeping them is negligible next to what they're measuring.
    std::uint64_t instanceCacheHits = 0;
    std::uint64_t instanceCacheMisses = 0;
    std::uint64_t instanceCacheClears = 0;

    Impl() = default;
    Impl(const Impl&) = delete;
    Impl& operator=(const Impl&) = delete;
    Impl(Impl&&) = delete;
    Impl& operator=(Impl&&) = delete;
    ~Impl() noexcept
    {
        shutdown();
    }

    /// Whether every PDH function the probe calls was resolved. True whenever pdhModule is held:
    /// loadPDH() frees the module again if any is missing.
    [[nodiscard]] bool pdhFunctionsLoaded() const noexcept
    {
        return pdhOpenQuery != nullptr && pdhCloseQuery != nullptr && pdhAddEnglishCounter != nullptr && pdhCollectQueryData != nullptr &&
               pdhGetFormattedCounterArray != nullptr;
    }

    bool loadPDH()
    {
        // Defensive guard: today loadPDH() is only ever called once (from the constructor), so
        // pdhModule is always null here, but a future retry-on-failure/hot-reload path calling
        // this twice would otherwise overwrite the handle without a matching FreeLibrary,
        // leaking one DLL reference count (#781).
        if (pdhModule != nullptr)
        {
            return pdhFunctionsLoaded();
        }

        // System32 only, so a pdh.dll next to a portable TaskSmack.exe is never loaded (#2530).
        pdhModule.reset(LoadLibraryExW(L"pdh.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32));
        if (pdhModule == nullptr)
        {
            spdlog::debug("PDHGPUProbe: Failed to load pdh.dll");
            return false;
        }

        // Load function pointers
        HMODULE pdh = pdhModule.get();
        pdhOpenQuery = Windows::getProcAddress<PdhOpenQueryFn>(pdh, "PdhOpenQueryW");
        pdhCloseQuery = Windows::getProcAddress<PdhCloseQueryFn>(pdh, "PdhCloseQuery");
        pdhAddEnglishCounter = Windows::getProcAddress<PdhAddEnglishCounterFn>(pdh, "PdhAddEnglishCounterW");
        pdhCollectQueryData = Windows::getProcAddress<PdhCollectQueryDataFn>(pdh, "PdhCollectQueryData");
        pdhGetFormattedCounterArray = Windows::getProcAddress<PdhGetFormattedCounterArrayFn>(pdh, "PdhGetFormattedCounterArrayW");

        if (!pdhFunctionsLoaded())
        {
            spdlog::debug("PDHGPUProbe: Failed to load required PDH functions");
            pdhModule.reset();
            return false;
        }

        spdlog::debug("PDHGPUProbe: Loaded pdh.dll successfully");
        return true;
    }

    bool initialize()
    {
        if (initialized)
        {
            return true;
        }

        if (!loadPDH())
        {
            return false;
        }

        // Open a PDH query
        PDH_STATUS status = pdhOpenQuery(nullptr, 0, &query);
        if (status != ERROR_SUCCESS)
        {
            spdlog::debug("PDHGPUProbe: PdhOpenQuery failed: 0x{:x}", static_cast<unsigned>(status));
            return false;
        }

        // Wildcard counters expand to all current instances on every collect, so
        // per-process discovery is automatic and no re-enumeration is ever needed.
        // Failures here are not fatal: ensureCounters() retries missing counters
        // on every read so a transient PDH failure at startup can recover.
        ensureCounters();

        initialized = true;
        spdlog::info("PDHGPUProbe: Initialized successfully");
        return true;
    }

    void addWildcardCounter(const wchar_t* counterPath, PDH_HCOUNTER& counter) const
    {
        const PDH_STATUS status = pdhAddEnglishCounter(query, counterPath, 0, &counter);
        if (status != ERROR_SUCCESS)
        {
            counter = nullptr;
            spdlog::debug("PDHGPUProbe: Failed to add wildcard counter: 0x{:x}", static_cast<unsigned>(status));
        }
    }

    /// @brief Retry any wildcard counters that failed to add previously.
    /// Counter-add failures can be transient (e.g. the GPU performance counter
    /// provider not yet registered at startup), so missing counters are retried
    /// on every read instead of being disabled for the probe's lifetime.
    /// @return true if at least one wildcard counter is active
    bool ensureCounters()
    {
        // One query holds every counter the GPU sampler reads (#5178): it collects once per refresh,
        // and the per-process and adapter figures both come from that collect's "GPU Engine(*)"
        // array. (Two queries, one per sampler, were for samplers that collected at different
        // intervals, #1034; since #1417 one GPU sampler reads both, so each was collecting and
        // formatting the same wildcard twice a refresh.)
        if (utilizationCounter == nullptr)
        {
            addWildcardCounter(UTILIZATION_COUNTER_PATH, utilizationCounter);
            if (utilizationCounter != nullptr)
            {
                // A freshly added utilization counter needs two collects before
                // it can produce rate values - re-enter warm-up.
                warmedUp = false;
            }
        }
        if (dedicatedMemoryCounter == nullptr)
        {
            addWildcardCounter(DEDICATED_MEMORY_COUNTER_PATH, dedicatedMemoryCounter);
        }
        if (sharedMemoryCounter == nullptr)
        {
            addWildcardCounter(SHARED_MEMORY_COUNTER_PATH, sharedMemoryCounter);
        }
        if (adapterDedicatedCounter == nullptr)
        {
            addWildcardCounter(ADAPTER_DEDICATED_COUNTER_PATH, adapterDedicatedCounter);
        }
        if (adapterSharedCounter == nullptr)
        {
            addWildcardCounter(ADAPTER_SHARED_COUNTER_PATH, adapterSharedCounter);
        }
        // Any one active counter is worth a collect: the adapter-memory counters alone still give
        // the GPU tab its Memory line (#1029).
        return utilizationCounter != nullptr || dedicatedMemoryCounter != nullptr || sharedMemoryCounter != nullptr ||
               adapterDedicatedCounter != nullptr || adapterSharedCounter != nullptr;
    }

    /// @brief Look up (or parse and cache) instance metadata for a wide instance name
    const CachedInstance& instanceFor(std::wstring_view name)
    {
        if (const auto it = instanceCache.find(name); it != instanceCache.end())
        {
            ++instanceCacheHits;
            return it->second;
        }
        ++instanceCacheMisses;

        if (instanceCache.size() > MAX_INSTANCE_CACHE_ENTRIES)
        {
            ++instanceCacheClears;
            instanceCache.clear();
        }

        std::wstring wide(name);
        const auto parsed = PDHGPUProbeImplDetail::parseInstanceName(Platform::WinString::wideToUtf8(wide));
        CachedInstance cached;
        cached.pid = parsed.pid;
        cached.valid = parsed.valid;
        if (parsed.valid)
        {
            cached.gpuId = gpuIds.intern("GPU_" + parsed.gpuLuid);
            cached.engineKey = engineKeys.intern(parsed.engineKey);
            cached.engineType = engineTypes.intern(
                parsed.engineType.empty() ? std::string{} : PDHGPUProbeImplDetail::normalizeEngineType(parsed.engineType));
        }
        return instanceCache.emplace(std::move(wide), cached).first->second;
    }

    /// A "GPU Adapter Memory" instance name's adapter, as an index in gpuIds, or nothing for a name
    /// not of that form (parseAdapterInstanceLuid()). One instance per adapter and physical node, so a
    /// handful; parsed once each rather than converted and parsed on every read (#5178).
    static constexpr std::size_t MAX_ADAPTER_INSTANCE_CACHE_ENTRIES = 256;
    std::unordered_map<std::wstring, std::optional<std::uint32_t>, WideStringHash, std::equal_to<>> adapterInstanceCache;

    [[nodiscard]] std::optional<std::uint32_t> adapterGpuIdFor(std::wstring_view name)
    {
        if (const auto it = adapterInstanceCache.find(name); it != adapterInstanceCache.end())
        {
            return it->second;
        }
        if (adapterInstanceCache.size() >= MAX_ADAPTER_INSTANCE_CACHE_ENTRIES)
        {
            adapterInstanceCache.clear();
        }
        std::optional<std::uint32_t> gpuId;
        const std::string luid = PDHGPUProbeImplDetail::parseAdapterInstanceLuid(Platform::WinString::wideToUtf8(name));
        if (!luid.empty())
        {
            gpuId = gpuIds.intern("GPU_" + luid);
        }
        adapterInstanceCache.emplace(std::wstring(name), gpuId);
        return gpuId;
    }

    /// Per-slot positional cache for one counter's wildcard-expanded array: remembers the
    /// previous cycle's instance name and parsed metadata at each array index. One of these
    /// per counter (utilization/dedicated/shared), since e.g. the utilization array's index 5
    /// has nothing to do with the dedicated-memory array's index 5.
    struct PositionalCache
    {
        std::vector<std::wstring> names;
        std::vector<CachedInstance> cached;
        /// Items the last successful read of this counter's array listed: names[0, listed) are the
        /// instances that exist now (a slot past names' end, or skipped for its status, holds none
        /// or an older name). A failed read leaves it, so a pruning after one keeps what was there.
        std::size_t listed = 0;
    };

    PositionalCache utilizationPositional;
    PositionalCache dedicatedMemoryPositional;
    PositionalCache sharedMemoryPositional;

    // Diagnostic counters for instanceForAt()'s positional-slot shortcut, added alongside
    // the instanceCache* counters above while investigating perf-plan-574 / issue #583.
    std::uint64_t positionalHits = 0;
    std::uint64_t positionalMisses = 0;

    /// Looks up (or parses/caches) instance metadata for the item at `index` within one
    /// counter's wildcard-expanded array this cycle. PDH's wildcard instance order is
    /// empirically stable between consecutive collects for the same live instance set (see
    /// the positional hit-rate this reports via PDHGPUProbe::instanceCacheStats()), so
    /// comparing this cycle's name at `index` against `posCache`'s remembered name at that
    /// same index is normally enough to reuse the cached CachedInstance without touching
    /// instanceCache/instanceFor() - i.e. without a single hash-map lookup - at all.
    /// Correctness never depends on that ordering actually holding: any mismatch (including
    /// PDH reordering instances, or the instance count changing) falls back to instanceFor(),
    /// the exact same hash-map path used before this existed, so a wrong guess here costs an
    /// extra string comparison, never a wrong answer.
    const CachedInstance& instanceForAt(std::wstring_view name, std::size_t index, PositionalCache& posCache)
    {
        if (index < posCache.names.size() && posCache.names[index] == name)
        {
            ++positionalHits;
            return posCache.cached[index];
        }
        ++positionalMisses;

        const CachedInstance& parsed = instanceFor(name);
        if (index >= posCache.names.size())
        {
            posCache.names.resize(index + 1);
            posCache.cached.resize(index + 1);
        }
        posCache.names[index] = name;
        posCache.cached[index] = parsed;
        return posCache.cached[index];
    }

    /// Records how many items the read just made of @p posCache's counter listed, when it succeeded
    /// (lastArrayReadOk: an empty array included); a failed read leaves the count from the last one.
    void noteListed(PositionalCache& posCache, DWORD itemCount) const noexcept
    {
        if (lastArrayReadOk)
        {
            posCache.listed = itemCount;
        }
    }

    /// Drops the instanceCache entries for instances no read lists any more -- those of processes
    /// that have exited -- once there are INSTANCE_CACHE_SLACK more entries than the last reads
    /// listed (#3215). Keeps every name a positional cache lists, so the next read of the same
    /// instances is still a positional hit, and a reordered one a hash-map hit. Call after a read.
    void pruneInstanceCache()
    {
        const std::array<const PositionalCache*, 3> positional{&utilizationPositional, &dedicatedMemoryPositional, &sharedMemoryPositional};
        std::size_t listed = 0;
        for (const PositionalCache* posCache : positional)
        {
            listed += std::min(posCache->listed, posCache->names.size());
        }
        if (instanceCache.size() <= listed + INSTANCE_CACHE_SLACK)
        {
            return;
        }
        std::unordered_set<std::wstring_view, WideStringHash> live;
        live.reserve(listed);
        for (const PositionalCache* posCache : positional)
        {
            const auto names = std::span(posCache->names).first(std::min(posCache->listed, posCache->names.size()));
            live.insert(names.begin(), names.end());
        }
        std::erase_if(instanceCache, [&live](const auto& entry) { return !live.contains(entry.first); });
    }

    /// Start the string tables again once one has grown past MAX_STRING_TABLE_ENTRIES, which real
    /// instance names never make it do, with every cache holding their indices. Called at the start
    /// of a read only, so no sample of the read holds an index from before.
    void resetParsedNamesIfOversized()
    {
        if (gpuIds.size() <= MAX_STRING_TABLE_ENTRIES && engineKeys.size() <= MAX_STRING_TABLE_ENTRIES &&
            engineTypes.size() <= MAX_STRING_TABLE_ENTRIES)
        {
            return;
        }
        ++instanceCacheClears;
        instanceCache.clear();
        adapterInstanceCache.clear();
        for (PositionalCache* posCache : {&utilizationPositional, &dedicatedMemoryPositional, &sharedMemoryPositional})
        {
            posCache->names.clear();
            posCache->cached.clear();
            posCache->listed = 0;
        }
        gpuIds.clear();
        engineKeys.clear();
        engineTypes.clear();
    }

    /// One "GPU Engine" instance of a read (#5178): its process, adapter and engine, its place in the
    /// array (so sorting keeps each group's items in PDH's order, and its sums the same) and its value.
    struct EngineSample
    {
        std::uint32_t gpuId = 0;
        std::uint32_t engineKey = 0;
        std::uint32_t engineType = 0;
        std::int32_t pid = 0;
        std::uint32_t order = 0;
        double utilization = 0.0;
        bool readable = false; // A good status; an unreadable item only marks its adapter unread
    };

    /// One "GPU Process Memory" instance of a read: a process's dedicated or shared bytes on an adapter.
    struct MemorySample
    {
        std::uint32_t gpuId = 0;
        std::int32_t pid = 0;
        std::uint32_t order = 0;
        std::uint64_t dedicatedBytes = 0;
        std::uint64_t sharedBytes = 0;
    };

    // Scratch for one read's aggregation, cleared but kept between reads, so a read in the steady
    // state allocates nothing per counter instance (#5178).
    std::vector<EngineSample> engineSamples;
    std::vector<MemorySample> memorySamples;
    std::vector<std::pair<std::uint32_t, double>> processEngines; // One process's engines on one adapter
    std::vector<std::uint32_t> processEngineTypes;                // ...and the types among them, in order
    std::vector<std::pair<std::uint32_t, AdapterMemoryUsage>> adapterMemoryScratch;

    /// @brief Read all expanded instances of a wildcard counter into the reused scratch buffer
    /// @return Pointer to the item array (valid until the next call), or nullptr on failure
    PPDH_FMT_COUNTERVALUE_ITEM_W readCounterArray(PDH_HCOUNTER counter, DWORD format, DWORD& itemCount)
    {
        itemCount = 0;
        // A null return is both "no items" and "the read failed"; this says which (#1166).
        lastArrayReadOk = false;
        if (counter == nullptr)
        {
            return nullptr;
        }

        auto bufferSize = static_cast<DWORD>(arrayBuffer.size());
        for (int attempt = 0; attempt < 3; ++attempt)
        {
            // PDH writes item structs into a raw byte buffer
            auto* items = arrayBuffer.empty() ? nullptr : reinterpret_cast<PPDH_FMT_COUNTERVALUE_ITEM_W>(arrayBuffer.data());
            const PDH_STATUS status = pdhGetFormattedCounterArray(counter, format, &bufferSize, &itemCount, items);
            if (status == ERROR_SUCCESS)
            {
                lastArrayReadOk = true;
                return items;
            }
            if (static_cast<unsigned long>(status) == PDH_MORE_DATA && bufferSize == 0)
            {
                // No instances at all (no process is using any GPU): a successful, empty read --
                // PDH asks for "more" room of zero bytes rather than returning ERROR_SUCCESS (#1166).
                itemCount = 0;
                lastArrayReadOk = true;
                return nullptr;
            }
            if (static_cast<unsigned long>(status) != PDH_MORE_DATA)
            {
                spdlog::debug("PDHGPUProbe: PdhGetFormattedCounterArray failed: 0x{:x}", static_cast<unsigned>(status));
                itemCount = 0;
                return nullptr;
            }
            arrayBuffer.resize(bufferSize);
            itemCount = 0;
        }
        return nullptr;
    }

    void shutdown()
    {
        // Counter handles are owned by the query; PdhCloseQuery releases them.
        utilizationCounter = nullptr;
        dedicatedMemoryCounter = nullptr;
        sharedMemoryCounter = nullptr;
        adapterDedicatedCounter = nullptr;
        adapterSharedCounter = nullptr;

        if (query != nullptr && pdhCloseQuery != nullptr)
        {
            pdhCloseQuery(query);
            query = nullptr;
        }

        pdhModule.reset(); // After the query is closed

        initialized = false;
    }
};

} // namespace Platform
