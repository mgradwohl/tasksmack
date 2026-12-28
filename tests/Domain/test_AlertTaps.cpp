/// @file test_AlertTaps.cpp
/// @brief What each sampler hands the alerts (#3078): its newest sample, once, and a missing reading when it has none.

#include "Domain/AlertMonitor.h"
#include "Domain/AlertTaps.h"
#include "Domain/ProcessModel.h"
#include "Domain/SensorModel.h"
#include "Domain/SystemModel.h"
#include "Mocks/MockProbes.h"
#include "Platform/ISystemInfoProbe.h"

#include <gtest/gtest.h>

#include <chrono>
#include <memory>
#include <utility>

namespace Domain
{
namespace
{

/// A monitor with @p kind on, starting and ending at the first reading past @p threshold either way.
[[nodiscard]] std::shared_ptr<AlertMonitor> monitorFor(AlertKind kind, int threshold)
{
    AlertSettings settings;
    settings[kind] = {.enabled = true, .threshold = threshold, .holdSeconds = 0};
    auto monitor = std::make_shared<AlertMonitor>();
    monitor->setSettings(settings);
    return monitor;
}

[[nodiscard]] Platform::SystemCounters memoryAt(double usedPercent)
{
    return TestMocks::makeSystemCounters(TestMocks::makeCpuAtUsage(10.0), TestMocks::makeMemoryAtUsage(usedPercent), 3600, {});
}

TEST(AlertTapsTest, MemoryIsHandedOnAndAFailedReadIsNotAReading)
{
    const auto model = std::make_shared<SystemModel>(std::make_unique<TestMocks::MockSystemProbe>());
    const auto monitor = monitorFor(AlertKind::Memory, 80);
    const auto tap = makeSystemAlertTap(model, monitor);
    tap->sample();
    EXPECT_EQ(monitor->publication()->activeCount, 0U) << "no sample yet";

    model->updateFromCounters(memoryAt(95.0), 1.0);
    tap->sample();
    EXPECT_TRUE(tap->lastSampleMayHavePublished());
    EXPECT_EQ(monitor->publication()->activeCount, 1U);

    tap->sample(); // nothing new published
    Platform::SystemCounters unread = memoryAt(95.0);
    unread.memory = {};
    model->updateFromCounters(unread, 2.0);
    tap->sample();
    EXPECT_EQ(monitor->publication()->activeCount, 1U) << "no reading isn't 0% used";
    EXPECT_FALSE(tap->lastSampleMayHavePublished());

    model->updateFromCounters(memoryAt(40.0), 3.0);
    tap->sample();
    EXPECT_EQ(monitor->publication()->activeCount, 0U);
}

// A new history length publishes the last sample again, under a new version. That is no new reading: with the next read
// failing, an alert's wait must not run on.
TEST(AlertTapsTest, ASampleRepublishedForANewHistoryLengthIsNotAReading)
{
    const auto model = std::make_shared<SystemModel>(std::make_unique<TestMocks::MockSystemProbe>());
    const auto monitor = monitorFor(AlertKind::Memory, 80);
    const auto tap = makeSystemAlertTap(model, monitor);
    monitor->setSettings({}); // off while the first sample is taken in
    model->updateFromCounters(memoryAt(95.0), 1.0);
    tap->sample();
    const auto before = model->publication();

    AlertSettings on;
    on[AlertKind::Memory] = {.enabled = true, .threshold = 80, .holdSeconds = 0};
    monitor->setSettings(on);
    model->setMaxHistorySeconds(60.0);
    ASSERT_GT(model->publicationVersion(), before->version);
    EXPECT_EQ(model->publication()->sampleVersion, before->sampleVersion);
    tap->sample();
    EXPECT_EQ(monitor->publication()->activeCount, 0U);

    model->updateFromCounters(memoryAt(95.0), 2.0);
    EXPECT_EQ(model->publication()->sampleVersion, before->sampleVersion + 1);
    tap->sample();
    EXPECT_EQ(monitor->publication()->activeCount, 1U);
}

TEST(AlertTapsTest, TheCpusTemperatureIsHandedOn)
{
    double celsius = 95.0;
    const auto model = std::make_shared<SensorModel>(
        [&celsius]
        {
            return SensorModel::Reader(
                [&celsius]
                {
                    Platform::SensorsInfo info;
                    info.available = true;
                    info.listed = true;
                    Platform::SensorDevice device;
                    device.name = "coretemp";
                    device.id = "hwmon0";
                    device.links.driver = "coretemp";
                    device.readings.push_back(Platform::SensorReading{.kind = Platform::SensorKind::Temperature,
                                                                      .label = "Package id 0",
                                                                      .id = "temp1",
                                                                      .value = celsius,
                                                                      .high = {},
                                                                      .critical = {}});
                    info.devices.push_back(std::move(device));
                    return info;
                });
        },
        std::chrono::milliseconds(1000));
    const auto monitor = monitorFor(AlertKind::CpuTemperature, 90);
    const auto tap = makeSensorAlertTap(model, monitor);
    tap->sample();
    EXPECT_EQ(monitor->publication()->activeCount, 0U) << "no read yet";
    model->sample();
    tap->sample();
    ASSERT_EQ(monitor->publication()->activeCount, 1U);
    EXPECT_DOUBLE_EQ(monitor->publication()->records.front().peak, 95.0);
    EXPECT_FALSE(monitor->publication()->unreadable.at(static_cast<std::size_t>(AlertKind::CpuTemperature)));
    celsius = 50.0;
    model->sample();
    tap->sample();
    EXPECT_EQ(monitor->publication()->activeCount, 0U);
}

// #5296: a machine whose sensors place nothing on the CPU (Windows' thermal zones have no driver link) can't watch its
// temperature, and the alerts say so once the sensors have been read: not before, so the dialog doesn't flicker.
TEST(AlertTapsTest, AMachineWithNoCpuTemperatureIsSaidToHaveNone)
{
    const auto model = std::make_shared<SensorModel>(
        []
        {
            return SensorModel::Reader(
                []
                {
                    Platform::SensorsInfo info;
                    info.available = true;
                    info.listed = true;
                    Platform::SensorDevice device;
                    device.name = "Thermal zones";
                    device.id = "thermal";
                    device.readings.push_back(Platform::SensorReading{.kind = Platform::SensorKind::Temperature,
                                                                      .label = "\\_TZ.TZ00",
                                                                      .id = "TZ00",
                                                                      .value = 95.0,
                                                                      .high = {},
                                                                      .critical = {}});
                    info.devices.push_back(std::move(device));
                    return info;
                });
        },
        std::chrono::milliseconds(1000));
    const auto monitor = monitorFor(AlertKind::CpuTemperature, 90);
    const auto tap = makeSensorAlertTap(model, monitor);
    constexpr auto CPU_TEMPERATURE = static_cast<std::size_t>(AlertKind::CpuTemperature);
    tap->sample();
    EXPECT_FALSE(monitor->publication()->unreadable.at(CPU_TEMPERATURE)) << "not before the sensors have been read";
    model->sample();
    tap->sample();
    EXPECT_TRUE(tap->lastSampleMayHavePublished()) << "the UI is woken to show it";
    EXPECT_TRUE(monitor->publication()->unreadable.at(CPU_TEMPERATURE));
    EXPECT_EQ(monitor->publication()->activeCount, 0U) << "95 °C on a zone that isn't the CPU's starts nothing";
    const std::uint64_t version = monitor->publication()->version;
    model->sample();
    tap->sample();
    EXPECT_EQ(monitor->publication()->version, version) << "the same answer again publishes nothing";
}

TEST(AlertTapsTest, ASourceFoundLaterClearsTheUnreadableNote)
{
    const auto monitor = monitorFor(AlertKind::CpuTemperature, 90);
    constexpr auto CPU_TEMPERATURE = static_cast<std::size_t>(AlertKind::CpuTemperature);
    EXPECT_TRUE(monitor->noteSource(AlertKind::CpuTemperature, false));
    EXPECT_FALSE(monitor->noteSource(AlertKind::CpuTemperature, false));
    EXPECT_TRUE(monitor->publication()->unreadable.at(CPU_TEMPERATURE));
    EXPECT_TRUE(monitor->noteSource(AlertKind::CpuTemperature, true)) << "a driver loaded later";
    EXPECT_FALSE(monitor->publication()->unreadable.at(CPU_TEMPERATURE));
    EXPECT_FALSE(monitor->publication()->unreadable.at(static_cast<std::size_t>(AlertKind::Cpu)));
}

TEST(AlertTapsTest, EveryProcessesCpuIsHandedOn)
{
    ProcessModel::Clock::time_point now{};
    const auto model = std::make_shared<ProcessModel>(std::make_unique<TestMocks::MockProcessProbe>(), [&now] { return now; });
    const auto monitor = monitorFor(AlertKind::ProcessCpu, 50);
    const auto tap = makeProcessAlertTap(model, monitor);
    tap->sample();
    model->updateFromCounters(
        {TestMocks::makeProcessCounters(7, "busy", 'R', 100, 0), TestMocks::makeProcessCounters(8, "calm", 'R', 100, 0)}, 1000);
    tap->sample();
    EXPECT_EQ(monitor->publication()->activeCount, 0U) << "no CPU percent before a second sample";

    now += std::chrono::seconds(4);
    model->updateFromCounters(
        {TestMocks::makeProcessCounters(7, "busy", 'R', 900, 0), TestMocks::makeProcessCounters(8, "calm", 'R', 110, 0)}, 2000);
    tap->sample();
    const auto list = monitor->publication();
    ASSERT_EQ(list->records.size(), 1U);
    EXPECT_EQ(list->records.front().processName, "busy");
    EXPECT_EQ(list->records.front().pid, 7);
    EXPECT_DOUBLE_EQ(list->records.front().peak, 200.0) << "8 s of CPU time in 4 s: two cores (#5302)";

    tap->sample();
    EXPECT_EQ(monitor->publication()->activeCount, 1U) << "nothing new published: the process didn't exit";
}

} // namespace
} // namespace Domain
