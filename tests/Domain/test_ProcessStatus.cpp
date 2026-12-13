/// @file test_ProcessStatus.cpp
/// @brief Tests for process status field handling in Domain::ProcessModel
///
/// Tests verify that process status information (e.g., Suspended, Efficiency Mode)
/// is correctly passed through from platform probes to domain snapshots.

#include "Domain/ProcessModel.h"
#include "Domain/ProcessStatusText.h"
#include "Mocks/MockProbes.h"
#include "Platform/ProcessTypes.h"

#include <gtest/gtest.h>

#include <memory>
#include <string>
#include <utility>

using TestMocks::makeProcessCounters;
using TestMocks::MockProcessProbe;

namespace
{

// =============================================================================
// Status Field Tests
// =============================================================================

TEST(ProcessStatusTest, StatusFieldIsPassedThrough)
{
    auto probe = std::make_unique<MockProcessProbe>();

    // Create a process with status set
    Platform::ProcessCounters counter = makeProcessCounters(100, "test_proc");
    counter.status = "Suspended";

    probe->setCounters({counter});
    probe->setTotalCpuTime(100000);

    // Enable status capability
    Platform::ProcessCapabilities caps;
    caps.hasStatus = true;
    probe->setCapabilities(caps);

    Domain::ProcessModel model(std::move(probe));
    model.refresh();

    auto snaps = model.snapshots();
    ASSERT_EQ(snaps.size(), 1);
    EXPECT_EQ(snaps[0].status, "Suspended");
}

TEST(ProcessStatusTest, EmptyStatusIsHandled)
{
    auto probe = std::make_unique<MockProcessProbe>();

    // Create a process with no status
    Platform::ProcessCounters counter = makeProcessCounters(101, "normal_proc");
    counter.status = "";

    probe->setCounters({counter});
    probe->setTotalCpuTime(100000);

    Domain::ProcessModel model(std::move(probe));
    model.refresh();

    auto snaps = model.snapshots();
    ASSERT_EQ(snaps.size(), 1);
    EXPECT_TRUE(snaps[0].status.empty());
}

TEST(ProcessStatusTest, EfficiencyModeStatus)
{
    auto probe = std::make_unique<MockProcessProbe>();

    Platform::ProcessCounters counter = makeProcessCounters(102, "efficient_proc");
    counter.status = "Efficiency Mode";

    probe->setCounters({counter});
    probe->setTotalCpuTime(100000);

    Domain::ProcessModel model(std::move(probe));
    model.refresh();

    auto snaps = model.snapshots();
    ASSERT_EQ(snaps.size(), 1);
    EXPECT_EQ(snaps[0].status, "Efficiency Mode");
}

TEST(ProcessStatusTest, MultipleProcessesWithDifferentStatuses)
{
    auto probe = std::make_unique<MockProcessProbe>();

    Platform::ProcessCounters c1 = makeProcessCounters(100, "suspended_proc");
    c1.status = "Suspended";

    Platform::ProcessCounters c2 = makeProcessCounters(101, "efficient_proc");
    c2.status = "Efficiency Mode";

    Platform::ProcessCounters c3 = makeProcessCounters(102, "normal_proc");
    c3.status = "";

    probe->setCounters({c1, c2, c3});
    probe->setTotalCpuTime(100000);

    Domain::ProcessModel model(std::move(probe));
    model.refresh();

    const auto snaps = model.snapshots();
    ASSERT_EQ(snaps.size(), 3);

    // Find each process and verify status
    for (const auto& snap : snaps)
    {
        if (snap.pid == 100)
        {
            EXPECT_EQ(snap.status, "Suspended");
        }
        else if (snap.pid == 101)
        {
            EXPECT_EQ(snap.status, "Efficiency Mode");
        }
        else if (snap.pid == 102)
        {
            EXPECT_TRUE(snap.status.empty());
        }
    }
}

TEST(ProcessStatusTest, StatusPersistsAcrossRefreshes)
{
    auto probe = std::make_unique<MockProcessProbe>();
    auto* probeRaw = probe.get();

    Platform::ProcessCounters counter = makeProcessCounters(100, "test_proc");
    counter.status = "Suspended";
    counter.userTime = 1000;
    counter.systemTime = 500;

    probe->setCounters({counter});
    probe->setTotalCpuTime(100000);

    Domain::ProcessModel model(std::move(probe));

    // First refresh
    model.refresh();
    auto snaps1 = model.snapshots();
    ASSERT_EQ(snaps1.size(), 1);
    EXPECT_EQ(snaps1[0].status, "Suspended");

    // Second refresh with updated times but same status
    counter.userTime = 1100;
    counter.systemTime = 550;
    probeRaw->setCounters({counter});
    probeRaw->setTotalCpuTime(110000);
    model.refresh();
    auto snaps2 = model.snapshots();
    ASSERT_EQ(snaps2.size(), 1);
    EXPECT_EQ(snaps2[0].status, "Suspended");
}

TEST(ProcessStatusTest, StatusChangesAreDetected)
{
    auto probe = std::make_unique<MockProcessProbe>();
    auto* probeRaw = probe.get();

    Platform::ProcessCounters counter = makeProcessCounters(100, "test_proc");
    counter.status = "Suspended";

    probe->setCounters({counter});
    probe->setTotalCpuTime(100000);

    Domain::ProcessModel model(std::move(probe));

    // First refresh: Suspended
    model.refresh();
    auto snaps1 = model.snapshots();
    ASSERT_EQ(snaps1.size(), 1);
    EXPECT_EQ(snaps1[0].status, "Suspended");

    // Second refresh: status changed to empty
    counter.status = "";
    probeRaw->setCounters({counter});
    probeRaw->setTotalCpuTime(110000);
    model.refresh();
    auto snaps2 = model.snapshots();
    ASSERT_EQ(snaps2.size(), 1);
    EXPECT_TRUE(snaps2[0].status.empty());

    // Third refresh: status changed to Efficiency Mode
    counter.status = "Efficiency Mode";
    probeRaw->setCounters({counter});
    probeRaw->setTotalCpuTime(120000);
    model.refresh();
    auto snaps3 = model.snapshots();
    ASSERT_EQ(snaps3.size(), 1);
    EXPECT_EQ(snaps3[0].status, "Efficiency Mode");
}

// #3084: a process whose window has stopped answering reads "Not responding", ahead of any other status;
// a suspended one stays "Suspended", since that is why its windows don't answer.
TEST(ProcessStatusTest, NotRespondingLeadsTheStatusUnlessTheProcessIsSuspended)
{
    EXPECT_EQ(Domain::processStatusText("", true), "Not responding");
    EXPECT_EQ(Domain::processStatusText("Efficiency Mode", true), "Not responding \xC2\xB7 Efficiency Mode");
    EXPECT_EQ(Domain::processStatusText("Suspended", true), "Suspended");
    EXPECT_EQ(Domain::processStatusText("Efficiency Mode", false), "Efficiency Mode");
    EXPECT_EQ(Domain::processStatusText("", false), "");
}

TEST(ProcessStatusTest, NotRespondingIsPublishedWithTheStatusAndClearsWhenItAnswersAgain)
{
    auto probe = std::make_unique<MockProcessProbe>();
    auto* probeRaw = probe.get();
    Platform::ProcessCounters counter = makeProcessCounters(103, "hung_app");
    counter.notResponding = true;
    counter.someThreadsSuspended = true; // #4757
    probe->setCounters({counter});
    probe->setTotalCpuTime(100000);

    Domain::ProcessModel model(std::move(probe));
    model.refresh();
    auto snaps = model.snapshots();
    ASSERT_EQ(snaps.size(), 1);
    EXPECT_TRUE(snaps[0].notResponding);
    EXPECT_TRUE(snaps[0].someThreadsSuspended);
    EXPECT_EQ(snaps[0].status, "Not responding");

    counter.notResponding = false;
    probeRaw->setCounters({counter});
    probeRaw->setTotalCpuTime(110000);
    model.refresh();
    snaps = model.snapshots();
    ASSERT_EQ(snaps.size(), 1);
    EXPECT_FALSE(snaps[0].notResponding);
    EXPECT_TRUE(snaps[0].status.empty());
}

// #4753: the probe's word that a process's CPU time is idle time (Windows' System Idle Process) reaches its
// snapshot, where the Processes table mutes its CPU; every other process's stays false.
TEST(ProcessStatusTest, IdleCpuTimeIsPublishedForTheIdleProcessOnly)
{
    auto probe = std::make_unique<MockProcessProbe>();
    Platform::ProcessCounters idle = makeProcessCounters(0, "System Idle Process");
    idle.cpuTimeIsIdle = true;
    probe->setCounters({idle, makeProcessCounters(104, "app")});
    probe->setTotalCpuTime(100000);

    Domain::ProcessModel model(std::move(probe));
    model.refresh();
    const auto snaps = model.snapshots();
    ASSERT_EQ(snaps.size(), 2);
    for (const auto& snap : snaps)
    {
        EXPECT_EQ(snap.cpuTimeIsIdle, snap.pid == 0) << snap.pid;
    }
}

} // namespace
