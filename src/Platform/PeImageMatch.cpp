#include "Platform/PeImageMatch.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <format>
#include <iterator>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Platform::PeImage
{

namespace
{

// The PE format's offsets (Microsoft's "PE Format" specification).
constexpr std::uint64_t DOS_LFANEW = 0x3C;
constexpr std::uint64_t FILE_HEADER_SIZE = 20;
constexpr std::uint16_t PE32_MAGIC = 0x10B;
constexpr std::uint16_t PE32_PLUS_MAGIC = 0x20B;
constexpr std::uint64_t SECTION_HEADER_SIZE = 40;
constexpr std::uint32_t DIRECTORY_IMPORT = 1;
constexpr std::uint32_t DIRECTORY_BASE_RELOCATION = 5;
constexpr std::uint32_t DIRECTORY_TLS = 9;
constexpr std::uint32_t DIRECTORY_LOAD_CONFIG = 10;
constexpr std::uint32_t DIRECTORY_DELAY_IMPORT = 13;
constexpr std::uint32_t DIRECTORY_COUNT = 16;
constexpr std::uint32_t SCN_MEM_EXECUTE = 0x20000000U;
constexpr std::uint32_t SCN_MEM_WRITE = 0x80000000U;
constexpr std::uint16_t DLL_NX_COMPAT = 0x0100;
constexpr std::uint16_t REL_ABSOLUTE = 0;
constexpr std::uint16_t REL_HIGHLOW = 3;
constexpr std::uint16_t REL_DIR64 = 10;
constexpr std::uint64_t PAGE = 0x1000;
constexpr std::uint64_t BASE_ALIGNMENT = 0x10000; // an image's base is a multiple of the allocation granularity

// Limits on what a header may claim, so a damaged or hostile one can't make this read without end.
constexpr std::uint64_t MAX_HEADERS = 64ULL * 1024U;
constexpr std::uint16_t MAX_SECTIONS = 96;
constexpr std::uint64_t MAX_IMAGE = 0x80000000ULL;
constexpr std::uint64_t MAX_TABLE = 64ULL * 1024U * 1024U;
constexpr std::uint64_t MAX_THUNKS = 1U << 20U;
constexpr std::uint64_t MAX_DESCRIPTORS = 4096;
constexpr std::uint64_t CHUNK = 1024ULL * 1024U;

/// Why a comparison can't be made.
struct Unreadable
{
    std::string why;
};

[[nodiscard]] std::uint64_t readLe(std::span<const std::byte> bytes, std::uint64_t at, unsigned width) noexcept
{
    std::uint64_t value = 0;
    for (unsigned i = 0; i < width; ++i)
    {
        value |= static_cast<std::uint64_t>(std::to_integer<unsigned>(bytes[static_cast<std::size_t>(at + i)])) << (8U * i);
    }
    return value;
}

[[nodiscard]] std::uint16_t u16(std::span<const std::byte> bytes, std::uint64_t at) noexcept
{
    return static_cast<std::uint16_t>(readLe(bytes, at, 2));
}

[[nodiscard]] std::uint32_t u32(std::span<const std::byte> bytes, std::uint64_t at) noexcept
{
    return static_cast<std::uint32_t>(readLe(bytes, at, 4));
}

/// [begin, end) in RVAs.
/// What a skipped range holds: import slots (thunks, a delay import's module handle), load-configuration pointers, or a
/// value that isn't a pointer (the TLS index, the security cookie, CastGuard's failure mode).
enum class SlotKind : std::uint8_t
{
    Import,
    LoadConfig,
    Opaque,
};

struct Range
{
    std::uint64_t begin = 0;
    std::uint64_t end = 0;
    SlotKind kind = SlotKind::Import; ///< What the loader writes there, so what its value may be

    friend bool operator==(const Range&, const Range&) = default;
};

/// A table the loader's writes were worked out from, and which of them ([firstWrite, endWrite) in the list).
struct Table
{
    Range range;
    std::size_t firstWrite = 0;
    std::size_t endWrite = 0;
};

[[nodiscard]] bool overlaps(const Range& a, const Range& b) noexcept
{
    return a.begin < b.end && b.begin < a.end;
}

struct Section
{
    std::uint64_t virtualAddress = 0;
    std::uint64_t length = 0; ///< The raw data mapped: the smaller of SizeOfRawData and VirtualSize (when that is set)
    std::uint64_t rawPointer = 0;
    std::uint32_t characteristics = 0;

    /// Compared unless it is data the process may write: writable and not executable.
    [[nodiscard]] bool compared() const noexcept
    {
        return (characteristics & SCN_MEM_WRITE) == 0 || (characteristics & SCN_MEM_EXECUTE) != 0;
    }
};

struct Directory
{
    std::uint64_t rva = 0;
    std::uint64_t size = 0;
};

struct Layout
{
    bool pe32Plus = false;
    unsigned pointerSize = 4;
    std::uint64_t headersSize = 0;
    std::uint64_t imageBaseAt = 0; ///< The optional header's ImageBase field, in the headers
    std::uint64_t preferredBase = 0;
    std::uint64_t sizeOfImage = 0;
    std::vector<Directory> directories = std::vector<Directory>(DIRECTORY_COUNT);
    std::vector<Section> sections;
    std::string patchedBy; ///< Set when Windows may patch its code in memory: then a mismatch isn't evidence
};

/// The file's layout, from its first bytes @p headers, checked so everything after can index it safely.
[[nodiscard]] std::expected<Layout, Unreadable> parse(std::span<const std::byte> headers, std::uint64_t fileSize)
{
    const auto damaged = [](std::string why)
    {
        return std::unexpected(Unreadable{.why = std::move(why)});
    };
    if (headers.size() < DOS_LFANEW + 4 || headers[0] != std::byte{'M'} || headers[1] != std::byte{'Z'})
    {
        return damaged("its file isn't a Windows executable");
    }
    const std::uint64_t nt = u32(headers, DOS_LFANEW);
    const std::uint64_t optional = nt + 4 + FILE_HEADER_SIZE;
    if (optional + 2 > headers.size() || u32(headers, nt) != 0x00004550U)
    {
        return damaged("its file's PE header is damaged");
    }
    const std::uint16_t sectionCount = u16(headers, nt + 4 + 2);
    const std::uint64_t optionalSize = u16(headers, nt + 4 + 16);
    Layout layout;
    const std::uint16_t magic = u16(headers, optional);
    if (magic != PE32_MAGIC && magic != PE32_PLUS_MAGIC)
    {
        return damaged("its file's optional header is of an unknown kind");
    }
    layout.pe32Plus = magic == PE32_PLUS_MAGIC;
    layout.pointerSize = layout.pe32Plus ? 8 : 4;
    layout.imageBaseAt = optional + (layout.pe32Plus ? 24 : 28);
    const std::uint64_t directoryCountAt = optional + (layout.pe32Plus ? 108 : 92);
    const std::uint64_t directoriesAt = directoryCountAt + 4;
    const std::uint64_t sectionsAt = optional + optionalSize;
    const std::uint64_t sectionsEnd = sectionsAt + (static_cast<std::uint64_t>(sectionCount) * SECTION_HEADER_SIZE);
    if (sectionCount > MAX_SECTIONS || directoriesAt > sectionsAt || sectionsEnd > headers.size())
    {
        return damaged("its file's PE header is damaged");
    }
    layout.headersSize = u32(headers, optional + 60);
    // The headers compared must hold the section table and every field read from them, or the file could steer what
    // is compared with bytes that never are.
    if (layout.headersSize < sectionsEnd || layout.headersSize > MAX_HEADERS || layout.headersSize > headers.size())
    {
        return damaged("its file's headers have an implausible size");
    }
    layout.preferredBase = readLe(headers, layout.imageBaseAt, layout.pointerSize);
    layout.sizeOfImage = u32(headers, optional + 56);
    const std::uint64_t sectionAlignment = u32(headers, optional + 32);
    const std::uint16_t dllCharacteristics = u16(headers, optional + 70);
    if (layout.sizeOfImage == 0 || layout.sizeOfImage > MAX_IMAGE || layout.preferredBase % BASE_ALIGNMENT != 0)
    {
        return damaged("its file's image size or base is implausible");
    }
    // A low-alignment image is mapped executable throughout, and a 32-bit one without NX_COMPAT runs without DEP: in
    // either, data the process writes can run, and that can't be compared.
    if (sectionAlignment < PAGE)
    {
        return damaged("its image is mapped executable throughout (section alignment below a page), so it can't be compared");
    }
    if (!layout.pe32Plus && (dllCharacteristics & DLL_NX_COMPAT) == 0)
    {
        return damaged("it is a 32-bit program without DEP, whose data could run, so it can't be compared");
    }
    const std::uint64_t directoryCount = std::min<std::uint64_t>(u32(headers, directoryCountAt), DIRECTORY_COUNT);
    for (std::uint32_t index = 0; index < directoryCount && directoriesAt + ((index + 1ULL) * 8) <= sectionsAt; ++index)
    {
        layout.directories[index] = {
            .rva = u32(headers, directoriesAt + (index * 8ULL)),
            .size = u32(headers, directoriesAt + (index * 8ULL) + 4),
        };
    }
    for (std::uint16_t index = 0; index < sectionCount; ++index)
    {
        const std::uint64_t at = sectionsAt + (index * SECTION_HEADER_SIZE);
        const std::uint64_t virtualSize = u32(headers, at + 8);
        const std::uint64_t rawSize = u32(headers, at + 16);
        const Section section{
            .virtualAddress = u32(headers, at + 12),
            .length = virtualSize == 0 ? rawSize : std::min(rawSize, virtualSize),
            .rawPointer = u32(headers, at + 20),
            .characteristics = u32(headers, at + 36),
        };
        if (section.virtualAddress + section.length > layout.sizeOfImage || section.rawPointer + section.length > fileSize)
        {
            return damaged("a section runs past the end of its image or its file");
        }
        if (!layout.sections.empty() && section.virtualAddress < layout.sections.back().virtualAddress + layout.sections.back().length)
        {
            return damaged("its file's sections overlap");
        }
        if (section.virtualAddress < layout.headersSize)
        {
            return damaged("a section overlaps its file's headers");
        }
        layout.sections.push_back(section);
    }
    return layout;
}

/// The section whose mapped raw data holds all of @p range; nullptr when none does.
[[nodiscard]] const Section* sectionHolding(const Layout& layout, const Range& range) noexcept
{
    for (const Section& section : layout.sections)
    {
        if (range.begin >= section.virtualAddress && range.end <= section.virtualAddress + section.length)
        {
            return &section;
        }
    }
    return nullptr;
}

/// Reads @p size bytes at @p rva from the file, through the section holding them; Unreadable when no section's raw data
/// holds them all.
[[nodiscard]] std::expected<std::vector<std::byte>, Unreadable>
readRva(const Layout& layout, const ReadAt& file, std::uint64_t rva, std::uint64_t size, std::string_view what)
{
    const Section* section = sectionHolding(layout, {.begin = rva, .end = rva + size});
    if (section == nullptr || size > MAX_TABLE)
    {
        return std::unexpected(Unreadable{.why = std::format("its {} isn't in its file", what)});
    }
    std::vector<std::byte> bytes(static_cast<std::size_t>(size));
    if (!file(section->rawPointer + (rva - section->virtualAddress), bytes))
    {
        return std::unexpected(Unreadable{.why = std::format("its {} can't be read from its file", what)});
    }
    return bytes;
}

/// A table the skips below are worked out from: it must be compared itself, so the file can't change it unnoticed.
[[nodiscard]] std::optional<Unreadable> mustBeCompared(const Layout& layout, const Range& table, std::string_view what)
{
    const Section* section = sectionHolding(layout, table);
    if (section == nullptr || !section->compared())
    {
        return Unreadable{.why = std::format("its {} isn't where it can be compared", what)};
    }
    return std::nullopt;
}

/// The thunk slots of one import table: @p count pointer-size slots from @p firstThunk, counted from the name table at
/// @p nameTable (the IAT itself where there is none).
[[nodiscard]] std::expected<Range, Unreadable>
thunkSlots(const Layout& layout, const ReadAt& file, std::uint64_t nameTable, std::uint64_t firstThunk)
{
    const std::uint64_t table = nameTable != 0 ? nameTable : firstThunk;
    const Section* section = sectionHolding(layout, {.begin = table, .end = table + layout.pointerSize});
    if (section == nullptr)
    {
        return std::unexpected(Unreadable{.why = "an import's name table isn't in its file"});
    }
    const std::uint64_t room = std::min((section->virtualAddress + section->length - table) / layout.pointerSize, MAX_THUNKS);
    constexpr std::uint64_t BLOCK = 512;
    std::vector<std::byte> block;
    for (std::uint64_t first = 0; first < room; first += BLOCK)
    {
        const std::uint64_t slots = std::min(BLOCK, room - first);
        block.resize(static_cast<std::size_t>(slots * layout.pointerSize));
        if (!file(section->rawPointer + (table - section->virtualAddress) + (first * layout.pointerSize), block))
        {
            return std::unexpected(Unreadable{.why = "an import's name table can't be read"});
        }
        for (std::uint64_t slot = 0; slot < slots; ++slot)
        {
            if (readLe(block, slot * layout.pointerSize, layout.pointerSize) == 0)
            {
                const std::uint64_t count = first + slot;
                return Range{.begin = firstThunk, .end = firstThunk + (count * layout.pointerSize)};
            }
        }
    }
    return std::unexpected(Unreadable{.why = "an import's name table has no end"});
}

/// The bytes the loader writes into the image, which are never compared: each import's and delay import's thunk slots
/// (and a delay import's module handle), the load configuration's function pointers and security cookie, and the TLS
/// index. Sorted; refused when one overlaps another, or a table it was worked out from.
[[nodiscard]] std::expected<std::vector<Range>, Unreadable> loaderWrites(Layout& layout, const ReadAt& file)
{
    std::vector<Range> writes;
    std::vector<Table> tables;
    const auto table = [&](Range range, std::size_t firstWrite)
    {
        tables.push_back({.range = range, .firstWrite = firstWrite, .endWrite = writes.size()});
    };
    const auto pointerAt = [&](std::uint64_t va, SlotKind kind) -> std::optional<Unreadable>
    {
        if (va == 0)
        {
            return std::nullopt;
        }
        if (va < layout.preferredBase || va - layout.preferredBase + layout.pointerSize > layout.sizeOfImage)
        {
            return Unreadable{.why = "its load configuration points outside its image"};
        }
        writes.push_back({.begin = va - layout.preferredBase, .end = va - layout.preferredBase + layout.pointerSize, .kind = kind});
        return std::nullopt;
    };

    if (const Directory& imports = layout.directories[DIRECTORY_IMPORT]; imports.rva != 0 && imports.size != 0)
    {
        constexpr std::uint64_t DESCRIPTOR = 20;
        const std::size_t first = writes.size();
        for (std::uint64_t at = imports.rva;; at += DESCRIPTOR)
        {
            if (at - imports.rva > MAX_DESCRIPTORS * DESCRIPTOR)
            {
                return std::unexpected(Unreadable{.why = "its import table has no end"});
            }
            auto descriptor = readRva(layout, file, at, DESCRIPTOR, "import table");
            if (!descriptor.has_value())
            {
                return std::unexpected(std::move(descriptor.error()));
            }
            const std::uint64_t nameTable = u32(*descriptor, 0);
            const std::uint64_t firstThunk = u32(*descriptor, 16);
            if (nameTable == 0 && firstThunk == 0)
            {
                table({.begin = imports.rva, .end = at + DESCRIPTOR}, first);
                break;
            }
            auto slots = thunkSlots(layout, file, nameTable, firstThunk);
            if (!slots.has_value())
            {
                return std::unexpected(std::move(slots.error()));
            }
            writes.push_back(*slots);
            if (nameTable != 0)
            {
                table({.begin = nameTable, .end = nameTable + (slots->end - slots->begin) + layout.pointerSize}, writes.size() - 1);
            }
        }
    }
    if (const Directory& delay = layout.directories[DIRECTORY_DELAY_IMPORT]; delay.rva != 0 && delay.size != 0)
    {
        constexpr std::uint64_t DESCRIPTOR = 32;
        const std::size_t first = writes.size();
        for (std::uint64_t at = delay.rva;; at += DESCRIPTOR)
        {
            if (at - delay.rva > MAX_DESCRIPTORS * DESCRIPTOR)
            {
                return std::unexpected(Unreadable{.why = "its delay-load table has no end"});
            }
            auto descriptor = readRva(layout, file, at, DESCRIPTOR, "delay-load table");
            if (!descriptor.has_value())
            {
                return std::unexpected(std::move(descriptor.error()));
            }
            const std::uint64_t moduleHandle = u32(*descriptor, 8);
            const std::uint64_t iat = u32(*descriptor, 12);
            const std::uint64_t nameTable = u32(*descriptor, 16);
            if (iat == 0 && nameTable == 0)
            {
                table({.begin = delay.rva, .end = at + DESCRIPTOR}, first);
                break;
            }
            auto slots = thunkSlots(layout, file, nameTable, iat);
            if (!slots.has_value())
            {
                return std::unexpected(std::move(slots.error()));
            }
            const std::size_t slotsAt = writes.size();
            writes.push_back(*slots);
            if (nameTable != 0)
            {
                table({.begin = nameTable, .end = nameTable + (slots->end - slots->begin) + layout.pointerSize}, slotsAt);
            }
            if (moduleHandle != 0)
            {
                writes.push_back({.begin = moduleHandle, .end = moduleHandle + layout.pointerSize});
            }
        }
    }
    if (const Directory& config = layout.directories[DIRECTORY_LOAD_CONFIG]; config.rva != 0 && config.size != 0)
    {
        auto header = readRva(layout, file, config.rva, 4, "load configuration");
        if (!header.has_value())
        {
            return std::unexpected(std::move(header.error()));
        }
        const std::uint64_t size = u32(*header, 0);
        auto bytes = readRva(layout, file, config.rva, size, "load configuration");
        if (!bytes.has_value())
        {
            return std::unexpected(std::move(bytes.error()));
        }
        const std::size_t first = writes.size();
        const unsigned p = layout.pointerSize;
        const auto field = [&](std::uint64_t offset) -> std::uint64_t
        {
            return offset + p <= size ? readLe(*bytes, offset, p) : 0;
        };
        const auto field32 = [&](std::uint64_t offset) -> std::uint64_t
        {
            return offset + 4 <= size ? u32(*bytes, offset) : 0;
        };
        // What the loader patches in the image itself, and what it can't be compared past.
        const bool wide = layout.pe32Plus;
        // Dynamic relocations (ARM64X, import control) and hot patches are applied by Windows to the code itself.
        if (field(wide ? 0xC0 : 0x78) != 0 || field32(wide ? 0xE0 : 0x88) != 0)
        {
            layout.patchedBy = "dynamic relocations";
        }
        else if (field32(wide ? 0xF0 : 0x94) != 0)
        {
            layout.patchedBy = "hot patches";
        }
        else if (field(wide ? 0xC8 : 0x7C) != 0)
        {
            layout.patchedBy = "ARM64X metadata"; // the ARM64 loader fills its __os_arm64x_* slots
        }
        // The security cookie, the CFG and XFG function pointers, CastGuard's failure mode and the memcpy guard. The
        // cookie (the first) and CastGuard's failure mode (the ninth) are values the loader picks, not pointers: a
        // random cookie points nowhere, so neither is checked for where it points.
        const std::vector<std::uint64_t> offsets =
            wide ? std::vector<std::uint64_t>{0x58, 0x70, 0x78, 0xD8, 0xE8, 0x118, 0x120, 0x128, 0x130, 0x138}
                 : std::vector<std::uint64_t>{0x3C, 0x48, 0x4C, 0x84, 0x90, 0xAC, 0xB0, 0xB4, 0xB8, 0xBC};
        constexpr std::size_t COOKIE = 0;
        constexpr std::size_t CAST_GUARD_FAILURE_MODE = 8;
        for (std::size_t index = 0; index < offsets.size(); ++index)
        {
            const SlotKind kind = index == COOKIE || index == CAST_GUARD_FAILURE_MODE ? SlotKind::Opaque : SlotKind::LoadConfig;
            if (std::optional<Unreadable> outside = pointerAt(field(offsets[index]), kind); outside.has_value())
            {
                return std::unexpected(std::move(*outside));
            }
        }
        table({.begin = config.rva, .end = config.rva + size}, first);
    }
    if (const Directory& tls = layout.directories[DIRECTORY_TLS]; tls.rva != 0 && tls.size != 0)
    {
        const std::uint64_t size = layout.pe32Plus ? 40 : 24;
        auto bytes = readRva(layout, file, tls.rva, size, "TLS directory");
        if (!bytes.has_value())
        {
            return std::unexpected(std::move(bytes.error()));
        }
        const std::size_t first = writes.size();
        // AddressOfIndex: the loader writes the module's TLS index there.
        const std::uint64_t index = readLe(*bytes, layout.pe32Plus ? 16 : 8, layout.pointerSize);
        if (index != 0)
        {
            if (index < layout.preferredBase || index - layout.preferredBase + 4 > layout.sizeOfImage)
            {
                return std::unexpected(Unreadable{.why = "its TLS index is outside its image"});
            }
            writes.push_back({.begin = index - layout.preferredBase, .end = index - layout.preferredBase + 4, .kind = SlotKind::Opaque});
        }
        table({.begin = tls.rva, .end = tls.rva + size}, first);
    }

    // A table need only be compared where something it says to skip lies in a compared section: a writable .idata
    // (MinGW, Go, Delphi) holds both its tables and its slots, and neither is compared.
    for (const Table& source : tables)
    {
        const bool steersAComparison = std::ranges::any_of(
            std::span(writes).subspan(source.firstWrite, source.endWrite - source.firstWrite),
            [&layout](const Range& write)
            {
                return std::ranges::any_of(
                    layout.sections,
                    [&write](const Section& section)
                    {
                        return section.compared() &&
                               overlaps(write, {.begin = section.virtualAddress, .end = section.virtualAddress + section.length});
                    });
            });
        if (steersAComparison)
        {
            if (std::optional<Unreadable> notCompared = mustBeCompared(layout, source.range, "import or configuration table");
                notCompared.has_value())
            {
                return std::unexpected(std::move(*notCompared));
            }
        }
    }
    // Nothing the loader writes lies in code: a slot there would skip code that runs.
    for (const Range& write : writes)
    {
        for (const Section& section : layout.sections)
        {
            if ((section.characteristics & SCN_MEM_EXECUTE) != 0 &&
                overlaps(write, {.begin = section.virtualAddress, .end = section.virtualAddress + section.length}))
            {
                return std::unexpected(Unreadable{.why = "a slot its loader writes lies in its code"});
            }
        }
    }

    std::ranges::sort(writes, {}, [](const Range& range) { return std::pair{range.begin, range.end}; });
    writes.erase(std::ranges::remove_if(writes, [](const Range& range) { return range.begin == range.end; }).begin(), writes.end());
    // The same slot named twice (identical load-config pointers folded by /OPT:ICF) is one slot; a partial overlap isn't.
    writes.erase(std::ranges::unique(writes).begin(), writes.end());
    for (std::size_t i = 0; i + 1 < writes.size(); ++i)
    {
        if (writes[i].end > writes[i + 1].begin)
        {
            return std::unexpected(Unreadable{.why = "the slots its loader writes overlap"});
        }
    }
    for (const Table& source : tables)
    {
        for (const Range& write : writes)
        {
            if (overlaps(write, source.range))
            {
                return std::unexpected(Unreadable{.why = "the slots its loader writes overlap the tables they come from"});
            }
        }
    }
    return writes;
}

/// A base relocation the loader applied: @p width bytes at @p rva.
struct Fixup
{
    std::uint64_t rva = 0;
    unsigned width = 0;
};

/// The base relocations in the sections compared, sorted. The relocation table must be in a compared section itself,
/// so the file can't invent it; a duplicate, an overlap, or one that crosses a section's end is refused.
/// Whether the import and delay-import descriptor tables read differently from the file and from memory. Both hold only
/// RVAs and the loader writes neither, so a difference means the file changed. A table that can't be read from either
/// side counts as no difference: the caller then reports why it couldn't compare.
[[nodiscard]] bool importTablesDiffer(const Layout& layout, const ReadAt& file, const ReadAt& memory)
{
    for (const std::uint32_t index : {DIRECTORY_IMPORT, DIRECTORY_DELAY_IMPORT})
    {
        const Directory& directory = layout.directories[index];
        if (directory.rva == 0 || directory.size == 0)
        {
            continue;
        }
        std::expected<std::vector<std::byte>, Unreadable> fromFile = readRva(layout, file, directory.rva, directory.size, "import table");
        if (!fromFile.has_value())
        {
            continue;
        }
        std::vector<std::byte> fromMemory(fromFile->size());
        if (!memory(directory.rva, fromMemory))
        {
            continue;
        }
        if (*fromFile != fromMemory)
        {
            return true;
        }
    }
    return false;
}

[[nodiscard]] std::expected<std::vector<Fixup>, Unreadable> relocations(const Layout& layout, const ReadAt& file)
{
    std::vector<Fixup> fixups;
    const Directory& directory = layout.directories[DIRECTORY_BASE_RELOCATION];
    if (directory.rva == 0 || directory.size == 0)
    {
        return fixups;
    }
    const Range table{.begin = directory.rva, .end = directory.rva + directory.size};
    if (std::optional<Unreadable> notCompared = mustBeCompared(layout, table, "relocation table"); notCompared.has_value())
    {
        return std::unexpected(std::move(*notCompared));
    }
    auto bytes = readRva(layout, file, directory.rva, directory.size, "relocation table");
    if (!bytes.has_value())
    {
        return std::unexpected(std::move(bytes.error()));
    }
    for (std::uint64_t block = 0; block + 8 <= bytes->size();)
    {
        const std::uint64_t page = u32(*bytes, block);
        const std::uint64_t blockSize = u32(*bytes, block + 4);
        if (blockSize < 8 || block + blockSize > bytes->size())
        {
            return std::unexpected(Unreadable{.why = "its relocations are damaged"});
        }
        for (std::uint64_t entry = block + 8; entry + 2 <= block + blockSize; entry += 2)
        {
            const std::uint16_t value = u16(*bytes, entry);
            const auto type = static_cast<std::uint16_t>(value >> 12U);
            if (type == REL_ABSOLUTE)
            {
                continue;
            }
            if (type != REL_HIGHLOW && type != REL_DIR64)
            {
                return std::unexpected(Unreadable{.why = std::format("it has a relocation of a kind this can't apply ({})", type)});
            }
            const Fixup fixup{.rva = page + (value & 0x0FFFU), .width = type == REL_DIR64 ? 8U : 4U};
            const Range range{.begin = fixup.rva, .end = fixup.rva + fixup.width};
            const Section* section = sectionHolding(layout, range);
            if (section == nullptr)
            {
                // Not wholly in one section's raw data: in one that isn't compared, or past its raw data, it's left
                // alone; across a compared section's end, refused.
                for (const Section& other : layout.sections)
                {
                    if (other.compared() && overlaps(range, {.begin = other.virtualAddress, .end = other.virtualAddress + other.length}))
                    {
                        return std::unexpected(Unreadable{.why = "a relocation crosses the end of a section"});
                    }
                }
                continue;
            }
            if (!section->compared())
            {
                continue;
            }
            if (overlaps(range, table))
            {
                return std::unexpected(Unreadable{.why = "a relocation falls in the relocation table"});
            }
            fixups.push_back(fixup);
        }
        block += blockSize;
    }
    std::ranges::sort(fixups, {}, &Fixup::rva);
    for (std::size_t i = 0; i + 1 < fixups.size(); ++i)
    {
        if (fixups[i].rva + fixups[i].width > fixups[i + 1].rva)
        {
            return std::unexpected(Unreadable{.why = "its relocations overlap"});
        }
    }
    return fixups;
}

void addDelta(std::span<std::byte> data, std::uint64_t at, unsigned width, std::uint64_t delta) noexcept
{
    std::uint64_t value = readLe(data, at, width) + delta;
    for (unsigned i = 0; i < width; ++i)
    {
        data[static_cast<std::size_t>(at + i)] = static_cast<std::byte>((value >> (8U * i)) & 0xFFU);
    }
}

} // namespace

Result
compareMappedImage(const ReadAt& file, std::uint64_t fileSize, const ReadAt& memory, std::uint64_t mappedBase, AddressSpan loaderModule)
{
    const auto unreadable = [](std::string why)
    {
        return Result{.verdict = Verdict::Unreadable, .why = std::move(why)};
    };
    const auto differs = [](std::string why)
    {
        return Result{.verdict = Verdict::Differs, .why = std::move(why)};
    };

    std::vector<std::byte> fileHeaders(static_cast<std::size_t>(std::min(fileSize, MAX_HEADERS)));
    if (fileHeaders.empty() || !file(0, fileHeaders))
    {
        return unreadable("its file's headers can't be read");
    }
    std::expected<Layout, Unreadable> layout = parse(fileHeaders, fileSize);
    if (!layout.has_value())
    {
        return unreadable(std::move(layout.error().why));
    }

    // The headers, section table included: the loader rewrites only ImageBase, when it relocates the image.
    fileHeaders.resize(static_cast<std::size_t>(layout->headersSize));
    std::vector<std::byte> mappedHeaders(fileHeaders.size());
    if (!memory(0, mappedHeaders))
    {
        return unreadable("its image's headers can't be read in memory");
    }
    const auto imageBase = static_cast<std::ptrdiff_t>(layout->imageBaseAt);
    std::fill_n(fileHeaders.begin() + imageBase, layout->pointerSize, std::byte{0});
    std::fill_n(mappedHeaders.begin() + imageBase, layout->pointerSize, std::byte{0});
    if (fileHeaders != mappedHeaders)
    {
        return differs("its headers in memory aren't its file's");
    }

    std::expected<std::vector<Range>, Unreadable> writes = loaderWrites(*layout, file);
    if (!writes.has_value())
    {
        // The file's import tables couldn't be followed. They hold only RVAs, which the loader never relocates or
        // rewrites, so where they differ from memory the file was changed: say so, rather than only that it couldn't be
        // confirmed.
        if (importTablesDiffer(*layout, file, memory))
        {
            return differs("its import tables in memory aren't its file's");
        }
        return unreadable(std::move(writes.error().why));
    }
    const std::uint64_t delta = mappedBase - layout->preferredBase; // modulo 2^64, as the loader adds it
    std::vector<Fixup> fixups;
    if (delta != 0)
    {
        std::expected<std::vector<Fixup>, Unreadable> read = relocations(*layout, file);
        if (!read.has_value())
        {
            return unreadable(std::move(read.error().why));
        }
        fixups = std::move(*read);
    }

    // A slot the loader writes is skipped below, but not what it holds: still the file's value (relocated), as an
    // unresolved delay import's is, or a pointer out of the image, to the DLL or ntdll routine it was resolved to. One
    // that points elsewhere into the image was written by something else, and could steer calls into chosen code.
    for (const Range& write : *writes)
    {
        const Section* section = sectionHolding(*layout, write);
        if (write.kind == SlotKind::Opaque || section == nullptr || !section->compared())
        {
            continue;
        }
        const unsigned width = layout->pointerSize;
        for (std::uint64_t slot = write.begin; slot + width <= write.end; slot += width)
        {
            std::vector<std::byte> fileValue(width);
            std::vector<std::byte> memoryValue(width);
            if (!file(section->rawPointer + (slot - section->virtualAddress), fileValue) || !memory(slot, memoryValue))
            {
                return unreadable("a slot its loader fills can't be read");
            }
            if (const auto fixup = std::ranges::lower_bound(fixups, slot, {}, &Fixup::rva); fixup != fixups.end() && fixup->rva == slot)
            {
                addDelta(fileValue, 0, fixup->width, delta);
            }
            if (fileValue == memoryValue)
            {
                continue;
            }
            const std::uint64_t value = readLe(memoryValue, 0, width);
            // Back into the image: unreadable, not a mismatch, as a program may hook its own imports (and Windows may patch
            // an image it marks, which says so).
            if (value >= mappedBase && value - mappedBase < layout->sizeOfImage)
            {
                return unreadable(
                    layout->patchedBy.empty()
                        ? std::format("a slot its loader fills (RVA 0x{:X}) was redirected into its own image in memory", slot)
                        : std::format("a slot its loader fills was redirected, and Windows may change it ({})", layout->patchedBy));
            }
            if (write.kind == SlotKind::LoadConfig && layout->pe32Plus && loaderModule.end > loaderModule.begin &&
                (value < loaderModule.begin || value >= loaderModule.end))
            {
                return unreadable(std::format("its control-flow guard pointer (RVA 0x{:X}) points outside ntdll", slot));
            }
        }
    }

    std::vector<std::byte> fromFile;
    std::vector<std::byte> fromMemory;
    for (const Section& section : layout->sections)
    {
        if (!section.compared())
        {
            continue;
        }
        const std::uint64_t sectionEnd = section.virtualAddress + section.length;
        for (std::uint64_t rva = section.virtualAddress; rva < sectionEnd;)
        {
            std::uint64_t end = std::min(rva + CHUNK, sectionEnd);
            // A chunk never splits a relocation: it ends before one that would cross it.
            if (const auto next = std::ranges::lower_bound(fixups, end, {}, &Fixup::rva); next != fixups.begin())
            {
                const Fixup& last = *std::prev(next);
                if (last.rva >= rva && last.rva + last.width > end)
                {
                    end = last.rva > rva ? last.rva : last.rva + last.width;
                }
            }
            const auto size = static_cast<std::size_t>(end - rva);
            fromFile.resize(size);
            fromMemory.resize(size);
            if (!file(section.rawPointer + (rva - section.virtualAddress), fromFile))
            {
                return unreadable("its file can't be read");
            }
            if (!memory(rva, fromMemory))
            {
                return unreadable("its image can't be read in memory");
            }
            for (auto it = std::ranges::lower_bound(fixups, rva, {}, &Fixup::rva); it != fixups.end() && it->rva < end; ++it)
            {
                addDelta(fromFile, it->rva - rva, it->width, delta);
            }
            for (const Range& write : *writes)
            {
                const std::uint64_t from = std::max(write.begin, rva);
                const std::uint64_t to = std::min(write.end, end);
                for (std::uint64_t byte = from; byte < to; ++byte)
                {
                    fromFile[static_cast<std::size_t>(byte - rva)] = fromMemory[static_cast<std::size_t>(byte - rva)];
                }
            }
            if (fromFile != fromMemory)
            {
                if (!layout->patchedBy.empty())
                {
                    return unreadable(
                        std::format("its code in memory differs from its file, and Windows may change it ({})", layout->patchedBy));
                }
                const auto first = static_cast<std::uint64_t>(std::ranges::mismatch(fromFile, fromMemory).in1 - fromFile.begin());
                return differs(std::format("its {} in memory isn't its file's (from RVA 0x{:X})",
                                           (section.characteristics & SCN_MEM_EXECUTE) != 0 ? "code" : "read-only data",
                                           rva + first));
            }
            rva = end;
        }
    }
    return Result{.verdict = Verdict::Matches, .why = {}};
}

} // namespace Platform::PeImage
