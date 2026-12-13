#include "WindowsProcessThreads.h"

#include "Platform/IProcessActions.h"
#include "Platform/IProcessThreads.h"
#include "WinString.h"
#include "WindowsConversions.h"
#include "WindowsHandles.h"
#include "WindowsNtQuery.h"
#include "WindowsProcAddress.h"
#include "WindowsProcessSnapshot.h"
#include "WindowsProcessThreadsMath.h"

#include <cstddef>
#include <cstdint>
#include <cwchar>
#include <expected>
#include <format>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Platform::Windows
{

// NOLINTBEGIN(misc-include-cleaner) - Win32 types come from windows.h sub-headers
namespace
{

/// Frees a string GetThreadDescription allocated, through the injected LocalFree.
struct LocalStringFree
{
    ProcessThreadFunctions::LocalFreeFn free = nullptr;

    void operator()(wchar_t* text) const noexcept
    {
        free(text);
    }
};

[[nodiscard]] ThreadsReadResult failure(ThreadsReadStatus status, std::string detail = {})
{
    return {.status = status, .threads = {}, .detail = std::move(detail), .ticksPerSecond = 10'000'000};
}

/// SYSTEM_TIMEOFDAY_INFORMATION's start: the boot time, then the time now, each a FILETIME.
struct TimeOfDay
{
    LARGE_INTEGER bootTime;
    LARGE_INTEGER currentTime;
    LARGE_INTEGER timeZoneBias;
    ULONG timeZoneId;
    ULONG reserved;
    ULONGLONG bootTimeBias;
    ULONGLONG sleepTimeBias;
};

} // namespace

ProcessThreadFunctions realProcessThreadFunctions() noexcept
{
    // GetThreadDescription is kernel32's from Windows 10 1607; looked up so an older Windows still lists threads.
    static const auto getDescription = [] noexcept
    {
        return getProcAddress<ProcessThreadFunctions::GetThreadDescriptionFn>(GetModuleHandleW(L"kernel32.dll"), "GetThreadDescription");
    }();
    static const auto queryThread = [] noexcept
    {
        return ntdllProc<ProcessThreadFunctions::NtQueryInformationThreadFn>("NtQueryInformationThread");
    }();
    return {
        .ntQuerySystemInformation = ntQuerySystemInformation(),
        .openThread = &OpenThread,
        .closeHandle = &CloseHandle,
        .getThreadDescription = getDescription,
        .localFree = &LocalFree,
        .ntQueryInformationThread = queryThread,
        .getProcessIdOfThread = &GetProcessIdOfThread,
        .getThreadTimes = &GetThreadTimes,
    };
}

WindowsProcessThreadsReader::WindowsProcessThreadsReader() : WindowsProcessThreadsReader(realProcessThreadFunctions())
{}

WindowsProcessThreadsReader::WindowsProcessThreadsReader(const ProcessThreadFunctions& api) : m_Api(api)
{}

bool WindowsProcessThreadsReader::hasThreads() const
{
    return m_Api.ntQuerySystemInformation != nullptr;
}

ThreadsReadResult WindowsProcessThreadsReader::readThreads(const ProcessTarget& target)
{
    if (m_Api.ntQuerySystemInformation == nullptr)
    {
        return failure(ThreadsReadStatus::Unsupported);
    }
    if (target.startTimeTicks == 0)
    {
        return failure(ThreadsReadStatus::IdentityUnknown); // the System Idle Process, or a process not yet confirmed
    }
    if (target.pid <= 0)
    {
        return failure(ThreadsReadStatus::ProcessExited);
    }

    const std::expected<std::span<const std::byte>, LONG> snapshot = readProcessSnapshot(m_Api.ntQuerySystemInformation, m_Snapshot);
    if (!snapshot.has_value())
    {
        return failure(ThreadsReadStatus::Failed,
                       std::format("NtQuerySystemInformation failed: NTSTATUS 0x{:08X}", static_cast<std::uint32_t>(snapshot.error())));
    }
    // The CPU times are the snapshot's: stamped now, before the per-thread opens below, whose time varies with
    // the thread count, so it never stretches or shrinks the interval a CPU % divides by (#3337).
    const double acquiredAt = threadsReadClockSeconds();
    const SnapshotProcess process = findProcessThreads(*snapshot, static_cast<std::uint32_t>(target.pid), MAX_THREADS);
    switch (process.status)
    {
    case SnapshotProcess::Status::NotFound:
        return failure(ThreadsReadStatus::ProcessExited);
    case SnapshotProcess::Status::Malformed:
        return failure(ThreadsReadStatus::Failed, "The system's process list was malformed");
    case SnapshotProcess::Status::Found:
        break;
    }
    if (process.createTime != target.startTimeTicks)
    {
        return failure(ThreadsReadStatus::ProcessExited); // the PID now names a different process
    }

    // The boot time, for each thread's start as a time; unknown (the dash) when it can't be read.
    TimeOfDay timeOfDay{};
    ULONG timeBytes = 0;
    const bool haveBoot =
        m_Api.ntQuerySystemInformation(SYSTEM_TIME_OF_DAY_INFORMATION_CLASS, &timeOfDay, sizeof(timeOfDay), &timeBytes) >= 0 &&
        timeBytes >= sizeof(LARGE_INTEGER);
    const BootTimeBase boot = haveBoot ? bootTimeBase(static_cast<std::uint64_t>(timeOfDay.bootTime.QuadPart)) : BootTimeBase{};

    ThreadsReadResult result = failure(ThreadsReadStatus::Ok);
    result.truncated = process.truncated;
    result.bootTimeEpoch = boot.epochSeconds;
    result.windowsPriorities = true;
    result.acquiredAtSeconds = acquiredAt;
    result.threads.reserve(process.threads.size());
    for (const SnapshotThread& thread : process.threads)
    {
        ProcessThread row = toProcessThread(thread, boot);
        readThreadDetails(row, static_cast<DWORD>(target.pid));
        result.threads.push_back(std::move(row));
    }
    return result;
}

void WindowsProcessThreadsReader::readThreadDetails(ProcessThread& thread, DWORD pid) const
{
    if (m_Api.openThread == nullptr || m_Api.closeHandle == nullptr || m_Api.getProcessIdOfThread == nullptr ||
        m_Api.getThreadTimes == nullptr || thread.tid <= 0)
    {
        return;
    }
    const InjectableHandle handle(m_Api.openThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, static_cast<DWORD>(thread.tid)),
                                  InjectedHandleCloser{.close = m_Api.closeHandle});
    if (!handle)
    {
        return; // another user's or a protected process's thread: listed without its name
    }
    // The thread the snapshot listed: one that exited since may have left its TID to a new thread, of this process
    // or another, whose name and suspend count would then be shown on the old one's row.
    FILETIME created{};
    FILETIME exited{};
    FILETIME kernel{};
    FILETIME user{};
    if (m_Api.getProcessIdOfThread(handle.get()) != pid || m_Api.getThreadTimes(handle.get(), &created, &exited, &kernel, &user) == FALSE ||
        fileTimeTicks(created) != thread.createTime)
    {
        return;
    }
    if (m_Api.getThreadDescription != nullptr && m_Api.localFree != nullptr)
    {
        PWSTR raw = nullptr;
        const HRESULT described = m_Api.getThreadDescription(handle.get(), &raw);
        // Owned at once, so the conversion below can throw without leaking the LocalAlloc'd string.
        const std::unique_ptr<wchar_t, LocalStringFree> description(raw, LocalStringFree{.free = m_Api.localFree});
        if (SUCCEEDED(described) && description != nullptr)
        {
            thread.name = WinString::wideToUtf8(std::wstring_view(description.get(), std::wcslen(description.get())));
        }
    }
    if (m_Api.ntQueryInformationThread != nullptr)
    {
        ULONG count = 0;
        if (m_Api.ntQueryInformationThread(handle.get(), THREAD_SUSPEND_COUNT_CLASS, &count, sizeof(count), nullptr) >= 0)
        {
            thread.suspendCount = count;
        }
    }
}

// NOLINTEND(misc-include-cleaner)

} // namespace Platform::Windows
