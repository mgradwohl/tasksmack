// Tests for the privileged helper's request mapping (#2307, #2309), Windows' helper's since #3580 (#2517):
// handleRequest() onto IProcessActions and the readers, with mocks. The pipe's session loop has its own
// tests: test_BrokerPipe.cpp (Windows).

#include "Mocks/MockProbes.h"
#include "Platform/BrokerProtocol.h"
#include "Platform/BrokerRequestMapping.h"
#include "Platform/CpuAffinity.h"
#include "Platform/IProcessActions.h"
#include "Platform/IProcessConnections.h"
#include "Platform/IProcessEnvironment.h"
#include "Platform/IProcessMemoryMap.h"
#include "Platform/IProcessModules.h"
#include "Platform/IProcessOpenFiles.h"
#include "Platform/IProcessThreads.h"
#include "Platform/IServiceActions.h"
#include "Platform/IUserSessions.h"

#include <gtest/gtest.h>

#include <chrono>
#include <cstdint>
#include <optional>
#include <stdexcept>
#include <string>
#include <variant>
#include <vector>

namespace Platform
{
namespace
{

constexpr ProcessTarget TARGET{.pid = 4242, .startTimeTicks = 99};

/// Actions whose every call throws, for handleRequest()'s no-throw promise.
class ThrowingActions : public TestMocks::MockProcessActions
{
  public:
    [[nodiscard]] ProcessActionResult terminate(const ProcessTarget& /*target*/) override
    {
        throw std::runtime_error("boom");
    }
};

[[nodiscard]] Broker::ActionResult actionResult(const Broker::Response& response)
{
    const auto* const result = std::get_if<Broker::ActionResult>(&response);
    return result != nullptr ? *result : Broker::ActionResult{.success = false, .errorMessage = "not an ActionResult", .successNote = {}};
}

TEST(BrokerRequestMappingTest, HelloOfThisVersionIsAccepted)
{
    TestMocks::MockProcessActions actions;
    const Broker::Response response = BrokerServer::handleRequest(Broker::Hello{}, actions);
    ASSERT_TRUE(std::holds_alternative<Broker::HelloReply>(response));
    EXPECT_TRUE(std::get<Broker::HelloReply>(response).accepted);
    EXPECT_EQ(std::get<Broker::HelloReply>(response).version, Broker::PROTOCOL_VERSION);
}

TEST(BrokerRequestMappingTest, HelloOfAnotherVersionIsRefused)
{
    TestMocks::MockProcessActions actions;
    const Broker::Response response = BrokerServer::handleRequest(Broker::Hello{.version = Broker::PROTOCOL_VERSION + 1}, actions);
    ASSERT_TRUE(std::holds_alternative<Broker::HelloReply>(response));
    EXPECT_FALSE(std::get<Broker::HelloReply>(response).accepted);
}

TEST(BrokerRequestMappingTest, EachSignalReachesItsAction)
{
    TestMocks::MockProcessActions actions;
    for (const Broker::Signal signal : {Broker::Signal::Terminate, Broker::Signal::Kill, Broker::Signal::Suspend, Broker::Signal::Resume})
    {
        EXPECT_TRUE(actionResult(BrokerServer::handleRequest(Broker::SignalRequest{.target = TARGET, .signal = signal}, actions)).success);
    }
    EXPECT_EQ(actions.terminateCount(), 1);
    EXPECT_EQ(actions.killCount(), 1);
    EXPECT_EQ(actions.stopCount(), 1);
    EXPECT_EQ(actions.resumeCount(), 1);
    EXPECT_EQ(actions.lastTarget(), TARGET);
    EXPECT_EQ(actions.sendSignalCount(), 0) << "no POSIX signal reaches the helper (v26, #3784)";
}

TEST(BrokerRequestMappingTest, PriorityIoPriorityAndAffinityReachTheirActions)
{
    TestMocks::MockProcessActions actions;
    EXPECT_TRUE(actionResult(BrokerServer::handleRequest(Broker::PriorityRequest{.target = TARGET, .nice = -5}, actions)).success);
    EXPECT_EQ(actions.setPriorityCount(), 1);
    EXPECT_EQ(actions.lastSetPriorityNice(), -5);

    EXPECT_TRUE(actionResult(BrokerServer::handleRequest(
                                 Broker::IoPriorityRequest{.target = TARGET, .ioClass = IoPriorityClass::Realtime, .level = 2}, actions))
                    .success);
    EXPECT_EQ(actions.setIoPriorityCount(), 1);
    EXPECT_EQ(actions.lastSetIoPriority().ioClass, IoPriorityClass::Realtime);
    EXPECT_EQ(actions.lastSetIoPriority().level, 2);

    EXPECT_TRUE(
        actionResult(BrokerServer::handleRequest(Broker::AffinityRequest{.target = TARGET, .cpus = CpuAffinity::fromMask(0b101)}, actions))
            .success);
    EXPECT_EQ(actions.setAffinityCount(), 1);
    EXPECT_EQ(actions.lastAffinity(), CpuAffinity::fromMask(0b101));
    EXPECT_EQ(actions.lastTarget(), TARGET);
}

// #3071: a SetEfficiencyMode request reaches setEfficiencyMode() with its target and whether it is on.
TEST(BrokerRequestMappingTest, EfficiencyModeReachesItsAction)
{
    TestMocks::MockProcessActions actions;
    for (const bool on : {true, false})
    {
        const Broker::Response response = BrokerServer::handleRequest(Broker::EfficiencyModeRequest{.target = TARGET, .on = on}, actions);
        EXPECT_TRUE(actionResult(response).success) << on;
        EXPECT_EQ(actions.lastEfficiencyMode(), on);
        EXPECT_EQ(actions.lastTarget(), TARGET);
    }
    EXPECT_EQ(actions.efficiencyModeCount(), 2);

    actions.setEfficiencyModeResult(Platform::ProcessActionResult::error("Process 4242 is a critical system process"));
    const Broker::ActionResult refused =
        actionResult(BrokerServer::handleRequest(Broker::EfficiencyModeRequest{.target = TARGET, .on = true}, actions));
    EXPECT_FALSE(refused.success);
    EXPECT_EQ(refused.errorMessage, "Process 4242 is a critical system process");
}

// #3327 (v22): an off carrying the class TaskSmack remembers sets it first, replacing the helper's, so the helper's
// off restores it though it never saw the on (the actions ignore Realtime, #3776); one carrying 0 (unknown) sets
// nothing. An on's reply carries the class it replaced.
TEST(BrokerRequestMappingTest, AnEfficiencyOffRemembersTheClassItCarriesFirstAndAnOnRepliesWithTheClassItReplaced)
{
    TestMocks::MockProcessActions actions;
    ASSERT_TRUE(actionResult(BrokerServer::handleRequest(
                                 Broker::EfficiencyModeRequest{.target = TARGET, .on = false, .restorePriorityClass = 0x80}, actions))
                    .success);
    EXPECT_EQ(actions.efficiencyLog(), (std::vector<std::string>{"set 0x80", "off"}));
    EXPECT_EQ(actions.efficiencyPriorityClassToRestore(TARGET), std::optional<std::uint32_t>{0x80});

    ASSERT_TRUE(actionResult(BrokerServer::handleRequest(Broker::EfficiencyModeRequest{.target = TARGET, .on = false}, actions)).success);
    EXPECT_EQ(actions.efficiencyLog().back(), "off") << "nothing to remember";
    EXPECT_EQ(actions.efficiencyLog().size(), 3U);
    // An on ignores the field: only an off restores a class.
    Platform::ProcessActionResult turnedOn = Platform::ProcessActionResult::ok();
    turnedOn.priorityClassBefore = 0x4000; // Below normal
    actions.setEfficiencyModeResult(turnedOn);
    const Broker::ActionResult on = actionResult(
        BrokerServer::handleRequest(Broker::EfficiencyModeRequest{.target = TARGET, .on = true, .restorePriorityClass = 0x80}, actions));
    EXPECT_TRUE(on.success);
    EXPECT_EQ(on.priorityClassBefore, 0x4000U);
    EXPECT_EQ(actions.efficiencyLog().back(), "on");
    EXPECT_EQ(actions.efficiencyLog().size(), 4U);
}

// #3358: a CloseConnection request reaches closeTcpConnection() with its IPv4 TCP endpoints, and always that: the
// inode close by socket (#3066) was the Linux helper's, and v26 (#3784) carries no inode. One with no endpoints goes
// there too, for the actions to refuse.
TEST(BrokerRequestMappingTest, CloseConnectionByEndpointsReachesTheTcpClose)
{
    const Platform::TcpConnectionToClose connection{
        .localAddress = {127, 0, 0, 1},
        .localPort = 50000,
        .remoteAddress = {127, 0, 0, 1},
        .remotePort = 8080,
    };
    TestMocks::MockProcessActions actions;
    actions.setCloseConnectionResult(Platform::ProcessActionResult::denied("Closing a connection needs administrator rights"));
    const Broker::ActionResult refused =
        actionResult(BrokerServer::handleRequest(Broker::CloseConnectionRequest{.target = TARGET, .tcpConnection = connection}, actions));
    EXPECT_FALSE(refused.success);
    EXPECT_EQ(refused.errorMessage, "Closing a connection needs administrator rights");
    EXPECT_EQ(actions.closeTcpConnectionCount(), 1);
    EXPECT_EQ(actions.closeConnectionCount(), 0);
    EXPECT_EQ(actions.lastTcpConnection(), connection);
    EXPECT_EQ(actions.lastTarget(), TARGET);

    static_cast<void>(BrokerServer::handleRequest(Broker::CloseConnectionRequest{.target = TARGET}, actions));
    EXPECT_EQ(actions.closeConnectionCount(), 0);
    EXPECT_EQ(actions.closeTcpConnectionCount(), 2);
    EXPECT_EQ(actions.lastTcpConnection(), Platform::TcpConnectionToClose{});
}

// #3069: a ThreadAction request reaches actOnThread() with its target, thread and action; the actions' refusal
// (a thread that isn't the target's, a critical process's) comes back as it stands.
TEST(BrokerRequestMappingTest, ThreadActionReachesItsAction)
{
    TestMocks::MockProcessActions actions;
    Broker::Response response = BrokerServer::handleRequest(
        Broker::ThreadActionRequest{.target = TARGET, .tid = 77, .threadCreateTime = 1234, .action = ThreadAction::End}, actions);
    EXPECT_TRUE(actionResult(response).success);
    EXPECT_EQ(actions.threadActionCount(), 1);
    EXPECT_EQ(actions.lastThreadId(), 77);
    EXPECT_EQ(actions.lastThreadAction(), ThreadAction::End);
    EXPECT_EQ(actions.lastThreadCreateTime(), 1234U) << "the confirmed thread's creation time reaches the check";
    EXPECT_EQ(actions.lastTarget(), TARGET);

    actions.setThreadActionResult(ProcessActionResult::error("Thread 77 belongs to process 9, not process 4242; nothing sent"));
    response =
        BrokerServer::handleRequest(Broker::ThreadActionRequest{.target = TARGET, .tid = 77, .action = ThreadAction::Suspend}, actions);
    EXPECT_FALSE(actionResult(response).success);
    EXPECT_EQ(actionResult(response).errorMessage, "Thread 77 belongs to process 9, not process 4242; nothing sent");
}

TEST(BrokerRequestMappingTest, AFailedActionCarriesItsMessage)
{
    TestMocks::MockProcessActions actions;
    actions.setKillResult(ProcessActionResult::error("Permission denied"));
    const Broker::ActionResult result =
        actionResult(BrokerServer::handleRequest(Broker::SignalRequest{.target = TARGET, .signal = Broker::Signal::Kill}, actions));
    EXPECT_FALSE(result.success);
    EXPECT_EQ(result.errorMessage, "Permission denied");
}

TEST(BrokerRequestMappingTest, AnActionThatThrowsIsAFailedResult)
{
    ThrowingActions actions;
    const Broker::ActionResult result =
        actionResult(BrokerServer::handleRequest(Broker::SignalRequest{.target = TARGET, .signal = Broker::Signal::Terminate}, actions));
    EXPECT_FALSE(result.success);
    EXPECT_FALSE(result.errorMessage.empty());
}

TEST(BrokerRequestMappingTest, AnEnvironmentRequestIsReadThroughTheReader)
{
    TestMocks::MockProcessActions actions;
    TestMocks::MockProcessEnvironmentReader environment;
    environment.setResult({.status = EnvironmentReadStatus::Ok, .variables = {{.name = "HOME", .value = "/root"}}});
    const Broker::Response response =
        BrokerServer::handleRequest(Broker::EnvironmentRequest{.target = TARGET}, actions, {.environment = &environment});
    ASSERT_TRUE(std::holds_alternative<Broker::EnvironmentReply>(response));
    EXPECT_EQ(std::get<Broker::EnvironmentReply>(response).result.status, EnvironmentReadStatus::Ok);
    EXPECT_EQ(environment.lastTarget(), TARGET);
}

TEST(BrokerRequestMappingTest, AnEnvironmentRequestWithoutAReaderIsRefused)
{
    TestMocks::MockProcessActions actions;
    const Broker::Response response = BrokerServer::handleRequest(Broker::EnvironmentRequest{.target = TARGET}, actions);
    EXPECT_TRUE(std::holds_alternative<Broker::ErrorReply>(response));
}

TEST(BrokerRequestMappingTest, ModulesAndOpenFilesRequestsAreReadThroughTheirReaders)
{
    TestMocks::MockProcessActions actions;
    TestMocks::MockProcessModulesReader modules;
    TestMocks::MockProcessOpenFilesReader openFiles;
    const BrokerServer::Readers readers{.environment = nullptr, .modules = &modules, .openFiles = &openFiles, .connections = nullptr};
    EXPECT_TRUE(std::holds_alternative<Broker::ModulesReply>(
        BrokerServer::handleRequest(Broker::ModulesRequest{.target = TARGET}, actions, readers)));
    EXPECT_EQ(modules.readCount(), 1);
    EXPECT_TRUE(std::holds_alternative<Broker::OpenFilesReply>(
        BrokerServer::handleRequest(Broker::OpenFilesRequest{.target = TARGET}, actions, readers)));
    EXPECT_EQ(openFiles.readCount(), 1);
    EXPECT_TRUE(std::holds_alternative<Broker::ErrorReply>(BrokerServer::handleRequest(Broker::ModulesRequest{.target = TARGET}, actions)));
}

TEST(BrokerRequestMappingTest, AConnectionsRequestIsReadThroughItsReader)
{
    TestMocks::MockProcessActions actions;
    TestMocks::MockProcessConnectionsReader connections;
    const BrokerServer::Readers readers{.environment = nullptr, .modules = nullptr, .openFiles = nullptr, .connections = &connections};
    EXPECT_TRUE(std::holds_alternative<Broker::ConnectionsReply>(
        BrokerServer::handleRequest(Broker::ConnectionsRequest{.target = TARGET}, actions, readers)));
    EXPECT_EQ(connections.readCount(), 1);
    EXPECT_TRUE(
        std::holds_alternative<Broker::ErrorReply>(BrokerServer::handleRequest(Broker::ConnectionsRequest{.target = TARGET}, actions)));
}

// #3072: Replace Task Manager goes to its handler, which answers with an ActionResult; one that throws is a
// failed result, and a helper without the handler answers with an error.
TEST(BrokerRequestMappingTest, ReplaceTaskManagerGoesToItsHandlerAndAThrowIsAFailedResult)
{
    TestMocks::MockProcessActions actions;
    BrokerServer::Readers readers;
    Broker::TaskManagerReplacementRequest seen;
    readers.taskManagerReplacement = [&seen](const Broker::TaskManagerReplacementRequest& request)
    {
        seen = request;
        return Broker::ActionResult{.success = true, .errorMessage = {}, .successNote = "on"};
    };
    const Broker::TaskManagerReplacementRequest set{
        .change = Broker::TaskManagerChange::Set, .path = R"(C:\Program Files\TaskSmack\TaskSmack.exe)", .replaceOther = true};
    const Broker::Response response = BrokerServer::handleRequest(set, actions, readers);
    ASSERT_TRUE(std::holds_alternative<Broker::ActionResult>(response));
    EXPECT_TRUE(std::get<Broker::ActionResult>(response).success);
    EXPECT_EQ(std::get<Broker::ActionResult>(response).successNote, "on");
    EXPECT_EQ(seen, set);

    readers.taskManagerReplacement = [](const Broker::TaskManagerReplacementRequest&) -> Broker::ActionResult
    {
        throw std::runtime_error("boom");
    };
    const Broker::Response threw = BrokerServer::handleRequest(set, actions, readers);
    ASSERT_TRUE(std::holds_alternative<Broker::ActionResult>(threw));
    EXPECT_FALSE(std::get<Broker::ActionResult>(threw).success);
    EXPECT_NE(std::get<Broker::ActionResult>(threw).errorMessage.find("boom"), std::string::npos);
    EXPECT_TRUE(std::holds_alternative<Broker::ErrorReply>(BrokerServer::handleRequest(set, actions)));
}

// #3076: a session's Disconnect or Sign out goes to its handler (Windows' helper), answered with a
// ServiceActionReply; one that throws is a failed result, and a helper without it answers with an error.
TEST(BrokerRequestMappingTest, ASessionActionGoesToItsHandlerAndAThrowIsAFailedResult)
{
    TestMocks::MockProcessActions actions;
    BrokerServer::Readers readers;
    Broker::SessionActionRequest seen;
    readers.sessionAction = [&seen](const Broker::SessionActionRequest& request)
    {
        seen = request;
        return ServiceActionResult::succeeded();
    };
    const Broker::SessionActionRequest disconnect{
        .action = SessionAction::Disconnect, .sessionId = 3, .user = "bob", .domain = "PC", .logonUsec = 1'700'000'000'000'000ULL};
    const Broker::Response response = BrokerServer::handleRequest(disconnect, actions, readers);
    ASSERT_TRUE(std::holds_alternative<Broker::ServiceActionReply>(response));
    EXPECT_TRUE(std::get<Broker::ServiceActionReply>(response).result.ok);
    EXPECT_EQ(seen, disconnect);

    readers.sessionAction = [](const Broker::SessionActionRequest&) -> ServiceActionResult
    {
        throw std::runtime_error("boom");
    };
    const Broker::Response threw = BrokerServer::handleRequest(disconnect, actions, readers);
    ASSERT_TRUE(std::holds_alternative<Broker::ServiceActionReply>(threw));
    EXPECT_FALSE(std::get<Broker::ServiceActionReply>(threw).result.ok);
    EXPECT_EQ(std::get<Broker::ServiceActionReply>(threw).result.message, "The session action failed: boom");
    const Broker::Response none = BrokerServer::handleRequest(disconnect, actions);
    ASSERT_TRUE(std::holds_alternative<Broker::ErrorReply>(none));
    EXPECT_EQ(std::get<Broker::ErrorReply>(none).message, "This helper doesn't act on sessions");
}

// --- #2417: what the helper does when a read or an action throws -------------------------------------

/// Readers whose every read throws, for handleRequest()'s no-throw promise.
class ThrowingEnvironmentReader final : public TestMocks::MockProcessEnvironmentReader
{
  public:
    [[nodiscard]] EnvironmentReadResult readEnvironment(const ProcessTarget& /*target*/) override
    {
        throw std::runtime_error("boom");
    }
};

class ThrowingModulesReader final : public TestMocks::MockProcessModulesReader
{
  public:
    [[nodiscard]] ModulesReadResult readModules(const ProcessTarget& /*target*/) override
    {
        throw std::runtime_error("boom");
    }
};

class ThrowingOpenFilesReader final : public TestMocks::MockProcessOpenFilesReader
{
  public:
    [[nodiscard]] OpenFilesReadResult readOpenFiles(const ProcessTarget& /*target*/) override
    {
        throw std::runtime_error("boom");
    }
};

class ThrowingConnectionsReader final : public TestMocks::MockProcessConnectionsReader
{
  public:
    [[nodiscard]] ConnectionsReadResult readConnections(const ProcessTarget& /*target*/) override
    {
        throw std::runtime_error("boom");
    }
};

/// Actions that throw something that isn't a std::exception.
class ThrowingNonStandardActions final : public TestMocks::MockProcessActions
{
  public:
    [[nodiscard]] ProcessActionResult kill(const ProcessTarget& /*target*/) override
    {
        throw 42; // not a std::exception: what the catch-all is for
    }
};

TEST(BrokerRequestMappingTest, AReadThatThrowsIsAFailedReadNotAnEndedHelper)
{
    TestMocks::MockProcessActions actions;
    ThrowingEnvironmentReader environment;
    ThrowingModulesReader modules;
    ThrowingOpenFilesReader openFiles;
    ThrowingConnectionsReader connections;
    BrokerServer::Readers readers{.environment = &environment, .modules = &modules, .openFiles = &openFiles, .connections = &connections};

    const Broker::Response env = BrokerServer::handleRequest(Broker::EnvironmentRequest{.target = TARGET}, actions, readers);
    ASSERT_TRUE(std::holds_alternative<Broker::EnvironmentReply>(env));
    EXPECT_EQ(std::get<Broker::EnvironmentReply>(env).result.status, EnvironmentReadStatus::Failed);

    const Broker::Response mods = BrokerServer::handleRequest(Broker::ModulesRequest{.target = TARGET}, actions, readers);
    ASSERT_TRUE(std::holds_alternative<Broker::ModulesReply>(mods));
    EXPECT_EQ(std::get<Broker::ModulesReply>(mods).result.status, ModulesReadStatus::Failed);

    const Broker::Response files = BrokerServer::handleRequest(Broker::OpenFilesRequest{.target = TARGET}, actions, readers);
    ASSERT_TRUE(std::holds_alternative<Broker::OpenFilesReply>(files));
    EXPECT_EQ(std::get<Broker::OpenFilesReply>(files).result.status, OpenFilesReadStatus::Failed);

    const Broker::Response sockets = BrokerServer::handleRequest(Broker::ConnectionsRequest{.target = TARGET}, actions, readers);
    ASSERT_TRUE(std::holds_alternative<Broker::ConnectionsReply>(sockets));
    EXPECT_EQ(std::get<Broker::ConnectionsReply>(sockets).result.status, ConnectionsReadStatus::Failed);
}

// #3578 (v24): a batch is read in one of the reader's batches (on Windows, one handle-table walk), every target in order.
TEST(BrokerRequestMappingTest, AnOpenFilesBatchIsReadInOneBatchInOrder)
{
    TestMocks::MockProcessActions actions;
    TestMocks::MockProcessOpenFilesReader openFiles;
    OpenFilesReadResult read;
    read.status = OpenFilesReadStatus::Ok;
    read.files.push_back({.descriptor = 4, .kind = OpenFileKind::File, .path = "C:\\a.txt", .flags = std::nullopt, .deleted = false});
    openFiles.setResult(read);
    const BrokerServer::Readers readers{.openFiles = &openFiles};
    constexpr ProcessTarget SECOND{.pid = 8, .startTimeTicks = 3};
    constexpr ProcessTarget THIRD{.pid = 9, .startTimeTicks = 4};

    const Broker::Response response =
        BrokerServer::handleRequest(Broker::OpenFilesBatchRequest{.targets = {TARGET, SECOND, THIRD}}, actions, readers);
    ASSERT_TRUE(std::holds_alternative<Broker::OpenFilesBatchReply>(response));
    const auto& results = std::get<Broker::OpenFilesBatchReply>(response).results;
    ASSERT_EQ(results.size(), 3U);
    EXPECT_EQ(results[2].files.at(0).path, "C:\\a.txt");
    EXPECT_EQ(openFiles.batchesBegun(), 1) << "one walk for the request";
    EXPECT_EQ(openFiles.batchesEnded(), 1);
    EXPECT_EQ(openFiles.readTargets(), (std::vector<ProcessTarget>{TARGET, SECOND, THIRD}));

    const Broker::Response none = BrokerServer::handleRequest(Broker::OpenFilesBatchRequest{.targets = {TARGET}}, actions);
    ASSERT_TRUE(std::holds_alternative<Broker::ErrorReply>(none));
    EXPECT_EQ(std::get<Broker::ErrorReply>(none).message, "This helper doesn't list open files");
}

// The helper answers within its budget with the results so far (at least one), and a read that throws is its target's failure.
TEST(BrokerRequestMappingTest, AnOpenFilesBatchStopsAtItsBudgetAndAThrowIsThatTargetsFailure)
{
    TestMocks::MockProcessActions actions;
    auto now = std::chrono::steady_clock::time_point{};
    /// Each read takes `step` of the test's clock; the second throws.
    class SlowReader final : public TestMocks::MockProcessOpenFilesReader
    {
      public:
        explicit SlowReader(std::chrono::steady_clock::time_point& now) : m_Now(&now)
        {}
        [[nodiscard]] OpenFilesReadResult readOpenFiles(const ProcessTarget& target) override
        {
            *m_Now += step;
            if (++m_Reads == 2)
            {
                throw std::runtime_error("the walk broke");
            }
            return MockProcessOpenFilesReader::readOpenFiles(target);
        }

        std::chrono::seconds step{3};

      private:
        std::chrono::steady_clock::time_point* m_Now;
        int m_Reads = 0;
    };
    SlowReader openFiles(now);
    OpenFilesReadResult read;
    read.status = OpenFilesReadStatus::Ok;
    openFiles.setResult(read);
    const BrokerServer::Readers readers{.openFiles = &openFiles, .clock = [&now] { return now; }};
    constexpr ProcessTarget SECOND{.pid = 8, .startTimeTicks = 3};
    constexpr ProcessTarget THIRD{.pid = 9, .startTimeTicks = 4};

    const Broker::Response response =
        BrokerServer::handleRequest(Broker::OpenFilesBatchRequest{.targets = {TARGET, SECOND, THIRD}}, actions, readers);
    ASSERT_TRUE(std::holds_alternative<Broker::OpenFilesBatchReply>(response));
    const auto& results = std::get<Broker::OpenFilesBatchReply>(response).results;
    ASSERT_EQ(results.size(), 2U) << "6 s of reads passes the 4 s budget: the third waits for the next request";
    EXPECT_EQ(results[0].status, OpenFilesReadStatus::Ok);
    EXPECT_EQ(results[1].status, OpenFilesReadStatus::Failed);
    EXPECT_EQ(openFiles.batchesEnded(), 1);

    // A first read that spends the whole budget is still answered, alone.
    openFiles.step = std::chrono::seconds{5};
    const Broker::Response one = BrokerServer::handleRequest(Broker::OpenFilesBatchRequest{.targets = {THIRD, SECOND}}, actions, readers);
    ASSERT_TRUE(std::holds_alternative<Broker::OpenFilesBatchReply>(one));
    ASSERT_EQ(std::get<Broker::OpenFilesBatchReply>(one).results.size(), 1U);
    EXPECT_EQ(std::get<Broker::OpenFilesBatchReply>(one).results[0].status, OpenFilesReadStatus::Ok);
    EXPECT_EQ(openFiles.readTargets().back(), THIRD);
}

TEST(BrokerRequestMappingTest, AnOpenFilesRequestWithoutAReaderIsRefused)
{
    TestMocks::MockProcessActions actions;
    const Broker::Response response = BrokerServer::handleRequest(Broker::OpenFilesRequest{.target = TARGET}, actions);
    ASSERT_TRUE(std::holds_alternative<Broker::ErrorReply>(response));
    EXPECT_EQ(std::get<Broker::ErrorReply>(response).message, "This helper doesn't list open files");
}

/// A threads reader that counts its reads and answers one thread, or throws (#3069).
class FakeThreadsReader final : public IProcessThreadsReader
{
  public:
    explicit FakeThreadsReader(bool throws = false) : m_Throws(throws)
    {}
    [[nodiscard]] bool hasThreads() const override
    {
        return true;
    }
    [[nodiscard]] ThreadsReadResult readThreads(const ProcessTarget& target) override
    {
        ++m_Reads;
        if (m_Throws)
        {
            throw std::runtime_error("boom");
        }
        ThreadsReadResult result{.status = ThreadsReadStatus::Ok, .threads = {}, .detail = {}};
        result.threads.push_back(
            {.tid = target.pid, .name = "main", .state = 'S', .userTicks = 1, .systemTicks = 2, .nice = 0, .startTicks = 3});
        return result;
    }
    int m_Reads = 0;

  private:
    bool m_Throws = false;
};

// #3069: another user's process's threads, read by the helper's reader, refused without one.
TEST(BrokerRequestMappingTest, AThreadsRequestIsReadThroughItsReader)
{
    TestMocks::MockProcessActions actions;
    FakeThreadsReader threads;
    BrokerServer::Readers readers;
    readers.threads = &threads;
    const Broker::Response response = BrokerServer::handleRequest(Broker::ThreadsRequest{.target = TARGET}, actions, readers);
    ASSERT_TRUE(std::holds_alternative<Broker::ThreadsReply>(response));
    EXPECT_EQ(threads.m_Reads, 1);
    const ThreadsReadResult& result = std::get<Broker::ThreadsReply>(response).result;
    EXPECT_EQ(result.status, ThreadsReadStatus::Ok);
    ASSERT_EQ(result.threads.size(), 1U);
    EXPECT_EQ(result.threads[0].tid, TARGET.pid);

    const Broker::Response none = BrokerServer::handleRequest(Broker::ThreadsRequest{.target = TARGET}, actions);
    ASSERT_TRUE(std::holds_alternative<Broker::ErrorReply>(none));
    EXPECT_EQ(std::get<Broker::ErrorReply>(none).message, "This helper doesn't list threads");

    FakeThreadsReader throwing(true);
    readers.threads = &throwing;
    const Broker::Response failed = BrokerServer::handleRequest(Broker::ThreadsRequest{.target = TARGET}, actions, readers);
    ASSERT_TRUE(std::holds_alternative<Broker::ThreadsReply>(failed));
    EXPECT_EQ(std::get<Broker::ThreadsReply>(failed).result.status, ThreadsReadStatus::Failed);
}

/// A memory map reader that records the target it read and answers one region
/// at the target's PID, or throws (#3665).
class FakeMemoryMapReader final : public IProcessMemoryMapReader
{
  public:
    explicit FakeMemoryMapReader(bool throws = false) : m_Throws(throws)
    {}
    [[nodiscard]] bool hasMemoryMap() const override
    {
        return true;
    }
    [[nodiscard]] MemoryMapReadResult readMemoryMap(const ProcessTarget& target) override
    {
        ++m_Reads;
        m_LastTarget = target;
        if (m_Throws)
        {
            throw std::runtime_error("boom");
        }
        MemoryMapReadResult result{.status = MemoryMapReadStatus::Ok, .mappings = {}, .detail = {}, .truncated = true};
        result.mappings.push_back({.start = static_cast<std::uint64_t>(target.pid), .end = 0x10000, .kind = MemoryMappingKind::Anonymous});
        return result;
    }
    int m_Reads = 0;
    ProcessTarget m_LastTarget{};

  private:
    bool m_Throws = false;
};

// #3665 (v25): an elevated or another user's process's memory map, read by the
// helper's reader for the target the request names (PID and start time, which
// the reader checks), refused without one, and a throw is a failed read.
TEST(BrokerRequestMappingTest, AMemoryMapRequestIsReadThroughItsReader)
{
    TestMocks::MockProcessActions actions;
    FakeMemoryMapReader memoryMap;
    BrokerServer::Readers readers;
    readers.memoryMap = &memoryMap;
    const Broker::Response response = BrokerServer::handleRequest(Broker::MemoryMapRequest{.target = TARGET}, actions, readers);
    ASSERT_TRUE(std::holds_alternative<Broker::MemoryMapReply>(response));
    EXPECT_EQ(memoryMap.m_Reads, 1);
    EXPECT_EQ(memoryMap.m_LastTarget, TARGET);
    const MemoryMapReadResult& result = std::get<Broker::MemoryMapReply>(response).result;
    EXPECT_EQ(result.status, MemoryMapReadStatus::Ok);
    EXPECT_TRUE(result.truncated) << "the reader's cap stands";
    ASSERT_EQ(result.mappings.size(), 1U);
    EXPECT_EQ(result.mappings[0].start, static_cast<std::uint64_t>(TARGET.pid));

    const Broker::Response none = BrokerServer::handleRequest(Broker::MemoryMapRequest{.target = TARGET}, actions);
    ASSERT_TRUE(std::holds_alternative<Broker::ErrorReply>(none));
    EXPECT_EQ(std::get<Broker::ErrorReply>(none).message, "This helper doesn't read memory maps");

    FakeMemoryMapReader throwing(true);
    readers.memoryMap = &throwing;
    const Broker::Response failed = BrokerServer::handleRequest(Broker::MemoryMapRequest{.target = TARGET}, actions, readers);
    ASSERT_TRUE(std::holds_alternative<Broker::MemoryMapReply>(failed));
    EXPECT_EQ(std::get<Broker::MemoryMapReply>(failed).result.status, MemoryMapReadStatus::Failed);
    EXPECT_TRUE(std::get<Broker::MemoryMapReply>(failed).result.mappings.empty());
}

TEST(BrokerRequestMappingTest, AnActionThatThrowsANonStandardExceptionIsAFailedResult)
{
    ThrowingNonStandardActions actions;
    const Broker::ActionResult result =
        actionResult(BrokerServer::handleRequest(Broker::SignalRequest{.target = TARGET, .signal = Broker::Signal::Kill}, actions));
    EXPECT_FALSE(result.success);
    EXPECT_EQ(result.errorMessage, "The action failed");
}

// #4425 review: the two handlers caught only std::exception, which broke handleRequest()'s no-throw promise.
TEST(BrokerRequestMappingTest, ATaskManagerOrSessionHandlerThatThrowsANonStandardExceptionIsAFailedResult)
{
    TestMocks::MockProcessActions actions;
    BrokerServer::Readers readers;
    readers.taskManagerReplacement = [](const Broker::TaskManagerReplacementRequest&) -> Broker::ActionResult
    {
        throw 1; // NOLINT(hicpp-exception-baseclass,bugprone-std-exception-baseclass) - not one, on purpose
    };
    readers.sessionAction = [](const Broker::SessionActionRequest&) -> ServiceActionResult
    {
        throw 1; // NOLINT(hicpp-exception-baseclass,bugprone-std-exception-baseclass) - not one, on purpose
    };
    const Broker::ActionResult replaced =
        actionResult(BrokerServer::handleRequest(Broker::TaskManagerReplacementRequest{}, actions, readers));
    EXPECT_FALSE(replaced.success);
    EXPECT_EQ(replaced.errorMessage, "Replacing Task Manager failed");
    const Broker::Response session = BrokerServer::handleRequest(Broker::SessionActionRequest{}, actions, readers);
    ASSERT_TRUE(std::holds_alternative<Broker::ServiceActionReply>(session));
    EXPECT_FALSE(std::get<Broker::ServiceActionReply>(session).result.ok);
    EXPECT_EQ(std::get<Broker::ServiceActionReply>(session).result.message, "The session action failed");
}

} // namespace
} // namespace Platform
