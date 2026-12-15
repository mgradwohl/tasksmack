#pragma once

#include "Event.h"

#include <cstdint>
#include <optional>
#include <string>
#include <utility>

namespace Core
{

/// Process selection event - emitted when user selects a process in the process list
/// Used to coordinate between ProcessesPanel and ProcessDetailsPanel without tight coupling.
/// The process is named by its exact identity, PID and start time (#1503): a PID can be reused, and
/// the uniqueKey hash of the two could collide, so neither alone tells the selected process apart.
class ProcessSelectedEvent : public Event
{
  public:
    explicit ProcessSelectedEvent(std::int32_t pid, std::uint64_t startTimeTicks) : m_Pid(pid), m_StartTimeTicks(startTimeTicks)
    {}

    [[nodiscard]] auto getPid() const -> std::int32_t
    {
        return m_Pid;
    }

    /// The process's raw start time, as Domain::ProcessSnapshot::startTimeTicks reports it.
    [[nodiscard]] auto getStartTimeTicks() const -> std::uint64_t
    {
        return m_StartTimeTicks;
    }

    EVENT_CLASS_TYPE(ProcessSelected)

  private:
    std::int32_t m_Pid;
    std::uint64_t m_StartTimeTicks;
};

/// A tab of Process Details (App's SelectOverride::DetailsTab is this type): what a ShowProcessDetailsEvent may ask for.
enum class ProcessDetailsTab : std::uint8_t
{
    Overview,
    Gpu,
    Npu, ///< Shown only on a machine with an NPU or compute accelerator (#1869); otherwise nothing is selected
    Network,
};

/// Show-process-details request - emitted when the user asks to see a process's details from
/// somewhere other than the Process Details tab itself, e.g. the Processes table's row menu (#1209).
/// The shell switches to that tab; the process is selected by the ProcessSelectedEvent raised first.
/// It can also name the Process Details tab to show (TASKSMACK_DETAILS_TAB, a demo's details= step, #4603), and,
/// for a startup selection under another main tab (TASKSMACK_TAB), leave the main tab where it is.
class ShowProcessDetailsEvent : public Event
{
  public:
    ShowProcessDetailsEvent() = default;
    explicit ShowProcessDetailsEvent(std::optional<ProcessDetailsTab> tab, bool bringForward = true) noexcept
        : m_Tab(tab), m_BringForward(bringForward)
    {}

    /// The Process Details tab to show; nullopt leaves it as it is.
    [[nodiscard]] std::optional<ProcessDetailsTab> tab() const noexcept
    {
        return m_Tab;
    }

    /// Whether the shell brings the Process Details main tab forward; false only selects tab() for later.
    [[nodiscard]] bool bringForward() const noexcept
    {
        return m_BringForward;
    }

    EVENT_CLASS_TYPE(ShowProcessDetails)

  private:
    std::optional<ProcessDetailsTab> m_Tab;
    bool m_BringForward = true;
};

/// Show-service request (#1886): emitted when the user asks to see a service from elsewhere, e.g. Process
/// Details' Services section. The shell brings the Services tab forward and the Services panel selects the
/// service by name and scrolls it into view.
class ShowServiceEvent : public Event
{
  public:
    explicit ShowServiceEvent(std::string name) : m_Name(std::move(name))
    {}

    [[nodiscard]] const std::string& name() const noexcept
    {
        return m_Name;
    }

    EVENT_CLASS_TYPE(ShowService)

  private:
    std::string m_Name;
};

/// Refresh rate changed event - emitted when user changes the sampling interval
/// Allows panels with background samplers to update their refresh rates
class RefreshRateChangedEvent : public Event
{
  public:
    /// @param initial True for the configured value ShellLayer delivers once at startup (#1079):
    ///        apply it, but don't force a sample, since the models were just seeded (#1102).
    explicit RefreshRateChangedEvent(int intervalMs, bool initial = false) : m_IntervalMs(intervalMs), m_Initial(initial)
    {}

    [[nodiscard]] auto getIntervalMs() const -> int
    {
        return m_IntervalMs;
    }

    [[nodiscard]] auto isInitial() const -> bool
    {
        return m_Initial;
    }

    EVENT_CLASS_TYPE(RefreshRateChanged)

  private:
    int m_IntervalMs;
    bool m_Initial;
};

/// History duration changed event - emitted when user changes the history window (seconds)
/// Panels should adjust chart windows and domain models should update trim thresholds
class HistoryDurationChangedEvent : public Event
{
  public:
    /// @param initial True for the configured value ShellLayer delivers once at startup (#1079):
    ///        apply it, but don't force a sample (#1102).
    explicit HistoryDurationChangedEvent(int seconds, bool initial = false) : m_Seconds(seconds), m_Initial(initial)
    {}

    [[nodiscard]] auto isInitial() const -> bool
    {
        return m_Initial;
    }

    [[nodiscard]] auto getSeconds() const -> int
    {
        return m_Seconds;
    }

    EVENT_CLASS_TYPE(HistoryDurationChanged)

  private:
    int m_Seconds;
    bool m_Initial;
};

/// The Settings toggle "Count UDP traffic per process" changed (#1492, Windows): the Processes panel
/// starts or stops its UDP event trace.
class UdpEventTraceChangedEvent : public Event
{
  public:
    explicit UdpEventTraceChangedEvent(bool enabled) : m_Enabled(enabled)
    {}

    [[nodiscard]] auto isEnabled() const -> bool
    {
        return m_Enabled;
    }

    EVENT_CLASS_TYPE(UdpEventTraceChanged)

  private:
    bool m_Enabled;
};

// There is deliberately no theme-changed or font-size-changed event (#1178). Rendering is immediate
// mode and reads UI::Theme every frame, so a new theme shows on the next frame, and font-dependent
// caches already invalidate themselves by comparing the font and UI::Theme::fontGeneration().
// Such an event only ever made ProcessesPanel run an extra process enumeration for a purely visual
// change.

// The active-tab-changed event is App's, App/ActiveTabChangedEvent.h (#4413): it carries App::MainTab, which
// Core must not know. Its type id, EventType::ActiveTabChanged, stays in Event.h with the others.

/// Settings dialog request event - emitted when user wants to open settings
class OpenSettingsEvent : public Event
{
  public:
    OpenSettingsEvent() = default;

    EVENT_CLASS_TYPE(OpenSettings)
};

/// Alerts dialog request event (#5170) - emitted by F3, the title bar's warning button and the status bar's alerts button
class OpenAlertsEvent : public Event
{
  public:
    OpenAlertsEvent() = default;

    EVENT_CLASS_TYPE(OpenAlerts)
};

/// About dialog request event - emitted from Help's "About TaskSmack..." link and from Settings
class OpenAboutEvent : public Event
{
  public:
    OpenAboutEvent() = default;

    EVENT_CLASS_TYPE(OpenAbout)
};

/// Help window request event - emitted by F1 and the title bar's and status bar's ? buttons (#172)
class OpenHelpEvent : public Event
{
  public:
    OpenHelpEvent() = default;

    EVENT_CLASS_TYPE(OpenHelp)
};

/// Close request for the Help window, the About dialog, the Settings dialog and the Alerts dialog, whichever is open
/// (TASKSMACK_DEMO's close=dialog, #2827): each layer closes its own as its close button would (Settings and
/// Alerts as Cancel does, saving nothing) and lets the event on.
class CloseDialogEvent : public Event
{
  public:
    CloseDialogEvent() = default;

    EVENT_CLASS_TYPE(CloseDialog)
};

/// Settings' "Check now" (#3093): the shell's update checker asks GitHub at once, whatever the daily limit.
/// Settings raises it only while its "Check for updates daily" box is ticked, so nothing is sent otherwise.
class CheckForUpdatesEvent : public Event
{
  public:
    CheckForUpdatesEvent() = default;

    EVENT_CLASS_TYPE(CheckForUpdates)
};

/// What the title bar's update button shows (#3373; App's TitleBarButtons::UpdateButton is this type).
struct UpdateButtonState
{
    std::string tooltip; ///< One of TitleBarButtons' update tooltips, or the notice's text while active
    std::string url;     ///< The release page the active button opens; empty otherwise
    bool shown = false;  ///< Only where the update check is offered (an HTTPS client, a comparable version)
    bool active = false; ///< A newer release is out: the button can be clicked

    friend bool operator==(const UpdateButtonState&, const UpdateButtonState&) = default;
};

/// What the update check is doing (#3093), raised by the shell when it changes: for Settings, whether the
/// check is offered here at all, whether one is running (Check now waits for it), and a line about the
/// last check made this session ("Up to date", "TaskSmack v0.10.0 is available"), or empty; for the title
/// bar, its update button (#3373). One event for both (#4603), raised when either changes.
class UpdateCheckStatusEvent : public Event
{
  public:
    UpdateCheckStatusEvent(bool offered, bool checking, std::string summary, UpdateButtonState button = {})
        : m_Summary(std::move(summary)), m_Button(std::move(button)), m_Offered(offered), m_Checking(checking)
    {}

    /// The title bar's update button.
    [[nodiscard]] const UpdateButtonState& button() const noexcept
    {
        return m_Button;
    }

    /// False where there is no HTTPS client (Linux, for now), and in a synthetic or test-hook run.
    [[nodiscard]] bool offered() const noexcept
    {
        return m_Offered;
    }

    [[nodiscard]] bool checking() const noexcept
    {
        return m_Checking;
    }

    [[nodiscard]] const std::string& summary() const noexcept
    {
        return m_Summary;
    }

    EVENT_CLASS_TYPE(UpdateCheckStatus)

  private:
    std::string m_Summary;
    UpdateButtonState m_Button;
    bool m_Offered;
    bool m_Checking;
};

/// What Count UDP traffic per process is doing (#3366), raised by the Processes panel when its collector's status
/// changes, for Settings, which shows it beside the setting (#4603: it used to be a process-wide mailbox).
class UdpCountingStatusChangedEvent : public Event
{
  public:
    UdpCountingStatusChangedEvent(bool delivering, bool unsupported, std::string problem)
        : m_Problem(std::move(problem)), m_Delivering(delivering), m_Unsupported(unsupported)
    {}

    /// UDP is in the per-process counters now.
    [[nodiscard]] bool delivering() const noexcept
    {
        return m_Delivering;
    }

    /// The counter couldn't be loaded or read on this system.
    [[nodiscard]] bool unsupported() const noexcept
    {
        return m_Unsupported;
    }

    /// Why it isn't counting (not administrator; a trace that didn't start), or empty.
    [[nodiscard]] const std::string& problem() const noexcept
    {
        return m_Problem;
    }

    EVENT_CLASS_TYPE(UdpCountingStatusChanged)

  private:
    std::string m_Problem;
    bool m_Delivering;
    bool m_Unsupported;
};

/// The title bar's update button (#3373), while a newer release is out: the shell opens that release's
/// page in the browser, on a worker, as the status bar's notice does. Nothing is downloaded.
class OpenUpdatePageEvent : public Event
{
  public:
    OpenUpdatePageEvent() = default;

    EVENT_CLASS_TYPE(OpenUpdatePage)
};

/// Elevation notice dialog request event - emitted at startup when running without elevated privileges.
/// Carries the missing permissions (Platform::MissingPrivilege bits, #2303) the Linux text names; 0 elsewhere.
class OpenElevationNoticeEvent : public Event
{
  public:
    explicit OpenElevationNoticeEvent(std::uint8_t missingPrivileges = 0) : m_MissingPrivileges(missingPrivileges)
    {}

    [[nodiscard]] std::uint8_t missingPrivileges() const noexcept
    {
        return m_MissingPrivileges;
    }

    EVENT_CLASS_TYPE(OpenElevationNotice)

  private:
    std::uint8_t m_MissingPrivileges = 0;
};

/// The app is exiting (#4590): raised once by Application::detachAllLayers(), after the run loop has ended and
/// before any layer's onDetach(). Not a request and can't be vetoed (WindowCloseEvent is the vetoable one). A
/// layer handles it to get out of the user's way before the teardown's waits: ShellLayer saves what it reads from
/// the window and hides it, and the panels ask their samplers to stop, so the joins at onDetach() overlap instead
/// of running one after another. Every handler returns false, so every layer and panel hears it.
class AppExitingEvent : public Event
{
  public:
    AppExitingEvent() = default;
    EVENT_CLASS_TYPE(AppExiting)
};

} // namespace Core
