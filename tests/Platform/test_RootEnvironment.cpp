/// @file test_RootEnvironment.cpp
/// @brief Platform::RootEnvironment (#4158, #4159, #4179): a root session whose environment may be a user's keeps only
/// an allow-list, with root's PATH and HOME. Tested on a fake environment; the process's own is left alone.

#include "Platform/Linux/RootEnvironment.h"
#include "Platform/Linux/SessionUser.h"
#include "Support/CiRealSystem.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <csignal>
#include <cstddef>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <ios>
#include <iterator>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include <fcntl.h>
#include <pwd.h>
#include <sys/fsuid.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

namespace Platform::RootEnvironment
{
namespace
{

TEST(RootEnvironmentTest, TheDisplayLocaleTerminalAndWhoStartedItAreKept)
{
    for (const char* name : {"DISPLAY",
                             "WAYLAND_DISPLAY",
                             "XAUTHORITY",
                             "XDG_RUNTIME_DIR",
                             "LANG",
                             "LC_ALL",
                             "LC_TIME",
                             "TERM",
                             "SUDO_UID",
                             "PKEXEC_UID",
                             "DOAS_USER",
                             "TASKSMACK_LOG_LEVEL",
                             "TASKSMACK_SCREENSHOT"})
    {
        EXPECT_TRUE(isKept(name)) << name;
    }
    // The ones a list of bad names kept missing (#4158, #4159, #4179), and the user's folders.
    for (const char* name : {"GTK_MODULES",
                             "GIO_EXTRA_MODULES",
                             "GDK_PIXBUF_MODULE_FILE",
                             "PYTHONPATH",
                             "SDL_OPENGL_LIBRARY",
                             "LIBGL_DRIVERS_PATH",
                             "DBUS_SESSION_BUS_ADDRESS",
                             "XDG_CONFIG_HOME",
                             "XDG_DATA_HOME",
                             "TMPDIR",
                             "LD_PRELOAD",
                             "display",
                             "lc_all",
                             ""})
    {
        EXPECT_FALSE(isKept(name)) << name;
    }
}

/// A fake environment's operations, recording every unset and set.
struct Recorder
{
    std::vector<std::string> unset;
    std::map<std::string, std::string> set;
    std::string failSet; ///< a name whose set fails
    [[nodiscard]] Operations operations()
    {
        return Operations{
            .unset =
                [this](const std::string& name)
            {
                unset.push_back(name);
                return true;
            },
            .set =
                [this](const std::string& name, const std::string& value)
            {
                if (name == failSet)
                {
                    return false;
                }
                set[name] = value;
                return true;
            },
        };
    }
};

TEST(RootEnvironmentTest, EverythingElseGoesAndRootsValuesReplaceTheUsers)
{
    const std::array<const char*, 12> environment{
        "DISPLAY=:0",
        "GTK_MODULES=/home/me/evil",
        "PATH=/home/me/bin:/usr/bin",
        "HOME=/home/me",
        "PYTHONPATH=/home/me/py",
        "LC_ALL=C.UTF-8",
        "SUDO_UID=1000",
        "XDG_DATA_DIRS=/home/me/x:/usr/share",
        "XDG_RUNTIME_DIR=/run/user/1000",
        "WAYLAND_DISPLAY=wayland-0",
        "NOVALUE",
        nullptr,
    };
    Recorder recorder;
    const std::vector<std::string> removed =
        applyTo(environment.data(),
                RootValues{.home = "/root", .runtimeDir = "/run/user/0", .xauthority = "/run/user/0/tasksmack-xauthority"},
                recorder.operations());
    EXPECT_EQ(removed, (std::vector<std::string>{"GTK_MODULES", "PYTHONPATH", "NOVALUE"}));
    for (const char* kept : {"DISPLAY", "LC_ALL", "SUDO_UID"})
    {
        EXPECT_EQ(std::ranges::find(recorder.unset, kept), recorder.unset.end()) << kept << " is kept, never unset";
    }
    EXPECT_EQ(recorder.set.at("PATH"), std::string(ROOT_PATH)) << "#4159: never the user's PATH";
    EXPECT_EQ(recorder.set.at("HOME"), "/root");
    EXPECT_EQ(recorder.set.at("XDG_DATA_DIRS"), std::string(ROOT_DATA_DIRS)) << "the #4187 review: Vulkan layers, schemas";
    EXPECT_EQ(recorder.set.at("WAYLAND_DISPLAY"), "/run/user/1000/wayland-0") << "the user's socket, by its absolute path";
    EXPECT_EQ(recorder.set.at("XDG_RUNTIME_DIR"), "/run/user/0") << "root's own, where dconf and the like write";
    EXPECT_EQ(recorder.set.at("XAUTHORITY"), "/run/user/0/tasksmack-xauthority")
        << "root's own copy of the user's cookie, never a file the user names (the second #4187 review)";
}

// #4764: a root session has no session bus. With none named, SDL's libdbus autolaunched one on X11 (dbus-launch, as root),
// which outlived TaskSmack; the user's own (sudo -E, pkexec) is never root's either.
TEST(RootEnvironmentTest, TheSessionBusIsDisabledNeverTheUsersNorAutolaunched)
{
    for (const bool userHadOne : {false, true})
    {
        std::vector<const char*> environment{"DISPLAY=:0"};
        if (userHadOne)
        {
            environment.push_back("DBUS_SESSION_BUS_ADDRESS=unix:path=/run/user/1000/bus");
        }
        environment.push_back(nullptr);
        Recorder recorder;
        const std::vector<std::string> removed = applyTo(
            environment.data(), RootValues{.home = "/root", .runtimeDir = std::nullopt, .xauthority = std::nullopt}, recorder.operations());
        EXPECT_EQ(recorder.set.at("DBUS_SESSION_BUS_ADDRESS"), std::string(NO_SESSION_BUS)) << userHadOne;
        EXPECT_EQ(std::ranges::find(removed, "DBUS_SESSION_BUS_ADDRESS") != removed.end(), userHadOne)
            << "the user's own address is dropped, and logged as dropped";
    }
}

// #4666: the process's own PATH is the one applyToThisProcess() works out (ROOT_PATH's root-only folders), not ROOT_PATH
// itself: a /usr/local another account may write is left out of what SDL's zenity lookup searches.
TEST(RootEnvironmentTest, PathIsTheOneGivenSoAnUntrustedUsrLocalIsLeftOut)
{
    const std::array<const char*, 3> environment{"PATH=/home/me/bin:/usr/bin", "DISPLAY=:0", nullptr};
    Recorder recorder;
    static_cast<void>(
        applyTo(environment.data(),
                RootValues{.home = "/root", .runtimeDir = std::nullopt, .xauthority = std::nullopt, .path = "/usr/sbin:/usr/bin"},
                recorder.operations()));
    EXPECT_EQ(recorder.set.at("PATH"), "/usr/sbin:/usr/bin");
}

TEST(RootEnvironmentTest, UnknownRootValuesAndAFailedSetUnsetRatherThanKeepTheUsers)
{
    const std::array<const char*, 5> environment{"DISPLAY=:0", "HOME=/home/me", "XDG_RUNTIME_DIR=/run/user/1000", "XAUTHORITY=/x", nullptr};
    Recorder recorder;
    recorder.failSet = "PATH";
    const std::vector<std::string> removed =
        applyTo(environment.data(),
                RootValues{.home = std::nullopt, .runtimeDir = std::nullopt, .xauthority = std::nullopt},
                recorder.operations());
    EXPECT_TRUE(removed.empty());
    for (const char* name : {"XDG_RUNTIME_DIR", "HOME", "PATH", "XAUTHORITY"})
    {
        EXPECT_NE(std::ranges::find(recorder.unset, name), recorder.unset.end()) << name << " unset, not left the user's";
    }
    EXPECT_FALSE(recorder.set.contains("XAUTHORITY")) << "with DISPLAY set, a user-named Xauthority goes when root has no copy";
    // Every replaced name is unset before it's set: no duplicate entry survives.
    EXPECT_NE(std::ranges::find(recorder.unset, "XDG_DATA_DIRS"), recorder.unset.end());
}

TEST(RootEnvironmentTest, OnlyALocaleNameNotAPathIsKept)
{
    // #4256: as sudo's env_check, a locale value with "/" or "%", or starting with ".", goes; glibc could take it as a
    // path to locale data the user chose.
    for (const char* name : {"LANG", "LANGUAGE", "LC_ALL", "LC_MESSAGES", "TASKSMACK_LOCALE"})
    {
        EXPECT_TRUE(isLocaleVariable(name)) << name;
    }
    EXPECT_FALSE(isLocaleVariable("LANGS"));
    EXPECT_FALSE(isLocaleVariable("TASKSMACK_DEMO"));
    for (const char* value : {"en_US.UTF-8", "C.UTF-8", "C", "de_DE@euro", "en_GB:en", ""})
    {
        EXPECT_TRUE(isSafeLocale(value)) << value;
    }
    for (const char* value : {"/home/alice/loc", "../../home/alice/loc", ".hidden", "en_US%2F", "C/../x"})
    {
        EXPECT_FALSE(isSafeLocale(value)) << value;
    }
    EXPECT_FALSE(isSafeLocale(" .evil")) << "trimmed first, as the override reader trims it";
    EXPECT_TRUE(isLocaleVariable("TERM"));
    EXPECT_TRUE(isLocaleVariable("COLORTERM"));
    const std::array<const char*, 9> environment{"LANG=en_US.UTF-8",
                                                 "LC_ALL=/home/alice/loc",
                                                 "LANGUAGE=../x",
                                                 "TASKSMACK_LOCALE=.evil",
                                                 "LC_CTYPE=/x",
                                                 "TERM=/home/alice/t",
                                                 "LC_TIME=en%x",
                                                 "LC_ALL=C",
                                                 nullptr};
    Recorder recorder;
    const std::vector<std::string> removed = applyTo(environment.data(), RootValues{}, recorder.operations());
    for (const char* name : {"LC_ALL", "LANGUAGE", "TASKSMACK_LOCALE", "LC_CTYPE", "TERM", "LC_TIME"})
    {
        EXPECT_NE(std::ranges::find(recorder.unset, name), recorder.unset.end()) << name << " is unset";
    }
    EXPECT_EQ(std::ranges::find(recorder.unset, "LANG"), recorder.unset.end()) << "a plain LANG stays";
    EXPECT_NE(std::ranges::find(removed, "LC_ALL"), removed.end())
        << "a safe LC_ALL beside an unsafe one: the name is unset, every copy (unsetenv)";
}

TEST(RootEnvironmentTest, AnEntryWithNoNameIsLeftAlone)
{
    // "=value" names nothing: there is no variable to unset, and unsetenv("") would fail.
    const std::array<const char*, 3> environment{"=C:", "DISPLAY=:0", nullptr};
    Recorder recorder;
    const std::vector<std::string> removed = applyTo(environment.data(), RootValues{}, recorder.operations());
    EXPECT_EQ(std::ranges::find(recorder.unset, ""), recorder.unset.end());
    EXPECT_EQ(std::ranges::find(removed, ""), removed.end());
}

TEST(RootEnvironmentTest, OnlyAPlainOrZoneinfoTimeZoneIsKept)
{
    for (const char* tz : {"UTC", "Europe/Paris", ":Europe/Paris", "/usr/share/zoneinfo/UTC", ":/usr/share/zoneinfo/Asia/Tokyo"})
    {
        EXPECT_TRUE(isSafeTimeZone(tz)) << tz;
    }
    for (const char* tz : {"/home/u/f", ":../../../home/u/f", "/usr/share/zoneinfo/../../../home/u/f", "/etc/localtime"})
    {
        EXPECT_FALSE(isSafeTimeZone(tz)) << tz;
    }
    const std::array<const char*, 2> environment{"TZ=/home/u/f", nullptr};
    Recorder recorder;
    EXPECT_EQ(applyTo(environment.data(), RootValues{}, recorder.operations()), (std::vector<std::string>{"TZ"}));
}

/// A scratch folder of this test's own, removed afterwards.
class XauthorityCopyTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        m_Dir = std::filesystem::temp_directory_path() / ("tasksmack-xauthority-4255-" + std::to_string(::getpid()) + "-" +
                                                          ::testing::UnitTest::GetInstance()->current_test_info()->name());
        std::filesystem::remove_all(m_Dir);
        ASSERT_TRUE(std::filesystem::create_directory(m_Dir));
    }
    void TearDown() override
    {
        std::error_code error;
        std::filesystem::remove_all(m_Dir, error);
    }
    [[nodiscard]] std::filesystem::path write(const char* name, const std::string& text) const
    {
        const std::filesystem::path path = m_Dir / name;
        std::ofstream(path) << text;
        return path;
    }
    std::filesystem::path m_Dir;
};

TEST_F(XauthorityCopyTest, OnlyARegularFileOfTheOwnersWithinTheLimitIsRead)
{
    // #4255: the checks that keep root from copying another account's cookie (the second #4187 review).
    const std::filesystem::path cookie = write("cookie", "MIT-MAGIC-COOKIE-1 0123");
    const int fd = ::open(cookie.c_str(), O_RDONLY | O_CLOEXEC);
    ASSERT_GE(fd, 0);
    EXPECT_EQ(readOwnedFile(fd, ::geteuid(), MOST_XAUTHORITY_BYTES), "MIT-MAGIC-COOKIE-1 0123");
    EXPECT_EQ(readOwnedFile(fd, ::geteuid() + 1, MOST_XAUTHORITY_BYTES), std::nullopt) << "another uid's file";
    EXPECT_EQ(readOwnedFile(fd, ::geteuid(), 4), std::nullopt) << "over the limit";
    ::close(fd);
    const int folder = ::open(m_Dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    ASSERT_GE(folder, 0);
    EXPECT_EQ(readOwnedFile(folder, ::geteuid(), MOST_XAUTHORITY_BYTES), std::nullopt) << "a folder";
    ::close(folder);
    const std::filesystem::path fifo = m_Dir / "fifo";
    ASSERT_EQ(::mkfifo(fifo.c_str(), S_IRUSR | S_IWUSR), 0);
    const int pipe = ::open(fifo.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    ASSERT_GE(pipe, 0);
    EXPECT_EQ(readOwnedFile(pipe, ::geteuid(), MOST_XAUTHORITY_BYTES), std::nullopt) << "a FIFO";
    ::close(pipe);
}

// #4667: each session gets a copy of its own, so a second user's root session can't rewrite the first one's cookies.
TEST_F(XauthorityCopyTest, EachSessionWritesACopyOfItsOwnThatNoOtherSessionTouches)
{
    const auto read = [](const std::string& path)
    {
        std::ifstream in(path);
        return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    };
    const std::optional<std::string> alice = writeXauthorityCopy(m_Dir.string(), 1000, "alice's cookie");
    const std::optional<std::string> bob = writeXauthorityCopy(m_Dir.string(), 1001, "bob's cookie");
    const std::optional<std::string> aliceAgain = writeXauthorityCopy(m_Dir.string(), 1000, "alice's other cookie");
    ASSERT_TRUE(alice.has_value() && bob.has_value() && aliceAgain.has_value());
    EXPECT_NE(*alice, *bob);
    EXPECT_NE(*alice, *aliceAgain) << "the same user's second session too: never a file another session reads";
    EXPECT_TRUE(std::filesystem::path(*alice).filename().string().starts_with("tasksmack-xauthority-1000-")) << *alice;
    EXPECT_EQ(read(*alice), "alice's cookie") << "untouched by the sessions after it";
    EXPECT_EQ(read(*bob), "bob's cookie");
    EXPECT_EQ(read(*aliceAgain), "alice's other cookie");
    struct stat info = {};
    ASSERT_EQ(::stat(alice->c_str(), &info), 0);
    EXPECT_EQ(info.st_mode & 0777U, 0600U);
    EXPECT_EQ(writeXauthorityCopy((m_Dir / "missing").string(), 1000, "x"), std::nullopt) << "no folder, no copy";
}

TEST_F(XauthorityCopyTest, TheSessionsCopyIsRemovedWhenItExits)
{
    const std::optional<std::string> copy = writeXauthorityCopy(m_Dir.string(), 1000, "cookie");
    ASSERT_TRUE(copy.has_value());
    // In a child process (a death test forks), so this process's own exit handlers are left alone.
    EXPECT_EXIT(
        {
            removeAtExit(*copy);
            std::exit(0);
        },
        ::testing::ExitedWithCode(0),
        "");
    EXPECT_FALSE(std::filesystem::exists(*copy)) << "removed by the exit handler";
}

TEST_F(XauthorityCopyTest, OpenAsUserRefusesALinkAndNeverBlocksOnAFifo)
{
    // The real openAsUser(), as this test's own uid: setfsuid to it and back is allowed unprivileged.
    const std::filesystem::path cookie = write("cookie", "x");
    const int file = openAsUser(cookie.string(), ::geteuid());
    EXPECT_GE(file, 0);
    if (file >= 0)
    {
        ::close(file);
    }
    std::filesystem::create_symlink(cookie, m_Dir / "link");
    EXPECT_EQ(openAsUser((m_Dir / "link").string(), ::geteuid()), -1) << "a link is never followed";
    const std::filesystem::path fifo = m_Dir / "fifo";
    ASSERT_EQ(::mkfifo(fifo.c_str(), S_IRUSR | S_IWUSR), 0);
    const int pipe = openAsUser(fifo.string(), ::geteuid()); // returns at once: O_NONBLOCK
    EXPECT_GE(pipe, 0);
    if (pipe >= 0)
    {
        ::close(pipe);
    }
    EXPECT_EQ(::setfsuid(static_cast<uid_t>(-1)), static_cast<int>(::geteuid())) << "the ids are put back";
}

TEST_F(XauthorityCopyTest, AFileThatGrowsWhileReadIsRefused)
{
    // A /proc file reports size 0 to fstat() and reads longer: the size check passes, the read must still stop at the limit.
    const int status = ::open("/proc/self/status", O_RDONLY | O_CLOEXEC);
    ASSERT_GE(status, 0);
    EXPECT_EQ(readOwnedFile(status, ::geteuid(), 16), std::nullopt) << "grew past 16 bytes while being read";
    ::close(status);
}

TEST_F(XauthorityCopyTest, OpenAsUserRefusesAnAccountThatDoesntExist)
{
    const std::filesystem::path cookie = write("cookie", "x");
    constexpr uid_t NO_SUCH_ACCOUNT = 4000000123U; // no passwd entry has it
    ASSERT_EQ(::getpwuid(NO_SUCH_ACCOUNT), nullptr);
    EXPECT_EQ(openAsUser(cookie.string(), NO_SUCH_ACCOUNT), -1);
}

// A copy that can't be written whole (here a file-size limit, as a full /run would) is removed, never left half written.
TEST_F(XauthorityCopyTest, ACopyWrittenOnlyInPartIsRemoved)
{
    const pid_t child = ::fork();
    ASSERT_GE(child, 0);
    if (child == 0)
    {
        // The limit makes write() fail with EFBIG past 4 bytes; SIGXFSZ ignored, so it's the error, not the signal.
        static_cast<void>(std::signal(SIGXFSZ, SIG_IGN));
        // Only the soft limit is lowered: the inherited hard one stays, as an unprivileged process can't raise it.
        rlimit small{};
        if (::getrlimit(RLIMIT_FSIZE, &small) != 0)
        {
            ::_exit(2);
        }
        small.rlim_cur = std::min<rlim_t>(4, small.rlim_max);
        if (::setrlimit(RLIMIT_FSIZE, &small) != 0)
        {
            ::_exit(2);
        }
        const bool refused = !writeXauthorityCopy(m_Dir.string(), 1000, std::string(64, 'c')).has_value();
        ::_exit(refused ? 0 : 1);
    }
    int result = 0;
    ASSERT_EQ(::waitpid(child, &result, 0), child);
    ASSERT_TRUE(WIFEXITED(result));
    EXPECT_EQ(WEXITSTATUS(result), 0) << "1: a partial copy was returned; 2: the limit couldn't be set";
    EXPECT_TRUE(std::filesystem::is_empty(m_Dir)) << "the partly written copy was removed";
}

TEST_F(XauthorityCopyTest, TheCopysFolderMustBeTheOwnersAndPrivate)
{
    std::filesystem::permissions(m_Dir, std::filesystem::perms::owner_all);
    EXPECT_TRUE(isPrivateFolderOf(m_Dir.string(), ::geteuid()));
    EXPECT_FALSE(isPrivateFolderOf(m_Dir.string(), ::geteuid() + 1)) << "someone else's";
    std::filesystem::permissions(m_Dir, std::filesystem::perms::owner_all | std::filesystem::perms::group_read);
    EXPECT_FALSE(isPrivateFolderOf(m_Dir.string(), ::geteuid())) << "the group may read it";
    std::filesystem::permissions(m_Dir, std::filesystem::perms::owner_all);
    std::filesystem::create_directory_symlink(m_Dir, m_Dir.string() + "-link");
    EXPECT_FALSE(isPrivateFolderOf(m_Dir.string() + "-link", ::geteuid())) << "a link to it";
    std::filesystem::remove(m_Dir.string() + "-link");
}

TEST(RootEnvironmentTest, AnUnsetUserSideValueIsRecordedSoThatChildGetsNone)
{
    // #4259: after ssh -X or startx, then sudo, XAUTHORITY was unset on the user side; the child got root's private copy.
    const auto values = userSideValuesFrom([](std::string_view name) -> std::optional<std::string>
                                           { return name == "PATH" ? std::optional<std::string>("/usr/bin") : std::nullopt; });
    EXPECT_EQ(values.at("PATH"), "/usr/bin");
    ASSERT_TRUE(values.contains("XAUTHORITY"));
    EXPECT_EQ(values.at("XAUTHORITY"), std::nullopt);
    EXPECT_FALSE(values.contains("XDG_DATA_DIRS")) << "an unset one other than XAUTHORITY falls back to the process's";
    auto& live = SessionUser::userSideValues();
    const auto saved = live;
    live = values;
    EXPECT_EQ(SessionUser::userSideVariable("XAUTHORITY"), std::nullopt) << "not the process's own (root's copy)";
    live = saved;
}

/// As root only (CI's root pass, tools/common.sh root_test_filter): the real setfsuid switch to another account.
TEST(RootEnvironmentRootTest, OpenAsUserOpensOnlyWhatThatUserCould)
{
    if (::geteuid() != 0)
    {
        GTEST_SKIP() << "needs root";
    }
    // Under /tmp itself, not temp_directory_path(): CI's TMPDIR is under /home/runner, which nobody can't pass through, so
    // every open as nobody would fail there for a reason that isn't the file's (the #4286 CI run).
    const std::filesystem::path dir = std::filesystem::path("/tmp") / ("tasksmack-xauth-root-" + std::to_string(::getpid()));
    std::filesystem::create_directories(dir);
    // Another account to switch to: the one sudo names (CI's runner user), else nobody. A uid the kernel can't switch the
    // filesystem uid to (unmapped in a container's user namespace, say) skips, rather than pass or fail on it (#4286 CI).
    uid_t account = 65534;
    // NOLINTNEXTLINE(concurrency-mt-unsafe) - a test, one thread
    if (const char* sudoUid = std::getenv("SUDO_UID"); sudoUid != nullptr && std::atoi(sudoUid) > 0)
    {
        account = static_cast<uid_t>(std::atoi(sudoUid));
    }
    if (::getpwuid(account) == nullptr)
    {
        GTEST_SKIP() << "no passwd entry for uid " << account;
    }
    static_cast<void>(::setfsuid(account));
    const bool canSwitch = ::setfsuid(static_cast<uid_t>(-1)) == static_cast<int>(account);
    static_cast<void>(::setfsuid(0));
    if (!canSwitch)
    {
        GTEST_SKIP() << "the filesystem uid can't be switched to " << account << " here";
    }
    // A folder every account may pass through but not list, so only the files' own modes decide (the #4286 review). Group
    // execute too: setfsuid() leaves root's supplementary groups (group 0 among them), so the kernel judges a root-group
    // folder by its group bits, not its other bits; without g+x it refused the account its own file (the #4286 CI run).
    std::filesystem::permissions(
        dir, std::filesystem::perms::owner_all | std::filesystem::perms::group_exec | std::filesystem::perms::others_exec);
    const std::filesystem::path rootOnly = dir / "root-only";
    std::ofstream(rootOnly) << "secret";
    std::filesystem::permissions(rootOnly, std::filesystem::perms::owner_read | std::filesystem::perms::owner_write);
    const int asRoot = openAsUser(rootOnly.string(), 0);
    EXPECT_GE(asRoot, 0) << "root may: so a -1 below comes from the switch";
    if (asRoot >= 0)
    {
        ::close(asRoot);
    }
    EXPECT_EQ(openAsUser(rootOnly.string(), account), -1) << "that account may not read root's 0600 file";
    const std::filesystem::path nobodys = dir / "nobodys";
    std::ofstream(nobodys) << "cookie";
    ASSERT_EQ(::chown(nobodys.c_str(), account, static_cast<gid_t>(-1)), 0);
    std::filesystem::permissions(nobodys, std::filesystem::perms::owner_read | std::filesystem::perms::owner_write);
    // Whether the kernel lets that account open its own file here at all, with only the filesystem uid switched. CI's
    // root pass refused it (the #4286 run) for a reason the test can't see; then the switch is untestable here, and the
    // errno says why. When the kernel allows it, openAsUser() must too, or the test fails.
    static_cast<void>(::setfsuid(account));
    // POSIX open() is variadic
    const int direct = ::open(nobodys.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    const int directError = errno;
    static_cast<void>(::setfsuid(0));
    if (direct < 0)
    {
        std::filesystem::remove_all(dir);
        GTEST_SKIP() << "with the filesystem uid " << account
                     << ", the kernel refuses its own 0600 file here: " << std::system_category().message(directError);
    }
    ::close(direct);
    const int own = openAsUser(nobodys.string(), account);
    ASSERT_GE(own, 0) << "that account may read its own 0600 file";
    EXPECT_EQ(readOwnedFile(own, account, MOST_XAUTHORITY_BYTES), "cookie");
    ::close(own);
    EXPECT_EQ(::setfsuid(static_cast<uid_t>(-1)), 0) << "root's filesystem uid is back";
    EXPECT_EQ(::setfsgid(static_cast<gid_t>(-1)), 0) << "and its group";
    std::error_code error;
    std::filesystem::remove_all(dir, error);
}
/// A root session sudo started, for one test: the environment and the user's recorded values are put back after it. The
/// cookie file is the invoking user's, in a folder of theirs.
class SudoSession
{
  public:
    SudoSession() : m_UserSideValues(SessionUser::userSideValues())
    {
        for (const char* const* entry = environ; *entry != nullptr; ++entry)
        {
            m_Environment.emplace_back(*entry);
        }
        const std::string sudoUid = SessionUser::processVariable("SUDO_UID").value_or("");
        std::from_chars(sudoUid.data(), sudoUid.data() + sudoUid.size(), m_User);
        if (::mkdtemp(m_Dir.data()) == nullptr)
        {
            return;
        }
        std::ofstream(cookie()) << COOKIE;
        m_Ready = m_User != 0 && ::chown(m_Dir.c_str(), m_User, 0) == 0 && ::chown(cookie().c_str(), m_User, 0) == 0;
        // Open to every account, so whose the file is decides, not who can reach it.
        m_Ready = m_Ready && ::chmod(m_Dir.c_str(), 0755) == 0 && ::chmod(cookie().c_str(), 0644) == 0;
        // sudo alone says who started it, until a test says otherwise
        ::unsetenv("PKEXEC_UID");
        ::unsetenv("DOAS_USER");
        set("DISPLAY", ":99");
        set("XAUTHORITY", cookie().string());
    }
    ~SudoSession()
    {
        if (const std::optional<std::string> copy = xauthority(); copy.has_value() && copy->contains("/tasksmack-xauthority-"))
        {
            ::unlink(copy->c_str());
        }
        std::error_code ec;
        std::filesystem::remove_all(m_Dir, ec);
        ::clearenv();
        for (const std::string& entry : m_Environment)
        {
            const std::size_t equals = entry.find('=');
            set(entry.substr(0, equals), entry.substr(equals + 1));
        }
        SessionUser::userSideValues() = m_UserSideValues;
    }
    SudoSession(const SudoSession&) = delete;
    SudoSession& operator=(const SudoSession&) = delete;
    SudoSession(SudoSession&&) = delete;
    SudoSession& operator=(SudoSession&&) = delete;

    static constexpr std::string_view COOKIE = "MIT-MAGIC-COOKIE-1 0123";

    /// Whether sudo said who started it, and the cookie file could be made theirs.
    [[nodiscard]] bool ready() const
    {
        return m_Ready;
    }
    [[nodiscard]] uid_t user() const
    {
        return m_User;
    }
    [[nodiscard]] std::filesystem::path cookie() const
    {
        return std::filesystem::path(m_Dir) / "cookie";
    }
    /// Makes the cookie file @p uid's; whether that account can then open it.
    [[nodiscard]] bool giveCookieTo(uid_t uid) const
    {
        const int file = ::chown(cookie().c_str(), uid, 0) == 0 ? openAsUser(cookie().string(), uid) : -1;
        return file >= 0 && ::close(file) == 0;
    }
    static void set(const std::string& name, const std::string& value)
    {
        ::setenv(name.c_str(), value.c_str(), 1);
    }
    /// The XAUTHORITY this process has now.
    [[nodiscard]] static std::optional<std::string> xauthority()
    {
        return SessionUser::processVariable("XAUTHORITY");
    }

  private:
    std::map<std::string, std::optional<std::string>, std::less<>> m_UserSideValues;
    std::vector<std::string> m_Environment;
    // In /tmp, not TMPDIR: CI's is under /home/runner, which another account can't pass through, and then that, not the
    // check a test is about, would keep the cookie from being copied.
    std::string m_Dir = "/tmp/tasksmack-root-xauthority-XXXXXX";
    uid_t m_User = 0;
    bool m_Ready = false;
};

/// Why a test of SudoSession can't run here, or nullopt in CI's root pass.
std::optional<std::string> noSudoSessionReason()
{
    return ::geteuid() == 0 ? ::TestSupport::ciRealSystemSkipReason()
                            : std::optional<std::string>("needs root: CI runs this suite under sudo");
}

/// As root only (CI's root pass, tools/common.sh root_test_filter), as all of these: they replace the environment and
/// write in root's runtime folder.
TEST(RootEnvironmentRootTest, TheInvokingUsersCookieIsCopiedForRootAlone)
{
    if (const std::optional<std::string> reason = noSudoSessionReason(); reason.has_value())
    {
        GTEST_SKIP() << *reason;
    }
    const SudoSession session;
    ASSERT_TRUE(session.ready());
    applyToThisProcess(true);

    const std::optional<std::string> copy = SudoSession::xauthority();
    ASSERT_TRUE(copy.has_value());
    EXPECT_NE(*copy, session.cookie().string()) << "never the user's own file";
    std::ifstream in(*copy);
    EXPECT_EQ(std::string(std::istreambuf_iterator<char>(in), {}), SudoSession::COOKIE);
    struct stat info = {};
    ASSERT_EQ(::lstat(copy->c_str(), &info), 0);
    EXPECT_EQ(info.st_uid, 0U);
    EXPECT_EQ(info.st_mode & 07777U, 0600U);
    EXPECT_EQ(SessionUser::userSideVariable("XAUTHORITY"), session.cookie().string()) << "programs started as the user get theirs";
    EXPECT_EQ(SessionUser::processVariable("DBUS_SESSION_BUS_ADDRESS"), std::string(NO_SESSION_BUS));
}

TEST(RootEnvironmentRootTest, ACookieFileThatIsNotTheInvokingUsersIsNotCopied)
{
    if (const std::optional<std::string> reason = noSudoSessionReason(); reason.has_value())
    {
        GTEST_SKIP() << *reason;
    }
    {
        const SudoSession session;
        ASSERT_TRUE(session.ready());
        ASSERT_EQ(::chown(session.cookie().c_str(), 0, 0), 0);
        ASSERT_EQ(::chmod(session.cookie().c_str(), 0644), 0); // the user may read it: whose it is decides
        applyToThisProcess(true);
        EXPECT_EQ(SudoSession::xauthority(), std::nullopt) << "root's";
    }
    {
        const SudoSession session;
        ASSERT_TRUE(session.ready());
        const std::string link = session.cookie().string() + "-link";
        ASSERT_EQ(::symlink(session.cookie().c_str(), link.c_str()), 0);
        SudoSession::set("XAUTHORITY", link);
        applyToThisProcess(true);
        EXPECT_EQ(SudoSession::xauthority(), std::nullopt) << "a link, even to their own";
    }
    {
        const SudoSession session;
        ASSERT_TRUE(session.ready());
        std::ofstream(session.cookie(), std::ios::trunc).close();
        applyToThisProcess(true);
        EXPECT_EQ(SudoSession::xauthority(), std::nullopt) << "an empty one";
    }
}

/// #4186: who started the session is believed only when a process of theirs is above this one.
TEST(RootEnvironmentRootTest, NoCookieIsCopiedForAUserWhoDidNotStartTheSession)
{
    if (const std::optional<std::string> reason = noSudoSessionReason(); reason.has_value())
    {
        GTEST_SKIP() << *reason;
    }
    // Each cookie is one that would be copied, were the claim believed: the check on the claim is all that refuses it.
    {
        const SudoSession session;
        ASSERT_TRUE(session.ready());
        ASSERT_TRUE(session.giveCookieTo(1));
        SudoSession::set("SUDO_UID", "1");
        applyToThisProcess(true);
        EXPECT_EQ(SudoSession::xauthority(), std::nullopt) << "another account";
    }
    {
        const SudoSession session;
        ASSERT_TRUE(session.ready());
        SudoSession::set("SUDO_UID", std::to_string(session.user()) + "x");
        applyToThisProcess(true);
        EXPECT_EQ(SudoSession::xauthority(), std::nullopt) << "not a number";
    }
    {
        const SudoSession session;
        ASSERT_TRUE(session.ready());
        ::unsetenv("SUDO_UID");
        applyToThisProcess(true);
        EXPECT_EQ(SudoSession::xauthority(), std::nullopt) << "no one named, as under su";
    }
}

TEST(RootEnvironmentRootTest, DoasNamesTheInvokingUserByName)
{
    if (const std::optional<std::string> reason = noSudoSessionReason(); reason.has_value())
    {
        GTEST_SKIP() << *reason;
    }
    for (const bool invoker : {true, false})
    {
        const SudoSession session;
        ASSERT_TRUE(session.ready());
        const passwd* account = ::getpwuid(invoker ? session.user() : 1);
        ASSERT_NE(account, nullptr);
        const std::string name = account->pw_name;
        ASSERT_TRUE(session.giveCookieTo(account->pw_uid));
        ::unsetenv("SUDO_UID");
        SudoSession::set("DOAS_USER", name);
        applyToThisProcess(true);
        EXPECT_EQ(SudoSession::xauthority().has_value(), invoker) << name;
    }
}

// #4811: the session's Xauthority copy is removed when TaskSmack exits, unless a root program it started may still open
// windows with it (keepCopyAfterExit(), which DetachedSpawn calls for a root child). Each case runs in a child process,
// whose real exit runs the atexit handler.
TEST(RootEnvironmentTest, TheXauthorityCopyOutlivesTaskSmackOnlyWhenARootProgramMayNeedIt)
{
    const std::filesystem::path dir = std::filesystem::temp_directory_path() / ("ts_xauth_exit_" + std::to_string(::getpid()));
    std::filesystem::create_directories(dir);
    const auto copyAfterExit = [&dir](bool rootProgramStarted) -> std::string
    {
        std::array<int, 2> fds{};
        if (::pipe(fds.data()) != 0)
        {
            return "";
        }
        const pid_t child = ::fork();
        if (child == 0)
        {
            ::close(fds[0]);
            const std::optional<std::string> copy = writeXauthorityCopy(dir.string(), ::getuid(), "cookie");
            if (copy.has_value())
            {
                removeAtExit(*copy);
                if (rootProgramStarted)
                {
                    keepCopyAfterExit();
                }
                static_cast<void>(::write(fds[1], copy->data(), copy->size()));
            }
            ::close(fds[1]);
            std::exit(0); // NOLINT(concurrency-mt-unsafe) - the child's normal exit runs the atexit handler under test
        }
        ::close(fds[1]);
        std::string path(4096, '\0');
        const auto got = ::read(fds[0], path.data(), path.size());
        ::close(fds[0]);
        int status = 0;
        static_cast<void>(::waitpid(child, &status, 0));
        path.resize(got > 0 ? static_cast<std::size_t>(got) : 0);
        return path;
    };

    const std::string removed = copyAfterExit(false);
    ASSERT_FALSE(removed.empty());
    EXPECT_FALSE(std::filesystem::exists(removed)) << "no root program started: removed at exit (#4667)";
    const std::string kept = copyAfterExit(true);
    ASSERT_FALSE(kept.empty());
    EXPECT_TRUE(std::filesystem::exists(kept)) << "a root program may still open windows with it";
    std::error_code error;
    std::filesystem::remove_all(dir, error);
}

} // namespace
} // namespace Platform::RootEnvironment
