#pragma once

// The Startup tab's actions (#801, phase 2), shaped like the Services tab's (ServiceActionsView):
// Enable / Disable in each row's context menu and in an action bar for the selected row, a confirm for
// Disable (the shared ProcessActionConfirm dialog, centred), and the result line. An action runs on a
// worker thread of its own (BackgroundTask), never on the UI or the sampler thread. The pure helpers make
// no ImGui calls.

#include "App/Panels/BackgroundTask.h"
#include "App/SessionAccountCheck.h"
#include "Platform/IStartupActions.h"
#include "Platform/IStartupProbe.h"
#include "Platform/ThreadName.h"

#include <cstddef>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

namespace App
{

/// One action on one entry, captured when it is asked for: the confirm and the worker act on this
/// copy, never on whatever row is selected by then.
struct StartupActionRequest
{
    bool enable = false;
    Platform::StartupEntry entry;
};

/// What the result line shows.
struct StartupActionMessage
{
    bool ok = false;
    std::string text; ///< Empty when there is nothing to show.
};

namespace StartupActionsDetail
{

/// How long a success's result line stays up, in seconds (as on the Services tab); a failure's stays (ResultLine.h, #4757).
inline constexpr float RESULT_SECONDS = 8.0F;

/// Why a per-user entry can't be changed in a TaskSmack elevated as another account (#3671): the menu, the bar,
/// and an action asked for before the account was known.
inline constexpr std::string_view OTHER_ACCOUNT_REASON =
    "This TaskSmack runs as another account, whose entry this is, not yours. Change yours from the normal TaskSmack";

/// Why an all-users entry can't be switched in such a TaskSmack where the switch is a per-user file (#3682, Linux's
/// /etc/xdg/autostart entries, switched by a copy in ~/.config/autostart): the copy would be that account's.
inline constexpr std::string_view OTHER_ACCOUNT_SWITCH_REASON =
    "This TaskSmack runs as another account: switching this entry here would write that account's copy, not yours. "
    "Change yours from the normal TaskSmack";

/// Whether switching @p entry writes the running account's own setting, not the machine's (#3671, #3682): a per-user
/// entry always, and an all-users one where its switch is a per-user file (caps.machineEntriesNeedElevation false, as
/// Linux's XDG autostart). In a TaskSmack running as another account those are that account's, and never changed.
[[nodiscard]] constexpr bool switchIsAccounts(const Platform::StartupEntry& entry, const Platform::StartupActionCapabilities& caps) noexcept
{
    return entry.scope == Platform::StartupScope::User || !caps.machineEntriesNeedElevation;
}

/// The Scope column's text for a per-user entry in a TaskSmack elevated as @p account (#3671): "admin (administrator)".
[[nodiscard]] std::string otherAccountScopeLabel(std::string_view account);

/// The line above the table in a TaskSmack elevated as @p account (#3671): whose per-user entries these are, and
/// where to change the user's own.
[[nodiscard]] std::string otherAccountNote(std::string_view account);

/// Why no action applies to @p entry at all: "" when one may, else the reason the menu and the bar
/// show ("Requires administrator" for an all-users entry when not elevated; RunOnce has no state; a
/// policy may set a packaged app's startup task).
[[nodiscard]] std::string_view blockedReason(const Platform::StartupEntry& entry, const Platform::StartupActionCapabilities& caps);

/// Whether enabling (@p enable) or disabling @p entry applies: it isn't blocked and isn't already so.
[[nodiscard]] bool isApplicable(bool enable, const Platform::StartupEntry& entry, const Platform::StartupActionCapabilities& caps);

/// Disable asks first; Enable runs straight away.
[[nodiscard]] constexpr bool needsConfirm(const StartupActionRequest& request) noexcept
{
    return !request.enable;
}

[[nodiscard]] std::string confirmTitle(const StartupActionRequest& request);
[[nodiscard]] std::string confirmQuestion(const StartupActionRequest& request);

/// "Disabling OneDrive..." while it runs.
[[nodiscard]] std::string progressText(const StartupActionRequest& request);

/// "Disabled OneDrive", or "Could not disable OneDrive: Requires administrator".
[[nodiscard]] StartupActionMessage resultMessage(const StartupActionRequest& request, const Platform::StartupActionResult& result);

} // namespace StartupActionsDetail

/// The actions' state between frames, owned by StartupPanel; drawn from StartupView. Used on the UI
/// thread only: the worker gets its own copy of the request and a shared_ptr to the actions, and hands
/// back only its result, through m_Worker.
class StartupActionsView
{
  public:
    /// @param account  Whose TaskSmack this is (#3671): in one elevated as another account the per-user entries are
    ///                 read-only, and an action on one is refused on the worker. Null: the signed-in user's.
    explicit StartupActionsView(std::shared_ptr<Platform::IStartupActions> actions, std::shared_ptr<SessionAccountCheck> account = nullptr);
    /// Waits for an action still running (one registry write).
    ~StartupActionsView();

    StartupActionsView(const StartupActionsView&) = delete;
    StartupActionsView& operator=(const StartupActionsView&) = delete;
    StartupActionsView(StartupActionsView&&) = delete;
    StartupActionsView& operator=(StartupActionsView&&) = delete;

    /// Whether the platform has the actions: false hides the bar and the menu (Linux for now).
    [[nodiscard]] bool supported() const noexcept
    {
        return m_Capabilities.canSetEnabled;
    }

    /// Asks to confirm @p request, or runs it straight away when it needs no confirm. Ignored while
    /// another action runs or a confirm is up.
    void request(StartupActionRequest request);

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

    /// Takes in the session account check's answer (#3671), once it has one. Each frame, on the UI thread.
    void pollAccount();

    /// The Scope column's text for a per-user entry: the other account's (otherAccountScopeLabel()) in a TaskSmack
    /// elevated as another account, else empty (the usual label).
    [[nodiscard]] std::string_view perUserScopeLabel() const noexcept
    {
        return m_PerUserScopeLabel;
    }

    [[nodiscard]] const Platform::StartupActionCapabilities& capabilities() const noexcept
    {
        return m_Capabilities;
    }

    /// Counts the result line down by @p deltaSeconds.
    void tick(float deltaSeconds) noexcept;

    /// The bar above the table: the buttons for @p selected (null: none selected; all disabled).
    void renderActionBar(const Platform::StartupEntry* selected);
    /// The row's right-click menu; call right after the row's item.
    void renderContextMenu(const Platform::StartupEntry& entry);
    /// The line saying whose the per-user entries are, in a TaskSmack elevated as another account (#3671).
    void renderAccountNote() const;
    /// The progress or result line, when there is one.
    void renderResultLine();
    /// The confirm dialog while one is pending; call every frame outside the table.
    void renderConfirmation();

    [[nodiscard]] bool confirmRequested() const noexcept
    {
        return m_ShowConfirm;
    }
    [[nodiscard]] const std::optional<StartupActionRequest>& pendingConfirm() const noexcept
    {
        return m_Confirm;
    }
    /// The result line's Dismiss (#4757).
    void dismissResult() noexcept;
    [[nodiscard]] const StartupActionMessage& lastResult() const noexcept
    {
        return m_Result;
    }

  private:
    void run(StartupActionRequest request);

    std::shared_ptr<Platform::IStartupActions> m_Actions;
    Platform::StartupActionCapabilities m_Capabilities;
    std::shared_ptr<SessionAccountCheck> m_Account; ///< Null: the signed-in user's TaskSmack
    bool m_AccountTaken = false;                    ///< pollAccount() has the answer
    std::string m_PerUserScopeLabel;                ///< Empty unless the per-user entries are another account's
    std::string m_AccountNote;                      ///< Likewise
    std::optional<StartupActionRequest> m_Confirm;
    bool m_ShowConfirm = false;
    std::string m_ConfirmTitle;
    std::string m_ConfirmQuestion;
    BackgroundTask<Platform::StartupActionResult> m_Worker{Platform::STARTUP_ACTION_THREAD_NAME, &Platform::StartupActionResult::failed};
    StartupActionRequest m_Running;
    std::string m_ProgressText; // the progress line of m_Running, built when it starts (#4382)
    std::size_t m_ProgressTextBuilds = 0;
    StartupActionMessage m_Result;
    float m_ResultSecondsLeft = 0.0F;
};

} // namespace App
