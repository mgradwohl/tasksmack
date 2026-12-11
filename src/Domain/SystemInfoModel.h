#pragma once

#include "Domain/CrashHistory.h"
#include "Domain/PublicationSlot.h"
#include "Platform/ISystemInfoProbe.h"
#include "ThreadSafety.h"

#include <atomic>
#include <cstdint>
#include <expected>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace Domain
{

/// One immutable read of the System Information page's static facts (#1399). Each section's raw
/// facts are a member; a new section adds one.
struct SystemInfoSnapshot
{
    std::uint64_t version = 0;           ///< 0 until the first read.
    std::uint64_t readAtUnixSeconds = 0; ///< When the read started (#1773).
    Platform::OsInfo os;
    Platform::FirmwareInfo firmware;
    Platform::MemoryModulesInfo memory;
    Platform::CommitPagingInfo paging;
    Platform::StorageInfo storage;
    Platform::GraphicsInfo graphics;
    Platform::PlatformSecurityInfo security;
    Platform::SensorsInfo sensors;
    Platform::DevicesInfo devices;
    Platform::DriversInfo drivers;
    Platform::CrashesInfo crashes;
    Platform::NetworkAdaptersInfo adapters;
    Platform::BootPerformanceInfo boot;
    /// This read asked the probe for the Wi-Fi details that can raise a location prompt (#1782).
    bool wifiDetailsIncluded = false;
    /// This read looked the public addresses up (#1518): the user asked, and the probe can.
    bool publicIpIncluded = false;
    /// The public addresses, when publicIpIncluded.
    Platform::PublicIpInfo publicIp;
};

/// Reads the static facts on demand (once when the page first shows, and on Refresh), never per tick,
/// and publishes each read as an immutable SystemInfoSnapshot the UI adopts by pointer.
class SystemInfoModel
{
  public:
    /// @param crashHistory The shared crash cache Process Details shows (#1675), handed each read's
    ///        crashes so it need not read them again; null for none.
    explicit SystemInfoModel(std::unique_ptr<Platform::ISystemInfoProbe> probe, std::shared_ptr<CrashHistory> crashHistory = nullptr);

    /// Reads every section and publishes the result. Thread-safe; reads are serialised. Called off the
    /// UI thread.
    void read() TS_EXCLUDES(m_ReadMutex);

    /// read(), for a worker thread: a read that throws is caught here, on the thread that threw it, and
    /// only its message is returned (a copy), so no exception object reaches another thread through a
    /// future (#1685, #1706). @return Nothing when the read succeeded; else the exception's what(), or
    /// "unknown error" for a throw that isn't a std::exception (#4432: an error, not an optional that means
    /// failure). Only building that message (bad_alloc) can still escape.
    [[nodiscard]] std::expected<void, std::string> tryRead() TS_EXCLUDES(m_ReadMutex);

    /// The newest read (an empty version-0 one before the first).
    [[nodiscard]] std::shared_ptr<const SystemInfoSnapshot> snapshot() const noexcept
    {
        return m_Slot.load();
    }

    [[nodiscard]] std::uint64_t version() const noexcept
    {
        return m_Slot.version();
    }

    /// From now on, every read() asks the probe for the Wi-Fi details too, which can raise a Windows
    /// location prompt (#1782): the user clicked "Show Wi-Fi details". The choice holds for the model's
    /// life (the session). Thread-safe; takes effect from the next read() that starts.
    void includeWifiDetails() noexcept
    {
        m_IncludeWifiDetails.store(true, std::memory_order_relaxed);
    }

    /// Whether includeWifiDetails() was called.
    [[nodiscard]] bool wifiDetailsIncluded() const noexcept
    {
        return m_IncludeWifiDetails.load(std::memory_order_relaxed);
    }

    /// From now on, every read() also looks the public addresses up (#1518), which sends a query to a
    /// DNS resolver off the machine: the user clicked "Show public IP". The choice holds for the model's
    /// life (the session). Thread-safe; takes effect from the next read() that starts.
    void includePublicIp() noexcept
    {
        m_IncludePublicIp.store(true, std::memory_order_relaxed);
    }

    /// Whether includePublicIp() was called.
    [[nodiscard]] bool publicIpIncluded() const noexcept
    {
        return m_IncludePublicIp.load(std::memory_order_relaxed);
    }

    /// What the probe can read, fixed at construction.
    [[nodiscard]] Platform::SystemInfoCapabilities capabilities() const
    {
        return m_Capabilities;
    }

  private:
    std::unique_ptr<Platform::ISystemInfoProbe> m_Probe TS_PT_GUARDED_BY(m_ReadMutex);
    Platform::SystemInfoCapabilities m_Capabilities; // fixed at construction
    std::shared_ptr<CrashHistory> m_CrashHistory;    // may be null
    std::atomic<bool> m_IncludeWifiDetails{false};   // set from the UI thread, read by read() (#1782)
    std::atomic<bool> m_IncludePublicIp{false};      // set from the UI thread, read by read() (#1518)
    std::mutex m_ReadMutex;
    std::uint64_t m_LastVersion TS_GUARDED_BY(m_ReadMutex) = 0;
    PublicationSlot<SystemInfoSnapshot> m_Slot;
};

} // namespace Domain
