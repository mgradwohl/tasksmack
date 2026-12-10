#pragma once

// Lets a panel stop a model being sampled while its tab is hidden without stopping the
// BackgroundSampler that drives it (#800). Stopping the sampler joins its thread, so hiding the tab
// in the middle of a slow sample would stall the UI thread until the sample finished; closing the
// gate returns at once, and the thread is joined only when the panel detaches, as the other panels'
// samplers are.

#include "Domain/ISamplable.h"

#include <atomic>
#include <cstdint>
#include <memory>
#include <utility>

namespace App
{

/// An ISamplable that forwards sample() to its target only while open. Thread-safe: the UI thread
/// opens and closes it while the sampler thread samples through it. A sample already running when
/// the gate closes finishes on the sampler thread.
class SamplingGate final : public Domain::ISamplable
{
  public:
    explicit SamplingGate(std::weak_ptr<Domain::ISamplable> target) : m_Target(std::move(target))
    {}

    void setOpen(bool open) noexcept
    {
        m_Open.store(open, std::memory_order_release);
    }

    [[nodiscard]] bool isOpen() const noexcept
    {
        return m_Open.load(std::memory_order_acquire);
    }

    void sample() override
    {
        m_Forwarded.store(false, std::memory_order_relaxed);
        if (!isOpen())
        {
            m_Passes.fetch_add(1, std::memory_order_release);
            return;
        }
        if (const auto target = m_Target.lock())
        {
            m_Forwarded.store(true, std::memory_order_relaxed); // a target that throws may still have published
            target->sample();
            m_Forwarded.store(target->lastSampleMayHavePublished(), std::memory_order_relaxed);
        }
        m_Passes.fetch_add(1, std::memory_order_release);
    }

    /// How many sample() calls have finished, open or closed: the sampler's passes, so a test can wait for passes rather
    /// than for time (#4360). One whose target threw isn't counted.
    [[nodiscard]] std::uint64_t passes() const noexcept
    {
        return m_Passes.load(std::memory_order_acquire);
    }

    /// Whether the last sample() reached the target (and the target says it may have published): a
    /// closed gate published nothing, so its pass doesn't wake the frame loop (#3285).
    [[nodiscard]] bool lastSampleMayHavePublished() const noexcept override
    {
        return m_Forwarded.load(std::memory_order_relaxed);
    }

  private:
    std::weak_ptr<Domain::ISamplable> m_Target;
    std::atomic<bool> m_Open{false};
    std::atomic<bool> m_Forwarded{false}; ///< Written and read on the sampler thread; atomic in case two share it.
    std::atomic<std::uint64_t> m_Passes{0};
};

} // namespace App
