/// @file test_ImageMatchReport.cpp
/// @brief The log of the real-system image-match test names a refused process, its version and signer, and lists the
/// refused before the matched (#5314). Ordinary unit test: the real-system test itself skips off a CI runner.

#include "Support/ImageMatchReport.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <format>
#include <map>
#include <string>
#include <vector>

namespace
{

using TestSupport::formatImageMatchReport;
using TestSupport::formatMatched;
using TestSupport::formatRefusal;
using TestSupport::RefusedProcess;

TEST(ImageMatchReportTest, ARefusalNamesItsPathVersionAndSigner)
{
    const std::string text = formatRefusal({
        .pid = 3200,
        .path = "C:\\Tools\\patcher.exe",
        .version = "1.2.3.4",
        .signer = "Example Corp",
        .error = "Its image in memory doesn't match its executable",
    });
    EXPECT_NE(text.find("PID 3200"), std::string::npos) << text;
    EXPECT_NE(text.find("C:\\Tools\\patcher.exe"), std::string::npos) << text;
    EXPECT_NE(text.find("the file now at that path: version 1.2.3.4, signer Example Corp"), std::string::npos)
        << "said to be the file now at the path, which may not be the one the process runs: " << text;
    EXPECT_NE(text.find("doesn't match"), std::string::npos) << text;
}

TEST(ImageMatchReportTest, APartThatCantBeReadSaysSo)
{
    const std::string text = formatRefusal({
        .pid = 4,
        .path = "(path unreadable)",
        .version = "",
        .signer = "",
        .error = "why",
    });
    EXPECT_NE(text.find("version unreadable,"), std::string::npos) << text;
    EXPECT_NE(text.find("signer none or unreadable"), std::string::npos) << text;
}

TEST(ImageMatchReportTest, TheRefusedListComesBeforeTheMatchedOneAndIsNeverTrimmed)
{
    std::map<std::string, int> matched;
    for (int i = 0; i < 100; ++i)
    {
        matched[std::format("prog{:03}.exe", i)] = 1;
    }
    std::vector<RefusedProcess> refused;
    for (std::uint32_t pid = 1; pid <= 30; ++pid)
    {
        refused.push_back({
            .pid = pid,
            .path = std::format("C:\\r{}.exe", pid),
            .version = "1.0",
            .signer = "S",
            .error = "changed",
        });
    }
    const std::string text = formatImageMatchReport(refused, 100, 2, "", matched, 10);
    const std::size_t refusedAt = text.find("PID 1 (");
    const std::size_t matchedAt = text.find("matched programs:");
    ASSERT_NE(refusedAt, std::string::npos) << text;
    ASSERT_NE(matchedAt, std::string::npos) << text;
    EXPECT_LT(refusedAt, matchedAt);
    EXPECT_NE(text.find("PID 30 ("), std::string::npos) << text; // the last refusal is in full
    EXPECT_LT(text.find("PID 30 ("), matchedAt);
    EXPECT_NE(text.find("... and 90 more programs"), std::string::npos) << text; // only the matched list is cut
    EXPECT_EQ(text.find("prog010.exe"), std::string::npos) << text;
}

TEST(ImageMatchReportTest, TheMatchedListUnderTheLimitIsWhole)
{
    const std::string text = formatMatched({{"a.exe", 2}, {"b.exe", 1}}, 10);
    EXPECT_EQ(text, "matched programs: a.exe x2; b.exe x1;");
}

} // namespace
