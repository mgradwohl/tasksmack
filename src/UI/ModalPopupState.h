#pragma once

#include <imgui.h>

#include <utility>

namespace UI::Widgets
{

/// A modal popup's open, is-open and close-on-dismiss steps, in one place (#4384): the dialogs that open one
/// for a row action each wrote them as three bools, and the copies drifted. Call request() to ask for the popup
/// and dismiss() to close it unapplied (the selection moved on); each frame, beginFrame() opens a requested popup
/// and says whether it is open, and inside BeginPopupModal(), closeIfDismissed() closes it for a dismiss() and
/// close() for the dialog's own Apply or Cancel.
///
/// Three flags, not one phase: request() on a popup that is already open (another process's row) keeps it open
/// and asks again, and a dismiss() after that must still close the popup ImGui has open.
class ModalPopupState
{
  public:
    /// Ask for the popup; it opens at the next beginFrame(). A dismiss() the last popup never consumed is
    /// dropped, so it can't close this one.
    void request() noexcept
    {
        m_ShowRequested = true;
        m_DismissRequested = false;
    }

    /// Close the popup unapplied at the next closeIfDismissed(); a request not yet opened is dropped.
    void dismiss() noexcept
    {
        m_ShowRequested = false;
        m_DismissRequested = m_Open;
    }

    /// Asked for or open: the panel starts no other row action meanwhile.
    [[nodiscard]] bool pending() const noexcept
    {
        return m_ShowRequested || m_Open;
    }

    /// Asked for and not opened yet: the next beginFrame() opens it. A dialog that focuses a field on opening
    /// reads this before beginFrame().
    [[nodiscard]] bool openRequested() const noexcept
    {
        return m_ShowRequested;
    }

    /// Open as of the last beginFrame(), and not closed since.
    [[nodiscard]] bool isOpen() const noexcept
    {
        return m_Open;
    }

    /// Opens @p popupId if it was requested, and records whether it is open. @return Whether it is open: false
    /// means there is nothing to draw this frame.
    bool beginFrame(const char* popupId)
    {
        if (takeOpenRequest())
        {
            ImGui::OpenPopup(popupId);
        }
        markOpen(ImGui::IsPopupOpen(popupId));
        return m_Open;
    }

    /// Inside BeginPopupModal(): closes the popup if dismiss() asked for it. @return Whether it closed; the
    /// caller then calls EndPopup() and draws nothing more.
    bool closeIfDismissed()
    {
        if (!takeDismiss())
        {
            return false;
        }
        ImGui::CloseCurrentPopup();
        return true;
    }

    /// Inside BeginPopupModal(): the dialog's own Apply or Cancel closes it.
    void close()
    {
        m_Open = false;
        ImGui::CloseCurrentPopup();
    }

    /// beginFrame()'s steps without ImGui, for tests: takes the open request, and records whether the popup is
    /// open.
    [[nodiscard]] bool takeOpenRequest() noexcept
    {
        return std::exchange(m_ShowRequested, false);
    }
    void markOpen(bool open) noexcept
    {
        m_Open = open;
    }

    /// closeIfDismissed()'s step without ImGui, for tests: takes a pending dismiss, and marks the popup closed.
    [[nodiscard]] bool takeDismiss() noexcept
    {
        if (!std::exchange(m_DismissRequested, false))
        {
            return false;
        }
        m_Open = false;
        return true;
    }

  private:
    bool m_ShowRequested = false;
    bool m_DismissRequested = false;
    bool m_Open = false; // As of the last beginFrame()
};

} // namespace UI::Widgets
