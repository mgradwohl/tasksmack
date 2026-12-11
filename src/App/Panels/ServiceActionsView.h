#pragma once

// The Services tab's actions (#1577): Start / Stop / Restart / Startup type in each row's context
// menu and in an action bar for the selected row, the confirm for destructive ones (the shared
// ProcessActionConfirm dialog, centred), and the result line. An action runs on a worker thread of
// its own (BackgroundTask), never on the UI or the sampler thread: the platform call can wait a long
// time per state change (minutes, for a slow service still making progress; #2127), so it carries a
// stop token: cancel() or the destructor abandons that wait within one poll (#1591). The pure
// helpers (which actions apply, the critical list, the texts) make no ImGui calls.

#include "App/Panels/BackgroundTask.h"
#include "Platform/IServiceActions.h"
#include "Platform/IServiceProbe.h"
#include "Platform/NativeId.h"
#include "Platform/ThreadName.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

namespace App
{

enum class ServiceActionKind : std::uint8_t
{
    Start,
    Stop,
    Restart,
    SetStartType,
};

/// One action on one service, captured when it is asked for: the confirm and the worker act on this
/// copy, never on whatever row is selected by then.
struct ServiceActionRequest
{
    ServiceActionKind kind = ServiceActionKind::Start;
    std::string name;
    /// The probe's id for the service (#4304), passed back to the actions: never rebuilt from name.
    Platform::NativeId nativeId = Platform::NativeId::None;
    std::string displayName;
    Platform::ServiceStartType startType = Platform::ServiceStartType::Unknown;     ///< SetStartType's target.
    Platform::ServiceStartType fromStartType = Platform::ServiceStartType::Unknown; ///< The start type when asked.
    bool critical = false;                                                          ///< isCriticalService() when asked.
};

/// What the result line shows.
struct ServiceActionMessage
{
    bool ok = false;
    std::string text; ///< Empty when there is nothing to show.
    /// Offer "Restart as administrator..." beside it (#3669): refused for want of an administrator, with no
    /// password prompt to retry it, where TaskSmack can restart elevated (Windows).
    bool offersRestart = false;
};

namespace ServiceActionsDetail
{

/// How long a finished action's result line stays up, in seconds.
inline constexpr float RESULT_SECONDS = 8.0F;
/// How long a result that offers "Restart as administrator..." stays up: long enough to read it and decide (#3669).
inline constexpr float AUTHORIZE_RESULT_SECONDS = 30.0F;

/// Whether stopping @p name (a short name, case-insensitive) or a service of @p serviceType ("Driver":
/// a kernel or file-system driver) can destabilise Windows: RpcSs, EventLog, Winmgmt and the like.
[[nodiscard]] bool isCriticalService(std::string_view name, std::string_view serviceType);

/// Whether @p kind applies to a service in @p state, and the platform can run it at all: Start only a
/// stopped service, Stop a running or paused one, Restart a running one; the start type always.
[[nodiscard]] bool isApplicable(ServiceActionKind kind, Platform::ServiceState state, const Platform::ServiceActionCapabilities& caps);

/// Whether @p request asks for a confirm first: Stop, Restart and setting Disabled.
[[nodiscard]] bool needsConfirm(const ServiceActionRequest& request);

[[nodiscard]] ServiceActionRequest makeRequest(ServiceActionKind kind,
                                               const Platform::ServiceInfo& service,
                                               Platform::ServiceStartType startType = Platform::ServiceStartType::Unknown);

/// The confirm's title, question (with the critical warning first for a critical service) and button.
[[nodiscard]] std::string confirmTitle(const ServiceActionRequest& request);
[[nodiscard]] std::string confirmQuestion(const ServiceActionRequest& request);
[[nodiscard]] const char* confirmLabel(const ServiceActionRequest& request);

/// "Stopping Spooler..." while it runs.
[[nodiscard]] std::string progressText(const ServiceActionRequest& request);

/// "Stopped Spooler", or "Could not stop Spooler: Requires administrator".
[[nodiscard]] ServiceActionMessage resultMessage(const ServiceActionRequest& request, const Platform::ServiceActionResult& result);

} // namespace ServiceActionsDetail

/// The actions' state between frames, owned by ServicesPanel; drawn from ServicesView. Used on the UI
/// thread only: the worker gets its own copy of the request, a shared_ptr to the actions and a stop
/// token (whose shared state is thread-safe), and hands back only its plain result, through the future.
class ServiceActionsView
{
  public:
    explicit ServiceActionsView(std::shared_ptr<Platform::IServiceActions> actions);
    /// Cancels an action still running (cancel()), then waits for it: within one platform poll
    /// (250 ms on Windows) rather than the platform's full wait.
    ~ServiceActionsView();

    ServiceActionsView(const ServiceActionsView&) = delete;
    ServiceActionsView& operator=(const ServiceActionsView&) = delete;
    ServiceActionsView(ServiceActionsView&&) = delete;
    ServiceActionsView& operator=(ServiceActionsView&&) = delete;

    [[nodiscard]] const Platform::ServiceActionCapabilities& capabilities() const noexcept
    {
        return m_Capabilities;
    }

    /// Whether the platform has any action: false hides the bar and the menu (a platform or service
    /// manager with no actions).
    [[nodiscard]] bool supported() const noexcept;

    /// Asks to confirm @p request, or runs it straight away when it needs no confirm. Ignored while
    /// another action runs.
    void request(ServiceActionRequest request);

    /// Takes in a finished action's result, without waiting. True on the frame one finished, so the
    /// caller can have the list re-read.
    [[nodiscard]] bool takeFinished();

    /// How often the progress line has been built (#4382): once per run(), not once per frame.
    [[nodiscard]] std::size_t progressTextBuildsForTesting() const noexcept
    {
        return m_ProgressTextBuilds;
    }

    [[nodiscard]] bool busy() const noexcept
    {
        return m_Worker.busy();
    }

    /// Asks a running action to stop waiting for the service (#1591): its result arrives at the
    /// platform's next poll, as cancelled. A request already sent to the service manager stands. Does
    /// nothing when no action runs.
    void cancel() noexcept;

    /// Counts the result line down by @p deltaSeconds.
    void tick(float deltaSeconds) noexcept;

    /// The bar above the table: the buttons for @p selected (null: none selected; all disabled).
    void renderActionBar(const Platform::ServiceInfo* selected);
    /// The row's right-click menu; call right after the row's item.
    void renderContextMenu(const Platform::ServiceInfo& service);
    /// The progress or result line, when there is one, with "Restart as administrator..." beside a refusal
    /// for want of an administrator's rights, where TaskSmack can restart elevated (#3669).
    void renderResultLine();
    /// The confirm dialog while one is pending; call every frame outside the table.
    void renderConfirmation();

    [[nodiscard]] bool confirmRequested() const noexcept
    {
        return m_ShowConfirm;
    }
    [[nodiscard]] const std::optional<ServiceActionRequest>& pendingConfirm() const noexcept
    {
        return m_Confirm;
    }
    [[nodiscard]] const ServiceActionMessage& lastResult() const noexcept
    {
        return m_Result;
    }

  private:
    void run(ServiceActionRequest request);
    /// The Start / Stop / Restart items or buttons and the start-type choices, for @p service.
    void renderStartTypeItems(const Platform::ServiceInfo& service);

    std::shared_ptr<Platform::IServiceActions> m_Actions;
    Platform::ServiceActionCapabilities m_Capabilities;
    std::optional<ServiceActionRequest> m_Confirm;
    bool m_ShowConfirm = false;
    std::string m_ConfirmTitle;
    std::string m_ConfirmQuestion;
    /// The running action; a new stop token per action.
    BackgroundTask<Platform::ServiceActionResult> m_Worker{Platform::SERVICE_ACTION_THREAD_NAME, &Platform::ServiceActionResult::failed};
    ServiceActionRequest m_Running;
    std::string m_ProgressText; // the progress line of m_Running, built when it starts (#4382)
    std::size_t m_ProgressTextBuilds = 0;
    ServiceActionMessage m_Result;
    float m_ResultSecondsLeft = 0.0F;
};

} // namespace App
