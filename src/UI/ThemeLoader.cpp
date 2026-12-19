#include "ThemeLoader.h"

#include "Core/ErrorCodeText.h"
#include "Core/ReadWholeFile.h"
#include "Core/Utf8Path.h"
#include "Domain/Utf8Sanitize.h"
#include "FallbackTheme.h"
#include "Theme.h"
#include "ThemeCatalog.h"
#include "UI/ColorContrast.h"
#include "UI/Format.h"

#include <imgui.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <exception>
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

// NOLINTBEGIN(misc-include-cleaner) - toml++ is an umbrella header; sub-header symbols (node,
// node_view, table, parse_file, parse_error) cannot be included individually. Suppress false
// positives at include and all usage sites throughout this file.
#include <toml++/toml.hpp>

namespace UI
{

namespace
{

/// Return a bright magenta color to make missing/invalid colors obvious
/// This is intentionally NOT reading from the current theme to avoid
/// circular dependencies when loading a new theme
[[nodiscard]] constexpr auto errorColor() -> ImVec4
{
    return {1.0F, 0.0F, 1.0F, 1.0F}; // Bright magenta
}

} // namespace

auto ThemeLoader::hexToImVec4(std::string_view hex) -> ImVec4
{
    // Strip leading # if present
    if (!hex.empty() && hex[0] == '#')
    {
        hex = hex.substr(1);
    }

    // Support both 6-digit (RRGGBB) and 8-digit (RRGGBBAA) hex
    if (hex.size() != 6 && hex.size() != 8)
    {
        spdlog::warn("Invalid hex color: {} (expected 6 or 8 digits)", hex);
        return errorColor();
    }

    unsigned int r = 0;
    unsigned int g = 0;
    unsigned int b = 0;
    unsigned int a = 255; // Default to fully opaque

    // Use string_view's data() directly - no need to create a string copy
    const char* hexData = hex.data();

    // Each field must parse AND consume both of its characters. A successful error code alone is
    // not enough: from_chars("FZ", ..., 16) stops at 'Z' and still reports success, so "#FZ0000"
    // used to be accepted as the colour 0x0F0000. Comparing ptr against the field's end is what
    // rejects that -- and is why the returned pointer, previously bound and ignored (which is what
    // CodeQL cpp/unused-local-variable was pointing at), is needed rather than discarded.
    const std::from_chars_result red = std::from_chars(hexData, hexData + 2, r, 16);
    const std::from_chars_result greenResult = std::from_chars(hexData + 2, hexData + 4, g, 16);
    const std::from_chars_result blueResult = std::from_chars(hexData + 4, hexData + 6, b, 16);

    const bool rgbParsed = red.ec == std::errc{} && red.ptr == hexData + 2 && greenResult.ec == std::errc{} &&
                           greenResult.ptr == hexData + 4 && blueResult.ec == std::errc{} && blueResult.ptr == hexData + 6;
    if (!rgbParsed)
    {
        spdlog::warn("Invalid hex color: {} (contains non-hex characters)", hex);
        return errorColor();
    }

    // Parse alpha if present (8-digit hex)
    if (hex.size() == 8)
    {
        // Same full-consumption requirement as the RGB fields above.
        const std::from_chars_result alpha = std::from_chars(hexData + 6, hexData + 8, a, 16);
        if (alpha.ec != std::errc{} || alpha.ptr != hexData + 8)
        {
            spdlog::warn("Invalid hex color alpha: {}", hex);
            return errorColor();
        }
    }

    constexpr float INV_MAX_COMPONENT = 1.0F / 255.0F;
    return {UI::Format::toFloatNarrow(r) * INV_MAX_COMPONENT,
            UI::Format::toFloatNarrow(g) * INV_MAX_COMPONENT,
            UI::Format::toFloatNarrow(b) * INV_MAX_COMPONENT,
            UI::Format::toFloatNarrow(a) * INV_MAX_COMPONENT};
}

namespace
{

/// One [r, g, b(, a)] component, read as a double so nothing narrows before it is checked (#2318).
/// nullopt for a component that is not a number, or is NaN or infinite: TOML accepts nan and inf,
/// and ImGui's float-to-byte colour conversion is undefined for them. A finite value outside
/// [0, 1] is clamped into it (which also keeps it in float range).
[[nodiscard]] auto parseColorComponent(const toml::node* node, std::size_t index) -> std::optional<float>
{
    const std::optional<double> value = (node != nullptr) ? node->value<double>() : std::nullopt;
    if (!value.has_value() || !std::isfinite(*value))
    {
        spdlog::warn("Invalid color component {} (expected a finite number)", index);
        return std::nullopt;
    }
    if (*value < 0.0 || *value > 1.0)
    {
        spdlog::warn("Color component {} = {} is outside [0, 1]; clamped", index, *value);
    }
    return static_cast<float>(std::clamp(*value, 0.0, 1.0));
}

/// Parse an [r, g, b] or [r, g, b, a] array (the caller has checked it has at least three
/// elements; alpha defaults to 1). A component that is not a finite number makes the whole colour
/// error magenta, as an invalid hex string does (#2318).
[[nodiscard]] auto parseColorArray(const toml::array& arr) -> ImVec4
{
    const std::optional<float> r = parseColorComponent(arr.get(0), 0);
    const std::optional<float> g = parseColorComponent(arr.get(1), 1);
    const std::optional<float> b = parseColorComponent(arr.get(2), 2);
    const std::optional<float> a = (arr.size() >= 4) ? parseColorComponent(arr.get(3), 3) : std::optional<float>{1.0F};
    if (!r.has_value() || !g.has_value() || !b.has_value() || !a.has_value())
    {
        return errorColor();
    }
    return {*r, *g, *b, *a};
}

/// Parse a color from a TOML node (hex string or [r,g,b,a] array)
auto parseColorNode(const toml::node& node) -> ImVec4
{
    if (node.is_string())
    {
        const auto str = node.value<std::string>();
        if (str.has_value())
        {
            return ThemeLoader::hexToImVec4(*str);
        }
        spdlog::warn("Invalid color string node");
        return errorColor();
    }

    if (node.is_array())
    {
        const auto* arr = node.as_array();
        if (arr && arr->size() >= 3)
        {
            return parseColorArray(*arr);
        }
    }

    spdlog::warn("Invalid color node type");
    return errorColor();
}

/// Parse color from node_view (returned by at_path)
auto parseColorView(toml::node_view<const toml::node> view) -> ImVec4
{
    if (view.is_string())
    {
        const auto str = view.value<std::string>();
        if (str.has_value())
        {
            return ThemeLoader::hexToImVec4(*str);
        }
        spdlog::warn("Invalid color string node");
        return errorColor();
    }

    if (view.is_array())
    {
        if (const auto* arr = view.as_array(); arr != nullptr && arr->size() >= 3)
        {
            return parseColorArray(*arr);
        }
    }

    spdlog::warn("Invalid color node type");
    return errorColor();
}

/// Get a color from a table, with default fallback
/// If the key is missing and no default is provided, logs a warning and returns errorColor()
auto getColor(const toml::table& tbl, std::string_view key, std::optional<ImVec4> defaultColor = std::nullopt) -> ImVec4
{
    if (const auto node = tbl.at_path(key))
    {
        return parseColorView(node);
    }
    if (defaultColor.has_value())
    {
        return *defaultColor;
    }
    // Key is missing and no default provided - this is a theme authoring error
    spdlog::warn("Theme missing required color key: '{}'", key);
    return errorColor();
}

/// A metric role's line and fill colours (#1196).
struct RoleColors
{
    ImVec4 line;
    ImVec4 fill;
};

/// A metric role's line and fill. A theme that sets the line but not the fill gets the line at ~0.35
/// alpha, like the other chart fills; a theme without the role keeps the colours the role used to
/// borrow (@p borrowedLine, @p borrowedFill), so older user themes draw as they did.
auto getRoleColors(const toml::table& tbl,
                   std::string_view key,
                   std::string_view fillKey,
                   const ImVec4& borrowedLine,
                   const ImVec4& borrowedFill) -> RoleColors
{
    if (tbl.at_path(key))
    {
        const ImVec4 line = parseColorView(tbl.at_path(key));
        return {.line = line, .fill = getColor(tbl, fillKey, withAlpha(line, line.w * 0.35F))};
    }
    return {.line = borrowedLine, .fill = getColor(tbl, fillKey, borrowedFill)};
}

/// Load a color array (e.g., accent colors). Returns how many of @p colors the table gave: 0 when @p key is
/// missing or not an array. The rest are left as they were.
template<std::size_t N> auto loadColorArray(const toml::table& tbl, std::string_view key, std::array<ImVec4, N>& colors) -> std::size_t
{
    const auto* arr = tbl.at_path(key).as_array();
    if (arr == nullptr)
    {
        return 0;
    }
    const std::size_t given = std::min(N, arr->size());
    for (std::size_t i = 0; i < given; ++i)
    {
        colors[i] = parseColorNode(*arr->get(i));
    }
    return given;
}

using Accents = decltype(ColorScheme::accents);

/// The built-in fallback theme's accents (FallbackTheme.h), parsed once: what a theme that gives fewer than
/// all of them gets for the rest (#4427), as a zero ImVec4 is transparent. The embedded file has them all
/// (test_BundledThemes.cpp); one it ever lost would be errorColor(), as any other missing colour is.
[[nodiscard]] auto fallbackAccents() -> const Accents&
{
    static const Accents accents = []
    {
        Accents colors{};
        colors.fill(errorColor());
        try
        {
            static_cast<void>(
                loadColorArray(toml::parse(FALLBACK_THEME_TOML, std::string_view{"built-in fallback theme"}), "accents.colors", colors));
        }
        catch (const toml::parse_error& err)
        {
            spdlog::error("Failed to parse the built-in fallback theme's accents: {}", err.description());
        }
        return colors;
    }();
    return accents;
}

/// The theme's accents (`accents.colors`), any it doesn't give taken from the fallback theme with a warning
/// naming the theme (#4427): a missing, short or non-array list left them transparent, and with them the
/// title and status bar text, the Network chart's later interfaces, and the Page Faults and GDI series.
void loadAccents(const toml::table& tbl, ColorScheme& scheme)
{
    const std::size_t given = loadColorArray(tbl, "accents.colors", scheme.accents);
    if (given == scheme.accents.size())
    {
        return;
    }
    const Accents& fallback = fallbackAccents();
    for (std::size_t i = given; i < scheme.accents.size(); ++i)
    {
        scheme.accents[i] = fallback[i];
    }
    spdlog::warn("Theme '{}' gives {} of the {} colors in 'accents.colors'; the rest are the fallback theme's",
                 scheme.name,
                 given,
                 scheme.accents.size());
}

/// The inline meters' fallback alphas (#1528): a faint amber at 0, a stronger red at full scale.
constexpr float PROCESS_METER_LOW_ALPHA = 0.15F;
constexpr float PROCESS_METER_HIGH_ALPHA = 0.30F;
constexpr float PROCESS_METER_ALPHA_STEP = 0.01F;

/// A theme without [process_meter] colours: @p color at the strongest alpha up to @p maxAlpha at
/// which text_primary keeps ColorContrast::TEXT_CONTRAST_MIN on it over a plain, striped and
/// selected row, so the meter never makes a cell's text unreadable, in a light or dark theme.
/// Needs the scheme's text, window, table row and header colours loaded.
auto readableMeterFill(const ImVec4& color, float maxAlpha, const ColorScheme& scheme) -> ImVec4
{
    const ImVec4 window = ColorContrast::flattenOver(scheme.windowBg, scheme.windowBg);
    const ImVec4 row = ColorContrast::flattenOver(scheme.tableRowBg, window);
    const ImVec4 stripe = ColorContrast::flattenOver(scheme.tableRowBgAlt, window);
    const std::array<ImVec4, 3> rows{row, stripe, ColorContrast::flattenOver(scheme.header, row)};
    const auto steps = static_cast<int>(std::lround(maxAlpha / PROCESS_METER_ALPHA_STEP));
    for (int step = steps; step > 0; --step)
    {
        const ImVec4 fill = withAlpha(color, static_cast<float>(step) * PROCESS_METER_ALPHA_STEP);
        if (std::ranges::all_of(rows,
                                [&](const ImVec4& under)
                                {
                                    return ColorContrast::contrastRatio(scheme.textPrimary, ColorContrast::flattenOver(fill, under)) >=
                                           ColorContrast::TEXT_CONTRAST_MIN;
                                }))
        {
            return fill;
        }
    }
    return withAlpha(color, 0.0F); // Text already below the minimum on a bare row: no meter would help
}

/// The outline of a frame-drawn control (#1923): @p start (ui.frame.border, else ui.window.border)
/// made opaque over the window, then moved toward text_primary just far enough to reach
/// ColorContrast::FRAME_BORDER_CONTRAST_MIN on each surface such a control is drawn on -- the window,
/// a card (child_background over the window), and a popup or modal (popup_background over the modal
/// backdrop, as Theme::applyImGuiStyle() flattens it). The frame fills themselves are within 1.0:1 to
/// 1.8:1 of those surfaces in the bundled themes, so without an outline an unchecked checkbox read as
/// a plain label. Needs the scheme's text, window and misc colours loaded.
auto frameBorderFor(const ImVec4& start, const ColorScheme& scheme) -> ImVec4
{
    const ImVec4 window = ColorContrast::flattenOver(scheme.windowBg, scheme.windowBg);
    const std::array<ImVec4, 3> surfaces{
        window,
        ColorContrast::flattenOver(scheme.childBg, window),
        ColorContrast::flattenOver(scheme.popupBg, ColorContrast::flattenOver(scheme.modalWindowDimBg, window)),
    };
    const ImVec4 toward = withAlpha(scheme.textPrimary, 1.0F);
    return ColorContrast::tintToContrast(
        ColorContrast::flattenOver(start, window), toward, surfaces, ColorContrast::FRAME_BORDER_CONTRAST_MIN);
}

/// One of a plain button's fills (#1976): @p color as the theme gives it when it already reaches
/// ColorContrast::BUTTON_FILL_CONTRAST_MIN on each surface a button is drawn on -- the window, a card
/// and a popup or modal, as frameBorderFor() takes them -- and is ColorContrast::BUTTON_STATE_CONTRAST_MIN
/// from each of @p distinctFrom (the resting fill, for the hovered and pressed ones), both composited
/// over each of those surfaces, since either may be translucent. Otherwise it is
/// made opaque over the window and moved toward text_primary, in steps of
/// 1 / ColorContrast::READABLE_TINT_STEPS, until it does -- but never past the last step on which
/// text_primary, the button's label, still reaches ColorContrast::TEXT_CONTRAST_MIN: the label is
/// what names the button, so it comes first. Nord and Solarized Dark filled buttons with their popup
/// colour, so a dialog's OK was a bare word. Needs the scheme's text, window and misc colours loaded.
auto buttonFillFor(const ImVec4& color, const ColorScheme& scheme, std::span<const ImVec4> distinctFrom) -> ImVec4
{
    const ImVec4 window = ColorContrast::flattenOver(scheme.windowBg, scheme.windowBg);
    const std::array<ImVec4, 3> surfaces{
        window,
        ColorContrast::flattenOver(scheme.childBg, window),
        ColorContrast::flattenOver(scheme.popupBg, ColorContrast::flattenOver(scheme.modalWindowDimBg, window)),
    };
    const auto standsOut = [&](const ImVec4& fill)
    {
        const bool onSurfaces =
            std::ranges::all_of(surfaces,
                                [&fill](const ImVec4& surface)
                                {
                                    return ColorContrast::contrastRatio(ColorContrast::flattenOver(fill, surface), surface) >=
                                           ColorContrast::BUTTON_FILL_CONTRAST_MIN;
                                });
        // Each state against the resting fill as both are seen on every surface: a translucent fill
        // can differ enough over the window and blend into the resting one on a card or popup.
        const bool fromStates = std::ranges::all_of(
            surfaces,
            [&fill, &distinctFrom](const ImVec4& surface)
            {
                const ImVec4 shown = ColorContrast::flattenOver(fill, surface);
                return std::ranges::all_of(distinctFrom,
                                           [&shown, &surface](const ImVec4& other)
                                           {
                                               return ColorContrast::contrastRatio(shown, ColorContrast::flattenOver(other, surface)) >=
                                                      ColorContrast::BUTTON_STATE_CONTRAST_MIN;
                                           });
            });
        return onSurfaces && fromStates;
    };
    if (standsOut(color))
    {
        return color;
    }

    const ImVec4 start = ColorContrast::flattenOver(color, window);
    const ImVec4 toward = withAlpha(scheme.textPrimary, 1.0F);
    ImVec4 fill = color;
    for (int step = 1; step <= ColorContrast::READABLE_TINT_STEPS; ++step)
    {
        const float t = static_cast<float>(step) / static_cast<float>(ColorContrast::READABLE_TINT_STEPS);
        const ImVec4 mix{
            start.x + ((toward.x - start.x) * t), start.y + ((toward.y - start.y) * t), start.z + ((toward.z - start.z) * t), 1.0F};
        if (ColorContrast::contrastRatio(scheme.textPrimary, mix) < ColorContrast::TEXT_CONTRAST_MIN)
        {
            break; // One step further would cost the label its contrast: keep the last that didn't
        }
        fill = mix;
        if (standsOut(fill))
        {
            break;
        }
    }
    return fill;
}

/// The hatch of a NowBar with no reading (#1935): @p start (text_disabled) made opaque over the window,
/// then moved toward text_primary just far enough to reach ColorContrast::UNAVAILABLE_HATCH_CONTRAST_MIN
/// on each surface it is drawn on -- the bar's track (the frame fill) over the window and over a card,
/// and the window and card around it. text_disabled alone fell to 1.7:1 on the track in some bundled
/// themes, too faint to tell an N/A bar from an empty one. Needs the scheme's text, window and frame
/// colours loaded.
auto unavailableHatchFor(const ImVec4& start, const ColorScheme& scheme) -> ImVec4
{
    const ImVec4 window = ColorContrast::flattenOver(scheme.windowBg, scheme.windowBg);
    const ImVec4 card = ColorContrast::flattenOver(scheme.childBg, window);
    const std::array<ImVec4, 4> surfaces{
        window,
        card,
        ColorContrast::flattenOver(scheme.frameBg, window),
        ColorContrast::flattenOver(scheme.frameBg, card),
    };
    const ImVec4 toward = withAlpha(scheme.textPrimary, 1.0F);
    return ColorContrast::tintToContrast(
        ColorContrast::flattenOver(start, window), toward, surfaces, ColorContrast::UNAVAILABLE_HATCH_CONTRAST_MIN);
}

/// The marker of a multi-selection's primary row (#1926): @p start (ui.table.selection_primary, else
/// ui.misc.nav_highlight) made opaque over the selection fill, then moved toward text_primary just far
/// enough to reach ColorContrast::SELECTION_PRIMARY_CONTRAST_MIN on the selection fill (header) of a
/// plain row and of a striped one, the backgrounds it is drawn on. Needs the scheme's text, window,
/// header and table row colours loaded.
auto selectionPrimaryFor(const ImVec4& start, const ColorScheme& scheme) -> ImVec4
{
    const ImVec4 window = ColorContrast::flattenOver(scheme.windowBg, scheme.windowBg);
    const std::array<ImVec4, 2> surfaces{
        ColorContrast::flattenOver(scheme.header, ColorContrast::flattenOver(scheme.tableRowBg, window)),
        ColorContrast::flattenOver(scheme.header, ColorContrast::flattenOver(scheme.tableRowBgAlt, window)),
    };
    const ImVec4 toward = withAlpha(scheme.textPrimary, 1.0F);
    return ColorContrast::tintToContrast(
        ColorContrast::flattenOver(start, surfaces[0]), toward, surfaces, ColorContrast::SELECTION_PRIMARY_CONTRAST_MIN);
}

/// The Processes tree's depth guide lines (#838): @p start (ui.table.border_light) made opaque over the
/// window, then moved toward text_primary just far enough to reach ColorContrast::TREE_LINES_CONTRAST_MIN
/// on a plain and a striped row, the backgrounds they cross. Needs the scheme's text, window and table
/// row colours loaded.
auto treeLinesFor(const ImVec4& start, const ColorScheme& scheme) -> ImVec4
{
    const ImVec4 window = ColorContrast::flattenOver(scheme.windowBg, scheme.windowBg);
    const std::array<ImVec4, 2> rows{
        ColorContrast::flattenOver(scheme.tableRowBg, window),
        ColorContrast::flattenOver(scheme.tableRowBgAlt, window),
    };
    return ColorContrast::tintToContrast(
        ColorContrast::flattenOver(start, window), withAlpha(scheme.textPrimary, 1.0F), rows, ColorContrast::TREE_LINES_CONTRAST_MIN);
}

/// Builds a ColorScheme from a parsed theme document. A missing or malformed colour becomes
/// errorColor() (or its documented fallback) rather than failing the whole theme.
auto schemeFromTable(const toml::table& tbl) -> ColorScheme
{
    ColorScheme scheme{};

    // Meta
    if (const auto* meta = tbl["meta"].as_table())
    {
        scheme.name = (*meta)["name"].value_or(std::string{"Unknown"});
    }

    // Accents, after the name, which a warning for missing ones gives
    loadAccents(tbl, scheme);

    // Semantic colors
    scheme.textMuted = getColor(tbl, "semantic.text_muted");
    scheme.textError = getColor(tbl, "semantic.text_error");
    scheme.textWarning = getColor(tbl, "semantic.text_warning");
    scheme.textSuccess = getColor(tbl, "semantic.text_success");
    scheme.textInfo = getColor(tbl, "semantic.text_info");
    scheme.textPrimary = getColor(tbl, "semantic.text_primary", scheme.textInfo);
    scheme.textDisabled = getColor(tbl, "semantic.text_disabled", scheme.textMuted);
    scheme.corePerformance = getColor(tbl, "semantic.core_performance", scheme.textWarning);
    scheme.coreEfficiency = getColor(tbl, "semantic.core_efficiency", scheme.textSuccess);
    scheme.processNew = getColor(tbl, "semantic.process_new", scheme.textSuccess);
    scheme.processExiting = getColor(tbl, "semantic.process_exiting", scheme.textError);
    scheme.coreLowPower = getColor(tbl, "semantic.core_low_power", scheme.textMuted);

    // Status colors
    scheme.statusRunning = getColor(tbl, "status.running");
    scheme.statusSleeping = getColor(tbl, "status.sleeping");
    scheme.statusDiskSleep = getColor(tbl, "status.disk_sleep");
    scheme.statusZombie = getColor(tbl, "status.zombie");
    scheme.statusStopped = getColor(tbl, "status.stopped");
    scheme.statusIdle = getColor(tbl, "status.idle");

    // Chart colors
    scheme.chartCpu = getColor(tbl, "charts.cpu");
    scheme.chartMemory = getColor(tbl, "charts.memory");
    scheme.chartIo = getColor(tbl, "charts.io");
    scheme.chartIoWrite = getColor(tbl, "charts.io_write", scheme.chartMemory);

    // Network chart colors; fall back to chartCpu/chartMemory for backward compat.
    // chartMemory is a required field guaranteed to be loaded by this point, so
    // it is a safer fallback than accents[2] which could be black in malformed themes.
    scheme.chartNetTx = getColor(tbl, "charts.net_tx", scheme.chartCpu);
    scheme.chartNetRx = getColor(tbl, "charts.net_rx", scheme.chartMemory);

    // Chart fill colors: fall back to the line color at ~0.35 alpha (matching plotLineWithFill's
    // implicit fill behavior) so themes that omit fill keys get a translucent fill, not an opaque one.
    scheme.chartCpuFill = getColor(tbl, "charts.cpu_fill", withAlpha(scheme.chartCpu, (scheme.chartCpu.w * 0.35F)));
    scheme.chartMemoryFill = getColor(tbl, "charts.memory_fill", withAlpha(scheme.chartMemory, (scheme.chartMemory.w * 0.35F)));
    scheme.chartIoFill = getColor(tbl, "charts.io_fill", withAlpha(scheme.chartIo, (scheme.chartIo.w * 0.35F)));
    scheme.chartIoWriteFill = getColor(tbl, "charts.io_write_fill", withAlpha(scheme.chartIoWrite, (scheme.chartIoWrite.w * 0.35F)));
    scheme.chartNetTxFill = getColor(tbl, "charts.net_tx_fill", withAlpha(scheme.chartNetTx, (scheme.chartNetTx.w * 0.35F)));
    scheme.chartNetRxFill = getColor(tbl, "charts.net_rx_fill", withAlpha(scheme.chartNetRx, (scheme.chartNetRx.w * 0.35F)));

    // CPU breakdown
    scheme.cpuUser = getColor(tbl, "cpu_breakdown.user");
    scheme.cpuSystem = getColor(tbl, "cpu_breakdown.system");
    scheme.cpuIowait = getColor(tbl, "cpu_breakdown.iowait");
    scheme.cpuIdle = getColor(tbl, "cpu_breakdown.idle");

    // CPU breakdown fill colors (with fallback to line colors for backward compatibility)
    scheme.cpuUserFill = getColor(tbl, "cpu_breakdown.user_fill", scheme.cpuUser);
    scheme.cpuSystemFill = getColor(tbl, "cpu_breakdown.system_fill", scheme.cpuSystem);
    scheme.cpuIowaitFill = getColor(tbl, "cpu_breakdown.iowait_fill", scheme.cpuIowait);
    scheme.cpuIdleFill = getColor(tbl, "cpu_breakdown.idle_fill", scheme.cpuIdle);

    // GPU chart colors
    scheme.gpuUtilization = getColor(tbl, "charts.gpu.utilization");
    // Fill fallbacks translucent like the chart fills above, not the opaque line colour.
    scheme.gpuUtilizationFill =
        getColor(tbl, "charts.gpu.utilization_fill", withAlpha(scheme.gpuUtilization, (scheme.gpuUtilization.w * 0.35F)));
    scheme.gpuMemory = getColor(tbl, "charts.gpu.memory");
    scheme.gpuMemoryFill = getColor(tbl, "charts.gpu.memory_fill", withAlpha(scheme.gpuMemory, (scheme.gpuMemory.w * 0.35F)));
    scheme.gpuTemperature = getColor(tbl, "charts.gpu.temperature");
    scheme.gpuPower = getColor(tbl, "charts.gpu.power");
    scheme.gpuEncoder = getColor(tbl, "charts.gpu.encoder");
    scheme.gpuDecoder = getColor(tbl, "charts.gpu.decoder");
    scheme.gpuClock = getColor(tbl, "charts.gpu.clock");
    scheme.gpuClockFill = getColor(tbl, "charts.gpu.clock_fill", withAlpha(scheme.gpuClock, (scheme.gpuClock.w * 0.35F)));
    scheme.gpuFan = getColor(tbl, "charts.gpu.fan");

    // Metric roles (#1196). Each falls back to the field it borrowed before it had its own, so a
    // theme that predates them draws as it did -- except process Power, which was semantic.text_info
    // and now matches system Power (charts.cpu unless charts.power is set): Power is one colour on
    // every screen. Shared and Virtual fall back through Cached and Swap, which in turn fall back to
    // what they borrowed.
    // CPU Total is a line over the User/System bands, which are its fill, so it has no fill of its own.
    scheme.chartCpuTotal = getColor(tbl, "charts.cpu_total", scheme.chartCpu);
    const auto cached = getRoleColors(tbl, "charts.memory_cached", "charts.memory_cached_fill", scheme.chartCpu, scheme.chartCpuFill);
    scheme.chartMemoryCached = cached.line;
    scheme.chartMemoryCachedFill = cached.fill;
    const auto shared = getRoleColors(tbl, "charts.memory_shared", "charts.memory_shared_fill", cached.line, cached.fill);
    scheme.chartMemoryShared = shared.line;
    scheme.chartMemorySharedFill = shared.fill;
    const auto swap = getRoleColors(tbl, "charts.swap", "charts.swap_fill", scheme.chartIo, scheme.chartIoFill);
    scheme.chartSwap = swap.line;
    scheme.chartSwapFill = swap.fill;
    const auto virt = getRoleColors(tbl, "charts.memory_virtual", "charts.memory_virtual_fill", swap.line, swap.fill);
    scheme.chartMemoryVirtual = virt.line;
    scheme.chartMemoryVirtualFill = virt.fill;
    // Process Private and Swap (#1885) fall back to the colours they sit nearest: Shared, and system Swap.
    const auto privateBytes = getRoleColors(tbl, "charts.memory_private", "charts.memory_private_fill", shared.line, shared.fill);
    scheme.chartMemoryPrivate = privateBytes.line;
    scheme.chartMemoryPrivateFill = privateBytes.fill;
    const auto processSwap = getRoleColors(tbl, "charts.memory_swap", "charts.memory_swap_fill", swap.line, swap.fill);
    scheme.chartMemorySwap = processSwap.line;
    scheme.chartMemorySwapFill = processSwap.fill;
    const auto power = getRoleColors(tbl, "charts.power", "charts.power_fill", scheme.chartCpu, scheme.chartCpuFill);
    scheme.chartPower = power.line;
    scheme.chartPowerFill = power.fill;
    const auto battery = getRoleColors(tbl, "charts.battery", "charts.battery_fill", scheme.chartMemory, scheme.chartMemoryFill);
    scheme.chartBattery = battery.line;
    scheme.chartBatteryFill = battery.fill;
    const auto threads = getRoleColors(tbl, "charts.threads", "charts.threads_fill", scheme.chartCpu, scheme.chartCpuFill);
    scheme.chartThreads = threads.line;
    scheme.chartThreadsFill = threads.fill;
    const auto handles = getRoleColors(tbl, "charts.handles", "charts.handles_fill", scheme.chartMemory, scheme.chartMemoryFill);
    scheme.chartHandles = handles.line;
    scheme.chartHandlesFill = handles.fill;
    scheme.chartPageFaults = getColor(tbl, "charts.page_faults", scheme.accents[3]);
    scheme.chartGdi = getColor(tbl, "charts.gdi", scheme.accents[4]);

    // Chart overlays
    scheme.chartPeakLine = getColor(tbl, "charts.peak_line", scheme.textWarning);

    // Success buttons (e.g., Apply, Resume)
    scheme.successButton = getColor(tbl, "buttons.success.normal");
    scheme.successButtonHovered = getColor(tbl, "buttons.success.hovered");
    scheme.successButtonActive = getColor(tbl, "buttons.success.active");

    // Danger buttons (Terminate, Kill); default to the same reds as the close button, a step
    // darker at rest, so a theme without the section still sets them apart (#1273)
    scheme.dangerButton = getColor(tbl, "buttons.danger.normal", ImVec4(0.64F, 0.08F, 0.08F, 1.0F));
    scheme.dangerButtonHovered = getColor(tbl, "buttons.danger.hovered", ImVec4(0.8F, 0.1F, 0.1F, 1.0F));
    scheme.dangerButtonActive = getColor(tbl, "buttons.danger.active", ImVec4(0.9F, 0.2F, 0.2F, 1.0F));

    // Close button (title bar ×); defaults to conventional dark-red hover/active
    scheme.closeButtonHovered = getColor(tbl, "buttons.close.hovered", ImVec4(0.8F, 0.1F, 0.1F, 1.0F));
    scheme.closeButtonActive = getColor(tbl, "buttons.close.active", ImVec4(0.9F, 0.2F, 0.2F, 1.0F));

    // Priority slider gradient endpoints; defaults match legacy hardcoded values
    scheme.priorityHighColor = getColor(tbl, "priority.high", ImVec4(1.0F, 0.3F, 0.2F, 1.0F));
    scheme.priorityNormalColor = getColor(tbl, "priority.normal", ImVec4(0.5F, 0.8F, 0.2F, 1.0F));
    scheme.priorityLowColor = getColor(tbl, "priority.low", ImVec4(0.4F, 0.4F, 0.8F, 1.0F));
    // Badge text: white on dark themes, near-black on light; defaults to white for safety
    scheme.priorityBadgeTextColor = getColor(tbl, "priority.badge_text_color", ImVec4(1.0F, 1.0F, 1.0F, 1.0F));

    // Window colors
    scheme.windowBg = getColor(tbl, "ui.window.background");
    scheme.childBg = getColor(tbl, "ui.window.child_background");
    scheme.popupBg = getColor(tbl, "ui.window.popup_background");
    scheme.border = getColor(tbl, "ui.window.border");
    scheme.borderShadow = getColor(tbl, "ui.window.border_shadow", scheme.border);

    // Frame colors
    scheme.frameBg = getColor(tbl, "ui.frame.background");
    scheme.frameBgHovered = getColor(tbl, "ui.frame.background_hovered");
    scheme.frameBgActive = getColor(tbl, "ui.frame.background_active");

    // Title bar colors
    scheme.titleBg = getColor(tbl, "ui.title.background");
    scheme.titleBgActive = getColor(tbl, "ui.title.background_active");
    scheme.titleBgCollapsed = getColor(tbl, "ui.title.background_collapsed");

    // Bar colors
    scheme.menuBarBg = getColor(tbl, "ui.bars.menu");
    scheme.statusBarBg = getColor(tbl, "ui.bars.status");

    // Scrollbar colors
    scheme.scrollbarBg = getColor(tbl, "ui.scrollbar.background");
    scheme.scrollbarGrab = getColor(tbl, "ui.scrollbar.grab");
    scheme.scrollbarGrabHovered = getColor(tbl, "ui.scrollbar.grab_hovered");
    scheme.scrollbarGrabActive = getColor(tbl, "ui.scrollbar.grab_active");

    // Control colors
    scheme.checkMark = getColor(tbl, "ui.controls.check_mark");
    scheme.sliderGrab = getColor(tbl, "ui.controls.slider_grab");
    scheme.sliderGrabActive = getColor(tbl, "ui.controls.slider_grab_active");

    // Button colors
    scheme.button = getColor(tbl, "ui.button.normal");
    scheme.buttonHovered = getColor(tbl, "ui.button.hovered");
    scheme.buttonActive = getColor(tbl, "ui.button.active");

    // Header colors
    scheme.header = getColor(tbl, "ui.header.normal");
    scheme.headerHovered = getColor(tbl, "ui.header.hovered");
    scheme.headerActive = getColor(tbl, "ui.header.active");

    // Separator colors
    scheme.separator = getColor(tbl, "ui.separator.normal");
    scheme.separatorHovered = getColor(tbl, "ui.separator.hovered");
    scheme.separatorActive = getColor(tbl, "ui.separator.active");

    // Resize grip colors
    scheme.resizeGrip = getColor(tbl, "ui.resize_grip.normal");
    scheme.resizeGripHovered = getColor(tbl, "ui.resize_grip.hovered");
    scheme.resizeGripActive = getColor(tbl, "ui.resize_grip.active");

    // Tab colors
    scheme.tab = getColor(tbl, "ui.tab.normal");
    scheme.tabHovered = getColor(tbl, "ui.tab.hovered");
    scheme.tabSelected = getColor(tbl, "ui.tab.active");
    scheme.tabSelectedOverline = getColor(tbl, "ui.tab.active_overline");
    scheme.tabDimmed = getColor(tbl, "ui.tab.unfocused");
    scheme.tabDimmedSelected = getColor(tbl, "ui.tab.unfocused_active");
    scheme.tabDimmedSelectedOverline = getColor(tbl, "ui.tab.unfocused_active_overline");

    // Docking colors
    scheme.dockingPreview = getColor(tbl, "ui.docking.preview");
    scheme.dockingEmptyBg = getColor(tbl, "ui.docking.empty_background");

    // Plot colors
    // Grid lines were the window border, which nearly vanished on the plot (1.01:1 on Tokyo Night).
    // Themes without their own grid colour keep that behaviour (#1191).
    scheme.plotGrid = getColor(tbl, "ui.plot.grid", scheme.border);
    scheme.plotLines = getColor(tbl, "ui.plot.lines");
    scheme.plotLinesHovered = getColor(tbl, "ui.plot.lines_hovered");
    scheme.plotHistogram = getColor(tbl, "ui.plot.histogram");
    scheme.plotHistogramHovered = getColor(tbl, "ui.plot.histogram_hovered");

    // Table colors
    scheme.tableHeaderBg = getColor(tbl, "ui.table.header_background");
    scheme.tableBorderStrong = getColor(tbl, "ui.table.border_strong");
    scheme.tableBorderLight = getColor(tbl, "ui.table.border_light");
    scheme.tableRowBg = getColor(tbl, "ui.table.row_background");
    scheme.tableRowBgAlt = getColor(tbl, "ui.table.row_background_alt");

    // Misc UI colors
    scheme.textSelectedBg = getColor(tbl, "ui.misc.text_selected_background");
    scheme.dragDropTarget = getColor(tbl, "ui.misc.drag_drop_target");
    scheme.navHighlight = getColor(tbl, "ui.misc.nav_highlight");
    scheme.navWindowingHighlight = getColor(tbl, "ui.misc.nav_windowing_highlight");
    scheme.navWindowingDimBg = getColor(tbl, "ui.misc.nav_windowing_dim_background");
    scheme.modalWindowDimBg = getColor(tbl, "ui.misc.modal_window_dim_background");

    // Control outlines (#1923), after the window, text and modal-backdrop colours they are fitted to.
    scheme.frameBorder = frameBorderFor(getColor(tbl, "ui.frame.border", scheme.border), scheme);
    // Button fills (#1976), likewise: the resting fill first, then hovered and pressed kept apart from it.
    scheme.button = buttonFillFor(scheme.button, scheme, {});
    const std::array<ImVec4, 1> resting{scheme.button};
    scheme.buttonHovered = buttonFillFor(scheme.buttonHovered, scheme, resting);
    scheme.buttonActive = buttonFillFor(scheme.buttonActive, scheme, resting);
    // The N/A NowBar hatch (#1935), fitted to the frame fill it is drawn on and the surfaces round it.
    scheme.unavailableHatch = unavailableHatchFor(scheme.textDisabled, scheme);
    // The primary row's marker (#1926), after the header, table row and focus colours it is fitted to.
    scheme.selectionPrimary = selectionPrimaryFor(getColor(tbl, "ui.table.selection_primary", scheme.navHighlight), scheme);
    // The tree's guide lines (#838), fitted to the table rows they cross.
    scheme.treeLines = treeLinesFor(scheme.tableBorderLight, scheme);

    // Inline meters (#1528), last: their fallbacks are fitted to the rows they are drawn on.
    scheme.processMeterLow = tbl.at_path("process_meter.low") ? getColor(tbl, "process_meter.low")
                                                              : readableMeterFill(scheme.textWarning, PROCESS_METER_LOW_ALPHA, scheme);
    scheme.processMeterHigh = tbl.at_path("process_meter.high") ? getColor(tbl, "process_meter.high")
                                                                : readableMeterFill(scheme.textError, PROCESS_METER_HIGH_ALPHA, scheme);

    return scheme;
}

} // namespace

namespace
{

/// Calls @p onFile for each theme file in @p themesDir, with error_code overloads throughout so nothing throws out of
/// UILayer::onAttach (#1127). Returns why a folder that's there couldn't be listed, or listed
/// to its end (#5124); a folder that isn't there is only logged, as an optional one is normal.
template<typename OnFile>
[[nodiscard]] auto forEachThemeFile(const std::filesystem::path& themesDir, const OnFile& onFile) -> std::optional<std::string>
{
    std::error_code ec;
    if (!std::filesystem::is_directory(themesDir, ec))
    {
        spdlog::warn("Themes directory does not exist or can't be read: {}", Core::pathToUtf8(themesDir));
        return std::nullopt;
    }

    std::filesystem::directory_iterator it(themesDir, ec);
    if (ec)
    {
        spdlog::warn("Can't list themes directory {}: {}", Core::pathToUtf8(themesDir), Core::errorCodeText(ec));
        return Core::errorCodeText(ec);
    }
    for (const std::filesystem::directory_iterator end; !ec && it != end; it.increment(ec))
    {
        std::error_code fileEc;
        if (it->is_regular_file(fileEc) && it->path().extension() == ".toml")
        {
            onFile(it->path());
        }
    }
    if (ec)
    {
        spdlog::warn("Stopped listing themes directory {}: {}", Core::pathToUtf8(themesDir), Core::errorCodeText(ec));
        return Core::errorCodeText(ec);
    }
    return std::nullopt;
}

} // namespace

auto ThemeLoader::discoverThemes(const std::filesystem::path& themesDir) -> std::vector<ThemeInfo>
{
    // The themes loadDirectory() loads, which is what the app lists: one path for both, so a test of either covers it.
    std::vector<ThemeInfo> themes;
    for (LoadedTheme& theme : loadDirectory(themesDir))
    {
        themes.push_back(std::move(theme.info));
    }
    return themes;
}

auto ThemeLoader::loadDirectory(const std::filesystem::path& themesDir) -> std::vector<LoadedTheme>
{
    return loadDirectoryWithProblems(themesDir).themes;
}

namespace
{

/// The theme file at @p path, read by its own path (#4315: parse_file() opened the UTF-8 name, which for a lone
/// surrogate names another file) and parsed once (#4429); nothing logged.
[[nodiscard]] std::expected<LoadedTheme, ThemeLoadProblem> readTheme(const std::filesystem::path& path)
{
    const std::optional<std::string> text = Core::readWholeFile(path);
    if (!text.has_value())
    {
        return std::unexpected(
            ThemeLoadProblem{.path = path, .kind = ThemeLoadProblem::Kind::Unreadable, .reason = "the file couldn't be opened"});
    }
    return ThemeLoader::parseTheme(*text, path);
}

/// What loadThemeFile() logs for @p theme: the problem, or the line the release smoke check looks for.
void logThemeRead(const std::expected<LoadedTheme, ThemeLoadProblem>& theme, const std::filesystem::path& path)
{
    if (!theme.has_value())
    {
        spdlog::error("{}", ThemeLoader::problemLogText(theme.error()));
        return;
    }
    // The release smoke check looks for this line.
    spdlog::info("Loaded theme: {} from {}", theme->scheme.name, Core::pathToUtf8(path));
}

} // namespace

auto ThemeLoader::loadDirectoryWithProblems(const std::filesystem::path& themesDir) -> ThemeDirectoryLoad
{
    ThemeDirectoryLoad load;
    load.folderProblem = forEachThemeFile(themesDir,
                                          [&load](const std::filesystem::path& path)
                                          {
                                              auto theme = readTheme(path);
                                              logThemeRead(theme, path);
                                              if (theme.has_value())
                                              {
                                                  load.themes.push_back(std::move(*theme));
                                              }
                                              else
                                              {
                                                  load.problems.push_back(std::move(theme.error()));
                                              }
                                          });
    ThemeCatalog::sortByName(load.themes, &LoadedTheme::info); // As discoverThemes() sorts, by name
    return load;
}

auto ThemeLoader::problemLogText(const ThemeLoadProblem& problem) -> std::string
{
    const std::string path = Core::pathToUtf8(problem.path);
    switch (problem.kind)
    {
    case ThemeLoadProblem::Kind::Unreadable:
        return std::format("Failed to read theme {}: it couldn't be opened", path);
    case ThemeLoadProblem::Kind::Unparsable:
        return std::format("Failed to parse theme {}: {}", path, problem.reason);
    case ThemeLoadProblem::Kind::Invalid:
        break;
    }
    return std::format("Failed to load theme {}: {}", path, problem.reason);
}

auto ThemeLoader::problemText(const ThemeLoadProblem& problem) -> std::string
{
    // The file's name, as valid UTF-8 (#4327): the folder is the one Open Themes Folder opens.
    return std::format("{} couldn't be loaded: {}", Domain::sanitizedUtf8(Core::pathToUtf8(problem.path.filename())), problem.reason);
}

auto ThemeLoader::folderProblemText(std::string_view reason) -> std::string
{
    return std::format("Your themes folder couldn't be read: {}", reason);
}

auto ThemeLoader::userThemesSkippedMessage(const std::filesystem::path& userThemesDir, const std::error_code& error) -> std::string
{
    return "Skipping user themes in " + Core::pathToUtf8(userThemesDir) + ": " + Core::errorCodeText(error);
}

namespace
{

/// A theme's metadata from its parsed table @p tbl, read from @p path.
[[nodiscard]] ThemeInfo themeInfoOf(const toml::table& tbl, const std::filesystem::path& path)
{
    ThemeInfo info;
    info.path = path;
    // The file name without its extension, as valid UTF-8 (#4327, D1): the id is saved in config.toml when the theme is
    // chosen. A name that isn't valid UTF-8 gets U+FFFD in its id, as a lone surrogate does on Windows (#4315), so the
    // id saved is the one the next run lists again, and the theme is still read by its own path.
    info.id = Domain::sanitizedUtf8(Core::pathToUtf8(path.stem()));
    // Index through node_view, which is null-safe: table::get() returns nullptr for a missing key, and calling
    // value_or() on that crashed at startup (#1095).
    if (const auto* meta = tbl["meta"].as_table())
    {
        info.name = (*meta)["name"].value_or(info.id);
        info.description = (*meta)["description"].value_or(std::string{});
    }
    else
    {
        info.name = info.id;
    }
    return info;
}

/// The one TOML parse of a theme's text (#5223): parseTheme() and loadThemeInfoFromString() both read through it, so a
/// file that doesn't parse is reported the same way whichever reads it.
[[nodiscard]] auto parseThemeTable(std::string_view tomlText, const std::filesystem::path& path)
    -> std::expected<toml::table, ThemeLoadProblem>
{
    try
    {
        return toml::parse(tomlText, Core::pathToUtf8(path));
    }
    catch (const toml::parse_error& err)
    {
        return std::unexpected(ThemeLoadProblem{
            .path = path,
            .kind = ThemeLoadProblem::Kind::Unparsable,
            .reason = std::format("line {}: {}", err.source().begin.line, err.description()),
        });
    }
}

} // namespace

auto ThemeLoader::loadThemeInfoFromString(std::string_view tomlText, const std::filesystem::path& path) -> std::optional<ThemeInfo>
{
    // The metadata only, for a quick parse. discoverThemes() lists only themes that also load fully (#5124), so a theme
    // whose colours are wrong is reported, not listed.
    auto table = parseThemeTable(tomlText, path);
    if (!table.has_value())
    {
        spdlog::error("{}", problemLogText(table.error()));
        return std::nullopt;
    }
    return themeInfoOf(*table, path);
}

auto ThemeLoader::parseTheme(std::string_view tomlText, const std::filesystem::path& path) -> std::expected<LoadedTheme, ThemeLoadProblem>
{
    auto table = parseThemeTable(tomlText, path);
    if (!table.has_value())
    {
        return std::unexpected(std::move(table.error()));
    }
    try
    {
        return LoadedTheme{.info = themeInfoOf(*table, path), .scheme = schemeFromTable(*table)};
    }
    catch (const std::exception& ex)
    {
        return std::unexpected(ThemeLoadProblem{.path = path, .kind = ThemeLoadProblem::Kind::Invalid, .reason = ex.what()});
    }
}

auto ThemeLoader::loadFromString(std::string_view tomlText, const std::filesystem::path& path) -> std::expected<LoadedTheme, std::string>
{
    return parseTheme(tomlText, path).transform_error([](const ThemeLoadProblem& problem) { return problemLogText(problem); });
}

auto ThemeLoader::loadThemeInfo(const std::filesystem::path& path) -> std::optional<ThemeInfo>
{
    // Read by the path itself, then parsed (#4315): parse_file() opened the UTF-8 name, which for a lone surrogate
    // names another file.
    const std::optional<std::string> text = Core::readWholeFile(path);
    if (!text.has_value())
    {
        spdlog::error("Failed to read theme {}: it couldn't be opened", Core::pathToUtf8(path));
        return std::nullopt;
    }
    return loadThemeInfoFromString(*text, path);
}

auto ThemeLoader::loadThemeFile(const std::filesystem::path& path) -> std::optional<LoadedTheme>
{
    auto theme = readTheme(path);
    logThemeRead(theme, path);
    if (!theme.has_value())
    {
        return std::nullopt;
    }
    return std::move(*theme);
}

auto ThemeLoader::loadTheme(const std::filesystem::path& path) -> std::optional<ColorScheme>
{
    // The file as loadDirectory() reads each one, so a test of this covers the app's path.
    std::optional<LoadedTheme> theme = loadThemeFile(path);
    if (!theme.has_value())
    {
        return std::nullopt;
    }
    return std::move(theme->scheme);
}

auto ThemeLoader::loadThemeFromString(std::string_view tomlText, std::string_view sourceName) -> std::optional<ColorScheme>
{
    // parseTheme(), the parser loadTheme() and the folder loads use (#5223), with its problem logged as theirs is.
    auto theme = parseTheme(tomlText, Core::utf8ToPath(sourceName));
    if (!theme.has_value())
    {
        spdlog::error("{}", problemLogText(theme.error()));
        return std::nullopt;
    }
    return std::move(theme->scheme);
}

// NOLINTEND(misc-include-cleaner)
} // namespace UI
