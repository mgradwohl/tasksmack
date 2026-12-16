#pragma once

// The custom title bar's drag and resize sessions (#1547), as plain state: what TitleBarLayer does to
// the window for each pointer sample, decided here without SDL, a window or a clock, so the
// thresholds, rebasing and throttling are unit-testable. TitleBarLayer reads the pointer and the
// time, applies each step to the window, and traces how long that took.

#include "TitleBarGeometry.h"

#include <cstdint>
#include <optional>
#include <utility>

namespace App
{

/// A drag of the window by its title bar. On a maximized window the restore waits until the pointer
/// has moved DRAG_THRESHOLD_PX in some direction, so a bare click does not unmaximize it; the drag
/// then continues from where the restored window was placed under the pointer.
class DragTracker
{
  public:
    static constexpr int DRAG_THRESHOLD_PX = 5;

    struct Step
    {
        enum class Kind : std::uint8_t
        {
            None,    // nothing to do this sample
            Restore, // restore the window, then call rebaseAfterRestore() and move it there
            Move,    // move the window to (x, y)
        };
        Kind kind = Kind::None;
        int x = 0;
        int y = 0;
    };

    /// The press: the pointer and the window's origin in global coordinates. @p maximizedWidth is
    /// read only when @p maximized.
    void begin(int mouseX, int mouseY, int windowX, int windowY, bool maximized, int maximizedWidth) noexcept
    {
        m_StartMouseX = mouseX;
        m_StartMouseY = mouseY;
        m_StartWindowX = windowX;
        m_StartWindowY = windowY;
        m_LastAppliedX = windowX;
        m_LastAppliedY = windowY;
        m_PendingRestore = maximized;
        m_MaximizedWindowX = windowX;
        m_MaximizedWindowY = windowY;
        m_MaximizedWindowWidth = maximized ? maximizedWidth : 0;
    }

    /// The pointer now, in global coordinates.
    [[nodiscard]] Step step(int mouseX, int mouseY) noexcept
    {
        const int dx = mouseX - m_StartMouseX;
        const int dy = mouseY - m_StartMouseY;
        if (m_PendingRestore)
        {
            const bool withinThreshold =
                dx > -DRAG_THRESHOLD_PX && dx < DRAG_THRESHOLD_PX && dy > -DRAG_THRESHOLD_PX && dy < DRAG_THRESHOLD_PX;
            return withinThreshold ? Step{} : Step{.kind = Step::Kind::Restore};
        }
        const int targetX = m_StartWindowX + dx;
        const int targetY = m_StartWindowY + dy;
        if (targetX == m_LastAppliedX && targetY == m_LastAppliedY)
        {
            return {};
        }
        m_LastAppliedX = targetX;
        m_LastAppliedY = targetY;
        return {.kind = Step::Kind::Move, .x = targetX, .y = targetY};
    }

    /// The release, with the pointer at (@p mouseX, @p mouseY) in global coordinates: the step that takes
    /// the window to where the pointer was let go, before the drag is cleared. A drag step has no
    /// throttle, so this is the decision step() makes; it is its own call because the release must be
    /// applied even when no frame stepped the drag since the last motion: Core holds frames while the
    /// size changes (#882), and a drag off a maximize changes it (the restore), so a move and the
    /// release can both come within one hold. Below the threshold a maximized window stays maximized
    /// (a bare click); past it the release restores it under the pointer (Restore, then
    /// rebaseAfterRestore()), as a moving sample would have.
    [[nodiscard]] Step finish(int mouseX, int mouseY) noexcept
    {
        return step(mouseX, mouseY);
    }

    /// After a Restore, with the pointer now at (@p mouseX, @p mouseY): where to put the restored
    /// window, @p restoredWidth wide, so the pointer keeps its place on the title bar: its proportion
    /// across (computeRestoreFromMaximizedDragX()) and its distance below the top
    /// (computeRestoreFromMaximizedDragY(), kept at or below the maximized window's top, which is the
    /// work area's) (#2715). The drag goes on from there, still relative to the original press.
    [[nodiscard]] std::pair<int, int> rebaseAfterRestore(int restoredWidth, int mouseX, int mouseY) noexcept
    {
        const int dx = mouseX - m_StartMouseX;
        const int dy = mouseY - m_StartMouseY;
        const int adjustedX =
            computeRestoreFromMaximizedDragX(m_StartMouseX, m_MaximizedWindowX, m_MaximizedWindowWidth, restoredWidth) + dx;
        const int adjustedY = computeRestoreFromMaximizedDragY(m_StartMouseY, m_MaximizedWindowY, mouseY, m_MaximizedWindowY);
        // Later moves add the pointer's offset from the press to the start, so the start is this
        // position less that offset: another sample at this pointer position is not a move.
        m_StartWindowX = adjustedX - dx;
        m_StartWindowY = adjustedY - dy;
        m_LastAppliedX = adjustedX;
        m_LastAppliedY = adjustedY;
        m_PendingRestore = false;
        return {adjustedX, adjustedY};
    }

    [[nodiscard]] bool pendingRestore() const noexcept
    {
        return m_PendingRestore;
    }

  private:
    int m_StartMouseX = 0;
    int m_StartMouseY = 0;
    int m_StartWindowX = 0;
    int m_StartWindowY = 0;
    int m_LastAppliedX = 0;
    int m_LastAppliedY = 0;
    bool m_PendingRestore = false;
    int m_MaximizedWindowX = 0;
    int m_MaximizedWindowY = 0;
    int m_MaximizedWindowWidth = 0;
};

/// Holds a window dragged off a maximize under the pointer for a moment after the restore (#2761). On
/// X11 under a window manager, SDL reports the restore at once, but the window manager can move the
/// window to its own saved restore position a little later (about 150 ms on WSLg), after the drag has
/// already placed it under the pointer. A moving pointer moves the window again on its own; this covers
/// the frames when it doesn't, including after the button is released. Only a return to that stale
/// restore position is undone, never another position the window manager chooses (a clamp below a
/// panel, a snap). No event says when the window manager is done, so it lasts SETTLE_SECONDS.
class RestoreSettle
{
  public:
    static constexpr double SETTLE_SECONDS = 1.0;
    /// How often to ask again while the window is back at the stale position: the move just asked for
    /// takes a round trip to show up.
    static constexpr double RETRY_SECONDS = 0.1;

    /// The drag restored the window, which was to restore to (@p staleX, @p staleY), and put it at
    /// (@p x, @p y) instead, at time @p now.
    void start(int x, int y, int staleX, int staleY, double now) noexcept
    {
        m_TargetX = x;
        m_TargetY = y;
        m_StaleX = staleX;
        m_StaleY = staleY;
        m_Until = now + SETTLE_SECONDS;
        m_NextAsk = now + RETRY_SECONDS;
    }

    /// The drag moved the window on, to (@p x, @p y).
    void retarget(int x, int y) noexcept
    {
        m_TargetX = x;
        m_TargetY = y;
    }

    /// Stops holding the window: another drag, a resize, or a maximize takes over.
    void stop() noexcept
    {
        m_Until.reset();
    }

    [[nodiscard]] bool active() const noexcept
    {
        return m_Until.has_value();
    }

    /// The window's live position at time @p now: where to move it back to, when it's at the stale
    /// restore position and it's time to ask again. Nothing once SETTLE_SECONDS have passed.
    [[nodiscard]] std::optional<std::pair<int, int>> check(int liveX, int liveY, double now) noexcept
    {
        if (!m_Until.has_value() || now >= *m_Until)
        {
            m_Until.reset();
            return std::nullopt;
        }
        const bool atStale = liveX == m_StaleX && liveY == m_StaleY;
        const bool atTarget = liveX == m_TargetX && liveY == m_TargetY;
        if (!atStale || atTarget || now < m_NextAsk)
        {
            return std::nullopt;
        }
        m_NextAsk = now + RETRY_SECONDS;
        return std::pair{m_TargetX, m_TargetY};
    }

  private:
    int m_TargetX = 0;
    int m_TargetY = 0;
    int m_StaleX = 0;
    int m_StaleY = 0;
    std::optional<double> m_Until; ///< set by start(); check() acts until then
    double m_NextAsk = 0.0;
};

/// A resize from a window edge or corner. The position follows every sample; the size is committed at
/// most every SIZE_COMMIT_INTERVAL_SECONDS, the latest one held back until then (or until the end of
/// the drag), and dropped if the pointer comes back to the committed size first. Begun with
/// moveWithShrink (Linux), a move that shrinks the window waits for its size instead (#5151): moved
/// first at its old size, it would reach past its far edge, and a window manager that keeps windows on
/// the display (GNOME's) pulls it back, so the edge across from the pointer creeps. A WindowResizedEvent
/// for a commit is raised at most every RESIZE_EVENT_INTERVAL_SECONDS, and only for a new pixel size.
class ResizeTracker
{
  public:
    static constexpr double SIZE_COMMIT_INTERVAL_SECONDS = 1.0 / 20.0;
    static constexpr double RESIZE_EVENT_INTERVAL_SECONDS = 1.0 / 120.0;

    /// What one sample asks of the window (#4415): each part is there or not, with its values, so neither can be
    /// read without them.
    struct Step
    {
        std::optional<std::pair<int, int>> moveTo; ///< move the window to (x, y)
        std::optional<std::pair<int, int>> size;   ///< resize the window to (width, height): a commit
        /// Before moving, shrink the window to this (#5151): only for a move held back with its size
        /// (moveWithShrink), from the size last committed, not the window's reported one, which on X11
        /// can lag a resize the window manager hasn't answered yet.
        std::optional<std::pair<int, int>> sizeFirst;
    };

    /// The press on @p edge: the pointer and the window's rectangle in global coordinates, at @p now.
    void begin(ResizeEdge edge, int mouseX, int mouseY, WindowRect window, double now, bool moveWithShrink = false) noexcept
    {
        *this = {};
        m_Edge = edge;
        m_MoveWithShrink = moveWithShrink;
        m_StartMouseX = mouseX;
        m_StartMouseY = mouseY;
        m_Start = window;
        m_LastApplied = window;
        m_LastSizeCommitTime = now;
    }

    /// The pointer now, in global coordinates, with the window's minimum size, at @p now.
    [[nodiscard]] Step step(int mouseX, int mouseY, int minWidth, int minHeight, double now) noexcept
    {
        const WindowRect target = computeResizeGeometry(m_Edge,
                                                        m_Start.x,
                                                        m_Start.y,
                                                        m_Start.width,
                                                        m_Start.height,
                                                        mouseX - m_StartMouseX,
                                                        mouseY - m_StartMouseY,
                                                        minWidth,
                                                        minHeight);
        Step result;
        const bool shrinks = target.width < m_LastApplied.width || target.height < m_LastApplied.height;
        if (target.x == m_LastApplied.x && target.y == m_LastApplied.y)
        {
            m_PendingMove.reset();
        }
        else if (m_MoveWithShrink && shrinks)
        {
            m_PendingMove = std::pair{target.x, target.y}; // with the size, below or at the end of the drag
        }
        else
        {
            result.moveTo = std::pair{target.x, target.y};
            m_LastApplied.x = target.x;
            m_LastApplied.y = target.y;
            m_PendingMove.reset();
        }
        if (target.width != m_LastApplied.width || target.height != m_LastApplied.height)
        {
            if (now - m_LastSizeCommitTime >= SIZE_COMMIT_INTERVAL_SECONDS)
            {
                result.size = std::pair{target.width, target.height};
                if (m_PendingMove.has_value())
                {
                    result.sizeFirst = sizeBeforeResizeMove({m_LastApplied.width, m_LastApplied.height}, *result.size);
                }
                m_LastApplied.width = target.width;
                m_LastApplied.height = target.height;
                m_LastSizeCommitTime = now;
                m_Pending.reset();
                if (m_PendingMove.has_value())
                {
                    result.moveTo = m_PendingMove;
                    m_LastApplied.x = m_PendingMove->first;
                    m_LastApplied.y = m_PendingMove->second;
                    m_PendingMove.reset();
                }
            }
            else
            {
                m_Pending = std::pair{target.width, target.height};
            }
        }
        else
        {
            // Back at the committed size: a held-back size would now jump the window to one the
            // pointer has left, so it is dropped.
            m_Pending.reset();
        }
        return result;
    }

    /// The size held back for the end of the drag, if any.
    [[nodiscard]] std::optional<std::pair<int, int>> pendingSize() const noexcept
    {
        return m_Pending;
    }

    /// The move held back with that size (moveWithShrink), if any.
    [[nodiscard]] std::optional<std::pair<int, int>> pendingMove() const noexcept
    {
        return m_PendingMove;
    }

    /// The size to give the window before that move, as Step::sizeFirst, if any.
    [[nodiscard]] std::optional<std::pair<int, int>> pendingSizeFirst() const noexcept
    {
        if (!m_PendingMove.has_value() || !m_Pending.has_value())
        {
            return std::nullopt;
        }
        return sizeBeforeResizeMove({m_LastApplied.width, m_LastApplied.height}, *m_Pending);
    }

    /// The window's final rectangle for a release with the pointer at @p mouseX, @p mouseY (global),
    /// with the window's minimum size, or nothing when the window already has it. Unlike step(), no
    /// commit interval applies: the release is the end of the drag. It covers pointer motion no step()
    /// saw: the frames that call step() may be held while the size changes (Core's resize present
    /// bound, #882), and a move followed by a release within one hold reaches only the release, which
    /// carries the pointer position. Records the rectangle as applied.
    [[nodiscard]] std::optional<WindowRect> finish(int mouseX, int mouseY, int minWidth, int minHeight) noexcept
    {
        const WindowRect target = computeResizeGeometry(m_Edge,
                                                        m_Start.x,
                                                        m_Start.y,
                                                        m_Start.width,
                                                        m_Start.height,
                                                        mouseX - m_StartMouseX,
                                                        mouseY - m_StartMouseY,
                                                        minWidth,
                                                        minHeight);
        m_Pending.reset();
        m_PendingMove.reset();
        if (target.x == m_LastApplied.x && target.y == m_LastApplied.y && target.width == m_LastApplied.width &&
            target.height == m_LastApplied.height)
        {
            return std::nullopt;
        }
        m_LastApplied = target;
        return target;
    }

    /// After a size commit: whether to raise a WindowResizedEvent for the window's new @p pixelWidth x
    /// @p pixelHeight at @p now. Recorded as raised when it says so.
    [[nodiscard]] bool takeResizeEvent(int pixelWidth, int pixelHeight, double now) noexcept
    {
        const bool pixelSizeChanged = pixelWidth != m_LastEventPixelWidth || pixelHeight != m_LastEventPixelHeight;
        if (!pixelSizeChanged || now - m_LastEventTime < RESIZE_EVENT_INTERVAL_SECONDS)
        {
            return false;
        }
        m_LastEventPixelWidth = pixelWidth;
        m_LastEventPixelHeight = pixelHeight;
        m_LastEventTime = now;
        return true;
    }

    [[nodiscard]] ResizeEdge edge() const noexcept
    {
        return m_Edge;
    }

  private:
    ResizeEdge m_Edge = ResizeEdge::None;
    int m_StartMouseX = 0;
    int m_StartMouseY = 0;
    WindowRect m_Start{};
    WindowRect m_LastApplied{};
    std::optional<std::pair<int, int>> m_Pending;
    std::optional<std::pair<int, int>> m_PendingMove;
    bool m_MoveWithShrink = false;
    double m_LastSizeCommitTime = 0.0;
    int m_LastEventPixelWidth = 0;
    int m_LastEventPixelHeight = 0;
    double m_LastEventTime = 0.0;
};

} // namespace App
