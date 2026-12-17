#pragma once

// "Also remove my TaskSmack settings and themes" (#4115): the uninstaller starts TaskSmack.exe with REMOVE_SETTINGS_ARGUMENT
// before it deletes it, and TaskSmack removes what it keeps for this account, then exits. Elevated, in a folder any
// program running as the user can change, so nothing is deleted by path: each folder is held open and checked through
// its handle, and each file is opened relative to it, never through a link, and deleted through that handle
// (HandleRelativeFile.h). A junction planted there can't turn it on another folder.

#ifdef _WIN32

#include "Platform/SessionAccount.h"
#include "Platform/Windows/ElevatedRestart.h"

#include <expected>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace Platform::Windows::SettingsRemoval
{

/// The one argument that asks for it; cmake/CPackProjectConfig.cmake.in passes the same text.
inline constexpr std::string_view REMOVE_SETTINGS_ARGUMENT = "--remove-settings";

/// Where TaskSmack keeps what it keeps.
struct Folders
{
    std::filesystem::path roaming;                    ///< FOLDERID_RoamingAppData: TaskSmack\ in it has the settings and themes
    std::filesystem::path profile;                    ///< This account's own profile, which roaming and temp must be in
    std::optional<std::filesystem::path> temp;        ///< The temp folder, which has a Standard session's log
    std::optional<std::filesystem::path> programData; ///< %ProgramData%: TaskSmack\Logs in it has an elevated session's log
};

/// Removes config.toml, its unfinished copies, the themes folder's .toml files and tasksmack.lock from the TaskSmack
/// folder in @p folders' roaming one, then that folder and themes if they are empty: anything else in them is the user's, and
/// is kept. Then the debug logs, where they can be; one that stays is no failure. No settings folder is a success.
/// Nothing is removed, and the error says why, when the folder isn't a plain one in the profile that this account or an
/// administrator owns (@p ownerAcceptable), or themes is a link, or a running TaskSmack holds the lock.
[[nodiscard]] std::expected<void, std::string>
removeSettings(const Folders& folders,
               ElevatedRestart::OwnerAcceptableFn ownerAcceptable = &ElevatedRestart::ownerIsOwnAccountOrAdministrators);

/// Deletes the uninstall mark (#3276), a value of @p keyPath under @p root, then that key if nothing else is in it. The
/// user can change these keys and this runs elevated, so each one on the way is opened as itself, never the key a
/// registry link names, and the value and the key are deleted through that handle. A link, or a key that can't be
/// opened, leaves everything: a mark that stays does no harm.
void removeUninstallMark(HKEY root, std::wstring_view keyPath);

/// Whether this process runs as another account than the session's signed-in user: readSessionAccount() (#3671), or a
/// test's fake.
using SessionAccountFn = SessionAccount (*)();

/// The real one: readSessionAccount() with its real calls.
[[nodiscard]] SessionAccount readThisSessionAccount();

/// removeSettings() for the account this process runs as, then its uninstall mark: there is nothing left to forget.
/// Refused, before anything is read or deleted, when that account isn't the session's signed-in user (#5221): a user
/// who elevates the uninstaller with an administrator's password runs it as that administrator, whose settings the
/// user never asked to remove, and whose profile isn't where the user's settings are.
[[nodiscard]] std::expected<void, std::string> removeThisAccountsSettings(SessionAccountFn sessionAccount = &readThisSessionAccount);

/// Whether the command line @p arguments, the program's path first, is REMOVE_SETTINGS_ARGUMENT and nothing else.
[[nodiscard]] bool isRequested(std::span<const std::string> arguments) noexcept;

} // namespace Platform::Windows::SettingsRemoval

#endif // _WIN32
