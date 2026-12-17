#include "SensorHomes.h"

#include "Domain/SensorTracker.h"
#include "Platform/GPUTypes.h"
#include "Platform/ISystemInfoProbe.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <format>
#include <iterator>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Domain
{

namespace
{

/// hwmon drivers that measure the CPU itself: Intel's per-core and package sensor, AMD's, and older ones.
constexpr std::array<std::string_view, 7> CPU_DRIVERS{
    "coretemp",
    "k10temp",
    "zenpower",
    "k8temp",
    "via_cputemp",
    "fam15h_power",
    "cpu_thermal",
};

/// Thermal zone types that measure the CPU package: the kernel's x86 package zone, an ARM SoC's CPU zone,
/// and Intel DPTF's processor participant (TCPU, and TCPU_PCI for its PCI device).
constexpr std::array<std::string_view, 5> CPU_ZONES{
    "x86_pkg_temp",
    "cpu-thermal",
    "cpu_thermal",
    "TCPU",
    "TCPU_PCI",
};

/// Whether a board chip's reading names the CPU (#4876): an embedded controller's "CPU" temperature and "CPU Fan"
/// (dell_ddv), a Super I/O's "CPUTIN" and "CPU_FAN". Case is ignored; "CPUs" or "CPU2" elsewhere in a label aren't.
[[nodiscard]] bool namesTheCpu(std::string_view label)
{
    const auto upper = [](char c)
    {
        return (c >= 'a' && c <= 'z') ? static_cast<char>(c - 'a' + 'A') : c;
    };
    if (label.size() < 3 || upper(label[0]) != 'C' || upper(label[1]) != 'P' || upper(label[2]) != 'U')
    {
        return false;
    }
    const std::string_view rest = label.substr(3);
    if (rest.empty() || rest.front() == ' ' || rest.front() == '_')
    {
        return true;
    }
    return rest.size() == 3 && upper(rest[0]) == 'T' && upper(rest[1]) == 'I' && upper(rest[2]) == 'N';
}

/// A PCI display controller's class (0x03xxxx: VGA, XGA, 3D, other display).
constexpr std::uint32_t PCI_CLASS_DISPLAY = 0x03U;

[[nodiscard]] bool contains(std::span<const std::string_view> names, std::string_view name)
{
    return std::ranges::find(names, name) != names.end();
}

/// The number after @p prefix in @p label ("Core 12" -> 12), or nullopt.
[[nodiscard]] std::optional<std::uint32_t> numberAfter(std::string_view label, std::string_view prefix)
{
    if (!label.starts_with(prefix) || label.size() == prefix.size())
    {
        return std::nullopt;
    }
    std::uint32_t value = 0;
    const char* const first = label.data() + prefix.size();
    const char* const last = label.data() + label.size();
    if (std::from_chars(first, last, value, 10).ptr != last)
    {
        return std::nullopt;
    }
    return value;
}

/// The package a coretemp device measures, from its "Package id P" reading; nullopt without one.
[[nodiscard]] std::optional<std::uint32_t> coretempPackage(const Platform::SensorDevice& device)
{
    for (const Platform::SensorReading& reading : device.readings)
    {
        if (const std::optional<std::uint32_t> package = numberAfter(reading.label, "Package id "); package.has_value())
        {
            return package;
        }
    }
    return std::nullopt;
}

/// Places one sensor at a time, with what the sampler kept of it (by sensorKey()), and records it as placed.
class Placer
{
  public:
    Placer(const std::map<std::string, SensorRange>* ranges, const std::map<std::string, SensorHistory>* histories)
        : m_Ranges(ranges), m_Histories(histories)
    {}

    [[nodiscard]] HomedSensor make(const Platform::SensorDevice& device, const Platform::SensorReading& reading)
    {
        HomedSensor sensor{.key = sensorKey(device, reading), .deviceName = device.name, .reading = reading, .history = {}, .range = {}};
        if (const auto it = m_Histories->find(sensor.key); it != m_Histories->end())
        {
            sensor.history = it->second;
        }
        if (const auto it = m_Ranges->find(sensor.key); it != m_Ranges->end())
        {
            sensor.range = it->second;
        }
        m_Homes.placed.insert(sensor.key);
        return sensor;
    }

    SensorHomes m_Homes;
    std::vector<HomedSensor> m_CpuZones; ///< After the CPU's own sensors in m_Homes.cpu
    std::vector<HomedSensor> m_CpuBoard; ///< Last: a board chip's readings that name the CPU

  private:
    const std::map<std::string, SensorRange>* m_Ranges;
    const std::map<std::string, SensorHistory>* m_Histories;
};

void placeCoretemp(Placer& placer, const Platform::SensorDevice& device, std::span<const Platform::SensorCpuLocation> cpus)
{
    const std::optional<std::uint32_t> package = coretempPackage(device);
    for (const Platform::SensorReading& reading : device.readings)
    {
        const std::optional<std::uint32_t> core =
            (reading.kind == Platform::SensorKind::Temperature) ? numberAfter(reading.label, "Core ") : std::nullopt;
        bool onCore = false;
        if (core.has_value())
        {
            for (const Platform::SensorCpuLocation& location : cpus)
            {
                if (location.core == *core && (!package.has_value() || location.package == *package) &&
                    !placer.m_Homes.coreTemperatures.contains(location.cpu))
                {
                    placer.m_Homes.coreTemperatures.emplace(location.cpu, placer.make(device, reading));
                    onCore = true;
                }
            }
        }
        if (!onCore)
        {
            placer.m_Homes.cpu.push_back(placer.make(device, reading)); // the package, or a core no processor names
        }
    }
}

} // namespace

SensorHomes placeSensors(const Platform::SensorsInfo& sensors,
                         const std::map<std::string, SensorRange>& ranges,
                         const std::map<std::string, SensorHistory>& histories)
{
    Placer placer(&ranges, &histories);
    SensorHomes& homes = placer.m_Homes;
    for (const Platform::SensorDevice& device : sensors.devices)
    {
        if (device.links.driver == "coretemp")
        {
            placeCoretemp(placer, device, sensors.cpus);
        }
        else if (contains(CPU_DRIVERS, device.links.driver))
        {
            for (const Platform::SensorReading& reading : device.readings)
            {
                homes.cpu.push_back(placer.make(device, reading));
            }
        }
        else if (contains(CPU_ZONES, device.links.driver))
        {
            // A CPU thermal zone the kernel also exports as a hwmon chip (x86_pkg_temp, TCPU): readThermalZones()
            // then leaves the zone out, so the chip stands in for it, with the zones' priority.
            for (const Platform::SensorReading& reading : device.readings)
            {
                placer.m_CpuZones.push_back(placer.make(device, reading));
            }
        }
        else if (device.links.driver == "thermal")
        {
            for (const Platform::SensorReading& reading : device.readings)
            {
                if (contains(CPU_ZONES, reading.label))
                {
                    placer.m_CpuZones.push_back(placer.make(device, reading));
                }
            }
        }
        else if (!device.links.pciAddress.empty() && (device.links.pciClass >> 16U) == PCI_CLASS_DISPLAY)
        {
            std::vector<HomedSensor>& gpu = homes.gpus[device.links.pciAddress];
            for (const Platform::SensorReading& reading : device.readings)
            {
                gpu.push_back(placer.make(device, reading));
            }
        }
        else if (!device.links.disks.empty())
        {
            for (const Platform::SensorReading& reading : device.readings)
            {
                const HomedSensor sensor = placer.make(device, reading);
                for (const std::string& disk : device.links.disks)
                {
                    homes.disks[disk].push_back(sensor);
                }
            }
        }
        else if (device.links.battery)
        {
            for (const Platform::SensorReading& reading : device.readings)
            {
                homes.battery.push_back(placer.make(device, reading));
            }
        }
        else if (!device.links.driver.empty())
        {
            for (const Platform::SensorReading& reading : device.readings)
            {
                if (namesTheCpu(reading.label))
                {
                    placer.m_CpuBoard.push_back(placer.make(device, reading));
                }
            }
        }
    }
    // The CPU's own sensors first, so cpuTemperature() prefers them to the kernel's zones.
    homes.cpu.insert(homes.cpu.end(), std::make_move_iterator(placer.m_CpuZones.begin()), std::make_move_iterator(placer.m_CpuZones.end()));
    homes.cpu.insert(homes.cpu.end(), std::make_move_iterator(placer.m_CpuBoard.begin()), std::make_move_iterator(placer.m_CpuBoard.end()));
    return std::move(placer.m_Homes);
}

const HomedSensor* firstTemperature(const std::vector<HomedSensor>& sensors) noexcept
{
    const auto it =
        std::ranges::find(sensors, Platform::SensorKind::Temperature, [](const HomedSensor& sensor) { return sensor.reading.kind; });
    return it == sensors.end() ? nullptr : &*it;
}

std::string sensorDiskName(std::string_view storageName)
{
    const std::string_view number = storageName.substr(0, storageName.find(' '));
    const bool numbered = !number.empty() && number.find_first_not_of("0123456789") == std::string_view::npos;
    return numbered ? std::format("Disk {}", number) : std::string(storageName);
}

const HomedSensor* cpuTemperature(const SensorHomes& homes) noexcept
{
    const HomedSensor* const first = firstTemperature(homes.cpu);
    if (first == nullptr || first->reading.label != "Tctl")
    {
        return first;
    }
    // k10temp's Tctl carries an offset on some AMD CPUs (+20 C on a Ryzen 1800X, +27 C on a Threadripper 1950X),
    // and the kernel then exports the real die temperature as Tdie on the same chip (#5230).
    const auto tdie = std::ranges::find_if(homes.cpu,
                                           [first](const HomedSensor& sensor)
                                           {
                                               return sensor.reading.kind == Platform::SensorKind::Temperature &&
                                                      sensor.deviceName == first->deviceName && sensor.reading.label == "Tdie";
                                           });
    return tdie == homes.cpu.end() ? first : &*tdie;
}

std::optional<Platform::PciLocation> parsePciAddress(std::string_view pciAddress)
{
    // "dddd:bb:dd.f", hex
    const auto hexAt = [pciAddress](std::size_t offset, std::size_t length) -> std::optional<std::uint32_t>
    {
        if (offset + length > pciAddress.size())
        {
            return std::nullopt;
        }
        std::uint32_t value = 0;
        const char* const first = pciAddress.data() + offset;
        const char* const last = first + length;
        if (std::from_chars(first, last, value, 16).ptr != last)
        {
            return std::nullopt;
        }
        return value;
    };
    // The domain may be longer than four digits (VMD); the bus, device and function are the last ":bb:dd.f".
    constexpr std::size_t TAIL = 8;
    if (pciAddress.size() < 4 + TAIL)
    {
        return std::nullopt;
    }
    const std::size_t domainLength = pciAddress.size() - TAIL;
    if (pciAddress[domainLength] != ':' || pciAddress[domainLength + 3] != ':' || pciAddress[domainLength + 6] != '.')
    {
        return std::nullopt;
    }
    const std::optional<std::uint32_t> bus = hexAt(domainLength + 1, 2);
    const std::optional<std::uint32_t> device = hexAt(domainLength + 4, 2);
    const std::optional<std::uint32_t> function = hexAt(domainLength + 7, 1);
    const std::optional<std::uint32_t> domain = hexAt(0, domainLength);
    if (!domain.has_value() || !bus.has_value() || !device.has_value() || !function.has_value())
    {
        return std::nullopt;
    }
    return Platform::PciLocation{.bus = *bus, .device = *device, .function = *function, .domain = *domain};
}

bool isGpuAt(const Platform::GPUInfo& gpu, std::string_view pciAddress)
{
    if (gpu.id == pciAddress)
    {
        return true;
    }
    if (!gpu.pciLocation.has_value())
    {
        return false;
    }
    const std::optional<Platform::PciLocation> location = parsePciAddress(pciAddress);
    return location.has_value() && Platform::samePciLocation(*location, *gpu.pciLocation);
}

} // namespace Domain
