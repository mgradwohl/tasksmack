#pragma once

// The Linux Operating system section's file-based facts (#1512), read under an injected root ("/"
// in the app, a fixture tree in tests): /etc/os-release, /proc/1/comm, btime from /proc/stat, the
// /etc/localtime link, and container/VM hints (/.dockerenv, /run/.containerenv, the DMI vendor).
// Only standard-library file access, so the parsing and the fixture tests build and run everywhere.

#include "Platform/ISystemInfoProbe.h"
#include "Platform/SmbiosParser.h"

#include <charconv>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <ios>
#include <iterator>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

namespace Platform::LinuxOsInfo
{

/// The os-release fields the section shows.
struct OsRelease
{
    std::string prettyName; ///< PRETTY_NAME, else NAME
    std::string versionId;  ///< VERSION_ID
};

/// An os-release value without its quotes and with its backslash escapes undone (os-release(5)).
[[nodiscard]] inline std::string unquoteOsReleaseValue(std::string_view value)
{
    if (value.size() >= 2 && (value.front() == '"' || value.front() == '\'') && value.back() == value.front())
    {
        value = value.substr(1, value.size() - 2);
    }
    std::string out;
    out.reserve(value.size());
    // A backslash escapes the character after it; a trailing one is kept as written.
    std::size_t i = 0;
    while (i < value.size())
    {
        const bool escape = value[i] == '\\' && i + 1 < value.size();
        const std::size_t next = escape ? i + 1 : i;
        out.push_back(value[next]);
        i = next + 1;
    }
    return out;
}

/// PRETTY_NAME (else NAME) and VERSION_ID from os-release text; comments and blank lines skipped.
[[nodiscard]] inline OsRelease parseOsRelease(std::string_view text)
{
    OsRelease release;
    std::string name;
    while (!text.empty())
    {
        const std::size_t end = text.find('\n');
        std::string_view line = text.substr(0, end);
        text = end == std::string_view::npos ? std::string_view{} : text.substr(end + 1);
        if (!line.empty() && line.back() == '\r')
        {
            line.remove_suffix(1);
        }
        const std::size_t equals = line.find('=');
        if (line.starts_with('#') || equals == std::string_view::npos)
        {
            continue;
        }
        const std::string_view key = line.substr(0, equals);
        const std::string value = unquoteOsReleaseValue(line.substr(equals + 1));
        if (key == "PRETTY_NAME")
        {
            release.prettyName = value;
        }
        else if (key == "NAME")
        {
            name = value;
        }
        else if (key == "VERSION_ID")
        {
            release.versionId = value;
        }
    }
    if (release.prettyName.empty())
    {
        release.prettyName = std::move(name);
    }
    return release;
}

/// The zone name from where /etc/localtime points ("../usr/share/zoneinfo/Europe/Berlin" ->
/// "Europe/Berlin"); empty when the target isn't under a zoneinfo directory.
[[nodiscard]] inline std::string timeZoneFromLocaltimeTarget(std::string_view target)
{
    constexpr std::string_view ZONEINFO = "zoneinfo/";
    const std::size_t at = target.rfind(ZONEINFO);
    if (at == std::string_view::npos)
    {
        return {};
    }
    std::string_view zone = target.substr(at + ZONEINFO.size());
    // zoneinfo/posix/... and zoneinfo/right/... hold the same zones with other leap-second rules.
    for (const std::string_view prefix : {std::string_view{"posix/"}, std::string_view{"right/"}})
    {
        if (zone.starts_with(prefix))
        {
            zone.remove_prefix(prefix.size());
        }
    }
    return std::string(zone);
}

/// The session's locale as setlocale(LC_ALL, "") would pick it for messages: LC_ALL, else LC_MESSAGES,
/// else LANG, else "C", glibc's order (#4338). Null or empty variables are skipped.
[[nodiscard]] inline std::string chooseLocale(const char* lcAll, const char* lcMessages, const char* lang)
{
    for (const char* value : {lcAll, lcMessages, lang})
    {
        if (value != nullptr && *value != '\0')
        {
            return value;
        }
    }
    return "C";
}

/// btime (boot time, Unix seconds) from /proc/stat text; 0 when absent.
[[nodiscard]] inline std::uint64_t parseBootTime(std::string_view procStat) noexcept
{
    constexpr std::string_view KEY = "\nbtime ";
    const std::size_t at = procStat.find(KEY);
    if (at == std::string_view::npos)
    {
        return 0;
    }
    const char* first = procStat.data() + at + KEY.size();
    std::uint64_t value = 0;
    static_cast<void>(std::from_chars(first, procStat.data() + procStat.size(), value)); // 0 when unparsable
    return value;
}

/// The whole of a small file, or empty when it can't be read.
[[nodiscard]] inline std::string readFile(const std::filesystem::path& path)
{
    std::ifstream in(path, std::ios::binary);
    return in ? std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()) : std::string{};
}

/// A one-line file without its trailing newline and spaces.
[[nodiscard]] inline std::string readLine(const std::filesystem::path& path)
{
    std::string text = readFile(path);
    while (!text.empty() && (text.back() == '\n' || text.back() == '\r' || text.back() == ' '))
    {
        text.pop_back();
    }
    return text;
}

/// A sysfs hex id ("0x8086", "046d", "0x030000"); 0 when unparsable.
[[nodiscard]] inline std::uint32_t hexValue(std::string_view text) noexcept
{
    while (!text.empty() && (text.front() == ' ' || text.front() == '\t'))
    {
        text.remove_prefix(1);
    }
    if (text.starts_with("0x") || text.starts_with("0X"))
    {
        text.remove_prefix(2);
    }
    std::uint32_t value = 0;
    static_cast<void>(std::from_chars(text.data(), text.data() + text.size(), value, 16)); // stops at the newline
    return value;
}

/// The first of /usr/share/hwdata, /usr/share/misc and /usr/share that has @p fileName ("pci.ids");
/// empty when none does.
[[nodiscard]] inline std::string readIdsFile(const std::filesystem::path& root, std::string_view fileName)
{
    for (const char* dir : {"usr/share/hwdata", "usr/share/misc", "usr/share"})
    {
        std::string text = readFile(root / dir / fileName);
        if (!text.empty())
        {
            return text;
        }
    }
    return {};
}

/// The hypervisor hint, all unprivileged: the DMI system vendor and product names known hypervisors
/// set, then WSL's kernel release (WSL 2 is a Hyper-V VM without DMI, #2004), then the CPU's hypervisor
/// flag (a VM of no hypervisor named above). Empty when none is detected. WSL 1, which is not a VM, is
/// named here too, as its own label.
[[nodiscard]] inline std::string hypervisorHint(const std::filesystem::path& root)
{
    const std::string dmi = readLine(root / "sys/class/dmi/id/sys_vendor") + " " + readLine(root / "sys/class/dmi/id/product_name");
    if (const std::string_view vendor = Smbios::virtualMachineVendor(dmi); !vendor.empty())
    {
        return std::string("Virtual machine (").append(vendor).append(")");
    }
    // WSL's kernels name themselves: "...-microsoft-standard-WSL2" (WSL 2, a VM), "...-Microsoft" (WSL 1,
    // a translation layer, not a VM).
    if (const std::string release = readLine(root / "proc/sys/kernel/osrelease");
        release.contains("microsoft") || release.contains("Microsoft"))
    {
        return release.contains("WSL2") ? "Virtual machine (WSL 2)" : "Windows Subsystem for Linux (WSL 1)";
    }
    // The flag every hypervisor sets in the guest's CPUID: a VM, though not one named above.
    std::ifstream cpuinfo(root / "proc/cpuinfo");
    for (std::string line; std::getline(cpuinfo, line);)
    {
        if (line.starts_with("flags"))
        {
            if (line.contains(" hypervisor"))
            {
                return "Virtual machine";
            }
            break; // Every CPU lists the same flags
        }
    }
    return {};
}

/// Whether hypervisorHint() found a virtual machine (CPU Details' Hypervisor row, #2592): true for any
/// "Virtual machine" label, false when it found nothing, nullopt for WSL 1 -- a translation layer on
/// Windows, whose Linux side cannot tell whether Windows itself runs under Hyper-V.
[[nodiscard]] inline std::optional<bool> runsUnderHypervisor(const std::filesystem::path& root)
{
    const std::string hint = hypervisorHint(root);
    if (hint.empty())
    {
        return false;
    }
    if (hint.starts_with("Virtual machine"))
    {
        return true;
    }
    return std::nullopt;
}

/// A container or VM hint, all unprivileged: Podman's /run/.containerenv, Docker's /.dockerenv, then
/// hypervisorHint(). "None detected" otherwise.
[[nodiscard]] inline std::string virtualizationHint(const std::filesystem::path& root)
{
    std::error_code ec;
    if (std::filesystem::exists(root / "run/.containerenv", ec))
    {
        return "Container (Podman)";
    }
    if (std::filesystem::exists(root / ".dockerenv", ec))
    {
        return "Container (Docker)";
    }
    if (std::string hint = hypervisorHint(root); !hint.empty())
    {
        return hint;
    }
    return "None detected";
}

/// The file-based facts under @p root into @p info: distro, init, boot time, time zone, virtualization.
inline void readFileFacts(const std::filesystem::path& root, OsInfo& info)
{
    std::string osRelease = readFile(root / "etc/os-release");
    if (osRelease.empty())
    {
        osRelease = readFile(root / "usr/lib/os-release"); // os-release(5)'s fallback
    }
    const OsRelease release = parseOsRelease(osRelease);
    info.name = release.prettyName;
    info.version = release.versionId;
    info.initSystem = readLine(root / "proc/1/comm");
    info.bootUnixSeconds = parseBootTime(readFile(root / "proc/stat"));

    std::error_code ec;
    const std::filesystem::path target = std::filesystem::read_symlink(root / "etc/localtime", ec);
    info.timeZone = ec ? std::string{} : timeZoneFromLocaltimeTarget(target.generic_string());
    if (info.timeZone.empty())
    {
        info.timeZone = readLine(root / "etc/timezone"); // Debian's copy when localtime isn't a link
    }
    info.virtualization = virtualizationHint(root);
}

} // namespace Platform::LinuxOsInfo
