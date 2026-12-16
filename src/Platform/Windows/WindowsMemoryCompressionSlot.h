#pragma once

// The Memory Compression process's working set, as the process sampler's snapshot last listed it (#5181), for
// the system sampler's compressed-memory figure. The process sampler takes the whole SystemProcessInformation
// snapshot every sample anyway, so it publishes that one process's entry here; the system sampler uses it while
// it is fresh and otherwise lists the process's session itself (WindowsSystemProbe::readMemoryCompression()).
// Neither waits on the other (#2731): a publish and a read are a few atomic loads and stores, and a read that
// meets a publish in progress just isn't used.

#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <string_view>

namespace Platform::Windows
{

/// The image name the kernel's process list gives the process that holds the compression store.
inline constexpr std::wstring_view MEMORY_COMPRESSION_PROCESS_NAME = L"Memory Compression";

/// One snapshot's answer: whether the process was in it (it isn't while compression is off), its working set
/// (SYSTEM_PROCESS_INFORMATION::WorkingSetSize, the field the system probe's own query reads), and when the
/// snapshot was taken, on the steady clock.
struct MemoryCompressionReading
{
    bool present = false;
    std::uint64_t workingSet = 0;
    std::chrono::steady_clock::time_point takenAt;
};

/// The slot: one writer at a time publishes, any thread reads, and neither ever blocks. A sequence lock over
/// atomic fields: a publish makes the count odd, writes, and makes it even again; a read that saw an odd count,
/// or a different count after it read, got a torn value and answers nullopt. A second writer that finds a
/// publish in progress drops its own, as the next sample publishes again.
class MemoryCompressionSlot
{
  public:
    /// Publishes @p reading, unless another publish is in progress.
    void publish(const MemoryCompressionReading& reading) noexcept
    {
        std::uint64_t sequence = m_Sequence.load(std::memory_order_relaxed);
        // Acquire on the claim: it reads the count the last writer's release store left, so that writer's field
        // stores happen before this one's. Relaxed, two writers' stores to the fields would be unordered, and a
        // reader could pair one's working set with the other's time.
        if ((sequence & 1U) != 0U ||
            !m_Sequence.compare_exchange_strong(sequence, sequence + 1, std::memory_order_acquire, std::memory_order_relaxed))
        {
            return;
        }
        std::atomic_thread_fence(std::memory_order_release); // The odd count is seen before any field changes
        m_Present.store(reading.present, std::memory_order_relaxed);
        m_WorkingSet.store(reading.workingSet, std::memory_order_relaxed);
        m_TakenAt.store(reading.takenAt.time_since_epoch().count(), std::memory_order_relaxed);
        m_Sequence.store(sequence + 2, std::memory_order_release);
    }

    /// The last reading published, or nullopt when none has been or a publish is in progress.
    [[nodiscard]] std::optional<MemoryCompressionReading> read() const noexcept
    {
        const std::uint64_t before = m_Sequence.load(std::memory_order_acquire);
        if (before == 0 || (before & 1U) != 0U)
        {
            return std::nullopt;
        }
        MemoryCompressionReading reading{
            .present = m_Present.load(std::memory_order_relaxed),
            .workingSet = m_WorkingSet.load(std::memory_order_relaxed),
            .takenAt =
                std::chrono::steady_clock::time_point(std::chrono::steady_clock::duration(m_TakenAt.load(std::memory_order_relaxed))),
        };
        std::atomic_thread_fence(std::memory_order_acquire); // The fields are read before the count is checked again
        if (m_Sequence.load(std::memory_order_relaxed) != before)
        {
            return std::nullopt;
        }
        return reading;
    }

  private:
    std::atomic<std::uint64_t> m_Sequence{0};
    std::atomic<bool> m_Present{false};
    std::atomic<std::uint64_t> m_WorkingSet{0};
    std::atomic<std::chrono::steady_clock::rep> m_TakenAt{0};
};

/// The process's one slot, which the real probes share (WindowsProcessProbe::systemFunctions() and
/// WindowsSystemProbe::systemFunctions()); a test gives its probes a slot of its own, or none.
[[nodiscard]] inline const std::shared_ptr<MemoryCompressionSlot>& sharedMemoryCompressionSlot()
{
    static const std::shared_ptr<MemoryCompressionSlot> slot = std::make_shared<MemoryCompressionSlot>();
    return slot;
}

/// Whether @p reading is young enough to stand for a sample taken at @p now: no older than
/// @p maxIntervals of the reader's own interval, @p now less @p previousRead. A snapshot timed after @p now
/// (the two samplers' clocks are read on different threads) is fresh only up to one such interval ahead:
/// further ahead, it was timed on another clock than the reader's (a test's fake one), and isn't used.
[[nodiscard]] inline bool isFreshMemoryCompressionReading(const MemoryCompressionReading& reading,
                                                          std::chrono::steady_clock::time_point now,
                                                          std::chrono::steady_clock::time_point previousRead,
                                                          int maxIntervals) noexcept
{
    const auto interval = now - previousRead;
    if (reading.takenAt >= now)
    {
        return reading.takenAt - now <= interval;
    }
    return now - reading.takenAt <= interval * maxIntervals;
}

} // namespace Platform::Windows
