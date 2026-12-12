#include "Platform/Factory.h"

#include "OrdinalCase.h"
#include "Platform/IDiskProbe.h"
#include "Platform/IElevatedRestart.h"
#include "Platform/IGPUProbe.h"
#include "Platform/IHandedOverFolder.h"
#include "Platform/IHttpsClient.h"
#include "Platform/IPathProvider.h"
#include "Platform/IPowerProbe.h"
#include "Platform/IPrivilegedBroker.h"
#include "Platform/IProcessActions.h"
#include "Platform/IProcessConnections.h"
#include "Platform/IProcessEnvironment.h"
#include "Platform/IProcessIconSource.h"
#include "Platform/IProcessMemoryMap.h"
#include "Platform/IProcessModules.h"
#include "Platform/IProcessOpenFiles.h"
#include "Platform/IProcessProbe.h"
#include "Platform/IProcessSecurity.h"
#include "Platform/IProcessThreads.h"
#include "Platform/IServiceActions.h"
#include "Platform/IServiceProbe.h"
#include "Platform/IStartAtLogin.h"
#include "Platform/IStartupActions.h"
#include "Platform/IStartupProbe.h"
#include "Platform/ISystemConnections.h"
#include "Platform/ISystemInfoProbe.h"
#include "Platform/ISystemProbe.h"
#include "Platform/ITaskManagerReplacement.h"
#include "Platform/IUdpTrafficCollector.h"
#include "Platform/IUserSessions.h"
#include "Platform/SessionAccount.h"
#include "Platform/TaskManagerReplacement.h"
#include "Platform/TaskManagerReplacementService.h"
#include "Platform/Windows/BrokerHelper.h"
#include "Platform/Windows/ElevatedRestart.h"
#include "Platform/Windows/HelperLauncher.h"
#include "Platform/Windows/PinnedFolder.h"
#include "Platform/Windows/PipeBroker.h"
#include "Platform/Windows/WindowsProcessIdentity.h"
#include "WinString.h"
#include "WindowsDebugPrivilege.h"
#include "WindowsDiskProbe.h"
#include "WindowsElevation.h"
#include "WindowsEtwNetCollector.h"
#include "WindowsGPUProbe.h"
#include "WindowsHandles.h"
#include "WindowsHttpsClient.h"
#include "WindowsPathProvider.h"
#include "WindowsPowerProbe.h"
#include "WindowsProcessActions.h"
#include "WindowsProcessConnections.h"
#include "WindowsProcessEnvironmentReader.h"
#include "WindowsProcessIconSource.h"
#include "WindowsProcessMemoryMap.h"
#include "WindowsProcessModules.h"
#include "WindowsProcessOpenFiles.h"
#include "WindowsProcessProbe.h"
#include "WindowsProcessSecurity.h"
#include "WindowsProcessThreads.h"
#include "WindowsServiceActions.h"
#include "WindowsServiceProbe.h"
#include "WindowsSessionAccount.h"
#include "WindowsStartAtLogin.h"
#include "WindowsStartupActions.h"
#include "WindowsStartupProbe.h"
#include "WindowsSystemConnectionsReader.h"
#include "WindowsSystemInfoProbe.h"
#include "WindowsSystemProbe.h"
#include "WindowsTaskManagerInstall.h"
#include "WindowsTaskManagerReplacement.h"
#include "WindowsUserSessions.h"

// clang-format off
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
// clang-format on

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <future>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Platform
{

namespace
{

/// HelperLauncher::availability(), worked out once, on a worker from the first call on (#4185): it opens TaskSmack's
/// and the helper's files and every folder above them and checks each one's security, which a slow disk, a network
/// share or an antivirus draws out. None of what it answers for is asked again while TaskSmack runs: the broker is
/// made, or not, once.
[[nodiscard]] const std::shared_future<std::expected<void, std::string>>& helperAvailabilityCheck()
{
    // "async | deferred": with no thread to be had, whoever needs the answer works it out.
    static const std::shared_future<std::expected<void, std::string>> check =
        std::async(std::launch::async | std::launch::deferred, [] { return Windows::HelperLauncher::availability(); }).share();
    return check;
}

} // namespace

std::unique_ptr<IProcessProbe> makeProcessProbe()
{
    return std::make_unique<WindowsProcessProbe>();
}

std::shared_ptr<IUdpTrafficCollector> makeUdpTrafficCollector()
{
    return std::make_shared<WindowsEtwNetCollector>();
}

std::unique_ptr<IProcessActions> makeProcessActions()
{
    return std::make_unique<WindowsProcessActions>();
}

void beginPrivilegedBrokerCheck()
{
    static_cast<void>(helperAvailabilityCheck());
}

std::shared_ptr<IPrivilegedBroker> makePrivilegedBroker(void* ownerWindow)
{
    // As on Linux, nothing is offered that can't work (#2550): an elevated TaskSmack needs no helper, a
    // build without TaskSmackHelper.exe has none, and the helper refuses a TaskSmack its user can change
    // (#2572), which a portable or per-user copy is. That is asked now, before any UAC prompt.
    if (const auto& available = helperAvailabilityCheck().get(); !available.has_value())
    {
        spdlog::info("Acting as an administrator isn't offered: {}", available.error());
        return nullptr;
    }
    // A standard user's elevation runs as an administrator, which reads only the user's own processes:
    // no "Read as administrator" is offered there; actions still are (#2550). An administrator's
    // elevation that turns out to run as another account too (Windows 11's Administrator Protection, a
    // credentials prompt answered with another administrator's account) is learned from the helper's
    // first refusal, and then isn't offered either (#2769): until a new helper starts, since a later
    // prompt may be answered with the user's own account, or, under Administrator Protection, where every
    // prompt runs the helper as another account, while TaskSmack runs (#2993).
    const auto lasts = Windows::HelperLauncher::administratorProtection() ? Windows::HelperLauncher::RefusalLasts::ForTheProcess
                                                                          : Windows::HelperLauncher::RefusalLasts::ForItsHelper;
    return std::make_shared<Windows::HelperLauncher::LearnedReadsBroker>(
        std::make_unique<Windows::PipeBroker>(Windows::HelperLauncher::makeLauncher({}, static_cast<HWND>(ownerWindow)),
                                              Windows::HelperLauncher::readsOtherUsers()),
        lasts);
}

std::unique_ptr<IProcessIconSource> makeProcessIconSource()
{
    return std::make_unique<WindowsProcessIconSource>();
}

std::unique_ptr<IProcessEnvironmentReader> makeProcessEnvironmentReader()
{
    // The target's environment block, read out of its PEB with ReadProcessMemory (#2569).
    return std::make_unique<Windows::WindowsProcessEnvironmentReader>();
}

std::unique_ptr<IProcessConnectionsReader> makeProcessConnectionsReader()
{
    // GetExtendedTcpTable/GetExtendedUdpTable owner-PID rows (#1489).
    return std::make_unique<Windows::WindowsProcessConnectionsReader>();
}

std::unique_ptr<IProcessModulesReader> makeProcessModulesReader()
{
    return std::make_unique<Windows::WindowsProcessModulesReader>();
}

std::unique_ptr<ISystemConnectionsReader> makeSystemConnectionsReader()
{
    // The Connections tab (#3066): every owner-PID TCP and UDP table row, with TCP EStats rates when elevated (#3356).
    return std::make_unique<Windows::WindowsSystemConnectionsReader>();
}

std::unique_ptr<IUserSessions> makeUserSessions()
{
    // The signed-in sessions (#3076): the WTS sessions, with Disconnect and Sign out. Reads nothing until sampled.
    return std::make_unique<Windows::WindowsUserSessions>();
}

std::unique_ptr<IProcessThreadsReader> makeProcessThreadsReader()
{
    // The SystemProcessInformation snapshot's threads, with each one's description and suspend count (#3069).
    return std::make_unique<Windows::WindowsProcessThreadsReader>();
}

std::unique_ptr<IProcessMemoryMapReader> makeProcessMemoryMapReader()
{
    // The memory map (#3089): VirtualQueryEx's regions, a mapped file's name from GetMappedFileNameW.
    return std::make_unique<Windows::WindowsProcessMemoryMapReader>();
}

std::unique_ptr<IProcessOpenFilesReader> makeProcessOpenFilesReader()
{
    return std::make_unique<Windows::WindowsProcessOpenFilesReader>();
}

std::unique_ptr<IProcessSecurityReader> makeProcessSecurityReader()
{
    return std::make_unique<Windows::WindowsProcessSecurityReader>();
}

std::unique_ptr<IStartupProbe> makeStartupProbe()
{
    return std::make_unique<WindowsStartupProbe>();
}

std::unique_ptr<IStartupActions> makeStartupActions()
{
    return std::make_unique<WindowsStartupActions>(Windows::isProcessElevated());
}

std::unique_ptr<ISystemInfoProbe> makeSystemInfoProbe()
{
    return std::make_unique<WindowsSystemInfoProbe>();
}

std::unique_ptr<ISystemProbe> makeSystemProbe()
{
    return std::make_unique<WindowsSystemProbe>();
}

std::unique_ptr<IDiskProbe> makeDiskProbe()
{
    return std::make_unique<WindowsDiskProbe>();
}

std::unique_ptr<IPathProvider> makePathProvider()
{
    return std::make_unique<WindowsPathProvider>();
}

std::unique_ptr<IPowerProbe> makePowerProbe()
{
    return std::make_unique<WindowsPowerProbe>();
}

std::unique_ptr<IGPUProbe> makeGPUProbe()
{
    return std::make_unique<WindowsGPUProbe>();
}

std::unique_ptr<IServiceProbe> makeServiceProbe()
{
    return std::make_unique<WindowsServiceProbe>();
}

std::unique_ptr<IServiceActions> makeServiceActions()
{
    return std::make_unique<WindowsServiceActions>(Windows::isProcessElevated());
}

std::shared_ptr<IHttpsClient> makeHttpsClient()
{
    // WinHTTP (#3093): the system's TLS and proxy settings. Opens nothing until a request is made.
    return std::make_shared<WindowsHttpsClient>();
}

std::shared_ptr<IStartAtLogin> makeStartAtLogin()
{
    // The HKCU Run key's TaskSmack value (#3093 part 2): per-user, no elevation. Reads nothing until asked.
    return std::make_shared<WindowsStartAtLogin>();
}

SessionAccount readSessionAccount()
{
    return Windows::readSessionAccount();
}

std::shared_ptr<IElevatedRestart> makeElevatedRestart(void* ownerWindow)
{
    if (Windows::isProcessElevated())
    {
        return nullptr; // already Administrator: nothing to restart into
    }
    // What the prompt will ask for, from the token's elevation type: approval for a split-token administrator,
    // an administrator's name and password for a standard user (or when the type can't be read).
    return std::make_shared<Windows::ElevatedRestart::WindowsElevatedRestart>(
        static_cast<HWND>(ownerWindow), Windows::ElevatedRestart::promptFor(Windows::currentElevationType()));
}

bool elevatedThroughUac()
{
    return Windows::currentElevationType() == TokenElevationTypeFull;
}

HandoffWait waitForHandoff(std::uint32_t pid, std::uint64_t startTicks, const HandoffProgress& onProgress)
{
    return Windows::ElevatedRestart::waitForHandoff(
        static_cast<DWORD>(pid), startTicks, Windows::ElevatedRestart::HANDOFF_WAIT_MS, {}, onProgress);
}

std::expected<std::shared_ptr<IHandedOverFolder>, std::string> checkHandedOverConfigDir(const std::filesystem::path& dir)
{
    auto pinned = Windows::ElevatedRestart::checkConfigDir(dir);
    if (!pinned.has_value())
    {
        return std::unexpected(std::move(pinned.error()));
    }
    // Kept in the form ConfigDirOverride keeps it (no trailing separator), so the two compare equal.
    return std::make_shared<Windows::PinnedFolder>(handedOverFolderPath(dir), std::move(*pinned));
}

OwnElevatedConfigFolder holdOwnElevatedConfigFolder()
{
    Windows::ElevatedRestart::OwnConfigDir own = Windows::ElevatedRestart::holdOwnConfigDir();
    return {.path = std::move(own.path), .held = std::move(own.held)};
}

bool enableDebugPrivilege()
{
    return Windows::enableDebugPrivilegeIfElevated() == Windows::DebugPrivilegeResult::Enabled;
}

std::shared_ptr<ITaskManagerReplacement> makeTaskManagerReplacement(const std::shared_ptr<IPrivilegedBroker>& broker)
{
    TaskManagerReplacementSetup setup;
    setup.pathsEqual = &Windows::equalsOrdinalIgnoreCase; // as Windows compares file paths (#4309)
    if (const auto image = Windows::BrokerHelper::ownImage(); image.has_value())
    {
        setup.selfPath = WinString::wideToUtf8(*image);
        // The Debugger is written from selfPath, UTF-8, here or by the helper (#4310): a lone surrogate in the image's
        // path would come back as U+FFFD, naming a file that doesn't exist, so such a copy doesn't offer to turn it on.
        if (WinString::hasLoneSurrogate(*image))
        {
            setup.selfPathRefusal = "its path holds a character that can't be written as text (an unpaired UTF-16 surrogate)";
        }
    }
    std::vector<std::string> folders = Windows::installFolders();
    const std::vector<std::string_view> folderViews(folders.begin(), folders.end());
    setup.installedCopy = TaskManagerReplacement::isInstalledCopy(setup.selfPath, folderViews);
    // Reading HKLM needs no rights: a fresh key handle each time, on the worker that asks.
    setup.readDebugger = []
    {
        Windows::WindowsIfeoRegistry registry;
        return registry.readDebugger();
    };
    setup.fileExists = [](std::string_view path)
    {
        return Windows::fileExists(path);
    };
    if (Windows::isProcessElevated())
    {
        // Elevated, TaskSmack writes the key itself. It always may turn it off: a Clear removes only a
        // TaskSmack's Debugger. It turns it on only for a copy no one but an administrator can change:
        // Windows starts the Debugger for whoever opens Task Manager, elevated after an administrator's
        // Ctrl+Shift+Esc, and being under Program Files isn't enough (#3280), since a folder there may be
        // one its users can write. So the helper's own check runs (BrokerHelper::checkUnchangeableBy())
        // over the exe and every folder above it, on the worker that reads or changes it, never here on
        // the startup thread: until a read says it passed, Settings has nothing to turn on.
        setup.direct = std::make_shared<Windows::WindowsIfeoRegistry>();
        // Init-captures: the closure owns non-const copies, so moving it can't throw.
        setup.checkDirectSet = [selfPath = setup.selfPath, folders = std::move(folders)] -> std::expected<void, std::string>
        {
            auto allowed = Windows::checkDirectWrite(selfPath, folders);
            if (!allowed.has_value())
            {
                spdlog::info("Replace Task Manager can't be turned on from this elevated copy: {}", allowed.error());
            }
            return allowed;
        };
        setup.directSetRefusal = "Only a TaskSmack installed in Program Files can replace Task Manager: Windows would start this copy, "
                                 "which programs running as you could change, whenever anyone opens Task Manager";
    }
    else if (broker != nullptr)
    {
        setup.broker = broker;
    }
    else
    {
        const auto& available = helperAvailabilityCheck().get();
        setup.unavailableReason = "Replacing Task Manager needs TaskSmack's administrator helper, which this copy can't use" +
                                  (available.has_value() ? std::string() : ": " + available.error());
    }
    return std::make_shared<TaskManagerReplacementService>(std::move(setup));
}

namespace
{

/// What showRunningTaskSmack() looks for, and finds.
struct RunningWindowSearch
{
    DWORD selfPid = 0;
    HWND found = nullptr;
};

/// Whether @p window is a visible top-level window titled "TaskSmack" of another TaskSmack.exe.
[[nodiscard]] bool isOtherTaskSmackWindow(HWND window, DWORD selfPid)
{
    if (IsWindowVisible(window) == FALSE)
    {
        return false;
    }
    // "TaskSmack", or "TaskSmack (Administrator)" for an elevated one (ShellLayer).
    std::wstring title(64, L'\0');
    const int length = GetWindowTextW(window, title.data(), static_cast<int>(title.size()));
    const std::wstring_view text(title.data(), static_cast<std::size_t>(std::max(length, 0)));
    if (text != L"TaskSmack" && !text.starts_with(L"TaskSmack ("))
    {
        return false;
    }
    DWORD pid = 0;
    GetWindowThreadProcessId(window, &pid);
    if (pid == 0 || pid == selfPid)
    {
        return false;
    }
    const Windows::UniqueHandle process(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid));
    if (!process.valid())
    {
        return false;
    }
    const auto image = Windows::processImagePath(process.get());
    return image.has_value() && TaskManagerReplacement::isTaskSmackProgram(WinString::wideToUtf8(*image));
}

} // namespace

bool showRunningTaskSmack()
{
    RunningWindowSearch search{.selfPid = GetCurrentProcessId(), .found = nullptr};
    EnumWindows(
        [](HWND window, LPARAM context) -> BOOL
        {
            auto* const state = reinterpret_cast<RunningWindowSearch*>(context); // NOLINT(performance-no-int-to-ptr) - EnumWindows' context
            if (isOtherTaskSmackWindow(window, state->selfPid))
            {
                state->found = window;
                return FALSE; // found: stop
            }
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&search));
    if (search.found == nullptr)
    {
        return false;
    }
    if (IsIconic(search.found) != FALSE)
    {
        ShowWindow(search.found, SW_RESTORE);
    }
    // This process was just started by the user's own key press, so Windows lets it hand the foreground on.
    SetForegroundWindow(search.found);
    return true;
}

} // namespace Platform
