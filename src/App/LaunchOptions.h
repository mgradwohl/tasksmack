#pragma once

// TaskSmack's command-line arguments (#3093, part 2): --minimized, which the sign-in entry passes
// (Domain::StartAtLogin::runCommand()), starts it minimized without taking the focus. Anything else is
// ignored, and listed for the log. Header-only and pure, so main.cpp's parsing is tested on every host.
//
// Started in place of Task Manager (#3072), Windows passes taskmgr.exe's path as the first argument and
// Task Manager's own arguments after it (TaskManagerLaunch.h). Those are Task Manager's, not TaskSmack's:
// the start is marked asTaskManager and none of them is read as TaskSmack's, or listed as ignored.
//
// Restarted as administrator (#2728, Platform/IElevatedRestart.h), TaskSmack is given "--handoff <PID> <start
// ticks> --config-dir <directory>": the Standard TaskSmack to wait for, its creation time, and the launching user's
// config directory. The directory is taken only with a hand-off, so --config-dir alone is ignored, as is a hand-off
// whose PID or creation time isn't a whole, non-zero number. main.cpp still checks the directory before it uses it
// (Platform::checkHandedOverConfigDir()): the command line is the less-privileged side's. The directory is taken from
// the argument as the OS gave it (#4310): on Windows the wide text CommandLineToArgvW() splits, so a folder whose name
// holds a lone surrogate, which has no UTF-8 form, is handed over exactly, not as its U+FFFD twin.

#include "App/TaskManagerLaunch.h"
#include "Core/Utf8Path.h"
#include "Domain/StartAtLogin.h"
#include "Platform/IElevatedRestart.h"

#include <charconv>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

namespace App
{

/// An elevated restart's hand-off (#2728): all of it or none (#4415), so the config directory can't be held without the
/// process it came from.
struct Handoff
{
    std::uint32_t pid = 0;                          ///< --handoff: the Standard TaskSmack this elevated one replaces
    std::uint64_t startTicks = 0;                   ///< --handoff's second value: that process's creation time
    std::optional<std::filesystem::path> configDir; ///< --config-dir: the launching user's, exactly
};

/// What the command line asked for.
struct LaunchOptions
{
    std::vector<std::string> ignored; ///< Arguments TaskSmack doesn't take, for the log
    bool minimized = false;           ///< --minimized: start minimized, without taking the focus
    bool asTaskManager = false;       ///< Windows started TaskSmack in place of Task Manager (#3072)
    std::optional<Handoff> handoff;   ///< --handoff (and --config-dir), when TaskSmack was restarted as administrator
};

namespace Detail
{
/// @p text as a whole, non-zero number of type @p Number, nothing else.
template<typename Number> [[nodiscard]] std::optional<Number> parsePositive(const std::string& text) noexcept
{
    Number value = 0;
    const char* const end = std::to_address(text.end());
    const auto [last, error] = std::from_chars(std::to_address(text.begin()), end, value);
    if (error != std::errc{} || last != end || value == 0)
    {
        return std::nullopt;
    }
    return value;
}
} // namespace Detail

/// Reads @p arguments, the program's own path first (argv[0]), which is skipped. @p native is the same arguments as the
/// OS gave them (Windows: the wide text, which may hold a lone surrogate that the UTF-8 text shows as U+FFFD): a value
/// that names a path (--config-dir) is taken from it when it has one per argument (#4310); otherwise from the UTF-8 text.
[[nodiscard]] inline LaunchOptions parseLaunchOptions(std::span<const std::string> arguments,
                                                      std::span<const std::filesystem::path> native = {})
{
    const bool haveNative = native.size() == arguments.size();
    LaunchOptions options;
    const std::span<const std::string> own = arguments.subspan(arguments.empty() ? 0 : 1);
    if (TaskManagerLaunch::isTaskManagerLaunch(own))
    {
        options.asTaskManager = true; // taskmgr.exe and its arguments: none of them is TaskSmack's
        return options;
    }
    std::optional<std::filesystem::path> configDir;
    // Each argument and the values it takes are consumed from the front of what is left; @c index is where it starts
    // in @p arguments (and @p native).
    std::size_t index = arguments.size() - own.size();
    for (std::span<const std::string> rest = own; !rest.empty();)
    {
        const std::string& argument = rest.front();
        std::size_t used = 1;
        if (argument == Domain::StartAtLogin::MINIMIZED_ARGUMENT)
        {
            options.minimized = true;
        }
        else if (argument == Platform::HANDOFF_ARGUMENT && rest.size() >= 3 && Detail::parsePositive<std::uint32_t>(rest[1]).has_value() &&
                 Detail::parsePositive<std::uint64_t>(rest[2]).has_value())
        {
            options.handoff = Handoff{
                .pid = Detail::parsePositive<std::uint32_t>(rest[1]).value_or(0),
                .startTicks = Detail::parsePositive<std::uint64_t>(rest[2]).value_or(0),
                .configDir = std::nullopt,
            };
            used = 3;
        }
        else if (argument == Platform::CONFIG_DIR_ARGUMENT && rest.size() >= 2 && !rest[1].empty())
        {
            configDir = haveNative ? native[index + 1] : Core::utf8ToPath(rest[1]);
            used = 2;
        }
        else
        {
            options.ignored.push_back(argument);
        }
        rest = rest.subspan(used);
        index += used;
    }
    if (configDir.has_value())
    {
        if (options.handoff.has_value())
        {
            options.handoff->configDir = std::move(configDir);
        }
        else
        {
            options.ignored.emplace_back(Platform::CONFIG_DIR_ARGUMENT);
        }
    }
    return options;
}

} // namespace App
