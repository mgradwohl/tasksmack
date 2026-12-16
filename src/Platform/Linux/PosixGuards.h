#pragma once

// The one set of RAII owners for POSIX descriptors on Linux (#1183, #4414): a file descriptor and a DIR* stream, for
// the probes and App alike. Each used to carry its own copy (FdGuard twice, UniqueFd, DirGuard, DirectoryFd, OwnedFd).

#if defined(__linux__) && __has_include(<unistd.h>) && __has_include(<dirent.h>)

#include <utility>

#include <dirent.h>
#include <unistd.h>

namespace Platform::Posix
{

/// Owns a POSIX file descriptor and closes it on every path, including exception paths (e.g.
/// std::vector reserve/insert can throw on OOM). A negative descriptor -- a failed open() -- owns
/// nothing. Move-only: copying would let two guards close the same descriptor. [[nodiscard]], so a guard made and
/// dropped at once (`FdGuard(::open(...));`, which closes what it opened) doesn't compile.
class [[nodiscard]] FdGuard
{
  public:
    FdGuard() noexcept = default;
    explicit FdGuard(int fd) noexcept : m_Fd(fd)
    {}

    ~FdGuard() noexcept
    {
        reset();
    }

    FdGuard(const FdGuard&) = delete;
    FdGuard& operator=(const FdGuard&) = delete;

    FdGuard(FdGuard&& other) noexcept : m_Fd(std::exchange(other.m_Fd, -1))
    {}

    FdGuard& operator=(FdGuard&& other) noexcept
    {
        if (this != &other)
        {
            reset();
            m_Fd = std::exchange(other.m_Fd, -1);
        }
        return *this;
    }

    [[nodiscard]] int get() const noexcept
    {
        return m_Fd;
    }

    /// Whether it owns a descriptor.
    [[nodiscard]] bool valid() const noexcept
    {
        return m_Fd >= 0;
    }

    /// Gives up the descriptor without closing it: the caller owns it now (-1 when there was none).
    [[nodiscard]] int release() noexcept
    {
        return std::exchange(m_Fd, -1);
    }

  private:
    void reset() noexcept
    {
        if (m_Fd >= 0)
        {
            ::close(m_Fd);
        }
        m_Fd = -1;
    }

    int m_Fd = -1;
};

/// Owns a DIR* stream (opendir()/fdopendir()) and closedir()s it on every path. nullptr owns
/// nothing. Move-only and [[nodiscard]], like FdGuard.
class [[nodiscard]] DirGuard
{
  public:
    explicit DirGuard(DIR* dir) noexcept : m_Dir(dir)
    {}

    ~DirGuard() noexcept
    {
        reset();
    }

    DirGuard(const DirGuard&) = delete;
    DirGuard& operator=(const DirGuard&) = delete;

    DirGuard(DirGuard&& other) noexcept : m_Dir(std::exchange(other.m_Dir, nullptr))
    {}

    DirGuard& operator=(DirGuard&& other) noexcept
    {
        if (this != &other)
        {
            reset();
            m_Dir = std::exchange(other.m_Dir, nullptr);
        }
        return *this;
    }

    [[nodiscard]] DIR* get() const noexcept
    {
        return m_Dir;
    }

  private:
    void reset() noexcept
    {
        if (m_Dir != nullptr)
        {
            ::closedir(m_Dir);
        }
        m_Dir = nullptr;
    }

    DIR* m_Dir;
};

} // namespace Platform::Posix

#endif
