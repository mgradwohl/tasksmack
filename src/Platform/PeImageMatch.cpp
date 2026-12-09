#include "Platform/PeImageMatch.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <format>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace Platform::PeImage
{

namespace
{

// The PE format's offsets (Microsoft's "PE Format" specification).
constexpr std::uint32_t DOS_LFANEW = 0x3C;
constexpr std::uint32_t FILE_HEADER_SIZE = 20;
constexpr std::uint16_t PE32_MAGIC = 0x10B;
constexpr std::uint16_t PE32_PLUS_MAGIC = 0x20B;
constexpr std::uint32_t SECTION_HEADER_SIZE = 40;
constexpr std::uint32_t DIRECTORY_BASE_RELOCATION = 5;
constexpr std::uint32_t DIRECTORY_IAT = 12;
constexpr std::uint32_t SCN_MEM_EXECUTE = 0x20000000U;
constexpr std::uint32_t SCN_MEM_WRITE = 0x80000000U;
constexpr std::uint16_t REL_ABSOLUTE = 0;
constexpr std::uint16_t REL_HIGHLOW = 3;
constexpr std::uint16_t REL_DIR64 = 10;

// Limits on what a header may claim, so a damaged or hostile one can't make this read without end.
constexpr std::uint32_t MAX_HEADERS = 64U * 1024U;
constexpr std::uint16_t MAX_SECTIONS = 96;
constexpr std::uint32_t MAX_RELOCATIONS_BYTES = 64U * 1024U * 1024U;
constexpr std::size_t CHUNK = std::size_t{1024} * 1024U;

[[nodiscard]] std::uint16_t u16(std::span<const std::byte> bytes, std::size_t at) noexcept
{
    return static_cast<std::uint16_t>(std::to_integer<unsigned>(bytes[at]) | (std::to_integer<unsigned>(bytes[at + 1]) << 8U));
}

[[nodiscard]] std::uint32_t u32(std::span<const std::byte> bytes, std::size_t at) noexcept
{
    return static_cast<std::uint32_t>(u16(bytes, at)) | (static_cast<std::uint32_t>(u16(bytes, at + 2)) << 16U);
}

struct Section
{
    std::uint32_t virtualAddress = 0;
    std::uint32_t virtualSize = 0;
    std::uint32_t rawSize = 0;
    std::uint32_t rawPointer = 0;
    std::uint32_t characteristics = 0;
};

struct Layout
{
    std::uint32_t headersSize = 0;
    std::uint32_t imageBaseAt = 0;   ///< The optional header's ImageBase field, in the headers
    std::uint32_t imageBaseSize = 0; ///< 4 (PE32) or 8 (PE32+)
    std::uint64_t preferredBase = 0;
    std::uint32_t relocationsRva = 0;
    std::uint32_t relocationsSize = 0;
    std::uint32_t iatRva = 0;
    std::uint32_t iatSize = 0;
    std::vector<Section> sections;
};

/// The file's layout, from its headers @p headers (at least the first MAX_HEADERS bytes, or the whole file), or why not.
[[nodiscard]] std::optional<Layout> parse(std::span<const std::byte> headers, std::string& why)
{
    const auto fail = [&why](std::string text) -> std::optional<Layout>
    {
        why = std::move(text);
        return std::nullopt;
    };
    if (headers.size() < DOS_LFANEW + 4 || headers[0] != std::byte{'M'} || headers[1] != std::byte{'Z'})
    {
        return fail("the file isn't a Windows executable");
    }
    const std::uint32_t nt = u32(headers, DOS_LFANEW);
    if (static_cast<std::uint64_t>(nt) + 4 + FILE_HEADER_SIZE + 2 > headers.size() || u32(headers, nt) != 0x00004550U)
    {
        return fail("the file's PE header is damaged");
    }
    const std::uint32_t fileHeader = nt + 4;
    const std::uint16_t sectionCount = u16(headers, fileHeader + 2);
    const std::uint16_t optionalSize = u16(headers, fileHeader + 16);
    const std::uint32_t optional = fileHeader + FILE_HEADER_SIZE;
    const std::uint16_t magic = u16(headers, optional);
    Layout layout;
    std::uint32_t directoryCountAt = 0;
    std::uint32_t directoriesAt = 0;
    if (magic == PE32_MAGIC)
    {
        layout.imageBaseAt = optional + 28;
        layout.imageBaseSize = 4;
        directoryCountAt = optional + 92;
        directoriesAt = optional + 96;
    }
    else if (magic == PE32_PLUS_MAGIC)
    {
        layout.imageBaseAt = optional + 24;
        layout.imageBaseSize = 8;
        directoryCountAt = optional + 108;
        directoriesAt = optional + 112;
    }
    else
    {
        return fail("the file's optional header is of an unknown kind");
    }
    const std::uint64_t sectionsAt = static_cast<std::uint64_t>(optional) + optionalSize;
    if (sectionCount > MAX_SECTIONS || static_cast<std::uint64_t>(directoryCountAt) + 4 > headers.size() ||
        optional + 64 > headers.size() || sectionsAt + (static_cast<std::uint64_t>(sectionCount) * SECTION_HEADER_SIZE) > headers.size())
    {
        return fail("the file's PE header is damaged");
    }
    layout.preferredBase = layout.imageBaseSize == 8
                             ? (static_cast<std::uint64_t>(u32(headers, layout.imageBaseAt + 4)) << 32U) | u32(headers, layout.imageBaseAt)
                             : u32(headers, layout.imageBaseAt);
    layout.headersSize = u32(headers, optional + 60);
    if (layout.headersSize == 0 || layout.headersSize > MAX_HEADERS || layout.headersSize > headers.size())
    {
        return fail("the file's headers have an implausible size");
    }
    const std::uint32_t directoryCount = u32(headers, directoryCountAt);
    const auto directory = [&](std::uint32_t index, std::uint32_t& rva, std::uint32_t& size)
    {
        const std::uint64_t at = directoriesAt + (static_cast<std::uint64_t>(index) * 8);
        if (index < directoryCount && at + 8 <= sectionsAt)
        {
            rva = u32(headers, static_cast<std::size_t>(at));
            size = u32(headers, static_cast<std::size_t>(at + 4));
        }
    };
    directory(DIRECTORY_BASE_RELOCATION, layout.relocationsRva, layout.relocationsSize);
    directory(DIRECTORY_IAT, layout.iatRva, layout.iatSize);
    for (std::uint16_t index = 0; index < sectionCount; ++index)
    {
        const auto at = static_cast<std::size_t>(sectionsAt + (static_cast<std::uint64_t>(index) * SECTION_HEADER_SIZE));
        layout.sections.push_back(Section{
            .virtualAddress = u32(headers, at + 12),
            .virtualSize = u32(headers, at + 8),
            .rawSize = u32(headers, at + 16),
            .rawPointer = u32(headers, at + 20),
            .characteristics = u32(headers, at + 36),
        });
    }
    return layout;
}

/// The file offset of @p rva, through the section holding it; nullopt when no section's raw data holds it.
[[nodiscard]] std::optional<std::uint64_t> fileOffsetOf(const Layout& layout, std::uint32_t rva) noexcept
{
    for (const Section& section : layout.sections)
    {
        if (rva >= section.virtualAddress && rva - section.virtualAddress < section.rawSize)
        {
            return static_cast<std::uint64_t>(section.rawPointer) + (rva - section.virtualAddress);
        }
    }
    return std::nullopt;
}

/// A base relocation the loader applied: @p width bytes at @p rva.
struct Fixup
{
    std::uint32_t rva = 0;
    std::uint8_t width = 0;
};

/// The image's base relocations, sorted by RVA, or why they can't be read.
[[nodiscard]] std::optional<std::vector<Fixup>> relocations(const Layout& layout, const ReadAt& file, std::string& why)
{
    std::vector<Fixup> fixups;
    if (layout.relocationsRva == 0 || layout.relocationsSize == 0)
    {
        return fixups;
    }
    const std::optional<std::uint64_t> at = fileOffsetOf(layout, layout.relocationsRva);
    if (!at.has_value() || layout.relocationsSize > MAX_RELOCATIONS_BYTES)
    {
        why = "its relocations can't be found in the file";
        return std::nullopt;
    }
    std::vector<std::byte> bytes(layout.relocationsSize);
    if (!file(*at, bytes))
    {
        why = "its relocations can't be read from the file";
        return std::nullopt;
    }
    std::size_t block = 0;
    while (block + 8 <= bytes.size())
    {
        const std::uint32_t page = u32(bytes, block);
        const std::uint32_t blockSize = u32(bytes, block + 4);
        if (blockSize < 8 || block + blockSize > bytes.size())
        {
            why = "its relocations are damaged";
            return std::nullopt;
        }
        for (std::size_t entry = block + 8; entry + 2 <= block + blockSize; entry += 2)
        {
            const std::uint16_t value = u16(bytes, entry);
            const auto type = static_cast<std::uint16_t>(value >> 12U);
            const std::uint32_t rva = page + (value & 0x0FFFU);
            if (type == REL_ABSOLUTE)
            {
                continue;
            }
            if (type == REL_HIGHLOW)
            {
                fixups.push_back({.rva = rva, .width = 4});
            }
            else if (type == REL_DIR64)
            {
                fixups.push_back({.rva = rva, .width = 8});
            }
            else
            {
                why = std::format("it has a relocation of a kind this can't apply ({})", type);
                return std::nullopt;
            }
        }
        block += blockSize;
    }
    std::ranges::sort(fixups, {}, &Fixup::rva);
    return fixups;
}

/// Adds @p delta to the @p width-byte little-endian value at @p data[at].
void addDelta(std::span<std::byte> data, std::size_t at, std::uint8_t width, std::uint64_t delta) noexcept
{
    std::uint64_t value = 0;
    for (std::uint8_t i = 0; i < width; ++i)
    {
        value |= static_cast<std::uint64_t>(std::to_integer<unsigned>(data[at + i])) << (8U * i);
    }
    value += delta;
    for (std::uint8_t i = 0; i < width; ++i)
    {
        data[at + i] = static_cast<std::byte>((value >> (8U * i)) & 0xFFU);
    }
}

} // namespace

Result compareMappedImage(const ReadAt& file, std::uint64_t fileSize, const ReadAt& memory, std::uint64_t mappedBase)
{
    const auto unreadable = [](std::string why)
    {
        return Result{.verdict = Verdict::Unreadable, .why = std::move(why)};
    };
    const auto differs = [](std::string why)
    {
        return Result{.verdict = Verdict::Differs, .why = std::move(why)};
    };

    std::vector<std::byte> fileHeaders(static_cast<std::size_t>(std::min<std::uint64_t>(fileSize, MAX_HEADERS)));
    if (fileHeaders.empty() || !file(0, fileHeaders))
    {
        return unreadable("its file's headers can't be read");
    }
    std::string why;
    const std::optional<Layout> layout = parse(fileHeaders, why);
    if (!layout.has_value())
    {
        return unreadable(why);
    }

    // The headers: the loader rewrites only ImageBase, when it relocates the image.
    fileHeaders.resize(layout->headersSize);
    std::vector<std::byte> mappedHeaders(layout->headersSize);
    if (!memory(0, mappedHeaders))
    {
        return unreadable("its image's headers can't be read in memory");
    }
    std::fill_n(fileHeaders.begin() + layout->imageBaseAt, layout->imageBaseSize, std::byte{0});
    std::fill_n(mappedHeaders.begin() + layout->imageBaseAt, layout->imageBaseSize, std::byte{0});
    if (fileHeaders != mappedHeaders)
    {
        return differs("its headers in memory aren't its file's");
    }

    const std::uint64_t delta = mappedBase - layout->preferredBase; // modulo 2^64, as the loader adds it
    std::vector<Fixup> fixups;
    if (delta != 0)
    {
        std::optional<std::vector<Fixup>> read = relocations(*layout, file, why);
        if (!read.has_value())
        {
            return unreadable(why);
        }
        fixups = std::move(*read);
    }

    std::vector<std::byte> fromFile;
    std::vector<std::byte> fromMemory;
    for (const Section& section : layout->sections)
    {
        if ((section.characteristics & SCN_MEM_EXECUTE) == 0 || (section.characteristics & SCN_MEM_WRITE) != 0)
        {
            continue;
        }
        const std::uint32_t length = section.virtualSize == 0 ? section.rawSize : std::min(section.rawSize, section.virtualSize);
        if (static_cast<std::uint64_t>(section.rawPointer) + length > fileSize)
        {
            return unreadable("a code section runs past the end of its file");
        }
        for (std::uint32_t done = 0; done < length;)
        {
            const auto size = static_cast<std::uint32_t>(std::min<std::uint64_t>(CHUNK, length - done));
            const std::uint32_t rva = section.virtualAddress + done;
            fromFile.resize(size);
            fromMemory.resize(size);
            if (!file(static_cast<std::uint64_t>(section.rawPointer) + done, fromFile))
            {
                return unreadable("its file's code can't be read");
            }
            if (!memory(rva, fromMemory))
            {
                return unreadable("its image's code can't be read in memory");
            }
            // What the loader writes: the base relocations it applied, and the import address table.
            for (auto it = std::ranges::lower_bound(fixups, rva > 7 ? rva - 7 : 0, {}, &Fixup::rva);
                 it != fixups.end() && it->rva < rva + size;
                 ++it)
            {
                if (it->rva < rva || it->rva + it->width > rva + size)
                {
                    // Split across two chunks: left out of both.
                    for (std::uint32_t byte = std::max(it->rva, rva); byte < std::min(it->rva + it->width, rva + size); ++byte)
                    {
                        fromFile[byte - rva] = fromMemory[byte - rva];
                    }
                    continue;
                }
                addDelta(fromFile, it->rva - rva, it->width, delta);
            }
            if (layout->iatSize != 0)
            {
                const std::uint64_t from = std::max<std::uint64_t>(layout->iatRva, rva);
                const std::uint64_t to = std::min<std::uint64_t>(static_cast<std::uint64_t>(layout->iatRva) + layout->iatSize, rva + size);
                for (std::uint64_t byte = from; byte < to; ++byte)
                {
                    fromFile[byte - rva] = fromMemory[byte - rva];
                }
            }
            if (fromFile != fromMemory)
            {
                const auto first = std::ranges::mismatch(fromFile, fromMemory).in1 - fromFile.begin();
                return differs(std::format("its code in memory isn't its file's (from RVA 0x{:X})", rva + first));
            }
            done += size;
        }
    }
    return Result{.verdict = Verdict::Matches, .why = {}};
}

} // namespace Platform::PeImage
