#pragma once

// The Windows Sensors facts (#1522), unprivileged: the ACPI thermal zones' temperatures from the PDH
// counter "\Thermal Zone Information(*)\Temperature" (kelvin), as one "Thermal zones" device. With the
// disks' and batteries' own temperatures (WindowsDeviceSensors.h, #4893), that is all Windows itself
// exposes: fans, voltages and most motherboard temperatures need the board vendor's driver, and the
// section says so. Read once per refresh; min/max and charts need a sampled model.
// The PDH calls go through an injectable table; WindowsThermalZones.cpp supplies the real one, tests
// substitute fakes. The reader keeps its query open from sample to sample (#5182). The rest is standard
// library only, so its tests run on every platform.

#include "Domain/SamplingConfig.h"
#include "Platform/ISystemInfoProbe.h"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

namespace Platform::WindowsThermalZones
{

/// The counter path, in English (PdhAddEnglishCounterW), so a localized Windows finds it too.
inline constexpr std::wstring_view COUNTER_PATH = L"\\Thermal Zone Information(*)\\Temperature";
inline constexpr std::string_view DEVICE_NAME = "Thermal zones";
inline constexpr double KELVIN_AT_ZERO_CELSIUS = 273.15;

// The PDH statuses that mean "no thermal zones" rather than "the counters couldn't be read".
inline constexpr std::uint32_t PDH_CSTATUS_NO_OBJECT_CODE = 0xC0000BB8U;
inline constexpr std::uint32_t PDH_CSTATUS_NO_COUNTER_CODE = 0xC0000BB9U;
inline constexpr std::uint32_t PDH_CSTATUS_NO_INSTANCE_CODE = 0x800007D1U;
inline constexpr std::uint32_t PDH_NO_DATA_CODE = 0x800007D5U;

/// One counter instance's value.
struct ZoneSample
{
    std::string instance; ///< The counter instance, "\_TZ.TZ00"
    double kelvin = 0.0;
};

/// The calls readSensors() makes.
struct Functions
{
    /// Every thermal zone's temperature, from one collection of COUNTER_PATH; the PDH status (0 on success).
    std::uint32_t (*readZones)(std::vector<ZoneSample>& zones) = nullptr;
};

/// One open thermal zone query (#5182): the PDH query and, once added, its counter. Destroying it closes the query.
class ZoneQuery
{
  public:
    ZoneQuery() = default;
    ZoneQuery(const ZoneQuery&) = delete;
    ZoneQuery& operator=(const ZoneQuery&) = delete;
    ZoneQuery(ZoneQuery&&) = delete;
    ZoneQuery& operator=(ZoneQuery&&) = delete;
    virtual ~ZoneQuery() = default;

    /// Adds COUNTER_PATH to the query; the PDH status (0 on success).
    [[nodiscard]] virtual std::uint32_t addCounter() = 0;
    /// Takes one collection of the counter added; the PDH status.
    [[nodiscard]] virtual std::uint32_t collect() = 0;
    /// Appends every instance's value from the last collection; the PDH status. @p instances is how many instances PDH
    /// reported, including any left out of @p zones for want of a valid value: 0 means PDH reported none.
    [[nodiscard]] virtual std::uint32_t readZones(std::vector<ZoneSample>& zones, std::size_t& instances) = 0;
    /// Takes the counter off the query again, so addCounter() can add it afresh.
    virtual void removeCounter() = 0;
};

/// What a ZoneReader calls: opens a query (null with the PDH status in @p status when it can't), and the clock.
struct QueryFunctions
{
    std::function<std::unique_ptr<ZoneQuery>(std::uint32_t& status)> open;
    std::function<std::chrono::steady_clock::time_point()> now = []
    {
        return std::chrono::steady_clock::now();
    };
    /// Called once after each read that went to PDH, whatever came of it (not after the cached no-zones answer); the
    /// real one keeps COM for the perf providers PDH may have loaded (#1898).
    std::function<void()> afterPdh = [] {};
};

/// The real table, over PDH (WindowsThermalZones.cpp; Windows only).
[[nodiscard]] QueryFunctions systemQueryFunctions();

/// The real table, over PDH (WindowsThermalZones.cpp; Windows only).
[[nodiscard]] Functions systemFunctions();

/// A PDH status that means there are no thermal zones to read.
[[nodiscard]] constexpr bool meansNoZones(std::uint32_t status) noexcept
{
    return status == PDH_CSTATUS_NO_OBJECT_CODE || status == PDH_CSTATUS_NO_COUNTER_CODE || status == PDH_CSTATUS_NO_INSTANCE_CODE ||
           status == PDH_NO_DATA_CODE;
}

/// Reads the thermal zones from a query held open between samples (#5182): the query is opened and the counter
/// added once, and each sample is one collect. The counter is added again only after a failure. A machine that has
/// never shown a zone, and whose PDH reports none (a no-object, no-instance or no-data status, or a success with no
/// instances), is looked at again every SENSOR_LINKS_RESCAN_INTERVAL_SECONDS (Domain/SamplingConfig.h, the device
/// rescan interval), not every sample. Once a zone has been seen, nothing is cached: every failure, and a read that
/// finds no zones again (hardware or a driver gone), only removes the counter and is tried again on the next sample,
/// so a machine with zones is read at the Settings interval. Unsynchronized: each sampler owns its probe, and so its reader.
class ZoneReader
{
  public:
    explicit ZoneReader(QueryFunctions functions) : m_Fns(std::move(functions))
    {}

    /// Appends every zone's value to @p zones; the PDH status (0 on success, a meansNoZones status when there are none).
    [[nodiscard]] std::uint32_t read(std::vector<ZoneSample>& zones)
    {
        const auto now = m_Fns.now();
        if (m_NoZones.has_value() && now - m_NoZones->at < std::chrono::seconds(Domain::Sampling::SENSOR_LINKS_RESCAN_INTERVAL_SECONDS))
        {
            return m_NoZones->status;
        }
        std::size_t instances = 0;
        const std::uint32_t status = collectOnce(zones, instances);
        m_Fns.afterPdh();
        if (status == 0 && instances > 0)
        {
            m_SeenZones = true;
            m_NoZones.reset();
        }
        else if (!m_SeenZones && (status == 0 || meansNoZones(status)))
        {
            m_NoZones = NoZones{.at = now, .status = status}; // PDH said there are none: look again later
        }
        else if (status != 0 && m_CounterAdded)
        {
            m_Query->removeCounter(); // the next sample adds it again
            m_CounterAdded = false;
        }
        return status;
    }

  private:
    struct NoZones
    {
        std::chrono::steady_clock::time_point at;
        std::uint32_t status = 0;
    };

    [[nodiscard]] std::uint32_t collectOnce(std::vector<ZoneSample>& zones, std::size_t& instances)
    {
        if (!m_Query)
        {
            std::uint32_t openStatus = 0;
            m_Query = m_Fns.open(openStatus);
            if (!m_Query)
            {
                return openStatus != 0 ? openStatus : 1U;
            }
        }
        if (!m_CounterAdded)
        {
            if (const std::uint32_t status = m_Query->addCounter(); status != 0)
            {
                return status;
            }
            m_CounterAdded = true;
        }
        if (const std::uint32_t status = m_Query->collect(); status != 0)
        {
            return status;
        }
        return m_Query->readZones(zones, instances);
    }

    QueryFunctions m_Fns;
    std::unique_ptr<ZoneQuery> m_Query;
    bool m_CounterAdded = false;
    bool m_SeenZones = false; ///< PDH has reported an instance: from then on, no result is cached
    std::optional<NoZones> m_NoZones;
};

/// A zone's label: the ACPI name without the "\_TZ." scope ("\_TZ.TZ00" to "TZ00").
[[nodiscard]] inline std::string zoneLabel(std::string_view instance)
{
    if (instance.starts_with('\\'))
    {
        instance.remove_prefix(1);
    }
    if (instance.starts_with("_TZ."))
    {
        instance.remove_prefix(std::string_view("_TZ.").size());
    }
    return instance.empty() ? std::string("Thermal zone") : std::string(instance);
}

/// Adds the thermal zones in @p zones, read with PDH status @p status, to @p info as one device sorted by label. A
/// zone reading 0 K isn't populated by the firmware and is left out.
inline void addZones(SensorsInfo& info, const std::vector<ZoneSample>& zones, std::uint32_t status)
{
    info.available = true;
    info.family = OsFamily::Windows;
    if (status != 0 && !meansNoZones(status))
    {
        return; // listed stays false: the counters couldn't be read
    }
    info.listed = true;
    SensorDevice device{.name = std::string(DEVICE_NAME), .id = "thermal", .readings = {}, .links = {}};
    for (const ZoneSample& zone : zones)
    {
        if (zone.kelvin <= 0.0)
        {
            continue;
        }
        device.readings.push_back({
            .kind = SensorKind::Temperature,
            .label = zoneLabel(zone.instance),
            .id = zone.instance, // unique, where labels might not be (#2340)
            .value = zone.kelvin - KELVIN_AT_ZERO_CELSIUS,
            .high = {},
            .critical = {},
        });
    }
    if (device.readings.empty())
    {
        return;
    }
    // By label, then identity, so zones that share a label keep one order from read to read.
    std::ranges::sort(device.readings,
                      [](const SensorReading& left, const SensorReading& right)
                      { return std::tie(left.label, left.id) < std::tie(right.label, right.id); });
    info.devices.push_back(std::move(device));
}

/// The thermal zones through @p fns, as one device (see addZones()).
inline void readSensors(SensorsInfo& info, const Functions& fns)
{
    std::vector<ZoneSample> zones;
    const std::uint32_t status = fns.readZones(zones);
    addZones(info, zones, status);
}

/// The thermal zones @p reader reads, as one device (see addZones()).
inline void readSensors(SensorsInfo& info, ZoneReader& reader)
{
    std::vector<ZoneSample> zones;
    const std::uint32_t status = reader.read(zones);
    addZones(info, zones, status);
}

} // namespace Platform::WindowsThermalZones
