/// @file test_AlertsView.cpp
/// @brief The alerts in the app (#3078): the words for each, the status bar button's label, and the Alerts dialog (#5170),
/// headless -- opened on request with the stored settings above the list, kept up to date, Save reporting the edits and
/// apply() writing only the alerts, Cancel, Escape or a close request dropping them, and inside a small window.

#include "App/AlertText.h"
#include "App/AlertsDialog.h"
#include "App/UserConfig.h"
#include "Domain/AlertMonitor.h"
#include "UI/Format.h"

#include <gtest/gtest.h>
#include <imgui.h>
#include <imgui_internal.h> // GetTopMostPopupModal(), ImHashStr(), ActivateItemByID(), the log buffer

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace App
{
namespace
{

using Domain::AlertKind;
using Domain::AlertPublication;
using Domain::AlertRecord;

constexpr std::int64_t STARTED = 1'797'000'000;

[[nodiscard]] AlertRecord alertRecord(AlertKind kind, std::optional<std::int64_t> endedAt)
{
    AlertRecord record;
    record.kind = kind;
    record.threshold = 90;
    record.holdSeconds = 60;
    record.peak = 97.25;
    record.startedAt = STARTED;
    record.endedAt = endedAt;
    return record;
}

[[nodiscard]] AlertPublication publicationOf(std::vector<AlertRecord> records)
{
    AlertPublication list;
    list.version = 1;
    for (const AlertRecord& record : records)
    {
        list.activeCount += record.endedAt.has_value() ? 0U : 1U;
    }
    list.records = std::move(records);
    return list;
}

TEST(AlertTextTest, ARowSaysWhatTheAlertWasSetToAndHowItWent)
{
    AlertRecord process = alertRecord(AlertKind::ProcessCpu, STARTED + 30);
    process.processName = "make";
    process.pid = 4242;
    process.processExited = true;
    const std::vector<AlertText::Row> rows = AlertText::rows(
        publicationOf({alertRecord(AlertKind::Memory, STARTED + 90), process, alertRecord(AlertKind::CpuTemperature, std::nullopt)}));
    ASSERT_EQ(rows.size(), 3U);
    EXPECT_EQ(rows[0].what, "CPU temperature at or over 90°C for 1m") << "newest first";
    EXPECT_EQ(rows[0].highest, UI::Format::formatCelsius(97.25));
    EXPECT_EQ(rows[0].ended, "Now");
    EXPECT_TRUE(rows[0].active);
    EXPECT_EQ(rows[1].what, "make (4242): CPU at or over 90% of one core for 1m");
    EXPECT_EQ(rows[1].ended, UI::Format::formatEpochDateTime(STARTED + 30) + " (process exited)");
    EXPECT_FALSE(rows[1].active);
    EXPECT_EQ(rows[2].what, "Memory at or over 90% for 1m");
    EXPECT_EQ(rows[2].highest, UI::Format::formatPercent(97.25));
    EXPECT_EQ(rows[2].started, UI::Format::formatEpochDateTime(STARTED));
    EXPECT_EQ(rows[2].ended, UI::Format::formatEpochDateTime(STARTED + 90));
}

TEST(AlertTextTest, AnAlertNoLongerReadSaysSo)
{
    AlertRecord unread = alertRecord(AlertKind::CpuTemperature, STARTED + 30);
    unread.unread = true;
    const std::vector<AlertText::Row> rows = AlertText::rows(publicationOf({unread}));
    ASSERT_EQ(rows.size(), 1U);
    EXPECT_EQ(rows[0].ended, UI::Format::formatEpochDateTime(STARTED + 30) + " (no longer read)");
}

TEST(AlertTextTest, TheStatusBarSaysHowManyAreOnThenHowManyThereWere)
{
    EXPECT_TRUE(AlertText::statusLabel({}).empty()) << "no alert yet: no button";
    const AlertRecord ended = alertRecord(AlertKind::Memory, STARTED + 90);
    const AlertRecord cpu = alertRecord(AlertKind::Cpu, std::nullopt);
    const AlertRecord process = alertRecord(AlertKind::ProcessCpu, std::nullopt);
    EXPECT_TRUE(AlertText::statusLabel(publicationOf({ended, cpu})).contains("CPU alert###Alerts"));
    EXPECT_TRUE(AlertText::statusLabel(publicationOf({process})).contains("Process CPU alert###Alerts"));
    EXPECT_TRUE(AlertText::statusLabel(publicationOf({ended, cpu, process})).contains("2 alerts###Alerts"));
    EXPECT_EQ(AlertText::statusLabel(publicationOf({ended})), "1 past alert###Alerts");
    EXPECT_EQ(AlertText::statusLabel(publicationOf({ended, ended})), "2 past alerts###Alerts");
}

class AlertsDialogRenderTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        m_Context = ImGui::CreateContext();
        ImGuiIO& io = ImGui::GetIO();
        io.IniFilename = nullptr;
        io.LogFilename = nullptr;
        io.DisplaySize = ImVec2(1280.0F, 720.0F);
        io.DeltaTime = 1.0F / 60.0F;
        io.BackendFlags |= ImGuiBackendFlags_RendererHasTextures; // ImGui owns the font atlas
        io.Fonts->AddFontDefault();
    }

    void TearDown() override
    {
        ImGui::DestroyContext(m_Context);
    }

    std::string frame()
    {
        ImGui::NewFrame();
        ImGui::LogToBuffer();
        const AlertsDialog::Action action = AlertsDialog::render(m_State, m_Alerts);
        if (action != AlertsDialog::Action::None)
        {
            m_Action = action;
        }
        std::string text = GImGui->LogBuffer.c_str();
        ImGui::LogFinish();
        if (const ImGuiWindow* modal = ImGui::GetTopMostPopupModal(); modal != nullptr)
        {
            m_Pos = modal->Pos;
            m_Size = modal->Size;
        }
        ImGui::Render();
        return text;
    }

    std::string settle()
    {
        std::string text;
        for (int count = 0; count < 6; ++count)
        {
            text = frame();
        }
        return text;
    }

    /// Opens it on m_Stored, as the shell does on an OpenAlertsEvent.
    std::string open()
    {
        AlertsDialog::requestOpen(m_State, m_Stored);
        return settle();
    }

    [[nodiscard]] static bool isOpen()
    {
        return !GImGui->OpenPopupStack.empty();
    }

    /// The modal's scrolling body, where the settings and the list are.
    [[nodiscard]] static const ImGuiWindow* body()
    {
        const ImGuiWindow* modal = ImGui::GetTopMostPopupModal();
        if (modal == nullptr)
        {
            return nullptr;
        }
        for (const ImGuiWindow* window : GImGui->Windows)
        {
            if (window->ParentWindow == modal && std::string_view{window->Name}.contains("##AlertsBody"))
            {
                return window;
            }
        }
        return nullptr;
    }

    /// The ID of @p label in the body, under @p kind's row when given.
    [[nodiscard]] static ImGuiID bodyItem(const char* label, std::optional<int> kind = std::nullopt)
    {
        const ImGuiWindow* window = body();
        if (window == nullptr)
        {
            return 0;
        }
        const ImGuiID seed = kind.has_value() ? ImHashData(&*kind, sizeof(*kind), window->ID) : window->ID;
        return ImHashStr(label, 0, seed);
    }

    /// Presses @p label in the body, under @p kind's row when given, and lets it
    /// take effect.
    void pressInBody(const char* label, std::optional<int> kind = std::nullopt)
    {
        const ImGuiID id = bodyItem(label, kind);
        ASSERT_NE(id, 0U);
        ImGui::ActivateItemByID(id);
        static_cast<void>(settle());
    }

    /// Presses Cancel, a plain footer button on the modal.
    void pressCancel()
    {
        const ImGuiWindow* modal = ImGui::GetTopMostPopupModal();
        ASSERT_NE(modal, nullptr);
        ImGui::ActivateItemByID(ImHashStr(AlertsDialog::CANCEL_LABEL, 0, modal->ID));
        static_cast<void>(settle());
    }

    /// Presses Save: UI::Widgets::filledButton's "##filled" under the label's ID,
    /// on the modal.
    void pressSave()
    {
        const ImGuiWindow* modal = ImGui::GetTopMostPopupModal();
        ASSERT_NE(modal, nullptr);
        ImGui::ActivateItemByID(ImHashStr("##filled", 0, ImHashStr(AlertsDialog::SAVE_LABEL, 0, modal->ID)));
        static_cast<void>(settle());
    }

    AlertsDialog::State m_State;
    AlertPublication m_Alerts;
    UserSettings m_Stored;                        ///< What config.toml holds, as far as the dialog knows
    std::optional<AlertsDialog::Action> m_Action; ///< The last action render() returned other than None
    ImVec2 m_Pos;
    ImVec2 m_Size;

  private:
    ImGuiContext* m_Context = nullptr;
};

TEST_F(AlertsDialogRenderTest, OpensOnRequestAndFollowsTheList)
{
    EXPECT_TRUE(settle().empty());
    EXPECT_FALSE(isOpen());

    const std::string empty = open();
    EXPECT_TRUE(empty.contains("No alerts this session")) << empty;
    EXPECT_FALSE(empty.contains("in Settings")) << "the alerts are turned on here now (#5170)";
    m_Alerts = publicationOf({alertRecord(AlertKind::Cpu, std::nullopt)});
    const std::string active = settle();
    EXPECT_TRUE(active.contains("CPU at or over 90% for 1m")) << active;
    EXPECT_TRUE(active.contains("Now")) << active;
    m_Alerts = publicationOf({alertRecord(AlertKind::Cpu, STARTED + 90)});
    m_Alerts.version = 2;
    EXPECT_FALSE(settle().contains("Now")) << "it ended while the list was open";
}

// #5170: the settings are at the top, loaded from what is stored, above this
// session's list.
TEST_F(AlertsDialogRenderTest, TheSettingsAreLoadedAboveTheList)
{
    m_Stored.alerts[AlertKind::Memory] = {.enabled = true, .threshold = 70, .holdSeconds = 15};
    m_Stored.alertNotifications = false;
    const std::string text = open();
    ASSERT_TRUE(isOpen());
    EXPECT_EQ(m_State.alerts, m_Stored.alerts);
    EXPECT_FALSE(m_State.notifications);
    const std::size_t settings = text.find("at or over");
    const std::size_t notify = text.find(AlertsDialog::NOTIFY_LABEL);
    const std::size_t list = text.find("No alerts this session");
    ASSERT_NE(settings, std::string::npos) << text;
    ASSERT_NE(notify, std::string::npos) << text;
    ASSERT_NE(list, std::string::npos) << text;
    EXPECT_LT(settings, list);
    EXPECT_LT(notify, list);
    EXPECT_TRUE(text.contains(AlertsDialog::NOTE)) << text;
}

// #5170: Save closes it and hands the edits to the shell; apply() writes only
// the alerts' fields.
TEST_F(AlertsDialogRenderTest, SaveReportsTheEditsAndApplyWritesOnlyTheAlerts)
{
    m_Stored.refreshIntervalMs = 250; // Settings' own, which apply() must leave alone
    static_cast<void>(open());
    ASSERT_TRUE(isOpen());
    pressInBody("One process's CPU", static_cast<int>(AlertKind::ProcessCpu));
    pressInBody(AlertsDialog::NOTIFY_ID);
    EXPECT_TRUE(m_State.alerts[AlertKind::ProcessCpu].enabled);
    EXPECT_FALSE(m_State.alerts[AlertKind::Cpu].enabled);
    EXPECT_FALSE(m_State.notifications);
    pressSave();
    EXPECT_FALSE(isOpen());
    ASSERT_EQ(m_Action, AlertsDialog::Action::Save);

    UserSettings settings = m_Stored;
    EXPECT_TRUE(AlertsDialog::apply(m_State, settings));
    EXPECT_TRUE(settings.alerts[AlertKind::ProcessCpu].enabled);
    EXPECT_FALSE(settings.alertNotifications);
    EXPECT_EQ(settings.refreshIntervalMs, 250);
    EXPECT_FALSE(AlertsDialog::apply(m_State, settings)) << "nothing more to change";
}

// #5170: Cancel, Escape and a close request close it without Save, and the next
// open starts from what is stored.
TEST_F(AlertsDialogRenderTest, CancelEscapeAndACloseRequestDropTheEdits)
{
    static_cast<void>(open());
    ASSERT_TRUE(isOpen());
    pressInBody("CPU", static_cast<int>(AlertKind::Cpu));
    EXPECT_TRUE(m_State.alerts[AlertKind::Cpu].enabled);
    pressCancel();
    EXPECT_FALSE(isOpen());
    EXPECT_FALSE(m_Action.has_value());

    static_cast<void>(open());
    ASSERT_TRUE(isOpen());
    EXPECT_FALSE(m_State.alerts[AlertKind::Cpu].enabled) << "reloaded from what is stored";
    m_State.alerts[AlertKind::Cpu].enabled = true;
    ImGui::GetIO().AddKeyEvent(ImGuiKey_Escape, true);
    static_cast<void>(settle());
    ImGui::GetIO().AddKeyEvent(ImGuiKey_Escape, false);
    static_cast<void>(settle());
    EXPECT_FALSE(isOpen());

    static_cast<void>(open());
    ASSERT_TRUE(isOpen());
    EXPECT_FALSE(m_State.alerts[AlertKind::Cpu].enabled);
    m_State.closeRequested = true;
    static_cast<void>(settle());
    EXPECT_FALSE(isOpen());
    EXPECT_FALSE(m_Action.has_value());

    m_State.closeRequested = true;
    static_cast<void>(settle());
    static_cast<void>(open());
    EXPECT_TRUE(isOpen()) << "a close request while closed is dropped, not kept for the next time";
}

// #3078, #5170: a number typed out of range is saved inside it.
TEST_F(AlertsDialogRenderTest, ANumberOutOfRangeIsBroughtInsideOnSave)
{
    static_cast<void>(open());
    ASSERT_TRUE(isOpen());
    m_State.alerts[AlertKind::CpuTemperature] = {.enabled = true, .threshold = 500, .holdSeconds = 0};
    pressSave();
    ASSERT_EQ(m_Action, AlertsDialog::Action::Save);
    UserSettings settings = m_Stored;
    ASSERT_TRUE(AlertsDialog::apply(m_State, settings));
    EXPECT_EQ(settings.alerts[AlertKind::CpuTemperature],
              (Domain::AlertSetting{.enabled = true, .threshold = 120, .holdSeconds = Domain::ALERT_HOLD_SECONDS_MIN}));
}

TEST_F(AlertsDialogRenderTest, ALongListStaysInsideASmallWindow)
{
    ImGui::GetIO().DisplaySize = ImVec2(480.0F, 320.0F);
    m_Alerts = publicationOf(std::vector<AlertRecord>(Domain::AlertMonitor::MAX_RECORDS, alertRecord(AlertKind::Memory, STARTED + 90)));
    static_cast<void>(open());
    ASSERT_TRUE(isOpen());
    EXPECT_GE(m_Pos.x, 0.0F);
    EXPECT_GE(m_Pos.y, 0.0F);
    EXPECT_LE(m_Pos.x + m_Size.x, 480.0F);
    EXPECT_LE(m_Pos.y + m_Size.y, 320.0F);
}

// Review of #5108, moved with the settings (#5170): with text doubled in a
// 480x320 window the whole rule doesn't fit on a line, and the body doesn't
// scroll sideways, so every field must still be inside it.
TEST_F(AlertsDialogRenderTest, EveryAlertFieldIsInsideASmallWindowWithLargeText)
{
    for (Domain::AlertSetting& alert : m_Stored.alerts.byKind)
    {
        alert.enabled = true;
    }
    for (const bool small : {false, true})
    {
        SCOPED_TRACE(small);
        if (small)
        {
            ImGui::GetIO().DisplaySize = ImVec2(480.0F, 320.0F);
            ImGui::GetStyle().FontScaleMain = 2.0F;
        }
        static_cast<void>(open());
        ASSERT_TRUE(isOpen());
        for (std::size_t index = 0; index < Domain::ALERT_KIND_COUNT; ++index)
        {
            const int kind = static_cast<int>(index);
            for (const char* field : {AlertsDialog::THRESHOLD_ID, AlertsDialog::SECONDS_ID})
            {
                const ImGuiWindow* window = body();
                ASSERT_NE(window, nullptr);
                const ImGuiID id = bodyItem(field, kind);
                ImGui::ActivateItemByID(id);
                static_cast<void>(frame());
                static_cast<void>(frame());
                ASSERT_EQ(GImGui->NavId, id) << field << " of kind " << kind << " wasn't drawn";
                ImGuiWindow* drawn = ImGui::FindWindowByID(window->ID);
                ASSERT_NE(drawn, nullptr);
                const ImRect bounds = ImGui::WindowRectRelToAbs(drawn, drawn->NavRectRel[ImGuiNavLayer_Main]);
                EXPECT_GE(bounds.Min.x, drawn->InnerRect.Min.x) << field << " of kind " << kind;
                EXPECT_LE(bounds.Max.x, drawn->InnerRect.Max.x) << field << " of kind " << kind;
            }
        }
        // The notification switch is in reach, and its label wraps rather than running past the body's edge (#5170):
        // nothing in the body reaches further right than its inside.
        const ImGuiWindow* window = body();
        ASSERT_NE(window, nullptr);
        const ImGuiID notify = bodyItem(AlertsDialog::NOTIFY_ID);
        ImGui::ActivateItemByID(notify);
        static_cast<void>(frame());
        static_cast<void>(frame());
        ASSERT_EQ(GImGui->NavId, notify) << "the notification switch wasn't drawn";
        const ImGuiWindow* drawn = ImGui::FindWindowByID(window->ID);
        ASSERT_NE(drawn, nullptr);
        EXPECT_LE(drawn->DC.CursorMaxPos.x, drawn->InnerRect.Max.x);
        EXPECT_TRUE(frame().contains("Show a desktop")) << "the label is drawn";
    }
}
} // namespace
} // namespace App
