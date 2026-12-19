#include "WindowsDesktopNotifier.h"

#include "Platform/ThreadName.h"
#include "WinString.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cwchar>
#include <expected>
#include <format>
#include <future>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <type_traits>
#include <utility>

namespace Platform::Windows
{

// NOLINTBEGIN(misc-include-cleaner) - Windows APIs; Win32 types come from windows.h sub-headers
namespace
{

constexpr const wchar_t* WINDOW_CLASS = L"TaskSmackNotification";
constexpr UINT ICON_ID = 1;
constexpr UINT_PTR LIFETIME_TIMER = 1;
constexpr UINT WM_SHOW_NOTIFICATION = WM_APP + 1;  ///< From notify(): the LPARAM is its IconText
constexpr UINT WM_ICON_EVENT = WM_APP + 2;         ///< From the taskbar: the LPARAM's low word is the event
constexpr UINT WM_NOTIFICATIONS_SEEN = WM_APP + 3; ///< From seen(): the user has seen TaskSmack (#5240)
constexpr WORD APP_ICON_RESOURCE = 1;              ///< assets/tasksmack.rc.in

/// What became of a notification: iconWindowProc()'s answer to WM_SHOW_NOTIFICATION.
enum class Outcome : std::uint8_t
{
    NoWindow, ///< The icon's window had gone: what DefWindowProcW answers
    Shown,    ///< Or waiting for the ones before it
    IconRefused,
    VersionRefused,
    TextRefused,
    TooManyWaiting,
};

[[nodiscard]] const char* refusalText(Outcome outcome) noexcept
{
    switch (outcome)
    {
    case Outcome::IconRefused:
        return "the taskbar didn't take TaskSmack's icon";
    case Outcome::VersionRefused:
        return "the taskbar didn't take the icon's version";
    case Outcome::TextRefused:
        return "the taskbar didn't take the notification's text";
    case Outcome::TooManyWaiting:
        return "too many notifications are waiting already";
    case Outcome::NoWindow:
    case Outcome::Shown:
        break;
    }
    return "the notification's window is gone";
}

struct IconText
{
    std::wstring title;
    std::wstring text;
};

struct IconDeleter
{
    void operator()(HICON icon) const noexcept
    {
        DestroyIcon(icon);
    }
};
using UniqueIcon = std::unique_ptr<std::remove_pointer_t<HICON>, IconDeleter>;

[[nodiscard]] UniqueIcon loadAppIcon(int widthMetric, int heightMetric)
{
    return UniqueIcon(static_cast<HICON>(LoadImageW(GetModuleHandleW(nullptr),
                                                    MAKEINTRESOURCEW(APP_ICON_RESOURCE), // NOLINT(performance-no-int-to-ptr)
                                                    IMAGE_ICON,
                                                    GetSystemMetrics(widthMetric),
                                                    GetSystemMetrics(heightMetric),
                                                    LR_DEFAULTCOLOR)));
}

template<std::size_t Size> void copyText(wchar_t (&to)[Size], std::wstring_view from) // NOLINT(*-avoid-c-arrays) - NOTIFYICONDATAW's
{
    const std::size_t length = std::min(from.size(), Size - 1);
    std::ranges::copy(from.substr(0, length), std::begin(to));
    to[length] = L'\0';
}

/// The icon and its state, on the icon's thread alone.
class NotificationIcon
{
  public:
    NotificationIcon(HWND window, const WindowsDesktopNotifier::Calls& calls, const std::atomic<bool>& windowFocused)
        : m_Window(window),
          m_Calls(calls),
          m_WindowFocused(&windowFocused),
          m_Small(loadAppIcon(SM_CXSMICON, SM_CYSMICON)),
          m_Large(loadAppIcon(SM_CXICON, SM_CYICON))
    {}

    /// Shows @p text at once when none is on screen, on the icon kept for an earlier one if it is there; or keeps it until
    /// the one on screen has gone, so that one's banner isn't cut short.
    [[nodiscard]] Outcome show(IconText& text) noexcept
    {
        if (!m_Shown)
        {
            return add(text);
        }
        if (!m_OnScreen)
        {
            return replace(text);
        }
        if (m_WaitingCount == MAX_WAITING)
        {
            return Outcome::TooManyWaiting;
        }
        m_Waiting.at(m_WaitingCount++) = std::move(text);
        return Outcome::Shown;
    }

    /// The notification on screen has gone, or ICON_LIFETIME has passed: the next one waiting. With none, the icon stays,
    /// and so the notification center's entry, until the user has seen it (#5240): unless TaskSmack's window has the input
    /// focus, where they are seeing it now (#5289).
    void next() noexcept
    {
        m_OnScreen = false;
        KillTimer(m_Window, LIFETIME_TIMER);
        while (m_WaitingCount > 0)
        {
            const IconText text = std::move(m_Waiting.front());
            std::ranges::move(m_Waiting.begin() + 1, m_Waiting.end(), m_Waiting.begin());
            --m_WaitingCount;
            if (replace(text) == Outcome::Shown)
            {
                return;
            }
        }
        if (m_WindowFocused->load())
        {
            seen();
        }
    }

    /// The user has seen TaskSmack (or clicked): the icon goes, and the ones waiting with it, since TaskSmack lists them all.
    void seen() noexcept
    {
        m_WaitingCount = 0;
        remove();
    }

    void remove() noexcept
    {
        if (m_Shown)
        {
            NOTIFYICONDATAW data = base();
            static_cast<void>(m_Calls.notifyIcon(NIM_DELETE, &data));
            KillTimer(m_Window, LIFETIME_TIMER);
            m_Shown = false;
            m_OnScreen = false;
        }
    }

    void onEvent(UINT event) noexcept
    {
        switch (event)
        {
        case NIN_BALLOONUSERCLICK:
        case NIN_SELECT: // the icon itself
        case NIN_KEYSELECT:
            m_Calls.showApp();
            seen();
            break;
        case NIN_BALLOONTIMEOUT: // timed out, or dismissed
        case NIN_BALLOONHIDE:
            next();
            break;
        default:
            break;
        }
    }

  private:
    static constexpr std::size_t MAX_WAITING = 8;

    [[nodiscard]] Outcome add(const IconText& text) noexcept
    {
        NOTIFYICONDATAW data = base();
        data.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP | NIF_SHOWTIP;
        data.uCallbackMessage = WM_ICON_EVENT;
        data.hIcon = m_Small != nullptr ? m_Small.get() : LoadIconW(nullptr, IDI_APPLICATION);
        copyText(data.szTip, L"TaskSmack");
        if (m_Calls.notifyIcon(NIM_ADD, &data) == FALSE)
        {
            return Outcome::IconRefused;
        }
        m_Shown = true;
        data.uVersion = NOTIFYICON_VERSION_4; // NOLINT(cppcoreguidelines-pro-type-union-access) - the API's
        if (m_Calls.notifyIcon(NIM_SETVERSION, &data) == FALSE)
        {
            remove();
            return Outcome::VersionRefused;
        }
        if (!change(text))
        {
            remove();
            return Outcome::TextRefused;
        }
        return Outcome::Shown;
    }

    /// Shows @p text on the icon there, or on a new one when the taskbar has forgotten it (Explorer restarted).
    [[nodiscard]] Outcome replace(const IconText& text) noexcept
    {
        if (change(text))
        {
            return Outcome::Shown;
        }
        remove();
        return add(text);
    }

    [[nodiscard]] NOTIFYICONDATAW base() const noexcept
    {
        NOTIFYICONDATAW data{};
        data.cbSize = sizeof(data);
        data.hWnd = m_Window;
        data.uID = ICON_ID;
        return data;
    }

    [[nodiscard]] bool change(const IconText& text) noexcept
    {
        NOTIFYICONDATAW data = base();
        data.uFlags = NIF_INFO;
        copyText(data.szInfoTitle, text.title);
        copyText(data.szInfo, text.text);
        data.dwInfoFlags = NIIF_RESPECT_QUIET_TIME | (m_Large != nullptr ? NIIF_USER | NIIF_LARGE_ICON : NIIF_WARNING);
        data.hBalloonIcon = m_Large.get();
        if (m_Calls.notifyIcon(NIM_MODIFY, &data) == FALSE)
        {
            return false;
        }
        SetTimer(m_Window, LIFETIME_TIMER, static_cast<UINT>(ICON_LIFETIME.count()), nullptr);
        m_OnScreen = true;
        return true;
    }

    HWND m_Window;
    WindowsDesktopNotifier::Calls m_Calls;
    const std::atomic<bool>* m_WindowFocused; ///< The notifier's: set from the UI thread
    UniqueIcon m_Small;
    UniqueIcon m_Large;
    std::array<IconText, MAX_WAITING> m_Waiting; ///< Oldest first; no allocation, so the window procedure can't throw
    std::size_t m_WaitingCount = 0;
    bool m_Shown = false;    ///< The icon is there: with a notification on screen, or kept for the notification center
    bool m_OnScreen = false; ///< A notification is on screen, or Windows hasn't said it has gone, for ICON_LIFETIME at most
};

LRESULT CALLBACK iconWindowProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam) noexcept
{
    auto* const icon = reinterpret_cast<NotificationIcon*>(GetWindowLongPtrW(window, GWLP_USERDATA)); // NOLINT(performance-no-int-to-ptr)
    if (icon != nullptr)
    {
        switch (message)
        {
        case WM_SHOW_NOTIFICATION:
            return static_cast<LRESULT>(icon->show(*reinterpret_cast<IconText*>(lParam))); // NOLINT(performance-no-int-to-ptr)
        case WM_ICON_EVENT:
            icon->onEvent(LOWORD(lParam));
            return 0;
        case WM_TIMER:
            icon->next();
            return 0;
        case WM_NOTIFICATIONS_SEEN:
            icon->seen();
            return 0;
        case WM_CLOSE:
            icon->remove();
            DestroyWindow(window);
            return 0;
        case WM_DESTROY:
            SetWindowLongPtrW(window, GWLP_USERDATA, 0);
            PostQuitMessage(0);
            return 0;
        default:
            break;
        }
    }
    return DefWindowProcW(window, message, wParam, lParam);
}

/// The icon's window, which only takes messages: never shown. The last error when it can't be made.
[[nodiscard]] std::expected<HWND, DWORD> createIconWindow()
{
    WNDCLASSEXW windowClass{};
    windowClass.cbSize = sizeof(windowClass);
    windowClass.lpfnWndProc = &iconWindowProc;
    windowClass.hInstance = GetModuleHandleW(nullptr);
    windowClass.lpszClassName = WINDOW_CLASS;
    if (RegisterClassExW(&windowClass) == 0 && GetLastError() != ERROR_CLASS_ALREADY_EXISTS)
    {
        return std::unexpected(GetLastError());
    }
    HWND window = CreateWindowExW(0, WINDOW_CLASS, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, windowClass.hInstance, nullptr);
    if (window == nullptr)
    {
        return std::unexpected(GetLastError());
    }
    // The taskbar runs as the user, so without this Windows drops its messages to an elevated TaskSmack. All another
    // program could do with it is bring TaskSmack's window up or take the icon away.
    ChangeWindowMessageFilterEx(window, WM_ICON_EVENT, MSGFLT_ALLOW, nullptr);
    return window;
}

void runIconThread(const WindowsDesktopNotifier::Calls& calls,
                   const std::atomic<bool>& windowFocused,
                   std::promise<std::expected<HWND, DWORD>> started)
{
    static_cast<void>(setCurrentThreadName(NOTIFICATION_THREAD_NAME));
    const std::expected<HWND, DWORD> window = createIconWindow();
    if (!window.has_value())
    {
        started.set_value(window);
        return;
    }
    NotificationIcon icon(*window, calls, windowFocused);
    SetWindowLongPtrW(*window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(&icon));
    started.set_value(window);
    MSG message{};
    while (GetMessageW(&message, nullptr, 0, 0) > 0)
    {
        DispatchMessageW(&message);
    }
    // The loop ended by WM_QUIT from the notifier, or by the window's own close. Either way the icon and the window go
    // here, on the thread that owns them; a window already destroyed has taken its icon with it.
    icon.remove();
    if (IsWindow(*window) != FALSE && GetWindowThreadProcessId(*window, nullptr) == GetCurrentThreadId())
    {
        DestroyWindow(*window);
    }
}

BOOL CALLBACK showIfOwnWindow(HWND window, LPARAM /*param*/) noexcept
{
    DWORD pid = 0;
    GetWindowThreadProcessId(window, &pid);
    if (pid != GetCurrentProcessId() || IsWindowVisible(window) == FALSE || GetWindow(window, GW_OWNER) != nullptr)
    {
        return TRUE;
    }
    if (IsIconic(window) != FALSE)
    {
        ShowWindowAsync(window, SW_RESTORE);
    }
    SetForegroundWindow(window);
    return FALSE; // TaskSmack has one
}

void showAppWindow() noexcept
{
    EnumWindows(&showIfOwnWindow, 0);
}

} // namespace

std::wstring notificationText(std::string_view text, std::size_t capacity)
{
    constexpr std::wstring_view CUT = L"...";
    std::wstring wide = WinString::utf8ToWide(text);
    if (wide.size() < capacity)
    {
        return wide;
    }
    std::size_t length = capacity > CUT.size() ? capacity - 1 - CUT.size() : 0;
    if (length > 0 && IS_HIGH_SURROGATE(wide[length - 1]))
    {
        --length;
    }
    wide.resize(length);
    return capacity > CUT.size() ? wide.append(CUT) : wide;
}

WindowsDesktopNotifier::WindowsDesktopNotifier()
    : WindowsDesktopNotifier(Calls{
          .notifyIcon = &Shell_NotifyIconW,
          .showApp = &showAppWindow,
          .postThreadMessage = &PostThreadMessageW,
          .postMessage = &PostMessageW,
      })
{}

WindowsDesktopNotifier::WindowsDesktopNotifier(const Calls& calls) : m_Calls(calls)
{}

WindowsDesktopNotifier::~WindowsDesktopNotifier()
{
    // Only the thread this notifier owns is signalled, never m_Window: a window closed from outside leaves its handle
    // here, and Windows can give it to an unrelated window (#5317). The thread id can't be reused while m_Thread's handle
    // is open; one that has ended is not signalled. The thread takes the icon and its window away as its loop ends, and
    // m_Thread, the first member to go, then joins it.
    if (m_Thread.joinable() && WaitForSingleObject(m_Thread.native_handle(), 0) == WAIT_TIMEOUT)
    {
        m_Calls.postThreadMessage(GetThreadId(m_Thread.native_handle()), WM_QUIT, 0, 0);
    }
}

void WindowsDesktopNotifier::seen() noexcept
{
    // Not under m_Mutex: notify() holds it while the icon's thread answers. A window closed from outside keeps its
    // handle here until the next notify(), and Windows can give that handle to another window by then, so the message
    // goes only to one of TaskSmack's own windows; any but the icon's ignores it.
    HWND window = m_Window.load();
    DWORD pid = 0;
    if (window != nullptr && GetWindowThreadProcessId(window, &pid) != 0 && pid == GetCurrentProcessId())
    {
        m_Calls.postMessage(window, WM_NOTIFICATIONS_SEEN, 0, 0);
    }
}

void WindowsDesktopNotifier::windowFocusChanged(bool focused) noexcept
{
    m_WindowFocused = focused; // read by the icon's thread when a banner ends; no message, no wait
}

std::expected<void, std::string> WindowsDesktopNotifier::startLocked()
{
    std::promise<std::expected<HWND, DWORD>> started;
    std::future<std::expected<HWND, DWORD>> answer = started.get_future();
    try
    {
        m_Thread = std::jthread([calls = m_Calls, &windowFocused = m_WindowFocused, started = std::move(started)] mutable
                                { runIconThread(calls, windowFocused, std::move(started)); });
    }
    catch (const std::system_error& error)
    {
        return std::unexpected(std::format("couldn't start the notification thread: error {}", error.code().value()));
    }
    const std::expected<HWND, DWORD> window = answer.get();
    if (!window.has_value())
    {
        return std::unexpected(std::format("couldn't make the notification's window: {}", WinString::win32ErrorText(window.error())));
    }
    m_Window = *window;
    return {};
}

bool WindowsDesktopNotifier::windowAliveLocked() noexcept
{
    // A handle value can be reused once its window is gone, so the window must still be the icon thread's, and that
    // thread must still run.
    HANDLE thread = m_Thread.native_handle();
    HWND window = m_Window.load();
    return window != nullptr && WaitForSingleObject(thread, 0) == WAIT_TIMEOUT && IsWindow(window) != FALSE &&
           GetWindowThreadProcessId(window, nullptr) == GetThreadId(thread);
}

void WindowsDesktopNotifier::forgetWindowLocked() noexcept
{
    m_Window = nullptr; // first, so seen() posts to it no more
    // A window closed from outside posted its thread's quit message, so the thread ends and the join comes back.
    if (m_Thread.joinable())
    {
        // Its own quit too: a window closed before its thread set it up goes to DefWindowProcW, which posts none.
        m_Calls.postThreadMessage(GetThreadId(m_Thread.native_handle()), WM_QUIT, 0, 0);
        m_Thread.join();
    }
}

std::expected<void, std::string> WindowsDesktopNotifier::notify(const DesktopNotification& notification)
{
    const std::scoped_lock lock(m_Mutex);
    if (m_Window.load() != nullptr && !windowAliveLocked())
    {
        spdlog::warn("Notifications: the notification's window was closed from outside; starting it again");
        forgetWindowLocked();
    }
    if (m_Window.load() == nullptr)
    {
        if (auto started = startLocked(); !started.has_value())
        {
            return started;
        }
    }
    // Windows shows nothing for an empty text, so a title on its own is the text.
    const bool titleOnly = notification.text.empty();
    // A title is 63 characters at most, and a long process name fills it: then the text starts with all of it.
    constexpr std::size_t TITLE_SIZE = std::extent_v<decltype(NOTIFYICONDATAW::szInfoTitle)>;
    const bool titleCut = WinString::utf8ToWide(notification.title).size() >= TITLE_SIZE;
    std::string body = notification.text;
    if (titleOnly)
    {
        body = notification.title;
    }
    else if (titleCut)
    {
        body = notification.title + "\n" + notification.text;
    }
    IconText text{
        .title = titleOnly ? std::wstring{} : notificationText(notification.title, TITLE_SIZE),
        .text = notificationText(body, std::extent_v<decltype(NOTIFYICONDATAW::szInfo)>),
    };
    const auto outcome = static_cast<Outcome>(SendMessageW(m_Window.load(), WM_SHOW_NOTIFICATION, 0, reinterpret_cast<LPARAM>(&text)));
    if (outcome != Outcome::Shown)
    {
        return std::unexpected(refusalText(outcome));
    }
    return {};
}
// NOLINTEND(misc-include-cleaner)

} // namespace Platform::Windows
