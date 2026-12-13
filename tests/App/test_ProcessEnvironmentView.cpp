/// @file test_ProcessEnvironmentView.cpp
/// @brief The Environment section's state, without ImGui (#179): it reads only while drawn open, once
/// on opening and then at PROCESS_ENVIRONMENT_REFRESH_MS, through the injected reader for the given
/// target; it sorts and masks what it reads; each read status is kept for the status line; reveals
/// last until the selection changes; and the filter never searches a masked value.

#include "App/Panels/ProcessEnvironmentView.h"
#include "App/Panels/SectionCopyText.h"
#include "Domain/SamplingConfig.h"
#include "Mocks/MockProbes.h"
#include "Platform/IProcessActions.h"
#include "Platform/IProcessEnvironment.h"

#include <gtest/gtest.h>

#include <array>
#include <cstddef>
#include <future>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace App
{
namespace
{

constexpr Platform::ProcessTarget ENVIRONMENT_VIEW_TARGET{.pid = 4242, .startTimeTicks = 777};
constexpr float REFRESH_SECONDS = static_cast<float>(Domain::Sampling::PROCESS_ENVIRONMENT_REFRESH_MS) / 1000.0F;

[[nodiscard]] Platform::EnvironmentReadResult okResult(std::vector<Platform::EnvironmentVariable> variables)
{
    return {.status = Platform::EnvironmentReadStatus::Ok, .variables = std::move(variables)};
}

/// One frame as the panel runs it: update (starts a read if due), then render drew the section open or
/// not. A read started is waited for and taken in at once, so each frame sees its result (#2116: the
/// read runs on a worker).
bool frame(ProcessEnvironmentView& view, TestMocks::MockProcessEnvironmentReader& reader, float deltaSeconds, bool drawnOpen)
{
    const bool read = view.update(&reader, ENVIRONMENT_VIEW_TARGET, deltaSeconds);
    view.finishPendingRead(ENVIRONMENT_VIEW_TARGET);
    if (drawnOpen)
    {
        view.markDrawnOpen();
    }
    return read;
}

// ========== Read cadence ==========

TEST(ProcessEnvironmentViewTest, NeverReadsWhileTheSectionIsClosed)
{
    ProcessEnvironmentView view;
    TestMocks::MockProcessEnvironmentReader reader;
    for (int i = 0; i < 10; ++i)
    {
        EXPECT_FALSE(frame(view, reader, REFRESH_SECONDS, false));
    }
    EXPECT_EQ(reader.readCount(), 0);
    EXPECT_FALSE(view.hasRead());
}

TEST(ProcessEnvironmentViewTest, ReadsOnOpeningThenAtTheRefreshCadence)
{
    ProcessEnvironmentView view;
    TestMocks::MockProcessEnvironmentReader reader;
    reader.setResult(okResult({{.name = "FOO", .value = "bar"}}));

    // Frame 1 draws it open; the read happens in the next frame's update, for the target given.
    EXPECT_FALSE(frame(view, reader, 0.016F, true));
    EXPECT_TRUE(frame(view, reader, 0.016F, true));
    EXPECT_EQ(reader.readCount(), 1);
    EXPECT_EQ(reader.lastTarget().pid, ENVIRONMENT_VIEW_TARGET.pid);
    EXPECT_EQ(reader.lastTarget().startTimeTicks, ENVIRONMENT_VIEW_TARGET.startTimeTicks);
    EXPECT_TRUE(view.hasRead());

    // Many frames within the interval: no further read.
    float elapsed = 0.0F;
    while (elapsed + 0.1F < REFRESH_SECONDS)
    {
        EXPECT_FALSE(frame(view, reader, 0.1F, true));
        elapsed += 0.1F;
    }
    EXPECT_EQ(reader.readCount(), 1);

    // Past it: one more.
    EXPECT_TRUE(frame(view, reader, 0.2F, true));
    EXPECT_EQ(reader.readCount(), 2);
}

TEST(ProcessEnvironmentViewTest, StopsReadingWhenClosedAndReadsAgainWhenReopenedLater)
{
    ProcessEnvironmentView view;
    TestMocks::MockProcessEnvironmentReader reader;
    static_cast<void>(frame(view, reader, 0.016F, true));
    static_cast<void>(frame(view, reader, 0.016F, true));
    ASSERT_EQ(reader.readCount(), 1);

    // Closed (the first update still sees last frame's open section, well within the interval) ...
    EXPECT_FALSE(frame(view, reader, 0.016F, false));
    // ... for longer than the interval: nothing read meanwhile ...
    for (int i = 0; i < 5; ++i)
    {
        static_cast<void>(frame(view, reader, REFRESH_SECONDS, false));
    }
    EXPECT_EQ(reader.readCount(), 1);

    // ... and the stale data is refreshed as soon as it is shown again.
    static_cast<void>(frame(view, reader, 0.016F, true));
    EXPECT_TRUE(frame(view, reader, 0.016F, true));
    EXPECT_EQ(reader.readCount(), 2);
}

TEST(ProcessEnvironmentViewTest, SelectionChangeReadsAfreshWithoutWaitingForTheInterval)
{
    ProcessEnvironmentView view;
    TestMocks::MockProcessEnvironmentReader reader;
    static_cast<void>(frame(view, reader, 0.016F, true));
    static_cast<void>(frame(view, reader, 0.016F, true));
    ASSERT_EQ(reader.readCount(), 1);

    view.onSelectionChanged();
    EXPECT_FALSE(view.hasRead());
    view.markDrawnOpen();
    EXPECT_TRUE(view.update(&reader, ENVIRONMENT_VIEW_TARGET, 0.016F));
    view.finishPendingRead(ENVIRONMENT_VIEW_TARGET);
    EXPECT_EQ(reader.readCount(), 2);
}

TEST(ProcessEnvironmentViewTest, SelectionChangeForgetsThePreviousProcesssOpenFrame)
{
    ProcessEnvironmentView view;
    TestMocks::MockProcessEnvironmentReader reader;
    static_cast<void>(frame(view, reader, 0.016F, true)); // the previous process's section drawn open
    ASSERT_EQ(reader.readCount(), 0);

    // The selection changes before update() consumes that frame: the new process's section has not
    // been drawn open yet, so nothing may be read for it.
    view.onSelectionChanged();
    EXPECT_FALSE(view.update(&reader, ENVIRONMENT_VIEW_TARGET, 0.016F));
    EXPECT_EQ(reader.readCount(), 0);
}

TEST(ProcessEnvironmentViewTest, NoReaderOrNoSupportMeansNoRead)
{
    ProcessEnvironmentView view;
    view.markDrawnOpen();
    EXPECT_FALSE(view.update(nullptr, ENVIRONMENT_VIEW_TARGET, 1.0F));

    TestMocks::MockProcessEnvironmentReader reader;
    reader.setHasEnvironment(false);
    view.markDrawnOpen();
    EXPECT_FALSE(view.update(&reader, ENVIRONMENT_VIEW_TARGET, 1.0F));
    EXPECT_EQ(reader.readCount(), 0);
}

// ========== Results ==========

TEST(ProcessEnvironmentViewTest, SortsByNameAndFlagsSecrets)
{
    ProcessEnvironmentView view;
    view.applyResult(okResult({
        {.name = "ZED", .value = "z"},
        {.name = "MY_API_TOKEN", .value = "supersecret"},
        {.name = "FOO", .value = "bar"},
        {.name = "PWD", .value = "/home/me"},
    }));
    ASSERT_EQ(view.rows().size(), 4U);
    EXPECT_EQ(view.rows()[0].name, "FOO");
    EXPECT_EQ(view.rows()[1].name, "MY_API_TOKEN");
    EXPECT_EQ(view.rows()[2].name, "PWD");
    EXPECT_EQ(view.rows()[3].name, "ZED");
    EXPECT_FALSE(view.rows()[0].secret);
    EXPECT_TRUE(view.rows()[1].secret);
    EXPECT_FALSE(view.rows()[2].secret);
    EXPECT_TRUE(view.isMasked(view.rows()[1]));
    EXPECT_FALSE(view.isMasked(view.rows()[0]));
}

TEST(ProcessEnvironmentViewTest, KeepsEachReadStatusForItsStatusLine)
{
    struct Case
    {
        Platform::EnvironmentReadStatus status;
        std::string_view text;
    };
    constexpr std::array<Case, 5> CASES{
        {
            {.status = Platform::EnvironmentReadStatus::PermissionDenied, .text = "Not readable (permission denied)"},
            {.status = Platform::EnvironmentReadStatus::ProcessExited, .text = "Process exited"},
            {.status = Platform::EnvironmentReadStatus::Unsupported, .text = "Not available on this platform"},
            {.status = Platform::EnvironmentReadStatus::IdentityUnknown, .text = "Not available yet"},
            {.status = Platform::EnvironmentReadStatus::Failed, .text = "Could not be read"},
        },
    };
    for (const Case& c : CASES)
    {
        SCOPED_TRACE(std::string(c.text));
        ProcessEnvironmentView view;
        TestMocks::MockProcessEnvironmentReader reader;
        reader.setResult({.status = c.status, .variables = {}});
        view.markDrawnOpen();
        ASSERT_TRUE(view.update(&reader, ENVIRONMENT_VIEW_TARGET, 0.0F));
        view.finishPendingRead(ENVIRONMENT_VIEW_TARGET);
        EXPECT_TRUE(view.hasRead());
        EXPECT_EQ(view.status(), c.status);
        EXPECT_TRUE(view.rows().empty());
        EXPECT_EQ(Detail::environmentStatusText(view.status()), c.text);
    }
    EXPECT_TRUE(Detail::environmentStatusText(Platform::EnvironmentReadStatus::Ok).empty());
}

// #2116: the read runs on a worker, not on the thread that calls update(): a reader that blocks (the
// target's mmap lock held on a hung mount) leaves update() returning at once, and the section keeps
// showing "Reading..." until the read arrives.
TEST(ProcessEnvironmentViewTest, AReadThatBlocksDoesNotBlockUpdate)
{
    ProcessEnvironmentView view;
    TestMocks::MockProcessEnvironmentReader reader;
    std::promise<void> release;
    reader.setBeforeRead([gate = release.get_future().share()] { gate.wait(); });
    reader.setResult(okResult({{.name = "HOME", .value = "/home/a"}}));
    view.markDrawnOpen();
    ASSERT_TRUE(view.update(&reader, ENVIRONMENT_VIEW_TARGET, 0.016F)); // returned while the read is still blocked
    EXPECT_TRUE(view.readInFlight());
    EXPECT_FALSE(view.hasRead());
    release.set_value();
    view.finishPendingRead(ENVIRONMENT_VIEW_TARGET);
    ASSERT_TRUE(view.hasRead());
    ASSERT_EQ(view.rows().size(), 1U);
    EXPECT_EQ(view.rows()[0].name, "HOME");
}

// A read still in flight when another process is selected is dropped, never shown for the new one.
TEST(ProcessEnvironmentViewTest, AReadForThePreviousSelectionIsDropped)
{
    ProcessEnvironmentView view;
    TestMocks::MockProcessEnvironmentReader reader;
    std::promise<void> release;
    reader.setBeforeRead([gate = release.get_future().share()] { gate.wait(); });
    reader.setResult(okResult({{.name = "SECRET_TOKEN", .value = "old"}}));
    view.markDrawnOpen();
    ASSERT_TRUE(view.update(&reader, ENVIRONMENT_VIEW_TARGET, 0.016F));
    view.onSelectionChanged();
    release.set_value();
    view.finishPendingRead(ENVIRONMENT_VIEW_TARGET);
    EXPECT_FALSE(view.hasRead());
    EXPECT_TRUE(view.rows().empty());
}

// #2141: a proxy URL with a password is masked like a secret-named variable, though HTTPS_PROXY is not one.
TEST(ProcessEnvironmentViewTest, AUrlWithAPasswordIsMasked)
{
    ProcessEnvironmentView view;
    TestMocks::MockProcessEnvironmentReader reader;
    reader.setResult(
        okResult({{.name = "HTTPS_PROXY", .value = "http://alice:S3cret@proxy.corp:8080"}, {.name = "NO_PROXY", .value = "localhost"}}));
    static_cast<void>(frame(view, reader, 0.016F, true));
    static_cast<void>(frame(view, reader, 0.016F, true));
    ASSERT_EQ(view.rows().size(), 2U);
    EXPECT_TRUE(view.isMasked(view.rows()[0])) << view.rows()[0].name;
    EXPECT_FALSE(view.isMasked(view.rows()[1])) << view.rows()[1].name;
}

// ========== Reveal ==========

// #4033: a masked value never reaches the clipboard, until the user reveals it.
TEST(ProcessEnvironmentViewTest, CopyKeepsSecretsMaskedUntilRevealed)
{
    ProcessEnvironmentView view;
    view.applyResult(okResult({{.name = "MY_API_TOKEN", .value = "supersecret"}, {.name = "EDITOR", .value = "vi"}}));
    const std::string masked(Detail::MASKED_ENVIRONMENT_VALUE);
    EXPECT_EQ(view.copyText(), "NAME\tVALUE\nEDITOR\tvi\nMY_API_TOKEN\t" + masked + "\n");
    view.toggleReveal(view.rows()[1]);
    EXPECT_EQ(view.copyText(), "NAME\tVALUE\nEDITOR\tvi\nMY_API_TOKEN\tsupersecret\n");
}

// #4033: the table draws C:\Tools\\nodejs (a backslash before an n is doubled, #4838); Copy gives the real path.
TEST(ProcessEnvironmentViewTest, CopyGivesTheRealValueNotTheEscapedOneDrawn)
{
    ProcessEnvironmentView view;
    view.applyResult(okResult({{.name = "NODE_HOME", .value = R"(C:\Tools\nodejs)"}, {.name = "OPTS", .value = "a\tb\nc"}}));
    EXPECT_EQ(view.rows()[0].value, R"(C:\Tools\\nodejs)");
    EXPECT_EQ(view.copyText(), "NAME\tVALUE\nNODE_HOME\tC:\\Tools\\nodejs\nOPTS\ta b c\n");
}

// #4033: a cell's own tab or line break would start a new cell or row where it is pasted.
TEST(SectionCopyTextTest, ACellNeverBreaksUpItsRow)
{
    std::string text;
    SectionCopyText::appendLine(text, {"a\tb", SectionCopyText::cellIf(false, "hidden"), "", "c\r\nd"});
    EXPECT_EQ(text, "a b\t\tc  d\n");
}

TEST(ProcessEnvironmentViewTest, RevealLastsAcrossReReadsAndEndsOnSelectionChange)
{
    ProcessEnvironmentView view;
    const auto result = okResult({{.name = "MY_API_TOKEN", .value = "supersecret"}, {.name = "DB_PASSWORD", .value = "hunter2"}});
    view.applyResult(result);
    // Sorted: DB_PASSWORD, MY_API_TOKEN
    ASSERT_EQ(view.rows()[1].name, "MY_API_TOKEN");

    view.toggleReveal(view.rows()[1]);
    EXPECT_TRUE(view.isRevealed(view.rows()[1]));
    EXPECT_FALSE(view.isRevealed(view.rows()[0])); // one row only
    EXPECT_FALSE(view.isMasked(view.rows()[1]));
    EXPECT_TRUE(view.isMasked(view.rows()[0]));

    view.applyResult(result); // the periodic re-read
    EXPECT_TRUE(view.isRevealed(view.rows()[1]));

    view.toggleReveal(view.rows()[1]); // pressed again: hidden again
    EXPECT_FALSE(view.isRevealed(view.rows()[1]));
    view.toggleReveal(view.rows()[1]);

    view.onSelectionChanged();
    EXPECT_TRUE(view.rows().empty());
    view.applyResult(result); // the next process happens to have the same variable
    EXPECT_FALSE(view.isRevealed(view.rows()[1]));
}

TEST(ProcessEnvironmentViewTest, RevealingOneDuplicateNameLeavesTheOtherMaskedAndUnsearchable)
{
    // execve() allows duplicate names and /proc/[pid]/environ keeps both entries.
    ProcessEnvironmentView view;
    const auto result = okResult({{.name = "TOKEN", .value = "first-secret"}, {.name = "TOKEN", .value = "second-secret"}});
    view.applyResult(result);
    ASSERT_EQ(view.rows().size(), 2U);
    EXPECT_EQ(view.rows()[0].value, "first-secret"); // read order kept within a name
    EXPECT_EQ(view.rows()[0].occurrence, 0U);
    EXPECT_EQ(view.rows()[1].occurrence, 1U);
    ASSERT_TRUE(view.isMasked(view.rows()[0]));
    ASSERT_TRUE(view.isMasked(view.rows()[1]));

    view.toggleReveal(view.rows()[0]);
    EXPECT_FALSE(view.isMasked(view.rows()[0]));
    EXPECT_TRUE(view.isMasked(view.rows()[1]));

    view.setFilter("first-secret");
    EXPECT_EQ(view.filteredRows().size(), 1U);
    view.setFilter("second-secret");
    EXPECT_TRUE(view.filteredRows().empty());

    view.applyResult(result); // a re-read keeps the same row revealed, and only it
    EXPECT_FALSE(view.isMasked(view.rows()[0]));
    EXPECT_TRUE(view.isMasked(view.rows()[1]));
}

TEST(ProcessEnvironmentViewTest, FilterBoxStaysWhileAFilterIsSetEvenWhenARereadShrinksTheList)
{
    const auto variablesOf = [](int count)
    {
        std::vector<Platform::EnvironmentVariable> variables;
        variables.reserve(static_cast<std::size_t>(count));
        for (int i = 0; i < count; ++i)
        {
            variables.push_back({.name = "VAR_" + std::to_string(100 + i), .value = "v"});
        }
        return variables;
    };

    ProcessEnvironmentView view;
    view.applyResult(okResult(variablesOf(10)));
    EXPECT_FALSE(view.showsFilterBox()); // 20 or fewer and no filter: no box

    view.applyResult(okResult(variablesOf(25)));
    ASSERT_TRUE(view.showsFilterBox());
    view.setFilter("nothing-matches");
    EXPECT_TRUE(view.filteredRows().empty());

    // A re-read with 10 rows: the filter still applies, so its box must still be there to clear it.
    view.applyResult(okResult(variablesOf(10)));
    EXPECT_TRUE(view.filteredRows().empty());
    EXPECT_TRUE(view.showsFilterBox());
    view.setFilter("");
    EXPECT_EQ(view.filteredRows().size(), 10U);
    EXPECT_FALSE(view.showsFilterBox()); // cleared: back to the row-count rule

    // A selection change clears the filter.
    view.applyResult(okResult(variablesOf(25)));
    view.setFilter("VAR_1");
    view.onSelectionChanged();
    view.applyResult(okResult(variablesOf(10)));
    EXPECT_FALSE(view.showsFilterBox());
    EXPECT_EQ(view.filteredRows().size(), 10U);
}

// ========== Cell tooltip ==========

TEST(ProcessEnvironmentViewTest, CellNeedsATooltipWhenCutOrWiderThanTheSpaceLeft)
{
    EXPECT_FALSE(Detail::environmentCellNeedsTooltip(10, 10, 90.0F, 100.0F));
    EXPECT_TRUE(Detail::environmentCellNeedsTooltip(10, 10, 101.0F, 100.0F));  // clipped
    EXPECT_TRUE(Detail::environmentCellNeedsTooltip(512, 600, 50.0F, 100.0F)); // cut short
    EXPECT_FALSE(Detail::environmentCellNeedsTooltip(0, 0, 0.0F, 100.0F));
}

// ========== Filter ==========

TEST(ProcessEnvironmentViewTest, FilterMatchesNamesAndPlainValuesButNeverMaskedValues)
{
    ProcessEnvironmentView view;
    view.applyResult(okResult({
        {.name = "FOO", .value = "bar"},
        {.name = "MY_API_TOKEN", .value = "supersecret"},
        {.name = "EDITOR", .value = "vim"},
    }));
    EXPECT_EQ(view.filteredRows().size(), 3U);

    view.setFilter("foo"); // by name, ignoring case
    ASSERT_EQ(view.filteredRows().size(), 1U);
    EXPECT_EQ(view.rows()[view.filteredRows()[0]].name, "FOO");

    view.setFilter("VIM"); // by a plain value
    ASSERT_EQ(view.filteredRows().size(), 1U);
    EXPECT_EQ(view.rows()[view.filteredRows()[0]].name, "EDITOR");

    view.setFilter("supersecret"); // a masked value is not searched: no probing a secret by guessing
    EXPECT_TRUE(view.filteredRows().empty());

    view.toggleReveal(view.rows()[2]); // once revealed, it is (sorted: EDITOR, FOO, MY_API_TOKEN)
    EXPECT_EQ(view.filteredRows().size(), 1U);

    view.setFilter("token"); // the name of a masked row always matches
    EXPECT_EQ(view.filteredRows().size(), 1U);
}

// #4838: a Windows path shows as itself, not with every backslash doubled, and the filter, which matches the text
// the row shows, finds it as typed. A backslash that would read as an escape is still doubled, in the row and so for
// the filter; a real control character is still shown as its escape.
TEST(ProcessEnvironmentViewTest, AWindowsPathShowsAsItselfAndTheFilterFindsItAsTyped)
{
    ProcessEnvironmentView view;
    view.applyResult(okResult({
        {.name = "ComSpec", .value = R"(C:\Windows\system32\cmd.exe)"},
        {.name = "NEWDIR", .value = "C:\\new"},
        {.name = "TWO_LINES", .value = "a\nb"},
        {.name = "TRAILING", .value = "C:\\Users\\"},
    }));
    ASSERT_EQ(view.rows().size(), 4U); // sorted: ComSpec, NEWDIR, TRAILING, TWO_LINES
    EXPECT_EQ(view.rows()[0].value, "C:\\Windows\\system32\\cmd.exe");
    EXPECT_EQ(view.rows()[1].value, "C:\\\\new") << "'\\' then 'n' can't pass for a newline";
    EXPECT_EQ(view.rows()[2].value, "C:\\Users\\");
    EXPECT_EQ(view.rows()[3].value, "a\\nb");

    view.setFilter("c:\\windows\\SYSTEM32"); // as typed, ignoring case
    ASSERT_EQ(view.filteredRows().size(), 1U);
    EXPECT_EQ(view.rows()[view.filteredRows()[0]].name, "ComSpec");

    view.setFilter("C:\\Users\\");
    ASSERT_EQ(view.filteredRows().size(), 1U);
    EXPECT_EQ(view.rows()[view.filteredRows()[0]].name, "TRAILING");
}

// ========== Authenticate to read (#2309) ==========

TEST(ProcessEnvironmentViewTest, ARefusedReadOffersAuthenticateToReadWhichReadsAsTheAdministrator)
{
    ProcessEnvironmentView view;
    TestMocks::MockProcessEnvironmentReader reader;
    reader.setResult({.status = Platform::EnvironmentReadStatus::PermissionDenied, .variables = {}});
    reader.setAuthorizedResult(okResult({{.name = "HOME", .value = "/root"}}));
    static_cast<void>(frame(view, reader, 0.016F, true));
    static_cast<void>(frame(view, reader, 0.016F, true));
    ASSERT_EQ(view.status(), Platform::EnvironmentReadStatus::PermissionDenied);
    ASSERT_TRUE(view.offersAuthenticateToRead());

    view.requestAuthorizedRead();
    EXPECT_TRUE(frame(view, reader, 0.016F, true));
    EXPECT_EQ(reader.authorizedReadCount(), 1);
    EXPECT_EQ(reader.lastTarget().pid, ENVIRONMENT_VIEW_TARGET.pid);
    EXPECT_EQ(view.status(), Platform::EnvironmentReadStatus::Ok);
    EXPECT_FALSE(view.offersAuthenticateToRead());
}

TEST(ProcessEnvironmentViewTest, NoAuthenticateToReadWhereTheReaderCannot)
{
    ProcessEnvironmentView view;
    TestMocks::MockProcessEnvironmentReader reader;
    reader.setResult({.status = Platform::EnvironmentReadStatus::PermissionDenied, .variables = {}});
    static_cast<void>(frame(view, reader, 0.016F, true));
    static_cast<void>(frame(view, reader, 0.016F, true));
    EXPECT_FALSE(view.offersAuthenticateToRead());
}

TEST(ProcessEnvironmentViewTest, ASelectionChangeWithdrawsAnAuthenticatedReadNotStartedYet)
{
    ProcessEnvironmentView view;
    TestMocks::MockProcessEnvironmentReader reader;
    reader.setResult({.status = Platform::EnvironmentReadStatus::PermissionDenied, .variables = {}});
    reader.setAuthorizedResult(okResult({}));
    static_cast<void>(frame(view, reader, 0.016F, true));
    static_cast<void>(frame(view, reader, 0.016F, true));
    view.requestAuthorizedRead();
    view.onSelectionChanged();
    static_cast<void>(frame(view, reader, 0.016F, true));
    EXPECT_EQ(reader.authorizedReadCount(), 0);
}

// #2567: the request goes through the read the sections share (LazyBackgroundRead::requestAuthorized()),
// and one update() takes it: readAuthorized() runs exactly once, however often the button was pressed in
// the frame, and the frames after it start nothing until the refresh is due.
TEST(ProcessEnvironmentViewTest, AnAuthorizeRequestStartsOneAuthorizedReadOnly)
{
    ProcessEnvironmentView view;
    TestMocks::MockProcessEnvironmentReader reader;
    reader.setResult({.status = Platform::EnvironmentReadStatus::PermissionDenied, .variables = {}});
    reader.setAuthorizedResult(okResult({{.name = "HOME", .value = "/root"}}));
    static_cast<void>(frame(view, reader, 0.016F, true));
    static_cast<void>(frame(view, reader, 0.016F, true));
    ASSERT_TRUE(view.offersAuthenticateToRead());

    view.requestAuthorizedRead();
    view.requestAuthorizedRead(); // pressed twice in a frame: one request
    EXPECT_TRUE(frame(view, reader, 0.016F, true));
    EXPECT_EQ(reader.authorizedReadCount(), 1);
    EXPECT_EQ(view.status(), Platform::EnvironmentReadStatus::Ok);
    for (int i = 0; i < 3; ++i)
    {
        EXPECT_FALSE(frame(view, reader, 0.016F, true)) << "frame " << i; // taken: nothing more starts
    }
    EXPECT_EQ(reader.authorizedReadCount(), 1);
    EXPECT_EQ(reader.readCount(), 1); // the refused read; the authorized one restarted the refresh clock
}

} // namespace
} // namespace App
