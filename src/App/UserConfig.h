#pragma once

#include "App/CoalescingWriter.h"
#include "App/Panels/ProcessGrouping.h"
#include "App/Panels/ProcessRowMeter.h"
#include "App/ProcessColumnConfig.h"
#include "Domain/AlertMonitor.h"
#include "Domain/SamplingConfig.h"
#include "Domain/ThreadSafety.h"
#include "Domain/UpdateCheck.h"
#include "Platform/ThreadName.h"
#include "UI/FontPointSize.h"

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Platform
{
class IHandedOverFolder;
} // namespace Platform

namespace App
{
#ifndef _WIN32
namespace NewFileOwner
{
struct FileOwner;
} // namespace NewFileOwner
#endif

/// The format of the config file TaskSmack writes, its top-level `config_version` key (#1376).
///  - 1 (no key): [process_columns] lists every column, whether or not the user chose it.
///  - 2: [process_columns] lists only the columns whose visibility the user chose; every other column
///    follows the defaults, including the ones that depend on what this system can fill (#1210).
/// A version 1 file is migrated when it is read (ProcessColumnSettings::isLegacyChoice()) and
/// rewritten in the new format on the next save.
inline constexpr std::int64_t CONFIG_FORMAT_VERSION = 2;

/// Start at sign-in, turned on (#3276, #4415): the build that last saw it on (start_at_sign_in_seen_by,
/// Domain::StartAtLogin::startupAction()); empty from a file older than #3276, which compares with no build.
struct StartAtSignIn
{
    std::string seenBy;

    [[nodiscard]] bool operator==(const StartAtSignIn&) const = default;
};

/// Where the window's top-left corner was, in screen coordinates ([window] x and y).
struct WindowPosition
{
    int x = 0;
    int y = 0;

    [[nodiscard]] bool operator==(const WindowPosition&) const = default;
};

/// User configuration settings that persist across sessions
struct UserSettings
{
    // Theme
    std::string themeId = "arctic-fire";

    // Font size (#3375), [font] point_size: the body text size in whole points, FONT_POINT_SIZE_MIN to
    // FONT_POINT_SIZE_MAX (UI/FontPointSize.h). The old named size, [font] size, is still read when there is no
    // point size, and dropped on the next save.
    int fontPointSize = UI::FONT_POINT_SIZE_DEFAULT;

    // Group by (#3068): what the Processes table groups by, [process_table] group_by. Written only when
    // it isn't None.
    ProcessGrouping::GroupBy processGroupBy = ProcessGrouping::GroupBy::None;

    // Process table column visibility
    ProcessColumnSettings processColumns;

    // Which Processes columns draw an inline meter behind their text (#1528), [process_meters].
    ProcessRowMeter::Settings processMeters;

    // Process table column widths, order and sort, as ImGui's own "[Table]" settings text (#952).
    // Opaque to TaskSmack: it is filtered by ProcessTableSettings::sanitize() and handed to ImGui.
    std::string processTableLayout;

    // Pinned processes (#3061), by name: kept at the top of the Processes table and through its filter,
    // [process_table] pinned. Written only when there are any.
    std::vector<std::string> pinnedProcesses;

    // Sampling / refresh interval (milliseconds)
    // Applied to all background samplers (process + system) for consistent cadence.
    int refreshIntervalMs = Domain::Sampling::REFRESH_INTERVAL_DEFAULT_MS;

    // The alerts (#3078), [alerts]: all off until the user turns them on.
    Domain::AlertSettings alerts;
    // A desktop notification when one starts, [alerts] notify. Linux only so far: elsewhere it is kept and has no effect.
    bool alertNotifications = true;

    // Maximum duration of in-memory history buffers (seconds)
    // Controls how much timeline data is retained and shown in plots.
    int maxHistorySeconds = Domain::Sampling::HISTORY_SECONDS_DEFAULT;

    // Socket stats cache TTL (milliseconds) - Linux only
    // Controls how long per-process network stats are cached.
    // Lower values = fresher data but more kernel queries.
    int socketStatsCacheTtlMs = Domain::Sampling::SOCKET_STATS_CACHE_TTL_MS_DEFAULT;

    // Count UDP per process, [sampling] udp_event_trace. Off by default: per-process network counters
    // are TCP only. On, the Processes panel counts UDP too: on Windows, running as administrator, with
    // an ETW session on the kernel's network provider (#1492); on Linux, in an Administrator session,
    // through an eBPF counter TaskSmack loads (#3366, #3580). Settings toggles it; the change applies at once.
    bool udpEventTrace = false;

    // Metrics Calculation Parameters
    // Network rate ceiling (bytes per second), [metrics] max_sane_rate_bps. A per-process or
    // per-interface rate above it is taken for a bad reading and shown as 0 (an interface's is also
    // a gap in its chart). Config-file only; applied to the ProcessModel when the Processes panel
    // attaches (#1123) and to the SystemModel when the System panel attaches (#1291).
    double maxSaneRateBps = Domain::Sampling::MAX_SANE_RATE_BPS_DEFAULT;

    // UI Behavior Parameters
    // How live values and the "now" bars beside charts ease toward each new sample
    // (UI::Widgets::computeAlpha): the time constant is chartSmoothFactor x the refresh interval,
    // kept within [chartTauMsMin, chartTauMsMax] ms. Config-file only; pushed into UI by
    // applyToApplication() at startup (#1123).
    double chartSmoothFactor = Domain::Sampling::CHART_SMOOTH_FACTOR_DEFAULT;
    int chartTauMsMin = Domain::Sampling::CHART_TAU_MS_MIN_DEFAULT;
    int chartTauMsMax = Domain::Sampling::CHART_TAU_MS_MAX_DEFAULT;

    // Anti-aliased line/fill rendering for history chart plots. On by default (preserves the
    // existing look); disabling it trades chart-edge smoothness for lower CPU/GPU cost, which
    // profiling showed as a real, non-trivial share of both idle and interactive frame time
    // (Dear ImGui's AddPolyline/PathArcToFastEx -- perf-plan #843 phase 1). An escape hatch for
    // lower-power/integrated GPUs rather than a default-off change, since the app's charts
    // should stay just as beautiful as today unless the user opts into the tradeoff.
    bool chartAntiAliasing = true;

    // The Interface scale setting (#3376), [ui] interface_scale: a percentage (100-300) the fonts and chrome are built
    // at in place of what the display reports, or 0 for Auto (the display's own scale). For a display that
    // misreports its scale: WSLg tells Linux apps 100% whatever Windows uses.
    int interfaceScalePercent = 0;

    // Window state
    int windowWidth = 1280;
    int windowHeight = 720;
    // Window scale (Window::getUnitScale()) windowWidth/windowHeight are measured at: on Windows the
    // size is in physical pixels, so it is converted to the scale of the display the window opens
    // on (#1168). The default size is for 100 %; a config saved before the scale was recorded has
    // none, and its size is restored unconverted, as it always was.
    std::optional<float> windowScale = 1.0F;
    // The window's top-left corner, both or neither (#4415): a config with only one is read as none.
    std::optional<WindowPosition> windowPosition;
    bool windowMaximized = false;

    // Whether to show the reduced-privileges notice dialog on startup.
    // Set to false permanently via "Don't show again" in the dialog.
    bool showPrivilegeNotice = true;

    // Whether the Processes table, Process Details and the Services and Startup tabs show each
    // program's icon beside its name (#1800); off, the names stand alone.
    bool showProcessIcons = true;

    // Whether the Processes table tints the rows of processes that started in the last few seconds,
    // and keeps those that just exited as dimmed rows for a moment (#3060), as Process Explorer and
    // System Informer do, so short-lived processes are seen.
    bool highlightNewProcesses = true;

    // Whether the Overview's CPU Details block is expanded (#809); its heading toggles it. A config
    // written before the block existed has no such key and loads expanded.
    bool cpuDetailsExpanded = true;

    // The folder "Create dump file..." writes to (#2001), [dumps] folder, UTF-8: the last one chosen
    // with the confirm's "Save dump to...". Empty, or a folder that no longer exists: the temp folder; in an elevated
    // Windows session TaskSmack's admin-only %ProgramData%\TaskSmack\Dumps (#4188), and in a Linux root one root's own
    // TaskSmack-dumps (#4181); none when that can't be made (DumpDetail::noDefaultDumpFolder(), #4141, #4163).
    std::string dumpFolder;

    // Run new task's recent command lines (#3065), newest first, [run_task] recent. Written only when
    // there are any.
    std::vector<std::string> recentCommands;

    // Look up on VirusTotal's API key (#3094), [virustotal] api_key: the user's own, 64 hex digits, or empty (the
    // action is then not offered). Written only while set; a save then makes config.toml owner-only.
    std::string virusTotalApiKey;

    // The opt-in update check (#3093), [updates]: "Check for updates daily" (check_daily, off by
    // default, and then TaskSmack sends nothing), when the last check started (last_check, Unix
    // seconds), the latest release it saw (latest_version, latest_url) and the version whose notice the
    // user dismissed (dismissed_version). Kept so a restart neither checks again within a day nor
    // forgets the notice.
    Domain::UpdateCheck::Persisted updates;

    // What the user turned on that lives outside config.toml, remembered so it survives an install (#3276),
    // [windows]: Start at sign-in (start_at_sign_in; its Run value is the setting) and the build that last
    // saw that value (start_at_sign_in_seen_by, Domain::StartAtLogin::startupAction()), and Replace Task
    // Manager (replace_task_manager; taskmgr.exe's IFEO Debugger is the setting). Each is written only while
    // it is on, so a first run's file and one that never turned them on have no [windows] table.
    std::optional<StartAtSignIn> startAtSignIn; ///< nullopt: off (#4415: the build is held only while it is on)
    bool replaceTaskManager = false;

    // Opt-in escape hatch (default off -- the custom title bar is the default
    // everywhere): use native OS/compositor window decorations instead of the custom
    // borderless title bar. Only has an effect on native Wayland; read once at startup
    // (Core::Application's constructor), so it takes effect on next launch. See #745.
    bool forceNativeWindowDecorationsOnWayland = false;
};

/**
 * @brief Manages user configuration persistence
 *
 * Saves/loads user preferences to a TOML file in the platform-appropriate
 * config directory:
 * - Linux: ~/.config/tasksmack/config.toml
 * - Windows: %APPDATA%/TaskSmack/config.toml
 */
class UserConfig
{
  public:
    /// Get the singleton instance
    static auto get() -> UserConfig&;

    UserConfig(const UserConfig&) = delete;
    auto operator=(const UserConfig&) -> UserConfig& = delete;
    UserConfig(UserConfig&&) = delete;
    auto operator=(UserConfig&&) -> UserConfig& = delete;

    /// Load settings from config file (call on startup). A background save still being written is
    /// finished first (flushPendingSave()), so the file is read as it leaves it.
    void load();

    /// Parses `tomlText` as a config file and reads every setting it holds into `settings`, the same
    /// way load() reads the file (keys that are absent leave `settings` alone). Returns false, with
    /// `settings` untouched, if the text is not valid TOML. No file I/O; the seam the config fuzz
    /// target drives (tests/fuzz/fuzz_user_config.cpp).
    [[nodiscard]] static auto parseSettings(std::string_view tomlText, UserSettings& settings) -> bool;

    /// Save settings to the config file by replacing it with a new file, so a crash mid-write can't
    /// leave it truncated. Only the settings TaskSmack changed since it last read or wrote the file
    /// are written (UserConfigHelpers::mergeOwnedKeys): keys it doesn't own, and edits made to the
    /// file while TaskSmack runs, are kept. A file that exists but can't be read or parsed is left
    /// alone and nothing is saved. The read-merge-rename isn't locked against another TaskSmack:
    /// main() lets only one run per config directory (InstanceLock, #1230).
    /// Resets the loaded flag so a subsequent load() call will re-read from disk.
    /// Synchronous, on the calling thread: for the exit path (ShellLayer::onDetach(), after which
    /// nothing draws) and a caller that needs the file at once. A background save still in flight or
    /// queued is written first, so the settings written here always land last (#2916).
    void save();

    /// What the UI thread calls when the user changes a setting (#2916): a copy of the settings is
    /// written by the ts-config-save worker, never on the calling thread, which never does file I/O
    /// (#2731). Coalesced: while one write is in flight, later calls replace each other's unwritten
    /// copy, so rapid clicks cost one more write, of the last state. A failure is logged once for a run
    /// of failed writes. save() and flushPendingSave() wait for it.
    void saveInBackground();

    /// Waits until every saveInBackground() so far is written.
    void flushPendingSave();

    /// For a worker, never the UI thread (#3155): writes @p settings, as save() does, only when there is
    /// no config file yet (a first run), so "Edit Config File" has a file to open (#2145). Settings'
    /// open worker calls it with a copy of the settings taken on the UI thread. Serialized with every
    /// other write by the write lock. @return Whether the file is there afterwards.
    [[nodiscard]] bool writeIfMissing(const UserSettings& settings);

    /// Get current settings
    [[nodiscard]] auto settings() const -> const UserSettings&
    {
        return m_Settings;
    }

    /// Get mutable settings reference (for modification)
    [[nodiscard]] auto settings() -> UserSettings&
    {
        return m_Settings;
    }

    /// Apply loaded settings to the application: theme, font size, chart anti-aliasing and smoothing
    void applyToApplication() const;

    /// Hand the Font size and Interface scale settings to UI::Theme (#3876): main() calls it before UILayer attaches,
    /// so UILayer builds the fonts and style once, at the saved size and scale, rather than at Theme's defaults to
    /// throw them away and rebuild on the first frame. applyToApplication() does it too, which then changes nothing.
    void applyFontSettings() const;

    /// Capture current application state into settings
    void captureFromApplication();

    /// Get the config file path
    [[nodiscard]] auto configPath() const -> const std::filesystem::path&
    {
        return m_ConfigPath;
    }

    /// Why config.toml couldn't be used (#4318, ConfigFileProblem.h): set when load() or a save finds a file it can't
    /// open or parse, which is then kept as it is while TaskSmack runs on its defaults and saves nothing over it;
    /// cleared when one reads or writes it. Display text naming the file, the line and column, and the reason; empty
    /// when there is no problem. Thread-safe: a save sets it on its worker.
    [[nodiscard]] std::string fileProblem() const TS_EXCLUDES(m_FileProblemMutex);

    /// Changes each time fileProblem() does, so the UI thread copies the text only then. Thread-safe.
    [[nodiscard]] std::uint64_t fileProblemVersion() const noexcept
    {
        return m_FileProblemVersion.load(std::memory_order_acquire);
    }

    /// Override the config file path and reset all in-memory settings to defaults.
    /// This is a destructive operation intended only for test fixtures: it clears
    /// m_Settings so that each test starts from a clean state without inheriting
    /// values from a previous test or the real platform config.
    /// Application code should never call this method.
    void resetConfigPathForTesting(const std::filesystem::path& path) TS_EXCLUDES(m_WriteMutex)
    {
        flushPendingSave(); // a background save still writes to the previous path
        m_ConfigPath = path;
        m_Settings = UserSettings{};
        {
            const std::scoped_lock writeLock(m_WriteMutex); // m_Synced is the writes' merge base (#4346)
            m_Synced = UserSettings{};
        }
        m_IsLoaded = false;
        m_TempNameSource = nullptr;
        m_FailingSaveStep = SaveStep::None;
        m_FailingSaveErrno = 0;
        m_EffectiveUidForTesting.reset();
        m_AfterFolderCheckForTesting = nullptr;
        setFileProblem({});
    }

    /// Testing only: save() runs as if its effective user ID were @p uid (0: root, #2121); nullopt for the
    /// real one. Reset by resetConfigPathForTesting().
    void setEffectiveUidForTesting(std::optional<std::uint32_t> uid)
    {
        m_EffectiveUidForTesting = uid;
    }

    /// Replaces the random number that names save()'s staging file, so a test can make every
    /// candidate name collide. Reset by resetConfigPathForTesting().
    void setTempNameSourceForTesting(std::function<std::uint32_t()> source)
    {
        m_TempNameSource = std::move(source);
    }

    /// A step of save() a test can make fail (#1395): the errors no real filesystem gives on demand.
    enum class SaveStep : std::uint8_t
    {
        None,
        OwnerStat,      ///< Reading the existing config's owner (POSIX)
        AclRead,        ///< Reading its access ACL (Linux)
        CreateStaging,  ///< Creating the staging file (POSIX)
        Write,          ///< Writing the staging file (POSIX)
        Chown,          ///< Giving it the original's owner (POSIX)
        Acl,            ///< Giving it the original's access ACL (Linux)
        Chmod,          ///< Giving it the original's mode (POSIX)
        Close,          ///< Closing it (POSIX)
        Rename,         ///< Renaming it over the config
        ChownDirectory, ///< Giving a directory save() created to the user, running as root (POSIX, #2121)
    };

    /// Testing only: save()'s @p step fails from now on with @p errorNumber, as if its system call had
    /// returned that error. SaveStep::None for none. Reset by resetConfigPathForTesting().
    void failSaveStepForTesting(SaveStep step, int errorNumber)
    {
        m_FailingSaveStep = step;
        m_FailingSaveErrno = errorNumber;
    }

    /// Testing only: called once save() has opened and checked the config folder, before anything is read or written
    /// there, so a test can swap the folder for a link in that gap (#4542). Reset by resetConfigPathForTesting().
    void setAfterFolderCheckForTesting(std::function<void()> hook)
    {
        m_AfterFolderCheckForTesting = std::move(hook);
    }

  private:
    UserConfig();
    ~UserConfig() = default;

    std::filesystem::path m_ConfigPath;
    UserSettings m_Settings;
    std::atomic<bool> m_IsLoaded = false; // also reset by a background save, on its worker

    // The settings as TaskSmack last read them from, or wrote them to, the file (the merge base for
    // save(), #1122). With no readable file at startup it is the settings TaskSmack started with,
    // so a file created or repaired before the first save only gets what TaskSmack changed.
    UserSettings m_Synced TS_GUARDED_BY(m_WriteMutex);
    std::function<std::uint32_t()> m_TempNameSource; // Testing only; empty means std::random_device
    SaveStep m_FailingSaveStep = SaveStep::None;     // Testing only (failSaveStepForTesting())
    int m_FailingSaveErrno = 0;
    std::optional<std::uint32_t> m_EffectiveUidForTesting; // Testing only (setEffectiveUidForTesting())
    std::function<void()> m_AfterFolderCheckForTesting;    // Testing only (setAfterFolderCheckForTesting())

    // fileProblem()'s text, under its own lock: the UI thread reads it while a save on the worker may set it.
    mutable std::mutex m_FileProblemMutex;
    std::string m_FileProblem TS_GUARDED_BY(m_FileProblemMutex);
    std::atomic<std::uint64_t> m_FileProblemVersion = 0;
    bool m_FileProblemIsLoads TS_GUARDED_BY(m_FileProblemMutex) = false; // the notice says the file wasn't used (#4744)
    bool m_FileProblemGiven TS_GUARDED_BY(m_FileProblemMutex) = false;   // this write gave its own reason (#5119)
    bool m_WriteReadFile TS_GUARDED_BY(m_WriteMutex) = false;            // this write read the file, or found none
    /// Records @p problem (empty: none) for fileProblem(): load()'s notice for a file it couldn't use, or none once one
    /// is read or saved. The version moves only when the text changes.
    void setFileProblem(std::string problem) TS_EXCLUDES(m_FileProblemMutex);
    /// Records a save's refusal for fileProblem(), unless load()'s notice stands (#4744): that one already says the
    /// defaults are in use and nothing is saved over the file, which a save's reason would hide.
    void setSaveRefusal(std::string problem) TS_EXCLUDES(m_FileProblemMutex);
    /// The notice for a save that failed without giving a reason through either of those (#5119). It replaces an earlier
    /// save's reason, which isn't this one's, and load()'s once this save has read the file, which is then mended.
    void setUnexplainedSaveFailure() TS_REQUIRES(m_WriteMutex) TS_EXCLUDES(m_FileProblemMutex);

    /// Whether @p step is the one a test made fail; sets errno to its error if so.
    [[nodiscard]] bool saveStepFails(SaveStep step) const noexcept;

    static auto getConfigDirectory() -> std::filesystem::path;

  public:
    /// Testing only: getConfigDirectory(), the folder config.toml is read from (#4410).
    [[nodiscard]] static auto configDirectoryForTesting() -> std::filesystem::path
    {
        return getConfigDirectory();
    }

    /// The folder config.toml will be read from, before the configuration is first read (getConfigDirectory()): main.cpp
    /// holds it, run as root for a user, before anything opens a file in it (#4167).
    [[nodiscard]] static auto configDirectoryAtStartup() -> std::filesystem::path
    {
        return getConfigDirectory();
    }

  private:
    /// The file write behind save() and saveInBackground(): @p settings merged into the file as it is.
    /// Logs why when it fails. Serialised by m_WriteMutex; on success @p settings becomes m_Synced.
    [[nodiscard]] bool writeSettings(const UserSettings& settings) TS_EXCLUDES(m_WriteMutex);
    /// writeSettings()'s write itself, which logs why it fails; writeSettings() tells the user (#5119).
    [[nodiscard]] bool writeConfigFile(const UserSettings& settings) TS_REQUIRES(m_WriteMutex);
    /// writeSettings() for a config folder an elevated restart was handed and still holds (#3774): config.toml read
    /// and replaced only through @p folder, relative to the folder held. Called with m_WriteMutex held.
    [[nodiscard]] bool writeIntoHandedOver(const Platform::IHandedOverFolder& folder, const UserSettings& settings)
        TS_REQUIRES(m_WriteMutex);
#ifndef _WIN32
    /// writeSettings() run as root for a user (#4542): config.toml read and replaced only relative to @p folderFd, the
    /// config folder openDirectoryForUser() checked, never by a path a link of theirs could redirect. Its staging file
    /// is made with openat(O_EXCL | O_NOFOLLOW) and given to @p newFileOwner when the config is new; a link or hard link
    /// at config.toml is refused. Called with m_WriteMutex held.
    [[nodiscard]] bool writeIntoFolderFd(int folderFd, const UserSettings& settings, std::optional<NewFileOwner::FileOwner> newFileOwner)
        TS_REQUIRES(m_WriteMutex);
#endif
    /// writeSettings() as the background writer's sink, on its worker.
    [[nodiscard]] bool writeInBackground(const UserSettings& settings);
    /// The background writer's failure report, once for a run of failed writes.
    void reportBackgroundSaveFailure() const;

    // Held for each file write and for load(): writes never overlap (a worker's and save()'s), and
    // m_Synced, their merge base, is read and replaced under it.
    std::mutex m_WriteMutex TS_ACQUIRED_BEFORE(m_FileProblemMutex);
    // Last: destroyed first, its destructor writing what is still pending while everything the sink
    // uses is alive.
    CoalescingWriter<UserSettings> m_Writer{Platform::SETTINGS_SAVE_THREAD_NAME,
                                            [this](const UserSettings& settings) { return writeInBackground(settings); },
                                            [this] { reportBackgroundSaveFailure(); }};
};

} // namespace App
