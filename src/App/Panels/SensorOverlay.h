#pragma once

// A sensor drawn on its component's chart (#4876): a CPU core's temperature on its CPU Cores card, the CPU
// package's on the Overview's CPU chart, a disk's on its card. A temperature reads as a percentage of
// TEMPERATURE_SCALE_C, as the GPU tab draws its temperature, so on a percent axis 52 °C is the 52 % line.
//
// Every chart that draws a temperature line draws it one way (#5171): the line, a now bar beside the chart's other
// bars (temperatureBar(): the reading in °C, filled as a share of TEMPERATURE_SCALE_C, in the line's colour and
// marker), and one label for the line's tooltip row, the bar and the value strip: temperatureLabel() where the line
// shares a percent axis, "Temperature" where it has an axis of its own (a disk card's), and "Temperature →" where that
// axis is labelled on the right (the one-disk chart's, by #1206's arrow). The current reading shows where the
// chart's other current values do: the value strip, or the cell's title line in a grid cell, which has no room for a
// longer strip.

#include "App/Panels/SensorText.h"
#include "Domain/SensorHomes.h"
#include "Domain/SensorTracker.h"
#include "UI/ChartWidgets.h"
#include "UI/Format.h"
#include "UI/NowBar.h"

#include <imgui.h>
#include <implot.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <format>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace App::SensorOverlay
{

/// The temperature a temperature line is drawn as a percentage of: the GPU tab's (GpuSection::GPU_TEMPERATURE_SCALE_C).
inline constexpr double TEMPERATURE_SCALE_C = 100.0;

/// "Temperature (% of 100°C)": a temperature line's label, naming its scale, as the GPU tab's does.
[[nodiscard]] inline const std::string& temperatureLabel()
{
    static const std::string label = std::format("Temperature (% of {})", UI::Format::formatCelsius(TEMPERATURE_SCALE_C));
    return label;
}

/// A sensor's history laid on this frame's time axis: x in seconds before now, y in the sensor's unit.
struct PlotData
{
    std::span<const double> x;
    std::span<const float> y;
};

/// @p history on this frame's time axis (UI::Widgets::frameTimeAxis(): valid for this frame only).
[[nodiscard]] inline PlotData plotData(const Domain::SensorHistory& history, double nowSeconds)
{
    const std::size_t count = std::min(history.values.size(), history.times.size());
    const std::span<const double> x = UI::Widgets::frameTimeAxis(history.times, count, nowSeconds);
    const std::span<const float> values = history.values;
    return {.x = x, .y = values.subspan(values.size() - x.size())};
}

/// Draws @p data as a temperature line on the plot's current Y axis (a percent axis, or a 0-100 one), a
/// secondary series: no fill, with a marker of its own.
inline void plotTemperature(const char* label, const PlotData& data, const ImVec4& color, std::size_t secondaryIndex = 0)
{
    if (data.x.empty())
    {
        return;
    }
    UI::Widgets::plotSeries(label,
                            data.x.data(),
                            data.y.data(),
                            UI::Format::checkedCount(data.x.size()),
                            color,
                            std::nullopt,
                            UI::Widgets::seriesStyle(UI::Widgets::SeriesRole::Secondary, secondaryIndex));
}

/// A temperature axis's tick label: "40°C".
inline int formatAxisCelsius(double value, char* buff, int size, void* /*userData*/)
{
    const std::string text = UI::Format::formatCelsius(value);
    return std::snprintf(buff, static_cast<std::size_t>(size), "%s", text.c_str());
}

/// Sets up the right-hand ImAxis_Y2 from 0 to TEMPERATURE_SCALE_C for a temperature drawn beside another
/// scale (a disk's rates): labelled in @p color when @p withTicks (a full-size chart), bare in a grid cell,
/// which has no room for a second set of labels. Plot the line between ImPlot::SetAxes(ImAxis_X1, ImAxis_Y2)
/// and ImPlot::SetAxes(ImAxis_X1, ImAxis_Y1). Call right after the HistoryChart is constructed.
inline void setupTemperatureAxis(const ImVec4& color, bool withTicks)
{
    if (withTicks)
    {
        UI::Widgets::setupSecondaryRateAxis(TEMPERATURE_SCALE_C, formatAxisCelsius, color);
        return;
    }
    ImPlot::SetupAxis(ImAxis_Y2, nullptr, ImPlotAxisFlags_NoDecorations | ImPlotAxisFlags_Lock | ImPlotAxisFlags_Opposite);
    ImPlot::SetupAxisLimits(ImAxis_Y2, 0.0, TEMPERATURE_SCALE_C, ImPlotCond_Always);
}

/// The reading in @p data nearest the pointer at plot x @p mouseX, for a tooltip row; NaN where there is none.
[[nodiscard]] inline double valueAt(const PlotData& data, double mouseX)
{
    const std::optional<std::size_t> index = UI::Widgets::hoveredIndexFromPlotX(data.x, mouseX);
    return (index.has_value() && *index < data.y.size()) ? static_cast<double>(data.y[*index]) : std::numeric_limits<double>::quiet_NaN();
}

/// @p sensor's now bar (#5171): its reading in °C, filled as a share of TEMPERATURE_SCALE_C (as its line is drawn),
/// in @p color with the line's @p marker; hatched, with N/A, when it has no reading. @p label must outlive the bar.
[[nodiscard]] inline UI::Widgets::NowBar
temperatureBar(const Domain::HomedSensor& sensor, std::string_view label, const ImVec4& color, ImPlotMarker marker)
{
    const double celsius = sensor.reading.value;
    const bool available = std::isfinite(celsius);
    return UI::Widgets::NowBar{
        .valueText = UI::Format::formatCelsius(celsius),
        .label = label,
        .tooltipText = {},
        .value01 = available ? UI::Format::percent01(celsius / TEMPERATURE_SCALE_C * 100.0) : 0.0,
        .color = color,
        .marker = marker,
        .available = available,
    };
}

/// @p sensor's current temperature ("52°C"), or NaN-as-"N/A" when it has none.
[[nodiscard]] inline std::string currentCelsius(const Domain::HomedSensor* sensor)
{
    return UI::Format::formatCelsius(sensor != nullptr ? sensor->reading.value : std::numeric_limits<double>::quiet_NaN());
}

} // namespace App::SensorOverlay
