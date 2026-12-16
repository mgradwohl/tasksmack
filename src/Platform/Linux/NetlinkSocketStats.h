#pragma once

// The kernel's INET_DIAG netlink headers (#4395): every Linux toolchain TaskSmack supports has them
// (linux-libc-dev on Debian and Ubuntu, kernel-headers on Fedora), so a build without them is an error
// rather than a configuration with no per-process network counters. Empty elsewhere, so Windows clangd
// can still parse a file that includes it.
#if defined(__linux__)

#if !__has_include(<linux/inet_diag.h>) || !__has_include(<linux/sock_diag.h>)
#error "TaskSmack needs the Linux kernel headers linux/inet_diag.h and linux/sock_diag.h (linux-libc-dev / kernel-headers)"
#endif

#include "Domain/ThreadSafety.h"
#include "InetSocketTable.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <span>
#include <unordered_map>
#include <utility>
#include <vector>

namespace Platform
{

/// Default TTL for socket stats cache (500ms balances freshness vs. CPU cost)
/// Network stats don't need to be as fresh as CPU/memory metrics.
///
/// This default can be overridden at runtime via LinuxProcessProbe::setSocketStatsCacheTtl() (which sets it on the one instance)
/// or via user config [sampling] socket_stats_cache_ttl_ms setting.
/// See Domain/SamplingConfig.h SOCKET_STATS_CACHE_TTL_MS_* constants.
inline constexpr auto DEFAULT_SOCKET_STATS_CACHE_TTL = std::chrono::milliseconds(500);

/// Per-socket network statistics from Netlink INET_DIAG
struct SocketStats
{
    std::uint64_t inode = 0;         // Socket inode (for PID mapping)
    std::uint64_t bytesReceived = 0; // Cumulative bytes received
    std::uint64_t bytesSent = 0;     // Cumulative bytes sent
};

/// Result of one send(2)/recv(2) on a netlink socket: bytes transferred, or -1 with `error` set
/// to the errno (EAGAIN/EWOULDBLOCK when a receive timed out or, non-blocking, nothing was queued).
struct NetlinkIoResult
{
    std::int64_t bytes = -1;
    int error = 0;
};

/// The NETLINK_SOCK_DIAG socket NetlinkSocketStats talks to. A seam so tests can script the
/// kernel's replies (stale tails, timeouts) and see the requests sent.
class INetlinkTransport
{
  public:
    INetlinkTransport() = default;
    virtual ~INetlinkTransport() = default;
    INetlinkTransport(const INetlinkTransport&) = delete;
    INetlinkTransport& operator=(const INetlinkTransport&) = delete;
    INetlinkTransport(INetlinkTransport&&) = delete;
    INetlinkTransport& operator=(INetlinkTransport&&) = delete;

    /// Send one request message.
    [[nodiscard]] virtual NetlinkIoResult send(std::span<const std::byte> request) = 0;
    /// Receive one datagram. Blocking reads are bounded by the socket's receive timeout;
    /// `nonBlocking` returns at once when nothing is queued (used to drain stale replies).
    [[nodiscard]] virtual NetlinkIoResult receive(std::span<std::byte> buffer, bool nonBlocking) = 0;
    /// The port ID the kernel addresses this socket's replies to (their nlmsg_pid); 0 = unknown.
    [[nodiscard]] virtual std::uint32_t portId() const noexcept = 0;
};

/// A NETLINK_SOCK_DIAG socket bound for dump requests, with a bounded receive timeout; null if one
/// can't be created or bound (no netlink, a seccomp filter).
[[nodiscard]] std::unique_ptr<INetlinkTransport> makeSockDiagTransport();

/// What came of one INET_DIAG dump.
enum class InetDumpOutcome : std::uint8_t
{
    Complete,    ///< NLMSG_DONE with no error: every socket of that protocol and family was returned.
    Unsupported, ///< The kernel has no diag module for it (ENOENT: IPv6 disabled, udp_diag not built).
    Failed,      ///< Timed out, interrupted, or an error part-way: what was appended is not a reading.
};

/// One INET_DIAG dump of every `protocol` (IPPROTO_TCP or IPPROTO_UDP) socket of address `family`
/// (AF_INET or AF_INET6), in every state, appending each socket's endpoints, state and inode to
/// `results` (#799: the Process Details Connections section). The endpoints, state and inode come from the
/// inet_diag_msg header; for TCP it also asks for INET_DIAG_INFO, tcp_info's byte counters for the Connections
/// tab's rates (#3079, #4434). `sequence` must differ from the transport's earlier requests'; replies
/// for any other sequence, or addressed to another port, are ignored, and anything still queued from
/// an earlier dump is drained first (as for NetlinkSocketStats, #1160).
[[nodiscard]] InetDumpOutcome dumpInetSockets(
    INetlinkTransport& transport, std::uint32_t sequence, int protocol, int family, std::vector<InetSockets::RawInetSocket>& results);

/// Queries TCP socket statistics via Netlink INET_DIAG.
/// This provides per-socket byte counters that can be mapped to processes.
///
/// TCP only (#1101): the kernel reports byte counters (tcp_info's tcpi_bytes_received and
/// tcpi_bytes_acked, Linux 4.2+) only for TCP. A UDP sock_diag dump carries no INET_DIAG_INFO and
/// no byte counts at all, so UDP traffic -- QUIC/HTTP3, WebRTC calls, games, DNS -- can't be
/// attributed to a process this way, and UDP sockets are not queried. Attributing it would need
/// eBPF or per-cgroup accounting.
///
/// Each dump request carries a fresh sequence number, and the reader keeps only replies with that
/// sequence number addressed to this socket, after draining anything still queued from an earlier
/// dump; a dump that times out or fails mid-way is reported as failed rather than returned or
/// cached as a complete reading (#1160).
///
/// Performance optimization: Results are cached with a configurable TTL to avoid
/// expensive kernel queries on every call. The default TTL of 500ms balances
/// network stat freshness against CPU cost (~10% of refresh cycle without caching).
class NetlinkSocketStats
{
  public:
    /// Construct with default cache TTL (500ms)
    NetlinkSocketStats();

    /// Construct with custom cache TTL
    /// @param cacheTtl Time-to-live for cached results. Use 0ms to disable caching.
    explicit NetlinkSocketStats(std::chrono::milliseconds cacheTtl);

    /// Test seam: query through `transport` instead of a real NETLINK_SOCK_DIAG socket.
    /// A null transport leaves the instance unavailable.
    NetlinkSocketStats(std::unique_ptr<INetlinkTransport> transport, std::chrono::milliseconds cacheTtl);

    ~NetlinkSocketStats() noexcept;

    NetlinkSocketStats(const NetlinkSocketStats&) = delete;
    NetlinkSocketStats& operator=(const NetlinkSocketStats&) = delete;
    NetlinkSocketStats(NetlinkSocketStats&&) = delete;
    NetlinkSocketStats& operator=(NetlinkSocketStats&&) = delete;

    /// Query all TCP sockets with byte counters.
    /// Returns a vector of SocketStats with inode and byte counters.
    /// Results are cached; subsequent calls within the TTL return cached data.
    /// A failed or incomplete kernel dump returns an empty vector, leaves `*sampledAt` untouched,
    /// and is not cached, so a caller can tell it from a complete reading with no sockets.
    /// @param sampledAt If non-null, receives when the returned data was read from the kernel
    ///                  (the original query time for a cache hit).
    [[nodiscard]] std::vector<SocketStats> queryAllSockets(std::chrono::steady_clock::time_point* sampledAt = nullptr)
        TS_EXCLUDES(m_SocketMutex);

    /// Check if Netlink INET_DIAG is available and functional
    [[nodiscard]] bool isAvailable() const noexcept
    {
        return m_Available;
    }

    /// The cache TTL, and a new one (from Settings' socket_stats_cache_ttl_ms, #4392): the next query uses it.
    [[nodiscard]] std::chrono::milliseconds cacheTtl() const TS_EXCLUDES(m_SocketMutex);
    void setCacheTtl(std::chrono::milliseconds cacheTtl) TS_EXCLUDES(m_SocketMutex);

    /// Tests only: drop the cached reading, so the next query hits the kernel (or the scripted transport).
    void invalidateCacheForTesting() noexcept TS_EXCLUDES(m_SocketMutex);

    /// What reads the time, so a test steps a fake clock past the TTL instead of sleeping (#4394).
    using SteadyClock = std::function<std::chrono::steady_clock::time_point()>;
    /// Test seam: read the time from `clock` (empty: steady_clock), from the next query on.
    void setClockForTesting(SteadyClock clock) TS_EXCLUDES(m_SocketMutex)
    {
        const std::scoped_lock lock(m_SocketMutex);
        m_Clock = std::move(clock);
    }

  private:
    std::unique_ptr<INetlinkTransport> m_Transport TS_PT_GUARDED_BY(m_SocketMutex); // set once by the constructor (null when unavailable)
    bool m_Available = false;                                                       // Whether INET_DIAG is functional
    mutable std::mutex m_SocketMutex;                                               // socket operations and the cache
    std::uint32_t m_NextSequence TS_GUARDED_BY(m_SocketMutex) = 1;                  // nlmsg_seq of the next dump request

    // Cache state
    std::chrono::milliseconds m_CacheTtl TS_GUARDED_BY(m_SocketMutex);                   // Cache time-to-live
    std::chrono::steady_clock::time_point m_LastQueryTime TS_GUARDED_BY(m_SocketMutex);  // When cache was last populated
    std::vector<SocketStats> m_CachedResults TS_GUARDED_BY(m_SocketMutex);               // Cached socket stats
    std::chrono::steady_clock::time_point m_LastSampleTime TS_GUARDED_BY(m_SocketMutex); // When the last kernel query ran (even with TTL 0)
    SteadyClock m_Clock TS_GUARDED_BY(m_SocketMutex);                                    // See setClockForTesting(); empty: steady_clock

    /// Dump every TCP socket (IPv4 and IPv6) into `results`. False if a dump timed out or failed
    /// mid-way (`results` then holds a partial reading the caller must not use).
    [[nodiscard]] bool queryTcpSockets(std::vector<SocketStats>& results) TS_REQUIRES(m_SocketMutex);

    /// One INET_DIAG dump for `protocol` and address `family`; see queryTcpSockets().
    [[nodiscard]] bool queryDump(int protocol, int family, std::vector<SocketStats>& results) TS_REQUIRES(m_SocketMutex);
};

/// The process holding a socket when the inode-to-PID map was built.
struct SocketOwner
{
    std::int32_t pid = 0;
    // The owner's start time (/proc/[pid]/stat field 22, the same ticks as
    // ProcessCounters::startTimeTicks), so Domain credits the process and not a later one that
    // reused its PID (#1336). 0 = couldn't be read (unknown).
    std::uint64_t startTimeTicks = 0;
    // Its name (comm, raw bytes) from the same stat read as the start time (#4389), so a PID reused after the walk can't
    // lend its name to the old owner's row. Empty where the map's builder doesn't need it (LinuxProcessProbe's).
    std::string name;
};

/// Build a mapping from socket inode to owning process by scanning <procRoot>/[pid]/fd/*
/// Returns map: inode -> owner. A socket open in several processes (inherited across fork(), passed
/// over a UNIX socket) maps to the lowest PID, so its owner doesn't flip between rebuilds with
/// readdir() order (#1099).
/// Each process's fd links and stat file are read through one open handle on its <procRoot>/[pid]
/// directory: once that process exits the handle refers to nothing, so a process that reuses its
/// PID mid-scan can't pair its start time with the old process's sockets, or the reverse (#1336).
[[nodiscard]] std::unordered_map<std::uint64_t, SocketOwner> buildInodeToPidMap(const std::filesystem::path& procRoot = "/proc");

/// Record `owner` as holding socket `inode` in an inode-to-PID map, unless a lower PID already holds
/// it (see buildInodeToPidMap()). LinuxProcessProbe builds the same map during its own fd walk (#1426).
void addSocketOwner(std::unordered_map<std::uint64_t, SocketOwner>& inodeToPid, std::uint64_t inode, SocketOwner owner);

} // namespace Platform

#endif // __linux__
