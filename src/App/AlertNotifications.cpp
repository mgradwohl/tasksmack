#include "AlertNotifications.h"

#include "App/AlertText.h"
#include "Domain/AlertMonitor.h"
#include "Platform/IDesktopNotifier.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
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

void AlertNotifications::seen() noexcept
{
    // The notifier takes it while the worker may be sending through it: seen() doesn't wait on that (IDesktopNotifier).
    if (m_Notifier != nullptr)
    {
        m_Notifier->seen();
    }
}

void AlertNotifications::windowFocusChanged(bool focused) noexcept
{
    if (m_Notifier != nullptr)
    {
        m_Notifier->windowFocusChanged(focused);
    }
}

void AlertNotifications::update(const Domain::AlertPublication& alerts, bool enabled)
{
    if (const std::optional<Outcome> sent = m_Sending.poll(); sent.has_value() && !sent->has_value())
    {
        logFailure(sent->error());
    }
    if (m_Notifier == nullptr)
    {
        return;
    }
    const std::uint64_t lastSeenBefore = m_LastId;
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
        // One first seen now is told of even if it's over: a hidden window's updates are far enough apart to miss a short
        // alert. One that had to wait for the last send is old news by now if it ended meanwhile.
        const bool firstSeenNow = record.id > lastSeenBefore;
        if ((firstSeenNow || !record.endedAt.has_value()) && std::ranges::contains(m_Waiting, record.id))
        {
            started.push_back(record);
        }
    }
    m_Waiting.clear();
    if (started.empty())
    {
        return;
    }
    const std::optional<Outcome> notStarted =
        m_Sending.start([notifier = m_Notifier, notification = textFor(started)] { return notifier->notify(notification); });
    if (notStarted.has_value() && !notStarted->has_value())
    {
        logFailure(notStarted->error());
    }
}

void AlertNotifications::logFailure(const std::string& why)
{
    spdlog::log(m_WarnedOfFailure ? spdlog::level::debug : spdlog::level::warn, "Alerts: no desktop notification: {}", why);
    m_WarnedOfFailure = true;
}

Platform::DesktopNotification AlertNotifications::textFor(std::span<const Domain::AlertRecord> started)
{
    if (started.size() == 1)
    {
        return {
            .title = AlertText::whatText(started.front()),
            .text = std::format("{}: {}",
                                started.front().endedAt.has_value() ? "Already over. Highest" : "Highest so far",
                                AlertText::highestText(started.front())),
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
