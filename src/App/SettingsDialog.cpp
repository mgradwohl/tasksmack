#include "SettingsDialog.h"

#include "App/AlertText.h"
#include "App/DialogGeometry.h"
#include "App/SettingsLayerDetail.h"
#include "App/TaskManagerReplacementController.h"
#include "App/TaskManagerReplacementRows.h"
#include "App/UdpCountingStatus.h"
#include "App/UserConfig.h"
#include "App/WithheldOpenNotice.h"
#include "Domain/AlertMonitor.h"
#include "Domain/StartAtLogin.h"
#include "Domain/VirusTotal.h"
#include "UI/ChromeLayout.h"
#include "UI/ChromeWidgets.h"
#include "UI/DialogMetrics.h"
#include "UI/FontPointSize.h"
#include "UI/FrameOutline.h"
#include "UI/IconsFontAwesome6.h"
#include "UI/LabelledText.h"
#include "UI/Theme.h"
#include "UI/Widgets.h"

#ifndef _WIN32
#include "Core/VideoBackend.h" // Wayland checks; the custom title bar toggle is Linux-only
#endif

#include <imgui.h>

#include <algorithm>
#include <cstddef>
#include <format>
#include <limits>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace App::SettingsDialog
{

using Detail::ComboState;
using Detail::FONT_SIZE_OPTIONS;
using Detail::HISTORY_OPTIONS;
using Detail::INTERFACE_SCALE_OPTIONS;
using Detail::optionIndexOf;
using Detail::REFRESH_RATE_OPTIONS;

namespace
{

// Row labels. Sentence case, like the rest of the dialog's text; the section headers are Title Case.
constexpr const char* THEME_LABEL = "Theme";
/// Under the theme files that couldn't be loaded (#5124): they're read when TaskSmack starts, so a fix shows after that.
constexpr const char* THEME_PROBLEMS_RESTART_NOTE = "Theme files are read when TaskSmack starts: restart it after fixing one.";
constexpr const char* FONT_SIZE_LABEL = "Font size";
constexpr const char* INTERFACE_SCALE_LABEL = "Interface scale";
constexpr const char* REFRESH_LABEL = "Update interval";
constexpr const char* HISTORY_LABEL = "History length";
constexpr const char* ALERT_LIMIT_TEXT = "at or over";
constexpr const char* ALERT_HOLD_TEXT = "for";
#ifndef _WIN32
constexpr const char* NATIVE_DECORATIONS_LABEL = "Use native window decorations instead of the custom title bar";
#endif

/// The "Start TaskSmack when I sign in" rows (#3093, part 2): the checkbox, which Save carries out, the
/// line saying what the entry is now, Repair when it starts another copy, and the note for a zip copy.
/// The lines wrap at @p wrapWidth, so a long path doesn't widen the dialog. @return Whether Repair was pressed.
[[nodiscard]] bool renderStartAtLogin(State& state, float wrapWidth)
{
    namespace StartAtLogin = Domain::StartAtLogin;
    const auto& theme = UI::Theme::get();
    const StartAtLogin::Status& status = state.startAtLoginStatus;
    ImGui::Spacing();
    // Only once the entry is read, and not while it is read or changed: a tick then would be undone by the
    // status coming in. Not after a failure either: what Save would change is unknown.
    ImGui::BeginDisabled(!status.known() || state.startAtLoginBusy);
    UI::Widgets::outlinedCheckbox(START_AT_LOGIN_LABEL, &state.startAtLogin);
    ImGui::EndDisabled();
    ImGui::SetItemTooltip("When you sign in, start TaskSmack minimized, without taking the focus. For your account "
                          "only, and no administrator rights are needed. Takes effect when you click Save.");

    bool repair = false;
    ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + wrapWidth);
    if (const std::string line = StartAtLogin::statusLine(status, state.startAtLoginChanging); !line.empty())
    {
        ImGui::PushStyleColor(ImGuiCol_Text, theme.scheme().textMuted);
        ImGui::TextWrapped("%s", line.c_str());
        ImGui::PopStyleColor();
    }
    if (status.state == StartAtLogin::State::OtherCopy)
    {
        ImGui::PushStyleColor(ImGuiCol_Text, theme.scheme().textPrimary);
        ImGui::BeginDisabled(state.startAtLoginBusy);
        repair = ImGui::Button(REPAIR_START_AT_LOGIN_LABEL);
        ImGui::EndDisabled();
        ImGui::PopStyleColor();
        ImGui::SetItemTooltip("Point the sign-in entry at this copy of TaskSmack now");
    }
    if (StartAtLogin::showPortableNote(status))
    {
        ImGui::PushStyleColor(ImGuiCol_Text, theme.scheme().textMuted);
        ImGui::TextWrapped("%s", StartAtLogin::PORTABLE_NOTE);
        ImGui::PopStyleColor();
    }
    ImGui::PopTextWrapPos();
    return repair;
}

/// The Alerts section (#3078): for each, a switch, and "at or over [90] % for [60] s". The two numbers are disabled
/// while it is off; one out of range is brought in when the field is left. Where a row would be wider than
/// @p maxRowWidth (large text in a small window) the condition goes under the switch, on one line or two, so every field
/// stays in reach.
void renderAlerts(State& state, float maxRowWidth)
{
    Domain::AlertSettings& alerts = state.alerts;
    (void) UI::Widgets::sectionHeader(ICON_FA_TRIANGLE_EXCLAMATION, "Alerts");
    ImGui::Separator();
    ImGui::Spacing();

    const ImGuiStyle& style = ImGui::GetStyle();
    const float spacing = style.ItemSpacing.x;
    float widestName = 0.0F;
    float widestUnit = 0.0F;
    for (std::size_t index = 0; index < Domain::ALERT_KIND_COUNT; ++index)
    {
        const auto kind = static_cast<Domain::AlertKind>(index);
        widestName = std::max(widestName, ImGui::CalcTextSize(AlertText::kindName(kind)).x);
        widestUnit = std::max(widestUnit, ImGui::CalcTextSize(AlertText::kindUnit(kind)).x);
    }
    const float numberWidth = ImGui::CalcTextSize("0000").x + (style.FramePadding.x * 2.0F);
    const float limitWidth = ImGui::CalcTextSize(ALERT_LIMIT_TEXT).x + spacing + numberWidth + spacing + widestUnit;
    const float holdWidth = ImGui::CalcTextSize(ALERT_HOLD_TEXT).x + spacing + numberWidth + spacing + ImGui::CalcTextSize("s").x;
    const float indent = ImGui::GetFrameHeight() + style.ItemInnerSpacing.x; // where the switch's name starts
    const bool besideName = indent + widestName + spacing + limitWidth + spacing + holdWidth <= maxRowWidth;
    const bool holdBesideLimit = besideName || indent + limitWidth + spacing + holdWidth <= maxRowWidth;
    const float limitX = ImGui::GetCursorPosX() + indent + (besideName ? widestName + spacing : 0.0F);
    const float holdX = holdBesideLimit ? limitX + limitWidth + spacing : limitX;
    /// The next item goes at @p x: on this line when @p sameLine, else on a new one.
    const auto placeAt = [](float x, bool sameLine)
    {
        if (sameLine)
        {
            ImGui::SameLine(x);
        }
        else
        {
            ImGui::SetCursorPosX(x);
            ImGui::AlignTextToFramePadding();
        }
    };
    for (std::size_t index = 0; index < Domain::ALERT_KIND_COUNT; ++index)
    {
        const auto kind = static_cast<Domain::AlertKind>(index);
        Domain::AlertSetting& alert = alerts[kind];
        ImGui::PushID(static_cast<int>(index));
        UI::Widgets::outlinedCheckbox(AlertText::kindName(kind), &alert.enabled);
        ImGui::BeginDisabled(!alert.enabled);
        placeAt(limitX, besideName);
        ImGui::TextUnformatted(ALERT_LIMIT_TEXT);
        ImGui::SameLine();
        ImGui::SetNextItemWidth(numberWidth);
        ImGui::InputInt(ALERT_THRESHOLD_ID, &alert.threshold, 0, 0);
        bool left = ImGui::IsItemDeactivatedAfterEdit();
        ImGui::SameLine();
        ImGui::TextUnformatted(AlertText::kindUnit(kind));
        placeAt(holdX, holdBesideLimit);
        ImGui::TextUnformatted(ALERT_HOLD_TEXT);
        ImGui::SameLine();
        ImGui::SetNextItemWidth(numberWidth);
        ImGui::InputInt(ALERT_SECONDS_ID, &alert.holdSeconds, 0, 0);
        left = ImGui::IsItemDeactivatedAfterEdit() || left;
        ImGui::SameLine();
        ImGui::TextUnformatted("s");
        ImGui::EndDisabled();
        ImGui::PopID();
        if (left)
        {
            alerts = clampedAlerts(alerts);
        }
    }
    UI::Widgets::outlinedCheckbox(ALERT_NOTIFY_LABEL, &state.alertNotifications);
    ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + maxRowWidth);
    ImGui::TextColored(UI::Theme::get().scheme().textMuted, "%s", ALERTS_NOTE);
    ImGui::PopTextWrapPos();
}

} // namespace

Domain::AlertSettings clampedAlerts(Domain::AlertSettings alerts)
{
    for (std::size_t index = 0; index < Domain::ALERT_KIND_COUNT; ++index)
    {
        const auto kind = static_cast<Domain::AlertKind>(index);
        const Domain::AlertThresholdRange range = Domain::alertThresholdRange(kind);
        Domain::AlertSetting& alert = alerts[kind];
        alert.threshold = std::clamp(alert.threshold, range.min, range.max);
        alert.holdSeconds = std::clamp(alert.holdSeconds, Domain::ALERT_HOLD_SECONDS_MIN, Domain::ALERT_HOLD_SECONDS_MAX);
    }
    return alerts;
}

void load(State& state, const UserSettings& settings, std::vector<UI::DiscoveredTheme> themes)
{
    state.themes = std::move(themes);

    // Each combo starts on the stored value, or on none when the stored value isn't an option
    // (an interval set in config.toml, a theme file that's gone); nothing is touched yet.
    const auto themeIt = std::ranges::find(state.themes, settings.themeId, &UI::DiscoveredTheme::id);
    state.themeChoice = ComboState{
        .index = (themeIt != state.themes.end()) ? std::optional{static_cast<std::size_t>(themeIt - state.themes.begin())} : std::nullopt,
    };
    state.fontSizeChoice = ComboState{.index = optionIndexOf(FONT_SIZE_OPTIONS, settings.fontPointSize, &Detail::FontSizeOption::points)};
    state.interfaceScaleChoice =
        ComboState{.index = optionIndexOf(INTERFACE_SCALE_OPTIONS, settings.interfaceScalePercent, &Detail::InterfaceScaleOption::percent)};
    state.refreshRateChoice =
        ComboState{.index = optionIndexOf(REFRESH_RATE_OPTIONS, settings.refreshIntervalMs, &Detail::RefreshRateOption::valueMs)};
    state.historyChoice =
        ComboState{.index = optionIndexOf(HISTORY_OPTIONS, settings.maxHistorySeconds, &Detail::HistoryOption::valueSeconds)};

    state.customThemePreview = std::format("Custom ({})", settings.themeId);
    state.customRefreshPreview = Detail::customRefreshLabel(settings.refreshIntervalMs);
    state.customHistoryPreview = Detail::customHistoryLabel(settings.maxHistorySeconds);
    state.forceNativeDecorationsOnWayland = settings.forceNativeWindowDecorationsOnWayland;
    state.showPrivilegeNotice = settings.showPrivilegeNotice;
    state.udpEventTrace = settings.udpEventTrace;
    state.showProcessIcons = settings.showProcessIcons;
    state.highlightNewProcesses = settings.highlightNewProcesses;
    state.alerts = settings.alerts;
    state.alertNotifications = settings.alertNotifications;
    state.checkForUpdates = settings.updates.enabled;
    state.virusTotalApiKey.fill('\0');
    settings.virusTotalApiKey.copy(state.virusTotalApiKey.data(),
                                   std::min(settings.virusTotalApiKey.size(), state.virusTotalApiKey.size() - 1));
}

void resetToDefaults(State& state)
{
    // Every control moves to its default and counts as picked, so Save writes it; Cancel still
    // leaves the stored settings as they were (#1273).
    const UserSettings defaults;
    const auto themeIt = std::ranges::find(state.themes, defaults.themeId, &UI::DiscoveredTheme::id);
    state.themeChoice = (themeIt != state.themes.end())
                          ? ComboState{.index = static_cast<std::size_t>(themeIt - state.themes.begin()), .touched = true}
                          : state.themeChoice; // The default theme's file is missing: leave the choice as it is
    state.fontSizeChoice = Detail::defaultChoice(FONT_SIZE_OPTIONS, defaults.fontPointSize, &Detail::FontSizeOption::points);
    state.interfaceScaleChoice =
        Detail::defaultChoice(INTERFACE_SCALE_OPTIONS, defaults.interfaceScalePercent, &Detail::InterfaceScaleOption::percent);
    state.refreshRateChoice = Detail::defaultChoice(REFRESH_RATE_OPTIONS, defaults.refreshIntervalMs, &Detail::RefreshRateOption::valueMs);
    state.historyChoice = Detail::defaultChoice(HISTORY_OPTIONS, defaults.maxHistorySeconds, &Detail::HistoryOption::valueSeconds);
    state.forceNativeDecorationsOnWayland = defaults.forceNativeWindowDecorationsOnWayland;
    state.showPrivilegeNotice = defaults.showPrivilegeNotice;
    state.udpEventTrace = defaults.udpEventTrace;
    state.showProcessIcons = defaults.showProcessIcons;
    state.highlightNewProcesses = defaults.highlightNewProcesses;
    state.alerts = defaults.alerts;
    state.alertNotifications = defaults.alertNotifications;
    state.checkForUpdates = defaults.updates.enabled;
    state.virusTotalApiKey.fill('\0'); // the default is no key: Look up on VirusTotal off
}

Action render(State& state)
{
    const bool isOpen = ImGui::IsPopupOpen(POPUP_ID);
    if (!state.openRequested && !isOpen)
    {
        state.closeRequested = false; // Nothing to close either
        return Action::None;
    }

    if (state.openRequested)
    {
        ImGui::OpenPopup(POPUP_ID);
        state.openRequested = false;
    }

    // Kept centred and within the viewport on every frame it is open, not only when it appears: its
    // height grows with the font preset and display scale, and the main window can shrink while it
    // is open. It is NoMove, so re-centring never fights the user. The size cap stops it outgrowing
    // the viewport; the scrolling body below keeps the buttons inside it (#1129).
    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    const ImVec2 dialogMaxSize(UI::DialogMetrics::computeDialogMaxExtent(viewport->WorkSize.x),
                               UI::DialogMetrics::computeDialogMaxExtent(viewport->WorkSize.y));
    ImGui::SetNextWindowPos(viewport->GetCenter(), ImGuiCond_Always, ImVec2(0.5F, 0.5F));
    UI::Widgets::setNextDialogSizeConstraints(dialogMaxSize);
    // No explicit width. The former fixed 450px is gone and nothing replaces it: the popup is
    // ImGuiWindowFlags_AlwaysAutoResize and every column below is measured from the text it has to
    // hold, so auto-fit already produces exactly the width the content needs at the current font.
    //
    // Deliberately not re-expressed as an em multiple. ImGui honours SetNextWindowSize over
    // AlwaysAutoResize only on frames where the size was genuinely set by the API, so an
    // ImGuiCond_Appearing width is discarded by auto-fit from the second frame on -- it would be
    // inert code that merely looked like it was doing something. See #947's review of the same
    // pattern in ElevationNoticeLayer, where the width is authored and so is reapplied every frame.

    Action action = Action::None;
    const ImGuiWindowFlags popupFlags = ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoMove;

    if (ImGui::BeginPopupModal(POPUP_ID, nullptr, popupFlags))
    {
        const auto& theme = UI::Theme::get();
        const ImGuiStyle& style = ImGui::GetStyle();

        // Escape cancels, as the Cancel button does -- unless one of the combos was open. With
        // keyboard navigation on (UILayer), ImGui's own Escape handling in NewFrame() closes that
        // combo and hands focus back to this dialog within the same frame, so the same key press
        // would otherwise close the combo and then the whole dialog. So does a close request (#2827): a
        // popup can only be closed from inside it.
        if ((!state.comboOpenLastFrame && UI::Widgets::dialogEscapePressed()) || std::exchange(state.closeRequested, false))
        {
            ImGui::CloseCurrentPopup();
        }
        bool comboOpen = false;

        // Everything above the Cancel/Save row scrolls in a child sized to its content, but never
        // taller than leaves room for that row below it, so the buttons stay on screen at any font
        // size in any window height (#1129). Reserved: the title bar, the window padding, and the
        // footer (separator, spacing and the button row) with the item spacing between them.
        // The action row's buttons, measured from their text: the floor of 9.375 em is exactly the
        // former fixed 100px at the reference configuration, and the measured term takes over for
        // whichever of Cancel and Save is wider once the font grows. Reset to defaults sits at their
        // left at its own text's width, while the three fit at full width; in a dialog narrower than
        // that (the 200 px minimum window at the largest font) it takes a row of its own above them,
        // so Cancel and Save are never pushed past the dialog's edge (#1341 review).
        // The footer is the one every dialog shares (UI::Widgets::dialogFooter(), #1200); it is laid
        // out here, before the body, with the same inputs it will see, so the height reserved for it
        // is the height it takes.
        const float actionButtonWidth = UI::Widgets::footerButtonWidth({CANCEL_LABEL, SAVE_LABEL}, SETTINGS_BUTTON_MIN_EM);
        const float resetButtonWidth = UI::Widgets::footerLeadingButtonWidth(RESET_LABEL);
        const float actionRowWidth = resetButtonWidth + (actionButtonWidth * 2.0F) + (style.ItemSpacing.x * 2.0F);
        // The item spacing after the body, then the footer itself, laid out from the inputs
        // dialogFooter() will see below.
        const float footerHeight =
            style.ItemSpacing.y + UI::ChromeLayout::layoutDialogFooter(UI::Widgets::dialogFooterInput(actionButtonWidth, true, RESET_LABEL),
                                                                       style.ItemSpacing.y,
                                                                       ImGui::GetFrameHeight())
                                      .height;
        const float reservedHeight = ImGui::GetFrameHeight() + (style.WindowPadding.y * 2.0F) + footerHeight;
        const float bodyMaxHeight =
            UI::DialogMetrics::computeScrollableBodyMaxHeight(dialogMaxSize.y, reservedHeight, ImGui::GetFrameHeightWithSpacing() * 2.0F);
        UI::Widgets::setNextDialogSizeConstraints(ImVec2(std::numeric_limits<float>::max(), bodyMaxHeight));
        ImGui::BeginChild("##SettingsBody", ImVec2(0.0F, 0.0F), ImGuiChildFlags_AutoResizeX | ImGuiChildFlags_AutoResizeY);

        // ========================================
        // Appearance Section
        // ========================================
        (void) UI::Widgets::sectionHeader(ICON_FA_PALETTE, "Appearance");
        ImGui::Separator();
        ImGui::Spacing();

        // Column geometry, measured from the text it has to hold rather than fixed at 150/250px.
        // Those constants only looked right at one font size: at Small the labels used a fraction of
        // the 150px column and the 250px combos dwarfed values like "Small" and "250 ms", while at
        // Even Huger 150px was barely enough for "Metric Refresh Rate", as the update interval was
        // labelled then (#921).
        //
        // Measuring is better than an em multiple here because these columns hold variable text: it
        // is self-documenting, it tracks the theme list and option arrays if either gains an entry,
        // and it absorbs the glyph-metric differences between platforms automatically.
        const float emPx = ImGui::GetFontSize();
        const float labelGap = style.ItemSpacing.x * 2.0F;
        const float widestLabel = std::max({
            ImGui::CalcTextSize(THEME_LABEL).x,
            ImGui::CalcTextSize(FONT_SIZE_LABEL).x,
            ImGui::CalcTextSize(INTERFACE_SCALE_LABEL).x,
            ImGui::CalcTextSize(REFRESH_LABEL).x,
            ImGui::CalcTextSize(HISTORY_LABEL).x,
        });
        const float valueColumn = UI::DialogMetrics::computeValueColumnStart(widestLabel, labelGap);

        // What a combo needs beyond its text: ImGui's frame padding either side, plus the arrow
        // button, which it draws as a square of the frame height.
        const float comboDecoration = (style.FramePadding.x * 2.0F) + ImGui::GetFrameHeight();

        float widestAppearanceValue = 0.0F;
        for (const auto& themeEntry : state.themes)
        {
            widestAppearanceValue = std::max(widestAppearanceValue, ImGui::CalcTextSize(themeEntry.name.c_str()).x);
        }
        for (const auto& option : FONT_SIZE_OPTIONS)
        {
            widestAppearanceValue =
                std::max(widestAppearanceValue, ImGui::CalcTextSize(option.label.data(), option.label.data() + option.label.size()).x);
        }
        const std::string scaleAutoLabel = Detail::interfaceScaleAutoLabel(UI::Theme::get().measuredDisplayScale());
        widestAppearanceValue = std::max(widestAppearanceValue, ImGui::CalcTextSize(scaleAutoLabel.c_str()).x);
        widestAppearanceValue = std::max(widestAppearanceValue, ImGui::CalcTextSize("Custom (300%)").x); // a hand-edited scale's
        if (!state.themeChoice.index.has_value())
        {
            widestAppearanceValue = std::max(widestAppearanceValue, ImGui::CalcTextSize(state.customThemePreview.c_str()).x);
        }
        // Capped against the viewport. Theme names are read from a user's TOML with no length limit
        // (ThemeLoader), so measuring them is unbounded: a long name would otherwise widen this
        // auto-resizing popup past the window and put the combo's arrow and the buttons below it out
        // of reach. The floor keeps the control usable if the cap bites; ImGui clips the combo's
        // preview text, so a long name degrades to truncation rather than an unreachable control.
        const float comboMinWidth = (MIN_COMBO_EM * emPx) + comboDecoration;

        // The dialog auto-fits its widest row, and that is usually not a combo row: the two
        // Advanced buttons and the Reset/Cancel/Save row are both wider. Sized only to their own text,
        // the combos stopped short of the dialog's right edge, in line with neither the separators
        // nor Save (#972). Those rows are measured from text as well, so the width they will give
        // the dialog is known here, and the combos are widened to reach it.
        const float advancedRowWidth = ImGui::CalcTextSize(EDIT_CONFIG_LABEL).x + ImGui::CalcTextSize(OPEN_THEMES_LABEL).x +
                                       (style.FramePadding.x * 4.0F) + style.ItemSpacing.x;
        // actionButtonWidth, resetButtonWidth and actionRowWidth are measured above, with the footer.
        // The Advanced section's checkboxes: a square of the frame height, then the label. On
        // native Wayland the window-decorations one is the widest row in the dialog.
        const auto checkboxWidth = [&style](const char* label)
        {
            return ImGui::GetFrameHeight() + style.ItemInnerSpacing.x + ImGui::CalcTextSize(label).x;
        };
#ifndef _WIN32
        const float checkboxRowWidth = std::max({
            checkboxWidth(PRIVILEGE_NOTICE_LABEL),
            checkboxWidth(PROCESS_ICONS_LABEL),
            checkboxWidth(HIGHLIGHT_NEW_LABEL),
            checkboxWidth(UDP_EVENT_TRACE_LABEL), // #3366
            state.updateCheckOffered ? checkboxWidth(CHECK_UPDATES_LABEL) : 0.0F,
            state.startAtLoginOffered ? checkboxWidth(START_AT_LOGIN_LABEL) : 0.0F,
            checkboxWidth(ALERT_NOTIFY_LABEL),
            Core::VideoBackend::isWayland() ? checkboxWidth(NATIVE_DECORATIONS_LABEL) : 0.0F,
        });
#else
        const float checkboxRowWidth = std::max({
            checkboxWidth(PRIVILEGE_NOTICE_LABEL),
            checkboxWidth(PROCESS_ICONS_LABEL),
            checkboxWidth(HIGHLIGHT_NEW_LABEL),
            checkboxWidth(UDP_EVENT_TRACE_LABEL),
            checkboxWidth(ALERT_NOTIFY_LABEL),
            state.updateCheckOffered ? checkboxWidth(CHECK_UPDATES_LABEL) : 0.0F,
            state.startAtLoginOffered ? checkboxWidth(START_AT_LOGIN_LABEL) : 0.0F,
        });
#endif
        const float widestOtherRow = std::max({advancedRowWidth, actionRowWidth, checkboxRowWidth});

        // The rows are laid out inside the scrolling body, which has no padding of its own: its
        // content starts at 0, flush with the dialog's content edge. The row budget allows for the
        // dialog's padding either side plus the body's scrollbar, which appears when it scrolls.
        const float rowSurrounding = (style.WindowPadding.x * 2.0F) + style.ScrollbarSize;
        const float appearanceComboWidth = UI::DialogMetrics::computeCappedControlWidth(
            UI::DialogMetrics::computeFilledControlWidth(widestAppearanceValue + comboDecoration, valueColumn, 0.0F, widestOtherRow),
            valueColumn,
            rowSurrounding,
            viewport->WorkSize.x,
            comboMinWidth);

        // Theme dropdown
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted(THEME_LABEL);
        ImGui::SameLine(valueColumn);
        ImGui::SetNextItemWidth(appearanceComboWidth);

        if (!state.themes.empty())
        {
            const char* currentTheme = (state.themeChoice.index.has_value() && *state.themeChoice.index < state.themes.size())
                                         ? state.themes[*state.themeChoice.index].name.c_str()
                                         : state.customThemePreview.c_str();
            if (UI::Widgets::beginOutlinedCombo("##Theme", currentTheme))
            {
                comboOpen = true;
                for (std::size_t i = 0; i < state.themes.size(); ++i)
                {
                    const bool isSelected = (state.themeChoice.index == i);
                    // Scoped by id: two themes can share a display name (a user copy of a built-in,
                    // renamed), and the label alone would give both entries one widget ID.
                    ImGui::PushID(state.themes[i].id.c_str());
                    if (ImGui::Selectable(state.themes[i].name.c_str(), isSelected))
                    {
                        state.themeChoice = ComboState{.index = i, .touched = true};
                    }
                    if (isSelected)
                    {
                        ImGui::SetItemDefaultFocus();
                    }
                    ImGui::PopID();
                }
                UI::Widgets::endOutlinedCombo();
            }
        }

        ImGui::Spacing();

        // Font size dropdown
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted(FONT_SIZE_LABEL);
        ImGui::SameLine(valueColumn);
        ImGui::SetNextItemWidth(appearanceComboWidth);

        // NOLINT comments below: label is always initialized from a string literal, so .data() is null-terminated
        // The font size always matches an option (a point size is clamped to the options' range when it is read
        // or set, #3375), but a Ctrl+= change while the dialog is open moves it, so the preview follows the live
        // setting.
        constexpr auto DEFAULT_FONT_INDEX =
            static_cast<std::size_t>(UI::FONT_POINT_SIZE_DEFAULT) - static_cast<std::size_t>(UI::FONT_POINT_SIZE_MIN);
        const auto liveFontIndex =
            optionIndexOf(FONT_SIZE_OPTIONS, UserConfig::get().settings().fontPointSize, &Detail::FontSizeOption::points);
        const std::size_t fontPreviewIndex =
            (state.fontSizeChoice.touched ? state.fontSizeChoice.index : liveFontIndex).value_or(DEFAULT_FONT_INDEX);
        const char* currentFontSize = FONT_SIZE_OPTIONS[fontPreviewIndex].label.data(); // NOLINT(bugprone-suspicious-stringview-data-usage)
        if (UI::Widgets::beginOutlinedCombo("##FontSize", currentFontSize))
        {
            comboOpen = true;
            for (std::size_t i = 0; i < FONT_SIZE_OPTIONS.size(); ++i)
            {
                const bool isSelected = (fontPreviewIndex == i);
                if (ImGui::Selectable(FONT_SIZE_OPTIONS[i].label.data(), isSelected)) // NOLINT(bugprone-suspicious-stringview-data-usage)
                {
                    state.fontSizeChoice = ComboState{.index = i, .touched = true};
                }
                if (isSelected)
                {
                    ImGui::SetItemDefaultFocus();
                }
            }
            UI::Widgets::endOutlinedCombo();
        }
        ImGui::SetItemTooltip("The size of text, in points; headings are 2 points larger. 8 pt is the default. "
                              "Ctrl+= and Ctrl+- change it a point at a time");

        // Interface scale (#3376): the size of text and controls in place of the display's own scale, for a display
        // that misreports it. Auto shows what the display reports, so it never hides what it picked.
        ImGui::Spacing();
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted(INTERFACE_SCALE_LABEL);
        ImGui::SameLine(valueColumn);
        ImGui::SetNextItemWidth(appearanceComboWidth);
        {
            const int livePercent = UserConfig::get().settings().interfaceScalePercent;
            const auto liveScaleIndex = optionIndexOf(INTERFACE_SCALE_OPTIONS, livePercent, &Detail::InterfaceScaleOption::percent);
            // No preset for a hand-edited value (interface_scale = 180): shown as Custom, as the refresh and history
            // combos show theirs, never as Auto.
            const std::optional<std::size_t> scaleIndex =
                state.interfaceScaleChoice.touched ? state.interfaceScaleChoice.index : liveScaleIndex;
            const auto scaleLabel = [&scaleAutoLabel](std::size_t index)
            {
                return INTERFACE_SCALE_OPTIONS[index].percent == 0 ? scaleAutoLabel : std::string(INTERFACE_SCALE_OPTIONS[index].label);
            };
            const std::string preview = scaleIndex.has_value() ? scaleLabel(*scaleIndex) : std::format("Custom ({}%)", livePercent);
            if (UI::Widgets::beginOutlinedCombo("##InterfaceScale", preview.c_str()))
            {
                comboOpen = true;
                for (std::size_t i = 0; i < INTERFACE_SCALE_OPTIONS.size(); ++i)
                {
                    const bool isSelected = (scaleIndex == i);
                    if (ImGui::Selectable(scaleLabel(i).c_str(), isSelected))
                    {
                        state.interfaceScaleChoice = ComboState{.index = i, .touched = true};
                    }
                    if (isSelected)
                    {
                        ImGui::SetItemDefaultFocus();
                    }
                }
                UI::Widgets::endOutlinedCombo();
            }
            ImGui::SetItemTooltip("The size of text and controls. Auto uses the display's own scale; pick a size when the display reports "
                                  "the wrong one");
            // Under WSL, Auto's 100% is WSLg's report, not the display's (#3376): say so where the setting is.
            if (state.underWsl && scaleIndex.has_value() && INTERFACE_SCALE_OPTIONS[*scaleIndex].percent == 0)
            {
                ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + appearanceComboWidth + valueColumn);
                ImGui::TextColored(UI::Theme::get().scheme().textMuted,
                                   "WSLg reports every display at 100%%. If text looks small, pick the scale Windows uses "
                                   "(Windows Settings > Display > Scale).");
                ImGui::PopTextWrapPos();
            }
        }

        // The programs' icons beside the names in the Processes, Process Details, Services and Startup
        // tabs (#1800).
        ImGui::Spacing();
        UI::Widgets::outlinedCheckbox(PROCESS_ICONS_LABEL, &state.showProcessIcons);
        ImGui::SetItemTooltip("Show each program's icon beside its name in the Processes, Services and Startup tabs and Process Details");
        UI::Widgets::outlinedCheckbox(HIGHLIGHT_NEW_LABEL, &state.highlightNewProcesses);
        ImGui::SetItemTooltip("Tint a process's row for a few seconds after it starts, and keep it dimmed for a moment after it exits, so "
                              "short-lived processes stand out");

        UI::Widgets::sectionGap();

        // ========================================
        // Performance Section
        // ========================================
        // The performance combos hold much shorter values ("250 ms", "5 minutes") than the theme
        // names above, so they get their own measured width and keep the established look by sharing
        // the Appearance combos' right edge.
        float widestPerfValue = 0.0F;
        for (const auto& option : REFRESH_RATE_OPTIONS)
        {
            widestPerfValue =
                std::max(widestPerfValue, ImGui::CalcTextSize(option.label.data(), option.label.data() + option.label.size()).x);
        }
        for (const auto& option : HISTORY_OPTIONS)
        {
            widestPerfValue =
                std::max(widestPerfValue, ImGui::CalcTextSize(option.label.data(), option.label.data() + option.label.size()).x);
        }
        // A stored value that isn't an option shows as "Custom (...)", which can be the widest.
        if (!state.refreshRateChoice.index.has_value())
        {
            widestPerfValue = std::max(widestPerfValue, ImGui::CalcTextSize(state.customRefreshPreview.c_str()).x);
        }
        if (!state.historyChoice.index.has_value())
        {
            widestPerfValue = std::max(widestPerfValue, ImGui::CalcTextSize(state.customHistoryPreview.c_str()).x);
        }
        const float perfComboWidth = UI::DialogMetrics::computeCappedControlWidth(
            widestPerfValue + comboDecoration, valueColumn, rowSurrounding, viewport->WorkSize.x, comboMinWidth);
        const float perfLabelWidth = UI::DialogMetrics::computeRightAlignedStart(valueColumn, appearanceComboWidth, perfComboWidth);

        (void) UI::Widgets::sectionHeader(ICON_FA_GAUGE_HIGH, "Performance");
        ImGui::Separator();
        ImGui::Spacing();

        // Update interval dropdown
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted(REFRESH_LABEL);
        ImGui::SameLine(perfLabelWidth);
        ImGui::SetNextItemWidth(perfComboWidth);

        const char* currentRefresh =
            state.refreshRateChoice.index.has_value()
                ? REFRESH_RATE_OPTIONS[*state.refreshRateChoice.index].label.data() // NOLINT(bugprone-suspicious-stringview-data-usage)
                : state.customRefreshPreview.c_str();
        if (UI::Widgets::beginOutlinedCombo("##RefreshRate", currentRefresh))
        {
            comboOpen = true;
            for (std::size_t i = 0; i < REFRESH_RATE_OPTIONS.size(); ++i)
            {
                const bool isSelected = (state.refreshRateChoice.index == i);
                if (ImGui::Selectable(REFRESH_RATE_OPTIONS[i].label.data(), // NOLINT(bugprone-suspicious-stringview-data-usage)
                                      isSelected))
                {
                    state.refreshRateChoice = ComboState{.index = i, .touched = true};
                }
                if (isSelected)
                {
                    ImGui::SetItemDefaultFocus();
                }
            }
            UI::Widgets::endOutlinedCombo();
        }

        ImGui::Spacing();

        // History length dropdown
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted(HISTORY_LABEL);
        ImGui::SameLine(perfLabelWidth);
        ImGui::SetNextItemWidth(perfComboWidth);

        const char* currentHistory =
            state.historyChoice.index.has_value()
                ? HISTORY_OPTIONS[*state.historyChoice.index].label.data() // NOLINT(bugprone-suspicious-stringview-data-usage)
                : state.customHistoryPreview.c_str();
        if (UI::Widgets::beginOutlinedCombo("##History", currentHistory))
        {
            comboOpen = true;
            for (std::size_t i = 0; i < HISTORY_OPTIONS.size(); ++i)
            {
                const bool isSelected = (state.historyChoice.index == i);
                if (ImGui::Selectable(HISTORY_OPTIONS[i].label.data(), isSelected)) // NOLINT(bugprone-suspicious-stringview-data-usage)
                {
                    state.historyChoice = ComboState{.index = i, .touched = true};
                }
                if (isSelected)
                {
                    ImGui::SetItemDefaultFocus();
                }
            }
            UI::Widgets::endOutlinedCombo();
        }

        // Per-process network counters are TCP only by default. UDP needs a kernel event trace on Windows, which costs
        // some CPU under heavy UDP and runs only as administrator (#1492), and on Linux an eBPF counter TaskSmack loads only
        // when started as root (#3366, #3580).
        ImGui::Spacing();
        // A counter this system can't load isn't offered (#3366), though one already on can still be turned off.
        const bool offUnsupported = state.udpUnsupported && !state.udpEventTrace;
        ImGui::BeginDisabled(offUnsupported);
        UI::Widgets::outlinedCheckbox(UDP_EVENT_TRACE_LABEL, &state.udpEventTrace);
        ImGui::EndDisabled();
#ifdef _WIN32
        ImGui::SetItemTooltip("Net Sent and Net Received count TCP only unless this is on. On, and with TaskSmack running as "
                              "administrator, TaskSmack starts a Windows network event trace (ETW) to count UDP too: QUIC/HTTP3, "
                              "video calls, games, DNS. It costs some CPU when there is a lot of UDP traffic.");
#else
        ImGui::SetItemTooltip("Net Sent and Net Received count TCP only unless this is on. On, with TaskSmack started as administrator, "
                              "it counts UDP too with a small eBPF program in the kernel: QUIC/HTTP3, video calls, games, DNS.");
#endif
        // What it is doing, as the collector last said, on both platforms (#3879). Wrapped to the dialog's row budget,
        // so a large font or a narrow window doesn't clip or widen it.
        ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + appearanceComboWidth + valueColumn);
        const UdpCountingLine udpLine = udpCountingLine(state.udpEventTrace, state.udpDelivering, state.udpUnsupported, state.udpProblem);
        UI::Widgets::labelledTextColored(
            udpLine.warning ? theme.scheme().textWarning : theme.scheme().textMuted, udpLine.lead, udpLine.detail, udpLine.end);
        ImGui::PopTextWrapPos();

        UI::Widgets::sectionGap();

        renderAlerts(state, UI::DialogMetrics::computeDialogMaxExtent(viewport->WorkSize.x) - rowSurrounding);
        UI::Widgets::sectionGap();

        // ========================================
        // Task Manager Section (#3072, Windows)
        // ========================================
        if (state.taskManager != nullptr && state.taskManager->supported)
        {
            (void) UI::Widgets::sectionHeader(ICON_FA_LIST, "Task Manager");
            ImGui::Separator();
            ImGui::Spacing();
            // Wrapped at the width the other rows give the dialog, so a long path never widens it.
            const float wrapWidth = std::max(widestOtherRow, valueColumn + appearanceComboWidth);
            if (const TaskManagerRequest request =
                    TaskManagerReplacementRows::renderSettings(*state.taskManager, state.taskManagerRow, wrapWidth);
                request != TaskManagerRequest::None)
            {
                state.taskManagerRequest = request;
            }
            UI::Widgets::sectionGap();
        }

        // ========================================
        // Advanced Section
        // ========================================
        (void) UI::Widgets::sectionHeader(ICON_FA_FOLDER_OPEN, "Advanced");
        ImGui::Separator();
        ImGui::Spacing();

        // config.toml couldn't be used (#4318): said here, above the button that opens it to fix.
        if (!state.configProblem.empty())
        {
            ImGui::PushStyleColor(ImGuiCol_Text, theme.scheme().textWarning);
            ImGui::TextWrapped("%s %s", ICON_FA_TRIANGLE_EXCLAMATION, state.configProblem.c_str());
            ImGui::PopStyleColor();
        }
        // Theme files that couldn't be loaded (#5124), which the theme list leaves out: said above Open Themes Folder.
        for (const std::string& problem : state.themeProblems)
        {
            ImGui::PushStyleColor(ImGuiCol_Text, theme.scheme().textWarning);
            ImGui::TextWrapped("%s %s", ICON_FA_TRIANGLE_EXCLAMATION, problem.c_str());
            ImGui::PopStyleColor();
        }
        if (!state.themeProblems.empty())
        {
            ImGui::PushStyleColor(ImGuiCol_Text, theme.scheme().textMuted);
            ImGui::TextWrapped("%s", THEME_PROBLEMS_RESTART_NOTE); // wrapped, as the warnings above it are
            ImGui::PopStyleColor();
        }

        // Button row for config file and themes folder
        // Push text color to ensure visibility on button backgrounds
        ImGui::PushStyleColor(ImGuiCol_Text, theme.scheme().textPrimary);
        ImGui::BeginDisabled(state.openingPath); // the last one's open still runs (#3155)
        if (ImGui::Button(EDIT_CONFIG_LABEL))
        {
            action = Action::EditConfig;
        }
        ImGui::SameLine();
        if (ImGui::Button(OPEN_THEMES_LABEL))
        {
            action = Action::OpenThemesFolder;
        }
        ImGui::EndDisabled();
        ImGui::PopStyleColor();
        WithheldOpenNotice::draw(state.withheldPath); // what an elevated TaskSmack didn't open (#3658)

        // The notice TaskSmack shows at startup when it runs without the rights to read every
        // process. Its "Don't show again" clears this; here it can be turned back on (#1273).
        ImGui::Spacing();
        UI::Widgets::outlinedCheckbox(PRIVILEGE_NOTICE_LABEL, &state.showPrivilegeNotice);
        ImGui::SetItemTooltip("At startup, say when TaskSmack can't read every process's details without administrator or root rights");

        // The opt-in update check (#3093), where it is offered: off by default, and then nothing is sent.
        // Check now asks at once, and only while the box is ticked, so an unticked box always means no request.
        if (state.updateCheckOffered)
        {
            ImGui::Spacing();
            UI::Widgets::outlinedCheckbox(CHECK_UPDATES_LABEL, &state.checkForUpdates);
            ImGui::SetItemTooltip("Once a day, ask GitHub for the latest TaskSmack release and say in the status bar when it is "
                                  "newer, with a link to its page. The request carries TaskSmack's version and nothing else; "
                                  "nothing is downloaded or installed.");
            ImGui::TextColored(theme.scheme().textMuted, "%s", CHECK_UPDATES_NOTE);
            ImGui::PushStyleColor(ImGuiCol_Text, theme.scheme().textPrimary);
            ImGui::BeginDisabled(!state.checkForUpdates || state.updateChecking);
            if (ImGui::Button(CHECK_NOW_LABEL))
            {
                action = Action::CheckForUpdates;
            }
            ImGui::EndDisabled();
            ImGui::PopStyleColor();
            // Disabled, it says why (#4757)
            if ((!state.checkForUpdates || state.updateChecking) &&
                ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip | ImGuiHoveredFlags_AllowWhenDisabled))
            {
                ImGui::SetTooltip("%s", state.updateChecking ? CHECK_NOW_RUNNING : CHECK_NOW_NEEDS_DAILY);
            }
            if (!state.updateSummary.empty())
            {
                ImGui::SameLine();
                ImGui::TextUnformatted(state.updateSummary.c_str());
            }
        }

        // Look up on VirusTotal's API key (#3094): the user's own; empty turns the action off. Masked like a password,
        // as wide as the other rows, and never logged.
        ImGui::Spacing();
        ImGui::TextUnformatted(VIRUSTOTAL_KEY_LABEL);
        // Sized from the measured rows only, never from the space available, which is last frame's width and
        // would feed back into the auto-resize.
        ImGui::SetNextItemWidth(widestOtherRow);
        ImGui::InputTextWithHint("##VirusTotalApiKey",
                                 "Empty: Look up on VirusTotal is off",
                                 state.virusTotalApiKey.data(),
                                 state.virusTotalApiKey.size(),
                                 ImGuiInputTextFlags_Password);
        if (const std::string_view typed = Detail::trimmedKey(state.virusTotalApiKey);
            !typed.empty() && !Domain::VirusTotal::isApiKey(typed))
        {
            ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + widestOtherRow);
            ImGui::TextColored(theme.scheme().textError, "Not a VirusTotal API key (64 hex digits): it won't be saved");
            ImGui::PopTextWrapPos();
        }
        else
        {
            ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + widestOtherRow);
            ImGui::TextColored(theme.scheme().textMuted, "%s", VIRUSTOTAL_KEY_NOTE);
            ImGui::PopTextWrapPos();
        }

        // Start at sign-in (#3093, part 2), where it is offered.
        // Wrapped at the narrower of the width the other rows give the dialog and the width the body has now, so a long
        // path never widens it, whichever rows set the width on this platform (#3093 part 2, #3376).
        if (state.startAtLoginOffered && renderStartAtLogin(state, std::min(widestOtherRow, ImGui::GetContentRegionAvail().x)))
        {
            action = Action::RepairStartAtLogin;
        }

        // About moved out of F1, which now opens Help (#172); it is reached from here and from Help.
        // Only one modal is open at a time, so this closes Settings, as Cancel does, first.
        ImGui::Spacing();
        ImGui::PushStyleColor(ImGuiCol_Text, theme.scheme().textPrimary);
        if (ImGui::Button(ABOUT_LABEL))
        {
            ImGui::CloseCurrentPopup();
            action = Action::OpenAbout;
        }
        ImGui::PopStyleColor();
        ImGui::SetItemTooltip("Version, build and licences. Closes Settings without saving.");

#ifndef _WIN32
        // Only meaningful on native Wayland -- the custom title bar's drag/resize
        // implementation depends on compositor hand-off there in ways that don't apply
        // to X11/XWayland (see #744, #749). Hidden elsewhere since it would have no effect.
        if (Core::VideoBackend::isWayland())
        {
            ImGui::Spacing();
            UI::Widgets::outlinedCheckbox(NATIVE_DECORATIONS_LABEL, &state.forceNativeDecorationsOnWayland);
            ImGui::TextColored(theme.scheme().textMuted, "Takes effect after restarting TaskSmack.");
        }
#endif

        ImGui::EndChild(); // ##SettingsBody

        // ========================================
        // Buttons (pinned below the scrolling body)
        // ========================================
        // The footer every dialog shares (#1200): [Reset to defaults] ... [Cancel][Save]. Cancel and
        // Save at actionButtonWidth (measured above, with the footer's height), shrunk to the row when
        // the viewport-capped dialog is narrower than it (#1129), so Cancel can't be pushed off the
        // left edge. Reset to defaults keeps its width: at their left, or on its own row above them
        // when the dialog is too narrow for all three -- decided from the same inputs the reserved
        // height above was measured with.
        //
        // Save fills with the success colour for the positive action. Its label is drawn in whichever
        // of the theme's two poles -- its text colour or its window background -- reads better on the
        // fill showing in the button's current state; the ordinary text colour was nearly invisible
        // on it in most of the bundled themes (#969).
        const UI::Widgets::ButtonFills saveFills{
            .resting = theme.scheme().successButton,
            .hovered = theme.scheme().successButtonHovered,
            .pressed = theme.scheme().successButtonActive,
        };
        const UI::Widgets::DialogFooterButton saveButton{.label = SAVE_LABEL, .fills = &saveFills, .tooltip = nullptr};
        const UI::Widgets::DialogFooterButton cancelButton{.label = CANCEL_LABEL, .fills = nullptr, .tooltip = nullptr};
        const UI::Widgets::DialogFooterButton resetButton{
            .label = RESET_LABEL,
            .fills = nullptr,
            .tooltip = "Put every setting here back to its default; Save keeps them",
        };
        switch (UI::Widgets::dialogFooter(saveButton, cancelButton, actionButtonWidth, resetButton))
        {
        case UI::Widgets::DialogFooterAction::Primary:
            action = Action::Save;
            ImGui::CloseCurrentPopup();
            break;
        case UI::Widgets::DialogFooterAction::Secondary:
            ImGui::CloseCurrentPopup();
            break;
        case UI::Widgets::DialogFooterAction::Leading:
            resetToDefaults(state);
            break;
        case UI::Widgets::DialogFooterAction::None:
            break;
        }

        state.comboOpenLastFrame = comboOpen;
        ImGui::EndPopup();
    }
    else
    {
        state.comboOpenLastFrame = false;
    }
    return action;
}

} // namespace App::SettingsDialog
