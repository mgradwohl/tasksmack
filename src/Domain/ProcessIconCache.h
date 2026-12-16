#pragma once

// Process icons, loaded off the UI thread and kept in bounded memory (#1800).
//
// The UI thread asks lookup() for each process row it draws. The first time a process is seen, a load
// is queued and lookup() returns nothing (the row shows the generic icon); the ts-icon-read worker (a
// Domain::Worker, #3343) then reads the process's executable and that file's icon through
// Platform::IProcessIconSource, scales it to the size asked for, and files it. Later lookups of the
// process return the icon, or nothing for a program without one, from an O(1) map lookup that does not
// allocate.
//
// lookupFile() does the same for a file named by path rather than a running process (#1800): a
// startup entry's or a service's program, or a packaged app's logo. Its icons share the maps below
// with the processes', so a program that is running and starts at sign-in is read once.
//
// Four bounded LRU maps hold the state:
// - processes, by uniqueKey (pid + start time, so a reused PID is a new process): what each process
//   resolved to, at what size;
// - files, by iconFileKey(path): the same for files asked for by path;
// - icons, by executable path (case-folded where the platform's paths are) and size: the decoded
//   pixels, shared by every process running that executable;
// - misses, the same keys: executables with no icon, so they are not read again on every new process.
// A process keeps its icon's pixels alive (shared_ptr) after the icon map drops them, so memory is
// bounded by the process map's capacity times the distinct icons among those processes.
//
// The load queue is the cache's own, not the Worker's: it is newest first (the rows on screen now), and
// dropping its oldest request forgets that row's entry, so the row asks again (#1800). The Worker's job
// is only "drain the queue", one queued at most, so the worker's thread is the only thread, started with
// the first load queued.
//
// The faults its tests need (a drain refused, a drain that throws once admitted) come in through a policy,
// as Worker's StopState does (#3792): the cache is BasicProcessIconCache<Faults>, and ProcessIconCache, the
// one that ships, has NoIconCacheFaults, whose hooks are empty constexpr functions the optimiser removes. So
// the shipped cache has no test flags, no throw paths for them, and no lock taken to read one. Its member
// definitions are in ProcessIconCacheImpl.h, instantiated for NoIconCacheFaults once, in ProcessIconCache.cpp;
// a test includes that header to instantiate the cache with its own policy.

#include "Domain/DrainTrigger.h"
#include "Domain/LruMap.h"
#include "Domain/ThreadSafety.h"
#include "Platform/IProcessIconSource.h"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

namespace Domain
{

/// An icon ready to draw: sizePx x sizePx straight-alpha RGBA. Immutable once published.
struct ProcessIconImage
{
    std::uint64_t id = 0; ///< Unique per image this cache made, never reused: a texture cache's key
    int sizePx = 0;
    std::vector<std::uint8_t> rgba; ///< sizePx * sizePx * 4 bytes
};

struct ProcessIconCacheConfig
{
    std::size_t maxIcons = 512;      ///< Decoded icons kept by executable
    std::size_t maxMisses = 2048;    ///< Executables remembered as having no icon
    std::size_t maxProcesses = 4096; ///< Processes remembered
    std::size_t maxFiles = 1024;     ///< Files asked for by path (lookupFile) remembered
    std::size_t maxQueued = 256;     ///< Loads waiting; the oldest is dropped (and asked again later)
    bool startWorker = true;         ///< false: no thread; loadPending() runs the loads (tests, benchmarks)
};

/// @p pixels scaled to @p sizePx square: averaged over each target pixel's source pixels (alpha-weighted,
/// so transparent pixels don't darken edges) when shrinking, nearest pixel when growing. Empty when
/// @p pixels is not width * height * 4 bytes or a side is not positive.
[[nodiscard]] std::vector<std::uint8_t> scaleIconToSquare(const Platform::IconPixels& pixels, int sizePx);

/// The size an icon drawn @p sizePx square is read at: the smallest of the sizes icons are made in
/// that is at least as large, so it is shrunk (cleanly) rather than grown (blurred) -- a 13 px row's
/// icon is read at 16 px. 256 for anything larger.
[[nodiscard]] constexpr int iconSourceSize(int sizePx) noexcept
{
    constexpr std::array<int, 10> SIZES{16, 20, 24, 32, 40, 48, 64, 96, 128, 256};
    for (const int size : SIZES)
    {
        if (size >= sizePx)
        {
            return size;
        }
    }
    return SIZES.back();
}

/// The key lookupFile() files @p path under: its 64-bit FNV-1a hash. Computed once per row when its
/// list changes, not per frame.
[[nodiscard]] constexpr std::uint64_t iconFileKey(std::string_view path) noexcept
{
    constexpr std::uint64_t FNV_OFFSET_BASIS = 14695981039346656037ULL;
    constexpr std::uint64_t FNV_PRIME = 1099511628211ULL;
    std::uint64_t hash = FNV_OFFSET_BASIS;
    std::size_t index = 0;
    while (index < path.size())
    {
        hash ^= static_cast<std::uint8_t>(path[index]);
        hash *= FNV_PRIME;
        ++index;
    }
    return hash;
}

/// ProcessIconCache's fault policy: no faults. A test substitutes a policy, with the same members, that
/// injects them; each hook is called through the cache's copy of the policy, so a test's can hold state.
struct NoIconCacheFaults
{
    /// Whether the next drain submit() is answered Refused without asking the worker, as it is when there
    /// is no memory to queue one: the one case a queued load could be left with no drain to run it. Called
    /// on the looking-up thread, without the cache's lock.
    [[nodiscard]] static constexpr bool refuseDrain() noexcept
    {
        return false;
    }
    /// Called first by each drain, on the worker's thread, once it was admitted and before it loads
    /// anything. A test's may throw, as the drain's own bookkeeping can when memory runs out: the worker
    /// ends Failed with the loads queued still waiting. (The Worker itself can't fail a job it admitted
    /// before the body runs, #3472; a body can.)
    static constexpr void drainStarting() noexcept
    {}
};

template<typename Faults = NoIconCacheFaults> class BasicProcessIconCache
{
  public:
    struct Stats
    {
        std::size_t processes = 0;  ///< Processes remembered
        std::size_t files = 0;      ///< Files asked for by path remembered
        std::size_t icons = 0;      ///< Decoded icons held by the icon map
        std::size_t misses = 0;     ///< Executables remembered as having no icon
        std::size_t queued = 0;     ///< Loads waiting
        std::size_t pixelBytes = 0; ///< Pixel bytes of the icons the icon map holds
        std::uint64_t loads = 0;    ///< Icon reads asked of the source (loadIcon calls)
    };

    explicit BasicProcessIconCache(std::unique_ptr<Platform::IProcessIconSource> source,
                                   ProcessIconCacheConfig config = {},
                                   Faults faults = {});
    ~BasicProcessIconCache();

    BasicProcessIconCache(const BasicProcessIconCache&) = delete;
    BasicProcessIconCache& operator=(const BasicProcessIconCache&) = delete;
    BasicProcessIconCache(BasicProcessIconCache&&) = delete;
    BasicProcessIconCache& operator=(BasicProcessIconCache&&) = delete;

    /// The icon of process @p uniqueKey (PID @p pid, named @p name) at @p sizePx, or nullptr while it
    /// loads and when it has none. Queues the load the first time the process is seen at that size.
    /// @p startTimeTicks is the process's start time (0 unknown), which the source checks against the
    /// process it opens by PID, so a reused PID's icon isn't drawn on this row (#4183).
    /// UI thread; allocates only then.
    [[nodiscard]] std::shared_ptr<const ProcessIconImage>
    lookup(std::uint64_t uniqueKey, std::int32_t pid, std::string_view name, int sizePx, std::uint64_t startTimeTicks = 0)
        TS_EXCLUDES(m_Mutex);

    /// The icon of the file at @p path (a program, or an image such as a packaged app's logo; #1800),
    /// filed under @p fileKey (iconFileKey(path)), at @p sizePx; nullptr while it loads, when it has
    /// none, and for an empty path. @p name is what the row lists it as, for a source that finds
    /// icons by name too (Linux). Queues the load the first time the file is asked for at that
    /// size. UI thread; allocates only then.
    [[nodiscard]] std::shared_ptr<const ProcessIconImage>
    lookupFile(std::uint64_t fileKey, std::string_view path, std::string_view name, int sizePx) TS_EXCLUDES(m_Mutex);

    /// Runs the queued loads on the calling thread, newest first; how many ran. For a cache made with
    /// startWorker false; with a worker it races it harmlessly.
    std::size_t loadPending() TS_EXCLUDES(m_Mutex);

    [[nodiscard]] Stats stats() const TS_EXCLUDES(m_Mutex);

  private:
    struct Request
    {
        std::uint64_t uniqueKey = 0; ///< The process's uniqueKey, or the file's key
        std::int32_t pid = 0;
        std::uint64_t startTimeTicks = 0; ///< With pid, the process's identity (0 unknown, and for a file)
        int sizePx = 0;
        std::string name;
        bool file = false; ///< A lookupFile() request: path is the file, there is no process
        std::string path;
    };

    struct ProcessEntry
    {
        int sizePx = 0;
        std::shared_ptr<const ProcessIconImage> icon; ///< nullptr while queued, and for a process without one
        /// The name it was looked up under: a process that execs keeps its PID and start time but not its
        /// name, and its icon is the new program's (#2496).
        std::string name;
    };

    /// lookup() and lookupFile(): the entry of @p key in the processes or the files map.
    [[nodiscard]] std::shared_ptr<const ProcessIconImage> lookupEntry(bool file,
                                                                      std::uint64_t key,
                                                                      std::int32_t pid,
                                                                      std::uint64_t startTimeTicks,
                                                                      std::string_view name,
                                                                      std::string_view path,
                                                                      int sizePx) TS_EXCLUDES(m_Mutex);
    /// The processes map, or the files map for a lookupFile() request. Called with the lock held.
    [[nodiscard]] LruMap<std::uint64_t, ProcessEntry>& entries(bool file) noexcept TS_REQUIRES(m_Mutex)
    {
        return file ? m_Files : m_Processes;
    }
    /// The worker's job: run the queued loads, newest first, until the queue is empty or @p stop is
    /// signalled, waking the frame loop each time the queue drains.
    void drain(const std::stop_token& stop) TS_EXCLUDES(m_Mutex);
    /// Has the worker drain the queue; called without the lock held. A refused drain takes the queued
    /// loads back; a worker that has ended is reported (reportWorkerFailure()).
    void wakeWorker() TS_EXCLUDES(m_Mutex);
    /// Logs, once, that the worker is Failed (no thread could be started, or a drain threw), whenever
    /// that happened; called without the lock held, by every lookup. The rows keep the generic icon.
    void reportWorkerFailure() TS_EXCLUDES(m_Mutex);
    /// Loads one request; the source is called without the lock held.
    void load(const Request& request) TS_EXCLUDES(m_Mutex);
    /// Drops the process or file, so its next lookup queues a load again (after a load threw).
    void forget(bool file, std::uint64_t key) TS_EXCLUDES(m_Mutex);
    [[nodiscard]] std::string iconKey(std::string_view executablePath, std::string_view name, int sizePx) const;

    std::unique_ptr<Platform::IProcessIconSource> m_Source;
    ProcessIconCacheConfig m_Config;
    Faults m_Faults; // Empty for the cache that ships (NoIconCacheFaults)
    bool m_FoldCase = false;
    bool m_KeyByName = false; // the source's findsIconsByName() (#2462)

    mutable std::mutex m_Mutex;
    LruMap<std::uint64_t, ProcessEntry> m_Processes TS_GUARDED_BY(m_Mutex);
    LruMap<std::uint64_t, ProcessEntry> m_Files TS_GUARDED_BY(m_Mutex);
    LruMap<std::string, std::shared_ptr<const ProcessIconImage>> m_Icons TS_GUARDED_BY(m_Mutex);
    LruMap<std::string, bool> m_Misses TS_GUARDED_BY(m_Mutex);
    std::deque<Request> m_Queue TS_GUARDED_BY(m_Mutex);
    std::uint64_t m_NextIconId TS_GUARDED_BY(m_Mutex) = 1;
    std::uint64_t m_Loads TS_GUARDED_BY(m_Mutex) = 0;
    std::atomic<bool> m_WorkerFailureReported{false}; // reportWorkerFailure() has logged that the worker failed

    DrainTrigger m_Drain; // Last: stopped and joined before the state above is destroyed (#3790)
};

/// The cache that ships: no faults. Its members are instantiated once, in ProcessIconCache.cpp.
using ProcessIconCache = BasicProcessIconCache<>;
extern template class BasicProcessIconCache<NoIconCacheFaults>;

} // namespace Domain
