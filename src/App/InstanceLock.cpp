#include "InstanceLock.h"

#include <chrono>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <system_error>
#include <thread>

#ifdef _WIN32
// clang-format off
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
// clang-format on

#include "Core/ErrorCodeText.h" // Windows only: Linux reports errno text, not error_code text (#4308)
#include "Platform/IHandedOverFolder.h"
#include "Platform/Windows/WinString.h"

#include <utility>
#else
#include "App/NewFileOwner.h"
#include "Core/ConfigDirOverride.h"
#include "Platform/IHandedOverFolder.h"
#include "Platform/Linux/PosixGuards.h"

#include <cerrno>
#include <cstdint>
#include <optional>
#include <utility>

#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#endif

namespace App
{

InstanceLock::InstanceLock(const std::filesystem::path& lockPath, const Testing& testing)
{
#ifndef _WIN32
    // The lock's folder, opened and made by descriptor (#4152, #4156): run as root for a user, never through a link of
    // theirs, and what's made, given to them (#2437), as UserConfig::save() and Open Themes Folder make theirs.
    const uid_t effectiveUid = testing.effectiveUid.has_value() ? static_cast<uid_t>(*testing.effectiveUid) : ::geteuid();
    auto folder = NewFileOwner::openDirectoryForUser(lockPath.has_parent_path() ? lockPath.parent_path() : std::filesystem::path("."),
                                                     Core::ConfigDirOverride::handedOver(),
                                                     effectiveUid,
                                                     testing.failChown);
    if (!folder.has_value())
    {
        m_Error = std::move(folder.error());
        return;
    }
    std::string handOverError = std::move(folder->handOverError);
    // The lock file's owner: the folder's, when root and the folder isn't root's (ownerForNewFiles()'s rule).
    std::optional<NewFileOwner::FileOwner> owner;
    if (struct stat dirInfo = {}; effectiveUid == 0 && ::fstat(folder->fd.get(), &dirInfo) == 0 && dirInfo.st_uid != 0)
    {
        owner = NewFileOwner::FileOwner{.uid = dirInfo.st_uid, .gid = dirInfo.st_gid};
    }
#else
    (void) testing;
    std::error_code ec;
    if (lockPath.has_parent_path())
    {
        std::filesystem::create_directories(lockPath.parent_path(), ec);
        if (ec)
        {
            m_Error = Core::errorCodeText(ec);
            return;
        }
    }
#endif

#ifdef _WIN32
    // Read and write shared, so a backup tool or indexer opening the file can't make TaskSmack think it is
    // already running; the byte-range lock below is what excludes a second instance. Delete isn't shared: a lock
    // file deleted while held would let a second instance make a new one and run beside this one (#4756). The
    // handle isn't inheritable, so a process TaskSmack starts doesn't keep the lock after it exits.
    HANDLE handle = ::CreateFileW(lockPath.c_str(),
                                  GENERIC_READ | GENERIC_WRITE,
                                  FILE_SHARE_READ | FILE_SHARE_WRITE,
                                  nullptr,
                                  OPEN_ALWAYS,
                                  // A link planted where the lock goes is opened itself, never followed: an elevated
                                  // TaskSmack with a handed-over config folder (#2728) must create nothing elsewhere.
                                  FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT,
                                  nullptr);
    if (handle == INVALID_HANDLE_VALUE)
    {
        m_Error = Platform::WinString::win32ErrorText(::GetLastError());
        return;
    }
    lock(handle);
#else
    // The folder's lock first (#4756), so a lock file deleted or swapped for something else while another instance runs
    // can't read as merely unavailable here and let this one start beside it.
    if (!lockFolder(folder->fd.get()))
    {
        return;
    }
    // O_CLOEXEC: a program TaskSmack starts (a file manager, say) mustn't inherit the descriptor
    // and so hold the lock after TaskSmack exits. O_NOFOLLOW: never lock, or create, a link's target. Relative to the
    // folder opened above, never by its path again (#4156).
    // POSIX openat() is variadic
    Platform::Posix::FdGuard fd(
        ::openat(folder->fd.get(), lockPath.filename().c_str(), O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, S_IRUSR | S_IWUSR));
    if (!fd.valid())
    {
        m_Error = std::system_category().message(errno);
        return;
    }
    // Only a plain file with no other name: a hard link to another file (where fs.protected_hardlinks is off) planted as
    // the lock would otherwise be locked, and handed to the user below (the #4166 review).
    struct stat lockInfo = {};
    if (::fstat(fd.get(), &lockInfo) != 0 || !S_ISREG(lockInfo.st_mode) || lockInfo.st_nlink != 1)
    {
        m_Error = lockPath.string() + " isn't a plain file of its own (another name links to it); not using it as the lock";
        return;
    }
    // Root hands the user only a lock file of root's, as LinuxHeldFolder::openLockFile() does (#4805): another account's
    // file renamed in here is neither locked nor handed over.
    if (owner.has_value() && lockInfo.st_uid != 0 && lockInfo.st_uid != owner->uid)
    {
        m_Error = lockPath.string() + " belongs to another account (uid " + std::to_string(lockInfo.st_uid) + "); not using it as the lock";
        return;
    }
    // lockFd() owns it from here: it keeps it as m_Fd, or closes it.
    if (!lockFd(std::move(fd)))
    {
        return;
    }
    const int held = m_Fd.get();
    // The lock file too, whether this run made it or an older one left it root's: the user's next run
    // opens it read-write (#2437).
    if (owner.has_value() && (testing.failChown || ::fchown(held, owner->uid, owner->gid) != 0) && handOverError.empty())
    {
        handOverError =
            "couldn't give " + lockPath.string() + " to its user: " + std::system_category().message(testing.failChown ? EPERM : errno);
    }
    if (!handOverError.empty())
    {
        m_HandOverWarning = std::move(handOverError);
    }
#endif
}

#ifndef _WIN32
bool InstanceLock::lockFolder(int folderFd)
{
    if (folderFd < 0)
    {
        return true;
    }
    // A descriptor of its own: flock() belongs to the open file description, and the caller's may be O_PATH, which
    // can't be locked.
    Platform::Posix::FdGuard fd(::openat(folderFd, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC));
    if (!fd.valid())
    {
        return true;
    }
    int result = ::flock(fd.get(), LOCK_EX | LOCK_NB);
    while (result != 0 && errno == EINTR)
    {
        result = ::flock(fd.get(), LOCK_EX | LOCK_NB);
    }
    if (result != 0)
    {
        if (errno == EWOULDBLOCK)
        {
            m_Status = Status::HeldByAnotherInstance;
            return false;
        }
        return true;
    }
    m_FolderFd = std::move(fd);
    return true;
}

bool InstanceLock::lockFd(Platform::Posix::FdGuard fd)
{
    int result = ::flock(fd.get(), LOCK_EX | LOCK_NB);
    while (result != 0 && errno == EINTR)
    {
        result = ::flock(fd.get(), LOCK_EX | LOCK_NB);
    }
    if (result != 0)
    {
        const int lockError = errno;
        fd = Platform::Posix::FdGuard(-1); // closed now, before the folder's is let go
        // Not this instance's after all: the folder goes too, or a rejected launch waiting on its "already running" box
        // would hold it after an older TaskSmack (which locks only the file) exits.
        m_FolderFd = Platform::Posix::FdGuard(-1);
        if (lockError == EWOULDBLOCK)
        {
            m_Status = Status::HeldByAnotherInstance;
        }
        else
        {
            m_Error = std::system_category().message(lockError);
        }
        return false;
    }
    m_Fd = std::move(fd);
    m_Status = Status::Acquired;
    return true;
}

InstanceLock::InstanceLock(const Platform::IHandedOverFolder& folder, const std::filesystem::path& name)
{
    // The folder is there (it was held at startup): nothing is created on the way to it, only the file itself, which the
    // folder gives to its user and checks is a plain file of its own (LinuxHeldFolder::openLockFile(), #4167).
    // The folder's lock first (#4756), as the path constructor takes it.
    if (const std::optional<int> folderFd = folder.posixFolderFd(); folderFd.has_value() && !lockFolder(*folderFd))
    {
        return;
    }
    auto handle = folder.openLockFile(name);
    if (!handle.has_value())
    {
        m_Error = std::move(handle.error());
        return;
    }
    // The handle is the descriptor, as a void* (IHandedOverFolder's handle type), owned from here.
    static_cast<void>(lockFd(Platform::Posix::FdGuard(static_cast<int>(reinterpret_cast<std::intptr_t>(*handle)))));
}
#endif

#ifdef _WIN32
InstanceLock::InstanceLock(const Platform::IHandedOverFolder& folder, const std::filesystem::path& name)
{
    // The folder is there (it was held at startup): nothing is created on the way to it, only the file itself.
    auto handle = folder.openLockFile(name);
    if (!handle.has_value())
    {
        m_Error = std::move(handle.error());
        return;
    }
    lock(*handle);
}

void InstanceLock::lock(void* handle)
{
    OVERLAPPED overlapped{};
    if (::LockFileEx(static_cast<HANDLE>(handle), LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, 1, 0, &overlapped) == 0)
    {
        const DWORD lastError = ::GetLastError();
        ::CloseHandle(static_cast<HANDLE>(handle));
        if (lastError == ERROR_LOCK_VIOLATION)
        {
            m_Status = Status::HeldByAnotherInstance;
        }
        else
        {
            m_Error = Platform::WinString::win32ErrorText(lastError);
        }
        return;
    }
    m_Handle = handle;
    m_Status = Status::Acquired;
}
#endif

InstanceLock::~InstanceLock()
{
#ifdef _WIN32
    if (m_Handle != nullptr)
    {
        ::CloseHandle(static_cast<HANDLE>(m_Handle)); // releases the lock
    }
#endif
    // On Linux the guards close the lock file's descriptor, then the folder's, each releasing its lock (#5233).
}

namespace
{

/// Takes a lock with @p take; while another process holds it, tries again every @p retryEvery until @p patience
/// has passed, telling @p progress how long it has tried about every progress.every (#3781).
template<typename Take>
[[nodiscard]] std::unique_ptr<InstanceLock>
retryLock(const Take& take, std::chrono::milliseconds patience, std::chrono::milliseconds retryEvery, const LockWaitProgress& progress)
{
    const auto started = std::chrono::steady_clock::now();
    const auto deadline = started + patience;
    const bool reports = progress.report && progress.every > std::chrono::milliseconds{0};
    auto nextReport = started + progress.every;
    auto lock = take();
    auto now = std::chrono::steady_clock::now();
    while (lock->status() == InstanceLock::Status::HeldByAnotherInstance && now < deadline)
    {
        std::this_thread::sleep_for(retryEvery);
        lock.reset(); // this one's file handle first, so the next try opens it afresh
        lock = take();
        now = std::chrono::steady_clock::now();
        if (reports && now >= nextReport && now < deadline && lock->status() == InstanceLock::Status::HeldByAnotherInstance)
        {
            progress.report(std::chrono::duration_cast<std::chrono::milliseconds>(now - started));
            nextReport = now + progress.every;
        }
    }
    return lock;
}

} // namespace

std::unique_ptr<InstanceLock> acquireInstanceLock(const std::filesystem::path& lockPath,
                                                  std::chrono::milliseconds patience,
                                                  std::chrono::milliseconds retryEvery,
                                                  const LockWaitProgress& progress)
{
    return retryLock([&lockPath] { return std::make_unique<InstanceLock>(lockPath); }, patience, retryEvery, progress);
}

std::unique_ptr<InstanceLock> acquireInstanceLock(const Platform::IHandedOverFolder& folder,
                                                  const std::filesystem::path& name,
                                                  std::chrono::milliseconds patience,
                                                  std::chrono::milliseconds retryEvery,
                                                  const LockWaitProgress& progress)
{
    return retryLock([&folder, &name] { return std::make_unique<InstanceLock>(folder, name); }, patience, retryEvery, progress);
}
} // namespace App
