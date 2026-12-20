/// @file test_LocaleSetup.cpp
/// @brief The startup C/C++ locale selection (#1648, slice B), through a fake C runtime

#include "Core/LocaleSetup.h"

#include <SDL3/SDL_stdinc.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <clocale>
#include <cstdlib>
#include <exception>
#include <locale>
#include <string>
#include <utility>
#include <vector>

namespace Core::LocaleSetup
{
namespace
{

/// A fake C runtime: setlocale accepts only the names in `available` (plus "" and "C"), and records
/// every call. Plain function pointers can't capture, so the state is a test-wide singleton reset by
/// the fixture.
struct FakeCrt
{
    std::vector<std::string> available;
    std::string userName;
    std::string codeset = "UTF-8";
    std::string envCtype = "en_US.UTF-8"; // what setlocale(LC_ALL, "") selects
    std::string ctype = "C";              // the current LC_CTYPE name
    bool envFails = false;                // setlocale(LC_ALL, "") fails: the environment names a missing locale
    bool classicNumericFails = false;     // setlocale(LC_NUMERIC, "C") fails
    std::vector<std::pair<int, std::string>> calls;
};

FakeCrt& fake()
{
    static FakeCrt state; // NOLINT(cppcoreguidelines-avoid-non-const-global-variables) - fake C runtime state
    return state;
}

const char* fakeSetLocale(const int category, const char* name)
{
    FakeCrt& crt = fake();
    if (name == nullptr)
    {
        return crt.ctype.c_str();
    }
    crt.calls.emplace_back(category, name);
    const std::string requested(name);
    if ((requested.empty() && crt.envFails) || (category == LC_NUMERIC && requested == "C" && crt.classicNumericFails))
    {
        return nullptr;
    }
    if (requested.empty())
    {
        crt.ctype = crt.envCtype;
        return crt.ctype.c_str();
    }
    if (requested != "C" && std::ranges::find(crt.available, requested) == crt.available.end())
    {
        return nullptr;
    }
    if (category == LC_ALL || category == LC_CTYPE)
    {
        crt.ctype = requested;
    }
    return crt.ctype.c_str();
}

std::string fakeUserLocaleName()
{
    return fake().userName;
}

std::string fakeCodeset()
{
    return fake().codeset;
}

constexpr CRuntime FAKE_CRT{.setLocale = &fakeSetLocale, .userLocaleName = &fakeUserLocaleName, .codeset = &fakeCodeset};

class LocaleSetupTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        fake() = FakeCrt{};
    }
};

TEST(LocaleSetupCodesetTest, RecognisesUtf8Spellings)
{
    EXPECT_TRUE(isUtf8Codeset("UTF-8"));
    EXPECT_TRUE(isUtf8Codeset("utf8"));
    EXPECT_TRUE(isUtf8Codeset("Utf_8"));
    EXPECT_FALSE(isUtf8Codeset("ISO-8859-1"));
    EXPECT_FALSE(isUtf8Codeset("ANSI_X3.4-1968"));
    EXPECT_FALSE(isUtf8Codeset(""));
}

TEST(LocaleSetupCandidatesTest, WindowsTriesTheUserLocaleThenTheDefaultsWithUtf8)
{
    EXPECT_EQ(windowsCLocaleCandidates("de-DE"), (std::vector<std::string>{"de-DE.UTF-8", ".UTF-8", "C.UTF-8"}));
    EXPECT_EQ(windowsCLocaleCandidates(""), (std::vector<std::string>{".UTF-8", "C.UTF-8"}));
}

TEST(LocaleSetupCandidatesTest, LinuxKeepsTheLanguageAndSwapsTheCodeset)
{
    EXPECT_EQ(linuxCtypeCandidates("de_DE.ISO-8859-1"), (std::vector<std::string>{"de_DE.UTF-8", "C.UTF-8", "en_US.UTF-8"}));
    EXPECT_EQ(linuxCtypeCandidates("fr_FR@euro"), (std::vector<std::string>{"fr_FR.UTF-8", "C.UTF-8", "en_US.UTF-8"}));
    EXPECT_EQ(linuxCtypeCandidates("C"), (std::vector<std::string>{"C.UTF-8", "en_US.UTF-8"}));
    EXPECT_EQ(linuxCtypeCandidates("POSIX"), (std::vector<std::string>{"C.UTF-8", "en_US.UTF-8"}));
}

TEST_F(LocaleSetupTest, WindowsUsesTheUserLocaleWithUtf8AndClassicNumbers)
{
    fake().userName = "de-DE";
    fake().available = {"de-DE.UTF-8", ".UTF-8", "C.UTF-8"};
    const CLocaleOutcome outcome = applyWindowsCLocale(FAKE_CRT);
    EXPECT_EQ(outcome.chosen, "de-DE.UTF-8");
    EXPECT_TRUE(outcome.warnings.empty());
    ASSERT_FALSE(fake().calls.empty());
    EXPECT_EQ(fake().calls.back(), (std::pair<int, std::string>{LC_NUMERIC, "C"}));
}

TEST_F(LocaleSetupTest, WindowsFallsBackToTheDefaultUtf8Locale)
{
    fake().userName = "xx-YY";
    fake().available = {".UTF-8", "C.UTF-8"};
    const CLocaleOutcome outcome = applyWindowsCLocale(FAKE_CRT);
    EXPECT_EQ(outcome.chosen, ".UTF-8");
    EXPECT_EQ(outcome.warnings.size(), 1U);
}

TEST_F(LocaleSetupTest, WindowsFallsBackToCUtf8)
{
    fake().userName = "xx-YY";
    fake().available = {"C.UTF-8"};
    EXPECT_EQ(applyWindowsCLocale(FAKE_CRT).chosen, "C.UTF-8");
}

TEST_F(LocaleSetupTest, WindowsWithNoUtf8LocaleWarnsAndStillForcesClassicNumbers)
{
    fake().userName = "de-DE";
    const CLocaleOutcome outcome = applyWindowsCLocale(FAKE_CRT);
    EXPECT_TRUE(outcome.chosen.empty());
    EXPECT_EQ(outcome.warnings.size(), 1U);
    EXPECT_EQ(fake().calls.back(), (std::pair<int, std::string>{LC_NUMERIC, "C"}));
}

TEST_F(LocaleSetupTest, LinuxKeepsAUtf8UserLocale)
{
    fake().envCtype = "de_DE.UTF-8";
    const CLocaleOutcome outcome = applyLinuxCLocale(FAKE_CRT);
    EXPECT_EQ(outcome.chosen, "de_DE.UTF-8");
    EXPECT_FALSE(outcome.replacedCtype);
    EXPECT_TRUE(outcome.warnings.empty());
    EXPECT_EQ(fake().calls.front(), (std::pair<int, std::string>{LC_ALL, ""}));
    EXPECT_EQ(fake().calls.back(), (std::pair<int, std::string>{LC_NUMERIC, "C"}));
}

TEST_F(LocaleSetupTest, LinuxReplacesANonUtf8CtypeWithTheSameLanguage)
{
    fake().envCtype = "de_DE.ISO-8859-1";
    fake().codeset = "ISO-8859-1";
    fake().available = {"de_DE.UTF-8", "C.UTF-8"};
    const CLocaleOutcome outcome = applyLinuxCLocale(FAKE_CRT);
    EXPECT_EQ(outcome.chosen, "de_DE.UTF-8");
    EXPECT_TRUE(outcome.replacedCtype);
    EXPECT_EQ(outcome.warnings.size(), 1U);
}

TEST_F(LocaleSetupTest, LinuxPosixLocaleFallsBackToCUtf8ThenEnUs)
{
    fake().envCtype = "C";
    fake().codeset = "ANSI_X3.4-1968";
    fake().available = {"en_US.UTF-8"};
    const CLocaleOutcome outcome = applyLinuxCLocale(FAKE_CRT);
    EXPECT_EQ(outcome.chosen, "en_US.UTF-8");
    EXPECT_TRUE(outcome.replacedCtype);
    EXPECT_EQ(fake().calls.back(), (std::pair<int, std::string>{LC_NUMERIC, "C"}));
}

// #1891: the environment naming a locale that isn't installed, a non-UTF-8 LC_CTYPE with no UTF-8 locale
// to replace it, and a refused LC_NUMERIC reset each leave a warning, and the selection carries on.
TEST_F(LocaleSetupTest, LinuxWarnsWhenTheEnvironmentLocaleOrEveryUtf8LocaleIsMissing)
{
    fake().envFails = true;
    fake().ctype = "C";
    fake().codeset = "ANSI_X3.4-1968";
    fake().available = {};
    const CLocaleOutcome outcome = applyLinuxCLocale(FAKE_CRT);
    EXPECT_TRUE(outcome.chosen.empty());
    EXPECT_FALSE(outcome.replacedCtype);
    ASSERT_EQ(outcome.warnings.size(), 2U);
    EXPECT_TRUE(outcome.warnings[0].contains("not installed")) << outcome.warnings[0];
    EXPECT_TRUE(outcome.warnings[1].contains("no UTF-8 locale is available")) << outcome.warnings[1];
    EXPECT_TRUE(outcome.warnings[1].contains("C.UTF-8")) << "it names what it tried: " << outcome.warnings[1];
}

TEST_F(LocaleSetupTest, ARefusedClassicNumericResetIsWarnedAbout)
{
    fake().envCtype = "de_DE.UTF-8";
    fake().classicNumericFails = true;
    const CLocaleOutcome outcome = applyLinuxCLocale(FAKE_CRT);
    EXPECT_EQ(outcome.chosen, "de_DE.UTF-8");
    ASSERT_EQ(outcome.warnings.size(), 1U);
    EXPECT_EQ(outcome.warnings[0], R"(setlocale(LC_NUMERIC, "C") failed)");
}

// GetACP() through CRuntime (#4334): a legacy code page (the manifest missing or replaced, or Windows before 1903)
// is a warning, which a release log (warn and up) keeps; UTF-8 is none.
TEST_F(LocaleSetupTest, ALegacyActiveCodePageIsWarnedAbout)
{
    CRuntime crt = FAKE_CRT;
    crt.activeCodePage = []
    {
        return 1252U;
    };
    std::vector<std::string> warnings;
    EXPECT_EQ(checkActiveCodePage(crt, warnings), 1252U);
    ASSERT_EQ(warnings.size(), 1U);
    EXPECT_TRUE(warnings[0].contains("1252")) << warnings[0];
    EXPECT_TRUE(warnings[0].contains("activeCodePage")) << warnings[0];
    EXPECT_TRUE(warnings[0].contains("1903")) << warnings[0];
}

TEST_F(LocaleSetupTest, AUtf8ActiveCodePageIsNotWarnedAbout)
{
    CRuntime crt = FAKE_CRT;
    crt.activeCodePage = []
    {
        return 65001U;
    };
    std::vector<std::string> warnings;
    EXPECT_EQ(checkActiveCodePage(crt, warnings), 65001U);
    EXPECT_TRUE(warnings.empty());
}

TEST_F(LocaleSetupTest, NoActiveCodePageReaderMeansNoCodePageAndNoWarning)
{
    std::vector<std::string> warnings;
    EXPECT_EQ(checkActiveCodePage(FAKE_CRT, warnings), 0U); // Linux: no GetACP
    EXPECT_TRUE(warnings.empty());
}

TEST(LocaleSetupCppTest, UserNumericFacetsKeepTheUsersLocaleWhole)
{
    // NumericFacets::User (the UI's own numbers): the user's locale is the global one, numerics and all.
    const std::locale& user = std::locale::classic();
    const std::locale global = makeGlobalLocale(user, NumericFacets::User);
    EXPECT_EQ(global.name(), user.name());
}

TEST(LocaleSetupCppTest, UnknownLocaleNamesFallBackToClassicWithAWarning)
{
    std::string chosen;
    std::vector<std::string> warnings;
    const std::locale locale = makeFirstLocale({"no-such-locale.NOPE"}, chosen, warnings);
    EXPECT_EQ(chosen, "C");
    EXPECT_EQ(locale, std::locale::classic());
    EXPECT_EQ(warnings.size(), 1U);
}

TEST(LocaleSetupCppTest, ClassicGlobalKeepsTheDotWhileTheUserLocaleUsesTheComma)
{
#ifdef _WIN32
    const std::vector<std::string> names{"de-DE.UTF-8"};
#else
    const std::vector<std::string> names{"de_DE.UTF-8"};
#endif
    std::string chosen;
    std::vector<std::string> warnings;
    const std::locale user = makeFirstLocale(names, chosen, warnings);
    if (chosen == "C")
    {
        GTEST_SKIP() << names.front() << " is not available on this machine";
    }
    EXPECT_EQ(std::use_facet<std::numpunct<char>>(user).decimal_point(), ',');

    const std::locale global = makeGlobalLocale(user, NumericFacets::Classic);
    EXPECT_EQ(std::use_facet<std::numpunct<char>>(global).decimal_point(), '.');
    EXPECT_TRUE(std::use_facet<std::numpunct<char>>(global).grouping().empty());

    const std::locale userNumbers = makeGlobalLocale(user, NumericFacets::User);
    EXPECT_EQ(std::use_facet<std::numpunct<char>>(userNumbers).decimal_point(), ',');
}

TEST(LocaleSetupDescribeTest, NamesEveryField)
{
    const Summary summary{
        .activeCodePage = 65001,
        .cLocale = "de-DE.UTF-8",
        .globalLocaleName = "*",
        .userLocaleName = "de-DE.UTF-8",
        .warnings = {},
    };
    EXPECT_EQ(describe(summary), R"(Locale: GetACP()=65001 C="de-DE.UTF-8" C++ global="*" user="de-DE.UTF-8")");
    EXPECT_EQ(describe(Summary{}), R"(Locale: GetACP()=n/a C="" C++ global="" user="")");
    Summary overridden;
    overridden.userLocaleName = "de-DE.UTF-8";
    overridden.userLocaleOverridden = true;
    EXPECT_EQ(describe(overridden), R"(Locale: GetACP()=n/a C="" C++ global="" user="de-DE.UTF-8" (TASKSMACK_LOCALE))");
}

// ---- Display punctuation (#1648, slice E) ----

/// Numeric punctuation with a chosen decimal point, separator and grouping.
class FixedNumpunct : public std::numpunct<char>
{
  public:
    FixedNumpunct(char decimalPoint, char thousandsSep, std::string grouping)
        : m_DecimalPoint(decimalPoint), m_ThousandsSep(thousandsSep), m_Grouping(std::move(grouping))
    {}

  protected:
    [[nodiscard]] char do_decimal_point() const override
    {
        return m_DecimalPoint;
    }
    [[nodiscard]] char do_thousands_sep() const override
    {
        return m_ThousandsSep;
    }
    [[nodiscard]] std::string do_grouping() const override
    {
        return m_Grouping;
    }

  private:
    char m_DecimalPoint;
    char m_ThousandsSep;
    std::string m_Grouping;
};

[[nodiscard]] std::locale withNumpunct(char decimalPoint, char thousandsSep, std::string grouping)
{
    // std::locale takes ownership of the facet and deletes it with its last copy.
    // NOLINTNEXTLINE(cppcoreguidelines-owning-memory,clang-analyzer-cplusplus.NewDeleteLeaks)
    return {std::locale::classic(), new FixedNumpunct(decimalPoint, thousandsSep, std::move(grouping))};
}

TEST(LocaleSetupPunctuationTest, ClassicHasADotAndNoGrouping)
{
    const NumberPunctuation classic = numberPunctuation(std::locale::classic());
    EXPECT_EQ(classic.decimalPoint, '.');
    EXPECT_TRUE(classic.thousandsSep.empty());
    EXPECT_TRUE(classic.grouping.empty());
    EXPECT_EQ(classic, NumberPunctuation{});
    EXPECT_EQ(numberPunctuation(std::locale::classic(), "C"), NumberPunctuation{}) << "no OS lookup for C";
}

TEST(LocaleSetupPunctuationTest, TakesTheFacetsSeparators)
{
    const NumberPunctuation deDe = numberPunctuation(withNumpunct(',', '.', "\3"));
    EXPECT_EQ(deDe.decimalPoint, ',');
    EXPECT_EQ(deDe.thousandsSep, ".");
    EXPECT_EQ(deDe.grouping, "\3");
}

// numpunct<char> holds one byte of a multibyte separator (fr-FR's U+202F gives 0xE2): never half a
// UTF-8 character on screen.
TEST(LocaleSetupPunctuationTest, ALoneNonAsciiByteBecomesAWholeNoBreakSpace)
{
    const NumberPunctuation truncated = numberPunctuation(withNumpunct(',', '\xE2', "\3"));
    EXPECT_EQ(truncated.thousandsSep, "\xC2\xA0");
    EXPECT_EQ(truncated.decimalPoint, ',');
    const NumberPunctuation badDecimal = numberPunctuation(withNumpunct('\xD9', '.', "\3"));
    EXPECT_EQ(badDecimal.decimalPoint, ',') << "not '.', which already groups";
}

TEST(LocaleSetupPunctuationTest, NoGroupingMeansNoSeparator)
{
    const NumberPunctuation ungrouped = numberPunctuation(withNumpunct(',', '.', ""));
    EXPECT_TRUE(ungrouped.thousandsSep.empty());
    EXPECT_TRUE(ungrouped.grouping.empty());
}

// The real fr-FR locale, through the OS: its separator is a whole UTF-8 sequence (U+202F on
// Windows and current glibc, U+00A0 on older glibc), where the C++ facet holds one byte or a space.
TEST(LocaleSetupPunctuationTest, FrFrSeparatorComesWholeFromTheOs)
{
#ifdef _WIN32
    const std::string name = "fr-FR.UTF-8";
#else
    const std::string name = "fr_FR.UTF-8";
#endif
    std::locale french;
    try
    {
        french = std::locale(name);
    }
    catch (const std::exception&)
    {
        GTEST_SKIP() << name << " is not available on this machine";
    }
    const NumberPunctuation fr = numberPunctuation(french, name);
    EXPECT_EQ(fr.decimalPoint, ',');
#ifdef _WIN32
    EXPECT_EQ(fr.thousandsSep, "\xE2\x80\xAF");
#else
    EXPECT_TRUE(fr.thousandsSep == "\xE2\x80\xAF" || fr.thousandsSep == "\xC2\xA0") << fr.thousandsSep;
#endif
    EXPECT_FALSE(fr.grouping.empty());
}

TEST(LocaleSetupOverrideTest, TriesTheUtf8VariantFirst)
{
    EXPECT_EQ(localeOverrideCandidates("de-DE"), (std::vector<std::string>{"de-DE.UTF-8", "de-DE"}));
    EXPECT_EQ(localeOverrideCandidates("de_DE.UTF-8"), (std::vector<std::string>{"de_DE.UTF-8"}));
    EXPECT_TRUE(localeOverrideCandidates("").empty());
}

// initialize() sets the process's C and C++ locales once, for good, so each of these runs it in a
// death test's child process (forked, or re-executed under the threadsafe style) and reports through
// the exit code: nothing here changes the locale every other test in this process runs under.

/// Runs initialize() in a child with @p localeOverride as TASKSMACK_LOCALE (unset when empty) and
/// LC_ALL=C.UTF-8, and exits 0 when @p check accepts what it did.
template<typename Check> [[noreturn]] void initializeInChild(const char* localeOverride, Check check)
{
#ifndef _WIN32
    static_cast<void>(SDL_setenv_unsafe("LC_ALL", "C.UTF-8", 1));
#endif
    if (*localeOverride != '\0')
    {
        static_cast<void>(SDL_setenv_unsafe("TASKSMACK_LOCALE", localeOverride, 1));
    }
    else
    {
        static_cast<void>(SDL_unsetenv_unsafe("TASKSMACK_LOCALE"));
    }
    const Summary& summary = initialize(NumericFacets::Classic);
    std::exit(check(summary) ? 0 : 1); // NOLINT(concurrency-mt-unsafe) - the death test's own child
}

[[nodiscard]] bool localeAvailable(const char* name)
{
    try
    {
        static_cast<void>(std::locale(name));
        return true;
    }
    catch (const std::exception&)
    {
        return false;
    }
}

#ifndef _WIN32
TEST(LocaleSetupInitializeTest, SetsAUtf8UserLocaleAndKeepsClassicNumbers)
{
    EXPECT_EXIT(initializeInChild("",
                                  [](const Summary& summary)
                                  {
                                      const auto& numbers = std::use_facet<std::numpunct<char>>(std::locale());
                                      return !summary.cLocale.empty() && !summary.userLocaleOverridden && numbers.decimal_point() == '.' &&
                                             userNumberPunctuation().decimalPoint == '.' && !describe(summary).empty();
                                  }),
                ::testing::ExitedWithCode(0),
                "");
}

#endif

TEST(LocaleSetupInitializeTest, TheLocaleOverrideDecidesTheDisplayPunctuation)
{
#ifdef _WIN32
    constexpr const char* AVAILABLE = "fr-FR.UTF-8";
    constexpr const char* OVERRIDE_NAME = "fr-FR";
#else
    constexpr const char* AVAILABLE = "fr_FR.UTF-8";
    constexpr const char* OVERRIDE_NAME = "fr_FR";
#endif
    if (!localeAvailable(AVAILABLE))
    {
        GTEST_SKIP() << AVAILABLE << " isn't installed here";
    }
    // fr-FR: a decimal comma for display, while the program's own numbers stay classic.
    EXPECT_EXIT(initializeInChild(OVERRIDE_NAME,
                                  [](const Summary& summary)
                                  {
                                      const auto& numbers = std::use_facet<std::numpunct<char>>(std::locale());
                                      return summary.userLocaleOverridden && userNumberPunctuation().decimalPoint == ',' &&
                                             numbers.decimal_point() == '.';
                                  }),
                ::testing::ExitedWithCode(0),
                "");
}

// #3374: an override that names "C" is taken, though "C" is also what an unknown name falls back to: the display
// locale is the classic one by request. Every machine has it, so this runs where fr_FR.UTF-8 isn't installed.
TEST(LocaleSetupInitializeTest, AnOverrideNamingCIsTakenNotMistakenForAFallback)
{
    EXPECT_EXIT(initializeInChild("C",
                                  [](const Summary& summary)
                                  {
                                      return summary.userLocaleOverridden && userNumberPunctuation().decimalPoint == '.' &&
                                             userNumberPunctuation().thousandsSep.empty() &&
                                             std::ranges::none_of(summary.warnings,
                                                                  [](const std::string& warning)
                                                                  { return warning.contains("names no available locale"); });
                                  }),
                ::testing::ExitedWithCode(0),
                "");
}

TEST(LocaleSetupInitializeTest, AnOverrideNamingNoLocaleIsIgnoredWithAWarning)
{
    EXPECT_EXIT(initializeInChild("xx-NOWHERE",
                                  [](const Summary& summary)
                                  {
                                      return !summary.userLocaleOverridden &&
                                             std::ranges::any_of(summary.warnings,
                                                                 [](const std::string& warning)
                                                                 { return warning.contains("names no available locale"); });
                                  }),
                ::testing::ExitedWithCode(0),
                "");
}

#ifdef _WIN32
TEST(LocaleSetupPunctuationTest, AnOsLocaleNameWindowsDoesNotKnowKeepsTheFacetsPunctuation)
{
    // GetLocaleInfoEx refuses the name, so the OS has no say and the facet's separators stand.
    const std::locale german = withNumpunct(',', '.', "\3");
    const NumberPunctuation punctuation = numberPunctuation(german, "xx-NOWHERE-INVALID.UTF-8");
    EXPECT_EQ(punctuation.decimalPoint, ',');
    EXPECT_EQ(punctuation.thousandsSep, ".");
    EXPECT_EQ(punctuation.grouping, "\3");
}
#endif

} // namespace
} // namespace Core::LocaleSetup
