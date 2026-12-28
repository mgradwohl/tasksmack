#pragma once

// A process's CPU as a share of one core, for its alert (#5302): 100 is one core busy, four busy are 400. It is the CPU
// time used over the time that passed, so no processor count comes into it. Measured over at least
// Sampling::ONE_CORE_CPU_WINDOW_MS, because one low reading starts an alert's wait again: CPU time is counted in ticks of
// 10 to 16 ms, and the time is taken after the whole process scan, whose length varies.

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

    /// Takes in the CPU time the process had used by @p now, in seconds. @return Its share of one core in percent, or
    /// none until the readings span the window, and after a CPU time lower than the last.
    [[nodiscard]] std::optional<double> add(TimePoint now, double cpuSeconds) noexcept
    {
        const Reading reading{.at = now, .cpuSeconds = cpuSeconds};
        if (!m_Started || cpuSeconds < m_Newer.cpuSeconds || now < m_Newer.at)
        {
            m_Started = true;
            m_Older = reading;
            m_Newer = reading;
            return std::nullopt;
        }
        constexpr std::chrono::milliseconds WINDOW{Sampling::ONE_CORE_CPU_WINDOW_MS};
        if (now - m_Newer.at >= WINDOW)
        {
            m_Older = m_Newer;
            m_Newer = reading;
        }
        if (now - m_Older.at < WINDOW)
        {
            return std::nullopt;
        }
        return (cpuSeconds - m_Older.cpuSeconds) / std::chrono::duration<double>(now - m_Older.at).count() * 100.0;
    }

  private:
    struct Reading
    {
        TimePoint at;
        double cpuSeconds = 0.0;
    };
    Reading m_Older; ///< Where the value is measured from
    Reading m_Newer; ///< Where it will be, once this is a window old
    bool m_Started = false;
};

} // namespace Domain
