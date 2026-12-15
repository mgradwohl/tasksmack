/// @file test_GpuSectionRender.cpp
/// @brief The System Metrics GPU tab (GpuSection, #1545), run headless against hand-built GPU
/// publications: its empty states, one chart pair per GPU, each sensor series drawn only when the GPU
/// reports it, a GPU missing from a read keeping its slot, the smoothing, and a chart's tooltip.

#include "App/Panels/GpuSection.h"
#include "Domain/GPUModel.h"
#include "Domain/GPUSnapshot.h"
#include "Domain/SamplingConfig.h"
#include "Domain/SensorHomes.h"
#include "Domain/SharedHistory.h"
#include "HatchVertices.h"
#include "Platform/GPUTypes.h"
#include "Platform/ISystemInfoProbe.h"
#include "UI/Theme.h"

#include <gtest/gtest.h>
#include <imgui.h>
#include <imgui_internal.h>
#include <implot.h>
#include <implot_internal.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace App
{
namespace
{

constexpr float GPU_DISPLAY_WIDTH = 1600.0F;
constexpr float GPU_DISPLAY_HEIGHT = 1200.0F;
constexpr std::size_t GPU_HISTORY_POINTS = 30;
constexpr std::chrono::milliseconds GPU_REFRESH{Domain::Sampling::REFRESH_INTERVAL_DEFAULT_MS};

using SeriesLabels = std::set<std::string>;

/// A published-history view that owns @p values, like SharedHistoryBuffer::view() hands out.
template<typename T> [[nodiscard]] Domain::HistoryView<T> gpuViewOf(std::vector<T> values)
{
    auto owner = std::make_shared<const std::vector<T>>(std::move(values));
    const std::span<const T> span(*owner);
    return Domain::HistoryView<T>(std::move(owner), span);
}

/// GPU_HISTORY_POINTS timestamps one second apart, the newest at now (historyFrameNowSeconds()'s clock).
[[nodiscard]] std::vector<double> gpuTimestampsToNow()
{
    const double now = std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
    std::vector<double> times;
    times.reserve(GPU_HISTORY_POINTS);
    for (std::size_t i = 0; i < GPU_HISTORY_POINTS; ++i)
    {
        times.push_back(now - static_cast<double>(GPU_HISTORY_POINTS - 1 - i));
    }
    return times;
}

template<typename T> [[nodiscard]] std::vector<T> gpuConstant(T value)
{
    return std::vector<T>(GPU_HISTORY_POINTS, value);
}

/// Every sensor a GPU can report, on.
[[nodiscard]] Platform::GPUCapabilities allSensors()
{
    Platform::GPUCapabilities caps;
    caps.hasTemperature = true;
    caps.hasPowerMetrics = true;
    caps.hasClockSpeeds = true;
    caps.hasFanSpeed = true;
    caps.hasEncoderDecoder = true;
    return caps;
}

/// One GPU's enumeration entry, latest snapshot and published history, every series populated.
void addGpu(Domain::GPUPublication& publication, const std::string& id, const std::string& name)
{
    Platform::GPUInfo info;
    info.id = id;
    info.name = name;
    info.vendor = "NVIDIA";
    publication.gpuInfo.push_back(info);

    Domain::GPUSnapshot snap;
    snap.gpuId = id;
    snap.name = name;
    snap.vendor = "NVIDIA";
    snap.utilizationPercent = 42.0;
    snap.memoryUsedPercent = 25.0;
    snap.memoryUsedBytes = std::uint64_t{2} << 30U;
    snap.memoryTotalBytes = std::uint64_t{8} << 30U;
    snap.temperatureC = 61;
    snap.powerDrawWatts = 120.0;
    snap.powerLimitWatts = 250.0;
    snap.gpuClockMHz = 1800;
    snap.encoderUtilPercent = 10.0;
    snap.decoderUtilPercent = 5.0;
    snap.fanSpeedPercent = 40;
    snap.fanSpeedAvailable = true;
    publication.snapshots.push_back(snap);

    Domain::GPUPublishedHistory history;
    history.timestamps = gpuViewOf(gpuTimestampsToNow());
    history.memoryUsedBytes = gpuViewOf(gpuConstant<std::uint64_t>(std::uint64_t{2} << 30U));
    history.memoryTotalBytes = gpuViewOf(gpuConstant<std::uint64_t>(std::uint64_t{8} << 30U));
    history.utilization = gpuViewOf(gpuConstant(42.0F));
    history.memoryPercent = gpuViewOf(gpuConstant(25.0F));
    history.gpuClock = gpuViewOf(gpuConstant(1800.0F));
    history.encoder = gpuViewOf(gpuConstant(10.0F));
    history.decoder = gpuViewOf(gpuConstant(5.0F));
    history.temperature = gpuViewOf(gpuConstant(61.0F));
    history.power = gpuViewOf(gpuConstant(120.0F));
    history.fanSpeed = gpuViewOf(gpuConstant(40.0F));
    publication.histories.emplace(id, std::move(history));
}

/// Whether @p labels has one that starts with @p prefix (the scaled labels name their scale).
[[nodiscard]] bool hasPrefix(const SeriesLabels& labels, std::string_view prefix)
{
    return std::ranges::any_of(labels, [prefix](const std::string& label) { return label.starts_with(prefix); });
}

class GpuSectionRenderTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        m_ImGui = ImGui::CreateContext();
        m_ImPlot = ImPlot::CreateContext();
        ImGuiIO& io = ImGui::GetIO();
        io.IniFilename = nullptr;
        io.LogFilename = nullptr;
        io.DisplaySize = ImVec2(GPU_DISPLAY_WIDTH, GPU_DISPLAY_HEIGHT);
        io.DeltaTime = 1.0F / 60.0F;
        io.BackendFlags |= ImGuiBackendFlags_RendererHasTextures;
        io.BackendFlags |= ImGuiBackendFlags_RendererHasVtxOffset;
        io.Fonts->AddFontDefault();
    }

    void TearDown() override
    {
        ImPlot::DestroyContext(m_ImPlot);
        ImGui::DestroyContext(m_ImGui);
    }

    /// The tab's render context for @p publication, wired to this fixture's per-GPU state.
    [[nodiscard]] GpuSection::RenderContext context(const Domain::GPUPublication* publication)
    {
        return GpuSection::RenderContext{
            .publication = publication,
            .chartDataGeneration = 1,
            .maxHistorySeconds = 300.0,
            .lastDeltaSeconds = 1.0F,
            .refreshInterval = GPU_REFRESH,
            .smoothedGPUs = &m_Smoothed,
            .fill = nullptr,
            .cache = &m_Cache,
        };
    }

    /// One frame of a window filling the display, drawing the tab, and the text it drew (ImGui's
    /// own logging, which also turns clipping off).
    [[nodiscard]] static std::string renderAndCapture(GpuSection::RenderContext& ctx)
    {
        std::string captured;
        ImGui::NewFrame();
        ImGui::SetNextWindowPos(ImVec2(0.0F, 0.0F));
        ImGui::SetNextWindowSize(ImVec2(GPU_DISPLAY_WIDTH, GPU_DISPLAY_HEIGHT));
        ImGui::Begin("System", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoSavedSettings);
        ImGui::LogToBuffer();
        GpuSection::renderGpuSection(ctx);
        captured = GImGui->LogBuffer.c_str();
        ImGui::LogFinish();
        ImGui::End();
        ImGui::Render();
        return captured;
    }

    /// Every plot ImPlot has seen in this context, each as the set of its series' legend labels.
    [[nodiscard]] static std::vector<SeriesLabels> plotsDrawn()
    {
        std::vector<SeriesLabels> plots;
        ImPlotContext& context = *ImPlot::GetCurrentContext();
        for (int i = 0; i < context.Plots.GetBufSize(); ++i)
        {
            ImPlotPlot* plot = context.Plots.GetByIndex(i);
            if (plot == nullptr)
            {
                continue;
            }
            SeriesLabels labels;
            for (int item = 0; item < plot->Items.GetLegendCount(); ++item)
            {
                labels.emplace(plot->Items.GetLegendLabel(item));
            }
            plots.push_back(std::move(labels));
        }
        return plots;
    }

    std::unordered_map<std::string, GpuSection::SmoothedGPU> m_Smoothed;
    GpuSection::FrameCache m_Cache;

  private:
    ImGuiContext* m_ImGui = nullptr;
    ImPlotContext* m_ImPlot = nullptr;
};

TEST_F(GpuSectionRenderTest, EmptyStatesSayWhy)
{
    GpuSection::RenderContext none = context(nullptr);
    EXPECT_TRUE(renderAndCapture(none).contains("GPU monitoring is not available"));

    Domain::GPUPublication noDevices;
    noDevices.gpuInfoKnown = true;
    GpuSection::RenderContext found = context(&noDevices);
    EXPECT_TRUE(renderAndCapture(found).contains("No GPU detected"));

    const Domain::GPUPublication failedEnumeration; // gpuInfoKnown false: empty means "couldn't look"
    GpuSection::RenderContext failed = context(&failedEnumeration);
    EXPECT_TRUE(renderAndCapture(failed).contains("GPU monitoring is not available"));
    EXPECT_TRUE(plotsDrawn().empty());
}

TEST_F(GpuSectionRenderTest, OneGpuDrawsItsCoreAndThermalCharts)
{
    Domain::GPUPublication publication;
    publication.gpuInfoKnown = true;
    publication.capabilities = allSensors();
    addGpu(publication, "gpu0", "NVIDIA GeForce RTX 4080");
    GpuSection::RenderContext ctx = context(&publication);
    static_cast<void>(renderAndCapture(ctx));
    const std::string text = renderAndCapture(ctx);

    EXPECT_TRUE(text.contains("GPU Monitoring (1 GPU)")) << text;
    EXPECT_TRUE(text.contains("NVIDIA GeForce RTX 4080")) << text;
    EXPECT_TRUE(text.contains("GPU Core & Video")) << text;
    EXPECT_TRUE(text.contains("Thermal & Power")) << text;
    const auto plots = plotsDrawn();
    ASSERT_EQ(plots.size(), 2U);
    EXPECT_TRUE(plots[0].contains("Utilization"));
    EXPECT_TRUE(plots[0].contains("Memory"));
    EXPECT_TRUE(plots[0].contains("Encoder"));
    EXPECT_TRUE(plots[0].contains("Decoder"));
    EXPECT_TRUE(hasPrefix(plots[0], "Clock (% of "));
    EXPECT_TRUE(hasPrefix(plots[1], "Temperature (% of "));
    EXPECT_TRUE(hasPrefix(plots[1], "Power (% of "));
    EXPECT_TRUE(plots[1].contains("Fan"));
}

TEST_F(GpuSectionRenderTest, TheScaledSeriesAreBuiltOncePerGenerationNotEveryFrame)
{
    // Clock, temperature and power are drawn as percentages of their scales. Between samples the
    // same publication is drawn every frame, so they are scaled once per generation (#843).
    Domain::GPUPublication publication;
    publication.gpuInfoKnown = true;
    publication.capabilities = allSensors();
    addGpu(publication, "gpu0", "NVIDIA GeForce RTX 4080");
    GpuSection::RenderContext ctx = context(&publication);
    for (int frame = 0; frame < 3; ++frame)
    {
        static_cast<void>(renderAndCapture(ctx));
    }
    ASSERT_EQ(m_Cache.percentSeries.size(), 1U);
    const GpuSection::GpuPercentSeries& series = m_Cache.percentSeries[0];
    EXPECT_EQ(series.clock.rebuildCount(), 1U);
    EXPECT_EQ(series.temperature.rebuildCount(), 1U);
    EXPECT_EQ(series.power.rebuildCount(), 1U);

    // The next publication's frame scales them again, once.
    ctx.chartDataGeneration = 2;
    static_cast<void>(renderAndCapture(ctx));
    static_cast<void>(renderAndCapture(ctx));
    EXPECT_EQ(series.clock.rebuildCount(), 2U);
    EXPECT_EQ(series.temperature.rebuildCount(), 2U);
    EXPECT_EQ(series.power.rebuildCount(), 2U);
}

/// The card child windows drawn under the tab whose names contain @p id, in drawing order.
std::vector<const ImGuiWindow*> cardsNamed(std::string_view id)
{
    std::vector<const ImGuiWindow*> cards;
    for (const ImGuiWindow* window : GImGui->Windows)
    {
        if (window->Active && std::string_view{window->Name}.contains(id))
        {
            cards.push_back(window);
        }
    }
    return cards;
}

TEST_F(GpuSectionRenderTest, EachChartIsABorderedCardWithItsHeadingInside)
{
    // #1595: under the adapter's header, Core & Video and Thermal & Power are each a card, as CPU
    // Cores' cells are.
    Domain::GPUPublication publication;
    publication.gpuInfoKnown = true;
    publication.capabilities = allSensors();
    addGpu(publication, "gpu0", "NVIDIA GeForce RTX 4080");
    GpuSection::RenderContext ctx = context(&publication);
    for (int frame = 0; frame < 3; ++frame) // A chart card's chrome is measured from the previous frame
    {
        static_cast<void>(renderAndCapture(ctx));
    }

    const std::vector<const ImGuiWindow*> core = cardsNamed("GpuCoreCard");
    const std::vector<const ImGuiWindow*> thermal = cardsNamed("GpuThermalCard");
    ASSERT_EQ(core.size(), 1U);
    ASSERT_EQ(thermal.size(), 1U);
    EXPECT_NE(core[0]->ChildFlags & ImGuiChildFlags_Borders, 0);
    EXPECT_NE(thermal[0]->ChildFlags & ImGuiChildFlags_Borders, 0);
    EXPECT_LE(core[0]->Pos.y + core[0]->Size.y, thermal[0]->Pos.y); // In order, not overlapping

    // Each chart is drawn inside a card.
    ImPlotContext& plots = *ImPlot::GetCurrentContext();
    int inside = 0;
    for (int i = 0; i < plots.Plots.GetBufSize(); ++i)
    {
        const ImPlotPlot* plot = plots.Plots.GetByIndex(i);
        if (plot != nullptr && (core[0]->Rect().Contains(plot->FrameRect) || thermal[0]->Rect().Contains(plot->FrameRect)))
        {
            ++inside;
        }
    }
    EXPECT_EQ(inside, 2);
}

TEST_F(GpuSectionRenderTest, AGpuWithoutThermalSensorsHasNoThermalCard)
{
    Domain::GPUPublication publication;
    publication.gpuInfoKnown = true;
    publication.capabilities = allSensors();
    addGpu(publication, "gpu0", "Integrated GPU");
    publication.gpuInfo[0].sensorCapabilities = Platform::GPUCapabilities{};
    GpuSection::RenderContext ctx = context(&publication);
    static_cast<void>(renderAndCapture(ctx));
    static_cast<void>(renderAndCapture(ctx));
    EXPECT_EQ(cardsNamed("GpuCoreCard").size(), 1U);
    EXPECT_TRUE(cardsNamed("GpuThermalCard").empty());
}

TEST_F(GpuSectionRenderTest, SeriesFollowWhatTheGpuReports)
{
    Domain::GPUPublication publication;
    publication.gpuInfoKnown = true;
    publication.capabilities = allSensors();
    addGpu(publication, "gpu0", "Integrated GPU");
    // This adapter reports no sensors of its own, although the probe as a whole does (#1040).
    publication.gpuInfo[0].sensorCapabilities = Platform::GPUCapabilities{};
    GpuSection::RenderContext ctx = context(&publication);
    static_cast<void>(renderAndCapture(ctx));
    const std::string text = renderAndCapture(ctx);

    const auto plots = plotsDrawn();
    ASSERT_EQ(plots.size(), 1U); // no thermal chart at all
    EXPECT_EQ(plots[0], (SeriesLabels{"Utilization", "Memory"}));
    EXPECT_FALSE(text.contains("Thermal & Power")) << text;
}

TEST_F(GpuSectionRenderTest, SeveralGpusAndOneMissingFromTheRead)
{
    Domain::GPUPublication publication;
    publication.gpuInfoKnown = true;
    publication.capabilities = allSensors();
    addGpu(publication, "gpu0", "First GPU");
    addGpu(publication, "gpu1", "Second GPU");
    GpuSection::RenderContext ctx = context(&publication);
    static_cast<void>(renderAndCapture(ctx));
    EXPECT_TRUE(renderAndCapture(ctx).contains("GPU Monitoring (2 GPUs)"));
    EXPECT_EQ(plotsDrawn().size(), 4U); // two charts per GPU

    // The second GPU missed this read: it keeps its slot, saying so, instead of disappearing (#1163).
    publication.snapshots.pop_back();
    ++publication.version;
    const std::string text = renderAndCapture(ctx);
    EXPECT_TRUE(text.contains("Second GPU")) << text;
    EXPECT_TRUE(text.contains("No reading")) << text;

    // Every GPU missed it: the tab says so and still lists them.
    publication.snapshots.clear();
    ++publication.version;
    const std::string none = renderAndCapture(ctx);
    EXPECT_TRUE(none.contains("2 GPUs were detected, but the latest reading returned no data.")) << none;
    EXPECT_TRUE(none.contains("First GPU")) << none;
}

TEST_F(GpuSectionRenderTest, SmoothingSnapsFirstThenEasesAndSkipsUnreadValues)
{
    Domain::GPUPublication publication;
    publication.gpuInfoKnown = true;
    publication.capabilities = allSensors();
    addGpu(publication, "gpu0", "GPU");
    GpuSection::RenderContext ctx = context(&publication);

    Domain::GPUSnapshot snap = publication.snapshots[0];
    GpuSection::updateSmoothedGPU("gpu0", snap, ctx);
    const GpuSection::SmoothedGPU& smoothed = m_Smoothed.at("gpu0");
    EXPECT_TRUE(smoothed.initialized);
    EXPECT_DOUBLE_EQ(smoothed.utilizationPercent, 42.0); // the first sample snaps

    snap.utilizationPercent = 82.0;
    GpuSection::updateSmoothedGPU("gpu0", snap, ctx);
    EXPECT_GT(smoothed.utilizationPercent, 42.0); // later samples ease toward the reading
    EXPECT_LT(smoothed.utilizationPercent, 82.0);

    // A sample that couldn't read the temperature leaves it where it was (#1111).
    const double temperatureBefore = smoothed.temperatureC;
    snap.temperatureAvailable = false;
    snap.temperatureC = 0;
    GpuSection::updateSmoothedGPU("gpu0", snap, ctx);
    EXPECT_DOUBLE_EQ(smoothed.temperatureC, temperatureBefore);
}

// #3421: a clock the probe read as 0 MHz (an Intel or AMD engine power-gated) is a reading, so the
// Clock NowBar says "0 MHz" rather than "unavailable this sample"; only an unread clock is N/A.
TEST_F(GpuSectionRenderTest, AnAvailableZeroMhzClockShowsZeroNotUnavailable)
{
    Domain::GPUPublication publication;
    publication.gpuInfoKnown = true;
    publication.capabilities = allSensors();
    addGpu(publication, "gpu0", "GPU");
    publication.snapshots[0].gpuClockAvailable = true;
    publication.snapshots[0].gpuClockMHz = 0;
    GpuSection::RenderContext ctx = context(&publication);
    static_cast<void>(renderAndCapture(ctx));
    const std::string text = renderAndCapture(ctx);

    ASSERT_TRUE(m_Smoothed.contains("gpu0"));
    EXPECT_TRUE(m_Smoothed.at("gpu0").clockInitialized);
    EXPECT_DOUBLE_EQ(m_Smoothed.at("gpu0").clockMHz, 0.0);
    EXPECT_TRUE(text.contains(") : 0 MHz")) << text;
    EXPECT_FALSE(text.contains("unavailable this sample")) << text;
}

TEST_F(GpuSectionRenderTest, AHoveredChartShowsItsTooltip)
{
    Domain::GPUPublication publication;
    publication.gpuInfoKnown = true;
    publication.capabilities = allSensors();
    addGpu(publication, "gpu0", "GPU");
    GpuSection::RenderContext ctx = context(&publication);
    static_cast<void>(renderAndCapture(ctx));
    static_cast<void>(renderAndCapture(ctx));

    ImPlotContext& plots = *ImPlot::GetCurrentContext();
    ASSERT_GT(plots.Plots.GetBufSize(), 0);
    const ImRect rect = plots.Plots.GetByIndex(0)->PlotRect;
    ImGui::GetIO().AddMousePosEvent(rect.Max.x - 2.0F, (rect.Min.y + rect.Max.y) * 0.5F);
    static_cast<void>(renderAndCapture(ctx));
    const std::string text = renderAndCapture(ctx);
    const ImGuiWindow* tooltip = ImGui::FindWindowByName("##Tooltip_00");
    ASSERT_NE(tooltip, nullptr);
    EXPECT_TRUE(tooltip->Active);
    EXPECT_TRUE(text.contains("Utilization")) << text;
}

// The Thermal & Power chart's tooltip too: temperature, power against its limit, and fan speed.
TEST_F(GpuSectionRenderTest, TheThermalChartShowsItsTooltip)
{
    Domain::GPUPublication publication;
    publication.gpuInfoKnown = true;
    publication.capabilities = allSensors();
    addGpu(publication, "gpu0", "GPU");
    GpuSection::RenderContext ctx = context(&publication);
    static_cast<void>(renderAndCapture(ctx));
    static_cast<void>(renderAndCapture(ctx));

    ImPlotContext& plots = *ImPlot::GetCurrentContext();
    ASSERT_GE(plots.Plots.GetBufSize(), 2); // the core chart, then the thermal one
    const ImRect rect = plots.Plots.GetByIndex(1)->PlotRect;
    ImGui::GetIO().AddMousePosEvent(rect.Max.x - 2.0F, (rect.Min.y + rect.Max.y) * 0.5F);
    static_cast<void>(renderAndCapture(ctx));
    const std::string text = renderAndCapture(ctx);
    const ImGuiWindow* tooltip = ImGui::FindWindowByName("##Tooltip_00");
    ASSERT_NE(tooltip, nullptr);
    EXPECT_TRUE(tooltip->Active);
    EXPECT_TRUE(text.contains("Temperature")) << text;
    EXPECT_TRUE(text.contains("Power")) << text;
    EXPECT_TRUE(text.contains("Fan")) << text;
}

// A GPU that reports its temperature but not its power or fan: the thermal card says which it lacks.
TEST_F(GpuSectionRenderTest, TheThermalCardNotesTheSensorsTheGpuLacks)
{
    Domain::GPUPublication publication;
    publication.gpuInfoKnown = true;
    publication.capabilities = allSensors();
    addGpu(publication, "gpu0", "GPU");
    Platform::GPUCapabilities temperatureOnly;
    temperatureOnly.hasTemperature = true;
    temperatureOnly.hasClockSpeeds = true;
    publication.gpuInfo[0].sensorCapabilities = temperatureOnly;
    GpuSection::RenderContext ctx = context(&publication);
    static_cast<void>(renderAndCapture(ctx));
    const std::string text = renderAndCapture(ctx);
    EXPECT_EQ(cardsNamed("GpuThermalCard").size(), 1U);
    EXPECT_TRUE(text.contains("does not report GPU")) << text;
    EXPECT_TRUE(text.contains("power draw")) << text;
    EXPECT_TRUE(text.contains("fan speed")) << text;
    EXPECT_FALSE(text.contains("GPU temperature")) << text;
}

/// One hwmon reading the sensor sampler placed on a GPU (#4876).
[[nodiscard]] Domain::HomedSensor gpuSensor(const std::string& device, Platform::SensorKind kind, const std::string& label, double value)
{
    Domain::HomedSensor sensor;
    sensor.key = device + ":" + label;
    sensor.deviceName = device;
    sensor.reading.kind = kind;
    sensor.reading.label = label;
    sensor.reading.id = label;
    sensor.reading.value = value;
    return sensor;
}

/// Clock speeds only: no temperature, power or fan of the GPU's own (an amdgpu the probe reads no sensors of).
[[nodiscard]] Platform::GPUCapabilities clocksOnly()
{
    Platform::GPUCapabilities caps;
    caps.hasClockSpeeds = true;
    return caps;
}

// #4876, #4892: a GPU with no thermal chart lists its own hwmon readings under its core chart, by device and
// label, and the "doesn't report" note leaves out what they cover: here only the fan is missing, and no reason
// follows, since the GPU reports some of them.
TEST_F(GpuSectionRenderTest, AGpusHwmonSensorsAreListedAndNotCalledMissing)
{
    Domain::GPUPublication publication;
    publication.gpuInfoKnown = true;
    publication.capabilities = allSensors();
    addGpu(publication, "0000:03:00.0", "AMD Radeon RX 7800 XT");
    publication.gpuInfo[0].sensorCapabilities = clocksOnly();
    Domain::SensorHomes homes;
    homes.gpus["0000:03:00.0"] = {
        gpuSensor("amdgpu", Platform::SensorKind::Temperature, "edge", 55.0),
        gpuSensor("amdgpu", Platform::SensorKind::Power, "PPT", 30.0),
    };
    GpuSection::RenderContext ctx = context(&publication);
    ctx.sensorHomes = &homes;
    static_cast<void>(renderAndCapture(ctx));
    const std::string text = renderAndCapture(ctx);
    EXPECT_TRUE(text.contains("amdgpu: edge")) << text;
    EXPECT_TRUE(text.contains("PPT 30")) << text;
    EXPECT_TRUE(text.contains("fan speed")) << text;
    EXPECT_FALSE(text.contains("GPU temperature")) << text; // not named as missing
    EXPECT_FALSE(text.contains("power draw")) << text;
    EXPECT_EQ(cardsNamed("GpuThermalCard").size(), 0U);
}

// #4876: sensors at a PCI address no listed GPU has (nouveau's, which no GPU probe reads) are drawn after the
// GPUs with their address, and on the empty states too, so they're lost from neither this tab nor the System tab.
TEST_F(GpuSectionRenderTest, SensorsOfAGpuNotListedAreDrawnWithTheirAddress)
{
    Domain::SensorHomes homes;
    homes.gpus["0000:09:00.0"] = {gpuSensor("nouveau", Platform::SensorKind::Temperature, "temp1", 48.0)};
    homes.gpus["0000:0a:00.0"] = {}; // a GPU's chip with no readings: nothing drawn for it

    Domain::GPUPublication publication;
    publication.gpuInfoKnown = true;
    publication.capabilities = allSensors();
    addGpu(publication, "0000:03:00.0", "NVIDIA GeForce RTX 4080");
    GpuSection::RenderContext ctx = context(&publication);
    ctx.sensorHomes = &homes;
    static_cast<void>(renderAndCapture(ctx));
    const std::string listed = renderAndCapture(ctx);
    EXPECT_TRUE(listed.contains("nouveau (0000:09:00.0): temp1")) << listed;
    EXPECT_FALSE(listed.contains("0000:0a:00.0")) << listed;

    Domain::GPUPublication noDevices;
    noDevices.gpuInfoKnown = true;
    GpuSection::RenderContext none = context(&noDevices);
    none.sensorHomes = &homes;
    const std::string empty = renderAndCapture(none);
    EXPECT_TRUE(empty.contains("No GPU detected")) << empty;
    EXPECT_TRUE(empty.contains("nouveau (0000:09:00.0)")) << empty;

    GpuSection::RenderContext unavailable = context(nullptr);
    unavailable.sensorHomes = &homes;
    EXPECT_TRUE(renderAndCapture(unavailable).contains("nouveau (0000:09:00.0)"));
}

// #4876: a GPU this read returned nothing for keeps its slot, says "No reading", and still lists its hwmon
// sensors, which are sampled on their own.
TEST_F(GpuSectionRenderTest, AGpuWithNoReadingStillListsItsSensors)
{
    Domain::GPUPublication publication;
    publication.gpuInfoKnown = true;
    publication.capabilities = allSensors();
    addGpu(publication, "0000:03:00.0", "AMD Radeon RX 7800 XT");
    publication.snapshots.clear(); // enumerated, but this read missed it
    Domain::SensorHomes homes;
    homes.gpus["0000:03:00.0"] = {gpuSensor("amdgpu", Platform::SensorKind::Temperature, "junction", 70.0)};
    GpuSection::RenderContext ctx = context(&publication);
    ctx.sensorHomes = &homes;
    static_cast<void>(renderAndCapture(ctx));
    const std::string text = renderAndCapture(ctx);
    EXPECT_TRUE(text.contains("No reading")) << text;
    EXPECT_TRUE(text.contains("amdgpu: junction")) << text;
    EXPECT_FALSE(text.contains("(0000:03:00.0)")) << text << "matched to its GPU, not drawn as unlisted";
}

/// An NPU or compute accelerator (#1799), as DXCore enumerates an Intel AI Boost: its kind, vendor,
/// PnP driver version and shared memory, no sensors, and a utilization and memory history.
void addAccelerator(Domain::GPUPublication& publication,
                    const std::string& id,
                    const std::string& name,
                    Platform::DeviceKind kind = Platform::DeviceKind::Npu)
{
    Platform::GPUInfo info;
    info.id = id;
    info.name = name;
    info.vendor = "Intel";
    info.driverVersion = "32.0.100.4778";
    info.kind = kind;
    info.memoryIsShared = true;
    info.sensorCapabilities = Platform::GPUCapabilities{};
    publication.acceleratorInfo.push_back(info);

    Domain::GPUSnapshot snap;
    snap.gpuId = id;
    snap.name = name;
    snap.vendor = "Intel";
    snap.kind = kind;
    snap.memoryIsShared = true;
    snap.utilizationPercent = 35.0;
    snap.memoryUsedBytes = std::uint64_t{64} << 20U;
    snap.memoryTotalBytes = std::uint64_t{16} << 30U;
    snap.memoryUsedPercent = 0.4;
    publication.acceleratorSnapshots.push_back(snap);

    Domain::GPUPublishedHistory history;
    history.timestamps = gpuViewOf(gpuTimestampsToNow());
    history.memoryUsedBytes = gpuViewOf(gpuConstant<std::uint64_t>(std::uint64_t{64} << 20U));
    history.memoryTotalBytes = gpuViewOf(gpuConstant<std::uint64_t>(std::uint64_t{16} << 30U));
    history.utilization = gpuViewOf(gpuConstant(35.0F));
    history.memoryPercent = gpuViewOf(gpuConstant(0.4F));
    publication.histories.emplace(id, std::move(history));
}

// #1799: the NPU tab is the GPU tab's code over the publication's accelerators: each one's header
// names its kind, the line under it its vendor, driver and memory, and its one chart its utilization
// and the memory it counts. No clock, video or thermal series, and no note on their absence: an NPU
// has none to miss. The GPUs stay on the GPU tab.
TEST_F(GpuSectionRenderTest, TheNpuTabDrawsEachAcceleratorsUtilizationAndMemory)
{
    Domain::GPUPublication publication;
    publication.gpuInfoKnown = true;
    publication.capabilities = allSensors(); // NVML's, on a hybrid laptop: never an NPU's
    addGpu(publication, "gpu0", "NVIDIA GeForce RTX 4080");
    addAccelerator(publication, "npu0", "Intel(R) AI Boost");
    GpuSection::RenderContext ctx = context(&publication);
    ctx.devices = GpuSection::DeviceSet::Accelerators;
    static_cast<void>(renderAndCapture(ctx));
    const std::string text = renderAndCapture(ctx);

    EXPECT_TRUE(text.contains("NPU Monitoring (1 device)")) << text;
    EXPECT_TRUE(text.contains("Intel(R) AI Boost [NPU]")) << text;
    EXPECT_TRUE(text.contains("Kind: NPU")) << text;
    EXPECT_TRUE(text.contains("Driver: 32.0.100.4778")) << text;
    EXPECT_TRUE(text.contains("Memory: Shared")) << text;
    EXPECT_TRUE(text.contains("Utilization & Memory")) << text;
    EXPECT_FALSE(text.contains("NVIDIA GeForce RTX 4080")) << text;
    EXPECT_FALSE(text.contains("Thermal & Power")) << text;
    EXPECT_FALSE(text.contains("does not report")) << text;
    const auto plots = plotsDrawn();
    ASSERT_EQ(plots.size(), 1U);
    EXPECT_EQ(plots[0], (SeriesLabels{"Utilization", "Shared Memory"}));
    ASSERT_TRUE(m_Smoothed.contains("npu0"));
    EXPECT_DOUBLE_EQ(m_Smoothed.at("npu0").utilizationPercent, 35.0);
    EXPECT_FALSE(m_Smoothed.contains("gpu0")) << "The GPU is the GPU tab's to smooth";
}

TEST_F(GpuSectionRenderTest, TheNpuTabNamesAComputeAcceleratorsKindAndCountsEveryDevice)
{
    Domain::GPUPublication publication;
    publication.gpuInfoKnown = true;
    addAccelerator(publication, "npu0", "Intel(R) AI Boost");
    addAccelerator(publication, "acc0", "Contoso Accelerator", Platform::DeviceKind::ComputeAccelerator);
    GpuSection::RenderContext ctx = context(&publication);
    ctx.devices = GpuSection::DeviceSet::Accelerators;
    static_cast<void>(renderAndCapture(ctx));
    std::string text = renderAndCapture(ctx);
    EXPECT_TRUE(text.contains("NPU Monitoring (2 devices)")) << text;
    EXPECT_TRUE(text.contains("Contoso Accelerator [Compute accelerator]")) << text;
    EXPECT_TRUE(text.contains("Kind: Compute accelerator")) << text;
    EXPECT_EQ(plotsDrawn().size(), 2U);

    // A read that returned neither: the tab says so and keeps both.
    publication.acceleratorSnapshots.clear();
    ++publication.version;
    text = renderAndCapture(ctx);
    EXPECT_TRUE(text.contains("2 NPUs were detected, but the latest reading returned no data.")) << text;
    EXPECT_TRUE(text.contains("Contoso Accelerator")) << text;
}

TEST_F(GpuSectionRenderTest, TheNpuTabWithoutAnAcceleratorSaysSo)
{
    Domain::GPUPublication publication;
    publication.gpuInfoKnown = true;
    addGpu(publication, "gpu0", "GPU");
    GpuSection::RenderContext ctx = context(&publication);
    ctx.devices = GpuSection::DeviceSet::Accelerators;
    EXPECT_TRUE(renderAndCapture(ctx).contains("No NPU detected"));
    EXPECT_TRUE(plotsDrawn().empty());
}

// A first sample that couldn't read utilisation or memory leaves them uninitialised, so their now bars
// say N/A rather than a made-up 0 % (#1111); the tab still draws.
TEST_F(GpuSectionRenderTest, UnreadValuesShowAsNotAvailable)
{
    Domain::GPUPublication publication;
    publication.gpuInfoKnown = true;
    publication.capabilities = allSensors();
    addGpu(publication, "gpu0", "GPU");
    publication.snapshots[0].utilizationAvailable = false;
    publication.snapshots[0].memoryAvailable = false;
    GpuSection::RenderContext ctx = context(&publication);
    static_cast<void>(renderAndCapture(ctx));
    const std::string text = renderAndCapture(ctx);
    ASSERT_TRUE(m_Smoothed.contains("gpu0"));
    EXPECT_FALSE(m_Smoothed.at("gpu0").utilizationInitialized);
    EXPECT_FALSE(m_Smoothed.at("gpu0").memoryInitialized);
    EXPECT_TRUE(m_Smoothed.at("gpu0").initialized); // the rest of the sample was read
    EXPECT_TRUE(text.contains("GPU")) << text;
}

// #1935: each GPU bar whose reading this sample couldn't take -- utilization, memory, clock, encoder,
// decoder, temperature, power, fan -- is the hatched N/A bar, as #1918 drew the Process Details ones,
// while a measured 0 is a zero bar.
TEST_F(GpuSectionRenderTest, AnUnreadGpuReadingHasAnUnavailableBar)
{
    const auto hatchFor = [this](void (*change)(Domain::GPUSnapshot&))
    {
        Domain::GPUPublication publication;
        publication.gpuInfoKnown = true;
        publication.capabilities = allSensors();
        addGpu(publication, "gpu0", "GPU");
        Domain::GPUSnapshot& snap = publication.snapshots[0];
        // Every reading taken and at 0, the power-gated clock's 0 MHz included (#3421).
        snap.utilizationPercent = 0.0;
        snap.gpuClockMHz = 0;
        snap.memoryUsedPercent = 0.0;
        snap.memoryUsedBytes = 0;
        snap.temperatureC = 0;
        snap.powerDrawWatts = 0.0;
        snap.encoderUtilPercent = 0.0;
        snap.decoderUtilPercent = 0.0;
        snap.fanSpeedPercent = 0;
        change(snap);
        m_Smoothed.clear();
        GpuSection::RenderContext ctx = context(&publication);
        static_cast<void>(renderAndCapture(ctx));
        static_cast<void>(renderAndCapture(ctx));
        return TestSupport::hatchVertices();
    };

    EXPECT_EQ(hatchFor([](Domain::GPUSnapshot&) {}), 0) << "measured zeros are not N/A";
    struct Unread
    {
        const char* bar;
        void (*unread)(Domain::GPUSnapshot&);
    };
    const std::array<Unread, 8> cases{{
        {.bar = "Utilization", .unread = [](Domain::GPUSnapshot& s) { s.utilizationAvailable = false; }},
        {.bar = "Memory", .unread = [](Domain::GPUSnapshot& s) { s.memoryAvailable = false; }},
        {.bar = "Clock", .unread = [](Domain::GPUSnapshot& s) { s.gpuClockAvailable = false; }},
        {.bar = "Encoder", .unread = [](Domain::GPUSnapshot& s) { s.encoderAvailable = false; }},
        {.bar = "Decoder", .unread = [](Domain::GPUSnapshot& s) { s.decoderAvailable = false; }},
        {.bar = "Temperature", .unread = [](Domain::GPUSnapshot& s) { s.temperatureAvailable = false; }},
        {.bar = "Power", .unread = [](Domain::GPUSnapshot& s) { s.powerAvailable = false; }},
        {.bar = "Fan", .unread = [](Domain::GPUSnapshot& s) { s.fanSpeedAvailable = false; }},
    }};
    for (const Unread& unreadCase : cases)
    {
        EXPECT_GT(hatchFor(unreadCase.unread), 0) << unreadCase.bar;
    }
}

/// Hovers plot @p index (in ImPlot's order: a GPU's core chart, then its thermal one) @p fromRight of
/// its width in from its right edge (the newest sample; the 30 s history fills the right tenth of the
/// 300 s window), draws two frames, and returns the hover tooltip's text in the second: what follows its
/// "Age:" line, each row as "Label: value". Empty when no tooltip was drawn.
[[nodiscard]] std::string hoverPlotAndCapture(GpuSection::RenderContext& ctx, int index, float fromRight)
{
    ImPlotContext& plots = *ImPlot::GetCurrentContext();
    EXPECT_GT(plots.Plots.GetBufSize(), index);
    if (plots.Plots.GetBufSize() <= index)
    {
        return {};
    }
    const ImRect rect = plots.Plots.GetByIndex(index)->PlotRect;
    ImGui::GetIO().AddMousePosEvent(rect.Max.x - 2.0F - (fromRight * rect.GetWidth()), (rect.Min.y + rect.Max.y) * 0.5F);
    std::string text;
    for (int frame = 0; frame < 2; ++frame)
    {
        ImGui::NewFrame();
        ImGui::SetNextWindowPos(ImVec2(0.0F, 0.0F));
        ImGui::SetNextWindowSize(ImVec2(GPU_DISPLAY_WIDTH, GPU_DISPLAY_HEIGHT));
        ImGui::Begin("System", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoSavedSettings);
        ImGui::LogToBuffer();
        GpuSection::renderGpuSection(ctx);
        text = GImGui->LogBuffer.c_str();
        ImGui::LogFinish();
        ImGui::End();
        ImGui::Render();
    }
    const std::size_t age = text.find("Age:");
    return age == std::string::npos ? std::string{} : text.substr(age);
}

/// The newest sample, at the right edge.
constexpr float NEWEST = 0.0F;
/// About 24 s before the newest sample: inside the 30 s history, before a 5 s series starts.
constexpr float BEFORE_SHORT_SERIES = 0.08F;

/// Whether ImPlot's hover tooltip window is up.
[[nodiscard]] bool tooltipShown()
{
    const ImGuiWindow* tooltip = ImGui::FindWindowByName("##Tooltip_00");
    return tooltip != nullptr && tooltip->Active;
}

// An NPU the read returned but the enumeration didn't list (#1799): named from its reading, and an
// accelerator that counts dedicated memory labels its memory series so.
TEST_F(GpuSectionRenderTest, AnAcceleratorListedOnlyByItsReadingIsNamedFromIt)
{
    Domain::GPUPublication publication;
    publication.gpuInfoKnown = true;
    addAccelerator(publication, "npu0", "Contoso NPU");
    publication.acceleratorInfo.clear();
    publication.acceleratorSnapshots[0].memoryIsShared = false;
    GpuSection::RenderContext ctx = context(&publication);
    ctx.devices = GpuSection::DeviceSet::Accelerators;
    static_cast<void>(renderAndCapture(ctx));
    const std::string text = renderAndCapture(ctx);

    EXPECT_TRUE(text.contains("NPU Monitoring (1 device)")) << text;
    EXPECT_TRUE(text.contains("Contoso NPU [NPU]")) << text;
    EXPECT_FALSE(text.contains("Kind: NPU")) << "the details line is the enumeration's: " << text;
    const auto plots = plotsDrawn();
    ASSERT_EQ(plots.size(), 1U);
    EXPECT_EQ(plots[0], (SeriesLabels{"Utilization", "Dedicated Memory"}));
}

// A GPU the read returned but the enumeration didn't list: its header from its reading, and the
// probe's capabilities, since there is no adapter entry with sensors of its own.
TEST_F(GpuSectionRenderTest, AGpuListedOnlyByItsReadingIsNamedFromIt)
{
    Domain::GPUPublication publication;
    publication.gpuInfoKnown = true;
    publication.capabilities = allSensors();
    addGpu(publication, "gpu0", "Reading-only GPU");
    publication.gpuInfo.clear();
    GpuSection::RenderContext ctx = context(&publication);
    static_cast<void>(renderAndCapture(ctx));
    const std::string text = renderAndCapture(ctx);
    EXPECT_TRUE(text.contains("GPU Monitoring (1 GPU)")) << text;
    EXPECT_TRUE(text.contains("Reading-only GPU")) << text;
    EXPECT_EQ(plotsDrawn().size(), 2U) << "the probe's sensors apply: core and thermal charts";
}

// One GPU that missed the read: the sentence is singular.
TEST_F(GpuSectionRenderTest, OneGpuMissingTheReadIsSaidInTheSingular)
{
    Domain::GPUPublication publication;
    publication.gpuInfoKnown = true;
    addGpu(publication, "gpu0", "Only GPU");
    publication.snapshots.clear();
    GpuSection::RenderContext ctx = context(&publication);
    const std::string text = renderAndCapture(ctx);
    EXPECT_TRUE(text.contains("1 GPU was detected, but the latest reading returned no data.")) << text;
    EXPECT_TRUE(text.contains("No reading")) << text;
}

// A reading with no published history yet (the history is published after the snapshot): the header
// and nothing under it, rather than charts of nothing.
TEST_F(GpuSectionRenderTest, AGpuWithNoPublishedHistoryDrawsOnlyItsHeader)
{
    Domain::GPUPublication publication;
    publication.gpuInfoKnown = true;
    publication.capabilities = allSensors();
    addGpu(publication, "gpu0", "Fresh GPU");
    publication.histories.clear();
    GpuSection::RenderContext ctx = context(&publication);
    static_cast<void>(renderAndCapture(ctx));
    const std::string text = renderAndCapture(ctx);
    EXPECT_TRUE(text.contains("Fresh GPU")) << text;
    EXPECT_FALSE(text.contains("GPU Core & Video")) << text;
    EXPECT_TRUE(plotsDrawn().empty());
}

// The user's collapse of a GPU's header is kept: no chart is drawn under it.
TEST_F(GpuSectionRenderTest, ACollapsedGpuHeaderDrawsNoCharts)
{
    Domain::GPUPublication publication;
    publication.gpuInfoKnown = true;
    publication.capabilities = allSensors();
    addGpu(publication, "gpu0", "Folded GPU");
    GpuSection::RenderContext ctx = context(&publication);
    ASSERT_TRUE(renderAndCapture(ctx).contains("GPU Core & Video"));

    // The header's open state, as a click on it stores it: under the window, the GPU's id scope, and
    // the label's fixed "###gpuHeader" id.
    ImGuiWindow* window = ImGui::FindWindowByName("System");
    ASSERT_NE(window, nullptr);
    const ImGuiID gpuScope = ImHashStr("gpu0", 0, window->ID);
    window->StateStorage.SetInt(ImHashStr("###gpuHeader", 0, gpuScope), 0);

    const std::string text = renderAndCapture(ctx);
    EXPECT_TRUE(text.contains("Folded GPU")) << text;
    EXPECT_FALSE(text.contains("GPU Core & Video")) << text;
    EXPECT_FALSE(text.contains("Thermal & Power")) << text;
}

// A caller that keeps no frame cache or smoothing state: the tab builds a cache for the frame, and
// smoothing has nowhere to write, so it writes nothing.
TEST_F(GpuSectionRenderTest, WithoutAFrameCacheTheTabStillDraws)
{
    Domain::GPUPublication publication;
    publication.gpuInfoKnown = true;
    publication.capabilities = allSensors();
    addGpu(publication, "gpu0", "Uncached GPU");
    GpuSection::RenderContext ctx = context(&publication);
    ctx.cache = nullptr;
    static_cast<void>(renderAndCapture(ctx));
    const std::string text = renderAndCapture(ctx);
    EXPECT_TRUE(text.contains("Uncached GPU")) << text;
    EXPECT_TRUE(text.contains("GPU Core & Video")) << text;
    EXPECT_TRUE(m_Cache.drawList.empty()) << "the fixture's cache was not the one used";

    m_Smoothed.clear();
    GpuSection::RenderContext unsmoothed = context(&publication);
    unsmoothed.smoothedGPUs = nullptr;
    GpuSection::updateSmoothedGPU("gpu0", publication.snapshots[0], unsmoothed);
    EXPECT_TRUE(m_Smoothed.empty());
}

// A GPU whose probe can report every sensor but whose history has none of the optional series yet:
// only Utilization and Memory are plotted, the thermal chart is drawn empty, and hovering either
// chart lists only what has samples.
TEST_F(GpuSectionRenderTest, OptionalSeriesWithNoSamplesAreLeftOut)
{
    Domain::GPUPublication publication;
    publication.gpuInfoKnown = true;
    publication.capabilities = allSensors();
    addGpu(publication, "gpu0", "Quiet GPU");
    Domain::GPUPublishedHistory& history = publication.histories.at("gpu0");
    history.gpuClock = {};
    history.encoder = {};
    history.decoder = {};
    history.temperature = {};
    history.power = {};
    history.fanSpeed = {};
    GpuSection::RenderContext ctx = context(&publication);
    static_cast<void>(renderAndCapture(ctx));
    static_cast<void>(renderAndCapture(ctx));
    const auto plots = plotsDrawn();
    ASSERT_EQ(plots.size(), 2U);
    EXPECT_EQ(plots[0], (SeriesLabels{"Utilization", "Memory"}));
    EXPECT_TRUE(plots[1].empty()) << "no thermal series has a sample";

    std::string text = hoverPlotAndCapture(ctx, 0, NEWEST);
    EXPECT_TRUE(tooltipShown());
    EXPECT_TRUE(text.contains("Utilization: 42%")) << text;
    EXPECT_FALSE(text.contains("Encoder:")) << text;
    EXPECT_FALSE(text.contains("Clock")) << text;

    text = hoverPlotAndCapture(ctx, 1, NEWEST);
    EXPECT_FALSE(text.contains("Fan:")) << text;
    EXPECT_FALSE(text.contains("Temperature")) << text;
}

// Series shorter than the time axis end at its newest sample: hovered before they start, the tooltip
// has no row for them, while Utilization and Memory (as long as the axis) still have theirs. Without
// the byte counts, Memory is its percentage alone.
TEST_F(GpuSectionRenderTest, AHoverBeforeAShorterSeriesStartsHasNoRowForIt)
{
    Domain::GPUPublication publication;
    publication.gpuInfoKnown = true;
    publication.capabilities = allSensors();
    addGpu(publication, "gpu0", "Late-sensor GPU");
    Domain::GPUPublishedHistory& history = publication.histories.at("gpu0");
    constexpr std::size_t SHORT_POINTS = 5;
    const std::vector<float> shortSeries(SHORT_POINTS, 30.0F);
    history.gpuClock = gpuViewOf(std::vector<float>(SHORT_POINTS, 1500.0F));
    history.encoder = gpuViewOf(shortSeries);
    history.decoder = gpuViewOf(shortSeries);
    history.temperature = gpuViewOf(std::vector<float>(SHORT_POINTS, 55.0F));
    history.power = gpuViewOf(std::vector<float>(SHORT_POINTS, 90.0F));
    history.fanSpeed = gpuViewOf(shortSeries);
    history.memoryUsedBytes = {};
    history.memoryTotalBytes = {};
    GpuSection::RenderContext ctx = context(&publication);
    static_cast<void>(renderAndCapture(ctx));
    static_cast<void>(renderAndCapture(ctx));
    ASSERT_EQ(plotsDrawn().size(), 2U);

    std::string text = hoverPlotAndCapture(ctx, 0, BEFORE_SHORT_SERIES);
    EXPECT_TRUE(tooltipShown());
    EXPECT_TRUE(text.contains("Utilization: 42%")) << text;
    EXPECT_TRUE(text.contains("Memory: 25%")) << "its percentage, with no bytes: " << text;
    EXPECT_FALSE(text.contains("Clock")) << text;
    EXPECT_FALSE(text.contains("Encoder:")) << text;
    EXPECT_FALSE(text.contains("Decoder:")) << text;

    text = hoverPlotAndCapture(ctx, 1, BEFORE_SHORT_SERIES);
    EXPECT_FALSE(text.contains("Temperature")) << text;
    EXPECT_FALSE(text.contains("Fan:")) << text;

    // At the newest sample every series has a value.
    text = hoverPlotAndCapture(ctx, 0, NEWEST);
    EXPECT_TRUE(text.contains("Encoder:")) << text;
}

// A history whose timestamps have no utilization or memory samples aligned with them yet: nothing is
// plotted, and hovering the empty charts shows no tooltip.
TEST_F(GpuSectionRenderTest, AHistoryWithNoAlignedSamplesPlotsNothing)
{
    Domain::GPUPublication publication;
    publication.gpuInfoKnown = true;
    publication.capabilities = allSensors();
    addGpu(publication, "gpu0", "Starting GPU");
    Domain::GPUPublishedHistory& history = publication.histories.at("gpu0");
    history.utilization = {};
    GpuSection::RenderContext ctx = context(&publication);
    static_cast<void>(renderAndCapture(ctx));
    static_cast<void>(renderAndCapture(ctx));
    const auto plots = plotsDrawn();
    ASSERT_EQ(plots.size(), 2U);
    EXPECT_TRUE(plots[0].empty());
    EXPECT_TRUE(plots[1].empty());

    static_cast<void>(hoverPlotAndCapture(ctx, 0, NEWEST));
    EXPECT_FALSE(tooltipShown());
    static_cast<void>(hoverPlotAndCapture(ctx, 1, NEWEST));
    EXPECT_FALSE(tooltipShown());
}

// A fan the GPU couldn't read at the hovered sample (NaN, #1146) reads N/A, and a memory total of 0
// gives Memory as its percentage rather than a share of nothing.
TEST_F(GpuSectionRenderTest, AnUnreadFanAndAZeroMemoryTotalReadAsTheyAre)
{
    Domain::GPUPublication publication;
    publication.gpuInfoKnown = true;
    publication.capabilities = allSensors();
    addGpu(publication, "gpu0", "Fanless reading");
    Domain::GPUPublishedHistory& history = publication.histories.at("gpu0");
    history.fanSpeed = gpuViewOf(gpuConstant(std::numeric_limits<float>::quiet_NaN()));
    history.memoryTotalBytes = gpuViewOf(gpuConstant<std::uint64_t>(0));
    GpuSection::RenderContext ctx = context(&publication);
    static_cast<void>(renderAndCapture(ctx));
    static_cast<void>(renderAndCapture(ctx));

    std::string text = hoverPlotAndCapture(ctx, 0, NEWEST);
    EXPECT_TRUE(tooltipShown());
    EXPECT_TRUE(text.contains("Memory: 25%")) << "no share of a total of 0: " << text;

    text = hoverPlotAndCapture(ctx, 1, NEWEST);
    EXPECT_TRUE(tooltipShown());
    EXPECT_TRUE(text.contains("Fan: N/A")) << text;
}

} // namespace
} // namespace App
