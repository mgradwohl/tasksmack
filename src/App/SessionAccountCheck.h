#pragma once

// Whether this TaskSmack runs elevated as another account than the session's signed-in user (#3671), read
// once at startup on a worker of its own, and shared by what it changes: Settings' Start TaskSmack when I
// sign in (StartAtLoginSetting) and the Startup tab's per-user entries (StartupActionsView). In such a copy
// both leave the user's sign-in startup alone: TaskSmack never acts as another user.
//
// The UI thread asks result(), which never waits. A worker about to write asks wait(), which does, so a
// change asked for before the answer came still follows it. The read is Platform::readSessionAccount()
// (a test's function instead); one that fails is the same account, as the read itself answers when it can't tell.
// One that gives no answer within the wait limit (WAIT_LIMIT unless a test gives another) is not: the change is
// refused, saying NO_ANSWER_REASON and how to try again (#5136).
//
// Free of ImGui; tested in tests/App/test_SessionAccountCheck.cpp.

#include "Domain/Worker.h"
#include "Platform/SessionAccount.h"

#include <chrono>
#include <functional>
#include <memory>
#include <optional>
#include <string_view>

namespace App
{

class SessionAccountCheck
{
    /// known()'s passkey: only it makes a check with its answer given.
    struct KnownTag
    {};

  public:
    using ReadFn = std::function<Platform::SessionAccount()>;

    /// How long wait() waits for the read before it gives up, unless the constructor is given another limit (tests).
    static constexpr std::chrono::seconds WAIT_LIMIT{30};

    /// Why a change is refused when wait() has no answer. The caller adds how to try again where it shows this.
    static constexpr std::string_view NO_ANSWER_REASON =
        "TaskSmack couldn't tell in time which account it runs as, so nothing was changed.";

    /// Starts @p read on the check's worker (Platform::SESSION_ACCOUNT_THREAD_NAME); wait() waits @p waitLimit for it.
    explicit SessionAccountCheck(ReadFn read, std::chrono::milliseconds waitLimit = WAIT_LIMIT);
    /// known()'s: @p account is the answer.
    SessionAccountCheck(KnownTag tag, Platform::SessionAccount account);

    /// A check whose answer is @p account already: no worker, nothing read (tests).
    [[nodiscard]] static std::shared_ptr<SessionAccountCheck> known(Platform::SessionAccount account);

    ~SessionAccountCheck() = default;
    SessionAccountCheck(const SessionAccountCheck&) = delete;
    SessionAccountCheck& operator=(const SessionAccountCheck&) = delete;
    SessionAccountCheck(SessionAccountCheck&&) = delete;
    SessionAccountCheck& operator=(SessionAccountCheck&&) = delete;

    /// The answer, once the read has ended; nullopt while it runs. Never waits: the UI thread's.
    [[nodiscard]] std::optional<Platform::SessionAccount> result() const;

    /// The answer, waiting for the read up to the wait limit: a worker's, before it changes anything per-user.
    /// nullopt when there is none by then: refuse the change (NO_ANSWER_REASON). Never on the UI thread.
    [[nodiscard]] std::optional<Platform::SessionAccount> wait();

    /// Whether the read's worker still has its thread: false once the answer has been taken, for known(), and for a
    /// read that never started (#3893). For tests.
    [[nodiscard]] bool workerRunning() const noexcept;

  private:
    /// The worker's one job: the read. It carries nothing.
    struct Read
    {};
    using ReadWorker = Domain::Worker<Read, std::optional<Platform::SessionAccount>>;

    std::chrono::milliseconds m_WaitLimit{WAIT_LIMIT}; ///< How long wait() waits for the read
    std::optional<Platform::SessionAccount> m_Known;   ///< The answer when there's no worker: known()'s, or a read that couldn't start
    std::unique_ptr<ReadWorker> m_Worker;              ///< Null when m_Known has the answer
};

} // namespace App
