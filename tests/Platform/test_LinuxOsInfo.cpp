/// @file test_LinuxOsInfo.cpp
/// @brief Platform::LinuxOsInfo (#1512): os-release parsing, the zone from the /etc/localtime link,
/// the locale choice, btime, and the file facts and container/VM hints read under a fixture root; and
/// Platform::LinuxFirmwareInfo (#1513), the Firmware & board facts from /sys/class/dmi/id under one, and
/// the Memory modules facts (#1515) from the raw DMI table and /proc/meminfo; and Platform::LinuxCommitPaging
/// (#1516), the Commit & paging parsers and facts from /proc and /sys; and Platform::LinuxStorage (#1517),
/// the mountinfo parser and the volume choice, and the disks and volumes under a fixture root; and
/// Platform::LinuxPlatformSecurity (#1514), the Security parsers and facts from /sys, dm-crypt volumes (#2585); and
/// Platform::LinuxSensors (#1522), hwmon and thermal-zone sensors; and Platform::LinuxNetworkAdapters
/// (#1518), routes, resolv.conf, Wi-Fi levels and the adapters under a fixture root.
/// The headers use only the standard library, so these build and run on every platform.

#include "Platform/ISystemInfoProbe.h"
#include "Platform/Linux/LinuxBootTimes.h"
#include "Platform/Linux/LinuxCommitPaging.h"
#include "Platform/Linux/LinuxFirmwareInfo.h"
#include "Platform/Linux/LinuxNetworkAdapters.h"
#include "Platform/Linux/LinuxOsInfo.h"
#include "Platform/Linux/LinuxPlatformSecurity.h"
#include "Platform/Linux/LinuxSensors.h"
#include "Platform/Linux/LinuxStorage.h"
#include "Platform/Linux/Nl80211.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <format>
#include <fstream>
#include <initializer_list>
#include <ios>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace Platform::LinuxOsInfo
{
namespace
{

/// A fresh fixture root under the temp directory, removed (best effort) when the test ends.
class FixtureRoot
{
  public:
    FixtureRoot()
        : m_Path(std::filesystem::temp_directory_path() /
                 std::format("ts_osinfo_{}_{}", s_Counter.fetch_add(1), std::chrono::steady_clock::now().time_since_epoch().count()))
    {
        std::filesystem::create_directories(m_Path);
    }
    ~FixtureRoot() noexcept
    {
        try
        {
            std::error_code ec;
            std::filesystem::remove_all(m_Path, ec); // best effort
        }
        catch (...) // NOLINT(bugprone-empty-catch) - a destructor must not throw; the temp dir is left behind
        {}
    }
    FixtureRoot(const FixtureRoot&) = delete;
    FixtureRoot& operator=(const FixtureRoot&) = delete;
    FixtureRoot(FixtureRoot&&) = delete;
    FixtureRoot& operator=(FixtureRoot&&) = delete;

    [[nodiscard]] const std::filesystem::path& path() const noexcept
    {
        return m_Path;
    }

    void write(std::string_view relative, std::string_view text) const
    {
        const auto file = m_Path / relative;
        std::filesystem::create_directories(file.parent_path());
        std::ofstream out(file, std::ios::binary);
        out << text;
    }

  private:
    static inline std::atomic<unsigned> s_Counter{0};
    std::filesystem::path m_Path;
};

TEST(LinuxOsInfoTest, ParsesOsRelease)
{
    const OsRelease release = parseOsRelease("# comment\n"
                                             "NAME=\"Ubuntu\"\r\n"
                                             "VERSION_ID=\"24.04\"\n"
                                             "PRETTY_NAME=\"Ubuntu 24.04.1 LTS\"\n"
                                             "ID=ubuntu\n"
                                             "\n"
                                             "garbage line\n");
    EXPECT_EQ(release.prettyName, "Ubuntu 24.04.1 LTS");
    EXPECT_EQ(release.versionId, "24.04");

    // NAME stands in for a missing PRETTY_NAME; unquoted and single-quoted values; escapes undone.
    const OsRelease bare = parseOsRelease("NAME='Arch Linux'\nVERSION_ID=rolling");
    EXPECT_EQ(bare.prettyName, "Arch Linux");
    EXPECT_EQ(bare.versionId, "rolling");
    EXPECT_EQ(unquoteOsReleaseValue(R"("say \"hi\" \\ \$x")"), R"(say "hi" \ $x)");
    EXPECT_EQ(unquoteOsReleaseValue(R"(a\\)"), R"(a\)"); // an escaped backslash at the end
    EXPECT_EQ(unquoteOsReleaseValue(R"(a\)"), R"(a\)");  // a trailing backslash is kept
    EXPECT_EQ(unquoteOsReleaseValue(R"(\\\\)"), R"(\\)");
    EXPECT_EQ(unquoteOsReleaseValue(""), "");
    EXPECT_EQ(parseOsRelease("").prettyName, "");
}

TEST(LinuxOsInfoTest, TimeZoneFromLocaltimeTarget)
{
    EXPECT_EQ(timeZoneFromLocaltimeTarget("/usr/share/zoneinfo/America/Los_Angeles"), "America/Los_Angeles");
    EXPECT_EQ(timeZoneFromLocaltimeTarget("../usr/share/zoneinfo/Europe/Berlin"), "Europe/Berlin");
    EXPECT_EQ(timeZoneFromLocaltimeTarget("/usr/share/zoneinfo/posix/Asia/Tokyo"), "Asia/Tokyo");
    EXPECT_EQ(timeZoneFromLocaltimeTarget("/usr/share/zoneinfo/UTC"), "UTC");
    EXPECT_EQ(timeZoneFromLocaltimeTarget("/etc/some-copy"), "");
}

TEST(LinuxOsInfoTest, ChoosesLocaleLikeSetlocale)
{
    EXPECT_EQ(chooseLocale("de_DE.UTF-8", "fr_FR.UTF-8", "en_US.UTF-8"), "de_DE.UTF-8");
    EXPECT_EQ(chooseLocale("", "", "en_US.UTF-8"), "en_US.UTF-8");
    EXPECT_EQ(chooseLocale(nullptr, nullptr, nullptr), "C");
    // #4338: glibc's order for messages is LC_ALL, then LC_MESSAGES, then LANG.
    EXPECT_EQ(chooseLocale(nullptr, "fr_FR.UTF-8", "en_US.UTF-8"), "fr_FR.UTF-8");
    EXPECT_EQ(chooseLocale("de_DE.UTF-8", "fr_FR.UTF-8", nullptr), "de_DE.UTF-8") << "LC_ALL still wins";
}

TEST(LinuxOsInfoTest, ParsesBootTime)
{
    EXPECT_EQ(parseBootTime("cpu  1 2 3\ncpu0 1 2 3\nintr 5\nbtime 1704164645\nprocesses 9\n"), 1704164645U);
    EXPECT_EQ(parseBootTime("cpu  1 2 3\n"), 0U);
}

TEST(LinuxOsInfoTest, ReadsFileFactsUnderTheRoot)
{
    const FixtureRoot root;
    root.write("usr/lib/os-release", "PRETTY_NAME=\"Fedora Linux 41 (Workstation Edition)\"\nVERSION_ID=41\n"); // the fallback
    root.write("proc/1/comm", "systemd\n");
    root.write("proc/stat", "cpu  1 2 3\nbtime 1700000000\n");
    root.write("etc/timezone", "Europe/Paris\n"); // no localtime link here
    root.write("sys/class/dmi/id/sys_vendor", "QEMU\n");
    root.write("sys/class/dmi/id/product_name", "Standard PC (Q35 + ICH9, 2009)\n");

    OsInfo info;
    readFileFacts(root.path(), info);
    EXPECT_EQ(info.name, "Fedora Linux 41 (Workstation Edition)");
    EXPECT_EQ(info.version, "41");
    EXPECT_EQ(info.initSystem, "systemd");
    EXPECT_EQ(info.bootUnixSeconds, 1700000000U);
    EXPECT_EQ(info.timeZone, "Europe/Paris");
    EXPECT_EQ(info.virtualization, "Virtual machine (QEMU)");

    // /etc/os-release wins over the fallback; a localtime link, where the file system allows one.
    root.write("etc/os-release", "PRETTY_NAME=\"Debian GNU/Linux 13 (trixie)\"\n");
    std::error_code ec;
    std::filesystem::create_symlink("../usr/share/zoneinfo/Asia/Kolkata", root.path() / "etc/localtime", ec);
    OsInfo again;
    readFileFacts(root.path(), again);
    EXPECT_EQ(again.name, "Debian GNU/Linux 13 (trixie)");
    EXPECT_EQ(again.timeZone, ec ? "Europe/Paris" : "Asia/Kolkata");
}

TEST(LinuxOsInfoTest, VirtualizationHints)
{
    const FixtureRoot root;
    EXPECT_EQ(virtualizationHint(root.path()), "None detected");
    root.write("sys/class/dmi/id/sys_vendor", "Microsoft Corporation");
    root.write("sys/class/dmi/id/product_name", "Virtual Machine");
    EXPECT_EQ(virtualizationHint(root.path()), "Virtual machine (Hyper-V)");
    // Parallels' ARM product name ends like Hyper-V's; its own name wins (#2377).
    root.write("sys/class/dmi/id/sys_vendor", "Parallels International GmbH.");
    root.write("sys/class/dmi/id/product_name", "Parallels ARM Virtual Machine");
    EXPECT_EQ(virtualizationHint(root.path()), "Virtual machine (Parallels)");
    root.write(".dockerenv", "");
    EXPECT_EQ(virtualizationHint(root.path()), "Container (Docker)");
    root.write("run/.containerenv", "engine=\"podman\"\n");
    EXPECT_EQ(virtualizationHint(root.path()), "Container (Podman)");
}

// #2004: WSL 2 is a Hyper-V VM with no DMI at all, so its kernel release names it; WSL 1 is not a VM. A
// VM no vendor names shows by the CPU's hypervisor flag.
TEST(LinuxOsInfoTest, WslAndUnnamedHypervisorsAreVirtualMachines)
{
    const FixtureRoot root;
    root.write("proc/cpuinfo", "processor\t: 0\nflags\t\t: fpu vme de pse tsc msr sse2 ht\n");
    EXPECT_EQ(virtualizationHint(root.path()), "None detected") << "bare metal: no hypervisor flag";
    root.write("proc/cpuinfo", "processor\t: 0\nflags\t\t: fpu vme de pse tsc hypervisor sse2\n");
    EXPECT_EQ(virtualizationHint(root.path()), "Virtual machine");
    root.write("proc/sys/kernel/osrelease", "4.4.0-19041-Microsoft\n");
    EXPECT_EQ(virtualizationHint(root.path()), "Windows Subsystem for Linux (WSL 1)");
    root.write("proc/sys/kernel/osrelease", "6.18.54.1-microsoft-standard-WSL2\n");
    EXPECT_EQ(virtualizationHint(root.path()), "Virtual machine (WSL 2)");
    // A named hypervisor still wins.
    root.write("sys/class/dmi/id/sys_vendor", "QEMU");
    EXPECT_EQ(virtualizationHint(root.path()), "Virtual machine (QEMU)");
}

// #2592: the CPU Details' Hypervisor row reuses the same detection, without the container hints.
TEST(LinuxOsInfoTest, RunsUnderHypervisorFollowsTheHint)
{
    const FixtureRoot root;
    EXPECT_EQ(runsUnderHypervisor(root.path()), false);
    root.write(".dockerenv", "");
    EXPECT_EQ(runsUnderHypervisor(root.path()), false) << "a container is not a hypervisor";
    root.write("proc/sys/kernel/osrelease", "4.4.0-19041-Microsoft\n");
    EXPECT_FALSE(runsUnderHypervisor(root.path()).has_value()) << "WSL 1 cannot tell";
    root.write("proc/sys/kernel/osrelease", "6.18.54.1-microsoft-standard-WSL2\n");
    EXPECT_EQ(runsUnderHypervisor(root.path()), true);
    EXPECT_EQ(virtualizationHint(root.path()), "Container (Docker)"); // The OS row still names the container
}

void writeDmi(const FixtureRoot& root)
{
    const std::string dmi = "sys/class/dmi/id/";
    root.write(dmi + "sys_vendor", "LENOVO\n");
    root.write(dmi + "product_name", "21KC\n");
    root.write(dmi + "product_version", "ThinkPad T14 Gen 5\n");
    root.write(dmi + "product_family", "ThinkPad T14 Gen 5\n");
    root.write(dmi + "product_sku", "LENOVO_MT_21KC\n");
    root.write(dmi + "bios_vendor", "LENOVO\n");
    root.write(dmi + "bios_version", "R2LET30W (1.11 )\n");
    root.write(dmi + "bios_date", "05/14/2024\n");
    root.write(dmi + "ec_firmware_release", "1.7\n");
    root.write(dmi + "board_vendor", "LENOVO\n");
    root.write(dmi + "board_name", "21KCCTO1WW\n");
    root.write(dmi + "board_version", "SDK0T76530 WIN\n");
    root.write(dmi + "chassis_type", "10\n");
    root.write(dmi + "chassis_vendor", "LENOVO\n");
    // Root-only (0400) on a real system.
    root.write(dmi + "product_serial", "PF4XXXXX\n");
    root.write(dmi + "product_uuid", "0c1f2a3b-0000-0000-0000-000000000000\n");
    root.write(dmi + "board_serial", "L1HF4XXXXX\n");
}

TEST(LinuxFirmwareInfoTest, ReadsDmiAsRoot)
{
    const FixtureRoot root;
    writeDmi(root);
    root.write("sys/firmware/efi/fw_platform_size", "64\n");
    std::vector<char> entryPoint(0x18, '\0');
    const std::string anchor = "_SM3_";
    std::ranges::copy(anchor, entryPoint.begin());
    entryPoint.at(7) = 3;
    entryPoint.at(8) = 6;
    root.write("sys/firmware/dmi/tables/smbios_entry_point", std::string_view(entryPoint.data(), entryPoint.size()));

    FirmwareInfo info;
    LinuxFirmwareInfo::readFirmwareFacts(root.path(), info);
    EXPECT_TRUE(info.available);
    EXPECT_EQ(info.systemManufacturer, "LENOVO");
    EXPECT_EQ(info.systemModel, "21KC");
    EXPECT_EQ(info.systemVersion, "ThinkPad T14 Gen 5");
    EXPECT_EQ(info.systemSku, "LENOVO_MT_21KC");
    EXPECT_EQ(info.biosVersion, "R2LET30W (1.11 )");
    EXPECT_EQ(info.biosReleaseDate, "05/14/2024");
    EXPECT_EQ(info.embeddedControllerVersion, "1.7");
    EXPECT_EQ(info.boardProduct, "21KCCTO1WW");
    EXPECT_EQ(info.chassisType, "Notebook");
    EXPECT_EQ(info.platformRole, "Mobile");
    EXPECT_EQ(info.firmwareMode, FirmwareMode::Uefi);
    EXPECT_EQ(info.smbiosVersion, "3.6");
    EXPECT_EQ(info.systemSerial, "PF4XXXXX");
    EXPECT_EQ(info.boardSerial, "L1HF4XXXXX");
    EXPECT_FALSE(info.identifiersNeedAdmin);
    EXPECT_FALSE(info.smbiosVersionNeedsAdmin);
}

TEST(LinuxFirmwareInfoTest, RootOnlyFilesNeedAdmin)
{
    const FixtureRoot root;
    writeDmi(root);
    root.write("sys/firmware/acpi/tables/DSDT", ""); // /sys/firmware without efi: legacy BIOS
    root.write("sys/firmware/dmi/tables/smbios_entry_point", "_SM3_");
    const auto unprivileged = [](const std::filesystem::path& path)
    {
        const std::string name = path.filename().string();
        return name != "product_serial" && name != "product_uuid" && name != "board_serial" && name != "smbios_entry_point";
    };

    FirmwareInfo info;
    LinuxFirmwareInfo::readFirmwareFacts(root.path(), info, unprivileged);
    EXPECT_EQ(info.systemManufacturer, "LENOVO");
    EXPECT_EQ(info.systemSerial, "");
    EXPECT_EQ(info.systemUuid, "");
    EXPECT_EQ(info.boardSerial, "");
    EXPECT_TRUE(info.identifiersNeedAdmin);
    EXPECT_EQ(info.smbiosVersion, "");
    EXPECT_TRUE(info.smbiosVersionNeedsAdmin);
    EXPECT_EQ(info.firmwareMode, FirmwareMode::Legacy);
}

TEST(LinuxFirmwareInfoTest, NoDmiAtAll)
{
    // A container or a board without DMI: nothing is there, so nothing is root-only either.
    const FixtureRoot root;
    FirmwareInfo info;
    LinuxFirmwareInfo::readFirmwareFacts(root.path(), info, [](const std::filesystem::path&) { return false; });
    EXPECT_TRUE(info.available);
    EXPECT_EQ(info.systemManufacturer, "");
    EXPECT_EQ(info.chassisType, "");
    EXPECT_EQ(info.firmwareMode, FirmwareMode::Unknown);
    EXPECT_FALSE(info.identifiersNeedAdmin);
    EXPECT_FALSE(info.smbiosVersionNeedsAdmin);

    EXPECT_EQ(LinuxFirmwareInfo::parseChassisType("3"), 3);
    EXPECT_EQ(LinuxFirmwareInfo::parseChassisType("x"), 0);
    EXPECT_EQ(LinuxFirmwareInfo::parseChassisType("300"), 0);
}

/// A raw SMBIOS table, as /sys/firmware/dmi/tables/DMI holds it: one 8 GiB DDR4 SODIMM, then the end.
[[nodiscard]] std::string dmiTable()
{
    std::string table(0x22, '\0');
    const auto put = [&table](std::size_t offset, unsigned value, std::size_t size)
    {
        for (std::size_t i = 0; i < size; ++i)
        {
            table.at(offset + i) = static_cast<char>((value >> (8U * i)) & 0xFFU);
        }
    };
    put(0x00, 17, 1);     // Memory Device
    put(0x01, 0x22, 1);   // length
    put(0x04, 0xFFFE, 2); // no array
    put(0x0C, 0x2000, 2); // 8192 MiB
    put(0x0E, 0x0D, 1);   // SODIMM
    put(0x10, 1, 1);      // locator
    put(0x12, 0x1A, 1);   // DDR4
    put(0x15, 3200, 2);   // speed
    put(0x17, 2, 1);      // manufacturer
    put(0x1A, 3, 1);      // part number
    put(0x20, 3200, 2);   // configured speed
    for (const std::string_view text : {"ChannelA-DIMM0", "Kingston", "KF432C16"})
    {
        table += text;
        table.push_back('\0');
    }
    table.push_back('\0');
    table += std::string{'\x7F', '\x04', '\0', '\0', '\0', '\0'}; // end of table
    return table;
}

TEST(LinuxFirmwareInfoTest, ReadsMemoryModulesAsRoot)
{
    const FixtureRoot root;
    root.write("proc/meminfo", "MemTotal:        8030000 kB\nMemFree:         1000000 kB\n");
    root.write("sys/firmware/dmi/tables/DMI", dmiTable());

    MemoryModulesInfo info;
    LinuxFirmwareInfo::readMemoryModuleFacts(root.path(), info);
    EXPECT_TRUE(info.available);
    EXPECT_TRUE(info.tableRead);
    EXPECT_FALSE(info.tableNeedsAdmin);
    EXPECT_EQ(info.usableBytes, 8030000ULL * 1024);
    EXPECT_EQ(info.slotCount, 1U);
    ASSERT_EQ(info.modules.size(), 1U);
    EXPECT_EQ(info.modules.front().locator, "ChannelA-DIMM0");
    EXPECT_EQ(info.modules.front().type, "DDR4");
    EXPECT_EQ(info.modules.front().formFactor, "SODIMM");
    EXPECT_EQ(info.modules.front().configuredSpeedMts, 3200U);
    EXPECT_EQ(info.modules.front().manufacturer, "Kingston");
    EXPECT_EQ(info.modules.front().partNumber, "KF432C16");
    EXPECT_EQ(info.modules.front().sizeBytes, 8ULL * 1024 * 1024 * 1024);
    EXPECT_EQ(info.installedBytes, 0U); // no figure of its own; the page totals the modules
}

TEST(LinuxFirmwareInfoTest, RootOnlyMemoryTableNeedsAdmin)
{
    const FixtureRoot root;
    root.write("proc/meminfo", "MemTotal: 16000000 kB\n");
    root.write("sys/firmware/dmi/tables/DMI", dmiTable());

    MemoryModulesInfo info;
    LinuxFirmwareInfo::readMemoryModuleFacts(root.path(), info, [](const std::filesystem::path& path) { return path.filename() != "DMI"; });
    EXPECT_TRUE(info.available);
    EXPECT_FALSE(info.tableRead);
    EXPECT_TRUE(info.tableNeedsAdmin);
    EXPECT_TRUE(info.modules.empty());
    EXPECT_EQ(info.installedBytes, 0U);
    EXPECT_EQ(info.usableBytes, 16000000ULL * 1024);

    // No table at all (a container): nothing is root-only.
    const FixtureRoot bare;
    MemoryModulesInfo none;
    LinuxFirmwareInfo::readMemoryModuleFacts(bare.path(), none);
    EXPECT_FALSE(none.tableNeedsAdmin);
    EXPECT_FALSE(none.tableRead);
    EXPECT_EQ(none.usableBytes, 0U);
}

TEST(LinuxFirmwareInfoTest, ParsesMemTotal)
{
    EXPECT_EQ(LinuxFirmwareInfo::parseMemTotalBytes("MemTotal:       1024 kB\n"), 1024ULL * 1024);
    EXPECT_EQ(LinuxFirmwareInfo::parseMemTotalBytes("MemFree: 5 kB\nMemTotal: 2 kB"), 2048U);
    EXPECT_EQ(LinuxFirmwareInfo::parseMemTotalBytes("MemFree: 5 kB\n"), 0U);
    EXPECT_EQ(LinuxFirmwareInfo::parseMemTotalBytes("MemTotal:   \n"), 0U);
    EXPECT_EQ(LinuxFirmwareInfo::parseMemTotalBytes("MemTotal: x kB\n"), 0U);
    EXPECT_EQ(LinuxFirmwareInfo::parseMemTotalBytes(""), 0U);
}

// --- Commit & paging (#1516) ---

/// /proc/meminfo as a 32 GiB desktop writes it, trimmed to the lines around the ones read.
constexpr std::string_view MEMINFO = "MemTotal:       32562356 kB\n"
                                     "MemFree:         8123456 kB\n"
                                     "SwapTotal:      14680052 kB\n"
                                     "CommitLimit:    30961228 kB\n"
                                     "Committed_AS:   14201876 kB\n"
                                     "HugePages_Total:       4\n"
                                     "HugePages_Free:        3\n"
                                     "HugePages_Rsvd:        1\n"
                                     "HugePages_Surp:        0\n"
                                     "Hugepagesize:       2048 kB\n"
                                     "Hugetlb:            8192 kB\n";

/// /proc/swaps with a partition, a zram device and a file whose name has a space (escaped as \040).
constexpr std::string_view SWAPS = "Filename\t\t\t\tType\t\tSize\t\tUsed\t\tPriority\n"
                                   "/dev/nvme0n1p3                          partition\t8388604\t\t524288\t\t-2\n"
                                   "/dev/zram0                              partition\t4194300\t\t102400\t\t100\n"
                                   "/swap\\040file                           file\t\t2097148\t\t0\t\t-3\n";

TEST(LinuxCommitPagingTest, ParsesTheFiles)
{
    EXPECT_EQ(LinuxCommitPaging::meminfoValue(MEMINFO, "Committed_AS"), 14201876U);
    EXPECT_EQ(LinuxCommitPaging::meminfoValue(MEMINFO, "HugePages_Total"), 4U);
    EXPECT_EQ(LinuxCommitPaging::meminfoValue(MEMINFO, "HugePages"), std::nullopt); // a prefix isn't a key
    EXPECT_EQ(LinuxCommitPaging::meminfoValue("CommitLimit: x kB\n", "CommitLimit"), std::nullopt);
    EXPECT_EQ(LinuxCommitPaging::meminfoValue("CommitLimit:\n", "CommitLimit"), std::nullopt);

    EXPECT_EQ(LinuxCommitPaging::parseOvercommitMode("0\n"), OvercommitMode::Heuristic);
    EXPECT_EQ(LinuxCommitPaging::parseOvercommitMode("1\n"), OvercommitMode::Always);
    EXPECT_EQ(LinuxCommitPaging::parseOvercommitMode("2\n"), OvercommitMode::Strict);
    for (const std::string_view bad : {"3\n", "", "x", "0 1"})
    {
        EXPECT_EQ(LinuxCommitPaging::parseOvercommitMode(bad), OvercommitMode::Unknown) << bad;
    }

    const std::vector<PageFile> swaps = LinuxCommitPaging::parseSwaps(SWAPS);
    ASSERT_EQ(swaps.size(), 3U);
    EXPECT_EQ(swaps[0].path, "/dev/nvme0n1p3");
    EXPECT_EQ(swaps[0].kind, "partition");
    EXPECT_EQ(swaps[0].sizeBytes, 8388604ULL * 1024);
    EXPECT_EQ(swaps[0].usedBytes, 524288ULL * 1024);
    EXPECT_EQ(swaps[0].priority, -2);
    EXPECT_EQ(swaps[1].priority, 100);
    EXPECT_EQ(swaps[2].path, "/swap file");
    EXPECT_EQ(swaps[2].kind, "file");
    EXPECT_TRUE(LinuxCommitPaging::parseSwaps("Filename Type Size Used Priority\n").empty());
    EXPECT_TRUE(LinuxCommitPaging::parseSwaps("/dev/sda2 partition x 0 -2\n/dev/sda3 partition 1\n").empty());
    EXPECT_EQ(LinuxCommitPaging::unescapeSwapPath("/a\\134b\\0"), "/a\\b\\0"); // a short escape stays as written

    const auto zram =
        LinuxCommitPaging::parseZramMmStat("  1073741824   268435456   285212672        0   300000000     1234        0        5\n");
    ASSERT_TRUE(zram.has_value());
    const ZramDevice device = zram.value_or(ZramDevice{});
    EXPECT_EQ(device.originalBytes, 1073741824U);
    EXPECT_EQ(device.compressedBytes, 268435456U);
    EXPECT_EQ(device.memoryUsedBytes, 285212672U);
    EXPECT_FALSE(LinuxCommitPaging::parseZramMmStat("1 2\n").has_value());
    EXPECT_FALSE(LinuxCommitPaging::parseZramMmStat("1 x 3\n").has_value());

    EXPECT_EQ(LinuxCommitPaging::parseSysfsBool("Y\n"), true);
    EXPECT_EQ(LinuxCommitPaging::parseSysfsBool("N\n"), false);
    EXPECT_EQ(LinuxCommitPaging::parseSysfsBool(""), std::nullopt);
    EXPECT_EQ(LinuxCommitPaging::parseBracketedChoice("always [madvise] never\n"), "madvise");
    EXPECT_EQ(LinuxCommitPaging::parseBracketedChoice("always madvise never\n"), "");
    EXPECT_EQ(LinuxCommitPaging::parseBracketedChoice("[always"), "");
}

TEST(LinuxCommitPagingTest, ReadsTheFactsUnderARoot)
{
    const FixtureRoot root;
    root.write("proc/meminfo", MEMINFO);
    root.write("proc/swaps", SWAPS);
    root.write("proc/sys/vm/overcommit_memory", "2\n");
    root.write("sys/block/zram1/mm_stat", "0 0 0 0 0 0 0 0\n");
    root.write("sys/block/zram0/mm_stat", "1073741824 268435456 285212672 0 300000000 1234 0 5\n");
    root.write("sys/block/zram2/mm_stat", "garbage\n"); // left out
    root.write("sys/block/nvme0n1/size", "1000215216\n");
    root.write("sys/module/zswap/parameters/enabled", "N\n");
    root.write("sys/kernel/mm/transparent_hugepage/enabled", "always [madvise] never\n");

    CommitPagingInfo info;
    LinuxCommitPaging::readCommitPagingFacts(root.path(), info);
    EXPECT_TRUE(info.available);
    EXPECT_EQ(info.family, OsFamily::Linux);
    EXPECT_EQ(info.committedBytes, 14201876ULL * 1024);
    EXPECT_EQ(info.commitLimitBytes, 30961228ULL * 1024);
    EXPECT_EQ(info.overcommit, OvercommitMode::Strict);
    EXPECT_TRUE(info.pageFilesRead);
    EXPECT_EQ(info.pageFiles.size(), 3U);
    EXPECT_TRUE(info.zramRead);
    ASSERT_EQ(info.zram.size(), 2U);
    EXPECT_EQ(info.zram[0].name, "zram0"); // sorted by name
    EXPECT_EQ(info.zram[0].compressedBytes, 268435456U);
    EXPECT_EQ(info.zram[1].name, "zram1");
    EXPECT_EQ(info.zswapEnabled, false);
    EXPECT_TRUE(info.hugePagesRead);
    EXPECT_EQ(info.hugePagesTotal, 4U);
    EXPECT_EQ(info.hugePagesFree, 3U);
    EXPECT_EQ(info.hugePagesReserved, 1U);
    EXPECT_EQ(info.hugePagesSurplus, 0U);
    EXPECT_EQ(info.hugePageSizeBytes, 2048ULL * 1024);
    EXPECT_EQ(info.transparentHugePages, "madvise");
}

TEST(LinuxCommitPagingTest, NothingReadableLeavesEverythingUnknown)
{
    const FixtureRoot root; // none of the files exist
    CommitPagingInfo info;
    LinuxCommitPaging::readCommitPagingFacts(root.path(), info);
    EXPECT_TRUE(info.available);
    EXPECT_EQ(info.committedBytes, 0U);
    EXPECT_EQ(info.commitLimitBytes, 0U);
    EXPECT_EQ(info.overcommit, OvercommitMode::Unknown);
    EXPECT_FALSE(info.pageFilesRead);
    EXPECT_FALSE(info.zramRead);
    EXPECT_FALSE(info.zswapEnabled.has_value());
    EXPECT_FALSE(info.hugePagesRead);
    EXPECT_TRUE(info.transparentHugePages.empty());
}

// --- Storage (#1517) ---

/// /proc/self/mountinfo from a desktop, trimmed: the root and EFI partitions, kernel and memory file
/// systems, a snap, an NTFS disk whose mount point has a space (\040), a bind mount of a directory on the
/// root file system, an NFS share, and a disk whose bind mount is listed before its own mount.
constexpr std::string_view MOUNTINFO = "22 1 259:2 / / rw,relatime shared:1 - ext4 /dev/nvme0n1p2 rw,errors=remount-ro\n"
                                       "23 22 0:21 / /proc rw,nosuid,nodev,noexec,relatime shared:12 - proc proc rw\n"
                                       "24 22 0:22 / /sys rw,nosuid,nodev,noexec,relatime shared:2 - sysfs sysfs rw\n"
                                       "25 22 0:5 / /dev rw,nosuid,relatime shared:3 - devtmpfs udev rw,size=16243500k\n"
                                       "26 25 0:23 / /dev/shm rw,nosuid,nodev shared:4 - tmpfs tmpfs rw\n"
                                       "27 22 0:24 / /run rw,nosuid,nodev shared:5 - tmpfs tmpfs rw,size=3254180k\n"
                                       "28 22 0:25 / /tmp rw,nosuid,nodev shared:6 - tmpfs tmpfs rw\n"
                                       "29 22 259:1 / /boot/efi rw,relatime shared:7 - vfat /dev/nvme0n1p1 rw,fmask=0077\n"
                                       "30 24 0:26 / /sys/fs/cgroup rw,nosuid shared:8 - cgroup2 cgroup2 rw\n"
                                       "31 22 7:0 / /snap/core22/1380 ro,nodev,relatime shared:9 - squashfs /dev/loop0 ro\n"
                                       "32 22 8:17 / /mnt/My\\040Data rw,relatime shared:10 - ntfs3 /dev/sdb1 rw\n"
                                       "33 22 259:2 /srv/data /srv/bind rw,relatime shared:1 - ext4 /dev/nvme0n1p2 rw\n"
                                       "34 22 0:40 / /mnt/nas rw,relatime shared:11 master:3 - nfs4 nas:/export rw,vers=4.2\n"
                                       "35 27 0:41 / /run/user/1000/doc rw,nosuid shared:13 - fuse.portal portal rw\n"
                                       "36 22 0:42 / /var/lib/docker/overlay2/abc/merged rw shared:14 - overlay overlay rw\n"
                                       "37 22 8:33 /sub /early rw shared:15 - ext4 /dev/sdc1 rw\n"
                                       "38 22 8:33 / /data rw shared:16 - ext4 /dev/sdc1 rw\n"
                                       "garbage\n"
                                       "39 22 8:49 / /no-separator rw ext4 /dev/sdd1 rw\n";

TEST(LinuxStorageTest, ParsesMountInfo)
{
    const std::vector<LinuxStorage::MountEntry> entries = LinuxStorage::parseMountInfo(MOUNTINFO);
    ASSERT_EQ(entries.size(), 17U); // the last two lines are skipped
    EXPECT_EQ(entries[0].device, "259:2");
    EXPECT_EQ(entries[0].root, "/");
    EXPECT_EQ(entries[0].mountPoint, "/");
    EXPECT_EQ(entries[0].fileSystem, "ext4");
    EXPECT_EQ(entries[0].source, "/dev/nvme0n1p2");
    EXPECT_EQ(entries[10].mountPoint, "/mnt/My Data"); // \040 undone
    EXPECT_EQ(entries[11].root, "/srv/data");
    EXPECT_EQ(entries[12].fileSystem, "nfs4"); // two optional fields before the separator
    EXPECT_EQ(entries[12].source, "nas:/export");
    EXPECT_TRUE(LinuxStorage::parseMountInfo("").empty());
    EXPECT_TRUE(LinuxStorage::parseMountInfo("1 2 3:4 / / rw - ext4\n").empty()); // no source
    EXPECT_TRUE(LinuxStorage::parseMountInfo("- - - - - - - -\n").empty());       // a separator with one field after it
    // A last line without its newline is still read (#1891).
    const auto unterminated = LinuxStorage::parseMountInfo("36 35 8:1 / /mnt rw - ext4 /dev/sda1 rw");
    ASSERT_EQ(unterminated.size(), 1U);
    EXPECT_EQ(unterminated[0].source, "/dev/sda1");
}

TEST(LinuxStorageTest, ChoosesRealVolumesOncePerDevice)
{
    const std::vector<LinuxStorage::MountEntry> volumes = LinuxStorage::selectVolumes(LinuxStorage::parseMountInfo(MOUNTINFO));
    std::vector<std::string> mountPoints;
    mountPoints.reserve(volumes.size());
    for (const LinuxStorage::MountEntry& volume : volumes)
    {
        mountPoints.push_back(volume.mountPoint);
    }
    // No proc, sysfs, devtmpfs, /dev/shm, /run, cgroup, the snap, the portal or overlay; /tmp is kept;
    // the bind mount of a directory on / is dropped, and /data wins over its earlier bind mount /early.
    EXPECT_EQ(mountPoints, (std::vector<std::string>{"/", "/tmp", "/boot/efi", "/mnt/My Data", "/mnt/nas", "/data"}));

    EXPECT_TRUE(LinuxStorage::isNetworkFileSystem("nfs4"));
    EXPECT_TRUE(LinuxStorage::isNetworkFileSystem("fuse.sshfs"));
    EXPECT_FALSE(LinuxStorage::isNetworkFileSystem("ext4"));
    EXPECT_FALSE(LinuxStorage::isPseudoFileSystem("fuseblk", "/media/usb")); // NTFS through FUSE is a disk
    EXPECT_FALSE(LinuxStorage::isPseudoFileSystem("fuse.sshfs", "/mnt/remote"));
    EXPECT_TRUE(LinuxStorage::isPseudoFileSystem("fuse.gvfsd-fuse", "/run/user/1000/gvfs"));
    EXPECT_TRUE(LinuxStorage::isPseudoFileSystem("ext4", "/sys/kernel/x"));
}

TEST(LinuxStorageTest, ParsesUdevAndBusNames)
{
    constexpr std::string_view UDEV = "S:disk/by-id/ata-WDC\nE:ID_BUS=ata\nE:ID_SERIAL_SHORT=WD-WCC4M1234567\nE:ID_FS_LABEL=My Data\n";
    EXPECT_EQ(LinuxStorage::udevProperty(UDEV, "ID_BUS"), "ata");
    EXPECT_EQ(LinuxStorage::udevProperty(UDEV, "ID_FS_LABEL"), "My Data");
    EXPECT_EQ(LinuxStorage::udevProperty(UDEV, "ID_SERIAL"), ""); // a prefix of a key isn't the key
    EXPECT_EQ(LinuxStorage::udevProperty("E:ID_BUS\n", "ID_BUS"), "");
    EXPECT_EQ(LinuxStorage::udevProperty("E:ID_BUS=usb", "ID_BUS"), "usb"); // the last line, without its newline
    EXPECT_EQ(LinuxStorage::diskBus("nvme0n1", ""), "NVMe");
    EXPECT_EQ(LinuxStorage::diskBus("sda", "ata"), "SATA");
    EXPECT_EQ(LinuxStorage::diskBus("sdb", "usb"), "USB");
    EXPECT_EQ(LinuxStorage::diskBus("mmcblk0", ""), "MMC");
    EXPECT_EQ(LinuxStorage::diskBus("vda", ""), "virtio");
    EXPECT_EQ(LinuxStorage::diskBus("sdc", ""), "");
    EXPECT_EQ(LinuxStorage::trimmed("  WDC WD20EZRZ   \n"), "WDC WD20EZRZ");
    EXPECT_EQ(LinuxStorage::trimmed(" \n"), "");
}

/// The mount points fakeSizer() was asked about.
std::vector<std::string>& sizedMounts()
{
    static std::vector<std::string> mounts;
    return mounts;
}

/// A fake statvfs(): 100 GiB with 25 GiB free, except /boot/efi, which fails.
bool fakeSizer(const std::string& mountPoint, std::uint64_t& sizeBytes, std::uint64_t& freeBytes)
{
    constexpr std::uint64_t GIB = std::uint64_t{1024} * 1024 * 1024;
    sizedMounts().push_back(mountPoint);
    if (mountPoint == "/boot/efi")
    {
        return false;
    }
    sizeBytes = 100 * GIB;
    freeBytes = 25 * GIB;
    return true;
}

TEST(LinuxStorageTest, ReadsDisksAndVolumesUnderARoot)
{
    const FixtureRoot root;
    root.write("proc/self/mountinfo", MOUNTINFO);
    root.write("sys/block/nvme0n1/size", "1953525168\n");
    root.write("sys/block/nvme0n1/dev", "259:0\n");
    root.write("sys/block/nvme0n1/queue/rotational", "0\n");
    root.write("sys/block/nvme0n1/device/model", "Samsung SSD 980 PRO 1TB                 \n");
    root.write("sys/block/nvme0n1/device/firmware_rev", "5B2QGXA7\n");
    root.write("sys/block/nvme0n1/device/serial", "S5GXNX0R123456      \n");
    root.write("sys/block/nvme0n1/device/hwmon2/temp1_input", "40850\n");
    root.write("sys/block/sda/size", "3907029168\n");
    root.write("sys/block/sda/dev", "8:0\n");
    root.write("sys/block/sda/queue/rotational", "1\n");
    root.write("sys/block/sda/device/model", "WDC WD20EZRZ-00Z\n");
    root.write("sys/block/sda/device/rev", "0A80\n");
    root.write("sys/block/sda/device/hwmon/hwmon4/temp1_input", "35000\n");
    root.write("run/udev/data/b8:0", "E:ID_BUS=ata\nE:ID_SERIAL_SHORT=WD-WCC4M1234567\n");
    root.write("run/udev/data/b259:2", "E:ID_FS_LABEL=root\n");
    root.write("sys/block/loop0/size", "2048\n");    // virtual: left out
    root.write("sys/block/zram0/size", "8388608\n"); // virtual
    root.write("sys/block/dm-0/size", "1000\n");     // device-mapper
    root.write("sys/block/sr0/size", "0\n");         // an optical drive with no disc
    root.write("sys/block/sr0/device/model", "DVD-RW\n");
    root.write("sys/block/xvda/size", "1000\n"); // no device link: not a physical disk

    sizedMounts().clear();
    StorageInfo info;
    LinuxStorage::readStorageFacts(root.path(), info, &fakeSizer);
    EXPECT_TRUE(info.available);
    EXPECT_EQ(info.family, OsFamily::Linux);
    EXPECT_TRUE(info.disksRead);
    ASSERT_EQ(info.disks.size(), 2U);
    const PhysicalDisk& nvme = info.disks[0];
    EXPECT_EQ(nvme.name, "nvme0n1");
    EXPECT_EQ(nvme.model, "Samsung SSD 980 PRO 1TB");
    EXPECT_EQ(nvme.bus, "NVMe");
    EXPECT_EQ(nvme.media, DiskMedia::Ssd);
    EXPECT_EQ(nvme.sizeBytes, 1953525168ULL * 512);
    EXPECT_EQ(nvme.firmware, "5B2QGXA7");
    EXPECT_EQ(nvme.serial, "S5GXNX0R123456");
    EXPECT_EQ(nvme.temperatureCelsius, 41);
    EXPECT_FALSE(nvme.health.has_value());
    EXPECT_FALSE(nvme.healthUnavailableReason.empty()); // SMART is a muted dash
    const PhysicalDisk& sata = info.disks[1];
    EXPECT_EQ(sata.name, "sda");
    EXPECT_EQ(sata.bus, "SATA");
    EXPECT_EQ(sata.media, DiskMedia::Hdd);
    EXPECT_EQ(sata.firmware, "0A80");
    EXPECT_EQ(sata.serial, "WD-WCC4M1234567"); // from udev
    EXPECT_EQ(sata.temperatureCelsius, 35);    // drivetemp's hwmon/hwmonN layout

    EXPECT_TRUE(info.volumesRead);
    ASSERT_EQ(info.volumes.size(), 6U);
    EXPECT_EQ(info.volumes[0].mountPoint, "/");
    EXPECT_EQ(info.volumes[0].label, "root");
    EXPECT_EQ(info.volumes[0].device, "/dev/nvme0n1p2");
    EXPECT_TRUE(info.volumes[0].sizeRead);
    EXPECT_EQ(info.volumes[0].freeBytes, 25ULL * 1024 * 1024 * 1024);
    EXPECT_FALSE(info.volumes[2].sizeRead); // /boot/efi's statvfs failed
    EXPECT_TRUE(info.volumes[4].network);
    EXPECT_FALSE(info.volumes[4].sizeRead);
    // The NFS share is never sized: statvfs() on it can hang.
    EXPECT_EQ(std::ranges::count(sizedMounts(), std::string("/mnt/nas")), 0);
    EXPECT_EQ(sizedMounts().size(), 5U);
}

TEST(LinuxStorageTest, ReadsPartitionsUnderARoot)
{
    // nvme0n1: GPT, with udev's database: EFI at /boot/efi, root at / (and bind-mounted at /srv/bind),
    // swap. sda: MBR, its partitions without udev files, so no type; sda1 at /data.
    const FixtureRoot root;
    root.write("proc/self/mountinfo",
               "22 1 259:2 / / rw shared:1 - ext4 /dev/nvme0n1p2 rw\n"
               "29 22 259:1 / /boot/efi rw shared:7 - vfat /dev/nvme0n1p1 rw\n"
               "33 22 259:2 /srv/data /srv/bind rw shared:1 - ext4 /dev/nvme0n1p2 rw\n"
               "38 22 8:1 / /data rw shared:16 - ext4 /dev/sda1 rw\n");
    root.write("sys/block/nvme0n1/size", "1953525168\n");
    root.write("sys/block/nvme0n1/dev", "259:0\n");
    root.write("sys/block/nvme0n1/device/model", "Samsung SSD 980 PRO 1TB\n");
    root.write("sys/block/nvme0n1/queue/rotational", "0\n"); // a directory without a partition file
    root.write("sys/block/nvme0n1/nvme0n1p1/partition", "1\n");
    root.write("sys/block/nvme0n1/nvme0n1p1/start", "2048\n");
    root.write("sys/block/nvme0n1/nvme0n1p1/size", "1048576\n");
    root.write("sys/block/nvme0n1/nvme0n1p1/dev", "259:1\n");
    root.write("sys/block/nvme0n1/nvme0n1p3/partition", "3\n"); // listed out of order: sorted by number
    root.write("sys/block/nvme0n1/nvme0n1p3/start", "1936746496\n");
    root.write("sys/block/nvme0n1/nvme0n1p3/size", "16777216\n");
    root.write("sys/block/nvme0n1/nvme0n1p3/dev", "259:3\n");
    root.write("sys/block/nvme0n1/nvme0n1p2/partition", "2\n");
    root.write("sys/block/nvme0n1/nvme0n1p2/start", "1050624\n");
    root.write("sys/block/nvme0n1/nvme0n1p2/size", "1935695872\n");
    root.write("sys/block/nvme0n1/nvme0n1p2/dev", "259:2\n");
    root.write("run/udev/data/b259:0", "E:ID_PART_TABLE_TYPE=gpt\n");
    root.write("run/udev/data/b259:1", "E:ID_PART_ENTRY_SCHEME=gpt\nE:ID_PART_ENTRY_TYPE=c12a7328-f81f-11d2-ba4b-00a0c93ec93b\n");
    root.write("run/udev/data/b259:2", "E:ID_PART_ENTRY_TYPE=0fc63daf-8483-4772-8e79-3d69d8477de4\n");
    root.write("run/udev/data/b259:3", "E:ID_PART_ENTRY_TYPE=0657fd6d-a4ab-43c4-84e5-0933c84b4f4f\n");
    root.write("sys/block/sda/size", "3907029168\n");
    root.write("sys/block/sda/dev", "8:0\n");
    root.write("sys/block/sda/device/model", "WDC WD20EZRZ-00Z\n");
    root.write("sys/block/sda/sda1/partition", "1\n");
    root.write("sys/block/sda/sda1/start", "2048\n");
    root.write("sys/block/sda/sda1/size", "3907026944\n");
    root.write("sys/block/sda/sda1/dev", "8:1\n");
    root.write("sys/block/sdb/size", "1000\n"); // a whole-disk file system: no partitions
    root.write("sys/block/sdb/dev", "8:16\n");
    root.write("sys/block/sdb/device/model", "USB\n");
    root.write("run/udev/data/b8:16", "E:ID_PART_TABLE_TYPE=dos\n");

    StorageInfo info;
    LinuxStorage::readStorageFacts(root.path(), info, nullptr);
    ASSERT_EQ(info.disks.size(), 3U);
    const PhysicalDisk& nvme = info.disks[0];
    EXPECT_TRUE(nvme.partitionsRead);
    EXPECT_EQ(nvme.partitionStyle, PartitionStyle::Gpt);
    ASSERT_EQ(nvme.partitions.size(), 3U);
    EXPECT_EQ(nvme.partitions[0].number, 1U);
    EXPECT_EQ(nvme.partitions[0].device, "nvme0n1p1");
    EXPECT_EQ(nvme.partitions[0].typeName, "EFI System");
    EXPECT_EQ(nvme.partitions[0].offsetBytes, 2048ULL * 512);
    EXPECT_EQ(nvme.partitions[0].sizeBytes, 1048576ULL * 512);
    EXPECT_EQ(nvme.partitions[0].mountPoint, "/boot/efi");
    EXPECT_EQ(nvme.partitions[1].typeName, "Linux filesystem");
    EXPECT_EQ(nvme.partitions[1].mountPoint, "/"); // not the bind mount
    EXPECT_EQ(nvme.partitions[2].number, 3U);
    EXPECT_EQ(nvme.partitions[2].typeName, "Linux swap");
    EXPECT_EQ(nvme.partitions[2].mountPoint, "");

    const PhysicalDisk& sata = info.disks[1];
    EXPECT_TRUE(sata.partitionsRead);
    EXPECT_EQ(sata.partitionStyle, PartitionStyle::Unknown); // no udev database
    ASSERT_EQ(sata.partitions.size(), 1U);
    EXPECT_EQ(sata.partitions[0].typeId, "");
    EXPECT_EQ(sata.partitions[0].typeName, "");
    EXPECT_EQ(sata.partitions[0].mountPoint, "/data");

    const PhysicalDisk& whole = info.disks[2];
    EXPECT_TRUE(whole.partitionsRead);
    EXPECT_EQ(whole.partitionStyle, PartitionStyle::Mbr);
    EXPECT_TRUE(whole.partitions.empty());

    EXPECT_EQ(LinuxStorage::partitionStyle("gpt"), PartitionStyle::Gpt);
    EXPECT_EQ(LinuxStorage::partitionStyle("dos"), PartitionStyle::Mbr);
    EXPECT_EQ(LinuxStorage::partitionStyle("atari"), PartitionStyle::Unknown);
}

// #2432: a btrfs mount names the file system's anonymous device in mountinfo ("0:26"), not the
// partition's, so the partition and the udev label are found through the mount's source instead, and
// through a /dev/mapper link for one inside LUKS.
TEST(LinuxStorageTest, ABtrfsMountIsMatchedToItsPartitionThroughItsSource)
{
    const FixtureRoot root;
    root.write("proc/self/mountinfo",
               "29 1 0:26 /root / rw,relatime shared:1 - btrfs /dev/nvme0n1p3 rw,subvol=/root\n"
               "31 29 0:26 /home /home rw,relatime shared:2 - btrfs /dev/nvme0n1p3 rw,subvol=/home\n"
               "40 29 0:41 / /data rw,relatime shared:3 - btrfs /dev/mapper/luks-data rw\n"
               "45 29 0:50 / /tank rw shared:4 - zfs tank rw\n");
    root.write("sys/block/nvme0n1/size", "1953525168\n");
    root.write("sys/block/nvme0n1/dev", "259:0\n");
    root.write("sys/block/nvme0n1/device/model", "Samsung SSD 980 PRO 1TB\n");
    root.write("sys/block/nvme0n1/nvme0n1p3/partition", "3\n");
    root.write("sys/block/nvme0n1/nvme0n1p3/start", "2048\n");
    root.write("sys/block/nvme0n1/nvme0n1p3/size", "1953523120\n");
    root.write("sys/block/nvme0n1/nvme0n1p3/dev", "259:3\n");
    root.write("sys/class/block/nvme0n1p3/dev", "259:3\n");
    root.write("run/udev/data/b259:3", "E:ID_FS_LABEL=fedora\n");
#ifndef _WIN32 // a symlink needs privileges on Windows
    root.write("dev/dm-0", "");
    std::filesystem::create_directories(root.path() / "dev/mapper");
    std::filesystem::create_symlink("../dm-0", root.path() / "dev/mapper/luks-data");
    root.write("sys/class/block/dm-0/dev", "253:0\n");
    root.write("run/udev/data/b253:0", "E:ID_FS_LABEL=data\n");
#endif

    StorageInfo info;
    LinuxStorage::readStorageFacts(root.path(), info, nullptr);
    ASSERT_EQ(info.disks.size(), 1U);
    ASSERT_EQ(info.disks[0].partitions.size(), 1U);
    EXPECT_EQ(info.disks[0].partitions[0].mountPoint, "/") << "the first of its subvolumes' mounts";

    const auto labelOf = [&info](std::string_view mountPoint)
    {
        const auto it = std::ranges::find(info.volumes, mountPoint, &Volume::mountPoint);
        return it == info.volumes.end() ? std::string("<missing>") : it->label;
    };
    EXPECT_EQ(labelOf("/"), "fedora");
#ifndef _WIN32
    EXPECT_EQ(labelOf("/data"), "data") << "through the /dev/mapper link";
#endif
    EXPECT_EQ(labelOf("/tank"), "") << "a ZFS dataset isn't a device: no label, as before";
}

TEST(LinuxStorageTest, NothingReadableLeavesEverythingUnknown)
{
    const FixtureRoot root;
    StorageInfo info;
    LinuxStorage::readStorageFacts(root.path(), info, nullptr);
    EXPECT_TRUE(info.available);
    EXPECT_FALSE(info.disksRead);
    EXPECT_FALSE(info.volumesRead);
    EXPECT_TRUE(info.disks.empty());
    EXPECT_TRUE(info.volumes.empty());
}

TEST(LinuxPlatformSecurityTest, ParsesTheFiles)
{
    using namespace std::string_view_literals;
    // Four attribute bytes, then the value.
    EXPECT_EQ(LinuxPlatformSecurity::parseSecureBootVariable("\x06\x00\x00\x00\x01"sv), std::optional<bool>(true));
    EXPECT_EQ(LinuxPlatformSecurity::parseSecureBootVariable("\x06\x00\x00\x00\x00"sv), std::optional<bool>(false));
    EXPECT_FALSE(LinuxPlatformSecurity::parseSecureBootVariable("\x06\x00\x00\x00"sv).has_value());
    EXPECT_EQ(LinuxPlatformSecurity::parseLsmList("lockdown,capability,landlock,yama,apparmor\n"),
              (std::vector<std::string>{"lockdown", "capability", "landlock", "yama", "apparmor"}));
    EXPECT_TRUE(LinuxPlatformSecurity::parseLsmList("").empty());
    EXPECT_EQ(LinuxPlatformSecurity::parseSelinuxEnforce("1"), std::optional<bool>(true));
    EXPECT_EQ(LinuxPlatformSecurity::parseSelinuxEnforce("0"), std::optional<bool>(false));
    EXPECT_FALSE(LinuxPlatformSecurity::parseSelinuxEnforce("").has_value());
}

TEST(LinuxPlatformSecurityTest, ReadsTheFactsUnderARoot)
{
    using namespace std::string_view_literals;
    const FixtureRoot root;
    root.write(std::format("sys/firmware/efi/efivars/{}", LinuxPlatformSecurity::SECURE_BOOT_VARIABLE), "\x06\x00\x00\x00\x01"sv);
    root.write("sys/class/tpm/tpm0/tpm_version_major", "2\n");
    root.write("sys/kernel/security/lsm", "lockdown,capability,yama,apparmor");
    root.write("sys/kernel/security/lockdown", "none [integrity] confidentiality\n");
    root.write("sys/module/apparmor/parameters/enabled", "Y\n");
    root.write("sys/devices/system/cpu/vulnerabilities/spectre_v2", "Mitigation: Enhanced / Automatic IBRS\n");
    root.write("sys/devices/system/cpu/vulnerabilities/meltdown", "Not affected\n");
    root.write("sys/devices/system/cpu/vulnerabilities/empty", ""); // left out

    PlatformSecurityInfo info;
    LinuxPlatformSecurity::readPlatformSecurityFacts(root.path(), info);
    EXPECT_TRUE(info.available);
    EXPECT_EQ(info.secureBoot, SecurityFeatureState::On);
    EXPECT_EQ(info.tpm, SecurityFeatureState::On);
    EXPECT_EQ(info.tpmVersionMajor, 2U);
    EXPECT_TRUE(info.lsmRead);
    EXPECT_EQ(info.lsms.size(), 4U);
    EXPECT_FALSE(info.selinuxEnforcing.has_value());
    EXPECT_EQ(info.apparmorEnabled, std::optional<bool>(true));
    EXPECT_EQ(info.lockdown, "integrity");
    EXPECT_TRUE(info.vulnerabilitiesRead);
    ASSERT_EQ(info.vulnerabilities.size(), 2U);
    EXPECT_EQ(info.vulnerabilities[0].name, "meltdown"); // sorted by name
    EXPECT_EQ(info.vulnerabilities[0].status, "Not affected");
    EXPECT_EQ(info.vulnerabilities[1].name, "spectre_v2");
}

TEST(LinuxPlatformSecurityTest, SecureBootOffLegacyBiosAndAMissingVariable)
{
    using namespace std::string_view_literals;
    {
        const FixtureRoot root;
        root.write(std::format("sys/firmware/efi/efivars/{}", LinuxPlatformSecurity::SECURE_BOOT_VARIABLE), "\x06\x00\x00\x00\x00"sv);
        EXPECT_EQ(LinuxPlatformSecurity::readSecureBoot(root.path()), SecurityFeatureState::Off);
    }
    {
        const FixtureRoot root; // no /sys/firmware/efi: booted from a legacy BIOS
        EXPECT_EQ(LinuxPlatformSecurity::readSecureBoot(root.path()), SecurityFeatureState::NotSupported);
    }
    {
        const FixtureRoot root; // efivarfs mounted, but the firmware has no SecureBoot variable
        root.write("sys/firmware/efi/efivars/BootOrder-8be4df61-93ca-11d2-aa0d-00e098032b8c", "\x07\x00\x00\x00\x01\x00"sv);
        EXPECT_EQ(LinuxPlatformSecurity::readSecureBoot(root.path()), SecurityFeatureState::NotSupported);
    }
    {
        const FixtureRoot root; // UEFI, but efivarfs isn't mounted: can't tell
        std::filesystem::create_directories(root.path() / "sys/firmware/efi");
        EXPECT_EQ(LinuxPlatformSecurity::readSecureBoot(root.path()), SecurityFeatureState::Unknown);
    }
    {
        const FixtureRoot root; // the older sysfs interface: the value alone
        root.write(std::format("sys/firmware/efi/vars/{}/data", LinuxPlatformSecurity::SECURE_BOOT_VARIABLE), "\x01"sv);
        EXPECT_EQ(LinuxPlatformSecurity::readSecureBoot(root.path()), SecurityFeatureState::On);
    }
}

TEST(LinuxPlatformSecurityTest, NothingReadableLeavesEverythingUnknown)
{
    const FixtureRoot root; // none of the files exist, not even /sys/class
    PlatformSecurityInfo info;
    LinuxPlatformSecurity::readPlatformSecurityFacts(root.path(), info);
    EXPECT_TRUE(info.available);
    EXPECT_EQ(info.secureBoot, SecurityFeatureState::NotSupported);
    EXPECT_EQ(info.tpm, SecurityFeatureState::Unknown);
    EXPECT_FALSE(info.lsmRead);
    EXPECT_FALSE(info.selinuxEnforcing.has_value());
    EXPECT_FALSE(info.apparmorEnabled.has_value());
    EXPECT_TRUE(info.lockdown.empty());
    EXPECT_FALSE(info.vulnerabilitiesRead);

    std::filesystem::create_directories(root.path() / "sys/class"); // sysfs, but no TPM
    LinuxPlatformSecurity::readPlatformSecurityFacts(root.path(), info);
    EXPECT_EQ(info.tpm, SecurityFeatureState::NotSupported);
}

/// A /sys/block/dm-N in @p root (#2585): its dm/name, dm/uuid, dev and one slaves/ entry per @p slaves.
void writeDmDevice(const FixtureRoot& root,
                   std::string_view kernelName,
                   std::string_view name,
                   std::string_view uuid,
                   std::string_view device,
                   std::initializer_list<std::string_view> slaves)
{
    root.write(std::format("sys/block/{}/dm/name", kernelName), std::format("{}\n", name));
    root.write(std::format("sys/block/{}/dm/uuid", kernelName), std::format("{}\n", uuid));
    root.write(std::format("sys/block/{}/dev", kernelName), std::format("{}\n", device));
    for (const std::string_view slave : slaves)
    {
        root.write(std::format("sys/block/{}/slaves/{}", kernelName, slave), ""); // a symlink in sysfs
    }
}

TEST(LinuxPlatformSecurityTest, CryptTypeFromTheDeviceMapperUuid)
{
    EXPECT_EQ(LinuxPlatformSecurity::cryptType("CRYPT-LUKS2-0123456789abcdef0123456789abcdef-dm_crypt-0"), "LUKS2");
    EXPECT_EQ(LinuxPlatformSecurity::cryptType("CRYPT-LUKS1-0123456789abcdef0123456789abcdef-home"), "LUKS1");
    EXPECT_EQ(LinuxPlatformSecurity::cryptType("CRYPT-PLAIN-cryptswap"), "Plain");
    EXPECT_EQ(LinuxPlatformSecurity::cryptType("CRYPT-VERITY-0123-root"), ""); // integrity, not encryption
    EXPECT_EQ(LinuxPlatformSecurity::cryptType("LVM-abcdefABCDEF"), "");
    EXPECT_EQ(LinuxPlatformSecurity::cryptType(""), "");
}

// #2585: Ubuntu's "encrypt the disk" install: / on an LVM volume on a LUKS2 physical volume.
TEST(LinuxPlatformSecurityTest, LuksTwoRootOnLvm)
{
    const FixtureRoot root;
    root.write("sys/block/nvme0n1/dev", "259:0\n");
    writeDmDevice(root, "dm-0", "dm_crypt-0", "CRYPT-LUKS2-0123456789abcdef0123456789abcdef-dm_crypt-0", "252:0", {"nvme0n1p3"});
    writeDmDevice(root, "dm-1", "ubuntu--vg-ubuntu--lv", "LVM-abcdefABCDEF", "252:1", {"dm-0"});
    root.write("proc/self/mountinfo",
               "26 1 252:1 / / rw,relatime shared:1 - ext4 /dev/mapper/ubuntu--vg-ubuntu--lv rw\n"
               "22 26 0:21 / /proc rw,nosuid shared:12 - proc proc rw\n"
               "30 26 259:2 / /boot rw,relatime shared:5 - ext4 /dev/nvme0n1p2 rw\n"
               "31 30 259:1 / /boot/efi rw,relatime shared:6 - vfat /dev/nvme0n1p1 rw\n");

    PlatformSecurityInfo info;
    LinuxPlatformSecurity::readPlatformSecurityFacts(root.path(), info);
    EXPECT_TRUE(info.encryptedVolumesRead);
    ASSERT_EQ(info.encryptedVolumes.size(), 1U); // the LV isn't a volume of its own
    const EncryptedVolume& volume = info.encryptedVolumes[0];
    EXPECT_EQ(volume.name, "dm_crypt-0");
    EXPECT_EQ(volume.type, "LUKS2");
    EXPECT_EQ(volume.device, "nvme0n1p3");
    EXPECT_EQ(volume.mountPoints, std::vector<std::string>{"/"}); // through the LV; /boot isn't encrypted
}

// #2585: a LUKS1 /home straight on a partition, matched by its major:minor.
TEST(LinuxPlatformSecurityTest, LuksOneHome)
{
    const FixtureRoot root;
    writeDmDevice(root, "dm-0", "home_crypt", "CRYPT-LUKS1-0123456789abcdef0123456789abcdef-home_crypt", "253:0", {"sda2"});
    root.write("proc/self/mountinfo",
               "26 1 8:1 / / rw,relatime shared:1 - ext4 /dev/sda1 rw\n"
               "40 26 253:0 / /home rw,relatime shared:20 - ext4 /dev/dm-0 rw\n");

    bool read = false;
    const std::vector<EncryptedVolume> volumes = LinuxPlatformSecurity::readEncryptedVolumes(root.path(), read);
    EXPECT_TRUE(read);
    ASSERT_EQ(volumes.size(), 1U);
    EXPECT_EQ(volumes[0].type, "LUKS1");
    EXPECT_EQ(volumes[0].device, "sda2");
    EXPECT_EQ(volumes[0].mountPoints, std::vector<std::string>{"/home"}); // "/" on sda1 isn't
}

// #2585: plain dm-crypt: a btrfs /data, whose mountinfo names an anonymous device so only its
// /dev/mapper source matches (#2432), with two subvolumes; and an unmounted swap, in dm-N order.
TEST(LinuxPlatformSecurityTest, PlainCryptVolumes)
{
    const FixtureRoot root;
    writeDmDevice(root, "dm-10", "cryptswap", "CRYPT-PLAIN-cryptswap", "252:10", {"sda3"});
    writeDmDevice(root, "dm-2", "cryptdata", "CRYPT-PLAIN-cryptdata", "252:2", {"sdb"});
    root.write("proc/self/mountinfo",
               "26 1 8:1 / / rw,relatime shared:1 - ext4 /dev/sda1 rw\n"
               "41 26 0:45 /@data /data rw,relatime shared:21 - btrfs /dev/mapper/cryptdata rw,subvol=/@data\n"
               "42 41 0:45 /@snapshots /data/.snapshots rw,relatime shared:22 - btrfs /dev/mapper/cryptdata rw\n");

    bool read = false;
    const std::vector<EncryptedVolume> volumes = LinuxPlatformSecurity::readEncryptedVolumes(root.path(), read);
    EXPECT_TRUE(read);
    ASSERT_EQ(volumes.size(), 2U);
    EXPECT_EQ(volumes[0].name, "cryptdata"); // dm-2 before dm-10
    EXPECT_EQ(volumes[0].type, "Plain");
    EXPECT_EQ(volumes[0].device, "sdb");
    EXPECT_EQ(volumes[0].mountPoints, (std::vector<std::string>{"/data", "/data/.snapshots"}));
    EXPECT_EQ(volumes[1].name, "cryptswap");
    EXPECT_TRUE(volumes[1].mountPoints.empty()); // swap isn't mounted
}

// #2585: an LVM volume with no crypt device under it isn't encrypted; read, and none.
TEST(LinuxPlatformSecurityTest, LvmWithoutCryptIsNotEncrypted)
{
    const FixtureRoot root;
    writeDmDevice(root, "dm-0", "fedora-root", "LVM-abcdefABCDEF", "253:0", {"sda2"});
    root.write("proc/self/mountinfo", "26 1 253:0 / / rw,relatime shared:1 - xfs /dev/mapper/fedora-root rw\n");

    bool read = false;
    EXPECT_TRUE(LinuxPlatformSecurity::readEncryptedVolumes(root.path(), read).empty());
    EXPECT_TRUE(read);
}

// #2585: no device-mapper devices at all is "none"; no /sys/block is unknown, not "none".
TEST(LinuxPlatformSecurityTest, NoDmDevicesAndNoSysBlock)
{
    {
        const FixtureRoot root;
        root.write("sys/block/nvme0n1/dev", "259:0\n");
        bool read = false;
        EXPECT_TRUE(LinuxPlatformSecurity::readEncryptedVolumes(root.path(), read).empty());
        EXPECT_TRUE(read);
    }
    {
        const FixtureRoot root; // sysfs not mounted, or /sys/block unreadable
        PlatformSecurityInfo info;
        LinuxPlatformSecurity::readPlatformSecurityFacts(root.path(), info);
        EXPECT_FALSE(info.encryptedVolumesRead);
        EXPECT_TRUE(info.encryptedVolumes.empty());
    }
}

TEST(LinuxSensorsTest, ParsesValuesAndChannels)
{
    EXPECT_EQ(LinuxSensors::parseSysfsInteger("45000\n"), std::optional<std::int64_t>(45000));
    EXPECT_EQ(LinuxSensors::parseSysfsInteger("-5000"), std::optional<std::int64_t>(-5000));
    EXPECT_FALSE(LinuxSensors::parseSysfsInteger("").has_value());
    EXPECT_FALSE(LinuxSensors::parseSysfsInteger("12a").has_value());
    const LinuxSensors::InputFamily& temp = LinuxSensors::INPUT_FAMILIES[0];
    EXPECT_EQ(LinuxSensors::inputChannel("temp3_input", temp), std::optional<unsigned>(3));
    EXPECT_FALSE(LinuxSensors::inputChannel("temp3_label", temp).has_value());
    EXPECT_FALSE(LinuxSensors::inputChannel("temp_input", temp).has_value());
    EXPECT_FALSE(LinuxSensors::inputChannel("tempX_input", temp).has_value());
}

TEST(LinuxSensorsTest, ReadsChipsAndThermalZonesUnderARoot)
{
    const FixtureRoot root;
    // A CPU package sensor with thresholds, and a core without.
    root.write("sys/class/hwmon/hwmon2/name", "coretemp\n");
    root.write("sys/class/hwmon/hwmon2/temp1_input", "52000\n");
    root.write("sys/class/hwmon/hwmon2/temp1_label", "Package id 0\n");
    root.write("sys/class/hwmon/hwmon2/temp1_max", "100000\n");
    root.write("sys/class/hwmon/hwmon2/temp1_crit", "105000\n");
    root.write("sys/class/hwmon/hwmon2/temp2_input", "48000\n");
    // A board chip: a fan, a voltage, a disconnected fan (unreadable input), and power in both forms.
    root.write("sys/class/hwmon/hwmon0/name", "nct6798\n");
    root.write("sys/class/hwmon/hwmon0/fan1_input", "1180\n");
    root.write("sys/class/hwmon/hwmon0/fan2_input", "");
    root.write("sys/class/hwmon/hwmon0/in0_input", "12180\n");
    root.write("sys/class/hwmon/hwmon0/in0_label", "+12V\n");
    root.write("sys/class/hwmon/hwmon0/power1_input", "15200000\n");
    root.write("sys/class/hwmon/hwmon0/power1_average", "15000000\n");
    root.write("sys/class/hwmon/hwmon0/curr1_input", "1200\n");
    // Two NVMe drives, numbered in hwmon order, and an AC adapter with nothing to read.
    root.write("sys/class/hwmon/hwmon3/name", "nvme\n");
    root.write("sys/class/hwmon/hwmon3/temp1_input", "38850\n");
    root.write("sys/class/hwmon/hwmon4/name", "nvme\n");
    root.write("sys/class/hwmon/hwmon4/temp1_input", "41850\n");
    root.write("sys/class/hwmon/hwmon1/name", "AC\n");
    // Thermal zones: acpitz is also hwmon5, so only x86_pkg_temp is added.
    root.write("sys/class/hwmon/hwmon5/name", "acpitz\n");
    root.write("sys/class/hwmon/hwmon5/temp1_input", "27800\n");
    root.write("sys/class/thermal/thermal_zone0/type", "acpitz\n");
    root.write("sys/class/thermal/thermal_zone0/temp", "27800\n");
    root.write("sys/class/thermal/thermal_zone1/type", "x86_pkg_temp\n");
    root.write("sys/class/thermal/thermal_zone1/temp", "52000\n");
    root.write("sys/class/thermal/cooling_device0/type", "Processor\n");

    SensorsInfo info;
    LinuxSensors::readSensorFacts(root.path(), info);
    EXPECT_TRUE(info.available);
    EXPECT_TRUE(info.listed);
    ASSERT_EQ(info.devices.size(), 6U);
    EXPECT_EQ(info.devices[0].name, "nct6798"); // hwmon0; hwmon1 (AC) has nothing to read
    ASSERT_EQ(info.devices[0].readings.size(), 4U);
    EXPECT_EQ(info.devices[0].readings[0].kind, SensorKind::Fan); // kind order: temperature, fan, voltage, current, power
    EXPECT_EQ(info.devices[0].readings[0].label, "fan1");
    EXPECT_DOUBLE_EQ(info.devices[0].readings[0].value, 1180.0);
    EXPECT_EQ(info.devices[0].readings[1].label, "+12V");
    EXPECT_DOUBLE_EQ(info.devices[0].readings[1].value, 12.18);
    EXPECT_EQ(info.devices[0].readings[2].kind, SensorKind::Current);
    EXPECT_DOUBLE_EQ(info.devices[0].readings[2].value, 1.2);
    EXPECT_EQ(info.devices[0].readings[3].kind, SensorKind::Power);
    EXPECT_DOUBLE_EQ(info.devices[0].readings[3].value, 15.2); // _input preferred over _average

    EXPECT_EQ(info.devices[1].name, "coretemp");
    ASSERT_EQ(info.devices[1].readings.size(), 2U);
    EXPECT_EQ(info.devices[1].readings[0].label, "Package id 0");
    EXPECT_DOUBLE_EQ(info.devices[1].readings[0].value, 52.0);
    EXPECT_EQ(info.devices[1].readings[0].high, std::optional<double>(100.0));
    EXPECT_EQ(info.devices[1].readings[0].critical, std::optional<double>(105.0));
    EXPECT_EQ(info.devices[1].readings[1].label, "temp2");
    EXPECT_FALSE(info.devices[1].readings[1].high.has_value());

    EXPECT_EQ(info.devices[2].name, "nvme");
    EXPECT_EQ(info.devices[3].name, "nvme #2");
    EXPECT_EQ(info.devices[4].name, "acpitz");
    EXPECT_EQ(info.devices[5].name, "Thermal zones");
    ASSERT_EQ(info.devices[5].readings.size(), 1U);
    EXPECT_EQ(info.devices[5].readings[0].label, "x86_pkg_temp");
}

// #4876: each chip says what it is part of, so its sensors can be shown with their component: a GPU's own
// hwmon by its PCI function and class, a disk's by the block devices whose device holds it, a battery's by its
// power supply's type; and each processor's package and core id, for per-core temperatures.
TEST(LinuxSensorsTest, LinksChipsToTheirComponents)
{
    const FixtureRoot root;
#ifndef _WIN32 // a PCI address's colons aren't allowed in a Windows path, and a symlink needs privileges there
    // amdgpu's hwmon: its device link names the PCI function, whose class is a display controller.
    root.write("sys/devices/pci0000:00/0000:03:00.0/class", "0x030000\n");
    root.write("sys/class/hwmon/hwmon4/name", "amdgpu\n");
    root.write("sys/class/hwmon/hwmon4/temp1_input", "45000\n");
    root.write("sys/class/hwmon/hwmon4/temp1_label", "edge\n");
    std::filesystem::create_directory_symlink(root.path() / "sys/devices/pci0000:00/0000:03:00.0",
                                              root.path() / "sys/class/hwmon/hwmon4/device");
    constexpr std::size_t GPU_DEVICES = 1;
#else
    constexpr std::size_t GPU_DEVICES = 0;
#endif
    // An NVMe controller's hwmon, under its namespace's device; and drivetemp's, under device/hwmon.
    root.write("sys/class/hwmon/hwmon2/name", "nvme\n");
    root.write("sys/class/hwmon/hwmon2/temp1_input", "41850\n");
    root.write("sys/block/nvme0n1/device/hwmon2/name", "nvme\n");
    root.write("sys/class/hwmon/hwmon5/name", "drivetemp\n");
    root.write("sys/class/hwmon/hwmon5/temp1_input", "35000\n");
    root.write("sys/block/sda/device/hwmon/hwmon5/name", "drivetemp\n");
    // A laptop battery's hwmon, and a USB-C source's, which isn't a battery.
    root.write("sys/class/hwmon/hwmon1/name", "BAT0\n");
    root.write("sys/class/hwmon/hwmon1/temp1_input", "30600\n");
    root.write("sys/class/hwmon/hwmon1/device/type", "Battery\n");
    root.write("sys/class/hwmon/hwmon3/name", "ucsi_source_psy_USBC000:001\n");
    root.write("sys/class/hwmon/hwmon3/in0_input", "15000\n");
    root.write("sys/class/hwmon/hwmon3/device/type", "USB\n");
    // A wireless mouse's battery: scope "Device", not the system's, so its sensors stay on the System tab.
    root.write("sys/class/hwmon/hwmon6/name", "hidpp_battery_0\n");
    root.write("sys/class/hwmon/hwmon6/in0_input", "3900\n");
    root.write("sys/class/hwmon/hwmon6/device/type", "Battery\n");
    root.write("sys/class/hwmon/hwmon6/device/scope", "Device\n");
    // Two processors of core 4, and one of core 8, in package 0; cpu3 is offline (no topology).
    for (const auto& [cpu, core] : {std::pair{"cpu0", "4"}, std::pair{"cpu1", "4"}, std::pair{"cpu2", "8"}})
    {
        root.write(std::format("sys/devices/system/cpu/{}/topology/physical_package_id", cpu), "0\n");
        root.write(std::format("sys/devices/system/cpu/{}/topology/core_id", cpu), std::format("{}\n", core));
    }
    root.write("sys/devices/system/cpu/cpu3/online", "0\n");
    root.write("sys/devices/system/cpu/cpufreq/boost", "1\n");
    root.write("sys/class/thermal/thermal_zone0/type", "x86_pkg_temp\n");
    root.write("sys/class/thermal/thermal_zone0/temp", "52000\n");

    SensorsInfo info;
    LinuxSensors::readSensorFacts(root.path(), info);
    ASSERT_EQ(info.devices.size(), 6U + GPU_DEVICES);
    const auto device = [&info](std::string_view name) -> const SensorDevice&
    {
        const auto it = std::ranges::find(info.devices, name, &SensorDevice::name);
        EXPECT_NE(it, info.devices.end()) << name;
        return *it;
    };
    EXPECT_EQ(device("BAT0").links.driver, "BAT0");
    EXPECT_TRUE(device("BAT0").links.battery);
    EXPECT_TRUE(device("BAT0").links.pciAddress.empty());
    EXPECT_FALSE(device("ucsi_source_psy_USBC000:001").links.battery);
    EXPECT_FALSE(device("hidpp_battery_0").links.battery);
    EXPECT_EQ(device("nvme").links.disks, std::vector<std::string>{"nvme0n1"});
    EXPECT_TRUE(device("nvme").links.pciAddress.empty());
    EXPECT_EQ(device("drivetemp").links.disks, std::vector<std::string>{"sda"});
#ifndef _WIN32
    EXPECT_EQ(device("amdgpu").links.pciAddress, "0000:03:00.0");
    EXPECT_EQ(device("amdgpu").links.pciClass, 0x030000U);
    EXPECT_TRUE(device("amdgpu").links.disks.empty());
#endif
    EXPECT_EQ(device("Thermal zones").links.driver, "thermal");

    ASSERT_EQ(info.cpus.size(), 3U);
    EXPECT_EQ(info.cpus[0].cpu, 0U);
    EXPECT_EQ(info.cpus[0].core, 4U);
    EXPECT_EQ(info.cpus[1].cpu, 1U);
    EXPECT_EQ(info.cpus[1].core, 4U);
    EXPECT_EQ(info.cpus[2].cpu, 2U);
    EXPECT_EQ(info.cpus[2].core, 8U);
    EXPECT_EQ(info.cpus[2].package, 0U);
}

// The links are read once and kept (#4876): a chip they don't know (one hotplugged since) is what has them read again.
TEST(LinuxSensorsTest, KeptLinksCoverOnlyTheChipsTheyWereReadWith)
{
    const FixtureRoot root;
    root.write("sys/class/hwmon/hwmon2/name", "nvme\n");
    root.write("sys/class/hwmon/hwmon2/temp1_input", "41850\n");
    root.write("sys/block/nvme0n1/device/hwmon2/name", "nvme\n");
    const LinuxSensors::SensorLinkFacts links = LinuxSensors::readSensorLinkFacts(root.path());

    EXPECT_TRUE(LinuxSensors::linksCover(links, LinuxSensors::hwmonChipDirs(root.path()).value()));
    SensorsInfo info;
    LinuxSensors::readSensorFacts(root.path(), info, links);
    ASSERT_EQ(info.devices.size(), 1U);
    EXPECT_EQ(info.devices[0].links.disks, std::vector<std::string>{"nvme0n1"});

#ifndef _WIN32 // a symlink needs privileges on Windows
    // The same hwmonN number reused by another chip (the drive unplugged, a GPU's chip in its place): its device
    // link points elsewhere, so the kept links don't cover it.
    const FixtureRoot reused;
    reused.write("sys/class/hwmon/hwmon2/name", "nvme\n");
    std::filesystem::create_directory_symlink(reused.path() / "sys/devices/nvme0", reused.path() / "sys/class/hwmon/hwmon2/device");
    reused.write("sys/devices/nvme0/class", "0x010802\n");
    const LinuxSensors::SensorLinkFacts before = LinuxSensors::readSensorLinkFacts(reused.path());
    EXPECT_TRUE(LinuxSensors::linksCover(before, LinuxSensors::hwmonChipDirs(reused.path()).value()));
    std::filesystem::remove(reused.path() / "sys/class/hwmon/hwmon2/device");
    reused.write("sys/devices/gpu0/class", "0x030000\n");
    std::filesystem::create_directory_symlink(reused.path() / "sys/devices/gpu0", reused.path() / "sys/class/hwmon/hwmon2/device");
    EXPECT_FALSE(LinuxSensors::linksCover(before, LinuxSensors::hwmonChipDirs(reused.path()).value()));
#endif

    // A second drive plugged in: its chip isn't in the kept links, so the probe reads them again.
    root.write("sys/class/hwmon/hwmon7/name", "drivetemp\n");
    root.write("sys/class/hwmon/hwmon7/temp1_input", "35000\n");
    EXPECT_FALSE(LinuxSensors::linksCover(links, LinuxSensors::hwmonChipDirs(root.path()).value()));
}

// #5224: the probe lists /sys/class/hwmon once a sample and hands that list to readSensorFacts(); without one (the
// directory can't be listed) the sensors are unlisted.
TEST(LinuxSensorsTest, ReadSensorFactsReadsTheChipListItIsGiven)
{
    const FixtureRoot root;
    root.write("sys/class/hwmon/hwmon2/name", "nvme\n");
    root.write("sys/class/hwmon/hwmon2/temp1_input", "41850\n");
    const LinuxSensors::SensorLinkFacts links = LinuxSensors::readSensorLinkFacts(root.path());
    const std::optional<LinuxSensors::HwmonChipDirs> chips = LinuxSensors::hwmonChipDirs(root.path());
    ASSERT_TRUE(chips.has_value());
    ASSERT_EQ(chips->size(), 1U);

    root.write("sys/class/hwmon/hwmon5/name", "drivetemp\n"); // added after the list was taken
    root.write("sys/class/hwmon/hwmon5/temp1_input", "35000\n");
    SensorsInfo info;
    LinuxSensors::readSensorFacts(root.path(), info, links, chips);
    EXPECT_TRUE(info.listed);
    ASSERT_EQ(info.devices.size(), 1U) << "only the chips in the list given, not a fresh listing";
    EXPECT_EQ(info.devices[0].id, "hwmon2");

    // The links read from the same list: a chip added after it isn't in them either (#5269 review).
    const LinuxSensors::SensorLinkFacts fromList = LinuxSensors::readSensorLinkFacts(root.path(), LinuxSensors::chipSpan(chips));
    EXPECT_EQ(fromList.hwmonPci.size(), 1U);
    EXPECT_TRUE(fromList.hwmonPci.contains("hwmon2"));

    SensorsInfo unlisted;
    LinuxSensors::readSensorFacts(root.path(), unlisted, links, std::nullopt);
    EXPECT_FALSE(unlisted.listed);
    EXPECT_TRUE(unlisted.devices.empty());
    EXPECT_FALSE(LinuxSensors::hwmonChipDirs(root.path() / "nothing").has_value());
}

// #5224: the hwmon link helpers say "none" with an empty optional, so a real PCI class of 0 (a pre-2.0
// "unclassified" function) isn't taken for unread.
TEST(LinuxSensorsTest, HwmonLinkHelpersReturnNoneRatherThanASentinel)
{
    const FixtureRoot root;
    root.write("sys/class/hwmon/hwmon1/name", "x\n");
    EXPECT_EQ(LinuxSensors::hwmonDeviceTarget(root.path() / "sys/class/hwmon/hwmon1"), std::nullopt) << "no device link";
    EXPECT_EQ(LinuxSensors::hwmonPciClass(root.path() / "sys/class/hwmon/hwmon1"), std::nullopt) << "no class file";
    root.write("sys/class/hwmon/hwmon1/device/class", "0x000000\n");
    EXPECT_EQ(LinuxSensors::hwmonPciClass(root.path() / "sys/class/hwmon/hwmon1"), std::optional<std::uint32_t>{0U});
    root.write("sys/class/hwmon/hwmon1/device/class", "junk\n");
    EXPECT_EQ(LinuxSensors::hwmonPciClass(root.path() / "sys/class/hwmon/hwmon1"), std::nullopt);
    root.write("sys/class/hwmon/hwmon1/device/class", "0x100000000\n");
    EXPECT_EQ(LinuxSensors::hwmonPciClass(root.path() / "sys/class/hwmon/hwmon1"), std::nullopt) << "too big for a class";

    EXPECT_EQ(LinuxSensors::hwmonPciAddress("../../../0000:03:00.0"), std::optional<std::string>{"0000:03:00.0"});
    EXPECT_EQ(LinuxSensors::hwmonPciAddress("../../nvme0"), std::nullopt) << "not a PCI function";
}

TEST(LinuxSensorsTest, PciAddressShape)
{
    EXPECT_TRUE(LinuxSensors::isPciAddress("0000:03:00.0"));
    EXPECT_TRUE(LinuxSensors::isPciAddress("10000:e1:00.0")); // a VMD domain is five digits
    EXPECT_FALSE(LinuxSensors::isPciAddress("000:03:00.0"));
    EXPECT_FALSE(LinuxSensors::isPciAddress("nvme0"));
    EXPECT_FALSE(LinuxSensors::isPciAddress("0000:03:00:0"));
    EXPECT_FALSE(LinuxSensors::isPciAddress("0000:0g:00.0"));
}

// #2445: a zone's hwmon chip is named after its type with '-' made '_' (thermal_hwmon.c), so a Raspberry
// Pi's cpu-thermal zone is the cpu_thermal chip, not a second reading.
TEST(LinuxSensorsTest, AZoneWhoseTypeHasADashIsNotListedAgainBesideItsHwmonChip)
{
    const FixtureRoot root;
    root.write("sys/class/hwmon/hwmon0/name", "cpu_thermal\n");
    root.write("sys/class/hwmon/hwmon0/temp1_input", "48686\n");
    root.write("sys/class/thermal/thermal_zone0/type", "cpu-thermal\n");
    root.write("sys/class/thermal/thermal_zone0/temp", "48686\n");
    root.write("sys/class/thermal/thermal_zone1/type", "soc-dram\n"); // no chip of its own
    root.write("sys/class/thermal/thermal_zone1/temp", "41000\n");

    SensorsInfo info;
    LinuxSensors::readSensorFacts(root.path(), info);
    ASSERT_EQ(info.devices.size(), 2U);
    EXPECT_EQ(info.devices[0].name, "cpu_thermal");
    EXPECT_EQ(info.devices[1].name, "Thermal zones");
    ASSERT_EQ(info.devices[1].readings.size(), 1U);
    EXPECT_EQ(info.devices[1].readings[0].label, "soc-dram");
}

// #2340: channels that share a label (two zones of one type; a voltage and a current both "VDD_IN") each
// carry their own identity, and a chip is identified by its hwmon directory, not its "#2" name.
TEST(LinuxSensorsTest, RepeatedLabelsKeepTheirOwnIdentity)
{
    const FixtureRoot root;
    root.write("sys/class/hwmon/hwmon0/name", "fixture-chip\n");
    root.write("sys/class/hwmon/hwmon0/in1_input", "12000\n");
    root.write("sys/class/hwmon/hwmon0/in1_label", "VDD_IN\n");
    root.write("sys/class/hwmon/hwmon0/curr1_input", "2000\n");
    root.write("sys/class/hwmon/hwmon0/curr1_label", "VDD_IN\n");
    root.write("sys/class/hwmon/hwmon3/name", "fixture-chip\n");
    root.write("sys/class/hwmon/hwmon3/temp1_input", "30000\n");
    root.write("sys/class/thermal/thermal_zone0/type", "acpitz\n");
    root.write("sys/class/thermal/thermal_zone0/temp", "40000\n");
    root.write("sys/class/thermal/thermal_zone1/type", "acpitz\n");
    root.write("sys/class/thermal/thermal_zone1/temp", "70000\n");

    SensorsInfo info;
    LinuxSensors::readSensorFacts(root.path(), info);
    ASSERT_EQ(info.devices.size(), 3U);
    EXPECT_EQ(info.devices[0].id, "hwmon0");
    ASSERT_EQ(info.devices[0].readings.size(), 2U);
    EXPECT_EQ(info.devices[0].readings[0].label, "VDD_IN");
    EXPECT_EQ(info.devices[0].readings[0].id, "in1");
    EXPECT_EQ(info.devices[0].readings[1].label, "VDD_IN");
    EXPECT_EQ(info.devices[0].readings[1].id, "curr1");
    EXPECT_EQ(info.devices[1].name, "fixture-chip #2");
    EXPECT_EQ(info.devices[1].id, "hwmon3");
    EXPECT_EQ(info.devices[1].readings[0].id, "temp1"); // the default label's channel name
    EXPECT_EQ(info.devices[2].id, "thermal");
    ASSERT_EQ(info.devices[2].readings.size(), 2U);
    EXPECT_EQ(info.devices[2].readings[0].label, "acpitz");
    EXPECT_EQ(info.devices[2].readings[0].id, "thermal_zone0");
    EXPECT_DOUBLE_EQ(info.devices[2].readings[0].value, 40.0);
    EXPECT_EQ(info.devices[2].readings[1].label, "acpitz");
    EXPECT_EQ(info.devices[2].readings[1].id, "thermal_zone1");
    EXPECT_DOUBLE_EQ(info.devices[2].readings[1].value, 70.0);
}

TEST(LinuxSensorsTest, NoSensorsAndNoSysfs)
{
    {
        const FixtureRoot root;
        std::filesystem::create_directories(root.path() / "sys/class/hwmon"); // listed, but empty (a VM)
        SensorsInfo info;
        LinuxSensors::readSensorFacts(root.path(), info);
        EXPECT_TRUE(info.listed);
        EXPECT_TRUE(info.devices.empty());
    }
    {
        const FixtureRoot root; // no /sys at all
        SensorsInfo info;
        LinuxSensors::readSensorFacts(root.path(), info);
        EXPECT_TRUE(info.available);
        EXPECT_FALSE(info.listed);
        EXPECT_TRUE(info.devices.empty());
    }
}

TEST(LinuxNetworkAdaptersTest, FormatsAddresses)
{
    EXPECT_EQ(LinuxNetworkAdapters::formatRouteIpv4("0101A8C0"), "192.168.1.1");
    EXPECT_EQ(LinuxNetworkAdapters::formatRouteIpv4("00000000"), "0.0.0.0");
    EXPECT_EQ(LinuxNetworkAdapters::formatRouteIpv4("0101A8"), "");
    EXPECT_EQ(LinuxNetworkAdapters::formatIpv6Hex("fe800000000000001c2a3bfffe4d5e6f"), "fe80::1c2a:3bff:fe4d:5e6f");
    EXPECT_EQ(LinuxNetworkAdapters::formatIpv6Hex("00000000000000000000000000000001"), "::1");
    EXPECT_EQ(LinuxNetworkAdapters::formatIpv6Hex("20010db8000000010000000000000001"), "2001:db8:0:1::1");      // longest zero run
    EXPECT_EQ(LinuxNetworkAdapters::formatIpv6Hex("20010db8000100000001000100010001"), "2001:db8:1:0:1:1:1:1"); // one zero group stays
    EXPECT_EQ(LinuxNetworkAdapters::formatIpv6Hex("20010db8000000000001000000000001"), "2001:db8::1:0:0:1");    // first run on a tie
    EXPECT_EQ(LinuxNetworkAdapters::formatIpv6Hex("xyz"), "");
}

TEST(LinuxNetworkAdaptersTest, ParsesRoutesResolvConfAndWireless)
{
    constexpr std::string_view ROUTE = "Iface\tDestination\tGateway \tFlags\tRefCnt\tUse\tMetric\tMask\t\tMTU\tWindow\tIRTT\n"
                                       "wlan0\t00000000\t0101A8C0\t0003\t0\t0\t600\t00000000\t0\t0\t0\n"
                                       "eth0\t00000000\t0100A8C0\t0003\t0\t0\t100\t00000000\t0\t0\t0\n"
                                       "eth0\t0000A8C0\t00000000\t0001\t0\t0\t100\t00FFFFFF\t0\t0\t0\n";
    EXPECT_EQ(LinuxNetworkAdapters::parseDefaultRouteV4(ROUTE),
              (std::pair<std::string, std::string>{"192.168.0.1", "eth0"})); // lowest metric
    EXPECT_EQ(LinuxNetworkAdapters::parseDefaultRouteV4("Iface Destination Gateway\n"), (std::pair<std::string, std::string>{}));

    constexpr std::string_view ROUTE6 = "00000000000000000000000000000000 00 00000000000000000000000000000000 00 "
                                        "fe800000000000000000000000000001 00000400 00000001 00000000 00450003   eth0\n"
                                        "fe800000000000000000000000000000 40 00000000000000000000000000000000 00 "
                                        "00000000000000000000000000000000 00000100 00000001 00000000 00000001   eth0\n";
    EXPECT_EQ(LinuxNetworkAdapters::parseDefaultRouteV6(ROUTE6), (std::pair<std::string, std::string>{"fe80::1", "eth0"}));

    const LinuxNetworkAdapters::ResolverConfig config = LinuxNetworkAdapters::parseResolvConf(
        "# comment\nnameserver 1.1.1.1\nnameserver 2606:4700:4700::1111\nsearch lan example.com\noptions edns0\n");
    EXPECT_EQ(config.servers, (std::vector<std::string>{"1.1.1.1", "2606:4700:4700::1111"}));
    EXPECT_EQ(config.searchDomains, (std::vector<std::string>{"lan", "example.com"}));

    constexpr std::string_view WIRELESS = "Inter-| sta-|   Quality        |   Discarded packets               | Missed | WE\n"
                                          " face | tus | link level noise |  nwid  crypt   frag  retry   misc | beacon | 22\n"
                                          "wlp3s0: 0000   54.  -56.  -256        0      0      0      0      0        0\n";
    EXPECT_EQ(LinuxNetworkAdapters::parseWirelessLevel(WIRELESS, "wlp3s0"), std::optional<int>(-56));
    EXPECT_FALSE(LinuxNetworkAdapters::parseWirelessLevel(WIRELESS, "wlp3").has_value());
    EXPECT_FALSE(LinuxNetworkAdapters::parseWirelessLevel("wlan0: 0000 54. 0. 0\n", "wlan0").has_value()); // quality only
}

std::vector<LinuxNetworkAdapters::ListedAddress> fixtureAddresses()
{
    return {
        {.adapter = "eth0", .address = {.address = "fe80::1c2a:3bff:fe4d:5e6f", .prefix = 64, .v6 = true}},
        {.adapter = "eth0", .address = {.address = "192.168.0.20", .prefix = 24, .v6 = false}},
        {.adapter = "lo", .address = {.address = "127.0.0.1", .prefix = 8, .v6 = false}},
        {.adapter = "gone0", .address = {.address = "10.0.0.1", .prefix = 8, .v6 = false}}, // no /sys entry: dropped
    };
}

TEST(LinuxNetworkAdaptersTest, ReadsTheFactsUnderARoot)
{
    const FixtureRoot root;
    root.write("sys/class/net/lo/address", "00:00:00:00:00:00\n");
    root.write("sys/class/net/eth0/address", "a4:5e:60:12:34:56\n");
    root.write("sys/class/net/eth0/mtu", "1500\n");
    root.write("sys/class/net/eth0/operstate", "up\n");
    root.write("sys/class/net/wlp3s0/address", "3c:22:fb:00:11:22\n");
    root.write("sys/class/net/wlp3s0/mtu", "1500\n");
    root.write("sys/class/net/wlp3s0/operstate", "dormant\n");
    std::filesystem::create_directories(root.path() / "sys/class/net/wlp3s0/wireless");
    std::filesystem::create_directories(root.path() / "sys/bus/pci/drivers/e1000e");
    std::filesystem::create_directories(root.path() / "sys/class/net/eth0/device");
    // The driver link, where the file system allows one (Windows needs Developer Mode or elevation, #1643).
    std::error_code linkError;
    std::filesystem::create_directory_symlink(
        root.path() / "sys/bus/pci/drivers/e1000e", root.path() / "sys/class/net/eth0/device/driver", linkError);
    root.write("proc/net/wireless", "Inter-| sta-|\n face | tus |\nwlp3s0: 0000   54.  -61.  -256 0 0 0 0 0 0\n");
    root.write("proc/net/route",
               "Iface\tDestination\tGateway\tFlags\tRefCnt\tUse\tMetric\tMask\neth0\t00000000\t0100A8C0\t0003\t0\t0\t100\t00000000\n");
    root.write("etc/resolv.conf", "nameserver 127.0.0.53\nsearch lan\n");
    root.write("run/systemd/resolve/resolv.conf", "nameserver 192.168.0.1\nnameserver 1.1.1.1\nsearch lan\n");

    NetworkAdaptersInfo info;
    LinuxNetworkAdapters::readNetworkAdapterFacts(root.path(), info, &fixtureAddresses);
    EXPECT_TRUE(info.available);
    EXPECT_TRUE(info.listed);
    ASSERT_EQ(info.adapters.size(), 2U); // lo left out
    const NetworkAdapter& eth0 = info.adapters[0];
    EXPECT_EQ(eth0.name, "eth0");
    EXPECT_EQ(eth0.mac, "a4:5e:60:12:34:56");
    EXPECT_EQ(eth0.mtu, 1500U);
    EXPECT_TRUE(eth0.up);
    EXPECT_EQ(eth0.driver, linkError ? "" : "e1000e");
    EXPECT_FALSE(eth0.wireless);
    EXPECT_EQ(eth0.addresses.size(), 2U);
    const NetworkAdapter& wifi = info.adapters[1];
    EXPECT_TRUE(wifi.wireless);
    EXPECT_FALSE(wifi.up);
    EXPECT_EQ(wifi.wifiSignalDbm, std::optional<int>(-61));
    EXPECT_EQ(info.gatewayV4, "192.168.0.1");
    EXPECT_EQ(info.gatewayV4Adapter, "eth0");
    EXPECT_TRUE(info.gatewayV6.empty());
    EXPECT_TRUE(info.dnsRead);
    EXPECT_EQ(info.dnsServers, (std::vector<std::string>{"192.168.0.1", "1.1.1.1"})); // resolved's upstream file, not the stub
    EXPECT_FALSE(info.dnsIsLocalStub);
    EXPECT_EQ(info.searchDomains, (std::vector<std::string>{"lan"}));
}

// #2591: each adapter's own gateways (IPv4 then IPv6, by metric), its hardware from udev's hwdata names,
// and whether DHCP configures it.
TEST(LinuxNetworkAdaptersTest, ReadsEachAdaptersGatewaysHardwareAndDhcp)
{
    const FixtureRoot root;
    root.write("sys/class/net/eth0/ifindex", "2\n");
    root.write("sys/class/net/wlan0/ifindex", "3\n");
    root.write("sys/class/net/usb0/ifindex", "4\n");
    root.write("run/udev/data/n2",
               "I:12\nE:ID_VENDOR_FROM_DATABASE=Intel Corporation\nE:ID_MODEL_FROM_DATABASE=Ethernet Connection I219-V\n");
    root.write("run/udev/data/n3",
               "E:ID_VENDOR_FROM_DATABASE=Intel Corporation\nE:ID_MODEL_FROM_DATABASE=Intel Corporation Wi-Fi 6 AX201\n");
    root.write("proc/net/route",
               "Iface\tDestination\tGateway\tFlags\tRefCnt\tUse\tMetric\tMask\n"
               "wlan0\t00000000\t0101A8C0\t0003\t0\t0\t600\t00000000\n"
               "eth0\t00000000\t0100A8C0\t0003\t0\t0\t100\t00000000\n"
               "eth0\t00000000\t0200A8C0\t0003\t0\t0\t50\t00000000\n"
               "eth0\t0000A8C0\t00000000\t0001\t0\t0\t100\t00FFFFFF\n");
    root.write("proc/net/ipv6_route",
               "00000000000000000000000000000000 00 00000000000000000000000000000000 00 fe800000000000000000000000000001 00000400 00000001 "
               "00000000 00000003 eth0\n");
    const auto addresses = []
    {
        return std::vector<LinuxNetworkAdapters::ListedAddress>{
            {.adapter = "eth0", .address = {.address = "192.168.0.20", .prefix = 24, .v6 = false}},
            {.adapter = "usb0", .address = {.address = "fe80::1", .prefix = 64, .v6 = true}},
        };
    };
    const LinuxNetworkAdapters::DhcpLeaseReader networkManager = [](const std::string& adapter)
    {
        LinuxNetworkAdapters::DhcpLeaseRead read;
        read.dhcp = adapter == "wlan0"; // eth0 static; usb0 not up (no IPv4 address), so not "static"
        return read;
    };
    NetworkAdaptersInfo info;
    LinuxNetworkAdapters::readNetworkAdapterFacts(
        root.path(), info, addresses, {.wifiLink = {}, .linkDns = {}, .dhcpLease = networkManager, .networkdLease = {}, .wifiStation = {}});
    ASSERT_EQ(info.adapters.size(), 3U);
    const NetworkAdapter& eth0 = info.adapters[0];
    EXPECT_EQ(eth0.gateways, (std::vector<std::string>{"192.168.0.2", "192.168.0.1", "fe80::1"}));
    EXPECT_EQ(eth0.description, "Intel Corporation Ethernet Connection I219-V");
    EXPECT_EQ(eth0.dhcpEnabled, false);
    const NetworkAdapter& usb0 = info.adapters[1];
    EXPECT_TRUE(usb0.gateways.empty());
    EXPECT_TRUE(usb0.description.empty()) << "no udev entry";
    EXPECT_FALSE(usb0.dhcpEnabled.has_value());
    const NetworkAdapter& wlan0 = info.adapters[2];
    EXPECT_EQ(wlan0.gateways, (std::vector<std::string>{"192.168.1.1"}));
    EXPECT_EQ(wlan0.description, "Intel Corporation Wi-Fi 6 AX201") << "the model already names the vendor";
    EXPECT_EQ(wlan0.dhcpEnabled, true);
    EXPECT_EQ(info.gatewayV4, "192.168.0.2"); // the lowest metric overall
    EXPECT_EQ(info.gatewayV4Adapter, "eth0");
}

// #2591: a connected Wi-Fi adapter's standard and receive rate come from nl80211, by interface index.
TEST(LinuxNetworkAdaptersTest, TheStationReaderAddsTheStandardAndTheReceiveRate)
{
    const FixtureRoot root;
    root.write("sys/class/net/wlan0/ifindex", "3\n");
    std::filesystem::create_directories(root.path() / "sys/class/net/wlan0/wireless");
    const LinuxNetworkAdapters::WifiLinkReader link = [](const std::string&)
    {
        WifiLink wifi;
        wifi.ssid = "home";
        wifi.frequencyMhz = 5180;
        return LinuxNetworkAdapters::WifiLinkRead{.link = wifi, .error = {}};
    };
    std::vector<int> asked;
    const LinuxNetworkAdapters::WifiStationReader station = [&asked](int ifindex)
    {
        asked.push_back(ifindex);
        return Nl80211::Station{.tx = Nl80211::Rate{.kbps = 866'700, .kind = Nl80211::RateKind::He},
                                .rx = Nl80211::Rate{.kbps = 780'000, .kind = Nl80211::RateKind::He}};
    };
    NetworkAdaptersInfo info;
    LinuxNetworkAdapters::readNetworkAdapterFacts(
        root.path(), info, nullptr, {.wifiLink = link, .linkDns = {}, .dhcpLease = {}, .networkdLease = {}, .wifiStation = station});
    EXPECT_EQ(asked, (std::vector<int>{3}));
    ASSERT_EQ(info.adapters.size(), 1U);
    const WifiLink wifi = info.adapters[0].wifiLink.value_or(WifiLink{});
    EXPECT_EQ(wifi.phy, "802.11ax (Wi-Fi 6)");
    EXPECT_EQ(wifi.rxBitrateKbps, 780'000U);
    EXPECT_EQ(wifi.bitrateKbps, 866'700U) << "NetworkManager gave none: nl80211's transmit rate";
}

TEST(LinuxNetworkAdaptersTest, AsksTheWifiReaderOnlyForWirelessAdapters)
{
    const FixtureRoot root;
    root.write("sys/class/net/eth0/address", "a4:5e:60:12:34:56\n");
    root.write("sys/class/net/wlp3s0/address", "3c:22:fb:00:11:22\n");
    root.write("sys/class/net/wlan1/address", "3c:22:fb:00:11:33\n");
    std::filesystem::create_directories(root.path() / "sys/class/net/wlp3s0/wireless");
    std::filesystem::create_directories(root.path() / "sys/class/net/wlan1/wireless");

    std::vector<std::string> asked;
    const LinuxNetworkAdapters::WifiLinkReader reader = [&asked](const std::string& adapter)
    {
        asked.push_back(adapter);
        LinuxNetworkAdapters::WifiLinkRead read;
        if (adapter == "wlp3s0")
        {
            read.link = WifiLink{
                .ssid = "home",
                .frequencyMhz = 2437,
                .bitrateKbps = 144'400,
                .signalQuality = std::nullopt,
                .phy = "",
                .channel = 0,
                .rxBitrateKbps = 0,
            };
        }
        else
        {
            read.error = "Not connected";
        }
        return read;
    };
    NetworkAdaptersInfo info;
    LinuxNetworkAdapters::readNetworkAdapterFacts(
        root.path(), info, nullptr, {.wifiLink = reader, .linkDns = {}, .dhcpLease = {}, .networkdLease = {}, .wifiStation = {}});

    std::ranges::sort(asked);
    EXPECT_EQ(asked, (std::vector<std::string>{"wlan1", "wlp3s0"})); // never eth0
    ASSERT_EQ(info.adapters.size(), 3U);                             // eth0, wlan1, wlp3s0
    EXPECT_FALSE(info.adapters[0].wifiLink.has_value());
    EXPECT_TRUE(info.adapters[0].wifiLinkUnavailable.empty());
    EXPECT_FALSE(info.adapters[1].wifiLink.has_value());
    EXPECT_EQ(info.adapters[1].wifiLinkUnavailable, "Not connected");
    ASSERT_TRUE(info.adapters[2].wifiLink.has_value());
    const WifiLink link = info.adapters[2].wifiLink.value_or(WifiLink{});
    EXPECT_EQ(link.ssid, "home");
    EXPECT_EQ(link.frequencyMhz, 2437U);
    EXPECT_EQ(link.bitrateKbps, 144'400U);
    EXPECT_TRUE(info.adapters[2].wifiLinkUnavailable.empty());

    // Without a reader nothing is asked, and no reason is made up.
    NetworkAdaptersInfo plain;
    LinuxNetworkAdapters::readNetworkAdapterFacts(root.path(), plain, nullptr);
    EXPECT_FALSE(plain.adapters[2].wifiLink.has_value());
    EXPECT_TRUE(plain.adapters[2].wifiLinkUnavailable.empty());
}

TEST(LinuxNetworkAdaptersTest, AddressBytesAsResolvedHandsThemOver)
{
    using LinuxNetworkAdapters::formatAddressBytes;
    const std::array<std::uint8_t, 4> v4{192, 168, 0, 1};
    EXPECT_EQ(formatAddressBytes(2, v4), "192.168.0.1");
    const std::array<std::uint8_t, 16> v6{0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x01};
    EXPECT_EQ(formatAddressBytes(10, v6), "2001:db8::1");
    EXPECT_EQ(formatAddressBytes(10, v4), ""); // the wrong length for the family
    EXPECT_EQ(formatAddressBytes(2, v6), "");
    EXPECT_EQ(formatAddressBytes(7, v4), ""); // neither family
}

TEST(LinuxNetworkAdaptersTest, AsksTheDnsReaderByInterfaceIndex)
{
    const FixtureRoot root;
    root.write("sys/class/net/eth0/ifindex", "2\n");
    root.write("sys/class/net/eth1/ifindex", "3\n");
    root.write("sys/class/net/tun0/ifindex", "garbage\n"); // no index: not asked

    std::vector<int> asked;
    const LinuxNetworkAdapters::LinkDnsReader reader = [&asked](int ifindex)
    {
        asked.push_back(ifindex);
        LinuxNetworkAdapters::LinkDnsRead read;
        if (ifindex == 2)
        {
            read.read = true;
            read.servers = {"10.0.0.53", "2001:db8::53"};
            read.domains = {"corp.example", "~vpn.example"};
        }
        else
        {
            read.error = "systemd-resolved doesn't know this adapter";
            read.servers = {"must not be used"};
        }
        return read;
    };
    NetworkAdaptersInfo info;
    LinuxNetworkAdapters::readNetworkAdapterFacts(
        root.path(), info, nullptr, {.wifiLink = {}, .linkDns = reader, .dhcpLease = {}, .networkdLease = {}, .wifiStation = {}});

    std::ranges::sort(asked);
    EXPECT_EQ(asked, (std::vector<int>{2, 3}));
    ASSERT_EQ(info.adapters.size(), 3U); // eth0, eth1, tun0
    EXPECT_EQ(info.adapters[0].linkDnsServers, (std::vector<std::string>{"10.0.0.53", "2001:db8::53"}));
    EXPECT_EQ(info.adapters[0].linkSearchDomains, (std::vector<std::string>{"corp.example", "~vpn.example"}));
    EXPECT_TRUE(info.adapters[1].linkDnsServers.empty()); // a failed read adds nothing
    EXPECT_TRUE(info.adapters[2].linkDnsServers.empty());
}

TEST(LinuxNetworkAdaptersTest, LeaseFromNetworkManagersDhcpOptions)
{
    using LinuxNetworkAdapters::leaseFromDhcpOptions;
    const std::optional<DhcpLease> full = leaseFromDhcpOptions("192.168.1.1", "86400", "1760000000");
    ASSERT_TRUE(full.has_value());
    EXPECT_EQ(full.value_or(DhcpLease{}).server, "192.168.1.1");
    EXPECT_EQ(full.value_or(DhcpLease{}).leaseSeconds, 86'400U);
    EXPECT_EQ(full.value_or(DhcpLease{}).expiresUnix, 1'760'000'000U);

    // A part that's missing or not a number stays unknown; the rest is still a lease.
    const std::optional<DhcpLease> partial = leaseFromDhcpOptions("", "garbage", "1760000000");
    ASSERT_TRUE(partial.has_value());
    EXPECT_TRUE(partial.value_or(DhcpLease{}).server.empty());
    EXPECT_EQ(partial.value_or(DhcpLease{}).leaseSeconds, 0U);

    EXPECT_FALSE(leaseFromDhcpOptions("", "", "").has_value());
}

TEST(LinuxNetworkAdaptersTest, AsksTheDhcpReaderForEveryAdapter)
{
    const FixtureRoot root;
    root.write("sys/class/net/eth0/address", "a4:5e:60:12:34:56\n");
    root.write("sys/class/net/eth1/address", "a4:5e:60:12:34:57\n");
    std::vector<std::string> asked;
    const LinuxNetworkAdapters::DhcpLeaseReader reader = [&asked](const std::string& adapter)
    {
        asked.push_back(adapter);
        LinuxNetworkAdapters::DhcpLeaseRead read;
        if (adapter == "eth0")
        {
            read.lease = DhcpLease{.server = "192.168.1.1", .leaseSeconds = 3600, .expiresUnix = 0};
        }
        else
        {
            read.error = "Not configured by DHCP";
        }
        return read;
    };
    NetworkAdaptersInfo info;
    LinuxNetworkAdapters::readNetworkAdapterFacts(
        root.path(), info, nullptr, {.wifiLink = {}, .linkDns = {}, .dhcpLease = reader, .networkdLease = {}, .wifiStation = {}});
    std::ranges::sort(asked);
    EXPECT_EQ(asked, (std::vector<std::string>{"eth0", "eth1"}));
    ASSERT_EQ(info.adapters.size(), 2U);
    EXPECT_EQ(info.adapters[0].dhcpLease.value_or(DhcpLease{}).server, "192.168.1.1");
    EXPECT_FALSE(info.adapters[1].dhcpLease.has_value());
}

TEST(LinuxNetworkAdaptersTest, NetworkdIsAskedForALeaseOnlyWhereNetworkManagerHasNone)
{
    const FixtureRoot root;
    root.write("sys/class/net/eth0/ifindex", "2\n");
    root.write("sys/class/net/eth1/ifindex", "3\n");
    const LinuxNetworkAdapters::DhcpLeaseReader networkManager = [](const std::string& adapter)
    {
        LinuxNetworkAdapters::DhcpLeaseRead read;
        if (adapter == "eth0")
        {
            read.lease = DhcpLease{.server = "10.0.0.1", .leaseSeconds = 600, .expiresUnix = 0};
        }
        else
        {
            read.error = "NetworkManager isn't running";
        }
        return read;
    };
    std::vector<int> askedNetworkd;
    const LinuxNetworkAdapters::IndexedDhcpLeaseReader networkd = [&askedNetworkd](int ifindex)
    {
        askedNetworkd.push_back(ifindex);
        LinuxNetworkAdapters::DhcpLeaseRead read;
        read.lease = DhcpLease{.server = "192.168.1.1", .leaseSeconds = 86'400, .expiresUnix = 0};
        return read;
    };
    NetworkAdaptersInfo info;
    LinuxNetworkAdapters::readNetworkAdapterFacts(
        root.path(),
        info,
        nullptr,
        {.wifiLink = {}, .linkDns = {}, .dhcpLease = networkManager, .networkdLease = networkd, .wifiStation = {}});
    EXPECT_EQ(askedNetworkd, (std::vector<int>{3})); // eth1 only, by its index
    ASSERT_EQ(info.adapters.size(), 2U);
    EXPECT_EQ(info.adapters[0].dhcpLease.value_or(DhcpLease{}).server, "10.0.0.1");    // NetworkManager's
    EXPECT_EQ(info.adapters[1].dhcpLease.value_or(DhcpLease{}).server, "192.168.1.1"); // networkd's
}

TEST(LinuxNetworkAdaptersTest, OnlyTheStubAndNothingReadable)
{
    {
        const FixtureRoot root;
        root.write("etc/resolv.conf", "nameserver 127.0.0.53\n");
        NetworkAdaptersInfo info;
        LinuxNetworkAdapters::readNetworkAdapterFacts(root.path(), info, nullptr);
        EXPECT_TRUE(info.dnsIsLocalStub);
        EXPECT_FALSE(info.listed); // no /sys/class/net
    }
    {
        const FixtureRoot root;
        NetworkAdaptersInfo info;
        LinuxNetworkAdapters::readNetworkAdapterFacts(root.path(), info, nullptr);
        EXPECT_TRUE(info.available);
        EXPECT_FALSE(info.dnsRead);
        EXPECT_TRUE(info.adapters.empty());
        EXPECT_TRUE(info.gatewayV4.empty());
    }
}

TEST(LinuxBootTimesTest, PhasesAsSystemdAnalyzeComputesThem)
{
    // systemd-boot on UEFI with an initramfs: every phase.
    BootPerformanceInfo full;
    LinuxBootTimes::computePhases(
        {.firmware = 5'200'000, .loader = 1'100'000, .initrd = 900'000, .userspace = 3'400'000, .finish = 9'400'000}, full);
    EXPECT_TRUE(full.finished);
    EXPECT_EQ(full.firmwareUs, std::optional<std::uint64_t>(4'100'000));
    EXPECT_EQ(full.loaderUs, std::optional<std::uint64_t>(1'100'000));
    EXPECT_EQ(full.kernelUs, std::optional<std::uint64_t>(900'000));
    EXPECT_EQ(full.initrdUs, std::optional<std::uint64_t>(2'500'000));
    EXPECT_EQ(full.userspaceUs, std::optional<std::uint64_t>(6'000'000));
    EXPECT_EQ(full.totalUs, std::optional<std::uint64_t>(14'600'000));

    // GRUB or a VM: no firmware or loader time; no initramfs: the kernel runs up to userspace.
    BootPerformanceInfo plain;
    LinuxBootTimes::computePhases({.firmware = 0, .loader = 0, .initrd = 0, .userspace = 1'500'000, .finish = 4'000'000}, plain);
    EXPECT_FALSE(plain.firmwareUs.has_value());
    EXPECT_FALSE(plain.loaderUs.has_value());
    EXPECT_EQ(plain.kernelUs, std::optional<std::uint64_t>(1'500'000));
    EXPECT_FALSE(plain.initrdUs.has_value());
    EXPECT_EQ(plain.userspaceUs, std::optional<std::uint64_t>(2'500'000));
    EXPECT_EQ(plain.totalUs, std::optional<std::uint64_t>(4'000'000));

    // Still starting: no userspace time and no total yet.
    BootPerformanceInfo starting;
    LinuxBootTimes::computePhases({.firmware = 0, .loader = 0, .initrd = 0, .userspace = 1'500'000, .finish = 0}, starting);
    EXPECT_FALSE(starting.finished);
    EXPECT_FALSE(starting.userspaceUs.has_value());
    EXPECT_FALSE(starting.totalUs.has_value());
}

} // namespace
} // namespace Platform::LinuxOsInfo
