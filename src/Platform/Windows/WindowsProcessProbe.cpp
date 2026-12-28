#include "WindowsProcessProbe.h"

#include "Domain/Numeric.h"
#include "Domain/SamplingConfig.h"
#include "Platform/AsciiCase.h"
#include "Platform/CpuAffinity.h"
#include "Platform/IUdpTrafficCollector.h"
#include "Platform/IoPriorityTypes.h"
#include "Platform/ThreadName.h"
#include "Platform/UdpTrafficSamples.h"
#include "WindowsEnergyMeter.h"
#include "WindowsEnergyMeterMath.h"
#include "WindowsProcessActionsMath.h"
#include "WindowsProcessProbeMath.h"

#include <spdlog/spdlog.h>

// NOLINTBEGIN(misc-include-cleaner) - Windows umbrella headers; symbols come from implementation
// sub-headers that cannot be included individually without breaking the required include order.
// clang-format off
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <windows.h>
#include <iphlpapi.h>
#include <mstcpip.h>
#include <objbase.h>
#include <sddl.h>
#include <winternl.h>
#include <winver.h>
// clang-format on
// NOLINTEND(misc-include-cleaner)

#undef max
#undef min

#include "WinString.h"
#include "WindowsAppIdentity.h"
#include "WindowsConversions.h"
#include "WindowsElevation.h"
#include "WindowsHandles.h"
#include "WindowsImageFile.h"
#include "WindowsMemoryCompressionSlot.h"
#include "WindowsNtQuery.h"
#include "WindowsProcAddress.h"
#include "WindowsProcessIdentity.h"
#include "WindowsProcessMachine.h"
#include "WindowsProcessMachineMath.h"
#include "WindowsProcessSnapshot.h"
#include "WindowsSignatureCheck.h"
#include "WindowsSignatureWorker.h"
#include "WindowsSocketTables.h"
#include "WindowsTcpRows.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <cwchar>
#include <cwctype>
#include <exception>
#include <expected>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

namespace Platform
{

// NOLINTBEGIN(misc-include-cleaner) - Windows APIs; Win32 types come from windows.h sub-headers
namespace
{

using ProcessFunctions = WindowsProcessProbeFunctions::Process;
using SystemFunctions = WindowsProcessProbeFunctions::System;
using TokenFunctions = WindowsProcessProbeFunctions::Token;

/// The most AppUserModelID names kept; past it the answers already taken are forgotten (a machine runs tens
/// of apps), and the most waiting to be looked up at once (#3718).
constexpr std::size_t APP_NAME_CACHE_MAX = 512;
constexpr std::size_t APP_NAME_QUEUE_MAX = 64;

/// The app-name worker's thread for each pass over its queue (#3718): COM, which SHCreateItemFromParsingName
/// needs on the calling thread, in the multithreaded apartment as the process sampler's own (#2731); and
/// background mode, as the signature worker's (#3070), so the shell's reads yield to everything else.
// NOLINTBEGIN(cppcoreguidelines-avoid-non-const-global-variables) - each thread's own: what its pass entered, to leave
thread_local bool t_AppNameComEntered = false;
thread_local bool t_AppNameBackground = false;
// NOLINTEND(cppcoreguidelines-avoid-non-const-global-variables)

void enterAppNameWork()
{
    t_AppNameComEntered = SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED));
    t_AppNameBackground = SetThreadPriority(GetCurrentThread(), THREAD_MODE_BACKGROUND_BEGIN) != FALSE;
}

void leaveAppNameWork()
{
    if (std::exchange(t_AppNameBackground, false))
    {
        static_cast<void>(SetThreadPriority(GetCurrentThread(), THREAD_MODE_BACKGROUND_END));
    }
    if (std::exchange(t_AppNameComEntered, false))
    {
        CoUninitialize();
    }
}

/// The bytes of the SID @p sid points at, when it lies whole inside @p buffer (the TokenUser read it
/// came in) and is valid; empty otherwise, and the name it gets is then not cached.
[[nodiscard]] std::span<const std::byte> sidBytesIn(std::span<const BYTE> buffer, PSID sid)
{
    // pointer-range check against the buffer
    const auto sidBegin = reinterpret_cast<std::uintptr_t>(sid);
    // pointer-range check against the buffer
    const auto bufferBegin = reinterpret_cast<std::uintptr_t>(buffer.data());
    const auto bufferEnd = bufferBegin + buffer.size();
    constexpr std::size_t SID_HEADER_BYTES = 8; // Revision, sub-authority count, identifier authority
    if (sidBegin < bufferBegin || sidBegin > bufferEnd || bufferEnd - sidBegin < SID_HEADER_BYTES || IsValidSid(sid) == FALSE)
    {
        return {};
    }
    const DWORD length = GetLengthSid(sid);
    if (length > bufferEnd - sidBegin)
    {
        return {};
    }
    return std::as_bytes(buffer.subspan(sidBegin - bufferBegin, length));
}

/// The user name and domain LookupAccountSidW gives @p sid; both empty when it gives none.
[[nodiscard]] AccountName lookUpAccount(const TokenFunctions& fns, PSID sid)
{
    std::array<WCHAR, 256> userName{};
    std::array<WCHAR, 256> domainName{};
    // Fallback to the actual array size constant (256) if conversion fails
    auto userNameLen = Domain::Numeric::narrowOr<DWORD>(userName.size(), DWORD{256});
    auto domainNameLen = Domain::Numeric::narrowOr<DWORD>(domainName.size(), DWORD{256});
    SID_NAME_USE sidType{SidTypeUnknown}; // LookupAccountSidW will overwrite this; SidTypeUnknown is the nearest valid zero-like sentinel
    if (fns.lookupAccountSidW(nullptr, sid, userName.data(), &userNameLen, domainName.data(), &domainNameLen, &sidType) == 0)
    {
        return {};
    }
    return {.user = WinString::wideToUtf8(userName.data()), .domain = WinString::wideToUtf8(domainName.data())};
}

/// A process's owner as its token gives it: the account's name, and the SID it was named from (#5180).
struct ProcessOwner
{
    AccountName name;
    /// AccountNameCache::keyOf() of the token user's SID; empty without a name cache, or when the SID couldn't be
    /// taken whole from the read.
    std::string sidKey;
};

/// Get the account (owner) of a process: its user name and domain (#3310). With @p names, a SID it named
/// less than its TTL before @p now isn't looked up again, and a successful lookup is stored in it (#2982), and the
/// SID's key comes back with the name, so a later refresh can name it again without the token (#5180).
[[nodiscard]] ProcessOwner
getProcessOwner(const TokenFunctions& fns, HANDLE hProcess, AccountNameCache* names, std::chrono::steady_clock::time_point now)
{
    if (hProcess == nullptr)
    {
        return {};
    }

    Windows::UniqueHandle hToken;
    if (fns.openProcessToken(hProcess, TOKEN_QUERY, hToken.put()) == 0)
    {
        return {};
    }

    // Get token user size
    DWORD tokenInfoLen = 0;
    fns.getTokenInformation(hToken.get(), TokenUser, nullptr, 0, &tokenInfoLen);
    if (tokenInfoLen == 0)
    {
        return {};
    }

    // Allocate buffer and get token user. hToken is released automatically (UniqueHandle) on
    // every exit path below, including if this allocation throws std::bad_alloc (#774's leak
    // class, one level deeper than getProcessDetails' own hProcess/hQueryInfo).
    std::vector<BYTE> tokenInfo(tokenInfoLen);
    if (fns.getTokenInformation(hToken.get(), TokenUser, tokenInfo.data(), tokenInfoLen, &tokenInfoLen) == 0)
    {
        return {};
    }

    // Look up the user name from the SID
    if (tokenInfo.size() < sizeof(TOKEN_USER))
    {
        return {};
    }

    TOKEN_USER tokenUser{};
    std::memcpy(&tokenUser, tokenInfo.data(), sizeof(TOKEN_USER));
    const std::span<const std::byte> sid = (names != nullptr) ? sidBytesIn(tokenInfo, tokenUser.User.Sid) : std::span<const std::byte>{};
    ProcessOwner owner{.name = {}, .sidKey = AccountNameCache::keyOf(sid)};
    if (names != nullptr && !sid.empty())
    {
        if (std::optional<AccountName> cached = names->findKey(owner.sidKey, now))
        {
            owner.name = std::move(*cached);
            return owner;
        }
    }

    owner.name = lookUpAccount(fns, tokenUser.User.Sid);
    if (names != nullptr && !sid.empty())
    {
        names->store(sid, owner.name, now);
    }
    return owner;
}

/// The full path of a process's executable (QueryFullProcessImageNameW). Empty when unreadable.
[[nodiscard]] std::wstring getProcessImagePath(const ProcessFunctions& fns, HANDLE hProcess)
{
    if (hProcess == nullptr)
    {
        return {};
    }
    return Windows::processImagePath(hProcess, fns.queryFullProcessImageNameW).value_or(std::wstring{});
}

// The information class is passed as a ULONG, PROCESSINFOCLASS's representation, so the extended
// classes below need no enum cast.
using NtQueryInformationProcessFn = decltype(ProcessFunctions::ntQueryInformationProcess);

[[nodiscard]] NtQueryInformationProcessFn getNtQueryInformationProcessFn() noexcept
{
    static NtQueryInformationProcessFn cachedFn = [] -> NtQueryInformationProcessFn
    {
        HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
        if (ntdll == nullptr)
        {
            return nullptr;
        }
        return Windows::getProcAddress<NtQueryInformationProcessFn>(ntdll, "NtQueryInformationProcess");
    }();

    return cachedFn;
}

// PROCESS_EXTENDED_BASIC_INFORMATION (Windows 8+). It has no information class of its own: it is
// ProcessBasicInformation (class 0) asked for with a buffer of this size whose Size field says so
// (#2312). Class 64 is ProcessTelemetryIdInformation, which refuses this buffer.
struct ProcessExtendedBasicInformation
{
    SIZE_T size = 0;
    PROCESS_BASIC_INFORMATION basicInfo{};
    ULONG flags = 0; // IsProtectedProcess, IsWow64Process, ..., IsFrozen (EXTENDED_BASIC_IS_FROZEN), ...
};
static_assert(offsetof(ProcessExtendedBasicInformation, basicInfo) == sizeof(SIZE_T));
static_assert(offsetof(ProcessExtendedBasicInformation, flags) == sizeof(SIZE_T) + sizeof(PROCESS_BASIC_INFORMATION));

constexpr ULONG PROCESS_INFO_BASIC = 0; // ProcessBasicInformation

/// PROCESS_EXTENDED_BASIC_INFORMATION::Flags, or std::nullopt if it can't be read.
[[nodiscard]] std::optional<std::uint32_t> readExtendedBasicFlags(const ProcessFunctions& fns, HANDLE hProcess)
{
    auto* fn = fns.ntQueryInformationProcess;
    if (fn == nullptr)
    {
        return std::nullopt;
    }

    ProcessExtendedBasicInformation extInfo{};
    extInfo.size = sizeof(extInfo);
    ULONG returnLen = 0;

    static_assert(sizeof(extInfo) <= std::numeric_limits<ULONG>::max(), "ProcessExtendedBasicInformation size exceeds ULONG range");
    const auto extInfoSize = Domain::Numeric::narrowOr<ULONG>(sizeof(extInfo), ULONG{0});

    const NTSTATUS status = fn(hProcess, PROCESS_INFO_BASIC, &extInfo, extInfoSize, &returnLen);
    if (status < 0 || returnLen < extInfoSize)
    {
        // Not accessible, or an older Windows that filled only PROCESS_BASIC_INFORMATION
        return std::nullopt;
    }
    return std::uint32_t{extInfo.flags};
}

/// The process's power-throttling masks, or std::nullopt if they can't be read.
[[nodiscard]] std::optional<PowerThrottlingMasks> readPowerThrottling(const ProcessFunctions& fns, HANDLE hProcess)
{
    PROCESS_POWER_THROTTLING_STATE state{};
    state.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
    if (fns.getProcessInformation(hProcess, ProcessPowerThrottling, &state, sizeof(state)) == FALSE)
    {
        return std::nullopt;
    }
    return PowerThrottlingMasks{.controlMask = state.ControlMask, .stateMask = state.StateMask};
}

/// The process's status (Suspended, Efficiency Mode, or empty), or std::nullopt if neither of the
/// reads behind it could be made (windowsProcessStatus()).
[[nodiscard]] std::optional<std::string_view> getProcessStatus(const ProcessFunctions& fns, HANDLE hProcess)
{
    if (hProcess == nullptr)
    {
        return std::nullopt;
    }
    return windowsProcessStatus(readExtendedBasicFlags(fns, hProcess), readPowerThrottling(fns, hProcess));
}

/// The process's I/O priority hint (#3563): NtQueryInformationProcess(ProcessIoPriority), one ULONG on the
/// PROCESS_QUERY_LIMITED_INFORMATION handle the light details already hold. std::nullopt where it can't be read
/// (sampledIoPriority()), or without ntdll's export.
[[nodiscard]] std::optional<IoPriority> readIoPriority(const ProcessFunctions& fns, HANDLE hProcess)
{
    auto* fn = fns.ntQueryInformationProcess;
    if (hProcess == nullptr || fn == nullptr)
    {
        return std::nullopt;
    }
    ULONG value = 0;
    ULONG written = 0;
    const auto status = static_cast<std::uint32_t>(fn(hProcess, PROCESS_IO_PRIORITY_CLASS, &value, sizeof(value), &written));
    return sampledIoPriority(status, value, written);
}

// ProcessCommandLineInformation (Windows 8.1+): the command line from the process's PEB, as a
// UNICODE_STRING followed by its characters. Needs only PROCESS_QUERY_LIMITED_INFORMATION.
constexpr ULONG PROCESS_INFO_COMMAND_LINE = 60;

/// The command line a process was started with (#1156), as Linux reads it from /proc/[pid]/cmdline.
/// Empty when it can't be read: processes with no user-mode PEB (System, Registry, Memory
/// Compression, vmmem) and isolated ones (LsaIso.exe and other VBS trustlets) don't have one to read.
[[nodiscard]] std::string getProcessCommandLine(const ProcessFunctions& fns, HANDLE hProcess)
{
    auto* fn = fns.ntQueryInformationProcess;
    if (hProcess == nullptr || fn == nullptr)
    {
        return {};
    }

    // Most command lines fit the first buffer; a longer one reports the size it needs (a command
    // line is at most 32767 characters, so this stays bounded) and is read once more.
    constexpr std::size_t INITIAL_BYTES = 2048;
    constexpr std::size_t MAX_BYTES = sizeof(UNICODE_STRING) + std::size_t{65536};
    std::vector<std::byte> buffer(INITIAL_BYTES);
    NTSTATUS status = 0;
    for (int attempt = 0; attempt < 2; ++attempt)
    {
        ULONG needed = 0;
        status = fn(hProcess, PROCESS_INFO_COMMAND_LINE, buffer.data(), Domain::Numeric::narrowOr<ULONG>(buffer.size(), ULONG{0}), &needed);
        if (status >= 0 || needed <= buffer.size() || needed > MAX_BYTES)
        {
            break;
        }
        buffer.resize(needed);
    }
    if (status < 0 || buffer.size() < sizeof(UNICODE_STRING))
    {
        return {};
    }

    UNICODE_STRING commandLine{};
    std::memcpy(&commandLine, buffer.data(), sizeof(commandLine));
    if (commandLine.Buffer == nullptr || commandLine.Length == 0)
    {
        return {};
    }
    // The characters follow the header in the same buffer; reject a pointer that doesn't, as the
    // snapshot parser does for image names.
    // pointer-range check against the buffer
    const auto textBegin = reinterpret_cast<std::uintptr_t>(commandLine.Buffer);
    const auto textEnd = textBegin + commandLine.Length;
    // pointer-range check against the buffer
    const auto bufferBegin = reinterpret_cast<std::uintptr_t>(buffer.data());
    if (textBegin < bufferBegin || textEnd > bufferBegin + buffer.size())
    {
        return {};
    }
    return WinString::wideToUtf8(std::wstring_view(commandLine.Buffer, commandLine.Length / sizeof(wchar_t)));
}

/// The calls openProcessVerified() makes for the probe's opens (#4183): the seam's, closing through its closeHandle.
/// No exit check at the open: an exited process the snapshot still listed is opened, and its kept handle's
/// processHasExited() check sees it on the next read (#5179).
[[nodiscard]] Windows::ProcessIdentityFunctions identityFunctions(const ProcessFunctions& fns)
{
    return {
        .openProcess = fns.openProcess,
        .getProcessTimes = fns.getProcessTimes,
        .closeHandle = fns.closeHandle,
        .getExitCodeProcess = nullptr,
    };
}

/// Whether the process a kept handle holds has exited (#5179). GetExitCodeProcess, which a
/// PROCESS_QUERY_LIMITED_INFORMATION handle may call; WaitForSingleObject would need SYNCHRONIZE, which the handle
/// isn't opened with, and asking for it could refuse opens that succeed today. A failed call, or a process that
/// exited with code 259 (STILL_ACTIVE) itself, reads as running: its entry then goes when the snapshot stops listing it.
[[nodiscard]] bool processHasExited(const ProcessFunctions& fns, HANDLE hProcess)
{
    DWORD exitCode = STILL_ACTIVE;
    return fns.getExitCodeProcess != nullptr && fns.getExitCodeProcess(hProcess, &exitCode) != FALSE && exitCode != STILL_ACTIVE;
}

/// Query GDI object count for a process via GetGuiResources.
/// A PROCESS_QUERY_LIMITED_INFORMATION handle is enough on current Windows; documentation for older
/// releases asks for PROCESS_QUERY_INFORMATION, so a caller retries a refused read with one (#1156).
/// Returns std::nullopt when hQuery is null (process not accessible with required rights).
/// Returns 0 when the process is accessible but owns no GDI objects.
/// Note: GetGuiResources returns 0 on error as well as on genuine zero; SetLastError(0) before
/// the call lets us distinguish the two cases via GetLastError() afterwards.
[[nodiscard]] std::optional<std::int32_t> getProcessGdiObjectCount(const ProcessFunctions& fns, HANDLE hQuery)
{
    if (hQuery == nullptr)
    {
        return std::nullopt;
    }

    SetLastError(0);
    const DWORD count = fns.getGuiResources(hQuery, GR_GDIOBJECTS);
    if (count == 0 && GetLastError() != 0)
    {
        // GetGuiResources failed (e.g. insufficient access rights on this handle type).
        return std::nullopt;
    }
    return Domain::Numeric::narrowOr<std::int32_t>(count, std::int32_t{0});
}

/// The CompanyName in the version info of the PE file at @p imagePath (its publisher or vendor), uncached, read by
/// that name with GetFileVersionInfoW: for the reads that have no held file to read it through (no signature worker,
/// or a process whose start time can't be read). Every translation in VarFileInfo\Translation is tried, so a
/// localised executable's non-English table is read too. Empty if not available or on failure.
[[nodiscard]] std::string readVersionCompanyName(const std::wstring& imagePath)
{
    // GetFileVersionInfoSizeW requires a LPDWORD that receives an internal handle.
    // The handle is always set to 0 on Windows NT and later, but must be provided.
    DWORD unused = 0;
    const DWORD infoSize = GetFileVersionInfoSizeW(imagePath.c_str(), &unused);
    if (infoSize == 0)
    {
        return {};
    }

    std::vector<BYTE> buffer(infoSize);
    if (GetFileVersionInfoW(imagePath.c_str(), 0, infoSize, buffer.data()) == 0)
    {
        return {};
    }

    return Windows::versionInfoString(buffer, L"CompanyName");
}

/// readVersionCompanyName() of @p imagePath, cached by executable path; version resources do not change at runtime.
/// Returns empty string if not available or on failure.
[[nodiscard]] std::string getFilePublisher(const std::wstring& imagePath)
{
    if (imagePath.empty())
    {
        return {};
    }

    // Cache publisher by executable path — version info is static for a given binary.
    // Normalise to lowercase before lookup so that different-cased paths for the same
    // binary (which QueryFullProcessImageNameW does not guarantee to be stable) share
    // a single cache entry.
    // Only cache lookups and inserts are serialised; the expensive version-info I/O
    // is performed outside the lock so concurrent threads do not stall each other.
    // Capped and cleared on overflow, matching PDHGPUProbeImpl::instanceCache in this same file
    // family: an unbounded cache here would grow for the life of this long-running, background-
    // resident process on a system with high churn of distinct executable paths (#775). The cap
    // is approximate, not a hard ceiling: concurrent callers can each pass the size check before
    // any of them clears/inserts, so the map can briefly exceed the limit by a handful of entries
    // under contention -- acceptable for a soft memory-growth bound.
    static constexpr std::size_t MAX_PUBLISHER_CACHE_ENTRIES = 16384;
    static std::mutex s_cacheMutex;
    static std::unordered_map<std::wstring, std::string> s_cache;
    std::wstring cacheKey(imagePath);
    std::ranges::transform(
        cacheKey, cacheKey.begin(), [](wchar_t c) { return static_cast<wchar_t>(std::towlower(static_cast<wint_t>(c))); });
    // Swapped out (not cleared) under the lock: swap is O(1), so the O(n) deallocation of up to
    // MAX_PUBLISHER_CACHE_ENTRIES entries happens via this local's destructor after the lock is
    // released, instead of stalling other threads' lookups for the duration of the clear.
    std::unordered_map<std::wstring, std::string> overflowedCache;
    {
        std::scoped_lock const lock(s_cacheMutex);
        if (const auto it = s_cache.find(cacheKey); it != s_cache.end())
        {
            return it->second;
        }
        if (s_cache.size() > MAX_PUBLISHER_CACHE_ENTRIES)
        {
            // swap, not move-assign: guarantees s_cache is left empty (a moved-from map's state
            // is otherwise valid-but-unspecified), so the cap reliably resets on every overflow.
            std::swap(overflowedCache, s_cache);
        }
    }

    std::string result = readVersionCompanyName(imagePath);
    {
        std::scoped_lock const lock(s_cacheMutex);
        s_cache.try_emplace(cacheKey, result);
    }
    return result;
}

/// Fill @p image from the process's image path and, with @p readPublisher, its publisher, unless an earlier
/// read already has (#2982): neither changes while the process runs. A failed path read (an empty path)
/// leaves it unread, so the next heavy refresh tries again. The probe reads the publisher here only without a
/// signature worker, which otherwise reads it off the sampler thread with the image's check (#3703).
const ProcessImage& readProcessImage(const ProcessFunctions& fns, HANDLE hProcess, ProcessImage& image, bool readPublisher = true)
{
    if (image.read)
    {
        return image;
    }
    const std::wstring path = getProcessImagePath(fns, hProcess);
    if (path.empty())
    {
        return image;
    }
    image.path = WinString::wideToUtf8(path);
    if (readPublisher)
    {
        image.publisher = getFilePublisher(path);
    }
    image.read = true;
    return image;
}

/// Classify a process as "App", "Background Process", or "Windows Process".
/// - "App": has USER objects (owns an interactive UI window)
/// - "Windows Process": core OS components in the Windows system directories
/// - "Background Process": everything else (services, daemons, headless apps)
///
/// hQuery must be a handle GetGuiResources accepts (see getProcessGdiObjectCount); it may be
/// null, in which case the USER-objects check is skipped. imagePath is the executable's path, not
/// the command line (#1156): a quoted or argument-bearing command line would miss the heuristic.
///
/// Limitations: console apps host their window in conhost.exe, so they return
/// zero USER objects and are classified as "Background Process" even if
/// user-facing. Services with message-only windows may be misclassified as "App".
[[nodiscard]] std::string_view classifyProcessType(const ProcessFunctions& fns, HANDLE hQuery, DWORD pid, std::string_view imagePath)
{
    // PID 0 (Idle) and PID 4 (System) are always Windows processes.
    if (pid == 0 || pid == 4)
    {
        return "Windows Process";
    }

    // Check USER objects first: a non-zero count means the process owns an active
    // UI window. Inbox apps like Notepad and Paint live in System32, so this check
    // must come before the directory heuristic to classify them as "App" correctly.
    if (hQuery != nullptr)
    {
        const DWORD userObjects = fns.getGuiResources(hQuery, GR_USEROBJECTS);
        if (userObjects > 0)
        {
            return "App";
        }
    }

    // Check whether the executable lives in a Windows system directory.
    // Use case-insensitive comparison because QueryFullProcessImageNameW can
    // return paths with arbitrary casing (e.g. C:\WINDOWS\System32\...).
    if (!imagePath.empty())
    {
        std::string lowerPath(imagePath);
        std::ranges::transform(lowerPath, lowerPath.begin(), Platform::foldAscii);

        // Anchor to the drive root: check that the path starts with <letter>:\windows\
        // so that a user directory that happens to contain the word "windows" (e.g.
        // C:\Users\awindows\System32\) cannot false-match the heuristic.
        const bool isInWindowsDir = lowerPath.size() > 3 && lowerPath[1] == ':' && lowerPath.substr(2).starts_with("\\windows\\");
        const bool isInSystemDir =
            lowerPath.contains("\\system32\\") || lowerPath.contains("\\syswow64\\") || lowerPath.contains("\\systemapps\\");

        if (isInWindowsDir && isInSystemDir)
        {
            return "Windows Process";
        }
    }

    // If we could inspect USER objects (hQuery != null) and the process had none,
    // it is definitely not a GUI app: classify it as Background Process.
    // If we could NOT open the process, we cannot rule out that it owns UI windows,
    // so return an empty string to indicate the classification is unknown.
    return (hQuery != nullptr) ? "Background Process" : "";
}

/// Whether the current process token is elevated (Windows::readProcessElevated), through this probe's
/// token seam. The elevation state is constant for the lifetime of the process, so callers query it once.
[[nodiscard]] bool isCurrentProcessElevated(const TokenFunctions& fns)
{
    return Windows::readProcessElevated({.openProcessToken = fns.openProcessToken, .getTokenInformation = fns.getTokenInformation});
}

/// Every processor group with its maximum size (GetMaximumProcessorCount), as WindowsSystemProbe
/// numbers per-core CPUs by (#1247). Fixed for the boot session, so read once; active masks are
/// left 0 for readActiveProcessorMasks(). Empty if discovery failed (a group count or size of 0):
/// affinityTopology() then reports Unknown, never one group.
[[nodiscard]] std::vector<ProcessorGroupLayout> readProcessorGroupMaximums(const SystemFunctions& fns)
{
    std::vector<ProcessorGroupLayout> groups(fns.getMaximumProcessorGroupCount());
    for (std::size_t group = 0; group < groups.size(); ++group)
    {
        groups[group].maximumProcessors = fns.getMaximumProcessorCount(static_cast<WORD>(group));
        if (groups[group].maximumProcessors == 0)
        {
            spdlog::debug("GetMaximumProcessorCount({}) failed: CPU affinity unreadable", group);
            return {};
        }
    }
    return groups;
}

/// Each group's active processors, from GetLogicalProcessorInformationEx(RelationGroup), whose
/// GroupInfo lists the active groups (a group with none active gets mask 0). Hot-add or offlining
/// changes them, so they are re-read on the heavy detail cadence (#1247). False, with every mask
/// cleared, if they can't be read.
[[nodiscard]] bool readActiveProcessorMasks(const SystemFunctions& fns, std::span<ProcessorGroupLayout> groups)
{
    for (ProcessorGroupLayout& group : groups)
    {
        group.activeMask = 0;
    }
    DWORD bytes = 0;
    (void) fns.getLogicalProcessorInformationEx(RelationGroup, nullptr, &bytes);
    std::vector<std::byte> buffer(bytes);
    constexpr std::size_t GROUP_OFFSET = offsetof(SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX, Group);
    if (bytes < GROUP_OFFSET + sizeof(GROUP_RELATIONSHIP) ||
        // Safe and necessary: the API writes this variable-size structure into the byte buffer.
        fns.getLogicalProcessorInformationEx(
            RelationGroup, reinterpret_cast<SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX*>(buffer.data()), &bytes) == FALSE)
    {
        spdlog::debug("GetLogicalProcessorInformationEx(RelationGroup) failed: multi-group CPU affinity unreadable");
        return false;
    }
    // Copied out rather than indexed in place: GroupInfo is declared as a one-element array.
    GROUP_RELATIONSHIP relationship{};
    std::memcpy(&relationship, buffer.data() + GROUP_OFFSET, sizeof(relationship));
    constexpr std::size_t GROUP_INFO_OFFSET = GROUP_OFFSET + offsetof(GROUP_RELATIONSHIP, GroupInfo);
    for (std::size_t group = 0; group < relationship.ActiveGroupCount && group < groups.size(); ++group)
    {
        const std::size_t at = GROUP_INFO_OFFSET + (group * sizeof(PROCESSOR_GROUP_INFO));
        if (at + sizeof(PROCESSOR_GROUP_INFO) > bytes)
        {
            for (ProcessorGroupLayout& cleared : groups)
            {
                cleared.activeMask = 0;
            }
            return false;
        }
        PROCESSOR_GROUP_INFO info{};
        std::memcpy(&info, buffer.data() + at, sizeof(info));
        groups[group].activeMask = static_cast<std::uint64_t>(info.ActiveProcessorMask);
    }
    return true;
}

/// This Windows build number, from RtlGetVersion (GetVersionEx is manifest-dependent); 0 if it
/// can't be read, which threadsMaySpanGroups() treats as the cautious answer.
[[nodiscard]] std::uint32_t windowsBuildNumber()
{
    using RtlGetVersionFn = LONG(WINAPI*)(OSVERSIONINFOW*);
    HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    const auto rtlGetVersion = (ntdll != nullptr) ? Windows::getProcAddress<RtlGetVersionFn>(ntdll, "RtlGetVersion") : nullptr;
    OSVERSIONINFOW version{};
    version.dwOSVersionInfoSize = sizeof(version);
    if (rtlGetVersion == nullptr || rtlGetVersion(&version) != 0)
    {
        return 0;
    }
    return version.dwBuildNumber;
}

/// The detail caches' clock: std::chrono::steady_clock::now(), through a function of this file's
/// own, since a standard library function's address can't portably be taken.
[[nodiscard]] std::chrono::steady_clock::time_point steadyNow()
{
    return std::chrono::steady_clock::now();
}

/// user32's HungWindowFromGhostWindow: the hung window a ghost window stands in for. Not in the SDK's
/// headers, so looked up once; null where this Windows has none (the ghost is then not followed).
using HungWindowFromGhostFn = HWND(WINAPI*)(HWND);

[[nodiscard]] HungWindowFromGhostFn hungWindowFromGhost()
{
    static const auto fn = Windows::getProcAddress<HungWindowFromGhostFn>(GetModuleHandleW(L"user32.dll"), "HungWindowFromGhostWindow");
    return fn;
}

/// topLevelWindows()' work for one window: a visible one is recorded with whether it answers and the process
/// it shows as not responding. Once Windows has hidden a hung window behind its ghost
/// (the "(Not Responding)" stand-in DWM draws in its place, class "Ghost"), only the ghost is visible: the
/// window it stands in for is the hung one. Only what is on screen: a hidden window on a thread that doesn't
/// pump messages (a service's, a background helper's) would otherwise read as hung, though no user is waiting
/// on it. Its push can throw; guardedWindowCallback() keeps that inside the callback.
void collectTopLevelWindow(HWND window, std::vector<Windows::TopLevelWindow>& windows)
{
    if (IsWindowVisible(window) == FALSE)
    {
        return;
    }
    Windows::TopLevelWindow found{.window = window};
    DWORD pid = 0;
    if (GetWindowThreadProcessId(window, &pid) != 0)
    {
        found.pid = pid; // Whose window it is: the window AppUserModelID lookup counts each process's (#5180)
    }
    found.owned = GetWindow(window, GW_OWNER) != nullptr; // Owned windows (popups) set no app ID the lookup reads
    found.hung = IsHungAppWindow(window) != FALSE;
    HWND hung = found.hung ? window : nullptr;
    if (hung == nullptr)
    {
        constexpr int CLASS_CHARS = 8; // "Ghost" and its NUL, with room to tell a longer name apart
        std::array<wchar_t, CLASS_CHARS> className{};
        const auto fromGhost = hungWindowFromGhost();
        // GetClassNameW truncates a longer name and always ends it with a NUL.
        if (fromGhost != nullptr && GetClassNameW(window, className.data(), CLASS_CHARS) > 0 &&
            std::wstring_view(className.data()) == L"Ghost")
        {
            hung = fromGhost(window);
        }
    }
    DWORD hungPid = 0;
    if (hung != nullptr && GetWindowThreadProcessId(hung, &hungPid) != 0)
    {
        found.hungPid = hungPid;
    }
    windows.push_back(found);
}

/// Each thread's group affinity (GetThreadGroupAffinity), from the process's
/// SYSTEM_THREAD_INFORMATION records in the snapshot (#1247). Incomplete if any thread has exited,
/// can't be opened or read, or the records are missing: groupMasksFromThreads() then reports the
/// affinity unreadable rather than infer the missing threads' groups. A thread ID can be reused as
/// soon as its thread exits, so an opened thread that now belongs to another process than
/// `ownerPid` is a missing thread too, not one of this process's (review #1434).
[[nodiscard]] ThreadGroupAffinityReads
readThreadGroupAffinities(const ProcessFunctions& fns, std::span<const std::byte> threadRecords, DWORD ownerPid)
{
    ThreadGroupAffinityReads reads;
    reads.complete = threadRecords.size() >= sizeof(SYSTEM_THREAD_INFORMATION);
    for (std::size_t offset = 0; offset + sizeof(SYSTEM_THREAD_INFORMATION) <= threadRecords.size();
         offset += sizeof(SYSTEM_THREAD_INFORMATION))
    {
        SYSTEM_THREAD_INFORMATION thread{};
        std::memcpy(&thread, threadRecords.data() + offset, sizeof(thread));
        // Safe and necessary: the kernel stores thread IDs as HANDLE-sized integers; they fit in 32 bits.
        const auto tid = static_cast<DWORD>(reinterpret_cast<std::uintptr_t>(thread.ClientId.UniqueThread));
        const Windows::UniqueHandle hThread(fns.openThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, tid));
        GROUP_AFFINITY affinity{};
        if (!hThread.valid() || fns.getProcessIdOfThread(hThread.get()) != ownerPid ||
            fns.getThreadGroupAffinity(hThread.get(), &affinity) == FALSE)
        {
            reads.complete = false;
            break; // The affinity is unreadable now; the remaining threads can't change that
        }
        reads.masks.push_back({.group = affinity.Group, .mask = static_cast<std::uint64_t>(affinity.Mask)});
    }
    return reads;
}

/// iphlpapi.dll's TCP EStats exports: the IPv4 pair, and the IPv6 pair (#1100) only when the IPv4
/// pair resolved. All null if the DLL can't be loaded.
[[nodiscard]] WindowsProcessProbeFunctions::TcpEStats loadTcpEStats(Windows::UniqueModule& ownedModule)
{
    using TcpEStats = WindowsProcessProbeFunctions::TcpEStats;
    HMODULE iphlp = GetModuleHandleW(L"iphlpapi.dll");
    if (iphlp == nullptr)
    {
        // Defensive guard: today this runs at most once per probe (detectNetworkCounters() is only
        // called from the constructor), so ownedModule is always null on first entry here. A future
        // retry path re-entering it would otherwise call LoadLibraryExW again and overwrite the
        // module without a matching FreeLibrary, leaking one DLL reference count (same latent class
        // as #781). Only the library load needs guarding: the GetProcAddress lookups and the
        // privilege probe still run on every call, so a privilege change would be seen on a retry.
        if (ownedModule == nullptr)
        {
            // iphlpapi.dll was not already loaded, so we own this reference; ownedModule frees it
            ownedModule.reset(LoadLibraryExW(L"iphlpapi.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32));
            if (ownedModule == nullptr)
            {
                return {};
            }
        }
        iphlp = ownedModule.get();
    }

    TcpEStats estats{
        .getPerTcpConnectionEStats = Windows::getProcAddress<TcpEStats::GetFn>(iphlp, "GetPerTcpConnectionEStats"),
        .setPerTcpConnectionEStats = Windows::getProcAddress<TcpEStats::SetFn>(iphlp, "SetPerTcpConnectionEStats"),
    };
    if (estats.getPerTcpConnectionEStats == nullptr || estats.setPerTcpConnectionEStats == nullptr)
    {
        return {};
    }
    // Exported alongside the IPv4 pair since Vista.
    estats.getPerTcp6ConnectionEStats = Windows::getProcAddress<TcpEStats::Get6Fn>(iphlp, "GetPerTcp6ConnectionEStats");
    estats.setPerTcp6ConnectionEStats = Windows::getProcAddress<TcpEStats::Set6Fn>(iphlp, "SetPerTcp6ConnectionEStats");
    return estats;
}

} // namespace

std::string WindowsProcessDetailReads::owner(const WindowsProcessProbeFunctions::Token& fns, HANDLE hProcess)
{
    return getProcessOwner(fns, hProcess, nullptr, {}).name.user;
}

std::string WindowsProcessDetailReads::owner(const WindowsProcessProbeFunctions::Token& fns,
                                             HANDLE hProcess,
                                             AccountNameCache& names,
                                             std::chrono::steady_clock::time_point now)
{
    return getProcessOwner(fns, hProcess, &names, now).name.user;
}

std::wstring WindowsProcessDetailReads::imagePath(const WindowsProcessProbeFunctions::Process& fns, HANDLE hProcess)
{
    return getProcessImagePath(fns, hProcess);
}

std::string WindowsProcessDetailReads::commandLine(const WindowsProcessProbeFunctions::Process& fns, HANDLE hProcess)
{
    return getProcessCommandLine(fns, hProcess);
}

std::string WindowsProcessDetailReads::publisher(const std::wstring& imagePath)
{
    return getFilePublisher(imagePath);
}

const ProcessImage&
WindowsProcessDetailReads::image(const WindowsProcessProbeFunctions::Process& fns, HANDLE hProcess, ProcessImage& cached)
{
    return readProcessImage(fns, hProcess, cached);
}

std::string_view WindowsProcessDetailReads::processType(const WindowsProcessProbeFunctions::Process& fns,
                                                        HANDLE hQuery,
                                                        DWORD pid,
                                                        std::string_view imagePath)
{
    return classifyProcessType(fns, hQuery, pid, imagePath);
}

void WindowsProcessDetailReads::topLevelWindows(std::vector<Windows::TopLevelWindow>& windows)
{
    windows.clear();
    Windows::WindowVisitor visitor{
        .visit =
            [&windows](HWND window)
        {
            collectTopLevelWindow(window, windows);
            return true; // Every window: the walk stops only if this throws
        },
        .failed = false,
    };
    // EnumWindows' LPARAM
    static_cast<void>(EnumWindows(&Windows::guardedWindowCallback, reinterpret_cast<LPARAM>(&visitor)));
    if (visitor.failed)
    {
        windows.clear(); // Cut short (out of memory): nothing hung and no window IDs this sample, not a partial list
    }
}

void WindowsProcessDetailReads::hungWindowProcesses(std::span<const Windows::TopLevelWindow> windows, std::vector<std::uint32_t>& pids)
{
    pids.clear();
    for (const Windows::TopLevelWindow& window : windows)
    {
        if (window.hungPid != 0)
        {
            pids.push_back(window.hungPid);
        }
    }
    std::ranges::sort(pids);
    const auto duplicates = std::ranges::unique(pids);
    pids.erase(duplicates.begin(), duplicates.end());
}

namespace
{

/// The signature worker's thread in background mode (#3070): lowest CPU, I/O and memory priority, so
/// hashing an image file for its check yields to everything else on the machine.
void enterBackgroundMode()
{
    if (SetThreadPriority(GetCurrentThread(), THREAD_MODE_BACKGROUND_BEGIN) == FALSE)
    {
        spdlog::debug("WindowsProcessProbe: the signature worker stays at normal priority (error {})", GetLastError());
    }
}

} // namespace

namespace
{

/// The signature worker's publisher read (#3703), on the worker's thread (ts-sig-check), never the sampler's or the
/// UI's: the version info of the file @p file is open on, the check's own handle (#4021), read through that handle
/// (Windows::heldFilePublisher(), #4057), never by a name, so a drive letter flipped under the name or a .mui beside
/// the file can't supply it. @p file is the bound image's, or for a protected process (which can't be bound) the file
/// openImage() opened by its path, so that one's publisher is still the file at its path, as before. The probe's
/// reads with no worker or no start time still go by path (getFilePublisher()). Uncached: the worker keeps it with
/// the check, by file stamp.
std::string readHeldImagePublisher(const std::string& /*path*/, void* file)
{
    return Windows::heldFilePublisher(file);
}

/// The system's signature calls, with each process's image bound to the file it was mapped from and the publisher
/// read while the check holds the file (#3703, #4021).
WindowsSignature::SignatureFunctions signatureFunctionsWithPublisher()
{
    WindowsSignature::SignatureFunctions functions = Windows::systemSignatureFunctions();
    functions.readPublisher = &readHeldImagePublisher;
    functions.openProcessImage = &Windows::openProcessImageForCheck;
    functions.processExited = &Windows::processExitedForCheck;         // an exited process is dropped unchecked (#4059)
    functions.releaseImageReads = &Windows::releaseImageReadsForCheck; // the worker's kept image bytes, when it idles (#5241)
    return functions;
}

} // namespace

WindowsProcessProbeFunctions WindowsProcessProbe::systemFunctions()
{
    return {
        .network = {.loadTcpEStats = &loadTcpEStats, .getExtendedTcpTable = &GetExtendedTcpTable},
        .system =
            {
                .ntQuerySystemInformation = Windows::ntQuerySystemInformation(),
                .getMaximumProcessorGroupCount = &GetMaximumProcessorGroupCount,
                .getMaximumProcessorCount = &GetMaximumProcessorCount,
                .getLogicalProcessorInformationEx = &GetLogicalProcessorInformationEx,
                .windowsBuildNumber = &windowsBuildNumber,
                .steadyNow = &steadyNow,
                .nativeMachine = &Windows::nativeMachine,
                .topLevelWindows = &WindowsProcessDetailReads::topLevelWindows,
                .kernelSystemDirectory = &Windows::kernelSystemDirectory,
            },
        .token =
            {
                .openProcessToken = &OpenProcessToken,
                .getTokenInformation = &GetTokenInformation,
                .lookupAccountSidW = &LookupAccountSidW,
                .lookupAccountNameW = &LookupAccountNameW,
            },
        .process =
            {
                .openProcess = &OpenProcess,
                .getProcessTimes = &GetProcessTimes,
                .getPriorityClass = &GetPriorityClass,
                .queryFullProcessImageNameW = &QueryFullProcessImageNameW,
                .ntQueryInformationProcess = getNtQueryInformationProcessFn(),
                .getProcessInformation = &GetProcessInformation,
                .getGuiResources = &GetGuiResources,
                .getProcessAffinityMask = &GetProcessAffinityMask,
                .getProcessGroupAffinity = &GetProcessGroupAffinity,
                .getProcessId = &GetProcessId,
                .openThread = &OpenThread,
                .getProcessIdOfThread = &GetProcessIdOfThread,
                .getThreadGroupAffinity = &GetThreadGroupAffinity,
                .processMachine = &Windows::processMachine,
                .getExitCodeProcess = &GetExitCodeProcess,
                .closeHandle = &::CloseHandle,
            },
        .app =
            {
                .packageIdentity = &Windows::readPackageIdentity,
                .windowAppIds = &Windows::windowAppUserModelIds,
                .appDisplayName = &Windows::appDisplayName,
            },
        .energyMeter = Windows::EnergyMeterFunctions{},
        .services = Windows::ServiceConfigFunctions{},
        .signature = signatureFunctionsWithPublisher(),
        .signatureWorker =
            {
                .pause = std::chrono::milliseconds{Domain::Sampling::SIGNATURE_CHECK_PAUSE_MS},
                .maxCachedFiles = static_cast<std::size_t>(Domain::Sampling::SIGNATURE_CACHE_MAX_FILES),
                .maxPaths = static_cast<std::size_t>(Domain::Sampling::SIGNATURE_CACHE_MAX_FILES),
                .onWorkerStart = &enterBackgroundMode,
            },
        .memoryCompression = Windows::sharedMemoryCompressionSlot(), // For the system probe (#5181)
    };
}

WindowsProcessProbe::WindowsProcessProbe() : WindowsProcessProbe(systemFunctions())
{}

WindowsProcessProbe::WindowsProcessProbe(const WindowsProcessProbeFunctions& functions)
    : m_Fns(functions),
      m_IsElevated(isCurrentProcessElevated(functions.token)),
      m_NativeMachine((functions.system.nativeMachine != nullptr) ? functions.system.nativeMachine() : MachineMath::MACHINE_UNKNOWN),
      m_ProcessorGroups(readProcessorGroupMaximums(functions.system)),
      m_ThreadsMaySpanGroups(threadsMaySpanGroups(functions.system.windowsBuildNumber())),
      m_AccountNames(std::chrono::seconds{Domain::Sampling::ACCOUNT_NAME_CACHE_TTL_SECONDS})
{
    // Stored here rather than in the member-initializer list on purpose: detectNetworkCounters()
    // writes members declared after m_HasNetworkCounters (m_NetworkCountersAccessDenied,
    // m_IphlpModule, the EStats function pointers), whose default initializers would run after it
    // and overwrite those writes if it were called from the initializer list.
    m_HasNetworkCounters.store(detectNetworkCounters());
    if (m_HasNetworkCounters)
    {
        spdlog::info("Per-process network counters available via TCP EStats (to be confirmed by the first sample with connections)");
    }
    else
    {
        spdlog::debug("Per-process network counters not available (EStats unsupported or access denied)");
    }

    // Tune detail cache TTLs based on total physical RAM: the machine's, or the one a test pins (#5180)
    if (m_Fns.system.totalPhysicalMemory != nullptr)
    {
        const DetailCacheTTLs ttls = calculateDetailTTLsFromTotalRAMBytes(m_Fns.system.totalPhysicalMemory());
        m_LightDetailTTL = ttls.light;
        m_HeavyDetailTTL = ttls.heavy;
    }
    else
    {
        calculateDetailTTLsFromTotalRAM(m_LightDetailTTL, m_HeavyDetailTTL);
    }
    spdlog::debug(
        "Detail cache TTLs tuned for total physical RAM: light={}ms, heavy={}ms", m_LightDetailTTL.count(), m_HeavyDetailTTL.count());

    // The image signature worker (#3070); its thread starts with the first image it is asked to check.
    if (functions.services.has_value())
    {
        m_ServiceAccounts.emplace(*functions.services);
    }
    if (functions.signature.has_value())
    {
        m_Signatures = std::make_unique<WindowsSignature::SignatureWorker>(*functions.signature, functions.signatureWorker);
        m_SignatureFunctions = *functions.signature;
    }

    // The app-name worker (#3718); its thread starts with the first name asked for.
    if (functions.app.appDisplayName != nullptr)
    {
        m_AppNameLookup = std::make_unique<Domain::KeyedLookup<std::string>>(
            Domain::KeyedLookup<std::string>::Options{
                .threadName = APP_NAME_THREAD_NAME,
                .maxQueued = APP_NAME_QUEUE_MAX,
                .maxEntries = APP_NAME_CACHE_MAX,
                .beginDrain = &enterAppNameWork,
                .endDrain = &leaveAppNameWork,
            },
            [displayName = functions.app.appDisplayName](const std::string& appUserModelId) { return displayName(appUserModelId); });
    }

    // The EMI energy meters behind per-process power (#2587), enumerated and opened once, on their own
    // one-shot worker: the SetupAPI enumeration can stall on a slow ACPI call, which must hold up
    // neither the thread building this probe nor a sample. Last in the constructor: the worker reads
    // only its own copy of the API table and the two energy members, and the destructor joins it first.
    // A raw jthread, not a Domain::Worker (#3343): it runs exactly once, and a Worker would keep an idle
    // thread for the probe's lifetime.
    if (functions.energyMeter.has_value())
    {
        m_EnergyMeterOpener = std::jthread(
            [this, api = *functions.energyMeter]
            {
                setCurrentThreadName(ENERGY_METER_OPEN_THREAD_NAME);
                Windows::EnergyMeter meter;
                try
                {
                    meter = Windows::EnergyMeter::open(api);
                }
                catch (const std::exception& e)
                {
                    spdlog::warn("WindowsProcessProbe: opening the EMI energy meters failed: {}", e.what());
                }
                const bool hasPackages = meter.hasPackageChannels();
                {
                    const std::scoped_lock lock(m_EnergyMeterMutex);
                    m_EnergyMeter = std::move(meter);
                }
                m_HasPackageEnergy.store(hasPackages, std::memory_order_release);
            });
    }
}

// m_EnergyMeterOpener, the last member, is joined first, so the meter it writes outlives it; then the
// meter closes its devices. m_IphlpModule (a UniqueModule) frees iphlpapi.dll, if this probe loaded
// it, after the members declared after it are destroyed. m_DetailCache closes every process handle its entries
// kept (#5179).
WindowsProcessProbe::~WindowsProcessProbe() = default;

bool WindowsProcessProbe::waitForStartupWorkersIdle(std::chrono::milliseconds timeout)
{
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    const auto remaining = [&deadline]
    {
        return std::max(std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()),
                        std::chrono::milliseconds{0});
    };
    bool idle = true;
    if (m_AppNameLookup != nullptr)
    {
        idle = m_AppNameLookup->waitUntilIdle(remaining());
    }
    if (m_Signatures != nullptr)
    {
        idle = m_Signatures->waitUntilIdle(remaining()) && idle;
    }
    return idle;
}

std::vector<ProcessCounters> WindowsProcessProbe::enumerate()
{
    std::vector<ProcessCounters> results;
    results.reserve(m_LastEnumeratedProcessCount);
    ++m_DetailCacheGeneration;
    if (m_Signatures != nullptr)
    {
        m_Signatures->beginSample(); // A signature waiting its turn keeps it at most a sample past its last ask (#3403)
    }

    auto* queryFn = m_Fns.system.ntQuerySystemInformation;
    if (queryFn == nullptr)
    {
        spdlog::error("NtQuerySystemInformation unavailable; cannot enumerate processes");
        return results;
    }

    // One bulk kernel snapshot provides PIDs, names, CPU times, memory, I/O, and handle/thread
    // counts for every process — replacing per-process OpenProcess + query calls per sample.
    const std::expected<std::span<const std::byte>, LONG> snapshot = Windows::readProcessSnapshot(queryFn, m_SnapshotBuffer);
    if (!snapshot.has_value())
    {
        spdlog::error("NtQuerySystemInformation(SystemProcessInformation) failed: status=0x{:08X}",
                      static_cast<std::uint32_t>(snapshot.error()));
        return results;
    }
    // When the snapshot was taken, and the Memory Compression process's entry in it, for the system probe (#5181)
    const std::chrono::steady_clock::time_point snapshotTakenAt = m_Fns.system.steadyNow();
    std::optional<std::uint64_t> compressionWorkingSet;

    // Per-process network counters are read for every process or for none (#1285); read the flag
    // once so every process in this sample agrees with it.
    const bool perProcessNetworkCounters = m_HasNetworkCounters.load(std::memory_order_relaxed);

    // The sample's one window walk (#3705), which both readers below take from: which processes' windows have
    // stopped answering (#3084), then a binary search per process, which an empty list (the usual case) answers
    // at once; and the window AppUserModelIDs of the unpackaged processes due to be looked at (#3457).
    m_Windows.clear();
    if (m_Fns.system.topLevelWindows != nullptr)
    {
        m_Fns.system.topLevelWindows(m_Windows);
    }
    WindowsProcessDetailReads::hungWindowProcesses(m_Windows, m_HungWindowPids);

    // The app each process belongs to (#3457): its name looked up off this thread (#3718), and the sample's window
    // walk read for the unpackaged processes last sample listed whose windows are due to be looked at for an
    // AppUserModelID. No name is asked for on the first sample (#3714): it is the process sampler's seed, which the
    // Processes table's first rows wait on, and the first name asked of the shell's Apps folder loads it (about
    // 100 ms of CPU), which then waits until the startup is done. Names come from the next sample on.
    const bool firstSample = m_DetailCacheGeneration == 1; // Counted at the top of this call
    m_AskAppNames = !firstSample;
    lookForWindowAppIds(m_Fns.system.steadyNow());
    if (m_ServiceAccounts.has_value())
    {
        m_ServiceAccounts->startSample(m_Fns.system.steadyNow());
    }

    const auto addProcess = [&](const Windows::ProcessSnapshotEntry& entry)
    {
        const Windows::SystemProcessInfo& info = entry.info;
        ProcessCounters counters{};
        const std::uint32_t pid = entry.pid;
        const auto parentPid = static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(info.inheritedFromUniqueProcessId));

        // Fallback to 0 for PID/parent PID/counts if out of range (should never happen in practice)
        counters.pid = Domain::Numeric::narrowOr<std::int32_t>(pid, std::int32_t{0});
        counters.parentPid = Domain::Numeric::narrowOr<std::int32_t>(parentPid, std::int32_t{0});
        counters.threadCount = Domain::Numeric::narrowOr<std::int32_t>(info.numberOfThreads, std::int32_t{0});
        counters.handleCount = Domain::Numeric::narrowOr<std::int32_t>(info.handleCount, std::int32_t{0});

        // Safe and necessary: kernel time values are non-negative 100-ns tick counts stored in
        // LARGE_INTEGER (signed); converting to uint64_t preserves the value.
        counters.userTime = static_cast<std::uint64_t>(info.userTime.QuadPart);
        counters.systemTime = static_cast<std::uint64_t>(info.kernelTime.QuadPart);
        counters.cpuReadAt = snapshotTakenAt;
        counters.startTimeTicks = static_cast<std::uint64_t>(info.createTime.QuadPart);
        counters.startTimeEpoch = Windows::fileTimeToUnixSeconds(counters.startTimeTicks);

        // Memory is the private working set and Virtual the commit size, as Task Manager shows them (#1184);
        // Shared the rest of the working set, its shareable pages (#2583)
        const WindowsProcessMemory memory = windowsProcessMemory({
            .workingSetPrivateSize = info.workingSetPrivateSize.QuadPart,
            .workingSetSize = info.workingSetSize,
            .peakWorkingSetSize = info.peakWorkingSetSize,
            .virtualSize = info.virtualSize,
            .pagefileUsage = info.pagefileUsage,
        });
        counters.rssBytes = memory.rssBytes;
        counters.sharedBytes = memory.sharedBytes;
        counters.peakRssBytes = memory.peakRssBytes;
        counters.virtualBytes = memory.virtualBytes;
        counters.pageFaultCount = Domain::Numeric::narrowOr<std::uint64_t>(info.pageFaultCount, std::uint64_t{0});

        // Safe and necessary: cumulative transfer counts are non-negative; LARGE_INTEGER is signed.
        counters.readBytes = static_cast<std::uint64_t>(info.readTransferCount.QuadPart);
        counters.writeBytes = static_cast<std::uint64_t>(info.writeTransferCount.QuadPart);

        // Handles and I/O above are read for every process; network bytes only with EStats on (#1285).
        markWindowsReadAvailability(counters, perProcessNetworkCounters);

        // State from the process's threads, which follow its entry in the snapshot (#1156): read
        // every sample and for every process, with no handle. Left '?' if the array would run past
        // the entry or the bytes the kernel wrote.
        const std::span<const std::byte> threadRecords = entry.threads.value_or(std::span<const std::byte>{});
        if (entry.threads.has_value())
        {
            ProcessThreadTally threads;
            for (std::size_t at = 0; at < threadRecords.size(); at += sizeof(SYSTEM_THREAD_INFORMATION))
            {
                SYSTEM_THREAD_INFORMATION thread{};
                std::memcpy(&thread, threadRecords.subspan(at).data(), sizeof(thread));
                threads.add(static_cast<std::uint32_t>(thread.ThreadState), static_cast<std::uint32_t>(thread.WaitReason));
            }
            counters.state = deriveProcessState(threads, pid == 0);
            counters.someThreadsSuspended = threads.suspended > 0;
        }
        counters.cpuTimeIsIdle = (pid == 0); // The Idle pseudo-process's time is the CPUs' idle time (#2587)
        counters.notResponding = std::ranges::binary_search(m_HungWindowPids, pid);

        const std::wstring_view imageName = entry.imageName;
        if (!compressionWorkingSet.has_value() && imageName == Windows::MEMORY_COMPRESSION_PROCESS_NAME)
        {
            // The first, as WindowsCommitPaging::findMemoryCompressionProcess() takes, and the same field
            compressionWorkingSet = static_cast<std::uint64_t>(info.workingSetSize);
        }
        if (entry.imageNameRejected)
        {
            spdlog::debug("WindowsProcessProbe: rejecting a malformed imageName for pid {}", pid);
        }
        if (imageName.empty() && pid == 0)
        {
            // The snapshot gives the Idle pseudo-process no image name, and Toolhelp's "[System Process]" read as
            // the system's own load at ~90% CPU (#4753): name it as Task Manager and Process Explorer do.
            counters.name = std::string(SYSTEM_IDLE_PROCESS_NAME);
        }

        // Refresh TTL-cached details (owner, command, publisher, ...) - may fail for protected processes
        // Ignore return value - we still want to include the process even if details fail
        (void) getProcessDetails(pid, counters, imageName, static_cast<std::int32_t>(info.basePriority), threadRecords);
        if (counters.user.empty())
        {
            inferOwner(entry, *snapshot, counters);
        }

        results.push_back(std::move(counters));

        return true;
    };
    Windows::forEachProcess(*snapshot, addProcess);

    // None in the list is an answer too: compression is off (#5181)
    if (m_Fns.memoryCompression != nullptr)
    {
        m_Fns.memoryCompression->publish(
            {.present = compressionWorkingSet.has_value(), .workingSet = compressionWorkingSet.value_or(0), .takenAt = snapshotTakenAt});
    }

    m_LastEnumeratedProcessCount = std::max<std::size_t>(results.size(), std::size_t{64});

    // The processes this snapshot no longer lists: each entry's kept handle (#5179) is closed with it.
    std::erase_if(m_DetailCache,
                  [generation = m_DetailCacheGeneration](const auto& entry) { return entry.second.generation != generation; });

    // Per-process network bytes are not written here: readSocketTraffic() reports each connection's
    // counters and Domain turns them into monotonic per-process totals (#1256).

    spdlog::trace("Enumerated {} processes", results.size());
    return results;
}

bool WindowsProcessProbe::getProcessDetails(uint32_t pid,
                                            ProcessCounters& counters,
                                            std::wstring_view imageName,
                                            std::int32_t basePriority,
                                            std::span<const std::byte> threadRecords)
{
    const auto now = m_Fns.system.steadyNow();

    // When startTimeTicks is 0, the snapshot had no create time (Idle/System pseudo-processes).
    // Treat as always-miss: skip caching to prevent {pid, 0} from collapsing multiple processes onto
    // the same cache entry, which could serve stale details after PID recycling.
    const bool canCache = (counters.startTimeTicks != 0);

    DetailCacheEntry dummyCache{};
    const WindowsProcessProbe::DetailCacheKey detailKey{.pid = pid, .startTimeTicks = counters.startTimeTicks};
    auto [cacheIt, inserted] = canCache ? m_DetailCache.try_emplace(detailKey) : std::make_pair(m_DetailCache.end(), true);
    DetailCacheEntry& cache = canCache ? cacheIt->second : dummyCache;
    if (canCache)
    {
        cache.generation = m_DetailCacheGeneration;
    }

    // Image name: cache the UTF-8 conversion — a process image name never changes.
    if (!inserted && !cache.name.empty())
    {
        counters.name = cache.name;
    }
    else if (!imageName.empty())
    {
        counters.name = WinString::wideToUtf8(imageName);
        if (canCache)
        {
            cache.name = counters.name;
        }
    }

    if (!inserted)
    {
        // Restore the TTL-cached fields. State is not among them: enumerate() derives it from the
        // snapshot every sample (#1156).
        counters.user = cache.user;
        counters.userDomain = cache.userDomain;
        counters.userInferred = cache.userInferred;
        counters.command = cache.command;
        counters.status = cache.status;
        counters.publisher = cache.image.publisher;
        counters.processType = cache.processType;
        counters.architecture = cache.architecture;
        counters.gdiObjectCount = cache.gdiObjectCount;
        counters.ioPriority = cache.ioPriority;
        counters.cpuAffinity = cache.cpuAffinity;
        counters.nice = cache.nice;
        counters.priorityClass = cache.priorityClass;
        updateSignature(cache, counters);            // The worker's answer, once in (#3070)
        updateAppIdentity(cache, counters, nullptr); // The app it belongs to, as read so far (#3457)
    }

    const DetailRefreshPlan plan =
        planDetailRefresh(inserted, now >= cache.nextLightRefresh, now >= cache.nextHeavyRefresh, basePriority != cache.basePriority);
    // Remembered whether or not the class can be read below, so a process that can't be opened isn't
    // retried every sample for the same base priority.
    cache.basePriority = basePriority;

    const auto fallBackToName = [&counters]
    {
        if (counters.command.empty())
        {
            counters.command = "[" + counters.name + "]";
        }
    };

    if (!plan.any())
    {
        // All remaining fields are TTL-cached; no process handle is needed this sample.
        fallBackToName();
        return true;
    }

    // A handle is only needed to refresh TTL-cached details. Non-cacheable entries
    // (startTimeTicks == 0) are kernel pseudo-processes like Idle that OpenProcess can never
    // access, and TTL backoff cannot be remembered for them — skip the attempt entirely.
    // Opened by PID, so confirmed to be this row's process by its creation time (#4183): a PID reused since the
    // snapshot is another process, whose command line, owner, path and package must not land on this row. A
    // mismatch is handled as a refused open.
    //
    // The confirmed handle is kept in the entry (#5179), so the check is made once per process, not on every light
    // refresh, and every later read (light and heavy) reuses it. That is safe because a held handle pins the process
    // object, and with it its PID: Windows can't give the PID to a new process until the last handle to the old one
    // closes (OpenProcess by that PID then still reaches the exited process), so the handle and the entry's
    // {pid, start time} can't drift apart. A process that exits leaves the SystemProcessInformation snapshot whether
    // or not a handle to it is held (checked on Windows 11 build 26300, #5179), so its entry is erased at the end of
    // that enumerate() and the handle closed with it; the exit check below guards a Windows that lists it anyway.
    const ProcessTarget target{.pid = counters.pid, .startTimeTicks = counters.startTimeTicks};
    if (cache.handle != nullptr && processHasExited(m_Fns.process, cache.handle.get()))
    {
        cache.handle.reset();
        cache.exited = true; // A {pid, start time} that exited never runs again: no open is tried for it
    }
    if (cache.exited)
    {
        fallBackToName(); // The details read before it exited stay, until the snapshot drops it
        return true;
    }
    if (cache.handle == nullptr && canCache && m_Fns.process.getProcessTimes != nullptr)
    {
        auto verified = Windows::openProcessVerified(identityFunctions(m_Fns.process), target, PROCESS_QUERY_LIMITED_INFORMATION);
        if (verified.has_value())
        {
            cache.handle = std::move(*verified);
            cache.handleIsFuller = false;
        }
    }
    if (cache.handle == nullptr)
    {
        // Can't access this process (protected, another user's, a service). A process's protection and
        // security descriptor are set when it starts, so asking again next light TTL (every sample at the
        // default interval) only repeats the refusal (#3704): both TTLs wait OPEN_REFUSED_RETRY_SECONDS,
        // after which the open is tried again in case it was refused for a passing reason. The entry is
        // keyed by {pid, start time}, so a reused PID is a new process, tried at once. The bulk snapshot
        // still provides fresh counters regardless.
        if (canCache)
        {
            const auto retry = now + std::chrono::seconds{Domain::Sampling::OPEN_REFUSED_RETRY_SECONDS};
            cache.nextLightRefresh = std::max(cache.nextLightRefresh, retry);
            cache.nextHeavyRefresh = std::max(cache.nextHeavyRefresh, retry);
        }
        // Says why it has no signature (#5169), System Idle Process (never opened) too, unless its path is known.
        cache.openRefused = true;
        updateSignature(cache, counters);
        fallBackToName();
        return false;
    }
    cache.openRefused = false;
    HANDLE hProcess = cache.handle.get(); // Owned by the entry; the GDI read below may swap it for a fuller one

    if (!cache.architectureRead && m_Fns.process.processMachine != nullptr)
    {
        // The architecture a process runs as never changes (#2394): read once, with the first handle that opens.
        cache.architecture = MachineMath::windowsArchitectureLabel(m_Fns.process.processMachine(hProcess), m_NativeMachine);
        cache.architectureRead = true;
        counters.architecture = cache.architecture;
    }

    if (!cache.packageRead)
    {
        // Its package can't change while it runs (#3457): read once, with the first handle that opens.
        updateAppIdentity(cache, counters, hProcess);
    }

    if (plan.priority)
    {
        // Mid-bucket nice values, so each class is labelled as itself (#1204).
        // The class itself too: Realtime and High share a nice bucket (#1280).
        const DWORD priorityClass = m_Fns.process.getPriorityClass(hProcess);
        counters.nice = priorityClassToNice(priorityClass);
        counters.priorityClass = toPriorityClass(priorityClass);
        cache.nice = counters.nice;
        cache.priorityClass = counters.priorityClass;
    }

    std::string_view imagePathUtf8; // Read with the heavy details, for classification
    if (plan.heavy)
    {
        // Expensive data: owner and command line at a lower cadence. The image path and its publisher
        // never change for a process, so they are read once, on the first heavy read that succeeds (#2982).
        // The publisher is file I/O on a new image (tens of milliseconds while it is first scanned): the
        // signature worker reads it with the check, and updateSignature() takes both (#3703).
        const ProcessImage& image = readProcessImage(m_Fns.process, hProcess, cache.image, m_Signatures == nullptr || !canCache);
        cache.pathUnread = !image.read; // Unread is tried again on the next heavy read, which clears this
        imagePathUtf8 = image.path;
        counters.publisher = image.publisher;
        if (canCache)
        {
            updateSignature(cache, counters); // Asks for the image's check once its path is known (#3070)
        }
        // The token is read until it gives the owner's SID, then never again (#5180): a primary token's user can't
        // change. Its name can (a renamed account), so each later heavy refresh names the kept SID through the account
        // name cache, which opens no token and asks the LSA only once its entry is a TTL old. A name that can't be had
        // then keeps the last one. One only worked out (#4786) isn't final: the process's own is still read.
        if (!cache.ownerRead)
        {
            ProcessOwner owner = getProcessOwner(m_Fns.token, hProcess, &m_AccountNames, now);
            if (canCache && !owner.sidKey.empty())
            {
                cache.ownerSidKey = std::move(owner.sidKey);
                cache.ownerRead = true;
            }
            if (!owner.name.user.empty() || !counters.userInferred) // what was worked out stays until the process's own is read
            {
                counters.user = std::move(owner.name.user);
                counters.userDomain = std::move(owner.name.domain);
                counters.userInferred = false;
            }
        }
        else if (std::optional<AccountName> name = accountOfSidKey(cache.ownerSidKey, now))
        {
            counters.user = std::move(name->user);
            counters.userDomain = std::move(name->domain);
            counters.userInferred = false;
        }

        // The command line, as Linux shows it (#1156); the image path where it can't be read. Read when the process is
        // first seen, then every PROCESS_COMMAND_LINE_REFRESH_SECONDS rather than every heavy refresh (#5180); between
        // reads it is the cached one getProcessDetails() restored above. A failed read is tried on the next heavy refresh.
        if (now >= cache.nextCommandLineRead)
        {
            counters.command = getProcessCommandLine(m_Fns.process, hProcess);
            if (!counters.command.empty() && canCache)
            {
                cache.nextCommandLineRead = now + std::chrono::seconds{Domain::Sampling::PROCESS_COMMAND_LINE_REFRESH_SECONDS};
            }
            if (counters.command.empty())
            {
                counters.command = imagePathUtf8;
            }
        }

        // CPU affinity rarely changes — refresh alongside heavy details, and cached with them.
        counters.cpuAffinity = readCpuAffinity(hProcess, threadRecords);
    }
    fallBackToName();

    if (plan.light || plan.heavy)
    {
        // Medium-cost data refreshed more frequently than heavy details.
        // An unreadable status keeps the last one read (empty for a process seen for the first time).
        if (const std::optional<std::string_view> status = getProcessStatus(m_Fns.process, hProcess))
        {
            counters.status = *status;
        }

        // The I/O priority hint (#3563), on the light cadence as the status is, with the handle already open: one
        // ULONG read, no handle of its own. Unlike the status, a failed read is unknown (the dash), not the last
        // value: the column never shows a hint it didn't read this time.
        counters.ioPriority = readIoPriority(m_Fns.process, hProcess);

        // GDI objects change as the process draws, so on the light cadence (#1156), with the handle
        // already open. Where the PROCESS_QUERY_LIMITED_INFORMATION handle can't answer (see
        // getProcessGdiObjectCount), it is swapped for a PROCESS_QUERY_INFORMATION one, confirmed by its start time
        // as the first open was (#4183), and that one is kept in its place for every later read (#5179). A refused
        // swap is remembered: neither the limited handle's read nor the open is tried again until
        // OPEN_REFUSED_RETRY_SECONDS have passed, as a refused first open is; then both are, in that order, so a
        // process whose limited read failed once (before it set up its GUI, say) is read again. The handle that
        // answered is shared with classifyProcessType.
        if (cache.limitedRefusesGdi && !cache.handleIsFuller && now >= cache.nextFullerOpen)
        {
            cache.limitedRefusesGdi = false; // The window has passed: the limited handle is asked again first
        }
        if (cache.handleIsFuller || !cache.limitedRefusesGdi)
        {
            counters.gdiObjectCount = getProcessGdiObjectCount(m_Fns.process, hProcess);
        }
        else
        {
            counters.gdiObjectCount.reset();
        }
        if (!counters.gdiObjectCount.has_value() && !cache.handleIsFuller)
        {
            cache.limitedRefusesGdi = true;
            if (now >= cache.nextFullerOpen)
            {
                auto fuller = Windows::openProcessVerified(identityFunctions(m_Fns.process), target, PROCESS_QUERY_INFORMATION);
                if (fuller.has_value())
                {
                    cache.handle = std::move(*fuller); // Closes the limited one: the fuller handle can do all it did
                    cache.handleIsFuller = true;
                    hProcess = cache.handle.get();
                    counters.gdiObjectCount = getProcessGdiObjectCount(m_Fns.process, hProcess);
                }
                else
                {
                    cache.nextFullerOpen = now + std::chrono::seconds{Domain::Sampling::OPEN_REFUSED_RETRY_SECONDS};
                }
            }
        }

        if (plan.heavy)
        {
            // Classify process type (App / Background Process / Windows Process)
            counters.processType = classifyProcessType(
                m_Fns.process, counters.gdiObjectCount.has_value() ? hProcess : nullptr, static_cast<DWORD>(pid), imagePathUtf8);
        }

        cache.status = counters.status;
        cache.gdiObjectCount = counters.gdiObjectCount;
        cache.ioPriority = counters.ioPriority;
        if (canCache)
        {
            cache.nextLightRefresh = now + m_LightDetailTTL;
        }
    }

    if (plan.heavy)
    {
        cache.user = counters.user;
        cache.userDomain = counters.userDomain;
        cache.userInferred = counters.userInferred;
        cache.command = counters.command;
        cache.processType = counters.processType;
        cache.cpuAffinity = counters.cpuAffinity;
        if (canCache)
        {
            // Staggered (#5180): the first heavy read is made at once, so a new process's details show on the sample
            // that lists it, but the second waits a TTL plus the process's place in it (heavyRefreshPhase()). Each
            // later one is due whole TTLs after the last deadline, not after this sample (nextHeavyRefreshAfter()),
            // so it keeps that place even when a sample comes late and finds every process overdue. Without it the
            // processes first seen in one sample (all of them, at startup) would fall due together every TTL, one slow
            // sample among quick ones.
            if (!cache.heavyPhased)
            {
                cache.nextHeavyRefresh = now + m_HeavyDetailTTL + heavyRefreshPhase(pid, m_HeavyDetailTTL);
                cache.heavyPhased = true;
            }
            else
            {
                cache.nextHeavyRefresh = nextHeavyRefreshAfter(cache.nextHeavyRefresh, now, m_HeavyDetailTTL);
            }
        }
    }

    return true;
}

std::optional<AccountName> WindowsProcessProbe::accountOfSid(const std::vector<std::byte>& sid, std::chrono::steady_clock::time_point now)
{
    if (sid.empty())
    {
        return std::nullopt;
    }
    if (std::optional<AccountName> cached = m_AccountNames.find(sid, now); cached.has_value())
    {
        return cached;
    }
    std::vector<std::byte> bytes = sid; // PSID isn't const; LookupAccountSidW only reads it
    AccountName name = lookUpAccount(m_Fns.token, bytes.data());
    if (name.user.empty())
    {
        return std::nullopt;
    }
    m_AccountNames.store(sid, name, now);
    return name;
}

std::optional<AccountName> WindowsProcessProbe::accountOfSidKey(const std::string& sidKey, std::chrono::steady_clock::time_point now)
{
    if (std::optional<AccountName> cached = m_AccountNames.findKey(sidKey, now); cached.has_value())
    {
        return cached;
    }
    std::vector<std::byte> sid(sidKey.size());
    std::ranges::transform(sidKey, sid.begin(), [](char c) { return static_cast<std::byte>(c); });
    return accountOfSid(sid, now);
}

std::optional<std::vector<std::byte>> WindowsProcessProbe::sidOfAccount(const std::wstring& name, std::chrono::steady_clock::time_point now)
{
    if (m_Fns.token.lookupAccountNameW == nullptr)
    {
        return std::nullopt;
    }
    if (const auto known = m_AccountSids.find(name);
        known != m_AccountSids.end() && (known->second.sid.has_value() || now < known->second.retry))
    {
        return known->second.sid;
    }
    std::optional<std::vector<std::byte>> sid = Windows::sidOfAccountName(m_Fns.token.lookupAccountNameW, name);
    m_AccountSids.insert_or_assign(
        name, AccountSid{.sid = sid, .retry = now + std::chrono::seconds{Domain::Sampling::OPEN_REFUSED_RETRY_SECONDS}});
    return sid;
}

void WindowsProcessProbe::inferOwner(const Windows::ProcessSnapshotEntry& entry,
                                     std::span<const std::byte> snapshot,
                                     ProcessCounters& counters)
{
    const auto cached = m_DetailCache.find({.pid = entry.pid, .startTimeTicks = counters.startTimeTicks});
    if (cached == m_DetailCache.end())
    {
        return; // a pseudo-process, or one just gone
    }
    DetailCacheEntry& cache = cached->second;
    const auto now = m_Fns.system.steadyNow();
    constexpr int EARLY_LOOKS = 3;
    if (cache.ownerLooks >= EARLY_LOOKS && now < cache.nextOwnerLook)
    {
        return;
    }
    cache.ownerLooks = std::min(cache.ownerLooks + 1, EARLY_LOOKS);
    cache.nextOwnerLook = now + std::chrono::seconds{Domain::Sampling::OPEN_REFUSED_RETRY_SECONDS};

    const Windows::NameOfSid nameOf = [this, now](const std::vector<std::byte>& sid)
    {
        return accountOfSid(sid, now);
    };
    std::optional<AccountName> account;
    if (Windows::hasSessionAccount(entry.imageName))
    {
        if (!m_KernelSystemDirectoryRead)
        {
            m_KernelSystemDirectory = m_Fns.system.kernelSystemDirectory != nullptr ? m_Fns.system.kernelSystemDirectory() : std::nullopt;
            m_KernelSystemDirectoryRead = true;
        }
        const auto parent = static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(entry.info.inheritedFromUniqueProcessId));
        std::optional<std::wstring> parentPath;
        Windows::forEachProcess(snapshot,
                                [&](const Windows::ProcessSnapshotEntry& other)
                                {
                                    // Started first, or it is another process with the parent's number.
                                    if (other.pid != parent || other.info.createTime.QuadPart > entry.info.createTime.QuadPart)
                                    {
                                        return true;
                                    }
                                    parentPath = Windows::kernelImagePath(m_Fns.system.ntQuerySystemInformation, parent);
                                    return false;
                                });
        const std::optional<std::wstring> path = Windows::kernelImagePath(m_Fns.system.ntQuerySystemInformation, entry.pid);
        if (path.has_value() && parentPath.has_value() && m_KernelSystemDirectory.has_value())
        {
            const std::optional<std::vector<std::byte>> sid =
                Windows::sessionAccountSid(*path, *parentPath, *m_KernelSystemDirectory, entry.info.sessionId);
            account = sid.has_value() ? nameOf(*sid) : std::nullopt;
        }
    }
    else if (m_ServiceAccounts.has_value())
    {
        const Windows::SidOfName sidOf = [this, now](const std::wstring& name)
        {
            return sidOfAccount(name, now);
        };
        account = m_ServiceAccounts->accountOf(entry.pid, entry.info.createTime.QuadPart, nameOf, sidOf);
    }
    if (!account.has_value())
    {
        return;
    }
    counters.user = cache.user = std::move(account->user);
    counters.userDomain = cache.userDomain = std::move(account->domain);
    counters.userInferred = cache.userInferred = true;
}

void WindowsProcessProbe::updateSignature(DetailCacheEntry& cache, ProcessCounters& counters)
{
    if (m_Signatures == nullptr)
    {
        return;
    }
    if (!cache.signature.has_value() && cache.image.path.empty() && (cache.openRefused || cache.pathUnread))
    {
        // Windows won't name its executable (#5169): the open is refused (most services, which run as other accounts,
        // when TaskSmack isn't elevated), or it opens and the path query fails (system processes with no file). There is no file to check,
        // so it says so, rather than "not checked yet" for good. Only with no path: a process whose path was read and whose open is refused
        // later keeps waiting for its check. One check shared by every such process, made once. Not kept in the cache: a later open that
        // succeeds asks for the real one.
        static const SharedSignatureCheck PATH_REFUSED(
            SignatureCheck{.signature = ImageSignature::Unknown, .note = SIGNATURE_PATH_REFUSED_NOTE, .signer = {}});
        counters.signature = PATH_REFUSED;
        return;
    }
    if (!cache.image.read || cache.image.path.empty())
    {
        return;
    }
    if (!cache.signature.has_value())
    {
        // The process, not only its path (#4021): its check binds to the file its image was mapped from.
        const WindowsSignature::ImageProcess process{.pid = counters.pid, .startTimeTicks = counters.startTimeTicks};
        if (!cache.signatureRequested || cache.signatureKey.empty())
        {
            // Asked for again every sample until it is in (#4059), so the worker's key is made once, here (#4276). In
            // this order, so a throw anywhere (the key, or the request, allocating) leaves the next sample to try the
            // whole of it again: the key is made and kept first, the check asked for next, and the flag set last.
            std::string key = WindowsSignature::SignatureWorker::keyFor(cache.image.path, process);
            cache.signatureKey = std::move(key);
            if (!cache.signatureRequested)
            {
                m_Signatures->request(cache.image.path, process);
                cache.signatureRequested = true;
            }
        }
        // nullopt until the worker has checked it; then the publisher it read with the check comes too (#3703)
        cache.signature = m_Signatures->find(cache.image.path, process, cache.signatureKey, &cache.image.publisher);
        if (cache.signature.has_value())
        {
            cache.signatureKey = std::string{}; // Never asked for again: its memory goes now
        }
        if (cache.signature.has_value() && cache.image.publisher.empty() && m_SignatureFunctions.readPublisher != nullptr &&
            m_Signatures->ended())
        {
            // The worker has ended (it says why in the answer and the log), so its answer read no publisher: read
            // it here, once per process, as before #3703, rather than leave the column blank for good (#3862). Through
            // the same binding the worker's check makes (#4021), so it is the publisher of the file the process runs.
            try
            {
                cache.image.publisher = WindowsSignature::readImagePublisher(m_SignatureFunctions, cache.image.path, process);
            }
            catch (const std::exception& e)
            {
                spdlog::debug("WindowsProcessProbe: the publisher of {} couldn't be read: {}", cache.image.path, e.what());
            }
        }
    }
    if (cache.signature.has_value())
    {
        counters.signature = *cache.signature;
        counters.publisher = cache.image.publisher;
    }
}

void WindowsProcessProbe::updateAppIdentity(DetailCacheEntry& cache, ProcessCounters& counters, HANDLE hProcess)
{
    if (!cache.packageRead && hProcess != nullptr)
    {
        if (m_Fns.app.packageIdentity != nullptr)
        {
            Windows::PackageIdentity package = m_Fns.app.packageIdentity(hProcess);
            cache.packageFamily = std::move(package.family);
            if (!package.appUserModelId.empty())
            {
                cache.setAppUserModelId(std::move(package.appUserModelId)); // The package's, over a window's
            }
        }
        cache.packageRead = true;
    }
    if (!cache.appNameRead && !cache.appUserModelId.empty())
    {
        if (m_AppNameLookup == nullptr)
        {
            cache.appNameRead = true; // Nothing names it
        }
        else if (m_AskAppNames)
        {
            // Looked up on the app-name worker, once per ID however many processes share it; taken on a later
            // sample (#3718). Never on this thread. An empty name is asked for again: the lookup tries the ID twice
            // more, after 30 s and 5 min (the shell's Apps folder can be missing an app at sign-in, #3794), and
            // answers from its table in between and after.
            if (std::optional<std::string> name = m_AppNameLookup->find(cache.appUserModelId))
            {
                cache.appName = std::move(*name);
                cache.appNameRead = !cache.appName.empty();
            }
        }
    }
    counters.packageFamily = cache.packageFamily;
    counters.appUserModelId = cache.appUserModelId;
    counters.appName = cache.appName;
}

void WindowsProcessProbe::lookForWindowAppIds(std::chrono::steady_clock::time_point now)
{
    if (m_Fns.app.windowAppIds == nullptr)
    {
        return;
    }
    // A packaged process's app is its package; a process whose window already gave an ID keeps it.
    const auto looksForOne = [](const DetailCacheEntry& entry)
    {
        return entry.packageFamily.empty() && entry.appUserModelId.empty();
    };
    const auto due = [now, &looksForOne](const DetailCacheEntry& entry)
    {
        return looksForOne(entry) && now >= entry.nextWindowAppIdLook;
    };

    // Each process's windows in this sample's walk that the lookup reads: visible, unowned and answering (#5180). One
    // that shows more of them than it has since its back-off last started over has opened a window, which may set an
    // ID its others didn't: the back-off starts over, and it is looked at now. A popup (owned) never counts, and a
    // window that closes and opens again doesn't go past the high-water mark, so neither makes it look more often.
    m_WindowPids.clear();
    for (const Windows::TopLevelWindow& window : m_Windows)
    {
        if (window.pid != 0 && !window.owned && !window.hung)
        {
            m_WindowPids.push_back(window.pid);
        }
    }
    std::ranges::sort(m_WindowPids);
    m_WindowAppIdPids.clear();
    for (auto& [key, entry] : m_DetailCache)
    {
        if (!looksForOne(entry))
        {
            continue;
        }
        const std::size_t windows = std::ranges::equal_range(m_WindowPids, key.pid).size();
        if (windows > entry.idWindowsHighWater)
        {
            entry.windowAppIdMisses = 0;
            entry.nextWindowAppIdLook = now;
            entry.idWindowsHighWater = windows;
        }
        if (due(entry))
        {
            m_WindowAppIdPids.push_back(key.pid);
        }
    }
    if (m_WindowAppIdPids.empty())
    {
        return;
    }
    std::ranges::sort(m_WindowAppIdPids);
    const auto duplicates = std::ranges::unique(m_WindowAppIdPids);
    m_WindowAppIdPids.erase(duplicates.begin(), duplicates.end());
    m_Fns.app.windowAppIds(m_Windows, m_WindowAppIdPids, m_WindowAppIds);
    for (auto& [key, entry] : m_DetailCache)
    {
        if (!due(entry))
        {
            continue;
        }
        if (const auto found = std::ranges::find(m_WindowAppIds, key.pid, &Windows::WindowAppId::pid); found != m_WindowAppIds.end())
        {
            entry.setAppUserModelId(found->appUserModelId); // Named with its details (updateAppIdentity())
        }
        else
        {
            // No window sets one yet: look again later, backing off (#5180). Most processes never set one.
            constexpr int LONGEST_WAIT_MISSES = 3; // From the third miss on, every wait is the longest
            entry.windowAppIdMisses = std::min(entry.windowAppIdMisses + 1, LONGEST_WAIT_MISSES);
            std::chrono::steady_clock::duration wait = m_HeavyDetailTTL;
            if (entry.windowAppIdMisses == 2)
            {
                wait = std::chrono::seconds{Domain::Sampling::WINDOW_APP_ID_SECOND_RETRY_SECONDS};
            }
            else if (entry.windowAppIdMisses == LONGEST_WAIT_MISSES)
            {
                wait = std::chrono::seconds{Domain::Sampling::WINDOW_APP_ID_LATER_RETRY_SECONDS};
            }
            entry.nextWindowAppIdLook = now + wait;
        }
    }
}

CpuAffinity WindowsProcessProbe::readCpuAffinity(HANDLE hProcess, std::span<const std::byte> threadRecords)
{
    if (m_ProcessorGroups.size() > 1)
    {
        // Active processors can change (hot-add, offlining): re-read with the heavy details, once
        // per heavy TTL for every process due this sample (#1247).
        const auto now = m_Fns.system.steadyNow();
        if (now >= m_NextActiveMasksRead)
        {
            m_ActiveMasksRead = readActiveProcessorMasks(m_Fns.system, m_ProcessorGroups);
            m_NextActiveMasksRead = now + m_HeavyDetailTTL;
        }
    }

    DWORD_PTR processAffinityMask = 0;
    DWORD_PTR systemAffinityMask = 0;
    const bool maskRead = m_Fns.process.getProcessAffinityMask(hProcess, &processAffinityMask, &systemAffinityMask) != 0;
    // Safe: DWORD_PTR is pointer-sized (64-bit on x64); uint64_t can hold all values.
    const std::uint64_t processMask = maskRead ? static_cast<std::uint64_t>(processAffinityMask) : 0;
    switch (affinityTopology(m_ProcessorGroups.size(), m_ActiveMasksRead))
    {
    case AffinityTopology::SingleGroup:
        // One processor group (every machine with 64 or fewer logical processors): bit N is CPU N.
        return maskRead ? CpuAffinity::fromMask(processMask) : CpuAffinity{};
    case AffinityTopology::Unknown:
        return {}; // Topology discovery failed: one group's mask can't be placed
    case AffinityTopology::MultiGroup:
        break;
    }

    // Several groups: the process mask covers one group only, and doesn't say which (#1247).
    std::vector<std::uint16_t> groups(m_ProcessorGroups.size());
    auto groupCount = static_cast<USHORT>(groups.size());
    if (m_Fns.process.getProcessGroupAffinity(hProcess, &groupCount, groups.data()) == FALSE)
    {
        if (GetLastError() != ERROR_INSUFFICIENT_BUFFER)
        {
            return {};
        }
        groups.resize(groupCount); // groupCount is now the size required
        if (m_Fns.process.getProcessGroupAffinity(hProcess, &groupCount, groups.data()) == FALSE)
        {
            return {};
        }
    }
    groups.resize(std::min<std::size_t>(groupCount, groups.size()));

    if (const auto masks = groupMasksFromProcess(groups, processMask, m_ProcessorGroups, m_ThreadsMaySpanGroups); masks.has_value())
    {
        return cpuAffinityFromGroupMasks(*masks, m_ProcessorGroups);
    }
    // Only here does it cost a handle per thread, on the heavy cadence, for a process whose
    // affinity the process-level reads leave open.
    // GetProcessId() returns 0 on failure; no thread this probe can open belongs to PID 0 (Idle), so
    // that leaves every thread unmatched and the affinity unreadable.
    const ThreadGroupAffinityReads threadReads =
        readThreadGroupAffinities(m_Fns.process, threadRecords, m_Fns.process.getProcessId(hProcess));
    return cpuAffinityFromGroupMasks(groupMasksFromThreads(groups, threadReads, m_ProcessorGroups, m_ThreadsMaySpanGroups),
                                     m_ProcessorGroups);
}

ProcessCapabilities WindowsProcessProbe::capabilities() const
{
    // The network flags can flip after construction (#1161: the first real sample may prove
    // EStats unusable), so they are atomics read here, possibly from another thread.
    const bool hasNetworkCounters = m_HasNetworkCounters.load(std::memory_order_relaxed);
    const bool networkAccessDenied = m_NetworkCountersAccessDenied.load(std::memory_order_relaxed);
    // EStats-based network counters require Administrator. A denial is reduced privileges when not
    // elevated, and blocked on this system when elevated (#1358). The token's elevation is queried
    // once at construction (it is constant for the process lifetime).
    const NetworkCounterDenial denial = classifyNetworkCounterDenial(m_IsElevated, hasNetworkCounters, networkAccessDenied);
    const std::shared_ptr<IUdpTrafficCollector> udp = udpCollector();
    const bool udpDelivering = udp != nullptr && udp->isDelivering();

    return ProcessCapabilities{
        .hasIoCounters = true,
        .hasThreadCount = true,
        .hasHandleCount = true, // From the SystemProcessInformation snapshot
        .hasUserSystemTime = true,
        .hasStartTime = true,
        .hasUser = true,        // From OpenProcessToken + LookupAccountSid
        .hasCommand = true,     // NtQueryInformationProcess(ProcessCommandLineInformation), else the image path (#1156)
        .hasNice = true,        // From GetPriorityClass
        .hasPageFaults = true,  // From the SystemProcessInformation snapshot
        .hasPeakRss = true,     // From the SystemProcessInformation snapshot (PeakWorkingSetSize)
        .hasCpuAffinity = true, // From GetProcessAffinityMask, per processor group (#1247)
        // Network counters: TCP EStats (GetPerTcpConnectionEStats), which needs Administrator
        .hasNetworkCounters = hasNetworkCounters,
        // TCP only by default: Windows has no user-mode per-process UDP byte counters (#1258). With
        // the opt-in UDP event trace (#1492) running and delivering, readSocketTraffic() adds UDP.
        .hasUdpNetworkCounters = hasNetworkCounters && udpDelivering,
        // The CPU packages' energy from the EMI energy meters, shared out by CPU time in Domain as
        // Linux's RAPL counter is (#2587); false where no meter has a package channel. (A fabricated
        // figure, 1 J per sample shared out by CPU time, once stood in for it: #1028.)
        .hasPowerUsage = m_HasPackageEnergy.load(std::memory_order_acquire),
        .hasStatus = true,     // Extended basic information (Suspended) and power throttling (Efficiency Mode)
        .hasPublisher = true,  // From GetFileVersionInfo on process image path
        .hasContainer = false, // cgroup containers are Linux's
        .hasServices = false,  // Matched by PID from the service list, by Domain::ProcessModel (#1880)
        .hasAppUnits = false,  // No systemd units: the services matched are SCM services, not apps (#3428)
        // The package family, else the AppUserModelID its window sets: Group: App (#3457)
        .hasAppIds = m_Fns.app.packageIdentity != nullptr || m_Fns.app.windowAppIds != nullptr,
        .hasProcessType = true,  // Classified from path + GetGuiResources
        .hasArchitecture = true, // ProcessMachineTypeInfo, else IsWow64Process2 (#2394)
        // The I/O priority hint, NtQueryInformationProcess(ProcessIoPriority) on the light cadence (#3563)
        .hasIoPriority = m_Fns.process.ntQueryInformationProcess != nullptr,
        // WinVerifyTrust on each image, embedded and through the catalogs, on the signature worker (#3070)
        .hasSignature = m_Signatures != nullptr,
        .hasGdiObjects = true, // From GetGuiResources(GR_GDIOBJECTS)
        // Non-admin + EStats access-denied: network data unavailable due to privilege. Never true
        // together with hasNetworkCounters: a non-elevated process never uses EStats.
        .hasReducedPrivileges = denial.reducedPrivileges,
        // Elevated + EStats access-denied: blocked by policy or a driver; elevating can't help (#1358).
        .networkCountersBlocked = denial.blocked,
        // The shareable working set: WorkingSetSize - WorkingSetPrivateSize, from the same entry (#2583)
        .hasSharedMemory = true,
        // hasPrivateBytes and hasSwapBytes stay false (#1879): Windows' private bytes (PrivatePageCount)
        // are the commit charge, already the Virtual column, and Windows doesn't report how much of one
        // process is in the pagefile.
        .pageFaultCountBits = 32, // SYSTEM_PROCESS_INFORMATION::PageFaultCount is a ULONG (#1184)
    };
}

uint64_t WindowsProcessProbe::totalCpuTime() const
{
    // GetSystemTimes sums per-processor times that aren't updated atomically, so under load a read
    // can come back lower than the one before (#1303: ~0.94 s lower, 10 ms apart). The total is a
    // cumulative counter, so it never goes backwards: a lower read returns the highest seen. Callers
    // (ProcessModel) already treat a total that didn't grow as "no delta this sample".
    const std::uint64_t reading = readTotalCpuTime();
    std::uint64_t highest = m_HighestTotalCpuTime.load(std::memory_order_relaxed);
    while (reading > highest && !m_HighestTotalCpuTime.compare_exchange_weak(highest, reading, std::memory_order_relaxed))
    {
    }
    return std::max(reading, highest);
}

uint64_t WindowsProcessProbe::readTotalCpuTime()
{
    FILETIME ftIdle{};
    FILETIME ftKernel{};
    FILETIME ftUser{};

    if (GetSystemTimes(&ftIdle, &ftKernel, &ftUser) == 0)
    {
        spdlog::error("GetSystemTimes failed: {}", GetLastError());
        return 0;
    }

    // Total = kernel + user (kernel includes idle time)
    return Windows::fileTimeTicks(ftKernel) + Windows::fileTimeTicks(ftUser);
}

std::optional<std::uint64_t> WindowsProcessProbe::readBusyCpuTicks()
{
    FILETIME ftIdle{};
    FILETIME ftKernel{};
    FILETIME ftUser{};
    if (GetSystemTimes(&ftIdle, &ftKernel, &ftUser) == 0)
    {
        return std::nullopt;
    }
    return Windows::busyCpuTicks(Windows::fileTimeTicks(ftIdle), Windows::fileTimeTicks(ftKernel), Windows::fileTimeTicks(ftUser));
}

std::optional<PackageEnergyReading> WindowsProcessProbe::readPackageEnergy() const
{
    if (!m_HasPackageEnergy.load(std::memory_order_acquire))
    {
        return std::nullopt; // No package channel (or the opener hasn't finished): no attribution
    }
    // Raw reads only: ProcessModel shares the energy out between processes per interval (#1093).
    // The EMI counters are 64-bit cumulative picowatt-hours the driver keeps across the hardware
    // counter's wraps, so no wrap point is known (maxRangeUj 0): a counter that steps back (a driver
    // restart) credits that one interval nothing, and the next interval starts from the new value.
    PackageEnergyReading reading{.energyUj = std::nullopt, .maxRangeUj = 0, .busyCpuTicks = readBusyCpuTicks(), .otherPackages = {}};
    const std::scoped_lock lock(m_EnergyMeterMutex);
    if (!m_EnergyMeter.readPackageEnergyUj(m_PackageEnergyUj))
    {
        // Once, not per sample: a meter that went away (a driver update, a sleep) fails every read.
        if (!m_PackageEnergyReadFailed.exchange(true, std::memory_order_relaxed))
        {
            spdlog::warn("EMI energy measurement failed (error {}); per-process power reads 0 W until it succeeds",
                         m_EnergyMeter.lastReadError());
        }
        return reading;
    }
    if (m_PackageEnergyReadFailed.exchange(false, std::memory_order_relaxed))
    {
        spdlog::info("EMI energy measurement succeeded again");
    }
    reading.energyUj = m_PackageEnergyUj.front();
    reading.otherPackages.reserve(m_PackageEnergyUj.size() - 1);
    for (std::size_t i = 1; i < m_PackageEnergyUj.size(); ++i)
    {
        reading.otherPackages.push_back(EnergyCounterReading{.energyUj = m_PackageEnergyUj[i], .maxRangeUj = 0});
    }
    return reading;
}

long WindowsProcessProbe::ticksPerSecond() const
{
    // Windows FILETIME uses 100-nanosecond intervals
    // 10,000,000 ticks per second
    return 10'000'000L;
}

uint64_t WindowsProcessProbe::systemTotalMemory() const
{
    MEMORYSTATUSEX memStatus{};
    memStatus.dwLength = sizeof(memStatus);
    if (GlobalMemoryStatusEx(&memStatus) != 0)
    {
        return memStatus.ullTotalPhys;
    }

    spdlog::error("GlobalMemoryStatusEx failed: {}", GetLastError());
    return 0;
}

void WindowsProcessProbe::calculateDetailTTLsFromTotalRAM(std::chrono::milliseconds& lightTTL, std::chrono::milliseconds& heavyTTL) noexcept
{
    // Query total physical RAM and delegate the tier decision to the pure helper in
    // WindowsProcessProbeMath.h (unit-testable with fabricated byte counts, since this
    // machine's actual RAM only ever exercises one tier here).
    MEMORYSTATUSEX memStatus{};
    memStatus.dwLength = sizeof(memStatus);

    if (GlobalMemoryStatusEx(&memStatus) == 0)
    {
        // Query failed; use defaults
        lightTTL = std::chrono::milliseconds(1000);
        heavyTTL = std::chrono::milliseconds(5000);
        return;
    }

    const auto ttls = calculateDetailTTLsFromTotalRAMBytes(memStatus.ullTotalPhys);
    lightTTL = ttls.light;
    heavyTTL = ttls.heavy;
}

bool WindowsProcessProbe::detectNetworkCounters()
{
    // TCP EStats requires an elevated token (SetPerTcpConnectionEStats is Administrators-only).
    // Non-elevated, the dummy-row probe below can answer ERROR_NOT_FOUND before the access check,
    // which used to report the counters as available and then show 0 B for every process with
    // no lock icon (#1161). Don't use EStats at all then: report it unavailable for privilege.
    if (!m_IsElevated)
    {
        spdlog::debug("Per-process network counters not available (EStats requires an elevated process)");
        m_NetworkCountersAccessDenied = true;
        return false;
    }

    // m_IphlpModule holds iphlpapi.dll if this probe had to load it (see loadTcpEStats()).
    m_EStats = m_Fns.network.loadTcpEStats(m_IphlpModule);
    if (m_EStats.getPerTcpConnectionEStats == nullptr || m_EStats.setPerTcpConnectionEStats == nullptr)
    {
        return false;
    }

    // IPv6 EStats (#1100) is optional: if either is missing the IPv6 walk is skipped and only
    // IPv4 connections are counted.
    if (m_EStats.getPerTcp6ConnectionEStats == nullptr || m_EStats.setPerTcp6ConnectionEStats == nullptr)
    {
        spdlog::debug("Per-process network counters: IPv6 TCP EStats unavailable; counting IPv4 connections only");
    }

    // TCP EStats requires elevated privileges to enable data collection.
    // Test with a dummy row to detect if we have sufficient privileges.
    MIB_TCPROW dummy{};
    TCP_ESTATS_DATA_RW_v0 rw{};
    rw.EnableCollection = TRUE;
    const DWORD status =
        m_EStats.setPerTcpConnectionEStats(&dummy, TcpConnectionEstatsData, reinterpret_cast<PUCHAR>(&rw), 0, sizeof(rw), 0);

    // Access denied or not supported means we can't use EStats.
    // ERROR_NOT_FOUND is expected for the dummy row, but it proves nothing about real rows: the
    // first sample with established connections confirms or revokes this (#1161).
    if (status == ERROR_ACCESS_DENIED)
    {
        spdlog::debug("Per-process network counters not available (EStats requires administrator privileges)");
        m_NetworkCountersAccessDenied = true;
        return false;
    }
    if (status == ERROR_NOT_SUPPORTED)
    {
        spdlog::debug("Per-process network counters not available (EStats not supported on this system)");
        return false;
    }

    return true;
}

namespace
{

static_assert(TCP_STATE_ESTABLISHED == static_cast<std::uint32_t>(MIB_TCP_STATE_ESTAB),
              "TCP_STATE_ESTABLISHED must match MIB_TCP_STATE_ESTAB");

/// Copies one family's TCP table into @p buffer and hands each ESTABLISHED row to @p onRow: only those are actively
/// transferring data; LISTEN, TIME_WAIT, CLOSE_WAIT, etc. have no meaningful byte counters, so they need no EStats calls.
/// The number of rows, every state's, or nullopt when the table can't be read. A family this machine doesn't run
/// (ERROR_NOT_SUPPORTED: IPv6 removed) has no rows, as the Connections tab reads it (#4266).
template<typename RowT, typename OnRow>
[[nodiscard]] std::optional<std::size_t> forEachEstablishedRow(const WindowsProcessProbeFunctions::Network& fns,
                                                               Windows::SocketTable table,
                                                               std::vector<std::byte>& buffer,
                                                               const OnRow& onRow)
{
    const Windows::SocketTableFunctions tables{.getExtendedTcpTable = fns.getExtendedTcpTable};
    const Windows::SocketTableCopy copy = Windows::copySocketTable(tables, table, buffer);
    if (!copy.ok)
    {
        return copy.error == ERROR_NOT_SUPPORTED ? std::optional<std::size_t>(0) : std::nullopt;
    }
    std::size_t total = 0;
    const auto countRow = [&total, &onRow](const RowT& row)
    {
        ++total;
        if (row.dwState == TCP_STATE_ESTABLISHED)
        {
            onRow(row);
        }
    };
    using TableT = std::conditional_t<std::is_same_v<RowT, MIB_TCP6ROW_OWNER_PID>, MIB_TCP6TABLE_OWNER_PID, MIB_TCPTABLE_OWNER_PID>;
    Windows::forEachSocketRow<TableT, RowT>(copy.bytes, countRow);
    return total;
}

// The pure EStats tallies (WindowsProcessProbeMath.h) spell these out to stay <windows.h>-free.
static_assert(ESTATS_NO_ERROR == NO_ERROR);
static_assert(ESTATS_ERROR_ACCESS_DENIED == ERROR_ACCESS_DENIED);
static_assert(ESTATS_ERROR_NOT_FOUND == ERROR_NOT_FOUND);

} // namespace

SocketTrafficReading WindowsProcessProbe::readSocketTraffic() const
{
    if (!m_HasNetworkCounters)
    {
        return {};
    }

    // Every ESTABLISHED IPv4 and IPv6 connection (#1100), read connection by connection: Domain
    // turns successive readings into monotonic per-process totals, so a closing connection no
    // longer takes its bytes out of its process's counter (#1256, Linux: #1099).
    std::vector<EStatsConnectionRead> reads;
    EStatsSampleCounts counts;
    bool ipv4Complete = false;
    bool ipv6Complete = false;
    {
        // Both walks and the prune are one sample of the enable tracker (#1418).
        const std::scoped_lock lock(m_EStatsEnableMutex);
        ipv4Complete = collectTcp4Reads(m_EStatsEnabled, m_TcpTable, reads, counts);
        ipv6Complete = collectTcp6Reads(m_EStatsEnabled, m_TcpTable, reads, counts);
        m_EStatsEnabled.endSample(ipv4Complete && ipv6Complete);
    }
    if (!verifyEStats(counts))
    {
        return {};
    }

    // A table that could not be read leaves its connections out of the walk: no reading this
    // sample (see makeSocketTrafficReading()).
    const bool complete = ipv4Complete && ipv6Complete;
    if (!complete)
    {
        spdlog::debug("TCP EStats: {} table unreadable this sample; no socket reading", ipv4Complete ? "IPv6" : "IPv4");
    }
    const auto sampleTimeNs = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
    SocketTrafficReading reading = makeSocketTrafficReading(reads, complete, sampleTimeNs);
    // The UDP counters (#1492) are cumulative, so they are read only for a reading Domain folds: one
    // skipped with an incomplete TCP walk loses nothing.
    if (reading.sampleTimeNs != 0)
    {
        if (const std::shared_ptr<IUdpTrafficCollector> udp = udpCollector(); udp != nullptr)
        {
            const std::vector<UdpProcessTraffic> udpTraffic = udp->sample();
            UdpTraffic::appendSamples(reading.sockets, udpTraffic);
        }
    }
    return reading;
}

void WindowsProcessProbe::setUdpTrafficCollector(const std::shared_ptr<IUdpTrafficCollector>& collector)
{
    const std::scoped_lock lock(m_UdpCollectorMutex);
    m_UdpCollector = collector;
}

std::shared_ptr<IUdpTrafficCollector> WindowsProcessProbe::udpCollector() const
{
    const std::scoped_lock lock(m_UdpCollectorMutex);
    return m_UdpCollector;
}

bool WindowsProcessProbe::verifyEStats(const EStatsSampleCounts& counts) const
{
    // Log diagnostics periodically (once per ~60 samples). Atomic: this is a const member.
    static std::atomic<std::size_t> sampleCount{0};
    if (sampleCount.fetch_add(1, std::memory_order_relaxed) % 60 == 0)
    {
        spdlog::debug("TCP EStats (IPv4+IPv6): {} total, {} established, {} enabled ({} already enabled), {} read OK, {} have data, "
                      "{} garbage, {} collection off, {} not found, {} other read failures, {} access denied",
                      counts.total,
                      counts.established,
                      counts.enabled,
                      counts.alreadyEnabled,
                      counts.readOk,
                      counts.hasData,
                      counts.garbage,
                      counts.collectionOff,
                      counts.readNotFound,
                      counts.readFailedOther,
                      counts.accessDenied);
    }

    // Safety net (#1161): the constructor's dummy-row probe cannot prove EStats works. Until a
    // sample with established connections has, classify each one; if it proves the counters
    // unusable, stop claiming them instead of reporting 0 B for every process. A sample whose
    // only failures are ERROR_NOT_FOUND (connections closed mid-walk) or garbage counters is
    // inconclusive; only MAX_INCONCLUSIVE_ESTATS_SAMPLES of those in a row disable EStats.
    if (!m_EStatsVerified.load(std::memory_order_relaxed))
    {
        switch (classifyEStatsProbe(counts, m_EStatsInconclusiveSamples.load(std::memory_order_relaxed)))
        {
        case EStatsProbeResult::Available:
            m_EStatsVerified.store(true, std::memory_order_relaxed);
            spdlog::debug(
                "TCP EStats verified on a real sample ({} of {} established connections read)", counts.saneReads, counts.established);
            break;
        case EStatsProbeResult::Unavailable:
            spdlog::warn("Per-process network counters disabled: TCP EStats failed on real connections "
                         "({} established, {} sane reads, {} garbage, {} collection off, {} not found, {} other read failures, "
                         "{} access denied)",
                         counts.established,
                         counts.saneReads,
                         counts.garbage,
                         counts.collectionOff,
                         counts.readNotFound,
                         counts.readFailedOther,
                         counts.accessDenied);
            // Only reached when elevated (non-elevated never uses EStats), so capabilities() keeps
            // hasReducedPrivileges false here and, for an access denial, reports the counters as
            // blocked on this system instead (networkCountersBlocked, #1358).
            if (counts.accessDenied > 0)
            {
                m_NetworkCountersAccessDenied.store(true, std::memory_order_relaxed);
            }
            m_HasNetworkCounters.store(false, std::memory_order_relaxed);
            m_EStatsVerified.store(true, std::memory_order_relaxed);
            return false;
        case EStatsProbeResult::Undetermined:
            // Idle samples (no established connections) carry no evidence and leave the streak
            // alone; an inconclusive one (only NOT_FOUND / garbage / collection off) extends it. Try again next sample.
            if (counts.established > 0)
            {
                m_EStatsInconclusiveSamples.fetch_add(1, std::memory_order_relaxed);
            }
            break;
        }
    }
    return true;
}

bool WindowsProcessProbe::collectTcp4Reads(EStatsEnableTracker& enabled,
                                           std::vector<std::byte>& table,
                                           std::vector<EStatsConnectionRead>& reads,
                                           EStatsSampleCounts& counts) const
{
    if (m_EStats.getPerTcpConnectionEStats == nullptr)
    {
        return true;
    }

    const std::optional<std::size_t> rows =
        forEachEstablishedRow<MIB_TCPROW_OWNER_PID>(m_Fns.network,
                                                    Windows::SocketTable::Tcp4,
                                                    table,
                                                    [&](const MIB_TCPROW_OWNER_PID& ownerRow)
                                                    {
                                                        MIB_TCPROW row = toTcpRow(ownerRow);
                                                        readEStatsRow(row,
                                                                      estatsConnectionKey(toConnectionEndpoints(ownerRow)),
                                                                      ownerRow.dwOwningPid,
                                                                      ownerRow.dwState,
                                                                      m_EStats.setPerTcpConnectionEStats,
                                                                      m_EStats.getPerTcpConnectionEStats,
                                                                      enabled,
                                                                      reads,
                                                                      counts);
                                                    });
    counts.total += rows.value_or(0);
    return rows.has_value();
}

bool WindowsProcessProbe::collectTcp6Reads(EStatsEnableTracker& enabled,
                                           std::vector<std::byte>& table,
                                           std::vector<EStatsConnectionRead>& reads,
                                           EStatsSampleCounts& counts) const
{
    if (m_EStats.getPerTcp6ConnectionEStats == nullptr || m_EStats.setPerTcp6ConnectionEStats == nullptr)
    {
        return true;
    }

    const std::optional<std::size_t> rows =
        forEachEstablishedRow<MIB_TCP6ROW_OWNER_PID>(m_Fns.network,
                                                     Windows::SocketTable::Tcp6,
                                                     table,
                                                     [&](const MIB_TCP6ROW_OWNER_PID& ownerRow)
                                                     {
                                                         MIB_TCP6ROW row = toTcp6Row(ownerRow);
                                                         readEStatsRow(row,
                                                                       estatsConnectionKey(toConnectionEndpoints(ownerRow)),
                                                                       ownerRow.dwOwningPid,
                                                                       ownerRow.dwState,
                                                                       m_EStats.setPerTcp6ConnectionEStats,
                                                                       m_EStats.getPerTcp6ConnectionEStats,
                                                                       enabled,
                                                                       reads,
                                                                       counts);
                                                     });
    counts.total += rows.value_or(0);
    return rows.has_value();
}

// NOLINTEND(misc-include-cleaner)
} // namespace Platform
