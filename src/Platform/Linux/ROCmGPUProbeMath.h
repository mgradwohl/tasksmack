#pragma once

// Pure, injectable-function-pointer logic extracted from ROCmGPUProbe.cpp so it can be
// unit-tested directly, without going through dlopen()/the ROCm SMI mock library. See
// CONTRIBUTING.md's "extract the pure decision logic into a small header" pattern.

#include "Platform/GPUTypes.h"
#include "Platform/Linux/PciRuntimePm.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <expected>
#include <optional>
#include <span>
#include <string>
#include <type_traits>
#include <utility>

namespace Platform::ROCmGPUProbeMath
{

// ROCm SMI's rsmi_frequencies_t changed layout in ROCm 6.0: it gained a leading
// `bool has_deep_sleep` and grew from 32 to 33 frequencies (RSMI_MAX_NUM_FREQUENCIES, 32 normal
// plus 1 deep-sleep). Passing the old 264-byte struct to a ROCm 6 library let it write 16 bytes
// past a stack object on every clock read (#1088). Both layouts are mirrored here, and the probe
// hands the library a buffer larger than either, then decodes it.

// NOLINTBEGIN(readability-identifier-naming,cppcoreguidelines-avoid-c-arrays,modernize-avoid-c-arrays) - must match AMD ROCm SMI API ABI

/// rsmi_frequencies_t up to ROCm 5.x.
struct RsmiFrequenciesV5
{
    std::uint32_t num_supported;
    std::uint32_t current;
    std::uint64_t frequency[32];
};

/// rsmi_frequencies_t from ROCm 6.0 onward.
struct RsmiFrequenciesV6
{
    bool has_deep_sleep;
    std::uint32_t num_supported;
    std::uint32_t current;
    std::uint64_t frequency[33];
};

// NOLINTEND(readability-identifier-naming,cppcoreguidelines-avoid-c-arrays,modernize-avoid-c-arrays)

static_assert(sizeof(RsmiFrequenciesV5) == 264, "ROCm 5 rsmi_frequencies_t is 264 bytes");
static_assert(sizeof(RsmiFrequenciesV6) == 280, "ROCm 6 rsmi_frequencies_t is 280 bytes");

/// What the probe passes to rsmi_dev_gpu_clk_freq_get(): larger than every known layout, so a
/// library whose struct is bigger than the one we decode still cannot write past it.
struct alignas(alignof(std::uint64_t)) RsmiFrequenciesBuffer
{
    std::array<std::byte, 512> bytes{};
};

static_assert(sizeof(RsmiFrequenciesBuffer) >= sizeof(RsmiFrequenciesV6));

enum class FrequenciesLayout : std::uint8_t
{
    V5,
    V6,
};

/// The layout to try first for a ROCm SMI library whose rsmi_version_get() reported
/// `libraryMajor`. Only a preference: a library built without its git-tag metadata reports a
/// generated version (1.0.0) whatever layout it writes, so currentFrequencyHz() validates the
/// preferred layout and falls back to the other.
[[nodiscard]] constexpr FrequenciesLayout frequenciesLayoutFor(std::optional<std::uint32_t> libraryMajor) noexcept
{
    return (libraryMajor.has_value() && *libraryMajor < 6U) ? FrequenciesLayout::V5 : FrequenciesLayout::V6;
}

namespace Detail
{

// Where each layout keeps its fields. Decoding reads them by offset rather than copying the buffer
// into the mirror struct: a V5 buffer's first byte is not a valid bool, so reading it as
// RsmiFrequenciesV6::has_deep_sleep would be undefined behaviour.
struct FieldOffsets
{
    std::size_t numSupported;
    std::size_t current;
    std::size_t frequency;
    std::size_t capacity;
};

inline constexpr FieldOffsets V5_OFFSETS{
    .numSupported = offsetof(RsmiFrequenciesV5, num_supported),
    .current = offsetof(RsmiFrequenciesV5, current),
    .frequency = offsetof(RsmiFrequenciesV5, frequency),
    .capacity = std::extent_v<decltype(RsmiFrequenciesV5::frequency)>,
};
inline constexpr FieldOffsets V6_OFFSETS{
    .numSupported = offsetof(RsmiFrequenciesV6, num_supported),
    .current = offsetof(RsmiFrequenciesV6, current),
    .frequency = offsetof(RsmiFrequenciesV6, frequency),
    .capacity = std::extent_v<decltype(RsmiFrequenciesV6::frequency)>,
};

/// Clocks above this are not a real reading (no GPU clock is near 100 GHz).
inline constexpr std::uint64_t MAX_PLAUSIBLE_HZ = 100'000'000'000ULL;

template<typename T> [[nodiscard]] T readAt(const RsmiFrequenciesBuffer& buffer, std::size_t offset)
{
    T value{};
    std::memcpy(&value, buffer.bytes.data() + offset, sizeof(value));
    return value;
}

/// The current frequency if the buffer is self-consistent under `offsets`: a supported count
/// that fits the array, a current index below it, and a non-zero, plausible frequency there.
[[nodiscard]] inline std::optional<std::uint64_t> plausibleFrequencyHz(const RsmiFrequenciesBuffer& buffer, const FieldOffsets& offsets)
{
    const auto numSupported = readAt<std::uint32_t>(buffer, offsets.numSupported);
    const auto current = readAt<std::uint32_t>(buffer, offsets.current);
    if (numSupported == 0 || numSupported > offsets.capacity || current >= numSupported)
    {
        return std::nullopt;
    }
    const auto hz = readAt<std::uint64_t>(buffer, offsets.frequency + (current * sizeof(std::uint64_t)));
    if (hz == 0 || hz > MAX_PLAUSIBLE_HZ)
    {
        return std::nullopt;
    }
    return hz;
}

} // namespace Detail

/// The current frequency in Hz from a filled buffer. The `preferred` layout is tried first and
/// the other second; each must be self-consistent (see plausibleFrequencyHz). The two layouts
/// put different fields at the same offsets, so a buffer written in one layout is not
/// self-consistent when read as the other. nullopt when neither fits.
[[nodiscard]] inline std::optional<std::uint64_t> currentFrequencyHz(const RsmiFrequenciesBuffer& buffer, FrequenciesLayout preferred)
{
    const auto& first = (preferred == FrequenciesLayout::V5) ? Detail::V5_OFFSETS : Detail::V6_OFFSETS;
    const auto& second = (preferred == FrequenciesLayout::V5) ? Detail::V6_OFFSETS : Detail::V5_OFFSETS;
    if (const auto hz = Detail::plausibleFrequencyHz(buffer, first))
    {
        return hz;
    }
    return Detail::plausibleFrequencyHz(buffer, second);
}

// Mirrors ROCm SMI's RSMI_STATUS_SUCCESS (0) without depending on ROCmGPUProbe.cpp's
// anonymous-namespace rsmi_status_t/RSMI_STATUS_SUCCESS definitions.
inline constexpr std::uint32_t kRsmiStatusSuccess = 0;

// Trailing-return spelling: clang-format 22 and 23 disagree on the space in `const char* (*)(...)` (#916).
using StatusStringFn = auto (*)(std::uint32_t) -> const char*;
using DeviceIdLookupFn = std::uint32_t (*)(std::uint32_t, std::uint64_t*);

/// Resolves a ROCm SMI status code to a human-readable string via the (possibly unresolved)
/// rsmi_status_string function pointer, falling back to "Unknown ROCm error N" when the
/// symbol failed to load or the library itself returns null.
[[nodiscard]] inline std::string resolveErrorString(std::uint32_t result, StatusStringFn statusStringFn)
{
    if (statusStringFn != nullptr)
    {
        const char* errStr = statusStringFn(result);
        if (errStr != nullptr)
        {
            return errStr;
        }
    }
    return "Unknown ROCm error " + std::to_string(result);
}

/// Derives a device identifier via the fallback chain: uniqueId -> pciId -> "amd_<index>".
/// Must match enumerateGPUs()'s chain exactly so GPUCounters::gpuId correlates to
/// GPUInfo::id in the domain layer. Either lookup function pointer may be null (optional
/// symbol failed to load) or may fail at call time (non-success status).
[[nodiscard]] inline std::string deriveDeviceId(std::uint32_t deviceIdx, DeviceIdLookupFn uniqueIdFn, DeviceIdLookupFn pciIdFn)
{
    std::uint64_t uniqueId = 0;
    if (uniqueIdFn != nullptr && uniqueIdFn(deviceIdx, &uniqueId) == kRsmiStatusSuccess)
    {
        return std::to_string(uniqueId);
    }

    std::uint64_t pciId = 0;
    if (pciIdFn != nullptr && pciIdFn(deviceIdx, &pciId) == kRsmiStatusSuccess)
    {
        return std::to_string(pciId);
    }

    return "amd_" + std::to_string(deviceIdx);
}

/// The sysfs name ("0000:03:00.0") of the PCI device whose rsmi_dev_pci_id_get() BDF id is `bdfId`,
/// for its power/runtime_status (#1117). ROCm SMI packs it as
/// (domain << 32) | (bus << 8) | (device << 3) | function.
/// The bus, device and function ROCm SMI's BDF id packs, as GPUInfo::pciLocation: what ties the GPU to its
/// amdgpu hwmon chip on the GPU tab (#4876).
[[nodiscard]] constexpr PciLocation pciLocation(std::uint64_t bdfId) noexcept
{
    constexpr unsigned DOMAIN_SHIFT = 32U;
    constexpr unsigned BUS_SHIFT = 8U;
    constexpr unsigned DEVICE_SHIFT = 3U;
    constexpr std::uint64_t BUS_MASK = 0xFFU;
    constexpr std::uint64_t DEVICE_MASK = 0x1FU;
    constexpr std::uint64_t FUNCTION_MASK = 0x7U;
    return PciLocation{
        .bus = static_cast<std::uint32_t>((bdfId >> BUS_SHIFT) & BUS_MASK),
        .device = static_cast<std::uint32_t>((bdfId >> DEVICE_SHIFT) & DEVICE_MASK),
        .function = static_cast<std::uint32_t>(bdfId & FUNCTION_MASK),
        .domain = static_cast<std::uint32_t>(bdfId >> DOMAIN_SHIFT),
    };
}

[[nodiscard]] inline std::string sysfsPciAddress(std::uint64_t bdfId)
{
    constexpr unsigned DOMAIN_SHIFT = 32U;
    constexpr unsigned BUS_SHIFT = 8U;
    constexpr unsigned DEVICE_SHIFT = 3U;
    constexpr std::uint64_t BUS_MASK = 0xFFU;
    constexpr std::uint64_t DEVICE_MASK = 0x1FU;
    constexpr std::uint64_t FUNCTION_MASK = 0x7U;
    return PciRuntimePm::pciAddress(static_cast<std::uint32_t>(bdfId >> DOMAIN_SHIFT),
                                    static_cast<std::uint32_t>((bdfId >> BUS_SHIFT) & BUS_MASK),
                                    static_cast<std::uint32_t>((bdfId >> DEVICE_SHIFT) & DEVICE_MASK),
                                    static_cast<std::uint32_t>(bdfId & FUNCTION_MASK));
}

// The APU classification (isAmdApu and its tables) lives in AmdApu.h, shared with DRMGPUProbe (#1344).

/// The ROCm SMI library names tried, newest soname first (#4441). A distribution's runtime package ships only the
/// versioned name (Ubuntu 24.04's and Debian's librocm-smi64-1: librocm_smi64.so.1); the unversioned one comes only
/// with -dev, and AMD's own packages install under /opt/rocm/lib. Any major loads safely: the rsmi_frequencies_t
/// layout is picked from rsmi_version_get (frequenciesLayoutFor, #1088), not from the name.
inline constexpr std::array<const char*, 6> ROCM_SMI_LIBRARY_NAMES{
    "librocm_smi64.so.7",
    "librocm_smi64.so.6",
    "librocm_smi64.so.5",
    "librocm_smi64.so.1",
    "librocm_smi64.so",
    "/opt/rocm/lib/librocm_smi64.so",
};

/// The system's own library folders, where a privileged session looks a soname up itself (#4812): ld.so.cache can also
/// name folders another account may change (/usr/local/lib by default on Debian and Ubuntu, /opt/rocm/lib from AMD's
/// rocm.conf). The distribution's multiarch folders first, then the lib64 and lib ones.
[[nodiscard]] inline const std::array<std::string, 6>& systemLibraryFolders()
{
#if defined(__x86_64__)
    static const std::string multiarch = "x86_64-linux-gnu";
#elif defined(__aarch64__)
    static const std::string multiarch = "aarch64-linux-gnu";
#else
    static const std::string multiarch = "unknown-linux-gnu";
#endif
    static const std::array<std::string, 6> folders{
        "/usr/lib/" + multiarch,
        "/lib/" + multiarch,
        "/usr/lib64",
        "/lib64",
        "/usr/lib",
        "/lib",
    };
    return folders;
}

/// Why libraryToOpen() opens nothing (#4813): no such file, which is only "not installed", or a file another account
/// could have put there, which is worth saying.
enum class LibraryRefusal : std::uint8_t
{
    NotFound,
    Untrusted,
};

/// What to dlopen() for the library name @p candidate (#4668, #4812). An unprivileged session opens it as it is: a
/// library its own user placed runs as that user. In a @p privileged session (root, AT_SECURE or holding capabilities,
/// where the library's constructors would run with that privilege), nothing is left to ld.so's search, whose cache can
/// name a folder another account may change: a soname is looked up in systemLibraryFolders() (@p exists), and the file
/// found, or an absolute path, is opened only by the path @p trusted gives for it (RootTools::rootTrustedLibrary(): a
/// file only root could have put there). NotFound when there's no such file; Untrusted when the check refuses it.
template<typename Trusted, typename Exists>
[[nodiscard]] std::expected<std::string, LibraryRefusal>
libraryToOpen(const char* candidate, bool privileged, const Trusted& trusted, const Exists& exists)
{
    std::string name(candidate);
    if (!privileged)
    {
        return name;
    }
    std::string path;
    if (name.starts_with('/'))
    {
        path = std::move(name);
    }
    else
    {
        for (const std::string& folder : systemLibraryFolders())
        {
            std::string inFolder = folder;
            inFolder += '/';
            inFolder += name;
            if (exists(inFolder))
            {
                path = std::move(inFolder);
                break;
            }
        }
    }
    if (path.empty() || !exists(path))
    {
        return std::unexpected(LibraryRefusal::NotFound);
    }
    if (std::optional<std::string> opened = trusted(path); opened.has_value())
    {
        return *std::move(opened);
    }
    return std::unexpected(LibraryRefusal::Untrusted);
}

/// The first of @p names that @p open (dlopen, in the probe) gives a handle for, and that name; {nullptr, nullptr}
/// when none does.
template<typename Open> [[nodiscard]] std::pair<void*, const char*> openFirstLibrary(std::span<const char* const> names, const Open& open)
{
    for (const char* name : names)
    {
        if (void* handle = open(name); handle != nullptr)
        {
            return {handle, name};
        }
    }
    return {nullptr, nullptr};
}

} // namespace Platform::ROCmGPUProbeMath
