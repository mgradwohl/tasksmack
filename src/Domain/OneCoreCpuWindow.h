#pragma once

// A process's CPU as a share of one core, for its alert (#5302): 100 is one core busy, four busy are 400. It is the CPU
// time used over the time that passed, so no processor count comes into it. Measured over at least
// Sampling::ONE_CORE_CPU_WINDOW_MS, because one low reading starts an alert's wait again: CPU time is counted in ticks of
// 10 to 16 ms, and a process is read a little earlier or later in each scan.

#include "Domain/SamplingConfig.h"

#include <chrono>
#include <optional>

namespace Domain
{

/// One process's window. Slides: at a fast refresh every reading gives a value, over one to two windows' time.
class OneCoreCpuWindow
{
  public:
    using TimePoint = std::chrono::steady_clock::time_point;

    /// Takes in the CPU time the process had used by @p now, in seconds; @p now is when it was read.
    /// @return Its share of one core in percent, or none until the readings span the window, and after a CPU time lower
    /// than the last. After a long gap, the last share until they span it again: a run of nones would end an alert.
    [[nodiscard]] std::optional<double> add(TimePoint now, double cpuSeconds) noexcept
    {
        const Reading reading{.at = now, .cpuSeconds = cpuSeconds};
        // A gap this long is a stall, or on Windows (whose steady_clock counts it) the machine asleep: as AlertWatch does,
        // begin again rather than divide by it.
        constexpr std::chrono::milliseconds MAX_GAP{Sampling::ALERT_MAX_READING_GAP_MS};
        const bool afterGap = m_LastAt.has_value() && now - *m_LastAt > MAX_GAP;
        const bool restart = !m_LastAt.has_value() || afterGap || now < *m_LastAt || cpuSeconds < m_Newer.cpuSeconds;
        m_LastAt = now;
        const double before = m_Newer.cpuSeconds;
        if (restart)
        {
            m_Older = reading;
            m_Newer = reading;
            if (!afterGap || cpuSeconds < before)
            {
                m_Percent.reset();
            }
            return m_Percent;
        }
        constexpr std::chrono::milliseconds WINDOW{Sampling::ONE_CORE_CPU_WINDOW_MS};
        if (now - m_Newer.at >= WINDOW)
        {
            m_Older = m_Newer;
            m_Newer = reading;
        }
        if (now - m_Older.at < WINDOW)
        {
            return m_Percent;
        }
        m_Percent = (cpuSeconds - m_Older.cpuSeconds) / std::chrono::duration<double>(now - m_Older.at).count() * 100.0;
        return m_Percent;
    }

  private:
    struct Reading
    {
        TimePoint at;
        double cpuSeconds = 0.0;
    };
    Reading m_Older; ///< Where the value is measured from
    Reading m_Newer; ///< Where it will be, once this is a window old
    std::optional<TimePoint> m_LastAt;
    std::optional<double> m_Percent; ///< The last share measured
};

} // namespace Domain
