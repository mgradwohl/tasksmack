#pragma once

// Each sensor's home (#4876): the component tab that shows it, worked out from what the OS links the sensor's
// device to (Platform::SensorDevice's driver, PCI function, disks and battery, and the processors' topology).
// A per-core temperature is drawn on its core's card on CPU Cores, the CPU package's on the Overview's CPU chart,
// a disk's on its card on Network and I/O, a GPU's own hwmon on its GPU, and a battery's beside the Battery chart.
// The System tab lists only the sensors with no home (a motherboard's, a fan's, an ACPI zone's).

#include "Domain/SensorTracker.h"
#include "Platform/GPUTypes.h"
#include "Platform/ISystemInfoProbe.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace Domain
{

/// One sensor on a component tab: its device's name on the page, its reading, and what the sampler has kept of it.
struct HomedSensor
{
    std::string key;        ///< sensorKey(): what its range and history are kept by
    std::string deviceName; ///< SensorDevice::name ("coretemp", "nvme #2")
    Platform::SensorReading reading;
    SensorHistory history;            ///< Empty before the sampler has kept any
    std::optional<SensorRange> range; ///< Since the first read
};

/// Every sensor with a home, by home (#4876).
// MSVC's std::map move constructor allocates its sentinel, so the implicit move can throw there; a bad_alloc from it
// ends that sensor sample like any other allocation failure (BackgroundSampler catches it).
// NOLINTNEXTLINE(bugprone-exception-escape)
struct SensorHomes
{
    /// Each logical processor's core temperature ("coretemp: Core 4"), by processor number (Linux cpuN): the
    /// processors of one core share it.
    std::map<std::size_t, HomedSensor> coreTemperatures;
    /// The CPU's sensors that aren't one core's: the CPU's own (coretemp's "Package id 0", k10temp's "Tctl" and
    /// "Tccd1"), then the kernel's CPU thermal zones (x86_pkg_temp, TCPU), then a board chip's readings that name
    /// the CPU (dell_ddv's "CPU" and "CPU Fan", a Super I/O's "CPUTIN"). cpuTemperature() picks the one the
    /// Overview charts.
    std::vector<HomedSensor> cpu;
    /// A GPU's own hwmon readings (amdgpu's "edge" and "junction", its "vddgfx", "PPT"), by the GPU's PCI address.
    std::map<std::string, std::vector<HomedSensor>, std::less<>> gpus;
    /// A disk's temperatures (an NVMe drive's "Composite", "Sensor 1"), by the name SensorDeviceLinks::disks gives it
    /// (Linux "nvme0n1", Windows "Disk 0"): sensorDiskName() is that name for a storage snapshot's disk.
    std::map<std::string, std::vector<HomedSensor>, std::less<>> disks;
    /// A battery's own temperature, voltage and current.
    std::vector<HomedSensor> battery;
    /// Every placed sensor's key: the System tab lists only the others.
    std::set<std::string, std::less<>> placed;
};

/// Places @p sensors' readings in their homes, with what @p ranges and @p histories (by sensorKey()) hold of each.
[[nodiscard]] SensorHomes placeSensors(const Platform::SensorsInfo& sensors,
                                       const std::map<std::string, SensorRange>& ranges,
                                       const std::map<std::string, SensorHistory>& histories);

/// The CPU temperature the Overview charts (#4876): the first package temperature in @p homes.cpu, in the order
/// placeSensors() keeps them (the CPU's own driver first, then the kernel's CPU thermal zones); nullptr without one.
/// When that is k10temp's Tctl and the same chip has a Tdie, it's Tdie: Tctl carries an offset there (#5230).
[[nodiscard]] const HomedSensor* cpuTemperature(const SensorHomes& homes) noexcept;

/// The first temperature in @p sensors (a disk's "Composite"), or nullptr.
[[nodiscard]] const HomedSensor* firstTemperature(std::span<const HomedSensor> sensors) noexcept;

/// The name a disk's sensors are kept by in SensorHomes::disks, from the storage snapshot's name for that disk (#4893):
/// Windows' "0 C:" (the disk's number and its drive letters, which can change) is "Disk 0"; any other name is itself.
[[nodiscard]] std::string sensorDiskName(std::string_view storageName);

/// Whether @p pciAddress ("0000:03:00.0") is the PCI function of @p gpu: its id on Linux's DRM probe, or its
/// PCI location where the probe read one (NVML).
[[nodiscard]] bool isGpuAt(const Platform::GPUInfo& gpu, std::string_view pciAddress);

/// "0000:03:00.0" as a PCI location; nullopt when it isn't one.
[[nodiscard]] std::optional<Platform::PciLocation> parsePciAddress(std::string_view pciAddress);

} // namespace Domain
