/// @file test_SensorHomes.cpp
/// @brief Domain::placeSensors() (#4876): each sensor's home tab, from what the OS links its device to.

#include "Domain/SensorHomes.h"
#include "Domain/SensorTracker.h"
#include "Platform/GPUTypes.h"
#include "Platform/ISystemInfoProbe.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace
{

using Platform::SensorKind;

[[nodiscard]] Platform::SensorReading reading(std::string label, std::string id, double value, SensorKind kind = SensorKind::Temperature)
{
    return {.kind = kind, .label = std::move(label), .id = std::move(id), .value = value, .high = std::nullopt, .critical = std::nullopt};
}

[[nodiscard]] Platform::SensorDevice
device(std::string name, std::string id, std::vector<Platform::SensorReading> readings, Platform::SensorDeviceLinks links)
{
    return {.name = std::move(name), .id = std::move(id), .readings = std::move(readings), .links = std::move(links)};
}

[[nodiscard]] Platform::SensorDeviceLinks driver(std::string name)
{
    return {.driver = std::move(name), .pciAddress = {}, .pciClass = 0, .disks = {}, .battery = false};
}

/// The machine #4876 was filed from: an Arrow Lake laptop with Dell's board sensors, one NVMe drive, a battery,
/// two USB-C sources, Wi-Fi, and DPTF's thermal zones.
[[nodiscard]] Platform::SensorsInfo laptop()
{
    Platform::SensorsInfo info;
    info.available = true;
    info.listed = true;
    Platform::SensorDeviceLinks battery = driver("BAT0");
    battery.battery = true;
    info.devices.push_back(device("BAT0",
                                  "hwmon1",
                                  {
                                      reading("temp", "temp1", 30.6),
                                      reading("in0", "in0", 12.97, SensorKind::Voltage),
                                      reading("curr1", "curr1", 0.0, SensorKind::Current),
                                  },
                                  battery));
    Platform::SensorDeviceLinks nvme = driver("nvme");
    nvme.disks = {"nvme0n1"};
    info.devices.push_back(device("nvme", "hwmon2", {reading("Composite", "temp1", 41.9), reading("Sensor 1", "temp2", 44.9)}, nvme));
    info.devices.push_back(device("ucsi_source_psy_USBC000:001",
                                  "hwmon3",
                                  {reading("in0", "in0", 15.0, SensorKind::Voltage)},
                                  driver("ucsi_source_psy_USBC000:001")));
    info.devices.push_back(
        device("dell_ddv",
               "hwmon5",
               {reading("CPU", "temp1", 48.0), reading("SODIMM", "temp2", 36.0), reading("CPU Fan", "fan1", 1306.0, SensorKind::Fan)},
               driver("dell_ddv")));
    info.devices.push_back(device("coretemp",
                                  "hwmon8",
                                  {
                                      reading("Package id 0", "temp1", 59.0),
                                      reading("Core 0", "temp2", 50.0),
                                      reading("Core 4", "temp6", 48.0),
                                      reading("Core 99", "temp9", 47.0),
                                  },
                                  driver("coretemp")));
    info.devices.push_back(device("iwlwifi_1", "hwmon9", {reading("temp1", "temp1", 40.0)}, driver("iwlwifi_1")));
    info.devices.push_back(device("Thermal zones",
                                  "thermal",
                                  {
                                      reading("INT3400 Thermal", "thermal_zone0", 20.0),
                                      reading("SEN1", "thermal_zone1", 35.0),
                                      reading("TCPU", "thermal_zone2", 58.0),
                                      reading("x86_pkg_temp", "thermal_zone10", 59.0),
                                  },
                                  driver("thermal")));
    // cpu0 and cpu1 are core 0's two threads; cpu2 is core 4.
    info.cpus = {{.cpu = 0, .package = 0, .core = 0}, {.cpu = 1, .package = 0, .core = 0}, {.cpu = 2, .package = 0, .core = 4}};
    return info;
}

} // namespace

TEST(SensorHomesTest, PlacesEachSensorWithItsComponent)
{
    const Platform::SensorsInfo info = laptop();
    const Domain::SensorHomes homes = Domain::placeSensors(info, {}, {});

    // Each core's temperature on the processors of that core, both threads of core 0.
    ASSERT_EQ(homes.coreTemperatures.size(), 3U);
    EXPECT_EQ(homes.coreTemperatures.at(0).reading.label, "Core 0");
    EXPECT_EQ(homes.coreTemperatures.at(1).reading.label, "Core 0");
    EXPECT_EQ(homes.coreTemperatures.at(2).reading.label, "Core 4");

    // The package, a core no processor names (offline), then the kernel's CPU zones, then the board's readings
    // that name the CPU: the CPU's own driver first.
    ASSERT_EQ(homes.cpu.size(), 6U);
    EXPECT_EQ(homes.cpu[0].reading.label, "Package id 0");
    EXPECT_EQ(homes.cpu[1].reading.label, "Core 99");
    EXPECT_EQ(homes.cpu[2].reading.label, "TCPU");
    EXPECT_EQ(homes.cpu[3].reading.label, "x86_pkg_temp");
    EXPECT_EQ(homes.cpu[4].deviceName, "dell_ddv");
    EXPECT_EQ(homes.cpu[4].reading.label, "CPU");
    EXPECT_EQ(homes.cpu[5].reading.label, "CPU Fan");
    ASSERT_NE(Domain::cpuTemperature(homes), nullptr);
    EXPECT_EQ(Domain::cpuTemperature(homes)->reading.label, "Package id 0");

    ASSERT_EQ(homes.disks.size(), 1U);
    ASSERT_EQ(homes.disks.at("nvme0n1").size(), 2U);
    EXPECT_EQ(Domain::firstTemperature(homes.disks.at("nvme0n1"))->reading.label, "Composite");

    ASSERT_EQ(homes.battery.size(), 3U);
    EXPECT_EQ(homes.battery[1].reading.kind, SensorKind::Voltage);
    EXPECT_TRUE(homes.gpus.empty());

    // What stays on the System tab: the board's, the USB-C source's, the Wi-Fi card's and the other zones.
    std::vector<std::string> unplaced;
    for (const Platform::SensorDevice& chip : info.devices)
    {
        for (const Platform::SensorReading& sensor : chip.readings)
        {
            if (!homes.placed.contains(Domain::sensorKey(chip, sensor)))
            {
                unplaced.push_back(chip.name + ": " + sensor.label);
            }
        }
    }
    EXPECT_EQ(unplaced,
              (std::vector<std::string>{"ucsi_source_psy_USBC000:001: in0",
                                        "dell_ddv: SODIMM",
                                        "iwlwifi_1: temp1",
                                        "Thermal zones: INT3400 Thermal",
                                        "Thermal zones: SEN1"}));
}

TEST(SensorHomesTest, AWindowsDiskIsFoundByItsNumberWhateverItsLetters)
{
    EXPECT_EQ(Domain::sensorDiskName("0 C:"), "Disk 0");
    EXPECT_EQ(Domain::sensorDiskName("12 D: E:"), "Disk 12");
    EXPECT_EQ(Domain::sensorDiskName("1"), "Disk 1"); // no volume on it
    EXPECT_EQ(Domain::sensorDiskName("nvme0n1"), "nvme0n1");
    EXPECT_EQ(Domain::sensorDiskName("sda"), "sda");
    EXPECT_EQ(Domain::sensorDiskName(""), "");
}

TEST(SensorHomesTest, CarriesRangesAndHistories)
{
    const Platform::SensorsInfo info = laptop();
    const std::string key = Domain::sensorKey(info.devices[4], info.devices[4].readings[0]); // Package id 0
    const std::map<std::string, Domain::SensorRange> ranges{{key, Domain::SensorRange{.min = 50.0, .max = 62.0, .samples = 9}}};
    Domain::SensorTracker tracker;
    tracker.add(info, 10.0);
    tracker.add(info, 11.0);
    const Domain::SensorHomes homes = Domain::placeSensors(info, ranges, tracker.histories());
    const Domain::HomedSensor* package = Domain::cpuTemperature(homes);
    ASSERT_NE(package, nullptr);
    EXPECT_DOUBLE_EQ(package->range.value_or(Domain::SensorRange{}).max, 62.0);
    EXPECT_EQ(package->history.values.size(), 2U);
    EXPECT_EQ(package->deviceName, "coretemp");
    EXPECT_FALSE(homes.coreTemperatures.at(2).range.has_value());
}

TEST(SensorHomesTest, CoretempOfASecondPackageNamesItsOwnCores)
{
    Platform::SensorsInfo info;
    info.devices.push_back(
        device("coretemp", "hwmon1", {reading("Package id 0", "temp1", 50.0), reading("Core 0", "temp2", 40.0)}, driver("coretemp")));
    info.devices.push_back(
        device("coretemp #2", "hwmon2", {reading("Package id 1", "temp1", 60.0), reading("Core 0", "temp2", 45.0)}, driver("coretemp")));
    info.cpus = {{.cpu = 0, .package = 0, .core = 0}, {.cpu = 1, .package = 1, .core = 0}};
    const Domain::SensorHomes homes = Domain::placeSensors(info, {}, {});
    ASSERT_EQ(homes.coreTemperatures.size(), 2U);
    EXPECT_DOUBLE_EQ(homes.coreTemperatures.at(0).reading.value, 40.0);
    EXPECT_DOUBLE_EQ(homes.coreTemperatures.at(1).reading.value, 45.0);
    ASSERT_EQ(homes.cpu.size(), 2U);
    EXPECT_EQ(homes.cpu[1].deviceName, "coretemp #2");
}

TEST(SensorHomesTest, AmdCpuAndGpuChips)
{
    Platform::SensorsInfo info;
    info.devices.push_back(
        device("k10temp", "hwmon1", {reading("Tctl", "temp1", 65.0), reading("Tccd1", "temp3", 60.0)}, driver("k10temp")));
    Platform::SensorDeviceLinks gpu = driver("amdgpu");
    gpu.pciAddress = "0000:03:00.0";
    gpu.pciClass = 0x030000;
    info.devices.push_back(
        device("amdgpu", "hwmon4", {reading("edge", "temp1", 45.0), reading("vddgfx", "in0", 0.85, SensorKind::Voltage)}, gpu));
    // A NIC's hwmon on PCI: not a display controller, so it stays on the System tab.
    Platform::SensorDeviceLinks nic = driver("mlx5");
    nic.pciAddress = "0000:05:00.0";
    nic.pciClass = 0x020000;
    info.devices.push_back(device("mlx5", "hwmon5", {reading("temp1", "temp1", 55.0)}, nic));

    const Domain::SensorHomes homes = Domain::placeSensors(info, {}, {});
    ASSERT_EQ(homes.cpu.size(), 2U);
    EXPECT_EQ(Domain::cpuTemperature(homes)->reading.label, "Tctl");
    EXPECT_TRUE(homes.coreTemperatures.empty());
    ASSERT_EQ(homes.gpus.size(), 1U);
    EXPECT_EQ(homes.gpus.at("0000:03:00.0").size(), 2U);
    EXPECT_FALSE(homes.placed.contains(Domain::sensorKey(info.devices[2], info.devices[2].readings[0])));
}

// #5230: a Threadripper 1950X's Tctl reads 27 C above the die. The kernel then exports Tdie too, and the Overview
// (and the CPU temperature alert) take it; Tctl stays listed on the CPU tab.
TEST(SensorHomesTest, AnAmdTdieIsTakenOverItsOffsetTctl)
{
    Platform::SensorsInfo info;
    info.devices.push_back(device("k10temp",
                                  "hwmon1",
                                  {reading("Tctl", "temp1", 90.0), reading("Tdie", "temp2", 63.0), reading("Tccd1", "temp3", 60.0)},
                                  driver("k10temp")));
    const Domain::SensorHomes homes = Domain::placeSensors(info, {}, {});
    ASSERT_EQ(homes.cpu.size(), 3U);
    ASSERT_NE(Domain::cpuTemperature(homes), nullptr);
    EXPECT_EQ(Domain::cpuTemperature(homes)->reading.label, "Tdie");
    EXPECT_DOUBLE_EQ(Domain::cpuTemperature(homes)->reading.value, 63.0);
}

// Another chip's Tdie doesn't stand in for the first chip's Tctl.
TEST(SensorHomesTest, ATdieOnAnotherChipIsNotTaken)
{
    Platform::SensorsInfo info;
    info.devices.push_back(device("k10temp", "hwmon1", {reading("Tctl", "temp1", 65.0)}, driver("k10temp")));
    info.devices.push_back(
        device("k10temp #2", "hwmon2", {reading("Tctl", "temp1", 90.0), reading("Tdie", "temp2", 63.0)}, driver("k10temp")));
    const Domain::SensorHomes homes = Domain::placeSensors(info, {}, {});
    ASSERT_NE(Domain::cpuTemperature(homes), nullptr);
    EXPECT_EQ(Domain::cpuTemperature(homes)->reading.label, "Tctl");
    EXPECT_DOUBLE_EQ(Domain::cpuTemperature(homes)->reading.value, 65.0);
}

TEST(SensorHomesTest, OnlyALabelThatNamesTheCpuPlacesABoardReading)
{
    Platform::SensorsInfo info;
    info.devices.push_back(device("nct6798",
                                  "hwmon0",
                                  {
                                      reading("CPUTIN", "temp2", 40.0),
                                      reading("cpu_fan", "fan2", 900.0, SensorKind::Fan),
                                      reading("CPUs", "temp3", 30.0),
                                      reading("CPU2", "temp4", 30.0),
                                      reading("SYSTIN", "temp1", 30.0),
                                  },
                                  driver("nct6798")));
    const Domain::SensorHomes homes = Domain::placeSensors(info, {}, {});
    ASSERT_EQ(homes.cpu.size(), 2U);
    EXPECT_EQ(homes.cpu[0].reading.label, "CPUTIN");
    EXPECT_EQ(homes.cpu[1].reading.label, "cpu_fan");
}

// A CPU thermal zone the kernel exports as a hwmon chip (its zone is then left out) is the CPU's, after its own sensors.
TEST(SensorHomesTest, AHwmonChipNamedForACpuZoneIsTheCpus)
{
    Platform::SensorsInfo info;
    info.devices.push_back(device("x86_pkg_temp", "hwmon9", {reading("temp1", "temp1", 55.0)}, driver("x86_pkg_temp")));
    info.devices.push_back(device("coretemp", "hwmon8", {reading("Package id 0", "temp1", 59.0)}, driver("coretemp")));
    const Domain::SensorHomes homes = Domain::placeSensors(info, {}, {});
    ASSERT_EQ(homes.cpu.size(), 2U);
    EXPECT_EQ(homes.cpu[0].deviceName, "coretemp");
    EXPECT_EQ(homes.cpu[1].deviceName, "x86_pkg_temp");
}

TEST(SensorHomesTest, NothingPlacedWithoutLinks)
{
    // Windows' ACPI thermal zones, and any source that links nothing: every sensor stays on the System tab.
    Platform::SensorsInfo info;
    info.devices.push_back(device("Thermal zones", "thermal", {reading("TZ00", "\\_TZ.TZ00", 30.0)}, {}));
    const Domain::SensorHomes homes = Domain::placeSensors(info, {}, {});
    EXPECT_TRUE(homes.placed.empty());
    EXPECT_EQ(Domain::cpuTemperature(homes), nullptr);
}

TEST(SensorHomesTest, MatchesAGpuByItsPciAddress)
{
    Platform::GPUInfo drm;
    drm.id = "0000:03:00.0";
    EXPECT_TRUE(Domain::isGpuAt(drm, "0000:03:00.0"));
    EXPECT_FALSE(Domain::isGpuAt(drm, "0000:04:00.0"));

    Platform::GPUInfo nvml;
    nvml.id = "GPU-1234";
    nvml.pciLocation = Platform::PciLocation{.bus = 1, .device = 0, .function = std::nullopt};
    EXPECT_TRUE(Domain::isGpuAt(nvml, "0000:01:00.0"));
    EXPECT_FALSE(Domain::isGpuAt(nvml, "0000:02:00.0"));

    // Two GPUs at the same bus in different PCI domains keep their own sensors.
    Platform::GPUInfo rocm;
    rocm.id = "amd_0";
    rocm.pciLocation = Platform::PciLocation{.bus = 3, .device = 0, .function = 0, .domain = 1};
    EXPECT_TRUE(Domain::isGpuAt(rocm, "0001:03:00.0"));
    EXPECT_FALSE(Domain::isGpuAt(rocm, "0000:03:00.0"));

    const std::optional<Platform::PciLocation> vmd = Domain::parsePciAddress("10000:e1:00.0");
    EXPECT_TRUE(vmd.has_value());
    const Platform::PciLocation location = vmd.value_or(Platform::PciLocation{});
    EXPECT_EQ(location.bus, 0xE1U);
    EXPECT_EQ(location.function, std::optional<std::uint32_t>(0));
    EXPECT_EQ(location.domain, std::optional<std::uint32_t>(0x10000));
    EXPECT_FALSE(Domain::parsePciAddress("nvme0").has_value());
    EXPECT_FALSE(Domain::parsePciAddress("0000:03:00:0").has_value());
}
