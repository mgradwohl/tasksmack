#pragma once

#include "Core/WindowConstants.h"
#include "Core/WindowGeometry.h"

#include <SDL3/SDL_events.h>
#include <SDL3/SDL_video.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <concepts>
#include <cstdint>
#include <optional>
#include <ranges>
#include <span>
#include <utility>

namespace App
{

enum class ResizeEdge : std::uint8_t
{
    None,
    Left,
    Right,
    Top,
    Bottom,
    TopLeft,
    TopRight,
    BottomLeft,
    BottomRight,
};

// The title bar's height is not computed here. It is specified in points in UILayer, converted once
// against the display scale and stored on Theme (see Theme::titleBarHeightPx), for two reasons.
//
// It must be independent of the application's Font Size setting: the title bar is chrome, not
// content, its label is drawn in the fixed Sixtyfour display font, and its icon and window buttons
// are sized from this height, so tying it to the body font made the icon and buttons balloon when
// the user picked a larger font -- which is not how a window frame behaves on either platform.
//
// It must also be answerable outside an ImGui frame, which fixes a latent bug rather than only a
// cosmetic one. SDL calls hitTestCallback() with no frame in flight, and that callback needs this
// height to decide what is a drag region and what is a resize edge. A body-font-derived height
// queried there returned a 6px title bar (ImGui::GetFontSize() is 0 with no font pushed), so drag
// and resize hit-testing was computed against nonsense.
//
// Everything below takes that height as a parameter and touches no ImGui state, so it is valid at
// any time.

/// Size of the square application icon drawn at the left of the title bar.
///
/// Inset from the bar height so the icon never touches the window edge. Clamped at zero because a
/// degenerate bar height would otherwise ask ImGui::Image() for a negative extent.
[[nodiscard]] inline auto computeTitleBarIconSize(const float titleBarHeightPx, const float insetPx) -> float
{
    return std::max(0.0F, titleBarHeightPx - insetPx);
}

/// Pixel sizes of the bundled application icon, assets/icons/tasksmack-<size>.png, ascending.
inline constexpr std::array<int, 7> APP_ICON_PIXEL_SIZES{16, 24, 32, 48, 64, 128, 256};

/// Which bundled icon to draw at @p drawnPx framebuffer pixels: the smallest at least that large,
/// so it is only ever scaled down, or the largest when none is (#1169). The title bar always loaded
/// the 32 px icon, which was upscaled -- and blurred -- to about 45 px at 150 % and 60 px at 200 %.
///
/// @param drawnPx    The icon's drawn size in framebuffer pixels (window units times the pixel
///                   density). A non-finite or non-positive size selects the smallest icon.
/// @param available  The sizes there are, ascending and not empty.
[[nodiscard]] constexpr auto selectIconPixelSize(const float drawnPx, std::span<const int> available) -> int
{
    for (const int size : available)
    {
        // Not `size >= drawnPx` alone: a NaN would fail every comparison and fall through to the largest.
        if (!(drawnPx > 0.0F) || static_cast<float>(size) >= drawnPx)
        {
            return size;
        }
    }
    return available.back();
}

/// Width of one window control button (minimize / maximize / close).
///
/// Proportional to the bar height so the controls keep their aspect as the bar scales with display
/// density, instead of staying at a fixed pixel width that is too small on a HiDPI display.
[[nodiscard]] inline auto computeTitleBarButtonWidth(const float titleBarHeightPx, const float aspect) -> float
{
    return std::max(0.0F, titleBarHeightPx * aspect);
}

/// Font size at which one glyph must be drawn for its ink to come out the same size as a reference
/// glyph drawn at `referenceSizePx`.
///
/// Font Awesome's control glyphs do not all fill their em box. Measured from fa-solid-900.ttf, every
/// one of window-minimize, window-maximize, window-restore and circle-question spans the full
/// 1.000 em of ink width, and gear 0.953 em, but fa-xmark spans only 0.625 em. Drawn at one shared
/// font size the close button's X therefore comes out 37% smaller than the icons beside it and reads
/// as a lighter, different control. Rather than hard-code that ratio -- which would silently go
/// stale if the icon font were replaced or restyled -- callers measure both glyphs' ink from the
/// baked font and pass the measurements here.
///
/// Match on ink *width*, not height: the heights disagree between glyphs that are equally wide
/// (window-maximize is 0.875 em tall against window-restore's 1.000 em), and the maximize button
/// swaps between those two with the window state, so a height reference taken from it would resize
/// the close button every time the window is maximized.
///
/// @param referenceSizePx  Font size the reference glyph is drawn at.
/// @param referenceInkPx   Reference glyph's ink width at that size.
/// @param glyphInkPx       This glyph's ink width at that same size.
/// @return Font size for this glyph, or referenceSizePx if either measurement is unusable.
[[nodiscard]] inline auto computeMatchedGlyphSize(const float referenceSizePx, const float referenceInkPx, const float glyphInkPx) -> float
{
    if (referenceSizePx <= 0.0F || referenceInkPx <= 0.0F || glyphInkPx <= 0.0F)
    {
        return std::max(0.0F, referenceSizePx);
    }
    return referenceSizePx * (referenceInkPx / glyphInkPx);
}

/// Width of the strip along each window edge that starts a resize, at a 1.0 display scale.
inline constexpr float RESIZE_BORDER_REFERENCE_PX = 8.0F;

/// Width of the resize strip at the given display scale, in whole pixels.
///
/// The window is borderless, so this strip is the only resize affordance it has. As a fixed 8px it
/// was compared against coordinates in which the title bar is display-scaled, so at 175-200% it was
/// half the physical size it is at 100% (#970). Scaled, it is a constant physical size like the bar.
/// Never thinner than the reference: a scale below 1.0 must not shrink an already small target.
///
/// @param displayScale  UI scale in window units (UI::windowUnitScale); 1.0 at 96 DPI.
[[nodiscard]] inline auto computeResizeBorderThickness(const float displayScale) -> float
{
    const float scale = (std::isfinite(displayScale) && displayScale > 1.0F) ? displayScale : 1.0F;
    return std::round(RESIZE_BORDER_REFERENCE_PX * scale);
}

/// How many buttons the title bar always draws at its right: About, Help, Alerts and Settings, then a gap, then
/// Minimize, Maximize and Close (#1600 gave About its own button, #5170 Alerts). The update button (#3373), left of
/// About, is drawn only where the update check is offered, and is not counted here.
inline constexpr int TITLE_BAR_BUTTON_COUNT = 7;

/// Width the title bar's own content needs: the icon, the wordmark, and the TITLE_BAR_BUTTON_COUNT
/// buttons, one more with @p updateButton, with the gaps the bar draws between them.
///
/// Every input is a size the bar has already computed for drawing, so the minimum window width
/// derived from this cannot drift from what is actually on screen.
///
/// @param edgeMarginPx    Left margin before the icon.
/// @param iconSizePx      Width of the application icon.
/// @param titleGapPx      Gap between the icon and the wordmark; reused between wordmark and buttons.
/// @param wordmarkWidthPx Measured width of the "TaskSmack" wordmark; 0 before it has been drawn.
/// @param buttonWidthPx   Width of one title-bar button.
/// @param separatorGapPx  Gap between the app buttons and the three window buttons.
/// @param updateButton    Whether the bar draws the update button too (#3373).
[[nodiscard]] inline auto computeTitleBarContentWidth(const float edgeMarginPx,
                                                      const float iconSizePx,
                                                      const float titleGapPx,
                                                      const float wordmarkWidthPx,
                                                      const float buttonWidthPx,
                                                      const float separatorGapPx,
                                                      const bool updateButton = false) -> float
{
    const auto BUTTON_COUNT = static_cast<float>(TITLE_BAR_BUTTON_COUNT + (updateButton ? 1 : 0));
    const auto atLeastZero = [](const float value)
    {
        return (std::isfinite(value) && value > 0.0F) ? value : 0.0F;
    };

    const float leading = atLeastZero(edgeMarginPx) + atLeastZero(iconSizePx) + atLeastZero(titleGapPx) + atLeastZero(wordmarkWidthPx);
    const float trailing = (atLeastZero(buttonWidthPx) * BUTTON_COUNT) + atLeastZero(separatorGapPx);
    return leading + atLeastZero(titleGapPx) + trailing;
}

/// Smallest size the window may be resized to.
struct WindowMinimumSize
{
    int width = Core::WINDOW_MIN_DIMENSION;
    int height = Core::WINDOW_MIN_DIMENSION;

    friend constexpr auto operator==(const WindowMinimumSize&, const WindowMinimumSize&) -> bool = default;
};

/// Narrowest a plot beside its NowBar column may get, in ems: below this the Overview's charts are
/// a sliver next to their bars (#1207).
inline constexpr float MIN_PLOT_WIDTH_EM = 15.0F;

/// Widest content the window has to show without clipping or overlap, in pixels (#1207): the
/// Processes toolbar row (filter, clear button, process count and the tree-view toggle on one
/// line), or a NowBar column plus MIN_PLOT_WIDTH_EM of plot, whichever is wider, plus the
/// horizontal chrome around the content (gutters and padding).
///
/// @param processesToolbarWidthPx  Width the Processes toolbar row needs; 0 if not known.
/// @param nowBarColumnWidthPx      Width of the Overview's NowBar column with the cell padding that
///                                 separates it from the plot; 0 if not known.
/// @param emPx                     One em, i.e. ImGui::GetFontSize().
/// @param horizontalChromePx       Gutters and padding left and right of the content.
[[nodiscard]] inline auto computeContentMinimumWidth(const float processesToolbarWidthPx,
                                                     const float nowBarColumnWidthPx,
                                                     const float emPx,
                                                     const float horizontalChromePx) -> float
{
    const auto atLeastZero = [](const float value)
    {
        return (std::isfinite(value) && value > 0.0F) ? value : 0.0F;
    };
    const float chartRow = atLeastZero(nowBarColumnWidthPx) + (MIN_PLOT_WIDTH_EM * atLeastZero(emPx));
    return std::max(atLeastZero(processesToolbarWidthPx), chartRow) + atLeastZero(horizontalChromePx);
}

/// Style metrics the main tab bar lays its tabs out with, in pixels (#1939).
struct MainTabBarStyle
{
    float framePaddingXPx; ///< FramePadding.x pushed for the bar: either side of each label.
    float tabSpacingPx;    ///< ImGuiStyle::ItemInnerSpacing.x: the gap between two tabs.
    float minTabWidthPx;   ///< ImGuiStyle::TabMinWidthBase: no tab is narrower.
    float maxTabWidthPx;   ///< ImGui's widest tab, 20 ems (TabBarCalcMaxTabWidth()); 0: no cap.
    float insetPx;         ///< The bar's inset either side, the content gutter (ShellMetrics::CONTENT_PADDING_H).
};

/// Width the main tab bar needs to show every tab whole, its insets either side included (#1939):
/// each tab as ImGui sizes a tab with no close button (TabItemCalcSize(): the label, frame padding
/// either side and one pixel, at most maxTabWidthPx and at least minTabWidthPx), the spacing between
/// them, and the inset on the left and the right. Narrower than this, ImGui shrinks the tabs and cuts
/// their labels short. Unusable widths and metrics count as 0.
///
/// @param labelWidthsPx  Each tab's visible label (ImGui::CalcTextSize(label, nullptr, true).x): any
///                       range of floats, so a caller can measure the labels as it goes, without a buffer.
/// @param style          The bar's metrics.
/// @return 0 with no tabs.
template<std::ranges::input_range LabelWidths>
    requires std::convertible_to<std::ranges::range_reference_t<LabelWidths>, float>
[[nodiscard]] auto computeMainTabBarWidth(LabelWidths labelWidthsPx, const MainTabBarStyle& style) -> float
{
    const auto atLeastZero = [](const float value)
    {
        return (std::isfinite(value) && value > 0.0F) ? value : 0.0F;
    };
    const float maxTab = atLeastZero(style.maxTabWidthPx);
    float width = 0.0F;
    bool first = true;
    for (const float labelWidth : labelWidthsPx)
    {
        float tab = atLeastZero(labelWidth) + (atLeastZero(style.framePaddingXPx) * 2.0F) + 1.0F;
        if (maxTab > 0.0F)
        {
            tab = std::min(tab, maxTab);
        }
        width += std::max(tab, atLeastZero(style.minTabWidthPx)) + (first ? 0.0F : atLeastZero(style.tabSpacingPx));
        first = false;
    }
    return first ? 0.0F : width + (atLeastZero(style.insetPx) * 2.0F);
}

/// The vertical pieces the window has to show at its shortest (#1278), in pixels.
struct ContentMinimumHeightParts
{
    float titleBarPx;  ///< The custom title bar; 0 with native decorations (outside the client area).
    float mainTabsPx;  ///< The main tab strip, with the padding above and below it.
    float subTabsPx;   ///< A panel's sub-tab strip (Overview / CPU Cores / ...) and the gap below it.
    float chartPx;     ///< The tallest tab's first chart block, from computeTallestFirstChartBlock().
    float statusBarPx; ///< The status bar.
    float chromePx;    ///< Padding above and below the content area.
};

/// Style metrics a tab's first history chart is laid out with, in pixels (#1278).
struct ChartBlockStyle
{
    float textLineWithSpacingPx;    ///< ImGui::GetTextLineHeightWithSpacing(): a heading or text line.
    float frameHeightWithSpacingPx; ///< ImGui::GetFrameHeightWithSpacing() at the tab body's frame
                                    ///< padding: a collapsing header or a combo row.
    float itemSpacingYPx;           ///< ImGuiStyle::ItemSpacing.y: an ImGui::Spacing(), and the gap after the chart.
    float cellPaddingYPx;           ///< ImGuiStyle::CellPadding.y: renderHistoryWithNowBars() lays the plot out
                                    ///< in a table that keeps it above and below the row, even when compact.
    float plotMinHeightPx;          ///< The plot at UI::Widgets::historyPlotMinHeight(), whole pixels.
};

/// What a tab draws above its first history chart (#1278).
struct ChartBlockLead
{
    int textLines; ///< Lines of text, the chart's own heading included.
    int frameRows; ///< Framed rows: a collapsing header, a combo.
    int spacings;  ///< ImGui::Spacing() calls.
};

/// System Overview: the CPU summary line, with process count and uptime wrapped onto a line of their
/// own when the window is narrow, a Spacing(), then the "CPU Usage" heading.
inline constexpr ChartBlockLead OVERVIEW_FIRST_CHART_LEAD{.textLines = 3, .frameRows = 0, .spacings = 1};
/// System GPU, one adapter expanded: "GPU Monitoring (1 GPU)", a Spacing(), the adapter's
/// collapsing header, then the "GPU Core & Video" heading (GpuSection::renderGpuSection()).
inline constexpr ChartBlockLead GPU_FIRST_CHART_LEAD{.textLines = 2, .frameRows = 1, .spacings = 1};
/// Network and I/O: the interface combo row, a Spacing(), then the "Network Throughput" heading.
inline constexpr ChartBlockLead NETWORK_FIRST_CHART_LEAD{.textLines = 1, .frameRows = 1, .spacings = 1};

/// Height a tab needs to show its first history chart whole, from the top of its body: what it draws
/// above the chart, then the chart's table (cell padding above and below a plot at its minimum) and
/// the item spacing after it. Unusable metrics and negative counts count as 0.
[[nodiscard]] inline auto computeChartBlockHeight(const ChartBlockStyle& style, const ChartBlockLead& lead) -> float
{
    const auto atLeastZero = [](const float value)
    {
        return (std::isfinite(value) && value > 0.0F) ? value : 0.0F;
    };
    const auto count = [](const int n)
    {
        return static_cast<float>(std::max(n, 0));
    };
    const float above = (count(lead.textLines) * atLeastZero(style.textLineWithSpacingPx)) +
                        (count(lead.frameRows) * atLeastZero(style.frameHeightWithSpacingPx)) +
                        (count(lead.spacings) * atLeastZero(style.itemSpacingYPx));
    const float chart = (atLeastZero(style.cellPaddingYPx) * 2.0F) + atLeastZero(style.plotMinHeightPx) + atLeastZero(style.itemSpacingYPx);
    return above + chart;
}

/// The first chart block of whichever system tab needs the most height above its first chart, so
/// that the minimum window height shows one whole chart on every one of them (#1278). The GPU tab,
/// with its title line and adapter header, is the tallest at every style the theme produces.
[[nodiscard]] inline auto computeTallestFirstChartBlock(const ChartBlockStyle& style) -> float
{
    return std::max({
        computeChartBlockHeight(style, OVERVIEW_FIRST_CHART_LEAD),
        computeChartBlockHeight(style, GPU_FIRST_CHART_LEAD),
        computeChartBlockHeight(style, NETWORK_FIRST_CHART_LEAD),
    });
}

/// The first-chart part of the minimum window height: the estimated tallest block
/// (computeTallestFirstChartBlock()), or what the tabs measured around and above their first chart
/// (UI::Widgets::currentFirstPlotNonPlotHeight()) plus the plot at its minimum, whichever is
/// taller. The estimate covers a tab that has not been shown yet; the measurement covers what an
/// estimate cannot know -- a value strip wrapped onto extra rows in a narrow window (#1370 review).
///
/// @param estimatedBlockPx   From computeTallestFirstChartBlock().
/// @param measuredNonPlotPx  The tallest measured non-plot height; 0 (or unusable) when none yet.
/// @param plotMinHeightPx    The plot at UI::Widgets::historyPlotMinHeight(), whole pixels.
[[nodiscard]] inline auto computeFirstChartBudget(const float estimatedBlockPx, const float measuredNonPlotPx, const float plotMinHeightPx)
    -> float
{
    const auto atLeastZero = [](const float value)
    {
        return (std::isfinite(value) && value > 0.0F) ? value : 0.0F;
    };
    const float measured = atLeastZero(measuredNonPlotPx);
    const float measuredBlock = (measured > 0.0F) ? measured + atLeastZero(plotMinHeightPx) : 0.0F;
    return std::max(atLeastZero(estimatedBlockPx), measuredBlock);
}

/// Shortest content the window has to show without clipping it, in pixels (#1278): the title bar,
/// the tab strips, one history chart at its minimum height (UI::Widgets::historyPlotMinHeight())
/// and the status bar. Below that a tab cannot show even one whole chart, so the window may not be
/// made shorter -- the height counterpart of computeContentMinimumWidth(). Unusable parts count as 0.
[[nodiscard]] inline auto computeContentMinimumHeight(const ContentMinimumHeightParts& parts) -> float
{
    const auto atLeastZero = [](const float value)
    {
        return (std::isfinite(value) && value > 0.0F) ? value : 0.0F;
    };
    return atLeastZero(parts.titleBarPx) + atLeastZero(parts.mainTabsPx) + atLeastZero(parts.subTabsPx) + atLeastZero(parts.chartPx) +
           atLeastZero(parts.statusBarPx) + atLeastZero(parts.chromePx);
}

/// Smallest size the window may take: the base minimum at the display's scale, and never narrower
/// than the title bar's own content or the panels' content, nor shorter than the panels' content.
///
/// The base minimum was 200 units at every scale, but the title bar is display-scaled: its five
/// buttons alone need about 197px at 100% and about 393px at 200%. So the window could be dragged
/// narrower than its own title bar, and the buttons were drawn over the wordmark (#970). The panels
/// are font-scaled too: at 200 units the Processes toolbar collided and the Overview's plots were
/// about 50px wide (#1207). The height stayed the scaled base (300px at 150%), which at the larger
/// fonts did not hold the tab strips, one chart at its minimum and the status bar (#1278).
///
/// @param displayScale             UI scale in window units (UI::windowUnitScale); 1.0 at 96 DPI.
/// @param titleBarContentWidthPx   From computeTitleBarContentWidth(); 0 if not yet known.
/// @param contentMinimumWidthPx    From computeContentMinimumWidth(); 0 if not yet known.
/// @param contentMinimumHeightPx   From computeContentMinimumHeight(); 0 if not yet known (#1278).
[[nodiscard]] inline auto computeMinimumWindowSize(const float displayScale,
                                                   const float titleBarContentWidthPx,
                                                   const float contentMinimumWidthPx = 0.0F,
                                                   const float contentMinimumHeightPx = 0.0F) -> WindowMinimumSize
{
    const float scale = (std::isfinite(displayScale) && displayScale > 1.0F) ? displayScale : 1.0F;
    const auto atLeastZero = [](const float value)
    {
        return (std::isfinite(value) && value > 0.0F) ? value : 0.0F;
    };
    const float content = std::max(atLeastZero(titleBarContentWidthPx), atLeastZero(contentMinimumWidthPx));

    const float base = std::round(static_cast<float>(Core::WINDOW_MIN_DIMENSION) * scale);
    const auto maxDimension = static_cast<float>(Core::WINDOW_MAX_DIMENSION);
    // Narrowing: both operands are clamped to [WINDOW_MIN_DIMENSION, WINDOW_MAX_DIMENSION] first.
    return {
        .width = static_cast<int>(std::min(std::max(base, std::ceil(content)), maxDimension)),
        .height = static_cast<int>(std::min(std::max(base, std::ceil(atLeastZero(contentMinimumHeightPx))), maxDimension)),
    };
}

/// The minimum window size held inside the usable bounds of the display the window is on (#1207).
///
/// The content-derived minimum grows with the font size and the display scale, so on a small
/// display at a large font it can be wider than the screen's work area. Uncapped, the window could
/// not fit on-screen and maximize could not satisfy its own minimum. Capped, the panels lay out
/// narrower than their content wants instead (see computeContentMinimumWidth()).
///
/// @param minimum       From computeMinimumWindowSize().
/// @param usableWidth   Width of the display's usable bounds (SDL_GetDisplayUsableBounds), in the
///                      same window coordinates as @p minimum; 0 or less when unknown, which leaves
///                      the width uncapped.
/// @param usableHeight  Likewise for the height.
/// @return @p minimum, each dimension capped to the usable one but never below
///         Core::WINDOW_MIN_DIMENSION, the floor computeResizeGeometry() holds a drag to.
/// Whether an SDL event can change a display's usable bounds -- added, removed, moved, a mode or
/// orientation change on the same display -- so a minimum window size capped to them must be
/// re-derived (#1207). A same-display resolution change keeps the display id and the content's
/// wanted width, so neither alone triggers a refresh.
[[nodiscard]] constexpr bool invalidatesUsableBounds(const std::uint32_t eventType) noexcept
{
    return eventType >= SDL_EVENT_DISPLAY_FIRST && eventType <= SDL_EVENT_DISPLAY_LAST;
}

[[nodiscard]] constexpr auto capMinimumToUsable(const WindowMinimumSize minimum, const int usableWidth, const int usableHeight)
    -> WindowMinimumSize
{
    const auto cap = [](const int wanted, const int usable)
    {
        if (usable <= 0 || wanted <= usable)
        {
            return wanted;
        }
        return std::max(usable, Core::WINDOW_MIN_DIMENSION);
    };
    return {.width = cap(minimum.width, usableWidth), .height = cap(minimum.height, usableHeight)};
}

/// Whether a new minimum window size may grow the window (#1945), from its tab-independent part:
/// the minimum computeMinimumWindowSize() gives with the panels' estimated content height instead of
/// what a tab measured (computeFirstChartBudget() with no measurement), capped like the minimum.
///
/// That part moves only with the font size, the display scale, the display, or at startup, when
/// there is no previous one: then the window grows to the minimum, so the tab strip and the title
/// bar fit the text the user picked. When only the measured part moved -- a tab shown for the first
/// time measured a taller block above its first chart -- the window keeps the size the user gave it
/// (Core::WindowGeometry::minimumKeepingSize()), or every tab switch could resize it.
///
/// @param previous  The tab-independent minimum the window's minimum was last set with; std::nullopt
///                  before the first.
/// @param current   The tab-independent minimum now.
[[nodiscard]] constexpr auto minimumSizeChangeFor(const std::optional<WindowMinimumSize>& previous,
                                                  const WindowMinimumSize current) noexcept -> Core::WindowGeometry::MinimumSizeChange
{
    return (!previous.has_value() || *previous != current) ? Core::WindowGeometry::MinimumSizeChange::AllowGrow
                                                           : Core::WindowGeometry::MinimumSizeChange::KeepSize;
}

/// Screen-space rectangle for a title-bar button's hit area (icon, update, about, help, alerts, settings,
/// minimize, maximize, close). A non-positive width (maxX <= minX) is treated as "not set"
/// by computeIsPointInBounds below, so a default-constructed ButtonBounds never matches.
struct ButtonBounds
{
    float minX = 0.0F;
    float maxX = 0.0F;
    float minY = 0.0F;
    float maxY = 0.0F;
};

/// Pure point-in-rect test for a single button's bounds. No member state - directly
/// unit-testable, like the other geometry helpers in this header.
[[nodiscard]] inline auto computeIsPointInBounds(const float x, const float y, const ButtonBounds& bounds) -> bool
{
    if (bounds.maxX <= bounds.minX)
    {
        return false;
    }
    return x >= bounds.minX && x <= bounds.maxX && y >= bounds.minY && y <= bounds.maxY;
}

/// Where the title bar's right-hand buttons are, in window coordinates: what TitleBarLayer draws them
/// at and what its hit testing excludes from the drag area, from one computation so the two cannot
/// drift apart. Left to right: Update (the circled arrow, #3373; only where the update check is
/// offered, and otherwise default-constructed, so it takes no point), About (i), Help (?), Alerts (the
/// warning triangle, #5170), Settings (gear), a gap, Minimize, Maximize, Close.
struct TitleBarButtonLayout
{
    ButtonBounds update;
    ButtonBounds about;
    ButtonBounds help;
    ButtonBounds alerts;
    ButtonBounds settings;
    ButtonBounds minimize;
    ButtonBounds maximize;
    ButtonBounds close;
};

/// Lays the title bar's buttons out right to left from the window's right edge, each
/// @p buttonWidthPx wide and the bar's full height, with @p separatorGapPx between the window
/// controls and the app buttons (#1600).
///
/// @param rightEdgePx     The window's width: the right edge the Close button touches.
/// @param buttonWidthPx   Width of one button (computeTitleBarButtonWidth()).
/// @param titleBarHeightPx Height of the bar, and so of every button.
/// @param separatorGapPx  Gap between Minimize and Settings.
/// @param updateButton    Whether to lay the update button out, left of About (#3373); without it the
///                        bar left of About stays the drag area, as before.
[[nodiscard]] inline auto computeTitleBarButtonLayout(const float rightEdgePx,
                                                      const float buttonWidthPx,
                                                      const float titleBarHeightPx,
                                                      const float separatorGapPx,
                                                      const bool updateButton = false) -> TitleBarButtonLayout
{
    float rightPx = rightEdgePx;
    const auto next = [&rightPx, buttonWidthPx, titleBarHeightPx]
    {
        const ButtonBounds bounds{.minX = rightPx - buttonWidthPx, .maxX = rightPx, .minY = 0.0F, .maxY = titleBarHeightPx};
        rightPx = bounds.minX;
        return bounds;
    };
    TitleBarButtonLayout layout;
    layout.close = next();
    layout.maximize = next();
    layout.minimize = next();
    rightPx -= separatorGapPx;
    layout.settings = next();
    layout.alerts = next();
    layout.help = next();
    layout.about = next();
    if (updateButton)
    {
        layout.update = next();
    }
    return layout;
}

/// Whether (x, y) is on any of the title bar's right-hand buttons, as laid out. Where a press may
/// not start a drag or a resize is computeIsPointInControlArea() below, which takes the window's
/// top-right resize corner back out of the Close button's slot (#2882).
[[nodiscard]] inline auto computeIsPointOnTitleBarButton(const float x, const float y, const TitleBarButtonLayout& layout) -> bool
{
    return computeIsPointInBounds(x, y, layout.update) || computeIsPointInBounds(x, y, layout.about) ||
           computeIsPointInBounds(x, y, layout.help) || computeIsPointInBounds(x, y, layout.alerts) ||
           computeIsPointInBounds(x, y, layout.settings) || computeIsPointInBounds(x, y, layout.minimize) ||
           computeIsPointInBounds(x, y, layout.maximize) || computeIsPointInBounds(x, y, layout.close);
}

/// Pure decision for TitleBarLayer::detectResizeEdge(): which window edge/corner (x, y) is
/// near, given the window size and resize-border thickness. isMaximized short-circuits to
/// None since a maximized window has no resize borders. Directly unit-testable, like the
/// hit-test helpers below.
[[nodiscard]] inline auto computeDetectResizeEdge(
    const float x, const float y, const int windowWidth, const int windowHeight, const bool isMaximized, const float resizeBorderThickness)
    -> ResizeEdge
{
    if (isMaximized)
    {
        return ResizeEdge::None;
    }

    const bool nearLeft = x < resizeBorderThickness;
    const bool nearRight = x >= (static_cast<float>(windowWidth) - resizeBorderThickness);
    const bool nearTop = y < resizeBorderThickness;
    const bool nearBottom = y >= (static_cast<float>(windowHeight) - resizeBorderThickness);

    if (nearTop && nearLeft)
    {
        return ResizeEdge::TopLeft;
    }
    if (nearTop && nearRight)
    {
        return ResizeEdge::TopRight;
    }
    if (nearBottom && nearLeft)
    {
        return ResizeEdge::BottomLeft;
    }
    if (nearBottom && nearRight)
    {
        return ResizeEdge::BottomRight;
    }
    if (nearLeft)
    {
        return ResizeEdge::Left;
    }
    if (nearRight)
    {
        return ResizeEdge::Right;
    }
    if (nearTop)
    {
        return ResizeEdge::Top;
    }
    if (nearBottom)
    {
        return ResizeEdge::Bottom;
    }
    return ResizeEdge::None;
}

/// Geometry returned by computeResizeGeometry — clamped new window rect.
struct WindowRect
{
    int x = 0;
    int y = 0;
    int width = 0;
    int height = 0;
};

/// The size to give the window before a resize step moves it, or nullopt when the step only grows it
/// (#5151). Moved first at its old size, a window shrinking from its left or top edge reaches past its
/// right or bottom one for a moment; a window manager that keeps windows on the display (GNOME's)
/// pulls it back there, and the edge across from the pointer then creeps the other way. Shrunk first
/// to the smaller of the two sizes on each side, it stays inside its old and new rectangles throughout.
[[nodiscard]] constexpr auto sizeBeforeResizeMove(const std::pair<int, int> current, const std::pair<int, int> next) noexcept
    -> std::optional<std::pair<int, int>>
{
    const std::pair<int, int> shrunk{std::min(current.first, next.first), std::min(current.second, next.second)};
    if (shrunk == current)
    {
        return std::nullopt;
    }
    return shrunk;
}

/// Pure geometry function: given the active resize edge and the mouse delta
/// from drag start, compute the clamped window rect. No member state — pure
/// inputs/outputs.
///
/// minWidth/minHeight default to the base minimum; the title bar passes the display-scaled minimum
/// from computeMinimumWindowSize() so a drag stops before the bar's own content is squeezed (#970).
[[nodiscard]] inline auto computeResizeGeometry(const ResizeEdge edge,
                                                const int startX,
                                                const int startY,
                                                const int startWidth,
                                                const int startHeight,
                                                const int dx,
                                                const int dy,
                                                const int minWidth = Core::WINDOW_MIN_DIMENSION,
                                                const int minHeight = Core::WINDOW_MIN_DIMENSION) -> WindowRect
{
    int newX = startX;
    int newY = startY;
    int newWidth = startWidth;
    int newHeight = startHeight;

    switch (edge)
    {
    case ResizeEdge::Left:
        newX = startX + dx;
        newWidth = startWidth - dx;
        break;
    case ResizeEdge::Right:
        newWidth = startWidth + dx;
        break;
    case ResizeEdge::Top:
        newY = startY + dy;
        newHeight = startHeight - dy;
        break;
    case ResizeEdge::Bottom:
        newHeight = startHeight + dy;
        break;
    case ResizeEdge::TopLeft:
        newX = startX + dx;
        newWidth = startWidth - dx;
        newY = startY + dy;
        newHeight = startHeight - dy;
        break;
    case ResizeEdge::TopRight:
        newWidth = startWidth + dx;
        newY = startY + dy;
        newHeight = startHeight - dy;
        break;
    case ResizeEdge::BottomLeft:
        newX = startX + dx;
        newWidth = startWidth - dx;
        newHeight = startHeight + dy;
        break;
    case ResizeEdge::BottomRight:
        newWidth = startWidth + dx;
        newHeight = startHeight + dy;
        break;
    case ResizeEdge::None:
        break;
    }

    // Clamp to min/max and pin the stationary edge when the resize origin is on
    // the left or top so the opposite edge stays anchored.
    constexpr int MAX_W = Core::WINDOW_MAX_DIMENSION;
    constexpr int MAX_H = Core::WINDOW_MAX_DIMENSION;
    // A caller-supplied minimum is held inside the absolute bounds, so it can neither undercut the
    // base minimum nor exceed the maximum and invert the clamp.
    const int lowestWidth = std::clamp(minWidth, Core::WINDOW_MIN_DIMENSION, MAX_W);
    const int lowestHeight = std::clamp(minHeight, Core::WINDOW_MIN_DIMENSION, MAX_H);

    if (newWidth < lowestWidth)
    {
        if (edge == ResizeEdge::Left || edge == ResizeEdge::TopLeft || edge == ResizeEdge::BottomLeft)
        {
            newX = startX + (startWidth - lowestWidth);
        }
        newWidth = lowestWidth;
    }
    if (newWidth > MAX_W)
    {
        if (edge == ResizeEdge::Left || edge == ResizeEdge::TopLeft || edge == ResizeEdge::BottomLeft)
        {
            newX = startX + (startWidth - MAX_W);
        }
        newWidth = MAX_W;
    }
    if (newHeight < lowestHeight)
    {
        if (edge == ResizeEdge::Top || edge == ResizeEdge::TopLeft || edge == ResizeEdge::TopRight)
        {
            newY = startY + (startHeight - lowestHeight);
        }
        newHeight = lowestHeight;
    }
    if (newHeight > MAX_H)
    {
        if (edge == ResizeEdge::Top || edge == ResizeEdge::TopLeft || edge == ResizeEdge::TopRight)
        {
            newY = startY + (startHeight - MAX_H);
        }
        newHeight = MAX_H;
    }

    return {.x = newX, .y = newY, .width = newWidth, .height = newHeight};
}

/// Pure geometry: given where the mouse was within a maximized window (as an offset of
/// startMouseGlobalX from the window's left edge, maximizedWindowX) and the maximized
/// window's width snapshot, compute the new left-edge X for the just-restored window
/// (restoredWidth wide) so the mouse ends up at the same proportional offset it had while
/// the window was maximized -- used when a drag that starts on a maximized window crosses
/// the un-maximize threshold. maximizedWindowWidth <= 0 (e.g. a compositor race during
/// window mapping) falls back to treating the mouse as horizontally centered (proportion
/// 0.5) rather than dividing by zero, which would produce NaN/Inf and make the int cast
/// below undefined behavior; the proportion is also clamped to [0, 1] so the mouse stays
/// within the restored window's horizontal span (between its left and right edges) even if
/// the captured position was outside the maximized window's bounds -- this bounds where the
/// mouse ends up relative to the restored window, not the restored window's absolute screen
/// position, which is unconstrained.
[[nodiscard]] inline auto computeRestoreFromMaximizedDragX(const int startMouseGlobalX,
                                                           const int maximizedWindowX,
                                                           const int maximizedWindowWidth,
                                                           const int restoredWidth) -> int
{
    const float xProportion =
        maximizedWindowWidth > 0
            ? std::clamp(static_cast<float>(startMouseGlobalX - maximizedWindowX) / static_cast<float>(maximizedWindowWidth), 0.0F, 1.0F)
            : 0.5F;
    return startMouseGlobalX - static_cast<int>(xProportion * static_cast<float>(restoredWidth));
}

/// Pure geometry, the vertical twin of computeRestoreFromMaximizedDragX(): the top edge for a window
/// just restored mid-drag from maximized, with the pointer now at mouseGlobalY, so the pointer sits as
/// far below the restored window's top as the press (startMouseGlobalY) was below the maximized
/// window's top (maximizedWindowY) -- the same spot down the title bar (#2715). Without it the
/// restored window kept its saved restore Y, often hundreds of pixels below the pointer. A press above
/// the maximized window's top counts as an offset of 0. The result is clamped to workAreaTop so the
/// title bar stays reachable when the pointer has moved up from the press; a maximized window fills
/// its monitor's work area, so the caller passes the maximized window's top.
[[nodiscard]] constexpr auto computeRestoreFromMaximizedDragY(const int startMouseGlobalY,
                                                              const int maximizedWindowY,
                                                              const int mouseGlobalY,
                                                              const int workAreaTop) noexcept -> int
{
    const int offsetIntoTitleBar = std::max(startMouseGlobalY - maximizedWindowY, 0);
    return std::max(mouseGlobalY - offsetIntoTitleBar, workAreaTop);
}

/// Decision for the empty title-bar drag area specifically (once the point is known to be
/// in the title-bar row, not a resize border, and not a button). Pure/header-only, like
/// computeResizeGeometry above, so it's directly unit-testable without live SDL_Window or
/// TitleBarLayer state. @p systemDrag is whether the OS or compositor runs the drag from a
/// DRAGGABLE answer (Core::VideoBackend::usesSystemDrag(): native Wayland, #744, and Windows,
/// #2716); otherwise the press is delivered to the app and TitleBarLayer drags client-side.
[[nodiscard]] inline auto computeTitleBarAreaHitTest(const bool isInControlArea, const bool systemDrag) -> SDL_HitTestResult
{
    if (isInControlArea)
    {
        return SDL_HITTEST_NORMAL;
    }
    return systemDrag ? SDL_HITTEST_DRAGGABLE : SDL_HITTEST_NORMAL;
}

/// The SDL hit-test answer that hands a resize on @p edge to the OS or window manager.
[[nodiscard]] constexpr auto hitTestResultForEdge(const ResizeEdge edge) noexcept -> SDL_HitTestResult
{
    switch (edge)
    {
    case ResizeEdge::Left:
        return SDL_HITTEST_RESIZE_LEFT;
    case ResizeEdge::Right:
        return SDL_HITTEST_RESIZE_RIGHT;
    case ResizeEdge::Top:
        return SDL_HITTEST_RESIZE_TOP;
    case ResizeEdge::Bottom:
        return SDL_HITTEST_RESIZE_BOTTOM;
    case ResizeEdge::TopLeft:
        return SDL_HITTEST_RESIZE_TOPLEFT;
    case ResizeEdge::TopRight:
        return SDL_HITTEST_RESIZE_TOPRIGHT;
    case ResizeEdge::BottomLeft:
        return SDL_HITTEST_RESIZE_BOTTOMLEFT;
    case ResizeEdge::BottomRight:
        return SDL_HITTEST_RESIZE_BOTTOMRIGHT;
    case ResizeEdge::None:
        break;
    }
    return SDL_HITTEST_NORMAL;
}

/// Whether the empty title bar hands a drag to the OS or compositor right now (#2716): on a backend
/// that runs the drag itself (Core::VideoBackend::usesSystemDrag()), unless the window is maximized
/// on a backend that maximizes client-side (Core::VideoBackend::supportsClientSideMaximize(); Windows,
/// #1208). To the OS such a window is a normal one the size of the work area, so its move loop would
/// drag it around at that size instead of restoring it under the pointer; the client-side drag does
/// that (DragTracker's threshold and rebase, #2715), so that press is kept for the app. The
/// compositor knows a native Wayland window is maximized and handles the drag itself.
[[nodiscard]] constexpr bool
computeSystemDragApplies(const bool usesSystemDrag, const bool clientSideMaximize, const bool isMaximized) noexcept
{
    return usesSystemDrag && !(isMaximized && clientSideMaximize);
}

/// Full hit-test decision tree, given already-queried SDL/TitleBarLayer state. Pure/header-only,
/// like computeResizeGeometry and computeTitleBarAreaHitTest above, so the *ordering* itself is
/// directly unit-testable without live SDL_Window/TitleBarLayer state: a title-bar button can sit
/// within resizeBorderThickness of a window edge (the close button's rightmost pixels reach the
/// window's right edge; the icon's top pixels sit inside the top resize strip), so the control-area
/// check below must run before any resize-border branch, or SDL would consume the click as a resize
/// instead of delivering it to the app (see #750 review). @p isInControlArea is that decision made,
/// with the one point where the border wins over a control already taken out of it: the top-right
/// resize corner (computeIsPointInControlArea(), #2882).
///
/// The resize strips are found with computeDetectResizeEdge(), the same decision the client-side
/// resize starts from, so the two cannot disagree about where an edge is. @p systemResize says who
/// serves a strip: the OS or window manager (SDL_HITTEST_RESIZE_*; X11/XWayland and native Wayland)
/// or the app (SDL_HITTEST_NORMAL, so the press is delivered to TitleBarLayer; Windows, see
/// Core::VideoBackend::usesSystemResize()). Either way a strip is never DRAGGABLE: the top strip
/// crosses the title bar, and a drag answer there would take the press from the client-side resize.
/// @p systemDrag is computeSystemDragApplies() for the backend and the window's state.
[[nodiscard]] inline auto computeWindowHitTest(const float x,
                                               const float y,
                                               const int windowWidth,
                                               const int windowHeight,
                                               const float titleBarHeight,
                                               const float resizeBorderThickness,
                                               const bool isMaximized,
                                               const bool isInControlArea,
                                               const bool systemDrag,
                                               const bool systemResize) -> SDL_HitTestResult
{
    if (isInControlArea)
    {
        return SDL_HITTEST_NORMAL;
    }

    // None while maximized: a maximized window has no resize borders, whoever would serve them.
    if (const ResizeEdge edge = computeDetectResizeEdge(x, y, windowWidth, windowHeight, isMaximized, resizeBorderThickness);
        edge != ResizeEdge::None)
    {
        return systemResize ? hitTestResultForEdge(edge) : SDL_HITTEST_NORMAL;
    }

    // titleBarHeight is an exclusive upper bound: ShellLayer::onRender() positions the
    // content window's top edge at exactly y == titleBarHeight, so that row already belongs
    // to content, not the title bar -- treat it as such here too, or a system drag would
    // make it DRAGGABLE and steal its clicks from the content/tab area.
    if (y >= titleBarHeight)
    {
        return SDL_HITTEST_NORMAL;
    }

    return computeTitleBarAreaHitTest(/*isInControlArea=*/false, systemDrag);
}

/// Everything the window's hit test is decided from, as TitleBarLayer has it at the moment SDL asks:
/// the window's size and state, the bar's height and resize border at the display's scale, where
/// the buttons and the icon were last drawn (the same bounds the bar drew them at, so a point that
/// answers NORMAL is a point the drawn control takes), and the backend's policy. Valid outside an
/// ImGui frame, which SDL's callback needs.
struct WindowHitTestInput
{
    int windowWidth = 0;
    int windowHeight = 0;
    float titleBarHeightPx = 0.0F;
    float resizeBorderPx = 0.0F;    ///< computeResizeBorderThickness() at the display's scale
    TitleBarButtonLayout buttons{}; ///< The right-hand buttons; default-constructed before the first frame
    ButtonBounds icon{};            ///< The app icon; default-constructed until it is drawn
    bool isMaximized = false;
    bool systemDrag = false;   ///< computeSystemDragApplies() for the backend and this state
    bool systemResize = false; ///< Core::VideoBackend::usesSystemResize()
};

/// Whether a title-bar control -- the icon or one of the buttons -- takes window-local (@p x,
/// @p y), so that neither a drag nor a resize may start there (the controls are tested before the
/// resize borders, #750). The one exception is the window's top-right resize corner (#2882): the
/// Close button's slot reaches the window's top and right edges, so that corner was the only one of
/// the four that could not start a resize, on any backend. The corner square -- the resize border's
/// thickness on each side, the square where the other three corners show the diagonal cursor, and
/// the same computeDetectResizeEdge() answer the resize and the cursor start from -- is the
/// border's, as the outermost pixels of a Close button are on Windows' own frames. The rest of the
/// Close button stays the button's, and so does every other overlap of a control with a border: the
/// top strip over the other buttons and the icon's top pixels. A maximized window has no borders,
/// so its Close button reaches the screen's corner, as a maximized window's does on Windows.
[[nodiscard]] inline auto computeIsPointInControlArea(const float x, const float y, const WindowHitTestInput& input) -> bool
{
    if (!computeIsPointInBounds(x, y, input.icon) && !computeIsPointOnTitleBarButton(x, y, input.buttons))
    {
        return false;
    }
    return computeDetectResizeEdge(x, y, input.windowWidth, input.windowHeight, input.isMaximized, input.resizeBorderPx) !=
           ResizeEdge::TopRight;
}

/// What the SDL hit-test callback answers for window-local (@p x, @p y): the buttons and the icon are
/// the control area (computeIsPointInControlArea()), then computeWindowHitTest() decides. The one
/// function the callback forwards to, so a test over a WindowHitTestInput exercises exactly what the
/// real window answers.
[[nodiscard]] inline auto computeWindowHitTestAt(const float x, const float y, const WindowHitTestInput& input) -> SDL_HitTestResult
{
    const bool isInControlArea = computeIsPointInControlArea(x, y, input);
    return computeWindowHitTest(x,
                                y,
                                input.windowWidth,
                                input.windowHeight,
                                input.titleBarHeightPx,
                                input.resizeBorderPx,
                                input.isMaximized,
                                isInControlArea,
                                input.systemDrag,
                                input.systemResize);
}

/// Outcome of computeResizeCursorUpdate: what TitleBarLayer::updateResizeCursor() should do
/// with its cached hover edge and the SDL cursor for one frame.
struct ResizeCursorUpdate
{
    ResizeEdge resolvedEdge = ResizeEdge::None; ///< The edge this frame resolves to.
    bool updateCachedEdge = false;              ///< Whether the caller should cache resolvedEdge.
    bool applyCursor = false;                   ///< Whether the caller should call SDL_SetCursor (via applyCursorForEdge).
};

/// Pure decision for TitleBarLayer::updateResizeCursor(), given already-queried state. Pure
/// header-only, like the hit-test helpers above, so the policy -- active resize/drag vs.
/// WM/compositor-focus mismatch vs. real hover (including the state-unchanged fast path) --
/// is directly unit-testable without a live SDL_Window. See #699, #749, and the #750 review:
/// during a focus mismatch, the cached edge must be held and SDL_SetCursor must not be called
/// at all, not even to reapply the same cursor, or the WM/compositor's own cursor rendering
/// gets fought during an active border resize or title-bar drag.
///
/// isInteracting must be true for BOTH active resize and active drag, not just resize:
/// during a client-side drag, real hover sampling must not run, or the window-local mouse
/// coordinate transiently crossing into the resize-border zone as the window moves under the
/// drag would flip in a resize cursor mid-drag. resizeEdge is None during a drag (no resize
/// edge is active), which correctly resolves to no cursor override / a cache reset to None.
[[nodiscard]] inline auto computeResizeCursorUpdate(const bool isInteracting,
                                                    const ResizeEdge resizeEdge,
                                                    const bool focusMismatch,
                                                    const bool hoverSampleAvailable,
                                                    const ResizeEdge hoverEdge,
                                                    const ResizeEdge cachedEdge) -> ResizeCursorUpdate
{
    if (focusMismatch)
    {
        return {.resolvedEdge = cachedEdge, .updateCachedEdge = false, .applyCursor = false};
    }

    ResizeEdge edge = cachedEdge;
    bool updateCache = false;
    if (isInteracting)
    {
        edge = resizeEdge;
    }
    else if (hoverSampleAvailable)
    {
        edge = hoverEdge;
        updateCache = true;
    }
    // else: state unchanged (not resizing, no new hover sample) -- reuse cachedEdge so the
    // cursor-apply step below still runs every frame (ImGui may reset the cursor), even
    // though there is nothing new to cache.

    // Always (re)apply a non-None edge. Apply None only when leaving a non-None cached edge,
    // so ImGui-provided cursors (text inputs, splitters, etc.) are not overridden while the
    // pointer is away from window borders and nothing changed.
    const bool applyCursor = (edge != ResizeEdge::None) || (cachedEdge != ResizeEdge::None);
    return {.resolvedEdge = edge, .updateCachedEdge = updateCache, .applyCursor = applyCursor};
}

} // namespace App
