/// @file test_WindowsSystemProbeSeams.cpp
/// @brief WindowsSystemProbe against fake Win32/NT calls (#1719): each CPU, memory, page-file and
/// topology query failing on its own, the per-core fallbacks, several processor groups and a
/// processor going on- or offline, none of which the real APIs can be made to show; and read()'s
/// sub-read timing (#2731) on a fake clock the fakes advance. The fakes are side-effect free; the
/// probe's own hostname, registry, power and network reads stay real (the network is faked in
/// test_WindowsSystemProbeNetwork.cpp).

#include "Domain/SamplingConfig.h"
#include "Platform/CpuAffinity.h"
#include "Platform/CpuDetails.h"
#include "Platform/SystemTypes.h"
#include "Platform/Windows/ProcessorPerformanceCounter.h" // IWYU pragma: keep (destroys the null counter)
#include "Platform/Windows/WindowsCommitPaging.h"
#include "Platform/Windows/WindowsMemoryCompressionSlot.h"
#include "Platform/Windows/WindowsProcessSnapshotSize.h"
#include "Platform/Windows/WindowsSystemProbe.h"
#include "Platform/Windows/WindowsSystemProbeMath.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <iterator>
#include <memory>
#include <optional>
#include <span>
#include <stop_token>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

// clang-format off
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <psapi.h>
// clang-format on

// NOLINTBEGIN(misc-include-cleaner,cppcoreguidelines-pro-type-union-access,readability-non-const-parameter)
// Win32 types; the fakes fill OS-defined layouts (unions) and keep the exact Win32 signatures.
namespace Platform
{
namespace
{

constexpr LONG STATUS_ACCESS_DENIED_NT = static_cast<LONG>(0xC0000022L);
constexpr LONG STATUS_INFO_LENGTH_MISMATCH_NT = static_cast<LONG>(0xC0000004L);
constexpr LONG STATUS_BUFFER_TOO_SMALL_NT = static_cast<LONG>(0xC0000023L);
constexpr ULONG PROCESSOR_PERFORMANCE_CLASS = 8;
constexpr ULONG PAGE_FILE_CLASS = 18;
constexpr ULONG HYPERVISOR_CLASS = 91; // ARM64's hypervisor read (#2377); x64 asks CPUID instead
constexpr ULONG CODE_INTEGRITY_CLASS = 103;
constexpr ULONG ISOLATED_USER_MODE_CLASS = 165;
constexpr DWORD PAGE_SIZE = 4096;

/// SYSTEM_PROCESSOR_PERFORMANCE_INFORMATION as the probe reads it.
struct PerfEntry
{
    LARGE_INTEGER idle;
    LARGE_INTEGER kernel;
    LARGE_INTEGER user;
    LARGE_INTEGER dpc;
    LARGE_INTEGER interrupt;
    ULONG interruptCount;
};

/// One NUMA node as the NUMA fakes report it (#3088): its processor masks (none: CPU-less, or a gap
/// between node numbers) and its available memory (nullopt: GetNumaAvailableMemoryNodeEx fails).
struct FakeNumaNode
{
    std::vector<GROUP_AFFINITY> masks;
    std::optional<ULONGLONG> available;
};

[[nodiscard]] GROUP_AFFINITY groupMask(WORD group, KAFFINITY mask)
{
    GROUP_AFFINITY affinity{};
    affinity.Group = group;
    affinity.Mask = mask;
    return affinity;
}

/// What every fake returns. Each processor group holds `activePerGroup[g]` processors, numbered
/// from that group's first id (the sum of the earlier groups' maxima).
struct FakeSystem // NOLINT(clang-analyzer-optin.performance.Padding)
{
    // GetSystemTimes, in 100 ns ticks
    bool failSystemTimes = false;
    std::uint64_t idle = 1'000;
    std::uint64_t kernel = 3'000; // Includes idle
    std::uint64_t user = 500;
    // Processor groups
    std::vector<DWORD> maxPerGroup{4};
    std::vector<DWORD> activePerGroup{4};
    WORD activeGroups = 1;
    // Per-core queries
    bool exAvailable = true;
    bool ntAvailable = true;
    int failExGroup = -1; // The group whose NtQuerySystemInformationEx fails; -1 = none
    bool failNtPerCore = false;
    DWORD extraCoresOnQuery = 0;    // Processors that appear between sizing and the query
    LONGLONG negativeIdleCore = -1; // A core whose IdleTime reads negative; -1 = none
    bool failAllGroupsCount = false;
    int exCalls = 0;
    int ntPerCoreCalls = 0;
    // Topology: the logical processors (group 0) it describes, one per core
    bool failTopologySizing = false;
    bool failTopologyRead = false;
    std::vector<std::size_t> topologyIds{0, 1, 2, 3};
    int topologyReads = 0;
    // Virtualization
    bool failCodeIntegrity = false;
    bool failIsolatedUserMode = false;
    ULONG codeIntegrityOptions = CODE_INTEGRITY_OPTION_HVCI_KMCI_ENABLED;
    // Where the last SystemHypervisorInformation and SystemIsolatedUserModeInformation queries were
    // told to write; 0 = not queried. Each structure holds a ULONGLONG the kernel checks alignment for (#2746).
    std::uintptr_t hypervisorBuffer = 0;
    std::uintptr_t isolatedUserModeBuffer = 0;
    // Memory
    bool failMemoryStatus = false;
    bool failPerformanceInfo = false;
    bool failPageFile = false;
    bool pageFileMismatchFirst = false;
    bool noPageFile = false;
    // The process list (#3363): whether it answers, the Memory Compression process's working set in it
    // (0 = no such process: compression is off), whether it first says the probe's buffer is too small,
    // and how many times it was asked
    bool processListAnswers = true;
    std::uint64_t compressionWorkingSet = 0;
    bool processListMismatchFirst = false;
    int processListQueries = 0;
    // The Memory Compression process's id and session (#3483), and one session's list
    // (SystemSessionProcessInformation): whether it answers, how many times it was asked and for which
    // session last
    std::uint64_t compressionProcessId = 3808;
    ULONG compressionSessionId = 0;
    bool sessionListAnswers = true;
    bool sessionListTooSmallAnswersBufferTooSmall = false;
    int sessionListQueries = 0;
    ULONG lastSessionQueried = 0xFFFFFFFF;
    ULONG lastSessionBufferBytes = 0; // The buffer size the last session list request named (#5181)
    // NUMA (#3088): the nodes by number (GetNumaHighestNodeNumber is the last one's), whether
    // GetNumaNodeProcessorMask2 is there and whether the node count answers, and how many times the
    // processor masks and the memory were asked for. By default one node holding every processor.
    std::vector<FakeNumaNode> numaNodes{FakeNumaNode{.masks = {groupMask(0, 0xF)}, .available = 6ULL << 30U}};
    bool numaMask2Available = true;
    bool failNumaHighest = false;
    int numaMaskCalls = 0;
    int numaMemoryCalls = 0;
    // How far the fakes below advance the probe's clock (#2731), in place of the real calls' time
    std::chrono::milliseconds systemTimesTake{0};
    std::chrono::milliseconds memoryStatusTake{0};
};

FakeSystem& fake()
{
    static FakeSystem state;
    return state;
}

/// The probe's clock (#2731). Apart from FakeSystem so reading it cannot throw.
std::chrono::steady_clock::time_point& fakeClock() noexcept
{
    static std::chrono::steady_clock::time_point now;
    return now;
}

std::chrono::steady_clock::time_point fakeNow() noexcept
{
    return fakeClock();
}

void setFileTime(FILETIME& ft, std::uint64_t ticks)
{
    ULARGE_INTEGER value{};
    value.QuadPart = ticks;
    ft.dwLowDateTime = value.LowPart;
    ft.dwHighDateTime = value.HighPart;
}

BOOL WINAPI fakeGetSystemTimes(PFILETIME idle, PFILETIME kernel, PFILETIME user)
{
    fakeClock() += fake().systemTimesTake;
    if (fake().failSystemTimes)
    {
        SetLastError(ERROR_ACCESS_DENIED);
        return FALSE;
    }
    setFileTime(*idle, fake().idle);
    setFileTime(*kernel, fake().kernel);
    setFileTime(*user, fake().user);
    return TRUE;
}

WORD WINAPI fakeGetActiveProcessorGroupCount()
{
    return fake().activeGroups;
}

DWORD allActiveProcessors()
{
    DWORD total = 0;
    for (const DWORD count : fake().activePerGroup)
    {
        total += count;
    }
    return total;
}

DWORD WINAPI fakeGetActiveProcessorCount(WORD group)
{
    const auto& active = fake().activePerGroup;
    if (group == ALL_PROCESSOR_GROUPS)
    {
        return fake().failAllGroupsCount ? 0 : allActiveProcessors();
    }
    return group < active.size() ? active[group] : 0;
}

WORD WINAPI fakeGetMaximumProcessorGroupCount()
{
    return static_cast<WORD>(fake().maxPerGroup.size());
}

DWORD WINAPI fakeGetMaximumProcessorCount(WORD group)
{
    return group < fake().maxPerGroup.size() ? fake().maxPerGroup[group] : 0;
}

void WINAPI fakeGetSystemInfo(LPSYSTEM_INFO info)
{
    *info = SYSTEM_INFO{};
    info->dwPageSize = PAGE_SIZE;
    info->dwNumberOfProcessors = allActiveProcessors();
}

BOOL WINAPI fakeGetLogicalProcessorInformationEx(LOGICAL_PROCESSOR_RELATIONSHIP /*relation*/,
                                                 PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX buffer,
                                                 PDWORD length)
{
    auto& f = fake();
    // One package, one core per described processor, one 1 MiB L2 cache
    const std::size_t records = f.topologyIds.size() + 2;
    const auto needed = static_cast<DWORD>(records * sizeof(SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX));
    if (buffer == nullptr)
    {
        if (f.failTopologySizing)
        {
            SetLastError(ERROR_INVALID_FUNCTION);
            return FALSE;
        }
        *length = needed;
        SetLastError(ERROR_INSUFFICIENT_BUFFER);
        return FALSE;
    }
    ++f.topologyReads;
    if (f.failTopologyRead || *length < needed)
    {
        SetLastError(ERROR_INVALID_FUNCTION);
        return FALSE;
    }
    std::vector<SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX> out(records);
    for (auto& record : out)
    {
        record.Size = sizeof(SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX);
    }
    out[0].Relationship = RelationProcessorPackage;
    std::size_t index = 1;
    for (const std::size_t id : f.topologyIds)
    {
        out[index].Relationship = RelationProcessorCore;
        out[index].Processor.GroupCount = 1;
        out[index].Processor.GroupMask[0].Group = 0;
        out[index].Processor.GroupMask[0].Mask = KAFFINITY{1} << id;
        ++index;
    }
    out[index].Relationship = RelationCache;
    out[index].Cache.Level = 2;
    out[index].Cache.CacheSize = 1U << 20U;
    std::memcpy(buffer, out.data(), needed);
    *length = needed;
    return TRUE;
}

/// Fill `buffer` with `cores` processors' times; a length mismatch when it is too small.
LONG fillPerformance(PVOID buffer, ULONG length, PULONG returned, DWORD cores)
{
    const auto needed = static_cast<ULONG>(cores * sizeof(PerfEntry));
    if (length < needed)
    {
        *returned = needed;
        return STATUS_INFO_LENGTH_MISMATCH_NT;
    }
    std::vector<PerfEntry> entries(cores);
    for (DWORD i = 0; i < cores; ++i)
    {
        const LONGLONG idle = (static_cast<LONGLONG>(i) + 1) * 100;
        entries[i].idle.QuadPart = std::cmp_equal(i, fake().negativeIdleCore) ? -5 : idle;
        entries[i].kernel.QuadPart = idle + 50;
        entries[i].user.QuadPart = 20;
    }
    std::memcpy(buffer, entries.data(), needed);
    *returned = needed;
    return 0;
}

LONG virtualizationQuery(ULONG infoClass, PVOID buffer)
{
    if (infoClass == CODE_INTEGRITY_CLASS)
    {
        if (fake().failCodeIntegrity)
        {
            return STATUS_ACCESS_DENIED_NT;
        }
        const std::array<ULONG, 2> info{2 * sizeof(ULONG), fake().codeIntegrityOptions}; // Length, CodeIntegrityOptions
        std::memcpy(buffer, info.data(), sizeof(info));
        return 0;
    }
    if (fake().failIsolatedUserMode)
    {
        return STATUS_ACCESS_DENIED_NT;
    }
    static_cast<std::uint8_t*>(buffer)[0] = 0x01; // The secure kernel is running
    return 0;
}

LONG pageFileQuery(PVOID buffer, ULONG length, PULONG returned)
{
    const auto& f = fake();
    if (f.failPageFile)
    {
        return STATUS_ACCESS_DENIED_NT;
    }
    if (f.noPageFile)
    {
        *returned = 0;
        return 0;
    }
    // Two entries, padded past the probe's first 4 KiB guess when asked for a mismatch
    const ULONG needed = f.pageFileMismatchFirst ? 6000 : 64;
    if (length < needed)
    {
        *returned = needed;
        return STATUS_INFO_LENGTH_MISMATCH_NT;
    }
    std::vector<std::byte> out(needed);
    const auto put = [&out](std::size_t offset, std::uint32_t value)
    {
        std::memcpy(&out[offset], &value, sizeof(value));
    };
    put(PAGEFILE_ENTRY_NEXT_OFFSET, 32);
    put(PAGEFILE_ENTRY_TOTAL_SIZE, 1000);
    put(PAGEFILE_ENTRY_TOTAL_IN_USE, 250);
    put(32 + PAGEFILE_ENTRY_TOTAL_SIZE, 500);
    put(32 + PAGEFILE_ENTRY_TOTAL_IN_USE, 50);
    std::memcpy(buffer, out.data(), needed);
    *returned = needed;
    return 0;
}

/// Writes a process list in SystemProcessInformation's layout: the idle process (no name, session 0) when
/// @p withIdle, then "Memory Compression" with compressionWorkingSet, compressionProcessId and
/// compressionSessionId when @p withCompression. @p needed bytes are asked for (the list's own size when 0).
LONG writeProcessList(PVOID buffer, ULONG length, PULONG returned, bool withIdle, bool withCompression, std::size_t needed)
{
    const auto& f = fake();
    constexpr std::wstring_view NAME = L"Memory Compression";
    constexpr std::size_t STRIDE = sizeof(SYSTEM_PROCESS_INFORMATION) + 64;
    const std::size_t entries = (withIdle ? 1U : 0U) + (withCompression ? 1U : 0U);
    if (needed == 0)
    {
        needed = STRIDE * entries;
    }
    *returned = static_cast<ULONG>(needed);
    if (length < needed)
    {
        return STATUS_INFO_LENGTH_MISMATCH_NT;
    }
    auto* at = static_cast<std::byte*>(buffer);
    if (withIdle)
    {
        SYSTEM_PROCESS_INFORMATION idle{};
        idle.NextEntryOffset = withCompression ? static_cast<ULONG>(STRIDE) : 0;
        idle.WorkingSetSize = 8;
        std::memcpy(at, &idle, sizeof(idle));
        at += STRIDE;
    }
    if (withCompression)
    {
        auto* name = reinterpret_cast<wchar_t*>(at + sizeof(SYSTEM_PROCESS_INFORMATION));
        std::memcpy(name, NAME.data(), NAME.size() * sizeof(wchar_t));
        SYSTEM_PROCESS_INFORMATION compression{};
        compression.ImageName.Length = static_cast<USHORT>(NAME.size() * sizeof(wchar_t));
        compression.ImageName.MaximumLength = compression.ImageName.Length;
        compression.ImageName.Buffer = name;
        compression.UniqueProcessId =
            reinterpret_cast<HANDLE>(static_cast<std::uintptr_t>(f.compressionProcessId)); // NOLINT(performance-no-int-to-ptr)
        compression.SessionId = f.compressionSessionId;
        compression.WorkingSetSize = static_cast<SIZE_T>(f.compressionWorkingSet);
        std::memcpy(at, &compression, sizeof(compression));
    }
    return 0;
}

/// The process list (#3363): the idle process, then "Memory Compression" when compressionWorkingSet is set.
/// Padded past the probe's first buffer when asked for a mismatch.
LONG processListQuery(PVOID buffer, ULONG length, PULONG returned)
{
    auto& f = fake();
    ++f.processListQueries;
    if (!f.processListAnswers)
    {
        return STATUS_ACCESS_DENIED_NT;
    }
    const std::size_t needed =
        f.processListMismatchFirst ? WindowsCommitPaging::PROCESS_INFORMATION_INITIAL_BYTES + sizeof(SYSTEM_PROCESS_INFORMATION) + 64 : 0;
    return writeProcessList(buffer, length, returned, true, f.compressionWorkingSet != 0, needed);
}

/// One session's process list (#3483): the request names the session and the buffer; the idle process is
/// in session 0, Memory Compression in compressionSessionId. An empty session writes nothing.
LONG sessionListQuery(PVOID request, ULONG length, PULONG returned)
{
    auto& f = fake();
    ++f.sessionListQueries;
    if (!f.sessionListAnswers || length != sizeof(WindowsCommitPaging::SessionProcessRequest))
    {
        return STATUS_ACCESS_DENIED_NT;
    }
    WindowsCommitPaging::SessionProcessRequest session{};
    std::memcpy(&session, request, sizeof(session));
    f.lastSessionQueried = session.sessionId;
    f.lastSessionBufferBytes = session.bufferBytes;
    const bool withIdle = session.sessionId == 0;
    const bool withCompression = f.compressionWorkingSet != 0 && session.sessionId == f.compressionSessionId;
    if (!withIdle && !withCompression)
    {
        *returned = 0;
        return 0;
    }
    const LONG status = writeProcessList(session.buffer, session.bufferBytes, returned, withIdle, withCompression, 0);
    return status == STATUS_INFO_LENGTH_MISMATCH_NT && f.sessionListTooSmallAnswersBufferTooSmall ? STATUS_BUFFER_TOO_SMALL_NT : status;
}

LONG NTAPI fakeNtQuerySystemInformation(ULONG infoClass, PVOID buffer, ULONG length, PULONG returned)
{
    switch (infoClass)
    {
    case WindowsCommitPaging::SYSTEM_PROCESS_INFORMATION_CLASS:
        return processListQuery(buffer, length, returned);
    case WindowsCommitPaging::SYSTEM_SESSION_PROCESS_INFORMATION_CLASS:
        return sessionListQuery(buffer, length, returned);
    case PROCESSOR_PERFORMANCE_CLASS:
        ++fake().ntPerCoreCalls;
        if (fake().failNtPerCore)
        {
            return STATUS_ACCESS_DENIED_NT;
        }
        return fillPerformance(buffer, length, returned, fake().activePerGroup[0]);
    case PAGE_FILE_CLASS:
        return pageFileQuery(buffer, length, returned);
    case HYPERVISOR_CLASS: // Unanswered, as every unknown class is: the probe's SMBIOS fallback stays in use
        fake().hypervisorBuffer = std::bit_cast<std::uintptr_t>(buffer);
        return STATUS_ACCESS_DENIED_NT;
    case CODE_INTEGRITY_CLASS:
        return virtualizationQuery(infoClass, buffer);
    case ISOLATED_USER_MODE_CLASS:
        fake().isolatedUserModeBuffer = std::bit_cast<std::uintptr_t>(buffer);
        return virtualizationQuery(infoClass, buffer);
    default:
        return STATUS_ACCESS_DENIED_NT;
    }
}

LONG NTAPI fakeNtQuerySystemInformationEx(ULONG infoClass, PVOID input, ULONG /*inputLength*/, PVOID buffer, ULONG length, PULONG returned)
{
    auto& f = fake();
    ++f.exCalls;
    const USHORT group = *static_cast<const USHORT*>(input);
    if (infoClass != PROCESSOR_PERFORMANCE_CLASS || std::cmp_equal(group, f.failExGroup) || group >= f.activePerGroup.size())
    {
        return STATUS_ACCESS_DENIED_NT;
    }
    return fillPerformance(buffer, length, returned, f.activePerGroup[group] + f.extraCoresOnQuery);
}

BOOL WINAPI fakeGlobalMemoryStatusEx(LPMEMORYSTATUSEX status)
{
    fakeClock() += fake().memoryStatusTake;
    if (fake().failMemoryStatus)
    {
        SetLastError(ERROR_ACCESS_DENIED);
        return FALSE;
    }
    status->ullTotalPhys = 16ULL << 30U;
    status->ullAvailPhys = 6ULL << 30U;
    return TRUE;
}

BOOL WINAPI fakeGetPerformanceInfo(PPERFORMANCE_INFORMATION info, DWORD /*size*/)
{
    if (fake().failPerformanceInfo)
    {
        return FALSE;
    }
    info->SystemCache = 100;
    info->PageSize = PAGE_SIZE;
    info->CommitTotal = 200;
    info->CommitLimit = 800;
    info->CommitPeak = 300;
    return TRUE;
}

BOOL WINAPI fakeGetNumaHighestNodeNumber(PULONG highest)
{
    if (fake().failNumaHighest || fake().numaNodes.empty())
    {
        return FALSE;
    }
    *highest = static_cast<ULONG>(fake().numaNodes.size() - 1);
    return TRUE;
}

BOOL WINAPI fakeGetNumaNodeProcessorMask2(USHORT node, PGROUP_AFFINITY masks, USHORT count, PUSHORT required)
{
    ++fake().numaMaskCalls;
    if (node >= fake().numaNodes.size())
    {
        return FALSE;
    }
    const std::vector<GROUP_AFFINITY>& nodeMasks = fake().numaNodes[node].masks;
    *required = static_cast<USHORT>(nodeMasks.size());
    if (nodeMasks.size() > count)
    {
        SetLastError(ERROR_INSUFFICIENT_BUFFER);
        return FALSE;
    }
    std::ranges::copy(nodeMasks, std::span<GROUP_AFFINITY>(masks, count).begin());
    return TRUE;
}

BOOL WINAPI fakeGetNumaNodeProcessorMaskEx(USHORT node, PGROUP_AFFINITY mask)
{
    ++fake().numaMaskCalls;
    if (node >= fake().numaNodes.size())
    {
        return FALSE;
    }
    // One group's mask, as the call gives on a machine whose node spans several
    const std::vector<GROUP_AFFINITY>& nodeMasks = fake().numaNodes[node].masks;
    *mask = nodeMasks.empty() ? GROUP_AFFINITY{} : nodeMasks.front();
    return TRUE;
}

BOOL WINAPI fakeGetNumaAvailableMemoryNodeEx(USHORT node, PULONGLONG bytes)
{
    ++fake().numaMemoryCalls;
    if (node >= fake().numaNodes.size() || !fake().numaNodes[node].available.has_value())
    {
        return FALSE;
    }
    *bytes = fake().numaNodes[node].available.value_or(0);
    return TRUE;
}

[[nodiscard]] WindowsSystemProbeFunctions fakeFunctions()
{
    WindowsSystemProbeFunctions fns;
    fns.cpu.getSystemTimes = &fakeGetSystemTimes;
    fns.cpu.getActiveProcessorGroupCount = &fakeGetActiveProcessorGroupCount;
    fns.cpu.getActiveProcessorCount = &fakeGetActiveProcessorCount;
    fns.cpu.getMaximumProcessorGroupCount = &fakeGetMaximumProcessorGroupCount;
    fns.cpu.getMaximumProcessorCount = &fakeGetMaximumProcessorCount;
    fns.cpu.getLogicalProcessorInformationEx = &fakeGetLogicalProcessorInformationEx;
    fns.cpu.getSystemInfo = &fakeGetSystemInfo;
    fns.nt.ntQuerySystemInformation = fake().ntAvailable ? &fakeNtQuerySystemInformation : nullptr;
    fns.nt.ntQuerySystemInformationEx = fake().exAvailable ? &fakeNtQuerySystemInformationEx : nullptr;
    fns.memory.globalMemoryStatusEx = &fakeGlobalMemoryStatusEx;
    fns.memory.getPerformanceInfo = &fakeGetPerformanceInfo;
    fns.numa.getNumaHighestNodeNumber = &fakeGetNumaHighestNodeNumber;
    fns.numa.getNumaNodeProcessorMask2 = fake().numaMask2Available ? &fakeGetNumaNodeProcessorMask2 : nullptr;
    fns.numa.getNumaNodeProcessorMaskEx = &fakeGetNumaNodeProcessorMaskEx;
    fns.numa.getNumaAvailableMemoryNodeEx = &fakeGetNumaAvailableMemoryNodeEx;
    fns.network = WindowsSystemProbe::systemFunctions().network; // Faked in test_WindowsSystemProbeNetwork.cpp
    fns.now = &fakeNow;
    return fns;
}

[[nodiscard]] std::vector<std::size_t> coreIds(const SystemCounters& counters)
{
    std::vector<std::size_t> ids;
    std::ranges::transform(counters.cpuPerCore, std::back_inserter(ids), &CpuCounters::coreId);
    return ids;
}

class WindowsSystemProbeSeamsTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        fake() = FakeSystem{};
        fakeClock() = std::chrono::steady_clock::time_point{} + std::chrono::hours{1};
    }

    void TearDown() override
    {
        fake() = FakeSystem{};
    }

    /// A probe on the fakes as they are set now (the nullable NT exports are captured here).
    [[nodiscard]] static WindowsSystemProbe makeProbe()
    {
        return {2'000, nullptr, fakeFunctions()};
    }
};

} // namespace

TEST_F(WindowsSystemProbeSeamsTest, EveryCallWorkingFillsEveryValue)
{
    auto probe = makeProbe();
    const SystemCounters counters = probe.read();

    EXPECT_EQ(counters.cpuTotal.idle, 1'000U);
    EXPECT_EQ(counters.cpuTotal.system, 2'000U);
    EXPECT_EQ(counters.cpuTotal.user, 500U);
    EXPECT_EQ(coreIds(counters), (std::vector<std::size_t>{0, 1, 2, 3}));
    EXPECT_EQ(counters.cpuPerCore[1].idle, 200U);
    EXPECT_EQ(counters.cpuPerCore[1].system, 50U);
    EXPECT_EQ(counters.cpuCoreCount, 4U);

    EXPECT_EQ(counters.memory.totalBytes, 16ULL << 30U);
    EXPECT_EQ(counters.memory.availableBytes, 6ULL << 30U);
    EXPECT_TRUE(counters.memory.hasAvailableBytes);
    EXPECT_EQ(counters.memory.cachedBytes, 100ULL * PAGE_SIZE);
    EXPECT_TRUE(counters.memory.hasCommitCharge);
    EXPECT_EQ(counters.memory.commitChargeBytes, 200ULL * PAGE_SIZE);
    EXPECT_EQ(counters.memory.swapTotalBytes, 1'500ULL * PAGE_SIZE);
    EXPECT_EQ(counters.memory.swapFreeBytes, 1'200ULL * PAGE_SIZE);

    const CpuDetails& details = counters.cpuDetails;
    EXPECT_EQ(details.sockets, 1U);
    EXPECT_EQ(details.logicalProcessors, 4U);
    EXPECT_EQ(details.l2CacheBytes, 1ULL << 20U);
    EXPECT_EQ(details.hvciEnabled, true);
    EXPECT_EQ(details.vbsRunning, true);
    EXPECT_EQ(fake().ntPerCoreCalls, 0) << "NtQuerySystemInformationEx answered, so no fallback";
}

TEST_F(WindowsSystemProbeSeamsTest, FailedAllGroupProcessorCountFallsBackToSystemInfo)
{
    fake().failAllGroupsCount = true;
    fake().failSystemTimes = true; // No per-core sample to update the count from
    auto probe = makeProbe();
    EXPECT_EQ(probe.read().cpuCoreCount, 4U);
}

TEST_F(WindowsSystemProbeSeamsTest, FailedSystemTimesLeavesCpuEmptyAndTheRestFilled)
{
    fake().failSystemTimes = true;
    auto probe = makeProbe();
    const SystemCounters counters = probe.read();

    EXPECT_EQ(counters.cpuTotal.total(), 0U);
    EXPECT_TRUE(counters.cpuPerCore.empty());
    EXPECT_EQ(counters.cpuCoreCount, 4U) << "the core count from construction is kept";
    EXPECT_EQ(counters.memory.totalBytes, 16ULL << 30U);
}

TEST_F(WindowsSystemProbeSeamsTest, IdleAboveKernelTimeGivesNoSystemTimeRatherThanWrapping)
{
    // GetSystemTimes' kernel time includes idle; a sample where it does not must not wrap to ~2^64
    // ticks of system time (#1719), as the per-core split already guards against.
    fake().idle = 5'000;
    fake().kernel = 3'000;
    auto probe = makeProbe();
    const SystemCounters counters = probe.read();

    EXPECT_EQ(counters.cpuTotal.system, 0U);
    EXPECT_EQ(counters.cpuTotal.idle, 5'000U);
    EXPECT_EQ(counters.cpuTotal.user, 500U);
}

TEST_F(WindowsSystemProbeSeamsTest, NegativeProcessorTimeReadsAsZero)
{
    fake().negativeIdleCore = 2;
    auto probe = makeProbe();
    const SystemCounters counters = probe.read();

    ASSERT_EQ(counters.cpuPerCore.size(), 4U);
    EXPECT_EQ(counters.cpuPerCore[2].idle, 0U);
    EXPECT_EQ(counters.cpuPerCore[2].system, 350U) << "all of the kernel time is busy when idle is unknown";
}

TEST_F(WindowsSystemProbeSeamsTest, FailedMemoryStatusLeavesMemoryEmpty)
{
    fake().failMemoryStatus = true;
    auto probe = makeProbe();
    const SystemCounters counters = probe.read();

    EXPECT_EQ(counters.memory.totalBytes, 0U);
    EXPECT_FALSE(counters.memory.hasAvailableBytes);
    EXPECT_FALSE(counters.memory.hasCommitCharge);
    EXPECT_EQ(counters.cpuPerCore.size(), 4U);
}

TEST_F(WindowsSystemProbeSeamsTest, FailedPerformanceInfoLeavesCachedAndCommitUnknown)
{
    fake().failPerformanceInfo = true;
    auto probe = makeProbe();
    const SystemCounters counters = probe.read();

    EXPECT_EQ(counters.memory.cachedBytes, 0U);
    EXPECT_FALSE(counters.memory.hasCommitCharge);
    EXPECT_EQ(counters.memory.commitChargeBytes, 0U);
    EXPECT_EQ(counters.memory.totalBytes, 16ULL << 30U);
    EXPECT_EQ(counters.memory.swapTotalBytes, 1'500ULL * PAGE_SIZE);
}

TEST_F(WindowsSystemProbeSeamsTest, PageFileQueryFailureOrNoPageFileGivesZeroSwap)
{
    for (const bool failed : {true, false})
    {
        fake().failPageFile = failed;
        fake().noPageFile = !failed;
        auto probe = makeProbe();
        const SystemCounters counters = probe.read();
        EXPECT_EQ(counters.memory.swapTotalBytes, 0U) << failed;
        EXPECT_EQ(counters.memory.swapFreeBytes, 0U) << failed;
        EXPECT_EQ(counters.memory.totalBytes, 16ULL << 30U) << failed;
    }
}

TEST_F(WindowsSystemProbeSeamsTest, PageFileListLongerThanTheFirstBufferIsReadInFull)
{
    fake().pageFileMismatchFirst = true;
    auto probe = makeProbe();
    const SystemCounters counters = probe.read();

    EXPECT_EQ(counters.memory.swapTotalBytes, 1'500ULL * PAGE_SIZE);
}

// #3363: compressed memory is the Memory Compression process's working set. #3483: the first sample finds
// it in the whole process list, grown into a buffer kept between samples; each later one reads it, at the
// same interval, from its session's list alone.
TEST_F(WindowsSystemProbeSeamsTest, CompressedMemoryIsTheMemoryCompressionProcesssWorkingSet)
{
    fake().compressionWorkingSet = 300ULL << 20U;
    fake().compressionSessionId = 2; // whichever session the snapshot says, not an assumed 0
    fake().processListMismatchFirst = true;
    auto probe = makeProbe();
    SystemCounters counters = probe.read();
    EXPECT_TRUE(counters.memory.hasMemoryCompression);
    EXPECT_EQ(counters.memory.memoryCompressionBytes, 300ULL << 20U);
    EXPECT_EQ(fake().processListQueries, 2) << "the first buffer was too small, so it grew once";
    EXPECT_EQ(fake().sessionListQueries, 0);

    fake().compressionWorkingSet = 310ULL << 20U;
    counters = probe.read();
    EXPECT_TRUE(counters.memory.hasMemoryCompression);
    EXPECT_EQ(counters.memory.memoryCompressionBytes, 310ULL << 20U) << "read again each sample";
    EXPECT_EQ(fake().processListQueries, 2) << "no whole snapshot once the process is known";
    EXPECT_EQ(fake().sessionListQueries, 1);
    EXPECT_EQ(fake().lastSessionQueried, 2U);
}

// #3483: after the first sample, no sample takes the whole process snapshot while the process stays.
TEST_F(WindowsSystemProbeSeamsTest, CompressedMemoryTakesNoWholeSnapshotPerSampleAfterTheFirst)
{
    fake().compressionWorkingSet = 300ULL << 20U;
    auto probe = makeProbe();
    for (int sample = 0; sample < 20; ++sample)
    {
        fake().compressionWorkingSet = (300ULL + static_cast<std::uint64_t>(sample)) << 20U;
        fakeClock() += std::chrono::seconds{1};
        const SystemCounters counters = probe.read();
        ASSERT_TRUE(counters.memory.hasMemoryCompression) << "sample " << sample;
        EXPECT_EQ(counters.memory.memoryCompressionBytes, (300ULL + static_cast<std::uint64_t>(sample)) << 20U) << "sample " << sample;
    }
    EXPECT_EQ(fake().processListQueries, 1);
    EXPECT_EQ(fake().sessionListQueries, 19);
}

// #3483: a process gone from its session's list (compression restarted it under a new id) is searched
// for again in the same sample, so the value doesn't skip one, and the new id is read after that.
TEST_F(WindowsSystemProbeSeamsTest, CompressedMemoryFindsTheProcessAgainWhenItsGone)
{
    fake().compressionWorkingSet = 300ULL << 20U;
    auto probe = makeProbe();
    ASSERT_TRUE(probe.read().memory.hasMemoryCompression);

    fake().compressionProcessId = 9100; // a new process
    fake().compressionWorkingSet = 50ULL << 20U;
    SystemCounters counters = probe.read();
    EXPECT_TRUE(counters.memory.hasMemoryCompression);
    EXPECT_EQ(counters.memory.memoryCompressionBytes, 50ULL << 20U);
    EXPECT_EQ(fake().sessionListQueries, 1) << "the old id was looked for in the session list";
    EXPECT_EQ(fake().processListQueries, 2) << "then found again in the whole snapshot";

    fake().compressionWorkingSet = 60ULL << 20U;
    counters = probe.read();
    EXPECT_EQ(counters.memory.memoryCompressionBytes, 60ULL << 20U);
    EXPECT_EQ(fake().processListQueries, 2);
    EXPECT_EQ(fake().sessionListQueries, 2);
}

// #3363: with no Memory Compression process (compression off) the value is hidden. #3483: the whole
// snapshot then looks for one only every MEMORY_COMPRESSION_SEARCH_INTERVAL_SECONDS, so compression
// turned on is still found; turned off again, it is hidden at once.
TEST_F(WindowsSystemProbeSeamsTest, CompressedMemoryIsHiddenWhenOffAndSearchedForOnTheSearchInterval)
{
    auto probe = makeProbe();
    SystemCounters counters = probe.read();
    EXPECT_FALSE(counters.memory.hasMemoryCompression);
    EXPECT_EQ(counters.memory.memoryCompressionBytes, 0U);
    EXPECT_EQ(fake().processListQueries, 1);

    const auto interval = std::chrono::seconds(Domain::Sampling::MEMORY_COMPRESSION_SEARCH_INTERVAL_SECONDS);
    fake().compressionWorkingSet = 300ULL << 20U; // turned on
    fakeClock() += interval - std::chrono::seconds{1};
    EXPECT_FALSE(probe.read().memory.hasMemoryCompression) << "not searched for before the interval";
    EXPECT_EQ(fake().processListQueries, 1);
    EXPECT_EQ(fake().sessionListQueries, 0);

    fakeClock() += std::chrono::seconds{1};
    counters = probe.read();
    EXPECT_TRUE(counters.memory.hasMemoryCompression);
    EXPECT_EQ(counters.memory.memoryCompressionBytes, 300ULL << 20U);
    EXPECT_EQ(fake().processListQueries, 2);

    fake().compressionWorkingSet = 0; // turned off
    counters = probe.read();
    EXPECT_FALSE(counters.memory.hasMemoryCompression);
    EXPECT_EQ(counters.memory.memoryCompressionBytes, 0U);
    EXPECT_EQ(fake().processListQueries, 3) << "gone from the session list, so the whole snapshot was searched";
    EXPECT_FALSE(probe.read().memory.hasMemoryCompression);
    EXPECT_EQ(fake().processListQueries, 3) << "and not again before the interval";
}

// #3363: no process list, or no NtQuerySystemInformation, hides the value and nothing else. #3483: a
// session list that fails falls back to the whole snapshot each sample, at the same interval.
TEST_F(WindowsSystemProbeSeamsTest, CompressedMemoryIsHiddenOnFailureAndFallsBackToTheWholeSnapshot)
{
    fake().compressionWorkingSet = 300ULL << 20U;
    fake().processListAnswers = false;
    auto probe = makeProbe();
    SystemCounters counters = probe.read();
    EXPECT_FALSE(counters.memory.hasMemoryCompression);
    EXPECT_EQ(counters.memory.totalBytes, 16ULL << 30U) << "the rest of memory is still read";

    fake().ntAvailable = false;
    auto withoutNt = makeProbe();
    EXPECT_FALSE(withoutNt.read().memory.hasMemoryCompression);

    fake() = FakeSystem{};
    fake().compressionWorkingSet = 300ULL << 20U;
    fake().sessionListAnswers = false;
    auto withoutSessions = makeProbe();
    for (int sample = 0; sample < 3; ++sample)
    {
        fake().compressionWorkingSet = (300ULL + static_cast<std::uint64_t>(sample)) << 20U;
        counters = withoutSessions.read();
        ASSERT_TRUE(counters.memory.hasMemoryCompression) << "sample " << sample;
        EXPECT_EQ(counters.memory.memoryCompressionBytes, (300ULL + static_cast<std::uint64_t>(sample)) << 20U);
    }
    EXPECT_EQ(fake().sessionListQueries, 1) << "tried once";
    EXPECT_EQ(fake().processListQueries, 3) << "then the whole snapshot each sample";
}

namespace
{
/// The process sampler's reading (#5181) for a probe whose table carries @p slot.
[[nodiscard]] WindowsSystemProbe makeProbeWith(const std::shared_ptr<Windows::MemoryCompressionSlot>& slot)
{
    WindowsSystemProbeFunctions functions = fakeFunctions();
    functions.memoryCompression = slot;
    return {2'000, nullptr, functions};
}

void publishAt(Windows::MemoryCompressionSlot& slot, std::optional<std::uint64_t> workingSet, std::chrono::steady_clock::time_point at)
{
    slot.publish({.present = workingSet.has_value(), .workingSet = workingSet.value_or(0), .takenAt = at});
}
} // namespace

// #5181: once the probe has an interval of its own, a reading the process sampler published within two of them
// stands for the sample: no process list is asked for. The first read has no interval, so it reads its own.
TEST_F(WindowsSystemProbeSeamsTest, CompressedMemoryUsesTheProcessSamplersFreshReading)
{
    const auto slot = std::make_shared<Windows::MemoryCompressionSlot>();
    fake().compressionWorkingSet = 300ULL << 20U;
    auto probe = makeProbeWith(slot);
    publishAt(*slot, 999ULL << 20U, fakeClock());
    SystemCounters counters = probe.read();
    EXPECT_EQ(counters.memory.memoryCompressionBytes, 300ULL << 20U) << "the first read is the probe's own";
    EXPECT_EQ(fake().processListQueries, 1);

    for (int sample = 0; sample < 5; ++sample)
    {
        fakeClock() += std::chrono::seconds{1};
        const std::uint64_t published = (400ULL + static_cast<std::uint64_t>(sample)) << 20U;
        publishAt(*slot, published, fakeClock() - std::chrono::milliseconds{700}); // Taken before this read
        counters = probe.read();
        ASSERT_TRUE(counters.memory.hasMemoryCompression) << "sample " << sample;
        EXPECT_EQ(counters.memory.memoryCompressionBytes, published) << "sample " << sample;
    }
    EXPECT_EQ(fake().processListQueries, 1);
    EXPECT_EQ(fake().sessionListQueries, 0) << "no process list while the reading is fresh";

    fakeClock() += std::chrono::seconds{1};
    publishAt(*slot, 500ULL << 20U, fakeClock() + std::chrono::milliseconds{5}); // Timed just after this read's clock
    EXPECT_EQ(probe.read().memory.memoryCompressionBytes, 500ULL << 20U);
    EXPECT_EQ(fake().sessionListQueries, 0);
}

// #5181: a reading older than two of the probe's intervals (the process sampler stopped or stalled), or none at all,
// leaves the probe to read the value itself, from the session list as before; a fresh one is used again at once.
TEST_F(WindowsSystemProbeSeamsTest, CompressedMemoryReadsItselfWhenTheProcessSamplersReadingIsStaleOrMissing)
{
    const auto slot = std::make_shared<Windows::MemoryCompressionSlot>();
    fake().compressionWorkingSet = 300ULL << 20U;
    auto probe = makeProbeWith(slot);
    (void) probe.read();

    fakeClock() += std::chrono::seconds{1};
    fake().compressionWorkingSet = 310ULL << 20U;
    SystemCounters counters = probe.read();
    EXPECT_EQ(counters.memory.memoryCompressionBytes, 310ULL << 20U) << "nothing published";
    EXPECT_EQ(fake().sessionListQueries, 1);

    const auto interval = std::chrono::seconds{1};
    publishAt(*slot, 999ULL << 20U, fakeClock() - interval - std::chrono::nanoseconds{1}); // Two intervals and a tick old at the next read
    fakeClock() += interval;
    fake().compressionWorkingSet = 320ULL << 20U;
    counters = probe.read();
    EXPECT_EQ(counters.memory.memoryCompressionBytes, 320ULL << 20U) << "stale";
    EXPECT_EQ(fake().sessionListQueries, 2);
    EXPECT_EQ(fake().processListQueries, 1) << "the process it knew is still there, so no whole snapshot";

    publishAt(*slot, 330ULL << 20U, fakeClock());
    fakeClock() += interval;
    EXPECT_EQ(probe.read().memory.memoryCompressionBytes, 330ULL << 20U) << "fresh again";
    EXPECT_EQ(fake().sessionListQueries, 2);

    auto withoutSlot = makeProbeWith(nullptr);
    (void) withoutSlot.read();
    fakeClock() += interval;
    publishAt(*slot, 1, fakeClock());
    EXPECT_EQ(withoutSlot.read().memory.memoryCompressionBytes, 320ULL << 20U) << "no slot: always its own read";
}

// #5181: the process sampler's snapshot without the process (compression off) hides the value, as the probe's
// own search would, and asks for no process list.
TEST_F(WindowsSystemProbeSeamsTest, CompressedMemoryIsHiddenWhenTheProcessSamplerFindsNoProcess)
{
    const auto slot = std::make_shared<Windows::MemoryCompressionSlot>();
    fake().compressionWorkingSet = 300ULL << 20U;
    auto probe = makeProbeWith(slot);
    ASSERT_TRUE(probe.read().memory.hasMemoryCompression);

    fakeClock() += std::chrono::seconds{1};
    publishAt(*slot, std::nullopt, fakeClock());
    const SystemCounters counters = probe.read();
    EXPECT_FALSE(counters.memory.hasMemoryCompression);
    EXPECT_EQ(counters.memory.memoryCompressionBytes, 0U);
    EXPECT_EQ(fake().processListQueries, 1);
    EXPECT_EQ(fake().sessionListQueries, 0);
}

// #5181: compression restarted under a new id while the process sampler's reading stood in: when that reading goes
// stale, the probe's own read finds the old id gone from the session list and the new one in the whole snapshot.
TEST_F(WindowsSystemProbeSeamsTest, CompressedMemoryFindsARestartedProcessWhenTheReadingGoesStale)
{
    const auto slot = std::make_shared<Windows::MemoryCompressionSlot>();
    fake().compressionWorkingSet = 300ULL << 20U;
    auto probe = makeProbeWith(slot);
    (void) probe.read();
    fakeClock() += std::chrono::seconds{1};
    publishAt(*slot, 300ULL << 20U, fakeClock());
    (void) probe.read();

    fake().compressionProcessId = 9100;
    fake().compressionWorkingSet = 50ULL << 20U;
    for (int sample = 0; sample < 2; ++sample) // The process sampler stopped: its reading stands for two intervals
    {
        fakeClock() += std::chrono::seconds{1};
        EXPECT_EQ(probe.read().memory.memoryCompressionBytes, 300ULL << 20U) << "sample " << sample;
    }
    EXPECT_EQ(fake().sessionListQueries, 0);
    fakeClock() += std::chrono::seconds{1};
    const SystemCounters counters = probe.read();
    EXPECT_TRUE(counters.memory.hasMemoryCompression);
    EXPECT_EQ(counters.memory.memoryCompressionBytes, 50ULL << 20U);
    EXPECT_EQ(fake().sessionListQueries, 1) << "the old id was looked for in the session list";
    EXPECT_EQ(fake().processListQueries, 2) << "then found again in the whole snapshot";
}

// #5181: the slot. Nothing before the first publish; the last publish after it; and the real table has the shared slot.
TEST_F(WindowsSystemProbeSeamsTest, MemoryCompressionSlotHoldsTheLastReading)
{
    Windows::MemoryCompressionSlot slot;
    EXPECT_FALSE(slot.read().has_value());
    const auto at = std::chrono::steady_clock::time_point{} + std::chrono::seconds{7};
    publishAt(slot, 12, at);
    publishAt(slot, 34, at + std::chrono::seconds{1});
    const std::optional<Windows::MemoryCompressionReading> reading = slot.read();
    ASSERT_TRUE(reading.has_value());
    EXPECT_TRUE(reading.value_or(Windows::MemoryCompressionReading{}).present);
    EXPECT_EQ(reading.value_or(Windows::MemoryCompressionReading{}).workingSet, 34U);
    EXPECT_EQ(reading.value_or(Windows::MemoryCompressionReading{}).takenAt, at + std::chrono::seconds{1});

    EXPECT_EQ(WindowsSystemProbe::systemFunctions().memoryCompression, Windows::sharedMemoryCompressionSlot());
    EXPECT_NE(Windows::sharedMemoryCompressionSlot(), nullptr);
}

// #5181: a reading is fresh up to and including maxIntervals of the reader's interval, and when timed after now by
// no more than one interval; one timed further ahead is on another clock (a test's fake one) and isn't used.
TEST_F(WindowsSystemProbeSeamsTest, MemoryCompressionReadingFreshnessIsCountedInTheReadersIntervals)
{
    const auto now = std::chrono::steady_clock::time_point{} + std::chrono::hours{1};
    const auto previous = now - std::chrono::seconds{2};
    const auto readingAt = [](std::chrono::steady_clock::time_point at)
    {
        return Windows::MemoryCompressionReading{.present = true, .workingSet = 1, .takenAt = at};
    };
    EXPECT_TRUE(Windows::isFreshMemoryCompressionReading(readingAt(now - std::chrono::seconds{4}), now, previous, 2));
    EXPECT_FALSE(
        Windows::isFreshMemoryCompressionReading(readingAt(now - std::chrono::seconds{4} - std::chrono::nanoseconds{1}), now, previous, 2));
    EXPECT_TRUE(Windows::isFreshMemoryCompressionReading(readingAt(now), now, previous, 2));
    EXPECT_TRUE(Windows::isFreshMemoryCompressionReading(readingAt(now + std::chrono::seconds{2}), now, previous, 2));
    EXPECT_FALSE(
        Windows::isFreshMemoryCompressionReading(readingAt(now + std::chrono::seconds{2} + std::chrono::nanoseconds{1}), now, previous, 2))
        << "more than one interval ahead";
    EXPECT_FALSE(Windows::isFreshMemoryCompressionReading(readingAt(now + std::chrono::hours{24}), now, previous, 2))
        << "a reading on another clock";
    EXPECT_FALSE(Windows::isFreshMemoryCompressionReading(readingAt(now - std::chrono::nanoseconds{1}), now, now, 2))
        << "no interval: only a reading timed at now";
    EXPECT_FALSE(Windows::isFreshMemoryCompressionReading(readingAt(now + std::chrono::nanoseconds{1}), now, now, 2));
}

// #5181: a reading on the real clock, as a real process probe earlier in the run leaves in the shared slot, isn't
// used by a probe on a fake clock an hour past the epoch, however the clocks compare.
TEST_F(WindowsSystemProbeSeamsTest, CompressedMemoryIgnoresAReadingOnAnotherClock)
{
    const auto slot = std::make_shared<Windows::MemoryCompressionSlot>();
    fake().compressionWorkingSet = 300ULL << 20U;
    auto probe = makeProbeWith(slot);
    (void) probe.read();
    fakeClock() += std::chrono::seconds{1};
    publishAt(*slot, 999ULL << 20U, std::chrono::steady_clock::now() + std::chrono::hours{24 * 365});
    EXPECT_EQ(probe.read().memory.memoryCompressionBytes, 300ULL << 20U);
    EXPECT_EQ(fake().sessionListQueries, 1);
}

// #5181: the buffer the probe's own read keeps is freed only once the process sampler's reading has stood in for
// MEMORY_COMPRESSION_FRESH_READS_BEFORE_FREE samples in a row. A reading that alternates fresh and stale keeps it,
// so the session list isn't given a freshly grown buffer each sample.
TEST_F(WindowsSystemProbeSeamsTest, CompressedMemoryKeepsItsBufferUntilTheReadingHasBeenFreshForAWhile)
{
    const auto slot = std::make_shared<Windows::MemoryCompressionSlot>();
    fake().compressionWorkingSet = 300ULL << 20U;
    fake().processListMismatchFirst = true; // The whole snapshot grows the buffer past the first size
    auto probe = makeProbeWith(slot);
    (void) probe.read();
    (void) probe.read(); // No reading yet: the session list, into the buffer the whole snapshot grew
    const ULONG grown = fake().lastSessionBufferBytes;
    ASSERT_GT(grown, WindowsCommitPaging::PROCESS_INFORMATION_INITIAL_BYTES);

    const auto step = std::chrono::seconds{1};
    const auto freshSample = [&]
    {
        fakeClock() += step;
        publishAt(*slot, 400ULL << 20U, fakeClock());
        return probe.read().memory.memoryCompressionBytes;
    };
    const auto staleSample = [&]
    {
        fakeClock() += step;
        publishAt(*slot, 400ULL << 20U, fakeClock() - (3 * step)); // Older than two intervals
        return probe.read().memory.memoryCompressionBytes;
    };

    for (int round = 0; round < 3; ++round)
    {
        for (int fresh = 0; fresh + 1 < Domain::Sampling::MEMORY_COMPRESSION_FRESH_READS_BEFORE_FREE; ++fresh)
        {
            EXPECT_EQ(freshSample(), 400ULL << 20U);
        }
        EXPECT_EQ(staleSample(), 300ULL << 20U) << "round " << round;
        EXPECT_EQ(fake().lastSessionBufferBytes, grown) << "kept: round " << round;
    }

    for (int fresh = 0; fresh < Domain::Sampling::MEMORY_COMPRESSION_FRESH_READS_BEFORE_FREE; ++fresh)
    {
        EXPECT_EQ(freshSample(), 400ULL << 20U);
    }
    EXPECT_EQ(staleSample(), 300ULL << 20U);
    EXPECT_EQ(fake().lastSessionBufferBytes, WindowsCommitPaging::PROCESS_INFORMATION_INITIAL_BYTES)
        << "freed after the fresh run, so the session list started from the first size again";
}

// #5181: neither side waits, and a read never returns a torn reading: two writers publish readings whose working set
// and time agree while a reader checks every one it gets. All three start together, and the writers keep publishing
// until the reader has seen the reading change many times (or a second has passed), so the sides really overlap.
TEST_F(WindowsSystemProbeSeamsTest, MemoryCompressionSlotNeverHandsOutATornReading)
{
    Windows::MemoryCompressionSlot slot;
    std::atomic<bool> go{false};
    // The writers stop on their jthread's stop token, so a throw before `go` is set (the second thread failing to
    // start) still ends the first one: its destructor asks it to stop and joins.
    const auto writeFrom = [&slot, &go](const std::stop_token& stopToken, std::uint64_t first)
    {
        while (!go.load(std::memory_order_acquire) && !stopToken.stop_requested())
        {
            std::this_thread::yield();
        }
        for (std::uint64_t value = first; !stopToken.stop_requested(); value += 2)
        {
            slot.publish({
                .present = (value % 4U) < 2U,
                .workingSet = value,
                .takenAt = std::chrono::steady_clock::time_point(std::chrono::steady_clock::duration(static_cast<std::int64_t>(value))),
            });
        }
    };
    std::jthread first(writeFrom, std::uint64_t{1});
    std::jthread second(writeFrom, std::uint64_t{2});

    constexpr std::uint64_t ENOUGH_CHANGES = 20'000;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{1};
    std::uint64_t reads = 0;
    std::uint64_t changes = 0;
    std::uint64_t mismatches = 0;
    std::uint64_t last = 0;
    go.store(true, std::memory_order_release);
    while (changes < ENOUGH_CHANGES && std::chrono::steady_clock::now() < deadline)
    {
        if (const std::optional<Windows::MemoryCompressionReading> reading = slot.read(); reading.has_value())
        {
            ++reads;
            const Windows::MemoryCompressionReading got = reading.value_or(Windows::MemoryCompressionReading{});
            const auto ticks = static_cast<std::uint64_t>(got.takenAt.time_since_epoch().count());
            if (ticks != got.workingSet || got.present != ((got.workingSet % 4U) < 2U))
            {
                ++mismatches;
            }
            if (got.workingSet != last)
            {
                ++changes;
                last = got.workingSet;
            }
        }
    }
    first.request_stop();
    second.request_stop();
    first.join();
    second.join();
    EXPECT_EQ(mismatches, 0U) << "of " << reads << " reads";
    EXPECT_GT(changes, 0U) << "the reader saw no publish while it read";
}

// #3483: the session list grows its buffer on STATUS_BUFFER_TOO_SMALL as well as on
// STATUS_INFO_LENGTH_MISMATCH, as it may answer either when the request's buffer is too small.
TEST_F(WindowsSystemProbeSeamsTest, SessionProcessListGrowsOnBufferTooSmall)
{
    fake().compressionWorkingSet = 300ULL << 20U;
    fake().sessionListTooSmallAnswersBufferTooSmall = true;
    std::vector<std::byte> buffer;
    const std::optional<std::size_t> written =
        WindowsCommitPaging::querySessionProcessesInto(&fakeNtQuerySystemInformation, 0, buffer, sizeof(SYSTEM_PROCESS_INFORMATION));
    EXPECT_EQ(fake().sessionListQueries, 2) << "grown once";
    ASSERT_TRUE(written.has_value());
    const std::optional<WindowsCommitPaging::MemoryCompressionProcess> process = WindowsCommitPaging::findMemoryCompressionProcess(
        std::span<const std::byte>(buffer.data(), written.value_or(0)), fake().compressionProcessId);
    ASSERT_TRUE(process.has_value());
    EXPECT_EQ(process.value_or(WindowsCommitPaging::MemoryCompressionProcess{}).workingSet, 300ULL << 20U);
    EXPECT_EQ(process.value_or(WindowsCommitPaging::MemoryCompressionProcess{.sessionId = 1}).sessionId, 0U);
}

namespace
{
/// The buffer size each never-fitting query below was given (#4277).
std::vector<ULONG>& growingQueryLengths()
{
    static std::vector<ULONG> lengths;
    return lengths;
}
} // namespace

// #4277 review: the snapshot readers' shared growth rule bounds WindowsCommitPaging's queries too. A list that never
// fits fails each query after 6 tries within the ceiling, and the kept buffer goes back to its size before the call,
// so query after failed query on one buffer starts from the same size.
TEST_F(WindowsSystemProbeSeamsTest, AProcessListThatNeverFitsFailsEachQueryWithinTheCeilingAndKeepsNoBiggerBuffer)
{
    const auto neverFits = [](ULONG /*infoClass*/, PVOID /*buffer*/, ULONG length, PULONG returned) -> LONG
    {
        growingQueryLengths().push_back(length);
        *returned = length + 1;
        return STATUS_INFO_LENGTH_MISMATCH_NT;
    };
    std::vector<std::byte> buffer;
    for (int query = 0; query < 3; ++query)
    {
        growingQueryLengths().clear();
        EXPECT_FALSE(WindowsCommitPaging::querySystemInformationInto(neverFits,
                                                                     WindowsCommitPaging::SYSTEM_PROCESS_INFORMATION_CLASS,
                                                                     buffer,
                                                                     WindowsCommitPaging::PROCESS_INFORMATION_INITIAL_BYTES)
                         .has_value());
        ASSERT_EQ(growingQueryLengths().size(), 6U) << "query " << query;
        EXPECT_EQ(growingQueryLengths().front(), WindowsCommitPaging::PROCESS_INFORMATION_INITIAL_BYTES) << "query " << query;
        EXPECT_LE(std::ranges::max(growingQueryLengths()), Windows::PROCESS_SNAPSHOT_MAX_BYTES);
        EXPECT_EQ(buffer.size(), WindowsCommitPaging::PROCESS_INFORMATION_INITIAL_BYTES) << "no bigger buffer kept";
    }
}

TEST_F(WindowsSystemProbeSeamsTest, WithoutNtQuerySystemInformationExTheOneGroupQueryIsUsed)
{
    fake().exAvailable = false;
    auto probe = makeProbe();
    const SystemCounters counters = probe.read();

    EXPECT_EQ(coreIds(counters), (std::vector<std::size_t>{0, 1, 2, 3}));
    EXPECT_EQ(fake().ntPerCoreCalls, 1);
}

TEST_F(WindowsSystemProbeSeamsTest, FailedGroupQueryOnOneGroupFallsBackToTheOneGroupQuery)
{
    fake().failExGroup = 0;
    auto probe = makeProbe();
    const SystemCounters counters = probe.read();

    EXPECT_EQ(coreIds(counters), (std::vector<std::size_t>{0, 1, 2, 3}));
    EXPECT_EQ(fake().ntPerCoreCalls, 1);
}

TEST_F(WindowsSystemProbeSeamsTest, FailedOrMissingPerCoreQueriesLeavePerCoreEmpty)
{
    fake().failExGroup = 0;
    fake().failNtPerCore = true;
    {
        auto probe = makeProbe();
        const SystemCounters counters = probe.read();
        EXPECT_TRUE(counters.cpuPerCore.empty());
        EXPECT_EQ(counters.cpuTotal.system, 2'000U) << "the Total comes from GetSystemTimes";
        EXPECT_EQ(counters.cpuCoreCount, 4U);
    }

    fake().exAvailable = false;
    fake().ntAvailable = false;
    auto probe = makeProbe();
    const SystemCounters counters = probe.read();
    EXPECT_TRUE(counters.cpuPerCore.empty());
    EXPECT_EQ(counters.cpuTotal.system, 2'000U);
    EXPECT_FALSE(counters.cpuDetails.hvciEnabled.has_value()) << "no NtQuerySystemInformation, no virtualization status";
    EXPECT_EQ(counters.memory.swapTotalBytes, 0U);
}

TEST_F(WindowsSystemProbeSeamsTest, ProcessorsAddedBetweenSizingAndQueryAreAllRead)
{
    fake().extraCoresOnQuery = 2; // The group reports 4 when sized, 6 when queried
    fake().maxPerGroup = {8};
    auto probe = makeProbe();
    const SystemCounters counters = probe.read();

    EXPECT_EQ(coreIds(counters), (std::vector<std::size_t>{0, 1, 2, 3, 4, 5}));
    EXPECT_EQ(counters.cpuCoreCount, 6U);
}

TEST_F(WindowsSystemProbeSeamsTest, SeveralGroupsAreNumberedFromEachGroupsFirstIdAndSummed)
{
    fake().maxPerGroup = {4, 4};
    fake().activePerGroup = {2, 3};
    fake().activeGroups = 2;
    auto probe = makeProbe();
    const SystemCounters counters = probe.read();

    EXPECT_EQ(coreIds(counters), (std::vector<std::size_t>{0, 1, 4, 5, 6}));
    // The Total is the all-group sum, not GetSystemTimes' (#1107)
    EXPECT_EQ(counters.cpuTotal.idle, 100U + 200U + 100U + 200U + 300U);
    EXPECT_EQ(counters.cpuTotal.system, 5U * 50U);
}

TEST_F(WindowsSystemProbeSeamsTest, FailedGroupRepeatsTheLastAllGroupTotalAndNoPerCore)
{
    fake().maxPerGroup = {4, 4};
    fake().activePerGroup = {2, 2};
    fake().activeGroups = 2;
    fake().failExGroup = 1;
    auto probe = makeProbe();

    // Before any complete read: no per-core, and a zeroed Total, never the one-group one
    SystemCounters counters = probe.read();
    EXPECT_TRUE(counters.cpuPerCore.empty());
    EXPECT_EQ(counters.cpuTotal.total(), 0U);
    EXPECT_EQ(fake().ntPerCoreCalls, 0) << "no one-group fallback on several groups";

    fake().failExGroup = -1;
    const SystemCounters complete = probe.read();
    ASSERT_EQ(complete.cpuPerCore.size(), 4U);

    fake().failExGroup = 1;
    counters = probe.read();
    EXPECT_TRUE(counters.cpuPerCore.empty());
    EXPECT_EQ(counters.cpuTotal.idle, complete.cpuTotal.idle);
    EXPECT_EQ(counters.cpuTotal.system, complete.cpuTotal.system);
    EXPECT_EQ(counters.cpuCoreCount, 4U) << "a failed sample keeps the core count";
}

TEST_F(WindowsSystemProbeSeamsTest, GroupBeyondTheBootTimeTableIsAFailedRead)
{
    fake().maxPerGroup = {4}; // One group at boot
    fake().activePerGroup = {2, 2};
    fake().activeGroups = 2;
    auto probe = makeProbe();
    const SystemCounters counters = probe.read();

    EXPECT_TRUE(counters.cpuPerCore.empty());
    EXPECT_EQ(counters.cpuTotal.total(), 0U);
}

TEST_F(WindowsSystemProbeSeamsTest, FailedTopologyReadLeavesTopologyUnknown)
{
    for (const bool failSizing : {true, false})
    {
        fake().failTopologySizing = failSizing;
        fake().failTopologyRead = !failSizing;
        auto probe = makeProbe();
        const SystemCounters counters = probe.read();
        EXPECT_FALSE(counters.cpuDetails.sockets.has_value()) << failSizing;
        EXPECT_FALSE(counters.cpuDetails.logicalProcessors.has_value()) << failSizing;
        EXPECT_FALSE(counters.cpuDetails.l2CacheBytes.has_value()) << failSizing;
        EXPECT_EQ(counters.cpuDetails.hvciEnabled, true) << failSizing;
        EXPECT_EQ(counters.cpuPerCore.size(), 4U) << failSizing;
    }
}

TEST_F(WindowsSystemProbeSeamsTest, FailedVirtualizationQueriesLeaveTheirStatusUnknown)
{
    fake().failCodeIntegrity = true;
    fake().failIsolatedUserMode = true;
    auto probe = makeProbe();
    const SystemCounters counters = probe.read();

    EXPECT_FALSE(counters.cpuDetails.hvciEnabled.has_value());
    EXPECT_FALSE(counters.cpuDetails.vbsRunning.has_value());
    EXPECT_TRUE(counters.cpuDetails.virtualizationFirmwareEnabled.has_value()) << "the feature flags need no query";
}

TEST_F(WindowsSystemProbeSeamsTest, VirtualizationQueryBuffersAreAlignedForTheirUlonglong)
{
    // SYSTEM_ISOLATED_USER_MODE_INFORMATION and SYSTEM_HYPERVISOR_QUERY_INFORMATION each end in a
    // ULONGLONG, and the kernel rejects a buffer not aligned for it with STATUS_DATATYPE_MISALIGNMENT,
    // which the probe would read as "unknown" (#2746).
    auto probe = makeProbe();
    const SystemCounters counters = probe.read();

    ASSERT_EQ(counters.cpuDetails.vbsRunning, true);
    ASSERT_NE(fake().isolatedUserModeBuffer, 0U);
    EXPECT_EQ(fake().isolatedUserModeBuffer % alignof(ULONGLONG), 0U);
#if defined(_M_X64) || defined(__x86_64__)
    EXPECT_EQ(fake().hypervisorBuffer, 0U) << "x64 reads CPUID's hypervisor bit, not SystemHypervisorInformation";
#else
    ASSERT_NE(fake().hypervisorBuffer, 0U);
    EXPECT_EQ(fake().hypervisorBuffer % alignof(ULONGLONG), 0U);
#endif
}

TEST_F(WindowsSystemProbeSeamsTest, ProcessorGoingOfflineAndBackRereadsTheDetails)
{
    auto probe = makeProbe();
    ASSERT_EQ(probe.read().cpuDetails.logicalProcessors, 4U);
    const int readsAtStart = fake().topologyReads;

    // Processor 3 goes offline: the sample and the topology agree on three
    fake().activePerGroup = {3};
    fake().topologyIds = {0, 1, 2};
    SystemCounters counters = probe.read();
    EXPECT_EQ(counters.cpuCoreCount, 3U);
    EXPECT_EQ(counters.cpuDetails.logicalProcessors, 3U);
    EXPECT_EQ(fake().topologyReads, readsAtStart + 1);

    // An unchanged set is not read again
    counters = probe.read();
    EXPECT_EQ(fake().topologyReads, readsAtStart + 1);

    // Back online
    fake().activePerGroup = {4};
    fake().topologyIds = {0, 1, 2, 3};
    counters = probe.read();
    EXPECT_EQ(counters.cpuCoreCount, 4U);
    EXPECT_EQ(counters.cpuDetails.logicalProcessors, 4U);
}

TEST_F(WindowsSystemProbeSeamsTest, TopologyThatDisagreesWithTheSampleKeepsThePreviousDetails)
{
    auto probe = makeProbe();
    ASSERT_EQ(probe.read().cpuDetails.logicalProcessors, 4U);

    // The per-core read sees three processors, the topology still four (a race): the details stay
    // as they were and are retried a bounded number of times
    fake().activePerGroup = {3};
    const int readsAtStart = fake().topologyReads;
    SystemCounters counters;
    for (unsigned attempt = 0; attempt < CpuTopology::MAX_INCONSISTENT_CPU_DETAIL_READS + 2; ++attempt)
    {
        counters = probe.read();
    }
    EXPECT_EQ(counters.cpuCoreCount, 3U);
    EXPECT_EQ(counters.cpuDetails.logicalProcessors, 4U);
    EXPECT_EQ(fake().topologyReads, readsAtStart + static_cast<int>(CpuTopology::MAX_INCONSISTENT_CPU_DETAIL_READS));
}

// #2731: each sub-read of a pass is timed on the probe's clock, and the slowest is kept by name, so an
// overrun can name "pdh-freq" or "ifTable" rather than "system". The fakes advance the clock in place of
// the real calls' time.

TEST_F(WindowsSystemProbeSeamsTest, TheSlowestSubReadIsNamedWithItsDuration)
{
    fake().memoryStatusTake = std::chrono::milliseconds{40};
    auto probe = makeProbe();
    EXPECT_TRUE(probe.lastReadTiming().slowestSubRead.empty()) << "nothing read yet";

    (void) probe.read();
    SystemReadTiming timing = probe.lastReadTiming();
    EXPECT_EQ(timing.slowestSubRead, "memory");
    EXPECT_EQ(timing.slowest, std::chrono::milliseconds{40});
    EXPECT_EQ(timing.total, std::chrono::milliseconds{40}) << "the other sub-reads take no fake time";

    // The next pass stands on its own: the CPU read is now the slow one
    fake().systemTimesTake = std::chrono::milliseconds{150};
    (void) probe.read();
    timing = probe.lastReadTiming();
    EXPECT_EQ(timing.slowestSubRead, "cpu");
    EXPECT_EQ(timing.slowest, std::chrono::milliseconds{150});
    EXPECT_EQ(timing.total, std::chrono::milliseconds{190});
    EXPECT_GE(timing.slowest, std::chrono::milliseconds{Domain::Sampling::SYSTEM_PROBE_SLOW_SUB_READ_MS}) << "and is logged by name";

    // A pass with no time taken still names a sub-read, so the timing never reads as unset
    fake().systemTimesTake = std::chrono::milliseconds{0};
    fake().memoryStatusTake = std::chrono::milliseconds{0};
    (void) probe.read();
    timing = probe.lastReadTiming();
    EXPECT_FALSE(timing.slowestSubRead.empty());
    EXPECT_EQ(timing.slowest, std::chrono::steady_clock::duration{0});
    EXPECT_EQ(timing.total, std::chrono::steady_clock::duration{0});
}

TEST_F(WindowsSystemProbeSeamsTest, SystemFunctionsAreAllSet)
{
    const WindowsSystemProbeFunctions fns = WindowsSystemProbe::systemFunctions();
    EXPECT_NE(fns.now, nullptr);
    EXPECT_NE(fns.cpu.getSystemTimes, nullptr);
    EXPECT_NE(fns.cpu.getActiveProcessorGroupCount, nullptr);
    EXPECT_NE(fns.cpu.getActiveProcessorCount, nullptr);
    EXPECT_NE(fns.cpu.getMaximumProcessorGroupCount, nullptr);
    EXPECT_NE(fns.cpu.getMaximumProcessorCount, nullptr);
    EXPECT_NE(fns.cpu.getLogicalProcessorInformationEx, nullptr);
    EXPECT_NE(fns.cpu.getSystemInfo, nullptr);
    EXPECT_NE(fns.nt.ntQuerySystemInformation, nullptr);
    EXPECT_NE(fns.memory.globalMemoryStatusEx, nullptr);
    EXPECT_NE(fns.memory.getPerformanceInfo, nullptr);
    EXPECT_NE(fns.network.getIfTableWithoutStatistics, nullptr);
    EXPECT_NE(fns.network.freeMibTable, nullptr);
    EXPECT_NE(fns.network.getIfEntry2, nullptr);
    EXPECT_NE(fns.network.readAdapterDeviceInstanceId, nullptr);
    EXPECT_NE(fns.network.devicePresence, nullptr);
    EXPECT_NE(fns.numa.getNumaHighestNodeNumber, nullptr);
    EXPECT_NE(fns.numa.getNumaNodeProcessorMaskEx, nullptr);
    EXPECT_NE(fns.numa.getNumaAvailableMemoryNodeEx, nullptr);
    // getNumaNodeProcessorMask2 is null before Windows 11 and Windows Server 2022, so isn't checked.
}

// #3088: the NUMA nodes, each node's processors numbered across processor groups as the per-core
// figures are, and its available memory. Windows has no per-node total.
TEST_F(WindowsSystemProbeSeamsTest, NumaNodesSpanProcessorGroups)
{
    fake().maxPerGroup = {4, 4};
    fake().activePerGroup = {4, 4};
    fake().activeGroups = 2;
    fake().numaNodes = {
        FakeNumaNode{.masks = {groupMask(0, 0x3), groupMask(1, 0x3)}, .available = 3ULL << 30U},
        FakeNumaNode{.masks = {groupMask(0, 0xC), groupMask(1, 0xC)}, .available = 5ULL << 30U},
    };
    auto probe = makeProbe();
    EXPECT_TRUE(probe.capabilities().hasNumaNodes);
    EXPECT_FALSE(probe.capabilities().hasNumaNodeTotals);

    const SystemCounters counters = probe.read();
    ASSERT_EQ(counters.numaNodes.size(), 2U);
    EXPECT_EQ(counters.numaNodes[0].id, 0);
    EXPECT_EQ(counters.numaNodes[0].cpus, CpuAffinity::fromCpuList("0,1,4,5"));
    EXPECT_EQ(counters.numaNodes[0].memFreeBytes, 3ULL << 30U);
    EXPECT_EQ(counters.numaNodes[0].memTotalBytes, 0U) << "Windows reports no per-node total";
    EXPECT_EQ(counters.numaNodes[1].id, 1);
    EXPECT_EQ(counters.numaNodes[1].cpus, CpuAffinity::fromCpuList("2,3,6,7"));
    EXPECT_EQ(counters.numaNodes[1].memFreeBytes, 5ULL << 30U);
}

TEST_F(WindowsSystemProbeSeamsTest, NumaMaskBufferGrowsForANodeInMoreGroupsThanItHeld)
{
    // One processor group, so the probe's first buffer holds one mask; the node reports two, the second
    // for a group this machine doesn't have, which names no processor.
    fake().numaNodes = {FakeNumaNode{.masks = {groupMask(0, 0xF), groupMask(3, 0x1)}, .available = 1ULL << 30U}};
    auto probe = makeProbe();
    const SystemCounters counters = probe.read();
    ASSERT_EQ(counters.numaNodes.size(), 1U);
    EXPECT_EQ(counters.numaNodes[0].cpus, CpuAffinity::fromCpuList("0-3"));
    EXPECT_EQ(fake().numaMaskCalls, 2) << "too small once, then answered";
}

TEST_F(WindowsSystemProbeSeamsTest, NumaWithoutMask2UsesTheOneGroupMask)
{
    fake().maxPerGroup = {4, 4};
    fake().activePerGroup = {4, 4};
    fake().activeGroups = 2;
    fake().numaMask2Available = false; // Before Windows 11 and Windows Server 2022
    fake().numaNodes = {FakeNumaNode{.masks = {groupMask(1, 0xF), groupMask(0, 0xF)}, .available = 1ULL << 30U}};
    auto probe = makeProbe();
    const SystemCounters counters = probe.read();
    ASSERT_EQ(counters.numaNodes.size(), 1U);
    EXPECT_EQ(counters.numaNodes[0].cpus, CpuAffinity::fromCpuList("4-7")) << "group 1's processors follow group 0's";
}

TEST_F(WindowsSystemProbeSeamsTest, NumaListsCpuLessAndMemorylessNodesButNotGaps)
{
    fake().numaNodes = {
        FakeNumaNode{.masks = {groupMask(0, 0xF)}, .available = 0},         // Memoryless: processors, no memory free
        FakeNumaNode{.masks = {}, .available = std::nullopt},               // A gap: names no node
        FakeNumaNode{.masks = {groupMask(0, 0)}, .available = 2ULL << 30U}, // CPU-less: memory only
        FakeNumaNode{.masks = {}, .available = 0},                          // Neither: nothing to show
    };
    auto probe = makeProbe();
    const SystemCounters counters = probe.read();
    ASSERT_EQ(counters.numaNodes.size(), 2U);
    EXPECT_EQ(counters.numaNodes[0].id, 0);
    EXPECT_EQ(counters.numaNodes[0].cpus, CpuAffinity::fromCpuList("0-3"));
    EXPECT_EQ(counters.numaNodes[0].memFreeBytes, 0U);
    EXPECT_EQ(counters.numaNodes[1].id, 2) << "node numbers are kept, gaps and all";
    EXPECT_TRUE(counters.numaNodes[1].cpus.empty());
    EXPECT_EQ(counters.numaNodes[1].memFreeBytes, 2ULL << 30U);
}

TEST_F(WindowsSystemProbeSeamsTest, NumaMemoryIsReadEverySampleAndTheNodesOnlyAtTheRescanInterval)
{
    fake().numaNodes = {
        FakeNumaNode{.masks = {groupMask(0, 0x3)}, .available = 1ULL << 30U},
        FakeNumaNode{.masks = {groupMask(0, 0xC)}, .available = 2ULL << 30U},
    };
    auto probe = makeProbe();
    (void) probe.read();
    EXPECT_EQ(fake().numaMaskCalls, 2);
    EXPECT_EQ(fake().numaMemoryCalls, 2);

    // Memory moves between samples; the processor masks aren't asked for again.
    fake().numaNodes[0].available = 7ULL << 20U;
    fake().numaNodes[1].masks = {groupMask(0, 0x4)};
    SystemCounters counters = probe.read();
    EXPECT_EQ(fake().numaMaskCalls, 2);
    EXPECT_EQ(fake().numaMemoryCalls, 4);
    ASSERT_EQ(counters.numaNodes.size(), 2U);
    EXPECT_EQ(counters.numaNodes[0].memFreeBytes, 7ULL << 20U);
    EXPECT_EQ(counters.numaNodes[1].cpus, CpuAffinity::fromCpuList("2,3")) << "the last listing's processors";

    // After the rescan interval the nodes are listed again.
    fakeClock() += std::chrono::seconds(Domain::Sampling::NUMA_RESCAN_INTERVAL_SECONDS);
    counters = probe.read();
    EXPECT_EQ(fake().numaMaskCalls, 4);
    ASSERT_EQ(counters.numaNodes.size(), 2U);
    EXPECT_EQ(counters.numaNodes[1].cpus, CpuAffinity::fromCpuList("2"));
}

TEST_F(WindowsSystemProbeSeamsTest, NumaNodeWhoseMemoryStopsReadingIsLeftOut)
{
    fake().numaNodes = {
        FakeNumaNode{.masks = {groupMask(0, 0x3)}, .available = 1ULL << 30U},
        FakeNumaNode{.masks = {groupMask(0, 0xC)}, .available = 2ULL << 30U},
    };
    auto probe = makeProbe();
    (void) probe.read();
    fake().numaNodes[1].available = std::nullopt; // Removed since the listing
    const SystemCounters counters = probe.read();
    ASSERT_EQ(counters.numaNodes.size(), 1U);
    EXPECT_EQ(counters.numaNodes[0].id, 0);
}

TEST_F(WindowsSystemProbeSeamsTest, NumaIsNotReadWhenTheNodeCountDoesNotAnswer)
{
    fake().failNumaHighest = true;
    auto probe = makeProbe();
    EXPECT_FALSE(probe.capabilities().hasNumaNodes);
    const SystemCounters counters = probe.read();
    EXPECT_TRUE(counters.numaNodes.empty());
    EXPECT_EQ(fake().numaMaskCalls, 0);
    EXPECT_EQ(fake().numaMemoryCalls, 0);
}

TEST_F(WindowsSystemProbeSeamsTest, NumaIsNotReadWithoutTheCalls)
{
    WindowsSystemProbeFunctions fns = fakeFunctions();
    fns.numa = {};
    WindowsSystemProbe probe(2'000, nullptr, fns);
    EXPECT_FALSE(probe.capabilities().hasNumaNodes);
    EXPECT_TRUE(probe.read().numaNodes.empty());
}

} // namespace Platform
// NOLINTEND(misc-include-cleaner,cppcoreguidelines-pro-type-union-access,readability-non-const-parameter)
