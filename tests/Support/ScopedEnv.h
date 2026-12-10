#pragma once

// The tests' environment-variable guard (#4361): it sets or unsets a variable for its scope and puts back
// what was there, the earlier value or its absence, however the scope ends. A fatal ASSERT returns from the test
// body, so a restore written at the end of it never ran, and a later test that read HOME or XDG_SESSION_ID saw the
// changed value. Three files kept a private copy of this; they share this one now. (A change meant to last for the
// whole run, such as HeadlessVideoDriverTestUtils.h's SDL_VIDEODRIVER, isn't scoped and doesn't use it.)
//
// Linux sets a variable to an empty value; Windows' _putenv_s() can't, and removes it instead.
//
// The environment is process-wide and setenv() isn't thread-safe: use it on the test's own thread, before anything
// that reads the variable on another thread starts.

#include <cstdlib>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include <stdlib.h> // NOLINT(modernize-deprecated-headers) - POSIX setenv()/unsetenv(), which <cstdlib> doesn't declare

namespace TestSupport
{

class ScopedEnv
{
  public:
    /// Sets `name` to `value` for the scope; a null pointer unsets it, so a getenv() result can be passed as it is.
    ScopedEnv(std::string name, const char* value)
        : ScopedEnv(std::move(name), value != nullptr ? std::optional<std::string_view>(value) : std::nullopt)
    {}

    /// Sets `name` to `value` for the scope; std::nullopt unsets it.
    ScopedEnv(std::string name, std::optional<std::string_view> value) : m_Name(std::move(name))
    {
        if (const char* const before = std::getenv(m_Name.c_str()); before != nullptr) // NOLINT(concurrency-mt-unsafe) - test thread
        {
            m_Before = before;
        }
        m_Applied = apply(value);
    }

    ~ScopedEnv()
    {
        // The saved value is already a C string: putting it back allocates nothing, so it can't throw.
        static_cast<void>(applyRaw(m_Before.has_value() ? m_Before->c_str() : nullptr));
    }

    ScopedEnv(const ScopedEnv&) = delete;
    ScopedEnv& operator=(const ScopedEnv&) = delete;
    ScopedEnv(ScopedEnv&&) = delete;
    ScopedEnv& operator=(ScopedEnv&&) = delete;

    /// Whether the constructor's setenv() or unsetenv() succeeded, for a test that asserts it.
    [[nodiscard]] bool applied() const noexcept
    {
        return m_Applied;
    }

    /// Changes the variable again within the scope; the destructor still puts back the value from before it.
    [[nodiscard]] bool set(std::optional<std::string_view> value) const
    {
        return apply(value);
    }

  private:
    [[nodiscard]] bool apply(std::optional<std::string_view> value) const
    {
        if (!value.has_value())
        {
            return applyRaw(nullptr);
        }
        const std::string terminated(*value); // setenv() needs the terminating NUL a string_view needn't have
        return applyRaw(terminated.c_str());
    }

    /// Sets the variable to `value`, or unsets it for nullptr.
    [[nodiscard]] bool applyRaw(const char* value) const noexcept
    {
#if defined(_WIN32)
        // An empty value removes the variable on Windows, as unsetenv() does on Linux.
        return ::_putenv_s(m_Name.c_str(), value != nullptr ? value : "") == 0;
#else
        if (value == nullptr)
        {
            return ::unsetenv(m_Name.c_str()) == 0; // NOLINT(concurrency-mt-unsafe) - test thread
        }
        return ::setenv(m_Name.c_str(), value, 1) == 0; // NOLINT(concurrency-mt-unsafe) - test thread
#endif
    }

    std::string m_Name;
    std::optional<std::string> m_Before; // the value before, or nothing when it wasn't set
    bool m_Applied = false;
};

} // namespace TestSupport
