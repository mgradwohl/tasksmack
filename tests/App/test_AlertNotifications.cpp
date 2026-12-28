/// @file test_AlertNotifications.cpp
/// @brief A desktop notification when an alert starts (#3078), sent through a fake: once for each alert and none for its
/// end, none while they are off, several at once as one, and alerts that start during a send told of after it.

#include "App/AlertNotifications.h"
#include "Domain/AlertMonitor.h"
#include "Platform/IDesktopNotifier.h"

#include <gtest/gtest.h>
#include <spdlog/common.h>
#include <spdlog/details/log_msg_buffer.h>
#include <spdlog/logger.h>
#include <spdlog/sinks/ringbuffer_sink.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace App
{
namespace
{

using Domain::AlertKind;
using Domain::AlertPublication;
using Domain::AlertRecord;
using Platform::DesktopNotification;

class FakeNotifier final : public Platform::IDesktopNotifier
{
  public:
    std::expected<void, std::string> notify(const DesktopNotification& notification) override
    {
        if (m_Release.valid())
        {
            m_Release.wait();
        }
        const std::scoped_lock lock(m_Mutex);
        m_Sent.push_back(notification);
        return m_Failure.has_value() ? std::expected<void, std::string>(std::unexpected(*m_Failure)) : std::expected<void, std::string>{};
    }

    void seen() noexcept override
    {
        ++m_Seen;
    }

    [[nodiscard]] std::vector<DesktopNotification> sent() const
    {
        const std::scoped_lock lock(m_Mutex);
        return m_Sent;
    }
    void windowFocusChanged(bool focused) noexcept override
    {
        m_Focused = focused;
    }
    [[nodiscard]] bool focused() const noexcept
    {
        return m_Focused;
    }
    [[nodiscard]] int seenCount() const noexcept
    {
        return m_Seen;
    }

    /// Before the first send: each waits until @p release is ready.
    void holdUntil(std::shared_future<void> release)
    {
        m_Release = std::move(release);
    }
    void fail(std::string why = "no service")
    {
        m_Failure = std::move(why);
    }

  private:
    mutable std::mutex m_Mutex;
    std::vector<DesktopNotification> m_Sent;
    std::shared_future<void> m_Release;
    std::optional<std::string> m_Failure;
    std::atomic<bool> m_Focused = false;
    std::atomic<int> m_Seen = 0;
};

class AlertNotificationsTest : public ::testing::Test
{
  protected:
    void start(AlertKind kind)
    {
        AlertRecord record;
        record.id = m_Alerts.records.size() + 1;
        record.kind = kind;
        record.threshold = 90;
        record.holdSeconds = 60;
        record.peak = 97.0;
        record.processName = "make";
        record.pid = 42;
        m_Alerts.records.push_back(record);
        ++m_Alerts.activeCount;
        ++m_Alerts.version;
    }

    void end(std::size_t index)
    {
        m_Alerts.records.at(index).endedAt = std::int64_t{1};
        --m_Alerts.activeCount;
        ++m_Alerts.version;
    }

    void update(bool enabled = true)
    {
        m_Notifications.update(m_Alerts, enabled);
    }

    /// Updates until @p count have been sent, for at most 10 s; what was.
    std::vector<DesktopNotification> updateUntilSent(std::size_t count)
    {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (m_Notifier->sent().size() < count && std::chrono::steady_clock::now() < deadline)
        {
            update();
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return m_Notifier->sent();
    }

    std::shared_ptr<FakeNotifier> m_Notifier = std::make_shared<FakeNotifier>();
    AlertPublication m_Alerts;
    AlertNotifications m_Notifications{m_Notifier};
};

TEST_F(AlertNotificationsTest, EachAlertIsToldOfOnceAsItStarts)
{
    update();
    start(AlertKind::Cpu);
    ASSERT_EQ(updateUntilSent(1).size(), 1U);
    EXPECT_EQ(m_Notifier->sent()[0].title, "CPU at or over 90% for 1m");
    EXPECT_EQ(m_Notifier->sent()[0].text, "Highest so far: 97%");

    m_Alerts.records[0].peak = 99.0; // a new highest reading, then its end: neither is told of
    ++m_Alerts.version;
    update();
    end(0);
    update();
    start(AlertKind::ProcessCpu);
    const std::vector<DesktopNotification> sent = updateUntilSent(2);
    ASSERT_EQ(sent.size(), 2U);
    EXPECT_EQ(sent[1].title, "make (42): CPU at or over 90% of one core for 1m");
}

// #5240: the user coming to TaskSmack reaches the notifier, which takes away what it kept for them; with no notifier
// (a synthetic run) it does nothing.
TEST_F(AlertNotificationsTest, SeenReachesTheNotifier)
{
    m_Notifications.seen();
    EXPECT_EQ(m_Notifier->seenCount(), 1);
    start(AlertKind::Cpu);
    ASSERT_EQ(updateUntilSent(1).size(), 1U);
    m_Notifications.seen();
    EXPECT_EQ(m_Notifier->seenCount(), 2);

    AlertNotifications none(nullptr);
    none.seen();
}

// #5289: the window's focus reaches the notifier too.
TEST_F(AlertNotificationsTest, TheWindowFocusReachesTheNotifier)
{
    m_Notifications.windowFocusChanged(true);
    EXPECT_TRUE(m_Notifier->focused());
    m_Notifications.windowFocusChanged(false);
    EXPECT_FALSE(m_Notifier->focused());

    AlertNotifications none(nullptr);
    none.windowFocusChanged(true);
}

TEST_F(AlertNotificationsTest, OnesThatStartWhileOffAreNeverToldOf)
{
    start(AlertKind::Cpu);
    update(false);
    start(AlertKind::Memory);
    const std::vector<DesktopNotification> sent = updateUntilSent(1);
    ASSERT_EQ(sent.size(), 1U);
    EXPECT_EQ(sent[0].title, "Memory at or over 90% for 1m");
}

TEST_F(AlertNotificationsTest, OnesThatStartDuringASendWaitAndAreToldOfTogether)
{
    std::promise<void> release;
    m_Notifier->holdUntil(release.get_future().share());
    start(AlertKind::Cpu);
    update();
    start(AlertKind::Memory);
    update();
    start(AlertKind::CpuTemperature);
    update();
    end(1); // over before it could be told of
    start(AlertKind::ProcessCpu);
    update();
    EXPECT_TRUE(m_Notifier->sent().empty());
    release.set_value();
    const std::vector<DesktopNotification> sent = updateUntilSent(2);
    ASSERT_EQ(sent.size(), 2U);
    EXPECT_EQ(sent[1].title, "2 alerts started");
    EXPECT_EQ(sent[1].text, "CPU temperature at or over 90°C for 1m\nmake (42): CPU at or over 90% of one core for 1m");
}

TEST_F(AlertNotificationsTest, OneThatIsOverBeforeItIsFirstSeenIsStillToldOf)
{
    update();
    start(AlertKind::Cpu);
    end(0);
    const std::vector<DesktopNotification> sent = updateUntilSent(1);
    ASSERT_EQ(sent.size(), 1U);
    EXPECT_EQ(sent[0].title, "CPU at or over 90% for 1m");
    EXPECT_EQ(sent[0].text, "Already over. Highest: 97%");
}

TEST_F(AlertNotificationsTest, OnlyTheFirstFailureIsAWarning)
{
    const auto logged = std::make_shared<spdlog::sinks::ringbuffer_sink_mt>(16);
    const std::shared_ptr<spdlog::logger> previous = spdlog::default_logger();
    spdlog::set_default_logger(std::make_shared<spdlog::logger>("alert-notifications", logged));
    m_Notifier->fail(""); // a failure that doesn't say why is one all the same
    for (std::size_t count = 1; count <= 3; ++count)
    {
        start(AlertKind::Cpu);
        EXPECT_EQ(updateUntilSent(count).size(), count); // each send is taken in before the next one starts
    }
    spdlog::set_default_logger(previous);
    EXPECT_EQ(std::ranges::count(logged->last_raw(), spdlog::level::warn, &spdlog::details::log_msg_buffer::level), 1);
}

TEST_F(AlertNotificationsTest, AFailedSendDoesNotStopTheNext)
{
    m_Notifier->fail();
    start(AlertKind::Cpu);
    ASSERT_EQ(updateUntilSent(1).size(), 1U);
    start(AlertKind::Memory);
    EXPECT_EQ(updateUntilSent(2).size(), 2U);
}

TEST(AlertNotificationsTextTest, OnlyTheFirstFewOfManyAreNamed)
{
    std::vector<AlertRecord> started(5);
    const DesktopNotification notification = AlertNotifications::textFor(started);
    EXPECT_EQ(notification.title, "5 alerts started");
    EXPECT_TRUE(notification.text.ends_with("\nand 2 more")) << notification.text;
}

TEST(AlertNotificationsTextTest, AProcessNameIsMadeValidText)
{
    AlertRecord record;
    record.kind = AlertKind::ProcessCpu;
    record.processName = "a\xFF"
                         "b";
    EXPECT_TRUE(AlertNotifications::textFor({&record, 1})
                    .title.starts_with("a\xEF\xBF\xBD"
                                       "b (0)"));
}

TEST(AlertNotificationsTextTest, WithNoNotifierNothingHappens)
{
    AlertNotifications none(nullptr);
    AlertPublication alerts;
    alerts.version = 1;
    alerts.records.resize(1);
    alerts.records[0].id = 1;
    none.update(alerts, true);
    none.update(alerts, true);
}

} // namespace
} // namespace App
