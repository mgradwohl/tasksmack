/// @file test_SamplingGate.cpp
/// @brief App::SamplingGate (#800): the Services panel's sampler reads nothing while the tab is
/// hidden, and hiding it never has to stop (join) the sampler thread.

#include "App/Panels/SamplingGate.h"
#include "Domain/BackgroundSampler.h"
#include "Domain/ISamplable.h"
#include "Domain/PublicationWake.h"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <thread>

namespace App
{
namespace
{

using namespace std::chrono_literals;

class CountingSamplable : public Domain::ISamplable
{
  public:
    void sample() override
    {
        ++count;
    }

    int count = 0;
};

/// A target that is sampled but has nothing new to show.
class IdleSamplable final : public CountingSamplable
{
  public:
    [[nodiscard]] bool lastSampleMayHavePublished() const noexcept override
    {
        return false;
    }
};

/// Waits until @p gate has finished @p count passes, with a deadline long enough for a loaded runner (#4360).
[[nodiscard]] bool waitForPasses(const SamplingGate& gate, std::uint64_t count)
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{10};
    while (gate.passes() < count)
    {
        if (std::chrono::steady_clock::now() >= deadline)
        {
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds{5});
    }
    return true;
}

TEST(SamplingGateTest, ForwardsOnlyWhileOpen)
{
    const auto target = std::make_shared<CountingSamplable>();
    SamplingGate gate(target);

    EXPECT_FALSE(gate.isOpen()); // closed until the tab first shows
    gate.sample();
    EXPECT_EQ(target->count, 0);

    gate.setOpen(true);
    gate.sample();
    gate.sample();
    EXPECT_EQ(target->count, 2);

    gate.setOpen(false);
    gate.sample();
    EXPECT_EQ(target->count, 2);
}

TEST(SamplingGateTest, SaysWhetherItsLastSampleReachedTheTarget)
{
    const auto target = std::make_shared<CountingSamplable>();
    SamplingGate gate(target);

    gate.sample(); // closed: read nothing, so its sampler's pass doesn't wake the frame loop (#3285)
    EXPECT_FALSE(gate.lastSampleMayHavePublished());

    gate.setOpen(true);
    gate.sample();
    EXPECT_TRUE(gate.lastSampleMayHavePublished());

    gate.setOpen(false);
    gate.sample();
    EXPECT_FALSE(gate.lastSampleMayHavePublished());
}

TEST(SamplingGateTest, ATargetThatPublishedNothingIsReportedThrough)
{
    const auto target = std::make_shared<IdleSamplable>();
    SamplingGate gate(target);
    gate.setOpen(true);
    gate.sample();
    EXPECT_EQ(target->count, 1);
    EXPECT_FALSE(gate.lastSampleMayHavePublished());
}

TEST(SamplingGateTest, AClosedGateDoesNotWakeItsSamplersFrameLoop)
{
    static std::atomic<int> wakes{0};
    wakes = 0;
    const auto previous = Domain::PublicationWake::setHandler([] noexcept { wakes.fetch_add(1); });
    const auto target = std::make_shared<CountingSamplable>();
    const auto gate = std::make_shared<SamplingGate>(target);
    Domain::SamplerConfig config;
    config.interval = 50ms;
    Domain::BackgroundSampler sampler(config);
    sampler.addSamplable(gate);
    sampler.start();
    // Three passes, counted by the gate itself, every one through it closed (#4360: a fixed sleep let a sampler that
    // ran no pass at all pass the test).
    EXPECT_TRUE(waitForPasses(*gate, 3)) << "passes: " << gate->passes();
    sampler.stop();
    EXPECT_GE(gate->passes(), 3U);
    EXPECT_EQ(wakes.load(), 0);
    EXPECT_EQ(target->count, 0);
    static_cast<void>(Domain::PublicationWake::setHandler(previous));
}

TEST(SamplingGateTest, CountsEveryPassOpenOrClosed)
{
    const auto target = std::make_shared<CountingSamplable>();
    SamplingGate gate(target);
    EXPECT_EQ(gate.passes(), 0U);
    gate.sample(); // closed
    gate.setOpen(true);
    gate.sample(); // open
    EXPECT_EQ(gate.passes(), 2U);
    EXPECT_EQ(target->count, 1);
}

TEST(SamplingGateTest, ATargetReleasedByItsOwnerIsSkipped)
{
    auto target = std::make_shared<CountingSamplable>();
    SamplingGate gate(target);
    gate.setOpen(true);
    target.reset();
    gate.sample(); // no target left: nothing to do, and no crash
    EXPECT_TRUE(gate.isOpen());
}

} // namespace
} // namespace App
