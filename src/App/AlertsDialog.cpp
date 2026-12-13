#include "AlertsDialog.h"

#include "App/AlertText.h"
#include "App/DialogGeometry.h"
#include "Domain/AlertMonitor.h"
#include "UI/ChromeLayout.h"
#include "UI/ChromeWidgets.h"
#include "UI/DialogMetrics.h"
#include "UI/Theme.h"
#include "UI/Widgets.h"

#include <imgui.h>

#include <string>
#include <utility>

namespace App::AlertsDialog
{

namespace
{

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

} // namespace

void render(State& state, const Domain::AlertPublication& alerts)
{
    if (!state.openRequested && !ImGui::IsPopupOpen(POPUP_ID))
    {
        state.closeRequested = false; // nothing to close either
        return;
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
        return;
    }
    UI::Widgets::keepCurrentWindowInViewport();
    bool close = UI::Widgets::dialogEscapePressed() || std::exchange(state.closeRequested, false);

    // The list scrolls, so Close stays in the window whatever its length (#1129).
    const ImGuiStyle& style = ImGui::GetStyle();
    const float closeWidth = UI::Widgets::footerButtonWidth({CLOSE_LABEL}, ABOUT_BUTTON_MIN_EM);
    const float footerHeight =
        style.ItemSpacing.y + UI::ChromeLayout::layoutDialogFooter(
                                  UI::Widgets::dialogFooterInput(closeWidth, false, nullptr), style.ItemSpacing.y, ImGui::GetFrameHeight())
                                  .height;
    const float reserved = ImGui::GetFrameHeight() + (style.WindowPadding.y * 2.0F) + footerHeight;
    const float bodyMaxHeight =
        UI::DialogMetrics::computeScrollableBodyMaxHeight(maxSize.y, reserved, ImGui::GetFrameHeightWithSpacing() * 2.0F);
    UI::Widgets::setNextDialogSizeConstraints(ImVec2(maxSize.x, bodyMaxHeight));
    ImGui::BeginChild("##AlertsBody", ImVec2(0.0F, 0.0F), ImGuiChildFlags_AutoResizeY);
    if (state.rows.empty())
    {
        ImGui::TextWrapped("%s", EMPTY_TEXT);
    }
    else
    {
        drawTable(state);
    }
    ImGui::EndChild();

    const UI::Widgets::DialogFooterButton closeButton{.label = CLOSE_LABEL, .fills = nullptr, .tooltip = nullptr};
    if (UI::Widgets::dialogFooter(closeButton, {}, closeWidth) == UI::Widgets::DialogFooterAction::Primary)
    {
        close = true;
    }
    if (close)
    {
        ImGui::CloseCurrentPopup();
    }
    ImGui::EndPopup();
}

} // namespace App::AlertsDialog
