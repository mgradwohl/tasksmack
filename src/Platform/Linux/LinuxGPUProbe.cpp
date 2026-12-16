#include "LinuxGPUProbe.h"

#include "AccelNpuProbe.h"
#include "DRMGPUProbe.h"
#include "NVMLGPUProbe.h"
#include "Platform/GPUTypes.h"
#include "ROCmGPUProbe.h"

#include <spdlog/spdlog.h>

#include <cstddef>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace Platform
{

LinuxGPUProbe::LinuxGPUProbe(const std::string& drmBasePath, const std::string& pciDevicesRoot, std::string accelClassRoot)
    : LinuxGPUProbe(std::make_unique<DRMGPUProbe>(drmBasePath),
                    std::make_unique<DRMGPUProbe>(
                        drmBasePath, DRMGPUProbe::VramQuery{}, "/proc", DRMGPUProbe::MonotonicClock{}, DRMGPUProbe::CardKind::Amd),
                    pciDevicesRoot,
                    std::move(accelClassRoot))
{}

LinuxGPUProbe::LinuxGPUProbe(std::unique_ptr<DRMGPUProbe> drmProbe,
                             std::unique_ptr<DRMGPUProbe> amdProbe,
                             const std::string& pciDevicesRoot,
                             std::string accelClassRoot)
    : m_NVMLProbe(std::make_unique<NVMLGPUProbe>(pciDevicesRoot)),
      m_DRMProbe(std::move(drmProbe)),
      m_ROCmProbe(std::make_unique<ROCmGPUProbe>(pciDevicesRoot)),
      m_AmdProbe(std::move(amdProbe)),
      m_AccelProbe(std::make_unique<AccelNpuProbe>(std::move(accelClassRoot)))
{
    shareRocmIds();
    std::vector<std::string> probes;
    if (m_NVMLProbe->isAvailable())
    {
        probes.emplace_back("NVML");
    }
    if (m_DRMProbe->isAvailable())
    {
        probes.emplace_back("DRM");
    }
    if (m_ROCmProbe->isAvailable())
    {
        probes.emplace_back("ROCm");
    }
    if (amdSysfsActive())
    {
        probes.emplace_back("amdgpu sysfs");
    }
    if (m_AccelProbe->isAvailable())
    {
        probes.emplace_back("accel");
    }

    std::string probeSummary = probes.empty() ? "None" : "";
    for (std::size_t i = 0; i < probes.size(); ++i)
    {
        probeSummary += probes[i];
        if (i < probes.size() - 1)
        {
            probeSummary += " + ";
        }
    }

    spdlog::debug("LinuxGPUProbe: Initialized with {} probe(s)", probeSummary);
}

LinuxGPUProbe::~LinuxGPUProbe() = default;

bool LinuxGPUProbe::rocmAvailable() const
{
    return m_ROCmProbe && m_ROCmProbe->isAvailable();
}

bool LinuxGPUProbe::amdClientsActive() const
{
    return m_AmdProbe && m_AmdProbe->isAvailable() && rocmAvailable();
}

bool LinuxGPUProbe::amdSysfsActive() const
{
    return m_AmdProbe && m_AmdProbe->isAvailable() && !rocmAvailable();
}

void LinuxGPUProbe::shareRocmIds()
{
    if (!m_AmdProbe)
    {
        return;
    }
    m_AmdListedByRocm = rocmAvailable();
    m_AmdProbe->setRocmListsCards(m_AmdListedByRocm);
    if (m_ROCmProbe)
    {
        m_AmdProbe->setClientGpuIds(m_ROCmProbe->gpuIdsByPciAddress());
    }
}

std::vector<GPUInfo> LinuxGPUProbe::enumerateGPUs()
{
    std::vector<GPUInfo> gpus;

    // Phase 4: Try NVML first (NVIDIA)
    if (m_NVMLProbe && m_NVMLProbe->isAvailable())
    {
        auto nvmlGPUs = m_NVMLProbe->enumerateGPUs();
        gpus.insert(gpus.end(), nvmlGPUs.begin(), nvmlGPUs.end());
    }

    // Phase 5: Try DRM (Intel)
    if (m_DRMProbe && m_DRMProbe->isAvailable())
    {
        auto drmGPUs = m_DRMProbe->enumerateGPUs();
        gpus.insert(gpus.end(), drmGPUs.begin(), drmGPUs.end());
    }

    // Phase 6: Try ROCm (AMD)
    if (m_ROCmProbe && m_ROCmProbe->isAvailable())
    {
        auto rocmGPUs = m_ROCmProbe->enumerateGPUs();
        gpus.insert(gpus.end(), rocmGPUs.begin(), rocmGPUs.end());
        shareRocmIds();
    }
    else if (amdSysfsActive())
    {
        // No ROCm SMI: the amdgpu cards from sysfs, as the Intel ones are (#4886)
        auto amdGPUs = m_AmdProbe->enumerateGPUs();
        gpus.insert(gpus.end(), amdGPUs.begin(), amdGPUs.end());
    }

    // NPUs and compute accelerators, from the accel subsystem (#1827). Listed even when none is now:
    // a rescan may find one.
    if (m_AccelProbe)
    {
        auto accelerators = m_AccelProbe->enumerateGPUs();
        gpus.insert(gpus.end(), accelerators.begin(), accelerators.end());
    }

    if (gpus.empty())
    {
        spdlog::debug("LinuxGPUProbe: No GPU vendor libraries available");
    }

    return gpus;
}

std::vector<GPUCounters> LinuxGPUProbe::readGPUCounters()
{
    std::vector<GPUCounters> counters;

    // Phase 4: NVML metrics for NVIDIA GPUs
    if (m_NVMLProbe && m_NVMLProbe->isAvailable())
    {
        auto nvmlCounters = m_NVMLProbe->readGPUCounters();
        counters.insert(counters.end(), nvmlCounters.begin(), nvmlCounters.end());
    }

    // Phase 5: DRM metrics for Intel GPUs
    if (m_DRMProbe && m_DRMProbe->isAvailable())
    {
        auto drmCounters = m_DRMProbe->readGPUCounters();
        counters.insert(counters.end(), drmCounters.begin(), drmCounters.end());
    }

    // Phase 6: ROCm metrics for AMD GPUs
    if (m_ROCmProbe && m_ROCmProbe->isAvailable())
    {
        auto rocmCounters = m_ROCmProbe->readGPUCounters();
        counters.insert(counters.end(), rocmCounters.begin(), rocmCounters.end());
    }
    // The amdgpu cards' clients, read now for readProcessGPUCounters(); ROCm reports the cards (#2589).
    if (amdClientsActive())
    {
        static_cast<void>(m_AmdProbe->readGPUCounters());
    }
    // Without ROCm SMI, the cards' sensors from sysfs, and their clients with them (#4886).
    else if (amdSysfsActive())
    {
        auto amdCounters = m_AmdProbe->readGPUCounters();
        counters.insert(counters.end(), amdCounters.begin(), amdCounters.end());
    }

    // NPU busy time (#1827)
    if (m_AccelProbe)
    {
        auto accelCounters = m_AccelProbe->readGPUCounters();
        counters.insert(counters.end(), accelCounters.begin(), accelCounters.end());
    }

    return counters;
}

std::vector<ProcessGPUCounters> LinuxGPUProbe::readProcessGPUCounters()
{
    std::vector<ProcessGPUCounters> counters;

    // Phase 4: NVML per-process metrics for NVIDIA
    if (m_NVMLProbe && m_NVMLProbe->isAvailable())
    {
        auto nvmlCounters = m_NVMLProbe->readProcessGPUCounters();
        counters.insert(counters.end(), nvmlCounters.begin(), nvmlCounters.end());
    }

    // Phase 5: DRM per-process metrics for Intel GPUs, from the clients' fdinfo the last readGPUCounters()
    // read (#2589, #2892)
    if (m_DRMProbe && m_DRMProbe->isAvailable())
    {
        auto drmCounters = m_DRMProbe->readProcessGPUCounters();
        counters.insert(counters.end(), drmCounters.begin(), drmCounters.end());
    }

    // Phase 6: AMD per-process metrics: ROCm SMI has none, so they come from the amdgpu cards' DRM
    // clients, under ROCm's GPU ids (#2589), or the cards' own without ROCm SMI (#4886)
    if (amdClientsActive() || amdSysfsActive())
    {
        auto amdCounters = m_AmdProbe->readProcessGPUCounters();
        counters.insert(counters.end(), amdCounters.begin(), amdCounters.end());
    }

    // NPU and compute-accelerator memory per process, from the accel clients' fdinfo (#1827).
    if (m_AccelProbe && m_AccelProbe->isAvailable())
    {
        auto accelCounters = m_AccelProbe->readProcessGPUCounters();
        counters.insert(counters.end(), accelCounters.begin(), accelCounters.end());
    }

    return counters;
}

bool LinuxGPUProbe::rescanGPUs(GPURescan depth)
{
    // Every probe is rescanned, so no short-circuit: one changing doesn't excuse the others.
    const bool nvmlChanged = m_NVMLProbe && m_NVMLProbe->rescanGPUs(depth);
    const bool drmChanged = m_DRMProbe && m_DRMProbe->rescanGPUs(depth);
    const bool rocmChanged = m_ROCmProbe && m_ROCmProbe->rescanGPUs(depth);
    // While ROCm SMI runs its cards are ROCm's, which reports a change in them, and this only finds their
    // clients again; without it the cards are this probe's own (#4886). ROCm SMI starting or stopping
    // moves the cards from one to the other: a change, whether or not ROCm's own rescan reports one
    // (a restart that fails while the card is still bound reports none).
    bool amdChanged = false;
    if (m_AmdProbe)
    {
        const bool cardsChanged = m_AmdProbe->rescanGPUs(depth);
        const bool listedByRocmBefore = m_AmdListedByRocm;
        shareRocmIds();
        const bool ownerChanged = listedByRocmBefore != m_AmdListedByRocm && m_AmdProbe->isAvailable();
        amdChanged = (cardsChanged && !m_AmdListedByRocm) || ownerChanged;
    }
    const bool accelChanged = m_AccelProbe && m_AccelProbe->rescanGPUs(depth);
    return nvmlChanged || drmChanged || rocmChanged || amdChanged || accelChanged;
}

GPUCapabilities LinuxGPUProbe::capabilities() const
{
    GPUCapabilities caps{};

    // Phase 4: NVML capabilities
    if (m_NVMLProbe && m_NVMLProbe->isAvailable())
    {
        const auto nvmlCaps = m_NVMLProbe->capabilities();

        caps.hasTemperature = caps.hasTemperature || nvmlCaps.hasTemperature;
        caps.hasPowerMetrics = caps.hasPowerMetrics || nvmlCaps.hasPowerMetrics;
        caps.hasClockSpeeds = caps.hasClockSpeeds || nvmlCaps.hasClockSpeeds;
        caps.hasFanSpeed = caps.hasFanSpeed || nvmlCaps.hasFanSpeed;
        caps.hasEngineUtilization = caps.hasEngineUtilization || nvmlCaps.hasEngineUtilization;
        caps.hasPerProcessMetrics = caps.hasPerProcessMetrics || nvmlCaps.hasPerProcessMetrics;
        caps.hasPerProcessUtilization = caps.hasPerProcessUtilization || nvmlCaps.hasPerProcessUtilization;
        caps.hasEncoderDecoder = caps.hasEncoderDecoder || nvmlCaps.hasEncoderDecoder;
        caps.supportsMultiGPU = caps.supportsMultiGPU || nvmlCaps.supportsMultiGPU;
    }

    // Phase 5: DRM capabilities (Intel)
    if (m_DRMProbe && m_DRMProbe->isAvailable())
    {
        const auto drmCaps = m_DRMProbe->capabilities();

        caps.hasTemperature = caps.hasTemperature || drmCaps.hasTemperature;
        caps.hasPowerMetrics = caps.hasPowerMetrics || drmCaps.hasPowerMetrics;
        caps.hasClockSpeeds = caps.hasClockSpeeds || drmCaps.hasClockSpeeds;
        caps.hasFanSpeed = caps.hasFanSpeed || drmCaps.hasFanSpeed;
        caps.hasEngineUtilization = caps.hasEngineUtilization || drmCaps.hasEngineUtilization;
        caps.hasPerProcessMetrics = caps.hasPerProcessMetrics || drmCaps.hasPerProcessMetrics;
        caps.hasPerProcessUtilization = caps.hasPerProcessUtilization || drmCaps.hasPerProcessUtilization;
        caps.hasEncoderDecoder = caps.hasEncoderDecoder || drmCaps.hasEncoderDecoder;
        caps.supportsMultiGPU = caps.supportsMultiGPU || drmCaps.supportsMultiGPU;
    }

    // Phase 6: ROCm capabilities (AMD)
    if (m_ROCmProbe && m_ROCmProbe->isAvailable())
    {
        const auto rocmCaps = m_ROCmProbe->capabilities();

        caps.hasTemperature = caps.hasTemperature || rocmCaps.hasTemperature;
        caps.hasPowerMetrics = caps.hasPowerMetrics || rocmCaps.hasPowerMetrics;
        caps.hasClockSpeeds = caps.hasClockSpeeds || rocmCaps.hasClockSpeeds;
        caps.hasFanSpeed = caps.hasFanSpeed || rocmCaps.hasFanSpeed;
        caps.hasEngineUtilization = caps.hasEngineUtilization || rocmCaps.hasEngineUtilization;
        caps.hasPerProcessMetrics = caps.hasPerProcessMetrics || rocmCaps.hasPerProcessMetrics;
        caps.hasPerProcessUtilization = caps.hasPerProcessUtilization || rocmCaps.hasPerProcessUtilization;
        caps.hasEncoderDecoder = caps.hasEncoderDecoder || rocmCaps.hasEncoderDecoder;
        caps.supportsMultiGPU = caps.supportsMultiGPU || rocmCaps.supportsMultiGPU;
    }
    // AMD per process, from the amdgpu cards' DRM clients (#2589)
    if (amdClientsActive())
    {
        const GPUCapabilities clientCaps = m_AmdProbe->capabilities();
        caps.hasPerProcessMetrics = caps.hasPerProcessMetrics || clientCaps.hasPerProcessMetrics;
        caps.hasPerProcessUtilization = caps.hasPerProcessUtilization || clientCaps.hasPerProcessUtilization;
    }
    // AMD from sysfs, without ROCm SMI (#4886)
    else if (amdSysfsActive())
    {
        const GPUCapabilities amdCaps = m_AmdProbe->capabilities();
        caps.hasTemperature = caps.hasTemperature || amdCaps.hasTemperature;
        caps.hasPowerMetrics = caps.hasPowerMetrics || amdCaps.hasPowerMetrics;
        caps.hasClockSpeeds = caps.hasClockSpeeds || amdCaps.hasClockSpeeds;
        caps.hasFanSpeed = caps.hasFanSpeed || amdCaps.hasFanSpeed;
        caps.hasPerProcessMetrics = caps.hasPerProcessMetrics || amdCaps.hasPerProcessMetrics;
        caps.hasPerProcessUtilization = caps.hasPerProcessUtilization || amdCaps.hasPerProcessUtilization;
        caps.supportsMultiGPU = caps.supportsMultiGPU || amdCaps.supportsMultiGPU;
    }

    // The accel devices add per-process NPU memory, apart from the GPUs' per-process data, and no sensor
    // (#1827); several are still several.
    if (m_AccelProbe && m_AccelProbe->isAvailable())
    {
        const GPUCapabilities accelCaps = m_AccelProbe->capabilities();
        caps.hasPerProcessNpuMetrics = caps.hasPerProcessNpuMetrics || accelCaps.hasPerProcessNpuMetrics;
        caps.supportsMultiGPU = caps.supportsMultiGPU || accelCaps.supportsMultiGPU;
    }

    return caps;
}

} // namespace Platform
