#include "SystemInfoView.h"

#include "App/Panels/ProcessTableLayout.h"
#include "App/Panels/RestartAsAdministratorButton.h"
#include "App/Panels/SectionCopyButton.h"
#include "App/Panels/SystemInfoSections.h"
#include "Domain/SamplingConfig.h"
#include "Domain/SensorModel.h"
#include "Domain/SensorTracker.h"
#include "Domain/SystemInfoModel.h"
#include "Platform/ISystemInfoProbe.h"
#include "UI/CellText.h"
#include "UI/ChromeWidgets.h"
#include "UI/Clipboard.h"
#include "UI/EmptyState.h"
#include "UI/Format.h"
#include "UI/FrameOutline.h"
#include "UI/IconsFontAwesome6.h"
#include "UI/LineLayout.h"
#include "UI/Sparkline.h"
#include "UI/Theme.h"

#include <imgui.h>
// imgui_stdlib.h extends imgui.h's API for std::string, so it follows it.
#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <map>
#include <string>
#include <string_view>
#include <utility>

#include <misc/cpp/imgui_stdlib.h>

namespace App
{

namespace
{

constexpr const char* SYSTEM_INFO_FILTER_HINT = ICON_FA_MAGNIFYING_GLASS "  Filter system information...";
constexpr const char* SHOW_IDENTIFIERS_LABEL = "Show identifiers";
constexpr const char* COPY_ALL_LABEL = ICON_FA_COPY "  Copy all";
constexpr const char* SAVE_REPORT_LABEL = ICON_FA_FLOPPY_DISK "  Save report...";
constexpr const char* SYSTEM_INFO_REFRESH_LABEL = ICON_FA_ARROWS_ROTATE "  Refresh";
constexpr const char* READING_TEXT = "Reading...";
/// The read time's label, dropped when the toolbar is too narrow for it (#1922).
constexpr std::string_view READ_AT_PREFIX = "Read at ";

void textView(std::string_view text)
{
    ImGui::TextUnformatted(text.data(), text.data() + text.size());
}

/// For the charts before the sensor sampler's first read. A function-local static: a namespace-scope map's
/// constructor may throw (MSVC's does) before main().
[[nodiscard]] const std::map<std::string, Domain::SensorHistory>& noSensorHistories()
{
    static const std::map<std::string, Domain::SensorHistory> NONE;
    return NONE;
}

/// Rebuilds the sections when a new page read or sensor read (#2737) is published, and the visible rows
/// when they, the filter or the identifier toggle changed: never every frame (#580).
void rebuildIfStale(const Domain::SystemInfoSnapshot& snapshot,
                    const Domain::SensorPublication* sensors,
                    const Platform::SystemInfoCapabilities& capabilities,
                    SystemInfoViewState& state)
{
    const std::uint64_t sensorsVersion = sensors != nullptr ? sensors->version : 0;
    const bool newRead = state.sectionsVersion != snapshot.version;
    const auto sensorsStale = [&]
    {
        return state.sectionsSensorsVersion != sensorsVersion || state.sectionsCpuCoresTab != state.cpuCoresTab;
    };
    if (!newRead && sensorsStale())
    {
        // Only the sensors changed (or where they are shown), at the Settings interval: just their section is built again, when it
        // is there and still has readings to show.
        const auto sensorsSection = std::ranges::find(state.sections, SystemInfo::SENSORS_SECTION_TITLE, &SystemInfo::Section::title);
        if (sensorsSection != state.sections.end() && sensors != nullptr && sensors->sensors.available)
        {
            *sensorsSection = SystemInfo::buildSensorsSection(sensors->sensors, sensors->ranges, state.cpuCoresTab);
            state.sectionsSensorsVersion = sensorsVersion;
            state.sectionsCpuCoresTab = state.cpuCoresTab;
            ++state.sectionsGeneration;
        }
    }
    if (newRead || sensorsStale())
    {
        state.sections = SystemInfo::buildSystemInfoSections(snapshot, state.host, capabilities, sensors, state.cpuCoresTab);
        state.sectionsVersion = snapshot.version;
        state.sectionsSensorsVersion = sensorsVersion;
        state.sectionsCpuCoresTab = state.cpuCoresTab;
        ++state.sectionsGeneration;
    }
    if (newRead)
    {
        const std::string when = UI::Format::formatEpochDateTime(snapshot.readAtUnixSeconds);
        state.readAtText = when.empty() ? std::string{} : std::string{READ_AT_PREFIX} + when.substr(when.find(' ') + 1);
    }
    if (state.visibleVersion == state.sectionsGeneration && state.visibleFilter == state.filter &&
        state.visibleShowIdentifiers == state.showIdentifiers)
    {
        return;
    }
    state.visible = SystemInfo::visibleSections(state.sections, state.filter, state.showIdentifiers);
    ++state.visibleBuilds;
    state.visibleVersion = state.sectionsGeneration;
    state.visibleFilter = state.filter;
    state.visibleShowIdentifiers = state.showIdentifiers;
}

void copy(std::string text, SystemInfoViewState& state)
{
    state.copiedText = std::move(text);
    UI::setClipboardUtf8(state.copiedText);
}

/// What the toolbar's buttons asked for this frame.
struct ToolbarClicks
{
    bool refresh = false;
    bool saveReport = false;
};

/// The filter box, Show identifiers, Copy all, Save report..., Refresh and when the facts were read;
/// under them, the last save's note. At narrow widths the box narrows, then the time drops its
/// "Read at" (#1922): see SystemInfo::computeToolbarLayout().
ToolbarClicks renderToolbar(bool reading, SystemInfoViewState& state, const UI::ColorScheme& scheme)
{
    const ImGuiStyle& style = ImGui::GetStyle();
    const auto textWidth = [](std::string_view text)
    {
        return ImGui::CalcTextSize(text.data(), text.data() + text.size()).x;
    };
    const auto buttonWidth = [&](std::string_view label)
    {
        return textWidth(label) + (style.FramePadding.x * 2.0F);
    };
    const std::string_view readAtFull = reading ? std::string_view{READING_TEXT} : std::string_view{state.readAtText};
    const std::string_view readAtShort = readAtFull.starts_with(READ_AT_PREFIX) ? readAtFull.substr(READ_AT_PREFIX.size()) : readAtFull;
    const float rowWidth = ImGui::GetContentRegionAvail().x;
    const float hintWidth = textWidth(SYSTEM_INFO_FILTER_HINT);
    const float checkboxWidth = ImGui::GetFrameHeight() + style.ItemInnerSpacing.x + textWidth(SHOW_IDENTIFIERS_LABEL);
    const SystemInfo::ToolbarLayout layout = SystemInfo::computeToolbarLayout({
        .rowPx = rowWidth,
        .filterWantedPx = ProcessTableLayout::computeFilterWidth(hintWidth, style.FramePadding.x, ImGui::GetFontSize(), rowWidth),
        .filterHintPx = hintWidth + (style.FramePadding.x * 2.0F),
        .controlsPx = (style.ItemSpacing.x * 5.0F) + checkboxWidth + buttonWidth(COPY_ALL_LABEL) + buttonWidth(SAVE_REPORT_LABEL) +
                      buttonWidth(SYSTEM_INFO_REFRESH_LABEL),
        .readAtFullPx = textWidth(readAtFull),
        .readAtShortPx = textWidth(readAtShort),
    });
    state.readAtForm = layout.readAt;

    ImGui::SetNextItemWidth(layout.filterPx);
    ImGui::PushStyleColor(ImGuiCol_TextDisabled, scheme.textMuted);
    {
        const UI::Widgets::FrameOutlineScope frameOutline;
        ImGui::InputTextWithHint("##SystemInfoFilter", SYSTEM_INFO_FILTER_HINT, &state.filter);
    }
    ImGui::PopStyleColor();
    ImGui::SameLine();
    UI::Widgets::outlinedCheckbox(SHOW_IDENTIFIERS_LABEL, &state.showIdentifiers);
    ImGui::SetItemTooltip("Show what identifies this machine or its user (user, computer and domain names, serial numbers, "
                          "UUIDs, MAC and public IP addresses, Wi-Fi network names), and include it when copying or saving");
    ImGui::SameLine();
    if (ImGui::Button(COPY_ALL_LABEL))
    {
        copy(SystemInfo::allSectionsText(state.sections, state.showIdentifiers), state);
    }
    ImGui::SetItemTooltip("Copy every section as plain text%s", state.showIdentifiers ? "" : " (identifiers left out)");
    ImGui::SameLine();
    ImGui::BeginDisabled(state.saveDialogOpen);
    const bool saveReport = ImGui::Button(SAVE_REPORT_LABEL);
    ImGui::EndDisabled();
    ImGui::SetItemTooltip("Save every section to a text or JSON file%s", state.showIdentifiers ? "" : " (identifiers left out)");
    ImGui::SameLine();
    ImGui::BeginDisabled(reading);
    const bool refresh = ImGui::Button(SYSTEM_INFO_REFRESH_LABEL);
    ImGui::EndDisabled();
    if (layout.readAt != SystemInfo::ReadAtForm::NextLine)
    {
        ImGui::SameLine();
        ImGui::AlignTextToFramePadding();
    }
    ImGui::PushStyleColor(ImGuiCol_Text, scheme.textMuted);
    if (layout.readAt == SystemInfo::ReadAtForm::TimeOnly)
    {
        textView(readAtShort);
        if (ImGui::BeginItemTooltip())
        {
            textView(readAtFull);
            ImGui::EndTooltip();
        }
    }
    else
    {
        textView(readAtFull);
    }
    if (!state.saveNote.empty())
    {
        textView(state.saveNote); // its own line: a saved path can be long
    }
    ImGui::PopStyleColor();
    return {.refresh = refresh, .saveReport = saveReport};
}

/// A row's button and its note, muted: "Show Wi-Fi details" (#1782) or "Show public IP" (#1518).
/// Disabled while a read is in flight or once clicked. Returns the row's action when it was clicked,
/// else RowAction::None.
[[nodiscard]] SystemInfo::RowAction
renderRowAction(const SystemInfo::Row& row, bool reading, SystemInfoViewState& state, const UI::ColorScheme& scheme)
{
    const char* label = nullptr;
    const char* tooltip = nullptr;
    std::string_view note;
    bool* clickedFlag = nullptr;
    bool restartStaysEnabled = false; // the restart's flag: never set, so it stays enabled (#3669)
    switch (row.action)
    {
    case SystemInfo::RowAction::None:
        return SystemInfo::RowAction::None;
    case SystemInfo::RowAction::ShowWifiDetails:
        label = ICON_FA_WIFI "  Show Wi-Fi details";
        tooltip = "Read the network name, signal quality, standard, band and rates, now and on every Refresh";
        note = SystemInfo::WIFI_DETAILS_NOTE;
        clickedFlag = &state.wifiDetailsClicked;
        break;
    case SystemInfo::RowAction::ShowPublicIp:
        label = ICON_FA_NETWORK_WIRED "  Show public IP";
        tooltip = "Ask OpenDNS's resolver (myip.opendns.com) for this machine's public IPv4 and IPv6 addresses, now and "
                  "on every Refresh";
        note = SystemInfo::PUBLIC_IP_NOTE;
        clickedFlag = &state.publicIpClicked;
        break;
    case SystemInfo::RowAction::CopyRawHex:
        // The value's exact bytes (#4328), shown only beside a value that is shown: an identifier's while identifiers are.
        if (row.isIdentifier && !state.showIdentifiers)
        {
            return SystemInfo::RowAction::None;
        }
        if (ImGui::SmallButton(ICON_FA_COPY "  Copy raw (hex)"))
        {
            UI::setClipboardUtf8(row.rawHex);
        }
        ImGui::SetItemTooltip("Copy the network name's exact bytes, in hexadecimal");
        return SystemInfo::RowAction::None;
    case SystemInfo::RowAction::RestartAsAdministrator:
        // No helper to read them (#3669): the restart, which opens the elevation notice. Never disabled by a press:
        // the notice can be closed and the button pressed again.
        label = RestartAsAdministrator::LABEL;
        tooltip = RestartAsAdministrator::tooltip();
        note = SystemInfo::RESTART_NOTE;
        clickedFlag = &restartStaysEnabled;
        break;
    }
    ImGui::BeginDisabled(reading || *clickedFlag);
    const bool clicked = ImGui::SmallButton(label);
    ImGui::EndDisabled();
    ImGui::SetItemTooltip("%s", tooltip);
    ImGui::SameLine();
    ImGui::PushStyleColor(ImGuiCol_Text, scheme.textMuted);
    textView(note);
    ImGui::PopStyleColor();
    if (!clicked)
    {
        return SystemInfo::RowAction::None;
    }
    if (row.action == SystemInfo::RowAction::RestartAsAdministrator)
    {
        RestartAsAdministrator::requestRestart(); // Core::OpenElevationNoticeEvent, as every refusal's button raises
        return row.action;
    }
    *clickedFlag = true;
    return row.action;
}

/// One value cell: the value (with its valueTooltip, if any), or a muted em dash whose tooltip says why
/// there is none. A value too wide for the page ends in an ellipsis, the whole of it on hover (#1920).
/// Shows the redacted text of a row that names the user while identifiers are hidden (#2120).
void renderValue(const SystemInfo::Row& row, bool showIdentifiers, const UI::ColorScheme& scheme)
{
    if (row.available())
    {
        const std::string& value = row.shownValue(showIdentifiers);
        const std::string& valueTooltip = row.shownValueTooltip(showIdentifiers);
        const bool ownTooltip = !valueTooltip.empty();
        const UI::Widgets::CellTextResult drawn = UI::Widgets::cellText(value, {.clippedTooltip = !ownTooltip});
        if (ownTooltip && ImGui::BeginItemTooltip())
        {
            if (drawn.clipped)
            {
                ImGui::PushTextWrapPos(ImGui::GetFontSize() * UI::Widgets::CLIPPED_CELL_TOOLTIP_WRAP_EM);
                textView(value);
                ImGui::PopTextWrapPos();
            }
            textView(valueTooltip);
            ImGui::EndTooltip();
        }
        return;
    }
    ImGui::PushStyleColor(ImGuiCol_Text, scheme.textMuted);
    textView(SystemInfo::UNAVAILABLE_TEXT);
    ImGui::PopStyleColor();
    const std::string& reason = row.shownUnavailableReason(showIdentifiers);
    if (!reason.empty() && ImGui::BeginItemTooltip())
    {
        textView(reason);
        ImGui::EndTooltip();
    }
}

/// A sensor kind's chart colour: the GPU tab's for temperature and fan speed, the power charts' for
/// power, and accents for the rest.
[[nodiscard]] const ImVec4& sensorColor(Platform::SensorKind kind, const UI::ColorScheme& scheme)
{
    switch (kind)
    {
    case Platform::SensorKind::Temperature:
        return scheme.gpuTemperature;
    case Platform::SensorKind::Fan:
        return scheme.gpuFan;
    case Platform::SensorKind::Power:
        return scheme.chartPower;
    case Platform::SensorKind::Voltage:
        return scheme.accents[0];
    case Platform::SensorKind::Current:
        return scheme.accents[1];
    }
    return scheme.accents[0];
}

/// The width of the Sensors section's sparkline column, in ems.
constexpr float SPARKLINE_WIDTH_EM = 10.0F;

/// A section: its header with a Copy button at the right, then a two-column table of its visible rows.
/// Every section's label column is @p labelWidth wide, so the values line up down the page.
/// Returns the action of a row button that was clicked (#1782, #1518), else RowAction::None.
[[nodiscard]] SystemInfo::RowAction renderSection(const SystemInfo::VisibleSection& visible,
                                                  float labelWidth,
                                                  const std::map<std::string, Domain::SensorHistory>& sensorHistories,
                                                  double sensorHistorySeconds,
                                                  bool reading,
                                                  SystemInfoViewState& state,
                                                  const UI::ColorScheme& scheme)
{
    SystemInfo::RowAction clickedAction = SystemInfo::RowAction::None;
    const SystemInfo::Section& section = state.sections[visible.section];
    ImGui::PushID(static_cast<int>(visible.section));
    (void) UI::Widgets::sectionHeader(section.icon, section.title);
    if (SectionCopyButton::render("Copy this section as plain text"))
    {
        copy(SystemInfo::sectionText(section, state.showIdentifiers), state);
    }

    // The Sensors section (#1522) has a third column: each sensor's recent history as a sparkline.
    const auto history = [&](const SystemInfo::Row& row) -> const Domain::SensorHistory*
    {
        if (!row.sensorKind.has_value())
        {
            return nullptr;
        }
        const auto it = sensorHistories.find(row.sensorKey);
        return (it != sensorHistories.end() && !it->second.times.empty()) ? &it->second : nullptr;
    };
    const bool charts = std::ranges::any_of(visible.rows, [&](std::size_t index) { return history(section.rows[index]) != nullptr; });
    constexpr ImGuiTableFlags TABLE_FLAGS = ImGuiTableFlags_RowBg | ImGuiTableFlags_NoBordersInBody | ImGuiTableFlags_SizingFixedFit;
    if (ImGui::BeginTable("##Rows", charts ? 3 : 2, TABLE_FLAGS))
    {
        const float sparklineWidth = ImGui::GetFontSize() * SPARKLINE_WIDTH_EM;
        ImGui::TableSetupColumn("Label", ImGuiTableColumnFlags_WidthFixed, labelWidth);
        ImGui::TableSetupColumn("Value", ImGuiTableColumnFlags_WidthStretch);
        if (charts)
        {
            ImGui::TableSetupColumn("History", ImGuiTableColumnFlags_WidthFixed, sparklineWidth);
        }
        for (const std::size_t index : visible.rows)
        {
            const SystemInfo::Row& row = section.rows[index];
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::PushStyleColor(ImGuiCol_Text, scheme.textMuted);
            textView(row.shownLabel(state.showIdentifiers));
            ImGui::PopStyleColor();
            ImGui::TableNextColumn();
            // "Copy raw (hex)" sits beside the value it copies (#4328); every other action stands in for a value.
            const bool besideValue = row.action == SystemInfo::RowAction::CopyRawHex;
            if (row.action == SystemInfo::RowAction::None || besideValue)
            {
                renderValue(row, state.showIdentifiers, scheme);
            }
            if (row.action != SystemInfo::RowAction::None && (!besideValue || row.available()))
            {
                if (besideValue)
                {
                    ImGui::SameLine();
                }
                ImGui::PushID(static_cast<int>(index));
                if (const SystemInfo::RowAction clicked = renderRowAction(row, reading, state, scheme);
                    clicked != SystemInfo::RowAction::None)
                {
                    clickedAction = clicked;
                }
                ImGui::PopID();
            }
            const Domain::SensorHistory* recent = charts ? history(row) : nullptr;
            if (charts && ImGui::TableNextColumn() && recent != nullptr)
            {
                ImGui::PushID(static_cast<int>(index));
                UI::Widgets::renderSparkline("##History",
                                             recent->times,
                                             recent->values,
                                             sensorHistorySeconds,
                                             ImVec2(sparklineWidth, ImGui::GetTextLineHeight()),
                                             sensorColor(row.sensorKind.value_or(Platform::SensorKind::Temperature), scheme));
                ImGui::PopID();
            }
        }
        ImGui::EndTable();
    }
    ImGui::PopID();
    ImGui::Spacing();
    return clickedAction;
}

} // namespace

SystemInfoViewResult renderSystemInfoView(const Domain::SystemInfoSnapshot* snapshot,
                                          const Platform::SystemInfoCapabilities& capabilities,
                                          bool reading,
                                          SystemInfoViewState& state,
                                          const Domain::SensorPublication* sensors)
{
    if (!capabilities.hasOs)
    {
        const std::string heading = std::string(ICON_FA_SERVER "  ") + capabilities.unavailableReason;
        UI::Widgets::renderEmptyState(heading.c_str());
        return {
            .content = SystemInfoViewContent::Unsupported,
            .refreshRequested = false,
            .wifiDetailsRequested = false,
            .publicIpRequested = false,
            .saveReportRequested = false,
        };
    }
    if (snapshot == nullptr || snapshot->version == 0)
    {
        UI::Widgets::renderEmptyState(ICON_FA_SERVER "  Reading system information...");
        return {
            .content = SystemInfoViewContent::Loading,
            .refreshRequested = false,
            .wifiDetailsRequested = false,
            .publicIpRequested = false,
            .saveReportRequested = false,
        };
    }

    const auto& scheme = UI::Theme::get().scheme();
    rebuildIfStale(*snapshot, sensors, capabilities, state); // Copy all copies the current read
    const ToolbarClicks clicks = renderToolbar(reading, state, scheme);
    rebuildIfStale(*snapshot, sensors, capabilities, state); // the filter or toggle may have changed
    ImGui::Spacing();

    bool wifiDetails = false;
    bool publicIp = false;
    if (ImGui::BeginChild("##SystemInfoSections", ImVec2(0.0F, 0.0F)))
    {
        // Measured again only when the visible rows or the font change, not every frame (#4382).
        const ImFont* const font = ImGui::GetFont();
        const std::uint64_t fontGeneration = UI::Theme::get().fontGeneration();
        // The size is compared by bit pattern: identity is the intent (any change of size re-measures, a missed one would
        // leave a stale width), and a float == would be a rounding-tolerance question nobody is asking.
        const bool sameFontSize = std::bit_cast<std::uint32_t>(state.widest.fontSize) == std::bit_cast<std::uint32_t>(ImGui::GetFontSize());
        if (state.widest.builtFor != state.visibleBuilds || state.widest.font != font || state.widest.fontGeneration != fontGeneration ||
            !sameFontSize)
        {
            float measured = 0.0F;
            for (const auto& visible : state.visible)
            {
                for (const std::size_t index : visible.rows)
                {
                    measured = std::max(
                        measured,
                        ImGui::CalcTextSize(state.sections[visible.section].rows[index].shownLabel(state.showIdentifiers).c_str()).x);
                }
            }
            state.widest = {
                .width = measured,
                .builtFor = state.visibleBuilds,
                .font = font,
                .fontGeneration = fontGeneration,
                .fontSize = ImGui::GetFontSize(),
            };
            ++state.widestLabelMeasures;
        }
        const float widestLabel = state.widest.width;
        const float labelWidth = UI::LineLayout::labelColumnWidth(widestLabel, ImGui::GetFontSize());
        for (const auto& visible : state.visible)
        {
            const SystemInfo::RowAction clicked =
                renderSection(visible,
                              labelWidth,
                              sensors != nullptr ? sensors->histories : noSensorHistories(),
                              sensors != nullptr ? sensors->historySeconds : Domain::Sampling::HISTORY_SECONDS_DEFAULT,
                              reading,
                              state,
                              scheme);
            wifiDetails = wifiDetails || clicked == SystemInfo::RowAction::ShowWifiDetails;
            publicIp = publicIp || clicked == SystemInfo::RowAction::ShowPublicIp;
        }
        if (state.visible.empty())
        {
            ImGui::TextColored(scheme.textMuted, "Nothing matches \"%s\"", state.filter.c_str());
        }
    }
    ImGui::EndChild();
    return {
        .content = SystemInfoViewContent::Sections,
        .refreshRequested = clicks.refresh,
        .wifiDetailsRequested = wifiDetails,
        .publicIpRequested = publicIp,
        .saveReportRequested = clicks.saveReport,
    };
}

} // namespace App
