/// @file test_WindowsSystemInfoLiveReaders.cpp
/// @brief The real function tables behind the Security (#1514), Sensors (#1522), Recent crashes (#1524) and
/// Boot performance (#1525) sections (#1395). test_WindowsSystemInfoReaders.cpp and test_CrashesInfo.cpp drive
/// the parsers through fakes; these call the Win32 readers themselves, given inputs that must fail (a malformed
/// query, an information class that doesn't exist) and inputs any Windows machine can answer, and check each
/// answer is one the parsers expect: an error code they handle, or a well-formed result.

#include "Platform/ISystemInfoProbe.h"
#include "Platform/Windows/WindowsBootPerformance.h"
#include "Platform/Windows/WindowsCrashEvents.h"
#include "Platform/Windows/WindowsPlatformSecurity.h"
#include "Platform/Windows/WindowsSystemInfoProbe.h"
#include "Platform/Windows/WindowsThermalZones.h"

#include <gtest/gtest.h>

// clang-format off
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
// clang-format on

#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <string>
#include <vector>

namespace Platform
{
namespace
{

// An XPath that no event can match: one event has one id.
constexpr const char* NO_EVENT_XPATH = "*[System[EventID=1 and EventID=2]]";
// Not an XPath at all.
constexpr const char* MALFORMED_XPATH = "*[System[";

// ========== Event Log readers ==========

TEST(WindowsCrashEventsLiveTest, MalformedQueryFailsWithItsError)
{
    const WindowsCrashEvents::Functions fns = WindowsCrashEvents::systemFunctions();
    std::uint32_t error = 0;
    void* query = fns.openQuery(MALFORMED_XPATH, error);
    EXPECT_EQ(query, nullptr);
    EXPECT_NE(error, 0U);
    if (query != nullptr)
    {
        fns.closeQuery(query);
    }
}

TEST(WindowsCrashEventsLiveTest, QueryThatMatchesNothingEndsAtOnce)
{
    const WindowsCrashEvents::Functions fns = WindowsCrashEvents::systemFunctions();
    std::uint32_t error = 0;
    void* query = fns.openQuery(NO_EVENT_XPATH, error);
    ASSERT_NE(query, nullptr) << "the Application log is always there and readable; error " << error;
    std::string xml = "untouched";
    const std::expected<bool, std::uint32_t> next = fns.nextEventXml(query, xml);
    ASSERT_TRUE(next.has_value()) << "the end of the log is no failure (#4375); error " << next.error_or(0);
    EXPECT_FALSE(*next);
    EXPECT_EQ(xml, "untouched") << "nothing is rendered when there is no event";
    fns.closeQuery(query);
}

TEST(WindowsCrashEventsLiveTest, NewestApplicationEventRendersAsXml)
{
    const WindowsCrashEvents::Functions fns = WindowsCrashEvents::systemFunctions();
    std::uint32_t error = 0;
    void* query = fns.openQuery("*", error);
    ASSERT_NE(query, nullptr) << "error " << error;
    std::string xml;
    if (fns.nextEventXml(query, xml).value_or(false))
    {
        EXPECT_TRUE(xml.starts_with("<Event")) << xml.substr(0, 80);
        EXPECT_NE(xml.find("<System>"), std::string::npos);
    }
    fns.closeQuery(query);
}

TEST(WindowsCrashEventsLiveTest, ReadsTheRealLog)
{
    CrashesInfo info;
    WindowsCrashEvents::readCrashes(info, WindowsCrashEvents::systemFunctions());
    EXPECT_TRUE(info.available);
    EXPECT_EQ(info.family, OsFamily::Windows);
    EXPECT_TRUE(info.listed) << info.unavailableReason;
    EXPECT_LE(info.events.size(), CRASH_LIST_MAX);
}

// The Diagnostics-Performance log may be missing (Server Core) or need more permission than the test has; a
// read that fails says which, with a code readBootPerformance() turns into its reason.
[[nodiscard]] bool isExpectedBootLogError(std::uint32_t error)
{
    return error == ERROR_NO_MORE_ITEMS || error == WindowsBootPerformance::ERROR_EVT_CHANNEL_NOT_FOUND_CODE ||
           error == ERROR_ACCESS_DENIED;
}

TEST(WindowsBootPerformanceLiveTest, MalformedQueryFailsWithItsError)
{
    const WindowsBootPerformance::Functions fns = WindowsBootPerformance::systemFunctions();
    const std::expected<std::string, std::uint32_t> xml = fns.newestEventXml(MALFORMED_XPATH);
    ASSERT_FALSE(xml.has_value());
    EXPECT_NE(xml.error(), 0U);
}

TEST(WindowsBootPerformanceLiveTest, QueryThatMatchesNothingIsNoMoreItems)
{
    const WindowsBootPerformance::Functions fns = WindowsBootPerformance::systemFunctions();
    const std::expected<std::string, std::uint32_t> xml = fns.newestEventXml(NO_EVENT_XPATH);
    ASSERT_FALSE(xml.has_value());
    EXPECT_TRUE(isExpectedBootLogError(xml.error())) << "error " << xml.error();
}

TEST(WindowsBootPerformanceLiveTest, NewestEventRendersAsXmlOrSaysWhyNot)
{
    const WindowsBootPerformance::Functions fns = WindowsBootPerformance::systemFunctions();
    if (const std::expected<std::string, std::uint32_t> xml = fns.newestEventXml("*"); xml.has_value())
    {
        EXPECT_TRUE(xml->starts_with("<Event")) << xml->substr(0, 80);
    }
    else
    {
        EXPECT_TRUE(isExpectedBootLogError(xml.error())) << "error " << xml.error();
    }
}

// ========== Thermal zones ==========

TEST(WindowsThermalZonesLiveTest, ZonesAreNamedOrAbsentWithTheStatus)
{
    // The sequence the app runs (#5182): one held query, read twice. A machine whose counters say there are no thermal
    // zones gives that answer both times (the second from the reader's cached no-zones answer); one with zones reads
    // them again. A successful read that lists none isn't a no-zones answer: instances with no valid value yet are
    // filtered out and read again next time (the fake-based tests cover that, and the zero-instance cache).
    WindowsThermalZones::ZoneReader reader(WindowsThermalZones::systemQueryFunctions());
    std::vector<std::uint32_t> statuses;
    std::vector<std::size_t> counts;
    for (int read = 0; read < 2; ++read)
    {
        std::vector<WindowsThermalZones::ZoneSample> zones;
        const std::uint32_t status = reader.read(zones);
        if (status != 0)
        {
            EXPECT_TRUE(zones.empty()) << "a failed read lists nothing; status " << status;
        }
        for (const WindowsThermalZones::ZoneSample& zone : zones)
        {
            EXPECT_FALSE(zone.instance.empty());
            EXPECT_GE(zone.kelvin, 0.0);
        }
        statuses.push_back(status);
        counts.push_back(zones.size());
    }
    if (WindowsThermalZones::meansNoZones(statuses[0]))
    {
        EXPECT_EQ(statuses[1], statuses[0]) << "the cached no-zones answer";
        EXPECT_EQ(counts[1], 0U);
    }
}

// ========== Platform security ==========

TEST(WindowsPlatformSecurityLiveTest, SpeculationControlDecodesToKnownStatuses)
{
    // The vulnerabilities come only from what Windows reports (#1781): whatever this machine answers, every
    // row reads in the kernel's wording or "Unknown", never anything decided by the CPU's vendor.
    const WindowsPlatformSecurity::Functions fns = WindowsPlatformSecurity::systemFunctions();
    const auto speculation = WindowsPlatformSecurity::querySpeculationControl(fns);
    const auto kvaShadow = WindowsPlatformSecurity::queryWord(fns, WindowsPlatformSecurity::SYSTEM_KERNEL_VA_SHADOW_INFORMATION);
    if (!speculation.has_value() && !kvaShadow.has_value())
    {
        GTEST_SKIP() << "this Windows reports neither speculation-control class";
    }
    const std::vector<CpuVulnerability> list = WindowsPlatformSecurity::decodeVulnerabilities(speculation, kvaShadow);
    EXPECT_GE(list.size(), 5U) << "Spectre v2, SSB, MDS, Meltdown and L1TF always have a row";
    std::size_t i = 0;
    while (i < list.size())
    {
        const std::string& status = list[i].status;
        EXPECT_TRUE(status.starts_with("Not affected") || status.starts_with("Mitigation: ") || status.starts_with("Vulnerable") ||
                    status == WindowsPlatformSecurity::UNKNOWN_STATUS)
            << list[i].name << ": " << status;
        ++i;
    }
}

// #2584: the shell's BitLocker property reads without administrator. Whatever this machine's drives are,
// they list, and each reads a state without failing; the system drive is a fixed one.
TEST(WindowsPlatformSecurityLiveTest, BitLockerReadsEveryFixedDrive)
{
    PlatformSecurityInfo info;
    WindowsPlatformSecurity::readPlatformSecurity(info, WindowsPlatformSecurity::systemFunctions());
    EXPECT_TRUE(info.bitLockerRead);
    EXPECT_FALSE(info.bitLocker.empty()) << "the system drive is fixed";
    for (const BitLockerVolume& volume : info.bitLocker)
    {
        EXPECT_EQ(volume.volume.size(), 2U) << volume.volume;
        EXPECT_EQ(volume.volume.back(), ':') << volume.volume;
    }
}

TEST(WindowsPlatformSecurityLiveTest, UnknownInformationClassFails)
{
    std::array<std::byte, 64> buffer{};
    // No such class: NtQuerySystemInformation answers STATUS_INVALID_INFO_CLASS (or another error status).
    constexpr std::uint32_t NO_SUCH_CLASS = 0xFFFF;
    const std::int32_t status = WindowsPlatformSecurity::systemFunctions().querySystemInformation(NO_SUCH_CLASS, buffer);
    EXPECT_LT(status, 0) << "an NTSTATUS error has its top bit set";
}

TEST(WindowsPlatformSecurityLiveTest, SecureBootAndFirmwareAgree)
{
    const WindowsPlatformSecurity::Functions fns = WindowsPlatformSecurity::systemFunctions();
    const std::optional<std::uint32_t> secureBoot = fns.secureBootEnabledValue();
    const std::optional<bool> uefi = fns.bootedWithUefi();
    if (secureBoot.has_value())
    {
        EXPECT_LE(*secureBoot, 1U);
    }
    if (secureBoot == 1U && uefi.has_value())
    {
        EXPECT_TRUE(*uefi) << "Secure Boot is UEFI's";
    }
}

TEST(WindowsPlatformSecurityLiveTest, TpmVersionOnlyWithSuccess)
{
    const std::optional<WindowsPlatformSecurity::TpmDeviceInfo> tpm = WindowsPlatformSecurity::systemFunctions().tpmDeviceInfo();
    if (!tpm.has_value())
    {
        GTEST_SKIP() << "tbs.dll or Tbsi_GetDeviceInfo isn't available";
    }
    if (tpm->has_value())
    {
        EXPECT_TRUE(**tpm == WindowsPlatformSecurity::TPM_VERSION_12_CODE || **tpm == WindowsPlatformSecurity::TPM_VERSION_20_CODE)
            << **tpm;
    }
    else
    {
        EXPECT_NE(tpm->error(), WindowsPlatformSecurity::TBS_SUCCESS_CODE) << "a failure is never TBS_SUCCESS";
    }
}

// ========== The probe's section readers ==========

TEST(WindowsSystemInfoProbeLiveTest, SectionsReadThroughTheRealTables)
{
    WindowsSystemInfoProbe probe;

    const PlatformSecurityInfo security = probe.readPlatformSecurity();
    EXPECT_TRUE(security.available);
    EXPECT_EQ(security.family, OsFamily::Windows);
    EXPECT_LE(security.tpmVersionMajor, 2U);

    const SensorsInfo sensors = probe.readSensors();
    EXPECT_TRUE(sensors.available);
    EXPECT_EQ(sensors.family, OsFamily::Windows);

    const CrashesInfo crashes = probe.readCrashes();
    EXPECT_TRUE(crashes.available);
    EXPECT_EQ(crashes.family, OsFamily::Windows);

    const BootPerformanceInfo boot = probe.readBootPerformance();
    EXPECT_TRUE(boot.available);
    EXPECT_EQ(boot.family, OsFamily::Windows);
    EXPECT_TRUE(boot.timingsRead || !boot.unavailableReason.empty()) << "a boot that can't be read says why";
}

} // namespace
} // namespace Platform
