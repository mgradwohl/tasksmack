/// @file test_PlatformOpen.cpp
/// @brief App::PlatformOpen on Linux (#1395): open() hands its target to xdg-open,
/// byte for byte, from a detached grandchild. A fake xdg-open first on PATH records what it was given.

#include "App/PlatformOpen.h"
#include "LogWarningGuard.h"
#include "Platform/Linux/DetachedSpawn.h"
#include "Support/ScopedEnv.h"

#include <gtest/gtest.h>

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <ios>
#include <iterator>
#include <optional>
#include <sstream>
#include <string>
#include <system_error>
#include <thread>

#include <fcntl.h>
#include <unistd.h>

namespace App::PlatformOpen
{
namespace
{

/// A temporary directory holding a fake xdg-open that writes its one argument to `opened.txt`, put
/// first on PATH for the test's lifetime.
class PlatformOpenTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        m_Dir = std::filesystem::temp_directory_path() / ("tasksmack_platform_open_" + std::to_string(::getpid()));
        std::filesystem::create_directories(m_Dir);
        const std::filesystem::path script = m_Dir / "xdg-open";
        {
            std::ofstream out(script);
            // Its environment too, before it says it ran: whose session it was started in (#2461).
            out << "#!/bin/sh\nenv > '" << (m_Dir / "env.txt").string() << "'\nprintf '%s' \"$1\" > '" << (m_Dir / "opened.tmp").string()
                << "'\nmv '" << (m_Dir / "opened.tmp").string() << "' '" << (m_Dir / "opened.txt").string() << "'\n";
        }
        std::filesystem::permissions(script, std::filesystem::perms::owner_all);

        const char* const before = std::getenv("PATH"); // NOLINT(concurrency-mt-unsafe) - single-threaded test setup
        m_Path.emplace("PATH", m_Dir.string() + ":" + (before != nullptr ? before : "/usr/bin:/bin"));
        ASSERT_TRUE(m_Path->applied());
    }

    void TearDown() override
    {
        m_Path.reset(); // the PATH from before the test
        std::error_code ec;
        std::filesystem::remove_all(m_Dir, ec);
    }

    /// What the fake xdg-open was given, once it has run (it runs detached, so it is waited for).
    [[nodiscard]] std::optional<std::string> opened() const
    {
        const std::filesystem::path file = m_Dir / "opened.txt";
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (!std::filesystem::exists(file) && std::chrono::steady_clock::now() < deadline)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        std::ifstream in(file, std::ios::binary);
        if (!in)
        {
            return std::nullopt;
        }
        return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    }

    std::filesystem::path m_Dir;

  private:
    std::optional<::TestSupport::ScopedEnv> m_Path; // the fake xdg-open's folder first, for the test (#4361)
};

TEST_F(PlatformOpenTest, AUrlIsHandedToXdgOpen)
{
    EXPECT_EQ(open(std::string_view{"https://github.com/mgradwohl/tasksmack/issues"}), OpenResult::Opened);
    EXPECT_EQ(opened(), "https://github.com/mgradwohl/tasksmack/issues");
}

TEST_F(PlatformOpenTest, APathIsHandedOverByteForByte)
{
    // Non-ASCII and a space: the path's own bytes, no conversion on the way (#1648).
    const std::filesystem::path path = m_Dir / "R\xC3\xA9sum\xC3\xA9 notes.txt";
    EXPECT_EQ(open(path), OpenResult::Opened);
    EXPECT_EQ(opened(), path.string());
}

// #2461 (#2479): run as root for another user, xdg-open starts in that user's session -- with the
// environment invokingUserSession() gives -- not TaskSmack's.
TEST_F(PlatformOpenTest, XdgOpenStartsInTheSessionUsersEnvironment)
{
    const std::string path = m_Dir.string() + ":/usr/bin:/bin";
    const Detail::SessionLookup session = [&path]
    {
        return std::optional<Platform::DetachedSpawn::RunAs>{
            Platform::DetachedSpawn::RunAs{.uid = ::getuid(),
                                           .gid = ::getgid(),
                                           .environment = {"PATH=" + path, "TASKSMACK_SESSION_MARK=the-users-session"},
                                           .groups = {}}};
    };
    EXPECT_TRUE(Detail::openWithSystemHandler(std::string_view{"https://example.invalid/"}, session));
    ASSERT_EQ(opened(), "https://example.invalid/");
    std::ifstream in(m_Dir / "env.txt");
    const std::string environment((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    EXPECT_TRUE(environment.contains("TASKSMACK_SESSION_MARK=the-users-session")) << environment;
    EXPECT_FALSE(environment.contains("HOME=")) << "only the session's own variables";
}

TEST_F(PlatformOpenTest, NoXdgOpenIsAFailure)
{
    // #2138: xdg-open is looked up before anything starts, so a missing one is reported, not lost in a
    // detached grandchild.
    const ::TestSupport::ScopedEnv path("PATH", "/nonexistent-tasksmack-path");
    ASSERT_TRUE(path.applied());
    TestSupport::expectLogWarning("xdg-open isn't installed"); // the failure is logged too (#2718)
    EXPECT_EQ(open(std::string_view{"https://example.invalid/"}), OpenResult::Failed);
}

// #2138: xdg-open (and the program it starts) inherits only stdin, stdout and stderr: a descriptor
// TaskSmack holds open without close-on-exec does not leak into it.
TEST_F(PlatformOpenTest, XdgOpenInheritsNoneOfTaskSmacksDescriptors)
{
    const std::filesystem::path script = m_Dir / "xdg-open";
    {
        std::ofstream out(script, std::ios::trunc);
        out << "#!/bin/sh\nls /proc/$$/fd > '" << (m_Dir / "opened.tmp").string() << "'\nmv '" << (m_Dir / "opened.tmp").string() << "' '"
            << (m_Dir / "opened.txt").string() << "'\n";
    }
    std::filesystem::permissions(script, std::filesystem::perms::owner_all);
    const int openedFd = ::open("/dev/null", O_RDONLY); // no O_CLOEXEC, on purpose
    ASSERT_GE(openedFd, 0);
    const int leaky = ::fcntl(openedFd, F_DUPFD, 200); // a number the shell's own won't reach: dash holds its script open as 10
    ::close(openedFd);
    ASSERT_GE(leaky, 200);
    EXPECT_EQ(open(std::string_view{"https://example.invalid/"}), OpenResult::Opened);
    const std::string fds = opened().value_or(std::string{});
    ::close(leaky);
    ASSERT_FALSE(fds.empty()) << "the fake xdg-open didn't run";
    // The shell's own: 0, 1, 2, plus the one ls reads its listing through. Never our descriptor's number.
    std::istringstream listing(fds);
    for (std::string fd; listing >> fd;)
    {
        EXPECT_NE(fd, std::to_string(leaky)) << fds;
    }
}

TEST(PlatformOpenTargetTest, LinuxTargetsAreTheSameBytes)
{
    EXPECT_EQ(nativeTargetFromUtf8("caf\xC3\xA9"), "caf\xC3\xA9");
    EXPECT_EQ(nativeTargetFromPath(std::filesystem::path("/tmp/a b")), "/tmp/a b");
}

} // namespace
} // namespace App::PlatformOpen
