#pragma once

#include "App/Panels/NetInterfaceUtils.h"
#include "App/Panels/StorageSection.h"
#include "Domain/SensorHomes.h"
#include "Domain/StorageModel.h"
#include "Domain/SystemModel.h"
#include "Domain/SystemSnapshot.h"
#include "UI/FillPlotLayout.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace App::NetworkSection
{

/// What the Network tab keeps from frame to frame, so that drawing it allocates nothing once warmed up
/// (#1171): the strings and lists built from a publication, rebuilt only when it -- or whatever else
/// each depends on -- changes, rather than every frame. Owned by the panel. UI thread only.
struct FrameCache
{
    /// The publication everything below was built from.
    const Domain::SystemPublication* publication = nullptr;
    std::uint64_t version = 0;

    /// The interface selector's entries (NetInterfaceUtils::interfaceSelectorLabels()), and the
    /// widest of them at dropdownFontSize.
    std::vector<std::string> interfaceNames;
    float dropdownFontSize = -1.0F;
    float dropdownTextWidth = 0.0F;

    /// The selected interface's series labels, "<name> Sent" and "<name> Received", and the chart
    /// title naming it when its history is unavailable, built for labelsName: keyed on the display name
    /// the labels are made from (and the width it was fitted to), not the selection index, so a selection that changes this frame or an
    /// index that now names another interface can't keep stale labels.
    bool labelsBuilt = false;
    std::string labelsName;
    /// The width the interface name was fitted to (seriesNameBudget()); a resize or font change refits it.
    float labelsBudget = -1.0F;
    std::string interfaceSentLabel;
    std::string interfaceRecvLabel;
    std::string unavailableTitle;

    /// The selected interface's "Link: 10 Gbit/s" text, built for linkTextMbps (0: not built).
    std::uint64_t linkTextMbps = 0;
    std::string linkText;

    /// The Interface Status table's rows (NetInterfaceUtils::getInterfaceStatusRows()) and hidden
    /// count, for rowsShowAll and rowsSeenTraffic interfaces seen moving traffic (a set that only grows).
    bool rowsValid = false;
    bool rowsShowAll = false;
    std::size_t rowsSeenTraffic = 0;
    std::vector<Domain::SystemSnapshot::InterfaceSnapshot> statusRows;
    std::size_t hiddenCount = 0;

    /// Each status row's formatted text, built with statusRows (same order), so the table formats
    /// nothing per frame: the link speed ("10 Gbit/s", empty when unknown) and the Sent/Received
    /// cells (#1375).
    struct StatusRowText
    {
        NetInterfaceUtils::InterfaceType type = NetInterfaceUtils::InterfaceType::Other; ///< The Type column's icon (#2568)
        std::string speed;
        NetInterfaceUtils::RateCell sent;
        NetInterfaceUtils::RateCell received;
    };
    std::vector<StatusRowText> statusRowText;
};

/// The Interface Status card as its Copy button copies it (#4033): the column names, then a line per interface
/// listed, with its type in words.
[[nodiscard]] std::string interfaceStatusText(const FrameCache& cache);

/// Context struct containing all state needed to render network/disk sections.
/// This allows the render functions to be extracted from SystemMetricsPanel
/// without requiring access to private members.
struct RenderContext
{
    // Models (non-owning pointers)
    const Domain::SystemPublication* systemPublication = nullptr;
    const Domain::StoragePublication* storagePublication = nullptr;
    // Generation of the network histories charted, those of `systemPublication`
    // (UI::Widgets::nextChartDataGeneration()), so the charts keep their reduced points until it changes
    // (HistoryChartConfig::dataGeneration, #1139). 0: none.
    std::uint64_t chartDataGeneration = 0;
    // The same for the disk histories, those of `storagePublication`: each source has its own, so a
    // storage publication leaves the network charts' caches alone and a system one the disk charts' (#843).
    std::uint64_t storageChartDataGeneration = 0;
    bool hasNetworkCounters = false;

    // History configuration
    double maxHistorySeconds = 300.0;
    float lastDeltaSeconds = 0.0F;

    // Refresh interval for smoothing alpha calculation
    std::chrono::milliseconds refreshInterval{1000};

    // Smoothed values for disk I/O (passed by reference so we can update them)
    double* smoothedDiskReadBytesPerSec = nullptr;
    double* smoothedDiskWriteBytesPerSec = nullptr;
    bool* smoothedDiskInitialized = nullptr;
    std::unordered_map<std::string, StorageSection::SmoothedDiskRates>* smoothedPerDisk = nullptr;

    // Smoothed values for network (passed by reference so we can update them)
    double* smoothedNetSentBytesPerSec = nullptr;
    double* smoothedNetRecvBytesPerSec = nullptr;
    bool* smoothedNetInitialized = nullptr;

    // Name of the selected network interface (empty = "Total" / all interfaces combined)
    std::string* selectedNetworkInterface = nullptr;

    // Interface Status table: "Show all" toggle (per session, not saved) and the interfaces seen moving
    // traffic this session, which stay listed while down (#1211). Null: defaults, nothing remembered.
    bool* showAllInterfaces = nullptr;
    NetInterfaceUtils::InterfaceNameSet* interfacesWithTraffic = nullptr;

    // The tab's chart-height measurements from the previous frame (#959). Null keeps the fixed
    // default height for every chart.
    UI::Widgets::PlotFillState* fillState = nullptr;

    // Set by renderNetworkSection() while the tab's fill scope is open; not for callers.
    UI::Widgets::FillPlotLayout* fill = nullptr;

    // Kept across frames by the caller so drawing allocates nothing (#1171). Null: a fresh one for the
    // frame, which draws the same but rebuilds everything.
    FrameCache* cache = nullptr;

    // The disks' temperatures (#4876), drawn on the disk charts; null before the first sensor read.
    const Domain::SensorHomes* sensorHomes = nullptr;
    std::uint64_t sensorDataGeneration = 0;
};

/// Render the Disk I/O section with history chart.
/// @param ctx Render context containing models and smoothed values
void renderDiskIOSection(const RenderContext& ctx);

/// Render the Network section with interface selector and throughput charts.
/// @param ctx Render context containing models and smoothed values
void renderNetworkSection(RenderContext& ctx);

} // namespace App::NetworkSection
