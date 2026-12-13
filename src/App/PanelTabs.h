#pragma once

#include "Core/Event.h"
#include "MainTabId.h"
#include "Panel.h"

#include <spdlog/spdlog.h>

#include <chrono>
#include <cstddef>
#include <exception>
#include <functional>
#include <initializer_list>
#include <ranges>
#include <span>
#include <stdexcept>
#include <string_view>
#include <vector>

namespace App
{

/// Registry owns tab ids and label-provider callables, but not panels.
/// Panels and objects referenced by provider captures must outlive the registry.
/// Providers return null-terminated display labels valid until the caller consumes them.
/// Registration order defines tab/attach/update/event order; detach runs in reverse.
class PanelTabs
{
  public:
    struct Tab
    {
        std::reference_wrapper<Panel> panel;
        MainTab id; ///< which tab: what ActiveTabChangedEvent carries when it is selected
        std::function<const char*()> label;
        /// The label's visible text, unescaped (no icon, no "###" ID): what TASKSMACK_TAB matches by
        /// name (#1559). Optional; a tab without it is matched by its id only.
        std::function<std::string_view()> text = nullptr;
    };

    PanelTabs(std::initializer_list<Tab> tabs) : m_Tabs(tabs)
    {
        if (m_Tabs.empty())
        {
            throw std::invalid_argument("PanelTabs requires at least one tab");
        }
    }

    [[nodiscard]] std::span<const Tab> tabs() const
    {
        return m_Tabs;
    }

    [[nodiscard]] const Tab& activeTab() const
    {
        return m_Tabs.at(m_ActiveIndex);
    }

    void select(std::size_t index)
    {
        // Validate before changing selection so an invalid index preserves the active tab.
        if (index >= m_Tabs.size())
        {
            throw std::out_of_range("PanelTabs selection is out of range");
        }
        m_ActiveIndex = index;
    }

    void onAttach()
    {
        for (const auto& tab : m_Tabs)
        {
            tab.panel.get().onAttach();
        }
    }

    void onDetach()
    {
        // Each panel separately: one that throws must not stop the others stopping their samplers,
        // nor ShellLayer reaching its config save after this (#1124).
        for (const auto& tab : m_Tabs | std::views::reverse)
        {
            // Looked up here, not in the handlers: clang 23 miscompiles a catch with a branch in it for Windows ARM64,
            // where the report got a bad pointer and the loop went on at a bad address (#5047).
            const std::string_view name = mainTabName(tab.id);
            try
            {
                const auto stopping = std::chrono::steady_clock::now();
                tab.panel.get().onDetach();
                // A panel slow to stop is named (#4590): ShellLayer's line gives only the total, and a long exit
                // could be a sampler mid-sample or a worker that isn't one.
                if (const auto took = std::chrono::steady_clock::now() - stopping; took >= SLOW_PANEL_STOP)
                {
                    spdlog::info(
                        "Exit: the {} panel stopped in {} ms", name, std::chrono::duration_cast<std::chrono::milliseconds>(took).count());
                }
            }
            catch (const std::exception& e)
            {
                logDetachFailure(name, e.what());
            }
            catch (...)
            {
                logDetachFailure(name, "unknown exception");
            }
        }
    }

    void onUpdate(float deltaTime)
    {
        for (const auto& tab : m_Tabs)
        {
            tab.panel.get().onUpdate(deltaTime);
        }
    }

    void onEvent(Core::Event& event)
    {
        for (const auto& tab : m_Tabs)
        {
            tab.panel.get().onEvent(event);
        }
    }

    void renderContent() const
    {
        activeTab().panel.get().renderContent();
    }

  private:
    /// Best-effort report of a panel throwing while detaching. Formatting can itself throw (e.g.
    /// out of memory), and that must not interrupt the teardown either (as guardLayerCall does).
    /// How long a panel's onDetach() may take before the exit log names it (#4590).
    static constexpr std::chrono::milliseconds SLOW_PANEL_STOP{100};

    static void logDetachFailure(const std::string_view panel, const char* what) noexcept
    {
        try
        {
            spdlog::error("Panel '{}' threw while detaching: {}", panel, what);
        }
        catch (...) // NOLINT(bugprone-empty-catch) - logging is best effort and must not throw
        {}
    }

    std::vector<Tab> m_Tabs;
    std::size_t m_ActiveIndex = 0;
};

} // namespace App
