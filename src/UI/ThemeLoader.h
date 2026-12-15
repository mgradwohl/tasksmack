#pragma once

#include "Theme.h"

#include <expected>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace UI
{

/// Information about a discovered theme file: the same fields as Theme's DiscoveredTheme, which it was copied
/// into field by field (#4429).
using ThemeInfo = DiscoveredTheme;

/**
 * @brief Loads themes from TOML files
 *
 * ThemeLoader handles:
 * - Discovering theme files in the assets/themes/ directory
 * - Parsing TOML files into ColorScheme structs
 * - Converting hex color strings and arrays to ImVec4
 * - Validating theme files for required fields
 */
class ThemeLoader
{
  public:
    /**
     * @brief Discover all available theme files
     * @param themesDir Path to the themes directory
     * @return Vector of ThemeInfo for each valid theme file
     */
    static auto discoverThemes(const std::filesystem::path& themesDir) -> std::vector<ThemeInfo>;

    /**
     * @brief Load every theme in a directory, each file read and parsed once (#4429)
     * @param themesDir Path to the themes directory
     * @return Each valid theme's metadata and colours, sorted by name, as discoverThemes() sorts
     */
    static auto loadDirectory(const std::filesystem::path& themesDir) -> std::vector<LoadedTheme>;

    /**
     * @brief Load a theme's metadata and colours from TOML text, with one parse and no file I/O (#4429)
     * @param tomlText Contents of a theme file
     * @param path The file it came from: the theme's id is its stem, and it names the theme in log messages
     * @return The theme, or why it couldn't be loaded, naming the file. That reason is the caller's to log; a
     *         missing or invalid colour is still logged here as a warning, and the theme loads with its default.
     */
    static auto loadFromString(std::string_view tomlText, const std::filesystem::path& path) -> std::expected<LoadedTheme, std::string>;

    /**
     * @brief Load one theme file as loadDirectory() loads each: read by its own path, parsed once, logged
     * @param path The theme file
     * @return Its metadata and colours, or nullopt (logged) if it can't be read or parsed
     */
    static auto loadThemeFile(const std::filesystem::path& path) -> std::optional<LoadedTheme>;

    /**
     * @brief Load a theme from a TOML file
     * @param path Path to the theme TOML file
     * @return ColorScheme if successful, nullopt on error
     */
    static auto loadTheme(const std::filesystem::path& path) -> std::optional<ColorScheme>;

    /**
     * @brief Load a theme from TOML text, exactly as loadTheme() reads a file but with no file I/O
     * @param tomlText Contents of a theme file
     * @param sourceName Name used in log messages and parse errors (e.g. the file it came from)
     * @return ColorScheme if the text is valid TOML, nullopt on error
     *
     * The seam the theme fuzz target drives (tests/fuzz/fuzz_theme_loader.cpp).
     */
    static auto loadThemeFromString(std::string_view tomlText, std::string_view sourceName = "<string>") -> std::optional<ColorScheme>;

    /**
     * @brief Load theme metadata without full color data
     * @param path Path to the theme TOML file
     * @return ThemeInfo if valid, nullopt on error
     */
    static auto loadThemeInfo(const std::filesystem::path& path) -> std::optional<ThemeInfo>;

    /**
     * @brief Load theme metadata from TOML text, exactly as loadThemeInfo() reads a file but with no file I/O
     * @param tomlText Contents of a theme file
     * @param path The file it came from: the theme's id is its stem, and it names the theme in log messages
     * @return ThemeInfo if valid, nullopt on error
     *
     * For a theme read through a handed-over config folder (#3774), never by its path.
     */
    static auto loadThemeInfoFromString(std::string_view tomlText, const std::filesystem::path& path) -> std::optional<ThemeInfo>;

    /**
     * @brief Convert a hex color string to ImVec4
     * @param hex Hex string like "#FF4081" or "#FF408180" (with alpha)
     * @return ImVec4 with normalized RGBA values
     */
    static auto hexToImVec4(std::string_view hex) -> ImVec4;

    /**
     * @brief The warning UILayer::onAttach() logs when it can't tell whether the user themes directory exists
     * @param userThemesDir The user themes directory
     * @param error Why std::filesystem::is_directory() failed
     * @return The message, naming @p userThemesDir as UTF-8 (Core::pathToUtf8()). Never throws for a path
     *         outside the ANSI code page, which path::string() did, out of onAttach() (#2531).
     */
    static auto userThemesSkippedMessage(const std::filesystem::path& userThemesDir, const std::error_code& error) -> std::string;
};

} // namespace UI
