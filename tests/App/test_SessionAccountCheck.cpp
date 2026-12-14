/// @file test_SessionAccountCheck.cpp
/// @brief Whose TaskSmack this is (#3671), read once on the check's worker: result() never waits and has no
/// answer while the read runs, wait() has the read's answer, and a read that throws counts as the same account.
/// A fake read: never the real token or session.

#include "App/SessionAccountCheck.h"
#include "Platform/SessionAccount.h"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <future>
#include <memory>
#include <optional>
#include <stdexcept>
#include <thread>
#include <vector>

namespace App
{
namespace
{

/// The answer for a TaskSmack elevated as "admin".
[[nodiscard]] Platform::SessionAccount admin()
{
    return {.otherAccount = true, .account = "admin"};
}

TEST(SessionAccountCheckTest, AKnownAnswerIsThereAtOnce)
{
    const std::shared_ptr<SessionAccountCheck> check = SessionAccountCheck::known(admin());
    EXPECT_EQ(check->result(), std::optional<Platform::SessionAccount>(admin()));
    EXPECT_EQ(check->wait(), admin());
}

TEST(SessionAccountCheckTest, TheReadRunsOnceOnTheWorkerAndResultNeverWaits)
{
    std::promise<void> release;
    std::shared_future<void> released = release.get_future().share();
    std::atomic<int> reads{0};
    std::atomic<std::thread::id> readOn{};
    SessionAccountCheck check(
        [&]
        {
            ++reads;
            readOn = std::this_thread::get_id();
            released.wait();
            return admin();
        });
    EXPECT_EQ(check.result(), std::nullopt) << "no answer while the read runs";
    release.set_value();
    EXPECT_EQ(check.wait(), admin());
    EXPECT_EQ(check.result(), std::optional<Platform::SessionAccount>(admin()));
    EXPECT_EQ(check.wait(), admin()) << "asked again, the answer stands";
    EXPECT_EQ(reads.load(), 1);
    EXPECT_NE(readOn.load(), std::this_thread::get_id());
}

TEST(SessionAccountCheckTest, TheSameAccountIsAnAnswerToo)
{
    SessionAccountCheck check([] { return Platform::SessionAccount{}; });
    EXPECT_EQ(check.wait(), Platform::SessionAccount{});
    EXPECT_EQ(check.result(), std::optional<Platform::SessionAccount>(Platform::SessionAccount{}));
}

// #3893: the one read is done, so no thread stays parked for as long as Settings holds the check.
TEST(SessionAccountCheckTest, TheWorkersThreadEndsOnceTheAnswerIsTaken)
{
    std::promise<void> release;
    std::shared_future<void> released = release.get_future().share();
    SessionAccountCheck check(
        [&]
        {
            released.wait();
            return admin();
        });
    EXPECT_TRUE(check.workerRunning()) << "the read is still going";
    EXPECT_EQ(check.result(), std::nullopt);
    EXPECT_TRUE(check.workerRunning()) << "no answer yet: the worker stays";
    release.set_value();
    EXPECT_EQ(check.wait(), admin());
    EXPECT_FALSE(check.workerRunning()) << "the answer is taken: the worker is closed";
    EXPECT_EQ(check.result(), std::optional<Platform::SessionAccount>(admin())) << "the answer outlives the worker";
    EXPECT_EQ(check.wait(), admin());
    EXPECT_FALSE(SessionAccountCheck::known(admin())->workerRunning());
}

// #3893: a caller that sees the worker closed by another caller's result() still gets the answer, never the
// same-account fallback (which the Startup tab would cache for good).
TEST(SessionAccountCheckTest, ConcurrentCallersAllGetTheAnswerWhileOneClosesTheWorker)
{
    for (int round = 0; round < 200; ++round)
    {
        std::promise<void> release;
        std::shared_future<void> released = release.get_future().share();
        SessionAccountCheck check(
            [&]
            {
                released.wait();
                return admin();
            });
        std::atomic<int> wrong{0};
        std::atomic<bool> go{false};
        std::vector<std::thread> callers;
        callers.reserve(4);
        for (int i = 0; i < 4; ++i)
        {
            callers.emplace_back(
                [&]
                {
                    while (!go.load())
                    {
                        std::this_thread::yield();
                    }
                    std::optional<Platform::SessionAccount> answer;
                    while (!(answer = check.result()).has_value())
                    {
                        std::this_thread::yield();
                    }
                    if (*answer != admin())
                    {
                        ++wrong;
                    }
                });
        }
        go = true;
        release.set_value();
        for (std::thread& caller : callers)
        {
            caller.join();
        }
        EXPECT_EQ(wrong.load(), 0) << "round " << round;
    }
}

// #4418, #5136: a read that gives no answer within the limit is no answer, never the same account, and wait()
// returns rather than blocks. The limit is short here; the bound on the time is only that wait() returned.
TEST(SessionAccountCheckTest, AReadThatGivesNoAnswerWithinTheLimitIsNoAnswer)
{
    std::promise<void> release;
    std::shared_future<void> released = release.get_future().share();
    {
        SessionAccountCheck check(
            [&]
            {
                released.wait();
                return admin();
            },
            std::chrono::milliseconds{50});
        EXPECT_EQ(check.wait(), std::nullopt) << "no answer in time";
        EXPECT_EQ(check.result(), std::nullopt) << "the read is still running, so result() has no answer yet";

        // The read ends: its real answer is there afterwards, though wait() gave up.
        release.set_value();
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{30};
        std::optional<Platform::SessionAccount> answer = check.result();
        while (!answer.has_value() && std::chrono::steady_clock::now() < deadline)
        {
            std::this_thread::yield();
            answer = check.result();
        }
        EXPECT_EQ(answer, std::optional<Platform::SessionAccount>(admin()));
        EXPECT_EQ(check.wait(), admin()) << "tried again, it has the answer";
    }
}

TEST(SessionAccountCheckTest, AReadThatThrowsCountsAsTheSameAccount)
{
    SessionAccountCheck check([] -> Platform::SessionAccount { throw std::runtime_error("no token"); });
    EXPECT_EQ(check.wait(), Platform::SessionAccount{});
    EXPECT_EQ(check.result(), std::optional<Platform::SessionAccount>(Platform::SessionAccount{}));
}

} // namespace
} // namespace App
