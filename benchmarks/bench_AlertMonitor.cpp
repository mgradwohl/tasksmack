// What the per-process CPU alert adds to each process sample (#5320), on the sampler's thread and under the lock the
// samplers and the settings share: 1,000 processes, of which the argument's count has an alert on already. Nothing
// starts, ends or reaches a new peak, which is what nearly every sample is.

#include "Domain/AlertMonitor.h"
#include "Domain/ProcessSnapshot.h"

#include <benchmark/benchmark.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

namespace
{

constexpr std::size_t PROCESS_COUNT = 1000;

void BM_AlertMonitor_ObserveProcesses_Steady(benchmark::State& state)
{
    std::vector<Domain::ProcessSnapshot> processes(PROCESS_COUNT);
    for (std::size_t i = 0; i < processes.size(); ++i)
    {
        Domain::ProcessSnapshot& process = processes[i];
        process.pid = static_cast<std::int32_t>(i + 1);
        process.startTimeTicks = i + 1;
        process.name = "example-background-task"; // too long for a std::string's own buffer
        process.cpuPercent = std::cmp_less(i, state.range(0)) ? 1.1 : 0.0;
        process.cpuPercentMeasured = true;
    }

    Domain::AlertSettings settings;
    settings[Domain::AlertKind::ProcessCpu] = {.enabled = true, .threshold = 1, .holdSeconds = 1};
    Domain::AlertMonitor monitor;
    monitor.setSettings(settings);
    std::chrono::steady_clock::time_point now{};
    for (int sample = 0; sample < 3; ++sample) // the alerts start on the second
    {
        now += std::chrono::seconds(1);
        benchmark::DoNotOptimize(monitor.observeProcesses(now, processes));
    }

    for (auto _ : state)
    {
        now += std::chrono::seconds(1);
        benchmark::DoNotOptimize(monitor.observeProcesses(now, processes));
    }
}
BENCHMARK(BM_AlertMonitor_ObserveProcesses_Steady)->Arg(0)->Arg(10)->Arg(50);

} // namespace
