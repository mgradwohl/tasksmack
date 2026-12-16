#include "StartupPanel.h"

#include "App/ActiveTabChangedEvent.h"
#include "App/MainTabId.h"
#include "App/Panel.h"
#include "App/PanelPlatforms.h"
#include "App/Panels/ProcessIconView.h"
#include "App/Panels/SamplingGate.h"
#include "App/Panels/StartupActionsView.h"
#include "App/Panels/StartupView.h"
#include "App/SyntheticScenario.h"
#include "Core/ApplicationEvents.h"
#include "Core/Event.h"
#include "Domain/BackgroundSampler.h"
#include "Domain/SamplingConfig.h"
#include "Domain/StartupModel.h"
#include "Platform/TextEquals.h"
#include "Platform/ThreadName.h"
#ifdef _WIN32
#include "Platform/Windows/OrdinalCase.h"
#else
#include "Platform/AsciiCase.h"
#endif

#include <imgui.h>

#include <chrono>
#include <functional>
#include <memory>
#include <string>
#include <utility>

namespace App
{

StartupPanel::StartupPanel() : Panel("Startup")
{}

StartupPanel::StartupPanel(std::function<StartupPanelPlatform()> makePlatform) : Panel("Startup"), m_MakePlatform(std::move(makePlatform))
{}

StartupPanel::~StartupPanel()
{
    // The sampler stops before the model it samples goes away (it holds only a weak_ptr anyway).
    m_Sampler.reset();
}

void StartupPanel::onAttach()
{
    // The composition root's one probe creation for this panel; sampling waits for the tab to show.
    // An injected factory (tests, #1721) replaces the platform's.
    StartupPanelPlatform platform = m_MakePlatform ? m_MakePlatform() : makeStartupPanelPlatform(Synthetic::activeScenario());
    // A startup entry's program path against the measured processes': Windows compares paths ordinal-ignore-case
    // (#4309); Linux has no sign-in measurement, so what it passes is never used.
#ifdef _WIN32
    constexpr Platform::TextEquals PATHS_EQUAL = &Platform::Windows::equalsOrdinalIgnoreCase;
#else
    constexpr Platform::TextEquals PATHS_EQUAL = &Platform::equalsIgnoreCase;
#endif
    m_Model = std::make_shared<Domain::StartupModel>(std::move(platform.probe), PATHS_EQUAL);
    m_Gate = std::make_shared<SamplingGate>(m_Model);
    m_Actions = std::make_unique<StartupActionsView>(std::move(platform.actions), std::move(platform.account));
}

void StartupPanel::onDetach()
{
    m_Actions.reset(); // waits for an action still running (one registry write)
    m_Sampler.reset(); // joins the sampler thread: the one place it is waited for
    m_Gate.reset();
    m_Publication.reset();
    m_Model.reset();
    // The rows are keyed on the old model's versions, and a new model counts from 1 again (#4417): they start over. The
    // user's sort, filter and "Show Windows tasks" stay, since the table keeps its sort indicator and reads the sort
    // only when it changes.
    StartupViewState fresh;
    fresh.filter = std::move(m_ViewState.filter);
    fresh.sortColumn = m_ViewState.sortColumn;
    fresh.ascending = m_ViewState.ascending;
    fresh.showOsComponents = m_ViewState.showOsComponents;
    m_ViewState = std::move(fresh);
}

void StartupPanel::onEvent(Core::Event& event)
{
    Core::EventDispatcher dispatcher(event);
    // The app is exiting (#4590): every sampler is told to stop now, before any panel's onDetach() joins one, so
    // they wind down together. Not handled: every panel hears it.
    dispatcher.dispatch<Core::AppExitingEvent>(
        [this](Core::AppExitingEvent& /*e*/)
        {
            if (m_Sampler)
            {
                m_Sampler->requestStop();
            }
            return false;
        });
    dispatcher.dispatch<ActiveTabChangedEvent>(
        [this](ActiveTabChangedEvent& e)
        {
            setActive(e.tab() == MainTab::Startup);
            return false;
        });
}

void StartupPanel::setActive(bool active)
{
    if (!m_Gate || !m_Model->capabilities().canEnumerate)
    {
        return;
    }
    // Closing the gate returns at once; a sample in progress finishes on the sampler thread.
    m_Gate->setOpen(active);
    if (!active)
    {
        return;
    }
    if (m_Sampler)
    {
        m_Sampler->requestRefresh(); // current as soon as the tab shows again
        return;
    }
    // The first sample runs straight away, so the list is current as soon as the tab first shows.
    Domain::SamplerConfig config;
    config.interval = std::chrono::milliseconds(Domain::Sampling::STARTUP_REFRESH_MS);
    config.threadName = std::string(Platform::STARTUP_SAMPLER_THREAD_NAME);
    m_Sampler = std::make_unique<Domain::BackgroundSampler>(config);
    m_Sampler->addSamplable(m_Gate, "startup");
    m_Sampler->start();
}

void StartupPanel::renderContent()
{
    if (!m_Model)
    {
        return;
    }
    // A new generation is adopted by pointer; the table caches its rows against its version.
    if (!m_Publication || m_Publication->version != m_Model->version())
    {
        m_Publication = m_Model->publication();
    }
    m_Actions->pollAccount(); // whose per-user entries these are (#3671), once the check answers
    m_Actions->tick(ImGui::GetIO().DeltaTime);
    if (m_Actions->takeFinished() && m_Sampler)
    {
        // The action changed an entry's state: re-read now, so its Enabled column updates.
        m_Sampler->requestRefresh();
    }
    if (m_Icons != nullptr)
    {
        m_Icons->beginFrame(); // The icons' size follows this tab's font
    }
    static_cast<void>(renderStartupView(m_Publication.get(), m_Model->capabilities(), m_ViewState, m_Actions.get(), m_Icons));
    m_Actions->renderConfirmation();
}

} // namespace App
