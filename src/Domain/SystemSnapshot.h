#pragma once

#include "Platform/CpuAffinity.h"
#include "Platform/CpuDetails.h"
#include "Platform/SystemTypes.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace Domain
{

/// Whether an interface's rate is a reading -- 0 included -- and, when it is not, why (#1375). An
/// unmeasured rate is held at 0 in InterfaceSnapshot, so this is what tells the two apart.
enum class InterfaceRateStatus : std::uint8_t
{
    Measured,      ///< A reading over the last interval, 0 included.
    NotYetSampled, ///< No earlier sample of this interface far enough back to take a rate from.
    CounterReset,  ///< The byte counter went backwards (driver reset, wrap or re-registration).
    AboveCeiling,  ///< Above [metrics] max_sane_rate_bps: a counter glitch, not traffic (#1291).
};

/// CPU usage percentages (computed from counter deltas).
struct CpuUsage
{
    double totalPercent = 0.0;  // Overall CPU busy % (iowait counts as idle, not busy; #1157)
    double userPercent = 0.0;   // User mode %
    double systemPercent = 0.0; // Kernel mode %
    double idlePercent = 0.0;   // Idle %
    double iowaitPercent = 0.0; // Waiting for I/O %
    double stealPercent = 0.0;  // Stolen by hypervisor %
};

/// Battery/power state snapshot for UI.
struct PowerStatus
{
    bool hasBattery = false;
    bool isOnAc = false;
    bool isCharging = false;
    bool isDischarging = false;
    bool isFull = false;
    bool isNotCharging = false; // Plugged in but held below full (#1158)

    // Charge percentage, 0-100; none when the battery didn't report it
    std::optional<int> chargePercent;

    // The battery's live rate, charge and voltage, from one reading (#4054). The reports* flags are the probe's
    // capabilities, as for the capacities below.
    std::optional<double> powerWatts;  ///< Negative while charging, positive while discharging; none when this reading gave none
    bool rateDirectionKnown = false;   ///< Whether powerWatts' sign is the battery's; otherwise only its size is (PowerCounters)
    std::optional<double> remainingWh; ///< None when this reading gave none; 0 is a flat battery
    std::optional<double> voltageV;    ///< The first battery's that reports one; none when not reported
    std::string voltageBattery;        ///< The battery voltageV is from ("BAT0"); empty when the platform doesn't name it
    bool reportsRate = false;          ///< Platform::PowerCapabilities::hasPowerRate
    bool reportsRemaining = false;     ///< Platform::PowerCapabilities::hasChargeCapacity
    bool reportsVoltage = false;       ///< Platform::PowerCapabilities::hasVoltage

    // Battery health, 0-100; none when it can't be worked out
    std::optional<int> healthPercent;

    // Time remaining in seconds, never 0: none when there's no estimate
    std::optional<std::uint64_t> timeToEmptySec;
    std::optional<std::uint64_t> timeToFullSec;

    // Battery details
    std::string technology;
    std::string model;
    std::string manufacturer;

    // Battery capacity and wear (#1523). Each value is 0 when the battery did not report it; the
    // reports* flags are the probe's capabilities, so "this system never reports it" and "the
    // battery gave no value" read differently.
    double designCapacityWh = 0.0;
    double fullChargeCapacityWh = 0.0;
    std::uint64_t cycleCount = 0;
    bool reportsCapacity = false;   ///< Platform::PowerCapabilities::hasDesignCapacity
    bool reportsCycleCount = false; ///< Platform::PowerCapabilities::hasCycleCount
    bool reportsTechnology = false; ///< Platform::PowerCapabilities::hasTechnology
};

/// One NUMA node, as the CPU Cores tab lists it (#3088): its processors and their use, and its memory.
struct NumaNodeSnapshot
{
    int id = 0;                      ///< The OS's node number
    Platform::CpuAffinity cpus;      ///< Its logical processors, numbered as cpuPerCore; empty: CPU-less
    std::size_t cpuCount = 0;        ///< cpus.count()
    double cpuPercent = 0.0;         ///< Its processors' average busy %; NaN while none has a reading
    std::uint64_t memTotalBytes = 0; ///< 0: memoryless, or unknown (SystemSnapshot::numaNodeTotalsKnown false)
    std::uint64_t memFreeBytes = 0;  ///< Free (Linux) or available (Windows, standby pages included)
    std::uint64_t memUsedBytes = 0;  ///< Total less free; 0 without a total
};

/// Immutable, UI-ready system metrics snapshot.
/// Computed from raw counter deltas by SystemModel.
struct SystemSnapshot
{
    // CPU usage
    CpuUsage cpuTotal;
    // Per-core usage, indexed by core id (Platform::CpuCounters::coreId, the Linux cpuN), not by
    // the probe's list position. A core id with no reading this sample -- offline now, or just
    // come online with no previous sample to diff against -- holds NaN in every field, a gap
    // rather than a fake 0% or another core's load (#1229).
    std::vector<CpuUsage> cpuPerCore;
    // Every core id the probe has reported this session, ascending. cpuPerCore is sized by the
    // highest id, so it also has slots for ids never reported -- a Windows group's reserved hot-add
    // capacity, a Linux cpuN never online -- and the CPU Cores grid shows only these (#1262). An id
    // stays listed after its CPU goes offline, so that CPU keeps its chart and shows a gap (#1229).
    std::vector<std::size_t> seenCoreIds;

    // Memory (bytes)
    std::uint64_t memoryTotalBytes = 0;
    std::uint64_t memoryUsedBytes = 0;
    std::uint64_t memoryAvailableBytes = 0;
    std::uint64_t memoryCachedBytes = 0;
    std::uint64_t memoryBuffersBytes = 0;

    // Swap (bytes)
    std::uint64_t swapTotalBytes = 0;
    std::uint64_t swapUsedBytes = 0;

    // Commit charge (bytes, #1627). hasCommitCharge: the probe supports it and read it this sample;
    // otherwise the fields are 0 and the Memory chart's value strip leaves Commit out. commitPeakBytes
    // is 0 where the platform keeps no peak (Linux).
    bool hasCommitCharge = false;
    std::uint64_t commitChargeBytes = 0;
    std::uint64_t commitLimitBytes = 0;
    std::uint64_t commitPeakBytes = 0;

    // Compressed swap (#3087, Linux): the zram devices, summed, and the zswap pool, as the counters read
    // them. compressionRatio is their stored data's original size over its compressed size, both kinds
    // together; 0 when nothing compressed is stored.
    bool hasZram = false;
    std::uint64_t zramOriginalBytes = 0;
    std::uint64_t zramCompressedBytes = 0;
    std::uint64_t zramMemoryUsedBytes = 0;
    bool hasZswap = false;
    // Compressed memory (#3363, Windows): the Memory Compression process's working set, as the counters
    // read it; hasMemoryCompression is false when compression is off. It has no ratio (compressionRatio
    // stays 0), since Windows documents no figure for the data the store holds. The flag sits beside
    // hasZswap so it takes no padding of its own.
    bool hasMemoryCompression = false;
    std::uint64_t zswapOriginalBytes = 0;
    std::uint64_t zswapCompressedBytes = 0;
    double compressionRatio = 0.0;
    std::uint64_t memoryCompressionBytes = 0;

    // Computed percentages
    double memoryUsedPercent = 0.0;
    double memoryCachedPercent = 0.0;
    double swapUsedPercent = 0.0;

    // System info
    std::uint64_t uptimeSeconds = 0;
    int coreCount = 0;
    std::string hostname;
    std::string cpuModel;
    // Sockets, cores, base clock, caches and (Windows) virtualization status, for the CPU Details
    // block (#809). coreCount above counts logical processors; the physical cores are here.
    Platform::CpuDetails cpuDetails;

    // Load average (1, 5, 15 minute) - Linux only
    double loadAvg1 = 0.0;
    double loadAvg5 = 0.0;
    double loadAvg15 = 0.0;
    // Pressure stall information (Linux PSI, #3062): what the probe read this sample, when it reads it.
    Platform::ResourcePressure cpuPressure;
    Platform::ResourcePressure memoryPressure;
    Platform::ResourcePressure ioPressure;

    // NUMA nodes (#3088), sorted by id, where the probe reads them (SystemCapabilities::hasNumaNodes);
    // empty otherwise. A machine without NUMA hardware has one, which the UI doesn't show.
    // numaNodeTotalsKnown: each node's total memory was read (Linux), so used memory is known; without it
    // (Windows) memFreeBytes is the node's available memory and there is no total or used figure.
    std::vector<NumaNodeSnapshot> numaNodes;
    bool numaNodeTotalsKnown = false;

    // CPU frequency in MHz
    std::uint64_t cpuFreqMHz = 0;

    // Network rates (bytes per second, computed from counter deltas)
    double netRxBytesPerSec = 0.0;
    double netTxBytesPerSec = 0.0;

    /// Per-interface network rates (computed from counter deltas).
    struct InterfaceSnapshot
    {
        std::string name;            // System name: "eth0", "Ethernet"
        std::string displayName;     // Friendly name for UI
        double rxBytesPerSec = 0.0;  // Receive rate
        double txBytesPerSec = 0.0;  // Transmit rate
        bool isUp = false;           // Interface operational status
        uint64_t linkSpeedMbps = 0;  // Link speed (0 if unknown)
        bool isVirtual = false;      // Software interface left out of the Total (see Platform InterfaceCounters)
        bool isVirtualKnown = false; // The platform classified it, so isVirtual is authoritative (#1260)
        Platform::NetInterfaceKind kind = Platform::NetInterfaceKind::Unknown; // The link's kind (#2568)
        // Whether rxBytesPerSec / txBytesPerSec are readings or held at 0 for a reason (#1375)
        InterfaceRateStatus rxRateStatus = InterfaceRateStatus::Measured;
        InterfaceRateStatus txRateStatus = InterfaceRateStatus::Measured;
    };
    std::vector<InterfaceSnapshot> networkInterfaces;

    // Power/battery status
    PowerStatus power;
};

/// How many times smaller @p compressedBytes is than the @p originalBytes it stores (#3087); 0 when either
/// is 0, so nothing stored has no ratio.
[[nodiscard]] constexpr double compressionRatio(std::uint64_t originalBytes, std::uint64_t compressedBytes) noexcept
{
    if (originalBytes == 0 || compressedBytes == 0)
    {
        return 0.0;
    }
    return static_cast<double>(originalBytes) / static_cast<double>(compressedBytes);
}

/// @p snap's compressed swap ratio, zram and zswap together.
[[nodiscard]] constexpr double compressionRatio(const SystemSnapshot& snap) noexcept
{
    const std::uint64_t original = (snap.hasZram ? snap.zramOriginalBytes : 0) + (snap.hasZswap ? snap.zswapOriginalBytes : 0);
    const std::uint64_t compressed = (snap.hasZram ? snap.zramCompressedBytes : 0) + (snap.hasZswap ? snap.zswapCompressedBytes : 0);
    return compressionRatio(original, compressed);
}

} // namespace Domain
