#pragma once

// Process Details' collapsible Open files section (#183), beside Modules (ProcessModulesView.h) and in
// its shape: the selected process's open descriptors (Linux) or File handles (Windows) in an
// FD / TYPE / MODE / PATH table (HANDLE / TYPE / PATH on Windows), sortable by any column (by
// descriptor by default), filterable by path or type, with the count in the section's header.
//
// The panel owns the IProcessOpenFilesReader (Platform::makeProcessOpenFilesReader()) and passes it to
// update() from its per-frame update path. Unlike Modules and Connections, nothing is read on a timer
// or on opening: a scan walks every descriptor (Linux) or the system handle table (Windows), so it runs
// only when the "Scan open files" / "Rescan" button is clicked, on a worker
// (Detail::LazyBackgroundRead::ON_DEMAND), with a progress bar meanwhile. The results stay until the
// next scan or a different process is selected; closing the section mid-scan drops that scan.
// render() only draws the last scan, formatted once.
//
// Everything but render() is defined here, free of ImGui; render() is run headless in
// tests/App/test_ProcessOpenFilesViewRender.cpp.

#include "Domain/ProcessOpenFiles.h"
#include "Domain/Utf8Sanitize.h"
#include "LazyBackgroundRead.h"
#include "Platform/AsciiCase.h"
#include "Platform/IProcessActions.h"
#include "Platform/IProcessOpenFiles.h"
#include "Platform/ThreadName.h"
#include "Platform/Utf8CaseFold.h"
#include "ProcessEnvironmentView.h"
#include "SectionCaches.h"
#include "UI/Format.h"

#include <algorithm>
#include <chrono>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <functional>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace App
{

namespace Detail
{

/// Rows the table shows before it scrolls inside the section.
inline constexpr std::size_t OPEN_FILES_TABLE_MAX_VISIBLE_ROWS = 12;

/// The line shown in place of the table for a read that did not succeed; empty for Ok.
[[nodiscard]] constexpr std::string_view openFilesStatusText(Platform::OpenFilesReadStatus status) noexcept
{
    switch (status)
    {
    case Platform::OpenFilesReadStatus::Ok:
        return {};
    case Platform::OpenFilesReadStatus::PermissionDenied:
        return "Access denied: a protected or elevated process, or another user's";
    case Platform::OpenFilesReadStatus::ProcessExited:
        return "Process exited";
    case Platform::OpenFilesReadStatus::Unsupported:
        return "Not available on this platform";
    case Platform::OpenFilesReadStatus::IdentityUnknown:
        return "Not available for this process";
    case Platform::OpenFilesReadStatus::Failed:
        break;
    }
    return "Could not be read";
}

/// The table's columns, also its sort keys (the ImGui column user IDs).
enum class OpenFilesColumn : std::uint8_t
{
    Descriptor,
    Type,
    Mode,
    Path,
};

} // namespace Detail

/// The Open files section for the process Process Details shows.
class ProcessOpenFilesView
{
  public:
    /// One open file as the table shows it: the raw row (for sorting) and its text, formatted once per read.
    struct Row
    {
        Platform::OpenFile file;
        std::string descriptor; ///< "3", "0x1A4"
        std::string type;       ///< "File", "Socket", ...
        std::string mode;       ///< "rw", "w append", or empty (Windows)
        std::string path;       ///< the path, "socket:[1234]", "/tmp/x (deleted)", or "(name not read)"
    };

    /// Draws the section: a collapsing "Open files (N)" header and, while it is open, the scan button
    /// (nothing scanned yet), the progress bar (scanning), or the Rescan button with the last scan's
    /// time over its filter box and table or status line. Draws nothing when @p hasOpenFiles is false.
    void render(bool hasOpenFiles);

    /// The section's rows as its Copy button copies them (#4033): tab-separated under the column names, in the current
    /// sort order, the ones the filter hides included.
    [[nodiscard]] std::string copyText() const;

    /// The panel's per-frame update. Never blocks: takes in a finished scan, notes a running one's
    /// progress, and starts the scan the button asked for. The caller keeps @p reader alive until a scan
    /// in flight finishes (the destructor waits for it).
    /// @return Whether it started a scan.
    bool update(Platform::IProcessOpenFilesReader* reader, const Platform::ProcessTarget& target, float deltaSeconds)
    {
        takeFinishedRead(target, false);
        m_ScanProgress = (reader != nullptr && m_Read.inFlight()) ? reader->handlesScanned() : 0;
        return m_Read.startAuthorizedOrDue(
            reader,
            target,
            deltaSeconds,
            [](const Platform::IProcessOpenFilesReader& r) { return r.hasOpenFiles(); },
            [](Platform::IProcessOpenFilesReader& r, const Platform::ProcessTarget& t) { return r.readOpenFiles(t); },
            std::identity{},
            [this](Platform::OpenFilesReadResult&& failed) { applyResult(std::move(failed)); });
    }

    /// Asks for a scan, as clicking "Scan open files" or "Rescan" does; update() starts it.
    void requestScan() noexcept
    {
        m_Read.request();
    }

    /// A scan was asked for and its result has not arrived (the progress bar shows).
    [[nodiscard]] bool scanning() const noexcept
    {
        return m_Read.requestOutstanding();
    }

    /// Whether the status line offers "Authenticate to read" (#2309): the read was refused for want of
    /// permission and the reader can read as an administrator.
    [[nodiscard]] bool offersAuthenticateToRead() const noexcept
    {
        return m_Read.offersAuthorizedRead(m_HasRead && m_Status == Platform::OpenFilesReadStatus::PermissionDenied);
    }

    /// Whether the last read was refused for want of permission, with no read in flight: where no helper can
    /// read it as an administrator, the status line offers "Restart as administrator..." (#3658).
    [[nodiscard]] bool readRefusedForPermission() const noexcept
    {
        return m_Read.refusedAndIdle(m_HasRead && m_Status == Platform::OpenFilesReadStatus::PermissionDenied);
    }

    /// "Authenticate to read" was pressed: the next update() reads as an administrator.
    void requestAuthorizedRead() noexcept
    {
        m_Read.requestAuthorized();
    }

    /// Waits for the read in flight, if any, and takes it in as update() would (tests only).
    void finishPendingRead(const Platform::ProcessTarget& target)
    {
        takeFinishedRead(target, true);
    }

    /// A different process was selected: drop its files (and a scan in flight) and go back to the scan
    /// button. The sort and the filter are viewing preferences and stay.
    void onSelectionChanged() noexcept
    {
        m_Read.reset();
        m_HasRead = false;
        m_Status = Platform::OpenFilesReadStatus::Ok;
        m_Detail.clear();
        m_ScannedText.clear();
        m_StatusText.clear();
        m_Truncated = false;
        m_NamesIncomplete = false;
        m_ScanProgress = 0;
        m_Rows.clear();
        m_Filtered.reset();
    }

    /// Takes in a read: its status and notes and, for Ok, its files formatted and sorted.
    void applyResult(Platform::OpenFilesReadResult result)
    {
        m_HasRead = true;
        m_ScannedAtEpochSeconds = static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count());
        m_Status = result.status;
        m_Detail = std::move(result.detail);
        // The two lines the section shows from a scan, formatted once per scan, not every frame (#4382).
        buildScannedText(std::time(nullptr));
        m_StatusText = std::string(Detail::openFilesStatusText(m_Status));
        if (m_Status == Platform::OpenFilesReadStatus::Failed && !m_Detail.empty())
        {
            m_StatusText += ": " + m_Detail;
        }
        ++m_TextBuilds;
        m_Truncated = result.truncated;
        m_NamesIncomplete = result.namesIncomplete;
        m_HexDescriptors = result.hexDescriptors;
        m_Rows.clear();
        m_Rows.reserve(result.files.size());
        for (Platform::OpenFile& file : result.files)
        {
            // The shown path is well-formed UTF-8 (#4301); file keeps the raw bytes.
            std::string path = Domain::sanitizedUtf8(file.path);
            if (file.deleted)
            {
                path += " (deleted)";
            }
            else if (path.empty() && file.kind == Platform::OpenFileKind::Other)
            {
                path = "(name not read)";
            }
            std::string descriptor = Domain::OpenFiles::formatDescriptor(file.descriptor, result.hexDescriptors);
            std::string type(Domain::OpenFiles::kindLabel(file.kind));
            std::string mode = Domain::OpenFiles::formatMode(file.flags);
            m_Rows.push_back({
                .file = std::move(file),
                .descriptor = std::move(descriptor),
                .type = std::move(type),
                .mode = std::move(mode),
                .path = std::move(path),
            });
        }
        sortRows();
    }

    void markDrawnOpen() noexcept
    {
        m_Read.markDrawnOpen();
    }

    /// Sorts by @p column, as clicking its header does. Ties fall back to the descriptor.
    void setSort(Detail::OpenFilesColumn column, bool ascending)
    {
        m_SortColumn = column;
        m_SortAscending = ascending;
        sortRows();
    }

    /// Sets the filter text, as typing in the filter box does.
    void setFilter(std::string filter)
    {
        m_Filter = std::move(filter);
    }

    /// Indices into rows() whose path or type contains the filter (ignoring case). Cached until the rows
    /// or the filter change.
    [[nodiscard]] std::span<const std::size_t> filteredRows()
    {
        return m_Filtered.get(
            m_Rows.size(),
            m_Filter,
            [this](std::size_t i)
            { return Platform::containsFoldedCase(m_Rows[i].path, m_Filter) || Platform::containsFoldedCase(m_Rows[i].type, m_Filter); });
    }

    /// Whether any row has open flags: the Mode column is left out when none does (Windows).
    [[nodiscard]] bool hasModes() const noexcept
    {
        return std::ranges::any_of(m_Rows, [](const Row& row) { return row.file.flags.has_value(); });
    }

    [[nodiscard]] bool hasRead() const noexcept
    {
        return m_HasRead;
    }

    [[nodiscard]] Platform::OpenFilesReadStatus status() const noexcept
    {
        return m_Status;
    }

    /// The last read's files, in the current sort order.
    [[nodiscard]] std::span<const Row> rows() const noexcept
    {
        return m_Rows;
    }

  private:
    void takeFinishedRead(const Platform::ProcessTarget& target, bool wait)
    {
        if (auto result = m_Read.takeFinished(target, wait))
        {
            applyResult(std::move(*result));
        }
    }

    [[nodiscard]] static Platform::OpenFilesReadResult failedRead(std::string detail)
    {
        Platform::OpenFilesReadResult result;
        result.status = Platform::OpenFilesReadStatus::Failed;
        result.detail = std::move(detail);
        return result;
    }

    [[nodiscard]] static std::strong_ordering compareOn(Detail::OpenFilesColumn column, const Row& a, const Row& b) noexcept
    {
        switch (column)
        {
        case Detail::OpenFilesColumn::Type:
            return a.file.kind <=> b.file.kind;
        case Detail::OpenFilesColumn::Mode:
            return a.mode <=> b.mode;
        case Detail::OpenFilesColumn::Path:
            return a.path <=> b.path;
        case Detail::OpenFilesColumn::Descriptor:
            break;
        }
        return a.file.descriptor <=> b.file.descriptor;
    }

    void sortRows()
    {
        const Detail::OpenFilesColumn column = m_SortColumn;
        const bool ascending = m_SortAscending;
        std::ranges::stable_sort(m_Rows,
                                 [column, ascending](const Row& a, const Row& b)
                                 {
                                     if (const auto primary = compareOn(column, a, b); primary != 0)
                                     {
                                         return ascending ? primary < 0 : primary > 0;
                                     }
                                     return a.file.descriptor < b.file.descriptor;
                                 });
        m_Filtered.markDirty();
    }

    void renderTable();

  public:
    /// Formats the scan time again when the day has turned since it was (#4382): "Scanned Yesterday 23:58" must not
    /// stay "Scanned 23:58:12" past midnight. Cheap: one comparison until then. The panel calls it each frame.
    void refreshScannedText(std::time_t now)
    {
        if (m_HasRead && now >= m_ScannedTextValidUntil)
        {
            buildScannedText(now);
            ++m_TextBuilds;
        }
    }

    /// When the scan time's text next needs formatting (tests only).
    [[nodiscard]] std::time_t scannedTextValidUntilForTesting() const noexcept
    {
        return m_ScannedTextValidUntil;
    }

    /// How often the scan time and status lines were built (#4382): once per scan taken in, not once per frame.
    [[nodiscard]] std::size_t textBuildsForTesting() const noexcept
    {
        return m_TextBuilds;
    }

  private:
    void buildScannedText(std::time_t now)
    {
        m_ScannedText = "Scanned " + UI::Format::formatEpochDateTimeShort(m_ScannedAtEpochSeconds);
        // Good until the local day turns, but looked at again at least every quarter hour: a clock change moves the
        // midnight this counts to by an hour, and the reformat is a few hundred nanoseconds.
        constexpr std::int64_t RECHECK_SECONDS = 900;
        const std::int64_t untilMidnight = UI::Format::secondsUntilLocalMidnight(now);
        m_ScannedTextValidUntil = now + static_cast<std::time_t>(std::clamp<std::int64_t>(untilMidnight, 1, RECHECK_SECONDS));
    }

    bool m_HasRead = false;
    Platform::OpenFilesReadStatus m_Status = Platform::OpenFilesReadStatus::Ok;
    std::string m_Detail;
    std::string m_ScannedText;                 // "Scanned 12:04:31", built when the scan is taken in (#4382)
    std::string m_StatusText;                  // the line for a read that did not list files, built with it
    std::size_t m_TextBuilds = 0;              // how often those two were built, for tests
    bool m_Truncated = false;                  // the read listed only the first MAX_OPEN_FILES
    bool m_NamesIncomplete = false;            // some handles were not named (Windows)
    bool m_HexDescriptors = false;             // Windows handles: the column is HANDLE, not FD
    std::time_t m_ScannedTextValidUntil = 0;   // the text above is formatted again from this time on (#4382)
    std::uint64_t m_ScannedAtEpochSeconds = 0; // when the last scan was taken in ("Scanned 12:04:31")
    std::size_t m_ScanProgress = 0;            // handles typed so far by the scan in flight (Windows; 0 on Linux)
    std::vector<Row> m_Rows;
    Detail::OpenFilesColumn m_SortColumn = Detail::OpenFilesColumn::Descriptor;
    bool m_SortAscending = true;
    std::string m_Filter;
    Detail::FilteredRows m_Filtered; // the rows the filter lets through, cached (#3887)
    Detail::CountedHeader m_Header;  // the header with the count, formatted when it changes

    // The scan in flight, the request for it and the "Authenticate to read" request (#2309). Destroying
    // the view waits for at most one read.
    Detail::LazyBackgroundRead<Platform::OpenFilesReadResult> m_Read{
        Detail::LazyBackgroundRead<Platform::OpenFilesReadResult>::ON_DEMAND, Platform::OPEN_FILES_READ_THREAD_NAME, &failedRead};
};

} // namespace App
