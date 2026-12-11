#if defined(__linux__) && __has_include(<unistd.h>)

#include "Domain/AllocationFailureHook.h"
#include "Platform/GPUTypes.h"
#include "Platform/GpuMockLibraryTestUtils.h"
#include "Platform/Linux/NVMLGPUProbe.h"
#include "Platform/Linux/NVMLGPUProbeMath.h"
#include "Platform/Linux/PciDisplayDevices.h"
#include "Platform/Linux/PciRuntimePm.h"
#include "Platform/NVMLProcessUtilization.h"
#include "Platform/NVMLTypes.h"
#include "Platform/ScopedTempDir.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <dlfcn.h>

namespace Platform
{
namespace
{

// NVMLGPUProbeMath: pure logic exercised with fake function pointers, covering the
// missing-symbol and null-string branches the fixed-behavior mock library
// (tests/Mocks/NVMLMock.cpp) never takes -- it always succeeds, so these paths are
// otherwise unreachable via NVMLGPUProbe itself.

TEST(NVMLGPUProbeMathTest, ResolveErrorStringReturnsLibraryStringWhenAvailable)
{
    const auto result = NVMLGPUProbeMath::resolveErrorString(NVML::NVML_ERROR_NOT_SUPPORTED,
                                                             [](NVML::nvmlReturn_t) -> const char* { return "Not Supported"; });
    EXPECT_EQ(result, "Not Supported");
}

TEST(NVMLGPUProbeMathTest, ResolveErrorStringFallsBackWhenFunctionPointerIsNull)
{
    EXPECT_EQ(NVMLGPUProbeMath::resolveErrorString(NVML::NVML_ERROR_NOT_SUPPORTED, nullptr), "Unknown NVML error");
}

TEST(NVMLGPUProbeMathTest, ResolveErrorStringFallsBackWhenLibraryReturnsNull)
{
    const auto result =
        NVMLGPUProbeMath::resolveErrorString(NVML::NVML_ERROR_NOT_SUPPORTED, [](NVML::nvmlReturn_t) -> const char* { return nullptr; });
    EXPECT_EQ(result, "Unknown NVML error");
}

// readEngineUtilization / engineUtilizationSupported (#1477): the video-engine queries are optional
// symbols, so a library without them must read as "no encoder/decoder", which the mock (which
// exports them) can't show through the probe.

TEST(NVMLGPUProbeMathTest, AMissingVideoEngineQueryReadsAsUnsupported)
{
    const auto reading = NVMLGPUProbeMath::readEngineUtilization(nullptr, nullptr);
    EXPECT_EQ(reading.result, NVML::NVML_ERROR_FUNCTION_NOT_FOUND);
    EXPECT_EQ(reading.percent, 0U);
    EXPECT_FALSE(NVMLGPUProbeMath::engineUtilizationSupported(reading.result));
}

TEST(NVMLGPUProbeMathTest, AVideoEngineReadKeepsThePercentageNotTheSamplingPeriod)
{
    const auto query = [](NVML::nvmlDevice_t, unsigned int* utilization, unsigned int* samplingPeriodUs)
    {
        *utilization = 42;
        *samplingPeriodUs = 167'000;
        return NVML::NVML_SUCCESS;
    };
    const auto reading = NVMLGPUProbeMath::readEngineUtilization(query, nullptr);
    EXPECT_EQ(reading.result, NVML::NVML_SUCCESS);
    EXPECT_EQ(reading.percent, 42U);
    EXPECT_TRUE(NVMLGPUProbeMath::engineUtilizationSupported(reading.result));
}

TEST(NVMLGPUProbeMathTest, AVideoEngineNotSupportedIsUnsupportedAndAFailedReadIsNot)
{
    const auto notSupported = [](NVML::nvmlDevice_t, unsigned int* utilization, unsigned int*)
    {
        *utilization = 99; // garbage NVML may leave behind: not passed on
        return NVML::NVML_ERROR_NOT_SUPPORTED;
    };
    const auto unsupported = NVMLGPUProbeMath::readEngineUtilization(notSupported, nullptr);
    EXPECT_EQ(unsupported.percent, 0U);
    EXPECT_FALSE(NVMLGPUProbeMath::engineUtilizationSupported(unsupported.result));

    // A transient failure is a missed sample, not a missing engine (#1111).
    const auto timeout = [](NVML::nvmlDevice_t, unsigned int*, unsigned int*)
    {
        return NVML::NVML_ERROR_TIMEOUT;
    };
    const auto failed = NVMLGPUProbeMath::readEngineUtilization(timeout, nullptr);
    EXPECT_EQ(failed.percent, 0U);
    EXPECT_TRUE(NVMLGPUProbeMath::engineUtilizationSupported(failed.result));
}

// queryRunningProcesses (#1092): a fake entry point that behaves like NVML's.

struct FakeProcess
{
    unsigned int pid;
    std::uint64_t usedGpuMemory;
};

/// Writes `processes` with `entrySize` stride (pid at 0, usedGpuMemory at 8), answering a
/// too-small or null buffer with INSUFFICIENT_SIZE. `listedAfterCount` simulates processes that
/// start between the count query and the sized call.
struct FakeRunningProcesses
{
    std::vector<FakeProcess> processes;
    std::size_t entrySize = NVMLGPUProbeMath::PROCESS_INFO_V2_SIZE;
    std::vector<FakeProcess> listedAfterCount;
    NVML::nvmlReturn_t countOnlyResult = NVML::NVML_ERROR_INSUFFICIENT_SIZE;
    int calls = 0;

    NVML::nvmlReturn_t operator()(unsigned int* count, void* buffer)
    {
        ++calls;
        if (calls == 2)
        {
            processes.insert(processes.end(), listedAfterCount.begin(), listedAfterCount.end());
        }
        const unsigned int capacity = *count;
        *count = static_cast<unsigned int>(processes.size());
        if (buffer == nullptr)
        {
            return processes.empty() ? NVML::NVML_SUCCESS : countOnlyResult;
        }
        if (capacity < processes.size())
        {
            return NVML::NVML_ERROR_INSUFFICIENT_SIZE;
        }
        auto* bytes = static_cast<std::byte*>(buffer);
        for (std::size_t i = 0; i < processes.size(); ++i)
        {
            std::memcpy(bytes + (i * entrySize), &processes[i].pid, sizeof(unsigned int));
            std::memcpy(bytes + (i * entrySize) + 8, &processes[i].usedGpuMemory, sizeof(std::uint64_t));
        }
        return NVML::NVML_SUCCESS;
    }
};

FakeRunningProcesses makeFake(std::vector<FakeProcess> processes, std::size_t entrySize = NVMLGPUProbeMath::PROCESS_INFO_V2_SIZE)
{
    FakeRunningProcesses fake;
    fake.processes = std::move(processes);
    fake.entrySize = entrySize;
    return fake;
}

// chooseRunningProcessesSymbol (#1092): which entry point the loader picks, and its entry size.
// The mock library exports every variant, so the loader's fallback is tested through a resolver.

/// A resolver exporting only `exported`; returns a distinct non-null address for each.
struct FakeResolver
{
    std::vector<std::string> exported;

    void* operator()(const std::string& name) const
    {
        for (std::size_t i = 0; i < exported.size(); ++i)
        {
            if (exported[i] == name)
            {
                // NOLINTNEXTLINE(performance-no-int-to-ptr) - opaque fake address
                return reinterpret_cast<void*>(i + 1);
            }
        }
        return nullptr;
    }
};

// #2589: nvmlDeviceGetProcessUtilization's sized query, and each process's newest sample.
TEST(NVMLProcessUtilizationTest, EachProcessKeepsItsNewestSample)
{
    std::vector<NVML::nvmlProcessUtilizationSample_t> driver{
        {.pid = 7U, .timeStamp = 50ULL, .smUtil = 20U, .memUtil = 0U, .encUtil = 0U, .decUtil = 0U},
        {.pid = 7U, .timeStamp = 90ULL, .smUtil = 140U, .memUtil = 0U, .encUtil = 3U, .decUtil = 0U}, // over 100: held
        {.pid = 8U, .timeStamp = 70ULL, .smUtil = 5U, .memUtil = 0U, .encUtil = 0U, .decUtil = 9U},
    };
    const auto fn = [&driver](NVML::nvmlProcessUtilizationSample_t* samples, unsigned int* count, unsigned long long lastSeen)
    {
        if (lastSeen >= 90ULL)
        {
            return NVML::NVML_ERROR_NOT_FOUND;
        }
        if (samples == nullptr || *count < driver.size())
        {
            *count = static_cast<unsigned int>(driver.size());
            return NVML::NVML_ERROR_INSUFFICIENT_SIZE;
        }
        std::ranges::copy(driver, samples);
        *count = static_cast<unsigned int>(driver.size());
        return NVML::NVML_SUCCESS;
    };
    const NVMLProcessUtilization::Query first = NVMLProcessUtilization::query(fn, 0);
    ASSERT_TRUE(first.ok);
    EXPECT_EQ(first.newestTimeStamp, 90ULL);
    ASSERT_EQ(first.byPid.size(), 2U);
    EXPECT_EQ(first.byPid.at(7).smPercent, 100U);
    EXPECT_EQ(first.byPid.at(7).encoderPercent, 3U);
    EXPECT_EQ(first.byPid.at(8).decoderPercent, 9U);

    const NVMLProcessUtilization::Query none = NVMLProcessUtilization::query(fn, first.newestTimeStamp);
    EXPECT_TRUE(none.ok) << "nothing newer is an answer: every process idle";
    EXPECT_TRUE(none.byPid.empty());
    EXPECT_EQ(none.newestTimeStamp, 90ULL);

    const auto failing = [](NVML::nvmlProcessUtilizationSample_t*, unsigned int*, unsigned long long)
    {
        return NVML::NVML_ERROR_NOT_SUPPORTED;
    };
    EXPECT_FALSE(NVMLProcessUtilization::query(failing, 0).ok);
}

namespace
{

/// A scripted nvmlDeviceGetProcessUtilization for query()'s edge cases (#4297): the count call answers
/// countStatus/countReply; the sized call answers sizedStatus and copies sizedSamples. Each call is logged with
/// whether it had a buffer and the capacity it was given.
struct ScriptedUtilization
{
    struct Call
    {
        bool sized = false;
        unsigned int capacity = 0;
    };

    NVML::nvmlReturn_t countStatus = NVML::NVML_ERROR_INSUFFICIENT_SIZE;
    unsigned int countReply = 0;
    NVML::nvmlReturn_t sizedStatus = NVML::NVML_SUCCESS;
    // NOLINTNEXTLINE(readability-redundant-member-init) - {} lets designated initializers omit it without a warning
    std::vector<NVML::nvmlProcessUtilizationSample_t> sizedSamples{};
    // NOLINTNEXTLINE(readability-redundant-member-init) - {} lets designated initializers omit it without a warning
    mutable std::vector<Call> calls{};

    NVML::nvmlReturn_t operator()(NVML::nvmlProcessUtilizationSample_t* samples, unsigned int* count, unsigned long long /*lastSeen*/) const
    {
        calls.push_back(Call{.sized = samples != nullptr, .capacity = *count});
        if (samples == nullptr)
        {
            *count = countReply;
            return countStatus;
        }
        const std::size_t copied = std::min<std::size_t>(*count, sizedSamples.size());
        std::copy_n(sizedSamples.begin(), copied, samples);
        *count = static_cast<unsigned int>(sizedSamples.size());
        return sizedStatus;
    }
};

[[nodiscard]] NVML::nvmlProcessUtilizationSample_t utilizationSample(std::uint32_t pid, unsigned long long timeStamp, unsigned int sm)
{
    return {.pid = pid, .timeStamp = timeStamp, .smUtil = sm, .memUtil = 0U, .encUtil = 0U, .decUtil = 0U};
}

} // namespace

TEST(NVMLProcessUtilizationTest, ASuccessfulCountOfZeroIsAnAnswerWithNoSamples)
{
    const ScriptedUtilization fn{.countStatus = NVML::NVML_SUCCESS, .countReply = 0};
    const NVMLProcessUtilization::Query result = NVMLProcessUtilization::query(fn, 42);
    EXPECT_TRUE(result.ok) << "the driver answered: every process idle";
    EXPECT_TRUE(result.byPid.empty());
    EXPECT_EQ(result.newestTimeStamp, 42ULL);
    ASSERT_EQ(fn.calls.size(), 1U) << "nothing to fetch, so no sized call";
}

TEST(NVMLProcessUtilizationTest, AnImplausibleCountIsRejectedBeforeAnythingIsAllocated)
{
    const ScriptedUtilization fn{.countReply = NVMLProcessUtilization::MAX_PLAUSIBLE_SAMPLE_COUNT + 1};
    fn.calls.reserve(4); // so logging a call allocates nothing during the query
#ifndef TASKSMACK_NO_ALLOCATOR_HOOK
    const std::uint64_t before = ::TestSupport::allocationsOnThisThread();
#endif
    const NVMLProcessUtilization::Query result = NVMLProcessUtilization::query(fn, 42);
#ifndef TASKSMACK_NO_ALLOCATOR_HOOK
    // Counted by the test binary's operator new: the query allocated nothing, so no sample vector, whatever order
    // the check and the allocation were in (#4297 review). Where the hook is compiled out, the call count below is
    // what's left: the sized call is the only one with a buffer.
    EXPECT_EQ(::TestSupport::allocationsOnThisThread() - before, 0U);
#endif
    EXPECT_FALSE(result.ok);
    EXPECT_TRUE(result.byPid.empty());
    EXPECT_EQ(result.newestTimeStamp, 42ULL);
    ASSERT_EQ(fn.calls.size(), 1U);
    EXPECT_FALSE(fn.calls.front().sized);
}

TEST(NVMLProcessUtilizationTest, TheLargestPlausibleCountIsStillFetched)
{
    const ScriptedUtilization fn{
        .countReply = NVMLProcessUtilization::MAX_PLAUSIBLE_SAMPLE_COUNT,
        .sizedSamples = {utilizationSample(5U, 60ULL, 12U)},
    };
    const NVMLProcessUtilization::Query result = NVMLProcessUtilization::query(fn, 0);
    ASSERT_EQ(fn.calls.size(), 2U);
    EXPECT_TRUE(fn.calls.back().sized);
    EXPECT_EQ(fn.calls.back().capacity, NVMLProcessUtilization::MAX_PLAUSIBLE_SAMPLE_COUNT);
    ASSERT_TRUE(result.ok);
    ASSERT_EQ(result.byPid.size(), 1U) << "only the samples the sized call reported are read";
    EXPECT_EQ(result.byPid.at(5).smPercent, 12U);
    EXPECT_EQ(result.newestTimeStamp, 60ULL);
}

TEST(NVMLProcessUtilizationTest, AnInsufficientSizeWithNoCountIsAFailure)
{
    const ScriptedUtilization fn{.countStatus = NVML::NVML_ERROR_INSUFFICIENT_SIZE, .countReply = 0};
    EXPECT_FALSE(NVMLProcessUtilization::query(fn, 0).ok);
    EXPECT_EQ(fn.calls.size(), 1U);
}

// The driver's sample set can change between the count and the sized call (#4297).
TEST(NVMLProcessUtilizationTest, NoSamplesLeftOnTheSizedCallIsAnAnswerAndAnErrorIsNot)
{
    const ScriptedUtilization gone{.countReply = 3, .sizedStatus = NVML::NVML_ERROR_NOT_FOUND};
    const NVMLProcessUtilization::Query none = NVMLProcessUtilization::query(gone, 42);
    EXPECT_TRUE(none.ok) << "NOT_FOUND on the sized call: none newer by then, every process idle";
    EXPECT_TRUE(none.byPid.empty());
    EXPECT_EQ(none.newestTimeStamp, 42ULL);
    EXPECT_EQ(gone.calls.size(), 2U);

    for (const NVML::nvmlReturn_t status : {NVML::NVML_ERROR_UNKNOWN, NVML::NVML_ERROR_GPU_IS_LOST, NVML::NVML_ERROR_INSUFFICIENT_SIZE})
    {
        const ScriptedUtilization failing{.countReply = 3, .sizedStatus = status, .sizedSamples = {utilizationSample(5U, 60ULL, 12U)}};
        const NVMLProcessUtilization::Query failed = NVMLProcessUtilization::query(failing, 42);
        EXPECT_FALSE(failed.ok) << "status " << status;
        EXPECT_TRUE(failed.byPid.empty()) << "status " << status << ": a failed call's buffer isn't read";
        EXPECT_EQ(failed.newestTimeStamp, 42ULL) << "status " << status;
    }
}

TEST(NVMLProcessUtilizationTest, AShrunkenSetOnTheSizedCallReadsOnlyWhatItReported)
{
    // Counted 3, then 1 by the sized call: the two slots it didn't fill are never read as processes.
    const ScriptedUtilization fn{.countReply = 3, .sizedSamples = {utilizationSample(9U, 80ULL, 33U)}};
    const NVMLProcessUtilization::Query result = NVMLProcessUtilization::query(fn, 0);
    ASSERT_TRUE(result.ok);
    ASSERT_EQ(result.byPid.size(), 1U);
    EXPECT_EQ(result.byPid.at(9).smPercent, 33U);
    EXPECT_EQ(result.newestTimeStamp, 80ULL);
}

// #4421: _v2's 24-byte layout never changed; some R535 drivers' _v3 wrote 32-byte entries.
TEST(NVMLGPUProbeMathTest, PrefersTheV2RunningProcessesSymbol)
{
    const FakeResolver resolver{
        {"nvmlDeviceGetComputeRunningProcesses", "nvmlDeviceGetComputeRunningProcesses_v2", "nvmlDeviceGetComputeRunningProcesses_v3"}};
    const auto symbol = NVMLGPUProbeMath::chooseRunningProcessesSymbol("nvmlDeviceGetComputeRunningProcesses", resolver);
    EXPECT_EQ(symbol.name, "nvmlDeviceGetComputeRunningProcesses_v2");
    EXPECT_EQ(symbol.entrySize, NVMLGPUProbeMath::PROCESS_INFO_V2_SIZE);
}

TEST(NVMLGPUProbeMathTest, FallsBackToTheV3RunningProcessesSymbol)
{
    const FakeResolver resolver{{"nvmlDeviceGetGraphicsRunningProcesses", "nvmlDeviceGetGraphicsRunningProcesses_v3"}};
    const auto symbol = NVMLGPUProbeMath::chooseRunningProcessesSymbol("nvmlDeviceGetGraphicsRunningProcesses", resolver);
    EXPECT_EQ(symbol.name, "nvmlDeviceGetGraphicsRunningProcesses_v3");
    EXPECT_EQ(symbol.entrySize, NVMLGPUProbeMath::PROCESS_INFO_V2_SIZE);
}

// #4421: a driver that writes 32-byte entries where 24 were expected (R535's _v3) stays inside the
// buffer: it is sized for the largest stride any driver wrote. Under ASan the old 24-byte sizing
// trips here (13 entries + 4 headroom = 408 bytes; the driver writes 416).
TEST(NVMLGPUProbeMathTest, ALargerDriverEntryStaysInsideTheBuffer)
{
    std::vector<FakeProcess> processes;
    for (unsigned int i = 0; i < 13; ++i)
    {
        processes.push_back({.pid = 100 + i, .usedGpuMemory = 1000 + i});
    }
    auto fake = makeFake(processes, NVMLGPUProbeMath::PROCESS_INFO_LARGEST_SIZE);
    std::size_t bytesWritten = 0;
    auto query = [&fake, &bytesWritten](unsigned int* count, void* buffer)
    {
        const NVML::nvmlReturn_t result = fake(count, buffer);
        if (buffer != nullptr && result == NVML::NVML_SUCCESS)
        {
            bytesWritten = fake.processes.size() * fake.entrySize;
        }
        return result;
    };
    const auto processesRead = NVMLGPUProbeMath::queryRunningProcesses(query, NVMLGPUProbeMath::PROCESS_INFO_V2_SIZE);
    EXPECT_EQ(bytesWritten, 13U * 32U);
    ASSERT_EQ(processesRead.size(), 13U) << "the count the driver returned, not more than the buffer was sized for";
    EXPECT_EQ(processesRead.front().pid, 100U) << "the first entry is at offset 0 whatever the stride";
}

TEST(NVMLGPUProbeMathTest, LegacyRunningProcessesSymbolUsesTheV1EntrySize)
{
    // An older driver exports only the unversioned symbol, which writes 16-byte entries.
    const FakeResolver resolver{{"nvmlDeviceGetComputeRunningProcesses"}};
    const auto symbol = NVMLGPUProbeMath::chooseRunningProcessesSymbol("nvmlDeviceGetComputeRunningProcesses", resolver);
    EXPECT_EQ(symbol.name, "nvmlDeviceGetComputeRunningProcesses");
    EXPECT_NE(symbol.address, nullptr);
    EXPECT_EQ(symbol.entrySize, NVMLGPUProbeMath::PROCESS_INFO_V1_SIZE);
}

TEST(NVMLGPUProbeMathTest, NoRunningProcessesSymbolExported)
{
    const FakeResolver resolver{};
    const auto symbol = NVMLGPUProbeMath::chooseRunningProcessesSymbol("nvmlDeviceGetComputeRunningProcesses", resolver);
    EXPECT_EQ(symbol.address, nullptr);
}

TEST(NVMLGPUProbeMathTest, NoRunningProcessesIsEmpty)
{
    FakeRunningProcesses fake;
    const auto query = [&fake](unsigned int* count, void* buffer)
    {
        return fake(count, buffer);
    };
    EXPECT_TRUE(NVMLGPUProbeMath::queryRunningProcesses(query, fake.entrySize).empty());
}

TEST(NVMLGPUProbeMathTest, InsufficientSizeOnCountQueryMeansProcessesAreRunning)
{
    auto fake = makeFake({{.pid = 10, .usedGpuMemory = 100}, {.pid = 20, .usedGpuMemory = 200}});
    const auto query = [&fake](unsigned int* count, void* buffer)
    {
        return fake(count, buffer);
    };
    const auto processes = NVMLGPUProbeMath::queryRunningProcesses(query, fake.entrySize);

    ASSERT_EQ(processes.size(), 2U);
    EXPECT_EQ(processes[1].pid, 20U);
    EXPECT_EQ(processes[1].usedGpuMemoryBytes, 200U);
}

TEST(NVMLGPUProbeMathTest, LegacyV1EntriesAreReadAtTheirOwnStride)
{
    auto fake = makeFake({{.pid = 10, .usedGpuMemory = 100}, {.pid = 20, .usedGpuMemory = 200}, {.pid = 30, .usedGpuMemory = 300}},
                         NVMLGPUProbeMath::PROCESS_INFO_V1_SIZE);
    const auto query = [&fake](unsigned int* count, void* buffer)
    {
        return fake(count, buffer);
    };
    const auto processes = NVMLGPUProbeMath::queryRunningProcesses(query, NVMLGPUProbeMath::PROCESS_INFO_V1_SIZE);

    ASSERT_EQ(processes.size(), 3U);
    EXPECT_EQ(processes[2].pid, 30U);
    EXPECT_EQ(processes[2].usedGpuMemoryBytes, 300U);
}

TEST(NVMLGPUProbeMathTest, RetriesWhenTheListGrowsBetweenCalls)
{
    auto fake = makeFake({{.pid = 1, .usedGpuMemory = 1}});
    for (unsigned int pid = 2; pid <= 10; ++pid)
    {
        fake.listedAfterCount.push_back({.pid = pid, .usedGpuMemory = pid});
    }
    const auto query = [&fake](unsigned int* count, void* buffer)
    {
        return fake(count, buffer);
    };
    const auto processes = NVMLGPUProbeMath::queryRunningProcesses(query, fake.entrySize);

    ASSERT_EQ(processes.size(), 10U);
    EXPECT_EQ(processes.back().pid, 10U);
}

TEST(NVMLGPUProbeMathTest, UnavailableMemoryIsNullopt)
{
    auto fake = makeFake({{.pid = 7, .usedGpuMemory = NVMLGPUProbeMath::VALUE_NOT_AVAILABLE}});
    const auto query = [&fake](unsigned int* count, void* buffer)
    {
        return fake(count, buffer);
    };
    const auto processes = NVMLGPUProbeMath::queryRunningProcesses(query, fake.entrySize);

    ASSERT_EQ(processes.size(), 1U);
    EXPECT_FALSE(processes[0].usedGpuMemoryBytes.has_value());
}

TEST(NVMLGPUProbeMathTest, ImplausibleProcessCountIsNotAllocated)
{
    // A corrupt count must not drive repeated multi-gigabyte allocations (#1213 review).
    int sizedCalls = 0;
    const auto query = [&sizedCalls](unsigned int* count, void* buffer)
    {
        if (buffer != nullptr)
        {
            ++sizedCalls;
        }
        *count = NVMLGPUProbeMath::MAX_PLAUSIBLE_PROCESS_COUNT + 1U;
        return NVML::NVML_ERROR_INSUFFICIENT_SIZE;
    };
    EXPECT_TRUE(NVMLGPUProbeMath::queryRunningProcesses(query, NVMLGPUProbeMath::PROCESS_INFO_V2_SIZE).empty());
    EXPECT_EQ(sizedCalls, 0);
}

TEST(NVMLGPUProbeMathTest, CountQueryErrorIsEmpty)
{
    auto fake = makeFake({{.pid = 1, .usedGpuMemory = 1}});
    fake.countOnlyResult = NVML::NVML_ERROR_NO_PERMISSION;
    const auto query = [&fake](unsigned int* count, void* buffer)
    {
        return fake(count, buffer);
    };
    EXPECT_TRUE(NVMLGPUProbeMath::queryRunningProcesses(query, fake.entrySize).empty());
}

TEST(NVMLGPUProbeMathTest, CountQueryReportingSuccessWithACountStillFetchesTheList)
{
    // Some drivers answer the count-only call with SUCCESS and a non-zero count.
    auto fake = makeFake({{.pid = 5, .usedGpuMemory = 50}});
    fake.countOnlyResult = NVML::NVML_SUCCESS;
    const auto query = [&fake](unsigned int* count, void* buffer)
    {
        return fake(count, buffer);
    };
    const auto processes = NVMLGPUProbeMath::queryRunningProcesses(query, fake.entrySize);

    ASSERT_EQ(processes.size(), 1U);
    EXPECT_EQ(processes[0].pid, 5U);
}

// combineRunningProcesses (#1213 review): one entry per process, MIG instances summed.

NVMLGPUProbeMath::RunningProcess
onInstance(std::uint32_t pid, std::uint64_t memory, std::uint32_t gpuInstance, std::uint32_t computeInstance)
{
    return {.pid = pid, .usedGpuMemoryBytes = memory, .gpuInstanceId = gpuInstance, .computeInstanceId = computeInstance};
}

TEST(NVMLGPUProbeMathTest, MigInstancesOfOneProcessAreSummed)
{
    // PID 5 runs on two MIG instances; graphics reports instance (1, 0) again, a little higher.
    const std::vector compute{onInstance(5, 100, 1, 0), onInstance(5, 200, 2, 0)};
    const std::vector graphics{onInstance(5, 150, 1, 0)};

    const auto usages = NVMLGPUProbeMath::combineRunningProcesses(compute, graphics);
    ASSERT_EQ(usages.size(), 1U);
    EXPECT_EQ(usages[0].memoryBytes, 350U); // max(100, 150) on instance (1, 0) + 200 on (2, 0)
    EXPECT_TRUE(usages[0].compute);
    EXPECT_TRUE(usages[0].graphics);
}

TEST(NVMLGPUProbeMathTest, LegacyEntriesForOneProcessTakeTheLarger)
{
    // 16-byte entries carry no instance ids: compute and graphics are one allocation.
    const std::vector<NVMLGPUProbeMath::RunningProcess> compute{{.pid = 7, .usedGpuMemoryBytes = 100}};
    const std::vector<NVMLGPUProbeMath::RunningProcess> graphics{{.pid = 7, .usedGpuMemoryBytes = 120},
                                                                 {.pid = 8, .usedGpuMemoryBytes = 50}};

    const auto usages = NVMLGPUProbeMath::combineRunningProcesses(compute, graphics);
    ASSERT_EQ(usages.size(), 2U);
    EXPECT_EQ(usages[0].pid, 7U);
    EXPECT_EQ(usages[0].memoryBytes, 120U);
    EXPECT_EQ(usages[1].pid, 8U);
    EXPECT_FALSE(usages[1].compute);
}

TEST(NVMLGPUProbeMathTest, InstanceIdsAreReadFromV2Entries)
{
    auto fake = makeFake({{.pid = 9, .usedGpuMemory = 64}});
    const auto query = [&fake](unsigned int* count, void* buffer)
    {
        const auto result = fake(count, buffer);
        if (buffer != nullptr && result == NVML::NVML_SUCCESS)
        {
            const std::uint32_t gpuInstance = 3;
            const std::uint32_t computeInstance = 1;
            std::memcpy(
                static_cast<std::byte*>(buffer) + NVMLGPUProbeMath::PROCESS_INFO_GPU_INSTANCE_OFFSET, &gpuInstance, sizeof(gpuInstance));
            std::memcpy(static_cast<std::byte*>(buffer) + NVMLGPUProbeMath::PROCESS_INFO_COMPUTE_INSTANCE_OFFSET,
                        &computeInstance,
                        sizeof(computeInstance));
        }
        return result;
    };
    const auto processes = NVMLGPUProbeMath::queryRunningProcesses(query, NVMLGPUProbeMath::PROCESS_INFO_V2_SIZE);
    ASSERT_EQ(processes.size(), 1U);
    EXPECT_EQ(processes[0].gpuInstanceId, 3U);
    EXPECT_EQ(processes[0].computeInstanceId, 1U);
}

TEST(LinuxNVMLGPUProbeTest, BasicOperationsDoNotThrow)
{
    NVMLGPUProbe probe(TestSupport::ISOLATED_PCI_ROOT);
    EXPECT_NO_THROW([[maybe_unused]] auto available = probe.isAvailable());
    EXPECT_NO_THROW([[maybe_unused]] auto gpus = probe.enumerateGPUs());
    EXPECT_NO_THROW([[maybe_unused]] auto counters = probe.readGPUCounters());
    EXPECT_NO_THROW([[maybe_unused]] auto process = probe.readProcessGPUCounters());
    EXPECT_NO_THROW([[maybe_unused]] auto caps = probe.capabilities());
}

TEST(LinuxNVMLGPUProbeTest, UnavailableProbeReportsNoCapabilities)
{
    const NVMLGPUProbe probe(TestSupport::ISOLATED_PCI_ROOT);
    if (probe.isAvailable())
    {
        // Under CTest (ENVIRONMENT_MODIFICATION), LD_LIBRARY_PATH is prepended with the
        // mock library so the probe is always available. The unavailable path cannot be
        // exercised in this process.
        GTEST_SKIP() << "NVML probe is available (mock library loaded); unavailable path not testable in this environment";
    }

    const auto caps = probe.capabilities();
    EXPECT_FALSE(caps.hasTemperature);
    EXPECT_FALSE(caps.hasPowerMetrics);
    EXPECT_FALSE(caps.hasClockSpeeds);
    EXPECT_FALSE(caps.hasFanSpeed);
    EXPECT_FALSE(caps.hasPerProcessMetrics);
    EXPECT_FALSE(caps.supportsMultiGPU);
    EXPECT_FALSE(caps.hasEngineUtilization);
}

TEST(LinuxNVMLGPUProbeTest, AvailableProbeReturnsConsistentIds)
{
    NVMLGPUProbe probe(TestSupport::ISOLATED_PCI_ROOT);
    if (probe.isAvailable())
    {
        const auto gpus = probe.enumerateGPUs();
        const auto counters = probe.readGPUCounters();
        for (const auto& gpu : gpus)
        {
            EXPECT_FALSE(gpu.id.empty());
        }
        for (const auto& counter : counters)
        {
            EXPECT_FALSE(counter.gpuId.empty());
        }
    }
}

TEST(LinuxNVMLGPUProbeTest, MockLibraryEnablesAvailableCapabilities)
{
    const auto envGuard = TestSupport::checkMockGpuLibrariesPreloaded();
    if (!envGuard.mocksPreloaded())
    {
        GTEST_SKIP() << "Mock NVML library not preloaded; run via CTest or set LD_LIBRARY_PATH=" TASKSMACK_TEST_GPU_MOCK_DIR;
    }
    const NVMLGPUProbe probe(TestSupport::ISOLATED_PCI_ROOT);

    ASSERT_TRUE(probe.isAvailable());

    const auto caps = probe.capabilities();
    EXPECT_TRUE(caps.hasTemperature);
    EXPECT_TRUE(caps.hasPowerMetrics);
    EXPECT_TRUE(caps.hasClockSpeeds);
    EXPECT_TRUE(caps.hasFanSpeed);
    EXPECT_TRUE(caps.hasPerProcessMetrics);
    EXPECT_TRUE(caps.supportsMultiGPU);
    EXPECT_TRUE(caps.hasEngineUtilization);
    // The mock exports nvmlDeviceGetEncoderUtilization/nvmlDeviceGetDecoderUtilization (#1477).
    EXPECT_TRUE(caps.hasEncoderDecoder);
}

TEST(LinuxNVMLGPUProbeTest, MockLibraryEnumeratesDevicesAndUsesUuidFallback)
{
    const auto envGuard = TestSupport::checkMockGpuLibrariesPreloaded();
    if (!envGuard.mocksPreloaded())
    {
        GTEST_SKIP() << "Mock NVML library not preloaded; run via CTest or set LD_LIBRARY_PATH=" TASKSMACK_TEST_GPU_MOCK_DIR;
    }
    NVMLGPUProbe probe(TestSupport::ISOLATED_PCI_ROOT);

    ASSERT_TRUE(probe.isAvailable());

    const auto gpus = probe.enumerateGPUs();
    ASSERT_EQ(gpus.size(), 2U);

    EXPECT_EQ(gpus[0].vendor, "NVIDIA");
    EXPECT_EQ(gpus[0].name, "Mock NVIDIA GPU 0");
    EXPECT_EQ(gpus[0].id, "mock-nvml-uuid-0");
    EXPECT_FALSE(gpus[0].isIntegrated);
    EXPECT_EQ(gpus[0].deviceIndex, 0U);

    EXPECT_EQ(gpus[1].vendor, "NVIDIA");
    EXPECT_EQ(gpus[1].name, "Mock NVIDIA GPU 1");
    EXPECT_EQ(gpus[1].id, "nvidia-1");
    EXPECT_FALSE(gpus[1].isIntegrated);
    EXPECT_EQ(gpus[1].deviceIndex, 1U);
}

/// Drives the NVML mock's test controls (tasksmackNvmlMockConfigure) for one test and resets
/// them afterwards. dlopen() returns the same instance the probe loads.
class NvmlMockControls
{
  public:
    NvmlMockControls() : m_Library(dlopen("libnvidia-ml.so.1", RTLD_NOW))
    {
        if (m_Library != nullptr)
        {
            // dlsym returns void* by POSIX definition; the casts restore the mock's signatures.
            m_Configure = reinterpret_cast<ConfigureFn>(dlsym(m_Library, "tasksmackNvmlMockConfigure"));
            m_UuidCalls = reinterpret_cast<UuidCallsFn>(dlsym(m_Library, "tasksmackNvmlMockUuidCalls"));
            m_FailSensorReads = reinterpret_cast<FailSensorReadsFn>(dlsym(m_Library, "tasksmackNvmlMockFailSensorReads"));
            m_DeviceQueries = reinterpret_cast<UuidCallsFn>(dlsym(m_Library, "tasksmackNvmlMockDeviceQueries"));
            m_SetDeviceCount = reinterpret_cast<SetIndexFn>(dlsym(m_Library, "tasksmackNvmlMockSetDeviceCount"));
            m_SetLostDevice = reinterpret_cast<SetIndexFn>(dlsym(m_Library, "tasksmackNvmlMockSetLostDevice"));
            m_InitCalls = reinterpret_cast<UuidCallsFn>(dlsym(m_Library, "tasksmackNvmlMockInitCalls"));
            m_FailInits = reinterpret_cast<SetIndexFn>(dlsym(m_Library, "tasksmackNvmlMockFailInits"));
            m_QueriesForDevice = reinterpret_cast<QueriesForDeviceFn>(dlsym(m_Library, "tasksmackNvmlMockQueriesForDevice"));
            m_SetPreviousOccupant = reinterpret_cast<FailSensorReadsFn>(dlsym(m_Library, "tasksmackNvmlMockSetPreviousOccupant"));
            m_SetFailingPciInfo = reinterpret_cast<SetIndexFn>(dlsym(m_Library, "tasksmackNvmlMockSetFailingPciInfoDevice"));
            m_FailDeviceCount = reinterpret_cast<FailSensorReadsFn>(dlsym(m_Library, "tasksmackNvmlMockFailDeviceCount"));
            m_FailGetIndex = reinterpret_cast<FailSensorReadsFn>(dlsym(m_Library, "tasksmackNvmlMockFailGetIndex"));
        }
    }

    ~NvmlMockControls()
    {
        if (m_Configure != nullptr)
        {
            m_Configure(NO_FAILING_HANDLE, -1);
        }
        if (m_FailSensorReads != nullptr)
        {
            m_FailSensorReads(0);
        }
        if (m_SetDeviceCount != nullptr)
        {
            m_SetDeviceCount(MOCK_DEVICE_COUNT);
        }
        if (m_SetLostDevice != nullptr)
        {
            m_SetLostDevice(NO_FAILING_HANDLE);
        }
        if (m_FailInits != nullptr)
        {
            m_FailInits(0);
        }
        if (m_SetPreviousOccupant != nullptr)
        {
            m_SetPreviousOccupant(0);
        }
        if (m_SetFailingPciInfo != nullptr)
        {
            m_SetFailingPciInfo(NO_FAILING_HANDLE);
        }
        if (m_FailDeviceCount != nullptr)
        {
            m_FailDeviceCount(0);
        }
        if (m_FailGetIndex != nullptr)
        {
            m_FailGetIndex(0);
        }
        if (m_Library != nullptr)
        {
            dlclose(m_Library);
        }
    }

    NvmlMockControls(const NvmlMockControls&) = delete;
    NvmlMockControls& operator=(const NvmlMockControls&) = delete;
    NvmlMockControls(NvmlMockControls&&) = delete;
    NvmlMockControls& operator=(NvmlMockControls&&) = delete;

    [[nodiscard]] bool available() const
    {
        return m_Configure != nullptr && m_UuidCalls != nullptr && m_FailSensorReads != nullptr;
    }

    void failSensorReads(bool fail) const
    {
        m_FailSensorReads(fail ? 1 : 0);
    }

    void configure(unsigned int failingHandleIndex, int uuidCallsBeforeFailure) const
    {
        m_Configure(failingHandleIndex, uuidCallsBeforeFailure);
    }

    [[nodiscard]] unsigned int uuidCalls() const
    {
        return m_UuidCalls();
    }

    static constexpr unsigned int NO_FAILING_HANDLE = std::numeric_limits<unsigned int>::max();
    static constexpr unsigned int MOCK_DEVICE_COUNT = 2;

    /// #1116 controls: whether the mock has them, and the controls themselves.
    [[nodiscard]] bool controlsDeviceSet() const
    {
        return m_SetDeviceCount != nullptr && m_SetLostDevice != nullptr && m_InitCalls != nullptr;
    }

    /// NVML reports the first `count` mock devices from its next device count on.
    void setDeviceCount(unsigned int count) const
    {
        m_SetDeviceCount(count);
    }

    /// Mock device `index`'s sensor reads return NVML_ERROR_GPU_IS_LOST (NO_FAILING_HANDLE: none).
    void setLostDevice(unsigned int index) const
    {
        m_SetLostDevice(index);
    }

    [[nodiscard]] unsigned int initCalls() const
    {
        return m_InitCalls();
    }

    /// Whether the mock can fail nvmlInit_v2.
    [[nodiscard]] bool controlsInit() const
    {
        return m_FailInits != nullptr && m_InitCalls != nullptr;
    }

    /// The next `count` nvmlInit_v2 calls fail with NVML_ERROR_DRIVER_NOT_LOADED.
    void failInits(unsigned int count) const
    {
        m_FailInits(count);
    }

  private:
    using ConfigureFn = void (*)(unsigned int, int);
    using UuidCallsFn = unsigned int (*)();
    using FailSensorReadsFn = void (*)(int);
    using SetIndexFn = void (*)(unsigned int);
    using QueriesForDeviceFn = unsigned int (*)(unsigned int);

    void* m_Library;
    QueriesForDeviceFn m_QueriesForDevice = nullptr;
    ConfigureFn m_Configure = nullptr;
    UuidCallsFn m_UuidCalls = nullptr;
    FailSensorReadsFn m_FailSensorReads = nullptr;
    UuidCallsFn m_DeviceQueries = nullptr;
    SetIndexFn m_SetDeviceCount = nullptr;
    SetIndexFn m_SetLostDevice = nullptr;
    UuidCallsFn m_InitCalls = nullptr;
    SetIndexFn m_FailInits = nullptr;
    FailSensorReadsFn m_SetPreviousOccupant = nullptr;
    SetIndexFn m_SetFailingPciInfo = nullptr;
    FailSensorReadsFn m_FailDeviceCount = nullptr;
    FailSensorReadsFn m_FailGetIndex = nullptr;

  public:
    /// Whether the mock can fail nvmlDeviceGetCount_v2 and nvmlDeviceGetIndex (#1395).
    [[nodiscard]] bool controlsCountAndIndex() const
    {
        return m_FailDeviceCount != nullptr && m_FailGetIndex != nullptr;
    }

    /// nvmlDeviceGetCount_v2 fails while set.
    void failDeviceCount(bool fail) const
    {
        m_FailDeviceCount(fail ? 1 : 0);
    }

    /// nvmlDeviceGetIndex fails while set.
    void failGetIndex(bool fail) const
    {
        m_FailGetIndex(fail ? 1 : 0);
    }

    /// Calls that have addressed a device so far (NVML mock's tasksmackNvmlMockDeviceQueries).
    [[nodiscard]] unsigned int deviceQueries() const
    {
        return m_DeviceQueries != nullptr ? m_DeviceQueries() : 0U;
    }

    [[nodiscard]] bool countsDeviceQueries() const
    {
        return m_DeviceQueries != nullptr;
    }

    /// Calls that have addressed mock device `index`, handle lookups included (#1270).
    [[nodiscard]] unsigned int queriesForDevice(unsigned int index) const
    {
        return m_QueriesForDevice != nullptr ? m_QueriesForDevice(index) : 0U;
    }

    [[nodiscard]] bool countsQueriesPerDevice() const
    {
        return m_QueriesForDevice != nullptr;
    }

    /// Whether the mock can stand device 0 in for the GPU that held its slot before (#1270 review).
    [[nodiscard]] bool controlsPreviousOccupant() const
    {
        return m_SetPreviousOccupant != nullptr;
    }

    /// While set, device 0 reports another UUID ("mock-nvml-previous-uuid") and no power reading.
    void setPreviousOccupant(bool enabled) const
    {
        m_SetPreviousOccupant(enabled ? 1 : 0);
    }

    /// Whether the mock can fail one device's PCI-info query (#1353).
    [[nodiscard]] bool controlsPciInfo() const
    {
        return m_SetFailingPciInfo != nullptr;
    }

    /// Mock device `index`'s nvmlDeviceGetPciInfo fails (NO_FAILING_HANDLE: none).
    void setFailingPciInfoDevice(unsigned int index) const
    {
        m_SetFailingPciInfo(index);
    }
};

// #1162: a device whose handle NVML won't return is skipped, not sampled through a null handle
// as an all-zero phantom GPU.
// #1111: a sensor read that fails (timeout, GPU lost, driver reset) is marked unread, not reported
// as a real-looking 0.
TEST(LinuxNVMLGPUProbeTest, FailedSensorReadsAreMarkedUnavailable)
{
    const auto envGuard = TestSupport::checkMockGpuLibrariesPreloaded();
    if (!envGuard.mocksPreloaded())
    {
        GTEST_SKIP() << "Mock NVML library not preloaded; run via CTest or set LD_LIBRARY_PATH=" TASKSMACK_TEST_GPU_MOCK_DIR;
    }
    const NvmlMockControls controls;
    ASSERT_TRUE(controls.available());

    NVMLGPUProbe probe(TestSupport::ISOLATED_PCI_ROOT);
    ASSERT_TRUE(probe.isAvailable());

    const auto healthy = probe.readGPUCounters();
    ASSERT_FALSE(healthy.empty());
    EXPECT_TRUE(healthy[0].utilizationAvailable);
    EXPECT_TRUE(healthy[0].temperatureAvailable);
    EXPECT_TRUE(healthy[0].powerAvailable);
    EXPECT_TRUE(healthy[0].gpuClockAvailable);
    EXPECT_TRUE(healthy[0].encoderAvailable);
    EXPECT_TRUE(healthy[0].decoderAvailable);

    controls.failSensorReads(true);
    const auto failed = probe.readGPUCounters();
    ASSERT_FALSE(failed.empty());
    EXPECT_FALSE(failed[0].utilizationAvailable);
    EXPECT_FALSE(failed[0].temperatureAvailable);
    EXPECT_FALSE(failed[0].powerAvailable);
    EXPECT_FALSE(failed[0].gpuClockAvailable);
    EXPECT_FALSE(failed[0].memoryAvailable);
    EXPECT_FALSE(failed[0].encoderAvailable);
    EXPECT_FALSE(failed[0].decoderAvailable);
    EXPECT_GT(healthy[0].fanSpeedMaxRaw, 0U);
    EXPECT_EQ(failed[0].fanSpeedRaw, healthy[0].fanSpeedRaw); // reads that still succeed are unaffected
}

TEST(LinuxNVMLGPUProbeTest, DeviceWithoutAHandleIsSkipped)
{
    const auto envGuard = TestSupport::checkMockGpuLibrariesPreloaded();
    if (!envGuard.mocksPreloaded())
    {
        GTEST_SKIP() << "Mock NVML library not preloaded; run via CTest or set LD_LIBRARY_PATH=" TASKSMACK_TEST_GPU_MOCK_DIR;
    }
    const NvmlMockControls controls;
    ASSERT_TRUE(controls.available());
    controls.configure(0, -1);

    NVMLGPUProbe probe(TestSupport::ISOLATED_PCI_ROOT);
    ASSERT_TRUE(probe.isAvailable());

    const auto gpus = probe.enumerateGPUs();
    ASSERT_EQ(gpus.size(), 1U);
    EXPECT_EQ(gpus[0].deviceIndex, 1U);
    EXPECT_EQ(gpus[0].id, "nvidia-1");

    const auto counters = probe.readGPUCounters();
    ASSERT_EQ(counters.size(), 1U);
    EXPECT_EQ(counters[0].gpuId, "nvidia-1");
}

// #1162: ids are resolved once at load, so a UUID failure afterwards can't turn a GPU into a
// different "nvidia-N" id for one sample, and sampling makes no further UUID calls.
TEST(LinuxNVMLGPUProbeTest, DeviceIdsAreResolvedOnceAtLoad)
{
    const auto envGuard = TestSupport::checkMockGpuLibrariesPreloaded();
    if (!envGuard.mocksPreloaded())
    {
        GTEST_SKIP() << "Mock NVML library not preloaded; run via CTest or set LD_LIBRARY_PATH=" TASKSMACK_TEST_GPU_MOCK_DIR;
    }
    const NvmlMockControls controls;
    ASSERT_TRUE(controls.available());
    controls.configure(NvmlMockControls::NO_FAILING_HANDLE, 2); // every UUID call after load fails

    NVMLGPUProbe probe(TestSupport::ISOLATED_PCI_ROOT);
    ASSERT_TRUE(probe.isAvailable());
    const unsigned int callsAtLoad = controls.uuidCalls();

    const auto counters = probe.readGPUCounters();
    const auto processCounters = probe.readProcessGPUCounters();
    const auto gpus = probe.enumerateGPUs();

    ASSERT_EQ(counters.size(), 2U);
    EXPECT_EQ(counters[0].gpuId, "mock-nvml-uuid-0");
    ASSERT_FALSE(processCounters.empty());
    EXPECT_EQ(processCounters.front().gpuId, "mock-nvml-uuid-0");
    ASSERT_EQ(gpus.size(), 2U);
    EXPECT_EQ(gpus[0].id, "mock-nvml-uuid-0");
    EXPECT_EQ(controls.uuidCalls(), callsAtLoad);
}

TEST(LinuxNVMLGPUProbeTest, MockLibraryReturnsExpectedCountersAndMergesProcessEngines)
{
    const auto envGuard = TestSupport::checkMockGpuLibrariesPreloaded();
    if (!envGuard.mocksPreloaded())
    {
        GTEST_SKIP() << "Mock NVML library not preloaded; run via CTest or set LD_LIBRARY_PATH=" TASKSMACK_TEST_GPU_MOCK_DIR;
    }
    NVMLGPUProbe probe(TestSupport::ISOLATED_PCI_ROOT);

    ASSERT_TRUE(probe.isAvailable());

    const auto counters = probe.readGPUCounters();
    ASSERT_EQ(counters.size(), 2U);

    EXPECT_EQ(counters[0].gpuId, "mock-nvml-uuid-0");
    EXPECT_DOUBLE_EQ(counters[0].utilizationPercent, 75.0);
    EXPECT_EQ(counters[0].memoryUsedBytes, 2ULL * 1024ULL * 1024ULL * 1024ULL);
    EXPECT_EQ(counters[0].memoryTotalBytes, 8ULL * 1024ULL * 1024ULL * 1024ULL);
    EXPECT_EQ(counters[0].temperatureC, 65);
    EXPECT_DOUBLE_EQ(counters[0].powerDrawWatts, 125.0);
    EXPECT_DOUBLE_EQ(counters[0].powerLimitWatts, 250.0);
    EXPECT_EQ(counters[0].gpuClockMHz, 1800U);
    EXPECT_EQ(counters[0].fanSpeedRaw, 40U);
    EXPECT_EQ(counters[0].fanSpeedMaxRaw, 100U); // NVML already returns 0-100
    // NVML's video-engine percentages, not their sampling period (#1477).
    EXPECT_TRUE(counters[0].encoderAvailable);
    EXPECT_DOUBLE_EQ(counters[0].encoderUtilPercent, 30.0);
    EXPECT_TRUE(counters[0].decoderAvailable);
    EXPECT_DOUBLE_EQ(counters[0].decoderUtilPercent, 12.0);

    EXPECT_EQ(counters[1].gpuId, "nvidia-1");
    EXPECT_DOUBLE_EQ(counters[1].utilizationPercent, 25.0);
    // Device 1 has no video engines (NVML_ERROR_NOT_SUPPORTED): unread, not 0%.
    EXPECT_FALSE(counters[1].encoderAvailable);
    EXPECT_FALSE(counters[1].decoderAvailable);

    // The mock answers like real NVML: INSUFFICIENT_SIZE for the count query, the _v3 stride, and
    // NVML_VALUE_NOT_AVAILABLE for one process's memory (#1092).
    const auto processCounters = probe.readProcessGPUCounters();
    ASSERT_EQ(processCounters.size(), 3U);

    const auto merged = std::ranges::find_if(processCounters, [](const ProcessGPUCounters& counter) { return counter.pid == 123; });
    ASSERT_NE(merged, processCounters.end());
    EXPECT_EQ(merged->gpuId, "mock-nvml-uuid-0");
    EXPECT_EQ(merged->gpuMemoryBytes, 222U);
    ASSERT_EQ(merged->activeEngines.size(), 2U);
    EXPECT_EQ(merged->activeEngines[0], "Compute");
    EXPECT_EQ(merged->activeEngines[1], "3D");

    const auto graphicsOnly = std::ranges::find_if(processCounters, [](const ProcessGPUCounters& counter) { return counter.pid == 456; });
    ASSERT_NE(graphicsOnly, processCounters.end());
    EXPECT_EQ(graphicsOnly->gpuId, "mock-nvml-uuid-0");
    EXPECT_EQ(graphicsOnly->gpuMemoryBytes, 333U);
    ASSERT_EQ(graphicsOnly->activeEngines.size(), 1U);
    EXPECT_EQ(graphicsOnly->activeEngines[0], "3D");

    // Memory NVML can't report is not passed on as ~16 EiB.
    const auto noMemory = std::ranges::find_if(processCounters, [](const ProcessGPUCounters& counter) { return counter.pid == 789; });
    ASSERT_NE(noMemory, processCounters.end());
    EXPECT_EQ(noMemory->gpuMemoryBytes, 0U);
    // Each process's newest utilization sample (#2589); 789 has none, so it's idle.
    EXPECT_DOUBLE_EQ(merged->gpuUtilPercent, 37.0);
    EXPECT_DOUBLE_EQ(merged->encoderUtilPercent, 4.0);
    EXPECT_DOUBLE_EQ(merged->decoderUtilPercent, 6.0);
    EXPECT_DOUBLE_EQ(graphicsOnly->gpuUtilPercent, 12.0);
    EXPECT_DOUBLE_EQ(noMemory->gpuUtilPercent, 0.0);
    EXPECT_TRUE(probe.capabilities().hasPerProcessUtilization);

    // The next read asks only for newer samples: none, so every process is idle.
    const auto later = probe.readProcessGPUCounters();
    EXPECT_TRUE(std::ranges::all_of(later, [](const ProcessGPUCounters& counter) { return counter.gpuUtilPercent == 0.0; }));
}

// =============================================================================
// Runtime PM helpers (#1117)
// =============================================================================

TEST(PciRuntimePmTest, OnlySuspendedAndSuspendingCountAsAsleep)
{
    EXPECT_TRUE(PciRuntimePm::isSuspendedStatus("suspended"));
    EXPECT_TRUE(PciRuntimePm::isSuspendedStatus("suspended\n"));
    EXPECT_TRUE(PciRuntimePm::isSuspendedStatus("suspending"));
    EXPECT_FALSE(PciRuntimePm::isSuspendedStatus("active"));
    EXPECT_FALSE(PciRuntimePm::isSuspendedStatus("resuming"));
    EXPECT_FALSE(PciRuntimePm::isSuspendedStatus("unsupported"));
    EXPECT_FALSE(PciRuntimePm::isSuspendedStatus(""));
}

TEST(PciRuntimePmTest, UnreadableStatusIsAwake)
{
    EXPECT_FALSE(PciRuntimePm::isRuntimeSuspended(""));
    EXPECT_FALSE(PciRuntimePm::isRuntimeSuspended("/nonexistent/tasksmack/pci/0000:01:00.0"));
}

TEST(NVMLGPUProbeMathTest, SysfsPciAddressUsesTheKernelsFourDigitDomain)
{
    NVML::nvmlPciInfo_t pci{};
    pci.domain = 0;
    pci.bus = 0x01;
    pci.device = 0;
    std::strncpy(std::data(pci.busId), "00000000:01:00.0", std::size(pci.busId) - 1);
    EXPECT_EQ(NVMLGPUProbeMath::sysfsPciAddress(pci), "0000:01:00.0");

    pci.domain = 0x10000; // wider domains keep every digit, as sysfs prints them
    pci.bus = 0xc1;
    pci.device = 0x1f;
    std::strncpy(std::data(pci.busId), "00010000:C1:1F.3", std::size(pci.busId) - 1);
    EXPECT_EQ(NVMLGPUProbeMath::sysfsPciAddress(pci), "10000:c1:1f.3");

    pci.busId[0] = '\0'; // no busId: function 0
    EXPECT_EQ(NVMLGPUProbeMath::sysfsPciAddress(pci), "10000:c1:1f.0");
}

// The function number nvmlPciInfo_t has no field for, read from busId's ".F" suffix (shared with the
// Windows probe, which needs it to tell two functions of one device apart).
TEST(NVMLGPUProbeMathTest, PciFunctionComesFromTheBusIdSuffix)
{
    NVML::nvmlPciInfo_t pci{};
    std::strncpy(std::data(pci.busId), "00000000:01:00.3", std::size(pci.busId) - 1);
    EXPECT_EQ(NVML::pciFunction(pci), std::optional<std::uint32_t>{3});
    std::strncpy(std::data(pci.busId), "00000000:01:00.9", std::size(pci.busId) - 1);
    EXPECT_FALSE(NVML::pciFunction(pci).has_value()) << "Not a PCI function digit";
    pci.busId[0] = '\0';
    EXPECT_FALSE(NVML::pciFunction(pci).has_value());
}

// =============================================================================
// Per-device sensor capabilities (#1112) and runtime PM (#1117)
// =============================================================================

// #1272 review: a transient failure (NVML_ERROR_TIMEOUT) while sensors are probed at enumeration
// doesn't hide them for the session; only NVML_ERROR_NOT_SUPPORTED does. Once reads recover the
// sensors report values.
TEST(LinuxNVMLGPUProbeTest, ATransientFailureAtEnumerationKeepsTheSensors)
{
    const auto envGuard = TestSupport::checkMockGpuLibrariesPreloaded();
    if (!envGuard.mocksPreloaded())
    {
        GTEST_SKIP() << "Mock NVML library not preloaded; run via CTest or set LD_LIBRARY_PATH=" TASKSMACK_TEST_GPU_MOCK_DIR;
    }
    const NvmlMockControls controls;
    NVMLGPUProbe probe(TestSupport::ISOLATED_PCI_ROOT);
    ASSERT_TRUE(probe.isAvailable());

    controls.failSensorReads(true);
    const auto gpus = probe.enumerateGPUs();
    controls.failSensorReads(false);
    ASSERT_EQ(gpus.size(), 2U);
    const auto desktop = gpus[0].sensorCapabilities.value_or(GPUCapabilities{});
    EXPECT_TRUE(desktop.hasTemperature);
    EXPECT_TRUE(desktop.hasPowerMetrics);
    EXPECT_TRUE(desktop.hasClockSpeeds);
    EXPECT_TRUE(desktop.hasEncoderDecoder);
    const auto laptop = gpus[1].sensorCapabilities.value_or(GPUCapabilities{});
    EXPECT_FALSE(laptop.hasPowerMetrics); // NOT_SUPPORTED still means unsupported
    EXPECT_FALSE(laptop.hasEncoderDecoder);

    const auto counters = probe.readGPUCounters();
    ASSERT_FALSE(counters.empty());
    EXPECT_TRUE(counters[0].temperatureAvailable);
}

// Like the Windows probe since #1040: device 1 (a laptop GPU in the mock) reports no power or fan,
// so its GPUInfo says so instead of inheriting NVML's probe-wide capabilities.
TEST(LinuxNVMLGPUProbeTest, SensorCapabilitiesArePerDevice)
{
    const auto envGuard = TestSupport::checkMockGpuLibrariesPreloaded();
    if (!envGuard.mocksPreloaded())
    {
        GTEST_SKIP() << "Mock NVML library not preloaded; run via CTest or set LD_LIBRARY_PATH=" TASKSMACK_TEST_GPU_MOCK_DIR;
    }
    NVMLGPUProbe probe(TestSupport::ISOLATED_PCI_ROOT);
    ASSERT_TRUE(probe.isAvailable());

    const auto gpus = probe.enumerateGPUs();
    ASSERT_EQ(gpus.size(), 2U);

    ASSERT_TRUE(gpus[0].sensorCapabilities.has_value());
    const auto desktop = gpus[0].sensorCapabilities.value_or(GPUCapabilities{});
    EXPECT_TRUE(desktop.hasTemperature);
    EXPECT_TRUE(desktop.hasPowerMetrics);
    EXPECT_TRUE(desktop.hasClockSpeeds);
    EXPECT_TRUE(desktop.hasFanSpeed);
    EXPECT_TRUE(desktop.hasEncoderDecoder); // #1477

    ASSERT_TRUE(gpus[1].sensorCapabilities.has_value());
    const auto laptop = gpus[1].sensorCapabilities.value_or(GPUCapabilities{});
    EXPECT_TRUE(laptop.hasTemperature);
    EXPECT_FALSE(laptop.hasPowerMetrics);
    EXPECT_TRUE(laptop.hasClockSpeeds);
    EXPECT_FALSE(laptop.hasFanSpeed);
    EXPECT_FALSE(laptop.hasEncoderDecoder); // its video-engine queries return NVML_ERROR_NOT_SUPPORTED

    // The PCI identity is reported too.
    ASSERT_TRUE(gpus[1].pciLocation.has_value());
    EXPECT_EQ(gpus[1].pciLocation.value_or(PciLocation{}).bus, 0x41U);
}

// A runtime-suspended GPU is not queried at all (no sensor read, no process list), so the probe
// doesn't keep a hybrid laptop's dGPU awake; its readings are unavailable and it is marked asleep.
TEST(LinuxNVMLGPUProbeTest, RuntimeSuspendedGpuIsNotQueried)
{
    const auto envGuard = TestSupport::checkMockGpuLibrariesPreloaded();
    if (!envGuard.mocksPreloaded())
    {
        GTEST_SKIP() << "Mock NVML library not preloaded; run via CTest or set LD_LIBRARY_PATH=" TASKSMACK_TEST_GPU_MOCK_DIR;
    }
    const NvmlMockControls controls;
    ASSERT_TRUE(controls.countsDeviceQueries());

    const TestSupport::ScopedTempDir pciRoot("tasksmack_nvml_runtime_pm");
    const auto setStatus = [&pciRoot](const std::string& address, const std::string& status)
    {
        std::filesystem::create_directories(pciRoot.path / address / "power");
        std::ofstream(pciRoot.path / address / "power" / "runtime_status") << status << "\n";
    };
    setStatus("0000:01:00.0", "active");
    setStatus("0000:41:00.0", "active");

    NVMLGPUProbe probe(pciRoot.path.string());
    ASSERT_TRUE(probe.isAvailable());
    const auto awake = probe.readGPUCounters(); // reads the memory totals while awake
    ASSERT_EQ(awake.size(), 2U);
    EXPECT_FALSE(awake[0].suspended);
    EXPECT_TRUE(awake[0].utilizationAvailable);

    setStatus("0000:01:00.0", "suspended");
    setStatus("0000:41:00.0", "suspended");
    const unsigned int queriesBefore = controls.deviceQueries();
    const auto asleep = probe.readGPUCounters();
    const auto processes = probe.readProcessGPUCounters();
    EXPECT_EQ(controls.deviceQueries(), queriesBefore); // nothing addressed a sleeping device

    ASSERT_EQ(asleep.size(), 2U);
    EXPECT_EQ(asleep[0].gpuId, "mock-nvml-uuid-0");
    EXPECT_TRUE(asleep[0].suspended);
    EXPECT_FALSE(asleep[0].utilizationAvailable);
    EXPECT_FALSE(asleep[0].temperatureAvailable);
    EXPECT_FALSE(asleep[0].powerAvailable);
    EXPECT_FALSE(asleep[0].gpuClockAvailable);
    EXPECT_FALSE(asleep[0].memoryAvailable);
    EXPECT_FALSE(asleep[0].encoderAvailable);
    EXPECT_FALSE(asleep[0].decoderAvailable);
    EXPECT_EQ(asleep[0].fanSpeedMaxRaw, 0U);
    EXPECT_EQ(asleep[0].memoryTotalBytes, 8ULL * 1024ULL * 1024ULL * 1024ULL); // last total read awake
    EXPECT_TRUE(processes.empty());

    // Enumerating doesn't wake it to probe sensors either: the probe's capabilities apply.
    const auto gpus = probe.enumerateGPUs();
    ASSERT_EQ(gpus.size(), 2U);
    EXPECT_FALSE(gpus[0].sensorCapabilities.has_value());

    // Awake again: read as normal.
    setStatus("0000:01:00.0", "active");
    const auto woken = probe.readGPUCounters();
    ASSERT_EQ(woken.size(), 2U);
    EXPECT_FALSE(woken[0].suspended);
    EXPECT_DOUBLE_EQ(woken[0].utilizationPercent, 75.0);
    EXPECT_TRUE(woken[1].suspended);
}

// =============================================================================
// Re-enumeration (#1116, #1289, #1270)
// =============================================================================

/// A fake /sys/bus/pci/devices entry for a GPU: vendor and class attributes, a driver link, and
/// power/runtime_status.
void makePciDevice(const std::filesystem::path& root,
                   const std::string& address,
                   const std::string& vendor,
                   const std::string& driver,
                   const std::string& runtimeStatus = "active",
                   const std::string& pciClass = "0x030000")
{
    const auto dir = root / address;
    std::filesystem::create_directories(dir / "power");
    std::ofstream(dir / "vendor") << vendor << "\n";
    std::ofstream(dir / "class") << pciClass << "\n";
    std::ofstream(dir / "power" / "runtime_status") << runtimeStatus << "\n";
    if (!driver.empty())
    {
        std::filesystem::create_symlink("/nonexistent/drivers/" + driver, dir / "driver");
    }
}

void setRuntimeStatus(const std::filesystem::path& root, const std::string& address, const std::string& status)
{
    std::ofstream(root / address / "power" / "runtime_status") << status << "\n";
}

/// A fake /proc/driver/nvidia/gpus/<address>/information, laid out as the driver prints it (#1270).
/// An empty `uuid` leaves the line out, as the driver does before the GPU's UUID is cached.
void makeProcGpuInformation(const std::filesystem::path& root,
                            const std::string& address,
                            const std::string& model,
                            const std::string& uuid)
{
    std::filesystem::create_directories(root / address);
    std::ofstream file(root / address / "information");
    file << "Model: \t\t " << model << "\n" << "IRQ:   \t\t 142\n";
    if (!uuid.empty())
    {
        file << "GPU UUID: \t " << uuid << "\n";
    }
    file << "Video BIOS: \t ??.??.??.??.??\n" << "Bus Location: \t " << address << "\n";
}

TEST(PciDisplayDevicesTest, ListsOnlyTheVendorsDisplayDevicesWithTheirDriver)
{
    const TestSupport::ScopedTempDir pciRoot("tasksmack_pci_display");
    makePciDevice(pciRoot.path, "0000:41:00.0", "0x10de", "");
    makePciDevice(pciRoot.path, "0000:01:00.0", "0x10de", "nvidia");
    makePciDevice(pciRoot.path, "0000:01:00.1", "0x10de", "snd_hda_intel", "active", "0x040300"); // HDMI audio
    makePciDevice(pciRoot.path, "0000:03:00.0", "0x1002", "amdgpu", "active", "0x038000");
    makePciDevice(pciRoot.path, "0000:00:02.0", "0x8086", "i915");

    EXPECT_EQ(PciDisplayDevices::list(pciRoot.path.string(), PciDisplayDevices::PCI_VENDOR_NVIDIA),
              (std::vector<std::string>{"0000:01:00.0=nvidia", "0000:41:00.0="}));
    EXPECT_EQ(PciDisplayDevices::list(pciRoot.path.string(), PciDisplayDevices::PCI_VENDOR_AMD),
              (std::vector<std::string>{"0000:03:00.0=amdgpu"}));
    EXPECT_TRUE(PciDisplayDevices::list(TestSupport::ISOLATED_PCI_ROOT, PciDisplayDevices::PCI_VENDOR_NVIDIA).empty());
}

// #1116: a GPU lost after a driver reset (NVML_ERROR_GPU_IS_LOST) gets NVML re-initialised at the next
// full rescan -- not on every sample -- and the rebuilt device list no longer has it.
TEST(LinuxNVMLGPUProbeTest, ALostGpuReinitialisesNvmlOnTheNextFullRescan)
{
    const auto envGuard = TestSupport::checkMockGpuLibrariesPreloaded();
    if (!envGuard.mocksPreloaded())
    {
        GTEST_SKIP() << "Mock NVML library not preloaded; run via CTest or set LD_LIBRARY_PATH=" TASKSMACK_TEST_GPU_MOCK_DIR;
    }
    const NvmlMockControls controls;
    ASSERT_TRUE(controls.controlsDeviceSet());

    NVMLGPUProbe probe(TestSupport::ISOLATED_PCI_ROOT);
    ASSERT_TRUE(probe.isAvailable());
    ASSERT_EQ(probe.enumerateGPUs().size(), 2U);
    EXPECT_FALSE(probe.rescanGPUs(GPURescan::Full)); // nothing changed: no re-init
    const unsigned int initsBefore = controls.initCalls();

    // Device 1 falls off the bus: its reads report it lost, and NVML would no longer list it.
    controls.setLostDevice(1);
    controls.setDeviceCount(1);
    const auto lost = probe.readGPUCounters();
    ASSERT_EQ(lost.size(), 2U);
    EXPECT_FALSE(lost[1].utilizationAvailable);
    EXPECT_FALSE(probe.rescanGPUs(GPURescan::Quick)); // waits for the full rescan
    EXPECT_EQ(controls.initCalls(), initsBefore);

    EXPECT_TRUE(probe.rescanGPUs(GPURescan::Full));
    EXPECT_EQ(controls.initCalls(), initsBefore + 1);
    ASSERT_TRUE(probe.isAvailable());
    const auto gpus = probe.enumerateGPUs();
    ASSERT_EQ(gpus.size(), 1U);
    EXPECT_EQ(gpus[0].id, "mock-nvml-uuid-0"); // the survivor keeps its id, so its history carries on
    EXPECT_EQ(gpus[0].name, "Mock NVIDIA GPU 0");
    const auto counters = probe.readGPUCounters();
    ASSERT_EQ(counters.size(), 1U);
    EXPECT_EQ(counters[0].gpuId, "mock-nvml-uuid-0");

    EXPECT_FALSE(probe.rescanGPUs(GPURescan::Full)); // recovered: no further re-init
    EXPECT_EQ(controls.initCalls(), initsBefore + 1);
}

// #1116: a GPU hot-plugged after startup (it appears under /sys/bus/pci/devices) gets NVML
// re-initialised at the next full rescan, and is enumerated beside the existing one, whose id stays.
TEST(LinuxNVMLGPUProbeTest, AHotPluggedGpuIsFoundOnTheNextFullRescan)
{
    const auto envGuard = TestSupport::checkMockGpuLibrariesPreloaded();
    if (!envGuard.mocksPreloaded())
    {
        GTEST_SKIP() << "Mock NVML library not preloaded; run via CTest or set LD_LIBRARY_PATH=" TASKSMACK_TEST_GPU_MOCK_DIR;
    }
    const NvmlMockControls controls;
    ASSERT_TRUE(controls.controlsDeviceSet());
    const TestSupport::ScopedTempDir pciRoot("tasksmack_nvml_hotplug");
    makePciDevice(pciRoot.path, "0000:01:00.0", "0x10de", "nvidia");
    controls.setDeviceCount(1);

    NVMLGPUProbe probe(pciRoot.path.string());
    ASSERT_TRUE(probe.isAvailable());
    ASSERT_EQ(probe.enumerateGPUs().size(), 1U);
    const unsigned int initsBefore = controls.initCalls();
    EXPECT_FALSE(probe.rescanGPUs(GPURescan::Full));
    EXPECT_FALSE(probe.rescanGPUs(GPURescan::Quick));

    makePciDevice(pciRoot.path, "0000:41:00.0", "0x10de", "nvidia");
    controls.setDeviceCount(2);
    EXPECT_FALSE(probe.rescanGPUs(GPURescan::Quick)); // a quick rescan doesn't scan sysfs
    EXPECT_TRUE(probe.rescanGPUs(GPURescan::Full));
    EXPECT_EQ(controls.initCalls(), initsBefore + 1);

    const auto gpus = probe.enumerateGPUs();
    ASSERT_EQ(gpus.size(), 2U);
    EXPECT_EQ(gpus[0].id, "mock-nvml-uuid-0");
    EXPECT_EQ(gpus[1].id, "nvidia-1");
    EXPECT_EQ(probe.readGPUCounters().size(), 2U);
}

// #1289: a GPU asleep at enumeration gets no sensor set of its own (it isn't woken to probe one). On
// its first awake sample a quick rescan asks for a re-enumeration, which finds its own sensors -- the
// mock's device 1 has no power or fan reading -- and later rescans ask for nothing more.
TEST(LinuxNVMLGPUProbeTest, AGpuAsleepAtEnumerationGetsItsOwnSensorsOnceAwake)
{
    const auto envGuard = TestSupport::checkMockGpuLibrariesPreloaded();
    if (!envGuard.mocksPreloaded())
    {
        GTEST_SKIP() << "Mock NVML library not preloaded; run via CTest or set LD_LIBRARY_PATH=" TASKSMACK_TEST_GPU_MOCK_DIR;
    }
    const NvmlMockControls controls;
    ASSERT_TRUE(controls.countsDeviceQueries());
    const TestSupport::ScopedTempDir pciRoot("tasksmack_nvml_wake");
    const TestSupport::ScopedTempDir procRoot("tasksmack_nvml_wake_proc");
    makePciDevice(pciRoot.path, "0000:01:00.0", "0x10de", "nvidia");
    makePciDevice(pciRoot.path, "0000:41:00.0", "0x10de", "nvidia", "suspended");
    makeProcGpuInformation(procRoot.path, "0000:41:00.0", "Mock NVIDIA GPU 1", "");

    NVMLGPUProbe probe(pciRoot.path.string(), procRoot.path.string());
    ASSERT_TRUE(probe.isAvailable());
    const auto asleep = probe.enumerateGPUs();
    ASSERT_EQ(asleep.size(), 2U);
    EXPECT_TRUE(asleep[0].sensorCapabilities.has_value());
    EXPECT_FALSE(asleep[1].sensorCapabilities.has_value());
    EXPECT_EQ(asleep[1].name, "Mock NVIDIA GPU 1"); // the driver's procfs name, not an NVML query

    const unsigned int queriesWhileAsleep = controls.deviceQueries();
    EXPECT_FALSE(probe.rescanGPUs(GPURescan::Quick)); // still asleep: nothing to find yet
    EXPECT_FALSE(probe.rescanGPUs(GPURescan::Full));
    EXPECT_EQ(controls.deviceQueries(), queriesWhileAsleep); // and nothing addressed it

    setRuntimeStatus(pciRoot.path, "0000:41:00.0", "active");
    EXPECT_TRUE(probe.rescanGPUs(GPURescan::Quick));
    const auto awake = probe.enumerateGPUs();
    ASSERT_EQ(awake.size(), 2U);
    ASSERT_TRUE(awake[1].sensorCapabilities.has_value());
    const auto sensors = awake[1].sensorCapabilities.value_or(GPUCapabilities{});
    EXPECT_TRUE(sensors.hasTemperature);
    EXPECT_TRUE(sensors.hasClockSpeeds);
    EXPECT_FALSE(sensors.hasPowerMetrics);
    EXPECT_FALSE(sensors.hasFanSpeed);
    EXPECT_FALSE(probe.rescanGPUs(GPURescan::Quick)); // found: no more re-enumerations

    // Asleep again, the sensor set found while awake is kept, and enumerating doesn't query it.
    setRuntimeStatus(pciRoot.path, "0000:41:00.0", "suspended");
    const unsigned int queriesBefore = controls.deviceQueries();
    const auto again = probe.enumerateGPUs();
    EXPECT_EQ(controls.deviceQueries(), queriesBefore);
    ASSERT_EQ(again.size(), 2U);
    EXPECT_TRUE(again[1].sensorCapabilities.has_value());
}

// #1270: GPUs already asleep when NVML starts get no device-addressed call at all -- not even the
// handle lookup, which is what wakes a GPU -- at load, at enumeration or at a rescan. They are
// described from sysfs and the driver's procfs instead.
TEST(LinuxNVMLGPUProbeTest, GpusAsleepAtLoadAreNotAddressed)
{
    const auto envGuard = TestSupport::checkMockGpuLibrariesPreloaded();
    if (!envGuard.mocksPreloaded())
    {
        GTEST_SKIP() << "Mock NVML library not preloaded; run via CTest or set LD_LIBRARY_PATH=" TASKSMACK_TEST_GPU_MOCK_DIR;
    }
    const NvmlMockControls controls;
    ASSERT_TRUE(controls.countsQueriesPerDevice());
    const TestSupport::ScopedTempDir pciRoot("tasksmack_nvml_enum_asleep");
    const TestSupport::ScopedTempDir procRoot("tasksmack_nvml_enum_asleep_proc");
    makePciDevice(pciRoot.path, "0000:01:00.0", "0x10de", "nvidia", "suspended");
    makePciDevice(pciRoot.path, "0000:41:00.0", "0x10de", "nvidia", "suspended");
    std::ofstream(pciRoot.path / "0000:01:00.0" / "device") << "0x2684\n";
    makeProcGpuInformation(procRoot.path, "0000:01:00.0", "Mock NVIDIA GPU 0", "mock-nvml-uuid-0");
    const unsigned int device0Before = controls.queriesForDevice(0);
    const unsigned int device1Before = controls.queriesForDevice(1);

    NVMLGPUProbe probe(pciRoot.path.string(), procRoot.path.string());
    ASSERT_TRUE(probe.isAvailable());
    const auto gpus = probe.enumerateGPUs();
    const auto counters = probe.readGPUCounters();
    const auto processes = probe.readProcessGPUCounters();
    EXPECT_FALSE(probe.rescanGPUs(GPURescan::Quick));
    EXPECT_FALSE(probe.rescanGPUs(GPURescan::Full));
    EXPECT_EQ(controls.queriesForDevice(0), device0Before);
    EXPECT_EQ(controls.queriesForDevice(1), device1Before);

    ASSERT_EQ(gpus.size(), 2U);
    EXPECT_EQ(gpus[0].name, "Mock NVIDIA GPU 0"); // from procfs
    EXPECT_EQ(gpus[0].id, "mock-nvml-uuid-0");    // the UUID the driver cached: the id NVML will give
    EXPECT_EQ(gpus[0].pciLocation, (PciLocation{.bus = 0x01, .device = 0, .function = 0, .domain = 0}));
    EXPECT_EQ(gpus[0].pciDeviceId, 0x2684'10DEU); // NVML's encoding, from sysfs
    EXPECT_FALSE(gpus[0].sensorCapabilities.has_value());
    EXPECT_EQ(gpus[1].name, "NVIDIA GPU"); // no procfs entry: a generic name until it wakes
    EXPECT_EQ(gpus[1].id, "nvidia-0000:41:00.0");
    EXPECT_EQ(gpus[1].pciLocation, (PciLocation{.bus = 0x41, .device = 0, .function = 0, .domain = 0}));
    ASSERT_EQ(counters.size(), 2U);
    EXPECT_TRUE(counters[0].suspended);
    EXPECT_FALSE(counters[0].utilizationAvailable);
    EXPECT_TRUE(processes.empty());
}

// #1270: a GPU deferred at load is looked up by its PCI address once it wakes: the quick rescan asks
// for a re-enumeration, which reads its NVML identity, index and sensors. The id the driver's procfs
// gave is kept (NVML can't report this mock device's UUID), so its history carries on. The GPU that
// was awake at load was looked up the same way and read as normal throughout.
TEST(LinuxNVMLGPUProbeTest, AGpuDeferredAtLoadIsLookedUpOnceAwake)
{
    const auto envGuard = TestSupport::checkMockGpuLibrariesPreloaded();
    if (!envGuard.mocksPreloaded())
    {
        GTEST_SKIP() << "Mock NVML library not preloaded; run via CTest or set LD_LIBRARY_PATH=" TASKSMACK_TEST_GPU_MOCK_DIR;
    }
    const NvmlMockControls controls;
    ASSERT_TRUE(controls.countsQueriesPerDevice());
    const TestSupport::ScopedTempDir pciRoot("tasksmack_nvml_deferred_wake");
    const TestSupport::ScopedTempDir procRoot("tasksmack_nvml_deferred_wake_proc");
    makePciDevice(pciRoot.path, "0000:01:00.0", "0x10de", "nvidia");
    makePciDevice(pciRoot.path, "0000:41:00.0", "0x10de", "nvidia", "suspended");
    makeProcGpuInformation(procRoot.path, "0000:41:00.0", "Mock NVIDIA GPU 1 (procfs)", "GPU-proc-uuid-1");
    const unsigned int device1Before = controls.queriesForDevice(1);

    NVMLGPUProbe probe(pciRoot.path.string(), procRoot.path.string());
    ASSERT_TRUE(probe.isAvailable());
    const auto asleep = probe.enumerateGPUs();
    const auto asleepCounters = probe.readGPUCounters();
    EXPECT_FALSE(probe.rescanGPUs(GPURescan::Quick));
    EXPECT_EQ(controls.queriesForDevice(1), device1Before);
    ASSERT_EQ(asleep.size(), 2U);
    EXPECT_EQ(asleep[0].id, "mock-nvml-uuid-0");
    EXPECT_EQ(asleep[0].name, "Mock NVIDIA GPU 0");
    EXPECT_EQ(asleep[0].deviceIndex, 0U);
    EXPECT_TRUE(asleep[0].sensorCapabilities.has_value());
    EXPECT_EQ(asleep[1].id, "GPU-proc-uuid-1");
    EXPECT_EQ(asleep[1].name, "Mock NVIDIA GPU 1 (procfs)");
    ASSERT_EQ(asleepCounters.size(), 2U);
    EXPECT_DOUBLE_EQ(asleepCounters[0].utilizationPercent, 75.0);
    EXPECT_TRUE(asleepCounters[1].suspended);

    // Awake, but not yet looked up: unread (not marked asleep), and no process query through it.
    setRuntimeStatus(pciRoot.path, "0000:41:00.0", "active");
    const auto beforeLookup = probe.readGPUCounters();
    ASSERT_EQ(beforeLookup.size(), 2U);
    EXPECT_FALSE(beforeLookup[1].suspended);
    EXPECT_FALSE(beforeLookup[1].utilizationAvailable);
    EXPECT_EQ(controls.queriesForDevice(1), device1Before);

    EXPECT_TRUE(probe.rescanGPUs(GPURescan::Quick));
    const auto awake = probe.enumerateGPUs();
    EXPECT_GT(controls.queriesForDevice(1), device1Before);
    ASSERT_EQ(awake.size(), 2U);
    EXPECT_EQ(awake[1].id, "GPU-proc-uuid-1"); // kept: NVML has no UUID for this device
    EXPECT_EQ(awake[1].name, "Mock NVIDIA GPU 1");
    EXPECT_EQ(awake[1].deviceIndex, 1U);
    ASSERT_TRUE(awake[1].sensorCapabilities.has_value());
    EXPECT_FALSE(awake[1].sensorCapabilities.value_or(GPUCapabilities{}).hasFanSpeed);
    EXPECT_FALSE(probe.rescanGPUs(GPURescan::Quick)); // nothing left to find

    const auto counters = probe.readGPUCounters();
    ASSERT_EQ(counters.size(), 2U);
    EXPECT_EQ(counters[1].gpuId, "GPU-proc-uuid-1");
    EXPECT_FALSE(counters[1].suspended);
    EXPECT_DOUBLE_EQ(counters[1].utilizationPercent, 25.0);
    EXPECT_EQ(counters[1].memoryTotalBytes, 16ULL * 1024ULL * 1024ULL * 1024ULL);
}

// #1270: without a procfs entry the deferred GPU's provisional id is its PCI address; once awake it
// takes NVML's id, as a GPU awake at load would have had.
TEST(LinuxNVMLGPUProbeTest, AGpuDeferredWithoutProcfsTakesNvmlsIdOnceAwake)
{
    const auto envGuard = TestSupport::checkMockGpuLibrariesPreloaded();
    if (!envGuard.mocksPreloaded())
    {
        GTEST_SKIP() << "Mock NVML library not preloaded; run via CTest or set LD_LIBRARY_PATH=" TASKSMACK_TEST_GPU_MOCK_DIR;
    }
    const TestSupport::ScopedTempDir pciRoot("tasksmack_nvml_deferred_noproc");
    makePciDevice(pciRoot.path, "0000:01:00.0", "0x10de", "nvidia", "suspended");
    makePciDevice(pciRoot.path, "0000:41:00.0", "0x10de", "nvidia");

    NVMLGPUProbe probe(pciRoot.path.string(), TestSupport::ISOLATED_PCI_ROOT);
    ASSERT_TRUE(probe.isAvailable());
    const auto asleep = probe.enumerateGPUs();
    ASSERT_EQ(asleep.size(), 2U);
    EXPECT_EQ(asleep[0].id, "nvidia-0000:01:00.0");
    EXPECT_EQ(asleep[1].id, "nvidia-1"); // awake at load: looked up by address, NVML's fallback id

    setRuntimeStatus(pciRoot.path, "0000:01:00.0", "active");
    EXPECT_TRUE(probe.rescanGPUs(GPURescan::Quick));
    const auto awake = probe.enumerateGPUs();
    ASSERT_EQ(awake.size(), 2U);
    EXPECT_EQ(awake[0].id, "mock-nvml-uuid-0");
    EXPECT_EQ(awake[0].name, "Mock NVIDIA GPU 0");
}

// #1270: when sysfs doesn't account for every device NVML counts (WSL has no PCI sysfs; here one of
// two is missing), the devices can't all be found by address, so they are enumerated by index as
// before -- a GPU asleep then is described by NVML, as it always was.
TEST(LinuxNVMLGPUProbeTest, SysfsNotListingEveryNvmlDeviceFallsBackToIndexEnumeration)
{
    const auto envGuard = TestSupport::checkMockGpuLibrariesPreloaded();
    if (!envGuard.mocksPreloaded())
    {
        GTEST_SKIP() << "Mock NVML library not preloaded; run via CTest or set LD_LIBRARY_PATH=" TASKSMACK_TEST_GPU_MOCK_DIR;
    }
    const TestSupport::ScopedTempDir pciRoot("tasksmack_nvml_deferred_fallback");
    makePciDevice(pciRoot.path, "0000:41:00.0", "0x10de", "nvidia", "suspended");

    NVMLGPUProbe probe(pciRoot.path.string(), TestSupport::ISOLATED_PCI_ROOT);
    ASSERT_TRUE(probe.isAvailable());
    const auto gpus = probe.enumerateGPUs();
    ASSERT_EQ(gpus.size(), 2U);
    EXPECT_EQ(gpus[0].id, "mock-nvml-uuid-0");
    EXPECT_EQ(gpus[1].id, "nvidia-1");
    EXPECT_EQ(gpus[1].name, "Mock NVIDIA GPU 1");
}

// #1270: a GPU known while awake and asleep through an NVML restart is deferred by the restart, but
// keeps the identity it had -- found by PCI address -- with its sensor set and memory total, so its
// history carries on and it isn't addressed.
TEST(LinuxNVMLGPUProbeTest, AGpuDeferredByARestartKeepsItsIdentity)
{
    const auto envGuard = TestSupport::checkMockGpuLibrariesPreloaded();
    if (!envGuard.mocksPreloaded())
    {
        GTEST_SKIP() << "Mock NVML library not preloaded; run via CTest or set LD_LIBRARY_PATH=" TASKSMACK_TEST_GPU_MOCK_DIR;
    }
    const NvmlMockControls controls;
    ASSERT_TRUE(controls.controlsDeviceSet());
    ASSERT_TRUE(controls.countsQueriesPerDevice());
    const TestSupport::ScopedTempDir pciRoot("tasksmack_nvml_deferred_restart");
    makePciDevice(pciRoot.path, "0000:01:00.0", "0x10de", "nvidia");
    makePciDevice(pciRoot.path, "0000:41:00.0", "0x10de", "nvidia");

    NVMLGPUProbe probe(pciRoot.path.string(), TestSupport::ISOLATED_PCI_ROOT);
    ASSERT_TRUE(probe.isAvailable());
    ASSERT_EQ(probe.enumerateGPUs().size(), 2U);   // both sensor sets found while awake
    ASSERT_EQ(probe.readGPUCounters().size(), 2U); // and both memory totals

    setRuntimeStatus(pciRoot.path, "0000:41:00.0", "suspended");
    controls.setLostDevice(0);
    [[maybe_unused]] const auto lost = probe.readGPUCounters(); // device 0 reports itself lost
    controls.setLostDevice(NvmlMockControls::NO_FAILING_HANDLE);
    const unsigned int device1Before = controls.queriesForDevice(1);
    EXPECT_TRUE(probe.rescanGPUs(GPURescan::Full)); // re-initialises NVML
    const auto gpus = probe.enumerateGPUs();
    const auto counters = probe.readGPUCounters();
    EXPECT_EQ(controls.queriesForDevice(1), device1Before);

    ASSERT_EQ(gpus.size(), 2U);
    EXPECT_EQ(gpus[1].id, "nvidia-1");
    EXPECT_EQ(gpus[1].name, "Mock NVIDIA GPU 1");
    ASSERT_TRUE(gpus[1].sensorCapabilities.has_value());
    EXPECT_FALSE(gpus[1].sensorCapabilities.value_or(GPUCapabilities{}).hasPowerMetrics);
    ASSERT_EQ(counters.size(), 2U);
    EXPECT_TRUE(counters[1].suspended);
    EXPECT_EQ(counters[1].memoryTotalBytes, 16ULL * 1024ULL * 1024ULL * 1024ULL);

    // Awake again: looked up, and the id stays.
    setRuntimeStatus(pciRoot.path, "0000:41:00.0", "active");
    EXPECT_TRUE(probe.rescanGPUs(GPURescan::Quick));
    const auto awake = probe.enumerateGPUs();
    ASSERT_EQ(awake.size(), 2U);
    EXPECT_EQ(awake[1].id, "nvidia-1");
    EXPECT_FALSE(probe.rescanGPUs(GPURescan::Quick));
}

// #1270 review: a UUID reported at a restart is authoritative. A GPU asleep through the restart whose
// procfs entry now gives a different UUID from the one known at its PCI address is a different GPU in
// that slot: it keeps its own id and gets none of the old GPU's sensor set or memory total.
TEST(LinuxNVMLGPUProbeTest, ADifferentGpuAtAKnownAddressAfterARestartGetsNothingOfTheOldOnes)
{
    const auto envGuard = TestSupport::checkMockGpuLibrariesPreloaded();
    if (!envGuard.mocksPreloaded())
    {
        GTEST_SKIP() << "Mock NVML library not preloaded; run via CTest or set LD_LIBRARY_PATH=" TASKSMACK_TEST_GPU_MOCK_DIR;
    }
    const NvmlMockControls controls;
    ASSERT_TRUE(controls.controlsDeviceSet());
    ASSERT_TRUE(controls.countsQueriesPerDevice());
    const TestSupport::ScopedTempDir pciRoot("tasksmack_nvml_restart_replaced");
    const TestSupport::ScopedTempDir procRoot("tasksmack_nvml_restart_replaced_proc");
    makePciDevice(pciRoot.path, "0000:01:00.0", "0x10de", "nvidia");
    makePciDevice(pciRoot.path, "0000:41:00.0", "0x10de", "nvidia");

    NVMLGPUProbe probe(pciRoot.path.string(), procRoot.path.string());
    ASSERT_TRUE(probe.isAvailable());
    const auto before = probe.enumerateGPUs();
    ASSERT_EQ(before.size(), 2U);
    ASSERT_EQ(before[0].id, "mock-nvml-uuid-0");
    ASSERT_EQ(probe.readGPUCounters().size(), 2U); // device 0's memory total is known

    // Device 0's slot now holds another GPU, asleep, whose UUID the driver's procfs reports.
    setRuntimeStatus(pciRoot.path, "0000:01:00.0", "suspended");
    makeProcGpuInformation(procRoot.path, "0000:01:00.0", "Replacement GPU", "GPU-replacement-uuid");
    controls.setLostDevice(1);
    [[maybe_unused]] const auto lost = probe.readGPUCounters(); // device 1 reports itself lost
    controls.setLostDevice(NvmlMockControls::NO_FAILING_HANDLE);
    const unsigned int device0Before = controls.queriesForDevice(0);
    EXPECT_TRUE(probe.rescanGPUs(GPURescan::Full)); // re-initialises NVML
    const auto gpus = probe.enumerateGPUs();
    const auto counters = probe.readGPUCounters();
    EXPECT_EQ(controls.queriesForDevice(0), device0Before); // asleep: not addressed

    ASSERT_EQ(gpus.size(), 2U);
    EXPECT_EQ(gpus[0].id, "GPU-replacement-uuid");
    EXPECT_EQ(gpus[0].name, "Replacement GPU");
    EXPECT_FALSE(gpus[0].sensorCapabilities.has_value()); // the old GPU's sensor set isn't its
    EXPECT_EQ(gpus[1].id, "nvidia-1");                    // the GPU in the other slot is unchanged
    EXPECT_TRUE(gpus[1].sensorCapabilities.has_value());
    ASSERT_EQ(counters.size(), 2U);
    EXPECT_EQ(counters[0].gpuId, "GPU-replacement-uuid");
    EXPECT_TRUE(counters[0].suspended);
    EXPECT_EQ(counters[0].memoryTotalBytes, 0U); // nor is its memory total
}

// #1270 review: a GPU awake at a restart whose UUID NVML can't report this time keeps the UUID known
// for its PCI address -- the one NVML gave earlier, or the driver's procfs gave while it was deferred
// -- with its sensor set, rather than an index-based "nvidia-N" id that would break its history.
TEST(LinuxNVMLGPUProbeTest, AnAwakeGpuWithoutAUuidAtARestartKeepsItsRememberedUuid)
{
    const auto envGuard = TestSupport::checkMockGpuLibrariesPreloaded();
    if (!envGuard.mocksPreloaded())
    {
        GTEST_SKIP() << "Mock NVML library not preloaded; run via CTest or set LD_LIBRARY_PATH=" TASKSMACK_TEST_GPU_MOCK_DIR;
    }
    const NvmlMockControls controls;
    ASSERT_TRUE(controls.available());
    ASSERT_TRUE(controls.controlsDeviceSet());
    const TestSupport::ScopedTempDir pciRoot("tasksmack_nvml_restart_no_uuid");
    const TestSupport::ScopedTempDir procRoot("tasksmack_nvml_restart_no_uuid_proc");
    makePciDevice(pciRoot.path, "0000:01:00.0", "0x10de", "nvidia");
    makePciDevice(pciRoot.path, "0000:41:00.0", "0x10de", "nvidia", "suspended");
    makeProcGpuInformation(procRoot.path, "0000:41:00.0", "Mock NVIDIA GPU 1 (procfs)", "GPU-proc-uuid-1");

    NVMLGPUProbe probe(pciRoot.path.string(), procRoot.path.string());
    ASSERT_TRUE(probe.isAvailable());
    ASSERT_EQ(probe.enumerateGPUs().size(), 2U);
    setRuntimeStatus(pciRoot.path, "0000:41:00.0", "active");
    EXPECT_TRUE(probe.rescanGPUs(GPURescan::Quick));
    const auto before = probe.enumerateGPUs(); // device 1 looked up; NVML has no UUID for it
    ASSERT_EQ(before.size(), 2U);
    ASSERT_EQ(before[0].id, "mock-nvml-uuid-0");
    ASSERT_EQ(before[1].id, "GPU-proc-uuid-1");
    ASSERT_TRUE(before[1].sensorCapabilities.has_value());

    // Restart with both awake (so enumerated by index), NVML's UUID query now failing for device 0 too.
    controls.configure(NvmlMockControls::NO_FAILING_HANDLE, 0);
    controls.setLostDevice(0);
    [[maybe_unused]] const auto lost = probe.readGPUCounters();
    controls.setLostDevice(NvmlMockControls::NO_FAILING_HANDLE);
    EXPECT_TRUE(probe.rescanGPUs(GPURescan::Full));
    EXPECT_GT(controls.uuidCalls(), 0U); // the rebuilt devices were asked, and failed

    const auto gpus = probe.enumerateGPUs();
    ASSERT_EQ(gpus.size(), 2U);
    EXPECT_EQ(gpus[0].id, "mock-nvml-uuid-0");
    EXPECT_EQ(gpus[1].id, "GPU-proc-uuid-1");
    ASSERT_TRUE(gpus[1].sensorCapabilities.has_value());
    EXPECT_FALSE(gpus[1].sensorCapabilities.value_or(GPUCapabilities{}).hasFanSpeed);
    const auto counters = probe.readGPUCounters();
    ASSERT_EQ(counters.size(), 2U);
    EXPECT_EQ(counters[0].gpuId, "mock-nvml-uuid-0");
    EXPECT_EQ(counters[1].gpuId, "GPU-proc-uuid-1");
    EXPECT_DOUBLE_EQ(counters[1].utilizationPercent, 25.0);
}

// #1270 review: a deferred GPU's lookup that fails once it is awake (here NVML_ERROR_UNKNOWN, not a
// lost GPU, so no restart follows) isn't retried every sample, but is at the next full rescan, which
// asks for the re-enumeration that looks it up -- so it recovers once NVML does.
TEST(LinuxNVMLGPUProbeTest, AFailedDeferredLookupIsRetriedAtTheNextFullRescan)
{
    const auto envGuard = TestSupport::checkMockGpuLibrariesPreloaded();
    if (!envGuard.mocksPreloaded())
    {
        GTEST_SKIP() << "Mock NVML library not preloaded; run via CTest or set LD_LIBRARY_PATH=" TASKSMACK_TEST_GPU_MOCK_DIR;
    }
    const NvmlMockControls controls;
    ASSERT_TRUE(controls.available());
    ASSERT_TRUE(controls.controlsDeviceSet());
    const TestSupport::ScopedTempDir pciRoot("tasksmack_nvml_deferred_retry");
    const TestSupport::ScopedTempDir procRoot("tasksmack_nvml_deferred_retry_proc");
    makePciDevice(pciRoot.path, "0000:01:00.0", "0x10de", "nvidia");
    makePciDevice(pciRoot.path, "0000:41:00.0", "0x10de", "nvidia", "suspended");
    makeProcGpuInformation(procRoot.path, "0000:41:00.0", "Mock NVIDIA GPU 1 (procfs)", "GPU-proc-uuid-1");

    NVMLGPUProbe probe(pciRoot.path.string(), procRoot.path.string());
    ASSERT_TRUE(probe.isAvailable());
    ASSERT_EQ(probe.enumerateGPUs().size(), 2U);
    const unsigned int initsBefore = controls.initCalls();

    // Awake, but NVML won't return its handle.
    controls.configure(1, -1);
    setRuntimeStatus(pciRoot.path, "0000:41:00.0", "active");
    EXPECT_TRUE(probe.rescanGPUs(GPURescan::Quick));
    const auto failed = probe.enumerateGPUs();
    ASSERT_EQ(failed.size(), 2U);
    EXPECT_FALSE(failed[1].sensorCapabilities.has_value());
    EXPECT_FALSE(probe.rescanGPUs(GPURescan::Quick)); // not retried every sample
    const auto unread = probe.readGPUCounters();
    ASSERT_EQ(unread.size(), 2U);
    EXPECT_FALSE(unread[1].utilizationAvailable);

    // NVML recovers: still not retried until the full rescan, which asks for the lookup again
    // without re-initialising NVML.
    controls.configure(NvmlMockControls::NO_FAILING_HANDLE, -1);
    EXPECT_FALSE(probe.rescanGPUs(GPURescan::Quick));
    EXPECT_TRUE(probe.rescanGPUs(GPURescan::Full));
    EXPECT_EQ(controls.initCalls(), initsBefore);
    const auto gpus = probe.enumerateGPUs();
    ASSERT_EQ(gpus.size(), 2U);
    EXPECT_EQ(gpus[1].id, "GPU-proc-uuid-1");
    EXPECT_EQ(gpus[1].deviceIndex, 1U);
    EXPECT_TRUE(gpus[1].sensorCapabilities.has_value());
    EXPECT_FALSE(probe.rescanGPUs(GPURescan::Full)); // nothing left to find
    const auto counters = probe.readGPUCounters();
    ASSERT_EQ(counters.size(), 2U);
    EXPECT_TRUE(counters[1].utilizationAvailable);
    EXPECT_DOUBLE_EQ(counters[1].utilizationPercent, 25.0);
}

// #1270 review: an awake GPU whose PCI-address lookup fails transiently at the start, while another
// GPU is asleep, is kept as a failed deferred lookup rather than dropped. Nothing else would ever look
// for it -- the start succeeded, so index enumeration is skipped, and with no PCI change or lost GPU no
// restart follows -- so the next full rescan retries it, and it then appears with its readings.
TEST(LinuxNVMLGPUProbeTest, AnAwakeGpuWhoseLookupFailsAtTheStartIsRetriedAtTheNextFullRescan)
{
    const auto envGuard = TestSupport::checkMockGpuLibrariesPreloaded();
    if (!envGuard.mocksPreloaded())
    {
        GTEST_SKIP() << "Mock NVML library not preloaded; run via CTest or set LD_LIBRARY_PATH=" TASKSMACK_TEST_GPU_MOCK_DIR;
    }
    const NvmlMockControls controls;
    ASSERT_TRUE(controls.available());
    ASSERT_TRUE(controls.controlsDeviceSet());
    const TestSupport::ScopedTempDir pciRoot("tasksmack_nvml_start_lookup_retry");
    const TestSupport::ScopedTempDir procRoot("tasksmack_nvml_start_lookup_retry_proc");
    makePciDevice(pciRoot.path, "0000:01:00.0", "0x10de", "nvidia");
    makePciDevice(pciRoot.path, "0000:41:00.0", "0x10de", "nvidia", "suspended");
    makeProcGpuInformation(procRoot.path, "0000:01:00.0", "Mock NVIDIA GPU 0", "mock-nvml-uuid-0");
    makeProcGpuInformation(procRoot.path, "0000:41:00.0", "Mock NVIDIA GPU 1 (procfs)", "GPU-proc-uuid-1");

    // NVML won't return the awake GPU's handle at the start.
    controls.configure(0, -1);
    NVMLGPUProbe probe(pciRoot.path.string(), procRoot.path.string());
    ASSERT_TRUE(probe.isAvailable());
    const auto atStart = probe.enumerateGPUs();
    ASSERT_EQ(atStart.size(), 2U); // kept, not dropped
    EXPECT_EQ(atStart[0].id, "mock-nvml-uuid-0");
    EXPECT_FALSE(atStart[0].sensorCapabilities.has_value());
    const auto unread = probe.readGPUCounters();
    ASSERT_EQ(unread.size(), 2U);
    EXPECT_FALSE(unread[0].suspended);
    EXPECT_FALSE(unread[0].utilizationAvailable);
    EXPECT_FALSE(probe.rescanGPUs(GPURescan::Quick)); // not retried every sample

    // NVML recovers: the full rescan retries the lookup without re-initialising NVML.
    controls.configure(NvmlMockControls::NO_FAILING_HANDLE, -1);
    const unsigned int initsBefore = controls.initCalls();
    EXPECT_FALSE(probe.rescanGPUs(GPURescan::Quick));
    EXPECT_TRUE(probe.rescanGPUs(GPURescan::Full));
    EXPECT_EQ(controls.initCalls(), initsBefore);
    const auto gpus = probe.enumerateGPUs();
    ASSERT_EQ(gpus.size(), 2U);
    EXPECT_EQ(gpus[0].id, "mock-nvml-uuid-0");
    EXPECT_EQ(gpus[0].name, "Mock NVIDIA GPU 0");
    EXPECT_EQ(gpus[0].deviceIndex, 0U);
    EXPECT_TRUE(gpus[0].sensorCapabilities.has_value());
    EXPECT_EQ(gpus[1].id, "GPU-proc-uuid-1");        // still asleep, still deferred
    EXPECT_FALSE(probe.rescanGPUs(GPURescan::Full)); // nothing left to find
    const auto counters = probe.readGPUCounters();
    ASSERT_EQ(counters.size(), 2U);
    EXPECT_EQ(counters[0].gpuId, "mock-nvml-uuid-0");
    EXPECT_TRUE(counters[0].utilizationAvailable);
    EXPECT_DOUBLE_EQ(counters[0].utilizationPercent, 75.0);
    EXPECT_TRUE(counters[1].suspended);
}

// #1353: an awake GPU looked up by PCI address alongside a sleeping one keeps the sysfs identity it was
// found by when its optional PCI-info query fails. Without it the sleep check never fired for that GPU,
// so once it suspended, sampling kept addressing it through NVML -- what #1270 prevents.
TEST(LinuxNVMLGPUProbeTest, AnAwakeGpuWhosePciInfoQueryFailsIsNotAddressedOnceItSuspends)
{
    const auto envGuard = TestSupport::checkMockGpuLibrariesPreloaded();
    if (!envGuard.mocksPreloaded())
    {
        GTEST_SKIP() << "Mock NVML library not preloaded; run via CTest or set LD_LIBRARY_PATH=" TASKSMACK_TEST_GPU_MOCK_DIR;
    }
    const NvmlMockControls controls;
    ASSERT_TRUE(controls.countsQueriesPerDevice());
    ASSERT_TRUE(controls.controlsPciInfo());
    const TestSupport::ScopedTempDir pciRoot("tasksmack_nvml_pciinfo_fail");
    const TestSupport::ScopedTempDir procRoot("tasksmack_nvml_pciinfo_fail_proc");
    makePciDevice(pciRoot.path, "0000:01:00.0", "0x10de", "nvidia");
    makePciDevice(pciRoot.path, "0000:41:00.0", "0x10de", "nvidia", "suspended");
    std::ofstream(pciRoot.path / "0000:01:00.0" / "device") << "0x2684\n";
    makeProcGpuInformation(procRoot.path, "0000:41:00.0", "Mock NVIDIA GPU 1 (procfs)", "GPU-proc-uuid-1");

    // The awake GPU (mock device 0, at 0000:01:00.0) answers everything but its PCI-info query.
    controls.setFailingPciInfoDevice(0);
    NVMLGPUProbe probe(pciRoot.path.string(), procRoot.path.string());
    ASSERT_TRUE(probe.isAvailable());
    const auto gpus = probe.enumerateGPUs();
    ASSERT_EQ(gpus.size(), 2U);
    EXPECT_EQ(gpus[0].id, "mock-nvml-uuid-0");
    EXPECT_EQ(gpus[0].pciLocation, (PciLocation{.bus = 0x01, .device = 0, .function = 0, .domain = 0})); // from the address it was found by
    EXPECT_EQ(gpus[0].pciDeviceId, 0x2684'10DEU);                                                        // from sysfs
    const auto awake = probe.readGPUCounters();
    ASSERT_EQ(awake.size(), 2U);
    EXPECT_FALSE(awake[0].suspended);
    EXPECT_TRUE(awake[0].utilizationAvailable);

    // It runtime-suspends: adapter sampling, per-process sampling and rescans leave it alone.
    setRuntimeStatus(pciRoot.path, "0000:01:00.0", "suspended");
    const unsigned int device0Before = controls.queriesForDevice(0);
    const auto asleep = probe.readGPUCounters();
    const auto processes = probe.readProcessGPUCounters();
    EXPECT_FALSE(probe.rescanGPUs(GPURescan::Quick));
    const auto enumerated = probe.enumerateGPUs();
    EXPECT_EQ(controls.queriesForDevice(0), device0Before);
    ASSERT_EQ(asleep.size(), 2U);
    EXPECT_TRUE(asleep[0].suspended);
    EXPECT_TRUE(asleep[1].suspended);
    EXPECT_TRUE(processes.empty());
    EXPECT_EQ(enumerated.size(), 2U);
}

// #3221: with nvmlDeviceGetIndex failing, a GPU found by its PCI address keeps the position it was
// found at, and a deferred GPU looked up once awake keeps the index it was deferred with; one whose
// PCI-info query fails then keeps the PCI identity it had while asleep, so its sleep check still works.
TEST(LinuxNVMLGPUProbeTest, AGpuDeferredAtLoadKeepsItsIndexAndPciIdentityWhenNvmlCantSayThem)
{
    const auto envGuard = TestSupport::checkMockGpuLibrariesPreloaded();
    if (!envGuard.mocksPreloaded())
    {
        GTEST_SKIP() << "Mock NVML library not preloaded; run via CTest or set LD_LIBRARY_PATH=" TASKSMACK_TEST_GPU_MOCK_DIR;
    }
    const NvmlMockControls controls;
    ASSERT_TRUE(controls.controlsCountAndIndex());
    ASSERT_TRUE(controls.controlsPciInfo());
    const TestSupport::ScopedTempDir pciRoot("tasksmack_nvml_deferred_noindex");
    const TestSupport::ScopedTempDir procRoot("tasksmack_nvml_deferred_noindex_proc");
    makePciDevice(pciRoot.path, "0000:01:00.0", "0x10de", "nvidia");
    makePciDevice(pciRoot.path, "0000:41:00.0", "0x10de", "nvidia", "suspended");
    std::ofstream(pciRoot.path / "0000:41:00.0" / "device") << "0x2684\n";
    makeProcGpuInformation(procRoot.path, "0000:41:00.0", "Mock NVIDIA GPU 1 (procfs)", "GPU-proc-uuid-1");

    controls.failGetIndex(true);
    controls.setFailingPciInfoDevice(1);
    NVMLGPUProbe probe(pciRoot.path.string(), procRoot.path.string());
    ASSERT_TRUE(probe.isAvailable());
    const auto asleep = probe.enumerateGPUs();
    ASSERT_EQ(asleep.size(), 2U);
    EXPECT_EQ(asleep[0].id, "mock-nvml-uuid-0");
    EXPECT_EQ(asleep[0].deviceIndex, 0U); // its position among the addresses
    EXPECT_EQ(asleep[1].deviceIndex, 1U);

    setRuntimeStatus(pciRoot.path, "0000:41:00.0", "active");
    EXPECT_TRUE(probe.rescanGPUs(GPURescan::Quick));
    const auto awake = probe.enumerateGPUs();
    ASSERT_EQ(awake.size(), 2U);
    EXPECT_EQ(awake[1].id, "GPU-proc-uuid-1");
    EXPECT_EQ(awake[1].name, "Mock NVIDIA GPU 1");
    EXPECT_EQ(awake[1].deviceIndex, 1U);                                                                  // the deferred index
    EXPECT_EQ(awake[1].pciLocation, (PciLocation{.bus = 0x41, .device = 0, .function = 0, .domain = 0})); // known while asleep
    EXPECT_EQ(awake[1].pciDeviceId, 0x2684'10DEU);

    // Asleep again, it is left alone: the kept sysfs identity is what the sleep check reads.
    setRuntimeStatus(pciRoot.path, "0000:41:00.0", "suspended");
    const auto counters = probe.readGPUCounters();
    ASSERT_EQ(counters.size(), 2U);
    EXPECT_FALSE(counters[0].suspended);
    EXPECT_TRUE(counters[1].suspended);
}

// #1270 review: a replacement GPU asleep through a restart, with no UUID in procfs, can only take the
// identity known at its PCI address. Once it wakes and NVML names a different GPU, it gets nothing of
// the old one's: its own sensor set is found (here it has the power reading the old GPU lacked).
TEST(LinuxNVMLGPUProbeTest, AReplacementGpuWhoseUuidIsLearntOnWakeFindsItsOwnSensors)
{
    const auto envGuard = TestSupport::checkMockGpuLibrariesPreloaded();
    if (!envGuard.mocksPreloaded())
    {
        GTEST_SKIP() << "Mock NVML library not preloaded; run via CTest or set LD_LIBRARY_PATH=" TASKSMACK_TEST_GPU_MOCK_DIR;
    }
    const NvmlMockControls controls;
    ASSERT_TRUE(controls.controlsDeviceSet());
    ASSERT_TRUE(controls.controlsPreviousOccupant());
    const TestSupport::ScopedTempDir pciRoot("tasksmack_nvml_replaced_on_wake");
    const TestSupport::ScopedTempDir procRoot("tasksmack_nvml_replaced_on_wake_proc");
    makePciDevice(pciRoot.path, "0000:01:00.0", "0x10de", "nvidia");
    makePciDevice(pciRoot.path, "0000:41:00.0", "0x10de", "nvidia");

    // The GPU first in slot 0000:01:00.0 has another UUID and no power reading.
    controls.setPreviousOccupant(true);
    NVMLGPUProbe probe(pciRoot.path.string(), procRoot.path.string());
    ASSERT_TRUE(probe.isAvailable());
    const auto before = probe.enumerateGPUs();
    ASSERT_EQ(before.size(), 2U);
    ASSERT_EQ(before[0].id, "mock-nvml-previous-uuid");
    ASSERT_TRUE(before[0].sensorCapabilities.has_value());
    ASSERT_FALSE(before[0].sensorCapabilities.value_or(GPUCapabilities{}).hasPowerMetrics);
    ASSERT_EQ(probe.readGPUCounters().size(), 2U);

    // Replaced by a GPU that is asleep through a restart, with no procfs UUID: it can only take the
    // identity known at its address.
    controls.setPreviousOccupant(false);
    setRuntimeStatus(pciRoot.path, "0000:01:00.0", "suspended");
    controls.setLostDevice(1);
    [[maybe_unused]] const auto lost = probe.readGPUCounters(); // device 1 reports itself lost
    controls.setLostDevice(NvmlMockControls::NO_FAILING_HANDLE);
    EXPECT_TRUE(probe.rescanGPUs(GPURescan::Full)); // re-initialises NVML
    const auto asleep = probe.enumerateGPUs();
    ASSERT_EQ(asleep.size(), 2U);
    EXPECT_EQ(asleep[0].id, "mock-nvml-previous-uuid");

    // Awake: NVML names the replacement, whose own sensor set is found.
    setRuntimeStatus(pciRoot.path, "0000:01:00.0", "active");
    EXPECT_TRUE(probe.rescanGPUs(GPURescan::Quick));
    const auto gpus = probe.enumerateGPUs();
    ASSERT_EQ(gpus.size(), 2U);
    EXPECT_EQ(gpus[0].id, "mock-nvml-uuid-0");
    EXPECT_EQ(gpus[0].name, "Mock NVIDIA GPU 0");
    ASSERT_TRUE(gpus[0].sensorCapabilities.has_value());
    const auto sensors = gpus[0].sensorCapabilities.value_or(GPUCapabilities{});
    EXPECT_TRUE(sensors.hasPowerMetrics);
    EXPECT_TRUE(sensors.hasFanSpeed);
    EXPECT_FALSE(probe.rescanGPUs(GPURescan::Quick)); // nothing left to find
    const auto counters = probe.readGPUCounters();
    ASSERT_EQ(counters.size(), 2U);
    EXPECT_EQ(counters[0].gpuId, "mock-nvml-uuid-0");
    EXPECT_TRUE(counters[0].powerAvailable);
    EXPECT_DOUBLE_EQ(counters[0].powerDrawWatts, 125.0);
    EXPECT_EQ(counters[0].memoryTotalBytes, 8ULL * 1024ULL * 1024ULL * 1024ULL);
}

// #1270 review: whether a device rebuilt by a restart takes the id remembered for its PCI address.
TEST(NVMLGPUProbeMathTest, ARestartKeepsTheRememberedIdOnlyWhenNoUuidIsReported)
{
    // A UUID reported now stands, whatever was remembered.
    EXPECT_FALSE(NVMLGPUProbeMath::keepsRememberedId(true, true, true));
    EXPECT_FALSE(NVMLGPUProbeMath::keepsRememberedId(true, false, true));
    EXPECT_FALSE(NVMLGPUProbeMath::keepsRememberedId(true, false, false));
    // None reported: a remembered UUID is reused, awake (a failed UUID query) or deferred.
    EXPECT_TRUE(NVMLGPUProbeMath::keepsRememberedId(false, true, true));
    EXPECT_TRUE(NVMLGPUProbeMath::keepsRememberedId(false, false, true));
    // Neither has a UUID: a deferred device keeps its remembered fallback id; an awake one has NVML's.
    EXPECT_TRUE(NVMLGPUProbeMath::keepsRememberedId(false, false, false));
    EXPECT_FALSE(NVMLGPUProbeMath::keepsRememberedId(false, true, false));
}

TEST(NVMLGPUProbeMathTest, ParsesSysfsAndNvmlPciAddresses)
{
    const auto sysfs = NVMLGPUProbeMath::parsePciAddress("0000:41:1f.3");
    ASSERT_TRUE(sysfs.has_value());
    EXPECT_EQ(sysfs.value_or(NVMLGPUProbeMath::PciAddressFields{}).bus, 0x41U);
    EXPECT_EQ(sysfs.value_or(NVMLGPUProbeMath::PciAddressFields{}).device, 0x1fU);
    EXPECT_EQ(sysfs.value_or(NVMLGPUProbeMath::PciAddressFields{}).function, 3U);
    const auto nvml = NVMLGPUProbeMath::parsePciAddress("00010000:C1:00.0");
    ASSERT_TRUE(nvml.has_value());
    EXPECT_EQ(nvml.value_or(NVMLGPUProbeMath::PciAddressFields{}).domain, 0x10000U);
    EXPECT_EQ(nvml.value_or(NVMLGPUProbeMath::PciAddressFields{}).bus, 0xc1U);

    for (const char* bad : {"", "0000", "0000:01", "0000:01:00", "0000:01.00:0", "0000:zz:00.0", "0000:01:00.", ":01:00.0"})
    {
        EXPECT_FALSE(NVMLGPUProbeMath::parsePciAddress(bad).has_value()) << bad;
    }
}

TEST(NVMLGPUProbeMathTest, ParsesTheDriversGpuInformation)
{
    const auto info = NVMLGPUProbeMath::parseNvidiaProcGpuInformation("Model: \t\t NVIDIA GeForce RTX 4090 Laptop GPU\n"
                                                                      "IRQ:   \t\t 142\n"
                                                                      "GPU UUID: \t GPU-3f1c2a6e-0d4b-11ee-be56-0242ac120002\n"
                                                                      "Video BIOS: \t 95.03.1d.00.80\n");
    EXPECT_EQ(info.model, "NVIDIA GeForce RTX 4090 Laptop GPU");
    EXPECT_EQ(info.uuid, "GPU-3f1c2a6e-0d4b-11ee-be56-0242ac120002");

    // A UUID the driver hasn't cached yet is printed with placeholders: no UUID.
    // (Built up, since "??-" in a literal is a trigraph.)
    const std::string placeholder = "GPU-" + std::string(8, '?') + "-" + std::string(4, '?') + "-" + std::string(12, '?');
    const auto unknown = NVMLGPUProbeMath::parseNvidiaProcGpuInformation("Model: \t\t NVIDIA T500\r\nGPU UUID: \t " + placeholder + "\r\n");
    EXPECT_EQ(unknown.model, "NVIDIA T500");
    EXPECT_TRUE(unknown.uuid.empty());

    const auto empty = NVMLGPUProbeMath::parseNvidiaProcGpuInformation("");
    EXPECT_TRUE(empty.model.empty());
    EXPECT_TRUE(empty.uuid.empty());
}

TEST(PciDisplayDevicesTest, AddressesBoundToADriver)
{
    const std::vector<std::string> devices{"0000:01:00.0=nvidia", "0000:41:00.0=", "0000:42:00.0=nvidia", "0000:43:00.0=nouveau"};
    EXPECT_EQ(PciDisplayDevices::addressesBoundTo(devices, PciDisplayDevices::DRIVER_NVIDIA),
              (std::vector<std::string>{"0000:01:00.0", "0000:42:00.0"}));
    EXPECT_TRUE(PciDisplayDevices::addressesBoundTo({}, PciDisplayDevices::DRIVER_NVIDIA).empty());
}

// #1295 review: a GPU asleep through an NVML restart -- here one triggered by another NVIDIA GPU
// appearing on the bus (the mock NVML still lists two) -- keeps the sensor set found while it was
// awake, and its memory total. It isn't woken to find them again, so forgetting them would republish
// the probe-wide capabilities for it until it woke.
TEST(LinuxNVMLGPUProbeTest, AGpuAsleepThroughARestartKeepsItsSensors)
{
    const auto envGuard = TestSupport::checkMockGpuLibrariesPreloaded();
    if (!envGuard.mocksPreloaded())
    {
        GTEST_SKIP() << "Mock NVML library not preloaded; run via CTest or set LD_LIBRARY_PATH=" TASKSMACK_TEST_GPU_MOCK_DIR;
    }
    const NvmlMockControls controls;
    ASSERT_TRUE(controls.controlsDeviceSet());
    const TestSupport::ScopedTempDir pciRoot("tasksmack_nvml_restart_asleep");
    makePciDevice(pciRoot.path, "0000:01:00.0", "0x10de", "nvidia");
    makePciDevice(pciRoot.path, "0000:41:00.0", "0x10de", "nvidia");

    NVMLGPUProbe probe(pciRoot.path.string());
    ASSERT_TRUE(probe.isAvailable());
    ASSERT_EQ(probe.enumerateGPUs().size(), 2U);   // both sensor sets found while awake
    ASSERT_EQ(probe.readGPUCounters().size(), 2U); // and both memory totals

    setRuntimeStatus(pciRoot.path, "0000:41:00.0", "suspended");
    const unsigned int initsBefore = controls.initCalls();
    makePciDevice(pciRoot.path, "0000:42:00.0", "0x10de", "nvidia");
    EXPECT_TRUE(probe.rescanGPUs(GPURescan::Full));
    EXPECT_EQ(controls.initCalls(), initsBefore + 1);

    const auto gpus = probe.enumerateGPUs();
    ASSERT_EQ(gpus.size(), 2U);
    EXPECT_EQ(gpus[1].id, "nvidia-1");
    ASSERT_TRUE(gpus[1].sensorCapabilities.has_value());
    const auto sensors = gpus[1].sensorCapabilities.value_or(GPUCapabilities{});
    EXPECT_TRUE(sensors.hasTemperature);
    EXPECT_TRUE(sensors.hasClockSpeeds);
    EXPECT_FALSE(sensors.hasPowerMetrics);
    EXPECT_FALSE(sensors.hasFanSpeed);
    const auto counters = probe.readGPUCounters();
    ASSERT_EQ(counters.size(), 2U);
    EXPECT_TRUE(counters[1].suspended);
    EXPECT_EQ(counters[1].memoryTotalBytes, 16ULL * 1024ULL * 1024ULL * 1024ULL);
    EXPECT_FALSE(probe.rescanGPUs(GPURescan::Quick)); // nothing left to find
}

// #1395: NVML that starts but can't count its devices is not available, and an unavailable probe
// reads nothing.
TEST(LinuxNVMLGPUProbeTest, NvmlThatCantCountItsDevicesIsUnavailable)
{
    const auto envGuard = TestSupport::checkMockGpuLibrariesPreloaded();
    if (!envGuard.mocksPreloaded())
    {
        GTEST_SKIP() << "Mock NVML library not preloaded; run via CTest or set LD_LIBRARY_PATH=" TASKSMACK_TEST_GPU_MOCK_DIR;
    }
    const NvmlMockControls controls;
    ASSERT_TRUE(controls.controlsCountAndIndex());
    const TestSupport::ScopedTempDir pciRoot("tasksmack_nvml_no_count");
    makePciDevice(pciRoot.path, "0000:01:00.0", "0x10de", "nvidia");

    controls.failDeviceCount(true);
    NVMLGPUProbe probe(pciRoot.path.string());
    EXPECT_FALSE(probe.isAvailable());
    EXPECT_TRUE(probe.enumerateGPUs().empty());
    EXPECT_TRUE(probe.readGPUCounters().empty());
    EXPECT_TRUE(probe.readProcessGPUCounters().empty());
}

// #1395: a GPU whose index NVML won't give is still enumerated, in its place.
TEST(LinuxNVMLGPUProbeTest, AGpuWhoseIndexCantBeReadKeepsItsPlace)
{
    const auto envGuard = TestSupport::checkMockGpuLibrariesPreloaded();
    if (!envGuard.mocksPreloaded())
    {
        GTEST_SKIP() << "Mock NVML library not preloaded; run via CTest or set LD_LIBRARY_PATH=" TASKSMACK_TEST_GPU_MOCK_DIR;
    }
    const NvmlMockControls controls;
    ASSERT_TRUE(controls.controlsCountAndIndex());
    const TestSupport::ScopedTempDir pciRoot("tasksmack_nvml_no_index");
    makePciDevice(pciRoot.path, "0000:01:00.0", "0x10de", "nvidia");
    makePciDevice(pciRoot.path, "0000:41:00.0", "0x10de", "nvidia");

    controls.failGetIndex(true);
    NVMLGPUProbe probe(pciRoot.path.string());
    ASSERT_TRUE(probe.isAvailable());
    const auto gpus = probe.enumerateGPUs();
    ASSERT_EQ(gpus.size(), 2U);
    EXPECT_EQ(gpus[0].name, "Mock NVIDIA GPU 0");
    EXPECT_EQ(gpus[1].name, "Mock NVIDIA GPU 1");
    EXPECT_EQ(probe.readGPUCounters().size(), 2U);
}

// #1295 review: a restart that fails while the NVIDIA GPUs are still there reports no change, so
// GPUModel keeps the known GPU list (instead of publishing an empty one) and the next full rescan
// retries. The restart that works then reports the change.
TEST(LinuxNVMLGPUProbeTest, AFailedRestartWithTheGpusStillPresentReportsNoChange)
{
    const auto envGuard = TestSupport::checkMockGpuLibrariesPreloaded();
    if (!envGuard.mocksPreloaded())
    {
        GTEST_SKIP() << "Mock NVML library not preloaded; run via CTest or set LD_LIBRARY_PATH=" TASKSMACK_TEST_GPU_MOCK_DIR;
    }
    const NvmlMockControls controls;
    ASSERT_TRUE(controls.controlsInit());
    ASSERT_TRUE(controls.controlsDeviceSet());
    const TestSupport::ScopedTempDir pciRoot("tasksmack_nvml_failed_restart");
    makePciDevice(pciRoot.path, "0000:01:00.0", "0x10de", "nvidia");
    makePciDevice(pciRoot.path, "0000:41:00.0", "0x10de", "nvidia");

    NVMLGPUProbe probe(pciRoot.path.string());
    ASSERT_TRUE(probe.isAvailable());
    ASSERT_EQ(probe.enumerateGPUs().size(), 2U);

    controls.setLostDevice(1);
    [[maybe_unused]] const auto lost = probe.readGPUCounters(); // reports the GPU lost
    controls.failInits(1);
    EXPECT_FALSE(probe.rescanGPUs(GPURescan::Full)); // restart failed, GPUs still bound: keep the list
    EXPECT_FALSE(probe.isAvailable());

    controls.setLostDevice(NvmlMockControls::NO_FAILING_HANDLE);
    EXPECT_TRUE(probe.rescanGPUs(GPURescan::Full)); // retried and started: publish
    EXPECT_TRUE(probe.isAvailable());
    EXPECT_EQ(probe.enumerateGPUs().size(), 2U);
}

// #1295 review: NVML failing to start while an nvidia-bound GPU is present (TaskSmack started during
// a driver reload) is retried at each full rescan -- not every sample -- until it starts; the rescan
// that brings it up reports a change, so the GPUs are enumerated.
TEST(LinuxNVMLGPUProbeTest, NvmlNotStartingWithAnNvidiaGpuPresentIsRetriedAtFullRescans)
{
    const auto envGuard = TestSupport::checkMockGpuLibrariesPreloaded();
    if (!envGuard.mocksPreloaded())
    {
        GTEST_SKIP() << "Mock NVML library not preloaded; run via CTest or set LD_LIBRARY_PATH=" TASKSMACK_TEST_GPU_MOCK_DIR;
    }
    const NvmlMockControls controls;
    ASSERT_TRUE(controls.controlsInit());
    const TestSupport::ScopedTempDir pciRoot("tasksmack_nvml_start_retry");
    makePciDevice(pciRoot.path, "0000:01:00.0", "0x10de", "nvidia");
    makePciDevice(pciRoot.path, "0000:41:00.0", "0x10de", "nvidia");
    controls.failInits(2);
    const unsigned int initsBefore = controls.initCalls();

    NVMLGPUProbe probe(pciRoot.path.string());
    EXPECT_FALSE(probe.isAvailable());
    EXPECT_TRUE(probe.enumerateGPUs().empty());
    EXPECT_FALSE(probe.rescanGPUs(GPURescan::Quick)); // waits for the full rescan
    EXPECT_EQ(controls.initCalls(), initsBefore + 1);

    EXPECT_FALSE(probe.rescanGPUs(GPURescan::Full)); // still not ready: no change reported, nothing to publish
    EXPECT_EQ(controls.initCalls(), initsBefore + 2);
    EXPECT_FALSE(probe.isAvailable());

    EXPECT_TRUE(probe.rescanGPUs(GPURescan::Full));
    EXPECT_EQ(controls.initCalls(), initsBefore + 3);
    ASSERT_TRUE(probe.isAvailable());
    const auto gpus = probe.enumerateGPUs();
    ASSERT_EQ(gpus.size(), 2U);
    EXPECT_EQ(gpus[0].id, "mock-nvml-uuid-0");

    EXPECT_FALSE(probe.rescanGPUs(GPURescan::Full)); // started: no further retries
    EXPECT_EQ(controls.initCalls(), initsBefore + 3);
}

// #1295 review: with no GPU bound to the nvidia driver (none at all, or one on nouveau) NVML failing
// to start is not retried: it could never succeed, and a driver binding later changes the PCI list,
// which restarts NVML anyway.
TEST(LinuxNVMLGPUProbeTest, NvmlNotStartingWithoutAnNvidiaBoundGpuIsNotRetried)
{
    const auto envGuard = TestSupport::checkMockGpuLibrariesPreloaded();
    if (!envGuard.mocksPreloaded())
    {
        GTEST_SKIP() << "Mock NVML library not preloaded; run via CTest or set LD_LIBRARY_PATH=" TASKSMACK_TEST_GPU_MOCK_DIR;
    }
    const NvmlMockControls controls;
    ASSERT_TRUE(controls.controlsInit());
    const TestSupport::ScopedTempDir pciRoot("tasksmack_nvml_start_no_retry");
    makePciDevice(pciRoot.path, "0000:01:00.0", "0x10de", "nouveau");
    makePciDevice(pciRoot.path, "0000:00:02.0", "0x8086", "nvidia"); // not an NVIDIA device

    for (const auto& root : {pciRoot.path.string(), std::string(TestSupport::ISOLATED_PCI_ROOT)})
    {
        controls.failInits(1);
        const unsigned int initsBefore = controls.initCalls();
        NVMLGPUProbe probe(root);
        EXPECT_FALSE(probe.isAvailable()) << root;
        EXPECT_FALSE(probe.rescanGPUs(GPURescan::Full)) << root;
        EXPECT_FALSE(probe.rescanGPUs(GPURescan::Full)) << root;
        EXPECT_EQ(controls.initCalls(), initsBefore + 1) << root;
        EXPECT_FALSE(probe.isAvailable()) << root;
    }
}

} // namespace
} // namespace Platform

#endif
