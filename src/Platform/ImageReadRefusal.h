// SPDX-FileCopyrightText: 2026 Matt Gradwohl
// SPDX-License-Identifier: MIT

#pragma once

#include <cstdint>
#include <optional>

namespace Platform
{

/// What TaskSmack learned about a process that refused it PROCESS_VM_READ (#4022).
struct ReadRefusalEvidence
{
    /// Its token, where TaskSmack could read it: whether it shows another account or a higher integrity level than
    /// TaskSmack's. Empty when the token was hidden, as Windows hides a service's, the system's and another user's
    /// from a standard session.
    std::optional<bool> tokenShowsPrivilege;
    /// Its session and TaskSmack's, where they could be read.
    std::optional<std::uint32_t> theirSession;
    std::optional<std::uint32_t> ourSession;
};

/// Whether Windows, not the process itself, refused the read, so its image is checked as its file with a note rather
/// than left unconfirmed (#4022). A process owns its DACL and its token and can deny either, so:
/// - a readable token decides: another account or more privilege is Windows' refusal; the same account at the same or a
///   lower level refused it itself;
/// - a hidden token counts only when the process is in another session than TaskSmack's (a service's session 0,
///   another user's): a same-session process that hides its token and its memory stays unconfirmed. A same-user
///   process in another session needs that user's password to start (a scheduled task, a remote logon).
[[nodiscard]] constexpr bool readRefusedByPrivilege(const ReadRefusalEvidence& evidence) noexcept
{
    if (evidence.tokenShowsPrivilege.has_value())
    {
        return *evidence.tokenShowsPrivilege;
    }
    return evidence.theirSession.has_value() && evidence.ourSession.has_value() && *evidence.theirSession != *evidence.ourSession;
}

} // namespace Platform
