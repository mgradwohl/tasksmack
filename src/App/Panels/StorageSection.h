#pragma once

#include "Domain/SensorHomes.h"
#include "Domain/StorageModel.h"
#include "UI/FillPlotLayout.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>

namespace App::StorageSection
{

/// Smoothed NowBar values for one disk in the per-disk grid, so its bars ease like every other
/// NowBar instead of stepping to each new sample (#1012).
struct SmoothedDiskRates
{
    double readBytesPerSec = 0.0;
    double writeBytesPerSec = 0.0;
    bool initialized = false;
};

/// Context struct containing all state needed to render the storage/disk I/O section.
/// This allows the render function to be extracted from NetworkSection
/// without requiring access to private members.
struct RenderContext
{
    // Models (non-owning pointer)
    const Domain::StoragePublication* publication = nullptr;
    // Generation of the histories charted (UI::Widgets::nextChartDataGeneration()), so the charts keep
    // their reduced points until it changes (HistoryChartConfig::dataGeneration, #1139). 0: none.
    std::uint64_t chartDataGeneration = 0;

    // History configuration
    double maxHistorySeconds = 300.0;
    float lastDeltaSeconds = 0.0F;

    // Refresh interval for smoothing alpha calculation
    std::chrono::milliseconds refreshInterval{1000};

    // Smoothed values for disk I/O (passed by reference so we can update them)
    double* smoothedReadBytesPerSec = nullptr;
    double* smoothedWriteBytesPerSec = nullptr;
    bool* smoothedInitialized = nullptr;

    // Per-disk smoothed NowBar values, keyed by device name. Null: the per-disk bars show raw values.
    std::unordered_map<std::string, SmoothedDiskRates>* smoothedPerDisk = nullptr;

    // The tab's shared chart height (#959). Used by the single-disk chart; the per-disk grid takes
    // whatever height is left instead. Null keeps the fixed default height.
    UI::Widgets::FillPlotLayout* fill = nullptr;

    // The disks' own sensors (#4876): each disk's temperature, drawn on its card (or on the one chart when there
    // is one disk) against a right-hand 0-100°C axis. Null before the first sensor read.
    const Domain::SensorHomes* sensorHomes = nullptr;
    // The sensor publication's generation, combined with chartDataGeneration for a chart that draws a temperature.
    std::uint64_t sensorDataGeneration = 0;
};

/// Every sensor of @p disk's drive from @p homes (an NVMe drive's "Composite", "Sensor 1", "Sensor 2"), or none.
[[nodiscard]] inline std::span<const Domain::HomedSensor> diskSensors(const Domain::SensorHomes* homes, std::string_view disk)
{
    if (homes == nullptr)
    {
        return {};
    }
    const auto it = homes->disks.find(Domain::sensorDiskName(disk));
    return it == homes->disks.end() ? std::span<const Domain::HomedSensor>{} : std::span<const Domain::HomedSensor>(it->second);
}

/// @p disk's temperature from @p homes ("nvme0n1" or "0 C:": its drive's "Composite" or "Temperature"), or nullptr without one.
[[nodiscard]] inline const Domain::HomedSensor* diskTemperature(const Domain::SensorHomes* homes, std::string_view disk)
{
    return Domain::firstTemperature(diskSensors(homes, disk));
}

/// The one disk's sensors (#4876): those of its drive, or with no per-disk history yet the one disk any sensor
/// names; none otherwise.
[[nodiscard]] inline std::span<const Domain::HomedSensor> singleDiskSensors(const Domain::SensorHomes* homes,
                                                                            const Domain::StoragePublication* publication)
{
    if (homes == nullptr)
    {
        return {};
    }
    if (publication != nullptr && publication->perDiskHistory.size() == 1)
    {
        return diskSensors(homes, publication->perDiskHistory.front().deviceName);
    }
    if (homes->disks.size() == 1)
    {
        return homes->disks.begin()->second;
    }
    return {};
}

/// The temperature the one-disk chart draws (#4876): the first of singleDiskSensors()'s, so one place picks the disk
/// (#5234); nullptr without one.
[[nodiscard]] inline const Domain::HomedSensor* singleDiskTemperature(const Domain::SensorHomes* homes,
                                                                      const Domain::StoragePublication* publication)
{
    return Domain::firstTemperature(singleDiskSensors(homes, publication));
}
/// Whether the section shows one chart per disk in a grid that fills the remaining height, rather
/// than a single aggregate chart.
[[nodiscard]] inline bool usesDiskGrid(const Domain::StoragePublication* publication) noexcept
{
    return (publication != nullptr) && (publication->perDiskHistory.size() > 1);
}

/// Least height the per-disk grid needs, its heading included, when the section is @p availableWidth
/// wide: every row at its minimum cell height (UI::Widgets::computeChartGridMinimumHeight()). 0 when
/// the section draws no grid. The Network and I/O tab reserves it before sizing the chart above
/// the grid, so the chart cannot take the grid's rows and push them into scrolling (#1370 review).
[[nodiscard]] float diskGridMinimumHeight(const Domain::StoragePublication* publication, float availableWidth);

/// Render the Disk I/O section with history chart and now bars.
/// @param ctx Render context containing model and smoothed values
void renderStorageSection(RenderContext& ctx);

/// The now-bar columns the one-disk chart draws: Read and Write, and the disk's temperature where it reports one
/// (#5171). The Network Throughput chart above it reserves as many, so the two charts' plots and bars line up.
[[nodiscard]] std::size_t diskChartBarColumns(const RenderContext& ctx);

/// Update smoothed disk I/O values for external callers (e.g., Overview tab). A target of NaN is no
/// reading (#3025): the smoothed value becomes NaN, shown as N/A, and the first reading after it
/// starts afresh rather than easing from a value before the gap.
/// @param targetRead Current read bytes per second, or NaN when unmeasured
/// @param targetWrite Current write bytes per second, or NaN when unmeasured
/// @param deltaTimeSeconds Time since last update
/// @param ctx Render context containing smoothed value pointers
void updateSmoothedDiskIO(double targetRead, double targetWrite, float deltaTimeSeconds, const RenderContext& ctx);

} // namespace App::StorageSection
