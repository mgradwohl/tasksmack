#pragma once

// The Commit & paging facts on Windows (#1516): the commit charge, limit and peak and the page size
// (GetPerformanceInfo); each page file's DOS path, size, use and peak
// (NtQuerySystemInformation(SystemPageFileInformationEx), falling back to SystemPageFileInformation);
// and compressed memory, the "Memory Compression" process's working set from the SystemProcessInformation
// snapshot, which needs no handle to the (protected) process and so no administrator rights. Every call
// goes through an injectable table so tests drive the failures and the buffers without the machine.

#include "Platform/ISystemInfoProbe.h"
#include "Platform/Windows/WinString.h"
#include "Platform/Windows/WindowsDevicePaths.h"
#include "Platform/Windows/WindowsMemoryCompressionSlot.h"
#include "Platform/Windows/WindowsNtQuery.h"
#include "Platform/Windows/WindowsProcessSnapshot.h"
#include "Platform/Windows/WindowsProcessSnapshotSize.h"

// clang-format off
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <winternl.h>
#include <psapi.h> // GetPerformanceInfo (K32GetPerformanceInfo, in kernel32)
// clang-format on

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <expected>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Platform::WindowsCommitPaging
{

using Windows::SYSTEM_PROCESS_INFORMATION_CLASS;
/// One session's processes, in SystemProcessInformation's layout (#3483).
inline constexpr ULONG SYSTEM_SESSION_PROCESS_INFORMATION_CLASS = 53;
inline constexpr ULONG SYSTEM_PAGE_FILE_INFORMATION_CLASS = 18;
inline constexpr ULONG SYSTEM_PAGE_FILE_INFORMATION_EX_CLASS = 144;
/// The first buffer for a SystemProcessInformation snapshot: every process with its threads, which grows
/// it when they don't fit. The size every reader of the whole snapshot starts from (#4277).
inline constexpr std::size_t PROCESS_INFORMATION_INITIAL_BYTES = Windows::PROCESS_SNAPSHOT_INITIAL_BYTES;

/// The calls readCommitPaging() makes. Defaults to the real ones; tests substitute fakes.
struct Functions
{
    decltype(&GetPerformanceInfo) getPerformanceInfo = &GetPerformanceInfo;
    Windows::NtQuerySystemInformationFn ntQuerySystemInformation = Windows::ntQuerySystemInformation();
    decltype(&GetLogicalDrives) getLogicalDrives = &GetLogicalDrives;
    decltype(&QueryDosDeviceW) queryDosDevice = &QueryDosDeviceW;
};

// The drive letters' NT devices and the NT-to-DOS path conversion, shared with the memory map (#3089).
using WindowsDevicePaths::DriveDevice;
using WindowsDevicePaths::ntPathToDosPath;

/// One SYSTEM_PAGEFILE_INFORMATION entry, sizes in pages. The _EX form appends MinimumSize and
/// MaximumSize; NextEntryOffset steps over them, so both are walked alike.
struct PageFileEntry
{
    ULONG nextEntryOffset;
    ULONG totalSize;
    ULONG totalInUse;
    ULONG peakUsage;
    UNICODE_STRING pageFileName;
};

/// A page file as the buffer gives it: the NT path and the sizes in pages.
struct RawPageFile
{
    std::wstring ntPath;
    std::uint64_t totalPages = 0;
    std::uint64_t inUsePages = 0;
    std::uint64_t peakPages = 0;
};

/// The page files in a SystemPageFileInformation(Ex) buffer. The walk stops at an entry that would run
/// past the buffer or a link that doesn't move forward; a name whose characters lie outside the buffer
/// is left empty. A malformed buffer must not make this loop or read out of bounds.
[[nodiscard]] inline std::vector<RawPageFile> parsePageFiles(std::span<const std::byte> buffer)
{
    std::vector<RawPageFile> files;
    const auto base = reinterpret_cast<std::uintptr_t>(buffer.data());
    std::size_t offset = 0;
    while (offset + sizeof(PageFileEntry) <= buffer.size())
    {
        PageFileEntry entry{};
        std::memcpy(&entry, buffer.data() + offset, sizeof(entry));
        RawPageFile file{.ntPath = {}, .totalPages = entry.totalSize, .inUsePages = entry.totalInUse, .peakPages = entry.peakUsage};
        const auto name = reinterpret_cast<std::uintptr_t>(entry.pageFileName.Buffer);
        const std::size_t nameBytes = entry.pageFileName.Length;
        if (name >= base && name - base <= buffer.size() && nameBytes <= buffer.size() - (name - base))
        {
            file.ntPath.resize(nameBytes / sizeof(wchar_t));
            std::memcpy(file.ntPath.data(), buffer.data() + (name - base), file.ntPath.size() * sizeof(wchar_t));
        }
        files.push_back(std::move(file));
        if (entry.nextEntryOffset < sizeof(PageFileEntry))
        {
            break; // 0 ends the chain; anything shorter than an entry is malformed
        }
        offset += entry.nextEntryOffset;
    }
    return files;
}

/// The "Memory Compression" process as a SystemProcessInformation-layout buffer lists it (#3483): its id,
/// its working set and the session it runs in.
struct MemoryCompressionProcess
{
    std::uint64_t processId = 0;
    std::uint64_t workingSet = 0;
    ULONG sessionId = 0;
};

/// The process named "Memory Compression" in a SystemProcessInformation-layout buffer (the whole snapshot,
/// or one session's from SystemSessionProcessInformation), and only the one whose id is @p processId when
/// that is given; nullopt when there is none (compression is off, or that process is gone) or the buffer
/// is malformed.
[[nodiscard]] inline std::optional<MemoryCompressionProcess>
findMemoryCompressionProcess(std::span<const std::byte> buffer, std::optional<std::uint64_t> processId = std::nullopt)
{
    std::optional<MemoryCompressionProcess> found;
    Windows::forEachProcess(buffer,
                            [&](const Windows::ProcessSnapshotEntry& entry)
                            {
                                const auto id = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(entry.info.uniqueProcessId));
                                if ((processId.has_value() && id != *processId) ||
                                    entry.imageName != Windows::MEMORY_COMPRESSION_PROCESS_NAME)
                                {
                                    return true;
                                }
                                found = MemoryCompressionProcess{
                                    .processId = id,
                                    .workingSet = static_cast<std::uint64_t>(entry.info.workingSetSize),
                                    .sessionId = entry.info.sessionId,
                                };
                                return false;
                            });
    return found;
}

/// The working set of the process named "Memory Compression" in a SystemProcessInformation buffer;
/// nullopt when there is none (compression is off) or the buffer is malformed.
[[nodiscard]] inline std::optional<std::uint64_t> memoryCompressionWorkingSet(std::span<const std::byte> buffer)
{
    if (const std::optional<MemoryCompressionProcess> process = findMemoryCompressionProcess(buffer); process.has_value())
    {
        return process->workingSet;
    }
    return std::nullopt;
}

/// The bytes a query wrote, for the readers that don't name the failure.
[[nodiscard]] inline std::optional<std::size_t> bytesWritten(const std::expected<std::size_t, LONG>& written)
{
    return written.has_value() ? std::optional<std::size_t>(*written) : std::nullopt;
}

/// NtQuerySystemInformation(@p infoClass) through @p query into @p buffer, which grows on
/// STATUS_INFO_LENGTH_MISMATCH (to at least @p initialBytes) and is never shrunk, so a caller that keeps it
/// between samples doesn't allocate once it has grown (#3363). The bytes written, or nullopt when the call
/// fails or @p query is null; only those leading bytes hold the answer.
[[nodiscard]] inline std::optional<std::size_t> querySystemInformationInto(Windows::NtQuerySystemInformationFn query,
                                                                           ULONG infoClass,
                                                                           std::vector<std::byte>& buffer,
                                                                           std::size_t initialBytes)
{
    if (query == nullptr)
    {
        return std::nullopt;
    }
    return bytesWritten(Windows::queryGrowingInto(buffer,
                                                  initialBytes,
                                                  [query, infoClass](PVOID data, ULONG bytes, PULONG returned)
                                                  { return query(infoClass, data, bytes, returned); }));
}

/// SYSTEM_SESSION_PROCESS_INFORMATION, SystemSessionProcessInformation's request (#3483): the session to
/// list and the buffer the kernel writes its processes into, in SystemProcessInformation's layout.
/// ReturnLength gives the bytes written, or the bytes needed with STATUS_INFO_LENGTH_MISMATCH or
/// STATUS_BUFFER_TOO_SMALL.
struct SessionProcessRequest
{
    ULONG sessionId;
    ULONG bufferBytes;
    PVOID buffer;
};
static_assert(sizeof(SessionProcessRequest) == (2 * sizeof(ULONG)) + sizeof(PVOID), "SYSTEM_SESSION_PROCESS_INFORMATION's layout");

/// NtQuerySystemInformation(SystemSessionProcessInformation) for @p sessionId through @p query into
/// @p buffer, grown as querySystemInformationInto() grows its own (#3483): only that session's processes,
/// so the kernel copies a part of the whole snapshot. The bytes written (0 when the session has no
/// processes), or nullopt when the call fails or @p query is null.
[[nodiscard]] inline std::optional<std::size_t> querySessionProcessesInto(Windows::NtQuerySystemInformationFn query,
                                                                          ULONG sessionId,
                                                                          std::vector<std::byte>& buffer,
                                                                          std::size_t initialBytes)
{
    if (query == nullptr)
    {
        return std::nullopt;
    }
    return bytesWritten(
        Windows::queryGrowingInto(buffer,
                                  initialBytes,
                                  [query, sessionId](PVOID data, ULONG bytes, PULONG returned)
                                  {
                                      SessionProcessRequest request{.sessionId = sessionId, .bufferBytes = bytes, .buffer = data};
                                      return query(SYSTEM_SESSION_PROCESS_INFORMATION_CLASS, &request, sizeof(request), returned);
                                  }));
}

/// NtQuerySystemInformation(@p infoClass) into a buffer that grows on STATUS_INFO_LENGTH_MISMATCH, trimmed
/// to the bytes written; nullopt when the call fails.
[[nodiscard]] inline std::optional<std::vector<std::byte>>
querySystemInformation(const Functions& fns, ULONG infoClass, std::size_t initialBytes)
{
    std::vector<std::byte> buffer;
    const std::optional<std::size_t> written = querySystemInformationInto(fns.ntQuerySystemInformation, infoClass, buffer, initialBytes);
    if (!written.has_value())
    {
        return std::nullopt;
    }
    buffer.resize(*written);
    return buffer;
}

/// Every drive letter's NT device, for ntPathToDosPath().
[[nodiscard]] inline std::vector<DriveDevice> driveDevices(const Functions& fns)
{
    return WindowsDevicePaths::driveDevices(fns.getLogicalDrives, fns.queryDosDevice);
}

/// Fills @p info's Windows facts; a call that fails leaves its facts unknown.
inline void readCommitPaging(CommitPagingInfo& info, const Functions& fns = {})
{
    info.available = true;
    info.family = OsFamily::Windows;

    PERFORMANCE_INFORMATION performance{};
    performance.cb = sizeof(performance);
    if (fns.getPerformanceInfo(&performance, sizeof(performance)) != FALSE)
    {
        const auto page = static_cast<std::uint64_t>(performance.PageSize);
        info.pageSizeBytes = page;
        info.committedBytes = static_cast<std::uint64_t>(performance.CommitTotal) * page;
        info.commitLimitBytes = static_cast<std::uint64_t>(performance.CommitLimit) * page;
        info.commitPeakBytes = static_cast<std::uint64_t>(performance.CommitPeak) * page;
    }
    std::uint64_t pageSize = info.pageSizeBytes;
    if (pageSize == 0)
    {
        SYSTEM_INFO system{};
        GetSystemInfo(&system);
        pageSize = system.dwPageSize;
    }

    constexpr std::size_t PAGE_FILE_BYTES = 4096;
    std::optional<std::vector<std::byte>> pageFiles = querySystemInformation(fns, SYSTEM_PAGE_FILE_INFORMATION_EX_CLASS, PAGE_FILE_BYTES);
    if (!pageFiles.has_value())
    {
        pageFiles = querySystemInformation(fns, SYSTEM_PAGE_FILE_INFORMATION_CLASS, PAGE_FILE_BYTES);
    }
    if (pageFiles.has_value())
    {
        info.pageFilesRead = true;
        std::vector<DriveDevice> drives;
        for (const RawPageFile& raw : parsePageFiles(*pageFiles))
        {
            if (drives.empty() && raw.ntPath.starts_with(L"\\Device\\"))
            {
                drives = driveDevices(fns);
            }
            info.pageFiles.push_back({
                .path = WinString::wideToUtf8(ntPathToDosPath(raw.ntPath, drives)),
                .kind = {},
                .sizeBytes = raw.totalPages * pageSize,
                .usedBytes = raw.inUsePages * pageSize,
                .peakBytes = raw.peakPages * pageSize,
                .priority = 0,
            });
        }
    }

    if (const auto processes = querySystemInformation(fns, SYSTEM_PROCESS_INFORMATION_CLASS, PROCESS_INFORMATION_INITIAL_BYTES);
        processes.has_value())
    {
        info.compressedBytes = memoryCompressionWorkingSet(*processes);
    }
}

} // namespace Platform::WindowsCommitPaging
