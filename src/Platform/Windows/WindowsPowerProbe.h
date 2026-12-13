#pragma once

#include "Domain/Worker.h"
#include "Platform/IPowerProbe.h"
#include "WindowsBatteryInfo.h"

#include <chrono>
#include <cstdint>

// clang-format off
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h> // GetSystemPowerStatus
// clang-format on

namespace Platform
{

/// Windows implementation of IPowerProbe.
/// Reads the live charge state from GetSystemPowerStatus on every read(), and the battery's static facts
/// (design and full-charge capacity, cycle count, chemistry, manufacturer, model) from the battery device
/// (WindowsBatteryInfo.h, #1523): once at construction, then again only when a battery appears, the power
/// source changes or every BATTERY_INFO_REFRESH_SECONDS, never per sample. Each re-read runs on the
/// ts-battery-read worker (a Domain::Worker, #2731, #3343): the SetupAPI enumeration and the battery
/// IOCTLs can stall on a slow ACPI call, which must never stretch the sampling pass that calls read().
/// read() takes a finished re-read's result at its next pass. The capabilities are recomputed on every
/// read(), so a battery inserted or removed after start, or details first answered late, show (#2413).
/// The live rate, remaining Wh and voltage (#4030) change every sample, so read() sends
/// IOCTL_BATTERY_QUERY_STATUS to each battery device the last re-read left open and tagged: one IOCTL
/// per battery per sample, never an enumeration, open or tag query. A device whose tag has gone stale
/// is dropped, and the next re-read opens it again.
class WindowsPowerProbe : public IPowerProbe
{
  public:
    /// GetSystemPowerStatus's signature, so tests can report a battery, a failure or a power-source change.
    using GetSystemPowerStatusFn = BOOL(WINAPI*)(LPSYSTEM_POWER_STATUS);

    WindowsPowerProbe();
    /// With the battery device calls, and optionally GetSystemPowerStatus, injected (tests, #1395).
    explicit WindowsPowerProbe(const Windows::BatteryDeviceFunctions& batteryApi,
                               GetSystemPowerStatusFn getSystemPowerStatus = &::GetSystemPowerStatus);
    /// Waits for a battery re-read still running (the worker's stop()).
    ~WindowsPowerProbe() override = default;

    WindowsPowerProbe(const WindowsPowerProbe&) = delete;
    WindowsPowerProbe& operator=(const WindowsPowerProbe&) = delete;
    // Not movable: the worker holds `this`, and nothing moves a probe (they live behind unique_ptr)
    WindowsPowerProbe(WindowsPowerProbe&&) = delete;
    WindowsPowerProbe& operator=(WindowsPowerProbe&&) = delete;

    [[nodiscard]] PowerCounters read() override;
    [[nodiscard]] PowerCapabilities capabilities() const override;

  private:
    /// One re-read of the battery's static facts, as the worker's job; it carries nothing.
    struct BatteryInfoReread
    {};
    using BatteryInfoWorker = Domain::Worker<BatteryInfoReread, Windows::BatteryScan>;

    /// Have the worker re-read the battery's static facts or, while it reads, have it read again once
    /// its result is taken: the running read may predate the change that asked for this one.
    void requestBatteryInfoRefresh(bool isOnAc);
    void startBatteryInfoRefresh();
    /// A finished re-read's result into m_BatteryInfo, and the re-read deferred behind it started.
    void takeFinishedBatteryInfo();
    /// Logs, once, why the worker has ended (WorkerState::Failed); the facts read so far are kept.
    void reportBatteryInfoWorkerFailed();
    /// The cached devices' status into @p counters (#4030), dropping a device whose tag has gone stale.
    void readBatteryStatus(PowerCounters& counters);
    /// m_Capabilities from this power status and m_Battery; read() calls it every sample (#2413).
    void updateCapabilities(const SYSTEM_POWER_STATUS& status);

    PowerCapabilities m_Capabilities;
    Windows::BatteryDeviceFunctions m_BatteryApi; // Fixed after construction: the worker reads it
    GetSystemPowerStatusFn m_GetSystemPowerStatus;
    // The thread that calls read() owns these: the facts read() reports, when the last re-read started
    // and under which power source, and whether a worker's result is still to come
    Windows::BatteryScan m_Battery;
    // What the devices' status has given since the last re-read was taken: offered from then on, so one
    // sample's unknown value doesn't take the figure away (#4030)
    bool m_StatusGaveRate = false;
    bool m_StatusGaveCapacity = false;
    bool m_StatusGaveVoltage = false;
    bool m_BatteryDropped = false; ///< A device whose tag went stale is out of m_Battery.devices until the next re-read (#4054)
    std::chrono::steady_clock::time_point m_BatteryInfoReadAt;
    bool m_BatteryInfoOnAc = false;
    bool m_BatteryInfoRefreshing = false;        ///< A re-read's result has not been taken yet
    bool m_BatteryInfoRefreshAgain = false;      ///< Once it is, read again: a change came while it ran
    bool m_BatteryInfoFailureReported = false;   ///< reportBatteryInfoWorkerFailed() has logged
    std::uint64_t m_TakenBatteryInfoVersion = 0; ///< The worker's last publication read() has taken
    BatteryInfoWorker m_BatteryInfoWorker;       // Last: stopped and joined first, while the rest is alive
};

} // namespace Platform
