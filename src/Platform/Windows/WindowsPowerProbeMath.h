#pragma once

#include "Domain/SamplingConfig.h"
#include "Platform/BatteryCapacity.h"
#include "Platform/PowerTypes.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace Platform
{

// Note: BATTERY_FLAG_NO_BATTERY (0x80), BATTERY_FLAG_UNKNOWN (0xFF), and BATTERY_FLAG_CHARGING
// (0x08) are defined in the Windows SDK (winbase.h). Shared by hasBatteryFromFlag() and
// parsePowerStatus() below so both agree on what BatteryFlag means.
inline constexpr std::uint8_t BATTERY_FLAG_NO_BATTERY_BIT = 0x80;
inline constexpr std::uint8_t BATTERY_FLAG_UNKNOWN_VALUE = 0xFF;
inline constexpr std::uint8_t BATTERY_FLAG_CHARGING_BIT = 0x08;

/// Does this BatteryFlag value indicate a battery is present? Used for
/// PowerCapabilities::hasBattery, so it must stay consistent with parsePowerStatus() below:
/// BATTERY_FLAG_UNKNOWN (0xFF) is a distinct sentinel that also happens to have the
/// BATTERY_FLAG_NO_BATTERY bit (0x80) set, but parsePowerStatus() reports it as
/// BatteryState::Unknown, not NotPresent - so hasBattery must not be false here, or the
/// power-probe contract (hasBattery == false implies BatteryState::NotPresent) would be
/// violated whenever the OS reports an unknown battery flag.
[[nodiscard]] inline bool hasBatteryFromFlag(std::uint8_t batteryFlag)
{
    if (batteryFlag == BATTERY_FLAG_UNKNOWN_VALUE)
    {
        return true;
    }
    return (batteryFlag & BATTERY_FLAG_NO_BATTERY_BIT) == 0;
}

/// Pure parsing of a SYSTEM_POWER_STATUS snapshot into PowerCounters, extracted from
/// WindowsPowerProbe::read() so its battery-state/charge/time-remaining branches can be
/// unit tested with fabricated field values. CI runners have no battery, so these branches
/// never execute against a real GetSystemPowerStatus() result - taking the fields as plain
/// integers (rather than the SYSTEM_POWER_STATUS struct) keeps this header includable from
/// tests without pulling in windows.h.
/// @param acLineStatus SYSTEM_POWER_STATUS::ACLineStatus (1 = on AC)
/// @param batteryFlag SYSTEM_POWER_STATUS::BatteryFlag (BATTERY_FLAG_* bits; 0x80 = no
/// battery, 0xFF = unknown, 0x08 = charging)
/// @param batteryLifePercent SYSTEM_POWER_STATUS::BatteryLifePercent (0-100, or 255 = unknown)
/// @param batteryLifeTimeSec SYSTEM_POWER_STATUS::BatteryLifeTime (seconds, or 0xFFFFFFFF = unknown)
[[nodiscard]] inline PowerCounters
parsePowerStatus(std::uint8_t acLineStatus, std::uint8_t batteryFlag, std::uint8_t batteryLifePercent, std::uint32_t batteryLifeTimeSec)
{
    constexpr std::uint32_t BATTERY_LIFE_TIME_UNKNOWN = 0xFFFFFFFFU;

    PowerCounters counters;

    // BATTERY_FLAG_UNKNOWN (0xFF) is a distinct sentinel value, not a bitmask - it must be
    // checked before the NO_BATTERY bit test below, since 0xFF also has that bit set and
    // would otherwise always be misreported as NotPresent instead of Unknown.
    if (batteryFlag == BATTERY_FLAG_UNKNOWN_VALUE)
    {
        counters.state = BatteryState::Unknown;
    }
    // Check if battery is present
    else if ((batteryFlag & BATTERY_FLAG_NO_BATTERY_BIT) != 0)
    {
        counters.state = BatteryState::NotPresent;
        counters.isOnAc = true;
        return counters;
    }
    else if ((batteryFlag & BATTERY_FLAG_CHARGING_BIT) != 0)
    {
        counters.state = BatteryState::Charging;
    }
    else if (batteryLifePercent == 100)
    {
        // Battery is at 100% - consider it full regardless of AC status
        counters.state = BatteryState::Full;
    }
    else if (acLineStatus == 1)
    {
        // On AC, not charging, below full: held by a charge limit or a paused charger. Linux
        // reports this as "Not charging"; both map to NotCharging, not Discharging (#1158).
        counters.state = BatteryState::NotCharging;
    }
    else
    {
        counters.state = BatteryState::Discharging;
    }

    // Parse AC line status (the NO_BATTERY early return above always forces isOnAc=true instead)
    counters.isOnAc = (acLineStatus == 1);

    // Battery charge percentage (0-100, or 255 for unknown)
    if (batteryLifePercent <= 100)
    {
        counters.chargePercent = static_cast<int>(batteryLifePercent);
    }
    else
    {
        counters.chargePercent = -1;
    }

    // Time remaining in seconds. GetSystemPowerStatus gives no time to full while charging, so
    // timeToFullSec stays 0 here; WindowsPowerProbe works it out from the battery's status (#4030).
    if (batteryLifeTimeSec != BATTERY_LIFE_TIME_UNKNOWN && counters.state == BatteryState::Discharging)
    {
        counters.timeToEmptySec = batteryLifeTimeSec;
    }

    return counters;
}

/// What the battery device reported (WindowsBatteryInfo.h's BatteryInfo), as
/// powerCapabilitiesFrom() takes it, so that stays includable without windows.h.
struct BatteryDetailsReported
{
    bool found = false; ///< A battery answered IOCTL_BATTERY_QUERY_INFORMATION
    double designWh = 0.0;
    double fullChargeWh = 0.0;
    int healthPercent = -1;
    std::uint64_t cycleCount = 0; ///< 0 is the driver's "no cycle counter"
    bool hasTechnology = false;
    // IOCTL_BATTERY_QUERY_STATUS's live figures (#4030): offered once a cached battery has given them
    bool hasPowerRate = false;
    bool hasChargeCapacity = false;
    bool hasVoltage = false;
};

/// WindowsPowerProbe's capabilities from one GetSystemPowerStatus snapshot and the battery device's
/// latest answer. Recomputed on every read (#2413), so a battery inserted after start, or details the
/// device first answered late, are offered. With no battery (hasBatteryFromFlag() false, the
/// NotPresent state, #2408) nothing is offered, whatever the device last said. GetSystemPowerStatus
/// has no live capacity, rate or voltage; those come from the battery's status (#4030). Each device
/// fact is offered only when the battery gave it: relative-unit capacities are not Wh, and a cycle
/// count of 0 is the driver's "no counter". The time estimates are offered when GetSystemPowerStatus
/// has a time left, or when the status gives the rate and remaining Wh a time to full is worked from.
[[nodiscard]] inline PowerCapabilities powerCapabilitiesFrom(std::uint8_t batteryFlag,
                                                             std::uint8_t batteryLifePercent,
                                                             std::uint32_t batteryLifeTimeSec,
                                                             const BatteryDetailsReported& details) noexcept
{
    constexpr std::uint32_t BATTERY_LIFE_TIME_UNKNOWN = 0xFFFFFFFFU;

    PowerCapabilities caps;
    caps.hasBattery = hasBatteryFromFlag(batteryFlag);
    if (!caps.hasBattery)
    {
        return caps;
    }
    caps.hasChargePercent = batteryLifePercent <= 100;
    caps.hasDesignCapacity = details.found && details.designWh > 0.0 && details.fullChargeWh > 0.0;
    caps.hasHealthPercent = details.found && details.healthPercent >= 0;
    caps.hasCycleCount = details.found && details.cycleCount > 0;
    caps.hasTechnology = details.found && details.hasTechnology;
    caps.hasPowerRate = details.hasPowerRate;
    caps.hasChargeCapacity = details.hasChargeCapacity;
    caps.hasVoltage = details.hasVoltage;
    caps.hasTimeEstimates = batteryLifeTimeSec != BATTERY_LIFE_TIME_UNKNOWN ||
                            (details.hasPowerRate && details.hasChargeCapacity && details.fullChargeWh > 0.0);
    return caps;
}

// ---- Battery details (#1523): IOCTL_BATTERY_QUERY_INFORMATION's BATTERY_INFORMATION fields ----

/// BATTERY_CAPACITY_RELATIVE (poclass.h): the capacities are relative units, not mWh.
inline constexpr std::uint32_t BATTERY_CAPACITY_RELATIVE_BIT = 0x40000000U;
/// BATTERY_UNKNOWN_CAPACITY (poclass.h)
inline constexpr std::uint32_t BATTERY_CAPACITY_UNKNOWN_VALUE = 0xFFFFFFFFU;

/// BATTERY_INFORMATION::Chemistry, four bytes and not NUL-terminated, as the text Linux's
/// power_supply "technology" uses ("LION" -> "Li-ion"), ignoring case. An unlisted code is returned
/// as reported; one that is blank or not printable ASCII is empty (unknown).
[[nodiscard]] inline std::string chemistryText(std::string_view code)
{
    while (!code.empty() && (code.back() == '\0' || code.back() == ' '))
    {
        code.remove_suffix(1);
    }
    if (code.empty() || !std::ranges::all_of(code, [](char c) { return c > ' ' && c < 0x7F; }))
    {
        return {};
    }
    std::string upper(code);
    std::ranges::transform(upper, upper.begin(), [](char c) { return (c >= 'a' && c <= 'z') ? static_cast<char>(c - 'a' + 'A') : c; });
    constexpr std::array<std::array<std::string_view, 2>, 8> NAMES{
        {
            {"LION", "Li-ion"},
            {"LI-I", "Li-ion"},
            {"LIP", "Li-poly"},
            {"PBAC", "Lead-acid"},
            {"NICD", "NiCd"},
            {"NIMH", "NiMH"},
            {"NIZN", "NiZn"},
            {"RAM", "Alkaline-manganese"},
        },
    };
    const auto known = std::ranges::find(NAMES, std::string_view(upper), [](const auto& name) { return name[0]; });
    return known != NAMES.end() ? std::string((*known)[1]) : std::string(code);
}

/// A BATTERY_INFORMATION capacity (mWh) as Wh; 0 when it is not a known mWh figure: relative units
/// (whose scale is the driver's own), zero or BATTERY_UNKNOWN_CAPACITY.
[[nodiscard]] constexpr double capacityWh(std::uint32_t capacity, std::uint32_t capabilities) noexcept
{
    const bool known = (capabilities & BATTERY_CAPACITY_RELATIVE_BIT) == 0 && capacity != BATTERY_CAPACITY_UNKNOWN_VALUE;
    return known ? static_cast<double>(capacity) / 1000.0 : 0.0;
}

/// One battery's BATTERY_INFORMATION capacity fields, as combineBatteryCapacities() takes them.
struct BatteryCapacityReading
{
    std::uint32_t designed = 0;     ///< DesignedCapacity
    std::uint32_t fullCharged = 0;  ///< FullChargedCapacity
    std::uint32_t capabilities = 0; ///< Capabilities (BATTERY_CAPACITY_RELATIVE_BIT)
    std::uint64_t cycleCount = 0;   ///< CycleCount; 0 is "no cycle counter"
};

/// Every battery's capacity facts together.
struct BatteryCapacityTotals
{
    bool relativeCapacity = false; ///< Every battery reports relative units: no Wh figure is known
    double designWh = 0.0;
    double fullChargeWh = 0.0;
    int healthPercent = -1;
    std::uint64_t cycleCount = 0;
    /// The full-charge Wh of every battery, for the time to full (#5315): unlike fullChargeWh it has no battery left
    /// out, so it covers the packs whose charge is in the live sum. Only meaningful when everyFullChargeKnown.
    double allFullChargeWh = 0.0;
    bool everyFullChargeKnown = false; ///< Every battery gave a known, positive full-charge capacity in mWh
};

/// The batteries' capacities combined (#2151), so they describe the same packs as
/// GetSystemPowerStatus's charge percent, which covers every battery, by the rule Linux uses too
/// (combinePackCapacities(), #2409): design and full-charge Wh are the sums over the packs that report
/// both as known mWh, and health comes from those sums. Relative-unit packs are skipped. The cycle
/// count is the most-cycled pack's.
[[nodiscard]] inline BatteryCapacityTotals combineBatteryCapacities(std::span<const BatteryCapacityReading> batteries)
{
    BatteryCapacityTotals totals;
    totals.relativeCapacity = !batteries.empty();
    std::vector<PackCapacity> capacities;
    capacities.reserve(batteries.size());
    bool everyFullKnown = !batteries.empty();
    for (const BatteryCapacityReading& battery : batteries)
    {
        totals.cycleCount = std::max(totals.cycleCount, battery.cycleCount);
        const double fullWh = capacityWh(battery.fullCharged, battery.capabilities); // 0 for relative units too
        if (fullWh > 0.0)
        {
            totals.allFullChargeWh += fullWh;
        }
        else
        {
            everyFullKnown = false;
        }
        if ((battery.capabilities & BATTERY_CAPACITY_RELATIVE_BIT) != 0)
        {
            continue;
        }
        totals.relativeCapacity = false;
        capacities.push_back(PackCapacity{
            .fullCharge = fullWh,
            .design = capacityWh(battery.designed, battery.capabilities),
        });
    }
    totals.everyFullChargeKnown = everyFullKnown;
    const CombinedCapacity combined = combinePackCapacities(capacities);
    totals.designWh = combined.design;
    totals.fullChargeWh = combined.fullCharge;
    totals.healthPercent = combined.healthPercent;
    return totals;
}

// ---- Battery status (#4030): IOCTL_BATTERY_QUERY_STATUS's BATTERY_STATUS fields ----

/// BATTERY_UNKNOWN_RATE (poclass.h), as BATTERY_STATUS::Rate (a LONG) reads it
inline constexpr std::int32_t BATTERY_RATE_UNKNOWN_VALUE = static_cast<std::int32_t>(0x80000000U);
/// BATTERY_UNKNOWN_VOLTAGE (poclass.h)
inline constexpr std::uint32_t BATTERY_VOLTAGE_UNKNOWN_VALUE = 0xFFFFFFFFU;

/// Whether the battery device is due another read @p sinceLast after the last one: soon while a battery is missing
/// from it (#4054), else only now and then.
[[nodiscard]] constexpr bool batteryRereadDue(std::chrono::steady_clock::duration sinceLast, bool batteryMissing) noexcept
{
    return sinceLast >= std::chrono::seconds{batteryMissing ? Domain::Sampling::BATTERY_INFO_RETRY_SECONDS
                                                            : Domain::Sampling::BATTERY_INFO_REFRESH_SECONDS};
}

/// One battery's BATTERY_STATUS, as combineBatteryStatus() takes it.
struct BatteryStatusReading
{
    std::int32_t rate = BATTERY_RATE_UNKNOWN_VALUE;          ///< Rate: mW, negative while discharging
    std::uint32_t capacity = BATTERY_CAPACITY_UNKNOWN_VALUE; ///< Capacity: the remaining charge, mWh
    std::uint32_t voltage = BATTERY_VOLTAGE_UNKNOWN_VALUE;   ///< Voltage: mV
    bool relative = false; ///< BATTERY_CAPACITY_RELATIVE: the capacity and rate are the driver's own units
};

/// Every battery's status together, in PowerCounters' units and signs (LinuxPowerProbe's).
struct BatteryStatusTotals
{
    bool hasPowerRate = false;
    bool everyRateKnown = false; ///< powerNowW counts every battery (#4054)
    double powerNowW = 0.0;      ///< Positive while discharging, negative while charging
    bool hasChargeCapacity = false;
    double chargeNowWh = 0.0;
    bool hasVoltage = false;
    std::uint64_t voltageMv = 0;
};

/// The batteries' status combined by LinuxPowerProbe::combinePacks()'s rules (#2319, #2409):
/// - Rate: the sum of the known rates, as watts with Linux's sign (positive = power going out); offered
///   when any battery gives one.
/// - Remaining charge: the sum in Wh, only when every battery gives a known mWh figure, so a battery
///   whose charge is unknown or in relative units neither drops out of the sum nor inflates it.
/// - Voltage: the first battery's that reports one, as a combined voltage would mean nothing.
/// Relative-unit batteries give no rate or charge: their scale is the driver's own.
[[nodiscard]] inline BatteryStatusTotals combineBatteryStatus(std::span<const BatteryStatusReading> batteries) noexcept
{
    BatteryStatusTotals totals;
    if (batteries.empty())
    {
        return totals;
    }
    std::int64_t rateMw = 0;
    std::uint64_t capacityMwh = 0;
    bool everyCapacityKnown = true;
    bool everyRateKnown = true;
    for (const BatteryStatusReading& battery : batteries)
    {
        if (!battery.relative && battery.rate != BATTERY_RATE_UNKNOWN_VALUE)
        {
            totals.hasPowerRate = true;
            rateMw += battery.rate;
        }
        else
        {
            everyRateKnown = false;
        }
        if (battery.relative || battery.capacity == BATTERY_CAPACITY_UNKNOWN_VALUE)
        {
            everyCapacityKnown = false;
        }
        else
        {
            capacityMwh += battery.capacity;
        }
    }
    // Windows' rate is negative while discharging; PowerCounters' is positive then (#1158)
    totals.powerNowW = totals.hasPowerRate ? -static_cast<double>(rateMw) / 1000.0 : 0.0;
    totals.everyRateKnown = everyRateKnown;
    totals.hasChargeCapacity = everyCapacityKnown;
    totals.chargeNowWh = everyCapacityKnown ? static_cast<double>(capacityMwh) / 1000.0 : 0.0;
    for (const BatteryStatusReading& battery : batteries)
    {
        if (battery.voltage != BATTERY_VOLTAGE_UNKNOWN_VALUE && battery.voltage > 0)
        {
            totals.hasVoltage = true;
            totals.voltageMv = battery.voltage;
            break;
        }
    }
    return totals;
}

/// Takes @p published (a Domain::WorkerPublication) into @p facts when it is newer than @p takenVersion,
/// and advances @p takenVersion to it. All or nothing: the value is copied first, and only once that has
/// succeeded is it moved into @p facts and the version marked taken. A copy that throws (no memory for
/// the battery's strings) changes nothing, so the same publication is taken on the next try rather than
/// skipped for good (#3343). @return Whether it was newer, and so taken.
template<typename Publication, typename Snapshot>
[[nodiscard]] bool takeNewerPublication(const Publication& published, Snapshot& facts, std::uint64_t& takenVersion)
{
    static_assert(std::is_nothrow_move_assignable_v<Snapshot>, "the move after the copy must not throw");
    if (published.version == takenVersion)
    {
        return false;
    }
    Snapshot copy = published.value; // may throw: nothing has changed yet
    facts = std::move(copy);
    takenVersion = published.version;
    return true;
}

} // namespace Platform
