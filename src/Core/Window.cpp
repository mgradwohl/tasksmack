#include "Window.h"

#include "Core/GraphicsHostInfo.h"
#include "Core/GraphicsReset.h"
#include "Core/OpenGLRequirement.h"
#include "Core/ResizePerfOperation.h"
#include "Core/SwapInterval.h"
#include "Core/VideoBackend.h"
#include "Core/WindowConstants.h"
#include "Core/WindowGeometry.h"
#include "Core/WindowVisibility.h"
#include "Core/X11WindowManager.h"

#include <SDL3/SDL.h>
#include <glad/gl.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#ifdef _WIN32
// clang-format off
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <dwmapi.h>   // DwmGetWindowAttribute(DWMWA_CLOAKED) (#3152)
#include <wtsapi32.h> // WTSRegisterSessionNotification() (#3152)
// clang-format on

#include <chrono>
#endif

namespace Core
{

namespace
{
/// How far from 1 a pixel density may be and still mean window units are physical pixels (#1168).
constexpr float PIXEL_DENSITY_EPSILON = 1e-3F;

[[nodiscard]] int clampWindowDimension(const int value) noexcept
{
    return std::clamp(value, WINDOW_MIN_DIMENSION, WINDOW_MAX_DIMENSION);
}

[[nodiscard]] std::string_view glString(GLenum name)
{
    const auto* bytes = glGetString(name);
    if (bytes == nullptr)
    {
        return "<unknown>";
    }

    // OpenGL returns a byte pointer (GLubyte*); treat it as a C-string for logging only.
    const auto* chars = reinterpret_cast<const char*>(bytes);
    return {chars};
}

// GraphicsReset.h keeps these without a loader; they must be the real ones.
static_assert(GL_RESET_STATUS_NO_ERROR == GL_NO_ERROR);
static_assert(GL_RESET_STATUS_GUILTY == GL_GUILTY_CONTEXT_RESET);
static_assert(GL_RESET_STATUS_INNOCENT == GL_INNOCENT_CONTEXT_RESET);
static_assert(GL_RESET_STATUS_UNKNOWN == GL_UNKNOWN_CONTEXT_RESET);
static_assert(GL_LOSE_CONTEXT_ON_RESET_STRATEGY == GL_LOSE_CONTEXT_ON_RESET);
// gladVersionMeetsRequirement() reads GLAD's encoding of the version it loaded.
// NOLINTBEGIN(readability-math-missing-parentheses) - GLAD_MAKE_VERSION's own expansion
static_assert(gladVersionMeetsRequirement(GLAD_MAKE_VERSION(REQUIRED_GL_MAJOR, REQUIRED_GL_MINOR)));
static_assert(!gladVersionMeetsRequirement(GLAD_MAKE_VERSION(REQUIRED_GL_MAJOR, REQUIRED_GL_MINOR - 1)));
// NOLINTEND(readability-math-missing-parentheses)

/// Whether the current context reports a GPU reset through glGetGraphicsResetStatus() (#3484): it
/// was made with GL_LOSE_CONTEXT_ON_RESET, and one of the entry points is loaded. Asked only when
/// the context has robustness, where GL_RESET_NOTIFICATION_STRATEGY is a valid query.
[[nodiscard]] bool currentContextReportsReset() noexcept
{
    const bool hasRobustness = GLAD_GL_KHR_robustness != 0 || GLAD_GL_ARB_robustness != 0;
    if (!hasRobustness || (glGetGraphicsResetStatus == nullptr && glGetGraphicsResetStatusARB == nullptr))
    {
        return false;
    }
    GLint strategy = 0;
    glGetIntegerv(GL_RESET_NOTIFICATION_STRATEGY, &strategy);
    return std::cmp_equal(strategy, GL_LOSE_CONTEXT_ON_RESET_STRATEGY);
}

/// Asks SDL for the next context to report a GPU reset (GL_LOSE_CONTEXT_ON_RESET), as the window's
/// first context and a replacement both are (#3484). A driver without WGL/GLX_ARB_create_context_robustness
/// ignores it.
void requestResetNotification() noexcept
{
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_RESET_NOTIFICATION, SDL_GL_CONTEXT_RESET_LOSE_CONTEXT);
}

/// Whether {a Windows key, the Down arrow} are held right now: the shell's Win+Down (#1279). Never
/// both off Windows, where Win+Down is not a shell gesture.
[[nodiscard]] auto shellRestoreKeysHeld() noexcept -> std::pair<bool, bool>
{
#ifdef _WIN32
    // LCOV_EXCL_START - reads the physical keyboard; tests inject the keys through m_ShellRestoreKeysReader (#2039)
    const auto isKeyHeld = [](int virtualKey)
    {
        // GetAsyncKeyState's most significant bit: the key is down right now.
        constexpr unsigned KEY_DOWN_BIT = 0x8000U;
        return (static_cast<unsigned>(static_cast<unsigned short>(GetAsyncKeyState(virtualKey))) & KEY_DOWN_BIT) != 0U;
    };
    return {isKeyHeld(VK_LWIN) || isKeyHeld(VK_RWIN), isKeyHeld(VK_DOWN)};
    // LCOV_EXCL_STOP
#else
    return {false, false};
#endif
}

/// Every connected display's usable bounds, their SDL ids by index, and which of them is primary.
struct ConnectedDisplays
{
    std::vector<WindowGeometry::Rect> Bounds;
    std::vector<SDL_DisplayID> Ids;
    std::size_t PrimaryIndex = 0;

    /// Index of @p id in Bounds, if it is a connected display with usable bounds.
    [[nodiscard]] auto indexOf(SDL_DisplayID id) const -> std::optional<std::size_t>
    {
        const auto found = std::ranges::find(Ids, id);
        if (id == 0 || found == Ids.end())
        {
            return std::nullopt;
        }
        return static_cast<std::size_t>(std::distance(Ids.begin(), found));
    }
};

[[nodiscard]] auto connectedDisplays() -> ConnectedDisplays
{
    ConnectedDisplays result;
    int displayCount = 0;
    SDL_DisplayID* displayIds = SDL_GetDisplays(&displayCount);
    if (displayIds == nullptr)
    {
        return result;
    }
    const SDL_DisplayID primary = SDL_GetPrimaryDisplay();
    const std::span<const SDL_DisplayID> ids(displayIds, static_cast<std::size_t>(std::max(displayCount, 0)));
    for (const SDL_DisplayID id : ids)
    {
        SDL_Rect bounds{};
        if (!SDL_GetDisplayUsableBounds(id, &bounds) || bounds.w <= 0 || bounds.h <= 0)
        {
            continue;
        }
        if (id == primary)
        {
            result.PrimaryIndex = result.Bounds.size();
        }
        result.Bounds.push_back(WindowGeometry::Rect{.x = bounds.x, .y = bounds.y, .width = bounds.w, .height = bounds.h});
        result.Ids.push_back(id);
    }
    SDL_free(displayIds);
    return result;
}
} // namespace

#ifdef _WIN32
namespace
{
// Set window icon from embedded resource on Windows
// This sets both the small icon (title bar, Alt+Tab) and large icon (taskbar)
[[nodiscard]] auto loadIconFromResource(HINSTANCE instance, int width, int height) -> HANDLE
{
    // LoadImage returns HANDLE; with IMAGE_ICON the returned handle is an icon handle.
    return LoadImageW(instance, MAKEINTRESOURCEW(1), IMAGE_ICON, width, height, LR_DEFAULTCOLOR);
}

// LCOV_EXCL_START - the icon resource is linked into TaskSmack.exe only, never into a test binary (#2039)
void setWindowIcon(HWND hwnd, WPARAM iconType, HANDLE icon)
{
    // Win32 SendMessage takes LPARAM; HICON is pointer-sized and is passed opaquely
    // NOLINT: Required cast for Win32 API - HICON and LPARAM have compatible sizes
    SendMessageW(hwnd, WM_SETICON, iconType,
                 reinterpret_cast<LPARAM>(icon)); // NOLINT(performance-no-ptr-to-int)
}
// LCOV_EXCL_STOP

// Returns the {small, large} icon handles so the caller (Window) can own and eventually
// DestroyIcon() them; LoadImage(..., IMAGE_ICON, ...) without LR_SHARED returns handles
// the caller is responsible for freeing, unlike icons loaded via LoadIcon().
[[nodiscard]] std::pair<HANDLE, HANDLE> setWindowIconFromResource(SDL_Window* window)
{
    // SDL returns HWND as void* per its property API contract; direct cast is required and safe
    HWND hwnd =
        reinterpret_cast<HWND>(SDL_GetPointerProperty(SDL_GetWindowProperties(window), SDL_PROP_WINDOW_WIN32_HWND_POINTER, nullptr));
    if (hwnd == nullptr)
    // LCOV_EXCL_START - SDL gives every window it creates on Windows an HWND (#2039)
    {
        spdlog::warn("Failed to get Win32 window handle for icon");
        return {nullptr, nullptr};
    }
    // LCOV_EXCL_STOP

    // Get the module handle for this executable
    HINSTANCE hInstance = GetModuleHandleW(nullptr);

    // Get icon dimensions from system metrics (with validation)
    const int smallIconWidth = GetSystemMetrics(SM_CXSMICON);
    const int smallIconHeight = GetSystemMetrics(SM_CYSMICON);
    const int largeIconWidth = GetSystemMetrics(SM_CXICON);
    const int largeIconHeight = GetSystemMetrics(SM_CYICON);

    // Validate dimensions (GetSystemMetrics can return 0 on failure)
    if (smallIconWidth <= 0 || smallIconHeight <= 0 || largeIconWidth <= 0 || largeIconHeight <= 0)
    // LCOV_EXCL_START - GetSystemMetrics fails only without a desktop, where no window exists (#2039)
    {
        spdlog::warn("Invalid icon dimensions from GetSystemMetrics (small={}x{}, large={}x{})",
                     smallIconWidth,
                     smallIconHeight,
                     largeIconWidth,
                     largeIconHeight);
        return {nullptr, nullptr};
    }
    // LCOV_EXCL_STOP

    // Load small icon (16x16) for title bar and Alt+Tab
    // MAKEINTRESOURCE(1) refers to IDI_ICON1 (resource ID 1) defined in the .rc file
    HANDLE hIconSmall = loadIconFromResource(hInstance, smallIconWidth, smallIconHeight);

    // Load large icon (32x32 or larger) for taskbar
    HANDLE hIconBig = loadIconFromResource(hInstance, largeIconWidth, largeIconHeight);

    if (hIconSmall != nullptr)
    // LCOV_EXCL_START - the icon resource is linked into TaskSmack.exe only (#2039)
    {
        setWindowIcon(hwnd, ICON_SMALL, hIconSmall);
        spdlog::debug("Set small window icon ({}x{})", smallIconWidth, smallIconHeight);
    }
    // LCOV_EXCL_STOP
    else
    {
        spdlog::warn("Failed to load small icon from resource");
    }

    if (hIconBig != nullptr)
    // LCOV_EXCL_START - the icon resource is linked into TaskSmack.exe only (#2039)
    {
        setWindowIcon(hwnd, ICON_BIG, hIconBig);
        spdlog::debug("Set large window icon ({}x{})", largeIconWidth, largeIconHeight);
    }
    // LCOV_EXCL_STOP
    else
    {
        spdlog::warn("Failed to load large icon from resource");
    }

    return {hIconSmall, hIconBig};
}

// Window properties on the window's HWND: the Window its subclass procedure reports to, the window
// procedure SDL installed, which it passes every message on to (#1279), and the display-state
// notification registerVisibilityNotifications() registered (#3152).
constexpr const wchar_t* WINDOW_PROP = L"TaskSmack.Core.Window";
constexpr const wchar_t* SDL_WINDOW_PROC_PROP = L"TaskSmack.Core.SdlWindowProc";
constexpr const wchar_t* DISPLAY_NOTIFICATION_PROP = L"TaskSmack.Core.DisplayNotification";
// WindowGeometry decodes WM_SYSCOMMAND without <windows.h> (#3161); its values must be Win32's.
static_assert(WindowGeometry::WIN32_SC_MASK == 0xFFF0U);
static_assert(WindowGeometry::WIN32_SC_SIZE == SC_SIZE && WindowGeometry::WIN32_SC_MOVE == SC_MOVE);
static_assert(WindowGeometry::WIN32_SC_MINIMIZE == SC_MINIMIZE && WindowGeometry::WIN32_SC_MAXIMIZE == SC_MAXIMIZE);
static_assert(WindowGeometry::WIN32_SC_CLOSE == SC_CLOSE && WindowGeometry::WIN32_SC_RESTORE == SC_RESTORE);
// So does WindowVisibility, for WM_WTSSESSION_CHANGE and WM_POWERBROADCAST (#3152).
static_assert(WindowVisibility::WIN32_WTS_CONSOLE_CONNECT == WTS_CONSOLE_CONNECT);
static_assert(WindowVisibility::WIN32_WTS_CONSOLE_DISCONNECT == WTS_CONSOLE_DISCONNECT);
static_assert(WindowVisibility::WIN32_WTS_REMOTE_CONNECT == WTS_REMOTE_CONNECT);
static_assert(WindowVisibility::WIN32_WTS_REMOTE_DISCONNECT == WTS_REMOTE_DISCONNECT);
static_assert(WindowVisibility::WIN32_WTS_SESSION_LOCK == WTS_SESSION_LOCK);
static_assert(WindowVisibility::WIN32_WTS_SESSION_UNLOCK == WTS_SESSION_UNLOCK);
static_assert(WindowVisibility::WIN32_PBT_POWERSETTINGCHANGE == PBT_POWERSETTINGCHANGE);
static_assert(WindowVisibility::WIN32_POWER_MONITOR_OFF == PowerMonitorOff);
static_assert(WindowVisibility::WIN32_POWER_MONITOR_ON == PowerMonitorOn);
static_assert(WindowVisibility::WIN32_POWER_MONITOR_DIM == PowerMonitorDim);

// GUID_SESSION_DISPLAY_STATUS (<winnt.h>): whether the display of the window's own session is on.
// Spelled out, as the SDK only declares it without <initguid.h>. Not GUID_CONSOLE_DISPLAY_STATE,
// the physical console's display, which can be off while a remote session shows the window.
constexpr GUID SESSION_DISPLAY_STATUS{
    .Data1 = 0x2b84c20e,
    .Data2 = 0xad23,
    .Data3 = 0x4ddf,
    .Data4 = {0x93, 0xdb, 0x05, 0xff, 0xbd, 0x7e, 0xfc, 0xa5},
};

[[nodiscard]] HWND nativeWindowHandle(SDL_Window* window)
{
    // SDL returns HWND as void* per its property API contract
    return static_cast<HWND>(SDL_GetPointerProperty(SDL_GetWindowProperties(window), SDL_PROP_WINDOW_WIN32_HWND_POINTER, nullptr));
}

// The Window the subclass procedure reports to, or nullptr once ~Window() has unhooked it.
[[nodiscard]] Window* subclassedWindow(HWND hwnd) noexcept
{
    return static_cast<Window*>(GetPropW(hwnd, WINDOW_PROP));
}

// Report a message that changes the window's visibility to it (#3152), after SDL's procedure has
// handled it: a session lock, unlock, disconnect or connect, the session's display turning off or on,
// and an activation or focus change, which re-checks whether DWM has cloaked it.
void reportVisibilityMessage(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) noexcept
{
    Window* const window = subclassedWindow(hwnd);
    if (window == nullptr)
    // LCOV_EXCL_START - only once ~Window() has unhooked a subclass something else keeps calling (#2039)
    {
        return;
    }
    // LCOV_EXCL_STOP
    try
    {
        switch (message)
        {
        case WM_WTSSESSION_CHANGE:
            window->handleSessionChange(WindowVisibility::decodeSessionChange(wParam));
            break;
        case WM_POWERBROADCAST:
            if (wParam == PBT_POWERSETTINGCHANGE && lParam != 0)
            {
                // NOLINTNEXTLINE(performance-no-int-to-ptr) - PBT_POWERSETTINGCHANGE's lParam is a POWERBROADCAST_SETTING*
                const auto* const setting = reinterpret_cast<const POWERBROADCAST_SETTING*>(lParam);
                if (IsEqualGUID(setting->PowerSetting, SESSION_DISPLAY_STATUS) != FALSE)
                {
                    // Data is declared as UCHAR[1]; DataLength says how many bytes it really holds.
                    const std::span<const UCHAR> data(&setting->Data[0], setting->DataLength);
                    window->handleDisplayStateChange(WindowVisibility::decodeDisplayState(std::as_bytes(data)));
                }
            }
            break;
        case WM_ACTIVATE:
        case WM_ACTIVATEAPP:
        case WM_SETFOCUS:
        case WM_KILLFOCUS:
            window->refreshCloaked();
            break;
        default:
            break;
        }
    }
    catch (...) // NOLINT(bugprone-empty-catch) -- intentional: no exception may cross back into the OS
    // LCOV_EXCL_START - a guard; the handlers have no failure a test can force (#2039)
    {}
    // LCOV_EXCL_STOP
}

// The window's subclass procedure. The shell sends the window's commands as WM_SYSCOMMAND, which
// Window::handleShellCommand() may carry out itself on the borderless window: Win+Down's minimize of a
// client-side maximized window restores it instead (#1279), and Restore and Maximize are the
// client-side ones, which the OS doesn't know about (#3161). A command carried out there is dropped;
// everything else goes to SDL's procedure unchanged, and a message that changes the window's
// visibility is then reported to the Window too (#3152), since SDL reports none of them on Windows.
LRESULT CALLBACK windowSubclassProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam)
{
    if (message == WM_SYSCOMMAND)
    {
        if (Window* const window = subclassedWindow(hwnd); window != nullptr && window->isBorderless())
        {
            bool handled = false;
            try
            {
                handled = window->handleShellCommand(WindowGeometry::decodeSystemCommand(wParam));
            }
            catch (...)
            {
                // No exception may cross back into the OS; let the command through instead.
                // LCOV_EXCL_START - a guard; handleShellCommand() has no failure a test can force (#2039)
                handled = false;
            }
            // LCOV_EXCL_STOP
            if (handled)
            {
                return 0;
            }
        }
    }
    // the window procedure is stored as an opaque window property
    const auto sdlWindowProc = reinterpret_cast<WNDPROC>(GetPropW(hwnd, SDL_WINDOW_PROC_PROP));
    if (sdlWindowProc == nullptr)
    // LCOV_EXCL_START - the property is set before this procedure is installed and outlives it (#2039)
    {
        return DefWindowProcW(hwnd, message, wParam, lParam);
    }
    // LCOV_EXCL_STOP
    const LRESULT result = CallWindowProcW(sdlWindowProc, hwnd, message, wParam, lParam);
    reportVisibilityMessage(hwnd, message, wParam, lParam);
    return result;
}

// Replace the window procedure, checked as the Win32 documentation prescribes: SetWindowLongPtr()
// returns 0 both on failure and when the previous value was 0, so the last error tells them apart.
[[nodiscard]] bool replaceWindowProc(HWND hwnd, LONG_PTR windowProc)
{
    SetLastError(0);
    const LONG_PTR previous = SetWindowLongPtrW(hwnd, GWLP_WNDPROC, windowProc);
    return !WindowGeometry::windowLongPtrSetFailed(previous, GetLastError());
}

// Ask Windows for the messages that say the window can't be seen (#3152): the session's lock,
// unlock, disconnect and connect, and its display turning off and on, whose current state Windows
// sends straight away. Only once the subclass procedure is in place to read them.
void registerVisibilityNotifications(HWND hwnd)
{
    if (WTSRegisterSessionNotification(hwnd, NOTIFY_FOR_THIS_SESSION) == FALSE)
    // LCOV_EXCL_START - Windows refusing the process's own window the notification; no test can force it (#2039)
    {
        spdlog::warn("WTSRegisterSessionNotification failed (error {}); a locked session keeps the normal frame rate (#3152)",
                     GetLastError());
    }
    // LCOV_EXCL_STOP
    HPOWERNOTIFY notification = RegisterPowerSettingNotification(hwnd, &SESSION_DISPLAY_STATUS, DEVICE_NOTIFY_WINDOW_HANDLE);
    if (notification == nullptr)
    // LCOV_EXCL_START - as above (#2039)
    {
        spdlog::warn("RegisterPowerSettingNotification failed (error {}); a display that is off keeps the normal frame rate (#3152)",
                     GetLastError());
        return;
    }
    // LCOV_EXCL_STOP
    if (SetPropW(hwnd, DISPLAY_NOTIFICATION_PROP, notification) == 0)
    // LCOV_EXCL_START - Windows refusing a property on the process's own window; no test can force it (#2039)
    {
        // Nowhere to keep it for unhookWindowMessages(): don't leave it registered.
        UnregisterPowerSettingNotification(notification);
    }
    // LCOV_EXCL_STOP
}

// Put windowSubclassProc() in front of SDL's window procedure, then register for the visibility
// notifications it reads. SDL only replaces the procedure of a window it did not create, so the
// subclass stays in place until unhookWindowMessages().
void hookWindowMessages(SDL_Window* sdlWindow, Window* window)
{
    HWND hwnd = nativeWindowHandle(sdlWindow);
    if (hwnd == nullptr)
    // LCOV_EXCL_START - SDL gives every window it creates on Windows an HWND (#2039)
    {
        spdlog::warn("Failed to get Win32 window handle; the shell's window commands and the hidden states are the OS's (#1279, #3152)");
        return;
    }
    // LCOV_EXCL_STOP
    // NOLINTNEXTLINE(performance-no-int-to-ptr) - GWLP_WNDPROC holds the window procedure as LONG_PTR
    auto* const sdlWindowProc = reinterpret_cast<void*>(GetWindowLongPtrW(hwnd, GWLP_WNDPROC));
    // Both properties are in place before the procedure is, so it never runs without them.
    if (sdlWindowProc == nullptr || SetPropW(hwnd, SDL_WINDOW_PROC_PROP, sdlWindowProc) == 0 || SetPropW(hwnd, WINDOW_PROP, window) == 0)
    // LCOV_EXCL_START - Windows refusing a property on the process's own window; no test can force it (#2039)
    {
        spdlog::warn("Failed to subclass the window; the shell's window commands and the hidden states are the OS's (#1279, #3152)");
        RemovePropW(hwnd, SDL_WINDOW_PROC_PROP);
        RemovePropW(hwnd, WINDOW_PROP);
        return;
    }
    // LCOV_EXCL_STOP
    // SetWindowLongPtr takes the window procedure as LONG_PTR
    if (!replaceWindowProc(hwnd, reinterpret_cast<LONG_PTR>(&windowSubclassProc)))
    // LCOV_EXCL_START - Windows refusing SetWindowLongPtr on the process's own window; no test can force it (#2039)
    {
        // SDL's procedure is still in place and nothing reads the properties; don't leave them behind.
        spdlog::warn(
            "Failed to subclass the window (error {}); the shell's window commands and the hidden states are the OS's (#1279, #3152)",
            GetLastError());
        RemovePropW(hwnd, SDL_WINDOW_PROC_PROP);
        RemovePropW(hwnd, WINDOW_PROP);
        return;
    }
    // LCOV_EXCL_STOP
    registerVisibilityNotifications(hwnd);
}

// Undo hookWindowMessages() before SDL destroys the window.
void unhookWindowMessages(SDL_Window* sdlWindow)
{
    HWND hwnd = nativeWindowHandle(sdlWindow);
    if (hwnd == nullptr)
    // LCOV_EXCL_START - SDL gives every window it creates on Windows an HWND (#2039)
    {
        return;
    }
    // LCOV_EXCL_STOP
    // The Window is going away: stop reporting to it, whatever happens below, and end the
    // notifications only its subclass procedure reads.
    if (RemovePropW(hwnd, WINDOW_PROP) != nullptr)
    {
        WTSUnRegisterSessionNotification(hwnd);
    }
    if (HANDLE notification = RemovePropW(hwnd, DISPLAY_NOTIFICATION_PROP); notification != nullptr)
    {
        UnregisterPowerSettingNotification(static_cast<HPOWERNOTIFY>(notification));
    }
    HANDLE sdlWindowProc = GetPropW(hwnd, SDL_WINDOW_PROC_PROP);
    // GWLP_WNDPROC holds the window procedure as LONG_PTR
    if (sdlWindowProc == nullptr || GetWindowLongPtrW(hwnd, GWLP_WNDPROC) != reinterpret_cast<LONG_PTR>(&windowSubclassProc))
    {
        // Not hooked, or something subclassed the window after us and still calls our procedure,
        // which keeps forwarding to SDL's.
        return;
    }
    // SetWindowLongPtr takes the window procedure as LONG_PTR
    if (!replaceWindowProc(hwnd, reinterpret_cast<LONG_PTR>(sdlWindowProc)))
    // LCOV_EXCL_START - Windows refusing SetWindowLongPtr on the process's own window; no test can force it (#2039)
    {
        // Our procedure is still installed and still receives every message SDL_DestroyWindow()
        // sends, so keep the property it forwards them to SDL's procedure through.
        const DWORD error = GetLastError();
        try
        {
            spdlog::warn("Failed to restore SDL's window procedure (error {}); it stays reached through the subclass", error);
        }
        catch (...) // NOLINT(bugprone-empty-catch) -- intentional: called from ~Window(), which must not throw
        {}
        return;
    }
    // LCOV_EXCL_STOP
    RemovePropW(hwnd, SDL_WINDOW_PROC_PROP);
}

// Whether DWM has cloaked the window: on another virtual desktop, or hidden by the shell (#3152).
// False when DWM can't say.
[[nodiscard]] bool isCloakedByDwm(HWND hwnd) noexcept
{
    DWORD cloaked = 0;
    return SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked != 0;
}
} // namespace
#endif

namespace
{
// What Window::setVSync() last set (#3511). UI thread only, like every GL call. Forgotten whenever a
// context is made or destroyed (forgetSwapInterval()), so a new context that gets a destroyed one's
// handle back is never taken for it.
[[nodiscard]] SwapIntervalCache& swapIntervalCache() noexcept
{
    static SwapIntervalCache cache;
    return cache;
}

// Call with every context made, and before every context destroyed (a replacement after a GPU reset,
// #3484, does both).
void forgetSwapInterval() noexcept
{
    swapIntervalCache().invalidate();
}
} // namespace

Window::Window(WindowSpecification spec) : m_Spec(std::move(spec))
{
    spdlog::info("Creating window: {} ({}x{})", m_Spec.Title, m_Spec.Width, m_Spec.Height);

    m_Spec.Width = clampWindowDimension(m_Spec.Width);
    m_Spec.Height = clampWindowDimension(m_Spec.Height);

    // Set OpenGL attributes before creating window
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, REQUIRED_GL_MAJOR);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, REQUIRED_GL_MINOR);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_CORE);
#ifndef NDEBUG
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_FLAGS, SDL_GL_CONTEXT_DEBUG_FLAG);
#endif
    // Explicitly request double buffering. Depth and stencil buffers are not used
    // by the 2-D ImGui render path; requesting 0 bits reduces framebuffer memory
    // and eliminates any driver-side depth/stencil pipeline overhead.
    SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER, 1);
    SDL_GL_SetAttribute(SDL_GL_DEPTH_SIZE, 0);
    SDL_GL_SetAttribute(SDL_GL_STENCIL_SIZE, 0);
    // Report a GPU reset (a Windows TDR) rather than carry on degraded: Application replaces the
    // context when one happens (#3484, Core/GraphicsReset.h).
    requestResetNotification();

    // Create window flags
    SDL_WindowFlags windowFlags = SDL_WINDOW_OPENGL | SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY;
    if (m_Spec.Borderless)
    {
        windowFlags |= SDL_WINDOW_BORDERLESS;
    }
    if (m_Spec.Hidden)
    {
        windowFlags |= SDL_WINDOW_HIDDEN; // shown by showMinimizedWithoutFocus() (#3093 part 2)
    }

    m_Handle = SDL_CreateWindow(m_Spec.Title.c_str(), m_Spec.Width, m_Spec.Height, windowFlags);

    // LCOV_EXCL_START - needs SDL or OpenGL setup to fail, which no test display can be made to do (#3221)
    if (m_Handle == nullptr)
    {
        spdlog::critical("Failed to create SDL window: {}", SDL_GetError());
        throw std::runtime_error("Failed to create SDL window");
    }
    // LCOV_EXCL_STOP

    m_GLContext = SDL_GL_CreateContext(m_Handle);
    // LCOV_EXCL_START - needs SDL or OpenGL setup to fail, which no test display can be made to do (#3221)
    if (m_GLContext == nullptr)
    {
        // A driver that refuses the reset notification still gets a context, one that can't report a reset.
        spdlog::warn("OpenGL context with reset notification failed ({}); trying without", SDL_GetError());
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_RESET_NOTIFICATION, SDL_GL_CONTEXT_RESET_NO_NOTIFICATION);
        m_GLContext = SDL_GL_CreateContext(m_Handle);
    }
    if (m_GLContext == nullptr)
    {
        spdlog::critical("Failed to create OpenGL context: {}", SDL_GetError());
        SDL_DestroyWindow(m_Handle);
        throw std::runtime_error("Failed to create OpenGL context");
    }
    // LCOV_EXCL_STOP

    // LCOV_EXCL_START - needs SDL or OpenGL setup to fail, which no test display can be made to do (#3221)
    if (!SDL_GL_MakeCurrent(m_Handle, m_GLContext))
    {
        spdlog::critical("Failed to make OpenGL context current: {}", SDL_GetError());
        SDL_GL_DestroyContext(m_GLContext);
        SDL_DestroyWindow(m_Handle);
        throw std::runtime_error("Failed to make OpenGL context current");
    }
    // LCOV_EXCL_STOP

    // Load OpenGL functions using GLAD with SDL's GetProcAddress
    // NOLINT justification: SDL_FunctionPointer and GLADloadfunc have compatible signatures;
    // this is the standard pattern for loading OpenGL functions with SDL3
    const int version = gladLoadGL(reinterpret_cast<GLADloadfunc>(SDL_GL_GetProcAddress));
    // LCOV_EXCL_START - needs SDL or OpenGL setup to fail, which no test display can be made to do (#3221)
    if (version == 0)
    {
        spdlog::critical("Failed to initialize GLAD");
        SDL_GL_DestroyContext(m_GLContext);
        SDL_DestroyWindow(m_Handle);
        throw std::runtime_error("Failed to initialize GLAD");
    }
    // LCOV_EXCL_STOP

    m_GLInfo.glVendor = glString(GL_VENDOR);
    m_GLInfo.glRenderer = glString(GL_RENDERER);
    m_GLInfo.glVersion = glString(GL_VERSION);
    spdlog::info("OpenGL Info:");
    spdlog::info("  Vendor: {}", m_GLInfo.glVendor);
    spdlog::info("  Renderer: {}", m_GLInfo.glRenderer);
    spdlog::info("  Version: {}", m_GLInfo.glVersion);
    m_ReportsGraphicsReset = currentContextReportsReset();
    spdlog::info("  Reports a GPU reset: {}", m_ReportsGraphicsReset);

    // SDL can hand back an older context than the one requested (GDI Generic's OpenGL 1.1 on a PC with
    // no GPU driver), and GLAD loads it without complaint: stop here with a message, rather than crash
    // on the first null OpenGL 2.0+ function (#1398).
    // LCOV_EXCL_START - needs a driver without OpenGL 3.3; the decision itself is tested (test_OpenGLRequirement.cpp)
    if (!meetsRequiredGLVersion(GLAD_VERSION_MAJOR(version), GLAD_VERSION_MINOR(version)))
    {
        const std::string message = unsupportedGLVersionMessage(m_GLInfo.glVersion, m_GLInfo.glRenderer, m_GLInfo.glVendor);
        spdlog::critical("{}", message);
        SDL_GL_DestroyContext(m_GLContext);
        SDL_DestroyWindow(m_Handle);
        throw std::runtime_error(message);
    }
    // LCOV_EXCL_STOP

    forgetSwapInterval(); // a new context, whatever its handle
    setVSync(m_Spec.VSync);

#ifdef _WIN32
    // Set window icon from embedded resource (title bar and taskbar). The returned
    // handles are owned by this Window and released in ~Window().
    const auto [iconSmall, iconBig] = setWindowIconFromResource(m_Handle);
    m_IconSmall = iconSmall;
    m_IconBig = iconBig;

    // The custom title bar's maximize is client-side, which the shell does not know about: catch its
    // Win+Down minimize so it restores the window like a native maximized one (#1279), and its
    // Restore and Maximize so they are the client-side ones (#3161). And SDL reports no hidden state
    // but minimized on Windows: catch the messages that say the window can't be seen (#3152).
    hookWindowMessages(m_Handle, this);
#endif
}

Window::~Window()
{
#ifdef _WIN32
    if (m_Handle != nullptr)
    {
        unhookWindowMessages(m_Handle);
    }
    if (m_IconSmall != nullptr)
    // LCOV_EXCL_START - the icon resource is linked into TaskSmack.exe only, so no test window has icons (#2039)
    {
        // HANDLE and HICON are both opaque Win32 handle types
        DestroyIcon(reinterpret_cast<HICON>(m_IconSmall));
        m_IconSmall = nullptr;
    }
    // LCOV_EXCL_STOP
    if (m_IconBig != nullptr)
    // LCOV_EXCL_START - the icon resource is linked into TaskSmack.exe only, so no test window has icons (#2039)
    {
        // HANDLE and HICON are both opaque Win32 handle types
        DestroyIcon(reinterpret_cast<HICON>(m_IconBig));
        m_IconBig = nullptr;
    }
    // LCOV_EXCL_STOP
#endif

    if (m_GLContext != nullptr)
    {
        forgetSwapInterval(); // its handle may come back for the next context
        SDL_GL_DestroyContext(m_GLContext);
        m_GLContext = nullptr;
    }

    if (m_Handle != nullptr)
    {
        // X11 (#2054): an event SDL queues while SDL_WaitEventTimeout() is dispatching wakes that wait
        // with an XSendEvent() to this window on SDL's second X connection. The server may take this
        // connection's XDestroyWindow() first, and the late send then fails with BadWindow. SDL sets
        // no error handler there, so Xlib's default one exits the process when SDL_Quit() closes that
        // connection. A round trip here gives the server time to take the queued send first.
        if (VideoBackend::isX11() || VideoBackend::isXWaylandFallback())
        {
            static_cast<void>(SDL_SyncWindow(m_Handle));
        }
        SDL_DestroyWindow(m_Handle);
        m_Handle = nullptr;
    }
}

void Window::swapBuffers() const
{
    SDL_GL_SwapWindow(m_Handle);
}

std::uint32_t Window::graphicsResetStatus() const noexcept
{
    if (!m_ReportsGraphicsReset)
    {
        return GL_RESET_STATUS_NO_ERROR;
    }
    // LCOV_EXCL_START - a GPU reset can't be made to happen in a test; GraphicsResetMonitor's handling of one is tested
    if (glGetGraphicsResetStatus != nullptr)
    {
        return glGetGraphicsResetStatus();
    }
    return glGetGraphicsResetStatusARB();
    // LCOV_EXCL_STOP
}

bool Window::recreateGLContext()
{
    // The new context first, so a failure leaves the old one (lost, but still a context) in place.
    requestResetNotification();
    SDL_GLContext replacement = SDL_GL_CreateContext(m_Handle);
    if (replacement == nullptr)
    // LCOV_EXCL_START - needs a driver that refuses a second context, which no test display does (#4355)
    {
        spdlog::error("Replacing the OpenGL context after a GPU reset failed: {}", SDL_GetError());
        static_cast<void>(SDL_GL_MakeCurrent(m_Handle, m_GLContext));
        return false;
    }
    // LCOV_EXCL_STOP
    // SDL_GL_CreateContext() made the replacement current.
    SDL_GL_DestroyContext(m_GLContext);
    m_GLContext = replacement;
    // What the destroyed context reported is no longer true of anything (#3796): until the replacement is
    // current and loaded, graphicsResetStatus() makes no GL call. Set again below once it is.
    m_ReportsGraphicsReset = false;
    // The swap interval belongs to the context: the restore's setVSync() sets it on the new one (#3511).
    forgetSwapInterval();
    if (!SDL_GL_MakeCurrent(m_Handle, m_GLContext))
    // LCOV_EXCL_START - needs a driver that refuses to make its own new context current (#4355)
    {
        spdlog::error("Making the replacement OpenGL context current failed: {}", SDL_GetError());
        return false;
    }
    // LCOV_EXCL_STOP
    // The same pixel format and driver, but the entry points are reloaded for the new context.
    const int version = gladLoadGL(reinterpret_cast<GLADloadfunc>(SDL_GL_GetProcAddress));
    // The constructor's check too: loading can succeed on a context older than the renderer needs.
    if (!gladVersionMeetsRequirement(version))
    // LCOV_EXCL_START - needs a driver that gives an older context the second time; the check is tested (test_OpenGLRequirement.cpp)
    {
        spdlog::error("The replacement OpenGL context can't be used: {}",
                      version == 0 ? std::string("loading OpenGL failed")
                                   : unsupportedGLVersionMessage(glString(GL_VERSION), glString(GL_RENDERER), glString(GL_VENDOR)));
        return false;
    }
    // LCOV_EXCL_STOP
    m_ReportsGraphicsReset = currentContextReportsReset();
    spdlog::info(
        "Replaced the OpenGL context after a GPU reset ({}); reports a GPU reset: {}", glString(GL_VERSION), m_ReportsGraphicsReset);
    return true;
}

void Window::setVSync(bool enabled)
{
    // Prefer adaptive vsync: it presents a late frame at once instead of stalling to the next vblank.
    // A driver without GLX_EXT_swap_control_tear / WGL_EXT_swap_control_tear refuses it, and regular
    // vsync is used. The cache asks the driver only for a change, and asks for adaptive vsync once per
    // context (#3511): the resize interactions turn vsync off and on again (Application::run()).
    // Per context, and forgotten when one is made or destroyed (forgetSwapInterval()).
    const SwapIntervalCache::Outcome outcome = swapIntervalCache().apply(
        enabled,
        SDL_GL_GetCurrentContext(),
        [](const int interval)
        {
            return traceResizePerfSDL(
                ResizePerfOperation::SwapInterval, interval, 0, [interval] { return SDL_GL_SetSwapInterval(interval); });
        });
    if (outcome.calls == 0)
    {
        recordResizePerfSkipped(ResizePerfOperation::SwapInterval);
    }
    if (outcome.adaptiveRefused)
    {
        spdlog::info("Adaptive vsync isn't supported by this OpenGL context ({}); using regular vsync", SDL_GetError());
    }
    // Not a warning, and once per context: a context without swap control (the headless test displays)
    // refuses every request, and before #3511 that was silent. The resize trace counts each failure.
    if (outcome.firstRefusal)
    {
        spdlog::info("This OpenGL context doesn't let the swap interval change ({}); vsync stays as the driver set it", SDL_GetError());
    }
}

bool Window::shouldClose() const noexcept
{
    return m_ShouldClose;
}

void Window::requestClose() noexcept
{
    m_ShouldClose = true;
}

void Window::setTitle(const std::string& title)
{
    m_Spec.Title = title;
    if (m_Handle != nullptr && !SDL_SetWindowTitle(m_Handle, title.c_str()))
    {
        spdlog::warn("Window: could not set the title: {}", SDL_GetError());
    }
}

void Window::clearCloseRequest() noexcept
{
    m_ShouldClose = false;
}

void Window::setPosition(int x, int y)
{
    // LCOV_EXCL_START - m_Handle is never null: the constructor throws without it, only the destructor clears it (#3221)
    if (m_Handle == nullptr)
    {
        return;
    }
    // LCOV_EXCL_STOP
    m_LateRestore.reset(); // a drag from maximized moves the window itself: never pulled back (#5215)
    // Asynchronous: the custom title bar calls this on every drag and left/top-resize step, so it
    // must not wait for the window manager. applySavedGeometry() syncs once where it needs to.
    SDL_SetWindowPosition(m_Handle, x, y);
}

auto Window::getPosition() const -> std::pair<int, int>
{
    // LCOV_EXCL_START - m_Handle is never null: the constructor throws without it, only the destructor clears it (#3221)
    if (m_Handle == nullptr)
    {
        return {0, 0};
    }
    // LCOV_EXCL_STOP

    int x = 0;
    int y = 0;
    SDL_GetWindowPosition(m_Handle, &x, &y);
    return {x, y};
}

bool Window::supportsPositioning() noexcept
{
    // Routed through VideoBackend rather than querying SDL_GetCurrentVideoDriver() directly here,
    // per AGENTS.md's rule that backend decisions go through the cached VideoBackend abstraction.
    // Safe: every caller runs after Application's constructor, which calls VideoBackend::initialize()
    // right after SDL_Init.
    //
    // driverName().empty() is the "SDL_GetCurrentVideoDriver() returned nullptr" case
    // (VideoBackend::detectBackend() maps that to Backend::Unknown, same as any unrecognized
    // driver name) -- explicitly treated as unsupported here, matching the pre-VideoBackend
    // behavior, since applying a persisted window position with no confirmed driver is unsafe.
    return !VideoBackend::driverName().empty() && !VideoBackend::isWayland();
}

void Window::setSize(int width, int height)
{
    // LCOV_EXCL_START - m_Handle is never null: the constructor throws without it, only the destructor clears it (#3221)
    if (m_Handle == nullptr)
    {
        return;
    }
    // LCOV_EXCL_STOP
    m_LateRestore.reset(); // the app sizes the window itself: never pulled back (#5215)

    const int clampedWidth = clampWindowDimension(width);
    const int clampedHeight = clampWindowDimension(height);
    traceResizePerfSDL(ResizePerfOperation::WindowSize,
                       clampedWidth,
                       clampedHeight,
                       [&] { return SDL_SetWindowSize(m_Handle, clampedWidth, clampedHeight); });
    // Block until the OS has applied the resize so that subsequent SDL_GetWindowSize
    // calls return the new dimensions immediately. On asynchronous windowing systems
    // (X11, Wayland) this pumps X11 events internally and waits for the ConfigureNotify.
    // NOTE: Do not call setSize() from the render loop or from any hot path — this call
    // can block for the duration of a window-manager animation on async platforms.
    traceResizePerfSDL(ResizePerfOperation::WindowSync, clampedWidth, clampedHeight, [&] { return SDL_SyncWindow(m_Handle); });
    m_Spec.Width = clampedWidth;
    m_Spec.Height = clampedHeight;
}

bool Window::setMinimumSize(int width, int height, WindowGeometry::MinimumSizeChange change)
{
    // LCOV_EXCL_START - m_Handle is never null: the constructor throws without it, only the destructor clears it (#3221)
    if (m_Handle == nullptr)
    {
        return false;
    }
    // LCOV_EXCL_STOP

    m_WantedMinimum = {width, height};
    if (change == WindowGeometry::MinimumSizeChange::AllowGrow)
    {
        return applyMinimumSize(m_WantedMinimum);
    }
    // A minimum the content on show moved (a tab measured on its first showing) must not resize the
    // window, as SDL_SetWindowMinimumSize() would grow it (#1945). A side the window is smaller than
    // keeps the window's size instead, until the user makes it that big (handleGeometryChanged()).
    const std::pair<int, int> normalSize =
        getNormalGeometry()
            .transform([](const WindowGeometry::Rect& rect) { return std::pair{rect.width, rect.height}; })
            .value_or(std::pair{0, 0});
    return applyMinimumSize(WindowGeometry::minimumKeepingSize(m_WantedMinimum, normalSize, m_WantedMinimum));
}

bool Window::applyMinimumSize(std::pair<int, int> minimum)
{
    const auto [width, height] = minimum;
    const std::pair<int, int> current = getSize();
    if (!SDL_SetWindowMinimumSize(m_Handle, width, height))
    {
        spdlog::warn("SDL_SetWindowMinimumSize({}, {}) failed: {}", width, height, SDL_GetError());
        return false;
    }
    m_AppliedMinimum = std::move(minimum);
    // SDL_SetWindowMinimumSize() has just resized the window to SDL's saved floating size, which
    // native Wayland leaves stale while the compositor tiles the window (#1777); put the size the
    // compositor gave back. X11 and Windows refresh the floating size on every configure, so there it
    // already is the current size.
    if (VideoBackend::isWayland())
    {
        const bool maximizedOrFullscreen = (SDL_GetWindowFlags(m_Handle) & (SDL_WINDOW_MAXIMIZED | SDL_WINDOW_FULLSCREEN)) != 0;
        if (const auto keep = WindowGeometry::sizeAfterMinimumChange(current, width, height, maximizedOrFullscreen); keep.has_value())
        {
            SDL_SetWindowSize(m_Handle, keep->first, keep->second);
        }
    }
    return true;
}

auto Window::getSize() const noexcept -> std::pair<int, int>
{
    // LCOV_EXCL_START - m_Handle is never null: the constructor throws without it, only the destructor clears it (#3221)
    if (m_Handle == nullptr)
    {
        return {m_Spec.Width, m_Spec.Height};
    }
    // LCOV_EXCL_STOP

    int width = 0;
    int height = 0;
    SDL_GetWindowSize(m_Handle, &width, &height);
    return {width, height};
}

int Window::getWidth() const noexcept
{
    return getSize().first;
}

int Window::getHeight() const noexcept
{
    return getSize().second;
}

auto Window::getSizeInPixels() const noexcept -> std::pair<int, int>
{
    // LCOV_EXCL_START - m_Handle is never null: the constructor throws without it, only the destructor clears it (#3221)
    if (m_Handle == nullptr)
    {
        return {m_Spec.Width, m_Spec.Height};
    }
    // LCOV_EXCL_STOP

    int pixelW = 0;
    int pixelH = 0;
    SDL_GetWindowSizeInPixels(m_Handle, &pixelW, &pixelH);
    return {pixelW, pixelH};
}

auto Window::getNormalGeometry() const -> std::optional<WindowGeometry::Rect>
{
    // Closed while the window manager still holds a restored window maximized (#5215): the rectangle the restore asked
    // for, not the maximized one (#1121).
    if (m_LateRestore.has_value() && lateRestoreHeld())
    {
        return m_LateRestore->target;
    }
    return WindowGeometry::selectNormalGeometry(isMaximized(), liveRect(), m_Geometry.restoreTarget());
}

auto Window::getNormalGeometryScale() const -> float
{
    return WindowGeometry::selectNormalGeometryScale(
        isMaximized(), m_Geometry.restoreTarget().has_value(), m_Geometry.restoreScale(), getUnitScale());
}

auto Window::liveRect() const -> WindowGeometry::Rect
{
    const auto [x, y] = getPosition();
    const auto [width, height] = getSize();
    return WindowGeometry::Rect{.x = x, .y = y, .width = width, .height = height};
}

bool Window::isNormalNow() const
{
    // LCOV_EXCL_START - m_Handle is never null: the constructor throws without it, only the destructor clears it (#3221)
    if (m_Handle == nullptr)
    {
        return false;
    }
    // LCOV_EXCL_STOP
    // SDL_WINDOW_MAXIMIZED as well as isMaximized(): on a client-side backend isMaximized() reads only
    // the tracker, which has not yet heard of a window-manager maximize while its resize events are
    // being drained.
    constexpr SDL_WindowFlags NOT_NORMAL = SDL_WINDOW_MAXIMIZED | SDL_WINDOW_MINIMIZED | SDL_WINDOW_FULLSCREEN;
    return !isMaximized() && (SDL_GetWindowFlags(m_Handle) & NOT_NORMAL) == 0;
}

bool Window::lateRestoreHeld() const
{
    return m_LateRestore.has_value() && (SDL_GetWindowFlags(m_Handle) & SDL_WINDOW_MAXIMIZED) != 0;
}

void Window::followLateRestore()
{
    if (!m_LateRestore.has_value())
    {
        return;
    }
    switch (WindowGeometry::lateRestoreStep(*m_LateRestore, liveRect(), isNormalNow(), SDL_GetTicks()))
    {
    case WindowGeometry::LateRestoreStep::Wait:
        return;
    case WindowGeometry::LateRestoreStep::Done:
        m_LateRestore.reset();
        return;
    case WindowGeometry::LateRestoreStep::AskAgain:
    {
        --m_LateRestore->attemptsLeft;
        const WindowGeometry::Rect& target = m_LateRestore->target;
        spdlog::debug("Window::followLateRestore: the window manager let go elsewhere; asking for ({}, {}) {}x{} again (#5215)",
                      target.x,
                      target.y,
                      target.width,
                      target.height);
        // Not waited for: this runs from the event loop.
        SDL_SetWindowPosition(m_Handle, target.x, target.y);
        SDL_SetWindowSize(m_Handle, target.width, target.height);
        return;
    }
    }
}

void Window::handleGeometryChanged()
{
    // LCOV_EXCL_START - m_Handle is never null: the constructor throws without it, only the destructor clears it (#3221)
    if (m_Handle == nullptr)
    {
        return;
    }
    // LCOV_EXCL_STOP
    const bool normalNow = isNormalNow();
    m_Geometry.observe(liveRect(), getUnitScale(), normalNow);
    followLateRestore();

    // A side held below the wanted minimum (setMinimumSize(), #1945) takes it once the window has been
    // made that big, and never holds the window bigger than it was resized to. Only from a normal
    // window's own size: a maximized one's normal size has not changed, a minimized one's is not real.
    if (normalNow && m_AppliedMinimum != m_WantedMinimum)
    {
        const auto [width, height] = getSize();
        if (const std::pair<int, int> next = WindowGeometry::minimumKeepingSize(m_WantedMinimum, {width, height}, m_AppliedMinimum);
            next != m_AppliedMinimum)
        {
            static_cast<void>(applyMinimumSize(next));
        }
    }
}

void Window::applySavedGeometry(std::optional<std::pair<int, int>> position, bool maximized, std::optional<float> savedScale)
{
    // LCOV_EXCL_START - m_Handle is never null: the constructor throws without it, only the destructor clears it (#3221)
    if (m_Handle == nullptr)
    {
        return;
    }
    // LCOV_EXCL_STOP

    // Usable bounds of every connected display, and which of them is primary.
    const ConnectedDisplays connected = connectedDisplays();
    const std::vector<WindowGeometry::Rect>& displays = connected.Bounds;
    const std::vector<SDL_DisplayID>& displayIdsByIndex = connected.Ids;
    const std::size_t primaryIndex = connected.PrimaryIndex;
    if (displays.empty())
    {
        spdlog::warn("Window::applySavedGeometry: no display bounds available ({}); applying saved geometry unchecked", SDL_GetError());
    }

    const auto [width, height] = getSize();
    const bool canPosition = supportsPositioning() && position.has_value();
    WindowGeometry::Rect saved{.x = 0, .y = 0, .width = width, .height = height};
    if (canPosition)
    {
        saved.x = position->first;
        saved.y = position->second;
    }
    else
    {
        // No position to restore (or none can be applied, as on native Wayland): only the size is
        // checked, against the display the window was created on.
        const auto [currentX, currentY] = getPosition();
        saved.x = currentX;
        saved.y = currentY;
    }

    // Convert the saved size to the scale of the display the window opens on, so it keeps its
    // apparent size when that display (or its scale) differs from the one it was saved on (#1168).
    if (savedScale.has_value())
    {
        float targetScale = getUnitScale();
        // Where window units are physical pixels (Windows, X11: pixel density 1), a display's unit
        // scale is its content scale, which can be read before the window is moved there. Elsewhere
        // window units are logical and the window's own scale is the one to keep.
        const float pixelDensity = SDL_GetWindowPixelDensity(m_Handle);
        const auto target = WindowGeometry::targetDisplayIndex(saved, displays, primaryIndex, WindowGeometry::MIN_VISIBLE_EXTENT);
        if (canPosition && target.has_value() && std::abs(pixelDensity - 1.0F) < PIXEL_DENSITY_EPSILON)
        {
            const float contentScale = SDL_GetDisplayContentScale(displayIdsByIndex[*target]);
            if (WindowGeometry::isUsableWindowScale(contentScale))
            {
                targetScale = contentScale;
            }
        }
        const auto [scaledWidth, scaledHeight] = WindowGeometry::rescaleWindowSize(saved.width, saved.height, savedScale, targetScale);
        if (scaledWidth != saved.width || scaledHeight != saved.height)
        {
            spdlog::info("Window::applySavedGeometry: saved size {}x{} at scale {:.2f} is {}x{} at scale {:.2f}",
                         saved.width,
                         saved.height,
                         *savedScale,
                         scaledWidth,
                         scaledHeight,
                         targetScale);
        }
        saved.width = scaledWidth;
        saved.height = scaledHeight;
    }

    const WindowGeometry::Rect fitted =
        WindowGeometry::fitRectToDisplays(saved, displays, primaryIndex, WindowGeometry::MIN_VISIBLE_EXTENT);
    if (fitted.width != saved.width || fitted.height != saved.height)
    {
        spdlog::info("Window::applySavedGeometry: saved size {}x{} shrunk to {}x{} to fit the display",
                     saved.width,
                     saved.height,
                     fitted.width,
                     fitted.height);
    }
    if (fitted.width != width || fitted.height != height)
    {
        setSize(fitted.width, fitted.height);
    }
    if (canPosition)
    {
        if (fitted.x != saved.x || fitted.y != saved.y)
        {
            spdlog::info("Window::applySavedGeometry: saved position ({}, {}) is not on a connected display; moved to ({}, {})",
                         saved.x,
                         saved.y,
                         fitted.x,
                         fitted.y);
        }
        setPosition(fitted.x, fitted.y);
    }
    else if (supportsPositioning())
    {
        // No saved position: the window is where the system placed it at its created size, centred
        // for a first launch. Shrunk to fit, it is moved wholly inside the display's usable bounds, so
        // it opens neither partly off a display smaller than the default nor under the taskbar (#2735).
        if (const auto target = WindowGeometry::targetDisplayIndex(fitted, displays, primaryIndex, WindowGeometry::MIN_VISIBLE_EXTENT);
            target.has_value())
        {
            const WindowGeometry::Rect inside = WindowGeometry::moveInside(fitted, displays[*target]);
            if (inside.width != fitted.width || inside.height != fitted.height)
            {
                setSize(inside.width, inside.height);
            }
            if (inside.x != saved.x || inside.y != saved.y) // saved holds where the window is now
            {
                spdlog::info("Window::applySavedGeometry: moved from ({}, {}) to ({}, {}) to lie on the display",
                             saved.x,
                             saved.y,
                             inside.x,
                             inside.y);
                setPosition(inside.x, inside.y);
            }
        }
    }

    // The normal geometry a later maximize from outside the app restores to, until the window is
    // moved or resized (#1250).
    handleGeometryChanged();

    if (maximized)
    {
        // On asynchronous windowing systems (X11) a move or resize is only a request until the
        // window manager answers, and SDL_GetWindowPosition keeps returning the old position until
        // then. maximize() records the current rectangle as the restore target, so wait for the
        // normal rectangle to land first (#1121). Once, at startup -- never on a hot path.
        SDL_SyncWindow(m_Handle);
        maximize();
    }
}

auto Window::getUnitScale() const noexcept -> float
{
    // Unknown while minimized: the window has no real size then, and its pixel density gave a scale
    // about 5x the display's on Windows (#3150), which an exit while minimized would have saved with
    // the window size and shrunk the next launch's window by.
    if (m_Handle == nullptr || isMinimized())
    {
        return 0.0F;
    }
    const float scale = WindowGeometry::windowUnitScale(SDL_GetWindowDisplayScale(m_Handle), SDL_GetWindowPixelDensity(m_Handle));
    return WindowGeometry::isUsableWindowScale(scale) ? scale : 0.0F;
}

auto Window::getDisplayId() const noexcept -> SDL_DisplayID
{
    return m_Handle != nullptr ? SDL_GetDisplayForWindow(m_Handle) : 0;
}

auto Window::getUsableDisplaySize() const -> std::optional<std::pair<int, int>>
{
    const SDL_DisplayID displayID = getDisplayId();
    SDL_Rect usableBounds{};
    if (displayID == 0 || !SDL_GetDisplayUsableBounds(displayID, &usableBounds) || usableBounds.w <= 0 || usableBounds.h <= 0)
    {
        return std::nullopt;
    }
    return std::pair{usableBounds.w, usableBounds.h};
}

bool Window::isMaximized() const
{
    // LCOV_EXCL_START - m_Handle is never null: the constructor throws without it, only the destructor clears it (#3221)
    if (m_Handle == nullptr)
    {
        return false;
    }
    // LCOV_EXCL_STOP

    // For borderless windows, Windows (and X11/XWayland without EWMH maximize, #1339) fake maximize
    // by resizing to the usable display bounds, so SDL_WINDOW_MAXIMIZED never gets set there and our
    // tracked state is the only source of truth; on X11 the tracker also knows a window-manager
    // maximize (System, #1250). Native Wayland is different: maximize()/restore() delegate to
    // the compositor via SDL_MaximizeWindow()/SDL_RestoreWindow(), so SDL_WINDOW_MAXIMIZED is a
    // real, live signal there -- querying it instead of the cached bool keeps this correct when
    // the compositor changes maximize state outside the app (tiling shortcut, etc.), which the
    // cached bool alone can't observe.
    if ((SDL_GetWindowFlags(m_Handle) & SDL_WINDOW_BORDERLESS) != 0)
    {
        if (!VideoBackend::supportsClientSideMaximize())
        {
            return (SDL_GetWindowFlags(m_Handle) & SDL_WINDOW_MAXIMIZED) != 0;
        }
        // A restore the window manager hasn't answered yet (#5215) leaves the window maximized until it does.
        return m_Geometry.isMaximized() || lateRestoreHeld();
    }

    return (SDL_GetWindowFlags(m_Handle) & SDL_WINDOW_MAXIMIZED) != 0;
}

void Window::maximize()
{
    // LCOV_EXCL_START - m_Handle is never null: the constructor throws without it, only the destructor clears it (#3221)
    if (m_Handle == nullptr)
    {
        return;
    }
    // LCOV_EXCL_STOP
    m_LateRestore.reset(); // maximized again: nothing to restore to any more (#5215)

    // The rectangle being left, taken before anything moves the window. It becomes the restore
    // target only when the window is normal right now: a second maximize() must not replace the
    // normal rectangle with the maximized one (NormalGeometryTracker::maximizing()). isNormalNow()
    // also reads SDL's live flags: on a client-side backend isMaximized() reads only the tracker,
    // which hasn't yet heard of a window-manager maximize whose event is still queued, and the live
    // rectangle would then be the maximized one.
    const WindowGeometry::Rect live = liveRect();
    const float liveScale = getUnitScale();
    const bool normalNow = isNormalNow();

    // For borderless windows, use backend-gated behavior (WindowGeometry::chooseBorderlessMaximize()).
    // On native Wayland, and on X11/XWayland under a window manager with EWMH maximize, the
    // compositor or window manager sizes the window to its own work area (#1339). Otherwise (Windows,
    // an X11 window manager without it) use manual client-side positioning.
    if ((SDL_GetWindowFlags(m_Handle) & SDL_WINDOW_BORDERLESS) != 0)
    {
        const bool clientSideBackend = VideoBackend::supportsClientSideMaximize();
        const bool x11Backend = VideoBackend::isX11() || VideoBackend::isXWaylandFallback();
        // Only asked on X11/XWayland: one X server round trip, once per maximize.
        const bool ewmhMaximize = clientSideBackend && x11Backend && X11WindowManager::supportsEwmhMaximize(m_Handle);
        if (WindowGeometry::chooseBorderlessMaximize(clientSideBackend, x11Backend, ewmhMaximize) ==
            WindowGeometry::BorderlessMaximize::WindowManager)
        {
            if (!clientSideBackend)
            {
                // Native Wayland: use compositor-managed maximize via SDL_MaximizeWindow
                // This avoids the unreliability of client-side usable-bounds queries on Wayland.
                spdlog::debug("Window::maximize: Native Wayland detected; using compositor-managed maximize");
                SDL_MaximizeWindow(m_Handle);
                m_Geometry.maximizing(live, liveScale, normalNow, WindowGeometry::MaximizeState::System);
                return;
            }
            // X11/XWayland: the window manager's work area, not SDL_GetDisplayUsableBounds(), which is
            // the whole display on a server without _NET_WORKAREA (WSLg). Tracked as a System
            // maximize like one from the window manager's own shortcut (#1250): restore() returns to
            // the rectangle recorded here, and a window-manager restore ends it.
            if (SDL_MaximizeWindow(m_Handle))
            {
                spdlog::debug("Window::maximize: X11 window manager supports EWMH maximize; letting it size the window");
                m_Geometry.maximizing(live, liveScale, normalNow, WindowGeometry::MaximizeState::System);
                return;
            }
            spdlog::warn("Window::maximize: SDL_MaximizeWindow failed ({}); maximizing client-side", SDL_GetError());
        }

        // Windows, or X11 without EWMH maximize: client-side maximize with manual positioning

        const SDL_DisplayID displayID = SDL_GetDisplayForWindow(m_Handle);
        if (displayID != 0)
        {
            SDL_Rect usableBounds{};
            const bool haveBounds = m_UsableBoundsReader != nullptr ? m_UsableBoundsReader(displayID, &usableBounds)
                                                                    : SDL_GetDisplayUsableBounds(displayID, &usableBounds);
            if (haveBounds)
            {
                // Position window at the usable area origin
                SDL_SetWindowPosition(m_Handle, usableBounds.x, usableBounds.y);
                // Size window to fill the usable area
                SDL_SetWindowSize(m_Handle, usableBounds.w, usableBounds.h);
                m_Geometry.maximizing(live, liveScale, normalNow, WindowGeometry::MaximizeState::ClientSide);
                return;
            }
            // If SDL_GetDisplayUsableBounds fails, fall through to SDL_MaximizeWindow
            spdlog::warn("Failed to get display usable bounds for borderless maximize");
        }
    }

    // Fall back to SDL's built-in maximize for non-borderless windows or on error. Tracked as a
    // System maximize: for a borderless window on a client-side-maximize backend that got here (the
    // display bounds were unavailable) isMaximized() reads only the tracker, which must therefore
    // know, or getNormalGeometry() would save this maximized rectangle as the normal one (#1121).
    if (SDL_MaximizeWindow(m_Handle))
    {
        m_Geometry.maximizing(live, liveScale, normalNow, WindowGeometry::MaximizeState::System);
    }
}

bool Window::adoptSystemMaximize()
{
    // LCOV_EXCL_START - m_Handle is never null: the constructor throws without it, only the destructor clears it (#3221)
    if (m_Handle == nullptr)
    {
        return false;
    }
    // LCOV_EXCL_STOP

    // Read the live flags, not the event: a queued MAXIMIZED can be handled after a later OS restore
    // or minimize, which adopting it would undo (#1208).
    const SDL_WindowFlags flags = SDL_GetWindowFlags(m_Handle);
    const bool borderless = (flags & SDL_WINDOW_BORDERLESS) != 0;
    const bool stillMaximized = (flags & SDL_WINDOW_MAXIMIZED) != 0;
    const bool minimized = (flags & SDL_WINDOW_MINIMIZED) != 0;
    const bool clientSideBackend = VideoBackend::supportsClientSideMaximize();
    SDL_Rect usableBounds{};
    const SDL_DisplayID displayID = SDL_GetDisplayForWindow(m_Handle);
    const bool usableBoundsKnown = displayID != 0 && SDL_GetDisplayUsableBounds(displayID, &usableBounds);
    if (!WindowGeometry::shouldAdoptSystemMaximize(borderless, clientSideBackend, usableBoundsKnown, stillMaximized, minimized))
    {
        return false;
    }

    // Undo the OS maximize first, so the window is back at its normal rectangle: that is what
    // maximize() records as the restore target (when not already maximized client-side), and it
    // clears the OS's maximized state so a later restore() or SDL_SetWindowSize() is not fighting
    // it. Waiting for the restore keeps the recorded rectangle the real one on asynchronous
    // windowing systems. Once per OS maximize, never per frame.
    spdlog::debug("Window::adoptSystemMaximize: replacing an OS maximize with the client-side one (#1208)");
    SDL_RestoreWindow(m_Handle);
    SDL_SyncWindow(m_Handle);
    maximize();
    return true;
}

void Window::handleSystemMaximized(bool adopt)
{
    if (m_Handle == nullptr || (adopt && adoptSystemMaximize()))
    {
        return;
    }
    // Not replaced by a client-side maximize (Linux, where the window manager or compositor sizes the
    // window itself; a framed window; or adoption not possible): keep the OS maximize as it is, but
    // know about it, so isMaximized() reports it and getNormalGeometry() returns the last normal
    // geometry rather than the maximized one (#1250). The live flags, not the event, decide.
    const SDL_WindowFlags flags = SDL_GetWindowFlags(m_Handle);
    m_Geometry.systemMaximized((flags & SDL_WINDOW_MAXIMIZED) != 0, (flags & SDL_WINDOW_MINIMIZED) != 0);
}

void Window::handleSystemRestored()
{
    // LCOV_EXCL_START - m_Handle is never null: the constructor throws without it, only the destructor clears it (#3221)
    if (m_Handle == nullptr)
    {
        return;
    }
    // LCOV_EXCL_STOP
    const SDL_WindowFlags flags = SDL_GetWindowFlags(m_Handle);
    m_Geometry.systemRestored((flags & SDL_WINDOW_MAXIMIZED) != 0, (flags & SDL_WINDOW_MINIMIZED) != 0);
    followLateRestore();
}

bool Window::restoreForShellMinimize()
{
    // LCOV_EXCL_START - m_Handle is never null: the constructor throws without it, only the destructor clears it (#3221)
    if (m_Handle == nullptr)
    {
        return false;
    }
    // LCOV_EXCL_STOP
    const auto [winKeyDown, downKeyDown] = m_ShellRestoreKeysReader != nullptr ? m_ShellRestoreKeysReader() : shellRestoreKeysHeld();
    if (!WindowGeometry::shellMinimizeRestores(m_Geometry.state(), winKeyDown, downKeyDown))
    {
        return false;
    }
    spdlog::debug("Window::restoreForShellMinimize: Win+Down on the client-side maximized window; restoring it (#1279)");
    if (isMinimized())
    {
        // The minimize happened without passing through WM_SYSCOMMAND: bring the window back first,
        // still maximized client-side, then restore it to its normal rectangle.
        SDL_RestoreWindow(m_Handle);
    }
    restore();
    return true;
}

#ifdef _WIN32
bool Window::handleShellCommand(WindowGeometry::SystemCommand command)
{
    // LCOV_EXCL_START - m_Handle is never null: the constructor throws without it, only the destructor clears it (#3221)
    if (m_Handle == nullptr)
    {
        return false;
    }
    // LCOV_EXCL_STOP
    if (command == WindowGeometry::SystemCommand::Minimize)
    {
        return restoreForShellMinimize();
    }
    if (!WindowGeometry::shellCommandCarriedOutClientSide(command, m_Geometry.state(), isMinimized()))
    {
        return false;
    }
    if (command == WindowGeometry::SystemCommand::Restore)
    {
        spdlog::debug("Window::handleShellCommand: Restore of the client-side maximized window (#3161)");
        restore();
    }
    else
    {
        spdlog::debug("Window::handleShellCommand: Maximize, client-side (#3161)");
        maximize();
    }
    return true;
}
#endif

void Window::restore()
{
    // LCOV_EXCL_START - m_Handle is never null: the constructor throws without it, only the destructor clears it (#3221)
    if (m_Handle == nullptr)
    {
        return;
    }
    // LCOV_EXCL_STOP

    // On asynchronous windowing systems (X11) the restore is only a request until the window manager
    // answers. Wait for it before forgetting the normal rectangle: closed in between,
    // getNormalGeometry() would read the still-maximized live geometry and save it (#1121). Once per
    // user action (button, double-click, the start of a drag from maximized), never per frame; the
    // drag caller reads the restored size right after, which this also makes reliable.
    const auto syncRestore = [this]
    {
        SDL_SyncWindow(m_Handle);
    };

    // For borderless windows, use backend-gated behavior.
    // On native Wayland, rely on compositor-managed restore.
    // On X11, XWayland, and Windows, restore to manually-saved position/size.
    if ((SDL_GetWindowFlags(m_Handle) & SDL_WINDOW_BORDERLESS) != 0)
    {
        if (!VideoBackend::supportsClientSideMaximize())
        {
            // Native Wayland: use compositor-managed restore via SDL_RestoreWindow
            spdlog::debug("Window::restore: Native Wayland detected; using compositor-managed restore");
            SDL_RestoreWindow(m_Handle);
            syncRestore();
            m_Geometry.restored();
            return;
        }

        // X11, XWayland, Windows: restore to manually-saved position and size
        if (const std::optional<WindowGeometry::Rect> target = m_Geometry.restoreTarget(); m_Geometry.isMaximized() && target.has_value())
        {
            if ((SDL_GetWindowFlags(m_Handle) & SDL_WINDOW_MAXIMIZED) != 0)
            {
                // Maximized through the SDL fallback in maximize(), or by the window manager (#1250)
                SDL_RestoreWindow(m_Handle);
            }
            // The monitor the rectangle was saved on may have been unplugged while maximized (#3336):
            // fit it to the displays connected now, onto the window's current display if it is on none.
            const ConnectedDisplays connected = connectedDisplays();
            const WindowGeometry::Rect fitted = WindowGeometry::fitRestoreTarget(
                *target, connected.Bounds, connected.indexOf(SDL_GetDisplayForWindow(m_Handle)), connected.PrimaryIndex);
            if (fitted != *target)
            {
                spdlog::info("Window::restore: saved rectangle ({}, {}) {}x{} is on no connected display; restored to ({}, {}) {}x{}",
                             target->x,
                             target->y,
                             target->width,
                             target->height,
                             fitted.x,
                             fitted.y,
                             fitted.width,
                             fitted.height);
                // A size shrunk to the display can be below the minimum SDL holds the window to, which
                // would clamp it back over the edge. Lower the applied minimum to the fitted size; the
                // wanted minimum stays, and handleGeometryChanged() raises it again once the window
                // grows (#1945).
                if (const std::pair<int, int> minimum =
                        WindowGeometry::minimumKeepingSize(m_WantedMinimum, {fitted.width, fitted.height}, m_AppliedMinimum);
                    minimum != m_AppliedMinimum)
                {
                    static_cast<void>(applyMinimumSize(minimum));
                }
            }
            SDL_SetWindowPosition(m_Handle, fitted.x, fitted.y);
            SDL_SetWindowSize(m_Handle, fitted.width, fitted.height);
            syncRestore();
            m_Geometry.restored();
            // Still maximized after the wait: the window manager answers late (WSLg's Weston XWM, #5215). Followed until
            // it lets go, then asked again if it put the window somewhere else.
            m_LateRestore.reset();
            if ((SDL_GetWindowFlags(m_Handle) & SDL_WINDOW_MAXIMIZED) != 0)
            {
                spdlog::debug("Window::restore: the window manager hasn't let go of the maximized window yet; following it (#5215)");
                m_LateRestore =
                    WindowGeometry::LateRestore{.target = fitted, .deadlineMs = SDL_GetTicks() + WindowGeometry::LATE_RESTORE_FOLLOW_MS};
            }
            return;
        }
    }

    SDL_RestoreWindow(m_Handle);
    syncRestore();
    m_Geometry.restored();
}

void Window::hideForExit()
{
    // LCOV_EXCL_START - m_Handle is never null: the constructor throws without it, only the destructor clears it (#3221)
    if (m_Handle == nullptr)
    {
        return;
    }
    // LCOV_EXCL_STOP
    if (!SDL_HideWindow(m_Handle))
    {
        spdlog::warn("Couldn't hide the window for exit: {}", SDL_GetError());
        return;
    }
    // Wayland and X11 apply the hide asynchronously; SDL_SyncWindow() waits (with SDL's own timeout) until they
    // have. Windows has already hidden it by the time SDL_HideWindow() returns.
    static_cast<void>(SDL_SyncWindow(m_Handle));
}

void Window::showMinimizedWithoutFocus()
{
    // LCOV_EXCL_START - m_Handle is never null: the constructor throws without it, only the destructor clears it (#3221)
    if (m_Handle == nullptr)
    {
        return;
    }
    // LCOV_EXCL_STOP

#ifdef _WIN32
    // SW_SHOWMINNOACTIVE: shown straight to the taskbar, and never activated, so a start at sign-in doesn't
    // take the focus from whatever the user is doing. SDL hears of it from the window's own messages
    // (WM_SHOWWINDOW, WM_WINDOWPOSCHANGED with IsIconic), sent during the call, so its flags follow.
    if (auto* const hwnd = nativeWindowHandle(m_Handle); hwnd != nullptr)
    {
        // Told first, while the window is still hidden, that it is to be minimized: SDL keeps that as a pending
        // flag. The WM_SHOWWINDOW below makes SDL apply its pending flags (SDL_OnWindowShown), and with none it
        // calls SDL_RestoreWindow, a ShowWindow(SW_RESTORE) that showed the window restored and activated it
        // before it was minimized: TaskSmack.exe --minimized on the CI runner was left restored, in the
        // foreground (#3490). With the flag, SDL minimizes it there instead.
        SDL_MinimizeWindow(m_Handle);
        ShowWindow(hwnd, SW_SHOWMINNOACTIVE);
        // A process's first ShowWindow can take its launcher's STARTUPINFO show state instead of the one
        // asked for (STARTF_USESHOWWINDOW: a test runner's, a shortcut's "Run: Normal window"), leaving the
        // window hidden or shown normally. The second call is always the one asked for.
        if (IsIconic(hwnd) == FALSE)
        {
            spdlog::debug("Window::showMinimizedWithoutFocus: the first show wasn't minimized; minimizing again");
            ShowWindow(hwnd, SW_SHOWMINNOACTIVE);
        }
        // Take in any of SDL's own state that is only updated from the event queue, so the first frame
        // already finds the window minimized and draws nothing (#3156).
        SDL_PumpEvents();
        return;
    }
#endif
    // Shown, if it was created hidden, without being activated, then minimized. The hint is SDL-wide, so
    // it is put back after.
    const char* const previous = SDL_GetHint(SDL_HINT_WINDOW_ACTIVATE_WHEN_SHOWN);
    const std::optional<std::string> saved = previous != nullptr ? std::optional<std::string>(previous) : std::nullopt;
    SDL_SetHint(SDL_HINT_WINDOW_ACTIVATE_WHEN_SHOWN, "0");
    SDL_MinimizeWindow(m_Handle);
    SDL_ShowWindow(m_Handle);
    if (saved.has_value())
    {
        SDL_SetHint(SDL_HINT_WINDOW_ACTIVATE_WHEN_SHOWN, saved->c_str());
    }
    else
    {
        SDL_ResetHint(SDL_HINT_WINDOW_ACTIVATE_WHEN_SHOWN);
    }
}

void Window::minimize() const
{
    // LCOV_EXCL_START - m_Handle is never null: the constructor throws without it, only the destructor clears it (#3221)
    if (m_Handle == nullptr)
    {
        return;
    }
    // LCOV_EXCL_STOP

    SDL_MinimizeWindow(m_Handle);
}

bool Window::isMinimized() const noexcept
{
    // LCOV_EXCL_START - m_Handle is never null: the constructor throws without it, only the destructor clears it (#3221)
    if (m_Handle == nullptr)
    {
        return false;
    }
    // LCOV_EXCL_STOP
    return (SDL_GetWindowFlags(m_Handle) & SDL_WINDOW_MINIMIZED) != 0;
}

bool Window::hasInputFocus() const noexcept
{
    // LCOV_EXCL_START - m_Handle is never null: the constructor throws without it, only the destructor clears it (#3221)
    if (m_Handle == nullptr)
    {
        return false;
    }
    // LCOV_EXCL_STOP
    return (SDL_GetWindowFlags(m_Handle) & SDL_WINDOW_INPUT_FOCUS) != 0;
}

bool Window::isOccluded() const noexcept
{
    // LCOV_EXCL_START - m_Handle is never null: the constructor throws without it, only the destructor clears it (#3221)
    if (m_Handle == nullptr)
    {
        return false;
    }
    // LCOV_EXCL_STOP
    // SDL sets the flag on SDL_EVENT_WINDOW_OCCLUDED and clears it on SDL_EVENT_WINDOW_EXPOSED.
    return (SDL_GetWindowFlags(m_Handle) & SDL_WINDOW_OCCLUDED) != 0;
}

bool Window::isHidden() const noexcept
{
    return hiddenState() != WindowVisibility::HiddenState::Shown;
}

WindowVisibility::HiddenState Window::hiddenState() const noexcept
{
    if (m_HiddenForTesting)
    {
        return WindowVisibility::HiddenState::Hidden;
    }
    // Native Wayland reports no end to a minimize: SDL clears the flag at the next activating configure.
    return WindowVisibility::classifyHidden(isMinimized(), !VideoBackend::isWayland(), isOccluded(), m_VisibilitySignals);
}

// NOLINTNEXTLINE(readability-convert-member-functions-to-static) - reads this window's cloak on Windows; empty elsewhere
void Window::pollVisibility()
{
#ifdef _WIN32
    if (m_Handle != nullptr && WindowVisibility::cloakRecheckDue(m_VisibilitySignals.cloaked,
                                                                 std::chrono::steady_clock::now() - m_LastCloakCheck,
                                                                 WINDOW_CLOAK_RECHECK_INTERVAL))
    {
        refreshCloaked();
    }
#endif
}

#ifdef _WIN32
void Window::handleSessionChange(const WindowVisibility::SessionChange change)
{
    setVisibilitySignals(WindowVisibility::applySessionChange(m_VisibilitySignals, change));
    // Ask DWM too: the window may have been cloaked or uncloaked while the session was away.
    refreshCloaked();
}

void Window::handleDisplayStateChange(const WindowVisibility::DisplayState state)
{
    setVisibilitySignals(WindowVisibility::applyDisplayState(m_VisibilitySignals, state));
}

void Window::refreshCloaked()
{
    // LCOV_EXCL_START - m_Handle is never null: the constructor throws without it, only the destructor clears it (#3221)
    if (m_Handle == nullptr)
    {
        return;
    }
    // LCOV_EXCL_STOP
    m_LastCloakCheck = std::chrono::steady_clock::now();
    if (HWND hwnd = nativeWindowHandle(m_Handle); hwnd != nullptr)
    {
        WindowVisibility::Signals signals = m_VisibilitySignals;
        signals.cloaked = isCloakedByDwm(hwnd);
        setVisibilitySignals(signals);
    }
}

void Window::setVisibilitySignals(const WindowVisibility::Signals signals)
{
    if (signals == m_VisibilitySignals)
    {
        return;
    }
    const bool wasHidden = isHidden();
    m_VisibilitySignals = signals;
    spdlog::debug("Window visibility (#3152): cloaked={} locked={} disconnected={} displayOff={}",
                  signals.cloaked,
                  signals.sessionLocked,
                  signals.sessionDisconnected,
                  signals.displayOff);
    if (wasHidden && !isHidden() && m_Handle != nullptr)
    {
        // SDL's Windows backend reports no event for this, so a frame loop waiting out the hidden
        // rate's sleep would draw only when the sleep ends. The expose wakes it at once, as SDL's own
        // does where it reports the window occluded and then shown again.
        SDL_Event event{};
        event.type = SDL_EVENT_WINDOW_EXPOSED;
        event.window.windowID = SDL_GetWindowID(m_Handle);
        static_cast<void>(SDL_PushEvent(&event));
    }
}
#endif

GraphicsHostInfo Window::queryGraphicsHostInfo() const
{
    GraphicsHostInfo info = m_GLInfo;
    const char* driver = SDL_GetCurrentVideoDriver();
    info.videoDriver = driver != nullptr ? driver : "";
    int count = 0;
    SDL_DisplayID* ids = SDL_GetDisplays(&count);
    if (ids == nullptr)
    {
        return info;
    }
    const SDL_DisplayID primary = SDL_GetPrimaryDisplay();
    for (const SDL_DisplayID id : std::span<const SDL_DisplayID>(ids, static_cast<std::size_t>(std::max(count, 0))))
    {
        DisplayInfo display;
        const char* name = SDL_GetDisplayName(id);
        display.name = name != nullptr ? name : "";
        SDL_Rect bounds{};
        if (SDL_GetDisplayBounds(id, &bounds))
        {
            display.x = bounds.x;
            display.y = bounds.y;
            display.width = bounds.w;
            display.height = bounds.h;
        }
        if (const SDL_DisplayMode* mode = SDL_GetCurrentDisplayMode(id); mode != nullptr)
        {
            const float density = mode->pixel_density > 0.0F ? mode->pixel_density : 1.0F;
            display.pixelWidth = static_cast<int>(std::lround(static_cast<float>(mode->w) * density));
            display.pixelHeight = static_cast<int>(std::lround(static_cast<float>(mode->h) * density));
            display.refreshHz = mode->refresh_rate_numerator > 0 && mode->refresh_rate_denominator > 0
                                  ? static_cast<double>(mode->refresh_rate_numerator) / static_cast<double>(mode->refresh_rate_denominator)
                                  : static_cast<double>(mode->refresh_rate);
        }
        display.contentScale = SDL_GetDisplayContentScale(id);
        display.primary = id == primary;
        display.hdrEnabled = SDL_GetBooleanProperty(SDL_GetDisplayProperties(id), SDL_PROP_DISPLAY_HDR_ENABLED_BOOLEAN, false);
        info.displays.push_back(std::move(display));
    }
    SDL_free(ids);
    return info;
}

double Window::getDisplayRefreshRate() const noexcept
{
    // LCOV_EXCL_START - m_Handle is never null: the constructor throws without it, only the destructor clears it (#3221)
    if (m_Handle == nullptr)
    {
        return 0.0;
    }
    // LCOV_EXCL_STOP
    const SDL_DisplayID display = SDL_GetDisplayForWindow(m_Handle);
    if (display == 0)
    {
        return 0.0;
    }
    const SDL_DisplayMode* mode = SDL_GetCurrentDisplayMode(display);
    if (mode == nullptr)
    {
        return 0.0;
    }
    // The exact rational rate when SDL has it (59.94 Hz is 60000/1001), else the rounded float.
    if (mode->refresh_rate_numerator > 0 && mode->refresh_rate_denominator > 0)
    {
        return static_cast<double>(mode->refresh_rate_numerator) / static_cast<double>(mode->refresh_rate_denominator);
    }
    return static_cast<double>(mode->refresh_rate);
}

void Window::setHitTestCallback(SDL_HitTest callback, void* callbackData) const
{
    // LCOV_EXCL_START - m_Handle is never null: the constructor throws without it, only the destructor clears it (#3221)
    if (m_Handle == nullptr)
    {
        return;
    }
    // LCOV_EXCL_STOP

    if (!SDL_SetWindowHitTest(m_Handle, callback, callbackData))
    {
        spdlog::warn("Failed to set window hit test callback: {}", SDL_GetError());
    }
}

} // namespace Core
