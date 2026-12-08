#include "GpuSection.h"

#include "App/Panels/SensorText.h"
#include "Domain/GPUModel.h"
#include "Domain/GPUSnapshot.h"
#include "Domain/SensorHomes.h"
#include "Platform/GPUTypes.h"
#include "Platform/ISystemInfoProbe.h"
#include "UI/Card.h"
#include "UI/ChartWidgets.h"
#include "UI/ChromeWidgets.h"
#include "UI/EmptyState.h"
#include "UI/FillPlotLayout.h"
#include "UI/Format.h"
#include "UI/IconsFontAwesome6.h"
#include "UI/InlineText.h"
#include "UI/RateAxis.h"
#include "UI/Theme.h"

#include <imgui.h>
#include <implot.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <format>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace App::GpuSection
{

namespace
{

using UI::Widgets::computeAlpha;
using UI::Widgets::frameTimeAxis;
using UI::Widgets::HISTORY_PLOT_HEIGHT_DEFAULT;
using UI::Widgets::hoveredIndexFromPlotX;
using UI::Widgets::initializeOrSmooth;
using UI::Widgets::makeTimeAxisConfig;
using UI::Widgets::NowBar;
using UI::Widgets::NowBarList;
using UI::Widgets::plotSeries;
using UI::Widgets::renderHistoryWithNowBars;
using UI::Widgets::SeriesRole;
using UI::Widgets::seriesStyle;
using UI::Widgets::tailAlignedSpan;

// One label per series, shared by its value-strip entry, tooltip row and NowBar (#1008). The bars and
// tooltips used to say "GPU Utilization", "GPU Temperature", "GPU Fan Speed" for series the legend
// called "Utilization", "Temp (% of 100°C)" and "Fan". Clock, temperature and power are drawn on the
// percent axis as a percentage of a scale, and their one label names it -- "Temperature (% of 100°C)"
// -- while their values are readings in their own unit (#1205): with the scale only in a hover tooltip,
// nothing on screen said what the axis meant for them. Those labels are built in GpuSection.h.
constexpr const char* UTIL_LABEL = "Utilization";
constexpr const char* MEMORY_LABEL = "Memory";
// The NPU tab's memory series, named for the memory an accelerator's figures count (#1799)
constexpr const char* SHARED_MEMORY_LABEL = "Shared Memory";
constexpr const char* DEDICATED_MEMORY_LABEL = "Dedicated Memory";
constexpr const char* ENCODER_LABEL = "Encoder";
constexpr const char* DECODER_LABEL = "Decoder";
constexpr const char* FAN_LABEL = "Fan";

/// The temperature series' label (gpuTemperatureSeriesLabel()). Its scale is fixed, so it is built once.
[[nodiscard]] const std::string& temperatureLabel()
{
    static const std::string label = gpuTemperatureSeriesLabel();
    return label;
}

/// "1850 MHz (93%)": a reading in its own unit and the percentage of @p scale it is drawn at, for a
/// series whose label names the scale (#1205).
[[nodiscard]] std::string readingWithPercent(std::string (*format)(double), double reading, double scale)
{
    return std::format("{} ({})", format(reading), UI::Format::formatPercent((reading / scale) * 100.0));
}

/// Pushes one GPU's ImGui ID for the scope, popping it on every path out, early continues
/// included. Keyed by the GPU's id rather than its position, so a GPU missing from a read does not
/// hand its header and chart state to the GPU after it (#1163).
class ScopedGpuId
{
  public:
    explicit ScopedGpuId(std::string_view gpuId)
    {
        ImGui::PushID(gpuId.data(), gpuId.data() + gpuId.size());
    }
    ~ScopedGpuId()
    {
        ImGui::PopID();
    }
    ScopedGpuId(const ScopedGpuId&) = delete;
    ScopedGpuId& operator=(const ScopedGpuId&) = delete;
    ScopedGpuId(ScopedGpuId&&) = delete;
    ScopedGpuId& operator=(ScopedGpuId&&) = delete;
};

/// The metrics a GPU does not report, named for renderUnavailableMetricsNote(). Held in place: the
/// names are constants, and the list is built every frame (#1171).
class UnavailableMetrics
{
  public:
    void add(std::string_view metric) noexcept
    {
        if (m_Count < m_Names.size())
        {
            m_Names[m_Count++] = metric;
        }
    }

    [[nodiscard]] std::span<const std::string_view> names() const noexcept
    {
        return {m_Names.data(), m_Count};
    }

  private:
    std::array<std::string_view, 3> m_Names{};
    std::size_t m_Count = 0;
};

/// Render a "Note: This system does not report GPU X, Y or Z" line in muted text. Composed in a stack
/// buffer rather than a std::string, since it is drawn every frame (#1171).
void renderUnavailableMetricsNote(std::span<const std::string_view> unavailable, ImVec4 textColor)
{
    if (unavailable.empty())
    {
        return;
    }
    std::array<char, 160> noteText{};
    auto* out =
        std::format_to_n(noteText.data(), static_cast<std::ptrdiff_t>(noteText.size() - 1), "Note: This system does not report GPU ").out;
    for (std::size_t i = 0; i < unavailable.size(); ++i)
    {
        const std::ptrdiff_t room = static_cast<std::ptrdiff_t>(noteText.size() - 1) - (out - noteText.data());
        std::string_view separator;
        if (i > 0)
        {
            separator = (i == unavailable.size() - 1) ? " or " : ", ";
        }
        out = std::format_to_n(out, room, "{}{}", separator, unavailable[i]).out;
    }
    ImGui::TextColored(textColor, "%s", noteText.data());
}

#ifdef _WIN32
constexpr bool LINUX_BUILD = false;
#else
constexpr bool LINUX_BUILD = true;
#endif

/// Under a GPU's core chart (#4876, #4892): its own hwmon sensors, by label and value, where the sensor sampler
/// placed any on it; and, for a GPU with no thermal chart at all, which it reports none of and why.
void renderGpuSensorNotes(const Platform::GPUInfo* info,
                          const Platform::GPUCapabilities& caps,
                          const Domain::SensorHomes* homes,
                          const UI::Theme& theme)
{
    // What the GPU's own hwmon chip reports, so the note below doesn't deny a reading listed here.
    bool hwmonTemperature = false;
    bool hwmonPower = false;
    bool hwmonFan = false;
    if (const std::vector<Domain::HomedSensor>* sensors = gpuSensors(homes, info); sensors != nullptr && !sensors->empty())
    {
        const std::string line = SensorOverlay::summaryLine(*sensors);
        ImGui::TextColored(
            theme.scheme().textMuted, ICON_FA_TEMPERATURE_HALF "  %s: %s", sensors->front().deviceName.c_str(), line.c_str());
        for (const Domain::HomedSensor& sensor : *sensors)
        {
            hwmonTemperature = hwmonTemperature || sensor.reading.kind == Platform::SensorKind::Temperature;
            hwmonPower = hwmonPower || sensor.reading.kind == Platform::SensorKind::Power;
            hwmonFan = hwmonFan || sensor.reading.kind == Platform::SensorKind::Fan;
        }
    }
    if (caps.hasTemperature || caps.hasPowerMetrics || caps.hasFanSpeed)
    {
        return; // the Thermal & Power chart says which of them it lacks
    }
    UnavailableMetrics missing;
    if (!hwmonTemperature)
    {
        missing.add("temperature");
    }
    if (!hwmonPower)
    {
        missing.add("power draw");
    }
    if (!hwmonFan)
    {
        missing.add("fan speed");
    }
    if (missing.names().empty())
    {
        return;
    }
    renderUnavailableMetricsNote(missing.names(), theme.scheme().textMuted);
    if (hwmonTemperature || hwmonPower || hwmonFan)
    {
        return; // the reason is for a GPU that reports none of them
    }
    if (const std::string_view reason =
            noThermalSensorsReason(info, LINUX_BUILD, homes != nullptr && Domain::cpuTemperature(*homes) != nullptr);
        !reason.empty())
    {
        ImGui::PushTextWrapPos(0.0F);
        ImGui::TextColored(theme.scheme().textMuted, "%.*s", static_cast<int>(reason.size()), reason.data());
        ImGui::PopTextWrapPos();
    }
}

/// After the GPUs (#4876): a GPU's hwmon sensors that match no GPU listed (one no GPU probe reads, such as
/// nouveau's), so they aren't lost from both this tab and the System tab.
void renderUnmatchedGpuSensors(std::span<const GpuDrawEntry> drawList, const Domain::SensorHomes* homes, const UI::Theme& theme)
{
    if (homes == nullptr)
    {
        return;
    }
    for (const auto& [pciAddress, sensors] : homes->gpus)
    {
        const bool matched = std::ranges::any_of(drawList,
                                                 [&pciAddress](const GpuDrawEntry& entry)
                                                 { return entry.info != nullptr && Domain::isGpuAt(*entry.info, pciAddress); });
        if (matched || sensors.empty())
        {
            continue;
        }
        const std::string line = SensorOverlay::summaryLine(sensors);
        ImGui::TextColored(theme.scheme().textMuted,
                           ICON_FA_TEMPERATURE_HALF "  %s (%s): %s",
                           sensors.front().deviceName.c_str(),
                           pciAddress.c_str(),
                           line.c_str());
    }
}

/// An NPU's or compute accelerator's header label (#1799), from its enumeration entry where it has one.
[[nodiscard]] std::string acceleratorEntryHeaderLabel(const GpuDrawEntry& entry)
{
    const bool suspended = (entry.snapshot != nullptr) && entry.snapshot->suspended;
    if (entry.info != nullptr)
    {
        return acceleratorHeaderLabel(ICON_FA_BRAIN, entry.info->name, entry.info->kind, suspended);
    }
    if (entry.snapshot != nullptr)
    {
        return acceleratorHeaderLabel(ICON_FA_BRAIN, entry.snapshot->name, entry.snapshot->kind, suspended);
    }
    // deviceDrawList() never makes an entry with neither; named by its id if one ever has
    return acceleratorHeaderLabel(ICON_FA_BRAIN, entry.gpuId, Platform::DeviceKind::Npu, false);
}

/// The memory series' label (#1799): the GPU tab's "Memory", or for an accelerator the memory it
/// counts, shared or dedicated.
[[nodiscard]] const char* memorySeriesLabel(bool accelerators, bool memoryIsShared) noexcept
{
    if (!accelerators)
    {
        return MEMORY_LABEL;
    }
    return memoryIsShared ? SHARED_MEMORY_LABEL : DEDICATED_MEMORY_LABEL;
}

/// Rebuilds @p cache's per-entry strings when @p publication is not the one they were built from:
/// for the NPU tab (@p accelerators) its header labels and detail lines (#1799).
void refreshEntryLabels(FrameCache& cache, const Domain::GPUPublication& publication, bool accelerators)
{
    // Every per-entry vector must be complete: an exception part-way through a rebuild (caught by the
    // render loop) can leave them different lengths, and they are indexed per entry below.
    if (cache.labelsPublication == &publication && cache.labelsVersion == publication.version &&
        cache.headerLabels.size() == cache.drawList.size() && cache.detailTexts.size() == cache.drawList.size() &&
        cache.coreLayoutIds.size() == cache.drawList.size() && cache.thermalLayoutIds.size() == cache.drawList.size())
    {
        return;
    }
    cache.labelsPublication = &publication;
    cache.labelsVersion = publication.version;
    cache.headerLabels.clear();
    cache.detailTexts.clear();
    cache.coreLayoutIds.clear();
    cache.thermalLayoutIds.clear();
    for (const GpuDrawEntry& entry : cache.drawList)
    {
        cache.detailTexts.push_back(
            (accelerators && entry.info != nullptr)
                ? acceleratorDetailsText(*entry.info, entry.snapshot != nullptr ? entry.snapshot->memoryInUseBytes : std::nullopt)
                : std::string{});
        if (accelerators)
        {
            cache.headerLabels.push_back(acceleratorEntryHeaderLabel(entry));
        }
        else if (entry.snapshot == nullptr)
        {
            // Enumerated, but this read returned nothing for it. Same ###gpuHeader id as a GPU with a
            // reading, so its collapse state survives the gap.
            cache.headerLabels.push_back(gpuHeaderLabel(ICON_FA_MICROCHIP, entry.info->name, entry.info->isIntegrated, 0, false));
        }
        else
        {
            const auto& snap = *entry.snapshot;
            const std::string_view name = (entry.info != nullptr) ? std::string_view{entry.info->name} : std::string_view{snap.name};
            const bool isIntegrated = (entry.info != nullptr) ? entry.info->isIntegrated : snap.isIntegrated;
            // Discrete: VRAM amount after the name, labelled "Discrete". Integrated: no VRAM amount
            // (it shares system RAM), labelled "Shared Memory". A GPU the probe is leaving asleep is
            // labelled so (#1117).
            cache.headerLabels.push_back(gpuHeaderLabel(ICON_FA_MICROCHIP, name, isIntegrated, snap.memoryTotalBytes, snap.suspended));
        }
        cache.coreLayoutIds.push_back(std::format("GPUCoreLayout{}", entry.gpuId));
        cache.thermalLayoutIds.push_back(std::format("GPUThermalLayout{}", entry.gpuId));
    }
}

} // namespace

void updateSmoothedGPU(const std::string& gpuId, const Domain::GPUSnapshot& snap, const RenderContext& ctx)
{
    if (ctx.smoothedGPUs == nullptr)
    {
        return;
    }

    const double alpha = computeAlpha(ctx.lastDeltaSeconds, ctx.refreshInterval);

    auto& smoothed = (*ctx.smoothedGPUs)[gpuId];
    // A field this sample couldn't read keeps its last value and is marked uninitialized (its bar
    // shows N/A); the next reading starts afresh rather than easing from it (#1111).
    const auto smoothReading = [alpha](double& value, bool& valueInitialized, bool available, double reading)
    {
        if (available)
        {
            value = initializeOrSmooth(value, reading, alpha, valueInitialized);
        }
        valueInitialized = available;
    };
    smoothReading(smoothed.utilizationPercent, smoothed.utilizationInitialized, snap.utilizationAvailable, snap.utilizationPercent);
    smoothReading(smoothed.memoryPercent, smoothed.memoryInitialized, snap.memoryAvailable, snap.memoryUsedPercent);
    smoothReading(
        smoothed.temperatureC, smoothed.temperatureInitialized, snap.temperatureAvailable, static_cast<double>(snap.temperatureC));
    smoothReading(smoothed.powerWatts, smoothed.powerInitialized, snap.powerAvailable, snap.powerDrawWatts);
    smoothReading(smoothed.encoderPercent, smoothed.encoderInitialized, snap.encoderAvailable, snap.encoderUtilPercent);
    smoothReading(smoothed.decoderPercent, smoothed.decoderInitialized, snap.decoderAvailable, snap.decoderUtilPercent);
    // A read 0 MHz is a power-gated engine, shown as "0 MHz"; only an unread clock is N/A (#3421).
    smoothReading(smoothed.clockMHz, smoothed.clockInitialized, snap.gpuClockAvailable, static_cast<double>(snap.gpuClockMHz));
    if (snap.fanSpeedAvailable)
    {
        smoothed.fanPercent =
            initializeOrSmooth(smoothed.fanPercent, static_cast<double>(snap.fanSpeedPercent), alpha, smoothed.fanInitialized);
        smoothed.fanInitialized = true;
    }
    else
    {
        smoothed.fanInitialized = false;
    }
    smoothed.initialized = true;
}

void renderGpuSection(RenderContext& ctx)
{
    // The NPU tab draws the publication's NPUs and compute accelerators with this same code (#1799).
    const bool accelerators = ctx.devices == DeviceSet::Accelerators;
    std::span<const Platform::GPUInfo> deviceInfos;
    std::span<const Domain::GPUSnapshot> deviceSnapshots;
    if (ctx.publication != nullptr)
    {
        deviceInfos = accelerators ? ctx.publication->acceleratorInfo : ctx.publication->gpuInfo;
        deviceSnapshots = accelerators ? ctx.publication->acceleratorSnapshots : ctx.publication->snapshots;
    }
    const EmptyReason emptyReason = classifyEmptyState(ctx.publication != nullptr,
                                                       (ctx.publication != nullptr) && ctx.publication->gpuInfoKnown,
                                                       deviceInfos.size(),
                                                       deviceSnapshots.size());
    if (accelerators && (emptyReason == EmptyReason::Unavailable || emptyReason == EmptyReason::NoDevices))
    {
        // The machine view shows the NPU tab only once there is one (showAcceleratorTab()).
        UI::Widgets::renderEmptyState(ICON_FA_BRAIN "  No NPU detected", "No NPU or other compute accelerator was found.");
        return;
    }
    switch (emptyReason)
    {
    case EmptyReason::Unavailable:
        UI::Widgets::renderEmptyState(ICON_FA_TRIANGLE_EXCLAMATION "  GPU monitoring is not available",
                                      "TaskSmack could not read GPU data on this system.");
        renderUnmatchedGpuSensors({}, ctx.sensorHomes, UI::Theme::get()); // a GPU chip's sensors still show (#4876)
        return;
    case EmptyReason::NoDevices:
        // Not an error and not transient: the probe ran and reported no device. Saying so, and that
        // it is expected where it usually happens, is what distinguishes this from a failed tab.
        UI::Widgets::renderEmptyState(ICON_FA_MICROCHIP "  No GPU detected",
                                      "No GPU device was found. This is expected in most virtual machines and under WSL2, "
                                      "where no GPU device is exposed to the system.");
        renderUnmatchedGpuSensors({}, ctx.sensorHomes, UI::Theme::get()); // e.g. nouveau's, which no GPU probe reads (#4876)
        return;
    case EmptyReason::NoReadings:
    {
        // Every known GPU missed this read. Say so, but keep drawing the list below: each GPU keeps
        // its slot and collapse state with "No reading" rather than the whole tab collapsing into an
        // empty state for one missed sample (#1163).
        const std::size_t deviceCount = deviceInfos.size();
        std::array<char, 96> detail{};
        std::format_to_n(detail.data(),
                         static_cast<std::ptrdiff_t>(detail.size() - 1),
                         "{} {}{} detected, but the latest reading returned no data.",
                         deviceCount,
                         accelerators ? "NPU" : "GPU",
                         deviceCount == 1 ? " was" : "s were");
        ImGui::TextDisabled("%s", detail.data());
        break;
    }
    case EmptyReason::None:
        break;
    }

    // Kept by the panel across frames, so the draw list, scratch buffers and labels are reused (#1171).
    FrameCache frameLocalCache;
    FrameCache& cache = (ctx.cache != nullptr) ? *ctx.cache : frameLocalCache;
    // Enumeration order, each GPU looked up by id, so a GPU missing from this read keeps its slot (#1163).
    // Rebuilt every frame, into the cache's storage: its entries point into this publication.
    deviceDrawList(deviceInfos, deviceSnapshots, cache.drawList);
    const std::vector<GpuDrawEntry>& drawList = cache.drawList;
    refreshEntryLabels(cache, *ctx.publication, accelerators);
    const auto& probeCaps = ctx.publication->capabilities;
    auto& theme = UI::Theme::get();

    const double nowSeconds = UI::Widgets::historyFrameNowSeconds(); // Shared with plotLineWithFill (see it)

    if (accelerators)
    {
        ImGui::Text("NPU Monitoring (%zu device%s)", drawList.size(), drawList.size() == 1 ? "" : "s");
    }
    else
    {
        ImGui::Text("GPU Monitoring (%zu GPU%s)", drawList.size(), drawList.size() == 1 ? "" : "s");
    }
    ImGui::Spacing();

    // Update smoothed values for all the tab's devices
    std::size_t smoothIndex = 0;
    while (smoothIndex < deviceSnapshots.size())
    {
        const Domain::GPUSnapshot& snap = deviceSnapshots[smoothIndex];
        updateSmoothedGPU(snap.gpuId, snap, ctx);
        ++smoothIndex;
    }

    // Every chart on the tab, across all GPUs, gets the same share of its height.
    const float plotHeight = (ctx.fill != nullptr) ? ctx.fill->plotHeight() : HISTORY_PLOT_HEIGHT_DEFAULT;
    const auto countPlot = [&ctx]
    {
        if (ctx.fill != nullptr)
        {
            ctx.fill->addPlot();
        }
    };

    // Grow or shrink only when the GPU count does. Each entry rebuilds a label only when its scale
    // moves, and its scaled lines only for a new publication or scale (#843).
    cache.scaledLabels.resize(drawList.size());
    cache.percentSeries.resize(drawList.size());
    const char* const tempLabel = temperatureLabel().c_str();

    // Render each GPU
    for (std::size_t entryIndex = 0; entryIndex < drawList.size(); ++entryIndex)
    {
        const GpuDrawEntry& entry = drawList[entryIndex];
        // The GPU's whole body, header through charts, is under its own ID (#1163).
        const ScopedGpuId gpuIdScope(entry.gpuId);
        // Built once per publication (refreshEntryLabels()).
        const std::string& headerLabel = cache.headerLabels[entryIndex];

        if (entry.snapshot == nullptr)
        {
            // Enumerated, but this read returned nothing for it: keep its slot rather than drop it.
            if (ImGui::CollapsingHeader(headerLabel.c_str(), ImGuiTreeNodeFlags_DefaultOpen))
            {
                ImGui::Indent();
                ImGui::TextColored(theme.scheme().textMuted, "No reading");
                // Its hwmon sensors are sampled on their own, so they still show here, with their GPU (#4876).
                if (const std::vector<Domain::HomedSensor>* sensors = gpuSensors(ctx.sensorHomes, entry.info);
                    sensors != nullptr && !sensors->empty())
                {
                    const std::string line = SensorOverlay::summaryLine(*sensors);
                    ImGui::TextColored(
                        theme.scheme().textMuted, ICON_FA_TEMPERATURE_HALF "  %s: %s", sensors->front().deviceName.c_str(), line.c_str());
                }
                ImGui::Unindent();
                ImGui::Spacing();
            }
            continue;
        }

        const auto& snap = *entry.snapshot;
        const auto& smoothed = (*ctx.smoothedGPUs)[snap.gpuId];

        std::optional<Platform::GPUCapabilities> adapterSensors;
        if (entry.info != nullptr)
        {
            adapterSensors = entry.info->sensorCapabilities;
        }
        if (accelerators)
        {
            // An NPU or compute accelerator reports none of a GPU's sensors (#1799): never the probe's.
            adapterSensors = adapterSensors.value_or(Platform::GPUCapabilities{});
        }
        // What this GPU reports, not what the probe can report for some GPU (#1040).
        const Platform::GPUCapabilities caps = capabilitiesForGpu(probeCaps, adapterSensors);
        // An accelerator's memory series names the memory it counts, dedicated or shared (#1799).
        const char* const memoryLabel = memorySeriesLabel(accelerators, snap.memoryIsShared);

        // GPU header with collapsible section; its label is built in refreshEntryLabels().
        // Scoped by the adapter's stable id (gpuIdScope above), not its position. The label's
        // ###gpuHeader suffix keeps the id fixed as the label changes ("(Sleeping)", VRAM).
        const bool expanded = ImGui::CollapsingHeader(headerLabel.c_str(), ImGuiTreeNodeFlags_DefaultOpen);

        if (!expanded)
        {
            continue;
        }

        ImGui::Indent();

        // The NPU tab names each device's kind, vendor, driver and memory under its header (#1799).
        if (const std::string& details = cache.detailTexts[entryIndex]; !details.empty())
        {
            ImGui::TextColored(theme.scheme().textMuted, "%s", details.c_str());
        }

        // Get history data for this GPU
        const auto historyIt = ctx.publication->histories.find(snap.gpuId);
        if (historyIt == ctx.publication->histories.end())
        {
            ImGui::Unindent();
            continue;
        }
        const auto& history = historyIt->second;
        const auto& utilHist = history.utilization;
        const auto& memHist = history.memoryPercent;
        const auto& clockHist = history.gpuClock;
        const auto& encoderHist = history.encoder;
        const auto& decoderHist = history.decoder;
        const auto& tempHist = history.temperature;
        const auto& powerHist = history.power;
        const auto& fanHist = history.fanSpeed;

        // Per-GPU timestamps: one per refresh since this GPU was first seen, aligned with the
        // per-GPU history vectors. A refresh it was missing from has an entry too, whose values
        // are NaN, so the absence is drawn as a gap (#1146).
        const auto& perGpuTimestamps = history.timestamps;

        const size_t alignedCount = std::min({utilHist.size(), memHist.size(), perGpuTimestamps.size()});
        const auto utilData = tailAlignedSpan(utilHist, alignedCount).values;
        const auto memData = tailAlignedSpan(memHist, alignedCount).values;
        const auto clockData = tailAlignedSpan(clockHist, alignedCount).values;
        const auto encoderData = tailAlignedSpan(encoderHist, alignedCount).values;
        const auto decoderData = tailAlignedSpan(decoderHist, alignedCount).values;
        const auto tempData = tailAlignedSpan(tempHist, alignedCount).values;
        const auto powerData = tailAlignedSpan(powerHist, alignedCount).values;
        const auto fanData = tailAlignedSpan(fanHist, alignedCount).values;
        const auto memUsedBytesData = tailAlignedSpan(history.memoryUsedBytes, alignedCount).values;
        const auto memTotalBytesData = tailAlignedSpan(history.memoryTotalBytes, alignedCount).values;

        const auto timeData = frameTimeAxis(perGpuTimestamps, alignedCount, nowSeconds);

        // The x axis is the configured history window ending at now, like every other history chart.
        // The data is placed on it by this GPU's own timestamps (timeData above): a refresh the GPU was
        // missing from has a (gap) entry of its own, but the GPU's history can start later than
        // another's (a GPU first seen mid-run) or be pruned on its own.
        const auto axisConfig = makeTimeAxisConfig(ctx.maxHistorySeconds);

        // Only the clocks the window shows set the scale: not the trim anchor left of it (#1324). The
        // NowBar's smoothed clock counts too, so the bar never exceeds the scale while it eases down
        // from a peak that has left the window.
        // The window's largest clock is kept between frames (UI::Widgets::windowSeriesMax(), #843).
        const float maxClockMHz = gpuClockReferenceMHz(
            UI::Widgets::windowSeriesMax("##GPUClockReference", ctx.chartDataGeneration, timeData, axisConfig.xMin, clockData),
            snap.gpuClockMHz,
            UI::Widgets::currentIfAvailable(smoothed.clockInitialized, smoothed.clockMHz));
        // What 100 % means for the clock, temperature and power lines, named by their labels (#1205).
        const float clockScaleMHz = gpuClockScaleMHz(maxClockMHz);
        const GpuPowerScale powerScale = gpuPowerScale(snap.powerLimitWatts);
        GpuScaledLabels& scaledLabels = cache.scaledLabels[entryIndex];
        scaledLabels.update(clockScaleMHz, powerScale);
        const char* const clockLabel = scaledLabels.clock.c_str();
        const char* const powerLabel = scaledLabels.power.c_str();
        GpuPercentSeries& percentSeries = cache.percentSeries[entryIndex];

        // ========================================
        // Chart 1: Core + Video (all percentages)
        // Utilization, Memory, Clock, Encoder, Decoder
        // ========================================
        const auto gpuCorePlot = [&]
        {
            const UI::Widgets::HistoryChart chart(UI::Widgets::withDataGeneration(
                UI::Widgets::withHeight(UI::Widgets::percentHistoryConfig("##GPUCoreHistory", axisConfig.xMin, axisConfig.xMax),
                                        plotHeight),
                ctx.chartDataGeneration));
            if (chart.active())
            {
                UI::Widgets::drawCollectingHint(alignedCount); // The same "no data yet" state on every chart (#1013)
                if (!utilData.empty())
                {
                    plotSeries(UTIL_LABEL,
                               timeData.data(),
                               utilData.data(),
                               UI::Format::checkedCount(utilData.size()),
                               theme.scheme().gpuUtilization,
                               theme.scheme().gpuUtilizationFill,
                               seriesStyle(SeriesRole::Primary));
                }

                if (!memData.empty())
                {
                    plotSeries(memoryLabel,
                               timeData.data(),
                               memData.data(),
                               UI::Format::checkedCount(memData.size()),
                               theme.scheme().gpuMemory,
                               theme.scheme().gpuMemoryFill,
                               seriesStyle(SeriesRole::Secondary, 0));
                }

                // Plot clock as a percentage of gpuClockScaleMHz(): the window's peak, or the floor when
                // every clock is below it, rounded up to a step. Its label names that scale (#1205).
                if (caps.hasClockSpeeds && !clockData.empty())
                {
                    const std::span<const float> clockPercentData =
                        percentSeries.clock.percentOf(ctx.chartDataGeneration, clockData, clockScaleMHz);
                    const auto clockTimeData = tailAlignedSpan(timeData, clockPercentData.size());
                    plotSeries(clockLabel,
                               clockTimeData.values.data(),
                               clockPercentData.data(),
                               UI::Format::checkedCount(clockTimeData.values.size()),
                               theme.scheme().gpuClock,
                               theme.scheme().gpuClockFill,
                               seriesStyle(SeriesRole::Secondary, 1));
                }

                // Encoder utilization
                if (caps.hasEncoderDecoder && !encoderData.empty())
                {
                    const auto encoderTimeData = tailAlignedSpan(timeData, encoderData.size());
                    plotSeries(ENCODER_LABEL,
                               encoderTimeData.values.data(),
                               encoderData.data(),
                               UI::Format::checkedCount(encoderTimeData.values.size()),
                               theme.scheme().gpuEncoder,
                               std::nullopt,
                               seriesStyle(SeriesRole::Secondary, 2));
                }

                // Decoder utilization
                if (caps.hasEncoderDecoder && !decoderData.empty())
                {
                    const auto decoderTimeData = tailAlignedSpan(timeData, decoderData.size());
                    plotSeries(DECODER_LABEL,
                               decoderTimeData.values.data(),
                               decoderData.data(),
                               UI::Format::checkedCount(decoderTimeData.values.size()),
                               theme.scheme().gpuDecoder,
                               std::nullopt,
                               seriesStyle(SeriesRole::Secondary, 3));
                }

                // Tooltip on hover
                if (ImPlot::IsPlotHovered() && !timeData.empty())
                {
                    const ImPlotPoint mouse = ImPlot::GetPlotMousePos();
                    if (const auto idxVal = hoveredIndexFromPlotX(timeData, mouse.x))
                    {
                        // perGpuTimestamps and the GPU history are always the same length and aligned
                        // sample-for-sample, so *idxVal maps directly to the correct history entry.
                        std::vector<UI::Widgets::TooltipRow> rows;
                        if (*idxVal < utilData.size())
                        {
                            rows.push_back({
                                .label = UTIL_LABEL,
                                .color = theme.scheme().gpuUtilization,
                                .value = UI::Format::formatPercent(utilData[*idxVal]),
                            });
                        }
                        if (*idxVal < memData.size())
                        {
                            const auto pct = static_cast<double>(memData[*idxVal]);
                            const bool haveBytes =
                                *idxVal < memUsedBytesData.size() && *idxVal < memTotalBytesData.size() && memTotalBytesData[*idxVal] > 0;
                            rows.push_back({
                                .label = memoryLabel,
                                .color = theme.scheme().gpuMemory,
                                .value = haveBytes ? UI::Format::bytesUsedTotalPercentCompact(
                                                         memUsedBytesData[*idxVal], memTotalBytesData[*idxVal], pct)
                                                   : UI::Format::formatPercent(pct),
                            });
                        }
                        // A series that may be shorter than the time axis (it ends at the same newest
                        // sample): its value at the hovered index, if it has one there.
                        const auto valueAt = [&](std::span<const float> series)
                        {
                            return UI::Widgets::tailAlignedSampleAt(
                                series, UI::Widgets::tailAlignedOffset(timeData.size(), series.size()), *idxVal);
                        };
                        if (caps.hasClockSpeeds && !clockData.empty())
                        {
                            if (const auto clockMHz = valueAt(clockData))
                            {
                                rows.push_back({
                                    .label = clockLabel,
                                    .color = theme.scheme().gpuClock,
                                    .value = UI::Widgets::formatSampleOrNA(*clockMHz,
                                                                           [clockScaleMHz](double mhz)
                                                                           {
                                                                               return readingWithPercent(
                                                                                   &UI::Format::formatMegahertz,
                                                                                   mhz,
                                                                                   static_cast<double>(clockScaleMHz));
                                                                           }),
                                });
                            }
                        }
                        if (caps.hasEncoderDecoder && !encoderData.empty())
                        {
                            if (const auto encoder = valueAt(encoderData))
                            {
                                rows.push_back({
                                    .label = ENCODER_LABEL,
                                    .color = theme.scheme().gpuEncoder,
                                    .value = UI::Format::formatPercent(*encoder),
                                });
                            }
                        }
                        if (caps.hasEncoderDecoder && !decoderData.empty())
                        {
                            if (const auto decoder = valueAt(decoderData))
                            {
                                rows.push_back({
                                    .label = DECODER_LABEL,
                                    .color = theme.scheme().gpuDecoder,
                                    .value = UI::Format::formatPercent(*decoder),
                                });
                            }
                        }
                        UI::Widgets::renderHistoryTooltip(timeData[*idxVal], rows);
                    }
                }
            }
        };

        // Build now bars for chart 1: utilization, memory, clock, encoder, decoder
        // A bar for a reading this sample couldn't take: N/A in muted text, as the line has a gap,
        // rather than a real-looking 0 (#1111), and drawn hatched rather than as a zero bar (#1935).
        const auto unavailableBar = [&theme](const char* label)
        {
            return NowBar{
                .valueText = "N/A",
                .label = label,
                .tooltipText = UI::InlineText::format("{}: unavailable this sample", label),
                .value01 = 0.0,
                .color = theme.scheme().textMuted,
                .marker = ImPlotMarker_None,
                .available = false,
            };
        };
        NowBarList gpuCoreBars;
        gpuCoreBars.push_back(smoothed.utilizationInitialized ? NowBar{.valueText = UI::Format::formatPercent(smoothed.utilizationPercent),
                                                                       .label = UTIL_LABEL,
                                                                       .tooltipText = {},
                                                                       .value01 = UI::Format::percent01(smoothed.utilizationPercent),
                                                                       .color = theme.scheme().gpuUtilization,}
                                                              : unavailableBar(UTIL_LABEL));
        if (!smoothed.memoryInitialized)
        {
            gpuCoreBars.push_back(unavailableBar(memoryLabel));
        }
        else if (snap.memoryTotalBytes > 0)
        {
            // Use the snapshot's own computed percent and raw byte values so the percent
            // and byte figures always come from the same sample and cannot show an
            // impossible combination (e.g. 50% with 8 GiB / 8 GiB).
            gpuCoreBars.push_back({
                .valueText = UI::Format::formatPercent(smoothed.memoryPercent),
                .label = memoryLabel,
                .tooltipText = UI::InlineText::format("{}: {} ({} / {})",
                                                      memoryLabel,
                                                      UI::Format::formatPercent(snap.memoryUsedPercent),
                                                      UI::Format::formatBytes(static_cast<double>(snap.memoryUsedBytes)),
                                                      UI::Format::formatBytes(static_cast<double>(snap.memoryTotalBytes))),
                .value01 = UI::Format::percent01(smoothed.memoryPercent),
                .color = theme.scheme().gpuMemory,
            });
        }
        else
        {
            gpuCoreBars.push_back({
                .valueText = UI::Format::formatPercent(smoothed.memoryPercent),
                .label = memoryLabel,
                .tooltipText = UI::Widgets::tooltipRowText(memoryLabel, UI::Format::formatPercent(smoothed.memoryPercent)),
                .value01 = UI::Format::percent01(smoothed.memoryPercent),
                .color = theme.scheme().gpuMemory,
            });
        }
        // Like the fan bar below: present whenever the clock line is, so an unread sample shows N/A
        // instead of removing the bar and shifting every bar after it (#995).
        if (caps.hasClockSpeeds)
        {
            // The label names the scale and the value is the clock in MHz, so the strip's
            // "Clock (% of 2100 MHz): 1850 MHz" needs no tooltip text of its own (#1205).
            const double clockPercent = (smoothed.clockMHz / static_cast<double>(clockScaleMHz)) * 100.0;
            gpuCoreBars.push_back(smoothed.clockInitialized ? NowBar{.valueText = UI::Format::formatMegahertz(smoothed.clockMHz),
                                                                     .label = clockLabel,
                                                                     .tooltipText = {},
                                                                     .value01 = UI::Format::percent01(clockPercent),
                                                                     .color = theme.scheme().gpuClock,}
                                                            : unavailableBar(clockLabel));
        }
        if (caps.hasEncoderDecoder)
        {
            gpuCoreBars.push_back(smoothed.encoderInitialized ? NowBar{.valueText = UI::Format::formatPercent(smoothed.encoderPercent),
                                                                       .label = ENCODER_LABEL,
                                                                       .tooltipText = {},
                                                                       .value01 = UI::Format::percent01(smoothed.encoderPercent),
                                                                       .color = theme.scheme().gpuEncoder,}
                                                              : unavailableBar(ENCODER_LABEL));
            gpuCoreBars.push_back(smoothed.decoderInitialized ? NowBar{.valueText = UI::Format::formatPercent(smoothed.decoderPercent),
                                                                       .label = DECODER_LABEL,
                                                                       .tooltipText = {},
                                                                       .value01 = UI::Format::percent01(smoothed.decoderPercent),
                                                                       .color = theme.scheme().gpuDecoder,}
                                                              : unavailableBar(DECODER_LABEL));
        }

        // Build thermal bars early so we can calculate max column count for alignment
        NowBarList gpuThermalBars;
        // Temperature and power are drawn as percentages of GPU_TEMPERATURE_SCALE_C and powerScale; their
        // labels name those scales, and their values are the readings in °C and W (#1205).
        const auto maxTempC = static_cast<float>(GPU_TEMPERATURE_SCALE_C);
        const auto maxPowerW = static_cast<float>(powerScale.watts);
        if (caps.hasTemperature)
        {
            const double tempPercent = (smoothed.temperatureC / GPU_TEMPERATURE_SCALE_C) * 100.0;
            gpuThermalBars.push_back(smoothed.temperatureInitialized ? NowBar{.valueText = UI::Format::formatCelsius(smoothed.temperatureC),
                                                                              .label = tempLabel,
                                                                              .tooltipText = {},
                                                                              .value01 = UI::Format::percent01(tempPercent),
                                                                              .color = theme.scheme().gpuTemperature,}
                                                                     : unavailableBar(tempLabel));
        }
        if (caps.hasPowerMetrics)
        {
            const double powerPercent = (smoothed.powerWatts / powerScale.watts) * 100.0;
            gpuThermalBars.push_back(smoothed.powerInitialized ? NowBar{.valueText = UI::Format::formatWatts(smoothed.powerWatts),
                                                                        .label = powerLabel,
                                                                        .tooltipText = {},
                                                                        .value01 = UI::Format::percent01(powerPercent),
                                                                        .color = theme.scheme().gpuPower,}
                                                               : unavailableBar(powerLabel));
        }
        // Keep pushing a bar (stable column count) whenever the capability is present, so the
        // now-bar layout doesn't jitter frame-to-frame as fanSpeedAvailable flips on a transient
        // per-poll read failure - but show "N/A" instead of a misleading "0%" for a sample that
        // failed to read the sensor (see fanSpeedAvailable's comment in GPUSnapshot.h).
        if (caps.hasFanSpeed)
        {
            gpuThermalBars.push_back(snap.fanSpeedAvailable ? NowBar{.valueText = UI::Format::formatPercent(smoothed.fanPercent),
                                                                     .label = FAN_LABEL,
                                                                     .tooltipText = {},
                                                                     .value01 = UI::Format::percent01(smoothed.fanPercent),
                                                                     .color = theme.scheme().gpuFan,}
                                                            : NowBar{.valueText = "N/A",
                                                                     .label = FAN_LABEL,
                                                                     .tooltipText = "Fan: unavailable this sample",
                                                                     .value01 = 0.0,
                                                                     .color = theme.scheme().textMuted,
                                                                     .marker = ImPlotMarker_None,
                                                                     .available = false,}); // hatched (#1935)
        }

        // Use max bar count across both charts for x-axis alignment
        const size_t gpuNowBarColumns = std::max(gpuCoreBars.size(), gpuThermalBars.size());

        // Each chart is a card with its heading inside, as CPU Cores' cells are (#1595); the note on what
        // this GPU can't report sits inside it too, so the card's measured chrome counts it.
        if (UI::Widgets::beginChartCard("##GpuCoreCard", plotHeight))
        {
            if (accelerators)
            {
                (void) UI::Widgets::sectionHeader(ICON_FA_BRAIN, "Utilization & Memory", {}, alignedCount);
            }
            else
            {
                (void) UI::Widgets::sectionHeader(ICON_FA_VIDEO, "GPU Core & Video", {}, alignedCount);
            }
            renderHistoryWithNowBars(
                cache.coreLayoutIds[entryIndex].c_str(), plotHeight, gpuCorePlot, gpuCoreBars, {.minBarColumns = gpuNowBarColumns});

            // Show notes for unavailable core metrics. An NPU has no clock or video engines to miss (#1799).
            UnavailableMetrics unavailableCoreNotes;
            if (!accelerators && !caps.hasClockSpeeds)
            {
                unavailableCoreNotes.add("clock speed");
            }
            if (!accelerators && !caps.hasEncoderDecoder)
            {
                unavailableCoreNotes.add("encoder/decoder utilization");
            }
            renderUnavailableMetricsNote(unavailableCoreNotes.names(), theme.scheme().textMuted);
            if (!accelerators)
            {
                renderGpuSensorNotes(entry.info, caps, ctx.sensorHomes, theme);
            }
        }
        UI::Widgets::endChartCard("##GpuCoreCard", plotHeight);
        countPlot();

        // ========================================
        // Chart 2: Thermal/Power (temp, power, fan)
        // These have different units, normalize to percentage for display
        // ========================================
        if (caps.hasTemperature || caps.hasPowerMetrics || caps.hasFanSpeed)
        {
            // Note: maxTempC and maxPowerW are defined above with the thermal bars
            // Note: Fan speed is already a percentage, no max needed for normalization - but
            // unlike temp/power it isn't clamped to 100 (see GPUModel::computeSnapshot), so a
            // reading above the chart's locked 0-100 range renders clipped at the top; an
            // unavailable sample is NaN (a gap in the line), not a misleading 0%.

            const auto gpuThermalPlot = [&]
            {
                const UI::Widgets::HistoryChart chart(UI::Widgets::withDataGeneration(
                    UI::Widgets::withHeight(UI::Widgets::percentHistoryConfig("##GPUThermalHistory", axisConfig.xMin, axisConfig.xMax),
                                            plotHeight),
                    ctx.chartDataGeneration));
                if (chart.active())
                {
                    UI::Widgets::drawCollectingHint(alignedCount); // The same "no data yet" state on every chart (#1013)
                    // Temperature (normalized to 0-100%)
                    if (caps.hasTemperature && !tempData.empty())
                    {
                        const std::span<const float> tempPercentData =
                            percentSeries.temperature.percentOf(ctx.chartDataGeneration, tempData, maxTempC);
                        const auto tempTimeData = tailAlignedSpan(timeData, tempPercentData.size());
                        plotSeries(tempLabel,
                                   tempTimeData.values.data(),
                                   tempPercentData.data(),
                                   UI::Format::checkedCount(tempTimeData.values.size()),
                                   theme.scheme().gpuTemperature,
                                   std::nullopt,
                                   seriesStyle(SeriesRole::Primary));
                    }

                    // Power (normalized to the GPU's limit, or an assumed one its label says is assumed)
                    if (caps.hasPowerMetrics && !powerData.empty())
                    {
                        const std::span<const float> powerPercentData =
                            percentSeries.power.percentOf(ctx.chartDataGeneration, powerData, maxPowerW);
                        const auto powerTimeData = tailAlignedSpan(timeData, powerPercentData.size());
                        plotSeries(powerLabel,
                                   powerTimeData.values.data(),
                                   powerPercentData.data(),
                                   UI::Format::checkedCount(powerTimeData.values.size()),
                                   theme.scheme().gpuPower,
                                   std::nullopt,
                                   seriesStyle(SeriesRole::Secondary, 0));
                    }

                    // Fan speed (already a percentage)
                    if (caps.hasFanSpeed && !fanData.empty())
                    {
                        const auto fanTimeData = tailAlignedSpan(timeData, fanData.size());
                        plotSeries(FAN_LABEL,
                                   fanTimeData.values.data(),
                                   fanData.data(),
                                   UI::Format::checkedCount(fanTimeData.values.size()),
                                   theme.scheme().gpuFan,
                                   std::nullopt,
                                   seriesStyle(SeriesRole::Secondary, 1));
                    }

                    // Tooltip on hover
                    if (ImPlot::IsPlotHovered() && !timeData.empty())
                    {
                        const ImPlotPoint mouse = ImPlot::GetPlotMousePos();
                        if (const auto idxVal = hoveredIndexFromPlotX(timeData, mouse.x))
                        {
                            const auto valueAt = [&](std::span<const float> series)
                            {
                                return UI::Widgets::tailAlignedSampleAt(
                                    series, UI::Widgets::tailAlignedOffset(timeData.size(), series.size()), *idxVal);
                            };
                            // "N/A" for a sample with no reading, such as while the GPU was missing (#1146).
                            // The reading is written by the value strip's own formatter, so the tooltip,
                            // the strip and the axis agree (#1202); the row's label names the scale the
                            // percentage is of (#1205).
                            const auto ofScale = [](double value, double scale, std::string (*format)(double))
                            {
                                return UI::Widgets::formatSampleOrNA(
                                    value, [&](double reading) { return readingWithPercent(format, reading, scale); });
                            };
                            std::vector<UI::Widgets::TooltipRow> rows;
                            if (caps.hasTemperature && !tempData.empty())
                            {
                                if (const auto temp = valueAt(tempData))
                                {
                                    rows.push_back({
                                        .label = tempLabel,
                                        .color = theme.scheme().gpuTemperature,
                                        .value = ofScale(*temp, GPU_TEMPERATURE_SCALE_C, &UI::Format::formatCelsius),
                                    });
                                }
                            }
                            if (caps.hasPowerMetrics && !powerData.empty())
                            {
                                if (const auto power = valueAt(powerData))
                                {
                                    rows.push_back({
                                        .label = powerLabel,
                                        .color = theme.scheme().gpuPower,
                                        .value = ofScale(*power, powerScale.watts, &UI::Format::formatWatts),
                                    });
                                }
                            }
                            if (caps.hasFanSpeed && !fanData.empty())
                            {
                                if (const auto fan = valueAt(fanData))
                                {
                                    // NaN marks a sample where the fan couldn't be read (see GPUModel::publish()).
                                    // formatPercent() takes the double as it is: fanSpeedPercent is left unclamped
                                    // (see GPUModel::computeSnapshot), and casting an out-of-range float to an
                                    // integer is undefined behaviour.
                                    rows.push_back({
                                        .label = FAN_LABEL,
                                        .color = std::isnan(*fan) ? theme.scheme().textMuted : theme.scheme().gpuFan,
                                        .value = UI::Format::formatPercent(*fan),
                                    });
                                }
                            }
                            UI::Widgets::renderHistoryTooltip(timeData[*idxVal], rows);
                        }
                    }
                }
            };

            // Thermal bars were already built above for alignment calculation, one for each capability
            // that brought this chart here, so there is always at least one. Rendered with the same
            // column count as the core chart for x-axis alignment.
            if (UI::Widgets::beginChartCard("##GpuThermalCard", plotHeight))
            {
                (void) UI::Widgets::sectionHeader(ICON_FA_TEMPERATURE_HALF, "Thermal & Power", {}, alignedCount);
                renderHistoryWithNowBars(cache.thermalLayoutIds[entryIndex].c_str(),
                                         plotHeight,
                                         gpuThermalPlot,
                                         gpuThermalBars,
                                         {.minBarColumns = gpuNowBarColumns});

                // Show notes for unavailable metrics
                UnavailableMetrics unavailableNotes;
                if (!caps.hasTemperature)
                {
                    unavailableNotes.add("temperature");
                }
                if (!caps.hasPowerMetrics)
                {
                    unavailableNotes.add("power draw");
                }
                if (!caps.hasFanSpeed)
                {
                    unavailableNotes.add("fan speed");
                }
                renderUnavailableMetricsNote(unavailableNotes.names(), theme.scheme().textMuted);
            }
            UI::Widgets::endChartCard("##GpuThermalCard", plotHeight);
            countPlot();
        }

        ImGui::Unindent();
        ImGui::Spacing();
    }

    if (!accelerators)
    {
        renderUnmatchedGpuSensors(drawList, ctx.sensorHomes, theme);
    }
}

} // namespace App::GpuSection
