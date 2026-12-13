/// @file test_WindowsDeviceSensors.cpp
/// @brief The disks' and batteries' own temperatures on Windows (#4893), through fake device calls.

#include "Domain/SamplingConfig.h"
#include "Domain/SensorHomes.h"
#include "Platform/ISystemInfoProbe.h"
#include "Platform/Windows/WindowsDeviceSensors.h"
#include "Platform/Windows/WindowsHandles.h"

// clang-format off
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <winioctl.h>
#include <batclass.h>
// clang-format on

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace Platform::WindowsDeviceSensors
{
namespace
{

using Clock = std::chrono::steady_clock;

constexpr SHORT NOT_REPORTED = static_cast<SHORT>(0x8000);
constexpr Clock::time_point START{std::chrono::hours(1)};
constexpr std::chrono::seconds DISK_RESCAN{Domain::Sampling::SENSOR_LINKS_RESCAN_INTERVAL_SECONDS};
constexpr std::chrono::seconds BATTERY_RESCAN{Domain::Sampling::BATTERY_INFO_REFRESH_SECONDS};

/// A StorageDeviceTemperatureProperty answer for @p temperatures, with the drive-wide limits.
[[nodiscard]] std::vector<std::byte>
diskAnswer(const std::vector<SHORT>& temperatures, SHORT warning = NOT_REPORTED, SHORT critical = NOT_REPORTED, SHORT over = NOT_REPORTED)
{
    constexpr std::size_t HEADER = offsetof(STORAGE_TEMPERATURE_DATA_DESCRIPTOR, TemperatureInfo);
    std::vector<std::byte> bytes(HEADER + (temperatures.size() * sizeof(STORAGE_TEMPERATURE_INFO)));
    STORAGE_TEMPERATURE_DATA_DESCRIPTOR header{};
    header.WarningTemperature = warning;
    header.CriticalTemperature = critical;
    header.InfoCount = static_cast<WORD>(temperatures.size());
    std::memcpy(bytes.data(), &header, HEADER);
    for (std::size_t i = 0; i < temperatures.size(); ++i)
    {
        STORAGE_TEMPERATURE_INFO sensor{};
        sensor.Index = static_cast<WORD>(i);
        sensor.Temperature = temperatures[i];
        sensor.OverThreshold = over;
        std::memcpy(bytes.data() + HEADER + (i * sizeof(sensor)), &sensor, sizeof(sensor));
    }
    return bytes;
}

/// The machine the fakes answer for, set per test.
struct FakeMachine
{
    std::map<int, std::vector<std::byte>> disks; ///< Each disk's answer; empty: it refuses the query
    bool asleep = false;
    bool powerStateFails = false;
    int diskQueries = 0;
    std::vector<ULONG> batteries; ///< Each slot's battery's BatteryTemperature; 0: no battery in it
    DWORD batteryError = ERROR_SUCCESS;
    int batteryScans = 0;
    int batteryQueries = 0;
};

FakeMachine& machine()
{
    static FakeMachine instance;
    return instance;
}

/// A disk's handle is a real one (UniqueHandle closes it with the system's CloseHandle), known by its value.
std::map<HANDLE, int>& diskHandles()
{
    static std::map<HANDLE, int> handles;
    return handles;
}

Windows::UniqueHandle fakeOpenDrive(int index)
{
    if (!machine().disks.contains(index))
    {
        return {};
    }
    Windows::UniqueHandle handle(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    diskHandles()[handle.get()] = index;
    return handle;
}

BOOL WINAPI fakeDiskIoControl(
    HANDLE device, DWORD code, LPVOID /*in*/, DWORD /*inBytes*/, LPVOID out, DWORD outBytes, LPDWORD returned, LPOVERLAPPED /*overlapped*/)
{
    EXPECT_EQ(code, static_cast<DWORD>(IOCTL_STORAGE_QUERY_PROPERTY));
    ++machine().diskQueries;
    const std::vector<std::byte>& answer = machine().disks[diskHandles().at(device)];
    if (answer.empty())
    {
        SetLastError(ERROR_INVALID_FUNCTION);
        return FALSE;
    }
    *returned = std::min(outBytes, static_cast<DWORD>(answer.size()));
    std::memcpy(out, answer.data(), *returned);
    return TRUE;
}

BOOL WINAPI fakePowerState(HANDLE /*device*/, BOOL* on)
{
    if (machine().powerStateFails)
    {
        SetLastError(ERROR_NOT_SUPPORTED);
        return FALSE; // and leaves *on alone
    }
    *on = machine().asleep ? FALSE : TRUE;
    return TRUE;
}

std::vector<std::wstring> fakeBatteries()
{
    ++machine().batteryScans;
    std::vector<std::wstring> paths;
    paths.reserve(machine().batteries.size());
    for (std::size_t i = 0; i < machine().batteries.size(); ++i)
    {
        if (machine().batteries[i] != 0)
        {
            paths.push_back(std::to_wstring(i));
        }
    }
    return paths;
}

/// Battery n's handle is the value n + 1: only the fakes ever see it.
HANDLE WINAPI fakeOpenBattery(LPCWSTR path,
                              DWORD /*access*/,
                              DWORD /*share*/,
                              LPSECURITY_ATTRIBUTES /*security*/,
                              DWORD /*disposition*/,
                              DWORD /*flags*/,
                              HANDLE /*templateFile*/)
{
    // NOLINTNEXTLINE(performance-no-int-to-ptr) - a stand-in handle value, never dereferenced
    return reinterpret_cast<HANDLE>(static_cast<std::uintptr_t>(path[0] - L'0') + 1U);
}

BOOL WINAPI fakeCloseBattery(HANDLE /*handle*/)
{
    return TRUE;
}

BOOL WINAPI fakeBatteryIoControl(
    HANDLE device, DWORD code, LPVOID in, DWORD /*inBytes*/, LPVOID out, DWORD /*outBytes*/, LPDWORD returned, LPOVERLAPPED /*overlapped*/)
{
    const auto answer = [&](const auto& value)
    {
        std::memcpy(out, &value, sizeof(value));
        *returned = sizeof(value);
        return TRUE;
    };
    if (code == IOCTL_BATTERY_QUERY_TAG)
    {
        return answer(ULONG{7});
    }
    BATTERY_QUERY_INFORMATION query{};
    std::memcpy(&query, in, sizeof(query));
    EXPECT_EQ(query.BatteryTag, 7U);
    if (query.InformationLevel == BatteryInformation)
    {
        return answer(BATTERY_INFORMATION{});
    }
    if (query.InformationLevel != BatteryTemperature)
    {
        SetLastError(ERROR_INVALID_FUNCTION);
        return FALSE;
    }
    ++machine().batteryQueries;
    if (machine().batteryError != ERROR_SUCCESS)
    {
        SetLastError(machine().batteryError);
        return FALSE;
    }
    return answer(machine().batteries.at(reinterpret_cast<std::uintptr_t>(device) - 1U));
}

class WindowsDeviceSensorsTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        machine() = FakeMachine{};
        diskHandles().clear();
    }

    [[nodiscard]] static Functions fakes()
    {
        Functions functions;
        functions.storage.openPhysicalDrive = &fakeOpenDrive;
        functions.storage.deviceIoControl = &fakeDiskIoControl;
        functions.getDevicePowerState = &fakePowerState;
        functions.battery = {
            .enumerateBatteries = &fakeBatteries,
            .createFile = &fakeOpenBattery,
            .deviceIoControl = &fakeBatteryIoControl,
            .closeHandle = &fakeCloseBattery,
        };
        return functions;
    }

    [[nodiscard]] static SensorsInfo readAt(DeviceSensorReader& reader, Clock::time_point now)
    {
        SensorsInfo info;
        reader.read(info, now);
        return info;
    }
};

TEST(WindowsDiskTemperatureTest, ReadsTheDrivesOwnThenItsFurtherSensors)
{
    const std::vector<SensorReading> readings = parseDiskTemperatures(diskAnswer({46, NOT_REPORTED, 51}, 80, 85, 90));

    ASSERT_EQ(readings.size(), 2U) << "a sensor that reports no value is left out";
    EXPECT_EQ(readings[0].label, "Temperature");
    EXPECT_DOUBLE_EQ(readings[0].value, 46.0);
    EXPECT_EQ(readings[0].high, std::optional<double>(80.0)) << "the drive's warning limit";
    EXPECT_EQ(readings[0].critical, std::optional<double>(85.0));
    EXPECT_EQ(readings[1].label, "Sensor 2");
    EXPECT_EQ(readings[1].high, std::optional<double>(90.0)) << "its own limit";
    EXPECT_FALSE(readings[1].critical.has_value());
}

TEST(WindowsDiskTemperatureTest, ASensorIsKnownByTheIndexTheDriveGivesIt)
{
    // In the drive's order: sensor 4, sensor 2, the drive itself, and sensor 2 again.
    std::vector<std::byte> answer = diskAnswer({51, 49, 46, 99}, 80, 85);
    constexpr std::size_t HEADER = offsetof(STORAGE_TEMPERATURE_DATA_DESCRIPTOR, TemperatureInfo);
    constexpr std::array<WORD, 4> INDEXES{4, 2, 0, 2};
    for (std::size_t i = 0; i < INDEXES.size(); ++i)
    {
        const std::size_t at = HEADER + (i * sizeof(STORAGE_TEMPERATURE_INFO)) + offsetof(STORAGE_TEMPERATURE_INFO, Index);
        std::memcpy(std::span(answer).subspan(at).data(), &INDEXES.at(i), sizeof(WORD));
    }

    const std::vector<SensorReading> readings = parseDiskTemperatures(answer);

    ASSERT_EQ(readings.size(), 3U);
    EXPECT_EQ(readings[0].id, "temp0") << "the drive's own comes first";
    EXPECT_EQ(readings[0].label, "Temperature");
    EXPECT_DOUBLE_EQ(readings[0].value, 46.0);
    EXPECT_EQ(readings[0].critical, std::optional<double>(85.0));
    EXPECT_EQ(readings[1].id, "temp2");
    EXPECT_DOUBLE_EQ(readings[1].value, 49.0);
    EXPECT_EQ(readings[2].id, "temp4");
    EXPECT_EQ(readings[2].label, "Sensor 4");
    EXPECT_FALSE(readings[2].high.has_value()) << "the drive's limits aren't its sensors'";
}

TEST(WindowsDiskTemperatureTest, LimitsADriveDoesNotSetAreLeftOut)
{
    const std::vector<SensorReading> own = parseDiskTemperatures(diskAnswer({46}, NOT_REPORTED, NOT_REPORTED, 83));
    ASSERT_EQ(own.size(), 1U);
    EXPECT_EQ(own[0].high, std::optional<double>(83.0)) << "without a drive-wide limit, the sensor's";
    EXPECT_FALSE(own[0].critical.has_value());

    const std::vector<SensorReading> none = parseDiskTemperatures(diskAnswer({-5}, 0, 0, 0));
    ASSERT_EQ(none.size(), 1U);
    EXPECT_DOUBLE_EQ(none[0].value, -5.0);
    EXPECT_FALSE(none[0].high.has_value());
    EXPECT_FALSE(none[0].critical.has_value());
}

TEST(WindowsDiskTemperatureTest, ACutShortAnswerNeverReadsPastItsEnd)
{
    const std::vector<std::byte> full = diskAnswer({46, 47});
    EXPECT_EQ(parseDiskTemperatures(std::span(full).first(full.size() - 1)).size(), 1U);
    EXPECT_TRUE(parseDiskTemperatures(std::span(full).first(offsetof(STORAGE_TEMPERATURE_DATA_DESCRIPTOR, TemperatureInfo))).empty());
    EXPECT_TRUE(parseDiskTemperatures(std::span(full).first(4)).empty());
    EXPECT_TRUE(parseDiskTemperatures({}).empty());
}

TEST(WindowsBatteryTemperatureTest, OnlyATemperatureABatteryCanHave)
{
    ASSERT_TRUE(batteryCelsius(3032).has_value());
    EXPECT_NEAR(batteryCelsius(3032).value_or(0.0), 30.05, 1e-9);
    EXPECT_TRUE(batteryCelsius(2632).has_value()) << "ten below zero";
    EXPECT_FALSE(batteryCelsius(0).has_value());
    EXPECT_FALSE(batteryCelsius(0xFFFFFFFFU).has_value());
    EXPECT_FALSE(batteryCelsius(303).has_value()) << "whole kelvins or tenths of a degree Celsius";
}

TEST_F(WindowsDeviceSensorsTest, EachReadingGoesToItsDiskOrBattery)
{
    machine().disks = {{0, diskAnswer({46})}, {2, diskAnswer({39, 41})}};
    machine().batteries = {3032, 3052};
    DeviceSensorReader reader(fakes());

    const SensorsInfo info = readAt(reader, START);

    ASSERT_EQ(info.devices.size(), 4U);
    EXPECT_EQ(info.devices[0].name, "Disk 0");
    EXPECT_EQ(info.devices[1].name, "Disk 2");
    EXPECT_EQ(info.devices[2].name, "Battery");
    EXPECT_EQ(info.devices[3].name, "Battery 2");
    const Domain::SensorHomes homes = Domain::placeSensors(info, {}, {});
    ASSERT_TRUE(homes.disks.contains(Domain::sensorDiskName("0 C:"))) << "the storage probe's name for disk 0";
    EXPECT_DOUBLE_EQ(homes.disks.at("Disk 0").front().reading.value, 46.0);
    EXPECT_EQ(homes.disks.at(Domain::sensorDiskName("2 D: E:")).size(), 2U);
    ASSERT_EQ(homes.battery.size(), 2U);
    EXPECT_NEAR(homes.battery[0].reading.value, 30.05, 1e-9);
    EXPECT_EQ(homes.placed.size(), 5U) << "nothing is left for the System tab";
}

TEST_F(WindowsDeviceSensorsTest, ADiskWithoutATemperatureIsAskedAgainOnlyAtTheNextLook)
{
    machine().disks = {{0, {}}};
    DeviceSensorReader reader(fakes());

    EXPECT_TRUE(readAt(reader, START).devices.empty());
    EXPECT_TRUE(readAt(reader, START + std::chrono::seconds(1)).devices.empty());
    EXPECT_EQ(machine().diskQueries, 1);

    machine().disks = {{0, diskAnswer({46})}, {1, diskAnswer({30})}}; // another was plugged in
    EXPECT_EQ(readAt(reader, START + DISK_RESCAN).devices.size(), 2U);
}

TEST_F(WindowsDeviceSensorsTest, ASleepingDiskIsNotAsked)
{
    machine().disks = {{0, diskAnswer({46})}};
    machine().asleep = true;
    DeviceSensorReader reader(fakes());

    EXPECT_TRUE(readAt(reader, START).devices.empty());
    EXPECT_EQ(machine().diskQueries, 0);

    machine().asleep = false;
    EXPECT_EQ(readAt(reader, START + std::chrono::seconds(1)).devices.size(), 1U) << "kept, and read once it wakes";
}

TEST_F(WindowsDeviceSensorsTest, ADiskThatCantSayWhetherItSleepsIsNotAsked)
{
    machine().disks = {{0, diskAnswer({46})}};
    machine().powerStateFails = true;
    DeviceSensorReader reader(fakes());

    EXPECT_TRUE(readAt(reader, START).devices.empty());
    EXPECT_EQ(machine().diskQueries, 0);

    machine().powerStateFails = false;
    EXPECT_EQ(readAt(reader, START + std::chrono::seconds(1)).devices.size(), 1U) << "kept, and read once it can say";
}

TEST_F(WindowsDeviceSensorsTest, ABatteryKeepsItsIdWhenAnotherIsTakenOut)
{
    machine().batteries = {3032, 3052};
    DeviceSensorReader reader(fakes());
    const SensorsInfo both = readAt(reader, START);
    ASSERT_EQ(both.devices.size(), 2U);
    EXPECT_NE(both.devices[0].id, both.devices[1].id);

    machine().batteries[0] = 0;
    const SensorsInfo one = readAt(reader, START + BATTERY_RESCAN);
    ASSERT_EQ(one.devices.size(), 1U);
    EXPECT_EQ(one.devices[0].name, "Battery") << "the only one now";
    EXPECT_EQ(one.devices[0].id, both.devices[1].id);
}

TEST_F(WindowsDeviceSensorsTest, ABatteryWithoutATemperatureIsLeftAlone)
{
    machine().batteries = {3032};
    machine().batteryError = ERROR_INVALID_FUNCTION;
    DeviceSensorReader reader(fakes());

    EXPECT_TRUE(readAt(reader, START).devices.empty());
    EXPECT_TRUE(readAt(reader, START + DISK_RESCAN).devices.empty());
    EXPECT_EQ(machine().batteryQueries, 1);
    EXPECT_EQ(machine().batteryScans, 1);

    machine().batteryError = ERROR_SUCCESS;
    EXPECT_EQ(readAt(reader, START + BATTERY_RESCAN).devices.size(), 1U);
}

TEST_F(WindowsDeviceSensorsTest, ASwappedBatteryIsLookedForAtTheNextRead)
{
    machine().batteries = {3032};
    DeviceSensorReader reader(fakes());
    ASSERT_EQ(readAt(reader, START).devices.size(), 1U);

    machine().batteryError = ERROR_NO_SUCH_DEVICE; // what a tag out of date gets
    EXPECT_TRUE(readAt(reader, START + std::chrono::seconds(1)).devices.empty());

    machine().batteryError = ERROR_SUCCESS;
    EXPECT_EQ(readAt(reader, START + std::chrono::seconds(2)).devices.size(), 1U);
    EXPECT_EQ(machine().batteryScans, 2);
}

/// The real calls, on whatever disks and battery this machine has: none is needed for a pass.
TEST(WindowsDeviceSensorsLiveTest, EveryReadingIsATemperatureWithAHome)
{
    DeviceSensorReader reader;
    SensorsInfo info;
    reader.read(info, Clock::now());
    for (const SensorDevice& device : info.devices)
    {
        EXPECT_TRUE(device.links.battery || !device.links.disks.empty()) << device.name;
        for (const SensorReading& reading : device.readings)
        {
            RecordProperty(device.id + "_" + reading.id, std::to_string(reading.value));
            EXPECT_GT(reading.value, -60.0) << device.name;
            EXPECT_LT(reading.value, 150.0) << device.name;
        }
    }
}

} // namespace
} // namespace Platform::WindowsDeviceSensors
