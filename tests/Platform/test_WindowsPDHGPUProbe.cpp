#ifdef _WIN32

#include "Domain/AllocationFailureHook.h"
#include "Platform/GPUTypes.h"
#include "Platform/Windows/PDHGPUProbe.h"
#include "Platform/Windows/PDHGPUProbeImpl.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <new> // NOLINT(misc-include-cleaner) - std::bad_alloc, where the allocation hook is compiled in
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace Platform
{
namespace
{

TEST(WindowsPDHGPUProbeTest, ConstructionDoesNotThrow)
{
    EXPECT_NO_THROW(const PDHGPUProbe probe);
}

TEST(WindowsPDHGPUProbeTest, BasicOperationsDoNotThrow)
{
    PDHGPUProbe probe;
    EXPECT_NO_THROW([[maybe_unused]] const auto available = probe.isAvailable());
    EXPECT_NO_THROW([[maybe_unused]] const auto process = probe.readProcessGPUCounters());
    EXPECT_NO_THROW([[maybe_unused]] const auto caps = probe.capabilities());
}

TEST(WindowsPDHGPUProbeTest, IsAvailableReturnsBool)
{
    const PDHGPUProbe probe;
    const bool available1 = probe.isAvailable();
    const bool available2 = probe.isAvailable();
    EXPECT_EQ(available1, available2) << "isAvailable() should be stable across consecutive calls";
}

TEST(WindowsPDHGPUProbeTest, CapabilitiesRelationshipsAreConsistent)
{
    const PDHGPUProbe probe;
    const auto caps = probe.capabilities();

    EXPECT_EQ(caps.hasPerProcessMetrics, caps.hasEngineUtilization);    // Both from the one query (#5178)
    EXPECT_EQ(caps.hasPerProcessNpuMetrics, caps.hasPerProcessMetrics); // The same per-LUID counters (#1973)
    EXPECT_FALSE(caps.hasTemperature);
    EXPECT_FALSE(caps.hasPowerMetrics);
    EXPECT_FALSE(caps.hasClockSpeeds);
    EXPECT_FALSE(caps.hasFanSpeed);
}

TEST(WindowsPDHGPUProbeTest, MoveConstructionAndAssignmentTransferState)
{
    PDHGPUProbe probe;
    const bool availableBeforeMove = probe.isAvailable();

    PDHGPUProbe moved(std::move(probe));
    EXPECT_EQ(moved.isAvailable(), availableBeforeMove);
    EXPECT_NO_THROW([[maybe_unused]] const auto process = moved.readProcessGPUCounters());

    PDHGPUProbe assigned;
    assigned = std::move(moved);
    EXPECT_EQ(assigned.isAvailable(), availableBeforeMove);
    EXPECT_NO_THROW([[maybe_unused]] const auto process = assigned.readProcessGPUCounters());
}

// =============================================================================
// parseInstanceName: pure parsing, no probe/fake harness required. Covers malformed-shape
// branches not otherwise reachable via readProcessGPUCounters()'s malformed-name test, which
// only exercises names that already have a "_phys_" or "_engtype_" segment.
// =============================================================================

TEST(ParseInstanceNameTest, NoUnderscoreAfterPidIsInvalid)
{
    // "pid_" prefix present but nothing delimits the PID from what follows.
    EXPECT_FALSE(PDHGPUProbeImplDetail::parseInstanceName("pid_123").valid);
}

TEST(ParseInstanceNameTest, NoPhysOrEngtypeSuffixIsInvalid)
{
    // Valid pid_/luid_ prefix, but the instance name ends there with no _phys_ or _engtype_.
    EXPECT_FALSE(PDHGPUProbeImplDetail::parseInstanceName("pid_700_luid_0x0_0x1").valid);
}

TEST(ParseInstanceNameTest, EmptyLuidSegmentIsInvalid)
{
    EXPECT_FALSE(PDHGPUProbeImplDetail::parseInstanceName("pid_701_luid__phys_0_eng_0_engtype_3D").valid);
}

TEST(ParseInstanceNameTest, LuidPartsMissingHexPrefixAreInvalid)
{
    EXPECT_FALSE(PDHGPUProbeImplDetail::parseInstanceName("pid_702_luid_ABC_DEF_phys_0_eng_0_engtype_3D").valid);
}

TEST(ParseInstanceNameTest, PhysWithoutEngSuffixIsInvalid)
{
    // "_phys_0" followed by garbage instead of "_eng_".
    EXPECT_FALSE(PDHGPUProbeImplDetail::parseInstanceName("pid_703_luid_0x0_0x1_phys_0_garbage").valid);
}

TEST(ParseInstanceNameTest, EngWithNonDigitSuffixIsInvalid)
{
    EXPECT_FALSE(PDHGPUProbeImplDetail::parseInstanceName("pid_704_luid_0x0_0x1_phys_0_eng_x_engtype_3D").valid);
}

TEST(ParseInstanceNameTest, EngWithoutEngtypeSuffixIsInvalid)
{
    EXPECT_FALSE(PDHGPUProbeImplDetail::parseInstanceName("pid_705_luid_0x0_0x1_phys_0_eng_0_garbage").valid);
}

} // namespace
} // namespace Platform

// =============================================================================
// Injectable PDH fakes (testability)
// =============================================================================

namespace
{

struct FakeItem
{
    std::wstring name;
    DWORD cstatus = ERROR_SUCCESS;
    double doubleValue = 0.0;
    LONGLONG largeValue = 0;
};

struct FakeScenario
{
    std::unordered_map<std::wstring, bool> failToAdd;
    int addCounterCallCount = 0;
    std::vector<std::wstring> addedPaths; // Every counter path the query was asked to add (#1175)
    PDH_STATUS collectStatus = ERROR_SUCCESS;
    int collectCallCount = 0;
    std::unordered_map<PDH_HCOUNTER, std::vector<FakeItem>> items;
    std::unordered_map<PDH_HCOUNTER, int> extraMoreDataRounds;
    std::unordered_map<PDH_HCOUNTER, int> moreDataCallIndex;
    std::unordered_map<PDH_HCOUNTER, std::vector<DWORD>> moreDataRequiredSizes;
    std::unordered_map<PDH_HCOUNTER, std::vector<DWORD>> seenBufferSizes;
    std::unordered_map<PDH_HCOUNTER, std::vector<void*>> seenBufferPointers;
    int getArrayCallCount = 0;
    std::unordered_map<PDH_HCOUNTER, int> formattedReads; // Successful array reads, per counter (#5178)
    std::uintptr_t nextHandleValue = 1;
    /// When set for a counter, fakeGetFormattedCounterArray returns this status immediately
    /// (neither ERROR_SUCCESS nor PDH_MORE_DATA), simulating a hard PDH failure.
    std::unordered_map<PDH_HCOUNTER, PDH_STATUS> hardFailureStatus;
};

} // namespace

namespace Platform
{
namespace
{

using Impl = PDHGPUProbe::Impl;

// The WINAPI fakes are plain function pointers with no context argument, so they reach the test's
// scenario through this pointer.
thread_local FakeScenario* g_scenario = nullptr; // NOLINT(cppcoreguidelines-avoid-non-const-global-variables)

PDH_STATUS WINAPI fakeOpenQuery(LPCWSTR /*source*/, DWORD_PTR /*userData*/, PDH_HQUERY* query)
{
    // NOLINTNEXTLINE(performance-no-int-to-ptr) - a fake query handle the fakes never dereference
    *query = reinterpret_cast<PDH_HQUERY>(static_cast<std::uintptr_t>(1));
    return ERROR_SUCCESS;
}

PDH_STATUS WINAPI fakeCloseQuery(PDH_HQUERY /*query*/)
{
    return ERROR_SUCCESS;
}

PDH_STATUS WINAPI fakeAddEnglishCounter(PDH_HQUERY /*query*/, LPCWSTR path, DWORD_PTR /*userData*/, PDH_HCOUNTER* counter)
{
    ++g_scenario->addCounterCallCount;
    g_scenario->addedPaths.emplace_back(path);
    if (const auto it = g_scenario->failToAdd.find(path); it != g_scenario->failToAdd.end() && it->second)
    {
        *counter = nullptr;
        return static_cast<PDH_STATUS>(PDH_CSTATUS_NO_COUNTER);
    }
    // NOLINTNEXTLINE(performance-no-int-to-ptr) - a fake counter handle the fakes never dereference
    *counter = reinterpret_cast<PDH_HCOUNTER>(g_scenario->nextHandleValue++);
    return ERROR_SUCCESS;
}

PDH_STATUS WINAPI fakeCollectQueryData(PDH_HQUERY /*query*/)
{
    ++g_scenario->collectCallCount;
    return g_scenario->collectStatus;
}

PDH_STATUS WINAPI
fakeGetFormattedCounterArray(PDH_HCOUNTER counter, DWORD format, LPDWORD bufferSize, LPDWORD itemCount, PPDH_FMT_COUNTERVALUE_ITEM_W buffer)
{
    ++g_scenario->getArrayCallCount;
    if (const auto failIt = g_scenario->hardFailureStatus.find(counter); failIt != g_scenario->hardFailureStatus.end())
    {
        *itemCount = 0;
        return failIt->second;
    }
    static const std::vector<FakeItem> emptyList;
    const auto listIt = g_scenario->items.find(counter);
    const std::vector<FakeItem>& list = (listIt != g_scenario->items.end()) ? listIt->second : emptyList;

    if (list.empty())
    {
        g_scenario->seenBufferSizes[counter].push_back(*bufferSize);
        g_scenario->seenBufferPointers[counter].push_back(buffer);
        *itemCount = 0;
        ++g_scenario->formattedReads[counter];
        return ERROR_SUCCESS;
    }

    if (const auto more = g_scenario->extraMoreDataRounds.find(counter); more != g_scenario->extraMoreDataRounds.end() && more->second > 0)
    {
        --more->second;
        // Each forced retry advertises a larger requirement than the last, simulating
        // wildcard instances appearing between PdhCollectQueryData calls. A caller that
        // reused an earlier (smaller) reported size instead of the latest one would
        // under-allocate and fail on the eventual real read below.
        const int callIndex = ++g_scenario->moreDataCallIndex[counter];
        *bufferSize = static_cast<DWORD>(sizeof(PDH_FMT_COUNTERVALUE_ITEM_W) * (list.size() + static_cast<std::size_t>(callIndex)));
        g_scenario->moreDataRequiredSizes[counter].push_back(*bufferSize);
        return static_cast<PDH_STATUS>(PDH_MORE_DATA);
    }

    const auto needed = static_cast<DWORD>(sizeof(PDH_FMT_COUNTERVALUE_ITEM_W) * list.size());
    if (*bufferSize < needed || buffer == nullptr)
    {
        g_scenario->seenBufferSizes[counter].push_back(*bufferSize);
        g_scenario->seenBufferPointers[counter].push_back(buffer);
        *bufferSize = needed;
        return static_cast<PDH_STATUS>(PDH_MORE_DATA);
    }
    g_scenario->seenBufferSizes[counter].push_back(*bufferSize);
    g_scenario->seenBufferPointers[counter].push_back(buffer);

    *itemCount = static_cast<DWORD>(list.size());
    ++g_scenario->formattedReads[counter];
    for (std::size_t i = 0; i < list.size(); ++i)
    {
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-const-cast) - PDH's szName is LPWSTR, but callers only read it
        buffer[i].szName = const_cast<LPWSTR>(list[i].name.c_str());
        buffer[i].FmtValue.CStatus = list[i].cstatus;
        if ((format & PDH_FMT_LARGE) != 0)
        {
            // NOLINTNEXTLINE(cppcoreguidelines-pro-type-union-access) - PDH_FMT_LARGE selects largeValue
            buffer[i].FmtValue.largeValue = list[i].largeValue;
        }
        else
        {
            // NOLINTNEXTLINE(cppcoreguidelines-pro-type-union-access) - PDH_FMT_DOUBLE selects doubleValue
            buffer[i].FmtValue.doubleValue = list[i].doubleValue;
        }
    }
    return ERROR_SUCCESS;
}

std::unique_ptr<Impl> makeInjectedImpl()
{
    auto impl = std::make_unique<Impl>();
    impl->pdhOpenQuery = fakeOpenQuery;
    impl->pdhCloseQuery = fakeCloseQuery;
    impl->pdhAddEnglishCounter = fakeAddEnglishCounter;
    impl->pdhCollectQueryData = fakeCollectQueryData;
    impl->pdhGetFormattedCounterArray = fakeGetFormattedCounterArray;
    // NOLINTNEXTLINE(performance-no-int-to-ptr) - a fake query handle the fakes never dereference
    impl->query = reinterpret_cast<PDH_HQUERY>(static_cast<std::uintptr_t>(1));
    impl->initialized = true;
    impl->ensureCounters();
    impl->warmedUp = true;
    return impl;
}

class WindowsPDHGPUProbeInjectedTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        m_Scenario = std::make_unique<FakeScenario>();
        g_scenario = m_Scenario.get();
    }

    void TearDown() override
    {
        g_scenario = nullptr;
        m_Scenario.reset();
    }

    std::unique_ptr<FakeScenario> m_Scenario;
};

// The per-process counters are per adapter LUID, an NPU's or compute accelerator's among them, so the
// probe advertises per-process NPU data and utilization with the GPU's, and an uninitialised one
// nothing (#1973).
TEST_F(WindowsPDHGPUProbeInjectedTest, PerProcessNpuCapabilitiesComeWithThePerProcessCounters)
{
    const PDHGPUProbe processProbe(makeInjectedImpl());
    const auto processCaps = processProbe.capabilities();
    EXPECT_TRUE(processCaps.hasPerProcessMetrics);
    EXPECT_TRUE(processCaps.hasPerProcessNpuMetrics);
    EXPECT_TRUE(processCaps.hasPerProcessNpuUtilization);
    EXPECT_TRUE(processCaps.hasEngineUtilization);
    EXPECT_TRUE(perProcessNpuMetricsSupported(processCaps));
    EXPECT_TRUE(perProcessNpuUtilizationSupported(processCaps));

    const PDHGPUProbe uninitialised(std::make_unique<Impl>());
    const auto uninitialisedCaps = uninitialised.capabilities();
    EXPECT_FALSE(uninitialisedCaps.hasPerProcessNpuMetrics);
    EXPECT_FALSE(uninitialisedCaps.hasPerProcessNpuUtilization);
}

TEST_F(WindowsPDHGPUProbeInjectedTest, UninitializedImplReturnsEmptyWithoutTouchingFakes)
{
    // Impl::initialized stays false (default): readProcessGPUCounters() must bail out before
    // calling any PDH function at all.
    auto impl = std::make_unique<Impl>();
    impl->pdhOpenQuery = fakeOpenQuery;
    impl->pdhCloseQuery = fakeCloseQuery;
    impl->pdhAddEnglishCounter = fakeAddEnglishCounter;
    impl->pdhCollectQueryData = fakeCollectQueryData;
    impl->pdhGetFormattedCounterArray = fakeGetFormattedCounterArray;

    PDHGPUProbe probe(std::move(impl));
    EXPECT_FALSE(probe.isAvailable());
    EXPECT_TRUE(probe.readProcessGPUCounters().empty());
    EXPECT_EQ(m_Scenario->collectCallCount, 0) << "must bail out before collecting any data";
}

TEST_F(WindowsPDHGPUProbeInjectedTest, AllCountersFailingToAddReturnsEmptyWithNoCache)
{
    auto impl = std::make_unique<Impl>();
    impl->pdhOpenQuery = fakeOpenQuery;
    impl->pdhCloseQuery = fakeCloseQuery;
    impl->pdhAddEnglishCounter = fakeAddEnglishCounter;
    impl->pdhCollectQueryData = fakeCollectQueryData;
    impl->pdhGetFormattedCounterArray = fakeGetFormattedCounterArray;
    // NOLINTNEXTLINE(performance-no-int-to-ptr) - a fake query handle the fakes never dereference
    impl->query = reinterpret_cast<PDH_HQUERY>(static_cast<std::uintptr_t>(1));
    impl->initialized = true;
    // All three wildcard counters fail to add, so ensureCounters() returns false and
    // readProcessGPUCounters() must return early with no cached results yet (fresh probe).
    m_Scenario->failToAdd[Impl::UTILIZATION_COUNTER_PATH] = true;
    m_Scenario->failToAdd[Impl::DEDICATED_MEMORY_COUNTER_PATH] = true;
    m_Scenario->failToAdd[Impl::SHARED_MEMORY_COUNTER_PATH] = true;
    m_Scenario->failToAdd[Impl::ADAPTER_DEDICATED_COUNTER_PATH] = true;
    m_Scenario->failToAdd[Impl::ADAPTER_SHARED_COUNTER_PATH] = true;

    PDHGPUProbe probe(std::move(impl));
    EXPECT_TRUE(probe.readProcessGPUCounters().empty());
    EXPECT_EQ(m_Scenario->collectCallCount, 0) << "must bail out before ever collecting";
}

TEST_F(WindowsPDHGPUProbeInjectedTest, AllCountersFailingToAddReturnsStaleCacheWhenPresent)
{
    auto impl = std::make_unique<Impl>();
    impl->pdhOpenQuery = fakeOpenQuery;
    impl->pdhCloseQuery = fakeCloseQuery;
    impl->pdhAddEnglishCounter = fakeAddEnglishCounter;
    impl->pdhCollectQueryData = fakeCollectQueryData;
    impl->pdhGetFormattedCounterArray = fakeGetFormattedCounterArray;
    // NOLINTNEXTLINE(performance-no-int-to-ptr) - a fake query handle the fakes never dereference
    impl->query = reinterpret_cast<PDH_HQUERY>(static_cast<std::uintptr_t>(1));
    impl->initialized = true;
    // Pre-populate the cache directly, as if a prior successful read had happened, then make
    // all counters fail to add so ensureCounters() fails on this call -- exercises the "has a
    // stale cached result to log/return" branch, not just the empty-cache one above.
    ProcessGPUCounters cached;
    cached.pid = 900;
    cached.gpuUtilPercent = 50.0;
    impl->lastValidResults = {cached};
    impl->lastValidTimestamp = std::chrono::steady_clock::now();
    m_Scenario->failToAdd[Impl::UTILIZATION_COUNTER_PATH] = true;
    m_Scenario->failToAdd[Impl::DEDICATED_MEMORY_COUNTER_PATH] = true;
    m_Scenario->failToAdd[Impl::SHARED_MEMORY_COUNTER_PATH] = true;
    m_Scenario->failToAdd[Impl::ADAPTER_DEDICATED_COUNTER_PATH] = true;
    m_Scenario->failToAdd[Impl::ADAPTER_SHARED_COUNTER_PATH] = true;

    PDHGPUProbe probe(std::move(impl));
    const auto results = probe.readProcessGPUCounters();
    ASSERT_EQ(results.size(), 1U);
    EXPECT_EQ(results[0].pid, 900);
}

// =============================================================================
// One query, one collect per read (#5178)
// =============================================================================

TEST_F(WindowsPDHGPUProbeInjectedTest, OneQueryAddsEveryCounterTheSamplerReads)
{
    const auto impl = makeInjectedImpl();

    const std::vector<std::wstring> expected = {
        Impl::UTILIZATION_COUNTER_PATH,
        Impl::DEDICATED_MEMORY_COUNTER_PATH,
        Impl::SHARED_MEMORY_COUNTER_PATH,
        Impl::ADAPTER_DEDICATED_COUNTER_PATH,
        Impl::ADAPTER_SHARED_COUNTER_PATH,
    };
    EXPECT_EQ(m_Scenario->addedPaths, expected);
}

TEST_F(WindowsPDHGPUProbeInjectedTest, AFailedCounterIsRetriedAlone)
{
    // A counter that failed to add is retried on the next read, and the retry adds nothing else again.
    m_Scenario->failToAdd[Impl::ADAPTER_SHARED_COUNTER_PATH] = true;
    const auto impl = makeInjectedImpl();
    ASSERT_EQ(impl->adapterSharedCounter, nullptr);
    m_Scenario->addedPaths.clear();
    m_Scenario->failToAdd[Impl::ADAPTER_SHARED_COUNTER_PATH] = false;

    ASSERT_TRUE(impl->ensureCounters());

    EXPECT_EQ(m_Scenario->addedPaths, (std::vector<std::wstring>{Impl::ADAPTER_SHARED_COUNTER_PATH}));
}

// The per-process figures and the adapter ones come from the same collect, with the "GPU Engine" array
// formatted once for both -- not a collect and a format each, as the two queries were.
TEST_F(WindowsPDHGPUProbeInjectedTest, OneCollectServesTheAdapterAndProcessFigures)
{
    auto impl = makeInjectedImpl();
    const PDH_HCOUNTER utilization = impl->utilizationCounter;
    m_Scenario->items[utilization] = {
        {.name = L"pid_1400_luid_0x0_0x1_phys_0_eng_0_engtype_3D", .doubleValue = 25.0},
        {.name = L"pid_1401_luid_0x0_0x1_phys_0_eng_0_engtype_3D", .doubleValue = 10.0},
        {.name = L"pid_1401_luid_0x0_0x1_phys_0_eng_1_engtype_Copy", .doubleValue = 30.0},
    };
    m_Scenario->items[impl->dedicatedMemoryCounter] = {{.name = L"pid_1400_luid_0x0_0x1_phys_0", .largeValue = 2048}};
    m_Scenario->items[impl->adapterDedicatedCounter] = {{.name = L"luid_0x0_0x1_phys_0", .largeValue = 4096}};
    PDHGPUProbe probe(std::move(impl));

    auto results = probe.readProcessGPUCounters();

    EXPECT_EQ(m_Scenario->collectCallCount, 1);
    EXPECT_EQ(m_Scenario->formattedReads[utilization], 1) << "the GPU Engine array is formatted once";
    std::ranges::sort(results, {}, &ProcessGPUCounters::pid);
    ASSERT_EQ(results.size(), 2U);
    EXPECT_DOUBLE_EQ(results[0].gpuUtilPercent, 25.0);
    EXPECT_EQ(results[0].gpuMemoryBytes, 2048U);
    EXPECT_DOUBLE_EQ(results[1].gpuUtilPercent, 30.0) << "its busiest engine";
    // The adapter: engine 0 is 25 + 10 = 35 %, engine 1 30 %.
    EXPECT_DOUBLE_EQ(probe.adapterUtilization().at("GPU_0x0_0x1"), 35.0);
    EXPECT_TRUE(probe.adapterUtilizationCurrent());
    EXPECT_EQ(probe.adapterMemory().at("GPU_0x0_0x1").dedicatedBytes, 4096ULL);
}

// Every read collects afresh: no figure is left over from the read before.
TEST_F(WindowsPDHGPUProbeInjectedTest, EachReadCollectsAfresh)
{
    auto impl = makeInjectedImpl();
    const PDH_HCOUNTER utilization = impl->utilizationCounter;
    const PDH_HCOUNTER adapterShared = impl->adapterSharedCounter;
    m_Scenario->items[utilization] = {{.name = L"pid_1410_luid_0x0_0x1_phys_0_eng_0_engtype_3D", .doubleValue = 25.0}};
    m_Scenario->items[adapterShared] = {{.name = L"luid_0x0_0x1_phys_0", .largeValue = 100}};
    PDHGPUProbe probe(std::move(impl));
    ASSERT_EQ(probe.readProcessGPUCounters().size(), 1U);

    m_Scenario->items[utilization] = {{.name = L"pid_1410_luid_0x0_0x1_phys_0_eng_0_engtype_3D", .doubleValue = 60.0}};
    m_Scenario->items[adapterShared] = {{.name = L"luid_0x0_0x1_phys_0", .largeValue = 700}};
    const auto results = probe.readProcessGPUCounters();

    EXPECT_EQ(m_Scenario->collectCallCount, 2);
    ASSERT_EQ(results.size(), 1U);
    EXPECT_DOUBLE_EQ(results[0].gpuUtilPercent, 60.0);
    EXPECT_DOUBLE_EQ(probe.adapterUtilization().at("GPU_0x0_0x1"), 60.0);
    EXPECT_EQ(probe.adapterMemory().at("GPU_0x0_0x1").sharedBytes, 700ULL);
}

// The parsed instances name their adapter, engine and engine type by index in the probe's tables, so a
// read compares integers. Each distinct text is its own entry: LUIDs written differently stay apart, as
// the strings did, and the ids returned are the instance names' own text.
TEST_F(WindowsPDHGPUProbeInjectedTest, ParsedInstancesKeepEachDistinctLuidAndEngineApart)
{
    auto impl = makeInjectedImpl();
    m_Scenario->items[impl->utilizationCounter] = {
        {.name = L"pid_1500_luid_0x00000000_0x0000D3A0_phys_0_eng_1_engtype_3D", .doubleValue = 5.0},
        {.name = L"pid_1500_luid_0x00000000_0x0000D3A0_phys_0_eng_10_engtype_3D", .doubleValue = 7.0},
        {.name = L"pid_1500_luid_0x00000000_0x0000d3a0_phys_0_eng_1_engtype_Graphics_1", .doubleValue = 9.0},
        {.name = L"pid_1501_luid_0x00000000_0x0000D3A0_engtype_VideoDecode", .doubleValue = 4.0},
        {.name = L"pid_1501_luid_0x00000000_0x0000D3A0_engtype_VideoDecode", .doubleValue = 3.0},
    };
    PDHGPUProbe probe(std::move(impl));

    const auto results = probe.readProcessGPUCounters();

    std::unordered_map<std::string, const ProcessGPUCounters*> byKey;
    for (const auto& counter : results)
    {
        byKey[std::to_string(counter.pid) + counter.gpuId] = &counter;
    }
    ASSERT_EQ(byKey.size(), 3U);
    const ProcessGPUCounters* upper = byKey.at("1500GPU_0x00000000_0x0000D3A0");
    EXPECT_DOUBLE_EQ(upper->gpuUtilPercent, 7.0) << "eng_1 and eng_10 are different engines";
    EXPECT_EQ(upper->activeEngines, std::vector<std::string>{"3D"});
    const ProcessGPUCounters* lower = byKey.at("1500GPU_0x00000000_0x0000d3a0");
    EXPECT_DOUBLE_EQ(lower->gpuUtilPercent, 9.0);
    EXPECT_EQ(lower->activeEngines, std::vector<std::string>{"3D"}) << "Graphics_1 normalized";
    // The simplified format's engine is its type: two instances of it add up.
    EXPECT_DOUBLE_EQ(byKey.at("1501GPU_0x00000000_0x0000D3A0")->gpuUtilPercent, 7.0);

    const auto adapters = probe.adapterUtilization();
    ASSERT_EQ(adapters.size(), 2U);
    // eng_1 (5) and eng_10 (7) of the upper-case LUID, and engtype_VideoDecode (4 + 3)
    EXPECT_DOUBLE_EQ(adapters.at("GPU_0x00000000_0x0000D3A0"), 7.0);
    EXPECT_DOUBLE_EQ(adapters.at("GPU_0x00000000_0x0000d3a0"), 9.0);
}

// An adapter-memory instance name is converted and parsed once, malformed ones included, not on every
// read; the cache stays as small as the adapters' instances.
TEST_F(WindowsPDHGPUProbeInjectedTest, AdapterMemoryInstanceNamesAreParsedOnce)
{
    auto impl = makeInjectedImpl();
    const Impl& state = *impl;
    m_Scenario->items[impl->adapterDedicatedCounter] = {
        {.name = L"luid_0x0_0x1_phys_0", .largeValue = 300},
        {.name = L"luid_0x0_0x1_phys_1", .largeValue = 200},
        {.name = L"not_an_adapter_instance", .largeValue = 999},
    };
    PDHGPUProbe probe(std::move(impl));

    for (int read = 0; read < 3; ++read)
    {
        static_cast<void>(probe.readProcessGPUCounters());
        const auto memory = probe.adapterMemory();
        ASSERT_EQ(memory.size(), 1U);
        EXPECT_EQ(memory.at("GPU_0x0_0x1").dedicatedBytes, 500ULL);
    }
    EXPECT_EQ(state.adapterInstanceCache.size(), 3U);
    EXPECT_EQ(state.gpuIds.size(), 1U);
}

// Past MAX_STRING_TABLE_ENTRIES the tables start again, with every cache holding their indices, before a
// read: the read's figures are still right.
TEST_F(WindowsPDHGPUProbeInjectedTest, OversizedStringTablesStartAgainBeforeARead)
{
    auto impl = makeInjectedImpl();
    Impl& state = *impl;
    m_Scenario->items[impl->utilizationCounter] = {{.name = L"pid_1600_luid_0x0_0x1_phys_0_eng_0_engtype_3D", .doubleValue = 12.0}};
    m_Scenario->items[impl->adapterSharedCounter] = {{.name = L"luid_0x0_0x1_phys_0", .largeValue = 64}};
    PDHGPUProbe probe(std::move(impl));
    ASSERT_EQ(probe.readProcessGPUCounters().size(), 1U);

    for (std::size_t i = 0; i <= Impl::MAX_STRING_TABLE_ENTRIES; ++i)
    {
        static_cast<void>(state.engineKeys.intern("filler_" + std::to_string(i)));
    }
    const auto results = probe.readProcessGPUCounters();

    EXPECT_LT(state.engineKeys.size(), 10U) << "started again";
    ASSERT_EQ(results.size(), 1U);
    EXPECT_EQ(results[0].gpuId, "GPU_0x0_0x1");
    EXPECT_DOUBLE_EQ(results[0].gpuUtilPercent, 12.0);
    EXPECT_EQ(results[0].activeEngines, std::vector<std::string>{"3D"});
    EXPECT_DOUBLE_EQ(probe.adapterUtilization().at("GPU_0x0_0x1"), 12.0);
    EXPECT_EQ(probe.adapterMemory().at("GPU_0x0_0x1").sharedBytes, 64ULL);
}

// An intern that runs out of memory at any of its allocations leaves the table as it was: no index
// without its string, and every string interned before keeps its index (#5178).
TEST(WindowsPDHGPUStringTableTest, AnInternThatFailsToAllocateLeavesTheTableAsItWas)
{
#ifdef TASKSMACK_NO_ALLOCATOR_HOOK
    GTEST_SKIP() << TASKSMACK_NO_ALLOCATOR_HOOK;
#else
    // Longer than any small-string buffer, so the copies allocate.
    const std::string earlier = "GPU_0x00000000_0x0000d3a0_an_earlier_string";
    const std::string added = "GPU_0x00000000_0x0000d3a1_the_string_being_added";
    int failures = 0;
    for (std::int64_t nth = 0; nth < 16; ++nth)
    {
        PDHGPUProbeImplDetail::StringTable table;
        const std::uint32_t earlierIndex = table.intern(earlier);
        bool threw = false;
        {
            const ::TestSupport::FailAllocationAfter failing(nth);
            try
            {
                static_cast<void>(table.intern(added));
            }
            catch (const std::bad_alloc&)
            {
                threw = true;
            }
        }
        if (!threw)
        {
            break; // past the intern's last allocation
        }
        ++failures;
        EXPECT_EQ(table.size(), 1U) << "allocation " << nth;
        EXPECT_EQ(table.intern(earlier), earlierIndex) << "allocation " << nth;
        EXPECT_EQ(table.at(earlierIndex), earlier) << "allocation " << nth;
        // Retried, the string gets the next index and resolves to itself.
        const std::uint32_t addedIndex = table.intern(added);
        EXPECT_EQ(addedIndex, 1U) << "allocation " << nth;
        EXPECT_EQ(table.at(addedIndex), added) << "allocation " << nth;
        EXPECT_EQ(table.intern(added), addedIndex) << "allocation " << nth;
    }
    EXPECT_GE(failures, 2) << "Both the stored string and the map's entry were failed";
#endif
}

TEST_F(WindowsPDHGPUProbeInjectedTest, CollectQueryDataFailureReturnsCachedResults)
{
    auto impl = makeInjectedImpl();
    const PDH_HCOUNTER utilizationCounter = impl->utilizationCounter;
    m_Scenario->items[utilizationCounter] = {
        {.name = L"pid_800_luid_0x0_0x1_phys_0_eng_0_engtype_3D", .doubleValue = 44.0},
    };

    PDHGPUProbe probe(std::move(impl));
    const auto warmResults = probe.readProcessGPUCounters();
    ASSERT_EQ(warmResults.size(), 1U);
    EXPECT_EQ(warmResults[0].pid, 800);

    // Now force PdhCollectQueryData to fail; the probe must fall back to the cached result
    // from the successful read above rather than an empty list.
    m_Scenario->collectStatus = static_cast<PDH_STATUS>(PDH_CSTATUS_NO_INSTANCE);
    const auto failedResults = probe.readProcessGPUCounters();
    ASSERT_EQ(failedResults.size(), 1U);
    EXPECT_EQ(failedResults[0].pid, 800);
}

// =============================================================================
// Engine aggregation (#1033) and staleness (#1034)
// =============================================================================

TEST(ParseInstanceNameTest, EngineKeyIdentifiesTheEngineInEachFormat)
{
    EXPECT_EQ(PDHGPUProbeImplDetail::parseInstanceName("pid_1_luid_0x0_0x1_phys_0_eng_3_engtype_3D").engineKey, "phys_0_eng_3");
    EXPECT_EQ(PDHGPUProbeImplDetail::parseInstanceName("pid_1_luid_0x0_0x1_phys_1_eng_12_engtype_").engineKey, "phys_1_eng_12");
    EXPECT_EQ(PDHGPUProbeImplDetail::parseInstanceName("pid_1_luid_0x0_0x1_engtype_Copy").engineKey, "engtype_Copy");
    // Memory instances measure no engine.
    EXPECT_EQ(PDHGPUProbeImplDetail::parseInstanceName("pid_1_luid_0x0_0x1_phys_0").engineKey, "");
}

TEST_F(WindowsPDHGPUProbeInjectedTest, ProcessUtilizationIsItsBusiestEngineNotTheSum)
{
    // A video call: decode 40 %, 3D 20 %, copy 10 %. Engines run in parallel, so the process is
    // 40 % busy (Task Manager's figure), not 70 %.
    auto impl = makeInjectedImpl();
    m_Scenario->items[impl->utilizationCounter] = {
        {.name = L"pid_1000_luid_0x0_0x1_phys_0_eng_0_engtype_3D", .doubleValue = 20.0},
        {.name = L"pid_1000_luid_0x0_0x1_phys_0_eng_1_engtype_VideoDecode", .doubleValue = 40.0},
        {.name = L"pid_1000_luid_0x0_0x1_phys_0_eng_2_engtype_Copy", .doubleValue = 10.0},
    };
    PDHGPUProbe probe(std::move(impl));

    const auto results = probe.readProcessGPUCounters();
    ASSERT_EQ(results.size(), 1U);
    EXPECT_DOUBLE_EQ(results[0].gpuUtilPercent, 40.0);
    EXPECT_EQ(results[0].activeEngines.size(), 3U);
}

TEST_F(WindowsPDHGPUProbeInjectedTest, AdapterUtilizationSumsProcessesPerEngineThenTakesTheBusiest)
{
    // Two processes share the 3D engine (30 + 30 = 60 %); a third decodes at 50 %. The adapter is
    // 60 % busy, not 110 % clamped to 100.
    auto impl = makeInjectedImpl();
    m_Scenario->items[impl->utilizationCounter] = {
        {.name = L"pid_1100_luid_0x0_0x1_phys_0_eng_0_engtype_3D", .doubleValue = 30.0},
        {.name = L"pid_1101_luid_0x0_0x1_phys_0_eng_0_engtype_3D", .doubleValue = 30.0},
        {.name = L"pid_1102_luid_0x0_0x1_phys_0_eng_1_engtype_VideoDecode", .doubleValue = 50.0},
        {.name = L"pid_1103_luid_0x0_0x2_phys_0_eng_0_engtype_3D", .doubleValue = 5.0},
    };
    PDHGPUProbe probe(std::move(impl));
    static_cast<void>(probe.readProcessGPUCounters());

    const auto byAdapter = probe.adapterUtilization();
    ASSERT_EQ(byAdapter.size(), 2U);
    EXPECT_DOUBLE_EQ(byAdapter.at("GPU_0x0_0x1"), 60.0);
    EXPECT_DOUBLE_EQ(byAdapter.at("GPU_0x0_0x2"), 5.0);
}

TEST_F(WindowsPDHGPUProbeInjectedTest, AdapterUtilizationIsCappedAtOneHundred)
{
    // Per-process readings of one engine are sampled independently and can add up past 100.
    auto impl = makeInjectedImpl();
    m_Scenario->items[impl->utilizationCounter] = {
        {.name = L"pid_1200_luid_0x0_0x1_phys_0_eng_0_engtype_3D", .doubleValue = 70.0},
        {.name = L"pid_1201_luid_0x0_0x1_phys_0_eng_0_engtype_3D", .doubleValue = 45.0},
    };
    PDHGPUProbe probe(std::move(impl));
    static_cast<void>(probe.readProcessGPUCounters());

    EXPECT_DOUBLE_EQ(probe.adapterUtilization().at("GPU_0x0_0x1"), 100.0);
}

TEST_F(WindowsPDHGPUProbeInjectedTest, StaleCacheIsNotRepeatedAfterACollectFailure)
{
    // A failed collect may fall back to a recent result, but not to one older than
    // MAX_STALE_RESULTS_AGE: that repeated an old busy reading as a frozen flat line (#1034).
    auto impl = makeInjectedImpl();
    ProcessGPUCounters cached;
    cached.pid = 1300;
    cached.gpuUtilPercent = 80.0;
    impl->lastValidResults = {cached};
    impl->lastValidTimestamp = std::chrono::steady_clock::now() - Impl::MAX_STALE_RESULTS_AGE - std::chrono::seconds(1);
    impl->lastAdapterUtilization = {{"GPU_0x0_0x1", 80.0}};
    m_Scenario->collectStatus = static_cast<PDH_STATUS>(PDH_CSTATUS_NO_INSTANCE);
    PDHGPUProbe probe(std::move(impl));

    EXPECT_TRUE(probe.readProcessGPUCounters().empty());
    EXPECT_TRUE(probe.adapterUtilization().empty());
}

TEST_F(WindowsPDHGPUProbeInjectedTest, WarmUpCollectLeavesAdapterUtilizationUnread)
{
    // The warm-up collect has no rates: its adapter utilization is unread, not 0% and not a
    // reading left over from before a counter re-add (#1166).
    auto impl = makeInjectedImpl();
    impl->warmedUp = false;
    impl->lastAdapterUtilization = {{"GPU_0x0_0x1", 80.0}};
    m_Scenario->items[impl->utilizationCounter] = {
        {.name = L"pid_1310_luid_0x0_0x1_phys_0_eng_0_engtype_3D", .doubleValue = 5.0},
    };
    PDHGPUProbe probe(std::move(impl));

    static_cast<void>(probe.readProcessGPUCounters());
    EXPECT_TRUE(probe.adapterUtilization().empty());
    EXPECT_FALSE(probe.adapterUtilizationCurrent());

    // The next collect has rates.
    static_cast<void>(probe.readProcessGPUCounters());
    EXPECT_DOUBLE_EQ(probe.adapterUtilization().at("GPU_0x0_0x1"), 5.0);
    EXPECT_TRUE(probe.adapterUtilizationCurrent());
}

TEST_F(WindowsPDHGPUProbeInjectedTest, ASuccessfulCollectWithNoEngineActivityIsCurrentNotUnread)
{
    // PDH has GPU Engine instances only for processes using an adapter. A successful collect with
    // none is an idle GPU: current (so it publishes 0%), not unread like a warm-up (#1166).
    auto impl = makeInjectedImpl();
    impl->warmedUp = true;
    m_Scenario->items[impl->utilizationCounter] = {};
    PDHGPUProbe probe(std::move(impl));

    static_cast<void>(probe.readProcessGPUCounters());
    EXPECT_TRUE(probe.adapterUtilization().empty());
    EXPECT_TRUE(probe.adapterUtilizationCurrent());
}

// #1277 review: a failed GPU Engine array read says nothing about any adapter, so it must not count as
// "current" -- otherwise every mapped adapter would publish as idle 0% instead of a gap.
TEST_F(WindowsPDHGPUProbeInjectedTest, AFailedUtilizationArrayReadIsNotCurrent)
{
    auto impl = makeInjectedImpl();
    impl->warmedUp = true;
    m_Scenario->hardFailureStatus[impl->utilizationCounter] = static_cast<PDH_STATUS>(PDH_INVALID_HANDLE);
    PDHGPUProbe probe(std::move(impl));

    static_cast<void>(probe.readProcessGPUCounters());
    EXPECT_TRUE(probe.adapterUtilization().empty());
    EXPECT_FALSE(probe.adapterUtilizationCurrent());
}

// #1277 review: an adapter whose engine items all came back with a bad status was not idle; it was
// unread. Another adapter with a readable item keeps its reading.
TEST_F(WindowsPDHGPUProbeInjectedTest, AnAdapterWithOnlyUnreadableEngineItemsIsUnreadNotIdle)
{
    auto impl = makeInjectedImpl();
    impl->warmedUp = true;
    m_Scenario->items[impl->utilizationCounter] = {
        {.name = L"pid_610_luid_0x0_0x1_phys_0_eng_0_engtype_3D", .cstatus = PDH_CSTATUS_INVALID_DATA, .doubleValue = 50.0},
        {.name = L"pid_611_luid_0x0_0x2_phys_0_eng_0_engtype_3D", .doubleValue = 7.0},
    };
    PDHGPUProbe probe(std::move(impl));

    static_cast<void>(probe.readProcessGPUCounters());
    EXPECT_TRUE(probe.adapterUtilizationCurrent());
    EXPECT_FALSE(probe.adapterUtilization().contains("GPU_0x0_0x1"));
    EXPECT_TRUE(probe.adapterUtilizationUnread().contains("GPU_0x0_0x1"));
    EXPECT_DOUBLE_EQ(probe.adapterUtilization().at("GPU_0x0_0x2"), 7.0);
    EXPECT_FALSE(probe.adapterUtilizationUnread().contains("GPU_0x0_0x2"));
}

TEST_F(WindowsPDHGPUProbeInjectedTest, WarmUpDoesNotMakeAnOldProcessCacheLookFresh)
{
    // The warm-up after a counter re-add used to return the cached per-process results and stamp
    // them as just read, so results from long before stood in for another staleness window.
    auto impl = makeInjectedImpl();
    impl->warmedUp = false;
    ProcessGPUCounters old;
    old.pid = 4242;
    impl->lastValidResults = {old};
    impl->lastValidTimestamp = std::chrono::steady_clock::now() - std::chrono::minutes{5};
    PDHGPUProbe probe(std::move(impl));

    EXPECT_TRUE(probe.readProcessGPUCounters().empty());
}

TEST_F(WindowsPDHGPUProbeInjectedTest, AFailedCollectClearsTheAdapterReadingsEvenWithAFreshProcessCache)
{
    // A failed collect may hand back the recent per-process results (#1034), but the adapter's
    // utilization and memory were not read: reusing them made a stale value look fresh (#1166).
    auto impl = makeInjectedImpl();
    m_Scenario->items[impl->utilizationCounter] = {
        {.name = L"pid_1320_luid_0x0_0x1_phys_0_eng_0_engtype_3D", .doubleValue = 30.0},
    };
    m_Scenario->items[impl->adapterSharedCounter] = {{.name = L"luid_0x0_0x1_phys_0", .largeValue = 1234}};
    // A per-process cache recent enough to stand in for the failed collect below.
    ProcessGPUCounters recent;
    recent.pid = 1320;
    impl->lastValidResults = {recent};
    impl->lastValidTimestamp = std::chrono::steady_clock::now();
    PDHGPUProbe probe(std::move(impl));
    static_cast<void>(probe.readProcessGPUCounters());
    ASSERT_FALSE(probe.adapterUtilization().empty());
    ASSERT_FALSE(probe.adapterMemory().empty());

    m_Scenario->collectStatus = static_cast<PDH_STATUS>(PDH_CSTATUS_NO_INSTANCE);
    const auto cached = probe.readProcessGPUCounters();

    EXPECT_EQ(cached.size(), 1U) << "the recent per-process results still stand in";
    EXPECT_TRUE(probe.adapterUtilization().empty());
    EXPECT_TRUE(probe.adapterMemory().empty());
}

TEST_F(WindowsPDHGPUProbeInjectedTest, NoActiveCountersClearsTheAdapterReadings)
{
    auto impl = std::make_unique<Impl>();
    impl->pdhOpenQuery = fakeOpenQuery;
    impl->pdhCloseQuery = fakeCloseQuery;
    impl->pdhAddEnglishCounter = fakeAddEnglishCounter;
    impl->pdhCollectQueryData = fakeCollectQueryData;
    impl->pdhGetFormattedCounterArray = fakeGetFormattedCounterArray;
    // NOLINTNEXTLINE(performance-no-int-to-ptr) - a fake query handle the fakes never dereference
    impl->query = reinterpret_cast<PDH_HQUERY>(static_cast<std::uintptr_t>(1));
    impl->initialized = true;
    impl->lastAdapterUtilization = {{"GPU_0x0_0x1", 80.0}};
    impl->lastAdapterMemory = {{"GPU_0x0_0x1", {.dedicatedBytes = 1, .sharedBytes = 2}}};
    m_Scenario->failToAdd[Impl::UTILIZATION_COUNTER_PATH] = true;
    m_Scenario->failToAdd[Impl::DEDICATED_MEMORY_COUNTER_PATH] = true;
    m_Scenario->failToAdd[Impl::SHARED_MEMORY_COUNTER_PATH] = true;
    m_Scenario->failToAdd[Impl::ADAPTER_DEDICATED_COUNTER_PATH] = true;
    m_Scenario->failToAdd[Impl::ADAPTER_SHARED_COUNTER_PATH] = true;
    PDHGPUProbe probe(std::move(impl));

    static_cast<void>(probe.readProcessGPUCounters());

    EXPECT_TRUE(probe.adapterUtilization().empty());
    EXPECT_TRUE(probe.adapterMemory().empty());
}

TEST(ParseAdapterInstanceLuidTest, AcceptsAdapterInstancesOnly)
{
    EXPECT_EQ(PDHGPUProbeImplDetail::parseAdapterInstanceLuid("luid_0x00000000_0x0001752D_phys_0"), "0x00000000_0x0001752D");
    EXPECT_EQ(PDHGPUProbeImplDetail::parseAdapterInstanceLuid("luid_0x0_0x1_phys_12"), "0x0_0x1");
    EXPECT_TRUE(PDHGPUProbeImplDetail::parseAdapterInstanceLuid("pid_1_luid_0x0_0x1_phys_0").empty());
    EXPECT_TRUE(PDHGPUProbeImplDetail::parseAdapterInstanceLuid("luid_0x0_0x1").empty());
    EXPECT_TRUE(PDHGPUProbeImplDetail::parseAdapterInstanceLuid("luid_0xZZ_0x1_phys_0").empty());
    EXPECT_TRUE(PDHGPUProbeImplDetail::parseAdapterInstanceLuid("luid_0x0_0x1_phys_").empty());
    EXPECT_TRUE(PDHGPUProbeImplDetail::parseAdapterInstanceLuid("luid_0x_0x1_phys_0").empty());
}

TEST_F(WindowsPDHGPUProbeInjectedTest, AdapterMemoryIsReadFromTheAdapterCounters)
{
    // The GPU tab's Memory line used to be TaskSmack's own usage (DXGI QueryVideoMemoryInfo);
    // it now comes from the adapter-wide counters, summed over physical nodes (#1029).
    auto impl = makeInjectedImpl();
    ASSERT_NE(impl->adapterDedicatedCounter, nullptr);
    ASSERT_NE(impl->adapterSharedCounter, nullptr);
    m_Scenario->items[impl->adapterDedicatedCounter] = {
        {.name = L"luid_0x0_0x1_phys_0", .largeValue = 300},
        {.name = L"luid_0x0_0x2_phys_0", .largeValue = 5000},
    };
    m_Scenario->items[impl->adapterSharedCounter] = {
        {.name = L"luid_0x0_0x1_phys_0", .largeValue = 1000},
        {.name = L"luid_0x0_0x1_phys_1", .largeValue = 500},
        {.name = L"not_an_adapter_instance", .largeValue = 999},
    };
    PDHGPUProbe probe(std::move(impl));
    static_cast<void>(probe.readProcessGPUCounters());

    const auto memory = probe.adapterMemory();
    ASSERT_EQ(memory.size(), 2U);
    EXPECT_EQ(memory.at("GPU_0x0_0x1").dedicatedBytes, 300ULL);
    EXPECT_EQ(memory.at("GPU_0x0_0x1").sharedBytes, 1500ULL);
    EXPECT_TRUE(memory.at("GPU_0x0_0x1").dedicatedRead);
    EXPECT_TRUE(memory.at("GPU_0x0_0x1").sharedRead);
    EXPECT_EQ(memory.at("GPU_0x0_0x2").dedicatedBytes, 5000ULL);
    EXPECT_TRUE(memory.at("GPU_0x0_0x2").dedicatedRead);
    EXPECT_FALSE(memory.at("GPU_0x0_0x2").sharedRead) << "no shared item for this adapter";
}

TEST_F(WindowsPDHGPUProbeInjectedTest, AZeroByteAdapterItemIsAReadingAndAFailedSegmentIsUnread)
{
    // #1246: an idle adapter's 0 B is a reading, so its entry exists with that segment read. A
    // segment whose array failed is unread for every adapter, even where the other one was read.
    auto impl = makeInjectedImpl();
    m_Scenario->items[impl->adapterDedicatedCounter] = {
        {.name = L"luid_0x0_0x1_phys_0", .largeValue = 0},
        {.name = L"luid_0x0_0x2_phys_0", .cstatus = PDH_CSTATUS_INVALID_DATA, .largeValue = 77},
    };
    m_Scenario->hardFailureStatus[impl->adapterSharedCounter] = static_cast<PDH_STATUS>(PDH_CSTATUS_NO_OBJECT);
    PDHGPUProbe probe(std::move(impl));

    static_cast<void>(probe.readProcessGPUCounters());

    const auto memory = probe.adapterMemory();
    ASSERT_EQ(memory.size(), 1U) << "a bad-status item is not a reading";
    const auto& usage = memory.at("GPU_0x0_0x1");
    EXPECT_TRUE(usage.dedicatedRead);
    EXPECT_EQ(usage.dedicatedBytes, 0ULL);
    EXPECT_FALSE(usage.sharedRead);
}

TEST_F(WindowsPDHGPUProbeInjectedTest, AdapterMemoryIsCollectedWhenOnlyTheAdapterCountersAreAvailable)
{
    // With the engine and process-memory counters unavailable, the adapter counters alone must
    // still be collected, or the GPU tab's Memory line reads zero (#1029).
    m_Scenario->failToAdd[Impl::UTILIZATION_COUNTER_PATH] = true;
    m_Scenario->failToAdd[Impl::DEDICATED_MEMORY_COUNTER_PATH] = true;
    m_Scenario->failToAdd[Impl::SHARED_MEMORY_COUNTER_PATH] = true;
    auto impl = makeInjectedImpl();
    ASSERT_EQ(impl->utilizationCounter, nullptr);
    ASSERT_NE(impl->adapterSharedCounter, nullptr);
    m_Scenario->items[impl->adapterSharedCounter] = {{.name = L"luid_0x0_0x1_phys_0", .largeValue = 1234}};
    PDHGPUProbe probe(std::move(impl));

    static_cast<void>(probe.readProcessGPUCounters());

    const auto memory = probe.adapterMemory();
    ASSERT_EQ(memory.size(), 1U);
    EXPECT_EQ(memory.at("GPU_0x0_0x1").sharedBytes, 1234ULL);
}

TEST_F(WindowsPDHGPUProbeInjectedTest, AdapterMemoryIsReadOnTheWarmUpCollect)
{
    // The adapter memory counters are gauges, so the first collect already has them; skipping
    // them during warm-up published the first GPU refresh with 0 bytes in use (#1029).
    auto impl = makeInjectedImpl();
    impl->warmedUp = false;
    m_Scenario->items[impl->adapterSharedCounter] = {{.name = L"luid_0x0_0x1_phys_0", .largeValue = 1234}};
    m_Scenario->items[impl->utilizationCounter] = {
        {.name = L"pid_802_luid_0x0_0x1_phys_0_eng_0_engtype_3D", .doubleValue = 5.0},
    };
    PDHGPUProbe probe(std::move(impl));

    const auto results = probe.readProcessGPUCounters();

    // Utilization is still a warm-up: no process rates yet.
    EXPECT_TRUE(results.empty());
    EXPECT_TRUE(probe.adapterUtilization().empty());
    const auto memory = probe.adapterMemory();
    ASSERT_EQ(memory.size(), 1U);
    EXPECT_EQ(memory.at("GPU_0x0_0x1").sharedBytes, 1234ULL);
}

TEST_F(WindowsPDHGPUProbeInjectedTest, MemoryCounterSkipsFailingCstatusAndMalformedNames)
{
    auto impl = makeInjectedImpl();
    m_Scenario->items[impl->dedicatedMemoryCounter] = {
        {.name = L"pid_801_luid_0x0_0x1_phys_0", .cstatus = PDH_CSTATUS_INVALID_DATA, .largeValue = 999},
        {.name = L"garbage_no_pid_here", .largeValue = 111},
        {.name = L"pid_802_luid_0x0_0x1_phys_0", .cstatus = PDH_CSTATUS_NEW_DATA, .largeValue = 4096},
    };
    m_Scenario->items[impl->utilizationCounter] = {
        {.name = L"pid_802_luid_0x0_0x1_phys_0_eng_0_engtype_3D", .doubleValue = 5.0},
    };

    PDHGPUProbe probe(std::move(impl));
    const auto results = probe.readProcessGPUCounters();

    ASSERT_EQ(results.size(), 1U);
    EXPECT_EQ(results[0].pid, 802);
    EXPECT_EQ(results[0].gpuMemoryBytes, 4096U);
}

// #1164: a process's dedicated and shared GPU memory are reported apart, as the adapter's are, so
// Domain can compare each with the adapter's matching figure instead of a sum that could exceed it.
TEST_F(WindowsPDHGPUProbeInjectedTest, DedicatedAndSharedMemoryAreKeptApart)
{
    auto impl = makeInjectedImpl();
    m_Scenario->items[impl->dedicatedMemoryCounter] = {{.name = L"pid_802_luid_0x0_0x1_phys_0", .largeValue = 4096}};
    m_Scenario->items[impl->sharedMemoryCounter] = {{.name = L"pid_802_luid_0x0_0x1_phys_0", .largeValue = 1000}};
    m_Scenario->items[impl->utilizationCounter] = {
        {.name = L"pid_802_luid_0x0_0x1_phys_0_eng_0_engtype_3D", .doubleValue = 5.0},
    };

    PDHGPUProbe probe(std::move(impl));
    const auto results = probe.readProcessGPUCounters();

    ASSERT_EQ(results.size(), 1U);
    EXPECT_EQ(results[0].gpuMemoryBytes, 4096U);
    EXPECT_EQ(results[0].gpuSharedMemoryBytes, 1000U);
}

TEST_F(WindowsPDHGPUProbeInjectedTest, ReadCounterArrayHardFailureIsTreatedAsNoData)
{
    auto impl = makeInjectedImpl();
    m_Scenario->hardFailureStatus[impl->utilizationCounter] = static_cast<PDH_STATUS>(PDH_CSTATUS_NO_OBJECT);

    PDHGPUProbe probe(std::move(impl));
    std::vector<ProcessGPUCounters> results;
    EXPECT_NO_THROW(results = probe.readProcessGPUCounters());
    EXPECT_TRUE(results.empty());
}

TEST_F(WindowsPDHGPUProbeInjectedTest, ReadCounterArrayExhaustingRetriesReturnsNoData)
{
    auto impl = makeInjectedImpl();
    const PDH_HCOUNTER utilizationCounter = impl->utilizationCounter;
    // More forced PDH_MORE_DATA rounds than readCounterArray's 3-attempt retry loop allows,
    // so every attempt fails and the loop must exit via its final `return nullptr;` rather
    // than looping forever or crashing.
    m_Scenario->extraMoreDataRounds[utilizationCounter] = 5;
    m_Scenario->items[utilizationCounter] = {
        {.name = L"pid_803_luid_0x0_0x1_phys_0_eng_0_engtype_3D", .doubleValue = 7.0},
    };

    PDHGPUProbe probe(std::move(impl));
    std::vector<ProcessGPUCounters> results;
    EXPECT_NO_THROW(results = probe.readProcessGPUCounters());
    EXPECT_TRUE(results.empty());
}

TEST_F(WindowsPDHGPUProbeInjectedTest, ResizesBufferOnPdhMoreDataThenSucceeds)
{
    auto impl = makeInjectedImpl();
    const PDH_HCOUNTER utilizationCounter = impl->utilizationCounter;
    m_Scenario->extraMoreDataRounds[utilizationCounter] = 2;
    m_Scenario->items[utilizationCounter] = {
        {.name = L"pid_100_luid_0x0_0x1_phys_0_eng_0_engtype_3D", .doubleValue = 42.0},
    };

    PDHGPUProbe probe(std::move(impl));
    const auto results = probe.readProcessGPUCounters();

    ASSERT_EQ(results.size(), 1U);
    EXPECT_EQ(results[0].pid, 100);
    EXPECT_DOUBLE_EQ(results[0].gpuUtilPercent, 42.0);
    EXPECT_GE(m_Scenario->getArrayCallCount, 3);

    const auto& requiredSizes = m_Scenario->moreDataRequiredSizes[utilizationCounter];
    ASSERT_EQ(requiredSizes.size(), 2U);
    EXPECT_LT(requiredSizes[0], requiredSizes[1]) << "each retry should report a larger requirement than the last";

    const auto firstReadSizes = m_Scenario->seenBufferSizes[utilizationCounter];
    const auto firstReadPtrs = m_Scenario->seenBufferPointers[utilizationCounter];
    ASSERT_FALSE(firstReadSizes.empty());
    ASSERT_EQ(firstReadSizes.size(), firstReadPtrs.size());
    EXPECT_EQ(firstReadSizes.back(), requiredSizes.back())
        << "the eventual successful read must use a buffer sized to the largest reported requirement, not an earlier one";

    m_Scenario->seenBufferSizes[utilizationCounter].clear();
    m_Scenario->seenBufferPointers[utilizationCounter].clear();
    const auto secondResults = probe.readProcessGPUCounters();
    ASSERT_EQ(secondResults.size(), 1U);

    const auto secondReadSizes = m_Scenario->seenBufferSizes[utilizationCounter];
    const auto secondReadPtrs = m_Scenario->seenBufferPointers[utilizationCounter];
    ASSERT_FALSE(secondReadSizes.empty());
    ASSERT_EQ(secondReadSizes.size(), secondReadPtrs.size());
    EXPECT_GE(secondReadSizes.front(), static_cast<DWORD>(sizeof(PDH_FMT_COUNTERVALUE_ITEM_W)));
    EXPECT_NE(secondReadPtrs.front(), nullptr);
    EXPECT_EQ(secondReadSizes.front(), firstReadSizes.back());
    EXPECT_EQ(secondReadPtrs.front(), firstReadPtrs.back());
}

TEST_F(WindowsPDHGPUProbeInjectedTest, MalformedInstanceNamesAreSkippedWithoutCrashing)
{
    auto impl = makeInjectedImpl();
    m_Scenario->items[impl->utilizationCounter] = {
        {.name = L"garbage_no_pid_here", .doubleValue = 10.0},
        {.name = L"", .doubleValue = 5.0},
        {.name = L"pid_12x_luid_0x0_0x2_phys_0_eng_0_engtype_3D", .doubleValue = 12.0},
        {.name = L"pid_123_junk", .doubleValue = 13.0},
        {.name = L"pid_201_luid_not-a-luid_engtype_3D", .doubleValue = 14.0},
        {.name = L"garbage_pid_202_luid_0x0_0x2_phys_0_eng_0_engtype_3D", .doubleValue = 16.0},
        {.name = L"pid_203_luid_0xGG_0x1_phys_0_eng_0_engtype_3D", .doubleValue = 17.0},
        {.name = L"pid_209_luid_0x0_0x1junk_phys_0_eng_0_engtype_3D", .doubleValue = 23.0},
        {.name = L"pid_204_junk_luid_0x0_0x1_phys_0", .doubleValue = 18.0},
        {.name = L"pid_205_luid_0x0_0x1_phys_", .doubleValue = 19.0},
        {.name = L"pid_208_luid_0x0_0x1_phys_x_eng_0_engtype_3D", .doubleValue = 22.0},
        {.name = L"pid_200_luid_0x0_0x2_phys_0_eng_0_engtype_3D", .doubleValue = 15.0},
    };

    PDHGPUProbe probe(std::move(impl));
    std::vector<ProcessGPUCounters> results;
    EXPECT_NO_THROW(results = probe.readProcessGPUCounters());

    ASSERT_EQ(results.size(), 1U);
    EXPECT_EQ(results[0].pid, 200);
    EXPECT_DOUBLE_EQ(results[0].gpuUtilPercent, 15.0);
}

TEST_F(WindowsPDHGPUProbeInjectedTest, EmptyEngineTypeSuffixIsValidWithUnnamedEngine)
{
    // Real-world Intel Arc driver instance names observed via `Get-Counter -ListSet "GPU
    // Engine"`: several engine indices (e.g. eng_7 through eng_13) report a trailing
    // "_engtype_" with nothing after it because Windows hasn't assigned that engine index a
    // named type yet. These are well-formed, valid PDH instances - dropping them undercounts
    // total GPU utilization for any process using those engines. Both the "_phys_..._eng_N_
    // engtype_" and the simplified "_engtype_" (no "_phys_") shapes must accept an empty type.
    auto impl = makeInjectedImpl();
    m_Scenario->items[impl->utilizationCounter] = {
        {.name = L"pid_206_luid_0x0_0x1_engtype_", .doubleValue = 20.0},
        {.name = L"pid_207_luid_0x0_0x1_phys_0_eng_0_engtype_", .doubleValue = 21.0},
    };

    PDHGPUProbe probe(std::move(impl));
    auto results = probe.readProcessGPUCounters();
    std::ranges::sort(results, {}, &ProcessGPUCounters::pid);

    ASSERT_EQ(results.size(), 2U);
    EXPECT_EQ(results[0].pid, 206);
    EXPECT_DOUBLE_EQ(results[0].gpuUtilPercent, 20.0);
    EXPECT_TRUE(results[0].activeEngines.empty());
    EXPECT_EQ(results[1].pid, 207);
    EXPECT_DOUBLE_EQ(results[1].gpuUtilPercent, 21.0);
    EXPECT_TRUE(results[1].activeEngines.empty());
}

TEST_F(WindowsPDHGPUProbeInjectedTest, SimplifiedFormatWithoutPhysSuffixIsParsed)
{
    // Some drivers emit "pid_<N>_luid_<...>_engtype_<T>" with no "_phys_" segment at all;
    // this is the only path through parseInstanceName() that accepts that shape, so it needs
    // its own positive coverage alongside the malformed-simplified-format cases above.
    auto impl = makeInjectedImpl();
    m_Scenario->items[impl->utilizationCounter] = {
        {.name = L"pid_600_luid_0x0_0x1_engtype_3D", .doubleValue = 33.0},
    };

    PDHGPUProbe probe(std::move(impl));
    const auto results = probe.readProcessGPUCounters();

    ASSERT_EQ(results.size(), 1U);
    EXPECT_EQ(results[0].pid, 600);
    EXPECT_DOUBLE_EQ(results[0].gpuUtilPercent, 33.0);
    ASSERT_EQ(results[0].activeEngines.size(), 1U);
    EXPECT_EQ(results[0].activeEngines[0], "3D");
}

TEST_F(WindowsPDHGPUProbeInjectedTest, SamePidDifferentLuidAggregatesSeparately)
{
    auto impl = makeInjectedImpl();
    m_Scenario->items[impl->utilizationCounter] = {
        {.name = L"pid_300_luid_0x0_0x1_phys_0_eng_0_engtype_3D", .doubleValue = 20.0},
        {.name = L"pid_300_luid_0x0_0x2_phys_0_eng_0_engtype_3D", .doubleValue = 30.0},
    };

    PDHGPUProbe probe(std::move(impl));
    const auto results = probe.readProcessGPUCounters();

    ASSERT_EQ(results.size(), 2U);
    std::unordered_map<std::string, double> utilByGpu;
    for (const auto& r : results)
    {
        EXPECT_EQ(r.pid, 300);
        utilByGpu[r.gpuId] = r.gpuUtilPercent;
    }
    EXPECT_NE(results[0].gpuId, results[1].gpuId);
    EXPECT_DOUBLE_EQ(utilByGpu["GPU_0x0_0x1"], 20.0);
    EXPECT_DOUBLE_EQ(utilByGpu["GPU_0x0_0x2"], 30.0);
}

TEST_F(WindowsPDHGPUProbeInjectedTest, MissingCounterReturnsPartialDataThenRecoversOnRetry)
{
    auto impl = std::make_unique<Impl>();
    impl->pdhOpenQuery = fakeOpenQuery;
    impl->pdhCloseQuery = fakeCloseQuery;
    impl->pdhAddEnglishCounter = fakeAddEnglishCounter;
    impl->pdhCollectQueryData = fakeCollectQueryData;
    impl->pdhGetFormattedCounterArray = fakeGetFormattedCounterArray;
    // NOLINTNEXTLINE(performance-no-int-to-ptr) - a fake query handle the fakes never dereference
    impl->query = reinterpret_cast<PDH_HQUERY>(static_cast<std::uintptr_t>(1));
    impl->initialized = true;

    m_Scenario->failToAdd[Impl::DEDICATED_MEMORY_COUNTER_PATH] = true;
    impl->ensureCounters();
    impl->warmedUp = true;
    ASSERT_NE(impl->utilizationCounter, nullptr);
    ASSERT_EQ(impl->dedicatedMemoryCounter, nullptr);

    m_Scenario->items[impl->utilizationCounter] = {
        {.name = L"pid_400_luid_0x0_0x1_phys_0_eng_0_engtype_3D", .doubleValue = 25.0},
    };

    PDHGPUProbe probe(std::move(impl));
    const auto firstResults = probe.readProcessGPUCounters();
    ASSERT_EQ(firstResults.size(), 1U);
    EXPECT_EQ(firstResults[0].pid, 400);
    EXPECT_DOUBLE_EQ(firstResults[0].gpuUtilPercent, 25.0);
    EXPECT_EQ(firstResults[0].gpuMemoryBytes, 0U);

    m_Scenario->failToAdd[Impl::DEDICATED_MEMORY_COUNTER_PATH] = false;
    // NOLINTNEXTLINE(performance-no-int-to-ptr) - a fake counter handle the fakes never dereference
    auto* const expectedDedicatedHandle = reinterpret_cast<PDH_HCOUNTER>(m_Scenario->nextHandleValue);
    m_Scenario->items[expectedDedicatedHandle] = {
        {.name = L"pid_400_luid_0x0_0x1_phys_0", .largeValue = 1234},
    };

    const auto secondResults = probe.readProcessGPUCounters();
    ASSERT_EQ(secondResults.size(), 1U);
    EXPECT_EQ(secondResults[0].gpuMemoryBytes, 1234U);
    EXPECT_DOUBLE_EQ(secondResults[0].gpuUtilPercent, 25.0);
}

TEST_F(WindowsPDHGPUProbeInjectedTest, ItemsWithFailingCStatusAreSkipped)
{
    auto impl = makeInjectedImpl();
    m_Scenario->items[impl->utilizationCounter] = {
        {.name = L"pid_500_luid_0x0_0x1_phys_0_eng_0_engtype_3D", .cstatus = PDH_CSTATUS_INVALID_DATA, .doubleValue = 999.0},
        {.name = L"pid_500_luid_0x0_0x1_phys_0_eng_1_engtype_Compute", .cstatus = PDH_CSTATUS_NEW_DATA, .doubleValue = 8.0},
    };

    PDHGPUProbe probe(std::move(impl));
    const auto results = probe.readProcessGPUCounters();

    ASSERT_EQ(results.size(), 1U);
    EXPECT_DOUBLE_EQ(results[0].gpuUtilPercent, 8.0);
}

// =============================================================================
// instanceForAt's positional-slot shortcut (see PDHGPUProbeImpl.h): a second call with the
// same item at the same array index should skip the hash-map lookup entirely; anything else
// (reordering, or content changing at a fixed index) must still produce correct data by
// falling back to the hash-map path, never a stale/wrong answer.
// =============================================================================

TEST_F(WindowsPDHGPUProbeInjectedTest, RepeatedIdenticalOrderHitsPositionalCacheOnSecondCall)
{
    auto impl = makeInjectedImpl();
    m_Scenario->items[impl->utilizationCounter] = {
        {.name = L"pid_900_luid_0x0_0x1_phys_0_eng_0_engtype_3D", .doubleValue = 10.0},
        {.name = L"pid_901_luid_0x0_0x1_phys_0_eng_0_engtype_Compute", .doubleValue = 20.0},
    };

    PDHGPUProbe probe(std::move(impl));
    const auto first = probe.readProcessGPUCounters();
    ASSERT_EQ(first.size(), 2U);

    const auto statsAfterFirst = probe.instanceCacheStats();
    const auto second = probe.readProcessGPUCounters();
    const auto statsAfterSecond = probe.instanceCacheStats();

    ASSERT_EQ(second.size(), 2U);
    // Same items, same order: the second call's 2 lookups should be positional hits, and
    // must NOT touch the underlying hash map at all (its hit/miss counters stay unchanged).
    EXPECT_EQ(statsAfterSecond.positionalHits - statsAfterFirst.positionalHits, 2U);
    EXPECT_EQ(statsAfterSecond.hits, statsAfterFirst.hits);
    EXPECT_EQ(statsAfterSecond.misses, statsAfterFirst.misses);
}

TEST_F(WindowsPDHGPUProbeInjectedTest, ReorderedItemsStillProduceCorrectDataViaFallback)
{
    auto impl = makeInjectedImpl();
    const PDH_HCOUNTER utilizationCounter = impl->utilizationCounter;
    m_Scenario->items[utilizationCounter] = {
        {.name = L"pid_910_luid_0x0_0x1_phys_0_eng_0_engtype_3D", .doubleValue = 11.0},
        {.name = L"pid_911_luid_0x0_0x1_phys_0_eng_0_engtype_Compute", .doubleValue = 22.0},
    };

    PDHGPUProbe probe(std::move(impl));
    const auto first = probe.readProcessGPUCounters();
    ASSERT_EQ(first.size(), 2U);

    // Swap the two items' positions - the same instances, but at each other's array index -
    // simulating PDH returning a different (still valid) order on a later collect.
    m_Scenario->items[utilizationCounter] = {
        {.name = L"pid_911_luid_0x0_0x1_phys_0_eng_0_engtype_Compute", .doubleValue = 22.0},
        {.name = L"pid_910_luid_0x0_0x1_phys_0_eng_0_engtype_3D", .doubleValue = 11.0},
    };

    const auto second = probe.readProcessGPUCounters();
    ASSERT_EQ(second.size(), 2U);
    std::unordered_map<int32_t, double> utilByPid;
    for (const auto& c : second)
    {
        utilByPid[c.pid] = c.gpuUtilPercent;
    }
    EXPECT_DOUBLE_EQ(utilByPid[910], 11.0) << "reordering must not scramble which value belongs to which pid";
    EXPECT_DOUBLE_EQ(utilByPid[911], 22.0) << "reordering must not scramble which value belongs to which pid";
}

TEST_F(WindowsPDHGPUProbeInjectedTest, ContentChangeAtSameIndexIsDetectedNotStale)
{
    // Mirrors the real-world case this file's own comments describe: a driver assigning an
    // engine index a type it previously left blank. The positional cache must detect the
    // content change at that fixed slot rather than serving the stale cached engineType.
    auto impl = makeInjectedImpl();
    const PDH_HCOUNTER utilizationCounter = impl->utilizationCounter;
    m_Scenario->items[utilizationCounter] = {
        {.name = L"pid_920_luid_0x0_0x1_phys_0_eng_5_engtype_", .doubleValue = 5.0},
    };

    PDHGPUProbe probe(std::move(impl));
    const auto first = probe.readProcessGPUCounters();
    ASSERT_EQ(first.size(), 1U);
    EXPECT_TRUE(first[0].activeEngines.empty()) << "unnamed engine type at first read";

    // Same pid/luid/phys/eng slot, but the driver now reports a real engine type.
    m_Scenario->items[utilizationCounter] = {
        {.name = L"pid_920_luid_0x0_0x1_phys_0_eng_5_engtype_3D", .doubleValue = 6.0},
    };

    const auto second = probe.readProcessGPUCounters();
    ASSERT_EQ(second.size(), 1U);
    EXPECT_DOUBLE_EQ(second[0].gpuUtilPercent, 6.0);
    ASSERT_EQ(second[0].activeEngines.size(), 1U);
    EXPECT_EQ(second[0].activeEngines[0], "3D") << "content change at the same slot must not be served from stale positional cache";
}

// pdh.dll is a core OS component present on every Windows machine, so loadPDH()/initialize()'s
// real dynamic-loading path always succeeds in CI - only the "already initialized" early-return
// guard is exercisable this way, not the load-failure branches (those would need mocking
// LoadLibraryExW/GetProcAddress themselves, not worth it for a defensive guard like NVML's #781).
TEST(WindowsPDHGPUProbeRealImplTest, InitializeCalledTwiceReturnsTrueImmediately)
{
    Impl impl;
    ASSERT_TRUE(impl.initialize());
    EXPECT_TRUE(impl.initialize()) << "second call should hit the already-initialized early return, not reload pdh.dll";
}

TEST(WindowsPDHGPUProbeInstanceCacheTest, CacheClearsPastLimitWithoutLosingCorrectness)
{
    Impl impl;

    std::size_t maxObservedSize = 0;
    for (std::size_t i = 0; i <= Impl::MAX_INSTANCE_CACHE_ENTRIES; ++i)
    {
        const std::wstring name = L"pid_" + std::to_wstring(i + 1) + L"_luid_0x0_0x1_phys_0_eng_0_engtype_3D";
        const auto& cached = impl.instanceFor(name);
        EXPECT_TRUE(cached.valid);
        EXPECT_EQ(cached.pid, static_cast<std::int32_t>(i + 1));
        maxObservedSize = std::max(maxObservedSize, impl.instanceCache.size());
    }

    // Add one more unique name to force the clear guard path:
    // size() > MAX_INSTANCE_CACHE_ENTRIES before insertion.
    const auto& afterClearCandidate = impl.instanceFor(L"pid_99999_luid_0x0_0x1_phys_0_eng_0_engtype_3D");
    EXPECT_TRUE(afterClearCandidate.valid);
    EXPECT_EQ(afterClearCandidate.pid, 99999);

    EXPECT_LE(impl.instanceCache.size(), Impl::MAX_INSTANCE_CACHE_ENTRIES + 1);
    EXPECT_LT(impl.instanceCache.size(), maxObservedSize);

    const auto& reparsed = impl.instanceFor(L"pid_1_luid_0x0_0x1_phys_0_eng_0_engtype_3D");
    EXPECT_TRUE(reparsed.valid);
    EXPECT_EQ(reparsed.pid, 1);
    EXPECT_EQ(impl.engineTypes.at(reparsed.engineType), "3D");
}

// #1166: with no GPU Engine instances at all, PDH answers the first (zero-byte) array read with
// PDH_MORE_DATA and a required size of zero rather than ERROR_SUCCESS. That is a successful, empty
// read: an idle GPU (current), not a failed one. (Taken as "more data" it would be retried until the
// attempts ran out and the read failed, as AFailedUtilizationArrayReadIsNotCurrent shows.)
TEST_F(WindowsPDHGPUProbeInjectedTest, AZeroByteMoreDataAnswerIsAnEmptySuccessfulRead)
{
    auto impl = makeInjectedImpl();
    ASSERT_TRUE(impl->arrayBuffer.empty()); // So the first read offers, and is told it needs, zero bytes
    m_Scenario->hardFailureStatus[impl->utilizationCounter] = static_cast<PDH_STATUS>(PDH_MORE_DATA);
    PDHGPUProbe probe(std::move(impl));

    static_cast<void>(probe.readProcessGPUCounters());
    EXPECT_TRUE(probe.adapterUtilization().empty());
    EXPECT_TRUE(probe.adapterUtilizationCurrent());
}

// #3215: a churning set of GPU-using processes, as on an idle Windows machine where processes start and
// exit all the time. Each pass lists LIVE processes, each with ENGINES engine instances and one memory
// instance, and replaces the CHURN oldest with new PIDs.
struct GpuProcessChurn
{
    static constexpr int LIVE = 20;
    static constexpr int ENGINES = 8;
    static constexpr int CHURN = 2;

    int firstPid = 1000;

    [[nodiscard]] static std::wstring engineName(int pid, int engine)
    {
        return L"pid_" + std::to_wstring(pid) + L"_luid_0x00000000_0x0000D1B5_phys_0_eng_" + std::to_wstring(engine) + L"_engtype_3D";
    }

    [[nodiscard]] static std::wstring memoryName(int pid)
    {
        return L"pid_" + std::to_wstring(pid) + L"_luid_0x00000000_0x0000D1B5_phys_0";
    }

    /// This pass's items, then the next pass's processes.
    void fill(FakeScenario& scenario, const Impl& impl)
    {
        std::vector<FakeItem> engines;
        std::vector<FakeItem> memory;
        for (int pid = firstPid; pid < firstPid + LIVE; ++pid)
        {
            for (int engine = 0; engine < ENGINES; ++engine)
            {
                engines.push_back({.name = engineName(pid, engine), .doubleValue = 1.0});
            }
            memory.push_back({.name = memoryName(pid), .largeValue = 4096});
        }
        scenario.items[impl.utilizationCounter] = std::move(engines);
        if (impl.dedicatedMemoryCounter != nullptr)
        {
            scenario.items[impl.dedicatedMemoryCounter] = memory;
            scenario.items[impl.sharedMemoryCounter] = std::move(memory);
        }
        firstPid += CHURN;
    }

    /// Distinct instance names one pass lists.
    [[nodiscard]] static std::size_t liveNames()
    {
        return static_cast<std::size_t>(LIVE * ENGINES) + static_cast<std::size_t>(LIVE);
    }
};

TEST_F(WindowsPDHGPUProbeInjectedTest, ExitedProcessesInstanceNamesAreDroppedFromTheCache)
{
    auto impl = makeInjectedImpl();
    const Impl& state = *impl;
    PDHGPUProbe probe(std::move(impl));
    GpuProcessChurn churn;
    std::size_t largest = 0;
    std::vector<ProcessGPUCounters> last;
    for (int pass = 0; pass < 300; ++pass) // 600 processes started and exited
    {
        churn.fill(*m_Scenario, state);
        last = probe.readProcessGPUCounters();
        largest = std::max(largest, probe.instanceCacheStats().cachedEntries);
    }
    // The names listed now, the slack, and one pass's new names: not every name ever seen (over 5,500).
    const std::size_t bound = GpuProcessChurn::liveNames() + Impl::INSTANCE_CACHE_SLACK +
                              (static_cast<std::size_t>(GpuProcessChurn::CHURN) * (GpuProcessChurn::ENGINES + 1));
    EXPECT_LE(largest, bound);
    EXPECT_EQ(probe.instanceCacheStats().clears, 0U) << "the size cap is never reached";

    // Every live process is still read, with its own figures.
    ASSERT_EQ(last.size(), static_cast<std::size_t>(GpuProcessChurn::LIVE));
    for (const auto& counter : last)
    {
        EXPECT_GE(counter.pid, churn.firstPid - GpuProcessChurn::CHURN);
        EXPECT_DOUBLE_EQ(counter.gpuUtilPercent, 1.0);
        EXPECT_EQ(counter.gpuMemoryBytes, 4096U);
    }
}

TEST_F(WindowsPDHGPUProbeInjectedTest, AdapterUtilizationStaysRightAsExitedProcessesNamesAreDropped)
{
    auto impl = makeInjectedImpl();
    const Impl& state = *impl;
    PDHGPUProbe probe(std::move(impl));
    GpuProcessChurn churn;
    std::size_t largest = 0;
    for (int pass = 0; pass < 300; ++pass)
    {
        churn.fill(*m_Scenario, state);
        static_cast<void>(probe.readProcessGPUCounters());
        largest = std::max(largest, probe.instanceCacheStats().cachedEntries);
    }
    const std::size_t bound = GpuProcessChurn::liveNames() + Impl::INSTANCE_CACHE_SLACK +
                              (static_cast<std::size_t>(GpuProcessChurn::CHURN) * (GpuProcessChurn::ENGINES + 1));
    EXPECT_LE(largest, bound);
    // Twenty processes on each of the adapter's eight engines, 1% apiece.
    const auto utilization = probe.adapterUtilization();
    ASSERT_EQ(utilization.size(), 1U);
    EXPECT_DOUBLE_EQ(utilization.begin()->second, 20.0);
}

// A failed read lists nothing, which is not the same as no instances: the names already parsed stay, so
// the next good read of the same instances finds them all again by position (#3215).
TEST_F(WindowsPDHGPUProbeInjectedTest, AFailedArrayReadKeepsTheParsedInstanceNames)
{
    auto impl = makeInjectedImpl();
    const Impl& state = *impl;
    PDHGPUProbe probe(std::move(impl));
    GpuProcessChurn churn;
    for (int pass = 0; pass < 200; ++pass)
    {
        churn.fill(*m_Scenario, state);
        static_cast<void>(probe.readProcessGPUCounters());
    }
    const std::size_t before = probe.instanceCacheStats().cachedEntries;
    EXPECT_GE(before, GpuProcessChurn::liveNames());

    for (PDH_HCOUNTER counter : {state.utilizationCounter, state.dedicatedMemoryCounter, state.sharedMemoryCounter})
    {
        m_Scenario->hardFailureStatus[counter] = static_cast<PDH_STATUS>(PDH_INVALID_DATA);
    }
    static_cast<void>(probe.readProcessGPUCounters());
    EXPECT_EQ(probe.instanceCacheStats().cachedEntries, before);

    m_Scenario->hardFailureStatus.clear();
    churn.firstPid -= GpuProcessChurn::CHURN; // the same processes as the last good read
    churn.fill(*m_Scenario, state);
    const auto statsBefore = probe.instanceCacheStats();
    const auto counters = probe.readProcessGPUCounters();
    EXPECT_EQ(counters.size(), static_cast<std::size_t>(GpuProcessChurn::LIVE));
    EXPECT_EQ(probe.instanceCacheStats().misses, statsBefore.misses) << "every name was still parsed";
}

TEST(AddEngineUtilizationTest, InstancesOfOneEngineAddUpAndEnginesStayApart)
{
    std::vector<std::pair<std::string, double>> byEngine;
    PDHGPUProbeImplDetail::addEngineUtilization(byEngine, "phys_0_eng_0", 10.0);
    PDHGPUProbeImplDetail::addEngineUtilization(byEngine, "phys_0_eng_1", 5.0);
    PDHGPUProbeImplDetail::addEngineUtilization(byEngine, "phys_0_eng_0", 2.5);

    ASSERT_EQ(byEngine.size(), 2U);
    EXPECT_EQ(byEngine[0].first, "phys_0_eng_0");
    EXPECT_DOUBLE_EQ(byEngine[0].second, 12.5);
    EXPECT_EQ(byEngine[1].first, "phys_0_eng_1");
    EXPECT_DOUBLE_EQ(byEngine[1].second, 5.0);
}

} // namespace
} // namespace Platform

#endif // _WIN32
