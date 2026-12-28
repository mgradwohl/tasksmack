/// @file test_AlertMonitor.cpp
/// @brief The alerts the user set and the session's list of them (#3078): off by default, what a record holds, what
/// turning one off does, and that the list stays bounded.

#include "Domain/AlertMonitor.h"
#include "Domain/ProcessSnapshot.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace Domain
{
namespace
{

using Clock = std::chrono::steady_clock;

[[nodiscard]] Clock::time_point at(int second)
{
    return Clock::time_point{} + std::chrono::seconds(1000 + second);
}

[[nodiscard]] ProcessSnapshot process(std::int32_t pid, std::uint64_t startTimeTicks, std::string name, double oneCorePercent)
{
    ProcessSnapshot row;
    row.pid = pid;
    row.startTimeTicks = startTimeTicks;
    row.name = std::move(name);
    row.cpuPercent = oneCorePercent / 16.0; // of the whole machine: not what the alert judges (#5302)
    row.oneCoreCpuPercent = oneCorePercent;
    return row;
}

/// A monitor whose wall clock the test sets, with @p kind on at @p threshold for @p holdSeconds.
class AlertMonitorTest : public ::testing::Test
{
  protected:
    void turnOn(AlertKind kind, int threshold, int holdSeconds)
    {
        m_Settings[kind] = {.enabled = true, .threshold = threshold, .holdSeconds = holdSeconds};
        m_Monitor.setSettings(m_Settings);
    }

    /// One reading a second from @p from to @p to inclusive; how many of them changed the list.
    int feed(AlertKind kind, int from, int to, double value)
    {
        int changes = 0;
        for (int second = from; second <= to; ++second)
        {
            m_Wall = 5000 + second;
            changes += m_Monitor.observe(kind, at(second), value) ? 1 : 0;
        }
        return changes;
    }

    int feedProcesses(int from, int to, const std::vector<ProcessSnapshot>& rows)
    {
        int changes = 0;
        for (int second = from; second <= to; ++second)
        {
            m_Wall = 5000 + second;
            changes += m_Monitor.observeProcesses(at(second), rows) ? 1 : 0;
        }
        return changes;
    }

    std::int64_t m_Wall = 5000;
    AlertSettings m_Settings;
    AlertMonitor m_Monitor{[this] { return m_Wall; }};
};

TEST_F(AlertMonitorTest, EveryAlertIsOffByDefault)
{
    for (const AlertSetting& setting : AlertSettings{}.byKind)
    {
        EXPECT_FALSE(setting.enabled);
        EXPECT_GT(setting.threshold, 0);
        EXPECT_GT(setting.holdSeconds, 0);
    }
    EXPECT_EQ(feed(AlertKind::Cpu, 0, 300, 100.0), 0);
    EXPECT_EQ(feedProcesses(0, 300, {process(7, 1, "busy", 100.0)}), 0);
    EXPECT_TRUE(m_Monitor.publication()->records.empty());
    EXPECT_EQ(m_Monitor.publicationVersion(), 0U);
}

// Moved here from Settings' tests with the clamp itself (#5170): what the Alerts dialog saves is inside the ranges.
TEST(AlertSettingsTest, ANumberOutOfRangeIsBroughtInside)
{
    AlertSettings typed;
    typed[AlertKind::Cpu] = {.enabled = true, .threshold = 0, .holdSeconds = 0};
    typed[AlertKind::CpuTemperature] = {.enabled = true, .threshold = 500, .holdSeconds = 100000};
    const AlertSettings saved = clampedAlertSettings(typed);
    EXPECT_EQ(saved[AlertKind::Cpu], (AlertSetting{.enabled = true, .threshold = 1, .holdSeconds = 1}));
    EXPECT_EQ(saved[AlertKind::CpuTemperature], (AlertSetting{.enabled = true, .threshold = 120, .holdSeconds = 3600}));
    EXPECT_EQ(saved[AlertKind::Memory], typed[AlertKind::Memory]);
    static_assert(clampedAlertSettings(AlertSettings{}) == AlertSettings{}, "the defaults are in range");
}

TEST_F(AlertMonitorTest, ARecordHoldsWhatTheAlertWasSetToAndWhenItLasted)
{
    turnOn(AlertKind::Cpu, 90, 10);
    EXPECT_EQ(feed(AlertKind::Cpu, 0, 20, 95.0), 1);
    const std::shared_ptr<const AlertPublication> started = m_Monitor.publication();
    ASSERT_EQ(started->records.size(), 1U);
    EXPECT_EQ(started->activeCount, 1U);
    EXPECT_EQ(started->records[0].id, 1U);
    EXPECT_EQ(started->records[0].kind, AlertKind::Cpu);
    EXPECT_EQ(started->records[0].threshold, 90);
    EXPECT_EQ(started->records[0].holdSeconds, 10);
    EXPECT_EQ(started->records[0].startedAt, 5010);
    EXPECT_EQ(started->records[0].endedAt, std::nullopt);

    static_cast<void>(feed(AlertKind::Cpu, 21, 21, 99.0));
    EXPECT_EQ(feed(AlertKind::Cpu, 22, 60, 5.0), 1);
    const std::shared_ptr<const AlertPublication> ended = m_Monitor.publication();
    ASSERT_EQ(ended->records.size(), 1U);
    EXPECT_EQ(ended->activeCount, 0U);
    EXPECT_EQ(ended->records[0].endedAt, 5032);
    EXPECT_DOUBLE_EQ(ended->records[0].peak, 99.0);
    EXPECT_EQ(started->records[0].endedAt, std::nullopt) << "a published list never changes";

    EXPECT_EQ(feed(AlertKind::Cpu, 61, 80, 95.0), 1);
    EXPECT_EQ(m_Monitor.publication()->records.back().id, 2U);
}

TEST_F(AlertMonitorTest, EachKindIsItsOwnAlert)
{
    turnOn(AlertKind::Memory, 80, 5);
    turnOn(AlertKind::CpuTemperature, 85, 5);
    EXPECT_EQ(feed(AlertKind::Memory, 0, 10, 82.0), 1);
    EXPECT_EQ(feed(AlertKind::CpuTemperature, 0, 10, 82.0), 0) << "under its own threshold";
    EXPECT_EQ(feed(AlertKind::CpuTemperature, 11, 20, 90.0), 1);
    const std::shared_ptr<const AlertPublication> list = m_Monitor.publication();
    ASSERT_EQ(list->records.size(), 2U);
    EXPECT_EQ(list->records[0].kind, AlertKind::Memory);
    EXPECT_EQ(list->records[1].kind, AlertKind::CpuTemperature);
    EXPECT_EQ(list->activeCount, 2U);
}

TEST_F(AlertMonitorTest, TurningAnAlertOffEndsItAndForgetsItsWait)
{
    turnOn(AlertKind::Cpu, 90, 10);
    turnOn(AlertKind::Memory, 90, 10);
    static_cast<void>(feed(AlertKind::Cpu, 0, 10, 95.0));
    static_cast<void>(feed(AlertKind::Memory, 0, 10, 95.0));
    ASSERT_EQ(m_Monitor.publication()->activeCount, 2U);

    m_Wall = 6000;
    m_Settings[AlertKind::Cpu].enabled = false;
    m_Monitor.setSettings(m_Settings);
    const std::shared_ptr<const AlertPublication> list = m_Monitor.publication();
    EXPECT_EQ(list->activeCount, 1U) << "the memory alert goes on";
    EXPECT_EQ(list->records[0].endedAt, 6000);
    EXPECT_EQ(list->records[1].endedAt, std::nullopt);

    m_Monitor.setSettings(m_Settings);
    EXPECT_EQ(m_Monitor.publicationVersion(), list->version) << "the same settings again change nothing";

    m_Settings[AlertKind::Cpu].enabled = true;
    m_Monitor.setSettings(m_Settings);
    EXPECT_EQ(feed(AlertKind::Cpu, 11, 20, 95.0), 0) << "the wait starts again";
    EXPECT_EQ(feed(AlertKind::Cpu, 21, 21, 95.0), 1);
}

TEST_F(AlertMonitorTest, AProcessAlertNamesTheProcessAndSaysItExited)
{
    turnOn(AlertKind::ProcessCpu, 50, 5);
    const ProcessSnapshot idle = process(1, 10, "idle", 0.0);
    const ProcessSnapshot busy = process(42, 20, "busy", 75.0);
    const ProcessSnapshot other = process(43, 30, "other", 60.0);
    EXPECT_EQ(feedProcesses(0, 5, {idle, busy, other}), 1);
    const std::shared_ptr<const AlertPublication> started = m_Monitor.publication();
    ASSERT_EQ(started->records.size(), 2U) << "two processes, two alerts, in one change of the list";
    EXPECT_EQ(started->activeCount, 2U);

    EXPECT_EQ(feedProcesses(6, 6, {idle, other}), 1);
    const std::shared_ptr<const AlertPublication> after = m_Monitor.publication();
    EXPECT_EQ(after->activeCount, 1U);
    const auto gone = std::ranges::find(after->records, 42, &AlertRecord::pid);
    ASSERT_NE(gone, after->records.end());
    EXPECT_EQ(gone->processName, "busy");
    EXPECT_EQ(gone->startTimeTicks, 20U);
    EXPECT_DOUBLE_EQ(gone->peak, 75.0);
    EXPECT_EQ(gone->endedAt, 5006);
    EXPECT_TRUE(gone->processExited);
}

// #5302: after a failed read or a sleep a process's share takes a few reads to measure again. Those are not missed reads.
TEST_F(AlertMonitorTest, AProcessStillBeingMeasuredKeepsItsAlertAndStartsNone)
{
    turnOn(AlertKind::ProcessCpu, 90, 2);
    const ProcessSnapshot busy = process(42, 20, "busy", 100.0);
    EXPECT_EQ(feedProcesses(0, 2, {busy}), 1);
    ProcessSnapshot pending = busy;
    pending.oneCoreCpuPercent.reset();
    pending.oneCoreCpuPending = true;
    ProcessSnapshot other = pending;
    other.pid = 43;
    EXPECT_EQ(feedProcesses(3, 3, {}), 0) << "one failed read";
    EXPECT_EQ(feedProcesses(4, 12, {pending, other}), 0) << "however many reads it takes";
    EXPECT_EQ(feedProcesses(13, 14, {busy, other}), 0);
    ASSERT_EQ(m_Monitor.publication()->records.size(), 1U);
    EXPECT_EQ(m_Monitor.publication()->activeCount, 1U);
}

// Only reads missed in a row end an alert (#5301), and one still being measured was read.
TEST_F(AlertMonitorTest, AProcessStillBeingMeasuredBreaksARunOfMissedReads)
{
    turnOn(AlertKind::ProcessCpu, 90, 2);
    const ProcessSnapshot busy = process(42, 20, "busy", 100.0);
    EXPECT_EQ(feedProcesses(0, 2, {busy}), 1);
    ProcessSnapshot pending = busy;
    pending.oneCoreCpuPercent.reset();
    pending.oneCoreCpuPending = true;
    EXPECT_EQ(feedProcesses(3, 4, {}), 0);
    EXPECT_EQ(feedProcesses(5, 5, {pending}), 0);
    EXPECT_EQ(feedProcesses(6, 7, {}), 0) << "counts again from 0";
    EXPECT_EQ(m_Monitor.publication()->activeCount, 1U);
    EXPECT_EQ(feedProcesses(8, 8, {}), 1) << "three in a row";
    EXPECT_EQ(m_Monitor.publication()->activeCount, 0U);
}

// The list shows an alert's highest reading so far while it lasts, and is published again only when that rises.
TEST_F(AlertMonitorTest, AnAlertsHighestReadingIsKeptUpWhileItLasts)
{
    turnOn(AlertKind::Cpu, 90, 5);
    static_cast<void>(feed(AlertKind::Cpu, 0, 5, 91.0));
    EXPECT_EQ(feed(AlertKind::Cpu, 6, 20, 100.0), 1) << "the first 100% is new, the rest are not";
    EXPECT_EQ(feed(AlertKind::Cpu, 21, 30, 95.0), 0);
    EXPECT_DOUBLE_EQ(m_Monitor.publication()->records[0].peak, 100.0);
    EXPECT_EQ(m_Monitor.publication()->activeCount, 1U);

    turnOn(AlertKind::ProcessCpu, 50, 5);
    static_cast<void>(feedProcesses(0, 5, {process(42, 20, "busy", 55.0), process(43, 30, "other", 60.0)}));
    EXPECT_EQ(feedProcesses(6, 10, {process(42, 20, "busy", 80.0), process(43, 30, "other", 60.0)}), 1);
    // One exits as the other rises: both are in the one change.
    EXPECT_EQ(feedProcesses(11, 11, {process(42, 20, "busy", 90.0)}), 1);
    const std::shared_ptr<const AlertPublication> list = m_Monitor.publication();
    const auto busy = std::ranges::find(list->records, 42, &AlertRecord::pid);
    const auto other = std::ranges::find(list->records, 43, &AlertRecord::pid);
    ASSERT_NE(busy, list->records.end());
    ASSERT_NE(other, list->records.end());
    EXPECT_DOUBLE_EQ(busy->peak, 90.0);
    EXPECT_EQ(busy->endedAt, std::nullopt);
    EXPECT_DOUBLE_EQ(other->peak, 60.0);
    EXPECT_TRUE(other->processExited);
}

TEST_F(AlertMonitorTest, TurningAnAlertOffKeepsItsPeak)
{
    turnOn(AlertKind::Cpu, 90, 5);
    turnOn(AlertKind::ProcessCpu, 50, 5);
    static_cast<void>(feed(AlertKind::Cpu, 0, 5, 91.0));
    static_cast<void>(feed(AlertKind::Cpu, 6, 6, 100.0));
    static_cast<void>(feedProcesses(0, 5, {process(42, 20, "busy", 55.0)}));
    static_cast<void>(feedProcesses(6, 6, {process(42, 20, "busy", 88.0)}));
    ASSERT_EQ(m_Monitor.publication()->activeCount, 2U);
    m_Monitor.setSettings({});
    const std::shared_ptr<const AlertPublication> list = m_Monitor.publication();
    EXPECT_EQ(list->activeCount, 0U);
    EXPECT_DOUBLE_EQ(list->records[0].peak, 100.0);
    EXPECT_DOUBLE_EQ(list->records[1].peak, 88.0);
    EXPECT_FALSE(list->records[1].processExited);
}

TEST_F(AlertMonitorTest, AProcessRowThatWasNotMeasuredIsNotAReading)
{
    turnOn(AlertKind::ProcessCpu, 50, 5);
    ProcessSnapshot heldOver = process(42, 20, "busy", 75.0);
    heldOver.oneCoreCpuPercent.reset();
    EXPECT_EQ(feedProcesses(0, 2, {process(42, 20, "busy", 75.0)}), 0);
    EXPECT_EQ(feedProcesses(3, 60, {heldOver}), 0) << "carried over: its old value is not time over the threshold";
    ASSERT_EQ(feedProcesses(61, 70, {process(42, 20, "busy", 75.0)}), 1);

    ProcessSnapshot unmeasured = process(42, 20, "busy", 0.0);
    unmeasured.oneCoreCpuPercent.reset();
    EXPECT_EQ(feedProcesses(71, 72, {unmeasured}), 0) << "no measurement isn't 0%";
    EXPECT_EQ(m_Monitor.publication()->activeCount, 1U);
    EXPECT_EQ(feedProcesses(73, 100, {unmeasured}), 1) << "but three in a row end it, no longer read (#5301)";
    EXPECT_EQ(m_Monitor.publication()->activeCount, 0U);
    EXPECT_TRUE(m_Monitor.publication()->records.back().unread);
}

TEST_F(AlertMonitorTest, TheIdleProcessNeverAlerts)
{
    turnOn(AlertKind::ProcessCpu, 50, 5);
    ProcessSnapshot idle = process(0, 0, "System Idle Process", 97.0);
    idle.cpuTimeIsIdle = true;
    EXPECT_EQ(feedProcesses(0, 60, {idle, process(4, 1, "System", 1.0)}), 0);
}

TEST_F(AlertMonitorTest, AnAlertNoLongerReadEndsAndSaysSo)
{
    turnOn(AlertKind::CpuTemperature, 90, 0);
    ASSERT_EQ(feed(AlertKind::CpuTemperature, 0, 0, 95.0), 1);
    for (int second = 1; second <= 2; ++second)
    {
        EXPECT_FALSE(m_Monitor.observe(AlertKind::CpuTemperature, at(second), std::nullopt)) << second;
    }
    m_Wall = 5003;
    EXPECT_TRUE(m_Monitor.observe(AlertKind::CpuTemperature, at(3), std::nullopt));
    const auto list = m_Monitor.publication();
    ASSERT_EQ(list->records.size(), 1U);
    EXPECT_EQ(list->activeCount, 0U);
    EXPECT_EQ(list->records.front().endedAt, 5003);
    EXPECT_TRUE(list->records.front().unread);
    EXPECT_FALSE(list->records.front().processExited);
}

TEST_F(AlertMonitorTest, AProcessAlertNoLongerReadEndsAndSaysSo)
{
    turnOn(AlertKind::ProcessCpu, 50, 0);
    ASSERT_EQ(feedProcesses(0, 0, {process(7, 70, "spin", 80.0)}), 1);
    EXPECT_EQ(feedProcesses(1, 3, {}), 1) << "the third failed read ends it";
    const auto list = m_Monitor.publication();
    ASSERT_EQ(list->records.size(), 1U);
    EXPECT_EQ(list->activeCount, 0U);
    EXPECT_TRUE(list->records.front().unread);
    EXPECT_FALSE(list->records.front().processExited);
}

TEST_F(AlertMonitorTest, TheListDropsTheOldestEndedAlertFirst)
{
    turnOn(AlertKind::Memory, 90, 1);
    static_cast<void>(feed(AlertKind::Memory, 0, 1, 95.0));
    ASSERT_EQ(m_Monitor.publication()->activeCount, 1U) << "one that lasts through all the rest";

    turnOn(AlertKind::Cpu, 90, 1);
    int second = 2;
    for (std::size_t alert = 0; alert < AlertMonitor::MAX_RECORDS + 5; ++alert)
    {
        static_cast<void>(feed(AlertKind::Cpu, second, second + 2, 95.0));
        static_cast<void>(feed(AlertKind::Cpu, second + 3, second + 5, 1.0));
        second += 6;
    }
    const std::shared_ptr<const AlertPublication> list = m_Monitor.publication();
    ASSERT_EQ(list->records.size(), AlertMonitor::MAX_RECORDS);
    EXPECT_EQ(list->records.front().kind, AlertKind::Memory);
    EXPECT_EQ(list->activeCount, 1U);
    EXPECT_EQ(list->records.back().id, AlertMonitor::MAX_RECORDS + 6);
    EXPECT_EQ(list->records[1].id, 8U) << "ids 2 to 7 made room";
}

// In a full list of alerts that are all on, one reading ends one and starts another: the one that ended makes room.
TEST_F(AlertMonitorTest, AnAlertThatEndsMakesRoomForOneThatStartsWithIt)
{
    turnOn(AlertKind::ProcessCpu, 50, 1);
    std::vector<ProcessSnapshot> rows;
    rows.reserve(AlertMonitor::MAX_RECORDS);
    for (std::size_t index = 0; index < AlertMonitor::MAX_RECORDS; ++index)
    {
        rows.push_back(process(static_cast<std::int32_t>(100 + index), 1, "busy", 60.0));
    }
    static_cast<void>(feedProcesses(0, 1, rows));
    ASSERT_EQ(m_Monitor.publication()->activeCount, AlertMonitor::MAX_RECORDS);

    const ProcessSnapshot newcomer = process(9000, 1, "newcomer", 60.0);
    rows.push_back(newcomer);
    EXPECT_EQ(feedProcesses(2, 2, rows), 0) << "its wait begins";
    const std::int32_t gone = rows[50].pid;
    rows.erase(rows.begin() + 50);
    EXPECT_EQ(feedProcesses(3, 3, rows), 1);

    const std::shared_ptr<const AlertPublication> list = m_Monitor.publication();
    EXPECT_EQ(list->records.size(), AlertMonitor::MAX_RECORDS);
    EXPECT_EQ(list->activeCount, AlertMonitor::MAX_RECORDS) << "no alert still on was dropped";
    EXPECT_EQ(std::ranges::find(list->records, gone, &AlertRecord::pid), list->records.end());
    EXPECT_EQ(list->records.back().pid, newcomer.pid);
}

// #5320: the watch keeps a reading's changes only once the list is published, so a failure loses neither a start nor an end.
TEST(AlertMonitorFailureTest, AProcessAlertThatCouldNotBePublishedIsFoundByTheNextReading)
{
    bool fail = true;
    AlertMonitor monitor{[&fail] -> std::int64_t
                         {
                             if (fail)
                             {
                                 throw std::runtime_error("no time");
                             }
                             return 5000;
                         }};
    AlertSettings settings;
    settings[AlertKind::ProcessCpu] = {.enabled = true, .threshold = 50, .holdSeconds = 0};
    monitor.setSettings(settings);

    const std::vector<ProcessSnapshot> busy{process(42, 20, "busy", 75.0)};
    EXPECT_THROW(static_cast<void>(monitor.observeProcesses(at(0), busy)), std::runtime_error);
    EXPECT_TRUE(monitor.publication()->records.empty());
    fail = false;
    EXPECT_TRUE(monitor.observeProcesses(at(1), busy));
    ASSERT_EQ(monitor.publication()->records.size(), 1U);
    EXPECT_EQ(monitor.publication()->records.front().id, 1U);

    const std::vector<ProcessSnapshot> other{process(43, 30, "other", 1.0)};
    fail = true;
    EXPECT_THROW(static_cast<void>(monitor.observeProcesses(at(2), other)), std::runtime_error);
    EXPECT_EQ(monitor.publication()->activeCount, 1U);
    fail = false;
    EXPECT_TRUE(monitor.observeProcesses(at(3), other));
    EXPECT_EQ(monitor.publication()->activeCount, 0U);
    EXPECT_TRUE(monitor.publication()->records.front().processExited);
}
TEST(AlertTapTest, WakesTheUiOnlyWhenTheAlertsChanged)
{
    bool changed = true;
    bool fail = false;
    AlertTap tap(
        [&]
        {
            if (fail)
            {
                throw std::runtime_error("no reading");
            }
            return changed;
        });
    EXPECT_FALSE(tap.lastSampleMayHavePublished());
    tap.sample();
    EXPECT_TRUE(tap.lastSampleMayHavePublished());
    fail = true;
    EXPECT_THROW(tap.sample(), std::runtime_error);
    EXPECT_FALSE(tap.lastSampleMayHavePublished());
    fail = false;
    changed = false;
    tap.sample();
    EXPECT_FALSE(tap.lastSampleMayHavePublished());
}

} // namespace
} // namespace Domain
