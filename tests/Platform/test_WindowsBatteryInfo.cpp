/// @file test_WindowsBatteryInfo.cpp
/// @brief Platform::Windows::readBatteryInfo() (#1523) and WindowsPowerProbe's battery details,
/// against fake battery device calls: a normal battery, two batteries summed (#2151),
/// relative-capacity units, no battery, a failed IOCTL, and the device handle closed exactly once;
/// the live status (#4030): rate, remaining Wh and voltage per sample on the cached device, summed over
/// two batteries, unknown values, and a stale tag dropped and re-opened by the next rescan;
/// the probe's capabilities following a battery inserted, removed or answering late (#2413); and the
/// re-reads running on the ts-battery-read worker, so a battery device that stalls never delays a
/// sample (#2731); and a re-read that throws, contained by that worker's Domain::Worker (#3343).

#include "BatteryReadCases.h"
#include "Platform/PowerTypes.h"
#include "Platform/ThreadName.h"
#include "Platform/Windows/WindowsBatteryInfo.h"
#include "Platform/Windows/WindowsPowerProbe.h"

#include <gtest/gtest.h>
#include <spdlog/sinks/ringbuffer_sink.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace Platform::Windows
{
namespace
{

/// What the fake enumeration throws (#3343): nothing, a std::exception, or something that isn't one.
enum class EnumerateThrows : std::uint8_t
{
    Nothing,
    StdException,
    NonStdException,
};

/// The answers the fakes give, set per test.
struct FakeBattery
{
    std::vector<std::wstring> paths{LR"(\\?\acpi#pnp0c0a#1#{72631e54-78a4-11d0-bcf7-00aa00b7b32a})"};
    EnumerateThrows enumerateThrows = EnumerateThrows::Nothing;
    bool failOpen = false;
    ULONG tag = 7;
    bool failInformation = false;
    ULONG capabilities = BATTERY_SYSTEM_BATTERY;
    ULONG designed = 52'600;
    ULONG fullCharged = 47'340;
    ULONG cycles = 123;
    const char* chemistry = "LION";
    std::wstring manufacturer = L"Contoso";
    std::wstring model = L"5B10W51";
    // A second battery (#2151), answering when the second path is the one opened
    ULONG secondDesigned = 72'000;
    ULONG secondFullCharged = 43'200;
    ULONG secondCycles = 310;
    std::wstring secondModel = L"External";
    // IOCTL_BATTERY_QUERY_STATUS (#4030): discharging at 12.5 W with 37.872 Wh left at 11.4 V; the second
    // battery at 3 W with 20 Wh left at 12 V
    LONG rate = -12'500;
    ULONG capacity = 37'872;
    ULONG voltage = 11'400;
    LONG secondRate = -3'000;
    ULONG secondCapacity = 20'000;
    ULONG secondVoltage = 12'000;
    bool failStatus = false;
    bool failSecondInformation = false;
    DWORD secondStatusError = 0; ///< What the second battery's status query fails with; 0 = it answers
    int opens = 0;
    int closes = 0;
    int tagQueries = 0;
    int informationQueries = 0;
    int statusQueries = 0;
    // GetSystemPowerStatus (#1395): on battery, discharging, 80% with an hour left
    bool failPowerStatus = false;
    BYTE acLineStatus = 0;
    BYTE batteryFlag = 1; // BATTERY_FLAG_HIGH
    BYTE batteryLifePercent = 80;
    DWORD batteryLifeTime = 3'600;
};

FakeBattery& fake()
{
    static FakeBattery instance;
    return instance;
}

/// The fake handle of the battery at @p index in FakeBattery::paths: one per battery, so the status of
/// two cached devices tells them apart (#4030).
HANDLE fakeDevice(std::size_t index)
{
    static std::array<int, 4> tokens{};
    return static_cast<HANDLE>(&tokens.at(index));
}

/// Which battery @p device is.
std::size_t deviceIndex(HANDLE device)
{
    for (std::size_t index = 0; index < 4; ++index)
    {
        if (device == fakeDevice(index))
        {
            return index;
        }
    }
    ADD_FAILURE() << "not a fake battery device";
    return 0;
}

/// The calling thread's description (GetThreadDescription), or "<error>" if it can't be read.
[[nodiscard]] std::wstring currentThreadDescription()
{
    PWSTR description = nullptr;
    const HRESULT result = GetThreadDescription(GetCurrentThread(), &description);
    std::wstring text = (SUCCEEDED(result) && description != nullptr) ? std::wstring(description) : std::wstring(L"<error>");
    LocalFree(description); // The OS allocated it
    return text;
}

/// A gate the fake enumeration waits at while a test holds it shut (#2731): the probe's worker is then
/// stuck "in SetupAPI", and the test can see that read() doesn't wait for it. Apart from FakeBattery,
/// whose reset by assignment a mutex can't take part in.
class EnumerationGate
{
  public:
    void reset()
    {
        const std::scoped_lock lock(m_Mutex);
        m_Shut = false;
        m_Waiting = 0;
        m_Passed = 0;
        m_ThreadDescription.clear();
    }

    void shut()
    {
        const std::scoped_lock lock(m_Mutex);
        m_Shut = true;
    }

    void open()
    {
        {
            const std::scoped_lock lock(m_Mutex);
            m_Shut = false;
        }
        m_Changed.notify_all();
    }

    /// An enumeration arrives: it waits here while the gate is shut.
    void pass()
    {
        std::unique_lock lock(m_Mutex);
        m_ThreadDescription = currentThreadDescription();
        ++m_Waiting;
        m_Changed.notify_all();
        m_Changed.wait(lock, [this] { return !m_Shut; });
        --m_Waiting;
        ++m_Passed;
        m_Changed.notify_all();
    }

    /// Whether an enumeration is waiting at the shut gate within @p timeout.
    [[nodiscard]] bool waitForArrival(std::chrono::milliseconds timeout)
    {
        std::unique_lock lock(m_Mutex);
        return m_Changed.wait_for(lock, timeout, [this] { return m_Waiting > 0; });
    }

    /// Whether @p count enumerations have passed the gate within @p timeout.
    [[nodiscard]] bool waitForPassed(int count, std::chrono::milliseconds timeout)
    {
        std::unique_lock lock(m_Mutex);
        return m_Changed.wait_for(lock, timeout, [this, count] { return m_Passed >= count; });
    }

    [[nodiscard]] int waiting()
    {
        const std::scoped_lock lock(m_Mutex);
        return m_Waiting;
    }

    [[nodiscard]] int passed()
    {
        const std::scoped_lock lock(m_Mutex);
        return m_Passed;
    }

    /// The thread that last enumerated, by its description.
    [[nodiscard]] std::wstring threadDescription()
    {
        const std::scoped_lock lock(m_Mutex);
        return m_ThreadDescription;
    }

  private:
    std::mutex m_Mutex;
    std::condition_variable m_Changed;
    bool m_Shut = false;
    int m_Waiting = 0;
    int m_Passed = 0;
    std::wstring m_ThreadDescription;
};

EnumerationGate& gate()
{
    static EnumerationGate instance;
    return instance;
}

std::vector<std::wstring> fakeEnumerate()
{
    gate().pass();
    switch (fake().enumerateThrows)
    {
    case EnumerateThrows::StdException:
        throw std::runtime_error("SetupAPI went away");
    case EnumerateThrows::NonStdException:
        // NOLINTNEXTLINE(bugprone-std-exception-baseclass,hicpp-exception-baseclass) - the point: what a body's catch (std::exception) misses
        throw 42;
    case EnumerateThrows::Nothing:
        break;
    }
    return fake().paths;
}

/// The default logger's messages, for as long as this lives. A mutex sink: the worker logs too.
class LogCapture
{
  public:
    LogCapture() : m_Previous(spdlog::default_logger()), m_Sink(std::make_shared<spdlog::sinks::ringbuffer_sink_mt>(LINES))
    {
        auto logger = std::make_shared<spdlog::logger>("battery-info-test", m_Sink);
        logger->set_level(spdlog::level::trace);
        logger->set_pattern("%v");
        spdlog::set_default_logger(std::move(logger));
    }
    // NOLINTNEXTLINE(bugprone-exception-escape) - only building the registry can throw, and the constructor did that
    ~LogCapture()
    {
        spdlog::set_default_logger(m_Previous);
    }
    LogCapture(const LogCapture&) = delete;
    LogCapture& operator=(const LogCapture&) = delete;
    LogCapture(LogCapture&&) = delete;
    LogCapture& operator=(LogCapture&&) = delete;

    /// How many of the messages so far contain @p text.
    [[nodiscard]] std::size_t count(std::string_view text) const
    {
        const std::vector<std::string> lines = m_Sink->last_formatted();
        return static_cast<std::size_t>(std::ranges::count_if(lines, [text](const std::string& line) { return line.contains(text); }));
    }

  private:
    static constexpr std::size_t LINES = 128;
    std::shared_ptr<spdlog::logger> m_Previous;
    std::shared_ptr<spdlog::sinks::ringbuffer_sink_mt> m_Sink;
};

/// Opens the gate when the test leaves its scope, so a failed assertion leaves no worker stuck there
/// for the probe's destructor to join. Declared after the probe, so it runs first.
class GateOpener
{
  public:
    GateOpener() = default;
    ~GateOpener()
    {
        gate().open();
    }
    GateOpener(const GateOpener&) = delete;
    GateOpener& operator=(const GateOpener&) = delete;
    GateOpener(GateOpener&&) = delete;
    GateOpener& operator=(GateOpener&&) = delete;
};

/// read() until @p done holds for its counters, or five seconds pass: the facts a re-read gives come
/// from the worker, so they show on a later pass (#2731).
template<typename Done> [[nodiscard]] PowerCounters readUntil(WindowsPowerProbe& probe, Done done)
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{5};
    PowerCounters counters = probe.read();
    while (!done(counters) && std::chrono::steady_clock::now() < deadline)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds{1});
        counters = probe.read();
    }
    return counters;
}

HANDLE WINAPI fakeCreateFile(
    LPCWSTR path, DWORD /*access*/, DWORD /*share*/, LPSECURITY_ATTRIBUTES /*sa*/, DWORD /*disposition*/, DWORD /*flags*/, HANDLE /*tmpl*/)
{
    if (fake().failOpen)
    {
        SetLastError(ERROR_ACCESS_DENIED);
        return INVALID_HANDLE_VALUE;
    }
    ++fake().opens;
    const auto opened = std::ranges::find(fake().paths, std::wstring_view(path));
    EXPECT_NE(opened, fake().paths.end());
    return fakeDevice(static_cast<std::size_t>(opened - fake().paths.begin()));
}

BOOL WINAPI fakeDeviceIoControl(
    HANDLE device, DWORD code, LPVOID in, DWORD /*inBytes*/, LPVOID out, DWORD outBytes, LPDWORD returned, LPOVERLAPPED /*overlapped*/)
{
    const bool second = deviceIndex(device) == 1;
    if (code == IOCTL_BATTERY_QUERY_TAG)
    {
        ++fake().tagQueries;
        std::memcpy(out, &fake().tag, sizeof(ULONG));
        *returned = sizeof(ULONG);
        return TRUE;
    }
    if (code == IOCTL_BATTERY_QUERY_STATUS)
    {
        ++fake().statusQueries;
        BATTERY_WAIT_STATUS wait{};
        std::memcpy(&wait, in, sizeof(wait));
        EXPECT_EQ(wait.Timeout, 0U) << "the status now, never a wait for a change";
        if (wait.BatteryTag != fake().tag)
        {
            SetLastError(ERROR_NO_SUCH_DEVICE); // What the class driver answers a stale tag
            return FALSE;
        }
        if (fake().failStatus)
        {
            SetLastError(ERROR_GEN_FAILURE);
            return FALSE;
        }
        if (second && fake().secondStatusError != 0)
        {
            SetLastError(fake().secondStatusError);
            return FALSE;
        }
        BATTERY_STATUS status{};
        status.PowerState = BATTERY_DISCHARGING;
        status.Rate = second ? fake().secondRate : fake().rate;
        status.Capacity = second ? fake().secondCapacity : fake().capacity;
        status.Voltage = second ? fake().secondVoltage : fake().voltage;
        EXPECT_GE(outBytes, sizeof(status));
        std::memcpy(out, &status, sizeof(status));
        *returned = sizeof(status);
        return TRUE;
    }
    EXPECT_EQ(code, static_cast<DWORD>(IOCTL_BATTERY_QUERY_INFORMATION));
    ++fake().informationQueries;
    BATTERY_QUERY_INFORMATION query{};
    std::memcpy(&query, in, sizeof(query));
    EXPECT_EQ(query.BatteryTag, fake().tag);
    if (fake().failInformation || (second && fake().failSecondInformation))
    {
        SetLastError(ERROR_GEN_FAILURE);
        return FALSE;
    }
    if (query.InformationLevel == BatteryInformation)
    {
        BATTERY_INFORMATION info{};
        info.Capabilities = fake().capabilities;
        info.DesignedCapacity = second ? fake().secondDesigned : fake().designed;
        info.FullChargedCapacity = second ? fake().secondFullCharged : fake().fullCharged;
        info.CycleCount = second ? fake().secondCycles : fake().cycles;
        std::memcpy(static_cast<UCHAR*>(info.Chemistry), fake().chemistry, std::min<std::size_t>(std::strlen(fake().chemistry), 4));
        std::memcpy(out, &info, sizeof(info));
        *returned = sizeof(info);
        return TRUE;
    }
    // Only the two names are asked for: never the serial number
    EXPECT_TRUE(query.InformationLevel == BatteryManufactureName || query.InformationLevel == BatteryDeviceName);
    const std::wstring& model = second ? fake().secondModel : fake().model;
    const std::wstring& name = (query.InformationLevel == BatteryManufactureName) ? fake().manufacturer : model;
    const auto bytes = static_cast<DWORD>(name.size() * sizeof(wchar_t));
    EXPECT_LE(bytes, outBytes);
    std::memcpy(out, name.c_str(), bytes);
    *returned = bytes;
    return TRUE;
}

BOOL WINAPI fakeGetSystemPowerStatus(LPSYSTEM_POWER_STATUS status)
{
    if (fake().failPowerStatus)
    {
        SetLastError(ERROR_GEN_FAILURE);
        return FALSE;
    }
    *status = SYSTEM_POWER_STATUS{};
    status->ACLineStatus = fake().acLineStatus;
    status->BatteryFlag = fake().batteryFlag;
    status->BatteryLifePercent = fake().batteryLifePercent;
    status->BatteryLifeTime = fake().batteryLifeTime;
    status->BatteryFullLifeTime = 0xFFFFFFFF;
    return TRUE;
}

BOOL WINAPI fakeCloseHandle(HANDLE handle)
{
    (void) deviceIndex(handle);
    ++fake().closes;
    return TRUE;
}

class WindowsBatteryInfoTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        fake() = FakeBattery{};
        gate().reset();
    }

    static BatteryDeviceFunctions fakes()
    {
        return {
            .enumerateBatteries = &fakeEnumerate,
            .createFile = &fakeCreateFile,
            .deviceIoControl = &fakeDeviceIoControl,
            .closeHandle = &fakeCloseHandle,
        };
    }
};

TEST_F(WindowsBatteryInfoTest, NormalBatteryReportsEveryField)
{
    const BatteryInfo info = readBatteryInfo(fakes());
    EXPECT_TRUE(info.found);
    EXPECT_FALSE(info.relativeCapacity);
    EXPECT_DOUBLE_EQ(info.designWh, 52.6);
    EXPECT_DOUBLE_EQ(info.fullChargeWh, 47.34);
    EXPECT_EQ(info.healthPercent, 90);
    EXPECT_EQ(info.cycleCount, 123U);
    EXPECT_EQ(info.technology, "Li-ion");
    EXPECT_EQ(info.manufacturer, "Contoso");
    EXPECT_EQ(info.model, "5B10W51");
    EXPECT_EQ(fake().opens, 1);
    EXPECT_EQ(fake().closes, 1);
}

TEST_F(WindowsBatteryInfoTest, RelativeCapacityUnitsAreNotReportedAsWattHours)
{
    fake().capabilities = BATTERY_SYSTEM_BATTERY | BATTERY_CAPACITY_RELATIVE;
    fake().designed = 100;
    fake().fullCharged = 92;
    const BatteryInfo info = readBatteryInfo(fakes());
    EXPECT_TRUE(info.found);
    EXPECT_TRUE(info.relativeCapacity);
    EXPECT_DOUBLE_EQ(info.designWh, 0.0);
    EXPECT_DOUBLE_EQ(info.fullChargeWh, 0.0);
    EXPECT_EQ(info.healthPercent, -1);
    EXPECT_EQ(info.cycleCount, 123U); // The rest is still reported
    EXPECT_EQ(info.technology, "Li-ion");
}

TEST_F(WindowsBatteryInfoTest, TwoBatteriesAreSummedLikeTheChargePercent)
{
    // #2151: a 24 Wh internal pack at 95% and a 72 Wh external pack at 60%. The charge percent
    // covers both, so the capacities and health must too, not just the first pack's.
    fake().paths.emplace_back(LR"(\\?\acpi#pnp0c0a#2#{72631e54-78a4-11d0-bcf7-00aa00b7b32a})");
    fake().designed = 24'000;
    fake().fullCharged = 22'800;
    fake().cycles = 40;
    const BatteryInfo info = readBatteryInfo(fakes());
    EXPECT_TRUE(info.found);
    EXPECT_DOUBLE_EQ(info.designWh, 96.0);
    EXPECT_DOUBLE_EQ(info.fullChargeWh, 66.0);
    EXPECT_EQ(info.healthPercent, 69); // 66 / 96, not the first pack's 95
    EXPECT_EQ(info.cycleCount, 310U);  // The most-cycled pack
    EXPECT_EQ(info.model, "5B10W51");  // The names stay the first battery's
    EXPECT_EQ(fake().opens, 2);
    EXPECT_EQ(fake().closes, 2);
}

TEST_F(WindowsBatteryInfoTest, NoBatteryOrAFailedCallFindsNothingAndClosesWhatItOpened)
{
    fake().paths.clear(); // No battery device
    EXPECT_FALSE(readBatteryInfo(fakes()).found);

    fake() = FakeBattery{};
    fake().tag = 0; // A battery slot with no battery in it
    EXPECT_FALSE(readBatteryInfo(fakes()).found);
    EXPECT_EQ(fake().informationQueries, 0);

    fake() = FakeBattery{};
    fake().failOpen = true;
    EXPECT_FALSE(readBatteryInfo(fakes()).found);
    EXPECT_EQ(fake().closes, 0); // INVALID_HANDLE_VALUE is never closed

    fake() = FakeBattery{};
    fake().failInformation = true; // IOCTL_BATTERY_QUERY_INFORMATION fails
    EXPECT_FALSE(readBatteryInfo(fakes()).found);
    EXPECT_EQ(fake().opens, 1);
    EXPECT_EQ(fake().closes, 1);
}

TEST_F(WindowsBatteryInfoTest, ProbeCapabilitiesFollowWhatTheBatteryReported)
{
    const PowerCapabilities normal = WindowsPowerProbe(fakes(), &fakeGetSystemPowerStatus).capabilities();
    EXPECT_TRUE(normal.hasDesignCapacity);
    EXPECT_TRUE(normal.hasHealthPercent);
    EXPECT_TRUE(normal.hasCycleCount);
    EXPECT_TRUE(normal.hasTechnology);
    // The live figures, from the battery's status, are offered from the start (#4030)
    EXPECT_TRUE(normal.hasChargeCapacity);
    EXPECT_TRUE(normal.hasPowerRate);
    EXPECT_TRUE(normal.hasVoltage);

    fake().capabilities = BATTERY_SYSTEM_BATTERY | BATTERY_CAPACITY_RELATIVE;
    fake().cycles = 0; // The driver's "no cycle counter"
    const PowerCapabilities relative = WindowsPowerProbe(fakes(), &fakeGetSystemPowerStatus).capabilities();
    EXPECT_FALSE(relative.hasDesignCapacity);
    EXPECT_FALSE(relative.hasHealthPercent);
    EXPECT_FALSE(relative.hasCycleCount);
    EXPECT_TRUE(relative.hasTechnology);
    EXPECT_FALSE(relative.hasChargeCapacity) << "relative units are not Wh";
    EXPECT_FALSE(relative.hasPowerRate) << "nor is their rate W";
    EXPECT_TRUE(relative.hasVoltage);

    fake() = FakeBattery{};
    fake().failInformation = true;
    const PowerCapabilities failed = WindowsPowerProbe(fakes(), &fakeGetSystemPowerStatus).capabilities();
    EXPECT_FALSE(failed.hasDesignCapacity || failed.hasHealthPercent || failed.hasCycleCount || failed.hasTechnology);
    EXPECT_FALSE(failed.hasChargeCapacity || failed.hasPowerRate || failed.hasVoltage) << "no device was kept open";
}

TEST_F(WindowsBatteryInfoTest, ProbeReadsTheStaticFactsOnceNotPerSample)
{
    WindowsPowerProbe probe(fakes());
    const int afterConstruction = fake().informationQueries;
    EXPECT_GT(afterConstruction, 0);
    for (int i = 0; i < 5; ++i)
    {
        const PowerCounters counters = probe.read();
        if (counters.state != BatteryState::NotPresent) // GetSystemPowerStatus is the real one
        {
            EXPECT_DOUBLE_EQ(counters.chargeDesignWh, 52.6);
            EXPECT_EQ(counters.technology, "Li-ion");
            EXPECT_EQ(counters.manufacturer, "Contoso");
        }
    }
    // Five samples on an unchanged power source: no further device queries
    EXPECT_EQ(fake().informationQueries, afterConstruction);
}

// With GetSystemPowerStatus faked too (#1395): a laptop on any machine, and the call failing.

TEST_F(WindowsBatteryInfoTest, ProbeOnBatteryReportsTheChargeAndTheStaticFacts)
{
    WindowsPowerProbe probe(fakes(), &fakeGetSystemPowerStatus);
    const PowerCapabilities caps = probe.capabilities();
    EXPECT_TRUE(caps.hasBattery);
    EXPECT_TRUE(caps.hasChargePercent);
    EXPECT_TRUE(caps.hasTimeEstimates);

    const PowerCounters counters = probe.read();
    EXPECT_EQ(counters.state, BatteryState::Discharging);
    EXPECT_FALSE(counters.isOnAc);
    EXPECT_EQ(counters.chargePercent, 80);
    EXPECT_DOUBLE_EQ(counters.chargeDesignWh, 52.6);
    EXPECT_DOUBLE_EQ(counters.chargeFullWh, 47.34);
    EXPECT_EQ(counters.healthPercent, 90);
    EXPECT_EQ(counters.cycleCount, 123U);
    EXPECT_EQ(counters.technology, "Li-ion");
    EXPECT_EQ(counters.manufacturer, "Contoso");
    EXPECT_EQ(counters.model, "5B10W51");
    // The live status (#4030), in Linux's units and signs: positive watts while discharging
    EXPECT_TRUE(caps.hasPowerRate);
    EXPECT_TRUE(caps.hasChargeCapacity);
    EXPECT_TRUE(caps.hasVoltage);
    EXPECT_DOUBLE_EQ(counters.powerNowW, 12.5);
    EXPECT_DOUBLE_EQ(counters.chargeNowWh, 37.872);
    EXPECT_EQ(counters.voltageNowMv, 11'400U);
    EXPECT_EQ(counters.timeToEmptySec, 3'600U) << "still GetSystemPowerStatus's";
    EXPECT_EQ(counters.timeToFullSec, 0U);
}

TEST_F(WindowsBatteryInfoTest, ProbeChargingReportsANegativeRateAndATimeToFull)
{
    fake().acLineStatus = 1;
    fake().batteryFlag = BATTERY_FLAG_CHARGING;
    fake().batteryLifeTime = 0xFFFFFFFF; // Windows gives no time while charging
    fake().rate = 20'000;                // 20 W going in
    WindowsPowerProbe probe(fakes(), &fakeGetSystemPowerStatus);
    const PowerCounters counters = probe.read();
    EXPECT_EQ(counters.state, BatteryState::Charging);
    EXPECT_DOUBLE_EQ(counters.powerNowW, -20.0) << "negative watts: power going in, as on Linux";
    EXPECT_DOUBLE_EQ(counters.chargeNowWh, 37.872);
    // (47.34 - 37.872) Wh at 20 W: 0.4734 h
    EXPECT_EQ(counters.timeToFullSec, 1'704U);
    EXPECT_EQ(counters.timeToEmptySec, 0U);
    EXPECT_TRUE(probe.capabilities().hasTimeEstimates) << "the time to full is one";
    EXPECT_TRUE(counters.timeToFullComputed) << "worked out here, so Domain checks it against the reading";
}

// #5315: the charging setup with the second battery's status failing gives no computed time, not the first battery's
// charge and rate against both batteries' full capacity; the next whole reading gives one again
TEST_F(WindowsBatteryInfoTest, ProbeChargingWithASecondBatteryThatFailsGivesNoTimeToFull)
{
    fake().paths.emplace_back(LR"(\\?\acpi#pnp0c0a#2#{72631e54-78a4-11d0-bcf7-00aa00b7b32a})");
    fake().acLineStatus = 1;
    fake().batteryFlag = BATTERY_FLAG_CHARGING;
    fake().batteryLifeTime = 0xFFFFFFFF;
    fake().rate = 20'000;
    fake().secondRate = 3'000;
    WindowsPowerProbe probe(fakes(), &fakeGetSystemPowerStatus);
    const PowerCounters whole = probe.read();
    ASSERT_EQ(whole.state, BatteryState::Charging);
    EXPECT_GT(whole.timeToFullSec, 0U) << "both batteries read";

    fake().secondStatusError = ERROR_GEN_FAILURE;
    const PowerCounters partial = probe.read();
    EXPECT_FALSE(partial.gaveRate || partial.gaveCharge);
    EXPECT_EQ(partial.timeToFullSec, 0U);
    EXPECT_TRUE(probe.capabilities().hasChargeCapacity) << "the capability lasts; this reading is what failed";

    fake().secondStatusError = 0;
    EXPECT_GT(probe.read().timeToFullSec, 0U) << "recovered";
}

// #5315: the time to full divides by the full capacity of every battery whose charge is in the live sum, not by the
// display sum, which leaves out a battery without both capacities
TEST_F(WindowsBatteryInfoTest, ProbeChargingTimeToFullUsesEveryBatterysFullCapacity)
{
    fake().paths.emplace_back(LR"(\\?\acpi#pnp0c0a#2#{72631e54-78a4-11d0-bcf7-00aa00b7b32a})");
    fake().acLineStatus = 1;
    fake().batteryFlag = BATTERY_FLAG_CHARGING;
    fake().batteryLifeTime = 0xFFFFFFFF;
    fake().fullCharged = 40'000;
    fake().designed = 50'000;
    fake().secondFullCharged = 30'000;
    fake().secondDesigned = BATTERY_UNKNOWN_CAPACITY; // The second battery's design capacity isn't known
    fake().capacity = 10'000;
    fake().secondCapacity = 10'000;
    fake().rate = 5'000; // 10 W going in together
    fake().secondRate = 5'000;
    WindowsPowerProbe probe(fakes(), &fakeGetSystemPowerStatus);
    const PowerCounters counters = probe.read();
    ASSERT_EQ(counters.state, BatteryState::Charging);
    EXPECT_DOUBLE_EQ(counters.chargeFullWh, 40.0) << "the display sum still counts only the battery with both capacities";
    EXPECT_DOUBLE_EQ(counters.chargeNowWh, 20.0);
    // (40 + 30 - 20) Wh at 10 W: 5 h, not (40 - 20) Wh: 2 h
    EXPECT_EQ(counters.timeToFullSec, 18'000U);
    EXPECT_DOUBLE_EQ(counters.timeToFullCapacityWh, 70.0) << "Domain re-checks the time against every battery's capacity";
}

TEST_F(WindowsBatteryInfoTest, ProbeChargingWithABatteryOfUnknownFullCapacityGivesNoTimeToFullUntilItIsReadable)
{
    fake().paths.emplace_back(LR"(\\?\acpi#pnp0c0a#2#{72631e54-78a4-11d0-bcf7-00aa00b7b32a})");
    fake().acLineStatus = 1;
    fake().batteryFlag = BATTERY_FLAG_CHARGING;
    fake().batteryLifeTime = 0xFFFFFFFF;
    fake().fullCharged = 40'000;
    fake().designed = 50'000;
    fake().secondFullCharged = BATTERY_UNKNOWN_CAPACITY;
    fake().secondDesigned = 72'000;
    fake().capacity = 10'000;
    fake().secondCapacity = 10'000;
    fake().rate = 5'000;
    fake().secondRate = 5'000;
    WindowsPowerProbe probe(fakes(), &fakeGetSystemPowerStatus);
    const PowerCounters unknown = probe.read();
    ASSERT_EQ(unknown.state, BatteryState::Charging);
    EXPECT_TRUE(unknown.gaveCharge && unknown.gaveRate) << "the live readings are whole; the capacity is what is missing";
    EXPECT_DOUBLE_EQ(unknown.chargeFullWh, 40.0);
    EXPECT_EQ(unknown.timeToFullSec, 0U);
    EXPECT_TRUE(unknown.timeToFullComputed);

    // The capacity reads again at the next re-read, which a change of power source brings
    fake().secondFullCharged = 30'000;
    fake().acLineStatus = 0;
    fake().batteryFlag = BATTERY_FLAG_HIGH;
    (void) probe.read();
    fake().acLineStatus = 1;
    fake().batteryFlag = BATTERY_FLAG_CHARGING;
    const PowerCounters recovered = readUntil(probe, [](const PowerCounters& c) { return c.chargeFullWh > 60.0 && c.timeToFullSec > 0U; });
    EXPECT_DOUBLE_EQ(recovered.chargeFullWh, 70.0);
    EXPECT_EQ(recovered.timeToFullSec, 18'000U) << "(70 - 20) Wh at 10 W";
}

TEST_F(WindowsBatteryInfoTest, ProbeSumsTwoBatteriesStatusAndKeepsTheFirstOnesVoltage)
{
    fake().paths.emplace_back(LR"(\\?\acpi#pnp0c0a#2#{72631e54-78a4-11d0-bcf7-00aa00b7b32a})");
    WindowsPowerProbe probe(fakes(), &fakeGetSystemPowerStatus);
    const PowerCounters counters = probe.read();
    EXPECT_DOUBLE_EQ(counters.powerNowW, 15.5) << "12.5 W + 3 W";
    EXPECT_DOUBLE_EQ(counters.chargeNowWh, 57.872) << "37.872 Wh + 20 Wh";
    EXPECT_EQ(counters.voltageNowMv, 11'400U) << "the first battery's, as Linux takes the first pack's";
    EXPECT_EQ(fake().statusQueries, 4) << "one per battery: the seed and this sample";
}

// #4054: the shared battery-read table (tests/Platform/BatteryReadCases.h), written as the battery driver's replies:
// capacities in mWh, the rate in mW and negative while discharging, the voltage in mV, and the driver's "unknown" for a
// value the case's battery doesn't report, whose capability must be off. The state is GetSystemPowerStatus's. The Linux
// probe's test feeds the same cases to its sysfs fake.
TEST_F(WindowsBatteryInfoTest, TheSharedBatteryReadCasesReadTheSameOnWindows)
{
    const auto milli = [](double value)
    {
        return static_cast<ULONG>(std::llround(value * 1'000.0));
    };
    for (const ::TestSupport::BatteryRead::Case& c : ::TestSupport::BatteryRead::CASES)
    {
        SCOPED_TRACE(std::string(c.name));
        fake() = FakeBattery{};
        const auto rate = static_cast<LONG>(milli(c.rateW));
        const LONG signedRate = c.state == BatteryState::Discharging ? -rate : rate;
        fake().rate = c.reportsRate ? signedRate : static_cast<LONG>(BATTERY_UNKNOWN_RATE);
        fake().capacity = c.reportsCharge ? milli(c.remainingWh) : BATTERY_UNKNOWN_CAPACITY;
        fake().fullCharged = c.reportsCharge ? milli(c.fullWh) : BATTERY_UNKNOWN_CAPACITY;
        fake().voltage = c.reportsVoltage ? static_cast<ULONG>(c.voltageMv) : BATTERY_UNKNOWN_VOLTAGE;
        fake().acLineStatus = c.state == BatteryState::Discharging ? 0 : 1;
        fake().batteryFlag = c.state == BatteryState::Charging ? BATTERY_FLAG_CHARGING : BATTERY_FLAG_HIGH;
        fake().batteryLifePercent = c.state == BatteryState::Full ? 100 : 70;

        WindowsPowerProbe probe(fakes(), &fakeGetSystemPowerStatus);
        const PowerCounters counters = probe.read();
        const PowerCapabilities caps = probe.capabilities();
        EXPECT_EQ(caps.hasPowerRate, c.reportsRate);
        EXPECT_EQ(caps.hasChargeCapacity, c.reportsCharge);
        EXPECT_EQ(caps.hasVoltage, c.reportsVoltage);
        EXPECT_EQ(counters.state, c.state);
        EXPECT_NEAR(counters.powerNowW, c.expectedPowerNowW, 1e-6);
        EXPECT_NEAR(counters.chargeNowWh, c.expectedChargeNowWh, 1e-6);
        EXPECT_EQ(counters.voltageNowMv, c.expectedVoltageMv);
        EXPECT_EQ(counters.gaveRate, c.reportsRate);
        EXPECT_EQ(counters.gaveCharge, c.reportsCharge);
        EXPECT_EQ(counters.rateDirectionKnown, c.reportsRate); // the driver's rate is signed
    }
}

// #4054: as on Linux, a first battery that gives no voltage doesn't leave the system's at 0 while the second gives one,
// and one that charges while the other discharges nets out as the sign says.
TEST_F(WindowsBatteryInfoTest, TheVoltageIsTheFirstReportingBatterysAndOppositeRatesNetOut)
{
    fake().paths.emplace_back(LR"(\\?\acpi#pnp0c0a#2#{72631e54-78a4-11d0-bcf7-00aa00b7b32a})");
    fake().voltage = BATTERY_UNKNOWN_VOLTAGE;
    fake().rate = 5'000; // 5 W going in; the second gives out 3 W
    WindowsPowerProbe probe(fakes(), &fakeGetSystemPowerStatus);
    const PowerCounters counters = probe.read();
    EXPECT_EQ(counters.voltageNowMv, 12'000U);
    EXPECT_TRUE(probe.capabilities().hasVoltage);
    EXPECT_DOUBLE_EQ(counters.powerNowW, -2.0);
}

// #4054: a battery that failed this sample, or whose tag went stale, is missing from the sums, so they're no reading
TEST_F(WindowsBatteryInfoTest, TwoBatteriesSumsNeedEveryBattery)
{
    fake().paths.emplace_back(LR"(\\?\acpi#pnp0c0a#2#{72631e54-78a4-11d0-bcf7-00aa00b7b32a})");
    WindowsPowerProbe probe(fakes(), &fakeGetSystemPowerStatus);
    const PowerCounters both = probe.read();
    EXPECT_TRUE(both.gaveRate && both.gaveCharge && both.rateDirectionKnown);

    fake().secondStatusError = ERROR_GEN_FAILURE;
    const PowerCounters failed = probe.read();
    EXPECT_FALSE(failed.gaveRate || failed.gaveCharge || failed.rateDirectionKnown);
    EXPECT_TRUE(probe.capabilities().hasPowerRate) << "still offered: the next sample may have it";
    fake().secondStatusError = 0;
    EXPECT_TRUE(probe.read().gaveCharge);

    fake().secondStatusError = ERROR_NO_SUCH_DEVICE;
    EXPECT_FALSE(probe.read().gaveCharge);
    EXPECT_FALSE(probe.read().gaveCharge) << "dropped until the next re-read, and still missing";

    // One the scan couldn't read is missing too, though the first one answers
    fake().secondStatusError = 0;
    fake().failSecondInformation = true;
    WindowsPowerProbe skipped(fakes(), &fakeGetSystemPowerStatus);
    const PowerCounters alone = skipped.read();
    EXPECT_DOUBLE_EQ(alone.chargeNowWh, 37.872);
    EXPECT_FALSE(alone.gaveRate || alone.gaveCharge);
    fake().failSecondInformation = false;

    // One that answers without a rate
    fake().secondRate = static_cast<LONG>(BATTERY_UNKNOWN_RATE);
    WindowsPowerProbe noRate(fakes(), &fakeGetSystemPowerStatus);
    const PowerCounters partial = noRate.read();
    EXPECT_FALSE(partial.gaveRate);
    EXPECT_TRUE(partial.gaveCharge);
}

TEST_F(WindowsBatteryInfoTest, ProbeUnknownStatusValuesAreNotOffered)
{
    fake().rate = static_cast<LONG>(BATTERY_UNKNOWN_RATE);
    fake().capacity = BATTERY_UNKNOWN_CAPACITY;
    fake().voltage = BATTERY_UNKNOWN_VOLTAGE;
    WindowsPowerProbe probe(fakes(), &fakeGetSystemPowerStatus);
    const PowerCounters counters = probe.read();
    const PowerCapabilities caps = probe.capabilities();
    EXPECT_FALSE(caps.hasPowerRate);
    EXPECT_FALSE(caps.hasChargeCapacity);
    EXPECT_FALSE(caps.hasVoltage);
    EXPECT_DOUBLE_EQ(counters.powerNowW, 0.0);
    EXPECT_DOUBLE_EQ(counters.chargeNowWh, 0.0);
    EXPECT_EQ(counters.voltageNowMv, 0U);
    EXPECT_TRUE(caps.hasDesignCapacity) << "the static facts are unaffected";
}

TEST_F(WindowsBatteryInfoTest, ProbeSendsOnlyTheStatusQueryEachSampleOnTheCachedDevice)
{
    // #4030: the enumeration, the open and the tag are the rescan's; a sample sends one status IOCTL per battery
    {
        WindowsPowerProbe probe(fakes(), &fakeGetSystemPowerStatus);
        const int opens = fake().opens;
        const int tags = fake().tagQueries;
        const int statuses = fake().statusQueries;
        ASSERT_EQ(gate().passed(), 1) << "the seed's enumeration";
        for (int i = 0; i < 5; ++i)
        {
            fake().capacity = 37'000U - static_cast<ULONG>(i * 100);
            const PowerCounters counters = probe.read();
            EXPECT_DOUBLE_EQ(counters.chargeNowWh, (37'000.0 - (i * 100.0)) / 1000.0) << "a fresh status each sample";
        }
        EXPECT_EQ(fake().statusQueries, statuses + 5);
        EXPECT_EQ(fake().opens, opens);
        EXPECT_EQ(fake().tagQueries, tags);
        EXPECT_EQ(gate().passed(), 1) << "no re-enumeration";
        EXPECT_EQ(fake().closes, 0) << "the device stays open between samples";
    }
    EXPECT_EQ(fake().closes, fake().opens) << "and is closed with the probe";
}

TEST_F(WindowsBatteryInfoTest, ProbeDropsADeviceWhoseTagWentStaleAndTheRescanReopensIt)
{
    WindowsPowerProbe probe(fakes(), &fakeGetSystemPowerStatus);
    EXPECT_DOUBLE_EQ(probe.read().powerNowW, 12.5);
    ASSERT_EQ(fake().opens, 1);

    // The battery is swapped: the slot's tag changes, and the cached one answers ERROR_NO_SUCH_DEVICE
    fake().tag = 8;
    const int before = fake().statusQueries;
    PowerCounters counters = probe.read();
    EXPECT_EQ(fake().statusQueries, before + 1);
    EXPECT_DOUBLE_EQ(counters.powerNowW, 0.0);
    EXPECT_EQ(fake().closes, 1) << "the stale device is dropped and closed";
    counters = probe.read();
    EXPECT_EQ(fake().statusQueries, before + 1) << "not queried again";
    EXPECT_TRUE(probe.capabilities().hasPowerRate) << "what the battery offers stays offered until the rescan";

    // The next rescan (here a change of power source) opens and tags it again
    fake().acLineStatus = 1;
    fake().batteryFlag = BATTERY_FLAG_CHARGING;
    fake().rate = 15'000;
    counters = readUntil(probe, [](const PowerCounters& c) { return c.powerNowW < 0.0; });
    EXPECT_DOUBLE_EQ(counters.powerNowW, -15.0);
    EXPECT_EQ(fake().opens, 2);
    EXPECT_GT(fake().statusQueries, before + 1);
    EXPECT_TRUE(probe.capabilities().hasPowerRate);
}

TEST_F(WindowsBatteryInfoTest, ProbeKeepsADeviceWhoseStatusFailsOnce)
{
    WindowsPowerProbe probe(fakes(), &fakeGetSystemPowerStatus);
    fake().failStatus = true; // A passing failure, not a stale tag
    const PowerCounters failed = probe.read();
    EXPECT_DOUBLE_EQ(failed.powerNowW, 0.0);
    EXPECT_TRUE(probe.capabilities().hasPowerRate);
    fake().failStatus = false;
    EXPECT_DOUBLE_EQ(probe.read().powerNowW, 12.5) << "the same device, asked again";
    EXPECT_EQ(fake().opens, 1);
    EXPECT_EQ(fake().closes, 0);
}

TEST_F(WindowsBatteryInfoTest, ProbeRereadsTheStaticFactsWhenThePowerSourceChanges)
{
    WindowsPowerProbe probe(fakes(), &fakeGetSystemPowerStatus);
    (void) probe.read();
    const int onBattery = fake().informationQueries;

    fake().acLineStatus = 1; // Plugged in: the full-charge capacity is recalibrated across a charge
    fake().batteryFlag = BATTERY_FLAG_CHARGING;
    fake().fullCharged = 50'000;
    PowerCounters counters = readUntil(probe, [](const PowerCounters& c) { return c.chargeFullWh > 49.0; });
    EXPECT_EQ(counters.state, BatteryState::Charging);
    EXPECT_GT(fake().informationQueries, onBattery);
    EXPECT_DOUBLE_EQ(counters.chargeFullWh, 50.0);

    const int onAc = fake().informationQueries;
    counters = probe.read();
    EXPECT_EQ(fake().informationQueries, onAc) << "the same source again: no re-read";
    EXPECT_DOUBLE_EQ(counters.chargeFullWh, 50.0);
}

TEST_F(WindowsBatteryInfoTest, ProbeRereadsTheStaticFactsOnAWorkerSoAStalledDeviceNeverDelaysASample)
{
    // #2731: the re-read -- SetupAPI's enumeration and the battery IOCTLs, which a slow ACPI call can
    // stall -- runs on ts-battery-read. The sampling pass only calls GetSystemPowerStatus.
    WindowsPowerProbe probe(fakes(), &fakeGetSystemPowerStatus);
    const GateOpener opener;
    ASSERT_EQ(gate().passed(), 1) << "the seed, read at construction";

    // The power source changes: a re-read is due, and the battery device stalls
    gate().shut();
    fake().acLineStatus = 1;
    fake().batteryFlag = BATTERY_FLAG_CHARGING;
    fake().fullCharged = 50'000;
    PowerCounters counters = probe.read();
    EXPECT_EQ(counters.state, BatteryState::Charging) << "the live state, from GetSystemPowerStatus";
    EXPECT_DOUBLE_EQ(counters.chargeFullWh, 47.34) << "the facts known so far";
    ASSERT_TRUE(gate().waitForArrival(std::chrono::seconds{5})) << "the worker reached the stalled device";
    EXPECT_EQ(gate().passed(), 1) << "read() had returned without waiting for it";
    EXPECT_EQ(gate().threadDescription(), L"ts-battery-read");
    EXPECT_EQ(BATTERY_READ_THREAD_NAME, "ts-battery-read");

    // Every pass meanwhile reports the live state, and starts no second read
    fake().batteryLifePercent = 81;
    counters = probe.read();
    EXPECT_EQ(counters.chargePercent, 81);
    fake().batteryLifePercent = 82;
    counters = probe.read();
    EXPECT_EQ(counters.chargePercent, 82);
    EXPECT_DOUBLE_EQ(counters.chargeFullWh, 47.34);
    EXPECT_EQ(gate().passed(), 1);
    EXPECT_EQ(gate().waiting(), 1);

    // The device answers: a later pass reports the new facts
    gate().open();
    counters = readUntil(probe, [](const PowerCounters& c) { return c.chargeFullWh > 49.0; });
    EXPECT_DOUBLE_EQ(counters.chargeFullWh, 50.0);
    EXPECT_EQ(counters.chargePercent, 82);
    EXPECT_EQ(gate().passed(), 2);
    EXPECT_EQ(gate().waiting(), 0);
}

TEST_F(WindowsBatteryInfoTest, AChangeDuringARereadHasTheDeviceReadOnceMore)
{
    // #2731: the re-read in flight may predate the change, so another follows it; nothing is lost and
    // nothing piles up
    WindowsPowerProbe probe(fakes(), &fakeGetSystemPowerStatus);
    const GateOpener opener;

    gate().shut();
    fake().acLineStatus = 1; // On AC: a re-read starts and stalls
    fake().batteryFlag = BATTERY_FLAG_CHARGING;
    (void) probe.read();
    ASSERT_TRUE(gate().waitForArrival(std::chrono::seconds{5}));

    fake().acLineStatus = 0; // Back on battery while it runs: due again
    fake().batteryFlag = BATTERY_FLAG_HIGH;
    fake().fullCharged = 46'000;
    (void) probe.read();
    (void) probe.read();
    EXPECT_EQ(gate().waiting(), 1) << "one worker at a time";

    gate().open();
    const PowerCounters counters = readUntil(probe, [](const PowerCounters& c) { return c.chargeFullWh < 47.0; });
    EXPECT_DOUBLE_EQ(counters.chargeFullWh, 46.0);
    EXPECT_TRUE(gate().waitForPassed(3, std::chrono::seconds{5})) << "the seed, the stalled read and the one after it";

    (void) probe.read();
    (void) probe.read();
    EXPECT_EQ(gate().passed(), 3) << "the same source again: no further read";
}

TEST_F(WindowsBatteryInfoTest, AReReadThatThrowsAStdExceptionIsLoggedAndReadsAsNoFacts)
{
    // The body catches a std::exception itself, as the one-shot thread did: the re-read reads as no facts,
    // and the worker goes on (#3343)
    const LogCapture log;
    WindowsPowerProbe probe(fakes(), &fakeGetSystemPowerStatus);
    fake().enumerateThrows = EnumerateThrows::StdException;
    fake().acLineStatus = 1; // Plugged in: a re-read is due
    fake().batteryFlag = BATTERY_FLAG_CHARGING;
    PowerCounters counters = readUntil(probe, [](const PowerCounters& c) { return c.chargeDesignWh <= 0.0; });
    EXPECT_DOUBLE_EQ(counters.chargeDesignWh, 0.0);
    EXPECT_EQ(counters.state, BatteryState::Charging) << "the live state, from GetSystemPowerStatus";
    EXPECT_EQ(log.count("the battery read failed: SetupAPI went away"), 1U);

    // The next re-read runs, and answers
    fake().enumerateThrows = EnumerateThrows::Nothing;
    fake().acLineStatus = 0;
    fake().batteryFlag = BATTERY_FLAG_HIGH;
    counters = readUntil(probe, [](const PowerCounters& c) { return c.chargeDesignWh > 0.0; });
    EXPECT_DOUBLE_EQ(counters.chargeDesignWh, 52.6);
    EXPECT_EQ(log.count("re-reads have stopped"), 0U);
}

TEST_F(WindowsBatteryInfoTest, AReReadThatThrowsSomethingElseEndsTheWorkerNotTheProcess)
{
    // #3343: what the body doesn't catch, Domain::Worker does. It used to escape the one-shot thread and
    // terminate TaskSmack; now the worker ends Failed, read() logs why once, keeps the facts read so far,
    // and goes on reporting the live state. No re-read runs after it.
    const LogCapture log;
    WindowsPowerProbe probe(fakes(), &fakeGetSystemPowerStatus);
    ASSERT_EQ(gate().passed(), 1) << "the seed, read at construction";
    fake().enumerateThrows = EnumerateThrows::NonStdException;
    fake().acLineStatus = 1;
    fake().batteryFlag = BATTERY_FLAG_CHARGING;
    PowerCounters counters = probe.read();
    ASSERT_TRUE(gate().waitForPassed(2, std::chrono::seconds{5})) << "the worker reached the throwing device";

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{5};
    while (log.count("re-reads have stopped") == 0 && std::chrono::steady_clock::now() < deadline)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds{1});
        counters = probe.read();
    }
    EXPECT_EQ(log.count("the battery re-reads have stopped (Unknown error)"), 1U) << "Worker's reason for a non-std exception";
    EXPECT_EQ(counters.state, BatteryState::Charging);
    EXPECT_DOUBLE_EQ(counters.chargeDesignWh, 52.6) << "the facts read so far are kept";
    EXPECT_EQ(counters.manufacturer, "Contoso");

    // A later change starts no re-read (the worker answers Closed), and isn't logged again
    fake().enumerateThrows = EnumerateThrows::Nothing;
    fake().acLineStatus = 0;
    fake().batteryFlag = BATTERY_FLAG_HIGH;
    fake().batteryLifePercent = 79;
    counters = probe.read();
    EXPECT_EQ(counters.state, BatteryState::Discharging);
    EXPECT_EQ(counters.chargePercent, 79);
    EXPECT_DOUBLE_EQ(counters.chargeDesignWh, 52.6);
    (void) probe.read();
    EXPECT_EQ(gate().passed(), 2);
    EXPECT_EQ(log.count("re-reads have stopped"), 1U);
}

TEST_F(WindowsBatteryInfoTest, ProbeWithNoBatteryReadsNoDeviceFacts)
{
    fake().acLineStatus = 1;
    fake().batteryFlag = BATTERY_FLAG_NO_BATTERY;
    WindowsPowerProbe probe(fakes(), &fakeGetSystemPowerStatus);
    EXPECT_FALSE(probe.capabilities().hasBattery);
    const int afterConstruction = fake().informationQueries;
    const PowerCounters counters = probe.read();
    EXPECT_EQ(counters.state, BatteryState::NotPresent);
    EXPECT_DOUBLE_EQ(counters.chargeDesignWh, 0.0);
    EXPECT_TRUE(counters.manufacturer.empty());
    EXPECT_EQ(fake().informationQueries, afterConstruction);
}

TEST_F(WindowsBatteryInfoTest, ProbeOffersABatteryInsertedAfterStart)
{
    // #2413: started with the battery out, then the battery is inserted
    fake().acLineStatus = 1;
    fake().batteryFlag = BATTERY_FLAG_NO_BATTERY;
    fake().paths.clear();
    WindowsPowerProbe probe(fakes(), &fakeGetSystemPowerStatus);
    EXPECT_FALSE(probe.capabilities().hasBattery);
    EXPECT_FALSE(probe.capabilities().hasDesignCapacity);

    fake().batteryFlag = BATTERY_FLAG_CHARGING;
    fake().batteryLifePercent = 40;
    fake().paths = FakeBattery{}.paths;
    const PowerCounters counters = readUntil(probe, [](const PowerCounters& c) { return c.chargeDesignWh > 0.0; });
    EXPECT_EQ(counters.state, BatteryState::Charging);
    EXPECT_DOUBLE_EQ(counters.chargeDesignWh, 52.6) << "the new battery is read at once (on the worker), not in five minutes";
    const PowerCapabilities caps = probe.capabilities();
    EXPECT_TRUE(caps.hasBattery);
    EXPECT_TRUE(caps.hasChargePercent);
    EXPECT_TRUE(caps.hasDesignCapacity);
    EXPECT_TRUE(caps.hasHealthPercent);
    EXPECT_TRUE(caps.hasCycleCount);
    EXPECT_TRUE(caps.hasTechnology);

    // And removed again: no battery and none of its details, though the device last answered
    fake().batteryFlag = BATTERY_FLAG_NO_BATTERY;
    EXPECT_EQ(probe.read().state, BatteryState::NotPresent);
    const PowerCapabilities removed = probe.capabilities();
    EXPECT_FALSE(removed.hasBattery);
    EXPECT_FALSE(removed.hasChargePercent || removed.hasTimeEstimates);
    EXPECT_FALSE(removed.hasDesignCapacity || removed.hasHealthPercent || removed.hasCycleCount || removed.hasTechnology);
}

TEST_F(WindowsBatteryInfoTest, ProbeOffersDetailsTheBatteryFirstAnsweredLate)
{
    // #2413: the battery driver doesn't answer yet at start (right after resume, say)
    fake().failInformation = true;
    WindowsPowerProbe probe(fakes(), &fakeGetSystemPowerStatus);
    EXPECT_TRUE(probe.capabilities().hasBattery);
    EXPECT_FALSE(probe.capabilities().hasDesignCapacity);

    // It answers by the next re-read (here a change of power source; the periodic one works alike)
    fake().failInformation = false;
    fake().acLineStatus = 1;
    fake().batteryFlag = BATTERY_FLAG_CHARGING;
    (void) readUntil(probe, [](const PowerCounters& c) { return c.chargeDesignWh > 0.0; });
    const PowerCapabilities caps = probe.capabilities();
    EXPECT_TRUE(caps.hasDesignCapacity) << "not 'Not reported' for the whole session";
    EXPECT_TRUE(caps.hasHealthPercent);
    EXPECT_TRUE(caps.hasCycleCount);
    EXPECT_TRUE(caps.hasTechnology);
}

TEST_F(WindowsBatteryInfoTest, FailedPowerStatusIsNoBatteryAndAnUnknownState)
{
    fake().failPowerStatus = true;
    WindowsPowerProbe probe(fakes(), &fakeGetSystemPowerStatus);
    const PowerCapabilities caps = probe.capabilities();
    EXPECT_FALSE(caps.hasBattery);
    EXPECT_FALSE(caps.hasChargePercent);
    EXPECT_FALSE(caps.hasTimeEstimates);

    const int afterConstruction = fake().informationQueries;
    const PowerCounters counters = probe.read();
    EXPECT_EQ(counters.state, BatteryState::Unknown);
    EXPECT_DOUBLE_EQ(counters.chargeDesignWh, 0.0) << "a failed read reports no battery facts";
    EXPECT_EQ(fake().informationQueries, afterConstruction);
}

} // namespace
} // namespace Platform::Windows
