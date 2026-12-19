#pragma once

#include <cstdint>
#include <string>

namespace Platform
{

/// Battery/power supply state
enum class BatteryState : std::uint8_t
{
    Unknown = 0,
    Charging,
    Discharging,
    Full,
    NotPresent,
    NotCharging, // Plugged in but held below full (a charge threshold, or the charger is paused)
};

/// Raw power/battery counters from OS.
/// Probes populate this; domain may compute rates or trends.
struct PowerCounters
{
    // Battery state
    BatteryState state = BatteryState::Unknown;
    bool isOnAc = false; // Connected to AC power

    // Battery percentage (0-100, or -1 if unavailable)
    int chargePercent = -1;

    // Battery charge/capacity in Wh (fractional values like 45.5 Wh)
    double chargeNowWh = 0.0;
    double chargeFullWh = 0.0;
    double chargeDesignWh = 0.0;

    // Power consumption/rate in Watts or milliwatts (platform dependent)
    // Positive = discharging/consuming, negative = charging
    double powerNowW = 0.0;

    // Whether this reading gave the rate and the remaining charge, so that a 0 above is a real zero (#4054), and a sum
    // over several batteries counts every one of them. The capabilities say only that the platform offers them.
    bool gaveRate = false;
    bool gaveCharge = false;
    // Whether powerNowW's sign is the battery's. Windows' always is; Linux's drivers give only the size, so there it
    // is known only while every battery that gives a rate says it's charging or discharging.
    bool rateDirectionKnown = false;

    // Remaining time estimates in seconds (or 0 if unavailable)
    std::uint64_t timeToEmptySec = 0;
    std::uint64_t timeToFullSec = 0;
    // Whether the probe worked that estimate out from the charge and the rate, not took it from the OS (#5315). A computed
    // one is checked against the reading it came from (Domain/BatteryTime.h) and dropped when that was partial.
    bool timeToEmptyComputed = false;
    bool timeToFullComputed = false;
    // The full capacity a computed time to full was worked out against: every battery's in the charge sum, which can be
    // more than chargeFullWh's display sum (that leaves out a pack without both capacities, #1523). The check in
    // Domain/BatteryTime.h re-runs with it; 0 (unknown) drops the time, so a probe that sets timeToFullComputed sets it.
    double timeToFullCapacityWh = 0.0;

    // Voltage (mV)
    std::uint64_t voltageNowMv = 0;
    // The battery it was read from, by the platform's own name for it ("BAT0"); empty when there's none to give
    std::string voltageBattery;

    // Battery technology/chemistry (e.g., "Li-ion", "Li-poly")
    std::string technology;

    // Battery model/manufacturer
    std::string model;
    std::string manufacturer;

    // Cycle count (if available)
    std::uint64_t cycleCount = 0;

    // Health percentage (0-100, or -1 if unavailable)
    // Calculated as (charge_full / charge_full_design) * 100
    int healthPercent = -1;
};

/// Reports what this platform's power probe supports.
struct PowerCapabilities
{
    bool hasBattery = false;
    bool hasChargePercent = false;
    bool hasChargeCapacity = false;
    bool hasPowerRate = false;
    bool hasTimeEstimates = false;
    bool hasVoltage = false;
    bool hasTechnology = false;
    bool hasCycleCount = false;
    bool hasHealthPercent = false;
    bool hasDesignCapacity = false; // chargeDesignWh and chargeFullWh (#1523)
};

} // namespace Platform
