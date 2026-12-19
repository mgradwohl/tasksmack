#pragma once

// When an alert starts and ends (#3078). A rule is a threshold and how long a value must stay at or over it; the
// alert ends once the value has stayed under it for as long, so a value hovering at the threshold doesn't start a new
// alert every few samples. Pure: the caller gives the readings and their times, so there is no clock, probe or lock
// here. One thread at a time.
//
// - No reading (a sensor that failed, a process's first sample) neither starts nor ends an alert, and starts the wait
//   again: time nobody measured is not time spent over the threshold.
// - Nor does a long gap between two readings count towards it (sampling stalled, or a Windows machine slept):
//   Sampling::ALERT_MAX_READING_GAP_MS. Linux's steady_clock stands still while the machine sleeps, so there the gap
//   is not seen and the wait carries on after it, counting only the time awake.
// - A new threshold starts the wait again: time over the old one says nothing about it.

#include "Domain/SamplingConfig.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <set>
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
    EndedUnread, ///< Ended because nothing was read for Sampling::ALERT_MISSED_READINGS_TO_END samples (#5301)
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
            if (m_Active && ++m_MissedReadings >= Sampling::ALERT_MISSED_READINGS_TO_END)
            {
                m_Active = false; // nothing read says it's still over: it stays on no longer (#5301)
                m_MissedReadings = 0;
                return AlertChange::EndedUnread;
            }
            return AlertChange::None;
        }
        m_MissedReadings = 0;
        constexpr std::chrono::milliseconds MAX_GAP{Sampling::ALERT_MAX_READING_GAP_MS};
        if (m_LastReadingAt.has_value() && now - *m_LastReadingAt > MAX_GAP)
        {
            m_CrossedAt.reset();
        }
        m_LastReadingAt = now;
        if (m_Threshold != rule.threshold)
        {
            m_CrossedAt.reset();
            m_Threshold = rule.threshold;
        }

        const bool over = *value >= rule.threshold;
        if (over || m_Active) // an alert's readings under the threshold count too: a raised one can be over the old peak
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

    /// The highest reading since the value last went over the threshold, the wait included, until the alert ended.
    [[nodiscard]] double peak() const noexcept
    {
        return m_Peak;
    }

  private:
    std::optional<std::chrono::steady_clock::time_point> m_CrossedAt; ///< When the value went to the other side
    std::optional<std::chrono::steady_clock::time_point> m_LastReadingAt;
    std::optional<double> m_Threshold; ///< The rule's at the last reading
    double m_Peak = 0.0;
    int m_MissedReadings = 0; ///< Samples in a row with no reading while the alert is on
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
        std::int32_t pid = 0;
        std::uint64_t startTimeTicks = 0; ///< With the PID, which process it is: a reused PID is another one
        std::string_view name;
        std::optional<double> value; ///< None: listed, but not measured yet
    };

    /// An alert that started or ended.
    struct Event
    {
        AlertChange change = AlertChange::None;
        std::int32_t pid = 0;
        std::uint64_t startTimeTicks = 0; ///< With the PID, which process it was: one reading can end a process's alert
                                          ///< and start that of another with its PID
        std::string name;
        double peak = 0.0;   ///< AlertWatch::peak()
        bool exited = false; ///< Ended because the process did
    };

    /// Takes in every process listed at @p now. A process no longer listed has exited, which ends its alert at once. An
    /// empty list is a read that failed (a probe has at least its own process to list), so it is no reading of any
    /// process. If it throws (no memory), nothing has changed.
    /// @return What started and ended, in no particular order.
    [[nodiscard]] std::vector<Event>
    observe(const AlertRule& rule, std::chrono::steady_clock::time_point now, std::span<const Reading> processes)
    {
        std::vector<Event> events;
        if (processes.empty())
        {
            // Judged on a copy, swapped in once every event is built: a throw (no memory) loses no end (#5301 review).
            std::map<Identity, Entry> next = m_Entries;
            for (auto& [identity, entry] : next)
            {
                if (entry.watch.observe(rule, now, std::nullopt) == AlertChange::EndedUnread)
                {
                    events.push_back({
                        .change = AlertChange::EndedUnread,
                        .pid = identity.first,
                        .startTimeTicks = identity.second,
                        .name = entry.name,
                        .peak = entry.watch.peak(),
                        .exited = false,
                    });
                }
            }
            std::erase_if(next, [](const auto& item) { return item.second.watch.idle(); });
            m_Entries.swap(next);
            return events;
        }
        // Built beside the current entries and swapped in at the end, so a throw loses no alert.
        std::map<Identity, Entry> next;
        std::set<Identity> listed;
        for (const Reading& process : processes)
        {
            const Identity identity{process.pid, process.startTimeTicks};
            const auto known = m_Entries.find(identity);
            const bool over = process.value.has_value() && *process.value >= rule.threshold; // false for NaN
            if (known == m_Entries.end() && !over)
            {
                continue;
            }
            Entry entry;
            if (known != m_Entries.end())
            {
                entry.watch = known->second.watch;
                listed.insert(identity);
            }
            entry.name = process.name; // an exec() renames it
            const AlertChange change = entry.watch.observe(rule, now, process.value);
            if (change != AlertChange::None)
            {
                events.push_back({
                    .change = change,
                    .pid = process.pid,
                    .startTimeTicks = process.startTimeTicks,
                    .name = entry.name,
                    .peak = entry.watch.peak(),
                    .exited = false,
                });
            }
            if (!entry.watch.idle())
            {
                next.insert_or_assign(identity, std::move(entry));
            }
        }
        for (const auto& [identity, entry] : m_Entries)
        {
            if (entry.watch.active() && !listed.contains(identity))
            {
                events.push_back({
                    .change = AlertChange::Ended,
                    .pid = identity.first,
                    .startTimeTicks = identity.second,
                    .name = entry.name,
                    .peak = entry.watch.peak(),
                    .exited = true,
                });
            }
        }
        m_Entries.swap(next);
        return events;
    }

    /// AlertWatch::peak() of a process with an alert or waiting for one; none for any other.
    [[nodiscard]] std::optional<double> peak(std::int32_t pid, std::uint64_t startTimeTicks) const
    {
        const auto it = m_Entries.find(Identity{pid, startTimeTicks});
        return it == m_Entries.end() ? std::nullopt : std::optional(it->second.watch.peak());
    }

    /// How many processes have an alert now.
    [[nodiscard]] std::size_t activeCount() const noexcept
    {
        return static_cast<std::size_t>(std::ranges::count_if(m_Entries, [](const auto& item) { return item.second.watch.active(); }));
    }

  private:
    using Identity = std::pair<std::int32_t, std::uint64_t>; ///< PID and start time
    struct Entry
    {
        AlertWatch watch;
        std::string name;
    };
    std::map<Identity, Entry> m_Entries;
};

} // namespace Domain
