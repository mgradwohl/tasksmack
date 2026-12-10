// Tests for TestSupport::ScopedEnv, the tests' one environment-variable guard (#4361).

#include "Support/ScopedEnv.h"

#include <gtest/gtest-spi.h>
#include <gtest/gtest.h>

#include <cstdlib>
#include <optional>
#include <string>

namespace
{

constexpr const char* NAME = "TASKSMACK_SCOPED_ENV_TEST";

/// The variable's value, or nothing when it isn't set.
[[nodiscard]] std::optional<std::string> current()
{
    const char* const value = std::getenv(NAME); // NOLINT(concurrency-mt-unsafe) - the test's own thread
    return value != nullptr ? std::optional<std::string>(value) : std::nullopt;
}

/// What a test body does when an ASSERT fails inside the guard's scope: it returns at once, before any restore
/// written after it.
void setThenFailFatally()
{
    const TestSupport::ScopedEnv scoped(NAME, "during");
    ASSERT_EQ(current(), std::optional<std::string>("during"));
    ASSERT_TRUE(false) << "the fatal failure this test expects";
}

TEST(ScopedEnvTest, ASetVariableGetsItsEarlierValueBack)
{
    const TestSupport::ScopedEnv before(NAME, "before");
    {
        const TestSupport::ScopedEnv scoped(NAME, "during");
        EXPECT_TRUE(scoped.applied());
        EXPECT_EQ(current(), std::optional<std::string>("during"));
    }
    EXPECT_EQ(current(), std::optional<std::string>("before"));
}

TEST(ScopedEnvTest, AnUnsetVariableIsUnsetAgain)
{
    const TestSupport::ScopedEnv absent(NAME, std::nullopt);
    ASSERT_FALSE(current().has_value());
    {
        const TestSupport::ScopedEnv scoped(NAME, "during");
        EXPECT_EQ(current(), std::optional<std::string>("during"));
    }
    EXPECT_FALSE(current().has_value()) << "not set to an empty value: unset, as it was";
}

TEST(ScopedEnvTest, UnsettingAndSettingAgainStillRestoresTheValueFromBefore)
{
    const TestSupport::ScopedEnv before(NAME, "before");
    {
        const TestSupport::ScopedEnv scoped(NAME, std::nullopt);
        EXPECT_TRUE(scoped.applied());
        EXPECT_FALSE(current().has_value());
        EXPECT_TRUE(scoped.set("again"));
        EXPECT_EQ(current(), std::optional<std::string>("again"));
    }
    EXPECT_EQ(current(), std::optional<std::string>("before"));
}

TEST(ScopedEnvTest, ANullPointerUnsetsTheVariable)
{
    const TestSupport::ScopedEnv before(NAME, "before");
    {
        const char* const absent = nullptr; // as getenv() gives for a variable that isn't set
        const TestSupport::ScopedEnv scoped(NAME, absent);
        EXPECT_TRUE(scoped.applied());
        EXPECT_FALSE(current().has_value());
    }
    EXPECT_EQ(current(), std::optional<std::string>("before"));
}

TEST(ScopedEnvTest, AnEmptyValueIsSetNotUnset)
{
    const TestSupport::ScopedEnv scoped(NAME, "");
    EXPECT_EQ(current(), std::optional<std::string>(""));
}

// The issue's validation: a fatal ASSERT inside the scope returns from the body, and the variable is still put back.
TEST(ScopedEnvTest, AFailedAssertLeavesTheVariableAsItWas)
{
    const TestSupport::ScopedEnv before(NAME, "before");
    EXPECT_FATAL_FAILURE(setThenFailFatally(), "the fatal failure this test expects");
    EXPECT_EQ(current(), std::optional<std::string>("before"));
}

} // namespace
