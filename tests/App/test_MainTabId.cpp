/// @file test_MainTabId.cpp
/// @brief The main tabs' identity (#4413): the enum's registered ids, the name parse, and the event that
/// carries the tab.

#include "App/ActiveTabChangedEvent.h"
#include "App/MainTabId.h"
#include "Core/Event.h"

#include <gtest/gtest.h>

#include <optional>
#include <string_view>

namespace App
{
namespace
{

// The ids TASKSMACK_TAB, the demo's tab=, the exit log and the training plan name the tabs by: they must
// read as they always have (tools/screenshots.* pass TASKSMACK_TAB=SystemInfo).
TEST(MainTabIdTest, EachTabKeepsItsRegisteredId)
{
    EXPECT_EQ(mainTabName(MainTab::SystemOverview), "SystemOverview");
    EXPECT_EQ(mainTabName(MainTab::Processes), "Processes");
    EXPECT_EQ(mainTabName(MainTab::ProcessDetails), "ProcessDetails");
    EXPECT_EQ(mainTabName(MainTab::Services), "Services");
    EXPECT_EQ(mainTabName(MainTab::Startup), "Startup");
    EXPECT_EQ(mainTabName(MainTab::Connections), "Connections");
    EXPECT_EQ(mainTabName(MainTab::SystemInfo), "SystemInfo");
    EXPECT_EQ(MAIN_TAB_COUNT, 7U);
}

TEST(MainTabIdTest, EveryIdParsesBackToItsTab)
{
    for (const MainTabName& entry : MAIN_TAB_NAMES)
    {
        EXPECT_EQ(parseMainTab(entry.name), std::optional<MainTab>{entry.tab}) << entry.name;
        EXPECT_EQ(parseMainTab(mainTabName(entry.tab)), std::optional<MainTab>{entry.tab}) << entry.name;
    }
    static_assert(parseMainTab("Connections") == MainTab::Connections);
}

// Exact: the looser TASKSMACK_TAB matching (case, aliases, visible text) is SelectOverride::findTab()'s.
TEST(MainTabIdTest, AnythingElseParsesToNothing)
{
    for (const std::string_view name : {"", "processes", "PROCESSES", " Processes", "Processes ", "Process Details", "System", "machine"})
    {
        EXPECT_FALSE(parseMainTab(name).has_value()) << name;
    }
}

// An enumerator outside the table (a cast, never a registered tab) names nothing rather than reading past it.
TEST(MainTabIdTest, AValueOutsideTheTableHasNoName)
{
    EXPECT_TRUE(mainTabName(static_cast<MainTab>(MAIN_TAB_COUNT)).empty());
}

// Moved from Core (#4413), the event keeps Core's type id and name, so Core::EventDispatcher routes it as before.
TEST(MainTabIdTest, TheEventCarriesTheTabAndDispatchesAsBefore)
{
    ActiveTabChangedEvent event(MainTab::Startup);
    EXPECT_EQ(event.tab(), MainTab::Startup);
    EXPECT_EQ(event.getEventType(), Core::EventType::ActiveTabChanged);
    EXPECT_EQ(ActiveTabChangedEvent::getStaticType(), Core::EventType::ActiveTabChanged);
    EXPECT_STREQ(event.getName(), "ActiveTabChanged");

    Core::EventDispatcher dispatcher(event);
    std::optional<MainTab> seen;
    EXPECT_TRUE(dispatcher.dispatch<ActiveTabChangedEvent>(
        [&seen](ActiveTabChangedEvent& e)
        {
            seen = e.tab();
            return false;
        }));
    EXPECT_EQ(seen, std::optional<MainTab>{MainTab::Startup});
}

} // namespace
} // namespace App
