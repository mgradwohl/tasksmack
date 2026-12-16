#pragma once

// An alert's desktop notification on Windows (#5109): a notification area icon with a balloon (Shell_NotifyIconW,
// NIF_INFO), which Windows 10 and 11 show as a banner. Unlike a WinRT toast it needs no AppUserModelID, so no Start
// menu shortcut or registry key, and the zip copy has it as the installed one does.
//
// The icon is there only while the notification is: it goes when that is dismissed, times out or is clicked, after
// ICON_LIFETIME at the latest, and with the notifier. A click brings TaskSmack's window to the front. One notification at a
// time: the next waits until the one on screen has gone.

#ifdef _WIN32

#include "Platform/IDesktopNotifier.h"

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

/// How long the icon stays when Windows never says the notification has gone (it isn't shown at all in Do not disturb).
inline constexpr std::chrono::milliseconds ICON_LIFETIME{60'000};

/// @p text cut to fit @p capacity UTF-16 units with the terminating NUL, "..." at the end of a cut one, and never in the middle of a
/// surrogate pair.
[[nodiscard]] std::wstring notificationText(std::string_view text, std::size_t capacity);

class WindowsDesktopNotifier final : public IDesktopNotifier
{
  public:
    /// What it calls; tests give their own.
    struct Calls
    {
        BOOL(WINAPI* notifyIcon)(DWORD message, NOTIFYICONDATAW* data);
        void (*showApp)() noexcept; ///< The notification was clicked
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

  private:
    [[nodiscard]] std::expected<void, std::string> startLocked();
    /// The icon's window is still there, on m_Thread: not closed from outside, and its thread still runs (#5140).
    [[nodiscard]] bool windowAliveLocked() noexcept;
    /// Ends a lost window's thread, so the next notification starts both again (#5140).
    void forgetWindowLocked() noexcept;

    Calls m_Calls;
    std::mutex m_Mutex;      ///< One notify() at a time
    HWND m_Window = nullptr; ///< The icon's, on m_Thread
    std::jthread m_Thread;   ///< Runs m_Window's messages; joined by the destructor, which closes the window first
};

} // namespace Platform::Windows

#endif // _WIN32
