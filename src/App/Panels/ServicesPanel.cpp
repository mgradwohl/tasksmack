#include "ServicesPanel.h"

#include "App/ActiveTabChangedEvent.h"
#include "App/MainTabId.h"
#include "App/Panel.h"
#include "App/PanelPlatforms.h"
#include "App/Panels/ProcessIconView.h"
#include "App/Panels/SamplingGate.h"
#include "App/Panels/ServiceActionsView.h"
#include "App/Panels/ServicesView.h"
#include "App/SyntheticScenario.h"
#include "Core/ApplicationEvents.h"
#include "Core/Event.h"
#include "Domain/BackgroundSampler.h"
#include "Domain/SamplingConfig.h"
#include "Domain/ServiceModel.h"
#include "Platform/NativeId.h"
#include "Platform/ThreadName.h"

#include <imgui.h>

#include <chrono>
#include <functional>
#include <memory>
#include <string>
#include <utility>

namespace App
{

ServicesPanel::ServicesPanel() : Panel("Services")
{}

ServicesPanel::ServicesPanel(std::function<ServicesPanelPlatform()> makePlatform)
    : Panel("Services"), m_MakePlatform(std::move(makePlatform))
{}

ServicesPanel::~ServicesPanel()
{
    // The sampler stops before the model it samples goes away (it holds only a weak_ptr anyway).
    m_Sampler.reset();
}

void ServicesPanel::onAttach()
{
    // The composition root's one probe creation for this panel; sampling waits for the tab to show.
    // An injected factory (tests, #1721) replaces the platform's.
    ServicesPanelPlatform platform = m_MakePlatform ? m_MakePlatform() : makeServicesPanelPlatform(Synthetic::activeScenario());
    m_Model = std::make_shared<Domain::ServiceModel>(std::move(platform.probe));
    m_Gate = std::make_shared<SamplingGate>(m_Model);
    m_Actions = std::make_unique<ServiceActionsView>(std::move(platform.actions));
}

void ServicesPanel::onDetach()
{
    // An action still running is cancelled first, so the wait below is one platform poll (#1591), not
    // the service's full stop or restart. The request already sent to the service manager stands.
    if (m_Actions)
    {
        m_Actions->cancel();
    }
    m_Actions.reset();
    m_Sampler.reset(); // joins the sampler thread: the one place it is waited for
    m_Gate.reset();
    m_TabShown = false;
    m_BackgroundDemand = false;
    m_Publication.reset();
    m_Model.reset();
    // The table's rows index the old model's services and are keyed on its versions; a new model counts from 1 again,
    // so its first list would match them by number and be read through the old indices (#4417). The rows start over;
    // the user's sort and filter stay, since the table keeps its sort indicator and reads the sort only when it changes.
    ServicesViewState fresh;
    fresh.filter = std::move(m_ViewState.filter);
    fresh.sortColumn = m_ViewState.sortColumn;
    fresh.ascending = m_ViewState.ascending;
    m_ViewState = std::move(fresh);
}

void ServicesPanel::onEvent(Core::Event& event)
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
            const bool shown = e.tab() == MainTab::Services;
            const bool showing = shown && !m_TabShown;
            m_TabShown = shown;
            updateSampling(showing); // current as soon as the tab shows again
            return false;
        });
    // Process Details' Services section asked to see a service (#1886): select it and bring it into view.
    dispatcher.dispatch<Core::ShowServiceEvent>(
        [this](Core::ShowServiceEvent& e)
        {
            m_ViewState.selectedName = e.name();
            m_ViewState.selectedNativeId = Platform::NativeId::None; // by name alone
            m_ViewState.scrollToSelected = true;
            return false;
        });
}

void ServicesPanel::setBackgroundDemand(bool wanted)
{
    if (wanted == m_BackgroundDemand)
    {
        return;
    }
    m_BackgroundDemand = wanted;
    updateSampling(false);
}

void ServicesPanel::updateSampling(bool refreshNow)
{
    if (!m_Gate || !m_Model->capabilities().canEnumerate)
    {
        return;
    }
    const bool wanted = m_TabShown || m_BackgroundDemand;
    const bool opening = wanted && !m_Gate->isOpen();
    // Closing the gate returns at once; a sample in progress finishes on the sampler thread.
    m_Gate->setOpen(wanted);
    if (!wanted)
    {
        return;
    }
    if (m_Sampler)
    {
        if (opening || refreshNow)
        {
            m_Sampler->requestRefresh();
        }
        return;
    }
    // The first sample runs straight away, so the list is current as soon as the tab first shows.
    Domain::SamplerConfig config;
    config.interval = std::chrono::milliseconds(Domain::Sampling::SERVICES_REFRESH_MS);
    config.threadName = std::string(Platform::SERVICE_SAMPLER_THREAD_NAME);
    m_Sampler = std::make_unique<Domain::BackgroundSampler>(config);
    m_Sampler->addSamplable(m_Gate, "services");
    m_Sampler->start();
}

void ServicesPanel::renderContent()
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
    m_Actions->tick(ImGui::GetIO().DeltaTime);
    if (m_Actions->takeFinished())
    {
        // The action changed a state or a start type: re-read now, configuration included.
        m_Model->requestConfigReread();
        if (m_Sampler)
        {
            m_Sampler->requestRefresh();
        }
    }
    if (m_Icons != nullptr)
    {
        m_Icons->beginFrame(); // The icons' size follows this tab's font
    }
    static_cast<void>(renderServicesView(m_Publication.get(), m_Model->capabilities(), m_ViewState, m_Actions.get(), m_Icons));
    m_Actions->renderConfirmation();
}

} // namespace App
