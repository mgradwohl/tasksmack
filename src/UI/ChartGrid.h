#pragma once

// ImGui rendering helper built on UI/ChartGridLayout.h's pure sizing math. Owns the
// BeginTable/BeginChild scaffolding that CpuCoresSection.cpp and StorageSection.cpp used to
// duplicate for their "grid of N small charts" panels (per-core CPU, per-disk I/O), so a new
// consumer only has to supply a per-cell render callback.

#include "UI/Card.h"
#include "UI/ChartGridLayout.h"
#include "UI/Format.h"

#include <imgui.h>

#include <cfloat>
#include <concepts>
#include <cstddef>
#include <type_traits>

namespace UI::Widgets
{

namespace Detail
{
/// Default CellIdFn tag for renderChartGrid: "use the loop index as the ImGui ID", correct for
/// collections whose index already *is* the item's identity (e.g. a CPU core number) and where
/// item order never changes at runtime.
struct UseIndexAsId
{};

/// Everything computeChartGridLayout's result depends on. Compared field-by-field against the
/// previous frame's config so renderChartGrid only recomputes the grid when something the user
/// actually did changed it (resized the window, changed font size/theme, or the item count
/// changed) -- not on every single frame regardless.
[[nodiscard]] inline bool chartGridConfigEquals(const ChartGridConfig& a, const ChartGridConfig& b) noexcept
{
    return a.availableWidth == b.availableWidth && a.availableHeight == b.availableHeight && a.itemCount == b.itemCount &&
           a.minCellWidth == b.minCellWidth && a.minCellHeight == b.minCellHeight && a.maxCellHeight == b.maxCellHeight &&
           a.targetCellAspect == b.targetCellAspect && a.columnOverhead == b.columnOverhead && a.rowOverhead == b.rowOverhead;
}
} // namespace Detail

/// Render a grid of itemCount bordered cells sized by computeChartGridLayout(config), calling
/// renderCell(index, cellWidth, cellHeight) for each cell in row-major order. Cells past
/// itemCount in the final row (e.g. 16 items in a 4x5 grid) are skipped, not rendered blank.
///
/// renderCell runs inside an active ImGui::BeginChild sized (cellWidth, cellHeight) --
/// cellWidth/cellHeight are the child's *usable content* dimensions (measured via
/// GetContentRegionAvail() right after BeginChild, not the outer size passed to it), so callers
/// that size content to exactly fill the cell (e.g. a HistoryChartConfig::height) don't overflow
/// it and trigger a scrollbar: a bordered child reserves WindowPadding on all sides from its
/// declared outer size, so content sized to that outer size directly is WindowPadding.y*2 too
/// tall -- see #823 review (reported as a visible scrollbar on every chart cell).
///
/// Cell IDs default to ImGui::PushID(index) (no heap allocation) -- correct as long as index
/// *is* the item's identity and never reorders. For a collection whose
/// membership/order can change at runtime (e.g. disks, which can be unplugged mid-session,
/// shifting later indices), pass cellId so ImGui/ImPlot per-widget state (pan/zoom, RenderMetrics
/// entries) stays attached to the same logical item instead of "jumping" to whatever now
/// occupies that index -- see #823 review.
///
/// A template (not std::function) so passing a capturing lambda doesn't force a type-erased
/// wrapper allocation on this resize-time-hot path, and both callables are taken by forwarding
/// reference so a capturing lambda isn't copied either (#5354, CodeQL cpp/large-parameter). They're
/// called as lvalues, once per cell, so mutable lambdas work as they did by value; never forwarded,
/// since a callable moved from on the first cell would be gone for the rest. The one callable the
/// by-value version took that this doesn't: a const object with a non-const call operator (a const
/// mutable lambda), which by value was silently copied. Pass a copy of such an object instead.
///
/// itemCount is the single source of truth for the grid's item count: config.itemCount is
/// overwritten from it before computing the layout, so a caller can't accidentally desync the
/// two (e.g. by updating one but not the other on a later edit).
template<typename RenderCellFn, typename CellIdFn = Detail::UseIndexAsId>
    requires std::invocable<RenderCellFn&, size_t, float, float>
// NOLINTBEGIN(cppcoreguidelines-missing-std-forward): called once per cell, so never forwarded (see above)
inline void
renderChartGrid(const char* tableId, size_t itemCount, ChartGridConfig config, RenderCellFn&& renderCell, CellIdFn&& cellId = {})
// NOLINTEND(cppcoreguidelines-missing-std-forward)
{
    if (itemCount == 0)
    {
        return;
    }

    config.itemCount = itemCount;
    // The table below adds its own CellPadding around every cell, on top of whatever cellHeight
    // the layout math picks -- without accounting for that here too, rows*cellHeight can exceed
    // the panel's available height by rows*CellPadding.y*2, forcing an outer scrollbar even
    // though every individual cell fits (#823 review: reported as a persistent outer scrollbar
    // after the per-cell one was already fixed). Like itemCount above, this is an implementation
    // detail of how this function wraps cells, not something a caller should have to supply.
    config.columnOverhead = ImGui::GetStyle().CellPadding.x * 2.0F;
    config.rowOverhead = ImGui::GetStyle().CellPadding.y * 2.0F;

    // Cache the grid computation across frames: it only needs to change when the window is
    // resized, the theme/font size changes (which moves minCellWidth/minCellHeight/overhead), or
    // itemCount changes -- not every single frame regardless. One cache per call site (this is a
    // template, so CpuCoresSection's and StorageSection's calls each get their own independent
    // static instance, keyed by their distinct closure types).
    static ChartGridConfig cachedConfig{};
    static ChartGridDimensions cachedGrid{};
    static bool cacheValid = false;
    if (!cacheValid || !Detail::chartGridConfigEquals(config, cachedConfig))
    {
        cachedGrid = computeChartGridLayout(config);
        cachedConfig = config;
        cacheValid = true;
    }
    const ChartGridDimensions& grid = cachedGrid;
    const int columnsInt = UI::Format::checkedCount(grid.columns);

    if (!ImGui::BeginTable(tableId, columnsInt, ImGuiTableFlags_SizingStretchSame))
    {
        return;
    }

    for (size_t row = 0; row < grid.rows; ++row)
    {
        ImGui::TableNextRow();
        for (size_t col = 0; col < grid.columns; ++col)
        {
            const size_t index = (row * grid.columns) + col;
            ImGui::TableNextColumn();
            if (index >= itemCount)
            {
                continue;
            }

            if constexpr (std::same_as<std::remove_cvref_t<CellIdFn>, Detail::UseIndexAsId>)
            {
                ImGui::PushID(UI::Format::checkedCount(index));
            }
            else
            {
                // Keep the actual return value alive (not just a string_view over it) for the
                // duration of PushID: if cellId returns a std::string by value, converting it
                // straight to string_view would dangle once the temporary is destroyed at the
                // end of this statement (see #823 review).
                const auto id = cellId(index);
                ImGui::PushID(id.data(), id.data() + id.size());
            }
            // A card (UI/Card.h): bordered, and never scrolling. These cells are sized to fit their
            // content exactly (see the cellWidth/cellHeight doc above), but renderCell's content nests
            // several more ImGui/ImPlot widgets (a table with its own CellPadding, a plot, a NowBar),
            // each contributing a little more layout overhead that isn't practical to hand-sum here.
            // Any few-pixel residual from that nesting should clip invisibly, not surface a scrollbar
            // (#823 review: reported as a visible scrollbar on every chart cell even after cellHeight
            // was padding-corrected).
            if (beginCard("GridCell", ImVec2(-FLT_MIN, grid.cellHeight)))
            {
                const ImVec2 innerAvail = ImGui::GetContentRegionAvail();
                renderCell(index, innerAvail.x, innerAvail.y);
            }
            endCard();
            ImGui::PopID();
        }
    }
    ImGui::EndTable();
}

} // namespace UI::Widgets
