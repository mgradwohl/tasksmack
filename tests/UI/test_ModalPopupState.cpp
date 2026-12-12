#include "UI/ModalPopupState.h"

#include <gtest/gtest.h>

namespace UI::Widgets
{
namespace
{

/// beginFrame() without ImGui: takes the request and, as ImGui would, reports the popup open once it was opened.
void frame(ModalPopupState& state, bool& imguiOpen)
{
    if (state.takeOpenRequest())
    {
        imguiOpen = true;
    }
    state.markOpen(imguiOpen);
}

// #4384: requested, open, dismissed, closed: the transitions the dialogs share.
TEST(ModalPopupStateTest, ARequestOpensAndADismissClosesUnapplied)
{
    ModalPopupState state;
    bool imguiOpen = false;
    EXPECT_FALSE(state.pending());

    state.request();
    EXPECT_TRUE(state.pending()) << "asked for";
    EXPECT_TRUE(state.openRequested());
    EXPECT_FALSE(state.isOpen());
    frame(state, imguiOpen);
    EXPECT_FALSE(state.openRequested()) << "taken by the frame";
    EXPECT_TRUE(state.isOpen());
    EXPECT_FALSE(state.takeDismiss()) << "nothing to dismiss yet";

    state.dismiss();
    EXPECT_TRUE(state.takeDismiss());
    EXPECT_FALSE(state.isOpen());
    EXPECT_FALSE(state.pending());
    EXPECT_FALSE(state.takeDismiss()) << "taken once";
}

TEST(ModalPopupStateTest, ADismissBeforeTheRequestOpenedDropsIt)
{
    ModalPopupState state;
    bool imguiOpen = false;
    state.request();
    state.dismiss();
    EXPECT_FALSE(state.pending());
    frame(state, imguiOpen);
    EXPECT_FALSE(imguiOpen) << "never opened";
    EXPECT_FALSE(state.takeDismiss()) << "nothing open to close";
}

// The drift #4384 found: a dismiss() the last popup never consumed must not close the next one.
TEST(ModalPopupStateTest, ARequestAfterAnUnconsumedDismissStaysOpen)
{
    ModalPopupState state;
    bool imguiOpen = false;
    state.request();
    frame(state, imguiOpen);
    state.dismiss(); // the selection moved on, and no frame consumed it
    state.request(); // another process's row asks again
    frame(state, imguiOpen);
    EXPECT_FALSE(state.takeDismiss());
    EXPECT_TRUE(state.isOpen());
    EXPECT_TRUE(state.pending());
}

TEST(ModalPopupStateTest, ARequestWhileOpenKeepsItOpenAndALaterDismissStillCloses)
{
    ModalPopupState state;
    bool imguiOpen = false;
    state.request();
    frame(state, imguiOpen);
    state.request();
    frame(state, imguiOpen);
    EXPECT_TRUE(state.isOpen());
    state.dismiss();
    EXPECT_TRUE(state.takeDismiss());
    EXPECT_FALSE(state.pending());
}

} // namespace
} // namespace UI::Widgets
