#pragma once

// The Copy button a section header carries at the right end of its line: System Information's
// sections (#1395) and Process Details' Identity and Runtime cards (#4034) draw the same one, so they
// look and sit alike. Pressing it is the caller's to act on: build the text then, not every frame.
//
// Process Details' collapsing sections (#4033) draw it over their header's bar, while they are open:
//
//     SectionCopyButton::allowOverNextHeader();
//     if (!ImGui::CollapsingHeader(...)) { return; }
//     SectionCopyButton::renderOverHeader("Modules", !m_Rows.empty(), [this] { return copyText(); });

#include "UI/Clipboard.h"
#include "UI/IconsFontAwesome6.h"

#include <imgui.h>

#include <algorithm>
#include <concepts>
#include <string>
#include <type_traits>

namespace App::SectionCopyButton
{

/// The button's label, also its ImGui ID within the window it is drawn in.
inline constexpr const char* LABEL = ICON_FA_COPY "  Copy";

/// How wide the button is at the current font, for a header that must end short of it.
[[nodiscard]] inline float width()
{
    return ImGui::CalcTextSize(LABEL).x + (ImGui::GetStyle().FramePadding.x * 2.0F);
}

/// Draws the button on the line just drawn (a section header), right-aligned in the content region,
/// with @p tooltip on hover. @return Whether it was pressed this frame.
[[nodiscard]] inline bool render(const char* tooltip)
{
    // The content region's right edge in window coordinates, as the obsolete GetContentRegionMax() gave it (#4431).
    const float rightEdge = ImGui::GetContentRegionAvail().x + ImGui::GetCursorScreenPos().x - ImGui::GetWindowPos().x;
    ImGui::SameLine(std::max(rightEdge - width(), 0.0F));
    const bool pressed = ImGui::SmallButton(LABEL);
    ImGui::SetItemTooltip("%s", tooltip);
    return pressed;
}

/// The button on the line just drawn, which copies what @p text returns. @p id tells one section's button from
/// another's in the same window.
template<typename Text>
    requires std::convertible_to<std::invoke_result_t<const Text&>, std::string>
inline void renderCopying(const char* id, const Text& text)
{
    ImGui::PushID(id);
    if (render("Copy this section as plain text"))
    {
        UI::setClipboardUtf8(text());
    }
    ImGui::PopID();
}

/// Before a collapsing header that renderOverHeader() follows: without it, the header takes the button's clicks.
inline void allowOverNextHeader()
{
    ImGui::SetNextItemAllowOverlap();
}

/// renderCopying() over the collapsing header just drawn open. Nothing without @p hasRows: there is nothing to copy
/// before the first read, or after one that was refused.
template<typename Text>
    requires std::convertible_to<std::invoke_result_t<const Text&>, std::string>
inline void renderOverHeader(const char* id, bool hasRows, const Text& text)
{
    if (hasRows)
    {
        renderCopying(id, text);
    }
}

} // namespace App::SectionCopyButton
