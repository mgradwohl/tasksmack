/// @file test_ProcessFilterCache.cpp
/// @brief Tests for App::ProcessFilterCache::isStale(): the Processes table's filtered indices are
/// keyed on the snapshot generation actually adopted (#1394)

#include "App/Panels/ProcessFilterCache.h"
#include "Domain/AccountName.h"
#include "Domain/ProcessModel.h"
#include "Domain/ProcessSnapshot.h"
#include "Mocks/MockProbes.h"
#include "Platform/AsciiCase.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <string_view>
#include <utility>
#include <vector>

namespace
{

using App::ProcessFilterCache::isStale;
using TestMocks::makeProcessCounters;
using TestMocks::MockProcessProbe;

TEST(ProcessFilterCacheTest, SameGenerationAndSearchIsFresh)
{
    EXPECT_FALSE(isStale(7, 7, "bash", "bash"));
    EXPECT_FALSE(isStale(7, 7, "", ""));
}

TEST(ProcessFilterCacheTest, NewGenerationOrSearchIsStale)
{
    EXPECT_TRUE(isStale(8, 7, "bash", "bash"));
    EXPECT_TRUE(isStale(7, 7, "bas", "bash"));
    EXPECT_TRUE(isStale(7, 8, "", "")); // Any mismatch, not only a newer generation
}

TEST(ProcessFilterCacheTest, AGenerationPublishedBeforeAdoptionMakesTheIndicesStale)
{
    // The race in #1394: renderContent() read snapshotVersion(), a new generation was published,
    // and only then were the snapshots adopted. Keyed on the version read first, the filter cache
    // looked fresh while the adopted vector had shrunk under its indices.
    auto probe = std::make_unique<MockProcessProbe>();
    auto* rawProbe = probe.get();
    rawProbe->setCounters({makeProcessCounters(100, "a", 'S', 1000, 0, 1000),
                           makeProcessCounters(200, "b", 'S', 1000, 0, 1000),
                           makeProcessCounters(300, "c", 'S', 1000, 0, 1000)});
    rawProbe->setTotalCpuTime(100000);
    Domain::ProcessModel model(std::move(probe));
    model.refresh();

    // Adopt the first generation and build "indices" for it, as the panel does.
    std::shared_ptr<const std::vector<Domain::ProcessSnapshot>> adopted;
    std::uint64_t adoptedVersion = 0;
    ASSERT_TRUE(model.tryCopySnapshotsIfNewer(0, adopted, adoptedVersion));
    ASSERT_EQ(adopted->size(), 3U);
    const std::uint64_t filterVersion = adoptedVersion;
    const std::vector<std::size_t> filteredIndices{0, 1, 2};

    // Next frame: the version is read, then a shorter generation lands before adoption.
    const std::uint64_t versionReadBeforeAdopting = model.snapshotVersion();
    rawProbe->setCounters({makeProcessCounters(100, "a", 'S', 2000, 0, 1000)});
    rawProbe->setTotalCpuTime(200000);
    model.refresh();
    ASSERT_TRUE(model.tryCopySnapshotsIfNewer(adoptedVersion, adopted, adoptedVersion));
    ASSERT_EQ(adopted->size(), 1U);

    // The old key says the indices still fit, though two of them are now out of range...
    EXPECT_FALSE(isStale(versionReadBeforeAdopting, filterVersion, "", ""));
    EXPECT_GE(filteredIndices.back(), adopted->size());
    // ...the adopted generation says rebuild.
    EXPECT_TRUE(isStale(adoptedVersion, filterVersion, "", ""));
}

// The filter's match (#838): the name or the command line, ASCII case aside, never allocating. The
// fold itself is Platform::containsIgnoreCase (#2566), tested in tests/Platform/test_AsciiCase.cpp;
// these check the filter's contract through it.
static_assert(Platform::containsIgnoreCase("Microsoft Edge", "EDGE"));
static_assert(App::ProcessFilterCache::matches("msedge.exe", R"("C:\Program Files\msedge.exe" --type=renderer)", "renderer"));

TEST(ProcessFilterMatchTest, ContainsIgnoresAsciiCaseAnywhereInTheText)
{
    using Platform::containsIgnoreCase;
    EXPECT_TRUE(containsIgnoreCase("rust-analyzer", "Analyzer"));
    EXPECT_TRUE(containsIgnoreCase("rust-analyzer", "RUST"));
    EXPECT_TRUE(containsIgnoreCase("rust-analyzer", "rust-analyzer"));
    EXPECT_TRUE(containsIgnoreCase("aaab", "aab")); // a partial match before the real one
    EXPECT_FALSE(containsIgnoreCase("rust-analyzer", "rust-analyzerX"));
    EXPECT_FALSE(containsIgnoreCase("rust", "rusty"));
    EXPECT_FALSE(containsIgnoreCase("", "a"));
}

TEST(ProcessFilterMatchTest, AnEmptyTermMatchesEverything)
{
    using App::ProcessFilterCache::matches;
    using Platform::containsIgnoreCase;
    EXPECT_TRUE(containsIgnoreCase("", ""));
    EXPECT_TRUE(containsIgnoreCase("bash", ""));
    EXPECT_TRUE(matches("", "", ""));
}

TEST(ProcessFilterMatchTest, EveryLetterFoldsNotJustAscii)
{
    // #4302: the filter folds by Unicode simple case folding, so É matches é.
    using App::ProcessFilterCache::matches;
    EXPECT_TRUE(matches("Résumé.exe", "", "RÉSUMÉ"));
    EXPECT_TRUE(matches("Émile.exe", "", "émile"));
    EXPECT_TRUE(matches("", "C:\\Tools\\[x]_1.exe", "[X]_1")); // punctuation and digits as they are
    EXPECT_FALSE(matches("Résumé.exe", "", "resume"));         // no accent stripping: é is not e
}

TEST(ProcessFilterMatchTest, ANonAsciiTermMatchesTheOwnersAccount)
{
    // #4302: "élodie" found no process owned by PC\Élodie.
    EXPECT_TRUE(Domain::AccountName::matches("PC", "Élodie", "élodie"));
    EXPECT_TRUE(Domain::AccountName::matches("PC", "Élodie", "pc\\élo"));
    EXPECT_FALSE(Domain::AccountName::matches("PC", "Élodie", "elodie"));
}

TEST(ProcessFilterMatchTest, TheFilterMatchesTheNameOrTheCommandLine)
{
    using App::ProcessFilterCache::matches;
    constexpr std::string_view NAME = "python3";
    constexpr std::string_view COMMAND = "/usr/bin/python3 -m http.server 8080";
    EXPECT_TRUE(matches(NAME, COMMAND, "PYTHON"));      // in both
    EXPECT_TRUE(matches(NAME, COMMAND, "http.server")); // only in the command line
    EXPECT_TRUE(matches(NAME, COMMAND, "8080"));
    EXPECT_FALSE(matches(NAME, COMMAND, "node"));
    EXPECT_TRUE(matches(NAME, "", "pyth")); // a process whose command line could not be read
}

// #3328: the filter finds a process by its owner too, by the short name or by DOMAIN\user.
TEST(ProcessFilterMatchTest, TheFilterMatchesTheOwnersAccount)
{
    using App::ProcessFilterCache::matches;
    constexpr std::string_view NAME = "notepad.exe";
    constexpr std::string_view COMMAND = "C:\\Windows\\notepad.exe";
    EXPECT_TRUE(matches(NAME, COMMAND, "CORP", "alice", "alice"));
    EXPECT_TRUE(matches(NAME, COMMAND, "CORP", "alice", "corp\\al"));
    EXPECT_TRUE(matches(NAME, COMMAND, "CORP", "alice", "NOTEPAD")); // the name still matches
    EXPECT_FALSE(matches(NAME, COMMAND, "PC", "alice", "corp\\alice"));
    EXPECT_TRUE(matches(NAME, COMMAND, "", "root", "root")); // Linux: the user name, no domain
    EXPECT_FALSE(matches(NAME, COMMAND, "", "", "alice"));
    EXPECT_TRUE(matches(NAME, COMMAND, "", "", "")); // an empty term keeps every row
}

// #4757: a PID is found by its first digits; any other term says nothing about PIDs.
TEST(ProcessFilterMatchTest, AnAllDigitsTermMatchesTheStartOfThePid)
{
    using App::ProcessFilterCache::matchesPid;
    EXPECT_TRUE(matchesPid(4120, "4120"));
    EXPECT_TRUE(matchesPid(4120, "41"));
    EXPECT_FALSE(matchesPid(4120, "120")); // not in the middle
    EXPECT_FALSE(matchesPid(4120, "41200"));
    EXPECT_FALSE(matchesPid(4120, "41a"));
    EXPECT_FALSE(matchesPid(4120, " 41"));
    EXPECT_FALSE(matchesPid(4120, "-4"));
    EXPECT_FALSE(matchesPid(4120, ""));
    EXPECT_TRUE(matchesPid(0, "0")); // Windows' System Idle Process
    EXPECT_TRUE(matchesPid(std::numeric_limits<std::int32_t>::max(), "2147483647"));
}

} // namespace
