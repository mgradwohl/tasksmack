#include "WindowsThermalZones.h"

#include "PerfProviderApartment.h"
#include "WinString.h"
#include "WindowsPdhQuery.h"

// clang-format off
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <pdh.h>
#include <pdhmsg.h>
// clang-format on

#pragma comment(lib, "pdh.lib")

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <span>
#include <string>
#include <vector>

namespace Platform::WindowsThermalZones
{

namespace
{

/// Appends every instance's formatted value of @p counter to @p zones, after one collection. The result is how many
/// instances PDH reported, those with no valid value included (0 only when it reported none), or the PDH status.
[[nodiscard]] std::expected<std::size_t, PDH_STATUS> readCounterArray(PDH_HCOUNTER counter, std::vector<ZoneSample>& zones)
{
    DWORD bytes = 0;
    DWORD count = 0;
    PDH_STATUS status = PdhGetFormattedCounterArrayW(counter, PDH_FMT_DOUBLE, &bytes, &count, nullptr);
    if (static_cast<DWORD>(status) != PDH_MORE_DATA)
    {
        if (status == ERROR_SUCCESS)
        {
            return 0U; // no instances
        }
        return std::unexpected(status);
    }
    // The items come first, then their names, in the one buffer.
    std::vector<PDH_FMT_COUNTERVALUE_ITEM_W> buffer((bytes + sizeof(PDH_FMT_COUNTERVALUE_ITEM_W) - 1) /
                                                    sizeof(PDH_FMT_COUNTERVALUE_ITEM_W));
    status = PdhGetFormattedCounterArrayW(counter, PDH_FMT_DOUBLE, &bytes, &count, buffer.data());
    if (status != ERROR_SUCCESS)
    {
        return std::unexpected(status);
    }
    const std::size_t instances = std::min<std::size_t>(count, buffer.size());
    for (const PDH_FMT_COUNTERVALUE_ITEM_W& item : std::span(buffer.data(), instances))
    {
        if (item.szName == nullptr || (item.FmtValue.CStatus != PDH_CSTATUS_VALID_DATA && item.FmtValue.CStatus != PDH_CSTATUS_NEW_DATA))
        {
            continue;
        }
        // PDH_FMT_DOUBLE fills the union's doubleValue.
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-union-access)
        zones.push_back({.instance = WinString::wideToUtf8(item.szName), .kelvin = item.FmtValue.doubleValue});
    }
    return instances;
}

/// The real query: a PDH query open from sample to sample, its counter added once (#5182).
class PdhZoneQuery final : public ZoneQuery
{
  public:
    [[nodiscard]] PDH_STATUS open()
    {
        return PdhOpenQueryW(nullptr, 0, m_Query.put());
    }

    [[nodiscard]] std::uint32_t addCounter() override
    {
        const std::wstring path(COUNTER_PATH);
        return static_cast<std::uint32_t>(PdhAddEnglishCounterW(m_Query.get(), path.c_str(), 0, &m_Counter));
    }

    [[nodiscard]] std::uint32_t collect() override
    {
        return static_cast<std::uint32_t>(PdhCollectQueryData(m_Query.get()));
    }

    [[nodiscard]] std::expected<std::size_t, std::uint32_t> readZones(std::vector<ZoneSample>& zones) override
    {
        const std::expected<std::size_t, PDH_STATUS> result = readCounterArray(m_Counter, zones);
        if (!result.has_value())
        {
            return std::unexpected(static_cast<std::uint32_t>(result.error()));
        }
        return *result;
    }

    void removeCounter() override
    {
        if (m_Counter != nullptr)
        {
            static_cast<void>(PdhRemoveCounter(m_Counter));
            m_Counter = nullptr;
        }
    }

  private:
    Windows::UniquePdhQuery m_Query; // closed with the query; the counter goes with it
    PDH_HCOUNTER m_Counter = nullptr;
};

} // namespace

QueryFunctions systemQueryFunctions()
{
    return {
        .open = [] -> std::expected<std::unique_ptr<ZoneQuery>, std::uint32_t>
        {
            auto query = std::make_unique<PdhZoneQuery>();
            if (const auto status = static_cast<std::uint32_t>(query->open()); status != 0)
            {
                return std::unexpected(status);
            }
            return query;
        },
        // PDH's connection, and the perf providers it loaded, outlive the query (#1898).
        .afterPdh = [] { Windows::keepComForPerfProviders(); },
    };
}

} // namespace Platform::WindowsThermalZones
