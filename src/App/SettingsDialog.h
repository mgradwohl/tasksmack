#pragma once

#include "App/SettingsLayerDetail.h"
#include "App/TaskManagerReplacementController.h"
#include "App/TaskManagerReplacementRows.h"
#include "App/UserConfig.h"
#include "Domain/AlertMonitor.h"
#include "Domain/StartAtLogin.h"
#include "UI/IconsFontAwesome6.h"
#include "UI/Theme.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace App::SettingsDialog
{

/// The dialog's popup ID (and its title).
inline constexpr const char* POPUP_ID = "Settings";

// Button labels. The dialog's width is worked out from these before the buttons are drawn (see the
// combo sizing in render()), so each is named once and used for both.
inline constexpr const char* EDIT_CONFIG_LABEL = ICON_FA_FILE_PEN "  Edit Config File";
inline constexpr const char* OPEN_THEMES_LABEL = ICON_FA_FOLDER "  Open Themes Folder";
inline constexpr const char* ABOUT_LABEL = ICON_FA_CIRCLE_INFO "  About TaskSmack";
inline constexpr const char* CANCEL_LABEL = "Cancel";
// "Save", not "Apply": the button writes config.toml and closes the dialog, which is what Save
// means; "Apply" suggested the dialog would stay open (#1273).
inline constexpr const char* SAVE_LABEL = ICON_FA_FLOPPY_DISK "  Save";
// Fills the dialog's controls with the defaults; nothing is written until Save.
inline constexpr const char* RESET_LABEL = ICON_FA_ROTATE_LEFT "  Reset to defaults";
inline constexpr const char* PRIVILEGE_NOTICE_LABEL = "Show limited-data notice";
inline constexpr const char* PROCESS_ICONS_LABEL = "Show process icons";                 // #1800
inline constexpr const char* HIGHLIGHT_NEW_LABEL = "Highlight new and exited processes"; // #3060
// The alerts (#3078): the two number fields of each, by its kind's ID.
inline constexpr const char* ALERT_THRESHOLD_ID = "##threshold";
inline constexpr const char* ALERT_SECONDS_ID = "##seconds";
inline constexpr const char* ALERT_NOTIFY_LABEL = "Show a desktop notification when one starts";
inline constexpr const char* ALERTS_NOTE = "An alert shows in the status bar while it lasts.";
// Windows only (#1492): the opt-in UDP event trace.
inline constexpr const char* UDP_EVENT_TRACE_LABEL = "Count UDP traffic per process";
// The opt-in update check (#3093): shown where it is offered (Windows and Linux).
inline constexpr const char* CHECK_UPDATES_LABEL = "Check for updates daily";
inline constexpr const char* CHECK_UPDATES_NOTE = "Asks GitHub once a day; nothing is downloaded.";
inline constexpr const char* VIRUSTOTAL_KEY_LABEL = "VirusTotal API key";
inline constexpr const char* VIRUSTOTAL_KEY_NOTE =
    "For Look up on VirusTotal: sends only an executable's SHA-256. A free key is at virustotal.com.";
/// Room for a key (64) plus stray spaces a paste brings, which are trimmed.
inline constexpr std::size_t VIRUSTOTAL_KEY_BUFFER = 96;
/// Why Check now is disabled (#4757), as its tooltip says.
inline constexpr const char* CHECK_NOW_NEEDS_DAILY =
    "Tick \"Check for updates daily\" first: TaskSmack contacts GitHub only while it is ticked";
inline constexpr const char* CHECK_NOW_RUNNING = "A check is already running";
inline constexpr const char* CHECK_NOW_LABEL = ICON_FA_ARROWS_ROTATE "  Check now";
// Start at sign-in (#3093, part 2): shown where it is offered (Windows and Linux).
inline constexpr const char* START_AT_LOGIN_LABEL = "Start TaskSmack when I sign in";
inline constexpr const char* REPAIR_START_AT_LOGIN_LABEL = ICON_FA_WRENCH "  Repair##StartAtLogin";

/// What the dialog keeps while it is open: the controls' values, edited in place until Save.
struct State
{
    bool openRequested = false; ///< Set to open it on the next frame; cleared when it opens
    /// Set to close it on the next frame as Cancel does, saving nothing (a CloseDialogEvent, TASKSMACK_DEMO's
    /// close=dialog, #2827); cleared when it closes, or at once when it is not open.
    bool closeRequested = false;
    // Whether one of the dialog's combos was open on the previous frame, so the Escape that closes
    // a combo does not also cancel the dialog (#1129).
    bool comboOpenLastFrame = false;

    // The combos' state while the dialog is open. Save writes only the ones the user picked (#1120).
    Detail::ComboState themeChoice;
    Detail::ComboState fontSizeChoice;
    Detail::ComboState interfaceScaleChoice; ///< The Interface scale setting (#3376)
    /// Set by SettingsLayer once, at attach (Platform::runningUnderWsl()), never by load(): under WSL, Auto's 100% is
    /// WSLg's report rather than the display's, and the dialog says so beside the Interface scale (#3376).
    bool underWsl = false;
    Detail::ComboState refreshRateChoice;
    Detail::ComboState historyChoice;
    bool forceNativeDecorationsOnWayland = false;
    bool showPrivilegeNotice = true;
    bool showProcessIcons = true;      ///< The programs' icons beside process names (#1800)
    bool highlightNewProcesses = true; ///< Tint the rows of processes that just started, and keep those that just exited (#3060)
    bool udpEventTrace = false;        ///< Count UDP traffic per process (#1492 Windows, #3366 Linux)
    /// Set by SettingsLayer every frame from the Processes panel's collector (#3366), never by load(): what counting
    /// UDP is doing, shown beside the setting; unsupported keeps it from being turned on.
    bool udpDelivering = false;
    bool udpUnsupported = false;
    std::string udpProblem{};     // NOLINT(readability-redundant-member-init) - {} lets designated initializers omit it
    Domain::AlertSettings alerts; ///< The alerts (#3078), as edited; a number out of range is brought in on Save
    bool alertNotifications = true;
    bool checkForUpdates = false; ///< "Check for updates daily" (#3093); off by default
    /// Look up on VirusTotal's API key (#3094), as typed: saved when empty (cleared) or a key (64 hex digits), kept
    /// as it was otherwise. A fixed buffer, as ImGui's InputText edits one.
    std::array<char, VIRUSTOTAL_KEY_BUFFER> virusTotalApiKey{};
    /// Set by SettingsLayer from the shell's UpdateCheckStatusEvent (#3093), never by load(): whether the
    /// update check is offered here (its rows are hidden otherwise), whether one is running (Check now is
    /// disabled until it ends), and the line about the last check this session.
    bool updateCheckOffered = false;
    bool updateChecking = false;
    std::string updateSummary;
    /// Start at sign-in (#3093, part 2), all set by SettingsLayer, never by load() or Reset to defaults: the
    /// entry is the setting, not config.toml. Whether it is offered here (its rows are hidden otherwise), the
    /// status last read, and whether a read or change runs (the checkbox and Repair wait for it). The checkbox
    /// starts on the status read; Save turns the entry on or off when it was changed.
    Domain::StartAtLogin::Status startAtLoginStatus;
    bool startAtLoginOffered = false;
    bool startAtLoginBusy = false;
    bool startAtLoginChanging = false; ///< A change runs: the line says "Updating..."
    bool startAtLogin = false;
    /// Set by SettingsLayer while Edit Config File's or Open Themes Folder's open still runs on its worker
    /// (#3155): both buttons are disabled until it is done, so a double click opens one window.
    bool openingPath = false;
    /// Set by SettingsLayer: the file or folder an elevated TaskSmack didn't open (BackgroundOpen::withheld(),
    /// #3658), named under the buttons for the user to open; empty for none.
    std::string withheldPath;
    /// Set by SettingsLayer from UserConfig::fileProblem() (#4318): why config.toml couldn't be used, said in the
    /// warning colour above Edit Config File, which opens it to fix; empty for none.
    std::string configProblem;
    /// Set by SettingsLayer on open from UI::Theme::loadProblems() (#5124): each theme file that couldn't be loaded,
    /// and why, said in the warning colour above Open Themes Folder, which opens the folder to fix it.
    std::vector<std::string> themeProblems;

    // Previews for stored values that aren't among the options ("Custom (750 ms)"), built on open.
    std::string customThemePreview;
    std::string customRefreshPreview;
    std::string customHistoryPreview;

    std::vector<UI::DiscoveredTheme> themes; ///< The theme combo's options

    /// Replace Task Manager (#3072, Windows): the controller's view, set by SettingsLayer every frame; null,
    /// or unsupported, hides its rows. They act at once, not on Save: each change is an administrator's.
    const TaskManagerReplacementView* taskManager = nullptr;
    TaskManagerReplacementRows::RowState taskManagerRow;
    /// What the rows asked for this frame, for the layer to hand the controller; the layer clears it.
    TaskManagerRequest taskManagerRequest = TaskManagerRequest::None;
};

/// What the user asked for this frame, for the layer to carry out.
enum class Action : std::uint8_t
{
    None,
    Save,               ///< Write the picked values (the dialog has closed)
    EditConfig,         ///< Open config.toml in the system's editor
    OpenThemesFolder,   ///< Open the user themes folder
    OpenAbout,          ///< Show the About dialog (Settings has closed, without saving)
    CheckForUpdates,    ///< Check now (#3093): only while "Check for updates daily" is ticked; the dialog stays open
    RepairStartAtLogin, ///< Repair (#3093 part 2): point the sign-in entry at this copy now; the dialog stays open
};

/// @p alerts with each threshold and duration inside what Settings offers, as Save stores them (#3078).
[[nodiscard]] Domain::AlertSettings clampedAlerts(Domain::AlertSettings alerts);

/// Fill @p state from the stored @p settings and the discovered @p themes, as the dialog opens: each
/// combo starts on the stored value, or on none when that isn't one of its options.
void load(State& state, const UserSettings& settings, std::vector<UI::DiscoveredTheme> themes);

/// Move every control to its default and mark it picked, so Save writes it; Cancel still leaves the
/// stored settings as they were (#1273).
void resetToDefaults(State& state);

/// Draw the Settings dialog for this frame: open it when @p state.openRequested is set, then draw it
/// while it is open. Cancel, Escape and @p state.closeRequested close it; Reset to defaults changes
/// @p state in place.
///
/// Split out of SettingsLayer, which keeps the event wiring and carries out the returned action
/// (saving, opening files, raising the About event), so the dialog can be rendered headless in the
/// tests (#1547; CONTRIBUTING.md, "Testing App/UI code that needs a live ImGui context").
[[nodiscard]] Action render(State& state);

} // namespace App::SettingsDialog
