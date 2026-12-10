/// @file test_BackgroundSampler.cpp
/// @brief Comprehensive tests for Domain::BackgroundSampler
///
/// Tests cover:
/// - Start/stop lifecycle
/// - Callback invocation
/// - Interval configuration
/// - Refresh requests
/// - Thread safety
/// - Capabilities passthrough

#include "AllocationFailureHook.h"
#include "Domain/BackgroundSampler.h"
#include "Domain/ISamplable.h"
#include "Domain/PublicationWake.h"
#include "Domain/SamplerTimingBoard.h"
#include "Domain/SamplingConfig.h"

#include <gtest/gtest.h>
#include <spdlog/logger.h>
#include <spdlog/sinks/ostream_sink.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <new> // IWYU pragma: keep - std::bad_alloc, used where the allocator hook is built
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#if defined(_WIN32)
// clang-format off
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <objbase.h> // CoGetApartmentType: which apartment the start hook runs in (#2731)
// clang-format on
#else
#include <pthread.h>
#endif

using namespace std::chrono_literals;

namespace
{

class MockSamplable : public Domain::ISamplable
{
  public:
    void sample() override
    {
        std::scoped_lock const lock(m_Mtx);
        m_SampleCount++;
        m_Cv.notify_all();
    }

    int getSampleCount() const
    {
        std::scoped_lock const lock(m_Mtx);
        return m_SampleCount;
    }

    void waitForSamples(int targetCount, std::chrono::milliseconds timeout = std::chrono::milliseconds{2000})
    {
        std::unique_lock lock(m_Mtx);
        const bool success = m_Cv.wait_for(lock, timeout, [this, targetCount] { return m_SampleCount >= targetCount; });
        if (!success)
        {
            ADD_FAILURE() << "Timeout waiting for " << targetCount << " samples. Actual: " << m_SampleCount;
        }
    }

  private:
    mutable std::mutex m_Mtx;
    std::condition_variable m_Cv;
    int m_SampleCount = 0;
};

/// A samplable that is called but reads nothing, as a closed App::SamplingGate is (#3285).
class IdleSamplable final : public MockSamplable
{
  public:
    [[nodiscard]] bool lastSampleMayHavePublished() const noexcept override
    {
        return false;
    }
};

/// A sample that blocks until the test releases it, to hold a sample in flight.
class GatedSamplable : public Domain::ISamplable
{
  public:
    void sample() override
    {
        std::unique_lock lock(m_Mutex);
        m_InSample = true;
        ++m_Samples;
        m_Changed.notify_all();
        m_Changed.wait(lock, [this] { return m_Released; });
    }

    [[nodiscard]] bool waitUntilInSample()
    {
        std::unique_lock lock(m_Mutex);
        return m_Changed.wait_for(lock, 2000ms, [this] { return m_InSample; });
    }

    void release()
    {
        {
            const std::scoped_lock lock(m_Mutex);
            m_Released = true;
        }
        m_Changed.notify_all();
    }

    [[nodiscard]] int samples() const
    {
        const std::scoped_lock lock(m_Mutex);
        return m_Samples;
    }

  private:
    mutable std::mutex m_Mutex;
    std::condition_variable m_Changed;
    bool m_InSample = false;
    bool m_Released = false;
    int m_Samples = 0;
};

/// Tells the test when the thread it was armed on has ended, without joining it (#4658): arm() runs on that thread
/// (a sampler's start hook) and leaves a thread_local behind, whose destructor runs as the thread exits, after its
/// function has returned. The signal must outlive the thread: declare it before the sampler, whose destructor joins.
class ThreadExitSignal
{
  public:
    /// Called on the thread to watch.
    void arm()
    {
        thread_local Notifier notifier;
        notifier.signal = this;
    }

    /// True once the armed thread has ended; false if it is still running after @p timeout.
    [[nodiscard]] bool waitForExit(std::chrono::milliseconds timeout)
    {
        std::unique_lock lock(m_Mutex);
        return m_Changed.wait_for(lock, timeout, [this] { return m_Exited; });
    }

  private:
    struct Notifier
    {
        Notifier() = default;
        ~Notifier()
        {
            if (signal != nullptr)
            {
                signal->markExited();
            }
        }
        Notifier(const Notifier&) = delete;
        Notifier& operator=(const Notifier&) = delete;
        Notifier(Notifier&&) = delete;
        Notifier& operator=(Notifier&&) = delete;

        ThreadExitSignal* signal = nullptr;
    };

    void markExited()
    {
        {
            const std::scoped_lock lock(m_Mutex);
            m_Exited = true;
        }
        m_Changed.notify_all();
    }

    std::mutex m_Mutex;
    std::condition_variable m_Changed;
    bool m_Exited = false;
};

template<typename Predicate> [[nodiscard]] bool waitFor(Predicate predicate, std::chrono::milliseconds timeout = 2000ms)
{
    constexpr auto POLL_INTERVAL = 5ms;
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (!predicate())
    {
        if (std::chrono::steady_clock::now() >= deadline)
        {
            return false;
        }
        std::this_thread::sleep_for(POLL_INTERVAL);
    }
    return true;
}

} // namespace

// =============================================================================
// Construction Tests
// =============================================================================

TEST(BackgroundSamplerTest, ConstructWithValidProbe)
{
    Domain::BackgroundSampler const sampler;

    EXPECT_FALSE(sampler.isRunning());
}

TEST(BackgroundSamplerTest, ConstructWithCustomInterval)
{
    Domain::SamplerConfig config;
    config.interval = 500ms;

    Domain::BackgroundSampler const sampler(config);

    EXPECT_EQ(sampler.interval(), 500ms);
}

TEST(BackgroundSamplerTest, DefaultIntervalIsOneSecond)
{
    Domain::BackgroundSampler const sampler;

    EXPECT_EQ(sampler.interval(), 1000ms);
}

// =============================================================================
// Start/Stop Lifecycle Tests
// =============================================================================

TEST(BackgroundSamplerTest, StartSetsRunningTrue)
{
    Domain::BackgroundSampler sampler;

    sampler.start();
    EXPECT_TRUE(sampler.isRunning());

    sampler.stop();
    EXPECT_FALSE(sampler.isRunning());
}

TEST(BackgroundSamplerTest, StopWhenNotRunningIsNoOp)
{
    Domain::BackgroundSampler sampler;

    // Should not crash
    sampler.stop();
    EXPECT_FALSE(sampler.isRunning());
}

TEST(BackgroundSamplerTest, DoubleStartIsIgnored)
{
    Domain::BackgroundSampler sampler;

    sampler.start();
    sampler.start(); // Should be ignored
    EXPECT_TRUE(sampler.isRunning());

    sampler.stop();
}

// #4590: the exit asks every sampler to stop first, without waiting, so they wind down together. requestStop() alone
// must end the sampling: stop() would end it too (it asks, wakes and joins itself), so the test looks at the samples
// before stop() runs. A short interval keeps a no-op requestStop() visible as samples that go on arriving (#4658).
TEST(BackgroundSamplerTest, RequestStopAloneEndsTheSamplingAndStopThenJoins)
{
    Domain::SamplerConfig config;
    config.interval = 30ms;
    Domain::BackgroundSampler sampler(config);
    auto const samplable = std::make_shared<MockSamplable>();
    sampler.addSamplable(samplable);
    sampler.start();
    samplable->waitForSamples(2); // sampling is under way, a pass every ~30 ms

    sampler.requestStop();
    sampler.requestStop(); // twice is fine
    EXPECT_TRUE(sampler.isRunning()) << "asked, not yet joined: stop() still joins it and logs its summary";

    // Let a pass that was already in flight finish, then the count must hold still: roughly ten intervals pass with
    // no stop() to blame. (A request that does nothing keeps sampling about every 30 ms and fails here.)
    std::this_thread::sleep_for(150ms);
    const int settled = samplable->getSampleCount();
    std::this_thread::sleep_for(400ms);
    EXPECT_EQ(samplable->getSampleCount(), settled) << "requestStop() alone ends the sampling, without stop()";

    sampler.stop();
    EXPECT_FALSE(sampler.isRunning());
    EXPECT_EQ(samplable->getSampleCount(), settled) << "stop() after the request takes no further sample";
}

// #4590, #4658: requestStop() wakes a sampler asleep on a long interval, so the exit's samplers end together rather
// than each waiting out its interval. The thread must end on the request alone, before stop() (which asks and wakes
// it too) runs. The interval is the longest a sampler takes (the constructor clamps to it), and the bound is a second
// short of it: a request that left the sampler asleep would see the thread end only when the interval ran out.
TEST(BackgroundSamplerTest, RequestStopWakesASamplerAsleepOnALongInterval)
{
    constexpr auto LONG_INTERVAL = std::chrono::milliseconds(Domain::Sampling::REFRESH_INTERVAL_MAX_MS);
    constexpr auto WAKE_BOUND = LONG_INTERVAL - 1s;
    static_assert(WAKE_BOUND >= 4s, "time enough for a woken thread to end on a loaded runner");

    ThreadExitSignal exited; // before the sampler: it outlives the sampler thread
    Domain::SamplerConfig config;
    config.interval = LONG_INTERVAL;
    config.onThreadStart = [&exited]
    {
        exited.arm();
    };
    Domain::BackgroundSampler sampler(config);
    ASSERT_EQ(sampler.interval(), LONG_INTERVAL);
    auto const samplable = std::make_shared<MockSamplable>();
    sampler.addSamplable(samplable);
    sampler.start();
    samplable->waitForSamples(1); // the first pass ran: the sampler now sleeps out the interval

    sampler.requestStop();
    EXPECT_TRUE(exited.waitForExit(WAKE_BOUND)) << "requestStop() alone wakes the sleeping sampler and its thread ends";
    EXPECT_TRUE(sampler.isRunning()) << "asked, not yet joined: stop() still joins it and logs its summary";

    sampler.stop();
    EXPECT_FALSE(sampler.isRunning());
    EXPECT_EQ(samplable->getSampleCount(), 1) << "no sample after the request";
}

TEST(BackgroundSamplerTest, RequestStopWhenNotRunningIsNoOp)
{
    Domain::BackgroundSampler sampler;
    sampler.requestStop();
    EXPECT_FALSE(sampler.isRunning());
    sampler.start();
    EXPECT_TRUE(sampler.isRunning()) << "a request before start() doesn't stop the thread it starts";
    sampler.stop();
}

TEST(BackgroundSamplerTest, DestructorStopsSampler)
{
    {
        Domain::BackgroundSampler sampler;
        sampler.start();
        EXPECT_TRUE(sampler.isRunning());
        // Destructor should stop the sampler
    }
    // If we get here without hanging, the test passes
    SUCCEED();
}

// =============================================================================
// ISamplable Tests
// =============================================================================

TEST(BackgroundSamplerTest, SampleInvokedOnInterval)
{
    auto const samplable1 = std::make_shared<MockSamplable>();
    auto const samplable2 = std::make_shared<MockSamplable>();

    Domain::SamplerConfig config;
    config.interval = 50ms; // Fast sampling for test

    Domain::BackgroundSampler sampler(config);
    sampler.addSamplable(samplable1);
    sampler.addSamplable(samplable2);

    sampler.start();

    // Wait for samples
    samplable1->waitForSamples(1);
    samplable2->waitForSamples(1);

    sampler.stop();

    EXPECT_GE(samplable1->getSampleCount(), 1);
    EXPECT_GE(samplable2->getSampleCount(), 1);
}

TEST(BackgroundSamplerTest, SampleInvokedMultipleTimes)
{
    auto const samplable = std::make_shared<MockSamplable>();

    Domain::SamplerConfig config;
    config.interval = 30ms; // Fast sampling for test

    Domain::BackgroundSampler sampler(config);
    sampler.addSamplable(samplable);

    sampler.start();

    // Wait for multiple callbacks
    samplable->waitForSamples(3);

    sampler.stop();

    // Should have been called multiple times
    EXPECT_GE(samplable->getSampleCount(), 3);
}

TEST(BackgroundSamplerTest, EmptySamplablesListDoesNotCrash)
{
    Domain::SamplerConfig config;
    config.interval = 50ms;

    Domain::BackgroundSampler sampler(config);

    // Don't add any samplables
    sampler.start();
    std::this_thread::sleep_for(100ms);
    sampler.stop();

    // Should not crash
    SUCCEED();
}
// =============================================================================
// Interval Configuration Tests
// =============================================================================

TEST(BackgroundSamplerTest, SetIntervalWhileRunning)
{
    Domain::SamplerConfig config;
    config.interval = 500ms;

    Domain::BackgroundSampler sampler(config);

    sampler.start();
    EXPECT_EQ(sampler.interval(), 500ms);

    sampler.setInterval(100ms);
    EXPECT_EQ(sampler.interval(), 100ms);

    sampler.stop();
}

// #1118: interval changes rebase on the last sample, so changing it repeatedly can't postpone
// sampling indefinitely (the interaction throttle toggles it on every short drag).
TEST(BackgroundSamplerTest, RepeatedIntervalChangesDoNotStarveSampling)
{
    auto const samplable = std::make_shared<MockSamplable>();
    Domain::SamplerConfig config;
    config.interval = 200ms;
    Domain::BackgroundSampler sampler(config);
    sampler.addSamplable(samplable);
    sampler.start();
    samplable->waitForSamples(1);
    const int afterFirst = samplable->getSampleCount();

    // Change the interval every 40 ms for 900 ms, never further than 300 ms out.
    const auto until = std::chrono::steady_clock::now() + 900ms;
    bool longer = false;
    while (std::chrono::steady_clock::now() < until)
    {
        sampler.setInterval(longer ? 300ms : 250ms);
        longer = !longer;
        std::this_thread::sleep_for(40ms);
    }
    const int sampled = samplable->getSampleCount() - afterFirst;
    sampler.stop();

    // At most ~300 ms apart, so about three samples; resetting the wait each time gave none.
    EXPECT_GE(sampled, 2);
}

// #1102: a sampler whose owner already took the seed sample waits an interval before sampling.
TEST(BackgroundSamplerTest, SeededSamplerWaitsAnIntervalBeforeItsFirstSample)
{
    auto const samplable = std::make_shared<MockSamplable>();
    Domain::SamplerConfig config;
    config.interval = 300ms;
    config.firstSampleAfterInterval = true;
    Domain::BackgroundSampler sampler(config);
    sampler.addSamplable(samplable);

    const auto started = std::chrono::steady_clock::now();
    sampler.start();
    samplable->waitForSamples(1);
    const auto firstSampleAfter = std::chrono::steady_clock::now() - started;
    sampler.stop();

    // Not straight after the seed, but one interval later. A wait can only overrun, so the lower
    // bound is exact (less a little clock slack); the upper bound leaves room for a loaded runner
    // while still catching a sampler that waits several intervals.
    EXPECT_GE(firstSampleAfter, 290ms);
    EXPECT_LT(firstSampleAfter, 1000ms);
}

namespace
{

/// Records, at its first sample, which thread sampled and how many times the start hook had run by then.
class HookObservingSamplable : public MockSamplable
{
  public:
    explicit HookObservingSamplable(const std::atomic<int>& hookRuns) : m_HookRuns(hookRuns)
    {}

    void sample() override
    {
        if (!m_Sampled.exchange(true))
        {
            m_HookRunsAtFirstSample.store(m_HookRuns.load());
            m_FirstSampleThread.store(std::this_thread::get_id());
        }
        MockSamplable::sample();
    }

    [[nodiscard]] int hookRunsAtFirstSample() const
    {
        return m_HookRunsAtFirstSample.load();
    }

    [[nodiscard]] std::thread::id firstSampleThread() const
    {
        return m_FirstSampleThread.load();
    }

  private:
    const std::atomic<int>& m_HookRuns;
    std::atomic<bool> m_Sampled{false};
    std::atomic<int> m_HookRunsAtFirstSample{-1};
    std::atomic<std::thread::id> m_FirstSampleThread;
};

} // namespace

// #2731: the start hook runs once per start(), on the sampler thread, before its first sample -- the
// owner builds its probes and seeds its models there, never on the thread that called start().
TEST(BackgroundSamplerTest, StartHookRunsOnceOnTheSamplerThreadBeforeTheFirstSample)
{
    std::atomic<int> hookRuns{0};
    std::atomic<std::thread::id> hookThread{};
    auto const samplable = std::make_shared<HookObservingSamplable>(hookRuns);
    Domain::SamplerConfig config;
    config.interval = 100ms;
    config.onThreadStart = [&hookRuns, &hookThread]
    {
        hookThread.store(std::this_thread::get_id());
        ++hookRuns;
    };
    Domain::BackgroundSampler sampler(config);
    sampler.addSamplable(samplable);

    sampler.start();
    samplable->waitForSamples(1);
    sampler.stop();

    EXPECT_EQ(hookRuns.load(), 1);
    EXPECT_NE(hookThread.load(), std::this_thread::get_id()) << "the hook ran on the thread that called start()";
    EXPECT_EQ(hookThread.load(), samplable->firstSampleThread()) << "the hook and the samples run on different threads";
    EXPECT_EQ(samplable->hookRunsAtFirstSample(), 1) << "the first sample ran before the hook";

    // A restart is a new run of the sampler, so the hook runs again: once per start().
    sampler.start();
    samplable->waitForSamples(2);
    sampler.stop();
    EXPECT_EQ(hookRuns.load(), 2);
}

// #2731: a hook that throws (a probe that could not be built) is logged and sampling goes on, so the
// sampler still stops and reports like any other; the owner notices through its models.
TEST(BackgroundSamplerTest, AStartHookThatThrowsIsContainedAndSamplingGoesOn)
{
    auto const samplable = std::make_shared<MockSamplable>();
    Domain::SamplerConfig config;
    config.interval = 100ms;
    config.onThreadStart = []
    {
        throw std::runtime_error("no probes today");
    };
    Domain::BackgroundSampler sampler(config);
    sampler.addSamplable(samplable);

    sampler.start();
    samplable->waitForSamples(2);
    EXPECT_TRUE(sampler.isRunning());
    sampler.stop();
    EXPECT_GE(samplable->getSampleCount(), 2);
}

// #3374: a hook that throws something that isn't a std::exception is contained the same way.
TEST(BackgroundSamplerTest, AStartHookThatThrowsANonStdExceptionIsContainedToo)
{
    auto const samplable = std::make_shared<MockSamplable>();
    Domain::SamplerConfig config;
    config.interval = 100ms;
    config.onThreadStart = []
    {
        // NOLINTNEXTLINE(hicpp-exception-baseclass) - intentionally non-std, the point of the test
        throw 42; // NOLINT(hicpp-exception-baseclass,bugprone-std-exception-baseclass) - under test: a throw no std::exception handler catches
    };
    Domain::BackgroundSampler sampler(config);
    sampler.addSamplable(samplable);

    sampler.start();
    samplable->waitForSamples(2);
    EXPECT_TRUE(sampler.isRunning());
    sampler.stop();
    EXPECT_GE(samplable->getSampleCount(), 2);
}

namespace
{

/// Whether the calling thread is in COM's multithreaded apartment: false where there is no COM (Linux),
/// so the test below reads the same answer on every platform.
[[nodiscard]] bool currentThreadInMta()
{
#if defined(_WIN32)
    APTTYPE type = APTTYPE_CURRENT;
    APTTYPEQUALIFIER qualifier = APTTYPEQUALIFIER_NONE;
    return SUCCEEDED(CoGetApartmentType(&type, &qualifier)) && type == APTTYPE_MTA;
#else
    return false;
#endif
}

} // namespace

// #2731: a sampler asked for the multithreaded apartment runs its hook, and so its probes' construction,
// in the MTA, so PDH's providers and DXGI never belong to the UI thread's STA. The flag off: no apartment.
TEST(BackgroundSamplerTest, TheStartHookRunsInTheMultiThreadedApartmentWhenAsked)
{
    for (const bool wanted : {true, false})
    {
        std::atomic<bool> inMta{false};
        std::atomic<bool> hookRan{false};
        auto const samplable = std::make_shared<MockSamplable>();
        Domain::SamplerConfig config;
        config.interval = 100ms;
        config.multiThreadedApartment = wanted;
        config.onThreadStart = [&inMta, &hookRan]
        {
            inMta.store(currentThreadInMta());
            hookRan.store(true);
        };
        Domain::BackgroundSampler sampler(config);
        sampler.addSamplable(samplable);
        sampler.start();
        samplable->waitForSamples(1);
        sampler.stop();

        EXPECT_TRUE(hookRan.load());
#if defined(_WIN32)
        EXPECT_EQ(inMta.load(), wanted) << "multiThreadedApartment = " << wanted;
#else
        EXPECT_FALSE(inMta.load()); // no COM: nothing to enter
#endif
    }
}

TEST(BackgroundSamplerTest, SetIntervalWhileStopped)
{
    Domain::BackgroundSampler sampler;

    EXPECT_EQ(sampler.interval(), 1000ms);
    sampler.setInterval(250ms);
    EXPECT_EQ(sampler.interval(), 250ms);
}

TEST(BackgroundSamplerTest, SetIntervalBeforeStartDoesNotScheduleDuplicateSample)
{
    auto samplable = std::make_shared<MockSamplable>();
    Domain::BackgroundSampler sampler;
    sampler.addSamplable(samplable);

    sampler.setInterval(5000ms);
    sampler.start();
    samplable->waitForSamples(1);

    EXPECT_FALSE(waitFor([&] { return samplable->getSampleCount() > 1; }, 100ms));

    sampler.stop();
    EXPECT_EQ(samplable->getSampleCount(), 1);
}

// =============================================================================
// Refresh Request Tests
// =============================================================================

TEST(BackgroundSamplerTest, RefreshRightAfterASampleWaitsForAUsableInterval)
{
    // #1102: a refresh forced milliseconds after a sample must not sample again at once -- the
    // models would get no usable deltas (0% CPU, false 0 B/s). It waits until at least the fastest
    // supported interval has passed since the previous sample.
    class TimedSamplable : public Domain::ISamplable
    {
      public:
        void sample() override
        {
            const std::scoped_lock lock(m_Mutex);
            m_Times.push_back(std::chrono::steady_clock::now());
            m_Cv.notify_all();
        }
        [[nodiscard]] std::vector<std::chrono::steady_clock::time_point> waitForSamples(std::size_t count)
        {
            std::unique_lock lock(m_Mutex);
            m_Cv.wait_for(lock, 2000ms, [&] { return m_Times.size() >= count; });
            return m_Times;
        }

      private:
        std::mutex m_Mutex;
        std::condition_variable m_Cv;
        std::vector<std::chrono::steady_clock::time_point> m_Times;
    };

    auto const samplable = std::make_shared<TimedSamplable>();
    Domain::SamplerConfig config;
    config.interval = 1000ms;
    Domain::BackgroundSampler sampler(config);
    sampler.addSamplable(samplable);
    sampler.start();
    ASSERT_EQ(samplable->waitForSamples(1).size(), 1U);

    sampler.requestRefresh(); // immediately after the first sample
    const auto times = samplable->waitForSamples(2);
    sampler.stop();

    ASSERT_GE(times.size(), 2U);
    const auto gap = times[1] - times[0];
    EXPECT_GE(gap, std::chrono::milliseconds(Domain::Sampling::REFRESH_INTERVAL_MIN_MS) - 5ms); // waited
    EXPECT_LT(gap, 900ms); // but still early: the refresh wasn't dropped
}

TEST(BackgroundSamplerTest, RequestRefreshTriggersEarlySample)
{
    auto const samplable = std::make_shared<MockSamplable>();

    Domain::SamplerConfig config;
    config.interval = 10000ms; // Long interval

    Domain::BackgroundSampler sampler(config);
    sampler.addSamplable(samplable);

    sampler.start();

    // Wait for first sample
    samplable->waitForSamples(1);
    int const countAfterFirst = samplable->getSampleCount();

    // Request refresh - should trigger another sample quickly
    sampler.requestRefresh();
    samplable->waitForSamples(countAfterFirst + 1);

    sampler.stop();

    // Should have gotten at least one more sample after refresh request
    EXPECT_GT(samplable->getSampleCount(), countAfterFirst);
}

// =============================================================================
// Thread Safety Tests
// =============================================================================

TEST(BackgroundSamplerTest, ConcurrentIntervalChanges)
{
    Domain::SamplerConfig config;
    config.interval = 50ms;

    Domain::BackgroundSampler sampler(config);
    sampler.start();

    // Multiple threads changing interval concurrently
    std::vector<std::thread> threads;
    threads.reserve(5);
    for (int i = 0; i < 5; ++i)
    {
        threads.emplace_back(
            [&sampler, i]
            {
                for (int j = 0; j < 20; ++j)
                {
                    sampler.setInterval(std::chrono::milliseconds(50 + (i * 10) + j));
                    std::this_thread::sleep_for(5ms);
                }
            });
    }

    for (auto& t : threads)
    {
        t.join();
    }

    sampler.stop();

    // Should not crash, interval should be some valid value
    EXPECT_GT(sampler.interval().count(), 0);
}

TEST(BackgroundSamplerTest, ConcurrentSamplableAdd)
{
    Domain::SamplerConfig config;
    config.interval = 30ms;

    Domain::BackgroundSampler sampler(config);

    std::vector<std::shared_ptr<MockSamplable>> samplables;
    samplables.reserve(10);
    for (int i = 0; i < 10; ++i)
    {
        samplables.push_back(std::make_shared<MockSamplable>());
    }

    sampler.start();

    // Change samplables while sampler is running
    for (const auto& samplable : samplables)
    {
        sampler.addSamplable(samplable);
        std::this_thread::sleep_for(10ms);
    }

    sampler.stop();

    // Should not crash
    SUCCEED();
}

TEST(BackgroundSamplerTest, ConcurrentRefreshRequests)
{
    // Refresh requests from several threads at once are safe, coalesce into one sample, and that
    // sample is still taken. Driven by a gated samplable rather than wall-clock windows: every
    // request lands while the first sample is held in flight, so the outcome doesn't depend on how
    // the scheduler interleaves the threads (#1573). The long interval means only a refresh can
    // cause the second sample.
    constexpr int THREAD_COUNT = 5;
    constexpr int REQUESTS_PER_THREAD = 10;

    const auto samplable = std::make_shared<GatedSamplable>();
    Domain::BackgroundSampler sampler(Domain::SamplerConfig{.interval = 10000ms});
    sampler.addSamplable(samplable);
    sampler.start();

    const bool inSample = samplable->waitUntilInSample();
    if (!inSample)
    {
        // Release before the fatal assert, so stop() doesn't join on a sample that enters the gate late.
        samplable->release();
    }
    ASSERT_TRUE(inSample);

    // Every thread waits for the others, then all request refreshes concurrently.
    std::atomic<int> ready{0};
    std::atomic<bool> go{false};
    std::vector<std::thread> threads;
    threads.reserve(5);
    threads.reserve(THREAD_COUNT);
    for (int i = 0; i < THREAD_COUNT; ++i)
    {
        threads.emplace_back(
            [&sampler, &ready, &go]
            {
                ready.fetch_add(1);
                while (!go.load())
                {
                    std::this_thread::yield();
                }
                for (int j = 0; j < REQUESTS_PER_THREAD; ++j)
                {
                    sampler.requestRefresh();
                }
            });
    }
    while (ready.load() < THREAD_COUNT)
    {
        std::this_thread::yield();
    }
    go.store(true);
    for (auto& t : threads)
    {
        t.join();
    }

    EXPECT_EQ(samplable->samples(), 1); // still the first sample, held in the gate
    samplable->release();

    // The refreshes are honoured: a second sample follows well before the 10 s interval.
    EXPECT_TRUE(waitFor([&samplable] { return samplable->samples() >= 2; }, 5000ms)) << "samples: " << samplable->samples();

    // ...and coalesced: the 50 requests produced that one sample, not one each. Nothing else is
    // pending, so no further sample comes within this window (the interval is 10 s).
    std::this_thread::sleep_for(300ms);
    sampler.stop();
    EXPECT_EQ(samplable->samples(), 2);
}

// =============================================================================
// Edge Cases
// =============================================================================

TEST(BackgroundSamplerTest, VeryShortIntervalIsClamped)
{
    auto const samplable = std::make_shared<MockSamplable>();

    Domain::SamplerConfig config;
    config.interval = 1ms; // Very short

    Domain::BackgroundSampler sampler(config);
    EXPECT_EQ(sampler.interval(), std::chrono::milliseconds(Domain::Sampling::REFRESH_INTERVAL_MIN_MS));
    sampler.addSamplable(samplable);

    sampler.start();
    samplable->waitForSamples(1);
    sampler.stop();

    EXPECT_GE(samplable->getSampleCount(), 1);
}

TEST(BackgroundSamplerTest, StartStopStartCycle)
{
    auto const samplable = std::make_shared<MockSamplable>();

    Domain::SamplerConfig config;
    config.interval = 50ms;

    Domain::BackgroundSampler sampler(config);
    sampler.addSamplable(samplable);

    // Start/stop cycle multiple times
    for (int i = 0; i < 3; ++i)
    {
        // Wait for a sample from this run -- counted from before start(), since the previous run
        // may have sampled more than once before it stopped -- rather than sleeping a fixed time,
        // which a loaded sanitizer runner can outlast (#1136).
        const int samplesBefore = samplable->getSampleCount();
        sampler.start();
        EXPECT_TRUE(sampler.isRunning());
        samplable->waitForSamples(samplesBefore + 1);
        sampler.stop();
        EXPECT_FALSE(sampler.isRunning());
    }

    EXPECT_GE(samplable->getSampleCount(), 3);
}

TEST(BackgroundSamplerTest, ZeroIntervalIsClamped)
{
    // Edge case: zero interval
    auto samplable = std::make_shared<MockSamplable>();

    Domain::SamplerConfig config;
    config.interval = 0ms; // Zero interval - sleepTime will always be <= 0

    Domain::BackgroundSampler sampler(config);
    EXPECT_EQ(sampler.interval(), std::chrono::milliseconds(Domain::Sampling::REFRESH_INTERVAL_MIN_MS));
    sampler.addSamplable(samplable);

    sampler.start();
    // The sampler loop samples immediately on its first iteration, before waiting out the
    // (clamped) interval, but a fixed 50ms sleep was racy against thread-startup/scheduling
    // latency on a loaded CI runner -- poll instead, like the other tests in this file.
    // waitFor()'s own return value isn't asserted on: it could return false right at the
    // timeout boundary even if the sample lands immediately after the last predicate check
    // (or while stop() is joining), which would be a false-negative test failure despite
    // getSampleCount() being correct by the time stop() returns. It's still used to avoid an
    // unconditional worst-case wait, just not as the pass/fail signal.
    (void) waitFor([&] { return samplable->getSampleCount() >= 1; });
    sampler.stop();

    EXPECT_GE(samplable->getSampleCount(), 1);
}

// =============================================================================
// Exception Safety Tests
// =============================================================================

namespace
{
class ThrowingSamplable : public Domain::ISamplable
{
  public:
    void sample() override
    {
        m_CallCount++;
        throw std::runtime_error("simulated sample failure");
    }

    int getCallCount() const
    {
        return m_CallCount;
    }

  private:
    std::atomic<int> m_CallCount{0};
};

TEST(BackgroundSamplerTest, SamplableThrowingSamplerContinues)
{
    auto samplable = std::make_shared<ThrowingSamplable>();

    Domain::SamplerConfig config;
    config.interval = 10ms; // Fast interval to accumulate multiple exceptions quickly

    Domain::BackgroundSampler sampler(config);
    sampler.addSamplable(samplable);
    sampler.start();

    const bool continuedAfterException = waitFor([&] { return samplable->getCallCount() > 1; });

    // Sampler should still be running despite repeated exceptions
    EXPECT_TRUE(sampler.isRunning());

    sampler.stop();

    EXPECT_TRUE(continuedAfterException);
}

class ThrowingNonStdSamplable : public Domain::ISamplable
{
  public:
    void sample() override
    {
        m_CallCount++;
        // NOLINTNEXTLINE(hicpp-exception-baseclass) - intentionally non-std for coverage
        throw 42; // NOLINT(hicpp-exception-baseclass,bugprone-std-exception-baseclass) - under test: a throw no std::exception handler catches
    }

    int getCallCount() const
    {
        return m_CallCount;
    }

  private:
    std::atomic<int> m_CallCount{0};
};
} // namespace

TEST(BackgroundSamplerTest, SamplableThrowingNonStdExceptionSamplerContinues)
{
    auto samplable = std::make_shared<ThrowingNonStdSamplable>();

    Domain::SamplerConfig config;
    config.interval = 10ms;

    Domain::BackgroundSampler sampler(config);
    sampler.addSamplable(samplable);

    sampler.start();

    const bool continuedAfterException = waitFor([&] { return samplable->getCallCount() >= 2; });

    EXPECT_TRUE(continuedAfterException);
    EXPECT_TRUE(sampler.isRunning());

    sampler.stop();
}

// =============================================================================
// Destruction Safety Tests
// =============================================================================

// Regression test for a destruction-order hazard: BackgroundSampler used to store samplables
// as raw ISamplable* with no ownership tracking, so an owner destroying its samplable while the
// sampler thread was still running (or ever adding a future samplable without also updating
// every owning panel's destructor to stop the sampler first) would risk a use-after-free. Now
// that addSamplable() takes a weak_ptr, this is safe by construction: locking an expired
// weak_ptr just returns nullptr and the sampler quietly skips that iteration.
TEST(BackgroundSamplerTest, SamplableDestroyedWhileSamplerRunningDoesNotCrash)
{
    auto samplable = std::make_shared<MockSamplable>();

    Domain::SamplerConfig config;
    config.interval = 5ms; // Fast sampling to maximize the chance of racing the reset() below

    Domain::BackgroundSampler sampler(config);
    sampler.addSamplable(samplable);
    const auto clock = std::make_shared<MockSamplable>(); // counts the passes after the reset (#4360)
    sampler.addSamplable(clock);
    sampler.start();

    samplable->waitForSamples(1);

    // Destroy the samplable (simulating a panel destroying its model) while the sampler thread
    // is still running, with no explicit stop-then-reset ordering. Under TSan this would flag a
    // use-after-free with the old raw-pointer storage; with weak_ptr it's simply skipped.
    samplable.reset();
    const int passesBefore = clock->getSampleCount();
    clock->waitForSamples(passesBefore + 3, 10000ms); // several passes that each find the weak_ptr expired

    sampler.stop();

    // If we get here without crashing (or a TSan report), the test passes.
    SUCCEED();
}

// =============================================================================
// Thread name (#843 measurement kit)
// =============================================================================

#if !defined(_WIN32)
namespace
{
class ThreadNameRecordingSamplable : public Domain::ISamplable
{
  public:
    void sample() override
    {
        std::array<char, 16> buffer{};
        const bool ok = pthread_getname_np(pthread_self(), buffer.data(), buffer.size()) == 0;
        const std::scoped_lock lock(m_Mutex);
        m_Name = ok ? std::string(buffer.data()) : std::string("<error>");
        m_Sampled = true;
        m_Cv.notify_all();
    }

    [[nodiscard]] std::string waitForName()
    {
        std::unique_lock lock(m_Mutex);
        if (!m_Cv.wait_for(lock, 2000ms, [this] { return m_Sampled; }))
        {
            ADD_FAILURE() << "Timeout waiting for a sample";
        }
        return m_Name;
    }

  private:
    std::mutex m_Mutex;
    std::condition_variable m_Cv;
    std::string m_Name;
    bool m_Sampled = false;
};
} // namespace

TEST(BackgroundSamplerTest, SamplerThreadCarriesConfiguredName)
{
    Domain::SamplerConfig config;
    config.interval = 100ms;
    config.threadName = "ts-test-sampler";
    Domain::BackgroundSampler sampler(config);
    const auto samplable = std::make_shared<ThreadNameRecordingSamplable>();
    sampler.addSamplable(samplable);
    sampler.start();
    EXPECT_EQ(samplable->waitForName(), "ts-test-sampler");
    sampler.stop();
}

TEST(BackgroundSamplerTest, SamplerThreadDefaultName)
{
    Domain::SamplerConfig config;
    config.interval = 100ms;
    Domain::BackgroundSampler sampler(config);
    const auto samplable = std::make_shared<ThreadNameRecordingSamplable>();
    sampler.addSamplable(samplable);
    sampler.start();
    EXPECT_EQ(samplable->waitForName(), Platform::SAMPLER_THREAD_NAME);
    sampler.stop();
}
#endif

// =============================================================================
// Scheduling, Overrun Backoff and Metrics (#1416)
// =============================================================================

namespace
{

using SteadyClock = std::chrono::steady_clock;
const SteadyClock::time_point PASS_START = SteadyClock::time_point{} + std::chrono::hours(1);

/// Sleeps for a fixed time in every sample() and records when each one started.
class SlowSamplable : public Domain::ISamplable
{
  public:
    explicit SlowSamplable(std::chrono::milliseconds duration) : m_Duration(duration)
    {}

    void sample() override
    {
        {
            const std::scoped_lock lock(m_Mutex);
            m_Starts.push_back(SteadyClock::now());
        }
        m_Cv.notify_all();
        std::this_thread::sleep_for(m_Duration);
    }

    [[nodiscard]] std::vector<SteadyClock::time_point> waitForStarts(std::size_t count)
    {
        std::unique_lock lock(m_Mutex);
        if (!m_Cv.wait_for(lock, 5s, [&] { return m_Starts.size() >= count; }))
        {
            ADD_FAILURE() << "Timeout waiting for " << count << " samples. Actual: " << m_Starts.size();
        }
        return m_Starts;
    }

  private:
    std::chrono::milliseconds m_Duration;
    std::mutex m_Mutex;
    std::condition_variable m_Cv;
    std::vector<SteadyClock::time_point> m_Starts;
};

} // namespace

TEST(BackgroundSamplerScheduleTest, APassThatFitsKeepsTheFixedCadence)
{
    EXPECT_EQ(Domain::nextSampleTime(PASS_START, 30ms, 100ms), PASS_START + 100ms);
    EXPECT_EQ(Domain::nextSampleTime(PASS_START, 0ms, 1000ms), PASS_START + 1000ms);
}

TEST(BackgroundSamplerScheduleTest, APassTakingExactlyTheIntervalIsNotAnOverrun)
{
    EXPECT_EQ(Domain::nextSampleTime(PASS_START, 100ms, 100ms), PASS_START + 100ms);
}

TEST(BackgroundSamplerScheduleTest, AnOverrunRestsAsLongAsThePassTookBeforeTheNext)
{
    // Not straight away (the old start + interval was already past): after the pass ends, wait
    // as long as it took, so sampling takes at most about half a core.
    EXPECT_EQ(Domain::nextSampleTime(PASS_START, 300ms, 100ms), PASS_START + 300ms + 300ms);
    EXPECT_EQ(Domain::nextSampleTime(PASS_START, 1500ms, 1000ms), PASS_START + 1500ms + 1500ms);
}

TEST(BackgroundSamplerScheduleTest, TheBackoffIsCappedAtTheSlowestSupportedInterval)
{
    const auto maxGap = std::chrono::milliseconds(Domain::Sampling::REFRESH_INTERVAL_MAX_MS);
    EXPECT_EQ(Domain::nextSampleTime(PASS_START, 20s, 1000ms), PASS_START + 20s + maxGap);
    EXPECT_EQ(Domain::nextSampleTime(PASS_START, maxGap + 1ms, 100ms), PASS_START + maxGap + 1ms + maxGap);
}

TEST(BackgroundSamplerScheduleTest, TheCadenceResumesWithThePassAfterAnOverrun)
{
    // The decision is per pass: no state carries over from an overrun.
    const auto afterOverrun = Domain::nextSampleTime(PASS_START, 400ms, 100ms);
    EXPECT_EQ(Domain::nextSampleTime(afterOverrun, 20ms, 100ms), afterOverrun + 100ms);
}

TEST(BackgroundSamplerScheduleTest, TheNextPassNeverStartsBeforeThisOneEnds)
{
    for (const auto duration : {0ms, 99ms, 100ms, 101ms, 250ms, 4999ms, 5000ms, 12000ms})
    {
        EXPECT_GE(Domain::nextSampleTime(PASS_START, duration, 100ms), PASS_START + duration) << duration.count() << " ms";
    }
}

TEST(BackgroundSamplerTest, AnOverrunningSamplerBacksOffInsteadOfSamplingBackToBack)
{
    // A 150 ms sample at the 100 ms interval: before #1416 the next pass started the moment one
    // finished (starts 150 ms apart, a core kept busy). Now each start waits for the previous pass
    // to end plus as long again: at least 300 ms apart.
    constexpr auto SAMPLE_TIME = 150ms;
    Domain::SamplerConfig config;
    config.interval = std::chrono::milliseconds(Domain::Sampling::REFRESH_INTERVAL_MIN_MS);
    Domain::BackgroundSampler sampler(config);
    const auto samplable = std::make_shared<SlowSamplable>(SAMPLE_TIME);
    sampler.addSamplable(samplable, "slow");
    sampler.start();
    const auto starts = samplable->waitForStarts(3);
    sampler.stop();

    ASSERT_GE(starts.size(), 3U);
    for (std::size_t i = 1; i < starts.size(); ++i)
    {
        EXPECT_GE(starts[i] - starts[i - 1], 2 * SAMPLE_TIME - 5ms) << "between samples " << (i - 1) << " and " << i;
    }

    const auto metrics = sampler.metrics();
    EXPECT_GE(metrics.backoffs, 2U);
    EXPECT_GE(metrics.pass.overruns, 2U);
    ASSERT_EQ(metrics.samplables.size(), 1U);
    EXPECT_EQ(metrics.samplables[0].name, "slow");
    EXPECT_GE(metrics.samplables[0].overruns, 2U);
    EXPECT_GE(metrics.samplables[0].lastDuration, SAMPLE_TIME);
}

TEST(BackgroundSamplerTest, MetricsRecordEachSamplablesDurationWithoutOverruns)
{
    constexpr auto SAMPLE_TIME = 20ms;
    Domain::SamplerConfig config;
    config.interval = 200ms;
    Domain::BackgroundSampler sampler(config);
    const auto slow = std::make_shared<SlowSamplable>(SAMPLE_TIME);
    const auto fast = std::make_shared<MockSamplable>();
    sampler.addSamplable(slow, "storage");
    sampler.addSamplable(fast); // unnamed: labelled by position
    sampler.start();
    static_cast<void>(slow->waitForStarts(2));
    fast->waitForSamples(2);
    ASSERT_TRUE(waitFor([&] { return sampler.metrics().pass.samples >= 2; }));
    sampler.stop();

    const auto metrics = sampler.metrics();
    ASSERT_EQ(metrics.samplables.size(), 2U);
    EXPECT_EQ(metrics.samplables[0].name, "storage");
    EXPECT_EQ(metrics.samplables[1].name, "samplable 1");
    EXPECT_GE(metrics.samplables[0].samples, 2U);
    EXPECT_GE(metrics.samplables[0].lastDuration, SAMPLE_TIME);
    EXPECT_GE(metrics.samplables[0].maxDuration, metrics.samplables[0].lastDuration);
    EXPECT_GE(metrics.pass.maxDuration, metrics.samplables[0].maxDuration);
    EXPECT_EQ(metrics.samplables[0].overruns, 0U);
    EXPECT_EQ(metrics.pass.overruns, 0U);
    EXPECT_EQ(metrics.backoffs, 0U);
}

namespace
{
/// Takes SAMPLE_TIME, then throws, every sample.
class SlowThrowingSamplable : public Domain::ISamplable
{
  public:
    static constexpr auto SAMPLE_TIME = 150ms;

    void sample() override
    {
        std::this_thread::sleep_for(SAMPLE_TIME);
        m_Calls.fetch_add(1);
        throw std::runtime_error("probe failed");
    }

    [[nodiscard]] int calls() const
    {
        return m_Calls.load();
    }

  private:
    std::atomic<int> m_Calls{0};
};
} // namespace

TEST(BackgroundSamplerTest, MetricsTimeASampleThatThrows)
{
    // A slow model that throws still counts: its duration, sample and overrun are recorded, so the
    // overrun report names it rather than a quick model that succeeded (#1416 review).
    Domain::SamplerConfig config;
    config.interval = std::chrono::milliseconds(Domain::Sampling::REFRESH_INTERVAL_MIN_MS);
    Domain::BackgroundSampler sampler(config);
    const auto throwing = std::make_shared<SlowThrowingSamplable>();
    const auto quick = std::make_shared<MockSamplable>();
    sampler.addSamplable(throwing, "failing");
    sampler.addSamplable(quick, "quick");
    sampler.start();
    ASSERT_TRUE(waitFor([&] { return sampler.metrics().pass.samples >= 1; }, 5000ms));
    sampler.stop();

    const auto metrics = sampler.metrics();
    ASSERT_EQ(metrics.samplables.size(), 2U);
    const auto& failing = metrics.samplables[0];
    EXPECT_EQ(failing.name, "failing");
    EXPECT_GE(failing.samples, 1U);
    EXPECT_GE(failing.overruns, 1U);
    EXPECT_GE(failing.lastDuration, SlowThrowingSamplable::SAMPLE_TIME);
    EXPECT_GE(failing.maxDuration, failing.lastDuration);
    EXPECT_GE(metrics.samplables[1].samples, 1U); // the sampler carried on past the throw
    EXPECT_EQ(metrics.samplables[1].overruns, 0U);
    EXPECT_GE(metrics.backoffs, 1U);
    EXPECT_GE(throwing->calls(), 1);
}

TEST(BackgroundSamplerTest, StopAndDestructionSucceedWithTheShutdownSummaryOnOrOff)
{
    // stop() runs from the destructor, so its debug summary must never throw: it copies only scalars
    // under the metrics lock, skips everything when debug logging is off, and guards the formatting
    // (#1416 review). Exercise both levels, an explicit stop() and a destructor stopping a running
    // sampler, and check the summary leaves the metrics intact.
    const auto previousLevel = spdlog::get_level();
    for (const auto level : {spdlog::level::debug, spdlog::level::warn})
    {
        spdlog::set_level(level);
        const auto samplable = std::make_shared<MockSamplable>();
        {
            Domain::SamplerConfig config;
            config.interval = 100ms;
            Domain::BackgroundSampler sampler(config);
            sampler.addSamplable(samplable, "summary");
            sampler.start();
            samplable->waitForSamples(1);
            EXPECT_NO_THROW(sampler.stop());
            const auto metrics = sampler.metrics();
            ASSERT_EQ(metrics.samplables.size(), 1U);
            EXPECT_EQ(metrics.samplables[0].name, "summary");
            EXPECT_EQ(metrics.samplables[0].samples, static_cast<std::uint64_t>(samplable->getSampleCount()));

            sampler.start(); // left running: the destructor stops it and logs the summary
            samplable->waitForSamples(samplable->getSampleCount() + 1);
        }
        static_assert(std::is_nothrow_destructible_v<Domain::BackgroundSampler>);
    }
    spdlog::set_level(previousLevel);
}

TEST(BackgroundSamplerTest, MetricsStartOverOnRestart)
{
    Domain::SamplerConfig config;
    config.interval = 100ms;
    Domain::BackgroundSampler sampler(config);
    const auto samplable = std::make_shared<MockSamplable>();
    sampler.addSamplable(samplable);
    sampler.start();
    samplable->waitForSamples(2);
    sampler.stop();
    const int firstRunSamples = samplable->getSampleCount();
    ASSERT_EQ(sampler.metrics().samplables.at(0).samples, static_cast<std::uint64_t>(firstRunSamples));

    // After stop() the sampler thread has joined, so the callback count and the metrics are final and
    // comparable without racing the sampler: the restarted run's metrics count only its own samples.
    sampler.start();
    samplable->waitForSamples(firstRunSamples + 1);
    sampler.stop();
    const int secondRunSamples = samplable->getSampleCount() - firstRunSamples;
    ASSERT_GE(secondRunSamples, 1);
    EXPECT_EQ(sampler.metrics().samplables.at(0).samples, static_cast<std::uint64_t>(secondRunSamples));
}

// start() as a transaction: a failure to create the thread (here a std::bad_alloc from each of its
// allocations in turn: the thread name's copy, the jthread's stop state and thread state) leaves the
// sampler stopped and startable, rather than "running" with no thread, which stop() could never
// recover from.
TEST(BackgroundSamplerTest, AFailedStartLeavesTheSamplerStoppedAndStartable)
{
#if defined(TASKSMACK_NO_ALLOCATOR_HOOK)
    GTEST_SKIP() << TASKSMACK_NO_ALLOCATOR_HOOK;
#else
    // Longer than any small-string buffer, so copying the name allocates too.
    const Domain::SamplerConfig config{.interval = 100ms, .threadName = std::string(48, 'n')};
    int failedStarts = 0;
    for (std::int64_t failAt = 0; failAt < 256; ++failAt)
    {
        SCOPED_TRACE("failing allocation " + std::to_string(failAt));
        const auto samplable = std::make_shared<MockSamplable>();
        Domain::BackgroundSampler sampler(config);
        sampler.addSamplable(samplable);

        bool threw = false;
        bool pending = false;
        {
            const TestSupport::FailAllocationAfter failure(failAt);
            try
            {
                sampler.start();
            }
            catch (const std::bad_alloc&)
            {
                threw = true;
            }
            pending = TestSupport::allocationFailurePending();
        }

        if (threw)
        {
            ++failedStarts;
            EXPECT_FALSE(sampler.isRunning());
            sampler.start(); // startable again
        }
        samplable->waitForSamples(1);
        sampler.stop();
        EXPECT_FALSE(sampler.isRunning());
        if (pending)
        {
            break; // start() made fewer allocations than failAt: every one of them has been failed
        }
    }
    EXPECT_GT(failedStarts, 0);
#endif
}

#if !defined(TASKSMACK_NO_ALLOCATOR_HOOK)
namespace
{

/// From inside its first sample() -- on the sampler thread -- arms the allocation hook to fail the
/// sampler thread's `failAt`-th allocation after it returns: the sampler's own bookkeeping (the pass's
/// metrics, then the next pass's registration copy and duration storage), outside every sample()'s
/// catch (#2317). Its second sample() records whether that failure fired, and disarms.
class AllocationFailureArmingSamplable : public Domain::ISamplable
{
  public:
    static constexpr std::size_t MAX_SAMPLES = 64;

    explicit AllocationFailureArmingSamplable(std::int64_t failAt) : m_FailAt(failAt)
    {
        m_SampleTimes.reserve(MAX_SAMPLES); // so sample() itself never allocates
    }

    void sample() override
    {
        bool arm = false;
        {
            const std::scoped_lock lock(m_Mutex);
            if (m_SampleTimes.size() < MAX_SAMPLES)
            {
                m_SampleTimes.push_back(std::chrono::steady_clock::now());
            }
            if (m_SampleTimes.size() == 1)
            {
                arm = true;
            }
            else if (m_SampleTimes.size() == 2)
            {
                m_FailurePending = TestSupport::allocationFailurePending();
                TestSupport::armAllocationFailure(-1);
            }
        }
        m_Changed.notify_all();
        if (arm)
        {
            TestSupport::armAllocationFailure(m_FailAt); // last: nothing of this sample() is counted
        }
    }

    [[nodiscard]] bool waitForSamples(std::size_t count)
    {
        std::unique_lock lock(m_Mutex);
        return m_Changed.wait_for(lock, 5000ms, [this, count] { return m_SampleTimes.size() >= count; });
    }

    [[nodiscard]] std::size_t samples() const
    {
        const std::scoped_lock lock(m_Mutex);
        return m_SampleTimes.size();
    }

    /// The time between the first two samples: the pass whose bookkeeping failed, and the next.
    [[nodiscard]] std::chrono::steady_clock::duration firstGap() const
    {
        const std::scoped_lock lock(m_Mutex);
        return m_SampleTimes.at(1) - m_SampleTimes.at(0);
    }

    /// Whether the armed failure had yet to fire by the second sample: the sampler made fewer than
    /// failAt + 1 allocations between them.
    [[nodiscard]] bool failurePending() const
    {
        const std::scoped_lock lock(m_Mutex);
        return m_FailurePending;
    }

  private:
    std::int64_t m_FailAt;
    mutable std::mutex m_Mutex;
    std::condition_variable m_Changed;
    std::vector<std::chrono::steady_clock::time_point> m_SampleTimes;
    bool m_FailurePending = false;
};

} // namespace
#endif

// A std::bad_alloc in the sampler's own bookkeeping -- the metrics resize and name copies after a
// pass, the next pass's registration copy and duration storage -- is outside every sample()'s catch:
// it escaped the thread's entry point and std::terminate'd the app (#2317). Fails each of those
// allocations in turn: the sampler must survive, keep sampling at its interval (no busy retry), and
// keep its metrics consistent.
TEST(BackgroundSamplerTest, AFailedAllocationInThePassBookkeepingIsContained)
{
#if defined(TASKSMACK_NO_ALLOCATOR_HOOK)
    GTEST_SKIP() << TASKSMACK_NO_ALLOCATOR_HOOK;
#else
    constexpr auto INTERVAL = 100ms;
    constexpr std::size_t SAMPLES = 3;
    // Longer than any small-string buffer, so copying the names allocates too.
    const std::string armingName(48, 'a');
    const std::string otherName(48, 'b');
    int failures = 0;
    for (std::int64_t failAt = 0; failAt < 256; ++failAt)
    {
        SCOPED_TRACE("failing allocation " + std::to_string(failAt));
        const auto arming = std::make_shared<AllocationFailureArmingSamplable>(failAt);
        const auto other = std::make_shared<MockSamplable>();
        Domain::BackgroundSampler sampler(Domain::SamplerConfig{.interval = INTERVAL});
        sampler.addSamplable(arming, armingName);
        sampler.addSamplable(other, otherName);
        sampler.start();

        // Sampling carries on after the failure (before #2317 the test binary terminated here).
        ASSERT_TRUE(arming->waitForSamples(SAMPLES));
        sampler.stop();

        // A failed pass is not retried straight away: the next sample waits for the interval. (A
        // 10 ms margin for the time between a pass's start and its first sample.)
        EXPECT_GE(arming->firstGap(), INTERVAL - 10ms);

        // The metrics were left consistent: every samplable named, and no sample counted that did not
        // happen; at most the one failed pass is missing (and the last pass's second sample, when
        // stop() landed between the two).
        const auto metrics = sampler.metrics();
        ASSERT_EQ(metrics.samplables.size(), 2U);
        EXPECT_EQ(metrics.samplables[0].name, armingName);
        EXPECT_EQ(metrics.samplables[1].name, otherName);
        const auto armingSamples = static_cast<std::uint64_t>(arming->samples());
        const std::uint64_t recorded = metrics.samplables[0].samples;
        EXPECT_LE(recorded, armingSamples);
        EXPECT_GE(recorded + 1, armingSamples);
        EXPECT_LE(metrics.samplables[1].samples, recorded);
        EXPECT_GE(metrics.samplables[1].samples + 1, recorded);
        EXPECT_GE(metrics.pass.samples, recorded);
        EXPECT_LE(metrics.pass.samples, recorded + 1);

        if (arming->failurePending())
        {
            break; // the bookkeeping made fewer allocations than failAt + 1: every one has been failed
        }
        ++failures;
        if (HasFailure())
        {
            return; // one failing allocation point is enough to report
        }
    }
    // The metrics resize, both name copies, the registration copy (its buffer and both names) and the
    // durations: each was failed.
    EXPECT_GE(failures, 7);
#endif
}

namespace
{

/// Swaps the default logger for one that records every line at @p level (debug unless told), for a
/// test that checks what a sampler logs (#3153); restores the previous one when it goes. Read text()
/// only after the sampler has stopped: the sampler thread writes the stream while it runs.
class SamplerLogCapture
{
  public:
    explicit SamplerLogCapture(spdlog::level::level_enum level = spdlog::level::debug) : m_Previous(spdlog::default_logger())
    {
        // _mt: the sampler thread logs through it.
        auto logger = std::make_shared<spdlog::logger>(std::string(LOGGER_NAME), std::make_shared<spdlog::sinks::ostream_sink_mt>(m_Log));
        logger->set_level(level);
        spdlog::set_default_logger(std::move(logger));
    }

    // NOLINTNEXTLINE(bugprone-exception-escape) - spdlog swapping the default logger may theoretically throw; a test helper
    ~SamplerLogCapture()
    {
        spdlog::set_default_logger(m_Previous);
        spdlog::drop(std::string(LOGGER_NAME));
    }

    SamplerLogCapture(const SamplerLogCapture&) = delete;
    SamplerLogCapture& operator=(const SamplerLogCapture&) = delete;
    SamplerLogCapture(SamplerLogCapture&&) = delete;
    SamplerLogCapture& operator=(SamplerLogCapture&&) = delete;

    [[nodiscard]] std::string text() const
    {
        return m_Log.str();
    }

  private:
    static constexpr std::string_view LOGGER_NAME = "sampler-timing-test";
    std::ostringstream m_Log;
    std::shared_ptr<spdlog::logger> m_Previous;
};

} // namespace

TEST(BackgroundSamplerTest, TheTimingSummaryNamesItsSamplerAndEachTimingsDistribution)
{
    // Known durations, formatted as the log lines give them (#3153): microseconds, with the
    // percentiles from the histogram's buckets clamped to each timing's shortest and longest.
    Domain::SamplerMetrics metrics;
    metrics.backoffs = 1;
    metrics.pass.samples = 2;
    metrics.pass.overruns = 1;
    metrics.pass.histogram.record(100us);
    metrics.pass.histogram.record(300us);
    Domain::SampleTiming storage{.name = "storage", .samples = 2};
    storage.histogram.record(50us);
    storage.histogram.record(50us);
    metrics.samplables.push_back(storage);

    EXPECT_EQ(Domain::formatTimingSummary("ts-sampler-disk", "stopped", metrics),
              "BackgroundSampler ts-sampler-disk: stopped after 2 passes, 1 backoffs; timings in us: "
              "pass n=2 mean=200 p50=100 p95=300 max=300 overruns=1; storage n=2 mean=50 p50=50 p95=50 max=50 overruns=0");
}

TEST(BackgroundSamplerTest, TheStopSummaryNamesItsSampler)
{
    // Before #3153 every sampler's stop line read "BackgroundSampler: stopped after ..." and the five
    // could only be told apart by their figures. Now each is named by its thread.
    const SamplerLogCapture log;
    const auto samplable = std::make_shared<MockSamplable>();
    {
        Domain::BackgroundSampler sampler(Domain::SamplerConfig{.interval = 100ms, .threadName = "ts-test-stop"});
        sampler.addSamplable(samplable, "probe");
        sampler.start();
        samplable->waitForSamples(2);
        sampler.stop();
    }

    const std::string text = log.text();
    EXPECT_NE(text.find("BackgroundSampler ts-test-stop: stopped after "), std::string::npos) << text;
    EXPECT_NE(text.find("timings in us: pass n="), std::string::npos) << text;
    EXPECT_NE(text.find("; probe n="), std::string::npos) << text;
    EXPECT_NE(text.find(" p95="), std::string::npos) << text;
    // The periodic summary is minutes away: only the stop line was logged.
    EXPECT_EQ(text.find("ts-test-stop: running after"), std::string::npos) << text;
}

TEST(BackgroundSamplerTest, TheTimingSummaryIsAlsoLoggedWhileTheSamplerRuns)
{
    // Every timingSummaryPeriod, from the sampler thread after a pass (#3153), so a long run's log has
    // the distribution before shutdown. A 1 ms period here: due after every pass from the second.
    const SamplerLogCapture log;
    const auto samplable = std::make_shared<MockSamplable>();
    Domain::BackgroundSampler sampler(Domain::SamplerConfig{.interval = 100ms, .threadName = "ts-test-period", .timingSummaryPeriod = 1ms});
    sampler.addSamplable(samplable, "probe");
    sampler.start();
    ASSERT_TRUE(waitFor([&] { return sampler.metrics().pass.samples >= 3; }));
    sampler.stop();

    const std::string text = log.text();
    EXPECT_NE(text.find("BackgroundSampler ts-test-period: running after "), std::string::npos) << text;
    EXPECT_NE(text.find("BackgroundSampler ts-test-period: stopped after "), std::string::npos) << text;
}

TEST(BackgroundSamplerTest, TheTimingSummaryIsNotFormattedWithoutDebugLogging)
{
    // At info (a release build's level, and warn by default) neither summary is logged, though the
    // periodic one falls due after every pass here: the line isn't even formatted (#3153).
    const SamplerLogCapture log(spdlog::level::info);
    const auto samplable = std::make_shared<MockSamplable>();
    Domain::BackgroundSampler sampler(Domain::SamplerConfig{.interval = 100ms, .threadName = "ts-test-quiet", .timingSummaryPeriod = 1ms});
    sampler.addSamplable(samplable, "probe");
    sampler.start();
    ASSERT_TRUE(waitFor([&] { return sampler.metrics().pass.samples >= 3; }));
    sampler.stop();

    const std::string text = log.text();
    EXPECT_EQ(text.find("ts-test-quiet: running after"), std::string::npos) << text;
    EXPECT_EQ(text.find("ts-test-quiet: stopped after"), std::string::npos) << text;
    EXPECT_GE(sampler.metrics().pass.histogram.count(), 3U); // the timings were still kept
}

TEST(BackgroundSamplerTest, EveryPassIsCountedInTheHistogramsAndPublishedToTheBoard)
{
    // The histograms count what the scalar metrics count, and the board -- what the Render Metrics
    // overlay reads, never the sampler -- holds the sampler's pass timing after its latest pass (#3153).
    const auto samplable = std::make_shared<MockSamplable>();
    Domain::BackgroundSampler sampler(Domain::SamplerConfig{.interval = 100ms, .threadName = "ts-test-board"});
    sampler.addSamplable(samplable, "probe");
    sampler.start();
    ASSERT_TRUE(waitFor([&] { return sampler.metrics().pass.samples >= 2; }));
    sampler.stop();

    const auto metrics = sampler.metrics();
    EXPECT_EQ(metrics.pass.histogram.count(), metrics.pass.samples);
    EXPECT_EQ(metrics.pass.histogram.max(), metrics.pass.maxDuration);
    ASSERT_EQ(metrics.samplables.size(), 1U);
    EXPECT_EQ(metrics.samplables[0].histogram.count(), metrics.samplables[0].samples);
    EXPECT_LE(metrics.samplables[0].histogram.percentile(0.95), metrics.samplables[0].maxDuration);

    const auto rows = Domain::SamplerTimingBoard::global().snapshot();
    const auto row = std::ranges::find(rows, std::string("ts-test-board"), &Domain::SamplerTimingRow::sampler);
    ASSERT_NE(row, rows.end());
    EXPECT_EQ(row->pass.count(), metrics.pass.samples);
    EXPECT_EQ(row->pass.max(), metrics.pass.maxDuration);
    EXPECT_EQ(row->overruns, metrics.pass.overruns);
    EXPECT_EQ(row->backoffs, metrics.backoffs);
}

// =============================================================================
// The publication wake (#3156): a pass that sampled, and the start hook that seeded, tell the frame
// loop there is new data to show.
// =============================================================================

namespace
{

// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables) - the hook takes a plain function
std::atomic<int> g_PublicationWakes{0};

void countPublicationWake() noexcept
{
    g_PublicationWakes.fetch_add(1);
}

/// Installs countPublicationWake() as the publication hook for one test, starting the count at 0.
class PublicationWakeCounter
{
  public:
    PublicationWakeCounter() noexcept
    {
        g_PublicationWakes = 0;
        static_cast<void>(Domain::PublicationWake::setHandler(&countPublicationWake));
    }

    ~PublicationWakeCounter()
    {
        static_cast<void>(Domain::PublicationWake::setHandler(nullptr));
    }

    PublicationWakeCounter(const PublicationWakeCounter&) = delete;
    PublicationWakeCounter& operator=(const PublicationWakeCounter&) = delete;
    PublicationWakeCounter(PublicationWakeCounter&&) = delete;
    PublicationWakeCounter& operator=(PublicationWakeCounter&&) = delete;

    [[nodiscard]] static int wakes() noexcept
    {
        return g_PublicationWakes.load();
    }
};

} // namespace

TEST(BackgroundSamplerTest, EveryPassThatSampledWakesTheFrameLoopOnceAfterItsSamples)
{
    const PublicationWakeCounter counter;
    const auto first = std::make_shared<MockSamplable>();
    const auto second = std::make_shared<MockSamplable>();
    Domain::SamplerConfig config;
    config.interval = 100ms;
    Domain::BackgroundSampler sampler(config);
    sampler.addSamplable(first);
    sampler.addSamplable(second);
    sampler.start();
    second->waitForSamples(3);
    // The third pass's wake comes after its samples.
    EXPECT_TRUE(waitFor([] { return PublicationWakeCounter::wakes() >= 3; }));
    sampler.stop();
    // One wake a pass, not one a samplable: two samplables, as many wakes as passes that sampled (the
    // first samplable is in every one of them; a stop can end a pass before the second).
    EXPECT_EQ(PublicationWakeCounter::wakes(), first->getSampleCount());
}

TEST(BackgroundSamplerTest, APassThatSampledNothingDoesNotWakeTheFrameLoop)
{
    const PublicationWakeCounter counter;
    Domain::SamplerConfig config;
    config.interval = 100ms;
    Domain::BackgroundSampler sampler(config);
    {
        const auto released = std::make_shared<MockSamplable>();
        sampler.addSamplable(released);
    } // its owner released it: every pass skips it
    // The passes are counted by a samplable that reads nothing, so it wakes nothing itself (#4360: a fixed sleep let a
    // sampler that ran no pass pass the test).
    const auto clock = std::make_shared<IdleSamplable>();
    sampler.addSamplable(clock);
    sampler.start();
    clock->waitForSamples(3, 10000ms);
    sampler.stop();
    EXPECT_GE(clock->getSampleCount(), 3);
    EXPECT_EQ(PublicationWakeCounter::wakes(), 0);
}

TEST(BackgroundSamplerTest, APassWhoseSamplesPublishedNothingDoesNotWakeTheFrameLoop)
{
    const PublicationWakeCounter counter;
    const auto idle = std::make_shared<IdleSamplable>();
    Domain::SamplerConfig config;
    config.interval = 50ms;
    Domain::BackgroundSampler sampler(config);
    sampler.addSamplable(idle);
    sampler.start();
    idle->waitForSamples(3); // called on every pass...
    sampler.stop();
    EXPECT_EQ(PublicationWakeCounter::wakes(), 0); // ...but none of them woke the frame loop
}

TEST(BackgroundSamplerTest, APassWakesTheFrameLoopIfAnyOfItsSamplesMayHavePublished)
{
    const PublicationWakeCounter counter;
    const auto idle = std::make_shared<IdleSamplable>();
    const auto reads = std::make_shared<MockSamplable>();
    Domain::SamplerConfig config;
    config.interval = 100ms;
    Domain::BackgroundSampler sampler(config);
    sampler.addSamplable(idle);
    sampler.addSamplable(reads);
    sampler.start();
    reads->waitForSamples(3);
    EXPECT_TRUE(waitFor([] { return PublicationWakeCounter::wakes() >= 3; }));
    sampler.stop();
    EXPECT_EQ(PublicationWakeCounter::wakes(), reads->getSampleCount());
}

TEST(BackgroundSamplerTest, TheStartHooksSeedWakesTheFrameLoopBeforeTheFirstPass)
{
    const PublicationWakeCounter counter;
    std::atomic<bool> seeded{false};
    const auto samplable = std::make_shared<MockSamplable>();
    Domain::SamplerConfig config;
    config.interval = 5000ms; // no pass samples during the test
    config.firstSampleAfterInterval = true;
    config.onThreadStart = [&seeded]
    {
        seeded = true;
    };
    Domain::BackgroundSampler sampler(config);
    sampler.addSamplable(samplable);
    sampler.start();
    EXPECT_TRUE(waitFor([] { return PublicationWakeCounter::wakes() >= 1; }));
    sampler.stop();
    EXPECT_TRUE(seeded.load());
    EXPECT_EQ(samplable->getSampleCount(), 0);
    EXPECT_EQ(PublicationWakeCounter::wakes(), 1);
}
