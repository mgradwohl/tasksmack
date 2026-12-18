#include "WindowsSettingsRemoval.h"

#ifdef _WIN32

#include "Platform/SessionAccount.h"
#include "Platform/Windows/ElevatedRestart.h"
#include "Platform/Windows/HandleRelativeFile.h"
#include "Platform/Windows/OrdinalCase.h"
#include "Platform/Windows/WinString.h"
#include "Platform/Windows/WindowsHandles.h"
#include "Platform/Windows/WindowsSessionAccount.h"
#include "Platform/Windows/WindowsStartAtLogin.h"

#include <array>
#include <cstddef>
#include <cstring>
#include <expected>
#include <filesystem>
#include <format>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

// clang-format off
#include <shlobj.h> // FOLDERID_RoamingAppData
// clang-format on

namespace Platform::Windows::SettingsRemoval
{

namespace
{

constexpr std::wstring_view SETTINGS_FOLDER = L"TaskSmack";
constexpr std::wstring_view THEMES_FOLDER = L"themes";
constexpr std::wstring_view CONFIG_FILE = L"config.toml";
constexpr std::wstring_view LOCK_FILE = L"tasksmack.lock";
constexpr std::wstring_view LOG_FILE = L"tasksmack-debug.log";
/// ntstatus.h's STATUS_SHARING_VIOLATION: another process holds the file without sharing what is asked.
constexpr auto NT_SHARING_VIOLATION = static_cast<NTSTATUS>(0xC0000043L);

/// @p name is "<prefix>...<suffix>", ignoring case as NTFS does.
[[nodiscard]] bool isNamed(std::wstring_view name, std::wstring_view prefix, std::wstring_view suffix) noexcept
{
    return name.size() > prefix.size() + suffix.size() && equalsOrdinalIgnoreCase(name.substr(0, prefix.size()), prefix) &&
           equalsOrdinalIgnoreCase(name.substr(name.size() - suffix.size()), suffix);
}

/// Folder @p name in the held @p parent, opened to be listed and, once empty, deleted, and held: no one else can rename
/// or delete it meanwhile. A link is refused. No value in the result means the folder isn't there.
[[nodiscard]] std::expected<std::optional<UniqueHandle>, std::string> holdFolder(HANDLE parent, std::wstring_view name)
{
    constexpr ACCESS_MASK ACCESS = DELETE | READ_CONTROL | FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES | SYNCHRONIZE;
    auto opened = openRelative(parent, name, {.access = ACCESS});
    if (!opened.has_value())
    {
        if (isNotFound(opened.error()))
        {
            return std::nullopt;
        }
        return std::unexpected(std::format("{} can't be opened: {}", WinString::wideToUtf8(name), ntStatusText(opened.error())));
    }
    if (isPlainFolder(opened->handle.get()) != std::optional<bool>{true})
    {
        return std::unexpected(std::format("{} is a link, or no folder", WinString::wideToUtf8(name)));
    }
    return std::optional<UniqueHandle>{std::move(opened->handle)};
}

/// The names of the files, not folders, in the held @p folder.
[[nodiscard]] std::expected<std::vector<std::wstring>, std::string> filesIn(HANDLE folder)
{
    std::vector<std::wstring> names;
    alignas(FILE_ID_BOTH_DIR_INFO) std::array<std::byte, std::size_t{16} * 1024> buffer{};
    while (GetFileInformationByHandleEx(folder, FileIdBothDirectoryInfo, buffer.data(), static_cast<DWORD>(buffer.size())) != FALSE)
    {
        std::span<const std::byte> rest(buffer);
        while (rest.size() >= sizeof(FILE_ID_BOTH_DIR_INFO))
        {
            FILE_ID_BOTH_DIR_INFO entry{};
            std::memcpy(&entry, rest.data(), sizeof(entry));
            constexpr std::size_t NAME = offsetof(FILE_ID_BOTH_DIR_INFO, FileName);
            if ((entry.FileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0 && entry.FileNameLength <= rest.size() - NAME)
            {
                std::wstring name(entry.FileNameLength / sizeof(wchar_t), L'\0');
                std::memcpy(name.data(), rest.subspan(NAME).data(), name.size() * sizeof(wchar_t));
                names.push_back(std::move(name));
            }
            if (entry.NextEntryOffset == 0 || entry.NextEntryOffset > rest.size())
            {
                break;
            }
            rest = rest.subspan(entry.NextEntryOffset);
        }
    }
    if (const DWORD error = GetLastError(); error != ERROR_NO_MORE_FILES)
    {
        return std::unexpected(std::format("its files can't be listed: {}", WinString::win32ErrorText(error)));
    }
    return names;
}

/// The file @p name in the held @p folder, opened to be deleted: itself, never what a link names. An empty handle when
/// it isn't there.
[[nodiscard]] std::expected<UniqueHandle, std::string> openToDelete(HANDLE folder, std::wstring_view name)
{
    auto file = openRelative(
        folder, name, {.access = DELETE, .share = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, .kind = EntryKind::File});
    if (file.has_value())
    {
        return std::move(file->handle);
    }
    if (isNotFound(file.error()))
    {
        return UniqueHandle{};
    }
    return std::unexpected(file.error() == NT_SHARING_VIOLATION
                               ? std::format("{} is open in another program", WinString::wideToUtf8(name))
                               : std::format("{} can't be deleted: {}", WinString::wideToUtf8(name), ntStatusText(file.error())));
}

/// The log in the held @p folder goes when it can: it has no settings in it, so one that stays is no failure.
void deleteLog(HANDLE folder)
{
    if (const auto log = openToDelete(folder, LOG_FILE); log.has_value() && *log)
    {
        static_cast<void>(deleteThroughHandle(log->get()));
    }
}

/// Whether the held @p folder is a plain folder, no link, and really is in @p profile.
[[nodiscard]] bool isInProfile(HANDLE folder, const std::filesystem::path& profile)
{
    const std::optional<std::wstring> held = finalPathOf(folder);
    return isPlainFolder(folder) == std::optional<bool>{true} && held.has_value() && ElevatedRestart::pathIsInside(*held, profile);
}

/// A Standard session's log, in the temp folder. One that can't be deleted stays: it has no settings in it.
void removeTempLog(const Folders& folders)
{
    if (!folders.temp.has_value())
    {
        return;
    }
    if (const auto temp = openFolderByPath(*folders.temp); temp.has_value() && isInProfile(temp->get(), folders.profile))
    {
        deleteLog(temp->get());
    }
}

/// An elevated session's log, in %ProgramData%\TaskSmack\Logs, and those folders once they are empty (dumps are kept):
/// only where an administrator or the system owns them, as TaskSmack makes them.
void removeElevatedLog(const Folders& folders)
{
    if (!folders.programData.has_value())
    {
        return;
    }
    const auto programData = openFolderByPath(*folders.programData);
    if (!programData.has_value() || isPlainFolder(programData->get()) != std::optional<bool>{true})
    {
        return;
    }
    const auto held = [](HANDLE parent, std::wstring_view name) -> std::optional<UniqueHandle>
    {
        auto folder = holdFolder(parent, name);
        if (!folder.has_value() || !folder->has_value() ||
            ownerIsSystemOrAdministratorsOrTrustedInstaller((*folder)->get()) != std::optional<bool>{true})
        {
            return std::nullopt;
        }
        return std::move(*folder);
    };
    const auto taskSmack = held(programData->get(), SETTINGS_FOLDER);
    if (!taskSmack.has_value())
    {
        return;
    }
    if (const auto logs = held(taskSmack->get(), L"Logs"); logs.has_value())
    {
        deleteLog(logs->get());
        static_cast<void>(deleteThroughHandle(logs->get())); // refused while it holds anything
    }
    static_cast<void>(deleteThroughHandle(taskSmack->get()));
}

/// The held settings folder emptied of what TaskSmack makes there.
[[nodiscard]] std::expected<void, std::string> emptySettingsFolder(HANDLE folder)
{
    // The lock first: a running TaskSmack holds it without sharing its deletion, and would save its settings again as it
    // closes. (One that starts while this runs isn't kept out: it starts without the lock, and may save a new file.)
    const auto lock = openRelative(folder, LOCK_FILE, {.access = DELETE, .kind = EntryKind::File});
    if (!lock.has_value() && !isNotFound(lock.error()))
    {
        return std::unexpected(lock.error() == NT_SHARING_VIOLATION
                                   ? std::string("TaskSmack is running")
                                   : std::format("its lock file can't be opened: {}", ntStatusText(lock.error())));
    }
    // Everything is opened to be deleted before anything is, so a refusal, a file another program has open included,
    // leaves everything as it was.
    std::vector<UniqueHandle> toDelete;
    const auto open = [&toDelete](HANDLE in, const auto& ours) -> std::expected<void, std::string>
    {
        const auto files = filesIn(in);
        if (!files.has_value())
        {
            return std::unexpected(files.error());
        }
        for (const std::wstring& name : *files)
        {
            if (!ours(std::wstring_view(name)))
            {
                continue;
            }
            auto file = openToDelete(in, name);
            if (!file.has_value())
            {
                return std::unexpected(file.error());
            }
            if (*file)
            {
                toDelete.push_back(std::move(*file));
            }
        }
        return {};
    };
    const auto themes = holdFolder(folder, THEMES_FOLDER);
    if (!themes.has_value())
    {
        return std::unexpected(themes.error());
    }
    const bool hasThemes = themes->has_value();
    if (hasThemes)
    {
        if (auto opened = open((*themes)->get(), [](std::wstring_view name) { return isNamed(name, L"", L".toml"); }); !opened.has_value())
        {
            return opened;
        }
    }
    const auto isSettings = [](std::wstring_view name)
    {
        return equalsOrdinalIgnoreCase(name, CONFIG_FILE) || isNamed(name, L".tasksmack-config.", L".tmp");
    };
    if (auto opened = open(folder, isSettings); !opened.has_value())
    {
        return opened;
    }

    bool allDeleted = true;
    for (UniqueHandle& file : toDelete)
    {
        allDeleted = deleteThroughHandle(file.get()) && allDeleted;
        file.reset(); // gone once its handle closes, so the folder can be empty below
    }
    if (!allDeleted)
    {
        return std::unexpected(std::string("Windows refused to delete some of the files; the others are gone"));
    }
    if (hasThemes)
    {
        static_cast<void>(deleteThroughHandle((*themes)->get())); // refused while it holds anything: the user's own
    }
    if (lock.has_value())
    {
        static_cast<void>(deleteThroughHandle(lock->handle.get())); // empty: nothing is lost if it stays
    }
    return {};
}

[[nodiscard]] std::expected<void, std::string> removeSettingsFolder(const Folders& folders,
                                                                    ElevatedRestart::OwnerAcceptableFn ownerAcceptable)
{
    const auto roaming = openFolderByPath(folders.roaming);
    if (!roaming.has_value())
    {
        return std::unexpected(std::format("the account's application data folder can't be opened: {}", roaming.error()));
    }
    // Where the path says, with no link on the way, and in the profile.
    const std::optional<std::wstring> held = finalPathOf(roaming->get());
    if (!held.has_value() || !samePathText(*held, folders.roaming.native()) || !isInProfile(roaming->get(), folders.profile))
    {
        return std::unexpected("the account's application data folder isn't a plain folder in its profile");
    }
    const auto heldFolder = holdFolder(roaming->get(), SETTINGS_FOLDER);
    if (!heldFolder.has_value())
    {
        return std::unexpected(heldFolder.error());
    }
    if (!heldFolder->has_value())
    {
        return {}; // nothing to remove
    }
    const UniqueHandle& folder = **heldFolder;
    if (ownerAcceptable(folder.get()) != std::optional<bool>{true})
    {
        return std::unexpected("another account owns the settings folder");
    }
    if (auto emptied = emptySettingsFolder(folder.get()); !emptied.has_value())
    {
        return emptied;
    }
    static_cast<void>(deleteThroughHandle(folder.get())); // refused while it holds anything: the user's own
    return {};
}

/// @p name in @p parent, opened as itself; empty when it isn't there, can't be opened or is a registry link.
[[nodiscard]] UniqueRegistryKey openPlainKey(HKEY parent, const std::wstring& name, REGSAM access)
{
    UniqueRegistryKey key;
    if (RegOpenKeyExW(parent, name.c_str(), REG_OPTION_OPEN_LINK, access | KEY_QUERY_VALUE, key.put()) != ERROR_SUCCESS)
    {
        return {};
    }
    // A link is a key with this one value, and Windows lets no other key have it.
    if (RegQueryValueExW(key.get(), L"SymbolicLinkValue", nullptr, nullptr, nullptr, nullptr) != ERROR_FILE_NOT_FOUND)
    {
        return {};
    }
    return key;
}

} // namespace

void removeUninstallMark(HKEY root, std::wstring_view keyPath)
{
    UniqueRegistryKey held;
    while (!keyPath.empty())
    {
        const std::size_t separator = keyPath.find(L'\\');
        const bool last = separator == std::wstring_view::npos;
        UniqueRegistryKey next =
            openPlainKey(held ? held.get() : root, std::wstring(keyPath.substr(0, separator)), last ? KEY_SET_VALUE | DELETE : 0);
        if (!next)
        {
            return;
        }
        held = std::move(next);
        keyPath = last ? std::wstring_view{} : keyPath.substr(separator + 1);
    }
    if (!held)
    {
        return;
    }
    RegDeleteValueW(held.get(), UNINSTALL_MARK_VALUE);
    DWORD keys = 0;
    DWORD values = 0;
    if (RegQueryInfoKeyW(held.get(), nullptr, nullptr, nullptr, &keys, nullptr, nullptr, &values, nullptr, nullptr, nullptr, nullptr) ==
            ERROR_SUCCESS &&
        keys == 0 && values == 0)
    {
        RegDeleteKeyExW(held.get(), L"", 0, 0); // an empty name is the held key itself
    }
}

std::expected<void, std::string> removeSettings(const Folders& folders, ElevatedRestart::OwnerAcceptableFn ownerAcceptable)
{
    auto removed = removeSettingsFolder(folders, ownerAcceptable);
    if (removed.has_value())
    {
        removeTempLog(folders);
        removeElevatedLog(folders);
    }
    return removed;
}

SessionAccount readThisSessionAccount()
{
    return readSessionAccount();
}

std::expected<void, std::string> removeThisAccountsSettings(SessionAccountFn sessionAccount)
{
    if (const SessionAccount account = sessionAccount(); account.otherAccount)
    {
        return std::unexpected(std::format("the uninstaller runs as {}, not as the signed-in user, so it would remove {}'s settings "
                                           "instead of yours. Nothing was removed",
                                           account.account,
                                           account.account));
    }
    const auto roaming = ElevatedRestart::knownFolder(FOLDERID_RoamingAppData);
    auto profile = ElevatedRestart::currentUserProfileDirectory();
    if (!roaming.has_value() || !profile.has_value())
    {
        return std::unexpected("the account's profile or application data folder isn't known");
    }
    std::error_code error;
    const std::filesystem::path temp = std::filesystem::temp_directory_path(error);
    auto removed = removeSettings({
        .roaming = *roaming,
        .profile = std::move(*profile),
        .temp = error ? std::nullopt : std::optional(temp),
        .programData = ElevatedRestart::knownFolder(FOLDERID_ProgramData),
    });
    if (removed.has_value())
    {
        removeUninstallMark(HKEY_CURRENT_USER, UNINSTALL_MARK_KEY);
    }
    return removed;
}

bool isRequested(std::span<const std::string> arguments) noexcept
{
    return arguments.size() == 2 && arguments[1] == REMOVE_SETTINGS_ARGUMENT;
}

} // namespace Platform::Windows::SettingsRemoval

#endif // _WIN32
