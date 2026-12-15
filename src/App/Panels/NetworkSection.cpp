#include "NetworkSection.h"

#include "App/Panels/NetInterfaceUtils.h"
#include "App/Panels/SectionCopyButton.h"
#include "App/Panels/SectionCopyText.h"
#include "App/Panels/StorageSection.h"
#include "Domain/SharedHistory.h"
#include "Domain/SystemSnapshot.h"
#include "UI/Card.h"
#include "UI/CellText.h"
#include "UI/ChartWidgets.h"
#include "UI/ChromeWidgets.h"
#include "UI/EmptyState.h"
#include "UI/Format.h"
#include "UI/FrameOutline.h"
#include "UI/IconsFontAwesome6.h"
#include "UI/InlineText.h"
#include "UI/RateAxis.h"
#include "UI/Theme.h"

#include <imgui.h>
#include <implot.h>

#include <algorithm>
#include <array>
#include <cfloat>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <format>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace App::NetworkSection
{

namespace
{

using UI::Widgets::computeAlpha;
using UI::Widgets::formatAxisBytesPerSec;
using UI::Widgets::frameTimeAxis;
using UI::Widgets::HISTORY_PLOT_HEIGHT_DEFAULT;
using UI::Widgets::hoveredIndexFromPlotX;
using UI::Widgets::initializeOrSmooth;
using UI::Widgets::makeTimeAxisConfig;
using UI::Widgets::NowBar;
using UI::Widgets::plotSeries;
using UI::Widgets::renderHistoryWithNowBars;
using UI::Widgets::SeriesRole;
using UI::Widgets::seriesStyle;

/// Update smoothed network values. A target of NaN is no reading (#2129): the bar holds NaN, shown
/// as N/A, and the first reading after it starts the bar afresh rather than easing from a value
/// before the gap.
void updateSmoothedNetwork(double targetSent, double targetRecv, float deltaTimeSeconds, const RenderContext& ctx)
{
    if (ctx.smoothedNetSentBytesPerSec == nullptr || ctx.smoothedNetRecvBytesPerSec == nullptr || ctx.smoothedNetInitialized == nullptr)
    {
        return;
    }

    const double alpha = computeAlpha(deltaTimeSeconds, ctx.refreshInterval);

    const bool initialized = *ctx.smoothedNetInitialized;
    const auto step = [alpha, initialized](double previous, double target)
    {
        if (!std::isfinite(target))
        {
            return std::numeric_limits<double>::quiet_NaN();
        }
        return initializeOrSmooth(previous, target, alpha, initialized && std::isfinite(previous));
    };
    *ctx.smoothedNetSentBytesPerSec = step(*ctx.smoothedNetSentBytesPerSec, targetSent);
    *ctx.smoothedNetRecvBytesPerSec = step(*ctx.smoothedNetRecvBytesPerSec, targetRecv);
    *ctx.smoothedNetInitialized = true;
}

// One label per series, shared by its value-strip entry, tooltip row and NowBar (#1008).
constexpr const char* TOTAL_SENT_LABEL = "Sent";
constexpr const char* TOTAL_RECV_LABEL = "Received";
constexpr const char* TOTAL_SENT_BEHIND_LABEL = "Sent (Total)";
constexpr const char* TOTAL_RECV_BEHIND_LABEL = "Received (Total)";

/// The Storage section's context from the tab's (renderDiskIOSection(), and the Network chart's bar columns, #5171).
StorageSection::RenderContext storageContext(const RenderContext& ctx)
{
    return StorageSection::RenderContext{
        .publication = ctx.storagePublication,
        .chartDataGeneration = ctx.storageChartDataGeneration,
        .maxHistorySeconds = ctx.maxHistorySeconds,
        .lastDeltaSeconds = ctx.lastDeltaSeconds,
        .refreshInterval = ctx.refreshInterval,
        .smoothedReadBytesPerSec = ctx.smoothedDiskReadBytesPerSec,
        .smoothedWriteBytesPerSec = ctx.smoothedDiskWriteBytesPerSec,
        .smoothedInitialized = ctx.smoothedDiskInitialized,
        .smoothedPerDisk = ctx.smoothedPerDisk,
        .fill = ctx.fill,
        .sensorHomes = ctx.sensorHomes,
        .sensorDataGeneration = ctx.sensorDataGeneration,
    };
}

} // namespace

void renderDiskIOSection(const RenderContext& ctx)
{
    // Delegate to StorageSection - this wrapper maintains API compatibility
    StorageSection::RenderContext storageCtx = storageContext(ctx);
    StorageSection::renderStorageSection(storageCtx);
}

/// Network throughput chart + interface status table. Only called once ctx.systemPublication and
/// ctx.hasNetworkCounters are known good (see renderNetworkSection) -- extracted from it so that
/// function can put this section, the disk grid, and the "unavailable" fallback message in
/// whatever order it wants without the ~500 lines below needing to move or re-indent.
namespace
{
void renderNetworkChartAndTable(RenderContext& ctx, const UI::Theme& theme, double nowSeconds)
{
    if (ctx.systemPublication == nullptr)
    {
        return; // renderNetworkSection() checks first; kept so the cache below never reads a null publication
    }
    const auto& netSnap = ctx.systemPublication->snapshot;
    const auto& interfaces = netSnap.networkInterfaces;

    // Strings and lists built from the publication are kept until the next one (#1171).
    FrameCache frameLocalCache;
    FrameCache& cache = (ctx.cache != nullptr) ? *ctx.cache : frameLocalCache;
    // The size check also covers a new publication that happens to reuse the old one's address and
    // version: the selector is indexed by interface below. Every rebuild here builds first and commits
    // its keys last: a render exception is caught and the app carries on, and a cache whose keys were
    // committed before a throw would keep its stale contents for good.
    if (cache.publication != ctx.systemPublication || cache.version != ctx.systemPublication->version ||
        cache.interfaceNames.size() != interfaces.size() + 1)
    {
        // "Total" then each interface; virtual interfaces are marked as left out of the Total (#1106)
        auto names = NetInterfaceUtils::interfaceSelectorLabels(interfaces);
        cache.dropdownFontSize = -1.0F;
        cache.labelsBuilt = false;
        cache.rowsValid = false;
        cache.interfaceNames = std::move(names);
        cache.publication = ctx.systemPublication;
        cache.version = ctx.systemPublication->version;
    }

    // Build interface selector dropdown
    const std::vector<std::string>& interfaceNames = cache.interfaceNames;

    const auto interfaceCount = interfaces.size();

    // The selection is held by interface name (see resolveInterfaceSelection). selectedInterface is
    // this frame's index for it: -1 = "Total".
    const auto selection = NetInterfaceUtils::resolveInterfaceSelection(
        interfaces, ctx.selectedNetworkInterface != nullptr ? std::string_view{*ctx.selectedNetworkInterface} : std::string_view{});
    int selectedInterface = selection.index.has_value() ? UI::Format::checkedCount(*selection.index) : -1;
    if (selection.lost && ctx.selectedNetworkInterface != nullptr)
    {
        // The interface went away (adapter unplugged, VPN disconnected): show Total, and restart
        // the bars rather than letting them glide from the old interface's values.
        ctx.selectedNetworkInterface->clear();
        if (ctx.smoothedNetInitialized != nullptr)
        {
            *ctx.smoothedNetInitialized = false;
        }
    }

    // Calculate dropdown width based on longest interface name.
    // Use GetFrameHeight() for the arrow button and FramePadding.x*2 for text inset,
    // rather than a magic constant, so the width is correct at any font size/DPI.
    // The names' widths are measured once per publication and font size.
    const float comboExtraWidth = ImGui::GetFrameHeight() + (ImGui::GetStyle().FramePadding.x * 2.0F);
    // A tolerance rather than == on floats (CodeQL cpp/equality-on-floats), as CpuCoresSection's cache does.
    constexpr float FONT_SIZE_EPSILON = 1e-4F;
    if (const float fontSize = ImGui::GetFontSize(); std::abs(cache.dropdownFontSize - fontSize) > FONT_SIZE_EPSILON)
    {
        cache.dropdownFontSize = fontSize;
        cache.dropdownTextWidth = 0.0F;
        for (const auto& name : interfaceNames)
        {
            cache.dropdownTextWidth = std::max(cache.dropdownTextWidth, ImGui::CalcTextSize(name.c_str()).x);
        }
    }
    float dropdownWidth = interfaceNames.empty() ? 0.0F : cache.dropdownTextWidth + comboExtraWidth;

    // The interface selector, the heading and the chart are one card, as every section on the tab is
    // (#1587), sized to the chart that shares the tab's height with the disk chart or grid below it
    // (#959). Its contents are submitted whether or not it is visible; ImGui skips them when it isn't.
    const float plotHeight = (ctx.fill != nullptr) ? ctx.fill->plotHeight() : HISTORY_PLOT_HEIGHT_DEFAULT;
    (void) UI::Widgets::beginChartCard("##NetThroughputCard", plotHeight);

    // Never wider than the pane. Interface names are long ("Realtek Gaming USB 2.5GbE Family
    // Controller"), and a combo measured from the longest one ran under the scrollbar on a narrow
    // window, taking its drop-down arrow out of view (#966). ImGui clips the preview text, so a
    // capped combo stays fully operable.
    dropdownWidth = std::min(dropdownWidth, ImGui::GetContentRegionAvail().x);

    // Interface selector
    ImGui::SetNextItemWidth(dropdownWidth);
    // Index 0 is "Total", indices 1+ are interfaces. selectedInterface: -1 = Total, 0+ = interface index
    // Safe: selectedInterface is always >= -1, so selectedInterface + 1 is always >= 0
    const size_t comboIndex = (selectedInterface < 0) ? 0 : static_cast<size_t>(selectedInterface) + 1;
    if (UI::Widgets::beginOutlinedCombo("##NetworkInterface", interfaceNames[comboIndex].c_str()))
    {
        for (size_t i = 0; i <= interfaceCount; ++i)
        {
            // i=0 means "Total" (selectedInterface == -1), i=1+ means interface index 0+
            const int selectionValue = static_cast<int>(i) - 1;
            const bool isSelected = (selectedInterface == selectionValue);
            if (ImGui::Selectable(interfaceNames[i].c_str(), isSelected))
            {
                selectedInterface = selectionValue;
                if (ctx.selectedNetworkInterface != nullptr)
                {
                    *ctx.selectedNetworkInterface = (i == 0) ? std::string{} : interfaces[i - 1].name;
                }
                // Reset smoothed values when changing interface
                if (ctx.smoothedNetInitialized != nullptr)
                {
                    *ctx.smoothedNetInitialized = false;
                }
            }
            if (isSelected)
            {
                ImGui::SetItemDefaultFocus();
            }
        }
        UI::Widgets::endOutlinedCombo();
    }

    ImGui::SameLine();

    // Show link speed for selected interface (if available and not "Total")
    const bool hasValidSelection = selectedInterface >= 0 && std::cmp_less(selectedInterface, interfaceCount);
    if (hasValidSelection)
    {
        const auto& selectedIface = interfaces[static_cast<size_t>(selectedInterface)];
        if (selectedIface.linkSpeedMbps > 0)
        {
            // In bits, as the adapter is rated ("10 Gbit/s"); its byte-rate equivalent, which
            // compares with the rates, on hover (#1373). Built once per link speed, not every
            // frame (#1171).
            if (cache.linkTextMbps != selectedIface.linkSpeedMbps)
            {
                auto text = std::format("Link: {}", UI::Format::formatLinkSpeed(selectedIface.linkSpeedMbps));
                cache.linkText = std::move(text);
                cache.linkTextMbps = selectedIface.linkSpeedMbps;
            }
            ImGui::TextColored(theme.scheme().textMuted, "%s", cache.linkText.c_str());
            if (ImGui::IsItemHovered())
            {
                const std::string byteRate = UI::Format::formatLinkSpeedAsByteRate(selectedIface.linkSpeedMbps);
                ImGui::SetTooltip("Up to %s", byteRate.c_str());
            }
        }
        else
        {
            ImGui::TextColored(theme.scheme().textMuted, "Link: Unknown");
        }
        ImGui::SameLine();
        ImGui::TextColored(selectedIface.isUp ? theme.scheme().textSuccess : theme.scheme().textError,
                           selectedIface.isUp ? "[Up]" : "[Down]");
    }

    ImGui::Spacing();

    const auto& netTimestamps = ctx.systemPublication->timestamps;
    const auto& netTxHist = ctx.systemPublication->netTxHistory;
    const auto& netRxHist = ctx.systemPublication->netRxHistory;
    const size_t aligned = std::min({netTimestamps.size(), netTxHist.size(), netRxHist.size()});

    // Get per-interface history if an interface is selected
    const bool showingInterface = selectedInterface >= 0 && hasValidSelection;
    static const std::string NO_INTERFACE;
    const std::string& ifaceName = showingInterface ? interfaces[static_cast<size_t>(selectedInterface)].name : NO_INTERFACE;
    const auto ifaceTxIt = ctx.systemPublication->perInterfaceTxHistory.find(ifaceName);
    const auto ifaceRxIt = ctx.systemPublication->perInterfaceRxHistory.find(ifaceName);
    static const Domain::HistoryView<float> emptyHistory;
    const auto& ifaceTxHist =
        showingInterface && ifaceTxIt != ctx.systemPublication->perInterfaceTxHistory.end() ? ifaceTxIt->second : emptyHistory;
    const auto& ifaceRxHist =
        showingInterface && ifaceRxIt != ctx.systemPublication->perInterfaceRxHistory.end() ? ifaceRxIt->second : emptyHistory;

    // Always use default axis config even with no data
    const auto axis = makeTimeAxisConfig(ctx.maxHistorySeconds);

    // Views into the published history, not per-frame copies of it (#1018).
    std::span<const double> netTimes;
    std::span<const float> sentData;
    std::span<const float> recvData;
    std::span<const float> ifaceSentData;
    std::span<const float> ifaceRecvData;

    if (aligned > 0)
    {
        // Use real-time for smooth scrolling (not netTimestamps.back() which freezes between refreshes)
        netTimes = frameTimeAxis(netTimestamps, aligned, nowSeconds);
        sentData = UI::Widgets::tailAlignedSpan(netTxHist, aligned).values;
        recvData = UI::Widgets::tailAlignedSpan(netRxHist, aligned).values;

        // Per-interface history (if available and same length as total)
        if (showingInterface && ifaceTxHist.size() >= aligned)
        {
            ifaceSentData = UI::Widgets::tailAlignedSpan(ifaceTxHist, aligned).values;
        }
        if (showingInterface && ifaceRxHist.size() >= aligned)
        {
            ifaceRecvData = UI::Widgets::tailAlignedSpan(ifaceRxHist, aligned).values;
        }
    }

    // The bars' targets: the selected interface's current rates, else the totals. A rate that isn't a
    // reading is NaN, so its bar shows N/A, hatched, as its line shows a gap, rather than a 0 (#2129):
    // an interface's rate unless its status is Measured (#1375); the Total's when its latest history
    // sample is a gap (the snapshot's Total reads 0 there), or before it has any history.
    const double noReading = std::numeric_limits<double>::quiet_NaN();
    double targetSent = noReading;
    double targetRecv = noReading;
    if (selectedInterface < 0)
    {
        const auto latestTotal = [noReading](std::span<const float> data, double rate)
        {
            return (!data.empty() && std::isfinite(data.back())) ? rate : noReading;
        };
        targetSent = latestTotal(sentData, netSnap.netTxBytesPerSec);
        targetRecv = latestTotal(recvData, netSnap.netRxBytesPerSec);
    }
    else if (hasValidSelection)
    {
        const auto& selectedIface = interfaces[static_cast<size_t>(selectedInterface)];
        const auto measured = [noReading](double rate, Domain::InterfaceRateStatus status)
        {
            return status == Domain::InterfaceRateStatus::Measured ? rate : noReading;
        };
        targetSent = measured(selectedIface.txBytesPerSec, selectedIface.txRateStatus);
        targetRecv = measured(selectedIface.rxBytesPerSec, selectedIface.rxRateStatus);
    }

    // Update smoothed network rates
    updateSmoothedNetwork(targetSent, targetRecv, ctx.lastDeltaSeconds, ctx);

    const double smoothedSent = ctx.smoothedNetSentBytesPerSec != nullptr ? *ctx.smoothedNetSentBytesPerSec : targetSent;
    const double smoothedRecv = ctx.smoothedNetRecvBytesPerSec != nullptr ? *ctx.smoothedNetRecvBytesPerSec : targetRecv;

    // One upper bound for the chart's Y axis and its bars, so a bar and its line show a value at the
    // same height (#1003). It covers every series drawn on this axis, not just the totals: a
    // selected interface is plotted here too, and total vs per-interface rates are derived
    // independently, so the interface rate can exceed the total's. The interface vectors are empty
    // when none is selected, and hold NaN where the interface was absent; maxOfSeries() ignores both.
    // Only the samples in the window count, not the one trimming keeps left of it (#1145), plus the
    // bars' smoothed values, which can still be easing down from a peak that has just left it. The
    // window's maximum is kept between frames, scanned only for a new publication or when a sample
    // leaves the window (UI::Widgets::windowSeriesMax(), #843).
    const double netAxisUpper = UI::Widgets::easedRateAxisUpperBound(
        "##SystemNetHistory",
        UI::Widgets::withCurrentValues(
            UI::Widgets::windowSeriesMax(
                "##SystemNetHistory", ctx.chartDataGeneration, netTimes, axis.xMin, sentData, recvData, ifaceSentData, ifaceRecvData),
            {smoothedSent, smoothedRecv}),
        UI::Widgets::RATE_AXIS_MIN_SPAN_BYTES_PER_SEC);

    // Determine labels based on selection
    // Name the interface the way the picker above does (#1009).
    static const std::string NO_INTERFACE_NAME = "Network";
    const std::string& ifaceDisplayName = showingInterface ? interfaceNames[static_cast<size_t>(selectedInterface) + 1] : NO_INTERFACE_NAME;
    // One label per series, shared by its value-strip entry, tooltip row and NowBar (#1008). The bars
    // show the selected interface when there is one, else the totals. An adapter's name is the OS's
    // description, of any length, so the labels fit it to one row of the value strip (fitSeriesName();
    // both labels cut at the longer suffix's budget, so they name it alike); the picker and the plot
    // title keep it whole. The strip is as wide as the chart, so the Now column of
    // renderHistoryWithNowBars() below comes off the budget. Rebuilt only when the name changes or the
    // budget moves by half a pixel or more -- a resize or font change -- not every frame (#1171).
    constexpr std::size_t NET_BAR_COUNT = 2; // Sent and Received, as NETWORK_NOW_BAR_COLUMNS below
    constexpr float LABEL_BUDGET_REFIT_PX = 0.5F;
    // The same row width renderHistoryWithNowBars() caps its bar column against (#1300 review)
    const float labelBudget = UI::Widgets::seriesNameBudget(
        " Received", UI::Widgets::nowBarsReservedWidth(NET_BAR_COUNT, NET_BAR_COUNT, false, ImGui::GetContentRegionAvail().x));
    if (!cache.labelsBuilt || cache.labelsName != ifaceDisplayName || std::abs(cache.labelsBudget - labelBudget) >= LABEL_BUDGET_REFIT_PX)
    {
        cache.labelsBuilt = false;
        const std::string fittedName =
            UI::Widgets::fitSeriesName(ifaceDisplayName,
                                       labelBudget,
                                       [](std::string_view text) { return ImGui::CalcTextSize(text.data(), text.data() + text.size()).x; });
        cache.interfaceSentLabel = std::format("{} Sent", fittedName);
        cache.interfaceRecvLabel = std::format("{} Received", fittedName);
        cache.unavailableTitle = std::format("Total (selected: {}, history unavailable)", ifaceDisplayName);
        cache.labelsName = ifaceDisplayName;
        cache.labelsBudget = labelBudget;
        cache.labelsBuilt = true;
    }
    const std::string& ifaceSentLabel = cache.interfaceSentLabel;
    const std::string& ifaceRecvLabel = cache.interfaceRecvLabel;
    const std::string_view sentBarLabel = showingInterface ? std::string_view{ifaceSentLabel} : std::string_view{TOTAL_SENT_LABEL};
    const std::string_view recvBarLabel = showingInterface ? std::string_view{ifaceRecvLabel} : std::string_view{TOTAL_RECV_LABEL};

    // Determine plot title based on selection
    const bool usingInterfaceHistory = showingInterface && !ifaceSentData.empty() && !ifaceRecvData.empty();

    // Colours of the machine totals drawn behind an interface's lines: muted, and drawn as thin
    // reference lines (SeriesRole::Reference), so they differ from the interface's by weight and not
    // by alpha alone, and from each other by marker shape (#1198).
    const auto ifaceSentColor = UI::withAlpha(theme.scheme().chartNetTx, 0.7F);
    const auto ifaceRecvColor = UI::withAlpha(theme.scheme().chartNetRx, 0.7F);

    const std::array netBars{
        NowBar{
            .valueText = UI::Format::formatBytesPerSecOrNA(smoothedSent),
            .label = sentBarLabel,
            .tooltipText = {},
            .value01 = std::isfinite(smoothedSent) ? UI::Widgets::normalizeToUnitInterval(smoothedSent, netAxisUpper) : 0.0,
            .color = theme.scheme().chartNetTx,
            .marker = ImPlotMarker_None,
            .available = std::isfinite(smoothedSent), // N/A is drawn hatched, not as a 0 bar (#2129)
        },
        NowBar{
            .valueText = UI::Format::formatBytesPerSecOrNA(smoothedRecv),
            .label = recvBarLabel,
            .tooltipText = {},
            .value01 = std::isfinite(smoothedRecv) ? UI::Widgets::normalizeToUnitInterval(smoothedRecv, netAxisUpper) : 0.0,
            .color = theme.scheme().chartNetRx,
            .marker = ImPlotMarker_None,
            .available = std::isfinite(smoothedRecv),
        },
    };

    // With an interface selected the chart also draws the machine totals -- muted behind the
    // interface's lines, or alone when the interface has no history yet. They have no bar, but their
    // current values belong in the value strip like every series the chart draws (#1193): the latest
    // sample, as their tooltip rows show. The labels are views of constants and the values short
    // rates, so building these allocates nothing.
    std::array<UI::Widgets::ValueStripEntry, 2> totalEntries{};
    std::span<const UI::Widgets::ValueStripEntry> stripExtras;
    if (showingInterface)
    {
        const auto latestRate = [](std::span<const float> data)
        {
            return UI::Format::formatBytesPerSecOrNA(data.empty() ? std::numeric_limits<double>::quiet_NaN()
                                                                  : static_cast<double>(data.back()));
        };
        totalEntries = {
            UI::Widgets::ValueStripEntry{
                .label = TOTAL_SENT_BEHIND_LABEL,
                .value = UI::InlineText(latestRate(sentData)),
                .color = usingInterfaceHistory ? ifaceSentColor : theme.scheme().chartNetTx,
            },
            UI::Widgets::ValueStripEntry{
                .label = TOTAL_RECV_BEHIND_LABEL,
                .value = UI::InlineText(latestRate(recvData)),
                .color = usingInterfaceHistory ? ifaceRecvColor : theme.scheme().chartNetRx,
            },
        };
        stripExtras = totalEntries;
    }
    const bool interfaceHistoryUnavailable = showingInterface && !usingInterfaceHistory;
    // The totals' labels as the chart plots them: "(Total)" whenever an interface is selected -- drawn
    // behind its lines, or alone while it has no history -- so they match the strip's extras above,
    // whose swatches take the plotted series' markers by label, and the tooltip's rows (#1008).
    const char* const totalSentLabel = showingInterface ? TOTAL_SENT_BEHIND_LABEL : TOTAL_SENT_LABEL;
    const char* const totalRecvLabel = showingInterface ? TOTAL_RECV_BEHIND_LABEL : TOTAL_RECV_LABEL;

    const char* plotTitle = "Total";
    if (usingInterfaceHistory)
    {
        plotTitle = ifaceDisplayName.c_str();
    }
    else if (interfaceHistoryUnavailable)
    {
        plotTitle = cache.unavailableTitle.c_str();
    }

    const auto plot = [&]
    {
        const UI::Widgets::HistoryChart chart(UI::Widgets::withDataGeneration(
            UI::Widgets::withHeight(
                UI::Widgets::rateHistoryConfigWithUpper("##SystemNetHistory", axis.xMin, axis.xMax, formatAxisBytesPerSec, netAxisUpper),
                plotHeight),
            ctx.chartDataGeneration));
        if (chart.active())
        {
            UI::Widgets::drawCollectingHint(aligned); // The same "no data yet" state on every chart (#1013)
            const int count = UI::Format::checkedCount(aligned);

            // When an interface is selected, show both total (muted) and interface (bright)
            if (usingInterfaceHistory)
            {
                // Total lines (muted, in background)
                plotSeries(TOTAL_SENT_BEHIND_LABEL,
                           netTimes.data(),
                           sentData.data(),
                           count,
                           ifaceSentColor,
                           std::nullopt,
                           seriesStyle(SeriesRole::Reference));
                plotSeries(TOTAL_RECV_BEHIND_LABEL,
                           netTimes.data(),
                           recvData.data(),
                           count,
                           ifaceRecvColor,
                           std::nullopt,
                           seriesStyle(SeriesRole::Reference, 1));

                // Interface-specific lines (bright, in foreground)
                plotSeries(ifaceSentLabel.c_str(),
                           netTimes.data(),
                           ifaceSentData.data(),
                           count,
                           theme.scheme().chartNetTx,
                           theme.scheme().chartNetTxFill,
                           seriesStyle(SeriesRole::Primary));
                plotSeries(ifaceRecvLabel.c_str(),
                           netTimes.data(),
                           ifaceRecvData.data(),
                           count,
                           theme.scheme().chartNetRx,
                           theme.scheme().chartNetRxFill,
                           seriesStyle(SeriesRole::Secondary, 0));
            }
            else
            {
                // Just total
                plotSeries(totalSentLabel,
                           netTimes.data(),
                           sentData.data(),
                           count,
                           theme.scheme().chartNetTx,
                           theme.scheme().chartNetTxFill,
                           seriesStyle(SeriesRole::Primary));
                plotSeries(totalRecvLabel,
                           netTimes.data(),
                           recvData.data(),
                           count,
                           theme.scheme().chartNetRx,
                           theme.scheme().chartNetRxFill,
                           seriesStyle(SeriesRole::Secondary, 0));
            }

            if (ImPlot::IsPlotHovered())
            {
                const ImPlotPoint mouse = ImPlot::GetPlotMousePos();
                if (const auto idxVal = hoveredIndexFromPlotX(netTimes, mouse.x))
                {
                    if (*idxVal < aligned)
                    {
                        const auto rate = [](float value)
                        {
                            return UI::Format::formatBytesPerSecOrNA(static_cast<double>(value));
                        };
                        std::vector<UI::Widgets::TooltipRow> rows;
                        if (usingInterfaceHistory)
                        {
                            rows.push_back(
                                {.label = ifaceSentLabel, .color = theme.scheme().chartNetTx, .value = rate(ifaceSentData[*idxVal])});
                            rows.push_back(
                                {.label = ifaceRecvLabel, .color = theme.scheme().chartNetRx, .value = rate(ifaceRecvData[*idxVal])});
                            rows.push_back({.label = TOTAL_SENT_BEHIND_LABEL, .color = ifaceSentColor, .value = rate(sentData[*idxVal])});
                            rows.push_back({.label = TOTAL_RECV_BEHIND_LABEL, .color = ifaceRecvColor, .value = rate(recvData[*idxVal])});
                        }
                        else
                        {
                            rows.push_back({.label = totalSentLabel, .color = theme.scheme().chartNetTx, .value = rate(sentData[*idxVal])});
                            rows.push_back({.label = totalRecvLabel, .color = theme.scheme().chartNetRx, .value = rate(recvData[*idxVal])});
                        }
                        UI::Widgets::renderHistoryTooltip(netTimes[*idxVal], rows);
                    }
                }
            }
        }
    };

    // What the chart shows -- the total, an interface, or the total because the selected interface
    // has no history -- stays on the heading, quieter than the title; the sample count is its tooltip.
    (void) UI::Widgets::sectionHeader(ICON_FA_NETWORK_WIRED, "Network Throughput", plotTitle, aligned);
    if (interfaceHistoryUnavailable)
    {
        // No spacing after it: the value strip below shares this line, aligned to the chart's axis (#1882).
        ImGui::TextColored(theme.scheme().textMuted, "Per-interface history unavailable; showing total network history below.");
    }
    // Sent and Received, and an empty column where the disk chart below has a temperature bar (#5171), so the two
    // charts' plots and bars line up.
    const size_t netBarColumns = std::max<size_t>(2, StorageSection::diskChartBarColumns(storageContext(ctx)));
    // Drawn here rather than by renderHistoryWithNowBars() so it can list the totals behind an
    // interface (stripExtras) beside the bars' series; on the heading's line like every chart's.
    UI::Widgets::renderNowBarValueStrip(
        netBars,
        stripExtras,
        UI::Widgets::ValueStripLayout::Wrap,
        "SystemNetHistoryLayout",
        // The row renderHistoryWithNowBars() below lays out in, so the strip
        // reserves the same capped bar column the chart does (#1300 review)
        UI::Widgets::nowBarsReservedWidth(netBars.size(), netBarColumns, false, ImGui::GetContentRegionAvail().x));
    renderHistoryWithNowBars(
        "SystemNetHistoryLayout", plotHeight, plot, netBars, {.minBarColumns = netBarColumns, .values = UI::Widgets::NowBarValues::None});
    UI::Widgets::endChartCard("##NetThroughputCard", plotHeight);
    if (ctx.fill != nullptr)
    {
        ctx.fill->addPlot(); // After the card: the fill layout counts its chrome as non-chart height
    }

    // Interface status table: down, virtual and Bluetooth interfaces are hidden unless "Show all" is
    // on, but a down interface that moved traffic this session stays listed (#1211).
    static const NetInterfaceUtils::InterfaceNameSet NO_TRAFFIC_SEEN;
    if (ctx.interfacesWithTraffic != nullptr)
    {
        NetInterfaceUtils::recordInterfaceTraffic(interfaces, *ctx.interfacesWithTraffic);
    }
    const auto& seenTraffic = (ctx.interfacesWithTraffic != nullptr) ? *ctx.interfacesWithTraffic : NO_TRAFFIC_SEEN;
    const bool showAllInterfaces = (ctx.showAllInterfaces != nullptr) && *ctx.showAllInterfaces;
    // The rows are copied and sorted when the publication, "Show all" or the set of interfaces seen
    // moving traffic (which only grows) changes, not every frame: 20-40 interfaces on Windows (#1171).
    if (!cache.rowsValid || cache.rowsShowAll != showAllInterfaces || cache.rowsSeenTraffic != seenTraffic.size())
    {
        cache.rowsValid = false;
        auto rows = NetInterfaceUtils::getInterfaceStatusRows(interfaces, showAllInterfaces, seenTraffic);
        const std::size_t hidden = NetInterfaceUtils::countHiddenInterfaces(interfaces, seenTraffic);
        cache.statusRowText.clear();
        cache.statusRowText.reserve(rows.size());
        for (const auto& row : rows)
        {
            cache.statusRowText.push_back({
                .type = NetInterfaceUtils::interfaceType(row),
                .speed = (row.linkSpeedMbps > 0) ? UI::Format::formatLinkSpeed(row.linkSpeedMbps) : std::string{},
                .sent = NetInterfaceUtils::makeRateCell(row.txBytesPerSec, row.txRateStatus),
                .received = NetInterfaceUtils::makeRateCell(row.rxBytesPerSec, row.rxRateStatus),
            });
        }
        cache.statusRows = std::move(rows);
        cache.hiddenCount = hidden;
        cache.rowsShowAll = showAllInterfaces;
        cache.rowsSeenTraffic = seenTraffic.size();
        cache.rowsValid = true;
    }
    const auto& sortedInterfaces = cache.statusRows;
    if (!interfaces.empty())
    {
        // A card as tall as the table, which does not depend on the chart's height (#1587).
        (void) UI::Widgets::beginCompactCard("##InterfaceStatusCard", ImVec2(-FLT_MIN, 0.0F), ImGuiChildFlags_AutoResizeY);
        ImGui::AlignTextToFramePadding();
        (void) UI::Widgets::sectionHeader(ICON_FA_LIST, "Interface Status");
        const std::size_t hiddenCount = cache.hiddenCount;
        if (ctx.showAllInterfaces != nullptr && (hiddenCount > 0 || *ctx.showAllInterfaces))
        {
            ImGui::SameLine();
            std::array<char, 64> showAllLabel{};
            std::format_to_n(showAllLabel.data(), showAllLabel.size() - 1, "Show all ({})##ShowAllInterfaces", hiddenCount);
            UI::Widgets::outlinedCheckbox(showAllLabel.data(), ctx.showAllInterfaces);
            if (ImGui::IsItemHovered())
            {
                ImGui::SetTooltip("Also list the %zu down, virtual and Bluetooth interfaces hidden by default", hiddenCount);
            }
        }
        if (!sortedInterfaces.empty())
        {
            SectionCopyButton::renderCopying("InterfaceStatus", [&cache] { return interfaceStatusText(cache); });
        }
        ImGui::Spacing();

        constexpr ImGuiTableFlags tableFlags = ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp;

        if (!sortedInterfaces.empty() && ImGui::BeginTable("##InterfaceTable", 6, tableFlags))
        {
            // Wide enough for its header and for any of the icons it can hold, at the current font.
            // It was a fixed 30px on a non-resizable table: the header was cut to "T..." from Extra
            // Large up on a scaled display, and to "..." at Even Huger (#966).
            float typeColumnWidth = ImGui::CalcTextSize("Type").x;
            for (const char* icon : NetInterfaceUtils::INTERFACE_TYPE_ICONS)
            {
                typeColumnWidth = std::max(typeColumnWidth, ImGui::CalcTextSize(icon).x);
            }
            ImGui::TableSetupColumn("Type", ImGuiTableColumnFlags_WidthFixed, typeColumnWidth);
            ImGui::TableSetupColumn("Name", ImGuiTableColumnFlags_None, 2.5F);
            ImGui::TableSetupColumn("Status", ImGuiTableColumnFlags_None, 0.8F);
            ImGui::TableSetupColumn("Speed", ImGuiTableColumnFlags_None, 1.2F); // The link speed, in bits (#1373)
            // Sent/Received, the words the charts and the process table use (#1203)
            ImGui::TableSetupColumn("Sent", ImGuiTableColumnFlags_None, 1.2F);
            ImGui::TableSetupColumn("Received", ImGuiTableColumnFlags_None, 1.2F);
            ImGui::TableHeadersRow();

            // The Type icon's colour: muted for loopback and virtual adapters, an accent per kind of link.
            const auto typeIconColor = [&theme](NetInterfaceUtils::InterfaceType type) -> ImVec4
            {
                switch (type)
                {
                case NetInterfaceUtils::InterfaceType::Loopback:
                case NetInterfaceUtils::InterfaceType::Virtual:
                    return theme.scheme().textMuted;
                case NetInterfaceUtils::InterfaceType::WiFi:
                    return theme.accentColor(0);
                case NetInterfaceUtils::InterfaceType::Ethernet:
                    return theme.accentColor(1);
                case NetInterfaceUtils::InterfaceType::Bluetooth:
                    return theme.accentColor(2);
                case NetInterfaceUtils::InterfaceType::Cellular:
                    return theme.accentColor(3);
                case NetInterfaceUtils::InterfaceType::Other:
                case NetInterfaceUtils::InterfaceType::Count:
                    break;
                }
                return theme.scheme().textPrimary;
            };

            // A Sent/Received cell (#1375): a reading in the direction's colour, a measured zero in
            // its own format but muted, and a muted dash with the reason on hover where there's none.
            const auto renderRateCell = [&theme](const NetInterfaceUtils::RateCell& cell, const ImVec4& valueColor)
            {
                const bool isValue = cell.tone == NetInterfaceUtils::RateCellTone::Value;
                ImGui::TextColored(isValue ? valueColor : theme.scheme().textMuted, "%s", cell.text.c_str());
                if (cell.unavailableReason != nullptr && ImGui::IsItemHovered())
                {
                    ImGui::SetTooltip("%s", cell.unavailableReason);
                }
            };

            for (std::size_t rowIndex = 0; rowIndex < sortedInterfaces.size(); ++rowIndex)
            {
                const auto& iface = sortedInterfaces[rowIndex];
                const auto& rowText = cache.statusRowText[rowIndex];
                // Determine if this row should be dimmed (interface is down)
                const bool shouldDim = !iface.isUp;

                ImGui::TableNextRow();

                if (shouldDim)
                {
                    ImGui::PushStyleVar(ImGuiStyleVar_Alpha, 0.5F);
                }

                // Type icon column: the type worked out once per publication from the platform's
                // link kind (NetInterfaceUtils::interfaceType(), #2568).
                ImGui::TableNextColumn();
                ImGui::TextColored(typeIconColor(rowText.type), "%s", NetInterfaceUtils::interfaceTypeIcon(rowText.type));

                // Name
                ImGui::TableNextColumn();
                // Cut short with an ellipsis, the whole name on hover, when the column is too narrow (#1920).
                UI::Widgets::cellText(iface.displayName.empty() ? iface.name : iface.displayName);

                // Status
                ImGui::TableNextColumn();
                ImGui::TextColored(iface.isUp ? theme.scheme().textSuccess : theme.scheme().textError, iface.isUp ? "Up" : "Down");

                // Speed
                ImGui::TableNextColumn();
                if (iface.linkSpeedMbps > 0)
                {
                    // In bits, as the adapter is rated ("10 Gbit/s"); the byte rate it carries at
                    // most, in the Sent and Received columns' unit, on hover (#1373).
                    ImGui::TextUnformatted(rowText.speed.c_str());
                    if (ImGui::IsItemHovered())
                    {
                        const std::string byteRate = UI::Format::formatLinkSpeedAsByteRate(iface.linkSpeedMbps);
                        ImGui::SetTooltip("Up to %s", byteRate.c_str());
                    }
                }
                else
                {
                    ImGui::TextColored(theme.scheme().textMuted, "-");
                }

                // Sent
                ImGui::TableNextColumn();
                renderRateCell(rowText.sent, theme.scheme().chartNetTx);

                // Received
                ImGui::TableNextColumn();
                renderRateCell(rowText.received, theme.scheme().chartNetRx);

                if (shouldDim)
                {
                    ImGui::PopStyleVar();
                }
            }

            ImGui::EndTable();
        }
        UI::Widgets::endCard();
    }
}
} // namespace

std::string interfaceStatusText(const FrameCache& cache)
{
    std::string text;
    SectionCopyText::appendLine(text, {"Type", "Name", "Status", "Speed", "Sent", "Received"});
    for (std::size_t i = 0; i < std::min(cache.statusRows.size(), cache.statusRowText.size()); ++i)
    {
        const auto& iface = cache.statusRows[i];
        const auto& shown = cache.statusRowText[i];
        SectionCopyText::appendLine(text,
                                    {
                                        NetInterfaceUtils::interfaceTypeName(shown.type),
                                        iface.displayName.empty() ? iface.name : iface.displayName,
                                        iface.isUp ? "Up" : "Down",
                                        shown.speed.empty() ? std::string_view{"-"} : std::string_view{shown.speed},
                                        shown.sent.text,
                                        shown.received.text,
                                    });
    }
    return text;
}

void renderNetworkSection(RenderContext& ctx)
{
    const auto& theme = UI::Theme::get();
    const double nowSeconds = UI::Widgets::historyFrameNowSeconds(); // Shared with plotLineWithFill (see it)

    // Network content first, at its own natural (non-stretching) height; the disk grid renders
    // after it and fills whatever's left via ImGui::GetContentRegionAvail() (see
    // StorageSection::renderStorageSection) -- reversed from the disk-then-network order this
    // tab used before #823's grid work, which let the disk grid's now-space-filling behavior
    // greedily consume the whole tab and push the network chart/table below it off-screen.
    //
    // The charts share the tab's height like every other tab's (#959). With one disk that is just
    // the network chart and the disk chart. With several, the per-disk grid still takes whatever
    // is left, so it is not measured: it is reserved one share of the height, and the fill scope
    // closes before it renders. The network chart and the grid then split the tab between them --
    // but the grid always keeps at least its rows at their minimum height. One share alone let the
    // filling network chart (#1278) take height the grid's rows needed, and the tab scrolled with
    // eight disks in an 800x1400 region (#1370 review).
    const bool diskGrid = StorageSection::usesDiskGrid(ctx.storagePublication);
    {
        std::optional<UI::Widgets::FillPlotLayout> fill;
        if (ctx.fillState != nullptr)
        {
            // Measured at the width the grid will be drawn at: this tab's content region.
            const float gridMinimum =
                diskGrid ? StorageSection::diskGridMinimumHeight(ctx.storagePublication, ImGui::GetContentRegionAvail().x) : 0.0F;
            fill.emplace(*ctx.fillState, diskGrid ? 1U : 0U, gridMinimum);
            ctx.fill = &*fill;
        }
        // The network chart and the one-disk chart below it share their plot edges (#1206), as their
        // cards and NowBar columns do, so the two time axes and bars line up (#1937). The per-disk
        // grid renders after this scope: its cells are not part of the stack.
        const UI::Widgets::AlignedChartStack alignedCharts("##NetworkTabCharts");

        if (ctx.systemPublication == nullptr || !ctx.hasNetworkCounters)
        {
            // A band, not the whole pane: the disk section still follows it (#1210).
            UI::Widgets::renderEmptyStateBand(ICON_FA_NETWORK_WIRED "  Network monitoring is not available",
                                              "TaskSmack cannot read network counters on this system.");
        }
        else
        {
            renderNetworkChartAndTable(ctx, theme, nowSeconds);
        }

        // No rule between the sections: each is a card (#1587).
        if (!diskGrid)
        {
            renderDiskIOSection(ctx);
        }
        ctx.fill = nullptr;
    }
    if (diskGrid)
    {
        renderDiskIOSection(ctx);
    }
}

} // namespace App::NetworkSection
