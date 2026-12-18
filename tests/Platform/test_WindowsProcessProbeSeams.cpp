/// @file test_WindowsProcessProbeSeams.cpp
/// @brief WindowsProcessProbe against fake Win32/NT calls (#1718): the EStats network counters,
/// processor-group affinity and per-process detail failures the real APIs can't be made to show.
/// Every fake is side-effect free: the only real calls are CreateEventW for handles the probe may
/// close, and the probe's own RAM query. No process is opened, changed or ended.

#include "Domain/SamplingConfig.h"
#include "Platform/CpuAffinity.h"
#include "Platform/IUdpTrafficCollector.h"
#include "Platform/ImageSignature.h"
#include "Platform/IoPriorityTypes.h"
#include "Platform/ProcessTypes.h"
#include "Platform/UdpTrafficSamples.h"
#include "Platform/Windows/WindowsAppIdentity.h"
#include "Platform/Windows/WindowsEtwNetCollector.h"
#include "Platform/Windows/WindowsEtwNetMath.h"
#include "Platform/Windows/WindowsHandles.h"
#include "Platform/Windows/WindowsImageSignature.h"
#include "Platform/Windows/WindowsMemoryCompressionSlot.h"
#include "Platform/Windows/WindowsProcessActionsMath.h"
#include "Platform/Windows/WindowsProcessMachineMath.h"
#include "Platform/Windows/WindowsProcessProbe.h"
#include "Platform/Windows/WindowsProcessProbeMath.h"
#include "Platform/Windows/WindowsProcessSnapshotSize.h"
#include "Platform/Windows/WindowsServiceConfig.h"
#include "Platform/Windows/WindowsSocketTables.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <expected>
#include <filesystem>
#include <format>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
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
#include <winsock2.h>
#include <ws2ipdef.h>
#include <windows.h>
#include <iphlpapi.h>
#include <winternl.h>
// clang-format on

// NOLINTBEGIN(misc-include-cleaner,performance-no-int-to-ptr,cppcoreguidelines-pro-type-union-access,readability-non-const-parameter)
// Win32 types; the fakes fill OS-defined layouts (IDs stored as HANDLEs, unions) and keep the
// exact Win32 signatures.
namespace Platform
{
namespace
{

/// A UDP collector whose delivery and counters the test sets (#1492).
class FakeUdpCollector final : public IUdpTrafficCollector
{
  public:
    UdpCollectorStartResult start() override
    {
        return UdpCollectorStartResult::Started;
    }
    void stop() override
    {}
    [[nodiscard]] bool isDelivering() const override
    {
        return delivering;
    }
    [[nodiscard]] std::vector<UdpProcessTraffic> sample() override
    {
        ++samples;
        return traffic;
    }

    bool delivering = false;
    std::vector<UdpProcessTraffic> traffic;
    int samples = 0;
};

constexpr DWORD PID = 1234;
constexpr LONG STATUS_ACCESS_DENIED_NT = static_cast<LONG>(0xC0000022L);
constexpr LONG STATUS_INFO_LENGTH_MISMATCH_NT = static_cast<LONG>(0xC0000004L);

struct FakeProcess
{
    DWORD pid = PID;
    LONGLONG createTime = 133'000'000'000'000'000;
    std::wstring name = L"app.exe";
    std::vector<DWORD> threadIds;
    DWORD parentPid = 0;
    ULONG sessionId = 0;
    std::wstring directory = L"\\Device\\HarddiskVolume3\\Windows\\System32"; ///< Where its program is
    std::uint64_t workingSet = 0;                                             ///< WorkingSetSize (#5181)
};

struct FakeTcpRow
{
    DWORD state = MIB_TCP_STATE_ESTAB;
    DWORD localPort = 0; // Identifies the row to the fake EStats reads
    DWORD pid = 0;
    ULONG64 bytesIn = 0;
    ULONG64 bytesOut = 0;
};

/// What every fake returns, and what the probe asked of them. Grouped by area, not packed.
struct FakeWin // NOLINT(clang-analyzer-optin.performance.Padding)
{
    std::vector<FakeProcess> processes{FakeProcess{}};
    // Processor groups
    std::vector<DWORD> groupMaxima{8};
    std::vector<KAFFINITY> activeMasks{0xFF};
    bool failLogicalProcessorInfo = false;
    bool activeGroupsOverrun = false;  ///< Claims one more active group than the buffer holds
    bool nameOutsideSnapshot = false;  ///< Image names point outside the snapshot buffer
    std::uint32_t buildNumber = 19045; // Before threads span groups by default
    // Services (#4786): the one service there is, its process and the account it is set to run as
    DWORD servicePid = 0;
    DWORD servicePid2 = 0; ///< A second service, in this process, running as the same account
    std::wstring serviceAccount = L"CORP\\backup";
    int serviceLists = 0;
    bool failNameLookup = false;
    int nameLookups = 0;
    // Token
    bool elevated = false;
    bool failOpenToken = false;
    bool failElevation = false;
    bool tokenUserTooShort = false; ///< TokenUser reads fewer bytes than a TOKEN_USER
    /// Where the token user's SID is: whole in the bytes read, a valid one elsewhere, or claiming more than they hold
    enum class SidShape : std::uint8_t
    {
        InTheBuffer,
        OutsideTheBuffer,
        PastTheBuffer,
    };
    SidShape sidShape = SidShape::InTheBuffer;
    bool failTokenSize = false;
    bool failTokenRead = false;
    bool failLookup = false;
    std::wstring user = L"alice";
    std::wstring domain = L"PC"; ///< The account's domain LookupAccountSidW gives (#3310)
    std::optional<DWORD> sidRid; ///< The token user SID's last sub-authority; by default one per user name
    int lookupCalls = 0;
    int tokenOpens = 0; ///< OpenProcessToken calls: the owner reads, and the probe's own elevation check (#5180)
    // Process
    bool failOpenProcess = false;
    std::optional<LONGLONG> openedCreateTime; ///< The opened process's creation time; unset: the snapshot process's
    bool failProcessTimes = false;
    bool failQueryInfoOpen = false; ///< Only the PROCESS_QUERY_INFORMATION open is refused
    int openProcessCalls = 0;
    int processTimesCalls = 0;              ///< The identity checks made (#4183)
    std::vector<HANDLE> processHandlesHeld; ///< Process handles the fake OpenProcess handed out, not closed yet (#5179)
    int processHandlesClosed = 0;           ///< Of those, the ones the probe closed
    std::optional<DWORD> exitCode;          ///< What GetExitCodeProcess answers; unset: STILL_ACTIVE (#5179)
    HANDLE queryInfoHandle = nullptr;       // The last PROCESS_QUERY_INFORMATION open
    DWORD priorityClass = HIGH_PRIORITY_CLASS;
    std::wstring imagePath = L"C:\\fake\\app.exe";
    bool failImagePath = false;
    int imagePathCalls = 0;
    std::wstring commandLine = L"app.exe --flag";
    bool failStatus = false;
    bool failCommandLine = false;
    bool commandLineOutsideBuffer = false; ///< The command line's characters aren't in the returned buffer
    int commandLineReads = 0;              ///< ProcessCommandLineInformation queries (#5180)
    ULONG statusFlags = 0;                 // PROCESS_EXTENDED_BASIC_INFORMATION::Flags
    bool failPowerThrottling = false;
    ULONG powerControlMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED; // EcoQoS on: Efficiency Mode
    ULONG powerStateMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED;
    std::vector<ULONG> infoClasses; // Every NtQueryInformationProcess class asked for
    // ProcessIoPriority (#3563): the IO_PRIORITY_HINT it reads, or the NTSTATUS it fails with
    ULONG ioPriorityHint = 2; // IoPriorityNormal, every process's default
    LONG ioPriorityStatus = 0;
    bool failGdiOnLimitedHandle = false;
    bool failGdi = false;
    int gdiReads = 0; ///< GetGuiResources(GR_GDIOBJECTS) calls, on any handle
    DWORD gdiObjects = 7;
    DWORD userObjects = 2;
    bool failAffinityMask = false;
    int affinityReads = 0; ///< GetProcessAffinityMask calls
    DWORD_PTR processMask = 0b101;
    std::vector<USHORT> processGroups{0};
    bool failGroupAffinity = false;
    bool groupAffinityAlwaysTooSmall = false;
    std::map<DWORD, GROUP_AFFINITY> threadAffinities; // By thread ID, read back in ID order
    std::size_t nextThread = 0;
    DWORD threadOwnerPid = PID;
    // Architecture (#2394): IMAGE_FILE_MACHINE_* values
    std::uint16_t processMachine = MachineMath::MACHINE_AMD64;
    std::uint16_t nativeMachine = MachineMath::MACHINE_AMD64;
    int processMachineCalls = 0;
    // EStats
    bool estatsExported = true;
    bool ipv6Exported = true;
    int loadCalls = 0;
    DWORD dummySetStatus = ERROR_NOT_FOUND;
    DWORD readStatus = NO_ERROR;
    int enableCalls = 0;
    std::vector<FakeTcpRow> rows4;
    std::vector<FakeTcpRow> rows6;
    bool failTableSize = false;
    int tableFillsTooSmall = 0; // Fills that report the table grew meanwhile
    int table6Calls = 0;
    DWORD table6Status = NO_ERROR;    // What the IPv6 table call answers, unless NO_ERROR
    std::optional<DWORD> claimedRows; // The row count a table claims, when not its own
    bool failSnapshot = false;
    std::size_t snapshotPaddingBytes = 0; ///< Written after the last entry (whose link is 0): a bigger snapshot (#4277)
    int snapshotQueries = 0;
    std::vector<ULONG> snapshotLengths; ///< The buffer size each snapshot query was given, in order (#4277)
    // The detail caches' clock: still unless a test moves it, so no TTL runs out between two
    // enumerate() calls however slowly the test runs (#2054).
    std::chrono::steady_clock::time_point now;
};

FakeWin& fake()
{
    static FakeWin state;
    return state;
}

/// The total physical memory the fake probes report (#5180): fixed, so their detail TTLs, and so which sample each
/// heavy refresh lands on, are the same on every machine, not the RAM tier of the one running the tests (a 16 GB
/// machine can read as just under it, another tier). The tests that step through refreshes hold under every
/// tier's TTLs; this keeps them from depending on it.
std::uint64_t fakeTotalPhysicalMemory()
{
    constexpr std::uint64_t GIB = 1024ULL * 1024 * 1024;
    return 32 * GIB;
}

/// The heavy detail TTL the fake probes use: their pinned RAM tier's (calculateDetailTTLsFromTotalRAMBytes()).
std::chrono::milliseconds heavyTtl()
{
    return calculateDetailTTLsFromTotalRAMBytes(fakeTotalPhysicalMemory()).heavy;
}

/// The light detail TTL the fake probes use, as heavyTtl().
std::chrono::milliseconds lightTtl()
{
    return calculateDetailTTLsFromTotalRAMBytes(fakeTotalPhysicalMemory()).light;
}

HANDLE newHandle()
{
    return CreateEventW(nullptr, TRUE, FALSE, nullptr); // A real handle the probe may close
}

// --- System ---------------------------------------------------------------------------------

/// SystemProcessIdInformation: the path of a process's program, by its ID.
LONG fakeProcessPath(PVOID buffer)
{
    struct
    {
        HANDLE processId;
        UNICODE_STRING imageName;
    } information{};
    std::memcpy(&information, buffer, sizeof(information));
    const auto pid = static_cast<DWORD>(reinterpret_cast<std::uintptr_t>(information.processId));
    const auto process = std::ranges::find(fake().processes, pid, &FakeProcess::pid);
    if (process == fake().processes.end())
    {
        return STATUS_ACCESS_DENIED_NT;
    }
    const std::wstring path = process->directory + L"\\" + process->name;
    information.imageName.Length = static_cast<USHORT>(path.size() * sizeof(wchar_t));
    std::memcpy(information.imageName.Buffer, path.data(), information.imageName.Length);
    std::memcpy(buffer, &information, sizeof(information));
    return 0;
}

std::wstring fakeSystemDirectory() // NOLINT(modernize-use-string-view) - the table's signature
{
    return L"\\Device\\HarddiskVolume3\\Windows\\System32";
}

LONG NTAPI fakeNtQuerySystemInformation(ULONG infoClass, PVOID buffer, ULONG length, PULONG returnLength)
{
    constexpr ULONG PROCESS_ID_INFORMATION = 88;
    if (infoClass == PROCESS_ID_INFORMATION)
    {
        return fakeProcessPath(buffer);
    }
    ++fake().snapshotQueries;
    fake().snapshotLengths.push_back(length);
    if (fake().failSnapshot)
    {
        return STATUS_ACCESS_DENIED_NT;
    }
    const auto entrySize = [](const FakeProcess& p)
    {
        const std::size_t bytes = sizeof(SYSTEM_PROCESS_INFORMATION) + (p.threadIds.size() * sizeof(SYSTEM_THREAD_INFORMATION)) +
                                  ((p.name.size() + 1) * sizeof(wchar_t));
        return (bytes + 7U) & ~std::size_t{7};
    };
    std::size_t needed = fake().snapshotPaddingBytes;
    for (const FakeProcess& p : fake().processes)
    {
        needed += entrySize(p);
    }
    *returnLength = static_cast<ULONG>(needed);
    if (length < needed)
    {
        return STATUS_INFO_LENGTH_MISMATCH_NT;
    }
    auto* out = static_cast<std::byte*>(buffer);
    std::size_t offset = 0;
    for (std::size_t i = 0; i < fake().processes.size(); ++i)
    {
        const FakeProcess& p = fake().processes[i];
        SYSTEM_PROCESS_INFORMATION info{};
        info.NextEntryOffset = (i + 1 < fake().processes.size()) ? static_cast<ULONG>(entrySize(p)) : 0;
        info.NumberOfThreads = static_cast<ULONG>(p.threadIds.size());
        // CreateTime is in Reserved1, after WorkingSetPrivateSize, HardFaultCount,
        // NumberOfThreadsHighWatermark and CycleTime: the layout WindowsProcessProbe.cpp's
        // SystemProcessInfo static_asserts against this structure.
        constexpr std::size_t CREATE_TIME_IN_RESERVED1 = 24;
        std::memcpy(&info.Reserved1[CREATE_TIME_IN_RESERVED1], &p.createTime, sizeof(p.createTime));
        info.BasePriority = 8;
        info.UniqueProcessId = reinterpret_cast<HANDLE>(static_cast<std::uintptr_t>(p.pid));
        // The parent's PID follows the process's own; some SDKs call the field Reserved2.
        const auto parent = static_cast<std::uintptr_t>(p.parentPid);
        std::memcpy(reinterpret_cast<std::byte*>(&info) + offsetof(SYSTEM_PROCESS_INFORMATION, UniqueProcessId) + sizeof(HANDLE),
                    &parent,
                    sizeof(parent));
        info.SessionId = p.sessionId;
        info.WorkingSetSize = static_cast<SIZE_T>(p.workingSet);
        std::size_t at = offset + sizeof(SYSTEM_PROCESS_INFORMATION);
        for (const DWORD tid : p.threadIds)
        {
            SYSTEM_THREAD_INFORMATION thread{};
            thread.ClientId.UniqueThread = reinterpret_cast<HANDLE>(static_cast<std::uintptr_t>(tid));
            std::memcpy(out + at, &thread, sizeof(thread));
            at += sizeof(thread);
        }
        std::memcpy(out + at, p.name.c_str(), (p.name.size() + 1) * sizeof(wchar_t));
        static std::wstring outside = L"elsewhere.exe"; // Not in the snapshot buffer
        info.ImageName.Buffer = fake().nameOutsideSnapshot ? outside.data() : reinterpret_cast<PWSTR>(out + at);
        info.ImageName.Length = static_cast<USHORT>(p.name.size() * sizeof(wchar_t));
        std::memcpy(out + offset, &info, sizeof(info));
        offset += entrySize(p);
    }
    return 0;
}

WORD WINAPI fakeGetMaximumProcessorGroupCount()
{
    return static_cast<WORD>(fake().groupMaxima.size());
}

DWORD WINAPI fakeGetMaximumProcessorCount(WORD group)
{
    return fake().groupMaxima.at(group);
}

BOOL WINAPI fakeGetLogicalProcessorInformationEx(LOGICAL_PROCESSOR_RELATIONSHIP /*relation*/,
                                                 PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX buffer,
                                                 PDWORD bytes)
{
    constexpr std::size_t INFO_OFFSET = offsetof(SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX, Group) + offsetof(GROUP_RELATIONSHIP, GroupInfo);
    const std::size_t needed = INFO_OFFSET + (fake().activeMasks.size() * sizeof(PROCESSOR_GROUP_INFO));
    if (fake().failLogicalProcessorInfo || buffer == nullptr || *bytes < needed)
    {
        *bytes = fake().failLogicalProcessorInfo ? 0 : static_cast<DWORD>(needed);
        SetLastError(ERROR_INSUFFICIENT_BUFFER);
        return FALSE;
    }
    auto* out = reinterpret_cast<std::byte*>(buffer);
    std::memset(out, 0, needed);
    buffer->Relationship = RelationGroup;
    buffer->Size = static_cast<DWORD>(needed);
    buffer->Group.ActiveGroupCount = static_cast<WORD>(fake().activeMasks.size() + (fake().activeGroupsOverrun ? 1U : 0U));
    for (std::size_t g = 0; g < fake().activeMasks.size(); ++g)
    {
        PROCESSOR_GROUP_INFO info{};
        info.ActiveProcessorMask = fake().activeMasks[g];
        std::memcpy(out + INFO_OFFSET + (g * sizeof(info)), &info, sizeof(info));
    }
    return TRUE;
}

std::uint32_t fakeWindowsBuildNumber()
{
    return fake().buildNumber;
}

std::chrono::steady_clock::time_point fakeSteadyNow()
{
    return fake().now;
}

// --- Token ----------------------------------------------------------------------------------

BOOL WINAPI fakeOpenProcessToken(HANDLE /*process*/, DWORD /*access*/, PHANDLE token)
{
    ++fake().tokenOpens;
    if (fake().failOpenToken)
    {
        return FALSE;
    }
    *token = newHandle();
    return TRUE;
}

BOOL WINAPI fakeGetTokenInformation(HANDLE /*token*/, TOKEN_INFORMATION_CLASS infoClass, LPVOID info, DWORD length, PDWORD returned)
{
    if (infoClass == TokenElevation)
    {
        if (fake().failElevation)
        {
            return FALSE;
        }
        TOKEN_ELEVATION elevation{.TokenIsElevated = fake().elevated ? 1U : 0U};
        std::memcpy(info, &elevation, sizeof(elevation));
        return TRUE;
    }
    const DWORD needed = fake().tokenUserTooShort ? DWORD{sizeof(DWORD)} : DWORD{sizeof(TOKEN_USER) + 16};
    if (fake().failTokenSize)
    {
        *returned = 0;
        return FALSE;
    }
    if (info == nullptr || length < needed)
    {
        *returned = needed;
        SetLastError(ERROR_INSUFFICIENT_BUFFER);
        return FALSE;
    }
    if (fake().failTokenRead)
    {
        return FALSE;
    }
    if (fake().tokenUserTooShort)
    {
        return TRUE; // Read, but too short to hold a TOKEN_USER
    }
    // S-1-5-21-<rid>: revision 1, two sub-authorities, the NT authority. A user name of its own has
    // a SID of its own unless a test sets the RID, as a renamed account keeps its SID.
    auto* const sid = static_cast<std::byte*>(info) + sizeof(TOKEN_USER);
    constexpr std::array<std::byte, 8> HEADER{
        std::byte{1},
        std::byte{2},
        std::byte{0},
        std::byte{0},
        std::byte{0},
        std::byte{0},
        std::byte{0},
        std::byte{5},
    };
    const std::array<DWORD, 2> subAuthorities{21, fake().sidRid.value_or(static_cast<DWORD>(std::hash<std::wstring>{}(fake().user)))};
    std::memcpy(sid, HEADER.data(), HEADER.size());
    std::memcpy(sid + HEADER.size(), subAuthorities.data(), sizeof(subAuthorities));
    TOKEN_USER user{};
    user.User.Sid = sid;
    if (fake().sidShape == FakeWin::SidShape::PastTheBuffer)
    {
        sid[1] = std::byte{3}; // Claims three sub-authorities: four bytes more than the read holds
    }
    else if (fake().sidShape == FakeWin::SidShape::OutsideTheBuffer)
    {
        alignas(8) static std::array<std::byte, HEADER.size() + sizeof(subAuthorities)> elsewhere{};
        std::memcpy(elsewhere.data(), sid, elsewhere.size());
        user.User.Sid = elsewhere.data(); // A valid SID that isn't in the bytes read
    }
    std::memcpy(info, &user, sizeof(user));
    return TRUE;
}

BOOL WINAPI fakeLookupAccountSidW(
    LPCWSTR /*system*/, PSID /*sid*/, LPWSTR name, LPDWORD nameLength, LPWSTR domain, LPDWORD domainLength, PSID_NAME_USE /*use*/)
{
    ++fake().lookupCalls;
    if (fake().failLookup || *nameLength <= fake().user.size() || *domainLength <= fake().domain.size())
    {
        return FALSE;
    }
    std::memcpy(name, fake().user.c_str(), (fake().user.size() + 1) * sizeof(wchar_t));
    std::memcpy(domain, fake().domain.c_str(), (fake().domain.size() + 1) * sizeof(wchar_t));
    return TRUE;
}

BOOL WINAPI fakeLookupAccountNameW(
    LPCWSTR /*system*/, LPCWSTR /*name*/, PSID sid, LPDWORD sidSize, LPWSTR /*domain*/, LPDWORD /*domainLength*/, PSID_NAME_USE use)
{
    ++fake().nameLookups;
    *use = SidTypeUser;
    return fake().failNameLookup ? FALSE : CreateWellKnownSid(WinBuiltinUsersSid, nullptr, sid, sidSize);
}

// --- Process --------------------------------------------------------------------------------

HANDLE WINAPI fakeOpenProcess(DWORD access, BOOL /*inherit*/, DWORD /*pid*/)
{
    ++fake().openProcessCalls;
    // The PROCESS_QUERY_INFORMATION open is confirmed as the first is (#4183, #5179), which adds
    // PROCESS_QUERY_LIMITED_INFORMATION to it.
    const bool queryInfo = (access & PROCESS_QUERY_INFORMATION) != 0;
    if (fake().failOpenProcess || (fake().failQueryInfoOpen && queryInfo))
    {
        return nullptr;
    }
    HANDLE handle = newHandle();
    fake().processHandlesHeld.push_back(handle);
    if (queryInfo)
    {
        fake().queryInfoHandle = handle;
    }
    return handle;
}

/// The probe's CloseHandle for the process handles it keeps (#5179): counts those the fake OpenProcess handed out.
BOOL WINAPI fakeCloseHandle(HANDLE handle)
{
    if (const auto held = std::ranges::find(fake().processHandlesHeld, handle); held != fake().processHandlesHeld.end())
    {
        fake().processHandlesHeld.erase(held);
        ++fake().processHandlesClosed;
    }
    return CloseHandle(handle);
}

BOOL WINAPI fakeGetExitCodeProcess(HANDLE /*process*/, LPDWORD exitCode)
{
    *exitCode = fake().exitCode.value_or(STILL_ACTIVE);
    return TRUE;
}

BOOL WINAPI fakeGetProcessTimes(HANDLE /*process*/, LPFILETIME creation, LPFILETIME /*exit*/, LPFILETIME /*kernel*/, LPFILETIME /*user*/)
{
    ++fake().processTimesCalls;
    if (fake().failProcessTimes)
    {
        SetLastError(ERROR_ACCESS_DENIED);
        return FALSE;
    }
    const LONGLONG ticks = fake().openedCreateTime.value_or(fake().processes.front().createTime);
    creation->dwLowDateTime = static_cast<DWORD>(static_cast<ULONGLONG>(ticks) & 0xFFFFFFFFU);
    creation->dwHighDateTime = static_cast<DWORD>(static_cast<ULONGLONG>(ticks) >> 32U);
    return TRUE;
}

DWORD WINAPI fakeGetPriorityClass(HANDLE /*process*/)
{
    return fake().priorityClass;
}

BOOL WINAPI fakeQueryFullProcessImageNameW(HANDLE /*process*/, DWORD /*flags*/, LPWSTR path, PDWORD size)
{
    ++fake().imagePathCalls;
    if (fake().failImagePath)
    {
        SetLastError(ERROR_ACCESS_DENIED);
        return FALSE;
    }
    if (*size <= fake().imagePath.size())
    {
        SetLastError(ERROR_INSUFFICIENT_BUFFER);
        return FALSE;
    }
    std::memcpy(path, fake().imagePath.c_str(), (fake().imagePath.size() + 1) * sizeof(wchar_t));
    *size = static_cast<DWORD>(fake().imagePath.size());
    return TRUE;
}

/// PROCESS_EXTENDED_BASIC_INFORMATION's layout.
struct ExtendedBasicInformation
{
    SIZE_T size;
    PROCESS_BASIC_INFORMATION basicInfo;
    ULONG flags;
};
static_assert(sizeof(void*) != 8 || sizeof(ExtendedBasicInformation) == 64, "The 64-byte structure Windows fills");

/// NtQueryInformationProcess as Windows answers it (#2312): ProcessBasicInformation (class 0) fills
/// PROCESS_EXTENDED_BASIC_INFORMATION only for a buffer of exactly its size whose Size field says
/// so, and every class but class 0 and ProcessCommandLineInformation (60) refuses the buffers the
/// probe passes -- class 64, ProcessTelemetryIdInformation, among them, as the real one does.
LONG NTAPI fakeNtQueryInformationProcess(HANDLE /*process*/, ULONG infoClass, PVOID buffer, ULONG length, PULONG returned)
{
    constexpr ULONG BASIC = 0;
    constexpr ULONG COMMAND_LINE = 60;
    fake().infoClasses.push_back(infoClass);
    if (infoClass == BASIC)
    {
        if (fake().failStatus)
        {
            return STATUS_ACCESS_DENIED_NT;
        }
        ExtendedBasicInformation info{};
        if (length != sizeof(info) || static_cast<const ExtendedBasicInformation*>(buffer)->size != sizeof(info))
        {
            return STATUS_INFO_LENGTH_MISMATCH_NT;
        }
        info.size = sizeof(info);
        info.flags = fake().statusFlags;
        std::memcpy(buffer, &info, sizeof(info));
        *returned = sizeof(info);
        return 0;
    }
    if (infoClass == PROCESS_IO_PRIORITY_CLASS)
    {
        // One ULONG, as Windows reads it; refused for any other buffer size.
        if (length != sizeof(ULONG))
        {
            return STATUS_INFO_LENGTH_MISMATCH_NT;
        }
        if (fake().ioPriorityStatus < 0)
        {
            return fake().ioPriorityStatus;
        }
        std::memcpy(buffer, &fake().ioPriorityHint, sizeof(ULONG));
        *returned = sizeof(ULONG);
        return 0;
    }
    if (infoClass != COMMAND_LINE)
    {
        constexpr ULONG TELEMETRY_BYTES = 422; // What class 64 asked for on Windows 11 build 26300
        *returned = TELEMETRY_BYTES;
        return STATUS_INFO_LENGTH_MISMATCH_NT;
    }
    ++fake().commandLineReads;
    if (fake().failCommandLine)
    {
        return STATUS_ACCESS_DENIED_NT;
    }
    const std::size_t textBytes = fake().commandLine.size() * sizeof(wchar_t);
    const auto needed = static_cast<ULONG>(sizeof(UNICODE_STRING) + textBytes);
    *returned = needed;
    if (length < needed)
    {
        return STATUS_INFO_LENGTH_MISMATCH_NT;
    }
    auto* out = static_cast<std::byte*>(buffer);
    UNICODE_STRING text{};
    text.Length = static_cast<USHORT>(textBytes);
    text.MaximumLength = text.Length;
    static std::wstring outside; // Not in the caller's buffer
    outside.assign(fake().commandLine.size(), L'o');
    text.Buffer = fake().commandLineOutsideBuffer ? outside.data() : reinterpret_cast<PWSTR>(out + sizeof(UNICODE_STRING));
    std::memcpy(out, &text, sizeof(text));
    std::memcpy(out + sizeof(UNICODE_STRING), fake().commandLine.data(), textBytes);
    return 0;
}

/// GetProcessInformation(ProcessPowerThrottling): refuses any other class, size or version.
BOOL WINAPI fakeGetProcessInformation(HANDLE /*process*/, PROCESS_INFORMATION_CLASS infoClass, LPVOID info, DWORD size)
{
    if (infoClass != ProcessPowerThrottling || size != sizeof(PROCESS_POWER_THROTTLING_STATE) ||
        static_cast<const PROCESS_POWER_THROTTLING_STATE*>(info)->Version != PROCESS_POWER_THROTTLING_CURRENT_VERSION)
    {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    if (fake().failPowerThrottling)
    {
        SetLastError(ERROR_ACCESS_DENIED);
        return FALSE;
    }
    auto* state = static_cast<PROCESS_POWER_THROTTLING_STATE*>(info);
    state->ControlMask = fake().powerControlMask;
    state->StateMask = fake().powerStateMask;
    return TRUE;
}

DWORD WINAPI fakeGetGuiResources(HANDLE process, DWORD flags)
{
    if (flags == GR_GDIOBJECTS)
    {
        ++fake().gdiReads;
    }
    if (fake().failGdi || (fake().failGdiOnLimitedHandle && process != fake().queryInfoHandle))
    {
        SetLastError(ERROR_ACCESS_DENIED);
        return 0;
    }
    return (flags == GR_GDIOBJECTS) ? fake().gdiObjects : fake().userObjects;
}

BOOL WINAPI fakeGetProcessAffinityMask(HANDLE /*process*/, PDWORD_PTR processMask, PDWORD_PTR systemMask)
{
    ++fake().affinityReads; // One a heavy refresh, so it counts them (#5180)
    if (fake().failAffinityMask)
    {
        return FALSE;
    }
    *processMask = fake().processMask;
    *systemMask = fake().processMask;
    return TRUE;
}

BOOL WINAPI fakeGetProcessGroupAffinity(HANDLE /*process*/, PUSHORT count, PUSHORT groups)
{
    if (fake().failGroupAffinity)
    {
        SetLastError(ERROR_ACCESS_DENIED);
        return FALSE;
    }
    if (fake().groupAffinityAlwaysTooSmall || *count < fake().processGroups.size())
    {
        *count = static_cast<USHORT>(fake().processGroups.size() + (fake().groupAffinityAlwaysTooSmall ? 1U : 0U));
        SetLastError(ERROR_INSUFFICIENT_BUFFER);
        return FALSE;
    }
    std::ranges::copy(fake().processGroups, groups);
    *count = static_cast<USHORT>(fake().processGroups.size());
    return TRUE;
}

DWORD WINAPI fakeGetProcessId(HANDLE /*process*/)
{
    return PID;
}

HANDLE WINAPI fakeOpenThread(DWORD /*access*/, BOOL /*inherit*/, DWORD tid)
{
    return fake().threadAffinities.contains(tid) ? newHandle() : nullptr;
}

DWORD WINAPI fakeGetProcessIdOfThread(HANDLE /*thread*/)
{
    return fake().threadOwnerPid;
}

std::uint16_t fakeProcessMachine(HANDLE /*process*/)
{
    ++fake().processMachineCalls;
    return fake().processMachine;
}

std::uint16_t fakeNativeMachine()
{
    return fake().nativeMachine;
}

/// The fakes read threads in snapshot order, so the next unread thread's affinity is reported.
BOOL WINAPI fakeGetThreadGroupAffinity(HANDLE /*thread*/, PGROUP_AFFINITY affinity)
{
    if (fake().threadAffinities.empty())
    {
        return FALSE;
    }
    auto it = fake().threadAffinities.begin();
    std::advance(it, static_cast<std::ptrdiff_t>(fake().nextThread++ % fake().threadAffinities.size()));
    *affinity = it->second;
    return TRUE;
}

// --- EStats ---------------------------------------------------------------------------------

template<typename RowT>
DWORD WINAPI fakeSetEStats(RowT* row, TCP_ESTATS_TYPE /*type*/, PUCHAR /*rw*/, ULONG /*version*/, ULONG /*size*/, ULONG /*offset*/)
{
    if (row->dwLocalPort == 0) // The constructor's zeroed dummy row
    {
        return fake().dummySetStatus;
    }
    ++fake().enableCalls;
    return NO_ERROR;
}

template<typename RowT>
DWORD WINAPI fakeGetEStats(RowT* row,
                           TCP_ESTATS_TYPE /*type*/,
                           PUCHAR rw,
                           ULONG /*rwVersion*/,
                           ULONG /*rwSize*/,
                           PUCHAR /*ros*/,
                           ULONG /*rosVersion*/,
                           ULONG /*rosSize*/,
                           PUCHAR rod,
                           ULONG /*rodVersion*/,
                           ULONG /*rodSize*/)
{
    if (fake().readStatus != NO_ERROR)
    {
        return fake().readStatus;
    }
    for (const auto* rows : {&fake().rows4, &fake().rows6})
    {
        for (const FakeTcpRow& candidate : *rows)
        {
            if (candidate.localPort == row->dwLocalPort)
            {
                TCP_ESTATS_DATA_ROD_v0 data{};
                data.DataBytesIn = candidate.bytesIn;
                data.DataBytesOut = candidate.bytesOut;
                std::memcpy(rod, &data, sizeof(data));
                TCP_ESTATS_DATA_RW_v0 state{};
                state.EnableCollection = TRUE;
                std::memcpy(rw, &state, sizeof(state));
                return NO_ERROR;
            }
        }
    }
    return ERROR_NOT_FOUND;
}

WindowsProcessProbeFunctions::TcpEStats fakeLoadTcpEStats(Windows::UniqueModule& /*ownedModule*/)
{
    ++fake().loadCalls;
    if (!fake().estatsExported)
    {
        return {};
    }
    WindowsProcessProbeFunctions::TcpEStats estats{
        .getPerTcpConnectionEStats = &fakeGetEStats<MIB_TCPROW>,
        .setPerTcpConnectionEStats = &fakeSetEStats<MIB_TCPROW>,
    };
    if (fake().ipv6Exported)
    {
        estats.getPerTcp6ConnectionEStats = &fakeGetEStats<MIB_TCP6ROW>;
        estats.setPerTcp6ConnectionEStats = &fakeSetEStats<MIB_TCP6ROW>;
    }
    return estats;
}

template<typename TableT, typename RowT> DWORD fillTable(PVOID table, PDWORD size, const std::vector<FakeTcpRow>& rows)
{
    const auto needed = static_cast<DWORD>(offsetof(TableT, table) + (std::max<std::size_t>(rows.size(), 1) * sizeof(RowT)));
    if (table == nullptr || *size < needed)
    {
        *size = needed;
        return ERROR_INSUFFICIENT_BUFFER;
    }
    if (fake().tableFillsTooSmall > 0)
    {
        --fake().tableFillsTooSmall;
        *size = needed + 8192; // Connections opened since the size query
        return ERROR_INSUFFICIENT_BUFFER;
    }
    auto* out = static_cast<TableT*>(table);
    out->dwNumEntries = fake().claimedRows.value_or(static_cast<DWORD>(rows.size()));
    for (std::size_t i = 0; i < rows.size(); ++i)
    {
        RowT row{};
        row.dwState = rows[i].state;
        row.dwLocalPort = rows[i].localPort;
        row.dwOwningPid = rows[i].pid;
        std::memcpy(static_cast<std::byte*>(table) + offsetof(TableT, table) + (i * sizeof(RowT)), &row, sizeof(row));
    }
    *size = needed; // as Windows does
    return NO_ERROR;
}

DWORD WINAPI
fakeGetExtendedTcpTable(PVOID table, PDWORD size, BOOL /*order*/, ULONG family, TCP_TABLE_CLASS /*tableClass*/, ULONG /*reserved*/)
{
    if (fake().failTableSize)
    {
        return ERROR_ACCESS_DENIED;
    }
    if (family == AF_INET6)
    {
        ++fake().table6Calls;
        if (fake().table6Status != NO_ERROR)
        {
            return fake().table6Status;
        }
        return fillTable<MIB_TCP6TABLE_OWNER_PID, MIB_TCP6ROW_OWNER_PID>(table, size, fake().rows6);
    }
    return fillTable<MIB_TCPTABLE_OWNER_PID, MIB_TCPROW_OWNER_PID>(table, size, fake().rows4);
}

WindowsProcessProbeFunctions fakeFunctions()
{
    return {
        .network = {.loadTcpEStats = &fakeLoadTcpEStats, .getExtendedTcpTable = &fakeGetExtendedTcpTable},
        .system =
            {
                .ntQuerySystemInformation = &fakeNtQuerySystemInformation,
                .getMaximumProcessorGroupCount = &fakeGetMaximumProcessorGroupCount,
                .getMaximumProcessorCount = &fakeGetMaximumProcessorCount,
                .getLogicalProcessorInformationEx = &fakeGetLogicalProcessorInformationEx,
                .windowsBuildNumber = &fakeWindowsBuildNumber,
                .steadyNow = &fakeSteadyNow,
                .nativeMachine = &fakeNativeMachine,
                .kernelSystemDirectory = &fakeSystemDirectory,
                .totalPhysicalMemory = &fakeTotalPhysicalMemory,
            },
        .token =
            {
                .openProcessToken = &fakeOpenProcessToken,
                .getTokenInformation = &fakeGetTokenInformation,
                .lookupAccountSidW = &fakeLookupAccountSidW,
                .lookupAccountNameW = &fakeLookupAccountNameW,
            },
        .process =
            {
                .openProcess = &fakeOpenProcess,
                .getProcessTimes = &fakeGetProcessTimes,
                .getPriorityClass = &fakeGetPriorityClass,
                .queryFullProcessImageNameW = &fakeQueryFullProcessImageNameW,
                .ntQueryInformationProcess = &fakeNtQueryInformationProcess,
                .getProcessInformation = &fakeGetProcessInformation,
                .getGuiResources = &fakeGetGuiResources,
                .getProcessAffinityMask = &fakeGetProcessAffinityMask,
                .getProcessGroupAffinity = &fakeGetProcessGroupAffinity,
                .getProcessId = &fakeGetProcessId,
                .openThread = &fakeOpenThread,
                .getProcessIdOfThread = &fakeGetProcessIdOfThread,
                .getThreadGroupAffinity = &fakeGetThreadGroupAffinity,
                .processMachine = &fakeProcessMachine,
                .getExitCodeProcess = &fakeGetExitCodeProcess,
                .closeHandle = &fakeCloseHandle,
            },
    };
}

SC_HANDLE WINAPI fakeOpenSCManager(LPCWSTR /*machine*/, LPCWSTR /*database*/, DWORD /*access*/)
{
    return reinterpret_cast<SC_HANDLE>(std::uintptr_t{1});
}

SC_HANDLE WINAPI fakeOpenService(SC_HANDLE /*scm*/, LPCWSTR /*name*/, DWORD /*access*/)
{
    return reinterpret_cast<SC_HANDLE>(std::uintptr_t{2});
}

BOOL WINAPI fakeCloseServiceHandle(SC_HANDLE /*handle*/)
{
    return TRUE;
}

BOOL WINAPI fakeQueryServiceConfig(SC_HANDLE /*service*/, LPQUERY_SERVICE_CONFIGW config, DWORD /*size*/, LPDWORD /*needed*/)
{
    *config = {};
    config->lpServiceStartName = fake().serviceAccount.data();
    return TRUE;
}

BOOL WINAPI fakeEnumServices(SC_HANDLE /*scm*/,
                             SC_ENUM_TYPE /*info*/,
                             DWORD /*type*/,
                             DWORD /*state*/,
                             LPBYTE buffer,
                             DWORD /*size*/,
                             LPDWORD needed,
                             LPDWORD returned,
                             LPDWORD /*resume*/,
                             LPCWSTR /*group*/)
{
    ++fake().serviceLists;
    static std::wstring name = L"Backup";
    ENUM_SERVICE_STATUS_PROCESSW service{};
    service.lpServiceName = name.data();
    service.ServiceStatusProcess.dwProcessId = fake().servicePid;
    service.ServiceStatusProcess.dwCurrentState = SERVICE_RUNNING;
    std::memcpy(buffer, &service, sizeof(service));
    *returned = 1;
    if (fake().servicePid2 != 0)
    {
        static std::wstring other = L"Other";
        service.lpServiceName = other.data();
        service.ServiceStatusProcess.dwProcessId = fake().servicePid2;
        std::memcpy(buffer + sizeof(service), &service, sizeof(service));
        *returned = 2;
    }
    *needed = 0;
    return TRUE;
}

/// fakeFunctions() with a Service Control Manager, and no process that can be opened.
WindowsProcessProbeFunctions refusedFunctions()
{
    fake().failOpenProcess = true;
    WindowsProcessProbeFunctions functions = fakeFunctions();
    functions.services = Windows::ServiceConfigFunctions{
        .openService = &fakeOpenService,
        .queryServiceConfig = &fakeQueryServiceConfig,
        .closeServiceHandle = &fakeCloseServiceHandle,
        .openSCManager = &fakeOpenSCManager,
        .enumServicesStatusEx = &fakeEnumServices,
    };
    return functions;
}

class WindowsProcessProbeSeamTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        fake() = FakeWin{};
    }

    // Every probe a test made is gone by now: so is every process handle it kept (#5179).
    void TearDown() override
    {
        EXPECT_TRUE(fake().processHandlesHeld.empty()) << fake().processHandlesHeld.size() << " process handles left open";
    }

    /// One enumerate() of a fresh probe, returning the fake process's counters.
    static ProcessCounters sampleOne()
    {
        WindowsProcessProbe probe(fakeFunctions());
        return find(probe.enumerate());
    }

    static ProcessCounters find(const std::vector<ProcessCounters>& processes)
    {
        const auto it = std::ranges::find(processes, static_cast<std::int32_t>(PID), &ProcessCounters::pid);
        EXPECT_NE(it, processes.end());
        return (it != processes.end()) ? *it : ProcessCounters{};
    }

    /// Elevated, with EStats exported and two IPv4 connections of one process (one more listening)
    /// and one IPv6 connection of another.
    static void useWorkingEStats()
    {
        fake().elevated = true;
        fake().rows4 = {
            {.localPort = 1, .pid = 10, .bytesIn = 100, .bytesOut = 10},
            {.localPort = 2, .pid = 10, .bytesIn = 200, .bytesOut = 20},
            {.state = MIB_TCP_STATE_LISTEN, .localPort = 3, .pid = 10},
        };
        fake().rows6 = {{.localPort = 4, .pid = 20, .bytesIn = 400, .bytesOut = 40}, {.state = MIB_TCP_STATE_TIME_WAIT, .localPort = 5}};
    }
};

// --- Owners worked out (#4786) ----------------------------------------------------------------

TEST_F(WindowsProcessProbeSeamTest, AServicesProcessThatCantBeOpenedHasItsServicesAccount)
{
    fake().servicePid = PID;
    fake().user = L"backup"; // The account's SID, named
    fake().domain = L"CORP";
    WindowsProcessProbe probe(refusedFunctions());
    for (int sample = 0; sample < 3; ++sample)
    {
        const ProcessCounters process = find(probe.enumerate());
        EXPECT_EQ(process.user, "backup");
        EXPECT_EQ(process.userDomain, "CORP");
        EXPECT_TRUE(process.userInferred);
    }
    EXPECT_EQ(fake().serviceLists, 1) << "kept, not worked out each sample";
}

TEST_F(WindowsProcessProbeSeamTest, AServicesAccountThatCantBeFoundIsLookedUpSeldom)
{
    // Each look can wait seconds for a domain controller, and delays the sample.
    fake().servicePid = PID;
    fake().failNameLookup = true;
    WindowsProcessProbe probe(refusedFunctions());
    for (int sample = 0; sample < 3; ++sample)
    {
        EXPECT_TRUE(find(probe.enumerate()).user.empty());
    }
    EXPECT_EQ(fake().nameLookups, 1);

    fake().failNameLookup = false;
    fake().user = L"backup";
    fake().now += std::chrono::seconds{Domain::Sampling::OPEN_REFUSED_RETRY_SECONDS};
    EXPECT_EQ(find(probe.enumerate()).user, "backup");
    EXPECT_EQ(fake().nameLookups, 2);
}

TEST_F(WindowsProcessProbeSeamTest, AnAccountReadFromTheProcessReplacesTheOneWorkedOut)
{
    fake().servicePid = PID;
    fake().user = L"backup";
    WindowsProcessProbe probe(refusedFunctions());
    EXPECT_TRUE(find(probe.enumerate()).userInferred);

    fake().failOpenProcess = false;
    fake().failOpenToken = true; // Opened, but its token refused: still the one worked out
    fake().now += std::chrono::hours{1};
    EXPECT_EQ(find(probe.enumerate()).user, "backup");

    fake().failOpenToken = false;
    fake().user = L"alice";
    fake().now += std::chrono::hours{1};
    const ProcessCounters process = find(probe.enumerate());
    EXPECT_EQ(process.user, "alice");
    EXPECT_EQ(process.userDomain, "PC");
    EXPECT_FALSE(process.userInferred);
}

// #5180: an owner only worked out isn't final. The process's own token is read on each heavy refresh until a read
// succeeds, and from then on it isn't read again.
TEST_F(WindowsProcessProbeSeamTest, AWorkedOutOwnerHasTheProcesssOwnReadTriedUntilOneSucceeds)
{
    fake().servicePid = PID;
    fake().user = L"backup";
    WindowsProcessProbe probe(refusedFunctions());
    EXPECT_TRUE(find(probe.enumerate()).userInferred);

    fake().failOpenProcess = false;
    fake().failOpenToken = true; // Opened, but its token refused
    const int opens = fake().tokenOpens;
    for (int refresh = 1; refresh <= 3; ++refresh)
    {
        fake().now += std::chrono::hours{1};
        const ProcessCounters process = find(probe.enumerate());
        EXPECT_EQ(process.user, "backup");
        EXPECT_TRUE(process.userInferred);
        EXPECT_EQ(fake().tokenOpens, opens + refresh) << "tried again on each heavy refresh";
    }

    fake().failOpenToken = false;
    fake().user = L"alice";
    fake().now += std::chrono::hours{1};
    EXPECT_EQ(find(probe.enumerate()).user, "alice");
    EXPECT_EQ(fake().tokenOpens, opens + 4);

    fake().user = L"bob"; // Its account renamed: the name follows, through the account name cache
    for (int refresh = 0; refresh < 3; ++refresh)
    {
        fake().now += std::chrono::hours{1};
        const ProcessCounters process = find(probe.enumerate());
        EXPECT_EQ(process.user, "bob");
        EXPECT_FALSE(process.userInferred);
    }
    EXPECT_EQ(fake().tokenOpens, opens + 4) << "the token read once it gave the SID, never again";
}

TEST_F(WindowsProcessProbeSeamTest, AProcessThatCanBeReadIsNeverWorkedOut)
{
    fake().servicePid = PID;
    const WindowsProcessProbeFunctions functions = refusedFunctions();
    fake().failOpenProcess = false;
    WindowsProcessProbe probe(functions);
    const ProcessCounters process = find(probe.enumerate());
    EXPECT_EQ(process.user, "alice");
    EXPECT_FALSE(process.userInferred);
    EXPECT_EQ(fake().serviceLists, 0);
}

TEST_F(WindowsProcessProbeSeamTest, AProcessWithNoServiceIsLookedAtInItsFirstSamplesThenSeldom)
{
    WindowsProcessProbe probe(refusedFunctions());
    for (int sample = 0; sample < 6; ++sample)
    {
        const ProcessCounters process = find(probe.enumerate());
        EXPECT_TRUE(process.user.empty());
        EXPECT_FALSE(process.userInferred);
    }
    EXPECT_EQ(fake().serviceLists, 1) << "the list kept: the process started before it was read (#5228)";

    // Its next look after the list's refresh reads the list again.
    fake().servicePid = PID;
    fake().user = L"backup";
    static_assert(Domain::Sampling::SERVICE_LIST_REFRESH_SECONDS >= Domain::Sampling::OPEN_REFUSED_RETRY_SECONDS);
    fake().now += std::chrono::seconds{Domain::Sampling::OPEN_REFUSED_RETRY_SECONDS};
    EXPECT_TRUE(find(probe.enumerate()).user.empty());
    fake().now += std::chrono::seconds{Domain::Sampling::SERVICE_LIST_REFRESH_SECONDS};
    EXPECT_EQ(find(probe.enumerate()).user, "backup");
    EXPECT_EQ(fake().serviceLists, 2);
}

TEST_F(WindowsProcessProbeSeamTest, DwmIsNamedByItsSessionOnlyWhenWinlogonStartedIt)
{
    constexpr DWORD WINLOGON_PID = 500;
    fake().user = L"DWM-1";
    fake().domain = L"Window Manager";
    fake().processes = {
        {.pid = PID, .name = L"dwm.exe", .threadIds = {}, .parentPid = WINLOGON_PID, .sessionId = 1},
        {.pid = WINLOGON_PID, .name = L"winlogon.exe", .threadIds = {}, .sessionId = 1},
    };
    {
        WindowsProcessProbe probe(refusedFunctions());
        const ProcessCounters process = find(probe.enumerate());
        EXPECT_EQ(process.user, "DWM-1");
        EXPECT_EQ(process.userDomain, "Window Manager");
        EXPECT_TRUE(process.userInferred);
    }
    // A later process that got the parent's number isn't the parent.
    fake().processes[1].createTime = fake().processes[0].createTime + 1;
    EXPECT_TRUE(find(WindowsProcessProbe(refusedFunctions()).enumerate()).user.empty());

    fake().processes[1] = {.pid = WINLOGON_PID, .name = L"explorer.exe", .threadIds = {}, .sessionId = 1};
    EXPECT_TRUE(find(WindowsProcessProbe(refusedFunctions()).enumerate()).user.empty());

    // Another user's programs, named as Windows' are: the parent alone, then both.
    const std::wstring elsewhere = L"\\Device\\HarddiskVolume3\\Users\\eve";
    fake().processes[1] = {.pid = WINLOGON_PID, .name = L"winlogon.exe", .threadIds = {}, .sessionId = 1, .directory = elsewhere};
    EXPECT_TRUE(find(WindowsProcessProbe(refusedFunctions()).enumerate()).user.empty());
    fake().processes[0].directory = elsewhere;
    EXPECT_TRUE(find(WindowsProcessProbe(refusedFunctions()).enumerate()).user.empty());
}

// --- Per-process details ----------------------------------------------------------------------

TEST_F(WindowsProcessProbeSeamTest, EveryDetailIsReadWhenEveryCallSucceeds)
{
    const ProcessCounters process = sampleOne();
    EXPECT_EQ(process.name, "app.exe");
    EXPECT_EQ(process.user, "alice");
    EXPECT_EQ(process.userDomain, "PC"); // Kept beside the user name, for Group: User (#3310)
    EXPECT_EQ(process.command, "app.exe --flag");
    EXPECT_EQ(process.status, "Efficiency Mode");
    EXPECT_EQ(process.gdiObjectCount, 7);
    EXPECT_EQ(process.processType, "App");
    EXPECT_EQ(process.priorityClass, PriorityClass::High);
    EXPECT_EQ(process.nice, priorityClassToNice(HIGH_PRIORITY_CLASS));
    EXPECT_EQ(process.cpuAffinity, CpuAffinity::fromMask(0b101));
    EXPECT_EQ(fake().openProcessCalls, 1);
}

TEST_F(WindowsProcessProbeSeamTest, AnUnopenableProcessKeepsItsNameAndNothingElse)
{
    fake().failOpenProcess = true;
    const ProcessCounters process = sampleOne();
    EXPECT_EQ(process.command, "[app.exe]");
    EXPECT_TRUE(process.user.empty());
    EXPECT_TRUE(process.processType.empty());
    EXPECT_FALSE(process.gdiObjectCount.has_value());
    EXPECT_TRUE(process.cpuAffinity.empty());
}

// #4183: the PID was reused between the snapshot and the open, so the process opened isn't the row's.
TEST_F(WindowsProcessProbeSeamTest, AReusedPidsDetailsAreNotCachedOnTheExitedProcesssRow)
{
    fake().openedCreateTime = fake().processes.front().createTime + 1;
    WindowsProcessProbe probe(fakeFunctions());
    const ProcessCounters process = find(probe.enumerate());
    EXPECT_EQ(process.command, "[app.exe]");
    EXPECT_TRUE(process.user.empty());
    EXPECT_TRUE(process.processType.empty());
    EXPECT_TRUE(process.architecture.empty());
    EXPECT_FALSE(process.gdiObjectCount.has_value());
    EXPECT_EQ(fake().imagePathCalls, 0) << "the new process's image path is never read";
    EXPECT_EQ(fake().lookupCalls, 0) << "nor its owner";
    EXPECT_TRUE(process.status.empty());
}

TEST_F(WindowsProcessProbeSeamTest, AProcessWhoseCreationTimeCantBeReadIsNotReadEither)
{
    fake().failProcessTimes = true;
    const ProcessCounters process = sampleOne();
    EXPECT_EQ(process.command, "[app.exe]");
    EXPECT_TRUE(process.user.empty());
    EXPECT_EQ(fake().imagePathCalls, 0);
}

TEST_F(WindowsProcessProbeSeamTest, AMatchingCreationTimeReadsEveryDetail)
{
    fake().openedCreateTime = fake().processes.front().createTime;
    const ProcessCounters process = sampleOne();
    EXPECT_EQ(process.user, "alice");
    EXPECT_EQ(process.command, "app.exe --flag");
}

TEST_F(WindowsProcessProbeSeamTest, EachFailedOwnerStepLeavesOnlyTheUserMissing)
{
    for (bool FakeWin::* const failure :
         {&FakeWin::failOpenToken, &FakeWin::failTokenSize, &FakeWin::failTokenRead, &FakeWin::tokenUserTooShort, &FakeWin::failLookup})
    {
        fake() = FakeWin{};
        fake().*failure = true;
        const ProcessCounters process = sampleOne();
        EXPECT_TRUE(process.user.empty());
        EXPECT_EQ(process.command, "app.exe --flag");
        EXPECT_EQ(process.processType, "App");
    }
}

TEST_F(WindowsProcessProbeSeamTest, AnUnreadableCommandLineFallsBackToTheImagePathThenTheName)
{
    fake().failCommandLine = true;
    EXPECT_EQ(sampleOne().command, "C:\\fake\\app.exe");

    fake().failImagePath = true;
    const ProcessCounters process = sampleOne();
    EXPECT_EQ(process.command, "[app.exe]");
    EXPECT_EQ(process.processType, "App"); // From its USER objects, which need no path
}

TEST_F(WindowsProcessProbeSeamTest, AnEmptyOrMisplacedCommandLineFallsBackToTheImagePath)
{
    fake().commandLine.clear(); // Read, but with no characters
    EXPECT_EQ(sampleOne().command, "C:\\fake\\app.exe");

    fake().commandLine = L"app.exe --flag";
    fake().commandLineOutsideBuffer = true; // Its characters aren't where the header says
    EXPECT_EQ(sampleOne().command, "C:\\fake\\app.exe");
}

TEST_F(WindowsProcessProbeSeamTest, AnImageNameOutsideTheSnapshotIsNotRead)
{
    fake().nameOutsideSnapshot = true;
    const ProcessCounters process = sampleOne();
    EXPECT_TRUE(process.name.empty());
    EXPECT_EQ(process.command, "app.exe --flag"); // The details don't need the name
}

TEST_F(WindowsProcessProbeSeamTest, ACreateTimeBeforeTheUnixEpochHasNoStartTime)
{
    fake().processes.front().createTime = 10'000'000; // One second into 1601
    const ProcessCounters process = sampleOne();
    EXPECT_EQ(process.startTimeTicks, 10'000'000U);
    EXPECT_EQ(process.startTimeEpoch, 0U);
    EXPECT_EQ(process.user, "alice"); // Still a real create time: the details are read and cached
}

TEST_F(WindowsProcessProbeSeamTest, TheSystemProcessIsAWindowsProcessWhateverItOwns)
{
    fake().processes.push_back(FakeProcess{.pid = 4, .name = L"System", .threadIds = {}});
    WindowsProcessProbe probe(fakeFunctions());
    const std::vector<ProcessCounters> processes = probe.enumerate();
    const auto system = std::ranges::find(processes, 4, &ProcessCounters::pid);
    ASSERT_NE(system, processes.end());
    EXPECT_EQ(system->processType, "Windows Process"); // Its USER objects (2) don't make it an App
    EXPECT_EQ(find(processes).processType, "App");
}

TEST_F(WindowsProcessProbeSeamTest, LongImagePathsAndCommandLinesGrowTheirBuffers)
{
    fake().imagePath = L"C:\\" + std::wstring(400, L'p') + L"\\app.exe";
    fake().commandLine = L"app.exe " + std::wstring(3000, L'x');
    fake().failCommandLine = false;
    const ProcessCounters process = sampleOne();
    EXPECT_EQ(process.command.size(), 3008U);

    fake().failCommandLine = true;
    EXPECT_EQ(sampleOne().command.size(), fake().imagePath.size());
}

TEST_F(WindowsProcessProbeSeamTest, StatusIsReadThroughProcessBasicInformationNotTheTelemetryClass)
{
    // #2312: the status was asked for with class 64, ProcessTelemetryIdInformation, which refuses
    // the extended-basic buffer, so a frozen process never read as Suspended.
    fake().powerControlMask = 0;
    fake().powerStateMask = 0;
    fake().statusFlags = EXTENDED_BASIC_IS_FROZEN;
    EXPECT_EQ(sampleOne().status, "Suspended");
    EXPECT_NE(std::ranges::find(fake().infoClasses, ULONG{0}), fake().infoClasses.end());
    EXPECT_EQ(std::ranges::find(fake().infoClasses, ULONG{64}), fake().infoClasses.end());
}

TEST_F(WindowsProcessProbeSeamTest, EfficiencyModeIsEcoQosNotTheBackgroundFlag)
{
    // #2312: IsBackground (0x20) was taken for Efficiency Mode; it is execution-speed throttling.
    fake().statusFlags = 0x20; // IsBackground
    fake().powerControlMask = 0;
    fake().powerStateMask = 0;
    EXPECT_TRUE(sampleOne().status.empty());

    fake().statusFlags = 0;
    fake().powerControlMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED;
    fake().powerStateMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED;
    EXPECT_EQ(sampleOne().status, "Efficiency Mode");

    fake().powerStateMask = 0; // Taken control of, but switched off (HighQoS)
    EXPECT_TRUE(sampleOne().status.empty());
}

TEST_F(WindowsProcessProbeSeamTest, SuspendedWinsOverEfficiencyMode)
{
    fake().statusFlags = EXTENDED_BASIC_IS_FROZEN;
    EXPECT_EQ(sampleOne().status, "Suspended");
}

TEST_F(WindowsProcessProbeSeamTest, EachStatusReadStandsWithoutTheOther)
{
    fake().failStatus = true; // No extended basic information: power throttling still read
    EXPECT_EQ(sampleOne().status, "Efficiency Mode");

    fake().failStatus = false;
    fake().failPowerThrottling = true; // No power throttling: IsFrozen still read
    fake().statusFlags = EXTENDED_BASIC_IS_FROZEN;
    EXPECT_EQ(sampleOne().status, "Suspended");
}

// #3084: a process with a hung window is Not responding, from the one window walk a sample makes; the others
// aren't, and without the walk (null) none is. The Status the probe read stays as it was: Domain words it.
TEST_F(WindowsProcessProbeSeamTest, AProcessWithAHungWindowIsNotRespondingFromTheSamplesWindowWalk)
{
    EXPECT_FALSE(sampleOne().notResponding) << "no walk: never Not responding";

    static int walks = 0;
    walks = 0;
    WindowsProcessProbeFunctions functions = fakeFunctions();
    functions.system.topLevelWindows = [](std::vector<Windows::TopLevelWindow>& windows)
    {
        ++walks;
        windows = {
            {.hungPid = PID + 1000, .hung = true},
            {.hungPid = 3, .hung = true},
            {.hungPid = PID}, // A ghost (DWM's) standing in for this process's hung window
            {},               // A window that answers
        };
    };
    WindowsProcessProbe probe(functions);
    const std::vector<ProcessCounters> processes = probe.enumerate();
    EXPECT_TRUE(find(processes).notResponding);
    EXPECT_EQ(find(processes).status, "Efficiency Mode");
    EXPECT_EQ(walks, 1) << "one walk a sample, whatever the process count";
    for (const ProcessCounters& other : processes)
    {
        if (std::cmp_not_equal(other.pid, PID))
        {
            EXPECT_FALSE(other.notResponding) << other.pid;
        }
    }

    functions.system.topLevelWindows = [](std::vector<Windows::TopLevelWindow>& windows)
    {
        windows = {{}};
    };
    WindowsProcessProbe answering(functions);
    EXPECT_FALSE(find(answering.enumerate()).notResponding);
}

// #4753: PID 0 comes with no image name. It is the System Idle Process, as Task Manager names it, not Toolhelp's
// "[System Process]", and its CPU time is marked as the CPUs' idle time; no other process is.
TEST_F(WindowsProcessProbeSeamTest, PidZeroIsTheSystemIdleProcessAndItsCpuTimeIsIdle)
{
    fake().processes = {FakeProcess{.pid = 0, .createTime = 0, .name = L"", .threadIds = {}}, FakeProcess{}};
    WindowsProcessProbe probe(fakeFunctions());
    for (int sample = 0; sample < 2; ++sample) // the second from the detail cache's path
    {
        const std::vector<ProcessCounters> processes = probe.enumerate();
        const auto idle = std::ranges::find_if(processes, [](const ProcessCounters& p) { return p.pid == 0; });
        ASSERT_NE(idle, processes.end());
        EXPECT_EQ(idle->name, "System Idle Process");
        EXPECT_TRUE(idle->cpuTimeIsIdle);
        EXPECT_EQ(idle->state, 'I');
        EXPECT_EQ(find(processes).name, "app.exe");
        EXPECT_FALSE(find(processes).cpuTimeIsIdle);
    }
}

// The real walk, over this desktop's windows: sorted and unique, whatever it finds (this test hangs nothing).
TEST(WindowsHungWindowsTest, TheRealWalkIsSortedAndUnique)
{
    std::vector<Windows::TopLevelWindow> windows{{.window = nullptr, .hungPid = 42}};
    WindowsProcessDetailReads::topLevelWindows(windows);
    EXPECT_EQ(std::ranges::find(windows, nullptr, &Windows::TopLevelWindow::window), windows.end())
        << "what was in the vector before is cleared";
    std::vector<std::uint32_t> pids{42, 7, 7};
    WindowsProcessDetailReads::hungWindowProcesses(windows, pids);
    EXPECT_TRUE(std::ranges::is_sorted(pids));
    EXPECT_EQ(std::ranges::adjacent_find(pids), pids.end());
    EXPECT_EQ(std::ranges::find(pids, 42U), pids.end()) << "what was in the vector before is cleared";
    EXPECT_EQ(WindowsProcessProbe::systemFunctions().system.topLevelWindows, &WindowsProcessDetailReads::topLevelWindows);
}

// #3705: the hung processes come from the shared walk's windows, a ghost's as the process it stands in for.
TEST(WindowsHungWindowsTest, TheHungProcessesAreEveryWindowsHungPidSortedAndUnique)
{
    const std::vector<Windows::TopLevelWindow> windows{
        {.hungPid = 9, .hung = true},
        {},
        {.hungPid = 9}, // A ghost for 9's hung window
        {.hungPid = 5, .hung = true},
    };
    std::vector<std::uint32_t> pids{100};
    WindowsProcessDetailReads::hungWindowProcesses(windows, pids);
    EXPECT_EQ(pids, (std::vector<std::uint32_t>{5, 9}));
    WindowsProcessDetailReads::hungWindowProcesses({}, pids);
    EXPECT_TRUE(pids.empty());
}

TEST_F(WindowsProcessProbeSeamTest, AnUnreadableStatusKeepsTheLastOneRead)
{
    WindowsProcessProbe probe(fakeFunctions());
    EXPECT_EQ(find(probe.enumerate()).status, "Efficiency Mode");

    fake().failStatus = true;
    fake().failPowerThrottling = true;
    fake().now += std::chrono::hours(1); // Past every TTL, so the status is read again
    const ProcessCounters process = find(probe.enumerate());
    EXPECT_EQ(process.status, "Efficiency Mode"); // Unknown is not "nothing to show"
    EXPECT_EQ(process.user, "alice");

    EXPECT_TRUE(sampleOne().status.empty()); // A process never read has no status
}

// --- I/O priority hint (#3563) ---------------------------------------------------------------

/// The I/O priority the probe reads for @p hint: the hint itself, in the WindowsHint class.
std::optional<IoPriority> hintPriority(IoPriorityHint hint)
{
    return IoPriority{.ioClass = IoPriorityClass::WindowsHint, .level = static_cast<std::int32_t>(hint)};
}

/// The ProcessIoPriority reads the probe has made so far.
std::ptrdiff_t ioPriorityReads()
{
    return std::ranges::count(fake().infoClasses, PROCESS_IO_PRIORITY_CLASS);
}

TEST_F(WindowsProcessProbeSeamTest, EachHintIsReadForTheIoPriorityColumnOnTheHandleAlreadyOpen)
{
    for (const IoPriorityHint hint :
         {IoPriorityHint::VeryLow, IoPriorityHint::Low, IoPriorityHint::Normal, IoPriorityHint::High, IoPriorityHint::Critical})
    {
        fake() = FakeWin{};
        fake().ioPriorityHint = static_cast<ULONG>(hint);
        WindowsProcessProbe probe(fakeFunctions());
        EXPECT_TRUE(probe.capabilities().hasIoPriority);
        const ProcessCounters process = find(probe.enumerate());
        EXPECT_EQ(process.ioPriority, hintPriority(hint)) << static_cast<int>(hint);
        EXPECT_EQ(ioPriorityReads(), 1);
        EXPECT_EQ(fake().openProcessCalls, 1) << "no handle of its own";
    }
}

TEST_F(WindowsProcessProbeSeamTest, ADeniedIoPriorityReadIsUnknownAndTheOtherDetailsStillRead)
{
    fake().ioPriorityStatus = STATUS_ACCESS_DENIED_NT; // The System process, a protected one
    const ProcessCounters process = sampleOne();
    EXPECT_FALSE(process.ioPriority.has_value()) << "the dash, never a guessed Normal";
    EXPECT_EQ(process.user, "alice");
    EXPECT_EQ(process.status, "Efficiency Mode");
}

TEST_F(WindowsProcessProbeSeamTest, AHintWindowsDoesNotDefineIsUnknown)
{
    fake().ioPriorityHint = 5; // MaxIoPriorityTypes
    EXPECT_FALSE(sampleOne().ioPriority.has_value());
    fake().ioPriorityHint = 0xFFFFFFFFU;
    EXPECT_FALSE(sampleOne().ioPriority.has_value());
}

TEST_F(WindowsProcessProbeSeamTest, AnUnopenableProcessHasNoIoPriority)
{
    fake().failOpenProcess = true;
    EXPECT_FALSE(sampleOne().ioPriority.has_value());
    EXPECT_EQ(ioPriorityReads(), 0);
}

TEST_F(WindowsProcessProbeSeamTest, WithoutNtQueryInformationProcessTheIoPriorityIsNotClaimed)
{
    WindowsProcessProbeFunctions functions = fakeFunctions();
    functions.process.ntQueryInformationProcess = nullptr;
    WindowsProcessProbe probe(functions);
    EXPECT_FALSE(probe.capabilities().hasIoPriority);
    EXPECT_FALSE(find(probe.enumerate()).ioPriority.has_value());
}

TEST_F(WindowsProcessProbeSeamTest, TheIoPriorityIsReadOnTheLightCadenceAndAFailedRereadIsUnknown)
{
    WindowsProcessProbe probe(fakeFunctions());
    EXPECT_EQ(find(probe.enumerate()).ioPriority, hintPriority(IoPriorityHint::Normal));

    // Before the light TTL: the cached hint, with no read and no handle.
    fake().ioPriorityHint = static_cast<ULONG>(IoPriorityHint::Low);
    EXPECT_EQ(find(probe.enumerate()).ioPriority, hintPriority(IoPriorityHint::Normal));
    EXPECT_EQ(ioPriorityReads(), 1);
    EXPECT_EQ(fake().openProcessCalls, 1);

    // Past it: read again, on the handle the light details keep (#5179).
    fake().now += std::chrono::hours(1);
    EXPECT_EQ(find(probe.enumerate()).ioPriority, hintPriority(IoPriorityHint::Low));
    EXPECT_EQ(ioPriorityReads(), 2);
    EXPECT_EQ(fake().openProcessCalls, 1);

    // A read refused later is unknown, not the hint read before.
    fake().ioPriorityStatus = STATUS_ACCESS_DENIED_NT;
    fake().now += std::chrono::hours(1);
    EXPECT_FALSE(find(probe.enumerate()).ioPriority.has_value());
    EXPECT_FALSE(find(probe.enumerate()).ioPriority.has_value()) << "and the cache keeps it unknown";
}

TEST_F(WindowsProcessProbeSeamTest, NoNtQueryInformationProcessLeavesTheCommandLineAndFrozenStateUnread)
{
    WindowsProcessProbeFunctions functions = fakeFunctions();
    functions.process.ntQueryInformationProcess = nullptr;
    fake().statusFlags = EXTENDED_BASIC_IS_FROZEN; // Not read without it
    WindowsProcessProbe probe(functions);
    const ProcessCounters process = find(probe.enumerate());
    EXPECT_EQ(process.status, "Efficiency Mode"); // Power throttling needs no ntdll
    EXPECT_EQ(process.command, "C:\\fake\\app.exe");
}

TEST_F(WindowsProcessProbeSeamTest, ARefusedGdiReadIsRetriedWithQueryInformation)
{
    fake().failGdiOnLimitedHandle = true;
    const ProcessCounters process = sampleOne();
    EXPECT_EQ(process.gdiObjectCount, 7);
    EXPECT_EQ(process.processType, "App");
    EXPECT_EQ(fake().openProcessCalls, 2);

    fake().failGdi = true;
    const ProcessCounters unreadable = sampleOne();
    EXPECT_FALSE(unreadable.gdiObjectCount.has_value());
    EXPECT_TRUE(unreadable.processType.empty()); // Unknown: it may own windows

    // The retry's own open refused: no count, and the type is unknown too.
    fake().failGdi = false;
    fake().failQueryInfoOpen = true;
    fake().queryInfoHandle = nullptr; // Closed with the last probe: the next limited open may get its value
    const ProcessCounters unopenable = sampleOne();
    EXPECT_FALSE(unopenable.gdiObjectCount.has_value());
    EXPECT_TRUE(unopenable.processType.empty());
    EXPECT_EQ(unopenable.user, "alice");
}

TEST_F(WindowsProcessProbeSeamTest, ProcessTypeFromThePathWhenThereAreNoWindows)
{
    fake().userObjects = 0;
    EXPECT_EQ(sampleOne().processType, "Background Process");
    fake().imagePath = L"C:\\Windows\\System32\\svchost.exe";
    EXPECT_EQ(sampleOne().processType, "Windows Process");
}

TEST_F(WindowsProcessProbeSeamTest, AFailedPriorityReadIsNormal)
{
    fake().priorityClass = 0; // GetPriorityClass failed
    const ProcessCounters process = sampleOne();
    EXPECT_EQ(process.nice, priorityClassToNice(0));
    EXPECT_EQ(process.priorityClass, toPriorityClass(0));
    EXPECT_EQ(process.user, "alice");
}

TEST_F(WindowsProcessProbeSeamTest, AReusedPidIsReadAgainButTheSameProcessIsCached)
{
    WindowsProcessProbe probe(fakeFunctions());
    EXPECT_EQ(find(probe.enumerate()).user, "alice");

    fake().user = L"bob";
    EXPECT_EQ(find(probe.enumerate()).user, "alice"); // Same process: the heavy TTL holds
    EXPECT_EQ(fake().openProcessCalls, 1);

    fake().processes.front().createTime += 1; // The PID now belongs to a new process
    EXPECT_EQ(find(probe.enumerate()).user, "bob");
    EXPECT_EQ(fake().openProcessCalls, 2);
}

TEST_F(WindowsProcessProbeSeamTest, TheSameProcessIsReadAgainOnceItsTtlsRunOut)
{
    WindowsProcessProbe probe(fakeFunctions());
    EXPECT_EQ(find(probe.enumerate()).command, "app.exe --flag");
    fake().commandLine = L"app.exe --other";
    fake().gdiObjects = 11;

    // An hour on is past the light and heavy TTLs whatever this machine's RAM tier makes them, and past the command
    // line's refresh.
    fake().now += std::chrono::hours(1);
    const ProcessCounters process = find(probe.enumerate());
    EXPECT_EQ(process.command, "app.exe --other");
    EXPECT_EQ(process.gdiObjectCount, 11);
    EXPECT_EQ(fake().openProcessCalls, 1) << "read again through the handle kept from the first open (#5179)";
}

// --- The kept process handle (#5179) -----------------------------------------------------------

/// The default fake process, under another PID.
FakeProcess processWithPid(DWORD pid)
{
    FakeProcess process;
    process.pid = pid;
    return process;
}

// Opened and confirmed once; every later light and heavy refresh reads through the same handle.
TEST_F(WindowsProcessProbeSeamTest, LaterRefreshesReadThroughTheKeptHandleWithoutOpeningOrCheckingAgain)
{
    WindowsProcessProbe probe(fakeFunctions());
    EXPECT_EQ(find(probe.enumerate()).user, "alice");
    EXPECT_EQ(fake().openProcessCalls, 1);
    EXPECT_EQ(fake().processTimesCalls, 1);
    ASSERT_EQ(fake().processHandlesHeld.size(), 1U);
    HANDLE kept = fake().processHandlesHeld.front();

    fake().commandLine = L"app.exe --other";
    fake().gdiObjects = 11;
    for (int sample = 0; sample < 5; ++sample)
    {
        fake().now += std::chrono::hours(1); // Past every TTL: light and heavy details both read
        const ProcessCounters process = find(probe.enumerate());
        EXPECT_EQ(process.command, "app.exe --other");
        EXPECT_EQ(process.gdiObjectCount, 11);
    }
    EXPECT_EQ(fake().openProcessCalls, 1) << "no open after the first";
    EXPECT_EQ(fake().processTimesCalls, 1) << "no identity check after the first";
    ASSERT_EQ(fake().processHandlesHeld.size(), 1U);
    EXPECT_EQ(fake().processHandlesHeld.front(), kept);
    EXPECT_EQ(fake().processHandlesClosed, 0);
}

// A process that exits while its handle is kept: the handle is closed at once, nothing is opened again for it, and
// its row keeps what was read before (the snapshot doesn't list an exited process; this is a Windows that does).
// Once the snapshot drops it, its entry goes: the same {pid, start time} listed again would be a new entry.
TEST_F(WindowsProcessProbeSeamTest, AnExitedProcesssKeptHandleIsClosedAndItsEntryPruned)
{
    WindowsProcessProbe probe(fakeFunctions());
    EXPECT_EQ(find(probe.enumerate()).user, "alice");

    fake().exitCode = 0;
    fake().user = L"bob";
    for (int sample = 0; sample < 3; ++sample)
    {
        fake().now += std::chrono::hours(1);
        const ProcessCounters process = find(probe.enumerate());
        EXPECT_EQ(process.user, "alice") << "what was read before it exited";
        EXPECT_EQ(process.command, "app.exe --flag");
    }
    EXPECT_TRUE(fake().processHandlesHeld.empty()) << "closed when the exit was seen";
    EXPECT_EQ(fake().processHandlesClosed, 1);
    EXPECT_EQ(fake().openProcessCalls, 1) << "never opened again";

    const FakeProcess exited = fake().processes.front();
    fake().processes = {processWithPid(PID + 1)};
    (void) probe.enumerate(); // Not listed: its entry is erased
    fake().processes = {exited};
    fake().exitCode.reset();
    fake().now += std::chrono::hours(1);
    EXPECT_EQ(find(probe.enumerate()).user, "bob") << "a new entry, opened and read afresh";
    EXPECT_EQ(fake().openProcessCalls, 3); // PID + 1's, then this one's
}

// A PID reused by a new process is a new {pid, start time}: opened and confirmed on its own, and the old process's
// kept handle is closed once the snapshot no longer lists it.
TEST_F(WindowsProcessProbeSeamTest, AReusedPidGetsItsOwnOpenAndTheOldProcesssHandleIsClosed)
{
    WindowsProcessProbe probe(fakeFunctions());
    EXPECT_EQ(find(probe.enumerate()).user, "alice");
    ASSERT_EQ(fake().processHandlesHeld.size(), 1U);
    HANDLE oldHandle = fake().processHandlesHeld.front();

    fake().user = L"bob";
    fake().processes.front().createTime += 1; // The PID now belongs to a new process
    EXPECT_EQ(find(probe.enumerate()).user, "bob");
    EXPECT_EQ(fake().openProcessCalls, 2);
    EXPECT_EQ(fake().processTimesCalls, 2) << "the new process is confirmed by its own start time";
    ASSERT_EQ(fake().processHandlesHeld.size(), 1U);
    EXPECT_NE(fake().processHandlesHeld.front(), oldHandle);
    EXPECT_EQ(fake().processHandlesClosed, 1);
}

TEST_F(WindowsProcessProbeSeamTest, EveryKeptHandleIsClosedWithTheProbe)
{
    fake().processes = {processWithPid(PID), processWithPid(PID + 1), processWithPid(PID + 2)};
    {
        WindowsProcessProbe probe(fakeFunctions());
        (void) probe.enumerate();
        EXPECT_EQ(fake().processHandlesHeld.size(), 3U);
        EXPECT_EQ(fake().processHandlesClosed, 0);
    }
    EXPECT_TRUE(fake().processHandlesHeld.empty());
    EXPECT_EQ(fake().processHandlesClosed, 3);
}

// Where the limited handle can't answer GetGuiResources, the PROCESS_QUERY_INFORMATION handle is opened once,
// confirmed like the first (#4183), and kept in the limited one's place: one handle per process, no open per sample.
TEST_F(WindowsProcessProbeSeamTest, TheGdiFallbacksHandleIsOpenedOnceConfirmedAndKept)
{
    fake().failGdiOnLimitedHandle = true;
    WindowsProcessProbe probe(fakeFunctions());
    EXPECT_EQ(find(probe.enumerate()).gdiObjectCount, 7);
    EXPECT_EQ(fake().openProcessCalls, 2);
    EXPECT_EQ(fake().processTimesCalls, 2) << "the fuller open is confirmed too";
    ASSERT_EQ(fake().processHandlesHeld.size(), 1U) << "the limited handle is closed for the fuller one";
    EXPECT_EQ(fake().processHandlesHeld.front(), fake().queryInfoHandle);

    fake().gdiObjects = 9;
    for (int sample = 0; sample < 3; ++sample)
    {
        fake().now += std::chrono::hours(1);
        const ProcessCounters process = find(probe.enumerate());
        EXPECT_EQ(process.gdiObjectCount, 9);
        EXPECT_EQ(process.processType, "App");
    }
    EXPECT_EQ(fake().openProcessCalls, 2);
    EXPECT_EQ(fake().gdiReads, 2 + 3) << "the limited handle isn't asked again";
}

// A refused PROCESS_QUERY_INFORMATION open is remembered: neither it nor the limited handle's GDI read is tried again
// every sample, only after OPEN_REFUSED_RETRY_SECONDS, as a refused first open is (#3704).
TEST_F(WindowsProcessProbeSeamTest, ARefusedGdiFallbackOpenIsRememberedAndTriedAgainAfterTheRetryWindow)
{
    fake().failGdiOnLimitedHandle = true;
    fake().failQueryInfoOpen = true;
    WindowsProcessProbe probe(fakeFunctions());
    EXPECT_FALSE(find(probe.enumerate()).gdiObjectCount.has_value());
    EXPECT_EQ(fake().openProcessCalls, 2);
    EXPECT_EQ(fake().gdiReads, 1);

    for (int second = 1; second < Domain::Sampling::OPEN_REFUSED_RETRY_SECONDS; ++second)
    {
        fake().now += std::chrono::seconds(1);
        const ProcessCounters process = find(probe.enumerate());
        EXPECT_FALSE(process.gdiObjectCount.has_value());
        EXPECT_EQ(process.user, "alice") << "the rest is still read";
    }
    EXPECT_EQ(fake().openProcessCalls, 2) << "the refusal isn't asked again every sample";
    EXPECT_EQ(fake().gdiReads, 1);

    // The reason has passed. Both are tried again on the first light refresh once the window is over: at most a
    // light TTL later, since a staggered heavy refresh (#5180) restarts the light cadence off whole seconds.
    fake().failQueryInfoOpen = false;
    const auto retryDue = fake().now + std::chrono::seconds(1);
    std::optional<std::int32_t> gdi;
    while (!gdi.has_value() && fake().now < retryDue + lightTtl())
    {
        fake().now += std::chrono::seconds(1);
        gdi = find(probe.enumerate()).gdiObjectCount;
    }
    EXPECT_EQ(gdi, 7) << "tried again within a light TTL of the retry window";
    EXPECT_EQ(fake().openProcessCalls, 3);
    EXPECT_EQ(fake().gdiReads, 3) << "the limited handle asked again, then the fuller one";
    EXPECT_EQ(fake().processHandlesHeld.size(), 1U);
}

// An elevated process listed by a TaskSmack that isn't: its limited handle opens but the fuller open is always
// refused. A limited GDI read that failed once (before the process set up its GUI) is asked again once the retry
// window has passed, and from then on it answers on the limited handle with no fuller open tried.
TEST_F(WindowsProcessProbeSeamTest, ALimitedGdiReadThatStartsWorkingIsPickedUpAfterTheRetryWindow)
{
    fake().failGdiOnLimitedHandle = true;
    fake().failQueryInfoOpen = true;
    WindowsProcessProbe probe(fakeFunctions());
    EXPECT_FALSE(find(probe.enumerate()).gdiObjectCount.has_value());
    EXPECT_EQ(fake().openProcessCalls, 2);

    fake().failGdiOnLimitedHandle = false; // Its GUI is set up now
    fake().now += std::chrono::seconds(Domain::Sampling::OPEN_REFUSED_RETRY_SECONDS);
    const ProcessCounters process = find(probe.enumerate());
    EXPECT_EQ(process.gdiObjectCount, 7);
    EXPECT_EQ(process.processType, "App");
    EXPECT_EQ(fake().openProcessCalls, 2) << "the limited handle answered: no fuller open";

    for (int sample = 0; sample < 3; ++sample)
    {
        fake().now += std::chrono::hours(1);
        EXPECT_EQ(find(probe.enumerate()).gdiObjectCount, 7);
    }
    EXPECT_EQ(fake().openProcessCalls, 2);
}

// The fuller open is confirmed by the process's start time as the first is (#4183): a process that isn't the row's
// is refused, its handle closed, and the row keeps its limited handle.
TEST_F(WindowsProcessProbeSeamTest, AGdiFallbackOpenOfAnotherProcessIsRefused)
{
    WindowsProcessProbe probe(fakeFunctions());
    EXPECT_EQ(find(probe.enumerate()).gdiObjectCount, 7);
    ASSERT_EQ(fake().processHandlesHeld.size(), 1U);
    HANDLE limited = fake().processHandlesHeld.front();

    fake().failGdiOnLimitedHandle = true;
    fake().openedCreateTime = fake().processes.front().createTime + 1;
    fake().now += std::chrono::hours(1);
    EXPECT_FALSE(find(probe.enumerate()).gdiObjectCount.has_value());
    EXPECT_EQ(fake().openProcessCalls, 2);
    ASSERT_EQ(fake().processHandlesHeld.size(), 1U) << "the other process's handle is closed";
    EXPECT_EQ(fake().processHandlesHeld.front(), limited);
}

// #3704: a refusal is remembered for OPEN_REFUSED_RETRY_SECONDS, past every light and heavy TTL, not one light TTL.
TEST_F(WindowsProcessProbeSeamTest, AProcessThatRefusedOpenProcessIsNotOpenedAgainWithinTheRetryWindow)
{
    fake().failOpenProcess = true;
    WindowsProcessProbe probe(fakeFunctions());
    (void) probe.enumerate();
    EXPECT_EQ(fake().openProcessCalls, 1);

    // Samples a second apart (the default interval), past the light and heavy TTLs of every RAM tier but within the window.
    for (int second = 1; second < Domain::Sampling::OPEN_REFUSED_RETRY_SECONDS; ++second)
    {
        fake().now += std::chrono::seconds(1);
        EXPECT_TRUE(find(probe.enumerate()).user.empty());
    }
    EXPECT_EQ(fake().openProcessCalls, 1) << "the refusal isn't asked again every sample";
}

TEST_F(WindowsProcessProbeSeamTest, AProcessThatRefusedOpenProcessIsTriedAgainAfterTheRetryWindow)
{
    fake().failOpenProcess = true;
    WindowsProcessProbe probe(fakeFunctions());
    (void) probe.enumerate();

    fake().now += std::chrono::seconds(Domain::Sampling::OPEN_REFUSED_RETRY_SECONDS);
    (void) probe.enumerate();
    EXPECT_EQ(fake().openProcessCalls, 2) << "refused again: tried once more";

    fake().failOpenProcess = false; // The reason has passed
    fake().now += std::chrono::seconds(Domain::Sampling::OPEN_REFUSED_RETRY_SECONDS);
    EXPECT_EQ(find(probe.enumerate()).user, "alice");
    EXPECT_EQ(fake().openProcessCalls, 3);
}

TEST_F(WindowsProcessProbeSeamTest, AReusedPidOfAProcessThatRefusedOpenProcessIsTriedAtOnce)
{
    fake().failOpenProcess = true;
    WindowsProcessProbe probe(fakeFunctions());
    (void) probe.enumerate();
    EXPECT_EQ(fake().openProcessCalls, 1);

    fake().failOpenProcess = false;
    fake().processes.front().createTime += 1; // The PID now belongs to a new process
    EXPECT_EQ(find(probe.enumerate()).user, "alice");
    EXPECT_EQ(fake().openProcessCalls, 2);
}

// --- Account names (#2982) ---------------------------------------------------------------------

TEST_F(WindowsProcessProbeSeamTest, ProcessesOfOneAccountAskForItsNameOnce)
{
    fake().processes = {FakeProcess{}, processWithPid(PID + 4), processWithPid(PID + 8)};
    WindowsProcessProbe probe(fakeFunctions());
    const auto processes = probe.enumerate();
    ASSERT_EQ(processes.size(), 3U);
    for (const ProcessCounters& process : processes)
    {
        EXPECT_EQ(process.user, "alice");
    }
    EXPECT_EQ(fake().lookupCalls, 1);

    // Each heavy pass reads the token again, but the name comes from the cache, its domain with it (#3310).
    fake().now += std::chrono::minutes(1);
    const ProcessCounters again = find(probe.enumerate());
    EXPECT_EQ(again.user, "alice");
    EXPECT_EQ(again.userDomain, "PC");
    EXPECT_EQ(fake().lookupCalls, 1);
}

TEST_F(WindowsProcessProbeSeamTest, AnotherAccountIsAskedForItsOwnName)
{
    WindowsProcessProbe probe(fakeFunctions());
    EXPECT_EQ(find(probe.enumerate()).user, "alice");

    fake().user = L"bob"; // A new process, owned by another account (another SID)
    fake().processes.push_back(processWithPid(PID + 4));
    const auto processes = probe.enumerate();
    const auto bob = std::ranges::find(processes, static_cast<std::int32_t>(PID + 4), &ProcessCounters::pid);
    ASSERT_NE(bob, processes.end());
    EXPECT_EQ(bob->user, "bob");
    EXPECT_EQ(find(processes).user, "alice"); // Still within its heavy TTL
    EXPECT_EQ(fake().lookupCalls, 2);
}

// #3328: two accounts with one user name, PC\alice and CORP\alice, each keep their own domain, the Processes
// table's User column and Process Details write it from; the name cache, keyed by SID, gives a later process
// of the first account its domain without asking again.
TEST_F(WindowsProcessProbeSeamTest, TwoAccountsWithOneUserNameEachKeepTheirOwnDomain)
{
    fake().sidRid = 1001;
    WindowsProcessProbe probe(fakeFunctions());
    const ProcessCounters local = find(probe.enumerate());
    EXPECT_EQ(local.user, "alice");
    EXPECT_EQ(local.userDomain, "PC");

    fake().sidRid = 1002; // Another SID with the same user name
    fake().domain = L"CORP";
    fake().processes.push_back(processWithPid(PID + 4));
    auto processes = probe.enumerate();
    const auto corp = std::ranges::find(processes, static_cast<std::int32_t>(PID + 4), &ProcessCounters::pid);
    ASSERT_NE(corp, processes.end());
    EXPECT_EQ(corp->user, "alice");
    EXPECT_EQ(corp->userDomain, "CORP");
    EXPECT_EQ(find(processes).userDomain, "PC"); // Still within its heavy TTL
    EXPECT_EQ(fake().lookupCalls, 2);

    fake().sidRid = 1001;         // A new process of the first account
    fake().domain = L"ELSEWHERE"; // What a lookup would say now: the cache answers instead
    fake().processes.push_back(processWithPid(PID + 8));
    processes = probe.enumerate();
    const auto again = std::ranges::find(processes, static_cast<std::int32_t>(PID + 8), &ProcessCounters::pid);
    ASSERT_NE(again, processes.end());
    EXPECT_EQ(again->userDomain, "PC");
    EXPECT_EQ(fake().lookupCalls, 2);
}

// #3328: an account the lookup names no domain for keeps an empty one, so its name is written alone.
TEST_F(WindowsProcessProbeSeamTest, AnAccountWithNoDomainKeepsAnEmptyOne)
{
    fake().domain = L"";
    const ProcessCounters process = sampleOne();
    EXPECT_EQ(process.user, "alice");
    EXPECT_TRUE(process.userDomain.empty());
}

TEST_F(WindowsProcessProbeSeamTest, AFailedLookupIsNotCachedAndIsAskedAgain)
{
    fake().failLookup = true;
    WindowsProcessProbe probe(fakeFunctions());
    EXPECT_TRUE(find(probe.enumerate()).user.empty());
    EXPECT_EQ(fake().lookupCalls, 1);

    fake().failLookup = false;
    fake().now += std::chrono::minutes(1); // Past the heavy TTL, well within the name cache's
    EXPECT_EQ(find(probe.enumerate()).user, "alice");
    EXPECT_EQ(fake().lookupCalls, 2);
}

// A running process shows its renamed account's new name once the cached name expires. Its token is read once
// (#5180): later refreshes name the SID it gave through the account name cache.
TEST_F(WindowsProcessProbeSeamTest, ARenamedAccountShowsItsNewNameOnceTheCachedNameExpires)
{
    fake().sidRid = 1001;
    WindowsProcessProbe probe(fakeFunctions());
    const int opens = fake().tokenOpens;
    EXPECT_EQ(find(probe.enumerate()).user, "alice");

    fake().user = L"alicia"; // The same SID, renamed
    fake().now += std::chrono::minutes(1);
    EXPECT_EQ(find(probe.enumerate()).user, "alice");
    EXPECT_EQ(fake().lookupCalls, 1);

    fake().now += std::chrono::seconds(Domain::Sampling::ACCOUNT_NAME_CACHE_TTL_SECONDS);
    EXPECT_EQ(find(probe.enumerate()).user, "alicia");
    EXPECT_EQ(fake().lookupCalls, 2);
    EXPECT_EQ(fake().tokenOpens, opens + 1) << "the token read once";
}

// --- Owner and command line cadence (#5180) ------------------------------------------------------

// The owner's token is read with a process's first details and never again: a primary token's user can't change.
// Each later heavy refresh names the SID it gave through the account name cache, asking the LSA only once the cached
// name is a TTL old.
TEST_F(WindowsProcessProbeSeamTest, TheOwnerIsReadOnceItsReadSucceeds)
{
    WindowsProcessProbe probe(fakeFunctions());
    const int opens = fake().tokenOpens; // The probe's own elevation check, at construction
    EXPECT_EQ(find(probe.enumerate()).user, "alice");
    EXPECT_EQ(fake().tokenOpens, opens + 1);
    EXPECT_EQ(fake().lookupCalls, 1);

    const int heavyReads = fake().affinityReads;
    fake().now += 2 * heavyTtl(); // Past a heavy refresh, within the name cache's TTL
    EXPECT_EQ(find(probe.enumerate()).user, "alice");
    EXPECT_EQ(fake().lookupCalls, 1) << "named from the cache";
    for (int refresh = 0; refresh < 3; ++refresh)
    {
        fake().now += std::chrono::hours(1); // Past every TTL, the name cache's too
        EXPECT_EQ(find(probe.enumerate()).user, "alice");
    }
    EXPECT_EQ(fake().affinityReads, heavyReads + 4) << "four heavy refreshes";
    EXPECT_EQ(fake().lookupCalls, 4) << "named again once its cached name expired";
    EXPECT_EQ(fake().tokenOpens, opens + 1) << "none of which read the token";
}

// A read that fails (here the token's user) is no owner: each heavy refresh reads it again until one succeeds.
TEST_F(WindowsProcessProbeSeamTest, AFailedOwnerReadIsTriedOnEachHeavyRefreshUntilOneSucceeds)
{
    WindowsProcessProbe probe(fakeFunctions());
    const int opens = fake().tokenOpens;
    fake().failTokenRead = true;
    EXPECT_TRUE(find(probe.enumerate()).user.empty());
    fake().now += std::chrono::hours(1);
    EXPECT_TRUE(find(probe.enumerate()).user.empty());
    EXPECT_EQ(fake().tokenOpens, opens + 2);

    fake().failTokenRead = false;
    fake().now += std::chrono::hours(1);
    EXPECT_EQ(find(probe.enumerate()).user, "alice");
    fake().now += std::chrono::hours(1);
    EXPECT_EQ(find(probe.enumerate()).user, "alice");
    EXPECT_EQ(fake().tokenOpens, opens + 3);
}

// The command line is read when the process is first seen, not on each heavy refresh after (the 4-15 s TTL), and again
// once PROCESS_COMMAND_LINE_REFRESH_SECONDS have passed, on the first heavy refresh from then.
TEST_F(WindowsProcessProbeSeamTest, TheCommandLineIsReadOnFirstSightThenEveryRefreshPeriod)
{
    constexpr int REFRESH = Domain::Sampling::PROCESS_COMMAND_LINE_REFRESH_SECONDS;
    const auto ttlSeconds = static_cast<int>(std::chrono::ceil<std::chrono::seconds>(heavyTtl()).count());
    WindowsProcessProbe probe(fakeFunctions());
    EXPECT_EQ(find(probe.enumerate()).command, "app.exe --flag");
    EXPECT_EQ(fake().commandLineReads, 1);

    fake().commandLine = L"app.exe --other";
    const int heavyReads = fake().affinityReads;
    for (int second = 1; second < REFRESH; ++second) // Samples a second apart, the default interval
    {
        fake().now += std::chrono::seconds(1);
        EXPECT_EQ(find(probe.enumerate()).command, "app.exe --flag") << second << " s on";
    }
    EXPECT_GT(fake().affinityReads, heavyReads + 1) << "heavy refreshes came and went";
    EXPECT_EQ(fake().commandLineReads, 1) << "none read the command line";

    // Read again on the first heavy refresh at or past the refresh period: at most a heavy TTL and its phase later.
    for (int second = REFRESH; second <= REFRESH + (2 * ttlSeconds) && fake().commandLineReads == 1; ++second)
    {
        fake().now += std::chrono::seconds(1);
        (void) probe.enumerate();
    }
    EXPECT_EQ(fake().commandLineReads, 2);
    EXPECT_EQ(find(probe.enumerate()).command, "app.exe --other");

    fake().commandLine = L"app.exe --third";
    fake().now += std::chrono::seconds(REFRESH - 1);
    EXPECT_EQ(find(probe.enumerate()).command, "app.exe --other") << "not before the next period";
    fake().now += std::chrono::hours(1);
    EXPECT_EQ(find(probe.enumerate()).command, "app.exe --third");
    EXPECT_EQ(fake().commandLineReads, 3);
}

// A command line that can't be read shows the image path, and is tried again on the next heavy refresh, not a period on.
TEST_F(WindowsProcessProbeSeamTest, AFailedCommandLineReadIsTriedOnTheNextHeavyRefresh)
{
    fake().failCommandLine = true;
    WindowsProcessProbe probe(fakeFunctions());
    EXPECT_EQ(find(probe.enumerate()).command, "C:\\fake\\app.exe");
    EXPECT_EQ(fake().commandLineReads, 1);

    fake().failCommandLine = false;
    fake().now += 2 * heavyTtl(); // Past the second heavy refresh, whatever its place in the TTL
    EXPECT_EQ(find(probe.enumerate()).command, "app.exe --flag");
    EXPECT_EQ(fake().commandLineReads, 2);
    fake().now += 2 * heavyTtl();
    (void) probe.enumerate();
    EXPECT_EQ(fake().commandLineReads, 2) << "read: now a period on";
}

// --- Staggered heavy refreshes (#5180) -----------------------------------------------------------

// Processes first seen together (all of them, at startup) each get their first details at once, but their next heavy
// refreshes are spread over the TTL rather than all falling due in one sample, every TTL.
TEST_F(WindowsProcessProbeSeamTest, HeavyRefreshesOfProcessesFirstSeenTogetherAreSpreadOverTheTtl)
{
    constexpr int PROCESSES = 16;
    fake().processes.clear();
    for (DWORD i = 0; i < PROCESSES; ++i)
    {
        fake().processes.push_back(processWithPid(1000 + (i * 4)));
    }
    const auto ttlSeconds = static_cast<int>(std::chrono::ceil<std::chrono::seconds>(heavyTtl()).count());
    WindowsProcessProbe probe(fakeFunctions());
    const auto first = probe.enumerate();
    EXPECT_EQ(fake().affinityReads, PROCESSES) << "every process's heavy details on the sample that lists it";
    EXPECT_EQ(std::ranges::count(first, std::string("app.exe --flag"), &ProcessCounters::command), PROCESSES);
    EXPECT_EQ(std::ranges::count(first, std::string("alice"), &ProcessCounters::user), PROCESSES);

    // Samples a second apart for two TTLs: none in the first, each process once in the second, a few at a time.
    std::vector<int> perSample;
    for (int second = 1; second <= 2 * ttlSeconds; ++second)
    {
        const int before = fake().affinityReads;
        fake().now += std::chrono::seconds(1);
        (void) probe.enumerate();
        perSample.push_back(fake().affinityReads - before);
    }
    const auto firstTtl = std::ranges::subrange(perSample.begin(), perSample.begin() + (ttlSeconds - 1));
    EXPECT_EQ(std::ranges::fold_left(firstTtl, 0, std::plus<>{}), 0) << "none before a TTL has passed";
    EXPECT_EQ(std::ranges::fold_left(perSample, 0, std::plus<>{}), PROCESSES) << "each once in the TTL after";
    EXPECT_LE(std::ranges::max(perSample), PROCESSES / 2) << "spread, not all in one sample";
    EXPECT_GE(std::ranges::count_if(perSample, [](int reads) { return reads > 0; }), std::min(ttlSeconds, 4)) << "over the TTL's samples";
}

// A sample that comes long after the last (a stalled pass, a machine waking up) finds every process overdue and
// refreshes them all, but each keeps its place in the TTL: their next refreshes are as spread as before, not all due
// together a TTL after that sample.
TEST_F(WindowsProcessProbeSeamTest, HeavyRefreshesStaySpreadAfterALateSample)
{
    constexpr int PROCESSES = 16;
    fake().processes.clear();
    for (DWORD i = 0; i < PROCESSES; ++i)
    {
        fake().processes.push_back(processWithPid(1000 + (i * 4)));
    }
    const auto ttlSeconds = static_cast<int>(std::chrono::ceil<std::chrono::seconds>(heavyTtl()).count());
    WindowsProcessProbe probe(fakeFunctions());
    (void) probe.enumerate();
    for (int second = 1; second <= 2 * ttlSeconds; ++second) // Each process's staggered second refresh
    {
        fake().now += std::chrono::seconds(1);
        (void) probe.enumerate();
    }

    fake().now += 3 * heavyTtl(); // A late sample: every process is overdue
    int before = fake().affinityReads;
    (void) probe.enumerate();
    EXPECT_EQ(fake().affinityReads - before, PROCESSES) << "every overdue process refreshed";

    std::vector<int> perSample;
    for (int second = 1; second <= ttlSeconds; ++second)
    {
        before = fake().affinityReads;
        fake().now += std::chrono::seconds(1);
        (void) probe.enumerate();
        perSample.push_back(fake().affinityReads - before);
    }
    EXPECT_EQ(std::ranges::fold_left(perSample, 0, std::plus<>{}), PROCESSES) << "each once in the TTL after it";
    EXPECT_LE(std::ranges::max(perSample), PROCESSES / 2) << "still spread, not all in one sample";
    EXPECT_GE(std::ranges::count_if(perSample, [](int reads) { return reads > 0; }), std::min(ttlSeconds, 4));
}

// --- Image path and publisher (#2982) ---------------------------------------------------------------

TEST_F(WindowsProcessProbeSeamTest, TheImagePathIsReadOnceAcrossHeavyRefreshes)
{
    fake().failCommandLine = true; // The command line falls back to the image path, which shows it
    WindowsProcessProbe probe(fakeFunctions());
    EXPECT_EQ(find(probe.enumerate()).command, "C:\\fake\\app.exe");
    EXPECT_EQ(fake().imagePathCalls, 1);

    // Past every TTL, twice: the affinity is read again each time, the image path never is.
    fake().imagePath = L"C:\\elsewhere\\app.exe";
    for (const DWORD_PTR mask : {DWORD_PTR{0b11}, DWORD_PTR{0b111}})
    {
        fake().processMask = mask;
        fake().now += std::chrono::hours(1);
        const ProcessCounters process = find(probe.enumerate());
        EXPECT_EQ(process.cpuAffinity, CpuAffinity::fromMask(mask));
        EXPECT_EQ(process.command, "C:\\fake\\app.exe");
    }
    EXPECT_EQ(fake().imagePathCalls, 1);
}

TEST_F(WindowsProcessProbeSeamTest, AFailedImagePathReadIsRetriedOnTheNextHeavyRefresh)
{
    fake().failCommandLine = true;
    fake().failImagePath = true; // Access denied
    WindowsProcessProbe probe(fakeFunctions());
    EXPECT_EQ(find(probe.enumerate()).command, "[app.exe]");
    EXPECT_EQ(fake().imagePathCalls, 1);

    fake().failImagePath = false;
    EXPECT_EQ(find(probe.enumerate()).command, "[app.exe]"); // Within the heavy TTL: not read again yet
    EXPECT_EQ(fake().imagePathCalls, 1);

    fake().now += std::chrono::hours(1); // The next heavy refresh tries again, and keeps what it reads
    EXPECT_EQ(find(probe.enumerate()).command, "C:\\fake\\app.exe");
    EXPECT_EQ(fake().imagePathCalls, 2);

    fake().now += std::chrono::hours(1);
    EXPECT_EQ(find(probe.enumerate()).command, "C:\\fake\\app.exe");
    EXPECT_EQ(fake().imagePathCalls, 2);
}

TEST_F(WindowsProcessProbeSeamTest, AReusedPidReadsItsImagePathAgain)
{
    fake().failCommandLine = true;
    WindowsProcessProbe probe(fakeFunctions());
    EXPECT_EQ(find(probe.enumerate()).command, "C:\\fake\\app.exe");

    fake().imagePath = L"C:\\other\\tool.exe";
    fake().processes.front().createTime += 1; // The PID now belongs to a new process
    EXPECT_EQ(find(probe.enumerate()).command, "C:\\other\\tool.exe");
    EXPECT_EQ(fake().imagePathCalls, 2);
}

TEST_F(WindowsProcessProbeSeamTest, AnExitedProcessIsPrunedWithItsImagePath)
{
    fake().failCommandLine = true;
    WindowsProcessProbe probe(fakeFunctions());
    (void) probe.enumerate();
    EXPECT_EQ(fake().imagePathCalls, 1);

    fake().processes = {processWithPid(PID + 4)}; // PID has exited
    (void) probe.enumerate();
    EXPECT_EQ(fake().imagePathCalls, 2);

    // The same {pid, start time} again (as no real process would be): its entry was pruned, so its
    // image path is read anew; PID + 4's is still cached.
    fake().imagePath = L"C:\\other\\tool.exe";
    fake().processes = {FakeProcess{}, processWithPid(PID + 4)};
    const auto processes = probe.enumerate();
    EXPECT_EQ(find(processes).command, "C:\\other\\tool.exe");
    const auto other = std::ranges::find(processes, static_cast<std::int32_t>(PID + 4), &ProcessCounters::pid);
    ASSERT_NE(other, processes.end());
    EXPECT_EQ(other->command, "C:\\fake\\app.exe");
    EXPECT_EQ(fake().imagePathCalls, 3);
}

// --- Architecture (#2394) ------------------------------------------------------------------------

TEST_F(WindowsProcessProbeSeamTest, TheArchitectureIsReadOnceAProcessAndAReusedPidReadsItAgain)
{
    fake().processMachine = MachineMath::MACHINE_AMD64;
    fake().nativeMachine = MachineMath::MACHINE_ARM64;
    WindowsProcessProbe probe(fakeFunctions());
    EXPECT_EQ(find(probe.enumerate()).architecture, "x64 (emulated)");

    // Past every TTL: the other details are read again, the architecture never is.
    fake().processMachine = MachineMath::MACHINE_ARM64;
    fake().commandLine = L"app.exe --other";
    fake().now += std::chrono::hours(1);
    const ProcessCounters again = find(probe.enumerate());
    EXPECT_EQ(again.command, "app.exe --other");
    EXPECT_EQ(again.architecture, "x64 (emulated)");
    EXPECT_EQ(fake().processMachineCalls, 1);

    fake().processes.front().createTime += 1; // The PID now belongs to a new process
    EXPECT_EQ(find(probe.enumerate()).architecture, "ARM64");
    EXPECT_EQ(fake().processMachineCalls, 2);
}

TEST_F(WindowsProcessProbeSeamTest, TheArchitectureIsComparedWithTheMachineWindowsRunsAs)
{
    const auto architecture = [](std::uint16_t process, std::uint16_t native)
    {
        fake().processMachine = process;
        fake().nativeMachine = native;
        return sampleOne().architecture;
    };
    EXPECT_EQ(architecture(MachineMath::MACHINE_AMD64, MachineMath::MACHINE_AMD64), "x64");
    EXPECT_EQ(architecture(MachineMath::MACHINE_I386, MachineMath::MACHINE_AMD64), "x86 (WOW64)");
    EXPECT_EQ(architecture(MachineMath::MACHINE_ARM64, MachineMath::MACHINE_ARM64), "ARM64");
    EXPECT_EQ(architecture(MachineMath::MACHINE_ARM64EC, MachineMath::MACHINE_ARM64), "ARM64EC");
    EXPECT_EQ(architecture(MachineMath::MACHINE_AMD64, MachineMath::MACHINE_ARM64), "x64 (emulated)");
    EXPECT_EQ(architecture(MachineMath::MACHINE_I386, MachineMath::MACHINE_ARM64), "x86 (emulated)");
    EXPECT_EQ(architecture(MachineMath::MACHINE_ARMNT, MachineMath::MACHINE_ARM64), "ARM32 (WOW64)");
    EXPECT_EQ(architecture(MachineMath::MACHINE_AMD64, MachineMath::MACHINE_UNKNOWN), "x64"); // Native unread
    EXPECT_TRUE(architecture(MachineMath::MACHINE_UNKNOWN, MachineMath::MACHINE_AMD64).empty());
}

TEST_F(WindowsProcessProbeSeamTest, AnUnopenableProcessHasNoArchitectureUntilItOpens)
{
    fake().failOpenProcess = true;
    WindowsProcessProbe probe(fakeFunctions());
    EXPECT_TRUE(find(probe.enumerate()).architecture.empty());
    EXPECT_EQ(fake().processMachineCalls, 0);

    fake().failOpenProcess = false;
    fake().now += std::chrono::hours(1); // The next handle opens with the details' TTL
    EXPECT_EQ(find(probe.enumerate()).architecture, "x64");
    EXPECT_EQ(fake().processMachineCalls, 1);
}

TEST_F(WindowsProcessProbeSeamTest, WithoutTheMachineReadsTheArchitectureIsUnreadOrNamedAlone)
{
    WindowsProcessProbeFunctions functions = fakeFunctions();
    functions.process.processMachine = nullptr;
    EXPECT_TRUE(find(WindowsProcessProbe(functions).enumerate()).architecture.empty());

    functions = fakeFunctions();
    functions.system.nativeMachine = nullptr;
    fake().processMachine = MachineMath::MACHINE_I386;
    EXPECT_EQ(find(WindowsProcessProbe(functions).enumerate()).architecture, "x86");
}

// #4277: the first sample's query fits a desktop's 618 KiB snapshot, and one past the first buffer is queried twice
// only on the first sample: the probe keeps the buffer it grew.
TEST_F(WindowsProcessProbeSeamTest, TheFirstSampleFitsADesktopSnapshotAndLaterSamplesKeepTheSizeLearned)
{
    fake().snapshotPaddingBytes = std::size_t{618} * 1024;
    WindowsProcessProbe desktop(fakeFunctions());
    EXPECT_EQ(find(desktop.enumerate()).name, "app.exe");
    EXPECT_EQ(fake().snapshotQueries, 1) << "a 618 KiB snapshot fits the first buffer";

    fake().snapshotPaddingBytes = Windows::PROCESS_SNAPSHOT_INITIAL_BYTES + (std::size_t{512} * 1024);
    fake().snapshotQueries = 0;
    WindowsProcessProbe bigger(fakeFunctions());
    EXPECT_EQ(find(bigger.enumerate()).name, "app.exe");
    EXPECT_EQ(fake().snapshotQueries, 2) << "a snapshot past the first buffer grows it once";
    fake().snapshotQueries = 0;
    EXPECT_EQ(find(bigger.enumerate()).name, "app.exe");
    EXPECT_EQ(fake().snapshotQueries, 1) << "the next sample starts from the size the first one learned";
}

// #4277 review: a snapshot that never fits fails the sample after 6 tries, never grows the buffer past the ceiling,
// and leaves no bigger buffer behind: sample after failed sample on one probe starts from the same size, so memory
// stays bounded however long the failures go on.
TEST_F(WindowsProcessProbeSeamTest, ASnapshotThatNeverFitsFailsEachSampleWithinTheCeilingAndKeepsNoBiggerBuffer)
{
    WindowsProcessProbeFunctions functions = fakeFunctions();
    functions.system.ntQuerySystemInformation = [](ULONG /*infoClass*/, PVOID /*buffer*/, ULONG length, PULONG returnLength) -> LONG
    {
        ++fake().snapshotQueries;
        fake().snapshotLengths.push_back(length);
        *returnLength = length + 1; // Always a byte more than the buffer: the list outgrows every retry
        return STATUS_INFO_LENGTH_MISMATCH_NT;
    };
    WindowsProcessProbe probe(functions);
    constexpr int SAMPLES = 4;
    for (int sample = 0; sample < SAMPLES; ++sample)
    {
        fake().snapshotLengths.clear();
        EXPECT_TRUE(probe.enumerate().empty());
        ASSERT_EQ(fake().snapshotLengths.size(), 6U) << "sample " << sample << ": given up on, not looped on";
        EXPECT_EQ(fake().snapshotLengths.front(), Windows::PROCESS_SNAPSHOT_INITIAL_BYTES)
            << "sample " << sample << " starts where the last sample that worked (none) left it";
        EXPECT_LE(std::ranges::max(fake().snapshotLengths), Windows::PROCESS_SNAPSHOT_MAX_BYTES);
    }
    EXPECT_EQ(fake().snapshotQueries, 6 * SAMPLES);
}

TEST_F(WindowsProcessProbeSeamTest, AKernelAskingForMoreThanTheCeilingFailsTheSampleWithoutGrowing)
{
    WindowsProcessProbeFunctions functions = fakeFunctions();
    functions.system.ntQuerySystemInformation = [](ULONG /*infoClass*/, PVOID /*buffer*/, ULONG length, PULONG returnLength) -> LONG
    {
        fake().snapshotLengths.push_back(length);
        *returnLength = static_cast<ULONG>(Windows::PROCESS_SNAPSHOT_MAX_BYTES + 1);
        return STATUS_INFO_LENGTH_MISMATCH_NT;
    };
    WindowsProcessProbe probe(functions);
    EXPECT_TRUE(probe.enumerate().empty());
    EXPECT_TRUE(probe.enumerate().empty());
    EXPECT_EQ(fake().snapshotLengths,
              (std::vector<ULONG>{Windows::PROCESS_SNAPSHOT_INITIAL_BYTES, Windows::PROCESS_SNAPSHOT_INITIAL_BYTES}))
        << "one query each, and no buffer grown for it";
}

// A sample that worked keeps its size; a failed one after it goes back to that size, not the one it grew to.
TEST_F(WindowsProcessProbeSeamTest, AFailedSampleGoesBackToTheSizeTheLastGoodSampleLeft)
{
    fake().snapshotPaddingBytes = Windows::PROCESS_SNAPSHOT_INITIAL_BYTES + (std::size_t{512} * 1024);
    WindowsProcessProbe probe(fakeFunctions());
    EXPECT_EQ(find(probe.enumerate()).name, "app.exe");
    ASSERT_EQ(fake().snapshotLengths.size(), 2U);
    const ULONG learned = fake().snapshotLengths.back();

    fake().snapshotPaddingBytes = Windows::PROCESS_SNAPSHOT_MAX_BYTES * 2; // More than any buffer may grow to
    fake().snapshotLengths.clear();
    EXPECT_TRUE(probe.enumerate().empty());
    EXPECT_EQ(fake().snapshotLengths.front(), learned);
    EXPECT_LE(std::ranges::max(fake().snapshotLengths), Windows::PROCESS_SNAPSHOT_MAX_BYTES);

    fake().snapshotPaddingBytes = 0;
    fake().snapshotLengths.clear();
    EXPECT_EQ(find(probe.enumerate()).name, "app.exe");
    EXPECT_EQ(fake().snapshotLengths, (std::vector<ULONG>{learned})) << "back at the size that worked, in one query";
}

TEST_F(WindowsProcessProbeSeamTest, AFailedSnapshotEnumeratesNothing)
{
    WindowsProcessProbeFunctions functions = fakeFunctions();
    functions.system.ntQuerySystemInformation = nullptr;
    EXPECT_TRUE(WindowsProcessProbe(functions).enumerate().empty());

    fake().failSnapshot = true;
    EXPECT_TRUE(WindowsProcessProbe(fakeFunctions()).enumerate().empty());
}

// --- Processor-group affinity -----------------------------------------------------------------

TEST_F(WindowsProcessProbeSeamTest, AnUnreadableSingleGroupMaskIsEmpty)
{
    fake().failAffinityMask = true;
    EXPECT_TRUE(sampleOne().cpuAffinity.empty());
}

TEST_F(WindowsProcessProbeSeamTest, AProcessInTheSecondGroupIsNumberedAfterTheFirst)
{
    fake().groupMaxima = {4, 4};
    fake().activeMasks = {0xF, 0xF};
    fake().processGroups = {1};
    fake().processMask = 0b11;
    const CpuAffinity affinity = sampleOne().cpuAffinity;
    EXPECT_EQ(affinity.count(), 2U);
    EXPECT_TRUE(affinity.test(4));
    EXPECT_TRUE(affinity.test(5));
}

TEST_F(WindowsProcessProbeSeamTest, ThreadsAreAskedWhenTheProcessSpansGroups)
{
    fake().groupMaxima = {4, 4};
    fake().activeMasks = {0xF, 0xF};
    fake().processGroups = {0, 1};
    fake().processMask = 0; // Threads explicitly in several groups
    fake().processes.front().threadIds = {100, 101};
    fake().threadAffinities = {
        {100, GROUP_AFFINITY{.Mask = 0b1, .Group = 0, .Reserved = {}}},
        {101, GROUP_AFFINITY{.Mask = 0b10, .Group = 1, .Reserved = {}}},
    };
    const CpuAffinity affinity = sampleOne().cpuAffinity;
    EXPECT_EQ(affinity.count(), 2U);
    EXPECT_TRUE(affinity.test(0));
    EXPECT_TRUE(affinity.test(5));

    fake().threadOwnerPid = PID + 1; // A thread ID reused by another process
    EXPECT_TRUE(sampleOne().cpuAffinity.empty());
}

TEST_F(WindowsProcessProbeSeamTest, EveryFailedMultiGroupReadLeavesTheAffinityEmpty)
{
    const auto twoGroups = []
    {
        fake() = FakeWin{};
        fake().groupMaxima = {4, 4};
        fake().activeMasks = {0xF, 0xF};
        fake().processGroups = {1};
    };
    twoGroups();
    fake().failGroupAffinity = true;
    EXPECT_TRUE(sampleOne().cpuAffinity.empty());

    twoGroups();
    fake().groupAffinityAlwaysTooSmall = true;
    EXPECT_TRUE(sampleOne().cpuAffinity.empty());

    twoGroups();
    fake().failLogicalProcessorInfo = true;
    EXPECT_TRUE(sampleOne().cpuAffinity.empty());

    twoGroups();
    fake().activeMasks = {0xF};
    fake().activeGroupsOverrun = true; // Two active groups claimed, one returned
    EXPECT_TRUE(sampleOne().cpuAffinity.empty());

    twoGroups();
    fake().groupMaxima = {4, 0}; // A group whose size can't be read
    EXPECT_TRUE(sampleOne().cpuAffinity.empty());

    twoGroups();
    fake().processes.front().threadIds = {100}; // Not readable: the fakes don't know it
    fake().processMask = 0;
    EXPECT_TRUE(sampleOne().cpuAffinity.empty());
}

// --- EStats per-connection network counters -----------------------------------------------------

TEST_F(WindowsProcessProbeSeamTest, TheRealLoaderResolvesEveryEStatsExport)
{
    // Resolving exports changes nothing; the probe only calls them when elevated.
    Windows::UniqueModule module;
    const WindowsProcessProbeFunctions::TcpEStats estats = WindowsProcessProbe::systemFunctions().network.loadTcpEStats(module);
    EXPECT_NE(estats.getPerTcpConnectionEStats, nullptr);
    EXPECT_NE(estats.setPerTcpConnectionEStats, nullptr);
    EXPECT_NE(estats.getPerTcp6ConnectionEStats, nullptr);
    EXPECT_NE(estats.setPerTcp6ConnectionEStats, nullptr);
}

TEST_F(WindowsProcessProbeSeamTest, NonElevatedNeverLoadsEStats)
{
    const WindowsProcessProbe probe(fakeFunctions());
    EXPECT_EQ(fake().loadCalls, 0);
    EXPECT_FALSE(probe.capabilities().hasNetworkCounters);
    EXPECT_TRUE(probe.capabilities().hasReducedPrivileges);
    EXPECT_EQ(probe.readSocketTraffic().sampleTimeNs, 0U);
}

TEST_F(WindowsProcessProbeSeamTest, AnUnreadableElevationCountsAsNotElevated)
{
    fake().elevated = true;
    fake().failElevation = true;
    const WindowsProcessProbe probe(fakeFunctions());
    EXPECT_EQ(fake().loadCalls, 0);
    EXPECT_FALSE(probe.capabilities().hasNetworkCounters);
    EXPECT_TRUE(probe.capabilities().hasReducedPrivileges);
}

TEST_F(WindowsProcessProbeSeamTest, MissingExportsOrARefusedProbeTurnCountersOff)
{
    fake().elevated = true;
    fake().estatsExported = false;
    EXPECT_FALSE(WindowsProcessProbe(fakeFunctions()).capabilities().hasNetworkCounters);

    fake().estatsExported = true;
    fake().dummySetStatus = ERROR_NOT_SUPPORTED;
    const ProcessCapabilities unsupported = WindowsProcessProbe(fakeFunctions()).capabilities();
    EXPECT_FALSE(unsupported.hasNetworkCounters);
    EXPECT_FALSE(unsupported.networkCountersBlocked);

    fake().dummySetStatus = ERROR_ACCESS_DENIED;
    const ProcessCapabilities denied = WindowsProcessProbe(fakeFunctions()).capabilities();
    EXPECT_FALSE(denied.hasNetworkCounters);
    EXPECT_TRUE(denied.networkCountersBlocked); // Elevated, so elevating can't help
}

TEST_F(WindowsProcessProbeSeamTest, EachEstablishedConnectionIsReadAndEnabledOnce)
{
    useWorkingEStats();
    const WindowsProcessProbe probe(fakeFunctions());
    ASSERT_TRUE(probe.capabilities().hasNetworkCounters);

    const SocketTrafficReading reading = probe.readSocketTraffic();
    EXPECT_NE(reading.sampleTimeNs, 0U);
    ASSERT_EQ(reading.sockets.size(), 3U); // The listening row is left out
    std::uint64_t pid10Received = 0;
    std::uint64_t pid20Sent = 0;
    for (const SocketTrafficSample& socket : reading.sockets)
    {
        EXPECT_TRUE(socket.readable);
        pid10Received += (socket.pid == 10) ? socket.bytesReceived : 0;
        pid20Sent += (socket.pid == 20) ? socket.bytesSent : 0;
    }
    EXPECT_EQ(pid10Received, 300U);
    EXPECT_EQ(pid20Sent, 40U);
    EXPECT_EQ(fake().enableCalls, 3);

    EXPECT_EQ(probe.readSocketTraffic().sockets.size(), 3U);
    EXPECT_EQ(fake().enableCalls, 3); // Already enabled (#1418)
    EXPECT_TRUE(probe.capabilities().hasNetworkCounters);
}

TEST_F(WindowsProcessProbeSeamTest, ATableThatGrewDuringTheReadIsReadAgain)
{
    useWorkingEStats();
    const WindowsProcessProbe probe(fakeFunctions());
    fake().tableFillsTooSmall = 1;
    EXPECT_EQ(probe.readSocketTraffic().sockets.size(), 3U);

    fake().tableFillsTooSmall = Windows::MAX_TABLE_ATTEMPTS; // Still growing after every retry: the family is unreadable
    EXPECT_EQ(probe.readSocketTraffic().sampleTimeNs, 0U);
}

TEST_F(WindowsProcessProbeSeamTest, AnUnreadableTableGivesNoReadingButKeepsCountersOn)
{
    useWorkingEStats();
    const WindowsProcessProbe probe(fakeFunctions());
    fake().failTableSize = true;
    const SocketTrafficReading reading = probe.readSocketTraffic();
    EXPECT_EQ(reading.sampleTimeNs, 0U);
    EXPECT_TRUE(reading.sockets.empty());
    EXPECT_TRUE(probe.capabilities().hasNetworkCounters);
}

// #4377: as the Connections tab and section read it (#4266). Any other error is a table that couldn't be read.
TEST_F(WindowsProcessProbeSeamTest, AFamilyTheMachineDoesntRunHasNoConnections)
{
    useWorkingEStats();
    const WindowsProcessProbe probe(fakeFunctions());
    fake().table6Status = ERROR_NOT_SUPPORTED;
    const SocketTrafficReading reading = probe.readSocketTraffic();
    EXPECT_NE(reading.sampleTimeNs, 0U) << "a complete reading, of IPv4 alone";
    EXPECT_EQ(reading.sockets.size(), 2U);
    fake().table6Status = ERROR_GEN_FAILURE;
    EXPECT_EQ(probe.readSocketTraffic().sampleTimeNs, 0U);
}

TEST_F(WindowsProcessProbeSeamTest, ARowCountPastTheTablesEndReadsOnlyWhatTheTableHolds)
{
    useWorkingEStats();
    const WindowsProcessProbe probe(fakeFunctions());
    fake().claimedRows = 0xFFFFFFFFU;
    EXPECT_EQ(probe.readSocketTraffic().sockets.size(), 3U);
}

// The probe keeps its table buffer, so a table that shrank has the last one's rows after it: a count that overstates
// the new table must not bring them back.
TEST_F(WindowsProcessProbeSeamTest, ASmallerTableNeverReadsTheLastOnesRows)
{
    useWorkingEStats();
    fake().ipv6Exported = false; // one table, so one table's bytes in the buffer
    const WindowsProcessProbe probe(fakeFunctions());
    const FakeTcpRow established = *std::ranges::find(fake().rows4, static_cast<DWORD>(MIB_TCP_STATE_ESTAB), &FakeTcpRow::state);
    fake().rows4.assign(20, established);
    EXPECT_EQ(probe.readSocketTraffic().sockets.size(), 20U);
    fake().rows4.assign(1, established);
    fake().claimedRows = 20;
    EXPECT_EQ(probe.readSocketTraffic().sockets.size(), 1U);
}

TEST_F(WindowsProcessProbeSeamTest, WithoutIpv6ExportsOnlyIpv4IsWalked)
{
    useWorkingEStats();
    fake().ipv6Exported = false;
    const WindowsProcessProbe probe(fakeFunctions());
    EXPECT_EQ(probe.readSocketTraffic().sockets.size(), 2U);
    EXPECT_EQ(fake().table6Calls, 0);
}

TEST_F(WindowsProcessProbeSeamTest, AccessDeniedOnRealConnectionsTurnsCountersOff)
{
    useWorkingEStats();
    const WindowsProcessProbe probe(fakeFunctions());
    fake().readStatus = ERROR_ACCESS_DENIED;
    EXPECT_EQ(probe.readSocketTraffic().sampleTimeNs, 0U);
    const ProcessCapabilities capabilities = probe.capabilities();
    EXPECT_FALSE(capabilities.hasNetworkCounters);
    EXPECT_TRUE(capabilities.networkCountersBlocked);
    EXPECT_EQ(probe.readSocketTraffic().sampleTimeNs, 0U);
}

TEST_F(WindowsProcessProbeSeamTest, OnlyAStreakOfNotFoundReadsTurnsCountersOff)
{
    useWorkingEStats();
    const WindowsProcessProbe probe(fakeFunctions());
    fake().readStatus = ERROR_NOT_FOUND;
    for (std::size_t sample = 1; sample < MAX_INCONCLUSIVE_ESTATS_SAMPLES; ++sample)
    {
        const SocketTrafficReading reading = probe.readSocketTraffic();
        EXPECT_NE(reading.sampleTimeNs, 0U);
        EXPECT_TRUE(std::ranges::none_of(reading.sockets, &SocketTrafficSample::readable));
        EXPECT_TRUE(probe.capabilities().hasNetworkCounters);
    }
    EXPECT_EQ(probe.readSocketTraffic().sampleTimeNs, 0U);
    const ProcessCapabilities capabilities = probe.capabilities();
    EXPECT_FALSE(capabilities.hasNetworkCounters);
    EXPECT_FALSE(capabilities.networkCountersBlocked); // Not a denial
}

TEST_F(WindowsProcessProbeSeamTest, ASaneSampleVerifiesEStatsForGood)
{
    useWorkingEStats();
    const WindowsProcessProbe probe(fakeFunctions());
    EXPECT_NE(probe.readSocketTraffic().sampleTimeNs, 0U);
    fake().readStatus = ERROR_ACCESS_DENIED; // After verification a denial no longer switches it off
    EXPECT_NE(probe.readSocketTraffic().sampleTimeNs, 0U);
    EXPECT_TRUE(probe.capabilities().hasNetworkCounters);
}

// --- The opt-in UDP event trace (#1492) ------------------------------------------------------

TEST_F(WindowsProcessProbeSeamTest, TcpOnlyUntilTheUdpCollectorDelivers)
{
    useWorkingEStats();
    WindowsProcessProbe probe(fakeFunctions());
    EXPECT_FALSE(probe.capabilities().hasUdpNetworkCounters); // No collector: TCP only

    const auto udp = std::make_shared<FakeUdpCollector>();
    probe.setUdpTrafficCollector(udp);
    EXPECT_FALSE(probe.capabilities().hasUdpNetworkCounters); // Started, nothing delivered yet
    EXPECT_EQ(probe.readSocketTraffic().sockets.size(), 3U);

    udp->delivering = true;
    udp->traffic = {UdpProcessTraffic{.pid = 10, .bytesSent = 500, .bytesReceived = 600}};
    EXPECT_TRUE(probe.capabilities().hasUdpNetworkCounters);
    const SocketTrafficReading reading = probe.readSocketTraffic();
    ASSERT_EQ(reading.sockets.size(), 4U); // The three TCP connections, then process 10's UDP
    const SocketTrafficSample& udpSample = reading.sockets.back();
    EXPECT_EQ(udpSample.key, UdpTraffic::socketKey(10));
    EXPECT_EQ(udpSample.pid, 10);
    EXPECT_EQ(udpSample.bytesSent, 500U);
    EXPECT_EQ(udpSample.bytesReceived, 600U);
    EXPECT_TRUE(udpSample.readable);
}

TEST_F(WindowsProcessProbeSeamTest, UdpIsReadOnlyForAReadingDomainFolds)
{
    useWorkingEStats();
    WindowsProcessProbe probe(fakeFunctions());
    const auto udp = std::make_shared<FakeUdpCollector>();
    udp->delivering = true;
    probe.setUdpTrafficCollector(udp);
    fake().failTableSize = true; // No complete TCP walk: no reading, and the cumulative UDP waits
    EXPECT_EQ(probe.readSocketTraffic().sampleTimeNs, 0U);
    EXPECT_EQ(udp->samples, 0);
}

TEST_F(WindowsProcessProbeSeamTest, WithoutTcpCountersTheUdpCollectorAddsNothing)
{
    // Not elevated: no per-process network counters at all, so no UDP either (the collector itself
    // never starts then; a delivering one changes nothing here).
    WindowsProcessProbe probe(fakeFunctions());
    const auto udp = std::make_shared<FakeUdpCollector>();
    udp->delivering = true;
    probe.setUdpTrafficCollector(udp);
    EXPECT_FALSE(probe.capabilities().hasUdpNetworkCounters);
    EXPECT_EQ(probe.readSocketTraffic().sampleTimeNs, 0U);
    EXPECT_EQ(udp->samples, 0);
}

TEST_F(WindowsProcessProbeSeamTest, ADeniedStartTraceLeavesTheCountersTcpOnly)
{
    // The real collector, its StartTrace refused: the column note keeps saying "TCP only".
    useWorkingEStats();
    WindowsEtwNetCollector::Functions etw{};
    etw.isElevated = []
    {
        return true;
    };
    etw.self = []
    {
        return EtwNet::SessionOwner{.pid = 1, .creationTime = 1};
    };
    etw.ownerLiveness = [](const EtwNet::SessionOwner&)
    {
        return EtwNet::OwnerLiveness::Unknown;
    };
    etw.queryAllTracesW = [](PEVENT_TRACE_PROPERTIES*, ULONG, PULONG count) -> ULONG
    {
        *count = 0;
        return ERROR_SUCCESS;
    };
    etw.startTraceW = [](ULONG64*, LPCWSTR, PEVENT_TRACE_PROPERTIES) -> ULONG
    {
        return ERROR_ACCESS_DENIED;
    };
    etw.controlTraceW = [](ULONG64, LPCWSTR, PEVENT_TRACE_PROPERTIES, ULONG) -> ULONG
    {
        return ERROR_SUCCESS;
    };
    etw.closeTrace = [](ULONG64) -> ULONG
    {
        return ERROR_SUCCESS;
    };
    const auto collector = std::make_shared<WindowsEtwNetCollector>(etw);
    EXPECT_EQ(collector->start(), UdpCollectorStartResult::Denied);

    WindowsProcessProbe probe(fakeFunctions());
    probe.setUdpTrafficCollector(collector);
    const ProcessCapabilities capabilities = probe.capabilities();
    EXPECT_TRUE(capabilities.hasNetworkCounters);
    EXPECT_FALSE(capabilities.hasUdpNetworkCounters);
    EXPECT_EQ(probe.readSocketTraffic().sockets.size(), 3U); // TCP only
}

// #3221: each detail read given no process handle reads nothing, and calls none of its functions (all
// null here); the Idle process is a Windows process whatever else is known of it.
TEST(WindowsProcessDetailReadsTest, NoProcessHandleReadsNothing)
{
    const WindowsProcessProbeFunctions::Token token{};
    const WindowsProcessProbeFunctions::Process process{};
    EXPECT_TRUE(WindowsProcessDetailReads::owner(token, nullptr).empty());
    AccountNameCache names(std::chrono::minutes(1));
    EXPECT_TRUE(WindowsProcessDetailReads::owner(token, nullptr, names, std::chrono::steady_clock::now()).empty());
    EXPECT_TRUE(WindowsProcessDetailReads::imagePath(process, nullptr).empty());
    EXPECT_TRUE(WindowsProcessDetailReads::commandLine(process, nullptr).empty());
    EXPECT_TRUE(WindowsProcessDetailReads::publisher(L"").empty());
    ProcessImage cached;
    EXPECT_TRUE(WindowsProcessDetailReads::image(process, nullptr, cached).path.empty());
    EXPECT_EQ(WindowsProcessDetailReads::processType(process, nullptr, 0, ""), "Windows Process");
}

// #5192: the publisher cache is capped (#775): past its cap it starts over. Seen by a path read as empty (not there yet),
// which the cache keeps, then made readable (a copy of a system file, never run): still empty until the cache starts over,
// then read again.
TEST(WindowsProcessDetailReadsTest, ThePublisherCacheStartsOverPastItsCapAndReadsAPathAgain)
{
    std::wstring directory(MAX_PATH, L'\0');
    directory.resize(GetSystemDirectoryW(directory.data(), static_cast<UINT>(directory.size())));
    const std::filesystem::path copy =
        std::filesystem::temp_directory_path() / std::format(L"tasksmack-publisher-cache-{}.dll", GetCurrentProcessId());
    std::error_code ec;
    std::filesystem::remove(copy, ec);
    const std::string missing = WindowsProcessDetailReads::publisher(copy.wstring());
    ASSERT_TRUE(missing.empty());
    ASSERT_TRUE(std::filesystem::copy_file(std::filesystem::path(directory) / L"kernel32.dll", copy, ec)) << ec.message();
    EXPECT_TRUE(WindowsProcessDetailReads::publisher(copy.wstring()).empty()) << "kept: not read again while the cache holds it";

    constexpr int MORE_THAN_THE_CAP = 16'500; // MAX_PUBLISHER_CACHE_ENTRIES is 16'384
    for (int i = 0; i < MORE_THAN_THE_CAP; ++i)
    {
        EXPECT_TRUE(WindowsProcessDetailReads::publisher(std::format(L"{}\\tasksmack-no-such-file-{}.exe", directory, i)).empty());
    }
    const std::string readAgain = WindowsProcessDetailReads::publisher(copy.wstring());
    std::filesystem::remove(copy, ec);
    EXPECT_FALSE(readAgain.empty()) << "read again after the cache started over";
}

// --- Image signature (#3070) ------------------------------------------------------------------------

struct FakeSignatures
{
    std::mutex mutex;
    int stampReads = 0; // guarded
    int checks = 0;     // guarded
    std::string lastPath;
};

FakeSignatures& fakeSignatures()
{
    static FakeSignatures state;
    return state;
}

WindowsSignature::SignatureFunctions fakeSignatureFunctions()
{
    return {
        .errorMessage = nullptr,
        .openImage = [](const std::string& path) -> std::optional<WindowsSignature::OpenedImage>
        {
            const std::scoped_lock lock(fakeSignatures().mutex);
            ++fakeSignatures().stampReads;
            fakeSignatures().lastPath = path;
            const WindowsSignature::FileId id{.volumeSerial = 1, .id = {1}};
            return WindowsSignature::OpenedImage{.file = {}, .stamp = {.fileId = id, .changeTime = 1, .size = 2, .usn = 3}};
        },
        .verifyEmbeddedSignature =
            [](const std::string& /*path*/, void* /*file*/)
        {
            const std::scoped_lock lock(fakeSignatures().mutex);
            ++fakeSignatures().checks;
            return WindowsSignature::TrustCheck{.result = 0, .signer = "Contoso Ltd"};
        },
        .verifyCatalogSignature = [](const std::string& /*path*/, void* /*file*/) -> std::optional<WindowsSignature::TrustCheck>
        { return std::nullopt; },
    };
}

/// Samples @p probe until the fake process's signature is in (the worker answers on a later sample).
ProcessCounters sampleUntilSigned(WindowsProcessProbe& probe)
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    ProcessCounters process;
    while (std::chrono::steady_clock::now() < deadline)
    {
        const std::vector<ProcessCounters> processes = probe.enumerate();
        const auto it = std::ranges::find(processes, static_cast<std::int32_t>(PID), &ProcessCounters::pid);
        if (it != processes.end())
        {
            process = *it;
            if (process.signature.get().signature != ImageSignature::NotChecked)
            {
                break;
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return process;
}

TEST_F(WindowsProcessProbeSeamTest, WithoutSignatureCallsNoSignatureIsCheckedOrClaimed)
{
    WindowsProcessProbe probe(fakeFunctions());
    EXPECT_FALSE(probe.capabilities().hasSignature);
    EXPECT_EQ(find(probe.enumerate()).signature.get().signature, ImageSignature::NotChecked);
}

TEST_F(WindowsProcessProbeSeamTest, TheSignatureIsCheckedOffTheSampleAndTakenOnALaterOne)
{
    {
        const std::scoped_lock lock(fakeSignatures().mutex);
        fakeSignatures().stampReads = 0;
        fakeSignatures().checks = 0;
    }
    WindowsProcessProbeFunctions functions = fakeFunctions();
    functions.signature = fakeSignatureFunctions();
    WindowsProcessProbe probe(functions);
    EXPECT_TRUE(probe.capabilities().hasSignature);

    const ProcessCounters process = sampleUntilSigned(probe);
    EXPECT_EQ(process.signature.get().signature, ImageSignature::Embedded);
    EXPECT_EQ(process.signature.get().signer, "Contoso Ltd");

    // Kept with the process: later samples, past every TTL, neither ask nor check again.
    fake().now += std::chrono::hours(1);
    EXPECT_EQ(find(probe.enumerate()).signature.get().signer, "Contoso Ltd");
    {
        const std::scoped_lock lock(fakeSignatures().mutex);
        EXPECT_EQ(fakeSignatures().stampReads, 1);
        EXPECT_EQ(fakeSignatures().checks, 1);
        EXPECT_EQ(fakeSignatures().lastPath, "C:\\fake\\app.exe");
    }

    // A reused PID is a new process of the same image: its stamp is read again, its check comes from the cache.
    fake().processes.front().createTime += 1;
    EXPECT_EQ(sampleUntilSigned(probe).signature.get().signer, "Contoso Ltd");
    const std::scoped_lock lock(fakeSignatures().mutex);
    EXPECT_EQ(fakeSignatures().stampReads, 2);
    EXPECT_EQ(fakeSignatures().checks, 1);
}

// #5169: a process Windows won't open (another account's service, to a TaskSmack that isn't elevated) has no image path,
// so no check can come. It says so, every sample, rather than stay "not checked yet" for good; and once it can be
// opened, its real check comes.
TEST_F(WindowsProcessProbeSeamTest, AProcessWhoseExecutableWindowsWontNameSaysSoAndIsCheckedOnceItCanBe)
{
    {
        const std::scoped_lock lock(fakeSignatures().mutex);
        fakeSignatures().checks = 0;
    }
    WindowsProcessProbeFunctions functions = refusedFunctions();
    functions.signature = fakeSignatureFunctions();
    WindowsProcessProbe probe(functions);
    for (int sample = 0; sample < 3; ++sample)
    {
        const ProcessCounters process = find(probe.enumerate());
        EXPECT_EQ(process.signature.get().signature, ImageSignature::Unknown) << "sample " << sample;
        EXPECT_EQ(process.signature.get().note, SIGNATURE_PATH_REFUSED_NOTE);
        EXPECT_EQ(signatureLabel(process.signature.get()), "Not checked");
    }
    {
        const std::scoped_lock lock(fakeSignatures().mutex);
        EXPECT_EQ(fakeSignatures().checks, 0) << "nothing to check, and nothing asked for";
    }

    fake().failOpenProcess = false;
    fake().now += std::chrono::seconds{Domain::Sampling::OPEN_REFUSED_RETRY_SECONDS};
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    ProcessCounters process = find(probe.enumerate());
    while (process.signature.get().signature != ImageSignature::Embedded && std::chrono::steady_clock::now() < deadline)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        process = find(probe.enumerate());
    }
    EXPECT_EQ(process.signature.get().signature, ImageSignature::Embedded) << "opened now: its real check comes";
    EXPECT_EQ(process.signature.get().signer, "Contoso Ltd");
}

// #3703: with a signature worker the sampler never reads the publisher; it comes with the image's check.
TEST_F(WindowsProcessProbeSeamTest, ThePublisherComesFromTheSignatureWorkerNotTheSample)
{
    WindowsProcessProbeFunctions functions = fakeFunctions();
    functions.signature = fakeSignatureFunctions();
    functions.signature->readPublisher = [](const std::string& path, void* /*file*/)
    {
        return "Publisher of " + path;
    };
    WindowsProcessProbe probe(functions);
    EXPECT_TRUE(find(probe.enumerate()).publisher.empty()) << "not read on the sample";

    const ProcessCounters signedProcess = sampleUntilSigned(probe);
    EXPECT_EQ(signedProcess.publisher, "Publisher of C:\\fake\\app.exe");
    fake().now += std::chrono::hours(1); // Past every TTL: kept with the process
    EXPECT_EQ(find(probe.enumerate()).publisher, "Publisher of C:\\fake\\app.exe");
}

// #3862: once the signature worker has ended (here a check throws what isn't a std::exception, which fails it),
// its answers read no publisher. The sample reads it instead, for the process whose check failed and for a new
// process started after, rather than leave the Publisher column blank for the rest of the session. The worker
// stays ended and says so: the signature reads Unknown, with the reason.
TEST_F(WindowsProcessProbeSeamTest, ANewProcessStillGetsAPublisherAfterTheSignatureWorkerHasEnded)
{
    WindowsProcessProbeFunctions functions = fakeFunctions();
    functions.signature = fakeSignatureFunctions();
    functions.signature->verifyEmbeddedSignature = [](const std::string& /*path*/, void* /*file*/) -> WindowsSignature::TrustCheck
    {
        // NOLINTNEXTLINE(bugprone-std-exception-baseclass,hicpp-exception-baseclass) - the point: what ends the worker
        throw 42;
    };
    functions.signature->readPublisher = [](const std::string& path, void* /*file*/)
    {
        return "Publisher of " + path;
    };
    WindowsProcessProbe probe(functions);

    const ProcessCounters failed = sampleUntilSigned(probe);
    EXPECT_EQ(failed.signature.get().signature, ImageSignature::Unknown);
    EXPECT_TRUE(failed.signature.get().note.contains("stopped")) << failed.signature.get().note;
    EXPECT_EQ(failed.publisher, "Publisher of C:\\fake\\app.exe") << "read on the sample once the worker ended";

    constexpr DWORD NEW_PID = PID + 1;
    fake().processes.push_back(FakeProcess{.pid = NEW_PID, .name = L"app.exe", .threadIds = {}});
    ProcessCounters started;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (std::chrono::steady_clock::now() < deadline && started.signature.get().signature == ImageSignature::NotChecked)
    {
        const std::vector<ProcessCounters> processes = probe.enumerate();
        if (const auto it = std::ranges::find(processes, static_cast<std::int32_t>(NEW_PID), &ProcessCounters::pid); it != processes.end())
        {
            started = *it;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    EXPECT_EQ(started.signature.get().signature, ImageSignature::Unknown) << "the worker stays ended, and says so";
    EXPECT_EQ(started.publisher, "Publisher of C:\\fake\\app.exe") << "a process started after the end still gets one";
    fake().now += std::chrono::hours(1); // Past every TTL: kept with the process
    EXPECT_EQ(find(probe.enumerate()).publisher, "Publisher of C:\\fake\\app.exe");
}

// #4021: the probe asks for the process, not only its path, so the check binds to the file its image was mapped
// from. A process that renamed its image away from a signed decoy shows its own file's signature and publisher; one
// whose file can't be bound shows Unknown, saying why, and no publisher: never the decoy's.
struct FakeBindings
{
    std::mutex mutex;
    std::vector<WindowsSignature::ImageProcess> asked; // guarded
    bool refuse = false;                               // guarded
};

FakeBindings& fakeBindings()
{
    static FakeBindings state;
    return state;
}

WindowsSignature::SignatureFunctions bindingSignatureFunctions()
{
    WindowsSignature::SignatureFunctions functions = fakeSignatureFunctions();
    functions.openProcessImage =
        [](const WindowsSignature::ImageProcess& process) -> std::expected<WindowsSignature::BoundImage, WindowsSignature::BindFailure>
    {
        const std::scoped_lock lock(fakeBindings().mutex);
        fakeBindings().asked.push_back(process);
        if (fakeBindings().refuse)
        {
            return std::unexpected(WindowsSignature::BindFailure{.why = "Its executable can't be found", .protectedProcess = false});
        }
        const WindowsSignature::FileId id{.volumeSerial = 1, .id = {2}};
        return WindowsSignature::BoundImage{
            .image = {.file = {}, .stamp = {.fileId = id, .changeTime = 1, .size = 2, .usn = 3}},
            .path = "C:\\fake\\renamed.exe",
            .notCompared = {},
        };
    };
    functions.verifyEmbeddedSignature = [](const std::string& path, void* /*file*/)
    {
        const std::scoped_lock lock(fakeSignatures().mutex);
        ++fakeSignatures().checks;
        fakeSignatures().lastPath = path;
        return WindowsSignature::TrustCheck{.result = 0, .signer = "Signer of " + path};
    };
    functions.readPublisher = [](const std::string& path, void* /*file*/)
    {
        return "Publisher of " + path;
    };
    return functions;
}

TEST_F(WindowsProcessProbeSeamTest, ARenamedImageShowsItsOwnFilesSignatureAndPublisherNotTheDecoysAtItsPath)
{
    {
        const std::scoped_lock lock(fakeBindings().mutex);
        fakeBindings().asked.clear();
        fakeBindings().refuse = false;
    }
    {
        const std::scoped_lock lock(fakeSignatures().mutex);
        fakeSignatures().stampReads = 0;
    }
    WindowsProcessProbeFunctions functions = fakeFunctions();
    functions.signature = bindingSignatureFunctions();
    WindowsProcessProbe probe(functions);

    const ProcessCounters process = sampleUntilSigned(probe);
    EXPECT_EQ(process.signature.get().signature, ImageSignature::Embedded);
    EXPECT_EQ(process.signature.get().signer, "Signer of C:\\fake\\renamed.exe");
    EXPECT_EQ(process.publisher, "Publisher of C:\\fake\\renamed.exe");
    {
        const std::scoped_lock lock(fakeSignatures().mutex);
        EXPECT_EQ(fakeSignatures().stampReads, 0) << "the file at the path (C:\\fake\\app.exe) is never opened";
    }
    const std::scoped_lock lock(fakeBindings().mutex);
    ASSERT_EQ(fakeBindings().asked.size(), 1U);
    EXPECT_EQ(fakeBindings().asked.front().pid, static_cast<std::int32_t>(PID));
    EXPECT_EQ(fakeBindings().asked.front().startTimeTicks, process.startTimeTicks) << "bound by the process's identity";
}

TEST_F(WindowsProcessProbeSeamTest, AnImageThatCantBeBoundShowsUnknownAndNoPublisher)
{
    {
        const std::scoped_lock lock(fakeBindings().mutex);
        fakeBindings().asked.clear();
        fakeBindings().refuse = true;
    }
    WindowsProcessProbeFunctions functions = fakeFunctions();
    functions.signature = bindingSignatureFunctions();
    WindowsProcessProbe probe(functions);

    const ProcessCounters process = sampleUntilSigned(probe);
    EXPECT_EQ(process.signature.get().signature, ImageSignature::Unknown);
    EXPECT_TRUE(process.signature.get().note.contains("weren't read")) << process.signature.get().note;
    EXPECT_TRUE(process.publisher.empty()) << process.publisher;
    fake().now += std::chrono::hours(1); // Past every TTL: still none, never read from the path
    EXPECT_TRUE(find(probe.enumerate()).publisher.empty());
    const std::scoped_lock lock(fakeBindings().mutex);
    fakeBindings().refuse = false;
}

// A process that opens but whose path query fails (a system process with no file) is never sent for a check, and says
// why, as a refused open does (#5169); a later read that names it gets the real check.
TEST_F(WindowsProcessProbeSeamTest, AnUnreadableImagePathIsNeverSentForASignatureCheck)
{
    {
        const std::scoped_lock lock(fakeSignatures().mutex);
        fakeSignatures().checks = 0;
    }
    fake().failImagePath = true;
    WindowsProcessProbeFunctions functions = fakeFunctions();
    functions.signature = fakeSignatureFunctions();
    WindowsProcessProbe probe(functions);
    (void) probe.enumerate();
    fake().now += std::chrono::hours(1);
    const ProcessCounters unread = find(probe.enumerate());
    EXPECT_EQ(unread.signature.get().signature, ImageSignature::Unknown);
    EXPECT_EQ(unread.signature.get().note, SIGNATURE_PATH_REFUSED_NOTE);
    {
        const std::scoped_lock lock(fakeSignatures().mutex);
        EXPECT_EQ(fakeSignatures().checks, 0) << "nothing to check, and nothing asked for";
    }

    fake().failImagePath = false;
    fake().now += std::chrono::hours(1); // The next heavy read tries the path again
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    ProcessCounters process = find(probe.enumerate());
    while (process.signature.get().signature != ImageSignature::Embedded && std::chrono::steady_clock::now() < deadline)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        process = find(probe.enumerate());
    }
    EXPECT_EQ(process.signature.get().signature, ImageSignature::Embedded) << "named now: its real check comes";
}

// --- The app a process belongs to (#3457) ---------------------------------------------------------

/// What the app-identity fakes answer, and how often they were asked.
struct FakeApps
{
    Windows::PackageIdentity package;
    std::map<std::uint32_t, std::string> windowIds; ///< By PID: the AppUserModelID its window sets
    std::map<std::string, std::string> names;       ///< By AppUserModelID: the Start menu's name
    int packageReads = 0;
    int walks = 0;
    std::vector<std::uint32_t> lastWalkPids;
    std::size_t lastWalkWindows = 0; ///< How many of the sample's windows the lookup was handed
};

/// The names looked up, and the thread the last was looked up on: the app-name worker's (#3718), not the test's.
std::atomic<int>& fakeNameLookups()
{
    static std::atomic<int> count{0};
    return count;
}

std::atomic<std::thread::id>& fakeNameThread()
{
    static std::atomic<std::thread::id> thread;
    return thread;
}

FakeApps& fakeApps()
{
    static FakeApps state;
    return state;
}

Windows::PackageIdentity fakePackageIdentity(HANDLE /*process*/)
{
    ++fakeApps().packageReads;
    return fakeApps().package;
}

void fakeWindowAppIds(std::span<const Windows::TopLevelWindow> windows,
                      std::span<const std::uint32_t> pids,
                      std::vector<Windows::WindowAppId>& found)
{
    ++fakeApps().walks;
    fakeApps().lastWalkPids.assign(pids.begin(), pids.end());
    fakeApps().lastWalkWindows = windows.size();
    found.clear();
    for (const std::uint32_t pid : pids)
    {
        if (const auto it = fakeApps().windowIds.find(pid); it != fakeApps().windowIds.end())
        {
            found.push_back({.pid = pid, .appUserModelId = it->second});
        }
    }
}

std::string fakeAppDisplayName(const std::string& appUserModelId)
{
    ++fakeNameLookups();
    fakeNameThread() = std::this_thread::get_id();
    const auto it = fakeApps().names.find(appUserModelId);
    return (it != fakeApps().names.end()) ? it->second : std::string{};
}

WindowsProcessProbeFunctions appFunctions()
{
    WindowsProcessProbeFunctions functions = fakeFunctions();
    functions.app = {
        .packageIdentity = &fakePackageIdentity,
        .windowAppIds = &fakeWindowAppIds,
        .appDisplayName = &fakeAppDisplayName,
    };
    return functions;
}

class WindowsProcessAppIdentityTest : public WindowsProcessProbeSeamTest
{
  protected:
    void SetUp() override
    {
        WindowsProcessProbeSeamTest::SetUp();
        fakeApps() = FakeApps{};
        fakeNameLookups() = 0;
        fakeNameThread() = std::thread::id{};
    }

    /// Samples @p probe until the fake process's app is named @p name (the app-name worker answers on a later
    /// sample, #3718), at most 10 s; the counters of the last sample.
    static ProcessCounters sampleUntilNamed(WindowsProcessProbe& probe, std::string_view name)
    {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        ProcessCounters process = find(probe.enumerate());
        while (process.appName != name && std::chrono::steady_clock::now() < deadline)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            process = find(probe.enumerate());
        }
        return process;
    }
};

// A packaged process: its package is read once, with its first handle, and named once, from the second sample
// (#3714: the first is the sampler's seed); past every TTL neither is read again, and its windows are never walked
// for an ID. A reused PID is a new process.
TEST_F(WindowsProcessAppIdentityTest, APackageIsReadAndNamedOnceAProcess)
{
    fakeApps().package = {
        .family = "Microsoft.WindowsTerminal_8wekyb3d8bbwe",
        .appUserModelId = "Microsoft.WindowsTerminal_8wekyb3d8bbwe!App",
    };
    fakeApps().names["Microsoft.WindowsTerminal_8wekyb3d8bbwe!App"] = "Windows Terminal";
    WindowsProcessProbe probe(appFunctions());
    EXPECT_TRUE(probe.capabilities().hasAppIds);
    const ProcessCounters seed = find(probe.enumerate());
    EXPECT_EQ(seed.packageFamily, "Microsoft.WindowsTerminal_8wekyb3d8bbwe");
    EXPECT_EQ(seed.appUserModelId, "Microsoft.WindowsTerminal_8wekyb3d8bbwe!App");
    EXPECT_TRUE(seed.appName.empty()) << "not named on the first sample";
    EXPECT_EQ(fakeNameLookups(), 0) << "nor asked for";
    const ProcessCounters first = sampleUntilNamed(probe, "Windows Terminal");
    EXPECT_EQ(first.appName, "Windows Terminal");
    EXPECT_NE(fakeNameThread().load(), std::this_thread::get_id()) << "named on the app-name worker, never the sampler (#3718)";

    fakeApps().package = {};
    for (int sample = 0; sample < 3; ++sample)
    {
        fake().now += std::chrono::hours(1);
        const ProcessCounters again = find(probe.enumerate());
        EXPECT_EQ(again.packageFamily, "Microsoft.WindowsTerminal_8wekyb3d8bbwe");
        EXPECT_EQ(again.appName, "Windows Terminal");
    }
    EXPECT_EQ(fakeApps().packageReads, 1);
    EXPECT_EQ(fakeNameLookups(), 1);
    EXPECT_EQ(std::ranges::count(fakeApps().lastWalkPids, PID), 0) << "a packaged process's windows aren't looked at";

    fake().processes.front().createTime += 1; // The PID now belongs to a new, unpackaged process
    EXPECT_TRUE(find(probe.enumerate()).packageFamily.empty());
    EXPECT_EQ(fakeApps().packageReads, 2);
}

// The benchmarks' seam (#4281): after the second sample asks for the app's name, waiting for idle returns once the
// app-name worker has answered, with no sleep.
TEST_F(WindowsProcessAppIdentityTest, WaitingForTheStartupWorkersReturnsOnceTheAppNameIsLooked)
{
    fakeApps().package = {
        .family = "Microsoft.WindowsTerminal_8wekyb3d8bbwe",
        .appUserModelId = "Microsoft.WindowsTerminal_8wekyb3d8bbwe!App",
    };
    fakeApps().names["Microsoft.WindowsTerminal_8wekyb3d8bbwe!App"] = "Windows Terminal";
    WindowsProcessProbe probe(appFunctions());
    (void) probe.enumerate();
    (void) probe.enumerate(); // Asks for the name
    EXPECT_TRUE(probe.waitForStartupWorkersIdle(std::chrono::seconds(10)));
    EXPECT_EQ(fakeNameLookups(), 1);
    EXPECT_EQ(find(probe.enumerate()).appName, "Windows Terminal");
}

// With nothing queued, and with no worker at all (a fake probe without the calls), it returns at once, true.
TEST_F(WindowsProcessAppIdentityTest, WaitingForTheStartupWorkersWithNothingToWaitForReturnsAtOnce)
{
    WindowsProcessProbe withWorkers(appFunctions());
    EXPECT_TRUE(withWorkers.waitForStartupWorkersIdle(std::chrono::seconds(10)));
    EXPECT_TRUE(withWorkers.waitForStartupWorkersIdle(std::chrono::milliseconds(0)));

    WindowsProcessProbe bare(fakeFunctions());
    (void) bare.enumerate();
    EXPECT_TRUE(bare.waitForStartupWorkersIdle(std::chrono::milliseconds(0)));
}

// An unpackaged process: its windows are looked at from the sample after it is first listed, again only
// once a heavy TTL has passed, and no more once one sets an AppUserModelID, which it then keeps.
TEST_F(WindowsProcessAppIdentityTest, AnUnpackagedProcesssWindowsAreLookedAtUntilOneSetsAnId)
{
    WindowsProcessProbe probe(appFunctions());
    EXPECT_TRUE(find(probe.enumerate()).appUserModelId.empty());
    EXPECT_EQ(fakeApps().walks, 0) << "a process first listed has no cache entry to look for yet";

    EXPECT_TRUE(find(probe.enumerate()).appUserModelId.empty());
    EXPECT_EQ(fakeApps().walks, 1);
    EXPECT_EQ(fakeApps().lastWalkPids, (std::vector<std::uint32_t>{PID}));
    (void) probe.enumerate();
    EXPECT_EQ(fakeApps().walks, 1) << "not again before the heavy TTL";

    fakeApps().windowIds[PID] = "Contoso.Editor";
    fakeApps().names["Contoso.Editor"] = "Contoso Editor";
    fake().now += std::chrono::hours(1);
    const ProcessCounters found = find(probe.enumerate());
    EXPECT_EQ(fakeApps().walks, 2);
    EXPECT_EQ(found.appUserModelId, "Contoso.Editor");
    EXPECT_TRUE(found.packageFamily.empty());
    EXPECT_EQ(sampleUntilNamed(probe, "Contoso Editor").appName, "Contoso Editor");

    fakeApps().windowIds.clear();
    fake().now += std::chrono::hours(1);
    EXPECT_EQ(find(probe.enumerate()).appUserModelId, "Contoso.Editor") << "kept once found";
    EXPECT_EQ(fakeApps().walks, 2) << "no walk while nothing is due";
}

// #5180: a process whose windows set no ID is looked at less and less often: a heavy TTL after the first look, then
// WINDOW_APP_ID_SECOND_RETRY_SECONDS, then every WINDOW_APP_ID_LATER_RETRY_SECONDS.
TEST_F(WindowsProcessAppIdentityTest, LooksThatFindNoIdBackOff)
{
    const std::chrono::milliseconds ttl = heavyTtl();
    WindowsProcessProbe probe(appFunctions());
    (void) probe.enumerate(); // Listed
    (void) probe.enumerate();
    EXPECT_EQ(fakeApps().walks, 1) << "the first look, the sample after it is listed";

    int looks = 1;
    const auto expectNextLookAfter = [&](std::chrono::steady_clock::duration wait)
    {
        fake().now += wait - std::chrono::milliseconds(1);
        (void) probe.enumerate();
        EXPECT_EQ(fakeApps().walks, looks) << "not before its wait";
        fake().now += std::chrono::milliseconds(1);
        (void) probe.enumerate();
        EXPECT_EQ(fakeApps().walks, ++looks) << "looked at once its wait has passed";
    };
    expectNextLookAfter(ttl);
    expectNextLookAfter(std::chrono::seconds(Domain::Sampling::WINDOW_APP_ID_SECOND_RETRY_SECONDS));
    expectNextLookAfter(std::chrono::seconds(Domain::Sampling::WINDOW_APP_ID_LATER_RETRY_SECONDS));
    expectNextLookAfter(std::chrono::seconds(Domain::Sampling::WINDOW_APP_ID_LATER_RETRY_SECONDS));

    fakeApps().windowIds[PID] = "Contoso.Editor"; // Found on the next look, and kept
    fake().now += std::chrono::seconds(Domain::Sampling::WINDOW_APP_ID_LATER_RETRY_SECONDS);
    EXPECT_EQ(find(probe.enumerate()).appUserModelId, "Contoso.Editor");
    EXPECT_EQ(fakeApps().walks, ++looks);
}

/// The windows the fake walk finds this sample (#5180): each a visible top-level window of the process given.
std::vector<Windows::TopLevelWindow>& fakeWindows()
{
    static std::vector<Windows::TopLevelWindow> windows;
    return windows;
}

// #5180: a process that shows more of the windows the lookup reads than it has since its back-off last started over is
// looked at on that sample, however long its wait, and its back-off starts over. The same windows, fewer, or a window
// closed and opened again change nothing.
TEST_F(WindowsProcessAppIdentityTest, ANewVisibleWindowStartsTheBackOffOver)
{
    const std::chrono::milliseconds ttl = heavyTtl();
    fakeWindows() = {{.pid = PID}};
    WindowsProcessProbeFunctions functions = appFunctions();
    functions.system.topLevelWindows = [](std::vector<Windows::TopLevelWindow>& windows)
    {
        windows = fakeWindows();
    };
    WindowsProcessProbe probe(functions);
    (void) probe.enumerate(); // Listed
    (void) probe.enumerate();
    fake().now += ttl;
    (void) probe.enumerate();
    fake().now += std::chrono::seconds(Domain::Sampling::WINDOW_APP_ID_SECOND_RETRY_SECONDS);
    (void) probe.enumerate();
    EXPECT_EQ(fakeApps().walks, 3) << "three looks: the next waits WINDOW_APP_ID_LATER_RETRY_SECONDS";

    fake().now += std::chrono::seconds(1);
    fakeWindows() = {{.pid = PID}, {.pid = PID + 4}}; // Another process's window: not this one's
    (void) probe.enumerate();
    EXPECT_EQ(fakeApps().walks, 3);

    fake().now += std::chrono::seconds(1);
    fakeWindows() = {{.pid = PID}, {.pid = PID + 4}, {.pid = PID}}; // A window of its own
    (void) probe.enumerate();
    EXPECT_EQ(fakeApps().walks, 4) << "looked at on the sample that shows it";
    EXPECT_EQ(fakeApps().lastWalkPids, (std::vector<std::uint32_t>{PID}));

    fake().now += ttl - std::chrono::milliseconds(1);
    (void) probe.enumerate();
    EXPECT_EQ(fakeApps().walks, 4) << "the same windows: its new wait holds";
    fake().now += std::chrono::milliseconds(1);
    (void) probe.enumerate();
    EXPECT_EQ(fakeApps().walks, 5) << "a heavy TTL on: the back-off started over";

    fake().now += std::chrono::seconds(1);
    fakeWindows() = {{.pid = PID}}; // One closed: no look
    (void) probe.enumerate();
    EXPECT_EQ(fakeApps().walks, 5);
    fake().now += std::chrono::seconds(1);
    fakeWindows() = {{.pid = PID}, {.pid = PID}}; // And opened again: no more than it had, so no look
    (void) probe.enumerate();
    EXPECT_EQ(fakeApps().walks, 5);
    fake().now += std::chrono::seconds(1);
    fakeWindows() = {{.pid = PID}, {.pid = PID}, {.pid = PID}}; // More than it had: a look
    (void) probe.enumerate();
    EXPECT_EQ(fakeApps().walks, 6);

    fakeApps().windowIds[PID] = "Contoso.Editor";
    fake().now += std::chrono::seconds(1);
    fakeWindows() = {{.pid = PID}, {.pid = PID}, {.pid = PID}, {.pid = PID}};
    EXPECT_EQ(find(probe.enumerate()).appUserModelId, "Contoso.Editor");
    fake().now += std::chrono::seconds(1);
    fakeWindows() = {{.pid = PID}, {.pid = PID}, {.pid = PID}, {.pid = PID}, {.pid = PID}};
    (void) probe.enumerate();
    EXPECT_EQ(fakeApps().walks, 7) << "found once: no window makes it look again";
}

// #5180: windows the lookup never reads don't start the back-off over. An owned popup (a tooltip, menu or dropdown)
// coming and going as the pointer moves, or a window that stops answering, leaves the process on its wait.
TEST_F(WindowsProcessAppIdentityTest, APopupOrHungWindowComingAndGoingDoesntStartTheBackOffOver)
{
    const std::chrono::milliseconds ttl = heavyTtl();
    fakeWindows() = {{.pid = PID}};
    WindowsProcessProbeFunctions functions = appFunctions();
    functions.system.topLevelWindows = [](std::vector<Windows::TopLevelWindow>& windows)
    {
        windows = fakeWindows();
    };
    WindowsProcessProbe probe(functions);
    (void) probe.enumerate(); // Listed
    (void) probe.enumerate();
    fake().now += ttl;
    (void) probe.enumerate();
    EXPECT_EQ(fakeApps().walks, 2) << "two looks: the next waits WINDOW_APP_ID_SECOND_RETRY_SECONDS";

    for (int second = 1; second < Domain::Sampling::WINDOW_APP_ID_SECOND_RETRY_SECONDS; ++second)
    {
        fake().now += std::chrono::seconds(1);
        switch (second % 3)
        {
        case 0:
            fakeWindows() = {{.pid = PID}, {.pid = PID, .owned = true}}; // A tooltip shows
            break;
        case 1:
            fakeWindows() = {{.pid = PID}, {.pid = PID, .owned = true}, {.pid = PID, .owned = true}}; // And a menu
            break;
        default:
            fakeWindows() = {{.pid = PID}, {.pid = PID, .hung = true}}; // A window that stopped answering
            break;
        }
        (void) probe.enumerate();
    }
    EXPECT_EQ(fakeApps().walks, 2) << "none of them is a window the lookup reads";
    fake().now += std::chrono::seconds(1);
    fakeWindows() = {{.pid = PID}};
    (void) probe.enumerate();
    EXPECT_EQ(fakeApps().walks, 3) << "looked at once its wait has passed, as before";
}

// #3705: a sample that looks for window IDs walks the desktop once, the Not responding check and the lookup
// both reading that one walk's windows.
TEST_F(WindowsProcessAppIdentityTest, ASampleThatLooksForWindowIdsWalksTheWindowsOnce)
{
    static int windowWalks = 0;
    windowWalks = 0;
    WindowsProcessProbeFunctions functions = appFunctions();
    functions.system.topLevelWindows = [](std::vector<Windows::TopLevelWindow>& windows)
    {
        ++windowWalks;
        windows = {{.hungPid = PID, .hung = true}, {}};
    };
    fakeApps().windowIds[PID] = "Contoso.Editor";
    WindowsProcessProbe probe(functions);
    (void) probe.enumerate(); // Listed
    const ProcessCounters looked = find(probe.enumerate());
    EXPECT_EQ(fakeApps().walks, 1) << "the second sample looks for its window's ID";
    EXPECT_EQ(windowWalks, 2) << "one walk a sample, the lookup's included";
    EXPECT_EQ(fakeApps().lastWalkWindows, 2U) << "the lookup reads that sample's windows";
    EXPECT_TRUE(looked.notResponding);
    EXPECT_EQ(looked.appUserModelId, "Contoso.Editor");
}

// Every ID the walk finds is named off the sample (#3718), once per AppUserModelID however many processes
// share it.
TEST_F(WindowsProcessAppIdentityTest, NamesAreLookedUpOffTheSampleOnceAnId)
{
    fake().processes.clear();
    for (DWORD i = 0; i < 6; ++i)
    {
        fake().processes.push_back(
            FakeProcess{.pid = 100 + i, .createTime = 133'000'000'000'000'000 + i, .name = L"app.exe", .threadIds = {}});
        fakeApps().windowIds[100 + i] = (i < 5) ? std::format("App.{}", i) : std::string("App.0");
    }
    for (int i = 0; i < 5; ++i)
    {
        fakeApps().names[std::format("App.{}", i)] = std::format("Name {}", i);
    }
    WindowsProcessProbe probe(appFunctions());
    (void) probe.enumerate(); // Listed
    std::vector<ProcessCounters> processes = probe.enumerate();
    EXPECT_EQ(fakeApps().walks, 1);
    EXPECT_EQ(std::ranges::count_if(processes, [](const ProcessCounters& p) { return !p.appUserModelId.empty(); }), 6)
        << "every ID is found in the one walk";

    const auto named = [](const std::vector<ProcessCounters>& sample)
    {
        return std::ranges::count_if(sample, [](const ProcessCounters& p) { return !p.appName.empty(); });
    };
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (named(processes) < 6 && std::chrono::steady_clock::now() < deadline)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        processes = probe.enumerate();
    }
    EXPECT_EQ(named(processes), 6);
    EXPECT_EQ(fakeNameLookups(), 5) << "App.0's second process uses the first's answer";
    (void) probe.enumerate();
    EXPECT_EQ(fakeNameLookups(), 5);
}

// Without the reads (a test's table, or the calls missing) Group: App isn't offered and nothing is read.
TEST_F(WindowsProcessAppIdentityTest, WithoutTheReadsThereAreNoAppIds)
{
    WindowsProcessProbe probe(fakeFunctions());
    EXPECT_FALSE(probe.capabilities().hasAppIds);
    (void) probe.enumerate();
    const ProcessCounters p = find(probe.enumerate());
    EXPECT_TRUE(p.packageFamily.empty());
    EXPECT_TRUE(p.appUserModelId.empty());

    WindowsProcessProbeFunctions windowsOnly = fakeFunctions();
    windowsOnly.app.windowAppIds = &fakeWindowAppIds;
    EXPECT_TRUE(WindowsProcessProbe(windowsOnly).capabilities().hasAppIds);
}

// A process that can't be opened has no package read, but its windows are still looked at: that needs no handle.
TEST_F(WindowsProcessAppIdentityTest, AnUnopenableProcesssWindowsAreStillLookedAt)
{
    fake().failOpenProcess = true;
    fakeApps().windowIds[PID] = "Contoso.Admin";
    WindowsProcessProbe probe(appFunctions());
    (void) probe.enumerate();
    EXPECT_EQ(find(probe.enumerate()).appUserModelId, "Contoso.Admin");
    EXPECT_EQ(fakeApps().packageReads, 0);
}

// A window's ID, then the package's once a handle opens: the name follows the new ID, not the old one's.
TEST_F(WindowsProcessAppIdentityTest, TheNameFollowsAChangedAppUserModelId)
{
    fake().failOpenProcess = true;
    fakeApps().windowIds[PID] = "Contoso.Window";
    fakeApps().names["Contoso.Window"] = "Window Name";
    fakeApps().names["Contoso.App_1a2b3c!App"] = "Packaged Name";
    WindowsProcessProbe probe(appFunctions());
    (void) probe.enumerate();
    const ProcessCounters fromWindow = sampleUntilNamed(probe, "Window Name");
    EXPECT_EQ(fromWindow.appUserModelId, "Contoso.Window");
    EXPECT_EQ(fromWindow.appName, "Window Name");

    fake().failOpenProcess = false;
    fakeApps().package = {.family = "Contoso.App_1a2b3c", .appUserModelId = "Contoso.App_1a2b3c!App"};
    fake().now += std::chrono::hours(1); // The next handle opens with the details' TTL
    EXPECT_EQ(find(probe.enumerate()).appUserModelId, "Contoso.App_1a2b3c!App");
    const ProcessCounters fromPackage = sampleUntilNamed(probe, "Packaged Name");
    EXPECT_EQ(fromPackage.packageFamily, "Contoso.App_1a2b3c");
    EXPECT_EQ(fromPackage.appName, "Packaged Name");
    EXPECT_EQ(fakeNameLookups(), 2);
}

// #3457: nothing the per-window work throws escapes the EnumWindows callback, an allocation failure or anything
// else: the callback stops the walk (FALSE) and records it. A visit that says stop stops it too, unrecorded.
TEST(WindowsAppIdentityTest, AThrowingWindowVisitStopsTheWalkInsideTheCallback)
{
    int calls = 0;
    Windows::WindowVisitor outOfMemory{
        .visit = [&calls](HWND /*window*/) -> bool
        {
            ++calls;
            throw std::bad_alloc();
        },
        .failed = false,
    };
    EXPECT_EQ(Windows::guardedWindowCallback(nullptr, reinterpret_cast<LPARAM>(&outOfMemory)), FALSE);
    EXPECT_TRUE(outOfMemory.failed);

    Windows::WindowVisitor otherError{
        .visit = [](HWND /*window*/) -> bool { throw std::runtime_error("per-window work failed"); },
        .failed = false,
    };
    EXPECT_EQ(Windows::guardedWindowCallback(nullptr, reinterpret_cast<LPARAM>(&otherError)), FALSE);
    EXPECT_TRUE(otherError.failed);

    Windows::WindowVisitor carriesOn{.visit = [](HWND /*window*/) { return true; }, .failed = false};
    EXPECT_EQ(Windows::guardedWindowCallback(nullptr, reinterpret_cast<LPARAM>(&carriesOn)), TRUE);
    EXPECT_FALSE(carriesOn.failed);
    Windows::WindowVisitor stops{.visit = [](HWND /*window*/) { return false; }, .failed = false};
    EXPECT_EQ(Windows::guardedWindowCallback(nullptr, reinterpret_cast<LPARAM>(&stops)), FALSE);
    EXPECT_FALSE(stops.failed);
    Windows::WindowVisitor noVisit;
    EXPECT_EQ(Windows::guardedWindowCallback(nullptr, reinterpret_cast<LPARAM>(&noVisit)), FALSE);
    EXPECT_EQ(Windows::guardedWindowCallback(nullptr, 0), FALSE);

    // Through the real walk over this desktop's windows (it changes nothing): the first window's throw ends it.
    calls = 0;
    outOfMemory.failed = false;
    static_cast<void>(EnumWindows(&Windows::guardedWindowCallback, reinterpret_cast<LPARAM>(&outOfMemory)));
    EXPECT_LE(calls, 1);
    EXPECT_EQ(outOfMemory.failed, calls == 1);
}

// The real reads: TaskSmackTests itself is unpackaged, a lookup for no processes finds nothing, and the probe's
// own table points at them.
TEST(WindowsAppIdentityTest, TheRealReadsOnThisUnpackagedTestProcess)
{
    const Windows::PackageIdentity self = Windows::readPackageIdentity(GetCurrentProcess());
    EXPECT_TRUE(self.family.empty());
    EXPECT_TRUE(self.appUserModelId.empty());
    EXPECT_TRUE(Windows::readPackageIdentity(nullptr).family.empty());

    std::vector<Windows::WindowAppId> found{{.pid = 1, .appUserModelId = "stale"}};
    Windows::windowAppUserModelIds({}, {}, found);
    EXPECT_TRUE(found.empty());

    // Over the real walk (#3705): no process asked about finds nothing; nor does a hung window, a window that
    // isn't one, or one whose process wasn't asked about.
    std::vector<Windows::TopLevelWindow> windows;
    WindowsProcessDetailReads::topLevelWindows(windows);
    found = {{.pid = 1, .appUserModelId = "stale"}};
    Windows::windowAppUserModelIds(windows, {}, found);
    EXPECT_TRUE(found.empty());
    const std::vector<Windows::TopLevelWindow> skipped{
        {.window = GetDesktopWindow(), .hung = true},
        {.window = nullptr},
        {.window = GetDesktopWindow()},
    };
    const std::vector<std::uint32_t> asked{1}; // Not the desktop window's process
    Windows::windowAppUserModelIds(skipped, asked, found);
    EXPECT_TRUE(found.empty());
    EXPECT_TRUE(Windows::appDisplayName("").empty());

    const WindowsProcessProbeFunctions real = WindowsProcessProbe::systemFunctions();
    EXPECT_EQ(real.app.packageIdentity, &Windows::readPackageIdentity);
    EXPECT_EQ(real.app.windowAppIds, &Windows::windowAppUserModelIds);
    EXPECT_EQ(real.app.appDisplayName, &Windows::appDisplayName);
}

// --- Failure branches (#5192) -----------------------------------------------------------------------------------

// A second refused process whose service runs as the same account is named from the account name cache: the SID of
// the account is looked up once, not once a process.
TEST_F(WindowsProcessProbeSeamTest, TwoServicesRunningAsOneAccountAreNamedByOneLookup)
{
    fake().processes = {FakeProcess{}, processWithPid(PID + 4)};
    fake().servicePid = PID;
    fake().servicePid2 = PID + 4;
    fake().user = L"backup";
    WindowsProcessProbe probe(refusedFunctions());
    const std::vector<ProcessCounters> processes = probe.enumerate();
    ASSERT_EQ(processes.size(), 2U);
    for (const ProcessCounters& process : processes)
    {
        EXPECT_EQ(process.user, "backup");
        EXPECT_TRUE(process.userInferred);
    }
    EXPECT_EQ(fake().lookupCalls, 1) << "the second service's account came from the cache";
}

// An account whose SID has no name is never cached: it is asked about again by each look, and no owner is claimed.
TEST_F(WindowsProcessProbeSeamTest, AServicesAccountWhoseSidHasNoNameIsNotCachedAndIsAskedAgain)
{
    fake().servicePid = PID;
    fake().failLookup = true;
    WindowsProcessProbe probe(refusedFunctions());
    const ProcessCounters first = find(probe.enumerate());
    EXPECT_TRUE(first.user.empty());
    EXPECT_FALSE(first.userInferred);
    EXPECT_EQ(fake().lookupCalls, 1);

    (void) probe.enumerate(); // The next look is the next sample: the first three are early ones
    EXPECT_EQ(fake().lookupCalls, 2) << "not cached: asked again";

    fake().failLookup = false;
    fake().user = L"backup";
    const ProcessCounters named = find(probe.enumerate());
    EXPECT_EQ(named.user, "backup");
    EXPECT_TRUE(named.userInferred);
}

// Without the call that looks an account up by name, a service's account can't become a SID and nothing is claimed.
TEST_F(WindowsProcessProbeSeamTest, WithoutTheAccountNameLookupAServicesOwnerIsNotWorkedOut)
{
    fake().servicePid = PID;
    WindowsProcessProbeFunctions functions = refusedFunctions();
    functions.token.lookupAccountNameW = nullptr;
    WindowsProcessProbe probe(functions);
    const ProcessCounters process = find(probe.enumerate());
    EXPECT_TRUE(process.user.empty());
    EXPECT_FALSE(process.userInferred);
    EXPECT_EQ(fake().nameLookups, 0);
    EXPECT_EQ(fake().lookupCalls, 0);
}

// A token user whose SID isn't whole inside the bytes read (a pointer outside them, or more sub-authorities than the
// bytes hold) still names the account, but the name isn't cached by a SID that can't be trusted: its token is read, and
// the account looked up, on each heavy refresh.
TEST_F(WindowsProcessProbeSeamTest, ASidThatIsntWholeInsideTheTokenReadIsNamedButNeverKept)
{
    for (const auto shape : {FakeWin::SidShape::OutsideTheBuffer, FakeWin::SidShape::PastTheBuffer})
    {
        SetUp();
        fake().sidShape = shape;
        WindowsProcessProbe probe(fakeFunctions());
        EXPECT_EQ(find(probe.enumerate()).user, "alice");
        const int opens = fake().tokenOpens;
        const int lookups = fake().lookupCalls;
        fake().now += std::chrono::hours(1);
        EXPECT_EQ(find(probe.enumerate()).user, "alice");
        EXPECT_GT(fake().tokenOpens, opens) << "the token is read again: no SID was kept";
        EXPECT_GT(fake().lookupCalls, lookups) << "and the account asked about again: no name was cached";
    }
}

// The signature worker is waited for as the app-name worker is: with nothing asked of it, at once and true; with a check
// asked for and held up (the fake's open waits on its mutex, which the test holds), not idle; true once it is let go.
TEST_F(WindowsProcessProbeSeamTest, WaitingForTheStartupWorkersIncludesTheSignatureWorker)
{
    WindowsProcessProbeFunctions functions = fakeFunctions();
    functions.signature = fakeSignatureFunctions();
    WindowsProcessProbe probe(functions);
    EXPECT_TRUE(probe.waitForStartupWorkersIdle(std::chrono::seconds(10)));

    std::unique_lock heldUp(fakeSignatures().mutex);
    (void) probe.enumerate(); // Asks for the check, which the worker can't begin
    EXPECT_FALSE(probe.waitForStartupWorkersIdle(std::chrono::milliseconds(0)));
    heldUp.unlock();
    EXPECT_TRUE(probe.waitForStartupWorkersIdle(std::chrono::seconds(10)));
    EXPECT_NE(sampleUntilSigned(probe).signature.get().signature, ImageSignature::NotChecked);
}

// A publisher the probe reads on the sample once the signature worker has ended (#3862) can fail to open the file by
// throwing (readHeldPublisher() only catches a throwing read): that is logged and the publisher left empty, and the
// sample goes on.
TEST_F(WindowsProcessProbeSeamTest, AThrowingOpenOfThePublishersFileAfterTheWorkerEndedLeavesThePublisherEmpty)
{
    static std::atomic<int> opens;
    opens = 0;
    WindowsProcessProbeFunctions functions = fakeFunctions();
    functions.signature = fakeSignatureFunctions();
    functions.signature->openImage = [](const std::string& /*path*/) -> std::optional<WindowsSignature::OpenedImage>
    {
        if (++opens > 1) // the worker's open; the sample's, once the worker has ended, throws
        {
            throw std::runtime_error("out of memory opening the image");
        }
        const WindowsSignature::FileId id{.volumeSerial = 1, .id = {1}};
        return WindowsSignature::OpenedImage{.file = {}, .stamp = {.fileId = id, .changeTime = 1, .size = 2, .usn = 3}};
    };
    functions.signature->verifyEmbeddedSignature = [](const std::string& /*path*/, void* /*file*/) -> WindowsSignature::TrustCheck
    {
        // NOLINTNEXTLINE(bugprone-std-exception-baseclass,hicpp-exception-baseclass) - the point: what ends the worker
        throw 42;
    };
    functions.signature->readPublisher = [](const std::string& path, void* /*file*/)
    {
        return "Publisher of " + path;
    };
    WindowsProcessProbe probe(functions);
    const ProcessCounters failed = sampleUntilSigned(probe);
    EXPECT_EQ(failed.signature.get().signature, ImageSignature::Unknown);
    EXPECT_GE(opens.load(), 2) << "the sample tried to read the publisher itself";
    EXPECT_TRUE(failed.publisher.empty());
    EXPECT_EQ(find(probe.enumerate()).user, "alice") << "the sample went on";
}

// A package's AppUserModelID without a way to look its name up is kept, and the name is never asked for.
TEST_F(WindowsProcessAppIdentityTest, AnAppUserModelIdWithoutANameLookupKeepsTheIdAndNoName)
{
    fakeApps().package = {.family = "Contoso.App_8wekyb3d8bbwe", .appUserModelId = "Contoso.App_8wekyb3d8bbwe!App"};
    WindowsProcessProbeFunctions functions = appFunctions();
    functions.app.appDisplayName = nullptr;
    WindowsProcessProbe probe(functions);
    (void) probe.enumerate();
    const ProcessCounters process = find(probe.enumerate());
    EXPECT_EQ(process.appUserModelId, "Contoso.App_8wekyb3d8bbwe!App");
    EXPECT_EQ(process.packageFamily, "Contoso.App_8wekyb3d8bbwe");
    EXPECT_TRUE(process.appName.empty());
    EXPECT_EQ(fakeNameLookups(), 0);
    EXPECT_TRUE(probe.waitForStartupWorkersIdle(std::chrono::milliseconds(0))) << "nothing to wait for";
}

// #5181: each snapshot publishes the Memory Compression process's working set, the first such entry's, and the
// time the snapshot was taken, for the system probe; a snapshot without it says so; a failed one publishes nothing.
TEST_F(WindowsProcessProbeSeamTest, EachSnapshotPublishesTheMemoryCompressionProcesssWorkingSet)
{
    const auto slot = std::make_shared<Windows::MemoryCompressionSlot>();
    WindowsProcessProbeFunctions functions = fakeFunctions();
    functions.memoryCompression = slot;
    fake().now = std::chrono::steady_clock::time_point{} + std::chrono::hours{2};
    fake().processes = {
        FakeProcess{},
        {.pid = 3808, .name = L"Memory Compression", .threadIds = {}, .workingSet = 700ULL << 20U},
        {.pid = 3900, .name = L"Memory Compression", .threadIds = {}, .workingSet = 1}, // Only the first counts
    };
    WindowsProcessProbe probe(functions);
    EXPECT_FALSE(slot->read().has_value()) << "nothing before the first snapshot";

    (void) probe.enumerate();
    std::optional<Windows::MemoryCompressionReading> reading = slot->read();
    ASSERT_TRUE(reading.has_value());
    EXPECT_TRUE(reading.value_or(Windows::MemoryCompressionReading{}).present);
    EXPECT_EQ(reading.value_or(Windows::MemoryCompressionReading{}).workingSet, 700ULL << 20U);
    EXPECT_EQ(reading.value_or(Windows::MemoryCompressionReading{}).takenAt, fake().now);

    fake().now += std::chrono::seconds{1};
    fake().processes.resize(1); // Compression turned off
    (void) probe.enumerate();
    reading = slot->read();
    ASSERT_TRUE(reading.has_value());
    EXPECT_FALSE(reading.value_or(Windows::MemoryCompressionReading{}).present);
    EXPECT_EQ(reading.value_or(Windows::MemoryCompressionReading{}).workingSet, 0U);
    EXPECT_EQ(reading.value_or(Windows::MemoryCompressionReading{}).takenAt, fake().now);

    const auto lastPublished = fake().now;
    fake().now += std::chrono::seconds{1};
    fake().failSnapshot = true;
    (void) probe.enumerate();
    reading = slot->read();
    ASSERT_TRUE(reading.has_value());
    EXPECT_EQ(reading.value_or(Windows::MemoryCompressionReading{}).takenAt, lastPublished)
        << "a failed snapshot publishes nothing, so the reading ages";
}

// #5181: without a slot (a test's table that leaves it out) nothing is published; the real table has the shared one.
TEST_F(WindowsProcessProbeSeamTest, TheRealTablePublishesToTheSharedSlotAndAFakeOneToNone)
{
    EXPECT_EQ(fakeFunctions().memoryCompression, nullptr);
    EXPECT_EQ(WindowsProcessProbe::systemFunctions().memoryCompression, Windows::sharedMemoryCompressionSlot());
    fake().processes = {{.pid = 3808, .name = L"Memory Compression", .threadIds = {}, .workingSet = 5}};
    WindowsProcessProbe probe(fakeFunctions());
    EXPECT_EQ(probe.enumerate().size(), 1U);
}

} // namespace
} // namespace Platform
// NOLINTEND(misc-include-cleaner,performance-no-int-to-ptr,cppcoreguidelines-pro-type-union-access,readability-non-const-parameter)
