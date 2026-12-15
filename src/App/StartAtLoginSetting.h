#pragma once

// Settings' "Start TaskSmack when I sign in" (#3093, part 2), run: the decisions are Domain::StartAtLogin's,
// the reads and writes Platform::IStartAtLogin's (the HKCU Run key on Windows, an XDG autostart entry on Linux); this owns the worker they
// run on and the last status it read, and is driven from the UI thread (SettingsLayer). Nothing touches the
// registry on the UI thread (#2731): refresh() reads on the worker, setEnabled() writes or deletes there and
// reads the entry back, and poll() takes the status in.
//
// The entry is the setting. Where an install can remove it (Windows' Run value, #3276), config.toml also
// remembers that the user turned it on (SettingsLayer keeps that), and the startup check, startupCheck(), writes
// a missing one back after an install (Domain::StartAtLogin::startupAction()). Without a sign-in entry (a
// synthetic or test-hook run) nothing is offered, read or written.
//
// In a TaskSmack elevated as another account than the session's signed-in user (#3671, SessionAccountCheck)
// the entry is that account's, so nothing is read or written: every read and change ends as
// Domain::StartAtLogin::otherAccount(), the startup check too, which then neither takes the uninstaller's mark
// nor writes anything back. The worker asks the check before it touches the entry; when the check gives no answer
// in time, the entry is left alone the same way and the status is Failed, saying to open Settings
// again (#5136). A startup check refused like that isn't done: it runs again once the check has an answer, or when
// Settings is opened.
//
// Free of ImGui; tested in tests/App/test_StartAtLoginSetting.cpp with a fake entry.

#include "App/Panels/BackgroundTask.h"
#include "App/SessionAccountCheck.h"
#include "Domain/StartAtLogin.h"
#include "Platform/IStartAtLogin.h"

#include <memory>
#include <optional>
#include <string>

namespace App
{

/// This build, as config.toml's [windows] start_at_sign_in_seen_by records it (#3276): the version and the
/// commit, so an install of another build tells apart from a run of the same one.
[[nodiscard]] std::string buildIdentity();

class StartAtLoginSetting
{
  public:
    /// @param entry    The sign-in entry (Platform::makeStartAtLogin()), or null: nothing is offered.
    /// @param account  Whose TaskSmack this is (#3671), asked on the worker before the entry is touched; null: the
    ///                 signed-in user's, always.
    explicit StartAtLoginSetting(std::shared_ptr<Platform::IStartAtLogin> entry = nullptr,
                                 std::shared_ptr<SessionAccountCheck> account = nullptr);

    /// Whether the setting is offered here: there is a sign-in entry to read and write.
    [[nodiscard]] bool offered() const noexcept
    {
        return m_Entry != nullptr;
    }

    /// Whether a missing entry the user turned on is written back after an install (#3276):
    /// IStartAtLogin::restoresMissingEntry(), false when not offered.
    [[nodiscard]] bool restoresMissingEntry() const noexcept
    {
        return m_Entry != nullptr && m_Entry->restoresMissingEntry();
    }

    /// Whether a read or a change is running, or one waits to start.
    [[nodiscard]] bool busy() const noexcept
    {
        return m_Worker.busy() || m_Pending.has_value();
    }

    /// Whether a change (on, off, Repair) runs or waits: not just a read.
    [[nodiscard]] bool changing() const noexcept
    {
        return (m_Worker.busy() && m_Changing) || m_Pending.has_value();
    }

    /// The last status read; State::Unknown before the first read ends.
    [[nodiscard]] const Domain::StartAtLogin::Status& status() const noexcept
    {
        return m_Status;
    }

    /// Reads the entry again, on the worker (Settings opening); runs the startup check again instead when that had no
    /// answer on whose entry it is (#5136). Ignored while busy() or when not offered.
    void refresh();

    /// At startup (#3276), on the worker: takes the uninstaller's mark (IStartAtLogin::takeUninstallMark()),
    /// reads the entry, and writes it back for this copy, then reads it again, when
    /// Domain::StartAtLogin::startupAction() says Restore for @p intended (the user turned it on), the mark,
    /// @p seenBy (the build that last saw it on) and @p thisBuild. The status says whether the mark was there
    /// (Status::uninstalled). Ignored while a read or change runs, or when not offered; a change waiting to start runs
    /// after it.
    void startupCheck(bool intended, std::string seenBy, std::string thisBuild);

    /// On: writes the entry to start this copy minimized; Off: deletes it. Either way the entry is read
    /// back after. Also Repair (on, over another copy's entry). One that comes while busy() runs after.
    void setEnabled(bool enabled);

    /// On the UI thread, each frame: takes in a finished read or change, and starts one that waited, or a startup
    /// check that had no answer on whose entry it is and now can have one (#5136).
    /// @return Whether status() changed.
    [[nodiscard]] bool poll();

    /// Tests: waits for the work running, and any that waited, taking each in.
    void waitForTesting();

  private:
    /// What startupCheck() was asked with.
    struct StartupCheck
    {
        std::string seenBy;
        std::string thisBuild;
        bool intended = false;
    };

    void start(std::optional<bool> enabled);
    /// A startup check refused for want of an answer on whose entry it is can run now: the answer has come.
    [[nodiscard]] bool startupCheckDue() const;

    std::shared_ptr<Platform::IStartAtLogin> m_Entry;
    std::shared_ptr<SessionAccountCheck> m_Account; ///< Null: the signed-in user's TaskSmack
    Domain::StartAtLogin::Status m_Status;
    std::optional<bool> m_Pending;              ///< A change asked for while busy, started once the worker is free
    std::optional<StartupCheck> m_StartupCheck; ///< The startup check, until it ends with the entry's owner known
    bool m_Changing = false;                    ///< The work running is a change, not a read
    bool m_StartupCheckRunning = false;         ///< The work running is the startup check: its status, whatever it is, ends it
    // Last: destroyed first, waiting for a read or write still running, whose job owns the entry it uses.
    BackgroundTask<Domain::StartAtLogin::Status> m_Worker;
};

} // namespace App
