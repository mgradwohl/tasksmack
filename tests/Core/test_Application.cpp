/// @file test_Application.cpp
/// @brief Tests for Core::Application lifecycle and layer management
///
/// Tests cover:
/// - Application construction and initialization
/// - Layer stack management (push, lifecycle callbacks)
/// - Application run/stop control
/// - Singleton instance access
/// - Error handling (SDL initialization)
///
/// Note: The ApplicationTest suite requires a display/windowing system with a GL 3.3 core context and
/// is skipped when the up-front display probe finds none. Once the probe passes, a construction
/// exception is a test failure, not a skip; and with TASKSMACK_REQUIRE_DISPLAY=1 (Linux CI) a failed
/// probe fails too (#1132). The FramePacingTest suite is pure logic extracted from Application::run() (see
/// Core/FramePacing.h) and always runs, headless or not.

#include "Core/AnimationRequest.h"
#include "Core/Application.h"
#include "Core/Event.h"
#include "Core/FramePacing.h"
#include "Core/GraphicsReset.h"
#include "Core/HeadlessVideoDriverTestUtils.h"
#include "Core/Layer.h"
#include "Core/PathService.h"
#include "Core/ResizePerfOperation.h"
#include "Core/ResizePerfTrace.h"
#include "Core/WindowConstants.h"
#include "Core/WindowEvents.h"
#include "Core/WindowSizeTestUtils.h"
#include "Core/WindowVisibility.h"
#include "Domain/BackgroundSampler.h"
#include "Domain/ISamplable.h"

#include <SDL3/SDL.h>
#include <gtest/gtest.h>
#include <spdlog/logger.h>
#include <spdlog/sinks/ostream_sink.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <format>
#include <functional>
#include <initializer_list>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

// Test-only accessor: lets unit tests observe m_WindowGeometryChangedThisFrame after calling
// signalWindowGeometryChanged(), which is noexcept and has no other observable effect.
// It also reads the idle-wait seam (#1446), so it comes before the test layers that use it.
// Declared directly in namespace Core (not inside the anonymous namespace below) so the
// `friend struct ApplicationTestAccessor;` declaration in Application.h resolves to this
// exact type. Same pattern as NVMLGPUProbeTestAccessor in test_WindowsNVMLGPUProbe.cpp.
namespace Core
{
struct ApplicationTestAccessor
{
    [[nodiscard]] static bool geometryChangedThisFrame(const Application& app)
    {
        return app.m_WindowGeometryChangedThisFrame;
    }

    [[nodiscard]] static bool closeRequestAccepted(Application& app)
    {
        return app.closeRequestAccepted();
    }

    /// Idle waits run() has done so far (#1446).
    [[nodiscard]] static std::uint64_t idleWaitCount(const Application& app)
    {
        return app.m_IdleWaits.count;
    }

    /// Whether the last idle wait ended on an event rather than its timeout (#1446).
    [[nodiscard]] static bool lastIdleWaitWoke(const Application& app)
    {
        return app.m_IdleWaits.lastWoke;
    }

    /// Whether the last idle wait timed out, but the poll after it found an event already queued
    /// (#1450).
    [[nodiscard]] static bool lastIdleWaitPolledEvent(const Application& app)
    {
        return app.m_IdleWaits.lastPolledEvent;
    }

    /// Publication wakes run()'s drain has taken (#3156).
    [[nodiscard]] static std::uint64_t publicationWakesTaken(const Application& app)
    {
        return app.m_PublicationWakesTaken;
    }

    [[nodiscard]] static bool running(const Application& app)
    {
        return app.m_Running;
    }

    /// As run() sets it when it starts: what a GPU reset recovery that gave up clears (#4355).
    static void setRunning(Application& app)
    {
        app.m_Running = true;
    }

    static void setVsyncDisabledForInteraction(Application& app)
    {
        app.m_VsyncDisabledForInteraction = true;
    }

    /// The GPU reset recovery (#4355): its state, and what checkGraphicsReset() and run() call.
    [[nodiscard]] static GraphicsContextRecovery& graphicsRecovery(Application& app)
    {
        return app.m_GraphicsRecovery;
    }
    [[nodiscard]] static GraphicsContextRecoverySteps graphicsRecoverySteps(Application& app)
    {
        return app.graphicsRecoverySteps();
    }
    static void noteGraphicsRecovery(Application& app, const GraphicsRecoveryOutcome outcome)
    {
        app.noteGraphicsRecovery(outcome);
    }
    static void handleGraphicsResetStatus(Application& app, const std::uint32_t status)
    {
        app.handleGraphicsResetStatus(status);
    }
    static void pollGraphicsRecovery(Application& app)
    {
        app.pollGraphicsRecovery();
    }
    [[nodiscard]] static bool renderFrame(Application& app)
    {
        return app.renderFrame(0.016F, false);
    }
};
} // namespace Core

namespace
{

// Check if we have a display available
bool detectDisplay()
{
#ifdef _WIN32
    // A GL 3.3 core context on the desktop, CI included (#2134): construction failures are fatal
    // once a display is detected (#1132).
    return TestSupport::detectWindowsDisplay();
#else
    // On Linux, check for DISPLAY environment variable (X11) or WAYLAND_DISPLAY
    // NOLINTBEGIN(concurrency-mt-unsafe) - called during single-threaded test startup, read-only env check
    const char* display = std::getenv("DISPLAY");
    const char* waylandDisplay = std::getenv("WAYLAND_DISPLAY");
    // NOLINTEND(concurrency-mt-unsafe)
    if ((display != nullptr && display[0] != '\0') || (waylandDisplay != nullptr && waylandDisplay[0] != '\0'))
    {
        // Xvfb and other virtual displays expose DISPLAY but may lack a usable
        // GL 3.3 core stack. Probe capability before committing to the real-display
        // path; if the probe fails, fall through to the offscreen fallback so both
        // Application and Window test suites behave consistently.
        if (TestSupport::probeGLCapability())
        {
            return true;
        }
    }

    // The offscreen driver only counts if it can also create a GL 3.3 core context (it needs
    // Mesa EGL for that), so a "yes" here means Application construction can succeed and a
    // construction exception is a real failure, not an environment gap.
    return TestSupport::tryEnableOffscreenVideoDriver() && TestSupport::probeGLCapability();
#endif
}

// Every display check goes through here so TASKSMACK_REQUIRE_DISPLAY=1 (set by Linux CI) turns a
// missing display into a failure instead of a skip.
bool hasDisplay()
{
    return TestSupport::enforceDisplayRequirement(detectDisplay());
}

/// Test layer that tracks lifecycle callbacks
class TestLayer : public Core::Layer
{
  public:
    explicit TestLayer(const std::string& name = "TestLayer") : Layer(name)
    {}

    void onAttach() override
    {
        attachCalled = true;
    }

    void onDetach() override
    {
        detachCalled = true;
    }

    void onUpdate(float deltaTime) override
    {
        updateCalled = true;
        lastDeltaTime = deltaTime;
        updateCount++;
    }

    void onRender() override
    {
        renderCalled = true;
        renderCount++;
    }

    void onPostRender() override
    {
        postRenderCalled = true;
    }

    bool attachCalled = false;
    bool detachCalled = false;
    bool updateCalled = false;
    bool renderCalled = false;
    bool postRenderCalled = false;
    float lastDeltaTime = 0.0F;
    int updateCount = 0;
    int renderCount = 0;
};

/// Layer that requests app stop after N updates
class StopAfterNLayer : public Core::Layer
{
  public:
    explicit StopAfterNLayer(int n) : Layer("StopLayer"), m_MaxUpdates(n)
    {}

    void onUpdate(float /* deltaTime */) override
    {
        m_UpdateCount++;
        if (m_UpdateCount >= m_MaxUpdates)
        {
            Core::Application::get().stop();
        }
    }

  private:
    int m_MaxUpdates;
    int m_UpdateCount = 0;
};

/// Layer that records which events it received and optionally marks them handled
class EventTrackingLayer : public Core::Layer
{
  public:
    /// @param name         Layer name.
    /// @param handleEvents If true, marks every received event as handled.
    /// @param dispatchLog  Optional shared vector; when non-null, appends the
    ///                     layer name on each received event so callers can
    ///                     assert dispatch order across multiple layers.
    explicit EventTrackingLayer(const std::string& name, bool handleEvents = false, std::vector<std::string>* dispatchLog = nullptr)
        : Layer(name), m_HandleEvents(handleEvents), m_DispatchLog(dispatchLog)
    {}

    void onEvent(Core::Event& event) override
    {
        receivedEventNames.emplace_back(event.getName());
        if (m_DispatchLog != nullptr)
        {
            m_DispatchLog->push_back(getName());
        }
        if (m_HandleEvents)
        {
            event.setHandled(true);
        }
    }

    std::vector<std::string> receivedEventNames;

  private:
    bool m_HandleEvents;
    std::vector<std::string>* m_DispatchLog;
};

/// Layer whose onEvent() always throws, to verify raiseEvent() can't be crashed by a
/// misbehaving layer (#778) and that dispatch continues to the remaining layers afterward.
class ThrowingLayer : public Core::Layer
{
  public:
    explicit ThrowingLayer(const std::string& name) : Layer(name)
    {}

    void onEvent(Core::Event& /*event*/) override
    {
        throw std::runtime_error("ThrowingLayer::onEvent always throws");
    }
};

/// Layer whose onAttach() always throws, to verify pushLayer() pops a half-initialized
/// layer back off the stack instead of leaving it there (#779). onDetach() logs to
/// g_DetachOrder like TrackedLayer so a test can assert it was never called.
class ThrowingOnAttachLayer : public Core::Layer
{
  public:
    explicit ThrowingOnAttachLayer(const std::string& name) : Layer(name)
    {}

    void onAttach() override
    {
        throw std::runtime_error("ThrowingOnAttachLayer::onAttach always throws");
    }

    void onDetach() override;
};

/// Layer that handles WindowCloseEvent, returning `veto` from its handler, and counts how many it saw.
class CloseListenerLayer : public Core::Layer
{
  public:
    CloseListenerLayer(const std::string& name, bool veto) : Layer(name), m_Veto(veto)
    {}

    void onEvent(Core::Event& event) override
    {
        Core::EventDispatcher dispatcher(event);
        dispatcher.dispatch<Core::WindowCloseEvent>(
            [this](Core::WindowCloseEvent&)
            {
                ++m_CloseEventsSeen;
                return m_Veto;
            });
    }

    [[nodiscard]] int closeEventsSeen() const
    {
        return m_CloseEventsSeen;
    }

  private:
    bool m_Veto;
    int m_CloseEventsSeen = 0;
};

/// Layer that calls Window::requestClose() on its first update, as the custom title bar's Close
/// button does, and stops the app itself after `stopAfter` updates so a vetoed close still ends.
class CloseRequestingLayer : public Core::Layer
{
  public:
    explicit CloseRequestingLayer(int stopAfter) : Layer("CloseRequester"), m_StopAfter(stopAfter)
    {}

    void onUpdate(float /*deltaTime*/) override
    {
        ++m_UpdateCount;
        if (m_UpdateCount == 1)
        {
            Core::Application::get().getWindow().requestClose();
        }
        if (m_UpdateCount >= m_StopAfter)
        {
            Core::Application::get().stop();
        }
    }

    [[nodiscard]] int updateCount() const
    {
        return m_UpdateCount;
    }

  private:
    int m_StopAfter;
    int m_UpdateCount = 0;
};

/// Layer that pushes one SDL event of `eventType` (addressed to the app's window) on its first update,
/// as the OS would deliver it, and stops the app itself after `stopAfter` updates so a run whose
/// event does not stop it still ends.
class SdlEventPushingLayer : public Core::Layer
{
  public:
    SdlEventPushingLayer(std::uint32_t eventType, int stopAfter)
        : SdlEventPushingLayer(eventType, [stopAfter](int updateCount) { return updateCount >= stopAfter; })
    {}

    /// Stops the app on the first update for which @p stopWhen(update count) is true.
    SdlEventPushingLayer(std::uint32_t eventType, std::function<bool(int)> stopWhen)
        : Layer("SdlEventPusher"), m_EventType(eventType), m_StopWhen(std::move(stopWhen))
    {}

    void onUpdate(float /*deltaTime*/) override
    {
        ++m_UpdateCount;
        if (m_UpdateCount == 1)
        {
            SDL_Event event{};
            event.type = m_EventType;
            if (m_EventType >= SDL_EVENT_WINDOW_FIRST && m_EventType <= SDL_EVENT_WINDOW_LAST)
            {
                event.window.windowID = SDL_GetWindowID(Core::Application::get().getWindow().getHandle());
            }
            m_Pushed = SDL_PushEvent(&event);
        }
        if (m_StopWhen(m_UpdateCount))
        {
            Core::Application::get().stop();
        }
    }

    [[nodiscard]] int updateCount() const
    {
        return m_UpdateCount;
    }

    [[nodiscard]] bool pushed() const
    {
        return m_Pushed;
    }

  private:
    std::uint32_t m_EventType;
    std::function<bool(int)> m_StopWhen;
    int m_UpdateCount = 0;
    bool m_Pushed = false;
};

/// #1409: once the loop has settled into idle pacing, starts an SDL timer that pushes a key-down from
/// SDL's timer thread partway through the idle wait (IDLE_FRAME_SLEEP_MS is 50 ms), then checks that
/// the first frame (onUpdate) to begin after the push already had the key dispatched (onSDLEvent).
///
/// "After the push" is decided by causality, not timestamps: the timer thread enqueues the event and
/// sets Pushed under the push-state mutex, and onUpdate() reads Pushed under the same mutex. A frame
/// that sees Pushed began after the enqueue; a frame that does not began before it (its onUpdate() held
/// the lock first). Comparing SDL_GetTicksNS() stamps instead raced: SDL_PushEvent() can wake the loop
/// before the push time is read, so the old loop's stale post-wake frame could land just before the
/// recorded push time, be excluded, and let the test pass on the bug.
///
/// Only a push that wakes the idle wait tests #1409 (#1446). Under CPU load the wait can time out
/// first, two ways:
/// - The 25 ms timer fires late, after the 50 ms wait has timed out. The loop renders the frame it
///   was due to render, and the key is left for the next drain. That is correct, but the frame
///   begins after the push without the key.
/// - The push lands inside the wait, but the wait does not wake. On X11 and Wayland, SDL wakes a
///   wait from another thread with a message that goes through the display server. Under load that
///   message can arrive after the timeout (traced: push 30 ms into a 49 ms wait, no wake). The poll
///   after a timed-out wait (#1450) finds the key and the loop treats it as a wake. Such an attempt
///   is not counted, since the wait did not wake, but its first frame must still have the key
///   (polledAttemptsWithoutKey()); FramePacingTest covers #1450 deterministically.
///
/// So an attempt counts only if the loop says the push woke the wait: by the first frame after the
/// push, run() did an idle wait after arming, and the last one ended on an event, not its timeout
/// (the ApplicationTestAccessor idle-wait seam). No other event may have been dispatched since
/// arming, so that event was the key. Timing can't decide this: input pacing can delay a woken
/// frame past any cutoff, and a late arming frame can make a timed-out one look early. An excluded
/// attempt lets its key drain, then waits for a fresh quiet settle before arming again; the test
/// fails if none counts.
///
/// The old loop (SDL_WaitEventTimeout(nullptr, ...), then render) still fails a counted attempt:
/// the push wakes its wait, and the frame it renders straight away has not drained the key.
///
/// Teardown (#1502): on X11, SDL_PushEvent() wakes the wait with an XSendEvent() to the window, so a
/// push that runs while ~Application() destroys the window aborts the process with BadWindow, and
/// SDL_RemoveTimer() does not wait for a callback already running. onDetach() runs before the window
/// is destroyed and disarms the timer under the push mutex: the callback pushes only while holding
/// that mutex and only for the timer still armed, so after onDetach() no push is running or can start.
/// The push state is static, not in the layer, so a late callback never touches a destroyed layer.
class KeyDuringIdleWaitLayer : public Core::Layer
{
  public:
    /// Quiet run time before each attempt: no event other than the key in this long, which is past
    /// the startup window events and the 0.35 s interaction grace a resize or move starts
    /// (INTERACTION_REDRAW_GRACE_SECONDS). Inside the grace, frames come from the move/resize redraw
    /// path before the wait rather than from the idle path after it.
    static constexpr std::uint64_t SETTLE_NS = 1'000'000'000;
    /// Into the 50 ms idle wait that follows the frame which starts the timer.
    static constexpr Uint32 PUSH_DELAY_MS = 25;
    /// Attempts before the test fails for want of one whose push woke the wait. With every core busy
    /// twice over, up to about 1 in 8 attempts was excluded, so 5 in a row are vanishingly rare.
    static constexpr int MAX_ATTEMPTS = 5;
    /// Frames to keep running after the counted frame; and the fallback stop.
    static constexpr int UPDATES_AFTER_PUSH = 3;
    static constexpr int MAX_UPDATES = 600;
    static constexpr SDL_Keycode KEY = SDLK_F13;

    KeyDuringIdleWaitLayer() : Layer("KeyDuringIdleWait")
    {
        PushState& state = pushState();
        const std::scoped_lock lock(state.Mutex);
        state.ArmedTimer = 0;
        state.Pushed = false;
    }

    KeyDuringIdleWaitLayer(const KeyDuringIdleWaitLayer&) = delete;
    KeyDuringIdleWaitLayer& operator=(const KeyDuringIdleWaitLayer&) = delete;
    KeyDuringIdleWaitLayer(KeyDuringIdleWaitLayer&&) = delete;
    KeyDuringIdleWaitLayer& operator=(KeyDuringIdleWaitLayer&&) = delete;

    ~KeyDuringIdleWaitLayer() override
    {
        disarm();
    }

    void onDetach() override
    {
        // Before ~Application() destroys the window (#1502).
        disarm();
    }

    void onSDLEvent(SDL_Event* event) override
    {
        if (event->type == SDL_EVENT_KEY_DOWN && event->key.key == KEY)
        {
            m_KeyDispatched = true;
        }
        else
        {
            ++m_OtherEvents;
        }
    }

    void onUpdate(float /*deltaTime*/) override
    {
        const bool pushed = KeyDuringIdleWaitLayer::pushed();
        const std::uint64_t nowNs = SDL_GetTicksNS();
        const auto& app = Core::Application::get();
        const std::uint64_t idleWaits = Core::ApplicationTestAccessor::idleWaitCount(app);
        const bool lastWaitWoke = Core::ApplicationTestAccessor::lastIdleWaitWoke(app);
        // This frame follows an idle wait that timed out: the loop is in plain idle pacing.
        const bool idlePaced = idleWaits > m_IdleWaitsSeen && !lastWaitWoke;
        m_IdleWaitsSeen = idleWaits;
        if (m_Updates == 0 || m_OtherEvents != m_OtherEventsSeen)
        {
            m_OtherEventsSeen = m_OtherEvents;
            m_QuietSinceNs = nowNs;
        }
        ++m_Updates;

        switch (m_Phase)
        {
        case Phase::Settling:
            if ((nowNs - m_QuietSinceNs) >= SETTLE_NS && idlePaced)
            {
                arm(idleWaits);
            }
            break;
        case Phase::Armed:
            // The first frame that began after the push.
            if (pushed)
            {
                if (idleWaits > m_IdleWaitsAtArm && lastWaitWoke && m_OtherEvents == m_OtherEventsAtArm)
                {
                    m_FirstFrameAfterPushHadKey = m_KeyDispatched;
                    m_DoneAtUpdate = m_Updates;
                    m_Phase = Phase::Done;
                }
                else
                {
                    // A timed-out wait whose poll found the key (#1450): not counted, but the key
                    // must already have been dispatched, as for a wake.
                    if (idleWaits > m_IdleWaitsAtArm && Core::ApplicationTestAccessor::lastIdleWaitPolledEvent(app) &&
                        m_OtherEvents == m_OtherEventsAtArm && !m_KeyDispatched)
                    {
                        ++m_PolledAttemptsWithoutKey;
                    }
                    m_Phase = Phase::Draining;
                }
            }
            break;
        case Phase::Draining:
            // Excluded attempt: once its key is dispatched, settle again or give up.
            if (m_KeyDispatched)
            {
                m_QuietSinceNs = nowNs;
                m_DoneAtUpdate = m_Updates;
                m_Phase = m_Attempts < MAX_ATTEMPTS ? Phase::Settling : Phase::Done;
            }
            break;
        case Phase::Done:
            break;
        }

        if ((m_Phase == Phase::Done && m_Updates >= m_DoneAtUpdate + UPDATES_AFTER_PUSH) || m_Updates >= MAX_UPDATES)
        {
            Core::Application::get().stop();
        }
    }

    /// Whether the first frame after a push that woke the idle wait had the key dispatched; empty if
    /// no push woke it.
    [[nodiscard]] std::optional<bool> firstFrameAfterPushHadKey() const
    {
        return m_FirstFrameAfterPushHadKey;
    }

    [[nodiscard]] int attempts() const
    {
        return m_Attempts;
    }

    /// Excluded attempts whose idle wait timed out with the key queued, found by the poll after it,
    /// whose first frame after the push still lacked the key (#1450). Must stay 0.
    [[nodiscard]] int polledAttemptsWithoutKey() const
    {
        return m_PolledAttemptsWithoutKey;
    }

    [[nodiscard]] static bool pushed()
    {
        PushState& state = pushState();
        const std::scoped_lock lock(state.Mutex);
        return state.Pushed;
    }

  private:
    enum class Phase : std::uint8_t
    {
        Settling, // waiting for a quiet, idle-paced loop
        Armed,    // timer started; waiting for the first frame after its push
        Draining, // excluded attempt; waiting for its key before settling again
        Done,
    };

    /// Shared with the timer thread. Static, so a callback still running after the layer is gone
    /// (SDL_RemoveTimer() does not wait for it) touches no freed memory.
    struct PushState
    {
        std::mutex Mutex;
        SDL_TimerID ArmedTimer = 0; // the one timer allowed to push; 0 once disarmed
        bool Pushed = false;
    };

    static PushState& pushState()
    {
        static PushState state;
        return state;
    }

    /// Stops any further push. Taking the mutex waits out a push in progress; a callback that has not
    /// taken it yet finds its timer disarmed and does nothing.
    void disarm()
    {
        {
            PushState& state = pushState();
            const std::scoped_lock lock(state.Mutex);
            state.ArmedTimer = 0;
        }
        if (m_Timer != 0)
        {
            SDL_RemoveTimer(m_Timer);
            m_Timer = 0;
        }
    }

    /// Starts an attempt: resets the per-attempt state and starts the timer.
    void arm(std::uint64_t idleWaits)
    {
        m_KeyDispatched = false;
        m_OtherEventsAtArm = m_OtherEvents;
        m_IdleWaitsAtArm = idleWaits;
        ++m_Attempts;
        m_Phase = Phase::Armed;
        // The previous attempt's one-shot timer has fired; removing it again is a harmless no-op.
        disarm();
        PushState& state = pushState();
        // Held across SDL_AddTimer() so the callback, which takes it first, sees its own timer armed.
        const std::scoped_lock lock(state.Mutex);
        state.Pushed = false;
        m_Timer = SDL_AddTimer(PUSH_DELAY_MS, &KeyDuringIdleWaitLayer::pushKey, nullptr);
        state.ArmedTimer = m_Timer;
    }

    static Uint32 pushKey(void* /*userdata*/, SDL_TimerID timerId, Uint32 /*interval*/)
    {
        SDL_Event event{};
        event.type = SDL_EVENT_KEY_DOWN;
        event.key.key = KEY;
        event.key.down = true;
        // Enqueue and record under one lock: a frame whose onUpdate() runs after the enqueue blocks
        // until Pushed is set, so it can't be mistaken for a frame from before the push. The push
        // (and its X11 wake-up) also finishes before disarm() can return (#1502).
        PushState& state = pushState();
        const std::scoped_lock lock(state.Mutex);
        if (timerId != state.ArmedTimer)
        {
            return 0; // disarmed: the layer is being torn down, or this is a stale timer
        }
        state.Pushed = SDL_PushEvent(&event);
        return 0; // one shot
    }

    Phase m_Phase = Phase::Settling;
    int m_Updates = 0;
    int m_DoneAtUpdate = 0;
    int m_Attempts = 0;
    int m_PolledAttemptsWithoutKey = 0;
    std::uint64_t m_QuietSinceNs = 0;
    std::uint64_t m_IdleWaitsSeen = 0;
    std::uint64_t m_IdleWaitsAtArm = 0;
    int m_OtherEvents = 0;
    int m_OtherEventsSeen = 0;
    int m_OtherEventsAtArm = 0;
    bool m_KeyDispatched = false;
    std::optional<bool> m_FirstFrameAfterPushHadKey;
    SDL_TimerID m_Timer = 0;
};

/// Layer whose onDetach() logs to g_DetachOrder, then throws, to verify detachAllLayers() still
/// detaches the layers below it (#1124).
class ThrowingOnDetachLayer : public Core::Layer
{
  public:
    explicit ThrowingOnDetachLayer(const std::string& name) : Layer(name)
    {}

    void onDetach() override;
};

/// Static vector to track layer detach order across Application destruction
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables)
std::vector<std::string> g_DetachOrder;

/// Layer that logs its name to g_DetachOrder when detached
class TrackedLayer : public Core::Layer
{
  public:
    explicit TrackedLayer(const std::string& name) : Layer(name)
    {}

    void onDetach() override
    {
        g_DetachOrder.push_back(getName());
    }
};

void ThrowingOnDetachLayer::onDetach()
{
    g_DetachOrder.push_back(getName());
    throw std::runtime_error("ThrowingOnDetachLayer::onDetach always throws");
}

void ThrowingOnAttachLayer::onDetach()
{
    g_DetachOrder.push_back(getName());
}

/// What StaticFrameLayer saw.
struct StaticFrameObserved
{
    int quietFrames = 0;                ///< Frames in the COUNT_SECONDS window with no SDL event or wake before them
    int eventFrames = 0;                ///< Frames in the window that an SDL event brought (they don't count against the floor)
    int graceFrames = 0;                ///< Frames in the window that a move/resize grace paced, with no event before them
    std::string eventsInWindow;         ///< The SDL event types behind those, for the failure message
    int attempts = 0;                   ///< Publications started
    std::string attemptLog;             ///< How each attempt went, for the failure message
    std::uint64_t publishToFrameMs = 0; ///< From the counted publication's commit to the next frame's start
    std::uint64_t wakesTaken = 0;       ///< Publication wakes the loop's drain took for the counted attempt
    bool counted = false;               ///< An attempt had no other event in its way
    bool published = false;             ///< The counted attempt's publication brought its frame, well before the floor's
    bool timedOut = false;
};

/// #3156 stage 2: a static tab, one whose frames ask for no motion. Once the startup events and graces
/// are over, it counts the frames in COUNT_SECONDS that nothing but the loop's own timing brought -- no
/// SDL event and no publication wake before them -- which must come at about the static floor's two a
/// second, not the 20 fps idle rate. Frames an SDL event brought are counted apart and their event
/// types reported: on a shared CI display, other tests' windows coming and going send focus and
/// pointer events, and each of those rightly draws a frame.
///
/// Then a real Domain::BackgroundSampler publishes: armed on a quiet frame (one the floor brought, so
/// no other wake is queued), its one pass samples PUBLISH_DELAY_MS into the floor wait that follows and
/// wakes the loop, as every pass does. The next frame after the commit must come at once, well before the
/// floor would have drawn it, with a publication wake taken. A frame an SDL event or a grace brings before
/// the commit doesn't judge the attempt, which goes on to the frame after the commit (#3819): on the CI
/// desktop a focus change lands in the 100 ms before most commits. An attempt counts only when no SDL
/// event came between the commit and its frame (like KeyDuringIdleWaitLayer's); an excluded one is
/// stopped, its own late wake is let through, and a new one is armed on the next quiet frame.
/// The sampler is stopped in onDetach(), before ~Application() destroys the window (#1502).
class StaticFrameLayer : public Core::Layer
{
  public:
    static constexpr double SETTLE_SECONDS = 1.5;
    static constexpr double COUNT_SECONDS = 3.0;
    static constexpr int PUBLISH_DELAY_MS = 100;
    static constexpr int MAX_ATTEMPTS = 8;
    static constexpr double TIMEOUT_SECONDS = 40.0;

    explicit StaticFrameLayer(StaticFrameObserved& observed) : Layer("StaticFrame"), m_Observed(observed)
    {}

    void onDetach() override
    {
        m_Publisher.reset(); // stops and joins the sampler
    }

    void onSDLEvent(SDL_Event* event) override
    {
        ++m_EventsSinceFrame;
        m_EventTypesSinceFrame += std::format("{}0x{:x}", m_EventTypesSinceFrame.empty() ? "" : " ", event->type);
    }

    void onUpdate(float /*deltaTime*/) override
    {
        const Core::Application& app = Core::Application::get();
        const double now = Core::Application::getTime();
        if (m_Start < 0.0)
        {
            m_Start = now;
        }
        const std::uint64_t wakes = Core::ApplicationTestAccessor::publicationWakesTaken(app);
        const bool wokenByPublication = wakes != m_WakesAtLastFrame;
        const int events = std::exchange(m_EventsSinceFrame, 0);
        const std::string eventTypes = std::exchange(m_EventTypesSinceFrame, {});
        m_WakesAtLastFrame = wakes;
        // A move or resize event's grace (0.35 s) paces the frames after it at the idle rate on purpose,
        // with no event before each: those frames aren't the floor's either. The wait that brought this
        // frame was decided after the last one, so a grace running at either counts.
        const bool graceNow = app.isInteractionRedrawActive();
        const bool inGrace = graceNow || std::exchange(m_GraceAtLastFrame, graceNow);
        const bool quiet = events == 0 && !wokenByPublication && !inGrace;

        const double running = now - m_Start;
        if (running > TIMEOUT_SECONDS)
        {
            m_Observed.timedOut = true;
            Core::Application::get().stop();
            return;
        }
        if (running < SETTLE_SECONDS)
        {
            return;
        }
        if (running < SETTLE_SECONDS + COUNT_SECONDS)
        {
            if (quiet)
            {
                ++m_Observed.quietFrames;
            }
            else if (events > 0 || wokenByPublication)
            {
                ++m_Observed.eventFrames;
                m_Observed.eventsInWindow += std::format("[{}{}] ", eventTypes, wokenByPublication ? " wake" : "");
            }
            else
            {
                ++m_Observed.graceFrames;
            }
            return;
        }
        if (m_Publisher != nullptr)
        {
            checkPublication(app, events, eventTypes, wakes, inGrace);
        }
        if (m_Observed.counted || m_Observed.attempts >= MAX_ATTEMPTS)
        {
            Core::Application::get().stop();
            return;
        }
        // Arm only on a frame the floor brought: then no wake is queued, and the next frame is the
        // floor's, PUBLISH_DELAY_MS after the publication at the earliest... unless the publication wakes it.
        if (m_Publisher == nullptr && quiet)
        {
            publish(wakes);
        }
    }

  private:
    /// The model a sampler publishes: its sample takes PUBLISH_DELAY_MS, then commits (records the time).
    class DelayedPublication : public Domain::ISamplable
    {
      public:
        void sample() override
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(PUBLISH_DELAY_MS));
            m_PublishedAtNs.store(SDL_GetTicksNS());
        }

        [[nodiscard]] std::uint64_t publishedAtNs() const noexcept
        {
            return m_PublishedAtNs.load();
        }

      private:
        std::atomic<std::uint64_t> m_PublishedAtNs{0};
    };

    /// Starts a sampler whose first pass publishes PUBLISH_DELAY_MS from now, into the wait after this
    /// frame. Its next pass is far off.
    void publish(std::uint64_t wakes)
    {
        ++m_Observed.attempts;
        m_WakesBefore = wakes;
        m_ArmedAtNs = SDL_GetTicksNS();
        m_Model = std::make_shared<DelayedPublication>();
        m_Publisher = std::make_unique<Domain::BackgroundSampler>(Domain::SamplerConfig{.interval = std::chrono::milliseconds(5000)});
        m_Publisher->addSamplable(m_Model, "delayed");
        m_Publisher->start();
    }

    /// The first frame after an arming: did the publication bring it, or did something else?
    void checkPublication(const Core::Application& app, int events, const std::string& eventTypes, std::uint64_t wakes, bool inGrace)
    {
        const std::uint64_t frameNs = SDL_GetTicksNS();
        const std::uint64_t publishedAt = m_Model->publishedAtNs();
        const std::uint64_t wakesTaken = wakes - m_WakesBefore;
        const bool waitWoke = Core::ApplicationTestAccessor::lastIdleWaitWoke(app);
        const bool waitPolled = Core::ApplicationTestAccessor::lastIdleWaitPolledEvent(app);
        const std::uint64_t armedToFrameMs = (frameNs - m_ArmedAtNs) / 1'000'000U;
        if (publishedAt == 0 && (events > 0 || inGrace))
        {
            // #3819: an SDL event (on the CI runner, a focus change as other tests' windows come and go) or
            // a move/resize grace drew a frame before the publication committed. That says nothing about
            // the publication's own frame, and the sampler is still mid-sample, so the attempt goes on and
            // the first frame after the commit judges it. A quiet frame before the commit still does: the
            // floor would have drawn it early.
            m_Observed.attemptLog += std::format("#{}: before the commit, armed->frame {} ms, events [{}], grace {}; ",
                                                 m_Observed.attempts,
                                                 armedToFrameMs,
                                                 eventTypes,
                                                 inGrace);
            return;
        }
        // An excluded attempt's sampler may still be finishing its pass: stopping it waits for that, and its
        // wake, if not taken yet, draws one more frame, which isn't quiet, so nothing is armed on it.
        m_Publisher.reset();
        const std::uint64_t publishToFrameMs = publishedAt != 0 ? (frameNs - publishedAt) / 1'000'000U : 0U;
        m_Observed.attemptLog += std::format("#{}: armed->frame {} ms, published {}, publish->frame {} ms, wakes taken {}, events [{}], "
                                             "idle wait woke {} polled {}, grace {}, hidden {}; ",
                                             m_Observed.attempts,
                                             armedToFrameMs,
                                             publishedAt != 0,
                                             publishToFrameMs,
                                             wakesTaken,
                                             eventTypes,
                                             waitWoke,
                                             waitPolled,
                                             inGrace,
                                             app.getWindow().isHidden());
        if (events > 0 || inGrace)
        {
            return; // an SDL event, or a move/resize grace, drew this frame or shared it: not this test's to judge
        }
        if (waitPolled)
        {
            // The wake was queued but the wait timed out first: on X11 the cross-thread wake goes through
            // the display server, which under load can deliver it late (#1450). Not a counted attempt;
            // a wake that never wakes the wait leaves every attempt here, and the test fails.
            return;
        }
        m_Observed.counted = true;
        m_Observed.publishToFrameMs = publishToFrameMs;
        m_Observed.wakesTaken = wakesTaken;
        // Well before the floor's frame, which was due STATIC_FRAME_FLOOR_INTERVAL - PUBLISH_DELAY_MS later.
        m_Observed.published = publishedAt != 0 && wakesTaken >= 1 && publishToFrameMs < 250U;
    }

    StaticFrameObserved& m_Observed;
    double m_Start = -1.0;
    int m_EventsSinceFrame = 0;
    std::string m_EventTypesSinceFrame;
    std::uint64_t m_WakesAtLastFrame = 0;
    bool m_GraceAtLastFrame = false;
    std::uint64_t m_WakesBefore = 0;
    std::uint64_t m_ArmedAtNs = 0;
    std::shared_ptr<DelayedPublication> m_Model;
    std::unique_ptr<Domain::BackgroundSampler> m_Publisher;
};

} // namespace

// =============================================================================
// Construction and Initialization Tests
// =============================================================================

TEST(ApplicationTest, ConstructWithDefaultSpec)
{
    if (!hasDisplay())
    {
        GTEST_SKIP() << "No display available (headless environment)";
    }

    Core::ApplicationSpecification spec;
    spec.Name = "TestApp";

    try
    {
        const Core::Application app(spec);
        EXPECT_EQ(&Core::Application::get(), &app);
    }
    catch (const std::exception& e)
    {
        FAIL() << "Application creation failed after the display probe passed: " << e.what();
    }
}

TEST(ApplicationTest, ConstructWithCustomSpec)
{
    if (!hasDisplay())
    {
        GTEST_SKIP() << "No display available (headless environment)";
    }

    Core::ApplicationSpecification spec;
    spec.Name = "CustomApp";
    spec.Width = 800;
    spec.Height = 600;
    spec.VSync = false;

    try
    {
        const Core::Application app(spec);

        const auto& window = app.getWindow();
        if (!TestSupport::waitForWindowSize(window, 800, 600) && !TestSupport::displayRequired())
        {
            GTEST_SKIP() << TestSupport::sizeNotAppliedMessage(window, 800, 600);
        }
        EXPECT_EQ(window.getWidth(), 800);
        EXPECT_EQ(window.getHeight(), 600);
    }
    catch (const std::exception& e)
    {
        FAIL() << "Application creation failed after the display probe passed: " << e.what();
    }
}

TEST(ApplicationTest, SingletonInstanceIsAccessible)
{
    if (!hasDisplay())
    {
        GTEST_SKIP() << "No display available (headless environment)";
    }

    Core::ApplicationSpecification spec;
    spec.Name = "SingletonTest";

    try
    {
        const Core::Application app(spec);
        EXPECT_EQ(&Core::Application::get(), &app);
    }
    catch (const std::exception& e)
    {
        FAIL() << "Application creation failed after the display probe passed: " << e.what();
    }
}

// =============================================================================
// Layer Management Tests
// =============================================================================

TEST(ApplicationTest, PushLayerCallsOnAttach)
{
    if (!hasDisplay())
    {
        GTEST_SKIP() << "No display available (headless environment)";
    }

    Core::ApplicationSpecification spec;
    spec.Name = "LayerTest";

    try
    {
        Core::Application app(spec);

        // Push a layer - it will be attached during the push
        app.pushLayer<TestLayer>("TestLayer");

        // Layer should have been attached during pushLayer call
        // (We can't easily verify this without exposing internals,
        // but if it crashes or throws, the test will fail)
    }
    catch (const std::exception& e)
    {
        FAIL() << "Application creation failed after the display probe passed: " << e.what();
    }
}

TEST(ApplicationTest, CloseRequestIsAcceptedUnlessALayerVetoesIt)
{
    if (!hasDisplay())
    {
        GTEST_SKIP() << "No display available (headless environment)";
    }

    Core::ApplicationSpecification spec;
    spec.Name = "CloseVetoTest";

    try
    {
        Core::Application app(spec);

        // No handler: the close goes ahead.
        EXPECT_TRUE(Core::ApplicationTestAccessor::closeRequestAccepted(app));

        // A layer that only observes the close returns false and does not stop it (#1073).
        auto const& observer = app.pushLayer<CloseListenerLayer>("Observer", false);
        EXPECT_TRUE(Core::ApplicationTestAccessor::closeRequestAccepted(app));
        EXPECT_EQ(observer.closeEventsSeen(), 1);

        // A layer that handles it vetoes the close, and the layers below it never see the event.
        auto const& vetoer = app.pushLayer<CloseListenerLayer>("Vetoer", true);
        EXPECT_FALSE(Core::ApplicationTestAccessor::closeRequestAccepted(app));
        EXPECT_EQ(vetoer.closeEventsSeen(), 1);
        EXPECT_EQ(observer.closeEventsSeen(), 1);
    }
    catch (const std::exception& e)
    {
        FAIL() << "Application creation failed after the display probe passed: " << e.what();
    }
}

TEST(ApplicationTest, RequestCloseRaisesWindowCloseEventAndStopsWhenAccepted)
{
    if (!hasDisplay())
    {
        GTEST_SKIP() << "No display available (headless environment)";
    }

    Core::ApplicationSpecification spec;
    spec.Name = "RequestCloseAcceptedTest";

    try
    {
        Core::Application app(spec);
        const auto& observer = app.pushLayer<CloseListenerLayer>("Observer", false);
        // The fallback stop is far off: the close request should end the loop long before it.
        const auto& requester = app.pushLayer<CloseRequestingLayer>(100);

        app.run();

        // Window::requestClose() reaches layers as a WindowCloseEvent (#1077), and with no veto the
        // loop ends on the frame after the request instead of running on to the fallback stop.
        EXPECT_EQ(observer.closeEventsSeen(), 1);
        EXPECT_EQ(requester.updateCount(), 1);
        EXPECT_FALSE(app.getWindow().shouldClose());
    }
    catch (const std::exception& e)
    {
        FAIL() << "Application creation failed after the display probe passed: " << e.what();
    }
}

TEST(ApplicationTest, RequestCloseIsVetoedByAHandlingLayer)
{
    if (!hasDisplay())
    {
        GTEST_SKIP() << "No display available (headless environment)";
    }

    Core::ApplicationSpecification spec;
    spec.Name = "RequestCloseVetoedTest";

    try
    {
        Core::Application app(spec);
        const auto& vetoer = app.pushLayer<CloseListenerLayer>("Vetoer", true);
        constexpr int STOP_AFTER = 3;
        const auto& requester = app.pushLayer<CloseRequestingLayer>(STOP_AFTER);

        app.run();

        // The veto keeps the loop running until the layer's own stop, and the request is cleared
        // once raised, so it is not raised again on every later frame.
        EXPECT_EQ(vetoer.closeEventsSeen(), 1);
        EXPECT_EQ(requester.updateCount(), STOP_AFTER);
        EXPECT_FALSE(app.getWindow().shouldClose());
    }
    catch (const std::exception& e)
    {
        FAIL() << "Application creation failed after the display probe passed: " << e.what();
    }
}

// #1150: SDL's default posts SDL_EVENT_QUIT after a close request on the last window, so one Alt+F4
// raised two WindowCloseEvents and the QUIT would override a veto. Application turns that off.
TEST(ApplicationTest, ClosingTheLastWindowDoesNotAlsoPostQuit)
{
    if (!hasDisplay())
    {
        GTEST_SKIP() << "No display available (headless environment)";
    }

    Core::ApplicationSpecification spec;
    spec.Name = "QuitOnLastWindowCloseTest";

    try
    {
        const Core::Application app(spec);
        EXPECT_FALSE(SDL_GetHintBoolean(SDL_HINT_QUIT_ON_LAST_WINDOW_CLOSE, true));
    }
    catch (const std::exception& e)
    {
        FAIL() << "Application creation failed after the display probe passed: " << e.what();
    }
}

// #5376: SDL blocks the screensaver and display sleep by default, for games. Application turns that off.
TEST(ApplicationTest, TheScreenSaverStaysAllowed)
{
    if (!hasDisplay())
    {
        GTEST_SKIP() << "No display available (headless environment)";
    }

    Core::ApplicationSpecification spec;
    spec.Name = "ScreenSaverAllowedTest";

    try
    {
        const Core::Application app(spec);
        // Allowed, unless an SDL_VIDEO_ALLOW_SCREENSAVER in the environment says otherwise: it wins.
        EXPECT_EQ(SDL_ScreenSaverEnabled(), SDL_GetHintBoolean(SDL_HINT_VIDEO_ALLOW_SCREENSAVER, true));
    }
    catch (const std::exception& e)
    {
        FAIL() << "Application creation failed after the display probe passed: " << e.what();
    }
}

// #1150: a close request (Alt+F4, the OS close button) raises exactly one WindowCloseEvent, and a
// veto keeps the app running.
TEST(ApplicationTest, CloseRequestedRaisesOneVetoableWindowCloseEvent)
{
    if (!hasDisplay())
    {
        GTEST_SKIP() << "No display available (headless environment)";
    }

    Core::ApplicationSpecification spec;
    spec.Name = "CloseRequestedOnceTest";

    try
    {
        Core::Application app(spec);
        const auto& vetoer = app.pushLayer<CloseListenerLayer>("Vetoer", true);
        // Stop on what the test is about, not a fixed frame count: the loop drains events within an
        // 8 ms budget per frame (#1410), so under a loaded parallel run the pushed close request
        // could still be queued at a fixed frame 5 and the app stopped before it was dispatched
        // (#1556). Run until it has been dispatched, then SETTLE_FRAMES more so a duplicate (#1150)
        // would still be seen. FRAME_CAP only guards against a hang.
        constexpr int SETTLE_FRAMES = 10;
        constexpr int FRAME_CAP = 600;
        int dispatchedAt = 0;
        const auto& pusher = app.pushLayer<SdlEventPushingLayer>(
            SDL_EVENT_WINDOW_CLOSE_REQUESTED,
            [&vetoer, &dispatchedAt](int updateCount)
            {
                if (dispatchedAt == 0 && vetoer.closeEventsSeen() > 0)
                {
                    dispatchedAt = updateCount;
                }
                return (dispatchedAt != 0 && updateCount >= dispatchedAt + SETTLE_FRAMES) || updateCount >= FRAME_CAP;
            });

        app.run();

        ASSERT_TRUE(pusher.pushed()) << SDL_GetError();
        ASSERT_NE(dispatchedAt, 0) << "the close request was never dispatched in " << FRAME_CAP << " frames";
        EXPECT_EQ(vetoer.closeEventsSeen(), 1);
        // The veto kept the app running until the test's own stop.
        EXPECT_EQ(pusher.updateCount(), dispatchedAt + SETTLE_FRAMES);
    }
    catch (const std::exception& e)
    {
        FAIL() << "Application creation failed after the display probe passed: " << e.what();
    }
}

// #1150: SIGINT, SIGTERM and OS logout arrive as SDL_EVENT_QUIT. That is not a close request a
// layer may veto: it raises no WindowCloseEvent and always stops the app.
TEST(ApplicationTest, SdlQuitStopsTheAppAndCannotBeVetoed)
{
    if (!hasDisplay())
    {
        GTEST_SKIP() << "No display available (headless environment)";
    }

    Core::ApplicationSpecification spec;
    spec.Name = "QuitNotVetoableTest";

    try
    {
        Core::Application app(spec);
        const auto& vetoer = app.pushLayer<CloseListenerLayer>("Vetoer", true);
        // The fallback stop is far off: the QUIT should end the loop long before it.
        constexpr int STOP_AFTER = 100;
        const auto& pusher = app.pushLayer<SdlEventPushingLayer>(SDL_EVENT_QUIT, STOP_AFTER);

        app.run();

        ASSERT_TRUE(pusher.pushed()) << SDL_GetError();
        EXPECT_EQ(vetoer.closeEventsSeen(), 0);
        EXPECT_LT(pusher.updateCount(), STOP_AFTER);
    }
    catch (const std::exception& e)
    {
        FAIL() << "Application creation failed after the display probe passed: " << e.what();
    }
}

// #1409: a key that wakes the idle wait is dispatched before the frame rendered after the wake. The
// loop used to wait with SDL_WaitEventTimeout(nullptr, ...) and render straight away, so the first
// frame after the key showed the state from before it.
TEST(ApplicationTest, KeyDuringIdleWaitIsDispatchedBeforeTheNextFrame)
{
    if (!hasDisplay())
    {
        GTEST_SKIP() << "No display available (headless environment)";
    }

    Core::ApplicationSpecification spec;
    spec.Name = "KeyDuringIdleWaitTest";

    try
    {
        Core::Application app(spec);
        const auto& layer = app.pushLayer<KeyDuringIdleWaitLayer>();

        app.run();

        ASSERT_TRUE(KeyDuringIdleWaitLayer::pushed()) << "the timer never pushed the key: " << SDL_GetError();
        EXPECT_EQ(layer.polledAttemptsWithoutKey(), 0)
            << "an idle wait timed out with the key queued, and the frame after it rendered without the key (#1450)";
        const std::optional<bool> firstFrameHadKey = layer.firstFrameAfterPushHadKey();
        ASSERT_TRUE(firstFrameHadKey.has_value())
            << "none of " << layer.attempts() << " pushes woke the idle wait: each wait timed out first, "
            << "or other events were dispatched during the attempt";
        EXPECT_TRUE(firstFrameHadKey.value_or(false))
            << "the first frame after the wake rendered before the waking key was dispatched (attempt " << layer.attempts() << ")";
    }
    catch (const std::exception& e)
    {
        FAIL() << "Application creation failed after the display probe passed: " << e.what();
    }
}

// #3156 stage 2: a static tab draws at the slow floor, not at the 20 fps idle rate, and a publication
// (what a sampler sends after its pass) draws a frame at once.
TEST(ApplicationTest, AStaticFrameDrawsAtTheFloorAndAPublicationDrawsAtOnce)
{
    if (!hasDisplay())
    {
        GTEST_SKIP() << "No display available (headless environment)";
    }

    Core::ApplicationSpecification spec;
    spec.Name = "StaticFrameTest";
    StaticFrameObserved observed;
    try
    {
        Core::Application app(spec);
        app.pushLayer<StaticFrameLayer>(observed);
        app.run();
    }
    catch (const std::exception& e)
    {
        FAIL() << "Application creation failed after the display probe passed: " << e.what();
    }

    EXPECT_FALSE(observed.timedOut) << "attempts: " << observed.attemptLog;
    // The floor is 2 fps: about 6 frames in 3 s that nothing else brought. The idle rate would have drawn
    // about 60. A frame an SDL event brings is right to draw, so it is reported, not counted.
    const double floorFps = 1000.0 / static_cast<double>(Core::STATIC_FRAME_FLOOR_INTERVAL.count());
    const double expected = floorFps * StaticFrameLayer::COUNT_SECONDS;
    const std::string frames = std::format("{} quiet frames, {} paced by a move/resize grace, {} brought by events: {}",
                                           observed.quietFrames,
                                           observed.graceFrames,
                                           observed.eventFrames,
                                           observed.eventsInWindow);
    // In the test report whether it passes or not: evidence of what draws frames on the CI displays.
    RecordProperty("StaticFrames", frames);
    RecordProperty("StaticFrameAttempts", observed.attemptLog);
    // An event's frame restarts the floor's period, so the floor's frames and the others together are at
    // least the floor's rate.
    EXPECT_GE(observed.quietFrames + observed.eventFrames + observed.graceFrames, static_cast<int>(expected / 2.0))
        << "the floor still draws; " << frames;
    EXPECT_LE(observed.quietFrames, static_cast<int>(expected * 1.5)) << "a static frame drew faster than the floor; " << frames;
    ASSERT_TRUE(observed.counted) << "every one of " << observed.attempts
                                  << " publications had an SDL event or a late wake in its way: " << observed.attemptLog;
    EXPECT_TRUE(observed.published) << "the publication didn't bring its frame before the floor's: " << observed.attemptLog;
    EXPECT_LT(observed.publishToFrameMs, 250U) << observed.attemptLog;
    EXPECT_GE(observed.wakesTaken, 1U) << observed.attemptLog;
}

TEST(ApplicationTest, PushMultipleLayers)
{
    if (!hasDisplay())
    {
        GTEST_SKIP() << "No display available (headless environment)";
    }

    Core::ApplicationSpecification spec;
    spec.Name = "MultiLayerTest";

    try
    {
        Core::Application app(spec);

        app.pushLayer<TestLayer>("Layer1");
        app.pushLayer<TestLayer>("Layer2");
        app.pushLayer<TestLayer>("Layer3");

        // All layers pushed successfully (would crash if not)
    }
    catch (const std::exception& e)
    {
        FAIL() << "Application creation failed after the display probe passed: " << e.what();
    }
}

// =============================================================================
// Headless Application Tests (#880): no display needed, so these always run
// =============================================================================

TEST(ApplicationHeadlessTest, ConstructsWithoutAWindow)
{
    Core::ApplicationSpecification spec;
    spec.Name = "HeadlessTest";
    spec.Headless = true;

    const Core::Application app(spec);
    EXPECT_EQ(&Core::Application::get(), &app);
    EXPECT_FALSE(app.hasWindow());
    EXPECT_THROW(static_cast<void>(app.getWindow()), std::logic_error);
}

TEST(ApplicationHeadlessTest, RunNeedsAWindow)
{
    Core::ApplicationSpecification spec;
    spec.Headless = true;

    Core::Application app(spec);
    EXPECT_THROW(app.run(), std::logic_error);
}

namespace
{

/// Counts what a headless application hands its layers (#880), into counters that outlive it.
struct HeadlessLayerCounts
{
    int attached = 0;
    int events = 0;
    int detached = 0;
};

class HeadlessCountingLayer : public Core::Layer
{
  public:
    explicit HeadlessCountingLayer(HeadlessLayerCounts& counts) : Layer("HeadlessCountingLayer"), m_Counts(counts)
    {}

    void onAttach() override
    {
        ++m_Counts.attached;
    }

    void onDetach() override
    {
        ++m_Counts.detached;
    }

    void onEvent(Core::Event& /*event*/) override
    {
        ++m_Counts.events;
    }

  private:
    HeadlessLayerCounts& m_Counts;
};

} // namespace

TEST(ApplicationHeadlessTest, LayersAttachReceiveEventsAndDetach)
{
    Core::ApplicationSpecification spec;
    spec.Headless = true;
    HeadlessLayerCounts counts;
    {
        Core::Application app(spec);
        app.pushLayer<HeadlessCountingLayer>(counts);
        EXPECT_EQ(counts.attached, 1);

        Core::WindowCloseEvent event;
        app.raiseEvent(event);
        EXPECT_EQ(counts.events, 1);

        app.detachAllLayers();
        EXPECT_EQ(counts.detached, 1);
    }
    EXPECT_EQ(counts.detached, 1); // Not detached a second time by the destructor
}

namespace
{

/// Logs "<name> exiting" for AppExitingEvent and "<name> detach" for onDetach(), in order (#4590).
class ExitOrderLayer : public Core::Layer
{
  public:
    ExitOrderLayer(std::string name, std::vector<std::string>& log) : Layer(name), m_Name(std::move(name)), m_Log(log)
    {}

    void onEvent(Core::Event& event) override
    {
        if (event.getEventType() == Core::EventType::AppExiting)
        {
            m_Log.push_back(m_Name + " exiting");
        }
    }
    void onDetach() override
    {
        m_Log.push_back(m_Name + " detach");
    }

  private:
    std::string m_Name;
    std::vector<std::string>& m_Log;
};

} // namespace

// #4590: every layer hears AppExitingEvent before the first one detaches, so a layer can get out of the way (the
// window hidden) and start its stops before any onDetach() waits on a thread.
TEST(ApplicationHeadlessTest, EveryLayerHearsAppExitingBeforeAnyDetaches)
{
    Core::ApplicationSpecification spec;
    spec.Headless = true;
    std::vector<std::string> log;
    Core::Application app(spec);
    app.pushLayer<ExitOrderLayer>("bottom", log);
    app.pushLayer<ExitOrderLayer>("top", log);

    app.detachAllLayers();
    EXPECT_EQ(log, (std::vector<std::string>{"top exiting", "bottom exiting", "top detach", "bottom detach"}));
}

namespace
{

/// A layer whose onEvent() throws something that is not a std::exception (#1395).
class ThrowingNonStdLayer : public Core::Layer
{
  public:
    ThrowingNonStdLayer() : Layer("ThrowingNonStdLayer")
    {}

    void onEvent(Core::Event& /*event*/) override
    {
        throw 42; // NOLINT(hicpp-exception-baseclass,bugprone-std-exception-baseclass) - what is under test: a throw no std::exception handler catches
    }
};

} // namespace

TEST(ApplicationHeadlessTest, ALayerThrowingANonStdExceptionDoesNotStopTheOthers)
{
    // #1395: guardLayerCall()'s catch (...) -- logged as an unknown exception, the next layer still runs.
    Core::ApplicationSpecification spec;
    spec.Headless = true;
    HeadlessLayerCounts counts;
    Core::Application app(spec);
    app.pushLayer<HeadlessCountingLayer>(counts);
    app.pushLayer<ThrowingNonStdLayer>();
    Core::WindowCloseEvent event;
    EXPECT_NO_THROW(app.raiseEvent(event));
    EXPECT_EQ(counts.events, 1);
    app.detachAllLayers();
}

TEST(ApplicationHeadlessTest, InvalidWindowDimensionsFallBackToTheDefaults)
{
    Core::ApplicationSpecification spec;
    spec.Headless = true;
    spec.Width = 0;
    spec.Height = -5;
    const Core::Application app(spec);
    EXPECT_FALSE(app.hasWindow());
}

TEST(ApplicationHeadlessTest, ResizePerfTracingCanBeTurnedOnFromTheEnvironment)
{
    // TASKSMACK_TRACE_RESIZE_PERF: the trace's clock anchor is logged at construction.
    ASSERT_EQ(SDL_setenv_unsafe("TASKSMACK_TRACE_RESIZE_PERF", "1", 1), 0);
    {
        Core::ApplicationSpecification spec;
        spec.Headless = true;
        const Core::Application app(spec);
        EXPECT_EQ(&Core::Application::get(), &app);
    }
    SDL_unsetenv_unsafe("TASKSMACK_TRACE_RESIZE_PERF");
}

TEST(ApplicationHeadlessTest, SetInstanceRefusesASecondOwnedInstance)
{
    Core::ApplicationSpecification spec;
    spec.Headless = true;
    auto first = std::make_unique<Core::Application>(spec);
    auto second = std::make_unique<Core::Application>(spec);
    Core::Application::setInstance(std::move(first));
    EXPECT_THROW(Core::Application::setInstance(std::move(second)), std::logic_error);
    Core::Application::setInstance(nullptr);
}

// =============================================================================
// FramePacing Tests (pure decision logic extracted from Application::run())
// =============================================================================

TEST(FramePacingTest, ShouldBreakEventDrainWhenBudgetExceeded)
{
    EXPECT_TRUE(Core::FramePacing::computeShouldBreakEventDrain(8.0, 8.0));
    EXPECT_TRUE(Core::FramePacing::computeShouldBreakEventDrain(9.0, 8.0));
    EXPECT_FALSE(Core::FramePacing::computeShouldBreakEventDrain(7.9, 8.0));
}

TEST(FramePacingTest, IsInteractingWhenAnyReasonPresent)
{
    EXPECT_TRUE(Core::FramePacing::computeIsInteracting(true, false, 0));
    EXPECT_TRUE(Core::FramePacing::computeIsInteracting(false, true, 0));
    EXPECT_TRUE(Core::FramePacing::computeIsInteracting(false, false, 1));
    EXPECT_FALSE(Core::FramePacing::computeIsInteracting(false, false, 0));
}

TEST(FramePacingTest, FrameDeltaStaysExactAtLargeUptime)
{
    // #1038: at 2^18 s (about three days) of uptime a float clock's spacing is ~31 ms, so a 16 ms
    // frame read as 0 or ~31 ms. The double clock from nanosecond ticks keeps it at 16 ms.
    constexpr std::uint64_t NS_PER_SECOND = 1'000'000'000;
    constexpr std::uint64_t uptimeNs = (std::uint64_t{1} << 18U) * NS_PER_SECOND;
    constexpr std::uint64_t frameNs = 16'000'000;

    const double previous = Core::FramePacing::ticksNsToSeconds(uptimeNs);
    const double current = Core::FramePacing::ticksNsToSeconds(uptimeNs + frameNs);
    EXPECT_NEAR(Core::FramePacing::frameDeltaSeconds(previous, current, 0.1F), 0.016F, 1.0e-6F);

    // The same reading through a float clock, for contrast: the delta is quantised away from 16 ms.
    const auto floatPrevious = static_cast<float>(previous);
    const auto floatCurrent = static_cast<float>(current);
    EXPECT_GT(std::abs((floatCurrent - floatPrevious) - 0.016F), 0.01F);

    // Still capped at the maximum delta.
    EXPECT_FLOAT_EQ(Core::FramePacing::frameDeltaSeconds(previous, previous + 5.0, 0.1F), 0.1F);
}

TEST(FramePacingTest, FrameIntervalIsNotCappedLikeTheAnimationDelta)
{
    // #1152: a 150 ms frame is 150 ms for the FPS readout, though animation still sees at most 100 ms.
    EXPECT_FLOAT_EQ(Core::FramePacing::frameDeltaSeconds(10.0, 10.15, 0.1F), 0.1F);
    EXPECT_NEAR(Core::FramePacing::frameIntervalSeconds(10.0, 10.15), 0.15, 1e-9);
    // A clock read out of order is a zero interval, not a negative one.
    EXPECT_DOUBLE_EQ(Core::FramePacing::frameIntervalSeconds(10.0, 9.0), 0.0);
}

TEST(FramePacingTest, FrameWaitHoldsASteadyRateWhateverTheInput)
{
    // #1037: frames start once per period. The wait is the rest of the period since the last frame
    // started, so a frame that took 5 ms waits about 11.7 ms at 60 FPS.
    constexpr double PERIOD = 1.0 / 60.0;
    EXPECT_NEAR(Core::FramePacing::computeFrameWaitSeconds(0.005, PERIOD), PERIOD - 0.005, 1e-12);
    // A frame that already took the whole period (a 60 Hz vsync swap, or a slow frame) waits nothing.
    EXPECT_DOUBLE_EQ(Core::FramePacing::computeFrameWaitSeconds(PERIOD, PERIOD), 0.0);
    EXPECT_DOUBLE_EQ(Core::FramePacing::computeFrameWaitSeconds(0.040, PERIOD), 0.0);
}

TEST(FramePacingTest, ALowerRequestedRateGivesALongerWait)
{
    // #1125: a slowly scrolling chart asks for fewer frames than a NowBar easing to a new sample.
    constexpr double REFRESH = 60.0;
    const double slowPeriod = Core::FramePacing::framePeriodSeconds(REFRESH, 30.0);
    const double fastPeriod = Core::FramePacing::framePeriodSeconds(REFRESH, 60.0);
    EXPECT_GT(slowPeriod, fastPeriod);
    EXPECT_GT(Core::FramePacing::computeFrameWaitSeconds(0.005, slowPeriod), Core::FramePacing::computeFrameWaitSeconds(0.005, fastPeriod));
}

TEST(FramePacingTest, AnimationRateIdlesWhenTheMotionNeedsNoMoreThanTheIdleRate)
{
    constexpr double IDLE = 20.0;
    constexpr double MAX = 60.0;
    // Nothing moved visibly: the idle path.
    EXPECT_DOUBLE_EQ(Core::FramePacing::computeAnimationRate(0.0, IDLE, MAX), 0.0);
    // #1125: a 300 s chart 1000 px wide scrolls ~3.3 px/s, needing ~6.7 fps at half a pixel per
    // frame -- the idle rate already covers it, so it is not paced at 60 fps any more.
    const double slowChartFps = Core::AnimationRequest::framesPerSecondForMotion(1000.0 / 300.0);
    EXPECT_NEAR(slowChartFps, 6.667, 1e-3);
    EXPECT_DOUBLE_EQ(Core::FramePacing::computeAnimationRate(slowChartFps, IDLE, MAX), 0.0);
    EXPECT_DOUBLE_EQ(Core::FramePacing::computeAnimationRate(IDLE, IDLE, MAX), 0.0);
    // Faster motion is paced at what it needs, up to the cap.
    EXPECT_DOUBLE_EQ(Core::FramePacing::computeAnimationRate(33.0, IDLE, MAX), 33.0);
    EXPECT_DOUBLE_EQ(Core::FramePacing::computeAnimationRate(500.0, IDLE, MAX), MAX);
    EXPECT_DOUBLE_EQ(Core::FramePacing::computeAnimationRate(Core::AnimationRequest::FULL_RATE, IDLE, MAX), MAX);
}

TEST(FramePacingTest, HiddenWindowsGetNoPacedFrames)
{
    // #1125: an occluded (or minimized) window is not animated, whatever asked; it takes the hidden
    // idle sleep instead.
    EXPECT_DOUBLE_EQ(Core::FramePacing::computeFrameRateCap(60.0, false, true, 60.0), 0.0);
    EXPECT_DOUBLE_EQ(Core::FramePacing::computeFrameRateCap(60.0, true, true, 60.0), 0.0);
    EXPECT_EQ(Core::FramePacing::computeIdlePeriodMs({.requestedFps = 60.0, .isHidden = true},
                                                     {.idleMs = 50, .hiddenMs = 200, .staticFloorMs = 500}),
              200);
    // Visible, the animation rate applies.
    EXPECT_DOUBLE_EQ(Core::FramePacing::computeFrameRateCap(33.0, false, false, 60.0), 33.0);
    EXPECT_DOUBLE_EQ(Core::FramePacing::computeFrameRateCap(0.0, false, false, 60.0), 0.0);
}

TEST(FramePacingTest, InputDrivenFramesAreCapped)
{
    // #1153: input with nothing animating used to render with no wait at all -- the display rate
    // with vsync, unbounded without. Now it is capped at the full frame rate.
    EXPECT_DOUBLE_EQ(Core::FramePacing::computeFrameRateCap(0.0, true, false, 60.0), 60.0);
    // Input never slows an animation down (#1037: a steady rate whatever the input).
    EXPECT_DOUBLE_EQ(Core::FramePacing::computeFrameRateCap(33.0, true, false, 60.0), 60.0);
    // With vsync off (an interaction, or vsync disabled) a 1 ms frame at 144 Hz waits out the period.
    const double period = Core::FramePacing::framePeriodSeconds(144.0, 60.0);
    EXPECT_GT(Core::FramePacing::computeFrameWaitSeconds(0.001, period), 0.0);
}

TEST(FramePacingTest, FramePeriodIsAWholeNumberOfRefreshes)
{
    // #1126: a fixed 1/60 s period gave one/two vblank gaps at 75 Hz and two/three at 144 Hz. The
    // period is now a whole number of refreshes, n = max(1, floor(refresh / 60)) -- never slower than
    // the target (#1281 review).
    struct Case
    {
        double refreshHz;
        int vblanks;
    };
    for (const Case c : {
             Case{.refreshHz = 60.0, .vblanks = 1},
             Case{.refreshHz = 75.0, .vblanks = 1},
             Case{.refreshHz = 120.0, .vblanks = 2},
             Case{.refreshHz = 144.0, .vblanks = 2},
             Case{.refreshHz = 165.0, .vblanks = 2},
             Case{.refreshHz = 240.0, .vblanks = 4},
             Case{.refreshHz = 30.0, .vblanks = 1},
         })
    {
        SCOPED_TRACE(c.refreshHz);
        EXPECT_EQ(Core::FramePacing::vblanksPerFrame(c.refreshHz, 60.0), c.vblanks);
        const double refreshPeriod = 1.0 / c.refreshHz;
        const double period = Core::FramePacing::framePeriodSeconds(c.refreshHz, 60.0);
        const double multiple = period / refreshPeriod;
        EXPECT_NEAR(multiple, std::round(multiple), 1e-9);
        EXPECT_NEAR(multiple, static_cast<double>(c.vblanks), 1e-9);
    }
    // The display rate itself (a move/resize cap) is one refresh.
    EXPECT_EQ(Core::FramePacing::vblanksPerFrame(144.0, Core::AnimationRequest::FULL_RATE), 1);
    EXPECT_NEAR(Core::FramePacing::framePeriodSeconds(144.0, Core::AnimationRequest::FULL_RATE), 1.0 / 144.0, 1e-12);
}

TEST(FramePacingTest, CadenceIsNeverSlowerThanTheTarget)
{
    // #1281 review: rounding picked 3 refreshes (20 FPS) for a 21 FPS motion request at 60 Hz, and
    // 55 FPS for a 60 FPS target at 165 Hz, breaking the half-pixel-per-frame and request contracts.
    for (const double refreshHz : {59.94, 60.0, 75.0, 120.0, 144.0, 165.0, 240.0})
    {
        for (const double target : {7.0, 20.0, 21.0, 30.0, 45.0, 60.0, 61.0})
        {
            SCOPED_TRACE(::testing::Message() << refreshHz << " Hz, target " << target);
            const double period = Core::FramePacing::framePeriodSeconds(refreshHz, target);
            if (target > refreshHz)
            {
                // Faster than the display: one refresh per frame is the most it can show.
                EXPECT_NEAR(period, 1.0 / refreshHz, 1e-12);
                continue;
            }
            EXPECT_LE(period, (1.0 / target) + 1e-9) << "paced slower than requested";
        }
    }
    EXPECT_EQ(Core::FramePacing::vblanksPerFrame(60.0, 21.0), 2);  // 30 FPS, not 20
    EXPECT_EQ(Core::FramePacing::vblanksPerFrame(165.0, 60.0), 2); // 82.5 FPS, not 55
    EXPECT_EQ(Core::FramePacing::vblanksPerFrame(120.0, 60.0), 2); // exact ratios unaffected
}

TEST(FramePacingTest, VsyncPacedFramesPresentEveryNthRefresh)
{
    // #1281 review: simulate several consecutive frames with a vsync-blocking swap. Each frame starts
    // no sooner than one period after the previous start (and not before its swap returned), renders
    // for a fraction of a refresh, then presents at the next vblank. The gaps between presents must
    // all be exactly n refreshes; a period of n - 0.5 refreshes gave alternating one/two-refresh gaps.
    for (const double refreshHz : {120.0, 144.0, 165.0, 240.0})
    {
        SCOPED_TRACE(refreshHz);
        const int vblanks = Core::FramePacing::vblanksPerFrame(refreshHz, 60.0);
        const double refresh = 1.0 / refreshHz;
        const double period = Core::FramePacing::framePeriodSeconds(refreshHz, 60.0);
        const double phase = 0.37 * refresh; // vblanks at phase + k * refresh
        const double renderTime = 0.25 * refresh;
        const auto nextVblankIndex = [&](double t)
        {
            return static_cast<long long>(std::ceil((t - phase) / refresh));
        };

        double start = 0.0;
        long long previousPresent = -1;
        for (int frame = 0; frame < 24; ++frame)
        {
            const long long present = nextVblankIndex(start + renderTime);
            const double swapReturn = phase + (static_cast<double>(present) * refresh);
            if (frame > 2) // after the first frames settle onto the vblank phase
            {
                EXPECT_EQ(present - previousPresent, vblanks) << "frame " << frame;
            }
            previousPresent = present;
            start = std::max(start + period, swapReturn);
        }
    }
    // One refresh per frame: the swap itself takes the period, so the period is only a cap.
    EXPECT_NEAR(Core::FramePacing::framePeriodSeconds(60.0, 60.0), 1.0 / 60.0, 1e-12);
}

TEST(FramePacingTest, UnknownRefreshRateFallsBack)
{
    EXPECT_DOUBLE_EQ(Core::FramePacing::effectiveRefreshHz(0.0, 60.0), 60.0); // SDL: unspecified
    EXPECT_DOUBLE_EQ(Core::FramePacing::effectiveRefreshHz(-1.0, 60.0), 60.0);
    EXPECT_DOUBLE_EQ(Core::FramePacing::effectiveRefreshHz(std::numeric_limits<double>::quiet_NaN(), 60.0), 60.0);
    EXPECT_DOUBLE_EQ(Core::FramePacing::effectiveRefreshHz(std::numeric_limits<double>::infinity(), 60.0), 60.0);
    EXPECT_DOUBLE_EQ(Core::FramePacing::effectiveRefreshHz(143.98, 60.0), 143.98);
    // With no refresh rate at all the period is the plain target period.
    EXPECT_NEAR(Core::FramePacing::framePeriodSeconds(0.0, 60.0), 1.0 / 60.0, 1e-12);
}

TEST(AnimationRequestTest, ConsumeReportsTheHighestRequestedRateAndClears)
{
    static_cast<void>(Core::AnimationRequest::consume()); // start clear
    EXPECT_DOUBLE_EQ(Core::AnimationRequest::consume(), 0.0);
    Core::AnimationRequest::request(12.0);
    Core::AnimationRequest::request(40.0);
    Core::AnimationRequest::request(25.0); // several requests in one frame keep the highest
    EXPECT_DOUBLE_EQ(Core::AnimationRequest::consume(), 40.0);
    EXPECT_DOUBLE_EQ(Core::AnimationRequest::consume(), 0.0);
    // Non-positive and NaN rates ask for nothing.
    Core::AnimationRequest::request(0.0);
    Core::AnimationRequest::request(-5.0);
    Core::AnimationRequest::request(std::numeric_limits<double>::quiet_NaN());
    EXPECT_DOUBLE_EQ(Core::AnimationRequest::consume(), 0.0);
    // The unparameterised request asks for the full rate.
    Core::AnimationRequest::request();
    EXPECT_DOUBLE_EQ(Core::AnimationRequest::consume(), Core::AnimationRequest::FULL_RATE);
}

TEST(AnimationRequestTest, MotionRateKeepsMovementUnderHalfAPixelPerFrame)
{
    // #1125: 30 px/s needs 60 frames a second to move at most half a pixel per frame.
    EXPECT_DOUBLE_EQ(Core::AnimationRequest::framesPerSecondForMotion(30.0), 60.0);
    EXPECT_DOUBLE_EQ(Core::AnimationRequest::framesPerSecondForMotion(30.0) * Core::AnimationRequest::MAX_MOTION_PIXELS_PER_FRAME, 30.0);
    EXPECT_DOUBLE_EQ(Core::AnimationRequest::framesPerSecondForMotion(0.0), 0.0);
    EXPECT_DOUBLE_EQ(Core::AnimationRequest::framesPerSecondForMotion(-3.0), 0.0);
    EXPECT_DOUBLE_EQ(Core::AnimationRequest::framesPerSecondForMotion(std::numeric_limits<double>::quiet_NaN()), 0.0);
    static_cast<void>(Core::AnimationRequest::consume());
    Core::AnimationRequest::requestForMotion(5.0);
    EXPECT_DOUBLE_EQ(Core::AnimationRequest::consume(), 10.0);
}

TEST(AnimationRequestTest, EasingRateKeepsStepsUnderTheEasingTolerance)
{
    // #2626: an ease (a NowBar's fill, a rescaling axis) may step MAX_EASING_PIXELS_PER_FRAME a frame.
    // 80 px/s is the fastest ease the 20 fps idle path covers; anything slower asks for no more.
    constexpr double IDLE = 20.0;
    constexpr double MAX = 60.0;
    EXPECT_DOUBLE_EQ(Core::AnimationRequest::framesPerSecondForEasing(80.0), IDLE);
    EXPECT_DOUBLE_EQ(Core::FramePacing::computeAnimationRate(Core::AnimationRequest::framesPerSecondForEasing(30.0), IDLE, MAX), 0.0);
    // At half a pixel a frame the same 30 px/s settle asked for 60 fps: the idle-fps regression.
    EXPECT_DOUBLE_EQ(Core::FramePacing::computeAnimationRate(Core::AnimationRequest::framesPerSecondForMotion(30.0), IDLE, MAX), MAX);
    // A fast ease still gets the full animation rate.
    EXPECT_DOUBLE_EQ(Core::FramePacing::computeAnimationRate(Core::AnimationRequest::framesPerSecondForEasing(400.0), IDLE, MAX), MAX);
    // The tolerance is a parameter of the motion rate; a non-positive one asks for nothing.
    EXPECT_DOUBLE_EQ(Core::AnimationRequest::framesPerSecondForMotion(30.0, 4.0), 7.5);
    EXPECT_DOUBLE_EQ(Core::AnimationRequest::framesPerSecondForMotion(30.0, 0.0), 0.0);
    EXPECT_DOUBLE_EQ(Core::AnimationRequest::framesPerSecondForEasing(0.0), 0.0);
    EXPECT_DOUBLE_EQ(Core::AnimationRequest::framesPerSecondForEasing(std::numeric_limits<double>::quiet_NaN()), 0.0);
    EXPECT_EQ(Core::AnimationRequest::framesPerSecondForEasing(std::numeric_limits<double>::infinity()),
              std::numeric_limits<double>::infinity());
    static_cast<void>(Core::AnimationRequest::consume());
    Core::AnimationRequest::requestForEasing(100.0);
    EXPECT_DOUBLE_EQ(Core::AnimationRequest::consume(), 25.0);
}

TEST(FramePacingTest, IsWithinInteractionGrace)
{
    EXPECT_TRUE(Core::FramePacing::isWithinInteractionGrace(1.0, 1.5));
    EXPECT_FALSE(Core::FramePacing::isWithinInteractionGrace(1.5, 1.5));
    EXPECT_FALSE(Core::FramePacing::isWithinInteractionGrace(2.0, 1.5));
}

TEST(FramePacingTest, VsyncTransitionDisablesOnInteractionStartWhenSpecRequestsVsync)
{
    EXPECT_EQ(Core::FramePacing::computeVsyncTransition(false, true, true, false), Core::FramePacing::VsyncTransition::Disable);
}

TEST(FramePacingTest, VsyncTransitionNoChangeOnInteractionStartWhenSpecDoesNotRequestVsync)
{
    EXPECT_EQ(Core::FramePacing::computeVsyncTransition(false, true, false, false), Core::FramePacing::VsyncTransition::NoChange);
}

TEST(FramePacingTest, VsyncTransitionRestoresOnInteractionEndWhenPreviouslyDisabled)
{
    EXPECT_EQ(Core::FramePacing::computeVsyncTransition(true, false, true, true), Core::FramePacing::VsyncTransition::Restore);
}

TEST(FramePacingTest, VsyncTransitionNoChangeOnInteractionEndWhenNotPreviouslyDisabled)
{
    EXPECT_EQ(Core::FramePacing::computeVsyncTransition(true, false, true, false), Core::FramePacing::VsyncTransition::NoChange);
}

TEST(FramePacingTest, VsyncTransitionNoChangeWhileInteractionStateUnchanged)
{
    EXPECT_EQ(Core::FramePacing::computeVsyncTransition(true, true, true, true), Core::FramePacing::VsyncTransition::NoChange);
    EXPECT_EQ(Core::FramePacing::computeVsyncTransition(false, false, true, false), Core::FramePacing::VsyncTransition::NoChange);
}

TEST(FramePacingTest, SkipRenderThisFrameWhenDrainExceedsBudgetAndNotMinimized)
{
    EXPECT_TRUE(Core::FramePacing::computeSkipRenderThisFrame(16.0, 16.0, false, 0, Core::FramePacing::MAX_CONSECUTIVE_SKIPPED_RENDERS));
    EXPECT_FALSE(Core::FramePacing::computeSkipRenderThisFrame(15.9, 16.0, false, 0, Core::FramePacing::MAX_CONSECUTIVE_SKIPPED_RENDERS));
}

TEST(FramePacingTest, SkipRenderThisFrameNeverSkipsWhileMinimized)
{
    EXPECT_FALSE(Core::FramePacing::computeSkipRenderThisFrame(1000.0, 16.0, true, 0, Core::FramePacing::MAX_CONSECUTIVE_SKIPPED_RENDERS));
}

// #1410: a sustained slow drain skips at most MAX_CONSECUTIVE_SKIPPED_RENDERS renders in a row, then a
// frame renders, however long every drain takes; the pattern repeats rather than freezing the display.
TEST(FramePacingTest, ConsecutiveSkippedRendersAreBounded)
{
    using Core::FramePacing::MAX_CONSECUTIVE_SKIPPED_RENDERS;
    static_assert(MAX_CONSECUTIVE_SKIPPED_RENDERS >= 1, "P3 must still be able to skip an isolated stall");

    constexpr double SLOW_DRAIN_MS = 40.0; // every drain overruns the 16 ms skip threshold
    constexpr int ITERATIONS = 30;
    std::uint32_t consecutive = 0;
    std::uint32_t longestRun = 0;
    int renders = 0;
    for (int i = 0; i < ITERATIONS; ++i)
    {
        SCOPED_TRACE(i);
        const bool skip =
            Core::FramePacing::computeSkipRenderThisFrame(SLOW_DRAIN_MS, 16.0, false, consecutive, MAX_CONSECUTIVE_SKIPPED_RENDERS);
        // Every N+1-th iteration renders: N skips, then a forced frame.
        EXPECT_EQ(skip, (i % static_cast<int>(MAX_CONSECUTIVE_SKIPPED_RENDERS + 1)) != static_cast<int>(MAX_CONSECUTIVE_SKIPPED_RENDERS));
        renders += skip ? 0 : 1;
        consecutive = Core::FramePacing::nextConsecutiveSkippedRenders(consecutive, skip, !skip);
        longestRun = std::max(longestRun, consecutive);
    }
    EXPECT_EQ(longestRun, MAX_CONSECUTIVE_SKIPPED_RENDERS);
    EXPECT_EQ(renders, ITERATIONS / static_cast<int>(MAX_CONSECUTIVE_SKIPPED_RENDERS + 1));
}

TEST(FramePacingTest, ConsecutiveSkipCountResetsOnAFrameAndHoldsThroughADeferredRender)
{
    using Core::FramePacing::nextConsecutiveSkippedRenders;
    EXPECT_EQ(nextConsecutiveSkippedRenders(0, true, false), 1U);
    EXPECT_EQ(nextConsecutiveSkippedRenders(1, true, false), 2U);
    EXPECT_EQ(nextConsecutiveSkippedRenders(2, false, true), 0U);
    // A wake that defers its render to the next iteration (#1409) neither skips nor renders.
    EXPECT_EQ(nextConsecutiveSkippedRenders(1, false, false), 1U);
}

TEST(FramePacingTest, RegularFrameRendersUnlessAlreadyDrawnSkippedDeferredByAWakeOrHidden)
{
    using Core::FramePacing::computeShouldRenderRegularFrame;
    EXPECT_TRUE(computeShouldRenderRegularFrame(false, false, false, false, false));
    EXPECT_FALSE(computeShouldRenderRegularFrame(true, false, false, false, false));
    EXPECT_FALSE(computeShouldRenderRegularFrame(false, true, false, false, false));
    EXPECT_FALSE(computeShouldRenderRegularFrame(false, false, true, false, false));
    // #3156: a hidden window that draws no frames at all.
    EXPECT_FALSE(computeShouldRenderRegularFrame(false, false, false, true, false));
    // #882: an iteration that holds its present during an interactive resize.
    EXPECT_FALSE(computeShouldRenderRegularFrame(false, false, false, false, true));
}

// #3156: a hidden window draws no frames and waits for the event that shows it again, a cloaked one
// polling sooner; before the first frame, and on a native Wayland minimize, frames go on.
TEST(FramePacingTest, AHiddenWindowDrawsNoFramesOnceItHasDrawnOne)
{
    using Core::FramePacing::computeHiddenWait;
    using Core::WindowVisibility::HiddenState;
    constexpr int EVENT_WAIT_MS = 1000;
    constexpr int CLOAKED_POLL_MS = 200;

    const auto hidden = computeHiddenWait(HiddenState::Hidden, true, EVENT_WAIT_MS, CLOAKED_POLL_MS);
    EXPECT_TRUE(hidden.drawsNoFrames);
    EXPECT_EQ(hidden.timeoutMs, EVENT_WAIT_MS);

    const auto cloaked = computeHiddenWait(HiddenState::Cloaked, true, EVENT_WAIT_MS, CLOAKED_POLL_MS);
    EXPECT_TRUE(cloaked.drawsNoFrames);
    EXPECT_EQ(cloaked.timeoutMs, CLOAKED_POLL_MS);

    EXPECT_FALSE(computeHiddenWait(HiddenState::Shown, true, EVENT_WAIT_MS, CLOAKED_POLL_MS).drawsNoFrames);
    EXPECT_FALSE(computeHiddenWait(HiddenState::MinimizedUnconfirmed, true, EVENT_WAIT_MS, CLOAKED_POLL_MS).drawsNoFrames);

    // Started hidden: the first frame publishes the Settings interval, so it is drawn whatever the state.
    for (const HiddenState state : {HiddenState::Shown, HiddenState::Hidden, HiddenState::Cloaked, HiddenState::MinimizedUnconfirmed})
    {
        EXPECT_FALSE(computeHiddenWait(state, false, EVENT_WAIT_MS, CLOAKED_POLL_MS).drawsNoFrames) << static_cast<int>(state);
    }
}

// #3156: the hidden waits are short enough for what has to keep happening without frames: the shown
// window's cloak re-check every WINDOW_CLOAK_RECHECK_INTERVAL, and a cloaked window's return noticed
// sooner than that.
TEST(FramePacingTest, TheHiddenWaitsAreNoLongerThanTheCloakRecheck)
{
    EXPECT_LE(Core::WINDOW_HIDDEN_WAIT_TIMEOUT, Core::WINDOW_CLOAK_RECHECK_INTERVAL);
    EXPECT_LT(Core::WINDOW_CLOAKED_POLL_INTERVAL, Core::WINDOW_HIDDEN_WAIT_TIMEOUT);
    EXPECT_GT(Core::WINDOW_CLOAKED_POLL_INTERVAL.count(), 0);
}

namespace
{

/// A scripted event source for drainEventsWithinBudget(): each queued event takes the given time to
/// poll and dispatch, on a fake millisecond clock.
struct FakeDrainSource
{
    std::vector<double> eventCostsMs;
    std::size_t next = 0;
    double clockMs = 0.0;
    int clockReads = 0;

    auto pollAndDispatch()
    {
        return [this]
        {
            if (next >= eventCostsMs.size())
            {
                return false;
            }
            clockMs += eventCostsMs[next++];
            return true;
        };
    }

    auto elapsedMs()
    {
        return [this]
        {
            ++clockReads;
            return clockMs;
        };
    }
};

} // namespace

// #1410: the budget is checked after every event. The drain used to check only every fourth event,
// so a single stalled poll early in a batch ran up to three more polls past the budget.
TEST(FramePacingTest, DrainChecksItsBudgetAfterEveryEvent)
{
    constexpr double BUDGET_MS = 8.0;
    struct Case
    {
        const char* name;
        std::vector<double> costsMs;
        std::uint32_t expectedEvents;
        bool expectedBudgetExceeded;
        double expectedMaxSingleMs;
    };
    const std::vector<Case> cases = {
        {
            .name = "first poll stalls",
            .costsMs = {9.0, 1.0, 1.0, 1.0, 1.0},
            .expectedEvents = 1,
            .expectedBudgetExceeded = true,
            .expectedMaxSingleMs = 9.0,
        },
        {
            .name = "second poll crosses",
            .costsMs = {1.0, 7.5, 1.0, 1.0},
            .expectedEvents = 2,
            .expectedBudgetExceeded = true,
            .expectedMaxSingleMs = 7.5,
        },
        {
            .name = "fifth poll crosses",
            .costsMs = {2.0, 2.0, 2.0, 1.0, 1.0, 1.0},
            .expectedEvents = 5,
            .expectedBudgetExceeded = true,
            .expectedMaxSingleMs = 2.0,
        },
        {
            .name = "fits the budget",
            .costsMs = {1.0, 1.0, 3.0},
            .expectedEvents = 3,
            .expectedBudgetExceeded = false,
            .expectedMaxSingleMs = 3.0,
        },
        {.name = "empty queue", .costsMs = {}, .expectedEvents = 0, .expectedBudgetExceeded = false, .expectedMaxSingleMs = 0.0},
    };
    for (const auto& testCase : cases)
    {
        SCOPED_TRACE(testCase.name);
        FakeDrainSource source{.eventCostsMs = testCase.costsMs};
        const auto result = Core::FramePacing::drainEventsWithinBudget(source.pollAndDispatch(), source.elapsedMs(), BUDGET_MS);
        EXPECT_EQ(result.eventCount, testCase.expectedEvents);
        EXPECT_EQ(result.budgetExceeded, testCase.expectedBudgetExceeded);
        EXPECT_DOUBLE_EQ(result.maxSingleEventMs, testCase.expectedMaxSingleMs);
        // One clock read per event handled, none for the empty poll that ends the drain.
        EXPECT_EQ(source.clockReads, static_cast<int>(testCase.expectedEvents));
    }
}

// #1409: a sequence through the loop's ordering (drain, idle wait, render) with the pure decisions
// Application::run() uses. A key pressed while the loop sleeps in the idle wait wakes it; the frame
// rendered after the wake must already show the key.
TEST(FramePacingTest, KeyDuringIdleWaitShowsInTheFirstFrameAfterTheWake)
{
    constexpr int KEY = 1;
    std::vector<int> queue;             // events not yet taken off the queue
    std::optional<int> idleWakeEvent;   // the event SDL_WaitEventTimeout() returned
    bool keyHandled = false;            // the UI state the key changes
    std::vector<bool> framesShowingKey; // one entry per rendered frame

    // One Application::run() iteration; @p keyArrivesDuringWait pushes the key while the loop waits.
    const auto iterate = [&](bool keyArrivesDuringWait)
    {
        const auto pollAndDispatch = [&]
        {
            int event = 0;
            if (idleWakeEvent.has_value())
            {
                event = *idleWakeEvent;
                idleWakeEvent.reset();
            }
            else if (!queue.empty())
            {
                event = queue.front();
                queue.erase(queue.begin());
            }
            else
            {
                return false;
            }
            keyHandled = keyHandled || (event == KEY);
            return true;
        };
        const auto drain = Core::FramePacing::drainEventsWithinBudget(pollAndDispatch, [] { return 0.0; }, 8.0);
        if (drain.eventCount == 0 && keyArrivesDuringWait)
        {
            idleWakeEvent = KEY; // the wait wakes on the key and takes it off the queue
        }
        if (Core::FramePacing::computeShouldRenderRegularFrame(idleWakeEvent.has_value(), false, false, false, false))
        {
            framesShowingKey.push_back(keyHandled);
        }
    };

    iterate(false); // an idle frame before the key
    ASSERT_EQ(framesShowingKey.size(), 1U);
    EXPECT_FALSE(framesShowingKey.back());

    iterate(true); // the key arrives during this iteration's idle wait: no frame of the old state
    EXPECT_EQ(framesShowingKey.size(), 1U);

    iterate(false); // drains the key, then renders
    ASSERT_EQ(framesShowingKey.size(), 2U);
    EXPECT_TRUE(framesShowingKey.back()) << "the first frame after the wake must reflect the key";
}

// #843: an input event restarts the input redraw grace; a drain without one leaves the deadline alone.
TEST(FramePacingTest, InputRestartsTheInputGraceAndOtherDrainsLeaveIt)
{
    using Core::FramePacing::computeInputRedrawUntil;
    constexpr double GRACE = 0.2;
    EXPECT_DOUBLE_EQ(computeInputRedrawUntil(10.0, 1, 0.0, GRACE), 10.2);
    EXPECT_DOUBLE_EQ(computeInputRedrawUntil(10.0, 3, 0.0, GRACE), 10.2) << "several events in one drain: one deadline";
    EXPECT_DOUBLE_EQ(computeInputRedrawUntil(10.05, 0, 10.2, GRACE), 10.2) << "no input: the running grace stands";
    EXPECT_DOUBLE_EQ(computeInputRedrawUntil(10.15, 1, 10.2, GRACE), 10.35) << "more input extends it from now";
    EXPECT_DOUBLE_EQ(computeInputRedrawUntil(30.0, 0, 10.2, GRACE), 10.2) << "an expired deadline stays expired";
}

// #843: the loop's pacing decisions in order, over the frames after one wheel event. The frame the
// event wakes is paced as input (#1153) as before; the frames that follow, in which ImGui finishes
// reacting (a popup drawn the frame after it opens, a tab's content the frame after the click), now
// stay at the input rate through the grace instead of dropping to the idle wait, and the idle wait
// resumes once it ends. A hidden window takes the idle path throughout (#1125).
TEST(FramePacingTest, InputKeepsTheFullFrameRateThroughItsGraceThenIdles)
{
    constexpr double GRACE = 0.2;
    constexpr double IDLE_FPS = 20.0;
    constexpr double MAX_FPS = 60.0;
    constexpr double NO_MOTION = 0.0; // nothing on screen asked for animation frames
    double inputRedrawUntil = 0.0;

    // One Application::run() iteration's pacing: the frame-rate cap for the regular frame, 0 = idle wait.
    const auto paceFrame = [&](double nowSeconds, std::uint32_t inputEvents, bool hadEvents, bool isHidden)
    {
        inputRedrawUntil = Core::FramePacing::computeInputRedrawUntil(nowSeconds, inputEvents, inputRedrawUntil, GRACE);
        const bool inputGraceActive = Core::FramePacing::isWithinInteractionGrace(nowSeconds, inputRedrawUntil);
        const double animationFps = Core::FramePacing::computeAnimationRate(NO_MOTION, IDLE_FPS, MAX_FPS);
        return Core::FramePacing::computeFrameRateCap(animationFps, hadEvents || inputGraceActive, isHidden, MAX_FPS);
    };

    EXPECT_DOUBLE_EQ(paceFrame(1.0, 0, false, false), 0.0) << "idle before any input";
    EXPECT_DOUBLE_EQ(paceFrame(1.05, 1, true, false), MAX_FPS) << "the wheel event's own frame";
    EXPECT_DOUBLE_EQ(paceFrame(1.07, 0, false, false), MAX_FPS) << "the follow-up frame: used to be the 50 ms idle wait";
    EXPECT_DOUBLE_EQ(paceFrame(1.20, 0, false, false), MAX_FPS) << "still inside the grace";
    EXPECT_DOUBLE_EQ(paceFrame(1.25, 0, false, false), 0.0) << "the grace ended: back to the idle wait";

    EXPECT_DOUBLE_EQ(paceFrame(2.0, 1, true, true), 0.0) << "hidden: no paced frames even for input (#1125)";
    EXPECT_DOUBLE_EQ(paceFrame(2.05, 0, false, true), 0.0) << "hidden: nor through the grace";
    EXPECT_DOUBLE_EQ(paceFrame(2.10, 0, false, false), MAX_FPS) << "shown again inside the grace: the input frames resume";
}

// #843: the grace paces input frames; it is not a move/resize interaction, so it never toggles vsync.
TEST(FramePacingTest, InputGraceIsNotAMoveResizeInteraction)
{
    // Input alone: no resize this drain, no resize grace, no resize event -> not interacting, whatever
    // the input grace says, so computeVsyncTransition() sees no interaction start.
    EXPECT_FALSE(Core::FramePacing::computeIsInteracting(false, false, 0));
    EXPECT_EQ(Core::FramePacing::computeVsyncTransition(false, false, true, false), Core::FramePacing::VsyncTransition::NoChange);
}

// #1450: waitForIdleEvent() polls once after a wait that times out, and only
// then.
TEST(FramePacingTest, IdleWaitPollsOnceAfterATimeout)
{
    struct Case
    {
        const char* name;
        bool waitWakes;
        bool eventQueuedAfterTimeout;
        Core::FramePacing::IdleWaitOutcome expected;
        int expectedPolls;
    };
    using enum Core::FramePacing::IdleWaitOutcome;
    const std::array<Case, 4> cases{
        {
            {.name = "woken", .waitWakes = true, .eventQueuedAfterTimeout = false, .expected = Woke, .expectedPolls = 0},
            {.name = "woken, more queued", .waitWakes = true, .eventQueuedAfterTimeout = true, .expected = Woke, .expectedPolls = 0},
            {
                .name = "timed out, queue empty",
                .waitWakes = false,
                .eventQueuedAfterTimeout = false,
                .expected = TimedOut,
                .expectedPolls = 1,
            },
            {
                .name = "timed out, event queued",
                .waitWakes = false,
                .eventQueuedAfterTimeout = true,
                .expected = PolledAfterTimeout,
                .expectedPolls = 1,
            },
        },
    };
    for (const auto& testCase : cases)
    {
        SCOPED_TRACE(testCase.name);
        constexpr int WAKE = 1;
        constexpr int QUEUED = 2;
        int event = 0;
        int polls = 0;
        const auto outcome = Core::FramePacing::waitForIdleEvent(
            event,
            [&](int& out)
            {
                if (testCase.waitWakes)
                {
                    out = WAKE;
                }
                return testCase.waitWakes;
            },
            [&](int& out)
            {
                ++polls;
                if (testCase.eventQueuedAfterTimeout)
                {
                    out = QUEUED;
                }
                return testCase.eventQueuedAfterTimeout;
            });
        EXPECT_EQ(outcome, testCase.expected);
        EXPECT_EQ(polls, testCase.expectedPolls);
        if (outcome == Woke)
        {
            EXPECT_EQ(event, WAKE);
        }
        else if (outcome == PolledAfterTimeout)
        {
            EXPECT_EQ(event, QUEUED);
        }
    }
}

// #1450: the loop's ordering (drain, idle wait, render) as in
// KeyDuringIdleWaitShowsInTheFirstFrameAfterTheWake, with the idle wait going
// through waitForIdleEvent() and a fake wait that times out while the key is
// queued: on X11 and Wayland a push from another thread can reach the queue
// without its wake reaching the wait in time. The frame after that wait must
// already show the key; it used to render without it, and the key was handled
// one frame later.
TEST(FramePacingTest, KeyQueuedDuringATimedOutIdleWaitShowsInTheNextFrame)
{
    constexpr int KEY = 1;
    std::vector<int> queue;             // events not yet taken off the queue
    std::optional<int> idleWakeEvent;   // the event the idle wait took off the queue
    bool keyHandled = false;            // the UI state the key changes
    std::vector<bool> framesShowingKey; // one entry per rendered frame
    int idleWaits = 0;

    const auto pollQueue = [&](int& event)
    {
        if (queue.empty())
        {
            return false;
        }
        event = queue.front();
        queue.erase(queue.begin());
        return true;
    };

    // One Application::run() iteration; @p keyQueuedWithoutWake pushes the key
    // during the idle wait, which still runs to its timeout.
    const auto iterate = [&](bool keyQueuedWithoutWake)
    {
        const auto pollAndDispatch = [&]
        {
            int event = 0;
            if (idleWakeEvent.has_value())
            {
                event = *idleWakeEvent;
                idleWakeEvent.reset();
            }
            else if (!pollQueue(event))
            {
                return false;
            }
            keyHandled = keyHandled || (event == KEY);
            return true;
        };
        const auto drain = Core::FramePacing::drainEventsWithinBudget(pollAndDispatch, [] { return 0.0; }, 8.0);
        if (drain.eventCount == 0)
        {
            ++idleWaits;
            int wakeEvent = 0;
            const auto outcome = Core::FramePacing::waitForIdleEvent(
                wakeEvent,
                [&](int& /*event*/)
                {
                    if (keyQueuedWithoutWake)
                    {
                        queue.push_back(KEY); // queued, but the wake never reaches the wait
                    }
                    return false; // timed out
                },
                pollQueue);
            if (outcome != Core::FramePacing::IdleWaitOutcome::TimedOut)
            {
                idleWakeEvent = wakeEvent;
            }
        }
        if (Core::FramePacing::computeShouldRenderRegularFrame(idleWakeEvent.has_value(), false, false, false, false))
        {
            framesShowingKey.push_back(keyHandled);
        }
    };

    iterate(false); // an idle frame before the key
    ASSERT_EQ(framesShowingKey.size(), 1U);
    EXPECT_FALSE(framesShowingKey.back());

    iterate(true);  // the key is queued during this iteration's idle wait, which
                    // times out
    iterate(false); // drains the key, then renders
    EXPECT_EQ(idleWaits, 2) << "the drain that takes the key must not wait again before rendering";
    ASSERT_GE(framesShowingKey.size(), 2U);
    EXPECT_TRUE(framesShowingKey[1]) << "the first frame after the timed-out wait must reflect the queued key";
    EXPECT_EQ(framesShowingKey.size(), 2U) << "a polled event skips one render, like a wake, and no more";
}

TEST(FramePacingTest, InteractionFrameRendersForANewSizeEventsOrAClientSideGeometryChange)
{
    using Core::FramePacing::computeShouldRenderInteractionFrame;
    // Arguments: needsResizeRedraw, forceInteractionRedraw (grace), hadEvents, geometryChangedLastFrame,
    // isHidden, skipRenderThisFrame.
    EXPECT_TRUE(computeShouldRenderInteractionFrame(true, false, true, false, false, false)) << "a new size";
    EXPECT_TRUE(computeShouldRenderInteractionFrame(true, true, true, false, false, false)) << "a new size within the grace";
    EXPECT_TRUE(computeShouldRenderInteractionFrame(false, true, true, false, false, false)) << "the grace, and events this drain";
    EXPECT_TRUE(computeShouldRenderInteractionFrame(false, true, false, true, false, false))
        << "the grace, and the title bar's drag or resize moved the window last frame";
    EXPECT_FALSE(computeShouldRenderInteractionFrame(false, false, true, true, false, false)) << "no interaction";
}

TEST(FramePacingTest, GraceIterationWithNothingNewPresentsNoFrameOfItsOwn)
{
    // #3511: the second frame of every programmatic resize, the same size and content 8 ms later.
    using Core::FramePacing::computeShouldRenderInteractionFrame;
    using Core::FramePacing::isDeferredInteractionFrame;
    EXPECT_FALSE(computeShouldRenderInteractionFrame(false, true, false, false, false, false));
    EXPECT_TRUE(isDeferredInteractionFrame(false, true, false, false, false, false));
    // Every other combination either renders or would not have rendered before either.
    EXPECT_FALSE(isDeferredInteractionFrame(true, true, false, false, false, false)) << "renders: a new size";
    EXPECT_FALSE(isDeferredInteractionFrame(false, true, true, false, false, false)) << "renders: events";
    EXPECT_FALSE(isDeferredInteractionFrame(false, true, false, true, false, false)) << "renders: geometry changed";
    EXPECT_FALSE(isDeferredInteractionFrame(false, false, false, false, false, false)) << "no grace: never rendered here";
    EXPECT_FALSE(isDeferredInteractionFrame(false, true, false, false, true, false)) << "hidden: never rendered here";
    EXPECT_FALSE(isDeferredInteractionFrame(false, true, false, false, false, true)) << "P3 skip: never rendered here";
}

TEST(FramePacingTest, InteractionFrameNeverRendersHiddenOrSkipped)
{
    using Core::FramePacing::computeShouldRenderInteractionFrame;
    EXPECT_FALSE(computeShouldRenderInteractionFrame(true, true, true, true, true, false)) << "hidden (#1125)";
    EXPECT_FALSE(computeShouldRenderInteractionFrame(true, true, true, true, false, true)) << "P3 skip (#1410)";
}

TEST(FramePacingTest, ProgrammaticResizeBurstPresentsOneFramePerSize)
{
    // #3511's run e2: a SetWindowPos every ~37 ms at 120 Hz. Each resize's drain renders its new size;
    // the iteration after it (no events, no client-side geometry change) used to present it again.
    using Core::FramePacing::computeShouldRenderInteractionFrame;
    int framesBefore = 0;
    int framesNow = 0;
    constexpr int RESIZES = 100;
    for (int resize = 0; resize < RESIZES; ++resize)
    {
        // The drain with the resize events.
        framesBefore += 1;
        framesNow += computeShouldRenderInteractionFrame(true, true, true, false, false, false) ? 1 : 0;
        // The next iteration, within the grace, with an empty queue: it waits for the next resize.
        framesBefore += 1;
        framesNow += computeShouldRenderInteractionFrame(false, true, false, false, false, false) ? 1 : 0;
    }
    EXPECT_EQ(framesBefore, 2 * RESIZES);
    EXPECT_EQ(framesNow, RESIZES);
}

TEST(FramePacingTest, AnimationDuringResizeGraceKeepsItsRateWhenTheInteractionFrameIsDeferred)
{
    // #3511 review: a grace iteration with nothing new defers its move/resize frame; a chart still easing
    // (AnimationRequest at 60 fps) must then get its paced frame, not the 20 fps idle wait.
    using namespace Core::FramePacing;
    constexpr double IDLE_FPS = 20.0;
    constexpr double MAX_FPS = 60.0;
    const double animationFps = computeAnimationRate(60.0, IDLE_FPS, MAX_FPS);
    const double cap = computeFrameRateCap(animationFps, false, false, MAX_FPS);
    const bool immediate = computeShouldRenderInteractionFrame(false, true, false, false, false, false);
    ASSERT_FALSE(immediate) << "the repeat is deferred";
    EXPECT_TRUE(computeUsesPacedRegularFrame(cap, immediate)) << "the animation keeps its paced frame";
    // With no animation and no input, the deferred iteration takes the idle wait.
    EXPECT_FALSE(
        computeUsesPacedRegularFrame(computeFrameRateCap(computeAnimationRate(0.0, IDLE_FPS, MAX_FPS), false, false, MAX_FPS), immediate));
}

TEST(FramePacingTest, InputGraceOverlappingResizeGraceKeepsTheInputRate)
{
    // A click during a resize's grace: its input grace (#843) paces the follow-up frames at the input rate.
    using namespace Core::FramePacing;
    constexpr double MAX_FPS = 60.0;
    const double inputGraceUntil = computeInputRedrawUntil(10.0, 1, 0.0, 0.2);
    const bool inputGraceActive = isWithinInteractionGrace(10.05, inputGraceUntil);
    ASSERT_TRUE(inputGraceActive);
    const double cap = computeFrameRateCap(0.0, inputGraceActive, false, MAX_FPS);
    const bool immediate = computeShouldRenderInteractionFrame(false, true, false, false, false, false);
    EXPECT_TRUE(computeUsesPacedRegularFrame(cap, immediate));
}

TEST(FramePacingTest, NoPacedRegularFrameAfterAMoveResizeFrame)
{
    // The move/resize frame already waited for the display rate: the regular frame isn't paced again
    // (computeShouldRenderRegularFrame() skips it anyway).
    using Core::FramePacing::computeUsesPacedRegularFrame;
    EXPECT_FALSE(computeUsesPacedRegularFrame(60.0, true));
    EXPECT_TRUE(computeUsesPacedRegularFrame(60.0, false));
    EXPECT_FALSE(computeUsesPacedRegularFrame(0.0, false)) << "no cap: the idle path";
}

namespace
{
// computeResizePresent()'s input with the shipping limits (#882).
[[nodiscard]] Core::FramePacing::ResizePresentInput
resizePresentInput(double nowSeconds, double lastSizeChangeSeconds, double lastFrameStartSeconds, bool frameOwed)
{
    return {
        .nowSeconds = nowSeconds,
        .lastSizeChangeSeconds = lastSizeChangeSeconds,
        .lastFrameStartSeconds = lastFrameStartSeconds,
        .frameOwed = frameOwed,
        .minIntervalSeconds = Core::FramePacing::RESIZE_PRESENT_MIN_INTERVAL_SECONDS,
        .burstWindowSeconds = Core::FramePacing::RESIZE_BURST_WINDOW_SECONDS,
    };
}
} // namespace

TEST(ResizePresentBoundTest, LimitsAreTheDocumentedOnes)
{
    // #882: at most 20 presents a second while the size changes, and the burst outlives one held interval.
    EXPECT_DOUBLE_EQ(Core::FramePacing::RESIZE_PRESENT_MIN_INTERVAL_SECONDS, 0.050);
    EXPECT_DOUBLE_EQ(Core::FramePacing::RESIZE_BURST_WINDOW_SECONDS, 0.100);
    EXPECT_GT(Core::FramePacing::RESIZE_BURST_WINDOW_SECONDS, Core::FramePacing::RESIZE_PRESENT_MIN_INTERVAL_SECONDS);
}

TEST(ResizePresentBoundTest, HoldsANewSizeThatComesSoonerThanTheMinimumIntervalAfterTheLastFrame)
{
    using namespace Core::FramePacing;
    // A SetWindowPos 16 ms after the frame for the previous size.
    EXPECT_EQ(computeResizePresent(resizePresentInput(10.016, 10.016, 10.0, false)), ResizePresent::Hold);
    EXPECT_EQ(computeResizePresent(resizePresentInput(10.049, 10.048, 10.0, true)), ResizePresent::Hold) << "still within the interval";
    // The interval has passed: the held frame is owed, and drawn at the size of the moment.
    EXPECT_EQ(computeResizePresent(resizePresentInput(10.051, 10.048, 10.0, true)), ResizePresent::PresentOwed);
    // A new size once the interval has passed renders as it always did.
    EXPECT_EQ(computeResizePresent(resizePresentInput(10.060, 10.060, 10.0, false)), ResizePresent::Unbounded);
}

TEST(ResizePresentBoundTest, AStableSizeNeverHoldsAFrame)
{
    // No starvation of normal frames: an animation or input frame 8 ms after the last one is held only
    // while the size is changing.
    using namespace Core::FramePacing;
    constexpr double NEVER = -std::numeric_limits<double>::infinity();
    EXPECT_EQ(computeResizePresent(resizePresentInput(10.008, NEVER, 10.0, false)), ResizePresent::Unbounded) << "never resized";
    EXPECT_EQ(computeResizePresent(resizePresentInput(10.008, 9.0, 10.0, false)), ResizePresent::Unbounded) << "resized a second ago";
    EXPECT_EQ(computeResizePresent(resizePresentInput(10.108, 10.0, 10.1, false)), ResizePresent::Unbounded)
        << "the burst window (100 ms) has passed since the last size change";
}

TEST(ResizePresentBoundTest, NoBoundWhereTheMinimumIntervalIsZero)
{
    // Wayland and X11 (Application::run()): a minimum interval of 0 never holds.
    using namespace Core::FramePacing;
    ResizePresentInput input = resizePresentInput(10.001, 10.001, 10.0, false);
    input.minIntervalSeconds = 0.0;
    EXPECT_EQ(computeResizePresent(input), ResizePresent::Unbounded);
}

TEST(ResizePresentBoundTest, HoldWaitEndsWhenTheOwedFrameIsDue)
{
    using Core::FramePacing::resizePresentHoldMs;
    // 34 ms left; the double arithmetic may land a hair above, which rounds up to 35, never down to 33.
    const int holdMs = resizePresentHoldMs(10.016, 10.0, 0.050);
    EXPECT_GE(holdMs, 34);
    EXPECT_LE(holdMs, 35);
    EXPECT_EQ(resizePresentHoldMs(10.0155, 10.0, 0.050), 35) << "34.5 ms left: rounded up, never short";
    EXPECT_EQ(resizePresentHoldMs(10.060, 10.0, 0.050), 0) << "the interval has passed";
    EXPECT_EQ(resizePresentHoldMs(10.2, 10.0, 0.050), 0) << "a late frame: no wait";
    EXPECT_EQ(resizePresentHoldMs(9.0, 10.0, 0.050), 50) << "a clock step back waits no longer than one interval";
}

TEST(ResizePresentBoundTest, BurstOfSizeChangesPresentsAtTheBoundedRateAndTheLastSizeAfterItSettles)
{
    // #3511's supervised run: a SetWindowPos every 16 ms, each a new size, for about 3 s (the stall came
    // at call 44). Before #882 every size presented; now at most one frame per 50 ms, each at the size
    // of the moment, and the last size presents once the burst stops.
    using namespace Core::FramePacing;
    constexpr int STEPS = 188;
    constexpr double STEP_SECONDS = 0.016;
    constexpr double START = 100.0;
    constexpr double NO_EVENT = std::numeric_limits<double>::infinity();
    const auto eventTime = [](int step)
    {
        return START + (step * STEP_SECONDS);
    };

    double now = START;
    double lastFrameStart = START - 1.0;
    double lastSizeChange = -std::numeric_limits<double>::infinity();
    bool owed = false;
    int nextStep = 0;
    int currentSize = 0;
    std::vector<double> presentTimes;
    std::vector<int> presentedSizes;
    int heldPresents = 0;
    // One loop iteration per event, or per end of a hold wait, like Application::run().
    for (int iteration = 0; iteration < 10 * STEPS && (nextStep < STEPS || owed); ++iteration)
    {
        bool newSize = false;
        if (nextStep < STEPS && eventTime(nextStep) <= now)
        {
            currentSize = ++nextStep;
            lastSizeChange = now;
            newSize = true;
        }
        const ResizePresent decision = computeResizePresent(resizePresentInput(now, lastSizeChange, lastFrameStart, owed));
        const bool wantsFrame =
            computeShouldRenderInteractionFrame(newSize || decision == ResizePresent::PresentOwed, true, newSize, false, false, false);
        const double nextEvent = (nextStep < STEPS) ? eventTime(nextStep) : NO_EVENT;
        if (decision == ResizePresent::Hold)
        {
            if (wantsFrame)
            {
                owed = true;
                ++heldPresents;
            }
            // The hold wait: the next event, or the end of the hold, whichever is first.
            const double holdEnd = now + (resizePresentHoldMs(now, lastFrameStart, RESIZE_PRESENT_MIN_INTERVAL_SECONDS) / 1000.0);
            now = std::min(holdEnd, nextEvent);
            continue;
        }
        if (wantsFrame)
        {
            lastFrameStart = now;
            owed = false;
            presentTimes.push_back(now);
            presentedSizes.push_back(currentSize);
        }
        if (nextEvent == NO_EVENT)
        {
            break;
        }
        now = nextEvent;
    }

    ASSERT_FALSE(presentTimes.empty());
    const double burstSeconds = (STEPS - 1) * STEP_SECONDS;
    EXPECT_LE(presentTimes.size(), static_cast<std::size_t>((burstSeconds / RESIZE_PRESENT_MIN_INTERVAL_SECONDS) + 2.0))
        << "at most one present per 50 ms while the size changes";
    EXPECT_LT(presentTimes.size(), static_cast<std::size_t>(STEPS / 2)) << "far fewer presents than sizes (one per size before)";
    EXPECT_GT(heldPresents, 0);
    for (std::size_t i = 1; i < presentTimes.size(); ++i)
    {
        const double gap = presentTimes[i] - presentTimes[i - 1];
        EXPECT_GE(gap, RESIZE_PRESENT_MIN_INTERVAL_SECONDS - 1e-9) << "present " << i;
        EXPECT_LE(gap, RESIZE_PRESENT_MIN_INTERVAL_SECONDS + STEP_SECONDS + 0.002)
            << "the content keeps following the drag: no present waits longer than one interval and a step, present " << i;
        EXPECT_GT(presentedSizes[i], presentedSizes[i - 1]) << "each present shows a newer size";
    }
    // The settle frame: the last size presents, no later than one interval after the frame before it.
    EXPECT_EQ(presentedSizes.back(), STEPS);
    EXPECT_FALSE(owed);
    EXPECT_LE(presentTimes.back() - eventTime(STEPS - 1), RESIZE_PRESENT_MIN_INTERVAL_SECONDS + 0.002);
}

TEST(ResizePresentBoundTest, AnIsolatedResizePresentsAtOnceAndOwesNothing)
{
    // A single SetWindowPos (or a maximize) after a quiet second: its frame renders at once, as before.
    using namespace Core::FramePacing;
    EXPECT_EQ(computeResizePresent(resizePresentInput(20.0, 20.0, 19.0, false)), ResizePresent::Unbounded);
    // The iteration after it, 8 ms later, with nothing new: held only as far as the regular frame goes;
    // no move/resize frame is wanted, so nothing is owed and no repeat is drawn later.
    using Core::FramePacing::computeShouldRenderInteractionFrame;
    EXPECT_EQ(computeResizePresent(resizePresentInput(20.008, 20.0, 20.0, false)), ResizePresent::Hold);
    EXPECT_FALSE(computeShouldRenderInteractionFrame(false, true, false, false, false, false));
    EXPECT_EQ(computeResizePresent(resizePresentInput(20.2, 20.0, 20.0, false)), ResizePresent::Unbounded);
}

TEST(FramePacingTest, ShouldSleepWhenIdleOutsideGracePeriod)
{
    EXPECT_TRUE(Core::FramePacing::computeShouldSleepWhenIdle(false, true));
}

TEST(FramePacingTest, ShouldSleepWhenIdleInsideGraceButGeometryUnchanged)
{
    EXPECT_TRUE(Core::FramePacing::computeShouldSleepWhenIdle(true, false));
}

TEST(FramePacingTest, ShouldNotSleepWhenIdleInsideGraceWithGeometryChanged)
{
    EXPECT_FALSE(Core::FramePacing::computeShouldSleepWhenIdle(true, true));
}

TEST(FramePacingTest, IdleWaitIsMeasuredFromTheFrameStart)
{
    // #1276: the idle wait runs to 50 ms after the previous frame started, so an 8 ms frame waits 42
    // ms and the idle rate really is 20 FPS (a fixed 50 ms after the frame gave about 17).
    EXPECT_EQ(Core::FramePacing::computeIdleWaitMs(50, 0.008), 42);
    EXPECT_EQ(Core::FramePacing::computeIdleWaitMs(50, 0.0), 50);
    EXPECT_EQ(Core::FramePacing::computeIdleWaitMs(50, 0.0081), 42);  // rounded up, never short
    EXPECT_EQ(Core::FramePacing::computeIdleWaitMs(50, 0.075), 0);    // a slow frame: no wait
    EXPECT_EQ(Core::FramePacing::computeIdleWaitMs(200, 0.008), 192); // hidden: 5 FPS period
    EXPECT_EQ(Core::FramePacing::computeIdleWaitMs(500, 0.008), 492); // a static frame: the floor (#3156)
    EXPECT_EQ(Core::FramePacing::computeIdleWaitMs(50, -1.0), 50);    // a clock step back
}

// =============================================================================
// ResizePerfTrace Tests (pure accumulator/logging extracted from Application::run()'s
// optional resize-performance tracing; see Core/ResizePerfTrace.h)
// =============================================================================

TEST(ResizePerfTraceStatsTest, HasSamplesReflectsRecordedActivity)
{
    Core::ResizePerfTraceStats stats;
    EXPECT_FALSE(stats.hasSamples());

    stats.recordEventBatch(1, 0, 1.0, 1.0, false);
    EXPECT_TRUE(stats.hasSamples());
}

TEST(ResizePerfTraceStatsTest, HasSamplesTrueAfterFrameOnly)
{
    Core::ResizePerfTraceStats stats;
    stats.recordFrame(false, 1.0, 1.0, 1.0, 1.0);
    EXPECT_TRUE(stats.hasSamples());
}

TEST(ResizePerfTraceStatsTest, RecordEventBatchAccumulatesAndTracksMax)
{
    Core::ResizePerfTraceStats stats;
    stats.recordEventBatch(4, 1, 2.0, 1.5, false);
    stats.recordEventBatch(10, 3, 5.0, 6.0, true);

    EXPECT_EQ(stats.eventBatches, 2U);
    EXPECT_EQ(stats.drainedEvents, 14U);
    EXPECT_EQ(stats.resizeEvents, 4U);
    EXPECT_EQ(stats.maxEventsPerBatch, 10U);
    EXPECT_DOUBLE_EQ(stats.drainMs, 7.0);
    EXPECT_DOUBLE_EQ(stats.maxDrainMs, 5.0);
    EXPECT_DOUBLE_EQ(stats.maxSingleEventMs, 6.0);
    EXPECT_EQ(stats.p0BudgetCapHits, 1U) << "only the second batch fired p0";
}

TEST(ResizePerfTraceStatsTest, RecordFrameAccumulatesAndTracksMax)
{
    Core::ResizePerfTraceStats stats;
    stats.recordFrame(false, 1.0, 2.0, 0.5, 3.0);
    stats.recordFrame(true, 4.0, 1.0, 2.0, 9.0);

    EXPECT_EQ(stats.frames, 2U);
    EXPECT_EQ(stats.resizeFrames, 1U) << "only the second frame was a resize frame";
    EXPECT_DOUBLE_EQ(stats.updateMs, 5.0);
    EXPECT_DOUBLE_EQ(stats.maxUpdateMs, 4.0);
    EXPECT_DOUBLE_EQ(stats.renderMs, 3.0);
    EXPECT_DOUBLE_EQ(stats.maxRenderMs, 2.0);
    EXPECT_DOUBLE_EQ(stats.postRenderMs, 2.5);
    EXPECT_DOUBLE_EQ(stats.maxPostRenderMs, 2.0);
    EXPECT_DOUBLE_EQ(stats.swapMs, 12.0);
    EXPECT_DOUBLE_EQ(stats.maxSwapMs, 9.0);
    // Frame 1 total: 1.0+2.0+0.5+3.0=6.5; frame 2 total: 4.0+1.0+2.0+9.0=16.0.
    EXPECT_DOUBLE_EQ(stats.totalFrameMs, 22.5);
    EXPECT_DOUBLE_EQ(stats.maxTotalFrameMs, 16.0);
}

TEST(ResizePerfTraceStatsTest, RecordFrameAppendsPerPhaseSamples)
{
    Core::ResizePerfTraceStats stats;
    stats.recordFrame(false, 1.0, 2.0, 0.5, 3.0);
    stats.recordFrame(true, 4.0, 1.0, 2.0, 9.0);

    EXPECT_EQ(stats.updateSamplesMs.size(), 2U);
    EXPECT_EQ(stats.renderSamplesMs.size(), 2U);
    EXPECT_EQ(stats.postRenderSamplesMs.size(), 2U);
    EXPECT_EQ(stats.swapSamplesMs.size(), 2U);
    EXPECT_DOUBLE_EQ(stats.updateSamplesMs[1], 4.0);
    EXPECT_DOUBLE_EQ(stats.swapSamplesMs[0], 3.0);

    ASSERT_EQ(stats.totalFrameSamplesMs.size(), 2U);
    EXPECT_DOUBLE_EQ(stats.totalFrameSamplesMs[0], 6.5);
    EXPECT_DOUBLE_EQ(stats.totalFrameSamplesMs[1], 16.0);
}

TEST(ResizePerfTraceStatsTest, RecordEventBatchAppendsDrainSamples)
{
    Core::ResizePerfTraceStats stats;
    stats.recordEventBatch(4, 1, 2.0, 1.5, false);
    stats.recordEventBatch(10, 3, 5.0, 6.0, true);

    ASSERT_EQ(stats.drainSamplesMs.size(), 2U);
    EXPECT_DOUBLE_EQ(stats.drainSamplesMs[0], 2.0);
    EXPECT_DOUBLE_EQ(stats.drainSamplesMs[1], 5.0);
}

TEST(ResizePerfTraceStatsTest, ResetIntervalCountersClearsCountersButKeepsRollingSamples)
{
    Core::ResizePerfTraceStats stats;
    stats.recordEventBatch(4, 1, 2.0, 1.5, false);
    stats.inputEvents += 2;
    stats.recordFrame(true, 1.0, 2.0, 0.5, 3.0);

    stats.resetIntervalCounters();

    EXPECT_EQ(stats.eventBatches, 0U);
    EXPECT_EQ(stats.frames, 0U);
    EXPECT_EQ(stats.resizeFrames, 0U);
    EXPECT_EQ(stats.inputEvents, 0U) << "inputEvents is a per-interval count (#843)";
    EXPECT_DOUBLE_EQ(stats.drainMs, 0.0);
    EXPECT_DOUBLE_EQ(stats.updateMs, 0.0);
    EXPECT_DOUBLE_EQ(stats.maxDrainMs, 0.0);
    EXPECT_DOUBLE_EQ(stats.maxTotalFrameMs, 0.0);
    EXPECT_FALSE(stats.hasSamples()) << "hasSamples() reflects this interval's counters, which were reset";

    // Rolling sample windows survive the reset -- this is the whole point of the split.
    ASSERT_EQ(stats.drainSamplesMs.size(), 1U);
    EXPECT_DOUBLE_EQ(stats.drainSamplesMs[0], 2.0);
    ASSERT_EQ(stats.updateSamplesMs.size(), 1U);
    EXPECT_DOUBLE_EQ(stats.updateSamplesMs[0], 1.0);

    // A full aggregate reset (the interaction-transition path) clears everything, including
    // the rolling windows.
    stats = {};
    EXPECT_TRUE(stats.drainSamplesMs.empty());
    EXPECT_TRUE(stats.updateSamplesMs.empty());
}

TEST(ResizePerfTraceStatsTest, RollingSampleWindowIsCappedAtPercentileWindowSize)
{
    Core::ResizePerfTraceStats stats;
    const auto capacity = Core::ResizePerfTraceStats::PERCENTILE_WINDOW_SIZE;
    for (std::size_t i = 0; i < capacity + 50; ++i)
    {
        stats.recordEventBatch(1, 0, static_cast<double>(i), 0.0, false);
    }

    ASSERT_EQ(stats.drainSamplesMs.size(), capacity);
    // Oldest samples (0..49) should have been dropped; the window should now hold 50..(capacity+49).
    EXPECT_DOUBLE_EQ(stats.drainSamplesMs.front(), 50.0);
    EXPECT_DOUBLE_EQ(stats.drainSamplesMs.back(), static_cast<double>(capacity + 49));
}

// =============================================================================
// computePercentile Tests (nearest-rank percentile backing the p95/p99 figures in
// logResizePerfTraceSummary(); perf-plan #843 phase 0)
// =============================================================================

TEST(ComputePercentileTest, EmptyInputReturnsZero)
{
    EXPECT_DOUBLE_EQ(Core::computePercentile({}, 0.95), 0.0);
}

TEST(ComputePercentileTest, SingleValueReturnsThatValue)
{
    EXPECT_DOUBLE_EQ(Core::computePercentile({42.0}, 0.99), 42.0);
}

TEST(ComputePercentileTest, P100ReturnsMax)
{
    EXPECT_DOUBLE_EQ(Core::computePercentile({5.0, 1.0, 3.0, 2.0, 4.0}, 1.0), 5.0);
}

TEST(ComputePercentileTest, P0ReturnsMin)
{
    EXPECT_DOUBLE_EQ(Core::computePercentile({5.0, 1.0, 3.0, 2.0, 4.0}, 0.0), 1.0);
}

TEST(ComputePercentileTest, NearestRankOnHundredSortedValues)
{
    std::vector<double> samples;
    samples.reserve(100);
    for (int i = 1; i <= 100; ++i)
    {
        samples.push_back(static_cast<double>(i));
    }
    // Nearest-rank on 100 samples indexed 0..99: p95 -> index 94 (value 95), p99 -> index 98 (value 99).
    EXPECT_DOUBLE_EQ(Core::computePercentile(samples, 0.95), 95.0);
    EXPECT_DOUBLE_EQ(Core::computePercentile(samples, 0.99), 99.0);
}

TEST(ComputePercentileTest, NearestRankOnTenSortedValues)
{
    // A non-100-sized regression case: 100 samples happens to make floor(p*(n-1)) and the
    // correct nearest-rank formula (ceil(p*n)-1) agree, hiding a bug that only shows up at
    // other sample counts. For n=10, p95 must select rank ceil(0.95*10)=10 -> 1-indexed rank
    // 10 -> 0-indexed 9, i.e. the 10th (last) of 10 sorted values -- NOT index 8, which a
    // floor(p*(n-1)) formula would incorrectly select.
    const std::vector<double> samples = {1.0, 2.0, 3.0, 4.0, 5.0, 6.0, 7.0, 8.0, 9.0, 10.0};
    EXPECT_DOUBLE_EQ(Core::computePercentile(samples, 0.95), 10.0);
    EXPECT_DOUBLE_EQ(Core::computePercentile(samples, 0.99), 10.0);
    // p50 on 10 samples: ceil(5.0)=5 -> 0-indexed rank 4 -> value 5.
    EXPECT_DOUBLE_EQ(Core::computePercentile(samples, 0.50), 5.0);
}

TEST(ComputePercentileTest, OutOfRangePercentileIsClamped)
{
    const std::vector<double> samples = {1.0, 2.0, 3.0};
    EXPECT_DOUBLE_EQ(Core::computePercentile(samples, 2.0), 3.0);
    EXPECT_DOUBLE_EQ(Core::computePercentile(samples, -1.0), 1.0);
}

TEST(ResizePerfTraceStatsTest, LogSummaryIsNoopWhenNoSamples)
{
    const Core::ResizePerfTraceStats stats;
    EXPECT_NO_THROW(Core::logResizePerfTraceSummary(stats, "test-empty"));
}

TEST(ResizePerfTraceStatsTest, LogSummaryLogsWhenSamplesPresent)
{
    Core::ResizePerfTraceStats stats;
    stats.recordEventBatch(2, 1, 1.0, 1.0, false);
    stats.recordFrame(true, 1.0, 1.0, 1.0, 1.0);
    EXPECT_NO_THROW(Core::logResizePerfTraceSummary(stats, "test-populated"));
}

TEST(ResizePerfDurationStatsTest, StrictThresholdCountsRetainRareOutliers)
{
    Core::ResizePerfDurationStats stats;
    for (const double ms : {0.0, 100.0, 100.001, 250.0, 250.001, 2221.132})
    {
        stats.record(ms);
    }
    EXPECT_EQ(stats.count, 6U);
    EXPECT_EQ(stats.over100, 4U);
    EXPECT_EQ(stats.over250, 2U);
    EXPECT_DOUBLE_EQ(stats.maxMs, 2221.132);
}

TEST(ResizePerfLoopTimingTest, AccountsForWaitDrainTransitionAndUnmeasuredOverhead)
{
    const Core::ResizePerfLoopTiming timing{.drainMs = 8.0, .waitMs = 50.0, .vsyncMs = 2000.0, .frameMs = 5.0};
    EXPECT_DOUBLE_EQ(timing.otherMs(2070.0), 7.0);
    EXPECT_DOUBLE_EQ(timing.otherMs(2062.999), 0.0);
}

TEST(ResizePerfLoopTimingTest, AWaitPastItsOwnTimeoutReportsTheOverrun)
{
    // #3552's supervised run: an idle wait could ask for at most the 500 ms static floor, and took
    // 1,375.571 ms; the 875.571 ms past it were spent in SDL's message pump.
    Core::ResizePerfLoopTiming timing;
    timing.waitMs = 1375.571;
    timing.waitTimeoutMs = 500;
    EXPECT_NEAR(timing.waitOverrunMs(), 875.571, 1e-9);
    // A wait that ends on an event, or on its timeout, has none.
    timing.waitMs = 120.0;
    EXPECT_DOUBLE_EQ(timing.waitOverrunMs(), 0.0);
    timing.waitMs = 500.0;
    EXPECT_DOUBLE_EQ(timing.waitOverrunMs(), 0.0);
    // A paced delay is not an event wait: no timeout, no overrun.
    timing.waitMs = 2000.0;
    timing.waitTimeoutMs = -1;
    EXPECT_DOUBLE_EQ(timing.waitOverrunMs(), 0.0);
}

TEST(ResizePerfTraceStatsTest, FrameTailCountsResetWithIntervalNotRollingWindow)
{
    Core::ResizePerfTraceStats stats;
    stats.recordFrame(true, 2221.132, 0.0, 0.0, 0.0);
    stats.recordFrame(false, 0.0, 0.0, 100.0, 0.0);
    EXPECT_EQ(stats.frameTail.count, 2U);
    EXPECT_EQ(stats.frameTail.over100, 1U);
    EXPECT_EQ(stats.frameTail.over250, 1U);
    stats.resetIntervalCounters();
    EXPECT_EQ(stats.frameTail.count, 0U);
    EXPECT_EQ(stats.frameTail.over250, 0U);
    EXPECT_EQ(stats.totalFrameSamplesMs.size(), 2U);
}

namespace
{
class ResizePerfOperationTest : public testing::Test
{
  protected:
    void SetUp() override
    {
        m_Saved = Core::resizePerfOperations();
        Core::resizePerfOperations() = {};
        Core::resizePerfOperations().enabled = true;
        m_PreviousLogger = spdlog::default_logger();
        auto logger = std::make_shared<spdlog::logger>("resize-perf-test", std::make_shared<spdlog::sinks::ostream_sink_mt>(m_Output));
        logger->set_level(spdlog::level::info);
        spdlog::set_default_logger(std::move(logger));
    }
    void TearDown() override
    {
        Core::resizePerfOperations() = m_Saved;
        spdlog::set_default_logger(m_PreviousLogger);
    }

    std::ostringstream m_Output;

  private:
    Core::ResizePerfOperations m_Saved;
    std::shared_ptr<spdlog::logger> m_PreviousLogger;
};
} // namespace

TEST_F(ResizePerfOperationTest, DisabledCallsExecuteOnceAndPreserveReturnWithoutRecording)
{
    auto& trace = Core::resizePerfOperations();
    trace.enabled = false;
    int calls = 0;
    EXPECT_FALSE(Core::traceResizePerfSDL(Core::ResizePerfOperation::SizeCommit,
                                          10,
                                          20,
                                          [&]
                                          {
                                              ++calls;
                                              return false;
                                          }));
    Core::traceResizePerfVoid(Core::ResizePerfOperation::Viewport, 10, 20, [&] { ++calls; });
    EXPECT_EQ(calls, 2);
    for (const auto& duration : trace.durations)
    {
        EXPECT_EQ(duration.count, 0U);
    }
    EXPECT_TRUE(m_Output.str().empty());
}

TEST_F(ResizePerfOperationTest, FinalCommitFailureIsSeparateFromNormalCommit)
{
    EXPECT_TRUE(Core::traceResizePerfSDL(Core::ResizePerfOperation::SizeCommit, 640, 480, [] { return true; }));
    EXPECT_FALSE(Core::traceResizePerfSDL(
        Core::ResizePerfOperation::FinalSizeCommit, 800, 600, [] { return SDL_SetError("synthetic resize failure"); }));
    const auto& trace = Core::resizePerfOperations();
    const auto normal = static_cast<std::size_t>(Core::ResizePerfOperation::SizeCommit);
    const auto final = static_cast<std::size_t>(Core::ResizePerfOperation::FinalSizeCommit);
    EXPECT_EQ(trace.durations[normal].count, 1U);
    EXPECT_EQ(trace.durations[final].count, 1U);
    EXPECT_EQ(trace.failures[normal], 0U);
    EXPECT_EQ(trace.failures[final], 1U);
    EXPECT_EQ(trace.maxRequests[final], (std::pair{800, 600}));
    EXPECT_TRUE(m_Output.str().contains("op=final-size-commit"));
    EXPECT_TRUE(m_Output.str().contains("requestedA=800 requestedB=600 result=false error='synthetic resize failure'"));
}

TEST_F(ResizePerfOperationTest, FinalizationAndSubmissionRemainDistinct)
{
    int calls = 0;
    Core::traceResizePerfVoid(Core::ResizePerfOperation::ImGuiFinalize, 0, 0, [&] { ++calls; });
    Core::traceResizePerfVoid(Core::ResizePerfOperation::OpenGLSubmit, 640, 480, [&] { ++calls; });
    const auto& trace = Core::resizePerfOperations();
    EXPECT_EQ(calls, 2);
    EXPECT_EQ(trace.durations[static_cast<std::size_t>(Core::ResizePerfOperation::ImGuiFinalize)].count, 1U);
    EXPECT_EQ(trace.durations[static_cast<std::size_t>(Core::ResizePerfOperation::OpenGLSubmit)].count, 1U);
}

TEST_F(ResizePerfOperationTest, SkippedCallsAreCountedAndLoggedButNotTimed)
{
    // #3511: a swap interval already in force, or a viewport already that size, is a call not made.
    Core::recordResizePerfSkipped(Core::ResizePerfOperation::SwapInterval);
    Core::recordResizePerfSkipped(Core::ResizePerfOperation::SwapInterval);
    Core::recordResizePerfSkipped(Core::ResizePerfOperation::Viewport);
    const auto& trace = Core::resizePerfOperations();
    const auto swapInterval = static_cast<std::size_t>(Core::ResizePerfOperation::SwapInterval);
    const auto viewport = static_cast<std::size_t>(Core::ResizePerfOperation::Viewport);
    EXPECT_EQ(trace.skipped[swapInterval], 2U);
    EXPECT_EQ(trace.skipped[viewport], 1U);
    EXPECT_EQ(trace.durations[swapInterval].count, 0U) << "a skipped call is not a call";
    Core::logResizePerfOperationSummary();
    EXPECT_TRUE(m_Output.str().contains("ResizePerfOperations[swap-interval]: count=0"));
    EXPECT_TRUE(m_Output.str().contains("maxRequestedA=0 maxRequestedB=0 skipped=2"));
}

TEST_F(ResizePerfOperationTest, SkippedCallsAreNotCountedWhileTracingIsOff)
{
    Core::resizePerfOperations().enabled = false;
    Core::recordResizePerfSkipped(Core::ResizePerfOperation::Viewport);
    EXPECT_EQ(Core::resizePerfOperations().skipped[static_cast<std::size_t>(Core::ResizePerfOperation::Viewport)], 0U);
}

TEST_F(ResizePerfOperationTest, DeferredInteractionFramesAreLoggedAndResetWithTheInterval)
{
    Core::ResizePerfTraceStats stats;
    stats.recordEventBatch(1, 1, 0.1, 0.1, false);
    stats.deferredInteractionFrames = 3;
    Core::logResizePerfTraceSummary(stats, "interaction-progress");
    EXPECT_TRUE(m_Output.str().contains(" deferredFrames=3"));
    stats.resetIntervalCounters();
    EXPECT_EQ(stats.deferredInteractionFrames, 0U);
}

TEST_F(ResizePerfOperationTest, HeldAndOwedResizePresentsAreLoggedAndResetWithTheInterval)
{
    // #882: the presents the resize bound held back, and the held frames drawn once the hold ended.
    Core::ResizePerfTraceStats stats;
    stats.recordEventBatch(1, 1, 0.1, 0.1, false);
    stats.heldResizePresents = 7;
    stats.owedResizePresents = 2;
    Core::logResizePerfTraceSummary(stats, "interaction-progress");
    EXPECT_TRUE(m_Output.str().contains(" deferredFrames=0 heldPresents=7 owedPresents=2"))
        << "at the end of the line, after deferredFrames, so the summary scripts' keys are unaffected";
    stats.resetIntervalCounters();
    EXPECT_EQ(stats.heldResizePresents, 0U);
    EXPECT_EQ(stats.owedResizePresents, 0U);
}

TEST_F(ResizePerfOperationTest, FirstFrameHasNoFabricatedGapAndSkippedLoopsRemainInNextGap)
{
    const auto frequency = SDL_GetPerformanceFrequency();
    Core::recordResizePerfFrameEnd(frequency);
    EXPECT_EQ(Core::resizePerfOperations().frameGaps.count, 0U);
    Core::recordResizePerfFrameEnd(frequency * 3);
    EXPECT_EQ(Core::resizePerfOperations().frameGaps.count, 1U);
    EXPECT_EQ(Core::resizePerfOperations().frameGaps.over250, 1U);
    EXPECT_DOUBLE_EQ(Core::resizePerfOperations().frameGaps.maxMs, 2000.0);
}

TEST(ResizePerfTraceStatsTest, LoopIntervalsResetWithIntervalNotRollingWindow)
{
    Core::ResizePerfTraceStats stats;
    stats.recordLoopInterval(50.0);
    stats.recordLoopInterval(150.0);
    EXPECT_EQ(stats.loopIntervals, 2U);
    EXPECT_DOUBLE_EQ(stats.loopIntervalMs, 200.0);
    EXPECT_DOUBLE_EQ(stats.maxLoopIntervalMs, 150.0);
    stats.resetIntervalCounters();
    EXPECT_EQ(stats.loopIntervals, 0U);
    EXPECT_DOUBLE_EQ(stats.loopIntervalMs, 0.0);
    EXPECT_DOUBLE_EQ(stats.maxLoopIntervalMs, 0.0);
    EXPECT_EQ(stats.loopIntervalSamplesMs.size(), 2U);
}

TEST(ResizePerfTraceStatsTest, DeliveredFrameEndsRecordIntervalsAcrossPeriodicResets)
{
    constexpr std::uint64_t FREQUENCY = 1000; // 1 tick = 1 ms
    Core::ResizePerfTraceStats stats;
    stats.recordDeliveredFrameEnd(1000, FREQUENCY); // first frame: no fabricated interval
    EXPECT_EQ(stats.loopIntervals, 0U);
    stats.recordDeliveredFrameEnd(1050, FREQUENCY);
    EXPECT_EQ(stats.loopIntervals, 1U);
    EXPECT_DOUBLE_EQ(stats.maxLoopIntervalMs, 50.0);
    // A periodic log within the same state keeps the anchor: the next interval is not lost.
    stats.resetIntervalCounters();
    stats.recordDeliveredFrameEnd(1120, FREQUENCY);
    EXPECT_EQ(stats.loopIntervals, 1U);
    EXPECT_DOUBLE_EQ(stats.maxLoopIntervalMs, 70.0);
    EXPECT_EQ(stats.loopIntervalSamplesMs.size(), 2U);
}

TEST(ResizePerfTraceStatsTest, FullResetAtStateTransitionDropsCrossStateInterval)
{
    constexpr std::uint64_t FREQUENCY = 1000;
    Core::ResizePerfTraceStats stats;
    stats.recordDeliveredFrameEnd(1000, FREQUENCY);
    stats.recordDeliveredFrameEnd(1050, FREQUENCY);
    // Idle -> interaction transition: Application::run() does `resizeTraceStats = {}`.
    stats = {};
    stats.recordDeliveredFrameEnd(3000, FREQUENCY); // would be a 1950 ms idle-to-interaction gap
    EXPECT_EQ(stats.loopIntervals, 0U);
    EXPECT_TRUE(stats.loopIntervalSamplesMs.empty());
    stats.recordDeliveredFrameEnd(3016, FREQUENCY);
    EXPECT_EQ(stats.loopIntervals, 1U);
    EXPECT_DOUBLE_EQ(stats.maxLoopIntervalMs, 16.0);
}

TEST(ResizePerfTraceStatsTest, LoopIntervalWindowIsCapped)
{
    Core::ResizePerfTraceStats stats;
    const std::size_t capacity = Core::ResizePerfTraceStats::PERCENTILE_WINDOW_SIZE;
    for (std::size_t i = 0; i < capacity + 10; ++i)
    {
        stats.recordLoopInterval(static_cast<double>(i));
    }
    ASSERT_EQ(stats.loopIntervalSamplesMs.size(), capacity);
    EXPECT_DOUBLE_EQ(stats.loopIntervalSamplesMs.front(), 10.0);
}

TEST_F(ResizePerfOperationTest, SummaryReportsLoopIntervalPercentilesBesideFramePercentiles)
{
    Core::ResizePerfTraceStats stats;
    // 100 frames of 1..100 ms work, and 100 deliver-to-deliver intervals of 50 ms with one 1000 ms
    // stall (a skipped render folded into its interval).
    for (int i = 1; i <= 100; ++i)
    {
        stats.recordFrame(false, static_cast<double>(i), 0.0, 0.0, 0.0);
        stats.recordLoopInterval(i == 100 ? 1000.0 : 50.0);
    }
    stats.skippedRenderFrames = 1;
    Core::logResizePerfTraceSummary(stats, "test-loop");
    const auto output = m_Output.str();
    EXPECT_TRUE(output.contains("ResizePerf[test-loop]:")) << output;
    EXPECT_TRUE(output.contains("skippedFrames=1 ")) << output;
    EXPECT_TRUE(output.contains("frame avg/p95/p99/max=50.500/95.000/99.000/100.000 ms")) << output;
    // avg = (99 * 50 + 1000) / 100 = 59.5; nearest-rank p95/p99 of 99x50 + 1x1000 are both 50.
    EXPECT_TRUE(output.contains("loopIntervals=100 loop avg/p95/p99/max=59.500/50.000/50.000/1000.000 ms")) << output;
}

TEST_F(ResizePerfOperationTest, SummaryWithoutLoopIntervalsReportsZeroes)
{
    Core::ResizePerfTraceStats stats;
    stats.recordFrame(false, 1.0, 0.0, 0.0, 0.0);
    Core::logResizePerfTraceSummary(stats, "test-first-frame");
    EXPECT_TRUE(m_Output.str().contains("loopIntervals=0 loop avg/p95/p99/max=0.000/0.000/0.000/0.000 ms")) << m_Output.str();
}

TEST_F(ResizePerfOperationTest, SummaryOfAWindowWithoutFramesReportsZeroPercentilesNotThePreviousWindows)
{
    // #3210: a 5 s window that drew nothing (a minimized app) printed the previous window's loop and
    // frame p95/p99, from the rolling windows, beside an avg and max of 0.
    Core::ResizePerfTraceStats stats;
    for (int i = 1; i <= 40; ++i)
    {
        stats.recordEventBatch(1, 0, 2.0, 1.0, false);
        stats.recordFrame(false, 1.0, 2.0, 3.0, 4.0);
        stats.recordLoopInterval(64.0);
    }
    Core::logResizePerfTraceSummary(stats, "test-drawn");
    stats.resetIntervalCounters();
    // The next window only drains events: no frame, so no loop interval.
    stats.recordEventBatch(1, 0, 3.0, 1.0, false);
    Core::logResizePerfTraceSummary(stats, "test-empty");

    const auto output = m_Output.str();
    const auto emptyAt = output.find("ResizePerf[test-empty]:");
    ASSERT_NE(emptyAt, std::string::npos) << output;
    const auto drawn = output.substr(0, emptyAt);
    const auto empty = output.substr(emptyAt);
    EXPECT_TRUE(drawn.contains("loopIntervals=40 loop avg/p95/p99/max=64.000/64.000/64.000/64.000 ms")) << drawn;
    EXPECT_TRUE(drawn.contains("frame avg/p95/p99/max=10.000/10.000/10.000/10.000 ms")) << drawn;

    EXPECT_TRUE(empty.contains("frames=0 resizeFrames=0 frame avg/p95/p99/max=0.000/0.000/0.000/0.000 ms")) << empty;
    EXPECT_TRUE(empty.contains("loopIntervals=0 loop avg/p95/p99/max=0.000/0.000/0.000/0.000 ms")) << empty;
    EXPECT_TRUE(empty.contains("update avg/p95/p99/max=0.000/0.000/0.000/0.000 ms")) << empty;
    EXPECT_TRUE(empty.contains("render avg/p95/p99/max=0.000/0.000/0.000/0.000 ms")) << empty;
    EXPECT_TRUE(empty.contains("post avg/p95/p99/max=0.000/0.000/0.000/0.000 ms")) << empty;
    EXPECT_TRUE(empty.contains("swap avg/p95/p99/max=0.000/0.000/0.000/0.000 ms")) << empty;
    // The drain did run this window, so its percentiles still come from the rolling window.
    EXPECT_TRUE(empty.contains("drain avg/p95/p99/max=3.000/2.000/3.000/3.000 ms")) << empty;
    // The rolling windows themselves survive the periodic reset, for the next drawn window.
    EXPECT_EQ(stats.loopIntervalSamplesMs.size(), 40U);
}

TEST_F(ResizePerfOperationTest, SummaryOfAWindowWithoutEventBatchesReportsZeroDrainPercentiles)
{
    Core::ResizePerfTraceStats stats;
    stats.recordEventBatch(1, 0, 5.0, 1.0, false);
    stats.recordFrame(false, 1.0, 0.0, 0.0, 0.0);
    stats.resetIntervalCounters();
    stats.recordFrame(false, 1.0, 0.0, 0.0, 0.0);
    Core::logResizePerfTraceSummary(stats, "test-no-drain");
    const auto output = m_Output.str();
    EXPECT_TRUE(output.contains("batches=0 ")) << output;
    EXPECT_TRUE(output.contains("drain avg/p95/p99/max=0.000/0.000/0.000/0.000 ms")) << output;
    EXPECT_TRUE(output.contains("frame avg/p95/p99/max=1.000/1.000/1.000/1.000 ms")) << output;
}

TEST_F(ResizePerfOperationTest, SlowVoidOperationReportsCounterBoundsWithoutInventingGpuStatus)
{
    const auto frequency = SDL_GetPerformanceFrequency();
    Core::recordResizePerfOperation(Core::ResizePerfOperation::OpenGLSubmit, frequency, frequency * 3, std::nullopt, 640, 480);
    const auto output = m_Output.str();
    EXPECT_TRUE(output.contains("op=opengl-submit beginCounter="));
    EXPECT_TRUE(output.contains("endCounter="));
    EXPECT_TRUE(output.contains("duration=2000.000 ms"));
    EXPECT_TRUE(output.contains("result=not-queried error=''"));
}

// =============================================================================
// GPU reset recovery (#3484, #4355): what Application does around GraphicsContextRecovery's decisions
// (test_GraphicsReset.cpp has those). Headless: no layer here needs a context, and the step that
// replaces it is a fake, or fails as a headless application's does.
// =============================================================================

namespace
{
/// What the recovery did to the layers, in order, and what they should do.
struct RecoveryObserved
{
    std::vector<std::string> calls;
    std::string throwsOnLost;     ///< The layer whose onGraphicsContextLost() throws, if any
    std::string throwsOnRestored; ///< The layer whose onGraphicsContextRestored() throws, if any
    std::uint64_t generationAtRestore = 0;
    int updates = 0;
};

class RecoveryLayer : public Core::Layer
{
  public:
    RecoveryLayer(const std::string& name, RecoveryObserved& observed) : Layer(name), m_Observed(observed)
    {}

    void onUpdate(float /*deltaTime*/) override
    {
        ++m_Observed.updates;
    }

    void onGraphicsContextLost() override
    {
        m_Observed.calls.push_back(getName() + " lost");
        if (m_Observed.throwsOnLost == getName())
        {
            throw std::runtime_error("RecoveryLayer::onGraphicsContextLost");
        }
    }

    void onGraphicsContextRestored() override
    {
        m_Observed.calls.push_back(getName() + " restored");
        m_Observed.generationAtRestore = Core::graphicsContextGeneration();
        if (m_Observed.throwsOnRestored == getName())
        {
            throw std::runtime_error("RecoveryLayer::onGraphicsContextRestored");
        }
    }

  private:
    RecoveryObserved& m_Observed;
};

Core::ApplicationSpecification headlessSpec(const bool vsync = true)
{
    Core::ApplicationSpecification spec;
    spec.VSync = vsync;
    spec.Headless = true;
    return spec;
}

void pushRecoveryLayers(Core::Application& app, RecoveryObserved& observed)
{
    for (const char* name : {"bottom", "middle", "top"})
    {
        app.pushLayer<RecoveryLayer>(name, observed);
    }
}

/// The application's own steps, with the one that needs a window answering @p works instead.
Core::GraphicsContextRecoverySteps stepsWithFakeContext(Core::Application& app, RecoveryObserved& observed, const bool works)
{
    Core::GraphicsContextRecoverySteps steps = Core::ApplicationTestAccessor::graphicsRecoverySteps(app);
    steps.recreateContext = [&observed, works]
    {
        observed.calls.emplace_back("recreate");
        return works;
    };
    return steps;
}

using Calls = std::vector<std::string>;

/// Captures the log, and counts the swap interval requests (a trace of every call to the driver).
class ApplicationGraphicsRecoveryTest : public ResizePerfOperationTest
{
  protected:
    static constexpr auto SWAP_INTERVAL = static_cast<std::size_t>(Core::ResizePerfOperation::SwapInterval);

    [[nodiscard]] std::size_t logged(const std::string& text) const
    {
        const std::string log = m_Output.str();
        std::size_t count = 0;
        for (std::size_t at = log.find(text); at != std::string::npos; at = log.find(text, at + text.size()))
        {
            ++count;
        }
        return count;
    }
};
} // namespace

TEST_F(ApplicationGraphicsRecoveryTest, AReplacementLosesTheLayersTopFirstAndRestoresThemBottomFirst)
{
    RecoveryObserved observed;
    Core::Application app(headlessSpec());
    pushRecoveryLayers(app, observed);
    const std::uint64_t generation = Core::graphicsContextGeneration();

    Core::GraphicsContextRecovery recovery;
    const auto outcome = recovery.replace(0.0, stepsWithFakeContext(app, observed, true));

    EXPECT_EQ(outcome.state, Core::GraphicsRecoveryState::Rendering);
    EXPECT_EQ(observed.calls,
              (Calls{"top lost", "middle lost", "bottom lost", "recreate", "bottom restored", "middle restored", "top restored"}));
    EXPECT_EQ(Core::graphicsContextGeneration(), generation + 1U);
    EXPECT_EQ(observed.generationAtRestore, generation + 1U) << "a layer rebuilding its textures stamps them with the new generation";
}

TEST_F(ApplicationGraphicsRecoveryTest, AFailedReplacementRestoresNoLayerAndKeepsTheGeneration)
{
    RecoveryObserved observed;
    Core::Application app(headlessSpec());
    Core::resizePerfOperations().enabled = true; // the constructor resets it from the environment
    pushRecoveryLayers(app, observed);
    const std::uint64_t generation = Core::graphicsContextGeneration();

    Core::GraphicsContextRecovery recovery;
    const auto outcome = recovery.replace(0.0, stepsWithFakeContext(app, observed, false));

    EXPECT_EQ(outcome.state, Core::GraphicsRecoveryState::Suspended);
    EXPECT_EQ(observed.calls, (Calls{"top lost", "middle lost", "bottom lost", "recreate"}));
    EXPECT_EQ(Core::graphicsContextGeneration(), generation);
    EXPECT_EQ(Core::resizePerfOperations().durations.at(SWAP_INTERVAL).count, 0U) << "no swap interval without a context";
}

TEST_F(ApplicationGraphicsRecoveryTest, OneLayerThatCannotRebuildFailsTheRestoreWhereverItIs)
{
    for (const char* failing : {"bottom", "middle", "top"})
    {
        SCOPED_TRACE(failing);
        RecoveryObserved observed;
        observed.throwsOnRestored = failing;
        Core::Application app(headlessSpec());
        pushRecoveryLayers(app, observed);

        Core::GraphicsContextRecovery recovery;
        EXPECT_EQ(recovery.replace(0.0, stepsWithFakeContext(app, observed, true)).state, Core::GraphicsRecoveryState::Suspended);
        // The others are still asked, then every layer drops what it made on the context that failed.
        EXPECT_EQ(observed.calls,
                  (Calls{"top lost",
                         "middle lost",
                         "bottom lost",
                         "recreate",
                         "bottom restored",
                         "middle restored",
                         "top restored",
                         "top lost",
                         "middle lost",
                         "bottom lost"}));
    }
}

TEST_F(ApplicationGraphicsRecoveryTest, ALayerThrowingAsItLosesTheContextDoesNotKeepItInTheOthers)
{
    RecoveryObserved observed;
    observed.throwsOnLost = "top";
    Core::Application app(headlessSpec());
    pushRecoveryLayers(app, observed);

    EXPECT_NO_THROW(Core::ApplicationTestAccessor::graphicsRecoverySteps(app).loseLayers());
    EXPECT_EQ(observed.calls, (Calls{"top lost", "middle lost", "bottom lost"}));
}

TEST_F(ApplicationGraphicsRecoveryTest, TheRestoreAsksForTheSwapIntervalTheLoopWantsNow)
{
    // With no context SDL refuses every request, so the cache never skips one, and each failure is
    // traced with the interval asked for: 1 (regular vsync, after adaptive) or 0 (off).
    const std::string request = "op=swap-interval";
    const auto restore = [this](const bool vsync, const bool interacting)
    {
        m_Output.str({});
        Core::Application app(headlessSpec(vsync));
        Core::resizePerfOperations().enabled = true; // the constructor resets it from the environment
        if (interacting)
        {
            Core::ApplicationTestAccessor::setVsyncDisabledForInteraction(app);
        }
        EXPECT_TRUE(Core::ApplicationTestAccessor::graphicsRecoverySteps(app).restoreLayers()) << "no layer, so none failed";
    };
    restore(true, false);
    EXPECT_GE(logged(request), 1U);
    EXPECT_EQ(logged(" requestedA=1 "), 1U);
    EXPECT_EQ(logged(" requestedA=0 "), 0U);

    restore(false, false);
    EXPECT_EQ(logged(request), 1U);
    EXPECT_EQ(logged(" requestedA=0 "), 1U) << "vsync is off in the settings";

    restore(true, true);
    EXPECT_EQ(logged(request), 1U);
    EXPECT_EQ(logged(" requestedA=0 "), 1U) << "a resize under way has vsync off";
}

TEST_F(ApplicationGraphicsRecoveryTest, OnlyGivingUpStopsTheApplication)
{
    using Core::GraphicsRecoveryState;
    struct Case
    {
        Core::GraphicsRecoveryOutcome outcome;
        bool runsOn = true;
        const char* log = nullptr; ///< What it says, or null for nothing
    };
    constexpr std::array CASES{
        Case{.outcome = {.state = GraphicsRecoveryState::Rendering, .attempted = true}, .runsOn = true, .log = "every layer rebuilt"},
        Case{.outcome = {.state = GraphicsRecoveryState::Settling, .attempted = true}, .runsOn = true, .log = nullptr},
        Case{.outcome = {.state = GraphicsRecoveryState::Suspended, .attempted = true}, .runsOn = true, .log = "it will be tried again"},
        Case{.outcome = {.state = GraphicsRecoveryState::GaveUp, .attempted = true}, .runsOn = false, .log = "TaskSmack is closing"},
        // Nothing attempted, nothing to say or do
        Case{.outcome = {.state = GraphicsRecoveryState::Suspended, .attempted = false}, .runsOn = true, .log = nullptr},
        Case{.outcome = {.state = GraphicsRecoveryState::GaveUp, .attempted = false}, .runsOn = true, .log = nullptr},
    };
    Core::Application app(headlessSpec());
    for (const Case& c : CASES)
    {
        SCOPED_TRACE(std::format("state {} attempted {}", static_cast<int>(c.outcome.state), c.outcome.attempted));
        Core::ApplicationTestAccessor::setRunning(app);
        m_Output.str({});
        Core::ApplicationTestAccessor::noteGraphicsRecovery(app, c.outcome);
        EXPECT_EQ(Core::ApplicationTestAccessor::running(app), c.runsOn);
        if (c.log != nullptr)
        {
            EXPECT_EQ(logged(c.log), 1U) << m_Output.str();
        }
        else
        {
            EXPECT_EQ(m_Output.str(), "");
        }
    }
}

TEST_F(ApplicationGraphicsRecoveryTest, AReportedResetPausesDrawingAndGivesUpWhenNoContextComesBack)
{
    using Accessor = Core::ApplicationTestAccessor;
    RecoveryObserved observed;
    Core::Application app(headlessSpec());
    pushRecoveryLayers(app, observed);
    Accessor::setRunning(app);
    Core::GraphicsContextRecovery& recovery = Accessor::graphicsRecovery(app);

    Accessor::handleGraphicsResetStatus(app, Core::GL_RESET_STATUS_NO_ERROR);
    EXPECT_EQ(recovery.state(), Core::GraphicsRecoveryState::Rendering);
    EXPECT_TRUE(observed.calls.empty());

    // Reported on two checks: the layers drop their objects once, it is logged once, and no frame draws.
    Accessor::handleGraphicsResetStatus(app, Core::GL_RESET_STATUS_GUILTY);
    Accessor::handleGraphicsResetStatus(app, Core::GL_RESET_STATUS_GUILTY);
    EXPECT_EQ(recovery.state(), Core::GraphicsRecoveryState::Settling);
    EXPECT_EQ(observed.calls, (Calls{"top lost", "middle lost", "bottom lost"}));
    EXPECT_EQ(logged("GPU reset reported (guilty context reset)"), 1U);
    EXPECT_FALSE(Accessor::renderFrame(app));
    EXPECT_EQ(observed.updates, 0);

    // Over: the replacement is tried at once, and a headless application's fails.
    Accessor::handleGraphicsResetStatus(app, Core::GL_RESET_STATUS_NO_ERROR);
    EXPECT_EQ(recovery.state(), Core::GraphicsRecoveryState::Suspended);
    EXPECT_EQ(logged("Replacing the OpenGL context after GPU reset 1 (guilty context reset)"), 1U);
    EXPECT_FALSE(Accessor::renderFrame(app));
    EXPECT_TRUE(Accessor::running(app));

    // Each retry, at its own time rather than waited for, until the last one closes the app.
    double now = Core::Application::getTime() + 1000.0;
    for (const double delay : Core::GraphicsContextRecovery::GRAPHICS_RECOVERY_RETRY_DELAYS_SECONDS)
    {
        ASSERT_TRUE(Accessor::running(app));
        Accessor::noteGraphicsRecovery(app, recovery.retryIfDue(now, Accessor::graphicsRecoverySteps(app)));
        now += delay + 1000.0;
    }
    EXPECT_EQ(recovery.state(), Core::GraphicsRecoveryState::GaveUp);
    EXPECT_FALSE(Accessor::running(app));
    EXPECT_EQ(observed.updates, 0);
}

TEST_F(ApplicationGraphicsRecoveryTest, ThePollRetriesAFailedReplacementOnlyOnceItIsDue)
{
    using Accessor = Core::ApplicationTestAccessor;
    Core::Application app(headlessSpec());
    Core::GraphicsContextRecovery& recovery = Accessor::graphicsRecovery(app);

    // Failed "1000 s from now", so its retry can't come due while the test runs...
    static_cast<void>(recovery.replace(Core::Application::getTime() + 1000.0, Accessor::graphicsRecoverySteps(app)));
    Accessor::pollGraphicsRecovery(app);
    EXPECT_EQ(recovery.attempts(), 1U);
    EXPECT_EQ(m_Output.str().find("Could not replace"), std::string::npos);

    // ...and 1000 s ago, so it is overdue.
    static_cast<void>(recovery.replace(Core::Application::getTime() - 1000.0, Accessor::graphicsRecoverySteps(app)));
    Accessor::pollGraphicsRecovery(app);
    EXPECT_EQ(recovery.attempts(), 2U);
    EXPECT_EQ(recovery.state(), Core::GraphicsRecoveryState::Suspended);
    EXPECT_EQ(logged("Could not replace the OpenGL context (attempt 2)"), 1U);
}

// The same on a real window: a reported reset, then one whose first replacement failed, each end with
// a new context and frames. Frames are asked for directly, so nothing here waits on the loop's timing.
TEST(ApplicationRecoveryOnDisplayTest, AReportedResetReplacesTheContextAndFramesDrawAgain)
{
    if (!hasDisplay())
    {
        GTEST_SKIP() << "No display available (headless environment)";
    }
    using Accessor = Core::ApplicationTestAccessor;
    Core::ApplicationSpecification spec;
    spec.Name = "GraphicsRecoveryTest";
    spec.VSync = false;
    try
    {
        RecoveryObserved observed;
        Core::Application app(spec);
        pushRecoveryLayers(app, observed);
        Core::GraphicsContextRecovery& recovery = Accessor::graphicsRecovery(app);
        ASSERT_TRUE(Accessor::renderFrame(app));
        ASSERT_EQ(observed.updates, 3);
        const std::uint64_t generation = Core::graphicsContextGeneration();

        Accessor::handleGraphicsResetStatus(app, Core::GL_RESET_STATUS_INNOCENT);
        EXPECT_FALSE(Accessor::renderFrame(app));
        EXPECT_EQ(observed.updates, 3);

        const auto* const first = app.getWindow().getGLContext();
        Accessor::handleGraphicsResetStatus(app, Core::GL_RESET_STATUS_NO_ERROR);
        EXPECT_EQ(recovery.state(), Core::GraphicsRecoveryState::Rendering);
        EXPECT_NE(app.getWindow().getGLContext(), first);
        EXPECT_EQ(SDL_GL_GetCurrentContext(), app.getWindow().getGLContext());
        EXPECT_EQ(Core::graphicsContextGeneration(), generation + 1U);
        EXPECT_TRUE(Accessor::renderFrame(app));
        EXPECT_EQ(observed.updates, 6);

        const auto* const second = app.getWindow().getGLContext();
        static_cast<void>(recovery.replace(Core::Application::getTime() - 1000.0, stepsWithFakeContext(app, observed, false)));
        ASSERT_EQ(recovery.state(), Core::GraphicsRecoveryState::Suspended);
        EXPECT_FALSE(Accessor::renderFrame(app));
        Accessor::pollGraphicsRecovery(app); // overdue: the real replacement this time
        EXPECT_EQ(recovery.state(), Core::GraphicsRecoveryState::Rendering);
        EXPECT_NE(app.getWindow().getGLContext(), second);
        EXPECT_TRUE(Accessor::renderFrame(app));
        EXPECT_EQ(observed.updates, 9);
    }
    catch (const std::exception& e)
    {
        FAIL() << "Application failed after the display probe passed: " << e.what();
    }
}

TEST(ResizePerfClockTest, SubtractsCountersBeforeFloatingPointConversion)
{
    constexpr std::uint64_t LARGE_EPOCH = std::uint64_t{1} << 60U;
    const double expectedMs = 1000.0 / static_cast<double>(SDL_GetPerformanceFrequency());
    EXPECT_DOUBLE_EQ(Core::resizePerfElapsedMs(LARGE_EPOCH, LARGE_EPOCH + 1), expectedMs);
}

// =============================================================================
// Application Lifecycle Tests
// =============================================================================

TEST(ApplicationTest, StopPreventsRunLoop)
{
    if (!hasDisplay())
    {
        GTEST_SKIP() << "No display available (headless environment)";
    }

    Core::ApplicationSpecification spec;
    spec.Name = "StopTest";

    try
    {
        Core::Application app(spec);

        // Push layer that stops app after 1 update
        app.pushLayer<StopAfterNLayer>(1);

        // Run should exit cleanly after layer requests stop
        app.run();

        // If we get here, run() exited successfully
        SUCCEED();
    }
    catch (const std::exception& e)
    {
        FAIL() << "Application creation failed after the display probe passed: " << e.what();
    }
}

TEST(ApplicationTest, GetTimeReturnsMonotonicValue)
{
    if (!hasDisplay())
    {
        GTEST_SKIP() << "No display available (headless environment)";
    }

    Core::ApplicationSpecification spec;
    spec.Name = "TimeTest";

    try
    {
        const Core::Application app(spec);

        const double time1 = Core::Application::getTime();
        const double time2 = Core::Application::getTime();

        // Time should be monotonic
        EXPECT_GE(time2, time1);
    }
    catch (const std::exception& e)
    {
        FAIL() << "Application creation failed after the display probe passed: " << e.what();
    }
}

TEST(ApplicationTest, GetTimeIsConsistent)
{
    if (!hasDisplay())
    {
        GTEST_SKIP() << "No display available (headless environment)";
    }

    Core::ApplicationSpecification spec;
    spec.Name = "TimeConsistencyTest";

    try
    {
        const Core::Application app(spec);

        const double time1 = Core::Application::getTime();
        const double time2 = Core::Application::getTime();

        // Within a few microseconds, times should be nearly identical
        EXPECT_NEAR(time1, time2, 0.01F); // 10ms tolerance
    }
    catch (const std::exception& e)
    {
        FAIL() << "Application creation failed after the display probe passed: " << e.what();
    }
}

// =============================================================================
// Window Access Tests
// =============================================================================

TEST(ApplicationTest, GetWindowReturnsValidWindow)
{
    if (!hasDisplay())
    {
        GTEST_SKIP() << "No display available (headless environment)";
    }

    Core::ApplicationSpecification spec;
    spec.Name = "WindowTest";
    spec.Width = 640;
    spec.Height = 480;

    try
    {
        const Core::Application app(spec);

        const auto& window = app.getWindow();
        if (!TestSupport::waitForWindowSize(window, 640, 480) && !TestSupport::displayRequired())
        {
            GTEST_SKIP() << TestSupport::sizeNotAppliedMessage(window, 640, 480);
        }
        EXPECT_EQ(window.getWidth(), 640);
        EXPECT_EQ(window.getHeight(), 480);
    }
    catch (const std::exception& e)
    {
        FAIL() << "Application creation failed after the display probe passed: " << e.what();
    }
}

TEST(ApplicationTest, IsInteractionRedrawActiveIsFalseBeforeAnyInteraction)
{
    if (!hasDisplay())
    {
        GTEST_SKIP() << "No display available (headless environment)";
    }

    Core::ApplicationSpecification spec;
    spec.Name = "InteractionRedrawTest";

    try
    {
        const Core::Application app(spec);
        EXPECT_FALSE(app.isInteractionRedrawActive());
    }
    catch (const std::exception& e)
    {
        FAIL() << "Application creation failed after the display probe passed: " << e.what();
    }
}

TEST(ApplicationTest, SignalWindowGeometryChangedSetsFlag)
{
    if (!hasDisplay())
    {
        GTEST_SKIP() << "No display available (headless environment)";
    }

    Core::ApplicationSpecification spec;
    spec.Name = "GeometryChangedTest";

    try
    {
        Core::Application app(spec);
        // Called by TitleBarLayer when it moves/resizes the window; no public getter, so
        // Core::ApplicationTestAccessor (declared above) observes the private flag directly.
        ASSERT_FALSE(Core::ApplicationTestAccessor::geometryChangedThisFrame(app));
        app.signalWindowGeometryChanged();
        EXPECT_TRUE(Core::ApplicationTestAccessor::geometryChangedThisFrame(app));
    }
    catch (const std::exception& e)
    {
        FAIL() << "Application creation failed after the display probe passed: " << e.what();
    }
}

// =============================================================================
// Destructor Tests
// =============================================================================

TEST(ApplicationTest, DestructorDetachesLayers)
{
    if (!hasDisplay())
    {
        GTEST_SKIP() << "No display available (headless environment)";
    }

    // Clear static tracking vector before test
    g_DetachOrder.clear();

    // Create and destroy application with tracked layers
    {
        Core::ApplicationSpecification spec;
        spec.Name = "DestructorTest";

        try
        {
            Core::Application app(spec);

            // Push layers that track their detachment
            app.pushLayer<TrackedLayer>("Layer1");
            app.pushLayer<TrackedLayer>("Layer2");
            app.pushLayer<TrackedLayer>("Layer3");
        }
        catch (const std::exception& e)
        {
            FAIL() << "Application creation failed after the display probe passed: " << e.what();
        }
    }

    // Verify all layers were detached
    ASSERT_EQ(g_DetachOrder.size(), 3) << "All three layers should have been detached";

    // Layers should be detached in reverse order (LIFO - last pushed, first detached)
    EXPECT_EQ(g_DetachOrder[0], "Layer3");
    EXPECT_EQ(g_DetachOrder[1], "Layer2");
    EXPECT_EQ(g_DetachOrder[2], "Layer1");
}

// Regression test for #779: pushLayer() must pop a half-initialized layer back off the
// stack when onAttach() throws, rather than leaving it there for a later detachAllLayers()/
// destructor pass to mistakenly treat as fully attached.
TEST(ApplicationTest, PushLayerPopsHalfInitializedLayerWhenOnAttachThrows)
{
    if (!hasDisplay())
    {
        GTEST_SKIP() << "No display available (headless environment)";
    }

    g_DetachOrder.clear();

    Core::ApplicationSpecification spec;
    spec.Name = "PushLayerThrowTest";

    try
    {
        Core::Application app(spec);

        EXPECT_THROW(app.pushLayer<ThrowingOnAttachLayer>("Bad"), std::runtime_error);

        // A layer pushed afterward must attach normally -- the failed push didn't corrupt
        // the stack (e.g. leave a stale/half-initialized entry, or a mismatched size).
        app.pushLayer<TrackedLayer>("Good");

        app.detachAllLayers();

        // "Bad" never finished attaching, so onDetach() must never be called for it -- if the
        // failed layer had been left in the stack, detachAllLayers() would have called
        // onDetach() on it here, since it unconditionally iterates the whole layer stack.
        ASSERT_EQ(g_DetachOrder.size(), 1U);
        EXPECT_EQ(g_DetachOrder[0], "Good");
    }
    catch (const std::exception& e)
    {
        FAIL() << "Application creation failed after the display probe passed: " << e.what();
    }
}

// #1124: a layer that throws while detaching must not stop the layers below it being detached.
TEST(ApplicationTest, DetachAllLayersContinuesPastAThrowingLayer)
{
    if (!hasDisplay())
    {
        GTEST_SKIP() << "No display available (headless environment)";
    }

    g_DetachOrder.clear();

    Core::ApplicationSpecification spec;
    spec.Name = "DetachThrowTest";

    try
    {
        Core::Application app(spec);
        app.pushLayer<TrackedLayer>("Bottom");
        app.pushLayer<ThrowingOnDetachLayer>("Thrower");
        app.pushLayer<TrackedLayer>("Top");

        EXPECT_NO_THROW(app.detachAllLayers());

        // Topmost first; the throw in "Thrower" doesn't skip "Bottom".
        EXPECT_EQ(g_DetachOrder, (std::vector<std::string>{"Top", "Thrower", "Bottom"}));
    }
    catch (const std::exception& e)
    {
        FAIL() << "Application creation failed after the display probe passed: " << e.what();
    }
}

// =============================================================================
// Copy/Move Semantics Tests
// =============================================================================

TEST(ApplicationTest, ApplicationIsNotCopyable)
{
    EXPECT_FALSE(std::is_copy_constructible_v<Core::Application>);
    EXPECT_FALSE(std::is_copy_assignable_v<Core::Application>);
}

TEST(ApplicationTest, ApplicationIsNotMovable)
{
    EXPECT_FALSE(std::is_move_constructible_v<Core::Application>);
    EXPECT_FALSE(std::is_move_assignable_v<Core::Application>);
}
// =============================================================================
// Singleton setInstance() Tests
// =============================================================================

TEST(ApplicationTest, SetInstanceWithUniquePtr)
{
    if (!hasDisplay())
    {
        GTEST_SKIP() << "No display available (headless environment)";
    }

    Core::ApplicationSpecification spec;
    spec.Name = "SetInstanceTest";

    try
    {
        auto app = std::make_unique<Core::Application>(spec);
        auto* appPtr = app.get();

        // Explicitly set instance with unique_ptr ownership
        Core::Application::setInstance(std::move(app));

        // get() should return the same instance
        EXPECT_EQ(&Core::Application::get(), appPtr);

        // Cleanup to avoid leaking singleton state across tests
        Core::Application::setInstance(nullptr);
    }
    catch (const std::exception& e)
    {
        FAIL() << "Application creation failed after the display probe passed: " << e.what();
    }
}

TEST(ApplicationTest, SetInstanceOverridesThreadLocalFallback)
{
    if (!hasDisplay())
    {
        GTEST_SKIP() << "No display available (headless environment)";
    }

    Core::ApplicationSpecification spec;
    spec.Name = "ThreadLocalReplacementTest";

    try
    {
        // Create app without setting instance - constructor sets thread_local fallback
        auto app = std::make_unique<Core::Application>(spec);
        auto* appPtr = app.get();

        // Before setInstance, get() should work via thread_local fallback
        EXPECT_EQ(&Core::Application::get(), appPtr);

        // Now explicitly set instance with unique_ptr; subsequent get() calls come from s_Instance
        Core::Application::setInstance(std::move(app));

        // get() should still return correct instance (now via s_Instance)
        EXPECT_EQ(&Core::Application::get(), appPtr);

        Core::Application::setInstance(nullptr);
    }
    catch (const std::exception& e)
    {
        FAIL() << "Application creation failed after the display probe passed: " << e.what();
    }
}

TEST(ApplicationTest, GetReturnsCorrectInstanceAfterSetInstance)
{
    if (!hasDisplay())
    {
        GTEST_SKIP() << "No display available (headless environment)";
    }

    Core::ApplicationSpecification spec;
    spec.Name = "GetAfterSetTest";

    try
    {
        auto app = std::make_unique<Core::Application>(spec);
        auto* expectedApp = app.get();

        Core::Application::setInstance(std::move(app));

        // Multiple calls to get() should return the same instance
        EXPECT_EQ(&Core::Application::get(), expectedApp);
        EXPECT_EQ(&Core::Application::get(), expectedApp);
        EXPECT_EQ(&Core::Application::get(), expectedApp);

        Core::Application::setInstance(nullptr);
    }
    catch (const std::exception& e)
    {
        FAIL() << "Application creation failed after the display probe passed: " << e.what();
    }
}

TEST(ApplicationTest, SetInstancePreservesWindowState)
{
    if (!hasDisplay())
    {
        GTEST_SKIP() << "No display available (headless environment)";
    }

    Core::ApplicationSpecification spec;
    spec.Name = "WindowPreservationTest";
    spec.Width = 1024;
    spec.Height = 768;

    try
    {
        auto app = std::make_unique<Core::Application>(spec);
        const auto [width, height] = app->getWindow().getSize();

        Core::Application::setInstance(std::move(app));

        // Window properties should be preserved
        auto const& instance = Core::Application::get();
        const auto [newWidth, newHeight] = instance.getWindow().getSize();
        EXPECT_EQ(newWidth, width);
        EXPECT_EQ(newHeight, height);

        Core::Application::setInstance(nullptr);
    }
    catch (const std::exception& e)
    {
        FAIL() << "Application creation failed after the display probe passed: " << e.what();
    }
}

TEST(ApplicationTest, SetInstanceAllowsLayerOperations)
{
    if (!hasDisplay())
    {
        GTEST_SKIP() << "No display available (headless environment)";
    }

    Core::ApplicationSpecification spec;
    spec.Name = "LayerOperationsTest";

    try
    {
        auto app = std::make_unique<Core::Application>(spec);

        // Push layers before setting instance
        auto const& layer1 = app->pushLayer<TestLayer>("BeforeSetting");

        Core::Application::setInstance(std::move(app));

        // Should be able to push layers after setting instance
        auto const& layer2 = Core::Application::get().pushLayer<TestLayer>("AfterSetting");

        // Layer 1 should still be in the stack.
        // NOTE: layer1 reference remains valid for as long as the Application instance is alive,
        // because setInstance() transfers ownership without moving the Application object itself.
        EXPECT_TRUE(layer1.attachCalled);

        // The second layer pushed after setInstance() should also be properly attached.
        EXPECT_TRUE(layer2.attachCalled);

        Core::Application::setInstance(nullptr);
    }
    catch (const std::exception& e)
    {
        FAIL() << "Application creation failed after the display probe passed: " << e.what();
    }
}

TEST(ApplicationTest, SetInstanceMaintainsSingletonSemantics)
{
    if (!hasDisplay())
    {
        GTEST_SKIP() << "No display available (headless environment)";
    }

    Core::ApplicationSpecification spec;
    spec.Name = "SingletonSemanticsTest";

    try
    {
        auto app = std::make_unique<Core::Application>(spec);
        auto* appPtr = app.get();

        Core::Application::setInstance(std::move(app));

        // Calling get() multiple times should always return the same instance
        const Core::Application& ref1 = Core::Application::get();
        const Core::Application& ref2 = Core::Application::get();
        const Core::Application& ref3 = Core::Application::get();

        EXPECT_EQ(&ref1, &ref2);
        EXPECT_EQ(&ref2, &ref3);
        EXPECT_EQ(&ref1, appPtr);

        Core::Application::setInstance(nullptr);
    }
    catch (const std::exception& e)
    {
        FAIL() << "Application creation failed after the display probe passed: " << e.what();
    }
}

// =============================================================================
// Constructor Failure / Singleton Cleanup Tests
// =============================================================================

TEST(ApplicationTest, FailedConstructionClearsSingletonAndAllowsRetry)
{
    // This test verifies the constructor catch-block that clears g_StackApplicationInstance
    // when construction fails. Without that cleanup, a dangling Application::get() reference
    // would corrupt the singleton state for all subsequent tests.
    //
    // Forcing failure: overriding the SDL_HINT_VIDEO_DRIVER hint to a non-existent driver
    // makes SDL_Init reject it immediately, so the constructor throws before Window is
    // created. Using SDL_SetHintWithPriority with SDL_HINT_OVERRIDE avoids any POSIX
    // setenv()/getenv() calls (which are unavailable or deprecated on Windows) and also
    // bypasses SDL3's internal environment snapshot, which is populated once at first use
    // and is not updated by subsequent setenv() calls.

    if (!hasDisplay())
    {
        GTEST_SKIP() << "No display available (headless environment)";
    }

    // Save the current SDL video driver hint before we clobber it.
    // SDL_GetHint returns a pointer into SDL's internal store; copy it immediately.
    const char* currentHintRaw = SDL_GetHint(SDL_HINT_VIDEO_DRIVER);
    const std::string savedHint = (currentHintRaw != nullptr) ? currentHintRaw : "";

    // Point SDL at a non-existent driver so SDL_Init(SDL_INIT_VIDEO) fails inside
    // the Application constructor, exercising the singleton-cleanup catch block.
    SDL_SetHintWithPriority(SDL_HINT_VIDEO_DRIVER, "nosuchdriver", SDL_HINT_OVERRIDE);

    Core::ApplicationSpecification spec;
    spec.Name = "FailureTest";

    // Construction must throw because SDL_Init will reject the invalid driver.
    EXPECT_THROW({ const Core::Application failedApp(spec); }, std::exception);

    // After the failed construction the singleton must be cleared;
    // Application::get() must throw rather than returning a dangling reference.
    // static_cast<void> discards the [[nodiscard]] return inside EXPECT_THROW.
    EXPECT_THROW(static_cast<void>(Core::Application::get()), std::runtime_error);

    // Restore the driver hint so the second construction (and all subsequent tests) works.
    // When no driver was previously configured we must NOT force "offscreen" — that would
    // permanently override the hint for all later tests on a real display (X11/Wayland).
    // Instead, reset the hint entirely so SDL reverts to its own driver-selection logic.
    // When a driver was saved, restore it at OVERRIDE priority so it takes effect even
    // though SDL3's internal env snapshot may already be populated.
    if (savedHint.empty())
    {
        SDL_ResetHint(SDL_HINT_VIDEO_DRIVER);
    }
    else
    {
        SDL_SetHintWithPriority(SDL_HINT_VIDEO_DRIVER, savedHint.c_str(), SDL_HINT_OVERRIDE);
    }

    // With the valid driver restored, a second Application construction must succeed
    // and the singleton must point at the new instance — no dangling state from above.
    try
    {
        const Core::Application app(spec);
        EXPECT_EQ(&Core::Application::get(), &app);
    }
    catch (const std::exception& e)
    {
        FAIL() << "Application re-construction after failure probe failed: " << e.what();
    }
}

TEST(ApplicationTest, SetInstanceTransfersOwnershipCorrectly)
{
    if (!hasDisplay())
    {
        GTEST_SKIP() << "No display available (headless environment)";
    }

    Core::ApplicationSpecification spec;
    spec.Name = "OwnershipTransferTest";

    try
    {
        {
            auto app = std::make_unique<Core::Application>(spec);
            Core::Application::setInstance(std::move(app));
        }

        // After scope ends, the moved-from unique_ptr 'app' is destroyed. It no longer owns
        // the Application object, so its destruction is a no-op. The Application itself
        // remains alive and is owned by s_Instance until we reset it explicitly below.

        // Instance should still be accessible after scope exit (verify get() works)
        EXPECT_NO_THROW([[maybe_unused]] const auto& ref = Core::Application::get());
        Core::Application::setInstance(nullptr);

        // After destruction, verify singleton is cleared by checking that get() throws
        bool exceptionThrown = false;
        std::string exceptionMessage;
        try
        {
            // Discarded rather than bound: get() is called for its throw, and binding the
            // reference left an unused local that [[maybe_unused]] did not satisfy CodeQL about
            // (cpp/unused-local-variable).
            static_cast<void>(Core::Application::get());
        }
        catch (const std::runtime_error& e)
        {
            exceptionThrown = true;
            exceptionMessage = e.what();
        }
        EXPECT_TRUE(exceptionThrown);
        EXPECT_STREQ(exceptionMessage.c_str(), "Application does not exist!");

        // Note: We do NOT create a new Application here because SDL_Quit() was called
        // in the destructor above, and re-initializing SDL within the same test process
        // can cause undefined behavior on some platforms. Each test should have its own
        // SDL lifecycle scope.
    }
    catch (const std::exception& e)
    {
        FAIL() << "Application creation failed after the display probe passed: " << e.what();
    }
}

// =============================================================================
// paths() accessor
// =============================================================================

TEST(ApplicationTest, PathsReturnsValidPathService)
{
    if (!hasDisplay())
    {
        GTEST_SKIP() << "No display available (headless environment)";
    }

    Core::ApplicationSpecification spec;
    spec.Name = "PathsAccessorTest";

    try
    {
        const Core::Application app(spec);
        const Core::PathService& paths = app.paths();

        // Both dirs must be non-empty, absolute paths — the same guarantee PathService
        // tests verify, but exercised through the Application accessor here.
        EXPECT_FALSE(paths.executableDir().empty());
        EXPECT_TRUE(paths.executableDir().is_absolute());
        EXPECT_FALSE(paths.userConfigDir().empty());
        EXPECT_TRUE(paths.userConfigDir().is_absolute());
    }
    catch (const std::exception& e)
    {
        FAIL() << "Application creation failed after the display probe passed: " << e.what();
    }
}

// =============================================================================
// raiseEvent() — event dispatch
// =============================================================================

TEST(ApplicationTest, RaiseEventDispatchesToLayersInReverseOrder)
{
    if (!hasDisplay())
    {
        GTEST_SKIP() << "No display available (headless environment)";
    }

    Core::ApplicationSpecification spec;
    spec.Name = "RaiseEventOrderTest";

    try
    {
        Core::Application app(spec);

        // Push two non-handling layers. dispatchLog records the exact call order so
        // we can assert that Top (pushed last = highest index) is invoked before
        // Bottom, i.e., the layer stack is iterated in reverse-push order.
        std::vector<std::string> dispatchLog;
        app.pushLayer<EventTrackingLayer>("Bottom", /*handleEvents=*/false, &dispatchLog);
        app.pushLayer<EventTrackingLayer>("Top", /*handleEvents=*/false, &dispatchLog);

        Core::WindowCloseEvent event;
        app.raiseEvent(event);

        // Reverse order means Top receives it first, then Bottom.
        ASSERT_EQ(dispatchLog.size(), 2U);
        EXPECT_EQ(dispatchLog[0], "Top");
        EXPECT_EQ(dispatchLog[1], "Bottom");
    }
    catch (const std::exception& e)
    {
        FAIL() << "Application creation failed after the display probe passed: " << e.what();
    }
}

TEST(ApplicationTest, RaiseEventStopsAfterEventIsHandled)
{
    if (!hasDisplay())
    {
        GTEST_SKIP() << "No display available (headless environment)";
    }

    Core::ApplicationSpecification spec;
    spec.Name = "RaiseEventHandledTest";

    try
    {
        Core::Application app(spec);

        // Top layer handles the event; bottom layer must NOT receive it.
        auto const& bottom = app.pushLayer<EventTrackingLayer>("Bottom", /*handleEvents=*/false);
        auto const& top = app.pushLayer<EventTrackingLayer>("Top", /*handleEvents=*/true);

        Core::WindowCloseEvent event;
        app.raiseEvent(event);

        EXPECT_EQ(top.receivedEventNames.size(), 1U);
        EXPECT_TRUE(event.isHandled());
        // Bottom should not have received the event because Top handled it.
        EXPECT_EQ(bottom.receivedEventNames.size(), 0U);
    }
    catch (const std::exception& e)
    {
        FAIL() << "Application creation failed after the display probe passed: " << e.what();
    }
}

// Regression test for #778: a layer that throws from onEvent() must not crash the whole
// process (raiseEvent() previously had no exception guard, unlike onUpdate/onRender/
// onPostRender, so this would have called std::terminate() before the fix). Dispatch must
// also continue to the remaining layers after the throwing one is caught and logged.
TEST(ApplicationTest, RaiseEventDoesNotCrashWhenLayerThrows)
{
    if (!hasDisplay())
    {
        GTEST_SKIP() << "No display available (headless environment)";
    }

    Core::ApplicationSpecification spec;
    spec.Name = "RaiseEventThrowingLayerTest";

    try
    {
        Core::Application app(spec);

        // Top throws on every event; Bottom is a normal tracking layer below it in the stack.
        // Reverse-order dispatch means Top is invoked first.
        auto const& bottom = app.pushLayer<EventTrackingLayer>("Bottom", /*handleEvents=*/false);
        app.pushLayer<ThrowingLayer>("Top");

        Core::WindowCloseEvent event;
        EXPECT_NO_THROW(app.raiseEvent(event));

        // Bottom must still have received the event: dispatch continues past the layer that
        // threw instead of aborting the whole loop.
        EXPECT_EQ(bottom.receivedEventNames.size(), 1U);
    }
    catch (const std::exception& e)
    {
        FAIL() << "Application creation failed after the display probe passed: " << e.what();
    }
}

// =============================================================================
// WindowResizedEvent dispatch
// =============================================================================

TEST(ApplicationTest, RaiseWindowResizedEventReachesLayers)
{
    if (!hasDisplay())
    {
        GTEST_SKIP() << "No display available (headless environment)";
    }

    Core::ApplicationSpecification spec;
    spec.Name = "ResizeEventDispatchTest";

    try
    {
        Core::Application app(spec);

        auto& tracker = app.pushLayer<EventTrackingLayer>("Tracker", /*handleEvents=*/false);

        Core::WindowResizedEvent event(1280, 720);
        app.raiseEvent(event);

        ASSERT_EQ(tracker.receivedEventNames.size(), 1U);
        EXPECT_STREQ(tracker.receivedEventNames[0].c_str(), "WindowResized");
        EXPECT_FALSE(event.isHandled()); // layer did not consume it
    }
    catch (const std::exception& e)
    {
        FAIL() << "Application creation failed after the display probe passed: " << e.what();
    }
}

namespace
{
/// Drives the loop through what resize tracing reports (#1395): a programmatic resize (an interaction
/// window), an onUpdate() over the slow-frame threshold, then stops.
class ResizeTraceDriverLayer : public Core::Layer
{
  public:
    ResizeTraceDriverLayer() : Layer("ResizeTraceDriver")
    {}

    void onUpdate(float /*deltaTime*/) override
    {
        ++m_Updates;
        if (m_Updates == 3)
        {
            Core::Application::get().getWindow().setSize(800, 600);
        }
        else if (m_Updates == 6)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(150)); // over the 100 ms slow-frame threshold
        }
        else if (m_Updates >= 30)
        {
            Core::Application::get().stop();
        }
    }

    void onRender() override
    {
        Core::AnimationRequest::request(Core::AnimationRequest::FULL_RATE); // keep frames coming
    }

  private:
    int m_Updates = 0;
};
} // namespace

TEST(ApplicationTest, ResizePerfTracingFollowsTheLoopThroughAResizeAndASlowLayer)
{
    if (!hasDisplay())
    {
        GTEST_SKIP() << "No display available (headless environment)";
    }

    std::ostringstream output;
    const std::shared_ptr<spdlog::logger> previousLogger = spdlog::default_logger();
    auto logger = std::make_shared<spdlog::logger>("resize-trace-test", std::make_shared<spdlog::sinks::ostream_sink_mt>(output));
    logger->set_level(spdlog::level::info);
    spdlog::set_default_logger(std::move(logger));
    // Read once, when the Application is constructed.
    ASSERT_EQ(SDL_setenv_unsafe("TASKSMACK_TRACE_RESIZE_PERF", "1", 1), 0);

    Core::ApplicationSpecification spec;
    spec.Name = "ResizeTraceTest";
    spec.VSync = false;
    try
    {
        Core::Application app(spec);
        static_cast<void>(SDL_unsetenv_unsafe("TASKSMACK_TRACE_RESIZE_PERF"));
        app.pushLayer<ResizeTraceDriverLayer>();
        app.run();
    }
    catch (const std::exception& e)
    {
        static_cast<void>(SDL_unsetenv_unsafe("TASKSMACK_TRACE_RESIZE_PERF"));
        spdlog::set_default_logger(previousLogger);
        FAIL() << "Application failed after the display probe passed: " << e.what();
    }
    spdlog::set_default_logger(previousLogger);

    const std::string log = output.str();
    EXPECT_TRUE(log.contains("Resize performance tracing enabled")) << log;
    EXPECT_TRUE(log.contains("ResizePerfAnchor:")) << log;    // the clock anchor, at start and shutdown
    EXPECT_TRUE(log.contains("ResizePerfSlowFrame:")) << log; // the 150 ms onUpdate()
    EXPECT_TRUE(log.contains("ResizePerfSlowLayer[update]: rank=1 layer='ResizeTraceDriver'")) << log; // named as the slow layer
    EXPECT_TRUE(log.contains("ResizePerf[shutdown]")) << log;                                          // the final summary
}
