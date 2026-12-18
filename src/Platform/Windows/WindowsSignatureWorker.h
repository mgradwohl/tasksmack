#pragma once

// The process probe's signature worker (#3070): the Processes table's Signature column checks each process
// image's Authenticode signature, which costs milliseconds a file (more for a large one, whose whole file
// is hashed for the catalog lookup), far too much for a sample, let alone the UI thread. So a request only
// queues the image's path; this worker, its own thread (ts-sig-check), checks one file at a time through
// WindowsImageSignature.h's checkSignature(), pausing between files, and the probe takes each result on a
// later sample with find(). Nothing waits for it: a process is published at once, its signature "not
// checked yet" until the answer is in.
//
// - The publisher (the version info's CompanyName, SignatureFunctions::readPublisher) is read in the same pass
//   and handed over with the answer (#3703): a new image's version info is file I/O, tens of milliseconds while
//   the file is first scanned, which the process sampler then never waits on.
// - A process's request names the process too (#4021): its check binds to the file its image was mapped from
//   (SignatureFunctions::openProcessImage), verifies the signature through that handle and reads the publisher
//   through it too (#4057), never the file at the path, which a running process can rename its
//   image away from and leave a signed decoy at. So its
//   answer is the process's own, kept under its path and its identity: thirty svchost.exe processes are thirty
//   bindings, but one WinVerifyTrust check, the rest from the cache by the bound file's stamp. A process whose file
//   can't be bound is answered Unknown, saying why, with no publisher; a protected one, which never can be, is
//   checked by its path.
// - The pause between files follows a WinVerifyTrust call only: an answer from the cache, or a file that couldn't
//   be opened or bound, costs no check, so the next file isn't kept waiting for it.
// - A process that has gone is dropped before its turn (#4059): no binding, no check, no pause, no answer and no
//   cache entry, so a build's thousands of short-lived processes don't hold the queue (and, full, admission) while a
//   long-lived one waits behind them. Gone is either of two signals. The probe stopped asking: a queued process no
//   request() or find() has asked for through a whole sample (beginSample()) is no longer in its list, the rule a
//   turn expires by (#3403); this costs nothing, and is decided under the lock as the entry is taken. Or it has
//   exited: SignatureFunctions::processExited, the start-time-verified open's exit state, asked with no lock held.
//   Its table entry is erased, so a process still asked for is simply requested again.
//
// - Cached by path and {file ID, change time, size} (SignatureCache, bounded; #3292): a second process of
//   the same image costs a file open and stamp read, not another check, and a file replaced or changed is
//   checked anew. A file with no ID (FAT, some network shares) isn't cached: it is checked every time.
// - Each key (a path, or a process's path and identity) is queued at most once at a time.
// - The path table, and so the queue, is bounded too: when full, the answers already taken are forgotten
//   (a path still being polled is requested again by find()). When every path in it is still queued, a new
//   path isn't admitted (#3340): it stays "not checked yet" and find() requests it again on a later sample.
//   A count of the queued paths says so at once (#3418), so a path turned away costs no sweep of the table.
// - Those later samples take turns (#3403): the first path turned away is where admission resumes, so a
//   probe asking for more images than the table holds, in the same order each sample, gets a table's worth
//   further each sample instead of the first ones over and over. The probe marks each sample with
//   beginSample(), and a turn nobody asks for through a whole sample is over.
//
// The thread is a Domain::DrainTrigger (#3343, #3999). The path table stays the queue, as ProcessIconCache's load queue
// does (#3468): it is what keeps each path queued once, bounds it, takes turns and counts what is queued, and
// a Worker job per path would only restate that, with a scan of its queue on every request. The trigger's job
// is one drain of the table's queue, one queued at most: a path queued while a drain waits merges into it,
// and one queued while a drain runs queues the next, which may have found the queue empty already.
// - The thread starts with the first request, and is stopped and joined by the destructor; a check in
//   progress finishes first (WinVerifyTrust can't be interrupted, so no cancel hook is armed), and the rest of
//   the queue is dropped. A pause between files ends at the stop.
// - A check that throws a std::exception is answered Unknown with its message. Anything else that escapes a
//   drain ends the Worker Failed rather than std::terminate; so does a thread that can't be started. A Failed
//   worker is reported once, by the next request() or find(): every path queued is answered Unknown with
//   the reason, and so is each path asked for after, so none stays "not checked yet" for good, and the
//   reason is logged once. Those answers read no publisher: find() leaves the caller's alone, and ended() tells
//   the caller to read it itself, as the probe did before #3703, so a new process still gets one (#3862).
//
// Free of <windows.h>: the calls are SignatureFunctions, so the queueing, the caching and the hand-over are
// tested on every platform with fakes (tests/Platform/WindowsMath/test_WindowsSignatureWorker.cpp).
//
// The faults those tests need (a drain refused, a key or an end answer that can't be made for want of memory)
// come in through a policy, as Domain::Worker's StopState does (#3792): the worker is
// BasicSignatureWorker<Faults>, and SignatureWorker, the one that ships, has NoSignatureWorkerFaults, whose
// hooks are empty constexpr functions the optimiser removes. So the shipped worker carries no test flags and
// no throw paths for them.
//
// Locks: m_Mutex is taken before the Worker's own (request() submits under it). The Worker never calls back
// into this class under its lock: a drain takes m_Mutex on the worker's thread with no Worker lock held.

#include "Domain/DrainTrigger.h"
#include "Platform/ImageSignature.h"
#include "Platform/ThreadName.h"
#include "WindowsImageSignature.h"

#include <spdlog/spdlog.h>

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <exception>
#include <format>
#include <mutex>
#include <optional>
#include <ranges>
#include <stop_token>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>

namespace Platform::WindowsSignature
{

/// How the worker paces and bounds itself.
struct WorkerOptions
{
    /// The pause after each file, so a burst of new images (the first sample) is checked at a gentle pace.
    std::chrono::milliseconds pause{0};
    std::size_t maxCachedFiles = 4096; ///< SignatureCache's bound: the paths whose answers are kept
    std::size_t maxPaths = 4096;       ///< The path table's bound
    /// Called first on the worker's thread (Windows: background priority, so the checks' reads yield to
    /// everything else). Nullable.
    void (*onWorkerStart)() = nullptr;
};

/// The signature worker's fault policy: no faults. A test substitutes a policy, with the same members, that
/// injects them; each hook is called through the worker's copy of the policy, so a test's can hold state. Every
/// hook is called under the worker's m_Mutex, on the thread that asked (request(), find()).
struct NoSignatureWorkerFaults
{
    /// Whether the next drain submit() is answered Refused without asking the Worker, as it is when there is
    /// no memory to queue one: the one case a queued path could be left with no drain to run it.
    [[nodiscard]] static constexpr bool refuseDrain() noexcept
    {
        return false;
    }
    /// After the take-back that follows a refused drain. A test's refuseDrain() may have every key made under
    /// the lock throw std::bad_alloc until then (makingKey()), as the memory that just ran out would: the
    /// take-back must not need one.
    static constexpr void tookBack() noexcept
    {}
    /// Before each key made under the lock. A test's may throw std::bad_alloc.
    static constexpr void makingKey() noexcept
    {}
    /// Before each answer made for a path queued after the worker ended. A test's may throw std::bad_alloc, as
    /// copying the end note can when memory has run out: the path stays queued, for the next call to answer.
    static constexpr void makingEndAnswer() noexcept
    {}
};

template<typename Faults = NoSignatureWorkerFaults> class BasicSignatureWorker
{
  public:
    BasicSignatureWorker(const SignatureFunctions& functions, const WorkerOptions& options, Faults faults = {})
        : m_Fns(functions),
          m_Options(options),
          m_Faults(std::move(faults)),
          m_Cache(options.maxCachedFiles),
          m_Drain(SIGNATURE_CHECK_THREAD_NAME, [this](const std::stop_token& stop) { drain(stop); })
    {}

    /// Stops the worker and joins it (a check in progress finishes first): m_Drain, the last member, goes
    /// first, while the table it files into is alive.
    ~BasicSignatureWorker() = default;

    BasicSignatureWorker(const BasicSignatureWorker&) = delete;
    BasicSignatureWorker& operator=(const BasicSignatureWorker&) = delete;
    // Not movable: the thread holds `this`
    BasicSignatureWorker(BasicSignatureWorker&&) = delete;
    BasicSignatureWorker& operator=(BasicSignatureWorker&&) = delete;

    /// Queues a check of @p path (UTF-8) for a process just seen, unless one is queued already or the table
    /// is full of queued paths (then it isn't admitted, and find() asks again later). Its last
    /// answer is withdrawn until the check is done: the file may have been replaced since, and the check
    /// (from the cache when the file's stamp is unchanged) says so. Never blocks on a check.
    void request(std::string_view path)
    {
        const std::scoped_lock lock(m_Mutex);
        static_cast<void>(workerEndedLocked());
        requestLocked(path, keyLocked(path, std::nullopt), Asker::NewProcess, std::nullopt);
    }

    /// As request(@p path), for the image @p process runs (#4021): checked as the file its image was mapped from,
    /// bound through SignatureFunctions::openProcessImage, and answered for this process alone.
    void request(std::string_view path, const ImageProcess& process)
    {
        const std::scoped_lock lock(m_Mutex);
        static_cast<void>(workerEndedLocked());
        requestLocked(path, keyLocked(path, process), Asker::NewProcess, process);
    }

    /// The answer for @p path once checked since the last request(); nullopt while queued or checking.
    /// A path the table has forgotten (it overflowed), or never admitted (it was full), is requested again
    /// on its turn (#3403). With an answer, @p publisher (when given) is set to the publisher read with it
    /// (#3703); it is left alone without one, and with an answer made because the worker ended, which read
    /// none (#3862: ended() says so).
    [[nodiscard]] std::optional<SignatureCheck> find(std::string_view path, std::string* publisher = nullptr)
    {
        return findFor(path, std::nullopt, publisher);
    }

    /// As find(@p path), for the image @p process runs (#4021): the answer request(@p path, @p process) asked for.
    [[nodiscard]] std::optional<SignatureCheck> find(std::string_view path, const ImageProcess& process, std::string* publisher = nullptr)
    {
        return findFor(path, process, publisher);
    }

    /// The key the table files the image @p process runs from @p path under (#4021). A caller that asks for one
    /// image every sample until it is answered (the probe, #4059) makes it once and passes it to find(), so a
    /// sample makes no key (#4276): each one folds the path's case into a copy and formats the process into it.
    [[nodiscard]] static std::string keyFor(std::string_view path, const ImageProcess& process)
    {
        return imageKey(path, process);
    }

    /// As find(@p path, @p process), with @p key, keyFor(@p path, @p process), made by the caller once (#4276). The
    /// table copies it only when the path is requested again. An empty @p key is never looked up or filed (keyFor()
    /// never makes one): the key is made here instead, as find(@p path, @p process) makes it.
    [[nodiscard]] std::optional<SignatureCheck>
    find(std::string_view path, const ImageProcess& process, const std::string& key, std::string* publisher = nullptr)
    {
        if (key.empty())
        {
            return findFor(path, process, publisher);
        }
        const std::scoped_lock lock(m_Mutex);
        return findLocked(path, process, key, publisher, [this, &key] { return copyKeyLocked(key); });
    }

    /// Whether the worker has ended (#3862): no thread could be started, or a drain failed. It stays ended, and
    /// answers every path Unknown with the reason (logged once, by this call or the next request() or find()),
    /// but reads no publisher with those answers: the caller reads that itself.
    [[nodiscard]] bool ended()
    {
        const std::scoped_lock lock(m_Mutex);
        return workerEndedLocked();
    }

    /// Marks the start of the probe's next sample (#3403): a path waiting its turn keeps it until the end of
    /// the sample after the last one that asked for it, so a turn whose process has gone expires on time,
    /// whichever paths are still asked for, and a second process of one image can't pass for a new sample.
    void beginSample()
    {
        const std::scoped_lock lock(m_Mutex);
        ++m_Sample;
    }

    /// Waits up to @p timeout for the queue to empty and the check in progress to finish (tests). True
    /// when it has.
    [[nodiscard]] bool waitUntilIdle(std::chrono::milliseconds timeout)
    {
        std::unique_lock lock(m_Mutex);
        return m_Idle.wait_for(lock, timeout, [this] { return m_Queue.empty() && !m_Checking; });
    }

    /// The distinct files whose answers the cache holds (tests).
    [[nodiscard]] std::size_t cachedFileCount() const
    {
        return m_Cache.size();
    }

    /// The paths the table holds, answered or queued (tests).
    [[nodiscard]] std::size_t pathCount() const
    {
        const std::scoped_lock lock(m_Mutex);
        return m_Paths.size();
    }

    /// The paths the table holds queued or being checked, by the worker's count of them (tests, #3418).
    [[nodiscard]] std::size_t queuedPathCount() const
    {
        const std::scoped_lock lock(m_Mutex);
        return m_QueuedCount;
    }

  private:
    /// find() for @p path and, when given, the process @p process.
    [[nodiscard]] std::optional<SignatureCheck>
    findFor(std::string_view path, const std::optional<ImageProcess>& process, std::string* publisher)
    {
        std::string key = imageKey(path, process);
        const std::scoped_lock lock(m_Mutex);
        return findLocked(path, process, key, publisher, [&key] { return std::move(key); });
    }

    /// find() under m_Mutex, for the path's table key @p key. @p tableKey() gives the table a key of its own, called
    /// only when the path is requested again.
    template<typename TableKey>
    [[nodiscard]] std::optional<SignatureCheck> findLocked(std::string_view path,
                                                           const std::optional<ImageProcess>& process,
                                                           const std::string& key,
                                                           std::string* publisher,
                                                           TableKey&& tableKey)
    {
        // Before the answer: a worker that failed with paths queued answers them here, since a path already
        // in the table never reaches request() again (#3343).
        static_cast<void>(workerEndedLocked());
        const auto found = m_Paths.find(key);
        if (found == m_Paths.end())
        {
            requestLocked(path, std::forward<TableKey>(tableKey)(), Asker::LaterSample, process);
            return std::nullopt;
        }
        found->second.askedInSample = m_Sample; // still in the probe's list (#4059)
        if (publisher != nullptr && found->second.result.has_value() && found->second.publisherRead)
        {
            *publisher = found->second.publisher;
        }
        return found->second.result;
    }

    struct PathState
    {
        std::optional<SignatureCheck> result; ///< The last answer; nullopt while queued
        std::string publisher;                ///< Read with it (#3703); empty with no answer, or none named
        bool publisherRead = false;           ///< The answer came from a check, which read the publisher (#3862)
        bool queued = false;
        std::uint64_t askedInSample{}; ///< The last sample (beginSample()) a request() or find() asked for it (#4059)
    };

    /// Who asks for a path: request(), for a process just seen, or find(), asking again on a later sample.
    enum class Asker : std::uint8_t
    {
        NewProcess,
        LaterSample,
    };

    /// Where admission resumes after the table turned a path away (#3403). One key, so O(1) memory.
    struct Turn
    {
        std::string resumeAt;          ///< The first path turned away: the next one admitted
        std::uint64_t askedInSample{}; ///< The last sample (beginSample()) that asked for it
    };

    /// A path waiting in m_Queue, with its m_Paths key, made at admission: so taking it back, answering it
    /// and checking it make no key, and the take-back after a refused drain (no memory) allocates nothing.
    struct QueuedPath
    {
        std::string path;
        std::string key;
        std::optional<ImageProcess> process; ///< The process whose image this is, bound for its check (#4021)
    };

    /// The table's key for @p path and, when given, @p process (#4021): a process's answer is its own, since its
    /// image may not be the file at its path.
    [[nodiscard]] static std::string imageKey(std::string_view path, const std::optional<ImageProcess>& process)
    {
        std::string key = pathKey(path);
        if (process.has_value())
        {
            key += std::format("\n{}:{}", process->pid, process->startTimeTicks);
        }
        return key;
    }

    /// imageKey() under m_Mutex: every key made under the lock goes through here, so a test's fault policy can
    /// have it throw where an allocation can't be allowed to: the take-back after a refused drain.
    [[nodiscard]] std::string keyLocked(std::string_view path, const std::optional<ImageProcess>& process)
    {
        m_Faults.makingKey();
        return imageKey(path, process);
    }

    /// A copy of a caller's key (find() with keyFor()'s) under m_Mutex, through the same fault hook as keyLocked().
    [[nodiscard]] std::string copyKeyLocked(const std::string& key)
    {
        m_Faults.makingKey();
        return key;
    }

    /// request() under m_Mutex.
    void requestLocked(std::string_view path, std::string key, Asker asker, const std::optional<ImageProcess>& process)
    {
        if (const auto found = m_Paths.find(key); found != m_Paths.end() && found->second.queued)
        {
            found->second.askedInSample = m_Sample; // still in the probe's list (#4059)
            return;
        }
        if (!m_Paths.contains(key))
        {
            if (asker == Asker::LaterSample && !isTurnLocked(key))
            {
                // Not its turn (#3403): the table turned a path away, and that one is admitted first, then
                // those after it. The probe asks in the same order each sample, so admitting this one now
                // would hand the table to the first paths in that order every sample, and the later ones
                // would never be checked. It stays "not checked yet", and comes round again.
                return;
            }
            if (m_Paths.size() >= m_Options.maxPaths)
            {
                // Full: forget what has been answered and taken; what is queued stays, its check to come.
                // When every path in it is queued there is nothing to forget, and the count says so without
                // a sweep of the whole table under the lock (#3418).
                if (m_QueuedCount < m_Paths.size())
                {
                    std::erase_if(m_Paths, [](const auto& entry) { return !entry.second.queued; });
                }
                if (m_Paths.size() >= m_Options.maxPaths)
                {
                    // Still full, every path queued (#3340): this one isn't admitted, so neither the table
                    // nor the queue grows past the bound. Nothing queued is evicted either (its check still
                    // comes). The path stays "not checked yet", and find() asks again on a later sample,
                    // once checks have drained the queue; admission resumes with it (#3403).
                    if (!m_Turn.has_value())
                    {
                        m_Turn = Turn{.resumeAt = key, .askedInSample = m_Sample};
                    }
                    else if (m_Turn->resumeAt == key)
                    {
                        m_Turn->askedInSample = m_Sample;
                    }
                    return;
                }
            }
        }
        if (m_Turn.has_value() && m_Turn->resumeAt == key)
        {
            m_Turn.reset(); // its turn has come: those after it are admitted as there's room
        }
        // Transactional: what allocates (the queue entry, its copies, the table's node) comes first, and a throw
        // there leaves the queue, the table and the count as they were.
        m_Queue.push_back(QueuedPath{.path = std::string(path), .key = key, .process = process});
        PathState* state = nullptr;
        try
        {
            state = &m_Paths[std::move(key)];
        }
        catch (...)
        {
            m_Queue.pop_back();
            throw;
        }
        state->result.reset();
        state->publisher.clear();
        state->publisherRead = false;
        state->queued = true;
        state->askedInSample = m_Sample;
        ++m_QueuedCount; // not queued before: a queued path returned at the top
        submitDrainLocked();
    }

    /// Has the Worker drain m_Queue (under m_Mutex), after a path was queued.
    void submitDrainLocked()
    {
        if (m_EndNote.has_value())
        {
            failQueuedLocked(*m_EndNote); // the worker has ended: answered at once, never left queued
            return;
        }
        const Domain::SubmitResult result = m_Faults.refuseDrain() ? Domain::SubmitResult::Refused : m_Drain.wake();
        if (result == Domain::SubmitResult::Refused)
        {
            // No drain queued (no memory to queue one; a queued drain would have merged), and the one running,
            // if any, may have found the queue empty already: nothing is sure to check these paths. Take them
            // back, so find() asks again on a later sample, rather than leave them "not checked yet" for good.
            // A drain that does run meanwhile finds less to do. Memory has just run out, so this allocates
            // nothing: each entry carries its key, and the lookups, erases and clear make none.
            for (const QueuedPath& queued : m_Queue)
            {
                if (const auto found = m_Paths.find(queued.key); found != m_Paths.end() && found->second.queued)
                {
                    --m_QueuedCount;
                    m_Paths.erase(found);
                }
            }
            m_Queue.clear();
            m_Faults.tookBack();
            m_Idle.notify_all();
            return;
        }
        if (result == Domain::SubmitResult::Closed)
        {
            // The worker has ended (Closed answers only then): no thread could be started, or a drain failed
            // since the last request. Every queued path, this one too, is answered as a check that couldn't be
            // made.
            static_cast<void>(workerEndedLocked());
        }
    }

    /// Whether the Worker has ended (under m_Mutex). The first time it is seen ended, every path still
    /// queued, and the one being checked when a drain threw, is answered Unknown with the reason, which
    /// is logged; each path queued after is answered the same at once (submitDrainLocked()). A path whose
    /// answer couldn't be made then (no memory to copy the note) is still queued, and is answered here, by the
    /// next request() or find(), whichever path it asks for.
    bool workerEndedLocked()
    {
        if (m_EndNote.has_value())
        {
            if (!m_Queue.empty())
            {
                failQueuedLocked(*m_EndNote); // a path left queued when its answer couldn't be copied
            }
            return true;
        }
        if (!m_Drain.failed())
        {
            return false;
        }
        // The reason first: if copying it throws, nothing has changed, and the next call reports it. A sweep
        // cut short (no memory) leaves the rest queued and counted, and the next call goes on with it.
        std::string note = "The signature checks have stopped: " + m_Drain.failure();
        for (PathState& entry : m_Paths | std::views::values)
        {
            if (entry.queued)
            {
                entry.result = SignatureCheck{.signature = ImageSignature::Unknown, .note = note, .signer = {}};
                markAnsweredLocked(entry);
            }
        }
        m_Queue.clear();
        m_Checking = false; // a drain that threw left its path behind; none runs any more
        spdlog::warn("SignatureWorker: {}; signatures read Unknown", note);
        m_EndNote = std::move(note);
        m_Idle.notify_all();
        return true;
    }

    /// Whether a later sample's ask for @p key, not in the table, may be admitted now (under m_Mutex): yes
    /// when no path is waiting its turn, or this is the one; no for the others until it has been. A whole
    /// sample without an ask for the one waiting (that process has gone) ends its turn, so admission never
    /// waits on a path nobody asks for.
    [[nodiscard]] bool isTurnLocked(const std::string& key)
    {
        if (!m_Turn.has_value())
        {
            return true;
        }
        if (m_Turn->resumeAt == key)
        {
            m_Turn->askedInSample = m_Sample;
            return true;
        }
        if (m_Sample > m_Turn->askedInSample + 1)
        {
            m_Turn.reset(); // the sample after its last ask went by without it
            return true;
        }
        return false;
    }

    /// Answers every queued path as Unknown with @p note, and empties the queue (under m_Mutex). A copy of
    /// the note that throws (no memory) leaves the paths not yet answered queued, and the queue as it is, for
    /// workerEndedLocked() to answer on the next call.
    void failQueuedLocked(std::string_view note)
    {
        for (const QueuedPath& queued : m_Queue)
        {
            if (const auto found = m_Paths.find(queued.key); found != m_Paths.end())
            {
                m_Faults.makingEndAnswer(); // a test's may throw, as the note's copy can out of memory
                found->second.result = SignatureCheck{.signature = ImageSignature::Unknown, .note = std::string(note), .signer = {}};
                markAnsweredLocked(found->second);
            }
        }
        m_Queue.clear();
        m_Idle.notify_all();
    }

    /// Whether the queued process @p state is for has left the probe's list (under m_Mutex, #4059): no request() or
    /// find() asked for it through the whole sample after its last ask, as a turn expires (#3403). A path asked for
    /// without a process is never dropped this way.
    [[nodiscard]] bool unlistedLocked(const PathState& state, const std::optional<ImageProcess>& process) const noexcept
    {
        return process.has_value() && m_Sample > state.askedInSample + 1;
    }

    /// Whether @p process has exited (#4059), by SignatureFunctions::processExited, with no lock held: false without
    /// that call or a process, or when the call throws (the check then finds out for itself).
    [[nodiscard]] bool exited(const std::optional<ImageProcess>& process) const noexcept
    {
        if (!process.has_value() || m_Fns.processExited == nullptr)
        {
            return false;
        }
        try
        {
            return m_Fns.processExited(*process);
        }
        catch (...)
        {
            return false;
        }
    }

    /// Drops the queued entry @p key, taken off the queue for a process that has gone (under m_Mutex, #4059): no
    /// answer, and its table entry erased, so its room admits another and a process still asked for is requested
    /// again. One a failed worker has answered meanwhile keeps its answer.
    void dropGoneLocked(const std::string& key)
    {
        if (const auto found = m_Paths.find(key); found != m_Paths.end() && found->second.queued)
        {
            --m_QueuedCount;
            m_Paths.erase(found);
        }
        m_Checking = false;
        if (m_Queue.empty())
        {
            m_Idle.notify_all();
        }
    }

    /// @p state's check is done (under m_Mutex): it is no longer queued, and the count follows.
    void markAnsweredLocked(PathState& state)
    {
        if (state.queued)
        {
            state.queued = false;
            --m_QueuedCount;
        }
    }

    /// The Worker's job, on its thread: checks the queued paths in request order, pausing after each, until
    /// the queue is empty (the next path queued submits the next drain) or @p stop, the job's, is signalled
    /// (the destructor: what is still queued is dropped with the worker). A std::exception from a check is
    /// its answer; anything else thrown here ends the Worker Failed (workerEndedLocked() reports it).
    void drain(const std::stop_token& stop)
    {
        if (!m_Started)
        {
            m_Started = true;
            if (m_Options.onWorkerStart != nullptr)
            {
                m_Options.onWorkerStart();
            }
        }
        // What the bindings kept to read a file once for all its processes (#5241) lasts the drain: held while the
        // queue has work, dropped when it empties, the worker stops, or a check throws past this.
        struct ReleaseImageReads
        {
            void (*release)() noexcept;
            explicit ReleaseImageReads(void (*releaseFn)() noexcept) noexcept : release(releaseFn)
            {}
            ReleaseImageReads(const ReleaseImageReads&) = delete;
            ReleaseImageReads& operator=(const ReleaseImageReads&) = delete;
            ReleaseImageReads(ReleaseImageReads&&) = delete;
            ReleaseImageReads& operator=(ReleaseImageReads&&) = delete;
            ~ReleaseImageReads()
            {
                if (release != nullptr)
                {
                    release();
                }
            }
        };
        const ReleaseImageReads releaseImageReads{m_Fns.releaseImageReads};
        while (!stop.stop_requested())
        {
            QueuedPath queued;
            bool unlisted = false;
            {
                const std::scoped_lock lock(m_Mutex);
                if (m_Queue.empty())
                {
                    return;
                }
                queued = std::move(m_Queue.front());
                m_Queue.pop_front();
                m_Checking = true;
                const auto found = m_Paths.find(queued.key);
                unlisted = found != m_Paths.end() && unlistedLocked(found->second, queued.process);
                if (unlisted)
                {
                    dropGoneLocked(queued.key); // the probe no longer lists it (#4059): no syscall needed
                }
            }
            if (unlisted)
            {
                continue;
            }
            if (exited(queued.process))
            {
                // Exited (#4059): dropped with no binding, no check and no pause, so the next file isn't kept
                // waiting for it.
                const std::scoped_lock lock(m_Mutex);
                dropGoneLocked(queued.key);
                continue;
            }
            const std::string& key = queued.key;
            // The check and the publisher in the same pass (#3703), while the check holds the file (#4021),
            // at the worker's background priority, off the sampler. An unreadable publisher is none; it doesn't
            // change the check's answer. A bound check is cached by the bound file's own name, a path's by the path;
            // the stamp says which file either way.
            ImageCheck answer;
            try
            {
                answer = checkImage(m_Fns, &m_Cache, queued.path, pathKey(queued.path), queued.process);
            }
            catch (const std::exception& e)
            {
                // It may have got as far as WinVerifyTrust: paced as a check.
                answer = ImageCheck{
                    .check = {.signature = ImageSignature::Unknown, .note = e.what(), .signer = {}},
                    .publisher = {},
                    .verified = true,
                };
            }
            const bool verified = answer.verified;
            {
                const std::scoped_lock lock(m_Mutex);
                if (const auto found = m_Paths.find(key); found != m_Paths.end())
                {
                    found->second.publisher = std::move(answer.publisher);
                    found->second.publisherRead = true;
                    found->second.result = std::move(answer.check);
                    markAnsweredLocked(found->second);
                }
                m_Checking = false;
                if (m_Queue.empty())
                {
                    m_Idle.notify_all();
                }
            }
            if (m_Options.pause.count() > 0 && verified)
            {
                // A gentle pace; the stop (the job's own token, signalled by the destructor) ends it at once.
                std::unique_lock lock(m_Mutex);
                static_cast<void>(m_Pause.wait_for(lock, stop, m_Options.pause, [] { return false; }));
            }
        }
    }

    SignatureFunctions m_Fns;
    WorkerOptions m_Options;
    Faults m_Faults;        // Empty for the worker that ships (NoSignatureWorkerFaults); used under m_Mutex
    SignatureCache m_Cache; // The worker's thread stores into it; it has its own lock
    mutable std::mutex m_Mutex;
    std::condition_variable_any m_Pause; // The pause between files waits on it, for the job's stop only
    std::condition_variable m_Idle;
    // Guarded by m_Mutex
    std::deque<QueuedPath> m_Queue;                     // Paths to check, in request order, each at most once
    std::unordered_map<std::string, PathState> m_Paths; // By pathKey()
    std::size_t m_QueuedCount = 0;                      // m_Paths' entries with queued set (#3418)
    std::optional<Turn> m_Turn;                         // Set while a path turned away waits its turn (#3403)
    std::uint64_t m_Sample = 0;                         // beginSample() calls: the probe's samples
    bool m_Checking = false;                            // The worker holds a path it has taken off the queue
    std::optional<std::string> m_EndNote;               // Set once the Worker is seen ended: why (#3343)
    // The worker's thread's
    bool m_Started = false;       // onWorkerStart has been called
    Domain::DrainTrigger m_Drain; // Last: stopped and joined first, while the rest is alive (#3999)
};

/// The worker that ships: no faults.
using SignatureWorker = BasicSignatureWorker<>;

} // namespace Platform::WindowsSignature
