#include "FindHandlesDialog.h"

#include "AuthorizeWording.h"
#include "Domain/HandleSearch.h"
#include "Domain/Worker.h"
#include "Platform/IProcessActions.h"
#include "Platform/IProcessModules.h"
#include "Platform/IProcessOpenFiles.h"
#include "Platform/ThreadName.h"
#include "Platform/Utf8CaseFold.h"
#include "RestartAsAdministratorButton.h"
#include "UI/CellText.h"
#include "UI/ChromeWidgets.h"
#include "UI/DialogMetrics.h"
#include "UI/FrameOutline.h"
#include "UI/IconsFontAwesome6.h"
#include "UI/LabelledText.h"
#include "UI/Theme.h"
#include "UI/Widgets.h"

#include <imgui.h>

#include <algorithm>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <format>
#include <memory>
#include <numeric>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <utility>
#include <vector>

#include <misc/cpp/imgui_stdlib.h>

namespace App
{

namespace
{

constexpr const char* FIND_HANDLES_POPUP_ID = "###FindHandles";
constexpr const char* FIND_HANDLES_CLOSE_LABEL = "Close";
constexpr const char* QUERY_HINT = "A file, folder or library name, or part of its path";
constexpr float FIND_HANDLES_BUTTON_MIN_EM = 7.5F;
constexpr float FIND_HANDLES_DIALOG_WIDTH_EM = 56.0F;
constexpr float RESULTS_HEIGHT_EM = 20.0F;

using Domain::HandleSearch::HandleMatch;
using Domain::HandleSearch::MatchList;
using Domain::HandleSearch::SearchPublication;

[[nodiscard]] std::strong_ordering compareOn(FindHandlesColumn column, const HandleMatch& a, const HandleMatch& b)
{
    switch (column)
    {
    case FindHandlesColumn::Process:
        return Platform::compareFolded(a.process, b.process);
    case FindHandlesColumn::Pid:
        return a.target.pid <=> b.target.pid;
    case FindHandlesColumn::Kind:
        return Domain::HandleSearch::kindLabel(a.kind) <=> Domain::HandleSearch::kindLabel(b.kind);
    case FindHandlesColumn::Path:
        return Platform::compareFolded(a.path, b.path);
    }
    return std::strong_ordering::equal;
}

} // namespace

bool findHandlesOffersAuthorizedSearch(const SearchPublication& publication, bool canSearchAuthorized) noexcept
{
    return publication.done && !publication.denied.empty() && canSearchAuthorized;
}

bool findHandlesOffersRestart(const SearchPublication& publication, bool canSearchAuthorized, bool restartOffered) noexcept
{
    return RestartAsAdministrator::offersRestart(publication.done && !publication.denied.empty(), canSearchAuthorized, restartOffered);
}

std::string findHandlesStatus(const SearchPublication& publication, bool workerReturned)
{
    if (publication.version == 0)
    {
        return "Type a name and press Find.";
    }
    const std::size_t found = publication.matches.size();
    const bool stoppedUnpublished = !publication.done && workerReturned;
    std::string status = (publication.done || stoppedUnpublished)
                           ? std::format("{} processes searched", publication.searched)
                           : std::format("Searching... {} of {} processes", publication.searched, publication.total);
    status += std::format(" \xC2\xB7 {} found{}", found, publication.truncated ? " (the first ones)" : "");
    if (!publication.denied.empty())
    {
        status += std::format(" \xC2\xB7 {} couldn't be read", publication.denied.size());
    }
    if (publication.failed > 0)
    {
        status += std::format(" \xC2\xB7 {} failed", publication.failed);
    }
    if (publication.exited > 0)
    {
        status += std::format(" \xC2\xB7 {} ended first", publication.exited);
    }
    if (publication.partlyNamed > 0)
    {
        status += std::format(" \xC2\xB7 {} only partly read", publication.partlyNamed); // a handle didn't answer (Windows)
    }
    if (!publication.failure.empty())
    {
        status += " \xC2\xB7 " + publication.failure; // a reader threw or memory ran out (#3335)
    }
    else if (stoppedUnpublished)
    {
        status += " \xC2\xB7 The search stopped before it finished"; // not even its failure could be published
    }
    return status;
}

std::vector<std::size_t> orderFindHandlesMatches(const MatchList& matches, FindHandlesColumn column, bool ascending)
{
    std::vector<std::size_t> order;
    extendFindHandlesOrder(order, matches, column, ascending);
    return order;
}

void extendFindHandlesOrder(std::vector<std::size_t>& order, const MatchList& matches, FindHandlesColumn column, bool ascending)
{
    if (order.size() > matches.size())
    {
        order.clear(); // not an order of these matches' first ones: order them all
    }
    const std::size_t ordered = order.size();
    if (ordered == matches.size())
    {
        return; // nothing new
    }
    // Each match once, in a flat table: a list's operator[] looks up its chunk, and the sort reads matches often.
    std::vector<const HandleMatch*> table;
    table.reserve(matches.size());
    for (const HandleMatch& match : matches)
    {
        table.push_back(&match);
    }
    const auto before = [&table, column, ascending](std::size_t ia, std::size_t ib)
    {
        const HandleMatch& a = *table[ia];
        const HandleMatch& b = *table[ib];
        std::strong_ordering result = compareOn(column, a, b);
        if (result == 0)
        {
            result = a.target.pid <=> b.target.pid;
        }
        if (result == 0)
        {
            return a.path < b.path; // ties stay A-Z whichever way the column sorts
        }
        return ascending ? result < 0 : result > 0;
    };
    // The new matches sorted on their own, then merged in (#3888): both steps are stable, and every new index is past
    // every ordered one, so equal matches keep the order found, as one stable sort of them all would leave them.
    order.resize(matches.size());
    const auto middle = order.begin() + static_cast<std::ptrdiff_t>(ordered);
    std::ranges::iota(middle, order.end(), ordered);
    std::ranges::stable_sort(middle, order.end(), before);
    std::ranges::inplace_merge(order, middle, before);
}

void runFindHandlesSearch(std::span<const Domain::HandleSearch::SearchProcess> processes,
                          const Domain::HandleSearch::Readers& readers,
                          bool authorized,
                          SearchPublication start,
                          const std::stop_source& cancel,
                          const std::stop_token& workerStop,
                          const Domain::HandleSearch::Publish& publish,
                          std::span<const Domain::HandleSearch::SearchSources> sources) noexcept
{
    // Stop pressed while the job was queued signalled only the search's own source: then it runs with that token,
    // already signalled, and reads nothing. Otherwise it runs with the worker's, which Stop signals too
    // (cancelCurrent()) once the job is in flight, as do the worker's stop and destructor.
    const std::stop_token stop = cancel.stop_requested() ? cancel.get_token() : workerStop;
    Domain::HandleSearch::run(processes, readers, authorized, std::move(start), publish, stop, sources);
}

FindHandlesDialog::~FindHandlesDialog()
{
    // The worker stops between processes (or inside a password prompt) and is joined before the readers go; so are
    // the retired ones, whose threads have ended or are ending.
    m_Worker.reset();
    m_Retired.clear();
}

FindHandlesDialog::Capabilities FindHandlesDialog::capabilitiesOf(const Platform::IProcessOpenFilesReader* openFiles,
                                                                  const Platform::IProcessModulesReader* modules)
{
    return Capabilities{
        .openFiles = openFiles != nullptr && openFiles->hasOpenFiles(),
        .modules = modules != nullptr && modules->hasModules(),
        .authorize = (openFiles != nullptr && openFiles->canReadAuthorized()) || (modules != nullptr && modules->canReadAuthorized()),
    };
}

void FindHandlesDialog::setReaders(std::unique_ptr<Platform::IProcessOpenFilesReader> openFiles,
                                   std::unique_ptr<Platform::IProcessModulesReader> modules,
                                   Capabilities capabilities)
{
    m_OpenFiles = std::move(openFiles);
    m_Modules = std::move(modules);
    m_Capabilities = capabilities;
}

std::shared_ptr<const SearchPublication> FindHandlesDialog::publication() const noexcept
{
    if (m_Worker != nullptr)
    {
        // The worker's generations carry the search's own version, so one older than the search just begun is the
        // last search's: the begun one shows until the worker gets to it.
        if (const auto latest = m_Worker->latest();
            latest != nullptr && latest->version > 0 && (m_Begun == nullptr || latest->value.version >= m_Begun->version))
        {
            return {latest, &latest->value}; // shares the publication's ownership
        }
    }
    return m_Begun;
}

bool FindHandlesDialog::jobActive() const noexcept
{
    return m_Worker != nullptr && (m_Worker->queued() > 0 || m_Worker->busy());
}

bool FindHandlesDialog::workerRunning() const noexcept
{
    return m_Worker != nullptr && m_Worker->state() == Domain::WorkerState::Running;
}

std::size_t FindHandlesDialog::retiredWorkers() const noexcept
{
    return m_Retired.size();
}

std::size_t FindHandlesDialog::workersRetired() const noexcept
{
    return m_WorkersRetired;
}

void FindHandlesDialog::reapRetiredWorkers() noexcept
{
    // A retired worker is closed, and its thread ends by itself; destroying it once it has returned joins at once.
    std::erase_if(m_Retired, [](const std::unique_ptr<SearchWorker>& worker) { return worker->threadExited(); });
}

void FindHandlesDialog::retireIdleWorker() noexcept
{
    reapRetiredWorkers();
    // Submits come from this thread only, so a worker with nothing queued or in flight has no job coming; its last
    // generation is published before the job returns, and latest() stays readable after close().
    if (workerRunning() && !jobActive())
    {
        static_cast<void>(m_Worker->close());
    }
}

bool FindHandlesDialog::searching() const noexcept
{
    // The job first: it ends after its last publication, so once it has, that publication is the one read.
    if (!jobActive())
    {
        return false;
    }
    const std::shared_ptr<const SearchPublication> current = publication();
    return current != nullptr && current->version > 0 && !current->done;
}

void FindHandlesDialog::failToStart() noexcept
{
    // No thread, or no memory for the job (#3335): the search just begun ends as one that couldn't start, if even
    // that can be shown. When it can't, the begun one stays, and with no job behind it, it doesn't read as running.
    try
    {
        if (m_Begun != nullptr)
        {
            SearchPublication failed = *m_Begun;
            failed.done = true;
            failed.failure = "The search couldn't start";
            ++failed.version;
            m_Begun = std::make_shared<const SearchPublication>(std::move(failed));
        }
    }
    catch (...) // NOLINT(bugprone-empty-catch) - nothing is left to report with; see above
    {}
}

void FindHandlesDialog::startSearch(std::vector<Domain::HandleSearch::SearchProcess> processes,
                                    std::vector<Domain::HandleSearch::SearchSources> sources,
                                    bool authorized,
                                    SearchPublication start)
{
    try
    {
        m_Begun = std::make_shared<const SearchPublication>(start); // so searching() is true from this frame on
    }
    catch (...)
    {
        return; // no memory even to show it begin: the search doesn't, and the last results stay
    }
    reapRetiredWorkers();
    try
    {
        // A closed or failed worker takes no more work: the next search gets a new one. The old one is set aside,
        // not destroyed, since its destructor would join its thread here, on the UI thread (#4149); it is destroyed
        // once the thread has returned. When even setting it aside fails (no memory), the search can't start.
        if (m_Worker != nullptr && m_Worker->state() != Domain::WorkerState::Running)
        {
            m_Retired.push_back(std::move(m_Worker)); // not moved from when it throws
            ++m_WorkersRetired;
        }
        if (m_Worker == nullptr)
        {
            m_Worker = std::make_unique<SearchWorker>(
                SearchWorker::Options{
                    .threadName = Platform::FIND_HANDLES_THREAD_NAME,
                    .capacity = 1,
                    .admission = Domain::Admission::DropOldest,
                },
                [](SearchJob& job, const std::stop_token& stop, SearchWorker::JobContext& context)
                {
                    // Every generation wakes the frame loop (the worker's finish() and progress()),
                    // so the progress line moves as the walk does. run() catches what publishing
                    // throws.
                    runFindHandlesSearch(
                        job.processes,
                        job.readers,
                        job.authorized,
                        std::move(job.start),
                        job.cancel,
                        stop,
                        [&context](SearchPublication generation)
                        {
                            if (generation.done)
                            {
                                context.finish(std::move(generation));
                            }
                            else
                            {
                                context.progress(std::move(generation));
                            }
                        },
                        job.sources);
                });
        }
        SearchJob job{
            .processes = std::move(processes),
            .sources = std::move(sources),
            .readers =
                {
                    .openFiles = m_Capabilities.openFiles ? m_OpenFiles.get() : nullptr,
                    .modules = m_Capabilities.modules ? m_Modules.get() : nullptr,
                },
            .authorized = authorized,
            .start = std::move(start),
            .cancel = std::stop_source{}, // allocates its shared state: inside the try
        };
        m_SearchCancel = job.cancel;
        // A search starts only once the last one ended (Find and Authenticate show only then), so nothing is in
        // flight to cancel: the worker's capacity of one and DropOldest keep it so regardless.
        const Domain::SubmitResult submitted = m_Worker->submit(std::move(job));
        if (submitted == Domain::SubmitResult::Refused || submitted == Domain::SubmitResult::Closed)
        {
            failToStart();
        }
    }
    catch (...)
    {
        failToStart();
    }
}

bool FindHandlesDialog::renderQueryRow()
{
    const bool running = searching();
    const ImGuiStyle& style = ImGui::GetStyle();
    const float buttonWidth = UI::Widgets::footerButtonWidth({"Find", "Stop"}, FIND_HANDLES_BUTTON_MIN_EM);
    ImGui::SetNextItemWidth(std::max(ImGui::GetFontSize() * 8.0F, ImGui::GetContentRegionAvail().x - buttonWidth - style.ItemSpacing.x));
    if (std::exchange(m_FocusQuery, false))
    {
        ImGui::SetKeyboardFocusHere();
    }
    bool entered = false;
    {
        const UI::Widgets::FrameOutlineScope frameOutline;
        entered = ImGui::InputTextWithHint("##query", QUERY_HINT, &m_Query, ImGuiInputTextFlags_EnterReturnsTrue);
    }
    ImGui::SameLine();
    if (running)
    {
        if (ImGui::Button("Stop", ImVec2(buttonWidth, 0.0F)))
        {
            // The search's own stop, for a job still queued, and the worker's job in flight: the walk stops between
            // processes and publishes what it has as done.
            m_SearchCancel.request_stop();
            if (m_Worker != nullptr)
            {
                m_Worker->cancelCurrent(); // the job in flight, if it is no longer queued
            }
        }
        return false;
    }
    const bool typed = m_Query.find_first_not_of(" \t") != std::string::npos;
    ImGui::BeginDisabled(!typed);
    const bool pressed = ImGui::Button("Find", ImVec2(buttonWidth, 0.0F));
    ImGui::EndDisabled();
    return typed && (pressed || entered);
}

std::optional<FindHandlesAction> FindHandlesDialog::renderResults(const SearchPublication& publication)
{
    constexpr ImGuiTableFlags TABLE_FLAGS = ImGuiTableFlags_Resizable | ImGuiTableFlags_Sortable | ImGuiTableFlags_RowBg |
                                            ImGuiTableFlags_BordersOuter | ImGuiTableFlags_BordersV | ImGuiTableFlags_ScrollY |
                                            ImGuiTableFlags_ScrollX | ImGuiTableFlags_SizingFixedFit;
    const float em = ImGui::GetFontSize();
    if (!ImGui::BeginTable("##FindHandlesResults", 4, TABLE_FLAGS, ImVec2(0.0F, em * RESULTS_HEIGHT_EM)))
    {
        return std::nullopt;
    }
    ImGui::TableSetupScrollFreeze(0, 1);
    ImGui::TableSetupColumn("Process", ImGuiTableColumnFlags_DefaultSort, em * 10.0F, static_cast<ImGuiID>(FindHandlesColumn::Process));
    ImGui::TableSetupColumn("PID", ImGuiTableColumnFlags_None, em * 4.5F, static_cast<ImGuiID>(FindHandlesColumn::Pid));
    ImGui::TableSetupColumn("Kind", ImGuiTableColumnFlags_None, em * 5.0F, static_cast<ImGuiID>(FindHandlesColumn::Kind));
    ImGui::TableSetupColumn("Path", ImGuiTableColumnFlags_WidthStretch, 0.0F, static_cast<ImGuiID>(FindHandlesColumn::Path));
    ImGui::TableHeadersRow();
    bool resort = false;
    if (ImGuiTableSortSpecs* specs = ImGui::TableGetSortSpecs(); specs != nullptr && specs->SpecsDirty)
    {
        if (specs->SpecsCount > 0)
        {
            m_SortColumn = static_cast<FindHandlesColumn>(specs->Specs[0].ColumnUserID);
            m_SortAscending = specs->Specs[0].SortDirection != ImGuiSortDirection_Descending;
        }
        specs->SpecsDirty = false;
        resort = true;
    }
    if (resort || m_OrderVersion != publication.version)
    {
        // A generation of the search already ordered shares that one's matches and adds some (#3888): only the
        // new ones are sorted and merged in. A new search, or a new column or direction, orders them all.
        if (resort || !publication.matches.extends(m_Ordered))
        {
            m_Order.clear();
        }
        extendFindHandlesOrder(m_Order, publication.matches, m_SortColumn, m_SortAscending);
        m_Ordered = publication.matches; // its chunks, shared: no match is copied
        m_OrderVersion = publication.version;
    }

    std::optional<FindHandlesAction> action;
    const auto& scheme = UI::Theme::get().scheme();
    ImGuiListClipper clipper;
    clipper.Begin(static_cast<int>(m_Order.size()));
    while (clipper.Step())
    {
        for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i)
        {
            const HandleMatch& match = publication.matches[m_Order[static_cast<std::size_t>(i)]];
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::PushID(i);
            if (ImGui::Selectable(
                    "##row", m_Selected == match.target, ImGuiSelectableFlags_SpanAllColumns | ImGuiSelectableFlags_AllowDoubleClick))
            {
                // Selecting a row selects its process; a double-click shows it in Process Details.
                m_Selected = match.target;
                action = FindHandlesAction{.target = match.target, .showDetails = ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)};
            }
            ImGui::PopID();
            ImGui::SameLine(0.0F, 0.0F);
            UI::Widgets::cellText(match.process);
            ImGui::TableNextColumn();
            UI::Widgets::cellText(std::to_string(match.target.pid));
            ImGui::TableNextColumn();
            UI::Widgets::cellText(Domain::HandleSearch::kindLabel(match.kind));
            ImGui::TableNextColumn();
            if (match.deleted)
            {
                UI::Widgets::labelledTextColored(scheme.textMuted, {}, match.path, " (deleted)");
            }
            else
            {
                UI::Widgets::cellText(match.path);
            }
        }
    }
    ImGui::EndTable();
    return action;
}

std::optional<FindHandlesAction> FindHandlesDialog::render(const ProcessList& processes)
{
    // Before every early return: a search that finishes while the dialog is closed still frees its thread (#3893).
    retireIdleWorker();
    if (m_ShowRequested)
    {
        ImGui::OpenPopup(FIND_HANDLES_POPUP_ID);
        m_ShowRequested = false;
        m_FocusQuery = true;
    }
    m_Open = ImGui::IsPopupOpen(FIND_HANDLES_POPUP_ID);
    if (!m_Open)
    {
        return std::nullopt;
    }

    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    static const std::string title = std::string(ICON_FA_MAGNIFYING_GLASS "  Find handles") + FIND_HANDLES_POPUP_ID; // a constant (#4382)
    UI::Widgets::centerNextDialog(m_LastWorkSize);
    const float width = std::min((FIND_HANDLES_DIALOG_WIDTH_EM * ImGui::GetFontSize()) + (ImGui::GetStyle().WindowPadding.x * 2.0F),
                                 UI::DialogMetrics::computeDialogMaxExtent(viewport->WorkSize.x));
    ImGui::SetNextWindowSize(ImVec2(width, 0.0F));
    std::optional<FindHandlesAction> action;
    if (!ImGui::BeginPopupModal(title.c_str(), nullptr, ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoSavedSettings))
    {
        return action;
    }
    UI::Widgets::keepCurrentWindowInViewport();
    const bool escaped = UI::Widgets::dialogEscapePressed();
    const auto& theme = UI::Theme::get();

    ImGui::PushTextWrapPos(0.0F);
    ImGui::TextUnformatted("Which processes have a file or folder open, or a library loaded, whose path contains this text.");
    ImGui::PopTextWrapPos();
    ImGui::Spacing();
    if (renderQueryRow())
    {
        std::vector<Domain::HandleSearch::SearchProcess> all = processes ? processes() : std::vector<Domain::HandleSearch::SearchProcess>{};
        const std::shared_ptr<const SearchPublication> last = publication();
        const std::uint64_t version = (last != nullptr ? last->version : 0) + 1;
        Domain::HandleSearch::SearchPublication start = Domain::HandleSearch::startFor(m_Query, all.size(), version);
        m_Selected.reset();
        startSearch(std::move(all), {}, false, std::move(start));
    }

    const bool workerReturned = !jobActive(); // before the load, as in searching()
    const std::shared_ptr<const SearchPublication> current = publication();
    const SearchPublication empty;
    const SearchPublication& shown = current != nullptr ? *current : empty;
    action = renderResults(shown);
    // The status line is built again only for a new publication (or when the worker returns), not every frame (#4382).
    // The cache keeps the publication it was built for alive, so a new one can never be mistaken for it by address.
    if (!m_StatusBuilt || m_StatusFor != current || m_StatusWorkerReturned != workerReturned)
    {
        m_StatusText = findHandlesStatus(shown, workerReturned);
        m_StatusFor = current;
        m_StatusWorkerReturned = workerReturned;
        m_StatusBuilt = true;
        ++m_StatusBuilds;
    }
    ImGui::TextColored(theme.scheme().textMuted, "%s", m_StatusText.c_str());

    // Another user's processes (or, on Windows, an elevated or protected one): an administrator can search them,
    // after one prompt.
    if (findHandlesOffersAuthorizedSearch(shown, m_Capabilities.authorize))
    {
        ImGui::SameLine();
        if (ImGui::SmallButton(AuthorizeWording::SEARCH_LABEL))
        {
            // Only the sources each process was refused (#3357): what was read already isn't found twice.
            startSearch(Domain::HandleSearch::processesOf(shown.denied),
                        Domain::HandleSearch::sourcesOf(shown.denied),
                        true,
                        Domain::HandleSearch::startAuthorizedAfter(shown, shown.version + 1));
        }
        ImGui::SetItemTooltip("%s", AuthorizeWording::SEARCH_TOOLTIP);
    }
    // With no helper to search them, "Restart as administrator..." in its place (#3669).
    else if (findHandlesOffersRestart(shown, m_Capabilities.authorize, RestartAsAdministrator::offered()))
    {
        ImGui::SameLine();
        static_cast<void>(RestartAsAdministrator::drawButton());
    }

    const UI::Widgets::DialogFooterButton closeButton{.label = FIND_HANDLES_CLOSE_LABEL, .fills = nullptr, .tooltip = nullptr};
    const UI::Widgets::DialogFooterAction pressed =
        UI::Widgets::dialogFooter(closeButton, {}, UI::Widgets::footerButtonWidth({FIND_HANDLES_CLOSE_LABEL}, FIND_HANDLES_BUTTON_MIN_EM));
    // A double-click goes to Process Details, another tab: the dialog closes on the way.
    if (pressed == UI::Widgets::DialogFooterAction::Primary || escaped || (action.has_value() && action->showDetails))
    {
        // A search still running keeps going: its results are there when the dialog opens again.
        m_Open = false;
        ImGui::CloseCurrentPopup();
    }
    ImGui::EndPopup();
    return action;
}

} // namespace App
