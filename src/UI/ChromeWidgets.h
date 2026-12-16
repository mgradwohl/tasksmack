#pragma once

// The shared chrome every panel and dialog draws the same way (#1200): section headers, the gap
// between sections, and the dialog footer. The arithmetic is in UI/ChromeLayout.h, where it is
// tested without ImGui.

#include "UI/ChromeLayout.h"
#include "UI/DialogMetrics.h"
#include "UI/Theme.h"
#include "UI/Widgets.h"

#include <imgui.h>
#include <imgui_internal.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <optional>
#include <string_view>

namespace UI::Widgets
{

/// A section header: the icon and title in the bold body font, then an optional quieter detail in
/// the muted colour, all on one line (#1200).
///
/// The headers used to be body-weight text with a debug counter appended -- "CPU Usage (300
/// samples)" -- so title, value and note all shared one weight and the eye had nowhere to land. The
/// title is now a weight apart from the text beneath it, at the same size, so a header row is as tall
/// as before and nothing laid out around it moves. A sample count belongs in @p sampleCount, which
/// shows on hover; it is never part of the title.
///
/// The header is one item (a group), so a caller can put something on its line with SameLine() --
/// every chart's value strip is placed after the item drawn just before it -- or attach its own
/// tooltip with the return value.
///
/// @param icon         An ICON_FA_* glyph, or nullptr for none.
/// @param title        What the section is: "CPU Usage", "Network Throughput".
/// @param detail       Quieter context shown after the title, e.g. which interface; empty for none.
/// @param sampleCount  How many samples the section's chart is drawn from, shown as a tooltip.
/// @return Whether the header is hovered, for a caller that adds its own tooltip.
inline bool
sectionHeader(const char* icon, std::string_view title, std::string_view detail = {}, std::optional<std::size_t> sampleCount = std::nullopt)
{
    const auto& theme = UI::Theme::get();
    std::array<char, 256> labelBuffer{};
    const std::string_view label =
        ChromeLayout::composeHeaderLabel(labelBuffer, (icon != nullptr) ? std::string_view{icon} : std::string_view{}, title);

    ImGui::BeginGroup();
    ImFont* bold = theme.boldFont();
    if (bold != nullptr)
    {
        ImGui::PushFont(bold, bold->LegacySize);
    }
    ImGui::PushStyleColor(ImGuiCol_Text, theme.scheme().textPrimary);
    ImGui::TextUnformatted(label.data(), label.data() + label.size());
    ImGui::PopStyleColor();
    if (bold != nullptr)
    {
        ImGui::PopFont();
    }
    if (!detail.empty())
    {
        ImGui::SameLine();
        ImGui::PushStyleColor(ImGuiCol_Text, theme.scheme().textMuted);
        ImGui::TextUnformatted(detail.data(), detail.data() + detail.size());
        ImGui::PopStyleColor();
    }
    ImGui::EndGroup();

    const bool hovered = ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip);
    if (hovered && sampleCount.has_value())
    {
        std::array<char, 64> tooltipBuffer{};
        const std::string_view tooltip = ChromeLayout::formatSampleCount(tooltipBuffer, *sampleCount);
        if (ImGui::BeginTooltip())
        {
            ImGui::TextUnformatted(tooltip.data(), tooltip.data() + tooltip.size());
            ImGui::EndTooltip();
        }
    }
    return hovered;
}

/// Quieter context after the last item, on its line: "current: Best-effort (level 4)" after the I/O
/// priority row's Apply (#1493). Drawn only when it fits before the window's content edge, and drawn
/// rather than submitted, so the item before it stays the last item and the row's content width is
/// its controls'. A caller that must always show @p text puts it in a tooltip as well.
/// @return Whether it was drawn.
inline bool trailingNote(std::string_view text)
{
    const auto& theme = UI::Theme::get();
    const ImVec2 textSize = ImGui::CalcTextSize(text.data(), text.data() + text.size());
    const float x = ImGui::GetItemRectMax().x + ImGui::GetStyle().ItemSpacing.x;
    const ImGuiWindow* window = ImGui::GetCurrentWindowRead();
    if (x + textSize.x > window->WorkRect.Max.x)
    {
        return false;
    }
    const float y = ImGui::GetItemRectMin().y + ((ImGui::GetItemRectSize().y - textSize.y) * 0.5F);
    ImGui::GetWindowDrawList()->AddText(ImVec2(x, y), ImGui::GetColorU32(theme.scheme().textMuted), text.data(), text.data() + text.size());
    return true;
}

/// The vertical gap between two sections of a dialog or pane (#1200): ChromeLayout's
/// SECTION_GAP_ITEM_SPACINGS item spacings, so it scales with the style. Use it where a new section
/// starts, in place of a run of Spacing() calls.
inline void sectionGap()
{
    ImGui::Dummy(ImVec2(0.0F, ChromeLayout::sectionGapItemHeight(ImGui::GetStyle().ItemSpacing.y)));
}

/// One button of a dialog footer.
struct DialogFooterButton
{
    const char* label = nullptr;        ///< Visible label and ID; nullptr: no button in this slot.
    const ButtonFills* fills = nullptr; ///< Its own fill (Save, a destructive confirm); nullptr: an ordinary button.
    const char* tooltip = nullptr;      ///< Shown on hover, disabled or not; nullptr: none.
    bool disabled = false;              ///< Drawn disabled, and never reported pressed (Apply with nothing chosen, #1881).
};

/// Which footer button was pressed this frame.
enum class DialogFooterAction : std::uint8_t
{
    None,
    Primary,
    Secondary,
    Leading,
};

/// A dialog action button's preferred width: wide enough for the widest of @p labels, and never
/// below @p minWidthEm (see UI::DialogMetrics::computeActionButtonWidth()). Both action buttons of a
/// footer share it, so the pair reads as a pair.
[[nodiscard]] inline float footerButtonWidth(std::initializer_list<const char*> labels, float minWidthEm)
{
    float widest = 0.0F;
    for (const char* label : labels)
    {
        widest = std::max(widest, ImGui::CalcTextSize(label).x);
    }
    return UI::DialogMetrics::computeActionButtonWidth(widest, ImGui::GetFontSize(), minWidthEm);
}

/// Width of a footer's leading button, which is sized to its own label.
[[nodiscard]] inline float footerLeadingButtonWidth(const char* label)
{
    return ImGui::CalcTextSize(label).x + (ImGui::GetStyle().FramePadding.x * 2.0F);
}

namespace Detail
{
inline bool drawFooterButton(const DialogFooterButton& button, float width)
{
    const auto& scheme = UI::Theme::get().scheme();
    bool clicked = false;
    ImGui::BeginDisabled(button.disabled);
    if (button.fills != nullptr)
    {
        clicked = filledButton(button.label, ImVec2(width, 0.0F), *button.fills, scheme.textPrimary, scheme.windowBg);
    }
    else
    {
        ImGui::PushStyleColor(ImGuiCol_Text, scheme.textPrimary);
        clicked = ImGui::Button(button.label, ImVec2(width, 0.0F));
        ImGui::PopStyleColor();
    }
    ImGui::EndDisabled();
    if (button.tooltip != nullptr)
    {
        ImGui::SetItemTooltip("%s", button.tooltip); // ImGuiHoveredFlags_ForTooltip allows a disabled item
    }
    return clicked && !button.disabled;
}
} // namespace Detail

/// What a footer drawn in the current window, from the current cursor, has to fit: the inputs
/// dialogFooter() lays itself out from. A dialog that reserves room for its footer before drawing it
/// (Settings) builds the same inputs with this, in the same window and frame, and passes them to
/// ChromeLayout::layoutDialogFooter(), so the reservation and the footer make the same decision.
[[nodiscard]] inline ChromeLayout::DialogFooterInput
dialogFooterInput(float preferredButtonWidth, bool hasSecondary, const char* leadingLabel, float maxRowWidth = 0.0F)
{
    return {
        .availWidth = ImGui::GetContentRegionAvail().x,
        .maxRowWidth = maxRowWidth,
        .spacing = ImGui::GetStyle().ItemSpacing.x,
        .preferredButtonWidth = preferredButtonWidth,
        .actionCount = hasSecondary ? 2U : 1U,
        .leadingWidth = (leadingLabel != nullptr) ? footerLeadingButtonWidth(leadingLabel) : 0.0F,
        .scrollbarWidth = ImGui::GetCurrentWindow()->ScrollbarSizes.x,
    };
}

/// SetNextWindowSizeConstraints() for an auto-fitting dialog, capped at @p maxSize, that rounds the
/// fitted size up to whole pixels. ImGui truncates a constrained window's size, which left a dialog
/// with a fractional-height title bar a fraction short of its contents, showing a scrollbar it did
/// not need (#1200 review, #1461). See ChromeLayout::wholePixelDialogExtent().
inline void setNextDialogSizeConstraints(const ImVec2& maxSize)
{
    ImGui::SetNextWindowSizeConstraints(ImVec2(0.0F, 0.0F),
                                        maxSize,
                                        [](ImGuiSizeCallbackData* data)
                                        {
                                            data->DesiredSize.x = ChromeLayout::wholePixelDialogExtent(data->DesiredSize.x);
                                            data->DesiredSize.y = ChromeLayout::wholePixelDialogExtent(data->DesiredSize.y);
                                        });
}

/// The footer every dialog ends with (#1200): a separator, then [leading] ... [secondary][primary],
/// with the primary action rightmost. See ChromeLayout::placeDialogFooter() for how the row fits a
/// narrow dialog, and ChromeLayout::dialogFooterHeight() for the height to reserve for it.
///
/// @param primary               The dialog's main action (OK, Save, Kill): always the rightmost button.
/// @param secondary             Usually Cancel; a null label for none.
/// @param preferredButtonWidth  Width of each action button when the row has room, e.g. from
///                              footerButtonWidth().
/// @param leading               A left-aligned extra button at its own width (Reset to defaults);
///                              a null label for none.
/// @param maxRowWidth           Most the row may grow an auto-fitting dialog to; 0: the dialog's
///                              current content width.
/// @return The button pressed this frame, if any.
inline DialogFooterAction dialogFooter(const DialogFooterButton& primary,
                                       const DialogFooterButton& secondary,
                                       float preferredButtonWidth,
                                       const DialogFooterButton& leading = {},
                                       float maxRowWidth = 0.0F)
{
    ImGui::Spacing();
    ImGui::Separator();
    ImGui::Spacing();

    const bool hasLeading = leading.label != nullptr;
    const bool hasSecondary = secondary.label != nullptr;
    const auto placement =
        ChromeLayout::placeDialogFooter(dialogFooterInput(preferredButtonWidth, hasSecondary, leading.label, maxRowWidth));

    DialogFooterAction action = DialogFooterAction::None;
    const float rowStartX = ImGui::GetCursorPosX();
    if (hasLeading)
    {
        if (Detail::drawFooterButton(leading, footerLeadingButtonWidth(leading.label)))
        {
            action = DialogFooterAction::Leading;
        }
        if (!placement.leadingOnOwnRow)
        {
            ImGui::SameLine();
        }
    }
    if (hasSecondary)
    {
        ImGui::SetCursorPosX(rowStartX + placement.secondaryX);
        if (Detail::drawFooterButton(secondary, placement.buttonWidth))
        {
            action = DialogFooterAction::Secondary;
        }
        ImGui::SameLine();
    }
    ImGui::SetCursorPosX(rowStartX + placement.primaryX);
    if (Detail::drawFooterButton(primary, placement.buttonWidth))
    {
        action = DialogFooterAction::Primary;
    }
    return action;
}

/// Whether Escape was pressed this frame to dismiss the dialog being drawn: call it between the
/// dialog's Begin()/BeginPopupModal() and its End. Every dialog takes Escape as its Cancel -- or as
/// its only button, where that just acknowledges (About's OK) -- and never as its primary action
/// (#1944); ImGui's own Escape handling leaves a modal open.
///
/// Only while the dialog (or a child of it) has focus, and not while a text field has the keyboard:
/// there Escape belongs to the field, which reverts its edit. A dialog with a combo also skips the
/// frame after one was open -- ImGui closes the combo on that same press and hands focus back to the
/// dialog (see SettingsDialog's comboOpenLastFrame).
[[nodiscard]] inline bool dialogEscapePressed()
{
    return ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows) && !ImGui::GetIO().WantTextInput &&
           ImGui::IsKeyPressed(ImGuiKey_Escape, false);
}

} // namespace UI::Widgets
