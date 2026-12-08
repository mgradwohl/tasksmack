#pragma once

#include "Domain/SamplingConfig.h"
#include "Domain/SensorHomes.h"
#include "Domain/SystemModel.h"
#include "Domain/SystemSnapshot.h"

#include <chrono>
#include <cstdint>
#include <vector>

namespace App::CpuCoresSection
{

/// Context struct containing all state needed to render the CPU Cores section.
/// This allows the render function to be extracted from SystemMetricsPanel
/// without requiring access to private members.
struct RenderContext
{
    // Model (non-owning pointer)
    const Domain::SystemPublication* publication = nullptr;
    // Generation of `publication` (UI::Widgets::nextChartDataGeneration()), so the per-core charts
    // keep their reduced points until it changes (HistoryChartConfig::dataGeneration, #1139). 0: none.
    std::uint64_t chartDataGeneration = 0;

    // Cached timestamps from model (for efficiency)
    // History configuration
    double maxHistorySeconds = 300.0;
    float lastDeltaSeconds = 0.0F;

    // Refresh interval for smoothing alpha calculation
    std::chrono::milliseconds refreshInterval{Domain::Sampling::REFRESH_INTERVAL_DEFAULT_MS};

    // Smoothed per-core CPU percentages (vector indexed by core ID)
    std::vector<double>* smoothedPerCore = nullptr;

    // The sensors placed on CPU Cores (#4876): each core's temperature on its card, the CPU's own (its package)
    // on a line under the model name. Null before the first sensor read.
    const Domain::SensorHomes* sensorHomes = nullptr;
    // The sensor publication's generation, combined with chartDataGeneration for the cards that draw a temperature.
    std::uint64_t sensorDataGeneration = 0;
};

/// Render the CPU Cores section with per-core utilization charts.
/// @param ctx Render context containing model and smoothed values
void renderCpuCoresSection(RenderContext& ctx);

/// Update smoothed values for all CPU cores.
/// @param snap Current system snapshot
/// @param ctx Render context (uses refreshInterval and lastDeltaSeconds)
void updateSmoothedPerCore(const Domain::SystemSnapshot& snap, const RenderContext& ctx);

} // namespace App::CpuCoresSection
