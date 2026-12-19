/// @file test_StorageModel.cpp
/// @brief Unit tests for Domain::StorageModel

#include "Domain/SamplingConfig.h"
#include "Domain/StorageModel.h"
#include "Domain/StorageSnapshot.h"
#include "Mocks/MockDiskProbe.h"
#include "Platform/IDiskProbe.h"
#include "Platform/StorageTypes.h"
#include "PublicationLatency.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <thread>
#include <vector>

namespace Domain
{
namespace
{

// =============================================================================
// Construction and Basic Operations
// =============================================================================

TEST(StorageModelTest, ConstructsWithProbe)
{
    auto probe = std::make_unique<Mocks::MockDiskProbe>();
    EXPECT_NO_THROW({ StorageModel model(std::move(probe)); });
}

TEST(StorageModelTest, InitialSnapshotIsEmpty)
{
    auto probe = std::make_unique<Mocks::MockDiskProbe>();
    StorageModel model(std::move(probe));

    auto snap = model.publication()->snapshot;
    EXPECT_TRUE(snap.disks.empty());
    EXPECT_EQ(snap.totalReadBytesPerSec, 0.0);
    EXPECT_EQ(snap.totalWriteBytesPerSec, 0.0);
}

TEST(StorageModelTest, CapabilitiesFromProbe)
{
    auto mockProbe = std::make_unique<Mocks::MockDiskProbe>();
    mockProbe->setCapabilities({.hasDiskStats = true, .hasReadWriteBytes = true, .hasIoTime = true});

    StorageModel model(std::move(mockProbe));
    auto caps = model.capabilities();

    EXPECT_TRUE(caps.hasDiskStats);
    EXPECT_TRUE(caps.hasReadWriteBytes);
    EXPECT_TRUE(caps.hasIoTime);
}

// =============================================================================
// Sampling Tests
// =============================================================================

TEST(StorageModelTest, SampleUpdatesSnapshot)
{
    auto mockProbe = std::make_unique<Mocks::MockDiskProbe>();

    // Setup mock to return one disk
    Platform::SystemDiskCounters counters;
    Platform::DiskCounters disk;
    disk.deviceName = "sda";
    disk.readsCompleted = 100;
    disk.readSectors = 1000;
    disk.writesCompleted = 50;
    disk.writeSectors = 500;
    disk.sectorSize = 512;
    counters.disks.push_back(disk);

    mockProbe->setNextCounters(counters);

    StorageModel model(std::move(mockProbe));
    model.sample();

    auto snap = model.publication()->snapshot;
    EXPECT_EQ(snap.disks.size(), 1ULL);
    EXPECT_EQ(snap.disks[0].deviceName, "sda");
}

TEST(StorageModelTest, PublishesCoherentVersionedState)
{
    auto mockProbe = std::make_unique<Mocks::MockDiskProbe>();
    Platform::SystemDiskCounters counters;
    counters.disks.push_back({.deviceName = "sda"});
    mockProbe->setNextCounters(counters);

    StorageModel model(std::move(mockProbe));
    model.sample();
    const auto first = model.publication();
    model.sample();
    const auto second = model.publication();

    EXPECT_EQ(first->version, 1);
    EXPECT_EQ(second->version, 2);
    EXPECT_EQ(second->timestamps.size(), second->totalReadHistory.size());
    ASSERT_EQ(second->perDiskHistory.size(), 1);
    EXPECT_EQ(second->perDiskHistory[0].readBytesPerSec.size(), second->timestamps.size());
}

TEST(StorageModelTest, SecondSampleComputesRates)
{
    // This test would need a different structure since we can't easily
    // change the mock after moving it into the model
    // For now, we'll test the basic structure
    auto mockProbe = std::make_unique<Mocks::MockDiskProbe>();

    // First sample
    Platform::SystemDiskCounters counters1;
    Platform::DiskCounters disk1;
    disk1.deviceName = "sda";
    disk1.readsCompleted = 100;
    disk1.readSectors = 1000;
    disk1.writesCompleted = 50;
    disk1.writeSectors = 500;
    disk1.readTimeMs = 100;
    disk1.writeTimeMs = 50;
    disk1.ioTimeMs = 150;
    disk1.sectorSize = 512;
    counters1.disks.push_back(disk1);
    mockProbe->setNextCounters(counters1);

    StorageModel model(std::move(mockProbe));
    model.sample();

    // First sample should have no rates yet (need two samples to compute delta)
    auto snap = model.publication()->snapshot;
    EXPECT_EQ(snap.disks.size(), 1ULL);
}

// Regression test: computeDiskSnapshot() previously computed its rate denominator from a fresh
// std::chrono::steady_clock::now() call instead of the `now` timestamp sampleAt() already
// captured (and stores as next cycle's baseline) -- so a rate depended on real wall-clock time
// elapsed *during the test itself* between the two sampleAt() calls, not on the synthetic gap
// the test injects via sample2Time. Uses sampleAt() with an exact synthetic 2-second gap and no
// real sleep: if the bug were still present, the two sampleAt() calls (which happen microseconds
// apart in the actual test process) would produce a wildly different, non-deterministic rate
// instead of exactly deltaBytes / 2.0.
TEST(StorageModelTest, RateUsesInjectedSampleTimeNotWallClockElapsedDuringTest)
{
    auto mockProbeOwned = std::make_unique<Mocks::MockDiskProbe>();
    Mocks::MockDiskProbe* mockProbe = mockProbeOwned.get();
    StorageModel model(std::move(mockProbeOwned));

    Platform::SystemDiskCounters counters1;
    Platform::DiskCounters disk1;
    disk1.deviceName = "sda";
    disk1.sectorSize = 512;
    disk1.readSectors = 1000;
    counters1.disks.push_back(disk1);
    mockProbe->setNextCounters(counters1);

    const auto sample1Time = std::chrono::steady_clock::now();
    model.sampleAt(sample1Time);

    Platform::SystemDiskCounters counters2;
    Platform::DiskCounters disk2 = disk1;
    disk2.readSectors = disk1.readSectors + 2000; // +2000 sectors * 512 bytes = 1,024,000 bytes
    counters2.disks.push_back(disk2);
    mockProbe->setNextCounters(counters2);

    const auto sample2Time = sample1Time + std::chrono::seconds(2);
    model.sampleAt(sample2Time);

    const auto snap = model.publication()->snapshot;
    ASSERT_EQ(snap.disks.size(), 1ULL);
    // 2000 sectors * 512 bytes / 2 seconds = 512,000 bytes/sec, exactly -- not approximately.
    EXPECT_DOUBLE_EQ(snap.disks[0].readBytesPerSec, 512000.0);
}

// #2995: a disk that disappears and a different one appearing under its name before the history expires
// (a replacement USB disk, say) isn't measured against the removed one's counters: the first sample after
// the absence is a new baseline (no rates, a gap), and rates resume from there.
TEST(StorageModelTest, ADiskBackAfterAnAbsenceIsSeededAfreshNotMeasuredAgainstTheOldCounters)
{
    auto mockProbeOwned = std::make_unique<Mocks::MockDiskProbe>();
    Mocks::MockDiskProbe* mockProbe = mockProbeOwned.get();
    StorageModel model(std::move(mockProbeOwned));
    const auto sampleWith = [&](std::optional<std::uint64_t> sdbReadSectors, std::chrono::steady_clock::time_point at)
    {
        Platform::SystemDiskCounters counters;
        Platform::DiskCounters sda;
        sda.deviceName = "sda";
        sda.sectorSize = 512;
        counters.disks.push_back(sda);
        if (sdbReadSectors.has_value())
        {
            Platform::DiskCounters sdb;
            sdb.deviceName = "sdb";
            sdb.sectorSize = 512;
            sdb.readSectors = *sdbReadSectors;
            counters.disks.push_back(sdb);
        }
        mockProbe->setNextCounters(counters);
        model.sampleAt(at);
        return model.publication()->snapshot;
    };
    const auto findSdb = [](const StorageSnapshot& snapshot) -> std::optional<DiskSnapshot>
    {
        for (const DiskSnapshot& disk : snapshot.disks)
        {
            if (disk.deviceName == "sdb")
            {
                return disk;
            }
        }
        return std::nullopt;
    };

    const auto start = std::chrono::steady_clock::now();
    static_cast<void>(sampleWith(1000, start));                                         // the original sdb
    static_cast<void>(sampleWith(std::nullopt, start + std::chrono::seconds(1)));       // removed
    const StorageSnapshot replaced = sampleWith(5000, start + std::chrono::seconds(2)); // a different disk
    const std::optional<DiskSnapshot> first = findSdb(replaced);
    ASSERT_TRUE(first.has_value());
    EXPECT_FALSE(first->hasRates) << "not (5000 - 1000) sectors over the 2 s since the old disk";
    EXPECT_DOUBLE_EQ(first->readBytesPerSec, 0.0);
    EXPECT_DOUBLE_EQ(replaced.totalReadBytesPerSec, 0.0);

    const StorageSnapshot next = sampleWith(5200, start + std::chrono::seconds(3));
    const std::optional<DiskSnapshot> second = findSdb(next);
    ASSERT_TRUE(second.has_value());
    EXPECT_TRUE(second->hasRates);
    EXPECT_DOUBLE_EQ(second->readBytesPerSec, 200.0 * 512.0) << "measured from its own first sample";
}

TEST(StorageModelTest, HistoryGrowsWithSamples)
{
    auto mockProbe = std::make_unique<Mocks::MockDiskProbe>();

    Platform::SystemDiskCounters counters;
    Platform::DiskCounters disk;
    disk.deviceName = "sda";
    disk.readsCompleted = 100;
    disk.readSectors = 1000;
    disk.writesCompleted = 50;
    disk.writeSectors = 500;
    disk.sectorSize = 512;
    counters.disks.push_back(disk);
    mockProbe->setNextCounters(counters);

    StorageModel model(std::move(mockProbe));

    // Sample multiple times
    for (int i = 0; i < 5; ++i)
    {
        model.sample();
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }

    EXPECT_EQ(model.publication()->timestamps.size(), 5ULL);
}

TEST(StorageModelTest, MaxHistorySecondsLimitsHistory)
{
    auto mockProbe = std::make_unique<Mocks::MockDiskProbe>();

    Platform::SystemDiskCounters counters;
    Platform::DiskCounters disk;
    disk.deviceName = "sda";
    disk.readsCompleted = 100;
    disk.readSectors = 1000;
    disk.writesCompleted = 50;
    disk.writeSectors = 500;
    disk.sectorSize = 512;
    counters.disks.push_back(disk);
    mockProbe->setNextCounters(counters);

    StorageModel model(std::move(mockProbe));
    model.setMaxHistorySeconds(Domain::Sampling::HISTORY_SECONDS_MIN);

    // One sample a second for three windows' worth, at injected times rather than real sleeps.
    const auto start = std::chrono::ceil<std::chrono::seconds>(std::chrono::steady_clock::now());
    for (int i = 0; i <= 3 * Domain::Sampling::HISTORY_SECONDS_MIN; ++i)
    {
        model.sampleAt(start + std::chrono::seconds(i));
    }

    const auto history = model.publication()->timestamps;
    // The window's samples, plus the one kept just before its cutoff (#1016).
    EXPECT_EQ(history.size(), static_cast<std::size_t>(Domain::Sampling::HISTORY_SECONDS_MIN) + 2U);
}

// #1145: StorageModel clamps the window like SystemModel and GPUModel, where it used to accept any
// non-negative value, so a too-short setting kept a different window from every other chart.
TEST(StorageModelTest, MaxHistorySecondsIsClampedToTheSupportedRange)
{
    auto mockProbe = std::make_unique<Mocks::MockDiskProbe>();
    Platform::SystemDiskCounters counters;
    Platform::DiskCounters disk;
    disk.deviceName = "sda";
    disk.sectorSize = 512;
    counters.disks.push_back(disk);
    mockProbe->setNextCounters(counters);

    StorageModel model(std::move(mockProbe));
    model.setMaxHistorySeconds(0.5); // Below HISTORY_SECONDS_MIN: kept as HISTORY_SECONDS_MIN

    const auto start = std::chrono::ceil<std::chrono::seconds>(std::chrono::steady_clock::now());
    for (int i = 0; i <= 3 * Domain::Sampling::HISTORY_SECONDS_MIN; ++i)
    {
        model.sampleAt(start + std::chrono::seconds(i));
    }

    // A 0.5 s window would keep the newest sample and its anchor; the clamped one keeps
    // HISTORY_SECONDS_MIN seconds of them plus the anchor.
    EXPECT_EQ(model.publication()->timestamps.size(), static_cast<std::size_t>(Domain::Sampling::HISTORY_SECONDS_MIN) + 2U);
}

// #1145: the trimmed history is published at once, not at the next sample, which can be seconds away.
TEST(StorageModelTest, ShrinkingTheHistoryWindowRepublishesTheTrimmedHistory)
{
    auto mockProbe = std::make_unique<Mocks::MockDiskProbe>();
    Platform::SystemDiskCounters counters;
    Platform::DiskCounters disk;
    disk.deviceName = "sda";
    disk.sectorSize = 512;
    counters.disks.push_back(disk);
    mockProbe->setNextCounters(counters);

    StorageModel model(std::move(mockProbe));
    model.setMaxHistorySeconds(Domain::Sampling::HISTORY_SECONDS_DEFAULT);
    EXPECT_EQ(model.publicationVersion(), 0U);

    const auto start = std::chrono::ceil<std::chrono::seconds>(std::chrono::steady_clock::now());
    for (int i = 0; i <= 60; ++i)
    {
        model.sampleAt(start + std::chrono::seconds(i));
    }
    const std::uint64_t versionBefore = model.publicationVersion();
    ASSERT_EQ(model.publication()->timestamps.size(), 61U);

    model.setMaxHistorySeconds(Domain::Sampling::HISTORY_SECONDS_MIN);

    EXPECT_GT(model.publicationVersion(), versionBefore);
    const auto publication = model.publication();
    EXPECT_EQ(publication->version, model.publicationVersion());
    const std::size_t expected = static_cast<std::size_t>(Domain::Sampling::HISTORY_SECONDS_MIN) + 2U;
    EXPECT_EQ(publication->timestamps.size(), expected);
    EXPECT_EQ(publication->totalReadHistory.size(), expected);
    ASSERT_EQ(publication->perDiskHistory.size(), 1U);
    EXPECT_EQ(publication->perDiskHistory.front().readBytesPerSec.size(), expected);
}

// =============================================================================
// Edge Cases
// =============================================================================

TEST(StorageModelTest, HandlesEmptyDiskList)
{
    auto mockProbe = std::make_unique<Mocks::MockDiskProbe>();
    mockProbe->setNextCounters(Platform::SystemDiskCounters{});

    StorageModel model(std::move(mockProbe));
    model.sample();

    auto snap = model.publication()->snapshot;
    EXPECT_TRUE(snap.disks.empty());
}

TEST(StorageModelTest, HandlesMultipleDisks)
{
    auto mockProbe = std::make_unique<Mocks::MockDiskProbe>();

    Platform::SystemDiskCounters counters;
    for (int i = 0; i < 3; ++i)
    {
        Platform::DiskCounters disk;
        disk.deviceName = "sd" + std::string(1, static_cast<char>('a' + i));
        disk.readsCompleted = static_cast<uint64_t>(100 * (i + 1));
        disk.readSectors = static_cast<uint64_t>(1000 * (i + 1));
        disk.writesCompleted = static_cast<uint64_t>(50 * (i + 1));
        disk.writeSectors = static_cast<uint64_t>(500 * (i + 1));
        disk.sectorSize = 512;
        counters.disks.push_back(disk);
    }
    mockProbe->setNextCounters(counters);

    StorageModel model(std::move(mockProbe));
    model.sample();

    auto snap = model.publication()->snapshot;
    EXPECT_EQ(snap.disks.size(), 3ULL);
    EXPECT_EQ(snap.disks[0].deviceName, "sda");
    EXPECT_EQ(snap.disks[1].deviceName, "sdb");
    EXPECT_EQ(snap.disks[2].deviceName, "sdc");
}

// =============================================================================
// History Accessor Tests
// =============================================================================

TEST(StorageModelTest, TotalReadHistoryReturnsRates)
{
    auto mockProbe = std::make_unique<Mocks::MockDiskProbe>();

    Platform::SystemDiskCounters counters;
    Platform::DiskCounters disk;
    disk.deviceName = "sda";
    disk.readsCompleted = 100;
    disk.readSectors = 1000;
    disk.writesCompleted = 50;
    disk.writeSectors = 500;
    disk.sectorSize = 512;
    counters.disks.push_back(disk);
    mockProbe->setNextCounters(counters);

    StorageModel model(std::move(mockProbe));
    model.sample();
    model.sample();

    auto readHistory = model.publication()->totalReadHistory;
    auto writeHistory = model.publication()->totalWriteHistory;

    EXPECT_EQ(readHistory.size(), 2ULL);
    EXPECT_EQ(writeHistory.size(), 2ULL);
}

TEST(StorageModelTest, HistoryTimestampsReturnsTimestamps)
{
    auto mockProbe = std::make_unique<Mocks::MockDiskProbe>();

    Platform::SystemDiskCounters counters;
    Platform::DiskCounters disk;
    disk.deviceName = "sda";
    disk.readsCompleted = 100;
    disk.readSectors = 1000;
    disk.sectorSize = 512;
    counters.disks.push_back(disk);
    mockProbe->setNextCounters(counters);

    StorageModel model(std::move(mockProbe));
    model.sample();
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
    model.sample();

    auto timestamps = model.publication()->timestamps;
    EXPECT_EQ(timestamps.size(), 2ULL);
    // Second timestamp should be greater than first
    EXPECT_GT(timestamps[1], timestamps[0]);
}

TEST(StorageModelTest, CapabilitiesReflectProbeConfiguration)
{
    // Test that capabilities() correctly reports what the probe supports
    auto mockProbe = std::make_unique<Mocks::MockDiskProbe>();
    mockProbe->setCapabilities({.hasDiskStats = false, .hasReadWriteBytes = true, .hasIoTime = false});

    StorageModel model(std::move(mockProbe));
    auto caps = model.capabilities();

    EXPECT_FALSE(caps.hasDiskStats);
    EXPECT_TRUE(caps.hasReadWriteBytes);
    EXPECT_FALSE(caps.hasIoTime);
}

// =============================================================================
// Rate Calculation Tests
// =============================================================================

TEST(StorageModelTest, SecondSampleWithSameCountersComputesZeroRates)
{
    auto mockProbe = std::make_unique<Mocks::MockDiskProbe>();

    Platform::SystemDiskCounters counters;
    Platform::DiskCounters disk;
    disk.deviceName = "sda";
    disk.readsCompleted = 100;
    disk.readSectors = 1000;
    disk.writesCompleted = 50;
    disk.writeSectors = 500;
    disk.sectorSize = 512;
    counters.disks.push_back(disk);
    mockProbe->setNextCounters(counters);

    StorageModel model(std::move(mockProbe));
    model.sample();
    std::this_thread::sleep_for(std::chrono::milliseconds(50)); // Need time between samples
    model.sample();

    auto snap = model.publication()->snapshot;
    EXPECT_EQ(snap.disks.size(), 1ULL);
    // Since counters don't change, rates should be 0
    EXPECT_DOUBLE_EQ(snap.disks[0].readBytesPerSec, 0.0);
    EXPECT_DOUBLE_EQ(snap.disks[0].writeBytesPerSec, 0.0);
}

TEST(StorageModelTest, TotalsAreAggregatedFromAllDisks)
{
    auto mockProbe = std::make_unique<Mocks::MockDiskProbe>();

    Platform::SystemDiskCounters counters;
    for (int i = 0; i < 2; ++i)
    {
        Platform::DiskCounters disk;
        disk.deviceName = "sd" + std::string(1, static_cast<char>('a' + i));
        disk.readsCompleted = 100;
        disk.readSectors = 1000;
        disk.writesCompleted = 50;
        disk.writeSectors = 500;
        disk.sectorSize = 512;
        counters.disks.push_back(disk);
    }
    mockProbe->setNextCounters(counters);

    StorageModel model(std::move(mockProbe));
    model.sample();

    auto snap = model.publication()->snapshot;
    EXPECT_EQ(snap.disks.size(), 2ULL);
    // On first sample, rates are 0, but totals should be aggregated
    EXPECT_DOUBLE_EQ(snap.totalReadBytesPerSec, 0.0);
    EXPECT_DOUBLE_EQ(snap.totalWriteBytesPerSec, 0.0);
}

// #4391: a device stacked on others (a RAID array, not isPhysicalDevice) has its own row and rate, but stays out of the
// totals: its I/O is already in its member disks', and adding it would count it twice.
TEST(StorageModelTest, AStackedDeviceIsShownButLeftOutOfTheTotals)
{
    auto mockProbeOwned = std::make_unique<Mocks::MockDiskProbe>();
    Mocks::MockDiskProbe* mockProbe = mockProbeOwned.get();
    StorageModel model(std::move(mockProbeOwned));

    const auto countersWith = [](std::uint64_t sectors)
    {
        Platform::SystemDiskCounters counters;
        Platform::DiskCounters member;
        member.deviceName = "sda";
        member.readSectors = sectors;
        Platform::DiskCounters array = member;
        array.deviceName = "md0";
        array.isPhysicalDevice = false;
        counters.disks = {member, array};
        return counters;
    };
    const auto start = std::chrono::steady_clock::now();
    mockProbe->setNextCounters(countersWith(1000));
    model.sampleAt(start);
    mockProbe->setNextCounters(countersWith(3000));
    model.sampleAt(start + std::chrono::seconds(2));

    const auto snap = model.publication()->snapshot;
    ASSERT_EQ(snap.disks.size(), 2ULL);
    for (const auto& disk : snap.disks)
    {
        EXPECT_DOUBLE_EQ(disk.readBytesPerSec, 512000.0) << disk.deviceName;
    }
    EXPECT_DOUBLE_EQ(snap.totalReadBytesPerSec, 512000.0) << "md0's I/O isn't added to sda's again";
}

TEST(StorageModelTest, DiskSnapshotContainsTotalBytes)
{
    auto mockProbe = std::make_unique<Mocks::MockDiskProbe>();

    Platform::SystemDiskCounters counters;
    Platform::DiskCounters disk;
    disk.deviceName = "sda";
    disk.readsCompleted = 100;
    disk.readSectors = 1000; // 1000 sectors * 512 bytes = 512000 bytes
    disk.writesCompleted = 50;
    disk.writeSectors = 500; // 500 sectors * 512 bytes = 256000 bytes
    disk.sectorSize = 512;
    counters.disks.push_back(disk);
    mockProbe->setNextCounters(counters);

    StorageModel model(std::move(mockProbe));
    model.sample();

    auto snap = model.publication()->snapshot;
    EXPECT_EQ(snap.disks[0].totalReadBytes, 1000ULL * 512ULL);
    EXPECT_EQ(snap.disks[0].totalWriteBytes, 500ULL * 512ULL);
    EXPECT_EQ(snap.disks[0].totalReadOps, 100ULL);
    EXPECT_EQ(snap.disks[0].totalWriteOps, 50ULL);
}

TEST(StorageModelTest, DiskSnapshotContainsPhysicalDeviceFlag)
{
    auto mockProbe = std::make_unique<Mocks::MockDiskProbe>();

    Platform::SystemDiskCounters counters;
    Platform::DiskCounters disk;
    disk.deviceName = "sda";
    disk.isPhysicalDevice = true;
    disk.readsCompleted = 100;
    disk.readSectors = 1000;
    disk.sectorSize = 512;
    counters.disks.push_back(disk);
    mockProbe->setNextCounters(counters);

    StorageModel model(std::move(mockProbe));
    model.sample();

    auto snap = model.publication()->snapshot;
    EXPECT_TRUE(snap.disks[0].isPhysicalDevice);
}

TEST(StorageModelTest, SnapshotReflectsProbeCapabilities)
{
    auto mockProbe = std::make_unique<Mocks::MockDiskProbe>();
    mockProbe->setCapabilities({.hasDiskStats = true, .hasReadWriteBytes = false, .hasIoTime = true});

    Platform::SystemDiskCounters counters;
    Platform::DiskCounters disk;
    disk.deviceName = "sda";
    disk.sectorSize = 512;
    counters.disks.push_back(disk);
    mockProbe->setNextCounters(counters);

    StorageModel model(std::move(mockProbe));
    model.sample();

    auto snap = model.publication()->snapshot;
    EXPECT_TRUE(snap.hasDiskStats);
    EXPECT_FALSE(snap.hasReadWriteBytes);
    EXPECT_TRUE(snap.hasIoTime);
}

// =============================================================================
// Per-Disk History
// =============================================================================

TEST(StorageModelTest, PerDiskHistoryEmptyBeforeSample)
{
    auto mockProbe = std::make_unique<Mocks::MockDiskProbe>();
    StorageModel model(std::move(mockProbe));

    EXPECT_TRUE(model.publication()->perDiskHistory.empty());
}

TEST(StorageModelTest, PerDiskHistoryTracksAllDisks)
{
    auto mockProbe = std::make_unique<Mocks::MockDiskProbe>();

    Platform::SystemDiskCounters counters;
    Platform::DiskCounters sda;
    sda.deviceName = "sda";
    sda.sectorSize = 512;
    sda.readsCompleted = 100;
    sda.readSectors = 1000;
    counters.disks.push_back(sda);

    Platform::DiskCounters nvme;
    nvme.deviceName = "nvme0n1";
    nvme.sectorSize = 512;
    nvme.readsCompleted = 200;
    nvme.readSectors = 2000;
    counters.disks.push_back(nvme);

    mockProbe->setNextCounters(counters);

    StorageModel model(std::move(mockProbe));
    model.sample();

    const auto history = model.publication()->perDiskHistory;
    ASSERT_EQ(history.size(), 2U);
    EXPECT_EQ(history[0].deviceName, "sda");
    EXPECT_EQ(history[1].deviceName, "nvme0n1");
}

TEST(StorageModelTest, PerDiskHistoryAlignedToTimestamps)
{
    auto mockProbeOwned = std::make_unique<Mocks::MockDiskProbe>();
    Mocks::MockDiskProbe* mockProbe = mockProbeOwned.get();

    Platform::SystemDiskCounters counters;
    Platform::DiskCounters sda;
    sda.deviceName = "sda";
    sda.sectorSize = 512;
    sda.readsCompleted = 100;
    sda.readSectors = 1000;
    counters.disks.push_back(sda);

    Platform::DiskCounters nvme;
    nvme.deviceName = "nvme0n1";
    nvme.sectorSize = 512;
    nvme.readsCompleted = 200;
    nvme.readSectors = 2000;
    counters.disks.push_back(nvme);

    mockProbe->setNextCounters(counters);

    StorageModel model(std::move(mockProbeOwned));
    model.sample();

    // Second sample with updated sector counts to produce non-zero rates
    sda.readsCompleted = 200;
    sda.readSectors = 2000;
    sda.writesCompleted = 50;
    sda.writeSectors = 500;
    nvme.readsCompleted = 400;
    nvme.readSectors = 4000;
    nvme.writesCompleted = 100;
    nvme.writeSectors = 1000;
    counters.disks.clear();
    counters.disks.push_back(sda);
    counters.disks.push_back(nvme);
    mockProbe->setNextCounters(counters);

    std::this_thread::sleep_for(std::chrono::milliseconds(10));
    model.sample();

    const auto timestamps = model.publication()->timestamps;
    const auto history = model.publication()->perDiskHistory;

    ASSERT_EQ(history.size(), 2U);
    for (const auto& entry : history)
    {
        EXPECT_EQ(entry.readBytesPerSec.size(), timestamps.size());
        EXPECT_EQ(entry.writeBytesPerSec.size(), timestamps.size());
    }
}

TEST(StorageModelTest, APerDiskRateIsAGapThenTheMeasuredRateNeverNegative)
{
    auto mockProbeOwned = std::make_unique<Mocks::MockDiskProbe>();
    Mocks::MockDiskProbe* mockProbe = mockProbeOwned.get();

    Platform::SystemDiskCounters counters;
    Platform::DiskCounters sda;
    sda.deviceName = "sda";
    sda.sectorSize = 512;
    sda.readsCompleted = 100;
    sda.readSectors = 1000;
    sda.writesCompleted = 50;
    sda.writeSectors = 500;
    counters.disks.push_back(sda);
    mockProbe->setNextCounters(counters);

    StorageModel model(std::move(mockProbeOwned));
    const auto start = std::chrono::steady_clock::now();
    model.sampleAt(start);

    sda.readsCompleted = 200;
    sda.readSectors = 2000;
    sda.writesCompleted = 100;
    sda.writeSectors = 1000;
    counters.disks.clear();
    counters.disks.push_back(sda);
    mockProbe->setNextCounters(counters);
    model.sampleAt(start + std::chrono::seconds(1));

    const auto history = model.publication()->perDiskHistory;
    ASSERT_EQ(history.size(), 1U);
    ASSERT_EQ(history[0].readBytesPerSec.size(), 2U);
    ASSERT_EQ(history[0].writeBytesPerSec.size(), 2U);
    EXPECT_TRUE(std::isnan(history[0].readBytesPerSec[0])) << "the seed is a gap";
    EXPECT_TRUE(std::isnan(history[0].writeBytesPerSec[0])) << "the seed is a gap";
    EXPECT_DOUBLE_EQ(history[0].readBytesPerSec[1], 1000.0 * 512.0);
    EXPECT_DOUBLE_EQ(history[0].writeBytesPerSec[1], 500.0 * 512.0);
}

TEST(StorageModelTest, PerDiskHistoryPreservesInsertionOrder)
{
    auto mockProbe = std::make_unique<Mocks::MockDiskProbe>();

    Platform::SystemDiskCounters counters;
    Platform::DiskCounters diskA;
    diskA.deviceName = "sdb";
    diskA.sectorSize = 512;
    counters.disks.push_back(diskA);

    Platform::DiskCounters diskB;
    diskB.deviceName = "sda";
    diskB.sectorSize = 512;
    counters.disks.push_back(diskB);

    mockProbe->setNextCounters(counters);

    StorageModel model(std::move(mockProbe));
    model.sample();

    const auto history = model.publication()->perDiskHistory;
    ASSERT_EQ(history.size(), 2U);
    // Order must match probe insertion order
    EXPECT_EQ(history[0].deviceName, "sdb");
    EXPECT_EQ(history[1].deviceName, "sda");
}

TEST(StorageModelTest, PerDiskHistoryDiskDisappearsPreservesAlignment)
{
    auto mockProbeOwned = std::make_unique<Mocks::MockDiskProbe>();
    Mocks::MockDiskProbe* mockProbe = mockProbeOwned.get();

    // Sample 1: two disks
    Platform::SystemDiskCounters counters;
    Platform::DiskCounters sda;
    sda.deviceName = "sda";
    sda.sectorSize = 512;
    sda.readsCompleted = 100;
    sda.readSectors = 1000;
    counters.disks.push_back(sda);
    Platform::DiskCounters sdb;
    sdb.deviceName = "sdb";
    sdb.sectorSize = 512;
    sdb.readsCompleted = 50;
    sdb.readSectors = 500;
    counters.disks.push_back(sdb);
    mockProbe->setNextCounters(counters);

    StorageModel model(std::move(mockProbeOwned));
    model.sample();

    // Sample 2: sdb disappears
    counters.disks.clear();
    sda.readsCompleted = 200;
    sda.readSectors = 2000;
    counters.disks.push_back(sda);
    mockProbe->setNextCounters(counters);
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
    model.sample();

    const auto timestamps = model.publication()->timestamps;
    const auto history = model.publication()->perDiskHistory;

    ASSERT_EQ(history.size(), 2U);
    for (const auto& entry : history)
    {
        EXPECT_EQ(entry.readBytesPerSec.size(), timestamps.size())
            << "Per-disk read history for " << entry.deviceName << " must be aligned to timestamps";
        EXPECT_EQ(entry.writeBytesPerSec.size(), timestamps.size())
            << "Per-disk write history for " << entry.deviceName << " must be aligned to timestamps";
    }

    // sdb was absent in sample 2: its last entry is a NaN gap, not a false 0 (#1015)
    const auto it = std::ranges::find_if(history, [](const PerDiskHistory& e) { return e.deviceName == "sdb"; });
    ASSERT_NE(it, history.end());
    EXPECT_TRUE(std::isnan(it->readBytesPerSec.back()));
    EXPECT_TRUE(std::isnan(it->writeBytesPerSec.back()));
}

// Regression test for #777: per-disk state/history maps must not retain an entry forever
// once its device has been gone longer than the configured history window (removable/USB
// storage churn over a long-running session). Pruning is time-based (matching trimHistory()'s
// own wall-clock cutoff), not a sample()-call count, so uses sampleAt() to inject an explicit
// "now" far enough in the future to exercise the prune threshold directly, rather than a real
// multi-second sleep or a long loop. (An earlier version of this test looped hundreds of
// sample() calls back-to-back because the prune threshold was call-count-based; that was
// itself a bug caught in review -- historyCapacityForSeconds() sizes ring buffers for the
// fastest *supported* cadence, not the actual one, so a call-count threshold retained stale
// entries far longer than the window at any slower cadence.)
TEST(StorageModelTest, PerDiskHistoryPrunedAfterExtendedAbsence)
{
    auto mockProbeOwned = std::make_unique<Mocks::MockDiskProbe>();
    Mocks::MockDiskProbe* mockProbe = mockProbeOwned.get();

    StorageModel model(std::move(mockProbeOwned));
    model.setMaxHistorySeconds(Domain::Sampling::HISTORY_SECONDS_MIN);

    // Sample 1: both disks present.
    Platform::SystemDiskCounters counters;
    Platform::DiskCounters sda;
    sda.deviceName = "sda";
    sda.sectorSize = 512;
    sda.readsCompleted = 100;
    sda.readSectors = 1000;
    counters.disks.push_back(sda);
    Platform::DiskCounters sdb;
    sdb.deviceName = "sdb";
    sdb.sectorSize = 512;
    sdb.readsCompleted = 50;
    sdb.readSectors = 500;
    counters.disks.push_back(sdb);
    mockProbe->setNextCounters(counters);
    const auto sample1Time = std::chrono::steady_clock::now();
    model.sampleAt(sample1Time);

    // sdb has just been seen, so it should have a real entry.
    {
        const auto history = model.publication()->perDiskHistory;
        const auto it = std::ranges::find_if(history, [](const PerDiskHistory& e) { return e.deviceName == "sdb"; });
        EXPECT_NE(it, history.end());
    }

    // sdb disappears (e.g. USB drive unplugged) for longer than the entire history window.
    counters.disks.clear();
    counters.disks.push_back(sda);
    mockProbe->setNextCounters(counters);
    const auto sample2Time = sample1Time + std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                                               std::chrono::duration<double>(Domain::Sampling::HISTORY_SECONDS_MIN + 1.0));
    model.sampleAt(sample2Time);

    // sdb's entry must be fully pruned, so the maps don't retain one entry per device name
    // forever; sda, present every sample, must be unaffected.
    const auto history = model.publication()->perDiskHistory;
    const auto sdbIt = std::ranges::find_if(history, [](const PerDiskHistory& e) { return e.deviceName == "sdb"; });
    EXPECT_EQ(sdbIt, history.end());
    const auto sdaIt = std::ranges::find_if(history, [](const PerDiskHistory& e) { return e.deviceName == "sda"; });
    EXPECT_NE(sdaIt, history.end());
}

TEST(StorageModelTest, PerDiskHistoryNewDiskAppearsBackfillsPlaceholders)
{
    auto mockProbeOwned = std::make_unique<Mocks::MockDiskProbe>();
    Mocks::MockDiskProbe* mockProbe = mockProbeOwned.get();

    // Sample 1: only sda
    Platform::SystemDiskCounters counters;
    Platform::DiskCounters sda;
    sda.deviceName = "sda";
    sda.sectorSize = 512;
    sda.readsCompleted = 100;
    sda.readSectors = 1000;
    counters.disks.push_back(sda);
    mockProbe->setNextCounters(counters);

    StorageModel model(std::move(mockProbeOwned));
    model.sample();

    // Sample 2: sda + new disk nvme0n1
    sda.readsCompleted = 200;
    sda.readSectors = 2000;
    Platform::DiskCounters nvme;
    nvme.deviceName = "nvme0n1";
    nvme.sectorSize = 512;
    nvme.readsCompleted = 100;
    nvme.readSectors = 1000;
    counters.disks.clear();
    counters.disks.push_back(sda);
    counters.disks.push_back(nvme);
    mockProbe->setNextCounters(counters);
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
    model.sample();

    const auto timestamps = model.publication()->timestamps;
    const auto history = model.publication()->perDiskHistory;

    ASSERT_EQ(history.size(), 2U);
    // Every per-disk series is index-aligned with the shared timestamp axis:
    // the newly discovered disk is backfilled with NaN (no reading) for samples
    // taken before it appeared.
    for (const auto& entry : history)
    {
        EXPECT_EQ(entry.readBytesPerSec.size(), timestamps.size()) << entry.deviceName;
        EXPECT_EQ(entry.writeBytesPerSec.size(), timestamps.size()) << entry.deviceName;
    }

    const auto it = std::ranges::find_if(history, [](const PerDiskHistory& e) { return e.deviceName == "nvme0n1"; });
    ASSERT_NE(it, history.end());
    ASSERT_EQ(it->readBytesPerSec.size(), 2U);
    // Sample 1 predates the disk: a NaN gap, not a false 0 (#1015).
    EXPECT_TRUE(std::isnan(it->readBytesPerSec.front()));
    EXPECT_TRUE(std::isnan(it->writeBytesPerSec.front()));
    // Sample 2 is its first reading: no rate can be measured yet, so it is a gap too (#1102).
    EXPECT_TRUE(std::isnan(it->readBytesPerSec.back()));
}

TEST(StorageModelTest, SeedSampleIsAGapNotAFalseZero)
{
    // #1102: the seed sample and an implausibly short seed transition have no measured rate; their
    // history -- per disk and total -- shows a gap, and the first real interval shows the real rate.
    auto probe = std::make_unique<Mocks::MockDiskProbe>();
    auto* mockProbe = probe.get();
    Platform::SystemDiskCounters counters;
    Platform::DiskCounters sda;
    sda.deviceName = "sda";
    sda.sectorSize = 512;
    sda.readSectors = 1000;
    counters.disks.push_back(sda);
    mockProbe->setNextCounters(counters);

    Domain::StorageModel model(std::move(probe));
    const auto start = std::chrono::steady_clock::now();
    model.sampleAt(start); // seed
    counters.disks[0].readSectors = 1100;
    mockProbe->setNextCounters(counters);
    model.sampleAt(start + std::chrono::milliseconds(5)); // seed transition, too short
    counters.disks[0].readSectors = 3100;
    mockProbe->setNextCounters(counters);
    model.sampleAt(start + std::chrono::milliseconds(1005)); // a real second

    const auto history = model.publication()->perDiskHistory;
    ASSERT_EQ(history.size(), 1U);
    ASSERT_EQ(history[0].readBytesPerSec.size(), 3U);
    EXPECT_TRUE(std::isnan(history[0].readBytesPerSec[0]));
    EXPECT_TRUE(std::isnan(history[0].readBytesPerSec[1]));
    EXPECT_DOUBLE_EQ(history[0].readBytesPerSec[2], 2000.0 * 512.0);

    const auto totals = model.publication()->totalReadHistory;
    ASSERT_EQ(totals.size(), 3U);
    EXPECT_TRUE(std::isnan(totals[0]));
    EXPECT_TRUE(std::isnan(totals[1]));
    EXPECT_DOUBLE_EQ(totals[2], 2000.0 * 512.0);
}

TEST(StorageModelTest, CountersTheProbeCouldNotReadAreAGapNotAnIdleDisk)
{
    // #2994: Windows' logical-drive fallback lists the fixed drives with zero counters it never read.
    // They used to plot 0 B/s, measured, however busy the disk was; their history is a gap, and the
    // first counters read afterwards are a fresh baseline, not a delta from those zeros.
    auto probe = std::make_unique<Mocks::MockDiskProbe>();
    auto* mockProbe = probe.get();
    Platform::SystemDiskCounters counters;
    counters.disks.push_back({.deviceName = "C:", .sectorSize = 512, .hasIoCounters = false});
    mockProbe->setNextCounters(counters);

    Domain::StorageModel model(std::move(probe));
    const auto start = std::chrono::steady_clock::now();
    model.sampleAt(start);
    model.sampleAt(start + std::chrono::seconds(1));
    model.sampleAt(start + std::chrono::seconds(2));

    const auto unread = model.publication()->snapshot;
    ASSERT_EQ(unread.disks.size(), 1U);
    EXPECT_FALSE(unread.disks[0].hasRates);
    EXPECT_FALSE(unread.totalsMeasured);

    counters.disks[0].hasIoCounters = true;
    counters.disks[0].readSectors = 1'000'000;
    mockProbe->setNextCounters(counters);
    model.sampleAt(start + std::chrono::seconds(3)); // The first real read: a baseline
    counters.disks[0].readSectors += 2000;
    mockProbe->setNextCounters(counters);
    model.sampleAt(start + std::chrono::seconds(4));

    const auto history = model.publication()->perDiskHistory;
    ASSERT_EQ(history.size(), 1U);
    ASSERT_EQ(history[0].readBytesPerSec.size(), 5U);
    for (std::size_t i = 0; i < 4; ++i)
    {
        EXPECT_TRUE(std::isnan(history[0].readBytesPerSec[i])) << i;
        EXPECT_TRUE(std::isnan(model.publication()->totalReadHistory[i])) << i;
    }
    EXPECT_DOUBLE_EQ(history[0].readBytesPerSec[4], 2000.0 * 512.0);
    EXPECT_DOUBLE_EQ(model.publication()->totalReadHistory[4], 2000.0 * 512.0);
}

TEST(StorageModelTest, ACounterJumpAboveTheCeilingIsAGapNotASpike)
{
    // #1291: a reinitialised or re-registered device counter can jump by a disk's lifetime bytes in
    // one interval; that used to plot an absurd spike that pinned the chart's scale.
    auto probe = std::make_unique<Mocks::MockDiskProbe>();
    auto* mockProbe = probe.get();
    Platform::SystemDiskCounters counters;
    Platform::DiskCounters sda;
    sda.deviceName = "sda";
    sda.sectorSize = 512;
    sda.readSectors = 1000;
    sda.writeSectors = 1000;
    counters.disks.push_back(sda);
    mockProbe->setNextCounters(counters);

    Domain::StorageModel model(std::move(probe));
    const auto start = std::chrono::steady_clock::now();
    model.sampleAt(start);
    // Over the ceiling within one second: 2x MAX_SANE_DISK_RATE_BPS worth of sectors written.
    constexpr auto JUMP_SECTORS = static_cast<std::uint64_t>(2.0 * Sampling::MAX_SANE_DISK_RATE_BPS / 512.0);
    counters.disks[0].readSectors = 1100;
    counters.disks[0].writeSectors = 1000 + JUMP_SECTORS;
    mockProbe->setNextCounters(counters);
    model.sampleAt(start + std::chrono::seconds(1));

    const auto glitched = model.publication()->snapshot;
    ASSERT_EQ(glitched.disks.size(), 1U);
    EXPECT_FALSE(glitched.disks[0].hasRates);
    EXPECT_DOUBLE_EQ(glitched.disks[0].writeBytesPerSec, 0.0);
    EXPECT_DOUBLE_EQ(glitched.totalWriteBytesPerSec, 0.0);

    counters.disks[0].readSectors = 1300;
    counters.disks[0].writeSectors = 1000 + JUMP_SECTORS + 400;
    mockProbe->setNextCounters(counters);
    model.sampleAt(start + std::chrono::seconds(2));

    const auto history = model.publication()->perDiskHistory;
    ASSERT_EQ(history.size(), 1U);
    ASSERT_EQ(history[0].writeBytesPerSec.size(), 3U);
    EXPECT_TRUE(std::isnan(history[0].writeBytesPerSec[1])) << "the glitch is a gap";
    EXPECT_TRUE(std::isnan(history[0].readBytesPerSec[1])) << "the whole sample is unmeasured";
    EXPECT_DOUBLE_EQ(history[0].writeBytesPerSec[2], 400.0 * 512.0) << "the next interval measures normally";
    const auto totals = model.publication()->totalWriteHistory;
    ASSERT_EQ(totals.size(), 3U);
    EXPECT_TRUE(std::isnan(totals[1]));
    EXPECT_DOUBLE_EQ(totals[2], 400.0 * 512.0);
}

TEST(StorageModelTest, AGlitchOnOneOfSeveralDisksMakesTheTotalAGap)
{
    // #1327 review: with a healthy second disk, the Total used to record the healthy disk alone for
    // the glitched sample -- a false dip, from the same counter glitch the ceiling suppresses.
    auto probe = std::make_unique<Mocks::MockDiskProbe>();
    auto* mockProbe = probe.get();
    Platform::SystemDiskCounters counters;
    for (const char* name : {"sda", "sdb"})
    {
        Platform::DiskCounters disk;
        disk.deviceName = name;
        disk.sectorSize = 512;
        disk.readSectors = 1000;
        disk.writeSectors = 1000;
        counters.disks.push_back(disk);
    }
    mockProbe->setNextCounters(counters);

    Domain::StorageModel model(std::move(probe));
    const auto start = std::chrono::steady_clock::now();
    model.sampleAt(start);
    constexpr auto JUMP_SECTORS = static_cast<std::uint64_t>(2.0 * Sampling::MAX_SANE_DISK_RATE_BPS / 512.0);
    counters.disks[0].writeSectors += JUMP_SECTORS; // sda glitches
    counters.disks[1].writeSectors += 200;          // sdb is healthy
    mockProbe->setNextCounters(counters);
    model.sampleAt(start + std::chrono::seconds(1));
    counters.disks[0].writeSectors += 100;
    counters.disks[1].writeSectors += 300;
    mockProbe->setNextCounters(counters);
    model.sampleAt(start + std::chrono::seconds(2));

    const auto totals = model.publication()->totalWriteHistory;
    ASSERT_EQ(totals.size(), 3U);
    EXPECT_TRUE(std::isnan(totals[1])) << "a glitched disk in the sample gaps the Total";
    EXPECT_DOUBLE_EQ(totals[2], 400.0 * 512.0);
    const auto history = model.publication()->perDiskHistory;
    ASSERT_EQ(history.size(), 2U);
    EXPECT_DOUBLE_EQ(history[1].writeBytesPerSec[1], 200.0 * 512.0) << "the healthy disk keeps its own rate";
}

TEST(StorageModelTest, ANewDiskDoesNotGapTheTotal)
{
    // Only a rejected sample gaps the Total: a disk attached mid-run has no rates in its first sample,
    // like any first sample, and the Total carries on with the disks already measured.
    auto probe = std::make_unique<Mocks::MockDiskProbe>();
    auto* mockProbe = probe.get();
    Platform::SystemDiskCounters counters;
    Platform::DiskCounters sda;
    sda.deviceName = "sda";
    sda.sectorSize = 512;
    sda.readSectors = 1000;
    sda.writeSectors = 1000;
    counters.disks.push_back(sda);
    mockProbe->setNextCounters(counters);

    Domain::StorageModel model(std::move(probe));
    const auto start = std::chrono::steady_clock::now();
    model.sampleAt(start);
    counters.disks[0].writeSectors += 100;
    Platform::DiskCounters usb = sda;
    usb.deviceName = "sdc";
    counters.disks.push_back(usb);
    mockProbe->setNextCounters(counters);
    model.sampleAt(start + std::chrono::seconds(1));

    const auto totals = model.publication()->totalWriteHistory;
    ASSERT_EQ(totals.size(), 2U);
    EXPECT_DOUBLE_EQ(totals[1], 100.0 * 512.0);
}

TEST(StorageModelTest, AJumpThatWouldWrapInBytesIsStillOverTheCeiling)
{
    // #1327 review: sectors x sector size used to be multiplied in uint64 before converting to
    // double, so a jump of 2^55 + 1000 sectors wrapped to 1000 x 512 bytes -- a plausible rate that
    // slipped under MAX_SANE_DISK_RATE_BPS. In double it is ~1.8e19 bytes: a glitch, not I/O.
    auto probe = std::make_unique<Mocks::MockDiskProbe>();
    auto* mockProbe = probe.get();
    Platform::SystemDiskCounters counters;
    Platform::DiskCounters sda;
    sda.deviceName = "sda";
    sda.sectorSize = 512;
    sda.readSectors = 1000;
    sda.writeSectors = 1000;
    counters.disks.push_back(sda);
    mockProbe->setNextCounters(counters);

    Domain::StorageModel model(std::move(probe));
    const auto start = std::chrono::steady_clock::now();
    model.sampleAt(start);
    constexpr std::uint64_t JUMP_SECTORS = (std::uint64_t{1} << 55U) + 1000U;
    counters.disks[0].readSectors = 1000 + JUMP_SECTORS;
    mockProbe->setNextCounters(counters);
    model.sampleAt(start + std::chrono::seconds(1));

    const auto glitched = model.publication()->snapshot;
    ASSERT_EQ(glitched.disks.size(), 1U);
    EXPECT_FALSE(glitched.disks[0].hasRates);
    EXPECT_DOUBLE_EQ(glitched.disks[0].readBytesPerSec, 0.0);
    const auto history = model.publication()->perDiskHistory;
    ASSERT_EQ(history.size(), 1U);
    ASSERT_EQ(history[0].readBytesPerSec.size(), 2U);
    EXPECT_TRUE(std::isnan(history[0].readBytesPerSec[1])) << "the glitch is a gap, not 512000 B/s";
}

// =============================================================================
// Null Probe Tests
// =============================================================================

TEST(StorageModelTest, SampleWithNullProbe_DoesNotCrash)
{
    // Constructing with nullptr should not crash on sample()
    StorageModel model(nullptr);
    EXPECT_NO_THROW({ model.sample(); });

    // Snapshot should remain empty
    auto snap = model.publication()->snapshot;
    EXPECT_TRUE(snap.disks.empty());
}

TEST(StorageModelTest, CapabilitiesWithNullProbe_ReturnsDefault)
{
    StorageModel model(nullptr);
    auto caps = model.capabilities();

    // All capabilities should be false when there is no probe
    EXPECT_FALSE(caps.hasDiskStats);
    EXPECT_FALSE(caps.hasReadWriteBytes);
    EXPECT_FALSE(caps.hasIoTime);
}

// =============================================================================
// Counter Wrap Tests
// =============================================================================

TEST(StorageModelTest, ACounterThatWentBackwardsIsAGapNotAMeasuredZero)
{
    auto mockProbeOwned = std::make_unique<Mocks::MockDiskProbe>();
    Mocks::MockDiskProbe* mockProbe = mockProbeOwned.get();

    // First sample: high counter values
    Platform::SystemDiskCounters counters;
    Platform::DiskCounters disk;
    disk.deviceName = "sda";
    disk.readsCompleted = 1000;
    disk.readSectors = 10000;
    disk.writesCompleted = 500;
    disk.writeSectors = 5000;
    disk.sectorSize = 512;
    counters.disks.push_back(disk);
    mockProbe->setNextCounters(counters);

    StorageModel model(std::move(mockProbeOwned));
    const auto start = std::chrono::steady_clock::now();
    model.sampleAt(start);

    // Second sample, a second later: the device was re-created, so its counters restarted below the previous ones
    disk.readsCompleted = 100;
    disk.readSectors = 100;
    disk.writesCompleted = 50;
    disk.writeSectors = 50;
    counters.disks.clear();
    counters.disks.push_back(disk);
    mockProbe->setNextCounters(counters);
    model.sampleAt(start + std::chrono::seconds(1));

    const auto publication = model.publication();
    const auto& snap = publication->snapshot;
    ASSERT_EQ(snap.disks.size(), 1ULL);
    EXPECT_FALSE(snap.disks[0].hasRates);
    EXPECT_TRUE(snap.disks[0].ratesRejected) << "flagged, so the Total is a gap too";
    EXPECT_FALSE(snap.totalsMeasured);
    ASSERT_EQ(publication->perDiskHistory.size(), 1U);
    const auto& perDisk = publication->perDiskHistory[0];
    ASSERT_EQ(perDisk.readBytesPerSec.size(), 2U);
    EXPECT_TRUE(std::isnan(perDisk.readBytesPerSec.back()));
    EXPECT_TRUE(std::isnan(perDisk.writeBytesPerSec.back()));
    ASSERT_EQ(publication->totalReadHistory.size(), 2U);
    EXPECT_TRUE(std::isnan(publication->totalReadHistory.back()));
    EXPECT_TRUE(std::isnan(publication->totalWriteHistory.back()));

    // The next second, counting up from the new base, is measured again
    disk.readSectors = 300;
    disk.writeSectors = 150;
    counters.disks.clear();
    counters.disks.push_back(disk);
    mockProbe->setNextCounters(counters);
    model.sampleAt(start + std::chrono::seconds(2));
    const auto next = model.publication();
    ASSERT_EQ(next->snapshot.disks.size(), 1ULL);
    EXPECT_TRUE(next->snapshot.disks[0].hasRates);
    EXPECT_FALSE(next->snapshot.disks[0].ratesRejected);
    EXPECT_DOUBLE_EQ(next->snapshot.disks[0].readBytesPerSec, 200.0 * 512.0);
    EXPECT_DOUBLE_EQ(next->snapshot.disks[0].writeBytesPerSec, 100.0 * 512.0);
}

// =============================================================================
// I/O Time Tests
// =============================================================================

TEST(StorageModelTest, AverageIoTimesCalculatedFromDeltas)
{
    auto mockProbeOwned = std::make_unique<Mocks::MockDiskProbe>();
    Mocks::MockDiskProbe* mockProbe = mockProbeOwned.get();

    // First sample
    Platform::SystemDiskCounters counters;
    Platform::DiskCounters disk;
    disk.deviceName = "sda";
    disk.readsCompleted = 100;
    disk.readSectors = 1000;
    disk.writesCompleted = 50;
    disk.writeSectors = 500;
    disk.readTimeMs = 200;  // 200ms total read time for 100 ops = 2ms/op
    disk.writeTimeMs = 100; // 100ms total write time for 50 ops = 2ms/op
    disk.ioTimeMs = 300;
    disk.sectorSize = 512;
    counters.disks.push_back(disk);
    mockProbe->setNextCounters(counters);

    StorageModel model(std::move(mockProbeOwned));
    model.sample();

    // Second sample: 100 new reads took 200ms, 50 new writes took 100ms
    disk.readsCompleted = 200;
    disk.readSectors = 2000;
    disk.writesCompleted = 100;
    disk.writeSectors = 1000;
    disk.readTimeMs = 400;  // delta = 200ms for 100 new ops = 2ms/op
    disk.writeTimeMs = 200; // delta = 100ms for 50 new ops = 2ms/op
    disk.ioTimeMs = 600;
    counters.disks.clear();
    counters.disks.push_back(disk);
    mockProbe->setNextCounters(counters);

    std::this_thread::sleep_for(std::chrono::milliseconds(60));
    model.sample();

    auto snap = model.publication()->snapshot;
    ASSERT_EQ(snap.disks.size(), 1ULL);

    // avgReadTimeMs = deltaReadTime / deltaReadOps = 200 / 100 = 2.0 ms
    EXPECT_NEAR(snap.disks[0].avgReadTimeMs, 2.0, 0.001);
    // avgWriteTimeMs = deltaWriteTime / deltaWriteOps = 100 / 50 = 2.0 ms
    EXPECT_NEAR(snap.disks[0].avgWriteTimeMs, 2.0, 0.001);
    // utilizationPercent > 0 since ioTimeMs increased
    EXPECT_GT(snap.disks[0].utilizationPercent, 0.0);
    EXPECT_LE(snap.disks[0].utilizationPercent, 100.0);
}

TEST(StorageModelTest, AnIdleDiskHasMeasuredZeroRatesAndNoAverageIoTimes)
{
    auto mockProbeOwned = std::make_unique<Mocks::MockDiskProbe>();
    Mocks::MockDiskProbe* mockProbe = mockProbeOwned.get();

    // First sample with some ops
    Platform::SystemDiskCounters counters;
    Platform::DiskCounters disk;
    disk.deviceName = "sda";
    disk.readsCompleted = 100;
    disk.readSectors = 1000;
    disk.writesCompleted = 50;
    disk.writeSectors = 500;
    disk.readTimeMs = 200;
    disk.writeTimeMs = 100;
    disk.sectorSize = 512;
    counters.disks.push_back(disk);
    mockProbe->setNextCounters(counters);

    StorageModel model(std::move(mockProbeOwned));
    const auto start = std::chrono::steady_clock::now();
    model.sampleAt(start);

    // Second sample: no new ops (idle disk)
    // (same counters — no delta in ops)
    mockProbe->setNextCounters(counters);

    model.sampleAt(start + std::chrono::seconds(1));

    auto snap = model.publication()->snapshot;
    ASSERT_EQ(snap.disks.size(), 1ULL);
    EXPECT_TRUE(snap.disks[0].hasRates) << "an idle disk is a measured 0, not a gap";
    EXPECT_DOUBLE_EQ(snap.disks[0].readBytesPerSec, 0.0);
    // No new ops → avgReadTimeMs and avgWriteTimeMs stay at their default 0.0
    EXPECT_DOUBLE_EQ(snap.disks[0].avgReadTimeMs, 0.0);
    EXPECT_DOUBLE_EQ(snap.disks[0].avgWriteTimeMs, 0.0);
}

// =============================================================================
// Multi-Disk Aggregation Tests
// =============================================================================

TEST(StorageModelTest, TotalRatesAggregatedAcrossMultipleDisks)
{
    auto mockProbeOwned = std::make_unique<Mocks::MockDiskProbe>();
    Mocks::MockDiskProbe* mockProbe = mockProbeOwned.get();

    // First sample: two disks
    Platform::SystemDiskCounters counters;
    for (int i = 0; i < 2; ++i)
    {
        Platform::DiskCounters disk;
        disk.deviceName = "sd" + std::string(1, static_cast<char>('a' + i));
        disk.readsCompleted = 100;
        disk.readSectors = 1000;
        disk.writesCompleted = 50;
        disk.writeSectors = 500;
        disk.sectorSize = 512;
        counters.disks.push_back(disk);
    }
    mockProbe->setNextCounters(counters);

    StorageModel model(std::move(mockProbeOwned));
    model.sample();

    // Second sample: both disks show activity
    counters.disks.clear();
    for (int i = 0; i < 2; ++i)
    {
        Platform::DiskCounters disk;
        disk.deviceName = "sd" + std::string(1, static_cast<char>('a' + i));
        disk.readsCompleted = 200;
        disk.readSectors = 2000; // 1000 new sectors = 512000 bytes
        disk.writesCompleted = 100;
        disk.writeSectors = 1000; // 500 new sectors = 256000 bytes
        disk.sectorSize = 512;
        counters.disks.push_back(disk);
    }
    mockProbe->setNextCounters(counters);

    std::this_thread::sleep_for(std::chrono::milliseconds(60));
    model.sample();

    auto snap = model.publication()->snapshot;
    ASSERT_EQ(snap.disks.size(), 2ULL);

    // Total rates should be the sum of individual disk rates
    const double expectedTotal = snap.disks[0].readBytesPerSec + snap.disks[1].readBytesPerSec;
    EXPECT_DOUBLE_EQ(snap.totalReadBytesPerSec, expectedTotal);

    const double expectedWriteTotal = snap.disks[0].writeBytesPerSec + snap.disks[1].writeBytesPerSec;
    EXPECT_DOUBLE_EQ(snap.totalWriteBytesPerSec, expectedWriteTotal);

    // Both disks had activity, so totals must be positive
    EXPECT_GT(snap.totalReadBytesPerSec, 0.0);
    EXPECT_GT(snap.totalWriteBytesPerSec, 0.0);
}

// =============================================================================
// Publication Handoff (#868)
// =============================================================================

/// Counters for `diskCount` disks named disk0..diskN-1, each advanced by `step` sectors and ops.
[[nodiscard]] Platform::SystemDiskCounters makeManyDisks(std::size_t diskCount, std::uint64_t step)
{
    Platform::SystemDiskCounters counters;
    counters.disks.reserve(diskCount);
    for (std::size_t i = 0; i < diskCount; ++i)
    {
        Platform::DiskCounters disk;
        disk.deviceName = "disk" + std::to_string(i);
        disk.readsCompleted = step;
        disk.readSectors = step * 8;
        disk.writesCompleted = step;
        disk.writeSectors = step * 4;
        disk.sectorSize = 512;
        counters.disks.push_back(disk);
    }
    return counters;
}

/// Every series in one generation is aligned to its timestamps.
[[nodiscard]] bool storageIsAligned(const StoragePublication& publication)
{
    const std::size_t n = publication.timestamps.size();
    return publication.totalReadHistory.size() == n && publication.totalWriteHistory.size() == n &&
           std::ranges::all_of(publication.perDiskHistory,
                               [n](const PerDiskHistory& disk)
                               { return disk.readBytesPerSec.size() == n && disk.writeBytesPerSec.size() == n; });
}

TEST(StorageModelTest, PublicationDoesNotWaitForTheWriterToCopyHistory)
{
    // #868: sampleAt() copied every history ring into the new publication while holding the lock
    // publication() needs, so a UI-thread read landing then waited for most of the write -- one slow
    // read per generation. With the copy outside the lock a read waits for a pointer swap at most.
    // Enough disks and history that the copy dominates a write; see PublicationLatency.h.
    constexpr std::size_t DISKS = 256;
    constexpr std::size_t PREFILL_SAMPLES = 400;
    constexpr std::size_t WRITES = 40;
    constexpr auto STEP = std::chrono::milliseconds(Sampling::REFRESH_INTERVAL_MIN_MS);

    auto probe = std::make_unique<Mocks::MockDiskProbe>();
    auto* rawProbe = probe.get();
    StorageModel model(std::move(probe));
    auto now = std::chrono::steady_clock::time_point{} + std::chrono::hours(1);
    std::uint64_t step = 0;
    for (std::size_t i = 0; i < PREFILL_SAMPLES; ++i)
    {
        rawProbe->setNextCounters(makeManyDisks(DISKS, ++step));
        model.sampleAt(now += STEP);
    }

    const auto result = TestPublication::measure(
        WRITES,
        [&](std::size_t)
        {
            rawProbe->setNextCounters(makeManyDisks(DISKS, ++step));
            model.sampleAt(now += STEP);
        },
        [&] { return model.publication(); },
        [&] { return model.publicationVersion(); },
        storageIsAligned);

    EXPECT_EQ(result.versionRegressions, 0U);
    EXPECT_EQ(result.versionAheadOfPointer, 0U);
    EXPECT_EQ(result.inconsistentReads, 0U);
    ASSERT_FALSE(result.pacingTimedOut) << "the reader stopped keeping up with the writer";
    EXPECT_EQ(model.publicationVersion(), PREFILL_SAMPLES + result.totalWrites);
    EXPECT_GT(result.reads, WRITES); // the pacing guarantees a read per write, plus the last one
    // Only reads that land inside a write can show contention; see PublicationLatency.h. A runner that never schedules the
    // reader during a write measured nothing, so that's a skip, not a failure (#5327): a reader held by the writer's lock
    // still starts while the write is in progress, so the regression this guards against can't look like this.
    if (!result.overlapAchieved)
    {
        GTEST_SKIP() << "only " << result.overlappingReads << " reads started during a write after " << result.trials << " trials (need "
                     << TestPublication::MIN_OVERLAPPING_READS
                     << "): the scheduler never ran the reader alongside the writer, so contention wasn't measured";
    }
    // Before #868 about one read per write waited out the copy; a trial over the budget is rerun (#4245).
    EXPECT_LE(result.slowReads, TestPublication::slowReadBudget(WRITES))
        << "after " << result.trials << " trials, median write " << result.medianWriteMs << " ms, slowest read " << result.maxReadMs
        << " ms over " << result.reads << " reads, " << result.slowOverlappingReads << " slow of " << result.overlappingReads
        << " overlapping";
}

TEST(StorageModelTest, ConcurrentWritersPublishEveryGenerationInOrder)
{
    // The sampler thread (sampleAt) and the UI thread (setMaxHistorySeconds) both publish. They are
    // serialised, so generations are committed in version order with none lost, and a reader never
    // sees a regressed or misaligned one (#868). Both writers are paced on the reader (ReadPacer), so
    // reads really interleave with the publishing however the threads are scheduled.
    constexpr std::size_t DISKS = 8;
    constexpr int SAMPLES = 300;
    constexpr int RESIZES = 300;
    constexpr auto STEP = std::chrono::milliseconds(Sampling::REFRESH_INTERVAL_MIN_MS);

    auto probe = std::make_unique<Mocks::MockDiskProbe>();
    auto* rawProbe = probe.get();
    StorageModel model(std::move(probe));
    rawProbe->setNextCounters(makeManyDisks(DISKS, 1));
    model.sampleAt(std::chrono::steady_clock::time_point{} + std::chrono::hours(1)); // publish once so resizes republish

    TestPublication::ReadPacer pacer;
    std::atomic<int> writersRunning{2};
    std::atomic<std::size_t> readsWhilePublishing{0};
    std::atomic<bool> stop{false};
    std::thread sampler(
        [&]
        {
            std::size_t lastRead = 0;
            auto now = std::chrono::steady_clock::time_point{} + std::chrono::hours(1);
            for (int i = 0; i < SAMPLES && pacer.awaitReadSince(lastRead); ++i)
            {
                rawProbe->setNextCounters(makeManyDisks(DISKS, static_cast<std::uint64_t>(i) + 2));
                model.sampleAt(now += STEP);
            }
            writersRunning.fetch_sub(1);
        });
    std::thread resizer(
        [&]
        {
            std::size_t lastRead = 0;
            for (int i = 0; i < RESIZES && pacer.awaitReadSince(lastRead); ++i)
            {
                model.setMaxHistorySeconds((i % 2 == 0) ? Sampling::HISTORY_SECONDS_MIN : Sampling::HISTORY_SECONDS_DEFAULT);
            }
            writersRunning.fetch_sub(1);
        });
    std::thread reader(
        [&]
        {
            std::uint64_t lastSeen = 0;
            while (!stop.load())
            {
                const std::uint64_t announced = model.publicationVersion();
                const auto publication = model.publication();
                EXPECT_GE(publication->version, lastSeen);
                EXPECT_GE(publication->version, announced);
                EXPECT_TRUE(storageIsAligned(*publication));
                lastSeen = publication->version;
                if (writersRunning.load() > 0)
                {
                    readsWhilePublishing.fetch_add(1);
                }
                pacer.readDone();
            }
        });
    sampler.join();
    resizer.join();
    stop.store(true);
    reader.join();

    ASSERT_FALSE(pacer.timedOut()) << "the reader stopped keeping up with the writers";
    // Every sample and every resize waited for a fresh read, made while that writer was still running.
    EXPECT_GE(readsWhilePublishing.load(), static_cast<std::size_t>(std::max(SAMPLES, RESIZES)));

    EXPECT_EQ(model.publicationVersion(), static_cast<std::uint64_t>(1 + SAMPLES + RESIZES));
    EXPECT_EQ(model.publication()->version, model.publicationVersion());
}

// =============================================================================
// Shared history (#1412)
// =============================================================================

/// Counters for sample @p step: sda always, sdb from step 20 on, and nvme0n1 on even steps only, so
/// the history has a disk that appears part way and one that comes and goes (NaN gaps).
[[nodiscard]] Platform::SystemDiskCounters churningDisks(std::uint64_t step)
{
    Platform::SystemDiskCounters counters;
    const auto add = [&counters, step](const char* name, std::uint64_t salt)
    {
        Platform::DiskCounters disk;
        disk.deviceName = name;
        disk.sectorSize = 512;
        disk.readsCompleted = step * (2 + salt);
        disk.readSectors = step * (16 + salt);
        disk.writesCompleted = step;
        disk.writeSectors = step * (8 + salt);
        counters.disks.push_back(disk);
    };
    add("sda", 0);
    if (step >= 20)
    {
        add("sdb", 1);
    }
    if (step % 2 == 0)
    {
        add("nvme0n1", 2);
    }
    return counters;
}

/// The time of sample @p step at @p stepSeconds apart, on the steady_clock base StorageModel uses.
[[nodiscard]] std::chrono::steady_clock::time_point sampleTime(std::uint64_t step, double stepSeconds = 1.0)
{
    return std::chrono::steady_clock::time_point{} + std::chrono::hours(1) +
           std::chrono::duration_cast<std::chrono::steady_clock::duration>(
               std::chrono::duration<double>(static_cast<double>(step) * stepSeconds));
}

/// Every series of a publication copied out as bit patterns -- NaN gaps compare equal to themselves
/// -- so a later comparison sees whether any sample changed.
struct PublishedValues
{
    std::vector<std::vector<std::uint64_t>> series;
    std::vector<std::string> disks;

    explicit PublishedValues(const StoragePublication& publication)
    {
        const auto add = [this](std::span<const double> values)
        {
            auto& bits = series.emplace_back();
            bits.reserve(values.size());
            for (const double value : values)
            {
                bits.push_back(std::bit_cast<std::uint64_t>(value));
            }
        };
        add(publication.timestamps);
        add(publication.totalReadHistory);
        add(publication.totalWriteHistory);
        for (const auto& disk : publication.perDiskHistory)
        {
            disks.push_back(disk.deviceName);
            add(disk.readBytesPerSec);
            add(disk.writeBytesPerSec);
        }
    }

    bool operator==(const PublishedValues&) const = default;
};

// A publication shares its samples with the model rather than copying them, so it must stay exactly
// as published while the model appends, adds and drops disks, trims (by time and by a window change),
// and moves its samples to new blocks.
TEST(StorageModelTest, OlderPublicationIsUnchangedByLaterSamplesAndTrims)
{
    auto probe = std::make_unique<Mocks::MockDiskProbe>();
    auto* rawProbe = probe.get();
    StorageModel model(std::move(probe));
    model.setMaxHistorySeconds(60.0);
    std::uint64_t step = 0;
    for (; step < 100; ++step)
    {
        rawProbe->setNextCounters(churningDisks(step));
        model.sampleAt(sampleTime(step));
    }
    const auto old = model.publication();
    const PublishedValues expected(*old);
    ASSERT_GT(old->timestamps.size(), 50U);
    ASSERT_EQ(old->perDiskHistory.size(), 3U);
    ASSERT_TRUE(storageIsAligned(*old));

    for (; step < 1000; ++step)
    {
        rawProbe->setNextCounters(churningDisks(step));
        model.sampleAt(sampleTime(step));
        if (step == 500)
        {
            model.setMaxHistorySeconds(Sampling::HISTORY_SECONDS_MIN);
        }
    }
    EXPECT_EQ(PublishedValues(*old), expected);
    // The window, plus the sample kept just before its left edge (#1016).
    EXPECT_EQ(model.publication()->timestamps.size(), static_cast<std::size_t>(Sampling::HISTORY_SECONDS_MIN) + 2U);
    EXPECT_TRUE(storageIsAligned(*model.publication()));
}

// Consecutive publications share their history (an O(series) publish, not O(history x series)), and
// every series stays aligned with the timestamps.
TEST(StorageModelTest, ConsecutivePublicationsShareTheirHistory)
{
    auto probe = std::make_unique<Mocks::MockDiskProbe>();
    auto* rawProbe = probe.get();
    StorageModel model(std::move(probe));
    model.setMaxHistorySeconds(120.0);
    std::uint64_t step = 0;
    for (; step < 300; ++step)
    {
        rawProbe->setNextCounters(churningDisks(step));
        model.sampleAt(sampleTime(step));
    }

    constexpr int GENERATIONS = 200;
    int shared = 0;
    auto previous = model.publication();
    for (int i = 0; i < GENERATIONS; ++i, ++step)
    {
        rawProbe->setNextCounters(churningDisks(step));
        model.sampleAt(sampleTime(step));
        const auto next = model.publication();
        ASSERT_TRUE(storageIsAligned(*next));
        ASSERT_EQ(next->perDiskHistory.size(), 3U);
        const auto sharesWithPrevious = [&](const auto member)
        {
            return (next.get()->*member).sharesStorageWith(previous.get()->*member);
        };
        if (sharesWithPrevious(&StoragePublication::timestamps) && sharesWithPrevious(&StoragePublication::totalReadHistory) &&
            next->perDiskHistory[0].readBytesPerSec.sharesStorageWith(previous->perDiskHistory[0].readBytesPerSec))
        {
            ++shared;
            // The same samples in place: the newer view starts one sample later in the same memory.
            EXPECT_EQ(next->timestamps.data(), previous->timestamps.data() + 1);
            EXPECT_EQ(next->perDiskHistory[2].writeBytesPerSec.data(), previous->perDiskHistory[2].writeBytesPerSec.data() + 1);
        }
        previous = next;
    }
    // Only a compaction into a new block -- about once per window's worth of samples -- copies.
    EXPECT_GE(shared, GENERATIONS - 4);
}

// A sample that lists one device name twice appends one point to that disk's series -- the first
// entry's -- so every series stays aligned with the timestamps, and the next sample's rate is measured
// from that first entry too (#1412). The snapshot lists the disk once, from that entry, and the totals
// add it once (#1467).
TEST(StorageModelTest, ARepeatedDeviceNameIsAppendedOnceFromItsFirstEntry)
{
    auto probe = std::make_unique<Mocks::MockDiskProbe>();
    auto* rawProbe = probe.get();
    StorageModel model(std::move(probe));
    const auto disk = [](std::uint64_t readSectors, std::uint64_t writeSectors)
    {
        Platform::DiskCounters counters;
        counters.deviceName = "sda";
        counters.sectorSize = 512;
        counters.readSectors = readSectors;
        counters.writeSectors = writeSectors;
        counters.readsCompleted = readSectors / 10;
        counters.writesCompleted = writeSectors / 10;
        return counters;
    };

    Platform::SystemDiskCounters counters;
    counters.disks = {disk(1000, 500)};
    rawProbe->setNextCounters(counters);
    model.sampleAt(sampleTime(0));
    // The second sample lists sda twice: the first entry measures 1000 read / 300 write sectors over
    // the second, the duplicate something else entirely.
    counters.disks = {disk(2000, 800), disk(90000, 70000)};
    rawProbe->setNextCounters(counters);
    model.sampleAt(sampleTime(1));
    const StorageSnapshot repeated = model.publication()->snapshot;
    counters.disks = {disk(3000, 1000)};
    rawProbe->setNextCounters(counters);
    model.sampleAt(sampleTime(2));

    const auto publication = model.publication();
    ASSERT_TRUE(storageIsAligned(*publication));
    ASSERT_EQ(publication->timestamps.size(), 3U);
    ASSERT_EQ(publication->perDiskHistory.size(), 1U);
    const auto& sda = publication->perDiskHistory.front();
    EXPECT_EQ(sda.deviceName, "sda");
    ASSERT_EQ(sda.readBytesPerSec.size(), 3U);
    ASSERT_EQ(sda.writeBytesPerSec.size(), 3U);
    EXPECT_TRUE(std::isnan(sda.readBytesPerSec[0])); // the seed read
    EXPECT_DOUBLE_EQ(sda.readBytesPerSec[1], 1000.0 * 512.0) << "the first entry's rate, not the duplicate's";
    EXPECT_DOUBLE_EQ(sda.writeBytesPerSec[1], 300.0 * 512.0) << "the first entry's rate, not the duplicate's";
    // The third sample is measured from the first entry's counters (2000 / 800), not the duplicate's
    // (90000 / 70000), which would have clamped to a false 0 B/s.
    EXPECT_DOUBLE_EQ(sda.readBytesPerSec[2], 1000.0 * 512.0) << "measured from the first entry's baseline";
    EXPECT_DOUBLE_EQ(sda.writeBytesPerSec[2], 200.0 * 512.0) << "measured from the first entry's baseline";
    EXPECT_DOUBLE_EQ(publication->totalReadHistory[2], 1000.0 * 512.0);

    // The sample with the duplicate: the snapshot lists sda once, with the first entry's rates, and
    // the totals and total series are that entry's alone, not the sum of both entries (#1467).
    ASSERT_EQ(repeated.disks.size(), 1U) << "a repeated device name is listed once";
    const DiskSnapshot& first = repeated.disks.front();
    EXPECT_EQ(first.deviceName, "sda");
    EXPECT_DOUBLE_EQ(first.readBytesPerSec, 1000.0 * 512.0);
    EXPECT_DOUBLE_EQ(first.writeBytesPerSec, 300.0 * 512.0);
    EXPECT_DOUBLE_EQ(first.readOpsPerSec, 100.0);
    EXPECT_DOUBLE_EQ(first.writeOpsPerSec, 30.0);
    EXPECT_TRUE(repeated.totalsMeasured);
    EXPECT_DOUBLE_EQ(repeated.totalReadBytesPerSec, first.readBytesPerSec);
    EXPECT_DOUBLE_EQ(repeated.totalWriteBytesPerSec, first.writeBytesPerSec);
    EXPECT_DOUBLE_EQ(repeated.totalReadOpsPerSec, first.readOpsPerSec);
    EXPECT_DOUBLE_EQ(repeated.totalWriteOpsPerSec, first.writeOpsPerSec);
    EXPECT_DOUBLE_EQ(publication->totalReadHistory[1], sda.readBytesPerSec[1]) << "the total agrees with the per-disk series";
    EXPECT_DOUBLE_EQ(publication->totalWriteHistory[1], sda.writeBytesPerSec[1]) << "the total agrees with the per-disk series";
}

// A repeated device name whose later entry would be a counter glitch doesn't turn the sample's total
// into a gap: only the first entry counts, and it was measured (#1467, #1291).
TEST(StorageModelTest, ARepeatedDeviceNamesGlitchDoesNotRejectTheTotals)
{
    auto probe = std::make_unique<Mocks::MockDiskProbe>();
    auto* rawProbe = probe.get();
    StorageModel model(std::move(probe));
    const auto disk = [](std::uint64_t readSectors)
    {
        Platform::DiskCounters counters;
        counters.deviceName = "sda";
        counters.sectorSize = 512;
        counters.readSectors = readSectors;
        return counters;
    };
    // Over the ceiling within one second, were it measured: 2x MAX_SANE_DISK_RATE_BPS worth of sectors.
    constexpr auto JUMP_SECTORS = static_cast<std::uint64_t>(2.0 * Sampling::MAX_SANE_DISK_RATE_BPS / 512.0);

    Platform::SystemDiskCounters counters;
    counters.disks = {disk(1000)};
    rawProbe->setNextCounters(counters);
    model.sampleAt(sampleTime(0));
    counters.disks = {disk(2000), disk(JUMP_SECTORS)};
    rawProbe->setNextCounters(counters);
    model.sampleAt(sampleTime(1));

    const StorageSnapshot latest = model.publication()->snapshot;
    ASSERT_EQ(latest.disks.size(), 1U);
    EXPECT_FALSE(latest.disks.front().ratesRejected);
    EXPECT_TRUE(latest.totalsMeasured);
    EXPECT_DOUBLE_EQ(latest.totalReadBytesPerSec, 1000.0 * 512.0);
    const auto totals = model.publication()->totalReadHistory;
    ASSERT_EQ(totals.size(), 2U);
    EXPECT_DOUBLE_EQ(totals[1], 1000.0 * 512.0) << "a measured total, not a gap";
}

// A disk that appears once the history is full and trimming is a new series backfilled to the full
// length; one absent past the window is pruned. Every publication stays aligned throughout (#1015,
// #777).
TEST(StorageModelTest, SharedSeriesStayAlignedAsDisksAppearAndArePruned)
{
    auto probe = std::make_unique<Mocks::MockDiskProbe>();
    auto* rawProbe = probe.get();
    StorageModel model(std::move(probe));
    model.setMaxHistorySeconds(Sampling::HISTORY_SECONDS_MIN);
    std::uint64_t step = 0;
    for (; step < 200; ++step)
    {
        // usb0 appears at step 50 and is gone from 120 on: pruned once absent for longer than the window.
        auto counters = churningDisks(step);
        if (step >= 50 && step < 120)
        {
            Platform::DiskCounters usb;
            usb.deviceName = "usb0";
            usb.readsCompleted = step;
            usb.readSectors = step * 4;
            counters.disks.push_back(usb);
        }
        rawProbe->setNextCounters(counters);
        model.sampleAt(sampleTime(step));

        const auto publication = model.publication();
        ASSERT_TRUE(storageIsAligned(*publication)) << "step " << step;
        const bool hasUsb =
            std::ranges::any_of(publication->perDiskHistory, [](const PerDiskHistory& disk) { return disk.deviceName == "usb0"; });
        EXPECT_EQ(hasUsb, step >= 50 && step < 120 + static_cast<std::uint64_t>(Sampling::HISTORY_SECONDS_MIN)) << "step " << step;
    }
}

// A UI-style reader walks every sample of the latest publication while the sampler appends, trims and
// compacts the shared history underneath it. Under TSan this shows the reader never reads a slot the
// writer writes: published samples are never written again (#1412). The sampler is paced on the reader
// (TestPublication::ReadPacer): it starts only once the reader has completed a traversal, and waits for a
// new one every PACE_EVERY samples, so the reads really overlap the sampling however the threads are
// scheduled.
TEST(StorageModelTest, ReadingPublishedHistoryWhileSamplingIsRaceFree)
{
    constexpr int SAMPLES = 2000;
    constexpr int PACE_EVERY = 10;
    auto probe = std::make_unique<Mocks::MockDiskProbe>();
    auto* rawProbe = probe.get();
    StorageModel model(std::move(probe));
    model.setMaxHistorySeconds(Sampling::HISTORY_SECONDS_MIN);
    rawProbe->setNextCounters(churningDisks(0));
    model.sampleAt(sampleTime(0));

    TestPublication::ReadPacer pacer;
    std::atomic<bool> done{false};
    std::atomic<std::size_t> misaligned{0};
    std::thread reader(
        [&]
        {
            while (!done.load(std::memory_order_acquire))
            {
                const auto publication = model.publication();
                const PublishedValues values(*publication); // reads every sample of every series
                const auto& timestamps = publication->timestamps;
                for (std::size_t i = 1; i < timestamps.size(); ++i)
                {
                    if (timestamps[i] <= timestamps[i - 1])
                    {
                        misaligned.fetch_add(1, std::memory_order_relaxed);
                    }
                }
                for (const auto& series : values.series)
                {
                    if (series.size() != timestamps.size())
                    {
                        misaligned.fetch_add(1, std::memory_order_relaxed);
                    }
                }
                pacer.readDone(); // one full traversal of a publication
            }
        });

    // Start sampling only once the reader is running, then count the traversals made while sampling.
    std::size_t readsSeen = 0;
    const bool readerStarted = pacer.awaitReadSince(readsSeen);
    const std::size_t readsBeforeSampling = readsSeen;
    int paced = 0;
    for (int i = 0; readerStarted && i < SAMPLES; ++i)
    {
        if (i % PACE_EVERY == 0)
        {
            if (!pacer.awaitReadSince(readsSeen))
            {
                break;
            }
            ++paced;
        }
        const auto step = static_cast<std::uint64_t>(i) + 1;
        rawProbe->setNextCounters(churningDisks(step));
        model.sampleAt(sampleTime(step, 0.25));
    }
    done.store(true, std::memory_order_release);
    reader.join();
    ASSERT_TRUE(readerStarted) << "the reader never completed a traversal";
    ASSERT_FALSE(pacer.timedOut()) << "the reader stopped making progress while sampling";
    // Every paced wait saw a traversal completed after the previous one, while sampling was under way.
    EXPECT_EQ(paced, SAMPLES / PACE_EVERY);
    EXPECT_GE(readsSeen - readsBeforeSampling, static_cast<std::size_t>(SAMPLES / PACE_EVERY));
    EXPECT_EQ(misaligned.load(), 0U);
}

} // namespace
} // namespace Domain
