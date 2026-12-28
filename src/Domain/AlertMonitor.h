#pragma once

// The alerts (#3078): what the user set for each, whether each has started, and this session's list of them. Each
// sampler thread hands in its domain's newest reading right after the sample (AlertTap, below), so an alert is judged
// at the Settings interval whatever the UI does; the UI reads the published list without waiting for a sampler.
//
// All off until the user turns them on (maintainer, 2026-12-13). Nothing is kept across restarts.

#include "Domain/AlertWatch.h"
#include "Domain/ISamplable.h"
#include "Domain/PublicationSlot.h"
#include "Domain/ThreadSafety.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace Domain
{

struct ProcessSnapshot;

/// What an alert watches.
enum class AlertKind : std::uint8_t
{
    Cpu,            ///< The whole machine's CPU, percent
    Memory,         ///< Memory used, percent
    CpuTemperature, ///< Degrees Celsius: the sensor the Overview's CPU chart draws (cpuTemperature())
    ProcessCpu,     ///< Any one process's CPU, percent of one core: 100 is one core busy, N cores reach N x 100 (#5302)
    Count,          ///< Not a kind: how many there are
};

inline constexpr std::size_t ALERT_KIND_COUNT = static_cast<std::size_t>(AlertKind::Count);

/// The thresholds an alert can be set to, in its unit.
struct AlertThresholdRange
{
    int min = 1;
    int max = 100;
};

[[nodiscard]] constexpr AlertThresholdRange alertThresholdRange(AlertKind kind) noexcept
{
    switch (kind)
    {
    case AlertKind::CpuTemperature:
        return {.min = 30, .max = 120};
    case AlertKind::ProcessCpu:
        return {.min = 1, .max = 9999}; // a process on several cores is over 100% of one (#5302)
    case AlertKind::Cpu:
    case AlertKind::Memory:
    case AlertKind::Count:
        break;
    }
    return {};
}

/// How long a reading must stay over the threshold, at the least and the most.
inline constexpr int ALERT_HOLD_SECONDS_MIN = 1;
inline constexpr int ALERT_HOLD_SECONDS_MAX = 3600;

/// One alert as the user set it.
struct AlertSetting
{
    bool enabled = false;
    int threshold = 0; ///< In the kind's unit
    int holdSeconds = 0;

    [[nodiscard]] bool operator==(const AlertSetting&) const = default;
};

/// Every alert's setting, by AlertKind.
struct AlertSettings
{
    std::array<AlertSetting, ALERT_KIND_COUNT> byKind{
        {
            {.enabled = false, .threshold = 90, .holdSeconds = 60},
            {.enabled = false, .threshold = 90, .holdSeconds = 60},
            {.enabled = false, .threshold = 90, .holdSeconds = 30},
            {.enabled = false, .threshold = 90, .holdSeconds = 60},
        },
    };

    [[nodiscard]] AlertSetting& operator[](AlertKind kind)
    {
        return byKind.at(static_cast<std::size_t>(kind));
    }
    [[nodiscard]] const AlertSetting& operator[](AlertKind kind) const
    {
        return byKind.at(static_cast<std::size_t>(kind));
    }
    [[nodiscard]] bool operator==(const AlertSettings&) const = default;
};

/// @p settings with each threshold and duration inside what can be set, as the Alerts dialog brings in a number typed
/// out of range and saves them (#3078, #5170).
[[nodiscard]] constexpr AlertSettings clampedAlertSettings(AlertSettings settings)
{
    for (std::size_t index = 0; index < ALERT_KIND_COUNT; ++index)
    {
        const auto kind = static_cast<AlertKind>(index);
        const AlertThresholdRange range = alertThresholdRange(kind);
        AlertSetting& alert = settings.byKind.at(index);
        alert.threshold = std::clamp(alert.threshold, range.min, range.max);
        alert.holdSeconds = std::clamp(alert.holdSeconds, ALERT_HOLD_SECONDS_MIN, ALERT_HOLD_SECONDS_MAX);
    }
    return settings;
}

/// One alert that started this session.
struct AlertRecord
{
    std::uint64_t id = 0; ///< Counts up from 1, so a reader knows which it has already announced
    AlertKind kind = AlertKind::Cpu;
    int threshold = 0; ///< As set when it started
    int holdSeconds = 0;
    double peak = 0.0;                   ///< The highest reading so far: in the wait before it started, and since
    std::int64_t startedAt = 0;          ///< Unix seconds
    std::optional<std::int64_t> endedAt; ///< None while it lasts
    /// The process, for ProcessCpu.
    std::int32_t pid = 0;
    std::uint64_t startTimeTicks = 0;
    std::string processName;
    bool processExited = false; ///< It ended because the process did
    bool unread = false;        ///< It ended because nothing was read for a while (#5301)
};

/// One generation of the session's alerts.
struct AlertPublication
{
    std::uint64_t version = 0;
    std::vector<AlertRecord> records; ///< Oldest first, at most AlertMonitor::MAX_RECORDS
    std::size_t activeCount = 0;
    /// The kinds this machine has nothing to read for (#5296): no CPU temperature sensor (all of Windows, and a Linux
    /// VM or container without one). Such an alert can be on, and can never start. False until a sampler has looked.
    std::array<bool, ALERT_KIND_COUNT> unreadable{};
};

class AlertMonitor
{
  public:
    using WallClock = std::function<std::int64_t()>;

    /// The list keeps this many alerts, and lets the oldest that have ended go first.
    static constexpr std::size_t MAX_RECORDS = 200;

    /// @p unixSeconds is the time the list shows (tests give their own).
    explicit AlertMonitor(WallClock unixSeconds = &AlertMonitor::systemUnixSeconds);

    /// The user's settings, from the UI thread. Turning an alert off ends it; a new threshold or duration applies from
    /// the next reading.
    void setSettings(const AlertSettings& settings) TS_EXCLUDES(m_Mutex);

    /// A reading of the machine's CPU, memory or CPU temperature (none: not read). @return Whether the list changed.
    bool observe(AlertKind kind, std::chrono::steady_clock::time_point now, std::optional<double> value) TS_EXCLUDES(m_Mutex);

    /// Whether this machine has a source for @p kind, from its sampler once it has looked (#5296): published as
    /// AlertPublication::unreadable. @return Whether that changed.
    bool noteSource(AlertKind kind, bool found) TS_EXCLUDES(m_Mutex);

    /// Every process's newest snapshot. Its CPU percent is a share of the whole machine, judged here as one of a single
    /// core: times @p logicalProcessors (#5302; 0, not known, counts as 1). @return Whether the list changed.
    bool observeProcesses(std::chrono::steady_clock::time_point now, std::span<const ProcessSnapshot> processes, unsigned logicalProcessors)
        TS_EXCLUDES(m_Mutex);

    /// The session's alerts: a shared_ptr copy, never waiting for an observe().
    [[nodiscard]] std::shared_ptr<const AlertPublication> publication() const noexcept
    {
        return m_Publication.load();
    }
    [[nodiscard]] std::uint64_t publicationVersion() const noexcept
    {
        return m_Publication.version();
    }

  private:
    [[nodiscard]] static std::int64_t systemUnixSeconds();

    /// The published list to change and commit() as the next generation.
    [[nodiscard]] std::shared_ptr<AlertPublication> nextLocked() const TS_REQUIRES(m_Mutex);
    void commitLocked(std::shared_ptr<AlertPublication> next) TS_REQUIRES(m_Mutex);
    /// Publishes the list again when an alert of @p kind that is on has a new highest reading, by @p peakOf.
    /// @return Whether it did.
    bool publishRaisedPeaksLocked(AlertKind kind, const std::function<std::optional<double>(const AlertRecord&)>& peakOf)
        TS_REQUIRES(m_Mutex);

    WallClock m_UnixSeconds;
    std::mutex m_Mutex; ///< The samplers' threads and setSettings(), one at a time
    AlertSettings m_Settings TS_GUARDED_BY(m_Mutex);
    std::array<AlertWatch, ALERT_KIND_COUNT> m_Watches TS_GUARDED_BY(m_Mutex); ///< ProcessCpu's is not used
    ProcessAlertWatch m_ProcessWatch TS_GUARDED_BY(m_Mutex);
    std::uint64_t m_LastId TS_GUARDED_BY(m_Mutex) = 0;
    PublicationSlot<AlertPublication> m_Publication;
};

/// A samplable that hands a domain's newest reading to the monitor. Added to that domain's sampler after its model, so
/// it runs on the sampler's thread right after each sample; @p read does the handing over and returns whether the
/// alerts changed.
class AlertTap final : public ISamplable
{
  public:
    explicit AlertTap(std::function<bool()> read) : m_Read(std::move(read))
    {}

    void sample() override
    {
        m_Changed = false; // and stays so if the read throws
        m_Changed = m_Read();
    }

    [[nodiscard]] bool lastSampleMayHavePublished() const noexcept override
    {
        return m_Changed;
    }

  private:
    std::function<bool()> m_Read;
    bool m_Changed = false; ///< Sampler thread only
};

} // namespace Domain
