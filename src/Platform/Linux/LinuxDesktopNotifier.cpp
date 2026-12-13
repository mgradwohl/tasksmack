#include "LinuxDesktopNotifier.h"

#include "Platform/IDesktopNotifier.h"

#include <cstdint>
#include <expected>
#include <string>
#include <string_view>

#ifdef TASKSMACK_HAS_SDBUS
#include "Platform/Linux/ErrnoText.h"
#include "Platform/Linux/SdBusCall.h"
#include "Platform/Linux/SystemdBus.h"

#include <format>

#include <systemd/sd-bus-protocol.h> // NOLINT(misc-include-cleaner) - sd_bus is here on newer libsystemd, in sd-bus.h on older
#include <systemd/sd-bus.h>
#endif

namespace Platform
{

#ifdef TASKSMACK_HAS_SDBUS
namespace
{

constexpr const char* SERVICE = "org.freedesktop.Notifications";
constexpr const char* OBJECT = "/org/freedesktop/Notifications";
constexpr const char* LAUNCHER = "app.tasksmack.TaskSmack"; // the installed launcher's name, and its icon's
constexpr std::int32_t DEFAULT_TIMEOUT = -1;                // the desktop's own

/// Whether the service reads a notification's body as markup. The title is always plain text.
[[nodiscard]] std::expected<bool, std::string> readsMarkup(sd_bus* bus)
{
    namespace Bus = SystemdBus::Detail;
    Bus::BusError error;
    Bus::Message reply;
    if (const int result = sd_bus_call_method(bus, SERVICE, OBJECT, SERVICE, "GetCapabilities", error.get(), reply.out(), ""); result < 0)
    {
        return std::unexpected(std::format("The desktop's notification service didn't answer: {}", error.text(result)));
    }
    Bus::MallocStrv capabilities;
    if (const int result = sd_bus_message_read_strv(reply.get(), capabilities.out()); result < 0)
    {
        return std::unexpected(std::format("The desktop's notification service gave a bad answer: {}", Posix::errnoText(-result)));
    }
    for (char* const* entry = capabilities.get(); entry != nullptr && *entry != nullptr; ++entry)
    {
        if (std::string_view(*entry) == "body-markup")
        {
            return true;
        }
    }
    return false;
}

} // namespace
#endif

std::expected<void, std::string> LinuxDesktopNotifier::notify(const DesktopNotification& notification)
{
#ifdef TASKSMACK_HAS_SDBUS
    namespace Bus = SystemdBus::Detail;
    Bus::Bus bus;
    if (const int result = sd_bus_open_user(bus.out()); result < 0)
    {
        return std::unexpected(std::format("No session bus: {}", Posix::errnoText(-result)));
    }
    (void) sd_bus_set_method_call_timeout(bus.get(), SystemdBus::CALL_TIMEOUT_USEC);
    const std::expected<bool, std::string> markup = readsMarkup(bus.get());
    if (!markup.has_value())
    {
        return std::unexpected(markup.error());
    }
    const std::string text = *markup ? escapeMarkup(notification.text) : notification.text;
    Bus::BusError error;
    // Notify(app name, replaces id, icon, title, body, actions, hints, timeout): none replaced, no actions.
    if (const int result = sd_bus_call_method(bus.get(),
                                              SERVICE,
                                              OBJECT,
                                              SERVICE,
                                              "Notify",
                                              error.get(),
                                              nullptr,
                                              "susssasa{sv}i",
                                              "TaskSmack",
                                              std::uint32_t{0},
                                              LAUNCHER,
                                              notification.title.c_str(),
                                              text.c_str(),
                                              0,
                                              1,
                                              "desktop-entry",
                                              "s",
                                              LAUNCHER,
                                              DEFAULT_TIMEOUT);
        result < 0)
    {
        return std::unexpected(std::format("The desktop refused the notification: {}", error.text(result)));
    }
    return {};
#else
    static_cast<void>(notification);
    return std::unexpected("This build has no D-Bus support");
#endif
}

std::string LinuxDesktopNotifier::escapeMarkup(std::string_view text)
{
    std::string escaped;
    escaped.reserve(text.size());
    for (const char c : text)
    {
        switch (c)
        {
        case '&':
            escaped += "&amp;";
            break;
        case '<':
            escaped += "&lt;";
            break;
        case '>':
            escaped += "&gt;";
            break;
        default:
            escaped += c;
            break;
        }
    }
    return escaped;
}

} // namespace Platform
