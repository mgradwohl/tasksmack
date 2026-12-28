#pragma once

// What hands each sampler's newest reading to the alerts (#3078): one AlertTap per domain, added to that domain's
// sampler after its model. A pass that published nothing new (the read failed) is handed on as a missing reading, so
// an old value never counts twice.

#include "Domain/AlertMonitor.h"

#include <functional>
#include <memory>
#include <thread>

namespace Domain
{

class ProcessModel;
class SensorModel;
class SystemModel;

/// CPU and memory.
[[nodiscard]] std::shared_ptr<AlertTap> makeSystemAlertTap(std::shared_ptr<const SystemModel> model, std::shared_ptr<AlertMonitor> monitor);

/// The CPU's temperature.
[[nodiscard]] std::shared_ptr<AlertTap> makeSensorAlertTap(std::shared_ptr<const SensorModel> model, std::shared_ptr<AlertMonitor> monitor);

/// Every process's CPU. @p logicalProcessors is asked at each sample, so a processor added or taken offline counts from
/// the next one (#5302). The default counts the processors that the process model's CPU total covers: those online, and
/// on Windows those of one processor group, as GetSystemTimes does.
[[nodiscard]] std::shared_ptr<AlertTap>
makeProcessAlertTap(std::shared_ptr<const ProcessModel> model,
                    std::shared_ptr<AlertMonitor> monitor,
                    std::function<unsigned()> logicalProcessors = &std::thread::hardware_concurrency);

} // namespace Domain
