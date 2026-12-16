// Benchmarks for Domain/SharedHistory.h's SharedHistoryBuffer
//
// SharedHistoryBuffer is the append-only shared history every model keeps its series in (#1412, #2156):
// the model pushes one sample per refresh, trims the front to its window, and publishes a HistoryView
// of the live samples that the UI reads as a std::span. These benchmarks time those three paths: push
// (including the compaction that moves the live samples to a new block when one fills up), compaction
// while the UI holds the old block, and the publication view() with its read. They replace
// BM_HistoryBuffer_*, which timed a ring the app no longer runs (the ring survives as a test oracle, tests/Support/HistoryOracle.h, #4409).
//
// Every benchmark passes the buffer itself through benchmark::DoNotOptimize, not just a size: observing
// only the size lets the compiler treat the stored payload as dead (the buffer is a local whose
// elements were never read back). Laundering the whole object also stops reads from being
// constant-folded out of a buffer that was filled with compile-time-known values (#877).

#include "Domain/SharedHistory.h"

#include <benchmark/benchmark.h>

#include <cstddef>
#include <cstdint>

namespace
{

constexpr std::size_t kCapacity = 300; // 5 minutes at 1Hz

void fillHistory(Domain::SharedHistoryBuffer<double>& history, std::size_t count)
{
    for (std::size_t i = 0; i < count; ++i)
    {
        history.push(static_cast<double>(i));
    }
}

// Steady-state push() into a full history across capacities (a minute, 5 minutes and an hour at 1 Hz). Each push drops the oldest sample,
// and every capacity-th one compacts into a new block, so this is the amortised per-sample cost the models pay.
static void BM_SharedHistory_Push(benchmark::State& state)
{
    const auto capacity = static_cast<std::size_t>(state.range(0));
    Domain::SharedHistoryBuffer<double> history(capacity);
    fillHistory(history, capacity);

    double value = static_cast<double>(capacity);
    for (auto _ : state)
    {
        history.push(value);
        value += 0.1;
        benchmark::DoNotOptimize(history);
    }
    state.SetBytesProcessed(state.iterations() * static_cast<std::int64_t>(sizeof(double)));
}
BENCHMARK(BM_SharedHistory_Push)->Arg(64)->Arg(300)->Arg(3600)->Unit(benchmark::kNanosecond);

// Compaction while a published view still holds the old block: the model keeps appending, the UI keeps
// reading the previous publication, so the old block can't be reused and each compaction allocates.
// One iteration is one full block's worth of pushes (kCapacity), so exactly one compaction.
static void BM_SharedHistory_PushCompactingWithLiveView(benchmark::State& state)
{
    Domain::SharedHistoryBuffer<double> history(kCapacity);
    fillHistory(history, kCapacity);
    auto held = history.view();

    double value = static_cast<double>(kCapacity);
    for (auto _ : state)
    {
        for (std::size_t i = 0; i < kCapacity; ++i)
        {
            history.push(value);
            value += 0.1;
        }
        held = history.view(); // The previous block goes now, as when the UI takes the next publication
        benchmark::DoNotOptimize(held);
        benchmark::DoNotOptimize(history);
    }
    state.SetItemsProcessed(state.iterations() * static_cast<std::int64_t>(kCapacity));
}
BENCHMARK(BM_SharedHistory_PushCompactingWithLiveView);

// The UI path: take a publication (view(): one shared_ptr copy and two offsets, whatever the history
// length) and read its samples sequentially, as a chart does with the span each frame. The history has
// wrapped past its first block, as a live one has.
static void BM_SharedHistory_PublishAndRead(benchmark::State& state)
{
    const auto capacity = static_cast<std::size_t>(state.range(0));
    Domain::SharedHistoryBuffer<double> history(capacity);
    fillHistory(history, capacity + (capacity / 2));

    for (auto _ : state)
    {
        benchmark::DoNotOptimize(history);
        const auto view = history.view();
        double sum = 0.0;
        for (const double sample : view.span())
        {
            sum += sample;
        }
        benchmark::DoNotOptimize(sum);
    }
    state.SetBytesProcessed(state.iterations() * static_cast<std::int64_t>(capacity * sizeof(double)));
}
BENCHMARK(BM_SharedHistory_PublishAndRead)->Arg(300)->Arg(3600);

} // namespace
