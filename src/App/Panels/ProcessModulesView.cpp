#include "ProcessModulesView.h"

#include "AuthenticateToReadButton.h"
#include "Platform/IProcessModules.h"
#include "SectionCopyButton.h"
#include "SectionCopyText.h"
#include "UI/CellText.h"
#include "UI/FrameOutline.h"
#include "UI/IconsFontAwesome6.h"
#include "UI/Theme.h"

#include <imgui.h>

#include <algorithm>
#include <cstddef>
#include <span>
#include <string>

#include <misc/cpp/imgui_stdlib.h>

namespace App
{

void ProcessModulesView::render(bool hasModules)
{
    if (!hasModules)
    {
        return; // synthetic runs: no section at all
    }
    // The count, once a read has listed the modules, formatted only when it changes; the ### keeps
    // the header's ID (and its open state) the same as the count changes.
    const bool listed = m_HasRead && m_Status == Platform::ModulesReadStatus::Ok;
    // Collapsed by default: nothing is read until it is opened.
    SectionCopyButton::allowOverNextHeader();
    if (!ImGui::CollapsingHeader(m_Header.label(listed, m_Rows.size(), ICON_FA_PLUG "  Modules", "###ProcessModules")))
    {
        return;
    }
    SectionCopyButton::renderOverHeader("Modules", !m_Rows.empty(), [this] { return copyText(); });
    markDrawnOpen();

    const auto& scheme = UI::Theme::get().scheme();
    if (!m_HasRead)
    {
        ImGui::TextColored(scheme.textMuted, "Reading...");
        return;
    }
    if (m_Status != Platform::ModulesReadStatus::Ok)
    {
        // A muted note, not an empty table (which would read as "no modules") and not an error:
        // protected and elevated processes refuse this routinely.
        std::string text(Detail::modulesStatusText(m_Status));
        if (m_Status == Platform::ModulesReadStatus::Failed && !m_Detail.empty())
        {
            text += ": " + m_Detail;
        }
        ImGui::PushStyleColor(ImGuiCol_Text, scheme.textMuted);
        ImGui::TextWrapped("%s", text.c_str());
        ImGui::PopStyleColor();
        // Another user's process: an administrator can read it (#2309).
        Detail::drawAuthenticateToReadButton(*this, "modules");
        return;
    }
    if (m_Truncated)
    {
        ImGui::PushStyleColor(ImGuiCol_Text, scheme.textMuted);
        ImGui::TextWrapped("Showing the first %zu modules", m_Rows.size());
        ImGui::PopStyleColor();
    }
    if (m_Rows.empty())
    {
        ImGui::TextColored(scheme.textMuted, "No modules loaded");
        return;
    }
    renderTable();
}

void ProcessModulesView::renderTable()
{
    ImGui::SetNextItemWidth(-1.0F);
    {
        const UI::Widgets::FrameOutlineScope frameOutline;
        ImGui::InputTextWithHint("##ModulesFilter", ICON_FA_FILTER "  Filter by name or path", &m_Filter);
    }
    const std::span<const std::size_t> visible = filteredRows();
    if (visible.empty())
    {
        ImGui::TextColored(UI::Theme::get().scheme().textMuted, "No modules match the filter");
        return;
    }

    // Tall enough for the rows up to a cap, plus the header; beyond it the table scrolls on its own.
    const std::size_t shownRows = std::min(visible.size(), Detail::MODULES_TABLE_MAX_VISIBLE_ROWS);
    const float rowHeight = ImGui::GetTextLineHeight() + (ImGui::GetStyle().CellPadding.y * 2.0F);
    const float tableHeight = rowHeight * static_cast<float>(shownRows + 1); // + 1: the header row

    // No module carries a version on Linux: that table has no Version column (its own ID, so the two
    // layouts keep their own column widths).
    const bool versions = hasVersions();
    constexpr ImGuiTableFlags TABLE_FLAGS = ImGuiTableFlags_Sortable | ImGuiTableFlags_ScrollY | ImGuiTableFlags_RowBg |
                                            ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_Resizable | ImGuiTableFlags_SizingStretchProp;
    if (!ImGui::BeginTable(
            versions ? "##ModulesTable" : "##ModulesTableNoVersion", versions ? 5 : 4, TABLE_FLAGS, ImVec2(0.0F, tableHeight)))
    {
        return;
    }
    using Detail::ModulesColumn;
    const auto setupColumn = [](const char* name, float weight, ModulesColumn column, ImGuiTableColumnFlags flags = 0)
    {
        ImGui::TableSetupColumn(name, ImGuiTableColumnFlags_WidthStretch | flags, weight, static_cast<ImGuiID>(column));
    };
    ImGui::TableSetupScrollFreeze(0, 1);
    setupColumn("NAME", 0.20F, ModulesColumn::Name, ImGuiTableColumnFlags_DefaultSort);
    if (versions)
    {
        setupColumn("VERSION", 0.14F, ModulesColumn::Version);
    }
    setupColumn("BASE", 0.14F, ModulesColumn::Base);
    setupColumn("SIZE", 0.09F, ModulesColumn::Size);
    setupColumn("PATH", 0.43F, ModulesColumn::Path);
    ImGui::TableHeadersRow();

    // A header click (or the first frame's default sort): re-sort the rows once, not every frame.
    if (ImGuiTableSortSpecs* specs = ImGui::TableGetSortSpecs(); specs != nullptr && specs->SpecsDirty)
    {
        if (specs->SpecsCount > 0)
        {
            const ImGuiTableColumnSortSpecs& spec = specs->Specs[0];
            setSort(static_cast<ModulesColumn>(spec.ColumnUserID), spec.SortDirection != ImGuiSortDirection_Descending);
        }
        specs->SpecsDirty = false;
    }

    // setSort() may have re-sorted: take the rows' current order.
    const std::span<const std::size_t> ordered = filteredRows();
    ImGuiListClipper clipper;
    clipper.Begin(static_cast<int>(ordered.size()), rowHeight);
    while (clipper.Step())
    {
        for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i)
        {
            const Row& row = m_Rows[ordered[static_cast<std::size_t>(i)]];
            ImGui::TableNextRow(ImGuiTableRowFlags_None, rowHeight);
            ImGui::TableNextColumn();
            UI::Widgets::cellText(row.name);
            if (versions)
            {
                ImGui::TableNextColumn();
                UI::Widgets::cellText(row.version);
            }
            ImGui::TableNextColumn();
            UI::Widgets::cellText(row.base);
            ImGui::TableNextColumn();
            UI::Widgets::cellText(row.size);
            ImGui::TableNextColumn();
            UI::Widgets::cellText(row.path);
        }
    }
    ImGui::EndTable();
}

std::string ProcessModulesView::copyText() const
{
    const bool versions = hasVersions();
    std::string text;
    SectionCopyText::appendLine(text, {"NAME", SectionCopyText::cellIf(versions, "VERSION"), "BASE", "SIZE", "PATH"});
    for (const Row& row : m_Rows)
    {
        SectionCopyText::appendLine(text, {row.name, SectionCopyText::cellIf(versions, row.version), row.base, row.size, row.path});
    }
    return text;
}

} // namespace App
