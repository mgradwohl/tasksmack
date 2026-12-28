#include "AlertMonitor.h"

#include "Domain/AlertWatch.h"
#include "Domain/ProcessSnapshot.h"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <utility>
#include <vector>

namespace Domain
{

namespace
{

[[nodiscard]] AlertRule ruleOf(const AlertSetting& setting) noexcept
{
    return {.threshold = static_cast<double>(setting.threshold), .hold = std::chrono::seconds(setting.holdSeconds)};
}

/// The alert of @p kind (and, for a process's, that process) that hasn't ended, or nullptr.
[[nodiscard]] AlertRecord* findActive(AlertPublication& list, AlertKind kind, std::int32_t pid, std::uint64_t startTimeTicks)
{
    const auto it = std::ranges::find_if(
        list.records,
        [&](const AlertRecord& record)
        { return record.kind == kind && !record.endedAt.has_value() && record.pid == pid && record.startTimeTicks == startTimeTicks; });
    return it == list.records.end() ? nullptr : &*it;
}

/// Makes room for one more record: the oldest that has ended goes, or the oldest of all when none has.
void makeRoom(std::vector<AlertRecord>& records)
{
    if (records.size() < AlertMonitor::MAX_RECORDS)
    {
        return;
    }
    const auto ended = std::ranges::find_if(records, [](const AlertRecord& record) { return record.endedAt.has_value(); });
    records.erase(ended != records.end() ? ended : records.begin());
}

/// What the watch of a record's alert has as its highest reading; none when it watches it no more.
using PeakOf = std::function<std::optional<double>(const AlertRecord&)>;

/// Whether @p record is a @p kind alert still on whose highest reading has risen past the one it shows.
[[nodiscard]] bool hasRisen(const AlertRecord& record, AlertKind kind, const PeakOf& peakOf)
{
    return record.kind == kind && !record.endedAt.has_value() && peakOf(record).value_or(record.peak) > record.peak;
}

/// The highest readings @p watch has proposed; @p watch must outlive it.
[[nodiscard]] PeakOf proposedPeaksOf(const ProcessAlertWatch& watch)
{
    return [&watch](const AlertRecord& record)
    {
        return watch.proposedPeak(record.pid, record.startTimeTicks);
    };
}

void raisePeaks(std::vector<AlertRecord>& records, AlertKind kind, const PeakOf& peakOf)
{
    for (AlertRecord& record : records)
    {
        if (hasRisen(record, kind, peakOf))
        {
            record.peak = peakOf(record).value_or(record.peak);
        }
    }
}

} // namespace

AlertMonitor::AlertMonitor(WallClock unixSeconds) : m_UnixSeconds(std::move(unixSeconds))
{}

std::int64_t AlertMonitor::systemUnixSeconds()
{
    return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
}

std::shared_ptr<AlertPublication> AlertMonitor::nextLocked() const
{
    auto next = std::make_shared<AlertPublication>(*m_Publication.load());
    ++next->version;
    return next;
}

void AlertMonitor::commitLocked(std::shared_ptr<AlertPublication> next)
{
    next->activeCount = static_cast<std::size_t>(
        std::ranges::count_if(next->records, [](const AlertRecord& record) { return !record.endedAt.has_value(); }));
    m_Publication.commit(std::move(next));
}

bool AlertMonitor::publishRaisedPeaksLocked(AlertKind kind, const PeakOf& peakOf)
{
    const std::shared_ptr<const AlertPublication> current = m_Publication.load();
    if (std::ranges::none_of(current->records, [&](const AlertRecord& record) { return hasRisen(record, kind, peakOf); }))
    {
        return false; // most readings: nothing is copied
    }
    std::shared_ptr<AlertPublication> next = nextLocked();
    raisePeaks(next->records, kind, peakOf);
    commitLocked(std::move(next));
    return true;
}

void AlertMonitor::setSettings(const AlertSettings& settings)
{
    const std::scoped_lock lock(m_Mutex);
    if (settings == m_Settings)
    {
        return;
    }
    std::shared_ptr<AlertPublication> next;
    for (const AlertRecord& record : m_Publication.load()->records)
    {
        if (!record.endedAt.has_value() && !settings[record.kind].enabled)
        {
            next = nextLocked();
            break;
        }
    }
    if (next != nullptr)
    {
        const std::int64_t when = m_UnixSeconds();
        for (AlertRecord& record : next->records)
        {
            if (!record.endedAt.has_value() && !settings[record.kind].enabled)
            {
                record.endedAt = when; // its highest reading is there already: observe() publishes each new one
            }
        }
        commitLocked(std::move(next));
    }
    // Off forgets the wait too: turned on again, an alert starts from nothing.
    for (std::size_t kind = 0; kind < ALERT_KIND_COUNT; ++kind)
    {
        if (!settings.byKind.at(kind).enabled)
        {
            m_Watches.at(kind) = AlertWatch{};
        }
    }
    if (!settings[AlertKind::ProcessCpu].enabled)
    {
        m_ProcessWatch = ProcessAlertWatch{};
    }
    m_Settings = settings;
}

bool AlertMonitor::observe(AlertKind kind, std::chrono::steady_clock::time_point now, std::optional<double> value)
{
    const std::scoped_lock lock(m_Mutex);
    const AlertSetting setting = m_Settings[kind];
    if (!setting.enabled)
    {
        return false;
    }
    // Judged on a copy, kept once the list is published: if that throws (no memory), the next reading judges it again.
    AlertWatch& kept = m_Watches.at(static_cast<std::size_t>(kind));
    AlertWatch watch = kept;
    const AlertChange change = watch.observe(ruleOf(setting), now, value);
    if (change == AlertChange::None)
    {
        const bool raised = publishRaisedPeaksLocked(kind, [&watch](const AlertRecord&) { return std::optional(watch.peak()); });
        kept = watch;
        return raised;
    }
    std::shared_ptr<AlertPublication> next = nextLocked();
    if (change == AlertChange::Started)
    {
        makeRoom(next->records);
        next->records.push_back({
            .id = m_LastId + 1,
            .kind = kind,
            .threshold = setting.threshold,
            .holdSeconds = setting.holdSeconds,
            .peak = watch.peak(),
            .startedAt = m_UnixSeconds(),
            .endedAt = std::nullopt,
            .pid = 0,
            .startTimeTicks = 0,
            .processName = {},
            .processExited = false,
            .unread = false,
        });
        ++m_LastId;
    }
    else if (AlertRecord* const record = findActive(*next, kind, 0, 0); record != nullptr)
    {
        record->endedAt = m_UnixSeconds();
        record->peak = watch.peak();
        record->unread = change == AlertChange::EndedUnread;
    }
    commitLocked(std::move(next));
    kept = watch;
    return true;
}

bool AlertMonitor::noteSource(AlertKind kind, bool found)
{
    const auto index = static_cast<std::size_t>(kind);
    const std::scoped_lock lock(m_Mutex);
    if (m_Publication.load()->unreadable.at(index) == !found)
    {
        return false; // every reading after the first: nothing is copied
    }
    std::shared_ptr<AlertPublication> next = nextLocked();
    next->unreadable.at(index) = !found;
    commitLocked(std::move(next));
    return true;
}

bool AlertMonitor::observeProcesses(std::chrono::steady_clock::time_point now,
                                    std::span<const ProcessSnapshot> processes,
                                    unsigned logicalProcessors)
{
    const std::scoped_lock lock(m_Mutex);
    const AlertSetting setting = m_Settings[AlertKind::ProcessCpu];
    if (!setting.enabled)
    {
        return false;
    }
    const auto cores = static_cast<double>(std::max(logicalProcessors, 1U));
    const auto toReading = [cores](const ProcessSnapshot& process) -> std::optional<ProcessAlertWatch::Reading>
    {
        if (process.cpuTimeIsIdle)
        {
            return std::nullopt; // Windows' System Idle Process: busy whenever the machine isn't
        }
        return ProcessAlertWatch::Reading{
            .pid = process.pid,
            .startTimeTicks = process.startTimeTicks,
            .name = process.name,
            .value = process.cpuPercentMeasured ? std::optional(process.cpuPercent * cores) : std::nullopt,
        };
    };
    // As in observe(): kept once the list is published. If that throws (no memory), the next reading judges it again.
    ProcessAlertWatch& watch = m_ProcessWatch;
    std::vector<ProcessAlertWatch::Event> events = watch.propose(ruleOf(setting), now, processes, toReading);
    const PeakOf peakOf = proposedPeaksOf(watch);
    if (events.empty())
    {
        const bool raised = publishRaisedPeaksLocked(AlertKind::ProcessCpu, peakOf);
        watch.commit();
        return raised;
    }
    // The ends first, so that in a full list makeRoom() lets an alert that ends now go, not one still on.
    std::ranges::stable_partition(events, [](const ProcessAlertWatch::Event& event) { return event.change != AlertChange::Started; });
    std::shared_ptr<AlertPublication> next = nextLocked();
    const std::int64_t when = m_UnixSeconds();
    std::uint64_t lastId = m_LastId;
    for (ProcessAlertWatch::Event& event : events)
    {
        if (event.change == AlertChange::Started)
        {
            makeRoom(next->records);
            next->records.push_back({
                .id = ++lastId,
                .kind = AlertKind::ProcessCpu,
                .threshold = setting.threshold,
                .holdSeconds = setting.holdSeconds,
                .peak = event.peak,
                .startedAt = when,
                .endedAt = std::nullopt,
                .pid = event.pid,
                .startTimeTicks = event.startTimeTicks,
                .processName = std::move(event.name),
                .processExited = false,
                .unread = false,
            });
        }
        else if (AlertRecord* const record = findActive(*next, AlertKind::ProcessCpu, event.pid, event.startTimeTicks); record != nullptr)
        {
            record->endedAt = when;
            record->peak = event.peak;
            record->processExited = event.exited;
            record->unread = event.change == AlertChange::EndedUnread;
        }
    }
    raisePeaks(next->records, AlertKind::ProcessCpu, peakOf); // the other processes' alerts
    commitLocked(std::move(next));
    m_LastId = lastId;
    watch.commit();
    return true;
}

} // namespace Domain
