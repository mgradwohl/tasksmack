#include "App/InstanceLock.h"
#include "Core/ConfigDirOverride.h"
#include "Domain/AllocationFailureHook.h"

#include <gtest/gtest.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
#include <new>
#include <optional>
#include <random>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

#ifndef _WIN32
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace App
{
namespace
{

/// TASKSMACK_CONFIG_DIR's value for @p dir: UTF-8, as SDL_getenv() returns it.
std::string envValue(const std::filesystem::path& dir)
{
    const auto utf8 = dir.u8string();
    return {utf8.begin(), utf8.end()};
}

/// A fresh directory per test, so parallel test processes never share a lock file.
class InstanceLockTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        std::random_device random;
        m_Dir = std::filesystem::temp_directory_path() / ("tasksmack_lock_" + std::to_string(random()) + std::to_string(random()));
        std::error_code ec;
        ASSERT_TRUE(std::filesystem::create_directories(m_Dir, ec)) << ec.message();
    }

    void TearDown() override
    {
        std::error_code ec;
        std::filesystem::remove_all(m_Dir, ec);
    }

    std::filesystem::path m_Dir;
};

// #2250: a launch the lock turned away must not exit 0, or a profiling script that launched it
// reports the "already running" box as a successful capture.
TEST(InstanceLockExitCodeTest, OnlyALockHeldByAnotherInstanceEndsTheLaunch)
{
    EXPECT_EQ(exitCodeForLockStatus(InstanceLock::Status::HeldByAnotherInstance), std::optional<int>(ALREADY_RUNNING_EXIT_CODE));
    EXPECT_EQ(exitCodeForLockStatus(InstanceLock::Status::Acquired), std::nullopt);
    // A lock that can't be taken at all doesn't stop TaskSmack starting.
    EXPECT_EQ(exitCodeForLockStatus(InstanceLock::Status::Unavailable), std::nullopt);
}

TEST(InstanceLockExitCodeTest, AlreadyRunningExitCodeIsDistinct)
{
    static_assert(ALREADY_RUNNING_EXIT_CODE != EXIT_SUCCESS);
    static_assert(ALREADY_RUNNING_EXIT_CODE != EXIT_FAILURE);
    static_assert(ALREADY_RUNNING_EXIT_CODE != 3); // abort() on Windows
    // 75 is what tools/profile-perf.sh, profile-heap.sh and profile-etw-common.ps1 look for.
    EXPECT_EQ(ALREADY_RUNNING_EXIT_CODE, 75);
}

// #4106: an elevated session whose own config folder was refused takes no lock there: nothing is opened or made, and
// TaskSmack starts anyway, as with any lock that can't be taken.
TEST(InstanceLockNotTakenTest, ALockNotTakenIsUnavailableAndSaysWhy)
{
    const InstanceLock lock(InstanceLock::NotTaken{.why = "this account's settings folder was refused"});
    EXPECT_EQ(lock.status(), InstanceLock::Status::Unavailable);
    EXPECT_EQ(lock.error(), "this account's settings folder was refused");
    EXPECT_EQ(exitCodeForLockStatus(lock.status()), std::nullopt) << "TaskSmack still starts";
}

TEST_F(InstanceLockTest, FirstInstanceAcquiresTheLock)
{
    const InstanceLock lock(m_Dir / "tasksmack.lock");
    EXPECT_EQ(lock.status(), InstanceLock::Status::Acquired);
    EXPECT_TRUE(lock.error().empty());
    EXPECT_TRUE(std::filesystem::exists(m_Dir / "tasksmack.lock"));
}

TEST_F(InstanceLockTest, SecondInstanceIsToldTaskSmackIsAlreadyRunning)
{
    // #1230: two instances saving one config could undo each other's settings change; the second
    // one must not start. A second lock in the same process opens its own file description, so it
    // conflicts exactly as another process's would.
    const InstanceLock first(m_Dir / "tasksmack.lock");
    ASSERT_EQ(first.status(), InstanceLock::Status::Acquired);

    const InstanceLock second(m_Dir / "tasksmack.lock");
    EXPECT_EQ(second.status(), InstanceLock::Status::HeldByAnotherInstance);
    EXPECT_TRUE(second.error().empty());
}

// #4756: deleting the lock file while an instance holds it must not let a second one in. Windows refuses the delete (no
// FILE_SHARE_DELETE); Linux allows it, and the folder's own lock still turns the second instance away.
TEST_F(InstanceLockTest, DeletingTheHeldLockFileDoesntLetASecondInstanceIn)
{
    const auto path = m_Dir / "tasksmack.lock";
    const InstanceLock first(path);
    ASSERT_EQ(first.status(), InstanceLock::Status::Acquired) << first.error();

    std::error_code ec;
    const bool removed = std::filesystem::remove(path, ec);
#ifdef _WIN32
    EXPECT_FALSE(removed) << "the held lock file was deleted";
#else
    EXPECT_TRUE(removed) << ec.message();
#endif

    const InstanceLock second(path);
    EXPECT_EQ(second.status(), InstanceLock::Status::HeldByAnotherInstance) << second.error();
}

#ifndef _WIN32
// The #4916 review: the folder is locked before the file is even opened, so a lock file swapped for a folder while
// another instance runs reads as that instance, not as a lock that's merely unavailable (which starts TaskSmack anyway).
TEST_F(InstanceLockTest, ALockFileSwappedForSomethingElseStillFindsTheRunningInstance)
{
    const auto path = m_Dir / "tasksmack.lock";
    const InstanceLock first(path);
    ASSERT_EQ(first.status(), InstanceLock::Status::Acquired) << first.error();
    ASSERT_TRUE(std::filesystem::remove(path));
    ASSERT_TRUE(std::filesystem::create_directory(path));
    const InstanceLock second(path);
    EXPECT_EQ(second.status(), InstanceLock::Status::HeldByAnotherInstance) << second.error();
}

// #5233: a constructor that throws has no destructor run, so a lock taken before the throw must be owned already. Every
// allocation the constructor makes is failed in turn, including those after the folder's lock is taken; after each
// throw, a new launch must still get the lock.
TEST_F(InstanceLockTest, AConstructorThatThrowsKeepsNoLock)
{
#ifdef TASKSMACK_NO_ALLOCATOR_HOOK
    GTEST_SKIP() << TASKSMACK_NO_ALLOCATOR_HOOK;
#else
    // A name longer than the standard library's small-string buffer, so taking the name after the folder's lock is
    // taken allocates too: the throw that path reaches is the one that leaked the folder's lock.
    const auto path = m_Dir / "tasksmack-instance-lock-with-a-long-name.lock";
    const auto sweep = [&path](const InstanceLock::Testing& testing)
    {
        int throws = 0;
        for (std::int64_t failing = 0; failing < 1000; ++failing)
        {
            SCOPED_TRACE(failing);
            try
            {
                TestSupport::armAllocationFailure(failing);
                const InstanceLock lock(path, testing);
                TestSupport::armAllocationFailure(-1);
                EXPECT_EQ(lock.status(), InstanceLock::Status::Acquired) << lock.error();
                break; // no allocation left to fail
            }
            catch (const std::bad_alloc&)
            {
                TestSupport::armAllocationFailure(-1);
                ++throws;
                const InstanceLock next(path);
                ASSERT_EQ(next.status(), InstanceLock::Status::Acquired) << "a lock taken before the throw was kept";
            }
        }
        EXPECT_GT(throws, 0);
    };
    {
        SCOPED_TRACE("default options");
        sweep({});
    }
    // The #5270 review: run as root for a user whose file can't be handed over, the constructor also builds a warning
    // after both locks are held, so a throw there must let the file's lock go too.
    if (::geteuid() != 0)
    {
        SCOPED_TRACE("as root, the hand-over failing");
        std::ofstream(path) << "";
        sweep(InstanceLock::Testing{.effectiveUid = 0, .failChown = true});
    }
#endif
}

// The #4916 review: an older TaskSmack locks only the file. A launch it turns away mustn't keep the folder's lock while
// its "already running" box is open, or the next launch is turned away after the older copy has gone.
TEST_F(InstanceLockTest, ALaunchTurnedAwayByAnOlderInstanceKeepsNoLock)
{
    const auto path = m_Dir / "tasksmack.lock";
    const int older = ::open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, S_IRUSR | S_IWUSR);
    ASSERT_GE(older, 0);
    ASSERT_EQ(::flock(older, LOCK_EX | LOCK_NB), 0);
    const InstanceLock turnedAway(path);
    EXPECT_EQ(turnedAway.status(), InstanceLock::Status::HeldByAnotherInstance);
    ::close(older); // the older copy exits; the turned-away one is still showing its box
    const InstanceLock next(path);
    EXPECT_EQ(next.status(), InstanceLock::Status::Acquired) << next.error();
}
#endif

TEST_F(InstanceLockTest, LockIsReleasedWhenTheInstanceEnds)
{
    {
        const InstanceLock first(m_Dir / "tasksmack.lock");
        ASSERT_EQ(first.status(), InstanceLock::Status::Acquired);
    }
    const InstanceLock next(m_Dir / "tasksmack.lock");
    EXPECT_EQ(next.status(), InstanceLock::Status::Acquired);
}

TEST_F(InstanceLockTest, LockFileLivesInTheConfigDirectory)
{
    EXPECT_EQ(instanceLockPath(m_Dir), m_Dir / "tasksmack.lock");
}

TEST_F(InstanceLockTest, ConfigDirOverrideMovesTheLock)
{
    // #1596: TASKSMACK_CONFIG_DIR moves the lock with config.toml; unset or blank leaves it alone.
    const auto platformDir = m_Dir / "platform";
    const auto overrideDir = m_Dir / "override";
    EXPECT_EQ(
        instanceLockPath(Core::ConfigDirOverride::resolve(Core::ConfigDirOverride::parse(envValue(overrideDir).c_str()), platformDir)),
        overrideDir / "tasksmack.lock");
    EXPECT_EQ(instanceLockPath(Core::ConfigDirOverride::resolve(Core::ConfigDirOverride::parse(nullptr), platformDir)),
              platformDir / "tasksmack.lock");
    EXPECT_EQ(instanceLockPath(Core::ConfigDirOverride::resolve(Core::ConfigDirOverride::parse(" "), platformDir)),
              platformDir / "tasksmack.lock");
}

TEST_F(InstanceLockTest, InstancesWithDifferentConfigDirectoriesBothRun)
{
    // #1596: a test launch with its own TASKSMACK_CONFIG_DIR starts while the user's TaskSmack runs,
    // and a second launch on either directory is still refused.
    const auto platformDir = m_Dir / "platform";
    const auto testDir = Core::ConfigDirOverride::resolve(Core::ConfigDirOverride::parse(envValue(m_Dir / "test").c_str()), platformDir);

    const InstanceLock user(instanceLockPath(platformDir));
    const InstanceLock test(instanceLockPath(testDir));
    EXPECT_EQ(user.status(), InstanceLock::Status::Acquired);
    EXPECT_EQ(test.status(), InstanceLock::Status::Acquired);

    const InstanceLock secondTest(instanceLockPath(testDir));
    EXPECT_EQ(secondTest.status(), InstanceLock::Status::HeldByAnotherInstance);
    const InstanceLock secondUser(instanceLockPath(platformDir));
    EXPECT_EQ(secondUser.status(), InstanceLock::Status::HeldByAnotherInstance);
}

TEST_F(InstanceLockTest, CreatesAMissingConfigDirectory)
{
    // First launch: the config directory doesn't exist yet.
    const auto nested = m_Dir / "new" / "tasksmack" / "tasksmack.lock";
    const InstanceLock lock(nested);
    EXPECT_EQ(lock.status(), InstanceLock::Status::Acquired);
    EXPECT_TRUE(std::filesystem::exists(nested));
}

#ifndef _WIN32
// #2437: root with the user's config directory (sudo -E) gives the directories it makes and the lock file
// to the owner of their nearest existing ancestor -- here this test's own user, so the handover works
// without root -- or the user's next normal run couldn't open the lock.
TEST_F(InstanceLockTest, AsRootWhatItCreatesGoesToTheConfigsUser)
{
    const auto nested = m_Dir / "made" / "tasksmack" / "tasksmack.lock";
    const InstanceLock lock(nested, InstanceLock::Testing{.effectiveUid = 0});
    EXPECT_EQ(lock.status(), InstanceLock::Status::Acquired);
    EXPECT_EQ(lock.error(), "");
    EXPECT_FALSE(lock.handOverWarning().has_value());
    struct stat home = {};
    struct stat made = {};
    struct stat file = {};
    ASSERT_EQ(::stat(m_Dir.c_str(), &home), 0);
    ASSERT_EQ(::stat((m_Dir / "made").c_str(), &made), 0);
    ASSERT_EQ(::stat(nested.c_str(), &file), 0);
    EXPECT_EQ(made.st_uid, home.st_uid);
    EXPECT_EQ(file.st_uid, home.st_uid);
}

// #2437: a handover that fails still takes the lock for this run, and says why the next run may not.
TEST_F(InstanceLockTest, AsRootAFailedHandOverStillLocksAndSaysWhy)
{
    const auto nested = m_Dir / "made" / "tasksmack.lock";
    const InstanceLock lock(nested, InstanceLock::Testing{.effectiveUid = 0, .failChown = true});
    EXPECT_EQ(lock.status(), InstanceLock::Status::Acquired);
    EXPECT_EQ(lock.error(), "") << "held: nothing for error() to explain";
    const std::string warning = lock.handOverWarning().value_or("");
    EXPECT_TRUE(warning.starts_with("couldn't give " + (m_Dir / "made").string())) << warning;
}

// #2437 (#2479): the main case is a config directory that already exists, so only the lock file itself is
// handed over. A failed handover of it is reported too: a lock file left root's would refuse the next run.
TEST_F(InstanceLockTest, AsRootAnExistingLockFileIsHandedOver)
{
    if (::geteuid() == 0)
    {
        GTEST_SKIP() << "as root the directory is root's own, so nothing is handed over";
    }
    const auto lockPath = m_Dir / "tasksmack.lock";
    std::ofstream(lockPath) << "";
    const InstanceLock lock(lockPath, InstanceLock::Testing{.effectiveUid = 0, .failChown = true});
    EXPECT_EQ(lock.status(), InstanceLock::Status::Acquired);
    const std::string warning = lock.handOverWarning().value_or("");
    EXPECT_TRUE(warning.starts_with("couldn't give " + lockPath.string())) << warning;
}

// #4156: run as root for a user, the lock's folder is never made, nor the lock opened, through a link of theirs.
TEST_F(InstanceLockTest, RunAsRootForAUserALinkOfTheUsersOnTheWayIsRefused)
{
    if (::geteuid() == 0)
    {
        GTEST_SKIP() << "as root, this test's own link is root's, which a root-for-a-user walk may follow";
    }
    const std::filesystem::path real = m_Dir / "real";
    std::filesystem::create_directory(real);
    std::filesystem::create_directory_symlink(real, m_Dir / "link");
    // NOLINTNEXTLINE(performance-unnecessary-copy-initialization) - a copy: active() changes below
    const std::optional<std::filesystem::path> previous = Core::ConfigDirOverride::active();
    Core::ConfigDirOverride::markLessPrivilegedFolder();
    const InstanceLock lock(m_Dir / "link" / "tasksmack" / "tasksmack.lock", InstanceLock::Testing{.effectiveUid = 0});
    Core::ConfigDirOverride::setActiveForTesting(previous);
    EXPECT_NE(lock.status(), InstanceLock::Status::Acquired);
    EXPECT_TRUE(lock.error().contains("is a link of a user's")) << lock.error();
    EXPECT_FALSE(std::filesystem::exists(real / "tasksmack")) << "nothing made through the link";
}

// A hard link planted as the lock (where fs.protected_hardlinks is off) is refused, never locked or handed over (#4166).
TEST_F(InstanceLockTest, ALockFileWithAnotherNameIsRefused)
{
    const std::filesystem::path other = m_Dir / "other";
    std::ofstream(other) << "someone else's";
    std::filesystem::create_hard_link(other, m_Dir / "tasksmack.lock");
    const InstanceLock lock(m_Dir / "tasksmack.lock", InstanceLock::Testing{.effectiveUid = 0});
    EXPECT_NE(lock.status(), InstanceLock::Status::Acquired);
    EXPECT_TRUE(lock.error().contains("isn't a plain file of its own")) << lock.error();
}

// Not root: nothing is handed over, and nothing to report.
TEST_F(InstanceLockTest, NotRootNothingIsHandedOver)
{
    const InstanceLock lock(m_Dir / "tasksmack.lock", InstanceLock::Testing{.effectiveUid = 1000, .failChown = true});
    EXPECT_EQ(lock.status(), InstanceLock::Status::Acquired);
    EXPECT_EQ(lock.error(), "");
    EXPECT_FALSE(lock.handOverWarning().has_value());
}
#endif

TEST_F(InstanceLockTest, UnusableLockPathIsUnavailableNotAlreadyRunning)
{
    // A lock that can't be taken at all (here its directory is a file) must not be mistaken for a
    // running instance: TaskSmack logs it and starts anyway.
    const auto blocker = m_Dir / "not-a-dir";
    std::ofstream(blocker) << "a file, not a directory\n";
    ASSERT_TRUE(std::filesystem::is_regular_file(blocker));
    const InstanceLock lock(blocker / "tasksmack.lock");
    EXPECT_EQ(lock.status(), InstanceLock::Status::Unavailable);
    EXPECT_FALSE(lock.error().empty());
}

TEST_F(InstanceLockTest, ADirectoryAtTheLockPathIsUnavailableNotAlreadyRunning)
{
    // The lock file's directory exists, but a directory sits where the file should be: the open
    // itself fails (CreateFileW on Windows, open() elsewhere, #1566), which is Unavailable.
    const auto occupied = m_Dir / "tasksmack.lock";
    std::error_code ec;
    ASSERT_TRUE(std::filesystem::create_directory(occupied, ec)) << ec.message();
    const InstanceLock lock(occupied);
    EXPECT_EQ(lock.status(), InstanceLock::Status::Unavailable);
    EXPECT_FALSE(lock.error().empty());
}

#ifndef _WIN32
TEST_F(InstanceLockTest, AnotherProcessIsToldTaskSmackIsAlreadyRunning)
{
    // The real two-instance case (#1230): a separate process can't take the lock while this one
    // holds it, and can once it is released.
    const auto path = m_Dir / "tasksmack.lock";
    const auto statusInChild = [&path]() -> int
    {
        const auto pid = ::fork();
        if (pid == 0)
        {
            const InstanceLock child(path);
            ::_exit(static_cast<int>(child.status()));
        }
        int status = 0;
        // NOLINTNEXTLINE(misc-include-cleaner) - WIFEXITED from sys/wait.h, include-cleaner false positive
        if (pid < 0 || ::waitpid(pid, &status, 0) != pid || !WIFEXITED(status))
        {
            return -1;
        }
        return WEXITSTATUS(status); // NOLINT(misc-include-cleaner) - WEXITSTATUS from sys/wait.h
    };

    {
        const InstanceLock parent(path);
        ASSERT_EQ(parent.status(), InstanceLock::Status::Acquired);
        EXPECT_EQ(statusInChild(), static_cast<int>(InstanceLock::Status::HeldByAnotherInstance));
    }
    EXPECT_EQ(statusInChild(), static_cast<int>(InstanceLock::Status::Acquired));
}
#endif

// #2728: an elevated restart takes the lock the Standard copy holds once that copy closes, trying again for a while,
// as it may not be able to open that process to wait for it.
TEST_F(InstanceLockTest, AcquireTriesAgainUntilTheHolderLetsGo)
{
    const std::filesystem::path path = instanceLockPath(m_Dir);
    auto holder = std::make_unique<InstanceLock>(path);
    ASSERT_EQ(holder->status(), InstanceLock::Status::Acquired);
    std::thread release(
        [&holder]
        {
            std::this_thread::sleep_for(std::chrono::milliseconds{300});
            holder.reset();
        });
    const std::unique_ptr<InstanceLock> lock = acquireInstanceLock(path, std::chrono::seconds{10}, std::chrono::milliseconds{20});
    release.join();
    EXPECT_EQ(lock->status(), InstanceLock::Status::Acquired);
}

TEST_F(InstanceLockTest, AcquireWithNoPatienceTriesOnce)
{
    const std::filesystem::path path = instanceLockPath(m_Dir);
    const InstanceLock holder(path);
    ASSERT_EQ(holder.status(), InstanceLock::Status::Acquired);
    const auto started = std::chrono::steady_clock::now();
    const std::unique_ptr<InstanceLock> lock = acquireInstanceLock(path, std::chrono::milliseconds{0});
    EXPECT_EQ(lock->status(), InstanceLock::Status::HeldByAnotherInstance);
    EXPECT_LT(std::chrono::steady_clock::now() - started, std::chrono::seconds{5}) << "no wait";
    const std::unique_ptr<InstanceLock> patient = acquireInstanceLock(path, std::chrono::milliseconds{100}, std::chrono::milliseconds{20});
    EXPECT_EQ(patient->status(), InstanceLock::Status::HeldByAnotherInstance) << "still held when its patience ran out";
}

// #3676: only another instance's lock is waited out. One that can't be taken at all (its folder is a file here) is no
// Standard copy still closing, so the elevated copy's patience isn't spent on it.
TEST_F(InstanceLockTest, ALockThatCantBeTakenIsntTriedAgain)
{
    const std::filesystem::path notAFolder = m_Dir / "not-a-folder";
    std::ofstream(notAFolder) << "a file";
    const auto started = std::chrono::steady_clock::now();
    const std::unique_ptr<InstanceLock> lock = acquireInstanceLock(instanceLockPath(notAFolder), std::chrono::seconds{30});
    EXPECT_EQ(lock->status(), InstanceLock::Status::Unavailable);
    EXPECT_FALSE(lock->error().empty());
    EXPECT_LT(std::chrono::steady_clock::now() - started, std::chrono::seconds{5}) << "tried again for its patience";
}

// #3781: while another process holds the lock, a patient try says how long it has tried, so an elevated restart's wait
// for the Standard copy isn't silent.
TEST_F(InstanceLockTest, APatientTrySaysHowLongItHasTried)
{
    const std::filesystem::path path = instanceLockPath(m_Dir);
    const InstanceLock holder(path);
    ASSERT_EQ(holder.status(), InstanceLock::Status::Acquired);
    std::vector<std::chrono::milliseconds> said;
    const LockWaitProgress progress{
        .report = [&said](std::chrono::milliseconds tried) { said.push_back(tried); },
        .every = std::chrono::milliseconds{50},
    };
    const std::unique_ptr<InstanceLock> lock =
        acquireInstanceLock(path, std::chrono::milliseconds{400}, std::chrono::milliseconds{10}, progress);
    EXPECT_EQ(lock->status(), InstanceLock::Status::HeldByAnotherInstance);
    ASSERT_FALSE(said.empty()) << "said nothing in 400 ms of tries";
    EXPECT_GE(said.front(), std::chrono::milliseconds{50}) << "not before the first interval";
    for (std::size_t i = 1; i < said.size(); ++i)
    {
        EXPECT_GE(said[i] - said[i - 1], std::chrono::milliseconds{50}) << "about every interval, no more often";
    }
    EXPECT_LT(said.back(), std::chrono::milliseconds{400}) << "only while still trying";
}

TEST_F(InstanceLockTest, ATryThatNeedsNoPatienceSaysNothing)
{
    const std::filesystem::path path = instanceLockPath(m_Dir);
    int said = 0;
    const LockWaitProgress progress{.report = [&said](std::chrono::milliseconds) { ++said; }, .every = std::chrono::milliseconds{1}};
    const std::unique_ptr<InstanceLock> lock = acquireInstanceLock(path, std::chrono::seconds{10}, std::chrono::milliseconds{10}, progress);
    EXPECT_EQ(lock->status(), InstanceLock::Status::Acquired);
    EXPECT_EQ(said, 0) << "a free lock is taken at once";

    const std::unique_ptr<InstanceLock> held = acquireInstanceLock(path, std::chrono::milliseconds{0}, LOCK_RETRY_EVERY, progress);
    EXPECT_EQ(held->status(), InstanceLock::Status::HeldByAnotherInstance);
    EXPECT_EQ(said, 0) << "no patience: one try, nothing to say";
}
} // namespace
} // namespace App
