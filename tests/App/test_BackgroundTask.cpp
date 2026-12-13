/// @file test_BackgroundTask.cpp
/// @brief App::BackgroundTask (#2139), the worker slot shared by the App views that wait on a slow
/// platform call: start/poll, the stop token (a new one per start), no restart while busy, the
/// destructor requesting a stop and waiting, work that throws (a std::exception or anything else)
/// turned into the Failed result on the worker and never rethrown by poll(), and an adopted answer
/// (a promise) dropped rather than waited for. Since #3343 each start() runs on a Domain::Worker of
/// its own: a stop before the work starts, shutdown with the work queued, and a start out of memory.

#include "App/Panels/BackgroundTask.h"
#include "Domain/AllocationFailureHook.h"
#include "Domain/PublicationWake.h"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstdint> // NOLINT(misc-include-cleaner) - std::int64_t, in the test compiled only where the allocation hook is
#include <future>
#include <memory>
#include <new>
#include <optional>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

namespace App
{
namespace
{

struct FakeResult
{
    int value = 0;
    std::string error;
};

FakeResult failed(std::string detail)
{
    return {.value = -1, .error = std::move(detail)};
}

/// The detail of work whose Failed result can't be built on the worker (as bad_alloc would).
constexpr const char* UNBUILDABLE = "unbuildable";

FakeResult failedUnlessUnbuildable(std::string detail)
{
    if (detail == UNBUILDABLE)
    {
        throw std::bad_alloc();
    }
    return failed(std::move(detail));
}

using Task = BackgroundTask<FakeResult>;
constexpr std::string_view TASK_THREAD_NAME = "ts-test-task";

/// Waits (at most a few seconds, so a broken stop never hangs the suite) until @p token asks to stop.
bool waitForStop(const std::stop_token& token)
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (!token.stop_requested())
    {
        if (std::chrono::steady_clock::now() > deadline)
        {
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return true;
}

TEST(BackgroundTaskTest, StartsWorkAndPollsItsResult)
{
    Task task(TASK_THREAD_NAME, &failed);
    EXPECT_FALSE(task.busy());
    EXPECT_FALSE(task.poll().has_value()); // nothing started
    EXPECT_FALSE(task.start([] { return FakeResult{.value = 7, .error = {}}; }).has_value());
    EXPECT_TRUE(task.busy()); // until its result is taken in
    const std::optional<FakeResult> result = task.poll(true);
    ASSERT_TRUE(result.has_value());
    EXPECT_EQ(result.value_or(FakeResult{}).value, 7);
    EXPECT_FALSE(task.busy());
    EXPECT_FALSE(task.poll(true).has_value()); // taken once
}

TEST(BackgroundTaskTest, PollDoesNotWaitForWorkStillRunning)
{
    Task task(TASK_THREAD_NAME, &failed);
    std::promise<void> gate;
    const std::shared_future<void> opened = gate.get_future().share();
    ASSERT_FALSE(task.start(
                         [opened]
                         {
                             opened.wait();
                             return FakeResult{.value = 3, .error = {}};
                         })
                     .has_value());
    EXPECT_FALSE(task.poll().has_value());
    EXPECT_TRUE(task.busy());
    gate.set_value();
    EXPECT_EQ(task.poll(true).value_or(FakeResult{}).value, 3);
}

TEST(BackgroundTaskTest, DoesNotRestartWhileBusy)
{
    Task task(TASK_THREAD_NAME, &failed);
    std::promise<void> gate;
    const std::shared_future<void> opened = gate.get_future().share();
    std::atomic<bool> secondRan{false};
    ASSERT_FALSE(task.start(
                         [opened]
                         {
                             opened.wait();
                             return FakeResult{.value = 1, .error = {}};
                         })
                     .has_value());
    // Neither replaced nor waited for: the second start returns at once, and its work never runs.
    EXPECT_FALSE(task.start(
                         [&secondRan]
                         {
                             secondRan = true;
                             return FakeResult{.value = 2, .error = {}};
                         })
                     .has_value());
    gate.set_value();
    EXPECT_EQ(task.poll(true).value_or(FakeResult{}).value, 1);
    EXPECT_FALSE(secondRan.load());
}

TEST(BackgroundTaskTest, RequestStopReachesTheWorkThroughItsToken)
{
    Task task(TASK_THREAD_NAME, &failed);
    ASSERT_FALSE(
        task.start([](const std::stop_token& token) { return FakeResult{.value = waitForStop(token) ? 1 : 0, .error = {}}; }).has_value());
    task.requestStop();
    EXPECT_EQ(task.poll(true).value_or(FakeResult{}).value, 1);
}

TEST(BackgroundTaskTest, EachStartHasANewStopToken)
{
    Task task(TASK_THREAD_NAME, &failed);
    ASSERT_FALSE(
        task.start([](const std::stop_token& token) { return FakeResult{.value = waitForStop(token) ? 1 : 0, .error = {}}; }).has_value());
    task.requestStop();
    ASSERT_TRUE(task.poll(true).has_value());
    // The stop of the earlier work does not carry over.
    ASSERT_FALSE(task.start([](const std::stop_token& token) { return FakeResult{.value = token.stop_requested() ? 1 : 0, .error = {}}; })
                     .has_value());
    EXPECT_EQ(task.poll(true).value_or(FakeResult{.value = -2, .error = {}}).value, 0);
}

TEST(BackgroundTaskTest, DestructorRequestsAStopAndWaits)
{
    std::atomic<bool> finished{false};
    {
        Task task(TASK_THREAD_NAME, &failed);
        ASSERT_FALSE(task.start(
                             [&finished](const std::stop_token& token)
                             {
                                 const bool stopped = waitForStop(token);
                                 finished = true;
                                 return FakeResult{.value = stopped ? 1 : 0, .error = {}};
                             })
                         .has_value());
    }
    EXPECT_TRUE(finished.load());
}

TEST(BackgroundTaskTest, DestructorWaitsForWorkThatIgnoresTheStop)
{
    std::atomic<bool> finished{false};
    {
        Task task(TASK_THREAD_NAME, &failed);
        ASSERT_FALSE(task.start(
                             [&finished]
                             {
                                 std::this_thread::sleep_for(std::chrono::milliseconds(50));
                                 finished = true;
                                 return FakeResult{};
                             })
                         .has_value());
    }
    EXPECT_TRUE(finished.load());
}

TEST(BackgroundTaskTest, WaitLeavesTheResultForPoll)
{
    Task task(TASK_THREAD_NAME, &failed);
    ASSERT_FALSE(task.start([] { return FakeResult{.value = 5, .error = {}}; }).has_value());
    task.wait();
    EXPECT_TRUE(task.busy());
    EXPECT_EQ(task.poll().value_or(FakeResult{}).value, 5);
}

TEST(BackgroundTaskTest, WorkThrowingAStdExceptionIsTheFailedResult)
{
    Task task(TASK_THREAD_NAME, &failed);
    ASSERT_FALSE(task.start([]() -> FakeResult { throw std::runtime_error("boom"); }).has_value());
    const std::optional<FakeResult> result = task.poll(true);
    ASSERT_TRUE(result.has_value());
    const FakeResult failure = result.value_or(FakeResult{});
    EXPECT_EQ(failure.value, -1);
    EXPECT_EQ(failure.error, "boom");
}

TEST(BackgroundTaskTest, WorkThrowingANonStdExceptionIsTheFailedResult)
{
    Task task(TASK_THREAD_NAME, &failed);
    // NOLINTNEXTLINE(hicpp-exception-baseclass,bugprone-std-exception-baseclass) - intentionally non-std: the catch-all path
    ASSERT_FALSE(task.start([]() -> FakeResult { throw 42; }).has_value());
    const FakeResult failure = task.poll(true).value_or(FakeResult{});
    EXPECT_EQ(failure.value, -1);
    EXPECT_EQ(failure.error, "Unknown error");

    Task named(TASK_THREAD_NAME, &failed, "unknown error");
    // NOLINTNEXTLINE(hicpp-exception-baseclass,bugprone-std-exception-baseclass) - intentionally non-std: the catch-all path
    ASSERT_FALSE(named.start([]() -> FakeResult { throw 42; }).has_value());
    EXPECT_EQ(named.poll(true).value_or(FakeResult{}).error, "unknown error");
}

TEST(BackgroundTaskTest, AFailedResultThatCantBeBuiltOnTheWorkerIsNotRethrown)
{
    // The worker's Failed result throws (bad_alloc); that exception crosses through the future, and
    // poll() takes it in as the unknown-error Failed result without rethrowing or reading it (#1685).
    Task task(TASK_THREAD_NAME, &failedUnlessUnbuildable);
    ASSERT_FALSE(task.start([]() -> FakeResult { throw std::runtime_error(UNBUILDABLE); }).has_value());
    std::optional<FakeResult> result;
    EXPECT_NO_THROW(result = task.poll(true));
    ASSERT_TRUE(result.has_value());
    EXPECT_EQ(result.value_or(FakeResult{}).error, "Unknown error");
    EXPECT_FALSE(task.busy());
}

TEST(BackgroundTaskTest, AnAdoptedAnswerIsPolledLikeWork)
{
    Task task(TASK_THREAD_NAME, &failed);
    std::promise<FakeResult> answer;
    task.adopt(answer.get_future());
    EXPECT_TRUE(task.busy());
    EXPECT_FALSE(task.poll().has_value());
    answer.set_value(FakeResult{.value = 9, .error = {}});
    EXPECT_EQ(task.poll().value_or(FakeResult{}).value, 9);
    EXPECT_FALSE(task.busy());
}

TEST(BackgroundTaskTest, AnAdoptedAnswerIsDroppedRatherThanWaitedFor)
{
    const auto answer = std::make_shared<std::promise<FakeResult>>();
    {
        Task task(TASK_THREAD_NAME, &failed);
        task.adopt(answer->get_future());
        task.wait(); // would never return if it waited: nothing answers
        EXPECT_FALSE(task.busy());
        task.adopt(std::make_shared<std::promise<FakeResult>>()->get_future()); // broken at once
        EXPECT_EQ(task.poll(true).value_or(FakeResult{}).error, "Unknown error");
    }
    // A late answer to the dropped one is harmless.
    EXPECT_NO_THROW(answer->set_value(FakeResult{}));
}

TEST(BackgroundTaskTest, WorkInFlightMovesWithTheTask)
{
    std::promise<void> gate;
    const std::shared_future<void> opened = gate.get_future().share();
    Task task(TASK_THREAD_NAME, &failed);
    ASSERT_FALSE(task.start(
                         [opened](const std::stop_token& token)
                         {
                             opened.wait();
                             return FakeResult{.value = token.stop_requested() ? 1 : 2, .error = {}};
                         })
                     .has_value());
    Task moved(std::move(task));
    EXPECT_TRUE(moved.busy());
    moved.requestStop(); // the moved-to task holds the work's stop source
    gate.set_value();
    EXPECT_EQ(moved.poll(true).value_or(FakeResult{}).value, 1);
}

// #3343: the work runs as a Domain::Worker's job, moved out and released on the worker before its result is
// published, so what it captured is gone by the time poll() hands the result over.
TEST(BackgroundTaskTest, TheWorkIsReleasedBeforeItsResultIsTakenIn)
{
    Task task(TASK_THREAD_NAME, &failed);
    const auto captured = std::make_shared<int>(4);
    ASSERT_FALSE(task.start([captured] { return FakeResult{.value = *captured, .error = {}}; }).has_value());
    const std::optional<FakeResult> result = task.poll(true);
    ASSERT_TRUE(result.has_value());
    EXPECT_EQ(result.value_or(FakeResult{}).value, 4);
    EXPECT_EQ(captured.use_count(), 1);
}

// #3343: a stop requested before the worker has taken the work off its queue still reaches it, through the
// task's own stop source: the work sees it as soon as it starts.
TEST(BackgroundTaskTest, AStopRequestedBeforeTheWorkStartsStillReachesIt)
{
    Task task(TASK_THREAD_NAME, &failed);
    for (int run = 0; run < 50; ++run)
    {
        ASSERT_FALSE(task.start([](const std::stop_token& token) { return FakeResult{.value = waitForStop(token) ? 1 : 0, .error = {}}; })
                         .has_value());
        task.requestStop(); // most often before the worker's thread has taken the job
        ASSERT_EQ(task.poll(true).value_or(FakeResult{}).value, 1) << "run " << run;
    }
}

// #3343 shutdown: a task destroyed with its work just started -- still on its worker's queue, or running --
// requests a stop and waits for it. The work always runs, once, and sees the stop; it is never dropped unrun
// (a view's last action, a setting written at exit, still happens).
TEST(BackgroundTaskTest, DestroyedWithWorkQueuedItRunsTheWorkOnceStoppedAndWaits)
{
    std::atomic<int> ran{0};
    std::atomic<int> stopped{0};
    constexpr int RUNS = 50;
    for (int run = 0; run < RUNS; ++run)
    {
        Task task(TASK_THREAD_NAME, &failed);
        ASSERT_FALSE(task.start(
                             [&ran, &stopped](const std::stop_token& token)
                             {
                                 ran.fetch_add(1);
                                 if (waitForStop(token))
                                 {
                                     stopped.fetch_add(1);
                                 }
                                 return FakeResult{};
                             })
                         .has_value());
    }
    EXPECT_EQ(ran.load(), RUNS);
    EXPECT_EQ(stopped.load(), RUNS);
}

// #3343: a task whose result was taken in starts the next work on a new worker, so a worker that failed
// past its work (its terminal Failed state) never holds up the next start.
TEST(BackgroundTaskTest, AWorkerThatFailedPastTheWorkDoesNotHoldUpTheNextStart)
{
    Task task(TASK_THREAD_NAME, &failedUnlessUnbuildable);
    ASSERT_FALSE(task.start([]() -> FakeResult { throw std::runtime_error(UNBUILDABLE); }).has_value());
    EXPECT_EQ(task.poll(true).value_or(FakeResult{}).error, "Unknown error");
    ASSERT_FALSE(task.start([] { return FakeResult{.value = 8, .error = {}}; }).has_value());
    EXPECT_EQ(task.poll(true).value_or(FakeResult{}).value, 8);
}

// #3343: start() under allocation failure, at each of its allocations in turn (the stop source, the worker, the
// job, its stop state, the thread). Each one that fails answers the Failed result at once, starts nothing and
// leaves the task idle; the first start that allocates in full runs as usual. Skipped where the hook is
// compiled out (Windows debug, sanitizer builds: AllocationFailureHook.h); the Linux debug and release builds
// and the Windows release build run it.
TEST(BackgroundTaskTest, AStartThatRunsOutOfMemoryIsTheFailedResultAndStartsNothing)
{
#ifdef TASKSMACK_NO_ALLOCATOR_HOOK
    GTEST_SKIP() << TASKSMACK_NO_ALLOCATOR_HOOK;
#else
    std::atomic<int> ran{0};
    Task task(TASK_THREAD_NAME, &failed);
    bool started = false;
    for (std::int64_t failAt = 0; failAt < 64 && !started; ++failAt)
    {
        std::optional<FakeResult> failure;
        bool reached = false;
        {
            const TestSupport::FailAllocationAfter failNext(failAt);
            failure = task.start(
                [&ran]
                {
                    ran.fetch_add(1);
                    return FakeResult{.value = 6, .error = {}};
                });
            reached = !TestSupport::allocationFailurePending();
        }
        if (!reached)
        {
            ASSERT_FALSE(failure.has_value()) << "no allocation failed at " << failAt << ", yet the start failed";
            started = true;
            break;
        }
        ASSERT_TRUE(failure.has_value()) << "the allocation " << failAt << " failed, yet the start answered nothing";
        EXPECT_EQ(failure.value_or(FakeResult{}).value, -1);
        EXPECT_FALSE(task.busy()) << failAt;
        EXPECT_FALSE(task.poll(true).has_value()) << failAt;
    }
    ASSERT_TRUE(started);
    EXPECT_EQ(task.poll(true).value_or(FakeResult{}).value, 6);
    EXPECT_EQ(ran.load(), 1); // only the start that succeeded ran its work
#endif
}

// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables) - the hook takes a plain function
std::atomic<int> g_Wakes{0};

void countWake() noexcept
{
    g_Wakes.fetch_add(1);
}

// #3156: once the result is ready, the worker wakes the frame loop, so a static tab shows it at once. The
// wake comes after the result, never before: a frame it brings that polls without waiting finds it.
TEST(BackgroundTaskTest, TheWorkerWakesTheFrameLoopOnceItsResultIsReady)
{
    g_Wakes = 0;
    static_cast<void>(Domain::PublicationWake::setHandler(&countWake));
    Task task(TASK_THREAD_NAME, &failed);
    for (int run = 1; run <= 50; ++run)
    {
        ASSERT_FALSE(task.start([run] { return FakeResult{.value = run, .error = {}}; }).has_value());
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (g_Wakes.load() < run && std::chrono::steady_clock::now() < deadline)
        {
            std::this_thread::yield();
        }
        ASSERT_EQ(g_Wakes.load(), run) << "no wake for run " << run;
        const std::optional<FakeResult> result = task.poll(); // no wait: the frame the wake brings
        ASSERT_TRUE(result.has_value()) << "the wake came before the result was ready (run " << run << ")";
        EXPECT_EQ(result.value_or(FakeResult{}).value, run);
    }
    // Work that throws wakes the loop too, with its Failed result.
    ASSERT_FALSE(task.start([]() -> FakeResult { throw std::runtime_error("boom"); }).has_value());
    task.wait();
    EXPECT_EQ(g_Wakes.load(), 51);
    EXPECT_EQ(task.poll().value_or(FakeResult{}).error, "boom");
    static_cast<void>(Domain::PublicationWake::setHandler(nullptr));
}

} // namespace
} // namespace App
