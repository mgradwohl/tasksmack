#pragma once

// What the X11 window manager (or XWayland's) says it supports, for Window::maximize() (#1339).

#include <algorithm>
#include <optional>
#include <span>
#include <string>

struct SDL_Window;

namespace Core::X11WindowManager
{

/// Whether an EWMH _NET_SUPPORTED list (the root window property, as atoms) names both
/// _NET_WM_STATE_MAXIMIZED_VERT and _NET_WM_STATE_MAXIMIZED_HORZ: the window manager then maximizes
/// a window itself, to its own work area, when SDL_MaximizeWindow() asks. Atom 0 (None: the atom
/// was never interned, so nothing lists it) never matches.
[[nodiscard]] constexpr bool
supportedListHasMaximize(std::span<const unsigned long> supported, unsigned long maximizedVert, unsigned long maximizedHorz) noexcept
{
    return maximizedVert != 0 && maximizedHorz != 0 && std::ranges::find(supported, maximizedVert) != supported.end() &&
           std::ranges::find(supported, maximizedHorz) != supported.end();
}

/// Whether the window manager of `window`'s X11 display (X11 or XWayland) supports EWMH maximize,
/// read from the root window's _NET_SUPPORTED. False on any other video backend or platform, and
/// when it can't be read (no window manager, no EWMH, libX11 not loaded by SDL). One X server round
/// trip: call it per maximize, never per frame.
[[nodiscard]] bool supportsEwmhMaximize(SDL_Window* window) noexcept;

/// EWMH's way to the window manager's name (#5151), given how to read a window's _NET_SUPPORTING_WM_CHECK and its
/// _NET_WM_NAME: the root's check names a window, which must name itself too, so a stale id (a window manager that
/// exited or was replaced, the id now another client's window or none) is told from the window manager's own. 0 is no
/// window. @p checkWindowOf(window) returns the id the window's check property holds (0 for none); @p nameOf(window)
/// returns its name, or nullopt.
template<typename CheckWindowOf, typename NameOf>
[[nodiscard]] std::optional<std::string> nameFromCheckWindow(unsigned long root, const CheckWindowOf& checkWindowOf, const NameOf& nameOf)
{
    const unsigned long checkWindow = checkWindowOf(root);
    if (checkWindow == 0 || checkWindowOf(checkWindow) != checkWindow)
    {
        return std::nullopt;
    }
    return nameOf(checkWindow);
}

/// The name the X11 window manager of `window`'s display gives itself: _NET_WM_NAME on the window the root's
/// _NET_SUPPORTING_WM_CHECK names ("Weston WM" for WSLg's, #5151). Nullopt on any other video backend or platform, and
/// when it can't be read (no window manager, no EWMH, libX11 not loaded by SDL). Two X server round trips: for tests
/// and diagnostics, never per frame.
[[nodiscard]] std::optional<std::string> windowManagerName(SDL_Window* window);

} // namespace Core::X11WindowManager
