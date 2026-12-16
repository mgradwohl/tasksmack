#pragma once

// The Overview's battery details rows: the live rate, remaining charge and voltage (#4054), design and full-charge
// capacity, wear, cycle count, chemistry, manufacturer and model (#1523), then the battery's own sensors (#4876). Pure
// (no ImGui calls), so unit-tested; CpuDetailsBlock::renderRows() draws them beneath the Battery chart. The serial
// number is an identifier and is never shown.

#include "App/Panels/CpuDetailsText.h"
#include "App/Panels/SensorText.h"
#include "Domain/SensorHomes.h"
#include "Domain/SystemSnapshot.h"
#include "Platform/ISystemInfoProbe.h"
#include "UI/Format.h"

#include <algorithm>
#include <cmath>
#include <format>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace App::BatteryDetailsText
{

inline constexpr std::string_view NOT_REPORTED_BY_SYSTEM = "Not reported for this battery on this system.";
inline constexpr std::string_view NOT_REPORTED_BY_BATTERY = "The battery did not report it.";
inline constexpr std::string_view IDLE_BATTERY = "The battery is neither charging nor discharging.";
inline constexpr std::string_view RATE_DIRECTION_UNKNOWN = "The battery did not say whether it is charging or discharging.";
inline constexpr std::string_view REMAINING_COVERS = "With more than one battery, the charge of them all.";
inline constexpr std::string_view FULL_CHARGE_COVERS =
    "With more than one battery, those that also report a design capacity, so it can be less than the remaining charge.";
inline constexpr std::string_view VOLTAGE_COVERS = "With more than one battery, the first one's that reports it.";
inline constexpr std::string_view VOLTAGE_LABEL = "Voltage";

/// Wear: the share of the design capacity the battery can no longer hold, 1 - full / design, as a
/// percentage. 0 when it holds its design capacity or more; nullopt unless both are known (> 0).
[[nodiscard]] inline std::optional<double> wearPercent(double fullChargeWh, double designWh) noexcept
{
    if (!(designWh > 0.0) || !(fullChargeWh > 0.0))
    {
        return std::nullopt;
    }
    return std::max(0.0, (1.0 - (fullChargeWh / designWh)) * 100.0);
}

/// A row: `value` when the platform reports this fact and the battery gave it (non-empty), else a
/// muted dash whose tooltip says which of the two is missing.
[[nodiscard]] inline CpuDetailsText::Row fact(std::string_view label, bool reported, std::string value)
{
    if (reported && !value.empty())
    {
        return {.label = label, .value = std::move(value), .available = true, .tooltip = {}};
    }
    return {
        .label = label,
        .value = std::string(CpuDetailsText::UNAVAILABLE_TEXT),
        .available = false,
        .tooltip = std::string(reported ? NOT_REPORTED_BY_BATTERY : NOT_REPORTED_BY_SYSTEM),
    };
}

/// The rate row (#4054): "Charging at 20.0 W", "Discharging at 12.5 W", "8.0 W" when only the rate's size is known, or
/// "0.0 W". The direction is the rate's, not the state's: Windows calls a battery at 100 % full while it drains, and
/// reads its state and rate in two calls.
[[nodiscard]] inline CpuDetailsText::Row rateRow(const Domain::PowerStatus& power)
{
    if (!power.powerWatts)
    {
        return fact("Rate", power.reportsRate, {});
    }
    const double watts = UI::Format::roundHalfAwayFromZero(std::abs(*power.powerWatts), 1);
    const std::string text = UI::Format::formatFixedLocalized(watts, 1, " W");
    if (!(watts > 0.0))
    {
        CpuDetailsText::Row row = fact("Rate", power.reportsRate, text);
        if (row.available && (power.isFull || power.isNotCharging))
        {
            row.tooltip = IDLE_BATTERY;
        }
        return row;
    }
    if (power.rateDirectionKnown)
    {
        return fact("Rate", power.reportsRate, std::format("{} at {}", *power.powerWatts < 0.0 ? "Charging" : "Discharging", text));
    }
    CpuDetailsText::Row row = fact("Rate", power.reportsRate, text);
    if (row.available)
    {
        row.tooltip = RATE_DIRECTION_UNKNOWN;
    }
    return row;
}

/// The rows for a battery-equipped machine, in display order. Every row is always present, so the
/// block keeps its shape whatever the battery reports.
[[nodiscard]] inline std::vector<CpuDetailsText::Row> buildRows(const Domain::PowerStatus& power)
{
    const auto wattHours = [](double wh)
    {
        return wh > 0.0 ? UI::Format::formatFixedLocalized(UI::Format::roundHalfAwayFromZero(wh, 1), 1, " Wh") : std::string();
    };
    const std::optional<double> wear = wearPercent(power.fullChargeCapacityWh, power.designCapacityWh);

    std::vector<CpuDetailsText::Row> rows;
    rows.reserve(10);
    rows.push_back(rateRow(power));
    rows.push_back(fact("Remaining",
                        power.reportsRemaining,
                        power.remainingWh
                            ? UI::Format::formatFixedLocalized(UI::Format::roundHalfAwayFromZero(*power.remainingWh, 1), 1, " Wh")
                            : std::string()));
    if (rows.back().available)
    {
        rows.back().tooltip = REMAINING_COVERS; // The probes' sums cover different packs (#2409)
    }
    rows.push_back(fact(
        VOLTAGE_LABEL, power.reportsVoltage, power.voltageV ? UI::Format::formatFixedLocalized(*power.voltageV, 2, " V") : std::string()));
    if (rows.back().available)
    {
        rows.back().tooltip = VOLTAGE_COVERS;
    }
    rows.push_back(fact("Design capacity", power.reportsCapacity, wattHours(power.designCapacityWh)));
    rows.push_back(fact("Full charge", power.reportsCapacity, wattHours(power.fullChargeCapacityWh)));
    if (rows.back().available)
    {
        rows.back().tooltip = FULL_CHARGE_COVERS; // The probes' sums cover different packs (#2409)
    }
    rows.push_back(fact("Wear", power.reportsCapacity, wear ? UI::Format::formatPercent(*wear) : std::string()));
    rows.back().tooltip =
        wear ? "Share of the design capacity the battery can no longer hold." : "Needs both the design and the full-charge capacity.";
    rows.push_back(
        fact("Cycles", power.reportsCycleCount, power.cycleCount > 0 ? UI::Format::formatIntLocalized(power.cycleCount) : std::string()));
    rows.push_back(fact("Chemistry", power.reportsTechnology, power.technology));
    // No capability flag: the platform reports them whenever the battery does
    rows.push_back(fact("Manufacturer", true, power.manufacturer));
    rows.push_back(fact("Model", true, power.model));
    return rows;
}

/// The row label for a battery sensor of @p kind (#4876): a constant, as Row::label is a view.
[[nodiscard]] constexpr std::string_view sensorRowLabel(Platform::SensorKind kind) noexcept
{
    switch (kind) // LCOV_EXCL_LINE - covers every enum value
    {
    case Platform::SensorKind::Temperature:
        return "Temperature";
    case Platform::SensorKind::Fan:
        return "Fan";
    case Platform::SensorKind::Voltage:
        return VOLTAGE_LABEL;
    case Platform::SensorKind::Current:
        return "Current";
    case Platform::SensorKind::Power:
        return "Power";
    }
    return "Sensor"; // LCOV_EXCL_LINE - covers every enum value
}

/// The battery's own sensors (#4876, Domain::SensorHomes::battery) as rows after buildRows()' ("Temperature:
/// 30.6 °C", "Voltage: 12.97 V", "Current: 0.40 A"), each with its range since TaskSmack started once it moved,
/// and the driver's name for it as the tooltip. A voltage sensor of @p voltageBattery
/// (PowerStatus::voltageBattery) replaces buildRows()' Voltage row (#4054): it's the same figure, with its range. Any
/// voltage sensor replaces the row when it's a dash.
inline void
appendSensorRows(std::span<const Domain::HomedSensor> sensors, std::string_view voltageBattery, std::vector<CpuDetailsText::Row>& rows)
{
    // The kernel names a battery's hwmon device after it, with its dashes as underscores
    std::string hwmonName(voltageBattery);
    std::ranges::replace(hwmonName, '-', '_');
    const auto replaces = [&](const CpuDetailsText::Row& row)
    {
        return row.label == VOLTAGE_LABEL &&
               std::ranges::any_of(
                   sensors,
                   [&](const Domain::HomedSensor& sensor)
                   { return sensor.reading.kind == Platform::SensorKind::Voltage && (!row.available || sensor.deviceName == hwmonName); });
    };
    std::erase_if(rows, replaces);
    for (const Domain::HomedSensor& sensor : sensors)
    {
        std::string value = SensorOverlay::formatValue(sensor.reading);
        if (sensor.range.has_value() && sensor.range->samples >= 2 && sensor.range->max > sensor.range->min)
        {
            Platform::SensorReading bound = sensor.reading;
            bound.value = sensor.range->min;
            const std::string min = SensorOverlay::formatValue(bound);
            bound.value = sensor.range->max;
            value += std::format(" (min {}, max {})", min, SensorOverlay::formatValue(bound));
        }
        rows.push_back({
            .label = sensorRowLabel(sensor.reading.kind),
            .value = std::move(value),
            .available = true,
            .tooltip = std::format("{}: {}", sensor.deviceName, sensor.reading.label),
        });
    }
}

} // namespace App::BatteryDetailsText
