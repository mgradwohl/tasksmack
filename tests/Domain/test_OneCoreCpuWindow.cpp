/// @file test_OneCoreCpuWindow.cpp
/// @brief A process's CPU as a share of one core (#5302).

#include "Domain/OneCoreCpuWindow.h"

#include <gtest/gtest.h>

#include <chrono>
#include <cmath>
#include <optional>

namespace Domain
{
namespace
{

[[nodiscard]] OneCoreCpuWindow::TimePoint atMs(int milliseconds)
{
    return OneCoreCpuWindow::TimePoint{} + std::chrono::milliseconds(milliseconds);
}

TEST(OneCoreCpuWindowTest, IsTheCpuTimeUsedOverTheTimeThatPassed)
{
    OneCoreCpuWindow window;
    EXPECT_EQ(window.add(atMs(0), 100.0), std::nullopt) << "a first read has nothing to measure from";
    EXPECT_EQ(window.add(atMs(1000), 100.5), std::nullopt) << "too short to measure";
    EXPECT_DOUBLE_EQ(window.add(atMs(4000), 102.0).value_or(-1.0), 50.0);
    EXPECT_DOUBLE_EQ(window.add(atMs(8000), 118.0).value_or(-1.0), 400.0) << "four cores, and only since the last read";
    EXPECT_DOUBLE_EQ(window.add(atMs(13000), 118.0).value_or(-1.0), 0.0);
}

// At the fastest refresh a busy thread's ticks don't line up with the reads, on Linux (10 ms) or Windows (15.625 ms).
TEST(OneCoreCpuWindowTest, ABusyThreadStaysOverTheDefaultLimitAtTheFastestRefresh)
{
    for (const double tick : {0.010, 0.015625})
    {
        SCOPED_TRACE(tick);
        OneCoreCpuWindow window;
        for (int read = 0; read <= 600; ++read)
        {
            const int milliseconds = (read * Sampling::REFRESH_INTERVAL_MIN_MS) + ((read * 7) % 9); // reads come a little late
            const double cpu = std::floor((milliseconds / 1000.0) / tick) * tick;
            const std::optional<double> percent = window.add(atMs(milliseconds), cpu);
            ASSERT_EQ(percent.has_value(), milliseconds >= Sampling::ONE_CORE_CPU_WINDOW_MS) << read;
            if (percent.has_value())
            {
                ASSERT_GE(*percent, 97.0) << read;
                ASSERT_LE(*percent, 103.0) << read;
            }
        }
    }
}

// A process is reached a little later in some scans than in others: that must not start the alert's wait again.
TEST(OneCoreCpuWindowTest, AnUnevenScanDoesNotTakeABusyThreadUnderTheDefaultLimit)
{
    OneCoreCpuWindow window;
    for (int read = 0; read <= 60; ++read)
    {
        const int start = read * Sampling::REFRESH_INTERVAL_DEFAULT_MS;
        const int reachedAfter = read % 7 == 3 ? 160 : 10;
        const std::optional<double> percent = window.add(atMs(start), (start + reachedAfter) / 1000.0);
        if (percent.has_value())
        {
            ASSERT_GE(*percent, 90.0) << read;
        }
    }
}

// On Windows the clock runs on while the machine sleeps.
TEST(OneCoreCpuWindowTest, ALongGapStartsAgainRatherThanReadingAsIdle)
{
    OneCoreCpuWindow window;
    static_cast<void>(window.add(atMs(0), 0.0));
    ASSERT_DOUBLE_EQ(window.add(atMs(2000), 2.0).value_or(-1.0), 100.0);
    constexpr int WOKE = 3'600'000;
    EXPECT_EQ(window.add(atMs(WOKE), 2.0), std::nullopt);
    EXPECT_EQ(window.add(atMs(WOKE + 1000), 2.5), std::nullopt);
    EXPECT_DOUBLE_EQ(window.add(atMs(WOKE + 2000), 3.0).value_or(-1.0), 50.0) << "measured since it woke";
}

TEST(OneCoreCpuWindowTest, ALowerCpuTimeStartsAgain)
{
    OneCoreCpuWindow window;
    static_cast<void>(window.add(atMs(0), 10.0));
    ASSERT_TRUE(window.add(atMs(4000), 11.0).has_value());
    EXPECT_EQ(window.add(atMs(8000), 3.0), std::nullopt);
    EXPECT_DOUBLE_EQ(window.add(atMs(12000), 4.0).value_or(-1.0), 25.0);
}

// Lower than the read before, though not than where the window starts.
TEST(OneCoreCpuWindowTest, ALowerCpuTimeStartsAgainWithinTheWindowToo)
{
    OneCoreCpuWindow window;
    static_cast<void>(window.add(atMs(0), 10.0));
    ASSERT_TRUE(window.add(atMs(2000), 12.0).has_value());
    ASSERT_TRUE(window.add(atMs(3000), 13.0).has_value());
    EXPECT_EQ(window.add(atMs(4000), 12.5), std::nullopt);
    EXPECT_DOUBLE_EQ(window.add(atMs(6000), 13.5).value_or(-1.0), 50.0);
}

} // namespace
} // namespace Domain
