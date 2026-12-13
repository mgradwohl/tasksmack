#pragma once

// The kernel's process list, NtQuerySystemInformation(SystemProcessInformation): the one place it is asked for and
// walked (#4377). Its readers are the process sampler (WindowsProcessProbe), Process Details > Threads
// (WindowsProcessThreadsReader), the Memory Compression search (WindowsCommitPaging, WindowsSystemProbe) and the
// Connections tab's process names (WindowsSystemConnectionsReader).
//
//   - queryGrowingInto() makes a query into a buffer that grows while the answer doesn't fit;
//   - readProcessSnapshot() reads the whole list with it;
//   - forEachProcess() hands each process to a callback: its entry copied out, its threads' records and its name.
//
// Every link, length and pointer in the list is checked against the bytes the kernel wrote before it is followed.

#ifdef _WIN32
// clang-format off
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <winternl.h>
// clang-format on

#include "Platform/Windows/WindowsNtQuery.h"
#include "Platform/Windows/WindowsProcessSnapshotSize.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <expected>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

namespace Platform::Windows
{

// NOLINTBEGIN(misc-include-cleaner) - Win32 types come from windows.h and winternl.h

/// SystemProcessInformation, as the ULONG NtQuerySystemInformationFn takes.
inline constexpr ULONG SYSTEM_PROCESS_INFORMATION_CLASS = 5;
/// The buffer is too small (an NTSTATUS is signed, hence the casts; ntstatus.h conflicts with windows.h's subset).
inline constexpr LONG STATUS_INFO_LENGTH_MISMATCH_VALUE = static_cast<LONG>(0xC0000004L);
/// What SystemSessionProcessInformation may answer in STATUS_INFO_LENGTH_MISMATCH's place when the
/// buffer the request names is too small (#3483); grown the same way.
inline constexpr LONG STATUS_BUFFER_TOO_SMALL_VALUE = static_cast<LONG>(0xC0000023L);

/// The whole SYSTEM_PROCESS_INFORMATION: winternl.h declares a variant that hides most fields behind reserved blocks.
struct SystemProcessInfo
{
    ULONG nextEntryOffset;
    ULONG numberOfThreads;
    LARGE_INTEGER workingSetPrivateSize;
    ULONG hardFaultCount;
    ULONG numberOfThreadsHighWatermark;
    ULONGLONG cycleTime;
    LARGE_INTEGER createTime;
    LARGE_INTEGER userTime;
    LARGE_INTEGER kernelTime;
    UNICODE_STRING imageName;
    LONG basePriority;
    HANDLE uniqueProcessId;
    HANDLE inheritedFromUniqueProcessId;
    ULONG handleCount;
    ULONG sessionId;
    ULONG_PTR uniqueProcessKey;
    SIZE_T peakVirtualSize;
    SIZE_T virtualSize;
    ULONG pageFaultCount;
    SIZE_T peakWorkingSetSize;
    SIZE_T workingSetSize;
    SIZE_T quotaPeakPagedPoolUsage;
    SIZE_T quotaPagedPoolUsage;
    SIZE_T quotaPeakNonPagedPoolUsage;
    SIZE_T quotaNonPagedPoolUsage;
    SIZE_T pagefileUsage;
    SIZE_T peakPagefileUsage;
    SIZE_T privatePageCount;
    LARGE_INTEGER readOperationCount;
    LARGE_INTEGER writeOperationCount;
    LARGE_INTEGER otherOperationCount;
    LARGE_INTEGER readTransferCount;
    LARGE_INTEGER writeTransferCount;
    LARGE_INTEGER otherTransferCount;
};

// Compile-time ABI validation against the public SDK declaration: winternl.h names a subset of
// the fields (hiding the rest behind Reserved blocks of identical size), so every named field's
// offset and the total size must match our complete layout exactly. Any SDK layout change or a
// mistake in our declaration fails the build instead of silently producing garbage counters.
static_assert(sizeof(SystemProcessInfo) == sizeof(SYSTEM_PROCESS_INFORMATION));
static_assert(offsetof(SystemProcessInfo, nextEntryOffset) == offsetof(SYSTEM_PROCESS_INFORMATION, NextEntryOffset));
static_assert(offsetof(SystemProcessInfo, numberOfThreads) == offsetof(SYSTEM_PROCESS_INFORMATION, NumberOfThreads));
static_assert(offsetof(SystemProcessInfo, imageName) == offsetof(SYSTEM_PROCESS_INFORMATION, ImageName));
static_assert(offsetof(SystemProcessInfo, basePriority) == offsetof(SYSTEM_PROCESS_INFORMATION, BasePriority));
static_assert(offsetof(SystemProcessInfo, uniqueProcessId) == offsetof(SYSTEM_PROCESS_INFORMATION, UniqueProcessId));
static_assert(offsetof(SystemProcessInfo, handleCount) == offsetof(SYSTEM_PROCESS_INFORMATION, HandleCount));
static_assert(offsetof(SystemProcessInfo, sessionId) == offsetof(SYSTEM_PROCESS_INFORMATION, SessionId));
static_assert(offsetof(SystemProcessInfo, peakVirtualSize) == offsetof(SYSTEM_PROCESS_INFORMATION, PeakVirtualSize));
static_assert(offsetof(SystemProcessInfo, virtualSize) == offsetof(SYSTEM_PROCESS_INFORMATION, VirtualSize));
static_assert(offsetof(SystemProcessInfo, peakWorkingSetSize) == offsetof(SYSTEM_PROCESS_INFORMATION, PeakWorkingSetSize));
static_assert(offsetof(SystemProcessInfo, workingSetSize) == offsetof(SYSTEM_PROCESS_INFORMATION, WorkingSetSize));
static_assert(offsetof(SystemProcessInfo, quotaPagedPoolUsage) == offsetof(SYSTEM_PROCESS_INFORMATION, QuotaPagedPoolUsage));
static_assert(offsetof(SystemProcessInfo, quotaNonPagedPoolUsage) == offsetof(SYSTEM_PROCESS_INFORMATION, QuotaNonPagedPoolUsage));
static_assert(offsetof(SystemProcessInfo, pagefileUsage) == offsetof(SYSTEM_PROCESS_INFORMATION, PagefileUsage));
static_assert(offsetof(SystemProcessInfo, peakPagefileUsage) == offsetof(SYSTEM_PROCESS_INFORMATION, PeakPagefileUsage));
static_assert(offsetof(SystemProcessInfo, privatePageCount) == offsetof(SYSTEM_PROCESS_INFORMATION, PrivatePageCount));
// The SDK's trailing Reserved7[6] covers the six I/O LARGE_INTEGER counters we declare.
static_assert(offsetof(SystemProcessInfo, readOperationCount) == offsetof(SYSTEM_PROCESS_INFORMATION, Reserved7));

/// @p query(data, bytes, &returned) into @p buffer, which grows on STATUS_INFO_LENGTH_MISMATCH or
/// STATUS_BUFFER_TOO_SMALL (to at least @p initialBytes, and never past PROCESS_SNAPSHOT_MAX_BYTES), and is never
/// shrunk while calls succeed. The bytes written, or the NTSTATUS when the call fails: @p buffer is then put back to
/// the size it had (#4277), so failures in a row can't each start bigger.
template<typename Query>
[[nodiscard]] std::expected<std::size_t, LONG>
queryGrowingInto(std::vector<std::byte>& buffer, std::size_t initialBytes, const Query& query)
{
    if (buffer.size() < initialBytes)
    {
        buffer.resize(initialBytes);
    }
    const std::size_t keptBytes = buffer.size();
    constexpr int ATTEMPTS = 6;
    LONG status = STATUS_INFO_LENGTH_MISMATCH_VALUE;
    for (int attempt = 1; attempt <= ATTEMPTS; ++attempt)
    {
        ULONG returned = 0;
        status = query(buffer.data(), static_cast<ULONG>(buffer.size()), &returned);
        if (status >= 0)
        {
            return std::min<std::size_t>(returned, buffer.size());
        }
        if ((status != STATUS_INFO_LENGTH_MISMATCH_VALUE && status != STATUS_BUFFER_TOO_SMALL_VALUE) || attempt == ATTEMPTS)
        {
            break; // Failed, or out of tries: no buffer is grown for a try that won't come
        }
        // The list can grow between calls: take what it asked for plus headroom, at least double.
        const std::optional<std::size_t> next = grownProcessSnapshotBytes(buffer.size(), returned);
        if (!next.has_value())
        {
            break;
        }
        buffer.resize(*next);
    }
    if (buffer.size() != keptBytes)
    {
        std::vector<std::byte>(keptBytes).swap(buffer); // The size it grew to goes, and its memory with it
    }
    return std::unexpected(status);
}

/// Every process and thread, through @p query (not null) into @p buffer, which the caller keeps between reads: the
/// bytes the kernel wrote, or the NTSTATUS when it failed. All of @p buffer when the kernel didn't say how many.
[[nodiscard]] inline std::expected<std::span<const std::byte>, LONG> readProcessSnapshot(NtQuerySystemInformationFn query,
                                                                                         std::vector<std::byte>& buffer)
{
    const std::expected<std::size_t, LONG> written = queryGrowingInto(
        buffer,
        PROCESS_SNAPSHOT_INITIAL_BYTES,
        [query](PVOID data, ULONG bytes, PULONG returned) { return query(SYSTEM_PROCESS_INFORMATION_CLASS, data, bytes, returned); });
    if (!written.has_value())
    {
        return std::unexpected(written.error());
    }
    return std::span<const std::byte>(buffer).first(*written != 0 ? *written : buffer.size());
}

/// One process of the list.
struct ProcessSnapshotEntry
{
    SystemProcessInfo info{};
    /// Its id: the kernel keeps it as a HANDLE-sized integer, and a Windows PID fits in 32 bits.
    std::uint32_t pid = 0;
    /// Its SYSTEM_THREAD_INFORMATION records, in the list's buffer; nullopt when they'd run past its entry.
    std::optional<std::span<const std::byte>> threads;
    /// Its name, in the list's buffer: empty when it has none, or when it lies outside the buffer or isn't whole characters.
    std::wstring_view imageName;
    bool imageNameRejected = false; ///< It named text that isn't whole characters in the buffer
};

/// Calls @p onProcess(const ProcessSnapshotEntry&) for each process in @p snapshot, only the bytes the kernel wrote,
/// until it returns false. A link shorter than an entry ends the list (0 is how the kernel ends it, and any other would
/// read an entry inside another), as does one past the bytes.
template<typename OnProcess> void forEachProcess(std::span<const std::byte> snapshot, const OnProcess& onProcess)
{
    // A name's pointer is an absolute address, so it's compared with the buffer's as an integer until it's known to be inside.
    const auto base = reinterpret_cast<std::uintptr_t>(snapshot.data());
    std::size_t offset = 0;
    while (offset + sizeof(SystemProcessInfo) <= snapshot.size())
    {
        ProcessSnapshotEntry entry;
        std::memcpy(&entry.info, snapshot.subspan(offset).data(), sizeof(entry.info));
        entry.pid = static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(entry.info.uniqueProcessId));

        const std::size_t link = entry.info.nextEntryOffset;
        const std::size_t end = (link != 0) ? std::min(snapshot.size(), offset + link) : snapshot.size();
        const std::size_t threadsBegin = offset + sizeof(SystemProcessInfo);
        const std::size_t threadBytes = std::size_t{entry.info.numberOfThreads} * sizeof(SYSTEM_THREAD_INFORMATION);
        if (threadsBegin + threadBytes <= end)
        {
            entry.threads = snapshot.subspan(threadsBegin, threadBytes);
        }

        const auto name = reinterpret_cast<std::uintptr_t>(entry.info.imageName.Buffer);
        const std::size_t nameBytes = entry.info.imageName.Length;
        if (name != 0 && nameBytes != 0)
        {
            if (name >= base && name - base <= snapshot.size() && nameBytes <= snapshot.size() - (name - base) &&
                name % alignof(wchar_t) == 0 && nameBytes % sizeof(wchar_t) == 0)
            {
                entry.imageName = std::wstring_view(entry.info.imageName.Buffer, nameBytes / sizeof(wchar_t));
            }
            else
            {
                entry.imageNameRejected = true;
            }
        }

        if (!onProcess(entry) || link < sizeof(SystemProcessInfo))
        {
            return;
        }
        offset += link; // Checked against the bytes by the loop
    }
}

// NOLINTEND(misc-include-cleaner)

} // namespace Platform::Windows

#endif // _WIN32
