#include "BrokerRequestMapping.h"

#include "Platform/BrokerProtocol.h"
#include "Platform/BrokerSessionRules.h"
#include "Platform/IProcessActions.h"
#include "Platform/IProcessConnections.h"
#include "Platform/IProcessEnvironment.h"
#include "Platform/IProcessMemoryMap.h"
#include "Platform/IProcessModules.h"
#include "Platform/IProcessOpenFiles.h"
#include "Platform/IProcessThreads.h"
#include "Platform/IServiceActions.h"

#include <exception>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace Platform::BrokerServer
{

namespace
{

// One act() per action kind. A kind is an action when handleRequest()'s visitor hands it to handleAction().

[[nodiscard]] Broker::ActionResult act(const Broker::SignalRequest& request, IProcessActions& actions)
{
    switch (request.signal)
    {
    case Broker::Signal::Terminate:
        return Broker::ActionResult::from(actions.terminate(request.target));
    case Broker::Signal::Kill:
        return Broker::ActionResult::from(actions.kill(request.target));
    case Broker::Signal::Suspend:
        return Broker::ActionResult::from(actions.stop(request.target));
    case Broker::Signal::Resume:
        return Broker::ActionResult::from(actions.resume(request.target));
    }
    return {.success = false, .errorMessage = "Not an action", .successNote = {}};
}

[[nodiscard]] Broker::ActionResult act(const Broker::PriorityRequest& request, IProcessActions& actions)
{
    return Broker::ActionResult::from(actions.setPriority(request.target, request.nice));
}

[[nodiscard]] Broker::ActionResult act(const Broker::IoPriorityRequest& request, IProcessActions& actions)
{
    return Broker::ActionResult::from(actions.setIoPriority(request.target, request.ioClass, request.level));
}

[[nodiscard]] Broker::ActionResult act(const Broker::AffinityRequest& request, IProcessActions& actions)
{
    return Broker::ActionResult::from(actions.setAffinity(request.target, request.cpus));
}

/// By its IPv4 TCP endpoints (#3358): the actions look the connection up again and refuse one the target doesn't hold.
[[nodiscard]] Broker::ActionResult act(const Broker::CloseConnectionRequest& request, IProcessActions& actions)
{
    return Broker::ActionResult::from(actions.closeTcpConnection(request.target, request.tcpConnection));
}

/// An off with the class TaskSmack remembers the on replaced (#3327): set here first, replacing any this helper
/// kept from an earlier on, so the off restores it though this helper never saw the on. The actions ignore a
/// Realtime class from the wire (#3776). The on's reply carries the class it replaced back.
[[nodiscard]] Broker::ActionResult act(const Broker::EfficiencyModeRequest& request, IProcessActions& actions)
{
    if (!request.on && request.restorePriorityClass != 0)
    {
        actions.setEfficiencyPriorityClassToRestore(request.target, request.restorePriorityClass);
    }
    return Broker::ActionResult::from(actions.setEfficiencyMode(request.target, request.on));
}

/// One thread suspended, resumed or ended (#3069): the actions check the thread is the target's.
[[nodiscard]] Broker::ActionResult act(const Broker::ThreadActionRequest& request, IProcessActions& actions)
{
    return Broker::ActionResult::from(actions.actOnThread(request.target, request.tid, request.threadCreateTime, request.action));
}

} // namespace

namespace
{

// One handler per read kind (#2514). Each runs with the helper's privilege (elevated, on Windows) for the
// TaskSmack that started it, so each says what it allows. A reader that throws gives
// its kind's failure, never an escaped exception.

/// Process Details' environment (#2309): the reader checks the target's identity (PID and start time)
/// itself and never logs a value (#179).
[[nodiscard]] Broker::Response handleEnvironment(const Broker::EnvironmentRequest& read, const Readers& readers)
{
    if (readers.environment == nullptr)
    {
        return Broker::ErrorReply{.message = "This helper doesn't read environments"};
    }
    try
    {
        return Broker::EnvironmentReply{.result = readers.environment->readEnvironment(read.target)};
    }
    catch (...)
    {
        return Broker::EnvironmentReply{.result = {.status = EnvironmentReadStatus::Failed, .variables = {}}};
    }
}

/// Process Details' modules (#2309): the reader checks the target's identity itself.
[[nodiscard]] Broker::Response handleModules(const Broker::ModulesRequest& read, const Readers& readers)
{
    if (readers.modules == nullptr)
    {
        return Broker::ErrorReply{.message = "This helper doesn't list modules"};
    }
    try
    {
        return Broker::ModulesReply{.result = readers.modules->readModules(read.target)};
    }
    catch (...)
    {
        return Broker::ModulesReply{.result = {.status = ModulesReadStatus::Failed, .modules = {}, .detail = {}}};
    }
}

/// Process Details' open files (#2309): the reader checks the target's identity itself.
[[nodiscard]] Broker::Response handleOpenFiles(const Broker::OpenFilesRequest& read, const Readers& readers)
{
    if (readers.openFiles == nullptr)
    {
        return Broker::ErrorReply{.message = "This helper doesn't list open files"};
    }
    try
    {
        return Broker::OpenFilesReply{.result = readers.openFiles->readOpenFiles(read.target)};
    }
    catch (...)
    {
        OpenFilesReadResult failed;
        failed.status = OpenFilesReadStatus::Failed;
        return Broker::OpenFilesReply{.result = std::move(failed)};
    }
}

/// Find handles' administrator pass (#3578): every target read in one batch of the reader's (beginBatch(): on Windows,
/// one walk of the system handle table), in order. Stops once OPEN_FILES_BATCH_BUDGET has passed, after at least one
/// read, and answers with the results so far; the client asks again for the rest. A read that throws is that
/// target's failure, and the rest are still read.
[[nodiscard]] Broker::Response handleOpenFilesBatch(const Broker::OpenFilesBatchRequest& read, const Readers& readers)
{
    if (readers.openFiles == nullptr)
    {
        return Broker::ErrorReply{.message = "This helper doesn't list open files"};
    }
    struct BatchScope
    {
        explicit BatchScope(IProcessOpenFilesReader& reader) : m_Reader(reader)
        {
            m_Reader.beginBatch();
        }
        ~BatchScope()
        {
            m_Reader.endBatch();
        }
        BatchScope(const BatchScope&) = delete;
        BatchScope& operator=(const BatchScope&) = delete;
        BatchScope(BatchScope&&) = delete;
        BatchScope& operator=(BatchScope&&) = delete;

      private:
        IProcessOpenFilesReader& m_Reader;
    };
    try
    {
        const auto deadline = Broker::idleNow(readers.clock) + OPEN_FILES_BATCH_BUDGET;
        Broker::OpenFilesBatchReply reply;
        reply.results.reserve(read.targets.size());
        const BatchScope batch(*readers.openFiles);
        for (const ProcessTarget& target : read.targets)
        {
            if (!reply.results.empty() && Broker::idleNow(readers.clock) >= deadline)
            {
                break; // the rest in the client's next request
            }
            try
            {
                reply.results.push_back(readers.openFiles->readOpenFiles(target));
            }
            catch (...)
            {
                OpenFilesReadResult failed;
                failed.status = OpenFilesReadStatus::Failed;
                reply.results.push_back(std::move(failed));
            }
        }
        return reply;
    }
    catch (...) // the batch's walk, or no memory for the reply
    {
        return Broker::ErrorReply{.message = "The open files couldn't be read"};
    }
}

/// Process Details' threads (#3069): the reader checks the target's identity itself.
[[nodiscard]] Broker::Response handleThreads(const Broker::ThreadsRequest& read, const Readers& readers)
{
    if (readers.threads == nullptr)
    {
        return Broker::ErrorReply{.message = "This helper doesn't list threads"};
    }
    try
    {
        return Broker::ThreadsReply{.result = readers.threads->readThreads(read.target)};
    }
    catch (...)
    {
        return Broker::ThreadsReply{.result = {.status = ThreadsReadStatus::Failed, .threads = {}, .detail = {}}};
    }
}

/// Process Details' memory map (#3665): the reader checks the target's identity itself and reads only the region
/// list, never the process's memory.
[[nodiscard]] Broker::Response handleMemoryMap(const Broker::MemoryMapRequest& read, const Readers& readers)
{
    if (readers.memoryMap == nullptr)
    {
        return Broker::ErrorReply{.message = "This helper doesn't read memory maps"};
    }
    try
    {
        return Broker::MemoryMapReply{.result = readers.memoryMap->readMemoryMap(read.target)};
    }
    catch (...)
    {
        return Broker::MemoryMapReply{.result = {.status = MemoryMapReadStatus::Failed, .mappings = {}, .detail = {}, .truncated = false}};
    }
}

/// Process Details' connections (#2309): the reader checks the target's identity itself.
[[nodiscard]] Broker::Response handleConnections(const Broker::ConnectionsRequest& read, const Readers& readers)
{
    if (readers.connections == nullptr)
    {
        return Broker::ErrorReply{.message = "This helper doesn't list connections"};
    }
    try
    {
        return Broker::ConnectionsReply{.result = readers.connections->readConnections(read.target)};
    }
    catch (...)
    {
        return Broker::ConnectionsReply{.result = {.status = ConnectionsReadStatus::Failed, .connections = {}, .detail = {}}};
    }
}

/// Replace Task Manager (#3072): a helper without the handler answers with an error. The handler
/// checks the path itself; one that throws is a failed ActionResult.
[[nodiscard]] Broker::Response handleTaskManagerReplacement(const Broker::TaskManagerReplacementRequest& request, const Readers& readers)
{
    if (!readers.taskManagerReplacement)
    {
        return Broker::ErrorReply{.message = "This helper doesn't replace Task Manager"};
    }
    try
    {
        return readers.taskManagerReplacement(request);
    }
    catch (const std::exception& error)
    {
        return Broker::ActionResult{
            .success = false,
            .errorMessage = std::string("Replacing Task Manager failed: ") + error.what(),
            .successNote = {},
        };
    }
    catch (...)
    {
        return Broker::ActionResult{.success = false, .errorMessage = "Replacing Task Manager failed", .successNote = {}};
    }
}

/// A session's Disconnect or Sign out (#3076): a helper without the handler answers with an error.
[[nodiscard]] Broker::Response handleSessionAction(const Broker::SessionActionRequest& request, const Readers& readers)
{
    if (!readers.sessionAction)
    {
        return Broker::ErrorReply{.message = "This helper doesn't act on sessions"};
    }
    try
    {
        return Broker::ServiceActionReply{.result = readers.sessionAction(request)};
    }
    catch (const std::exception& error)
    {
        return Broker::ServiceActionReply{.result = ServiceActionResult::failed(std::string("The session action failed: ") + error.what())};
    }
    catch (...)
    {
        return Broker::ServiceActionReply{.result = ServiceActionResult::failed("The session action failed")};
    }
}

/// An action on a process (act()): the platform's actions re-verify the target (PID and start time)
/// before acting.
template<typename ActionRequest> [[nodiscard]] Broker::Response handleAction(const ActionRequest& request, IProcessActions& actions)
{
    try
    {
        return act(request, actions);
    }
    catch (const std::exception& e)
    {
        return Broker::ActionResult{.success = false, .errorMessage = e.what(), .successNote = {}};
    }
    catch (...)
    {
        return Broker::ActionResult{.success = false, .errorMessage = "The action failed", .successNote = {}};
    }
}

/// handleRequest()'s visitor: one overload per request kind and no generic one, so a kind added to Broker::Request
/// without a handler here doesn't compile (#4425), as one without an encoder doesn't (BrokerProtocol.cpp).
struct RequestHandler
{
    // NOLINTBEGIN(cppcoreguidelines-avoid-const-or-ref-data-members) - lives only inside handleRequest(), as its arguments do
    IProcessActions& actions;
    const Readers& readers;
    // NOLINTEND(cppcoreguidelines-avoid-const-or-ref-data-members)

    /// Nor does a kind that derives from another, or converts to one: without this it would go to that one's handler.
    template<typename OtherRequest> Broker::Response operator()(const OtherRequest& request) const = delete;

    [[nodiscard]] Broker::Response operator()(const Broker::Hello& hello) const
    {
        return Broker::HelloReply{.version = Broker::PROTOCOL_VERSION, .accepted = hello.version == Broker::PROTOCOL_VERSION};
    }
    [[nodiscard]] Broker::Response operator()(const Broker::EnvironmentRequest& request) const
    {
        return handleEnvironment(request, readers);
    }
    [[nodiscard]] Broker::Response operator()(const Broker::ModulesRequest& request) const
    {
        return handleModules(request, readers);
    }
    [[nodiscard]] Broker::Response operator()(const Broker::OpenFilesRequest& request) const
    {
        return handleOpenFiles(request, readers);
    }
    [[nodiscard]] Broker::Response operator()(const Broker::OpenFilesBatchRequest& request) const
    {
        return handleOpenFilesBatch(request, readers);
    }
    [[nodiscard]] Broker::Response operator()(const Broker::ConnectionsRequest& request) const
    {
        return handleConnections(request, readers);
    }
    [[nodiscard]] Broker::Response operator()(const Broker::ThreadsRequest& request) const
    {
        return handleThreads(request, readers);
    }
    [[nodiscard]] Broker::Response operator()(const Broker::MemoryMapRequest& request) const
    {
        return handleMemoryMap(request, readers);
    }
    [[nodiscard]] Broker::Response operator()(const Broker::TaskManagerReplacementRequest& request) const
    {
        return handleTaskManagerReplacement(request, readers);
    }
    [[nodiscard]] Broker::Response operator()(const Broker::SessionActionRequest& request) const
    {
        return handleSessionAction(request, readers);
    }
    [[nodiscard]] Broker::Response operator()(const Broker::SignalRequest& request) const
    {
        return handleAction(request, actions);
    }
    [[nodiscard]] Broker::Response operator()(const Broker::PriorityRequest& request) const
    {
        return handleAction(request, actions);
    }
    [[nodiscard]] Broker::Response operator()(const Broker::IoPriorityRequest& request) const
    {
        return handleAction(request, actions);
    }
    [[nodiscard]] Broker::Response operator()(const Broker::AffinityRequest& request) const
    {
        return handleAction(request, actions);
    }
    [[nodiscard]] Broker::Response operator()(const Broker::CloseConnectionRequest& request) const
    {
        return handleAction(request, actions);
    }
    [[nodiscard]] Broker::Response operator()(const Broker::EfficiencyModeRequest& request) const
    {
        return handleAction(request, actions);
    }
    [[nodiscard]] Broker::Response operator()(const Broker::ThreadActionRequest& request) const
    {
        return handleAction(request, actions);
    }
};

} // namespace

/// The reply to @p request: the handshake, a read through its handler above, or an action (#2514).
Broker::Response handleRequest(const Broker::Request& request, IProcessActions& actions, const Readers& readers)
{
    return std::visit(RequestHandler{.actions = actions, .readers = readers}, request);
}

} // namespace Platform::BrokerServer
