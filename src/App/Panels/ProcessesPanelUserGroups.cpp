// The Processes table's Group: User, with the signed-in sessions (#3377): each signed-in account's
// sessions under its header, their status and sign-in time, and their Lock, Disconnect and Sign out. The
// groups are built in UserGrouping (buildUserGroups()), from the sessions UserSessionsFeed publishes; this is
// the panel's drawing of them, apart from ProcessesPanel.cpp, which draws every other row.

#include "App/Panels/ProcessGrouping.h"
#include "App/Panels/ProcessTreeIndent.h"
#include "App/Panels/ProcessesPanel.h"
#include "App/Panels/SessionActionControl.h"
#include "App/Panels/SessionActionView.h"
#include "App/Panels/UserGrouping.h"
#include "App/Panels/UserSessionsFeed.h"
#include "App/ProcessColumnConfig.h"
#include "Domain/UsersModel.h"
#include "Platform/IUserSessions.h"
#include "UI/CellText.h"
#include "UI/IconsFontAwesome6.h"
#include "UI/LabelledText.h"
#include "UI/Theme.h"

#include <imgui.h>

#include <cstddef>
#include <string>
#include <utility>

namespace App
{

namespace
{

constexpr const char* SESSION_MENU_POPUP_ID = "##UserSessionMenu";

/// Whether the table shows @p column this frame: a hidden one is drawn into nowhere.
[[nodiscard]] bool tableShows(ProcessColumn column)
{
    return (ImGui::TableGetColumnFlags(static_cast<int>(toIndex(column))) & ImGuiTableColumnFlags_IsEnabled) != 0;
}

} // namespace

void ProcessesPanel::refreshSessions()
{
    if (m_UserSessions == nullptr)
    {
        return;
    }
    // Read only while this table shows them, grouped by User (ProcessGrouping::sessionsDemand()); only a
    // change does anything.
    m_UserSessions->setProcessesView(m_IsActiveTab, m_GroupBy);
    // The session actions' worker: a finished one's line, which goes after a while, and the session's new
    // state read at once. Whatever the grouping (#3803): an action started under Group: User finishes, and its line
    // times out, after the grouping changed, so it isn't stale when Group: User comes back.
    if (SessionActionControl* const actions = m_UserSessions->actions(); actions != nullptr)
    {
        if (actions->busy() && !std::exchange(m_SessionActionSeen, true))
        {
            dismissRowResult(); // the last row action's line: this later action's takes its place (#4757)
            m_SessionStartedDuringRowAction = rowActionRunning();
        }
        actions->update(ImGui::GetIO().DeltaTime);
        m_SessionActionSeen = actions->busy();
        if (m_GroupBy != ProcessGrouping::GroupBy::User && !actions->busy() && actions->result().failed())
        {
            actions->dismissResult(); // a failure stays only where it is shown (#4757)
        }
        if (actions->takeDone())
        {
            m_UserSessions->requestRefresh();
        }
    }
    const Domain::UsersModel* const model = m_UserSessions->model();
    if (model == nullptr || m_GroupBy != ProcessGrouping::GroupBy::User)
    {
        m_SessionsPublication.reset();
        return;
    }
    if (!m_SessionsPublication || m_SessionsPublication->version != model->version())
    {
        m_SessionsPublication = model->publication(); // shared, not copied: one atomic load with nothing new
    }
}

void ProcessesPanel::renderSessionsReadFailure() const
{
    // One muted line, and the processes as ever; Unsupported (a synthetic run, no logind) says nothing.
    if (m_GroupBy != ProcessGrouping::GroupBy::User || !m_SessionsPublication ||
        m_SessionsPublication->status != Platform::UserSessionsStatus::Failed)
    {
        return;
    }
    UI::Widgets::labelledTextColored(UI::Theme::get().scheme().textMuted,
                                     ICON_FA_TRIANGLE_EXCLAMATION "  Signed-in sessions couldn't be read: ",
                                     m_SessionsPublication->detail);
}

void ProcessesPanel::renderSessionMenu()
{
    // One popup at panel level, as the row menu is, opened by ID from a session row or a header.
    m_SessionMenuPopupId = ImGui::GetID(SESSION_MENU_POPUP_ID);
    if (!ImGui::BeginPopup(SESSION_MENU_POPUP_ID))
    {
        m_SessionMenuTarget.reset();
        return;
    }
    if (m_SessionMenuTarget.has_value() && m_UserSessions != nullptr)
    {
        // The session menu's items, for the copy taken at the right-click (#1365): a regroup can't change it.
        const SessionMenuChoice choice = renderSessionMenuItems(m_UserSessions->sessionMenu(), *m_SessionMenuTarget);
        if (SessionActionControl* const actions = m_UserSessions->actions(); actions != nullptr && choice.any())
        {
            startSessionChoice(*actions, choice);
        }
    }
    ImGui::EndPopup();
}

void ProcessesPanel::renderSessionRow(std::size_t groupIndex, std::size_t sessionIndex)
{
    const Platform::UserSession& session = m_Groups[groupIndex].sessions[sessionIndex];
    ImGui::TableNextRow();
    const auto& scheme = UI::Theme::get().scheme();
    // Its name and status, built once per groups rebuild and the status once a minute (#3807), not every frame.
    GroupRowTexts& texts = groupRowTexts(groupIndex);
    const std::string& status = texts.sessionStatus[sessionIndex];
    if (texts.sessionName.size() != m_Groups[groupIndex].sessions.size())
    {
        texts.sessionName.assign(m_Groups[groupIndex].sessions.size(), {});
    }
    if (texts.sessionSignIn.size() != m_Groups[groupIndex].sessions.size())
    {
        // Sign-in times never change for a session: formatted once per groups rebuild, not every frame (#4382).
        texts.sessionSignIn.clear();
        texts.sessionSignIn.reserve(m_Groups[groupIndex].sessions.size());
        for (const Platform::UserSession& listed : m_Groups[groupIndex].sessions)
        {
            texts.sessionSignIn.push_back(UserGrouping::sessionSignInTime(listed));
            ++m_SessionSignInBuilds;
        }
    }
    std::string& rowName = texts.sessionName[sessionIndex];
    if (rowName.empty())
    {
        rowName = std::string(ICON_FA_DESKTOP "  ") + UserGrouping::sessionRowName(session);
    }
    const bool statusColumnShown = tableShows(ProcessColumn::Status);
    int colIdx = 0;
    for (const ProcessColumn col : allProcessColumns())
    {
        const bool columnVisible = ImGui::TableSetColumnIndex(colIdx);
        ++colIdx;
        if (col == ProcessColumn::PID)
        {
            // The row's hover and right-click target, as a process row's; a click selects nothing.
            ImGui::PushID("session");
            ImGui::PushID(session.id.c_str());
            static_cast<void>(
                ImGui::Selectable("##session", false, ImGuiSelectableFlags_SpanAllColumns | ImGuiSelectableFlags_AllowOverlap));
            if (ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip)) // built only when shown, not every frame
            {
                ImGui::SetTooltip("%s", UserGrouping::sessionTooltip(session).c_str());
            }
            // Nothing is offered on a session not readable: who it belongs to can't be confirmed.
            if (m_UserSessions != nullptr && session.unreadable.empty() && m_UserSessions->sessionMenu().any() &&
                ImGui::IsItemClicked(ImGuiMouseButton_Right))
            {
                m_SessionMenuTarget = session;
                ImGui::OpenPopup(m_SessionMenuPopupId);
            }
            ImGui::PopID();
            ImGui::PopID();
            continue;
        }
        if (!columnVisible)
        {
            continue;
        }
        if (col == ProcessColumn::Name)
        {
            // One level in, as the account's processes are; the status beside the place when Status is hidden.
            const float indent = ProcessTreeIndent::INDENT_PER_LEVEL_EM * ImGui::GetFontSize();
            ImGui::Indent(indent);
            ImGui::PushStyleColor(ImGuiCol_Text, scheme.textMuted);
            if (statusColumnShown)
            {
                UI::Widgets::cellText(rowName);
            }
            else
            {
                // " · " and the status, with the Status column hidden: built when either changes, not every frame (#5002).
                std::string& withStatus = texts.sessionNameStatus[sessionIndex];
                if (withStatus.empty())
                {
                    withStatus = rowName;
                    withStatus += " \xC2\xB7 ";
                    withStatus += status;
                    ++m_SessionNameStatusBuilds;
                }
                UI::Widgets::cellText(withStatus);
            }
            ImGui::PopStyleColor();
            ImGui::Unindent(indent);
        }
        else if (col == ProcessColumn::Status)
        {
            ImGui::PushStyleColor(ImGuiCol_Text, scheme.textMuted);
            UI::Widgets::cellText(status);
            ImGui::PopStyleColor();
        }
        else if (col == ProcessColumn::StartTime)
        {
            if (const std::string& signedIn = texts.sessionSignIn[sessionIndex]; !signedIn.empty())
            {
                UI::Widgets::cellText(signedIn,
                                      {.rightAligned = true, .clippedTooltip = true, .layoutFullText = true, .trailingReservePx = 0.0F});
            }
        }
    }
}

void ProcessesPanel::renderNoMatchesRow()
{
    ImGui::TableNextRow();
    if (!ImGui::TableSetColumnIndex(static_cast<int>(toIndex(ProcessColumn::Name))))
    {
        return;
    }
    const float indent = ProcessTreeIndent::INDENT_PER_LEVEL_EM * ImGui::GetFontSize();
    ImGui::Indent(indent);
    ImGui::PushStyleColor(ImGuiCol_Text, UI::Theme::get().scheme().textMuted);
    UI::Widgets::cellText(UserGrouping::NO_MATCHING_PROCESSES);
    ImGui::PopStyleColor();
    ImGui::Unindent(indent);
}

} // namespace App
