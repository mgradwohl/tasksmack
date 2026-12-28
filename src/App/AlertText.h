#pragma once

// The alerts' words (#3078): the list's rows and the status bar's button, from Domain::AlertMonitor's publication.
// Pure (no ImGui calls), so all of it is unit-tested; AlertsDialog and StatusBarView draw it.

#include "Domain/AlertMonitor.h"

#include <string>
#include <vector>

namespace App::AlertText
{

/// What an alert watches: "CPU", "Memory", "CPU temperature", "One process's CPU".
[[nodiscard]] const char* kindName(Domain::AlertKind kind) noexcept;

/// The unit after a threshold: "%", "°C" or, for one process, "% of one core" (#5302).
[[nodiscard]] const char* kindUnit(Domain::AlertKind kind) noexcept;

/// Why an alert of @p kind can't start on this machine, under its row in the Alerts dialog (#5296).
[[nodiscard]] const char* unreadableNote(Domain::AlertKind kind) noexcept;

/// "CPU at or over 90% for 1m"; a process's: "make (4242): CPU at or over 90% of one core for 1m". Always valid UTF-8.
[[nodiscard]] std::string whatText(const Domain::AlertRecord& record);

/// An alert's highest reading with its unit: "97%", "91°C".
[[nodiscard]] std::string highestText(const Domain::AlertRecord& record);

/// One line of the list.
struct Row
{
    std::string what;    ///< "CPU at or over 90% for 1m"; a process's: "make (4242): CPU at or over 90% of one core for 1m"
    std::string highest; ///< "97.2%"
    std::string started;
    std::string ended; ///< When it ended, "Process exited" with it for one that did, or "Now" while it lasts
    bool active = false;
};

/// The list, newest first.
[[nodiscard]] std::vector<Row> rows(const Domain::AlertPublication& alerts);

/// The status bar button's ID: its label ends in this, so it stays one button whatever it says.
inline constexpr const char* STATUS_ID = "###Alerts";

/// The status bar button's label: "CPU alert" or "3 alerts" while any lasts, "2 past alerts" once all have ended, and
/// empty when there has been none.
[[nodiscard]] std::string statusLabel(const Domain::AlertPublication& alerts);

} // namespace App::AlertText
