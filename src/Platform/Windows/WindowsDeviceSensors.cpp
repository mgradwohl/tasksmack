#include "WindowsDeviceSensors.h"

#include "Domain/SamplingConfig.h"
#include "Platform/ISystemInfoProbe.h"
#include "WinString.h"
#include "WindowsBatteryInfo.h"
#include "WindowsHandles.h"
#include "WindowsStorage.h"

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

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstring>
#include <expected>
#include <format>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace Platform::WindowsDeviceSensors
{

namespace
{

/// STORAGE_TEMPERATURE_VALUE_NOT_REPORTED, as the SHORT fields read it.
constexpr SHORT NOT_REPORTED = static_cast<SHORT>(0x8000);

/// Room for a drive's own temperature and the eight further sensors an NVMe drive may have.
constexpr std::size_t MAX_TEMPERATURES = 9;
constexpr std::size_t INFO_OFFSET = offsetof(STORAGE_TEMPERATURE_DATA_DESCRIPTOR, TemperatureInfo);

/// A threshold the drive sets; a drive without one gives "not reported" or 0.
[[nodiscard]] std::optional<double> threshold(SHORT celsius)
{
    return celsius > 0 ? std::optional<double>(celsius) : std::nullopt;
}

} // namespace

std::vector<SensorReading> parseDiskTemperatures(std::span<const std::byte> answer)
{
    std::vector<SensorReading> readings;
    if (answer.size() < INFO_OFFSET)
    {
        return readings;
    }
    STORAGE_TEMPERATURE_DATA_DESCRIPTOR header{};
    std::memcpy(&header, answer.data(), INFO_OFFSET);
    const std::size_t present = (answer.size() - INFO_OFFSET) / sizeof(STORAGE_TEMPERATURE_INFO);
    const std::size_t count = std::min<std::size_t>(header.InfoCount, present);
    // By the index the drive gives each sensor, not its place in the answer, so one that comes and goes doesn't move
    // the others. An index given twice names the first.
    std::map<WORD, STORAGE_TEMPERATURE_INFO> sensors;
    for (std::size_t i = 0; i < count; ++i)
    {
        STORAGE_TEMPERATURE_INFO sensor{};
        std::memcpy(&sensor, answer.subspan(INFO_OFFSET + (i * sizeof(sensor))).data(), sizeof(sensor));
        sensors.try_emplace(sensor.Index, sensor);
    }
    for (const auto& [index, sensor] : sensors)
    {
        if (sensor.Temperature == NOT_REPORTED)
        {
            continue;
        }
        const bool drive = index == 0; // the drive's own, which the drive-wide limits apply to
        std::optional<double> high = drive ? threshold(header.WarningTemperature) : std::nullopt;
        if (!high.has_value())
        {
            high = threshold(sensor.OverThreshold);
        }
        readings.push_back({
            .kind = SensorKind::Temperature,
            .label = drive ? std::string("Temperature") : std::format("Sensor {}", index),
            .id = std::format("temp{}", index),
            .value = static_cast<double>(sensor.Temperature),
            .high = high,
            .critical = drive ? threshold(header.CriticalTemperature) : std::nullopt,
        });
    }
    return readings;
}

std::optional<double> batteryCelsius(ULONG tenthsOfKelvin) noexcept
{
    constexpr double ZERO_CELSIUS_KELVIN = 273.15;
    constexpr double LOWEST = -40.0;
    constexpr double HIGHEST = 125.0;
    const double celsius = (static_cast<double>(tenthsOfKelvin) / 10.0) - ZERO_CELSIUS_KELVIN;
    return celsius >= LOWEST && celsius <= HIGHEST ? std::optional<double>(celsius) : std::nullopt;
}

void DeviceSensorReader::read(SensorsInfo& info, std::chrono::steady_clock::time_point now)
{
    rescan(now);
    std::erase_if(m_Disks,
                  [&](const Disk& disk)
                  {
                      std::expected<std::optional<SensorDevice>, Unanswered> device = readDisk(disk);
                      if (!device.has_value())
                      {
                          return true;
                      }
                      if (device->has_value())
                      {
                          info.devices.push_back(std::move(**device));
                      }
                      return false;
                  });
    std::erase_if(m_Batteries,
                  [&](const Battery& battery)
                  {
                      std::optional<SensorDevice> device = readBattery(battery);
                      if (!device.has_value())
                      {
                          return true;
                      }
                      info.devices.push_back(std::move(*device));
                      return false;
                  });
}

void DeviceSensorReader::rescan(std::chrono::steady_clock::time_point now)
{
    namespace Sampling = Domain::Sampling;
    if (!m_DisksFoundAt.has_value() || now - *m_DisksFoundAt >= std::chrono::seconds(Sampling::SENSOR_LINKS_RESCAN_INTERVAL_SECONDS))
    {
        m_DisksFoundAt = now;
        m_Disks.clear();
        for (int index = 0; index < WindowsStorage::MAX_PHYSICAL_DRIVES; ++index)
        {
            if (Windows::UniqueHandle handle = m_Fns.storage.openPhysicalDrive(index); handle)
            {
                m_Disks.push_back({.index = index, .handle = std::move(handle)});
            }
        }
    }
    if (!m_BatteriesFoundAt.has_value() || now - *m_BatteriesFoundAt >= std::chrono::seconds(Sampling::BATTERY_INFO_REFRESH_SECONDS))
    {
        m_BatteriesFoundAt = now;
        m_Batteries.clear();
        for (Windows::BatteryDevice& device : Windows::scanBatteries(m_Fns.battery).devices)
        {
            m_Batteries.push_back({.number = m_Batteries.size() + 1, .device = std::move(device)});
        }
    }
}

std::expected<std::optional<SensorDevice>, DeviceSensorReader::Unanswered> DeviceSensorReader::readDisk(const Disk& disk) const
{
    BOOL on = FALSE;
    if (m_Fns.getDevicePowerState(disk.handle.get(), &on) == FALSE || on == FALSE)
    {
        return std::nullopt; // asleep, or not known to be awake: no reading, and nothing that could wake it
    }
    constexpr std::size_t BYTES = INFO_OFFSET + (MAX_TEMPERATURES * sizeof(STORAGE_TEMPERATURE_INFO));
    const auto answer = WindowsStorage::queryProperty(m_Fns.storage, disk.handle.get(), StorageDeviceTemperatureProperty, BYTES);
    std::vector<SensorReading> readings = answer.has_value() ? parseDiskTemperatures(*answer) : std::vector<SensorReading>{};
    if (readings.empty())
    {
        return std::unexpected(Unanswered{});
    }
    const std::string name = std::format("Disk {}", disk.index);
    return SensorDevice{
        .name = name,
        .id = std::format("disk{}", disk.index),
        .readings = std::move(readings),
        .links = {.driver = "disk", .pciAddress = {}, .pciClass = 0, .disks = {name}, .battery = false},
    };
}

std::optional<SensorDevice> DeviceSensorReader::readBattery(const Battery& battery)
{
    BATTERY_QUERY_INFORMATION query{};
    query.BatteryTag = battery.device.tag;
    query.InformationLevel = BatteryTemperature;
    ULONG tenthsOfKelvin = 0;
    DWORD bytes = 0;
    if (m_Fns.battery.deviceIoControl(battery.device.handle.get(),
                                      IOCTL_BATTERY_QUERY_INFORMATION,
                                      &query,
                                      sizeof(query),
                                      &tenthsOfKelvin,
                                      sizeof(tenthsOfKelvin),
                                      &bytes,
                                      nullptr) == FALSE)
    {
        const DWORD error = GetLastError();
        if (error == ERROR_FILE_NOT_FOUND || error == ERROR_NO_SUCH_DEVICE)
        {
            m_BatteriesFoundAt.reset();
        }
        return std::nullopt;
    }
    const std::optional<double> celsius = bytes == sizeof(tenthsOfKelvin) ? batteryCelsius(tenthsOfKelvin) : std::nullopt;
    if (!celsius.has_value())
    {
        return std::nullopt;
    }
    SensorDevice device{
        .name = battery.number == 1 ? std::string("Battery") : std::format("Battery {}", battery.number),
        // By its slot: the numbers move up when another battery is taken out, and its history must not.
        .id = std::format("battery {}", WinString::wideToUtf8(battery.device.path)),
        .readings = {},
        .links = {.driver = "battery", .pciAddress = {}, .pciClass = 0, .disks = {}, .battery = true},
    };
    device.readings.push_back(
        {.kind = SensorKind::Temperature, .label = "Temperature", .id = "temperature", .value = *celsius, .high = {}, .critical = {}});
    return device;
}

} // namespace Platform::WindowsDeviceSensors
