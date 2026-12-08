#pragma once

#include "Platform/ISystemInfoProbe.h"
#include "Platform/Linux/LinuxSensors.h"

#include <chrono>
#include <filesystem>
#include <optional>
#include <utility>

namespace Platform
{

/// Linux System Information facts (#1399), unprivileged: the distro, init, boot time, time zone and
/// container/VM hints from files under the root (LinuxOsInfo.h), plus uname, the host name, the user
/// and the session's XDG and locale environment (#1512); firmware, board and chassis from
/// /sys/class/dmi/id (LinuxFirmwareInfo.h, #1513); memory modules from the root-only SMBIOS table and
/// the usable total from /proc/meminfo (#1515); commit, swap, zram, zswap and huge pages from /proc and
/// /sys (LinuxCommitPaging.h, #1516); disks from /sys/block and volumes from /proc/self/mountinfo and
/// statvfs (LinuxStorage.h, #1517); Secure Boot, the TPM, security modules, lockdown, CPU
/// vulnerabilities and dm-crypt volumes (#2585) from /sys (LinuxPlatformSecurity.h, #1514); hwmon and
/// thermal-zone sensors (LinuxSensors.h, #1522); GPUs and monitors from /sys/class/drm and the display server from the
/// session environment (LinuxGraphics.h, #1519); adapters, gateways and DNS from /sys, /proc and
/// resolv.conf, addresses from getifaddrs() (LinuxNetworkAdapters.h, #1518); boot phases from systemd
/// over D-Bus when built with libsystemd (SystemdBus.h, LinuxBootTimes.h, #1525); PCI and USB devices
/// from /sys/bus and audio from /proc/asound (LinuxDevices.h, #1520); loaded kernel modules from /proc/modules
/// (LinuxKernelModules.h, #1521); core dumps from /var/lib/systemd/coredump (LinuxCoredumps.h, #1524).
class LinuxSystemInfoProbe final : public ISystemInfoProbe
{
  public:
    /// @param root Where /etc, /proc, /run and /sys are read from; tests point it at a fixture tree.
    /// Volumes are sized by statvfs() on their mount points as the running system sees them.
    explicit LinuxSystemInfoProbe(std::filesystem::path root = "/") : m_Root(std::move(root))
    {}

    [[nodiscard]] SystemInfoCapabilities capabilities() const override;
    [[nodiscard]] OsInfo readOs() override;
    [[nodiscard]] FirmwareInfo readFirmware() override;
    [[nodiscard]] MemoryModulesInfo readMemoryModules() override;
    [[nodiscard]] CommitPagingInfo readCommitPaging() override;
    [[nodiscard]] StorageInfo readStorage() override;
    [[nodiscard]] GraphicsInfo readGraphics() override;
    [[nodiscard]] PlatformSecurityInfo readPlatformSecurity() override;
    [[nodiscard]] SensorsInfo readSensors() override;
    [[nodiscard]] DevicesInfo readDevices() override;
    [[nodiscard]] DriversInfo readDrivers() override;
    [[nodiscard]] CrashesInfo readCrashes() override;
    /// Linux gates no Wi-Fi detail behind location access: @p includeWifiDetails is ignored (#1782).
    [[nodiscard]] NetworkAdaptersInfo readNetworkAdapters(bool includeWifiDetails) override;
    [[nodiscard]] PublicIpInfo readPublicIp() override;
    [[nodiscard]] BootPerformanceInfo readBootPerformance() override;

  private:
    std::filesystem::path m_Root;
    /// What ties each sensor to its component (#4876), re-read every SENSOR_LINKS_RESCAN_INTERVAL_SECONDS or when a
    /// hwmon chip appears. Unsynchronized: each sampler owns its own probe and calls readSensors() from one thread.
    std::optional<LinuxSensors::SensorLinkFacts> m_SensorLinks;
    std::chrono::steady_clock::time_point m_SensorLinksReadAt;
};

} // namespace Platform
