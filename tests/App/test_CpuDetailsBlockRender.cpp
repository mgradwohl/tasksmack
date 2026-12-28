/// @file test_CpuDetailsBlockRender.cpp
/// @brief The Overview's CPU Details block rendered headless (#809): collapsed it is exactly one
/// text line, the old header's height; expanded it is taller; and the fill layout the Overview's
/// charts share their height through counts whichever height it actually took.

#include "App/Panels/CpuDetailsBlock.h"
#include "App/Panels/CpuDetailsText.h"
#include "App/Panels/SectionCopyButton.h"
#include "Domain/SystemSnapshot.h"
#include "Mocks/FakeClipboard.h"
#include "UI/Card.h"
#include "UI/FillPlotLayout.h"

#include <gtest/gtest.h>
#include <imgui.h>
#include <imgui_internal.h>

#include <cmath>
#include <cstddef>
#include <functional>
#include <string>
#include <vector>

namespace App
{
namespace
{

constexpr float CPU_BLOCK_WINDOW_WIDTH = 1900.0F;
constexpr float CPU_BLOCK_WINDOW_HEIGHT = 1000.0F;

/// What one frame of the card, in a scrolling tab body, came to.
struct CardFrame
{
    float contentBottom = 0.0F; ///< Lowest edge of anything drawn in the card
    float innerBottom = 0.0F;   ///< The card's bottom less its padding
    std::size_t pairs = 0;      ///< Column pairs the rows were laid out in
    std::size_t rowsPerPair = 0;
    bool bodyScrollbar = false; ///< Whether the tab body showed its vertical scrollbar
};

class CpuDetailsBlockRenderTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        m_Context = ImGui::CreateContext();
        m_Clipboard.install(); // not the shared system clipboard (#5380)
        ImGuiIO& io = ImGui::GetIO();
        io.IniFilename = nullptr;
        io.LogFilename = nullptr;
        io.DisplaySize = ImVec2(CPU_BLOCK_WINDOW_WIDTH, CPU_BLOCK_WINDOW_HEIGHT);
        io.DeltaTime = 1.0F / 60.0F;
        io.BackendFlags |= ImGuiBackendFlags_RendererHasTextures; // No renderer: ImGui owns the atlas
        io.Fonts->AddFontDefault();

        m_Snapshot.cpuModel = "Test CPU";
        m_Snapshot.coreCount = 16;
        m_Snapshot.cpuFreqMHz = 3710;
        m_Snapshot.uptimeSeconds = 3600;
        m_Snapshot.memoryTotalBytes = 32ULL * 1024 * 1024 * 1024;
        m_Snapshot.cpuDetails.sockets = 1;
        m_Snapshot.cpuDetails.physicalCores = 16;
        m_Snapshot.cpuDetails.performanceCores = 6;
        m_Snapshot.cpuDetails.efficiencyCores = 10;
        m_Snapshot.cpuDetails.logicalProcessors = 16;
        m_Snapshot.cpuDetails.baseSpeedMHz = 2000;
        CpuDetailsText::Inputs inputs;
        inputs.snapshot = &m_Snapshot;
        inputs.hasCpuFreq = true;
        inputs.hasUptime = true;
        m_Rows = CpuDetailsText::buildRows(inputs);
        m_Summary = CpuDetailsText::collapsedSummary(inputs);
    }

    void TearDown() override
    {
        ImGui::DestroyContext(m_Context);
    }

    /// One frame of a full-size window running @p body.
    static void runFrame(const std::function<void()>& body)
    {
        ImGui::NewFrame();
        ImGui::SetNextWindowPos(ImVec2(0.0F, 0.0F));
        ImGui::SetNextWindowSize(ImVec2(CPU_BLOCK_WINDOW_WIDTH, CPU_BLOCK_WINDOW_HEIGHT));
        ImGui::Begin("Overview", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoSavedSettings);
        body();
        ImGui::End();
        ImGui::Render();
    }

    /// The height the block took in a frame, rendered @p expanded.
    float blockHeight(bool expanded)
    {
        float height = 0.0F;
        runFrame(
            [&]
            {
                const float top = ImGui::GetCursorPosY();
                (void) CpuDetailsBlock::render(content(expanded), m_Measured);
                height = ImGui::GetCursorPosY() - top;
            });
        return height;
    }

    /// One frame of the CPU Details card at the top of a scrolling body @p bodyWidth wide, with
    /// @p belowHeight of content under it (enough to scroll, or not).
    CardFrame cardFrame(float bodyWidth, float belowHeight)
    {
        CardFrame result;
        runFrame(
            [&]
            {
                ImGui::BeginChild("##Body", ImVec2(bodyWidth, CPU_BLOCK_WINDOW_HEIGHT - 40.0F));
                result.bodyScrollbar = ImGui::GetCurrentWindow()->ScrollbarY;
                const CpuDetailsBlock::Content cardContent = content(true);
                if (CpuDetailsBlock::beginCard("##CpuDetailsCard", cardContent, m_Measured))
                {
                    (void) CpuDetailsBlock::render(cardContent, m_Measured);
                    const ImGuiWindow* card = ImGui::GetCurrentWindow();
                    result.contentBottom = card->DC.CursorMaxPos.y;
                    result.innerBottom = card->Pos.y + card->Size.y - card->WindowPadding.y;
                }
                UI::Widgets::endCard();
                result.pairs = m_Measured.layout.pairs;
                result.rowsPerPair = m_Measured.layout.rowsPerPair;
                if (belowHeight > 0.0F)
                {
                    ImGui::Dummy(ImVec2(1.0F, belowHeight));
                }
                ImGui::EndChild();
            });
        return result;
    }

    [[nodiscard]] CpuDetailsBlock::Content content(bool expanded) const
    {
        return {.cpuModel = m_Snapshot.cpuModel, .collapsedSummary = m_Summary, .rows = m_Rows, .rowsGeneration = 1, .expanded = expanded};
    }

    TestMocks::FakeClipboard m_Clipboard;
    ImGuiContext* m_Context = nullptr;
    Domain::SystemSnapshot m_Snapshot;
    std::vector<CpuDetailsText::Row> m_Rows;
    std::string m_Summary;
    CpuDetailsBlock::MeasuredRows m_Measured;
};

TEST_F(CpuDetailsBlockRenderTest, CollapsedIsOneTextLine)
{
    float lineHeight = 0.0F;
    runFrame([&] { lineHeight = ImGui::GetTextLineHeightWithSpacing(); });
    // As tall as the one-line header the block replaced: a line of text and the spacing after it
    EXPECT_FLOAT_EQ(blockHeight(false), lineHeight);
}

TEST_F(CpuDetailsBlockRenderTest, ExpandedShowsTheRowsBelowTheHeading)
{
    float lineHeight = 0.0F;
    runFrame([&] { lineHeight = ImGui::GetTextLineHeight(); });
    const float collapsed = blockHeight(false);
    const float expanded = blockHeight(true);
    EXPECT_GT(expanded, collapsed + lineHeight); // At least one row of facts
}

TEST_F(CpuDetailsBlockRenderTest, TheChartsHeightBudgetCountsTheBlocksActualHeight)
{
    // The Overview renders the block inside its FillPlotLayout scope; what the scope measures as
    // non-plot height is what the charts' shared height is reduced by
    const auto measuredNonPlot = [&](bool expanded)
    {
        UI::Widgets::PlotFillState state;
        float height = 0.0F;
        runFrame(
            [&]
            {
                const UI::Widgets::FillPlotLayout fill(state);
                const float top = ImGui::GetCursorPosY();
                (void) CpuDetailsBlock::render(content(expanded), m_Measured);
                height = ImGui::GetCursorPosY() - top;
            });
        EXPECT_FLOAT_EQ(state.nonPlotHeight, height);
        return state.nonPlotHeight;
    };
    const float collapsed = measuredNonPlot(false);
    const float expanded = measuredNonPlot(true);
    EXPECT_LT(collapsed, expanded); // Collapsing gives the charts the difference
}

TEST_F(CpuDetailsBlockRenderTest, TheCardIsAsTallAsItsRowsAtEveryWidth)
{
    // Every fact is drawn inside the card -- none clipped below it -- with no gap under the last row,
    // in the very frame the width changes: the card is sized from this frame's layout (#1919)
    for (int step = 0; 120 + (step * 37) <= static_cast<int>(CPU_BLOCK_WINDOW_WIDTH); ++step)
    {
        const auto width = static_cast<float>(120 + (step * 37));
        const CardFrame frame = cardFrame(width, 0.0F);
        ASSERT_GE(frame.pairs * frame.rowsPerPair, m_Rows.size()) << width;
        EXPECT_LE(frame.contentBottom, frame.innerBottom + 0.5F) << "rows clipped at " << width << " px";
        EXPECT_LT(frame.innerBottom - frame.contentBottom, 1.5F) << "a gap under the rows at " << width << " px";
    }
}

TEST_F(CpuDetailsBlockRenderTest, TheTabBodysScrollbarDoesNotChangeTheLayout)
{
    // The issue's loop: a taller layout showed the body's scrollbar, the narrower width took fewer
    // pairs, and so on. The pairs are now decided at the width with the scrollbar shown, either way.
    for (int step = 0; 200 + (step * 9) <= static_cast<int>(CPU_BLOCK_WINDOW_WIDTH); ++step)
    {
        const auto width = static_cast<float>(200 + (step * 9));
        // A frame for the body's scrollbar to follow its content, then one laid out afresh, with no
        // earlier layout to keep: the decision is the width's alone
        (void) cardFrame(width, 0.0F);
        m_Measured = {};
        const CardFrame without = cardFrame(width, 0.0F);
        (void) cardFrame(width, 2.0F * CPU_BLOCK_WINDOW_HEIGHT);
        m_Measured = {};
        const CardFrame with = cardFrame(width, 2.0F * CPU_BLOCK_WINDOW_HEIGHT);
        ASSERT_FALSE(without.bodyScrollbar);
        ASSERT_TRUE(with.bodyScrollbar);
        EXPECT_EQ(without.pairs, with.pairs) << width;
    }
}

// #4033: Copy sits on the heading's line, which is itself the collapse toggle: a click on it copies and doesn't
// collapse the block, while one on the rest of the heading still does. Real mouse clicks, since which of the two
// overlapping items takes one is what's tested.
TEST_F(CpuDetailsBlockRenderTest, ClickingCopyCopiesAndDoesNotToggleTheBlock)
{
    ImVec2 copyAt;
    ImVec2 headingAt;
    int toggles = 0;
    const auto frame = [&](bool expanded)
    {
        runFrame(
            [&]
            {
                const ImVec2 start = ImGui::GetCursorScreenPos();
                const float midLine = start.y + (ImGui::GetTextLineHeight() * 0.5F);
                headingAt = ImVec2(start.x + 10.0F, midLine);
                copyAt = ImVec2(start.x + ImGui::GetContentRegionAvail().x - 10.0F, midLine);
                toggles += CpuDetailsBlock::render(content(expanded), m_Measured) ? 1 : 0;
            });
    };
    const auto click = [&](const ImVec2& at, bool expanded)
    {
        ImGuiIO& io = ImGui::GetIO();
        io.AddMousePosEvent(at.x, at.y);
        frame(expanded);
        frame(expanded); // an overlapped item gives up its hover a frame later
        io.AddMouseButtonEvent(ImGuiMouseButton_Left, true);
        frame(expanded);
        io.AddMouseButtonEvent(ImGuiMouseButton_Left, false);
        frame(expanded);
        frame(expanded);
    };
    frame(true);
    ImGui::SetClipboardText("");
    click(copyAt, true);
    EXPECT_EQ(toggles, 0);
    const std::string copied = ImGui::GetClipboardText();
    EXPECT_EQ(copied, CpuDetailsBlock::copyText(content(true)));
    EXPECT_TRUE(copied.starts_with("CPU Details\nModel: Test CPU\n")) << copied;
    for (const CpuDetailsText::Row& row : m_Rows)
    {
        EXPECT_TRUE(copied.contains("\n" + std::string(row.label) + ": " + row.value + "\n")) << row.label;
    }

    click(headingAt, true);
    EXPECT_EQ(toggles, 1);

    // Collapsed, there is no button: the whole line toggles.
    ImGui::SetClipboardText("");
    click(copyAt, false);
    EXPECT_EQ(toggles, 2);
    EXPECT_STREQ(ImGui::GetClipboardText(), "");
}

// #4033: a long CPU model ends in an ellipsis before the Copy button, rather than running under it, and the heading's
// tooltip then has the whole of it.
TEST_F(CpuDetailsBlockRenderTest, ALongModelStopsShortOfTheCopyButton)
{
    m_Snapshot.cpuModel = "A CPU Model With A Long Name @ 3.70GHz";
    // Whether the block, @p width wide with the mouse on its heading, cut the model short: its tooltip names it then.
    const auto cutShort = [this](float width, bool withCopy)
    {
        std::string captured;
        const auto frame = [&]
        {
            runFrame(
                [&]
                {
                    ImGui::BeginChild("##Body", ImVec2(width, 400.0F));
                    const ImVec2 start = ImGui::GetCursorScreenPos();
                    ImGui::GetIO().AddMousePosEvent(start.x + 5.0F, start.y + (ImGui::GetTextLineHeight() * 0.5F));
                    CpuDetailsBlock::Content shown = content(true);
                    if (!withCopy)
                    {
                        shown.rows = {}; // nothing to copy, so no button
                    }
                    ImGui::LogToBuffer();
                    (void) CpuDetailsBlock::render(shown, m_Measured);
                    captured = GImGui->LogBuffer.c_str();
                    ImGui::LogFinish();
                    ImGui::EndChild();
                });
        };
        for (int i = 0; i < 60; ++i) // long enough for a tooltip's delay
        {
            frame();
        }
        EXPECT_TRUE(captured.contains("Collapse CPU Details")) << "the tooltip is up at " << width;
        const std::size_t first = captured.find(m_Snapshot.cpuModel);
        return first != std::string::npos && captured.find(m_Snapshot.cpuModel, first + 1) != std::string::npos;
    };
    const auto narrowestWhole = [&](bool withCopy)
    {
        float cut = 100.0F;
        float whole = 1000.0F;
        EXPECT_TRUE(cutShort(cut, withCopy));
        EXPECT_FALSE(cutShort(whole, withCopy));
        while (whole - cut > 1.0F)
        {
            const float middle = std::floor((cut + whole) * 0.5F);
            (cutShort(middle, withCopy) ? cut : whole) = middle;
        }
        return whole;
    };
    float button = 0.0F;
    runFrame([&] { button = SectionCopyButton::width() + ImGui::GetStyle().ItemSpacing.x; });
    EXPECT_NEAR(narrowestWhole(true) - narrowestWhole(false), button, 1.5F) << "the model gives up the button's room";
}

TEST_F(CpuDetailsBlockRenderTest, ClickingTheHeadingIsReportedOnlyOnClick)
{
    bool toggled = true;
    runFrame([&] { toggled = CpuDetailsBlock::render(content(true), m_Measured); });
    EXPECT_FALSE(toggled); // No input this frame
}

} // namespace
} // namespace App
