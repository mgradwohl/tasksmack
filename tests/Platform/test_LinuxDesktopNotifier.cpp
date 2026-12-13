/// @file test_LinuxDesktopNotifier.cpp
/// @brief Desktop notifications on Linux (#3078): the Notify call a fake org.freedesktop.Notifications gets on a private
/// session bus (FakeSystemBus.h), its text escaped only for a service that reads markup, and why it failed when nothing
/// answers. Never the real desktop's service.

#include "Platform/Linux/LinuxDesktopNotifier.h"

#include <gtest/gtest.h>

#ifdef TASKSMACK_HAS_SDBUS

#include "FakeSystemBus.h"
#include "Support/ScopedEnv.h"

#include <cstdint>
#include <cstdlib>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

#include <systemd/sd-bus-protocol.h> // NOLINT(misc-include-cleaner) - sd_bus_message here on newer libsystemd, sd-bus.h on older
#include <systemd/sd-bus.h>

#endif

namespace Platform
{
namespace
{

TEST(LinuxDesktopNotifierTest, MarkupCharactersBecomeEntities)
{
    EXPECT_EQ(LinuxDesktopNotifier::escapeMarkup("a <b> & c"), "a &lt;b&gt; &amp; c");
    EXPECT_EQ(LinuxDesktopNotifier::escapeMarkup("CPU at 97%"), "CPU at 97%");
}

#ifdef TASKSMACK_HAS_SDBUS

using ::TestSupport::FakeSystemBus;

constexpr const char* NOTIFICATION_SERVICE = "org.freedesktop.Notifications";
constexpr const char* NOTIFICATION_OBJECT = "/org/freedesktop/Notifications";

/// What one Notify call asked for.
struct Shown
{
    std::string appName;
    std::string icon;
    std::string title;
    std::string text;
};

class LinuxDesktopNotifierBusTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        if (!FakeSystemBus::available())
        {
            GTEST_SKIP() << "dbus-daemon isn't installed";
        }
    }

    /// A notification service on the private bus, with @p capability as its one capability; every Notify is kept.
    void serve(const char* capability)
    {
        m_Bus.addRawMethod(NOTIFICATION_OBJECT,
                           NOTIFICATION_SERVICE,
                           "GetCapabilities",
                           [capability](sd_bus_message* call) -> int { return sd_bus_reply_method_return(call, "as", 1, capability); });
        m_Bus.addRawMethod(NOTIFICATION_OBJECT,
                           NOTIFICATION_SERVICE,
                           "Notify",
                           [this](sd_bus_message* call) -> int
                           {
                               const char* signature = sd_bus_message_get_signature(call, 1);
                               const char* app = nullptr;
                               const char* icon = nullptr;
                               const char* title = nullptr;
                               const char* text = nullptr;
                               std::uint32_t replaces = 1;
                               if (signature == nullptr || std::string_view(signature) != "susssasa{sv}i" ||
                                   sd_bus_message_read(call, "susss", &app, &replaces, &icon, &title, &text) <= 0 || replaces != 0)
                               {
                                   return sd_bus_reply_method_errorf(call, "org.freedesktop.DBus.Error.InvalidArgs", "bad arguments");
                               }
                               {
                                   const std::scoped_lock lock(m_Mutex);
                                   m_Shown.push_back({.appName = app, .icon = icon, .title = title, .text = text});
                               }
                               return sd_bus_reply_method_return(call, "u", std::uint32_t{7});
                           });
    }

    /// Starts the bus, with the service on it when @p name isn't empty, sends one, and returns its error ("" for none).
    std::string sendOver(const std::string& name)
    {
        if (!m_Bus.start(name))
        {
            return "the fake bus didn't start: " + m_Bus.error();
        }
        const char* fake = std::getenv("DBUS_SYSTEM_BUS_ADDRESS"); // NOLINT(concurrency-mt-unsafe) - set by start()
        const ::TestSupport::ScopedEnv userBus("DBUS_SESSION_BUS_ADDRESS", fake);
        if (fake == nullptr || !userBus.applied())
        {
            return "the fake bus has no address";
        }
        LinuxDesktopNotifier notifier;
        const auto sent = notifier.notify({.title = "R&D (42): CPU at or over 50% for 1m", .text = "Highest: 97% <now>"});
        return sent.has_value() ? std::string{} : sent.error();
    }

    std::mutex m_Mutex;
    std::vector<Shown> m_Shown;
    FakeSystemBus m_Bus; // last: its thread, which writes the two above, is joined first
};

TEST_F(LinuxDesktopNotifierBusTest, TheServiceIsAskedToShowIt)
{
    serve("body");
    ASSERT_EQ(sendOver(NOTIFICATION_SERVICE), "");
    const std::scoped_lock lock(m_Mutex);
    ASSERT_EQ(m_Shown.size(), 1U);
    EXPECT_EQ(m_Shown[0].appName, "TaskSmack");
    EXPECT_EQ(m_Shown[0].icon, "app.tasksmack.TaskSmack");
    EXPECT_EQ(m_Shown[0].title, "R&D (42): CPU at or over 50% for 1m");
    EXPECT_EQ(m_Shown[0].text, "Highest: 97% <now>");
}

TEST_F(LinuxDesktopNotifierBusTest, TheTextIsEscapedForAServiceThatReadsMarkup)
{
    serve("body-markup");
    ASSERT_EQ(sendOver(NOTIFICATION_SERVICE), "");
    const std::scoped_lock lock(m_Mutex);
    ASSERT_EQ(m_Shown.size(), 1U);
    EXPECT_EQ(m_Shown[0].title, "R&D (42): CPU at or over 50% for 1m") << "a title is never markup";
    EXPECT_EQ(m_Shown[0].text, "Highest: 97% &lt;now&gt;");
}

// The question only decides how the text is written: without an answer the notification is still sent, escaped.
TEST_F(LinuxDesktopNotifierBusTest, AServiceThatRefusesTheCapabilitiesQuestionStillShowsIt)
{
    serve("body");
    m_Bus.addRawMethod(NOTIFICATION_OBJECT,
                       NOTIFICATION_SERVICE,
                       "GetCapabilities",
                       [](sd_bus_message* call) -> int
                       { return sd_bus_reply_method_errorf(call, "org.freedesktop.DBus.Error.Failed", "no"); });
    ASSERT_EQ(sendOver(NOTIFICATION_SERVICE), "");
    const std::scoped_lock lock(m_Mutex);
    ASSERT_EQ(m_Shown.size(), 1U);
    EXPECT_EQ(m_Shown[0].text, "Highest: 97% &lt;now&gt;");
}

TEST_F(LinuxDesktopNotifierBusTest, WithNoServiceItSaysSo)
{
    EXPECT_TRUE(sendOver("").starts_with("The desktop didn't show it: "));
}

#endif

} // namespace
} // namespace Platform
