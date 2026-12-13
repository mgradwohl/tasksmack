/// @file test_BatteryDetails.cpp
/// @brief The Overview's battery details (#1523): the wear and capacity text, every row's known
/// and unknown forms with their reasons, and the rows rendered headless, an unknown value's reason
/// shown on hover.

#include "App/Panels/BatteryDetailsText.h"
#include "App/Panels/CpuDetailsBlock.h"
#include "App/Panels/CpuDetailsText.h"
#include "Domain/SensorHomes.h"
#include "Domain/SensorTracker.h"
#include "Domain/SystemSnapshot.h"
#include "Platform/ISystemInfoProbe.h"
#include "UI/Format.h"

#include <gtest/gtest.h>
#include <imgui.h>
#include <imgui_internal.h>

#include <algorithm>
#include <cfloat>
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace App
{
namespace
{

using BatteryDetailsText::wearPercent;
using CpuDetailsText::Row;

[[nodiscard]] Domain::PowerStatus fullyReported()
{
    Domain::PowerStatus power;
    power.hasBattery = true;
    power.reportsCapacity = true;
    power.reportsCycleCount = true;
    power.reportsTechnology = true;
    power.isDischarging = true;
    power.reportsRate = true;
    power.reportsRemaining = true;
    power.reportsVoltage = true;
    power.powerWatts = 12.5;
    power.rateDirectionKnown = true;
    power.remainingWh = 40.25;
    power.voltageV = 11.5;
    power.designCapacityWh = 52.6;
    power.fullChargeCapacityWh = 47.34;
    power.cycleCount = 1234;
    power.technology = "Li-ion";
    power.manufacturer = "Contoso";
    power.model = "5B10W51";
    return power;
}

[[nodiscard]] const Row& rowNamed(const std::vector<Row>& rows, std::string_view label)
{
    const auto it = std::ranges::find(rows, label, &Row::label);
    EXPECT_NE(it, rows.end()) << label;
    return *it;
}

TEST(BatteryDetailsTextTest, WearIsTheLostShareOfTheDesignCapacity)
{
    EXPECT_DOUBLE_EQ(wearPercent(45.0, 50.0).value_or(-1.0), 10.0);
    EXPECT_DOUBLE_EQ(wearPercent(52.0, 50.0).value_or(-1.0), 0.0); // Above design: no wear, never negative
    EXPECT_FALSE(wearPercent(45.0, 0.0).has_value());              // No design: no division by zero
    EXPECT_FALSE(wearPercent(0.0, 50.0).has_value());
}

TEST(BatteryDetailsTextTest, EveryFactIsShownWhenReported)
{
    const std::vector<Row> rows = BatteryDetailsText::buildRows(fullyReported());
    ASSERT_EQ(rows.size(), 10U);
    EXPECT_EQ(rowNamed(rows, "Rate").value, "Discharging at 12.5 W");
    EXPECT_EQ(rowNamed(rows, "Remaining").value, "40.3 Wh");
    EXPECT_EQ(rowNamed(rows, "Voltage").value, "11.50 V");
    EXPECT_EQ(rowNamed(rows, "Design capacity").value, "52.6 Wh");
    EXPECT_EQ(rowNamed(rows, "Full charge").value, "47.3 Wh");
    EXPECT_EQ(rowNamed(rows, "Wear").value, UI::Format::formatPercent(10.0));
    EXPECT_EQ(rowNamed(rows, "Cycles").value, UI::Format::formatIntLocalized(1234U));
    EXPECT_EQ(rowNamed(rows, "Chemistry").value, "Li-ion");
    EXPECT_EQ(rowNamed(rows, "Manufacturer").value, "Contoso");
    EXPECT_EQ(rowNamed(rows, "Model").value, "5B10W51");
    EXPECT_TRUE(std::ranges::all_of(rows, &Row::available));
}

TEST(BatteryDetailsTextTest, UnreportedFactsAreMutedDashesWithAReason)
{
    // A platform that reports none of them (Windows with relative-unit capacities and no counter)
    Domain::PowerStatus power;
    power.hasBattery = true;
    const std::vector<Row> rows = BatteryDetailsText::buildRows(power);
    ASSERT_EQ(rows.size(), 10U);
    for (const Row& row : rows)
    {
        EXPECT_FALSE(row.available) << row.label;
        EXPECT_EQ(row.value, CpuDetailsText::UNAVAILABLE_TEXT) << row.label;
        EXPECT_FALSE(row.tooltip.empty()) << row.label;
    }
    EXPECT_EQ(rowNamed(rows, "Cycles").tooltip, BatteryDetailsText::NOT_REPORTED_BY_SYSTEM);
    EXPECT_EQ(rowNamed(rows, "Model").tooltip, BatteryDetailsText::NOT_REPORTED_BY_BATTERY);

    // Reported by the platform but not given by this battery: a different reason
    Domain::PowerStatus partial = fullyReported();
    partial.designCapacityWh = 0.0;
    partial.cycleCount = 0;
    const std::vector<Row> partialRows = BatteryDetailsText::buildRows(partial);
    EXPECT_EQ(rowNamed(partialRows, "Design capacity").tooltip, BatteryDetailsText::NOT_REPORTED_BY_BATTERY);
    EXPECT_FALSE(rowNamed(partialRows, "Wear").available);
    EXPECT_EQ(rowNamed(partialRows, "Cycles").tooltip, BatteryDetailsText::NOT_REPORTED_BY_BATTERY);
    EXPECT_TRUE(rowNamed(partialRows, "Full charge").available);
}

// #4054: the direction is the rate's own, whatever the state says, and is claimed only when the probe knows it
TEST(BatteryDetailsTextTest, TheRateSaysWhichWayItGoesOnlyWhenKnown)
{
    const auto rate = [](bool Domain::PowerStatus::* state, std::optional<double> watts, bool directionKnown)
    {
        Domain::PowerStatus power = fullyReported();
        power.isDischarging = false;
        if (state != nullptr)
        {
            power.*state = true;
        }
        power.powerWatts = watts;
        power.rateDirectionKnown = directionKnown;
        return rowNamed(BatteryDetailsText::buildRows(power), "Rate");
    };
    using Domain::PowerStatus;
    EXPECT_EQ(rate(&PowerStatus::isCharging, -20.0, true).value, "Charging at 20.0 W");
    // Windows: unplugged at 100 %, on too small a charger, and just after the plug moved
    EXPECT_EQ(rate(&PowerStatus::isFull, 12.0, true).value, "Discharging at 12.0 W");
    EXPECT_EQ(rate(&PowerStatus::isNotCharging, 8.0, true).value, "Discharging at 8.0 W");
    EXPECT_EQ(rate(&PowerStatus::isCharging, 5.0, true).value, "Discharging at 5.0 W");
    EXPECT_EQ(rate(nullptr, -5.0, true).value, "Charging at 5.0 W");

    // Linux: only the size
    const Row sizeOnly = rate(&PowerStatus::isNotCharging, 8.0, false);
    EXPECT_EQ(sizeOnly.value, "8.0 W");
    EXPECT_EQ(sizeOnly.tooltip, BatteryDetailsText::RATE_DIRECTION_UNKNOWN);
}

// #4054: a reading of 0 is shown as 0; only a reading that didn't come is a dash
TEST(BatteryDetailsTextTest, AZeroReadingIsNotAMissingOne)
{
    Domain::PowerStatus power = fullyReported();
    power.isDischarging = false;
    power.isFull = true;
    power.powerWatts = 0.0;
    power.remainingWh = 0.0;
    const std::vector<Row> zero = BatteryDetailsText::buildRows(power);
    EXPECT_EQ(rowNamed(zero, "Rate").value, "0.0 W");
    EXPECT_EQ(rowNamed(zero, "Rate").tooltip, BatteryDetailsText::IDLE_BATTERY);
    EXPECT_EQ(rowNamed(zero, "Remaining").value, "0.0 Wh");

    power.powerWatts.reset();
    power.remainingWh.reset();
    power.voltageV.reset();
    const std::vector<Row> missing = BatteryDetailsText::buildRows(power);
    for (const std::string_view label : {"Rate", "Remaining", "Voltage"})
    {
        EXPECT_FALSE(rowNamed(missing, label).available) << label;
        EXPECT_EQ(rowNamed(missing, label).tooltip, BatteryDetailsText::NOT_REPORTED_BY_BATTERY) << label;
    }
}

// Two packs, one with no design capacity: the charge counts both and the full charge one (#2409), and the rows say so
TEST(BatteryDetailsTextTest, RemainingAndFullChargeSayWhichBatteriesTheyCount)
{
    Domain::PowerStatus power = fullyReported();
    power.remainingWh = 70.0;
    power.fullChargeCapacityWh = 50.0;
    const std::vector<Row> rows = BatteryDetailsText::buildRows(power);
    EXPECT_EQ(rowNamed(rows, "Remaining").tooltip, BatteryDetailsText::REMAINING_COVERS);
    EXPECT_EQ(rowNamed(rows, "Full charge").tooltip, BatteryDetailsText::FULL_CHARGE_COVERS);
}

class BatteryDetailsRenderTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        m_Context = ImGui::CreateContext();
        ImGuiIO& io = ImGui::GetIO();
        io.IniFilename = nullptr;
        io.LogFilename = nullptr;
        io.DisplaySize = ImVec2(1600.0F, 1000.0F);
        io.DeltaTime = 1.0F / 60.0F;
        io.BackendFlags |= ImGuiBackendFlags_RendererHasTextures; // No renderer: ImGui owns the atlas
        io.Fonts->AddFontDefault();
    }

    void TearDown() override
    {
        ImGui::DestroyContext(m_Context);
    }

    /// One frame drawing @p rows; returns the text drawn, tooltips included.
    std::string renderAndCapture(const std::vector<Row>& rows)
    {
        std::string captured;
        ImGui::NewFrame();
        ImGui::SetNextWindowPos(ImVec2(0.0F, 0.0F));
        ImGui::SetNextWindowSize(ImGui::GetIO().DisplaySize);
        ImGui::Begin("Overview", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoSavedSettings);
        ImGui::LogToBuffer();
        CpuDetailsBlock::renderRows("##BatteryDetails", rows, 1, m_Measured);
        const ImGuiTable* table = ImGui::TableFindByID(ImGui::GetID("##BatteryDetails"));
        if (table != nullptr)
        {
            // The first row's value cell: the second column's content start, on the first line
            m_FirstValue = ImVec2(table->Columns[1].WorkMinX, table->OuterRect.Min.y);
        }
        captured = GImGui->LogBuffer.c_str();
        ImGui::LogFinish();
        ImGui::End();
        ImGui::Render();
        return captured;
    }

    ImGuiContext* m_Context = nullptr;
    CpuDetailsBlock::MeasuredRows m_Measured;
    ImVec2 m_FirstValue;
};

TEST_F(BatteryDetailsRenderTest, DrawsEveryRowsLabelAndValue)
{
    const std::vector<Row> rows = BatteryDetailsText::buildRows(fullyReported());
    const std::string text = renderAndCapture(rows);
    for (const Row& row : rows)
    {
        EXPECT_TRUE(text.contains(row.label)) << row.label << " in:\n" << text;
        EXPECT_TRUE(text.contains(row.value)) << row.value << " in:\n" << text;
    }
    EXPECT_FALSE(text.contains("Serial"));
}

TEST_F(BatteryDetailsRenderTest, HoveringAnUnknownValueShowsWhy)
{
    Domain::PowerStatus power;
    power.hasBattery = true;
    const std::vector<Row> rows = BatteryDetailsText::buildRows(power);
    (void) renderAndCapture(rows); // Lays the table out and measures it

    // Inside the dash, half a line down
    ImGui::GetIO().AddMousePosEvent(m_FirstValue.x + (ImGui::GetFontSize() * 0.25F), m_FirstValue.y + (ImGui::GetFontSize() * 0.5F));
    bool shown = false;
    for (int frame = 0; frame < 60 && !shown; ++frame)
    {
        shown = renderAndCapture(rows).contains(rows.front().tooltip);
    }
    ImGui::GetIO().AddMousePosEvent(-FLT_MAX, -FLT_MAX);
    EXPECT_TRUE(shown) << rows.front().tooltip;
}

// #4876: the battery's own sensors follow its details, by kind, each with its range once it has moved and the
// driver's name for it on hover.
TEST(BatteryDetailsTextTest, TheBatterysSensorsAreRowsToo)
{
    const auto sensor = [](Platform::SensorKind kind, std::string label, double value, std::optional<Domain::SensorRange> range)
    {
        return Domain::HomedSensor{
            .key = label,
            .deviceName = "BAT0",
            .reading = {.kind = kind, .label = std::move(label), .id = {}, .value = value, .high = {}, .critical = {}},
            .history = {},
            .range = range,
        };
    };
    const std::vector<Domain::HomedSensor> sensors{
        sensor(Platform::SensorKind::Temperature, "temp", 30.6, Domain::SensorRange{.min = 25.4, .max = 30.6, .samples = 40}),
        sensor(Platform::SensorKind::Voltage, "in0", 12.97, std::nullopt),
        sensor(Platform::SensorKind::Current, "curr1", 0.0, Domain::SensorRange{.min = 0.0, .max = 0.0, .samples = 40}),
    };
    std::vector<Row> rows = BatteryDetailsText::buildRows(fullyReported());
    const std::size_t details = rows.size();
    std::vector<Row> otherBattery = rows;
    std::vector<Row> dashed = rows;
    BatteryDetailsText::appendSensorRows(sensors, "BAT0", rows);
    // The voltage sensor takes the place of the details' Voltage row (#4054), so there's one Voltage, not two
    ASSERT_EQ(rows.size(), details + 2);
    EXPECT_EQ(std::ranges::count(rows, std::string_view("Voltage"), &Row::label), 1);
    EXPECT_EQ(rows[details - 1].label, "Temperature");
    EXPECT_EQ(rows[details - 1].value, "31\u00B0C (min 25\u00B0C, max 31\u00B0C)");
    EXPECT_EQ(rows[details - 1].tooltip, "BAT0: temp");
    EXPECT_EQ(rows[details].label, "Voltage");
    EXPECT_EQ(rows[details].value, "12.97 V");
    EXPECT_EQ(rows[details + 1].label, "Current");
    EXPECT_EQ(rows[details + 1].value, "0.00 A"); // a range that never moved isn't shown

    // The row is another battery's voltage: both stay
    BatteryDetailsText::appendSensorRows(sensors, "BAT1", otherBattery);
    EXPECT_EQ(std::ranges::count(otherBattery, std::string_view("Voltage"), &Row::label), 2);
    EXPECT_EQ(rowNamed(otherBattery, "Voltage").value, "11.50 V");

    // A dash has nothing to keep
    std::ranges::find(dashed, std::string_view("Voltage"), &Row::label)->available = false;
    BatteryDetailsText::appendSensorRows(sensors, "", dashed);
    EXPECT_EQ(std::ranges::count(dashed, std::string_view("Voltage"), &Row::label), 1);
}

} // namespace
} // namespace App
