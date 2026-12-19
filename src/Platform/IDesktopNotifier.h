#pragma once

// A desktop notification (#3078): Linux over the session bus (LinuxDesktopNotifier), Windows through the
// notification area (WindowsDesktopNotifier, #5109). App sends one when an alert starts.

#include <expected>
#include <string>

namespace Platform
{

/// What a notification says, both UTF-8 and plain text: a process's name in either is shown as it is, never as markup.
struct DesktopNotification
{
    std::string title;
    std::string text;
};

class IDesktopNotifier
{
  public:
    IDesktopNotifier() = default;
    virtual ~IDesktopNotifier() = default;
    IDesktopNotifier(const IDesktopNotifier&) = delete;
    IDesktopNotifier& operator=(const IDesktopNotifier&) = delete;
    IDesktopNotifier(IDesktopNotifier&&) = delete;
    IDesktopNotifier& operator=(IDesktopNotifier&&) = delete;

    /// Shows @p notification, or says why it couldn't. Waits on the desktop's notification service, so only a worker
    /// calls it, never the UI thread or a sampler.
    [[nodiscard]] virtual std::expected<void, std::string> notify(const DesktopNotification& notification) = 0;

    /// The user has seen TaskSmack, so a notification kept for them can go (#5240): Windows keeps an alert in the
    /// notification center only while its icon is there. Never blocks, so the UI thread calls it.
    virtual void seen() noexcept
    {}

    /// Whether TaskSmack's window has the input focus now (#5289). Being in the window counts as seeing an alert: Windows
    /// takes away what it kept for one whose banner ends while this is true. Never blocks, a flag only, so the UI thread
    /// calls it on every change; no-op by default, so Linux is unchanged.
    virtual void windowFocusChanged(bool /*focused*/) noexcept
    {}
};

} // namespace Platform
