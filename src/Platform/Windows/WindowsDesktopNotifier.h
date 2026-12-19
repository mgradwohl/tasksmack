#pragma once

// An alert's desktop notification on Windows (#5109): a notification area icon with a balloon (Shell_NotifyIconW,
// NIF_INFO), which Windows 10 and 11 show as a banner. Unlike a WinRT toast it needs no AppUserModelID, so no Start
// menu shortcut or registry key, and the zip copy has it as the installed one does.
//
// Windows keeps the notification in its notification center only while the icon is there (#5240), so the icon stays
// until the user has seen it: until they click the notification or the icon, which brings TaskSmack's window to the
// front, until TaskSmack's window gets the input focus (seen()), or until the notifier goes. A banner that times out or
// is dismissed leaves it, unless the window has the input focus then (#5289). One notification on screen at a time:
// the next waits until the one on screen has gone, or for ICON_LIFETIME when Windows never says so.

#ifdef _WIN32

#include "Platform/IDesktopNotifier.h"

#include <atomic>
#include <chrono>
#include <expected>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>

// NOLINTBEGIN(misc-include-cleaner) - Windows umbrella headers; symbols come from implementation sub-headers
// clang-format off
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shellapi.h>
// clang-format on
// NOLINTEND(misc-include-cleaner)

namespace Platform::Windows
{

/// How long a notification counts as on screen when Windows never says it has gone (it isn't shown at all in Do not
/// disturb): then the next one waiting is shown. It doesn't take the icon away (#5240).
inline constexpr std::chrono::milliseconds ICON_LIFETIME{60'000};

/// @p text cut to fit @p capacity UTF-16 units with the terminating NUL, "..." at the end of a cut one, and never in the middle of a
/// surrogate pair.
[[nodiscard]] std::wstring notificationText(std::string_view text, std::size_t capacity);

class WindowsDesktopNotifier final : public IDesktopNotifier
{
  public:
    /// What it calls; tests give their own. Every message the notifier posts goes through one of the two post calls,
    /// so a test sees each one, and can tell that none reaches a window handle Windows may have reused (#5317).
    struct Calls
    {
        BOOL(WINAPI* notifyIcon)(DWORD message, NOTIFYICONDATAW* data);
        void (*showApp)() noexcept; ///< The notification was clicked
        /// Only ever posts WM_QUIT, and only to the icon's own thread, never to a window handle (#5317).
        BOOL(WINAPI* postThreadMessage)(DWORD threadId, UINT message, WPARAM wParam, LPARAM lParam);
        /// Only seen()'s WM_NOTIFICATIONS_SEEN, to a window this process still owns; never at shutdown (#5317).
        BOOL(WINAPI* postMessage)(HWND window, UINT message, WPARAM wParam, LPARAM lParam);
    };

    WindowsDesktopNotifier();
    explicit WindowsDesktopNotifier(const Calls& calls);
    ~WindowsDesktopNotifier() override;
    WindowsDesktopNotifier(const WindowsDesktopNotifier&) = delete;
    WindowsDesktopNotifier& operator=(const WindowsDesktopNotifier&) = delete;
    WindowsDesktopNotifier(WindowsDesktopNotifier&&) = delete;
    WindowsDesktopNotifier& operator=(WindowsDesktopNotifier&&) = delete;

    /// Waits for the taskbar's answer, so never from the UI thread or a sampler. The first call starts the icon's thread.
    [[nodiscard]] std::expected<void, std::string> notify(const DesktopNotification& notification) override;

    /// Takes the icon away, and with it the notification center's entry, and forgets the ones waiting (#5240). Posts to
    /// the icon's thread and doesn't wait, so the UI thread calls it; nothing happens before the first notification.
    void seen() noexcept override;

    /// Keeps whether TaskSmack's window has the input focus (#5289): a banner that ends while it has, with none waiting,
    /// takes the icon away as seen() does, since the user is looking at TaskSmack. A flag only; never blocks.
    void windowFocusChanged(bool focused) noexcept override;

  private:
    [[nodiscard]] std::expected<void, std::string> startLocked();
    /// The icon's window is still there, on m_Thread: not closed from outside, and its thread still runs (#5140).
    [[nodiscard]] bool windowAliveLocked() noexcept;
    /// Ends a lost window's thread, so the next notification starts both again (#5140).
    void forgetWindowLocked() noexcept;

    Calls m_Calls;
    std::mutex m_Mutex; ///< One notify() at a time
    /// The icon's, on m_Thread. Changed only under m_Mutex; atomic so that seen() reads it without m_Mutex, which notify()
    /// holds while it waits on the icon's thread.
    std::atomic<HWND> m_Window = nullptr;
    std::atomic<bool> m_WindowFocused = false; ///< Set by the UI thread, read by m_Thread; declared before it, which ends first
    std::jthread
        m_Thread; ///< Runs m_Window's messages; the destructor ends its loop with WM_QUIT, and the thread takes the icon and window away
};

} // namespace Platform::Windows

#endif // _WIN32
