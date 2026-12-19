#pragma once

/// @file ImageMatchReport.h
/// @brief The text CiRealSystemImageMatchTest.NoRunningProcessIsRefusedAsChanged logs (#5314): every refused process
/// named in full, so a one-off refusal on a runner can be diagnosed. Plain strings only, so an ordinary unit test
/// (tests/Platform/test_ImageMatchReport.cpp) checks the text where the real-system test can't run.

#include <cstddef>
#include <cstdint>
#include <format>
#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace TestSupport
{

/// A process the comparison refused, and what can be told about its program without opening it for anything but reading.
struct RefusedProcess
{
    std::uint32_t pid = 0;
    std::string path;    ///< The image path, or "(path unreadable)"
    std::string version; ///< The file's version ("10.0.1.2"); empty when it can't be read
    std::string signer;  ///< The signature's signer; empty when unsigned or unread
    std::string error;   ///< Why it was refused
};

/// One refusal on one line: PID, path, version, signer, then the reason. A part that can't be read says so. The version
/// and signer are read from the file at that path now, which a refusal can't tell is the one the process runs (the file
/// may have been replaced, or be the very decoy refused), so the line says whose they are.
[[nodiscard]] inline std::string formatRefusal(const RefusedProcess& refused)
{
    return std::format("PID {} ({}; the file now at that path: version {}, signer {}): {}",
                       refused.pid,
                       refused.path,
                       refused.version.empty() ? "unreadable" : refused.version,
                       refused.signer.empty() ? "none or unreadable" : refused.signer,
                       refused.error);
}

/// The matched programs by file name, at most @p limit of them (the rest counted), so a long list is the only part cut.
[[nodiscard]] inline std::string formatMatched(const std::map<std::string, int>& matched, std::size_t limit)
{
    std::string text = "matched programs:";
    std::size_t shown = 0;
    for (const auto& [program, count] : matched)
    {
        if (shown == limit)
        {
            text += std::format(" ... and {} more programs;", matched.size() - limit);
            break;
        }
        text += std::format(" {} x{};", program, count);
        ++shown;
    }
    return text;
}

/// The whole log: the refused processes first and in full, then the counts, then the matched list (trimmed).
[[nodiscard]] inline std::string formatImageMatchReport(const std::vector<RefusedProcess>& refused,
                                                        int matched,
                                                        int notCompared,
                                                        std::string_view unconfirmed,
                                                        const std::map<std::string, int>& matchedPrograms,
                                                        std::size_t matchedLimit)
{
    std::string text = std::format("refused: {}", refused.size());
    for (const RefusedProcess& one : refused)
    {
        text += "\n  " + formatRefusal(one);
    }
    text += std::format("\ncompared and matched: {}; not compared (no read access): {}; unconfirmed:{}\n",
                        matched,
                        notCompared,
                        unconfirmed.empty() ? std::string(" none") : std::string(unconfirmed));
    text += formatMatched(matchedPrograms, matchedLimit);
    return text;
}

} // namespace TestSupport
