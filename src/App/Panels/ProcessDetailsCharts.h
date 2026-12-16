#pragma once

// Process Details' chart tabs (#1179, slice 5): the Overview's CPU, Memory, Power and Resources
// charts, the Network and I/O tab's two charts, the GPU tab's usage table, per-GPU breakdown and
// two charts, and the NPU tab's usage table and two charts (#1869), with their empty states.
//
// The view owns only its render state: the CPU chart's reduced points and scratch buffers, the
// Network, GPU and NPU tabs' fill state, the GPU and NPU tabs' "No ... usage" text, the per-GPU
// breakdown's text (#5002) and the GPU tab's debug-log throttle. The history, the smoothed now-bar values and the snapshot stay the
// panel's, which passes them in each frame (ProcessChartContext); nothing here keeps a pointer into the panel past the call.
//
// The pure pieces (NowBar columns, value text, axis targets, empty-state decisions) are in
// ProcessDetailsChartHelpers.h, tested without ImGui (test_ProcessDetailsChartHelpers.cpp); the
// render itself is run headless in test_ProcessDetailsChartsRender.cpp.

#include "Domain/Numeric.h"
#include "Domain/ProcessSnapshot.h"
#include "Domain/SamplingConfig.h"
#include "ProcessDetailsHistory.h"
#include "ProcessDetailsPanel_HistoryHelpers.h"
#include "ProcessSmoothedUsage.h"
#include "UI/ChartWidgets.h"
#include "UI/FillPlotLayout.h"

#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace App
{

/// What the charts draw for one frame, from the panel. Every pointer must be set; a render call with
/// one missing draws nothing. Built for the call and never kept.
struct ProcessChartContext
{
    const Detail::ProcessDetailsHistory* history = nullptr;
    const Detail::ProcessSmoothedUsage* smoothed = nullptr;
    const Domain::ProcessSnapshot* snapshot = nullptr; ///< The displayed sample
    /// Taken whenever the history changes (UI::Widgets::nextChartDataGeneration()), so each chart keeps
    /// its reduced points until then (HistoryChartConfig::dataGeneration, #1139). The panel takes one with every sample
    /// it adopts and at every selection, so it names the snapshot too: the per-GPU breakdown's text is kept on it
    /// (#5002). 0 tracks nothing: nothing is kept.
    std::uint64_t historyGeneration = 0;
    double maxHistorySeconds = Domain::Numeric::toDouble(Domain::Sampling::HISTORY_SECONDS_DEFAULT);
    double peakMemoryBytes = 0.0; ///< Peak working set (never decreases)
    /// Which of the shown sample's rates and GPU figures are readings (Detail::rateReadings(), #1210).
    Detail::SampleRateReadings rateReadings;
    bool hasSharedMemory = false; ///< ProcessCapabilities::hasSharedMemory: draw the Shared line (#1035)
    bool hasPowerUsage = false;   ///< ProcessCapabilities::hasPowerUsage: draw the Power chart (#1028)
    bool hasPageFaults = false;   ///< ProcessCapabilities::hasPageFaults: the Resources strip's total (#1878)
    bool hasPrivateBytes = false; ///< ProcessCapabilities::hasPrivateBytes: the Memory strip's Private (#1885)
    bool hasSwapBytes = false;    ///< ProcessCapabilities::hasSwapBytes: the Memory strip's Swap (#1885)
};

/// The chart tabs' content for the process Process Details shows.
class ProcessDetailsCharts
{
  public:
    /// The Overview's charts under its Identity/Runtime block: CPU, Memory, then Power (where the
    /// platform measures it) and Resources, sharing @p fill, the Overview's height (#959).
    void renderOverviewCharts(const ProcessChartContext& ctx, UI::Widgets::FillPlotLayout& fill);

    /// The GPU tab's body: its empty state, or the usage table, the per-GPU breakdown and the two
    /// history charts.
    void renderGpuTab(const ProcessChartContext& ctx);

    /// The NPU tab's body (#1869): its empty state, or the NPU usage table and the utilization and
    /// memory history charts. The panel shows the tab only on a machine with an NPU or compute
    /// accelerator.
    void renderNpuTab(const ProcessChartContext& ctx);

    /// The Network and I/O tab's body: its empty state, or the I/O and Network charts.
    void renderNetworkTab(const ProcessChartContext& ctx);

    /// How often the per-GPU breakdown's text has been built (#5002): once per change of what it says, not once per frame.
    [[nodiscard]] std::size_t gpuBreakdownTextBuildsForTesting() const noexcept
    {
        return m_GpuBreakdownTextBuilds;
    }

  private:
    void renderCpuUsageSection(const ProcessChartContext& ctx, UI::Widgets::FillPlotLayout& fill);
    void drawCpuBandsAndLines(std::span<const double> timeData,
                              std::span<const double> total,
                              std::span<const double> user,
                              std::span<const double> system,
                              std::uint64_t historyGeneration);
    static void renderMemoryUsageSection(const ProcessChartContext& ctx, UI::Widgets::FillPlotLayout& fill);
    static void renderThreadAndFaultHistory(const ProcessChartContext& ctx, UI::Widgets::FillPlotLayout& fill);
    static void renderPowerUsage(const ProcessChartContext& ctx, UI::Widgets::FillPlotLayout& fill);
    static void renderIoStats(const ProcessChartContext& ctx, UI::Widgets::FillPlotLayout& fill);
    static void renderNetworkStats(const ProcessChartContext& ctx, UI::Widgets::FillPlotLayout& fill);
    void renderGpuUsage(const ProcessChartContext& ctx, UI::Widgets::FillPlotLayout& fill);
    static void renderGpuCurrentMetricsTable(const ProcessChartContext& ctx);
    void renderPerGpuBreakdown(const ProcessChartContext& ctx);
    void rebuildGpuBreakdownTextIfStale(const ProcessChartContext& ctx);
    static void renderGpuHistoryGraphs(const ProcessChartContext& ctx, UI::Widgets::FillPlotLayout& fill);
    static void renderNpuUsageCard(const ProcessChartContext& ctx);
    static void renderNpuHistoryGraphs(const ProcessChartContext& ctx, UI::Widgets::FillPlotLayout& fill);

    // Render scratch buffers for the stacked CPU chart (reused across frames to avoid per-frame heap
    // allocation): only the reduced points, at most the plot's width-aware budget
    // (currentPlotPointBudget(), so LINE_PLOT_MAX_POINTS_DENSE at most), are built into them each
    // frame. The User and System bands, their x axis held to now (#1016), shared with the
    // Overview (#1180); the User line is the User band's top. Their values are gathered only when
    // the points change, and only x is rebuilt every frame (#843).
    UI::Widgets::UserSystemStack m_CpuStack;
    std::vector<double> m_CpuPlotTotal;
    std::vector<double> m_CpuPlotSystem;
    UI::Widgets::ReducedPointsCache m_CpuPlotReduction; // The CPU chart's reduced points (#1022), kept per history generation (#1139)
    UI::Widgets::ReducedValuesStamp m_CpuPlotValues;    // Whether the buffers above hold those points' values (#843)

    // Per-tab state for the shared chart-height rule (#959). The Overview's is the panel's: its
    // Identity/Runtime block shares that tab's height.
    UI::Widgets::PlotFillState m_NetworkFill;
    UI::Widgets::PlotFillState m_GpuFill;
    UI::Widgets::PlotFillState m_NpuFill;

    // The GPU tab's "No GPU usage" explanation, naming the history window (#1210): rebuilt only when
    // the window changes. Keyed by Detail::historyWindowCacheKey() (whole milliseconds, #1487); empty
    // until first built.
    std::string m_NoGpuUsageDetail;
    std::optional<std::int64_t> m_NoGpuUsageDetailKey;
    // The NPU tab's "No NPU usage" explanation, kept the same way (#1869).
    std::string m_NoNpuUsageDetail;
    std::optional<std::int64_t> m_NoNpuUsageDetailKey;

    // The per-GPU breakdown's text (#5002), one entry per GPU in the snapshot's order, built when the key changes rather
    // than every frame. Each string is made of the snapshot's perGpuUsage, which historyGeneration names (it is unique in
    // the process, so neither a new selection nor a restarted model can repeat one), and of whether the sample's
    // utilization was a reading. The number punctuation they are written with is set once, before any window
    // (UI::Format::setDisplayPunctuation()). Colours and widths are taken as it is drawn, so no theme or font is in it.
    struct GpuBreakdownKey
    {
        std::uint64_t historyGeneration = 0;
        std::size_t gpuCount = 0; ///< So that there is always an entry for each GPU drawn
        bool utilizationIsReading = false;
        bool operator==(const GpuBreakdownKey&) const = default;
    };
    struct GpuBreakdownText
    {
        std::string label; ///< The collapsing header's, which is its ImGui ID too
        std::string utilization;
        std::string memory;
        std::string dedicated; ///< Empty, as shared is, where the total already says it (Detail::showsGpuMemoryKinds())
        std::string shared;
        std::string engines; ///< Empty with no active engine
    };
    std::vector<GpuBreakdownText> m_GpuBreakdownTexts;
    std::optional<GpuBreakdownKey> m_GpuBreakdownTextsFor;
    std::size_t m_GpuBreakdownTextBuilds = 0;

    // GPU logging throttle state (per-panel tracking)
    std::int32_t m_LastGpuLogPid = -1;
    std::uint64_t m_LastGpuLogMemoryBytes = std::numeric_limits<std::uint64_t>::max();
};

} // namespace App
