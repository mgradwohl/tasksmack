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
#include <iterator>
#include <map>
#include <optional>
#include <ranges>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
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

    /// The value was read but can't be told yet (#5302): the alert or the wait for one stays as it is, and the missed
    /// readings before it no longer count.
    void observePending() noexcept
    {
        m_MissedReadings = 0;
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
///
/// A sample is taken in two steps, so that a caller can publish what it changed in between: propose() works out the
/// next state beside the current one, and commit() makes it current. A proposal that isn't committed (the publication
/// threw) is forgotten by the next one, which finds the same changes again. Neither step allocates unless a process
/// goes over the threshold, or an alert starts or ends (#5320).
class ProcessAlertWatch
{
  public:
    /// One listed process.
    struct Reading
    {
        std::int32_t pid = 0;
        std::uint64_t startTimeTicks = 0; ///< With the PID, which process it is: a reused PID is another one
        std::string_view name;
        std::optional<double> value; ///< None: listed, but not measured
        bool pending = false;        ///< Read, but its value needs more reads (#5302): neither a value nor a missed one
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

    /// Works out what every process listed at @p now changes, for commit() to keep. A process no longer listed has
    /// exited, which ends its alert at once. An empty list is a read that failed (a probe has at least its own process
    /// to list), so it is no reading of any process. If it throws (no memory), no alert has changed.
    /// @param processes Any range; @p toReading gives each element's Reading, or none for one that isn't watched.
    /// @return What starts and ends, in no particular order.
    template<typename Processes, typename ToReading>
        requires std::ranges::input_range<const Processes> &&
                 std::is_invocable_r_v<std::optional<Reading>, const ToReading&, std::ranges::range_reference_t<const Processes>>
    [[nodiscard]] std::vector<Event>
    propose(const AlertRule& rule, std::chrono::steady_clock::time_point now, const Processes& processes, const ToReading& toReading)
    {
        std::vector<Event> events;
        // Entries a proposal added that was never committed: without this they would pile up while no publication succeeds.
        std::erase_if(m_Entries, [](const auto& item) { return item.second.watch.idle(); });
        for (auto& [identity, entry] : m_Entries)
        {
            entry.proposed = AlertWatch{};
            entry.listed = false;
        }
        bool anyListed = false;
        for (const auto& process : processes)
        {
            const std::optional<Reading> reading = toReading(process);
            if (!reading.has_value())
            {
                continue;
            }
            anyListed = true;
            const Identity identity{reading->pid, reading->startTimeTicks};
            auto it = m_Entries.find(identity);
            if (it == m_Entries.end())
            {
                const bool over = reading->value.has_value() && *reading->value >= rule.threshold; // false for NaN
                if (!over)
                {
                    continue;
                }
                it = m_Entries.try_emplace(identity).first; // idle until commit(), so it counts for nothing yet
            }
            Entry& entry = it->second;
            entry.name = reading->name; // an exec() renames it
            entry.listed = true;
            entry.proposed = entry.watch;
            if (reading->pending)
            {
                entry.proposed.observePending();
                continue;
            }
            const AlertChange change = entry.proposed.observe(rule, now, reading->value);
            if (change != AlertChange::None)
            {
                events.push_back(eventOf(change, identity, entry, entry.proposed, false));
            }
        }
        for (auto& [identity, entry] : m_Entries)
        {
            if (!anyListed)
            {
                entry.proposed = entry.watch;
                if (entry.proposed.observe(rule, now, std::nullopt) == AlertChange::EndedUnread)
                {
                    events.push_back(eventOf(AlertChange::EndedUnread, identity, entry, entry.proposed, false));
                }
            }
            else if (!entry.listed && entry.watch.active())
            {
                events.push_back(eventOf(AlertChange::Ended, identity, entry, entry.watch, true));
            }
        }
        return events;
    }

    /// Makes the last propose()'s state the current one. Call it once for each propose(), right after it.
    void commit() noexcept
    {
        for (auto it = m_Entries.begin(); it != m_Entries.end();)
        {
            it->second.watch = it->second.proposed;
            it = it->second.watch.idle() ? m_Entries.erase(it) : std::next(it);
        }
    }

    /// propose() and commit() in one, for a caller with nothing to do in between. If it throws, no alert has changed.
    [[nodiscard]] std::vector<Event>
    observe(const AlertRule& rule, std::chrono::steady_clock::time_point now, std::span<const Reading> processes)
    {
        std::vector<Event> events = propose(rule, now, processes, [](const Reading& reading) { return std::optional(reading); });
        commit();
        return events;
    }

    /// AlertWatch::peak() of a process with an alert or waiting for one; none for any other.
    [[nodiscard]] std::optional<double> peak(std::int32_t pid, std::uint64_t startTimeTicks) const
    {
        const auto it = m_Entries.find(Identity{pid, startTimeTicks});
        return it == m_Entries.end() ? std::nullopt : peakOf(it->second.watch);
    }

    /// peak() as it will be after commit().
    [[nodiscard]] std::optional<double> proposedPeak(std::int32_t pid, std::uint64_t startTimeTicks) const
    {
        const auto it = m_Entries.find(Identity{pid, startTimeTicks});
        return it == m_Entries.end() ? std::nullopt : peakOf(it->second.proposed);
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
        AlertWatch watch;    ///< Idle only between a propose() that added the entry and its commit()
        AlertWatch proposed; ///< The next watch; idle: the entry goes
        std::string name;    ///< The newest seen, committed or not
        bool listed = false; ///< In the list the last propose() took in
    };

    [[nodiscard]] static std::optional<double> peakOf(const AlertWatch& watch) noexcept
    {
        return watch.idle() ? std::nullopt : std::optional(watch.peak());
    }

    [[nodiscard]] static Event
    eventOf(AlertChange change, const Identity& identity, const Entry& entry, const AlertWatch& watch, bool exited)
    {
        return {
            .change = change,
            .pid = identity.first,
            .startTimeTicks = identity.second,
            .name = entry.name,
            .peak = watch.peak(),
            .exited = exited,
        };
    }

    std::map<Identity, Entry> m_Entries;
};
} // namespace Domain
