#include "UILayer.h"

#include "Core/Application.h"
#include "Core/ConfigDirOverride.h"
#include "Core/ErrorCodeText.h"
#include "Core/Event.h"
#include "Core/Layer.h"
#include "Core/ResizePerfOperation.h"
#include "Core/Utf8Path.h"
#include "Core/WindowEvents.h"
#include "UI/AssetPath.h"
#include "UI/ChartWidgets.h"
#include "UI/DpiScale.h"
#include "UI/FontLoading.h"
#include "UI/ImGuiTimers.h"
#include "UI/InterfaceScale.h"
#include "UI/RenderMetrics.h"
#include "UI/Theme.h"
#include "UI/ThemeLoader.h"

#include <SDL3/SDL.h>
#include <glad/gl.h>
#include <imgui.h>
#include <imgui_freetype.h>
#include <imgui_impl_opengl3.h>
#include <imgui_impl_sdl3.h>
#include <implot.h>
#include <spdlog/spdlog.h>

#include <chrono>
#include <exception>
#include <filesystem>
#include <ratio>
#include <stdexcept>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

namespace
{
/// What SDL reports for the main window: its display scale (1.75 at 175%) and its pixel density (framebuffer
/// pixels per window unit). 1.0 and 1.0 without a window; a display scale of 0.0 if SDL fails to report it (callers
/// reject that through UI::displayScaleChanged()).
struct DisplayReport
{
    float displayScale = 1.0F;
    float pixelDensity = 1.0F;
};

DisplayReport measureDisplay()
{
    SDL_Window* window = Core::Application::get().getWindow().getHandle();
    if (window == nullptr)
    {
        return {};
    }
    return {.displayScale = SDL_GetWindowDisplayScale(window), .pixelDensity = SDL_GetWindowPixelDensity(window)};
}

/// The UI scale in window units (1.0 at 96 DPI) the fonts and style are built at: the Interface scale setting in place
/// of the display's own scale when it names one (#3376), then over the window's pixel density, which ImGui already
/// renders at (#1096). The setting replaces the display scale *before* that division, so 200% on a native Wayland
/// display at density 2 is 1.0 here and 200% on screen, not 400%.
float uiScaleFor(const DisplayReport& report, int interfaceScalePercent)
{
    const float displayScale = UI::effectiveDisplayScale(report.displayScale, interfaceScalePercent);
    const float scale = UI::windowUnitScale(displayScale, report.pixelDensity);
    spdlog::debug("UI scale {:.3f} (SDL display scale {:.3f}, Interface scale {}, pixel density {:.3f})",
                  scale,
                  report.displayScale,
                  interfaceScalePercent,
                  report.pixelDensity);
    return scale;
}

} // namespace

namespace UI
{

UILayer::UILayer() : Layer("UILayer")
{}

UILayer::~UILayer() = default;

void UILayer::onAttach()
{
    spdlog::info("Initializing ImGui");

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImPlot::CreateContext();

    // Everything past context creation can throw (font/theme file I/O below, and in principle
    // the backend Init calls), and Application::pushLayer() pops a layer whose onAttach() threw
    // without calling onDetach() on it (onDetach() assumes full initialization -- see #779). So
    // this function must be exception-safe on its own: unwind exactly what it managed to set up
    // before rethrowing, mirroring Core::Window's constructor. backendsInitialized tracks
    // whether the ImGui_Impl*_Init calls below succeeded, so the catch block only calls their
    // Shutdown counterparts when there's actually something to shut down.
    bool backendsInitialized = false;
    try
    {
        spdlog::info("ImGui FreeType backend enabled (IMGUI_ENABLE_FREETYPE)");

        ImGuiIO& imguiIO = ImGui::GetIO();
        imguiIO.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
        imguiIO.ConfigFlags |= ImGuiConfigFlags_DockingEnable;
        // ImGuiConfigFlags_ViewportsEnable (multi-viewport) is never set, so there are no platform
        // windows to style or render.

        // Disable ImGui's default INI file - we store layout state in TOML config
        imguiIO.IniFilename = nullptr;

        // Measure the display density once and give the same value to Theme (which scales the
        // ImGuiStyle by it, #936) and to the fonts, so the two cannot disagree. A failed
        // measurement (0.0) leaves Theme at 1.0 and bakes the fonts at 1.0 to match.
        // The Interface scale setting, when it names one, replaces the measurement (#3376).
        const DisplayReport report = measureDisplay();
        Theme::get().setMeasuredDisplayScale(report.displayScale); // the display's own report, for Settings' "Auto"
        m_AppliedScalePercent = Theme::get().interfaceScalePercent();
        Theme::get().setDisplayScale(uiScaleFor(report, m_AppliedScalePercent));
        const float displayScale = Theme::get().displayScale();
        m_PixelDensity = report.pixelDensity;
        // A window already minimized has no real size, so its pixel density may be wrong in a way
        // windowUnitScale() can't tell (#3150): the scale is measured again at the first frame after
        // the restore, and the fonts rebuilt if it differs.
        if (Core::Application::get().getWindow().isMinimized())
        {
            m_DisplayScaleCheck.request();
        }

        // The fonts, at Theme's Font size setting (#3375)
        // Locate assets directory once (searches build dir and FHS install paths)
        m_AssetsDir = findAssetsDir();
        const auto& assetsDir = m_AssetsDir;
        loadAllFonts(m_FontFiles, assetsDir, displayScale, m_PixelDensity);

        // Load themes from TOML files (built-ins)
        const auto themesDir = assetsDir / "themes";
        Theme::get().loadThemes(themesDir);
        spdlog::info("Loaded {} themes", Theme::get().discoveredThemes().size());

        // Optional: load user-provided themes from the same directory as config.toml (../themes)
        // They are merged over the built-ins by id (the filename stem), so a user theme overrides a built-in
        // with the same id instead of hiding all of them (#1127). The error_code overload keeps an unreadable
        // directory from throwing out of onAttach.
        const auto userThemesDir = Core::Application::get().paths().userConfigDir() / "themes";
        std::error_code ec;
        Theme::get().clearLoadProblems(userThemesDir); // what this load finds, for Settings (#5124)
        // A hand-off session never falls through to the path below: readHandedOverFilesWithSkips() answers for it, an
        // error once its folder is no longer held.
        if (auto handedOver = Core::ConfigDirOverride::readHandedOverFilesWithSkips("themes", ".toml"); handedOver.has_value())
        {
            // A handed-over config folder's themes (#3774): listed and read through the folder held, never by path.
            if (!handedOver->has_value())
            {
                spdlog::warn("Skipping user themes in {}: {}", Core::pathToUtf8(userThemesDir), handedOver->error());
                Theme::get().noteLoadProblem(userThemesDir, ThemeLoader::folderProblemText(handedOver->error())); // #5124
            }
            else
            {
                if (!(*handedOver)->files.empty())
                {
                    std::vector<Theme::ThemeSource> sources;
                    for (Core::ConfigDirOverride::HandedOverFile& file : (*handedOver)->files)
                    {
                        sources.push_back(Theme::ThemeSource{.path = std::move(file.path), .text = std::move(file.text)});
                    }
                    Theme::get().loadThemes(sources, userThemesDir);
                }
                // The files the held folder refused (a link, a hard link), said in Settings too (#5124).
                for (const Core::ConfigDirOverride::HandedOverSkip& skipped : (*handedOver)->skipped)
                {
                    Theme::get().noteLoadProblem(
                        userThemesDir,
                        ThemeLoader::problemText(
                            {.path = skipped.path, .kind = ThemeLoadProblem::Kind::Unreadable, .reason = skipped.reason}));
                }
            }
        }
        else if (std::filesystem::is_directory(userThemesDir, ec))
        {
            Theme::get().loadThemes(userThemesDir);
        }
        else if (ec && ec != std::errc::no_such_file_or_directory)
        {
            // An absent directory is normal and stays quiet; anything else (permissions, a
            // symlink loop) would otherwise drop the user's themes without a word.
            spdlog::warn("{}", ThemeLoader::userThemesSkippedMessage(userThemesDir, ec));
            Theme::get().noteLoadProblem(userThemesDir, ThemeLoader::folderProblemText(Core::errorCodeText(ec))); // #5124
        }

        // Apply default/fallback theme colors (user config will override later)
        Theme::get().applyImGuiStyle();

        // Setup Platform/Renderer backends
        SDL_Window* window = Core::Application::get().getWindow().getHandle();
        // Both report failure by returning false, not by throwing. The renderer's fails when its own
        // OpenGL loader can't load OpenGL 3 (#1398); carrying on would crash on its first null function.
        if (!ImGui_ImplSDL3_InitForOpenGL(window, Core::Application::get().getWindow().getGLContext()))
        // LCOV_EXCL_START - fails only without a window or OpenGL 3, which Core::Window already refuses (#1398)
        {
            throw std::runtime_error("Failed to initialize the ImGui SDL3 platform backend");
        }
        // LCOV_EXCL_STOP
        if (!ImGui_ImplOpenGL3_Init("#version 330 core"))
        // LCOV_EXCL_START - fails only without a window or OpenGL 3, which Core::Window already refuses (#1398)
        {
            ImGui_ImplSDL3_Shutdown();
            throw std::runtime_error("Failed to initialize the ImGui OpenGL 3 renderer backend");
        }
        // LCOV_EXCL_STOP
        backendsInitialized = true;
        m_RendererReady = true;

        // Seed the cached pixel size and set the initial OpenGL viewport.
        // All subsequent resize-driven glViewport calls happen in onEvent(WindowResizedEvent),
        // eliminating the per-frame SDL_GetWindowSizeInPixels() query that beginFrame() used.
        if (window != nullptr)
        {
            SDL_GetWindowSizeInPixels(window, &m_CachedPixelW, &m_CachedPixelH);
            if (m_CachedPixelW > 0 && m_CachedPixelH > 0)
            {
                Core::traceResizePerfVoid(Core::ResizePerfOperation::Viewport,
                                          m_CachedPixelW,
                                          m_CachedPixelH,
                                          [&] { glViewport(0, 0, m_CachedPixelW, m_CachedPixelH); });
            }
        }
    }
    catch (...)
    {
        if (backendsInitialized)
        {
            ImGui_ImplOpenGL3_Shutdown();
            ImGui_ImplSDL3_Shutdown();
        }
        ImPlot::DestroyContext();
        ImGui::DestroyContext();
        throw;
    }

    spdlog::info("ImGui initialized successfully");
}

void UILayer::onDetach()
{
    spdlog::info("Shutting down ImGui");

    // Not after a GPU reset whose replacement context could not be made (#3484): the renderer is
    // already shut down then.
    if (m_RendererReady)
    {
        ImGui_ImplOpenGL3_Shutdown();
        m_RendererReady = false;
    }
    ImGui_ImplSDL3_Shutdown();
    ImPlot::DestroyContext();
    // The fonts go with the context's atlas: Theme must not keep pointers to them, and caches keyed on
    // (font, fontGeneration()) must not take a new font at a reused address for an old one (#2163).
    Theme::get().clearFontRegistrations();
    ImGui::DestroyContext();
}

void UILayer::onGraphicsContextLost()
{
    // The renderer's shader, buffers and textures were in the lost context. Shutting it down marks
    // ImGui's textures (the font atlas) destroyed, so the next frame makes them again.
    if (m_RendererReady)
    {
        ImGui_ImplOpenGL3_Shutdown();
        m_RendererReady = false;
    }
}

void UILayer::onGraphicsContextRestored()
{
    if (!ImGui_ImplOpenGL3_Init("#version 330 core"))
    // LCOV_EXCL_START - needs a replacement context without OpenGL 3, which recreateGLContext() already refuses (#4355)
    {
        // Init fails only without OpenGL 3, which the replacement context has, as the first one did.
        throw std::runtime_error("Failed to initialize the ImGui OpenGL 3 renderer backend on the new context");
    }
    // LCOV_EXCL_STOP
    // Running from here on, so a failure below leaves it for onGraphicsContextLost() to shut down.
    m_RendererReady = true;
    // Init() makes no GL objects; NewFrame() would make them and only assert on a failure. Made here,
    // a shader that won't compile or link on the new context fails the replacement instead (#3484).
    if (!ImGui_ImplOpenGL3_CreateDeviceObjects())
    // LCOV_EXCL_START - needs a driver that can't compile or link the renderer's shader on the new context (#4355)
    {
        throw std::runtime_error("The ImGui OpenGL 3 renderer's shaders or buffers could not be made on the new context");
    }
    // LCOV_EXCL_STOP
    // The viewport belongs to the context too.
    if (m_CachedPixelW > 0 && m_CachedPixelH > 0)
    {
        glViewport(0, 0, m_CachedPixelW, m_CachedPixelH);
    }
}

void UILayer::onRender()
{
    beginFrame();

    // Demo windows are now controlled via View menu in ShellLayer
    // UILayer just initializes ImGui frame - actual UI is in other layers
}

void UILayer::onPostRender()
{
    endFrame();
}

void UILayer::onSDLEvent(SDL_Event* event)
{
    // Pass SDL events to ImGui for input handling
    ImGui_ImplSDL3_ProcessEvent(event);

    // Dragging the window to a differently scaled monitor, or changing the display's scale setting
    // (#943), and a restore, which a check asked for while minimized waits for (#3150). Only noted
    // here: the fonts and style are rebuilt at the next frame boundary, in beginFrame(), because
    // events can arrive while a frame is being laid out.
    if (requestsDisplayScaleCheck(event->type))
    {
        m_DisplayScaleCheck.request();
    }
}

void UILayer::rebuildForDisplayScaleChange()
{
    // The display's own report, then the Interface scale setting over it (#3376): a setting that names a scale keeps
    // it on any display, and Auto follows the display.
    const DisplayReport report = measureDisplay();
    Theme::get().setMeasuredDisplayScale(report.displayScale);
    m_AppliedScalePercent = Theme::get().interfaceScalePercent();
    const float measured = uiScaleFor(report, m_AppliedScalePercent);
    if (!fontsNeedRebuild(Theme::get().displayScale(), measured, m_PixelDensity, report.pixelDensity))
    {
        return;
    }
    spdlog::info("UI scale changed from {:.2f} to {:.2f} (pixel density {:.2f} to {:.2f}); rebuilding fonts and style",
                 Theme::get().displayScale(),
                 measured,
                 m_PixelDensity,
                 report.pixelDensity);
    m_PixelDensity = report.pixelDensity;
    rebuildFonts(measured);
    // Queues the style rebuild; applyPendingStyleChanges() flushes it straight after this.
    Theme::get().setDisplayScale(measured);
}

void UILayer::rebuildFonts(float scale)
{
    // Fonts first, then the style, both before NewFrame(): the text and the chrome around it move
    // together. Nothing keeps an ImFont* across frames except Theme,
    // whose registrations are dropped before the atlas is cleared -- an optional font that fails to
    // reload is then null, not dangling -- and re-made by loadAllFonts(). Caches keyed on a font
    // also see Theme::fontGeneration() advance. With ImGuiBackendFlags_RendererHasTextures the
    // backend re-uploads the atlas texture on the next render.
    const auto rebuildStart = std::chrono::steady_clock::now();
    Theme::get().clearFontRegistrations();
    ImGui::GetIO().Fonts->ClearFonts();
    try
    {
        loadAllFonts(m_FontFiles, m_AssetsDir, scale, m_PixelDensity);
    }
    catch (const std::exception& e)
    {
        // The old fonts are already gone, and beginFrame() must still reach NewFrame() with a font
        // to draw with, so fall back to ImGui's built-in font rather than let this escape.
        spdlog::error("Rebuilding fonts at display scale {:.2f} failed ({}); using the built-in font", scale, e.what());
        Theme::get().clearFontRegistrations();
        ImGui::GetIO().Fonts->ClearFonts();
        loadFallbackFonts(m_FontFiles, m_AssetsDir, scale, m_PixelDensity);
    }
    // Timed so the cost of a scale or size change can be measured (#1170). Glyphs are rasterized
    // lazily, so this covers loading the faces, not baking them.
    spdlog::info("Fonts rebuilt in {:.1f} ms",
                 std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - rebuildStart).count());
}

void UILayer::onEvent(Core::Event& event)
{
    // Keep the OpenGL viewport in sync with the framebuffer without polling SDL every frame.
    // glViewport() is called once per pixel-size change, driven by the event system. One size can
    // come in two or three events (SDL's RESIZED and PIXEL_SIZE_CHANGED, and the title bar's own
    // resize commit): only the first changes the viewport (#3511).
    Core::EventDispatcher dispatcher(event);
    dispatcher.dispatch<Core::WindowResizedEvent>(
        [this](Core::WindowResizedEvent& e)
        {
            const int w = e.getWidth();
            const int h = e.getHeight();
            if (w == m_CachedPixelW && h == m_CachedPixelH)
            {
                Core::recordResizePerfSkipped(Core::ResizePerfOperation::Viewport);
            }
            else if (w > 0 && h > 0)
            {
                m_CachedPixelW = w;
                m_CachedPixelH = h;
                // Not while the renderer is down after a GPU reset (#3484): there is no working context;
                // onGraphicsContextRestored() sets the viewport from the size kept here.
                if (m_RendererReady)
                {
                    Core::traceResizePerfVoid(Core::ResizePerfOperation::Viewport, w, h, [&] { glViewport(0, 0, w, h); });
                }
            }
            return false; // Do not consume; other layers may need the resize notification
        });
}

void UILayer::beginFrame()
{
    // Not while minimized: the window has no real size then, and its pixel density would make the
    // scale about 5x the display's (#3150). The check waits for the restore.
    // A changed Interface scale setting (#3376) rebuilds through the same path as a display change.
    if (Theme::get().interfaceScalePercent() != m_AppliedScalePercent)
    {
        m_DisplayScaleCheck.request();
    }
    if (m_DisplayScaleCheck.pending() && m_DisplayScaleCheck.takeDue(Core::Application::get().getWindow().isMinimized()))
    {
        rebuildForDisplayScaleChange();
    }
    // A changed Font size setting (#3375), from Settings or Ctrl+= / Ctrl+-: the atlas holds one size, so it is
    // rebuilt here, between frames, at the scale it already has. Theme queued the style rebuild with the size, so
    // the text and the chrome around it change at this same boundary. After a display-scale rebuild above, which
    // built at the new size already, there is nothing left to do.
    if (Theme::get().fontsNeedRebuild())
    {
        spdlog::info(
            "Font size changed from {} pt to {} pt; rebuilding fonts", Theme::get().fontsBuiltPointSize(), Theme::get().fontPointSize());
        rebuildFonts(Theme::get().displayScale());
    }

    // Apply any pending theme change BEFORE starting the ImGui frame
    // This ensures all widgets rendered this frame use the new theme colors
    Theme::get().applyPendingStyleChanges();

    ImGui_ImplOpenGL3_NewFrame();
    ImGui_ImplSDL3_NewFrame();
    ImGui::NewFrame();
    // Let frame-keyed chart caches age and free memory even on frames that draw no charts (#1173).
    UI::Widgets::trimFrameCaches();

    // Push the current font at its preset size - store pointer so endFrame() can pop without a
    // second Theme lookup.
    m_PushedFont = Theme::get().pushRegularFont();

    // Viewport is kept up-to-date by onEvent(WindowResizedEvent) and seeded in
    // onAttach(); no per-frame SDL_GetWindowSizeInPixels() query is needed.

    // Clear screen with ImGui's window background color (follows theme)
    const ImVec4& bgColor = ImGui::GetStyle().Colors[ImGuiCol_WindowBg];
    glClearColor(bgColor.x, bgColor.y, bgColor.z, bgColor.w);
    glClear(GL_COLOR_BUFFER_BIT);
}

void UILayer::endFrame()
{
    // Pop the font pushed in beginFrame() using the cached pointer (avoids a
    // second Theme::regularFont() lookup on every frame).
    if (m_PushedFont != nullptr)
    {
        ImGui::PopFont();
        m_PushedFont = nullptr;
    }

    // The frame on which ImGui's next timer shows -- a blink, a hover delay -- for a static tab, which
    // otherwise waits for input, a publication or the loop's slow floor (#3156).
    requestFramesForImGuiTimers();

    Core::traceResizePerfVoid(Core::ResizePerfOperation::ImGuiFinalize, 0, 0, [] { ImGui::Render(); });

    // Captured once, between ImGui::Render() and the next ImGui::NewFrame(), because both the
    // submit call and the draw-call accounting below need the same ImDrawData.
    ImDrawData* drawData = ImGui::GetDrawData();
    Core::traceResizePerfVoid(Core::ResizePerfOperation::OpenGLSubmit,
                              m_CachedPixelW,
                              m_CachedPixelH,
                              [drawData] { ImGui_ImplOpenGL3_RenderDrawData(drawData); });

    // Publish this frame's draw-call/command-list counts for the Render Metrics overlay. This is
    // the only place they can be sampled: ImDrawData is valid only between ImGui::Render() and the
    // next ImGui::NewFrame(), and the overlay itself draws during the build phase, where
    // GetDrawData() returns null -- which is why it reported 0 on every frame (see #907).
    // Kept outside the OpenGLSubmit timer above so that measurement stays the GL submission
    // alone: it is load-bearing evidence for #882 and must not absorb this bookkeeping.
    if (RenderMetrics::get().enabled() && (drawData != nullptr))
    {
        int drawCalls = 0;
        for (const ImDrawList* cmdList : drawData->CmdLists)
        {
            drawCalls += cmdList->CmdBuffer.Size;
        }
        RenderMetrics::get().recordFrameDrawData(drawCalls, drawData->CmdLists.Size);
    }
}

} // namespace UI
