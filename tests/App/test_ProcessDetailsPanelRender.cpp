/// @file test_ProcessDetailsPanelRender.cpp
/// @brief The Process Details panel as a whole (#1546), run headless with mock actions and readers
/// through its injectable constructor: nothing selected, a selected process's Overview (identity,
/// runtime, actions, the optional sections, the charts once it has history), the tab a selection asks
/// for, a process that leaves the list, and an inactive panel drawing nothing. The Actions block's
/// dialogs stay submitted whatever the pane shows: a confirm closes when its process exits or another is
/// selected, and a dump in flight keeps its progress and then shows its result (#2117). The I/O slider
/// follows capabilities that change after construction, as Realtime does once the helper connects (#2407).

#include "App/ActiveTabChangedEvent.h"
#include "App/MainTabId.h"
#include "App/Panels/PriorityChangesInFlight.h"
#include "App/Panels/ProcessActionsView.h"
#include "App/Panels/ProcessDetailsCharts.h"
#include "App/Panels/ProcessDetailsPanel.h"
#include "App/Panels/ProcessDetailsPanel_ActionHelpers.h"
#include "App/Panels/ProcessDumpView.h"
#include "App/Panels/ProcessIoPriorityView.h"
#include "App/Panels/ProcessOverviewCard.h"
#include "App/Panels/ProcessPriorityView.h"
#include "App/Panels/ProcessSignatureText.h"
#include "App/Panels/SectionCopyButton.h"
#include "App/SelectOverride.h"
#include "Core/ApplicationEvents.h"
#include "Core/Event.h"
#include "Domain/CrashHistory.h"
#include "Domain/ProcessSnapshot.h"
#include "Domain/ServiceModel.h"
#ifdef _WIN32
#include "Mocks/FakeBroker.h" // the helper's decorator is Windows only (#3784)
#endif
#include "Mocks/FakeClipboard.h"
#include "Mocks/MockProbes.h"
#ifdef _WIN32
#include "Platform/BrokeredProcessActions.h"
#endif
#include "Platform/CpuAffinity.h"
#include "Platform/IProcessActions.h"
#include "Platform/IServiceProbe.h"
#include "Platform/ISystemInfoProbe.h"
#include "Platform/ImageSignature.h"
#include "Platform/IoPriorityTypes.h"
#include "Platform/ProcessTypes.h"
#include "Platform/SchedPolicy.h"
#include "UI/Format.h"
#include "UI/IconsFontAwesome6.h"

#include <gtest/gtest.h>
#include <imgui.h>
#include <imgui_internal.h>
#include <implot.h>
#include <implot_internal.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <iterator>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace App
{
namespace
{

constexpr float DETAILS_DISPLAY_WIDTH = 1600.0F;
constexpr float DETAILS_DISPLAY_HEIGHT = 1200.0F;
constexpr std::int32_t PID = 4242;
constexpr std::uint64_t START_TICKS = 777;

/// One sample holding a single process: "server", PID 4242, at @p seconds with @p cpuPercent.
[[nodiscard]] Domain::ProcessSample sampleAt(double seconds, double cpuPercent)
{
    auto snapshot = std::make_shared<Domain::ProcessSnapshot>();
    snapshot->pid = PID;
    snapshot->parentPid = 1;
    snapshot->startTimeTicks = START_TICKS;
    snapshot->uniqueKey = 99;
    snapshot->name = "server";
    snapshot->command = "/usr/bin/server --port 8080";
    snapshot->user = "svc";
    snapshot->displayState = "Running";
    snapshot->threadCount = 4;
    snapshot->handleCount = 12;
    snapshot->cpuPercent = cpuPercent;
    snapshot->cpuUserPercent = cpuPercent * 0.75;
    snapshot->cpuSystemPercent = cpuPercent * 0.25;
    snapshot->memoryBytes = std::uint64_t{64} << 20U;
    snapshot->virtualBytes = std::uint64_t{512} << 20U;
    snapshot->cpuTimeSeconds = seconds;

    Domain::ProcessSample sample;
    sample.snapshot = std::move(snapshot);
    sample.version = static_cast<std::uint64_t>(seconds) + 1;
    sample.sampleTimeSeconds = seconds;
    return sample;
}

/// A sample with no processes at all: the selected one has exited.
[[nodiscard]] Domain::ProcessSample emptySampleAt(double seconds)
{
    Domain::ProcessSample sample;
    sample.version = static_cast<std::uint64_t>(seconds) + 1;
    sample.sampleTimeSeconds = seconds;
    return sample;
}

class ProcessDetailsPanelRenderTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        m_ImGui = ImGui::CreateContext();
        m_ImPlot = ImPlot::CreateContext();
        m_Clipboard.install(); // not the shared system clipboard (#4066)
        ImGuiIO& io = ImGui::GetIO();
        io.IniFilename = nullptr;
        io.LogFilename = nullptr;
        io.DisplaySize = ImVec2(DETAILS_DISPLAY_WIDTH, DETAILS_DISPLAY_HEIGHT);
        io.DeltaTime = 1.0F / 60.0F;
        io.BackendFlags |= ImGuiBackendFlags_RendererHasTextures;
        io.BackendFlags |= ImGuiBackendFlags_RendererHasVtxOffset;
        io.Fonts->AddFontDefault();
    }

    void TearDown() override
    {
        ImPlot::DestroyContext(m_ImPlot);
        ImGui::DestroyContext(m_ImGui);
    }

    /// A panel with mock actions and environment, connections, modules and security readers, shown as
    /// the active tab.
    [[nodiscard]] static std::unique_ptr<ProcessDetailsPanel> activePanel()
    {
        auto actions = std::make_unique<TestMocks::MockProcessActions>();
        Platform::ProcessActionCapabilities caps;
        caps.canTerminate = true;
        caps.canKill = true;
        actions->setCapabilities(caps);
        auto panel = std::make_unique<ProcessDetailsPanel>(std::move(actions),
                                                           std::make_unique<TestMocks::MockProcessEnvironmentReader>(),
                                                           std::make_unique<TestMocks::MockProcessConnectionsReader>(),
                                                           std::make_unique<TestMocks::MockProcessModulesReader>(),
                                                           std::make_unique<TestMocks::MockProcessSecurityReader>());
        App::ActiveTabChangedEvent shown(App::MainTab::ProcessDetails);
        panel->onEvent(shown);
        return panel;
    }

    /// One frame of a window filling the display, drawing @p panel's content, and the text it drew.
    [[nodiscard]] static std::string renderAndCapture(ProcessDetailsPanel& panel)
    {
        std::string captured;
        ImGui::NewFrame();
        ImGui::SetNextWindowPos(ImVec2(0.0F, 0.0F));
        ImGui::SetNextWindowSize(ImVec2(DETAILS_DISPLAY_WIDTH, DETAILS_DISPLAY_HEIGHT));
        ImGui::Begin("Shell", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoSavedSettings);
        ImGui::LogToBuffer();
        panel.renderContent();
        captured = GImGui->LogBuffer.c_str();
        ImGui::LogFinish();
        ImGui::End();
        ImGui::Render();
        return captured;
    }

  private:
    TestMocks::FakeClipboard m_Clipboard;
    ImGuiContext* m_ImGui = nullptr;
    ImPlotContext* m_ImPlot = nullptr;
};

// #2475: a setuid program run by another user says who started it beside who it runs as; others don't.
TEST_F(ProcessDetailsPanelRenderTest, ASetuidProcessSaysWhoStartedIt)
{
    const auto panel = activePanel();
    panel->setSelectedPid(PID, START_TICKS);
    const std::vector plain{sampleAt(0.0, 10.0)};
    panel->updateWithSamples(plain, 1.0F);
    static_cast<void>(renderAndCapture(*panel));
    EXPECT_FALSE(renderAndCapture(*panel).contains("Started by"));

    Domain::ProcessSample setuid = sampleAt(1.0, 10.0);
    const auto snapshot = std::make_shared<Domain::ProcessSnapshot>(*setuid.snapshot);
    snapshot->user = "root";
    snapshot->realUser = "alice";
    setuid.snapshot = snapshot;
    const std::vector samples{setuid};
    panel->updateWithSamples(samples, 1.0F);
    static_cast<void>(renderAndCapture(*panel));
    const std::string text = renderAndCapture(*panel);
    EXPECT_TRUE(text.contains("Started by")) << text;
    EXPECT_TRUE(text.contains("alice")) << text;
}

// #3328: the User row writes the owner's domain wherever the probe read one (Windows), so PC\alice and
// CORP\alice never look alike; with none (Linux) it is the user name alone, and "-" when unread.
TEST_F(ProcessDetailsPanelRenderTest, TheUserRowWritesTheOwnersDomainWhenKnown)
{
    const auto panel = activePanel();
    panel->setSelectedPid(PID, START_TICKS);
    const auto showOwner = [&panel](double at, std::string domain, std::string user)
    {
        Domain::ProcessSample sample = sampleAt(at, 10.0);
        const auto snapshot = std::make_shared<Domain::ProcessSnapshot>(*sample.snapshot);
        snapshot->user = std::move(user);
        snapshot->userDomain = std::move(domain);
        sample.snapshot = snapshot;
        const std::vector samples{sample};
        panel->updateWithSamples(samples, 1.0F);
        static_cast<void>(renderAndCapture(*panel));
        return renderAndCapture(*panel);
    };

    std::string text = showOwner(0.0, "CORP", "alice");
    EXPECT_TRUE(text.contains("CORP\\alice")) << text;

    text = showOwner(1.0, "", "alice");
    EXPECT_TRUE(text.contains("alice")) << text;
    EXPECT_FALSE(text.contains("\\alice")) << text;

    text = showOwner(2.0, "CORP", ""); // A domain with no user name is no account to write
    EXPECT_FALSE(text.contains("CORP")) << text;
}

TEST_F(ProcessDetailsPanelRenderTest, NothingSelectedSaysSo)
{
    const auto panel = activePanel();
    EXPECT_TRUE(renderAndCapture(*panel).contains("No process selected"));
}

// #3156: while the hidden window draws no frames, ShellPanels::updateWhileHidden() hands the selected
// process's samples to takeSamples() alone. Each one reaches the pane, as through updateWithSamples(),
// so the next frame draws them; an exit is noticed the same way.
TEST_F(ProcessDetailsPanelRenderTest, SamplesTakenWithoutAFrameAreTheOnesTheNextFrameShows)
{
    const auto panel = activePanel();
    const std::vector before{sampleAt(0.0, 10.0)};
    panel->takeSamples(before); // nothing selected yet: nothing taken
    EXPECT_EQ(panel->lastSampleVersion(), 0U);
    EXPECT_EQ(panel->displayedSnapshot(), nullptr);

    panel->setSelectedPid(PID, START_TICKS);
    for (int second = 0; second < 5; ++second)
    {
        const std::vector samples{sampleAt(static_cast<double>(second), 10.0 + second)};
        panel->takeSamples(samples);
    }
    EXPECT_EQ(panel->lastSampleVersion(), 5U);
    ASSERT_NE(panel->displayedSnapshot(), nullptr);
    EXPECT_DOUBLE_EQ(panel->displayedSnapshot()->cpuTimeSeconds, 4.0);
    EXPECT_TRUE(panel->showsRunningProcess());

    // The next frame has nothing new to take, and draws the charts from what was taken.
    panel->updateWithSamples({}, 1.0F);
    static_cast<void>(renderAndCapture(*panel));
    const std::string text = renderAndCapture(*panel);
    EXPECT_TRUE(text.contains("CPU")) << text;
    EXPECT_GE(ImPlot::GetCurrentContext()->Plots.GetBufSize(), 2);

    const std::vector exited{emptySampleAt(5.0)};
    panel->takeSamples(exited);
    EXPECT_EQ(panel->lastSampleVersion(), 6U);
    EXPECT_FALSE(panel->showsRunningProcess());
}

TEST_F(ProcessDetailsPanelRenderTest, ASelectedProcessShowsItsOverview)
{
    const auto panel = activePanel();
    panel->setSelectedPid(PID, START_TICKS);
    for (int second = 0; second < 5; ++second)
    {
        const std::vector samples{sampleAt(static_cast<double>(second), 10.0 + second)};
        panel->updateWithSamples(samples, 1.0F);
    }
    static_cast<void>(renderAndCapture(*panel));
    const std::string text = renderAndCapture(*panel);

    EXPECT_TRUE(text.contains("Overview")) << text;
    EXPECT_TRUE(text.contains("Identity")) << text;
    EXPECT_TRUE(text.contains("server")) << text;
    EXPECT_TRUE(text.contains("4242")) << text;
    EXPECT_TRUE(text.contains("svc")) << text;
    EXPECT_TRUE(text.contains("Runtime")) << text;
    EXPECT_TRUE(text.contains("Actions")) << text;
    // Each injected reader's section, collapsed until opened.
    EXPECT_TRUE(text.contains("Environment")) << text;
    EXPECT_TRUE(text.contains("Connections")) << text;
    EXPECT_TRUE(text.contains("Modules")) << text;
    EXPECT_TRUE(text.contains("Security")) << text;
    // The charts once the process has history.
    EXPECT_TRUE(text.contains("CPU")) << text;
    EXPECT_TRUE(text.contains("Memory")) << text;
    EXPECT_GE(ImPlot::GetCurrentContext()->Plots.GetBufSize(), 2);
}

// #4034: the Identity and Runtime cards' Copy puts the card's rows on the clipboard as text, a
// "label: value" line each under the card's title, as System Information's section Copy does.
TEST_F(ProcessDetailsPanelRenderTest, EachInfoCardsCopyPutsItsRowsOnTheClipboard)
{
    const auto panel = activePanel();
    panel->setSelectedPid(PID, START_TICKS);
    const std::vector samples{sampleAt(1.0, 10.0)};
    panel->updateWithSamples(samples, 1.0F);
    static_cast<void>(renderAndCapture(*panel));
    static_cast<void>(renderAndCapture(*panel));

    const auto pressCopyIn = [&](std::string_view card) -> std::string
    {
        ImGui::SetClipboardText("");
        const ImGuiWindow* window = nullptr;
        for (const ImGuiWindow* candidate : GImGui->Windows)
        {
            if (std::string_view(candidate->Name).contains(card))
            {
                window = candidate;
            }
        }
        if (window == nullptr)
        {
            ADD_FAILURE() << "no card window named " << card;
            return {};
        }
        ImGui::ActivateItemByID(ImHashStr(SectionCopyButton::LABEL, 0, window->ID));
        static_cast<void>(renderAndCapture(*panel));
        static_cast<void>(renderAndCapture(*panel));
        const char* clipboard = ImGui::GetClipboardText();
        return clipboard != nullptr ? std::string(clipboard) : std::string{};
    };

    const std::string identity = pressCopyIn("BasicInfoLeft");
    EXPECT_TRUE(identity.starts_with("Identity\nName: server\nPID: 4242\n")) << identity;
    EXPECT_TRUE(identity.contains("\nUser: svc\n")) << identity;
    EXPECT_FALSE(identity.contains("Threads:")) << "Runtime's rows stay out: " << identity;

    const std::string runtime = pressCopyIn("BasicInfoRight");
    EXPECT_TRUE(runtime.starts_with("Runtime\nState: ")) << runtime;
    EXPECT_TRUE(runtime.contains("\nThreads: ")) << runtime;
    EXPECT_FALSE(runtime.contains("PID:")) << "Identity's rows stay out: " << runtime;
}

// #4034: a card's copied text is its title, then each row's label and value, whole (a clipped value too).
TEST(ProcessOverviewCardTest, CardTextIsTheTitleAndALabelValueLinePerRow)
{
    struct Row
    {
        std::string_view label;
        std::string_view value;
    };
    const std::array rows{
        Row{.label = "Name", .value = "server"},
        Row{.label = "Affinity", .value = "0-3, 8-11, 16-19, 24-27, 32-35, 40-43"},
        Row{.label = "Empty", .value = ""},
    };
    EXPECT_EQ(ProcessOverviewCard::cardText("Identity", rows),
              "Identity\nName: server\nAffinity: 0-3, 8-11, 16-19, 24-27, 32-35, 40-43\nEmpty: \n");
    EXPECT_EQ(ProcessOverviewCard::cardText("Runtime", std::array<Row, 0>{}), "Runtime\n");
}

// #1926: the Details tab is named after the process; with several processes selected in the table,
// often some of one name, it gives the PID too, so it says which of them it shows.
TEST_F(ProcessDetailsPanelRenderTest, TheTabLabelNamesThePidWhileSeveralAreSelected)
{
    const auto panel = activePanel();
    EXPECT_EQ(panel->tabLabel(), "Select a process");
    panel->setSelectedPid(PID, START_TICKS);
    const std::vector samples{sampleAt(0.0, 10.0)};
    panel->updateWithSamples(samples, 1.0F);
    panel->setSelectionCount(1);
    EXPECT_EQ(panel->tabLabel(), "server");
    panel->setSelectionCount(3);
    EXPECT_EQ(panel->tabLabel(), "server (PID 4242)");
    EXPECT_EQ(panel->tabLabel(), "server (PID 4242)"); // Asked again, the same text
    panel->setSelectionCount(1);
    EXPECT_EQ(panel->tabLabel(), "server");
}

// #3817: every optional row at once, on both tables. Each is full then (ten rows), and an eleventh would trip
// InfoRows::add()'s assert here rather than vanish without a trace.
TEST_F(ProcessDetailsPanelRenderTest, TheInfoTablesHoldEveryOptionalRow)
{
    const auto panel = activePanel();
    Platform::ProcessCapabilities caps;
    caps.hasSignature = true;
    caps.hasCpuAffinity = true;
    panel->setProcessCapabilities(caps);
    panel->setSelectedPid(PID, START_TICKS);
    panel->setAppMembership({.key = "firefox", .label = "Firefox", .tooltip = "app-gnome-firefox-1.scope", .inherited = false});
    Domain::ProcessSample sample = sampleAt(1.0, 10.0);
    auto snapshot = std::make_shared<Domain::ProcessSnapshot>(*sample.snapshot);
    snapshot->user = "root";
    snapshot->realUser = "alice";
    snapshot->publisher = "Example Corp";
    snapshot->services = "nginx.service";
    snapshot->schedPolicy = Platform::SchedPolicy::Batch;
    snapshot->processType = "Background Process";
    snapshot->container = "docker:1a2b3c4d5e6f";
    snapshot->architecture = "x64 (emulated)";
    sample.snapshot = std::move(snapshot);
    const std::vector samples{sample};
    panel->updateWithSamples(samples, 1.0F);
    static_cast<void>(renderAndCapture(*panel));
    const std::string text = renderAndCapture(*panel);
    for (const char* label :
         {"Started by", "Publisher", "Signature", "Services", "Affinity", "Policy", "Type", "Container", "App", "Architecture"})
    {
        EXPECT_TRUE(text.contains(label)) << label << " in: " << text;
    }
}

// #1395: the optional identity and runtime rows -- Publisher (Windows), Type (Windows) and Container
// (Linux, #805) -- are shown when the process has them.
TEST_F(ProcessDetailsPanelRenderTest, TheOptionalRowsShowWhenTheProcessHasThem)
{
    const auto panel = activePanel();
    panel->setSelectedPid(PID, START_TICKS);
    Domain::ProcessSample sample = sampleAt(1.0, 10.0);
    auto snapshot = std::make_shared<Domain::ProcessSnapshot>(*sample.snapshot);
    snapshot->publisher = "Example Corp";
    snapshot->processType = "Background Process";
    snapshot->container = "docker:1a2b3c4d5e6f";
    snapshot->services = "nginx.service";      // #1886
    snapshot->architecture = "x64 (emulated)"; // #2394: the Runtime card's eighth row, with Type and Container
    sample.snapshot = std::move(snapshot);
    const std::vector samples{sample};
    panel->updateWithSamples(samples, 1.0F);
    static_cast<void>(renderAndCapture(*panel));
    const std::string text = renderAndCapture(*panel);
    EXPECT_TRUE(text.contains("Architecture")) << text;
    EXPECT_TRUE(text.contains("x64 (emulated)")) << text;
    EXPECT_TRUE(text.contains("Publisher")) << text;
    EXPECT_TRUE(text.contains("Example Corp")) << text;
    EXPECT_TRUE(text.contains("Background Process")) << text;
    EXPECT_TRUE(text.contains("Container")) << text;
    EXPECT_TRUE(text.contains("docker:1a2b3c4d5e6f")) << text;
    EXPECT_TRUE(text.contains("Services")) << text;
    EXPECT_TRUE(text.contains("nginx.service")) << text;
}

// #3457: the Runtime card's App row says the App group the Processes table puts the process in, as
// ProcessesPanel::appMembership() hands it over (ShellPanels), its parent's app for a helper too; with no
// membership there is no row.
TEST_F(ProcessDetailsPanelRenderTest, TheAppRowShowsTheTablesAppGroup)
{
    const auto panel = activePanel();
    panel->setSelectedPid(PID, START_TICKS);
    const auto render = [&panel](double second)
    {
        const std::vector samples{sampleAt(second, 10.0)};
        panel->updateWithSamples(samples, 1.0F);
        static_cast<void>(renderAndCapture(*panel));
        return renderAndCapture(*panel);
    };

    std::string text = render(1.0);
    EXPECT_FALSE(text.contains("Windows Terminal")) << text;

    panel->setAppMembership({
        .key = "Microsoft.WindowsTerminal_8wekyb3d8bbwe",
        .label = "Windows Terminal",
        .tooltip = "In Windows Terminal's group through a parent process: it has no package or AppUserModelID of its own",
        .inherited = true,
    });
    text = render(2.0);
    EXPECT_TRUE(text.contains("App")) << text;
    EXPECT_TRUE(text.contains("Windows Terminal")) << text;

    panel->setAppMembership({});
    text = render(3.0);
    EXPECT_FALSE(text.contains("Windows Terminal")) << "no membership, no row:\n" << text;
}

// #3070: where the platform checks signatures (Windows) the Identity card has a Signature row, as the
// Processes table's Signature column writes it: the check mark and the verified signer, or why not, and
// "Not checked yet" before the check is in. Where it doesn't (Linux), there is no row.
TEST_F(ProcessDetailsPanelRenderTest, TheSignatureRowShowsTheVerifiedSignerOrWhyNot)
{
    const auto render = [](ProcessDetailsPanel& panel, Platform::SignatureCheck check, double second)
    {
        Domain::ProcessSample sample = sampleAt(second, 10.0);
        auto snapshot = std::make_shared<Domain::ProcessSnapshot>(*sample.snapshot);
        snapshot->signature = std::move(check);
        sample.snapshot = std::move(snapshot);
        const std::vector samples{sample};
        panel.updateWithSamples(samples, 1.0F);
        static_cast<void>(renderAndCapture(panel));
        return renderAndCapture(panel);
    };
    const auto panel = activePanel();
    Platform::ProcessCapabilities caps;
    caps.hasSignature = true;
    panel->setProcessCapabilities(caps);
    panel->setSelectedPid(PID, START_TICKS);

    std::string text = render(*panel, {.signature = Platform::ImageSignature::Catalog, .note = {}, .signer = "Microsoft Windows"}, 1.0);
    EXPECT_TRUE(text.contains("Signature")) << text;
    EXPECT_TRUE(text.contains(std::string(ProcessSignatureText::VERIFIED_MARK) + " Microsoft Windows")) << text;

    text = render(*panel, {.signature = Platform::ImageSignature::Untrusted, .note = "bad digest", .signer = {}}, 2.0);
    EXPECT_TRUE(text.contains("Invalid")) << text;
    EXPECT_FALSE(text.contains(std::string(ProcessSignatureText::VERIFIED_MARK) + " ")) << text;

    // #5239: bound under an administrator's folder, its location not confirmed: said after the signer.
    text = render(
        *panel, {.signature = Platform::ImageSignature::Embedded, .note = {}, .signer = "Contoso Ltd", .locationConfirmed = false}, 3.0);
    EXPECT_TRUE(text.contains(std::string(ProcessSignatureText::VERIFIED_MARK) + " Contoso Ltd (location not confirmed)")) << text;

    text = render(*panel, {}, 4.0);
    EXPECT_TRUE(text.contains("Not checked yet")) << text;
    EXPECT_FALSE(text.contains("location not confirmed")) << text;

    panel->setProcessCapabilities({});
    text = render(*panel, {.signature = Platform::ImageSignature::Unsigned, .note = {}, .signer = {}}, 5.0);
    EXPECT_FALSE(text.contains("Signature")) << text;
    EXPECT_FALSE(text.contains("Unsigned")) << text;
}

// #3086, #3244: the Runtime card's Policy row says the Processes table's Policy column's text, worded from
// the snapshot's policy and real-time priority, and is left out for a policy that wasn't read.
TEST_F(ProcessDetailsPanelRenderTest, ThePolicyRowWordsTheSchedulingPolicy)
{
    const auto render = [](ProcessDetailsPanel& panel, Platform::SchedPolicy policy, std::uint32_t rtPriority, double second)
    {
        Domain::ProcessSample sample = sampleAt(second, 10.0);
        auto snapshot = std::make_shared<Domain::ProcessSnapshot>(*sample.snapshot);
        snapshot->schedPolicy = policy;
        snapshot->rtPriority = rtPriority;
        sample.snapshot = std::move(snapshot);
        const std::vector samples{sample};
        panel.updateWithSamples(samples, 1.0F);
        static_cast<void>(renderAndCapture(panel));
        return renderAndCapture(panel);
    };
    const auto panel = activePanel();
    panel->setSelectedPid(PID, START_TICKS);

    std::string text = render(*panel, Platform::SchedPolicy::Fifo, 50, 1.0);
    EXPECT_TRUE(text.contains("Policy")) << text;
    EXPECT_TRUE(text.contains("FIFO 50")) << text;

    text = render(*panel, Platform::SchedPolicy::Batch, 0, 2.0);
    EXPECT_TRUE(text.contains("Batch")) << text;
    EXPECT_FALSE(text.contains("FIFO 50")) << "a new snapshot's text, not the last one's:\n" << text;

    text = render(*panel, Platform::SchedPolicy::Unknown, 0, 3.0);
    EXPECT_FALSE(text.contains("Policy")) << text;
}

// #1878: what the Processes table shows is on Process Details too: Status joined to State, Affinity in
// Identity, the cumulative Page Faults and Mem % in the Resources and Memory value strips; each only where
// the platform reads it.
TEST_F(ProcessDetailsPanelRenderTest, TheTablesStatusAffinityFaultsAndMemPercentAreShown)
{
    const auto panel = activePanel();
    Platform::ProcessCapabilities caps;
    caps.hasStatus = true;
    caps.hasCpuAffinity = true;
    caps.hasPageFaults = true;
    caps.hasPrivateBytes = true;
    caps.hasSwapBytes = true;
    panel->setProcessCapabilities(caps);
    panel->setSelectedPid(PID, START_TICKS);
    for (int second = 0; second < 5; ++second)
    {
        Domain::ProcessSample sample = sampleAt(static_cast<double>(second), 10.0);
        auto snapshot = std::make_shared<Domain::ProcessSnapshot>(*sample.snapshot);
        snapshot->status = "Suspended";
        snapshot->cpuAffinity = Platform::CpuAffinity::fromMask(0x0FU);
        snapshot->pageFaults = 4321;
        snapshot->memoryPercent = 1.5;
        snapshot->privateBytes = std::uint64_t{48} << 20U; // #1885
        snapshot->swapBytes = std::uint64_t{3} << 20U;
        sample.snapshot = std::move(snapshot);
        const std::vector samples{sample};
        panel->updateWithSamples(samples, 1.0F);
    }
    static_cast<void>(renderAndCapture(*panel));
    std::string text = renderAndCapture(*panel);
    EXPECT_TRUE(text.contains("Running \xC2\xB7 Suspended")) << text;
    EXPECT_TRUE(text.contains("Affinity")) << text;
    EXPECT_TRUE(text.contains("0-3")) << text;
    EXPECT_TRUE(text.contains("Page Faults (total)")) << text;
    EXPECT_TRUE(text.contains("4,321") || text.contains("4321")) << text;
    EXPECT_TRUE(text.contains("Mem %")) << text;
    EXPECT_TRUE(text.contains("1.5%")) << text;
    EXPECT_TRUE(text.contains("Private")) << text;
    EXPECT_TRUE(text.contains("48.0 MiB")) << text;
    EXPECT_TRUE(text.contains("Swap")) << text;
    EXPECT_TRUE(text.contains("3.0 MiB")) << text;

    // Where the platform reads none of them: no Affinity row, no total, the State alone.
    panel->setProcessCapabilities({});
    Domain::ProcessSample later = sampleAt(5.0, 10.0);
    auto snapshot = std::make_shared<Domain::ProcessSnapshot>(*later.snapshot);
    snapshot->status = "Suspended";
    later.snapshot = std::move(snapshot);
    const std::vector samples{later};
    panel->updateWithSamples(samples, 1.0F);
    static_cast<void>(renderAndCapture(*panel));
    text = renderAndCapture(*panel);
    EXPECT_FALSE(text.contains("Suspended")) << text;
    EXPECT_FALSE(text.contains("Affinity")) << text;
    EXPECT_FALSE(text.contains("Page Faults (total)")) << text;
    EXPECT_FALSE(text.contains("Swap")) << text;
}

// #1885: PSS and USS, read for the process Process Details shows (ProcessSnapshot::memoryRollupRead), are
// in its Memory value strip; a sample without them has neither.
// #1891: an Overview value wider than its column (a long affinity list, #1878) is clipped, and its
// tooltip has it whole.
TEST_F(ProcessDetailsPanelRenderTest, AClippedOverviewValueShowsWholeOnHover)
{
    const auto panel = activePanel();
    Platform::ProcessCapabilities caps;
    caps.hasCpuAffinity = true;
    panel->setProcessCapabilities(caps);
    panel->setSelectedPid(PID, START_TICKS);
    // Every other CPU of 512: "0,2,4,...,510", far wider than the value column at any display width.
    std::string list;
    for (int cpu = 0; cpu < 512; cpu += 2)
    {
        list += (cpu == 0 ? "" : ",") + std::to_string(cpu);
    }
    const Platform::CpuAffinity everyOther = Platform::CpuAffinity::fromCpuList(list).value_or(Platform::CpuAffinity{});
    ASSERT_FALSE(everyOther.empty());
    Domain::ProcessSample sample = sampleAt(0.0, 10.0);
    auto snapshot = std::make_shared<Domain::ProcessSnapshot>(*sample.snapshot);
    snapshot->cpuAffinity = everyOther;
    sample.snapshot = std::move(snapshot);
    const std::vector samples{sample};
    panel->updateWithSamples(samples, 1.0F);
    static_cast<void>(renderAndCapture(*panel));
    static_cast<void>(renderAndCapture(*panel));

    ImGuiStyle& style = ImGui::GetStyle();
    style.HoverStationaryDelay = 0.0F;
    style.HoverDelayShort = 0.0F;
    style.HoverDelayNormal = 0.0F;
    const std::string whole = UI::Format::formatCpuAffinity(everyOther.words());
    // Down the middle of every card table's Value column (the clipped value fills its column), so the
    // card's position doesn't matter and few frames are drawn.
    std::vector<std::pair<float, ImRect>> valueColumns; // x, the table's rows
    for (int t = 0; t < GImGui->Tables.GetMapSize(); ++t)
    {
        const ImGuiTable* table = GImGui->Tables.TryGetMapData(t);
        for (int c = 0; table != nullptr && c < table->ColumnsCount; ++c)
        {
            if (std::string_view(ImGui::TableGetColumnName(table, c)) == "Value")
            {
                valueColumns.emplace_back((table->Columns[c].MinX + table->Columns[c].MaxX) * 0.5F, table->InnerRect);
            }
        }
    }
    ASSERT_FALSE(valueColumns.empty()) << "no Label/Value table drawn";
    bool shown = false;
    ImGuiIO& io = ImGui::GetIO();
    for (const auto& [x, rows] : valueColumns)
    {
        const int steps = static_cast<int>(rows.GetHeight() / 4.0F);
        for (int step = 0; step < steps && !shown; ++step)
        {
            io.AddMousePosEvent(x, rows.Min.y + 2.0F + (static_cast<float>(step) * 4.0F));
            for (int settle = 0; settle < 2 && !shown; ++settle)
            {
                const std::string hovered = renderAndCapture(*panel);
                const ImGuiWindow* tooltip = ImGui::FindWindowByName("##Tooltip_00");
                shown = tooltip != nullptr && tooltip->Active && hovered.contains(whole);
            }
        }
    }
    EXPECT_TRUE(shown) << "the affinity row's tooltip: " << whole;
}

TEST_F(ProcessDetailsPanelRenderTest, PssAndUssAreShownWhenTheyWereRead)
{
    const auto panel = activePanel();
    panel->setSelectedPid(PID, START_TICKS);
    Domain::ProcessSample sample = sampleAt(1.0, 10.0);
    auto snapshot = std::make_shared<Domain::ProcessSnapshot>(*sample.snapshot);
    snapshot->pssBytes = std::uint64_t{20} << 20U;
    snapshot->ussBytes = std::uint64_t{12} << 20U;
    snapshot->memoryRollupRead = true;
    sample.snapshot = std::move(snapshot);
    std::vector samples{sample};
    panel->updateWithSamples(samples, 1.0F);
    static_cast<void>(renderAndCapture(*panel));
    std::string text = renderAndCapture(*panel);
    EXPECT_TRUE(text.contains("PSS")) << text;
    EXPECT_TRUE(text.contains("20.0 MiB")) << text;
    EXPECT_TRUE(text.contains("USS")) << text;
    EXPECT_TRUE(text.contains("12.0 MiB")) << text;

    samples = {sampleAt(2.0, 10.0)}; // Not read for this one
    panel->updateWithSamples(samples, 1.0F);
    static_cast<void>(renderAndCapture(*panel));
    text = renderAndCapture(*panel);
    EXPECT_FALSE(text.contains("PSS")) << text;
    EXPECT_FALSE(text.contains("USS")) << text;
}

// #1879: on Windows the Memory strip has neither Private (its private bytes are the commit size, the
// Virtual line) nor Swap (no per-process figure): both are left out, as Shared is, not shown as 0.
TEST_F(ProcessDetailsPanelRenderTest, WindowsShowsNeitherPrivateNorSwap)
{
    const auto panel = activePanel();
    Platform::ProcessCapabilities caps;
    caps.hasPrivateBytes = false;
    caps.hasSwapBytes = false;
    panel->setProcessCapabilities(caps);
    panel->setSelectedPid(PID, START_TICKS);
    for (int second = 0; second < 5; ++second)
    {
        Domain::ProcessSample sample = sampleAt(static_cast<double>(second), 10.0);
        auto snapshot = std::make_shared<Domain::ProcessSnapshot>(*sample.snapshot);
        snapshot->privateBytes = std::uint64_t{72} << 20U;
        sample.snapshot = std::move(snapshot);
        const std::vector samples{sample};
        panel->updateWithSamples(samples, 1.0F);
    }
    static_cast<void>(renderAndCapture(*panel));
    const std::string text = renderAndCapture(*panel);
    EXPECT_TRUE(text.contains("Memory")) << text;
    EXPECT_FALSE(text.contains("Private")) << text;
    EXPECT_FALSE(text.contains("72.0 MiB")) << text;
    EXPECT_FALSE(text.contains("Swap")) << text;
}

// #1886: a process that runs a service has a collapsed Services section whose "Show in Services" asks the
// shell to show that service; one that runs none has no section.
TEST_F(ProcessDetailsPanelRenderTest, TheServicesSectionShowsTheServiceInTheServicesTab)
{
    const auto panel = activePanel();
    std::vector<std::string> shown;
    panel->setEventSinkForTesting(
        [&shown](Core::Event& event)
        {
            Core::EventDispatcher dispatcher(event);
            dispatcher.dispatch<Core::ShowServiceEvent>(
                [&shown](Core::ShowServiceEvent& show)
                {
                    shown.push_back(show.name());
                    return false;
                });
        });
    panel->setSelectedPid(PID, START_TICKS);
    Domain::ProcessSample sample = sampleAt(1.0, 10.0);
    auto snapshot = std::make_shared<Domain::ProcessSnapshot>(*sample.snapshot);
    snapshot->services = "nginx.service";
    sample.snapshot = std::move(snapshot);
    const std::vector samples{sample};
    panel->updateWithSamples(samples, 1.0F);
    static_cast<void>(renderAndCapture(*panel));
    std::string text = renderAndCapture(*panel);
    EXPECT_TRUE(text.contains("Services")) << text;

    // Open the section, then press its button.
    ImGuiWindow* content = nullptr;
    for (ImGuiWindow* window : GImGui->Windows)
    {
        // The Overview's own child, not the cards nested in it ("##OverviewContent_.../BasicInfoLeft_...").
        const std::string_view name(window->Name);
        if (const std::size_t at = name.find("##OverviewContent");
            at != std::string_view::npos && name.find('/', at) == std::string_view::npos)
        {
            content = window;
        }
    }
    ASSERT_NE(content, nullptr);
    // The sections sit under the charts, out of view; a clipped item can't be activated.
    ImGui::SetScrollY(content, content->ScrollMax.y);
    static_cast<void>(renderAndCapture(*panel));
    ImGui::SetScrollY(content, content->ScrollMax.y);
    static_cast<void>(renderAndCapture(*panel));
    // Opened as a click leaves it: the header's open state in its window's storage.
    content->StateStorage.SetInt(ImHashStr("###ProcessServices", 0, content->ID), 1);
    static_cast<void>(renderAndCapture(*panel));
    text = renderAndCapture(*panel);
    ASSERT_TRUE(text.contains("Show in Services")) << text;
    const ImGuiID button = ImHashStr(ICON_FA_ARROW_RIGHT "  Show in Services", 0, ImHashStr("nginx.service", 0, content->ID));
    ImGui::SetScrollY(content, content->ScrollMax.y);
    static_cast<void>(renderAndCapture(*panel));
    ImGui::ActivateItemByID(button);
    static_cast<void>(renderAndCapture(*panel));
    static_cast<void>(renderAndCapture(*panel));
    EXPECT_EQ(shown, (std::vector<std::string>{"nginx.service"}));
}

// #1880: on Windows the section takes each service's display name and state from the service list, and
// while it is open it asks for that list to be kept current.
TEST_F(ProcessDetailsPanelRenderTest, TheServicesSectionShowsTheListsDisplayNamesAndStates)
{
    const auto panel = activePanel();
    Platform::ServiceCapabilities listCaps;
    listCaps.canEnumerate = true;
    listCaps.hasPid = true;
    listCaps.hasDisplayName = true;
    auto probe = std::make_unique<TestMocks::MockServiceProbe>(listCaps);
    Platform::ServiceInfo dhcp;
    dhcp.name = "Dhcp";
    dhcp.displayName = "DHCP Client";
    dhcp.state = Platform::ServiceState::Running;
    dhcp.pid = PID;
    probe->setEnumeration(Platform::ServiceEnumeration::succeeded({dhcp}));
    const auto serviceModel = std::make_shared<Domain::ServiceModel>(std::move(probe));
    serviceModel->sample();
    panel->setServiceModel(serviceModel);

    panel->setSelectedPid(PID, START_TICKS);
    Domain::ProcessSample sample = sampleAt(1.0, 10.0);
    auto snapshot = std::make_shared<Domain::ProcessSnapshot>(*sample.snapshot);
    snapshot->serviceNames = {"Dhcp"};
    snapshot->services = "Dhcp";
    sample.snapshot = std::move(snapshot);
    const std::vector samples{sample};
    panel->updateWithSamples(samples, 1.0F);
    static_cast<void>(renderAndCapture(*panel));
    EXPECT_FALSE(renderAndCapture(*panel).contains("DHCP Client")); // collapsed
    panel->updateWithSamples({}, 1.0F);
    EXPECT_FALSE(panel->servicesSectionOpen());

    ImGuiWindow* content = nullptr;
    int windowIndex = 0;
    while (windowIndex < GImGui->Windows.Size)
    {
        const std::string_view name(GImGui->Windows[windowIndex]->Name);
        if (const std::size_t at = name.find("##OverviewContent");
            at != std::string_view::npos && name.find('/', at) == std::string_view::npos)
        {
            content = GImGui->Windows[windowIndex];
        }
        ++windowIndex;
    }
    ASSERT_NE(content, nullptr);
    content->StateStorage.SetInt(ImHashStr("###ProcessServices", 0, content->ID), 1);
    const std::string text = renderAndCapture(*panel);
    EXPECT_TRUE(text.contains("DHCP Client")) << text;
    EXPECT_TRUE(text.contains("Running")) << text;
    // Its Copy (#4033). Scrolled into view first: a clipped item can't be activated.
    ImGui::SetClipboardText("");
    ImGui::SetScrollY(content, content->ScrollMax.y);
    static_cast<void>(renderAndCapture(*panel));
    ImGui::SetScrollY(content, content->ScrollMax.y);
    static_cast<void>(renderAndCapture(*panel));
    ImGui::ActivateItemByID(ImHashStr(SectionCopyButton::LABEL, 0, ImHashStr("Services", 0, content->ID)));
    static_cast<void>(renderAndCapture(*panel));
    static_cast<void>(renderAndCapture(*panel));
    EXPECT_STREQ(ImGui::GetClipboardText(), "NAME\tDISPLAY NAME\tSTATE\nDhcp\tDHCP Client\tRunning\n");
    panel->updateWithSamples({}, 1.0F);
    EXPECT_TRUE(panel->servicesSectionOpen()); // open: ShellLayer keeps the list sampled
}

// #1891: where the platform measures power, the Overview charts it: the Power card with its plot and value.
TEST_F(ProcessDetailsPanelRenderTest, ThePowerChartIsDrawnWherePowerIsMeasured)
{
    const auto panel = activePanel();
    Platform::ProcessCapabilities caps;
    caps.hasPowerUsage = true;
    panel->setProcessCapabilities(caps);
    panel->setSelectedPid(PID, START_TICKS);
    for (int second = 0; second < 5; ++second)
    {
        Domain::ProcessSample sample = sampleAt(static_cast<double>(second), 10.0);
        auto snapshot = std::make_shared<Domain::ProcessSnapshot>(*sample.snapshot);
        snapshot->powerWatts = 2.5 + second;
        sample.snapshot = std::move(snapshot);
        const std::vector samples{sample};
        panel->updateWithSamples(samples, 1.0F);
    }
    static_cast<void>(renderAndCapture(*panel));
    const std::string text = renderAndCapture(*panel);
    EXPECT_TRUE(text.contains("Power Usage")) << text;
    EXPECT_TRUE(text.contains(" W")) << "a watts value (smoothed, so not the raw reading): " << text;

    // Where it isn't measured, there is no Power card.
    panel->setProcessCapabilities({});
    static_cast<void>(renderAndCapture(*panel));
    EXPECT_FALSE(renderAndCapture(*panel).contains("Power Usage"));
}

// #1395: a shorter history window trims the history already held, so the charts span the new window.
TEST_F(ProcessDetailsPanelRenderTest, AShorterHistoryWindowTrimsTheCharts)
{
    const auto panel = activePanel();
    panel->setSelectedPid(PID, START_TICKS);
    for (int second = 0; second < 120; second += 2)
    {
        const std::vector samples{sampleAt(static_cast<double>(second), 10.0)};
        panel->updateWithSamples(samples, 1.0F);
    }
    static_cast<void>(renderAndCapture(*panel));
    static_cast<void>(renderAndCapture(*panel));
    const ImPlotPlot* cpu = ImPlot::GetCurrentContext()->Plots.GetByIndex(0);
    ASSERT_NE(cpu, nullptr);
    const double before = cpu->Axes[ImAxis_X1].Range.Size();

    Core::HistoryDurationChangedEvent shorter(30);
    panel->onEvent(shorter);
    static_cast<void>(renderAndCapture(*panel));
    static_cast<void>(renderAndCapture(*panel));
    const double after = cpu->Axes[ImAxis_X1].Range.Size();
    EXPECT_LT(after, before);
    EXPECT_NEAR(after, 30.0, 1.0);
}

// #1395: F9 (requestKillSelected()) opens the Kill confirmation for the process shown, without
// killing it.
TEST_F(ProcessDetailsPanelRenderTest, TheKillShortcutAsksFirst)
{
    auto actions = std::make_unique<TestMocks::MockProcessActions>();
    Platform::ProcessActionCapabilities caps;
    caps.canTerminate = true;
    caps.canKill = true;
    actions->setCapabilities(caps);
    const TestMocks::MockProcessActions* mock = actions.get();
    ProcessDetailsPanel panel(std::move(actions));
    App::ActiveTabChangedEvent shown(App::MainTab::ProcessDetails);
    panel.onEvent(shown);
    panel.setSelectedPid(PID, START_TICKS);
    const std::vector samples{sampleAt(1.0, 10.0)};
    panel.updateWithSamples(samples, 1.0F);
    static_cast<void>(renderAndCapture(panel));

    panel.requestKillSelected();
    static_cast<void>(renderAndCapture(panel));
    static_cast<void>(renderAndCapture(panel));
    const ImGuiWindow* modal = ImGui::GetTopMostPopupModal();
    ASSERT_NE(modal, nullptr);
    EXPECT_TRUE(std::string_view(modal->Name).starts_with("Kill")) << modal->Name;
    EXPECT_EQ(mock->killCount(), 0); // asked, not done
}

/// Actions that set priority, Realtime included, whose setPriority waits until the test opens the gate: an apply
/// still on its worker, as a UAC prompt or the helper's round trip leaves it.
class GatedPriorityActions : public TestMocks::MockProcessActions
{
  public:
    GatedPriorityActions()
    {
        setCapabilities({.canTerminate = true, .canKill = true, .canSetPriority = true, .canSetRealtimePriority = true});
    }

    [[nodiscard]] Platform::ProcessActionResult setPriority(const Platform::ProcessTarget& target, std::int32_t nice) override
    {
        m_Gate.wait(false);
        return TestMocks::MockProcessActions::setPriority(target, nice);
    }

    void open()
    {
        m_Gate = true;
        m_Gate.notify_all();
    }

  private:
    std::atomic<bool> m_Gate{false};
};

/// The Priority card's child window, as the last frame left it.
[[nodiscard]] const ImGuiWindow* priorityCardWindow()
{
    for (const ImGuiWindow* window : ImGui::GetCurrentContext()->Windows)
    {
        if ((window->Flags & ImGuiWindowFlags_ChildWindow) != 0 && std::string_view{window->Name}.contains("ProcessPriorityBlock_"))
        {
            return window;
        }
    }
    return nullptr;
}

// #3467, the table to Process Details: while the Processes tab changes the shown process's priority, the slider's
// Apply sends nothing and says why, and Set Realtime... asks nothing; a process with the same PID and another start
// time is not held, and once the table's change has finished both work again.
TEST_F(ProcessDetailsPanelRenderTest, ThePriorityControlsWaitForAChangeInTheProcessesTab)
{
    auto owned = std::make_unique<GatedPriorityActions>();
    GatedPriorityActions* actions = owned.get();
    actions->open(); // these applies finish at once
    ProcessDetailsPanel panel(std::move(owned));
    PriorityChangesInFlight changes;
    panel.setPriorityChanges(&changes);
    App::ActiveTabChangedEvent shown(App::MainTab::ProcessDetails);
    panel.onEvent(shown);
    panel.setSelectedPid(PID, START_TICKS);
    const std::vector samples{sampleAt(1.0, 10.0)};
    panel.updateWithSamples(samples, 1.0F);
    static_cast<void>(renderAndCapture(panel));
    static_cast<void>(renderAndCapture(panel));
    const Platform::ProcessTarget target{.pid = PID, .startTimeTicks = START_TICKS};
    ProcessPriorityView& priority = panel.priorityViewForTesting();
    ASSERT_FALSE(priority.heldForOtherPriorityChange());

    const std::array table{target};
    changes.publish(PriorityChangesInFlight::Panel::Processes, table);
    static_cast<void>(renderAndCapture(panel));
    EXPECT_TRUE(priority.heldForOtherPriorityChange()) << "held while the table changes it";
    EXPECT_STREQ(priority.holdReason(), PriorityChangesInFlight::waitReason(PriorityChangesInFlight::Panel::ProcessDetails));
    priority.editNice(5, target);
    priority.apply(actions, target, std::optional<std::int32_t>{0});
    EXPECT_FALSE(priority.applying()) << "Apply sends nothing meanwhile";
    const ImGuiWindow* card = priorityCardWindow();
    ASSERT_NE(card, nullptr);
    ImGui::ActivateItemByID(ImHashStr(Detail::SET_REALTIME_PRIORITY_BUTTON_LABEL, 0, card->ID));
    static_cast<void>(renderAndCapture(panel));
    static_cast<void>(renderAndCapture(panel));
    EXPECT_EQ(panel.actionsViewForTesting().pendingAction(), Detail::ProcessAction::None) << "Set Realtime... asks nothing meanwhile";
    EXPECT_EQ(actions->setPriorityCount(), 0);

    // The same PID, another start time: another process, so not held.
    const std::array reused{Platform::ProcessTarget{.pid = PID, .startTimeTicks = START_TICKS + 1}};
    changes.publish(PriorityChangesInFlight::Panel::Processes, reused);
    static_cast<void>(renderAndCapture(panel));
    EXPECT_FALSE(priority.heldForOtherPriorityChange());

    // Released: Apply sets it, and Set Realtime... asks again.
    changes.publish(PriorityChangesInFlight::Panel::Processes, {});
    static_cast<void>(renderAndCapture(panel));
    EXPECT_FALSE(priority.heldForOtherPriorityChange());
    priority.apply(actions, target, std::optional<std::int32_t>{0}); // the edit is still pending
    priority.update(/*wait=*/true);
    EXPECT_EQ(actions->setPriorityCount(), 1);
    EXPECT_EQ(actions->lastSetPriorityNice(), 5);
    static_cast<void>(renderAndCapture(panel));
    ImGui::ActivateItemByID(ImHashStr(Detail::SET_REALTIME_PRIORITY_BUTTON_LABEL, 0, priorityCardWindow()->ID));
    static_cast<void>(renderAndCapture(panel));
    EXPECT_EQ(panel.actionsViewForTesting().pendingAction(), Detail::ProcessAction::SetRealtimePriority);
}

/// MockProcessActions whose setIoPriority() waits until open(), so an I/O priority apply stays on its worker (#3884).
class GatedIoPriorityActions : public TestMocks::MockProcessActions
{
  public:
    GatedIoPriorityActions()
    {
        setCapabilities({.canSetPriority = true, .canSetIoPriority = true});
        setIoPriorityReadResult(Platform::IoPriority{.ioClass = Platform::IoPriorityClass::BestEffort, .level = 4});
    }

    [[nodiscard]] Platform::ProcessActionResult
    setIoPriority(const Platform::ProcessTarget& target, Platform::IoPriorityClass ioClass, int32_t level) override
    {
        m_Gate.wait(false);
        return TestMocks::MockProcessActions::setIoPriority(target, ioClass, level);
    }

    void open()
    {
        m_Gate = true;
        m_Gate.notify_all();
    }

  private:
    std::atomic<bool> m_Gate{false};
};

// #3884, both ways. The table to Process Details: while the Processes tab has an I/O priority change for the shown
// process in flight, the I/O priority card's Apply sends nothing and says why; a CPU priority change there doesn't
// hold it. Process Details to the table: its I/O apply, while it runs, is published as an I/O priority change for
// its process, and not as a CPU priority one.
TEST_F(ProcessDetailsPanelRenderTest, TheIoPriorityApplyWaitsForAnIoChangeInTheProcessesTabAndPublishesItsOwn)
{
    auto owned = std::make_unique<GatedIoPriorityActions>();
    GatedIoPriorityActions* actions = owned.get();
    ProcessDetailsPanel panel(std::move(owned));
    PriorityChangesInFlight changes;
    panel.setPriorityChanges(&changes);
    App::ActiveTabChangedEvent shown(App::MainTab::ProcessDetails);
    panel.onEvent(shown);
    panel.setSelectedPid(PID, START_TICKS);
    const std::vector samples{sampleAt(1.0, 10.0)};
    panel.updateWithSamples(samples, 1.0F);
    static_cast<void>(renderAndCapture(panel));
    const Platform::ProcessTarget target{.pid = PID, .startTimeTicks = START_TICKS};
    ProcessIoPriorityView& io = panel.priorityViewForTesting().ioPriorityView();
    // The first update starts the current value's read; the next takes it in, so Apply has a value to replace.
    static_cast<void>(panel.priorityViewForTesting().updateReads(actions, target, 0.0F));
    static_cast<void>(panel.priorityViewForTesting().updateReads(actions, target, 0.0F, /*wait=*/true));
    static_cast<void>(renderAndCapture(panel));
    ASSERT_FALSE(io.heldForOtherIoPriorityChange());

    // A CPU priority change in the table holds no I/O priority control.
    const std::array table{target};
    changes.publish(PriorityChangesInFlight::Panel::Processes, table);
    static_cast<void>(renderAndCapture(panel));
    EXPECT_FALSE(io.heldForOtherIoPriorityChange());

    // An I/O priority change there does: Apply sends nothing meanwhile.
    changes.publish(PriorityChangesInFlight::Panel::Processes, {});
    changes.publish(PriorityChangesInFlight::Panel::Processes, table, PriorityChangesInFlight::Change::IoPriority);
    static_cast<void>(renderAndCapture(panel));
    EXPECT_TRUE(io.heldForOtherIoPriorityChange()) << "held while the table changes its I/O priority";
    io.editIoPriority({.ioClass = Platform::IoPriorityClass::BestEffort, .level = 6}, target);
    io.apply(actions, target);
    EXPECT_FALSE(io.applying()) << "Apply sends nothing meanwhile";
    EXPECT_FALSE(io.applyingTarget().has_value());

    // Released: the apply runs on its worker, and is published for its process as an I/O priority change.
    changes.publish(PriorityChangesInFlight::Panel::Processes, {}, PriorityChangesInFlight::Change::IoPriority);
    static_cast<void>(renderAndCapture(panel));
    EXPECT_FALSE(io.heldForOtherIoPriorityChange());
    io.apply(actions, target); // the edit is still pending
    ASSERT_TRUE(io.applying());
    ASSERT_EQ(io.applyingTarget(), std::optional<Platform::ProcessTarget>{target});
    static_cast<void>(renderAndCapture(panel));
    EXPECT_TRUE(changes.heldElsewhere(PriorityChangesInFlight::Panel::Processes, target, PriorityChangesInFlight::Change::IoPriority));
    EXPECT_FALSE(changes.heldElsewhere(PriorityChangesInFlight::Panel::Processes, target)) << "not a CPU priority change";

    actions->open();
    io.update(/*wait=*/true);
    EXPECT_EQ(actions->setIoPriorityCount(), 1);
    static_cast<void>(renderAndCapture(panel));
    EXPECT_FALSE(changes.heldElsewhere(PriorityChangesInFlight::Panel::Processes, target, PriorityChangesInFlight::Change::IoPriority))
        << "released once its result is in";
}

// #3467, Process Details to the table: Set Realtime priority asked about, and the slider's apply on its worker, are
// published for their process, so the Processes table holds its priority controls for it; the apply's result is
// taken in on the update path too, so a change that finished with the tab hidden releases them without waiting
// for the tab to be shown.
TEST_F(ProcessDetailsPanelRenderTest, ItsPriorityChangesHoldTheTablesControlsUntilTheyFinish)
{
    auto owned = std::make_unique<GatedPriorityActions>();
    GatedPriorityActions* actions = owned.get();
    ProcessDetailsPanel panel(std::move(owned));
    PriorityChangesInFlight changes;
    panel.setPriorityChanges(&changes);
    App::ActiveTabChangedEvent shown(App::MainTab::ProcessDetails);
    panel.onEvent(shown);
    panel.setSelectedPid(PID, START_TICKS);
    const std::vector samples{sampleAt(1.0, 10.0)};
    panel.updateWithSamples(samples, 1.0F);
    static_cast<void>(renderAndCapture(panel));
    const Platform::ProcessTarget target{.pid = PID, .startTimeTicks = START_TICKS};
    constexpr auto PROCESSES = PriorityChangesInFlight::Panel::Processes;
    const std::vector<Domain::ProcessSample> none;

    panel.actionsViewForTesting().requestAction(Detail::ProcessAction::SetRealtimePriority, target, "server");
    panel.updateWithSamples(none, 0.0F);
    EXPECT_TRUE(changes.heldElsewhere(PROCESSES, target)) << "asked about: held";
    panel.actionsViewForTesting().cancelConfirm();
    panel.updateWithSamples(none, 0.0F);
    EXPECT_FALSE(changes.heldElsewhere(PROCESSES, target)) << "cancelled: released";

    ProcessPriorityView& priority = panel.priorityViewForTesting();
    priority.editNice(5, target);
    priority.apply(actions, target, std::optional<std::int32_t>{0});
    ASSERT_TRUE(priority.applying());
    static_cast<void>(renderAndCapture(panel));
    EXPECT_TRUE(changes.heldElsewhere(PROCESSES, target)) << "applying: held";
    EXPECT_FALSE(changes.heldElsewhere(PROCESSES, {.pid = PID, .startTimeTicks = START_TICKS + 1})) << "a reused PID is another process";

    App::ActiveTabChangedEvent hidden(App::MainTab::Processes);
    panel.onEvent(hidden);
    actions->open();
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    while (changes.heldElsewhere(PROCESSES, target) && std::chrono::steady_clock::now() < deadline)
    {
        panel.updateWithSamples(none, 0.0F); // the update path alone: the tab is hidden
        std::this_thread::yield();
    }
    EXPECT_FALSE(changes.heldElsewhere(PROCESSES, target)) << "released once taken in, with the tab hidden";
    EXPECT_EQ(actions->setPriorityCount(), 1);
}

/// The Actions card's child window, as the last frame left it.
[[nodiscard]] const ImGuiWindow* actionsCardWindow()
{
    for (const ImGuiWindow* window : ImGui::GetCurrentContext()->Windows)
    {
        if ((window->Flags & ImGuiWindowFlags_ChildWindow) != 0 && std::string_view{window->Name}.contains("ProcessActionsBlock_"))
        {
            return window;
        }
    }
    return nullptr;
}

// #3467 review: Efficiency mode sets the priority too (Idle on Windows). Its checkbox asks nothing while the
// Processes tab changes the shown process's priority; released, its confirm is published, so the table (and the
// slider's Apply) waits for it; and a refused Efficiency mode change's "Retry as administrator" isn't offered while
// the table changes the priority, then is again once that has finished.
TEST_F(ProcessDetailsPanelRenderTest, EfficiencyModeAndTheProcessesTabHoldEachOther)
{
    auto owned = std::make_unique<TestMocks::MockProcessActions>();
    TestMocks::MockProcessActions* actions = owned.get();
    actions->setCapabilities(
        {.canTerminate = true, .canKill = true, .canSetPriority = true, .canAuthorizeInteractively = true, .canSetEfficiencyMode = true});
    ProcessDetailsPanel panel(std::move(owned));
    PriorityChangesInFlight changes;
    panel.setPriorityChanges(&changes);
    App::ActiveTabChangedEvent shown(App::MainTab::ProcessDetails);
    panel.onEvent(shown);
    panel.setSelectedPid(PID, START_TICKS);
    const std::vector samples{sampleAt(1.0, 10.0)};
    panel.updateWithSamples(samples, 1.0F);
    static_cast<void>(renderAndCapture(panel));
    static_cast<void>(renderAndCapture(panel));
    const Platform::ProcessTarget target{.pid = PID, .startTimeTicks = START_TICKS};
    constexpr auto PROCESSES = PriorityChangesInFlight::Panel::Processes;
    ProcessActionsView& view = panel.actionsViewForTesting();
    const auto clickEfficiencyMode = [&]
    {
        const ImGuiWindow* card = actionsCardWindow();
        ASSERT_NE(card, nullptr);
        ImGui::ActivateItemByID(ImHashStr(Detail::EFFICIENCY_MODE_LABEL, 0, card->ID));
        static_cast<void>(renderAndCapture(panel));
        static_cast<void>(renderAndCapture(panel));
    };

    const std::array table{target};
    changes.publish(PROCESSES, table);
    static_cast<void>(renderAndCapture(panel));
    clickEfficiencyMode();
    EXPECT_EQ(view.pendingAction(), Detail::ProcessAction::None) << "held while the table changes its priority";

    changes.publish(PROCESSES, {});
    static_cast<void>(renderAndCapture(panel));
    clickEfficiencyMode();
    ASSERT_EQ(view.pendingAction(), Detail::ProcessAction::EfficiencyModeOn) << "released: it asks";
    EXPECT_TRUE(changes.heldElsewhere(PROCESSES, target)) << "its confirm holds the table";
    EXPECT_TRUE(panel.priorityViewForTesting().heldForOtherPriorityChange()) << "and the slider's Apply";

    actions->setEfficiencyModeResult(Platform::ProcessActionResult::denied("Access denied"));
    const ImGuiWindow* modal = ImGui::GetTopMostPopupModal();
    ASSERT_NE(modal, nullptr);
    ImGui::ActivateItemByID(ImHashStr("Turn on Efficiency mode", 0, modal->ID)); // confirmed through its dialog
    static_cast<void>(renderAndCapture(panel));
    view.waitForActionForTesting();
    EXPECT_EQ(actions->efficiencyModeCount(), 1);
    static_cast<void>(renderAndCapture(panel));
    EXPECT_FALSE(changes.heldElsewhere(PROCESSES, target)) << "refused and taken in: released";
    ASSERT_TRUE(view.offersAuthenticateAndRetry()) << "refused: the retry is offered";

    changes.publish(PROCESSES, table);
    static_cast<void>(renderAndCapture(panel));
    EXPECT_FALSE(view.offersAuthenticateAndRetry()) << "held while the table changes its priority";
    view.retryAuthorizedForTesting();
    EXPECT_EQ(actions->runAuthorizedCount(), 0) << "a press sends nothing meanwhile";

    changes.publish(PROCESSES, {});
    static_cast<void>(renderAndCapture(panel));
    EXPECT_TRUE(view.offersAuthenticateAndRetry()) << "offered again once it has finished";
}

// #2407: where the actions can set the Realtime I/O class (CAP_SYS_NICE: an Administrator session, #3580),
// the I/O slider offers its Realtime stops. Since #3580 nothing makes it settable after construction, so the
// panel reads it then, once (#3889): the actions say so before the panel is built.
TEST_F(ProcessDetailsPanelRenderTest, TheIoSliderOffersRealtimeWhereTheActionsCanSetIt)
{
    auto actions = std::make_unique<TestMocks::MockProcessActions>();
    Platform::ProcessActionCapabilities caps;
    caps.canSetPriority = true;
    caps.canSetIoPriority = true;
    caps.canAuthorizeInteractively = true;
    caps.canSetRealtimeIoPriority = true;
    actions->setCapabilities(caps);
    actions->setIoPriorityReadResult(Platform::IoPriority{.ioClass = Platform::IoPriorityClass::BestEffort, .level = 0});
    TestMocks::MockProcessActions* mock = actions.get();
    ProcessDetailsPanel panel(std::move(actions));
    ASSERT_TRUE(panel.actionCapabilities().canSetRealtimeIoPriority) << "read at construction";
    App::ActiveTabChangedEvent shown(App::MainTab::ProcessDetails);
    panel.onEvent(shown);
    panel.setSelectedPid(PID, START_TICKS);
    const std::vector samples{sampleAt(1.0, 10.0)};
    panel.updateWithSamples(samples, 1.0F);
    static_cast<void>(renderAndCapture(panel));

    // The update path after the card was first drawn reads the current I/O priority on its worker
    // (#2734); taken in here, so the slider below starts from Best-effort 0.
    panel.updateWithSamples(samples, 1.0F);
    (void) panel.priorityViewForTesting().updateReads(mock,
                                                      Platform::ProcessTarget{.pid = PID, .startTimeTicks = START_TICKS},
                                                      0.0F,
                                                      /*wait=*/true);
    ASSERT_EQ(mock->getIoPriorityCount(), 1);
    static_cast<void>(renderAndCapture(panel));

    // One step toward the high end from Best-effort 0 is Realtime 7 on the slider with Realtime; the
    // slider without it holds at its start.
    const ImGuiWindow* card = nullptr;
    for (const ImGuiWindow* window : ImGui::GetCurrentContext()->Windows)
    {
        if ((window->Flags & ImGuiWindowFlags_ChildWindow) != 0 && std::string_view{window->Name}.contains("ProcessIoPriorityBlock_"))
        {
            card = window;
        }
    }
    ASSERT_NE(card, nullptr);
    ImGuiWindow* cardForFocus = ImGui::FindWindowByID(card->ID);
    const ImGuiID sliderId = ImHashStr(Detail::IO_PRIORITY_SLIDER_ID, 0, ImHashStr("io_priority", 0, card->ID));
    // Focused as the slider's own tests do it, at the start of a frame that draws it.
    ImGui::NewFrame();
    ImGui::SetNextWindowPos(ImVec2(0.0F, 0.0F));
    ImGui::SetNextWindowSize(ImVec2(DETAILS_DISPLAY_WIDTH, DETAILS_DISPLAY_HEIGHT));
    ImGui::Begin("Shell", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoSavedSettings);
    ImGui::SetFocusID(sliderId, cardForFocus);
    panel.renderContent();
    ImGui::End();
    ImGui::Render();
    static_cast<void>(renderAndCapture(panel));
    ImGui::GetIO().AddKeyEvent(ImGuiKey_LeftArrow, true);
    static_cast<void>(renderAndCapture(panel));
    ImGui::GetIO().AddKeyEvent(ImGuiKey_LeftArrow, false);
    static_cast<void>(renderAndCapture(panel));
    const Platform::IoPriority picked = panel.priorityViewForTesting().ioPriorityView().shownIoPriority();
    EXPECT_EQ(picked.ioClass, Platform::IoPriorityClass::Realtime);
    EXPECT_EQ(picked.level, 7);
    EXPECT_EQ(mock->setIoPriorityCount(), 0); // Picking applies nothing
}

// #3889: the panel asks the actions what they can do once, when it is built, and no frame asks again: since
// #3580 nothing they report changes after construction. Drawn with the I/O priority card, whose view used to
// ask twice a frame too.
TEST_F(ProcessDetailsPanelRenderTest, TheActionsCapabilitiesAreReadOnceNotEveryFrame)
{
    auto actions = std::make_unique<TestMocks::MockProcessActions>();
    actions->setCapabilities(
        {.canSetPriority = true, .canSetIoPriority = true, .ioPriorityHints = true, .canAuthorizeInteractively = true});
    actions->setIoPriorityReadResult(Platform::IoPriority{.ioClass = Platform::IoPriorityClass::BestEffort, .level = 0});
    const TestMocks::MockProcessActions* mock = actions.get();
    ProcessDetailsPanel panel(std::move(actions));
    ASSERT_EQ(mock->actionCapabilitiesCount(), 1) << "read at construction";
    App::ActiveTabChangedEvent shown(App::MainTab::ProcessDetails);
    panel.onEvent(shown);
    panel.setSelectedPid(PID, START_TICKS);
    const std::vector samples{sampleAt(1.0, 10.0)};
    for (int frame = 0; frame < 10; ++frame)
    {
        panel.updateWithSamples(samples, 1.0F);
        static_cast<void>(renderAndCapture(panel));
    }
    EXPECT_TRUE(panel.actionCapabilities().canSetIoPriority);
    EXPECT_EQ(mock->actionCapabilitiesCount(), 1) << "no frame asked again";
}

#ifdef _WIN32 // BrokeredProcessActions and BrokeredUserSessions are Windows only (#3784)
// #3182: the panel's capabilities, read once at construction (#3889), come through the helper's broker without
// calling connected(), which peeks at the pipe: no frame makes a call on the channel. And since #3580 a running
// helper adds no Realtime I/O stop: that was the Linux helper's.
TEST_F(ProcessDetailsPanelRenderTest, TheCapabilitiesReadTheHelpersConnectionWithoutAskingTheBroker)
{
    auto inner = std::make_unique<TestMocks::MockProcessActions>();
    inner->setCapabilities({.canSetPriority = true, .canSetIoPriority = true});
    inner->setIoPriorityReadResult(Platform::IoPriority{.ioClass = Platform::IoPriorityClass::BestEffort, .level = 0});
    const auto broker = std::make_shared<Mocks::FakeBroker>(/*connected=*/false);
    ProcessDetailsPanel panel(Platform::withPrivilegedBroker(std::move(inner), broker));
    App::ActiveTabChangedEvent shown(App::MainTab::ProcessDetails);
    panel.onEvent(shown);
    panel.setSelectedPid(PID, START_TICKS);
    const std::vector samples{sampleAt(1.0, 10.0)};
    for (int frame = 0; frame < 5; ++frame)
    {
        panel.updateWithSamples(samples, 1.0F);
        static_cast<void>(renderAndCapture(panel));
    }
    EXPECT_TRUE(panel.actionCapabilities().canAuthorizeInteractively);
    EXPECT_FALSE(panel.actionCapabilities().canSetRealtimeIoPriority);

    broker->setConnected(true); // "Retry as administrator" started the helper, on a worker
    for (int frame = 0; frame < 5; ++frame)
    {
        panel.updateWithSamples(samples, 1.0F);
        static_cast<void>(renderAndCapture(panel));
    }
    EXPECT_TRUE(panel.actionCapabilities().canAuthorizeInteractively);
    EXPECT_FALSE(panel.actionCapabilities().canSetRealtimeIoPriority) << "the helper adds no Realtime class (#3580)";
    EXPECT_EQ(broker->connectedCallCount(), 0) << "no frame looked at the helper's channel";
}
#endif

TEST_F(ProcessDetailsPanelRenderTest, TheOverviewShowsTheExecutablesRecentCrashes)
{
    // Without a crash history (synthetic runs, the other tests here) there is no line at all.
    const auto bare = activePanel();
    bare->setSelectedPid(PID, START_TICKS);
    const std::vector first{sampleAt(0.0, 10.0)};
    bare->updateWithSamples(first, 1.0F);
    EXPECT_FALSE(renderAndCapture(*bare).contains("Recent crashes")) << "no history, no line";

    // With one, already read (as the System tab's read publishes it), the selected executable's own.
    int reads = 0;
    const auto history = std::make_shared<Domain::CrashHistory>(
        [&reads]
        {
            ++reads;
            return Platform::CrashesInfo{};
        });
    Platform::CrashesInfo crashes;
    crashes.available = true;
    crashes.listed = true;
    crashes.family = Platform::OsFamily::Linux;
    const auto crashOf = [](const char* application, std::uint64_t unixSeconds)
    {
        Platform::CrashEvent event;
        event.application = application;
        event.unixSeconds = unixSeconds;
        return event;
    };
    crashes.events = {crashOf("server", 1'790'000'000), crashOf("client", 1'789'000'000), crashOf("server", 1'788'000'000)};
    history->publish(std::move(crashes), 1'790'000'100);

    const auto panel = activePanel();
    panel->setCrashHistory(history);
    panel->setSelectedPid(PID, START_TICKS);
    panel->updateWithSamples(first, 1.0F);
    static_cast<void>(renderAndCapture(*panel));
    const std::string text = renderAndCapture(*panel);
    EXPECT_TRUE(text.contains("Recent crashes:")) << text;
    EXPECT_TRUE(text.contains("2 crashes in the last 14 days")) << text;
    // Fresh, so drawing it read nothing more.
    panel->updateWithSamples({}, 1.0F);
    EXPECT_EQ(reads, 0);
}

TEST_F(ProcessDetailsPanelRenderTest, ARequestedTabIsSelected)
{
    const auto panel = activePanel();
    panel->setSelectedPid(PID, START_TICKS);
    const std::vector samples{sampleAt(0.0, 10.0)};
    panel->updateWithSamples(samples, 1.0F);
    panel->requestTab(SelectOverride::DetailsTab::Network);
    static_cast<void>(renderAndCapture(*panel));
    const std::string text = renderAndCapture(*panel);
    // The Network and I/O tab's charts, not the Overview.
    EXPECT_TRUE(text.contains("I/O Statistics")) << text;
    EXPECT_TRUE(text.contains("Sent")) << text;
    EXPECT_FALSE(text.contains("Identity")) << text;
}

/// The labels of the tabs Process Details' tab bar drew.
[[nodiscard]] std::vector<std::string> detailsTabLabels()
{
    std::vector<std::string> labels;
    ImGuiContext& g = *GImGui;
    for (int i = 0; i < g.TabBars.GetMapSize(); ++i)
    {
        ImGuiTabBar* bar = g.TabBars.TryGetMapData(i);
        if (bar == nullptr)
        {
            continue;
        }
        for (ImGuiTabItem& tab : bar->Tabs)
        {
            labels.emplace_back(ImGui::TabBarGetTabName(bar, &tab));
        }
    }
    return labels;
}

/// A sample of a process that uses the NPU, as an Intel AI Boost user does.
[[nodiscard]] Domain::ProcessSample npuSampleAt(double seconds)
{
    Domain::ProcessSample sample = sampleAt(seconds, 10.0);
    auto snapshot = std::make_shared<Domain::ProcessSnapshot>(*sample.snapshot);
    snapshot->gpuFieldsRead = true;
    snapshot->npuUtilPercent = 25.0;
    snapshot->npuMemoryBytes = 4'194'304;
    snapshot->npuSharedMemoryBytes = 4'194'304;
    snapshot->npuDevices = "Intel(R) AI Boost";
    snapshot->npuEngines = {"Compute"};
    sample.snapshot = std::move(snapshot);
    return sample;
}

// #1869: the NPU tab sits after the GPU tab only on a machine with an NPU or compute accelerator, as
// the machine view's does; asked for without one, nothing NPU is drawn and the Overview stays.
TEST_F(ProcessDetailsPanelRenderTest, TheNpuTabAppearsOnlyWithAnAccelerator)
{
    const auto panel = activePanel();
    panel->setSelectedPid(PID, START_TICKS);
    const std::vector samples{npuSampleAt(0.0), npuSampleAt(1.0)};
    panel->updateWithSamples(samples, 1.0F);

    panel->requestTab(SelectOverride::DetailsTab::Npu);
    static_cast<void>(renderAndCapture(*panel));
    std::string text = renderAndCapture(*panel);
    std::vector<std::string> tabs = detailsTabLabels();
    EXPECT_FALSE(std::ranges::any_of(tabs, [](const std::string& label) { return label.contains("NPU"); })) << text;
    EXPECT_FALSE(text.contains("NPU")) << text;
    EXPECT_TRUE(text.contains("Identity")) << text;

    panel->setHasAccelerator(true);
    panel->requestTab(SelectOverride::DetailsTab::Npu);
    static_cast<void>(renderAndCapture(*panel));
    text = renderAndCapture(*panel);
    tabs = detailsTabLabels();
    const auto gpuTab = std::ranges::find_if(tabs, [](const std::string& label) { return label.contains("GPU"); });
    const auto npuTab = std::ranges::find_if(tabs, [](const std::string& label) { return label.contains("NPU"); });
    ASSERT_NE(npuTab, tabs.end()) << text;
    ASSERT_NE(gpuTab, tabs.end()) << text;
    EXPECT_EQ(std::ranges::distance(gpuTab, npuTab), 1) << "The NPU tab is next to the GPU tab";
    EXPECT_TRUE(text.contains("NPU Usage")) << text;
    EXPECT_TRUE(text.contains("Intel(R) AI Boost")) << text;
    EXPECT_FALSE(text.contains("Identity")) << text;

    panel->setHasAccelerator(false); // The accelerator goes away: so does the tab
    static_cast<void>(renderAndCapture(*panel));
    text = renderAndCapture(*panel);
    EXPECT_FALSE(text.contains("NPU Usage")) << text;
}

/// A sample of a process on two GPUs (so the GPU tab breaks it down), the first one named @p gpuName.
[[nodiscard]] Domain::ProcessSample gpuSampleAt(double seconds, std::string gpuName)
{
    Domain::ProcessSample sample = sampleAt(seconds, 10.0);
    auto snapshot = std::make_shared<Domain::ProcessSnapshot>(*sample.snapshot);
    snapshot->gpuUtilPercent = 37.5;
    snapshot->gpuMemoryBytes = 3U << 20U;
    snapshot->perGpuUsage.resize(2);
    snapshot->perGpuUsage[0].gpuId = "0";
    snapshot->perGpuUsage[0].gpuName = std::move(gpuName);
    snapshot->perGpuUsage[0].utilPercent = 37.5;
    snapshot->perGpuUsage[1].gpuId = "1";
    snapshot->perGpuUsage[1].gpuName = "Other GPU";
    sample.snapshot = std::move(snapshot);
    return sample;
}

// #5002: through the panel, the per-GPU breakdown's text is built once for each sample taken and each process shown, and
// never again for the same one; whatever the panel showed before, the text drawn is the current sample's. The last
// part is a new model's, after a re-attach: its versions start over, so its first sample is numbered as the old one's.
TEST_F(ProcessDetailsPanelRenderTest, TheGpuBreakdownTextFollowsTheSampleAndTheSelection)
{
    const auto panel = activePanel();
    const auto take = [&panel](const Domain::ProcessSample& sample)
    {
        const std::vector samples{sample};
        panel->updateWithSamples(samples, 1.0F);
    };
    const auto draw = [&panel](int frames)
    {
        std::string text;
        for (int frame = 0; frame < frames; ++frame)
        {
            panel->updateWithSamples({}, 1.0F / 60.0F);
            text = renderAndCapture(*panel);
        }
        return text;
    };
    const auto builds = [&panel]
    {
        return panel->chartsForTesting().gpuBreakdownTextBuildsForTesting();
    };

    panel->setSelectedPid(PID, START_TICKS);
    take(gpuSampleAt(0.0, "GPU of the first sample"));
    panel->requestTab(SelectOverride::DetailsTab::Gpu);
    std::string text = draw(2);
    EXPECT_TRUE(text.contains("GPU of the first sample")) << text;
    ASSERT_EQ(builds(), 1U);
    static_cast<void>(draw(100));
    EXPECT_EQ(builds(), 1U) << "a hundred frames, no new sample";

    take(gpuSampleAt(1.0, "GPU of the second sample"));
    text = draw(10);
    EXPECT_EQ(builds(), 2U) << "one new sample";
    EXPECT_TRUE(text.contains("GPU of the second sample")) << text;
    EXPECT_FALSE(text.contains("GPU of the first sample")) << "stale: " << text;

    // The same figures, from a generation whose probe gives no utilization: N/A, not the last percentage.
    Domain::ProcessSample unread = gpuSampleAt(2.0, "GPU of the second sample");
    unread.gpuUtilizationSupported = false;
    take(unread);
    text = draw(10);
    EXPECT_EQ(builds(), 3U);
    const std::size_t breakdown = text.find("Per-GPU Breakdown:");
    ASSERT_NE(breakdown, std::string::npos) << text;
    EXPECT_FALSE(text.substr(breakdown).contains("37.5%")) << "stale: " << text;

    // Another process: nothing of the first one's until its own sample, and then that sample's text.
    panel->setSelectedPid(PID + 1, START_TICKS);
    EXPECT_FALSE(draw(2).contains("GPU of the second sample"));
    EXPECT_EQ(builds(), 3U) << "nothing to say yet";
    Domain::ProcessSample other = gpuSampleAt(2.0, "GPU of another process");
    const auto otherSnapshot = std::make_shared<Domain::ProcessSnapshot>(*other.snapshot);
    otherSnapshot->pid = PID + 1;
    other.snapshot = otherSnapshot;
    take(other);
    text = draw(10);
    EXPECT_EQ(builds(), 4U);
    EXPECT_TRUE(text.contains("GPU of another process")) << text;

    // Detached and attached again: the first process selected afresh, sampled by a model that counts from the start.
    panel->onDetach();
    panel->setSelectedPid(-1, 0);
    panel->onAttach();
    panel->setSelectedPid(PID, START_TICKS);
    take(gpuSampleAt(0.0, "GPU of the new model"));
    text = draw(10);
    EXPECT_EQ(builds(), 5U) << "a version seen before isn't the same sample";
    EXPECT_TRUE(text.contains("GPU of the new model")) << text;
    EXPECT_FALSE(text.contains("GPU of another process") || text.contains("GPU of the first sample")) << "stale: " << text;
}

TEST_F(ProcessDetailsPanelRenderTest, ARequestedGpuTabIsSelected)
{
    const auto panel = activePanel();
    panel->setSelectedPid(PID, START_TICKS);
    const std::vector samples{sampleAt(0.0, 10.0), sampleAt(1.0, 11.0)};
    panel->updateWithSamples(samples, 1.0F);
    panel->requestTab(SelectOverride::DetailsTab::Gpu);
    static_cast<void>(renderAndCapture(*panel));
    const std::string text = renderAndCapture(*panel);
    // The GPU tab: this process reported no GPU figures, so its empty state, not the Overview.
    EXPECT_TRUE(text.contains("GPU")) << text;
    EXPECT_FALSE(text.contains("Identity")) << text;
    const std::vector<std::string> tabs = detailsTabLabels();
    EXPECT_TRUE(std::ranges::any_of(tabs, [](const std::string& label) { return label.contains("GPU"); }));
}

// #4603: the tab a ShowProcessDetailsEvent names (TASKSMACK_DETAILS_TAB, a demo's details= step) is the one shown; the
// event isn't consumed, so the shell below still brings Process Details forward from it.
TEST_F(ProcessDetailsPanelRenderTest, TheTabAShowProcessDetailsEventNamesIsSelected)
{
    const auto panel = activePanel();
    panel->setSelectedPid(PID, START_TICKS);
    const std::vector samples{sampleAt(0.0, 10.0), sampleAt(1.0, 11.0)};
    panel->updateWithSamples(samples, 1.0F);
    Core::ShowProcessDetailsEvent show(SelectOverride::DetailsTab::Gpu);
    panel->onEvent(show);
    EXPECT_FALSE(show.isHandled());
    static_cast<void>(renderAndCapture(*panel));
    const std::string text = renderAndCapture(*panel);
    EXPECT_TRUE(text.contains("GPU")) << text;
    EXPECT_FALSE(text.contains("Identity")) << text;
}

TEST_F(ProcessDetailsPanelRenderTest, ReselectingTheShownProcessKeepsItsHistoryAndAReusedPidDoesNot)
{
    const auto panel = activePanel();
    panel->setSelectedPid(PID, START_TICKS);
    const std::vector samples{sampleAt(0.0, 10.0), sampleAt(1.0, 11.0)};
    panel->updateWithSamples(samples, 1.0F);
    ASSERT_NE(panel->displayedSnapshot(), nullptr);
    const std::uint64_t version = panel->lastSampleVersion();
    ASSERT_GT(version, 0U);

    // The same process again (a click on its row): nothing is reset.
    panel->setSelectedPid(PID, START_TICKS);
    EXPECT_NE(panel->displayedSnapshot(), nullptr);
    EXPECT_EQ(panel->lastSampleVersion(), version);

    // The same PID with another start time is another process: a new selection.
    panel->setSelectedPid(PID, START_TICKS + 1);
    EXPECT_EQ(panel->displayedSnapshot(), nullptr);
    EXPECT_EQ(panel->lastSampleVersion(), 0U);
}

TEST_F(ProcessDetailsPanelRenderTest, ThePanelWithoutTheOptionalReadersStillRenders)
{
    // The two-reader constructor: actions and environment, no connections, modules or security reader.
    ProcessDetailsPanel panel(std::make_unique<TestMocks::MockProcessActions>(),
                              std::make_unique<TestMocks::MockProcessEnvironmentReader>());
    App::ActiveTabChangedEvent shown(App::MainTab::ProcessDetails);
    panel.onEvent(shown);
    panel.setSelectedPid(PID, START_TICKS);
    const std::vector samples{sampleAt(0.0, 10.0)};
    panel.updateWithSamples(samples, 1.0F);
    static_cast<void>(renderAndCapture(panel));
    const std::string text = renderAndCapture(panel);
    EXPECT_TRUE(text.contains("Identity")) << text;
    EXPECT_TRUE(text.contains("Environment")) << text;
}

TEST_F(ProcessDetailsPanelRenderTest, AProcessThatLeavesTheListIsReportedExited)
{
    const auto panel = activePanel();
    EXPECT_FALSE(panel->showsRunningProcess());
    panel->setSelectedPid(PID, START_TICKS);
    EXPECT_FALSE(panel->showsRunningProcess()); // selected, not yet sampled
    const std::vector first{sampleAt(0.0, 10.0)};
    panel->updateWithSamples(first, 1.0F);
    EXPECT_TRUE(panel->showsRunningProcess());
    EXPECT_FALSE(panel->selectedProcessExited());
    static_cast<void>(renderAndCapture(*panel));

    const std::vector gone{emptySampleAt(1.0)};
    panel->updateWithSamples(gone, 1.0F);
    // What the UI training driver reads to replace the process, and not count the pane as Details (#2343).
    EXPECT_FALSE(panel->showsRunningProcess());
    EXPECT_TRUE(panel->selectedProcessExited());
    const std::string text = renderAndCapture(*panel);
    EXPECT_TRUE(text.contains("Process exited")) << text;
    EXPECT_TRUE(text.contains("server (PID 4242) is no longer running")) << text;

    // Another selection clears it.
    panel->setSelectedPid(PID + 1, START_TICKS);
    EXPECT_FALSE(panel->selectedProcessExited());
}

TEST_F(ProcessDetailsPanelRenderTest, AnInactivePanelDrawsNothing)
{
    const auto panel = activePanel();
    panel->setSelectedPid(PID, START_TICKS);
    const std::vector samples{sampleAt(0.0, 10.0)};
    panel->updateWithSamples(samples, 1.0F);
    App::ActiveTabChangedEvent away(App::MainTab::Processes);
    panel->onEvent(away);
    EXPECT_TRUE(renderAndCapture(*panel).empty());
}

// --- The Actions block's dialogs when the process exits or the selection changes (#2117) ----------

/// The topmost open modal's name, or empty when none is open.
[[nodiscard]] std::string topModalTitle()
{
    const ImGuiWindow* modal = ImGui::GetTopMostPopupModal();
    return modal != nullptr ? std::string(modal->Name) : std::string{};
}

/// Whether ImGui has any popup open at all: what KeyboardInput::anyPopupOpen() asks before it lets a
/// shortcut through. A modal left on the stack without being submitted turns them all off (#2117).
[[nodiscard]] bool anyPopupOpen()
{
    return ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel);
}

/// A panel with mock actions that can kill and dump, shown as the active tab, with "server" selected
/// and sampled once.
class ProcessDetailsDialogsTest : public ProcessDetailsPanelRenderTest
{
  protected:
    void SetUp() override
    {
        ProcessDetailsPanelRenderTest::SetUp();
        auto actions = std::make_unique<TestMocks::MockProcessActions>();
        Platform::ProcessActionCapabilities caps;
        caps.canTerminate = true;
        caps.canKill = true;
        caps.canCreateDump = true;
        actions->setCapabilities(caps);
        m_Mock = actions.get();
        m_Panel = std::make_unique<ProcessDetailsPanel>(std::move(actions));
        // The panel's dump view reads this session's elevation (#4141): pinned, so an elevated run behaves the same.
        dumpView().setNoDefaultFolder(false);
        App::ActiveTabChangedEvent shown(App::MainTab::ProcessDetails);
        m_Panel->onEvent(shown);
        m_Panel->setSelectedPid(PID, START_TICKS);
        const std::vector samples{sampleAt(1.0, 10.0)};
        m_Panel->updateWithSamples(samples, 1.0F);
        static_cast<void>(renderAndCapture(*m_Panel));
    }

    void TearDown() override
    {
        // Before the ImGui context goes: the panel's dump view cancels a dump in flight and waits for it.
        m_Panel.reset();
        ProcessDetailsPanelRenderTest::TearDown();
    }

    /// "server" leaves the process list; returns the text of the frame drawn after.
    [[nodiscard]] std::string exitProcess()
    {
        const std::vector gone{emptySampleAt(2.0)};
        m_Panel->updateWithSamples(gone, 1.0F);
        return renderAndCapture(*m_Panel);
    }

    /// The dump view's confirm for "server", asked for as its button does, drawn until it is open.
    void openDumpConfirm()
    {
        dumpView().request({.pid = PID, .startTimeTicks = START_TICKS}, "server", std::filesystem::path("dumps"), m_Mock);
        static_cast<void>(dumpView().takeConfirmCheck(m_Mock, true)); // its folder, checked on the worker (#3155)
        static_cast<void>(renderAndCapture(*m_Panel));
        static_cast<void>(renderAndCapture(*m_Panel));
        ASSERT_TRUE(topModalTitle().starts_with("Create a dump file of server (PID 4242)?")) << topModalTitle();
    }

    /// Presses the open dump confirm's own button and draws until the dump is running.
    void startDump()
    {
        const ImGuiWindow* modal = ImGui::GetTopMostPopupModal();
        ASSERT_NE(modal, nullptr);
        ImGui::ActivateItemByID(ImHashStr(DumpDetail::CONFIRM_LABEL, 0, modal->ID));
        static_cast<void>(renderAndCapture(*m_Panel));
        static_cast<void>(renderAndCapture(*m_Panel));
        ASSERT_TRUE(dumpView().busy());
    }

    /// Presses and releases Escape over two frames.
    void pressEscape()
    {
        ImGui::GetIO().AddKeyEvent(ImGuiKey_Escape, true);
        static_cast<void>(renderAndCapture(*m_Panel));
        ImGui::GetIO().AddKeyEvent(ImGuiKey_Escape, false);
        static_cast<void>(renderAndCapture(*m_Panel));
    }

    [[nodiscard]] ProcessDumpView& dumpView()
    {
        return m_Panel->actionsViewForTesting().dumpView();
    }

    TestMocks::MockProcessActions* m_Mock = nullptr; // owned by m_Panel
    std::unique_ptr<ProcessDetailsPanel> m_Panel;
};

TEST_F(ProcessDetailsDialogsTest, AKillConfirmClosesWhenItsProcessExits)
{
    m_Panel->requestKillSelected();
    static_cast<void>(renderAndCapture(*m_Panel));
    static_cast<void>(renderAndCapture(*m_Panel));
    ASSERT_TRUE(topModalTitle().starts_with("Kill")) << topModalTitle();

    const std::string text = exitProcess();
    EXPECT_TRUE(text.contains("Process exited")) << text;
    static_cast<void>(renderAndCapture(*m_Panel));
    EXPECT_EQ(topModalTitle(), "");
    EXPECT_FALSE(anyPopupOpen()); // nothing stale left to turn the shortcuts off
    EXPECT_FALSE(m_Panel->actionsViewForTesting().confirmPending());
    EXPECT_EQ(m_Mock->killCount(), 0);
}

TEST_F(ProcessDetailsDialogsTest, ADumpConfirmClosesWhenItsProcessExits)
{
    openDumpConfirm();

    static_cast<void>(exitProcess());
    static_cast<void>(renderAndCapture(*m_Panel));
    EXPECT_EQ(topModalTitle(), "");
    EXPECT_FALSE(anyPopupOpen());
    EXPECT_FALSE(dumpView().active());
    EXPECT_EQ(m_Mock->createDumpCount(), 0);
}

TEST_F(ProcessDetailsDialogsTest, ADumpConfirmClosesWhenAnotherProcessIsSelected)
{
    openDumpConfirm();

    // Another process, not sampled yet: the pane says it is not found, and the dialogs still run.
    m_Panel->setSelectedPid(PID + 1, START_TICKS + 1);
    static_cast<void>(renderAndCapture(*m_Panel));
    static_cast<void>(renderAndCapture(*m_Panel));
    EXPECT_EQ(topModalTitle(), "");
    EXPECT_FALSE(anyPopupOpen());
    EXPECT_FALSE(dumpView().active());
    EXPECT_EQ(m_Mock->createDumpCount(), 0);
}

TEST_F(ProcessDetailsDialogsTest, ADumpInFlightKeepsItsProgressAndShowsItsResultAfterItsProcessExits)
{
    m_Mock->holdDump();
    m_Mock->setDumpResult(std::unexpected(std::string("The process exited while its dump was being written")));
    openDumpConfirm();
    startDump();

    const std::string text = exitProcess();
    EXPECT_TRUE(text.contains("Process exited")) << text;
    static_cast<void>(renderAndCapture(*m_Panel));
    EXPECT_TRUE(topModalTitle().starts_with("Creating dump file")) << topModalTitle(); // its Cancel still there
    EXPECT_TRUE(dumpView().busy());

    // The dump ends: its result is taken in and shown without another selection.
    m_Mock->releaseDump();
    for (int frame = 0; frame < 400 && !dumpView().result().has_value(); ++frame)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        static_cast<void>(renderAndCapture(*m_Panel));
    }
    ASSERT_TRUE(dumpView().result().has_value());
    static_cast<void>(renderAndCapture(*m_Panel));
    // The progress dialog, now showing the result: ImGui keeps the title it was opened with as the
    // window's name, so the result's own title and text are checked on the view.
    EXPECT_TRUE(topModalTitle().ends_with("###ProcessDump")) << topModalTitle();
    const DumpDetail::DumpMessage message = dumpView().result().value_or(DumpDetail::DumpMessage{});
    EXPECT_EQ(message.title, "Couldn't create a dump file");
    EXPECT_TRUE(message.text.contains("The process exited")) << message.text;

    // Escape closes it, and nothing is left open.
    pressEscape();
    static_cast<void>(renderAndCapture(*m_Panel));
    EXPECT_EQ(topModalTitle(), "");
    EXPECT_FALSE(anyPopupOpen());
    EXPECT_FALSE(dumpView().active());
    EXPECT_EQ(m_Mock->createDumpCount(), 1);
}

} // namespace
} // namespace App
