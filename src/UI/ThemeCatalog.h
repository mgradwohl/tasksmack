#pragma once

// Pure list operations behind Theme::loadThemes(), kept free of ImGui so they can be unit-tested
// (Theme.cpp itself is not linked into the tests).

#include <algorithm>
#include <cstddef>
#include <functional>
#include <numeric>
#include <optional>
#include <string_view>
#include <utility>
#include <vector>

namespace UI::ThemeCatalog
{

/// Index of the theme with `id` in `themes`, if any. @p proj gives an item's metadata (its `id` and `name`): the
/// item itself by default, `&LoadedTheme::info` for Theme's list.
template<typename Item, typename Proj = std::identity>
[[nodiscard]] std::optional<std::size_t> indexOfId(const std::vector<Item>& themes, std::string_view id, Proj proj = {})
{
    const auto it = std::ranges::find_if(themes, [id, &proj](const Item& theme) { return std::invoke(proj, theme).id == id; });
    if (it == themes.end())
    {
        return std::nullopt;
    }
    return static_cast<std::size_t>(it - themes.begin());
}

/// Sorts @p themes by name, stably, as discovery sorts a single directory. @p proj gives an item's metadata, as for
/// indexOfId(). It sorts a list of indexes and then moves each theme once, into its place, instead of swapping whole
/// themes: each holds a ColorScheme of about 150 colours, and sorting them in place sent clang-tidy's static analyzer
/// past 9 GB on the file that did it (#4429).
template<typename Item, typename Proj = std::identity> void sortByName(std::vector<Item>& themes, Proj proj = {})
{
    std::vector<std::size_t> order(themes.size());
    std::ranges::iota(order, std::size_t{0});
    std::ranges::stable_sort(
        order, {}, [&themes, &proj](std::size_t index) -> const auto& { return std::invoke(proj, themes[index]).name; });
    std::vector<Item> sorted;
    sorted.reserve(themes.size());
    for (const std::size_t index : order)
    {
        sorted.push_back(std::move(themes[index]));
    }
    themes = std::move(sorted);
}

/// Merges `incoming` themes into `themes`: a theme whose id is already present replaces it, any other is added. The
/// result is sorted by name, stably, as discovery sorts a single directory. User themes are layered over the
/// built-ins this way instead of replacing the whole list, which hid every built-in theme as soon as one user theme
/// existed (#1127). One list of whole themes, so no second list can fall out of step with it (#4429).
template<typename Item, typename Proj = std::identity> void mergeById(std::vector<Item>& themes, std::vector<Item> incoming, Proj proj = {})
{
    for (Item& theme : incoming)
    {
        if (const auto existing = indexOfId(themes, std::invoke(proj, theme).id, proj))
        {
            themes[*existing] = std::move(theme);
        }
        else
        {
            themes.push_back(std::move(theme));
        }
    }
    sortByName(themes, proj);
}

} // namespace UI::ThemeCatalog
