#pragma once

/// @file BrokerUser.h
/// @brief Whether the privileged broker serves the user the tests run as (Windows only). About 70 broker tests skip
/// where it doesn't, so a CI runner must be one where it does: BrokerPipeUserTest fails there otherwise (#4356).

#include "Platform/Windows/BrokerPipe.h"
#include "Platform/Windows/WindowsHandles.h"

#include <optional>
#include <string>

namespace TestSupport
{

/// Why the broker won't serve this test's own user, or nothing when it will. It serves only user
/// accounts (BrokerPipe::checkUserSid). Windows Sandbox's only user, the built-in WDAGUtilityAccount
/// (RID 504), isn't one, and the sandbox's folder rights aren't a standard install's either, so the
/// tests that need a pipe for this user, or those rights, skip there instead of failing (#2618).
[[nodiscard]] inline std::optional<std::string> brokerRefusesThisUser()
{
    Platform::Windows::UniqueHandle token;
    if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, token.put()) == FALSE)
    {
        return std::nullopt;
    }
    const auto sid = Platform::Windows::BrokerPipe::userSidOfToken(token.get());
    if (!sid.has_value())
    {
        return std::nullopt;
    }
    const auto checked = Platform::Windows::BrokerPipe::checkUserSid(*sid);
    if (checked.has_value())
    {
        return std::nullopt;
    }
    return checked.error();
}

} // namespace TestSupport
