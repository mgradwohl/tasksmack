/// @file test_LinuxHeldFolder.cpp
/// @brief App::LinuxHeldFolder (#4167, #4257): a session run as root for a user reads and writes that user's config
/// folder only relative to the folder held, and reads only the owner's own plain files there. These tests run
/// unprivileged, as the folder's owner; giving what root makes to the user is UserConfigRootTest's (CI's root pass).

#ifdef __linux__

#include "App/InstanceLock.h"
#include "App/LinuxHeldFolder.h"
#include "Platform/ScopedTempDir.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

namespace App
{
namespace
{

class LinuxHeldFolderTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        auto held = LinuxHeldFolder::hold(m_Dir.path / "cfg", ::geteuid());
        ASSERT_TRUE(held.has_value()) << held.error();
        m_Held = std::move(*held);
    }

    [[nodiscard]] std::filesystem::path in(const std::filesystem::path& name) const
    {
        return m_Dir.path / "cfg" / name;
    }

    Platform::TestSupport::ScopedTempDir m_Dir{"ts_linux_held_folder"};
    std::shared_ptr<LinuxHeldFolder> m_Held;
};

TEST_F(LinuxHeldFolderTest, HoldMakesTheFolderAndKnowsItsOwnerFromTheDescriptor)
{
    EXPECT_TRUE(std::filesystem::is_directory(m_Dir.path / "cfg"));
    EXPECT_EQ(m_Held->path(), m_Dir.path / "cfg");
    EXPECT_EQ(m_Held->owner().uid, ::geteuid());
    ASSERT_TRUE(m_Held->posixFolderFd().has_value());
    EXPECT_GE(m_Held->posixFolderFd().value_or(-1), 0);
}

TEST_F(LinuxHeldFolderTest, ReadsTheOwnersPlainFilesAndNothingThatIsntThere)
{
    std::ofstream(in("config.toml")) << "[ui]\nfont_size = 12\n";
    const auto text = m_Held->readFile("config.toml");
    ASSERT_TRUE(text.has_value()) << text.error();
    EXPECT_EQ(text->value_or(""), "[ui]\nfont_size = 12\n");

    const auto missing = m_Held->readFile("absent.toml");
    ASSERT_TRUE(missing.has_value());
    EXPECT_FALSE(missing->has_value());
    const auto noFolder = m_Held->readFile("themes/dark.toml");
    ASSERT_TRUE(noFolder.has_value()) << "a folder on the way that isn't there is a missing file, not an error";
    EXPECT_FALSE(noFolder->has_value());
}

// #4257: what the user plants is refused, not followed: a link to a file of root's, a hard link to another file, a FIFO
// (which would block the read for ever) and a file too large to be settings.
TEST_F(LinuxHeldFolderTest, RefusesALinkAHardLinkAFifoAndAnOversizedFile)
{
    const std::filesystem::path elsewhere = m_Dir.path / "elsewhere.toml";
    std::ofstream(elsewhere) << "secret = 1\n";

    std::filesystem::create_symlink(elsewhere, in("link.toml"));
    EXPECT_FALSE(m_Held->readFile("link.toml").has_value()) << "a link";

    std::filesystem::create_hard_link(elsewhere, in("hard.toml"));
    EXPECT_FALSE(m_Held->readFile("hard.toml").has_value()) << "a second name for another file";

    ASSERT_EQ(::mkfifo(in("fifo.toml").c_str(), S_IRUSR | S_IWUSR), 0);
    EXPECT_FALSE(m_Held->readFile("fifo.toml").has_value()) << "a FIFO is refused at once, not read";

    {
        const std::ofstream big(in("big.toml"));
    }
    std::filesystem::resize_file(in("big.toml"), LinuxHeldFolder::MAX_FILE_BYTES + 1);
    EXPECT_FALSE(m_Held->readFile("big.toml").has_value()) << "too large";

    std::filesystem::create_directories(in("folder.toml"));
    EXPECT_FALSE(m_Held->readFile("folder.toml").has_value()) << "a folder";
}

// A link on the way inside the held folder is refused too: "themes" swapped for a link to another folder is never entered.
TEST_F(LinuxHeldFolderTest, ALinkedFolderOnTheWayIsNeverEntered)
{
    const std::filesystem::path other = m_Dir.path / "other";
    std::filesystem::create_directories(other);
    std::ofstream(other / "dark.toml") << "name = \"dark\"\n";
    std::filesystem::create_directory_symlink(other, in("themes"));

    EXPECT_FALSE(m_Held->readFile("themes/dark.toml").has_value());
    EXPECT_FALSE(m_Held->listFiles("themes").has_value());
}

TEST_F(LinuxHeldFolderTest, NamesThatClimbOrAreAbsoluteAreRefused)
{
    for (const char* name : {"../escape.toml", "/etc/passwd", "", "./config.toml", "themes/../config.toml"})
    {
        SCOPED_TRACE(name);
        EXPECT_FALSE(m_Held->readFile(name).has_value());
    }
}

TEST_F(LinuxHeldFolderTest, ListsOnlyPlainFilesSorted)
{
    ASSERT_TRUE(m_Held->createFolder("themes").has_value());
    std::ofstream(in("themes/b.toml")) << "";
    std::ofstream(in("themes/a.toml")) << "";
    std::filesystem::create_directories(in("themes/sub"));
    std::filesystem::create_symlink(in("themes/a.toml"), in("themes/c.toml"));

    const auto names = m_Held->listFiles("themes");
    ASSERT_TRUE(names.has_value()) << names.error();
    EXPECT_EQ(*names, (std::vector<std::filesystem::path>{"a.toml", "b.toml"}));

    const auto none = m_Held->listFiles("nothing-here");
    ASSERT_TRUE(none.has_value());
    EXPECT_TRUE(none->empty());
}

// The folders on the way, when they are there: a custom theme in themes/ (#4257), read, listed and made in, one and two
// levels down, each folder entered through the one before it.
TEST_F(LinuxHeldFolderTest, ReadsListsAndMakesInsideFoldersThatAreThere)
{
    ASSERT_TRUE(m_Held->createFolder("themes").has_value());
    std::ofstream(in("themes/dark.toml")) << "name = \"dark\"\n";
    const auto dark = m_Held->readFile("themes/dark.toml");
    ASSERT_TRUE(dark.has_value()) << dark.error();
    EXPECT_EQ(dark->value_or(""), "name = \"dark\"\n");

    ASSERT_TRUE(m_Held->createFolder("themes/mine").has_value());
    EXPECT_TRUE(std::filesystem::is_directory(in("themes/mine")));
    std::ofstream(in("themes/mine/light.toml")) << "name = \"light\"\n";
    const auto light = m_Held->readFile("themes/mine/light.toml");
    ASSERT_TRUE(light.has_value()) << light.error();
    EXPECT_EQ(light->value_or(""), "name = \"light\"\n");

    const auto names = m_Held->listFiles("themes/mine");
    ASSERT_TRUE(names.has_value()) << names.error();
    EXPECT_EQ(*names, (std::vector<std::filesystem::path>{"light.toml"}));

    const auto absent = m_Held->readFile("themes/mine/absent.toml");
    ASSERT_TRUE(absent.has_value());
    EXPECT_FALSE(absent->has_value()) << "in a folder that's there, a missing file is still just missing";
}

TEST_F(LinuxHeldFolderTest, CreateFolderIsIdempotentAndRefusesAFileOrLinkInTheWay)
{
    ASSERT_TRUE(m_Held->createFolder("themes").has_value());
    EXPECT_TRUE(std::filesystem::is_directory(in("themes")));
    EXPECT_TRUE(m_Held->createFolder("themes").has_value()) << "already there";

    std::ofstream(in("afile")) << "";
    EXPECT_FALSE(m_Held->createFolder("afile").has_value());
    std::filesystem::create_directory_symlink(m_Dir.path, in("alink"));
    EXPECT_FALSE(m_Held->createFolder("alink").has_value());
}

// The instance lock is opened through the folder held, and a second lock on the same folder is refused.
TEST_F(LinuxHeldFolderTest, TheInstanceLockIsTakenThroughTheFolderHeld)
{
    {
        const InstanceLock first(*m_Held, ".tasksmack.lock");
        ASSERT_EQ(first.status(), InstanceLock::Status::Acquired) << first.error();
        EXPECT_TRUE(std::filesystem::is_regular_file(in(".tasksmack.lock")));
        const InstanceLock second(*m_Held, ".tasksmack.lock");
        EXPECT_EQ(second.status(), InstanceLock::Status::HeldByAnotherInstance);
        // #4756: with the file deleted, the folder's own lock still turns a second instance away.
        ASSERT_TRUE(std::filesystem::remove(in(".tasksmack.lock")));
        const InstanceLock afterDelete(*m_Held, ".tasksmack.lock");
        EXPECT_EQ(afterDelete.status(), InstanceLock::Status::HeldByAnotherInstance) << afterDelete.error();
        // A link where the lock was, too: the folder is locked before the file is opened (the #4916 review).
        std::filesystem::create_symlink(m_Dir.path / "elsewhere2.lock", in(".tasksmack.lock"));
        const InstanceLock afterSwap(*m_Held, ".tasksmack.lock");
        EXPECT_EQ(afterSwap.status(), InstanceLock::Status::HeldByAnotherInstance) << afterSwap.error();
        std::filesystem::remove(in(".tasksmack.lock"));
    }

    std::filesystem::create_symlink(m_Dir.path / "elsewhere.lock", in("linked.lock"));
    const InstanceLock linked(*m_Held, "linked.lock");
    EXPECT_EQ(linked.status(), InstanceLock::Status::Unavailable) << "a link where the lock goes is never followed";
    EXPECT_FALSE(std::filesystem::exists(m_Dir.path / "elsewhere.lock"));
}

/// What openLockFile() said of @p name, or "" when it opened one (closed again here).
[[nodiscard]] std::string lockRefusal(const LinuxHeldFolder& held, const std::filesystem::path& name)
{
    const auto opened = held.openLockFile(name);
    if (!opened.has_value())
    {
        return opened.error();
    }
    ::close(static_cast<int>(reinterpret_cast<std::intptr_t>(*opened)));
    return {};
}

// The #4166 review: as root, the lock is given to the user, so a second name for another file must never be taken as it.
TEST_F(LinuxHeldFolderTest, OnlyAPlainFileOfItsOwnIsUsedAsTheLock)
{
    const std::filesystem::path elsewhere = m_Dir.path / "elsewhere.lock";
    std::ofstream(elsewhere) << "not the lock's\n";
    std::filesystem::create_hard_link(elsewhere, in("hard.lock"));
    EXPECT_TRUE(lockRefusal(*m_Held, "hard.lock").contains("isn't a plain file of its own"));
    ASSERT_EQ(::mkfifo(in("fifo.lock").c_str(), S_IRUSR | S_IWUSR), 0);
    EXPECT_TRUE(lockRefusal(*m_Held, "fifo.lock").contains("isn't a plain file of its own"));
    std::filesystem::create_directory(in("folder.lock"));
    EXPECT_TRUE(lockRefusal(*m_Held, "folder.lock").contains("can't be opened"));

    EXPECT_EQ(lockRefusal(*m_Held, "plain.lock"), "");
    std::filesystem::remove(in("hard.lock")); // its other name gone, the same file is a plain one
    EXPECT_TRUE(std::filesystem::exists(elsewhere));
    std::filesystem::rename(elsewhere, in("was-hard.lock"));
    EXPECT_EQ(lockRefusal(*m_Held, "was-hard.lock"), "") << "the second name was all that was wrong with it";
}

// Every way in walks the same way: nothing is made, listed or locked by a name that climbs out, or past a folder that
// isn't there or isn't a folder.
TEST_F(LinuxHeldFolderTest, NothingIsMadeListedOrLockedOutsideOrPastWhatIsntAFolder)
{
    for (const char* name : {"../outside", "/tmp/outside", "themes/../../outside"})
    {
        SCOPED_TRACE(name);
        EXPECT_FALSE(m_Held->createFolder(name).has_value());
        EXPECT_FALSE(m_Held->listFiles(name).has_value());
        EXPECT_NE(lockRefusal(*m_Held, name), "");
    }
    EXPECT_FALSE(std::filesystem::exists(m_Dir.path / "outside"));

    const auto noParent = m_Held->createFolder("absent/sub");
    ASSERT_FALSE(noParent.has_value());
    EXPECT_TRUE(noParent.error().contains("isn't there")) << noParent.error();
    EXPECT_TRUE(lockRefusal(*m_Held, "absent/a.lock").contains("isn't there"));
    const auto none = m_Held->listFiles("absent/sub");
    ASSERT_TRUE(none.has_value()) << none.error();
    EXPECT_TRUE(none->empty());
    EXPECT_FALSE(std::filesystem::exists(in("absent"))) << "the folder on the way isn't made";

    std::ofstream(in("afile")) << "";
    EXPECT_FALSE(m_Held->readFile("afile/a.toml").has_value());
    EXPECT_FALSE(m_Held->createFolder("afile/sub").has_value());
    EXPECT_FALSE(m_Held->listFiles("afile").has_value()) << "a file isn't listed";
}

TEST_F(LinuxHeldFolderTest, AnEmptyNameListsTheHeldFolderItself)
{
    std::ofstream(in("config.toml")) << "";
    ASSERT_TRUE(m_Held->createFolder("themes").has_value());
    const auto names = m_Held->listFiles({});
    ASSERT_TRUE(names.has_value()) << names.error();
    EXPECT_EQ(*names, std::vector<std::filesystem::path>{"config.toml"});
}

TEST_F(LinuxHeldFolderTest, WhatPermissionsForbidIsAnErrorNotAMissingFile)
{
    if (::geteuid() == 0)
    {
        GTEST_SKIP() << "root isn't refused by permissions";
    }
    std::ofstream(in("config.toml")) << "";
    std::filesystem::permissions(in("config.toml"), std::filesystem::perms::none);
    const auto unreadable = m_Held->readFile("config.toml");
    ASSERT_FALSE(unreadable.has_value()) << "taken for missing, the settings would be saved over with the defaults";
    EXPECT_TRUE(unreadable.error().contains("can't be opened")) << unreadable.error();

    std::filesystem::permissions(m_Dir.path / "cfg", std::filesystem::perms::owner_read | std::filesystem::perms::owner_exec);
    const auto refused = m_Held->createFolder("themes");
    std::filesystem::permissions(m_Dir.path / "cfg", std::filesystem::perms::owner_all);
    ASSERT_FALSE(refused.has_value());
    EXPECT_TRUE(refused.error().contains("couldn't create themes")) << refused.error();
}

// Held on a path that has a link of the user's on the way, the hold is refused as root's walk refuses it: openDirectoryForUser
// is asked for the less-privileged side's rule.
TEST(LinuxHeldFolderHoldTest, AFolderThatIsALinkIsNotHeld)
{
    const Platform::TestSupport::ScopedTempDir dir("ts_linux_held_link");
    std::filesystem::create_directories(dir.path / "real");
    std::filesystem::create_directory_symlink(dir.path / "real", dir.path / "cfg");
    const auto held = LinuxHeldFolder::hold(dir.path / "cfg", ::geteuid());
    EXPECT_FALSE(held.has_value()) << "a link of the user's in place of the folder";
}

// #4167, as root (CI's root pass, tools/common.sh's root_test_filter): a folder that is another account's gets what
// root makes in it (a folder, a replaced file, the lock), and a file of root's planted there is never read as theirs.
TEST(LinuxHeldFolderRootTest, WhatRootMakesIsTheOwnersAndRootsOwnFilesAreNotRead)
{
    if (::geteuid() != 0)
    {
        GTEST_SKIP() << "needs root: CI's root pass runs it";
    }
    constexpr uid_t NOBODY = 65534;
    constexpr gid_t NOGROUP = 65534;
    const Platform::TestSupport::ScopedTempDir dir("ts_linux_held_root");
    const std::filesystem::path cfg = dir.path / "cfg";
    std::filesystem::create_directories(cfg);
    ASSERT_EQ(::chown(cfg.c_str(), NOBODY, NOGROUP), 0);
    auto held = LinuxHeldFolder::hold(cfg, 0);
    ASSERT_TRUE(held.has_value()) << held.error();
    EXPECT_EQ((*held)->owner().uid, NOBODY);

    const auto ownerOf = [](const std::filesystem::path& path)
    {
        struct stat info = {};
        return ::lstat(path.c_str(), &info) == 0 ? info.st_uid : static_cast<uid_t>(-1);
    };
    ASSERT_TRUE((*held)->createFolder("themes").has_value());
    EXPECT_EQ(ownerOf(cfg / "themes"), NOBODY);
    // Their config (saved through the folder's descriptor by UserConfig, #4808) is read as theirs.
    std::ofstream(cfg / "config.toml") << "a = 1\n";
    ASSERT_EQ(::chown((cfg / "config.toml").c_str(), NOBODY, NOGROUP), 0);
    EXPECT_EQ((*held)->readFile("config.toml")->value_or(""), "a = 1\n");
    {
        const InstanceLock lock(**held, ".tasksmack.lock");
        ASSERT_EQ(lock.status(), InstanceLock::Status::Acquired) << lock.error();
        EXPECT_EQ(ownerOf(cfg / ".tasksmack.lock"), NOBODY);
    }

    std::ofstream(cfg / "roots.toml") << "secret = 1\n"; // root's, in their folder
    EXPECT_FALSE((*held)->readFile("roots.toml").has_value()) << "not the folder owner's";
}

// #4805, as root: a third account's file renamed in as the lock is never locked or handed to the folder's owner, by the
// held folder or the path-based lock; root's own one (an older root run's) still is.
TEST(LinuxHeldFolderRootTest, ALockFileOfAnotherAccountIsNeverHandedOver)
{
    if (::geteuid() != 0)
    {
        GTEST_SKIP() << "needs root: CI's root pass runs it";
    }
    constexpr uid_t NOBODY = 65534;
    constexpr gid_t NOGROUP = 65534;
    constexpr uid_t THIRD = 1; // daemon: neither the folder's owner nor root
    const Platform::TestSupport::ScopedTempDir dir("ts_linux_held_third");
    const std::filesystem::path cfg = dir.path / "cfg";
    std::filesystem::create_directories(cfg);
    ASSERT_EQ(::chown(cfg.c_str(), NOBODY, NOGROUP), 0);
    const auto ownerOf = [](const std::filesystem::path& path)
    {
        struct stat info = {};
        return ::lstat(path.c_str(), &info) == 0 ? info.st_uid : static_cast<uid_t>(-1);
    };

    std::ofstream(cfg / "tasksmack.lock") << "the third account's\n";
    ASSERT_EQ(::chown((cfg / "tasksmack.lock").c_str(), THIRD, THIRD), 0);
    auto held = LinuxHeldFolder::hold(cfg, 0);
    ASSERT_TRUE(held.has_value()) << held.error();
    {
        const InstanceLock lock(**held, "tasksmack.lock");
        EXPECT_NE(lock.status(), InstanceLock::Status::Acquired);
        EXPECT_TRUE(lock.error().contains("belongs to another account")) << lock.error();
    }
    EXPECT_EQ(ownerOf(cfg / "tasksmack.lock"), THIRD) << "not handed to the folder's owner";
    {
        const InstanceLock lock(cfg / "tasksmack.lock");
        EXPECT_NE(lock.status(), InstanceLock::Status::Acquired);
        EXPECT_TRUE(lock.error().contains("belongs to another account")) << lock.error();
    }
    EXPECT_EQ(ownerOf(cfg / "tasksmack.lock"), THIRD) << "nor by the path-based lock";

    // Root's own, as an older root run left it: still reclaimed for the folder's owner (#2437).
    ASSERT_EQ(::chown((cfg / "tasksmack.lock").c_str(), 0, 0), 0);
    {
        const InstanceLock lock(**held, "tasksmack.lock");
        ASSERT_EQ(lock.status(), InstanceLock::Status::Acquired) << lock.error();
    }
    EXPECT_EQ(ownerOf(cfg / "tasksmack.lock"), NOBODY);
}

// #4808: one save path. A held folder is saved through its descriptor (UserConfig's writeIntoFolderFd()); replaceFile()
// refuses, and writes nothing, so a fix to that path can't miss a copy users run.
TEST_F(LinuxHeldFolderTest, ReplaceFileIsRefusedAndWritesNothing)
{
    const auto replaced = m_Held->replaceFile("config.toml", "x = 1\n");
    ASSERT_FALSE(replaced.has_value());
    EXPECT_NE(replaced.error().find("descriptor"), std::string::npos) << replaced.error();
    EXPECT_FALSE(std::filesystem::exists(m_Held->path() / "config.toml"));
}

} // namespace
} // namespace App

#endif // __linux__
