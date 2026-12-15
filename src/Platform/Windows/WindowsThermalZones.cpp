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
#include <memory>
#include <span>
#include <string>
#include <vector>

namespace Platform::WindowsThermalZones
{

namespace
{

/// Every instance's formatted value of @p counter, after one collection. @p instances is how many instances PDH
/// reported, those with no valid value included (0 only when it reported none).
[[nodiscard]] PDH_STATUS readCounterArray(PDH_HCOUNTER counter, std::vector<ZoneSample>& zones, std::size_t& instances)
{
    instances = 0;
    DWORD bytes = 0;
    DWORD count = 0;
    PDH_STATUS status = PdhGetFormattedCounterArrayW(counter, PDH_FMT_DOUBLE, &bytes, &count, nullptr);
    if (static_cast<DWORD>(status) != PDH_MORE_DATA)
    {
        return status; // ERROR_SUCCESS here means no instances
    }
    // The items come first, then their names, in the one buffer.
    std::vector<PDH_FMT_COUNTERVALUE_ITEM_W> buffer((bytes + sizeof(PDH_FMT_COUNTERVALUE_ITEM_W) - 1) /
                                                    sizeof(PDH_FMT_COUNTERVALUE_ITEM_W));
    status = PdhGetFormattedCounterArrayW(counter, PDH_FMT_DOUBLE, &bytes, &count, buffer.data());
    if (status != ERROR_SUCCESS)
    {
        return status;
    }
    instances = std::min<std::size_t>(count, buffer.size());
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
    return ERROR_SUCCESS;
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

    [[nodiscard]] std::uint32_t readZones(std::vector<ZoneSample>& zones, std::size_t& instances) override
    {
        return static_cast<std::uint32_t>(readCounterArray(m_Counter, zones, instances));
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

/// One collection of the thermal zone counter, through a query opened and closed within the call: what
/// Functions::readZones is, for the live test.
[[nodiscard]] std::uint32_t readZones(std::vector<ZoneSample>& zones)
{
    PdhZoneQuery query;
    if (const PDH_STATUS status = query.open(); status != ERROR_SUCCESS)
    {
        return static_cast<std::uint32_t>(status);
    }
    std::uint32_t status = query.addCounter();
    if (status == 0)
    {
        status = query.collect();
    }
    if (status == 0)
    {
        std::size_t instances = 0;
        status = query.readZones(zones, instances);
    }
    // PDH's connection, and the perf providers it loaded, outlive the query (#1898).
    Windows::keepComForPerfProviders();
    return status;
}

} // namespace

Functions systemFunctions()
{
    return {.readZones = &readZones};
}

QueryFunctions systemQueryFunctions()
{
    return {
        .open = [](std::uint32_t& status) -> std::unique_ptr<ZoneQuery>
        {
            auto query = std::make_unique<PdhZoneQuery>();
            status = static_cast<std::uint32_t>(query->open());
            if (status != 0)
            {
                return nullptr;
            }
            return query;
        },
        // PDH's connection, and the perf providers it loaded, outlive the query (#1898).
        .afterPdh = [] { Windows::keepComForPerfProviders(); },
    };
}

} // namespace Platform::WindowsThermalZones
