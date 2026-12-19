/// @file test_LinuxPowerProbe.cpp
/// @brief Tests for Platform::LinuxPowerProbe
///
/// Contains two test suites:
///   1. Integration tests that interact with the real /sys/class/power_supply filesystem.
///   2. Unit tests that use a synthetic sysfs directory tree in /tmp, covering battery
///      states and probe logic paths that cannot be reached on real hardware (e.g. CI).

#include <gtest/gtest.h>

#if defined(__linux__) && __has_include(<unistd.h>)

#include "BatteryReadCases.h"
#include "Platform/Linux/LinuxPowerProbe.h"
#include "Platform/PowerTypes.h"
#include "Platform/Windows/WindowsPowerProbeMath.h"

#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <utility>

#include <unistd.h>

namespace Platform
{
namespace
{

// =============================================================================
// Integration Tests (real /sys/class/power_supply)
// =============================================================================

TEST(LinuxPowerProbeTest, ConstructsSuccessfully)
{
    EXPECT_NO_THROW({ LinuxPowerProbe probe; });
}

TEST(LinuxPowerProbeTest, CapabilitiesReportedCorrectly)
{
    LinuxPowerProbe probe;
    auto caps = probe.capabilities();

    // If there's no battery, most other capabilities should be false
    if (!caps.hasBattery)
    {
        EXPECT_FALSE(caps.hasChargePercent);
        EXPECT_FALSE(caps.hasChargeCapacity);
    }
}

TEST(LinuxPowerProbeTest, ReadSucceeds)
{
    LinuxPowerProbe probe;
    PowerCounters counters;

    EXPECT_NO_THROW({ counters = probe.read(); });

    // Verify basic structure validity
    auto caps = probe.capabilities();
    if (caps.hasBattery)
    {
        // If battery is present, charge percent should be valid range or -1
        EXPECT_TRUE(counters.chargePercent == -1 || (counters.chargePercent >= 0 && counters.chargePercent <= 100));

        // Battery state should be one of the valid states
        EXPECT_TRUE(counters.state == BatteryState::Unknown || counters.state == BatteryState::Charging ||
                    counters.state == BatteryState::Discharging || counters.state == BatteryState::Full ||
                    counters.state == BatteryState::NotCharging || counters.state == BatteryState::NotPresent);
    }
    else
    {
        // No battery present. isOnAc is the adapter's report where there is one (#1109), so it may
        // be false on a battery-less host whose adapter reports offline; not asserted.
        EXPECT_EQ(counters.state, BatteryState::NotPresent);
    }
}

TEST(LinuxPowerProbeTest, MultipleReadsAreConsistent)
{
    LinuxPowerProbe probe;
    auto caps = probe.capabilities();

    if (!caps.hasBattery)
    {
        GTEST_SKIP() << "No battery detected, skipping consistency test";
    }

    auto counters1 = probe.read();
    auto counters2 = probe.read();

    // State should be consistent between quick successive reads
    EXPECT_EQ(counters1.state, counters2.state);
    EXPECT_EQ(counters1.isOnAc, counters2.isOnAc);

    // Charge percent shouldn't change dramatically in quick succession
    if (counters1.chargePercent >= 0 && counters2.chargePercent >= 0)
    {
        int diff = std::abs(counters1.chargePercent - counters2.chargePercent);
        EXPECT_LE(diff, 1) << "Charge percent changed too much between reads";
    }
}

// =============================================================================
// Battery State Validation
// =============================================================================

TEST(LinuxPowerProbeTest, BatteryStateIsValid)
{
    LinuxPowerProbe probe;
    auto counters = probe.read();
    auto caps = probe.capabilities();

    if (!caps.hasBattery)
    {
        GTEST_SKIP() << "No battery detected";
    }

    // AC status comes from the adapter and is independent of the battery's own state (#1109), so
    // only the battery-presence contract holds: a present battery never reports NotPresent.
    EXPECT_NE(counters.state, BatteryState::NotPresent);
}

TEST(LinuxPowerProbeTest, ChargePercentInValidRange)
{
    LinuxPowerProbe probe;
    auto counters = probe.read();
    auto caps = probe.capabilities();

    if (!caps.hasChargePercent)
    {
        GTEST_SKIP() << "Charge percent not available";
    }

    // Charge percent should be 0-100 or -1 (unavailable)
    EXPECT_TRUE(counters.chargePercent == -1 || (counters.chargePercent >= 0 && counters.chargePercent <= 100));
}

// =============================================================================
// Unit Tests — synthetic sysfs fixture
// =============================================================================

/// Fixture that creates a temporary sysfs-like directory tree for each test.
/// Battery devices are created by the individual tests using the helper methods.
class LinuxPowerProbeUnitTest : public ::testing::Test
{
  protected:
    std::filesystem::path m_SysRoot; // e.g. /tmp/tasksmack_power_test_<N>

    void SetUp() override
    {
        // Include PID and a per-process atomic counter so parallel test
        // processes (gtest_discover_tests can run cases concurrently) never
        // collide on the same temporary directory.
        static std::atomic<int> s_counter{0};
        const auto seq = s_counter.fetch_add(1, std::memory_order_relaxed);
        const auto name = "tasksmack_power_test_" + std::to_string(getpid()) + "_" + std::to_string(seq);
        m_SysRoot = std::filesystem::temp_directory_path() / name;
        std::filesystem::create_directories(m_SysRoot);
    }

    void TearDown() override
    {
        std::error_code ec;
        std::filesystem::remove_all(m_SysRoot, ec);
    }

    // Create a battery device subdirectory with a "type" file set to "Battery"
    // Returns the path to the created device directory.
    [[nodiscard]] std::filesystem::path makeBatteryDevice(const std::string& name) const
    {
        const auto devPath = m_SysRoot / name;
        std::filesystem::create_directories(devPath);
        writeFile(devPath / "type", "Battery");
        return devPath;
    }

    // Create a non-battery power supply device (e.g. AC adapter)
    [[nodiscard]] std::filesystem::path makeAcDevice(const std::string& name) const
    {
        const auto devPath = m_SysRoot / name;
        std::filesystem::create_directories(devPath);
        writeFile(devPath / "type", "Mains");
        return devPath;
    }

    static void writeFile(const std::filesystem::path& path, const std::string& content)
    {
        std::ofstream f(path);
        f << content << "\n";
    }
};

// -----------------------------------------------------------------------
// AC-only (no battery) scenarios
// -----------------------------------------------------------------------

TEST_F(LinuxPowerProbeUnitTest, AcOnly_NoDirectory_ReturnsNotPresent)
{
    // Power supply root directory does not exist at all
    const auto nonExistent = m_SysRoot / "nonexistent";
    LinuxPowerProbe probe(nonExistent.string());

    auto caps = probe.capabilities();
    EXPECT_FALSE(caps.hasBattery);

    auto counters = probe.read();
    EXPECT_EQ(counters.state, BatteryState::NotPresent);
    EXPECT_TRUE(counters.isOnAc);
}

TEST_F(LinuxPowerProbeUnitTest, AcOnly_EmptyDirectory_ReturnsNotPresent)
{
    // Directory exists but contains no entries
    LinuxPowerProbe probe(m_SysRoot.string());

    auto caps = probe.capabilities();
    EXPECT_FALSE(caps.hasBattery);

    auto counters = probe.read();
    EXPECT_EQ(counters.state, BatteryState::NotPresent);
    EXPECT_TRUE(counters.isOnAc);
}

TEST_F(LinuxPowerProbeUnitTest, AcOnly_OnlyAcAdapter_ReturnsNotPresent)
{
    // Directory only has an AC adapter (type = "Mains")
    [[maybe_unused]] const auto acPath = makeAcDevice("AC0");

    LinuxPowerProbe probe(m_SysRoot.string());

    auto caps = probe.capabilities();
    EXPECT_FALSE(caps.hasBattery);

    auto counters = probe.read();
    EXPECT_EQ(counters.state, BatteryState::NotPresent);
    EXPECT_TRUE(counters.isOnAc);
}

TEST_F(LinuxPowerProbeUnitTest, AcOnly_DeviceWithNoTypeFile_IsIgnored)
{
    // Device directory exists but has no "type" file
    std::filesystem::create_directories(m_SysRoot / "BAT0");

    LinuxPowerProbe probe(m_SysRoot.string());

    auto caps = probe.capabilities();
    EXPECT_FALSE(caps.hasBattery);
}

// -----------------------------------------------------------------------
// Battery state parsing
// -----------------------------------------------------------------------

TEST_F(LinuxPowerProbeUnitTest, Battery_Discharging_ReturnsCorrectState)
{
    const auto batPath = makeBatteryDevice("BAT0");
    writeFile(batPath / "status", "Discharging");
    writeFile(batPath / "capacity", "75");

    LinuxPowerProbe probe(m_SysRoot.string());

    EXPECT_TRUE(probe.capabilities().hasBattery);
    EXPECT_TRUE(probe.capabilities().hasChargePercent);

    auto counters = probe.read();
    EXPECT_EQ(counters.state, BatteryState::Discharging);
    EXPECT_FALSE(counters.isOnAc);
    EXPECT_EQ(counters.chargePercent, 75);
}

// #3431: time estimates are offered when the charge and the power rate are read, as read() works them out from
// those; a pack with only a percentage offers none.
TEST_F(LinuxPowerProbeUnitTest, TimeEstimatesAreOfferedWhenChargeAndPowerAreRead)
{
    const auto batPath = makeBatteryDevice("BAT0");
    writeFile(batPath / "status", "Discharging");
    writeFile(batPath / "capacity", "60");
    {
        LinuxPowerProbe percentOnly(m_SysRoot.string());
        static_cast<void>(percentOnly.read());
        EXPECT_FALSE(percentOnly.capabilities().hasTimeEstimates);
    }
    writeFile(batPath / "energy_now", "30000000");
    writeFile(batPath / "energy_full", "50000000");
    writeFile(batPath / "power_now", "10000000");
    LinuxPowerProbe probe(m_SysRoot.string());
    EXPECT_EQ(probe.read().timeToEmptySec, 3U * 3600U) << "30 Wh at 10 W";
    EXPECT_TRUE(probe.capabilities().hasTimeEstimates);
}

TEST_F(LinuxPowerProbeUnitTest, Battery_Charging_ReturnsCorrectState)
{
    const auto batPath = makeBatteryDevice("BAT0");
    writeFile(batPath / "status", "Charging");
    writeFile(batPath / "capacity", "50");

    LinuxPowerProbe probe(m_SysRoot.string());

    auto counters = probe.read();
    EXPECT_EQ(counters.state, BatteryState::Charging);
    EXPECT_TRUE(counters.isOnAc);
    EXPECT_EQ(counters.chargePercent, 50);
}

TEST_F(LinuxPowerProbeUnitTest, Battery_Full_ReturnsCorrectState)
{
    const auto batPath = makeBatteryDevice("BAT0");
    writeFile(batPath / "status", "Full");
    writeFile(batPath / "capacity", "100");

    LinuxPowerProbe probe(m_SysRoot.string());

    auto counters = probe.read();
    EXPECT_EQ(counters.state, BatteryState::Full);
    EXPECT_TRUE(counters.isOnAc);
    EXPECT_EQ(counters.chargePercent, 100);
}

TEST_F(LinuxPowerProbeUnitTest, Battery_NotCharging_ReportsNotCharging)
{
    // "Not charging": plugged in but held below full, typically by a charge threshold. It used to
    // map to Full, so an 80% battery showed "100%" (#1158).
    const auto batPath = makeBatteryDevice("BAT0");
    writeFile(batPath / "status", "Not charging");
    writeFile(batPath / "capacity", "80");

    LinuxPowerProbe probe(m_SysRoot.string());

    auto counters = probe.read();
    EXPECT_EQ(counters.state, BatteryState::NotCharging);
    EXPECT_EQ(counters.chargePercent, 80);
    EXPECT_TRUE(counters.isOnAc);
}

TEST_F(LinuxPowerProbeUnitTest, Battery_UnknownStatus_ReturnsUnknown)
{
    const auto batPath = makeBatteryDevice("BAT0");
    writeFile(batPath / "status", "Some_Unrecognised_State");
    writeFile(batPath / "capacity", "42");

    LinuxPowerProbe probe(m_SysRoot.string());

    auto counters = probe.read();
    EXPECT_EQ(counters.state, BatteryState::Unknown);
}

TEST_F(LinuxPowerProbeUnitTest, Battery_MissingStatusFile_StateIsUnknown)
{
    // Battery device exists but has no "status" file → empty string → Unknown
    const auto batPath = makeBatteryDevice("BAT0");
    writeFile(batPath / "capacity", "80");

    LinuxPowerProbe probe(m_SysRoot.string());

    EXPECT_TRUE(probe.capabilities().hasBattery);
    auto counters = probe.read();
    EXPECT_EQ(counters.state, BatteryState::Unknown);
}

// -----------------------------------------------------------------------
// Energy/charge counter flavours
// -----------------------------------------------------------------------

TEST_F(LinuxPowerProbeUnitTest, Battery_EnergyCounters_ParsedCorrectly)
{
    const auto batPath = makeBatteryDevice("BAT0");
    writeFile(batPath / "status", "Discharging");
    writeFile(batPath / "capacity", "60");
    // energy values in µWh
    writeFile(batPath / "energy_now", "36000000");         // 36 Wh
    writeFile(batPath / "energy_full", "60000000");        // 60 Wh
    writeFile(batPath / "energy_full_design", "65000000"); // 65 Wh design

    LinuxPowerProbe probe(m_SysRoot.string());

    auto caps = probe.capabilities();
    EXPECT_TRUE(caps.hasChargeCapacity);
    EXPECT_TRUE(caps.hasHealthPercent);

    auto counters = probe.read();
    EXPECT_DOUBLE_EQ(counters.chargeNowWh, 36.0);
    EXPECT_DOUBLE_EQ(counters.chargeFullWh, 60.0);
    EXPECT_DOUBLE_EQ(counters.chargeDesignWh, 65.0);

    // healthPercent = (60 / 65) * 100 ≈ 92
    EXPECT_EQ(counters.healthPercent, 92);
}

TEST_F(LinuxPowerProbeUnitTest, Battery_ChargeCounters_ConvertedViaVoltage)
{
    const auto batPath = makeBatteryDevice("BAT0");
    writeFile(batPath / "status", "Discharging");
    writeFile(batPath / "capacity", "50");
    // charge-based (µAh) + voltage (µV), no energy_now
    writeFile(batPath / "charge_now", "2000000");         // 2 Ah = 2000000 µAh
    writeFile(batPath / "charge_full", "4000000");        // 4 Ah
    writeFile(batPath / "charge_full_design", "4500000"); // 4.5 Ah
    writeFile(batPath / "voltage_now", "11000000");       // 11 V = 11000000 µV

    LinuxPowerProbe probe(m_SysRoot.string());

    auto caps = probe.capabilities();
    EXPECT_TRUE(caps.hasChargeCapacity);

    auto counters = probe.read();
    // chargeNowWh = (2000000 µAh * 11000000 µV) / 1e12 = 22 Wh
    EXPECT_NEAR(counters.chargeNowWh, 22.0, 0.01);
    // chargeFullWh = (4000000 * 11000000) / 1e12 = 44 Wh
    EXPECT_NEAR(counters.chargeFullWh, 44.0, 0.01);

    // healthPercent = (4.0 / 4.5) * 100 = 88.9, rounded as on Windows (#2341, #2409)
    EXPECT_TRUE(caps.hasHealthPercent);
    EXPECT_EQ(counters.healthPercent, 89);
}

TEST_F(LinuxPowerProbeUnitTest, Battery_ChargeCounters_HealthNeedsNoVoltage)
{
    const auto batPath = makeBatteryDevice("BAT0");
    writeFile(batPath / "status", "Discharging");
    writeFile(batPath / "capacity", "50");
    writeFile(batPath / "charge_now", "2000000");
    writeFile(batPath / "charge_full", "4000000");
    writeFile(batPath / "charge_full_design", "4500000");

    LinuxPowerProbe probe(m_SysRoot.string());

    EXPECT_TRUE(probe.capabilities().hasHealthPercent);
    auto counters = probe.read();
    EXPECT_DOUBLE_EQ(counters.chargeFullWh, 0.0); // No voltage, no Wh figures
    EXPECT_EQ(counters.healthPercent, 89);
}

TEST_F(LinuxPowerProbeUnitTest, Battery_ZeroDesignCapacity_HealthStaysUnavailable)
{
    const auto batPath = makeBatteryDevice("BAT0");
    writeFile(batPath / "status", "Discharging");
    writeFile(batPath / "charge_now", "2000000");
    writeFile(batPath / "charge_full", "4000000");
    writeFile(batPath / "charge_full_design", "0");

    LinuxPowerProbe probe(m_SysRoot.string());

    EXPECT_EQ(probe.read().healthPercent, -1);
}

TEST_F(LinuxPowerProbeUnitTest, Battery_NoDesignCapacity_NoHealthCapability)
{
    const auto batPath = makeBatteryDevice("BAT0");
    writeFile(batPath / "status", "Discharging");
    writeFile(batPath / "charge_now", "2000000");
    writeFile(batPath / "charge_full", "4000000");

    LinuxPowerProbe probe(m_SysRoot.string());

    EXPECT_FALSE(probe.capabilities().hasHealthPercent);
    EXPECT_EQ(probe.read().healthPercent, -1);
}

TEST_F(LinuxPowerProbeUnitTest, Battery_FullAboveDesign_HealthIsCappedAt100)
{
    // A new pack can hold a little more than its design: 100%, not 104%, as on Windows (#2409)
    const auto batPath = makeBatteryDevice("BAT0");
    writeFile(batPath / "status", "Discharging");
    writeFile(batPath / "energy_now", "30000000");
    writeFile(batPath / "energy_full", "52000000");
    writeFile(batPath / "energy_full_design", "50000000");

    LinuxPowerProbe probe(m_SysRoot.string());

    EXPECT_EQ(probe.read().healthPercent, 100);
}

TEST_F(LinuxPowerProbeUnitTest, Battery_ZeroFullCapacity_HealthIsUnknownNotZero)
{
    const auto batPath = makeBatteryDevice("BAT0");
    writeFile(batPath / "status", "Discharging");
    writeFile(batPath / "energy_now", "30000000");
    writeFile(batPath / "energy_full", "0");
    writeFile(batPath / "energy_full_design", "50000000");

    LinuxPowerProbe probe(m_SysRoot.string());
    const auto counters = probe.read();

    EXPECT_EQ(counters.healthPercent, -1);
    EXPECT_DOUBLE_EQ(counters.chargeDesignWh, 0.0); // No design shown without the full charge it pairs with
    EXPECT_DOUBLE_EQ(counters.chargeFullWh, 0.0);
}

TEST_F(LinuxPowerProbeUnitTest, Battery_ChargeCounters_ZeroVoltage_NoConversion)
{
    // voltage_now is 0 → conversion must not occur (avoid division / invalid results)
    const auto batPath = makeBatteryDevice("BAT0");
    writeFile(batPath / "status", "Discharging");
    writeFile(batPath / "capacity", "50");
    writeFile(batPath / "charge_now", "2000000");
    writeFile(batPath / "charge_full", "4000000");
    writeFile(batPath / "charge_full_design", "4500000");
    writeFile(batPath / "voltage_now", "0");

    LinuxPowerProbe probe(m_SysRoot.string());

    auto counters = probe.read();
    // With zero voltage the Wh conversion is skipped, so values remain 0
    EXPECT_DOUBLE_EQ(counters.chargeNowWh, 0.0);
    EXPECT_DOUBLE_EQ(counters.chargeFullWh, 0.0);
}

// -----------------------------------------------------------------------
// Power-rate flavours
// -----------------------------------------------------------------------

TEST_F(LinuxPowerProbeUnitTest, Battery_PowerNow_Discharging_PositiveRate)
{
    const auto batPath = makeBatteryDevice("BAT0");
    writeFile(batPath / "status", "Discharging");
    writeFile(batPath / "capacity", "70");
    writeFile(batPath / "power_now", "12000000"); // 12 W in µW
    writeFile(batPath / "energy_now", "50000000");
    writeFile(batPath / "energy_full", "70000000");

    LinuxPowerProbe probe(m_SysRoot.string());

    auto caps = probe.capabilities();
    EXPECT_TRUE(caps.hasPowerRate);

    auto counters = probe.read();
    EXPECT_DOUBLE_EQ(counters.powerNowW, 12.0); // positive while discharging
    // time to empty ≈ 50 Wh / 12 W * 3600 ≈ 15000 s
    EXPECT_GT(counters.timeToEmptySec, 0ULL);
    EXPECT_EQ(counters.timeToFullSec, 0ULL);
}

TEST_F(LinuxPowerProbeUnitTest, Battery_PowerNow_Charging_NegativeRate)
{
    const auto batPath = makeBatteryDevice("BAT0");
    writeFile(batPath / "status", "Charging");
    writeFile(batPath / "capacity", "80");
    writeFile(batPath / "power_now", "15000000");   // 15 W in µW
    writeFile(batPath / "energy_now", "56000000");  // 56 Wh
    writeFile(batPath / "energy_full", "70000000"); // 70 Wh

    LinuxPowerProbe probe(m_SysRoot.string());

    auto counters = probe.read();
    // Charging → power_now negated
    EXPECT_DOUBLE_EQ(counters.powerNowW, -15.0);
    // time to full = (70-56) / 15 * 3600 = 3360 s
    EXPECT_GT(counters.timeToFullSec, 0ULL);
    EXPECT_EQ(counters.timeToEmptySec, 0ULL);
}

TEST_F(LinuxPowerProbeUnitTest, Battery_CurrentNow_UsesVoltageForPower)
{
    const auto batPath = makeBatteryDevice("BAT0");
    writeFile(batPath / "status", "Discharging");
    writeFile(batPath / "capacity", "50");
    // Use current_now (no power_now file)
    writeFile(batPath / "current_now", "2000000");  // 2 A = 2000000 µA
    writeFile(batPath / "voltage_now", "12000000"); // 12 V = 12000000 µV

    LinuxPowerProbe probe(m_SysRoot.string());

    auto caps = probe.capabilities();
    EXPECT_TRUE(caps.hasPowerRate);

    auto counters = probe.read();
    // powerNowW = (2000000 µA * 12000000 µV) / 1e12 = 24 W
    EXPECT_NEAR(counters.powerNowW, 24.0, 0.01);
}

TEST_F(LinuxPowerProbeUnitTest, NegativeCurrentAndPowerAreReadAsMagnitudes)
{
    // The sysfs ABI lets some (non-ACPI, ARM, Chromebook) drivers report discharge as negative;
    // parsing as unsigned failed and read 0 W (#1158).
    const auto batPath = makeBatteryDevice("BAT0");
    writeFile(batPath / "status", "Discharging");
    writeFile(batPath / "capacity", "50");
    writeFile(batPath / "current_now", "-2000000"); // -2 A
    writeFile(batPath / "voltage_now", "12000000"); // 12 V
    {
        LinuxPowerProbe probe(m_SysRoot.string());
        EXPECT_NEAR(probe.read().powerNowW, 24.0, 0.01);
    }

    writeFile(batPath / "power_now", "-15000000"); // -15 W, preferred over current_now
    {
        LinuxPowerProbe probe(m_SysRoot.string());
        EXPECT_NEAR(probe.read().powerNowW, 15.0, 0.01);
    }
}

TEST_F(LinuxPowerProbeUnitTest, Battery_CurrentNow_ZeroVoltage_NoPowerComputed)
{
    const auto batPath = makeBatteryDevice("BAT0");
    writeFile(batPath / "status", "Discharging");
    writeFile(batPath / "capacity", "50");
    writeFile(batPath / "current_now", "2000000");
    writeFile(batPath / "voltage_now", "0");

    LinuxPowerProbe probe(m_SysRoot.string());

    auto counters = probe.read();
    // Zero voltage → power stays at 0
    EXPECT_DOUBLE_EQ(counters.powerNowW, 0.0);
}

// -----------------------------------------------------------------------
// Optional field pass-through
// -----------------------------------------------------------------------

TEST_F(LinuxPowerProbeUnitTest, Battery_TechnologyAndModel_ParsedCorrectly)
{
    const auto batPath = makeBatteryDevice("BAT0");
    writeFile(batPath / "status", "Discharging");
    writeFile(batPath / "capacity", "90");
    writeFile(batPath / "technology", "Li-ion");
    writeFile(batPath / "model_name", "DELL 1234");
    writeFile(batPath / "manufacturer", "SimpelBatt");
    writeFile(batPath / "cycle_count", "123");

    LinuxPowerProbe probe(m_SysRoot.string());

    auto caps = probe.capabilities();
    EXPECT_TRUE(caps.hasTechnology);
    EXPECT_TRUE(caps.hasCycleCount);

    auto counters = probe.read();
    EXPECT_EQ(counters.technology, "Li-ion");
    EXPECT_EQ(counters.model, "DELL 1234");
    EXPECT_EQ(counters.manufacturer, "SimpelBatt");
    EXPECT_EQ(counters.cycleCount, 123ULL);
}

TEST_F(LinuxPowerProbeUnitTest, Battery_VoltageNow_ConvertedToMillivolts)
{
    const auto batPath = makeBatteryDevice("BAT0");
    writeFile(batPath / "status", "Discharging");
    writeFile(batPath / "capacity", "60");
    writeFile(batPath / "voltage_now", "11500000"); // 11.5 V = 11500000 µV → 11500 mV

    LinuxPowerProbe probe(m_SysRoot.string());

    auto caps = probe.capabilities();
    EXPECT_TRUE(caps.hasVoltage);

    auto counters = probe.read();
    EXPECT_EQ(counters.voltageNowMv, 11500ULL);
}

// -----------------------------------------------------------------------
// Multiple batteries
// -----------------------------------------------------------------------

// The system's battery combines every pack (#2319)

namespace
{

struct PackFiles
{
    const char* status = "Discharging";
    const char* capacity = nullptr;
    const char* energyNow = nullptr; // µWh
    const char* energyFull = nullptr;
    const char* energyDesign = nullptr;
    const char* chargeNow = nullptr; // µAh
    const char* chargeFull = nullptr;
    const char* chargeDesign = nullptr;
    const char* voltage = nullptr; // µV
    const char* power = nullptr;   // µW
    const char* cycles = nullptr;
    const char* model = nullptr;
};

} // namespace

class LinuxPowerProbeMultiPackTest : public LinuxPowerProbeUnitTest
{
  protected:
    void makePack(const std::string& name, const PackFiles& files) const
    {
        const auto path = makeBatteryDevice(name);
        const std::array<std::pair<const char*, const char*>, 12> entries{{
            {"status", files.status},
            {"capacity", files.capacity},
            {"energy_now", files.energyNow},
            {"energy_full", files.energyFull},
            {"energy_full_design", files.energyDesign},
            {"charge_now", files.chargeNow},
            {"charge_full", files.chargeFull},
            {"charge_full_design", files.chargeDesign},
            {"voltage_now", files.voltage},
            {"power_now", files.power},
            {"cycle_count", files.cycles},
            {"model_name", files.model},
        }};
        for (const auto& [file, value] : entries)
        {
            if (value != nullptr)
            {
                writeFile(path / file, value);
            }
        }
    }
};

TEST_F(LinuxPowerProbeMultiPackTest, UnequalPacksAreEnergyWeighted)
{
    // The issue's fixture: 10/20 Wh at 50% and 54/60 Wh at 90%, 5 W each. The system holds 64 of
    // 80 Wh (80%) and draws 10 W; which pack is listed first must not matter.
    makePack("BAT1", {.capacity = "90", .energyNow = "54000000", .energyFull = "60000000", .energyDesign = "60000000", .power = "5000000"});
    makePack("BAT0", {.capacity = "50", .energyNow = "10000000", .energyFull = "20000000", .energyDesign = "25000000", .power = "5000000"});

    LinuxPowerProbe probe(m_SysRoot.string());
    const auto counters = probe.read();

    EXPECT_EQ(counters.state, BatteryState::Discharging);
    EXPECT_EQ(counters.chargePercent, 80);
    EXPECT_DOUBLE_EQ(counters.chargeNowWh, 64.0);
    EXPECT_DOUBLE_EQ(counters.chargeFullWh, 80.0);
    EXPECT_DOUBLE_EQ(counters.chargeDesignWh, 85.0);
    EXPECT_DOUBLE_EQ(counters.powerNowW, 10.0);
    EXPECT_EQ(counters.healthPercent, 94); // 80 / 85 = 94.1, rounded
    EXPECT_NEAR(static_cast<double>(counters.timeToEmptySec), 6.4 * 3600.0, 1.0);
}

TEST_F(LinuxPowerProbeMultiPackTest, TextFieldsAreTheFirstPackByNameAndCyclesTheMost)
{
    makePack("BAT1", {.capacity = "50", .voltage = "12000000", .cycles = "300", .model = "External"});
    makePack("BAT0", {.capacity = "50", .voltage = "11000000", .cycles = "120", .model = "Internal"});

    LinuxPowerProbe probe(m_SysRoot.string());
    const auto counters = probe.read();

    EXPECT_EQ(counters.model, "Internal");
    EXPECT_EQ(counters.voltageNowMv, 11000ULL);
    EXPECT_EQ(counters.cycleCount, 300ULL);
}

TEST_F(LinuxPowerProbeMultiPackTest, CapabilitiesCoverEveryPack)
{
    makePack("BAT0", {.capacity = "50"});
    makePack("BAT1", {.capacity = "50", .chargeNow = "1000000", .chargeFull = "2000000", .chargeDesign = "2500000", .cycles = "7"});

    const LinuxPowerProbe probe(m_SysRoot.string());
    const auto caps = probe.capabilities();

    EXPECT_TRUE(caps.hasChargeCapacity);
    EXPECT_TRUE(caps.hasCycleCount);
    EXPECT_TRUE(caps.hasHealthPercent);
    EXPECT_TRUE(caps.hasDesignCapacity);
}

TEST_F(LinuxPowerProbeMultiPackTest, ChargePacksWithVoltageAreWeightedInWattHours)
{
    // 1 of 2 Ah at 10 V (10/20 Wh) and 3 of 4 Ah at 15 V (45/60 Wh): 55 of 80 Wh
    makePack("BAT0", {.chargeNow = "1000000", .chargeFull = "2000000", .chargeDesign = "2000000", .voltage = "10000000"});
    makePack("BAT1", {.chargeNow = "3000000", .chargeFull = "4000000", .chargeDesign = "5000000", .voltage = "15000000"});

    LinuxPowerProbe probe(m_SysRoot.string());
    const auto counters = probe.read();

    EXPECT_NEAR(counters.chargeNowWh, 55.0, 1e-9);
    EXPECT_NEAR(counters.chargeFullWh, 80.0, 1e-9);
    EXPECT_EQ(counters.chargePercent, 69); // 68.75, rounded
    EXPECT_EQ(counters.healthPercent, 84); // 80 / 95 Wh
}

TEST_F(LinuxPowerProbeMultiPackTest, ChargePacksWithoutVoltageAreWeightedByCharge)
{
    makePack("BAT0", {.capacity = "50", .chargeNow = "1000000", .chargeFull = "2000000", .chargeDesign = "2000000"});
    makePack("BAT1", {.capacity = "75", .chargeNow = "3000000", .chargeFull = "4000000", .chargeDesign = "4000000"});

    LinuxPowerProbe probe(m_SysRoot.string());
    const auto counters = probe.read();

    EXPECT_EQ(counters.chargePercent, 67); // 4 of 6 Ah
    EXPECT_DOUBLE_EQ(counters.chargeFullWh, 0.0);
    EXPECT_EQ(counters.healthPercent, 100);
}

TEST_F(LinuxPowerProbeMultiPackTest, MixedUnitsLeaveCombinedFiguresUnavailable)
{
    // Wh and bare µAh cannot be added up: no figure is better than a wrong one
    makePack("BAT0", {.capacity = "50", .energyNow = "10000000", .energyFull = "20000000", .energyDesign = "20000000", .power = "4000000"});
    makePack("BAT1", {.capacity = "90", .chargeNow = "3000000", .chargeFull = "4000000", .chargeDesign = "4000000", .power = "1000000"});

    LinuxPowerProbe probe(m_SysRoot.string());
    const auto counters = probe.read();

    EXPECT_EQ(counters.chargePercent, -1);
    EXPECT_DOUBLE_EQ(counters.chargeNowWh, 0.0);
    EXPECT_DOUBLE_EQ(counters.chargeFullWh, 0.0);
    EXPECT_DOUBLE_EQ(counters.chargeDesignWh, 0.0);
    EXPECT_EQ(counters.healthPercent, -1);
    EXPECT_DOUBLE_EQ(counters.powerNowW, 5.0);
    EXPECT_EQ(counters.timeToEmptySec, 0ULL);
}

TEST_F(LinuxPowerProbeMultiPackTest, APackWithoutADesignCapacityIsLeftOutOfTheCapacityRows)
{
    // #2409: BAT0 has no energy_full_design. Design, full charge and health all describe BAT1 alone,
    // not Design 75 Wh against Full charge 80 Wh; the charge still counts both packs.
    makePack("BAT0", {.capacity = "50", .energyNow = "10000000", .energyFull = "20000000"});
    makePack("BAT1", {.capacity = "90", .energyNow = "54000000", .energyFull = "60000000", .energyDesign = "75000000"});

    LinuxPowerProbe probe(m_SysRoot.string());
    const auto counters = probe.read();

    EXPECT_DOUBLE_EQ(counters.chargeDesignWh, 75.0);
    EXPECT_DOUBLE_EQ(counters.chargeFullWh, 60.0);
    EXPECT_EQ(counters.healthPercent, 80);
    EXPECT_EQ(counters.chargePercent, 80); // 64 of 80 Wh
    EXPECT_DOUBLE_EQ(counters.chargeNowWh, 64.0);
}

TEST_F(LinuxPowerProbeMultiPackTest, APackWithoutAFullCapacityDoesntInflateTheCharge)
{
    // #2409: BAT0's energy_full reads 0. sum(now) / sum(full) would be 50 / 50, shown as 100%.
    makePack("BAT0", {.capacity = "60", .energyNow = "30000000", .energyFull = "0", .energyDesign = "40000000", .power = "5000000"});
    makePack("BAT1", {.capacity = "40", .energyNow = "20000000", .energyFull = "50000000", .energyDesign = "50000000", .power = "5000000"});

    LinuxPowerProbe probe(m_SysRoot.string());
    const auto counters = probe.read();

    EXPECT_EQ(counters.chargePercent, -1);
    EXPECT_DOUBLE_EQ(counters.chargeNowWh, 50.0); // what's left needs no full capacity (#4054)
    EXPECT_TRUE(counters.gaveCharge);
    EXPECT_EQ(counters.timeToEmptySec, 0ULL);
    // The capacity rows describe BAT1, the one pack that reports both
    EXPECT_DOUBLE_EQ(counters.chargeDesignWh, 50.0);
    EXPECT_DOUBLE_EQ(counters.chargeFullWh, 50.0);
    EXPECT_EQ(counters.healthPercent, 100);
}

TEST_F(LinuxPowerProbeMultiPackTest, CapacityRowsAgreeWithWindows)
{
    // The same three packs as Windows reads them (BATTERY_INFORMATION, mWh) and as Linux does (sysfs,
    // µWh): a paired pack, one with no design and one with no full charge (#2409)
    makePack("BAT0", {.energyNow = "20000000", .energyFull = "45000000", .energyDesign = "50000000"});
    makePack("BAT1", {.energyNow = "10000000", .energyFull = "20000000", .energyDesign = "0"});
    makePack("BAT2", {.energyNow = "10000000", .energyFull = "0", .energyDesign = "30000000"});
    const std::array<BatteryCapacityReading, 3> windowsPacks{{
        {.designed = 50'000U, .fullCharged = 45'000U, .capabilities = 0U, .cycleCount = 0U},
        {.designed = 0U, .fullCharged = 20'000U, .capabilities = 0U, .cycleCount = 0U},
        {.designed = 30'000U, .fullCharged = 0U, .capabilities = 0U, .cycleCount = 0U},
    }};

    LinuxPowerProbe probe(m_SysRoot.string());
    const auto onLinux = probe.read();
    const BatteryCapacityTotals onWindows = combineBatteryCapacities(windowsPacks);

    EXPECT_DOUBLE_EQ(onLinux.chargeDesignWh, onWindows.designWh);
    EXPECT_DOUBLE_EQ(onLinux.chargeFullWh, onWindows.fullChargeWh);
    EXPECT_EQ(onLinux.healthPercent, onWindows.healthPercent);
    EXPECT_DOUBLE_EQ(onLinux.chargeDesignWh, 50.0);
    EXPECT_DOUBLE_EQ(onLinux.chargeFullWh, 45.0);
    EXPECT_EQ(onLinux.healthPercent, 90);
}

TEST_F(LinuxPowerProbeMultiPackTest, ChargeCapacityRowsAgreeWithWindowsToo)
{
    // Charge-based packs with a voltage are combined in Wh by the same rule: 4.0 of 4.5 Ah and a
    // pack with no design, at 10 V, against the same packs in mWh on Windows
    makePack("BAT0", {.chargeNow = "2000000", .chargeFull = "4000000", .chargeDesign = "4500000", .voltage = "10000000"});
    makePack("BAT1", {.chargeNow = "1000000", .chargeFull = "2000000", .chargeDesign = "0", .voltage = "10000000"});
    const std::array<BatteryCapacityReading, 2> windowsPacks{{
        {.designed = 45'000U, .fullCharged = 40'000U, .capabilities = 0U, .cycleCount = 0U},
        {.designed = 0U, .fullCharged = 20'000U, .capabilities = 0U, .cycleCount = 0U},
    }};

    LinuxPowerProbe probe(m_SysRoot.string());
    const auto onLinux = probe.read();
    const BatteryCapacityTotals onWindows = combineBatteryCapacities(windowsPacks);

    EXPECT_NEAR(onLinux.chargeDesignWh, onWindows.designWh, 1e-9);
    EXPECT_NEAR(onLinux.chargeFullWh, onWindows.fullChargeWh, 1e-9);
    EXPECT_EQ(onLinux.healthPercent, onWindows.healthPercent);
    EXPECT_EQ(onLinux.healthPercent, 89);
    EXPECT_EQ(onLinux.chargePercent, 50); // 30 of 60 Wh: both packs report a full charge
}

TEST_F(LinuxPowerProbeMultiPackTest, PercentagesWithoutCapacitiesAreNotAveraged)
{
    makePack("BAT0", {.capacity = "40"});
    makePack("BAT1", {.capacity = "80"});

    LinuxPowerProbe probe(m_SysRoot.string());

    EXPECT_EQ(probe.read().chargePercent, -1);
}

TEST_F(LinuxPowerProbeMultiPackTest, StatesCombine)
{
    makePack("BAT0", {.status = "Full", .capacity = "100"});
    const auto bat0 = m_SysRoot / "BAT0";
    makePack("BAT1", {.status = "Charging", .capacity = "60"});
    const auto bat1 = m_SysRoot / "BAT1";
    LinuxPowerProbe probe(m_SysRoot.string());
    EXPECT_EQ(probe.read().state, BatteryState::Charging);

    writeFile(bat1 / "status", "Not charging");
    EXPECT_EQ(probe.read().state, BatteryState::NotCharging);

    writeFile(bat1 / "status", "Full");
    EXPECT_EQ(probe.read().state, BatteryState::Full);

    writeFile(bat0 / "status", "Discharging");
    EXPECT_EQ(probe.read().state, BatteryState::Discharging);
}

TEST_F(LinuxPowerProbeMultiPackTest, PacksChargingAndDischargingAtOnceFollowTheNetFlow)
{
    // #2383: on battery, BAT1 tops up from BAT0; the system drains on net
    makePack("BAT0", {.status = "Discharging", .capacity = "60", .power = "12000000"});
    makePack("BAT1", {.status = "Charging", .capacity = "40", .power = "1000000"});
    LinuxPowerProbe probe(m_SysRoot.string());
    auto counters = probe.read();
    EXPECT_EQ(counters.state, BatteryState::Discharging);
    EXPECT_DOUBLE_EQ(counters.powerNowW, 11.0);

    writeFile(m_SysRoot / "BAT0" / "power_now", "500000"); // now the charging dominates
    writeFile(m_SysRoot / "BAT1" / "power_now", "20000000");
    counters = probe.read();
    EXPECT_EQ(counters.state, BatteryState::Charging);
    EXPECT_DOUBLE_EQ(counters.powerNowW, -19.5);
}

TEST_F(LinuxPowerProbeMultiPackTest, AnUnknownPackDoesntHideTheOthersState)
{
    makePack("BAT0", {.status = "Full", .capacity = "100"});
    makePack("BAT1", {.status = "Unknown", .capacity = "100"});
    LinuxPowerProbe probe(m_SysRoot.string());
    EXPECT_EQ(probe.read().state, BatteryState::Full);

    writeFile(m_SysRoot / "BAT0" / "status", "Not charging");
    EXPECT_EQ(probe.read().state, BatteryState::NotCharging);

    writeFile(m_SysRoot / "BAT0" / "status", "Unknown");
    EXPECT_EQ(probe.read().state, BatteryState::Unknown) << "only when every pack is unknown";
}

TEST_F(LinuxPowerProbeMultiPackTest, AbsentAndRemovedPacksAreLeftOut)
{
    makePack("BAT0", {.capacity = "50", .energyNow = "10000000", .energyFull = "20000000", .energyDesign = "20000000"});
    makePack("BAT1", {.capacity = "90", .energyNow = "54000000", .energyFull = "60000000", .energyDesign = "60000000"});
    const auto bat1 = m_SysRoot / "BAT1";
    writeFile(bat1 / "present", "0"); // An empty bay

    LinuxPowerProbe probe(m_SysRoot.string());
    auto counters = probe.read();
    EXPECT_EQ(counters.chargePercent, 50);
    EXPECT_DOUBLE_EQ(counters.chargeFullWh, 20.0);

    writeFile(bat1 / "present", "1"); // Inserted
    EXPECT_EQ(probe.read().chargePercent, 80);

    std::filesystem::remove_all(bat1); // Hot-removed: the device goes away
    counters = probe.read();
    EXPECT_EQ(counters.chargePercent, 50);
    EXPECT_DOUBLE_EQ(counters.chargeFullWh, 20.0);

    std::filesystem::remove_all(m_SysRoot / "BAT0");
    EXPECT_EQ(probe.read().state, BatteryState::NotPresent);
}

TEST_F(LinuxPowerProbeMultiPackTest, OnlyAnEmptyBayIsNoBattery)
{
    // #2408: the driver lists BAT0 with `present` 0. No pack is in, so there is no battery.
    makePack("BAT0", {.status = "Unknown", .capacity = "0"});
    const auto bat0 = m_SysRoot / "BAT0";
    writeFile(bat0 / "present", "0");

    LinuxPowerProbe probe(m_SysRoot.string());
    EXPECT_FALSE(probe.capabilities().hasBattery);
    EXPECT_EQ(probe.read().state, BatteryState::NotPresent);
    EXPECT_FALSE(probe.capabilities().hasBattery);

    writeFile(bat0 / "status", "Discharging");
    writeFile(bat0 / "capacity", "70");
    writeFile(bat0 / "energy_now", "20000000");
    writeFile(bat0 / "energy_full", "40000000");
    writeFile(bat0 / "power_now", "10000000");
    writeFile(bat0 / "present", "1"); // Inserted into the bay the driver kept listing
    EXPECT_EQ(probe.read().chargePercent, 70);
    EXPECT_TRUE(probe.capabilities().hasBattery);
    EXPECT_TRUE(probe.capabilities().hasTimeEstimates) << "#3431: kept with presence";

    writeFile(bat0 / "present", "0"); // And taken out again
    EXPECT_EQ(probe.read().state, BatteryState::NotPresent);
    EXPECT_FALSE(probe.capabilities().hasBattery);
    EXPECT_FALSE(probe.capabilities().hasTimeEstimates);
}

// #3431: no time estimates where the charge can't be combined in Wh: charge in µAh with no voltage, or packs whose
// units differ.
TEST_F(LinuxPowerProbeMultiPackTest, NoTimeEstimatesWithoutAChargeInWattHours)
{
    makePack("BAT0", {.capacity = "50", .chargeNow = "2000000", .chargeFull = "4000000", .power = "10000000"});
    LinuxPowerProbe noVoltage(m_SysRoot.string());
    static_cast<void>(noVoltage.read());
    EXPECT_FALSE(noVoltage.capabilities().hasTimeEstimates) << "charge in µAh with no voltage";

    makePack("BAT1", {.capacity = "50", .energyNow = "20000000", .energyFull = "40000000", .power = "5000000"});
    LinuxPowerProbe mixed(m_SysRoot.string());
    const PowerCounters counters = mixed.read();
    EXPECT_FALSE(mixed.capabilities().hasTimeEstimates) << "mixed units";
    EXPECT_EQ(counters.timeToEmptySec, 0U);
}

TEST_F(LinuxPowerProbeMultiPackTest, APackInsertedLaterIsCombined)
{
    // #2380: the ACPI driver adds BATn only while the pack is in, so the list is re-read on each read.
    makePack("BAT0", {.capacity = "50", .energyNow = "10000000", .energyFull = "20000000", .energyDesign = "20000000"});
    LinuxPowerProbe probe(m_SysRoot.string());
    EXPECT_EQ(probe.read().chargePercent, 50);
    EXPECT_FALSE(probe.capabilities().hasCycleCount);

    makePack("BAT1", {.capacity = "90", .energyNow = "54000000", .energyFull = "60000000", .energyDesign = "60000000", .cycles = "12"});
    EXPECT_EQ(probe.read().chargePercent, 80);
    EXPECT_TRUE(probe.capabilities().hasCycleCount) << "what the new pack offers";

    std::filesystem::remove_all(m_SysRoot / "BAT1");
    EXPECT_EQ(probe.read().chargePercent, 50);
    EXPECT_FALSE(probe.capabilities().hasCycleCount);
}

TEST_F(LinuxPowerProbeMultiPackTest, ABatteryAppearsWhenTheFirstPackIsInserted)
{
    LinuxPowerProbe probe(m_SysRoot.string());
    EXPECT_FALSE(probe.capabilities().hasBattery);
    EXPECT_EQ(probe.read().state, BatteryState::NotPresent);

    makePack("BAT0", {.status = "Charging", .capacity = "30"});
    EXPECT_EQ(probe.read().state, BatteryState::Charging);
    EXPECT_TRUE(probe.capabilities().hasBattery);
    EXPECT_TRUE(probe.capabilities().hasChargePercent);

    std::filesystem::remove_all(m_SysRoot / "BAT0");
    EXPECT_EQ(probe.read().state, BatteryState::NotPresent);
    EXPECT_FALSE(probe.capabilities().hasBattery);
}

TEST_F(LinuxPowerProbeMultiPackTest, OtherSystemBatteriesAreNotPacks)
{
    makePack("BAT0", {.capacity = "50", .energyNow = "10000000", .energyFull = "20000000", .energyDesign = "20000000"});
    makePack("ups_battery", {.capacity = "100", .energyNow = "90000000", .energyFull = "90000000", .energyDesign = "90000000"});

    LinuxPowerProbe probe(m_SysRoot.string());

    EXPECT_EQ(probe.read().chargePercent, 50);
}

TEST_F(LinuxPowerProbeUnitTest, DeviceScopedBatteryIsNotTheSystemBattery)
{
    // A wireless mouse's battery (scope = Device) on a desktop: no system battery, and its
    // "Discharging" must not make the machine look like it is on battery (#1109).
    const auto mouse = makeBatteryDevice("hidpp_battery_0");
    writeFile(mouse / "scope", "Device");
    writeFile(mouse / "status", "Discharging");
    writeFile(mouse / "capacity", "88");

    LinuxPowerProbe probe(m_SysRoot.string());

    EXPECT_FALSE(probe.capabilities().hasBattery);
    auto counters = probe.read();
    EXPECT_EQ(counters.state, BatteryState::NotPresent);
    EXPECT_TRUE(counters.isOnAc);
}

TEST_F(LinuxPowerProbeUnitTest, AcAdapterOnlineDecidesAcState)
{
    // The adapter's own `online` is authoritative; the battery's status is only a fallback (#1109).
    const auto ac = makeAcDevice("AC");
    const auto bat = makeBatteryDevice("BAT0");
    writeFile(bat / "status", "Unknown");
    writeFile(bat / "capacity", "60");

    writeFile(ac / "online", "1");
    {
        LinuxPowerProbe probe(m_SysRoot.string());
        EXPECT_TRUE(probe.read().isOnAc);
    }
    writeFile(ac / "online", "0");
    writeFile(bat / "status", "Full"); // stale or misreported: the adapter says otherwise
    {
        LinuxPowerProbe probe(m_SysRoot.string());
        EXPECT_FALSE(probe.read().isOnAc);
    }
}

TEST_F(LinuxPowerProbeUnitTest, NoBatteryWithOfflineAdapterIsNotOnAc)
{
    // The adapter is authoritative even without a battery (for example a UPS-fed desktop).
    const auto ac = makeAcDevice("AC");
    writeFile(ac / "online", "0");

    LinuxPowerProbe probe(m_SysRoot.string());
    auto counters = probe.read();
    EXPECT_EQ(counters.state, BatteryState::NotPresent);
    EXPECT_FALSE(counters.isOnAc);
}

TEST_F(LinuxPowerProbeUnitTest, MostNegativeRateDoesNotOverflow)
{
    // std::abs(INT64_MIN) would be undefined behaviour; the magnitude is taken as unsigned.
    const auto batPath = makeBatteryDevice("BAT0");
    writeFile(batPath / "status", "Discharging");
    writeFile(batPath / "power_now", "-9223372036854775808");

    LinuxPowerProbe probe(m_SysRoot.string());
    EXPECT_NEAR(probe.read().powerNowW, 9223372036854.775808, 1.0);
}

TEST_F(LinuxPowerProbeUnitTest, UsbPowerDeliveryChargerIsAnAdapter)
{
    // A USB-C laptop's charger shows up as type USB_PD (or USB_C, ...), not Mains or plain USB.
    const auto charger = m_SysRoot / "ucsi-source-psy-USBC000:001";
    std::filesystem::create_directories(charger);
    writeFile(charger / "type", "USB_PD");
    writeFile(charger / "online", "1");
    const auto bat = makeBatteryDevice("BAT0");
    writeFile(bat / "status", "Discharging"); // stale; the adapter says otherwise
    writeFile(bat / "capacity", "70");

    LinuxPowerProbe probe(m_SysRoot.string());
    EXPECT_TRUE(probe.read().isOnAc);
}

TEST_F(LinuxPowerProbeUnitTest, AdapterPluggedInAfterConstructionIsSeen)
{
    // A USB-C/PD charger's device appears on hot-plug; the probe must not only know the adapters
    // that existed when it was created (#1231 review).
    const auto bat = makeBatteryDevice("BAT0");
    writeFile(bat / "status", "Discharging"); // stale
    writeFile(bat / "capacity", "70");
    LinuxPowerProbe probe(m_SysRoot.string());
    EXPECT_FALSE(probe.read().isOnAc);

    const auto charger = m_SysRoot / "ucsi-source-psy-USBC000:001";
    std::filesystem::create_directories(charger);
    writeFile(charger / "type", "USB_PD");
    writeFile(charger / "online", "1");
    EXPECT_TRUE(probe.read().isOnAc);
}

TEST_F(LinuxPowerProbeUnitTest, DesktopWithOnlineAdapterAndNoBatteryIsOnAc)
{
    const auto ac = makeAcDevice("AC");
    writeFile(ac / "online", "1");
    const auto mouse = makeBatteryDevice("hidpp_battery_0");
    writeFile(mouse / "scope", "Device");
    writeFile(mouse / "status", "Discharging");

    LinuxPowerProbe probe(m_SysRoot.string());
    auto counters = probe.read();
    EXPECT_EQ(counters.state, BatteryState::NotPresent);
    EXPECT_TRUE(counters.isOnAc);
}

TEST_F(LinuxPowerProbeUnitTest, PeripheralBattery_DiscoveredWhenNoPrimary)
{
    // "hidpp_battery_0" does not start with "BAT" or "CMB" but is still a Battery type. With no
    // `scope` to say it belongs to a device, it is still used when there is no primary battery.
    const auto periph = makeBatteryDevice("hidpp_battery_0");
    writeFile(periph / "status", "Discharging");
    writeFile(periph / "capacity", "88");

    LinuxPowerProbe probe(m_SysRoot.string());

    auto caps = probe.capabilities();
    EXPECT_TRUE(caps.hasBattery);

    auto counters = probe.read();
    EXPECT_EQ(counters.state, BatteryState::Discharging);
    EXPECT_EQ(counters.chargePercent, 88);
}

TEST_F(LinuxPowerProbeUnitTest, PrimaryBatteryPreferredOverPeripheral)
{
    // BAT0 is primary; hidpp_battery_0 is peripheral.
    // BAT0 should be used for the read (primary placed first in m_BatteryPaths).
    const auto periph = makeBatteryDevice("hidpp_battery_0");
    writeFile(periph / "status", "Discharging");
    writeFile(periph / "capacity", "55");

    const auto bat = makeBatteryDevice("BAT0");
    writeFile(bat / "status", "Full");
    writeFile(bat / "capacity", "100");

    LinuxPowerProbe probe(m_SysRoot.string());

    auto counters = probe.read();
    EXPECT_EQ(counters.state, BatteryState::Full);
    EXPECT_EQ(counters.chargePercent, 100);
}

TEST_F(LinuxPowerProbeUnitTest, CmbBatteryTreatedAsPrimary)
{
    // ThinkPad batteries are named "CMB0"
    const auto cmb = makeBatteryDevice("CMB0");
    writeFile(cmb / "status", "Discharging");
    writeFile(cmb / "capacity", "65");

    LinuxPowerProbe probe(m_SysRoot.string());

    auto caps = probe.capabilities();
    EXPECT_TRUE(caps.hasBattery);

    auto counters = probe.read();
    EXPECT_EQ(counters.state, BatteryState::Discharging);
    EXPECT_EQ(counters.chargePercent, 65);
}

// -----------------------------------------------------------------------
// Malformed / missing sysfs files
// -----------------------------------------------------------------------

TEST_F(LinuxPowerProbeUnitTest, Battery_MalformedCapacity_FallsBackToMinusOne)
{
    const auto batPath = makeBatteryDevice("BAT0");
    writeFile(batPath / "status", "Discharging");
    writeFile(batPath / "capacity", "not_a_number");

    LinuxPowerProbe probe(m_SysRoot.string());

    auto counters = probe.read();
    // readSysfsInt falls back to -1 on parse error
    EXPECT_EQ(counters.chargePercent, -1);
}

TEST_F(LinuxPowerProbeUnitTest, Battery_MalformedEnergyNow_FallsBackToZero)
{
    const auto batPath = makeBatteryDevice("BAT0");
    writeFile(batPath / "status", "Discharging");
    writeFile(batPath / "capacity", "50");
    writeFile(batPath / "energy_now", "not_a_number");
    writeFile(batPath / "energy_full", "60000000");
    writeFile(batPath / "energy_full_design", "65000000");

    LinuxPowerProbe probe(m_SysRoot.string());

    auto counters = probe.read();
    // readSysfsUInt64 falls back to 0 on parse error
    EXPECT_DOUBLE_EQ(counters.chargeNowWh, 0.0);
}

TEST_F(LinuxPowerProbeUnitTest, Battery_WhitespaceStrippedFromSysfsFiles)
{
    const auto batPath = makeBatteryDevice("BAT0");
    // sysfs files often have trailing newline; the probe should strip it
    writeFile(batPath / "status", "  Discharging  ");
    writeFile(batPath / "capacity", "  77  ");

    LinuxPowerProbe probe(m_SysRoot.string());

    auto counters = probe.read();
    EXPECT_EQ(counters.state, BatteryState::Discharging);
    EXPECT_EQ(counters.chargePercent, 77);
}

// #5318: a field is read whole, as SysfsValue::parse does: digits after a number make it no reading, not a prefix's.
TEST_F(LinuxPowerProbeUnitTest, Battery_TrailingJunkOrOverflowIsNoReading)
{
    const auto batPath = makeBatteryDevice("BAT0");
    writeFile(batPath / "status", "Discharging");
    writeFile(batPath / "capacity", "77x");
    writeFile(batPath / "energy_now", "20000000junk");
    writeFile(batPath / "energy_full", "50000000");
    writeFile(batPath / "power_now", "99999999999999999999999");
    writeFile(batPath / "voltage_now", "12000000");
    LinuxPowerProbe probe(m_SysRoot.string());
    const PowerCounters junk = probe.read();
    EXPECT_EQ(junk.chargePercent, -1) << "77x is no percentage";
    EXPECT_FALSE(junk.gaveCharge) << "20000000junk is no charge";
    EXPECT_FALSE(junk.gaveRate) << "a rate past 64 bits is no rate";

    writeFile(batPath / "capacity", "0");
    writeFile(batPath / "energy_now", "0");
    writeFile(batPath / "power_now", "0");
    const PowerCounters zeros = probe.read();
    EXPECT_EQ(zeros.chargePercent, 0) << "a measured 0 is a reading";
    EXPECT_TRUE(zeros.gaveCharge);
    EXPECT_TRUE(zeros.gaveRate);
}

// #1891: a plain file among the power supplies (sysfs keeps none, a test root might) is skipped.
TEST_F(LinuxPowerProbeUnitTest, PlainFileInTheRootIsSkipped)
{
    writeFile(m_SysRoot / "uevent", "POWER_SUPPLY_NAME=none");
    const auto batPath = makeBatteryDevice("BAT0");
    writeFile(batPath / "capacity", "64");

    LinuxPowerProbe probe(m_SysRoot.string());

    EXPECT_TRUE(probe.capabilities().hasBattery);
    EXPECT_EQ(probe.read().chargePercent, 64);
}

// #1891: a power-supply root that cannot be listed leaves the probe without a battery.
TEST_F(LinuxPowerProbeUnitTest, UnlistableRootFindsNoBattery)
{
    if (geteuid() == 0)
    {
        GTEST_SKIP() << "root lists a mode-000 directory anyway";
    }
    static_cast<void>(makeBatteryDevice("BAT0"));
    std::filesystem::permissions(m_SysRoot, std::filesystem::perms::none);

    LinuxPowerProbe probe(m_SysRoot.string());
    EXPECT_FALSE(probe.capabilities().hasBattery);
    EXPECT_EQ(probe.read().state, BatteryState::NotPresent);

    // Listable again: the next read finds the pack (#2380)
    std::filesystem::permissions(m_SysRoot, std::filesystem::perms::owner_all);
    EXPECT_NE(probe.read().state, BatteryState::NotPresent);
    EXPECT_TRUE(probe.capabilities().hasBattery);
}

// #1891: charging power derived from current_now and voltage_now is negative, as power_now's is.
TEST_F(LinuxPowerProbeUnitTest, Battery_CurrentNow_Charging_NegativeRate)
{
    const auto batPath = makeBatteryDevice("BAT0");
    writeFile(batPath / "status", "Charging");
    writeFile(batPath / "current_now", "2000000");  // 2 A
    writeFile(batPath / "voltage_now", "12000000"); // 12 V

    LinuxPowerProbe probe(m_SysRoot.string());

    EXPECT_DOUBLE_EQ(probe.read().powerNowW, -24.0);
}

// #1891: a file holding only whitespace reads as empty, so each value takes its fallback.
TEST_F(LinuxPowerProbeUnitTest, Battery_WhitespaceOnlyFilesReadAsMissing)
{
    const auto batPath = makeBatteryDevice("BAT0");
    writeFile(batPath / "status", "   ");
    writeFile(batPath / "capacity", " \t ");
    writeFile(batPath / "model_name", "  ");

    LinuxPowerProbe probe(m_SysRoot.string());

    const auto counters = probe.read();
    EXPECT_EQ(counters.state, BatteryState::Unknown);
    EXPECT_EQ(counters.chargePercent, -1);
    EXPECT_TRUE(counters.model.empty());
}

// #1891: an unparsable power_now falls back to zero watts rather than a garbage rate.
TEST_F(LinuxPowerProbeUnitTest, Battery_MalformedPowerNow_FallsBackToZero)
{
    const auto batPath = makeBatteryDevice("BAT0");
    writeFile(batPath / "status", "Discharging");
    writeFile(batPath / "power_now", "n/a");

    LinuxPowerProbe probe(m_SysRoot.string());

    EXPECT_DOUBLE_EQ(probe.read().powerNowW, 0.0);
}

// #4054: the shared battery-read table (tests/Platform/BatteryReadCases.h), written as sysfs files: energy_now and
// energy_full in µWh, power_now in µW, voltage_now in µV, the state as `status`. A value the case's battery doesn't
// report is left out, and its capability must be off. The Windows probe's test feeds the same cases to its IOCTL fake.
TEST_F(LinuxPowerProbeMultiPackTest, TheSharedBatteryReadCasesReadTheSameOnLinux)
{
    const auto micro = [](double value)
    {
        return std::to_string(static_cast<std::int64_t>(std::llround(value * 1'000'000.0)));
    };
    for (const ::TestSupport::BatteryRead::Case& c : ::TestSupport::BatteryRead::CASES)
    {
        SCOPED_TRACE(std::string(c.name));
        std::filesystem::remove_all(m_SysRoot);
        std::filesystem::create_directories(m_SysRoot);
        const std::string status = (c.state == BatteryState::Charging)    ? "Charging"
                                 : (c.state == BatteryState::Full)        ? "Full"
                                 : (c.state == BatteryState::NotCharging) ? "Not charging"
                                                                          : "Discharging";
        const std::string energyNow = micro(c.remainingWh);
        const std::string energyFull = micro(c.fullWh);
        const std::string power = micro(c.rateW);
        const std::string voltage = std::to_string(c.voltageMv * 1000);
        makePack("BAT0",
                 {.status = status.c_str(),
                  .capacity = "50",
                  .energyNow = c.reportsCharge ? energyNow.c_str() : nullptr,
                  .energyFull = c.reportsCharge ? energyFull.c_str() : nullptr,
                  .voltage = c.reportsVoltage ? voltage.c_str() : nullptr,
                  .power = c.reportsRate ? power.c_str() : nullptr});

        LinuxPowerProbe probe(m_SysRoot.string());
        const PowerCapabilities caps = probe.capabilities();
        EXPECT_EQ(caps.hasPowerRate, c.reportsRate);
        EXPECT_EQ(caps.hasChargeCapacity, c.reportsCharge);
        EXPECT_EQ(caps.hasVoltage, c.reportsVoltage);
        const PowerCounters counters = probe.read();
        EXPECT_EQ(counters.state, c.state);
        EXPECT_NEAR(counters.powerNowW, c.expectedPowerNowW, 1e-6);
        EXPECT_NEAR(counters.chargeNowWh, c.expectedChargeNowWh, 1e-6);
        EXPECT_EQ(counters.voltageNowMv, c.expectedVoltageMv);
        EXPECT_EQ(counters.gaveRate, c.reportsRate);
        EXPECT_EQ(counters.gaveCharge, c.reportsCharge);
        // sysfs gives only the rate's size, so the state has to say which way it goes
        EXPECT_EQ(counters.rateDirectionKnown,
                  c.reportsRate && (c.rateW == 0.0 || c.state == BatteryState::Charging || c.state == BatteryState::Discharging));
    }
}

// #4054: a file that's there but can't be read is no reading, though the platform still offers the value; 0 is one
TEST_F(LinuxPowerProbeMultiPackTest, AnUnreadableValueIsNotAZero)
{
    makePack("BAT0", {.status = "Full", .capacity = "100", .energyNow = "", .energyFull = "50000000", .voltage = "12000000", .power = ""});
    LinuxPowerProbe probe(m_SysRoot.string());
    const PowerCounters missing = probe.read();
    EXPECT_TRUE(probe.capabilities().hasPowerRate);
    EXPECT_FALSE(missing.gaveRate);
    EXPECT_FALSE(missing.gaveCharge);

    makePack("BAT0", {.status = "Full", .capacity = "0", .energyNow = "0", .energyFull = "50000000", .voltage = "12000000", .power = "0"});
    const PowerCounters zero = probe.read();
    EXPECT_TRUE(zero.gaveRate);
    EXPECT_TRUE(zero.gaveCharge);
    EXPECT_DOUBLE_EQ(zero.powerNowW, 0.0);

    // Full, with a rate whose direction nothing gives
    makePack("BAT0",
             {.status = "Full",
              .capacity = "100",
              .energyNow = "50000000",
              .energyFull = "50000000",
              .voltage = "12000000",
              .power = "8000000"});
    EXPECT_TRUE(probe.read().gaveRate);
    EXPECT_FALSE(probe.read().rateDirectionKnown);
}

// #4054: two batteries' sums count only when both gave their part, and a net rate only when no direction is missing
TEST_F(LinuxPowerProbeMultiPackTest, TwoBatteriesSumsNeedEveryBattery)
{
    const auto readWith = [&](const char* status, const char* energyNow, const char* power)
    {
        makePack("BAT0",
                 {.status = "Charging",
                  .capacity = "50",
                  .energyNow = "20000000",
                  .energyFull = "50000000",
                  .voltage = "12000000",
                  .power = "8000000"});
        makePack(
            "BAT1",
            {.status = status, .capacity = "50", .energyNow = energyNow, .energyFull = "50000000", .voltage = "11000000", .power = power});
        LinuxPowerProbe probe(m_SysRoot.string());
        return probe.read();
    };
    const PowerCounters both = readWith("Discharging", "20000000", "3000000");
    EXPECT_TRUE(both.gaveRate && both.rateDirectionKnown && both.gaveCharge);
    EXPECT_NEAR(both.powerNowW, -5.0, 1e-6);
    EXPECT_EQ(both.voltageBattery, "BAT0");

    // #5318: the issue's case, a rate with junk after it, is no rate, not the -5 W net of a 3 W prefix.
    EXPECT_FALSE(readWith("Discharging", "20000000", "3000000junk").gaveRate);
    EXPECT_FALSE(readWith("Discharging", "20000000junk", "3000000").gaveCharge);
    const PowerCounters noRate = readWith("Discharging", "20000000", "");
    EXPECT_FALSE(noRate.gaveRate || noRate.rateDirectionKnown);
    EXPECT_TRUE(noRate.gaveCharge);
    // #5315: the times are this probe's own, worked out against every pack's full capacity, and only from a whole
    // reading: BAT0's 8 W alone, with BAT1's rate unread, is no time to full.
    EXPECT_TRUE(both.timeToFullComputed && both.timeToEmptyComputed);
    EXPECT_NEAR(both.timeToFullCapacityWh, 100.0, 1e-6);
    EXPECT_EQ(both.timeToFullSec, static_cast<std::uint64_t>(((100.0 - 40.0) / 5.0) * 3600.0));
    EXPECT_EQ(both.timeToEmptySec, 0U) << "charging: no time to empty";
    EXPECT_EQ(noRate.timeToFullSec, 0U) << "a rate this sample didn't read gives no time";
    EXPECT_TRUE(noRate.timeToFullComputed) << "still the probe's own figure, so SystemModel checks it";
    EXPECT_EQ(readWith("Not charging", "20000000", "8000000").timeToFullSec, 0U) << "a rate with no known direction";
    const PowerCounters unread = readWith("Discharging", "", "3000000");
    EXPECT_FALSE(unread.gaveCharge);
    // #5316: a charge that couldn't be read isn't an empty battery: no combined percentage (it read 20%, not 40%) and no
    // time estimate from it, while full and health stay.
    EXPECT_EQ(both.chargePercent, 40);
    EXPECT_EQ(unread.chargePercent, -1) << "unknown, not 20%";
    EXPECT_GT(both.timeToFullSec, 0U);
    EXPECT_EQ(unread.timeToFullSec, 0U) << "no estimate from a charge that wasn't read";
    EXPECT_EQ(unread.timeToEmptySec, 0U);
    EXPECT_NEAR(unread.chargeFullWh, 100.0, 1e-6);
    // A measured 0 is a reading: an empty BAT1 beside a 40% BAT0 is 20%.
    EXPECT_EQ(readWith("Discharging", "0", "3000000").chargePercent, 20);

    // 8 W in, and 8 W that may go either way: neither 0 W nor 16 W is known
    EXPECT_FALSE(readWith("Not charging", "20000000", "8000000").gaveRate);
    // An idle second battery leaves the first one's rate and direction
    const PowerCounters idle = readWith("Not charging", "20000000", "0");
    EXPECT_TRUE(idle.gaveRate && idle.rateDirectionKnown);
}

// #4054: with two batteries the rate and remaining charge are summed and the voltage is the first battery's (by name),
// whichever is listed first, and a battery charging while the other discharges nets out as the sign says.
TEST_F(LinuxPowerProbeMultiPackTest, TwoBatteriesSumTheRateAndChargeAndTakeTheFirstVoltage)
{
    makePack("BAT1",
             {.status = "Discharging",
              .capacity = "80",
              .energyNow = "40000000",
              .energyFull = "50000000",
              .voltage = "12000000",
              .power = "7000000"});
    makePack("BAT0",
             {.status = "Discharging",
              .capacity = "50",
              .energyNow = "10000000",
              .energyFull = "20000000",
              .voltage = "11000000",
              .power = "3500000"});
    LinuxPowerProbe probe(m_SysRoot.string());
    const PowerCounters both = probe.read();
    EXPECT_EQ(both.state, BatteryState::Discharging);
    EXPECT_DOUBLE_EQ(both.powerNowW, 10.5);
    EXPECT_DOUBLE_EQ(both.chargeNowWh, 50.0);
    EXPECT_EQ(both.voltageNowMv, 11000ULL);
}

// #4054: the voltage is the first battery's that reports one: a first battery with no voltage_now doesn't leave the
// system's voltage at 0 while the other battery reports one (and hasVoltage is on).
TEST_F(LinuxPowerProbeMultiPackTest, TheVoltageIsTheFirstReportingBatterys)
{
    makePack("BAT0", {.status = "Discharging", .capacity = "50", .energyNow = "10000000", .energyFull = "20000000", .power = "3000000"});
    makePack("BAT1",
             {.status = "Discharging",
              .capacity = "80",
              .energyNow = "40000000",
              .energyFull = "50000000",
              .voltage = "12000000",
              .power = "7000000"});
    LinuxPowerProbe probe(m_SysRoot.string());
    EXPECT_TRUE(probe.capabilities().hasVoltage);
    const PowerCounters both = probe.read();
    EXPECT_EQ(both.voltageNowMv, 12000ULL);
    EXPECT_DOUBLE_EQ(both.powerNowW, 10.0);
}

} // namespace
} // namespace Platform

#endif // defined(__linux__) && __has_include(<unistd.h>)
