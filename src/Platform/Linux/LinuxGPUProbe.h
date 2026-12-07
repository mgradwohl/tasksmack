#pragma once

#include "Platform/GPUTypes.h"
#include "Platform/IGPUProbe.h"

#include <memory>
#include <string>
#include <vector>

namespace Platform
{

class NVMLGPUProbe;
class AccelNpuProbe;
class DRMGPUProbe;
class ROCmGPUProbe;

/// Composite Linux GPU probe that delegates to vendor-specific probes.
/// Phase 4: Uses NVML for NVIDIA GPUs
/// Phase 5: Uses DRM for Intel GPUs
/// Phase 6: Uses ROCm for AMD GPUs, or DRM's amdgpu sysfs where ROCm SMI isn't installed (#4886)
class LinuxGPUProbe : public IGPUProbe
{
  public:
    /// `drmBasePath` and `pciDevicesRoot` are the sysfs roots the vendor probes read; tests pass a
    /// fake tree. Each adapter's GPUInfo::sensorCapabilities says which of the OR'd capabilities()
    /// it actually reports (#1112).
    /// @param accelClassRoot where NPUs and compute accelerators are listed (#1827)
    explicit LinuxGPUProbe(const std::string& drmBasePath = "/sys/class/drm",
                           const std::string& pciDevicesRoot = "/sys/bus/pci/devices",
                           std::string accelClassRoot = "/sys/class/accel");
    /// The same, with @p drmProbe as the Intel DRM probe and @p amdProbe as the amdgpu one (CardKind::Amd):
    /// tests hand them a fake sysfs and /proc tree, so their figures can be checked through the
    /// composite (#2892, #2589, #4886).
    LinuxGPUProbe(std::unique_ptr<DRMGPUProbe> drmProbe,
                  std::unique_ptr<DRMGPUProbe> amdProbe,
                  const std::string& pciDevicesRoot,
                  std::string accelClassRoot);
    ~LinuxGPUProbe() override;

    // Rule of 5
    LinuxGPUProbe(const LinuxGPUProbe&) = delete;
    LinuxGPUProbe& operator=(const LinuxGPUProbe&) = delete;
    LinuxGPUProbe(LinuxGPUProbe&&) = delete;
    LinuxGPUProbe& operator=(LinuxGPUProbe&&) = delete;

    [[nodiscard]] std::vector<GPUInfo> enumerateGPUs() override;
    [[nodiscard]] std::vector<GPUCounters> readGPUCounters() override;
    [[nodiscard]] std::vector<ProcessGPUCounters> readProcessGPUCounters() override;
    [[nodiscard]] GPUCapabilities capabilities() const override;
    /// Rescans every vendor probe, available or not -- a probe with no device at startup can gain
    /// one (a hot-plugged eGPU) -- and reports whether any of them changed (#1116, #1289).
    [[nodiscard]] bool rescanGPUs(GPURescan depth) override;

  private:
    std::unique_ptr<NVMLGPUProbe> m_NVMLProbe;
    std::unique_ptr<DRMGPUProbe> m_DRMProbe;
    std::unique_ptr<ROCmGPUProbe> m_ROCmProbe;
    /// The amdgpu cards. While ROCm SMI runs, their DRM clients only, for ROCm's GPUs' per-process
    /// figures (#2589): ROCm SMI has none, and its processes carry ROCm's GPU ids. Without ROCm SMI it
    /// lists the cards and reads their sensors from sysfs itself (#4886), or an AMD GPU had no GPU tab.
    std::unique_ptr<DRMGPUProbe> m_AmdProbe;

    [[nodiscard]] bool rocmAvailable() const;
    /// Whether ROCm SMI listed the amdgpu cards when shareRocmIds() last told m_AmdProbe: a rescan that finds
    /// it started or stopped since moves the cards between the two probes, a change GPUModel must hear of.
    bool m_AmdListedByRocm{false};
    /// Whether m_AmdProbe has cards and ROCm SMI ids to label their clients with.
    [[nodiscard]] bool amdClientsActive() const;
    /// Whether m_AmdProbe has cards and lists them itself, ROCm SMI not running (#4886).
    [[nodiscard]] bool amdSysfsActive() const;
    /// Tells m_AmdProbe whether ROCm SMI lists the cards, and hands it ROCm's ids for them, after ROCm
    /// (re)enumerates: ROCm SMI starting or stopping at a rescan moves the cards between the two.
    void shareRocmIds();
    std::unique_ptr<AccelNpuProbe> m_AccelProbe; // NPUs and compute accelerators (#1827)
};

} // namespace Platform
