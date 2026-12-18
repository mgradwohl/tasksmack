#pragma once

// A Linux GPU's model name (#4395), shared by the GPU tab (DRMGPUProbe) and System Information's Graphics
// section (LinuxGraphics), so both name a card the same way. In order:
// 1. The driver's own name for the board, which the caller reads: amdgpu's product_name (a card whose
//    VBIOS carries one), NVIDIA's model from /proc/driver/nvidia.
// 2. libdrm's amdgpu.ids, for an AMD GPU: the marketing name by device id and revision, the one Mesa and
//    glxinfo show ("AMD Radeon Vega 8 Graphics" for 1002:15D8 revision C2). One device id covers several
//    products (an APU's Vega 3, 8 and 11 share 15D8), so the revision is needed.
// 3. hwdata's pci.ids device name: the bracketed marketing part where it has one ("TigerLake-LP GT2
//    [Iris Xe Graphics]" names "Intel Iris Xe Graphics"), else the whole name, after the vendor's
//    (TaskSmack's short name for NVIDIA, AMD and Intel, pci.ids' own for any other: "VMware").
// 4. The PCI ids: "Intel GPU (8086:9A49)".
// The ids files are read under an injected root ("/" in the app, a fixture tree in tests), at most once
// per IdsFiles: the GPU tab's probe keeps each card's name, System Information names its adapters on
// each read of the section. Never per sample. Standard library only, so the fixture tests run everywhere.

#include "Platform/AsciiTrim.h"
#include "Platform/HwIdsParser.h"
#include "Platform/Linux/LinuxOsInfo.h"
#include "Platform/Linux/PciDisplayDevices.h"

#include <charconv>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <format>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

namespace Platform::GpuNames
{

/// The product name amdgpu.ids @p text gives device @p deviceId at revision @p revision; none when it
/// lists none. A line is "15D8,\tC2,\tAMD Radeon Vega 8 Graphics"; comments ('#') and the format
/// version line ("1.0.0") aren't, and are skipped. The first match wins, as in libdrm.
[[nodiscard]] inline std::optional<std::string> amdgpuIdsName(std::string_view text, std::uint16_t deviceId, std::uint8_t revision)
{
    std::size_t start = 0;
    while (start < text.size())
    {
        std::size_t end = text.find('\n', start);
        end = end == std::string_view::npos ? text.size() : end;
        const std::string_view line = text.substr(start, end - start);
        start = end + 1;
        if (line.empty() || line.front() == '#')
        {
            continue;
        }
        const std::size_t firstComma = line.find(',');
        const std::size_t secondComma = firstComma == std::string_view::npos ? firstComma : line.find(',', firstComma + 1);
        if (secondComma == std::string_view::npos)
        {
            continue;
        }
        const std::string_view deviceText = trimAscii(line.substr(0, firstComma));
        const std::string_view revisionText = trimAscii(line.substr(firstComma + 1, secondComma - firstComma - 1));
        std::uint16_t lineDevice = 0;
        std::uint8_t lineRevision = 0;
        const auto [deviceEnd, deviceError] = std::from_chars(deviceText.data(), deviceText.data() + deviceText.size(), lineDevice, 16);
        const auto [revisionEnd, revisionError] =
            std::from_chars(revisionText.data(), revisionText.data() + revisionText.size(), lineRevision, 16);
        if (deviceError != std::errc{} || revisionError != std::errc{} || deviceEnd != deviceText.data() + deviceText.size() ||
            revisionEnd != revisionText.data() + revisionText.size() || lineDevice != deviceId || lineRevision != revision)
        {
            continue;
        }
        if (const std::string_view name = trimAscii(line.substr(secondComma + 1)); !name.empty())
        {
            return std::string(name);
        }
    }
    return std::nullopt;
}

/// A pci.ids device name as a model name: the bracketed marketing part where the name ends with one
/// ("TigerLake-LP GT2 [Iris Xe Graphics]" -> "Iris Xe Graphics"), else the whole name; after @p vendor
/// unless it is empty or the name already starts with its first word. None for an empty name.
[[nodiscard]] inline std::optional<std::string> pciIdsModelName(std::string_view vendor, std::string_view deviceName)
{
    std::string_view model = trimAscii(deviceName);
    if (model.ends_with(']'))
    {
        if (const std::size_t open = model.rfind('['); open != std::string_view::npos)
        {
            if (const std::string_view inner = trimAscii(model.substr(open + 1, model.size() - open - 2)); !inner.empty())
            {
                model = inner;
            }
        }
    }
    if (model.empty())
    {
        return std::nullopt;
    }
    // The vendor's first word is enough to tell it's there: "ASPEED Graphics Family" from "ASPEED Technology, Inc.".
    const std::string_view firstWord = vendor.substr(0, vendor.find_first_of(" ,"));
    if (vendor.empty() || (model.starts_with(firstWord) && (model.size() == firstWord.size() || model[firstWord.size()] == ' ')))
    {
        return std::string(model);
    }
    return std::format("{} {}", vendor, model);
}

/// The name when nothing better is known: "Intel GPU (8086:9A49)", or "GPU (1234:5678)" for a vendor
/// PciDisplayDevices doesn't name.
[[nodiscard]] inline std::string pciIdName(std::uint16_t vendorId, std::uint16_t deviceId)
{
    const std::string_view vendor = PciDisplayDevices::vendorName(vendorId);
    return std::format("{}{}GPU ({:04X}:{:04X})", vendor, vendor.empty() ? "" : " ", vendorId, deviceId);
}

/// The ids files under one root, each read the first time it is needed and then kept, so naming several
/// cards reads each file once.
class IdsFiles
{
  public:
    explicit IdsFiles(std::filesystem::path root) : m_Root(std::move(root))
    {}

    /// Steps 2 to 4 above: the name of a GPU whose driver gave none.
    [[nodiscard]] std::string name(std::uint16_t vendorId, std::uint16_t deviceId, std::uint8_t revision)
    {
        if (vendorId == PciDisplayDevices::PCI_VENDOR_AMD)
        {
            if (!m_AmdgpuIds)
            {
                m_AmdgpuIds = LinuxOsInfo::readFile(m_Root / "usr/share/libdrm/amdgpu.ids");
            }
            if (std::optional<std::string> amd = amdgpuIdsName(*m_AmdgpuIds, deviceId, revision))
            {
                return *std::move(amd);
            }
        }
        const HwIds::IdNames& names = pciIdsNames(vendorId);
        const std::uint32_t key = HwIds::deviceKey(vendorId, deviceId);
        if (const auto it = names.devices.find(key); it != names.devices.end())
        {
            // A vendor TaskSmack has no short name for keeps pci.ids' own ("VMware SVGA II Adapter").
            std::string_view vendor = PciDisplayDevices::vendorName(vendorId);
            if (const auto known = names.vendors.find(vendorId); vendor.empty() && known != names.vendors.end())
            {
                vendor = known->second;
            }
            if (std::optional<std::string> model = pciIdsModelName(vendor, it->second))
            {
                return *std::move(model);
            }
        }
        return pciIdName(vendorId, deviceId);
    }

  private:
    /// pci.ids' names for @p vendorId and all its devices, parsed the first time a card of that vendor is named and
    /// kept: the file is about 1.3 MB, and parsing it for every card named was most of the cost (#5231).
    [[nodiscard]] const HwIds::IdNames& pciIdsNames(std::uint16_t vendorId)
    {
        if (!m_PciIds)
        {
            m_PciIds = LinuxOsInfo::readIdsFile(m_Root, "pci.ids");
        }
        if (const auto it = m_PciIdsByVendor.find(vendorId); it != m_PciIdsByVendor.end())
        {
            return it->second;
        }
        return m_PciIdsByVendor.emplace(vendorId, HwIds::parseVendorDevices(*m_PciIds, {vendorId})).first->second;
    }

    std::filesystem::path m_Root;
    std::optional<std::string> m_AmdgpuIds;
    std::optional<std::string> m_PciIds;
    std::map<std::uint16_t, HwIds::IdNames> m_PciIdsByVendor; ///< By vendor id; pciIdsNames()
};

} // namespace Platform::GpuNames
