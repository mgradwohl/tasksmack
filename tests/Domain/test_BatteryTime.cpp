#include "Domain/BatteryTime.h"

#include <gtest/gtest.h>

using Domain::BatteryTimeInputs;
using Domain::BatteryTimeKind;
using Domain::computeBatteryTimeSec;

namespace
{
BatteryTimeInputs charging()
{
    return {
        .gaveCharge = true, .gaveRate = true, .rateDirectionKnown = true, .chargeNowWh = 40.0, .chargeFullWh = 100.0, .powerNowW = -8.0};
}

BatteryTimeInputs discharging()
{
    return {.gaveCharge = true, .gaveRate = true, .rateDirectionKnown = true, .chargeNowWh = 40.0, .chargeFullWh = 100.0, .powerNowW = 4.0};
}
} // namespace

TEST(BatteryTimeTest, ACompleteReadingGivesBothDurations)
{
    EXPECT_EQ(computeBatteryTimeSec(BatteryTimeKind::ToFull, charging()), 27'000U);
    EXPECT_EQ(computeBatteryTimeSec(BatteryTimeKind::ToEmpty, discharging()), 36'000U);
}

TEST(BatteryTimeTest, EveryMissingInputGivesNoDuration)
{
    for (const BatteryTimeKind kind : {BatteryTimeKind::ToFull, BatteryTimeKind::ToEmpty})
    {
        const BatteryTimeInputs base = kind == BatteryTimeKind::ToFull ? charging() : discharging();
        ASSERT_TRUE(computeBatteryTimeSec(kind, base).has_value());

        BatteryTimeInputs in = base;
        in.gaveCharge = false;
        EXPECT_FALSE(computeBatteryTimeSec(kind, in)) << "no charge reading";
        in = base;
        in.gaveRate = false;
        EXPECT_FALSE(computeBatteryTimeSec(kind, in)) << "no rate reading";
        in = base;
        in.rateDirectionKnown = false;
        EXPECT_FALSE(computeBatteryTimeSec(kind, in)) << "no known direction";
    }
    BatteryTimeInputs in = charging();
    in.chargeFullWh = 0.0;
    EXPECT_FALSE(computeBatteryTimeSec(BatteryTimeKind::ToFull, in)) << "no full capacity";
    in = discharging();
    in.chargeNowWh = 0.0;
    EXPECT_FALSE(computeBatteryTimeSec(BatteryTimeKind::ToEmpty, in)) << "no charge left to run down";
    in = discharging();
    in.chargeFullWh = 0.0;
    EXPECT_TRUE(computeBatteryTimeSec(BatteryTimeKind::ToEmpty, in)) << "time to empty needs no full capacity";
}

TEST(BatteryTimeTest, ARecoveredReadingGivesADurationAgain)
{
    BatteryTimeInputs in = charging();
    in.gaveRate = false;
    EXPECT_FALSE(computeBatteryTimeSec(BatteryTimeKind::ToFull, in));
    in.gaveRate = true;
    EXPECT_EQ(computeBatteryTimeSec(BatteryTimeKind::ToFull, in), 27'000U);
}

TEST(BatteryTimeTest, AZeroOrWrongWayRateGivesNoDuration)
{
    BatteryTimeInputs in = charging();
    in.powerNowW = 0.0;
    EXPECT_FALSE(computeBatteryTimeSec(BatteryTimeKind::ToFull, in));
    EXPECT_FALSE(computeBatteryTimeSec(BatteryTimeKind::ToEmpty, in));
    in.powerNowW = 8.0;
    EXPECT_FALSE(computeBatteryTimeSec(BatteryTimeKind::ToFull, in)) << "discharging";
    in = discharging();
    in.powerNowW = -4.0;
    EXPECT_FALSE(computeBatteryTimeSec(BatteryTimeKind::ToEmpty, in)) << "charging";
}
