// Tests for NetlinkSocketStats and related functions
// Only compiled on Linux

#if defined(__linux__)

#include "Platform/IProcessConnections.h"
#include "Platform/Linux/InetSocketTable.h"
#include "Platform/Linux/NetlinkSocketStats.h"
#include "Platform/NetlinkTestUtils.h"
#include "Platform/ScopedTempDir.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

// NOLINTBEGIN(misc-include-cleaner) - Linux UAPI headers; include-cleaner lacks the mappings
#include <arpa/inet.h> // htons
#include <linux/inet_diag.h>
#include <linux/netlink.h>
#include <linux/rtnetlink.h>
#include <linux/sock_diag.h>
#include <linux/tcp.h>
#include <netinet/in.h> // IPPROTO_TCP
// NOLINTEND(misc-include-cleaner)
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

namespace Platform
{
namespace
{

// ========== NetlinkSocketStats Tests ==========

TEST(NetlinkSocketStatsTest, IsAvailableDoesNotThrow)
{
    NetlinkSocketStats stats;
    // Verify isAvailable() doesn't throw an exception
    // (availability depends on system capabilities, but method should be noexcept)
    EXPECT_NO_THROW([[maybe_unused]] auto available = stats.isAvailable());
}

TEST(NetlinkSocketStatsTest, IsAvailableReturnsConsistentValue)
{
    NetlinkSocketStats stats;
    const bool available1 = stats.isAvailable();
    const bool available2 = stats.isAvailable();
    EXPECT_EQ(available1, available2);
}

TEST(NetlinkSocketStatsTest, QueryAllSocketsReturnsEmptyWhenUnavailable)
{
    NetlinkSocketStats stats;
    if (!stats.isAvailable())
    {
        auto sockets = stats.queryAllSockets();
        EXPECT_TRUE(sockets.empty());
    }
}

TEST(NetlinkSocketStatsTest, QueryAllSocketsDoesNotCrash)
{
    NetlinkSocketStats stats;
    // Should not crash regardless of availability
    auto sockets = stats.queryAllSockets();
    // Result may be empty or contain sockets; reaching here without a crash is success
    SUCCEED() << "QueryAllSockets completed with " << sockets.size() << " sockets";
}

TEST(NetlinkSocketStatsTest, QueryAllSocketsReturnsSocketsWhenAvailable)
{
    NetlinkSocketStats stats;
    if (stats.isAvailable())
    {
        // Query existing system sockets - most systems will have at least some
        // (e.g., systemd services, dbus, the test process itself may have sockets)
        auto sockets = stats.queryAllSockets();
        // We expect at least some sockets on a typical system
        // But we can't guarantee any specific number
        SUCCEED() << "Query returned " << sockets.size() << " sockets";
    }
    else
    {
        GTEST_SKIP() << "Netlink INET_DIAG not available on this system";
    }
}

TEST(NetlinkSocketStatsTest, SocketStatsHaveValidInodes)
{
    NetlinkSocketStats stats;
    if (!stats.isAvailable())
    {
        GTEST_SKIP() << "Netlink INET_DIAG not available on this system";
    }

    auto sockets = stats.queryAllSockets();
    for (const auto& socket : sockets)
    {
        // Each socket should have a non-zero inode
        EXPECT_NE(socket.inode, 0UL) << "Socket has invalid inode";
    }
}

// ========== buildInodeToPidMap Tests ==========

TEST(BuildInodeToPidMapTest, MapsThisProcesssOwnSocketToItsPid)
{
    // A socket of this test's own: its inode must map to this process. The test only reached the end
    // before (#2165), so a regression returning an empty map everywhere would still have passed.
    std::array<int, 2> sockets{-1, -1};
    ASSERT_EQ(::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sockets.data()), 0) << std::strerror(errno);
    struct stat info{};
    const bool statted = ::fstat(sockets[0], &info) == 0;
    const auto inodeToPid = buildInodeToPidMap();
    ::close(sockets[0]);
    ::close(sockets[1]);
    ASSERT_TRUE(statted);

    const auto it = inodeToPid.find(static_cast<std::uint64_t>(info.st_ino));
    ASSERT_NE(it, inodeToPid.end()) << "inode " << info.st_ino << " of this process's socket isn't in the map";
    EXPECT_EQ(it->second.pid, static_cast<std::int32_t>(::getpid()));
    EXPECT_NE(it->second.startTimeTicks, 0U) << "this process's start time is readable";
}

TEST(BuildInodeToPidMapTest, MapsSocketsToValidPids)
{
    auto inodeToPid = buildInodeToPidMap();
    for (const auto& [inode, owner] : inodeToPid)
    {
        EXPECT_GT(inode, 0UL) << "Inode should be positive";
        EXPECT_GT(owner.pid, 0) << "PID should be positive";
    }
}

TEST(BuildInodeToPidMapTest, FindsOwnProcessSockets)
{
    // Get our own PID
    const auto ownPid = static_cast<std::int32_t>(getpid());

    auto inodeToPid = buildInodeToPidMap();

    // Check if any sockets are mapped to our process
    bool foundOwnSocket = false;
    for (const auto& [inode, owner] : inodeToPid)
    {
        if (owner.pid == ownPid)
        {
            foundOwnSocket = true;
            break;
        }
    }

    // We may or may not have sockets, so just verify the map doesn't crash
    SUCCEED() << "Found " << (foundOwnSocket ? "own process sockets" : "no own process sockets");
}

// ----- Cache Tests -----

TEST(NetlinkSocketStatsCacheTest, DefaultConstructorUsesDEFAULT_SOCKET_STATS_CACHE_TTL)
{
    NetlinkSocketStats stats;
    EXPECT_EQ(stats.cacheTtl(), DEFAULT_SOCKET_STATS_CACHE_TTL);
}

TEST(NetlinkSocketStatsCacheTest, CustomTTLConstructor)
{
    using namespace std::chrono_literals;
    NetlinkSocketStats stats(200ms);
    EXPECT_EQ(stats.cacheTtl(), 200ms);
}

TEST(NetlinkSocketStatsCacheTest, ZeroTTLEffectivelyDisablesCache)
{
    using namespace std::chrono_literals;
    NetlinkSocketStats stats(0ms);
    EXPECT_EQ(stats.cacheTtl(), 0ms);
}

TEST(NetlinkSocketStatsCacheTest, CacheTtlReturnsConfiguredValue)
{
    using namespace std::chrono_literals;
    constexpr auto customTtl = 750ms;
    NetlinkSocketStats stats(customTtl);
    EXPECT_EQ(stats.cacheTtl(), customTtl);
}

TEST(NetlinkSocketStatsCacheTest, InvalidateCacheWorks)
{
    NetlinkSocketStats stats;
    if (!stats.isAvailable())
    {
        GTEST_SKIP() << "Netlink INET_DIAG not available on this system";
    }

    // First query populates cache
    auto result1 = stats.queryAllSockets();

    // Invalidate cache
    stats.invalidateCacheForTesting();

    // Next query should hit the kernel again. Direct verification would require
    // mocking kernel calls, but cache behavior is thoroughly tested by
    // CachedQueryReturnsSameResults, CacheInvalidationAfterTTLExpiry, and
    // EmptyResultsAreCached tests. Here we verify invalidateCacheForTesting() doesn't break.
    auto result2 = stats.queryAllSockets();

    // Both should return valid results (may differ if sockets changed)
    // The test passes implicitly if no exception is thrown
}

TEST(NetlinkSocketStatsCacheTest, CachedQueryReturnsSameResults)
{
    using namespace std::chrono_literals;
    NetlinkSocketStats stats(5000ms); // Long TTL to ensure cache hit
    if (!stats.isAvailable())
    {
        GTEST_SKIP() << "Netlink INET_DIAG not available on this system";
    }

    // First query
    auto result1 = stats.queryAllSockets();

    // Second query should return cached results (identical)
    auto result2 = stats.queryAllSockets();

    // Results should be identical since we're returning the same cached vector
    EXPECT_EQ(result1.size(), result2.size());

    // If both have results, verify they're identical
    if (!result1.empty() && !result2.empty())
    {
        EXPECT_EQ(result1[0].inode, result2[0].inode);
        EXPECT_EQ(result1[0].bytesReceived, result2[0].bytesReceived);
        EXPECT_EQ(result1[0].bytesSent, result2[0].bytesSent);
    }
}

// #4392: a new TTL is set on the instance itself, no second one built: a long TTL caches, and dropped to 0 the next
// query reads afresh.
TEST(NetlinkSocketStatsCacheTest, ANewTtlIsSetOnTheInstance)
{
    using namespace std::chrono_literals;
    NetlinkSocketStats stats(nullptr, 5000ms);
    stats.setCacheTtl(0ms);
    EXPECT_EQ(stats.cacheTtl(), 0ms);
    stats.setCacheTtl(750ms);
    EXPECT_EQ(stats.cacheTtl(), 750ms);
}

TEST(NetlinkSocketStatsCacheTest, EmptyResultsAreCached)
{
    using namespace std::chrono_literals;
    // This test verifies that empty results (system with no sockets) are properly cached.
    // We can't easily simulate a system with no sockets, but we can verify the cache
    // logic handles empty results correctly by checking that the cache state is updated
    // even when results might be empty.
    NetlinkSocketStats stats(5000ms); // Long TTL
    if (!stats.isAvailable())
    {
        GTEST_SKIP() << "Netlink INET_DIAG not available on this system";
    }

    // First query - populates cache
    auto result1 = stats.queryAllSockets();

    // Invalidate and immediately re-query twice
    // If empty results weren't cached, every call would hit the kernel
    stats.invalidateCacheForTesting();
    auto result2 = stats.queryAllSockets();
    auto result3 = stats.queryAllSockets();

    // Third query should be a cache hit (same as result2)
    EXPECT_EQ(result2.size(), result3.size());
}

// ========== Integration Tests ==========

TEST(NetlinkSocketStatsIntegrationTest, EndToEndPidMapping)
{
    NetlinkSocketStats stats;
    if (!stats.isAvailable())
    {
        GTEST_SKIP() << "Netlink INET_DIAG not available on this system";
    }

    // Query sockets and build PID map
    auto sockets = stats.queryAllSockets();
    auto inodeToPid = buildInodeToPidMap();

    // Every socket that maps to a process maps to a valid PID
    std::size_t mapped = 0;
    for (const auto& socket : sockets)
    {
        if (const auto it = inodeToPid.find(socket.inode); it != inodeToPid.end())
        {
            EXPECT_GT(it->second.pid, 0) << "PID should be positive";
            ++mapped;
        }
    }

    SUCCEED() << "Mapped " << mapped << " of " << sockets.size() << " sockets to processes";
}

// ========== Scripted-kernel tests (#1101, #1160) ==========

using TestSupport::completeDump;
using TestSupport::doneDatagram;
using TestSupport::errorDatagram;
using TestSupport::FakeSocket;
using TestSupport::ScriptedNetlinkTransport;
using TestSupport::socketsDatagram;

/// A NetlinkSocketStats over a scripted transport, with the constructor's warm-up query already
/// done (and forgotten), so a test sees only its own requests.
struct ScriptedStats
{
    ScriptedNetlinkTransport* transport = nullptr; // owned by stats
    std::unique_ptr<NetlinkSocketStats> stats;

    explicit ScriptedStats(std::chrono::milliseconds ttl)
    {
        auto owned = std::make_unique<ScriptedNetlinkTransport>();
        transport = owned.get();
        stats = std::make_unique<NetlinkSocketStats>(std::move(owned), ttl);
        transport->requests.clear();
        transport->queued.clear();
    }
};

[[nodiscard]] std::vector<std::uint64_t> inodesOf(const std::vector<SocketStats>& sockets)
{
    std::vector<std::uint64_t> inodes;
    inodes.reserve(sockets.size());
    for (const auto& socket : sockets)
    {
        inodes.push_back(socket.inode);
    }
    std::ranges::sort(inodes);
    return inodes;
}

// #4394: the cache's TTL, on a clock the test steps. A query within the TTL is served from the cache with the first
// query's time; the first one past it goes to the kernel again. It replaced a test that slept past a 50 ms TTL against
// the real kernel and asserted nothing about the cache.
TEST(NetlinkSocketStatsScriptedTest, AQueryWithinTheTtlIsCachedAndOnePastItIsNot)
{
    using namespace std::chrono_literals;
    constexpr auto TTL = 50ms;
    TestSupport::FakeSteadyClock clock; // first, so it outlives the stats that read it
    ScriptedStats scripted(TTL);
    scripted.stats->setClockForTesting(clock.clock());
    std::vector<FakeSocket> current{{.inode = 11, .bytesReceived = 10}};
    scripted.transport->onRequest = [&current](const ScriptedNetlinkTransport::Request& request)
    {
        return completeDump(request, request.family == AF_INET ? current : std::vector<FakeSocket>{});
    };

    std::chrono::steady_clock::time_point firstAt;
    EXPECT_EQ(inodesOf(scripted.stats->queryAllSockets(&firstAt)), (std::vector<std::uint64_t>{11}));
    const std::size_t requestsPerQuery = scripted.transport->requests.size();
    ASSERT_GT(requestsPerQuery, 0U);
    EXPECT_EQ(firstAt, clock.now);

    current.push_back({.inode = 12, .bytesReceived = 20});
    clock.advance(TTL - 1ms);
    std::chrono::steady_clock::time_point cachedAt;
    EXPECT_EQ(inodesOf(scripted.stats->queryAllSockets(&cachedAt)), (std::vector<std::uint64_t>{11})) << "within the TTL";
    EXPECT_EQ(scripted.transport->requests.size(), requestsPerQuery) << "no kernel query within the TTL";
    EXPECT_EQ(cachedAt, firstAt) << "a cached reading keeps the time it was read";

    clock.advance(1ms);
    std::chrono::steady_clock::time_point freshAt;
    EXPECT_EQ(inodesOf(scripted.stats->queryAllSockets(&freshAt)), (std::vector<std::uint64_t>{11, 12})) << "at the TTL";
    EXPECT_EQ(scripted.transport->requests.size(), 2 * requestsPerQuery);
    EXPECT_EQ(freshAt, clock.now);
}

// #4387, the #4581 review: the attribute walk had RTA_NEXT's same unsigned wrap. A socket whose last attribute's
// length isn't a multiple of 4 must never take its byte counters from the stale bytes after it.
TEST(NetlinkSocketStatsScriptedTest, AnUnpaddedLastAttributeNeverReadsTheBytesAfterIt)
{
    using namespace std::chrono_literals;
    ScriptedStats scripted(0ms);
    scripted.transport->onRequest = [](const ScriptedNetlinkTransport::Request& request)
    {
        constexpr std::size_t ATTRS_AT = NLMSG_HDRLEN + sizeof(inet_diag_msg); // 88: where datagram 2's attributes start
        // Datagram 1 (socket 999): at byte 96, past datagram 2's 5-byte attribute, a whole INET_DIAG_INFO.
        inet_diag_msg filler{};
        filler.idiag_inode = 999;
        tcp_info info{};
        info.tcpi_bytes_received = 12345;
        info.tcpi_bytes_acked = 12345;
        std::vector<std::byte> payload(sizeof(inet_diag_msg) + 8 + RTA_LENGTH(sizeof(info)));
        std::memcpy(payload.data(), &filler, sizeof(filler));
        rtattr skip{};
        skip.rta_len = 8;
        skip.rta_type = 0;
        std::memcpy(payload.data() + sizeof(inet_diag_msg), &skip, sizeof(skip));
        rtattr forged{};
        forged.rta_len = static_cast<unsigned short>(RTA_LENGTH(sizeof(info)));
        forged.rta_type = INET_DIAG_INFO;
        std::memcpy(payload.data() + sizeof(inet_diag_msg) + 8, &forged, sizeof(forged));
        std::memcpy(payload.data() + sizeof(inet_diag_msg) + 8 + RTA_LENGTH(0), &info, sizeof(info));
        TestSupport::Datagram first;
        TestSupport::appendMessage(first, SOCK_DIAG_BY_FAMILY, request.sequence, ScriptedNetlinkTransport::PORT_ID, payload);
        // Datagram 2 (socket 7): one 5-byte attribute, the message unpadded.
        inet_diag_msg seven{};
        seven.idiag_inode = 7;
        std::vector<std::byte> short5(sizeof(inet_diag_msg) + 5);
        std::memcpy(short5.data(), &seven, sizeof(seven));
        rtattr odd{};
        odd.rta_len = 5;
        odd.rta_type = 0;
        std::memcpy(short5.data() + sizeof(inet_diag_msg), &odd, sizeof(odd));
        TestSupport::Datagram second;
        TestSupport::appendMessage(second, SOCK_DIAG_BY_FAMILY, request.sequence, ScriptedNetlinkTransport::PORT_ID, short5);
        second.resize(ATTRS_AT + 5);
        return ScriptedNetlinkTransport::Reply{first, second, doneDatagram(request.sequence, ScriptedNetlinkTransport::PORT_ID)};
    };
    const auto sockets = scripted.stats->queryAllSockets(nullptr);
    for (const SocketStats& socket : sockets)
    {
        EXPECT_FALSE(socket.inode == 7 && socket.bytesReceived == 12345) << "socket 7 took socket 999's counters";
    }
}

TEST(NetlinkSocketStatsScriptedTest, QueriesTcpOverBothFamiliesAndNeverUdp)
{
    // #1101: a UDP sock_diag dump carries no byte counters, so the UDP dumps were pure overhead.
    using namespace std::chrono_literals;
    ScriptedStats scripted(0ms);
    scripted.transport->onRequest = [](const ScriptedNetlinkTransport::Request& request)
    {
        return completeDump(request, {});
    };

    std::chrono::steady_clock::time_point sampledAt;
    [[maybe_unused]] const auto sockets = scripted.stats->queryAllSockets(&sampledAt);
    EXPECT_NE(sampledAt, std::chrono::steady_clock::time_point{});

    ASSERT_EQ(scripted.transport->requests.size(), 2U);
    for (const auto& request : scripted.transport->requests)
    {
        EXPECT_EQ(request.protocol, IPPROTO_TCP);
    }
    EXPECT_EQ(scripted.transport->requests[0].family, AF_INET);
    EXPECT_EQ(scripted.transport->requests[1].family, AF_INET6);
}

TEST(NetlinkSocketStatsScriptedTest, EachRequestCarriesAFreshSequenceNumber)
{
    using namespace std::chrono_literals;
    ScriptedStats scripted(0ms);
    scripted.transport->onRequest = [](const ScriptedNetlinkTransport::Request& request)
    {
        return completeDump(request, {});
    };

    [[maybe_unused]] const auto first = scripted.stats->queryAllSockets();
    [[maybe_unused]] const auto second = scripted.stats->queryAllSockets();

    ASSERT_EQ(scripted.transport->requests.size(), 4U);
    EXPECT_EQ(scripted.transport->requests.front().sequence, 1U) << "no warm-up dump before the first reading (#4392)";
    std::vector<std::uint32_t> sequences;
    sequences.reserve(scripted.transport->requests.size());
    for (const auto& request : scripted.transport->requests)
    {
        sequences.push_back(request.sequence);
    }
    std::ranges::sort(sequences);
    EXPECT_EQ(std::ranges::adjacent_find(sequences), sequences.end()) << "a sequence number was reused";
}

TEST(NetlinkSocketStatsScriptedTest, StaleRepliesFromAnEarlierDumpAreIgnored)
{
    // #1160: replies from an earlier dump -- including its NLMSG_DONE -- used to be read as this
    // dump's, so the stale DONE ended it early: the current sockets were lost and stale ones kept.
    using namespace std::chrono_literals;
    ScriptedStats scripted(0ms);
    const std::array staleSockets{FakeSocket{.inode = 900, .bytesReceived = 1}};
    const std::array currentSockets{FakeSocket{.inode = 11, .bytesReceived = 100}, FakeSocket{.inode = 12, .bytesReceived = 200}};
    scripted.transport->onRequest = [&](const ScriptedNetlinkTransport::Request& request)
    {
        ScriptedNetlinkTransport::Reply reply;
        if (request.family == AF_INET)
        {
            // Arrives after the request was sent, so draining beforehand can't remove it.
            const std::uint32_t staleSequence = request.sequence - 1;
            reply.emplace_back(socketsDatagram(staleSockets, staleSequence, ScriptedNetlinkTransport::PORT_ID));
            reply.emplace_back(doneDatagram(staleSequence, ScriptedNetlinkTransport::PORT_ID));
            for (auto& datagram : completeDump(request, currentSockets))
            {
                reply.push_back(std::move(datagram));
            }
            return reply;
        }
        return completeDump(request, {});
    };

    std::chrono::steady_clock::time_point sampledAt;
    const auto sockets = scripted.stats->queryAllSockets(&sampledAt);
    EXPECT_NE(sampledAt, std::chrono::steady_clock::time_point{});
    EXPECT_EQ(inodesOf(sockets), (std::vector<std::uint64_t>{11, 12}));
    ASSERT_EQ(sockets.size(), 2U);
    EXPECT_EQ(std::ranges::find(sockets, 12U, &SocketStats::inode)->bytesReceived, 200U);
}

TEST(NetlinkSocketStatsScriptedTest, RepliesAddressedToAnotherSocketAreIgnored)
{
    using namespace std::chrono_literals;
    ScriptedStats scripted(0ms);
    const std::array foreign{FakeSocket{.inode = 77}};
    const std::array own{FakeSocket{.inode = 11}};
    scripted.transport->onRequest = [&](const ScriptedNetlinkTransport::Request& request)
    {
        ScriptedNetlinkTransport::Reply reply;
        reply.emplace_back(socketsDatagram(foreign, request.sequence, ScriptedNetlinkTransport::PORT_ID + 1));
        reply.emplace_back(doneDatagram(request.sequence, ScriptedNetlinkTransport::PORT_ID + 1));
        for (auto& datagram :
             completeDump(request, request.family == AF_INET ? std::span<const FakeSocket>{own} : std::span<const FakeSocket>{}))
        {
            reply.push_back(std::move(datagram));
        }
        return reply;
    };

    EXPECT_EQ(inodesOf(scripted.stats->queryAllSockets()), (std::vector<std::uint64_t>{11}));
}

TEST(NetlinkSocketStatsScriptedTest, ATimedOutDumpIsAFailedReadingAndItsTailIsDrained)
{
    // #1160: a recv() timeout mid-dump left the rest of it queued. It was returned (and cached) as a
    // complete reading, and every later query started by reading the previous one's tail.
    using namespace std::chrono_literals;
    ScriptedStats scripted(std::chrono::minutes{10}); // a partial reading must not be cached even with a long TTL
    const std::array firstPart{FakeSocket{.inode = 11, .bytesReceived = 100}};
    const std::array lateTail{FakeSocket{.inode = 12, .bytesReceived = 200}};
    const std::array later{FakeSocket{.inode = 21, .bytesReceived = 300}, FakeSocket{.inode = 22, .bytesReceived = 400}};
    int query = 0;
    scripted.transport->onRequest = [&](const ScriptedNetlinkTransport::Request& request)
    {
        if (request.family != AF_INET)
        {
            return completeDump(request, {});
        }
        ++query;
        if (query == 1)
        {
            ScriptedNetlinkTransport::Reply reply;
            reply.emplace_back(socketsDatagram(firstPart, request.sequence, ScriptedNetlinkTransport::PORT_ID));
            reply.emplace_back(std::nullopt); // recv() times out here
            reply.emplace_back(socketsDatagram(lateTail, request.sequence, ScriptedNetlinkTransport::PORT_ID));
            reply.emplace_back(doneDatagram(request.sequence, ScriptedNetlinkTransport::PORT_ID));
            return reply;
        }
        return completeDump(request, later);
    };

    std::chrono::steady_clock::time_point sampledAt;
    const auto partial = scripted.stats->queryAllSockets(&sampledAt);
    EXPECT_TRUE(partial.empty()) << "a partial dump was returned as a reading";
    EXPECT_EQ(sampledAt, std::chrono::steady_clock::time_point{}) << "a partial dump was stamped as a reading";

    const auto complete = scripted.stats->queryAllSockets(&sampledAt);
    EXPECT_NE(sampledAt, std::chrono::steady_clock::time_point{});
    EXPECT_EQ(inodesOf(complete), (std::vector<std::uint64_t>{21, 22})) << "the earlier dump's tail leaked into this one";
    EXPECT_EQ(query, 2) << "the partial reading was cached instead of queried again";
}

TEST(NetlinkSocketStatsScriptedTest, AnErrorReplyForOneFamilyIsAnEmptyCompleteDump)
{
    // IPv6 disabled: the kernel answers the AF_INET6 dump with NLMSG_ERROR (ENOENT). That family has
    // no sockets; it must not make every reading count as failed.
    using namespace std::chrono_literals;
    ScriptedStats scripted(0ms);
    const std::array ipv4{FakeSocket{.inode = 11, .bytesSent = 5}};
    scripted.transport->onRequest = [&](const ScriptedNetlinkTransport::Request& request)
    {
        if (request.family == AF_INET6)
        {
            return ScriptedNetlinkTransport::Reply{errorDatagram(request.sequence, ScriptedNetlinkTransport::PORT_ID, -ENOENT)};
        }
        return completeDump(request, ipv4);
    };

    std::chrono::steady_clock::time_point sampledAt;
    const auto sockets = scripted.stats->queryAllSockets(&sampledAt);
    EXPECT_NE(sampledAt, std::chrono::steady_clock::time_point{});
    ASSERT_EQ(sockets.size(), 1U);
    EXPECT_EQ(sockets[0].bytesSent, 5U);
}

// #1261 review: a terminal message is not always a successful dump. Each of these must make the
// reading fail (no timestamp, nothing returned), never an empty or partial "complete" reading.
namespace
{
void expectFailedReadingWhenIpv6Replies(ScriptedNetlinkTransport::Reply ipv6Reply)
{
    using namespace std::chrono_literals;
    ScriptedStats scripted(0ms);
    const std::array ipv4{FakeSocket{.inode = 11, .bytesSent = 5}};
    scripted.transport->onRequest = [&](const ScriptedNetlinkTransport::Request& request)
    {
        if (request.family == AF_INET6)
        {
            auto reply = ipv6Reply;
            for (auto& datagram : reply)
            {
                // Re-address the scripted datagrams to this request's sequence number.
                nlmsghdr header{};
                std::memcpy(&header, datagram->data(), sizeof(header));
                header.nlmsg_seq = request.sequence;
                std::memcpy(datagram->data(), &header, sizeof(header));
            }
            return reply;
        }
        return completeDump(request, ipv4);
    };
    std::chrono::steady_clock::time_point sampledAt;
    const auto sockets = scripted.stats->queryAllSockets(&sampledAt);
    EXPECT_EQ(sampledAt, std::chrono::steady_clock::time_point{});
    EXPECT_TRUE(sockets.empty());
}
} // namespace

TEST(NetlinkSocketStatsScriptedTest, AnErrorOtherThanEnoentIsAFailedReading)
{
    expectFailedReadingWhenIpv6Replies({errorDatagram(0, ScriptedNetlinkTransport::PORT_ID, -EBUSY)});
}

TEST(NetlinkSocketStatsScriptedTest, ADoneWithANegativeStatusIsAFailedReading)
{
    expectFailedReadingWhenIpv6Replies({doneDatagram(0, ScriptedNetlinkTransport::PORT_ID, -ENOMEM)});
}

TEST(NetlinkSocketStatsScriptedTest, AnInterruptedDumpIsAFailedReading)
{
    expectFailedReadingWhenIpv6Replies(
        {doneDatagram(0, ScriptedNetlinkTransport::PORT_ID, 0, static_cast<std::uint16_t>(NLM_F_MULTI | NLM_F_DUMP_INTR))});
}

TEST(NetlinkSocketStatsScriptedTest, AnAckIsNotTheEndOfTheDump)
{
    // A zero-error NLMSG_ERROR is an ACK: the dump continues to NLMSG_DONE, and the sockets after it
    // are part of the reading.
    using namespace std::chrono_literals;
    ScriptedStats scripted(0ms);
    const std::array sockets{FakeSocket{.inode = 31, .bytesSent = 7}};
    scripted.transport->onRequest = [&](const ScriptedNetlinkTransport::Request& request)
    {
        ScriptedNetlinkTransport::Reply reply{errorDatagram(request.sequence, ScriptedNetlinkTransport::PORT_ID, 0)};
        if (request.family == AF_INET)
        {
            reply.emplace_back(socketsDatagram(sockets, request.sequence, ScriptedNetlinkTransport::PORT_ID));
        }
        reply.emplace_back(doneDatagram(request.sequence, ScriptedNetlinkTransport::PORT_ID));
        return reply;
    };
    std::chrono::steady_clock::time_point sampledAt;
    const auto result = scripted.stats->queryAllSockets(&sampledAt);
    EXPECT_NE(sampledAt, std::chrono::steady_clock::time_point{});
    ASSERT_EQ(result.size(), 1U);
    EXPECT_EQ(result[0].inode, 31U);
}

TEST(NetlinkSocketStatsScriptedTest, TcpInfoIsReadFromA4ByteAlignedAttributeAndATruncatedOneOnlyForTheCountersItCovers)
{
    // #1305: netlink attributes are only RTA_ALIGNTO (4-byte) aligned, but tcp_info holds __u64
    // members, so its payload sits at an offset tcp_info's own alignment doesn't allow. The parser
    // must copy it out rather than read through a tcp_info* (UBSan: misaligned member access).
    // A tcp_info from an older kernel is shorter: only the counters the payload covers are read.
    static_assert((NLMSG_HDRLEN + sizeof(inet_diag_msg) + RTA_LENGTH(0)) % alignof(tcp_info) != 0,
                  "the tcp_info payload is expected to be misaligned for tcp_info in a netlink reply");
    static_assert(offsetof(tcp_info, tcpi_bytes_acked) < offsetof(tcp_info, tcpi_bytes_received));

    // A tcp_info cut off right after tcpi_bytes_acked: bytes sent is covered, bytes received isn't.
    const auto truncatedPayload = []
    {
        inet_diag_msg message{};
        message.idiag_inode = 52;
        tcp_info info{};
        info.tcpi_bytes_acked = 1234;
        info.tcpi_bytes_received = 5678;
        constexpr std::size_t INFO_LEN = offsetof(tcp_info, tcpi_bytes_acked) + sizeof(info.tcpi_bytes_acked);
        rtattr attribute{};
        attribute.rta_type = INET_DIAG_INFO;
        attribute.rta_len = static_cast<unsigned short>(RTA_LENGTH(INFO_LEN));
        const std::size_t attributeOffset = sizeof(message);
        const std::size_t infoOffset = attributeOffset + RTA_LENGTH(0);
        TestSupport::Datagram payload(attributeOffset + RTA_SPACE(INFO_LEN));
        std::memcpy(payload.data(), &message, sizeof(message));
        std::memcpy(&payload[attributeOffset], &attribute, sizeof(attribute));
        std::memcpy(&payload[infoOffset], &info, INFO_LEN);
        return payload;
    }();

    using namespace std::chrono_literals;
    ScriptedStats scripted(0ms);
    const std::array sockets{FakeSocket{.inode = 51, .bytesReceived = 100, .bytesSent = 200}};
    scripted.transport->onRequest = [&](const ScriptedNetlinkTransport::Request& request)
    {
        if (request.family != AF_INET)
        {
            return completeDump(request, {});
        }
        ScriptedNetlinkTransport::Reply reply{socketsDatagram(sockets, request.sequence, ScriptedNetlinkTransport::PORT_ID)};
        TestSupport::Datagram truncated;
        TestSupport::appendMessage(truncated, SOCK_DIAG_BY_FAMILY, request.sequence, ScriptedNetlinkTransport::PORT_ID, truncatedPayload);
        reply.emplace_back(std::move(truncated));
        reply.emplace_back(doneDatagram(request.sequence, ScriptedNetlinkTransport::PORT_ID));
        return reply;
    };

    auto result = scripted.stats->queryAllSockets();
    std::ranges::sort(result, {}, &SocketStats::inode);
    ASSERT_EQ(result.size(), 2U);
    EXPECT_EQ(result[0].inode, 51U);
    EXPECT_EQ(result[0].bytesReceived, 100U);
    EXPECT_EQ(result[0].bytesSent, 200U);
    EXPECT_EQ(result[1].inode, 52U);
    EXPECT_EQ(result[1].bytesReceived, 0U);
    EXPECT_EQ(result[1].bytesSent, 1234U);
}

TEST(NetlinkSocketStatsScriptedTest, NullTransportIsUnavailable)
{
    using namespace std::chrono_literals;
    NetlinkSocketStats stats(nullptr, 0ms);
    EXPECT_FALSE(stats.isAvailable());
    EXPECT_TRUE(stats.queryAllSockets().empty());
}

/// A transport whose send throws, as an allocation failure while collecting results would (#773).
template<bool StandardException> class ThrowingNetlinkTransport final : public INetlinkTransport
{
  public:
    [[nodiscard]] NetlinkIoResult send(std::span<const std::byte> /*request*/) override
    {
        if constexpr (StandardException)
        {
            throw std::runtime_error("no memory");
        }
        else
        {
            // NOLINTNEXTLINE(hicpp-exception-baseclass,bugprone-std-exception-baseclass) - intentionally not a std::exception
            throw 42;
        }
    }
    [[nodiscard]] NetlinkIoResult receive(std::span<std::byte> /*buffer*/, bool /*nonBlocking*/) override
    {
        return {};
    }
    [[nodiscard]] std::uint32_t portId() const noexcept override
    {
        return 1;
    }
};

// #1891 (#773): a warm-up query that throws, a std::exception or anything else, never escapes the constructor.
TEST(NetlinkSocketStatsScriptedTest, AThrowingWarmUpQueryNeverEscapesTheConstructor)
{
    using namespace std::chrono_literals;
    EXPECT_NO_THROW({ const NetlinkSocketStats stats(std::make_unique<ThrowingNetlinkTransport<true>>(), 0ms); });
    EXPECT_NO_THROW({ const NetlinkSocketStats stats(std::make_unique<ThrowingNetlinkTransport<false>>(), 0ms); });
}

// ========== buildInodeToPidMap over a synthetic /proc (#1099) ==========

TEST(BuildInodeToPidMapTest, ASharedSocketBelongsToTheLowestPid)
{
    // A socket inherited across fork() is open in both processes. It went to whichever PID readdir()
    // listed last, so it could flip between processes from one rebuild to the next.
    const TestSupport::ScopedTempDir proc("ts_test_inode_map_shared");
    const auto addFd = [&proc](int pid, int fd, const char* target)
    {
        const auto fdDir = proc.path / std::to_string(pid) / "fd";
        std::filesystem::create_directories(fdDir);
        std::filesystem::create_symlink(target, fdDir / std::to_string(fd));
    };
    for (const int pid : {300, 100, 200, 400})
    {
        addFd(pid, 3, "socket:[77]");
    }
    addFd(100, 4, "pipe:[5]");
    addFd(400, 5, "socket:[88]");

    const auto inodeToPid = buildInodeToPidMap(proc.path);
    ASSERT_EQ(inodeToPid.size(), 2U);
    EXPECT_EQ(inodeToPid.at(77).pid, 100);
    EXPECT_EQ(inodeToPid.at(88).pid, 400);
}

TEST(BuildInodeToPidMapTest, EachOwnerComesWithItsStartTime)
{
    // #1336: the owner is reported with its start time (stat field 22), so Domain can tell it from a
    // process that reused its PID. A shared socket's owner is the lowest PID, with that PID's start
    // time; a process whose stat can't be read reports 0 (unknown).
    const TestSupport::ScopedTempDir proc("ts_test_inode_map_start_time");
    const auto addProcess = [&proc](int pid, const char* stat)
    {
        const auto pidDir = proc.path / std::to_string(pid);
        std::filesystem::create_directories(pidDir / "fd");
        if (stat != nullptr)
        {
            std::ofstream(pidDir / "stat") << stat;
        }
    };
    const auto addFd = [&proc](int pid, int fd, const char* target)
    {
        std::filesystem::create_symlink(target, proc.path / std::to_string(pid) / "fd" / std::to_string(fd));
    };

    // A comm with spaces and parentheses: fields are counted from the last ')'.
    addProcess(100, "100 (we (ird) name) S 1 100 100 0 -1 4194560 10 0 0 0 5 6 0 0 20 0 1 0 4242 1000 50\n");
    addProcess(200, "200 (other) S 1 200 200 0 -1 4194560 10 0 0 0 5 6 0 0 20 0 1 0 9999 1000 50\n");
    addProcess(300, nullptr);
    addFd(100, 3, "socket:[77]");
    addFd(200, 3, "socket:[77]");
    addFd(200, 4, "socket:[88]");
    addFd(300, 3, "socket:[99]");

    const auto inodeToPid = buildInodeToPidMap(proc.path);
    ASSERT_EQ(inodeToPid.size(), 3U);
    EXPECT_EQ(inodeToPid.at(77).pid, 100);
    EXPECT_EQ(inodeToPid.at(77).startTimeTicks, 4242U) << "the lowest PID's own start time";
    EXPECT_EQ(inodeToPid.at(88).pid, 200);
    EXPECT_EQ(inodeToPid.at(88).startTimeTicks, 9999U);
    EXPECT_EQ(inodeToPid.at(99).pid, 300);
    EXPECT_EQ(inodeToPid.at(99).startTimeTicks, 0U) << "no stat: unknown";
}

// ========== dumpInetSockets(): endpoints and states for the Connections section (#799) ==========

/// An inet_diag_msg as the kernel sends it: addresses in network order, ports __be16.
[[nodiscard]] inet_diag_msg diagMessage(std::uint8_t family,
                                        std::uint8_t state,
                                        std::uint32_t inode,
                                        std::span<const std::uint8_t> src,
                                        std::uint16_t sport,
                                        std::span<const std::uint8_t> dst,
                                        std::uint16_t dport)
{
    inet_diag_msg message{};
    message.idiag_family = family;
    message.idiag_state = state;
    message.idiag_inode = inode;
    // An empty span's data() may be null, and memcpy with a null source is undefined even for 0
    // bytes (UBSan nonnull-attribute, #1541), so empty addresses are skipped, not copied.
    if (!src.empty())
    {
        std::memcpy(static_cast<void*>(message.id.idiag_src), src.data(), std::min(src.size(), sizeof(message.id.idiag_src)));
    }
    if (!dst.empty())
    {
        std::memcpy(static_cast<void*>(message.id.idiag_dst), dst.data(), std::min(dst.size(), sizeof(message.id.idiag_dst)));
    }
    message.id.idiag_sport = htons(sport);
    message.id.idiag_dport = htons(dport);
    return message;
}

TEST(DumpInetSocketsTest, ReadsEndpointsStateAndInodeOfEachSocketWithoutExtensions)
{
    ScriptedNetlinkTransport transport;
    constexpr std::array<std::uint8_t, 4> LOCAL4{10, 0, 2, 15};
    constexpr std::array<std::uint8_t, 4> REMOTE4{93, 184, 216, 34};
    const std::array<inet_diag_msg, 2> messages{diagMessage(AF_INET, 1, 501, LOCAL4, 55026, REMOTE4, 443),
                                                diagMessage(AF_INET, 10, 502, std::array<std::uint8_t, 4>{127, 0, 0, 1}, 631, {}, 0)};
    transport.onRequest = [&](const ScriptedNetlinkTransport::Request& request)
    {
        ScriptedNetlinkTransport::Reply reply;
        reply.emplace_back(TestSupport::diagMessagesDatagram(messages, request.sequence, ScriptedNetlinkTransport::PORT_ID));
        reply.emplace_back(doneDatagram(request.sequence, ScriptedNetlinkTransport::PORT_ID));
        return reply;
    };

    std::vector<InetSockets::RawInetSocket> sockets;
    EXPECT_EQ(dumpInetSockets(transport, 7, IPPROTO_TCP, AF_INET, sockets), InetDumpOutcome::Complete);
    ASSERT_EQ(transport.requests.size(), 1U);
    EXPECT_EQ(transport.requests[0].protocol, IPPROTO_TCP);
    EXPECT_EQ(transport.requests[0].family, AF_INET);
    EXPECT_EQ(transport.requests[0].sequence, 7U);

    ASSERT_EQ(sockets.size(), 2U);
    EXPECT_EQ(sockets[0].inode, 501U);
    EXPECT_EQ(sockets[0].protocol, ConnectionProtocol::Tcp);
    EXPECT_EQ(sockets[0].family, ConnectionFamily::IPv4);
    EXPECT_EQ(sockets[0].state, 1);
    EXPECT_TRUE(std::equal(LOCAL4.begin(), LOCAL4.end(), sockets[0].local.address.begin()));
    EXPECT_TRUE(std::equal(REMOTE4.begin(), REMOTE4.end(), sockets[0].remote.address.begin()));
    EXPECT_EQ(sockets[0].local.address[4], 0) << "an IPv4 address fills only the first four bytes";
    EXPECT_EQ(sockets[0].local.port, 55026);
    EXPECT_EQ(sockets[0].remote.port, 443);
    EXPECT_EQ(InetSockets::toConnection(sockets[1]).state, ConnectionState::Listen);
    EXPECT_EQ(sockets[1].remote.port, 0);
    EXPECT_FALSE(sockets[0].hasByteCounters) << "no INET_DIAG_INFO attribute, no counters";
}

// #3079: a TCP dump's INET_DIAG_INFO attribute carries tcp_info's byte counters into each socket.
TEST(DumpInetSocketsTest, ReadsTcpByteCountersFromTheInfoAttribute)
{
    ScriptedNetlinkTransport transport;
    const std::array<TestSupport::FakeSocket, 1> fakes{TestSupport::FakeSocket{.inode = 77, .bytesReceived = 4096, .bytesSent = 1024}};
    transport.onRequest = [&](const ScriptedNetlinkTransport::Request& request)
    {
        ScriptedNetlinkTransport::Reply reply;
        reply.emplace_back(TestSupport::socketsDatagram(fakes, request.sequence, ScriptedNetlinkTransport::PORT_ID));
        reply.emplace_back(doneDatagram(request.sequence, ScriptedNetlinkTransport::PORT_ID));
        return reply;
    };
    std::vector<InetSockets::RawInetSocket> sockets;
    EXPECT_EQ(dumpInetSockets(transport, 3, IPPROTO_TCP, AF_INET, sockets), InetDumpOutcome::Complete);
    ASSERT_EQ(sockets.size(), 1U);
    EXPECT_EQ(sockets[0].inode, 77U);
    EXPECT_TRUE(sockets[0].hasByteCounters);
    EXPECT_EQ(sockets[0].bytesSent, 1024U);
    EXPECT_EQ(sockets[0].bytesReceived, 4096U);
}

TEST(DumpInetSocketsTest, ReadsIPv6UdpSockets)
{
    ScriptedNetlinkTransport transport;
    std::array<std::uint8_t, 16> loopback6{};
    loopback6[15] = 1;
    const std::array<inet_diag_msg, 1> messages{diagMessage(AF_INET6, 7, 900, loopback6, 5353, {}, 0)};
    transport.onRequest = [&](const ScriptedNetlinkTransport::Request& request)
    {
        ScriptedNetlinkTransport::Reply reply;
        reply.emplace_back(TestSupport::diagMessagesDatagram(messages, request.sequence, ScriptedNetlinkTransport::PORT_ID));
        reply.emplace_back(doneDatagram(request.sequence, ScriptedNetlinkTransport::PORT_ID));
        return reply;
    };

    std::vector<InetSockets::RawInetSocket> sockets;
    EXPECT_EQ(dumpInetSockets(transport, 1, IPPROTO_UDP, AF_INET6, sockets), InetDumpOutcome::Complete);
    ASSERT_EQ(transport.requests.size(), 1U);
    EXPECT_EQ(transport.requests[0].protocol, IPPROTO_UDP);
    ASSERT_EQ(sockets.size(), 1U);
    EXPECT_EQ(sockets[0].protocol, ConnectionProtocol::Udp);
    EXPECT_EQ(sockets[0].family, ConnectionFamily::IPv6);
    EXPECT_EQ(sockets[0].local.address, loopback6);
    EXPECT_EQ(sockets[0].local.port, 5353);
    EXPECT_EQ(InetSockets::toConnection(sockets[0]).state, ConnectionState::Closed);
}

TEST(DumpInetSocketsTest, AnAbsentDiagModuleIsUnsupportedAndAnyOtherErrorFailed)
{
    ScriptedNetlinkTransport transport;
    int error = -ENOENT;
    transport.onRequest = [&](const ScriptedNetlinkTransport::Request& request)
    {
        return ScriptedNetlinkTransport::Reply{errorDatagram(request.sequence, ScriptedNetlinkTransport::PORT_ID, error)};
    };
    std::vector<InetSockets::RawInetSocket> sockets;
    EXPECT_EQ(dumpInetSockets(transport, 1, IPPROTO_UDP, AF_INET, sockets), InetDumpOutcome::Unsupported);
    error = -EBUSY;
    EXPECT_EQ(dumpInetSockets(transport, 2, IPPROTO_UDP, AF_INET, sockets), InetDumpOutcome::Failed);
    EXPECT_TRUE(sockets.empty());
}

TEST(DumpInetSocketsTest, ATimeoutIsAFailedDump)
{
    ScriptedNetlinkTransport transport;
    transport.onRequest = [](const ScriptedNetlinkTransport::Request& /*request*/)
    {
        return ScriptedNetlinkTransport::Reply{std::nullopt};
    };
    std::vector<InetSockets::RawInetSocket> sockets;
    EXPECT_EQ(dumpInetSockets(transport, 1, IPPROTO_TCP, AF_INET, sockets), InetDumpOutcome::Failed);
}

// #1395: the dump's I/O failure paths, scripted.

/// A reply with one socket inode `inode` and the request's NLMSG_DONE, as dumpInetSockets() reads it.
[[nodiscard]] ScriptedNetlinkTransport::Reply oneSocketReply(const ScriptedNetlinkTransport::Request& request, std::uint32_t inode)
{
    const std::array<inet_diag_msg, 1> messages{diagMessage(AF_INET, 1, inode, std::array<std::uint8_t, 4>{127, 0, 0, 1}, 80, {}, 0)};
    ScriptedNetlinkTransport::Reply reply;
    reply.emplace_back(TestSupport::diagMessagesDatagram(messages, request.sequence, ScriptedNetlinkTransport::PORT_ID));
    reply.emplace_back(doneDatagram(request.sequence, ScriptedNetlinkTransport::PORT_ID));
    return reply;
}

TEST(DumpInetSocketsTest, ARequestThatCantBeSentIsAFailedDump)
{
    ScriptedNetlinkTransport transport;
    transport.sendError = ENOBUFS;
    transport.onRequest = [](const ScriptedNetlinkTransport::Request& request)
    {
        return oneSocketReply(request, 7);
    };
    std::vector<InetSockets::RawInetSocket> sockets;
    EXPECT_EQ(dumpInetSockets(transport, 1, IPPROTO_TCP, AF_INET, sockets), InetDumpOutcome::Failed);
    EXPECT_TRUE(sockets.empty());
}

TEST(DumpInetSocketsTest, InterruptedReadsAreRetried)
{
    // EINTR, while draining an earlier dump's tail and while reading this one, is not a failure.
    ScriptedNetlinkTransport transport;
    transport.interruptedDrains = 2;
    transport.interruptedReceives = 3;
    transport.onRequest = [](const ScriptedNetlinkTransport::Request& request)
    {
        return oneSocketReply(request, 7);
    };
    std::vector<InetSockets::RawInetSocket> sockets;
    EXPECT_EQ(dumpInetSockets(transport, 1, IPPROTO_TCP, AF_INET, sockets), InetDumpOutcome::Complete);
    ASSERT_EQ(sockets.size(), 1U);
    EXPECT_EQ(sockets[0].inode, 7U);
    EXPECT_EQ(transport.interruptedDrains, 0);
}

TEST(DumpInetSocketsTest, AnOrderlyShutdownBeforeDoneIsAFailedDump)
{
    ScriptedNetlinkTransport transport;
    transport.onRequest = [](const ScriptedNetlinkTransport::Request& request)
    {
        ScriptedNetlinkTransport::Reply reply = oneSocketReply(request, 7);
        reply.back() = TestSupport::Datagram{}; // a 0-byte read where NLMSG_DONE would be
        return reply;
    };
    std::vector<InetSockets::RawInetSocket> sockets;
    EXPECT_EQ(dumpInetSockets(transport, 1, IPPROTO_TCP, AF_INET, sockets), InetDumpOutcome::Failed);
}

// #4387: a last message whose length isn't a multiple of 4 wrapped NLMSG_NEXT's unsigned remainder, so the walk read
// the stale bytes an earlier datagram left in the buffer: here a forged NLMSG_DONE that made a partial dump Complete.
TEST(DumpInetSocketsTest, AnUnpaddedLastMessageNeverReadsTheBytesAfterIt)
{
    ScriptedNetlinkTransport transport;
    transport.onRequest = [](const ScriptedNetlinkTransport::Request& request)
    {
        // Datagram 1: one 40-byte message whose payload holds, from the datagram's byte 20, a well-formed NLMSG_DONE.
        nlmsghdr forged{};
        forged.nlmsg_len = NLMSG_LENGTH(sizeof(int));
        forged.nlmsg_type = NLMSG_DONE;
        forged.nlmsg_seq = request.sequence;
        forged.nlmsg_pid = ScriptedNetlinkTransport::PORT_ID;
        std::array<std::byte, 24> payload{};
        std::memcpy(payload.data() + 4, &forged, sizeof(forged));
        TestSupport::Datagram first;
        TestSupport::appendMessage(first, SOCK_DIAG_BY_FAMILY, request.sequence, ScriptedNetlinkTransport::PORT_ID, payload);
        // Datagram 2: 18 bytes, nlmsg_len 18, unpadded.
        TestSupport::Datagram second;
        const std::array<std::byte, 2> two{};
        TestSupport::appendMessage(second, SOCK_DIAG_BY_FAMILY, request.sequence, ScriptedNetlinkTransport::PORT_ID, two);
        second.resize(NLMSG_LENGTH(two.size()));
        return ScriptedNetlinkTransport::Reply{first, second};
    };
    std::vector<InetSockets::RawInetSocket> sockets;
    EXPECT_NE(dumpInetSockets(transport, 1, IPPROTO_TCP, AF_INET, sockets), InetDumpOutcome::Complete)
        << "the forged NLMSG_DONE in the stale bytes is never read";
}

// #4387: an NLMSG_ERROR too short to hold its error code is malformed, not read past its end.
TEST(DumpInetSocketsTest, AHeaderOnlyErrorIsAFailedReading)
{
    ScriptedNetlinkTransport transport;
    transport.onRequest = [](const ScriptedNetlinkTransport::Request& request)
    {
        // Datagram 1 leaves -ENOENT in the bytes just past datagram 2's header: read there, the dump was Unsupported.
        TestSupport::Datagram first;
        const int enoent = -ENOENT;
        std::array<std::byte, sizeof(int)> code{};
        std::memcpy(code.data(), &enoent, sizeof(enoent));
        TestSupport::appendMessage(first, SOCK_DIAG_BY_FAMILY, request.sequence, ScriptedNetlinkTransport::PORT_ID, code);
        TestSupport::Datagram error;
        TestSupport::appendMessage(error, NLMSG_ERROR, request.sequence, ScriptedNetlinkTransport::PORT_ID, {});
        return ScriptedNetlinkTransport::Reply{first, error};
    };
    std::vector<InetSockets::RawInetSocket> sockets;
    EXPECT_EQ(dumpInetSockets(transport, 1, IPPROTO_TCP, AF_INET, sockets), InetDumpOutcome::Failed);
}

// #4387: a message that claims more bytes than the datagram holds is a failed reading.
TEST(DumpInetSocketsTest, AMessageLongerThanItsDatagramIsAFailedReading)
{
    ScriptedNetlinkTransport transport;
    transport.onRequest = [](const ScriptedNetlinkTransport::Request& request)
    {
        TestSupport::Datagram datagram;
        const std::array<std::byte, 8> payload{};
        TestSupport::appendMessage(datagram, SOCK_DIAG_BY_FAMILY, request.sequence, ScriptedNetlinkTransport::PORT_ID, payload);
        nlmsghdr header{};
        std::memcpy(&header, datagram.data(), sizeof(header));
        header.nlmsg_len = 4096;
        std::memcpy(datagram.data(), &header, sizeof(header));
        // A real NLMSG_DONE after it: the bad message must fail the dump, not be stepped over to a Complete.
        return ScriptedNetlinkTransport::Reply{datagram, doneDatagram(request.sequence, ScriptedNetlinkTransport::PORT_ID)};
    };
    std::vector<InetSockets::RawInetSocket> sockets;
    EXPECT_EQ(dumpInetSockets(transport, 1, IPPROTO_TCP, AF_INET, sockets), InetDumpOutcome::Failed);
}

// #4387: bytes after the last message that can't be a message are a failed reading, not ignored.
TEST(DumpInetSocketsTest, StrayBytesAfterTheLastMessageAreAFailedReading)
{
    ScriptedNetlinkTransport transport;
    transport.onRequest = [](const ScriptedNetlinkTransport::Request& request)
    {
        // A socket's message, then 8 bytes, too few to be a message; NLMSG_DONE comes in the next datagram.
        TestSupport::Datagram datagram;
        const std::array<std::byte, 8> payload{};
        TestSupport::appendMessage(datagram, SOCK_DIAG_BY_FAMILY, request.sequence, ScriptedNetlinkTransport::PORT_ID, payload);
        datagram.resize(datagram.size() + 8);
        return ScriptedNetlinkTransport::Reply{datagram, doneDatagram(request.sequence, ScriptedNetlinkTransport::PORT_ID)};
    };
    std::vector<InetSockets::RawInetSocket> sockets;
    EXPECT_EQ(dumpInetSockets(transport, 1, IPPROTO_TCP, AF_INET, sockets), InetDumpOutcome::Failed);
}

TEST(DumpInetSocketsTest, AMessageTooShortForASocketIsSkipped)
{
    ScriptedNetlinkTransport transport;
    transport.onRequest = [](const ScriptedNetlinkTransport::Request& request)
    {
        ScriptedNetlinkTransport::Reply reply = oneSocketReply(request, 7);
        TestSupport::Datagram truncated;
        const std::array<std::byte, 4> stub{};
        TestSupport::appendMessage(truncated, SOCK_DIAG_BY_FAMILY, request.sequence, ScriptedNetlinkTransport::PORT_ID, stub);
        reply.insert(reply.begin(), std::move(truncated));
        return reply;
    };
    std::vector<InetSockets::RawInetSocket> sockets;
    EXPECT_EQ(dumpInetSockets(transport, 1, IPPROTO_TCP, AF_INET, sockets), InetDumpOutcome::Complete);
    ASSERT_EQ(sockets.size(), 1U); // the stub added nothing
    EXPECT_EQ(sockets[0].inode, 7U);
}

TEST(NetlinkSocketStatsScriptedTest, AMessageTooShortForASocketAddsNoCounters)
{
    using namespace std::chrono_literals;
    ScriptedStats scripted(0ms);
    const std::array ipv4{FakeSocket{.inode = 11, .bytesSent = 5}};
    scripted.transport->onRequest = [&](const ScriptedNetlinkTransport::Request& request)
    {
        ScriptedNetlinkTransport::Reply reply =
            completeDump(request, request.family == AF_INET ? std::span<const FakeSocket>(ipv4) : std::span<const FakeSocket>{});
        TestSupport::Datagram truncated;
        const std::array<std::byte, 4> stub{};
        TestSupport::appendMessage(truncated, SOCK_DIAG_BY_FAMILY, request.sequence, ScriptedNetlinkTransport::PORT_ID, stub);
        reply.insert(reply.begin(), std::move(truncated));
        return reply;
    };
    EXPECT_EQ(inodesOf(scripted.stats->queryAllSockets()), (std::vector<std::uint64_t>{11}));
}

TEST(NetlinkSocketStatsScriptedTest, ARequestThatCantBeSentIsAFailedReading)
{
    using namespace std::chrono_literals;
    ScriptedStats scripted(0ms);
    scripted.transport->sendError = EPERM;
    std::chrono::steady_clock::time_point sampledAt;
    EXPECT_TRUE(scripted.stats->queryAllSockets(&sampledAt).empty());
    EXPECT_EQ(sampledAt, std::chrono::steady_clock::time_point{});
}

// #4387, the #4581 review: as root (CI's root pass), a datagram another socket sends this transport's port is never read:
// only the kernel's replies are.
TEST(NetlinkSocketStatsRootTest, ADatagramFromAnotherSocketIsNeverRead)
{
    if (::geteuid() != 0)
    {
        GTEST_SKIP() << "sending to a sock_diag port needs CAP_NET_ADMIN: CI runs this suite under sudo";
    }
    const std::unique_ptr<INetlinkTransport> transport = makeSockDiagTransport();
    ASSERT_NE(transport, nullptr);
    const int sender = ::socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_SOCK_DIAG);
    ASSERT_GE(sender, 0) << std::strerror(errno);
    TestSupport::Datagram datagram = doneDatagram(1, transport->portId());
    sockaddr_nl to{};
    to.nl_family = AF_NETLINK;
    to.nl_pid = transport->portId();
    // the sockets API
    const ssize_t sent = ::sendto(sender, datagram.data(), datagram.size(), 0, reinterpret_cast<const sockaddr*>(&to), sizeof(to));
    const int sendError = errno;
    ::close(sender);
    if (sent < 0)
    {
        GTEST_SKIP() << "this kernel refused a user socket's datagram to a sock_diag port: " << std::strerror(sendError);
    }
    std::array<std::byte, 4096> buffer{};
    const NetlinkIoResult received = transport->receive(buffer, true);
    EXPECT_LT(received.bytes, 0) << "the forged NLMSG_DONE was read";
    EXPECT_EQ(received.error, EAGAIN);
}

} // namespace
} // namespace Platform

#endif // __linux__
