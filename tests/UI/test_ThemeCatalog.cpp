/// @file test_ThemeCatalog.cpp
/// @brief Tests for UI::ThemeCatalog, the list merge behind Theme::loadThemes() (#1127)

#include "UI/ThemeCatalog.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <string>
#include <vector>

namespace UI
{
namespace
{

struct Info
{
    std::string id;
    std::string name;
};

/// A theme as Theme holds it: metadata with its colours (#4429), the colours stood in for by a marker.
struct Loaded
{
    Info info;
    std::string marker;
};

std::vector<std::string> ids(const std::vector<Loaded>& themes)
{
    std::vector<std::string> out;
    out.reserve(themes.size());
    for (const auto& theme : themes)
    {
        out.push_back(theme.info.id);
    }
    return out;
}

TEST(ThemeCatalogTest, UserThemesAreAddedAlongsideBuiltIns)
{
    std::vector<Loaded> themes{
        {.info = {.id = "arctic-fire", .name = "Arctic Fire"}, .marker = "builtin-arctic"},
        {.info = {.id = "dracula", .name = "Dracula"}, .marker = "builtin-dracula"},
    };

    ThemeCatalog::mergeById(themes, {{.info = {.id = "mine", .name = "Mine"}, .marker = "user-mine"}}, &Loaded::info);

    EXPECT_EQ(ids(themes), (std::vector<std::string>{"arctic-fire", "dracula", "mine"}));
    EXPECT_EQ(themes[2].marker, "user-mine");
}

TEST(ThemeCatalogTest, UserThemeOverridesBuiltInWithTheSameId)
{
    std::vector<Loaded> themes{
        {.info = {.id = "arctic-fire", .name = "Arctic Fire"}, .marker = "builtin-arctic"},
        {.info = {.id = "dracula", .name = "Dracula"}, .marker = "builtin-dracula"},
    };

    ThemeCatalog::mergeById(themes, {{.info = {.id = "dracula", .name = "Dracula"}, .marker = "user-dracula"}}, &Loaded::info);

    ASSERT_EQ(themes.size(), 2U);
    const auto dracula = ThemeCatalog::indexOfId(themes, "dracula", &Loaded::info);
    const auto arctic = ThemeCatalog::indexOfId(themes, "arctic-fire", &Loaded::info);
    ASSERT_TRUE(dracula.has_value());
    ASSERT_TRUE(arctic.has_value());
    EXPECT_EQ(themes[dracula.value()].marker, "user-dracula");
    EXPECT_EQ(themes[arctic.value()].marker, "builtin-arctic");
}

TEST(ThemeCatalogTest, MergedListIsSortedByNameWithEachThemesColoursKept)
{
    std::vector<Loaded> themes{
        {.info = {.id = "b", .name = "Bravo"}, .marker = "b"},
        {.info = {.id = "d", .name = "Delta"}, .marker = "d"},
    };

    ThemeCatalog::mergeById(
        themes,
        {{.info = {.id = "c", .name = "Charlie"}, .marker = "c"}, {.info = {.id = "a", .name = "Alpha"}, .marker = "a"}},
        &Loaded::info);

    EXPECT_EQ(ids(themes), (std::vector<std::string>{"a", "b", "c", "d"}));
    for (const Loaded& theme : themes)
    {
        EXPECT_EQ(theme.marker, theme.info.id);
    }
}

TEST(ThemeCatalogTest, SortByNameKeepsEachThemesColoursAndTheOrderOfEqualNames)
{
    std::vector<Loaded> themes{
        {.info = {.id = "zed", .name = "Zed"}, .marker = "zed-colours"},
        {.info = {.id = "twin-a", .name = "Twin"}, .marker = "twin-a-colours"},
        {.info = {.id = "alpha", .name = "Alpha"}, .marker = "alpha-colours"},
        {.info = {.id = "twin-b", .name = "Twin"}, .marker = "twin-b-colours"},
    };

    ThemeCatalog::sortByName(themes, &Loaded::info);

    EXPECT_EQ(ids(themes), (std::vector<std::string>{"alpha", "twin-a", "twin-b", "zed"}));
    for (const Loaded& theme : themes)
    {
        EXPECT_EQ(theme.marker, theme.info.id + "-colours");
    }
}

TEST(ThemeCatalogTest, SortByNameOfMetadataAloneAndOfAnEmptyList)
{
    std::vector<Info> infos{{.id = "b", .name = "Bravo"}, {.id = "a", .name = "Alpha"}};
    ThemeCatalog::sortByName(infos);
    ASSERT_EQ(infos.size(), 2U);
    EXPECT_EQ(infos[0].id, "a");
    EXPECT_EQ(infos[1].id, "b");

    std::vector<Info> none;
    ThemeCatalog::sortByName(none);
    EXPECT_TRUE(none.empty());
}

TEST(ThemeCatalogTest, IndexOfIdFindsPresentAndMissingIds)
{
    const std::vector<Info> themes{{.id = "x", .name = "X"}, {.id = "y", .name = "Y"}};
    EXPECT_EQ(ThemeCatalog::indexOfId(themes, "y"), 1U) << "the item itself is the metadata by default";
    EXPECT_FALSE(ThemeCatalog::indexOfId(themes, "z").has_value());
}

} // namespace
} // namespace UI
