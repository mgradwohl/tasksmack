/// @file test_StartAtLoginSetting.cpp
/// @brief Settings' start at sign-in, run (#3093, part 2): the entry is read and changed on the worker,
/// never the caller's thread; On writes this copy's quoted path and --minimized, Off deletes it, Repair
/// rewrites another copy's, and a failing read or write is a Failed status saying why. A fake entry: never
/// the registry.

#include "App/SessionAccountCheck.h"
#include "App/StartAtLoginSetting.h"
#include "Domain/StartAtLogin.h"
#include "Mocks/FakeStartAtLogin.h"
#include "Platform/SessionAccount.h"

#include <gtest/gtest.h>

#include <chrono>
#include <future>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace App
{
namespace
{

// Named apart from Platform::TaskManagerReplacement::State, which a unity batch can bring into this scope (#4783).
using StartAtLoginState = Domain::StartAtLogin::State;
using TestSupport::FakeStartAtLogin;

constexpr const char* THIS_COPY = R"(C:\Program Files\TaskSmack\TaskSmack.exe)";
constexpr const char* THIS_COPY_COMMAND = R"("C:\Program Files\TaskSmack\TaskSmack.exe" --minimized)";

class StartAtLoginSettingTest : public ::testing::Test
{
  protected:
    std::shared_ptr<FakeStartAtLogin> m_Entry = std::make_shared<FakeStartAtLogin>();
    StartAtLoginSetting m_Setting{m_Entry};

    [[nodiscard]] std::optional<std::string> command()
    {
        return m_Entry->with([](const FakeStartAtLogin::Data& data) { return data.command; });
    }

    void setCommand(std::optional<std::string> value)
    {
        m_Entry->with([&value](FakeStartAtLogin::Data& data) { data.command = std::move(value); });
    }
};

TEST(StartAtLoginSettingNoEntryTest, WithoutAnEntryNothingIsOfferedOrDone)
{
    StartAtLoginSetting setting;
    EXPECT_FALSE(setting.offered());
    setting.refresh();
    setting.setEnabled(true);
    EXPECT_FALSE(setting.busy());
    EXPECT_FALSE(setting.poll());
    EXPECT_EQ(setting.status().state, StartAtLoginState::Unknown);
}

TEST_F(StartAtLoginSettingTest, NothingIsReadUntilAsked)
{
    EXPECT_TRUE(m_Setting.offered());
    EXPECT_EQ(m_Setting.status().state, StartAtLoginState::Unknown);
    EXPECT_FALSE(m_Setting.poll());
    EXPECT_EQ(m_Entry->with([](const FakeStartAtLogin::Data& data) { return data.reads; }), 0);
}

TEST_F(StartAtLoginSettingTest, NoEntryReadsAsOff)
{
    m_Setting.refresh();
    m_Setting.waitForTesting();
    EXPECT_EQ(m_Setting.status().state, StartAtLoginState::Off);
    EXPECT_FALSE(m_Setting.busy());
}

TEST_F(StartAtLoginSettingTest, TurningItOnWritesThisCopyMinimized)
{
    m_Setting.setEnabled(true);
    m_Setting.waitForTesting();
    EXPECT_EQ(command(), std::optional<std::string>(THIS_COPY_COMMAND));
    EXPECT_EQ(m_Setting.status().state, StartAtLoginState::On) << "read back after the write";
    EXPECT_TRUE(m_Setting.status().installed);
}

TEST_F(StartAtLoginSettingTest, AnExistingEntryForThisCopyReadsAsOn)
{
    setCommand(Domain::StartAtLogin::runCommand(THIS_COPY));
    m_Setting.refresh();
    m_Setting.waitForTesting();
    EXPECT_EQ(m_Setting.status().state, StartAtLoginState::On);
}

TEST_F(StartAtLoginSettingTest, TurningItOffDeletesTheEntry)
{
    setCommand(THIS_COPY_COMMAND);
    m_Setting.setEnabled(false);
    m_Setting.waitForTesting();
    EXPECT_EQ(command(), std::nullopt);
    EXPECT_EQ(m_Setting.status().state, StartAtLoginState::Off);
    EXPECT_EQ(m_Entry->with([](const FakeStartAtLogin::Data& data) { return data.writes; }), 0);
}

TEST_F(StartAtLoginSettingTest, AnotherCopysEntryIsRepairedToThisOne)
{
    setCommand(R"("E:\Moved\TaskSmack.exe" --minimized)");
    m_Setting.refresh();
    m_Setting.waitForTesting();
    EXPECT_EQ(m_Setting.status().state, StartAtLoginState::OtherCopy);
    EXPECT_EQ(m_Setting.status().otherProgram, R"(E:\Moved\TaskSmack.exe)");

    m_Setting.setEnabled(true); // Repair
    m_Setting.waitForTesting();
    EXPECT_EQ(command(), std::optional<std::string>(THIS_COPY_COMMAND));
    EXPECT_EQ(m_Setting.status().state, StartAtLoginState::On);
}

TEST_F(StartAtLoginSettingTest, AFailedReadSaysWhy)
{
    m_Entry->with([](FakeStartAtLogin::Data& data) { data.readError = "couldn't open the Run key: Access is denied."; });
    m_Setting.refresh();
    m_Setting.waitForTesting();
    EXPECT_EQ(m_Setting.status().state, StartAtLoginState::Failed);
    EXPECT_EQ(m_Setting.status().error, "couldn't open the Run key: Access is denied.");

    // Turning it on can't name this copy without the read either: nothing is written.
    m_Setting.setEnabled(true);
    m_Setting.waitForTesting();
    EXPECT_EQ(m_Setting.status().state, StartAtLoginState::Failed);
    EXPECT_EQ(m_Entry->with([](const FakeStartAtLogin::Data& data) { return data.writes; }), 0);
}

TEST_F(StartAtLoginSettingTest, AFailedWriteOrDeleteSaysWhy)
{
    m_Entry->with([](FakeStartAtLogin::Data& data) { data.writeError = "couldn't write the Run value: Access is denied."; });
    m_Setting.setEnabled(true);
    m_Setting.waitForTesting();
    EXPECT_EQ(m_Setting.status().state, StartAtLoginState::Failed);
    EXPECT_EQ(m_Setting.status().error, "couldn't write the Run value: Access is denied.");
    EXPECT_EQ(command(), std::nullopt);

    m_Entry->with(
        [](FakeStartAtLogin::Data& data)
        {
            data.command = THIS_COPY_COMMAND;
            data.removeError = "couldn't delete the Run value: Access is denied.";
        });
    m_Setting.setEnabled(false);
    m_Setting.waitForTesting();
    EXPECT_EQ(m_Setting.status().state, StartAtLoginState::Failed);
    EXPECT_EQ(m_Setting.status().error, "couldn't delete the Run value: Access is denied.");
    EXPECT_EQ(command(), std::optional<std::string>(THIS_COPY_COMMAND));
}

// The entry is read and written on the worker: the caller is never held up by a slow registry, and a
// change asked for while a read runs is made after it, the last one asked for winning.
TEST_F(StartAtLoginSettingTest, WorkRunsOnTheWorkerAndAChangeWaitsItsTurn)
{
    std::promise<void> release;
    m_Entry->with([future = release.get_future().share()](FakeStartAtLogin::Data& data) { data.hold = future; });

    m_Setting.refresh();
    EXPECT_TRUE(m_Setting.busy());
    EXPECT_FALSE(m_Setting.poll()) << "still reading";
    m_Setting.setEnabled(false);
    m_Setting.setEnabled(true);
    m_Setting.refresh(); // ignored while busy
    EXPECT_TRUE(m_Setting.busy());

    release.set_value();
    m_Setting.waitForTesting();
    EXPECT_FALSE(m_Setting.busy());
    EXPECT_EQ(command(), std::optional<std::string>(THIS_COPY_COMMAND));
    EXPECT_EQ(m_Setting.status().state, StartAtLoginState::On);
    EXPECT_EQ(m_Entry->with([](const FakeStartAtLogin::Data& data) { return data.removes; }), 0) << "only the last change ran";
}

TEST_F(StartAtLoginSettingTest, PollSaysWhenTheStatusChanged)
{
    const auto pollUntilIdle = [this]
    {
        bool changed = false;
        while (m_Setting.busy())
        {
            changed = m_Setting.poll() || changed;
        }
        return changed;
    };
    m_Setting.refresh();
    EXPECT_TRUE(pollUntilIdle()) << "Unknown to Off";
    EXPECT_EQ(m_Setting.status().state, StartAtLoginState::Off);
    m_Setting.refresh();
    EXPECT_FALSE(pollUntilIdle()) << "the same status again";
    setCommand(THIS_COPY_COMMAND);
    m_Setting.refresh();
    EXPECT_TRUE(pollUntilIdle()) << "Off to On";
}

// #3276: the startup check, through a fake that restores as Windows' Run value does (never the registry).
class StartAtLoginStartupCheckTest : public ::testing::Test
{
  protected:
    static constexpr const char* OLD_BUILD = "0.10.0+abc1234";
    static constexpr const char* THIS_BUILD = "0.10.1+def5678";

    std::shared_ptr<FakeStartAtLogin> m_Entry = std::make_shared<FakeStartAtLogin>(true);
    StartAtLoginSetting m_Setting{m_Entry};

    [[nodiscard]] FakeStartAtLogin::Data data()
    {
        return m_Entry->with([](const FakeStartAtLogin::Data& d) { return d; });
    }

    void check(bool intended, const char* seenBy)
    {
        m_Setting.startupCheck(intended, seenBy, THIS_BUILD);
        m_Setting.waitForTesting();
    }
};

TEST_F(StartAtLoginStartupCheckTest, AnEntryAnInstallRemovedIsWrittenBackForThisCopy)
{
    EXPECT_TRUE(m_Setting.restoresMissingEntry());
    check(true, OLD_BUILD);
    EXPECT_EQ(data().command, std::optional<std::string>(THIS_COPY_COMMAND));
    EXPECT_EQ(data().writes, 1);
    EXPECT_EQ(m_Setting.status().state, StartAtLoginState::On) << "read back after the write";
}

// #3276: a real uninstall's mark. The entry went with TaskSmack: nothing is written back, the status says
// so, and the mark is cleared, so it counts once.
TEST_F(StartAtLoginStartupCheckTest, AfterAnUninstallNothingIsWrittenBack)
{
    m_Entry->with([](FakeStartAtLogin::Data& d) { d.uninstallMark = true; });
    check(true, OLD_BUILD);
    EXPECT_EQ(data().writes, 0);
    EXPECT_EQ(data().command, std::nullopt);
    EXPECT_EQ(m_Setting.status().state, StartAtLoginState::Off);
    EXPECT_TRUE(m_Setting.status().uninstalled);
    EXPECT_FALSE(data().uninstallMark) << "taken";

    check(true, OLD_BUILD); // the next start: no mark, so an upgrade's missing entry is written back again
    EXPECT_FALSE(m_Setting.status().uninstalled);
    EXPECT_EQ(data().writes, 1);
}

TEST_F(StartAtLoginStartupCheckTest, AMarkThatCantBeReadWritesNothingBack)
{
    m_Entry->with([](FakeStartAtLogin::Data& d) { d.markError = "couldn't open the uninstall mark's key: Access is denied."; });
    check(true, OLD_BUILD);
    EXPECT_EQ(data().writes, 0) << "an uninstall can't be ruled out";
    EXPECT_EQ(m_Setting.status().state, StartAtLoginState::Off);
    EXPECT_FALSE(m_Setting.status().uninstalled);
}

TEST_F(StartAtLoginStartupCheckTest, TheMarkIsReportedEvenWhenTheReadFails)
{
    m_Entry->with(
        [](FakeStartAtLogin::Data& d)
        {
            d.uninstallMark = true;
            d.readError = "couldn't open the Run key: Access is denied.";
        });
    check(false, "");
    EXPECT_EQ(m_Setting.status().state, StartAtLoginState::Failed);
    EXPECT_TRUE(m_Setting.status().uninstalled) << "taken, so it must be acted on now";
}

TEST_F(StartAtLoginStartupCheckTest, OnlyReadsWhenThereIsNothingToWriteBack)
{
    struct Case
    {
        const char* name;
        std::optional<std::string> command;
        bool intended;
        const char* seenBy;
        bool installed;
        StartAtLoginState state;
    };
    const std::vector<Case> cases = {
        {.name = "never turned on",
         .command = std::nullopt,
         .intended = false,
         .seenBy = "",
         .installed = true,
         .state = StartAtLoginState::Off},
        {
            .name = "removed while this build ran",
            .command = std::nullopt,
            .intended = true,
            .seenBy = THIS_BUILD,
            .installed = true,
            .state = StartAtLoginState::Off,
        },
        {
            .name = "a portable copy",
            .command = std::nullopt,
            .intended = true,
            .seenBy = OLD_BUILD,
            .installed = false,
            .state = StartAtLoginState::Off,
        },
        {.name = "there",
         .command = THIS_COPY_COMMAND,
         .intended = true,
         .seenBy = OLD_BUILD,
         .installed = true,
         .state = StartAtLoginState::On},
        {
            .name = "another copy's",
            .command = R"("E:\Moved\TaskSmack.exe")",
            .intended = true,
            .seenBy = OLD_BUILD,
            .installed = true,
            .state = StartAtLoginState::OtherCopy,
        },
    };
    for (const Case& c : cases)
    {
        SCOPED_TRACE(c.name);
        m_Entry->with(
            [&c](FakeStartAtLogin::Data& d)
            {
                d.command = c.command;
                d.installed = c.installed;
                d.writes = 0;
            });
        check(c.intended, c.seenBy);
        EXPECT_EQ(data().writes, 0);
        EXPECT_EQ(data().command, c.command);
        EXPECT_EQ(m_Setting.status().state, c.state);
    }
}

TEST_F(StartAtLoginStartupCheckTest, APlatformThatDoesntRestoreNeverWrites)
{
    const auto linuxLike = std::make_shared<FakeStartAtLogin>(false);
    StartAtLoginSetting setting{linuxLike};
    EXPECT_FALSE(setting.restoresMissingEntry());
    setting.startupCheck(true, OLD_BUILD, THIS_BUILD);
    setting.waitForTesting();
    EXPECT_EQ(linuxLike->with([](const FakeStartAtLogin::Data& d) { return d.writes; }), 0);
    EXPECT_EQ(setting.status().state, StartAtLoginState::Off);
}

TEST_F(StartAtLoginStartupCheckTest, AFailedReadOrWriteSaysWhy)
{
    m_Entry->with([](FakeStartAtLogin::Data& d) { d.writeError = "couldn't write the Run value: Access is denied."; });
    check(true, OLD_BUILD);
    EXPECT_EQ(m_Setting.status().state, StartAtLoginState::Failed);
    EXPECT_EQ(m_Setting.status().error, "couldn't write the Run value: Access is denied.");

    m_Entry->with(
        [](FakeStartAtLogin::Data& d)
        {
            d.writeError.clear();
            d.readError = "couldn't open the Run key: Access is denied.";
        });
    check(true, OLD_BUILD);
    EXPECT_EQ(m_Setting.status().state, StartAtLoginState::Failed);
    EXPECT_EQ(m_Setting.status().error, "couldn't open the Run key: Access is denied.");
}

TEST_F(StartAtLoginStartupCheckTest, ItRunsOnTheWorkerAndIsIgnoredWhileBusy)
{
    std::promise<void> release;
    m_Entry->with([future = release.get_future().share()](FakeStartAtLogin::Data& d) { d.hold = future; });
    m_Setting.refresh();
    EXPECT_TRUE(m_Setting.busy());
    m_Setting.startupCheck(true, OLD_BUILD, THIS_BUILD); // ignored: a read runs
    release.set_value();
    m_Setting.waitForTesting();
    EXPECT_EQ(data().writes, 0);

    StartAtLoginSetting none;
    none.startupCheck(true, OLD_BUILD, THIS_BUILD);
    EXPECT_FALSE(none.busy());
    EXPECT_FALSE(none.restoresMissingEntry());
}

// #3671: a TaskSmack elevated as another account than the session's signed-in user never reads or writes the entry,
// which is that account's: a read, a change and the startup check all end as OtherAccount, naming it.
TEST(StartAtLoginOtherAccountTest, AnotherAccountsEntryIsNeverReadOrWritten)
{
    const auto entry = std::make_shared<FakeStartAtLogin>(true);
    entry->with([](FakeStartAtLogin::Data& data) { data.uninstallMark = true; });
    StartAtLoginSetting setting(entry, SessionAccountCheck::known({.otherAccount = true, .account = "admin"}));
    EXPECT_TRUE(setting.offered()) << "the row shows, disabled, saying why";

    setting.startupCheck(true, "0.0.1+older", buildIdentity());
    setting.waitForTesting();
    EXPECT_EQ(setting.status().state, StartAtLoginState::OtherAccount);
    EXPECT_EQ(setting.status().account, "admin");
    EXPECT_FALSE(setting.status().known()) << "the checkbox is disabled";
    EXPECT_FALSE(setting.status().uninstalled);

    setting.refresh();
    setting.waitForTesting();
    setting.setEnabled(true);
    setting.waitForTesting();
    setting.setEnabled(false);
    setting.waitForTesting();
    EXPECT_EQ(setting.status().state, StartAtLoginState::OtherAccount);
    const FakeStartAtLogin::Data data = entry->with([](const FakeStartAtLogin::Data& d) { return d; });
    EXPECT_EQ(data.reads, 0);
    EXPECT_EQ(data.writes, 0);
    EXPECT_EQ(data.removes, 0);
    EXPECT_EQ(data.markTakes, 0);
    EXPECT_TRUE(data.uninstallMark);
}

// #5136: with no answer in time, whose entry it is can't be told: nothing is read or written, the line says how to
// try again, and the startup check isn't lost: it runs once the answer is there, and takes the uninstaller's mark then.
TEST(StartAtLoginOtherAccountTest, WithNoAnswerInTimeNothingIsChangedUntilItIsTriedAgain)
{
    std::promise<void> release;
    const std::shared_future<void> released = release.get_future().share();
    const auto entry = std::make_shared<FakeStartAtLogin>(true);
    entry->with([](FakeStartAtLogin::Data& data) { data.uninstallMark = true; });
    const auto check = std::make_shared<SessionAccountCheck>(
        [released]
        {
            released.wait();
            return Platform::SessionAccount{};
        },
        std::chrono::milliseconds{20});
    StartAtLoginSetting setting(entry, check);

    setting.startupCheck(true, "0.0.1+older", buildIdentity());
    setting.waitForTesting();
    EXPECT_EQ(setting.status().state, StartAtLoginState::Failed);
    EXPECT_TRUE(setting.status().accountUnknown) << "not an answer on whether TaskSmack was uninstalled";
    setting.setEnabled(true);
    setting.waitForTesting();
    EXPECT_EQ(setting.status().state, StartAtLoginState::Failed);
    EXPECT_FALSE(setting.status().known()) << "the checkbox is disabled until Settings is opened again";
    EXPECT_TRUE(setting.status().error.contains(SessionAccountCheck::NO_ANSWER_REASON)) << setting.status().error;
    EXPECT_TRUE(setting.status().error.contains("Open Settings again")) << setting.status().error;
    const FakeStartAtLogin::Data data = entry->with([](const FakeStartAtLogin::Data& d) { return d; });
    EXPECT_EQ(data.reads + data.writes + data.removes + data.markTakes, 0);
    EXPECT_TRUE(data.uninstallMark);

    release.set_value();
    while (!check->result().has_value())
    {
        std::this_thread::yield();
    }
    static_cast<void>(setting.poll()); // the next frame
    setting.waitForTesting();
    EXPECT_TRUE(setting.status().known());
    EXPECT_TRUE(setting.status().uninstalled);
    EXPECT_FALSE(setting.status().accountUnknown);
    EXPECT_EQ(entry->with([](const FakeStartAtLogin::Data& d) { return d.markTakes; }), 1);
    EXPECT_TRUE(setting.status().fromStartupCheck);
    setting.refresh(); // a plain read now: the startup check ran
    setting.waitForTesting();
    EXPECT_EQ(entry->with([](const FakeStartAtLogin::Data& d) { return d.markTakes; }), 1);
    setting.setEnabled(true);
    setting.waitForTesting();
    EXPECT_EQ(setting.status().state, StartAtLoginState::On);
}

// #5234: a frame's poll() with no startup check due (the account's answer still out) changes nothing, however many
// frames pass, and the check still runs once the answer is there.
TEST(StartAtLoginOtherAccountTest, PollingWhileTheStartupCheckIsNotDueChangesNothing)
{
    std::promise<void> release;
    const std::shared_future<void> released = release.get_future().share();
    const auto entry = std::make_shared<FakeStartAtLogin>(true);
    const auto check = std::make_shared<SessionAccountCheck>(
        [released]
        {
            released.wait();
            return Platform::SessionAccount{};
        },
        std::chrono::milliseconds{20});
    StartAtLoginSetting setting(entry, check);
    setting.startupCheck(true, "0.0.1+older", buildIdentity());
    setting.waitForTesting();
    const FakeStartAtLogin::Data before = entry->with([](const FakeStartAtLogin::Data& d) { return d; });
    for (int frame = 0; frame < 100; ++frame)
    {
        EXPECT_FALSE(setting.poll());
    }
    const FakeStartAtLogin::Data after = entry->with([](const FakeStartAtLogin::Data& d) { return d; });
    EXPECT_EQ(after.reads + after.writes + after.removes + after.markTakes,
              before.reads + before.writes + before.removes + before.markTakes);
    release.set_value();
    while (!check->result().has_value())
    {
        std::this_thread::yield();
    }
    static_cast<void>(setting.poll());
    setting.waitForTesting();
    EXPECT_TRUE(setting.status().fromStartupCheck);
}
// #5136 security review: while the startup check waits for the answer, the user turns the setting off. Once the
// answer is there the startup check runs first, takes the mark, and follows the user's choice: it writes nothing
// back. Then their change runs, and only the startup check's status answers whether TaskSmack was uninstalled.
TEST(StartAtLoginOtherAccountTest, AChangeMadeWhileTheStartupCheckWaitsRunsAfterItAndIsntUndone)
{
    std::promise<void> release;
    const std::shared_future<void> released = release.get_future().share();
    const auto entry = std::make_shared<FakeStartAtLogin>(true);
    const auto check = std::make_shared<SessionAccountCheck>(
        [released]
        {
            released.wait();
            return Platform::SessionAccount{};
        },
        std::chrono::milliseconds{20});
    StartAtLoginSetting setting(entry, check);
    setting.startupCheck(true, "0.0.1+older", buildIdentity()); // turned on by an older build: it would write it back
    setting.waitForTesting();
    release.set_value(); // before any assertion, so a failed one doesn't leave the reader waiting
    ASSERT_TRUE(setting.status().accountUnknown);
    while (!check->result().has_value())
    {
        std::this_thread::yield();
    }
    setting.setEnabled(false); // waits for the startup check
    EXPECT_TRUE(setting.busy());
    static_cast<void>(setting.poll());
    setting.waitForTesting();
    const FakeStartAtLogin::Data data = entry->with([](const FakeStartAtLogin::Data& d) { return d; });
    EXPECT_EQ(data.markTakes, 1);
    EXPECT_EQ(data.writes, 0) << "the user turned it off: nothing written back";
    EXPECT_EQ(data.command, std::nullopt);
    EXPECT_EQ(setting.status().state, StartAtLoginState::Off);
    EXPECT_FALSE(setting.status().fromStartupCheck) << "the last status is the user's change";
}

// #5136 review: a change asked for while the startup check still waits for the account answer is refused at once, not
// run ahead of it. Once the answer comes the startup check runs, takes the mark, and nothing was written meanwhile.
TEST(StartAtLoginOtherAccountTest, AChangeAskedForBeforeTheAnswerIsRefusedAndTheStartupCheckStillRunsFirst)
{
    std::promise<void> release;
    const std::shared_future<void> released = release.get_future().share();
    const auto entry = std::make_shared<FakeStartAtLogin>(true);
    entry->with([](FakeStartAtLogin::Data& d) { d.uninstallMark = true; });
    const auto check = std::make_shared<SessionAccountCheck>(
        [released]
        {
            released.wait();
            return Platform::SessionAccount{};
        },
        std::chrono::milliseconds{20});
    StartAtLoginSetting setting(entry, check);
    setting.startupCheck(true, buildIdentity(), buildIdentity());
    setting.waitForTesting();
    setting.setEnabled(true); // the answer isn't in yet
    const Domain::StartAtLogin::Status refused = setting.status();
    release.set_value();
    EXPECT_TRUE(refused.accountUnknown);
    EXPECT_FALSE(setting.busy()) << "refused at once, not queued or run";
    while (!check->result().has_value())
    {
        std::this_thread::yield();
    }
    static_cast<void>(setting.poll()); // the answer is in: the startup check runs
    setting.waitForTesting();
    const FakeStartAtLogin::Data data = entry->with([](const FakeStartAtLogin::Data& d) { return d; });
    EXPECT_EQ(data.markTakes, 1);
    EXPECT_EQ(data.writes, 0) << "the refused change wrote nothing";
    EXPECT_TRUE(setting.status().fromStartupCheck);
    EXPECT_TRUE(setting.status().uninstalled);
}

// #5136 security re-review: a startup check that throws, once the late answer lets it run, ends there. It isn't run
// again each frame, and its failed status is still the startup check's answer, so Settings stops waiting for it.
TEST(StartAtLoginOtherAccountTest, AStartupCheckThatThrowsAfterTheLateAnswerEndsThere)
{
    std::promise<void> release;
    const std::shared_future<void> released = release.get_future().share();
    const auto entry = std::make_shared<FakeStartAtLogin>(true);
    entry->with([](FakeStartAtLogin::Data& d) { d.readThrows = true; });
    const auto check = std::make_shared<SessionAccountCheck>(
        [released]
        {
            released.wait();
            return Platform::SessionAccount{};
        },
        std::chrono::milliseconds{20});
    StartAtLoginSetting setting(entry, check);
    setting.startupCheck(true, buildIdentity(), buildIdentity());
    setting.waitForTesting();
    release.set_value(); // before any assertion, so a failed one doesn't leave the reader waiting
    ASSERT_TRUE(setting.status().accountUnknown);
    while (!check->result().has_value())
    {
        std::this_thread::yield();
    }
    static_cast<void>(setting.poll()); // the answer is in: the startup check runs again, and throws
    setting.waitForTesting();
    EXPECT_EQ(setting.status().state, StartAtLoginState::Failed);
    EXPECT_TRUE(setting.status().fromStartupCheck) << "its failure is the startup check's answer";
    EXPECT_FALSE(setting.busy());
    for (int frame = 0; frame < 5; ++frame)
    {
        static_cast<void>(setting.poll());
    }
    setting.waitForTesting();
    EXPECT_EQ(entry->with([](const FakeStartAtLogin::Data& d) { return d.reads; }), 1) << "not run again each frame";
}

// The same account (or one the check couldn't tell, which it answers as the same): the entry is the user's.
TEST(StartAtLoginOtherAccountTest, TheSignedInUsersTaskSmackChangesItAsBefore)
{
    const auto entry = std::make_shared<FakeStartAtLogin>();
    StartAtLoginSetting setting(entry, SessionAccountCheck::known({}));
    setting.setEnabled(true);
    setting.waitForTesting();
    EXPECT_EQ(setting.status().state, StartAtLoginState::On);
    EXPECT_EQ(entry->with([](const FakeStartAtLogin::Data& d) { return d.command; }), std::optional<std::string>(THIS_COPY_COMMAND));
}

TEST(StartAtLoginOtherAccountTest, TheLineSaysWhoseItIsAndWhereToChangeIt)
{
    const std::string line = Domain::StartAtLogin::statusLine(Domain::StartAtLogin::otherAccount("admin"), false);
    EXPECT_TRUE(line.contains("runs as admin, not as you")) << line;
    EXPECT_TRUE(line.contains("normal TaskSmack")) << line;
    EXPECT_TRUE(Domain::StartAtLogin::statusLine(Domain::StartAtLogin::otherAccount(""), false).contains("another account"));
    EXPECT_EQ(Domain::StartAtLogin::statusLine(Domain::StartAtLogin::otherAccount("admin"), true), "Updating\xE2\x80\xA6");
}

TEST(StartAtLoginBuildTest, TheBuildIsTheVersionAndTheCommit)
{
    const std::string build = buildIdentity();
    EXPECT_NE(build.find('+'), std::string::npos);
    EXPECT_EQ(build, buildIdentity()) << "the same for the whole run";
}

} // namespace
} // namespace App
