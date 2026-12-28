/// @file test_ProcessModulesViewRender.cpp
/// @brief The Modules section (#802): its read cadence, sort and filter against a mock reader, the
/// Domain formatting it shows, and its real ImGui render, headless. The text it hands ImGui is
/// captured through ImGui's own logging (LogToBuffer()): nothing read while collapsed, the count in
/// the header, the rows, the Version column only when some module has one, and a muted note instead
/// of a table for a denied or failed read.

#include "App/Panels/ProcessModulesView.h"
#include "App/Panels/SectionCopyButton.h"
#include "Domain/ProcessModules.h"
#include "Mocks/FakeClipboard.h"
#include "Mocks/MockProbes.h"
#include "Platform/IProcessActions.h"
#include "Platform/IProcessModules.h"

#include <gtest/gtest.h>
#include <imgui.h>
#include <imgui_internal.h>

#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <optional>
#include <span>
#include <string>

namespace App
{
namespace
{

using Platform::ModulesReadStatus;
using Platform::ModuleVersion;
using Platform::ProcessModule;

constexpr Platform::ProcessTarget MODULES_RENDER_TARGET{.pid = 4242, .startTimeTicks = 777};

[[nodiscard]] Platform::ModulesReadResult sampleModules(bool withVersions = true)
{
    const auto version = [withVersions](std::uint16_t build) -> std::optional<ModuleVersion>
    {
        return withVersions ? std::optional(ModuleVersion{.major = 10, .minor = 0, .build = build, .revision = 1}) : std::nullopt;
    };
    return {
        .status = ModulesReadStatus::Ok,
        .modules =
            {
                ProcessModule{
                    .path = R"(C:\Apps\App.exe)",
                    .baseAddress = 0x7FF6A0000000,
                    .sizeBytes = 0x52000,
                    .version = std::nullopt,
                    .deleted = false,
                },
                ProcessModule{
                    .path = R"(C:\Windows\System32\ntdll.dll)",
                    .baseAddress = 0x7FF8A1B20000,
                    .sizeBytes = 0x1F8000,
                    .version = version(26100),
                    .deleted = false,
                },
                ProcessModule{
                    .path = "/usr/lib/libgone.so",
                    .baseAddress = 0x1000,
                    .sizeBytes = 0x4000,
                    .version = version(9),
                    .deleted = true,
                },
            },
        .detail = {},
    };
}

TEST(ProcessModulesDomainTest, FormatsNameAddressAndVersion)
{
    EXPECT_EQ(Domain::Modules::fileName(R"(C:\Windows\System32\ntdll.dll)"), "ntdll.dll");
    EXPECT_EQ(Domain::Modules::fileName("/usr/lib/libc.so.6"), "libc.so.6");
    EXPECT_EQ(Domain::Modules::fileName("bare"), "bare");
    EXPECT_EQ(Domain::Modules::formatAddress(0x7FF8A1B20000), "0x7FF8A1B20000");
    EXPECT_EQ(Domain::Modules::formatAddress(0x1000), "0x000000001000");
    EXPECT_EQ(Domain::Modules::formatVersion(ModuleVersion{.major = 10, .minor = 0, .build = 26100, .revision = 4202}), "10.0.26100.4202");
    EXPECT_EQ(Domain::Modules::formatVersion(std::nullopt), "");

    // #4373: a module whose file isn't on a local drive says its version wasn't read, rather than that it has none.
    ProcessModule remote{.path = R"(\\server\share\a.dll)", .baseAddress = 1, .sizeBytes = 2, .version = std::nullopt, .deleted = false};
    EXPECT_EQ(Domain::Modules::versionText(remote), "");
    remote.versionNotRead = true;
    EXPECT_EQ(Domain::Modules::versionText(remote), Domain::Modules::VERSION_NOT_READ);
    remote.version = ModuleVersion{.major = 1, .minor = 2, .build = 3, .revision = 4};
    remote.versionNotRead = false;
    EXPECT_EQ(Domain::Modules::versionText(remote), "1.2.3.4");
}

TEST(ProcessModulesViewTest, ReadsOnlyWhileOpenAndAtTheRefreshCadence)
{
    ProcessModulesView view;
    TestMocks::MockProcessModulesReader reader;
    reader.setResult(sampleModules());

    EXPECT_FALSE(view.update(&reader, MODULES_RENDER_TARGET, 10.0F)); // never drawn open: never read
    view.markDrawnOpen();
    EXPECT_TRUE(view.update(&reader, MODULES_RENDER_TARGET, 0.0F));
    view.finishPendingRead(MODULES_RENDER_TARGET);
    EXPECT_TRUE(view.hasRead());
    EXPECT_EQ(view.rows().size(), 3U);

    view.markDrawnOpen();
    EXPECT_FALSE(view.update(&reader, MODULES_RENDER_TARGET, 1.0F)); // not yet due
    view.markDrawnOpen();
    EXPECT_TRUE(view.update(&reader, MODULES_RENDER_TARGET, 2.5F)); // PROCESS_MODULES_REFRESH_MS since the last read
    view.finishPendingRead(MODULES_RENDER_TARGET);
    EXPECT_EQ(reader.readCount(), 2);

    // A new selection drops the rows and reads again as soon as it is shown.
    view.onSelectionChanged();
    EXPECT_FALSE(view.hasRead());
    EXPECT_TRUE(view.rows().empty());
    view.markDrawnOpen();
    EXPECT_TRUE(view.update(&reader, MODULES_RENDER_TARGET, 0.0F));
    view.finishPendingRead(MODULES_RENDER_TARGET);
    EXPECT_EQ(reader.readCount(), 3);
}

TEST(ProcessModulesViewTest, DropsAReadForAPreviousSelection)
{
    ProcessModulesView view;
    TestMocks::MockProcessModulesReader reader;
    reader.setResult(sampleModules());
    view.markDrawnOpen();
    ASSERT_TRUE(view.update(&reader, MODULES_RENDER_TARGET, 0.0F));
    view.onSelectionChanged();
    view.finishPendingRead(MODULES_RENDER_TARGET);
    EXPECT_FALSE(view.hasRead());
}

TEST(ProcessModulesViewTest, SortsByNameByDefaultAndByAnyColumn)
{
    ProcessModulesView view;
    view.applyResult(sampleModules());
    ASSERT_EQ(view.rows().size(), 3U);
    EXPECT_EQ(view.rows()[0].name, "App.exe"); // case-insensitive: "App" < "libgone" < "ntdll"
    EXPECT_EQ(view.rows()[1].name, "libgone.so (deleted)");
    EXPECT_EQ(view.rows()[2].name, "ntdll.dll");

    view.setSort(Detail::ModulesColumn::Size, false);
    EXPECT_EQ(view.rows()[0].name, "ntdll.dll");
    view.setSort(Detail::ModulesColumn::Base, true);
    EXPECT_EQ(view.rows()[0].name, "libgone.so (deleted)");
    view.setSort(Detail::ModulesColumn::Version, true); // no version first
    EXPECT_EQ(view.rows()[0].name, "App.exe");
    EXPECT_EQ(view.rows()[1].version, "10.0.9.1");
}

// #1395: each read that didn't succeed has its own line; the view reports the status it holds; and the
// Path column sorts by the full path.
TEST(ProcessModulesViewTest, StatusLinesAndThePathSort)
{
    EXPECT_TRUE(Detail::modulesStatusText(ModulesReadStatus::Ok).empty());
    EXPECT_EQ(Detail::modulesStatusText(ModulesReadStatus::ProcessExited), "Process exited");
    EXPECT_EQ(Detail::modulesStatusText(ModulesReadStatus::Unsupported), "Not available on this platform");
    EXPECT_EQ(Detail::modulesStatusText(ModulesReadStatus::IdentityUnknown), "Not available for this process");

    ProcessModulesView view;
    view.applyResult(sampleModules());
    EXPECT_EQ(view.status(), ModulesReadStatus::Ok);
    view.setSort(Detail::ModulesColumn::Path, true);
    ASSERT_EQ(view.rows().size(), 3U);
    EXPECT_EQ(view.rows()[0].name, "libgone.so (deleted)"); // "/usr/..." < "C:\..."
    view.setSort(Detail::ModulesColumn::Path, false);
    EXPECT_EQ(view.rows()[2].name, "libgone.so (deleted)");
}

TEST(ProcessModulesViewTest, FiltersByNameOrPathIgnoringCase)
{
    ProcessModulesView view;
    view.applyResult(sampleModules());
    view.setFilter("SYSTEM32");
    std::span<const std::size_t> visible = view.filteredRows();
    ASSERT_EQ(visible.size(), 1U);
    EXPECT_EQ(view.rows()[visible[0]].name, "ntdll.dll");
    view.setFilter("");
    visible = view.filteredRows();
    EXPECT_EQ(visible.size(), 3U);
}

class ProcessModulesViewRenderTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        m_Context = ImGui::CreateContext();
        m_Clipboard.install(); // not the shared system clipboard (#5380)
        ImGuiIO& io = ImGui::GetIO();
        io.IniFilename = nullptr;
        io.LogFilename = nullptr;
        io.DisplaySize = ImVec2(1200.0F, 800.0F);
        io.DeltaTime = 1.0F / 60.0F;
        io.BackendFlags |= ImGuiBackendFlags_RendererHasTextures; // no renderer: ImGui owns the atlas
        io.Fonts->AddFontDefault();
    }

    void TearDown() override
    {
        ImGui::DestroyContext(m_Context);
    }

    /// Renders one frame of @p view with its header held @p open (none: as the user left it), and returns all the
    /// text it drew.
    static std::string renderAndCapture(ProcessModulesView& view, bool hasModules, std::optional<bool> open = true)
    {
        std::string captured;
        ImGui::NewFrame();
        ImGui::SetNextWindowPos(ImVec2(0.0F, 0.0F));
        ImGui::SetNextWindowSize(ImVec2(1200.0F, 800.0F));
        ImGui::Begin("Details", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoSavedSettings);
        ImGui::LogToBuffer();
        if (open.has_value())
        {
            ImGui::SetNextItemOpen(*open, ImGuiCond_Always);
        }
        view.render(hasModules);
        captured = GImGui->LogBuffer.c_str();
        ImGui::LogFinish();
        ImGui::End();
        ImGui::Render();
        return captured;
    }

  private:
    TestMocks::FakeClipboard m_Clipboard;
    ImGuiContext* m_Context = nullptr;
};

TEST_F(ProcessModulesViewRenderTest, DrawsNothingWithoutSupportAndNothingReadWhileCollapsed)
{
    ProcessModulesView view;
    EXPECT_FALSE(renderAndCapture(view, false).contains("Modules"));

    TestMocks::MockProcessModulesReader reader;
    for (int i = 0; i < 3; ++i)
    {
        static_cast<void>(view.update(&reader, MODULES_RENDER_TARGET, 10.0F));
        EXPECT_TRUE(renderAndCapture(view, true, false).contains("Modules"));
    }
    EXPECT_EQ(reader.readCount(), 0);
}

TEST_F(ProcessModulesViewRenderTest, EmptyState)
{
    ProcessModulesView view;
    EXPECT_TRUE(renderAndCapture(view, true).contains("Reading..."));
    view.applyResult({.status = ModulesReadStatus::Ok, .modules = {}, .detail = {}});
    const std::string text = renderAndCapture(view, true);
    EXPECT_TRUE(text.contains("Modules (0)"));
    EXPECT_TRUE(text.contains("No modules loaded"));
}

TEST_F(ProcessModulesViewRenderTest, AccessDeniedAndFailedShowANoteNotATable)
{
    ProcessModulesView view;
    view.applyResult({.status = ModulesReadStatus::PermissionDenied, .modules = {}, .detail = {}});
    std::string text = renderAndCapture(view, true);
    EXPECT_TRUE(text.contains("Access denied"));
    EXPECT_FALSE(text.contains("NAME"));
    EXPECT_FALSE(text.contains("Modules (")); // no count: nothing was listed

    view.applyResult({.status = ModulesReadStatus::Failed, .modules = {}, .detail = "Only part of a request was completed."});
    text = renderAndCapture(view, true);
    EXPECT_TRUE(text.contains("Could not be read: Only part of a request was completed."));
}

TEST_F(ProcessModulesViewRenderTest, PopulatedShowsTheCountColumnsAndRows)
{
    ProcessModulesView view;
    view.applyResult(sampleModules());
    std::string text = renderAndCapture(view, true);
    EXPECT_TRUE(text.contains("Modules (3)"));
    for (const char* expected :
         {"NAME", "VERSION", "BASE", "SIZE", "PATH", "ntdll.dll", "10.0.26100.1", "0x7FF8A1B20000", R"(C:\Apps\App.exe)"})
    {
        EXPECT_TRUE(text.contains(expected)) << expected;
    }

    // No module with a version (Linux): no Version column.
    view.applyResult(sampleModules(false));
    text = renderAndCapture(view, true);
    EXPECT_FALSE(text.contains("VERSION"));
    EXPECT_TRUE(text.contains("libgone.so (deleted)"));

    // #4373: a module whose version wasn't read (its file is on a network share) keeps the column, and says so.
    Platform::ModulesReadResult remote = sampleModules(false);
    remote.modules[0].versionNotRead = true;
    view.applyResult(remote);
    text = renderAndCapture(view, true);
    EXPECT_TRUE(text.contains("VERSION"));
    EXPECT_TRUE(text.contains(Domain::Modules::VERSION_NOT_READ));

    view.setFilter("no-such-module");
    EXPECT_TRUE(renderAndCapture(view, true).contains("No modules match the filter"));
}

// #4033: the open section's Copy puts every row on the clipboard in the order shown, tab-separated under the column
// names. There is no button with nothing to copy.
TEST_F(ProcessModulesViewRenderTest, CopyPutsEveryRowOnTheClipboard)
{
    const std::string expected = "NAME\tVERSION\tBASE\tSIZE\tPATH\n"
                                 "App.exe\t\t0x7FF6A0000000\t";
    ProcessModulesView view;
    ImGui::SetClipboardText("");
    const auto pressCopy = [&]
    {
        const ImGuiWindow* window = nullptr;
        for (const ImGuiWindow* candidate : GImGui->Windows)
        {
            if (candidate->StateStorage.GetInt(ImHashStr("###ProcessModules", 0, candidate->ID), 0) != 0)
            {
                window = candidate;
            }
        }
        ASSERT_NE(window, nullptr);
        ImGui::ActivateItemByID(ImHashStr(SectionCopyButton::LABEL, 0, ImHashStr("Modules", 0, window->ID)));
        static_cast<void>(renderAndCapture(view, true));
        static_cast<void>(renderAndCapture(view, true));
    };
    view.applyResult({.status = ModulesReadStatus::PermissionDenied, .modules = {}, .detail = {}});
    EXPECT_FALSE(renderAndCapture(view, true).contains(SectionCopyButton::LABEL));

    view.applyResult(sampleModules());
    view.setFilter("ntdll"); // what the filter hides is copied too, as on the System tab
    EXPECT_TRUE(renderAndCapture(view, true).contains(SectionCopyButton::LABEL));
    pressCopy();
    const std::string copied = ImGui::GetClipboardText();
    EXPECT_EQ(copied, view.copyText());
    EXPECT_TRUE(copied.starts_with(expected)) << copied;
    EXPECT_TRUE(copied.contains("\nntdll.dll\t10.0.26100.1\t0x7FF8A1B20000\t")) << copied;
    EXPECT_TRUE(copied.contains("\t/usr/lib/libgone.so\n")) << copied;

    view.applyResult(sampleModules(false)); // Linux: no Version column on screen, so none in the copy
    EXPECT_TRUE(view.copyText().starts_with("NAME\tBASE\tSIZE\tPATH\n")) << view.copyText();
}

// #4033: the button lies over the header, which takes clicks of its own. A real click on it copies and leaves the
// section open; one elsewhere on the header still closes it.
TEST_F(ProcessModulesViewRenderTest, ClickingCopyDoesNotCloseTheSection)
{
    ProcessModulesView view;
    view.applyResult(sampleModules());
    const auto frame = [&view]
    {
        return renderAndCapture(view, true, std::nullopt);
    };
    static_cast<void>(renderAndCapture(view, true)); // opened once, then left to the clicks
    ASSERT_TRUE(frame().contains("ntdll.dll"));

    const ImGuiStyle& style = ImGui::GetStyle();
    const float headerMiddle = style.WindowPadding.y + (ImGui::GetFrameHeight() * 0.5F);
    const auto click = [&frame](float x, float y)
    {
        ImGuiIO& io = ImGui::GetIO();
        io.AddMousePosEvent(x, y);
        static_cast<void>(frame());
        static_cast<void>(frame()); // an overlapped item gives up its hover a frame later
        io.AddMouseButtonEvent(ImGuiMouseButton_Left, true);
        static_cast<void>(frame());
        io.AddMouseButtonEvent(ImGuiMouseButton_Left, false);
        static_cast<void>(frame());
        static_cast<void>(frame());
    };
    ImGui::SetClipboardText("");
    click(ImGui::GetIO().DisplaySize.x - style.WindowPadding.x - 10.0F, headerMiddle);
    EXPECT_EQ(std::string(ImGui::GetClipboardText()), view.copyText());
    EXPECT_TRUE(frame().contains("ntdll.dll")) << "still open";

    ImGui::SetClipboardText("");
    click(ImGui::GetIO().DisplaySize.x * 0.5F, headerMiddle);
    EXPECT_STREQ(ImGui::GetClipboardText(), "");
    EXPECT_FALSE(frame().contains("ntdll.dll")) << "the rest of the header still closes it";
}

// #2403: a list the administrator helper cut to fit its reply says so, and a whole one doesn't.
TEST_F(ProcessModulesViewRenderTest, ACutListSaysSo)
{
    ProcessModulesView view;
    Platform::ModulesReadResult result = sampleModules();
    view.applyResult(result);
    EXPECT_FALSE(renderAndCapture(view, true).contains("Showing the first"));
    result.truncated = true;
    view.applyResult(result);
    EXPECT_TRUE(renderAndCapture(view, true).contains("Showing the first 3 modules"));
    view.onSelectionChanged();
    view.applyResult(sampleModules());
    EXPECT_FALSE(renderAndCapture(view, true).contains("Showing the first"));
}

// #2309: a refused read offers "Authenticate to read", which reads as the administrator.
TEST(ProcessModulesViewTest, ARefusedReadOffersAuthenticateToRead)
{
    ProcessModulesView view;
    TestMocks::MockProcessModulesReader reader;
    reader.setResult({.status = Platform::ModulesReadStatus::PermissionDenied, .modules = {}, .detail = {}});
    view.markDrawnOpen();
    ASSERT_TRUE(view.update(&reader, MODULES_RENDER_TARGET, 0.0F));
    view.finishPendingRead(MODULES_RENDER_TARGET);
    static_cast<void>(view.update(&reader, MODULES_RENDER_TARGET, 0.0F)); // takes in what the reader can do
    EXPECT_FALSE(view.offersAuthenticateToRead());                        // the mock can't read as an administrator yet

    reader.setAuthorizedResult({
        .status = Platform::ModulesReadStatus::Ok,
        .modules = {{.path = "/usr/lib/libc.so.6", .baseAddress = 0x7f00, .sizeBytes = 4096, .version = std::nullopt, .deleted = false}},
        .detail = {},
    });
    static_cast<void>(view.update(&reader, MODULES_RENDER_TARGET, 0.0F));
    ASSERT_TRUE(view.offersAuthenticateToRead());
    view.requestAuthorizedRead();
    EXPECT_TRUE(view.update(&reader, MODULES_RENDER_TARGET, 0.0F));
    view.finishPendingRead(MODULES_RENDER_TARGET);
    EXPECT_EQ(reader.authorizedReadCount(), 1);
    EXPECT_EQ(view.status(), Platform::ModulesReadStatus::Ok);
    EXPECT_FALSE(view.offersAuthenticateToRead());
}

// #2567: the request goes through the read the sections share (LazyBackgroundRead::requestAuthorized()),
// and one update() takes it: readAuthorized() runs exactly once, however often the button was pressed in
// the frame, and the frames after it start nothing until the refresh is due.
TEST(ProcessModulesViewTest, AnAuthorizeRequestStartsOneAuthorizedReadOnly)
{
    ProcessModulesView view;
    TestMocks::MockProcessModulesReader reader;
    reader.setResult({.status = Platform::ModulesReadStatus::PermissionDenied, .modules = {}, .detail = {}});
    reader.setAuthorizedResult({.status = Platform::ModulesReadStatus::Ok, .modules = {}, .detail = {}});
    view.markDrawnOpen();
    ASSERT_TRUE(view.update(&reader, MODULES_RENDER_TARGET, 0.0F));
    view.finishPendingRead(MODULES_RENDER_TARGET);
    ASSERT_TRUE(view.offersAuthenticateToRead());

    view.requestAuthorizedRead();
    view.requestAuthorizedRead(); // pressed twice in a frame: one request
    EXPECT_TRUE(view.update(&reader, MODULES_RENDER_TARGET, 0.0F));
    view.finishPendingRead(MODULES_RENDER_TARGET);
    EXPECT_EQ(reader.authorizedReadCount(), 1);
    EXPECT_EQ(view.status(), Platform::ModulesReadStatus::Ok);
    for (int i = 0; i < 3; ++i)
    {
        view.markDrawnOpen();
        EXPECT_FALSE(view.update(&reader, MODULES_RENDER_TARGET, 0.0F)) << "frame " << i; // taken: nothing more starts
    }
    EXPECT_EQ(reader.authorizedReadCount(), 1);
    EXPECT_EQ(reader.readCount(), 1); // the refused read; the authorized one restarted the refresh clock
}

} // namespace
} // namespace App
