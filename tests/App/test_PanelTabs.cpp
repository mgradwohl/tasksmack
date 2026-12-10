#include "App/MainTabId.h"
#include "App/Panel.h"
#include "App/PanelTabs.h"
#include "Core/Event.h"
#include "Core/WindowEvents.h"

#include <gtest/gtest.h>

#include <functional>
#include <stdexcept>
#include <string>
#include <vector>

namespace App
{
namespace
{

class RecordingPanel final : public Panel
{
  public:
    RecordingPanel(const std::string& name, std::vector<std::string>& calls) : Panel(name), m_Calls(calls)
    {}

    void onAttach() override
    {
        m_Calls.get().push_back(name() + ":attach");
    }

    void onDetach() override
    {
        m_Calls.get().push_back(name() + ":detach");
    }

    void onUpdate(float deltaTime) override
    {
        lastDeltaTime = deltaTime;
        m_Calls.get().push_back(name() + ":update");
    }

    void onEvent(Core::Event& event) override
    {
        lastEvent = &event;
        m_Calls.get().push_back(name() + ":event");
    }

    void renderContent() override
    {
        m_Calls.get().push_back(name() + ":content");
    }

    float lastDeltaTime = 0.0F;
    Core::Event* lastEvent = nullptr;

  private:
    std::reference_wrapper<std::vector<std::string>> m_Calls;
};

TEST(PanelTabsTest, RegistrationDrivesSelectionLabelsAndContent)
{
    std::vector<std::string> calls;
    RecordingPanel system("system", calls);
    RecordingPanel processes("processes", calls);
    RecordingPanel details("details", calls);
    RecordingPanel extra("extra", calls);
    std::string detailsLabel = "Select a process";
    PanelTabs tabs{
        {.panel = system, .id = MainTab::SystemOverview, .label = [] { return "hostname"; }},
        {.panel = processes, .id = MainTab::Processes, .label = [] { return "Processes"; }},
        {.panel = details, .id = MainTab::ProcessDetails, .label = [&detailsLabel] { return detailsLabel.c_str(); }},
        {.panel = extra, .id = MainTab::Services, .label = [] { return "Fourth tab"; }},
    };

    EXPECT_EQ(tabs.tabs().size(), 4U);
    EXPECT_EQ(&tabs.activeTab().panel.get(), &system);
    EXPECT_EQ(tabs.activeTab().id, MainTab::SystemOverview);
    tabs.renderContent();

    tabs.select(1);
    EXPECT_EQ(tabs.activeTab().id, MainTab::Processes);
    tabs.renderContent();

    tabs.select(2);
    EXPECT_EQ(tabs.activeTab().id, MainTab::ProcessDetails);
    EXPECT_STREQ(tabs.activeTab().label(), "Select a process");
    // Force label storage to change; the provider must not retain an old c_str().
    detailsLabel = std::string(128, 'x');
    EXPECT_STREQ(tabs.activeTab().label(), detailsLabel.c_str());
    tabs.renderContent();

    tabs.select(3);
    EXPECT_EQ(tabs.activeTab().id, MainTab::Services);
    EXPECT_STREQ(tabs.activeTab().label(), "Fourth tab");
    tabs.renderContent();
    EXPECT_EQ(calls, (std::vector<std::string>{"system:content", "processes:content", "details:content", "extra:content"}));

    const auto* previousTab = &tabs.activeTab();
    tabs.select(3);
    EXPECT_EQ(previousTab, &tabs.activeTab());
    tabs.select(0);
    EXPECT_NE(previousTab, &tabs.activeTab());
}

TEST(PanelTabsTest, KeepsEachTabsIdAndOwnsLabelProviderValues)
{
    std::vector<std::string> calls;
    RecordingPanel panel("panel", calls);
    PanelTabs tabs{
        {.panel = panel, .id = MainTab::Startup, .label = [] { return "Panel"; }},
        {.panel = panel, .id = MainTab::Connections, .label = [label = std::string("Owned label")] { return label.c_str(); }},
    };

    EXPECT_EQ(tabs.activeTab().id, MainTab::Startup);

    tabs.select(1);
    EXPECT_EQ(tabs.activeTab().id, MainTab::Connections);
    EXPECT_STREQ(tabs.activeTab().label(), "Owned label");
}

TEST(PanelTabsTest, ForwardsLifecycleToInactiveTabsAndDetachesInReverse)
{
    std::vector<std::string> calls;
    RecordingPanel first("first", calls);
    RecordingPanel second("second", calls);
    PanelTabs tabs{
        {.panel = first, .id = MainTab::SystemOverview, .label = [] { return "First"; }},
        {.panel = second, .id = MainTab::Processes, .label = [] { return "Second"; }},
    };
    Core::WindowCloseEvent event;
    constexpr float DELTA_TIME = 0.25F;

    tabs.onAttach();
    tabs.onUpdate(DELTA_TIME);
    tabs.onEvent(event);
    tabs.onDetach();

    EXPECT_EQ(calls,
              (std::vector<std::string>{"first:attach",
                                        "second:attach",
                                        "first:update",
                                        "second:update",
                                        "first:event",
                                        "second:event",
                                        "second:detach",
                                        "first:detach"}));
    EXPECT_FLOAT_EQ(first.lastDeltaTime, DELTA_TIME);
    EXPECT_FLOAT_EQ(second.lastDeltaTime, DELTA_TIME);
    EXPECT_EQ(first.lastEvent, &event);
    EXPECT_EQ(second.lastEvent, &event);
}

TEST(PanelTabsTest, RejectsEmptyRegistryAndInvalidSelection)
{
    EXPECT_THROW((PanelTabs{}), std::invalid_argument);

    std::vector<std::string> calls;
    RecordingPanel panel("panel", calls);
    PanelTabs tabs{{.panel = panel, .id = MainTab::SystemOverview, .label = [] { return "Panel"; }}};
    EXPECT_THROW(tabs.select(tabs.tabs().size()), std::out_of_range);
    EXPECT_EQ(&tabs.activeTab().panel.get(), &panel);
}

/// A panel whose onDetach() records and then throws.
class ThrowingDetachPanel final : public Panel
{
  public:
    ThrowingDetachPanel(const std::string& name, std::vector<std::string>& calls) : Panel(name), m_Calls(calls)
    {}

    void onDetach() override
    {
        m_Calls.get().push_back(name() + ":detach");
        throw std::runtime_error("ThrowingDetachPanel::onDetach always throws");
    }

    void renderContent() override
    {}

  private:
    std::reference_wrapper<std::vector<std::string>> m_Calls;
};

// #1124: one panel throwing while detaching doesn't stop the others detaching.
TEST(PanelTabsTest, DetachContinuesPastAPanelThatThrows)
{
    std::vector<std::string> calls;
    RecordingPanel first("first", calls);
    ThrowingDetachPanel middle("middle", calls);
    RecordingPanel last("last", calls);
    PanelTabs tabs{
        {.panel = first, .id = MainTab::SystemOverview, .label = [] { return "First"; }},
        {.panel = middle, .id = MainTab::Processes, .label = [] { return "Middle"; }},
        {.panel = last, .id = MainTab::ProcessDetails, .label = [] { return "Last"; }},
    };

    EXPECT_NO_THROW(tabs.onDetach());
    EXPECT_EQ(calls, (std::vector<std::string>{"last:detach", "middle:detach", "first:detach"}));
}

} // namespace
} // namespace App
