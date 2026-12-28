#include "AlertText.h"

#include "Domain/AlertMonitor.h"
#include "Domain/Numeric.h"
#include "Domain/Utf8Sanitize.h"
#include "UI/Format.h"
#include "UI/IconsFontAwesome6.h"

#include <algorithm>
#include <cstdint>
#include <format>
#include <optional>
#include <ranges>
#include <string>
#include <vector>

namespace App::AlertText
{

namespace
{

[[nodiscard]] std::string timeText(std::int64_t unixSeconds)
{
    return UI::Format::formatEpochDateTime(Domain::Numeric::narrowOr<std::uint64_t>(unixSeconds, std::uint64_t{0}));
}

[[nodiscard]] std::string endedText(const Domain::AlertRecord& record)
{
    if (!record.endedAt.has_value())
    {
        return "Now";
    }
    if (record.processExited)
    {
        return std::format("{} (process exited)", timeText(*record.endedAt));
    }
    return record.unread ? std::format("{} (no longer read)", timeText(*record.endedAt)) : timeText(*record.endedAt);
}

} // namespace

const char* kindName(Domain::AlertKind kind) noexcept
{
    switch (kind)
    {
    case Domain::AlertKind::Cpu:
        return "CPU";
    case Domain::AlertKind::Memory:
        return "Memory";
    case Domain::AlertKind::CpuTemperature:
        return "CPU temperature";
    case Domain::AlertKind::ProcessCpu:
        return "One process's CPU";
    case Domain::AlertKind::Count:
        break;
    }
    return "";
}

const char* kindUnit(Domain::AlertKind kind) noexcept
{
    switch (kind)
    {
    case Domain::AlertKind::CpuTemperature:
        return "°C";
    case Domain::AlertKind::ProcessCpu:
        return "% of one core";
    case Domain::AlertKind::Cpu:
    case Domain::AlertKind::Memory:
    case Domain::AlertKind::Count:
        break;
    }
    return "%";
}

const char* unreadableNote(Domain::AlertKind kind) noexcept
{
    return kind == Domain::AlertKind::CpuTemperature ? "This computer reports no CPU temperature, so this alert can't start."
                                                     : "This computer reports nothing for this alert, so it can't start.";
}

std::string whatText(const Domain::AlertRecord& record)
{
    const bool oneProcess = record.kind == Domain::AlertKind::ProcessCpu;
    const std::string condition =
        std::format("{} at or over {}{} for {}",
                    oneProcess ? "CPU" : kindName(record.kind),
                    record.threshold,
                    kindUnit(record.kind),
                    UI::Format::formatDuration(static_cast<double>(record.holdSeconds), UI::Format::DurationStyle::Compact));
    return oneProcess ? std::format("{} ({}): {}", Domain::sanitizedUtf8(record.processName), record.pid, condition) : condition;
}

std::string highestText(const Domain::AlertRecord& record)
{
    return record.kind == Domain::AlertKind::CpuTemperature ? UI::Format::formatCelsius(record.peak)
                                                            : UI::Format::formatPercent(record.peak);
}

std::vector<Row> rows(const Domain::AlertPublication& alerts)
{
    std::vector<Row> result;
    result.reserve(alerts.records.size());
    for (const Domain::AlertRecord& record : alerts.records | std::views::reverse)
    {
        result.push_back({
            .what = whatText(record),
            .highest = highestText(record),
            .started = timeText(record.startedAt),
            .ended = endedText(record),
            .active = !record.endedAt.has_value(),
        });
    }
    return result;
}

std::string statusLabel(const Domain::AlertPublication& alerts)
{
    if (alerts.activeCount == 1)
    {
        const auto active = std::ranges::find(alerts.records, std::optional<std::int64_t>{}, &Domain::AlertRecord::endedAt);
        if (active != alerts.records.end())
        {
            const char* const name = active->kind == Domain::AlertKind::ProcessCpu ? "Process CPU" : kindName(active->kind);
            return std::format(ICON_FA_TRIANGLE_EXCLAMATION "  {} alert{}", name, STATUS_ID);
        }
    }
    if (alerts.activeCount > 0)
    {
        return std::format(ICON_FA_TRIANGLE_EXCLAMATION "  {} alerts{}", alerts.activeCount, STATUS_ID);
    }
    if (alerts.records.empty())
    {
        return {};
    }
    return std::format("{} past alert{}{}", alerts.records.size(), alerts.records.size() == 1 ? "" : "s", STATUS_ID);
}

} // namespace App::AlertText
