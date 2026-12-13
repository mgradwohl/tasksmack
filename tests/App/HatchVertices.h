#pragma once

// The hatched N/A bar's vertices, for the render tests that check which bars are drawn as unavailable (#1935). One
// definition: a copy in each test file clashes in the unity build (#5091).

#include "UI/Theme.h"

#include <imgui.h>

namespace TestSupport
{

/// The vertices drawn in the theme's N/A NowBar hatch (UI::ColorScheme::unavailableHatch) in the last frame. The stub
/// scheme gives the hatch a colour nothing else uses, so any are an unavailable bar's; a measured 0 draws its zero bar
/// in the series' colour instead.
[[nodiscard]] inline int hatchVertices()
{
    const ImU32 hatch = ImGui::ColorConvertFloat4ToU32(UI::Theme::get().scheme().unavailableHatch);
    int count = 0;
    for (const ImDrawList* list : ImGui::GetDrawData()->CmdLists)
    {
        for (const ImDrawVert& vertex : list->VtxBuffer)
        {
            count += (vertex.col == hatch) ? 1 : 0;
        }
    }
    return count;
}

} // namespace TestSupport
