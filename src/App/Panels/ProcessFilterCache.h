#pragma once

// When the Processes table's filtered (and sorted) indices must be rebuilt, and which processes the
// filter keeps. Pure, so both are unit-testable without an ImGui context (#1394, #838).

#include "Domain/AccountName.h"
#include "Platform/AsciiCase.h"
#include "Platform/Utf8CaseFold.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <cstdint>
#include <limits>
#include <string_view>

namespace App::ProcessFilterCache
{

/// True when indices built for snapshot generation `filterVersion` and search `cachedSearchTerm` no
/// longer describe the render cache. `adoptedVersion` must be the generation of the vector actually
/// held -- the version ProcessModel::tryCopySnapshotsIfNewer() returned with it, under the same lock
/// -- never one read from snapshotVersion() before adopting: a generation published between the two
/// would be adopted while the key still matched the old indices, and those indices would then
/// address the new, possibly shorter, vector (#1394).
[[nodiscard]] constexpr bool
isStale(std::uint64_t adoptedVersion, std::uint64_t filterVersion, std::string_view searchTerm, std::string_view cachedSearchTerm) noexcept
{
    return adoptedVersion != filterVersion || searchTerm != cachedSearchTerm;
}

/// Whether `term` is in a process's name or its command line, case aside, as the user guide says (#838), by
/// Unicode simple case folding (#4302: "émile" finds "Émile.exe"). Platform::containsFoldedCase() allocates
/// nothing, and ASCII text takes the ASCII scan, so a long command line costs about one pass per row.
[[nodiscard]] constexpr bool matches(std::string_view name, std::string_view command, std::string_view term) noexcept
{
    return Platform::containsFoldedCase(name, term) || Platform::containsFoldedCase(command, term);
}

/// As above, or `term` is in the owner's account (#3328): its short name, its domain, or "PC\\alice" across
/// the two (Domain::AccountName::matches()), so the filter finds a user by either name the User column writes.
[[nodiscard]] constexpr bool
matches(std::string_view name, std::string_view command, std::string_view userDomain, std::string_view user, std::string_view term) noexcept
{
    return matches(name, command, term) || Domain::AccountName::matches(userDomain, user, term);
}

/// Whether @p pid starts with the digits of @p term (#4757): typing a PID narrows to it digit by digit. A term
/// that isn't all digits matches no PID.
[[nodiscard]] constexpr bool matchesPid(std::int32_t pid, std::string_view term) noexcept
{
    if (term.empty() || pid < 0 || !std::ranges::all_of(term, [](char c) { return c >= '0' && c <= '9'; }))
    {
        return false;
    }
    std::array<char, std::numeric_limits<std::int32_t>::digits10 + 1> digits{};
    const auto written = std::to_chars(digits.data(), digits.data() + digits.size(), pid);
    return std::string_view(digits.data(), written.ptr).starts_with(term);
}

} // namespace App::ProcessFilterCache
