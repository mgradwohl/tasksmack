#include "StartupActionsView.h"

#include "App/Panels/ProcessActionConfirm.h"
#include "App/Panels/ResultLine.h"
#include "App/SessionAccountCheck.h"
#include "Platform/IStartupActions.h"
#include "Platform/IStartupProbe.h"
#include "Platform/SessionAccount.h"
#include "UI/IconsFontAwesome6.h"
#include "UI/LabelledText.h"
#include "UI/Theme.h"

#include <imgui.h>

#include <format>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace App
{

namespace StartupActionsDetail
{

std::string_view blockedReason(const Platform::StartupEntry& entry, const Platform::StartupActionCapabilities& caps)
{
    if (!caps.canSetEnabled)
    {
        return "Startup apps can't be changed on this system";
    }
    if (caps.perUserEntriesOtherAccount && entry.scope == Platform::StartupScope::User)
    {
        return OTHER_ACCOUNT_REASON; // another account's entry: never changed on the user's behalf (#3671)
    }
    if (entry.setByPolicy)
    {
        return "Set by your administrator or group policy";
    }
    if (!entry.notSwitchableReason.empty())
    {
        return entry.notSwitchableReason;
    }
    if (!Platform::hasSwitchableState(entry.location))
    {
        return "Run-once entries run at the next sign-in only and have no enabled state";
    }
    if (caps.perUserEntriesOtherAccount && switchIsAccounts(entry, caps))
    {
        return OTHER_ACCOUNT_SWITCH_REASON; // an all-users entry whose switch is that account's own file (#3682)
    }
    if (entry.scope == Platform::StartupScope::Machine && caps.machineEntriesNeedElevation && !caps.elevated)
    {
        return "Requires administrator";
    }
    return {};
}

bool isApplicable(bool enable, const Platform::StartupEntry& entry, const Platform::StartupActionCapabilities& caps)
{
    return entry.enabled != enable && blockedReason(entry, caps).empty();
}

std::string otherAccountScopeLabel(std::string_view account)
{
    return std::format("{} (administrator)", account);
}

std::string otherAccountNote(std::string_view account)
{
    return std::format("This TaskSmack runs as {}, not as you: the per-user entries below are that account's, and can't be changed "
                       "here. Change yours from the normal TaskSmack, the one you start yourself.",
                       account);
}

std::string confirmTitle(const StartupActionRequest& request)
{
    return std::format("Disable {}?", request.entry.name);
}

std::string confirmQuestion(const StartupActionRequest& request)
{
    using enum Platform::StartupLocation;
    const Platform::StartupLocation location = request.entry.location;
    if (location == ScheduledTaskUser || location == ScheduledTaskMachine)
    {
        // A disabled task runs on none of its triggers, not only at sign-in or boot (#3424).
        return std::format("Disable {}? The scheduled task won't run at all, at sign-in, at startup or on any other trigger, until it "
                           "is enabled again. It is kept in Task Scheduler, so nothing is removed.",
                           request.entry.name);
    }
    std::string_view kept = "Its registry entry or shortcut is kept, so nothing is removed.";
    if (location == PackagedApp)
    {
        kept = "The app and its startup task are kept, so nothing is removed.";
    }
    else if (location == XdgAutostartUser || location == XdgAutostartSystem)
    {
        kept = "Its autostart file is kept (a system one is switched off by a copy in ~/.config/autostart), so nothing is removed.";
    }
    return std::format("Disable {}? It won't start when you sign in until it is enabled again. {}", request.entry.name, kept);
}

std::string progressText(const StartupActionRequest& request)
{
    return std::format("{} {}...", request.enable ? "Enabling" : "Disabling", request.entry.name);
}

StartupActionMessage resultMessage(const StartupActionRequest& request, const Platform::StartupActionResult& result)
{
    if (result.ok)
    {
        return {.ok = true, .text = std::format("{} {}", request.enable ? "Enabled" : "Disabled", request.entry.name)};
    }
    return {
        .ok = false,
        .text = std::format("Could not {} {}: {}", request.enable ? "enable" : "disable", request.entry.name, result.message),
    };
}

} // namespace StartupActionsDetail

namespace AutoDetail = StartupActionsDetail;

StartupActionsView::StartupActionsView(std::shared_ptr<Platform::IStartupActions> actions, std::shared_ptr<SessionAccountCheck> account)
    : m_Actions(actions ? std::move(actions) : std::make_shared<Platform::UnsupportedStartupActions>()),
      m_Capabilities(m_Actions->capabilities()),
      m_Account(std::move(account))
{}

void StartupActionsView::pollAccount()
{
    if (m_Account == nullptr || m_AccountTaken)
    {
        return;
    }
    const std::optional<Platform::SessionAccount> answer = m_Account->result();
    if (!answer.has_value())
    {
        return; // still read: an action asked for meanwhile waits for it on the worker
    }
    m_AccountTaken = true;
    if (!answer->otherAccount)
    {
        return;
    }
    m_Capabilities.perUserEntriesOtherAccount = true;
    m_PerUserScopeLabel = AutoDetail::otherAccountScopeLabel(answer->account);
    m_AccountNote = AutoDetail::otherAccountNote(answer->account);
}

// A running action is waited for, by m_Worker's destructor: its result must not outlive the view it
// reports to.
StartupActionsView::~StartupActionsView() = default;

void StartupActionsView::request(StartupActionRequest request)
{
    if (busy() || m_ShowConfirm)
    {
        return;
    }
    if (!AutoDetail::needsConfirm(request))
    {
        run(std::move(request));
        return;
    }
    // Built once here, not every frame the dialog is up.
    m_ConfirmTitle = AutoDetail::confirmTitle(request);
    m_ConfirmQuestion = AutoDetail::confirmQuestion(request);
    m_Confirm = std::move(request);
    m_ShowConfirm = true;
}

void StartupActionsView::run(StartupActionRequest request)
{
    m_Result = {};
    m_Running = request;
    m_ProgressText = AutoDetail::progressText(m_Running); // once per run(), not every frame it draws (#4382)
    ++m_ProgressTextBuilds;
    // The worker owns copies of everything it uses; nothing here is shared with it but its result. An
    // action that throws is a failed result, built on the worker (BackgroundTask, #1685, #1706).
    // A per-user entry, or one whose switch is a per-user file, waits for the account check first (#3671, #3682):
    // another account's is never changed, even when asked for before the answer came, nor is one when no answer
    // comes in time (#5136).
    if (auto failed = m_Worker.start(
            [actions = m_Actions, account = m_Account, caps = m_Capabilities, request = std::move(request)]
            {
                if (AutoDetail::switchIsAccounts(request.entry, caps) && account != nullptr)
                {
                    const std::optional<Platform::SessionAccount> session = account->wait();
                    if (!session.has_value())
                    {
                        return Platform::StartupActionResult::failed(std::format("{} Try again.", SessionAccountCheck::NO_ANSWER_REASON));
                    }
                    if (session->otherAccount)
                    {
                        return Platform::StartupActionResult::failed(std::string(request.entry.scope == Platform::StartupScope::User
                                                                                     ? AutoDetail::OTHER_ACCOUNT_REASON
                                                                                     : AutoDetail::OTHER_ACCOUNT_SWITCH_REASON));
                    }
                }
                return actions->setEnabled(request.entry, request.enable);
            }))
    {
        m_Result = AutoDetail::resultMessage(m_Running, *failed);
        m_ResultSecondsLeft = ResultLine::secondsFor(!m_Result.ok, AutoDetail::RESULT_SECONDS);
    }
}

bool StartupActionsView::takeFinished()
{
    const std::optional<Platform::StartupActionResult> result = m_Worker.poll();
    if (!result.has_value())
    {
        return false;
    }
    m_Result = AutoDetail::resultMessage(m_Running, *result);
    m_ResultSecondsLeft = ResultLine::secondsFor(!m_Result.ok, AutoDetail::RESULT_SECONDS);
    return true;
}

void StartupActionsView::tick(float deltaSeconds) noexcept
{
    if (m_ResultSecondsLeft > 0.0F)
    {
        m_ResultSecondsLeft -= deltaSeconds;
        if (m_ResultSecondsLeft <= 0.0F)
        {
            dismissResult();
        }
    }
}

void StartupActionsView::dismissResult() noexcept
{
    m_Result.text.clear();
    m_ResultSecondsLeft = 0.0F;
}

void StartupActionsView::renderActionBar(const Platform::StartupEntry* selected)
{
    if (!supported())
    {
        return;
    }
    const std::string reason((selected != nullptr) ? AutoDetail::blockedReason(*selected, m_Capabilities) : std::string_view());
    const auto button = [&](bool enable, const char* label, const char* tooltip)
    {
        const bool enabled = selected != nullptr && !busy() && AutoDetail::isApplicable(enable, *selected, m_Capabilities);
        ImGui::BeginDisabled(!enabled);
        if (ImGui::Button(label) && enabled)
        {
            request({.enable = enable, .entry = *selected});
        }
        ImGui::EndDisabled();
        ImGui::SetItemTooltip("%s", reason.empty() ? tooltip : reason.c_str());
        ImGui::SameLine();
    };
    button(true, ICON_FA_CIRCLE_CHECK " Enable", "Start the selected app when you sign in");
    button(false, ICON_FA_POWER_OFF " Disable", "Don't start the selected app when you sign in (it can be enabled again)");

    const auto& scheme = UI::Theme::get().scheme();
    if (selected == nullptr)
    {
        ImGui::TextColored(scheme.textMuted, "Select a startup app");
    }
    else if (!reason.empty())
    {
        UI::Widgets::labelledTextColored(scheme.textMuted, ICON_FA_CIRCLE_INFO "  ", reason);
    }
    else
    {
        ImGui::TextColored(scheme.textMuted, "%s", selected->name.c_str());
    }
}

void StartupActionsView::renderContextMenu(const Platform::StartupEntry& entry)
{
    if (!supported() || !ImGui::BeginPopupContextItem("##StartupRowMenu"))
    {
        return;
    }
    ImGui::TextDisabled("%s", entry.name.c_str());
    ImGui::Separator();
    const std::string reason(AutoDetail::blockedReason(entry, m_Capabilities));
    const auto item = [&](bool enable, const char* label)
    {
        if (ImGui::MenuItem(label, nullptr, false, !busy() && AutoDetail::isApplicable(enable, entry, m_Capabilities)))
        {
            request({.enable = enable, .entry = entry});
        }
        if (!reason.empty())
        {
            ImGui::SetItemTooltip("%s", reason.c_str());
        }
    };
    item(true, ICON_FA_CIRCLE_CHECK "  Enable");
    item(false, ICON_FA_POWER_OFF "  Disable");
    if (!reason.empty())
    {
        ImGui::Separator();
        ImGui::TextDisabled("%s", reason.c_str());
    }
    ImGui::EndPopup();
}

void StartupActionsView::renderAccountNote() const
{
    if (m_AccountNote.empty())
    {
        return;
    }
    const auto& scheme = UI::Theme::get().scheme();
    ImGui::PushStyleColor(ImGuiCol_Text, scheme.textWarning);
    UI::Widgets::labelledTextWrapped(ICON_FA_CIRCLE_INFO "  ", m_AccountNote);
    ImGui::PopStyleColor();
}

void StartupActionsView::renderResultLine()
{
    const auto& scheme = UI::Theme::get().scheme();
    if (busy())
    {
        ImGui::TextColored(scheme.textMuted, "%s", m_ProgressText.c_str());
    }
    else if (!m_Result.text.empty())
    {
        if (!m_Result.ok)
        {
            if (ResultLine::drawDismiss())
            {
                dismissResult();
                return;
            }
            ImGui::SameLine();
        }
        // The colour comes from the result's flag, never from its text.
        ImGui::TextColored(m_Result.ok ? scheme.textSuccess : scheme.textError, "%s", m_Result.text.c_str());
    }
}

void StartupActionsView::renderConfirmation()
{
    if (!m_Confirm)
    {
        return;
    }
    switch (ProcessActionConfirm::renderLabelled(m_ShowConfirm, "Disable", true, m_ConfirmTitle, m_ConfirmQuestion))
    {
    case ProcessActionConfirm::Outcome::Confirmed:
        run(m_Confirm.value());
        m_Confirm.reset();
        break;
    case ProcessActionConfirm::Outcome::Cancelled:
        m_Confirm.reset();
        break;
    case ProcessActionConfirm::Outcome::None:
        break;
    }
}

} // namespace App
