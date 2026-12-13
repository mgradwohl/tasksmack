#include "LinuxDesktopNotifier.h"

#include "Platform/IDesktopNotifier.h"

#include <cstdint>
#include <expected>
#include <string>
#include <string_view>

#ifdef TASKSMACK_HAS_SDBUS
#include "Platform/Linux/ErrnoText.h"
#include "Platform/Linux/SdBusCall.h"

#include <format>

#include <systemd/sd-bus-protocol.h> // NOLINT(misc-include-cleaner) - sd_bus is here on newer libsystemd, in sd-bus.h on older
#include <systemd/sd-bus.h>
#endif

namespace Platform
{

#ifdef TASKSMACK_HAS_SDBUS
namespace
{

constexpr const char* NOTIFY_SERVICE = "org.freedesktop.Notifications";
constexpr const char* NOTIFY_OBJECT = "/org/freedesktop/Notifications";
constexpr const char* LAUNCHER = "app.tasksmack.TaskSmack"; // the installed launcher's name, and its icon's
constexpr std::int32_t DEFAULT_TIMEOUT = -1;                // the desktop's own

/// Longest one call may take: more than SystemdBus::CALL_TIMEOUT_USEC, since the first may have to start the service, on
/// a machine under the load the alert is about. Only a worker waits for it.
constexpr std::uint64_t NOTIFY_TIMEOUT_USEC = 5'000'000;

/// Whether the service reads a notification's text as markup (the title is always plain). When it doesn't say, yes:
/// escaped text shown as it is beats a name read as markup.
[[nodiscard]] bool readsMarkup(sd_bus* bus)
{
    namespace Bus = SystemdBus::Detail;
    Bus::BusError error;
    Bus::Message reply;
    Bus::MallocStrv capabilities;
    if (sd_bus_call_method(bus, NOTIFY_SERVICE, NOTIFY_OBJECT, NOTIFY_SERVICE, "GetCapabilities", error.get(), reply.out(), "") < 0 ||
        sd_bus_message_read_strv(reply.get(), capabilities.out()) < 0)
    {
        return true;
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
    (void) sd_bus_set_method_call_timeout(bus.get(), NOTIFY_TIMEOUT_USEC);
    const std::string text = readsMarkup(bus.get()) ? escapeMarkup(notification.text) : notification.text;
    Bus::BusError error;
    // Notify(app name, replaces id, icon, title, body, actions, hints, timeout): none replaced, no actions.
    if (const int result = sd_bus_call_method(bus.get(),
                                              NOTIFY_SERVICE,
                                              NOTIFY_OBJECT,
                                              NOTIFY_SERVICE,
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
        return std::unexpected(std::format("The desktop didn't show it: {}", error.text(result)));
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
