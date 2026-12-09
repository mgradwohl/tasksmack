// Tests for ElevatedRestart (#2728): how a Standard TaskSmack asks ShellExecuteExW("runas") to start itself
// elevated, what it makes of the answers, and how the elevated copy waits for it. ShellExecuteExW, OpenProcess
// and WaitForSingleObject are fakes here, so no UAC prompt is ever raised, and nothing runs elevated. The folder
// check runs on a fake disk, and its real disk calls on folders of this machine's that nothing changes (#3676).

#include "Mocks/WindowsFakeShellExecute.h"
#include "Platform/IElevatedRestart.h"
#include "Platform/Windows/BrokerHelper.h"
#include "Platform/Windows/ElevatedRestart.h"
#include "Platform/Windows/PinnedFolder.h"
#include "Platform/Windows/WinString.h"
#include "Platform/Windows/WindowsHandles.h"
#include "Support/CiRealSystem.h"
#include "Support/Junction.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <format>
#include <fstream>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

// clang-format off
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shellapi.h>
#include <shlobj.h>
// clang-format on

namespace Platform::Windows::ElevatedRestart
{
namespace
{

/// What the fake ShellExecuteExW was asked, and how it answers: the shared fake (#3849).
using FakeShell = TestMocks::FakeShellExecute;

constexpr std::wstring_view IMAGE = LR"(C:\Program Files\TaskSmack\TaskSmack.exe)";

DWORD WINAPI fakeModuleFileName(HMODULE /*module*/, LPWSTR buffer, DWORD size)
{
    const std::span<wchar_t> out(buffer, size);
    std::ranges::copy(IMAGE, out.begin());
    out[IMAGE.size()] = L'\0';
    return static_cast<DWORD>(IMAGE.size());
}

DWORD WINAPI failingModuleFileName(HMODULE /*module*/, LPWSTR /*buffer*/, DWORD /*size*/)
{
    SetLastError(ERROR_ACCESS_DENIED);
    return 0;
}

const Functions FAKES{.shellExecuteEx = &FakeShell::shellExecuteEx, .getModuleFileName = &fakeModuleFileName};
constexpr std::wstring_view CONFIG_DIR = LR"(C:\Users\Pat Smith\AppData\Roaming\TaskSmack)";
const auto OWNER = reinterpret_cast<HWND>(0x1234); // NOLINT(performance-no-int-to-ptr) - a stand-in handle, never used

constexpr std::uint64_t TICKS = 133'000'000'000'000'000ULL;

TEST(ElevatedRestartTest, ParametersNameThisProcessItsStartAndTheLaunchingUsersConfigDirectory)
{
    const auto line = parameters(4242, TICKS, CONFIG_DIR);
    ASSERT_TRUE(line.has_value()) << line.error();
    EXPECT_EQ(*line, LR"(--handoff 4242 133000000000000000 --config-dir "C:\Users\Pat Smith\AppData\Roaming\TaskSmack")");
}

TEST(ElevatedRestartTest, ADirectoryEndingInABackslashStillReadsBackExactly)
{
    // "C:\" in quotes would be an escaped quote to CommandLineToArgvW: the backslash is doubled.
    const auto line = parameters(7, 9, std::filesystem::path(LR"(D:\)"));
    ASSERT_TRUE(line.has_value()) << line.error();
    EXPECT_EQ(*line, LR"(--handoff 7 9 --config-dir "D:\\")");
}

TEST(ElevatedRestartTest, NoConfigDirectoryIsRefused)
{
    EXPECT_FALSE(parameters(7, 9, {}).has_value());
}

// #3676: a quote in the folder ends its quoted argument early, so the new copy would read another folder, or more
// arguments, than the one meant. Nothing is started with a command line that doesn't read back as written.
TEST(ElevatedRestartTest, AConfigDirectoryTheNewCopyWouldReadDifferentlyStartsNothing)
{
    const std::filesystem::path quoted(LR"(C:\Users\pat\a" --config-dir "C:\Windows)");
    const auto line = parameters(7, 9, quoted);
    ASSERT_FALSE(line.has_value());
    EXPECT_TRUE(line.error().contains("wouldn't read its own command line")) << line.error();

    const FakeShell& shell = FakeShell::reset();
    for (const std::filesystem::path& dir : {quoted, std::filesystem::path()})
    {
        const ElevatedRestartResult result = restart(dir, nullptr, FAKES, 1, TICKS);
        EXPECT_EQ(result.outcome, ElevatedRestartResult::Outcome::Failed) << dir.string();
        EXPECT_FALSE(result.detail.empty()) << dir.string();
    }
    EXPECT_EQ(shell.calls, 0) << "no prompt for a hand-off that couldn't work";
}

TEST(ElevatedRestartTest, RestartAsksRunasForThisExecutableWithTheHandOff)
{
    const FakeShell& shell = FakeShell::reset();
    const ElevatedRestartResult result = restart(CONFIG_DIR, OWNER, FAKES, 4242, TICKS);
    EXPECT_EQ(result.outcome, ElevatedRestartResult::Outcome::Started) << result.detail;
    EXPECT_EQ(shell.calls, 1);
    EXPECT_EQ(shell.verb, L"runas");
    EXPECT_EQ(shell.file, IMAGE) << "its own full path, never a search";
    EXPECT_EQ(shell.parameters, *parameters(4242, TICKS, CONFIG_DIR));
    EXPECT_EQ(shell.window, OWNER) << "the prompt in front of TaskSmack";
    EXPECT_NE(shell.mask & SEE_MASK_NOCLOSEPROCESS, 0U) << "Started only with the process back";
    EXPECT_NE(shell.mask & SEE_MASK_FLAG_NO_UI, 0U);
}

TEST(ElevatedRestartTest, ADeclinedPromptIsDeclinedNotAFailure)
{
    FakeShell::reset(ERROR_CANCELLED);
    const ElevatedRestartResult result = restart(CONFIG_DIR, nullptr, FAKES, 1, TICKS);
    EXPECT_EQ(result.outcome, ElevatedRestartResult::Outcome::Declined);
    EXPECT_TRUE(result.detail.empty());
}

TEST(ElevatedRestartTest, AnotherErrorIsAFailureThatSaysWhy)
{
    // Whatever else stops ShellExecuteExW is a failure in Windows' own words: the notice shows them.
    for (const DWORD error : {DWORD{ERROR_ACCESS_DENIED}, DWORD{ERROR_FILE_NOT_FOUND}, DWORD{ERROR_NO_ASSOCIATION}})
    {
        FakeShell::reset(error);
        const ElevatedRestartResult result = restart(CONFIG_DIR, nullptr, FAKES, 1, TICKS);
        EXPECT_EQ(result.outcome, ElevatedRestartResult::Outcome::Failed) << error;
        EXPECT_EQ(result.detail, Platform::WinString::win32ErrorText(error)) << error;
    }
}

TEST(ElevatedRestartTest, NoProcessBackIsAFailureSoThisCopyDoesNotClose)
{
    FakeShell::reset().noProcess = true;
    const ElevatedRestartResult result = restart(CONFIG_DIR, nullptr, FAKES, 1, TICKS);
    EXPECT_EQ(result.outcome, ElevatedRestartResult::Outcome::Failed);
}

TEST(ElevatedRestartTest, AnUnknownOwnPathStartsNothing)
{
    const FakeShell& shell = FakeShell::reset();
    const ElevatedRestartResult result =
        restart(CONFIG_DIR, nullptr, {.shellExecuteEx = &FakeShell::shellExecuteEx, .getModuleFileName = &failingModuleFileName}, 1, TICKS);
    EXPECT_EQ(result.outcome, ElevatedRestartResult::Outcome::Failed);
    EXPECT_EQ(shell.calls, 0);
}

TEST(ElevatedRestartTest, TheRestartObjectHandsOverThisProcessAndItsOwnStart)
{
    const FakeShell& shell = FakeShell::reset(ERROR_CANCELLED);
    WindowsElevatedRestart restarter(OWNER, AdministratorPrompt::Credentials, FAKES);
    EXPECT_EQ(restarter.prompt(), AdministratorPrompt::Credentials);
    EXPECT_EQ(restarter.restart(CONFIG_DIR).outcome, ElevatedRestartResult::Outcome::Declined);
    EXPECT_EQ(shell.window, OWNER);
    const std::expected<std::uint64_t, DWORD> ownTicks = BrokerHelper::startTicksOf(GetCurrentProcess());
    ASSERT_TRUE(ownTicks.has_value());
    EXPECT_EQ(shell.parameters, parameters(GetCurrentProcessId(), ownTicks.value_or(0), CONFIG_DIR).value_or(L""))
        << "on behalf of this process";
}

TEST(ElevatedRestartTest, OnlyASplitTokenAdministratorIsAskedForConsentAlone)
{
    EXPECT_EQ(promptFor(TokenElevationTypeLimited), AdministratorPrompt::Consent);
    EXPECT_EQ(promptFor(TokenElevationTypeDefault), AdministratorPrompt::Credentials) << "a standard user";
    EXPECT_EQ(promptFor(TokenElevationTypeFull), AdministratorPrompt::Credentials);
}

/// The fake wait's answers.
struct FakeWait
{
    DWORD openedPid = 0;
    DWORD access = 0;
    DWORD timeout = 0;
    DWORD openError = ERROR_SUCCESS; ///< ERROR_SUCCESS: open this test's own process
    DWORD answer = WAIT_OBJECT_0;
    bool synchronizeOnly = false;  ///< Open it without the right to read its start time
    std::size_t timeoutsFirst = 0; ///< WAIT_TIMEOUT for this many waits, then answer
};

[[nodiscard]] FakeWait& fakeWait()
{
    static FakeWait fake;
    return fake;
}

/// Every fake wait's timeout, in order, since a test last cleared it.
[[nodiscard]] std::vector<DWORD>& fakeTimeouts()
{
    static std::vector<DWORD> timeouts;
    return timeouts;
}

HANDLE WINAPI fakeOpenProcess(DWORD access, BOOL /*inherit*/, DWORD pid)
{
    fakeWait().openedPid = pid;
    fakeWait().access = access;
    if (fakeWait().openError != ERROR_SUCCESS)
    {
        SetLastError(fakeWait().openError);
        return nullptr;
    }
    return OpenProcess(fakeWait().synchronizeOnly ? DWORD{SYNCHRONIZE} : access, FALSE, GetCurrentProcessId());
}

DWORD WINAPI fakeWaitForSingleObject(HANDLE /*handle*/, DWORD timeout)
{
    fakeWait().timeout = timeout;
    fakeTimeouts().push_back(timeout);
    return fakeTimeouts().size() <= fakeWait().timeoutsFirst ? DWORD{WAIT_TIMEOUT} : fakeWait().answer;
}

const WaitFunctions WAIT_FAKES{.openProcess = &fakeOpenProcess, .waitForSingleObject = &fakeWaitForSingleObject};

/// This test process's creation time, which the fake open hands back the process of.
[[nodiscard]] std::uint64_t ownTicks()
{
    return BrokerHelper::startTicksOf(GetCurrentProcess()).value_or(0);
}

TEST(ElevatedRestartTest, TheElevatedCopyWaitsForTheStandardOneBounded)
{
    fakeWait() = FakeWait{};
    EXPECT_EQ(waitForHandoff(4242, ownTicks(), HANDOFF_WAIT_MS, WAIT_FAKES), HandoffWait::Exited);
    EXPECT_EQ(fakeWait().openedPid, 4242U);
    EXPECT_EQ(fakeWait().access, static_cast<DWORD>(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION)) << "only to check and wait on it";
    EXPECT_EQ(fakeWait().timeout, HANDOFF_PROGRESS_EVERY_MS) << "never INFINITE: a slice, so it can say it still waits";

    fakeWait() = FakeWait{.answer = WAIT_TIMEOUT};
    EXPECT_EQ(waitForHandoff(4242, ownTicks(), 5, WAIT_FAKES), HandoffWait::TimedOut);

    fakeWait() = FakeWait{.answer = WAIT_FAILED};
    EXPECT_EQ(waitForHandoff(4242, ownTicks(), 5, WAIT_FAKES), HandoffWait::Unopenable) << "the lock decides";

    fakeWait() = FakeWait{.answer = WAIT_ABANDONED};
    EXPECT_EQ(waitForHandoff(4242, ownTicks(), 5, WAIT_FAKES), HandoffWait::Unopenable) << "any other answer: the lock decides";
}

// #3781: the whole hand-off shares HANDOFF_PATIENCE, the process wait and the lock's tries, so the user isn't left with no
// window for the 45 s the two used to add up to.
TEST(ElevatedRestartTest, TheWaitAndTheLockShareOnePatience)
{
    EXPECT_EQ(HANDOFF_PATIENCE, std::chrono::seconds{20});
    EXPECT_EQ(HANDOFF_WAIT_MS, 20'000U) << "the process wait may take it all";
    EXPECT_EQ(handoffLockPatience(std::chrono::milliseconds{0}), HANDOFF_PATIENCE) << "an Unopenable process: the lock gets it all";
    EXPECT_EQ(handoffLockPatience(std::chrono::milliseconds{1'500}), std::chrono::milliseconds{18'500});
    EXPECT_EQ(handoffLockPatience(HANDOFF_PATIENCE), std::chrono::milliseconds{0}) << "timed out: one try of the lock";
    EXPECT_EQ(handoffLockPatience(HANDOFF_PATIENCE + std::chrono::milliseconds{250}), std::chrono::milliseconds{0}) << "never negative";
}

// #3781: the wait goes in slices and says after each one how long it has waited, then ends at its timeout exactly.
TEST(ElevatedRestartTest, TheWaitSaysHowLongItHasWaited)
{
    std::vector<std::chrono::milliseconds> said;
    const HandoffProgress record = [&said](std::chrono::milliseconds waited)
    {
        said.push_back(waited);
    };

    fakeWait() = FakeWait{.timeoutsFirst = 100};
    fakeTimeouts().clear();
    EXPECT_EQ(waitForHandoff(4242, ownTicks(), 10'000, WAIT_FAKES, record, 3'000), HandoffWait::TimedOut);
    EXPECT_EQ(fakeTimeouts(), (std::vector<DWORD>{3'000, 3'000, 3'000, 1'000})) << "no longer than the timeout in all";
    EXPECT_EQ(said,
              (std::vector<std::chrono::milliseconds>{
                  std::chrono::milliseconds{3'000}, std::chrono::milliseconds{6'000}, std::chrono::milliseconds{9'000}}))
        << "said while still waiting, not at the end";

    said.clear();
    fakeWait() = FakeWait{.timeoutsFirst = 2};
    fakeTimeouts().clear();
    EXPECT_EQ(waitForHandoff(4242, ownTicks(), 10'000, WAIT_FAKES, record, 3'000), HandoffWait::Exited);
    EXPECT_EQ(fakeTimeouts().size(), 3U) << "it closed during the third slice";
    EXPECT_EQ(said.size(), 2U);

    said.clear();
    fakeWait() = FakeWait{};
    EXPECT_EQ(waitForHandoff(4242, ownTicks(), 10'000, WAIT_FAKES, record, 3'000), HandoffWait::Exited);
    EXPECT_TRUE(said.empty()) << "nothing to say when it closed at once";

    fakeWait() = FakeWait{.timeoutsFirst = 100};
    fakeTimeouts().clear();
    EXPECT_EQ(waitForHandoff(4242, ownTicks(), 10'000, WAIT_FAKES, {}, 0), HandoffWait::TimedOut);
    EXPECT_EQ(fakeTimeouts(), (std::vector<DWORD>{10'000})) << "no slices: one wait for the timeout";

    fakeWait() = FakeWait{.timeoutsFirst = 100};
    fakeTimeouts().clear();
    EXPECT_EQ(waitForHandoff(4242, ownTicks(), 0, WAIT_FAKES, record, 3'000), HandoffWait::TimedOut);
    EXPECT_EQ(fakeTimeouts(), (std::vector<DWORD>{0})) << "no time: one look";
}

// #3676: a process whose start time can't be read can't be told from one that took the PID, so it isn't waited for.
TEST(ElevatedRestartTest, AProcessWhoseStartCantBeReadIsNotWaitedFor)
{
    fakeWait() = FakeWait{.synchronizeOnly = true};
    EXPECT_EQ(waitForHandoff(4242, ownTicks(), 5, WAIT_FAKES), HandoffWait::NotThatProcess);
    EXPECT_EQ(fakeWait().timeout, 0U) << "nothing waited on";
}

TEST(ElevatedRestartTest, OnlyANonexistentPidHasGone)
{
    fakeWait() = FakeWait{.openError = ERROR_INVALID_PARAMETER};
    EXPECT_EQ(waitForHandoff(4242, ownTicks(), 5, WAIT_FAKES), HandoffWait::NotRunning) << "it had already closed";
}

// The review's case (#3657): another account approved the prompt, and its process may not open the user's.
TEST(ElevatedRestartTest, AProcessThisAccountMayNotOpenIsUnopenableNotGone)
{
    fakeWait() = FakeWait{.openError = ERROR_ACCESS_DENIED};
    EXPECT_EQ(waitForHandoff(4242, ownTicks(), 5, WAIT_FAKES), HandoffWait::Unopenable);
    EXPECT_EQ(fakeWait().timeout, 0U) << "nothing waited on";
}

TEST(ElevatedRestartTest, AReusedPidIsNotWaitedFor)
{
    fakeWait() = FakeWait{};
    EXPECT_EQ(waitForHandoff(4242, ownTicks() + 1, 5, WAIT_FAKES), HandoffWait::NotThatProcess);
    EXPECT_EQ(fakeWait().timeout, 0U) << "nothing waited on";
}

TEST(ElevatedRestartTest, TheHandOffArgumentsAreTheOnesLaunchOptionsReads)
{
    EXPECT_EQ(HANDOFF_ARGUMENT, "--handoff");
    EXPECT_EQ(CONFIG_DIR_ARGUMENT, "--config-dir");
}

// checkConfigDir() through fakes: the folders below are never touched.

constexpr std::wstring_view PROFILES = LR"(C:\Users)";
constexpr std::wstring_view GOOD_DIR = LR"(C:\Users\pat\AppData\Roaming\TaskSmack)";

/// What the fake disk answers.
struct FakeDisk
{
    std::wstring reparseAt{}; // NOLINT(readability-redundant-member-init) - designated initializers need every member initialised
    std::wstring missing{};   // NOLINT(readability-redundant-member-init) - designated initializers need every member initialised
    bool configExists = true; ///< config.toml is there
    DWORD configLinks = 1;    ///< Its hard-link count
    std::optional<bool> privilegedOwner = false;
    bool pinned = true; ///< pin() succeeds
    int pins = 0;
    std::wstring fileAt{};       // NOLINT(readability-redundant-member-init) - a plain file where a folder should be
    bool lockExists = false;     ///< tasksmack.lock is there
    bool configIsFolder = false; ///< config.toml is a folder
    bool linksKnown = true;      ///< The hard-link count can be read
    // Through the held handle (#3775):
    DWORD heldAttributes = FILE_ATTRIBUTE_DIRECTORY; ///< What the held folder's handle reports
    std::wstring finalPath{};                        // NOLINT(readability-redundant-member-init) - empty: the path that was opened
    bool finalPathKnown = true;
    HANDLE held = nullptr;         ///< The handle openToPin() gave out
    HANDLE ownerAskedOf = nullptr; ///< The handle the owner was read through
    int pinsAtFileCheck = -1;      ///< How many holds there were when config.toml or the lock was first checked
};

[[nodiscard]] FakeDisk& fakeDisk()
{
    static FakeDisk fake;
    return fake;
}

/// The path the fake openToPin() was last given.
[[nodiscard]] std::wstring& openedPath()
{
    static std::wstring path;
    return path;
}

DWORD WINAPI fakeAttributes(LPCWSTR path)
{
    const std::wstring_view text(path);
    if (text == fakeDisk().missing)
    {
        return INVALID_FILE_ATTRIBUTES;
    }
    const bool config = text.ends_with(L".toml");
    const bool lock = text.ends_with(L".lock");
    if ((config || lock) && fakeDisk().pinsAtFileCheck < 0)
    {
        fakeDisk().pinsAtFileCheck = fakeDisk().pins;
    }
    if ((config && !fakeDisk().configExists) || (lock && !fakeDisk().lockExists))
    {
        return INVALID_FILE_ATTRIBUTES;
    }
    DWORD attributes =
        (config && !fakeDisk().configIsFolder) || lock || text == fakeDisk().fileAt ? FILE_ATTRIBUTE_NORMAL : FILE_ATTRIBUTE_DIRECTORY;
    if (text == fakeDisk().reparseAt)
    {
        attributes |= FILE_ATTRIBUTE_REPARSE_POINT;
    }
    return attributes;
}

std::optional<DWORD> fakeLinkCount(const std::wstring& /*path*/)
{
    if (!fakeDisk().linksKnown)
    {
        return std::nullopt;
    }
    return fakeDisk().configLinks;
}

std::optional<bool> fakeOwnerIsPrivileged(HANDLE handle)
{
    fakeDisk().ownerAskedOf = handle;
    return fakeDisk().privilegedOwner;
}

/// Holds an unnamed event of this process's own in place of the folder, so the handle checkConfigDir() hands back
/// is a real one it can close.
HANDLE fakeOpenToPin(const std::wstring& path)
{
    ++fakeDisk().pins;
    openedPath() = path;
    if (!fakeDisk().pinned)
    {
        return INVALID_HANDLE_VALUE;
    }
    fakeDisk().held = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    return fakeDisk().held;
}

BOOL WINAPI fakeFileInformation(HANDLE handle, LPBY_HANDLE_FILE_INFORMATION info)
{
    if (handle != fakeDisk().held)
    {
        return FALSE; // asked of some other handle than the one held
    }
    *info = BY_HANDLE_FILE_INFORMATION{};
    info->dwFileAttributes = fakeDisk().heldAttributes;
    return TRUE;
}

DWORD WINAPI fakeFinalPath(HANDLE handle, LPWSTR buffer, DWORD size, DWORD /*flags*/)
{
    if (handle != fakeDisk().held || !fakeDisk().finalPathKnown)
    {
        return 0;
    }
    const std::wstring path = LR"(\\?\)" + (fakeDisk().finalPath.empty() ? openedPath() : fakeDisk().finalPath);
    if (size <= path.size())
    {
        return static_cast<DWORD>(path.size() + 1);
    }
    std::ranges::copy(path, buffer);
    std::span(buffer, size)[path.size()] = L'\0';
    return static_cast<DWORD>(path.size());
}

const ConfigDirFunctions DISK_FAKES{
    .getFileAttributes = &fakeAttributes,
    .linkCount = &fakeLinkCount,
    .openToPin = &fakeOpenToPin,
    .getFileInformation = &fakeFileInformation,
    .getFinalPath = &fakeFinalPath,
    .ownerIsPrivileged = &fakeOwnerIsPrivileged,
};

[[nodiscard]] std::expected<UniqueHandle, std::string> check(std::wstring_view dir)
{
    return checkConfigDir(std::filesystem::path(dir), std::filesystem::path(PROFILES), DISK_FAKES);
}

TEST(ElevatedRestartConfigDirTest, AUsersOwnPlainFolderIsTakenAndHeldOpen)
{
    fakeDisk() = FakeDisk{};
    const auto checked = check(GOOD_DIR);
    EXPECT_TRUE(checked.has_value()) << checked.error();
    EXPECT_EQ(fakeDisk().pins, 1);
    EXPECT_TRUE(check(LR"(c:\users\PAT\AppData\Roaming\TaskSmack)").has_value()) << "case doesn't matter, as on NTFS";
}

TEST(ElevatedRestartConfigDirTest, AJunctionAnywhereOnThePathIsRefused)
{
    for (const std::wstring_view at : {GOOD_DIR, std::wstring_view(LR"(C:\Users\pat\AppData)"), std::wstring_view(LR"(C:\Users\pat)")})
    {
        fakeDisk() = FakeDisk{.reparseAt = std::wstring(at)};
        const auto checked = check(GOOD_DIR);
        ASSERT_FALSE(checked.has_value()) << "a reparse point at " << std::filesystem::path(at).string();
        EXPECT_TRUE(checked.error().contains("junction or link")) << checked.error();
        EXPECT_EQ(fakeDisk().pins, 0) << "nothing held";
    }
}

TEST(ElevatedRestartConfigDirTest, ALinkedOrHardLinkedConfigIsRefused)
{
    fakeDisk() = FakeDisk{.reparseAt = std::wstring(GOOD_DIR) + L"\\config.toml"};
    ASSERT_FALSE(check(GOOD_DIR).has_value());
    EXPECT_TRUE(check(GOOD_DIR).error().contains("config.toml")) << check(GOOD_DIR).error();

    fakeDisk() = FakeDisk{.configLinks = 2};
    ASSERT_FALSE(check(GOOD_DIR).has_value());
    EXPECT_TRUE(check(GOOD_DIR).error().contains("hard-linked")) << check(GOOD_DIR).error();

    fakeDisk() = FakeDisk{.configExists = false};
    EXPECT_TRUE(check(GOOD_DIR).has_value()) << "a config not saved yet is created as a plain file";
}

TEST(ElevatedRestartConfigDirTest, AFolderOutsideAUsersProfileIsRefused)
{
    fakeDisk() = FakeDisk{};
    for (const std::wstring_view dir : {
             std::wstring_view(LR"(C:\Windows\System32)"),
             std::wstring_view(LR"(C:\Users)"),
             std::wstring_view(LR"(C:\Users\pat)"),
             std::wstring_view(LR"(D:\Users\pat\AppData\Roaming\TaskSmack)"),
             std::wstring_view(LR"(C:\Users\pat\..\..\Windows\Temp\x)"),
             std::wstring_view(LR"(\\server\share\Users\pat\TaskSmack)"),
             std::wstring_view(LR"(\\?\C:\Users\pat\AppData\Roaming\TaskSmack)"),
             std::wstring_view(LR"(Users\pat\AppData\Roaming\TaskSmack)"),
         })
    {
        EXPECT_FALSE(check(dir).has_value()) << std::filesystem::path(dir).string();
    }
    EXPECT_EQ(fakeDisk().pins, 0);
}

TEST(ElevatedRestartConfigDirTest, AFolderAnAdministratorOrSystemOwnsIsRefused)
{
    fakeDisk() = FakeDisk{.privilegedOwner = true}; // C:\Users\Default, say
    ASSERT_FALSE(check(GOOD_DIR).has_value());
    EXPECT_TRUE(check(GOOD_DIR).error().contains("owned by")) << check(GOOD_DIR).error();

    fakeDisk() = FakeDisk{.privilegedOwner = std::nullopt};
    EXPECT_FALSE(check(GOOD_DIR).has_value()) << "an owner that can't be read";
}

TEST(ElevatedRestartConfigDirTest, AMissingFolderOrOneSwappedBeforeItIsHeldIsRefused)
{
    fakeDisk() = FakeDisk{.missing = std::wstring(GOOD_DIR)};
    EXPECT_FALSE(check(GOOD_DIR).has_value());

    fakeDisk() = FakeDisk{.pinned = false};
    EXPECT_FALSE(check(GOOD_DIR).has_value());
}

/// Why checkConfigDir() refused @p dir under @p profiles with the fake disk, or "(taken)".
[[nodiscard]] std::string refusal(std::wstring_view dir, std::wstring_view profiles = PROFILES)
{
    const auto checked = checkConfigDir(std::filesystem::path(dir), std::filesystem::path(profiles), DISK_FAKES);
    return checked.has_value() ? std::string("(taken)") : checked.error();
}

// #3787: the folder held is the caller's, by the very handle every later check was made through.
TEST(ElevatedRestartConfigDirTest, TheHeldFolderIsHandedBackToTheCaller)
{
    fakeDisk() = FakeDisk{};
    const auto checked = check(GOOD_DIR);
    ASSERT_TRUE(checked.has_value()) << checked.error();
    EXPECT_EQ(checked->get(), fakeDisk().held);

    auto second = check(GOOD_DIR);
    ASSERT_TRUE(second.has_value()) << second.error();
    const PinnedFolder folder(std::filesystem::path(GOOD_DIR), std::move(*second));
    EXPECT_EQ(folder.path(), std::filesystem::path(GOOD_DIR));
    EXPECT_EQ(folder.handle(), fakeDisk().held) << "a second check holds a folder of its own, not replacing the first";
    EXPECT_NE(checked->get(), folder.handle());
    DWORD flags = 0;
    EXPECT_NE(GetHandleInformation(checked->get(), &flags), FALSE) << "the first is still open";
}

// The config.toml and lock checks come only once the folder is held: it can't be renamed away by then, so their
// paths name files in the folder held, not in one that took its place.
TEST(ElevatedRestartConfigDirTest, TheFilesAreCheckedOnlyOnceTheFolderIsHeld)
{
    fakeDisk() = FakeDisk{.lockExists = true};
    ASSERT_TRUE(check(GOOD_DIR).has_value());
    EXPECT_EQ(fakeDisk().pinsAtFileCheck, 1) << "held before config.toml or the lock is looked at";

    fakeDisk() = FakeDisk{.privilegedOwner = true};
    ASSERT_FALSE(check(GOOD_DIR).has_value());
    EXPECT_EQ(fakeDisk().pinsAtFileCheck, -1) << "a folder refused through its handle has no files checked";
}

// #3775: the owner is read through the held handle, so it is the owner of the folder held, not of whatever the path
// named when it was checked.
TEST(ElevatedRestartConfigDirTest, TheOwnerIsReadThroughTheHeldHandle)
{
    fakeDisk() = FakeDisk{};
    ASSERT_TRUE(check(GOOD_DIR).has_value());
    EXPECT_NE(fakeDisk().ownerAskedOf, nullptr);
    EXPECT_EQ(fakeDisk().ownerAskedOf, fakeDisk().held);

    fakeDisk() = FakeDisk{.privilegedOwner = true};
    EXPECT_TRUE(refusal(GOOD_DIR).contains("owned by an administrator or system account")) << refusal(GOOD_DIR);
    EXPECT_EQ(fakeDisk().ownerAskedOf, fakeDisk().held);
}

// #3775: a folder that is a reparse point, or no folder, by the time it is held is refused by what its handle says.
TEST(ElevatedRestartConfigDirTest, AFolderThatIsAReparsePointOnceHeldIsRefused)
{
    for (const DWORD attributes :
         {static_cast<DWORD>(FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT), static_cast<DWORD>(FILE_ATTRIBUTE_NORMAL)})
    {
        fakeDisk() = FakeDisk{.heldAttributes = attributes};
        EXPECT_TRUE(refusal(GOOD_DIR).contains("can't be held open, or changed while it was checked")) << refusal(GOOD_DIR);
        EXPECT_EQ(fakeDisk().ownerAskedOf, nullptr) << "refused before anything else is read through it";
    }
}

// #3775: the folder held must be the folder checked: its final path is the checked path itself.
TEST(ElevatedRestartConfigDirTest, AHeldFolderWhoseFinalPathDiffersIsRefused)
{
    fakeDisk() = FakeDisk{.finalPath = LR"(C:\ProgramData\Elsewhere)"};
    const std::string why = refusal(GOOD_DIR);
    EXPECT_TRUE(why.contains("the folder it holds is C:\\ProgramData\\Elsewhere, not the folder checked")) << why;
    EXPECT_EQ(fakeDisk().ownerAskedOf, nullptr);

    fakeDisk() = FakeDisk{.finalPathKnown = false};
    EXPECT_TRUE(refusal(GOOD_DIR).contains("can't be named")) << refusal(GOOD_DIR);

    fakeDisk() = FakeDisk{.finalPath = LR"(C:\USERS\pat\appdata\roaming\taskSmack)"};
    EXPECT_EQ(refusal(GOOD_DIR), "(taken)") << "case doesn't matter, as on NTFS";

    // A path longer than the first buffer: asked again with the size it needs.
    const std::wstring deep = std::wstring(GOOD_DIR) + L"\\" + std::wstring(300, L'd');
    fakeDisk() = FakeDisk{.finalPath = deep};
    EXPECT_TRUE(refusal(GOOD_DIR).contains(std::string(300, 'd'))) << "the long final path is read whole";
}

// #3676: each refusal says which check failed, so the log says why the elevated copy fell back to its own folder.
TEST(ElevatedRestartConfigDirTest, EachRefusalOfThePathSaysWhy)
{
    fakeDisk() = FakeDisk{};
    for (const std::wstring_view dir : {
             std::wstring_view(LR"(Users\pat\AppData\Roaming\TaskSmack)"),
             std::wstring_view(LR"(C:Users\pat\AppData\Roaming\TaskSmack)"),
             std::wstring_view(LR"(C:\Users\pat\.\AppData\Roaming\TaskSmack)"),
             std::wstring_view(LR"(\\?\C:\Users\pat\AppData\Roaming\TaskSmack)"),
             std::wstring_view(LR"(\\server\share\Users\pat\TaskSmack)"),
         })
    {
        EXPECT_TRUE(refusal(dir).contains("not a plain local folder path")) << refusal(dir);
    }
    EXPECT_TRUE(refusal(LR"(D:\Users\pat\AppData\Roaming\TaskSmack)").contains("not under the user profiles folder")) << "another drive";
    EXPECT_TRUE(refusal(GOOD_DIR, L"Users").contains("not under the user profiles folder")) << "a profiles folder that isn't absolute";
    EXPECT_TRUE(refusal(LR"(C:\Users\pat)").contains("not inside a user's profile")) << "a profile itself";
    EXPECT_TRUE(refusal(LR"(C:\ProgramData\TaskSmack)").contains("not inside a user's profile"));
    EXPECT_TRUE(refusal(LR"(C:\Users2\pat\TaskSmack)").contains("not inside a user's profile")) << "a folder that only starts alike";
    EXPECT_EQ(fakeDisk().pins, 0) << "nothing held";
}

TEST(ElevatedRestartConfigDirTest, AFileWhereAFolderShouldBeIsRefused)
{
    fakeDisk() = FakeDisk{.fileAt = LR"(C:\Users\pat\AppData)"};
    EXPECT_TRUE(refusal(GOOD_DIR).contains("isn't there")) << refusal(GOOD_DIR);
    fakeDisk() = FakeDisk{.missing = LR"(C:\Users\pat)"};
    EXPECT_TRUE(refusal(GOOD_DIR).contains("isn't there")) << refusal(GOOD_DIR);
    EXPECT_EQ(fakeDisk().pins, 0);
}

// The lock file gets the checks config.toml gets: an elevated TaskSmack opens both.
TEST(ElevatedRestartConfigDirTest, ALinkedOrHardLinkedLockFileIsRefusedToo)
{
    fakeDisk() = FakeDisk{.lockExists = true};
    EXPECT_EQ(refusal(GOOD_DIR), "(taken)") << "a plain lock file";

    fakeDisk() = FakeDisk{.reparseAt = std::wstring(GOOD_DIR) + L"\\tasksmack.lock", .lockExists = true};
    EXPECT_TRUE(refusal(GOOD_DIR).contains("its tasksmack.lock is a link or a folder")) << refusal(GOOD_DIR);

    fakeDisk() = FakeDisk{.configExists = false, .configLinks = 2, .lockExists = true};
    EXPECT_TRUE(refusal(GOOD_DIR).contains("its tasksmack.lock is hard-linked")) << refusal(GOOD_DIR);
    EXPECT_EQ(fakeDisk().pins, 1) << "held first, then refused";
}

TEST(ElevatedRestartConfigDirTest, AConfigThatIsAFolderOrWhoseLinksCantBeCountedIsRefused)
{
    fakeDisk() = FakeDisk{.configIsFolder = true};
    EXPECT_TRUE(refusal(GOOD_DIR).contains("its config.toml is a link or a folder")) << refusal(GOOD_DIR);

    fakeDisk() = FakeDisk{.linksKnown = false};
    EXPECT_TRUE(refusal(GOOD_DIR).contains("its config.toml is hard-linked")) << "a count that can't be read is no proof of one link";
    EXPECT_EQ(fakeDisk().pins, 1) << "held first, then refused";
}

TEST(ElevatedRestartConfigDirTest, AFolderOutsideTheRealProfilesFolderIsRefused)
{
    // The one-argument check, against this machine's FOLDERID_UserProfiles: refused before the disk is read.
    std::array<wchar_t, MAX_PATH> system{};
    const UINT length = GetSystemDirectoryW(system.data(), static_cast<UINT>(system.size()));
    ASSERT_GT(length, 0U);
    const auto checked = checkConfigDir(std::filesystem::path(std::wstring(system.data(), length)));
    ASSERT_FALSE(checked.has_value());
    EXPECT_TRUE(checked.error().contains("profile")) << checked.error();
    EXPECT_FALSE(checkConfigDir(std::filesystem::path(L"TaskSmack")).has_value()) << "a relative path";
}

// The real disk calls (#3676): the owner read, the hard-link count and the hold, each against a folder of this machine's.

/// This machine's system folder (C:\Windows\System32), which TrustedInstaller owns.
[[nodiscard]] std::filesystem::path systemFolder()
{
    std::array<wchar_t, MAX_PATH> system{};
    const UINT length = GetSystemDirectoryW(system.data(), static_cast<UINT>(system.size()));
    EXPECT_GT(length, 0U);
    return {std::wstring(system.data(), length)};
}

TEST(ElevatedRestartConfigDirTest, TheRealOwnerCheckRefusesAFolderWindowsOwns)
{
    // System32, checked against its drive as the profiles folder, with every real call: TrustedInstaller owns it.
    const std::filesystem::path system = systemFolder();
    const auto checked = checkConfigDir(system, system.root_path());
    ASSERT_FALSE(checked.has_value());
    EXPECT_TRUE(checked.error().contains("owned by an administrator or system account")) << checked.error();
}

/// An owner check that says every folder is a user's: the real one would refuse a folder an elevated test run made.
std::optional<bool> userOwned(HANDLE /*handle*/)
{
    return false;
}

/// Every path a folder, but config.toml and tasksmack.lock, which aren't there: a folder swapped for something else
/// between the attribute checks and the hold, as far as checkConfigDir() can tell.
DWORD WINAPI everythingAFolder(LPCWSTR path)
{
    const std::wstring_view text(path);
    return text.ends_with(L".toml") || text.ends_with(L".lock") ? INVALID_FILE_ATTRIBUTES : FILE_ATTRIBUTE_DIRECTORY;
}

/// As everythingAFolder(), but config.toml is always there, as a plain file.
DWORD WINAPI configAlwaysThere(LPCWSTR path)
{
    const std::wstring_view text(path);
    if (text.ends_with(L".toml"))
    {
        return FILE_ATTRIBUTE_NORMAL;
    }
    return everythingAFolder(path);
}

/// A folder of this test's own under the temp folder, removed at the end.
class ScratchFolder
{
  public:
    ScratchFolder()
        : m_Path(std::filesystem::temp_directory_path() / std::format(L"TaskSmack.ElevatedRestartTest.{}", GetCurrentProcessId()))
    {
        std::error_code error;
        std::filesystem::create_directories(configDir(), error);
        EXPECT_FALSE(error) << error.message();
        // As Windows names it (a temp folder under an 8.3 name, as on a hosted runner, say), so the held folder's
        // final path is the path checked.
        if (std::filesystem::path real = std::filesystem::canonical(m_Path, error); !error)
        {
            m_Path = std::move(real);
        }
    }
    // NOLINTNEXTLINE(bugprone-exception-escape) - a test fixture: what escapes it ends the run, as a failed test should
    ~ScratchFolder()
    {
        std::error_code error;
        std::filesystem::remove_all(m_Path, error);
    }
    ScratchFolder(const ScratchFolder&) = delete;
    ScratchFolder& operator=(const ScratchFolder&) = delete;
    ScratchFolder(ScratchFolder&&) = delete;
    ScratchFolder& operator=(ScratchFolder&&) = delete;

    /// The folder itself, which stands in for the profiles folder.
    [[nodiscard]] const std::filesystem::path& root() const noexcept
    {
        return m_Path;
    }
    /// A config folder inside it, two levels below root(): a profile folder's own, never the profile itself.
    [[nodiscard]] std::filesystem::path configDir() const
    {
        return m_Path / L"pat" / L"TaskSmack";
    }

  private:
    std::filesystem::path m_Path;
};

TEST(ElevatedRestartConfigDirTest, TheRealLinkCountSeesAHardLinkedConfig)
{
    const ScratchFolder scratch;
    const std::filesystem::path config = scratch.configDir() / L"config.toml";
    std::ofstream(config) << "theme = \"dark\"\n";
    const std::filesystem::path elsewhere = scratch.root() / L"elsewhere.toml";
    ASSERT_NE(CreateHardLinkW(elsewhere.c_str(), config.c_str(), nullptr), FALSE) << GetLastError();
    const ConfigDirFunctions realLinks{.getFileAttributes = &::GetFileAttributesW, .ownerIsPrivileged = &userOwned};
    const auto linked = checkConfigDir(scratch.configDir(), scratch.root(), realLinks);
    ASSERT_FALSE(linked.has_value());
    EXPECT_TRUE(linked.error().contains("its config.toml is hard-linked")) << linked.error();

    // A config.toml that is there for the attribute check and gone for the count: refused, not taken as one link.
    std::filesystem::remove(elsewhere);
    std::filesystem::remove(config);
    const ConfigDirFunctions vanished{.getFileAttributes = &configAlwaysThere, .ownerIsPrivileged = &userOwned};
    const auto gone = checkConfigDir(scratch.configDir(), scratch.root(), vanished);
    ASSERT_FALSE(gone.has_value());
    EXPECT_TRUE(gone.error().contains("hard-linked")) << gone.error();
}

TEST(ElevatedRestartConfigDirTest, TheRealHoldRefusesWhatIsNoLongerAFolder)
{
    const ScratchFolder scratch;
    // What passed as a folder is a file, or nothing at all, by the time it is held.
    const std::filesystem::path file = scratch.configDir() / L"settings";
    std::ofstream(file) << "not a folder";
    const ConfigDirFunctions swapped{.getFileAttributes = &everythingAFolder, .ownerIsPrivileged = &userOwned};
    for (const std::filesystem::path& dir : {file, scratch.configDir() / L"gone"})
    {
        const auto checked = checkConfigDir(dir, scratch.root(), swapped);
        ASSERT_FALSE(checked.has_value()) << dir.string();
        EXPECT_TRUE(checked.error().contains("can't be held open")) << checked.error();
    }
}

TEST(ElevatedRestartConfigDirTest, TheRealHoldKeepsTheFolderFromBeingRemoved)
{
    // This test program's own folder, held while this test runs: it can't be removed while the program runs anyway.
    std::array<wchar_t, MAX_PATH> image{};
    const DWORD length = GetModuleFileNameW(nullptr, image.data(), static_cast<DWORD>(image.size()));
    ASSERT_GT(length, 0U);
    ASSERT_LT(length, image.size());
    const std::filesystem::path folder = std::filesystem::path(std::wstring(image.data(), length)).parent_path();
    ASSERT_TRUE(folder.has_relative_path() && folder.parent_path().has_relative_path()) << folder.string();
    // The check holds a folder only at its final path: one reached through a subst or mapped drive, or named by an
    // 8.3 name, is (rightly) refused, so there is nothing to test here.
    std::error_code realError;
    const std::filesystem::path real = std::filesystem::canonical(folder, realError);
    if (realError || CompareStringOrdinal(real.c_str(), -1, folder.c_str(), -1, TRUE) != CSTR_EQUAL)
    {
        GTEST_SKIP() << "this program's folder " << folder.string() << " isn't at its final path ("
                     << (realError ? realError.message() : real.string()) << ")";
    }
    const ConfigDirFunctions held{.getFileAttributes = &::GetFileAttributesW, .ownerIsPrivileged = &userOwned};
    const auto checked = checkConfigDir(folder, folder.parent_path().parent_path(), held);
    ASSERT_TRUE(checked.has_value()) << checked.error();

    // Opening it to delete it is refused while it is held: nothing is deleted either way.
    const UniqueHandle forDelete(CreateFileW(folder.c_str(),
                                             DELETE,
                                             FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                             nullptr,
                                             OPEN_EXISTING,
                                             FILE_FLAG_BACKUP_SEMANTICS,
                                             nullptr));
    const DWORD error = GetLastError();
    EXPECT_FALSE(forDelete) << "the held folder opened for deletion";
    EXPECT_EQ(error, static_cast<DWORD>(ERROR_SHARING_VIOLATION));
}

// #4106: an elevated session's own folder (FOLDERID_RoamingAppData\TaskSmack), anchored to the token's own profile and
// its owner required to be this account or Administrators. The scratch folders are made by the test's own account, so
// the real owner check accepts them; the fakes below stand in for an administrator's and another account's.
std::optional<bool> ownerAccepted(HANDLE /*handle*/)
{
    return true;
}
std::optional<bool> ownerRejected(HANDLE /*handle*/)
{
    return false;
}

// pathIsInside(): whole components, so a sibling that only shares a prefix is outside; case doesn't matter, as on
// NTFS; and a trailing separator on either path changes nothing (#4106 review).
TEST(ElevatedRestartOwnConfigDirTest, PathIsInsideComparesWholeComponents)
{
    const std::filesystem::path profile(LR"(C:\Users\pat)");
    EXPECT_TRUE(pathIsInside(LR"(C:\Users\pat\AppData\Roaming\TaskSmack)", profile));
    EXPECT_FALSE(pathIsInside(LR"(C:\Users\patrick\AppData\Roaming\TaskSmack)", profile)) << "a sibling with the same prefix";
    EXPECT_FALSE(pathIsInside(LR"(C:\Users\patrick)", profile));
    EXPECT_TRUE(pathIsInside(LR"(c:\users\PAT\AppData\Roaming\TaskSmack)", profile)) << "case is ignored";
    EXPECT_TRUE(pathIsInside(LR"(C:\Users\pat\AppData\Roaming\TaskSmack)", LR"(C:\Users\pat\)")) << "a trailing separator";
    EXPECT_TRUE(pathIsInside(LR"(C:\Users\pat\AppData\Roaming\TaskSmack\)", profile)) << "a trailing separator on the child";
    EXPECT_FALSE(pathIsInside(profile, profile)) << "strictly inside: the profile itself isn't";
    EXPECT_FALSE(pathIsInside(LR"(C:\Users\pat\)", profile)) << "nor with a trailing separator";
    EXPECT_FALSE(pathIsInside(LR"(D:\Users\pat\AppData)", profile)) << "another drive";
}

// The real owner check, on a folder this test's own account made: its owner is the token user, so it is accepted.
TEST(ElevatedRestartOwnConfigDirTest, TheRealOwnerCheckAcceptsAFolderThisAccountMade)
{
    const ScratchFolder scratch;
    const UniqueHandle folder(openToPin(scratch.configDir().native()));
    ASSERT_TRUE(folder) << GetLastError();
    EXPECT_EQ(ownerIsOwnAccountOrAdministrators(folder.get()), std::optional<bool>(true));
}

// #4263: and refuses one another account owns. Unelevated, a test can make a folder owned only by its own token user,
// so this reads a real folder Windows owns instead: the Windows folder, TrustedInstaller's, opened for READ_CONTROL
// only and never written. It is neither this account nor Administrators, elevated or not.
TEST(ElevatedRestartOwnConfigDirTest, TheRealOwnerCheckRefusesAFolderAnotherAccountOwns)
{
    std::array<wchar_t, MAX_PATH> windows{};
    const UINT length = GetWindowsDirectoryW(windows.data(), static_cast<UINT>(windows.size()));
    ASSERT_NE(length, 0U) << GetLastError();
    ASSERT_LT(length, windows.size());
    const UniqueHandle folder(CreateFileW(windows.data(),
                                          READ_CONTROL,
                                          FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                          nullptr,
                                          OPEN_EXISTING,
                                          FILE_FLAG_BACKUP_SEMANTICS,
                                          nullptr));
    ASSERT_TRUE(folder) << GetLastError();
    EXPECT_EQ(ownerIsOwnAccountOrAdministrators(folder.get()), std::optional<bool>(false));
}
// Not there yet: made in its held parent, then checked and held itself, and held again once it is there.
TEST(ElevatedRestartOwnConfigDirTest, AMissingOwnFolderIsMadeInItsHeldParentAndHeld)
{
    const ScratchFolder scratch;
    const std::filesystem::path profile = scratch.configDir().parent_path();
    const std::filesystem::path own = scratch.configDir() / L"Own";
    ASSERT_FALSE(std::filesystem::exists(own));
    const auto held = checkOwnConfigDir(own, profile, scratch.root(), {}, &ownerAccepted);
    ASSERT_TRUE(held.has_value()) << held.error();
    EXPECT_TRUE(std::filesystem::is_directory(own));
    const auto again = checkOwnConfigDir(own, profile, scratch.root(), {}, &ownerAccepted);
    EXPECT_TRUE(again.has_value()) << "there now, and held again: " << (again.has_value() ? std::string() : again.error());
}

// A folder outside the token's own profile is refused: a redirected AppData (HKCU can move it) that points at another
// profile doesn't pass just because it is somewhere under the user profiles folder.
TEST(ElevatedRestartOwnConfigDirTest, AFolderOutsideTheTokensProfileIsRefused)
{
    const ScratchFolder scratch;
    const std::filesystem::path profile = scratch.configDir().parent_path();          // this account's
    const std::filesystem::path elsewhere = scratch.root() / L"other" / L"TaskSmack"; // another profile's
    std::filesystem::create_directories(elsewhere);
    const auto held = checkOwnConfigDir(elsewhere, profile, scratch.root(), {}, &ownerAccepted);
    ASSERT_FALSE(held.has_value());
    EXPECT_TRUE(held.error().contains("isn't inside this account's own profile")) << held.error();
}

// A folder owned by another account (SYSTEM, another admin) is refused, even inside the profile and a real folder.
TEST(ElevatedRestartOwnConfigDirTest, AFolderOwnedByAnotherAccountIsRefused)
{
    const ScratchFolder scratch;
    const std::filesystem::path profile = scratch.configDir().parent_path();
    const std::filesystem::path own = scratch.configDir() / L"Own";
    std::filesystem::create_directory(own);
    const auto held = checkOwnConfigDir(own, profile, scratch.root(), {}, &ownerRejected);
    ASSERT_FALSE(held.has_value());
    EXPECT_TRUE(held.error().contains("owned by another account")) << held.error();
}

// Its parent owned by another account, with the own folder not there yet: refused, and nothing made in it.
TEST(ElevatedRestartOwnConfigDirTest, AMissingOwnFolderWhoseParentIsAnotherAccountsIsNotMade)
{
    const ScratchFolder scratch;
    const std::filesystem::path profile = scratch.configDir().parent_path();
    const std::filesystem::path own = scratch.configDir() / L"Own";
    ASSERT_FALSE(std::filesystem::exists(own));
    const auto held = checkOwnConfigDir(own, profile, scratch.root(), {}, &ownerRejected);
    ASSERT_FALSE(held.has_value());
    EXPECT_TRUE(held.error().contains("owned by another account")) << held.error();
    EXPECT_FALSE(std::filesystem::exists(own)) << "not made under a parent that isn't this account's";
}

// #4106's scenario: %APPDATA%\TaskSmack a junction to a folder the user may not change (C:\Program Files\Foo). Refused,
// and nothing is made or written behind it.
TEST(ElevatedRestartOwnConfigDirTest, AnOwnFolderThatIsAJunctionIsRefused)
{
    const ScratchFolder scratch;
    const std::filesystem::path profile = scratch.configDir().parent_path();
    const std::filesystem::path target = scratch.root() / L"ProgramFilesFoo";
    std::filesystem::create_directory(target);
    const std::filesystem::path own = scratch.configDir() / L"Own";
    std::filesystem::create_directory(own);
    const auto made = ::TestSupport::makeJunction(own, target);
    ASSERT_FALSE(made.has_value()) << made.value_or(std::string());
    const auto held = checkOwnConfigDir(own, profile, scratch.root(), {}, &ownerAccepted);
    EXPECT_TRUE(::TestSupport::removeJunction(own)) << GetLastError();
    ASSERT_FALSE(held.has_value());
    EXPECT_TRUE(held.error().contains("is a junction or link")) << held.error();
    EXPECT_TRUE(std::filesystem::is_empty(target));
}

// Its parent a junction, with the own folder not there yet: refused before anything is made behind the junction.
TEST(ElevatedRestartOwnConfigDirTest, AMissingOwnFolderUnderAJunctionIsNotMade)
{
    const ScratchFolder scratch;
    const std::filesystem::path profile = scratch.configDir().parent_path();
    const std::filesystem::path target = scratch.root() / L"ProgramFiles";
    std::filesystem::create_directory(target);
    const std::filesystem::path parent = scratch.configDir() / L"Roaming";
    std::filesystem::create_directory(parent);
    const auto made = ::TestSupport::makeJunction(parent, target);
    ASSERT_FALSE(made.has_value()) << made.value_or(std::string());
    const auto held = checkOwnConfigDir(parent / L"TaskSmack", profile, scratch.root(), {}, &ownerAccepted);
    EXPECT_TRUE(::TestSupport::removeJunction(parent)) << GetLastError();
    ASSERT_FALSE(held.has_value());
    EXPECT_TRUE(held.error().contains("its parent can't be held")) << held.error();
    EXPECT_TRUE(held.error().contains("is a junction or link")) << held.error();
    EXPECT_TRUE(std::filesystem::is_empty(target)) << "no TaskSmack folder made behind the junction";
}

// currentUserProfileDirectory() (#4371): the anchor an elevated session's own config folder must sit inside. Read only: it
// asks the token's profile folder (HKLM's ProfileList) and changes nothing.
TEST(ElevatedRestartOwnConfigDirTest, TheCurrentUserProfileDirectoryIsAnAbsoluteRealFolderHoldingRoamingAppData)
{
    const auto profile = currentUserProfileDirectory();
    ASSERT_TRUE(profile.has_value()) << "this account's profile folder wasn't read";
    EXPECT_TRUE(profile->is_absolute()) << WinString::wideToUtf8(profile->native());
    EXPECT_FALSE(profile->native().empty());
    EXPECT_EQ(profile->native().find(L'\0'), std::wstring::npos) << "the buffer's padding was trimmed off";
    EXPECT_TRUE(std::filesystem::is_directory(*profile)) << WinString::wideToUtf8(profile->native());

    wchar_t* roamingRaw = nullptr;
    const HRESULT result = SHGetKnownFolderPath(FOLDERID_RoamingAppData, 0, nullptr, &roamingRaw);
    const std::unique_ptr<wchar_t, decltype(&::CoTaskMemFree)> owned(roamingRaw, &::CoTaskMemFree);
    ASSERT_TRUE(SUCCEEDED(result) && owned != nullptr) << "the roaming AppData folder wasn't read";
    EXPECT_TRUE(pathIsInside(owned.get(), *profile)) << "the roaming AppData " << WinString::wideToUtf8(owned.get())
                                                     << " isn't inside the profile " << WinString::wideToUtf8(profile->native());
}

// holdOwnConfigDir() (#4371) makes %APPDATA%\TaskSmack when it isn't there, so it runs on a disposable CI runner only.
class CiRealSystemOwnConfigDirTest : public ::TestSupport::CiRealSystemTest
{};

TEST_F(CiRealSystemOwnConfigDirTest, HoldOwnConfigDirHoldsRoamingAppDataTaskSmackInsideTheProfile)
{
    const auto profile = currentUserProfileDirectory();
    ASSERT_TRUE(profile.has_value());
    const OwnConfigDir own = holdOwnConfigDir();
    ASSERT_TRUE(own.held.has_value()) << own.held.error();
    EXPECT_EQ(own.path.filename(), std::filesystem::path(L"TaskSmack"));
    EXPECT_TRUE(pathIsInside(own.path, *profile)) << WinString::wideToUtf8(own.path.native());
    EXPECT_TRUE(std::filesystem::is_directory(own.path));
    ASSERT_NE(own.held->get(), nullptr);
    EXPECT_EQ((*own.held)->path(), own.path) << "the folder held is the one named";
}

} // namespace
} // namespace Platform::Windows::ElevatedRestart
