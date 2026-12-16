#pragma once

// The main tab selection changed (#4413). An App event, not a Core one: its payload is App's MainTab, and
// Core has no business knowing which tabs the app has. Core keeps only the type id every event needs,
// Core::EventType::ActiveTabChanged, so Core::EventDispatcher dispatches it like any other.

#include "Core/Event.h"
#include "MainTabId.h"

namespace App
{

/// Raised by the shell (and the PGO training driver) when the main tab on show changes; each panel compares
/// tab() with its own to know whether it is shown.
class ActiveTabChangedEvent : public Core::Event
{
  public:
    // EVENT_CLASS_TYPE names EventType unqualified.
    using EventType = Core::EventType;

    explicit ActiveTabChangedEvent(const MainTab tab) noexcept : m_Tab(tab)
    {}

    [[nodiscard]] MainTab tab() const noexcept
    {
        return m_Tab;
    }

    EVENT_CLASS_TYPE(ActiveTabChanged)

  private:
    MainTab m_Tab;
};

} // namespace App
