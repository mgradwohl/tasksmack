#include "WindowsSystemProbe.h"

#include "Domain/SamplingConfig.h"
#include "Platform/CpuAffinity.h"
#include "Platform/CpuDetails.h"
#include "Platform/SystemTypes.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

// clang-format off
// Windows headers - version macros set via CMake compile definitions
// (WIN32_LEAN_AND_MEAN, NOMINMAX, _WIN32_WINNT, WINVER, NTDDI_VERSION)
#include <winsock2.h>    // Must come before windows.h
#include <ws2ipdef.h>    // Required for MIB_IF_ROW2/MIB_IF_TABLE2 definitions in netioapi.h
#include <windows.h>
#include <winternl.h>
#include <iphlpapi.h>    // Network interface APIs (includes netioapi.h)
#include <cfgmgr32.h>    // CM_Locate_DevNodeW: whether an adapter's device is present (#1284)
// clang-format on

#undef max
#undef min

#include "CpuBaseClock.h"
#include "PerfProviderApartment.h"
#include "ProcessorPerformanceCounter.h"
#include "WinString.h"
#include "WindowsCommitPaging.h"
#include "WindowsConversions.h"
#include "WindowsMemoryCompressionSlot.h"
#include "WindowsNtQuery.h"
#include "WindowsProcAddress.h"
#include "WindowsSystemProbeMath.h"

#include <array>
#include <bit>
#include <chrono>
#include <concepts>
#include <cwchar>
#include <format>
#include <ranges>
#include <span>
#include <type_traits>
#include <vector>

#include <psapi.h> // GetPerformanceInfo (K32GetPerformanceInfo, in kernel32)

#if defined(_M_X64) || defined(__x86_64__)
#include <intrin.h> // __cpuid: the hypervisor-present bit (#809); x64 only (64-bit builds only, #2214)
#else
#include "Platform/SmbiosParser.h" // ARM64's hypervisor hint without CPUID (#2377)
#endif

namespace Platform
{

namespace
{

template<std::integral T> [[nodiscard]] constexpr auto toU64NonNegative(T value) noexcept -> uint64_t
{
    if constexpr (std::is_signed_v<T>)
    {
        if (value < 0)
        {
            return 0;
        }
    }

    return static_cast<uint64_t>(value);
}

[[nodiscard]] uint64_t largeIntegerToTicks(const LARGE_INTEGER& value)
{
    return toU64NonNegative(value.QuadPart);
}

// System information class for per-processor performance
constexpr ULONG SystemProcessorPerformanceInformation = 8;

// System information class for page-file sizes (SYSTEM_PAGEFILE_INFORMATION chain)
constexpr ULONG SystemPageFileInformationClass = 18;

// STATUS_INFO_LENGTH_MISMATCH, spelled out: ntstatus.h conflicts with windows.h's subset.
constexpr NTSTATUS STATUS_INFO_LENGTH_MISMATCH_VALUE = static_cast<NTSTATUS>(0xC0000004L);

// Per-processor performance information structure
// This matches the undocumented SYSTEM_PROCESSOR_PERFORMANCE_INFORMATION
struct ProcessorPerformanceInfo
{
    LARGE_INTEGER IdleTime;
    LARGE_INTEGER KernelTime; // Includes idle time
    LARGE_INTEGER UserTime;
    LARGE_INTEGER DpcTime;
    LARGE_INTEGER InterruptTime;
    ULONG InterruptCount;
};

/// Run one SystemProcessorPerformanceInformation query into `buffer`, growing it and retrying on
/// a length mismatch (the processor count can change between sizing and querying).
/// @param query  Calls NtQuerySystemInformation(Ex) with (buffer, byteLength, &returnLength).
template<typename Query>
[[nodiscard]] NTSTATUS queryProcessorPerformance(std::vector<ProcessorPerformanceInfo>& buffer, ULONG& returnLength, Query query)
{
    NTSTATUS status = 0;
    for (int attempt = 0; attempt < 3; ++attempt)
    {
        returnLength = 0;
        status = query(buffer.data(), static_cast<ULONG>(buffer.size() * sizeof(ProcessorPerformanceInfo)), &returnLength);
        if (status != STATUS_INFO_LENGTH_MISMATCH_VALUE)
        {
            break;
        }
        // Grow with headroom: the processor count can change between calls.
        const std::size_t neededEntries = (static_cast<std::size_t>(returnLength) / sizeof(ProcessorPerformanceInfo)) + 8;
        buffer.assign(neededEntries, ProcessorPerformanceInfo{});
    }
    return status;
}

/// Logical processors across every processor group. dwNumberOfProcessors counts only the calling
/// thread's group (at most 64), so a machine with more under-reported its core count (#1107).
[[nodiscard]] std::size_t logicalProcessorCount(const WindowsSystemProbeFunctions::Cpu& fns)
{
    const DWORD allGroups = fns.getActiveProcessorCount(ALL_PROCESSOR_GROUPS);
    if (allGroups != 0)
    {
        return allGroups;
    }
    SYSTEM_INFO sysInfo{};
    fns.getSystemInfo(&sysInfo);
    return sysInfo.dwNumberOfProcessors;
}

/// Each processor group's first coreId, from the groups' maximum sizes (#1107; see
/// processorGroupFirstCoreIds()). Read once: the maximums are fixed for the boot session.
[[nodiscard]] std::vector<std::size_t> groupFirstCoreIds(const WindowsSystemProbeFunctions::Cpu& fns)
{
    const WORD groups = fns.getMaximumProcessorGroupCount();
    std::vector<std::uint32_t> maximums;
    maximums.reserve(groups);
    for (WORD group = 0; group < groups; ++group)
    {
        maximums.push_back(fns.getMaximumProcessorCount(group));
    }
    return processorGroupFirstCoreIds(maximums);
}

/// The registry's ~MHz; 0 if it can't be read. Not the rated base on hybrid parts (#1530): only the
/// fallback when CallNtPowerInformation has no MaxMhz.
[[nodiscard]] std::uint64_t readRegistryCpuMHz()
{
    DWORD mhz = 0;
    DWORD dataSize = sizeof(mhz);
    if (RegGetValueW(HKEY_LOCAL_MACHINE,
                     LR"(HARDWARE\DESCRIPTION\System\CentralProcessor\0)",
                     L"~MHz",
                     RRF_RT_REG_DWORD,
                     nullptr,
                     &mhz,
                     &dataSize) != ERROR_SUCCESS)
    {
        return 0;
    }
    return toU64NonNegative(mhz);
}

// System information classes for the virtualization-based security status (#809)
constexpr ULONG SystemCodeIntegrityInformationClass = 103;
constexpr ULONG SystemIsolatedUserModeInformationClass = 165;

#if !defined(_M_X64) && !defined(__x86_64__)
// SYSTEM_HYPERVISOR_QUERY_INFORMATION's class, which a standard user may query (#2377)
constexpr ULONG SystemHypervisorInformationClass = 91;

/// Whether the SMBIOS table (GetSystemFirmwareTable('RSMB'), no administrator rights needed) describes
/// a virtual machine (#2377); nullopt when it can't be read. WindowsSystemInfoProbe reads the same table
/// for System Information's Firmware section.
[[nodiscard]] std::optional<bool> readSmbiosVirtualMachine()
{
    constexpr DWORD RSMB = 0x52534D42;
    const UINT size = GetSystemFirmwareTable(RSMB, 0, nullptr, 0);
    if (size == 0)
    {
        return std::nullopt;
    }
    std::vector<std::uint8_t> table(size);
    const UINT written = GetSystemFirmwareTable(RSMB, 0, table.data(), size);
    if (written == 0 || written > size)
    {
        return std::nullopt;
    }
    table.resize(written);
    const std::optional<Smbios::VirtualMachineHint> hint = Smbios::virtualMachineHint(table);
    if (!hint.has_value())
    {
        return std::nullopt;
    }
    return hint->virtualMachine;
}

/// A running hypervisor without CPUID (ARM64, #2377): SystemHypervisorInformation, the secure kernel's
/// state and the SMBIOS table's virtual-machine hint (hypervisorPresentWithoutCpuid()).
[[nodiscard]] std::optional<bool> readHypervisorPresentWithoutCpuid(Windows::NtQuerySystemInformationFn ntQuery,
                                                                    std::optional<bool> vbsRunning)
{
    std::optional<bool> kernelReports;
    if (ntQuery != nullptr)
    {
        // Aligned for the ULONGLONG the structure ends with: the kernel rejects a misaligned buffer (#2746).
        alignas(ULONGLONG) std::array<std::uint8_t, HYPERVISOR_QUERY_INFORMATION_SIZE> information{};
        if (ntQuery(SystemHypervisorInformationClass, information.data(), static_cast<ULONG>(information.size()), nullptr) == 0)
        {
            kernelReports = hypervisorQueryPresent(information);
        }
    }
    return hypervisorPresentWithoutCpuid(kernelReports, vbsRunning, readSmbiosVirtualMachine());
}
#endif

/// Sockets, cores, logical processors and cache sizes from one GetLogicalProcessorInformationEx call
/// (#809). Fields stay nullopt if the call fails. `groupFirstCoreIds` numbers each logical
/// processor as the per-core counters do (#1107), for efficiencyClassByCoreId and `activeIds`, which
/// receives every active logical processor's id, ascending (empty if the call fails).
void readProcessorTopology(const WindowsSystemProbeFunctions::Cpu& fns,
                           CpuDetails& details,
                           std::span<const std::size_t> groupFirstCoreIds,
                           std::vector<std::size_t>& activeIds)
{
    DWORD length = 0;
    if (fns.getLogicalProcessorInformationEx(RelationAll, nullptr, &length) != FALSE || GetLastError() != ERROR_INSUFFICIENT_BUFFER ||
        length == 0)
    {
        spdlog::debug("GetLogicalProcessorInformationEx sizing failed: {}", GetLastError());
        return;
    }
    std::vector<std::byte> buffer(length);
    if (fns.getLogicalProcessorInformationEx(
            RelationAll, reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(buffer.data()), &length) == FALSE)
    {
        spdlog::debug("GetLogicalProcessorInformationEx failed: {}", GetLastError());
        return;
    }
    const std::size_t total = std::min<std::size_t>(length, buffer.size());

    std::size_t packages = 0;
    std::vector<CpuTopology::CoreRecord> cores;
    std::vector<CpuTopology::CacheInstance> caches;
    constexpr std::size_t RECORD_HEADER_BYTES = offsetof(SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX, Processor);
    std::size_t offset = 0;
    while (offset + RECORD_HEADER_BYTES <= total)
    {
        // Copied out rather than cast in place: records are variable-sized, and a copy needs no
        // alignment. A core's processors are in one group, so its first GroupMask is all of them.
        SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX record{};
        const std::size_t available = total - offset;
        std::memcpy(&record, &buffer[offset], std::min(available, sizeof(record)));
        if (record.Size == 0 || record.Size > available)
        {
            break;
        }
        // NOLINTBEGIN(cppcoreguidelines-pro-type-union-access) - Relationship selects the union member
        switch (record.Relationship)
        {
        case RelationProcessorPackage:
            ++packages;
            break;
        case RelationProcessorCore:
            if (record.Processor.GroupCount > 0 && record.Processor.GroupMask[0].Group < groupFirstCoreIds.size())
            {
                const std::size_t firstId = groupFirstCoreIds[record.Processor.GroupMask[0].Group];
                for (KAFFINITY mask = record.Processor.GroupMask[0].Mask; mask != 0; mask &= mask - 1)
                {
                    const auto bit = static_cast<std::size_t>(std::countr_zero(mask));
                    CpuTopology::setEfficiencyClass(details.efficiencyClassByCoreId, firstId + bit, record.Processor.EfficiencyClass);
                    activeIds.push_back(firstId + bit);
                }
            }
            cores.push_back({
                .efficiencyClass = record.Processor.EfficiencyClass,
                .logicalProcessors =
                    (record.Processor.GroupCount > 0) ? static_cast<std::uint32_t>(std::popcount(record.Processor.GroupMask[0].Mask)) : 0U,
            });
            break;
        case RelationCache:
            caches.push_back({.level = record.Cache.Level, .bytes = record.Cache.CacheSize});
            break;
        default:
            break;
        }
        // NOLINTEND(cppcoreguidelines-pro-type-union-access)
        offset += record.Size;
    }

    if (packages > 0)
    {
        details.sockets = packages;
    }
    CpuTopology::summarizeCores(cores, details);
    CpuTopology::keepOnlyIfHybrid(details.efficiencyClassByCoreId);
    std::ranges::sort(activeIds);
    CpuTopology::sumCacheInstances(caches, details);
}

/// Memory integrity and virtualization-based security (#809), from two NtQuerySystemInformation
/// classes a standard user may query. Nothing is read without @p ntQuery.
void readSecureKernelStatus(Windows::NtQuerySystemInformationFn ntQuery, CpuDetails& details)
{
    if (ntQuery == nullptr)
    {
        return;
    }
    struct CodeIntegrityInformation // SYSTEM_CODEINTEGRITY_INFORMATION
    {
        ULONG Length;
        ULONG CodeIntegrityOptions;
    };
    CodeIntegrityInformation codeIntegrity{.Length = sizeof(CodeIntegrityInformation), .CodeIntegrityOptions = 0};
    if (ntQuery(SystemCodeIntegrityInformationClass, &codeIntegrity, sizeof(codeIntegrity), nullptr) == 0)
    {
        details.hvciEnabled = hvciEnabled(codeIntegrity.CodeIntegrityOptions);
    }
    // SYSTEM_ISOLATED_USER_MODE_INFORMATION: two flag bytes, six spare bytes and a spare ULONGLONG, which
    // the buffer is aligned for: the kernel rejects a misaligned one (#2746).
    alignas(ULONGLONG) std::array<std::uint8_t, 16> isolatedUserMode{};
    if (ntQuery(SystemIsolatedUserModeInformationClass, isolatedUserMode.data(), static_cast<ULONG>(isolatedUserMode.size()), nullptr) == 0)
    {
        details.vbsRunning = secureKernelRunning(isolatedUserMode[0]);
    }
}

/// Firmware virtualization, SLAT, a running hypervisor and virtualization-based security (#809):
/// processor-feature flags, CPUID, and NtQuerySystemInformation classes a standard user may query --
/// no WMI, no elevation. ARM64 has no CPUID, so it asks Windows and the SMBIOS table instead (#2377).
void readVirtualization(Windows::NtQuerySystemInformationFn ntQuery, CpuDetails& details)
{
    details.virtualizationFirmwareEnabled = IsProcessorFeaturePresent(PF_VIRT_FIRMWARE_ENABLED) != FALSE;
    details.slatSupported = IsProcessorFeaturePresent(PF_SECOND_LEVEL_ADDRESS_TRANSLATION) != FALSE;
    readSecureKernelStatus(ntQuery, details);
#if defined(_M_X64) || defined(__x86_64__)
    std::array<int, 4> registers{};
    __cpuid(registers.data(), 1);
    details.hypervisorPresent = hypervisorPresentBit(static_cast<std::uint32_t>(registers[2]));
#else
    details.hypervisorPresent = readHypervisorPresentWithoutCpuid(ntQuery, details.vbsRunning);
#endif
}

/// Every CpuDetails fact this probe reports (#809). Base speed is the rated MaxMhz from powrprof
/// (#1530) and stays unknown without it: the registry's ~MHz fallback is not a base clock.
/// `activeIds` receives the active logical processors' ids the topology describes (ascending).
[[nodiscard]] CpuDetails
readCpuDetails(const WindowsSystemProbeFunctions& fns, std::span<const std::size_t> groupFirstCoreIds, std::vector<std::size_t>& activeIds)
{
    CpuDetails details;
    activeIds.clear();
    readProcessorTopology(fns.cpu, details, groupFirstCoreIds, activeIds);
    readVirtualization(fns.nt.ntQuerySystemInformation, details);
    const std::vector<std::uint32_t> processorMaxMHz = readProcessorMaxMHz(&CallNtPowerInformation);
    if (const std::uint64_t ratedMHz = nominalCpuBaseMHz(processorMaxMHz, 0); ratedMHz > 0)
    {
        details.baseSpeedMHz = ratedMHz;
    }
    return details;
}

/// The nominal base clock "% Processor Performance" scales (#1530): powrprof's rated MaxMhz, else ~MHz.
[[nodiscard]] std::uint64_t readBaseCpuMHz()
{
    return readNominalCpuBaseMHz(&CallNtPowerInformation, readRegistryCpuMHz());
}

// The network readers systemFunctions() hands out, defined with readNetworkCounters() below.
DWORD WINAPI getIfTableWithoutStatistics(MIB_IF_TABLE2** table);
[[nodiscard]] std::wstring readAdapterDeviceInstanceId(const GUID& interfaceGuid);
[[nodiscard]] DevicePresence devicePresence(const std::wstring& deviceInstanceId);

// read()'s sub-reads, as SystemReadTiming names them (#2731)
constexpr std::string_view SUB_READ_CPU = "cpu";
constexpr std::string_view SUB_READ_CPU_DETAILS = "cpu-details";
constexpr std::string_view SUB_READ_MEMORY = "memory";
constexpr std::string_view SUB_READ_UPTIME = "uptime";
constexpr std::string_view SUB_READ_PDH_FREQ = "pdh-freq";
constexpr std::string_view SUB_READ_IF_TABLE = "ifTable";

// A sub-read this slow is logged by name (#2731)
constexpr std::chrono::milliseconds SLOW_SUB_READ{Domain::Sampling::SYSTEM_PROBE_SLOW_SUB_READ_MS};

/// Times read()'s sub-reads on the probe's clock (#2731): lap() closes the sub-read since the previous
/// lap and keeps the slowest. One clock read per sub-read, nothing allocated.
class SubReadTimer
{
  public:
    using NowFn = std::chrono::steady_clock::time_point (*)() noexcept;

    explicit SubReadTimer(NowFn now) noexcept : m_Now(now), m_Start(now()), m_Last(m_Start)
    {}

    void lap(std::string_view name) noexcept
    {
        const auto at = m_Now();
        const auto took = at - m_Last;
        m_Last = at;
        // The first lap names the slowest even at zero, so the name is never empty after a read
        if (m_Timing.slowestSubRead.empty() || took > m_Timing.slowest)
        {
            m_Timing.slowest = took;
            m_Timing.slowestSubRead = name;
        }
    }

    [[nodiscard]] SystemReadTiming timing() const noexcept
    {
        SystemReadTiming timing = m_Timing;
        timing.total = m_Last - m_Start;
        return timing;
    }

  private:
    NowFn m_Now;
    std::chrono::steady_clock::time_point m_Start;
    std::chrono::steady_clock::time_point m_Last;
    SystemReadTiming m_Timing;
};

} // namespace

WindowsSystemProbe::~WindowsSystemProbe() = default;

namespace
{
/// pdh.dll's counter, for the default probe's second read() (#3154).
[[nodiscard]] std::unique_ptr<ProcessorPerformanceCounter> openSystemProcessorPerformance()
{
    auto counter = ProcessorPerformanceCounter::open();
    // Opening the counter connected PDH, which may have loaded perf providers holding COM objects (#1898).
    Windows::keepComForPerfProviders();
    return counter;
}

/// Whether the NUMA calls are there to read the nodes with (#3088): the node count, each node's memory,
/// and at least one of the processor-mask calls.
[[nodiscard]] bool hasNumaFunctions(const WindowsSystemProbeFunctions::Numa& fns) noexcept
{
    return fns.getNumaHighestNodeNumber != nullptr && fns.getNumaAvailableMemoryNodeEx != nullptr &&
           (fns.getNumaNodeProcessorMask2 != nullptr || fns.getNumaNodeProcessorMaskEx != nullptr);
}

/// A node's available memory (GetNumaAvailableMemoryNodeEx); nullopt when the call fails, as it does for
/// a number that names no node.
[[nodiscard]] std::optional<std::uint64_t> numaAvailableBytes(const WindowsSystemProbeFunctions::Numa& fns, USHORT node)
{
    ULONGLONG available = 0;
    if (fns.getNumaAvailableMemoryNodeEx(node, &available) == 0)
    {
        return std::nullopt;
    }
    return std::uint64_t{available};
}

/// A node's processor masks, one per processor group it has processors in, appended to @p masks (#3088).
/// GetNumaNodeProcessorMask2 reports every group's, into @p buffer, grown once when the node has more
/// groups than it holds; without it (before Windows 11 and Windows Server 2022), or when it fails,
/// GetNumaNodeProcessorMaskEx reports one group's, which is the whole node on a machine of 64 or fewer
/// processors. Nothing is appended when neither answers.
void readNumaNodeMasks(const WindowsSystemProbeFunctions::Numa& fns,
                       USHORT node,
                       std::vector<GROUP_AFFINITY>& buffer,
                       std::vector<NumaGroupMask>& masks)
{
    if (fns.getNumaNodeProcessorMask2 != nullptr)
    {
        for (int attempt = 0; attempt < 2; ++attempt)
        {
            USHORT required = 0;
            const auto capacity = static_cast<USHORT>(std::min<std::size_t>(buffer.size(), std::numeric_limits<USHORT>::max()));
            std::ranges::fill(buffer, GROUP_AFFINITY{}); // An entry the call leaves alone names no processor
            if (fns.getNumaNodeProcessorMask2(node, buffer.data(), capacity, &required) != 0)
            {
                // The count it filled; every entry if it doesn't say (empty entries add nothing)
                const std::size_t filled = (required == 0) ? capacity : std::min<std::size_t>(required, capacity);
                for (std::size_t i = 0; i < filled; ++i)
                {
                    masks.push_back(NumaGroupMask{.group = buffer[i].Group, .mask = static_cast<std::uint64_t>(buffer[i].Mask)});
                }
                return;
            }
            if (required <= capacity)
            {
                break; // Failed for some other reason than room
            }
            buffer.resize(required);
        }
    }
    if (fns.getNumaNodeProcessorMaskEx != nullptr)
    {
        GROUP_AFFINITY affinity{};
        if (fns.getNumaNodeProcessorMaskEx(node, &affinity) != 0)
        {
            masks.push_back(NumaGroupMask{.group = affinity.Group, .mask = static_cast<std::uint64_t>(affinity.Mask)});
        }
    }
}

/// Lists the NUMA nodes (#3088): every number up to GetNumaHighestNodeNumber that names a node
/// (isListedNumaNode()), in order, each with its processors numbered as the per-core figures are
/// (numaNodeCpus()) and its memory left at 0. Empty when the node count can't be read.
[[nodiscard]] std::vector<NumaNode> readNumaLayout(const WindowsSystemProbeFunctions::Numa& fns,
                                                   std::span<const std::size_t> groupFirstCoreIds)
{
    std::vector<NumaNode> layout;
    ULONG highest = 0;
    if (fns.getNumaHighestNodeNumber(&highest) == 0)
    {
        return layout;
    }
    // Node numbers are USHORTs in every call that takes one.
    const ULONG last = std::min<ULONG>(highest, std::numeric_limits<USHORT>::max());
    std::vector<GROUP_AFFINITY> buffer(std::max<std::size_t>(groupFirstCoreIds.size(), 1));
    std::vector<NumaGroupMask> masks;
    for (ULONG number = 0; number <= last; ++number)
    {
        const auto node = static_cast<USHORT>(number);
        masks.clear();
        readNumaNodeMasks(fns, node, buffer, masks);
        CpuAffinity cpus = numaNodeCpus(masks, groupFirstCoreIds);
        // Only a node without processors needs its memory read to tell it from a gap.
        if (!isListedNumaNode(cpus, cpus.empty() ? numaAvailableBytes(fns, node) : std::nullopt))
        {
            continue;
        }
        layout.push_back(NumaNode{.id = static_cast<int>(number), .cpus = std::move(cpus)});
    }
    return layout;
}
} // namespace

WindowsSystemProbe::WindowsSystemProbe()
    : WindowsSystemProbe(readBaseCpuMHz(), DeferredProcessorPerformance{.open = &openSystemProcessorPerformance})
{}

WindowsSystemProbe::WindowsSystemProbe(std::uint64_t baseCpuMHz, std::unique_ptr<ProcessorPerformanceCounter> processorPerformance)
    : WindowsSystemProbe(baseCpuMHz, std::move(processorPerformance), systemFunctions())
{}

WindowsSystemProbe::WindowsSystemProbe(std::uint64_t baseCpuMHz, DeferredProcessorPerformance processorPerformance)
    : WindowsSystemProbe(baseCpuMHz, nullptr, systemFunctions())
{
    m_OpenProcessorPerformance = processorPerformance.open;
}

WindowsSystemProbeFunctions WindowsSystemProbe::systemFunctions()
{
    WindowsSystemProbeFunctions fns;
    fns.cpu.getSystemTimes = &GetSystemTimes;
    fns.cpu.getActiveProcessorGroupCount = &GetActiveProcessorGroupCount;
    fns.cpu.getActiveProcessorCount = &GetActiveProcessorCount;
    fns.cpu.getMaximumProcessorGroupCount = &GetMaximumProcessorGroupCount;
    fns.cpu.getMaximumProcessorCount = &GetMaximumProcessorCount;
    fns.cpu.getLogicalProcessorInformationEx = &GetLogicalProcessorInformationEx;
    fns.cpu.getSystemInfo = &GetSystemInfo;
    fns.nt.ntQuerySystemInformation = Windows::ntQuerySystemInformation();
    fns.nt.ntQuerySystemInformationEx = Windows::ntQuerySystemInformationEx();
    fns.memory.globalMemoryStatusEx = &GlobalMemoryStatusEx;
    fns.memory.getPerformanceInfo = &GetPerformanceInfo;
    fns.numa.getNumaHighestNodeNumber = &GetNumaHighestNodeNumber;
    // Windows 11 and Windows Server 2022 on; the SDK version this builds against doesn't declare it.
    fns.numa.getNumaNodeProcessorMask2 = Windows::getProcAddress<decltype(fns.numa.getNumaNodeProcessorMask2)>(
        GetModuleHandleW(L"kernel32.dll"), "GetNumaNodeProcessorMask2");
    fns.numa.getNumaNodeProcessorMaskEx = &GetNumaNodeProcessorMaskEx;
    fns.numa.getNumaAvailableMemoryNodeEx = &GetNumaAvailableMemoryNodeEx;
    fns.network.getIfTableWithoutStatistics = &getIfTableWithoutStatistics;
    fns.network.freeMibTable = &FreeMibTable;
    fns.network.getIfEntry2 = &GetIfEntry2;
    fns.network.readAdapterDeviceInstanceId = &readAdapterDeviceInstanceId;
    fns.network.devicePresence = &devicePresence;
    fns.now = &std::chrono::steady_clock::now;
    fns.memoryCompression = Windows::sharedMemoryCompressionSlot(); // The process probe's reading (#5181)
    return fns;
}

WindowsSystemProbe::WindowsSystemProbe(std::uint64_t baseCpuMHz,
                                       std::unique_ptr<ProcessorPerformanceCounter> processorPerformance,
                                       WindowsSystemProbeFunctions functions)
    : m_Fns(std::move(functions)),
      m_NumCores(logicalProcessorCount(m_Fns.cpu)),
      m_GroupFirstCoreIds(groupFirstCoreIds(m_Fns.cpu)),
      m_BaseCpuMHz(baseCpuMHz),
      m_ProcessorPerformance(std::move(processorPerformance))
{
    // Get hostname (UTF-8 via wide API)
    std::array<wchar_t, MAX_COMPUTERNAME_LENGTH + 1> hostBuffer{};
    // Note: Windows APIs require DWORD for buffer sizes; explicit usage is intentional.
    DWORD bufferSize = MAX_COMPUTERNAME_LENGTH + 1;
    if (GetComputerNameW(hostBuffer.data(), &bufferSize) != 0)
    {
        m_Hostname = WinString::wideToUtf8(hostBuffer.data());
    }
    else
    {
        m_Hostname = "unknown";
    }

    // Get CPU model from registry
    {
        constexpr auto* cpuKeyPath = LR"(HARDWARE\DESCRIPTION\System\CentralProcessor\0)";
        constexpr auto* cpuValueName = L"ProcessorNameString";

        DWORD cpuBufferSize = 0;
        const LSTATUS sizeStatus =
            RegGetValueW(HKEY_LOCAL_MACHINE, cpuKeyPath, cpuValueName, RRF_RT_REG_SZ, nullptr, nullptr, &cpuBufferSize);
        std::vector<wchar_t> cpuBuffer(cpuBufferSize / sizeof(wchar_t));
        // Derive the byte size back from the actually-allocated buffer rather than reusing
        // the raw registry-reported cpuBufferSize, which may be one wchar_t larger than
        // cpuBuffer.size() * sizeof(wchar_t) due to the truncating division above.
        auto cpuBufferBytes = static_cast<DWORD>(cpuBuffer.size() * sizeof(wchar_t));
        if (sizeStatus == ERROR_SUCCESS && !cpuBuffer.empty() &&
            RegGetValueW(HKEY_LOCAL_MACHINE, cpuKeyPath, cpuValueName, RRF_RT_REG_SZ, nullptr, cpuBuffer.data(), &cpuBufferBytes) ==
                ERROR_SUCCESS)
        {
            m_CpuModel = WinString::wideToUtf8(cpuBuffer.data());

            // Trim leading/trailing whitespace
            while (!m_CpuModel.empty() && m_CpuModel[0] == ' ')
            {
                m_CpuModel.erase(0, 1);
            }
            while (!m_CpuModel.empty() && m_CpuModel.back() == ' ')
            {
                m_CpuModel.pop_back();
            }
        }
    }
    if (m_CpuModel.empty())
    {
        m_CpuModel = "Unknown CPU";
    }

    // The CPU Details facts (#809), read again only when the set of active processors changes
    // (refreshCpuDetailsIfProcessorsChanged())
    m_CpuDetails.details = readCpuDetails(m_Fns, m_GroupFirstCoreIds, m_CpuDetails.ids);

    // NUMA nodes (#3088): read when the calls are there and Windows answers the node count, which it
    // does with one node on a machine without NUMA hardware. Decided once; the nodes are listed in read().
    if (hasNumaFunctions(m_Fns.numa))
    {
        ULONG highestNode = 0;
        m_HasNuma = m_Fns.numa.getNumaHighestNodeNumber(&highestNode) != 0;
    }

    spdlog::debug("WindowsSystemProbe initialized with {} cores, host={}, cpu={}", m_NumCores, m_Hostname, m_CpuModel);
}

SystemCounters WindowsSystemProbe::read()
{
    SystemCounters counters{};
    SubReadTimer timer(m_Fns.now);

    readCpuCounters(counters);
    timer.lap(SUB_READ_CPU);
    refreshCpuDetailsIfProcessorsChanged(counters.cpuPerCore);
    timer.lap(SUB_READ_CPU_DETAILS);
    readMemoryCounters(counters);
    readMemoryCompression(counters);
    readNuma(counters);
    timer.lap(SUB_READ_MEMORY);
    readUptime(counters);
    readStaticInfo(counters);
    timer.lap(SUB_READ_UPTIME);
    readCpuFreq(counters);
    timer.lap(SUB_READ_PDH_FREQ);
    readNetworkCounters(counters);
    timer.lap(SUB_READ_IF_TABLE);

    // Kept for the caller, and a slow sub-read named here: BackgroundSampler's overrun log can only say
    // "system" (#2731)
    m_LastReadTiming = timer.timing();
    if (m_LastReadTiming.slowest >= SLOW_SUB_READ)
    {
        spdlog::debug("WindowsSystemProbe: the {} sub-read took {} ms of a {} ms pass",
                      m_LastReadTiming.slowestSubRead,
                      std::chrono::duration_cast<std::chrono::milliseconds>(m_LastReadTiming.slowest).count(),
                      std::chrono::duration_cast<std::chrono::milliseconds>(m_LastReadTiming.total).count());
    }

    return counters;
}

void WindowsSystemProbe::readCpuCounters(SystemCounters& counters) const
{
    // First, get total CPU via GetSystemTimes (always works)
    FILETIME ftIdle{};
    FILETIME ftKernel{};
    FILETIME ftUser{};

    if (m_Fns.cpu.getSystemTimes(&ftIdle, &ftKernel, &ftUser) == 0)
    {
        spdlog::error("GetSystemTimes failed: {}", GetLastError());
        return;
    }

    // GetSystemTimes returns idle time, kernel time (which includes idle) and user time. The split
    // is processorTimes()', as for each core, so a sample whose idle time exceeds its kernel time
    // reads as no system time rather than wrapping to ~2^64 ticks (#1719).
    counters.cpuTotal =
        processorTimes(Windows::fileTimeTicks(ftKernel), Windows::fileTimeTicks(ftIdle), Windows::fileTimeTicks(ftUser), 0, 0);

    // Now get per-core CPU via NtQuerySystemInformation
    readPerCoreCpuCounters(counters);
}

void WindowsSystemProbe::readPerCoreCpuCounters(SystemCounters& counters) const
{
    // KernelTime includes idle, and DPC/interrupt time are inside kernel time; processorTimes()
    // splits them so CpuCounters::active() counts each tick once (#1032). DpcTime is the
    // closest Windows analogue of Linux softirq.
    const auto toCounters = [](const ProcessorPerformanceInfo& info)
    {
        return processorTimes(largeIntegerToTicks(info.KernelTime),
                              largeIntegerToTicks(info.IdleTime),
                              largeIntegerToTicks(info.UserTime),
                              largeIntegerToTicks(info.DpcTime),
                              largeIntegerToTicks(info.InterruptTime));
    };

    // SystemProcessorPerformanceInformation reports only the calling thread's processor group,
    // so a machine with more than 64 logical processors (several groups) showed one group's
    // cores (#1107). NtQuerySystemInformationEx takes the group as input: query each in turn and
    // append them in group order.
    const WORD groupCount = m_Fns.cpu.getActiveProcessorGroupCount();
    const bool multiGroup = groupCount > 1;
    if (const auto ntQueryEx = m_Fns.nt.ntQuerySystemInformationEx; ntQueryEx != nullptr)
    {
        std::vector<CpuCounters> cores;
        cores.reserve(m_NumCores);
        bool allGroupsRead = groupCount > 0;

        for (WORD group = 0; group < groupCount; ++group)
        {
            if (group >= m_GroupFirstCoreIds.size())
            {
                // A group the boot-time table does not cover has no stable ids; treat the sample
                // as a failed group read rather than number its processors ad hoc.
                allGroupsRead = false;
                break;
            }
            USHORT groupNumber = group;
            std::vector<ProcessorPerformanceInfo> perfInfo(std::max<DWORD>(m_Fns.cpu.getActiveProcessorCount(group), 1));
            ULONG returnLength = 0;
            const NTSTATUS status = queryProcessorPerformance(
                perfInfo,
                returnLength,
                [&](PVOID data, ULONG length, PULONG returned)
                { return ntQueryEx(SystemProcessorPerformanceInformation, &groupNumber, sizeof(groupNumber), data, length, returned); });
            if (status != 0) // STATUS_SUCCESS = 0
            {
                spdlog::debug("NtQuerySystemInformationEx failed for processor group {}: 0x{:08X}", group, status);
                allGroupsRead = false;
                break;
            }
            appendProcessorGroup(
                cores, std::span<const ProcessorPerformanceInfo>(perfInfo), returnLength, m_GroupFirstCoreIds[group], toCounters);
        }

        if (allGroupsRead)
        {
            counters.cpuPerCore = std::move(cores);
            if (multiGroup)
            {
                // Total from the same all-group counters as the per-core grid (#1107).
                counters.cpuTotal = multiGroupTotal(sumCpuCounters(counters.cpuPerCore), m_LastAllGroupTotal);
            }
            spdlog::trace("Read per-core CPU for {} cores in {} processor groups", counters.cpuPerCore.size(), groupCount);
            return;
        }
    }

    if (multiGroup)
    {
        // A group query failed. The one-group fallback below would put the calling thread's group
        // into the slots of group 0 (and whichever came before it), and SystemModel matches cores
        // by position, so failure and recovery samples would compare different CPUs. Report no
        // per-core data this sample, and never a one-group Total: the last all-group one, or a
        // zeroed one before the first complete read (see multiGroupTotal) (#1107).
        counters.cpuTotal = multiGroupTotal(std::nullopt, m_LastAllGroupTotal);
        spdlog::debug("Per-core CPU unavailable this sample: a processor group query failed");
        return;
    }

    // Fallback without NtQuerySystemInformationEx on a single-group machine.
    const auto ntQuery = m_Fns.nt.ntQuerySystemInformation;
    if (ntQuery == nullptr)
    {
        spdlog::warn("NtQuerySystemInformation not available, per-core CPU disabled");
        return;
    }

    std::vector<ProcessorPerformanceInfo> perfInfo(std::max<std::size_t>(m_NumCores, 1));
    ULONG returnLength = 0;
    const NTSTATUS status = queryProcessorPerformance(perfInfo,
                                                      returnLength,
                                                      [&](PVOID data, ULONG length, PULONG returned)
                                                      { return ntQuery(SystemProcessorPerformanceInformation, data, length, returned); });

    if (status != 0) // STATUS_SUCCESS = 0
    {
        // NTSTATUS is a signed integral type; formatting with {:X} prints the underlying bit pattern in hex.
        spdlog::error("NtQuerySystemInformation failed: 0x{:08X}", status);
        return;
    }

    const std::size_t coresReturned =
        appendProcessorGroup(counters.cpuPerCore, std::span<const ProcessorPerformanceInfo>(perfInfo), returnLength, 0, toCounters);
    spdlog::trace("Read per-core CPU for {} cores", coresReturned);
}

void WindowsSystemProbe::readMemoryCounters(SystemCounters& counters) const
{
    MEMORYSTATUSEX memStatus{};
    memStatus.dwLength = sizeof(memStatus);

    if (m_Fns.memory.globalMemoryStatusEx(&memStatus) == 0)
    {
        spdlog::error("GlobalMemoryStatusEx failed: {}", GetLastError());
        return;
    }

    counters.memory.totalBytes = memStatus.ullTotalPhys;
    counters.memory.freeBytes = memStatus.ullAvailPhys;
    counters.memory.availableBytes = memStatus.ullAvailPhys;
    counters.memory.hasAvailableBytes = true;

    // Cached: the system cache, i.e. the standby list plus the system working set (#1027). That is
    // the memory Windows holds as file cache and gives back on demand, the closest analogue of
    // Linux's page cache, and what Task Manager calls "Cached". It is already inside "available",
    // so Used (total - available) is unchanged. GetPerformanceInfo needs no privilege, unlike the
    // per-list breakdown (SystemMemoryListInformation).
    PERFORMANCE_INFORMATION perfInfo{};
    perfInfo.cb = sizeof(perfInfo);
    if (m_Fns.memory.getPerformanceInfo(&perfInfo, sizeof(perfInfo)) != 0)
    {
        counters.memory.cachedBytes = static_cast<uint64_t>(perfInfo.SystemCache) * static_cast<uint64_t>(perfInfo.PageSize);

        // Commit charge, its limit and peak (#1627): the same call, so the Memory chart's value
        // strip costs no extra system call per sample.
        const CommitBytes commit =
            commitFromPerformanceInfo(perfInfo.CommitTotal, perfInfo.CommitLimit, perfInfo.CommitPeak, perfInfo.PageSize);
        counters.memory.commitChargeBytes = commit.chargeBytes;
        counters.memory.commitLimitBytes = commit.limitBytes;
        counters.memory.commitPeakBytes = commit.peakBytes;
        counters.memory.hasCommitCharge = true;
    }

    // Swap: the page files' own sizes (#1026). The commit figures in MEMORYSTATUSEX describe RAM
    // plus page file, and the "free page file" derived from them underflowed whenever the
    // remaining commit was below the available RAM, which pinned swap at ~100 %.
    const SwapBytes swap = readSwap();
    counters.memory.swapTotalBytes = swap.totalBytes;
    counters.memory.swapFreeBytes = swap.freeBytes;
}

void WindowsSystemProbe::readMemoryCompression(SystemCounters& counters)
{
    // The store's size as Task Manager's "In use (Compressed)" gives it: the working set of the process
    // that holds it, from the process snapshot, which needs no handle to that protected process and so no
    // administrator rights (as System Information's Commit & paging reads it, #1516). How much data the
    // store stands for is only in undocumented store statistics, so it is left out.
    //
    // The process sampler takes the whole snapshot every sample, and publishes this process's entry
    // (#5181): its session's list is most of this sampler's cost otherwise (about 0.46 ms of a 0.91 ms
    // read on a 16-thread desktop with 176 processes in session 0). Its reading stands for this sample
    // while it is fresh; a stopped or late process sampler leaves this probe to read it itself.
    const auto now = m_Fns.now();
    const std::optional<std::chrono::steady_clock::time_point> previousRead = std::exchange(m_LastCompressionRead, now);
    if (m_Fns.memoryCompression != nullptr && previousRead.has_value())
    {
        if (const std::optional<Windows::MemoryCompressionReading> reading = m_Fns.memoryCompression->read();
            reading.has_value() && Windows::isFreshMemoryCompressionReading(
                                       *reading, now, *previousRead, Domain::Sampling::MEMORY_COMPRESSION_SHARED_MAX_AGE_INTERVALS))
        {
            counters.memory.hasMemoryCompression = reading->present;
            counters.memory.memoryCompressionBytes = reading->present ? reading->workingSet : 0;
            // The buffer the probe's own read grew, hundreds of KB, goes once the reading has stood in for a while
            if (++m_FreshCompressionReadings >= Domain::Sampling::MEMORY_COMPRESSION_FRESH_READS_BEFORE_FREE &&
                m_ProcessSnapshot.capacity() != 0)
            {
                std::vector<std::byte>().swap(m_ProcessSnapshot);
            }
            return;
        }
    }
    m_FreshCompressionReadings = 0;
    readOwnMemoryCompression(counters, now);
}

void WindowsSystemProbe::readOwnMemoryCompression(SystemCounters& counters, std::chrono::steady_clock::time_point now)
{
    // The whole snapshot is every process and thread, about 2-5 ms of kernel time, which doubled this
    // sampler's cost (#3483). A handle for a per-process query (ProcessVmCounters) is refused without
    // administrator rights, even PROCESS_QUERY_LIMITED_INFORMATION, so the whole snapshot finds the
    // process once, and each sample lists only its session (session 0, the services') for that id.
    if (m_MemoryCompression.has_value() && !m_SessionProcessQueryFails)
    {
        const std::optional<std::size_t> written =
            WindowsCommitPaging::querySessionProcessesInto(m_Fns.nt.ntQuerySystemInformation,
                                                           m_MemoryCompression->sessionId,
                                                           m_ProcessSnapshot,
                                                           WindowsCommitPaging::PROCESS_INFORMATION_INITIAL_BYTES);
        if (written.has_value())
        {
            if (const std::optional<WindowsCommitPaging::MemoryCompressionProcess> process =
                    WindowsCommitPaging::findMemoryCompressionProcess(std::span<const std::byte>(m_ProcessSnapshot.data(), *written),
                                                                      m_MemoryCompression->processId);
                process.has_value())
            {
                counters.memory.hasMemoryCompression = true;
                counters.memory.memoryCompressionBytes = process->workingSet;
                return;
            }
            // Gone (compression turned off, or the process restarted): search again now
        }
        else
        {
            m_SessionProcessQueryFails = true;
            spdlog::debug("WindowsSystemProbe: SystemSessionProcessInformation failed; compressed memory is read from the whole "
                          "process snapshot each sample");
        }
        m_MemoryCompression.reset();
        m_NextMemoryCompressionSearch = {};
    }
    // A known process is still searched for each sample when the session list can't be read, so the
    // value keeps the refresh interval
    if (m_MemoryCompression.has_value() || now >= m_NextMemoryCompressionSearch)
    {
        m_MemoryCompression.reset();
        searchMemoryCompression(counters, now);
    }
}

void WindowsSystemProbe::searchMemoryCompression(SystemCounters& counters, std::chrono::steady_clock::time_point now)
{
    const std::optional<std::size_t> written =
        WindowsCommitPaging::querySystemInformationInto(m_Fns.nt.ntQuerySystemInformation,
                                                        WindowsCommitPaging::SYSTEM_PROCESS_INFORMATION_CLASS,
                                                        m_ProcessSnapshot,
                                                        WindowsCommitPaging::PROCESS_INFORMATION_INITIAL_BYTES);
    std::optional<WindowsCommitPaging::MemoryCompressionProcess> process;
    if (written.has_value())
    {
        process = WindowsCommitPaging::findMemoryCompressionProcess(std::span<const std::byte>(m_ProcessSnapshot.data(), *written));
    }
    if (!process.has_value())
    {
        // Off, or the query failed: look again after the search interval, so compression turned on is
        // still noticed without a whole snapshot every sample
        m_NextMemoryCompressionSearch = now + std::chrono::seconds(Domain::Sampling::MEMORY_COMPRESSION_SEARCH_INTERVAL_SECONDS);
        return;
    }
    counters.memory.hasMemoryCompression = true;
    counters.memory.memoryCompressionBytes = process->workingSet;
    m_MemoryCompression = MemoryCompressionTarget{.processId = process->processId, .sessionId = process->sessionId};
}

SwapBytes WindowsSystemProbe::readSwap() const
{
    const auto ntQuerySystemInformation = m_Fns.nt.ntQuerySystemInformation;
    if (ntQuerySystemInformation == nullptr)
    {
        return {};
    }

    SYSTEM_INFO sysInfo{};
    m_Fns.cpu.getSystemInfo(&sysInfo);

    // One entry is 32 bytes plus its file name; 4 KiB holds dozens of page files. Grow once if the
    // OS says it needs more.
    std::vector<std::byte> buffer(4096);
    ULONG returnLength = 0;
    NTSTATUS status =
        ntQuerySystemInformation(SystemPageFileInformationClass, buffer.data(), static_cast<ULONG>(buffer.size()), &returnLength);
    if (status == STATUS_INFO_LENGTH_MISMATCH_VALUE && returnLength > buffer.size())
    {
        buffer.resize(returnLength);
        status = ntQuerySystemInformation(SystemPageFileInformationClass, buffer.data(), static_cast<ULONG>(buffer.size()), &returnLength);
    }
    if (status < 0)
    {
        spdlog::debug("NtQuerySystemInformation(SystemPageFileInformation) failed: 0x{:x}", static_cast<unsigned long>(status));
        return {};
    }

    const std::size_t used = std::min<std::size_t>(returnLength, buffer.size());
    const auto totals = sumPageFiles(std::span<const std::byte>(buffer.data(), used));
    // No page file at all is a valid answer: swap is then zero, as it should read.
    return totals.has_value() ? swapFromPageFiles(*totals, sysInfo.dwPageSize) : SwapBytes{};
}

void WindowsSystemProbe::readNuma(SystemCounters& counters)
{
    if (!m_HasNuma)
    {
        return;
    }
    const auto now = m_Fns.now();
    if (!m_NumaScanned || now - m_NumaScannedAt >= std::chrono::seconds(Domain::Sampling::NUMA_RESCAN_INTERVAL_SECONDS))
    {
        // A listing that fails (no node count) is empty until the next one, as Linux's is.
        m_NumaLayout = readNumaLayout(m_Fns.numa, m_GroupFirstCoreIds);
        m_NumaScannedAt = now;
        m_NumaScanned = true;
    }
    counters.numaNodes.reserve(m_NumaLayout.size());
    for (const NumaNode& listed : m_NumaLayout)
    {
        const std::optional<std::uint64_t> available = numaAvailableBytes(m_Fns.numa, static_cast<USHORT>(listed.id));
        if (!available.has_value())
        {
            continue; // Gone since the listing (hot-remove), as Linux leaves out a node whose meminfo won't read
        }
        // Windows reports no per-node total (hasNumaNodeTotals is false): memTotalBytes stays 0.
        NumaNode& node = counters.numaNodes.emplace_back(listed);
        node.memFreeBytes = *available;
    }
}

void WindowsSystemProbe::readUptime(SystemCounters& counters)
{
    // GetTickCount64 returns milliseconds since system start
    const uint64_t uptimeMs = GetTickCount64();
    counters.uptimeSeconds = uptimeMs / 1000;

    // Calculate boot timestamp
    const auto now = std::chrono::system_clock::now();
    const auto nowEpoch = std::chrono::duration_cast<std::chrono::seconds>(now.time_since_epoch()).count();
    const uint64_t nowEpochSeconds = toU64NonNegative(nowEpoch);
    counters.bootTimestamp = (nowEpochSeconds > counters.uptimeSeconds) ? (nowEpochSeconds - counters.uptimeSeconds) : 0ULL;
}

void WindowsSystemProbe::readStaticInfo(SystemCounters& counters) const
{
    counters.hostname = m_Hostname;
    counters.cpuModel = m_CpuModel;
    counters.cpuCoreCount = m_NumCores;
    counters.cpuDetails = m_CpuDetails.details;
}

void WindowsSystemProbe::refreshCpuDetailsIfProcessorsChanged(std::span<const CpuCounters> perCore)
{
    const auto sampledIds = perCore | std::views::transform(&CpuCounters::coreId);
    if (CpuTopology::cpuDetailsNeedRead(m_CpuDetails, sampledIds))
    {
        // Rare: only after the set of active processors changes (a hot-add), never every sample
        std::vector<std::size_t> describedIds;
        CpuDetails fresh = readCpuDetails(m_Fns, m_GroupFirstCoreIds, describedIds);
        (void) CpuTopology::commitIfConsistent(sampledIds, std::move(describedIds), std::move(fresh), m_CpuDetails);
    }
    // cpuCoreCount and the fallback per-core buffer follow the processors actually sampled, so
    // cpuPerCore.size() keeps matching cpuCoreCount after a hot-add. A failed read (none) keeps both.
    if (!perCore.empty())
    {
        m_NumCores = perCore.size();
    }
}

void WindowsSystemProbe::readCpuFreq(SystemCounters& counters)
{
    // The current clock, as Linux reports it under the same hasCpuFreq: the base clock scaled by
    // "% Processor Performance" (#1184). The base clock alone until PDH has a rate, or without PDH.
    std::optional<double> performancePercent;
    if (m_OpenProcessorPerformance != nullptr)
    {
        // A deferred counter is opened on the second read, so the first, the system sampler's seed,
        // never waits on PDH's first-use load (#3154). The opening collection only primes the rate,
        // so this read reports the base clock too, and the next one the current clock.
        if (m_FirstReadDone)
        {
            const ProcessorPerformanceOpener openCounter = std::exchange(m_OpenProcessorPerformance, nullptr);
            m_ProcessorPerformance = openCounter();
        }
    }
    else if (m_ProcessorPerformance != nullptr)
    {
        performancePercent = m_ProcessorPerformance->read();
    }
    m_FirstReadDone = true;
    counters.cpuFreqMHz = currentCpuFrequencyMHz(m_BaseCpuMHz, performancePercent);
    // Load average is not available on Windows (leave at 0)
}

SystemCapabilities WindowsSystemProbe::capabilities() const
{
    return SystemCapabilities{
        .hasPerCoreCpu = true, // Via NtQuerySystemInformation
        .hasMemoryAvailable = true,
        .hasSwap = true,
        .hasCommitCharge = true, // GetPerformanceInfo's CommitTotal/CommitLimit/CommitPeak (#1627)
        .hasUptime = true,
        .hasIoWait = false,                    // Windows doesn't expose iowait
        .hasSteal = false,                     // Windows doesn't expose steal time
        .hasLoadAvg = false,                   // Windows doesn't have load average
        .hasNumaNodes = m_HasNuma,             // GetNumaNodeProcessorMask2 and GetNumaAvailableMemoryNodeEx (#3088)
        .hasNumaNodeTotals = false,            // Windows reports each node's available memory, not its size
        .hasCpuFreq = true,                    // Current clock: rated base x % Processor Performance (#1184, #1530)
        .hasNetworkCounters = true,            // Via GetIfEntry2 (64-bit counters, Unicode names)
        .hasVirtualizationInfo = true,         // Firmware/SLAT/hypervisor status (#809)
        .hasVirtualizationSecurityInfo = true, // VBS and memory integrity (#809)
    };
}

long WindowsSystemProbe::ticksPerSecond() const
{
    // Windows FILETIME uses 100-nanosecond intervals
    return 10'000'000L;
}

// isCountedNetworkRow() spells the ifType values out to stay <windows.h>-free (#1257).
static_assert(IF_TYPE_WWAN_GSM == IF_TYPE_WWANPP);
static_assert(IF_TYPE_WWAN_CDMA == IF_TYPE_WWANPP2);
// As are isNotPresentNetworkRow()'s and isHardwareNetworkRow()'s (#1284).
static_assert(NDIS_PHYSICAL_MEDIUM_BLUETOOTH == NdisPhysicalMediumBluetooth);
static_assert(IF_OPER_STATUS_UP == IfOperStatusUp);
static_assert(IF_OPER_STATUS_NOT_PRESENT == IfOperStatusNotPresent);
// And networkRowKind()'s (#2568).
static_assert(IF_TYPE_ETHERNET == IF_TYPE_ETHERNET_CSMACD);
static_assert(IF_TYPE_PPP_LINK == IF_TYPE_PPP);
static_assert(IF_TYPE_LOOPBACK == IF_TYPE_SOFTWARE_LOOPBACK);
static_assert(IF_TYPE_VIRTUAL == IF_TYPE_PROP_VIRTUAL);
static_assert(IF_TYPE_WIFI == IF_TYPE_IEEE80211);
static_assert(IF_TYPE_TUNNEL_LINK == IF_TYPE_TUNNEL);
static_assert(NDIS_PHYSICAL_MEDIUM_WIRELESS_LAN == NdisPhysicalMediumWirelessLan);
static_assert(NDIS_PHYSICAL_MEDIUM_WIRELESS_WAN == NdisPhysicalMediumWirelessWan);
static_assert(NDIS_PHYSICAL_MEDIUM_NATIVE_802_11 == NdisPhysicalMediumNative802_11);

namespace
{
// GetIfTable2Ex with its level as the integer it is. netioapi.h declares MibIfTableNormalWithoutStatistics
// only from NTDDI_WIN10_RS2 on, above this build's NTDDI_VERSION, though TaskSmack needs Windows 10 1903,
// and casting 2 to the SDK's two-value enum isn't a constant expression.
using GetIfTable2ExFn = DWORD(WINAPI*)(ULONG, MIB_IF_TABLE2**);
constexpr ULONG MIB_IF_TABLE_NORMAL_WITHOUT_STATISTICS = 2; // MibIfTableNormalWithoutStatistics

// The interface list without the counters (#3713). GetIfTable2 is GetIfTable2Ex(MibIfTableNormal), whose
// statistics request made a context switch per NDIS filter-module row (23 a call on a machine with 46
// rows, 23 of them filters); this makes none. The rows, their LUIDs, types, flags and statuses are the
// same. Without the export (not on a supported Windows), it's GetIfTable2.
DWORD WINAPI getIfTableWithoutStatistics(MIB_IF_TABLE2** table)
{
    static const auto getIfTable2Ex = Windows::getProcAddress<GetIfTable2ExFn>(GetModuleHandleW(L"iphlpapi.dll"), "GetIfTable2Ex");
    if (getIfTable2Ex == nullptr)
    {
        return GetIfTable2(table);
    }
    return getIfTable2Ex(MIB_IF_TABLE_NORMAL_WITHOUT_STATISTICS, table);
}

// The Network class's per-interface keys: <class>\{interface GUID}\Connection holds PnPInstanceId,
// the device instance id of the adapter behind the interface (#1284).
constexpr const wchar_t* NETWORK_CLASS_KEY = L"SYSTEM\\CurrentControlSet\\Control\\Network\\{4D36E972-E325-11CE-BFC1-08002BE10318}\\";
constexpr const wchar_t* PNP_INSTANCE_ID_VALUE = L"PnPInstanceId";

// The adapter's PnP device instance id from the registry, or empty when the interface has none
// (Teredo, 6to4) or it cannot be read.
[[nodiscard]] std::wstring readAdapterDeviceInstanceId(const GUID& interfaceGuid)
{
    const std::wstring keyPath =
        std::wstring(NETWORK_CLASS_KEY) + WinString::utf8ToWide(Windows::guidText(interfaceGuid)) + L"\\Connection";
    DWORD bytes = 0;
    if (RegGetValueW(HKEY_LOCAL_MACHINE, keyPath.c_str(), PNP_INSTANCE_ID_VALUE, RRF_RT_REG_SZ, nullptr, nullptr, &bytes) !=
            ERROR_SUCCESS ||
        bytes < sizeof(wchar_t))
    {
        return {};
    }
    std::wstring id(bytes / sizeof(wchar_t), L'\0');
    if (RegGetValueW(HKEY_LOCAL_MACHINE, keyPath.c_str(), PNP_INSTANCE_ID_VALUE, RRF_RT_REG_SZ, nullptr, id.data(), &bytes) !=
        ERROR_SUCCESS)
    {
        return {};
    }
    id.resize(std::wcslen(id.c_str())); // Drop the terminator RegGetValueW wrote
    return id;
}

// Whether the device with this instance id is present: CM_LOCATE_DEVNODE_NORMAL finds only a device
// node that is in the system (started, disabled or failed); a removed device's is not found.
[[nodiscard]] DevicePresence devicePresence(const std::wstring& deviceInstanceId)
{
    if (deviceInstanceId.empty())
    {
        return DevicePresence::Unknown;
    }
    std::wstring id = deviceInstanceId; // CM_Locate_DevNodeW takes a non-const id
    DEVINST devNode = 0;
    switch (CM_Locate_DevNodeW(&devNode, id.data(), CM_LOCATE_DEVNODE_NORMAL))
    {
    case CR_SUCCESS:
        return DevicePresence::Present;
    case CR_NO_SUCH_DEVNODE:
        return DevicePresence::Absent;
    default:
        return DevicePresence::Unknown;
    }
}

// How long an empty device-id read waits before the registry is asked again (#1369 review), and how
// long a device's presence is trusted with no change in the interface table (#2731): the backstop.
constexpr std::chrono::seconds ADAPTER_DEVICE_CACHE_TTL{Domain::Sampling::NETWORK_ADAPTER_DEVICE_CACHE_TTL_SECONDS};
// How often the interfaces are listed again, so an added one is found (#3713)
constexpr std::chrono::seconds NETWORK_INTERFACE_RESCAN_INTERVAL{Domain::Sampling::NETWORK_INTERFACE_RESCAN_INTERVAL_SECONDS};
} // namespace

WindowsSystemProbe::AdapterDevice&
WindowsSystemProbe::adapterDevice(std::uint64_t interfaceLuid, const GUID& interfaceGuid, std::chrono::steady_clock::time_point now)
{
    std::array<std::uint64_t, 2> guidHalves{};
    static_assert(sizeof(guidHalves) == sizeof(GUID));
    std::memcpy(guidHalves.data(), &interfaceGuid, sizeof(GUID));
    AdapterDevice& entry = m_AdapterDevices[interfaceLuid];
    // Windows can give a freed LUID to a later interface: a different GUID is a different adapter,
    // whose id is read afresh rather than inherited (#1369 review).
    if (entry.guidLow != guidHalves[0] || entry.guidHigh != guidHalves[1])
    {
        entry = {};
        entry.guidLow = guidHalves[0];
        entry.guidHigh = guidHalves[1];
    }
    // A found id is kept for good (an interface's adapter never changes); an empty read is not taken
    // as final -- the value may not be written yet, or the read failed -- and is retried after
    // ADAPTER_DEVICE_CACHE_TTL, so a phantom adapter first seen too early is still recognised later
    // rather than listed until restart. The presence was that of the old id: looked up again.
    if (entry.id.empty() && now >= entry.retryAt)
    {
        entry.id = m_Fns.network.readAdapterDeviceInstanceId(interfaceGuid);
        entry.retryAt = now + ADAPTER_DEVICE_CACHE_TTL;
        entry.presenceKnown = false;
    }
    return entry;
}

DevicePresence
WindowsSystemProbe::adapterDevicePresence(std::uint64_t interfaceLuid, const GUID& interfaceGuid, std::chrono::steady_clock::time_point now)
{
    AdapterDevice& entry = adapterDevice(interfaceLuid, interfaceGuid, now);
    // CM_Locate_DevNodeW is a PnP call, and a machine with Hyper-V or WSL has several down vEthernet
    // rows, so asking for every one on every pass stalled the pass during network-stack churn (#2731).
    // The answer is kept until the interface table changes (readNetworkCounters() drops every entry's),
    // the id is read again, or the backstop runs out.
    if (!entry.presenceKnown || now >= entry.presenceExpiresAt)
    {
        entry.presence = m_Fns.network.devicePresence(entry.id);
        entry.presenceKnown = true;
        entry.presenceExpiresAt = now + ADAPTER_DEVICE_CACHE_TTL;
    }
    return entry.presence;
}

bool WindowsSystemProbe::listNetworkInterfaces(std::chrono::steady_clock::time_point now)
{
    // GetIfTable2Ex allocates the table; it is freed with FreeMibTable.
    MIB_IF_TABLE2* rawTable = nullptr;
    const DWORD status = m_Fns.network.getIfTableWithoutStatistics(&rawTable);
    if (status != NO_ERROR || rawTable == nullptr)
    {
        spdlog::warn("GetIfTable2Ex failed: {}", status);
        m_CountedInterfaces.clear();
        m_InterfacesListed = false;
        return false;
    }
    // Owned from here, so an exception thrown while the rows are read still frees it; the sampler
    // catches and carries on, so a raw pointer leaked a table on every failed sample (#1369 review).
    const auto freeTable = [freeMibTable = m_Fns.network.freeMibTable](MIB_IF_TABLE2* t) noexcept
    {
        freeMibTable(t);
    };
    const std::unique_ptr<MIB_IF_TABLE2, decltype(freeTable)> table(rawTable, freeTable);

    // An interface added or gone, or one whose status changed, is a PnP or link event after which a
    // down interface's device may be gone or back: every cached presence is looked up again (#2731).
    m_InterfaceKeysScratch.clear();
    m_CountedInterfaces.clear();
    for (ULONG i = 0; i < table->NumEntries; ++i)
    {
        const MIB_IF_ROW2& row = table->Table[i];
        const NetworkInterfaceKey key{.luid = row.InterfaceLuid.Value, .operStatus = static_cast<std::uint32_t>(row.OperStatus)};
        m_InterfaceKeysScratch.push_back(key);
        // Loopback, non-network types and NDIS filter-module rows are not interfaces of their own
        // (#1030); see isCountedNetworkRow(). Their counters aren't read at all (#3713).
        if (isCountedNetworkRow(row.Type, row.InterfaceAndOperStatusFlags.FilterInterface != 0))
        {
            m_CountedInterfaces.push_back(key);
        }
    }
    if (networkInterfacesChanged(m_InterfaceKeysScratch, m_InterfaceKeys))
    {
        for (AdapterDevice& device : m_AdapterDevices | std::views::values)
        {
            device.presenceKnown = false;
        }
    }
    m_InterfacesListedAt = now;
    m_InterfacesListed = true;
    return true;
}

bool WindowsSystemProbe::readCountedInterfaceRows()
{
    bool current = true;
    m_InterfaceRows.resize(m_CountedInterfaces.size());
    for (std::size_t i = 0; i < m_CountedInterfaces.size(); ++i)
    {
        // GetIfEntry2 finds the interface by its LUID and fills in the rest: the same row, at the same
        // level (MibIfEntryNormal), as GetIfTable2 gave.
        MIB_IF_ROW2& row = m_InterfaceRows[i];
        row = MIB_IF_ROW2{}; // NOLINT(bugprone-invalid-enum-default-initialization) - zeroed, as GetIfEntry2 expects
        row.InterfaceLuid.Value = m_CountedInterfaces[i].luid;
        if (m_Fns.network.getIfEntry2(&row) != NO_ERROR)
        {
            row.InterfaceLuid.Value = 0; // Gone since the listing (ERROR_FILE_NOT_FOUND), or unreadable
            current = false;
        }
        else if (static_cast<std::uint32_t>(row.OperStatus) != m_CountedInterfaces[i].operStatus)
        {
            current = false;
        }
    }
    return current;
}

void WindowsSystemProbe::readNetworkCounters(SystemCounters& counters)
{
    // The interfaces are listed without their counters, and only the counted ones' rows are read
    // (#3713): the counters GetIfTable2 asked for on every row cost a context switch per NDIS filter
    // row, which the probe skips. Listing an added interface waits for the rescan, as a GPU's or a NUMA
    // node's does; one gone or a changed status is seen in the pass it happens, which lists again.
    const auto now = m_Fns.now();
    bool listedThisPass = false;
    if (!m_InterfacesListed || now - m_InterfacesListedAt >= NETWORK_INTERFACE_RESCAN_INTERVAL)
    {
        if (!listNetworkInterfaces(now))
        {
            return;
        }
        listedThisPass = true;
    }
    if (!readCountedInterfaceRows() && !listedThisPass)
    {
        if (!listNetworkInterfaces(now))
        {
            return;
        }
        // An interface that goes between this listing and its read is skipped this pass, and the next
        // pass lists again.
        (void) readCountedInterfaceRows();
    }

    for (const MIB_IF_ROW2& row : m_InterfaceRows)
    {
        if (row.InterfaceLuid.Value == 0)
        {
            continue; // Its read failed
        }
        // Adapters removed from the system stay listed; they carry nothing (#1284). A down row's
        // device is looked up: down alone doesn't mean removed.
        const DevicePresence presence = needsDevicePresence(row.OperStatus)
                                          ? adapterDevicePresence(row.InterfaceLuid.Value, row.InterfaceGuid, now)
                                          : DevicePresence::Unknown;
        if (isNotPresentNetworkRow(row.OperStatus, presence))
        {
            continue;
        }
        // 64-bit byte counters - no more 32-bit overflow issues
        const uint64_t rxBytes = row.InOctets;
        const uint64_t txBytes = row.OutOctets;

        // Store per-interface data
        SystemCounters::InterfaceCounters ifaceCounters;

        // MIB_IF_ROW2 provides proper Unicode strings:
        // - Alias: friendly name (e.g., "Wi-Fi", "Ethernet")
        // - Description: full adapter description (e.g., "Intel(R) Wi-Fi 6 AX201 160MHz")
        // Fallback chain for name: Alias -> Description -> Interface index
        const std::string alias = WinString::wideToUtf8(row.Alias);
        const std::string description = WinString::wideToUtf8(row.Description);

        if (!alias.empty())
        {
            ifaceCounters.name = alias;
        }
        else if (!description.empty())
        {
            ifaceCounters.name = description;
        }
        else
        {
            ifaceCounters.name = std::format("Interface {}", row.InterfaceIndex);
        }

        // Display name: prefer Description, fall back to name
        ifaceCounters.displayName = description.empty() ? ifaceCounters.name : description;

        ifaceCounters.rxBytes = rxBytes;
        ifaceCounters.txBytes = txBytes;

        // IF_OPER_STATUS enum - IfOperStatusUp (1) means interface is operational
        ifaceCounters.isUp = (row.OperStatus == IfOperStatusUp);

        // A software interface -- VPN tunnel, Hyper-V/WSL vEthernet, WAN Miniport -- carries traffic
        // that also crosses a hardware adapter, so the Total leaves it out (#1257, see
        // sumCountedInterfaces()). A Bluetooth PAN link is hardware although its flag is clear (#1284).
        const bool hardware =
            isHardwareNetworkRow(row.InterfaceAndOperStatusFlags.HardwareInterface != 0, row.Type, row.PhysicalMediumType);
        ifaceCounters.isVirtual = !hardware;
        ifaceCounters.isVirtualKnown = true;                                   // Every MIB_IF_ROW2 carries the flag (#1260)
        ifaceCounters.kind = networkRowKind(row.Type, row.PhysicalMediumType); // The Type icon's link kind (#2568)

        // 64-bit link speeds in bits/sec - convert to Mbps
        // Use transmit speed (receive speed may differ on asymmetric links)
        // Windows uses 0 or ULONG64_MAX to indicate unknown speed
        constexpr uint64_t WINDOWS_UNKNOWN_LINK_SPEED = std::numeric_limits<uint64_t>::max();
        if (row.TransmitLinkSpeed == 0 || row.TransmitLinkSpeed == WINDOWS_UNKNOWN_LINK_SPEED)
        {
            ifaceCounters.linkSpeedMbps = 0;
        }
        else
        {
            ifaceCounters.linkSpeedMbps = row.TransmitLinkSpeed / 1'000'000ULL;
        }

        counters.networkInterfaces.push_back(std::move(ifaceCounters));
    }

    // Hardware interfaces only, unless there are none -- as on Linux and in SystemModel (#1257).
    const NetworkTotals totals = sumCountedInterfaces(counters.networkInterfaces);
    counters.netRxBytes = totals.rxBytes;
    counters.netTxBytes = totals.txBytes;
}

} // namespace Platform
