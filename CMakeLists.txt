# Minimum CMake version rationale:
#   3.25: FetchContent_Declare(SYSTEM) keyword (suppresses warnings from third-party headers)
#   3.25: CMakePresets.json schema version 6 (workflowPresets, include directives)
#   3.24: FETCHCONTENT_TRY_FIND_PACKAGE_MODE variable
#   3.29: Declared as minimum in CMakePresets.json (cmakeMinimumRequired field)
cmake_minimum_required(VERSION 3.29)

# Enable IPO policy explicitly (avoids third-party warnings when targets set IPO properties)
if(POLICY CMP0069)
    cmake_policy(SET CMP0069 NEW)
endif()

# RC-compiler pre-detection lives in its own focused module (see cmake/RCCompiler.cmake for the
# full rationale) but must be included here, before project(), so CMake's platform detection
# doesn't fail when looking for the RC compiler -- the module can't be included alongside
# Options/CompilerOptions/Dependencies.cmake below since those run after project().
include(cmake/RCCompiler.cmake)

# Initialize with both C and CXX (required by dependencies like SDL3, GLAD)
project(TaskSmack VERSION 0.12.0 LANGUAGES C CXX)

# 64-bit targets only (x64, ARM64): nothing builds, tests or ships 32-bit, and the code no longer
# carries 32-bit branches (#2214). Fail here, before any dependency is configured, rather than
# deep inside a build.
if(NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
    message(FATAL_ERROR "TaskSmack builds only 64-bit targets (x64, ARM64); this toolchain targets "
                        "${CMAKE_SIZEOF_VOID_P}-byte pointers. "
                        "See https://github.com/mgradwohl/tasksmack/issues/2214.")
endif()

# Focused modules keep this root file declarative. Order matters:
#   Options          - cache options consumed by every later module
#   CompilerOptions  - toolchain, warnings, hardening, ccache, IPO, linker selection
#                      (global flags must be set before dependencies are configured)
#   Dependencies     - FetchContent orchestration and third-party target wiring
include(cmake/Options.cmake)
include(cmake/CompilerOptions.cmake)
include(cmake/Dependencies.cmake)

# Needed here (not just in cmake/InstallRules.cmake, which includes it again -- harmless,
# GNUInstallDirs guards against double inclusion) so CMAKE_INSTALL_DATADIR is already set
# when version.h.in is configured below. Without this, @CMAKE_INSTALL_DATADIR@ substitutes to
# an empty string and TASKSMACK_INSTALL_DATADIR ships empty, breaking every installed-asset
# search candidate in src/UI/AssetPath.cpp that depends on it.
include(GNUInstallDirs)

# Generate version header from template
string(TOUPPER ${PROJECT_NAME} PROJECT_NAME_UPPER)
string(TOLOWER ${PROJECT_NAME} PROJECT_NAME_LOWER)

# Capture git commit (short). Fallback to "unknown" if git is unavailable.
set(GIT_COMMIT "unknown")
execute_process(
    COMMAND git rev-parse --short=8 HEAD
    WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
    OUTPUT_VARIABLE GIT_COMMIT_OUTPUT
    OUTPUT_STRIP_TRAILING_WHITESPACE
    RESULT_VARIABLE GIT_COMMIT_RESULT
)
if(GIT_COMMIT_RESULT EQUAL 0 AND NOT GIT_COMMIT_OUTPUT STREQUAL "")
    set(GIT_COMMIT ${GIT_COMMIT_OUTPUT})
endif()

set(GIT_FULL_COMMIT "unknown")
set(GIT_SOURCE_STATE "unknown")
execute_process(
    COMMAND git rev-parse HEAD
    WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
    OUTPUT_VARIABLE GIT_FULL_COMMIT_OUTPUT
    OUTPUT_STRIP_TRAILING_WHITESPACE
    RESULT_VARIABLE GIT_FULL_COMMIT_RESULT
)
execute_process(
    COMMAND git status --porcelain --untracked-files=normal
    WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
    OUTPUT_VARIABLE GIT_STATUS_OUTPUT
    OUTPUT_STRIP_TRAILING_WHITESPACE
    RESULT_VARIABLE GIT_STATUS_RESULT
)
if(GIT_FULL_COMMIT_RESULT EQUAL 0 AND NOT GIT_FULL_COMMIT_OUTPUT STREQUAL "")
    set(GIT_FULL_COMMIT ${GIT_FULL_COMMIT_OUTPUT})
endif()
if(GIT_STATUS_RESULT EQUAL 0)
    if(GIT_STATUS_OUTPUT STREQUAL "")
        set(GIT_SOURCE_STATE "clean")
    else()
        set(GIT_SOURCE_STATE "dirty")
        # A release build (SOURCE_DATE_EPOCH set) from a dirty tree records "dirty" in version.h, so its
        # binary differs from a rebuild of a clean checkout of the same tag. Name what made it dirty: an
        # untracked .ccache/ that CI's ccache action left in the checkout did that once.
        if(DEFINED ENV{SOURCE_DATE_EPOCH})
            message(WARNING "SOURCE_DATE_EPOCH is set but the source tree is dirty, so version.h records "
                            "\"dirty\" and this build won't match one from a clean checkout:\n${GIT_STATUS_OUTPUT}")
        endif()
    endif()
endif()

# The version a build shows (#3371). PROJECT_VERSION stays plain X.Y.Z, since the Windows resource,
# manifest and installer fields and CPack need numbers; TASKSMACK_VERSION_FULL adds a SemVer
# pre-release suffix, and is what About, the logs, the update check and its User-Agent use. Main reads
# X.Y.Z between releases (the next minor, bumped right after each branch cut; see
# docs/dev/release-process.md), so a build that isn't exactly a release says "-dev": X.Y.Z-dev orders
# above every X.Y.(Z-1) and below X.Y.Z, so the update check offers X.Y.Z once it ships.
#   AUTO (the default): "" when the tag v${PROJECT_VERSION} points at HEAD, "-dev" otherwise, and when
#                       git isn't available.
#   Any other value wins, the empty string included: release.yml passes -DTASKSMACK_VERSION_SUFFIX=
#   to every build, dry runs too, so a release and its rehearsal read exactly X.Y.Z with or without tags
#   in the checkout. A value must be empty or a SemVer pre-release ("-dev", "-rc.1").
set(TASKSMACK_VERSION_SUFFIX "AUTO" CACHE STRING
    "Suffix of the version TaskSmack shows: AUTO ('' at tag v<PROJECT_VERSION>, '-dev' elsewhere), '', or '-<prerelease>'")
if(TASKSMACK_VERSION_SUFFIX STREQUAL "AUTO")
    set(TASKSMACK_RESOLVED_VERSION_SUFFIX "-dev")
    execute_process(
        COMMAND git tag --points-at HEAD
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
        OUTPUT_VARIABLE GIT_HEAD_TAGS_OUTPUT
        OUTPUT_STRIP_TRAILING_WHITESPACE
        RESULT_VARIABLE GIT_HEAD_TAGS_RESULT
        ERROR_QUIET
    )
    if(GIT_HEAD_TAGS_RESULT EQUAL 0)
        string(REPLACE "\r" "" GIT_HEAD_TAGS_OUTPUT "${GIT_HEAD_TAGS_OUTPUT}")
        string(REPLACE "\n" ";" GIT_HEAD_TAGS "${GIT_HEAD_TAGS_OUTPUT}")
        if("v${PROJECT_VERSION}" IN_LIST GIT_HEAD_TAGS)
            set(TASKSMACK_RESOLVED_VERSION_SUFFIX "")
        endif()
    endif()
else()
    # A SemVer pre-release identifier: a number without a leading zero ("0", "7"), or [0-9A-Za-z-] with at
    # least one non-digit ("dev", "01alpha", "x-1"). Domain::UpdateCheck::parseVersion() reads the same
    # rule, so whatever configures is a version the update check can compare; its test
    # UpdateCheckVersionTest.ReadsTheSuffixesCMakeAccepts runs CMake's cases through it.
    set(_tasksmack_prerelease_id "(0|[1-9][0-9]*|[0-9]*[A-Za-z-][0-9A-Za-z-]*)")
    if(NOT TASKSMACK_VERSION_SUFFIX STREQUAL ""
       AND NOT TASKSMACK_VERSION_SUFFIX MATCHES "^-${_tasksmack_prerelease_id}(\\.${_tasksmack_prerelease_id})*$")
        message(FATAL_ERROR "TASKSMACK_VERSION_SUFFIX is '${TASKSMACK_VERSION_SUFFIX}': use AUTO, the empty string, or a "
                            "SemVer pre-release such as '-dev' or '-rc.1' (no numeric identifier with a leading zero).")
    endif()
    set(TASKSMACK_RESOLVED_VERSION_SUFFIX "${TASKSMACK_VERSION_SUFFIX}")
endif()
set(TASKSMACK_VERSION_FULL "${PROJECT_VERSION}${TASKSMACK_RESOLVED_VERSION_SUFFIX}")
message(STATUS "TaskSmack version: ${TASKSMACK_VERSION_FULL} (TASKSMACK_VERSION_SUFFIX=${TASKSMACK_VERSION_SUFFIX})")

# Build date/time embedded in version.h. string(TIMESTAMP) honors the
# reproducible-builds.org SOURCE_DATE_EPOCH environment variable when it is
# set, producing an identical value for a given commit instead of true
# wall-clock time -- release builds export SOURCE_DATE_EPOCH from the tagged
# commit (see .github/workflows/release.yml) so two builds of the same tag
# embed the same timestamp. Local/dev builds leave it unset and get the
# actual configure-time timestamp, which is fine since dev builds have no
# reproducibility requirement.
string(TIMESTAMP TASKSMACK_BUILD_DATE "%b %d %Y" UTC)
string(TIMESTAMP TASKSMACK_BUILD_TIME "%H:%M:%S" UTC)

configure_file(
    ${CMAKE_CURRENT_SOURCE_DIR}/src/version.h.in
    ${CMAKE_CURRENT_BINARY_DIR}/generated/version.h
    @ONLY
)

# The built-in fallback theme is Arctic Fire's file, embedded at configure time so the two never
# drift (#1196). Re-run configure whenever the theme file changes.
set(TASKSMACK_FALLBACK_THEME_FILE ${CMAKE_CURRENT_SOURCE_DIR}/assets/themes/arctic-fire.toml)
file(READ ${TASKSMACK_FALLBACK_THEME_FILE} TASKSMACK_FALLBACK_THEME_TOML)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${TASKSMACK_FALLBACK_THEME_FILE})
configure_file(
    ${CMAKE_CURRENT_SOURCE_DIR}/src/UI/FallbackTheme.h.in
    ${CMAKE_CURRENT_BINARY_DIR}/generated/FallbackTheme.h
    @ONLY
)

set(TASKSMACK_SOURCES
    src/main.cpp
    src/Core/Application.cpp
    src/Core/FrameLoopState.cpp
    src/Core/ConfigDirOverride.cpp
    src/Core/LocaleSetup.cpp
    src/Core/PathService.cpp
    src/Core/VideoBackend.cpp
    src/Core/Window.cpp
    src/Core/FramebufferCapture.cpp
    src/Core/SaveFileDialog.cpp
    src/Core/X11ConnectionLoss.cpp
    src/Core/X11WindowManager.cpp
    src/UI/AssetPath.cpp
    src/UI/CellText.cpp
    src/UI/ChartLegend.cpp
    src/UI/TabularDigits.cpp
    src/UI/FontLoading.cpp
    src/UI/UILayer.cpp
    src/UI/RenderMetrics.cpp
    src/UI/Theme.cpp
    src/UI/ThemeLoader.cpp
    src/UI/IconLoader.cpp
    src/UI/IconTextureCache.cpp
    src/App/AboutDialog.cpp
    src/App/AlertNotifications.cpp
    src/App/AlertText.cpp
    src/App/AlertsDialog.cpp
    src/App/AboutLayer.cpp
    src/App/DebugLogFile.cpp # tasksmack-debug.log: TEMP's, or %ProgramData%\TaskSmack\Logs when elevated (#4105)
    src/App/DemoLayer.cpp
    src/App/DemoOverride.cpp
    src/App/AccessNoticeDialog.cpp
    src/App/ElevationNoticeLayer.cpp
    src/App/HelpLayer.cpp
    src/App/HelpWindow.cpp
    src/App/InstanceLock.cpp
    src/App/LinuxHeldFolder.cpp # Linux only: root for a user's held config folder (#4167)
    src/App/KeyboardInput.cpp
    src/App/PlatformOpen.cpp
    src/App/RenderMetricsOverride.cpp
    src/App/SettingsDialog.cpp
    src/App/SettingsLayer.cpp
    src/App/UdpCountingStatus.cpp # what Count UDP traffic per process is doing, for Settings (#3366)
    src/App/TaskManagerNoticeLayer.cpp # Replace Task Manager's startup check (#3072)
    src/App/TaskManagerReplacementController.cpp
    src/App/TaskManagerReplacementRows.cpp
    src/App/SelectOverride.cpp
    src/App/ScreenshotLayer.cpp
    src/App/ScreenshotOverride.cpp
    src/App/MainTabBarView.cpp
    src/App/ShellHost.cpp
    src/App/ShellLayer.cpp
    src/App/ShellPanels.cpp
    src/App/PanelPlatforms.cpp
    src/App/NativeWindow.cpp
    src/App/StatusBarView.cpp
    src/App/UpdateChecker.cpp # the opt-in update check's worker and state (#3093)
    src/App/StartAtLoginSetting.cpp # Settings' start at sign-in: the entry's worker and status (#3093 part 2)
    src/App/SessionAccountCheck.cpp # whether an elevated TaskSmack runs as another account than the signed-in user (#3671)
    src/App/SyntheticScenario.cpp
    src/App/TitleBarLayer.cpp
    src/App/TitleBarView.cpp
    src/App/WindowsSystemMenu.cpp # the title-bar icon's native system menu (#3161), its body Windows-only
    src/App/UserConfig.cpp
    src/App/WindowOverride.cpp
    src/App/Panels/ProcessesPanel.cpp
    src/App/Panels/ProcessesPanelUserGroups.cpp # Group: User's sessions and their actions (#3377)
    src/App/Panels/ProcessesPanelGroupRows.cpp # Group By's groups and their header rows (#3815)
    src/App/Panels/ProcessesPanelRowActions.cpp # the row menu and its single-process actions (#3815)
    src/App/Panels/ProcessesPanelBatch.cpp # the selection and tree actions and their dialogs (#3815)
    src/App/Panels/ProcessIconView.cpp
    src/App/Panels/ProcessDetailsPanel.cpp
    src/App/Panels/ProcessDetailsCharts.cpp
    src/App/Panels/ProcessActionConfirm.cpp
    src/App/Panels/ProcessBatchIoPriorityDialog.cpp
    src/App/Panels/ProcessBatchPriorityDialog.cpp
    src/App/Panels/ProcessAffinityDialog.cpp
    src/App/Panels/ProcessSchedPolicyDialog.cpp # Set scheduling policy (#3086)
    src/App/Panels/RunTaskDialog.cpp # Run new task (#3065)
    src/App/Panels/FindHandlesDialog.cpp # Find handles (#3067)
    src/App/Panels/ProcessActionsView.cpp
    src/App/Panels/ProcessDumpView.cpp
    src/App/Panels/ProcessWaitChainDialog.cpp # Analyze wait chain (#3084)
    src/App/Panels/ProcessActionsBlock.cpp
    src/App/Panels/ProcessPriorityView.cpp
    src/App/Panels/ProcessIoPriorityView.cpp
    src/App/Panels/ProcessEnvironmentView.cpp
    src/App/Panels/ProcessConnectionsView.cpp
    src/App/Panels/ProcessModulesView.cpp
    src/App/Panels/ProcessMemoryMapView.cpp # Process Details Memory map (#3089)
    src/App/Panels/ProcessThreadsView.cpp # Process Details Threads (#3069)
    src/App/Panels/ProcessCrashHistoryView.cpp
    src/App/Panels/ProcessOpenFilesView.cpp
    src/App/Panels/ProcessSecurityView.cpp
    src/App/Panels/SystemMetricsPanel.cpp
    src/App/Panels/CpuCoresSection.cpp
    src/App/Panels/NumaNodesView.cpp
    src/App/Panels/CpuDetailsBlock.cpp
    src/App/Panels/MemorySection.cpp
    src/App/Panels/NetworkSection.cpp
    src/App/Panels/StorageSection.cpp
    src/App/Panels/GpuSection.cpp
    src/App/Panels/ServicesPanel.cpp
    src/App/Panels/ServiceActionsView.cpp
    src/App/Panels/ServicesView.cpp
    src/App/Panels/StartupActionsView.cpp
    src/App/Panels/StartupPanel.cpp
    src/App/Panels/StartupView.cpp
    src/App/Panels/ConnectionsPanel.cpp # the Connections tab (#3066)
    src/App/Panels/ConnectionsView.cpp
    src/App/Panels/UserGrouping.cpp # who a process or session belongs to: Group: User (#3377)
    src/App/Panels/UserSessionsFeed.cpp # the signed-in sessions, read once for every view that shows them (#3377)
    src/App/Panels/SessionActionView.cpp # a session's menu and confirm, for Group: User (#3377)
    src/App/Panels/SystemInfoPanel.cpp
    src/App/Panels/SystemInfoSections.cpp
    src/App/Panels/SystemInfoView.cpp
    src/Domain/ProcessModel.cpp
    src/Domain/ProcessRowHistory.cpp
    src/Domain/BackgroundSampler.cpp
    src/Domain/SamplerTimingBoard.cpp # per-sampler pass timing for the Render Metrics overlay (#3153)
    src/Domain/SystemModel.cpp
    src/Domain/StorageModel.cpp
    src/Domain/GPUModel.cpp
    src/Domain/AlertMonitor.cpp
    src/Domain/AlertTaps.cpp
    src/Domain/StartupModel.cpp
    src/Domain/ConnectionsModel.cpp # the Connections tab (#3066)
    src/Domain/UsersModel.cpp # the signed-in sessions (#3076)
    src/Domain/HandleSearch.cpp # Find handles (#3067)
    src/Domain/ServiceModel.cpp
    src/Domain/SensorHomes.cpp
    src/Domain/SensorModel.cpp
    src/Domain/SensorTracker.cpp
    src/Domain/SystemInfoModel.cpp
    src/Domain/CrashHistory.cpp
    src/Domain/UpdateCheck.cpp # the opt-in update check's decisions (#3093)
    src/Domain/VirusTotal.cpp # Look up on VirusTotal's request and reply (#3094)
    src/Domain/ProcessIconCache.cpp
    src/Platform/CurrentProcess.cpp
    src/Platform/ThreadName.cpp
    src/Platform/ThreadApartment.cpp         # a sampler thread's COM apartment (#2731)
    src/Platform/BrokerProtocol.cpp          # the privileged-broker protocol's encoders and decoders (#2306, #3786)
    src/Platform/TaskManagerReplacementService.cpp # Replace Task Manager's read and change (#3072)
    src/Platform/PublicIpLookup.cpp          # what either OS's public IP lookup does with a reply (#3117)
    src/Platform/Sha256.cpp                  # SHA-256 of an executable, for Look up on VirusTotal (#3094)
    src/Platform/PeImageMatch.cpp            # a running image compared with its file: Herpaderping (#4022)
    # stb_image's implementation, for UI/IconLoader.cpp and the Linux process icons (#1800)
    src/Platform/StbImage.cpp
    # Icons held as image files: desktop entries' PNGs, packaged apps' logos (#1800)
    src/Platform/IconImageFile.cpp
    # Synthetic probes (#1413): constructed only when TASKSMACK_SYNTHETIC is set
    src/Platform/Synthetic/SyntheticProbes.cpp
    src/Platform/Synthetic/SyntheticWorkload.cpp
)

# Platform-specific sources
set(PLATFORM_SOURCES_LINUX
    src/Platform/Linux/LinuxProcessProbe.cpp
    src/Platform/Linux/LinuxProcessProbePower.cpp # its package power (RAPL), split out (#3772)
    src/Platform/Linux/LinuxProcessProbeSockets.cpp # its socket traffic, split out (#3772)
    src/Platform/Linux/LinuxProcessControl.cpp
    src/Platform/Linux/LinuxProcessControlEfficiency.cpp # its Efficiency mode, split out (#3772)
    src/Platform/Linux/LinuxProcessActions.cpp
    src/Platform/Linux/LinuxProcessIconSource.cpp
    src/Platform/Linux/DetachedSpawn.cpp
    src/Platform/Linux/RootCapabilities.cpp # an Administrator session keeps only the capabilities it uses (#3621)
    src/Platform/Linux/SdlEnvironment.cpp # a session run as root for a user takes no SDL variable (#4111)
    src/Platform/Linux/RootEnvironment.cpp # a root session with a user's environment keeps an allow-list (#4158, #4159, #4179)
    src/Platform/Linux/LinuxProcessEnvironmentReader.cpp
    src/Platform/Linux/LinuxProcessConnectionsReader.cpp
    src/Platform/Linux/LinuxSystemConnectionsReader.cpp # the Connections tab (#3066)
    src/Platform/Linux/LinuxProcessModulesReader.cpp
    src/Platform/Linux/LinuxProcessThreadsReader.cpp # Process Details Threads (#3069)
    src/Platform/Linux/LinuxProcessMemoryMapReader.cpp # a process's memory map from smaps (#3089)
    src/Platform/Linux/LinuxStartup.cpp # the Startup tab: XDG autostart entries (#2541)
    src/Platform/Linux/ReplaceFile.cpp # a file replaced whole: O_EXCL staging, fsync, rename (#3771)
    src/Platform/Linux/CommandOutput.cpp # a short command's output, for crontab -l (#3425)
    src/Platform/Linux/PosixSpawn.cpp # posix_spawn's owners, for every runner that waits for its child (#4402)
    src/Platform/Linux/LinuxHttpsClient.cpp # the update check's HTTPS client: libcurl (#3238)
    src/Platform/Linux/LinuxStartAtLogin.cpp # start at sign-in: an XDG autostart entry (#3254)
    src/Platform/Linux/LinuxProcessOpenFilesReader.cpp
    src/Platform/Linux/LinuxProcessSecurityReader.cpp
    src/Platform/Linux/LinuxSystemProbe.cpp
    src/Platform/Linux/SystemdUnits.cpp
    src/Platform/Linux/LinuxDesktopNotifier.cpp # desktop notifications (#3078)
    src/Platform/Linux/SystemdUnitActions.cpp # start, stop and start types (#2006)
    src/Platform/Linux/LogindSessions.cpp # the signed-in sessions (#3076)
    src/Platform/Linux/UDisks2Smart.cpp
    src/Platform/Linux/NetworkManager.cpp
    src/Platform/Linux/Nl80211.cpp # a Wi-Fi link's standard and receive rate (#2591)
    src/Platform/Linux/NetworkdResolved.cpp
    src/Platform/Linux/LinuxServiceActions.cpp
    src/Platform/Linux/LinuxServiceProbe.cpp
    src/Platform/Linux/SystemdJournal.cpp
    src/Platform/Linux/LinuxSystemInfoProbe.cpp
    src/Platform/Linux/LinuxPublicIp.cpp
    src/Platform/Linux/LinuxDiskProbe.cpp
    src/Platform/Linux/LinuxPathProvider.cpp
    src/Platform/Linux/RootDumpFolder.cpp # a root session's own default dump folder (#4181)
    src/Platform/Linux/LinuxPowerProbe.cpp
    src/Platform/Linux/LinuxGPUProbe.cpp
    src/Platform/Linux/AccelNpuProbe.cpp
    src/Platform/Linux/NVMLGPUProbe.cpp
    src/Platform/Linux/DRMGPUProbe.cpp
    src/Platform/Linux/ROCmGPUProbe.cpp
    src/Platform/Linux/NetlinkSocketStats.cpp
    src/Platform/Linux/UdpByteCounter.cpp # the eBPF UDP counter root loads in-process (#3366, #3580)
    src/Platform/Linux/LinuxUdpTrafficCollector.cpp # counts UDP in this process when TaskSmack runs as root (#3580)
    src/Platform/Linux/Factory.cpp
)

set(PLATFORM_SOURCES_WINDOWS
    src/Platform/Windows/WindowsProcessProbe.cpp
    src/Platform/Windows/WindowsAppIdentity.cpp # a process's package family and AppUserModelID: Group: App (#3457)
    src/Platform/Windows/WindowsEtwNetCollector.cpp
    src/Platform/Windows/WindowsProcessActions.cpp
    src/Platform/Windows/WindowsDebugPrivilege.cpp
    src/Platform/Windows/WindowsElevation.cpp
    src/Platform/Windows/WindowsSecurityOwners.cpp # who owns a handle, and the owners the elevated checks trust (#4368)
    # The privileged broker's named-pipe transport (#2311): the pipe, the helper's serve loop, the client
    src/Platform/Windows/BrokerPipe.cpp
    src/Platform/Windows/BrokerPipeServer.cpp
    src/Platform/Windows/PipeBroker.cpp
    src/Platform/Windows/BrokerHelper.cpp # TaskSmackHelper.exe's session: parent checks, pipe, serve (#2517)
    src/Platform/Windows/HelperLauncher.cpp # starts TaskSmackHelper.exe elevated: ShellExecuteExW("runas") (#2549)
    # The broker's client and request mapping: Windows only, since Linux has no helper (#3580, #3784)
    src/Platform/BrokeredProcessActions.cpp  # retries a refused action through the privileged helper (#2308)
    src/Platform/BrokeredUserSessions.cpp    # another user's Windows session disconnected or signed out by the helper (#3076)
    src/Platform/BrokerRequestMapping.cpp    # what the Windows helper does with each request (#2517)
    src/Platform/Windows/ElevatedRestart.cpp # Restart as administrator: TaskSmack.exe again with "runas" (#2728)
    src/Platform/Windows/DllSearchPolicy.cpp # where WinMain lets a DLL loaded by name come from (#3897)
    src/Platform/Windows/SdlEnvironment.cpp # the SDL variables an elevated WinMain removes first (#4103)
    src/Platform/Windows/PinnedFolder.cpp # the handed-over config folder, opened only relative to its held handle (#3774)
    src/Platform/Windows/WindowsSettingsRemoval.cpp # the uninstaller's "also remove my settings", through held folder handles (#4115)
    src/Platform/Windows/HandleRelativeFile.cpp # opens, renames and deletes relative to a held folder handle: PinnedFolder and the elevated log (#4143)
    src/Platform/Windows/WindowsProcessDump.cpp
    src/Platform/Windows/WindowsDumpFolder.cpp # an elevated dump's folder: held, checked, and who can read it (#4164)
    src/Platform/Windows/WindowsProcessMachine.cpp # the machine a process runs as: dumps and the Architecture column (#2394)
    src/Platform/Windows/WindowsProcessIdentity.cpp
    src/Platform/Windows/WindowsWaitChain.cpp # Analyze wait chain: GetThreadWaitChain on each thread (#3084)
    src/Platform/Windows/WindowsTaskManagerReplacement.cpp # taskmgr.exe's IFEO Debugger (#3072)
    src/Platform/Windows/WindowsTaskManagerInstall.cpp # Program Files, and who can change an elevated copy (#3280)
    src/Platform/Windows/WindowsUserSessions.cpp # the WTS sessions, Disconnect and Sign out (#3076)
    src/Platform/Windows/WindowsFolderPicker.cpp
    src/Platform/Windows/WindowsDesktopNotifier.cpp # an alert's notification: Shell_NotifyIconW (#5109)
    src/Platform/Windows/UnelevatedShell.cpp # an elevated TaskSmack's links and folders opened through Explorer, unelevated (#3658)
    src/Platform/Windows/WindowsFileLocation.cpp # Open file location: SHOpenFolderAndSelectItems, or explorer.exe /select (#3426)
    src/Platform/Windows/WindowsRunProgram.cpp # Run new task: ShellExecuteExW, runas for administrator (#3427)
    src/Platform/Windows/WindowsProcessConnections.cpp
    src/Platform/Windows/WindowsSocketTables.cpp # the owner-PID socket tables both connections readers copy (#3356)
    src/Platform/Windows/WindowsTcpClose.cpp # Close connection: SetTcpEntry(MIB_TCP_STATE_DELETE_TCB) (#3358)
    src/Platform/Windows/WindowsSystemConnectionsReader.cpp # the Connections tab: every socket on the machine (#3356)
    src/Platform/Windows/WindowsProcessEnvironmentReader.cpp # a process's environment block, out of its PEB (#2569)
    src/Platform/Windows/WindowsProcessIconSource.cpp
    src/Platform/Windows/WindowsProcessModules.cpp
    src/Platform/Windows/WindowsHeldFileVersion.cpp # a held file's version resource, read through its handle: Publisher and Modules (#4057, #4373)
    src/Platform/Windows/WindowsLocalNtFile.cpp # a local file opened by its NT name, no link followed: Publisher, VirusTotal and Modules (#4373, #4482)
    src/Platform/Windows/WindowsProcessMemoryMap.cpp # a process's memory map: VirtualQueryEx, GetMappedFileNameW (#3089)
    src/Platform/Windows/WindowsProcessOpenFiles.cpp
    src/Platform/Windows/WindowsProcessSecurity.cpp
    src/Platform/Windows/WindowsProcessThreads.cpp # Process Details Threads (#3069)
    src/Platform/Windows/WindowsSystemProbe.cpp
    src/Platform/Windows/WindowsSystemInfoProbe.cpp
    src/Platform/Windows/WindowsSignatureCheck.cpp # images' signatures, embedded and catalog: drivers (#1661), processes (#3070)
    src/Platform/Windows/WindowsImageFile.cpp # the file a process's image was mapped from, held: its hash and signature (#3861, #4021)
    src/Platform/Windows/WindowsCrashEvents.cpp
    src/Platform/Windows/WindowsBootPerformance.cpp
    src/Platform/Windows/WindowsPlatformSecurity.cpp
    src/Platform/Windows/WindowsThermalZones.cpp
    src/Platform/Windows/WindowsInferredOwner.cpp # the account of a process Windows won't let us read (#4786)
    src/Platform/Windows/WindowsDeviceSensors.cpp # the disks' and batteries' own temperatures (#4893)
    src/Platform/Windows/WindowsNetworkAdapters.cpp
    src/Platform/Windows/WindowsPublicIp.cpp
    src/Platform/Windows/WindowsHttpsClient.cpp # the update check's HTTPS GET through WinHTTP (#3093)
    src/Platform/Windows/WindowsStartAtLogin.cpp # start at sign-in: the HKCU Run key's TaskSmack value (#3093 part 2)
    src/Platform/Windows/WindowsSessionAccount.cpp # the token's user against the session's signed-in user (#3671)
    src/Platform/Windows/WindowsDiskProbe.cpp
    src/Platform/Windows/WindowsPathProvider.cpp
    src/Platform/Windows/WindowsBatteryInfo.cpp
    src/Platform/Windows/WindowsPowerProbe.cpp
    src/Platform/Windows/WindowsEnergyMeter.cpp # the EMI energy meters' CPU package channels: per-process power (#2587)
    src/Platform/Windows/WindowsGPUProbe.cpp
    src/Platform/Windows/WindowsDriverNodes.cpp # the SetupAPI driver-node lister the GPU probe and System Information share (#2565)
    src/Platform/Windows/DXGIGPUProbe.cpp
    src/Platform/Windows/NVMLGPUProbe.cpp
    src/Platform/Windows/PDHGPUProbe.cpp
    src/Platform/Windows/PerfProviderApartment.cpp
    src/Platform/Windows/WindowsStartupProbe.cpp
    src/Platform/Windows/WindowsStartupImpact.cpp # the last sign-in's per-process startup cost, from WDI (#3073)
    src/Platform/Windows/WindowsStartupActions.cpp
    src/Platform/Windows/WindowsScheduledTasks.cpp # the Startup tab's logon and boot scheduled tasks (#3424)
    src/Platform/Windows/WindowsServiceActions.cpp
    src/Platform/Windows/WindowsServiceProbe.cpp
    src/Platform/Windows/WinString.cpp
    src/Platform/Windows/OrdinalCase.cpp # ordinal-ignore-case text equality, as Windows compares paths and accounts (#4309)
    src/Platform/Windows/Factory.cpp
)

# Optional systemd D-Bus client (sd-bus, from libsystemd) on Linux: everything TaskSmack reads or controls over D-Bus or
# the journal goes through it (#1525, #3903): the Services tab's list and actions, Group: User's signed-in sessions,
# Startup's systemd units, the crash history (systemd-coredump's journal entries), and on the System Information page
# Boot performance, disk SMART health (UDisks2) and each adapter's DNS, Wi-Fi and DHCP details (systemd-resolved,
# NetworkManager, systemd-networkd). Found with pkg-config; without it (or with TASKSMACK_WITH_SDBUS=OFF) the app still
# builds and each of those says it is unavailable. An INTERFACE target, so the app and the tests (which compile the same probe) both get
# the library and TASKSMACK_HAS_SDBUS together.
option(TASKSMACK_WITH_SDBUS "Read systemd over D-Bus with libsystemd (sd-bus) when it is installed (Linux)" ON)
add_library(tasksmack_sdbus INTERFACE)
if(UNIX AND NOT APPLE AND TASKSMACK_WITH_SDBUS)
    find_package(PkgConfig QUIET)
    if(PkgConfig_FOUND)
        pkg_check_modules(LIBSYSTEMD QUIET IMPORTED_TARGET libsystemd)
    endif()
    if(LIBSYSTEMD_FOUND)
        target_link_libraries(tasksmack_sdbus INTERFACE PkgConfig::LIBSYSTEMD)
        target_compile_definitions(tasksmack_sdbus INTERFACE TASKSMACK_HAS_SDBUS=1)
        message(STATUS "libsystemd ${LIBSYSTEMD_VERSION}: systemd, logind, the journal and the network daemons are read over D-Bus")
    else()
        message(STATUS "libsystemd not found (install libsystemd-dev): services, signed-in sessions, systemd startup units, crash history, Boot performance, SMART and adapter details will be unavailable")
    endif()
endif()

# libbpf on Linux (#3366): required. TaskSmack started as root loads a small CO-RE eBPF program that counts each
# process's UDP bytes, for the opt-in "Count UDP traffic per process" (the Windows side uses ETW). A hard build
# dependency (maintainer, 2026-11-06), so every Linux build has it; the .deb then depends on libbpf1
# (CPACK_DEBIAN_PACKAGE_SHLIBDEPS). An INTERFACE target, as tasksmack_sdbus is.
add_library(tasksmack_bpf INTERFACE)
if(UNIX AND NOT APPLE)
    find_package(PkgConfig REQUIRED)
    # 1.0 or newer: before it, bpf_object__open_mem() and bpf_program__attach() return error pointers rather than
    # null unless strict mode is set, and UdpByteCounter's null checks would take a failed attach for a hook (#3549).
    pkg_check_modules(LIBBPF REQUIRED IMPORTED_TARGET libbpf>=1.0)
    target_link_libraries(tasksmack_bpf INTERFACE PkgConfig::LIBBPF)
    message(STATUS "libbpf ${LIBBPF_VERSION}: per-process UDP bytes from the eBPF counter TaskSmack loads as root (#3366, #3580)")
endif()
include(cmake/BpfObject.cmake) # compiles and embeds the counter's BPF program

# libcurl on Linux (#3238): the opt-in update check's HTTPS client (LinuxHttpsClient), a build dependency the
# .deb then depends on (CPACK_DEBIAN_PACKAGE_SHLIBDEPS). Found with pkg-config, as libsystemd is: without it
# (or with TASKSMACK_WITH_CURL=OFF) the app still builds and the update check isn't offered.
option(TASKSMACK_WITH_CURL "Check for updates over HTTPS with libcurl when it is installed (Linux)" ON)
add_library(tasksmack_curl INTERFACE)
if(UNIX AND NOT APPLE AND TASKSMACK_WITH_CURL)
    find_package(PkgConfig QUIET)
    if(PkgConfig_FOUND)
        pkg_check_modules(LIBCURL QUIET IMPORTED_TARGET libcurl)
    endif()
    if(LIBCURL_FOUND)
        target_link_libraries(tasksmack_curl INTERFACE PkgConfig::LIBCURL)
        target_compile_definitions(tasksmack_curl INTERFACE TASKSMACK_HAS_CURL=1)
        message(STATUS "libcurl ${LIBCURL_VERSION}: the update check can be offered")
    else()
        message(STATUS "libcurl not found (install libcurl4-openssl-dev): the update check will not be offered")
    endif()
endif()

if(UNIX AND NOT APPLE)
    list(APPEND TASKSMACK_SOURCES ${PLATFORM_SOURCES_LINUX})
elseif(WIN32)
    list(APPEND TASKSMACK_SOURCES ${PLATFORM_SOURCES_WINDOWS})
else()
    message(WARNING "Platform sources not defined for ${CMAKE_SYSTEM_NAME}")
endif()

set(TASKSMACK_HEADERS
    src/Core/Application.h
    src/Core/FrameLoopState.h
    src/Core/ConfigDirOverride.h
    src/Core/ErrorCodeText.h
    src/Core/LocaleSetup.h
    src/Core/LogFileSink.h
    src/Core/PathService.h
    src/Core/ReadWholeFile.h
    src/Core/Utf8Path.h
    src/Core/Window.h
    src/Core/GraphicsHostInfo.h
    src/Core/Layer.h
    src/UI/AssetPath.h
    src/UI/TabularDigits.h
    src/UI/FontLoading.h
    src/UI/UILayer.h
    src/UI/RenderMetrics.h
    src/UI/HistoryCsv.h
    src/App/ShellHost.h
    src/App/ShellLayer.h
    src/App/ShellPanels.h
    src/App/PanelPlatforms.h
    src/App/SyntheticScenario.h
    src/App/WindowOverride.h
    src/App/Panels/ProcessesPanel.h
    src/Platform/Factory.h
    src/Platform/IDiskProbe.h
    src/Platform/IGPUProbe.h
    src/Platform/IPowerProbe.h
    src/Platform/IProcessProbe.h
    src/Platform/BrokerProtocol.h
    src/Platform/IPrivilegedBroker.h
    src/Platform/ITaskManagerReplacement.h
    src/Platform/TaskManagerReplacement.h
    src/Platform/TaskManagerReplacementService.h
    src/Platform/BrokerSessionRules.h
    src/Platform/BrokerRequestMapping.h
    src/Platform/IProcessActions.h
    src/Platform/WaitChain.h
    src/Platform/IProcessEnvironment.h
    src/Platform/IProcessIconSource.h
    src/Platform/IconImageFile.h
    src/Platform/ProcessEnvironment.h
    src/Platform/IProcessConnections.h
    src/Platform/IProcessModules.h
    src/Platform/IProcessOpenFiles.h
    src/Platform/IProcessSecurity.h
    src/Platform/IStartupProbe.h
    src/Platform/StartupImpact.h
    src/Platform/IStartupActions.h
    src/Platform/IServiceActions.h
    src/Platform/IServiceProbe.h
    src/Platform/ISystemProbe.h
    src/Platform/ISystemInfoProbe.h
    src/Platform/EdidParser.h
    src/Platform/VulkanInfo.h
    src/Platform/HwIdsParser.h
    src/Platform/GPUTypes.h
    src/Platform/PowerTypes.h
    src/Platform/ProcessTypes.h
    src/Platform/ImageSignature.h
    src/Platform/ProcessArchitecture.h
    src/Platform/CurrentProcess.h
    src/Platform/PublicIpLookup.h
    src/Platform/IHttpsClient.h
    src/Domain/UpdateCheck.h
    src/App/UpdateChecker.h
    src/Platform/IStartAtLogin.h
    src/Platform/SessionAccount.h
    src/Platform/IElevatedRestart.h
    src/Platform/IHandedOverFolder.h
    src/Domain/StartAtLogin.h
    src/App/StartAtLoginSetting.h
    src/App/SessionAccountCheck.h
    src/App/PanelPlatformTypes.h
    src/App/LaunchOptions.h
    src/App/StartupSequence.h
    src/Platform/ThreadName.h
    src/Platform/Synthetic/SyntheticProbes.h
    src/Platform/Synthetic/SyntheticWorkload.h
    src/Domain/ProcessSnapshot.h
    src/Domain/ProcessModel.h
    src/Domain/BatteryTime.h
    src/Domain/ProcessGeneration.h
    src/Domain/SocketTrafficAccumulator.h
    src/Domain/ProcessConnections.h
    src/Domain/ProcessModules.h
    src/Domain/ProcessOpenFiles.h
    src/Domain/ProcessSecurity.h
    src/Domain/ISamplable.h
    src/Domain/PublicationSlot.h
    src/Domain/Worker.h
    src/Domain/RateTracker.h
    src/Domain/SharedHistory.h
    src/Domain/GPUSnapshot.h
    src/Domain/GPUModel.h
    src/Domain/StartupModel.h
    src/Domain/AlertMonitor.h
    src/Domain/AlertTaps.h
    src/Domain/AlertWatch.h
    src/Domain/OneCoreCpuWindow.h
    src/Domain/StartupImpact.h
    src/Domain/ServiceModel.h
    src/Domain/SensorModel.h
    src/Domain/SensorTracker.h
    src/Domain/SystemInfoModel.h
    src/Domain/CrashHistory.h
    src/Domain/LruMap.h
    src/Domain/ScopeFail.h
    src/Domain/PidIndex.h
    src/Domain/ProcessIconCache.h
    src/Domain/ProcessIconCacheImpl.h
    src/UI/IconTextureCache.h
    src/App/Panels/ProcessIconView.h
    src/App/Panels/ProcessSchedPolicyDialog.h
)

# Platform-specific headers
if(UNIX AND NOT APPLE)
    list(APPEND TASKSMACK_HEADERS
        src/Platform/Linux/LinuxProcessProbe.h
        src/Platform/Linux/LinuxProcessEnvironmentReader.h
        src/Platform/Linux/LinuxProcessIconSource.h
        src/Platform/Linux/DesktopEntryIcons.h
        src/Platform/Linux/LinuxProcessConnectionsReader.h
        src/Platform/Linux/LinuxProcessModulesReader.h
        src/Platform/Linux/LinuxProcessSecurityReader.h
        src/Platform/Linux/ProcStatusSecurityParser.h
        src/Platform/Linux/CgroupContainer.h
        src/Platform/Linux/ElfArchitecture.h
        src/Platform/Linux/ProcMapsParser.h
        src/Platform/Linux/LinuxProcessOpenFilesReader.h
        src/Platform/Linux/ProcFdParser.h
        src/Platform/Linux/InetSocketTable.h
        src/Platform/Linux/LinuxDiskProbe.h
        src/Platform/Linux/LinuxPowerProbe.h
        src/Platform/Linux/LinuxGPUProbe.h
        src/Platform/Linux/NVMLGPUProbe.h
        src/Platform/Linux/DRMGPUProbe.h
        src/Platform/Linux/LinuxSystemInfoProbe.h
        src/Platform/Linux/LinuxOsInfo.h
        src/Platform/Linux/LinuxCommitPaging.h
        src/Platform/Linux/LinuxNuma.h
        src/Platform/Linux/LinuxDiskSmart.h
        src/Platform/Linux/LinuxStorage.h
        src/Platform/Linux/GpuNames.h
        src/Platform/Linux/LinuxGraphics.h
        src/Platform/Linux/LinuxDevices.h
        src/Platform/Linux/LinuxKernelModules.h
        src/Platform/Linux/LinuxCoredumps.h
        src/Platform/Linux/LinuxPlatformSecurity.h
        src/Platform/Linux/LinuxBootTimes.h
        src/Platform/Linux/SystemdBus.h
        src/Platform/Linux/SdBusCall.h
        src/Platform/Linux/SystemdJournal.h
        src/Platform/Linux/LinuxSensors.h
        src/Platform/Linux/LinuxNetworkAdapters.h
    )
elseif(WIN32)
    list(APPEND TASKSMACK_HEADERS
        src/Platform/Windows/WindowsProcessProbe.h
        src/Platform/Windows/WindowsProcessActions.h
        src/Platform/Windows/WindowsDebugPrivilege.h
        src/Platform/Windows/WindowsElevation.h
        src/Platform/Windows/WindowsSecurityOwners.h
        src/Platform/Windows/WindowsFinalPath.h
        src/Platform/Windows/ElevatedRestart.h
        src/Platform/Windows/DllSearchPolicy.h
        src/Platform/Windows/SdlEnvironment.h
        src/Platform/Windows/PinnedFolder.h
        src/Platform/Windows/BrokerPipe.h
        src/Platform/Windows/BrokerPipeServer.h
        src/Platform/Windows/PipeBroker.h
        src/Platform/Windows/BrokerHelper.h
        src/Platform/Windows/WindowsTaskManagerReplacement.h
        src/Platform/Windows/WindowsTaskManagerInstall.h
        src/Platform/Windows/WindowsProcessDump.h
        src/Platform/Windows/WindowsDumpFolder.h
        src/Platform/Windows/WindowsProcessIdentity.h
        src/Platform/Windows/WindowsWaitChain.h
        src/Platform/Windows/WindowsWaitChainMath.h
        src/Platform/Windows/WindowsProcessDumpMath.h
        src/Platform/Windows/WindowsProcessMachine.h
        src/Platform/Windows/WindowsAppIdentity.h
        src/Platform/Windows/WindowsProcessMachineMath.h
        src/Platform/Windows/WindowsFolderPicker.h
        src/Platform/Windows/WindowsDesktopNotifier.h
        src/Platform/Windows/UnelevatedShell.h
        src/Platform/Windows/WindowsFileLocation.h
        src/Platform/Windows/WindowsRunProgram.h
        src/Platform/Windows/WindowsProcessConnections.h
        src/Platform/Windows/WindowsSocketTables.h
        src/Platform/Windows/WindowsTcpClose.h
        src/Platform/Windows/WindowsSystemConnectionsReader.h
        src/Platform/Windows/WindowsProcessEnvironmentReader.h
        src/Platform/Windows/WindowsProcessIconSource.h
        src/Platform/Windows/WindowsProcessIconMath.h
        src/Platform/Windows/WindowsPackageLogoMath.h
        src/Platform/Windows/WindowsProcessModules.h
        src/Platform/Windows/WindowsProcessMemoryMap.h
        src/Platform/Windows/WindowsDevicePaths.h
        src/Platform/Windows/WindowsProcessOpenFiles.h
        src/Platform/Windows/WindowsProcessSecurity.h
        src/Platform/Windows/WindowsProcessThreads.h
        src/Platform/Windows/WindowsProcessThreadsMath.h
        src/Platform/Windows/WindowsSystemProbe.h
        src/Platform/Windows/ProcessorPerformanceCounter.h
        src/Platform/Windows/CpuBaseClock.h
        src/Platform/Windows/WindowsHandles.h
        src/Platform/Windows/WindowsCoTaskMem.h
        src/Platform/Windows/WindowsDevInfo.h
        src/Platform/Windows/WindowsEventLogHandle.h
        src/Platform/Windows/WindowsPdhQuery.h
        src/Platform/Windows/WindowsNtQuery.h
        src/Platform/Windows/WindowsProcessSnapshot.h
        src/Platform/Windows/WindowsProcessSnapshotSize.h
        src/Platform/Windows/WindowsDiskProbe.h
        src/Platform/Windows/WindowsBatteryInfo.h
        src/Platform/Windows/WindowsPowerProbe.h
        src/Platform/Windows/WindowsEnergyMeter.h
        src/Platform/Windows/WindowsEnergyMeterMath.h
        src/Platform/Windows/WindowsGPUProbe.h
        src/Platform/Windows/DXGIGPUProbe.h
        src/Platform/Windows/NVMLGPUProbe.h
        src/Platform/Windows/WindowsStartupProbe.h
        src/Platform/Windows/WindowsStartupImpact.h
        src/Platform/Windows/WindowsStartupActions.h
        src/Platform/Windows/WindowsScheduledTasks.h
        src/Platform/Windows/WindowsServiceProbe.h
        src/Platform/Windows/WindowsServiceConfig.h
        src/Platform/Windows/WindowsInferredOwner.h
        src/Platform/Windows/WindowsServiceActions.h
        src/Platform/Windows/WinString.h
        src/Platform/Windows/OrdinalCase.h
        src/Platform/Windows/WindowsSystemInfoProbe.h
        src/Platform/Windows/WindowsOsInfoMath.h
        src/Platform/Windows/WindowsInstalledMemory.h
        src/Platform/Windows/WindowsCommitPaging.h
        src/Platform/Windows/WindowsMemoryCompressionSlot.h
        src/Platform/Windows/WindowsStorage.h
        src/Platform/Windows/WindowsStorageSmartMath.h
        src/Platform/Windows/WindowsGraphics.h
        src/Platform/Windows/WindowsDriverNodes.h
        src/Platform/Windows/WindowsDevices.h
        src/Platform/Windows/WindowsDrivers.h
        src/Platform/Windows/WindowsImageSignature.h
        src/Platform/Windows/WindowsSignatureCheck.h
        src/Platform/Windows/WindowsSignatureWorker.h
        src/Platform/Windows/WindowsCrashEvents.h
        src/Platform/Windows/WindowsBootPerformance.h
        src/Platform/Windows/WindowsPlatformSecurity.h
        src/Platform/Windows/WindowsThermalZones.h
        src/Platform/Windows/WindowsDeviceSensors.h
        src/Platform/Windows/WindowsNetworkAdapters.h
        src/Platform/Windows/WindowsPublicIp.h
        src/Platform/Windows/WindowsHttpsClient.h
        src/Platform/Windows/WindowsStartAtLogin.h
        src/Platform/Windows/WindowsSessionAccount.h
        src/Platform/Windows/ComScope.h
        src/Platform/Windows/ComTypes.h
    )
endif()

# Static analysis targets consume TASKSMACK_SOURCES/TASKSMACK_HEADERS as defined
# above — include before the Windows .rc file is appended so clang-tidy and
# clang-format only see real C++ sources.
include(cmake/StaticAnalysis.cmake)

# Everything but main(): compiled once, as an object library, and linked into TaskSmack and into the
# headless PGO UI training driver (TaskSmackUiTraining, src/Training/, #880). Sharing the objects keeps
# the driver from compiling the app a second time, and means the profile it records is for exactly
# the code TaskSmack is built from.
set(TASKSMACK_APP_SOURCES ${TASKSMACK_SOURCES})
list(REMOVE_ITEM TASKSMACK_APP_SOURCES src/main.cpp)

# Windows resource file (icon, version info, manifest). CMAKE_RC_COMPILER is guaranteed
# to be set by this point on WIN32 -- the pre-project() block above fails configuration
# outright if no RC compiler can be found.
if(WIN32)
    set(TASKSMACK_RC_IN ${CMAKE_SOURCE_DIR}/assets/tasksmack.rc.in)
    set(TASKSMACK_RC_OUT ${CMAKE_BINARY_DIR}/tasksmack.rc)
    set(TASKSMACK_ICO_FILE ${CMAKE_SOURCE_DIR}/assets/icons/tasksmack.ico)

    if(NOT EXISTS ${TASKSMACK_RC_IN})
        message(FATAL_ERROR "Windows resource template not found: ${TASKSMACK_RC_IN}\n"
                           "This is required for Windows builds.")
    endif()

    # Check if ICO file exists and set the define for configure_file
    if(EXISTS ${TASKSMACK_ICO_FILE})
        set(TASKSMACK_HAS_ICON TRUE)
        message(STATUS "Including application icon: ${TASKSMACK_ICO_FILE}")
    else()
        set(TASKSMACK_HAS_ICON FALSE)
        message(STATUS "Icon file not found (run tools/generate-icons.ps1 to create): ${TASKSMACK_ICO_FILE}")
    endif()

    # Configure the RC file with version info
    set(TASKSMACK_RC_FILE_DESCRIPTION "TaskSmack - System Monitor")
    set(TASKSMACK_RC_INTERNAL_NAME "TaskSmack")
    configure_file(${TASKSMACK_RC_IN} ${TASKSMACK_RC_OUT} @ONLY)
    # The same for TaskSmackHelper.exe (#2557), so its UAC prompt and Explorer name TaskSmack's helper,
    # not just a file name.
    set(TASKSMACK_HELPER_RC_OUT ${CMAKE_BINARY_DIR}/TaskSmackHelper.rc)
    set(TASKSMACK_RC_FILE_DESCRIPTION "TaskSmack administrator helper")
    set(TASKSMACK_RC_INTERNAL_NAME "TaskSmackHelper")
    configure_file(${TASKSMACK_RC_IN} ${TASKSMACK_HELPER_RC_OUT} @ONLY)
    unset(TASKSMACK_RC_FILE_DESCRIPTION)
    unset(TASKSMACK_RC_INTERNAL_NAME)
    message(STATUS "Configured Windows resource files with version ${PROJECT_VERSION}")

    # Configure and use our custom manifest for DPI awareness and Windows compatibility
    set(TASKSMACK_MANIFEST_IN ${CMAKE_SOURCE_DIR}/assets/app.manifest.in)
    set(TASKSMACK_MANIFEST_OUT ${CMAKE_BINARY_DIR}/app.manifest)
    if(NOT EXISTS ${TASKSMACK_MANIFEST_IN})
        message(FATAL_ERROR "Application manifest template not found: ${TASKSMACK_MANIFEST_IN}\n"
                           "This is required for Windows builds.")
    endif()

    configure_file(${TASKSMACK_MANIFEST_IN} ${TASKSMACK_MANIFEST_OUT} @ONLY)
    message(STATUS "Configured application manifest with version ${PROJECT_VERSION}")
endif()

# Enable unity compilation only after third-party targets have been declared. Setting
# CMAKE_UNITY_BUILD in a preset would also combine dependency sources and can trigger
# collisions between their private macros and identifiers.
if(TASKSMACK_ENABLE_UNITY_BUILD)
    set(CMAKE_UNITY_BUILD ON)
    set(CMAKE_UNITY_BUILD_BATCH_SIZE 16)
    # StbImage.cpp defines stb's implementation macros, which reach every file after it in a batch: a later
    # <stb_image.h> (IconImageFile.cpp's) then compiled the implementation a second time (#4783). It stays its own
    # unit, as its header comment says; tests/CMakeLists.txt does the same for the test targets.
    set_source_files_properties(src/Platform/StbImage.cpp PROPERTIES SKIP_UNITY_BUILD_INCLUSION ON)
endif()

# The Windows compile definitions and system libraries the platform sources need, in one place for
# every target that compiles them: tasksmack_configure_app_target() below and TaskSmackTests
# (tests/CMakeLists.txt), so the two can't drift (#1702). The tests link pdh and psapi on top of it (they also name
# userenv, which is in the shared list since #4106). Call it only when WIN32. tasksmack_apply_windows_definitions()
# is the definitions alone, for TaskSmackHelper.exe, which links a smaller list of its own (#2557).
function(tasksmack_apply_windows_definitions target)
    # Windows SDK version: GetIfTable2 and MIB_IF_TABLE2 are available on Vista+,
    # but we intentionally target Windows 10+ via _WIN32_WINNT=0x0A00 / WINVER=0x0A00.
    # NTDDI_VERSION is required for iphlpapi.h to include netioapi.h (GetIfTable2 APIs).
    target_compile_definitions(${target} PRIVATE
        NOMINMAX
        WIN32_LEAN_AND_MEAN
        _WIN32_WINNT=0x0A00
        WINVER=0x0A00
        NTDDI_VERSION=0x0A000000
        # Make spdlog's filename_t std::wstring on Windows so the log file is opened by its
        # native UTF-16 path (Core/LogFileSink.h, which static_asserts it). Kept after the
        # manifest's activeCodePage=UTF-8 (#1648): without it spdlog uses std::string +
        # _fsopen, which goes through the active code page -- UTF-8 only in TaskSmack.exe.
        # TaskSmackUiTraining and the tests have no manifest, so there a %TEMP% under a
        # non-ASCII user name fails or names another file; tests/App/test_NonAsciiRoundTrips.cpp
        # shows it. The same on every target built from the app's sources and on TaskSmackTests,
        # so spdlog's templates agree across them; spdlog is consumed header-only
        # (spdlog::spdlog_header_only), so there is no prebuilt library whose ABI could disagree.
        SPDLOG_WCHAR_FILENAMES
        # The console sink writes UTF-8 log text with WriteConsoleW (UTF-16), so a non-ASCII path or
        # name prints right whatever the console's code page, with no SetConsoleOutputCP (#4317).
        SPDLOG_UTF8_TO_WCHAR_CONSOLE
    )
endfunction()

function(tasksmack_apply_windows_platform target)
    tasksmack_apply_windows_definitions(${target})
    target_link_libraries(${target} PRIVATE
        iphlpapi
        ws2_32
        dxgi
        gdi32
        cfgmgr32 # DisplayDevicePower: a GPU's PnP power state (#1265)
        version
        powrprof # CallNtPowerInformation: the rated base CPU clock (#1530)
        setupapi # WindowsBatteryInfo: the battery devices (#1523); WindowsEnergyMeter: the EMI energy meters (#2587)
        wevtapi # WindowsCrashEvents: the Application log's crash and hang events (#1524)
        wintrust # WindowsSignatureCheck: driver (#1661) and process (#3070) images' signatures, embedded and catalog
        crypt32 # WindowsSignatureCheck: a signer's certificate name (#1661, #3070)
        advapi32 # WindowsEtwNetCollector: the opt-in UDP event trace (StartTraceW, ProcessTrace, ...) (#1492)
        bcrypt # BrokerPipe: the broker pipe's random name (BCryptGenRandom) (#2311)
        dwmapi # Core/Window: whether DWM has cloaked the window (DWMWA_CLOAKED) (#3152)
        wtsapi32 # Core/Window: the session's lock and disconnect notifications (#3152); Group: User's sessions (#3076)
        winhttp # WindowsHttpsClient: the opt-in update check's one HTTPS request (#3093)
        userenv # ElevatedRestart: the token's own profile folder (GetUserProfileDirectoryW), to anchor the own config folder (#4106)
    )
endfunction()

# The settings every target built from the app's sources shares: TaskSmackApp (the objects),
# TaskSmack (main() and the Windows resources), TaskSmackUiTraining (src/Training/, #880) and
# TaskSmackBenchmarks (benchmarks/, #1691). Paths name the project's own directories, not
# CMAKE_CURRENT_*, since benchmarks/CMakeLists.txt calls it from a subdirectory.
function(tasksmack_configure_app_target target)
    target_compile_features(${target} PRIVATE cxx_std_23)

    # Compile-time flamegraph tracing is limited to TaskSmack sources so FetchContent
    # dependencies do not emit unrelated traces or incur tracing overhead.
    if(TASKSMACK_ENABLE_TIME_TRACE AND CMAKE_CXX_COMPILER_ID MATCHES "Clang")
        target_compile_options(${target} PRIVATE "$<$<COMPILE_LANGUAGE:CXX>:-ftime-trace>")
    endif()

    # Keep libc++, pthread, and the selected linker consistent across all
    # TaskSmack-owned executables and configurations.
    tasksmack_apply_linux_toolchain(${target})

    tasksmack_apply_default_warnings(${target})
    tasksmack_apply_text_encoding(${target})

    if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
        target_compile_options(${target} PRIVATE
            $<$<CONFIG:Debug>:-glldb>
            $<$<CONFIG:RelWithDebInfo>:-glldb>
        )
    endif()

    target_include_directories(${target} PRIVATE
        ${TaskSmack_SOURCE_DIR}/src
        ${TaskSmack_BINARY_DIR}/generated
    )

    # SYSTEM (not PRIVATE above): stb is third-party, and the FetchContent_Declare(SYSTEM)
    # keyword only marks CMake's own view of the dependency, not this consuming include path -
    # without this, its headers were reported as project code by warnings-as-errors, papered
    # over by manual #pragma diagnostic guards at the one #include site (IconLoader.cpp) that
    # would silently stop covering any future stb-touching file or warning class.
    target_include_directories(${target} SYSTEM PRIVATE ${stb_SOURCE_DIR})

    target_link_libraries(${target} PRIVATE
        spdlog::spdlog_header_only
        imgui_lib
        implot_lib
        tomlplusplus::tomlplusplus
        OpenGL::GL
    )

    if(WIN32)
        tasksmack_apply_windows_platform(${target})
    elseif(UNIX AND NOT APPLE)
        # tasksmack_sdbus: libsystemd and TASKSMACK_HAS_SDBUS when found (#1525); tasksmack_curl: libcurl (#3238);
        # tasksmack_bpf: libbpf, for root's in-process UDP counter (#3580), with the embedded BPF object it opens
        target_link_libraries(${target} PRIVATE dl tasksmack_sdbus tasksmack_curl tasksmack_bpf)
        add_dependencies(${target} tasksmack_bpf_object)
    endif()
endfunction()

if(TASKSMACK_ENABLE_TIME_TRACE)
    if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
        message(STATUS "Compile-time tracing enabled (-ftime-trace). Run tools/time-trace.sh after build.")
    else()
        message(WARNING "TASKSMACK_ENABLE_TIME_TRACE requires Clang. Ignoring on ${CMAKE_CXX_COMPILER_ID}.")
    endif()
endif()

# Everything but main(), compiled once (see TASKSMACK_APP_SOURCES above).
add_library(TaskSmackApp OBJECT
    ${TASKSMACK_APP_SOURCES}
    ${TASKSMACK_HEADERS}
)
tasksmack_configure_app_target(TaskSmackApp)
# It runs as root in an Administrator session (#3605), and elevated after Restart as administrator (#3897): CFG's
# checks go into the app's objects here, its table and the image flags into TaskSmack.exe below.
tasksmack_apply_privileged_hardening(TaskSmackApp)

# Precompiled headers, for the app's sources; main.cpp, alone in TaskSmack, is not worth one.
if(TASKSMACK_ENABLE_PCH)
    include(cmake/PrecompiledHeaders.cmake)
    target_precompile_headers(TaskSmackApp PRIVATE ${TASKSMACK_PCH_HEADERS})
endif()

add_executable(TaskSmack WIN32
    src/main.cpp
    ${TASKSMACK_RC_OUT} # Windows resources (icon, version info); unset elsewhere
    $<TARGET_OBJECTS:TaskSmackApp>
)
tasksmack_configure_app_target(TaskSmack)
tasksmack_apply_privileged_hardening(TaskSmack)

# Embed custom manifest on Windows (for DPI awareness and OS compatibility)
if(WIN32 AND EXISTS ${CMAKE_BINARY_DIR}/app.manifest)
    target_link_options(TaskSmack PRIVATE
        "LINKER:/MANIFESTINPUT:${CMAKE_BINARY_DIR}/app.manifest"
    )
endif()

# For multi-config generators (e.g., Visual Studio, Ninja Multi-Config), include
# $<CONFIG> in the output path to prevent Debug/Release binary collisions.
# For single-config generators (Ninja), emit directly to bin/ so script and doc
# paths (e.g., build/pgo-use/bin/TaskSmack) remain correct.
get_property(_is_multi_config GLOBAL PROPERTY GENERATOR_IS_MULTI_CONFIG)
if(_is_multi_config)
    set_target_properties(TaskSmack PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin/$<CONFIG>"
    )
else()
    set_target_properties(TaskSmack PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
    )
endif()
unset(_is_multi_config)

# Copy assets (fonts and themes) to build directory
set(TASKSMACK_ASSETS_DIR "${CMAKE_SOURCE_DIR}/assets")
add_custom_command(TARGET TaskSmack POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E make_directory "$<TARGET_FILE_DIR:TaskSmack>/assets/fonts"
    COMMAND ${CMAKE_COMMAND} -E copy_directory
        "${TASKSMACK_ASSETS_DIR}/fonts"
        "$<TARGET_FILE_DIR:TaskSmack>/assets/fonts"
    COMMAND ${CMAKE_COMMAND} -E make_directory "$<TARGET_FILE_DIR:TaskSmack>/assets/icons"
    COMMAND ${CMAKE_COMMAND} -E copy_directory
        "${TASKSMACK_ASSETS_DIR}/icons"
        "$<TARGET_FILE_DIR:TaskSmack>/assets/icons"
    COMMAND ${CMAKE_COMMAND} -E make_directory "$<TARGET_FILE_DIR:TaskSmack>/assets/themes"
    COMMAND ${CMAKE_COMMAND} -E copy_directory
        "${TASKSMACK_ASSETS_DIR}/themes"
        "$<TARGET_FILE_DIR:TaskSmack>/assets/themes"
    COMMENT "Copying assets (fonts, themes) to build directory"
)

# The headless PGO UI training driver (#880): the real panels, on the app's own objects, rendered
# for a fixed, weighted number of frames without a window. tools/pgo.sh and tools/pgo.ps1 run it
# after the benchmarks; ctest runs it for a few frames as a smoke test (tests/CMakeLists.txt).
if(TASKSMACK_BUILD_UI_TRAINING)
    add_executable(TaskSmackUiTraining
        src/Training/main.cpp
        src/Training/UiTrainingDriver.cpp
        src/Training/UiTrainingPlan.cpp
        src/Training/UiTrainingDriver.h
        src/Training/UiTrainingPlan.h
        $<TARGET_OBJECTS:TaskSmackApp>
    )
    tasksmack_configure_app_target(TaskSmackUiTraining)
    # Beside TaskSmack, whose POST_BUILD step copies the fonts and themes the driver loads.
    add_dependencies(TaskSmackUiTraining TaskSmack)
    get_property(_is_multi_config GLOBAL PROPERTY GENERATOR_IS_MULTI_CONFIG)
    if(_is_multi_config)
        set_target_properties(TaskSmackUiTraining PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin/$<CONFIG>")
    else()
        set_target_properties(TaskSmackUiTraining PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
    endif()
    unset(_is_multi_config)
endif()

# TaskSmackHelper.exe (#2517; #2181): the elevated broker TaskSmack starts with ShellExecuteExW("runas")
# when the user chooses an action it can't do itself. Platform sources only -- no SDL, ImGui, GL, config
# or themes -- so as little as possible runs elevated. A Windows-subsystem program, so starting it opens
# no console window. Windows only.
if(WIN32)
    # The sources, definitions and libraries are lists, and the rest of the setup is
    # tasksmack_configure_windows_helper() below, so the tests' short-idle copy of the helper (tests/CMakeLists.txt,
    # TaskSmackHelperShortIdle, #3489) is built from exactly the same ones (#3902).
    set(TASKSMACK_WINDOWS_HELPER_SOURCES
        ${TaskSmack_SOURCE_DIR}/src/Platform/Windows/HelperMain.cpp
        ${TaskSmack_SOURCE_DIR}/src/Platform/Windows/BrokerHelper.cpp
        ${TaskSmack_SOURCE_DIR}/src/Platform/Windows/BrokerPipe.cpp
        ${TaskSmack_SOURCE_DIR}/src/Platform/Windows/BrokerPipeServer.cpp
        ${TaskSmack_SOURCE_DIR}/src/Platform/BrokerProtocol.cpp
        ${TaskSmack_SOURCE_DIR}/src/Platform/BrokerRequestMapping.cpp
        ${TaskSmack_SOURCE_DIR}/src/Platform/Windows/WindowsDebugPrivilege.cpp
        ${TaskSmack_SOURCE_DIR}/src/Platform/Windows/WindowsElevation.cpp
        ${TaskSmack_SOURCE_DIR}/src/Platform/Windows/WindowsSecurityOwners.cpp # BrokerHelper's TrustedInstaller check (#4368)
        ${TaskSmack_SOURCE_DIR}/src/Platform/Windows/WindowsProcessActions.cpp
        ${TaskSmack_SOURCE_DIR}/src/Platform/Windows/WindowsProcessIdentity.cpp
        ${TaskSmack_SOURCE_DIR}/src/Platform/Windows/WindowsProcessMachine.cpp
        ${TaskSmack_SOURCE_DIR}/src/Platform/Windows/WindowsProcessEnvironmentReader.cpp # Process Details' environment of another user's process (#3610)
        ${TaskSmack_SOURCE_DIR}/src/Platform/Windows/WindowsProcessModules.cpp
        ${TaskSmack_SOURCE_DIR}/src/Platform/Windows/WindowsHeldFileVersion.cpp # the modules' versions, read through a held file (#4373)
        ${TaskSmack_SOURCE_DIR}/src/Platform/Windows/WindowsLocalNtFile.cpp # the modules' files, opened by their NT names with no link followed (#4482)
        ${TaskSmack_SOURCE_DIR}/src/Platform/Windows/WindowsProcessOpenFiles.cpp
        ${TaskSmack_SOURCE_DIR}/src/Platform/Windows/WindowsProcessConnections.cpp
        ${TaskSmack_SOURCE_DIR}/src/Platform/Windows/WindowsSocketTables.cpp
        ${TaskSmack_SOURCE_DIR}/src/Platform/Windows/WindowsTcpClose.cpp # Close connection as an administrator (#3358)
        ${TaskSmack_SOURCE_DIR}/src/Platform/Windows/WindowsProcessThreads.cpp # Process Details threads of another user's process (#3069)
        ${TaskSmack_SOURCE_DIR}/src/Platform/Windows/WindowsProcessMemoryMap.cpp # Process Details memory map of an elevated or another user's process (#3665)
        ${TaskSmack_SOURCE_DIR}/src/Platform/Windows/WindowsTaskManagerReplacement.cpp # Replace Task Manager's IFEO Debugger (#3072)
        ${TaskSmack_SOURCE_DIR}/src/Platform/Windows/WindowsUserSessions.cpp # another user's session disconnected or signed out (#3076)
        ${TaskSmack_SOURCE_DIR}/src/Platform/Windows/WinString.cpp
        ${TaskSmack_SOURCE_DIR}/src/Platform/Windows/OrdinalCase.cpp # WindowsTaskManagerReplacement.cpp compares paths ordinal-ignore-case (#4309)
        ${TaskSmack_SOURCE_DIR}/src/Platform/ThreadName.cpp
    )
    # Only what the helper calls (#2557), not the app's whole list. No dump writer and no COM folder
    # picker: WindowsProcessActions.cpp leaves its dump members to IProcessActions' refusals without them.
    # No wait chain reader either (#3084): the helper serves none, so WindowsWaitChain.cpp isn't built in.
    # No Open file location (#3426) and no Run new task (#3427): BrokeredProcessActions keeps both the
    # user's own, so no shell calls here. TASKSMACK_NO_FILE_LOCATION also leaves out the image hash for Look
    # up on VirusTotal (#3646), which BrokeredProcessActions keeps in-process too, so Sha256.cpp isn't built in.
    set(TASKSMACK_WINDOWS_HELPER_DEFINITIONS TASKSMACK_NO_PROCESS_DUMPS TASKSMACK_NO_WAIT_CHAINS TASKSMACK_NO_FILE_LOCATION
        TASKSMACK_NO_RUN_PROGRAM)
    set(TASKSMACK_WINDOWS_HELPER_LIBRARIES spdlog::spdlog_header_only
        advapi32 # tokens, security descriptors and AccessCheck (BrokerHelper, BrokerPipe)
        bcrypt # BCryptGenRandom (BrokerPipe)
        iphlpapi # the process's TCP and UDP tables (WindowsProcessConnections)
        ws2_32 # ntohs and the address formatting there
        wtsapi32 # the sessions a Disconnect or Sign out names, and the call itself (WindowsUserSessions, #3076)
    )

    # tasksmack_configure_windows_helper(target) (#3902): everything a build of the helper shares, for
    # TaskSmackHelper here and the tests' TaskSmackHelperShortIdle, so a change to one can't miss the other and
    # the CI real-system tests run a helper built as the shipped one is. Each target adds only its own: the
    # version resource and CFG/CETCOMPAT here, the idle timeout there.
    #   C++23, the project's warnings, UTF-8 source and execution text, and the Windows definitions;
    #   the src and generated include directories;
    #   the helper's definitions and libraries (the lists above);
    #   the app's manifest: asInvoker (so only the launcher's "runas" elevates it, and Windows' installer
    #   detection never does), long paths and the UTF-8 code page;
    #   /DEPENDENTLOADFLAG:0x800: its imports load from System32 only (as tasksmack_apply_privileged_hardening(),
    #   so not under a sanitizer, whose runtime DLL has to load from beside it, #4520).
    function(tasksmack_configure_windows_helper target)
        target_compile_features(${target} PRIVATE cxx_std_23)
        tasksmack_apply_default_warnings(${target})
        tasksmack_apply_text_encoding(${target})
        tasksmack_apply_windows_definitions(${target})
        target_include_directories(${target} PRIVATE ${TaskSmack_SOURCE_DIR}/src ${TaskSmack_BINARY_DIR}/generated)
        target_compile_definitions(${target} PRIVATE ${TASKSMACK_WINDOWS_HELPER_DEFINITIONS})
        target_link_libraries(${target} PRIVATE ${TASKSMACK_WINDOWS_HELPER_LIBRARIES})
        target_link_options(${target} PRIVATE
            "LINKER:/MANIFESTINPUT:${TASKSMACK_MANIFEST_OUT}"
        )
        if(TASKSMACK_WINDOWS_HARDENED)
            target_link_options(${target} PRIVATE "LINKER:/DEPENDENTLOADFLAG:0x800")
        endif()
    endfunction()

    add_executable(TaskSmackHelper WIN32
        ${TASKSMACK_WINDOWS_HELPER_SOURCES}
        ${TASKSMACK_HELPER_RC_OUT} # version info (#2557): "TaskSmack administrator helper" in its UAC prompt
    )
    tasksmack_configure_windows_helper(TaskSmackHelper)
    # Exploit mitigations for an image that runs elevated (#2557): Control Flow Guard, CET shadow-stack
    # compatibility and System32-only imports, the same as TaskSmack.exe's (cmake/CompilerOptions.cmake).
    tasksmack_apply_privileged_hardening(TaskSmackHelper)
    # Beside TaskSmack.exe, where TaskSmack starts it from, the tests find it, and release packaging
    # (and its Authenticode signing, #2302) picks it up.
    get_property(_is_multi_config GLOBAL PROPERTY GENERATOR_IS_MULTI_CONFIG)
    if(_is_multi_config)
        set_target_properties(TaskSmackHelper PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin/$<CONFIG>")
    else()
        set_target_properties(TaskSmackHelper PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
    endif()
    unset(_is_multi_config)
endif()

include(cmake/InstallRules.cmake)

if(TASKSMACK_BUILD_TESTS)
    enable_testing()
    add_subdirectory(tests)
endif()

if(TASKSMACK_BUILD_BENCHMARKS)
    add_subdirectory(benchmarks)
endif()

include(cmake/Packaging.cmake)
