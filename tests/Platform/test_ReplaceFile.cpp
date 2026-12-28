/// @file test_ReplaceFile.cpp
/// @brief A file replaced whole (#3771): a new file and a replaced one get the text, a replaced one keeps its
/// permissions, nothing planted beside it is followed or written, and a failure leaves the old file and no staging file.

#include <gtest/gtest.h>

#if defined(__linux__)

#include "Platform/Linux/ReplaceFile.h"
#include "Platform/ScopedTempDir.h"

#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>

#include <unistd.h>

namespace Platform
{
namespace
{

[[nodiscard]] std::string contents(const std::filesystem::path& path)
{
    std::ifstream file(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
}

[[nodiscard]] std::size_t fileCountIn(const std::filesystem::path& dir)
{
    std::size_t count = 0;
    for ([[maybe_unused]] const auto& entry : std::filesystem::directory_iterator(dir))
    {
        ++count;
    }
    return count;
}

TEST(ReplaceFileTest, MakesOrReplacesTheFileAndKeepsItsPermissions)
{
    const TestSupport::ScopedTempDir dir("tasksmack_replace_file");
    const std::filesystem::path path = dir.path / "entry.desktop";
    EXPECT_TRUE(ReplaceFile::replace(path, "first\n").has_value());
    EXPECT_EQ(contents(path), "first\n");

    std::filesystem::permissions(path, std::filesystem::perms::owner_read | std::filesystem::perms::owner_write);
    EXPECT_TRUE(ReplaceFile::replace(path, "second\n").has_value());
    EXPECT_EQ(contents(path), "second\n");
    EXPECT_EQ(std::filesystem::status(path).permissions(), std::filesystem::perms::owner_read | std::filesystem::perms::owner_write);
    EXPECT_EQ(fileCountIn(dir.path), 1U) << "no staging file left behind";
}

// The old staging names were predictable (".tasksmack-<pid>.tmp", ".partial"): a link planted there would have been
// followed by std::ofstream's truncate. The staging name now can't be guessed, and is made with O_EXCL and
// O_NOFOLLOW: what was planted at the old names is left alone, and the link's target is untouched.
TEST(ReplaceFileTest, NothingPlantedBesideTheFileIsFollowedOrWritten)
{
    const TestSupport::ScopedTempDir dir("tasksmack_replace_planted");
    const std::filesystem::path path = dir.path / "entry.desktop";
    const std::filesystem::path victim = dir.path / "victim";
    std::ofstream(victim) << "keep me";
    for (const std::string& name : {std::string("entry.desktop.partial"), "entry.desktop.tasksmack-" + std::to_string(::getpid()) + ".tmp"})
    {
        std::filesystem::create_symlink(victim, dir.path / name);
    }
    EXPECT_TRUE(ReplaceFile::replace(path, "entry\n").has_value());
    EXPECT_EQ(contents(path), "entry\n");
    EXPECT_EQ(contents(victim), "keep me");
    EXPECT_EQ(fileCountIn(dir.path), 4U) << "the entry, the victim and the two planted links, nothing else";
}

// #4434: a link at the path itself is replaced by the file, as rename(2) does: the file it named is left as it was.
TEST(ReplaceFileTest, ALinkAtThePathIsReplacedAndItsTargetLeftAlone)
{
    const TestSupport::ScopedTempDir dir("tasksmack_replace_link");
    const std::filesystem::path target = dir.path / "target";
    const std::filesystem::path path = dir.path / "entry.desktop";
    std::ofstream(target) << "the link's target";
    std::filesystem::create_symlink(target, path);

    EXPECT_TRUE(ReplaceFile::replace(path, "entry\n").has_value());
    EXPECT_FALSE(std::filesystem::is_symlink(path)) << "the link was replaced";
    EXPECT_TRUE(std::filesystem::is_regular_file(path));
    EXPECT_EQ(contents(path), "entry\n");
    EXPECT_EQ(contents(target), "the link's target");
}

TEST(ReplaceFileTest, AFailureLeavesTheOldFileAndNoStagingFile)
{
    if (::geteuid() == 0)
    {
        GTEST_SKIP() << "root writes into a read-only directory regardless";
    }
    const TestSupport::ScopedTempDir dir("tasksmack_replace_failure");
    const std::filesystem::path path = dir.path / "entry.desktop";
    ASSERT_TRUE(ReplaceFile::replace(path, "old\n").has_value());
    std::filesystem::permissions(dir.path, std::filesystem::perms::owner_read | std::filesystem::perms::owner_exec);
    const auto replaced = ReplaceFile::replace(path, "new\n");
    std::filesystem::permissions(dir.path, std::filesystem::perms::owner_all);
    ASSERT_FALSE(replaced.has_value());
    EXPECT_NE(replaced.error().find("couldn't create"), std::string::npos) << replaced.error();
    EXPECT_EQ(contents(path), "old\n");
    EXPECT_EQ(fileCountIn(dir.path), 1U);
}

TEST(ReplaceFileTest, ARenameThatFailsRemovesTheStagingFileAndSaysWhy)
{
    // The staging file is written, but can't be renamed over a folder that holds something (EISDIR or ENOTEMPTY):
    // it's removed, the folder is left as it was, and the error names both.
    const TestSupport::ScopedTempDir dir("tasksmack_replace_rename");
    const std::filesystem::path path = dir.path / "entry.desktop";
    std::filesystem::create_directory(path);
    std::ofstream(path / "kept") << "kept\n";
    const auto replaced = ReplaceFile::replace(path, "new\n");
    ASSERT_FALSE(replaced.has_value());
    EXPECT_NE(replaced.error().find("couldn't rename"), std::string::npos) << replaced.error();
    EXPECT_NE(replaced.error().find(path.string()), std::string::npos) << replaced.error();
    EXPECT_TRUE(std::filesystem::is_directory(path));
    EXPECT_EQ(contents(path / "kept"), "kept\n");
    EXPECT_EQ(fileCountIn(dir.path), 1U) << "no staging file left beside it";
}

} // namespace
} // namespace Platform

#endif
