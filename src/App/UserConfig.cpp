#include "UserConfig.h"

#include "App/ConfigFileProblem.h"
#include "App/Panels/ProcessGrouping.h"
#include "App/Panels/ProcessPins.h"
#include "App/Panels/ProcessRowMeter.h"
#include "App/Panels/ProcessTableSettings.h"
#include "App/Panels/RunTaskHistory.h"
#include "App/UserConfigHelpers.h"
#include "Core/ConfigDirOverride.h"
#include "Core/ErrorCodeText.h"
#include "Core/ReadWholeFile.h"
#include "Core/Utf8Path.h"
#include "Core/WindowConstants.h"
#include "Core/WindowGeometry.h"
#include "Domain/AlertMonitor.h"
#include "Domain/Numeric.h"
#include "Domain/SamplingConfig.h"
#include "Domain/UpdateCheck.h"
#include "Domain/VirusTotal.h"
#include "Platform/IHandedOverFolder.h"
#include "Platform/ThreadName.h"
#include "ProcessColumnConfig.h"
#include "UI/ChartAntiAliasing.h"
#include "UI/ChartSmoothing.h"
#include "UI/FontPointSize.h"
#include "UI/InterfaceScale.h"
#include "UI/Theme.h"

#include <spdlog/spdlog.h>
#include <toml++/toml.hpp>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <format>
#include <locale>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

#ifdef _WIN32
// clang-format off
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include "Platform/Windows/WindowsPathProvider.h"

#include <fstream>
#include <ios>
// clang-format on
#else
#include "App/NewFileOwner.h"
#include "Platform/ConfigDirectory.h"
#include "Platform/Linux/PosixGuards.h"
#include "Platform/Linux/SessionUser.h"
#include "Platform/Linux/UserNameLookup.h"
#include "Platform/Linux/UserPermissionsOnly.h"

#include <array>
#include <cerrno>
#include <functional>
#include <vector>

#include <fcntl.h>
#include <pwd.h>
#include <stdio.h> // NOLINT(modernize-deprecated-headers) - renameat is POSIX, declared only in stdio.h (#4542)
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#if defined(__linux__) && __has_include(<sys/xattr.h>)
#include <sys/xattr.h>
#endif
#endif

namespace App
{

namespace
{

// NOLINTNEXTLINE(bugprone-exception-escape) - spdlog catches its own formatting and sink errors inside log()
[[nodiscard]] ProcessColumn processColumnFromIndex(const std::size_t index) noexcept
{
    const auto count = std::to_underlying(ProcessColumn::Count);
    if (index >= static_cast<std::size_t>(count))
    {
        spdlog::warn("processColumnFromIndex: index {} out of range [0, {})", index, count);
        return static_cast<ProcessColumn>(0);
    }
    return static_cast<ProcessColumn>(index);
}

/// The top-level key that records the config file's format (CONFIG_FORMAT_VERSION, #1376).
constexpr std::string_view CONFIG_VERSION_KEY = "config_version";

/// The format version of a parsed config file. A file without the key -- or with a value that is not
/// an integer -- predates it and is version 1.
[[nodiscard]] std::int64_t configVersionOf(const toml::table& config)
{
    return config[CONFIG_VERSION_KEY].value<std::int64_t>().value_or(1);
}

/// Brings the [process_columns] section of a version 1 document (one that lists every column) to the
/// sparse format before save() merges into it (#1376): a column whose value equals its default
/// (ProcessColumnSettings::isLegacyChoice()) and that `mine` does not list as chosen is dropped, the
/// same rule readSettings() migrates by. Values that are not booleans, and keys that are not column
/// keys, are left alone. A document already in the sparse format is not touched.
void migrateLegacyProcessColumns(toml::table& document, const toml::table& mine)
{
    if (configVersionOf(document) >= CONFIG_FORMAT_VERSION)
    {
        return;
    }
    auto* columns = document.get_as<toml::table>("process_columns");
    if (columns == nullptr)
    {
        return;
    }
    const auto* chosen = mine.get_as<toml::table>("process_columns");
    for (const auto col : allProcessColumns())
    {
        const std::string_view key = getColumnInfo(col).configKey;
        if (chosen != nullptr && chosen->contains(key))
        {
            continue;
        }
        if (const auto saved = (*columns)[key].value<bool>(); saved.has_value() && !ProcessColumnSettings::isLegacyChoice(col, *saved))
        {
            columns->erase(key);
        }
    }
}

/// The named font size of a config.toml from before point sizes (#3375), `[font] size = "large"`, as `[font]
/// point_size = 10`, unless the file has a point size already that reads as a number (which then wins, as it does on
/// load: readSettings()). The name goes either way, so the file doesn't keep a setting nothing reads. Read from the
/// file as it is now, so a named size edited in while TaskSmack ran is kept too; an unknown name is just dropped, and
/// reads as the default, as on load. A point size that isn't a number (a hand edit, `point_size = "big"`) is ignored
/// on load, so it is replaced: by the name's size, or else by @p sessionPoints, the size this session has; kept, it
/// would lose the name's size on the next load once the name is gone. Runs after the owned keys are merged in: a size
/// changed in this session is written as a point size by then.
void migrateLegacyFontSize(toml::table& document, int sessionPoints)
{
    auto* font = document.get_as<toml::table>("font");
    if (font == nullptr || !font->contains("size"))
    {
        return;
    }
    if (!(*font)["point_size"].value<double>().has_value())
    {
        const auto name = (*font)["size"].value<std::string>();
        if (const std::optional<int> named = name.has_value() ? UI::legacyFontSizePoints(*name) : std::nullopt)
        {
            font->insert_or_assign("point_size", *named);
        }
        else if (font->contains("point_size"))
        {
            font->insert_or_assign("point_size", UI::clampFontPointSize(sessionPoints));
        }
    }
    font->erase("size");
}

constexpr int WINDOW_POS_ABS_MAX = 100'000;

/// The longest [windows] start_at_sign_in_seen_by read (#3276): a version and a commit, with room to spare.
constexpr std::size_t MAX_BUILD_TEXT_BYTES = 256;

[[nodiscard]] bool isSaneWindowPositionComponent(int value)
{
    return std::abs(value) <= WINDOW_POS_ABS_MAX;
}

// Helper functions moved to a testable header: App/UserConfigHelpers.h

#ifndef _WIN32
/// Read an environment variable as a string.
/// @param name The environment variable name (must be null-terminated for std::getenv)
/// @return The value if set and non-empty, or std::nullopt otherwise
/// Note: std::getenv requires const char*; using std::string_view would add no value.
[[nodiscard]] auto readEnvVarString(const char* name) -> std::optional<std::string>
{
    // NOLINT(concurrency-mt-unsafe): std::getenv is not thread-safe, but this function
    // is only called during single-threaded initialization (UserConfig constructor).
    const char* value = std::getenv(name); // NOLINT(concurrency-mt-unsafe)
    if (value == nullptr || value[0] == '\0')
    {
        return std::nullopt;
    }
    return std::string(value);
}

/// This user's home directory from the passwd entry, for when $HOME is unset: the effective uid's (root's in a root
/// session, whatever the real uid, the #4182 review). The same lookup as LinuxPathProvider, whose buffer grows on ERANGE
/// (#4270): a fixed 1 KiB one failed on a large LDAP or SSSD entry, so config.toml and the lock fell back to the working
/// directory while the themes went to ~/.config.
[[nodiscard]] auto passwdHomeDirectory() -> std::optional<std::filesystem::path>
{
    return Platform::lookUpHomeDirectory(::geteuid(), ::getpwuid_r)
        .transform([](const std::string& home) { return std::filesystem::path(home); });
}
#endif

/// An alert's name in [alerts] (#3078): "<name>" is its switch, "<name>_threshold" and "<name>_seconds" the rest.
[[nodiscard]] constexpr std::string_view alertConfigName(Domain::AlertKind kind) noexcept
{
    switch (kind)
    {
    case Domain::AlertKind::Cpu:
        return "cpu";
    case Domain::AlertKind::Memory:
        return "memory";
    case Domain::AlertKind::CpuTemperature:
        return "cpu_temperature";
    case Domain::AlertKind::ProcessCpu:
        return "process_cpu";
    case Domain::AlertKind::Count:
        break;
    }
    return {};
}

/// The key of an alert's threshold. One process's has its own name: process_cpu_threshold was a share of the whole
/// machine in development builds before v0.12.0, so it is not read, and the alert takes the new default (#5302).
[[nodiscard]] std::string alertThresholdKey(Domain::AlertKind kind)
{
    return kind == Domain::AlertKind::ProcessCpu ? "process_cpu_core_threshold" : std::string(alertConfigName(kind)) + "_threshold";
}

void readAlerts(const toml::table& config, Domain::AlertSettings& alerts)
{
    for (std::size_t index = 0; index < Domain::ALERT_KIND_COUNT; ++index)
    {
        const auto kind = static_cast<Domain::AlertKind>(index);
        const std::string name(alertConfigName(kind));
        Domain::AlertSetting& alert = alerts[kind];
        if (const auto enabled = config["alerts"][name].value<bool>())
        {
            alert.enabled = *enabled;
        }
        const Domain::AlertThresholdRange range = Domain::alertThresholdRange(kind);
        UserConfigHelpers::loadAndNarrowIntWithClamp(
            config, "alerts", alertThresholdKey(kind), alert.threshold, alert.threshold, range.min, range.max);
        UserConfigHelpers::loadAndNarrowIntWithClamp(config,
                                                     "alerts",
                                                     name + "_seconds",
                                                     alert.holdSeconds,
                                                     alert.holdSeconds,
                                                     Domain::ALERT_HOLD_SECONDS_MIN,
                                                     Domain::ALERT_HOLD_SECONDS_MAX);
    }
}

[[nodiscard]] toml::table alertsTable(const Domain::AlertSettings& alerts, bool notify)
{
    toml::table table{{"notify", notify}};
    for (std::size_t index = 0; index < Domain::ALERT_KIND_COUNT; ++index)
    {
        const auto kind = static_cast<Domain::AlertKind>(index);
        const std::string name(alertConfigName(kind));
        const Domain::AlertSetting& alert = alerts[kind];
        const Domain::AlertThresholdRange range = Domain::alertThresholdRange(kind);
        table.insert(name, alert.enabled);
        table.insert(alertThresholdKey(kind), std::clamp(alert.threshold, range.min, range.max));
        table.insert(name + "_seconds", std::clamp(alert.holdSeconds, Domain::ALERT_HOLD_SECONDS_MIN, Domain::ALERT_HOLD_SECONDS_MAX));
    }
    return table;
}

/// Reads every setting present in `config` into `settings`; keys that are absent leave the
/// existing value alone.
void readSettings(const toml::table& config, UserSettings& settings)
{
    readAlerts(config, settings.alerts);
    settings.alertNotifications = config["alerts"]["notify"].value<bool>().value_or(settings.alertNotifications);

    // Sampling / refresh interval
    UserConfigHelpers::loadAndNarrowInt64(config,
                                          "sampling",
                                          "interval_ms",
                                          settings.refreshIntervalMs,
                                          Domain::Sampling::REFRESH_INTERVAL_DEFAULT_MS,
                                          [](auto v) { return Domain::Sampling::clampRefreshInterval(v); });

    UserConfigHelpers::loadAndNarrowInt64(config,
                                          "sampling",
                                          "history_max_seconds",
                                          settings.maxHistorySeconds,
                                          Domain::Sampling::HISTORY_SECONDS_DEFAULT,
                                          [](auto v) { return Domain::Sampling::clampHistorySeconds(v); });
    // When the key is missing we intentionally keep the default (300s) set in UserSettings.

    // Socket stats cache TTL (Linux-only, controls how long per-process network stats are cached)
    UserConfigHelpers::loadAndNarrowInt64(config,
                                          "sampling",
                                          "socket_stats_cache_ttl_ms",
                                          settings.socketStatsCacheTtlMs,
                                          Domain::Sampling::SOCKET_STATS_CACHE_TTL_MS_DEFAULT,
                                          [](auto v) { return Domain::Sampling::clampSocketStatsCacheTtlMs(v); });

    // Opt-in per-process UDP counting through an ETW session (Windows, elevated, #1492)
    if (auto val = config["sampling"]["udp_event_trace"].value<bool>())
    {
        settings.udpEventTrace = *val;
    }

    // Metrics calculation parameters
    UserConfigHelpers::loadAndClamp(
        config, "metrics", "max_sane_rate_bps", settings.maxSaneRateBps, [](auto v) { return Domain::Sampling::clampMaxSaneRateBps(v); });

    // UI behavior parameters
    UserConfigHelpers::loadAndClamp(config,
                                    "ui",
                                    "chart_smooth_factor",
                                    settings.chartSmoothFactor,
                                    [](auto v) { return Domain::Sampling::clampChartSmoothFactor(v); });

    UserConfigHelpers::loadAndNarrowInt64(config,
                                          "ui",
                                          "chart_tau_ms_min",
                                          settings.chartTauMsMin,
                                          Domain::Sampling::CHART_TAU_MS_MIN_DEFAULT,
                                          [](auto v) { return Domain::Sampling::clampChartTauMsMin(v); });

    UserConfigHelpers::loadAndNarrowInt64(config,
                                          "ui",
                                          "chart_tau_ms_max",
                                          settings.chartTauMsMax,
                                          Domain::Sampling::CHART_TAU_MS_MAX_DEFAULT,
                                          [](auto v) { return Domain::Sampling::clampChartTauMsMax(v); });

    if (auto val = config["ui"]["chart_anti_aliasing"].value<bool>())
    {
        settings.chartAntiAliasing = *val;
    }

    // Interface scale (#3376): 0 is Auto, and so is anything outside 100-300 (a hand edit), rather than a scale that
    // would make the UI unreadable.
    if (auto val = config["ui"]["interface_scale"].value<std::int64_t>())
    {
        settings.interfaceScalePercent =
            (*val >= UI::INTERFACE_SCALE_MIN_PERCENT && *val <= UI::INTERFACE_SCALE_MAX_PERCENT) ? static_cast<int>(*val) : 0;
    }

    // Theme
    if (auto theme = config["theme"]["id"].value<std::string>())
    {
        settings.themeId = *theme;
    }

    // Font size (#3375): [font] point_size, rounded and clamped to the range when hand-edited. A file from before point
    // sizes has only the named size, [font] size, which reads as the point size it was; an unknown name is the default.
    if (auto points = config["font"]["point_size"].value<double>())
    {
        settings.fontPointSize = UI::fontPointSizeFromConfig(*points);
    }
    else if (auto name = config["font"]["size"].value<std::string>())
    {
        settings.fontPointSize = UI::legacyFontSizePoints(*name).value_or(UI::FONT_POINT_SIZE_DEFAULT);
    }

    // Note: panels visibility is no longer used (removed in favor of tabbed UI)

    // Window state
    UserConfigHelpers::loadAndNarrowIntWithClamp(
        config, "window", "width", settings.windowWidth, 800, Core::WINDOW_MIN_DIMENSION, Core::WINDOW_MAX_DIMENSION);
    UserConfigHelpers::loadAndNarrowIntWithClamp(
        config, "window", "height", settings.windowHeight, 600, Core::WINDOW_MIN_DIMENSION, Core::WINDOW_MAX_DIMENSION);
    // The scale the size was saved at (#1168). A saved size without one predates it and is restored
    // unconverted; an unusable scale is treated the same way.
    if (auto val = config["window"]["scale"].value<double>())
    {
        const auto scale = static_cast<float>(*val);
        settings.windowScale = Core::WindowGeometry::isUsableWindowScale(scale) ? std::optional<float>{scale} : std::nullopt;
    }
    else if (config["window"]["width"] || config["window"]["height"])
    {
        settings.windowScale.reset();
    }
    const auto rawX = config["window"]["x"].value<std::int64_t>();
    const auto rawY = config["window"]["y"].value<std::int64_t>();
    if (rawX.has_value() || rawY.has_value())
    {
        // Both or neither (#4415): one missing, or either out of bounds, reads as no position, so the window
        // opens where it is created. narrowOr()'s 100 stands in for a value beyond int, as it always has.
        const auto sane = [](const std::optional<std::int64_t>& raw) -> std::optional<int>
        {
            if (!raw.has_value())
            {
                return std::nullopt;
            }
            const int value = Domain::Numeric::narrowOr<int>(*raw, 100);
            return isSaneWindowPositionComponent(value) ? std::optional<int>{value} : std::nullopt;
        };
        const std::optional<int> x = sane(rawX);
        const std::optional<int> y = sane(rawY);
        settings.windowPosition =
            x.has_value() && y.has_value() ? std::optional<WindowPosition>{WindowPosition{.x = *x, .y = *y}} : std::nullopt;
    }
    if (auto val = config["window"]["maximized"].value<bool>())
    {
        settings.windowMaximized = *val;
    }
    if (auto val = config["window"]["force_native_decorations_on_wayland"].value<bool>())
    {
        settings.forceNativeWindowDecorationsOnWayland = *val;
    }

    // Privilege notice: suppress startup dialog if user dismissed it permanently
    if (auto val = config["ui"]["show_privilege_notice"].value<bool>())
    {
        settings.showPrivilegeNotice = *val;
    }
    if (auto val = config["ui"]["show_process_icons"].value<bool>())
    {
        settings.showProcessIcons = *val;
    }
    if (auto val = config["ui"]["highlight_new_processes"].value<bool>())
    {
        settings.highlightNewProcesses = *val;
    }
    if (auto val = config["ui"]["cpu_details_expanded"].value<bool>())
    {
        settings.cpuDetailsExpanded = *val;
    }

    // The dump folder (#2001): a path, so no longer than the longest Windows allows (32767 UTF-16
    // units, at most 3 UTF-8 bytes each). Whether it still exists is checked where it is used.
    // Run new task's recent commands (#3065): the strings of the list, as RunTaskHistory takes them in.
    if (const auto* recent = config["run_task"]["recent"].as_array())
    {
        std::vector<std::string> commands;
        for (const auto& node : *recent)
        {
            if (auto command = node.value<std::string>())
            {
                commands.push_back(std::move(*command));
            }
        }
        settings.recentCommands = RunTaskHistory::sanitize(commands);
    }
    // The opt-in update check (#3093): the setting and what the last check found. The texts are capped
    // here and checked where they are used (a version that doesn't parse, or a URL that isn't a release
    // page, shows no notice).
    if (auto val = config["updates"]["check_daily"].value<bool>())
    {
        settings.updates.enabled = *val;
    }
    if (auto val = config["updates"]["last_check"].value<std::int64_t>(); val.has_value() && *val >= 0)
    {
        settings.updates.lastCheckUnixSeconds = *val;
    }
    const auto readUpdateText = [&config](std::string_view key, std::size_t maxBytes, std::string& out)
    {
        if (auto text = config["updates"][key].value<std::string>(); text.has_value() && text->size() <= maxBytes)
        {
            out = std::move(*text);
        }
    };
    readUpdateText("latest_version", Domain::UpdateCheck::MAX_VERSION_TEXT_BYTES, settings.updates.latestVersion);
    readUpdateText("latest_url", Domain::UpdateCheck::MAX_URL_BYTES, settings.updates.latestUrl);
    readUpdateText("dismissed_version", Domain::UpdateCheck::MAX_VERSION_TEXT_BYTES, settings.updates.dismissedVersion);

    // Look up on VirusTotal's key (#3094): kept only when it is one; anything else is left in the file, unused.
    if (auto key = config["virustotal"]["api_key"].value<std::string>(); key.has_value() && Domain::VirusTotal::isApiKey(*key))
    {
        settings.virusTotalApiKey = std::move(*key);
    }
    else if (key.has_value() && !key->empty())
    {
        spdlog::warn("config.toml's [virustotal] api_key isn't a VirusTotal API key (64 hex digits); Look up on VirusTotal is off");
    }

    // What the user turned on that an install can turn off (#3276): Start at sign-in, the build that last saw
    // it, and Replace Task Manager. The build is capped here; it is only compared.
    if (auto val = config["windows"]["start_at_sign_in"].value<bool>())
    {
        settings.startAtSignIn = std::nullopt;
        if (*val)
        {
            std::string seenBy;
            if (auto build = config["windows"]["start_at_sign_in_seen_by"].value<std::string>();
                build.has_value() && build->size() <= MAX_BUILD_TEXT_BYTES)
            {
                seenBy = std::move(*build);
            }
            settings.startAtSignIn = StartAtSignIn{.seenBy = std::move(seenBy)};
        }
    }
    if (auto val = config["windows"]["replace_task_manager"].value<bool>())
    {
        settings.replaceTaskManager = *val;
    }

    if (auto folder = config["dumps"]["folder"].value<std::string>())
    {
        constexpr std::size_t MAX_DUMP_FOLDER_BYTES = std::size_t{32767} * 3U;
        if (folder->size() <= MAX_DUMP_FOLDER_BYTES)
        {
            settings.dumpFolder = std::move(*folder);
        }
    }

    // Process table column layout (widths, order, sort). Length-capped here; its content is
    // filtered where it is used, before ImGui parses it.
    if (auto layout = config["process_table"]["layout"].value<std::string>())
    {
        if (layout->size() <= ProcessTableSettings::MAX_STORED_BYTES)
        {
            settings.processTableLayout = std::move(*layout);
        }
    }
    // Pinned processes (#3061): the strings of the list, filtered as Pins takes them in (empty, over-long,
    // repeated and past ProcessPins::MAX_PINS left out); anything that isn't a string is skipped.
    // Group by (#3068): an unknown value is None.
    if (auto groupBy = config["process_table"]["group_by"].value<std::string>())
    {
        settings.processGroupBy = ProcessGrouping::groupByFromConfig(*groupBy);
    }
    if (const auto* pinned = config["process_table"]["pinned"].as_array())
    {
        std::vector<std::string> names;
        for (const auto& node : *pinned)
        {
            if (auto name = node.value<std::string>())
            {
                names.push_back(std::move(*name));
            }
        }
        settings.pinnedProcesses = ProcessPins::Pins(names).names();
    }

    // Process panel column visibility. Since CONFIG_FORMAT_VERSION 2 the section lists only the
    // columns the user chose (#1376). An older file lists every column, so a value equal to the
    // column's default is taken for one the user never touched and left to follow the defaults,
    // including the capability-aware ones applied when the Processes panel attaches (#1210).
    if (const auto* cols = config["process_columns"].as_table())
    {
        const bool legacyFormat = configVersionOf(config) < CONFIG_FORMAT_VERSION;
        for (std::size_t i = 0; i < std::to_underlying(ProcessColumn::Count); ++i)
        {
            const auto col = processColumnFromIndex(i);
            const auto info = getColumnInfo(col);
            if (const auto* node = cols->get(info.configKey); node != nullptr)
            {
                if (auto val = node->value<bool>(); val.has_value() && (!legacyFormat || ProcessColumnSettings::isLegacyChoice(col, *val)))
                {
                    settings.processColumns.setVisible(col, *val);
                }
            }
        }
        // "pid = false" or "name = false" in the file is not honoured: those columns cannot be hidden
        // (#1209), and the table would otherwise be told to hide them.
        settings.processColumns.keepUnhideableColumnsVisible();
    }

    // Inline meters (#1528): a key per meter column, "off", "bar" or "sparkline" (#1612); the
    // booleans saved before sparklines read as off and bar. One not listed, or not one of those, keeps
    // its default.
    if (const auto* meters = config["process_meters"].as_table())
    {
        for (const ProcessColumn col : ProcessRowMeter::METER_COLUMNS)
        {
            const auto node = (*meters)[getColumnInfo(col).configKey];
            if (const auto legacy = node.value<bool>(); legacy.has_value())
            {
                settings.processMeters.setStyle(col, ProcessRowMeter::styleFromLegacyBool(*legacy));
            }
            else if (const auto key = node.value<std::string>(); key.has_value())
            {
                if (const auto style = ProcessRowMeter::parseStyle(*key); style.has_value())
                {
                    settings.processMeters.setStyle(col, *style);
                }
            }
        }
    }

    // Note: imgui_layout is no longer used (removed in favor of tabbed UI)
}

/// The TOML document for `settings`: every key TaskSmack owns.
/// [process_table]: the layout, and the pinned processes when there are any (#3061).
[[nodiscard]] toml::table processTableTable(const UserSettings& settings)
{
    toml::table table{{"layout", settings.processTableLayout}};
    if (settings.processGroupBy != ProcessGrouping::GroupBy::None)
    {
        table.insert("group_by", std::string(ProcessGrouping::groupByConfigValue(settings.processGroupBy)));
    }
    if (!settings.pinnedProcesses.empty())
    {
        toml::array pinned;
        for (const std::string& name : settings.pinnedProcesses)
        {
            pinned.push_back(name);
        }
        table.insert("pinned", std::move(pinned));
    }
    return table;
}

[[nodiscard]] toml::table buildTable(const UserSettings& settings)
{
    // Build process columns table: only the columns whose visibility the user chose (#1376). The
    // others are left out so they keep following the defaults, which can change -- a new column, or
    // one this system can't fill (#1210) -- and a column the user resets is removed from the file.
    auto processColumnsTable = toml::table{};
    for (std::size_t i = 0; i < std::to_underlying(ProcessColumn::Count); ++i)
    {
        const auto col = processColumnFromIndex(i);
        if (settings.processColumns.isChosen(col))
        {
            processColumnsTable.insert(std::string(getColumnInfo(col).configKey), settings.processColumns.isVisible(col));
        }
    }

    // Inline meters (#1528): every meter column, keyed like [process_columns].
    auto processMetersTable = toml::table{};
    for (const ProcessColumn col : ProcessRowMeter::METER_COLUMNS)
    {
        processMetersTable.insert(std::string(getColumnInfo(col).configKey),
                                  std::string(ProcessRowMeter::styleKey(settings.processMeters.style(col))));
    }

    // Build TOML document
    auto windowTable = toml::table{
        {"width", settings.windowWidth},
        {"height", settings.windowHeight},
        {"maximized", settings.windowMaximized},
        {"force_native_decorations_on_wayland", settings.forceNativeWindowDecorationsOnWayland},
    };

    if (settings.windowPosition.has_value())
    {
        windowTable.insert("x", settings.windowPosition->x);
        windowTable.insert("y", settings.windowPosition->y);
    }
    if (settings.windowScale.has_value())
    {
        windowTable.insert("scale", static_cast<double>(*settings.windowScale));
    }

    toml::table table{
        {
            "sampling",
            toml::table{
                {"interval_ms", Domain::Sampling::clampRefreshInterval(settings.refreshIntervalMs)},
                {"history_max_seconds", Domain::Sampling::clampHistorySeconds(settings.maxHistorySeconds)},
                {"socket_stats_cache_ttl_ms", Domain::Sampling::clampSocketStatsCacheTtlMs(settings.socketStatsCacheTtlMs)},
                {"udp_event_trace", settings.udpEventTrace},
            },
        },
        {
            "metrics",
            toml::table{
                {"max_sane_rate_bps", Domain::Sampling::clampMaxSaneRateBps(settings.maxSaneRateBps)},
            },
        },
        {
            "ui",
            toml::table{
                {"chart_smooth_factor", Domain::Sampling::clampChartSmoothFactor(settings.chartSmoothFactor)},
                {"chart_tau_ms_min", Domain::Sampling::clampChartTauMsMin(settings.chartTauMsMin)},
                {"chart_tau_ms_max", Domain::Sampling::clampChartTauMsMax(settings.chartTauMsMax)},
                {"show_privilege_notice", settings.showPrivilegeNotice},
                {"show_process_icons", settings.showProcessIcons},
                {"highlight_new_processes", settings.highlightNewProcesses},
                {"cpu_details_expanded", settings.cpuDetailsExpanded},
                {"chart_anti_aliasing", settings.chartAntiAliasing},
                {"interface_scale", settings.interfaceScalePercent},
            },
        },
        {"alerts", alertsTable(settings.alerts, settings.alertNotifications)},
        {"theme", toml::table{{"id", settings.themeId}}},
        {"font", toml::table{{"point_size", UI::clampFontPointSize(settings.fontPointSize)}}},
        {"window", windowTable},
        {"process_columns", processColumnsTable},
        {"process_meters", processMetersTable},
        {"process_table", processTableTable(settings)},
        {"dumps", toml::table{{"folder", settings.dumpFolder}}},
        {
            "updates",
            toml::table{
                {"check_daily", settings.updates.enabled},
                {"last_check", settings.updates.lastCheckUnixSeconds},
                {"latest_version", settings.updates.latestVersion},
                {"latest_url", settings.updates.latestUrl},
                {"dismissed_version", settings.updates.dismissedVersion},
            },
        },
    };
    // Only while on (#3276), so a first run's file, and every file on Linux, has no [windows] table.
    auto windowsTable = toml::table{};
    if (settings.startAtSignIn.has_value())
    {
        windowsTable.insert("start_at_sign_in", true);
        if (const std::string& seenBy = settings.startAtSignIn->seenBy; !seenBy.empty())
        {
            windowsTable.insert("start_at_sign_in_seen_by", seenBy);
        }
    }
    if (settings.replaceTaskManager)
    {
        windowsTable.insert("replace_task_manager", true);
    }
    if (!windowsTable.empty())
    {
        table.insert("windows", std::move(windowsTable));
    }
    if (!settings.virusTotalApiKey.empty()) // only while set (#3094)
    {
        table.insert("virustotal", toml::table{{"api_key", settings.virusTotalApiKey}});
    }
    if (!settings.recentCommands.empty()) // only when there are any, so a first run's file is unchanged
    {
        toml::array recent;
        for (const std::string& command : settings.recentCommands)
        {
            recent.push_back(command);
        }
        table.insert("run_task", toml::table{{"recent", std::move(recent)}});
    }
    return table;
}

/// config.toml as a save writes it: @p document (the file as it is, or empty when @p fileExists is false) with
/// @p settings merged over it against @p synced, the settings last read or written, and the header comments.
/// nullopt when it can't be serialised (logged). Shared by a save by path and one into a handed-over folder (#3774).
[[nodiscard]] std::optional<std::string>
renderConfig(toml::table& document, bool fileExists, const UserSettings& settings, const UserSettings& synced)
{
    // Write only what TaskSmack changed since it last read or wrote the file; everything else in
    // the file, including edits made while TaskSmack runs, stays as it is (#1122).
    const toml::table mine = buildTable(settings);
    // A file in the old format, listing every column, is rewritten to list only the chosen ones
    // (#1376), once; the version written below keeps it from being migrated again.
    migrateLegacyProcessColumns(document, mine);
    // A new file gets every setting; an existing one -- even one created or repaired since startup --
    // gets only the keys whose value TaskSmack changed from its baseline.
    UserConfigHelpers::mergeOwnedKeys(document, fileExists ? buildTable(synced) : toml::table{}, mine);
    // A file from before point sizes (#3375) gets the point size its named size meant, and loses the name.
    migrateLegacyFontSize(document, settings.fontPointSize);
    // No chosen column left (all reset, or none ever chosen): no empty [process_columns] header.
    if (const auto* columns = document.get_as<toml::table>("process_columns"); columns != nullptr && columns->empty())
    {
        document.erase("process_columns");
    }
    // A file written by a newer TaskSmack keeps its higher version.
    if (configVersionOf(document) < CONFIG_FORMAT_VERSION)
    {
        document.insert_or_assign(CONFIG_VERSION_KEY, CONFIG_FORMAT_VERSION);
    }
    // Settings TaskSmack wrote once but never applied, and has since dropped (#1123): removed, so
    // the file doesn't keep advertising tuning that does nothing.
    UserConfigHelpers::eraseRetiredKeys(document);

    // Write a temporary file beside it and rename it over the original, so a crash mid-write can't
    // leave the config truncated or empty (#1122). This does not make the new contents durable
    // across a power loss: nothing is synced to disk. Each save gets its own, exclusively created
    // temporary file, so two TaskSmack instances can't write into the same one.
    std::ostringstream text;
    // Classic, not the global locale: config.toml is machine-read, so a decimal-comma or digit-grouping
    // user locale must never reach it (#1648). toml++ also formats its numbers in the classic locale.
    text.imbue(std::locale::classic());
    text << "# TaskSmack user configuration\n";
    text << "# Written by TaskSmack. Keys it doesn't use are kept, but comments in this file are not.\n";
    text << "# Edits made while TaskSmack is running are kept unless TaskSmack changes the same setting.\n";
    text << "# Notes:\n";
    text << "#   [sampling] interval_ms: refresh cadence (100-5000ms); affects all samplers\n";
    text << "#   [sampling] history_max_seconds: timeline history window (10-1800s)\n";
    text << "#   [sampling] socket_stats_cache_ttl_ms: Linux only; per-process network stat cache TTL (0-5000ms)\n";
    text << "#   [sampling] udp_event_trace: count UDP per process (true/false, default false: TCP only): on Windows "
            "through a kernel network event trace when TaskSmack runs as administrator, on Linux through an "
            "eBPF counter in an Administrator session\n";
    text << "#   [alerts] cpu, memory, cpu_temperature, process_cpu: each alert on or off (true/false, default false), with "
            "<name>_threshold (percent; degrees Celsius for the temperature; process_cpu_core_threshold: percent of one core, over 100 for "
            "several) and <name>_seconds, how long it must last; notify: a desktop "
            "notification when one starts (true/false, default true)\n";
    text << "#   [metrics] max_sane_rate_bps: network rate ceiling for process and interface rates "
            "(1e9-1e11 bytes/sec); a higher rate is taken for a bad reading and shown as 0 (an interface's is also "
            "a gap in its chart); read at startup\n";
    text << "#   [ui] chart_smooth_factor: how slowly live values and the bars beside charts follow each sample (0.0-0.95), "
            "as a fraction of the refresh interval; read at startup\n";
    text << "#   [ui] chart_tau_ms_min/max: the shortest (5-100ms) and longest (100-2000ms) that easing may take; read at startup\n";
    text << "#   [ui] show_privilege_notice: show startup dialog when running without elevated privileges (true/false)\n";
    text << "#   [ui] cpu_details_expanded: whether the Overview's CPU Details block is expanded (true/false); its heading "
            "toggles it\n";
    text << "#   [ui] chart_anti_aliasing: smooth chart line/fill edges (true/false); disable for lower CPU/GPU cost "
            "on integrated GPUs\n";
    text << "#   [ui] interface_scale: the size of text and controls in percent (100-300), in place of the display's own "
            "scale; 0 = Auto (the display's). For a display that reports the wrong scale, such as WSLg's 100%\n";
    text << "#   [font] point_size: the size of body text in points (7-32, default 8); headings are 2 points larger. It "
            "replaces the named size of earlier versions, [font] size\n";
    text << "#   [window] width/height/x/y: the window's normal (restored) size and position, kept while it is maximized; "
            "a position off every connected display is ignored at startup\n";
    text << "#   [window] maximized: reopen maximized; Restore returns to width/height/x/y\n";
    text << "#   config_version: the format of this file (written by TaskSmack; don't change it)\n";
    text << "#   [process_columns]: columns you showed (true) or hid (false); a column not listed follows the defaults, "
            "which hide one this system can't fill\n";
    text << "#   [process_meters]: what a column draws behind its value: \"off\", \"bar\" or \"sparkline\" (recent history); "
            "Columns > Show meter\n";
    text << "#   [process_table] layout: saved column widths, order and sort (written by TaskSmack; delete it to reset)\n";
    text << "#   [updates] check_daily: ask GitHub once a day whether a newer TaskSmack release exists (true/false, default "
            "false: nothing is sent); last_check, latest_version, latest_url and dismissed_version are written by TaskSmack\n";
    text << "#   [windows] start_at_sign_in, start_at_sign_in_seen_by, replace_task_manager: written by TaskSmack while "
            "Start at sign-in or Replace Task Manager is on, so an upgrade that removed one can put it back\n";
    text << "#   [virustotal] api_key: your own VirusTotal API key, for Look up on VirusTotal (only an executable's SHA-256 is "
            "sent); while it is set, TaskSmack saves this file readable by you only\n";
    text << "#   Themes: built-in themes in assets/themes. Add custom .toml themes beside this config under a 'themes' folder.\n\n";
    text << document;
    // Stream exceptions are off, so a failed insertion (say, allocation) only sets badbit; its
    // output would be incomplete. Stop before staging anything over the intact config.
    if (!text)
    {
        spdlog::error("Not saving settings: couldn't serialise them");
        return std::nullopt;
    }
    return std::move(text).str();
}

} // namespace

auto UserConfig::get() -> UserConfig&
{
    static UserConfig instance;
    return instance;
}

UserConfig::UserConfig()
{
    m_ConfigPath = getConfigDirectory() / "config.toml";
    spdlog::debug("Config path: {}", Core::pathToUtf8(m_ConfigPath));
}

auto UserConfig::getConfigDirectory() -> std::filesystem::path
{
    // TASKSMACK_CONFIG_DIR (#1596): a test launch's own directory, for config.toml and the lock beside it.
    if (const auto& overrideDir = Core::ConfigDirOverride::active(); overrideDir.has_value())
    {
        return *overrideDir;
    }
#ifdef _WIN32
    // Windows: FOLDERID_RoamingAppData\TaskSmack, from the one function the themes folder comes from too (#4267, #4107):
    // the known folder's buffer freed whether or not the call succeeded, an empty one refused, and the current
    // directory where there is none.
    return Platform::WindowsPathProvider().getUserConfigDir();
#else
    // Linux: XDG_CONFIG_HOME or ~/.config, decided by Platform::ConfigDirectory::configDirectoryFor() (#1891): run as
    // root for a user (sudo, pkexec), that user's (#3580). The working directory is only the last fallback, read with
    // the error_code overload (#4410): started from a folder that has since been removed, the throwing one threw out
    // of UserConfig's constructor and TaskSmack exited, though HOME was fine. An empty path where it can't be read,
    // as LinuxPathProvider has it.
    std::error_code cwdError;
    std::filesystem::path cwd = std::filesystem::current_path(cwdError);
    if (cwdError)
    {
        cwd.clear();
    }
    const UserConfigHelpers::ConfigDirectoryChoice choice = Platform::ConfigDirectory::configDirectoryFor(
        readEnvVarString("XDG_CONFIG_HOME"),
        readEnvVarString("HOME"),
        passwdHomeDirectory,
        cwd,
        Platform::SessionUser::settingsOwnerHome(), // the user's own in a capabilities session too (#4802)
        ::geteuid() == 0 && Platform::SessionUser::thisProcessMayHaveAnotherUsersEnvironment());
    if (!choice.warning.empty())
    {
        spdlog::warn("{}", choice.warning);
    }
    return choice.directory;
#endif
}

#ifndef _WIN32
namespace
{

#if defined(__linux__) && __has_include(<sys/xattr.h>)
constexpr const char* POSIX_ACL_ACCESS_XATTR = "system.posix_acl_access";

/// The access ACL of @p path as its raw xattr, empty if it has none (or the filesystem has no ACLs),
/// or nullopt if it couldn't be read.
[[nodiscard]] std::optional<std::vector<char>> readAccessAcl(const std::filesystem::path& path)
{
    for (;;)
    {
        const auto size = ::getxattr(path.c_str(), POSIX_ACL_ACCESS_XATTR, nullptr, 0);
        if (size < 0)
        {
            if (errno == ENODATA || errno == ENOTSUP)
            {
                return std::vector<char>{};
            }
            return std::nullopt;
        }
        std::vector<char> acl(static_cast<std::size_t>(size));
        const auto read = ::getxattr(path.c_str(), POSIX_ACL_ACCESS_XATTR, acl.data(), acl.size());
        if (read >= 0)
        {
            acl.resize(static_cast<std::size_t>(read));
            return acl;
        }
        if (errno != ERANGE) // ERANGE: it grew in between; ask again
        {
            return std::nullopt;
        }
    }
}

/// readAccessAcl() of the open file @p fd (#4542): no path is looked up again.
[[nodiscard]] std::optional<std::vector<char>> readAccessAclAt(int fd)
{
    for (;;)
    {
        const auto size = ::fgetxattr(fd, POSIX_ACL_ACCESS_XATTR, nullptr, 0);
        if (size < 0)
        {
            if (errno == ENODATA || errno == ENOTSUP)
            {
                return std::vector<char>{};
            }
            return std::nullopt;
        }
        std::vector<char> acl(static_cast<std::size_t>(size));
        const auto read = ::fgetxattr(fd, POSIX_ACL_ACCESS_XATTR, acl.data(), acl.size());
        if (read >= 0)
        {
            acl.resize(static_cast<std::size_t>(read));
            return acl;
        }
        if (errno != ERANGE)
        {
            return std::nullopt;
        }
    }
}
#endif

/// The most config.toml the descriptor save reads (#4542 review): a sparse or endless file of the user's must not make
/// root read until memory runs out. Settings are a few KiB.
constexpr std::size_t MAX_CONFIG_FILE_BYTES = std::size_t{4} * 1024U * 1024U;

/// The rest of the open file @p fd, read to its end (EINTR retried), or nullopt on a read error or past @p maxBytes.
[[nodiscard]] std::optional<std::string> readToEnd(int fd, std::size_t maxBytes)
{
    std::string out;
    std::array<char, 16384> chunk{};
    for (;;)
    {
        // save() holds m_WriteMutex for the whole write by design: saves are serialised on the save worker, and the UI thread
        // never waits on it (#2916).
        // NOLINTNEXTLINE(clang-analyzer-unix.BlockInCriticalSection)
        const auto n = ::read(fd, chunk.data(), chunk.size());
        if (n < 0)
        {
            if (errno == EINTR)
            {
                continue;
            }
            return std::nullopt;
        }
        if (n == 0)
        {
            return out;
        }
        if (out.size() + static_cast<std::size_t>(n) > maxBytes)
        {
            return std::nullopt;
        }
        out.append(chunk.data(), static_cast<std::size_t>(n));
    }
}

/// Writes all of `contents` to `fd`, retrying short writes and EINTR, then sets @p owner (fchown),
/// @p accessAcl and @p mode (fchmod) where given, all on the same descriptor -- after @p accessAcl if set (a raw POSIX access
/// ACL to install, or empty to remove an inherited one), then closes it. False if any write, the fchmod
/// or the close failed; the descriptor is closed either way. fchmod on the descriptor, not chmod on
/// the path: the path could have been replaced by a symlink to another of the user's files, whose
/// mode chmod would then change (#1222 review).
/// The original config's owner, so the replacement keeps it: in a setgid directory the staging file
/// would otherwise take the directory's group, whose members could then read it (#1222 review).
using NewFileOwner::FileOwner;

/// @p fails(step): whether a test made that step fail (UserConfig::failSaveStepForTesting(); sets errno). @p fd is owned
/// here (#4414), so a caller holds it in an FdGuard from the moment it is opened.
[[nodiscard]] bool writeAllAndClose(Platform::Posix::FdGuard fd,
                                    std::string_view contents,
                                    std::optional<FileOwner> owner,
                                    std::optional<mode_t> mode,
                                    const std::optional<std::vector<char>>& accessAcl,
                                    const std::function<bool(UserConfig::SaveStep)>& fails,
                                    bool syncBeforeClose = false)
{
    using SaveStep = UserConfig::SaveStep;
    bool ok = true;
    while (ok && !contents.empty())
    {
        const auto n = fails(SaveStep::Write) ? -1 : ::write(fd.get(), contents.data(), contents.size());
        if (n < 0)
        {
            ok = (errno == EINTR);
            continue;
        }
        contents.remove_prefix(static_cast<std::size_t>(n));
    }
    // Owner first: changing it can clear mode bits, and the ACL's owning-group entry refers to it.
    if (ok && owner.has_value() && (fails(SaveStep::Chown) || ::fchown(fd.get(), owner->uid, owner->gid) != 0))
    {
        ok = false;
    }
#if defined(__linux__) && __has_include(<sys/xattr.h>)
    // The original's access ACL, or none if it had none -- a new file in a directory with a default
    // ACL inherits one, and with the original's mode restored its named grants could expose the
    // file to users who couldn't read the original (#1222 review). Before the mode, which then
    // leaves the ACL's mask matching the original's group bits.
    if (ok && accessAcl.has_value())
    {
        if (!accessAcl->empty())
        {
            ok = !fails(SaveStep::Acl) && ::fsetxattr(fd.get(), POSIX_ACL_ACCESS_XATTR, accessAcl->data(), accessAcl->size(), 0) == 0;
        }
        else if (fails(SaveStep::Acl) || ::fremovexattr(fd.get(), POSIX_ACL_ACCESS_XATTR) != 0)
        {
            ok = (errno == ENODATA || errno == ENOTSUP);
        }
    }
#else
    (void) accessAcl;
#endif
    if (ok && mode.has_value() && (fails(SaveStep::Chmod) || ::fchmod(fd.get(), *mode) != 0))
    {
        ok = false;
    }
    // On disk before it is renamed over the config (#4542), so a crash can't leave an empty config.toml in its place.
    if (ok && syncBeforeClose && ::fsync(fd.get()) != 0)
    {
        ok = false;
    }
    // Closed here, whatever a test asks for, so its close() can fail the save.
    if (::close(fd.release()) != 0 || fails(SaveStep::Close))
    {
        ok = false;
    }
    return ok;
}

using NewFileOwner::ownerForNewFiles;

} // namespace
#endif

void UserConfig::load()
{
    // A background save still being written is finished first: the file is read as it leaves it.
    m_Writer.flush();
    const std::scoped_lock writeLock(m_WriteMutex);
    if (m_IsLoaded)
    {
        return;
    }
    m_IsLoaded = true;
    // The baseline save() merges against, until a file is read: the settings TaskSmack starts with.
    m_Synced = m_Settings;

    // A handed-over folder no longer held as checked (#3787) is read no more than it is written: defaults. The hold
    // is taken first and kept for the whole read, so it can't be let go between this check and the read.
    const std::shared_ptr<const Platform::IHandedOverFolder> held = Core::ConfigDirOverride::handedOverFolder();
    if (held == nullptr && Core::ConfigDirOverride::handedOverFolderReleased())
    {
        spdlog::error("Not reading {}: its folder isn't held open as it was when it was checked; using defaults",
                      Core::pathToUtf8(m_ConfigPath));
        setFileProblem(ConfigFileProblem::folderNotHeld(Core::pathToUtf8(m_ConfigPath.parent_path()))); // said, not silent (#4806)
        return;
    }
    // Held, it is read only through the folder held, relative to its handle (#3774).
    if (const std::shared_ptr<const Platform::IHandedOverFolder>& folder = held; folder != nullptr)
    {
        if (m_ConfigPath.parent_path() != folder->path())
        {
            spdlog::error("Not reading {}: it isn't in the handed-over folder {}; using defaults",
                          Core::pathToUtf8(m_ConfigPath),
                          Core::pathToUtf8(folder->path()));
            return;
        }
        const auto text = folder->readFile(m_ConfigPath.filename());
        if (!text.has_value())
        {
            spdlog::error("Not reading {}: {}; using defaults", Core::pathToUtf8(m_ConfigPath), text.error());
            setFileProblem(ConfigFileProblem::couldNotOpen(Core::pathToUtf8(m_ConfigPath))); // as by path (#4744)
            return;
        }
        if (!text->has_value())
        {
            spdlog::info("No config file found at {}, using defaults", Core::pathToUtf8(m_ConfigPath));
            return;
        }
        try
        {
            readSettings(toml::parse(**text, Core::pathToUtf8(m_ConfigPath)), m_Settings);
            m_Synced = m_Settings;
            setFileProblem({});
            spdlog::info("Loaded config from {}", Core::pathToUtf8(m_ConfigPath));
        }
        catch (const toml::parse_error& err)
        {
            spdlog::error("Failed to parse config file: {}", err.what());
            setFileProblem(ConfigFileProblem::couldNotParse(Core::pathToUtf8(m_ConfigPath), **text, err)); // #4318
        }
        return;
    }

    // error_code overloads: an unreadable config directory falls back to defaults instead of
    // throwing out of startup (#1124).
    std::error_code ec;
    if (!std::filesystem::exists(m_ConfigPath, ec))
    {
        if (ec)
        {
            spdlog::warn("Can't check config file {}: {}; using defaults", Core::pathToUtf8(m_ConfigPath), Core::errorCodeText(ec));
        }
        else
        {
            spdlog::info("No config file found at {}, using defaults", Core::pathToUtf8(m_ConfigPath));
        }
        return;
    }

    // Read by the path itself, then parsed (#4315): parse_file() opened the UTF-8 name, which for a folder holding a
    // lone surrogate names another file, or none.
    const std::optional<std::string> text = Core::readWholeFile(m_ConfigPath);
    if (!text.has_value())
    {
        spdlog::error("Not reading {}: it couldn't be opened; using defaults", Core::pathToUtf8(m_ConfigPath));
        setFileProblem(ConfigFileProblem::couldNotOpen(Core::pathToUtf8(m_ConfigPath))); // #4318
        return;
    }
    try
    {
        const auto config = toml::parse(*text, Core::pathToUtf8(m_ConfigPath));
        readSettings(config, m_Settings);
        m_Synced = m_Settings;
        setFileProblem({});
        spdlog::info("Loaded config from {}", Core::pathToUtf8(m_ConfigPath));
    }
    catch (const toml::parse_error& err)
    {
        // The file is kept as it is (#1122), and save() won't write over it, so the user is told, not just the log
        // (#4318): the status bar and Settings show this until it is fixed.
        spdlog::error("Failed to parse config file: {}", err.what());
        setFileProblem(ConfigFileProblem::couldNotParse(Core::pathToUtf8(m_ConfigPath), *text, err));
    }
}

std::string UserConfig::fileProblem() const
{
    const std::scoped_lock lock(m_FileProblemMutex);
    return m_FileProblem;
}

void UserConfig::setFileProblem(std::string problem)
{
    const std::scoped_lock lock(m_FileProblemMutex);
    m_FileProblemGiven = true;
    m_FileProblemIsLoads = !problem.empty();
    if (m_FileProblem != problem)
    {
        m_FileProblem = std::move(problem);
        m_FileProblemVersion.fetch_add(1, std::memory_order_release);
    }
}

void UserConfig::setSaveRefusal(std::string problem)
{
    const std::scoped_lock lock(m_FileProblemMutex);
    m_FileProblemGiven = true;
    if (m_FileProblemIsLoads || m_FileProblem == problem)
    {
        return;
    }
    m_FileProblem = std::move(problem);
    m_FileProblemVersion.fetch_add(1, std::memory_order_release);
}

void UserConfig::setUnexplainedSaveFailure()
{
    std::string problem = ConfigFileProblem::couldNotSave(Core::pathToUtf8(m_ConfigPath), "couldn't be written; the log says why");
    const std::scoped_lock lock(m_FileProblemMutex);
    if (m_FileProblemGiven || (m_FileProblemIsLoads && !m_WriteReadFile))
    {
        return;
    }
    m_FileProblemIsLoads = false;
    if (m_FileProblem != problem)
    {
        m_FileProblem = std::move(problem);
        m_FileProblemVersion.fetch_add(1, std::memory_order_release);
    }
}

auto UserConfig::parseSettings(std::string_view tomlText, UserSettings& settings) -> bool
{
    try
    {
        const auto config = toml::parse(tomlText);
        readSettings(config, settings);
        return true;
    }
    catch (const toml::parse_error& err)
    {
        spdlog::debug("Config text is not valid TOML: {}", err.what());
        return false;
    }
}

bool UserConfig::saveStepFails(SaveStep step) const noexcept
{
    if (step == SaveStep::None || step != m_FailingSaveStep)
    {
        return false;
    }
    errno = m_FailingSaveErrno;
    return true;
}

bool UserConfig::writeSettings(const UserSettings& settings)
{
    // One write at a time, a background one or save()'s, and m_Synced with it.
    const std::scoped_lock writeLock(m_WriteMutex);
    m_WriteReadFile = false;
    {
        const std::scoped_lock lock(m_FileProblemMutex);
        m_FileProblemGiven = false;
    }
    try
    {
        if (writeConfigFile(settings))
        {
            return true;
        }
    }
    catch (const std::exception& err)
    {
        spdlog::error("Not saving settings to {}: {}", Core::pathToUtf8(m_ConfigPath), err.what());
    }
    // Every failure is said (#5119), here so no step can miss it: a full disk or a read-only folder loses the session's
    // changes as a refusal does. Under the write lock, so a later save that works clears it.
    setUnexplainedSaveFailure();
    return false;
}

bool UserConfig::writeConfigFile(const UserSettings& settings)
{
#ifdef __linux__
    // The user's own permissions for the whole write (#4802): a capabilities session's CAP_DAC_OVERRIDE, if it was given
    // one, can't write into a folder the user couldn't. A root session isn't touched (its held folder, #4670).
    const Platform::UserPermissionsOnly userPermissions;
    if (!userPermissions.ok())
    {
        spdlog::error("Not saving settings: TaskSmack couldn't set aside its extra file permissions for the write");
        return false;
    }
#endif

    // Ensure config directory exists
    const std::filesystem::path configDir = m_ConfigPath.parent_path();
    // A config folder an elevated restart was handed (#2728) is saved into only while the folder checked at startup
    // is still held (#3787): otherwise nothing says this is still that folder, so nothing is made or written there.
    // The hold is taken first and kept for the whole write, so it can't be let go between this check and the write.
    const bool handedOver = Core::ConfigDirOverride::handedOver();
    const std::shared_ptr<const Platform::IHandedOverFolder> held = Core::ConfigDirOverride::handedOverFolder();
    if (held == nullptr && Core::ConfigDirOverride::handedOverFolderReleased())
    {
        spdlog::error("Not saving settings: {} isn't held open as it was when it was checked", Core::pathToUtf8(configDir));
        setSaveRefusal(ConfigFileProblem::folderNotHeld(Core::pathToUtf8(configDir))); // keeps load()'s, if it said so (#4806)
        return false;
    }
    // Held, it is written only through the folder held, relative to its handle (#3774): no path to it is followed.
    if (held != nullptr)
    {
#ifndef _WIN32
        // Run as root for a user, the folder held is theirs (App::LinuxHeldFolder, #4167): saved through its descriptor
        // by writeIntoFolderFd(), which keeps the old config.toml's owner, mode and access control list (#4546).
        if (const std::optional<int> folderFd = held->posixFolderFd(); folderFd.has_value())
        {
            return writeIntoFolderFd(*folderFd, settings, std::nullopt);
        }
#endif
        return writeIntoHandedOver(*held, settings);
    }
    std::error_code ec;
#ifndef _WIN32
    const std::optional<FileOwner> newFileOwner =
        ownerForNewFiles(configDir, m_EffectiveUidForTesting.has_value() ? static_cast<uid_t>(*m_EffectiveUidForTesting) : ::geteuid());
    // Run as root for a user (#3759), a link of theirs on the way to the config folder could send this write, and the
    // folder's creation, anywhere they chose: the folder is walked and made by descriptor (#4152), never through a link
    // of theirs, and what's made is theirs (#2121).
    {
        auto folder = NewFileOwner::openDirectoryForUser(
            configDir,
            handedOver,
            m_EffectiveUidForTesting.has_value() ? static_cast<uid_t>(*m_EffectiveUidForTesting) : ::geteuid(),
            saveStepFails(SaveStep::ChownDirectory));
        if (!folder.has_value())
        {
            spdlog::error("Not saving settings: {}", folder.error());
            return false;
        }
        if (!folder->handOverError.empty())
        {
            spdlog::error("Not saving settings: {}", folder->handOverError);
            return false;
        }
        if (m_AfterFolderCheckForTesting)
        {
            m_AfterFolderCheckForTesting();
        }
        // Run as root for a user, everything from here is relative to the folder just checked (#4542): by path, they
        // could swap it for a link between that check and the write, and send root's write wherever they chose.
        if (handedOver)
        {
            return writeIntoFolderFd(folder->fd.get(), settings, newFileOwner);
        }
    }
#endif
#ifdef _WIN32
    // The less-privileged side's folder is only ever written through the folder held (writeIntoHandedOver() above), so a
    // Windows session that reaches this by-path save with handedOver set has no held folder: fail closed rather than
    // write by a path a junction could redirect (#4106). An elevated session with no hand-off gets here only when its own
    // folder was refused, and already saves nothing; this is the belt-and-braces guard, and it can't be reached in the
    // shipped app.
    if (handedOver && held == nullptr)
    {
        spdlog::error("Not saving settings: {} is the less-privileged side's and isn't held open; writing nothing there",
                      Core::pathToUtf8(configDir));
        return false;
    }
    if (!std::filesystem::exists(configDir, ec))
    {
        std::filesystem::create_directories(configDir, ec);
        if (ec)
        {
            spdlog::error("Failed to create config directory {}: {}", Core::pathToUtf8(configDir), Core::errorCodeText(ec));
            return false;
        }
    }
#endif

    // A config folder an elevated restart was handed (#2728) is the less-privileged side's: an elevated TaskSmack
    // writes through no link there, so a link planted after the startup check can't send a write elsewhere.
    if (handedOver)
    {
        const std::filesystem::file_status dirStatus = std::filesystem::symlink_status(configDir, ec);
        if (ec || dirStatus.type() != std::filesystem::file_type::directory)
        {
            spdlog::error("Not saving settings: {} is no longer a plain folder", Core::pathToUtf8(configDir));
            return false;
        }
    }

    // A symlinked config is written through the link: the temporary file goes beside the link's
    // target and is renamed over the target, so the link survives (renaming over the link itself
    // would replace it with a regular file and leave the target stale, #1222 review).
    // The chain is followed by hand rather than with canonical(), which needs the final target to
    // exist: a link to a file not created yet is still written through.
    std::filesystem::path destination = m_ConfigPath;
    constexpr int MAX_LINK_HOPS = 40; // the kernel's own limit before ELOOP
    int linkHops = 0;
    for (;;)
    {
        const std::filesystem::file_status linkStatus = std::filesystem::symlink_status(destination, ec);
        if (linkStatus.type() == std::filesystem::file_type::not_found)
        {
            ec.clear(); // nothing there yet: the file will be created
            break;
        }
        if (ec || !std::filesystem::is_symlink(linkStatus))
        {
            break;
        }
        if (handedOver)
        {
            spdlog::error("Not saving settings: {} is a link, which an elevated TaskSmack doesn't write through",
                          Core::pathToUtf8(destination));
            return false;
        }
        if (++linkHops > MAX_LINK_HOPS)
        {
            spdlog::error("Not saving settings: {} is a loop of links", Core::pathToUtf8(m_ConfigPath));
            return false;
        }
        const std::filesystem::path target = std::filesystem::read_symlink(destination, ec);
        if (ec)
        {
            break;
        }
        destination = target.is_absolute() ? target : destination.parent_path() / target;
    }
    if (ec)
    {
        spdlog::error("Not saving settings: can't resolve the link {}: {}", Core::pathToUtf8(m_ConfigPath), Core::errorCodeText(ec));
        return false;
    }

    // Start from the file as it is. One that exists but can't be read or parsed is left alone:
    // replacing it would lose every setting and unknown key in it, and a malformed file is the
    // user's to repair (#1122).
    toml::table document;
    std::filesystem::perms originalPermissions = std::filesystem::perms::unknown;
    const bool fileExists = std::filesystem::exists(destination, ec);
    if (ec)
    {
        spdlog::error("Not saving settings: can't check {}: {}", Core::pathToUtf8(m_ConfigPath), Core::errorCodeText(ec));
        return false;
    }
    if (fileExists)
    {
        // By the path itself, as load() reads it (#4315).
        const std::optional<std::string> existing = Core::readWholeFile(destination);
        if (!existing.has_value())
        {
            spdlog::error("Not saving settings: {} can't be opened; fix or remove it", Core::pathToUtf8(m_ConfigPath));
            // Only the save failed (#4653), unless the load did too: then its notice, which says the defaults are in use,
            // stays (#4744).
            setSaveRefusal(ConfigFileProblem::couldNotSave(Core::pathToUtf8(m_ConfigPath), "can't be opened; fix or remove it"));
            return false;
        }
        try
        {
            document = toml::parse(*existing, Core::pathToUtf8(m_ConfigPath));
            m_WriteReadFile = true; // whatever fails from here on, the file reads (#5119)
        }
        catch (const toml::parse_error& err)
        {
            spdlog::error(
                "Not saving settings: {} can't be read or parsed ({}); fix or remove it", Core::pathToUtf8(m_ConfigPath), err.what());
            setFileProblem(ConfigFileProblem::couldNotParse(Core::pathToUtf8(m_ConfigPath), *existing, err)); // #4318
            return false;
        }
        // Fail closed: a file whose permissions can't be read must not be replaced by one with the
        // default mode, which could make a 0600 config world-readable.
        const std::filesystem::file_status status = std::filesystem::status(destination, ec);
        if (ec)
        {
            spdlog::error(
                "Not saving settings: can't read the permissions of {}: {}", Core::pathToUtf8(m_ConfigPath), Core::errorCodeText(ec));
            return false;
        }
        originalPermissions = status.permissions();
    }

    m_WriteReadFile = true; // a new file too: there was none to mend
    const std::optional<std::string> rendered = renderConfig(document, fileExists, settings, m_Synced);
    if (!rendered.has_value())
    {
        return false;
    }
    const std::string& contents = *rendered;

    std::filesystem::path tempPath;
    // Removes the staging file on any way out of save() -- an early return or an exception -- but
    // only once this save has created it (a candidate name that already existed is someone else's),
    // and not after the rename has published it.
    class StagingFileGuard
    {
      public:
        StagingFileGuard() = default;
        StagingFileGuard(const StagingFileGuard&) = delete;
        StagingFileGuard& operator=(const StagingFileGuard&) = delete;
        StagingFileGuard(StagingFileGuard&&) = delete;
        StagingFileGuard& operator=(StagingFileGuard&&) = delete;
        ~StagingFileGuard()
        {
            if (m_Path != nullptr)
            {
                std::error_code removeError;
                std::filesystem::remove(*m_Path, removeError);
            }
        }
        // Borrows the path rather than copying it, so arming can't throw (and so leak the file and,
        // on POSIX, its descriptor) once the file exists (#1222 review). tempPath outlives the guard
        // and isn't changed after the file is created.
        void created(const std::filesystem::path& path) noexcept
        {
            m_Path = &path;
        }
        void published() noexcept
        {
            m_Path = nullptr;
        }

      private:
        const std::filesystem::path* m_Path = nullptr;
    };
    StagingFileGuard stagingGuard;
    std::random_device random;
    const auto nextTempPath = [&]
    {
        // A short name of its own in the same directory, not "<name>.<hex>.tmp": a target whose own
        // name is near the filesystem's 255-byte limit would leave no room for a suffix (#1222 review).
        return destination.parent_path() / std::format(".tasksmack-config.{:08x}.tmp", m_TempNameSource ? m_TempNameSource() : random());
    };
#ifndef _WIN32
    // Created exclusively (O_EXCL) and owner-only from the start, and written through that same
    // descriptor. Reopening the path would lose both: a substituted symlink could be followed and its
    // target truncated, and a umask without owner-write would make the reopen fail. Created with the
    // umask and narrowed afterwards, another user could open it in between and keep reading (#1222
    // review). The original's mode is restored only after writing, just before the rename.
    // The original's mode (a 0600 config stays 0600, a 0644 one stays 0644), applied only once the
    // file is complete, on the open descriptor.
    std::optional<FileOwner> owner;
    if (fileExists)
    {
        struct stat original = {};
        if (saveStepFails(SaveStep::OwnerStat) || ::stat(destination.c_str(), &original) != 0)
        {
            spdlog::error("Not saving settings: can't read the owner of {}: {}",
                          Core::pathToUtf8(m_ConfigPath),
                          std::system_category().message(errno));
            return false;
        }
        owner = FileOwner{.uid = original.st_uid, .gid = original.st_gid};
    }
    else
    {
        owner = newFileOwner; // A new config under another user's home, made as root, is theirs (#2121)
    }
    std::optional<mode_t> mode = (originalPermissions != std::filesystem::perms::unknown)
                                   ? std::optional<mode_t>(static_cast<mode_t>(originalPermissions & std::filesystem::perms::mask))
                                   : std::nullopt;
    // A file holding the VirusTotal API key (#3094) is the user's alone: no group or other bits, and (below) no
    // extended ACL. A new file is created owner-only anyway.
    const bool holdsSecret = !settings.virusTotalApiKey.empty();
    if (holdsSecret && mode.has_value())
    {
        *mode &= static_cast<mode_t>(S_IRUSR | S_IWUSR);
    }
    // nullopt: leave the new file's ACL as created (a brand-new config inherits the directory's
    // default ACL, as any new file would).
    std::optional<std::vector<char>> accessAcl;
#if defined(__linux__) && __has_include(<sys/xattr.h>)
    // Mode bits alone don't carry an extended ACL: a named-user grant with group::--- and
    // mask::r-- reports 0640, and that mode on a fresh file would let the whole group read it.
    // Copy the access ACL too, or don't replace the file (#1222 review). Read before the staging
    // file exists, so nothing between creating and writing it can fail or throw.
    if (fileExists)
    {
        auto acl = saveStepFails(SaveStep::AclRead) ? std::optional<std::vector<char>>{} : readAccessAcl(destination);
        if (!acl.has_value())
        {
            spdlog::error("Not saving settings: can't read the access control list of {}: {}",
                          Core::pathToUtf8(m_ConfigPath),
                          std::system_category().message(errno));
            return false;
        }
        accessAcl = std::move(acl);
    }
    if (holdsSecret)
    {
        accessAcl = std::vector<char>{}; // no extended ACL: an empty one removes any the file had or inherits (#3094)
    }
#endif
    Platform::Posix::FdGuard fd;
    for (int attempt = 0; attempt < 8 && !fd.valid(); ++attempt)
    {
        tempPath = nextTempPath();
        // POSIX open() is variadic
        fd = Platform::Posix::FdGuard(saveStepFails(SaveStep::CreateStaging)
                                          ? -1
                                          : ::open(tempPath.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, S_IRUSR | S_IWUSR));
        if (!fd.valid() && errno != EEXIST)
        {
            break;
        }
    }
    if (!fd.valid())
    {
        spdlog::error(
            "Failed to create a temporary file beside {}: {}", Core::pathToUtf8(m_ConfigPath), std::system_category().message(errno));
        return false;
    }
    stagingGuard.created(tempPath);
    const bool written =
        writeAllAndClose(std::move(fd), contents, owner, mode, accessAcl, [this](SaveStep step) { return saveStepFails(step); });
#else
    std::ofstream file;
    for (int attempt = 0; attempt < 8 && !file.is_open(); ++attempt)
    {
        tempPath = nextTempPath();
        if (std::filesystem::exists(tempPath, ec))
        {
            continue;
        }
#if defined(__cpp_lib_ios_noreplace)
        file.open(tempPath, std::ios::out | std::ios::noreplace);
#else
        file.open(tempPath, std::ios::out | std::ios::trunc);
#endif
    }
    if (!file.is_open())
    {
        spdlog::error("Failed to create a temporary file beside {}", Core::pathToUtf8(m_ConfigPath));
        return false;
    }
    stagingGuard.created(tempPath);
    file << contents;
    file.close();
    bool written = static_cast<bool>(file);
    if (written && originalPermissions != std::filesystem::perms::unknown)
    {
        // Windows' permission bits are only the read-only attribute; ACLs aren't copied.
        std::filesystem::permissions(tempPath, originalPermissions, ec);
        written = !ec;
    }
#endif
    if (!written)
    {
        spdlog::error("Not saving settings: couldn't write {} or give it the permissions of {}",
                      Core::pathToUtf8(tempPath),
                      Core::pathToUtf8(m_ConfigPath));
        return false;
    }

    if (saveStepFails(SaveStep::Rename))
    {
        ec = std::error_code(m_FailingSaveErrno, std::generic_category());
    }
    else
    {
        std::filesystem::rename(tempPath, destination, ec);
    }
    if (ec)
    {
        spdlog::error("Failed to replace {} with the new config: {}", Core::pathToUtf8(m_ConfigPath), Core::errorCodeText(ec));
        return false;
    }

    stagingGuard.published();
    m_Synced = settings;
    setFileProblem({}); // the file is TaskSmack's again (#4318)

    // Reset so that the next load() call re-reads from disk (e.g., for test round-trips
    // or any future live-reload use case).
    m_IsLoaded = false;
    return true;
}

void UserConfig::save()
{
    // A background save still in flight or queued is written first, so it can't land over the newer
    // settings written here (#2916): the last state always wins.
    m_Writer.flush();
    if (writeSettings(m_Settings))
    {
        spdlog::info("Saved config to {}", Core::pathToUtf8(m_ConfigPath));
    }
}

void UserConfig::saveInBackground()
{
    // A copy: the UI thread goes on changing m_Settings while the worker writes this one.
    m_Writer.submit(m_Settings);
}

void UserConfig::flushPendingSave()
{
    m_Writer.flush();
}

bool UserConfig::writeIntoHandedOver(const Platform::IHandedOverFolder& folder, const UserSettings& settings)
{
    const std::filesystem::path name = m_ConfigPath.filename();
    if (m_ConfigPath.parent_path() != folder.path())
    {
        spdlog::error(
            "Not saving settings: {} isn't in the handed-over folder {}", Core::pathToUtf8(m_ConfigPath), Core::pathToUtf8(folder.path()));
        return false;
    }
    // Start from the file as it is; one that can't be read (a link, a hard link, not in the folder) or parsed is
    // left alone, as a save by path leaves it.
    const auto existing = folder.readFile(name);
    if (!existing.has_value())
    {
        spdlog::error("Not saving settings: {}", existing.error());
        return false;
    }
    toml::table document;
    const bool fileExists = existing->has_value();
    if (fileExists)
    {
        try
        {
            document = toml::parse(**existing, Core::pathToUtf8(m_ConfigPath));
            m_WriteReadFile = true; // whatever fails from here on, the file reads (#5119)
        }
        catch (const toml::parse_error& err)
        {
            spdlog::error(
                "Not saving settings: {} can't be read or parsed ({}); fix or remove it", Core::pathToUtf8(m_ConfigPath), err.what());
            setFileProblem(ConfigFileProblem::couldNotParse(Core::pathToUtf8(m_ConfigPath), **existing, err)); // #4318
            return false;
        }
    }
    m_WriteReadFile = true; // a new file too: there was none to mend
    const std::optional<std::string> rendered = renderConfig(document, fileExists, settings, m_Synced);
    if (!rendered.has_value())
    {
        return false;
    }
    if (const auto replaced = folder.replaceFile(name, *rendered); !replaced.has_value())
    {
        spdlog::error("Failed to replace {} with the new config: {}", Core::pathToUtf8(m_ConfigPath), replaced.error());
        return false;
    }
    m_Synced = settings;
    setFileProblem({}); // #4318
    m_IsLoaded = false; // the next load() reads it afresh, as after a save by path
    return true;
}

#ifndef _WIN32
bool UserConfig::writeIntoFolderFd(int folderFd, const UserSettings& settings, std::optional<NewFileOwner::FileOwner> newFileOwner)
{
    const std::string name = m_ConfigPath.filename().string();
    const std::string shown = Core::pathToUtf8(m_ConfigPath);
    // A refusal the user is told about (#4318), not only logged: every later change would be lost without a word.
    const auto refuse = [this, &shown](std::string_view why)
    {
        spdlog::error("Not saving settings: {} {}", shown, why);
        setSaveRefusal(ConfigFileProblem::couldNotSave(shown, why)); // not "default settings" (#4653), unless it is (#4744)
        return false;
    };

    // Whose the folder is, from the descriptor that was checked, not by path (the #4542 review): what root makes here
    // is theirs (#2121), and an existing config.toml must be theirs too. A path lookup could be pointed, for that one
    // moment, at a folder of root's or another user's.
    struct stat folderInfo = {};
    if (::fstat(folderFd, &folderInfo) != 0)
    {
        return refuse("is in a folder that can't be checked");
    }
    const uid_t effectiveUid = m_EffectiveUidForTesting.has_value() ? static_cast<uid_t>(*m_EffectiveUidForTesting) : ::geteuid();
    if (effectiveUid == 0)
    {
        newFileOwner = folderInfo.st_uid != 0 ? std::optional(NewFileOwner::FileOwner{.uid = folderInfo.st_uid, .gid = folderInfo.st_gid})
                                              : std::nullopt; // root's own folder: nothing to hand over
    }

    // Start from the file as it is, opened with no link followed. A link is refused, as the save by path refuses one
    // here (#3759), and so is a hard link: root reading another file of theirs, or one it can read and they can't, and
    // writing its text back as config.toml would hand it to them.
    toml::table document;
    bool fileExists = false;
    std::optional<NewFileOwner::FileOwner> owner = newFileOwner;
    std::optional<mode_t> mode;
    std::optional<std::vector<char>> accessAcl;
    {
        // POSIX openat() is variadic
        const int existingFd = ::openat(folderFd, name.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
        if (existingFd < 0 && errno != ENOENT)
        {
            return refuse(errno == ELOOP ? std::string("is a link, which TaskSmack run as root doesn't follow")
                                         : "can't be opened: " + std::system_category().message(errno));
        }
        if (existingFd >= 0)
        {
            const NewFileOwner::DirectoryFd closer(existingFd); // closes it on every way out
            struct stat info = {};
            if (saveStepFails(SaveStep::OwnerStat) || ::fstat(existingFd, &info) != 0)
            {
                spdlog::error("Not saving settings: can't read the owner of {}: {}", shown, std::system_category().message(errno));
                return false;
            }
            if (!S_ISREG(info.st_mode) || info.st_nlink != 1)
            {
                return refuse("isn't a plain file of its own (a hard link, or not a file); fix or remove it");
            }
            // Theirs, as everything in their folder should be: a file of someone else's, linked in and its other name
            // removed, is never read and rewritten as root (the #4542 review).
            if (info.st_uid != folderInfo.st_uid)
            {
                return refuse("isn't owned by its folder's owner; fix or remove it");
            }
            if (info.st_size < 0 || std::cmp_greater(info.st_size, MAX_CONFIG_FILE_BYTES))
            {
                return refuse("is too large to be a settings file; fix or remove it");
            }
            const std::optional<std::string> existing = readToEnd(existingFd, MAX_CONFIG_FILE_BYTES);
            if (!existing.has_value())
            {
                return refuse("can't be read; fix or remove it");
            }
            try
            {
                document = toml::parse(*existing, shown);
                m_WriteReadFile = true; // whatever fails from here on, the file reads (#5119)
            }
            catch (const toml::parse_error& err)
            {
                spdlog::error("Not saving settings: {} can't be read or parsed ({}); fix or remove it", shown, err.what());
                setFileProblem(ConfigFileProblem::couldNotParse(shown, *existing, err)); // #4318
                return false;
            }
            fileExists = true;
            owner = NewFileOwner::FileOwner{.uid = info.st_uid, .gid = info.st_gid};
            mode = static_cast<mode_t>(info.st_mode & 07777U);
#if defined(__linux__) && __has_include(<sys/xattr.h>)
            accessAcl = saveStepFails(SaveStep::AclRead) ? std::nullopt : readAccessAclAt(existingFd);
            if (!accessAcl.has_value())
            {
                spdlog::error(
                    "Not saving settings: can't read the access control list of {}: {}", shown, std::system_category().message(errno));
                return false;
            }
#endif
        }
    }

    m_WriteReadFile = true; // a new file too: there was none to mend
    const std::optional<std::string> rendered = renderConfig(document, fileExists, settings, m_Synced);
    if (!rendered.has_value())
    {
        return false;
    }
    // The VirusTotal API key's file is the user's alone (#3094), as the save by path makes it.
    if (!settings.virusTotalApiKey.empty())
    {
        if (mode.has_value())
        {
            *mode &= static_cast<mode_t>(S_IRUSR | S_IWUSR);
        }
#if defined(__linux__) && __has_include(<sys/xattr.h>)
        accessAcl = std::vector<char>{};
#endif
    }

    // The staging file: made here, exclusively, owner-only, never through a link, and written through its descriptor.
    std::random_device random;
    std::string tempName;
    Platform::Posix::FdGuard fd;
    for (int attempt = 0; attempt < 8 && !fd.valid(); ++attempt)
    {
        tempName = std::format(".tasksmack-config.{:08x}.tmp", m_TempNameSource ? m_TempNameSource() : random());
        // POSIX openat() is variadic
        fd = Platform::Posix::FdGuard(
            saveStepFails(SaveStep::CreateStaging)
                ? -1
                : ::openat(folderFd, tempName.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, S_IRUSR | S_IWUSR));
        if (!fd.valid() && errno != EEXIST)
        {
            break;
        }
    }
    if (!fd.valid())
    {
        spdlog::error("Failed to create a temporary file beside {}: {}", shown, std::system_category().message(errno));
        return false;
    }
    const auto discard = [folderFd, &tempName]
    {
        ::unlinkat(folderFd, tempName.c_str(), 0);
    };
    // Theirs from the start (the #4542 review): a staging file they moved aside while it was root's would stay root's if
    // the write then failed. writeAllAndClose() sets the owner again after writing, which changes nothing.
    if (owner.has_value() && (saveStepFails(SaveStep::Chown) || ::fchown(fd.get(), owner->uid, owner->gid) != 0))
    {
        spdlog::error("Not saving settings: the new {} can't be given to its user: {}", shown, std::system_category().message(errno));
        fd = Platform::Posix::FdGuard(); // closed before it is removed, as before
        discard();
        return false;
    }
    if (!writeAllAndClose(std::move(fd), *rendered, owner, mode, accessAcl, [this](SaveStep step) { return saveStepFails(step); }, true))
    {
        spdlog::error("Not saving settings: couldn't write the new {} or give it the old one's owner and permissions", shown);
        discard();
        return false;
    }
    if (saveStepFails(SaveStep::Rename) || ::renameat(folderFd, tempName.c_str(), folderFd, name.c_str()) != 0)
    {
        spdlog::error("Failed to replace {} with the new config: {}", shown, std::system_category().message(errno));
        discard();
        return false;
    }
    // The rename itself on disk too. The folder descriptor is O_PATH, which fsync() can't use: reopen it for reading.
    // POSIX openat() is variadic
    if (const NewFileOwner::DirectoryFd folder(::openat(folderFd, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC)); folder.get() >= 0)
    {
        ::fsync(folder.get());
    }
    m_Synced = settings;
    setFileProblem({}); // #4318
    m_IsLoaded = false; // the next load() reads it afresh, as after a save by path
    return true;
}
#endif

bool UserConfig::writeIfMissing(const UserSettings& settings)
{
    // A handed-over folder is asked through the folder held (#3774), never by a path to it.
    if (const std::shared_ptr<const Platform::IHandedOverFolder> folder = Core::ConfigDirOverride::handedOverFolder(); folder != nullptr)
    {
        const auto there = [&folder, this]
        {
            const auto existing = folder->readFile(m_ConfigPath.filename());
            return existing.has_value() && existing->has_value();
        };
        if (there())
        {
            return true;
        }
        if (writeSettings(settings))
        {
            spdlog::info("Saved config to {} to open it", Core::pathToUtf8(m_ConfigPath));
        }
        return there();
    }
    std::error_code ec;
    if (std::filesystem::exists(m_ConfigPath, ec))
    {
        return true;
    }
    if (writeSettings(settings))
    {
        spdlog::info("Saved config to {} to open it", Core::pathToUtf8(m_ConfigPath));
    }
    return std::filesystem::exists(m_ConfigPath, ec);
}

bool UserConfig::writeInBackground(const UserSettings& settings)
{
    if (!writeSettings(settings))
    {
        return false;
    }
    spdlog::info("Saved config to {} on {}", Core::pathToUtf8(m_ConfigPath), Platform::SETTINGS_SAVE_THREAD_NAME);
    return true;
}

void UserConfig::reportBackgroundSaveFailure() const
{
    // Once for a run of failures (CoalescingWriter); each one's reason is logged by writeSettings().
    spdlog::warn("Settings weren't saved to {}; the next change tries again", Core::pathToUtf8(m_ConfigPath));
}

void UserConfig::applyFontSettings() const
{
    auto& theme = UI::Theme::get();
    theme.setFontPointSize(m_Settings.fontPointSize);                 // UILayer builds (or rebuilds) the fonts at it (#3375)
    theme.setInterfaceScalePercent(m_Settings.interfaceScalePercent); // and at this scale (#3376)
}

void UserConfig::applyToApplication() const
{
    auto& theme = UI::Theme::get();

    // Apply theme and font size. main() already applied the font size and scale before UILayer built its fonts
    // (#3876), so they are unchanged here unless something set them since.
    theme.setThemeById(m_Settings.themeId);
    applyFontSettings();

    // Push the anti-aliasing preference and the smoothing knobs into UI (which must not depend on
    // App/UserConfig directly -- see tasksmack.md's Dependency Rules). All config-file-only, not
    // exposed in Settings, so applying them at startup (no live-change path to wire up) is
    // sufficient. The smoothing knobs used to be loaded and saved but never applied (#1123).
    UI::Widgets::setChartAntiAliasingEnabled(m_Settings.chartAntiAliasing);
    UI::Widgets::setChartSmoothing(m_Settings.chartSmoothFactor, m_Settings.chartTauMsMin, m_Settings.chartTauMsMax);
}

void UserConfig::captureFromApplication()
{
    const auto& theme = UI::Theme::get();

    // Capture current theme and font size
    m_Settings.themeId = theme.currentThemeId();
    m_Settings.fontPointSize = theme.fontPointSize();
}

} // namespace App
