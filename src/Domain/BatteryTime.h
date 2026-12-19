#pragma once

// The one check for a battery time that is computed from the charge, the rate and a capacity (#5315). A time worked out
// from a partial reading (a rate that wasn't read this sample, a pack missing from the charge sum, a rate with no known
// direction) is a wrong time, so it is no time. A time the OS gives directly is not computed here and is never gated by this.

#include <cstdint>
#include <optional>

namespace Domain
{

/// Which duration is computed: the time until the charge is full, or until it is empty.
enum class BatteryTimeKind : std::uint8_t
{
    ToFull,
    ToEmpty,
};

/// The probe's reading, as plain flags and values (Platform::PowerCounters' fields of the same names).
struct BatteryTimeInputs
{
    bool gaveCharge = false;         // chargeNowWh is this sample's reading, summed over every pack
    bool gaveRate = false;           // powerNowW is this sample's reading, summed over every pack
    bool rateDirectionKnown = false; // powerNowW's sign says whether the battery charges or discharges
    double chargeNowWh = 0.0;
    double chargeFullWh = 0.0; // the full-charge capacity of every pack in the charge sum; needed only for ToFull
    double powerNowW = 0.0;    // positive while discharging, negative while charging
};

/// A rate smaller than this, in watts, is no rate to divide by.
inline constexpr double BATTERY_TIME_MIN_RATE_W = 0.1;

/// @return The computed duration in seconds, or nullopt when the reading is partial or no time applies: no current
/// charge or rate, an unknown direction, a rate of about zero or the wrong way round, no full capacity above the
/// charge (ToFull) or no charge left (ToEmpty).
[[nodiscard]] constexpr std::optional<std::uint64_t> computeBatteryTimeSec(BatteryTimeKind kind, const BatteryTimeInputs& in) noexcept
{
    if (!in.gaveCharge || !in.gaveRate || !in.rateDirectionKnown)
    {
        return std::nullopt;
    }
    if (!(in.chargeNowWh >= 0.0))
    {
        return std::nullopt;
    }
    if (kind == BatteryTimeKind::ToEmpty)
    {
        if (!(in.powerNowW > BATTERY_TIME_MIN_RATE_W) || !(in.chargeNowWh > 0.0))
        {
            return std::nullopt;
        }
        return static_cast<std::uint64_t>((in.chargeNowWh / in.powerNowW) * 3600.0);
    }
    if (!(in.powerNowW < -BATTERY_TIME_MIN_RATE_W) || !(in.chargeFullWh > in.chargeNowWh))
    {
        return std::nullopt;
    }
    return static_cast<std::uint64_t>(((in.chargeFullWh - in.chargeNowWh) / -in.powerNowW) * 3600.0);
}

} // namespace Domain
