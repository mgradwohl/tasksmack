// Domain model benchmarks at the limits: full history, high cardinality, and a UI reader racing a
// publishing writer (#1422).
//
// The other model benchmarks run real probes against short, startup-sized histories. These feed the
// models synthetic counters from tests/Mocks probes instead -- deterministic, and the same on every
// machine -- and hold them at a steady history length, so each iteration measures one sample at the
// size that matters:
//
//   FullHistory  -- one sample (append, trim, publish) with N samples retained, N = 300 / 3k / 18k.
//                   18k is the longest history: 1800 s (HISTORY_SECONDS_MAX) at 100 ms
//                   (REFRESH_INTERVAL_MIN_MS). Until #1412 publish() copied every series into each publication.
//   Cardinality  -- the same at a 300-sample history with many cores, interfaces or disks, and one
//                   ProcessModel refresh with many processes. CardinalityHistory: 64 cores and 10
//                   interfaces, or 16 disks, at 3k and 18k samples.
//   Concurrent   -- how long a UI-style System/Storage/GPUModel::publication() call waits when it lands on
//                   a publish in another thread. Before #868 publish() ran under the model's exclusive
//                   lock, so this was the lock hold a frame could be stuck behind; now it is a swap.
//   GPUModel     -- History_Publish and Concurrent on a mock GPU probe, at 3k- and 18k-sample histories. Being
//                   mocks, they run on a GPU-less runner too, unlike bench_GPUModel.cpp's (#1420).
//
// History is held at N samples by setting the model's window to N sample intervals: trimming then
// drops one old sample per new one. Each configuration's model is built once per process and reused
// by every repetition (cachedFixture()); a further sample leaves it at the same size.

#include "Domain/GPUModel.h"
#include "Domain/ProcessModel.h"
#include "Domain/SamplingConfig.h"
#include "Domain/SingleLineText.h"
#include "Domain/StorageModel.h"
#include "Domain/SystemModel.h"
#include "Mocks/MockDiskProbe.h"
#include "Mocks/MockGPUProbe.h"
#include "Mocks/MockProbes.h"
#include "Platform/ProcessTypes.h"
#include "Platform/StorageTypes.h"
#include "Platform/SystemTypes.h"

#include <benchmark/benchmark.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <ratio>
#include <stop_token>
#include <string>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#if defined(_WIN32)
#include <windows.h>
#endif

namespace
{

namespace Sampling = Domain::Sampling;

/// The fastest refresh interval (REFRESH_INTERVAL_MIN_MS), the spacing of every synthetic sample.
constexpr double SAMPLE_INTERVAL_SECONDS = static_cast<double>(Sampling::REFRESH_INTERVAL_MIN_MS) / 1000.0;

/// Samples a @p historySeconds window holds at a @p refreshMs cadence.
[[nodiscard]] constexpr std::int64_t samplesFor(int historySeconds, int refreshMs) noexcept
{
    return static_cast<std::int64_t>(historySeconds) * 1000 / refreshMs;
}

/// The history lengths the benchmarks hold, all from SamplingConfig.h (and so their names, e.g.
/// .../18000, follow it):
/// - the default window at the default refresh: 5 minutes at 1 s (300)
/// - the default window at the fastest refresh: 5 minutes at 100 ms (3000)
/// - the longest window at the fastest refresh: 30 minutes at 100 ms (18000), the headline figure
constexpr std::int64_t DEFAULT_HISTORY_SAMPLES = samplesFor(Sampling::HISTORY_SECONDS_DEFAULT, Sampling::REFRESH_INTERVAL_DEFAULT_MS);
constexpr std::int64_t DEFAULT_WINDOW_FAST_SAMPLES = samplesFor(Sampling::HISTORY_SECONDS_DEFAULT, Sampling::REFRESH_INTERVAL_MIN_MS);
constexpr std::int64_t FULL_HISTORY_SAMPLES = samplesFor(Sampling::HISTORY_SECONDS_MAX, Sampling::REFRESH_INTERVAL_MIN_MS);
/// Sample times start here (seconds on the models' steady_clock-epoch time base), clear of zero.
constexpr double START_SECONDS = 1000.0;

/// The window that holds @p samples samples at SAMPLE_INTERVAL_SECONDS.
[[nodiscard]] double windowSecondsFor(std::int64_t samples)
{
    return static_cast<double>(samples) * SAMPLE_INTERVAL_SECONDS;
}

/// The cache line a fixture's model starts on, and the unit it fills.
constexpr std::size_t MODEL_ALIGNMENT = 64;

/// A fixture's model, on cache lines of its own: it starts on one, and nothing else shares its last
/// (#3448). make_unique would put it wherever the heap had room, 16-byte aligned, so its members fell
/// into different cache lines from one launch to the next. The concurrent benchmarks' threads all
/// touch the model's publication lock, and the writer its histories beside it, so that placement set
/// how often they contended: one binary's extra_readers:2 runs fell into two patterns, by where the model
/// started in its line, at 14 us or 35-80 us a call. Reached like the unique_ptr it replaces.
template<typename Model> class CacheLineModel
{
  public:
    template<typename... Args> void emplace(Args&&... args)
    {
        m_Holder = std::make_unique<Holder>(std::forward<Args>(args)...);
    }
    [[nodiscard]] Model* operator->() const noexcept
    {
        return &m_Holder->model;
    }
    [[nodiscard]] Model& operator*() const noexcept
    {
        return m_Holder->model;
    }

  private:
    struct alignas(MODEL_ALIGNMENT) Holder
    {
        template<typename... Args> explicit Holder(Args&&... args) : model(std::forward<Args>(args)...)
        {}
        Model model;
    };
    std::unique_ptr<Holder> m_Holder;
};

/// One fixture per configuration for the life of the process: see the file comment.
template<typename Fixture, typename Key, typename Make> Fixture& cachedFixture(const Key& key, Make&& make)
{
    static std::map<Key, std::unique_ptr<Fixture>> fixtures;
    auto& slot = fixtures[key];
    if (!slot)
    {
        slot = std::forward<Make>(make)();
    }
    return *slot;
}

// =============================================================================
// SystemModel
// =============================================================================

/// SystemCounters for sample @p step: every counter advances, so each sample has fresh deltas, with a
/// load that varies by core and over time.
class SystemCounterFeed
{
  public:
    SystemCounterFeed(std::size_t cores, std::size_t interfaces)
    {
        std::vector<Platform::CpuCounters> perCore(cores);
        std::vector<Platform::SystemCounters::InterfaceCounters> ifaces;
        ifaces.reserve(interfaces);
        for (std::size_t i = 0; i < interfaces; ++i)
        {
            ifaces.push_back(TestMocks::makeInterfaceCounters("eth" + std::to_string(i)));
        }
        m_Counters = TestMocks::makeSystemCounters(
            TestMocks::makeCpuCounters(0, 0, 0, 0), TestMocks::makeMemoryAtUsage(50.0), 0, std::move(perCore), 0, 0, std::move(ifaces));
    }

    [[nodiscard]] const Platform::SystemCounters& at(std::uint64_t step)
    {
        const auto advance = [step](Platform::CpuCounters& cpu, std::uint64_t salt)
        {
            const std::uint64_t busy = 2 + ((step + salt) % 7);
            cpu.user += busy;
            cpu.system += 1 + ((step + salt) % 3);
            cpu.iowait += (step + salt) % 2;
            cpu.idle += 10 - busy;
        };
        advance(m_Counters.cpuTotal, 0);
        for (std::size_t core = 0; core < m_Counters.cpuPerCore.size(); ++core)
        {
            advance(m_Counters.cpuPerCore[core], core);
        }
        std::uint64_t rx = 0;
        std::uint64_t tx = 0;
        for (std::size_t i = 0; i < m_Counters.networkInterfaces.size(); ++i)
        {
            auto& iface = m_Counters.networkInterfaces[i];
            iface.rxBytes += 1000 + (((step + i) % 13) * 100);
            iface.txBytes += 500 + (((step + i) % 11) * 50);
            rx += iface.rxBytes;
            tx += iface.txBytes;
        }
        m_Counters.netRxBytes = rx;
        m_Counters.netTxBytes = tx;
        m_Counters.uptimeSeconds = step / 10;
        return m_Counters;
    }

  private:
    Platform::SystemCounters m_Counters;
};

/// A SystemModel fed from a MockSystemProbe's capabilities and synthetic counters, holding a steady
/// `samples`-long history.
struct SystemFixture
{
    CacheLineModel<Domain::SystemModel> model;
    SystemCounterFeed feed;
    std::uint64_t step = 0;

    SystemFixture(std::int64_t samples, std::size_t cores, std::size_t interfaces) : feed(cores, interfaces)
    {
        auto probe = std::make_unique<TestMocks::MockSystemProbe>();
        probe->setCapabilities(TestMocks::makeFullSystemCapabilities());
        model.emplace(std::move(probe));
        model->setMaxHistorySeconds(windowSecondsFor(samples));
        // One more than the window holds, so the history is full before the first measured sample.
        // Preloaded as one series with one publish (#1413) rather than a publish per sample, which
        // was O(N^2) to build at 18k samples and many series.
        const auto last = static_cast<std::uint64_t>(samples);
        model->updateFromCounterSeries(
            [this, last](Platform::SystemCounters& counters, double& nowSeconds)
            {
                if (step > last)
                {
                    return false;
                }
                counters = feed.at(step);
                nowSeconds = sampleSeconds(step);
                ++step;
                return true;
            });
    }

    [[nodiscard]] static double sampleSeconds(std::uint64_t at) noexcept
    {
        return START_SECONDS + (static_cast<double>(at) * SAMPLE_INTERVAL_SECONDS);
    }

    /// Append, trim and publish one sample.
    void sampleOnce()
    {
        model->updateFromCounters(feed.at(step), sampleSeconds(step));
        ++step;
    }
};

[[nodiscard]] SystemFixture& systemFixture(std::int64_t samples, std::size_t cores, std::size_t interfaces)
{
    return cachedFixture<SystemFixture>(std::tuple{samples, cores, interfaces},
                                        [&] { return std::make_unique<SystemFixture>(samples, cores, interfaces); });
}

void reportSystemShape(benchmark::State& state, const Domain::SystemModel& model)
{
    const auto publication = model.publication();
    state.counters["samples"] = benchmark::Counter(static_cast<double>(publication->timestamps.size()));
    state.counters["cores"] = benchmark::Counter(static_cast<double>(publication->perCoreHistory.size()));
    state.counters["interfaces"] = benchmark::Counter(static_cast<double>(publication->perInterfaceRxHistory.size()));
}

constexpr std::size_t DEFAULT_CORES = 8;
constexpr std::size_t DEFAULT_INTERFACES = 2;

// One SystemModel sample -- append, trim, publish() -- with range(0) samples retained (8 cores, 2
// interfaces). publish() shares every series rather than copying it (#1412), so this no longer
// grows with history length.
void BM_SystemModel_FullHistory_Publish(benchmark::State& state)
{
    SystemFixture& fixture = systemFixture(state.range(0), DEFAULT_CORES, DEFAULT_INTERFACES);
    for (auto _ : state)
    {
        fixture.sampleOnce();
    }
    reportSystemShape(state, *fixture.model);
}
BENCHMARK(BM_SystemModel_FullHistory_Publish)
    ->Arg(DEFAULT_HISTORY_SAMPLES)
    ->Arg(DEFAULT_WINDOW_FAST_SAMPLES)
    ->Arg(FULL_HISTORY_SAMPLES)
    ->Unit(benchmark::kMicrosecond);

// The UI's side at full history, uncontended: SystemModel::publication(), a shared_ptr copy under the
// shared lock. It must stay O(1) however long the history is.
void BM_SystemModel_FullHistory_Publication(benchmark::State& state)
{
    const SystemFixture& fixture = systemFixture(state.range(0), DEFAULT_CORES, DEFAULT_INTERFACES);
    for (auto _ : state)
    {
        auto publication = fixture.model->publication();
        auto version = publication->version; // a non-const lvalue for DoNotOptimize (#4350)
        benchmark::DoNotOptimize(version);
    }
    reportSystemShape(state, *fixture.model);
}
BENCHMARK(BM_SystemModel_FullHistory_Publication)->Arg(FULL_HISTORY_SAMPLES);

// One SystemModel sample at a 300-sample history with range(0) cores and range(1) interfaces: the
// per-core and per-interface series publish() shares (#1412), and the per-interface maps it rebuilds.
void BM_SystemModel_Cardinality_Publish(benchmark::State& state)
{
    constexpr std::int64_t SAMPLES = DEFAULT_HISTORY_SAMPLES;
    SystemFixture& fixture = systemFixture(SAMPLES, static_cast<std::size_t>(state.range(0)), static_cast<std::size_t>(state.range(1)));
    for (auto _ : state)
    {
        fixture.sampleOnce();
    }
    reportSystemShape(state, *fixture.model);
}
BENCHMARK(BM_SystemModel_Cardinality_Publish)
    ->ArgNames({"cores", "interfaces"})
    ->Args({8, 10})
    ->Args({64, 10})
    ->Args({256, 10})
    ->Args({8, 100})
    ->Args({8, 500})
    ->Unit(benchmark::kMicrosecond);

// One SystemModel sample at range(0) samples retained with range(1) cores and range(2) interfaces: the
// cardinality benchmark's many series at the default and longest histories. Before #1412 publish()
// copied every one of them, so 18k cost about 6x 3k; with shared history the two should match.
void BM_SystemModel_CardinalityHistory_Publish(benchmark::State& state)
{
    SystemFixture& fixture =
        systemFixture(state.range(0), static_cast<std::size_t>(state.range(1)), static_cast<std::size_t>(state.range(2)));
    for (auto _ : state)
    {
        fixture.sampleOnce();
    }
    reportSystemShape(state, *fixture.model);
}
BENCHMARK(BM_SystemModel_CardinalityHistory_Publish)
    ->ArgNames({"samples", "cores", "interfaces"})
    ->Args({DEFAULT_WINDOW_FAST_SAMPLES, 64, 10})
    ->Args({FULL_HISTORY_SAMPLES, 64, 10})
    ->Unit(benchmark::kMicrosecond);

// The UI's read side at full history: take the publication and walk every published series once --
// the timestamps, all twelve aggregate series, every per-core series and both per-interface maps --
// as the charts' reductions do. Shared history (#1412) must not make this slower than reading a
// plain vector. Counter: `series`, how many series one iteration walks.
void BM_SystemModel_FullHistory_ReadSeries(benchmark::State& state)
{
    const SystemFixture& fixture = systemFixture(state.range(0), DEFAULT_CORES, DEFAULT_INTERFACES);
    std::size_t seriesWalked = 0;
    for (auto _ : state)
    {
        const auto publication = fixture.model->publication();
        double sum = 0.0;
        std::size_t series = 1; // the timestamps
        for (const double t : publication->timestamps)
        {
            sum += t;
        }
        const auto add = [&sum, &series](const auto& values)
        {
            for (const float value : values)
            {
                sum += static_cast<double>(value);
            }
            ++series;
        };
        add(publication->cpuHistory);
        add(publication->cpuUserHistory);
        add(publication->cpuSystemHistory);
        add(publication->cpuIowaitHistory);
        add(publication->cpuIdleHistory);
        add(publication->memoryHistory);
        add(publication->memoryCachedHistory);
        add(publication->swapHistory);
        add(publication->batteryChargeHistory);
        add(publication->netRxHistory);
        add(publication->netTxHistory);
        for (const auto& core : publication->perCoreHistory)
        {
            add(core);
        }
        for (const auto& [name, rx] : publication->perInterfaceRxHistory)
        {
            add(rx);
        }
        for (const auto& [name, tx] : publication->perInterfaceTxHistory)
        {
            add(tx);
        }
        benchmark::DoNotOptimize(sum);
        seriesWalked = series;
    }
    reportSystemShape(state, *fixture.model);
    state.counters["series"] = benchmark::Counter(static_cast<double>(seriesWalked));
}
BENCHMARK(BM_SystemModel_FullHistory_ReadSeries)->Arg(FULL_HISTORY_SAMPLES)->Unit(benchmark::kMicrosecond);

/// How long the concurrent benchmark's reader lets the writer run before it asks for the publication:
/// ample for the writer to see its cue and take the model's lock, short against any publish.
constexpr auto CONCURRENT_HEAD_START = std::chrono::microseconds(5);
/// A publication() call faster than this did not wait on the writer (uncontended it is ~20 ns).
constexpr auto CONCURRENT_WAITED = std::chrono::microseconds(1);
/// Fixed iteration count for the concurrent benchmark. Manual time counts only the reader's wait, so
/// once that wait is near zero (#868) the default min-time rule would run millions of iterations, each
/// still paying a full writer sample, and overrun the Heavy Checks timeout.
constexpr benchmark::IterationCount CONCURRENT_ITERATIONS = 2000;
/// The handoffs each iteration of the concurrent benchmark times, reporting their median wait (#3448).
/// Odd, so the median is one of them.
///
/// One handoff per iteration made the reported time the mean wait, and the waits have a long tail: on
/// Windows a reader that loses the publication lock to the extra readers sleeps in the kernel, and its
/// wake-up took 100 us at the 90th percentile and up to 1.3 ms at the 99th, against 2-3 us at the
/// median. Those few waits set the mean, so it moved 2x between repetitions (a CV of 13-51%) and between
/// runs. The median of 11 is in that tail only when six of the 11 are, which a 10% tail almost never
/// gives; a lock held through a publish again (#868) still moves every handoff's wait, and so the median.
/// The mean wait is still reported, as mean_wait_us.
constexpr std::size_t CONCURRENT_HANDOFFS = 11;

/// Busy-waits until @p deadline: a sleep would hand the core away for far longer than the wait.
void spinUntil(std::chrono::steady_clock::time_point deadline)
{
    while (std::chrono::steady_clock::now() < deadline)
    {
    }
}

/// Pins the calling thread to one logical CPU of its own while it lives, and puts its affinity back
/// after (#3448). Only on Windows, and only when the process is already confined to a set of CPUs
/// (tools/bench.ps1's -Core performance), with at least @p threads of them: the concurrent benchmark's
/// threads then each get the CPU numbered @p index in that set, counted from its highest. Otherwise it
/// does nothing.
///
/// Left to the scheduler, the four threads of an extra_readers:2 run (the measuring reader, the writer
/// and two readers, all spinning) moved between bench.ps1's five performance cores as they blocked and
/// woke on the publication lock. Each on a CPU of its own, the spread of their repetitions within a run
/// fell from a CV of 20-51% to 6-17%.
class ConcurrentThreadPin
{
  public:
    ConcurrentThreadPin(std::size_t index, std::size_t threads) noexcept
    {
#if defined(_WIN32)
        DWORD_PTR processMask = 0;
        DWORD_PTR systemMask = 0;
        if (GetProcessAffinityMask(GetCurrentProcess(), &processMask, &systemMask) == 0 || processMask == systemMask ||
            std::cmp_less(std::popcount(processMask), threads) || index >= threads)
        {
            return;
        }
        DWORD_PTR mask = processMask;
        for (std::size_t skipped = 0; skipped < index && mask != 0; ++skipped)
        {
            mask &= ~std::bit_floor(mask); // Drop the highest CPU left
        }
        if (mask != 0)
        {
            m_Previous = SetThreadAffinityMask(GetCurrentThread(), std::bit_floor(mask));
        }
#else
        static_cast<void>(index);
        static_cast<void>(threads);
#endif
    }
    ~ConcurrentThreadPin()
    {
#if defined(_WIN32)
        if (m_Previous != 0)
        {
            static_cast<void>(SetThreadAffinityMask(GetCurrentThread(), m_Previous));
        }
#endif
    }
    ConcurrentThreadPin(const ConcurrentThreadPin&) = delete;
    ConcurrentThreadPin& operator=(const ConcurrentThreadPin&) = delete;
    ConcurrentThreadPin(ConcurrentThreadPin&&) = delete;
    ConcurrentThreadPin& operator=(ConcurrentThreadPin&&) = delete;

  private:
#if defined(_WIN32)
    DWORD_PTR m_Previous = 0; // The thread's affinity before, or 0 when it was not pinned
#endif
};

// How long a UI-style reader waits in a model's publication() while the sampler publishes: the
// baseline #868's critical-section work should shrink. `fixture` has the model in `model` and takes
// one sample with sampleOnce().
//
// Each handoff is one publish met head-on: the reader cues a writer thread to take one sample
// (append, trim and publish(), which copied every series under the model's exclusive lock before
// #868), waits CONCURRENT_HEAD_START for it to take the lock, then calls publication() -- which, on
// the old locking, blocks until the publish is done. The handoff's wait is that call alone (manual
// timing): the lock's hold time less the head start, plus the blocked reader's wake-up -- what a frame
// that lands on a publish stalls for. Each iteration makes CONCURRENT_HANDOFFS handoffs and reports
// their median wait (#3448). Handing over this way, rather than running the writer free,
// keeps the measurement about one hold: a writer publishing back to back re-takes the lock before a
// woken reader runs, and the reader then waits on the scheduler for many holds.
//
// range(1) more reader threads call publication() throughout, as other panels would. On a
// reader-preferring rwlock (glibc's default) they can delay the writer's lock past the head start, so
// the measured reader slips in first: that shows as a lower time, `missed_pct`, and a higher
// `writer_sample_us`. Counters:
//   writer_sample_us -- the writer's mean time per sample (append, trim, publish), including taking
//                       the lock; compare the model's uncontended *_Publish benchmark, the same work
//   missed_pct       -- handoffs whose publication() didn't wait (the writer hadn't the lock yet)
//   mean_wait_us     -- the mean wait of every handoff, long tail and all: what one handoff per
//                       iteration reported before #3448
// Each thread runs on a CPU of its own when bench.ps1 has pinned the run (ConcurrentThreadPin), and the
// model sits on cache lines of its own (CacheLineModel).
template<typename Fixture> void measureConcurrentPublicationWait(benchmark::State& state, Fixture& fixture)
{
    auto& model = *fixture.model;

    enum class Phase : std::uint8_t
    {
        Idle,
        Cued,
        Done,
    };
    std::atomic<Phase> phase{Phase::Idle};
    std::atomic<std::int64_t> sampleNanos{0};
    std::int64_t samples = 0;
    std::int64_t missed = 0;
    std::chrono::steady_clock::duration totalWait{};
    // The measuring reader (this thread), the writer and each extra reader get a CPU of their own.
    const std::size_t threads = 2 + static_cast<std::size_t>(state.range(1));
    const ConcurrentThreadPin readerPin(0, threads);
    {
        std::jthread writer(
            [&fixture, &phase, &sampleNanos, threads](const std::stop_token& stop)
            {
                const ConcurrentThreadPin writerPin(1, threads);
                while (!stop.stop_requested())
                {
                    if (phase.load(std::memory_order_acquire) != Phase::Cued)
                    {
                        continue; // Spin: a sleeping writer would answer its cue late
                    }
                    const auto start = std::chrono::steady_clock::now();
                    fixture.sampleOnce();
                    const auto took = std::chrono::steady_clock::now() - start;
                    sampleNanos.fetch_add(std::chrono::duration_cast<std::chrono::nanoseconds>(took).count(), std::memory_order_relaxed);
                    phase.store(Phase::Done, std::memory_order_release);
                }
            });
        std::vector<std::jthread> extraReaders;
        extraReaders.reserve(static_cast<std::size_t>(state.range(1)));
        for (std::int64_t i = 0; i < state.range(1); ++i)
        {
            extraReaders.emplace_back(
                [&model, threads, pin = 2 + static_cast<std::size_t>(i)](const std::stop_token& stop)
                {
                    const ConcurrentThreadPin extraReaderPin(pin, threads);
                    while (!stop.stop_requested())
                    {
                        const auto publication = model.publication();
                        auto version = publication->version; // a non-const lvalue for DoNotOptimize (#4350)
                        benchmark::DoNotOptimize(version);
                    }
                });
        }

        std::array<std::chrono::steady_clock::duration, CONCURRENT_HANDOFFS> waits{};
        for (auto _ : state)
        {
            for (auto& waited : waits)
            {
                phase.store(Phase::Cued, std::memory_order_release);
                spinUntil(std::chrono::steady_clock::now() + CONCURRENT_HEAD_START);
                const auto start = std::chrono::steady_clock::now();
                const auto publication = model.publication();
                waited = std::chrono::steady_clock::now() - start;
                auto version = publication->version; // a non-const lvalue for DoNotOptimize (#4350)
                benchmark::DoNotOptimize(version);
                missed += (waited < CONCURRENT_WAITED) ? 1 : 0;
                totalWait += waited;
                ++samples;
                while (phase.load(std::memory_order_acquire) != Phase::Done)
                {
                }
                phase.store(Phase::Idle, std::memory_order_relaxed);
            }
            // The iteration's time is its handoffs' median wait (#3448).
            const auto middle = waits.begin() + (CONCURRENT_HANDOFFS / 2);
            std::ranges::nth_element(waits, middle);
            state.SetIterationTime(std::chrono::duration<double>(*middle).count());
        }

        writer.request_stop();
        for (auto& reader : extraReaders)
        {
            reader.request_stop();
        }
        // Join before the counters below read what the threads wrote.
        writer.join();
        extraReaders.clear();
    }
    state.counters["writer_sample_us"] =
        benchmark::Counter((samples == 0) ? 0.0 : (static_cast<double>(sampleNanos.load()) / static_cast<double>(samples)) / 1e3);
    state.counters["missed_pct"] =
        benchmark::Counter((samples == 0) ? 0.0 : (100.0 * static_cast<double>(missed)) / static_cast<double>(samples));
    state.counters["mean_wait_us"] = benchmark::Counter(
        (samples == 0) ? 0.0 : std::chrono::duration<double, std::micro>(totalWait).count() / static_cast<double>(samples));
}

// measureConcurrentPublicationWait() on SystemModel at a range(0)-sample history (8 cores, 2
// interfaces), with range(1) extra readers. Compare BM_SystemModel_FullHistory_Publish.
void BM_SystemModel_Concurrent_PublicationWait(benchmark::State& state)
{
    SystemFixture& fixture = systemFixture(state.range(0), DEFAULT_CORES, DEFAULT_INTERFACES);
    measureConcurrentPublicationWait(state, fixture);
    reportSystemShape(state, *fixture.model);
}
BENCHMARK(BM_SystemModel_Concurrent_PublicationWait)
    ->ArgNames({"samples", "extra_readers"})
    ->Args({DEFAULT_WINDOW_FAST_SAMPLES, 0})
    ->Args({FULL_HISTORY_SAMPLES, 0})
    ->Args({FULL_HISTORY_SAMPLES, 2})
    ->Iterations(CONCURRENT_ITERATIONS)
    ->UseManualTime()
    ->Unit(benchmark::kMicrosecond);

// =============================================================================
// StorageModel
// =============================================================================

/// A StorageModel on a MockDiskProbe whose counters advance every sample, holding a steady
/// `samples`-long history of `disks` disks.
struct StorageFixture
{
    Mocks::MockDiskProbe* probe = nullptr; // Owned by model
    CacheLineModel<Domain::StorageModel> model;
    Platform::SystemDiskCounters counters;
    std::uint64_t step = 0;

    StorageFixture(std::int64_t samples, std::size_t disks)
    {
        auto ownedProbe = std::make_unique<Mocks::MockDiskProbe>();
        probe = ownedProbe.get();
        model.emplace(std::move(ownedProbe));
        model->setMaxHistorySeconds(windowSecondsFor(samples));
        counters.disks.resize(disks);
        for (std::size_t i = 0; i < disks; ++i)
        {
            counters.disks[i].deviceName = "nvme" + std::to_string(i) + "n1";
        }
        // One more than the window holds, so the history is full before the first measured sample.
        // Preloaded as one series with one publish (#1413) rather than a publish per sample, which
        // was O(N^2) to build at 18k samples.
        const auto last = static_cast<std::uint64_t>(samples);
        model->sampleSeries(
            [this, last](Platform::SystemDiskCounters& next, std::chrono::steady_clock::time_point& now)
            {
                if (step > last)
                {
                    return false;
                }
                advance();
                next = counters;
                now = sampleTime(step);
                ++step;
                return true;
            });
    }

    [[nodiscard]] static std::chrono::steady_clock::time_point sampleTime(std::uint64_t at)
    {
        return std::chrono::steady_clock::time_point(std::chrono::duration_cast<std::chrono::steady_clock::duration>(
            std::chrono::duration<double>(START_SECONDS + (static_cast<double>(at) * SAMPLE_INTERVAL_SECONDS))));
    }

    /// Advance every disk's counters by one sample's I/O.
    void advance()
    {
        for (std::size_t i = 0; i < counters.disks.size(); ++i)
        {
            auto& disk = counters.disks[i];
            disk.readsCompleted += 10 + ((step + i) % 5);
            disk.readSectors += 800 + (((step + i) % 7) * 64);
            disk.writesCompleted += 4 + ((step + i) % 3);
            disk.writeSectors += 300 + (((step + i) % 5) * 32);
            disk.readTimeMs += 2;
            disk.writeTimeMs += 1;
            disk.ioTimeMs += 3;
        }
    }

    /// Append, trim and publish one sample.
    void sampleOnce()
    {
        advance();
        probe->setNextCounters(counters);
        model->sampleAt(sampleTime(step));
        ++step;
    }
};

[[nodiscard]] StorageFixture& storageFixture(std::int64_t samples, std::size_t disks)
{
    return cachedFixture<StorageFixture>(std::pair{samples, disks}, [&] { return std::make_unique<StorageFixture>(samples, disks); });
}

void reportStorageShape(benchmark::State& state, const Domain::StorageModel& model)
{
    const auto publication = model.publication();
    state.counters["samples"] = benchmark::Counter(static_cast<double>(publication->timestamps.size()));
    state.counters["disks"] = benchmark::Counter(static_cast<double>(publication->perDiskHistory.size()));
}

constexpr std::size_t DEFAULT_DISKS = 4;

// One StorageModel sample -- per-disk rates, history append, trim, publish -- with range(0) samples
// retained (4 disks). Before #1412 publish() copied the timestamps, both totals and every per-disk
// series into each publication, so this grew with history length; with shared history it should not.
void BM_StorageModel_FullHistory_Publish(benchmark::State& state)
{
    StorageFixture& fixture = storageFixture(state.range(0), DEFAULT_DISKS);
    for (auto _ : state)
    {
        fixture.sampleOnce();
    }
    reportStorageShape(state, *fixture.model);
}
BENCHMARK(BM_StorageModel_FullHistory_Publish)
    ->Arg(DEFAULT_HISTORY_SAMPLES)
    ->Arg(DEFAULT_WINDOW_FAST_SAMPLES)
    ->Arg(FULL_HISTORY_SAMPLES)
    ->Unit(benchmark::kMicrosecond);

// The UI's side at full history, uncontended: StorageModel::publication(). It must stay O(1) however
// long the history is.
void BM_StorageModel_FullHistory_Publication(benchmark::State& state)
{
    const StorageFixture& fixture = storageFixture(state.range(0), DEFAULT_DISKS);
    for (auto _ : state)
    {
        auto publication = fixture.model->publication();
        auto version = publication->version; // a non-const lvalue for DoNotOptimize (#4350)
        benchmark::DoNotOptimize(version);
    }
    reportStorageShape(state, *fixture.model);
}
BENCHMARK(BM_StorageModel_FullHistory_Publication)->Arg(FULL_HISTORY_SAMPLES);

// The UI's read side at full history: take the publication and walk every published series once --
// the timestamps, both totals and each disk's read and write series -- as the charts' reductions do.
// Shared history (#1412) must not make this slower than reading a plain vector. Counter: `series`,
// how many series one iteration walks.
void BM_StorageModel_FullHistory_ReadSeries(benchmark::State& state)
{
    const StorageFixture& fixture = storageFixture(state.range(0), DEFAULT_DISKS);
    std::size_t seriesWalked = 0;
    for (auto _ : state)
    {
        const auto publication = fixture.model->publication();
        double sum = 0.0;
        std::size_t series = 0;
        const auto add = [&sum, &series](const auto& values)
        {
            for (const double value : values)
            {
                sum += value;
            }
            ++series;
        };
        add(publication->timestamps);
        add(publication->totalReadHistory);
        add(publication->totalWriteHistory);
        for (const auto& disk : publication->perDiskHistory)
        {
            add(disk.readBytesPerSec);
            add(disk.writeBytesPerSec);
        }
        benchmark::DoNotOptimize(sum);
        seriesWalked = series;
    }
    reportStorageShape(state, *fixture.model);
    state.counters["series"] = benchmark::Counter(static_cast<double>(seriesWalked));
}
BENCHMARK(BM_StorageModel_FullHistory_ReadSeries)->Arg(FULL_HISTORY_SAMPLES)->Unit(benchmark::kMicrosecond);

// One StorageModel sample at a 300-sample history of range(0) disks.
void BM_StorageModel_Cardinality_Publish(benchmark::State& state)
{
    constexpr std::int64_t SAMPLES = DEFAULT_HISTORY_SAMPLES;
    StorageFixture& fixture = storageFixture(SAMPLES, static_cast<std::size_t>(state.range(0)));
    for (auto _ : state)
    {
        fixture.sampleOnce();
    }
    reportStorageShape(state, *fixture.model);
}
BENCHMARK(BM_StorageModel_Cardinality_Publish)->ArgName("disks")->Arg(16)->Arg(64)->Unit(benchmark::kMicrosecond);

// One StorageModel sample at range(0) samples retained with range(1) disks: the cardinality
// benchmark's many series at the default-window-fast and longest histories. Before #1412 publish()
// copied every one of them, so 18k cost about 6x 3k; with shared history the two should match.
void BM_StorageModel_CardinalityHistory_Publish(benchmark::State& state)
{
    StorageFixture& fixture = storageFixture(state.range(0), static_cast<std::size_t>(state.range(1)));
    for (auto _ : state)
    {
        fixture.sampleOnce();
    }
    reportStorageShape(state, *fixture.model);
}
BENCHMARK(BM_StorageModel_CardinalityHistory_Publish)
    ->ArgNames({"samples", "disks"})
    ->Args({DEFAULT_WINDOW_FAST_SAMPLES, 16})
    ->Args({FULL_HISTORY_SAMPLES, 16})
    ->Unit(benchmark::kMicrosecond);

// measureConcurrentPublicationWait() on StorageModel at a range(0)-sample history of 4 disks, with
// range(1) extra readers. Compare BM_StorageModel_FullHistory_Publish.
void BM_StorageModel_Concurrent_PublicationWait(benchmark::State& state)
{
    StorageFixture& fixture = storageFixture(state.range(0), DEFAULT_DISKS);
    measureConcurrentPublicationWait(state, fixture);
    reportStorageShape(state, *fixture.model);
}
BENCHMARK(BM_StorageModel_Concurrent_PublicationWait)
    ->ArgNames({"samples", "extra_readers"})
    ->Args({FULL_HISTORY_SAMPLES, 0})
    ->Args({FULL_HISTORY_SAMPLES, 2})
    ->Iterations(CONCURRENT_ITERATIONS)
    ->UseManualTime()
    ->Unit(benchmark::kMicrosecond);

// =============================================================================
// GPUModel
// =============================================================================

/// A GPUModel on a MockGPUProbe of `gpus` GPUs whose utilization varies every sample, holding a steady
/// `samples`-long history. A mock, so it runs (and measures the same thing) on a GPU-less runner too.
struct GPUFixture
{
    TestMocks::MockGPUProbe* probe = nullptr; // Owned by model
    CacheLineModel<Domain::GPUModel> model;
    std::vector<std::string> gpuIds;
    std::uint64_t step = 0;

    GPUFixture(std::int64_t samples, std::size_t gpus)
    {
        auto ownedProbe = std::make_unique<TestMocks::MockGPUProbe>();
        for (std::size_t i = 0; i < gpus; ++i)
        {
            gpuIds.push_back("GPU" + std::to_string(i));
            ownedProbe->withGPU(gpuIds.back(), "Synthetic GPU " + std::to_string(i));
        }
        probe = ownedProbe.get();
        model.emplace(std::move(ownedProbe));
        model->setMaxHistorySeconds(windowSecondsFor(samples));
        for (std::int64_t i = 0; i <= samples; ++i)
        {
            sampleOnce();
        }
    }

    /// Append, trim and publish one sample.
    void sampleOnce()
    {
        for (std::size_t i = 0; i < gpuIds.size(); ++i)
        {
            probe->withUtilization(gpuIds[i], static_cast<double>((step + (i * 17)) % 100));
        }
        const auto now = std::chrono::steady_clock::time_point(std::chrono::duration_cast<std::chrono::steady_clock::duration>(
            std::chrono::duration<double>(START_SECONDS + (static_cast<double>(step) * SAMPLE_INTERVAL_SECONDS))));
        model->refreshAt(now);
        ++step;
    }
};

/// GPUs in the GPU fixtures: a discrete card and an integrated one, a common pairing.
constexpr std::size_t DEFAULT_GPUS = 2;

[[nodiscard]] GPUFixture& gpuFixture(std::int64_t samples, std::size_t gpus)
{
    return cachedFixture<GPUFixture>(std::pair{samples, gpus}, [&] { return std::make_unique<GPUFixture>(samples, gpus); });
}

void reportGpuShape(benchmark::State& state, const Domain::GPUModel& model)
{
    const auto publication = model.publication();
    const auto first = publication->histories.begin();
    state.counters["samples"] =
        benchmark::Counter((first == publication->histories.end()) ? 0.0 : static_cast<double>(first->second.timestamps.size()));
    state.counters["gpus"] = benchmark::Counter(static_cast<double>(publication->histories.size()));
}

// One GPUModel sample -- snapshots, history append, trim, publish -- at a range(0)-sample history of 2
// GPUs. publish() takes a view of each GPU's 11 series, so its cost does not depend on the history's
// length (#1412): compare the 5-minute window at 100 ms (3000) with the 30-minute one (18000).
// GPUModel has no batch path, so the fixture builds its window one refresh at a time.
void BM_GPUModel_History_Publish(benchmark::State& state)
{
    GPUFixture& fixture = gpuFixture(state.range(0), DEFAULT_GPUS);
    for (auto _ : state)
    {
        fixture.sampleOnce();
    }
    reportGpuShape(state, *fixture.model);
}
BENCHMARK(BM_GPUModel_History_Publish)->Arg(DEFAULT_WINDOW_FAST_SAMPLES)->Arg(FULL_HISTORY_SAMPLES)->Unit(benchmark::kMicrosecond);

// measureConcurrentPublicationWait() on GPUModel at a range(0)-sample history of 2 GPUs, with
// range(1) extra readers (#868). Compare BM_GPUModel_History_Publish.
void BM_GPUModel_Concurrent_PublicationWait(benchmark::State& state)
{
    GPUFixture& fixture = gpuFixture(state.range(0), DEFAULT_GPUS);
    measureConcurrentPublicationWait(state, fixture);
    reportGpuShape(state, *fixture.model);
}
BENCHMARK(BM_GPUModel_Concurrent_PublicationWait)
    ->ArgNames({"samples", "extra_readers"})
    ->Args({DEFAULT_WINDOW_FAST_SAMPLES, 0})
    ->Args({DEFAULT_WINDOW_FAST_SAMPLES, 2})
    ->Args({FULL_HISTORY_SAMPLES, 0})
    ->Iterations(CONCURRENT_ITERATIONS)
    ->UseManualTime()
    ->Unit(benchmark::kMicrosecond);

// =============================================================================
// ProcessModel
// =============================================================================

/// A ProcessModel on a MockProcessProbe fed `processes` synthetic processes, with an injected clock
/// advanced one sample interval per refresh.
struct ProcessFixture
{
    std::unique_ptr<Domain::ProcessModel> model;
    std::vector<Platform::ProcessCounters> counters;
    std::shared_ptr<Domain::ProcessModel::Clock::time_point> now =
        std::make_shared<Domain::ProcessModel::Clock::time_point>(std::chrono::seconds(static_cast<int>(START_SECONDS)));
    std::uint64_t totalCpuTime = 0;
    std::uint64_t step = 0;

    /// With @p withCommands, each process gets a heap-sized name and a browser-style command line, as
    /// a real process table has (#1624); every 100th command carries a newline for toSingleLine() to
    /// collapse. Without it, names are short and commands empty.
    explicit ProcessFixture(std::size_t processes, bool withCommands = false)
    {
        model = std::make_unique<Domain::ProcessModel>(std::make_unique<TestMocks::MockProcessProbe>(), [clock = now] { return *clock; });
        counters.reserve(processes);
        for (std::size_t i = 0; i < processes; ++i)
        {
            const auto pid = static_cast<std::int32_t>(100 + i);
            const std::string name = withCommands ? "firefox-contentproc-" + std::to_string(i) : "proc" + std::to_string(i);
            auto process = TestMocks::makeProcessCounters(pid, name, 'S', 0, 0, 1000 + i, (4ULL + (i % 64)) << 20U);
            if (withCommands)
            {
                process.command = "/usr/lib/firefox/firefox -contentproc -childID " + std::to_string(i) +
                                  " -isForBrowser -prefsLen 31337 -prefMapSize 244787 -jsInitLen 277276"
                                  " -parentBuildID 20260901000000 -appDir /usr/lib/firefox/browser 4242 true tab";
                if (i % 100 == 0)
                {
                    process.command += "\n--injected-line";
                }
            }
            counters.push_back(std::move(process));
        }
        sampleOnce(); // Seeds the previous counters, so later samples compute deltas
    }

    void sampleOnce()
    {
        for (std::size_t i = 0; i < counters.size(); ++i)
        {
            auto& process = counters[i];
            process.userTime += (step + i) % 3;
            process.systemTime += (step + i) % 2;
        }
        totalCpuTime += 1000;
        *now += std::chrono::milliseconds(100);
        model->updateFromCounters(counters, totalCpuTime);
        ++step;
    }
};

// One ProcessModel refresh -- per-process deltas and the published snapshot vector -- with range(0)
// processes.
void BM_ProcessModel_Cardinality_Publish(benchmark::State& state)
{
    auto& fixture = cachedFixture<ProcessFixture>(
        state.range(0), [&] { return std::make_unique<ProcessFixture>(static_cast<std::size_t>(state.range(0))); });
    for (auto _ : state)
    {
        fixture.sampleOnce();
    }
    state.counters["processes"] = benchmark::Counter(static_cast<double>(fixture.model->snapshots().size()));
}
BENCHMARK(BM_ProcessModel_Cardinality_Publish)->ArgName("processes")->Arg(500)->Arg(2'000)->Arg(10'000)->Unit(benchmark::kMicrosecond);

// One ProcessModel refresh with range(0) processes that have realistic names and command lines
// (#1624): the snapshot build sanitizes both for every process on every refresh, so this is the
// figure that moves with Domain::toSingleLine and the per-process reuse of its result.
void BM_ProcessModel_Snapshot_NamesAndCommands(benchmark::State& state)
{
    auto& fixture = cachedFixture<ProcessFixture>(
        std::pair{state.range(0), true}, [&] { return std::make_unique<ProcessFixture>(static_cast<std::size_t>(state.range(0)), true); });
    for (auto _ : state)
    {
        fixture.sampleOnce();
    }
    state.counters["processes"] = benchmark::Counter(static_cast<double>(fixture.model->snapshots().size()));
}
BENCHMARK(BM_ProcessModel_Snapshot_NamesAndCommands)->ArgName("processes")->Arg(1'000)->Arg(5'000)->Unit(benchmark::kMicrosecond);

// Domain::toSingleLine over a batch of command lines as a process table holds them (#1624): short and long, plain, and a
// few with a newline, a tab or another control character. One call on one 200-byte string was ~27 ns, small enough that a
// layout shift in the binary moved it by half with no code change (#4798); a varied batch per iteration measures the work
// itself. Times are per batch; items/s is per command line.
void BM_ToSingleLine_Batch(benchmark::State& state)
{
    const std::vector<std::string> commands = {
        "bash",
        "/usr/bin/python3 -m http.server 8000",
        "/usr/lib/firefox/firefox -contentproc -childID 42 -isForBrowser -prefsLen 31337 -prefMapSize 244787 -jsInitLen 277276"
        " -parentBuildID 20260901000000 -appDir /usr/lib/firefox/browser",
        "/usr/lib/systemd/systemd-journald",
        "sh -c echo first\necho second",
        "/opt/app/bin/server --config /etc/app/server.toml --log-level debug --threads 16 --listen 0.0.0.0:8443",
        "make\t-j8",
        "/usr/libexec/gnome-terminal-server",
        "node /home/user/projects/web/node_modules/.bin/vite --host 127.0.0.1 --port 5173 --strictPort --clearScreen false",
        "printf \x1b[1mbold\x1b[0m",
        "/usr/bin/pipewire",
        "java -Xmx4g -XX:+UseG1GC -Dfile.encoding=UTF-8 -jar /srv/app/service.jar --spring.profiles.active=production",
        "kworker/u16:3-events_unbound",
        "vim notes.md",
        "/usr/sbin/sshd -D -o AuthorizedKeysCommand=/usr/bin/sss_ssh_authorizedkeys",
        "tail -f /var/log/syslog\r",
    };
    for (auto _ : state)
    {
        for (const std::string& command : commands)
        {
            auto single = Domain::toSingleLine(command);
            benchmark::DoNotOptimize(single.data());
        }
    }
    state.SetItemsProcessed(state.iterations() * static_cast<std::int64_t>(commands.size()));
}
BENCHMARK(BM_ToSingleLine_Batch);

} // namespace
