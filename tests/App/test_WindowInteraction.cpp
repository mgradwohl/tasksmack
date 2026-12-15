/// @file test_WindowInteraction.cpp
/// @brief The custom title bar's drag and resize sessions (#1547), without SDL: a drag follows the
/// pointer and moves only on a change; a maximized window is restored only past the drag threshold,
/// then rebased so the pointer keeps its place across it, and held there for a moment if a window
/// manager's late restore moves it away (#2761); a resize moves on every sample but commits
/// the size at most every SIZE_COMMIT_INTERVAL_SECONDS, holds the latest back and drops it when the
/// pointer returns, and raises a resize event only for a new pixel size, at most every
/// RESIZE_EVENT_INTERVAL_SECONDS.

#include "App/TitleBarGeometry.h"
#include "App/WindowInteraction.h"

#include <gtest/gtest.h>

#include <optional>
#include <utility>

namespace App
{
namespace
{

using DragKind = DragTracker::Step::Kind;

// ---- Drag -------------------------------------------------------------------------------------

TEST(DragTrackerTest, FollowsThePointerFromWhereTheWindowStarted)
{
    DragTracker drag;
    drag.begin(500, 20, 100, 50, false, 0);
    EXPECT_FALSE(drag.pendingRestore());

    const DragTracker::Step step = drag.step(530, 45);
    EXPECT_EQ(step.kind, DragKind::Move);
    EXPECT_EQ(step.x, 130);
    EXPECT_EQ(step.y, 75);
}

TEST(DragTrackerTest, MovesOnlyWhenThePositionChanges)
{
    DragTracker drag;
    drag.begin(500, 20, 100, 50, false, 0);
    EXPECT_EQ(drag.step(500, 20).kind, DragKind::None); // not moved from the press
    EXPECT_EQ(drag.step(510, 20).kind, DragKind::Move);
    EXPECT_EQ(drag.step(510, 20).kind, DragKind::None); // the same sample again
    // Back to the start is a move like any other: it is not where the window was last put.
    const DragTracker::Step back = drag.step(500, 20);
    EXPECT_EQ(back.kind, DragKind::Move);
    EXPECT_EQ(back.x, 100);
}

TEST(DragTrackerTest, AMaximizedWindowIsRestoredOnlyPastTheThreshold)
{
    constexpr int T = DragTracker::DRAG_THRESHOLD_PX;
    DragTracker drag;
    drag.begin(960, 10, 0, 0, true, 1920);
    EXPECT_TRUE(drag.pendingRestore());

    // Anywhere strictly inside the threshold square is still a click.
    EXPECT_EQ(drag.step(960 + T - 1, 10 - (T - 1)).kind, DragKind::None);
    EXPECT_EQ(drag.step(960 - (T - 1), 10 + T - 1).kind, DragKind::None);
    EXPECT_TRUE(drag.pendingRestore());

    // Reaching it on either axis restores.
    EXPECT_EQ(drag.step(960, 10 + T).kind, DragKind::Restore);
    EXPECT_TRUE(drag.pendingRestore()); // until the layer has rebased it
}

TEST(DragTrackerTest, TheRestoredWindowKeepsThePointerInProportionAndTheDragGoesOn)
{
    DragTracker drag;
    // Pressed three quarters of the way across a 1920-wide maximized window at x = 0.
    drag.begin(1440, 10, 0, 0, true, 1920);
    ASSERT_EQ(drag.step(1450, 10).kind, DragKind::Restore);

    // Restored to 800 wide: three quarters across is 600 px in, so for the press its left edge is at
    // 840, and with the pointer now 10 px right of the press, at 850. The press was 10 px down the
    // title bar, so the top is 10 px above the pointer, whatever the window's saved restore Y (#2715).
    const auto [x, y] = drag.rebaseAfterRestore(800, 1450, 10);
    EXPECT_EQ(x, computeRestoreFromMaximizedDragX(1440, 0, 1920, 800) + 10);
    EXPECT_EQ(x, 850);
    EXPECT_EQ(y, 0);
    EXPECT_FALSE(drag.pendingRestore());

    // The same pointer position again is not a move.
    EXPECT_EQ(drag.step(1450, 10).kind, DragKind::None);

    // From then on the window follows the pointer, still measured from the original press.
    const DragTracker::Step step = drag.step(1460, 30);
    EXPECT_EQ(step.kind, DragKind::Move);
    EXPECT_EQ(step.x, 860);
    EXPECT_EQ(step.y, 20);
}

TEST(DragTrackerTest, TheRestoredWindowKeepsThePointerAsFarDownTheTitleBarAsThePress)
{
    // A maximized window at (0, 40), say below a top taskbar, pressed 28 px down its title bar and
    // dragged 200 px straight down: the restored top is 28 px above the pointer.
    DragTracker drag;
    drag.begin(960, 68, 0, 40, true, 1920);
    ASSERT_EQ(drag.step(960, 268).kind, DragKind::Restore);
    const auto [x, y] = drag.rebaseAfterRestore(1000, 960, 268);
    EXPECT_EQ(x, 460);
    EXPECT_EQ(y, 240);

    // The drag goes on with the pointer at that spot.
    const DragTracker::Step step = drag.step(970, 300);
    EXPECT_EQ(step.kind, DragKind::Move);
    EXPECT_EQ(step.x, 470);
    EXPECT_EQ(step.y, 272);
}

TEST(DragTrackerTest, TheRestoredWindowsTopStaysInTheWorkArea)
{
    // Pressed 20 px down the title bar of a window maximized at y = 40, then moved up 10 px and
    // sideways past the threshold: the top would be at 30, above the work area, so it is held at 40.
    DragTracker drag;
    drag.begin(960, 60, 0, 40, true, 1920);
    ASSERT_EQ(drag.step(1000, 50).kind, DragKind::Restore);
    const auto [x, y] = drag.rebaseAfterRestore(1000, 1000, 50);
    EXPECT_EQ(x, 500);
    EXPECT_EQ(y, 40);

    // Moving down from there moves the window down with the pointer, at the clamped offset.
    const DragTracker::Step step = drag.step(1000, 70);
    EXPECT_EQ(step.kind, DragKind::Move);
    EXPECT_EQ(step.y, 60);
}

TEST(DragTrackerTest, BeginStartsAFreshDrag)
{
    DragTracker drag;
    drag.begin(960, 10, 0, 0, true, 1920);
    drag.begin(100, 10, 50, 50, false, 0);
    EXPECT_FALSE(drag.pendingRestore());
    EXPECT_EQ(drag.step(110, 10).kind, DragKind::Move);
}

// ---- Restore settle (#2761) -------------------------------------------------------------------

constexpr double RETRY = RestoreSettle::RETRY_SECONDS;

// The drag puts the restored window at (850, 0); it was to restore to (940, 730).
RestoreSettle settled()
{
    RestoreSettle settle;
    settle.start(850, 0, 940, 730, 0.0);
    return settle;
}

TEST(RestoreSettleTest, AWindowManagersLateRestoreIsMovedBackUnderThePointer)
{
    // The order seen on WSLg: the window still reads at the maximized origin, then the window manager's
    // own restore puts it at its old restore position.
    RestoreSettle settle = settled();
    EXPECT_FALSE(settle.check(0, 0, 0.05).has_value());
    EXPECT_EQ(settle.check(940, 730, 0.15), std::make_optional(std::pair{850, 0}));

    // Not asked again until RETRY_SECONDS later, while the window still reads there...
    EXPECT_FALSE(settle.check(940, 730, 0.15 + (RETRY / 2)).has_value());
    // ...then asked again if it hasn't moved (a window manager that dropped the request)...
    EXPECT_EQ(settle.check(940, 730, 0.15 + RETRY), std::make_optional(std::pair{850, 0}));
    // ...and left alone once it's there.
    EXPECT_FALSE(settle.check(850, 0, 0.5).has_value());
    EXPECT_TRUE(settle.active());
}

TEST(RestoreSettleTest, AWindowThatStaysWhereTheDragPutItIsLeftAlone)
{
    RestoreSettle settle = settled();
    constexpr int SAMPLES = 40; // every quarter retry interval through the settle time
    for (int i = 0; i < SAMPLES; ++i)
    {
        const double now = RestoreSettle::SETTLE_SECONDS * i / SAMPLES;
        EXPECT_FALSE(settle.check(850, 0, now).has_value()) << now;
    }
}

TEST(RestoreSettleTest, OnlyTheStaleRestorePositionIsUndone)
{
    // Anywhere else is the window manager's choice, kept: a clamp below a top panel, a snap, a move of
    // the drag's own still on its way.
    RestoreSettle settle = settled();
    EXPECT_FALSE(settle.check(850, 40, 0.2).has_value());
    EXPECT_FALSE(settle.check(0, 0, 0.3).has_value());
    EXPECT_FALSE(settle.check(939, 730, 0.4).has_value());
}

TEST(RestoreSettleTest, TheWindowIsMovedBackToWhereTheDragMovedItSince)
{
    RestoreSettle settle = settled();
    settle.retarget(860, 20);
    EXPECT_EQ(settle.check(940, 730, 0.2), std::make_optional(std::pair{860, 20}));
}

TEST(RestoreSettleTest, ADragBackToTheOldPositionIsLeftThere)
{
    RestoreSettle settle = settled();
    settle.retarget(940, 730);
    EXPECT_FALSE(settle.check(940, 730, 0.2).has_value());
}

TEST(RestoreSettleTest, AfterTheSettleTimeTheWindowIsLeftWhereItIs)
{
    RestoreSettle settle = settled();
    EXPECT_FALSE(settle.check(940, 730, RestoreSettle::SETTLE_SECONDS).has_value());
    EXPECT_FALSE(settle.active());
    EXPECT_FALSE(settle.check(940, 730, 0.2).has_value()); // over for good, not just for that sample
}

TEST(RestoreSettleTest, StopEndsItAndNothingHappensBeforeAStart)
{
    RestoreSettle settle;
    EXPECT_FALSE(settle.active());
    EXPECT_FALSE(settle.check(0, 0, 0.2).has_value());

    settle = settled();
    settle.stop();
    EXPECT_FALSE(settle.active());
    EXPECT_FALSE(settle.check(940, 730, 0.2).has_value());
}

TEST(DragTrackerTest, ADragOffAMaximizeThenAMoveAndAReleaseWithinAHeldFrameEndsUnderThePointer)
{
    // #882 review: the restore changes the size, so Core holds the frames that step the drag. The press
    // and restore come first; then the pointer moves on and is released within one hold, so no step()
    // sees that move and the release is the last word.
    DragTracker drag;
    drag.begin(1440, 10, 0, 0, true, 1920);
    ASSERT_EQ(drag.step(1450, 10).kind, DragKind::Restore);
    ASSERT_EQ(drag.rebaseAfterRestore(800, 1450, 10), std::pair(850, 0));

    // The hold: the pointer goes to (1530, 90) and is released there.
    const DragTracker::Step released = drag.finish(1530, 90);
    EXPECT_EQ(released.kind, DragKind::Move);
    EXPECT_EQ(released.x, 930) << "the restored window follows the pointer to the release";
    EXPECT_EQ(released.y, 80);
    EXPECT_EQ(drag.finish(1530, 90).kind, DragKind::None) << "already there";
}

TEST(DragTrackerTest, AReleasePastTheThresholdBeforeAnyStepRestoresTheMaximizedWindow)
{
    // The whole drag off the maximize inside one hold: press, move past the threshold, release. The
    // release restores the window (then rebaseAfterRestore() places it under the pointer).
    DragTracker drag;
    drag.begin(1440, 10, 0, 0, true, 1920);
    EXPECT_EQ(drag.finish(1500, 120).kind, DragKind::Restore);
    EXPECT_EQ(drag.rebaseAfterRestore(800, 1500, 120), std::pair(900, 110));
}

TEST(DragTrackerTest, AReleaseWithinTheThresholdLeavesTheWindowMaximized)
{
    // A bare click on a maximized title bar: no restore at the release either.
    DragTracker drag;
    drag.begin(960, 10, 0, 0, true, 1920);
    EXPECT_EQ(drag.finish(962, 11).kind, DragKind::None);
    EXPECT_TRUE(drag.pendingRestore());
}

TEST(DragTrackerTest, AReleaseOfANormalWindowDragMovesItToTheReleasePointer)
{
    DragTracker drag;
    drag.begin(500, 20, 100, 50, false, 0);
    ASSERT_EQ(drag.step(510, 20).kind, DragKind::Move);
    const DragTracker::Step released = drag.finish(560, 70);
    EXPECT_EQ(released.kind, DragKind::Move);
    EXPECT_EQ(released.x, 160);
    EXPECT_EQ(released.y, 100);
}

// ---- Resize -----------------------------------------------------------------------------------

constexpr WindowRect START{.x = 100, .y = 100, .width = 800, .height = 600};
constexpr int MIN_W = 400;
constexpr int MIN_H = 300;
constexpr double LATER = ResizeTracker::SIZE_COMMIT_INTERVAL_SECONDS;

TEST(ResizeTrackerTest, TheRightEdgeCommitsTheNewWidthOnceTheIntervalHasPassed)
{
    ResizeTracker resize;
    resize.begin(ResizeEdge::Right, 900, 400, START, 10.0);
    EXPECT_EQ(resize.edge(), ResizeEdge::Right);

    const ResizeTracker::Step step = resize.step(950, 400, MIN_W, MIN_H, 10.0 + LATER);
    EXPECT_FALSE(step.moveTo.has_value()); // the right edge leaves the origin where it is
    EXPECT_EQ(step.size, std::optional(std::pair(850, 600)));
    EXPECT_FALSE(resize.pendingSize().has_value());
}

TEST(ResizeTrackerTest, TheLeftEdgeMovesEverySampleButHoldsTheSizeBackWithinTheInterval)
{
    ResizeTracker resize;
    resize.begin(ResizeEdge::Left, 100, 400, START, 10.0);

    // Too soon after the press for a size commit: the origin moves now, the size waits.
    const ResizeTracker::Step first = resize.step(80, 400, MIN_W, MIN_H, 10.01);
    EXPECT_EQ(first.moveTo, std::optional(std::pair(80, 100)));
    EXPECT_FALSE(first.size.has_value());
    ASSERT_TRUE(resize.pendingSize().has_value());
    EXPECT_EQ(resize.pendingSize(), std::optional(std::pair(820, 600)));

    // The latest size replaces the held one.
    const ResizeTracker::Step second = resize.step(70, 400, MIN_W, MIN_H, 10.02);
    EXPECT_TRUE(second.moveTo.has_value());
    EXPECT_FALSE(second.size.has_value());
    EXPECT_EQ(resize.pendingSize(), std::optional(std::pair(830, 600)));

    // Once the interval has passed it is committed, and nothing is held any more.
    const ResizeTracker::Step third = resize.step(70, 400, MIN_W, MIN_H, 10.0 + LATER);
    EXPECT_FALSE(third.moveTo.has_value()); // same origin as the last sample
    EXPECT_EQ(third.size, std::optional(std::pair(830, 600)));
    EXPECT_FALSE(resize.pendingSize().has_value());

    // And the next commit waits a whole interval from that one.
    EXPECT_FALSE(resize.step(60, 400, MIN_W, MIN_H, 10.0 + LATER + 0.01).size.has_value());
    EXPECT_TRUE(resize.step(60, 400, MIN_W, MIN_H, 10.0 + (2.5 * LATER)).size.has_value());
}

// #5151: on Linux, a move that shrinks the window waits for its size, so a window manager that keeps
// windows on the display never sees the old size at the new place and pulls the window back.
TEST(ResizeTrackerTest, WithMoveWithShrinkALeftEdgeThatShrinksMovesOnlyWithTheSize)
{
    ResizeTracker resize;
    resize.begin(ResizeEdge::Left, 100, 400, START, 10.0, true);

    // Inside the interval: neither the move nor the size yet; both are held.
    const ResizeTracker::Step held = resize.step(130, 400, MIN_W, MIN_H, 10.01);
    EXPECT_FALSE(held.moveTo.has_value());
    EXPECT_FALSE(held.size.has_value());
    EXPECT_EQ(resize.pendingMove(), std::optional(std::pair(130, 100)));
    EXPECT_EQ(resize.pendingSize(), std::optional(std::pair(770, 600)));
    EXPECT_EQ(resize.pendingSizeFirst(), std::optional(std::pair(770, 600))); // for a release now

    // The commit carries both, the latest of each.
    const ResizeTracker::Step committed = resize.step(140, 400, MIN_W, MIN_H, 10.0 + LATER);
    EXPECT_EQ(committed.moveTo, std::optional(std::pair(140, 100)));
    EXPECT_EQ(committed.size, std::optional(std::pair(760, 600)));
    EXPECT_EQ(committed.sizeFirst, std::optional(std::pair(760, 600))); // shrunk, then moved
    EXPECT_FALSE(resize.pendingMove().has_value());
    EXPECT_FALSE(resize.pendingSize().has_value());
}

TEST(ResizeTrackerTest, WithMoveWithShrinkALeftEdgeThatGrowsStillMovesEverySample)
{
    ResizeTracker resize;
    resize.begin(ResizeEdge::Left, 100, 400, START, 10.0, true);

    // Growing: moved first, the window covers no more than its new rectangle on the way.
    const ResizeTracker::Step first = resize.step(80, 400, MIN_W, MIN_H, 10.01);
    EXPECT_EQ(first.moveTo, std::optional(std::pair(80, 100)));
    EXPECT_FALSE(first.size.has_value());
    EXPECT_FALSE(resize.pendingMove().has_value());
}

TEST(ResizeTrackerTest, WithMoveWithShrinkAShrinkTurnedIntoAGrowMovesAtOnce)
{
    ResizeTracker resize;
    resize.begin(ResizeEdge::Left, 100, 400, START, 10.0, true);

    static_cast<void>(resize.step(130, 400, MIN_W, MIN_H, 10.01)); // held
    const ResizeTracker::Step back = resize.step(90, 400, MIN_W, MIN_H, 10.02);
    EXPECT_EQ(back.moveTo, std::optional(std::pair(90, 100)));
    EXPECT_FALSE(back.size.has_value());
    EXPECT_FALSE(resize.pendingMove().has_value());
    EXPECT_EQ(resize.pendingSize(), std::optional(std::pair(810, 600)));
}

TEST(ResizeTrackerTest, WithMoveWithShrinkTheTopEdgeHoldsItsMoveToo)
{
    ResizeTracker resize;
    resize.begin(ResizeEdge::Top, 400, 100, START, 10.0, true);

    const ResizeTracker::Step held = resize.step(400, 150, MIN_W, MIN_H, 10.01);
    EXPECT_FALSE(held.moveTo.has_value());
    EXPECT_EQ(resize.pendingMove(), std::optional(std::pair(100, 150)));

    // A release ends the drag where the pointer is, and nothing stays held.
    const std::optional<WindowRect> end = resize.finish(400, 160, MIN_W, MIN_H);
    ASSERT_TRUE(end.has_value());
    EXPECT_EQ(end->y, 160);
    EXPECT_EQ(end->height, 540);
    EXPECT_FALSE(resize.pendingMove().has_value());
    EXPECT_FALSE(resize.pendingSize().has_value());
}

// #5151 review: the size before the move comes from the last commit, not the window's reported size, and
// never without a held move, so Windows (no moveWithShrink) keeps moving and sizing as it did.
TEST(ResizeTrackerTest, WithoutMoveWithShrinkACommitNeverShrinksFirst)
{
    ResizeTracker resize;
    resize.begin(ResizeEdge::Left, 100, 400, START, 10.0);

    const ResizeTracker::Step committed = resize.step(140, 400, MIN_W, MIN_H, 10.0 + LATER);
    EXPECT_EQ(committed.moveTo, std::optional(std::pair(140, 100)));
    EXPECT_EQ(committed.size, std::optional(std::pair(760, 600)));
    EXPECT_FALSE(committed.sizeFirst.has_value());
    EXPECT_FALSE(resize.pendingSizeFirst().has_value());
}

TEST(ResizeTrackerTest, WithMoveWithShrinkTheSizeFirstComesFromTheLastCommit)
{
    ResizeTracker resize;
    resize.begin(ResizeEdge::BottomLeft, 100, 700, START, 10.0, true);

    // Grown first: committed 840 x 640 and moved at once.
    const ResizeTracker::Step grown = resize.step(60, 740, MIN_W, MIN_H, 10.0 + LATER);
    EXPECT_EQ(grown.moveTo, std::optional(std::pair(60, 100)));
    EXPECT_EQ(grown.size, std::optional(std::pair(840, 640)));
    EXPECT_FALSE(grown.sizeFirst.has_value());

    // Then narrower but taller: the width is taken in from the committed 840 before the move, the
    // height only after it.
    static_cast<void>(resize.step(80, 760, MIN_W, MIN_H, 10.0 + (1.2 * LATER))); // held
    const ResizeTracker::Step next = resize.step(80, 760, MIN_W, MIN_H, 10.0 + (2.5 * LATER));
    EXPECT_EQ(next.moveTo, std::optional(std::pair(80, 100)));
    EXPECT_EQ(next.size, std::optional(std::pair(820, 660)));
    EXPECT_EQ(next.sizeFirst, std::optional(std::pair(820, 640)));
}

TEST(ResizeTrackerTest, AHeldSizeIsDroppedWhenThePointerReturnsToTheCommittedSize)
{
    ResizeTracker resize;
    resize.begin(ResizeEdge::Bottom, 400, 700, START, 10.0);
    EXPECT_FALSE(resize.step(400, 750, MIN_W, MIN_H, 10.01).size.has_value());
    ASSERT_TRUE(resize.pendingSize().has_value());

    // Dragged back to where it started: committing the held size would jump the window to a size the
    // pointer has left.
    const ResizeTracker::Step back = resize.step(400, 700, MIN_W, MIN_H, 10.02);
    EXPECT_FALSE(back.moveTo.has_value());
    EXPECT_FALSE(back.size.has_value());
    EXPECT_FALSE(resize.pendingSize().has_value());
}

TEST(ResizeTrackerTest, TheSizeStopsAtTheMinimum)
{
    ResizeTracker resize;
    resize.begin(ResizeEdge::TopLeft, 100, 100, START, 10.0);
    // Far past the opposite corner: the window stops at its minimum, its far corner fixed.
    const ResizeTracker::Step step = resize.step(2000, 2000, MIN_W, MIN_H, 10.0 + LATER);
    EXPECT_EQ(step.size, std::optional(std::pair(MIN_W, MIN_H)));
    EXPECT_EQ(step.moveTo, std::optional(std::pair(START.x + START.width - MIN_W, START.y + START.height - MIN_H)));
}

TEST(ResizeTrackerTest, AResizeEventOnlyForANewPixelSizeAndNotTooOften)
{
    constexpr double EVENT = ResizeTracker::RESIZE_EVENT_INTERVAL_SECONDS;
    ResizeTracker resize;
    resize.begin(ResizeEdge::Right, 900, 400, START, 10.0);

    EXPECT_TRUE(resize.takeResizeEvent(1700, 1200, 10.0 + EVENT));
    // The same pixel size again: nothing new to tell.
    EXPECT_FALSE(resize.takeResizeEvent(1700, 1200, 10.0 + (3.0 * EVENT)));
    // A new size, but too soon after the last event.
    EXPECT_FALSE(resize.takeResizeEvent(1720, 1200, 10.0 + (1.5 * EVENT)));
    EXPECT_TRUE(resize.takeResizeEvent(1720, 1200, 10.0 + (2.0 * EVENT)));
}

TEST(ResizeTrackerTest, BeginStartsAFreshResize)
{
    ResizeTracker resize;
    resize.begin(ResizeEdge::Left, 100, 400, START, 10.0);
    static_cast<void>(resize.step(80, 400, MIN_W, MIN_H, 10.01));
    ASSERT_TRUE(resize.pendingSize().has_value());
    ASSERT_TRUE(resize.takeResizeEvent(1600, 1200, 11.0));

    resize.begin(ResizeEdge::Bottom, 400, 700, START, 20.0);
    EXPECT_EQ(resize.edge(), ResizeEdge::Bottom);
    EXPECT_FALSE(resize.pendingSize().has_value());
    EXPECT_TRUE(resize.takeResizeEvent(1600, 1200, 21.0)); // the last session's size is forgotten

    // A reset tracker (as after the drag ends) has no edge.
    resize = {};
    EXPECT_EQ(resize.edge(), ResizeEdge::None);
}

TEST(ResizeTrackerTest, AMoveThenAReleaseWithinAHeldFrameEndsAtTheReleasePointer)
{
    // #882 review: while Core holds frames during a resize, no onUpdate() steps the tracker, so a move
    // and the release can both come in one hold. The release's pointer is the last target, and the
    // window ends at it, not at the size committed before the hold.
    ResizeTracker resize;
    resize.begin(ResizeEdge::Right, 900, 400, START, 10.0);
    const ResizeTracker::Step committed = resize.step(950, 400, MIN_W, MIN_H, 10.0 + LATER);
    ASSERT_EQ(committed.size, std::optional(std::pair(850, 600)));
    // The hold: the pointer moves on to x = 1010 and is released there; no step() sees it.
    const std::optional<WindowRect> released = resize.finish(1010, 400, MIN_W, MIN_H);
    ASSERT_TRUE(released.has_value());
    const WindowRect rect = released.value_or(WindowRect{});
    EXPECT_EQ(rect.width, 910) << "the last pointer target";
    EXPECT_EQ(rect.height, 600);
    EXPECT_EQ(rect.x, START.x);
    EXPECT_EQ(rect.y, START.y);
    EXPECT_FALSE(resize.pendingSize().has_value());
}

TEST(ResizeTrackerTest, AReleaseInsideTheCommitIntervalStillEndsAtThePointer)
{
    // A held-back size (within the commit interval) and further unseen motion: the release wins, with
    // the left edge's origin moved to match.
    ResizeTracker resize;
    resize.begin(ResizeEdge::Left, 100, 400, START, 10.0);
    static_cast<void>(resize.step(80, 400, MIN_W, MIN_H, 10.01));
    ASSERT_EQ(resize.pendingSize(), std::optional(std::pair(820, 600)));
    const std::optional<WindowRect> released = resize.finish(60, 400, MIN_W, MIN_H);
    ASSERT_TRUE(released.has_value());
    const WindowRect rect = released.value_or(WindowRect{});
    EXPECT_EQ(rect.x, 60);
    EXPECT_EQ(rect.width, 840);
    EXPECT_FALSE(resize.pendingSize().has_value()) << "nothing left for endWindowInteraction() to commit";
}

TEST(ResizeTrackerTest, AReleaseWhereTheLastStepLeftTheWindowChangesNothing)
{
    ResizeTracker resize;
    resize.begin(ResizeEdge::Bottom, 400, 700, START, 10.0);
    ASSERT_TRUE(resize.step(400, 760, MIN_W, MIN_H, 10.0 + LATER).size.has_value());
    EXPECT_FALSE(resize.finish(400, 760, MIN_W, MIN_H).has_value());
    // The minimum still holds at the release.
    const std::optional<WindowRect> released = resize.finish(400, 100, MIN_W, MIN_H);
    ASSERT_TRUE(released.has_value());
    const WindowRect rect = released.value_or(WindowRect{});
    EXPECT_EQ(rect.height, MIN_H);
}

} // namespace
} // namespace App
