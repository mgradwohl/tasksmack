#include "App/Panel.h"
#include "Core/WindowEvents.h"

#include <gtest/gtest.h>

#include <string>
#include <utility>

namespace App
{
namespace
{

class TestPanel final : public Panel
{
  public:
    explicit TestPanel(std::string name = "TestPanel") : Panel(std::move(name))
    {}

    void renderContent() override
    {}
};

TEST(PanelTest, Name)
{
    const TestPanel panel("PanelName");
    EXPECT_EQ(panel.name(), "PanelName");
}

TEST(PanelTest, DefaultLifecycleMethodsAreNoOps)
{
    TestPanel panel;
    Core::WindowCloseEvent event;

    panel.onAttach();
    panel.onUpdate(0.016F);
    panel.onEvent(event);
    panel.onDetach();

    EXPECT_FALSE(event.isHandled());
}

} // namespace
} // namespace App
