/// @file test_GraphicsRecoveryOnDisplay.cpp
/// @brief A GPU reset reported to a real Core::Application with the real UI layers (#4355): UI::UILayer, App::TitleBarLayer and
/// App::AboutLayer lose their context, get a new one and draw on it. Only the report is made up, since no test can reset the GPU (#3484).
///
/// Needs a display with a GL 3.3 core context (Xvfb in Linux CI, where TASKSMACK_REQUIRE_DISPLAY=1
/// turns a missing one into a failure); skipped elsewhere, like UiLayersOnDisplayTest.

#include "App/AboutLayer.h"
#include "App/TitleBarLayer.h"
#include "Core/Application.h"
#include "Core/ApplicationEvents.h"
#include "Core/GraphicsReset.h"
#include "Core/HeadlessVideoDriverTestUtils.h"
#include "Core/Window.h"
#include "LogWarningGuard.h"
#include "ScratchConfigDir.h"
#include "UI/Theme.h"
#include "UI/UILayer.h"

#include <SDL3/SDL_events.h>
#include <SDL3/SDL_video.h>
#include <glad/gl.h>
#include <gtest/gtest.h>
#include <imgui.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <vector>

// In namespace Core, as Application.h's friend declaration names it. TaskSmackTests has its own
// (tests/Core/test_Application.cpp); this is another binary.
namespace Core
{
struct ApplicationTestAccessor
{
    static void handleGraphicsResetStatus(Application& app, const std::uint32_t status)
    {
        app.handleGraphicsResetStatus(status);
    }
    [[nodiscard]] static GraphicsRecoveryState graphicsRecoveryState(const Application& app)
    {
        return app.m_GraphicsRecovery.state();
    }
    [[nodiscard]] static bool renderFrame(Application& app)
    {
        return app.renderFrame(0.016F, false);
    }
};
} // namespace Core

namespace
{

using Accessor = Core::ApplicationTestAccessor;

/// What the last frame drew, read from ImGui's draw data, which is kept until the next frame.
struct DrawnFrame
{
    int vertices = 0;
    int texturedCommands = 0;               ///< Draw commands, each of which samples a texture
    std::vector<ImTextureID> imageTextures; ///< The different textures drawn that aren't ImGui's own (the font atlas): the icons
    bool allTexturesExist = true;           ///< In the current context
};

/// One frame, as the loop draws one, and what it drew. Nothing here depends on how long it takes.
DrawnFrame drawFrame(Core::Application& app)
{
    SDL_PumpEvents(); // the window stays responsive; the events are left in the queue
    EXPECT_TRUE(Accessor::renderFrame(app));

    DrawnFrame frame;
    const ImDrawData* drawData = ImGui::GetDrawData();
    if (drawData == nullptr)
    {
        ADD_FAILURE() << "the frame left no draw data";
        return frame;
    }
    std::vector<ImTextureID> imguiTextures;
    for (const ImTextureData* texture : ImGui::GetPlatformIO().Textures)
    {
        imguiTextures.push_back(texture->GetTexID());
    }
    frame.vertices = drawData->TotalVtxCount;
    for (const ImDrawList* list : drawData->CmdLists)
    {
        for (const ImDrawCmd& command : list->CmdBuffer)
        {
            if (command.UserCallback != nullptr || command.ElemCount == 0)
            {
                continue;
            }
            const ImTextureID texture = command.GetTexID();
            ++frame.texturedCommands;
            frame.allTexturesExist = frame.allTexturesExist && glIsTexture(static_cast<GLuint>(texture)) == GL_TRUE;
            if (!std::ranges::contains(imguiTextures, texture) && !std::ranges::contains(frame.imageTextures, texture))
            {
                frame.imageTextures.push_back(texture);
            }
        }
    }
    return frame;
}

/// Frames until one draws @p images icons, or a limit no working build reaches: the About dialog's
/// first frames measure it, and a font rebuild takes one.
DrawnFrame drawUntilImages(Core::Application& app, const std::size_t images)
{
    constexpr int MAX_FRAMES = 200;
    DrawnFrame frame;
    for (int i = 0; i < MAX_FRAMES; ++i)
    {
        frame = drawFrame(app);
        if (frame.imageTextures.size() == images)
        {
            break;
        }
    }
    return frame;
}

/// The GPU reset a driver would report: seen once, over on the next check.
void reportReset(Core::Application& app)
{
    TestSupport::expectLogWarning("GPU reset reported");
    TestSupport::expectLogWarning("Replacing the OpenGL context after GPU reset");
    Accessor::handleGraphicsResetStatus(app, Core::GL_RESET_STATUS_GUILTY);
    EXPECT_FALSE(Accessor::renderFrame(app)) << "no frame may draw on a lost context";
    Accessor::handleGraphicsResetStatus(app, Core::GL_RESET_STATUS_NO_ERROR);
}

class GraphicsRecoveryOnDisplayTest : public TestSupport::ScratchConfigDirTest
{
  protected:
    void SetUp() override
    {
        ScratchConfigDirTest::SetUp();
        m_InterfaceScale = UI::Theme::get().interfaceScalePercent();
        if (!TestSupport::hasGLDisplay())
        {
            GTEST_SKIP() << "No display available (headless environment)";
        }
    }

    void TearDown() override
    {
        UI::Theme::get().setInterfaceScalePercent(m_InterfaceScale);
        ScratchConfigDirTest::TearDown();
    }

  private:
    int m_InterfaceScale = 0;
};

TEST_F(GraphicsRecoveryOnDisplayTest, TheUiLayerDrawsItsFramesOnTheNewContext)
{
    Core::ApplicationSpecification spec;
    spec.Name = "GraphicsRecoveryUiLayerTest";
    spec.VSync = false;
    try
    {
        Core::Application app(spec);
        app.pushLayer<UI::UILayer>();
        app.pushLayer<App::TitleBarLayer>();
        ASSERT_GT(drawFrame(app).vertices, 0);

        // Twice: the second starts from what the first one rebuilt.
        for (int reset = 1; reset <= 2; ++reset)
        {
            SCOPED_TRACE(reset);
            const auto* const before = app.getWindow().getGLContext();
            reportReset(app);
            ASSERT_EQ(Accessor::graphicsRecoveryState(app), Core::GraphicsRecoveryState::Rendering);
            EXPECT_NE(app.getWindow().getGLContext(), before);

            const DrawnFrame after = drawFrame(app);
            EXPECT_GT(after.vertices, 0);
            EXPECT_GT(after.texturedCommands, 0);
            EXPECT_TRUE(after.allTexturesExist) << "a texture of the lost context was drawn with";
            EXPECT_EQ(glGetError(), static_cast<GLenum>(GL_NO_ERROR));
        }
        app.detachAllLayers();
    }
    catch (const std::exception& e)
    {
        FAIL() << "Application failed after the display probe passed: " << e.what();
    }
}

// Neither layer reads its icon's file again for a reset, which would be file I/O on the UI thread: they
// draw without it, never with the lost context's texture. The title bar's comes back with the next size.
TEST_F(GraphicsRecoveryOnDisplayTest, TheIconsAreDroppedAndTheTitleBarsComesBackAtItsNextSize)
{
    Core::ApplicationSpecification spec;
    spec.Name = "GraphicsRecoveryIconsTest";
    spec.VSync = false;
    try
    {
        Core::Application app(spec);
        app.pushLayer<UI::UILayer>();
        app.pushLayer<App::TitleBarLayer>();
        app.pushLayer<App::AboutLayer>();
        Core::OpenAboutEvent open;
        app.raiseEvent(open);
        ASSERT_EQ(drawUntilImages(app, 2).imageTextures.size(), 2U) << "the title bar's icon and About's";

        reportReset(app);
        ASSERT_EQ(Accessor::graphicsRecoveryState(app), Core::GraphicsRecoveryState::Rendering);
        const DrawnFrame after = drawFrame(app);
        EXPECT_GT(after.vertices, 0);
        EXPECT_TRUE(after.imageTextures.empty()) << "an icon was drawn with the lost context's texture";
        EXPECT_TRUE(after.allTexturesExist);

        // Interface scale 100 % or 200 %, whichever is further from the display's: the bar's icon is drawn at another size.
        UI::Theme& theme = UI::Theme::get();
        theme.setInterfaceScalePercent(theme.measuredDisplayScale() < 1.5F ? 200 : 100);
        const DrawnFrame rescaled = drawUntilImages(app, 1);
        EXPECT_EQ(rescaled.imageTextures.size(), 1U) << "the title bar's icon, loaded into the new context";
        EXPECT_TRUE(rescaled.allTexturesExist);
        EXPECT_EQ(glGetError(), static_cast<GLenum>(GL_NO_ERROR));
        app.detachAllLayers();
    }
    catch (const std::exception& e)
    {
        FAIL() << "Application failed after the display probe passed: " << e.what();
    }
}

} // namespace
