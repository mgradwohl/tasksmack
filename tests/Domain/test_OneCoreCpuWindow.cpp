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

[[nodiscard]] OneCoreCpuWindow::TimePoint at(int milliseconds)
{
    return OneCoreCpuWindow::TimePoint{} + std::chrono::milliseconds(milliseconds);
}

TEST(OneCoreCpuWindowTest, IsTheCpuTimeUsedOverTheTimeThatPassed)
{
    OneCoreCpuWindow window;
    EXPECT_EQ(window.add(at(0), 100.0), std::nullopt) << "a first read has nothing to measure from";
    EXPECT_DOUBLE_EQ(window.add(at(1000), 100.5).value_or(-1.0), 50.0);
    EXPECT_DOUBLE_EQ(window.add(at(2000), 104.5).value_or(-1.0), 400.0) << "four cores, and only since the last read";
    EXPECT_DOUBLE_EQ(window.add(at(7000), 104.5).value_or(-1.0), 0.0);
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
            const std::optional<double> percent = window.add(at(milliseconds), cpu);
            ASSERT_EQ(percent.has_value(), milliseconds >= Sampling::ONE_CORE_CPU_WINDOW_MS) << read;
            if (percent.has_value())
            {
                ASSERT_GE(*percent, 97.0) << read;
                ASSERT_LE(*percent, 103.0) << read;
            }
        }
    }
}

TEST(OneCoreCpuWindowTest, ALowerCpuTimeStartsAgain)
{
    OneCoreCpuWindow window;
    static_cast<void>(window.add(at(0), 10.0));
    ASSERT_TRUE(window.add(at(1000), 11.0).has_value());
    EXPECT_EQ(window.add(at(2000), 3.0), std::nullopt);
    EXPECT_DOUBLE_EQ(window.add(at(3000), 3.25).value_or(-1.0), 25.0);
}

} // namespace
} // namespace Domain
