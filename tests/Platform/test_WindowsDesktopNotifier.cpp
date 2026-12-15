/// @file test_WindowsDesktopNotifier.cpp
/// @brief An alert's notification on Windows (#5109): WindowsDesktopNotifier against a fake Shell_NotifyIconW, so nothing
/// shows on this machine's taskbar. The icon is added once, given its text, and taken away when the notification is
/// clicked, dismissed or times out and with the notifier; the texts are cut to what Windows takes.
/// Plus a CiRealSystem test that shows two on the runner's own taskbar.

#include "Platform/Windows/WindowsDesktopNotifier.h"
#include "Support/CiRealSystem.h"

#include <gtest/gtest.h>

#include <atomic>
#include <memory>
#include <mutex>
#include <string>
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
    std::atomic<int> shown = 0;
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
    return message == fake().refusedMessage ? FALSE : TRUE;
}

void fakeShowApp() noexcept
{
    ++fake().shown;
}

class WindowsDesktopNotifierTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        const std::scoped_lock lock(fake().mutex);
        fake().calls.clear();
        fake().refusedMessage = 0xFFFF'FFFF;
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

    static constexpr WindowsDesktopNotifier::Calls FAKES{.notifyIcon = &fakeNotifyIcon, .showApp = &fakeShowApp};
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

TEST_F(WindowsDesktopNotifierTest, TheIconGoesWhenTheNotificationDoes)
{
    for (const UINT event : {static_cast<UINT>(NIN_BALLOONTIMEOUT), static_cast<UINT>(NIN_BALLOONHIDE)})
    {
        SetUp();
        WindowsDesktopNotifier notifier(FAKES);
        ASSERT_TRUE(notifier.notify({.title = "CPU alert", .text = "x"}).has_value());
        sendIconEvent(WM_MOUSEMOVE);
        EXPECT_EQ(messages().back(), NIM_MODIFY) << "moving over the icon changes nothing";
        sendIconEvent(event);
        EXPECT_EQ(messages().back(), NIM_DELETE);
        EXPECT_EQ(fake().shown, 0);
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
