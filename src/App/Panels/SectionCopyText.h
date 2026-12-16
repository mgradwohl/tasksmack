#pragma once

// The text a list section's Copy puts on the clipboard (#4033): one line per row with a tab between cells, under a
// line of column names, so it pastes into a spreadsheet as a table.

#include <algorithm>
#include <cstddef>
#include <initializer_list>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace App::SectionCopyText
{

/// Appends @p cells to @p text as one line, leaving out a cell that is none: a column the table doesn't show. A tab or line break inside a
/// cell (an environment variable can hold either) becomes a space, or it would start a new cell or row where it is pasted.
/// Nothing else is changed: a cell starting with '=' or '-' is not guarded against a spreadsheet reading it as a
/// formula, since the guard would be wrong text everywhere else it is pasted. The user guide says to paste as text.
inline void appendLine(std::string& text, std::span<const std::optional<std::string_view>> cells)
{
    bool first = true;
    for (const std::optional<std::string_view>& cell : cells)
    {
        if (!cell.has_value())
        {
            continue;
        }
        if (!first)
        {
            text += '\t';
        }
        first = false;
        const std::size_t start = text.size();
        text += *cell;
        std::replace_if(
            text.begin() + static_cast<std::ptrdiff_t>(start), text.end(), [](char c) { return c == '\t' || c == '\n' || c == '\r'; }, ' ');
    }
    text += '\n';
}

/// The same, of a braced list.
inline void appendLine(std::string& text, std::initializer_list<std::optional<std::string_view>> cells)
{
    appendLine(text, std::span(cells.begin(), cells.size()));
}

/// @p cell where its column is @p shown, else none.
[[nodiscard]] constexpr std::optional<std::string_view> cellIf(bool shown, std::string_view cell) noexcept
{
    return shown ? std::optional{cell} : std::nullopt;
}

} // namespace App::SectionCopyText
