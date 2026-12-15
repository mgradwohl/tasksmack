/// @file test_FindHandlesDialogRender.cpp
/// @brief The Find handles dialog on its own, headless (#3067, #3374): Stop ends a search that is still reading, before
/// its other processes are read; and a search some processes refused offers "Search them as administrator", which
/// reads only those, through the reader's authorized read, and lists what it finds. Fake readers: nothing is read
/// from this machine and no password is asked for.

#include "App/Panels/AuthorizeWording.h"
#include "App/Panels/FindHandlesDialog.h"
#include "Domain/HandleSearch.h"
#include "Mocks/MockProbes.h"
#include "Platform/IProcessOpenFiles.h"
#include "Platform/ProcessTypes.h"

#include <gtest/gtest.h>
#include <imgui.h>
#include <imgui_internal.h> // GetTopMostPopupModal(), ImHashStr(), ActivateItemByID()
#include <implot.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <format>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace App
{
namespace
{

using namespace std::chrono_literals;

constexpr int MAX_FRAMES = 500;

/// Reads one open file per process, but holds the first read until release(): a search that is still reading.
class HeldOpenFiles final : public Platform::IProcessOpenFilesReader
{
  public:
    [[nodiscard]] bool hasOpenFiles() const override
    {
        return true;
    }

    [[nodiscard]] Platform::OpenFilesReadResult readOpenFiles(const Platform::ProcessTarget& /*target*/) override
    {
        {
            std::unique_lock lock(m_Mutex);
            ++m_Reads;
            m_Changed.notify_all();
            // Bounded, so a test that fails before it releases can't hang the suite.
            static_cast<void>(m_Changed.wait_for(lock, 10s, [this] { return m_Released; }));
        }
        Platform::OpenFilesReadResult result;
        result.status = Platform::OpenFilesReadStatus::Ok;
        Platform::OpenFile open;
        open.kind = Platform::OpenFileKind::File;
        open.path = "/home/me/report.ods";
        result.files.push_back(std::move(open));
        return result;
    }

    /// Waits until a read has begun.
    bool waitForRead()
    {
        std::unique_lock lock(m_Mutex);
        return m_Changed.wait_for(lock, 10s, [this] { return m_Reads > 0; });
    }

    void release()
    {
        const std::scoped_lock lock(m_Mutex);
        m_Released = true;
        m_Changed.notify_all();
    }

    [[nodiscard]] int reads()
    {
        const std::scoped_lock lock(m_Mutex);
        return m_Reads;
    }

  private:
    std::mutex m_Mutex;
    std::condition_variable m_Changed;
    int m_Reads = 0;
    bool m_Released = false;
};

/// Answers each process with one open file named for it (the second one deleted since it was opened), and holds every
/// read after the first @p answerFirst until release(): a search part-way through its processes.
class PartlyHeldOpenFiles final : public Platform::IProcessOpenFilesReader
{
  public:
    explicit PartlyHeldOpenFiles(int answerFirst) : m_AnswerFirst(answerFirst)
    {}

    [[nodiscard]] bool hasOpenFiles() const override
    {
        return true;
    }

    [[nodiscard]] Platform::OpenFilesReadResult readOpenFiles(const Platform::ProcessTarget& target) override
    {
        {
            std::unique_lock lock(m_Mutex);
            ++m_Reads;
            m_Changed.notify_all();
            static_cast<void>(m_Changed.wait_for(lock, 10s, [this] { return m_Released || m_Reads <= m_AnswerFirst; }));
        }
        Platform::OpenFilesReadResult result;
        result.status = Platform::OpenFilesReadStatus::Ok;
        Platform::OpenFile open;
        open.kind = Platform::OpenFileKind::File;
        open.path = "/home/me/report-" + std::to_string(target.pid) + ".ods";
        open.deleted = target.pid == 101;
        result.files.push_back(std::move(open));
        return result;
    }

    /// Waits until @p count reads have begun.
    bool waitForReads(int count)
    {
        std::unique_lock lock(m_Mutex);
        return m_Changed.wait_for(lock, 10s, [this, count] { return m_Reads >= count; });
    }

    void release()
    {
        const std::scoped_lock lock(m_Mutex);
        m_Released = true;
        m_Changed.notify_all();
    }

  private:
    std::mutex m_Mutex;
    std::condition_variable m_Changed;
    int m_AnswerFirst = 0;
    int m_Reads = 0;
    bool m_Released = false;
};

class FindHandlesDialogRenderTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        m_Context = ImGui::CreateContext();
        m_PlotContext = ImPlot::CreateContext();
        ImGuiIO& io = ImGui::GetIO();
        io.IniFilename = nullptr;
        io.LogFilename = nullptr;
        io.DisplaySize = ImVec2(1280.0F, 800.0F);
        io.DeltaTime = 1.0F / 60.0F;
        io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
        io.BackendFlags |= ImGuiBackendFlags_RendererHasTextures;
        io.Fonts->AddFontDefault();
    }

    void TearDown() override
    {
        m_Dialog.reset(); // its worker joins before the contexts go
        ImPlot::DestroyContext(m_PlotContext);
        ImGui::DestroyContext(m_Context);
    }

    /// One frame with the dialog drawn over a window of its own, and the text it drew.
    std::string frame()
    {
        ImGui::NewFrame();
        ImGui::Begin("##Host", nullptr, ImGuiWindowFlags_NoSavedSettings);
        ImGui::LogToBuffer();
        static_cast<void>(m_Dialog->render([this] { return m_Processes; }));
        std::string text = GImGui->LogBuffer.c_str();
        ImGui::LogFinish();
        ImGui::End();
        ImGui::Render();
        return text;
    }

    /// Opens the dialog, types @p query and presses Enter, as a user does.
    void search(const char* query)
    {
        m_Dialog->open();
        static_cast<void>(frame());
        static_cast<void>(frame());
        ASSERT_NE(ImGui::GetTopMostPopupModal(), nullptr) << "the dialog didn't open";
        ImGui::GetIO().AddInputCharactersUTF8(query);
        static_cast<void>(frame());
        ImGui::GetIO().AddKeyEvent(ImGuiKey_Enter, true);
        static_cast<void>(frame());
        ImGui::GetIO().AddKeyEvent(ImGuiKey_Enter, false);
    }

    /// Clicks the button labelled @p label in the dialog.
    void click(const char* label)
    {
        const ImGuiWindow* dialog = ImGui::GetTopMostPopupModal();
        ASSERT_NE(dialog, nullptr);
        ImGui::ActivateItemByID(ImHashStr(label, 0, dialog->ID));
        static_cast<void>(frame());
    }

    /// Frames until the text drawn contains @p wanted (and not @p unwanted, when given), and that text.
    std::string frameUntil(const std::string& wanted, const std::string& unwanted = {})
    {
        std::string text;
        for (int i = 0; i < MAX_FRAMES; ++i)
        {
            text = frame();
            if (text.contains(wanted) && (unwanted.empty() || !text.contains(unwanted)))
            {
                break;
            }
            std::this_thread::sleep_for(10ms);
        }
        return text;
    }

    std::unique_ptr<FindHandlesDialog> m_Dialog = std::make_unique<FindHandlesDialog>();
    std::vector<Domain::HandleSearch::SearchProcess> m_Processes{
        {.target = {.pid = 100, .startTimeTicks = 1}, .name = "soffice"},
        {.target = {.pid = 200, .startTimeTicks = 2}, .name = "evince"},
    };

  private:
    ImGuiContext* m_Context = nullptr;
    ImPlotContext* m_PlotContext = nullptr;
};

// Stop while the first process is being read: the walk ends before the second is read, the status line says how far
// it got, and Find is offered again.
TEST_F(FindHandlesDialogRenderTest, StopEndsASearchBeforeItsOtherProcessesAreRead)
{
    auto reader = std::make_unique<HeldOpenFiles>();
    HeldOpenFiles& held = *reader;
    m_Dialog->setReaders(std::move(reader), nullptr, {.openFiles = true, .modules = false, .authorize = false});

    search("report");
    ASSERT_TRUE(held.waitForRead()) << "the search never began reading";
    const std::string running = frameUntil("Stop");
    ASSERT_TRUE(running.contains("Searching... 0 of 2 processes")) << running;
    EXPECT_TRUE(m_Dialog->searching());

    click("Stop");
    held.release();
    // Both in one frame: the worker can finish between the query row (Stop) and the status line.
    const std::string text = frameUntil("processes searched", "Stop");
    EXPECT_TRUE(text.contains("1 processes searched")) << text;
    EXPECT_FALSE(text.contains("Stop")) << "Find is offered again: " << text;
    EXPECT_EQ(held.reads(), 1) << "the second process isn't read after Stop";
    EXPECT_FALSE(m_Dialog->searching());
}

// A long search shows what it has found as it goes: after every PUBLISH_EVERY_PROCESSES processes the status line
// and the matches move on while the rest are still being read, and a file deleted since it was opened says so.
TEST_F(FindHandlesDialogRenderTest, ALongSearchShowsItsMatchesAsItGoes)
{
    constexpr int PROCESSES = static_cast<int>(Domain::HandleSearch::PUBLISH_EVERY_PROCESSES) + 4;
    m_Processes.clear();
    for (int i = 0; i < PROCESSES; ++i)
    {
        m_Processes.push_back({.target = {.pid = 100 + i, .startTimeTicks = 1}, .name = "app" + std::to_string(i)});
    }
    constexpr int ANSWERED = static_cast<int>(Domain::HandleSearch::PUBLISH_EVERY_PROCESSES);
    auto reader = std::make_unique<PartlyHeldOpenFiles>(ANSWERED);
    PartlyHeldOpenFiles& held = *reader;
    m_Dialog->setReaders(std::move(reader), nullptr, {.openFiles = true, .modules = false, .authorize = false});

    search("report");
    ASSERT_TRUE(held.waitForReads(ANSWERED + 1)) << "the search never got past the first publication";
    const std::string partway = frameUntil(std::format("{} of {} processes", ANSWERED, PROCESSES));
    EXPECT_TRUE(partway.contains(std::format("Searching... {} of {} processes", ANSWERED, PROCESSES))) << partway;
    EXPECT_TRUE(partway.contains("/home/me/report-100.ods")) << "the matches so far are shown: " << partway;
    EXPECT_TRUE(partway.contains(" (deleted)")) << partway;
    EXPECT_FALSE(partway.contains(std::format("report-{}.ods", 100 + ANSWERED))) << "not read yet: " << partway;
    EXPECT_TRUE(m_Dialog->searching());

    held.release();
    const std::string done = frameUntil(std::format("{} processes searched", PROCESSES));
    EXPECT_TRUE(done.contains(std::format("report-{}.ods", 100 + PROCESSES - 1))) << done;
    EXPECT_FALSE(m_Dialog->searching());
}

// #3893: no thread stays parked after a search ends, and the next search starts one again.
// #4382: the status line is built for a publication, not every frame it is drawn: once the search is done, a hundred
// frames build nothing.
TEST_F(FindHandlesDialogRenderTest, TheStatusLineIsBuiltPerPublicationNotEveryFrame)
{
    auto files = std::make_unique<HeldOpenFiles>();
    HeldOpenFiles& mock = *files;
    mock.release();
    m_Dialog->setReaders(std::move(files), nullptr, {.openFiles = true, .modules = false, .authorize = false});
    search("report");
    for (int i = 0; i < MAX_FRAMES && (m_Dialog->workerRunning() || m_Dialog->searching()); ++i)
    {
        static_cast<void>(frame());
        std::this_thread::sleep_for(10ms);
    }
    ASSERT_FALSE(m_Dialog->searching());
    static_cast<void>(frame()); // the final publication's line
    const std::size_t builds = m_Dialog->statusBuildsForTesting();
    EXPECT_GT(builds, 0U);
    std::string text;
    for (int i = 0; i < 100; ++i)
    {
        text = frame();
    }
    EXPECT_TRUE(text.contains("processes searched")) << text;
    EXPECT_EQ(m_Dialog->statusBuildsForTesting(), builds) << "a hundred frames, the same publication";
}

TEST_F(FindHandlesDialogRenderTest, TheWorkersThreadEndsWhenASearchIsDoneAndANewSearchStartsOneAgain)
{
    // A reader that counts its reads under a lock: the worker thread reads while this one counts. Released up front,
    // so it never holds a read.
    auto files = std::make_unique<HeldOpenFiles>();
    HeldOpenFiles& mock = *files;
    mock.release();
    m_Dialog->setReaders(std::move(files), nullptr, {.openFiles = true, .modules = false, .authorize = false});
    EXPECT_FALSE(m_Dialog->workerRunning()) << "no worker before a first search";

    const auto framesUntilRetired = [this]
    {
        for (int i = 0; i < MAX_FRAMES && (m_Dialog->workerRunning() || m_Dialog->searching()); ++i)
        {
            static_cast<void>(frame());
            std::this_thread::sleep_for(10ms);
        }
    };

    search("report");
    framesUntilRetired();
    EXPECT_FALSE(m_Dialog->searching());
    EXPECT_FALSE(m_Dialog->workerRunning()) << "the search is done and nothing is queued: its thread ends";
    const int firstReads = mock.reads();
    EXPECT_GT(firstReads, 0);

    // The next search still runs, on a thread made for it.
    search("again");
    for (int i = 0; i < MAX_FRAMES && mock.reads() == firstReads; ++i)
    {
        static_cast<void>(frame());
        std::this_thread::sleep_for(10ms);
    }
    EXPECT_GT(mock.reads(), firstReads) << "a later search still runs";
    framesUntilRetired();
    EXPECT_FALSE(m_Dialog->workerRunning());
}

// #4149: a new search after a retire sets the closed worker aside rather than destroying it, since its destructor
// would join the worker's thread on the UI thread (#2731). It is destroyed from a later frame, once the thread has
// returned, so the join waits on nothing.
TEST_F(FindHandlesDialogRenderTest, ANewSearchAfterARetireSetsTheClosedWorkerAsideInsteadOfJoiningItHere)
{
    auto files = std::make_unique<HeldOpenFiles>();
    HeldOpenFiles& mock = *files;
    mock.release();
    m_Dialog->setReaders(std::move(files), nullptr, {.openFiles = true, .modules = false, .authorize = false});

    const auto framesUntilRetired = [this]
    {
        for (int i = 0; i < MAX_FRAMES && (m_Dialog->workerRunning() || m_Dialog->searching()); ++i)
        {
            static_cast<void>(frame());
            std::this_thread::sleep_for(10ms);
        }
    };

    search("report");
    framesUntilRetired();
    ASSERT_FALSE(m_Dialog->workerRunning()) << "the first search is done and its worker closed";
    EXPECT_EQ(m_Dialog->workersRetired(), 0U);

    const int firstReads = mock.reads();
    search("again");
    EXPECT_EQ(m_Dialog->workersRetired(), 1U) << "the closed worker was set aside, not destroyed in the search";
    for (int i = 0; i < MAX_FRAMES && mock.reads() == firstReads; ++i)
    {
        static_cast<void>(frame());
        std::this_thread::sleep_for(10ms);
    }
    EXPECT_GT(mock.reads(), firstReads) << "the new search runs on a new worker";

    framesUntilRetired();
    for (int i = 0; i < MAX_FRAMES && m_Dialog->retiredWorkers() > 0; ++i)
    {
        static_cast<void>(frame());
        std::this_thread::sleep_for(10ms);
    }
    EXPECT_EQ(m_Dialog->retiredWorkers(), 0U) << "the set-aside worker is destroyed once its thread has returned";
}

// #3893: a search that ends while the dialog is closed still frees its thread, without the dialog being reopened.
TEST_F(FindHandlesDialogRenderTest, TheWorkersThreadEndsWhenTheSearchFinishesWithTheDialogClosed)
{
    auto reader = std::make_unique<HeldOpenFiles>();
    HeldOpenFiles& held = *reader;
    m_Dialog->setReaders(std::move(reader), nullptr, {.openFiles = true, .modules = false, .authorize = false});

    search("report");
    ASSERT_TRUE(held.waitForRead()) << "the search never began reading";
    ASSERT_TRUE(m_Dialog->workerRunning());

    ImGui::GetIO().AddKeyEvent(ImGuiKey_Escape, true);
    static_cast<void>(frame());
    ImGui::GetIO().AddKeyEvent(ImGuiKey_Escape, false);
    static_cast<void>(frame());
    static_cast<void>(frame());
    ASSERT_EQ(ImGui::GetTopMostPopupModal(), nullptr) << "the dialog didn't close";
    EXPECT_TRUE(m_Dialog->workerRunning()) << "the search is still reading: its thread stays";

    held.release();
    for (int i = 0; i < MAX_FRAMES && m_Dialog->workerRunning(); ++i)
    {
        static_cast<void>(frame());
        std::this_thread::sleep_for(10ms);
    }
    EXPECT_FALSE(m_Dialog->workerRunning()) << "the search finished with the dialog closed: its thread ends";
}

// A process the OS refused, with a reader that can read as an administrator: the status line counts it and offers the
// administrator's search, which reads only that process, authorized, and lists what it held.
TEST_F(FindHandlesDialogRenderTest, ARefusedProcessIsSearchedAgainAsAnAdministrator)
{
    auto files = std::make_unique<TestMocks::MockProcessOpenFilesReader>();
    Platform::OpenFilesReadResult refused;
    refused.status = Platform::OpenFilesReadStatus::PermissionDenied;
    files->setResult(refused);
    Platform::OpenFilesReadResult granted;
    granted.status = Platform::OpenFilesReadStatus::Ok;
    Platform::OpenFile open;
    open.kind = Platform::OpenFileKind::File;
    open.path = "/srv/data/report.db";
    granted.files.push_back(std::move(open));
    files->setAuthorizedResult(std::move(granted));
    TestMocks::MockProcessOpenFilesReader& mock = *files;
    m_Processes.resize(1);
    const FindHandlesDialog::Capabilities capabilities = FindHandlesDialog::capabilitiesOf(files.get(), nullptr);
    ASSERT_TRUE(capabilities.authorize);
    m_Dialog->setReaders(std::move(files), nullptr, capabilities);

    search("report");
    const std::string refusedText = frameUntil("couldn't be read");
    EXPECT_TRUE(refusedText.contains("1 processes searched \xC2\xB7 0 found \xC2\xB7 1 couldn't be read")) << refusedText;
    ASSERT_TRUE(refusedText.contains(AuthorizeWording::SEARCH_LABEL)) << refusedText;
    EXPECT_EQ(mock.authorizedReadCount(), 0) << "nothing is read as an administrator until asked";

    click(AuthorizeWording::SEARCH_LABEL);
    const std::string text = frameUntil("/srv/data/report.db");
    EXPECT_TRUE(text.contains("/srv/data/report.db")) << text;
    EXPECT_TRUE(text.contains("soffice")) << text;
    EXPECT_EQ(mock.authorizedReadCount(), 1);
    EXPECT_EQ(mock.readCount(), 1) << "the administrator's search reads only what was refused, authorized";
}

} // namespace
} // namespace App
