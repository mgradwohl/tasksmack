#pragma once

// Desktop notifications through org.freedesktop.Notifications on the session bus (#3078), which GNOME, KDE Plasma and
// the standalone daemons (dunst, mako) answer. TaskSmack isn't sandboxed, so it needs no portal.

#include "Platform/IDesktopNotifier.h"

#include <expected>
#include <string>
#include <string_view>

namespace Platform
{

class LinuxDesktopNotifier final : public IDesktopNotifier
{
  public:
    /// Fails when this build has no sd-bus, there is no session bus (TaskSmack running as root has none, #4764), or no
    /// service answers within SystemdBus::CALL_TIMEOUT_USEC.
    [[nodiscard]] std::expected<void, std::string> notify(const DesktopNotification& notification) override;

    /// @p text with &, < and > as entities, for a service that reads its body text as markup.
    [[nodiscard]] static std::string escapeMarkup(std::string_view text);
};

} // namespace Platform
