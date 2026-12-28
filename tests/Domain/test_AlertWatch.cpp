/// @file test_AlertWatch.cpp
/// @brief When an alert starts and ends (#3078): the hold on both sides of the threshold, missing readings, gaps,
/// and the per-process watch's exits and reused PIDs.

#include "Domain/AlertWatch.h"
#include "Domain/SamplingConfig.h"

#include <gtest/gtest.h>

#include <chrono>
#include <cstdint>
#include <limits>
#include <optional>
#include <string_view>
#include <vector>

namespace Domain
{
namespace
{

using std::chrono::seconds;
using Clock = std::chrono::steady_clock;

constexpr AlertRule OVER_90_FOR_10S{.threshold = 90.0, .hold = seconds(10)};

[[nodiscard]] Clock::time_point atSecond(int second)
{
    return Clock::time_point{} + seconds(1000 + second);
}

/// Feeds @p value once a second from @p from to @p to inclusive; the second of the first change, or none.
[[nodiscard]] std::optional<int> firstChange(AlertWatch& watch, int from, int to, std::optional<double> value, AlertChange expected)
{
    std::optional<int> changed;
    for (int second = from; second <= to; ++second)
    {
        const AlertChange change = watch.observe(OVER_90_FOR_10S, atSecond(second), value);
        if (change != AlertChange::None)
        {
            EXPECT_EQ(change, expected) << second;
            EXPECT_FALSE(changed.has_value()) << "one change, not another at " << second;
            changed = second;
        }
    }
    return changed;
}

TEST(AlertWatchTest, StartsAfterTheHoldAndEndsAfterAsLongUnder)
{
    AlertWatch watch;
    EXPECT_EQ(firstChange(watch, 0, 5, 50.0, AlertChange::Started), std::nullopt);
    EXPECT_TRUE(watch.idle());
    EXPECT_EQ(firstChange(watch, 6, 30, 90.0, AlertChange::Started), 16) << "at the threshold counts as over it";
    EXPECT_TRUE(watch.active());
    EXPECT_EQ(firstChange(watch, 31, 60, 89.9, AlertChange::Ended), 41);
    EXPECT_FALSE(watch.active());
    EXPECT_TRUE(watch.idle());
}

TEST(AlertWatchTest, AShortSpikeOrDipChangesNothing)
{
    AlertWatch watch;
    EXPECT_EQ(firstChange(watch, 0, 9, 99.0, AlertChange::Started), std::nullopt);
    EXPECT_EQ(firstChange(watch, 10, 10, 10.0, AlertChange::Started), std::nullopt);
    EXPECT_EQ(firstChange(watch, 11, 20, 99.0, AlertChange::Started), std::nullopt) << "the wait began again";
    EXPECT_EQ(firstChange(watch, 21, 21, 99.0, AlertChange::Started), 21);
    EXPECT_EQ(firstChange(watch, 22, 30, 10.0, AlertChange::Ended), std::nullopt);
    EXPECT_EQ(firstChange(watch, 31, 31, 99.0, AlertChange::Ended), std::nullopt);
    EXPECT_TRUE(watch.active());
}

TEST(AlertWatchTest, NoHoldChangesAtOnce)
{
    AlertWatch watch;
    const AlertRule rule{.threshold = 80.0, .hold = {}};
    EXPECT_EQ(watch.observe(rule, atSecond(0), 85.0), AlertChange::Started);
    EXPECT_EQ(watch.observe(rule, atSecond(1), 85.0), AlertChange::None);
    EXPECT_EQ(watch.observe(rule, atSecond(2), 79.0), AlertChange::Ended);
}

TEST(AlertWatchTest, AMissingReadingNeitherStartsNorEndsAndRestartsTheWait)
{
    AlertWatch watch;
    EXPECT_EQ(firstChange(watch, 0, 9, 99.0, AlertChange::Started), std::nullopt);
    EXPECT_EQ(firstChange(watch, 10, 10, std::nullopt, AlertChange::Started), std::nullopt);
    EXPECT_EQ(firstChange(watch, 11, 25, 99.0, AlertChange::Started), 21);
    EXPECT_EQ(firstChange(watch, 26, 27, std::numeric_limits<double>::quiet_NaN(), AlertChange::Ended), std::nullopt);
    EXPECT_TRUE(watch.active()) << "two missed readings are a blip: they don't say the machine cooled down";
}

// #5301: an alert that is on ends once nothing has been read for Sampling::ALERT_MISSED_READINGS_TO_END samples in a row,
// so a sensor that went away or a read that keeps failing doesn't leave it on for good.
TEST(AlertWatchTest, AnAlertWithNothingReadForThreeSamplesEndsUnread)
{
    static_assert(Sampling::ALERT_MISSED_READINGS_TO_END == 3);
    AlertWatch watch;
    ASSERT_EQ(firstChange(watch, 0, 10, 99.0, AlertChange::Started), 10);
    EXPECT_EQ(firstChange(watch, 11, 12, std::nullopt, AlertChange::EndedUnread), std::nullopt);
    EXPECT_EQ(firstChange(watch, 13, 13, 99.0, AlertChange::Ended), std::nullopt) << "a reading between counts again from 0";
    EXPECT_EQ(firstChange(watch, 14, 20, std::numeric_limits<double>::quiet_NaN(), AlertChange::EndedUnread), 16);
    EXPECT_FALSE(watch.active());
    EXPECT_TRUE(watch.idle());
    EXPECT_DOUBLE_EQ(watch.peak(), 99.0);
    EXPECT_EQ(firstChange(watch, 21, 30, std::nullopt, AlertChange::Started), std::nullopt) << "nothing read starts nothing";
    EXPECT_EQ(firstChange(watch, 31, 41, 99.0, AlertChange::Started), 41) << "once it reads again, a new alert can start";
}

TEST(AlertWatchTest, ALongGapBetweenReadingsIsNotTimeOverTheThreshold)
{
    AlertWatch watch;
    const AlertRule rule{.threshold = 90.0, .hold = seconds(60)};
    EXPECT_EQ(watch.observe(rule, atSecond(0), 99.0), AlertChange::None);
    EXPECT_EQ(watch.observe(rule, atSecond(3600), 99.0), AlertChange::None) << "nothing was read for an hour";
    const Clock::duration longest = std::chrono::milliseconds(Sampling::ALERT_MAX_READING_GAP_MS);
    Clock::time_point now = atSecond(3600);
    while (now - atSecond(3600) < rule.hold)
    {
        now += longest; // the slowest sampling still counted
    }
    Clock::time_point next = atSecond(3600) + longest;
    AlertChange change = AlertChange::None;
    while (next < now)
    {
        EXPECT_EQ(watch.observe(rule, next, 99.0), AlertChange::None);
        next += longest;
    }
    change = watch.observe(rule, now, 99.0);
    EXPECT_EQ(change, AlertChange::Started);
}

TEST(AlertWatchTest, ANewThresholdStartsTheWaitAgain)
{
    AlertWatch watch;
    const AlertRule low{.threshold = 50.0, .hold = seconds(5)};
    const AlertRule high{.threshold = 90.0, .hold = seconds(5)};
    static_cast<void>(watch.observe(low, atSecond(0), 60.0));
    static_cast<void>(watch.observe(low, atSecond(4), 60.0));
    EXPECT_EQ(watch.observe(high, atSecond(5), 95.0), AlertChange::None) << "one spike isn't five seconds over the new threshold";
    EXPECT_EQ(watch.observe(high, atSecond(10), 95.0), AlertChange::Started);

    static_cast<void>(watch.observe(high, atSecond(11), 80.0));
    EXPECT_EQ(watch.observe(low, atSecond(16), 40.0), AlertChange::None) << "nor is one dip five seconds under it";
    EXPECT_TRUE(watch.active());
    EXPECT_EQ(watch.observe(low, atSecond(21), 40.0), AlertChange::Ended);
}

TEST(AlertWatchTest, PeakIsTheHighestSinceTheCrossing)
{
    AlertWatch watch;
    const AlertRule rule{.threshold = 90.0, .hold = seconds(1)};
    static_cast<void>(watch.observe(rule, atSecond(0), 97.0));
    static_cast<void>(watch.observe(rule, atSecond(1), 92.0));
    EXPECT_DOUBLE_EQ(watch.peak(), 97.0) << "the wait counts";
    static_cast<void>(watch.observe(rule, atSecond(2), 99.0));
    static_cast<void>(watch.observe(rule, atSecond(3), 10.0));
    EXPECT_EQ(watch.observe(rule, atSecond(4), 10.0), AlertChange::Ended);
    EXPECT_DOUBLE_EQ(watch.peak(), 99.0) << "still there to report once it has ended";
    static_cast<void>(watch.observe(rule, atSecond(5), 91.0));
    EXPECT_DOUBLE_EQ(watch.peak(), 91.0) << "the next one starts afresh";
}

TEST(AlertWatchTest, PeakCountsReadingsUnderARaisedThreshold)
{
    AlertWatch watch;
    const AlertRule low{.threshold = 50.0, .hold = {}};
    const AlertRule high{.threshold = 90.0, .hold = seconds(2)};
    ASSERT_EQ(watch.observe(low, atSecond(0), 60.0), AlertChange::Started);
    static_cast<void>(watch.observe(high, atSecond(1), 80.0));
    static_cast<void>(watch.observe(high, atSecond(2), 75.0));
    EXPECT_EQ(watch.observe(high, atSecond(3), 70.0), AlertChange::Ended);
    EXPECT_DOUBLE_EQ(watch.peak(), 80.0);
}

[[nodiscard]] ProcessAlertWatch::Reading
processReading(std::uint64_t startTicks, std::int32_t pid, std::string_view name, std::optional<double> value)
{
    return {.pid = pid, .startTimeTicks = startTicks, .name = name, .value = value};
}

TEST(ProcessAlertWatchTest, EachProcessHasItsOwnAlert)
{
    ProcessAlertWatch watch;
    const AlertRule rule{.threshold = 50.0, .hold = seconds(2)};
    EXPECT_TRUE(
        watch.observe(rule, atSecond(0), std::vector{processReading(1, 10, "busy", 80.0), processReading(2, 20, "calm", 1.0)}).empty());
    EXPECT_TRUE(
        watch.observe(rule, atSecond(1), std::vector{processReading(1, 10, "busy", 70.0), processReading(2, 20, "calm", 60.0)}).empty());
    std::vector<ProcessAlertWatch::Event> events =
        watch.observe(rule, atSecond(2), std::vector{processReading(1, 10, "busy", 70.0), processReading(2, 20, "calm", 1.0)});
    ASSERT_EQ(events.size(), 1U);
    EXPECT_EQ(events[0].change, AlertChange::Started);
    EXPECT_EQ(events[0].pid, 10);
    EXPECT_EQ(events[0].name, "busy");
    EXPECT_DOUBLE_EQ(events[0].peak, 80.0);
    EXPECT_FALSE(events[0].exited);
    EXPECT_EQ(watch.activeCount(), 1U);

    EXPECT_TRUE(watch.observe(rule, atSecond(3), std::vector{processReading(1, 10, "busy", 1.0)}).empty());
    events = watch.observe(rule, atSecond(5), std::vector{processReading(1, 10, "busy", 1.0)});
    ASSERT_EQ(events.size(), 1U);
    EXPECT_EQ(events[0].change, AlertChange::Ended);
    EXPECT_FALSE(events[0].exited);
    EXPECT_EQ(watch.activeCount(), 0U);
}

TEST(ProcessAlertWatchTest, AnExitEndsTheAlertAndAReusedPidIsAnotherProcess)
{
    ProcessAlertWatch watch;
    const AlertRule rule{.threshold = 50.0, .hold = seconds(1)};
    static_cast<void>(
        watch.observe(rule, atSecond(0), std::vector{processReading(1, 10, "first", 80.0), processReading(2, 20, "waiting", 80.0)}));
    ASSERT_EQ(watch.observe(rule, atSecond(1), std::vector{processReading(1, 10, "first", 80.0)}).size(), 1U)
        << "the one that exited while it waited never had an alert to end";

    const std::vector<ProcessAlertWatch::Event> events =
        watch.observe(rule, atSecond(2), std::vector{processReading(3, 10, "second", 80.0)});
    ASSERT_EQ(events.size(), 1U);
    EXPECT_EQ(events[0].change, AlertChange::Ended);
    EXPECT_EQ(events[0].name, "first");
    EXPECT_TRUE(events[0].exited);
    EXPECT_EQ(watch.activeCount(), 0U) << "the new process waits out its own hold";
}

TEST(ProcessAlertWatchTest, EventsSayWhichProcessHadAReusedPid)
{
    ProcessAlertWatch watch;
    const AlertRule rule{.threshold = 50.0, .hold = {}};
    const std::vector<ProcessAlertWatch::Event> first =
        watch.observe(rule, atSecond(0), std::vector{processReading(111, 10, "same", 80.0)});
    ASSERT_EQ(first.size(), 1U);
    EXPECT_EQ(first[0].startTimeTicks, 111U);

    const std::vector<ProcessAlertWatch::Event> events =
        watch.observe(rule, atSecond(1), std::vector{processReading(222, 10, "same", 80.0)});
    ASSERT_EQ(events.size(), 2U);
    for (const ProcessAlertWatch::Event& event : events)
    {
        EXPECT_EQ(event.pid, 10);
        EXPECT_EQ(event.startTimeTicks, event.change == AlertChange::Started ? 222U : 111U);
        EXPECT_EQ(event.exited, event.change == AlertChange::Ended);
    }
}

TEST(ProcessAlertWatchTest, AnEmptyListIsAFailedReadNotEveryProcessExiting)
{
    ProcessAlertWatch watch;
    const AlertRule rule{.threshold = 50.0, .hold = seconds(2)};
    static_cast<void>(watch.observe(rule, atSecond(0), std::vector{processReading(1, 10, "busy", 80.0)}));
    ASSERT_EQ(
        watch.observe(rule, atSecond(2), std::vector{processReading(1, 10, "busy", 80.0), processReading(2, 20, "waiting", 80.0)}).size(),
        1U);
    EXPECT_TRUE(watch.observe(rule, atSecond(3), {}).empty());
    EXPECT_EQ(watch.activeCount(), 1U);
    EXPECT_TRUE(
        watch.observe(rule, atSecond(4), std::vector{processReading(1, 10, "busy", 80.0), processReading(2, 20, "waiting", 80.0)}).empty())
        << "no second alert for the first, and the other's wait started again";
    EXPECT_EQ(
        watch.observe(rule, atSecond(6), std::vector{processReading(1, 10, "busy", 80.0), processReading(2, 20, "waiting", 80.0)}).size(),
        1U);
}

TEST(ProcessAlertWatchTest, FailedReadsInARowEndEveryAlertUnread)
{
    ProcessAlertWatch watch;
    const AlertRule rule{.threshold = 50.0, .hold = {}};
    ASSERT_EQ(watch.observe(rule, atSecond(0), std::vector{processReading(1, 10, "busy", 80.0)}).size(), 1U);
    EXPECT_TRUE(watch.observe(rule, atSecond(1), {}).empty());
    EXPECT_TRUE(watch.observe(rule, atSecond(2), {}).empty());
    const std::vector<ProcessAlertWatch::Event> ended = watch.observe(rule, atSecond(3), {});
    ASSERT_EQ(ended.size(), 1U);
    EXPECT_EQ(ended.front().change, AlertChange::EndedUnread);
    EXPECT_EQ(ended.front().pid, 10);
    EXPECT_EQ(ended.front().startTimeTicks, 1U);
    EXPECT_EQ(ended.front().name, "busy");
    EXPECT_FALSE(ended.front().exited);
    EXPECT_EQ(watch.activeCount(), 0U);
    EXPECT_EQ(watch.peak(10, 1), std::nullopt) << "its entry is gone";
}

TEST(ProcessAlertWatchTest, AProcessNotMeasuredKeepsItsAlert)
{
    ProcessAlertWatch watch;
    const AlertRule rule{.threshold = 50.0, .hold = {}};
    ASSERT_EQ(watch.observe(rule, atSecond(0), std::vector{processReading(1, 10, "busy", 80.0)}).size(), 1U);
    EXPECT_TRUE(watch.observe(rule, atSecond(1), std::vector{processReading(1, 10, "busy", std::nullopt)}).empty());
    EXPECT_EQ(watch.activeCount(), 1U);
    EXPECT_TRUE(
        watch.observe(rule, atSecond(2), std::vector{processReading(2, 11, "new", std::numeric_limits<double>::quiet_NaN())}).size() == 1U)
        << "only the exit";
}

// #5320: propose() leaves the current state alone, so a caller whose publication failed finds the same changes again.
TEST(ProcessAlertWatchTest, AProposalNotCommittedIsFoundAgain)
{
    ProcessAlertWatch watch;
    const AlertRule rule{.threshold = 50.0, .hold = {}};
    const auto asIs = [](const ProcessAlertWatch::Reading& reading)
    {
        return std::optional(reading);
    };
    const std::vector busy{processReading(1, 10, "busy", 80.0)};
    ASSERT_EQ(watch.propose(rule, atSecond(0), busy, asIs).size(), 1U);
    EXPECT_EQ(watch.activeCount(), 0U);
    EXPECT_EQ(watch.peak(10, 1), std::nullopt);
    EXPECT_DOUBLE_EQ(watch.proposedPeak(10, 1).value_or(0.0), 80.0);

    const std::vector<ProcessAlertWatch::Event> again = watch.propose(rule, atSecond(1), busy, asIs);
    ASSERT_EQ(again.size(), 1U);
    EXPECT_EQ(again.front().change, AlertChange::Started);
    watch.commit();
    EXPECT_EQ(watch.activeCount(), 1U);
    EXPECT_DOUBLE_EQ(watch.peak(10, 1).value_or(0.0), 80.0);

    const std::vector other{processReading(2, 20, "other", 1.0)};
    ASSERT_EQ(watch.propose(rule, atSecond(2), other, asIs).size(), 1U);
    EXPECT_EQ(watch.activeCount(), 1U) << "the exit isn't kept yet";
    EXPECT_EQ(watch.proposedPeak(10, 1), std::nullopt);
    const std::vector<ProcessAlertWatch::Event> exit = watch.propose(rule, atSecond(3), other, asIs);
    ASSERT_EQ(exit.size(), 1U);
    EXPECT_TRUE(exit.front().exited);
    EXPECT_DOUBLE_EQ(exit.front().peak, 80.0);
    watch.commit();
    EXPECT_EQ(watch.activeCount(), 0U);
    EXPECT_EQ(watch.peak(10, 1), std::nullopt);
}

TEST(ProcessAlertWatchTest, AProcessGoneBeforeItsFirstProposalWasKeptLeavesNothing)
{
    ProcessAlertWatch watch;
    const AlertRule rule{.threshold = 50.0, .hold = {}};
    const auto asIs = [](const ProcessAlertWatch::Reading& reading)
    {
        return std::optional(reading);
    };
    ASSERT_EQ(watch.propose(rule, atSecond(0), std::vector{processReading(1, 10, "busy", 80.0)}, asIs).size(), 1U);
    EXPECT_TRUE(watch.observe(rule, atSecond(1), std::vector{processReading(2, 20, "other", 1.0)}).empty())
        << "no alert was kept, so none ends";
    EXPECT_EQ(watch.proposedPeak(10, 1), std::nullopt);
}

TEST(ProcessAlertWatchTest, AListWithNothingToWatchIsAFailedRead)
{
    ProcessAlertWatch watch;
    const AlertRule rule{.threshold = 50.0, .hold = {}};
    const std::vector busy{processReading(1, 10, "busy", 80.0)};
    ASSERT_EQ(watch.observe(rule, atSecond(0), busy).size(), 1U);
    const auto none = [](const ProcessAlertWatch::Reading&)
    {
        return std::optional<ProcessAlertWatch::Reading>{};
    };
    EXPECT_TRUE(watch.propose(rule, atSecond(1), busy, none).empty()) << "not an exit";
    watch.commit();
    EXPECT_EQ(watch.activeCount(), 1U);
}

TEST(ProcessAlertWatchTest, AnEventHasTheNameAnExecGaveTheProcess)
{
    ProcessAlertWatch watch;
    const AlertRule rule{.threshold = 50.0, .hold = {}};
    ASSERT_EQ(watch.observe(rule, atSecond(0), std::vector{processReading(1, 10, "shell", 80.0)}).size(), 1U);
    EXPECT_TRUE(watch.observe(rule, atSecond(1), std::vector{processReading(1, 10, "program", 80.0)}).empty());
    const std::vector<ProcessAlertWatch::Event> ended = watch.observe(rule, atSecond(2), std::vector{processReading(2, 20, "other", 1.0)});
    ASSERT_EQ(ended.size(), 1U);
    EXPECT_EQ(ended.front().name, "program");
}
} // namespace
} // namespace Domain
