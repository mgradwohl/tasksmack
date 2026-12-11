#pragma once

// Clang's thread-safety analysis (#4346): annotations that let -Wthread-safety prove, at compile time, that a member is
// touched only with its mutex held and that a function is called with the locks it says it needs.
//
// They expand to clang's attributes only with libc++, whose std::mutex and std::shared_mutex are capabilities and whose
// std::lock_guard and std::scoped_lock are scoped ones. The MSVC STL's mutex isn't a capability, so on Windows they
// expand to nothing and the check runs on the Linux builds, which compile every shared Domain, Core and App source.
//
// libc++'s std::unique_lock and std::shared_lock aren't annotated, so a read under one isn't seen as locked. Code that
// needs a unique_lock (a condition_variable wait) takes a Domain::UniqueLock instead, and a shared read takes a
// Domain::SharedLock, both below; an exclusive lock is a std::scoped_lock. Where the analysis can't
// follow at all, the function is marked TS_NO_ANALYSIS with the reason beside it.

#include <version> // _LIBCPP_VERSION

// NOLINTBEGIN(cppcoreguidelines-macro-usage) - attributes can only be spelled through macros, and are empty off libc++
#if defined(__clang__) && defined(_LIBCPP_VERSION)
#define TS_ATTRIBUTE(x) __attribute__((x))
#else
#define TS_ATTRIBUTE(x)
#endif

/// The member is read only with @p x held, shared or exclusive, and written only with it held exclusively.
#define TS_GUARDED_BY(x) TS_ATTRIBUTE(guarded_by(x))
/// What the pointer member points to is guarded by @p x (the pointer itself isn't).
#define TS_PT_GUARDED_BY(x) TS_ATTRIBUTE(pt_guarded_by(x))
/// The function is called with every listed mutex held exclusively.
#define TS_REQUIRES(...) TS_ATTRIBUTE(requires_capability(__VA_ARGS__))
/// The function is called with every listed mutex held, shared or exclusive.
#define TS_REQUIRES_SHARED(...) TS_ATTRIBUTE(requires_shared_capability(__VA_ARGS__))
/// The function is called without the listed mutexes held (it takes them itself).
#define TS_EXCLUDES(...) TS_ATTRIBUTE(locks_excluded(__VA_ARGS__))
/// This mutex is always taken before the listed ones, never while one of them is held. Documentation for now: clang
/// checks the order only under -Wthread-safety-beta, which the build doesn't enable. TS_EXCLUDES on the functions that
/// take a lock is what the analysis does check, so a helper that holds one can't call them.
#define TS_ACQUIRED_BEFORE(...) TS_ATTRIBUTE(acquired_before(__VA_ARGS__))
/// This mutex is always taken after the listed ones (documentation for now, as TS_ACQUIRED_BEFORE).
#define TS_ACQUIRED_AFTER(...) TS_ATTRIBUTE(acquired_after(__VA_ARGS__))
/// The function isn't checked; every use says why beside it.
#define TS_NO_ANALYSIS TS_ATTRIBUTE(no_thread_safety_analysis)

/// A scoped lock type: constructing one takes the capability, destroying it releases it.
#define TS_SCOPED_CAPABILITY TS_ATTRIBUTE(scoped_lockable)
/// The function takes the listed mutexes (exclusively) and returns with them held.
#define TS_ACQUIRE(...) TS_ATTRIBUTE(acquire_capability(__VA_ARGS__))
/// The function takes the listed mutexes shared and returns with them held.
#define TS_ACQUIRE_SHARED(...) TS_ATTRIBUTE(acquire_shared_capability(__VA_ARGS__))
/// The function releases the mutexes it holds.
#define TS_RELEASE(...) TS_ATTRIBUTE(release_capability(__VA_ARGS__))
/// The function releases the mutexes it holds, shared or exclusive (a scoped lock's destructor).
#define TS_RELEASE_GENERIC(...) TS_ATTRIBUTE(release_generic_capability(__VA_ARGS__))
// NOLINTEND(cppcoreguidelines-macro-usage)

#include <mutex>
#include <shared_mutex>

namespace Domain
{

/// std::unique_lock as the analysis sees it: libc++ doesn't annotate std::unique_lock, so a member read under one looks
/// unlocked. For a condition_variable wait, pass lock() to it, and give the predicate TS_REQUIRES(mutex): the wait runs
/// it with the mutex held.
template<typename Mutex> class TS_SCOPED_CAPABILITY UniqueLock
{
  public:
    explicit UniqueLock(Mutex& mutex) TS_ACQUIRE(mutex) : m_Lock(mutex)
    {}
    ~UniqueLock() TS_RELEASE() = default;

    UniqueLock(const UniqueLock&) = delete;
    UniqueLock& operator=(const UniqueLock&) = delete;
    UniqueLock(UniqueLock&&) = delete;
    UniqueLock& operator=(UniqueLock&&) = delete;

    /// The lock, for a condition_variable's wait.
    [[nodiscard]] std::unique_lock<Mutex>& lock() noexcept
    {
        return m_Lock;
    }

  private:
    std::unique_lock<Mutex> m_Lock;
};

/// std::shared_lock as the analysis sees it (#4346): libc++ doesn't annotate std::shared_lock, so a member read under
/// one looks unlocked. Takes @p mutex shared for its scope.
template<typename Mutex> class TS_SCOPED_CAPABILITY SharedLock
{
  public:
    explicit SharedLock(Mutex& mutex) TS_ACQUIRE_SHARED(mutex) : m_Lock(mutex)
    {}
    ~SharedLock() TS_RELEASE_GENERIC() = default;

    SharedLock(const SharedLock&) = delete;
    SharedLock& operator=(const SharedLock&) = delete;
    SharedLock(SharedLock&&) = delete;
    SharedLock& operator=(SharedLock&&) = delete;

  private:
    std::shared_lock<Mutex> m_Lock;
};

} // namespace Domain
