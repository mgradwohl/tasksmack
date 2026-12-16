// Keep this translation unit parseable on non-Linux platforms (e.g. Windows clangd)
// by compiling the implementation only when targeting Linux and required headers exist.
#if defined(__linux__) && __has_include(<unistd.h>)

#include "LinuxSystemProbe.h"

#include "Domain/SamplingConfig.h"
#include "LinuxCpuDetails.h"
#include "Platform/CpuAffinity.h"
#include "Platform/CpuDetails.h"
#include "Platform/Linux/LinuxCommitPaging.h"
#include "Platform/Linux/LinuxNuma.h"
#include "Platform/Linux/PressureParser.h"
#include "Platform/SystemTypes.h"
#include "ProcParsing.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <mutex>
#include <optional>
#include <ranges>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include <unistd.h>

namespace Platform
{

namespace
{

template<std::integral T> [[nodiscard]] constexpr auto checkedPositiveToSizeT(T value, std::size_t fallback) noexcept -> std::size_t
{
    if constexpr (std::is_signed_v<T>)
    {
        if (value <= 0)
        {
            return fallback;
        }
    }
    else
    {
        if (value == 0)
        {
            return fallback;
        }
    }

    return static_cast<std::size_t>(value);
}

using ProcParsing::parseDouble;
using ProcParsing::parseNum;
using ProcParsing::readProcFile;
using ProcParsing::readProcFileFull;

} // namespace

LinuxSystemProbe::LinuxSystemProbe() : LinuxSystemProbe(std::filesystem::path("/proc"))
{}

LinuxSystemProbe::LinuxSystemProbe(std::filesystem::path procRoot)
    : LinuxSystemProbe(std::move(procRoot), std::filesystem::path("/sys/class/net"))
{}

LinuxSystemProbe::LinuxSystemProbe(std::filesystem::path procRoot, std::filesystem::path sysClassNetRoot)
    : LinuxSystemProbe(std::move(procRoot), std::move(sysClassNetRoot), std::filesystem::path("/sys/devices/system/cpu"))
{}

LinuxSystemProbe::LinuxSystemProbe(std::filesystem::path procRoot,
                                   std::filesystem::path sysClassNetRoot,
                                   std::filesystem::path cpuSysfsRoot)
    : LinuxSystemProbe(std::move(procRoot), std::move(sysClassNetRoot), std::move(cpuSysfsRoot), std::filesystem::path("/"))
{}

LinuxSystemProbe::LinuxSystemProbe(std::filesystem::path procRoot,
                                   std::filesystem::path sysClassNetRoot,
                                   std::filesystem::path cpuSysfsRoot,
                                   const std::filesystem::path& rootDir)
    : m_ProcRoot(std::move(procRoot)),
      m_SysClassNetRoot(std::move(sysClassNetRoot)),
      m_CpuSysfsRoot(std::move(cpuSysfsRoot)),
      m_SysBlockRoot(rootDir / "sys" / "block"),
      m_NumaNodeRoot(rootDir / "sys" / "devices" / "system" / "node"),
      m_TicksPerSecond(sysconf(_SC_CLK_TCK)),
      m_NumCores(checkedPositiveToSizeT(sysconf(_SC_NPROCESSORS_ONLN), 1U))
{
    if (m_TicksPerSecond <= 0)
    {
        m_TicksPerSecond = 100; // Common default
        spdlog::warn("Failed to get CLK_TCK, using default: {}", m_TicksPerSecond);
    }

    // Pressure stall information is a kernel option (CONFIG_PSI), and can be turned off at boot (psi=0),
    // when the files are missing or refuse reads (#3062). Decided once: it can't change while running.
    m_HasPressure = readResourcePressure(m_ProcRoot, "cpu").read();

    // NUMA nodes (#3088): the node root is there whenever the kernel has CONFIG_NUMA, with one node on a
    // machine without NUMA hardware. Decided once, like PSI; the nodes in it are listed as they change.
    std::error_code numaError;
    m_HasNuma = std::filesystem::is_directory(m_NumaNodeRoot, numaError);

    // Read hostname (cached)
    std::array<char, 256> hostBuffer{};
    if (gethostname(hostBuffer.data(), hostBuffer.size()) == 0)
    {
        m_Hostname = hostBuffer.data();
    }
    else
    {
        m_Hostname = "unknown";
    }

    // Read CPU model from /proc/cpuinfo (cached): "model name", or on arm64, which has none, the
    // implementer and part codes (#2214).
    if (const auto cpuInfo = LinuxCpuDetails::Detail::readFile(m_ProcRoot / "cpuinfo"); cpuInfo.has_value())
    {
        m_CpuModel = LinuxCpuDetails::cpuModelFromCpuInfo(*cpuInfo);
    }
    if (m_CpuModel.empty())
    {
        m_CpuModel = "Unknown CPU";
    }

    // Virtualization status (#2592): fixed for the life of the system, so read once here and
    // stamped onto every read of the details below.
    m_CpuVirtualization = LinuxCpuDetails::readVirtualization(m_ProcRoot, rootDir);

    // The details describe the CPUs /proc/cpuinfo lists now, so a CPU that goes online or offline
    // before the first read() is a change from this set, not the baseline (#809).
    m_CpuDetails.details = LinuxCpuDetails::read(m_ProcRoot, m_CpuSysfsRoot, &m_CpuDetails.ids);
    LinuxCpuDetails::applyVirtualization(m_CpuVirtualization, m_CpuDetails.details);
    m_LastCoreCount = m_NumCores;

    spdlog::debug("LinuxSystemProbe: {} cores, {} ticks/sec, host={}, cpu={}", m_NumCores, m_TicksPerSecond, m_Hostname, m_CpuModel);
}

SystemCounters LinuxSystemProbe::read()
{
    SystemCounters counters;
    // Pre-reserve the per-core CPU vector to avoid reallocation on every refresh.
    // Core count is fixed at construction; reserving here eliminates ~log2(numCores)
    // vector growth reallocations per read() call.
    counters.cpuPerCore.reserve(m_NumCores);
    readCpuCounters(counters, m_ProcRoot);
    readCpuDetails(counters);
    readMemoryCounters(counters, m_ProcRoot);
    readZram(counters);
    if (m_HasNuma)
    {
        readNuma(counters);
    }
    readUptime(counters, m_ProcRoot);
    readLoadAvg(counters, m_ProcRoot);
    if (m_HasPressure)
    {
        readPressure(counters, m_ProcRoot);
    }
    readCpuFreq(counters, m_CpuSysfsRoot);
    readNetworkCounters(counters);
    readStaticInfo(counters);
    return counters;
}

SystemCapabilities LinuxSystemProbe::capabilities() const
{
    return SystemCapabilities{
        .hasPerCoreCpu = true,
        .hasMemoryAvailable = true, // Modern kernels have MemAvailable
        .hasSwap = true,
        .hasCommitCharge = true, // Committed_AS / CommitLimit in /proc/meminfo (#1627)
        .hasUptime = true,
        .hasIoWait = true,
        .hasSteal = true,
        .hasLoadAvg = true,
        .hasPressure = m_HasPressure,
        .hasNumaNodes = m_HasNuma,
        .hasNumaNodeTotals = m_HasNuma, // each node's meminfo has its MemTotal
        .hasCpuFreq = true,
        .hasNetworkCounters = true,
        .hasVirtualizationInfo = true, // vmx/svm, /dev/kvm, hypervisor detection (#2592)
        .hasVirtualizationSecurityInfo = false,
    }; // VBS and memory integrity are Windows facts (#809)
}

long LinuxSystemProbe::ticksPerSecond() const
{
    return m_TicksPerSecond;
}

void LinuxSystemProbe::readCpuCounters(SystemCounters& counters, const std::filesystem::path& procRoot)
{
    // Format: /proc/stat
    // cpu  user nice system idle iowait irq softirq steal guest guest_nice
    // cpu0 user nice system idle iowait irq softirq steal guest guest_nice
    // cpu1 ...

    const auto statPath = procRoot / "stat";
    const std::string pathStr = statPath.string();

    // Read until EOF so per-core CPU lines are never truncated on high-core-count machines.
    const std::vector<char> buf = readProcFileFull(pathStr.c_str());
    const std::size_t len = buf.size();
    if (len == 0)
    {
        spdlog::warn("Failed to open {}", pathStr);
        return;
    }

    const char* p = buf.data();
    const char* const end = buf.data() + len;
    bool foundTotal = false;

    while ((end - p) >= 3 && p[0] == 'c' && p[1] == 'p' && p[2] == 'u')
    {
        // Find end of this line
        const char* lineEnd = p;
        while (lineEnd < end && *lineEnd != '\n')
        {
            ++lineEnd;
        }

        const char* q = p + 3; // advance past "cpu"
        // Aggregate line: "cpu " (or "cpu\t") — per-core line: "cpu0", "cpu1", …
        const bool isTotal = (q >= lineEnd || *q == ' ' || *q == '\t');

        CpuCounters cpu{};
        if (!isTotal)
        {
            // Keep the N of "cpuN" as the core's identity. The kernel lists online CPUs only, so
            // with cpu2 offline the lines run cpu0, cpu1, cpu3: position is not identity (#1229).
            const auto [idEnd, ec] = std::from_chars(q, lineEnd, cpu.coreId);
            if (ec != std::errc{} || (idEnd < lineEnd && *idEnd != ' ' && *idEnd != '\t'))
            {
                spdlog::debug("Skipping unparseable per-core line in {}", pathStr);
                p = (lineEnd < end) ? lineEnd + 1 : end;
                continue;
            }
        }

        // Skip past the label token to reach the first numeric field
        while (q < lineEnd && *q != ' ' && *q != '\t')
        {
            ++q;
        }

        // Older kernels may lack trailing guest/guestNice fields;
        // partial reads are fine — unparsed fields stay zero-initialised.
        parseNum(q, lineEnd, cpu.user);
        parseNum(q, lineEnd, cpu.nice);
        parseNum(q, lineEnd, cpu.system);
        parseNum(q, lineEnd, cpu.idle);
        parseNum(q, lineEnd, cpu.iowait);
        parseNum(q, lineEnd, cpu.irq);
        parseNum(q, lineEnd, cpu.softirq);
        parseNum(q, lineEnd, cpu.steal);
        parseNum(q, lineEnd, cpu.guest);
        parseNum(q, lineEnd, cpu.guestNice);

        if (isTotal)
        {
            counters.cpuTotal = cpu;
            foundTotal = true;
        }
        else
        {
            counters.cpuPerCore.push_back(cpu);
        }

        p = (lineEnd < end) ? lineEnd + 1 : end;
    }

    if (!foundTotal)
    {
        spdlog::warn("Failed to parse aggregate CPU line from {}", pathStr);
    }
}

void LinuxSystemProbe::readMemoryCounters(SystemCounters& counters, const std::filesystem::path& procRoot)
{
    // Format: /proc/meminfo — "Key:   value kB" per line
    // MemTotal:       16384000 kB
    // MemFree:         1234567 kB
    // MemAvailable:    8765432 kB
    // Buffers:          123456 kB
    // Cached:          4567890 kB
    // SwapTotal:       2097152 kB
    // SwapFree:        2097152 kB
    // CommitLimit:    10289152 kB
    // Committed_AS:    6543210 kB
    // Zswap:             81024 kB   (kernel 5.19+, #3087)
    // Zswapped:         262144 kB

    const auto meminfoPath = procRoot / "meminfo";
    const std::string pathStr = meminfoPath.string();

    constexpr std::size_t BUF_SIZE = 4096;
    std::array<char, BUF_SIZE> buf{};
    const std::size_t len = readProcFile(pathStr.c_str(), buf.data(), BUF_SIZE);
    if (len == 0)
    {
        spdlog::warn("Failed to open {}", pathStr);
        return;
    }

    const char* p = buf.data();
    const char* const end = buf.data() + len;
    constexpr uint64_t KB = 1024;
    bool hasCommitted = false;
    bool hasCommitLimit = false;
    bool hasZswapPool = false;
    bool hasZswapped = false;

    while (p < end)
    {
        const char* lineEnd = p;
        while (lineEnd < end && *lineEnd != '\n')
        {
            ++lineEnd;
        }

        // Find the ':' separating key from value
        const char* colon = p;
        while (colon < lineEnd && *colon != ':')
        {
            ++colon;
        }
        if (colon >= lineEnd)
        {
            p = (lineEnd < end) ? lineEnd + 1 : end;
            continue;
        }

        const std::string_view key(p, static_cast<std::size_t>(colon - p));
        const char* valPtr = colon + 1;
        uint64_t value = 0;
        if (!parseNum(valPtr, lineEnd, value))
        {
            p = (lineEnd < end) ? lineEnd + 1 : end;
            continue;
        }

        if (key == "MemTotal")
        {
            counters.memory.totalBytes = value * KB;
        }
        else if (key == "MemFree")
        {
            counters.memory.freeBytes = value * KB;
        }
        else if (key == "MemAvailable")
        {
            counters.memory.availableBytes = value * KB;
            counters.memory.hasAvailableBytes = true;
        }
        else if (key == "Buffers")
        {
            counters.memory.buffersBytes = value * KB;
        }
        else if (key == "Cached")
        {
            counters.memory.cachedBytes = value * KB;
        }
        else if (key == "SwapTotal")
        {
            counters.memory.swapTotalBytes = value * KB;
        }
        else if (key == "SwapFree")
        {
            counters.memory.swapFreeBytes = value * KB;
        }
        else if (key == "CommitLimit")
        {
            counters.memory.commitLimitBytes = value * KB;
            hasCommitLimit = true;
        }
        else if (key == "Committed_AS")
        {
            counters.memory.commitChargeBytes = value * KB;
            hasCommitted = true;
        }
        else if (key == "Zswap")
        {
            counters.memory.zswapCompressedBytes = value * KB;
            hasZswapPool = true;
        }
        else if (key == "Zswapped")
        {
            counters.memory.zswapOriginalBytes = value * KB;
            hasZswapped = true;
        }

        p = (lineEnd < end) ? lineEnd + 1 : end;
    }

    // Commit charge (#1627): both lines, or none of it. The kernel keeps no peak.
    counters.memory.hasCommitCharge = hasCommitted && hasCommitLimit;
    // zswap (#3087): both lines, and something in the pool; an idle or disabled zswap reads 0 and is left out.
    counters.memory.hasZswap = hasZswapPool && hasZswapped && counters.memory.zswapOriginalBytes > 0;
}

void LinuxSystemProbe::readUptime(SystemCounters& counters, const std::filesystem::path& procRoot)
{
    // Format: /proc/uptime — "uptime_seconds idle_seconds"
    // We only need the integer part of uptime_seconds.

    const std::string pathStr = (procRoot / "uptime").string();
    std::array<char, 64> buf{};
    const std::size_t len = readProcFile(pathStr.c_str(), buf.data(), buf.size());
    if (len == 0)
    {
        return;
    }

    const char* p = buf.data();
    uint64_t uptimeSec = 0;
    // from_chars on uint64_t stops at the decimal point — gives the integer part directly.
    if (parseNum(p, buf.data() + len, uptimeSec))
    {
        counters.uptimeSeconds = uptimeSec;
    }
}

void LinuxSystemProbe::readStaticInfo(SystemCounters& counters) const
{
    counters.hostname = m_Hostname;
    counters.cpuModel = m_CpuModel;
}

void LinuxSystemProbe::readCpuDetails(SystemCounters& counters)
{
    const auto sampledIds = counters.cpuPerCore | std::views::transform(&CpuCounters::coreId);
    const std::scoped_lock lock(m_CpuDetailsMutex);
    if (CpuTopology::cpuDetailsNeedRead(m_CpuDetails, sampledIds))
    {
        // Rare: only when the set of online CPUs changes, never every sample
        std::vector<std::size_t> describedIds;
        CpuDetails fresh = LinuxCpuDetails::read(m_ProcRoot, m_CpuSysfsRoot, &describedIds);
        LinuxCpuDetails::applyVirtualization(m_CpuVirtualization, fresh);
        (void) CpuTopology::commitIfConsistent(sampledIds, std::move(describedIds), std::move(fresh), m_CpuDetails);
    }
    if (!counters.cpuPerCore.empty())
    {
        m_LastCoreCount = counters.cpuPerCore.size();
    }
    counters.cpuCoreCount = m_LastCoreCount;
    counters.cpuDetails = m_CpuDetails.details;
}

void LinuxSystemProbe::readLoadAvg(SystemCounters& counters, const std::filesystem::path& procRoot)
{
    // Format: /proc/loadavg — "load1 load5 load15 running/total lastpid"

    const std::string pathStr = (procRoot / "loadavg").string();
    std::array<char, 64> buf{};
    const std::size_t len = readProcFile(pathStr.c_str(), buf.data(), buf.size());
    if (len == 0)
    {
        return;
    }

    const char* p = buf.data();
    const char* const end = buf.data() + len;
    parseDouble(p, end, counters.loadAvg1);
    parseDouble(p, end, counters.loadAvg5);
    parseDouble(p, end, counters.loadAvg15);
}

ResourcePressure LinuxSystemProbe::readResourcePressure(const std::filesystem::path& procRoot, const char* resource)
{
    // Two lines of about 60 bytes each.
    const std::string pathStr = (procRoot / "pressure" / resource).string();
    std::array<char, 256> buf{};
    const std::size_t len = readProcFile(pathStr.c_str(), buf.data(), buf.size());
    if (len == 0)
    {
        return {};
    }
    return PressureParser::parse(std::string_view(buf.data(), len));
}

void LinuxSystemProbe::readZram(SystemCounters& counters)
{
    // The lock only guards the cached list and its state, never the I/O. Until a first listing is published, every
    // caller lists the devices itself rather than take an unfinished (empty) list (#4996). Once one is, an expired
    // list is rescanned by one caller while the others keep using the old one. As readNuma().
    std::vector<std::filesystem::path> statPaths;
    bool rescan = false;
    bool ownsRescan = false; // this call set m_ZramRescanning, so it clears it
    const auto now = std::chrono::steady_clock::now();
    {
        const std::scoped_lock lock(m_ZramMutex);
        if (!m_ZramScanned)
        {
            rescan = true;
        }
        else if (now - m_ZramScannedAt >= std::chrono::seconds(Domain::Sampling::ZRAM_RESCAN_INTERVAL_SECONDS) && !m_ZramRescanning)
        {
            rescan = true;
            ownsRescan = true;
            m_ZramRescanning = true;
        }
        else
        {
            statPaths = m_ZramStatPaths;
        }
    }
    if (rescan)
    {
        // Everything that can throw (the listing, and the copy to publish, which allocates) happens in the try, so a
        // failure always clears the rescan flag; publishing below is only a swap.
        std::vector<std::filesystem::path> published;
        bool complete = false; // the listing reached its end, or there is no block root at all
        try
        {
            std::error_code ec;
            std::filesystem::directory_iterator blocks(m_SysBlockRoot, ec);
            // Incremented with an error code: a range-for would throw if the listing failed part-way.
            for (; !ec && blocks != std::filesystem::directory_iterator{}; blocks.increment(ec))
            {
                if (blocks->path().filename().string().starts_with("zram"))
                {
                    statPaths.push_back(blocks->path() / "mm_stat");
                }
            }
            complete = !ec || ec == std::errc::no_such_file_or_directory;
            if (complete)
            {
                published = statPaths;
            }
        }
        catch (...)
        {
            if (ownsRescan)
            {
                const std::scoped_lock lock(m_ZramMutex);
                m_ZramRescanning = false; // let a later call retry
            }
            throw;
        }
        if (!complete)
        {
            // /sys/block couldn't be opened or failed part-way: publish nothing, so the next read lists again rather
            // than keep a short (or empty) list for a whole rescan interval. This read uses the last complete list,
            // or before there is one, what it listed.
            const std::scoped_lock lock(m_ZramMutex);
            if (ownsRescan)
            {
                m_ZramRescanning = false;
            }
            if (m_ZramScanned)
            {
                statPaths = m_ZramStatPaths;
            }
        }
        else
        {
            // The list, its time and the ready flag are published together, without allocating. A listing that
            // started before the published one (overlapping first calls) doesn't replace it.
            const std::scoped_lock lock(m_ZramMutex);
            if (!m_ZramScanned || now >= m_ZramScannedAt)
            {
                m_ZramStatPaths.swap(published);
                m_ZramScannedAt = now;
                m_ZramScanned = true;
            }
            if (ownsRescan)
            {
                m_ZramRescanning = false;
            }
        }
    }
    for (const std::filesystem::path& path : statPaths)
    {
        constexpr std::size_t BUF_SIZE = 512;
        std::array<char, BUF_SIZE> buf{};
        const std::size_t len = readProcFile(path.c_str(), buf.data(), BUF_SIZE);
        if (len == 0)
        {
            continue; // removed since the listing, or not initialised (no disksize)
        }
        if (const auto device = LinuxCommitPaging::parseZramMmStat(std::string_view(buf.data(), len)); device.has_value())
        {
            counters.memory.hasZram = true;
            counters.memory.zramOriginalBytes += device->originalBytes;
            counters.memory.zramCompressedBytes += device->compressedBytes;
            counters.memory.zramMemoryUsedBytes += device->memoryUsedBytes;
        }
    }
}

void LinuxSystemProbe::readNuma(SystemCounters& counters)
{
    // The lock only guards the cached layout and its state, never the I/O. Until a first listing is
    // published, every caller lists the nodes itself rather than take an unfinished (empty) layout. Once
    // one is, an expired layout is rescanned by one caller while the others keep using the old one.
    std::vector<NumaNode> layout;
    bool rescan = false;
    bool ownsRescan = false; // this call set m_NumaRescanning, so it clears it
    const auto now = std::chrono::steady_clock::now();
    {
        const std::scoped_lock lock(m_NumaMutex);
        if (!m_NumaScanned)
        {
            rescan = true;
        }
        else if (now - m_NumaScannedAt >= std::chrono::seconds(Domain::Sampling::NUMA_RESCAN_INTERVAL_SECONDS) && !m_NumaRescanning)
        {
            rescan = true;
            ownsRescan = true;
            m_NumaRescanning = true;
        }
        else
        {
            layout = m_NumaLayout;
        }
    }
    if (rescan)
    {
        // Everything that can throw (the listing, and the copy to publish, which allocates) happens in
        // the try, so a failure always clears the rescan flag; publishing below is only a swap.
        std::vector<NumaNode> published;
        bool complete = false; // the listing reached its end, or there is no node root at all
        try
        {
            const std::optional<std::vector<int>> ids = LinuxNuma::listNodeIds(m_NumaNodeRoot);
            complete = ids.has_value();
            if (complete)
            {
                for (const int id : *ids)
                {
                    // A cpulist that can't be read or parsed leaves the node's CPUs empty until the next listing.
                    layout.push_back(NumaNode{.id = id, .cpus = LinuxNuma::readNodeCpus(m_NumaNodeRoot, id).value_or(CpuAffinity{})});
                }
                published = layout;
            }
        }
        catch (...)
        {
            if (ownsRescan)
            {
                const std::scoped_lock lock(m_NumaMutex);
                m_NumaRescanning = false; // let a later call retry
            }
            throw;
        }
        if (!complete)
        {
            // The node root couldn't be opened or failed part-way: publish nothing, so the next read lists again rather
            // than keep a short (or empty) layout for a whole rescan interval, as readZram() does (#4996). This read
            // uses the last complete layout, or before there is one, none.
            const std::scoped_lock lock(m_NumaMutex);
            if (ownsRescan)
            {
                m_NumaRescanning = false;
            }
            if (m_NumaScanned)
            {
                layout = m_NumaLayout;
            }
        }
        else
        {
            // The layout, its time and the ready flag are published together, without allocating. A listing
            // that started before the published one (overlapping first calls) doesn't replace it.
            const std::scoped_lock lock(m_NumaMutex);
            if (!m_NumaScanned || now >= m_NumaScannedAt)
            {
                m_NumaLayout.swap(published);
                m_NumaScannedAt = now;
                m_NumaScanned = true;
            }
            if (ownsRescan)
            {
                m_NumaRescanning = false;
            }
        }
    }
    counters.numaNodes.reserve(layout.size());
    for (NumaNode& node : layout)
    {
        const auto memory = LinuxNuma::readNodeMemory(m_NumaNodeRoot, node.id);
        if (!memory.has_value())
        {
            continue; // went offline since the listing
        }
        node.memTotalBytes = memory->totalBytes;
        node.memFreeBytes = memory->freeBytes;
        counters.numaNodes.push_back(std::move(node));
    }
}

void LinuxSystemProbe::readPressure(SystemCounters& counters, const std::filesystem::path& procRoot)
{
    counters.cpuPressure = readResourcePressure(procRoot, "cpu");
    counters.memoryPressure = readResourcePressure(procRoot, "memory");
    counters.ioPressure = readResourcePressure(procRoot, "io");
}

void LinuxSystemProbe::readCpuFreq(SystemCounters& counters, const std::filesystem::path& cpuSysfsRoot)
{
    // Try scaling_cur_freq first; fall back to cpuinfo_cur_freq (both report kHz).
    static constexpr std::array<const char*, 2> FREQ_FILES = {"scaling_cur_freq", "cpuinfo_cur_freq"};
    const std::filesystem::path cpufreqDir = cpuSysfsRoot / "cpu0" / "cpufreq";

    std::array<char, 32> buf{};
    for (const char* file : FREQ_FILES)
    {
        const std::string path = (cpufreqDir / file).string();
        const std::size_t len = readProcFile(path.c_str(), buf.data(), buf.size());
        if (len == 0)
        {
            continue;
        }
        const char* p = buf.data();
        uint64_t freqKHz = 0;
        if (parseNum(p, buf.data() + len, freqKHz))
        {
            counters.cpuFreqMHz = freqKHz / 1000;
            return;
        }
    }
}

void LinuxSystemProbe::readNetworkCounters(SystemCounters& counters)
{
    // Format: /proc/net/dev
    // Inter-|   Receive                                                |  Transmit
    //  face |bytes    packets errs drop fifo frame compressed multicast|bytes    packets errs drop fifo colls carrier compressed
    //     lo: 1234567   12345    0    0    0     0          0         0  1234567   12345    0    0    0     0       0          0
    //   eth0: 9876543   98765    0    0    0     0          0         0  5432109   54321    0    0    0     0       0          0

    const auto netDevPath = m_ProcRoot / "net" / "dev";
    const std::string pathStr = netDevPath.string();

    // Read until EOF so interfaces are not silently dropped on hosts with many veth devices.
    const std::vector<char> buf = readProcFileFull(pathStr.c_str());
    const std::size_t len = buf.size();
    if (len == 0)
    {
        spdlog::warn("Failed to open {}", pathStr);
        return;
    }

    const char* p = buf.data();
    const char* const end = buf.data() + len;

    // Skip the two header lines
    for (int skip = 0; skip < 2 && p < end; ++skip)
    {
        while (p < end && *p != '\n')
        {
            ++p;
        }
        if (p < end)
        {
            ++p;
        }
    }

    while (p < end)
    {
        const char* lineEnd = p;
        while (lineEnd < end && *lineEnd != '\n')
        {
            ++lineEnd;
        }

        // Find colon separator between interface name and stats
        const char* colon = p;
        while (colon < lineEnd && *colon != ':')
        {
            ++colon;
        }
        if (colon >= lineEnd)
        {
            p = (lineEnd < end) ? lineEnd + 1 : end;
            continue;
        }

        // Trim interface name
        const char* nameStart = p;
        while (nameStart < colon && (*nameStart == ' ' || *nameStart == '\t'))
        {
            ++nameStart;
        }
        const char* nameEnd = colon;
        while (nameEnd > nameStart && (*(nameEnd - 1) == ' ' || *(nameEnd - 1) == '\t'))
        {
            --nameEnd;
        }
        if (nameStart >= nameEnd)
        {
            p = (lineEnd < end) ? lineEnd + 1 : end;
            continue;
        }

        const std::string_view ifaceView(nameStart, static_cast<std::size_t>(nameEnd - nameStart));
        if (ifaceView == "lo")
        {
            p = (lineEnd < end) ? lineEnd + 1 : end;
            continue;
        }

        const char* q = colon + 1;
        uint64_t rxBytes = 0;
        uint64_t rxPackets = 0;
        uint64_t rxErrs = 0;
        uint64_t rxDrop = 0;
        uint64_t rxFifo = 0;
        uint64_t rxFrame = 0;
        uint64_t rxCompressed = 0;
        uint64_t rxMulticast = 0;
        uint64_t txBytes = 0;

        if (parseNum(q, lineEnd, rxBytes) && parseNum(q, lineEnd, rxPackets) && parseNum(q, lineEnd, rxErrs) &&
            parseNum(q, lineEnd, rxDrop) && parseNum(q, lineEnd, rxFifo) && parseNum(q, lineEnd, rxFrame) &&
            parseNum(q, lineEnd, rxCompressed) && parseNum(q, lineEnd, rxMulticast) && parseNum(q, lineEnd, txBytes))
        {
            const std::string ifaceName(ifaceView);
            SystemCounters::InterfaceCounters ifaceCounters;
            ifaceCounters.name = ifaceName;
            ifaceCounters.displayName = ifaceName; // Linux: use system name as display name
            ifaceCounters.rxBytes = rxBytes;
            ifaceCounters.txBytes = txBytes;
            ifaceCounters.isUp = readInterfaceOperState(m_SysClassNetRoot, ifaceName);
            ifaceCounters.linkSpeedMbps = getInterfaceLinkSpeed(ifaceName, ifaceCounters.isUp);
            counters.networkInterfaces.push_back(std::move(ifaceCounters));
        }

        p = (lineEnd < end) ? lineEnd + 1 : end;
    }

    std::vector<std::string> currentInterfaces;
    currentInterfaces.reserve(counters.networkInterfaces.size());
    for (const auto& iface : counters.networkInterfaces)
    {
        currentInterfaces.push_back(iface.name);
    }
    std::vector<std::optional<InterfaceClass>> classes;
    const bool interfaceSetChanged = classifyInterfaces(currentInterfaces, classes);
    for (std::size_t i = 0; i < counters.networkInterfaces.size(); ++i)
    {
        const InterfaceClass known = classes[i].value_or(InterfaceClass{});
        counters.networkInterfaces[i].isVirtual = known.isVirtual;
        counters.networkInterfaces[i].isVirtualKnown = classes[i].has_value();
        counters.networkInterfaces[i].kind = known.kind;
    }

    // The totals count hardware interfaces only: traffic over a bridge, veth, VPN tunnel or VLAN
    // also crosses a hardware interface, so counting both doubled it (#1106). With no hardware
    // interface at all (inside a container, whose eth0 is a veth) every interface counts, so the
    // Total isn't 0. Keep in step with SystemModel's Total, which applies the same rule to rates.
    const bool anyHardware = std::ranges::any_of(counters.networkInterfaces, [](const auto& iface) { return !iface.isVirtual; });
    uint64_t totalRxBytes = 0;
    uint64_t totalTxBytes = 0;
    for (const auto& iface : counters.networkInterfaces)
    {
        if (!anyHardware || !iface.isVirtual)
        {
            totalRxBytes += iface.rxBytes;
            totalTxBytes += iface.txBytes;
        }
    }
    counters.netRxBytes = totalRxBytes;
    counters.netTxBytes = totalTxBytes;

    // Clean up cache entries for interfaces that no longer exist (e.g., USB network adapters
    // unplugged, VMs/containers destroyed). Entries are only ever added for listed interfaces, so
    // there can be stale ones only after the interface set changed.
    if (interfaceSetChanged)
    {
        cleanupStaleInterfaceCacheEntries(currentInterfaces);
    }
}

bool LinuxSystemProbe::classifyInterfaces(const std::vector<std::string>& names, std::vector<std::optional<InterfaceClass>>& classes)
{
    classes.assign(names.size(), std::nullopt);
    std::vector<std::size_t> toLookUp;
    bool setChanged = false;
    {
        const std::scoped_lock lock(m_InterfaceCacheMutex);
        setChanged = (names != m_ClassifiedInterfaces);
        for (std::size_t i = 0; i < names.size(); ++i)
        {
            const auto cached = setChanged ? m_InterfaceClass.end() : m_InterfaceClass.find(names[i]);
            if (cached != m_InterfaceClass.end())
            {
                classes[i] = cached->second;
            }
            else
            {
                toLookUp.push_back(i);
            }
        }
    }
    if (toLookUp.empty() && !setChanged)
    {
        return false;
    }

    // The sysfs lookups run without the lock, like the link-speed reads.
    for (const std::size_t i : toLookUp)
    {
        if (const std::optional<bool> isVirtual = isVirtualInterface(m_SysClassNetRoot, names[i]); isVirtual.has_value())
        {
            classes[i] = InterfaceClass{.isVirtual = *isVirtual, .kind = readInterfaceKind(m_SysClassNetRoot, names[i])};
        }
    }

    // Build the cache's entries first and commit its key (the interface set) last, so a cache
    // that says it is valid for a set always holds entries looked up for that set.
    const std::scoped_lock lock(m_InterfaceCacheMutex);
    if (setChanged)
    {
        std::unordered_map<std::string, InterfaceClass> rebuilt;
        rebuilt.reserve(names.size());
        for (std::size_t i = 0; i < names.size(); ++i)
        {
            if (const std::optional<InterfaceClass>& known = classes[i]; known.has_value())
            {
                rebuilt.insert_or_assign(names[i], *known);
            }
        }
        // Copy the key before touching either member, then commit both with non-throwing swaps: a
        // throw while copying can no longer leave the old key paired with the new entries.
        auto key = names;
        m_InterfaceClass.swap(rebuilt);
        m_ClassifiedInterfaces.swap(key);
    }
    else if (names == m_ClassifiedInterfaces) // unless another read() changed the set meanwhile
    {
        for (const std::size_t i : toLookUp)
        {
            if (const std::optional<InterfaceClass>& known = classes[i]; known.has_value())
            {
                m_InterfaceClass.insert_or_assign(names[i], *known);
            }
        }
    }
    return setChanged;
}

void LinuxSystemProbe::cleanupStaleInterfaceCacheEntries(const std::vector<std::string>& currentInterfaces)
{
    // Remove cache entries for interfaces that are no longer present.
    // This prevents unbounded cache growth when interfaces come and go
    // (e.g., USB network adapters, VMs, containers, VPNs).
    // Convert to unordered_set for O(1) lookup instead of O(n) linear search.
    const std::unordered_set<std::string> currentSet(currentInterfaces.begin(), currentInterfaces.end());

    const std::scoped_lock lock(m_InterfaceCacheMutex);
    std::erase_if(m_InterfaceCache, [&currentSet](const auto& entry) { return !currentSet.contains(entry.first); });
}

uint64_t LinuxSystemProbe::getInterfaceLinkSpeed(const std::string& ifaceName, bool isUp)
{
    // Use cached link speed to reduce sysfs I/O.
    // Link speed rarely changes (only on cable replug or driver reload).
    // Refresh conditions:
    // 1. First access for this interface
    // 2. Interface transitioned from down to up (may have new speed after reconnection)
    // 3. TTL expired (periodic refresh every 60 seconds)

    const auto now = std::chrono::steady_clock::now();

    // Check cache under lock to determine if refresh is needed
    {
        const std::scoped_lock lock(m_InterfaceCacheMutex);

        const auto it = m_InterfaceCache.find(ifaceName);
        if (it != m_InterfaceCache.end())
        {
            auto& entry = it->second;
            const bool stateTransition = (!entry.wasUp && isUp);
            const auto age = std::chrono::duration_cast<std::chrono::seconds>(now - entry.lastSpeedCheck).count();
            const bool expired = (age >= Domain::Sampling::LINK_SPEED_CACHE_TTL_SECONDS);

            // Return cached value if still valid
            if (!stateTransition && !expired)
            {
                // Keep state tracking in sync even when we don't refresh link speed
                entry.wasUp = isUp;
                return entry.linkSpeedMbps;
            }
            // Fall through to refresh
        }
    }
    // Lock released - perform potentially blocking sysfs I/O without holding mutex

    const uint64_t newSpeed = readInterfaceLinkSpeedFromSysfs(m_SysClassNetRoot, ifaceName);

    // Update cache with new value
    // Use insert_or_assign to handle race conditions:
    // - Another thread may have inserted the entry while we were reading
    // - cleanupStaleInterfaceCacheEntries may have removed the entry
    {
        const std::scoped_lock lock(m_InterfaceCacheMutex);
        m_InterfaceCache.insert_or_assign(ifaceName,
                                          InterfaceCacheEntry{
                                              .linkSpeedMbps = newSpeed,
                                              .wasUp = isUp,
                                              .lastSpeedCheck = now,
                                          });
    }
    return newSpeed;
}

uint64_t LinuxSystemProbe::readInterfaceLinkSpeedFromSysfs(const std::filesystem::path& sysClassNetRoot, std::string_view ifaceName)
{
    // Read link speed from <sysClassNetRoot>/<iface>/speed (in Mbps).
    // Returns 0 if unavailable (e.g., virtual interfaces, down interfaces).
    // Read only on a cache miss (getInterfaceLinkSpeed), so building the path costs nothing per sample.
    const std::string path = (sysClassNetRoot / ifaceName / "speed").string();
    std::array<char, 32> buf{};
    const std::size_t len = readProcFile(path.c_str(), buf.data(), buf.size());
    if (len == 0)
    {
        return 0;
    }

    const char* p = buf.data();
    int64_t speedMbps = 0;
    // -1 means speed is unknown/unavailable
    if (!parseNum(p, buf.data() + len, speedMbps) || speedMbps < 0)
    {
        return 0;
    }

    // Explicit cast is safe: range check above ensures speedMbps >= 0.
    return static_cast<uint64_t>(speedMbps);
}

std::optional<bool> LinuxSystemProbe::isVirtualInterface(const std::filesystem::path& sysClassNetRoot, std::string_view ifaceName)
{
    // A hardware NIC (PCI, USB, SDIO, Hyper-V netvsc, virtio) has a `device` link to its bus device;
    // a software interface doesn't. When the interface can't be found at all (sysfs not mounted, or
    // it vanished) it can't be classified: the caller counts it as hardware, the pre-#1106 behavior,
    // and the UI falls back to its name (#1260).
    // Anything that stops the lookup short of an answer -- a permission or I/O error -- is "can't
    // tell" too, never "virtual": exists() returns false for those as well, so ec is checked.
    std::error_code ec;
    const auto ifaceDir = sysClassNetRoot / ifaceName;
    if (!std::filesystem::exists(ifaceDir, ec) || ec)
    {
        return std::nullopt;
    }
    // The link itself, not its target: a hardware NIC's `device` link counts even if what it points
    // at can't be resolved.
    const auto deviceLink = std::filesystem::symlink_status(ifaceDir / "device", ec);
    if (deviceLink.type() == std::filesystem::file_type::not_found)
    {
        return true;
    }
    if (ec)
    {
        return std::nullopt;
    }
    return false;
}

namespace
{
// The ARPHRD_* numbers <sysClassNetRoot>/<iface>/type holds (linux/if_arp.h), spelled out: older C
// libraries' <net/if_arp.h> lacks ARPHRD_RAWIP.
constexpr unsigned ARPHRD_ETHER_TYPE = 1;
constexpr unsigned ARPHRD_PPP_TYPE = 512;
constexpr unsigned ARPHRD_RAWIP_TYPE = 519; // A raw-IP WWAN modem (qmi_wwan, mhi_net)
constexpr unsigned ARPHRD_TUNNEL_TYPE = 768;
constexpr unsigned ARPHRD_TUNNEL6_TYPE = 769;
constexpr unsigned ARPHRD_LOOPBACK_TYPE = 772;
constexpr unsigned ARPHRD_SIT_TYPE = 776;
constexpr unsigned ARPHRD_IPGRE_TYPE = 778;
constexpr unsigned ARPHRD_IEEE80211_TYPE = 801;
constexpr unsigned ARPHRD_IEEE80211_PRISM_TYPE = 802;
constexpr unsigned ARPHRD_IEEE80211_RADIOTAP_TYPE = 803;
constexpr unsigned ARPHRD_IP6GRE_TYPE = 823;
constexpr unsigned ARPHRD_NONE_TYPE = 65534; // tun, WireGuard

/// The link kind a uevent's DEVTYPE names, or nullopt for one that names none (bridge, vlan, bond)
/// or no DEVTYPE at all.
[[nodiscard]] std::optional<NetInterfaceKind> kindFromDevType(std::string_view uevent)
{
    constexpr std::string_view KEY = "DEVTYPE=";
    for (const auto line : std::views::split(uevent, '\n'))
    {
        const std::string_view entry(line.begin(), line.end());
        if (!entry.starts_with(KEY))
        {
            continue;
        }
        const std::string_view devType = entry.substr(KEY.size());
        if (devType == "wlan")
        {
            return NetInterfaceKind::WiFi;
        }
        if (devType == "bluetooth")
        {
            return NetInterfaceKind::Bluetooth;
        }
        if (devType == "wwan")
        {
            return NetInterfaceKind::Cellular;
        }
        if (devType == "wireguard")
        {
            return NetInterfaceKind::Tunnel;
        }
        return std::nullopt;
    }
    return std::nullopt;
}

/// The link kind an ARPHRD_* number stands for.
[[nodiscard]] constexpr NetInterfaceKind kindFromArpType(unsigned arpType) noexcept
{
    switch (arpType)
    {
    case ARPHRD_ETHER_TYPE:
        return NetInterfaceKind::Ethernet;
    case ARPHRD_LOOPBACK_TYPE:
        return NetInterfaceKind::Loopback;
    case ARPHRD_IEEE80211_TYPE:
    case ARPHRD_IEEE80211_PRISM_TYPE:
    case ARPHRD_IEEE80211_RADIOTAP_TYPE:
        return NetInterfaceKind::WiFi;
    case ARPHRD_RAWIP_TYPE:
        return NetInterfaceKind::Cellular;
    case ARPHRD_PPP_TYPE:
    case ARPHRD_TUNNEL_TYPE:
    case ARPHRD_TUNNEL6_TYPE:
    case ARPHRD_SIT_TYPE:
    case ARPHRD_IPGRE_TYPE:
    case ARPHRD_IP6GRE_TYPE:
    case ARPHRD_NONE_TYPE:
        return NetInterfaceKind::Tunnel;
    default:
        return NetInterfaceKind::Other;
    }
}
} // namespace

NetInterfaceKind LinuxSystemProbe::readInterfaceKind(const std::filesystem::path& sysClassNetRoot, std::string_view ifaceName)
{
    const auto ifaceDir = sysClassNetRoot / ifaceName;

    // DEVTYPE first: a Bluetooth PAN (bnep) interface reports ARPHRD_ETHER, as Wi-Fi and some WWAN
    // ones do.
    std::array<char, 512> uevent{};
    const std::string ueventPath = (ifaceDir / "uevent").string();
    const std::size_t ueventLength = readProcFile(ueventPath.c_str(), uevent.data(), uevent.size());
    if (const auto fromDevType = kindFromDevType(std::string_view(uevent.data(), ueventLength)); fromDevType.has_value())
    {
        return *fromDevType;
    }

    // A Wi-Fi interface whose driver sets no DEVTYPE still has its wireless extensions or its phy.
    std::error_code ec;
    if (std::filesystem::is_directory(ifaceDir / "wireless", ec) ||
        std::filesystem::symlink_status(ifaceDir / "phy80211", ec).type() == std::filesystem::file_type::symlink)
    {
        return NetInterfaceKind::WiFi;
    }

    std::array<char, 16> type{};
    const std::string typePath = (ifaceDir / "type").string();
    const std::size_t typeLength = readProcFile(typePath.c_str(), type.data(), type.size());
    unsigned arpType = 0;
    const char* typeEnd = type.data() + typeLength;
    if (typeLength == 0 || std::from_chars(type.data(), typeEnd, arpType).ec != std::errc{})
    {
        return NetInterfaceKind::Unknown;
    }
    return kindFromArpType(arpType);
}

bool LinuxSystemProbe::readInterfaceOperState(const std::filesystem::path& sysClassNetRoot, std::string_view ifaceName)
{
    // Read operational state from <sysClassNetRoot>/<iface>/operstate: "up" is up.
    const std::string path = (sysClassNetRoot / ifaceName / "operstate").string();
    std::array<char, 16> buf{};
    const std::size_t len = readProcFile(path.c_str(), buf.data(), buf.size());
    const std::string_view state(buf.data(), len);
    if (state.starts_with("up"))
    {
        return true;
    }
    // "unknown": a driver that never reports it (LTE modems' wwan0, tun/tap VPNs) while the link works.
    // The kernel's operstates documentation says to go by the carrier then, which reads 1 only on an
    // interface that is up with a link -- reading it fails on one administratively down (#2433).
    if (state.starts_with("unknown"))
    {
        const std::string carrierPath = (sysClassNetRoot / ifaceName / "carrier").string();
        std::array<char, 4> carrier{};
        return readProcFile(carrierPath.c_str(), carrier.data(), carrier.size()) >= 1 && carrier[0] == '1';
    }
    return false;
}

} // namespace Platform

#endif
