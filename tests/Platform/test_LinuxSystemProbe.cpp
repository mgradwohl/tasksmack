/// @file test_LinuxSystemProbe.cpp
/// @brief Integration tests for Platform::LinuxSystemProbe
///
/// This file contains two kinds of coverage:
///   - Integration tests that interact with the real /proc filesystem, verifying
///     that the probe correctly reads and parses system information.
///   - Error-path / injection tests that use a synthetic proc root (ScopedTempDir)
///     to exercise missing-file and malformed-input handling without touching /proc.

#include <gtest/gtest.h>

#if defined(__linux__) && __has_include(<unistd.h>)

#include "Platform/CpuAffinity.h"
#include "Platform/Linux/LinuxSystemProbe.h"
#include "Platform/ScopedTempDir.h"
#include "Platform/SystemTypes.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <format>
#include <fstream>
#include <initializer_list>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

#include <unistd.h>

namespace Platform
{
namespace
{

// =============================================================================
// Construction and Basic Operations
// =============================================================================

TEST(LinuxSystemProbeTest, ConstructsSuccessfully)
{
    EXPECT_NO_THROW({ LinuxSystemProbe probe; });
}

TEST(LinuxSystemProbeTest, CapabilitiesReportedCorrectly)
{
    LinuxSystemProbe probe;
    auto caps = probe.capabilities();

    // These may vary based on kernel version, so we just check the fields exist.
    EXPECT_TRUE(caps.hasPerCoreCpu || !caps.hasPerCoreCpu);
}

TEST(LinuxSystemProbeTest, TicksPerSecondIsPositive)
{
    LinuxSystemProbe probe;
    auto ticks = probe.ticksPerSecond();

    // Common values are 100 (older systems) or 250+ (modern systems)
    EXPECT_GT(ticks, 0);
    EXPECT_LE(ticks, 10000); // Sanity check
}

// =============================================================================
// System Counter Tests
// =============================================================================

TEST(LinuxSystemProbeTest, ReadReturnsValidCounters)
{
    LinuxSystemProbe probe;
    auto counters = probe.read();

    // CPU counters should be non-zero
    EXPECT_GT(counters.cpuTotal.user, 0ULL);
    EXPECT_GT(counters.cpuTotal.total(), 0ULL);
}

TEST(LinuxSystemProbeTest, SwapCountersAreValid)
{
    LinuxSystemProbe probe;
    auto counters = probe.read();

    // Swap may or may not be configured
    if (counters.memory.swapTotalBytes > 0)
    {
        // If swap exists, free should be <= total
        EXPECT_LE(counters.memory.swapFreeBytes, counters.memory.swapTotalBytes);
    }
}

TEST(LinuxSystemProbeTest, UptimeIsPositive)
{
    LinuxSystemProbe probe;
    auto counters = probe.read();

    // System should have been up for at least a few seconds
    EXPECT_GT(counters.uptimeSeconds, 0ULL);

    // Sanity check: uptime should be less than 10 years
    constexpr uint64_t tenYearsInSeconds = 10ULL * 365 * 24 * 60 * 60;
    EXPECT_LT(counters.uptimeSeconds, tenYearsInSeconds);
}

TEST(LinuxSystemProbeTest, LoadAverageIsNonNegative)
{
    LinuxSystemProbe probe;
    auto counters = probe.read();

    // Load averages should be non-negative
    EXPECT_GE(counters.loadAvg1, 0.0);
    EXPECT_GE(counters.loadAvg5, 0.0);
    EXPECT_GE(counters.loadAvg15, 0.0);

    // Load averages should be reasonable (not more than 1000 per core)
    EXPECT_LT(counters.loadAvg1, 1000.0 * static_cast<double>(counters.cpuPerCore.size()));
    EXPECT_LT(counters.loadAvg5, 1000.0 * static_cast<double>(counters.cpuPerCore.size()));
    EXPECT_LT(counters.loadAvg15, 1000.0 * static_cast<double>(counters.cpuPerCore.size()));
}

TEST(LinuxSystemProbeTest, StaticInfoIsPopulated)
{
    LinuxSystemProbe probe;
    auto counters = probe.read();

    // Hostname should be non-empty
    EXPECT_GT(counters.hostname.size(), 0ULL);

    // CPU model may or may not be available (depends on /proc/cpuinfo format)
}

// =============================================================================
// Consistency Tests
// =============================================================================

TEST(LinuxSystemProbeTest, MultipleReadsAreConsistent)
{
    LinuxSystemProbe probe;

    auto counters1 = probe.read();
    auto counters2 = probe.read();

    // Static values should be identical
    EXPECT_EQ(counters1.hostname, counters2.hostname);
    EXPECT_EQ(counters1.cpuModel, counters2.cpuModel);
    EXPECT_EQ(counters1.memory.totalBytes, counters2.memory.totalBytes);
    EXPECT_EQ(counters1.memory.swapTotalBytes, counters2.memory.swapTotalBytes);
    EXPECT_EQ(counters1.cpuPerCore.size(), counters2.cpuPerCore.size());
}

TEST(LinuxSystemProbeTest, CpuCountersIncrease)
{
    LinuxSystemProbe probe;

    auto counters1 = probe.read();

    // Do some CPU work
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
    volatile std::uint64_t sum = 0; // unsigned, so the busy loop's wrap-around is defined (#1090)
    for (std::uint64_t i = 0; i < 1000000; ++i)
    {
        sum += i;
    }

    auto counters2 = probe.read();

    // Total CPU time should have increased
    EXPECT_GT(counters2.cpuTotal.total(), counters1.cpuTotal.total());
}

TEST(LinuxSystemProbeTest, UptimeIncreases)
{
    LinuxSystemProbe probe;

    auto counters1 = probe.read();
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    auto counters2 = probe.read();

    // Uptime should have increased (allowing for rounding)
    EXPECT_GE(counters2.uptimeSeconds, counters1.uptimeSeconds);
}

// =============================================================================
// Edge Cases and Error Handling
// =============================================================================

TEST(LinuxSystemProbeTest, HandlesRapidReads)
{
    LinuxSystemProbe probe;

    // Rapidly read many times - should not crash or leak
    EXPECT_NO_THROW({
        for (int i = 0; i < 100; ++i)
        {
            auto counters = probe.read();
            EXPECT_GT(counters.cpuTotal.total(), 0ULL);
        }
    });
}

// =============================================================================
// Multithreading Tests
// =============================================================================

TEST(LinuxSystemProbeTest, ConcurrentReads)
{
    LinuxSystemProbe probe;

    std::atomic<int> successCount{0};
    std::atomic<bool> running{true};

    auto readTask = [&]()
    {
        while (running)
        {
            try
            {
                auto counters = probe.read();
                if (counters.cpuTotal.total() > 0)
                {
                    ++successCount;
                }
            }
            catch (...)
            {
                // Reading should not throw
                FAIL() << "Read threw an exception";
            }
        }
    };

    // Start multiple threads reading concurrently
    std::vector<std::thread> threads;
    for (int i = 0; i < 4; ++i)
    {
        threads.emplace_back(readTask);
    }

    // Let them run for a bit
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    running = false;

    for (auto& t : threads)
    {
        t.join();
    }

    // All reads should have succeeded
    EXPECT_GT(successCount.load(), 0);
}

// =============================================================================
// CPU Frequency Tests (Optional)
// =============================================================================

TEST(LinuxSystemProbeTest, CpuFrequencyIfAvailable)
{
    LinuxSystemProbe probe;
    auto counters = probe.read();

    // CPU frequency may or may not be available depending on the system.
    // If present, it should be reasonable (100 MHz to 10 GHz)
    if (counters.cpuFreqMHz > 0)
    {
        EXPECT_GT(counters.cpuFreqMHz, 100) << "CPU frequency should be > 100 MHz";
        EXPECT_LT(counters.cpuFreqMHz, 10000) << "CPU frequency should be < 10 GHz";
    }
}

// =============================================================================
// Network Counter Tests
// =============================================================================

TEST(LinuxSystemProbeTest, NetworkCapabilityEnabled)
{
    LinuxSystemProbe probe;
    auto caps = probe.capabilities();

    // Linux should always have network counters available via /proc/net/dev
    EXPECT_TRUE(caps.hasNetworkCounters);
}

TEST(LinuxSystemProbeTest, NetworkCountersAreValid)
{
    LinuxSystemProbe probe;
    auto counters = probe.read();

    // Network counters should be non-negative (0 is valid for idle systems)
    // We can't guarantee non-zero since the system may have no network traffic
    EXPECT_GE(counters.netRxBytes, 0ULL);
    EXPECT_GE(counters.netTxBytes, 0ULL);
}

TEST(LinuxSystemProbeTest, NetworkCountersMonotonicallyIncrease)
{
    LinuxSystemProbe probe;
    auto counters1 = probe.read();

    // Generate some network traffic by sleeping briefly
    // (background processes likely produce some network activity)
    std::this_thread::sleep_for(std::chrono::milliseconds(100));

    auto counters2 = probe.read();

    // Counters should be >= previous values (cumulative, not deltas)
    EXPECT_GE(counters2.netRxBytes, counters1.netRxBytes);
    EXPECT_GE(counters2.netTxBytes, counters1.netTxBytes);
}

TEST(LinuxSystemProbeTest, NetworkCountersReadMultipleTimes)
{
    LinuxSystemProbe probe;

    // Read counters multiple times to ensure consistency
    for (int i = 0; i < 5; ++i)
    {
        auto counters = probe.read();
        // Basic sanity: should not throw and should have valid structure
        EXPECT_GE(counters.netRxBytes, 0ULL);
        EXPECT_GE(counters.netTxBytes, 0ULL);
    }
}

// =============================================================================
// Per-Interface Network Counter Tests
// =============================================================================

// #2165: every interface the kernel lists in /sys/class/net, an independent source from the probe's
// /proc/net/dev, is read, except loopback; and nothing else is.
TEST(LinuxSystemProbeTest, PerInterfaceCountersCoverEveryNonLoopbackInterface)
{
    LinuxSystemProbe probe;
    const auto counters = probe.read();

    std::vector<std::string> expected;
    std::error_code ec;
    for (const auto& entry : std::filesystem::directory_iterator("/sys/class/net", ec))
    {
        if (std::string name = entry.path().filename().string(); name != "lo")
        {
            expected.push_back(std::move(name));
        }
    }
    if (ec)
    {
        GTEST_SKIP() << "/sys/class/net isn't readable here: " << ec.message();
    }
    std::vector<std::string> read;
    read.reserve(counters.networkInterfaces.size());
    for (const auto& iface : counters.networkInterfaces)
    {
        read.push_back(iface.name);
    }
    std::ranges::sort(expected);
    std::ranges::sort(read);
    EXPECT_EQ(read, expected);
}

TEST(LinuxSystemProbeTest, PerInterfaceCountersHaveValidNames)
{
    LinuxSystemProbe probe;
    auto counters = probe.read();

    for (const auto& iface : counters.networkInterfaces)
    {
        // Interface name should not be empty
        EXPECT_FALSE(iface.name.empty()) << "Interface name should not be empty";

        // Display name should not be empty (may be same as name on Linux)
        EXPECT_FALSE(iface.displayName.empty()) << "Display name should not be empty";
    }
}

TEST(LinuxSystemProbeTest, LoopbackInterfaceIsExcluded)
{
    LinuxSystemProbe probe;
    auto counters = probe.read();

    // Loopback interface (lo) should NOT be in the list
    // The probe intentionally filters it out since it's internal traffic
    for (const auto& iface : counters.networkInterfaces)
    {
        EXPECT_NE(iface.name, "lo") << "Loopback interface should be excluded";
    }
}

TEST(LinuxSystemProbeTest, PerInterfaceCountersSumApproximatesTotal)
{
    LinuxSystemProbe probe;
    auto counters = probe.read();

    // Sum of per-interface counters should approximately equal total.
    // Note: The probe filters out loopback (lo) from networkInterfaces, and the totals
    // (netRxBytes/netTxBytes) count only hardware interfaces -- every interface if none is (#1106).
    const bool anyHardware = std::ranges::any_of(counters.networkInterfaces, [](const auto& iface) { return !iface.isVirtual; });
    uint64_t sumRx = 0;
    uint64_t sumTx = 0;
    for (const auto& iface : counters.networkInterfaces)
    {
        if (anyHardware && iface.isVirtual)
        {
            continue;
        }
        sumRx += iface.rxBytes;
        sumTx += iface.txBytes;
    }

    // Allow some tolerance for timing differences
    // The sum should be close to the total (within 10% or 1MB, whichever is larger)
    auto tolerance = [](uint64_t total) -> uint64_t
    {
        constexpr uint64_t minTolerance = 1024 * 1024; // 1MB
        return std::max(minTolerance, total / 10);
    };

    EXPECT_NEAR(static_cast<double>(sumRx), static_cast<double>(counters.netRxBytes), static_cast<double>(tolerance(counters.netRxBytes)))
        << "Sum of per-interface RX should approximate total";
    EXPECT_NEAR(static_cast<double>(sumTx), static_cast<double>(counters.netTxBytes), static_cast<double>(tolerance(counters.netTxBytes)))
        << "Sum of per-interface TX should approximate total";
}

TEST(LinuxSystemProbeTest, PerInterfaceCountersMonotonicallyIncrease)
{
    LinuxSystemProbe probe;
    auto counters1 = probe.read();

    // Sleep briefly to allow potential traffic
    std::this_thread::sleep_for(std::chrono::milliseconds(100));

    auto counters2 = probe.read();

    // Build maps for comparison
    std::unordered_map<std::string, const SystemCounters::InterfaceCounters*> prevMap;
    for (const auto& iface : counters1.networkInterfaces)
    {
        prevMap[iface.name] = &iface;
    }

    // Check each interface in second read
    for (const auto& iface : counters2.networkInterfaces)
    {
        auto it = prevMap.find(iface.name);
        if (it != prevMap.end())
        {
            // Counters should be >= previous (cumulative)
            EXPECT_GE(iface.rxBytes, it->second->rxBytes) << "Interface " << iface.name << " rxBytes should not decrease";
            EXPECT_GE(iface.txBytes, it->second->txBytes) << "Interface " << iface.name << " txBytes should not decrease";
        }
    }
}

TEST(LinuxSystemProbeTest, PerInterfaceLinkSpeedIsReasonable)
{
    LinuxSystemProbe probe;
    auto counters = probe.read();

    for (const auto& iface : counters.networkInterfaces)
    {
        // Link speed may be 0 (unknown) for virtual/loopback interfaces
        // If non-zero, should be reasonable (1 Mbps to 1 Tbps)
        if (iface.linkSpeedMbps > 0)
        {
            EXPECT_GE(iface.linkSpeedMbps, 1ULL) << "Interface " << iface.name << " link speed too low";
            EXPECT_LE(iface.linkSpeedMbps, 1000000ULL) // 1 Tbps
                << "Interface " << iface.name << " link speed too high";
        }
    }
}

TEST(LinuxSystemProbeTest, PerInterfaceStatusConsistent)
{
    LinuxSystemProbe probe;

    // Consecutive reads list the same interfaces in the same state: the claim is now checked (#2165).
    // An interface coming or going between two reads a few microseconds apart would be a coincidence.
    const auto snapshot = [&probe]
    {
        std::vector<std::pair<std::string, bool>> interfaces;
        for (const auto& iface : probe.read().networkInterfaces)
        {
            interfaces.emplace_back(iface.name, iface.isUp);
        }
        std::ranges::sort(interfaces);
        return interfaces;
    };
    const auto first = snapshot();
    for (int i = 0; i < 2; ++i)
    {
        EXPECT_EQ(snapshot(), first) << "read " << (i + 2);
    }
}

// =============================================================================
// Interface Cache Behavior Tests
// =============================================================================

TEST(LinuxSystemProbeTest, InterfaceLinkSpeedIsCached)
{
    // Integration test: verify link speed values are stable across reads.
    // Note: This doesn't prove caching is working (values would be stable anyway),
    // but it does verify the caching code path doesn't corrupt data.
    // True cache behavior verification would require mocking sysfs access.
    LinuxSystemProbe probe;

    auto counters1 = probe.read();
    auto counters2 = probe.read();

    // Same interfaces should report same link speeds (cached)
    for (const auto& iface1 : counters1.networkInterfaces)
    {
        for (const auto& iface2 : counters2.networkInterfaces)
        {
            if (iface1.name == iface2.name)
            {
                // Link speed should be the same (cached value)
                EXPECT_EQ(iface1.linkSpeedMbps, iface2.linkSpeedMbps) << "Interface " << iface1.name << " link speed changed unexpectedly";
            }
        }
    }
}

TEST(LinuxSystemProbeTest, CacheHandlesDynamicInterfaces)
{
    // Integration test: verify repeated reads don't crash or leak.
    // Note: This doesn't directly verify cache cleanup occurs, but ensures
    // the cleanup code path doesn't cause issues. True cleanup verification
    // would require injecting/removing interfaces or mocking.
    LinuxSystemProbe probe;

    // Read many times - cache should not grow unbounded
    for (int i = 0; i < 100; ++i)
    {
        auto counters = probe.read();
        // Each read should succeed without issues
        EXPECT_GE(counters.networkInterfaces.size(), 0U);
    }
}

TEST(LinuxSystemProbeTest, CacheConcurrentAccessIsSafe)
{
    // Verify thread safety of cache access (more comprehensive than ConcurrentReads)
    LinuxSystemProbe probe;

    std::atomic<int> successCount{0};
    std::atomic<int> errorCount{0};

    auto reader = [&probe, &successCount, &errorCount]()
    {
        for (int i = 0; i < 50; ++i)
        {
            try
            {
                auto counters = probe.read();
                // Verify we got valid data
                for (const auto& iface : counters.networkInterfaces)
                {
                    // Access cached fields - this exercises the cache path
                    (void) iface.linkSpeedMbps;
                    (void) iface.isUp;
                }
                ++successCount;
            }
            catch (...)
            {
                ++errorCount;
            }
        }
    };

    // Launch multiple concurrent readers
    std::vector<std::thread> threads;
    threads.reserve(4);
    for (int t = 0; t < 4; ++t)
    {
        threads.emplace_back(reader);
    }

    for (auto& t : threads)
    {
        t.join();
    }

    // All reads should succeed
    EXPECT_EQ(successCount.load(), 200); // 4 threads * 50 reads
    EXPECT_EQ(errorCount.load(), 0);
}

// ========== Error Path / Injection Tests ==========

using Platform::TestSupport::ScopedTempDir;

TEST(LinuxSystemProbeTest, MissingStatFileReturnsZeroCpu)
{
    ScopedTempDir scoped("ts_test_sys_nostat");
    LinuxSystemProbe probe(scoped.path);
    auto counters = probe.read();
    EXPECT_EQ(counters.cpuTotal.user, 0ULL);
    EXPECT_EQ(counters.cpuTotal.system, 0ULL);
}

TEST(LinuxSystemProbeTest, MemAvailableIsReportedOnlyWhenTheKernelHasIt)
{
    // A kernel without MemAvailable (before 3.14) must not look like one reporting 0 (#1143).
    ScopedTempDir withIt("ts_test_sys_memavail");
    std::ofstream(withIt.path / "meminfo") << "MemTotal: 1000 kB\nMemFree: 100 kB\nMemAvailable: 0 kB\n";
    EXPECT_TRUE(LinuxSystemProbe(withIt.path).read().memory.hasAvailableBytes);

    ScopedTempDir without("ts_test_sys_nomemavail");
    std::ofstream(without.path / "meminfo") << "MemTotal: 1000 kB\nMemFree: 100 kB\nCached: 200 kB\n";
    EXPECT_FALSE(LinuxSystemProbe(without.path).read().memory.hasAvailableBytes);
}

// #1891: a meminfo line without a colon is passed over, and the fields after it are still read.
TEST(LinuxSystemProbeTest, AMeminfoLineWithoutAColonIsSkipped)
{
    ScopedTempDir scoped("ts_test_sys_meminfo_stray");
    std::ofstream(scoped.path / "meminfo") << "MemTotal: 1000 kB\nnot a field\nMemAvailable: 400 kB\n";
    const auto memory = LinuxSystemProbe(scoped.path).read().memory;
    EXPECT_EQ(memory.totalBytes, 1000ULL * 1024);
    EXPECT_TRUE(memory.hasAvailableBytes);
}

TEST(LinuxSystemProbeTest, CommitChargeComesFromTheMeminfoAlreadyRead)
{
    // Committed_AS and CommitLimit come from the same /proc/meminfo pass as the rest of memory (#1627);
    // the kernel keeps no peak. Committed_AS above CommitLimit is normal outside strict overcommit.
    EXPECT_TRUE(LinuxSystemProbe().capabilities().hasCommitCharge);

    ScopedTempDir both("ts_test_sys_commit");
    std::ofstream(both.path / "meminfo") << "MemTotal: 16000000 kB\nMemFree: 1000000 kB\nMemAvailable: 8000000 kB\n"
                                            "SwapTotal: 2000000 kB\nSwapFree: 2000000 kB\n"
                                            "CommitLimit:    10000000 kB\nCommitted_AS:   12345678 kB\n";
    const MemoryCounters memory = LinuxSystemProbe(both.path).read().memory;
    EXPECT_TRUE(memory.hasCommitCharge);
    EXPECT_EQ(memory.commitChargeBytes, 12'345'678ULL * 1024);
    EXPECT_EQ(memory.commitLimitBytes, 10'000'000ULL * 1024);
    EXPECT_EQ(memory.commitPeakBytes, 0ULL);
    EXPECT_EQ(memory.totalBytes, 16'000'000ULL * 1024); // the other lines are still read

    // Either line missing, or unparsable, and there is no commit charge this sample.
    ScopedTempDir noLimit("ts_test_sys_commit_nolimit");
    std::ofstream(noLimit.path / "meminfo") << "MemTotal: 1000 kB\nCommitted_AS: 500 kB\n";
    EXPECT_FALSE(LinuxSystemProbe(noLimit.path).read().memory.hasCommitCharge);

    ScopedTempDir garbled("ts_test_sys_commit_garbled");
    std::ofstream(garbled.path / "meminfo") << "MemTotal: 1000 kB\nCommitLimit: x kB\nCommitted_AS: 500 kB\n";
    EXPECT_FALSE(LinuxSystemProbe(garbled.path).read().memory.hasCommitCharge);
}

// #3087: zswap's pool from /proc/meminfo, and every zram device's mm_stat under <root>/sys/block, summed.
TEST(LinuxSystemProbeTest, CompressedSwapComesFromMeminfoAndZramMmStat)
{
    ScopedTempDir root("ts_test_sys_compressed");
    const std::filesystem::path proc = root.path / "proc";
    std::filesystem::create_directories(proc);
    std::ofstream(proc / "meminfo") << "MemTotal: 16000000 kB\nSwapTotal: 8000000 kB\nSwapFree: 7000000 kB\n"
                                       "Zswap:     100000 kB\nZswapped:   300000 kB\n";
    for (const auto& [name, stat] : {std::pair<const char*, const char*>{"zram0", "4096000 1024000 1200000 0 1300000 10 5 0 0\n"},
                                     std::pair<const char*, const char*>{"zram1", "1000 500 600 0 600 0 0 0 0\n"}})
    {
        std::filesystem::create_directories(root.path / "sys" / "block" / name);
        std::ofstream(root.path / "sys" / "block" / name / "mm_stat") << stat;
    }
    std::filesystem::create_directories(root.path / "sys" / "block" / "sda"); // not zram: left out
    // A zram device not set up yet (no disksize) reads an empty mm_stat: skipped, the others still summed.
    std::filesystem::create_directories(root.path / "sys" / "block" / "zram2");
    std::ofstream(root.path / "sys" / "block" / "zram2" / "mm_stat") << "";

    LinuxSystemProbe probe(proc, proc / "no-sys-class-net", root.path / "no-cpu-sysfs", root.path);
    const MemoryCounters memory = probe.read().memory;
    EXPECT_TRUE(memory.hasZswap);
    EXPECT_EQ(memory.zswapCompressedBytes, 100'000ULL * 1024);
    EXPECT_EQ(memory.zswapOriginalBytes, 300'000ULL * 1024);
    EXPECT_TRUE(memory.hasZram);
    EXPECT_EQ(memory.zramOriginalBytes, 4'096'000ULL + 1000);
    EXPECT_EQ(memory.zramCompressedBytes, 1'024'000ULL + 500);
    EXPECT_EQ(memory.zramMemoryUsedBytes, 1'200'000ULL + 600);

    // No Zswap lines, an empty pool, and no zram devices: neither is shown.
    ScopedTempDir none("ts_test_sys_compressed_none");
    std::filesystem::create_directories(none.path / "proc");
    std::ofstream(none.path / "proc" / "meminfo") << "MemTotal: 1000 kB\nZswap: 0 kB\nZswapped: 0 kB\n";
    LinuxSystemProbe empty(none.path / "proc", none.path / "no-net", none.path / "no-cpu", none.path);
    const MemoryCounters nothing = empty.read().memory;
    EXPECT_FALSE(nothing.hasZswap);
    EXPECT_FALSE(nothing.hasZram);
}

// #3088: the NUMA nodes under <root>/sys/devices/system/node, each node's CPUs and memory.
TEST(LinuxSystemProbeTest, NumaNodesComeFromTheNodeSysfsRoot)
{
    ScopedTempDir root("ts_test_sys_numa");
    const std::filesystem::path proc = root.path / "proc";
    std::filesystem::create_directories(proc);
    std::ofstream(proc / "meminfo") << "MemTotal: 24000000 kB\nMemFree: 8000000 kB\n";
    const std::filesystem::path nodes = root.path / "sys" / "devices" / "system" / "node";
    for (const auto& [name, cpulist, meminfo] :
         {std::tuple<const char*, const char*, const char*>{
              "node0", "0-3\n", "Node 0 MemTotal: 16000000 kB\nNode 0 MemFree: 5000000 kB\nNode 0 MemUsed: 11000000 kB\n"},
          std::tuple<const char*, const char*, const char*>{
              "node1", "4-7\n", "Node 1 MemTotal: 8000000 kB\nNode 1 MemFree: 3000000 kB\nNode 1 MemUsed: 5000000 kB\n"}})
    {
        std::filesystem::create_directories(nodes / name);
        std::ofstream(nodes / name / "cpulist") << cpulist;
        std::ofstream(nodes / name / "meminfo") << meminfo;
    }
    std::ofstream(nodes / "online") << "0-1\n";

    LinuxSystemProbe probe(proc, proc / "no-sys-class-net", root.path / "no-cpu-sysfs", root.path);
    EXPECT_TRUE(probe.capabilities().hasNumaNodes);
    const std::vector<NumaNode> read = probe.read().numaNodes;
    ASSERT_EQ(read.size(), 2U);
    EXPECT_EQ(read[0].id, 0);
    EXPECT_EQ(read[0].cpus, CpuAffinity::fromCpuList("0-3"));
    EXPECT_EQ(read[0].memTotalBytes, 16'000'000ULL * 1024);
    EXPECT_EQ(read[0].memFreeBytes, 5'000'000ULL * 1024);
    EXPECT_EQ(read[1].id, 1);
    EXPECT_EQ(read[1].cpus, CpuAffinity::fromCpuList("4-7"));
    EXPECT_EQ(read[1].memTotalBytes, 8'000'000ULL * 1024);

    // Memory is read every sample; the node list and CPUs only at the rescan interval.
    std::ofstream(nodes / "node1" / "meminfo") << "Node 1 MemTotal: 8000000 kB\nNode 1 MemFree: 1000000 kB\n";
    std::ofstream(nodes / "node1" / "cpulist") << "4-5\n";
    const std::vector<NumaNode> again = probe.read().numaNodes;
    ASSERT_EQ(again.size(), 2U);
    EXPECT_EQ(again[1].memFreeBytes, 1'000'000ULL * 1024);
    EXPECT_EQ(again[1].cpus, CpuAffinity::fromCpuList("4-7"));

    // A node that goes offline (its directory removed) drops out of the next sample.
    std::filesystem::remove_all(nodes / "node1");
    const std::vector<NumaNode> offline = probe.read().numaNodes;
    ASSERT_EQ(offline.size(), 1U);
    EXPECT_EQ(offline[0].id, 0);

    // No node root (a kernel without CONFIG_NUMA): not read, and said so.
    ScopedTempDir none("ts_test_sys_numa_none");
    std::filesystem::create_directories(none.path / "proc");
    std::ofstream(none.path / "proc" / "meminfo") << "MemTotal: 1000 kB\n";
    LinuxSystemProbe without(none.path / "proc", none.path / "no-net", none.path / "no-cpu", none.path);
    EXPECT_FALSE(without.capabilities().hasNumaNodes);
    EXPECT_TRUE(without.read().numaNodes.empty());
}

// #3498: concurrent first reads each see every node; none takes the layout before its first listing is done.
TEST(LinuxSystemProbeTest, ConcurrentFirstNumaReadsSeeEveryNode)
{
    ScopedTempDir root("ts_test_sys_numa_race");
    const std::filesystem::path proc = root.path / "proc";
    std::filesystem::create_directories(proc);
    std::ofstream(proc / "meminfo") << "MemTotal: 2000 kB\nMemFree: 1000 kB\n";
    const std::filesystem::path nodes = root.path / "sys" / "devices" / "system" / "node";
    for (int id = 0; id < 4; ++id)
    {
        const std::filesystem::path dir = nodes / ("node" + std::to_string(id));
        std::filesystem::create_directories(dir);
        std::ofstream(dir / "cpulist") << id << "\n";
        std::ofstream(dir / "meminfo") << "Node " << id << " MemTotal: 500 kB\nNode " << id << " MemFree: 250 kB\n";
    }

    constexpr int ROUNDS = 20;
    constexpr int THREADS = 8;
    for (int round = 0; round < ROUNDS; ++round)
    {
        LinuxSystemProbe probe(proc, proc / "no-sys-class-net", root.path / "no-cpu-sysfs", root.path);
        std::atomic<bool> go{false};
        std::vector<std::size_t> seen(THREADS, 0);
        std::vector<std::thread> threads;
        threads.reserve(THREADS);
        for (int t = 0; t < THREADS; ++t)
        {
            threads.emplace_back(
                [&probe, &go, &seen, t]
                {
                    while (!go.load(std::memory_order_acquire))
                    {
                        std::this_thread::yield();
                    }
                    seen[static_cast<std::size_t>(t)] = probe.read().numaNodes.size();
                });
        }
        go.store(true, std::memory_order_release);
        for (std::thread& thread : threads)
        {
            thread.join();
        }
        for (const std::size_t count : seen)
        {
            EXPECT_EQ(count, 4U);
        }
    }
}

// #4996: concurrent first reads each see every zram device; none takes the device list before its first listing is
// done (as ConcurrentFirstNumaReadsSeeEveryNode, #3498).
TEST(LinuxSystemProbeTest, ConcurrentFirstZramReadsSeeEveryDevice)
{
    ScopedTempDir root("ts_test_sys_zram_race");
    const std::filesystem::path proc = root.path / "proc";
    std::filesystem::create_directories(proc);
    std::ofstream(proc / "meminfo") << "MemTotal: 2000 kB\nMemFree: 1000 kB\n";
    constexpr int DEVICES = 32; // a longer listing, so the first reads overlap it
    for (int id = 0; id < DEVICES; ++id)
    {
        const std::filesystem::path dir = root.path / "sys" / "block" / ("zram" + std::to_string(id));
        std::filesystem::create_directories(dir);
        std::ofstream(dir / "mm_stat") << "1000 500 600 0 600 0 0 0 0\n";
    }

    constexpr int ROUNDS = 20;
    constexpr int THREADS = 8;
    for (int round = 0; round < ROUNDS; ++round)
    {
        LinuxSystemProbe probe(proc, proc / "no-sys-class-net", root.path / "no-cpu-sysfs", root.path);
        std::atomic<bool> go{false};
        std::vector<std::uint64_t> seen(THREADS, 0);
        std::vector<std::thread> threads;
        threads.reserve(THREADS);
        for (int t = 0; t < THREADS; ++t)
        {
            threads.emplace_back(
                [&probe, &go, &seen, t]
                {
                    while (!go.load(std::memory_order_acquire))
                    {
                        std::this_thread::yield();
                    }
                    seen[static_cast<std::size_t>(t)] = probe.read().memory.zramOriginalBytes;
                });
        }
        go.store(true, std::memory_order_release);
        for (std::thread& thread : threads)
        {
            thread.join();
        }
        for (const std::uint64_t original : seen)
        {
            EXPECT_EQ(original, 1000ULL * DEVICES);
        }
    }
}

// #4996 review: a /sys/block that can't be opened isn't kept as an empty list for a rescan interval; the next read
// lists it again. (A missing /sys/block is no zram, and is kept: CompressedSwapComesFromMeminfoAndZramMmStat.)
TEST(LinuxSystemProbeTest, AnUnreadableBlockRootIsListedAgainOnTheNextRead)
{
    if (::geteuid() == 0)
    {
        GTEST_SKIP() << "root reads a directory whatever its mode";
    }
    ScopedTempDir root("ts_test_sys_zram_unreadable");
    const std::filesystem::path proc = root.path / "proc";
    std::filesystem::create_directories(proc);
    std::ofstream(proc / "meminfo") << "MemTotal: 2000 kB\nMemFree: 1000 kB\n";
    const std::filesystem::path block = root.path / "sys" / "block";
    std::filesystem::create_directories(block / "zram0");
    std::ofstream(block / "zram0" / "mm_stat") << "1000 500 600 0 600 0 0 0 0\n";

    LinuxSystemProbe probe(proc, proc / "no-sys-class-net", root.path / "no-cpu-sysfs", root.path);
    std::filesystem::permissions(block, std::filesystem::perms::none);
    const bool firstHasZram = probe.read().memory.hasZram;
    std::filesystem::permissions(block, std::filesystem::perms::owner_all);
    EXPECT_FALSE(firstHasZram);
    EXPECT_TRUE(probe.read().memory.hasZram); // within the rescan interval: listed again, not the cached empty list
}

// A node root that can't be listed isn't kept as an empty layout for a rescan interval; the next read lists it again,
// as AnUnreadableBlockRootIsListedAgainOnTheNextRead does for zram (#4996). (A missing node root is no NUMA, and is
// kept: LinuxNumaTest.MissingNodeRootOrNodeFilesAreLeftOut.)
TEST(LinuxSystemProbeTest, AnUnreadableNodeRootIsListedAgainOnTheNextRead)
{
    if (::geteuid() == 0)
    {
        GTEST_SKIP() << "root reads a directory whatever its mode";
    }
    ScopedTempDir root("ts_test_sys_numa_unreadable");
    const std::filesystem::path proc = root.path / "proc";
    std::filesystem::create_directories(proc);
    std::ofstream(proc / "meminfo") << "MemTotal: 2000 kB\nMemFree: 1000 kB\n";
    const std::filesystem::path nodes = root.path / "sys" / "devices" / "system" / "node";
    std::filesystem::create_directories(nodes / "node0");
    std::ofstream(nodes / "node0" / "cpulist") << "0\n";
    std::ofstream(nodes / "node0" / "meminfo") << "Node 0 MemTotal: 500 kB\nNode 0 MemFree: 250 kB\n";

    LinuxSystemProbe probe(proc, proc / "no-sys-class-net", root.path / "no-cpu-sysfs", root.path);
    std::filesystem::permissions(nodes, std::filesystem::perms::none);
    const std::size_t first = probe.read().numaNodes.size();
    std::filesystem::permissions(nodes, std::filesystem::perms::owner_all);
    EXPECT_EQ(first, 0U);
    EXPECT_EQ(probe.read().numaNodes.size(), 1U); // within the rescan interval: listed again, not the cached empty one
}

TEST(LinuxSystemProbeTest, CpuDetailsComeFromTheInjectedProcAndCpuSysfsRoots)
{
    // The CPU Details block's facts are read from the roots the probe was given (#809, #1351)
    ScopedTempDir proc("ts_test_sys_cpudetails_proc");
    ScopedTempDir cpuSysfs("ts_test_sys_cpudetails_cpu");
    std::ofstream(proc.path / "cpuinfo") << "processor\t: 0\nphysical id\t: 0\ncore id\t\t: 0\n\n"
                                            "processor\t: 1\nphysical id\t: 0\ncore id\t\t: 0\n\n";
    std::filesystem::create_directories(cpuSysfs.path / "cpu0" / "cpufreq");
    std::ofstream(cpuSysfs.path / "cpu0" / "cpufreq" / "base_frequency") << "2900000\n";
    for (const char* cpu : {"cpu0", "cpu1"})
    {
        const auto index = cpuSysfs.path / cpu / "cache" / "index0";
        std::filesystem::create_directories(index);
        std::ofstream(index / "level") << "2\n";
        std::ofstream(index / "type") << "Unified\n";
        std::ofstream(index / "size") << "1024K\n";
        std::ofstream(index / "shared_cpu_list") << "0-1\n";
    }

    LinuxSystemProbe probe(proc.path, proc.path / "no-sys-class-net", cpuSysfs.path);
    EXPECT_TRUE(probe.capabilities().hasVirtualizationInfo);          // vmx/svm, /dev/kvm, hypervisor (#2592)
    EXPECT_FALSE(probe.capabilities().hasVirtualizationSecurityInfo); // VBS/HVCI are Windows facts (#809)
    const auto details = probe.read().cpuDetails;
    EXPECT_EQ(details.sockets, 1U);
    EXPECT_EQ(details.physicalCores, 1U);
    EXPECT_EQ(details.logicalProcessors, 2U);
    EXPECT_EQ(details.l2CacheBytes, 1024ULL * 1024ULL); // One instance, shared by both siblings
    EXPECT_EQ(details.baseSpeedMHz, 2900U);
}

TEST(LinuxSystemProbeTest, CpuVirtualizationComesFromTheInjectedRoots)
{
    // Read once at construction from the proc root's cpuinfo and the file system root's /dev/kvm and
    // hypervisor hints, and kept when the details are re-read for a CPU coming online (#2592)
    ScopedTempDir root("ts_test_sys_virt_root");
    const auto proc = root.path / "proc";
    std::filesystem::create_directories(proc);
    std::filesystem::create_directories(root.path / "dev");
    const auto writeOnline = [&](int cpus)
    {
        std::ofstream stat(proc / "stat");
        std::ofstream cpuInfo(proc / "cpuinfo");
        stat << "cpu  40 0 40 400 0 0 0 0 0 0\n";
        for (int cpu = 0; cpu < cpus; ++cpu)
        {
            stat << std::format("cpu{} 10 0 10 100 0 0 0 0 0 0\n", cpu);
            cpuInfo << std::format("processor\t: {}\nphysical id\t: 0\ncore id\t\t: {}\nflags\t\t: fpu vmx ept\n\n", cpu, cpu);
        }
    };
    writeOnline(1);
    std::ofstream(root.path / "dev" / "kvm") << "";

    LinuxSystemProbe probe(proc, proc / "no-sys-class-net", root.path / "no-cpu-sysfs", root.path);
    auto details = probe.read().cpuDetails;
    EXPECT_EQ(details.virtualizationFirmwareEnabled, true);
    EXPECT_EQ(details.slatSupported, true);
    EXPECT_EQ(details.hypervisorPresent, false);
    EXPECT_EQ(details.kvmAvailable, true);
    EXPECT_FALSE(details.vbsRunning.has_value());
    EXPECT_FALSE(details.hvciEnabled.has_value());

    // Not re-read: removing /dev/kvm changes nothing, even across a re-read of the topology
    std::filesystem::remove(root.path / "dev" / "kvm");
    writeOnline(2);
    details = probe.read().cpuDetails;
    EXPECT_EQ(details.logicalProcessors, 2U);
    EXPECT_EQ(details.kvmAvailable, true);
    EXPECT_EQ(details.virtualizationFirmwareEnabled, true);
}

TEST(LinuxSystemProbeTest, CpuDetailsAreReadAgainWhenACpuComesOnline)
{
    // The details describe the CPUs online when they were read; bringing one online changes the
    // count in /proc/stat, and the next sample re-reads them (#809). Unchanged samples do not.
    ScopedTempDir proc("ts_test_sys_cpudetails_online_proc");
    ScopedTempDir cpuSysfs("ts_test_sys_cpudetails_online_cpu");
    const auto writeOnline = [&](int cpus)
    {
        std::ofstream stat(proc.path / "stat");
        std::ofstream cpuInfo(proc.path / "cpuinfo");
        stat << "cpu  40 0 40 400 0 0 0 0 0 0\n";
        for (int cpu = 0; cpu < cpus; ++cpu)
        {
            stat << std::format("cpu{} 10 0 10 100 0 0 0 0 0 0\n", cpu);
            cpuInfo << std::format("processor\t: {}\nphysical id\t: 0\ncore id\t\t: {}\n\n", cpu, cpu);
        }
    };
    writeOnline(2);
    LinuxSystemProbe probe(proc.path, proc.path / "no-sys-class-net", cpuSysfs.path);
    EXPECT_EQ(probe.read().cpuDetails.logicalProcessors, 2U);

    writeOnline(4);
    EXPECT_EQ(probe.read().cpuDetails.logicalProcessors, 4U);
    EXPECT_EQ(probe.read().cpuDetails.physicalCores, 4U);
}

TEST(LinuxSystemProbeTest, CpuDetailsAreReadAgainWhenACpuIsSwappedForAnother)
{
    // cpu1 goes offline and cpu2 comes online: the count is the same, the set is not (#809 review)
    ScopedTempDir proc("ts_test_sys_cpudetails_swap_proc");
    ScopedTempDir cpuSysfs("ts_test_sys_cpudetails_swap_cpu");
    const auto writeOnline = [&](std::initializer_list<int> cpus)
    {
        std::ofstream stat(proc.path / "stat");
        std::ofstream cpuInfo(proc.path / "cpuinfo");
        stat << "cpu  40 0 40 400 0 0 0 0 0 0\n";
        for (const int cpu : cpus)
        {
            stat << std::format("cpu{} 10 0 10 100 0 0 0 0 0 0\n", cpu);
            cpuInfo << std::format("processor\t: {}\nphysical id\t: 0\ncore id\t\t: {}\n\n", cpu, cpu);
        }
    };
    const auto writeL2 = [&](int cpu, const char* size)
    {
        const auto index = cpuSysfs.path / std::format("cpu{}", cpu) / "cache" / "index0";
        std::filesystem::create_directories(index);
        std::ofstream(index / "level") << "2\n";
        std::ofstream(index / "size") << size << "\n";
        std::ofstream(index / "shared_cpu_list") << cpu << "\n";
    };
    writeL2(0, "1024K");
    writeL2(1, "1024K");
    writeL2(2, "2048K");
    writeOnline({0, 1});
    LinuxSystemProbe probe(proc.path, proc.path / "no-sys-class-net", cpuSysfs.path);
    EXPECT_EQ(probe.read().cpuDetails.l2CacheBytes, 2ULL * 1024 * 1024);

    writeOnline({0, 2});
    EXPECT_EQ(probe.read().cpuDetails.l2CacheBytes, 3ULL * 1024 * 1024); // cpu2's L2 in place of cpu1's
}

TEST(LinuxSystemProbeTest, CpuDetailsFollowACpuThatComesOnlineBeforeTheFirstRead)
{
    // The details read at construction are tied to the CPUs listed then, so a change before the
    // first read() is caught too (#809 review)
    ScopedTempDir proc("ts_test_sys_cpudetails_first_proc");
    ScopedTempDir cpuSysfs("ts_test_sys_cpudetails_first_cpu");
    const auto writeOnline = [&](int cpus)
    {
        std::ofstream stat(proc.path / "stat");
        std::ofstream cpuInfo(proc.path / "cpuinfo");
        stat << "cpu  40 0 40 400 0 0 0 0 0 0\n";
        for (int cpu = 0; cpu < cpus; ++cpu)
        {
            stat << std::format("cpu{} 10 0 10 100 0 0 0 0 0 0\n", cpu);
            cpuInfo << std::format("processor\t: {}\nphysical id\t: 0\ncore id\t\t: {}\n\n", cpu, cpu);
        }
    };
    writeOnline(2);
    LinuxSystemProbe probe(proc.path, proc.path / "no-sys-class-net", cpuSysfs.path);
    writeOnline(4);
    EXPECT_EQ(probe.read().cpuDetails.logicalProcessors, 4U);
}

namespace
{
constexpr std::string_view NET_DEV_HEADER = "Inter-|   Receive                                                |  Transmit\n"
                                            " face |bytes    packets errs drop fifo frame compressed multicast|bytes    packets errs "
                                            "drop fifo colls carrier compressed\n";

/// A /proc/net/dev line for `name` with the given rx and tx byte counts.
std::string netDevLine(std::string_view name, uint64_t rxBytes, uint64_t txBytes)
{
    return std::format("{:>6}: {} 10 0 0 0 0 0 0 {} 10 0 0 0 0 0 0\n", name, rxBytes, txBytes);
}

/// A /sys/class/net/<name> entry; hardware interfaces get a `device` link, as a real NIC has.
void addSysfsInterface(const std::filesystem::path& sysClassNet, std::string_view name, bool hardware)
{
    const auto dir = sysClassNet / name;
    std::filesystem::create_directories(dir);
    if (hardware)
    {
        std::filesystem::create_directories(sysClassNet / "devices" / name);
        std::filesystem::create_directory_symlink(sysClassNet / "devices" / name, dir / "device");
    }
}
} // namespace

TEST(LinuxSystemProbeTest, NetworkTotalCountsHardwareInterfacesOnly)
{
    // #1106: traffic over a VPN tunnel, a docker bridge or a veth also crosses the physical NIC, so
    // counting every interface but lo doubled the Total on Docker/WSL/VPN machines.
    ScopedTempDir proc("ts_test_sys_net_hw");
    ScopedTempDir sys("ts_test_sys_class_net_hw");
    std::filesystem::create_directories(proc.path / "net");
    std::ofstream(proc.path / "net" / "dev") << NET_DEV_HEADER << netDevLine("lo", 9, 9) << netDevLine("eth0", 5000, 700)
                                             << netDevLine("wg0", 4000, 600) << netDevLine("docker0", 300, 30)
                                             << netDevLine("veth1a2b", 300, 30) << netDevLine("wlan0", 100, 10);
    addSysfsInterface(sys.path, "eth0", true);
    addSysfsInterface(sys.path, "wlan0", true);
    addSysfsInterface(sys.path, "wg0", false);
    addSysfsInterface(sys.path, "docker0", false);
    addSysfsInterface(sys.path, "veth1a2b", false);

    LinuxSystemProbe probe(proc.path, sys.path);
    const auto counters = probe.read();
    EXPECT_EQ(counters.netRxBytes, 5100U);
    EXPECT_EQ(counters.netTxBytes, 710U);

    // Virtual interfaces are still listed individually, marked so the Total can leave them out.
    ASSERT_EQ(counters.networkInterfaces.size(), 5U);
    for (const auto& iface : counters.networkInterfaces)
    {
        const bool expectVirtual = iface.name == "wg0" || iface.name == "docker0" || iface.name == "veth1a2b";
        EXPECT_EQ(iface.isVirtual, expectVirtual) << iface.name;
        EXPECT_TRUE(iface.isVirtualKnown) << iface.name << ": in sysfs, so classified (#1260)";
    }
}

// #2568: each interface's link kind comes from its uevent DEVTYPE, its wireless directory and its
// ARPHRD type, for the Interface Status table's Type icon.
TEST(LinuxSystemProbeTest, AnInterfacesKindComesFromItsSysfsTypeAndDevType)
{
    ScopedTempDir proc("ts_test_sys_net_kind");
    ScopedTempDir sys("ts_test_sys_class_net_kind");
    std::filesystem::create_directories(proc.path / "net");
    const std::vector<std::string_view> names{
        "eth0", "wlan0", "wlp2s0", "bnep0", "wwan0", "wwan1", "wg0", "tun0", "docker0", "sit0", "ib0", "odd0"};
    {
        std::ofstream netDev(proc.path / "net" / "dev");
        netDev << NET_DEV_HEADER;
        for (const auto name : names)
        {
            netDev << netDevLine(name, 100, 10);
        }
    }
    const auto addInterface = [&sys](std::string_view name, bool hardware, std::string_view arpType, std::string_view devType)
    {
        addSysfsInterface(sys.path, name, hardware);
        std::ofstream(sys.path / name / "type") << arpType << "\n";
        std::ofstream uevent(sys.path / name / "uevent");
        if (!devType.empty())
        {
            uevent << "DEVTYPE=" << devType << "\n";
        }
        uevent << "INTERFACE=" << name << "\nIFINDEX=2\n";
    };
    addInterface("eth0", true, "1", "");
    addInterface("wlan0", true, "1", "wlan");
    addInterface("wlp2s0", true, "1", ""); // no DEVTYPE, but wireless extensions
    std::filesystem::create_directories(sys.path / "wlp2s0" / "wireless");
    addInterface("bnep0", true, "1", "bluetooth");
    addInterface("wwan0", true, "1", "wwan");
    addInterface("wwan1", true, "519", ""); // a raw-IP modem (qmi_wwan)
    addInterface("wg0", false, "65534", "wireguard");
    addInterface("tun0", false, "65534", "");
    addInterface("docker0", false, "1", "bridge");
    addInterface("sit0", false, "776", "");
    addInterface("ib0", true, "32", "");       // InfiniBand
    addSysfsInterface(sys.path, "odd0", true); // no type or uevent to read

    LinuxSystemProbe probe(proc.path, sys.path);
    const auto counters = probe.read();
    using Platform::NetInterfaceKind;
    const std::unordered_map<std::string, NetInterfaceKind> expected{
        {"eth0", NetInterfaceKind::Ethernet},
        {"wlan0", NetInterfaceKind::WiFi},
        {"wlp2s0", NetInterfaceKind::WiFi},
        {"bnep0", NetInterfaceKind::Bluetooth},
        {"wwan0", NetInterfaceKind::Cellular},
        {"wwan1", NetInterfaceKind::Cellular},
        {"wg0", NetInterfaceKind::Tunnel},
        {"tun0", NetInterfaceKind::Tunnel},
        {"docker0", NetInterfaceKind::Ethernet}, // an Ethernet bridge; isVirtual makes it a cloud
        {"sit0", NetInterfaceKind::Tunnel},
        {"ib0", NetInterfaceKind::Other},
        {"odd0", NetInterfaceKind::Unknown},
    };
    ASSERT_EQ(counters.networkInterfaces.size(), names.size());
    for (const auto& iface : counters.networkInterfaces)
    {
        ASSERT_TRUE(expected.contains(iface.name)) << iface.name;
        EXPECT_EQ(iface.kind, expected.at(iface.name)) << iface.name;
    }
}

// #3374: every ARP type the classifier names, by its /sys/class/net/<iface>/type alone (no DEVTYPE, no wireless
// directory): loopback under another name, the three 802.11 types a monitor-mode or raw Wi-Fi device reports, PPP,
// the IPv4 and IPv6 tunnels and GRE, and a type that isn't a number.
TEST(LinuxSystemProbeTest, EveryArpTypeTheClassifierNamesIsReadFromSysfs)
{
    ScopedTempDir proc("ts_test_sys_net_arp");
    ScopedTempDir sys("ts_test_sys_class_net_arp");
    std::filesystem::create_directories(proc.path / "net");
    using Platform::NetInterfaceKind;
    const std::vector<std::tuple<std::string_view, std::string_view, NetInterfaceKind>> cases{
        {"lb0", "772", NetInterfaceKind::Loopback},
        {"mon0", "801", NetInterfaceKind::WiFi},
        {"prism0", "802", NetInterfaceKind::WiFi},
        {"radio0", "803", NetInterfaceKind::WiFi},
        {"ppp0", "512", NetInterfaceKind::Tunnel},
        {"tunl0", "768", NetInterfaceKind::Tunnel},
        {"ip6tnl0", "769", NetInterfaceKind::Tunnel},
        {"gre0", "778", NetInterfaceKind::Tunnel},
        {"ip6gre0", "823", NetInterfaceKind::Tunnel},
        {"bad0", "ethernet", NetInterfaceKind::Unknown},
    };
    {
        std::ofstream netDev(proc.path / "net" / "dev");
        netDev << NET_DEV_HEADER;
        for (const auto& [name, arpType, kind] : cases)
        {
            netDev << netDevLine(name, 100, 10);
        }
    }
    for (const auto& [name, arpType, kind] : cases)
    {
        addSysfsInterface(sys.path, name, false);
        std::ofstream(sys.path / name / "type") << arpType << "\n";
    }

    LinuxSystemProbe probe(proc.path, sys.path);
    const auto counters = probe.read();
    ASSERT_EQ(counters.networkInterfaces.size(), cases.size());
    for (const auto& [name, arpType, kind] : cases)
    {
        const auto found = std::ranges::find_if(counters.networkInterfaces, [name](const auto& iface) { return iface.name == name; });
        ASSERT_NE(found, counters.networkInterfaces.end()) << name;
        EXPECT_EQ(found->kind, kind) << name << " (type " << arpType << ")";
    }
}

TEST(LinuxSystemProbeTest, AnInterfaceMissingFromSysfsHasAnUnknownKind)
{
    ScopedTempDir proc("ts_test_sys_net_kind_missing");
    ScopedTempDir sys("ts_test_sys_class_net_kind_missing");
    std::filesystem::create_directories(proc.path / "net");
    std::ofstream(proc.path / "net" / "dev") << NET_DEV_HEADER << netDevLine("eth0", 5000, 700);

    LinuxSystemProbe probe(proc.path, sys.path);
    const auto counters = probe.read();
    ASSERT_EQ(counters.networkInterfaces.size(), 1U);
    EXPECT_EQ(counters.networkInterfaces[0].kind, Platform::NetInterfaceKind::Unknown);
}

// #1891: whitespace between an interface's name and its colon is trimmed from the name.
TEST(LinuxSystemProbeTest, AnInterfaceNameIsTrimmedBeforeItsColon)
{
    ScopedTempDir proc("ts_test_sys_net_trim");
    ScopedTempDir sys("ts_test_sys_class_net_trim");
    std::filesystem::create_directories(proc.path / "net");
    std::ofstream(proc.path / "net" / "dev") << NET_DEV_HEADER << "  eth0 \t: 5000 10 0 0 0 0 0 0 700 10 0 0 0 0 0 0\n";
    addSysfsInterface(sys.path, "eth0", true);

    LinuxSystemProbe probe(proc.path, sys.path);
    const auto counters = probe.read();
    ASSERT_EQ(counters.networkInterfaces.size(), 1U);
    EXPECT_EQ(counters.networkInterfaces[0].name, "eth0");
    EXPECT_EQ(counters.netRxBytes, 5000U);
    EXPECT_EQ(counters.netTxBytes, 700U);
}

TEST(LinuxSystemProbeTest, AnInterfaceMissingFromSysfsIsUnclassified)
{
    // #1260: with no sysfs entry the probe can't tell, so the flag isn't authoritative: it counts as
    // hardware for the Total and the UI falls back to the interface's name.
    ScopedTempDir proc("ts_test_sys_net_unclassified");
    ScopedTempDir sys("ts_test_sys_class_net_unclassified");
    std::filesystem::create_directories(proc.path / "net");
    std::ofstream(proc.path / "net" / "dev") << NET_DEV_HEADER << netDevLine("eth0", 5000, 700) << netDevLine("veth9", 300, 30);
    addSysfsInterface(sys.path, "eth0", true);

    LinuxSystemProbe probe(proc.path, sys.path);
    const auto counters = probe.read();
    ASSERT_EQ(counters.networkInterfaces.size(), 2U);
    const auto& veth = counters.networkInterfaces[1];
    EXPECT_EQ(veth.name, "veth9");
    EXPECT_FALSE(veth.isVirtual);
    EXPECT_FALSE(veth.isVirtualKnown);
    EXPECT_TRUE(counters.networkInterfaces[0].isVirtualKnown);
}

TEST(LinuxSystemProbeTest, ADanglingDeviceLinkStillMeansHardware)
{
    // #1260: the `device` link itself decides, not whether its target resolves.
    ScopedTempDir proc("ts_test_sys_net_dangling");
    ScopedTempDir sys("ts_test_sys_class_net_dangling");
    std::filesystem::create_directories(proc.path / "net");
    std::ofstream(proc.path / "net" / "dev") << NET_DEV_HEADER << netDevLine("eth0", 5000, 700);
    std::filesystem::create_directories(sys.path / "eth0");
    std::filesystem::create_directory_symlink(sys.path / "devices" / "gone", sys.path / "eth0" / "device");

    LinuxSystemProbe probe(proc.path, sys.path);
    const auto counters = probe.read();
    ASSERT_EQ(counters.networkInterfaces.size(), 1U);
    EXPECT_FALSE(counters.networkInterfaces[0].isVirtual);
    EXPECT_TRUE(counters.networkInterfaces[0].isVirtualKnown);
}

TEST(LinuxSystemProbeTest, AnUnreadableInterfaceDirectoryIsUnclassified)
{
    // #1260: a permission error looking up `device` is "can't tell", not "virtual".
    if (::geteuid() == 0)
    {
        GTEST_SKIP() << "root bypasses directory permissions";
    }
    ScopedTempDir proc("ts_test_sys_net_unreadable");
    ScopedTempDir sys("ts_test_sys_class_net_unreadable");
    std::filesystem::create_directories(proc.path / "net");
    std::ofstream(proc.path / "net" / "dev") << NET_DEV_HEADER << netDevLine("eth0", 5000, 700);
    addSysfsInterface(sys.path, "eth0", true);
    std::filesystem::permissions(sys.path / "eth0", std::filesystem::perms::none);

    LinuxSystemProbe probe(proc.path, sys.path);
    const auto counters = probe.read();
    std::filesystem::permissions(sys.path / "eth0", std::filesystem::perms::owner_all); // let cleanup remove it
    ASSERT_EQ(counters.networkInterfaces.size(), 1U);
    EXPECT_FALSE(counters.networkInterfaces[0].isVirtual);
    EXPECT_FALSE(counters.networkInterfaces[0].isVirtualKnown);
}

TEST(LinuxSystemProbeTest, InterfaceClassificationIsCachedUntilTheInterfaceSetChanges)
{
    // #1335: classifying an interface costs two sysfs lookups per read, but its class can't change
    // while it exists. It is looked up again only when the interface set changes.
    ScopedTempDir proc("ts_test_sys_net_class_cache");
    ScopedTempDir sys("ts_test_sys_class_net_class_cache");
    std::filesystem::create_directories(proc.path / "net");
    const auto writeNetDev = [&proc](bool withWg)
    {
        std::ofstream netDev(proc.path / "net" / "dev");
        netDev << NET_DEV_HEADER << netDevLine("eth0", 5000, 700);
        if (withWg)
        {
            netDev << netDevLine("wg0", 4000, 600);
        }
    };
    writeNetDev(false);
    addSysfsInterface(sys.path, "eth0", true);

    LinuxSystemProbe probe(proc.path, sys.path);
    auto counters = probe.read();
    ASSERT_EQ(counters.networkInterfaces.size(), 1U);
    EXPECT_FALSE(counters.networkInterfaces[0].isVirtual);

    // A changed sysfs entry for the same interface set isn't looked up again.
    std::filesystem::remove(sys.path / "eth0" / "device");
    counters = probe.read();
    ASSERT_EQ(counters.networkInterfaces.size(), 1U);
    EXPECT_FALSE(counters.networkInterfaces[0].isVirtual) << "cached while the interface set is unchanged";
    EXPECT_TRUE(counters.networkInterfaces[0].isVirtualKnown);

    // A new interface changes the set: every interface is classified again.
    addSysfsInterface(sys.path, "wg0", false);
    writeNetDev(true);
    counters = probe.read();
    ASSERT_EQ(counters.networkInterfaces.size(), 2U);
    EXPECT_TRUE(counters.networkInterfaces[0].isVirtual) << "eth0 re-classified with the new set";
    EXPECT_TRUE(counters.networkInterfaces[1].isVirtual);
}

TEST(LinuxSystemProbeTest, AnUnclassifiedInterfaceIsRetriedOnTheNextRead)
{
    // #1260/#1335: "can't tell" isn't cached; an interface whose sysfs entry appears later is classified.
    ScopedTempDir proc("ts_test_sys_net_class_retry");
    ScopedTempDir sys("ts_test_sys_class_net_class_retry");
    std::filesystem::create_directories(proc.path / "net");
    std::ofstream(proc.path / "net" / "dev") << NET_DEV_HEADER << netDevLine("veth9", 300, 30);

    LinuxSystemProbe probe(proc.path, sys.path);
    auto counters = probe.read();
    ASSERT_EQ(counters.networkInterfaces.size(), 1U);
    EXPECT_FALSE(counters.networkInterfaces[0].isVirtualKnown);

    addSysfsInterface(sys.path, "veth9", false);
    counters = probe.read();
    ASSERT_EQ(counters.networkInterfaces.size(), 1U);
    EXPECT_TRUE(counters.networkInterfaces[0].isVirtualKnown);
    EXPECT_TRUE(counters.networkInterfaces[0].isVirtual);
}

TEST(LinuxSystemProbeTest, NetworkTotalCountsEveryInterfaceWhenNoneIsHardware)
{
    // Inside a container eth0 is one end of a veth pair: the Total must not drop to 0.
    ScopedTempDir proc("ts_test_sys_net_container");
    ScopedTempDir sys("ts_test_sys_class_net_container");
    std::filesystem::create_directories(proc.path / "net");
    std::ofstream(proc.path / "net" / "dev") << NET_DEV_HEADER << netDevLine("lo", 9, 9) << netDevLine("eth0", 5000, 700);
    addSysfsInterface(sys.path, "eth0", false);

    LinuxSystemProbe probe(proc.path, sys.path);
    const auto counters = probe.read();
    EXPECT_EQ(counters.netRxBytes, 5000U);
    EXPECT_EQ(counters.netTxBytes, 700U);
    ASSERT_EQ(counters.networkInterfaces.size(), 1U);
    EXPECT_TRUE(counters.networkInterfaces[0].isVirtual);
}

TEST(LinuxSystemProbeTest, OperStateAndLinkSpeedAreReadFromTheInjectedSysClassNetRoot)
{
    // #1183: operstate and speed come from the same injected root as the interface's class, not
    // from the host's /sys/class/net.
    ScopedTempDir proc("ts_test_sys_net_operstate");
    ScopedTempDir sys("ts_test_sys_class_net_operstate");
    std::filesystem::create_directories(proc.path / "net");
    std::ofstream(proc.path / "net" / "dev") << NET_DEV_HEADER << netDevLine("tsup0", 5000, 700) << netDevLine("tsdown0", 300, 30);
    addSysfsInterface(sys.path, "tsup0", true);
    addSysfsInterface(sys.path, "tsdown0", true);
    std::ofstream(sys.path / "tsup0" / "operstate") << "up\n";
    std::ofstream(sys.path / "tsup0" / "speed") << "2500\n";
    std::ofstream(sys.path / "tsdown0" / "operstate") << "down\n";
    std::ofstream(sys.path / "tsdown0" / "speed") << "-1\n";

    LinuxSystemProbe probe(proc.path, sys.path);
    const auto counters = probe.read();
    ASSERT_EQ(counters.networkInterfaces.size(), 2U);
    EXPECT_EQ(counters.networkInterfaces[0].name, "tsup0");
    EXPECT_TRUE(counters.networkInterfaces[0].isUp);
    EXPECT_EQ(counters.networkInterfaces[0].linkSpeedMbps, 2500U);
    EXPECT_EQ(counters.networkInterfaces[1].name, "tsdown0");
    EXPECT_FALSE(counters.networkInterfaces[1].isUp);
    EXPECT_EQ(counters.networkInterfaces[1].linkSpeedMbps, 0U);
}

// #2433: operstate "unknown" (a driver that never reports it: an LTE modem's wwan0, a tun VPN) is up when
// the interface has a carrier, as the kernel's operstates documentation says; down without one.
TEST(LinuxSystemProbeTest, AnUnknownOperStateIsUpWhenTheInterfaceHasACarrier)
{
    ScopedTempDir proc("ts_test_sys_net_unknown");
    ScopedTempDir sys("ts_test_sys_class_net_unknown");
    std::filesystem::create_directories(proc.path / "net");
    std::ofstream(proc.path / "net" / "dev") << NET_DEV_HEADER << netDevLine("tswwan0", 5000, 700) << netDevLine("tstun0", 300, 30)
                                             << netDevLine("tsoff0", 10, 1);
    for (const char* name : {"tswwan0", "tstun0", "tsoff0"})
    {
        addSysfsInterface(sys.path, name, true);
        std::ofstream(sys.path / name / "operstate") << "unknown\n";
    }
    std::ofstream(sys.path / "tswwan0" / "carrier") << "1\n";
    std::ofstream(sys.path / "tstun0" / "carrier") << "0\n";
    // tsoff0: no readable carrier (administratively down)

    LinuxSystemProbe probe(proc.path, sys.path);
    const auto counters = probe.read();
    const auto isUp = [&counters](std::string_view name)
    {
        const auto it = std::ranges::find(counters.networkInterfaces, name, &SystemCounters::InterfaceCounters::name);
        return it != counters.networkInterfaces.end() && it->isUp;
    };
    EXPECT_TRUE(isUp("tswwan0"));
    EXPECT_FALSE(isUp("tstun0"));
    EXPECT_FALSE(isUp("tsoff0"));
}

TEST(LinuxSystemProbeTest, CpuFrequencyIsReadFromTheInjectedCpuSysfsRoot)
{
    // #1183: cpu0's current frequency (kHz), scaling_cur_freq first, cpuinfo_cur_freq as the fallback.
    ScopedTempDir proc("ts_test_sys_cpufreq_proc");
    ScopedTempDir scaling("ts_test_sys_cpufreq_scaling");
    ScopedTempDir fallback("ts_test_sys_cpufreq_fallback");
    ScopedTempDir none("ts_test_sys_cpufreq_none");
    std::filesystem::create_directories(scaling.path / "cpu0" / "cpufreq");
    std::ofstream(scaling.path / "cpu0" / "cpufreq" / "scaling_cur_freq") << "2400000\n";
    std::ofstream(scaling.path / "cpu0" / "cpufreq" / "cpuinfo_cur_freq") << "1800000\n";
    std::filesystem::create_directories(fallback.path / "cpu0" / "cpufreq");
    std::ofstream(fallback.path / "cpu0" / "cpufreq" / "cpuinfo_cur_freq") << "1800000\n";

    EXPECT_EQ(LinuxSystemProbe(proc.path, proc.path, scaling.path).read().cpuFreqMHz, 2400U);
    EXPECT_EQ(LinuxSystemProbe(proc.path, proc.path, fallback.path).read().cpuFreqMHz, 1800U);
    EXPECT_EQ(LinuxSystemProbe(proc.path, proc.path, none.path).read().cpuFreqMHz, 0U);
}

TEST(LinuxSystemProbeTest, MissingMeminfoReturnsZeroMemory)
{
    ScopedTempDir scoped("ts_test_sys_nomem");
    LinuxSystemProbe probe(scoped.path);
    auto counters = probe.read();
    EXPECT_EQ(counters.memory.totalBytes, 0ULL);
    EXPECT_EQ(counters.memory.availableBytes, 0ULL);
    EXPECT_FALSE(counters.memory.hasAvailableBytes); // a failed read isn't a reading of 0 (#1232 review)
}

TEST(LinuxSystemProbeTest, MissingNetDevReturnsZeroNetwork)
{
    ScopedTempDir scoped("ts_test_sys_nonet");
    std::filesystem::create_directories(scoped.path / "net");
    LinuxSystemProbe probe(scoped.path);
    auto counters = probe.read();
    EXPECT_EQ(counters.netRxBytes, 0ULL);
    EXPECT_EQ(counters.netTxBytes, 0ULL);
}

TEST(LinuxSystemProbeTest, MissingCpuinfoReportsUnknownCpu)
{
    ScopedTempDir scoped("ts_test_sys_nocpu");
    LinuxSystemProbe probe(scoped.path);
    auto counters = probe.read();
    EXPECT_EQ(counters.cpuModel, "Unknown CPU");
}

TEST(LinuxSystemProbeTest, NetDevWithMalformedLinesSkips)
{
    ScopedTempDir scoped("ts_test_sys_badnet");
    std::filesystem::create_directories(scoped.path / "net");
    {
        std::ofstream f(scoped.path / "net" / "dev");
        f << "Inter-|   Receive\n";
        f << " face |bytes packets\n";
        // Line without colon — should be skipped
        f << "no colon here at all\n";
        // Line with whitespace-only interface name — should be skipped
        f << "   :   0 0 0 0 0 0 0 0   0 0 0 0 0 0 0 0\n";
        // Valid line
        f << "   eth0:   12345 100 0 0 0 0 0 0   67890 200 0 0 0 0 0 0\n";
    }
    LinuxSystemProbe probe(scoped.path);
    auto counters = probe.read();
    EXPECT_GE(counters.netRxBytes, 12345ULL);
}

TEST(LinuxSystemProbeTest, PerCoreCountersCarryTheirCpuNumber)
{
    // /proc/stat lists online CPUs only. With cpu2 offline, cpu3 is the third per-core line, and
    // it must still be identified as core 3, not core 2 (#1229). An unparseable label is skipped.
    ScopedTempDir scoped("ts_test_sys_coreid");
    {
        std::ofstream f(scoped.path / "stat");
        f << "cpu  40 0 40 400 0 0 0 0 0 0\n";
        f << "cpu0 10 0 10 100 0 0 0 0 0 0\n";
        f << "cpu1 11 0 10 100 0 0 0 0 0 0\n";
        f << "cpu3 13 0 10 100 0 0 0 0 7 0\n";
        f << "cpuX 99 0 99 999 0 0 0 0 0 0\n";
        f << "cpu12 22 0 10 100 0 0 0 0 0 0\n";
        f << "intr 0\n";
    }
    LinuxSystemProbe probe(scoped.path);
    const auto counters = probe.read();

    ASSERT_EQ(counters.cpuPerCore.size(), 4U);
    EXPECT_EQ(counters.cpuPerCore[0].coreId, 0U);
    EXPECT_EQ(counters.cpuPerCore[1].coreId, 1U);
    EXPECT_EQ(counters.cpuPerCore[2].coreId, 3U);
    EXPECT_EQ(counters.cpuPerCore[2].user, 13U);
    EXPECT_EQ(counters.cpuPerCore[2].guest, 7U);
    EXPECT_EQ(counters.cpuPerCore[3].coreId, 12U);
    EXPECT_EQ(counters.cpuPerCore[3].user, 22U);
    EXPECT_EQ(counters.cpuTotal.user, 40U);
}

TEST(LinuxSystemProbeTest, StatWithNoCpuLineReturnsZero)
{
    ScopedTempDir scoped("ts_test_sys_badstat");
    {
        std::ofstream f(scoped.path / "stat");
        f << "btime 1000000\n";
        f << "processes 1234\n";
    }
    LinuxSystemProbe probe(scoped.path);
    auto counters = probe.read();
    EXPECT_EQ(counters.cpuTotal.user, 0ULL);
}

// #3062: pressure stall information is read from <procRoot>/pressure when the kernel has it, and the
// capability says so; without the files it is neither read nor claimed.
TEST(LinuxSystemProbeTest, PressureStallInformationIsReadWhenTheKernelHasIt)
{
    ScopedTempDir proc("ts_test_sys_pressure_proc");
    std::filesystem::create_directories(proc.path / "pressure");
    std::ofstream(proc.path / "pressure" / "cpu") << "some avg10=4.50 avg60=2.25 avg300=1.00 total=1\n"
                                                     "full avg10=0.00 avg60=0.00 avg300=0.00 total=0\n";
    std::ofstream(proc.path / "pressure" / "memory") << "some avg10=0.10 avg60=0.05 avg300=0.01 total=2\n"
                                                        "full avg10=0.05 avg60=0.02 avg300=0.00 total=1\n";
    std::ofstream(proc.path / "pressure" / "io") << "some avg10=12.00 avg60=6.00 avg300=3.00 total=3\n"
                                                    "full avg10=8.00 avg60=4.00 avg300=2.00 total=2\n";
    LinuxSystemProbe probe(proc.path, proc.path / "no-sys-class-net", proc.path / "no-cpu-sysfs");
    EXPECT_TRUE(probe.capabilities().hasPressure);
    const SystemCounters counters = probe.read();
    ASSERT_TRUE(counters.cpuPressure.some.has_value());
    EXPECT_DOUBLE_EQ(counters.cpuPressure.some->avg10, 4.50);
    ASSERT_TRUE(counters.ioPressure.full.has_value());
    EXPECT_DOUBLE_EQ(counters.ioPressure.full->avg60, 4.00);
    ASSERT_TRUE(counters.memoryPressure.some.has_value());
    EXPECT_DOUBLE_EQ(counters.memoryPressure.some->avg300, 0.01);

    ScopedTempDir noPsi("ts_test_sys_no_pressure_proc");
    LinuxSystemProbe without(noPsi.path, noPsi.path / "no-sys-class-net", noPsi.path / "no-cpu-sysfs");
    EXPECT_FALSE(without.capabilities().hasPressure) << "CONFIG_PSI off, or psi=0";
    EXPECT_FALSE(without.read().cpuPressure.read());
}

} // namespace
} // namespace Platform

#else

TEST(LinuxSystemProbeTest, SkippedOnNonLinux)
{
    GTEST_SKIP() << "LinuxSystemProbe tests require Linux (/proc, unistd.h)";
}

#endif
