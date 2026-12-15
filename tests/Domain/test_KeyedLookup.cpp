// Tests for Domain::KeyedLookup (#3718): a lookup made once per key on a worker thread of its own, taken by a
// later find().

#include "Domain/KeyedLookup.h"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <format>
#include <map>
#include <mutex>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace Domain
{
namespace
{

constexpr std::string_view LOOKUP_THREAD_NAME = "ts-test-lookup";
constexpr std::chrono::milliseconds LOOKUP_WAIT{5000};

/// What the fake lookup was asked, and where.
struct Calls
{
    std::mutex mutex;
    std::map<std::string, int> byKey;
    std::thread::id thread;
    bool gateOpen = true;    ///< Closed: a lookup waits until it opens
    bool emptyNamed = false; ///< Whether "empty" has a name yet; until then it answers ""
    int entered = 0;         ///< Lookups begun, gate or not
    std::condition_variable gateChanged;
};

Calls& calls()
{
    static Calls state;
    return state;
}

/// The lookups' clock in the retry tests, moved by hand; read on the worker's thread.
std::atomic<std::chrono::steady_clock::rep>& fakeTicks()
{
    static std::atomic<std::chrono::steady_clock::rep> ticks{0};
    return ticks;
}

std::chrono::steady_clock::time_point fakeNow()
{
    return std::chrono::steady_clock::time_point(std::chrono::steady_clock::duration(fakeTicks().load()));
}

void advanceClock(std::chrono::steady_clock::duration by)
{
    fakeTicks() += by.count();
}

constexpr std::chrono::milliseconds FIRST_RETRY{30'000};
constexpr std::chrono::milliseconds LATER_RETRY{300'000};

std::atomic<int>& drainsBegun()
{
    static std::atomic<int> count{0};
    return count;
}

std::atomic<int>& drainsEnded()
{
    static std::atomic<int> count{0};
    return count;
}

/// Every hook call in order, with the thread it ran on (#5160): printed when the counts don't add up.
struct DrainEvents
{
    std::mutex mutex;
    std::vector<std::string> events;
};

DrainEvents& drainEvents()
{
    static DrainEvents events;
    return events;
}

void recordDrainEvent(std::string_view what, int count)
{
    std::ostringstream thread;
    thread << std::this_thread::get_id();
    const std::scoped_lock lock(drainEvents().mutex);
    drainEvents().events.push_back(std::format("{} {} on {}", what, count, thread.str()));
}

/// The hook calls so far, one line each.
[[nodiscard]] std::string drainEventLog()
{
    const std::scoped_lock lock(drainEvents().mutex);
    std::string log;
    for (const std::string& event : drainEvents().events)
    {
        log += event;
        log += '\n';
    }
    return log;
}

void beginDrain()
{
    recordDrainEvent("begin", ++drainsBegun());
}

void endDrain()
{
    recordDrainEvent("end", ++drainsEnded());
}

/// The passes begun once each has ended too, waiting up to @p wait for the last end hook: it runs on the worker's
/// thread just after the queue empties, so after waitUntilIdle() has returned (#5160). The two counts are separate
/// loads: a whole pass between them would read as one end too many, and the next try reads them again. Counts still
/// unequal at the deadline mean a pass that never ended or one that kept running, and the hook log shows which.
[[nodiscard]] std::pair<int, int> settledDrainCounts(std::chrono::milliseconds wait)
{
    const auto deadline = std::chrono::steady_clock::now() + wait;
    while (true)
    {
        const int begun = drainsBegun().load();
        const int ended = drainsEnded().load();
        if (begun == ended || std::chrono::steady_clock::now() >= deadline)
        {
            return {begun, ended};
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
}

std::string lookUp(const std::string& key)
{
    std::unique_lock lock(calls().mutex);
    ++calls().entered;
    calls().gateChanged.notify_all();
    calls().gateChanged.wait(lock, [] { return calls().gateOpen; });
    ++calls().byKey[key];
    calls().thread = std::this_thread::get_id();
    if (key == "throws")
    {
        throw std::runtime_error("lookup failed");
    }
    if (key == "fatal")
    {
        throw 1; // NOLINT(bugprone-std-exception-baseclass) - no std::exception: what the header says ends the worker
    }
    if (key == "empty" && !calls().emptyNamed)
    {
        return {};
    }
    return "name of " + key;
}

void setGate(bool open)
{
    {
        const std::scoped_lock lock(calls().mutex);
        calls().gateOpen = open;
    }
    calls().gateChanged.notify_all();
}

class KeyedLookupTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        const std::scoped_lock lock(calls().mutex);
        calls().byKey.clear();
        calls().thread = {};
        calls().gateOpen = true;
        calls().entered = 0;
        calls().emptyNamed = false;
        fakeTicks() = 0;
        drainsBegun() = 0;
        drainsEnded() = 0;
        {
            const std::scoped_lock events(drainEvents().mutex);
            drainEvents().events.clear();
        }
    }
    void TearDown() override
    {
        setGate(true); // Never leave a worker blocked in a lookup
    }

    [[nodiscard]] static int lookupsOf(const std::string& key)
    {
        const std::scoped_lock lock(calls().mutex);
        const auto found = calls().byKey.find(key);
        return found != calls().byKey.end() ? found->second : 0;
    }
};

TEST_F(KeyedLookupTest, AKeyIsLookedUpOnTheWorkersThreadAndTakenByALaterFind)
{
    KeyedLookup<std::string> lookup({.threadName = LOOKUP_THREAD_NAME, .beginDrain = &beginDrain, .endDrain = &endDrain}, &lookUp);
    EXPECT_FALSE(lookup.find("App.1").has_value()) << "queued, not looked up here";
    ASSERT_TRUE(lookup.waitUntilIdle(LOOKUP_WAIT));
    EXPECT_EQ(lookup.find("App.1"), std::optional<std::string>("name of App.1"));
    {
        const std::scoped_lock lock(calls().mutex);
        EXPECT_NE(calls().thread, std::this_thread::get_id());
    }
    EXPECT_GE(drainsBegun().load(), 1);
    // Idle comes as the queue empties; the pass's end hook runs just after, on the worker's thread.
    const auto deadline = std::chrono::steady_clock::now() + LOOKUP_WAIT;
    while (drainsEnded().load() != drainsBegun().load() && std::chrono::steady_clock::now() < deadline)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    EXPECT_EQ(drainsBegun().load(), drainsEnded().load()) << "each pass over the queue ends what it began";
}

TEST_F(KeyedLookupTest, AKeyIsLookedUpOnceHoweverOftenItIsAskedFor)
{
    setGate(false);
    KeyedLookup<std::string> lookup({.threadName = LOOKUP_THREAD_NAME}, &lookUp);
    for (int i = 0; i < 5; ++i)
    {
        EXPECT_FALSE(lookup.find("App.1").has_value());
    }
    setGate(true);
    ASSERT_TRUE(lookup.waitUntilIdle(LOOKUP_WAIT));
    for (int i = 0; i < 5; ++i)
    {
        EXPECT_TRUE(lookup.find("App.1").has_value());
    }
    EXPECT_EQ(lookupsOf("App.1"), 1);
}

/// A lookup with the shipped retry schedule (two retries: FIRST_RETRY, then LATER_RETRY) on the fake clock.
KeyedLookup<std::string>::Options retryOptions(std::size_t maxEntries = 512)
{
    return {
        .threadName = LOOKUP_THREAD_NAME,
        .maxEntries = maxEntries,
        .maxRetries = 2,
        .firstRetry = FIRST_RETRY,
        .laterRetry = LATER_RETRY,
        .now = &fakeNow,
    };
}

/// find() until @p key's lookup in progress, if any, has been answered; that answer.
std::optional<std::string> findSettled(KeyedLookup<std::string>& lookup, const std::string& key)
{
    (void) lookup.find(key);
    EXPECT_TRUE(lookup.waitUntilIdle(LOOKUP_WAIT));
    return lookup.find(key);
}

// #3794: a lookup that threw keeps no answer. find() answers nullopt, as while it waits, and the key is asked
// again after the first retry interval, then after the later one; out of retries, it answers none for good.
TEST_F(KeyedLookupTest, ALookupThatThrowsIsAskedAgainTwiceThenAnswersNone)
{
    KeyedLookup<std::string> lookup(retryOptions(), &lookUp);
    EXPECT_EQ(findSettled(lookup, "throws"), std::nullopt) << "no answer kept";
    for (int i = 0; i < 5; ++i)
    {
        EXPECT_EQ(lookup.find("throws"), std::nullopt);
    }
    advanceClock(FIRST_RETRY - std::chrono::milliseconds(1));
    EXPECT_EQ(findSettled(lookup, "throws"), std::nullopt);
    EXPECT_EQ(lookupsOf("throws"), 1) << "not asked again before the first retry";

    advanceClock(std::chrono::milliseconds(1));
    for (int i = 0; i < 5; ++i)
    {
        EXPECT_EQ(lookup.find("throws"), std::nullopt);
    }
    ASSERT_TRUE(lookup.waitUntilIdle(LOOKUP_WAIT));
    EXPECT_EQ(lookupsOf("throws"), 2) << "asked once more, not once a find()";

    advanceClock(FIRST_RETRY);
    EXPECT_EQ(findSettled(lookup, "throws"), std::nullopt);
    EXPECT_EQ(lookupsOf("throws"), 2) << "the second retry waits the later interval";
    advanceClock(LATER_RETRY - FIRST_RETRY);
    EXPECT_EQ(findSettled(lookup, "throws"), std::optional<std::string>(std::string{})) << "out of retries: none, kept";
    EXPECT_EQ(lookupsOf("throws"), 3);

    advanceClock(LATER_RETRY * 100);
    EXPECT_EQ(findSettled(lookup, "throws"), std::optional<std::string>(std::string{}));
    EXPECT_EQ(lookupsOf("throws"), 3) << "no retry after the last";
}

// #3794: an empty answer, the usual one (most processes have no Start-menu entry), is kept and answered, and
// asked again at most twice: after the first retry interval and the later one. Then it is kept for the session.
TEST_F(KeyedLookupTest, AnEmptyAnswerIsAskedAgainAtMostTwice)
{
    KeyedLookup<std::string> lookup(retryOptions(), &lookUp);
    EXPECT_EQ(findSettled(lookup, "empty"), std::optional<std::string>(std::string{}));
    advanceClock(FIRST_RETRY / 2);
    EXPECT_EQ(findSettled(lookup, "empty"), std::optional<std::string>(std::string{}));
    EXPECT_EQ(lookupsOf("empty"), 1) << "not asked again before the first retry";

    advanceClock(FIRST_RETRY);
    setGate(false);
    for (int i = 0; i < 5; ++i)
    {
        EXPECT_FALSE(lookup.find("empty").has_value()) << "queued again, once";
    }
    setGate(true);
    ASSERT_TRUE(lookup.waitUntilIdle(LOOKUP_WAIT));
    EXPECT_EQ(lookup.find("empty"), std::optional<std::string>(std::string{}));
    EXPECT_EQ(lookupsOf("empty"), 2);

    advanceClock(LATER_RETRY);
    EXPECT_EQ(findSettled(lookup, "empty"), std::optional<std::string>(std::string{}));
    EXPECT_EQ(lookupsOf("empty"), 3) << "the second and last retry";

    for (int hour = 0; hour < 24; ++hour)
    {
        advanceClock(std::chrono::hours(1));
        EXPECT_EQ(findSettled(lookup, "empty"), std::optional<std::string>(std::string{}));
    }
    EXPECT_EQ(lookupsOf("empty"), 3) << "no third retry: the empty answer is kept for the session";
}

// #3794: a name that appears by a retry (the shell's Apps folder not ready at sign-in) is found, and kept.
TEST_F(KeyedLookupTest, AnAnswerFoundOnARetryIsKept)
{
    KeyedLookup<std::string> lookup(retryOptions(), &lookUp);
    EXPECT_EQ(findSettled(lookup, "empty"), std::optional<std::string>(std::string{}));
    {
        const std::scoped_lock lock(calls().mutex);
        calls().emptyNamed = true; // The shell has it now
    }
    advanceClock(FIRST_RETRY);
    EXPECT_EQ(findSettled(lookup, "empty"), std::optional<std::string>("name of empty"));
    EXPECT_EQ(lookupsOf("empty"), 2);

    advanceClock(LATER_RETRY * 100);
    EXPECT_EQ(findSettled(lookup, "empty"), std::optional<std::string>("name of empty"));
    EXPECT_EQ(lookupsOf("empty"), 2) << "a name is kept, not asked again";
}

// With no retries a key's first answer, empty or failed, is kept for good.
TEST_F(KeyedLookupTest, WithNoRetriesTheFirstAnswerIsKept)
{
    KeyedLookup<std::string>::Options options = retryOptions();
    options.maxRetries = 0;
    KeyedLookup<std::string> lookup(options, &lookUp);
    EXPECT_EQ(findSettled(lookup, "throws"), std::optional<std::string>(std::string{}));
    EXPECT_EQ(findSettled(lookup, "empty"), std::optional<std::string>(std::string{}));
    advanceClock(LATER_RETRY * 100);
    EXPECT_EQ(findSettled(lookup, "throws"), std::optional<std::string>(std::string{}));
    EXPECT_EQ(findSettled(lookup, "empty"), std::optional<std::string>(std::string{}));
    EXPECT_EQ(lookupsOf("throws"), 1);
    EXPECT_EQ(lookupsOf("empty"), 1);
}

// A full table forgets an empty or failed answer too, but never a key still waiting.
TEST_F(KeyedLookupTest, AFullTableForgetsAnEmptyOrFailedAnswer)
{
    KeyedLookup<std::string> lookup(retryOptions(2), &lookUp);
    for (const std::string key : {"empty", "throws"})
    {
        (void) lookup.find(key);
        ASSERT_TRUE(lookup.waitUntilIdle(LOOKUP_WAIT));
    }
    EXPECT_EQ(lookup.size(), 2U);
    EXPECT_FALSE(lookup.find("A").has_value()) << "room made";
    ASSERT_TRUE(lookup.waitUntilIdle(LOOKUP_WAIT));
    EXPECT_EQ(lookup.find("A"), std::optional<std::string>("name of A"));
    EXPECT_LE(lookup.size(), 2U);
}

TEST_F(KeyedLookupTest, AFullQueueTurnsAKeyAwayAndALaterFindAsksAgain)
{
    setGate(false);
    KeyedLookup<std::string> lookup({.threadName = LOOKUP_THREAD_NAME, .maxQueued = 1}, &lookUp);
    (void) lookup.find("A");
    {
        std::unique_lock lock(calls().mutex); // "A" is taken off the queue into its (held) lookup
        ASSERT_TRUE(calls().gateChanged.wait_for(lock, LOOKUP_WAIT, [] { return calls().entered == 1; }));
    }
    EXPECT_FALSE(lookup.find("B").has_value()) << "queued: the one place in the queue";
    EXPECT_FALSE(lookup.find("C").has_value()) << "turned away";
    EXPECT_EQ(lookup.size(), 2U) << "A in progress and B waiting; C isn't held";
    setGate(true);
    ASSERT_TRUE(lookup.waitUntilIdle(LOOKUP_WAIT));
    EXPECT_FALSE(lookup.find("C").has_value()) << "asked again: queued now";
    ASSERT_TRUE(lookup.waitUntilIdle(LOOKUP_WAIT));
    EXPECT_EQ(lookup.find("C"), std::optional<std::string>("name of C"));
    EXPECT_EQ(lookupsOf("C"), 1);
}

TEST_F(KeyedLookupTest, AFullTableForgetsWhatWasAnsweredAndAsksAgain)
{
    KeyedLookup<std::string> lookup({.threadName = LOOKUP_THREAD_NAME, .maxEntries = 2}, &lookUp);
    for (const std::string key : {"A", "B"})
    {
        (void) lookup.find(key);
        ASSERT_TRUE(lookup.waitUntilIdle(LOOKUP_WAIT));
        EXPECT_TRUE(lookup.find(key).has_value());
    }
    EXPECT_FALSE(lookup.find("C").has_value()) << "the answers taken are forgotten to make room";
    ASSERT_TRUE(lookup.waitUntilIdle(LOOKUP_WAIT));
    EXPECT_TRUE(lookup.find("C").has_value());
    EXPECT_LE(lookup.size(), 2U);
    EXPECT_FALSE(lookup.find("A").has_value()) << "forgotten: asked again";
    ASSERT_TRUE(lookup.waitUntilIdle(LOOKUP_WAIT));
    EXPECT_EQ(lookupsOf("A"), 2);
}

// A table full of keys still waiting for their answers keeps them all: a new key is turned away, not let in by
// forgetting one in flight, and is asked again once there's room.
TEST_F(KeyedLookupTest, AFullTableOfKeysInFlightTurnsANewKeyAway)
{
    setGate(false);
    KeyedLookup<std::string> lookup({.threadName = LOOKUP_THREAD_NAME, .maxEntries = 2}, &lookUp);
    (void) lookup.find("A");
    bool entered = false;
    {
        std::unique_lock lock(calls().mutex); // "A" is taken off the queue into its (held) lookup
        entered = calls().gateChanged.wait_for(lock, LOOKUP_WAIT, [] { return calls().entered == 1; });
    }
    if (!entered)
    {
        setGate(true); // before the assertion returns: the lookup's destructor joins a worker the gate would hold
    }
    ASSERT_TRUE(entered) << "A's lookup never began";
    EXPECT_FALSE(lookup.find("B").has_value()) << "queued";
    EXPECT_FALSE(lookup.find("C").has_value()) << "turned away: A and B are both in flight";
    EXPECT_EQ(lookup.size(), 2U) << "A and B kept; C isn't held";
    setGate(true);
    ASSERT_TRUE(lookup.waitUntilIdle(LOOKUP_WAIT));
    EXPECT_EQ(lookup.find("A"), std::optional<std::string>("name of A"));
    EXPECT_EQ(lookup.find("B"), std::optional<std::string>("name of B"));
    EXPECT_EQ(lookupsOf("C"), 0) << "a key turned away isn't looked up";
    EXPECT_FALSE(lookup.find("C").has_value()) << "asked again: the answers taken make room";
    ASSERT_TRUE(lookup.waitUntilIdle(LOOKUP_WAIT));
    EXPECT_EQ(lookup.find("C"), std::optional<std::string>("name of C"));
    EXPECT_EQ(lookupsOf("C"), 1);
}

// Anything but a std::exception out of a lookup ends the worker, not the process, and nobody goes on waiting for it:
// what was answered stays, and every other key, asked before or after, answers none at once.
TEST_F(KeyedLookupTest, ALookupThatEndsTheWorkerLeavesNoKeyWaiting)
{
    const std::optional<std::string> none(std::in_place);
    KeyedLookup<std::string>::Options options = retryOptions();
    options.beginDrain = &beginDrain;
    options.endDrain = &endDrain;
    KeyedLookup<std::string> lookup(options, &lookUp);
    EXPECT_EQ(findSettled(lookup, "App.1"), std::optional<std::string>("name of App.1"));
    EXPECT_EQ(findSettled(lookup, "throws"), std::nullopt) << "waiting for its retry";

    setGate(false); // so "queued" is still waiting when the worker ends
    EXPECT_EQ(lookup.find("fatal"), std::nullopt);
    EXPECT_EQ(lookup.find("queued"), std::nullopt);
    setGate(true);
    ASSERT_TRUE(lookup.waitUntilIdle(LOOKUP_WAIT)) << "the wait ends with the worker";
    const auto [begunAtEnd, endedAtEnd] = settledDrainCounts(LOOKUP_WAIT);
    EXPECT_EQ(begunAtEnd, endedAtEnd) << "the pass the lookup ended ended what it began\n" << drainEventLog();

    EXPECT_EQ(lookup.find("fatal"), none);
    EXPECT_EQ(lookup.find("queued"), none);
    EXPECT_EQ(lookup.find("throws"), none);
    EXPECT_EQ(lookup.find("asked after"), none) << "at once, not queued for a worker that's gone";
    EXPECT_EQ(lookup.find("App.1"), std::optional<std::string>("name of App.1")) << "an answer already given stays";
    // #5160: nothing asked after the worker ended starts a pass, and every pass begun has ended.
    const auto [begun, ended] = settledDrainCounts(LOOKUP_WAIT);
    EXPECT_EQ(begun, begunAtEnd) << "no pass begins after the worker has ended\n" << drainEventLog();
    EXPECT_EQ(begun, ended) << "every pass ended what it began\n" << drainEventLog();

    advanceClock(LATER_RETRY * 100);
    EXPECT_EQ(lookup.find("throws"), none);
    EXPECT_EQ(lookupsOf("queued"), 0);
    EXPECT_EQ(lookupsOf("throws"), 1) << "nothing is asked again";
}

TEST_F(KeyedLookupTest, TheDestructorStopsWithKeysStillQueued)
{
    setGate(false);
    {
        KeyedLookup<std::string> lookup({.threadName = LOOKUP_THREAD_NAME}, &lookUp);
        for (const std::string key : {"A", "B", "C"})
        {
            (void) lookup.find(key);
        }
        setGate(true); // The lookup in progress finishes; the rest are dropped or done
    }
    EXPECT_LE(lookupsOf("C"), 1);
}

} // namespace
} // namespace Domain
