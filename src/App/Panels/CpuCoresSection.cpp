#include "CpuCoresSection.h"

#include "App/Panels/ChartSourceGenerations.h"
#include "App/Panels/CpuCoreGridIds.h"
#include "App/Panels/CpuCoreKinds.h"
#include "App/Panels/CpuSummaryText.h"
#include "App/Panels/NumaNodesView.h"
#include "App/Panels/SensorOverlay.h"
#include "App/Panels/SensorText.h"
#include "Domain/SensorHomes.h"
#include "Domain/SharedHistory.h"
#include "Domain/SystemSnapshot.h"
#include "UI/ChartGrid.h"
#include "UI/ChartGridLayout.h"
#include "UI/ChartWidgets.h"
#include "UI/EmptyState.h"
#include "UI/Format.h"
#include "UI/HistoryPlotHeight.h"
#include "UI/IconsFontAwesome6.h"
#include "UI/Theme.h"

#include <imgui.h>
#include <implot.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <format>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace App::CpuCoresSection
{

namespace
{

using UI::Widgets::ChartGridConfig;
using UI::Widgets::computeAlpha;
using UI::Widgets::frameTimeAxis;
using UI::Widgets::hoveredIndexFromPlotX;
using UI::Widgets::initializeOrSmooth;
using UI::Widgets::makeTimeAxisConfig;
using UI::Widgets::NowBar;
using UI::Widgets::NowBarList;
using UI::Widgets::NowBarValues;
using UI::Widgets::plotLineWithFill;
using UI::Widgets::renderChartGrid;
using UI::Widgets::renderHistoryWithNowBars;
using UI::Widgets::tailAlignedSpan;

/// Minimum plot height a core cell will shrink to before the grid prefers scrolling over squashing
/// charts flat. The same font-relative floor the Overview's and the per-disk charts hold
/// (UI/HistoryPlotHeight.h), in whole pixels.
///
/// It was a fixed 60px, which only ever suited one font on one display density: at Even Huger on a
/// 175% display the grid accepted cells whose plot was three ems tall, and the six Y-axis labels
/// were drawn on top of each other (#964). #958 made the same change for the per-disk grid.
///
/// The shared floor is 120px at the reference em, not 60px, so this is a higher floor everywhere,
/// not only a scaled one: a machine with many cores starts scrolling sooner than it used to, in
/// exchange for charts whose axis labels do not collide.
[[nodiscard]] float minCorePlotHeight()
{
    return std::floor(UI::Widgets::historyPlotMinHeight(ImGui::GetFontSize(), UI::chartEmPx()));
}

/// Narrowest a core cell may get, in ems, before the grid uses fewer columns instead: 240px at the
/// reference em (32/3 px), the fixed width it replaces, so the width floor is unchanged at the
/// reference configuration. Below this the X-axis labels run into each other.
constexpr float MIN_CELL_WIDTH_EM = 22.5F;

/// The glyph in front of a core's name on a hybrid CPU (#1536): a bolt for a P-core, a leaf for an
/// E-core, and the leaf with "LP" for a low-power E-core, so it differs from an E-core by more than
/// its dimmer colour. Font Awesome glyphs merged into the body font, not emoji.
[[nodiscard]] constexpr const char* coreKindMarker(const CoreKind kind) noexcept
{
    switch (kind)
    {
    case CoreKind::Performance:
        return ICON_FA_BOLT;
    case CoreKind::Efficiency:
        return ICON_FA_LEAF;
    case CoreKind::LowPower:
        return ICON_FA_LEAF "LP";
    case CoreKind::None:
        break;
    }
    return "";
}

/// The marker's theme colour (UI::ColorScheme::corePerformance and its siblings).
[[nodiscard]] ImVec4 coreKindColor(const CoreKind kind, const UI::ColorScheme& scheme) noexcept
{
    switch (kind)
    {
    case CoreKind::Performance:
        return scheme.corePerformance;
    case CoreKind::Efficiency:
        return scheme.coreEfficiency;
    case CoreKind::LowPower:
    case CoreKind::None:
        break;
    }
    return scheme.coreLowPower;
}

} // namespace

void renderCpuCoresSection(RenderContext& ctx)
{
    if (ctx.publication == nullptr)
    {
        UI::Widgets::renderEmptyState(ICON_FA_TRIANGLE_EXCLAMATION "  CPU data unavailable",
                                      "The system model is not available, so there is no per-core data to show.");
        return;
    }

    const auto& snap = ctx.publication->snapshot;
    const auto& perCoreHist = ctx.publication->perCoreHistory;
    auto& theme = UI::Theme::get();

    // CPU model header
    // Detail::cpuCoreSummary() (#1180; the Overview lists these facts in its CPU Details block, #809),
    // formatted when its inputs change rather than every frame (#1171). UI thread only.
    static Detail::CpuCoreSummaryCache coreSummary;
    const std::string& coreInfo = coreSummary.get(snap.coreCount, snap.cpuFreqMHz);
    ImGui::TextUnformatted(snap.cpuModel.c_str());
    ImGui::SameLine(0, 0);
    ImGui::TextUnformatted(coreInfo.c_str());
    // The CPU's own sensors that aren't one core's (#4876): its package temperature ("Package id 0", k10temp's
    // Tctl), and the kernel's CPU thermal zones.
    if (ctx.sensorHomes != nullptr && !ctx.sensorHomes->cpu.empty())
    {
        const std::string sensors = SensorOverlay::summaryLine(ctx.sensorHomes->cpu);
        ImGui::TextColored(theme.scheme().textMuted, ICON_FA_TEMPERATURE_HALF "  %s", sensors.c_str());
    }
    ImGui::Spacing();

    // The NUMA nodes, on a machine with more than one (#3088): which CPUs below each node holds
    (void) NumaNodesView::render(snap);

    const size_t numCores = snap.cpuPerCore.size();
    if (numCores == 0)
    {
        UI::Widgets::renderEmptyState(ICON_FA_MICROCHIP "  No per-core data", "This system did not report CPU usage per core.");
        return;
    }

    updateSmoothedPerCore(snap, ctx);

    // Get timestamps from cache or model
    const auto& timestamps = ctx.publication->timestamps;
    const double nowSeconds = UI::Widgets::historyFrameNowSeconds(); // Shared with plotLineWithFill (see it)
    const auto axisConfig = makeTimeAxisConfig(ctx.maxHistorySeconds);

    // The snapshot knows the cores before there is any per-core history (CPU deltas need a previous
    // sample), so the slots are whichever is larger: every core gets its chart, with the collecting
    // hint, from the first frame (#1013). Of those slots, only the core ids the probe has reported
    // get a chart, not ids it never has (#1262). UI thread only; reused so a frame doesn't allocate.
    const size_t slotCount = std::max(perCoreHist.size(), snap.cpuPerCore.size());
    static std::vector<size_t> gridCoreIds;
    selectCpuCoreGridIds(snap.seenCoreIds, slotCount, gridCoreIds);
    const size_t coreCount = gridCoreIds.size();
    if (coreCount == 0)
    {
        // No chart yet to draw the collecting hint on; the same words, as the pane's empty state.
        UI::Widgets::renderEmptyState(UI::Widgets::HISTORY_COLLECTING_TEXT, "Per-core charts appear once the first samples arrive.");
        return;
    }
    static const Domain::HistoryView<float> noSamples;

    // Every core's samples share these timestamps, so one time axis serves them all: each core takes
    // the tail of it its samples cover, rather than rebuilding an identical axis per core per frame --
    // O(cores x history) work, and one pooled buffer per core held at its peak size (#1173).
    const auto sharedTimeData = frameTimeAxis(timestamps, timestamps.size(), nowSeconds);

    // Each core's name ("Core N"), its cell heading and series name, built once per core count rather
    // than with std::format per core every frame (#1018). UI thread only. The heading had the tab's
    // microchip icon in front, repeated in every cell (#1206).
    static std::vector<std::string> coreNames;
    static std::vector<size_t> namedCoreIds;
    if (namedCoreIds != gridCoreIds)
    {
        coreNames.clear();
        for (const size_t coreId : gridCoreIds)
        {
            coreNames.push_back(std::format("Core {}", coreId));
        }
        namedCoreIds = gridCoreIds;
    }

    // Each core's P/E marker on a hybrid CPU (#1536), indexed by core id, re-derived only when the
    // probe's efficiency classes change (cached facts, re-read on hotplug), not every frame. Empty on
    // a CPU with one kind of core: no marker anywhere. UI thread only.
    static std::vector<CoreKind> coreKinds;
    static std::vector<std::uint8_t> kindsFromClasses;
    if (kindsFromClasses != snap.cpuDetails.efficiencyClassByCoreId)
    {
        kindsFromClasses = snap.cpuDetails.efficiencyClassByCoreId;
        classifyCoreKinds(kindsFromClasses, coreKinds);
    }

    // Grid layout: fills the full available panel space (width and height), choosing a
    // rows x columns shape that tracks the panel's own aspect ratio (square panel -> square-ish
    // grid, wide panel -> fewer rows/more columns) -- see UI/ChartGridLayout.h for the sizing
    // algorithm shared with StorageSection's per-disk grid.
    {
        // Approximate overhead used only as a floor for the grid's minimum cell height (so the
        // layout algorithm has a reasonable size to reason about before any cell has actually
        // rendered). The real per-cell overhead is measured directly below via cursor position,
        // since the label row's true height depends on ImGui's own spacing rules and isn't
        // worth re-deriving by hand (see #823 review: an earlier version of this guessed at that
        // math, including a horizontal NowBar-column constant that doesn't belong in a vertical
        // measurement at all, and ended up over-subtracting from the plot height).
        // Includes every fixed cost between the grid's chosen outer cellHeight and the plot it
        // wraps: the bordered GridCell child's own WindowPadding (ChartGrid.h reserves it before
        // this lambda ever sees a height), the label row plus its own auto-advance ItemSpacing.y,
        // the explicit ImGui::Spacing() call below the label (which adds a *second* ItemSpacing.y
        // of its own -- Spacing() is a zero-size item, so it still costs one full ItemSpacing.y
        // like any other item), and renderHistoryWithNowBars' nested table CellPadding -- omitting
        // any of those understates the floor, so the grid can pick a cellHeight that only fits a
        // plot smaller than minCorePlotHeight() once the real overhead is subtracted, which then clips
        // invisibly against the cell's NoScrollbar instead of the grid falling back to more
        // rows/scrolling (#823 review).
        const float approxLabelOverhead = (ImGui::GetStyle().WindowPadding.y * 2.0F) + ImGui::GetTextLineHeight() +
                                          (ImGui::GetStyle().ItemSpacing.y * 2.0F) + (ImGui::GetStyle().CellPadding.y * 2.0F);
        // The width renderHistoryWithNowBars takes beside the plot: the core's bar column, a temperature's beside it
        // when any core reports one (#5171; every cell gets the column, so their plots line up), and the cell
        // padding that separates them from the plot.
        const std::size_t coreBarColumns = (ctx.sensorHomes != nullptr && !ctx.sensorHomes->coreTemperatures.empty()) ? 2 : 1;
        const float barColumnAllowance = UI::Widgets::nowBarsReservedWidth(coreBarColumns, 0, false);

        const ImVec2 avail = ImGui::GetContentRegionAvail();
        const ChartGridConfig gridConfig{
            .availableWidth = avail.x,
            .availableHeight = avail.y,
            .minCellWidth = (MIN_CELL_WIDTH_EM * ImGui::GetFontSize()) + barColumnAllowance,
            .minCellHeight = approxLabelOverhead + minCorePlotHeight(),
        };

        // Every cell gets the same cellHeight (ImGuiTableFlags_SizingStretchSame) and renders an
        // identically-shaped label row (same font, same one Spacing() call, same wrapping table), so
        // the resulting vertical overhead -- and therefore plotHeight -- is identical across all
        // coreCount cells and doesn't change frame to frame unless the style metrics it's built from
        // do: measured once and cached across frames (UI::Widgets::CellOverheadCache).
        static UI::Widgets::CellOverheadCache overheadCache;
        const UI::Widgets::CellStyleMetrics styleMetrics{
            .textLineHeight = ImGui::GetTextLineHeight(),
            .itemSpacingY = ImGui::GetStyle().ItemSpacing.y,
            .cellPaddingY = ImGui::GetStyle().CellPadding.y,
        };

        renderChartGrid(
            "PerCoreGrid",
            coreCount,
            gridConfig,
            [&](const size_t cellIdx, float /*cellWidth*/, const float cellHeight)
            {
                // Cells are the charted cores in id order; per-core data is indexed by id.
                const size_t coreIdx = gridCoreIds[cellIdx];
                // An empty history still draws the chart, with the collecting hint, rather
                // than plain text in place of the chart (#1013).
                const auto& samples = (coreIdx < perCoreHist.size()) ? perCoreHist[coreIdx] : noSamples;

                // The core's name, shared by its tooltip row and NowBar (#1008); the tooltip
                // used to say "CPU:" whichever core it was over.
                const std::string& coreName = coreNames[cellIdx];
                // A charted core id can exceed either list (see above), so each lookup is guarded. A
                // retained core missing from the latest sample has no current value: NaN, shown
                // as N/A in muted text like its history's gap, not a fake 0% (#1146).
                double smoothed = std::numeric_limits<double>::quiet_NaN();
                if (ctx.smoothedPerCore != nullptr && coreIdx < ctx.smoothedPerCore->size())
                {
                    smoothed = (*ctx.smoothedPerCore)[coreIdx];
                }
                else if (coreIdx < snap.cpuPerCore.size())
                {
                    smoothed = snap.cpuPerCore[coreIdx].totalPercent;
                }
                // The core's temperature (#4876), drawn on its card as a percentage of 100°C; null without one.
                const Domain::HomedSensor* coreTemperature = nullptr;
                if (ctx.sensorHomes != nullptr)
                {
                    if (const auto found = ctx.sensorHomes->coreTemperatures.find(coreIdx);
                        found != ctx.sensorHomes->coreTemperatures.end())
                    {
                        coreTemperature = &found->second;
                    }
                }
                const NowBar bar{
                    .valueText = UI::Format::formatPercent(smoothed),
                    .label = coreName,
                    .tooltipText = {},
                    .value01 = UI::Format::percent01(smoothed),
                    // The core line's colour (#1192), muted when the core has no current sample (#1146)
                    .color = std::isnan(smoothed) ? theme.scheme().textMuted : theme.scheme().chartCpu,
                    .marker = ImPlotMarker_None,
                    .available = !std::isnan(smoothed), // hatched, not a zero bar (#1935)
                };

                NowBarList bars;
                bars.push_back(bar);
                if (coreTemperature != nullptr)
                {
                    // Its temperature's bar (#5171), as every chart with a temperature line has.
                    bars.push_back(SensorOverlay::temperatureBar(*coreTemperature,
                                                                 SensorOverlay::temperatureLabel(),
                                                                 theme.scheme().gpuTemperature,
                                                                 UI::Widgets::seriesStyle(UI::Widgets::SeriesRole::Secondary, 0).marker));
                }

                // The cell's own label carries the core's current value, readable without
                // hovering (#1193). The value strip renderHistoryWithNowBars() draws above
                // other charts would add a line the grid's fixed cell height has no room for.
                const float cellContentTop = ImGui::GetCursorPosY();
                const std::string& coreLabel = coreName;
                const float availableWidth = ImGui::GetContentRegionAvail().x;
                const float valueGap = ImGui::GetStyle().ItemSpacing.x;
                const CoreKind kind = coreKindFor(coreKinds, coreIdx);
                const char* const marker = coreKindMarker(kind);
                const float markerWidth = (kind == CoreKind::None) ? 0.0F : ImGui::CalcTextSize(marker).x + valueGap;
                const std::string temperatureText =
                    (coreTemperature != nullptr) ? std::string(" \u00B7 ") + SensorOverlay::currentCelsius(coreTemperature) : std::string();
                const float labelWidth = markerWidth + ImGui::CalcTextSize(coreLabel.c_str()).x + valueGap +
                                         ImGui::CalcTextSize(bar.valueText.c_str()).x + ImGui::CalcTextSize(temperatureText.c_str()).x;
                const float labelOffset = std::max(0.0F, (availableWidth - labelWidth) * 0.5F);
                ImGui::SetCursorPosX(ImGui::GetCursorPosX() + labelOffset);
                if (kind != CoreKind::None)
                {
                    // The marker's words, on the marker and on the core's name (#1536).
                    const char* const description = coreKindDescription(kind);
                    ImGui::PushStyleColor(ImGuiCol_Text, coreKindColor(kind, theme.scheme()));
                    ImGui::TextUnformatted(marker);
                    ImGui::PopStyleColor();
                    ImGui::SetItemTooltip("%s", description);
                    ImGui::SameLine(0.0F, valueGap);
                    ImGui::TextUnformatted(coreLabel.c_str());
                    ImGui::SetItemTooltip("%s", description);
                }
                else
                {
                    ImGui::TextUnformatted(coreLabel.c_str());
                }
                ImGui::SameLine(0.0F, valueGap);
                ImGui::TextUnformatted(bar.valueText.c_str());
                if (coreTemperature != nullptr)
                {
                    ImGui::SameLine(0.0F, 0.0F);
                    ImGui::TextColored(theme.scheme().gpuTemperature, "%s", temperatureText.c_str());
                    ImGui::SetItemTooltip("%s: %s", coreTemperature->deviceName.c_str(), coreTemperature->reading.label.c_str());
                }
                ImGui::Spacing();
                float measuredOverhead = 0.0F;
                if (const auto cached = overheadCache.get(styleMetrics))
                {
                    measuredOverhead = *cached;
                }
                else
                {
                    // renderHistoryWithNowBars wraps the chart+bar in its own table, whose
                    // CellPadding.y (top+bottom) compactSpacing doesn't zero (only the
                    // horizontal padding) -- account for it here rather than clipping the
                    // chart against it (#823 review: residual scrollbar after the cell's
                    // own WindowPadding was already corrected for).
                    measuredOverhead = (ImGui::GetCursorPosY() - cellContentTop) + (ImGui::GetStyle().CellPadding.y * 2.0F);
                    overheadCache.store(styleMetrics, measuredOverhead);
                }

                const auto timeData = tailAlignedSpan(sharedTimeData, samples.size()).values;
                const float plotHeight = std::max(minCorePlotHeight(), cellHeight - measuredOverhead);

                // timeData holds the newest min(samples, timestamps) entries; take the same
                // tail of the samples, so index i is the same sample in both.
                const auto sampleData = tailAlignedSpan(samples, timeData.size()).values;
                const auto& themeRef = theme;

                // coreLabel.c_str() (not a constant "##PerCorePlot"), so RenderMetrics
                // records a distinct entry per core instead of collapsing every core's
                // plot into one: HistoryChart reads config.id verbatim as its
                // RenderMetrics key, ignoring the surrounding PushID(coreName) scope
                // entirely -- that scope only disambiguates ImGui/ImPlot's own widget
                // state, not this. ImPlotFlags_NoTitle keeps the plot title hidden
                // (coreLabel has no "##" prefix to hide it via ImPlot's usual
                // Label##ID convention) without needing to allocate a new string just
                // to add one (#823 review).
                auto coreCfg = UI::Widgets::percentHistoryConfig(coreLabel.c_str(), axisConfig.xMin, axisConfig.xMax);
                coreCfg.flags |= ImPlotFlags_NoTitle;
                // No "Time (s)" or time tick labels in each of the cells (#1206).
                coreCfg.timeAxisLabels = false;
                coreCfg.height = plotHeight;
                // Every core's history comes from the one publication, so each chart keeps
                // its reduced points until the next one (#1139).
                coreCfg.dataGeneration = (coreTemperature != nullptr)
                                           ? ChartSourceGenerations::combined(ctx.chartDataGeneration, ctx.sensorDataGeneration)
                                           : ctx.chartDataGeneration;

                const auto plotFn = [&timeData, &sampleData, &themeRef, &coreCfg, &coreName, coreTemperature, nowSeconds]
                {
                    const UI::Widgets::HistoryChart chart(coreCfg);
                    if (chart.active())
                    {
                        UI::Widgets::drawCollectingHint(timeData.size()); // The same "no data yet" state on every chart (#1013)
                        plotLineWithFill("##Core",
                                         timeData.data(),
                                         sampleData.data(),
                                         UI::Format::checkedCount(timeData.size()),
                                         themeRef.scheme().chartCpu,
                                         themeRef.scheme().chartCpuFill,
                                         2.0F,
                                         true,
                                         UI::Widgets::LINE_PLOT_MAX_POINTS_DENSE);

                        // The core's temperature over the same window (#4876), from the sensor sampler's history.
                        SensorOverlay::PlotData temperature;
                        if (coreTemperature != nullptr)
                        {
                            temperature = SensorOverlay::plotData(coreTemperature->history, nowSeconds);
                            SensorOverlay::plotTemperature(
                                SensorOverlay::temperatureLabel().c_str(), temperature, themeRef.scheme().gpuTemperature);
                        }

                        if (ImPlot::IsPlotHovered() && !timeData.empty())
                        {
                            const ImPlotPoint mouse = ImPlot::GetPlotMousePos();
                            if (const auto idxVal = hoveredIndexFromPlotX(timeData, mouse.x))
                            {
                                std::vector<UI::Widgets::TooltipRow> rows;
                                if (*idxVal < sampleData.size())
                                {
                                    rows.push_back({
                                        .label = coreName,
                                        .color = themeRef.scheme().chartCpu,
                                        .value = UI::Format::formatPercent(static_cast<double>(sampleData[*idxVal])),
                                    });
                                }
                                if (coreTemperature != nullptr)
                                {
                                    rows.push_back({
                                        .label = SensorOverlay::temperatureLabel(),
                                        .color = themeRef.scheme().gpuTemperature,
                                        .value = UI::Format::formatCelsius(SensorOverlay::valueAt(temperature, mouse.x)),
                                    });
                                }
                                UI::Widgets::renderHistoryTooltip(timeData[*idxVal], rows);
                            }
                        }
                    }
                };

                // coreLabel is already allocated above for the visible label text, so
                // reusing it here as the RenderMetrics/table id costs nothing extra --
                // unlike the per-cell PushID scaffolding in ChartGrid.h, there's no
                // allocation to avoid, and a per-core id keeps RenderMetrics entries
                // from collapsing all cores into one (#823 review).
                // Not compactSpacing: the bar keeps the same gap from its chart as on every
                // other tab, rather than touching the plot's edge.
                renderHistoryWithNowBars(
                    coreLabel.c_str(), plotHeight, plotFn, bars, {.minBarColumns = coreBarColumns, .values = NowBarValues::None});
            },
            // Each cell's ImGui id is its core's name, not its position: a core id first
            // reported mid-session can land between charted ones and shift the later cells,
            // whose per-widget state must stay with their own core (#1262).
            [](const size_t cellIdx) -> std::string_view { return coreNames[cellIdx]; });
    }
}

void updateSmoothedPerCore(const Domain::SystemSnapshot& snap, const RenderContext& ctx)
{
    if (ctx.smoothedPerCore == nullptr)
    {
        return;
    }

    using UI::Format::clampPercent;

    const double alpha = computeAlpha(ctx.lastDeltaSeconds, ctx.refreshInterval);
    const size_t numCores = snap.cpuPerCore.size();
    // Cores not yet in the vector -- all of them the first time the tab is shown -- start at their
    // value instead of easing up from 0, like every other NowBar (initializeOrSmooth, #1012).
    const size_t knownCores = std::min(ctx.smoothedPerCore->size(), numCores);
    ctx.smoothedPerCore->resize(numCores, 0.0);

    // Indexed by core id, like snap.cpuPerCore. A core id with no reading this sample (NaN, e.g. an
    // offline core) shows N/A rather than easing towards 0%, and starts at its value when it comes
    // back rather than easing up from the stale one (#1229).
    for (size_t i = 0; i < numCores; ++i)
    {
        double& current = (*ctx.smoothedPerCore)[i];
        const double reading = snap.cpuPerCore[i].totalPercent;
        if (std::isnan(reading))
        {
            current = std::numeric_limits<double>::quiet_NaN();
            continue;
        }
        const double target = clampPercent(reading);
        const bool initialized = (i < knownCores) && !std::isnan(current) && (ctx.lastDeltaSeconds > 0.0F);
        current = clampPercent(initializeOrSmooth(current, target, alpha, initialized));
    }
}

} // namespace App::CpuCoresSection
