// Windows-specific benchmark for the thermal zone reader (#5182): what one sensor sample's zone read costs.
//
// Open_Each_Sample is the old read: a PDH query opened, the counter added, collected and closed every sample, here a
// new ZoneReader each sample, since #5222 removed the old one-shot read (#5341). Held_Query is the reader the probe has now
// (ZoneReader over systemQueryFunctions()): the query open from sample to sample, one collect each. Live PDH
// calls, so environment-dependent (a machine with no zones answers "no data" either way, and the held reader
// then waits the rescan interval between collects, which is the point of it): keep them out of any threshold.

#if defined(_WIN32)

#include "Platform/Windows/WindowsThermalZones.h"

#include <benchmark/benchmark.h>

#include <cstdint>
#include <vector>

namespace
{

namespace Zones = Platform::WindowsThermalZones;

void bmOpenEachSample(benchmark::State& state)
{
    // The function table is built once, before the loop, as the old read's was; each sample's reader takes a copy of
    // it (captureless lambdas, so no allocation), which leaves the PDH work as what the case times
    const Zones::QueryFunctions fns = Zones::systemQueryFunctions();
    std::vector<Zones::ZoneSample> zones;
    for (auto _ : state)
    {
        zones.clear();
        // A reader that lives one sample: opens the query, adds the counter, collects once, and closes it
        Zones::ZoneReader reader(fns);
        std::uint32_t status = reader.read(zones);
        benchmark::DoNotOptimize(status);
        benchmark::DoNotOptimize(zones);
    }
}
BENCHMARK(bmOpenEachSample)->Name("BM_WindowsThermalZones_Read/Open_Each_Sample")->Unit(benchmark::kMicrosecond);

void bmHeldQuery(benchmark::State& state)
{
    Zones::ZoneReader reader(Zones::systemQueryFunctions());
    std::vector<Zones::ZoneSample> zones;
    static_cast<void>(reader.read(zones)); // opens the query and adds the counter, as the first sample does
    for (auto _ : state)
    {
        zones.clear();
        std::uint32_t status = reader.read(zones);
        benchmark::DoNotOptimize(status);
        benchmark::DoNotOptimize(zones);
    }
}
BENCHMARK(bmHeldQuery)->Name("BM_WindowsThermalZones_Read/Held_Query")->Unit(benchmark::kMicrosecond);

} // namespace

#endif // _WIN32
