#pragma once

// The Alerts dialog (#3078, #5170): each alert's switch and "at or over [N] unit for [S] s", the desktop-notification
// box, Cancel and Save, and below them this session's alerts, newest first: what each was set to, its highest reading,
// and when it started and ended. Opened by Core::OpenAlertsEvent (the title bar's warning button, F3) and by the status
// bar's alerts button. Draws Domain::AlertMonitor's published list; it samples nothing and writes no file: Save hands
// the edited settings to the shell, which saves them in the background.

#include "App/AlertText.h"
#include "App/UserConfig.h"
#include "Domain/AlertMonitor.h"
#include "UI/IconsFontAwesome6.h"

#include <cstdint>
#include <optional>
#include <vector>

namespace App::AlertsDialog
{

inline constexpr const char* POPUP_ID = "Alerts###AlertsDialog";
inline constexpr const char* CANCEL_LABEL = "Cancel";
inline constexpr const char* SAVE_LABEL = ICON_FA_FLOPPY_DISK "  Save"; // as Settings' Save: writes config.toml and closes
// The two number fields of each alert, under its kind's ID.
inline constexpr const char* THRESHOLD_ID = "##threshold";
inline constexpr const char* SECONDS_ID = "##seconds";
inline constexpr const char* NOTIFY_ID = "##notify"; // its checkbox; the label beside it wraps
inline constexpr const char* NOTIFY_LABEL = "Show a desktop notification when one starts";
inline constexpr const char* NOTE = "An alert shows in the status bar while it lasts.";
/// What the list says with nothing in it.
inline constexpr const char* EMPTY_TEXT = "No alerts this session. Turn one on above, then Save.";

/// What the dialog keeps between frames.
struct State
{
    bool openRequested = false;   ///< Set to open it on the next frame; cleared when it opens
    bool closeRequested = false;  ///< Set to close it on the next frame as Cancel does (a CloseDialogEvent); cleared either way
    Domain::AlertSettings alerts; ///< As edited; a number out of range is brought in when its field is left, and on Save
    bool notifications = true;    ///< "Show a desktop notification when one starts", as edited
    std::vector<AlertText::Row> rows;
    std::optional<std::uint64_t> rowsVersion; ///< The list `rows` was built from
};

/// What the user asked for this frame.
enum class Action : std::uint8_t
{
    None,
    Save, ///< Store the edited settings (the dialog has closed): apply(), then save
};

/// Fill the controls from the stored @p settings and ask for the dialog to open on the next frame. Only the alerts'
/// fields are read.
void requestOpen(State& state, const UserSettings& settings);

/// Write the edited alerts, each number brought inside its range, and the notification box into @p settings. Nothing
/// else in @p settings is touched, so what Settings saved stays as it is. @return Whether anything changed.
[[nodiscard]] bool apply(const State& state, UserSettings& settings);

/// Draws the dialog while it is open. Save closes it and returns Action::Save; Cancel, Escape and a close request close
/// it, keeping nothing of the edits.
[[nodiscard]] Action render(State& state, const Domain::AlertPublication& alerts);

} // namespace App::AlertsDialog
