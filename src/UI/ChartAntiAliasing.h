#pragma once

// Whether history charts draw anti-aliased lines: the [ui] chart_anti_aliasing setting, as UI holds it. Moved out
// of ChartWidgets.h, which re-exports it, so the settings code that sets it doesn't compile ImGui, ImPlot and the
// chart templates to flip one flag (#4430).

namespace UI::Widgets
{

namespace Detail
{
// Single global toggle, mirrors the pattern of other small UI-owned render state (e.g.
// RenderMetrics' enabled flag). Must be a named-namespace `inline` variable (external linkage,
// one instance program-wide), not an anonymous-namespace one -- this header is included from
// multiple translation units, and an anonymous-namespace variable would give each TU its own
// separate copy, silently breaking the "one shared toggle" contract
// setChartAntiAliasingEnabled()/chartAntiAliasingEnabled() below are meant to provide.
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables)
inline bool g_ChartAntiAliasingEnabled = true;
} // namespace Detail

/// Whether history chart plots render anti-aliased lines (see CHART_ANTI_ALIASING_FLAGS_MASK's
/// doc comment in ChartWidgets.h for why "lines", not "lines/fills": ImPlot's shaded-fill path doesn't
/// currently consult the fill AA bit at all). Mirrors App::UserConfig::Settings::chartAntiAliasing, but UI
/// must not depend on App (see tasksmack.md's Dependency Rules), so the App composition root
/// pushes this value in via setChartAntiAliasingEnabled() once at startup and again whenever the
/// setting changes, instead of ChartWidgets reading UserConfig directly. Defaults to true
/// (current visual behavior preserved) until the composition root sets it. Disabling trades
/// chart-edge smoothness for lower CPU/GPU cost -- profiling showed Dear ImGui's AddPolyline/
/// PathArcToFastEx as a real, non-trivial share of both idle and interactive frame time
/// (perf-plan #843 phase 1).
inline void setChartAntiAliasingEnabled(bool enabled) noexcept
{
    Detail::g_ChartAntiAliasingEnabled = enabled;
}

[[nodiscard]] inline bool chartAntiAliasingEnabled() noexcept
{
    return Detail::g_ChartAntiAliasingEnabled;
}

} // namespace UI::Widgets
