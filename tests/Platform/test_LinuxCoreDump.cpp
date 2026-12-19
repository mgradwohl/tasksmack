/// @file test_LinuxCoreDump.cpp
/// @brief Tests for Platform::LinuxCoreDump (#807), the pure half of "Create dump file" on Linux: the
/// core file's name, the gcore command, what is said when gcore fails, and gcore's ptrace refusals.

#include "Domain/Utf8Sanitize.h"
#include "NonAsciiTestNames.h"
#include "Platform/Linux/LinuxCoreDump.h"
#include "Platform/Linux/PosixGuards.h"
#include "Platform/Linux/SyscallTrace.h"
#include "ScopedTempDir.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <ctime>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <fcntl.h>
#include <sys/stat.h>
#include <sys/statvfs.h>

namespace Platform
{
namespace
{

[[nodiscard]] std::tm someLocalTime()
{
    std::tm t{};
    t.tm_year = 2026 - 1900;
    t.tm_mon = 9; // October
    t.tm_mday = 15;
    t.tm_hour = 4;
    t.tm_min = 7;
    t.tm_sec = 9;
    return t;
}

TEST(LinuxCoreDumpTest, TheFileIsNamedForTheProcessItsPidAndTheTime)
{
    using LinuxCoreDump::dumpFileName;
    const std::tm t = someLocalTime();
    EXPECT_EQ(dumpFileName("bash", 1234, t, 1), "bash_1234_2026-10-15_04-07-09.core");
    EXPECT_EQ(dumpFileName("bash", 1234, t, 2), "bash_1234_2026-10-15_04-07-09 (2).core") << "the second try when the first exists";
    EXPECT_EQ(dumpFileName("bash", 1234, t, 17), "bash_1234_2026-10-15_04-07-09 (17).core");
}

TEST(LinuxCoreDumpTest, ACommCutInsideACharacterGivesAWellFormedName)
{
    // #4323: Linux keeps 15 bytes of a comm, which can end inside a multi-byte character.
    using LinuxCoreDump::dumpFileName;
    const std::tm t = someLocalTime();
    // "datensicherungüber": 14 ASCII bytes, then the first of ü's two (C3 BC).
    EXPECT_EQ(dumpFileName("datensicherung\xC3", 1234, t, 1), "datensicherung_1234_2026-10-15_04-07-09.core");
    // A three-byte character (器, E5 99 A8) cut after two bytes.
    EXPECT_EQ(dumpFileName("QQ\xE5\x99", 1, t, 1), "QQ_1_2026-10-15_04-07-09.core");
    // Valid non-ASCII is kept as it is.
    EXPECT_EQ(dumpFileName("Grüße", 1, t, 1), "Grüße_1_2026-10-15_04-07-09.core");
    // An ill-formed byte before the end becomes '_'; a name that was only a cut character reads as "process".
    EXPECT_EQ(dumpFileName("a\xFF"
                           "b",
                           1,
                           t,
                           1),
              "a_b_1_2026-10-15_04-07-09.core");
    EXPECT_EQ(dumpFileName("\xC3", 1, t, 1), "process_1_2026-10-15_04-07-09.core");
}

// #4330: the shared invalid-UTF-8 fixtures: every one gives a well-formed name, and a cut comm keeps its text.
TEST(LinuxCoreDumpTest, EveryInvalidUtf8FixtureGivesAWellFormedName)
{
    using LinuxCoreDump::dumpFileName;
    const std::tm t = someLocalTime();
    for (const std::string_view bad : ::TestSupport::INVALID_UTF8_NAMES)
    {
        SCOPED_TRACE(std::string(bad));
        const std::string name = dumpFileName(bad, 1234, t, 1);
        EXPECT_TRUE(Domain::isValidUtf8(name)) << name;
        EXPECT_TRUE(name.ends_with("_1234_2026-10-15_04-07-09.core")) << name;
    }
    EXPECT_EQ(dumpFileName(::TestSupport::CUT_COMM_UTF8, 1234, t, 1), "datensicherung_1234_2026-10-15_04-07-09.core");
}

TEST(LinuxCoreDumpTest, ANameThatCantBeAFileNameIsMadeOne)
{
    using LinuxCoreDump::dumpFileName;
    const std::tm t = someLocalTime();
    // comm can hold almost anything: a '/' would make a path, a control character an unreadable name.
    EXPECT_EQ(dumpFileName("kworker/0:1", 7, t, 1), "kworker_0:1_7_2026-10-15_04-07-09.core");
    EXPECT_EQ(dumpFileName(std::string("a\nb\x7F", 4), 7, t, 1), "a_b__7_2026-10-15_04-07-09.core");
    EXPECT_EQ(dumpFileName("", 7, t, 1), "process_7_2026-10-15_04-07-09.core");
    EXPECT_EQ(dumpFileName("..", 7, t, 1), "process_7_2026-10-15_04-07-09.core");
}

TEST(LinuxCoreDumpTest, GcoreWritesThePrefixDotPid)
{
    EXPECT_EQ(LinuxCoreDump::gcoreArgv("/usr/bin/gcore", "/tmp/dumps/x.core.partial", 42),
              (std::vector<std::string>{"/usr/bin/gcore", "-o", "/tmp/dumps/x.core.partial", "42"}));
    EXPECT_EQ(LinuxCoreDump::gcoreOutputFile("/tmp/dumps/x.core.partial", 42), std::filesystem::path("/tmp/dumps/x.core.partial.42"));
}

TEST(LinuxCoreDumpTest, AFailureSaysWhatGcoreSaidLast)
{
    using LinuxCoreDump::gcoreFailureMessage;
    EXPECT_EQ(gcoreFailureMessage(42, 1, "warning: something\nptrace: Operation not permitted.\n\n"),
              "gcore couldn't write a dump of process 42: ptrace: Operation not permitted.");
    EXPECT_EQ(gcoreFailureMessage(42, 1, "   \n"), "gcore couldn't write a dump of process 42 (exit status 1)");
    EXPECT_EQ(gcoreFailureMessage(42, -1, ""), "gcore couldn't write a dump of process 42 (exit status -1)");
    EXPECT_EQ(LinuxCoreDump::lastLine("  only line  "), "only line");
    EXPECT_EQ(LinuxCoreDump::lastLine("first\n  \n\t\n"), "first");
}

TEST(LinuxCoreDumpTest, ACoreHoldsTheAnonymousSharedAndSwappedMemory)
{
    using LinuxCoreDump::coreBytesFromStatus;
    // Lines as the kernel writes them, a few left out.
    const std::string status = "Name:\tapp\nVmRSS:\t   10000 kB\nRssAnon:\t    6000 kB\nRssFile:\t    3000 kB\n"
                               "RssShmem:\t    1000 kB\nVmSwap:\t     500 kB\n";
    EXPECT_EQ(coreBytesFromStatus(status), std::optional<std::uint64_t>{(6000U + 1000U + 500U) * 1024U});
    // No shared memory or swap reported: the anonymous memory alone.
    EXPECT_EQ(coreBytesFromStatus("Name:\tapp\nRssAnon:\t 8 kB\n"), std::optional<std::uint64_t>{8U * 1024U});
    // A kernel thread (no Rss* lines), an old kernel, or a value that isn't one: unknown.
    EXPECT_EQ(coreBytesFromStatus("Name:\tkworker/0:1\n"), std::nullopt);
    EXPECT_EQ(coreBytesFromStatus("RssAnon:\t lots\n"), std::nullopt);
    // A key that only starts the same is not the key.
    EXPECT_EQ(coreBytesFromStatus("RssAnonymous:\t 8 kB\n"), std::nullopt);
}

TEST(LinuxCoreDumpTest, GcoresPtraceRefusalsSayDumpNotTrace)
{
    using SyscallTrace::GCORE_TOOL;
    using SyscallTrace::ptraceRefusal;
    const std::string scope1 =
        ptraceRefusal(42, {.ptraceScope = 1, .sameCredentials = true, .privileged = false}, GCORE_TOOL).value_or(std::string{});
    EXPECT_TRUE(scope1.contains("so gcore cannot attach to process 42")) << scope1;
    EXPECT_TRUE(scope1.contains("give gcore CAP_SYS_PTRACE")) << scope1;
    EXPECT_TRUE(scope1.ends_with("to dump it")) << scope1;

    const std::string otherUser =
        ptraceRefusal(42, {.ptraceScope = 0, .sameCredentials = false, .privileged = false}, GCORE_TOOL).value_or(std::string{});
    EXPECT_TRUE(otherUser.contains("dumping it needs CAP_SYS_PTRACE")) << otherUser;
    EXPECT_TRUE(otherUser.contains("or a gcore that carries it")) << otherUser;

    const std::string scope3 =
        ptraceRefusal(42, {.ptraceScope = 3, .sameCredentials = true, .privileged = true}, GCORE_TOOL).value_or(std::string{});
    EXPECT_TRUE(scope3.ends_with("so gcore cannot dump process 42")) << scope3;

    EXPECT_EQ(ptraceRefusal(42, {.ptraceScope = 1, .sameCredentials = true, .privileged = true}, GCORE_TOOL), std::nullopt);
}

// #2122: a process gdb still holds shows 't', which is a stop as much as 'T'.
TEST(LinuxCoreDumpTest, StatesAndTracersComeFromProc)
{
    using LinuxCoreDump::isStoppedState;
    using LinuxCoreDump::stateFromStat;
    using LinuxCoreDump::tracerPidFromStatus;
    EXPECT_EQ(stateFromStat("42 (a) b) t 1 42"), std::optional<char>{'t'}); // comm with ')' in it
    EXPECT_EQ(stateFromStat("42 (bash) S 1"), std::optional<char>{'S'});
    EXPECT_EQ(stateFromStat("42 (bash)"), std::nullopt);
    EXPECT_EQ(stateFromStat(""), std::nullopt);
    EXPECT_TRUE(isStoppedState('T'));
    EXPECT_TRUE(isStoppedState('t'));
    EXPECT_FALSE(isStoppedState('S'));
    EXPECT_FALSE(isStoppedState('R'));
    EXPECT_EQ(tracerPidFromStatus("Name:\tapp\nState:\tt (tracing stop)\nTracerPid:\t4321\n"), std::optional<std::int32_t>{4321});
    EXPECT_EQ(tracerPidFromStatus("TracerPid:\t0\n"), std::optional<std::int32_t>{0});
    EXPECT_EQ(tracerPidFromStatus("TracerPid:\tx\n"), std::nullopt);
    EXPECT_EQ(tracerPidFromStatus("Name:\tapp\n"), std::nullopt);
}

// #2148: the ptrace privilege that counts is gdb's, the gdb beside the gcore script.
TEST(LinuxCoreDumpTest, GcoreRunsTheGdbBesideIt)
{
    EXPECT_EQ(LinuxCoreDump::gcoreDebuggerPath("/usr/bin/gcore"), "/usr/bin/gdb");
    EXPECT_EQ(LinuxCoreDump::gcoreDebuggerPath("/opt/gdb-15/bin/gcore"), "/opt/gdb-15/bin/gdb");
}

// #5295: the finished dump is reopened without blocking, so a FIFO swapped in at its name is refused (not a regular file)
// instead of holding the dump's worker in open() for good. Without O_NONBLOCK this open never returns.
TEST(LinuxCoreDumpTest, TheFinishedDumpsReopenDoesntBlockOnAFifoSwappedIn)
{
    // Checked first, so a regression fails here instead of hanging in the open() below.
    ASSERT_NE(LinuxCoreDump::FINISHED_DUMP_OPEN_FLAGS & O_NONBLOCK, 0);
    const TestSupport::ScopedTempDir dir("tasksmack_dump_fifo");
    const std::filesystem::path fifo = dir.path / "core.partial.1";
    ASSERT_EQ(::mkfifo(fifo.c_str(), 0600), 0);
    // POSIX open() is variadic
    const Posix::FdGuard opened(::open(fifo.c_str(), LinuxCoreDump::FINISHED_DUMP_OPEN_FLAGS));
    ASSERT_TRUE(opened.valid()) << "a read-only, non-blocking open of a FIFO returns at once";
    struct stat current = {};
    ASSERT_EQ(::fstat(opened.get(), &current), 0);
    EXPECT_FALSE(S_ISREG(current.st_mode)) << "so createDump() refuses it as not the file it made";
    EXPECT_NE(LinuxCoreDump::FINISHED_DUMP_OPEN_FLAGS & O_NOFOLLOW, 0) << "and still refuses a link";
}
} // namespace
// #4176: run as root, a dump goes only into a folder only root may change, from "/" down: no link, root's, and no
// group or other write (a sticky /tmp too), so no link can be planted where gcore writes by path.
TEST(LinuxCoreDumpTest, ARootSessionsDumpFolderIsOneOnlyRootMayChange)
{
    struct Entry
    {
        mode_t mode;
        uid_t uid;
    };
    const std::map<std::string, Entry> tree{
        {"/", {S_IFDIR | 0755, 0}},
        {"/root", {S_IFDIR | 0700, 0}},
        {"/root/dumps", {S_IFDIR | 0755, 0}},
        {"/tmp", {S_IFDIR | 01777, 0}},
        {"/home", {S_IFDIR | 0755, 0}},
        {"/home/u", {S_IFDIR | 0750, 1000}},
        {"/home/u/dumps", {S_IFDIR | 0755, 0}},
        {"/srv", {S_IFDIR | 0775, 0}},
        {"/var", {S_IFDIR | 0755, 0}},
        {"/var/link", {S_IFLNK | 0777, 0}},
    };
    const auto lstatOf = [&tree](const char* path, struct stat* out)
    {
        const auto found = tree.find(path);
        if (found == tree.end())
        {
            return -1;
        }
        *out = {};
        out->st_mode = found->second.mode;
        out->st_uid = found->second.uid;
        return 0;
    };
    using Platform::LinuxCoreDump::rootOnlyFolderRefusal;
    EXPECT_EQ(rootOnlyFolderRefusal("/root", lstatOf), std::nullopt);
    EXPECT_EQ(rootOnlyFolderRefusal("/root/dumps/", lstatOf), std::nullopt);
    EXPECT_TRUE(rootOnlyFolderRefusal("/tmp", lstatOf).has_value()) << "sticky, but anyone may add to it";
    EXPECT_TRUE(rootOnlyFolderRefusal("/home/u/dumps", lstatOf).has_value()) << "root's folder in a user's: they may swap it";
    EXPECT_TRUE(rootOnlyFolderRefusal("/srv", lstatOf).has_value()) << "group-writable";
    EXPECT_TRUE(rootOnlyFolderRefusal("/var/link", lstatOf)->contains("a link"));
    EXPECT_TRUE(rootOnlyFolderRefusal("root/dumps", lstatOf).has_value()) << "relative";
    EXPECT_TRUE(rootOnlyFolderRefusal("/root/../tmp", lstatOf).has_value()) << "\"..\"";
    EXPECT_TRUE(rootOnlyFolderRefusal("/nowhere", lstatOf).has_value()) << "can't be read";
    // A ".." as given is refused before normalizing, which would drop "link/.." and never look at the link the kernel
    // follows (/proc/<pid>/cwd/.., the #4177 review); "." too.
    EXPECT_TRUE(rootOnlyFolderRefusal("/var/link/..", lstatOf)->contains("\"..\"")) << "only /var would be checked";
    EXPECT_TRUE(rootOnlyFolderRefusal("/root/./dumps", lstatOf)->contains("\".\""));
}

// #4176: a user's own mount (udisks: nosuid,nodev) or a FUSE filesystem can report root as every owner (the #4177
// review): a root session's dump folder isn't on one.
TEST(LinuxCoreDumpTest, ARootSessionsDumpFolderIsntOnAUsersMount)
{
    using Platform::LinuxCoreDump::userMountRefusal;
    EXPECT_EQ(userMountRefusal("/root", 0, 0xEF53), std::nullopt) << "ext4, mounted at boot";
    EXPECT_TRUE(userMountRefusal("/media/u/img/dumps", ST_NOSUID | ST_NODEV, 0xEF53).has_value());
    EXPECT_TRUE(userMountRefusal("/media/u/img/dumps", ST_NODEV, 0xEF53).has_value());
    EXPECT_TRUE(userMountRefusal("/run/user/1000/fuse", 0, Platform::LinuxCoreDump::FUSE_FILESYSTEM_TYPE)->contains("FUSE"));
}

/// The process's umask, read without changing it.
[[nodiscard]] static mode_t currentUmask()
{
    const mode_t mask = ::umask(0);
    ::umask(mask);
    return mask;
}

TEST(LinuxCoreDumpTest, OverlappingDumpsKeepTheOwnerOnlyUmaskUntilTheLastOneEnds)
{
    // #4258: A saved 022, B saved 077, A restored 022 while B's gcore ran, then B restored 077 for good.
    const mode_t before = ::umask(S_IWGRP | S_IWOTH); // 022
    {
        auto first = std::make_unique<LinuxCoreDump::OwnerOnlyUmask>();
        EXPECT_EQ(currentUmask(), static_cast<mode_t>(S_IRWXG | S_IRWXO));
        auto second = std::make_unique<LinuxCoreDump::OwnerOnlyUmask>();
        first.reset();
        EXPECT_EQ(currentUmask(), static_cast<mode_t>(S_IRWXG | S_IRWXO)) << "the second dump still runs under 077";
        second.reset();
        EXPECT_EQ(currentUmask(), static_cast<mode_t>(S_IWGRP | S_IWOTH)) << "the last one out puts 022 back";
    }
    ::umask(before);
}

// #4761: the filesystems whose chmod may do nothing, from statfs()'s f_type; the usual Linux ones keep permissions.
TEST(LinuxCoreDumpTest, TheDrivesThatMayIgnorePermissionsAreKnownByType)
{
    for (const std::uint64_t ignoring : {0x01021997ULL /* 9p, WSL's drvfs */,
                                         0x4D44ULL /* FAT */,
                                         0x2011BAB0ULL /* exFAT */,
                                         0x5346544EULL /* ntfs */,
                                         0x7366746EULL /* ntfs3 */,
                                         0xFF534D42ULL /* CIFS */,
                                         0xFE534D42ULL /* SMB2 */,
                                         0x65735546ULL /* FUSE */})
    {
        EXPECT_TRUE(LinuxCoreDump::mayIgnorePermissions(ignoring)) << std::hex << ignoring;
    }
    for (const std::uint64_t keeping : {0xEF53ULL /* ext4 */,
                                        0x58465342ULL /* xfs */,
                                        0x9123683EULL /* btrfs */,
                                        0x01021994ULL /* tmpfs */,
                                        0x794C7630ULL /* overlayfs */})
    {
        EXPECT_FALSE(LinuxCoreDump::mayIgnorePermissions(keeping)) << std::hex << keeping;
    }
    // statfs()'s f_type is a signed long on some ABIs: a type read back sign-extended is still known.
    EXPECT_TRUE(LinuxCoreDump::mayIgnorePermissions(0xFFFFFFFFFF534D42ULL));
}

} // namespace Platform
