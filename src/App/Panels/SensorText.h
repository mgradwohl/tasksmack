#pragma once

// A sensor's reading as short text (#4876), for the component tabs that show it: the CPU Cores tab's line of
// CPU sensors, the battery's rows, a GPU's sensors. Pure (no ImGui calls), so unit-tested.

#include "Domain/SensorHomes.h"
#include "Platform/ISystemInfoProbe.h"
#include "UI/Format.h"

#include <format>
#include <span>
#include <string>

namespace App::SensorOverlay
{

/// @p reading's value, short, in its unit: "52°C", "1180 RPM", "12.97 V", "0.40 A", "15.2 W".
[[nodiscard]] inline std::string formatValue(const Platform::SensorReading& reading)
{
    switch (reading.kind) // LCOV_EXCL_LINE - covers every enum value
    {
    case Platform::SensorKind::Temperature:
        return UI::Format::formatCelsius(reading.value);
    case Platform::SensorKind::Fan:
        return std::format("{:.0f} RPM", reading.value);
    case Platform::SensorKind::Voltage:
        return UI::Format::formatFixedLocalized(reading.value, 2, " V");
    case Platform::SensorKind::Current:
        return UI::Format::formatFixedLocalized(reading.value, 2, " A");
    case Platform::SensorKind::Power:
        return UI::Format::formatFixedLocalized(reading.value, 1, " W");
    }
    return {}; // LCOV_EXCL_LINE - covers every enum value
}

/// "Package id 0 59°C · x86_pkg_temp 58°C": each of @p sensors by its label and short value, as one line.
[[nodiscard]] inline std::string summaryLine(std::span<const Domain::HomedSensor> sensors)
{
    std::string text;
    for (const Domain::HomedSensor& sensor : sensors)
    {
        if (!text.empty())
        {
            text += " \u00B7 ";
        }
        text += sensor.reading.label;
        text += ' ';
        text += formatValue(sensor.reading);
    }
    return text;
}

} // namespace App::SensorOverlay
