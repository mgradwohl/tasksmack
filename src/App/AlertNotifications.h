#pragma once

// A desktop notification when an alert starts (#3078), none when it ends. The UI thread hands it the alerts' published
// list on every update, and on the loop's wakes while a hidden window draws no frames; the sending, which waits on the
// desktop, runs on a worker of its own. Free of ImGui; tested in tests/App/test_AlertNotifications.cpp.

#include "App/Panels/BackgroundTask.h"
#include "Domain/AlertMonitor.h"
#include "Platform/IDesktopNotifier.h"
#include "Platform/ThreadName.h"

#include <cstdint>
#include <expected>
#include <memory>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace App
{

class AlertNotifications
{
  public:
    /// @p notifier sends them: null where there is none (a synthetic run).
    explicit AlertNotifications(std::shared_ptr<Platform::IDesktopNotifier> notifier) noexcept;

    /// The alerts' newest list; each alert is told of once, also one that is over by the time it's first seen here. Ones
    /// that start while @p enabled is false, or while the last notification is still being sent and end before it is, are not.
    void update(const Domain::AlertPublication& alerts, bool enabled);

    /// The user has seen TaskSmack: the notifier can take away what it kept for them (#5240). Never blocks.
    void seen() noexcept;

    /// The window gained or lost the input focus (#5289): an alert whose banner ends while it has it counts as seen.
    /// Never blocks.
    void windowFocusChanged(bool focused) noexcept;

    /// What one notification says of @p started (one or more): the alert itself, or "3 alerts started" and the first few,
    /// so that a busy moment shows one notification and not one each.
    [[nodiscard]] static Platform::DesktopNotification textFor(std::span<const Domain::AlertRecord> started);

  private:
    using Outcome = std::expected<void, std::string>;

    /// Logs why a notification wasn't sent: a warning the first time, debug lines after that.
    void logFailure(const std::string& why);

    std::shared_ptr<Platform::IDesktopNotifier> m_Notifier;
    std::uint64_t m_SeenVersion = 0;
    std::uint64_t m_LastId = 0;           ///< The newest alert taken in: told of, waiting, or not wanted
    std::vector<std::uint64_t> m_Waiting; ///< Alerts to tell of once the worker is free
    bool m_WarnedOfFailure = false;       ///< One warning a session; the rest are debug lines
    BackgroundTask<Outcome> m_Sending{Platform::ALERT_NOTIFY_THREAD_NAME,
                                      [](std::string detail) { return Outcome(std::unexpected(std::move(detail))); }};
};

} // namespace App
