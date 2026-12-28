#include "AlertTaps.h"

#include "Domain/AlertMonitor.h"
#include "Domain/ProcessModel.h"
#include "Domain/ProcessSnapshot.h"
#include "Domain/SensorHomes.h"
#include "Domain/SensorModel.h"
#include "Domain/SystemModel.h"
#include "Domain/SystemSnapshot.h"

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <utility>
#include <vector>

namespace Domain
{

std::shared_ptr<AlertTap> makeSystemAlertTap(std::shared_ptr<const SystemModel> model, std::shared_ptr<AlertMonitor> monitor)
{
    return std::make_shared<AlertTap>(
        [model = std::move(model), monitor = std::move(monitor), seen = std::uint64_t{0}] mutable
        {
            const auto publication = model->publication();
            const bool fresh = publication->sampleVersion != seen; // not `version`: a new history window republishes an old sample
            seen = publication->sampleVersion;
            const auto now = std::chrono::steady_clock::now();
            const SystemSnapshot& snapshot = publication->snapshot;
            // A CPU reading that failed is NaN, which the watch takes as missing; a memory one is a total of 0.
            const std::optional<double> cpuPercent = fresh ? std::optional(snapshot.cpuTotal.totalPercent) : std::nullopt;
            const std::optional<double> memoryPercent =
                fresh && snapshot.memoryTotalBytes > 0 ? std::optional(snapshot.memoryUsedPercent) : std::nullopt;
            const bool cpu = monitor->observe(AlertKind::Cpu, now, cpuPercent);
            const bool memory = monitor->observe(AlertKind::Memory, now, memoryPercent);
            return cpu || memory;
        });
}

std::shared_ptr<AlertTap> makeSensorAlertTap(std::shared_ptr<const SensorModel> model, std::shared_ptr<AlertMonitor> monitor)
{
    return std::make_shared<AlertTap>(
        [model = std::move(model), monitor = std::move(monitor), seen = std::uint64_t{0}] mutable
        {
            const auto publication = model->publication();
            const bool fresh = publication->version != seen;
            seen = publication->version;
            const HomedSensor* const sensor = fresh ? cpuTemperature(publication->homes) : nullptr;
            // A fresh sample with no CPU temperature in it: this machine reads none, which the Alerts dialog says (#5296).
            const bool sourceChanged = fresh && monitor->noteSource(AlertKind::CpuTemperature, sensor != nullptr);
            const bool listChanged = monitor->observe(AlertKind::CpuTemperature,
                                                      std::chrono::steady_clock::now(),
                                                      sensor != nullptr ? std::optional(sensor->reading.value) : std::nullopt);
            return sourceChanged || listChanged;
        });
}

std::shared_ptr<AlertTap> makeProcessAlertTap(std::shared_ptr<const ProcessModel> model,
                                              std::shared_ptr<AlertMonitor> monitor,
                                              std::function<unsigned()> logicalProcessors)
{
    return std::make_shared<AlertTap>(
        [model = std::move(model),
         monitor = std::move(monitor),
         logicalProcessors = std::move(logicalProcessors),
         seen = std::uint64_t{0}] mutable
        {
            std::shared_ptr<const std::vector<ProcessSnapshot>> rows;
            const bool fresh = model->tryCopySnapshotsIfNewer(seen, rows, seen);
            return monitor->observeProcesses(std::chrono::steady_clock::now(),
                                             fresh && rows != nullptr ? std::span<const ProcessSnapshot>(*rows)
                                                                      : std::span<const ProcessSnapshot>{},
                                             logicalProcessors());
        });
}

} // namespace Domain
