/// @file test_WindowGeometry.cpp
/// @brief Tests for the pure window-geometry decisions in Core/WindowGeometry.h: which rectangle is
/// persisted as the window's normal geometry (#1121), and how a restored rectangle is fitted to the
/// connected displays (#1128), when an OS maximize is replaced by the client-side one (#1208), and how
/// the normal rectangle is tracked through maximizes and restores from any source (#1250); when a
/// shell minimize of a client-side maximized window restores it instead (#1279); and which shell
/// window commands the client-side maximized window carries out itself (#3161).

#include "Core/WindowConstants.h"
#include "Core/WindowGeometry.h"
#include "Core/X11WindowManager.h"

#include <gtest/gtest.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace Core::WindowGeometry
{
namespace
{

constexpr int MIN_VISIBLE = MIN_VISIBLE_EXTENT;

// ---- selectNormalGeometry (#1121) ----

TEST(WindowGeometryTest, NotMaximizedPersistsTheLiveGeometry)
{
    const Rect current{.x = 100, .y = 50, .width = 1024, .height = 768};
    const Rect staleRestore{.x = 1, .y = 2, .width = 300, .height = 200};
    EXPECT_EQ(selectNormalGeometry(false, current, std::nullopt), current);
    EXPECT_EQ(selectNormalGeometry(false, current, staleRestore), current);
}

TEST(WindowGeometryTest, MaximizedPersistsTheRestoreRectangleNotTheMaximizedOne)
{
    // The regression: the maximized (screen-sized) rectangle was saved, became the restore target on
    // the next launch, and Restore then did nothing.
    const Rect maximized{.x = 0, .y = 0, .width = 1920, .height = 1040};
    const Rect normal{.x = 200, .y = 120, .width = 1280, .height = 720};
    EXPECT_EQ(selectNormalGeometry(true, maximized, normal), normal);
}

TEST(WindowGeometryTest, MaximizedWithNoKnownRestoreRectangleKeepsTheSavedGeometry)
{
    // Maximized by the OS or compositor rather than by Window::maximize(): the normal rectangle is
    // unknown, so nothing is returned and the caller keeps what it saved last time.
    const Rect maximized{.x = 0, .y = 0, .width = 1920, .height = 1040};
    EXPECT_EQ(selectNormalGeometry(true, maximized, std::nullopt), std::nullopt);
    EXPECT_EQ(selectNormalGeometry(true, maximized, Rect{.x = 5, .y = 5, .width = 0, .height = 600}), std::nullopt);
    EXPECT_EQ(selectNormalGeometry(true, maximized, Rect{.x = 5, .y = 5, .width = 800, .height = -1}), std::nullopt);
}

// ---- shellMinimizeRestores (#1279) ----

TEST(WindowGeometryTest, WinDownOnAClientSideMaximizedWindowRestoresIt)
{
    // Windows sees a normal window filling the work area, so Win+Down asks it to minimize; a native
    // maximized window is restored by the first Win+Down.
    EXPECT_TRUE(shellMinimizeRestores(MaximizeState::ClientSide, true, true));
}

TEST(WindowGeometryTest, OtherMinimizesOfAClientSideMaximizedWindowGoThrough)
{
    EXPECT_FALSE(shellMinimizeRestores(MaximizeState::ClientSide, false, false)); // taskbar or title-bar button
    EXPECT_FALSE(shellMinimizeRestores(MaximizeState::ClientSide, true, false));  // Win+M, Win+Home
    EXPECT_FALSE(shellMinimizeRestores(MaximizeState::ClientSide, false, true));  // Down alone is no shell gesture
}

TEST(WindowGeometryTest, WinDownMinimizesAWindowThatIsNotMaximizedClientSide)
{
    // A normal window -- including one Win+Down has just restored -- minimizes, and an OS maximize is
    // the OS's to restore.
    EXPECT_FALSE(shellMinimizeRestores(MaximizeState::Normal, true, true));
    EXPECT_FALSE(shellMinimizeRestores(MaximizeState::System, true, true));
}

// ---- windowLongPtrSetFailed (#1279) ----

TEST(WindowGeometryTest, SetWindowLongPtrFailsOnlyWithZeroAndALastError)
{
    constexpr std::uint32_t INVALID_WINDOW_HANDLE_ERROR = 1400;
    constexpr std::uint32_t ACCESS_DENIED_ERROR = 5;
    EXPECT_TRUE(windowLongPtrSetFailed(0, INVALID_WINDOW_HANDLE_ERROR));
    EXPECT_TRUE(windowLongPtrSetFailed(0, ACCESS_DENIED_ERROR));
}

TEST(WindowGeometryTest, SetWindowLongPtrReturningZeroWithoutAnErrorSucceeded)
{
    // The previous value was 0: the documented reason to clear the last error before the call.
    EXPECT_FALSE(windowLongPtrSetFailed(0, 0));
    // A previous value is success, whatever a stale last error says.
    constexpr std::intptr_t PREVIOUS_PROC = 0x1234'5670;
    EXPECT_FALSE(windowLongPtrSetFailed(PREVIOUS_PROC, 0));
    EXPECT_FALSE(windowLongPtrSetFailed(PREVIOUS_PROC, 1400));
}

// ---- decodeSystemCommand (#3161) ----

TEST(WindowGeometryTest, SystemCommandsDecodeFromTheirWin32Values)
{
    EXPECT_EQ(decodeSystemCommand(0xF120U), SystemCommand::Restore);  // SC_RESTORE
    EXPECT_EQ(decodeSystemCommand(0xF010U), SystemCommand::Move);     // SC_MOVE
    EXPECT_EQ(decodeSystemCommand(0xF000U), SystemCommand::Size);     // SC_SIZE
    EXPECT_EQ(decodeSystemCommand(0xF020U), SystemCommand::Minimize); // SC_MINIMIZE
    EXPECT_EQ(decodeSystemCommand(0xF030U), SystemCommand::Maximize); // SC_MAXIMIZE
    EXPECT_EQ(decodeSystemCommand(0xF060U), SystemCommand::Close);    // SC_CLOSE
}

TEST(WindowGeometryTest, SystemCommandsIgnoreTheLowFourBitsWindowsUses)
{
    // A move from the title bar arrives as SC_MOVE | HTCAPTION (0xF012), a maximize from a caption
    // double-click as SC_MAXIMIZE | HTCAPTION.
    EXPECT_EQ(decodeSystemCommand(0xF012U), SystemCommand::Move);
    EXPECT_EQ(decodeSystemCommand(0xF032U), SystemCommand::Maximize);
    EXPECT_EQ(decodeSystemCommand(0xF12FU), SystemCommand::Restore);
}

TEST(WindowGeometryTest, OtherSystemCommandsAreOther)
{
    EXPECT_EQ(decodeSystemCommand(0xF100U), SystemCommand::Other); // SC_KEYMENU
    EXPECT_EQ(decodeSystemCommand(0xF140U), SystemCommand::Other); // SC_SCREENSAVE
    EXPECT_EQ(decodeSystemCommand(0U), SystemCommand::Other);
}

// ---- shellCommandCarriedOutClientSide (#3161) ----

TEST(WindowGeometryTest, RestoreOfAClientSideMaximizedWindowIsCarriedOutClientSide)
{
    // The OS sees a normal window and ignores its Restore, so the window restores itself.
    EXPECT_TRUE(shellCommandCarriedOutClientSide(SystemCommand::Restore, MaximizeState::ClientSide, false));
}

TEST(WindowGeometryTest, RestoreIsTheOssWhenTheWindowIsNotMaximizedClientSide)
{
    EXPECT_FALSE(shellCommandCarriedOutClientSide(SystemCommand::Restore, MaximizeState::Normal, false)); // nothing to restore
    EXPECT_FALSE(shellCommandCarriedOutClientSide(SystemCommand::Restore, MaximizeState::System, false)); // the OS's maximize
}

TEST(WindowGeometryTest, MaximizeOfAWindowTheOsHasNotMaximizedIsCarriedOutClientSide)
{
    // Not an OS maximize the window would have to adopt (#1208); a second one keeps the restore target.
    EXPECT_TRUE(shellCommandCarriedOutClientSide(SystemCommand::Maximize, MaximizeState::Normal, false));
    EXPECT_TRUE(shellCommandCarriedOutClientSide(SystemCommand::Maximize, MaximizeState::ClientSide, false));
    EXPECT_FALSE(shellCommandCarriedOutClientSide(SystemCommand::Maximize, MaximizeState::System, false));
}

TEST(WindowGeometryTest, TheShellsCommandsOfAMinimizedWindowAreTheOss)
{
    // The taskbar brings a minimized window back with Restore, to the geometry it had: a window
    // maximized client-side before it was minimized comes back maximized.
    for (const MaximizeState state : {MaximizeState::Normal, MaximizeState::ClientSide, MaximizeState::System})
    {
        EXPECT_FALSE(shellCommandCarriedOutClientSide(SystemCommand::Restore, state, true));
        EXPECT_FALSE(shellCommandCarriedOutClientSide(SystemCommand::Maximize, state, true));
    }
}

TEST(WindowGeometryTest, OtherShellCommandsAreTheOss)
{
    // Minimize is shellMinimizeRestores()'s; Move, Size and Close are carried out by the OS.
    for (const SystemCommand command :
         {SystemCommand::Other, SystemCommand::Move, SystemCommand::Size, SystemCommand::Minimize, SystemCommand::Close})
    {
        EXPECT_FALSE(shellCommandCarriedOutClientSide(command, MaximizeState::ClientSide, false));
        EXPECT_FALSE(shellCommandCarriedOutClientSide(command, MaximizeState::Normal, false));
    }
}

// ---- shouldAdoptSystemMaximize (#1208) ----

TEST(WindowGeometryTest, AnOsMaximizeOfTheBorderlessWindowIsAdoptedOnClientSideBackends)
{
    // Win+Up / ShowWindow(SW_MAXIMIZE) on Windows: the OS sized the window from the primary screen,
    // a quarter of a 175 % display, so it is replaced by the client-side maximize.
    EXPECT_TRUE(shouldAdoptSystemMaximize(true, true, true, true, false));
}

TEST(WindowGeometryTest, AnOsMaximizeIsLeftAloneWhereTheOsGetsItRight)
{
    EXPECT_FALSE(shouldAdoptSystemMaximize(true, false, true, true, false)); // native Wayland compositor maximize
    EXPECT_FALSE(shouldAdoptSystemMaximize(false, true, true, true, false)); // a window with an OS frame
    EXPECT_FALSE(shouldAdoptSystemMaximize(false, false, true, true, false));
}

TEST(WindowGeometryTest, TheSdlMaximizeFallbackIsNotAdoptedAgain)
{
    // Without the display's usable bounds maximize() itself falls back to SDL_MaximizeWindow();
    // adopting that MAXIMIZED event would restore and re-maximize on every event.
    EXPECT_FALSE(shouldAdoptSystemMaximize(true, true, false, true, false));
}

TEST(WindowGeometryTest, AStaleOsMaximizeNotificationIsNotAdopted)
{
    // SDL events are queued: the MAXIMIZED notification can be drained after a later OS restore or
    // minimize already changed the window. Adopting it then would undo that newer action (#1208).
    EXPECT_FALSE(shouldAdoptSystemMaximize(true, true, true, false, false)); // restored since
    EXPECT_FALSE(shouldAdoptSystemMaximize(true, true, true, true, true));   // minimized since
    EXPECT_FALSE(shouldAdoptSystemMaximize(true, true, true, false, true));
    EXPECT_TRUE(shouldAdoptSystemMaximize(true, true, true, true, false)); // still maximized
}

// ---- chooseBorderlessMaximize (#1339) ----

TEST(WindowGeometryTest, AnX11WindowManagerWithEwmhMaximizeSizesTheWindow)
{
    // WSLg's XWayland has no _NET_WORKAREA, so SDL_GetDisplayUsableBounds() is the whole display and
    // the client-side maximize covered the taskbar; its window manager's own maximize does not.
    EXPECT_EQ(chooseBorderlessMaximize(true, true, true), BorderlessMaximize::WindowManager);
}

TEST(WindowGeometryTest, AnX11WindowManagerWithoutEwmhMaximizeKeepsTheClientSideMaximize)
{
    EXPECT_EQ(chooseBorderlessMaximize(true, true, false), BorderlessMaximize::ClientSide);
}

// #5151: no window, so no X11 display to ask: nothing, never a crash. With a window, the display tests ask it.
TEST(WindowGeometryTest, TheWindowManagersNameNeedsAnX11Window)
{
    EXPECT_EQ(Core::X11WindowManager::windowManagerName(nullptr), std::nullopt);
    EXPECT_FALSE(Core::X11WindowManager::supportsEwmhMaximize(nullptr));
}

// #5151: EWMH's way to the name, over scripted windows. The root's check names a window that names itself, whose
// name is read; a stale id (now another window's, or none) or 0 gives nothing, and the name isn't read then.
TEST(WindowGeometryTest, TheWindowManagersNameIsReadFromACheckWindowThatNamesItself)
{
    using Core::X11WindowManager::nameFromCheckWindow;
    constexpr unsigned long ROOT = 1;
    constexpr unsigned long WESTON = 0x200001;
    constexpr unsigned long OTHER = 0x400007; // another client's window, now at the id a gone window manager left
    std::map<unsigned long, unsigned long> checks;
    std::map<unsigned long, std::string> names;
    std::vector<unsigned long> namesRead;
    const auto checkWindowOf = [&checks](unsigned long window)
    {
        const auto found = checks.find(window);
        return found != checks.end() ? found->second : 0UL;
    };
    const auto nameOf = [&names, &namesRead](unsigned long window) -> std::optional<std::string>
    {
        namesRead.push_back(window);
        const auto found = names.find(window);
        return found != names.end() ? std::optional<std::string>(found->second) : std::nullopt;
    };

    checks = {{ROOT, WESTON}, {WESTON, WESTON}};
    names = {{WESTON, "Weston WM"}};
    EXPECT_EQ(nameFromCheckWindow(ROOT, checkWindowOf, nameOf), std::optional<std::string>("Weston WM"));
    EXPECT_EQ(namesRead, std::vector<unsigned long>{WESTON});

    namesRead.clear();
    checks = {{ROOT, OTHER}};
    names = {{OTHER, "a terminal"}};
    EXPECT_EQ(nameFromCheckWindow(ROOT, checkWindowOf, nameOf), std::nullopt) << "a stale id names no window manager";
    checks = {{ROOT, OTHER}, {OTHER, WESTON}};
    EXPECT_EQ(nameFromCheckWindow(ROOT, checkWindowOf, nameOf), std::nullopt) << "nor one that names another";
    checks = {};
    EXPECT_EQ(nameFromCheckWindow(ROOT, checkWindowOf, nameOf), std::nullopt) << "no window manager";
    EXPECT_TRUE(namesRead.empty()) << "a name is read only from a window that names itself";

    checks = {{ROOT, WESTON}, {WESTON, WESTON}};
    names = {};
    EXPECT_EQ(nameFromCheckWindow(ROOT, checkWindowOf, nameOf), std::nullopt) << "a window manager with no name";
}

TEST(WindowGeometryTest, WindowsKeepsTheClientSideMaximize)
{
    // The OS maximize of a borderless window is wrong on Windows (#1208, #1282): the EWMH answer,
    // which is never asked there, can't change that.
    EXPECT_EQ(chooseBorderlessMaximize(true, false, false), BorderlessMaximize::ClientSide);
    EXPECT_EQ(chooseBorderlessMaximize(true, false, true), BorderlessMaximize::ClientSide);
}

TEST(WindowGeometryTest, NativeWaylandAlwaysLeavesTheMaximizeToTheCompositor)
{
    EXPECT_EQ(chooseBorderlessMaximize(false, false, false), BorderlessMaximize::WindowManager);
    EXPECT_EQ(chooseBorderlessMaximize(false, false, true), BorderlessMaximize::WindowManager);
}

TEST(X11WindowManagerTest, EwmhMaximizeNeedsBothMaximizedStatesListed)
{
    constexpr unsigned long VERT = 301;
    constexpr unsigned long HORZ = 302;
    constexpr std::array<unsigned long, 4> BOTH{100, HORZ, 200, VERT};
    constexpr std::array<unsigned long, 2> VERT_ONLY{100, VERT};
    constexpr std::array<unsigned long, 0> NONE{};
    EXPECT_TRUE(X11WindowManager::supportedListHasMaximize(BOTH, VERT, HORZ));
    EXPECT_FALSE(X11WindowManager::supportedListHasMaximize(VERT_ONLY, VERT, HORZ));
    EXPECT_FALSE(X11WindowManager::supportedListHasMaximize(NONE, VERT, HORZ));
    // Atom 0 (None) means the atom was never interned, so no window manager lists it.
    constexpr std::array<unsigned long, 3> WITH_ZERO{0, HORZ, VERT};
    EXPECT_FALSE(X11WindowManager::supportedListHasMaximize(WITH_ZERO, 0, HORZ));
}

TEST(X11WindowManagerTest, NoWindowMeansNoEwmhMaximize)
{
    EXPECT_FALSE(X11WindowManager::supportsEwmhMaximize(nullptr));
}

// ---- spanOverlap / isReachableOn ----

TEST(WindowGeometryTest, SpanOverlap)
{
    EXPECT_EQ(spanOverlap(0, 100, 50, 100), 50);
    EXPECT_EQ(spanOverlap(0, 100, 100, 100), 0); // Touching edges do not overlap.
    EXPECT_EQ(spanOverlap(-500, 100, 0, 1920), 0);
    EXPECT_EQ(spanOverlap(10, 20, 0, 1920), 20);
}

TEST(WindowGeometryTest, SpanOverlapDoesNotOverflowAtExtremeCoordinates)
{
    EXPECT_EQ(spanOverlap(2'147'483'000, 16'384, 0, 1920), 0);
    EXPECT_EQ(spanOverlap(-2'147'483'000, 16'384, 0, 1920), 0);
}

TEST(WindowGeometryTest, TitleBarAboveTheDisplayIsUnreachable)
{
    const Rect display{.x = 0, .y = 0, .width = 1920, .height = 1080};
    // Most of the window is on screen, but its top edge -- the only place a borderless window can
    // be grabbed -- is above the display.
    EXPECT_FALSE(isReachableOn(Rect{.x = 100, .y = -10, .width = 800, .height = 600}, display, MIN_VISIBLE));
    EXPECT_TRUE(isReachableOn(Rect{.x = 100, .y = 0, .width = 800, .height = 600}, display, MIN_VISIBLE));
}

TEST(WindowGeometryTest, TitleBarAtTheVeryBottomIsUnreachable)
{
    const Rect display{.x = 0, .y = 0, .width = 1920, .height = 1080};
    EXPECT_FALSE(isReachableOn(Rect{.x = 100, .y = 1080 - (MIN_VISIBLE - 1), .width = 800, .height = 600}, display, MIN_VISIBLE));
    EXPECT_TRUE(isReachableOn(Rect{.x = 100, .y = 1080 - MIN_VISIBLE, .width = 800, .height = 600}, display, MIN_VISIBLE));
}

TEST(WindowGeometryTest, ASliverAtTheSideIsUnreachable)
{
    const Rect display{.x = 0, .y = 0, .width = 1920, .height = 1080};
    EXPECT_FALSE(isReachableOn(Rect{.x = 1920 - (MIN_VISIBLE - 1), .y = 100, .width = 800, .height = 600}, display, MIN_VISIBLE));
    EXPECT_TRUE(isReachableOn(Rect{.x = 1920 - MIN_VISIBLE, .y = 100, .width = 800, .height = 600}, display, MIN_VISIBLE));
    EXPECT_FALSE(isReachableOn(Rect{.x = -800 + (MIN_VISIBLE - 1), .y = 100, .width = 800, .height = 600}, display, MIN_VISIBLE));
}

TEST(WindowGeometryTest, AnEmptyDisplayIsNeverReachable)
{
    EXPECT_FALSE(isReachableOn(Rect{.x = 0, .y = 0, .width = 800, .height = 600}, Rect{}, MIN_VISIBLE));
}

// ---- fitRectToDisplays (#1128) ----

TEST(WindowGeometryTest, OffToTheLeftOfAnUnpluggedMonitorIsCentredOnThePrimary)
{
    // The issue's scenario: saved on an external monitor at x = -1920, which is now disconnected.
    const std::array displays{Rect{.x = 0, .y = 0, .width = 1920, .height = 1040}};
    const Rect saved{.x = -1700, .y = 100, .width = 1280, .height = 720};
    const Rect fitted = fitRectToDisplays(saved, displays, 0, MIN_VISIBLE);
    EXPECT_EQ(fitted, (Rect{.x = 320, .y = 160, .width = 1280, .height = 720}));
}

TEST(WindowGeometryTest, APartlyVisibleWindowKeepsItsPosition)
{
    // Hanging off the right edge but with its title bar on screen: the user put it there, and it
    // can be dragged back, so it is left alone.
    const std::array displays{Rect{.x = 0, .y = 0, .width = 1920, .height = 1040}};
    const Rect saved{.x = 1500, .y = 300, .width = 1280, .height = 720};
    EXPECT_EQ(fitRectToDisplays(saved, displays, 0, MIN_VISIBLE), saved);
}

TEST(WindowGeometryTest, AWindowLargerThanTheDisplayIsShrunkToFit)
{
    const std::array displays{Rect{.x = 0, .y = 0, .width = 1366, .height = 728}};
    const Rect saved{.x = 0, .y = 0, .width = 2560, .height = 1400};
    EXPECT_EQ(fitRectToDisplays(saved, displays, 0, MIN_VISIBLE), (Rect{.x = 0, .y = 0, .width = 1366, .height = 728}));
}

TEST(WindowGeometryTest, ShrinkingAWindowReachableOnlyByItsFarEdgeMovesItOnScreen)
{
    // #1253 review: 64 px of this 3000-wide window are on the 1920-wide display. Shrinking it to the
    // display's width while keeping x = -2936 would leave it entirely off-screen, so it is moved just
    // far enough to lie on the display (x clamped to 0); y was already fine and is kept.
    const std::array displays{Rect{.x = 0, .y = 0, .width = 1920, .height = 1080}};
    const Rect saved{.x = -2936, .y = 100, .width = 3000, .height = 720};
    const Rect fitted = fitRectToDisplays(saved, displays, 0, MIN_VISIBLE);
    EXPECT_EQ(fitted, (Rect{.x = 0, .y = 100, .width = 1920, .height = 720}));
    EXPECT_TRUE(isReachableOn(fitted, displays[0], MIN_VISIBLE));
}

TEST(WindowGeometryTest, AnOffScreenWindowLargerThanThePrimaryIsShrunkAndCentred)
{
    const std::array displays{Rect{.x = 0, .y = 0, .width = 1366, .height = 728}};
    const Rect saved{.x = 5000, .y = 5000, .width = 2560, .height = 1400};
    EXPECT_EQ(fitRectToDisplays(saved, displays, 0, MIN_VISIBLE), (Rect{.x = 0, .y = 0, .width = 1366, .height = 728}));
}

TEST(WindowGeometryTest, AWindowOnASecondaryMonitorStaysThere)
{
    // A second monitor to the left of the primary, as in the issue, still connected.
    const std::array displays{Rect{.x = 0, .y = 0, .width = 1920, .height = 1040}, Rect{.x = -1920, .y = 0, .width = 1920, .height = 1040}};
    const Rect saved{.x = -1700, .y = 100, .width = 1280, .height = 720};
    EXPECT_EQ(fitRectToDisplays(saved, displays, 0, MIN_VISIBLE), saved);
}

TEST(WindowGeometryTest, SizeIsClampedToTheDisplayHoldingMostOfTheWindow)
{
    // Reachable on both monitors; most of it is on the small one, so that one bounds its size.
    const std::array displays{Rect{.x = 0, .y = 0, .width = 2560, .height = 1400}, Rect{.x = 2560, .y = 0, .width = 1280, .height = 1000}};
    const Rect saved{.x = 2400, .y = 50, .width = 1600, .height = 1200};
    const Rect fitted = fitRectToDisplays(saved, displays, 0, MIN_VISIBLE);
    EXPECT_EQ(fitted, (Rect{.x = 2400, .y = 50, .width = 1280, .height = 1000}));
}

TEST(WindowGeometryTest, FallsBackToThePrimaryDisplayNotTheFirst)
{
    const std::array displays{Rect{.x = -1280, .y = 0, .width = 1280, .height = 1024}, Rect{.x = 0, .y = 0, .width = 1920, .height = 1080}};
    const Rect saved{.x = 10'000, .y = 10'000, .width = 800, .height = 600};
    EXPECT_EQ(fitRectToDisplays(saved, displays, 1, MIN_VISIBLE), (Rect{.x = 560, .y = 240, .width = 800, .height = 600}));
}

TEST(WindowGeometryTest, AnOutOfRangePrimaryIndexFallsBackToTheFirstDisplay)
{
    const std::array displays{Rect{.x = 0, .y = 0, .width = 1920, .height = 1080}};
    const Rect saved{.x = 10'000, .y = 10'000, .width = 800, .height = 600};
    EXPECT_EQ(fitRectToDisplays(saved, displays, 7, MIN_VISIBLE), (Rect{.x = 560, .y = 240, .width = 800, .height = 600}));
}

TEST(WindowGeometryTest, CentresWithinTheUsableBoundsNotTheFullDisplay)
{
    // Usable bounds exclude a 40px top panel: the window is centred below it.
    const std::array displays{Rect{.x = 0, .y = 40, .width = 1920, .height = 1040}};
    const Rect saved{.x = 0, .y = -500, .width = 1000, .height = 600};
    EXPECT_EQ(fitRectToDisplays(saved, displays, 0, MIN_VISIBLE), (Rect{.x = 460, .y = 260, .width = 1000, .height = 600}));
}

TEST(WindowGeometryTest, NoKnownDisplayLeavesTheRectangleUnchanged)
{
    const Rect saved{.x = -5000, .y = -5000, .width = 800, .height = 600};
    EXPECT_EQ(fitRectToDisplays(saved, std::span<const Rect>{}, 0, MIN_VISIBLE), saved);
}

TEST(WindowGeometryTest, FitIsUsableInConstantExpressions)
{
    constexpr std::array displays{Rect{.x = 0, .y = 0, .width = 1920, .height = 1080}};
    constexpr Rect fitted = fitRectToDisplays(Rect{.x = -3000, .y = 0, .width = 1920, .height = 1080}, displays, 0, MIN_VISIBLE);
    static_assert(fitted == Rect{.x = 0, .y = 0, .width = 1920, .height = 1080});
    EXPECT_EQ(fitted.x, 0);
}

// ---- fitRestoreTarget (#3336) ----

TEST(WindowGeometryTest, RestoreAfterTheSavedMonitorIsUnpluggedLandsOnTheRemainingDisplay)
{
    // The issue's repro: maximized from {2300, 100, 1000, 700} on an external monitor, which is then
    // unplugged, leaving one display 1920 wide. The window is now on that display.
    const std::array displays{Rect{.x = 0, .y = 0, .width = 1920, .height = 1040}};
    const Rect saved{.x = 2300, .y = 100, .width = 1000, .height = 700};
    const Rect fitted = fitRestoreTarget(saved, displays, 0, 0);
    EXPECT_EQ(fitted, (Rect{.x = 460, .y = 170, .width = 1000, .height = 700}));
    EXPECT_TRUE(isReachableOn(fitted, displays[0], MIN_VISIBLE_EXTENT));
}

TEST(WindowGeometryTest, RestoreWithTheSavedMonitorStillConnectedIsUnchanged)
{
    const std::array displays{Rect{.x = 0, .y = 0, .width = 1920, .height = 1040}, Rect{.x = 1920, .y = 0, .width = 1920, .height = 1040}};
    const Rect saved{.x = 2300, .y = 100, .width = 1000, .height = 700};
    EXPECT_EQ(fitRestoreTarget(saved, displays, 1, 0), saved);
}

TEST(WindowGeometryTest, RestoreOnNoDisplayGoesToTheWindowsDisplayNotThePrimary)
{
    // A negative-coordinate display to the left of the primary holds the maximized window; the saved
    // rectangle's monitor, to the right, is gone.
    const std::array displays{Rect{.x = 0, .y = 0, .width = 1920, .height = 1040}, Rect{.x = -1920, .y = 0, .width = 1920, .height = 1040}};
    const Rect saved{.x = 2300, .y = 100, .width = 1000, .height = 700};
    EXPECT_EQ(fitRestoreTarget(saved, displays, 1, 0), (Rect{.x = -1460, .y = 170, .width = 1000, .height = 700}));
}

TEST(WindowGeometryTest, RestoreWithTheWindowsDisplayUnknownGoesToThePrimary)
{
    const std::array displays{Rect{.x = -1920, .y = 0, .width = 1920, .height = 1040}, Rect{.x = 0, .y = 0, .width = 1920, .height = 1040}};
    const Rect saved{.x = 2300, .y = 100, .width = 1000, .height = 700};
    EXPECT_EQ(fitRestoreTarget(saved, displays, std::nullopt, 1), (Rect{.x = 460, .y = 170, .width = 1000, .height = 700}));
}

TEST(WindowGeometryTest, RestoreReachableButLargerThanItsDisplayIsUnchanged)
{
    // Restore puts back exactly what the user had while it can be reached, even wider than the
    // display (the on-display restore test on a 1024-wide Xvfb display).
    const std::array displays{Rect{.x = 0, .y = 0, .width = 1024, .height = 768}};
    const Rect saved{.x = -128, .y = 24, .width = 1280, .height = 720};
    EXPECT_EQ(fitRestoreTarget(saved, displays, 0, 0), saved);
}

TEST(WindowGeometryTest, RestoreOnNoDisplayShrinksOnlyWhereLargerThanTheWindowsDisplay)
{
    // The saved monitor is gone and the remaining display's work area is 600 high: centred on it,
    // the width kept, the height shrunk to fit.
    const std::array displays{Rect{.x = 0, .y = 0, .width = 1920, .height = 600}};
    const Rect saved{.x = 2300, .y = 100, .width = 1000, .height = 700};
    EXPECT_EQ(fitRestoreTarget(saved, displays, 0, 0), (Rect{.x = 460, .y = 0, .width = 1000, .height = 600}));
}

TEST(WindowGeometryTest, RestoreWithNoKnownDisplayIsUnchanged)
{
    const Rect saved{.x = 2300, .y = 100, .width = 1000, .height = 700};
    EXPECT_EQ(fitRestoreTarget(saved, std::span<const Rect>{}, std::nullopt, 0), saved);
}

// ---- moveInside (#2735) ----

TEST(WindowGeometryTest, AWindowWithNoSavedPositionIsMovedWhollyOntoTheDisplay)
{
    // Created centred at 1280 x 720 on a 1024 x 768 display with a 48 px taskbar, then shrunk to fit:
    // it kept x = -128, and its bottom edge sat 24 px under the taskbar.
    constexpr Rect workArea{.x = 0, .y = 0, .width = 1024, .height = 720};
    static_assert(moveInside(Rect{.x = -128, .y = 24, .width = 1024, .height = 720}, workArea) == workArea);
    // Larger than the display: shrunk as well, at the display's origin.
    EXPECT_EQ(moveInside(Rect{.x = -128, .y = 24, .width = 1280, .height = 800}, workArea), workArea);
    // Already inside: unchanged. Off the far edges, on a second display: moved back by as little as it takes.
    constexpr Rect second{.x = 1920, .y = 0, .width = 1920, .height = 1040};
    EXPECT_EQ(moveInside(Rect{.x = 2000, .y = 100, .width = 1280, .height = 720}, second),
              (Rect{.x = 2000, .y = 100, .width = 1280, .height = 720}));
    EXPECT_EQ(moveInside(Rect{.x = 3000, .y = 500, .width = 1280, .height = 720}, second),
              (Rect{.x = 2560, .y = 320, .width = 1280, .height = 720}));
}

// ---- rescaleWindowSize / targetDisplayIndex (#1168) ----

TEST(WindowGeometryTest, SizeSavedAtOneScaleKeepsItsApparentSizeAtAnother)
{
    // The default 1280 x 720 is for 100 %: at 200 % on Windows (pixel units) it is twice the pixels.
    EXPECT_EQ(rescaleWindowSize(1280, 720, 1.0F, 2.0F), (std::pair{2560, 1440}));
    // Saved on a 200 % display, reopened on a 100 % one: half the pixels, not double the size.
    EXPECT_EQ(rescaleWindowSize(2560, 1440, 2.0F, 1.0F), (std::pair{1280, 720}));
    // 175 % to 125 %, rounded to the nearest pixel.
    EXPECT_EQ(rescaleWindowSize(1001, 700, 1.75F, 1.25F), (std::pair{715, 500}));
    // Same scale: unchanged.
    EXPECT_EQ(rescaleWindowSize(1234, 567, 1.5F, 1.5F), (std::pair{1234, 567}));
}

TEST(WindowGeometryTest, SizeWithoutASavedScaleIsRestoredAsSaved)
{
    // A config written before the scale was saved: the size is restored as it always was.
    EXPECT_EQ(rescaleWindowSize(1920, 1080, std::nullopt, 2.0F), (std::pair{1920, 1080}));
}

TEST(WindowGeometryTest, UnusableScalesLeaveTheSizeAlone)
{
    const float nan = std::numeric_limits<float>::quiet_NaN();
    const float inf = std::numeric_limits<float>::infinity();
    EXPECT_EQ(rescaleWindowSize(1280, 720, 0.0F, 2.0F), (std::pair{1280, 720}));
    EXPECT_EQ(rescaleWindowSize(1280, 720, -1.0F, 2.0F), (std::pair{1280, 720}));
    EXPECT_EQ(rescaleWindowSize(1280, 720, nan, 2.0F), (std::pair{1280, 720}));
    EXPECT_EQ(rescaleWindowSize(1280, 720, 1.0F, 0.0F), (std::pair{1280, 720}));
    EXPECT_EQ(rescaleWindowSize(1280, 720, 1.0F, nan), (std::pair{1280, 720}));
    EXPECT_EQ(rescaleWindowSize(1280, 720, inf, 1.0F), (std::pair{1280, 720}));
    EXPECT_EQ(rescaleWindowSize(1280, 720, 1.0F, MAX_WINDOW_SCALE * 2.0F), (std::pair{1280, 720}));
}

TEST(WindowGeometryTest, RescaledSizeStaysWithinTheWindowLimits)
{
    EXPECT_EQ(rescaleWindowSize(300, 250, 4.0F, 1.0F), (std::pair{WINDOW_MIN_DIMENSION, WINDOW_MIN_DIMENSION}));
    EXPECT_EQ(rescaleWindowSize(10'000, 9'000, 1.0F, 4.0F), (std::pair{WINDOW_MAX_DIMENSION, WINDOW_MAX_DIMENSION}));
}

TEST(WindowGeometryTest, RescaleIsUsableInConstantExpressions)
{
    static_assert(rescaleWindowSize(1280, 720, 1.0F, 1.5F) == std::pair{1920, 1080});
    static_assert(isUsableWindowScale(1.0F) && !isUsableWindowScale(0.0F) && !isUsableWindowScale(MAX_WINDOW_SCALE + 1.0F));
    SUCCEED();
}

TEST(WindowGeometryTest, TargetDisplayIsTheOneTheFitUses)
{
    const std::array displays{
        Rect{.x = 0, .y = 0, .width = 1920, .height = 1040},    // primary, 100 %
        Rect{.x = 1920, .y = 0, .width = 3840, .height = 2100}, // 200 %
    };
    // On the second display: that one, whatever the primary is.
    EXPECT_EQ(targetDisplayIndex(Rect{.x = 2500, .y = 100, .width = 1280, .height = 720}, displays, 0, MIN_VISIBLE),
              std::optional<std::size_t>{1});
    // Off every display: the primary, where fitRectToDisplays() centres it.
    EXPECT_EQ(targetDisplayIndex(Rect{.x = -9000, .y = -9000, .width = 800, .height = 600}, displays, 1, MIN_VISIBLE),
              std::optional<std::size_t>{1});
    EXPECT_EQ(targetDisplayIndex(Rect{.x = -9000, .y = -9000, .width = 800, .height = 600}, displays, 7, MIN_VISIBLE),
              std::optional<std::size_t>{0});
    EXPECT_EQ(targetDisplayIndex(Rect{}, std::span<const Rect>{}, 0, MIN_VISIBLE), std::nullopt);
}

TEST(WindowGeometryTest, WindowUnitScaleIsDisplayScaleOverPixelDensity)
{
    EXPECT_FLOAT_EQ(windowUnitScale(1.75F, 1.0F), 1.75F); // Windows at 175 %: pixel units
    EXPECT_FLOAT_EQ(windowUnitScale(2.0F, 2.0F), 1.0F);   // Wayland at 200 %: logical units
    EXPECT_FLOAT_EQ(windowUnitScale(1.5F, 0.0F), 1.5F);   // unknown density: the display scale
}

// #3150: a pixel density no real window has -- 0.197 from a window minimized before its first frame
// on Windows -- is not divided out, or the scale comes out 5x the display's.
TEST(WindowGeometryTest, PixelDensityOutsideThePlausibleRangeIsIgnored)
{
    EXPECT_TRUE(isPlausiblePixelDensity(1.0F));
    EXPECT_TRUE(isPlausiblePixelDensity(MIN_PIXEL_DENSITY)); // the bounds are inclusive
    EXPECT_TRUE(isPlausiblePixelDensity(MAX_PIXEL_DENSITY));
    EXPECT_TRUE(isPlausiblePixelDensity(3.0F)); // a Retina display
    EXPECT_FALSE(isPlausiblePixelDensity(0.197F));
    EXPECT_FALSE(isPlausiblePixelDensity(MIN_PIXEL_DENSITY - 0.01F));
    EXPECT_FALSE(isPlausiblePixelDensity(MAX_PIXEL_DENSITY + 0.01F));
    EXPECT_FALSE(isPlausiblePixelDensity(0.0F));
    EXPECT_FALSE(isPlausiblePixelDensity(-1.0F));
    EXPECT_FALSE(isPlausiblePixelDensity(std::numeric_limits<float>::quiet_NaN()));
    EXPECT_FALSE(isPlausiblePixelDensity(std::numeric_limits<float>::infinity()));

    EXPECT_FLOAT_EQ(windowUnitScale(1.75F, 0.197F), 1.75F); // was 8.88
    EXPECT_FLOAT_EQ(windowUnitScale(1.0F, MIN_PIXEL_DENSITY), 2.0F);
    EXPECT_FLOAT_EQ(windowUnitScale(8.0F, MAX_PIXEL_DENSITY), 1.0F);
    EXPECT_FLOAT_EQ(windowUnitScale(2.0F, 9.0F), 2.0F);
}

// #1297 review: a maximized window saves its restore rectangle, so it must be tagged with the scale
// captured with that rectangle -- not the live scale of the maximized window, which can belong to
// another display or a later scale setting.
TEST(WindowGeometryTest, NormalGeometryScaleFollowsTheRectangleItTags)
{
    EXPECT_FLOAT_EQ(selectNormalGeometryScale(false, true, 1.0F, 1.75F), 1.75F); // Live rectangle, live scale
    EXPECT_FLOAT_EQ(selectNormalGeometryScale(true, true, 1.0F, 1.75F), 1.0F);   // Restore rectangle, its scale
    EXPECT_FLOAT_EQ(selectNormalGeometryScale(true, false, 1.0F, 1.75F), 0.0F);  // No rectangle saved: no scale
    EXPECT_FLOAT_EQ(selectNormalGeometryScale(true, true, 0.0F, 1.75F), 0.0F);   // Captured without a scale
}

// ---- NormalGeometryTracker (#1250) ----

constexpr Rect NORMAL_A{.x = 100, .y = 80, .width = 1280, .height = 720};
constexpr Rect NORMAL_B{.x = 300, .y = 200, .width = 900, .height = 600};
constexpr Rect MAXIMIZED{.x = 0, .y = 0, .width = 2560, .height = 1400};

/// What Window::getNormalGeometry() would save for a window in @p tracker's state at @p live.
std::optional<Rect> savedNormal(const NormalGeometryTracker& tracker, bool maximizedNow, const Rect& live)
{
    return selectNormalGeometry(maximizedNow, live, tracker.restoreTarget());
}

TEST(NormalGeometryTrackerTest, AScaleOnlyChangeWhileNormalIsCarriedIntoAnOutsideMaximize)
{
    // A display-scale change in place (no move or resize) is observed too (DisplayScaleChanged is
    // routed to Window::handleGeometryChanged()): an outside maximize afterwards must pair the normal
    // rectangle with the new scale, or the next launch rescales the saved size wrongly (#1250).
    NormalGeometryTracker tracker;
    tracker.observe(NORMAL_A, 1.0F, true);
    tracker.observe(NORMAL_A, 1.5F, true); // scale changed, rectangle didn't
    tracker.observe(MAXIMIZED, 1.5F, false);
    tracker.systemMaximized(true, false);

    EXPECT_EQ(tracker.restoreTarget(), NORMAL_A);
    EXPECT_FLOAT_EQ(tracker.restoreScale(), 1.5F);
}

TEST(NormalGeometryTrackerTest, AnOutsideMaximizeSavesTheLastNormalGeometry)
{
    // The #1250 scenario: the window manager maximizes the window (not the title-bar button). On exit
    // the saved geometry must be the normal rectangle plus maximized = true, not the maximized one.
    NormalGeometryTracker tracker;
    tracker.observe(NORMAL_A, 1.5F, true);
    // The window manager's resize to the maximized size is drained with SDL_WINDOW_MAXIMIZED set.
    tracker.observe(MAXIMIZED, 1.5F, false);
    tracker.systemMaximized(true, false);

    EXPECT_TRUE(tracker.isMaximized());
    EXPECT_EQ(tracker.state(), MaximizeState::System);
    EXPECT_EQ(savedNormal(tracker, true, MAXIMIZED), NORMAL_A);
    EXPECT_FLOAT_EQ(selectNormalGeometryScale(true, tracker.restoreTarget().has_value(), tracker.restoreScale(), 2.0F), 1.5F);
}

TEST(NormalGeometryTrackerTest, AnOutsideMaximizeBeforeAnyNormalGeometryKeepsTheSavedOne)
{
    // Nothing seen at a normal size: no restore target, so the caller keeps its saved geometry
    // rather than saving the maximized rectangle.
    NormalGeometryTracker tracker;
    tracker.systemMaximized(true, false);
    EXPECT_TRUE(tracker.isMaximized());
    EXPECT_FALSE(tracker.restoreTarget().has_value());
    EXPECT_EQ(savedNormal(tracker, true, MAXIMIZED), std::nullopt);
}

TEST(NormalGeometryTrackerTest, AStaleMaximizedEventChangesNothing)
{
    // A queued MAXIMIZED drained after a later restore or minimize: the live flags decide.
    NormalGeometryTracker tracker;
    tracker.observe(NORMAL_A, 1.0F, true);
    tracker.systemMaximized(false, false);
    EXPECT_FALSE(tracker.isMaximized());
    tracker.systemMaximized(true, true);
    EXPECT_FALSE(tracker.isMaximized());
}

TEST(NormalGeometryTrackerTest, CompositorRestoreThenResizeThenMaximizeSavesTheNewSize)
{
    // From the #1253 review (comment on #1250): the app maximizes at A, the compositor restores, the
    // user resizes to B, the compositor maximizes, the user quits. The normal rectangle saved must be
    // B, not the stale A.
    NormalGeometryTracker tracker;
    tracker.maximizing(NORMAL_A, 1.0F, true, MaximizeState::System); // Window::maximize() on Wayland
    EXPECT_EQ(tracker.restoreTarget(), NORMAL_A);

    tracker.systemRestored(false, false); // The compositor restores
    EXPECT_FALSE(tracker.isMaximized());
    EXPECT_FALSE(tracker.restoreTarget().has_value());

    tracker.observe(NORMAL_B, 1.0F, true); // The user resizes
    tracker.systemMaximized(true, false);  // The compositor maximizes
    EXPECT_EQ(savedNormal(tracker, true, MAXIMIZED), NORMAL_B);
}

TEST(NormalGeometryTrackerTest, TheAppsOwnMaximizeRecordsTheRectangleItLeaves)
{
    NormalGeometryTracker tracker;
    tracker.observe(NORMAL_B, 1.0F, true);
    // The window is at A when maximize() runs (a move not yet observed): A is what it leaves.
    tracker.maximizing(NORMAL_A, 1.25F, true, MaximizeState::ClientSide);
    EXPECT_EQ(tracker.state(), MaximizeState::ClientSide);
    EXPECT_EQ(tracker.restoreTarget(), NORMAL_A);
    EXPECT_FLOAT_EQ(tracker.restoreScale(), 1.25F);
}

TEST(NormalGeometryTrackerTest, ASecondMaximizeKeepsTheFirstRestoreTarget)
{
    NormalGeometryTracker tracker;
    tracker.maximizing(NORMAL_A, 1.0F, true, MaximizeState::ClientSide);
    tracker.maximizing(MAXIMIZED, 1.0F, false, MaximizeState::ClientSide);
    EXPECT_EQ(tracker.restoreTarget(), NORMAL_A);

    // Nor does an outside maximize reported while already maximized.
    tracker.systemMaximized(true, false);
    EXPECT_EQ(tracker.restoreTarget(), NORMAL_A);
    EXPECT_EQ(tracker.state(), MaximizeState::ClientSide);
}

TEST(NormalGeometryTrackerTest, MaximizeOfAWindowAlreadyMaximizedFromOutsideUsesTheLastNormalGeometry)
{
    // maximize() finds the window maximized although the compositor's MAXIMIZED is still queued: the
    // live rectangle is the maximized one, so the last normal geometry is the restore target.
    NormalGeometryTracker tracker;
    tracker.observe(NORMAL_B, 1.0F, true);
    tracker.maximizing(MAXIMIZED, 1.0F, false, MaximizeState::System);
    EXPECT_EQ(tracker.restoreTarget(), NORMAL_B);
}

TEST(NormalGeometryTrackerTest, AWindowManagerSizedMaximizeRestoresToTheRectangleItLeft)
{
    // #1339: on X11 with EWMH maximize, Window::maximize() asks the window manager and tracks a System
    // maximize. Its resize to the work area, the MAXIMIZED event that follows and a second click
    // must keep the rectangle the window left; a window-manager restore then ends the maximize.
    NormalGeometryTracker tracker;
    tracker.observe(NORMAL_A, 1.0F, true);
    tracker.maximizing(NORMAL_A, 1.0F, true, MaximizeState::System);
    tracker.observe(MAXIMIZED, 1.0F, false); // the window manager's resize, drained while maximized
    tracker.systemMaximized(true, false);    // its MAXIMIZED event
    tracker.maximizing(MAXIMIZED, 1.0F, false, MaximizeState::System);
    EXPECT_EQ(tracker.state(), MaximizeState::System);
    EXPECT_EQ(tracker.restoreTarget(), NORMAL_A);
    EXPECT_EQ(savedNormal(tracker, true, MAXIMIZED), NORMAL_A);

    tracker.systemRestored(false, false); // restored from the window manager's shortcut or menu
    EXPECT_FALSE(tracker.isMaximized());
    tracker.observe(NORMAL_B, 1.0F, true);
    EXPECT_EQ(savedNormal(tracker, false, NORMAL_B), NORMAL_B);
}

TEST(NormalGeometryTrackerTest, AnOsRestoreDoesNotEndAClientSideMaximize)
{
    // SDL sends RESTORED when a minimized window comes back and when adoptSystemMaximize() undoes an
    // OS maximize on its way to the client-side one; neither ends a client-side maximize, which no
    // OS flag shows.
    NormalGeometryTracker tracker;
    tracker.maximizing(NORMAL_A, 1.0F, true, MaximizeState::ClientSide);
    tracker.systemRestored(false, false);
    EXPECT_TRUE(tracker.isMaximized());
    EXPECT_EQ(tracker.restoreTarget(), NORMAL_A);
}

TEST(NormalGeometryTrackerTest, AStaleOrMinimizedRestoreDoesNotEndAnOutsideMaximize)
{
    NormalGeometryTracker tracker;
    tracker.observe(NORMAL_A, 1.0F, true);
    tracker.systemMaximized(true, false);

    tracker.systemRestored(true, false); // Un-minimized, still maximized; or re-maximized since
    EXPECT_TRUE(tracker.isMaximized());
    tracker.systemRestored(false, true); // Minimized now: cannot tell
    EXPECT_TRUE(tracker.isMaximized());
    EXPECT_EQ(tracker.restoreTarget(), NORMAL_A);
}

TEST(NormalGeometryTrackerTest, GeometryWhileNotNormalIsNotRecorded)
{
    NormalGeometryTracker tracker;
    tracker.observe(NORMAL_A, 1.0F, true);
    tracker.observe(MAXIMIZED, 1.0F, false);                                    // Maximized, minimized or fullscreen
    tracker.observe(Rect{.x = 0, .y = 0, .width = 0, .height = 0}, 1.0F, true); // Not a real size
    tracker.systemMaximized(true, false);
    EXPECT_EQ(tracker.restoreTarget(), NORMAL_A);
}

TEST(NormalGeometryTrackerTest, AClientSideMaximizeIgnoresGeometryEvenWhenSdlFlagsLookNormal)
{
    // A client-side maximize sets no SDL flag; its own resize to the usable bounds must not become the
    // last normal geometry.
    NormalGeometryTracker tracker;
    tracker.maximizing(NORMAL_A, 1.0F, true, MaximizeState::ClientSide);
    tracker.observe(MAXIMIZED, 1.0F, true);
    tracker.restored();
    tracker.systemMaximized(true, false);
    EXPECT_EQ(tracker.restoreTarget(), NORMAL_A);
}

TEST(NormalGeometryTrackerTest, RestoreSpendsTheRestoreTarget)
{
    NormalGeometryTracker tracker;
    tracker.maximizing(NORMAL_A, 1.5F, true, MaximizeState::ClientSide);
    tracker.restored();
    EXPECT_EQ(tracker.state(), MaximizeState::Normal);
    EXPECT_FALSE(tracker.restoreTarget().has_value());
    EXPECT_FLOAT_EQ(tracker.restoreScale(), 0.0F);
    // Not maximized: the live geometry is saved.
    EXPECT_EQ(savedNormal(tracker, false, NORMAL_B), NORMAL_B);
}

// #1777: SDL_SetWindowMinimumSize() resizes to SDL's floating size, stale on a tiled Wayland window.
TEST(WindowGeometrySizeAfterMinimumChangeTest, KeepsACurrentSizeThatMeetsTheMinimum)
{
    EXPECT_EQ(sizeAfterMinimumChange({1600, 1000}, 800, 500, false), (std::pair{1600, 1000}));
}

TEST(WindowGeometrySizeAfterMinimumChangeTest, GrowsEachSideToTheMinimum)
{
    EXPECT_EQ(sizeAfterMinimumChange({700, 1000}, 800, 500, false), (std::pair{800, 1000}));
    EXPECT_EQ(sizeAfterMinimumChange({1600, 400}, 800, 500, false), (std::pair{1600, 500}));
    EXPECT_EQ(sizeAfterMinimumChange({700, 400}, 800, 500, false), (std::pair{800, 500}));
}

TEST(WindowGeometrySizeAfterMinimumChangeTest, LeavesAMaximizedOrFullscreenWindowAlone)
{
    EXPECT_EQ(sizeAfterMinimumChange({1600, 1000}, 800, 500, true), std::nullopt);
}

TEST(WindowGeometrySizeAfterMinimumChangeTest, DoesNotRestoreAnUnknownSize)
{
    EXPECT_EQ(sizeAfterMinimumChange({0, 0}, 800, 500, false), std::nullopt);
    EXPECT_EQ(sizeAfterMinimumChange({1600, -1}, 800, 500, false), std::nullopt);
}

static_assert(sizeAfterMinimumChange({1600, 1000}, 0, 0, false) == std::pair{1600, 1000});

// #1945: a minimum that rises with the content on show (a tab switch, a font change) must not grow
// the window. Huge font at 175 %: Processes wants 1809 x 900, the machine tab 1809 x 1296.
TEST(WindowGeometryMinimumKeepingSizeTest, ARisenMinimumKeepsTheWindowsSize)
{
    // Just changed: applied = wanted.
    EXPECT_EQ(minimumKeepingSize({1809, 1296}, {1809, 900}, {1809, 1296}), (std::pair{1809, 900}));
    EXPECT_EQ(minimumKeepingSize({2031, 1460}, {1600, 900}, {2031, 1460}), (std::pair{1600, 900}));
}

TEST(WindowGeometryMinimumKeepingSizeTest, AMinimumTheWindowMeetsAppliesAsWanted)
{
    EXPECT_EQ(minimumKeepingSize({1809, 900}, {1809, 900}, {1809, 900}), (std::pair{1809, 900}));
    EXPECT_EQ(minimumKeepingSize({800, 500}, {1600, 1000}, {800, 500}), (std::pair{800, 500}));
    // Back on Processes: a lower minimum is handed to SDL as it is.
    EXPECT_EQ(minimumKeepingSize({1809, 900}, {1809, 1000}, {1809, 900}), (std::pair{1809, 900}));
}

TEST(WindowGeometryMinimumKeepingSizeTest, EachSideIsDecidedOnItsOwn)
{
    EXPECT_EQ(minimumKeepingSize({1809, 1296}, {2000, 900}, {1809, 1296}), (std::pair{1809, 900}));
    EXPECT_EQ(minimumKeepingSize({1809, 1296}, {1600, 1400}, {1809, 1296}), (std::pair{1600, 1296}));
}

TEST(WindowGeometryMinimumKeepingSizeTest, AUserResizeShortOfTheWantedMinimumDoesNotRatchet)
{
    // Held at 900; the user drags the window to 1000 tall: the minimum stays 900, so it can go back.
    EXPECT_EQ(minimumKeepingSize({1809, 1296}, {1809, 1000}, {1809, 900}), (std::pair{1809, 900}));
}

TEST(WindowGeometryMinimumKeepingSizeTest, AUserResizeToTheWantedMinimumTakesIt)
{
    EXPECT_EQ(minimumKeepingSize({1809, 1296}, {1809, 1296}, {1809, 900}), (std::pair{1809, 1296}));
    EXPECT_EQ(minimumKeepingSize({1809, 1296}, {1900, 1400}, {1809, 900}), (std::pair{1809, 1296}));
}

TEST(WindowGeometryMinimumKeepingSizeTest, ARestoreShrunkToTheWorkAreaLowersTheAppliedMinimum)
{
    // #3336: the saved monitor was unplugged while maximized, and the remaining work area is 600 high;
    // Restore fits the window to 1000 x 600, below the 650 minimum. The applied minimum drops to 600
    // so SDL doesn't clamp it back over the edge; the wanted minimum (the first argument) is not
    // changed by the call.
    const std::array displays{Rect{.x = 0, .y = 0, .width = 1920, .height = 600}};
    const Rect fitted = fitRestoreTarget(Rect{.x = 2300, .y = 100, .width = 1000, .height = 700}, displays, 0, 0);
    ASSERT_EQ(fitted.height, 600);
    constexpr std::pair WANTED{800, 650};
    const std::pair<int, int> applied = minimumKeepingSize(WANTED, {fitted.width, fitted.height}, WANTED);
    EXPECT_LE(applied.second, fitted.height);
    EXPECT_EQ(applied, (std::pair{800, 600}));
    // Grown back to the wanted size later, the minimum takes it again.
    EXPECT_EQ(minimumKeepingSize(WANTED, {1000, 700}, applied), WANTED);
}

TEST(WindowGeometryMinimumKeepingSizeTest, AnUnknownSizeTakesTheWantedMinimum)
{
    EXPECT_EQ(minimumKeepingSize({1809, 1296}, {0, 0}, {1809, 1296}), (std::pair{1809, 1296}));
    EXPECT_EQ(minimumKeepingSize({1809, 1296}, {-1, 900}, {1809, 1296}), (std::pair{1809, 900}));
}

TEST(WindowGeometryMinimumKeepingSizeTest, NeverBelowZero)
{
    EXPECT_EQ(minimumKeepingSize({1809, 1296}, {1000, 700}, {-5, -5}), (std::pair{0, 0}));
}

static_assert(minimumKeepingSize({0, 0}, {1600, 900}, {0, 0}) == std::pair{0, 0});
static_assert(minimumKeepingSize({1809, 1296}, {1809, 900}, {1809, 1296}) == std::pair{1809, 900});

// A restore the window manager answered late (#5215): WSLg's Weston XWM let go of the maximized window after
// SDL_SyncWindow() gave up, and left it 1280x720 at the maximized origin (3200, 0) instead of at (4480, 720).
constexpr Rect LATE_TARGET{.x = 4480, .y = 720, .width = 1280, .height = 720};
constexpr Rect LATE_MAXIMIZED{.x = 3200, .y = 0, .width = 3840, .height = 2100};
constexpr LateRestore LATE{.target = LATE_TARGET, .deadlineMs = 2000, .attemptsLeft = LATE_RESTORE_ATTEMPTS};

TEST(WindowGeometryLateRestoreTest, WaitsWhileTheWindowManagerStillHoldsItMaximized)
{
    EXPECT_EQ(lateRestoreStep(LATE, LATE_MAXIMIZED, /*normal=*/false, 1100), LateRestoreStep::Wait);
}

TEST(WindowGeometryLateRestoreTest, AsksAgainWhenItTurnsUpNormalAtTheMaximizedOrigin)
{
    constexpr Rect leftAtOrigin{.x = 3200, .y = 0, .width = 1280, .height = 720};
    EXPECT_EQ(lateRestoreStep(LATE, leftAtOrigin, /*normal=*/true, 1100), LateRestoreStep::AskAgain);
}

TEST(WindowGeometryLateRestoreTest, AsksAgainWhenItTurnsUpNormalAtTheMaximizedSize)
{
    EXPECT_EQ(lateRestoreStep(LATE, LATE_MAXIMIZED, /*normal=*/true, 1100), LateRestoreStep::AskAgain);
}

TEST(WindowGeometryLateRestoreTest, IsDoneOnceTheWindowIsWhereItWasAskedToBe)
{
    EXPECT_EQ(lateRestoreStep(LATE, LATE_TARGET, /*normal=*/true, 1100), LateRestoreStep::Done);
}

TEST(WindowGeometryLateRestoreTest, StopsAskingOnceItsAttemptsAreUsed)
{
    LateRestore used = LATE;
    used.attemptsLeft = 0;
    EXPECT_EQ(lateRestoreStep(used, LATE_MAXIMIZED, /*normal=*/true, 1100), LateRestoreStep::Done);
}

TEST(WindowGeometryLateRestoreTest, IsForgottenPastTheDeadlineEvenIfStillMaximized)
{
    EXPECT_EQ(lateRestoreStep(LATE, LATE_MAXIMIZED, /*normal=*/false, 2001), LateRestoreStep::Done);
    EXPECT_EQ(lateRestoreStep(LATE, LATE_MAXIMIZED, /*normal=*/true, 2001), LateRestoreStep::Done);
    EXPECT_EQ(lateRestoreStep(LATE, LATE_MAXIMIZED, /*normal=*/true, 2000), LateRestoreStep::AskAgain);
}

} // namespace
} // namespace Core::WindowGeometry
