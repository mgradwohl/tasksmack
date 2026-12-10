/// @file test_NonAsciiRoundTrips.cpp
/// @brief Non-ASCII text through every place a path or name crosses an encoding boundary (#1648,
/// slice C): the config directory and config.toml, user themes, the log file, the startup selection
/// by process name, process names and command lines from the probes to the Processes table, and the
/// argument handed to the system's file opener.
///
/// This binary has no application manifest, so on Windows it runs in the system's ANSI code page
/// (often 1252), not UTF-8. Every test here passes without activeCodePage: the code under test must
/// convert paths explicitly (Core/Utf8Path.h, W APIs, the native path), never through the code page.
/// Everything is written under a fresh temporary directory with a non-ASCII name, removed afterwards.

#include "App/ActiveTabChangedEvent.h"
#include "App/MainTabId.h"
#include "App/PanelPlatformTypes.h"
#include "App/Panels/ProcessesPanel.h"
#include "App/Panels/SystemInfoSections.h"
#include "App/PlatformOpen.h"
#include "App/SelectOverride.h"
#include "App/UserConfig.h"
#include "Core/ConfigDirOverride.h"
#include "Core/Event.h"
#include "Core/LogFileSink.h"
#include "Core/Utf8Path.h"
#include "Domain/ProcessModel.h"
#include "Domain/ProcessSnapshot.h"
#include "Domain/StartAtLogin.h"
#include "Domain/Utf8Sanitize.h"
#include "Mocks/MockProbes.h"
#include "NonAsciiTestNames.h"
#include "Platform/ProcessTypes.h"
#ifdef _WIN32
#include "Platform/Windows/WinString.h"
#endif
#include "UI/ThemeLoader.h"

#include <gtest/gtest.h>
#include <imgui.h>
#include <imgui_internal.h>
#include <implot.h>
#include <spdlog/details/log_msg.h>
#include <spdlog/logger.h>

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <format>
#include <fstream>
#include <ios>
#include <iterator>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#endif

namespace
{

using TestSupport::allNonAsciiNames;
using TestSupport::CJK_NAME;
using TestSupport::EMOJI_NAME;
using TestSupport::INVALID_UTF8_NAMES;
using TestSupport::LATIN_NAME;
using TestSupport::NON_ASCII_NAMES;
using TestSupport::NonAsciiTempDir;
using TestSupport::RTL_NAME;

/// Not valid UTF-8: a truncated two-byte sequence, a lone continuation byte, and 0xFF (never valid).
constexpr std::string_view INVALID_UTF8 = "bad\xC3(\x80\xFFname";

[[nodiscard]] std::string readWholeFile(const std::filesystem::path& path)
{
    std::ifstream file(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
}

/// The names of @p dir's entries, as UTF-8.
[[nodiscard]] std::vector<std::string> entryNames(const std::filesystem::path& dir)
{
    std::vector<std::string> names;
    std::error_code ec;
    for (std::filesystem::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec))
    {
        names.push_back(Core::pathToUtf8(it->path().filename()));
    }
    std::ranges::sort(names);
    return names;
}

class NonAsciiRoundTripTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        if (!m_Dir.created())
        {
            GTEST_SKIP() << "The filesystem refused a non-ASCII directory name under the temp directory";
        }
    }

    [[nodiscard]] const std::filesystem::path& dir() const noexcept
    {
        return m_Dir.path();
    }

  private:
    NonAsciiTempDir m_Dir;
};

// ========== Paths and UTF-8 text ==========

TEST_F(NonAsciiRoundTripTest, PathTextRoundTripsEveryName)
{
    for (const std::string_view name : NON_ASCII_NAMES)
    {
        const std::filesystem::path path = Core::utf8ToPath(name);
        EXPECT_EQ(Core::pathToUtf8(path), name);
        EXPECT_EQ(Core::utf8ToPath(Core::pathToUtf8(dir() / path)), dir() / path);
    }
}

#ifdef _WIN32
TEST(NonAsciiPathTest, NarrowConversionIsUnsafeWithoutTheManifest)
{
    // Why every path above goes through Core::pathToUtf8 / utf8ToPath: without activeCodePage the
    // narrow conversions use the system code page. Recorded so a failure elsewhere can be read
    // against the code page this run had.
    const UINT codePage = GetACP();
    RecordProperty("GetACP", static_cast<int>(codePage));
    if (codePage == CP_UTF8)
    {
        GTEST_SKIP() << "The system code page is UTF-8 (the \"Beta: Use Unicode UTF-8\" setting), so narrow conversions are safe here";
    }
    const std::filesystem::path cjk = Core::utf8ToPath(CJK_NAME);
    std::string narrow;
    bool threw = false;
    try
    {
        narrow = cjk.string();
    }
    catch (const std::system_error&)
    {
        threw = true;
    }
    // Either it can't be represented at all, or it comes out as something other than UTF-8.
    EXPECT_TRUE(threw || narrow != CJK_NAME) << "GetACP() = " << codePage;
}
#endif

// ========== Config directory and config.toml ==========

class NonAsciiConfigTest : public NonAsciiRoundTripTest
{
  protected:
    void SetUp() override
    {
        NonAsciiRoundTripTest::SetUp();
        if (IsSkipped())
        {
            return;
        }
        m_OriginalPath = App::UserConfig::get().configPath();
    }

    void TearDown() override
    {
        if (!m_OriginalPath.empty())
        {
            App::UserConfig::get().resetConfigPathForTesting(m_OriginalPath);
        }
    }

  private:
    std::filesystem::path m_OriginalPath;
};

TEST_F(NonAsciiConfigTest, ConfigDirOverrideNamesTheExactDirectory)
{
    // TASKSMACK_CONFIG_DIR's value is UTF-8 (SDL_getenv converts the UTF-16 environment).
    const std::string value = Core::pathToUtf8(dir() / "config");
    const std::optional<std::filesystem::path> parsed = Core::ConfigDirOverride::parse(value.c_str());
    ASSERT_TRUE(parsed.has_value());
    EXPECT_EQ(parsed.value_or(std::filesystem::path{}), dir() / "config");
}

TEST_F(NonAsciiConfigTest, ConfigSavesAndLoadsUnderANonAsciiDirectoryWithNonAsciiValues)
{
    // A config directory that doesn't exist yet (save() creates it), named like the others, as
    // TASKSMACK_CONFIG_DIR would give it.
    const std::string configDirText = std::format("{}/{}-config", Core::pathToUtf8(dir()), allNonAsciiNames());
    const std::optional<std::filesystem::path> configDir = Core::ConfigDirOverride::parse(configDirText.c_str());
    ASSERT_TRUE(configDir.has_value());
    const std::filesystem::path configPath = configDir.value_or(std::filesystem::path{}) / "config.toml";

    // The free-text settings: the theme id (a user theme's file name) and the table layout.
    const std::string themeId = allNonAsciiNames();
    const std::string layout = std::format("Name {} | {}", RTL_NAME, EMOJI_NAME);

    auto& config = App::UserConfig::get();
    config.resetConfigPathForTesting(configPath);
    config.settings().themeId = themeId;
    config.settings().processTableLayout = layout;
    config.save();

    // At exactly that path: no sibling under a mangled name.
    ASSERT_TRUE(std::filesystem::exists(configPath));
    EXPECT_EQ(entryNames(dir()), std::vector<std::string>{std::format("{}-config", allNonAsciiNames())});
    // Stored as UTF-8 text, not escaped and not in the code page.
    const std::string text = readWholeFile(configPath);
    EXPECT_TRUE(text.contains(themeId)) << text;
    EXPECT_TRUE(text.contains(layout)) << text;

    config.resetConfigPathForTesting(configPath); // defaults again, so load() must read the file
    ASSERT_NE(config.settings().themeId, themeId);
    config.load();
    EXPECT_EQ(config.settings().themeId, themeId);
    EXPECT_EQ(config.settings().processTableLayout, layout);

    // A second save merges into the existing file, which save() reads back first.
    config.settings().processTableLayout = std::string(LATIN_NAME);
    config.save();
    config.resetConfigPathForTesting(configPath);
    config.load();
    EXPECT_EQ(config.settings().themeId, themeId);
    EXPECT_EQ(config.settings().processTableLayout, LATIN_NAME);
}

#ifdef _WIN32
/// @p path with each lone surrogate replaced by U+FFFD: the folder its UTF-8 text (Core::pathToUtf8()) names.
[[nodiscard]] std::filesystem::path replacementTwin(const std::filesystem::path& path)
{
    std::wstring native = path.native();
    std::ranges::replace(native, TestSupport::LONE_SURROGATE, static_cast<wchar_t>(0xFFFD));
    return native;
}

/// A folder made beside a LoneSurrogateTempDir, under its U+FFFD twin's name, removed on destruction.
class ReplacementTwinDir
{
  public:
    explicit ReplacementTwinDir(const std::filesystem::path& lone) : m_Path(replacementTwin(lone))
    {
        std::error_code ec;
        m_Created = std::filesystem::create_directory(m_Path, ec) && !ec;
    }
    ~ReplacementTwinDir()
    {
        if (m_Created)
        {
            try
            {
                std::error_code ec;
                std::filesystem::remove_all(m_Path, ec);
            }
            catch (...) // NOLINT(bugprone-empty-catch) - best effort; never throws from a destructor
            {}
        }
    }
    ReplacementTwinDir(const ReplacementTwinDir&) = delete;
    ReplacementTwinDir& operator=(const ReplacementTwinDir&) = delete;
    ReplacementTwinDir(ReplacementTwinDir&&) = delete;
    ReplacementTwinDir& operator=(ReplacementTwinDir&&) = delete;

    [[nodiscard]] bool created() const noexcept
    {
        return m_Created;
    }
    [[nodiscard]] const std::filesystem::path& path() const noexcept
    {
        return m_Path;
    }

  private:
    std::filesystem::path m_Path;
    bool m_Created = false;
};

void writeText(const std::filesystem::path& path, std::string_view text)
{
    std::ofstream file(path, std::ios::binary);
    file << text;
}

// #4315: config.toml was opened through its UTF-8 name (toml::parse_file), so a config folder whose name holds a lone
// surrogate opened its U+FFFD twin instead: here a decoy there. It is read, and saved, by its own path.
TEST_F(NonAsciiConfigTest, ConfigInALoneSurrogateFolderIsLoadedAndSavedThere)
{
    const TestSupport::LoneSurrogateTempDir lone;
    if (!lone.created())
    {
        GTEST_SKIP() << "the filesystem refused a lone surrogate in a folder name";
    }
    const ReplacementTwinDir twin(lone.path());
    ASSERT_TRUE(twin.created());
    writeText(twin.path() / "config.toml", "[theme]\nid = \"decoy\"\n");
    const std::filesystem::path configPath = lone.path() / "config.toml";
    writeText(configPath, "[theme]\nid = \"real\"\n");

    auto& config = App::UserConfig::get();
    config.resetConfigPathForTesting(configPath);
    config.load();
    EXPECT_EQ(config.settings().themeId, "real") << "the file the path names, not its U+FFFD twin";

    config.settings().themeId = "saved";
    config.save();
    EXPECT_TRUE(readWholeFile(configPath).contains("id = 'saved'")) << readWholeFile(configPath);
    EXPECT_EQ(readWholeFile(twin.path() / "config.toml"), "[theme]\nid = \"decoy\"\n") << "the twin is never written";
    EXPECT_EQ(entryNames(lone.path()), std::vector<std::string>{"config.toml"}) << "no staging file left behind";
}

// #4318 with #4315: a config.toml that isn't UTF-8, in a folder whose name holds a lone surrogate, is kept, and the
// problem recorded for the user names it as valid UTF-8 (U+FFFD for the surrogate).
TEST_F(NonAsciiConfigTest, ANonUtf8ConfigInALoneSurrogateFolderIsKeptAndNamedInValidUtf8)
{
    const TestSupport::LoneSurrogateTempDir lone;
    if (!lone.created())
    {
        GTEST_SKIP() << "the filesystem refused a lone surrogate in a folder name";
    }
    const std::filesystem::path configPath = lone.path() / "config.toml";
    const std::string original = "[theme]\nid = \"caf\xE9\"\n"; // a cp1252 e-acute
    writeText(configPath, original);

    auto& config = App::UserConfig::get();
    config.resetConfigPathForTesting(configPath);
    config.load();
    const std::string problem = config.fileProblem();
    EXPECT_TRUE(problem.contains("line 2")) << problem;
    EXPECT_TRUE(problem.contains("\xEF\xBF\xBD")) << "the folder's lone surrogate shown as U+FFFD: " << problem;
    EXPECT_EQ(Domain::sanitizedUtf8(problem), problem) << "valid UTF-8";
    config.save();
    EXPECT_EQ(readWholeFile(configPath), original) << "kept as it is";
}
#endif

// ========== User themes ==========

TEST_F(NonAsciiRoundTripTest, UserThemeWithANonAsciiFileNameIsDiscoveredAndLoaded)
{
    const std::filesystem::path themesDir = dir() / "themes";
    std::filesystem::create_directories(themesDir);
    const std::string stem = std::format("{}{}", CJK_NAME, EMOJI_NAME);
    const std::filesystem::path themePath = themesDir / Core::utf8ToPath(stem + ".toml");
    std::filesystem::copy_file(std::filesystem::path(TASKSMACK_SOURCE_THEMES_DIR) / "arctic-fire.toml", themePath);

    const std::vector<UI::ThemeInfo> themes = UI::ThemeLoader::discoverThemes(themesDir);
    ASSERT_EQ(themes.size(), 1U);
    EXPECT_EQ(themes[0].id, stem); // the id config.toml stores: UTF-8, whatever the code page
    EXPECT_EQ(themes[0].path, themePath);
    EXPECT_TRUE(UI::ThemeLoader::loadTheme(themePath).has_value());
}

TEST_F(NonAsciiRoundTripTest, UnreadableUserThemesWarningNamesANonAsciiDirectoryWithoutThrowing)
{
    // UILayer::onAttach() logs this when is_directory() fails on the user themes folder with anything but
    // not-found. It used path::string(), which throws outside the ANSI code page (CJK under 1252) and took
    // onAttach() down with it (#2531).
    const std::filesystem::path themesDir = dir() / Core::utf8ToPath(std::format("{}{}", CJK_NAME, EMOJI_NAME)) / "themes";
    const std::error_code denied = std::make_error_code(std::errc::permission_denied);
    std::string message;
    ASSERT_NO_THROW(message = UI::ThemeLoader::userThemesSkippedMessage(themesDir, denied));
    EXPECT_TRUE(message.contains(Core::pathToUtf8(themesDir))) << message;
    EXPECT_TRUE(message.contains(denied.message())) << message;
}

#ifdef _WIN32
TEST(NonAsciiPathTest, UnreadableUserThemesWarningSurvivesAnUnpairedSurrogate)
{
    // NTFS allows a lone UTF-16 surrogate in a name; no code page, not even UTF-8, can narrow it (#2531).
    const std::filesystem::path themesDir = std::filesystem::path(std::wstring{L'C', L':', L'\\', static_cast<wchar_t>(0xD800)}) / "themes";
    std::string message;
    ASSERT_NO_THROW(message = UI::ThemeLoader::userThemesSkippedMessage(themesDir, std::make_error_code(std::errc::permission_denied)));
    EXPECT_TRUE(message.contains("\xEF\xBF\xBD")) << "the surrogate should come out as U+FFFD: " << message;
}

// #4315: a user theme whose file name holds a lone surrogate was listed, then opened through its UTF-8 name, which is
// its U+FFFD twin: skipped as "could not be opened", or another theme loaded in its place. It is read by its path.
TEST(NonAsciiPathTest, AUserThemeWithALoneSurrogateInItsNameIsReadByItsPath)
{
    const TestSupport::LoneSurrogateTempDir dir;
    if (!dir.created())
    {
        GTEST_SKIP() << "the filesystem refused a lone surrogate in a folder name";
    }
    std::wstring stem = L"mine";
    stem.push_back(TestSupport::LONE_SURROGATE);
    const std::filesystem::path themePath = dir.path() / (stem + L".toml");
    std::filesystem::copy_file(std::filesystem::path(TASKSMACK_SOURCE_THEMES_DIR) / "arctic-fire.toml", themePath);
    // Its UTF-8 name names a folder and a file that don't exist: the folder's lone surrogate is U+FFFD there too.
    ASSERT_FALSE(std::filesystem::exists(replacementTwin(themePath)));

    const std::vector<UI::ThemeInfo> themes = UI::ThemeLoader::discoverThemes(dir.path());
    ASSERT_EQ(themes.size(), 1U) << "listed, and read";
    EXPECT_EQ(themes[0].path, themePath);
    const std::optional<UI::ThemeInfo> info = UI::ThemeLoader::loadThemeInfo(themePath);
    ASSERT_TRUE(info.has_value());
    EXPECT_EQ(info.value_or(UI::ThemeInfo{}).path, themePath);
    EXPECT_TRUE(UI::ThemeLoader::loadTheme(themePath).has_value()) << "read by its own path, not its U+FFFD twin's";
}
#endif

// ========== Log file ==========

TEST_F(NonAsciiRoundTripTest, LogFileIsCreatedAtTheExactNonAsciiPath)
{
    // As main.cpp opens %TEMP%\tasksmack-debug.log, with a directory spdlog has to create.
    const std::filesystem::path logDir = dir() / Core::utf8ToPath(std::format("logs-{}", allNonAsciiNames()));
    const std::filesystem::path logPath = logDir / "tasksmack-debug.log";
    const std::string message = std::format("hello {}", allNonAsciiNames());
    {
        spdlog::logger logger("NonAsciiLogTest", Core::makeLogFileSink(logPath, true));
        logger.set_pattern("%v");
        logger.info("{}", message);
        logger.flush();
    } // closes the file, so the directory can be removed afterwards

    ASSERT_TRUE(std::filesystem::exists(logPath));
    EXPECT_EQ(entryNames(dir()), std::vector<std::string>{Core::pathToUtf8(logDir.filename())});
    EXPECT_TRUE(readWholeFile(logPath).contains(message));
}

// #4326: a message holding ill-formed UTF-8 (a comm cut mid-character, a Latin-1 path) is written as well-formed
// UTF-8, U+FFFD in place of each ill-formed subpart, so a strict UTF-8 reader can open the log.
TEST_F(NonAsciiRoundTripTest, LogFileIsAlwaysWellFormedUtf8)
{
    const std::filesystem::path logPath = dir() / "tasksmack-debug.log";
    {
        spdlog::logger logger("IllFormedLogTest", Core::makeLogFileSink(logPath, true));
        logger.set_pattern("%v");
        logger.info("pinned {}", std::string_view("datensicherung\xC3"));
        logger.info("open {}", std::string_view("/mnt/old/Caf\xE9/app"));
        logger.info("kept {}", allNonAsciiNames());
        logger.flush();
    }
    const std::string text = readWholeFile(logPath);
    EXPECT_TRUE(Domain::isValidUtf8(text)) << text;
    EXPECT_TRUE(text.contains("pinned datensicherung\xEF\xBF\xBD"));
    EXPECT_TRUE(text.contains("open /mnt/old/Caf\xEF\xBF\xBD/app"));
    EXPECT_TRUE(text.contains(std::format("kept {}", allNonAsciiNames()))) << "well-formed text is written as it is";
}

TEST(LogFileSinkTest, WellFormedMessageCopiesOnlyWhenItMustSanitize)
{
    std::string storage;
    spdlog::details::log_msg const valid("test", spdlog::level::info, "caf\xC3\xA9");
    const spdlog::details::log_msg same = Core::wellFormedMessage(valid, storage);
    EXPECT_EQ(same.payload.data(), valid.payload.data()) << "well-formed text is not copied";
    EXPECT_TRUE(storage.empty());

    spdlog::details::log_msg const cut("test", spdlog::level::info, "caf\xC3");
    const spdlog::details::log_msg clean = Core::wellFormedMessage(cut, storage);
    EXPECT_EQ(std::string_view(clean.payload.data(), clean.payload.size()), "caf\xEF\xBF\xBD");
}

// ========== Startup selection by process name (TASKSMACK_SELECT_NAME) ==========

[[nodiscard]] Domain::ProcessSnapshot snapshotNamed(std::int32_t pid, std::string name)
{
    Domain::ProcessSnapshot snapshot;
    snapshot.pid = pid;
    snapshot.name = std::move(name);
    return snapshot;
}

TEST(NonAsciiSelectTest, SelectsAProcessByItsNonAsciiName)
{
    for (const std::string_view name : NON_ASCII_NAMES)
    {
        const std::string exe = std::format("{}.exe", name);
        const std::string value = std::format("  {}  ", exe);
        const auto parsed = App::SelectOverride::parse(nullptr, value.c_str(), nullptr);
        ASSERT_TRUE(parsed.target.has_value()) << exe;
        const App::SelectOverride::Target target = parsed.target.value_or(App::SelectOverride::Target{});
        EXPECT_EQ(target.name, exe);
        EXPECT_TRUE(App::SelectOverride::matches(target, snapshotNamed(7, exe))) << exe;
        EXPECT_FALSE(App::SelectOverride::matches(target, snapshotNamed(7, "other.exe"))) << exe;
    }
}

TEST(NonAsciiSelectTest, NonAsciiCaseFollowsThePlatform)
{
    const auto parsed = App::SelectOverride::parse(nullptr, "ÜNÏCÖDÉ.EXE", nullptr).target;
    ASSERT_TRUE(parsed.has_value());
    const App::SelectOverride::Target target = parsed.value_or(App::SelectOverride::Target{});
#ifdef _WIN32
    // Windows file names ignore case beyond ASCII too (ordinal, on UTF-16).
    EXPECT_TRUE(App::SelectOverride::matches(target, snapshotNamed(1, "ünïcödé.exe")));
#else
    EXPECT_FALSE(App::SelectOverride::matches(target, snapshotNamed(1, "ünïcödé.exe")));
#endif
    EXPECT_TRUE(App::SelectOverride::matches(target, snapshotNamed(1, "ÜNÏCÖDÉ.EXE")));
}

TEST(NonAsciiSelectTest, InvalidUtf8NamesCompareExactlyWithoutCrashing)
{
    // A Linux process name is bytes and needn't be UTF-8; the comparison must not crash or treat
    // two different invalid names as equal (an empty conversion of each).
    EXPECT_TRUE(App::SelectOverride::processNamesEqual(INVALID_UTF8, INVALID_UTF8));
    EXPECT_FALSE(App::SelectOverride::processNamesEqual(INVALID_UTF8, "bad\xC3(\x80\xFEname"));
    EXPECT_FALSE(App::SelectOverride::processNamesEqual(INVALID_UTF8, ""));
}

// ========== Process names and command lines ==========

[[nodiscard]] std::vector<Platform::ProcessCounters> nonAsciiCounters()
{
    std::vector<Platform::ProcessCounters> counters;
    std::int32_t pid = 100;
    for (const std::string_view name : NON_ASCII_NAMES)
    {
        auto counter = TestMocks::makeProcessCounters(pid, std::format("{}.exe", name));
        counter.command = std::format(R"(C:\{}\{}.exe --title="{} {}")", CJK_NAME, name, RTL_NAME, LATIN_NAME);
        counter.user = std::string(LATIN_NAME);
        counters.push_back(std::move(counter));
        ++pid;
    }
    auto invalid = TestMocks::makeProcessCounters(pid, std::string(INVALID_UTF8));
    invalid.command = std::format("/opt/{}/run", INVALID_UTF8);
    counters.push_back(std::move(invalid));
    return counters;
}

TEST(NonAsciiProcessTest, SnapshotsKeepValidNonAsciiTextAndReplaceIllFormedBytes)
{
    const std::vector<Platform::ProcessCounters> counters = nonAsciiCounters();
    Domain::ProcessModel model(nullptr);
    model.updateFromCounters(counters, 100000);
    model.updateFromCounters(counters, 101000); // the second pass reuses the single-line memo (#1624)

    const std::vector<Domain::ProcessSnapshot> snapshots = model.snapshots();
    ASSERT_EQ(snapshots.size(), counters.size());
    for (const auto& counter : counters)
    {
        const auto found = std::ranges::find_if(snapshots, [&](const auto& snapshot) { return snapshot.pid == counter.pid; });
        ASSERT_NE(found, snapshots.end());
        // Every well-formed multi-byte sequence passes through as it is. An ill-formed one becomes U+FFFD per
        // maximal subpart (#4301, the maintainer's D1), since ImGui would otherwise swallow the bytes after it;
        // the counters keep the raw bytes for actions and lookups.
        EXPECT_EQ(found->name, Domain::sanitizedUtf8(counter.name));
        EXPECT_EQ(found->command, Domain::sanitizedUtf8(counter.command));
        EXPECT_TRUE(Domain::isValidUtf8(found->name)) << found->name;
        EXPECT_TRUE(Domain::isValidUtf8(found->command)) << found->command;
        if (Domain::isValidUtf8(counter.name))
        {
            EXPECT_EQ(found->name, counter.name) << "valid text is kept byte for byte";
        }
        EXPECT_EQ(found->user, counter.user);
    }
    const auto invalid = std::ranges::find_if(snapshots, [](const auto& snapshot) { return snapshot.name.contains("\xEF\xBF\xBD"); });
    EXPECT_NE(invalid, snapshots.end()) << "the ill-formed name shows U+FFFD";
}

class NonAsciiProcessesPanelTest : public ::testing::Test
{
  protected:
    static constexpr float DISPLAY_WIDTH = 1600.0F;
    static constexpr float DISPLAY_HEIGHT = 1200.0F;

    void SetUp() override
    {
        m_ImGui = ImGui::CreateContext();
        m_ImPlot = ImPlot::CreateContext();
        ImGuiIO& io = ImGui::GetIO();
        io.IniFilename = nullptr;
        io.LogFilename = nullptr;
        io.DisplaySize = ImVec2(DISPLAY_WIDTH, DISPLAY_HEIGHT);
        io.DeltaTime = 1.0F / 60.0F;
        io.BackendFlags |= ImGuiBackendFlags_RendererHasTextures;
        io.BackendFlags |= ImGuiBackendFlags_RendererHasVtxOffset;
        io.Fonts->AddFontDefault(); // ASCII only: every other character is drawn as a fallback glyph
    }

    void TearDown() override
    {
        ImPlot::DestroyContext(m_ImPlot);
        ImGui::DestroyContext(m_ImGui);
    }

    /// One frame of @p panel's content, and the text it drew.
    [[nodiscard]] static std::string renderAndCapture(App::ProcessesPanel& panel)
    {
        ImGui::NewFrame();
        ImGui::SetNextWindowPos(ImVec2(0.0F, 0.0F));
        ImGui::SetNextWindowSize(ImVec2(DISPLAY_WIDTH, DISPLAY_HEIGHT));
        ImGui::Begin("Shell", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoSavedSettings);
        ImGui::LogToBuffer();
        panel.renderContent();
        std::string captured = GImGui->LogBuffer.c_str();
        ImGui::LogFinish();
        ImGui::End();
        ImGui::Render();
        return captured;
    }

  private:
    ImGuiContext* m_ImGui = nullptr;
    ImPlotContext* m_ImPlot = nullptr;
};

TEST_F(NonAsciiProcessesPanelTest, TheTableDrawsNonAsciiAndInvalidNamesWithoutCrashing)
{
    const auto panel = std::make_unique<App::ProcessesPanel>(
        []
        {
            auto probe = std::make_unique<TestMocks::MockProcessProbe>();
            for (auto& counter : nonAsciiCounters())
            {
                probe->withProcess(std::move(counter));
            }
            return App::ProcessesPanelPlatform{
                .probe = std::move(probe),
                .actions = std::make_unique<TestMocks::MockProcessActions>(),
                .icons = nullptr,
            };
        },
        // Drops the UDP status it raises as it adopts its platform (#4603): there's no Core::Application here.
        [](Core::Event& /*event*/) {});
    panel->onAttach();
    ASSERT_TRUE(panel->waitForFirstSample()); // the probe is built and the seed taken on the sampler thread (#2731)
    App::ActiveTabChangedEvent shown(App::MainTab::Processes);
    panel->onEvent(shown);

    static_cast<void>(renderAndCapture(*panel));
    const std::string text = renderAndCapture(*panel);
    for (const std::string_view name : NON_ASCII_NAMES)
    {
        EXPECT_TRUE(text.contains(std::format("{}.exe", name))) << name;
    }
    // The tree view lays rows out differently (indents, its own sort); it must cope too.
    panel->toggleTreeView();
    static_cast<void>(renderAndCapture(*panel));
    EXPECT_TRUE(renderAndCapture(*panel).contains(std::format("{}.exe", CJK_NAME)));
    panel->onDetach();
}

// ========== Open in the file manager / browser ==========
// Only the argument conversion: these tests never launch anything.

TEST_F(NonAsciiRoundTripTest, OpenerGetsThePathsOwnNativeForm)
{
    const std::filesystem::path file = dir() / Core::utf8ToPath(std::format("{}.toml", allNonAsciiNames()));
    const App::PlatformOpen::NativeTarget argument = App::PlatformOpen::nativeTargetFromPath(file);
    EXPECT_EQ(argument, file.native());
#ifdef _WIN32
    EXPECT_TRUE(argument.ends_with(L"\\任务管理器🔥Ünïcödéمدير.toml"));
#else
    EXPECT_TRUE(argument.ends_with(std::format("/{}.toml", allNonAsciiNames())));
#endif
}

TEST(NonAsciiOpenTest, OpenerConvertsUtf8TargetsWithoutTheCodePage)
{
    const std::string url = std::format("https://example.com/{}", allNonAsciiNames());
    const App::PlatformOpen::NativeTarget argument = App::PlatformOpen::nativeTargetFromUtf8(url);
#ifdef _WIN32
    EXPECT_EQ(argument, L"https://example.com/任务管理器🔥Ünïcödéمدير");
    // Not UTF-8: refused (empty, so nothing is opened), never guessed at.
    EXPECT_TRUE(App::PlatformOpen::nativeTargetFromUtf8(INVALID_UTF8).empty());
#else
    EXPECT_EQ(argument, url);
    EXPECT_EQ(App::PlatformOpen::nativeTargetFromUtf8(INVALID_UTF8), INVALID_UTF8); // bytes, as xdg-open gets them
#endif
}

#ifdef _WIN32
// #2040: a target with no UTF-16 form fails before ShellExecuteW, so nothing is launched. These are
// the only open() calls a Windows test makes; a real launch would open a browser or
// Explorer (#2039).
TEST(NonAsciiOpenTest, OpenerRefusesATargetThatIsNotUtf8WithoutLaunchingAnything)
{
    // A lone surrogate, as CESU-8 or WTF-8 would write it, is not UTF-8 either. Each target is checked
    // to have no UTF-16 form first, so a conversion that accepted it can't make this test launch it.
    for (const std::string_view target : {INVALID_UTF8, std::string_view{"https://example.com/\xED\xA0\x80"}})
    {
        ASSERT_TRUE(App::PlatformOpen::nativeTargetFromUtf8(target).empty());
        EXPECT_EQ(App::PlatformOpen::open(target), App::PlatformOpen::OpenResult::Failed);
    }
}

TEST(NonAsciiOpenTest, OpenerRefusesAnEmptyTarget)
{
    // Converts to nothing, as a target that isn't UTF-8 does: refused, and nothing is launched.
    ASSERT_TRUE(App::PlatformOpen::nativeTargetFromUtf8(std::string_view{}).empty());
    EXPECT_EQ(App::PlatformOpen::open(std::string_view{}), App::PlatformOpen::OpenResult::Failed);
}
#endif

// ========== Invalid input to every writer (#4330) ==========
//
// Each test feeds a writer the invalid-UTF-8 fixtures of TestSupport (a truncated sequence, an overlong form, 0xFF, a
// cut comm) and reads what was written back as bytes: it must be valid UTF-8, whatever the writer keeps or replaces.

void writeBytes(const std::filesystem::path& path, std::string_view bytes)
{
    std::ofstream file(path, std::ios::binary | std::ios::trunc);
    file.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
}

// config.toml: a setting that isn't UTF-8 is written as valid UTF-8, and reads back as valid UTF-8. #4327 keeps such
// text from reaching the config at all (the dump folder, pins, run-new-task commands and theme ids are checked where
// they're made); set here directly, past those checks, toml++ stores each stray byte as a \u00XX escape, so the file
// stays UTF-8 and the reload is the valid text U+00XX, not the original bytes. The valid text around it survives.
TEST_F(NonAsciiConfigTest, ConfigWrittenFromInvalidUtf8SettingsIsValidUtf8AndReadsBackAsValidUtf8)
{
    const std::filesystem::path configPath = dir() / "invalid-config" / "config.toml";
    for (const std::string_view bad : INVALID_UTF8_NAMES)
    {
        SCOPED_TRACE(std::string(bad));
        const std::string themeId = std::format("{}{}{}", LATIN_NAME, bad, EMOJI_NAME);
        const std::string layout = std::format("{}|{}", bad, RTL_NAME);
        auto& config = App::UserConfig::get();
        config.resetConfigPathForTesting(configPath);
        config.settings().themeId = themeId;
        config.settings().processTableLayout = layout;
        config.save();

        const std::string text = readWholeFile(configPath);
        ASSERT_FALSE(text.empty());
        EXPECT_TRUE(Domain::isValidUtf8(text)) << text;

        config.resetConfigPathForTesting(configPath);
        config.load();
        EXPECT_EQ(config.fileProblem(), "") << "what was written loads without a problem";
        const std::string& reloadedTheme = config.settings().themeId;
        const std::string& reloadedLayout = config.settings().processTableLayout;
        EXPECT_TRUE(Domain::isValidUtf8(reloadedTheme)) << reloadedTheme;
        EXPECT_TRUE(Domain::isValidUtf8(reloadedLayout)) << reloadedLayout;
        EXPECT_TRUE(reloadedTheme.starts_with(LATIN_NAME)) << "the valid text before the stray bytes is kept";
        EXPECT_TRUE(reloadedLayout.ends_with(std::format("|{}", RTL_NAME))) << "and the valid text after them";
    }
}

// System Information's Save report: the .txt and the .json hold valid UTF-8 whatever the rows carry (#4305), and
// the default file name is valid UTF-8 for a computer name that isn't (#4314).
TEST_F(NonAsciiRoundTripTest, SystemInfoReportsReadBackAsValidUtf8)
{
    std::vector<App::SystemInfo::Row> rows;
    for (const std::string_view bad : INVALID_UTF8_NAMES)
    {
        App::SystemInfo::Row available;
        available.label = std::format("label-{}", bad);
        available.value = std::format("{}{}{}", LATIN_NAME, bad, CJK_NAME);
        available.valueTooltip = std::string(bad);
        rows.push_back(std::move(available));
        App::SystemInfo::Row unavailable;
        unavailable.label = std::string(bad);
        unavailable.unavailableReason = std::format("why {}", bad);
        rows.push_back(std::move(unavailable));
    }
    const std::vector<App::SystemInfo::Section> sections{
        {.title = std::format("Title {}", INVALID_UTF8_NAMES.back()), .icon = "", .rows = rows},
    };

    const std::filesystem::path txt = dir() / Core::utf8ToPath(std::format("report-{}.txt", CJK_NAME));
    const std::filesystem::path json = dir() / Core::utf8ToPath(std::format("report-{}.json", CJK_NAME));
    writeBytes(txt, App::SystemInfo::allSectionsText(sections, true));
    writeBytes(json, App::SystemInfo::allSectionsJson(sections, true, std::format("Read at {}", INVALID_UTF8_NAMES.front())));
    for (const std::filesystem::path& file : {txt, json})
    {
        const std::string bytes = readWholeFile(file);
        ASSERT_FALSE(bytes.empty());
        EXPECT_TRUE(Domain::isValidUtf8(bytes)) << Core::pathToUtf8(file.filename()) << ": " << bytes;
        EXPECT_TRUE(bytes.contains(LATIN_NAME)) << "valid non-ASCII text stays UTF-8: " << bytes;
        EXPECT_TRUE(bytes.contains(CJK_NAME)) << bytes;
        EXPECT_TRUE(bytes.contains("datensicherung\xEF\xBF\xBD")) << "the cut comm's lead byte is U+FFFD: " << bytes;
    }

    for (const std::string_view bad : INVALID_UTF8_NAMES)
    {
        for (const auto format : {App::SystemInfo::ReportFormat::Text, App::SystemInfo::ReportFormat::Json})
        {
            const std::string name = App::SystemInfo::reportFileName(std::format("{}{}", bad, LATIN_NAME), true, "2026-11-20", format);
            EXPECT_TRUE(Domain::isValidUtf8(name)) << name;
            EXPECT_TRUE(name.contains(LATIN_NAME)) << name;
        }
    }
}

// The Run value (Windows) and the Exec (Linux) are made from Domain::StartAtLogin::runCommand(), which only joins: its
// text from a UTF-8 path is UTF-8, and a path that isn't is the writer's to refuse (WindowsStartAtLogin::write and
// StartAtLoginEntry::execValue do; the Linux side is tested in tests/Platform/test_LinuxStartAtLogin.cpp).
TEST(NonAsciiStartAtLoginTest, RunCommandOfAUtf8PathIsUtf8AndOfAnInvalidOneIsLeftToTheWriterToRefuse)
{
    for (const std::string_view name : NON_ASCII_NAMES)
    {
        const std::string path = std::format(R"(C:\Users\{}\TaskSmack.exe)", name);
        const std::string command = Domain::StartAtLogin::runCommand(path);
        EXPECT_TRUE(Domain::isValidUtf8(command)) << command;
        EXPECT_EQ(Domain::StartAtLogin::commandProgram(command), std::optional<std::string>(path));
    }
    for (const std::string_view bad : INVALID_UTF8_NAMES)
    {
        EXPECT_FALSE(Domain::isValidUtf8(Domain::StartAtLogin::runCommand(std::format("C:\\{}\\TaskSmack.exe", bad))))
            << "runCommand() doesn't repair text; the writer checks it";
    }
}

#ifdef _WIN32
// A path read from a wide source (the Run value, the image path) with a lone surrogate reaches runCommand() as U+FFFD:
// valid UTF-8 that names another program (#4310), so the writer refuses it through hasLoneSurrogate().
TEST(NonAsciiStartAtLoginTest, ALoneSurrogateImagePathBecomesValidUtf8AndIsFlagged)
{
    const std::wstring wide = L"C:\\" + TestSupport::loneSurrogateWideName() + L"\\TaskSmack.exe";
    ASSERT_TRUE(Platform::WinString::hasLoneSurrogate(wide));
    const std::string command = Domain::StartAtLogin::runCommand(Platform::WinString::wideToUtf8(wide));
    EXPECT_TRUE(Domain::isValidUtf8(command)) << command;
    EXPECT_TRUE(command.contains("\xEF\xBF\xBD"));
}
#endif

#ifndef _WIN32
// ========== Linux: a file name that isn't UTF-8 ==========

TEST_F(NonAsciiRoundTripTest, InvalidUtf8FileNameRoundTripsAsBytes)
{
    // A Linux file name is bytes. One that isn't UTF-8 keeps its exact bytes through the helpers, so
    // the file can still be opened by the path rebuilt from its text.
    const std::filesystem::path file = dir() / Core::utf8ToPath(INVALID_UTF8);
    {
        std::ofstream out(file);
        if (!out)
        {
            GTEST_SKIP() << "The filesystem refused a file name that isn't UTF-8";
        }
        out << "x";
    }
    EXPECT_EQ(Core::pathToUtf8(file.filename()), INVALID_UTF8);
    EXPECT_TRUE(std::filesystem::exists(Core::utf8ToPath(Core::pathToUtf8(file))));
    EXPECT_EQ(entryNames(dir()), std::vector<std::string>{std::string(INVALID_UTF8)});
}
#endif

} // namespace
