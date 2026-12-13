#pragma once

// When an alert starts and ends (#3078). A rule is a threshold and how long a value must stay at or over it; the
// alert ends once the value has stayed under it for as long, so a value hovering at the threshold doesn't start a new
// alert every few samples. Pure: the caller gives the readings and their times, so there is no clock, probe or lock
// here. One thread at a time.
//
// - No reading (a sensor that failed, a process's first sample) neither starts nor ends an alert, and starts the wait
//   again: time nobody measured is not time spent over the threshold.
// - Nor does a long gap between two readings (the machine slept): Sampling::ALERT_MAX_READING_GAP_MS.

#include "Domain/SamplingConfig.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Domain
{

/// What a user sets for one metric: its unit is the readings' own (a percentage, degrees Celsius).
struct AlertRule
{
    double threshold = 0.0;
    /// How long a value must stay at or over the threshold to start the alert, and under it to end it. Zero: at once.
    std::chrono::steady_clock::duration hold{};

    [[nodiscard]] bool operator==(const AlertRule&) const = default;
};

/// What a reading did to an alert.
enum class AlertChange : std::uint8_t
{
    None,
    Started,
    Ended,
};

/// One rule watching one value.
class AlertWatch
{
  public:
    /// Takes in the reading at @p now (none or NaN: no reading), which must not be earlier than the last one.
    [[nodiscard]] AlertChange
    observe(const AlertRule& rule, std::chrono::steady_clock::time_point now, std::optional<double> value) noexcept
    {
        if (!value.has_value() || std::isnan(*value))
        {
            m_CrossedAt.reset();
            m_LastReadingAt.reset();
            return AlertChange::None;
        }
        constexpr std::chrono::milliseconds MAX_GAP{Sampling::ALERT_MAX_READING_GAP_MS};
        if (m_LastReadingAt.has_value() && now - *m_LastReadingAt > MAX_GAP)
        {
            m_CrossedAt.reset();
        }
        m_LastReadingAt = now;

        const bool over = *value >= rule.threshold;
        if (over)
        {
            const bool first = !m_Active && !m_CrossedAt.has_value();
            m_Peak = first ? *value : std::max(m_Peak, *value);
        }
        if (over == m_Active)
        {
            m_CrossedAt.reset(); // back on the side it was on: the wait starts again at the next crossing
            return AlertChange::None;
        }
        if (!m_CrossedAt.has_value())
        {
            m_CrossedAt = now;
        }
        if (now - *m_CrossedAt < rule.hold)
        {
            return AlertChange::None;
        }
        m_CrossedAt.reset();
        m_Active = over;
        return over ? AlertChange::Started : AlertChange::Ended;
    }

    /// Whether the alert has started and not ended.
    [[nodiscard]] bool active() const noexcept
    {
        return m_Active;
    }

    /// Whether there is nothing to remember: no alert, and no wait for one.
    [[nodiscard]] bool idle() const noexcept
    {
        return !m_Active && !m_CrossedAt.has_value();
    }

    /// The highest reading since the value last crossed the threshold, the wait included.
    [[nodiscard]] double peak() const noexcept
    {
        return m_Peak;
    }

  private:
    std::optional<std::chrono::steady_clock::time_point> m_CrossedAt; ///< When the value went to the other side
    std::optional<std::chrono::steady_clock::time_point> m_LastReadingAt;
    double m_Peak = 0.0;
    bool m_Active = false;
};

/// One rule watching every process's value: an alert per process. Remembers only the processes at or over the
/// threshold, or with an alert, so a quiet machine's few hundred processes cost a comparison each.
class ProcessAlertWatch
{
  public:
    /// One listed process.
    struct Reading
    {
        std::uint64_t key = 0; ///< ProcessSnapshot::uniqueKey, so a reused PID is another process
        std::int32_t pid = 0;
        std::string_view name;
        std::optional<double> value; ///< None: listed, but not measured yet
    };

    /// An alert that started or ended.
    struct Event
    {
        AlertChange change = AlertChange::None;
        std::int32_t pid = 0;
        std::string name;
        double peak = 0.0;   ///< AlertWatch::peak()
        bool exited = false; ///< Ended because the process did
    };

    /// Takes in every process listed at @p now. A process no longer listed has exited, which ends its alert at once.
    /// @return What started and ended, in no particular order.
    [[nodiscard]] std::vector<Event>
    observe(const AlertRule& rule, std::chrono::steady_clock::time_point now, std::span<const Reading> processes)
    {
        std::vector<Event> events;
        std::map<std::uint64_t, Entry> still;
        for (const Reading& process : processes)
        {
            const auto known = m_Entries.find(process.key);
            const bool over = process.value.has_value() && *process.value >= rule.threshold; // false for NaN
            if (known == m_Entries.end() && !over)
            {
                continue;
            }
            Entry entry = (known != m_Entries.end()) ? std::move(known->second) : Entry{.watch = {}, .pid = process.pid, .name = {}};
            if (known != m_Entries.end())
            {
                m_Entries.erase(known);
            }
            entry.name = process.name; // an exec() renames it
            const AlertChange change = entry.watch.observe(rule, now, process.value);
            if (change != AlertChange::None)
            {
                events.push_back({.change = change, .pid = entry.pid, .name = entry.name, .peak = entry.watch.peak(), .exited = false});
            }
            if (!entry.watch.idle())
            {
                still.insert_or_assign(process.key, std::move(entry));
            }
        }
        for (auto& [key, entry] : m_Entries) // whatever is left wasn't listed
        {
            if (entry.watch.active())
            {
                events.push_back({.change = AlertChange::Ended,
                                  .pid = entry.pid,
                                  .name = std::move(entry.name),
                                  .peak = entry.watch.peak(),
                                  .exited = true});
            }
        }
        m_Entries = std::move(still);
        return events;
    }

    /// How many processes have an alert now.
    [[nodiscard]] std::size_t activeCount() const noexcept
    {
        return static_cast<std::size_t>(std::ranges::count_if(m_Entries, [](const auto& item) { return item.second.watch.active(); }));
    }

  private:
    struct Entry
    {
        AlertWatch watch;
        std::int32_t pid = 0;
        std::string name;
    };
    std::map<std::uint64_t, Entry> m_Entries;
};

} // namespace Domain
