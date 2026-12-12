#pragma once

#include "Event.h"
#include "FramePacing.h"
#include "GraphicsReset.h"
#include "Layer.h"
#include "PathService.h"
#include "Window.h"

#include <cstdint>
#include <memory>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

namespace Core
{

struct ApplicationSpecification
{
    std::string Name = "Application";
    int Width = 1280;
    int Height = 720;
    bool VSync = true;
    /// User's UserConfig::forceNativeWindowDecorationsOnWayland preference, threaded through
    /// here (rather than Application reading UserConfig directly) to respect the
    /// Platform/Domain/Core/UI/App layering: Core must not depend on App. Only has an effect
    /// combined with VideoBackend::isWayland() at window-creation time (see #745).
    bool ForceNativeDecorationsOnWayland = false;
    /// Create the window hidden (WindowSpecification::Hidden), for main.cpp to show it minimized without
    /// the focus once it is placed (Window::showMinimizedWithoutFocus(); --minimized, #3093 part 2).
    bool StartHidden = false;
    /// No window, no OpenGL context and no SDL video subsystem: an event hub and clock for code that
    /// drives the App layer's panels itself, without run() (#880: the headless PGO UI training
    /// driver, training/). getWindow() and run() throw in this mode; hasWindow() says which it is.
    /// The shipping app never sets it.
    bool Headless = false;
};

class Application
{
  public:
    explicit Application(ApplicationSpecification spec = ApplicationSpecification());
    ~Application();

    Application(const Application&) = delete;
    Application& operator=(const Application&) = delete;
    Application(Application&&) = delete;
    Application& operator=(Application&&) = delete;

    void run();
    void stop();

    /// Detach all layers in reverse order (topmost first).
    /// This should be called before destroying the Application to allow layers
    /// to access Application::get() during cleanup.
    void detachAllLayers();

    /// Dispatch an event to all layers (in reverse order)
    /// Stops when a layer marks the event as handled
    void raiseEvent(Event& event);

    /// Push a new layer onto the layer stack and return a reference to it.
    /// The returned reference is valid until detachAllLayers() (or the Application's destruction) destroys the layers.
    /// Use the returned reference for immediate configuration (e.g., calling setters after construction).
    /// Example: auto& shell = app.pushLayer<ShellLayer>(); shell.setContentYOffset(height);
    template<typename T, typename... Args>
        requires std::is_base_of_v<Layer, T>
    // CodeQL, not clang-tidy, reads this: cpp/unused-local-variable flags the pack, used in the std::forward expansion.
    T& pushLayer(Args&&... args) // NOLINT(cpp/unused-local-variable,cpp/unused-static-variable) - args used in std::forward pack expansion
    {
        const auto& layer = m_LayerStack.emplace_back(std::make_unique<T>(std::forward<Args>(args)...));
        try
        {
            layer->onAttach();
        }
        catch (...)
        {
            // onAttach() can throw after partially initializing the layer (e.g. UILayer creates
            // ImGui/ImPlot contexts before font/theme loading that can throw), so it must not be
            // treated as attached. Pop it back off without calling onDetach() -- onDetach()
            // assumes full initialization and could touch backends/resources onAttach() never
            // reached. The exception is rethrown so callers still see the failure (#779).
            m_LayerStack.pop_back();
            throw;
        }
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-static-cast-downcast) - Type is guaranteed by template
        return static_cast<T&>(*layer);
    }

    [[nodiscard]] Window& getWindow() const
    {
        if (!m_Window)
        {
            throw std::logic_error("Application has no window (ApplicationSpecification::Headless)");
        }
        return *m_Window;
    }

    /// False only for a headless application (ApplicationSpecification::Headless, #880).
    [[nodiscard]] bool hasWindow() const noexcept
    {
        return m_Window != nullptr;
    }

    [[nodiscard]] const PathService& paths() const noexcept
    {
        return m_Paths;
    }

    [[nodiscard]] bool isInteractionRedrawActive() const noexcept
    {
        return getTime() < m_InteractionRedrawUntil;
    }

    /// Called by layers (e.g. TitleBarLayer) whenever they actually move or resize the
    /// window. Gating grace-period renders on geometry changes avoids rendering identical
    /// frames during the post-interaction grace window (see m_WindowGeometryChangedThisFrame).
    void signalWindowGeometryChanged() noexcept
    {
        m_WindowGeometryChangedThisFrame = true;
    }

    /// The real time between the starts of the last two frames, in seconds: unlike the deltaTime
    /// layers get in onUpdate(), not capped at 1 s, so an FPS readout below 1 FPS is true (#1152).
    [[nodiscard]] double lastFrameIntervalSeconds() const noexcept
    {
        return m_LastFrameIntervalSeconds;
    }

    [[nodiscard]] static Application& get();
    /// Seconds since SDL started, as a double (nanosecond source; see #1038).
    [[nodiscard]] static double getTime();
    static void setInstance(std::unique_ptr<Application> app);

  private:
    // Test-only accessor: lets unit tests observe m_WindowGeometryChangedThisFrame after
    // calling signalWindowGeometryChanged(), which has no other observable effect (it's
    // noexcept and only consumed internally by run()'s idle-sleep gate). Same pattern as
    // NVMLGPUProbeTestAccessor in Platform/Windows/NVMLGPUProbe.h. Production code never
    // touches this -- only test_Application.cpp uses it. It also reads the idle-wait seam
    // (m_IdleWaits; #1446, #1450) and the publication wakes taken (m_PublicationWakesTaken; #3156).
    // And it drives the GPU reset recovery (#4355), as tests/App/test_GraphicsRecoveryOnDisplay.cpp's own
    // copy does with the real UI layers (another test binary).
    friend struct ApplicationTestAccessor;

    /// What run()'s loop phases (FrameLoopState, #3791) call out to; defined in Application.cpp.
    class LoopHost;

    /// Reads the display's refresh rate into m_DisplayRefreshHz, logging a real change (#1126): when
    /// run() starts, and on a display change.
    void refreshDisplayRate();

    /// Raise a WindowCloseEvent for a close request and report whether to close: true unless a
    /// layer handled the event, which vetoes the close (contract in WindowEvents.h).
    [[nodiscard]] bool closeRequestAccepted();

    ApplicationSpecification m_Spec;
    PathService m_Paths;
    std::unique_ptr<Window> m_Window;
    std::vector<std::unique_ptr<Layer>> m_LayerStack;
    bool m_Running = false;
    double m_InteractionRedrawUntil = 0.0;
    /// See lastFrameIntervalSeconds(). Set by run() each frame.
    double m_LastFrameIntervalSeconds = 0.0;
    /// The display refresh rate frames are paced against, in Hz (#1126). Read when run() starts and
    /// again on a display change; FALLBACK_REFRESH_HZ when SDL does not report one.
    double m_DisplayRefreshHz = 0.0;
    bool m_ResizePerfTraceEnabled = false;
    /// True while vsync has been temporarily disabled for an active resize/move interaction.
    /// Restored to the original setting (adaptive vsync) when the interaction ends.
    bool m_VsyncDisabledForInteraction = false;
    /// Set to true by signalWindowGeometryChanged() (called from TitleBarLayer) whenever
    /// the window position or size actually changes during a frame's onUpdate pass.
    /// Cleared at the top of each main-loop iteration so it reflects only the PREVIOUS
    /// frame's geometry activity. Used to gate grace-period sleep: we skip the idle sleep
    /// only when geometry was in flux last frame, avoiding ~20 wasted renders after
    /// the user releases the mouse while the window is stationary.
    bool m_WindowGeometryChangedThisFrame = false;
    /// Read-only test seam (#1446), read through ApplicationTestAccessor: how many idle waits run()
    /// has done, whether the last one was woken by an event, and whether it timed out but the poll
    /// after it found an event already queued (#1450; both false for a plain timeout). Written only
    /// where the idle wait returns, on the loop thread; nothing in the app reads it.
    FramePacing::IdleWaitRecord m_IdleWaits;
    /// Read-only test seam (#3156): how many publication wakes (Domain::PublicationWake) run()'s drain
    /// has taken off the queue. Written on the loop thread only.
    std::uint64_t m_PublicationWakesTaken = 0;
    /// Turns the per-frame GPU reset checks into one context replacement per reset (#3484).
    GraphicsResetMonitor m_GraphicsReset;
    /// The resets already logged as reported, so a driver that reports one for several frames logs it once.
    std::uint64_t m_GraphicsResetsLogged = 0;
    /// Replaces the context after a reset, and suspends and retries drawing when that fails (#3484).
    GraphicsContextRecovery m_GraphicsRecovery;

    /// Read the context's GPU reset status: a reset reported pauses drawing at once (Settling), and
    /// once it is over the context is replaced and the layers rebuild (#3484, GraphicsReset.h).
    void checkGraphicsReset();
    /// What checkGraphicsReset() does with the @p status it read: its own function so that a test can
    /// report a reset, which no test can cause (#4355).
    void handleGraphicsResetStatus(std::uint32_t status);
    /// The replacement's steps, bound to the layer stack and the window.
    [[nodiscard]] GraphicsContextRecoverySteps graphicsRecoverySteps();
    /// Logs what an attempt did (nothing when @p outcome made none); after the last failed one, stops the app.
    void noteGraphicsRecovery(GraphicsRecoveryOutcome outcome);
    /// Once per loop iteration, drawing or not (a minimized window too): the reset check, or the next
    /// retry of a failed replacement when it is due.
    void pollGraphicsRecovery();
    /// Whether drawing -- and with it every OpenGL call -- is suspended: a reported reset is settling,
    /// a failed replacement waits to be retried, or recovery gave up. Event handling goes on; GL state the events change (the
    /// viewport, the swap interval) is remembered and applied when a replacement works.
    [[nodiscard]] bool drawingSuspended() const noexcept;

    /// Run one update+render+swapBuffers cycle. Extracted so the main loop and
    /// the immediate-repaint-on-resize path share identical rendering logic. Detailed
    /// per-layer timing/slow-frame diagnostics are enabled by passing non-null timing
    /// pointers (i.e. whenever perf tracing is enabled at all) -- not gated separately by
    /// interaction state, so idle and interaction frames pay identical instrumentation
    /// overhead and their measured phase timings stay directly comparable. False, with nothing
    /// drawn or timed, while drawing is suspended after a GPU reset (#3484).
    bool renderFrame(float deltaTime,
                     bool resizeTriggeredFrame,
                     double* updateMs = nullptr,
                     double* renderMs = nullptr,
                     double* postRenderMs = nullptr,
                     double* swapMs = nullptr);

    // Global application instance (managed via setInstance)
    // Note: Using std::unique_ptr allows main() to control initialization order
    // and ensure proper cleanup with SDL_Quit
    static std::unique_ptr<Application> s_Instance;
};

} // namespace Core
