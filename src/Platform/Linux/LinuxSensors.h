#pragma once

// The Linux Sensors section's facts (#1522), read under an injected root ("/" in the app, a fixture
// tree in tests): every hwmon chip's temperature, fan, voltage, current and power inputs
// (/sys/class/hwmon/hwmon*, Documentation/hwmon/sysfs-interface.rst) and the thermal zones
// (/sys/class/thermal/thermal_zone*) that no hwmon chip already reports. Only standard-library file
// access, so the parsing and the fixture tests build and run everywhere. Every file read here is
// world-readable.

#include "LinuxOsInfo.h"
#include "Platform/ISystemInfoProbe.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace Platform::LinuxSensors
{

/// One hwmon input family: the file prefix, the kind, and the divisor from the file's unit to the
/// kind's (millidegrees, RPM, millivolts, milliamps, microwatts).
struct InputFamily
{
    std::string_view prefix;
    SensorKind kind;
    double divisor;
    std::string_view inputSuffix; ///< "_input", or "_average" for power on chips that only average
};

inline constexpr std::array<InputFamily, 6> INPUT_FAMILIES{
    {
        {.prefix = "temp", .kind = SensorKind::Temperature, .divisor = 1000.0, .inputSuffix = "_input"},
        {.prefix = "fan", .kind = SensorKind::Fan, .divisor = 1.0, .inputSuffix = "_input"},
        {.prefix = "in", .kind = SensorKind::Voltage, .divisor = 1000.0, .inputSuffix = "_input"},
        {.prefix = "curr", .kind = SensorKind::Current, .divisor = 1000.0, .inputSuffix = "_input"},
        {.prefix = "power", .kind = SensorKind::Power, .divisor = 1'000'000.0, .inputSuffix = "_input"},
        {.prefix = "power", .kind = SensorKind::Power, .divisor = 1'000'000.0, .inputSuffix = "_average"},
    },
};

/// A whole hwmon value: a signed decimal integer, optionally followed by a newline; nullopt otherwise.
[[nodiscard]] inline std::optional<std::int64_t> parseSysfsInteger(std::string_view text)
{
    while (!text.empty() && (text.back() == '\n' || text.back() == ' ' || text.back() == '\r'))
    {
        text.remove_suffix(1);
    }
    if (text.empty())
    {
        return std::nullopt;
    }
    std::int64_t value = 0;
    const char* const first = text.data();
    const char* const last = first + text.size();
    const auto [ptr, ec] = std::from_chars(first, last, value, 10);
    if (ec != std::errc{} || ptr != last)
    {
        return std::nullopt;
    }
    return value;
}

/// The channel number of an input file name for @p family ("temp3_input" -> 3); nullopt when the name
/// isn't one of that family's inputs.
[[nodiscard]] inline std::optional<unsigned> inputChannel(std::string_view fileName, const InputFamily& family)
{
    if (!fileName.starts_with(family.prefix) || !fileName.ends_with(family.inputSuffix))
    {
        return std::nullopt;
    }
    const std::string_view digits =
        fileName.substr(family.prefix.size(), fileName.size() - family.prefix.size() - family.inputSuffix.size());
    unsigned channel = 0;
    const char* const first = digits.data();
    const char* const last = first + digits.size();
    const auto [ptr, ec] = std::from_chars(first, last, channel, 10);
    if (digits.empty() || ec != std::errc{} || ptr != last)
    {
        return std::nullopt;
    }
    return channel;
}

/// The label a channel without a driver label gets: "temp1", "fan2", "in0", as `sensors` prints it.
[[nodiscard]] inline std::string defaultLabel(const InputFamily& family, unsigned channel)
{
    return std::string(family.prefix) + std::to_string(channel);
}

/// The value of "<dir>/<prefix><channel>_<suffix>" in the kind's unit, or nullopt when it is missing
/// or not a number.
[[nodiscard]] inline std::optional<double>
readScaled(const std::filesystem::path& dir, const InputFamily& family, unsigned channel, std::string_view suffix)
{
    const std::string name = std::string(family.prefix) + std::to_string(channel) + std::string(suffix);
    const std::optional<std::int64_t> raw = parseSysfsInteger(LinuxOsInfo::readFile(dir / name));
    if (!raw.has_value())
    {
        return std::nullopt;
    }
    return static_cast<double>(*raw) / family.divisor;
}

/// One hwmon chip's readings, ordered by kind then channel, each identified by its input's channel
/// name ("temp1", "in1"), as labels can repeat across channels and kinds (#2340). A channel whose input
/// can't be read (a disconnected fan header reads as an error on some chips) is left out.
[[nodiscard]] inline std::vector<SensorReading> readHwmonReadings(const std::filesystem::path& dir)
{
    // (kind, channel, power input suffix) -> reading, so the order is stable and a chip that offers
    // both power1_input and power1_average reports the channel once.
    std::map<std::pair<SensorKind, unsigned>, SensorReading> byChannel;
    std::vector<std::string> fileNames;
    std::error_code ec;
    std::filesystem::directory_iterator entries(dir, ec);
    for (; !ec && entries != std::filesystem::directory_iterator{}; entries.increment(ec))
    {
        fileNames.push_back(entries->path().filename().string());
    }
    // Family by family, in INPUT_FAMILIES' order, whatever order the directory lists the files in: so
    // power*_input wins over power*_average for the same channel.
    for (const InputFamily& family : INPUT_FAMILIES)
    {
        for (const std::string& fileName : fileNames)
        {
            const std::optional<unsigned> channel = inputChannel(fileName, family);
            if (!channel.has_value() || byChannel.contains({family.kind, *channel}))
            {
                continue;
            }
            const std::optional<double> value = readScaled(dir, family, *channel, family.inputSuffix);
            if (!value.has_value())
            {
                continue;
            }
            const std::string labelFile = std::string(family.prefix) + std::to_string(*channel) + "_label";
            std::string id = defaultLabel(family, *channel);
            std::string label = LinuxOsInfo::readLine(dir / labelFile);
            if (label.empty())
            {
                label = id;
            }
            const bool temperature = family.kind == SensorKind::Temperature;
            byChannel.emplace(std::pair{family.kind, *channel},
                              SensorReading{
                                  .kind = family.kind,
                                  .label = std::move(label),
                                  .id = std::move(id),
                                  .value = *value,
                                  .high = temperature ? readScaled(dir, family, *channel, "_max") : std::nullopt,
                                  .critical = temperature ? readScaled(dir, family, *channel, "_crit") : std::nullopt,
                              });
        }
    }
    std::vector<SensorReading> readings;
    readings.reserve(byChannel.size());
    for (auto& [key, reading] : byChannel)
    {
        readings.push_back(std::move(reading));
    }
    return readings;
}

/// The thermal zones' temperatures, labelled by zone type ("x86_pkg_temp", "acpitz") and identified by
/// zone ("thermal_zone1"), since several zones can share a type (#2340), leaving out any type in
/// @p hwmonNames: those zones also register a hwmon chip, already listed, named after the type with each
/// '-' made '_' (the kernel's thermal_hwmon.c; a hwmon name can't hold '-'), so cpu-thermal's is cpu_thermal (#2445).
[[nodiscard]] inline std::vector<SensorReading> readThermalZones(const std::filesystem::path& root, const std::set<std::string>& hwmonNames)
{
    std::vector<std::pair<unsigned, SensorReading>> zones;
    std::error_code ec;
    std::filesystem::directory_iterator entries(root / "sys/class/thermal", ec);
    for (; !ec && entries != std::filesystem::directory_iterator{}; entries.increment(ec))
    {
        const std::string name = entries->path().filename().string();
        constexpr std::string_view PREFIX = "thermal_zone";
        unsigned index = 0;
        const char* const first = name.data() + std::min(PREFIX.size(), name.size());
        const char* const last = name.data() + name.size();
        if (!name.starts_with(PREFIX) || std::from_chars(first, last, index, 10).ptr != last || first == last)
        {
            continue;
        }
        const std::string type = LinuxOsInfo::readLine(entries->path() / "type");
        const std::optional<std::int64_t> milli = parseSysfsInteger(LinuxOsInfo::readFile(entries->path() / "temp"));
        std::string hwmonName = type;
        std::ranges::replace(hwmonName, '-', '_');
        if (type.empty() || !milli.has_value() || hwmonNames.contains(hwmonName))
        {
            continue;
        }
        zones.emplace_back(index,
                           SensorReading{
                               .kind = SensorKind::Temperature,
                               .label = type,
                               .id = name,
                               .value = static_cast<double>(*milli) / 1000.0,
                               .high = std::nullopt,
                               .critical = std::nullopt,
                           });
    }
    std::ranges::sort(zones, {}, &std::pair<unsigned, SensorReading>::first);
    std::vector<SensorReading> readings;
    readings.reserve(zones.size());
    for (auto& [index, reading] : zones)
    {
        readings.push_back(std::move(reading));
    }
    return readings;
}

/// Whether @p text is a PCI function's address, "dddd:bb:dd.f" in hex (the name sysfs gives a PCI device); the
/// domain can be longer than four digits (a VMD domain, "10000:e1:00.0").
[[nodiscard]] inline bool isPciAddress(std::string_view text)
{
    constexpr std::string_view TAIL = ":xx:xx.x";
    if (text.size() < 4 + TAIL.size())
    {
        return false;
    }
    const std::size_t domain = text.size() - TAIL.size();
    const auto isHex = [](char c)
    {
        return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
    };
    if (!std::ranges::all_of(text.substr(0, domain), isHex))
    {
        return false;
    }
    for (std::size_t i = 0; i < TAIL.size(); ++i)
    {
        const char c = text[domain + i];
        if (TAIL[i] == 'x' ? !isHex(c) : c != TAIL[i])
        {
            return false;
        }
    }
    return true;
}

/// Where a hwmon chip's `device` link at @p dir points, as written; none without one (#4876).
[[nodiscard]] inline std::optional<std::string> hwmonDeviceTarget(const std::filesystem::path& dir)
{
    std::error_code ec;
    const std::filesystem::path target = std::filesystem::read_symlink(dir / "device", ec);
    if (ec)
    {
        return std::nullopt;
    }
    return target.string();
}

/// The PCI function a hwmon chip drives, from its `device` link's @p target ("../../../0000:03:00.0", as
/// hwmonDeviceTarget() reads it); none when the chip's device isn't a PCI function (an NVMe controller's nvme0, a
/// platform device) (#4876).
[[nodiscard]] inline std::optional<std::string> hwmonPciAddress(const std::string& target)
{
    std::string name = std::filesystem::path(target).filename().string();
    if (!isPciAddress(name))
    {
        return std::nullopt;
    }
    return name;
}

/// The class code of the PCI function a hwmon chip at @p dir drives, from its device's `class` ("0x030000"); none
/// when it can't be read, so a real class of 0 (a pre-2.0 "unclassified" function) isn't taken for unread (#5224).
[[nodiscard]] inline std::optional<std::uint32_t> hwmonPciClass(const std::filesystem::path& dir)
{
    const std::string text = LinuxOsInfo::readLine(dir / "device/class");
    const std::size_t start = text.starts_with("0x") ? 2 : 0;
    std::uint32_t value = 0;
    const char* const first = text.c_str() + start;
    const char* const last = text.c_str() + text.size();
    // The error code too: an overflowing class ("0x100000000") is consumed whole but leaves value at 0 (#5269 review).
    if (const auto [ptr, ec] = std::from_chars(first, last, value, 16); first == last || ec != std::errc{} || ptr != last)
    {
        return std::nullopt;
    }
    return value;
}

/// Each disk's hwmon chips (#4876): the hwmon directory names ("hwmon2") under every /sys/block/<disk>/device,
/// directly (NVMe: the controller's) or under its hwmon/ (SATA with drivetemp), mapped to the disks they measure.
/// The same directories LinuxStorage::hwmonTemperature() reads a disk's temperature from.
[[nodiscard]] inline std::map<std::string, std::vector<std::string>> diskHwmons(const std::filesystem::path& root)
{
    std::map<std::string, std::vector<std::string>> byHwmon;
    std::error_code ec;
    std::filesystem::directory_iterator blocks(root / "sys/block", ec);
    for (; !ec && blocks != std::filesystem::directory_iterator{}; blocks.increment(ec))
    {
        const std::string disk = blocks->path().filename().string();
        const std::filesystem::path device = blocks->path() / "device";
        for (const std::filesystem::path& parent : {device, device / "hwmon"})
        {
            std::error_code listEc;
            std::filesystem::directory_iterator it(parent, listEc);
            for (; !listEc && it != std::filesystem::directory_iterator{}; it.increment(listEc))
            {
                const std::string hwmon = it->path().filename().string();
                if (hwmon.starts_with("hwmon") && hwmon.size() > 5)
                {
                    std::vector<std::string>& disks = byHwmon[hwmon];
                    if (std::ranges::find(disks, disk) == disks.end())
                    {
                        disks.push_back(disk);
                    }
                }
            }
        }
    }
    for (auto& [hwmon, disks] : byHwmon)
    {
        std::ranges::sort(disks);
    }
    return byHwmon;
}

/// Each online logical processor's package and core id (#4876), from
/// /sys/devices/system/cpu/cpuN/topology/{physical_package_id,core_id}, by processor number.
[[nodiscard]] inline std::vector<SensorCpuLocation> readCpuLocations(const std::filesystem::path& root)
{
    std::vector<SensorCpuLocation> cpus;
    std::error_code ec;
    std::filesystem::directory_iterator entries(root / "sys/devices/system/cpu", ec);
    for (; !ec && entries != std::filesystem::directory_iterator{}; entries.increment(ec))
    {
        const std::string name = entries->path().filename().string();
        constexpr std::string_view PREFIX = "cpu";
        std::size_t cpu = 0;
        const char* const first = name.data() + std::min(PREFIX.size(), name.size());
        const char* const last = name.data() + name.size();
        if (!name.starts_with(PREFIX) || first == last || std::from_chars(first, last, cpu, 10).ptr != last)
        {
            continue;
        }
        const std::optional<std::int64_t> package =
            parseSysfsInteger(LinuxOsInfo::readFile(entries->path() / "topology/physical_package_id"));
        const std::optional<std::int64_t> core = parseSysfsInteger(LinuxOsInfo::readFile(entries->path() / "topology/core_id"));
        if (!package.has_value() || !core.has_value() || *package < 0 || *core < 0 || !std::in_range<std::uint32_t>(*package) ||
            !std::in_range<std::uint32_t>(*core))
        {
            continue; // offline, or a kernel without topology
        }
        cpus.push_back({.cpu = cpu, .package = static_cast<std::uint32_t>(*package), .core = static_cast<std::uint32_t>(*core)});
    }
    std::ranges::sort(cpus, {}, &SensorCpuLocation::cpu);
    return cpus;
}

/// The links that tie sensors to their components (#4876), which change only on hotplug: the disks under each hwmon
/// chip, each chip's PCI function, and each logical processor's package and core. Read every
/// SENSOR_LINKS_RESCAN_INTERVAL_SECONDS (Domain/SamplingConfig.h) by the probe that keeps them, not on every sample.
struct SensorLinkFacts
{
    struct Pci
    {
        std::string address;
        std::uint32_t pciClass = 0;
        /// Where the chip's `device` link pointed when read: a hwmonN number a new chip reuses within the rescan
        /// interval points elsewhere, so the links are read again rather than given to the wrong component.
        std::string device;
    };
    std::map<std::string, std::vector<std::string>> hwmonDisks; ///< By hwmon directory ("hwmon2")
    std::map<std::string, Pci> hwmonPci;                        ///< By hwmon directory; every chip read, linked or not
    std::vector<SensorCpuLocation> cpus;
};

/// A hwmon chip's index ("hwmon2": 2) and directory.
using HwmonChipDirs = std::vector<std::pair<unsigned, std::filesystem::path>>;

/// The hwmon directories under @p root, sorted by index ("hwmon0", "hwmon1", ... "hwmon10"); none when
/// /sys/class/hwmon can't be listed.
[[nodiscard]] inline std::optional<HwmonChipDirs> hwmonChipDirs(const std::filesystem::path& root)
{
    std::error_code ec;
    std::filesystem::directory_iterator chips(root / "sys/class/hwmon", ec);
    if (ec)
    {
        return std::nullopt;
    }
    HwmonChipDirs chipDirs;
    for (; !ec && chips != std::filesystem::directory_iterator{}; chips.increment(ec))
    {
        const std::string name = chips->path().filename().string();
        unsigned index = 0;
        const char* const first = name.data() + std::min<std::size_t>(5, name.size());
        const char* const last = name.data() + name.size();
        if (name.starts_with("hwmon") && first != last && std::from_chars(first, last, index, 10).ptr == last)
        {
            chipDirs.emplace_back(index, chips->path());
        }
    }
    std::ranges::sort(chipDirs, {}, &std::pair<unsigned, std::filesystem::path>::first);
    return chipDirs;
}

/// The link facts under @p root (#4876) for the chips in @p chipDirs: the list the caller already has, so a sample that
/// reads the links again lists /sys/class/hwmon once, not twice (#5224).
[[nodiscard]] inline SensorLinkFacts readSensorLinkFacts(const std::filesystem::path& root,
                                                         std::span<const std::pair<unsigned, std::filesystem::path>> chipDirs)
{
    SensorLinkFacts links;
    links.hwmonDisks = diskHwmons(root);
    for (const auto& [index, dir] : chipDirs)
    {
        std::optional<std::string> device = hwmonDeviceTarget(dir);
        std::optional<std::string> address = device.has_value() ? hwmonPciAddress(*device) : std::nullopt;
        // A PCI function whose class can't be read keeps its address and reads as class 0, as before #5224.
        const std::uint32_t pciClass = address.has_value() ? hwmonPciClass(dir).value_or(0U) : 0U;
        links.hwmonPci.emplace(dir.filename().string(),
                               SensorLinkFacts::Pci{
                                   .address = std::move(address).value_or(std::string{}),
                                   .pciClass = pciClass,
                                   .device = std::move(device).value_or(std::string{}),
                               });
    }
    links.cpus = readCpuLocations(root);
    return links;
}

/// The chips in @p chipDirs (hwmonChipDirs()), none when it couldn't be listed, as a span: read without copying them.
[[nodiscard]] inline std::span<const std::pair<unsigned, std::filesystem::path>>
chipSpan(const std::optional<HwmonChipDirs>& chipDirs) noexcept
{
    return chipDirs.has_value() ? std::span<const std::pair<unsigned, std::filesystem::path>>(*chipDirs)
                                : std::span<const std::pair<unsigned, std::filesystem::path>>{};
}

/// The link facts under @p root, listing the chips itself: for a one-off read.
[[nodiscard]] inline SensorLinkFacts readSensorLinkFacts(const std::filesystem::path& root)
{
    return readSensorLinkFacts(root, chipSpan(hwmonChipDirs(root)));
}

/// Whether @p links knows every hwmon chip in @p chipDirs: a chip added since they were read (a drive or GPU
/// hotplugged) has them read again at once rather than at the next rescan.
[[nodiscard]] inline bool linksCover(const SensorLinkFacts& links, std::span<const std::pair<unsigned, std::filesystem::path>> chipDirs)
{
    return std::ranges::all_of(chipDirs,
                               [&links](const auto& chip)
                               {
                                   const auto it = links.hwmonPci.find(chip.second.filename().string());
                                   // The same chip, not just the same number: one readlink per chip per sample.
                                   return it != links.hwmonPci.end() &&
                                          it->second.device == hwmonDeviceTarget(chip.second).value_or(std::string{});
                               });
}

/// The facts under @p root into @p info, tied to their components by @p links (readSensorLinkFacts()), for the chips
/// in @p chipDirs (hwmonChipDirs(), none when it couldn't be listed): a caller that already listed them for
/// linksCover() passes that list, so /sys/class/hwmon is listed once a sample (#5224).
inline void readSensorFacts(const std::filesystem::path& root,
                            SensorsInfo& info,
                            const SensorLinkFacts& links,
                            const std::optional<HwmonChipDirs>& chipList)
{
    info.available = true;
    info.listed = chipList.has_value();
    // Listed first and sorted by hwmon index, so devices of the same name are numbered in a stable order.
    const std::span<const std::pair<unsigned, std::filesystem::path>> chipDirs = chipSpan(chipList);

    std::set<std::string> hwmonNames;
    std::map<std::string, unsigned> seen;
    for (const auto& [index, dir] : chipDirs)
    {
        std::string name = LinuxOsInfo::readLine(dir / "name");
        if (name.empty())
        {
            name = "hwmon" + std::to_string(index);
        }
        hwmonNames.insert(name);
        std::vector<SensorReading> readings = readHwmonReadings(dir);
        if (readings.empty())
        {
            continue; // a chip with nothing to read (an AC adapter's online flag only)
        }
        const unsigned count = ++seen[name];
        std::string id = dir.filename().string();
        // What the chip is part of (#4876): a PCI function (a GPU's own hwmon), disks, or a battery.
        SensorLinkFacts::Pci pci;
        if (const auto it = links.hwmonPci.find(id); it != links.hwmonPci.end())
        {
            pci = it->second;
        }
        std::vector<std::string> disks;
        if (const auto it = links.hwmonDisks.find(id); it != links.hwmonDisks.end())
        {
            disks = it->second;
        }
        // Identified by its hwmon directory, which stays its own while other chips come and go, unlike the
        // "#2" its name may take (#2340).
        info.devices.push_back({
            .name = (count == 1) ? name : name + " #" + std::to_string(count),
            .id = std::move(id),
            .readings = std::move(readings),
            .links =
                {
                    .driver = name,
                    .pciAddress = std::move(pci.address),
                    .pciClass = pci.pciClass,
                    .disks = std::move(disks),
                    // A system battery: a peripheral's (scope "Device": a mouse, a pen) isn't, as the power probe
                    // decides too, and its sensors stay on the System tab.
                    .battery =
                        LinuxOsInfo::readLine(dir / "device/type") == "Battery" && LinuxOsInfo::readLine(dir / "device/scope") != "Device",
                },
        });
    }

    std::vector<SensorReading> zones = readThermalZones(root, hwmonNames);
    if (!zones.empty())
    {
        info.listed = true;
        info.devices.push_back({
            .name = "Thermal zones",
            .id = "thermal",
            .readings = std::move(zones),
            .links =
                {
                    .driver = "thermal",
                    .pciAddress = {},
                    .pciClass = 0,
                    .disks = {},
                    .battery = false,
                },
        });
    }
    info.cpus = links.cpus;
}

/// As above, listing the chips itself.
inline void readSensorFacts(const std::filesystem::path& root, SensorsInfo& info, const SensorLinkFacts& links)
{
    readSensorFacts(root, info, links, hwmonChipDirs(root));
}

/// The facts under @p root into @p info, with the link facts read now: for a one-off read.
inline void readSensorFacts(const std::filesystem::path& root, SensorsInfo& info)
{
    readSensorFacts(root, info, readSensorLinkFacts(root));
}

} // namespace Platform::LinuxSensors
