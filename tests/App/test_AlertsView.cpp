/// @file test_AlertsView.cpp
/// @brief The alerts in the app (#3078): the words for each, the status bar button's label, and the list's dialog,
/// headless -- opened on request, kept up to date, inside a small window, closed by Close, Escape or a close request.

#include "App/AlertText.h"
#include "App/AlertsDialog.h"
#include "Domain/AlertMonitor.h"
#include "UI/Format.h"

#include <gtest/gtest.h>
#include <imgui.h>
#include <imgui_internal.h> // GetTopMostPopupModal(), ImHashStr(), ActivateItemByID(), the log buffer

#include <cstdint>
#include <optional>
#include <string>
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
    EXPECT_EQ(rows[1].what, "make (4242): CPU at or over 90% for 1m");
    EXPECT_EQ(rows[1].ended, UI::Format::formatEpochDateTime(STARTED + 30) + " (process exited)");
    EXPECT_FALSE(rows[1].active);
    EXPECT_EQ(rows[2].what, "Memory at or over 90% for 1m");
    EXPECT_EQ(rows[2].highest, UI::Format::formatPercent(97.25));
    EXPECT_EQ(rows[2].started, UI::Format::formatEpochDateTime(STARTED));
    EXPECT_EQ(rows[2].ended, UI::Format::formatEpochDateTime(STARTED + 90));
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
        AlertsDialog::render(m_State, m_Alerts);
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

    std::string open()
    {
        m_State.openRequested = true;
        return settle();
    }

    [[nodiscard]] static bool isOpen()
    {
        return !GImGui->OpenPopupStack.empty();
    }

    AlertsDialog::State m_State;
    AlertPublication m_Alerts;
    ImVec2 m_Pos;
    ImVec2 m_Size;

  private:
    ImGuiContext* m_Context = nullptr;
};

TEST_F(AlertsDialogRenderTest, OpensOnRequestAndFollowsTheList)
{
    EXPECT_TRUE(settle().empty());
    EXPECT_FALSE(isOpen());

    EXPECT_TRUE(open().contains("No alerts this session"));
    m_Alerts = publicationOf({alertRecord(AlertKind::Cpu, std::nullopt)});
    const std::string active = settle();
    EXPECT_TRUE(active.contains("CPU at or over 90% for 1m")) << active;
    EXPECT_TRUE(active.contains("Now")) << active;
    m_Alerts = publicationOf({alertRecord(AlertKind::Cpu, STARTED + 90)});
    m_Alerts.version = 2;
    EXPECT_FALSE(settle().contains("Now")) << "it ended while the list was open";
}

TEST_F(AlertsDialogRenderTest, CloseEscapeAndACloseRequestCloseIt)
{
    static_cast<void>(open());
    ASSERT_TRUE(isOpen());
    const ImGuiWindow* modal = ImGui::GetTopMostPopupModal();
    ASSERT_NE(modal, nullptr);
    const ImGuiID label = ImHashStr(AlertsDialog::CLOSE_LABEL, 0, modal->ID);
    ImGui::ActivateItemByID(label);
    static_cast<void>(settle());
    if (isOpen()) // drawn as a filled button, whose item is under the label's ID
    {
        ImGui::ActivateItemByID(ImHashStr("##filled", 0, label));
        static_cast<void>(settle());
    }
    EXPECT_FALSE(isOpen());

    static_cast<void>(open());
    ASSERT_TRUE(isOpen());
    ImGui::GetIO().AddKeyEvent(ImGuiKey_Escape, true);
    static_cast<void>(settle());
    ImGui::GetIO().AddKeyEvent(ImGuiKey_Escape, false);
    static_cast<void>(settle());
    EXPECT_FALSE(isOpen());

    static_cast<void>(open());
    ASSERT_TRUE(isOpen());
    m_State.closeRequested = true;
    static_cast<void>(settle());
    EXPECT_FALSE(isOpen());

    m_State.closeRequested = true;
    static_cast<void>(settle());
    static_cast<void>(open());
    EXPECT_TRUE(isOpen()) << "a close request while closed is dropped, not kept for the next time";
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

} // namespace
} // namespace App
