#include "AlertNotifications.h"

#include "App/AlertText.h"
#include "Domain/AlertMonitor.h"
#include "Platform/IDesktopNotifier.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cstddef>
#include <expected>
#include <format>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace App
{

namespace
{

/// How many alerts one notification names.
constexpr std::size_t MAX_NAMED = 3;

} // namespace

AlertNotifications::AlertNotifications(std::shared_ptr<Platform::IDesktopNotifier> notifier) noexcept : m_Notifier(std::move(notifier))
{}

void AlertNotifications::update(const Domain::AlertPublication& alerts, bool enabled)
{
    if (const std::optional<Failure> sent = m_Sending.poll(); sent.has_value() && !sent->empty())
    {
        spdlog::log(m_WarnedOfFailure ? spdlog::level::debug : spdlog::level::warn, "Alerts: no desktop notification: {}", *sent);
        m_WarnedOfFailure = true;
    }
    if (m_Notifier == nullptr)
    {
        return;
    }
    if (alerts.version != m_SeenVersion)
    {
        m_SeenVersion = alerts.version;
        for (const Domain::AlertRecord& record : alerts.records) // oldest first, so by ID
        {
            if (record.id > m_LastId)
            {
                m_LastId = record.id;
                if (enabled)
                {
                    m_Waiting.push_back(record.id);
                }
            }
        }
    }
    if (!enabled)
    {
        m_Waiting.clear();
    }
    if (m_Waiting.empty() || m_Sending.busy())
    {
        return;
    }
    std::vector<Domain::AlertRecord> started;
    for (const Domain::AlertRecord& record : alerts.records)
    {
        if (!record.endedAt.has_value() && std::ranges::contains(m_Waiting, record.id))
        {
            started.push_back(record);
        }
    }
    m_Waiting.clear();
    if (started.empty())
    {
        return;
    }
    const std::optional<Failure> notStarted = m_Sending.start(
        [notifier = m_Notifier, notification = textFor(started)]
        {
            const std::expected<void, std::string> shown = notifier->notify(notification);
            return shown.has_value() ? Failure{} : shown.error();
        });
    if (notStarted.has_value())
    {
        spdlog::warn("Alerts: no desktop notification: {}", *notStarted);
    }
}

Platform::DesktopNotification AlertNotifications::textFor(std::span<const Domain::AlertRecord> started)
{
    if (started.size() == 1)
    {
        return {
            .title = AlertText::whatText(started.front()),
            .text = std::format("Highest so far: {}", AlertText::highestText(started.front())),
        };
    }
    std::string text;
    for (const Domain::AlertRecord& record : started.first(std::min(started.size(), MAX_NAMED)))
    {
        text += text.empty() ? "" : "\n";
        text += AlertText::whatText(record);
    }
    if (started.size() > MAX_NAMED)
    {
        text += std::format("\nand {} more", started.size() - MAX_NAMED);
    }
    return {.title = std::format("{} alerts started", started.size()), .text = std::move(text)};
}

} // namespace App
