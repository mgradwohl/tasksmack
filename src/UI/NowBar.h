#pragma once

// One bar of a history chart's "now" column, the list a chart keeps them in, and what a caller needs to fill one in:
// its tooltip text, its 0-1 value and the headroom axis it can be scaled to. Moved out of ChartWidgets.h, which
// re-exports it, so code that only builds a bar (App/Panels/PowerStatusText.h) doesn't compile imgui_internal and the
// chart widgets (#4430).

#include "UI/InlineText.h"

#include <imgui.h>
#include <implot.h>

#include <algorithm>
#include <array>
#include <cassert>
#include <cmath>
#include <cstddef>
#include <format>
#include <span>
#include <string>
#include <string_view>
#include <utility>

namespace UI::Widgets
{

/// The end of the label of a series drawn on its chart's right-hand axis (setupSecondaryRateAxis(),
/// #1206): "Page Faults →". The label keeps it -- it is the series' ImPlot ID and marker key -- but
/// text that names the series and then gives its value shows it after the value ("Page Faults:
/// 3.2K/s →"), where it points at the axis that value is read on rather than reading as part of the
/// name (#1300). splitSecondaryAxisMark() takes it off.
inline constexpr std::string_view SECONDARY_AXIS_MARK = " →";

/// A series label without its SECONDARY_AXIS_MARK, and whether it had one.
struct SeriesLabelParts
{
    std::string_view name;
    bool rightAxis = false;
};

[[nodiscard]] constexpr SeriesLabelParts splitSecondaryAxisMark(std::string_view label) noexcept
{
    if (label.size() > SECONDARY_AXIS_MARK.size() && label.ends_with(SECONDARY_AXIS_MARK))
    {
        // Built from pointer and length, not substr(), which may throw (bugprone-exception-escape)
        return {.name = std::string_view{label.data(), label.size() - SECONDARY_AXIS_MARK.size()}, .rightAxis = true};
    }
    return {.name = label, .rightAxis = false};
}

/// "label: value", the text of one tooltip row; a right-hand-axis series reads "name: value →"
/// (SECONDARY_AXIS_MARK).
[[nodiscard]] inline std::string formatTooltipRow(std::string_view label, std::string_view value)
{
    const SeriesLabelParts parts = splitSecondaryAxisMark(label);
    return std::format("{}: {}{}", parts.name, value, parts.rightAxis ? SECONDARY_AXIS_MARK : std::string_view{});
}

/// formatTooltipRow() into an InlineText, for a NowBar's tooltipText: no allocation (#1171).
[[nodiscard]] inline InlineText tooltipRowText(std::string_view label, std::string_view value)
{
    const SeriesLabelParts parts = splitSecondaryAxisMark(label);
    return InlineText::format("{}: {}{}", parts.name, value, parts.rightAxis ? SECONDARY_AXIS_MARK : std::string_view{});
}

/// Top of a percent axis with headroom: a little above 100, so a series at 100 % -- a fully charged
/// battery -- draws as a line below the plot's top edge rather than along it (#1300). Its ticks still
/// stop at 100 %.
inline constexpr double PERCENT_AXIS_UPPER_WITH_HEADROOM = 104.0;

/// One bar of a chart's "now" column. Built every frame, so building one allocates nothing (#1171):
/// valueText is a short formatted value that fits std::string's small-string buffer, label is a view,
/// and tooltipText is held in place.
struct NowBar
{
    std::string valueText;
    /// The series' name, also used to build the fallback tooltip (e.g., "CPU Total"). A view: what it
    /// names -- a constant, or a string the caller keeps -- must outlive the bar.
    std::string_view label;
    /// Rich tooltip text shown on bar hover and in the value strip; falls back to "label: valueText",
    /// then label, then valueText when empty. Leave it empty unless it says more than that fallback
    /// (#1019). Build it with InlineText::format() or tooltipRowText(), not from a std::string.
    InlineText tooltipText;
    double value01 = 0.0;
    ImVec4 color;
    /// The marker of the bar's series on the chart (its SeriesStyle::marker), drawn on the bar's value
    /// strip swatch so the strip keys the series by shape as well as colour (#1198). None for a series
    /// drawn without markers (a chart's filled primary).
    ImPlotMarker marker = ImPlotMarker_None;
    /// False when the bar's value is not a reading (its valueText is N/A): the bar is drawn hatched
    /// with no fill (drawUnavailableVerticalBar()) rather than as a zero bar, which would read as a
    /// measured 0 (#1918). value01 is then ignored.
    bool available = true;
    /// Hover text for the bar's value-strip entry when not null, as ValueStripEntry::tooltip: what the
    /// series is, where its name alone could mislead (#2583: Shared on Windows). Must outlive the strip call.
    const char* stripTooltip = nullptr;
};

/// A chart's NowBars, held in place: built every frame without a heap allocation (#1018). A chart
/// has at most five bars (the GPU core chart); the capacity leaves room. Converts to the span
/// renderHistoryWithNowBars() takes.
class NowBarList
{
  public:
    static constexpr std::size_t CAPACITY = 8;

    // Named like std::vector::push_back: NowBarList replaced a std::vector at every call site (#1067).
    void push_back(NowBar bar) // NOLINT(readability-identifier-naming)
    {
        assert(m_Size < CAPACITY && "NowBarList is full: raise CAPACITY");
        if (m_Size < CAPACITY)
        {
            m_Bars[m_Size++] = std::move(bar);
        }
    }

    [[nodiscard]] std::size_t size() const noexcept
    {
        return m_Size;
    }

    [[nodiscard]] bool empty() const noexcept
    {
        return m_Size == 0;
    }

    // NOLINTNEXTLINE(cppcoreguidelines-explicit-constructor,misc-explicit-constructor) - stands in for the vector it replaced
    operator std::span<const NowBar>() const noexcept
    {
        return {m_Bars.data(), m_Size};
    }

  private:
    std::array<NowBar, CAPACITY> m_Bars{};
    std::size_t m_Size = 0;
};

[[nodiscard]] inline double normalizeToUnitInterval(double value, double maxValue)
{
    // NaN would pass straight through std::clamp; a bar with no value is empty.
    if (!(maxValue > 0.0) || !std::isfinite(value))
    {
        return 0.0;
    }
    return std::clamp(value / maxValue, 0.0, 1.0);
}

} // namespace UI::Widgets
