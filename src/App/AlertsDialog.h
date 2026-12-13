#pragma once

// This session's alerts (#3078), newest first: what each was set to, its highest reading, and when it started and
// ended. Opened from the status bar's alerts button. Draws Domain::AlertMonitor's published list; it samples nothing.

#include "App/AlertText.h"
#include "Domain/AlertMonitor.h"

#include <cstdint>
#include <optional>
#include <vector>

namespace App::AlertsDialog
{

inline constexpr const char* POPUP_ID = "Alerts###AlertsDialog";
inline constexpr const char* CLOSE_LABEL = "Close";
/// What the dialog says with nothing to list.
inline constexpr const char* EMPTY_TEXT = "No alerts this session. Turn them on in Settings, under Alerts.";

/// What the dialog keeps between frames.
struct State
{
    bool openRequested = false;  ///< Set to open it on the next frame; cleared when it opens
    bool closeRequested = false; ///< Set to close it on the next frame (a CloseDialogEvent); cleared either way
    std::vector<AlertText::Row> rows;
    std::optional<std::uint64_t> rowsVersion; ///< The list `rows` was built from
};

/// Draws the dialog while it is open. Close and Escape close it.
void render(State& state, const Domain::AlertPublication& alerts);

} // namespace App::AlertsDialog
