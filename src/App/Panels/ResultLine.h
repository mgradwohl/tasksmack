#pragma once

// How long an action's result line stays (#4757), the same in every view that shows one: a success goes after a few
// seconds, and a failure stays until the next action's line, another selection or its Dismiss button, so there is
// time to read it.

#include "UI/IconsFontAwesome6.h"

#include <imgui.h>

#include <limits>

namespace App::ResultLine
{

/// Dismiss's label, also its ImGui ID, and the part of it that is drawn.
inline constexpr const char* DISMISS_ICON = ICON_FA_XMARK;
inline constexpr const char* DISMISS_LABEL = ICON_FA_XMARK "##DismissResult";

/// The seconds of a line that stays until something takes it down: no countdown reaches its end.
inline constexpr float STAYS = std::numeric_limits<float>::infinity();

/// How long a line stays: @p seconds, or STAYS when it @p failed.
[[nodiscard]] constexpr float secondsFor(bool failed, float seconds) noexcept
{
    return failed ? STAYS : seconds;
}

/// Draws a failure's Dismiss button: first on its line, so a long message never pushes it out of view, or after a
/// message whose width leaves it room. True when it was pressed this frame.
[[nodiscard]] inline bool drawDismiss()
{
    const bool pressed = ImGui::SmallButton(DISMISS_LABEL);
    ImGui::SetItemTooltip("Dismiss this message");
    return pressed;
}

/// Draws a failure's Dismiss button first on its line, then the gap before the message beside it (#5232): what every
/// view's failure line starts with. True when it was pressed this frame, with no gap drawn: the line is going, so the
/// caller draws nothing more of it.
[[nodiscard]] inline bool drawDismissFirst()
{
    if (drawDismiss())
    {
        return true;
    }
    ImGui::SameLine();
    return false;
}

} // namespace App::ResultLine
