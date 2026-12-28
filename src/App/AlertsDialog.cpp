#include "AlertsDialog.h"

#include "App/AlertText.h"
#include "App/DialogGeometry.h"
#include "App/UserConfig.h"
#include "Domain/AlertMonitor.h"
#include "UI/ChromeLayout.h"
#include "UI/ChromeWidgets.h"
#include "UI/DialogMetrics.h"
#include "UI/FrameOutline.h"
#include "UI/IconsFontAwesome6.h"
#include "UI/Theme.h"
#include "UI/Widgets.h"

#include <imgui.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <string>
#include <utility>

namespace App::AlertsDialog
{

namespace
{

constexpr const char* LIMIT_TEXT = "at or over";
constexpr const char* HOLD_TEXT = "for";

void cell(const std::string& text)
{
    ImGui::TableNextColumn();
    ImGui::PushTextWrapPos(0.0F);
    ImGui::TextUnformatted(text.data(), text.data() + text.size());
    ImGui::PopTextWrapPos();
}

void drawTable(const State& state)
{
    constexpr ImGuiTableFlags flags = ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_SizingStretchProp;
    if (!ImGui::BeginTable("##AlertsTable", 4, flags))
    {
        return;
    }
    ImGui::TableSetupColumn("Alert", ImGuiTableColumnFlags_WidthStretch, 3.0F);
    ImGui::TableSetupColumn("Highest", ImGuiTableColumnFlags_WidthStretch, 1.0F);
    ImGui::TableSetupColumn("Started", ImGuiTableColumnFlags_WidthStretch, 2.0F);
    ImGui::TableSetupColumn("Ended", ImGuiTableColumnFlags_WidthStretch, 2.0F);
    ImGui::TableHeadersRow();
    for (const AlertText::Row& row : state.rows)
    {
        ImGui::TableNextRow();
        // The ones still on stand out; the words say so too ("Now").
        ImGui::PushStyleColor(ImGuiCol_Text, row.active ? UI::Theme::get().scheme().textWarning : UI::Theme::get().scheme().textPrimary);
        cell(row.what);
        cell(row.highest);
        cell(row.started);
        cell(row.ended);
        ImGui::PopStyleColor();
    }
    ImGui::EndTable();
}

/// The settings (#3078, moved here from Settings by #5170): for each alert, a switch, and "at or over [90] % for [60] s".
/// The two numbers are disabled while it is off; one out of range is brought in when the field is left. Where a row would
/// be wider than @p maxRowWidth (large text in a small window) the condition goes under the switch, on one line or two,
/// so every field stays in reach. A kind this machine has nothing to read for (@p unreadable, #5296) can't be turned on and
/// its numbers are disabled, with a note under it; one already on can still be turned off. Its setting is kept, for a
/// machine that gains the sensor.
void renderSettings(State& state, const std::array<bool, Domain::ALERT_KIND_COUNT>& unreadable, float maxRowWidth)
{
    Domain::AlertSettings& alerts = state.alerts;
    const ImGuiStyle& style = ImGui::GetStyle();
    const float spacing = style.ItemSpacing.x;
    float widestName = 0.0F;
    float widestUnit = 0.0F;
    for (std::size_t index = 0; index < Domain::ALERT_KIND_COUNT; ++index)
    {
        const auto kind = static_cast<Domain::AlertKind>(index);
        widestName = std::max(widestName, ImGui::CalcTextSize(AlertText::kindName(kind)).x);
        widestUnit = std::max(widestUnit, ImGui::CalcTextSize(AlertText::kindUnit(kind)).x);
    }
    const float numberWidth = ImGui::CalcTextSize("0000").x + (style.FramePadding.x * 2.0F);
    const float limitWidth = ImGui::CalcTextSize(LIMIT_TEXT).x + spacing + numberWidth + spacing + widestUnit;
    const float holdWidth = ImGui::CalcTextSize(HOLD_TEXT).x + spacing + numberWidth + spacing + ImGui::CalcTextSize("s").x;
    const float indent = ImGui::GetFrameHeight() + style.ItemInnerSpacing.x; // where the switch's name starts
    const bool besideName = indent + widestName + spacing + limitWidth + spacing + holdWidth <= maxRowWidth;
    const bool holdBesideLimit = besideName || indent + limitWidth + spacing + holdWidth <= maxRowWidth;
    const float limitX = ImGui::GetCursorPosX() + indent + (besideName ? widestName + spacing : 0.0F);
    const float holdX = holdBesideLimit ? limitX + limitWidth + spacing : limitX;
    /// The next item goes at @p x: on this line when @p sameLine, else on a new one.
    const auto placeAt = [](float x, bool sameLine)
    {
        if (sameLine)
        {
            ImGui::SameLine(x);
        }
        else
        {
            ImGui::SetCursorPosX(x);
            ImGui::AlignTextToFramePadding();
        }
    };
    for (std::size_t index = 0; index < Domain::ALERT_KIND_COUNT; ++index)
    {
        const auto kind = static_cast<Domain::AlertKind>(index);
        Domain::AlertSetting& alert = alerts[kind];
        ImGui::PushID(static_cast<int>(index));
        const bool cantRead = unreadable.at(index);
        // Where nothing is read, it can't be turned on, but one that is on can still be turned off: an alert on when its
        // sensor went away stays on (no reading ends nothing), and this is how it's ended.
        ImGui::BeginDisabled(cantRead && !alert.enabled);
        UI::Widgets::outlinedCheckbox(AlertText::kindName(kind), &alert.enabled);
        ImGui::EndDisabled();
        ImGui::BeginDisabled(cantRead || !alert.enabled);
        placeAt(limitX, besideName);
        ImGui::TextUnformatted(LIMIT_TEXT);
        ImGui::SameLine();
        ImGui::SetNextItemWidth(numberWidth);
        ImGui::InputInt(THRESHOLD_ID, &alert.threshold, 0, 0);
        bool left = ImGui::IsItemDeactivatedAfterEdit();
        const char* const unit = AlertText::kindUnit(kind);
        const float toUnit = ImGui::CalcTextSize(LIMIT_TEXT).x + spacing + numberWidth + spacing;
        // "% of one core" can be too long to follow its number (#5302): it goes on a line of its own then.
        const bool unitFits = besideName || indent + toUnit + ImGui::CalcTextSize(unit).x <= maxRowWidth;
        placeAt(unitFits ? limitX + toUnit : limitX, unitFits);
        ImGui::TextUnformatted(unit);
        placeAt(holdX, holdBesideLimit);
        ImGui::TextUnformatted(HOLD_TEXT);
        ImGui::SameLine();
        ImGui::SetNextItemWidth(numberWidth);
        ImGui::InputInt(SECONDS_ID, &alert.holdSeconds, 0, 0);
        left = ImGui::IsItemDeactivatedAfterEdit() || left;
        ImGui::SameLine();
        ImGui::TextUnformatted("s");
        ImGui::EndDisabled();
        if (cantRead)
        {
            ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + maxRowWidth);
            ImGui::TextColored(UI::Theme::get().scheme().textMuted, "%s", AlertText::unreadableNote(kind));
            ImGui::PopTextWrapPos();
        }
        ImGui::PopID();
        if (left)
        {
            alerts = Domain::clampedAlertSettings(alerts);
        }
    }
    UI::Widgets::outlinedWrappedCheckbox(NOTIFY_ID, NOTIFY_LABEL, &state.notifications, maxRowWidth);
    ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + maxRowWidth);
    ImGui::TextColored(UI::Theme::get().scheme().textMuted, "%s", NOTE);
    ImGui::PopTextWrapPos();
}

} // namespace

void requestOpen(State& state, const UserSettings& settings)
{
    state.alerts = settings.alerts;
    state.notifications = settings.alertNotifications;
    state.openRequested = true;
}

bool apply(const State& state, UserSettings& settings)
{
    bool changed = false;
    if (const Domain::AlertSettings alerts = Domain::clampedAlertSettings(state.alerts); alerts != settings.alerts)
    {
        settings.alerts = alerts;
        changed = true;
    }
    if (state.notifications != settings.alertNotifications)
    {
        settings.alertNotifications = state.notifications;
        changed = true;
    }
    return changed;
}

Action render(State& state, const Domain::AlertPublication& alerts)
{
    if (!state.openRequested && !ImGui::IsPopupOpen(POPUP_ID))
    {
        state.closeRequested = false; // nothing to close either
        return Action::None;
    }
    if (state.openRequested)
    {
        ImGui::OpenPopup(POPUP_ID);
        state.openRequested = false;
        state.rowsVersion.reset(); // this time's words, whatever was built before
    }
    if (state.rowsVersion != alerts.version)
    {
        state.rows = AlertText::rows(alerts);
        state.rowsVersion = alerts.version;
    }

    // Centred, at its own width and no taller than the window leaves, as the About dialog is (#1490).
    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    const float emPx = ImGui::GetFontSize();
    ImGui::SetNextWindowPos(viewport->GetCenter(), ImGuiCond_Always, ImVec2(0.5F, 0.5F));
    const ImVec2 maxSize(UI::DialogMetrics::computeDialogMaxExtent(viewport->WorkSize.x),
                         UI::DialogMetrics::computeCompactDialogMaxExtent(viewport->WorkSize.y, ALERTS_MAX_HEIGHT_FRACTION));
    ImGui::SetNextWindowSize(ImVec2(UI::DialogMetrics::computeDialogWidth(emPx, ALERTS_WIDTH_EM, viewport->WorkSize.x), 0.0F));
    UI::Widgets::setNextDialogSizeConstraints(maxSize);
    constexpr ImGuiWindowFlags flags = ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoCollapse |
                                       ImGuiWindowFlags_NoDocking | ImGuiWindowFlags_NoSavedSettings;
    if (!ImGui::BeginPopupModal(POPUP_ID, nullptr, flags))
    {
        return Action::None;
    }
    UI::Widgets::keepCurrentWindowInViewport();
    // Escape and a close request cancel, as Cancel does: the edits are dropped, and the next open loads the stored ones.
    bool close = UI::Widgets::dialogEscapePressed() || std::exchange(state.closeRequested, false);
    Action action = Action::None;

    // The settings and the list scroll, so Cancel and Save stay in the window whatever its size (#1129).
    const ImGuiStyle& style = ImGui::GetStyle();
    const float buttonWidth = UI::Widgets::footerButtonWidth({CANCEL_LABEL, SAVE_LABEL}, SETTINGS_BUTTON_MIN_EM);
    const float footerHeight =
        style.ItemSpacing.y + UI::ChromeLayout::layoutDialogFooter(
                                  UI::Widgets::dialogFooterInput(buttonWidth, true, nullptr), style.ItemSpacing.y, ImGui::GetFrameHeight())
                                  .height;
    const float reserved = ImGui::GetFrameHeight() + (style.WindowPadding.y * 2.0F) + footerHeight;
    const float bodyMaxHeight =
        UI::DialogMetrics::computeScrollableBodyMaxHeight(maxSize.y, reserved, ImGui::GetFrameHeightWithSpacing() * 2.0F);
    UI::Widgets::setNextDialogSizeConstraints(ImVec2(maxSize.x, bodyMaxHeight));
    ImGui::BeginChild("##AlertsBody", ImVec2(0.0F, 0.0F), ImGuiChildFlags_AutoResizeY);
    // The body's width is the dialog's, set above, so the rows can be fitted to it without feeding back into it.
    const float rowWidth = ImGui::GetContentRegionAvail().x;
    (void) UI::Widgets::sectionHeader(ICON_FA_TRIANGLE_EXCLAMATION, "Alerts");
    ImGui::Separator();
    ImGui::Spacing();
    renderSettings(state, alerts.unreadable, rowWidth);
    UI::Widgets::sectionGap();

    (void) UI::Widgets::sectionHeader(ICON_FA_CLOCK, "This session");
    ImGui::Separator();
    ImGui::Spacing();
    if (state.rows.empty())
    {
        ImGui::TextWrapped("%s", EMPTY_TEXT);
    }
    else
    {
        drawTable(state);
    }
    ImGui::EndChild();

    // [Cancel][Save], as Settings has them (#1200): Save fills with the success colour.
    const auto& theme = UI::Theme::get();
    const UI::Widgets::ButtonFills saveFills{
        .resting = theme.scheme().successButton,
        .hovered = theme.scheme().successButtonHovered,
        .pressed = theme.scheme().successButtonActive,
    };
    const UI::Widgets::DialogFooterButton saveButton{.label = SAVE_LABEL, .fills = &saveFills, .tooltip = nullptr};
    const UI::Widgets::DialogFooterButton cancelButton{.label = CANCEL_LABEL, .fills = nullptr, .tooltip = nullptr};
    switch (UI::Widgets::dialogFooter(saveButton, cancelButton, buttonWidth))
    {
    case UI::Widgets::DialogFooterAction::Primary:
        action = Action::Save;
        close = true;
        break;
    case UI::Widgets::DialogFooterAction::Secondary:
        close = true;
        break;
    case UI::Widgets::DialogFooterAction::Leading:
    case UI::Widgets::DialogFooterAction::None:
        break;
    }
    if (close)
    {
        ImGui::CloseCurrentPopup();
    }
    ImGui::EndPopup();
    return action;
}

} // namespace App::AlertsDialog
