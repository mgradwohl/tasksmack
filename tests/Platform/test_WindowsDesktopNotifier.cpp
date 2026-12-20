/// @file test_WindowsDesktopNotifier.cpp
/// @brief An alert's notification on Windows (#5109): WindowsDesktopNotifier against a fake Shell_NotifyIconW, so nothing
/// shows on this machine's taskbar. The icon is added once, given its text, and taken away when the notification is
/// clicked, when TaskSmack is seen and with the notifier, but not when it is dismissed or times out (#5240); the texts
/// are cut to what Windows takes.
/// Plus a CiRealSystem test that shows two on the runner's own taskbar.

#include "Platform/Windows/WindowsDesktopNotifier.h"
#include "Support/CiRealSystem.h"

#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

// NOLINTBEGIN(misc-include-cleaner) - Win32 types and constants come from windows.h sub-headers
namespace Platform::Windows
{
namespace
{

struct Call
{
    DWORD message = 0;
    NOTIFYICONDATAW data{};
};

// The calls take no context, so the fake is here; each test starts it again.
struct Fake
{
    std::mutex mutex;
    std::vector<Call> calls;
    DWORD refusedMessage = 0xFFFF'FFFF;
    int refusals = 0; ///< How many more times refusedMessage is refused; 0 means every time
    std::atomic<int> shown = 0;
    std::vector<std::pair<DWORD, UINT>> posts;      ///< What the notifier posted to a thread: its id and the message
    std::vector<std::pair<HWND, UINT>> windowPosts; ///< What it posted to a window handle: the handle and the message
};

Fake& fake()
{
    static Fake instance;
    return instance;
}
BOOL WINAPI fakeNotifyIcon(DWORD message, NOTIFYICONDATAW* data)
{
    const std::scoped_lock lock(fake().mutex);
    fake().calls.push_back({.message = message, .data = *data});
    if (message != fake().refusedMessage)
    {
        return TRUE;
    }
    if (fake().refusals > 0)
    {
        --fake().refusals;
        if (fake().refusals == 0)
        {
            fake().refusedMessage = 0xFFFF'FFFF; // that was the last one it refuses
        }
    }
    return FALSE;
}

void fakeShowApp() noexcept
{
    ++fake().shown;
}

/// Records the post, then makes it, so the icon's thread still ends as it does for real.
BOOL WINAPI fakePostThreadMessage(DWORD threadId, UINT message, WPARAM wParam, LPARAM lParam)
{
    {
        const std::scoped_lock lock(fake().mutex);
        fake().posts.emplace_back(threadId, message);
    }
    return PostThreadMessageW(threadId, message, wParam, lParam);
}

/// Records a post to a window handle, then makes it, so seen() still reaches the icon's window.
BOOL WINAPI fakePostMessage(HWND window, UINT message, WPARAM wParam, LPARAM lParam)
{
    {
        const std::scoped_lock lock(fake().mutex);
        fake().windowPosts.emplace_back(window, message);
    }
    return PostMessageW(window, message, wParam, lParam);
}

class WindowsDesktopNotifierTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        const std::scoped_lock lock(fake().mutex);
        fake().calls.clear();
        fake().posts.clear();
        fake().windowPosts.clear();
        fake().refusedMessage = 0xFFFF'FFFF;
        fake().refusals = 0;
        fake().shown = 0;
    }

    static std::vector<DWORD> messages()
    {
        const std::scoped_lock lock(fake().mutex);
        std::vector<DWORD> list;
        list.reserve(fake().calls.size());
        for (const Call& call : fake().calls)
        {
            list.push_back(call.message);
        }
        return list;
    }

    static NOTIFYICONDATAW lastData()
    {
        const std::scoped_lock lock(fake().mutex);
        return fake().calls.empty() ? NOTIFYICONDATAW{} : fake().calls.back().data;
    }

    /// What the taskbar sends; SendMessageW comes back once the icon's thread has handled it.
    static void sendIconEvent(UINT event)
    {
        NOTIFYICONDATAW added{};
        {
            const std::scoped_lock lock(fake().mutex);
            ASSERT_FALSE(fake().calls.empty());
            added = fake().calls.front().data;
        }
        SendMessageW(added.hWnd, added.uCallbackMessage, 0, MAKELPARAM(event, added.uID));
    }

    /// The icon's window, as the first NIM_ADD named it.
    static HWND iconWindow()
    {
        const std::scoped_lock lock(fake().mutex);
        return fake().calls.empty() ? nullptr : fake().calls.front().data.hWnd;
    }

    static std::vector<std::pair<DWORD, UINT>> posts()
    {
        const std::scoped_lock lock(fake().mutex);
        return fake().posts;
    }

    static std::vector<std::pair<HWND, UINT>> windowPosts()
    {
        const std::scoped_lock lock(fake().mutex);
        return fake().windowPosts;
    }

    static constexpr WindowsDesktopNotifier::Calls FAKES{
        .notifyIcon = &fakeNotifyIcon,
        .showApp = &fakeShowApp,
        .postThreadMessage = &fakePostThreadMessage,
        .postMessage = &fakePostMessage,
    };
};

using Messages = std::vector<DWORD>;

TEST_F(WindowsDesktopNotifierTest, AddsTheIconThenShowsTheText)
{
    WindowsDesktopNotifier notifier(FAKES);
    EXPECT_TRUE(messages().empty()) << "nothing before the first notification";
    const auto shown = notifier.notify({.title = "CPU alert", .text = "Over 90% for 60 s \xE2\x80\x94 now 97%"});
    ASSERT_TRUE(shown.has_value()) << shown.error();
    EXPECT_EQ(messages(), (Messages{NIM_ADD, NIM_SETVERSION, NIM_MODIFY}));
    const NOTIFYICONDATAW data = lastData();
    EXPECT_STREQ(data.szInfoTitle, L"CPU alert");
    EXPECT_STREQ(data.szInfo, L"Over 90% for 60 s \x2014 now 97%");
    EXPECT_NE(data.uFlags & NIF_INFO, 0U);
}

// Review of #5115: the first one's end took the icon away, and the second one with it.
TEST_F(WindowsDesktopNotifierTest, ASecondNotificationWaitsForTheFirstToGo)
{
    WindowsDesktopNotifier notifier(FAKES);
    ASSERT_TRUE(notifier.notify({.title = "One", .text = "1"}).has_value());
    ASSERT_TRUE(notifier.notify({.title = "Two", .text = "2"}).has_value());
    EXPECT_EQ(messages(), (Messages{NIM_ADD, NIM_SETVERSION, NIM_MODIFY}));
    EXPECT_STREQ(lastData().szInfo, L"1");
    sendIconEvent(NIN_BALLOONTIMEOUT);
    EXPECT_EQ(messages(), (Messages{NIM_ADD, NIM_SETVERSION, NIM_MODIFY, NIM_MODIFY})) << "the same icon";
    EXPECT_STREQ(lastData().szInfo, L"2");
    sendIconEvent(NIN_BALLOONTIMEOUT);
    EXPECT_EQ(messages(), (Messages{NIM_ADD, NIM_SETVERSION, NIM_MODIFY, NIM_MODIFY})) << "the icon stays (#5240)";
}

// #5240: in Do not disturb Windows shows nothing and never answers, so ICON_LIFETIME moves the waiting ones along, and
// still leaves the icon.
TEST_F(WindowsDesktopNotifierTest, TheLifetimeShowsTheNextAndKeepsTheIcon)
{
    WindowsDesktopNotifier notifier(FAKES);
    ASSERT_TRUE(notifier.notify({.title = "One", .text = "1"}).has_value());
    ASSERT_TRUE(notifier.notify({.title = "Two", .text = "2"}).has_value());
    SendMessageW(iconWindow(), WM_TIMER, 1, 0);
    EXPECT_EQ(messages(), (Messages{NIM_ADD, NIM_SETVERSION, NIM_MODIFY, NIM_MODIFY}));
    EXPECT_STREQ(lastData().szInfo, L"2");
    SendMessageW(iconWindow(), WM_TIMER, 1, 0);
    EXPECT_EQ(messages(), (Messages{NIM_ADD, NIM_SETVERSION, NIM_MODIFY, NIM_MODIFY}));
}

// #5240: a timed-out notification's icon stays for the notification center; the next notification shows on it at once,
// rather than waiting for a banner that has already gone.
TEST_F(WindowsDesktopNotifierTest, OneAfterATimeoutShowsAtOnce)
{
    WindowsDesktopNotifier notifier(FAKES);
    ASSERT_TRUE(notifier.notify({.title = "One", .text = "1"}).has_value());
    sendIconEvent(NIN_BALLOONTIMEOUT);
    ASSERT_TRUE(notifier.notify({.title = "Two", .text = "2"}).has_value());
    EXPECT_EQ(messages(), (Messages{NIM_ADD, NIM_SETVERSION, NIM_MODIFY, NIM_MODIFY}));
    EXPECT_STREQ(lastData().szInfo, L"2");
    // And that one is on screen: a third waits for it.
    ASSERT_TRUE(notifier.notify({.title = "Three", .text = "3"}).has_value());
    EXPECT_EQ(messages().size(), 4U);
    sendIconEvent(NIN_BALLOONHIDE);
    EXPECT_STREQ(lastData().szInfo, L"3");
}

// #5240: TaskSmack's window gaining the focus takes the kept icon away, and the ones waiting with it.
TEST_F(WindowsDesktopNotifierTest, SeenTakesTheIconAway)
{
    WindowsDesktopNotifier notifier(FAKES);
    notifier.seen(); // before the first notification: nothing to take away
    ASSERT_TRUE(notifier.notify({.title = "One", .text = "1"}).has_value());
    ASSERT_TRUE(notifier.notify({.title = "Two", .text = "2"}).has_value());
    sendIconEvent(NIN_BALLOONTIMEOUT);
    sendIconEvent(NIN_BALLOONTIMEOUT);
    ASSERT_EQ(messages(), (Messages{NIM_ADD, NIM_SETVERSION, NIM_MODIFY, NIM_MODIFY}));
    ASSERT_TRUE(notifier.notify({.title = "Three", .text = "3"}).has_value());
    ASSERT_TRUE(notifier.notify({.title = "Four", .text = "4"}).has_value()); // waits behind Three
    notifier.seen(); // posted: it comes back before the icon's thread has handled it
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (messages().back() != static_cast<DWORD>(NIM_DELETE) && std::chrono::steady_clock::now() < deadline)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    EXPECT_EQ(messages(), (Messages{NIM_ADD, NIM_SETVERSION, NIM_MODIFY, NIM_MODIFY, NIM_MODIFY, NIM_DELETE}));
    EXPECT_EQ(fake().shown, 0) << "seen() doesn't bring the window up";
    sendIconEvent(NIN_BALLOONHIDE);
    EXPECT_EQ(messages().back(), NIM_DELETE) << "Four was forgotten with the icon";
    ASSERT_TRUE(notifier.notify({.title = "Five", .text = "5"}).has_value());
    EXPECT_EQ(messages(),
              (Messages{NIM_ADD, NIM_SETVERSION, NIM_MODIFY, NIM_MODIFY, NIM_MODIFY, NIM_DELETE, NIM_ADD, NIM_SETVERSION, NIM_MODIFY}));
}

// #5289: being in TaskSmack's window counts as seeing the alert: the banner ending while it has the focus takes the icon
// away, once the ones waiting have been shown.
TEST_F(WindowsDesktopNotifierTest, ABannerThatEndsWhileFocusedTakesTheIconAway)
{
    WindowsDesktopNotifier notifier(FAKES);
    notifier.windowFocusChanged(true);
    ASSERT_TRUE(notifier.notify({.title = "One", .text = "1"}).has_value());
    ASSERT_TRUE(notifier.notify({.title = "Two", .text = "2"}).has_value());
    sendIconEvent(NIN_BALLOONTIMEOUT);
    EXPECT_EQ(messages(), (Messages{NIM_ADD, NIM_SETVERSION, NIM_MODIFY, NIM_MODIFY})) << "Two is still to be shown";
    sendIconEvent(NIN_BALLOONHIDE);
    EXPECT_EQ(messages().back(), NIM_DELETE);
    EXPECT_EQ(fake().shown, 0) << "the window is not brought up";
    ASSERT_TRUE(notifier.notify({.title = "Three", .text = "3"}).has_value());
    EXPECT_EQ(messages().back(), NIM_MODIFY);
    SendMessageW(iconWindow(), WM_TIMER, 1, 0); // the lifetime ends it the same way
    EXPECT_EQ(messages().back(), NIM_DELETE);
}

// #5289: one that ends while the window is elsewhere is waiting for the user to come back (#5240), also after a focus the
// window has since lost.
TEST_F(WindowsDesktopNotifierTest, ABannerThatEndsUnfocusedKeepsTheIconUntilSeen)
{
    WindowsDesktopNotifier notifier(FAKES);
    notifier.windowFocusChanged(true);
    notifier.windowFocusChanged(false);
    ASSERT_TRUE(notifier.notify({.title = "One", .text = "1"}).has_value());
    sendIconEvent(NIN_BALLOONTIMEOUT);
    EXPECT_EQ(messages(), (Messages{NIM_ADD, NIM_SETVERSION, NIM_MODIFY})) << "no NIM_DELETE";
    notifier.seen(); // the window gaining the focus
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (messages().back() != static_cast<DWORD>(NIM_DELETE) && std::chrono::steady_clock::now() < deadline)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    EXPECT_EQ(messages().back(), NIM_DELETE);
}

TEST_F(WindowsDesktopNotifierTest, OnlySoManyWaitAndAClickForgetsThem)
{
    WindowsDesktopNotifier notifier(FAKES);
    for (int shown = 0; shown < 9; ++shown) // one on screen and eight waiting
    {
        ASSERT_TRUE(notifier.notify({.title = "CPU alert", .text = "x"}).has_value()) << shown;
    }
    EXPECT_FALSE(notifier.notify({.title = "CPU alert", .text = "x"}).has_value());
    sendIconEvent(NIN_BALLOONUSERCLICK);
    EXPECT_EQ(messages(), (Messages{NIM_ADD, NIM_SETVERSION, NIM_MODIFY, NIM_DELETE}));
    EXPECT_TRUE(notifier.notify({.title = "CPU alert", .text = "x"}).has_value());
}
TEST_F(WindowsDesktopNotifierTest, AClickBringsTaskSmackUpAndTakesTheIconAway)
{
    WindowsDesktopNotifier notifier(FAKES);
    ASSERT_TRUE(notifier.notify({.title = "CPU alert", .text = "x"}).has_value());
    sendIconEvent(NIN_BALLOONUSERCLICK);
    EXPECT_EQ(fake().shown, 1);
    EXPECT_EQ(messages().back(), NIM_DELETE);
    // The next one adds it again.
    ASSERT_TRUE(notifier.notify({.title = "CPU alert", .text = "y"}).has_value());
    EXPECT_EQ(messages(), (Messages{NIM_ADD, NIM_SETVERSION, NIM_MODIFY, NIM_DELETE, NIM_ADD, NIM_SETVERSION, NIM_MODIFY}));
}

// #5240: Windows keeps the notification in its notification center only while the icon is there, so a banner that
// times out or is dismissed leaves the icon for the user to come back to.
TEST_F(WindowsDesktopNotifierTest, TheIconStaysWhenTheBannerGoes)
{
    for (const UINT event : {static_cast<UINT>(NIN_BALLOONTIMEOUT), static_cast<UINT>(NIN_BALLOONHIDE)})
    {
        SetUp();
        WindowsDesktopNotifier notifier(FAKES);
        ASSERT_TRUE(notifier.notify({.title = "CPU alert", .text = "x"}).has_value());
        sendIconEvent(WM_MOUSEMOVE);
        EXPECT_EQ(messages().back(), NIM_MODIFY) << "moving over the icon changes nothing";
        sendIconEvent(event);
        EXPECT_EQ(messages(), (Messages{NIM_ADD, NIM_SETVERSION, NIM_MODIFY})) << "no NIM_DELETE";
        EXPECT_EQ(fake().shown, 0);
        sendIconEvent(NIN_SELECT); // a click on the icon still takes it away
        EXPECT_EQ(messages().back(), NIM_DELETE);
        EXPECT_EQ(fake().shown, 1);
    }
}

// #5140: another program closes the notifier's window. The next notification starts it again, not "the window is gone"
// for the rest of the session.
TEST_F(WindowsDesktopNotifierTest, AWindowClosedFromOutsideIsStartedAgain)
{
    WindowsDesktopNotifier notifier(FAKES);
    ASSERT_TRUE(notifier.notify({.title = "CPU alert", .text = "x"}).has_value());
    HWND window = nullptr;
    {
        const std::scoped_lock lock(fake().mutex);
        window = fake().calls.front().data.hWnd;
    }
    SendMessageW(window, WM_CLOSE, 0, 0); // as FindWindowEx(HWND_MESSAGE, ...) and WM_CLOSE from another program
    EXPECT_FALSE(IsWindow(window));
    EXPECT_EQ(messages().back(), NIM_DELETE);
    const auto again = notifier.notify({.title = "CPU alert", .text = "y"});
    ASSERT_TRUE(again.has_value()) << again.error();
    EXPECT_EQ(messages(), (Messages{NIM_ADD, NIM_SETVERSION, NIM_MODIFY, NIM_DELETE, NIM_ADD, NIM_SETVERSION, NIM_MODIFY}));
    EXPECT_STREQ(lastData().szInfo, L"y");
    EXPECT_NE(lastData().hWnd, nullptr);
}

TEST_F(WindowsDesktopNotifierTest, TheIconGoesWithTheNotifier)
{
    auto notifier = std::make_unique<WindowsDesktopNotifier>(FAKES);
    ASSERT_TRUE(notifier->notify({.title = "CPU alert", .text = "x"}).has_value());
    notifier.reset();
    EXPECT_EQ(messages().back(), NIM_DELETE);
}

// #5317: the destructor signals the icon's own thread, and only while it runs. A handle left by a window closed from
// outside may be another window's by now, so none is posted to.
TEST_F(WindowsDesktopNotifierTest, TheNotifierEndsItsLiveThreadWithQuitAndPostsToNoWindow)
{
    HWND window = nullptr;
    DWORD threadId = 0;
    HANDLE thread = nullptr;
    {
        WindowsDesktopNotifier notifier(FAKES);
        ASSERT_TRUE(notifier.notify({.title = "CPU alert", .text = "x"}).has_value());
        window = iconWindow();
        threadId = GetWindowThreadProcessId(window, nullptr);
        thread = OpenThread(SYNCHRONIZE, FALSE, threadId);
        ASSERT_NE(thread, nullptr);
    }
    EXPECT_EQ(WaitForSingleObject(thread, 0), WAIT_OBJECT_0) << "the destructor joined it";
    CloseHandle(thread);
    EXPECT_EQ(posts(), (std::vector<std::pair<DWORD, UINT>>{{threadId, WM_QUIT}}));
    EXPECT_TRUE(windowPosts().empty()) << "the thread is signalled, never its window";
    EXPECT_EQ(messages().back(), NIM_DELETE);
    EXPECT_FALSE(IsWindow(window));
}

TEST_F(WindowsDesktopNotifierTest, AThreadThatHasEndedIsNotSignalledAndNoWindowGetsAClose)
{
    HANDLE thread = nullptr;
    {
        WindowsDesktopNotifier notifier(FAKES);
        ASSERT_TRUE(notifier.notify({.title = "CPU alert", .text = "x"}).has_value());
        HWND window = iconWindow(); // NOLINT(misc-const-correctness) - const HWND is the misplaced-const pattern
        thread = OpenThread(SYNCHRONIZE, FALSE, GetWindowThreadProcessId(window, nullptr));
        ASSERT_NE(thread, nullptr);
        SendMessageW(window, WM_CLOSE, 0, 0); // from another program; its thread then ends
        ASSERT_EQ(WaitForSingleObject(thread, 10'000), WAIT_OBJECT_0);
        EXPECT_FALSE(IsWindow(window));
    }
    CloseHandle(thread);
    EXPECT_TRUE(posts().empty()) << "nothing to the ended thread";
    // #5317's defect was a WM_CLOSE posted to this old handle, which Windows can give to another window by now: every
    // window post goes through Calls::postMessage, so one at shutdown would be seen here.
    EXPECT_TRUE(windowPosts().empty()) << "no post to the old window handle";
}

TEST_F(WindowsDesktopNotifierTest, SeenPostsToTheIconsWindowThroughItsCall)
{
    // The seam the shutdown tests watch is the one the notifier really posts through.
    WindowsDesktopNotifier notifier(FAKES);
    ASSERT_TRUE(notifier.notify({.title = "CPU alert", .text = "x"}).has_value());
    notifier.seen();
    const auto posted = windowPosts();
    ASSERT_EQ(posted.size(), 1U);
    EXPECT_EQ(posted.front().first, iconWindow());
}

TEST_F(WindowsDesktopNotifierTest, ANotifierThatNeverStartedPostsNothing)
{
    {
        const WindowsDesktopNotifier notifier(FAKES);
    }
    EXPECT_TRUE(posts().empty());
    EXPECT_TRUE(messages().empty());
}

TEST_F(WindowsDesktopNotifierTest, ARefusalIsAnErrorAndLeavesNoIcon)
{
    WindowsDesktopNotifier notifier(FAKES);
    fake().refusedMessage = NIM_ADD;
    EXPECT_FALSE(notifier.notify({.title = "CPU alert", .text = "x"}).has_value());
    EXPECT_EQ(messages(), (Messages{NIM_ADD}));
    SetUp();
    fake().refusedMessage = NIM_MODIFY;
    EXPECT_FALSE(notifier.notify({.title = "CPU alert", .text = "x"}).has_value());
    EXPECT_EQ(messages(), (Messages{NIM_ADD, NIM_SETVERSION, NIM_MODIFY, NIM_DELETE}));
    SetUp();
    EXPECT_TRUE(notifier.notify({.title = "CPU alert", .text = "x"}).has_value()) << "the next one is tried afresh";
}

TEST_F(WindowsDesktopNotifierTest, AVersionTheTaskbarRefusesIsNamedAndTakesTheIconAway)
{
    WindowsDesktopNotifier notifier(FAKES);
    fake().refusedMessage = NIM_SETVERSION;
    const auto shown = notifier.notify({.title = "CPU alert", .text = "x"});
    ASSERT_FALSE(shown.has_value());
    EXPECT_EQ(shown.error(), "the taskbar didn't take the icon's version");
    EXPECT_EQ(messages(), (Messages{NIM_ADD, NIM_SETVERSION, NIM_DELETE})) << "the icon is not left half made";
    SetUp();
    EXPECT_TRUE(notifier.notify({.title = "CPU alert", .text = "x"}).has_value()) << "the next one is tried afresh";
    EXPECT_EQ(messages(), (Messages{NIM_ADD, NIM_SETVERSION, NIM_MODIFY}));
}

TEST_F(WindowsDesktopNotifierTest, EachRefusalNamesWhatTheTaskbarDidNotTake)
{
    const std::array<std::pair<DWORD, const char*>, 2> refusals{
        {
            {NIM_ADD, "the taskbar didn't take TaskSmack's icon"},
            {NIM_MODIFY, "the taskbar didn't take the notification's text"},
        },
    };
    for (const auto& [message, text] : refusals)
    {
        SetUp();
        WindowsDesktopNotifier notifier(FAKES);
        fake().refusedMessage = message;
        const auto shown = notifier.notify({.title = "CPU alert", .text = "x"});
        ASSERT_FALSE(shown.has_value());
        EXPECT_EQ(shown.error(), text);
    }
}

// Explorer restarted, so the taskbar has forgotten the icon the notifier kept for the notification center: the text
// is refused on it, and the notifier puts a new icon up rather than failing.
TEST_F(WindowsDesktopNotifierTest, AnIconTheTaskbarForgotIsAddedAgain)
{
    WindowsDesktopNotifier notifier(FAKES);
    ASSERT_TRUE(notifier.notify({.title = "One", .text = "1"}).has_value());
    sendIconEvent(NIN_BALLOONTIMEOUT); // the icon stays, with nothing on screen
    fake().refusedMessage = NIM_MODIFY;
    fake().refusals = 1;
    const auto again = notifier.notify({.title = "Two", .text = "2"});
    ASSERT_TRUE(again.has_value()) << again.error();
    EXPECT_EQ(messages(), (Messages{NIM_ADD, NIM_SETVERSION, NIM_MODIFY, NIM_MODIFY, NIM_DELETE, NIM_ADD, NIM_SETVERSION, NIM_MODIFY}));
    EXPECT_STREQ(lastData().szInfo, L"2");
}

/// Takes the notifier's window class name for the test, with a window procedure of the test's own, so that the notifier's
/// window is made by it (RegisterClassExW then finds the class there already) and answers as the test says.
class ForeignWindowClass
{
  public:
    enum class Mode : std::uint8_t
    {
        RefuseCreation,   ///< WM_CREATE answers -1: CreateWindowExW fails
        IgnoreEverything, ///< DefWindowProcW's answers: the notification's message gets 0
    };

    explicit ForeignWindowClass(Mode mode)
    {
        s_Mode = mode;
        // An earlier test's notifier registered the class and has gone, so no window holds it.
        UnregisterClassW(NAME, GetModuleHandleW(nullptr));
        WNDCLASSEXW windowClass{};
        windowClass.cbSize = sizeof(windowClass);
        windowClass.lpfnWndProc = &procedure;
        windowClass.hInstance = GetModuleHandleW(nullptr);
        windowClass.lpszClassName = NAME;
        m_Registered = RegisterClassExW(&windowClass) != 0;
    }
    ~ForeignWindowClass()
    {
        if (m_Registered)
        {
            UnregisterClassW(NAME, GetModuleHandleW(nullptr)); // the next notifier registers its own
        }
    }
    ForeignWindowClass(const ForeignWindowClass&) = delete;
    ForeignWindowClass& operator=(const ForeignWindowClass&) = delete;
    ForeignWindowClass(ForeignWindowClass&&) = delete;
    ForeignWindowClass& operator=(ForeignWindowClass&&) = delete;

    [[nodiscard]] bool registered() const noexcept
    {
        return m_Registered;
    }

  private:
    static constexpr const wchar_t* NAME = L"TaskSmackNotification"; ///< The notifier's WINDOW_CLASS
    static inline Mode s_Mode = Mode::IgnoreEverything;

    static LRESULT CALLBACK procedure(HWND window, UINT message, WPARAM wParam, LPARAM lParam)
    {
        if (message == WM_CREATE && s_Mode == Mode::RefuseCreation)
        {
            return -1;
        }
        return DefWindowProcW(window, message, wParam, lParam);
    }

    bool m_Registered = false;
};

TEST_F(WindowsDesktopNotifierTest, AWindowThatCannotBeMadeIsAnErrorEachTime)
{
    const ForeignWindowClass foreign(ForeignWindowClass::Mode::RefuseCreation);
    ASSERT_TRUE(foreign.registered());
    WindowsDesktopNotifier notifier(FAKES);
    for (int attempt = 0; attempt < 2; ++attempt) // the second starts the thread again
    {
        const auto shown = notifier.notify({.title = "CPU alert", .text = "x"});
        ASSERT_FALSE(shown.has_value());
        EXPECT_TRUE(shown.error().starts_with("couldn't make the notification's window: ")) << shown.error();
    }
    EXPECT_TRUE(messages().empty()) << "no icon without a window";
}

TEST_F(WindowsDesktopNotifierTest, AWindowThatAnswersNothingIsGone)
{
    const ForeignWindowClass foreign(ForeignWindowClass::Mode::IgnoreEverything);
    ASSERT_TRUE(foreign.registered());
    WindowsDesktopNotifier notifier(FAKES);
    const auto shown = notifier.notify({.title = "CPU alert", .text = "x"});
    ASSERT_FALSE(shown.has_value());
    EXPECT_EQ(shown.error(), "the notification's window is gone");
    EXPECT_TRUE(messages().empty());
}

TEST_F(WindowsDesktopNotifierTest, ATitleAloneIsTheText)
{
    WindowsDesktopNotifier notifier(FAKES);
    ASSERT_TRUE(notifier.notify({.title = "CPU alert", .text = ""}).has_value());
    EXPECT_STREQ(lastData().szInfo, L"CPU alert");
    EXPECT_STREQ(lastData().szInfoTitle, L"");
}

TEST_F(WindowsDesktopNotifierTest, ATitleTooLongIsWholeInTheText)
{
    WindowsDesktopNotifier notifier(FAKES);
    const std::string title = std::string(60, 'p') + ".exe (4242): CPU at or over 50% for 1m";
    ASSERT_TRUE(notifier.notify({.title = title, .text = "Highest so far: 61.0%"}).has_value());
    EXPECT_EQ(std::wstring(lastData().szInfoTitle), std::wstring(60, L'p') + L"...");
    EXPECT_EQ(std::wstring(lastData().szInfo), std::wstring(60, L'p') + L".exe (4242): CPU at or over 50% for 1m\nHighest so far: 61.0%");
}

TEST(WindowsNotificationTextTest, CutsWhatDoesNotFit)
{
    EXPECT_EQ(notificationText("seven", 6), L"seven");
    EXPECT_EQ(notificationText("eleven", 6), L"el...");
    // U+1F525 is a surrogate pair: the cut would fall inside the second one.
    EXPECT_EQ(notificationText("\xF0\x9F\x94\xA5\xF0\x9F\x94\xA5\xF0\x9F\x94\xA5\xF0\x9F\x94\xA5", 7), L"\xD83D\xDD25...");
    EXPECT_EQ(notificationText(std::string(400, 'x'), 256).size(), 255U);
}

/// Whether the real taskbar takes a plain icon, with an ordinary hidden window and none of the notifier's code.
[[nodiscard]] bool taskbarTakesAnyIcon()
{
    HWND window = CreateWindowExW(0, L"STATIC", L"", WS_POPUP, 0, 0, 0, 0, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    NOTIFYICONDATAW data{};
    data.cbSize = sizeof(data);
    data.hWnd = window;
    data.uID = 1;
    data.uFlags = NIF_ICON;
    data.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
    const bool added = Shell_NotifyIconW(NIM_ADD, &data) != FALSE;
    if (added)
    {
        Shell_NotifyIconW(NIM_DELETE, &data);
    }
    DestroyWindow(window);
    return added;
}

/// The real taskbar, on a CI runner only: it takes a notification, then another.
class CiRealSystemDesktopNotifierTest : public TestSupport::CiRealSystemTest
{};

TEST_F(CiRealSystemDesktopNotifierTest, TheTaskbarTakesANotification)
{
    if (!taskbarTakesAnyIcon())
    {
        GTEST_SKIP() << "this machine's taskbar takes no icon from any program"; // CI's ARM64 runners: E_FAIL
    }
    WindowsDesktopNotifier notifier;
    for (const char* title : {"TaskSmack test", "TaskSmack test again"})
    {
        const auto shown = notifier.notify({.title = title, .text = "From TaskSmack's tests"});
        EXPECT_TRUE(shown.has_value()) << shown.error();
    }
}
} // namespace
} // namespace Platform::Windows
// NOLINTEND(misc-include-cleaner)
