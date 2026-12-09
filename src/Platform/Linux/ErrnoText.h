#pragma once

// errno as text (#4403): std::generic_category()'s message, which needs no buffer and is safe on any thread, unlike
// std::strerror. glibc's message is strerror's text.

#include <string>
#include <system_error>

namespace Platform::Posix
{

/// The text for errno value @p error (positive: pass -result for an sd-bus or libbpf return).
[[nodiscard]] inline std::string errnoText(int error)
{
    return std::generic_category().message(error);
}

} // namespace Platform::Posix
