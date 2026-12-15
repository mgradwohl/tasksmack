#include "App/DemoLayer.h"

#include "App/DemoOverride.h"
#include "App/RenderMetricsOverride.h"
#include "App/ScreenshotOverride.h"
#include "App/SelectOverride.h"
#include "App/ShellLayer.h"
#include "App/ThemeChange.h"
#include "App/UserConfig.h"
#include "Core/AnimationRequest.h"
#include "Core/Application.h"
#include "Core/ApplicationEvents.h"
#include "Core/Layer.h"
#include "Core/Utf8Path.h"
#include "UI/RenderMetrics.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <filesystem>
#include <optional>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace App
{

namespace
{

/// Makes one step's request through the path the UI or a startup hook takes (DemoLayer.h).
class Issue
{
  public:
    Issue(ShellLayer& shell, const DemoOverride::Step& step, const std::optional<std::filesystem::path>& metricsCsv) noexcept
        : m_Shell(&shell), m_Step(&step), m_MetricsCsv(&metricsCsv)
    {}

    void operator()(const DemoOverride::TabAction& action) const
    {
        // As TASKSMACK_TAB: by the tab's registered id or visible text, or an alias; asked for until
        // ImGui shows it selected.
        if (!m_Shell->requestMainTab(action.name))
        {
            spdlog::warn("{}: {}: '{}' names no tab; skipped", DemoOverride::ENV_VAR, DemoOverride::describe(*m_Step), action.name);
        }
    }

    void operator()(const DemoOverride::SelectAction& action) const
    {
        // As TASKSMACK_SELECT_PID/_NAME: the first snapshot that holds the process selects it as a
        // click does. The main tab stays; details= brings Process Details forward.
        m_Shell->requestSelection(action.target);
    }

    void operator()(const DemoOverride::DetailsAction& action) const
    {
        // The event the row menu's Details raises selects the Process Details tab (ShellLayer::onEvent), and
        // carries its own tab as TASKSMACK_DETAILS_TAB asks for one (#4603).
        Core::ShowProcessDetailsEvent event(action.tab);
        Core::Application::get().raiseEvent(event);
    }

    void operator()(const DemoOverride::MachineAction& action) const
    {
        // The machine tab as TASKSMACK_TAB=machine asks for it (its alias always resolves: the tab is
        // always registered), and its sub-tab as TASKSMACK_MACHINE_TAB asks for one (#2869).
        if (!m_Shell->requestMainTab("machine"))
        {
            spdlog::warn("{}: {}: the machine tab is not registered; skipped", DemoOverride::ENV_VAR, DemoOverride::describe(*m_Step));
            return;
        }
        m_Shell->requestMachineTab(action.tab);
    }

    void operator()(const DemoOverride::OpenAction& action) const
    {
        // The events the title bar's buttons, F1, F2, F3 and Settings raise (#172, #5170).
        switch (action.dialog)
        {
        case SelectOverride::StartupDialog::Help:
        {
            Core::OpenHelpEvent event;
            Core::Application::get().raiseEvent(event);
            break;
        }
        case SelectOverride::StartupDialog::About:
        {
            Core::OpenAboutEvent event;
            Core::Application::get().raiseEvent(event);
            break;
        }
        case SelectOverride::StartupDialog::Settings:
        {
            Core::OpenSettingsEvent event;
            Core::Application::get().raiseEvent(event);
            break;
        }
        case SelectOverride::StartupDialog::Alerts:
        {
            Core::OpenAlertsEvent event; // #5170
            Core::Application::get().raiseEvent(event);
            break;
        }
        }
    }

    void operator()(const DemoOverride::CloseDialogAction& /*action*/) const
    {
        Core::CloseDialogEvent event;
        Core::Application::get().raiseEvent(event);
    }

    void operator()(const DemoOverride::ThemeAction& action) const
    {
        // As Settings' Apply: saved with the settings (on the settings worker, #2916), applied at the next
        // frame boundary.
        if (!changeTheme(action.id))
        {
            spdlog::warn("{}: {}: '{}' is not a loaded theme; skipped", DemoOverride::ENV_VAR, DemoOverride::describe(*m_Step), action.id);
            return;
        }
        UserConfig::get().saveInBackground();
    }

    void operator()(const DemoOverride::SectionAction& action) const
    {
        m_Shell->requestDetailsSection(action.section);
    }

    void operator()(const DemoOverride::MetricsAction& action) const
    {
        using RenderMetricsOverride::MetricsRequest;
        switch (action.request)
        {
        case MetricsRequest::On:
        case MetricsRequest::Off:
            // As Ctrl+Shift+M: the shell's flag the overlay and the status bar's FPS readout follow.
            m_Shell->requestRenderMetrics(action.request == MetricsRequest::On);
            break;
        case MetricsRequest::Export:
            exportMetrics();
            break;
        }
    }

  private:
    /// The overlay's Copy CSV, to a file: the last completed frame's rows, byte for byte what the clipboard
    /// gets. Written here, on the UI thread, once per step: a test hook's one small write, taken knowingly
    /// where the UI thread otherwise never touches a file (#2731); the exit write sits with the config save.
    void exportMetrics() const
    {
        if (!m_MetricsCsv->has_value())
        {
            spdlog::warn("{}: {}: no file to write; set {}=<csv path>, or {} for a file beside the screenshot; skipped",
                         DemoOverride::ENV_VAR,
                         DemoOverride::describe(*m_Step),
                         RenderMetricsOverride::ENV_VAR,
                         ScreenshotOverride::ENV_VAR);
            return;
        }
        const UI::RenderMetrics& metrics = UI::RenderMetrics::get();
        const std::string csv = metrics.toCsv();
        const std::filesystem::path& file = **m_MetricsCsv;
        if (const auto written = RenderMetricsOverride::writeCsv(file, csv); !written.has_value())
        {
            spdlog::error("{}: {}: {}", DemoOverride::ENV_VAR, DemoOverride::describe(*m_Step), written.error());
            return;
        }
        spdlog::info("{}: {}: Render Metrics CSV written: {} ({} rows)",
                     DemoOverride::ENV_VAR,
                     DemoOverride::describe(*m_Step),
                     Core::pathToUtf8(file),
                     RenderMetricsOverride::csvRowCount(csv));
        if (!metrics.enabled())
        {
            spdlog::warn("{}: {}: the overlay is off, so the CSV has its header only; a metrics=on step before it records the charts",
                         DemoOverride::ENV_VAR,
                         DemoOverride::describe(*m_Step));
        }
    }

    ShellLayer* m_Shell;
    const DemoOverride::Step* m_Step;
    const std::optional<std::filesystem::path>* m_MetricsCsv; ///< The layer's; never null
};

} // namespace

DemoLayer::DemoLayer(std::vector<DemoOverride::Step> steps, ShellLayer& shell, std::optional<std::filesystem::path> metricsCsv)
    : Core::Layer("DemoLayer"), m_Steps(std::move(steps)), m_Shell(&shell), m_MetricsCsv(std::move(metricsCsv))
{}

void DemoLayer::onUpdate(float /*deltaTime*/)
{
    if (!m_Started)
    {
        return;
    }
    // The step whose time has come, before any layer renders, so this frame shows it. One a frame (#3582): when a
    // slow frame leaves several due, each still gets a frame of its own, so open=help is drawn before the
    // close=dialog after it, and the next one follows on the very next frame.
    const double now = Core::Application::getTime();
    double elapsed = now - m_StartTime;
    if (m_Next < m_Steps.size() && static_cast<double>(m_Steps[m_Next].timeMs) / DemoOverride::MILLIS_PER_SECOND <= elapsed)
    {
        // A test's gate (#4008) holding the step: the clock stands still until it lets go, and a frame comes soon to ask again.
        if (m_StepGate && !m_StepGate(m_Next))
        {
            if (!m_HeldSince.has_value())
            {
                m_HeldSince = now;
            }
            Core::AnimationRequest::requestFrameWithin(GATE_POLL_SECONDS);
            return;
        }
        if (m_HeldSince.has_value())
        {
            m_StartTime += now - *m_HeldSince;
            elapsed = now - m_StartTime;
            m_HeldSince.reset();
        }
        const DemoOverride::Step& step = m_Steps[m_Next];
        spdlog::info("{}: step {} of {}: {}", DemoOverride::ENV_VAR, m_Next + 1, m_Steps.size(), DemoOverride::describe(step));
        issue(step);
        ++m_Next;
    }
    // The next step comes on time, not at the loop's slow floor (#3156), and at once when it is due already.
    if (m_Next < m_Steps.size())
    {
        const double nextStepSeconds = static_cast<double>(m_Steps[m_Next].timeMs) / DemoOverride::MILLIS_PER_SECOND;
        Core::AnimationRequest::requestFrameWithin(std::max(0.0, nextStepSeconds - elapsed));
    }
}

void DemoLayer::onPostRender()
{
    // The settle point, read where ScreenshotLayer reads it: this frame drew with every startup
    // selection in place, and the script's clock starts now.
    if (m_Started || m_Shell->startupSelectionPending())
    {
        return;
    }
    m_Started = true;
    m_StartTime = Core::Application::getTime();
    spdlog::info("{}: startup settled; the script's {} step(s) count from now", DemoOverride::ENV_VAR, m_Steps.size());
}

void DemoLayer::issue(const DemoOverride::Step& step) const
{
    std::visit(Issue(*m_Shell, step, m_MetricsCsv), step.action);
}

} // namespace App
