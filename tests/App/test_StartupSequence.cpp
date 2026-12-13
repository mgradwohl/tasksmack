/// @file test_StartupSequence.cpp
/// @brief The order TaskSmack starts in (#4362): App/StartupSequence.h has why each step waits for the one before it.

#include "App/StartupSequence.h"

#include <gtest/gtest.h>

#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

namespace App
{
namespace
{

/// Steps that write down their names in @p ran.
[[nodiscard]] StartupSteps recordingSteps(std::vector<std::string>& ran, bool lessPrivileged, std::optional<int> lockExitCode)
{
    return {
        .environmentMayBeLessPrivileged =
            [&ran, lessPrivileged]
        {
            ran.emplace_back("check environment");
            return lessPrivileged;
        },
        .ignoreWritingHooks = [&ran] { ran.emplace_back("ignore writing hooks"); },
        .chooseConfigFolder = [&ran] { ran.emplace_back("choose config folder"); },
        .takeInstanceLock =
            [&ran, lockExitCode]
        {
            ran.emplace_back("take lock");
            return lockExitCode;
        },
        .openLog = [&ran] { ran.emplace_back("open log"); },
        .readHooks = [&ran] { ran.emplace_back("read hooks"); },
        .loadConfig = [&ran] { ran.emplace_back("load config"); },
    };
}

TEST(StartupSequenceTest, TheStepsRunInOrder)
{
    std::vector<std::string> ran;
    EXPECT_EQ(runStartup(recordingSteps(ran, false, std::nullopt)), std::nullopt);
    EXPECT_EQ(
        ran, (std::vector<std::string>{"check environment", "choose config folder", "take lock", "open log", "read hooks", "load config"}));
}

TEST(StartupSequenceTest, ALessPrivilegedEnvironmentsWritingHooksAreIgnoredBeforeAnyOtherStep)
{
    std::vector<std::string> ran;
    EXPECT_EQ(runStartup(recordingSteps(ran, true, std::nullopt)), std::nullopt);
    EXPECT_EQ(
        ran,
        (std::vector<std::string>{
            "check environment", "ignore writing hooks", "choose config folder", "take lock", "open log", "read hooks", "load config"}));
}

// The log's file is truncated as it opens, so a second TaskSmack that got that far would erase the running one's.
TEST(StartupSequenceTest, ASecondTaskSmackStopsAtTheLockWithoutOpeningTheLog)
{
    for (const int code : {0, 3})
    {
        std::vector<std::string> ran;
        EXPECT_EQ(runStartup(recordingSteps(ran, false, code)), std::optional<int>(code));
        EXPECT_EQ(ran, (std::vector<std::string>{"check environment", "choose config folder", "take lock"}));
    }
}

TEST(StartupSequenceTest, AStepThatThrowsEndsTheStart)
{
    std::vector<std::string> ran;
    StartupSteps steps = recordingSteps(ran, false, std::nullopt);
    steps.takeInstanceLock = [] -> std::optional<int>
    {
        throw std::runtime_error("lock");
    };
    EXPECT_THROW(static_cast<void>(runStartup(steps)), std::runtime_error);
    EXPECT_EQ(ran, (std::vector<std::string>{"check environment", "choose config folder"}));
}

} // namespace
} // namespace App
