#pragma once

// The main window's tabs, by identity (#4413). ShellLayer registers them in this order (PanelTabs), the
// active one travels in ActiveTabChangedEvent, and each panel asks for its own by enumerator, so a tab
// named wrongly is a compile error rather than a panel that never samples or draws.
//
// Each tab's registered id (mainTabName()) is what a user or a script names it by: TASKSMACK_TAB and the
// demo's tab= match it, ignoring case (SelectOverride::findTab()), the exit log names a slow panel by it, and
// the PGO training plan's workloads are keyed by it. Those strings are this table's, and they must not
// change: tools/screenshots.ps1 and .sh pass TASKSMACK_TAB=SystemInfo. No tab name is saved in config.toml.
//
// Pure data, with no ImGui or Core, so the training plan's header can use it.

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>
#include <utility>

namespace App
{

/// The main tabs, in the order the tab bar draws them and the panels are attached and updated.
enum class MainTab : std::uint8_t
{
    SystemOverview, ///< the machine tab, labelled with the hostname
    Processes,
    ProcessDetails,
    Services,    // #800
    Startup,     // #801
    Connections, // #3066
    SystemInfo,  ///< System Information (#1399), last
};

/// The last enumerator. A tab added after it must move this, and the static_assert below then fails until the
/// name table has the new tab's entry. A tab added before it fails that assert at once: the entries after it
/// are out of order.
inline constexpr MainTab LAST_MAIN_TAB = MainTab::SystemInfo;

inline constexpr std::size_t MAIN_TAB_COUNT = static_cast<std::size_t>(std::to_underlying(LAST_MAIN_TAB)) + 1;

/// One tab and its registered id.
struct MainTabName
{
    MainTab tab;
    std::string_view name;
};

/// Every tab's registered id, one entry per enumerator, in enumerator order.
inline constexpr std::array<MainTabName, MAIN_TAB_COUNT> MAIN_TAB_NAMES{
    {
        {.tab = MainTab::SystemOverview, .name = "SystemOverview"},
        {.tab = MainTab::Processes, .name = "Processes"},
        {.tab = MainTab::ProcessDetails, .name = "ProcessDetails"},
        {.tab = MainTab::Services, .name = "Services"},
        {.tab = MainTab::Startup, .name = "Startup"},
        {.tab = MainTab::Connections, .name = "Connections"},
        {.tab = MainTab::SystemInfo, .name = "SystemInfo"},
    },
};

namespace Detail
{
/// Whether MAIN_TAB_NAMES has entry i for enumerator i, every name nonempty and no two the same.
[[nodiscard]] consteval bool mainTabNamesAreComplete()
{
    for (std::size_t i = 0; i < MAIN_TAB_NAMES.size(); ++i)
    {
        if (static_cast<std::size_t>(std::to_underlying(MAIN_TAB_NAMES[i].tab)) != i || MAIN_TAB_NAMES[i].name.empty())
        {
            return false;
        }
        for (std::size_t j = 0; j < i; ++j)
        {
            if (MAIN_TAB_NAMES[j].name == MAIN_TAB_NAMES[i].name)
            {
                return false;
            }
        }
    }
    return true;
}
} // namespace Detail

static_assert(Detail::mainTabNamesAreComplete(), "MAIN_TAB_NAMES needs one entry per MainTab, in order, with unique names");

/// The registered id of @p tab ("SystemOverview", "Processes", ...).
[[nodiscard]] constexpr std::string_view mainTabName(const MainTab tab) noexcept
{
    const auto index = static_cast<std::size_t>(std::to_underlying(tab));
    return index < MAIN_TAB_NAMES.size() ? MAIN_TAB_NAMES[index].name : std::string_view{};
}

/// The tab whose registered id is exactly @p name (case matters: TASKSMACK_TAB's looser matching is
/// SelectOverride::findTab()'s); nullopt for any other string.
[[nodiscard]] constexpr std::optional<MainTab> parseMainTab(const std::string_view name) noexcept
{
    for (const MainTabName& entry : MAIN_TAB_NAMES)
    {
        if (entry.name == name)
        {
            return entry.tab;
        }
    }
    return std::nullopt;
}

} // namespace App
