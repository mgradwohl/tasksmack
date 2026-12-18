#pragma once

// The disks' and batteries' own temperatures (#4893), without a vendor driver or administrator rights: each physical
// disk's from IOCTL_STORAGE_QUERY_PROPERTY / StorageDeviceTemperatureProperty, as Settings > Storage shows it, and
// each battery's from IOCTL_BATTERY_QUERY_INFORMATION / BatteryTemperature, which many batteries don't answer.
// The devices stay open between reads, so a sample sends only the temperature queries. The calls are tables of
// function pointers, the system's by default, so tests feed fixed answers (test_WindowsDeviceSensors.cpp).

// clang-format off
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
// clang-format on

#include "Platform/ISystemInfoProbe.h"
#include "WindowsBatteryInfo.h"
#include "WindowsHandles.h"
#include "WindowsStorage.h"

#include <chrono>
#include <cstddef>
#include <expected>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace Platform::WindowsDeviceSensors
{

/// The calls a DeviceSensorReader makes.
struct Functions
{
    WindowsStorage::Functions storage; ///< openPhysicalDrive and deviceIoControl
    /// Whether the device is powered up: a disk that is asleep, or may be, isn't asked, as that could wake it.
    BOOL(WINAPI* getDevicePowerState)(HANDLE device, BOOL* on) = &::GetDevicePowerState;
    Windows::BatteryDeviceFunctions battery;
};

/// The temperatures in a StorageDeviceTemperatureProperty answer (STORAGE_TEMPERATURE_DATA_DESCRIPTOR): the drive's
/// own first ("Temperature"), then its further sensors ("Sensor 1"), each known by the index the drive gives it. Empty when the answer is
/// cut short or the drive reports none.
[[nodiscard]] std::vector<SensorReading> parseDiskTemperatures(std::span<const std::byte> answer);

/// A BatteryTemperature answer, tenths of a kelvin, in degrees Celsius; nullopt for a value no working battery has
/// (0 and all ones are what a driver without the reading gives).
[[nodiscard]] std::optional<double> batteryCelsius(ULONG tenthsOfKelvin) noexcept;

/// Reads the disks' and batteries' temperatures, with the devices kept open from read to read. Unsynchronized: each
/// sampler owns its own probe, and so its own reader.
class DeviceSensorReader
{
  public:
    explicit DeviceSensorReader(const Functions& functions = {}) : m_Fns(functions)
    {}

    /// Adds one device to @p info for each disk and battery that gives a temperature at @p now. Disks are looked for
    /// again every SENSOR_LINKS_RESCAN_INTERVAL_SECONDS and batteries every BATTERY_INFO_REFRESH_SECONDS
    /// (Domain/SamplingConfig.h); one that doesn't answer isn't asked again before that.
    void read(SensorsInfo& info, std::chrono::steady_clock::time_point now);

  private:
    struct Disk
    {
        int index = 0;
        Windows::UniqueHandle handle;
    };
    struct Battery
    {
        std::size_t number = 0; ///< From 1, in the system's order: what it is called, not what it is known by
        Windows::BatteryDevice device;
    };

    /// A disk that didn't answer, and so isn't asked again before the next rescan.
    struct Unanswered
    {};

    void rescan(std::chrono::steady_clock::time_point now);
    /// The disk's temperatures as a device; nullopt in it when it is asleep, or not known to be awake (kept, and not
    /// asked, which could wake it); Unanswered when it gave none (dropped).
    [[nodiscard]] std::expected<std::optional<SensorDevice>, Unanswered> readDisk(const Disk& disk) const;
    /// The battery's temperature as a device, or nullopt when it gave none (dropped). One whose tag is out of date was
    /// swapped: the next read looks for batteries again.
    [[nodiscard]] std::optional<SensorDevice> readBattery(const Battery& battery);

    Functions m_Fns;
    std::vector<Disk> m_Disks;
    std::vector<Battery> m_Batteries;
    std::optional<std::chrono::steady_clock::time_point> m_DisksFoundAt;
    std::optional<std::chrono::steady_clock::time_point> m_BatteriesFoundAt;
};

} // namespace Platform::WindowsDeviceSensors
