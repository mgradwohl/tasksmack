#include "Platform/PeImageMatch.h"

#include <algorithm>
#include <array>
#include <bit>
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
constexpr std::uint32_t DIRECTORY_IAT = 12;
constexpr std::uint32_t DIRECTORY_DELAY_IMPORT = 13;
constexpr std::uint32_t DIRECTORY_CLR = 14; // IMAGE_DIRECTORY_ENTRY_COM_DESCRIPTOR: the CLI header
constexpr std::uint32_t DIRECTORY_COUNT = 16;
constexpr std::uint64_t PE32_OPTIONAL_SIZE = 0xE0;
constexpr std::uint64_t PE32_PLUS_OPTIONAL_SIZE = 0xF0;
// The CLI header's Flags (ECMA-335 II.25.3.3, IMAGE_COR20_HEADER: cb, the runtime version, MetaData, then Flags).
constexpr std::uint64_t CLR_FLAGS_AT = 16;
constexpr std::uint32_t CLR_IL_ONLY = 0x1;        // COMIMAGE_FLAGS_ILONLY
constexpr std::uint32_t CLR_32BIT_REQUIRED = 0x2; // COMIMAGE_FLAGS_32BITREQUIRED: runs as 32-bit (WOW64), unconverted
constexpr std::uint32_t SCN_MEM_EXECUTE = 0x20000000U;
constexpr std::uint32_t SCN_MEM_WRITE = 0x80000000U;
constexpr std::uint32_t SCN_MEM_READ = 0x40000000U;
constexpr std::uint16_t DLL_NX_COMPAT = 0x0100;
constexpr std::uint16_t REL_ABSOLUTE = 0;
constexpr std::uint16_t REL_HIGHLOW = 3;
constexpr std::uint16_t REL_DIR64 = 10;
constexpr std::uint64_t PAGE = 0x1000;
constexpr std::uint64_t SECTOR = 0x200; ///< The least FileAlignment Windows takes, but for a low-alignment image
constexpr std::uint16_t MACHINE_AMD64 = 0x8664;
// An ARM64X image's IMAGE_ARM64EC_METADATA, which its load configuration points to (CHPEMetadataPointer): the RVAs of the
// slots the loader fills in an emulated x64 process, with the emulator's and ntdll's routines, and of the auxiliary
// import table, filled beside the import address table and laid out as it is (in cmd.exe, the one measured).
constexpr std::uint32_t EC_METADATA_VERSION = 2; ///< The one measured
constexpr std::uint64_t EC_METADATA_SIZE = 76;
constexpr std::array<std::uint64_t, 8> EC_ROUTINE_SLOTS = {
    20, // __os_arm64x_dispatch_call_no_redirect
    24, // __os_arm64x_dispatch_ret
    28, // __os_arm64x_dispatch_call
    32, // __os_arm64x_dispatch_icall
    36, // __os_arm64x_dispatch_icall_cfg
    56, // GetX64InformationFunctionPointer
    60, // SetX64InformationFunctionPointer
    72, // __os_arm64x_dispatch_fptr
};
constexpr std::uint64_t EC_AUXILIARY_IAT = 44;

// The dynamic value relocation table's Symbols (winnt.h's IMAGE_DYNAMIC_RELOCATION_*; ARM64X's, 6, isn't in the Windows
// SDK's winnt.h, and follows LLVM's COFF::IMAGE_DYNAMIC_RELOCATION_ARM64X and Object/COFF.h's Arm64XRelocRef).
constexpr std::uint64_t DVRT_RF_PROLOGUE = 1;
constexpr std::uint64_t DVRT_RF_EPILOGUE = 2;
constexpr std::uint64_t DVRT_IMPORT_CONTROL_TRANSFER = 3;
constexpr std::uint64_t DVRT_INDIR_CONTROL_TRANSFER = 4;
constexpr std::uint64_t DVRT_SWITCHTABLE_BRANCH = 5;
constexpr std::uint64_t DVRT_ARM64X = 6;
constexpr std::uint64_t DVRT_FUNCTION_OVERRIDE = 7;
constexpr std::uint64_t DVRT_ARM64_IMPORT_CALL_TRANSFER = 8;
// What each patches, where the record doesn't say. x64 import control: the 7-byte `call/jmp [rip+IAT]` (REX.W FF 15/25
// disp32) and the 5-byte nop the compiler leaves after it for the rewrite. x64 indirect control and switch-table
// branches: the indirect `call/jmp reg` (2-3 bytes, or the 6-7-byte CFG dispatch call) padded for a 5-byte call rel32.
// ARM64 import calls: the BR/BLR the record locates and the two instructions before it (ADRP, LDR of the IAT slot).
// These are inferred from the compiler's sequences, not documented, so they are generous.
constexpr std::uint64_t X64_IMPORT_CONTROL_WIDTH = 12;
constexpr std::uint64_t X64_INDIRECT_BRANCH_WIDTH = 8;
constexpr std::uint64_t ARM64_IMPORT_CALL_BEFORE = 8;
constexpr std::uint64_t ARM64_INSTRUCTION = 4;
constexpr std::uint64_t BASE_ALIGNMENT = 0x10000; // an image's base is a multiple of the allocation granularity

// Limits on what a header may claim, so a damaged or hostile one can't make this read without end.
constexpr std::uint64_t MAX_HEADERS = 64ULL * 1024U;
constexpr std::uint16_t MAX_SECTIONS = 96;
constexpr std::uint64_t MAX_IMAGE = 0x80000000ULL;
constexpr std::uint64_t MAX_TABLE = 64ULL * 1024U * 1024U;
/// A dynamic relocation table's: each 2 bytes of it may be a patch, held and sorted (#5044). Windows' own programs, DLLs
/// and drivers have at most 129 KB (dxgkrnl.sys, build 26300).
constexpr std::uint64_t MAX_DYNAMIC_TABLE = 4ULL * 1024U * 1024U;
/// The import and delay-import slots counted in one image, over all its descriptors, since thousands of them may name
/// one long name table (#5051). The same programs and DLLs have at most 8,333 import slots.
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

/// A base relocation the loader applied: @p width bytes at @p rva.
struct Fixup
{
    std::uint64_t rva = 0;
    unsigned width = 0;
};

/// One change Windows makes to an ARM64X image for its EC view, the one an emulated x64 process gets (#5042).
struct Arm64xFixup
{
    std::uint64_t rva = 0;
    std::uint64_t value = 0; ///< What is written, or, for a delta, added to the 32 bits there
    std::uint64_t width = 0; ///< In bytes: 1 to 8
    bool delta = false;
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
    /// How far Windows maps it, past length: whole pages, with the file's bytes to the end of its raw data, rounded up
    /// to FileAlignment, and zeros after that. Code there runs like any other, so it is compared too (#5041), though nothing is looked up
    /// there.
    std::uint64_t fileLength = 0;     ///< The file's bytes in those pages: at least length
    std::uint64_t comparedLength = 0; ///< With the zeros, except in a writable section, which may use them: at least fileLength

    /// What is compared of it, when it is compared().
    [[nodiscard]] Range comparedRange() const noexcept
    {
        return {.begin = virtualAddress, .end = virtualAddress + comparedLength};
    }

    /// Compared unless it is data the process may write (writable and not executable), or mapped with no access at
    /// all: neither readable, writable nor executable, as clang's coverage mapping (.lcovfun, .lcovmap) is. Windows
    /// maps such a section PAGE_NOACCESS, so nothing in it can run or be read, and its header, which says so, is
    /// compared with the rest (#4959).
    [[nodiscard]] bool compared() const noexcept
    {
        if ((characteristics & (SCN_MEM_READ | SCN_MEM_WRITE | SCN_MEM_EXECUTE)) == 0)
        {
            return false;
        }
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
    bool nxCompat = false; ///< NX_COMPAT: without it, a 32-bit process runs the image without DEP
    unsigned pointerSize = 4;
    std::uint64_t headersSize = 0;
    std::uint64_t optionalAt = 0;   ///< The optional header, in the headers
    std::uint64_t optionalSize = 0; ///< SizeOfOptionalHeader
    std::uint64_t imageBaseAt = 0;  ///< The optional header's ImageBase field, in the headers
    std::uint64_t preferredBase = 0;
    std::uint64_t sizeOfImage = 0;
    std::vector<Directory> directories = std::vector<Directory>(DIRECTORY_COUNT);
    std::vector<Section> sections;
    std::uint16_t machine = 0;
    std::uint64_t machineAt = 0; ///< The file header's Machine field, in the headers
    std::vector<Range> steering; ///< Header fields this reads to decide what is compared: never patched
    std::string patchedBy;       ///< Set when Windows may patch its code in memory: then a mismatch isn't evidence
    /// What its dynamic relocations say Windows may patch, never compared. One range per fixup while any may still be
    /// dropped for lying over what must be compared, so that a neighbour it touches stays; then mergePatches().
    std::vector<Range> patches;
    std::vector<std::pair<std::uint64_t, std::size_t>> patchKinds; ///< Each dynamic relocation's Symbol, and its fixups
    bool dynamicRelocations = false;                               ///< Its load configuration locates a table of them
    std::optional<Range> dynamicTable;                             ///< Where that table is, once it is placed
    std::vector<Range> dynamicPlacing;                             ///< The load configuration's fields that place it
    std::vector<Arm64xFixup> arm64x;                               ///< Its ARM64X fixups: applied or not, never skipped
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
    layout.optionalAt = optional;
    layout.optionalSize = optionalSize;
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
    const std::uint64_t fileAlignment = u32(headers, optional + 36);
    const std::uint16_t dllCharacteristics = u16(headers, optional + 70);
    if (layout.sizeOfImage == 0 || layout.sizeOfImage > MAX_IMAGE || layout.preferredBase % BASE_ALIGNMENT != 0)
    {
        return damaged("its file's image size or base is implausible");
    }
    // A low-alignment image is mapped executable throughout: data the process writes can run, and that can't be
    // compared. (Nor can a 32-bit one that runs without DEP, which compareMappedImage() refuses: not here, as whether
    // an Any CPU .NET image runs as 32-bit shows only in memory.)
    if (sectionAlignment < PAGE)
    {
        return damaged("its image is mapped executable throughout (section alignment below a page), so it can't be compared");
    }
    if (fileAlignment < SECTOR || !std::has_single_bit(fileAlignment))
    {
        return damaged("its file alignment is implausible");
    }
    layout.nxCompat = (dllCharacteristics & DLL_NX_COMPAT) != 0;
    layout.machine = u16(headers, nt + 4);
    layout.machineAt = nt + 4;
    // What the fields read here and below sit in: e_lfanew, the signature, NumberOfSections, SizeOfOptionalHeader, the
    // magic, SectionAlignment and FileAlignment, SizeOfImage and SizeOfHeaders, DllCharacteristics, NumberOfRvaAndSizes, the directories
    // that say what is skipped, and the section table.
    layout.steering = {
        {.begin = DOS_LFANEW, .end = DOS_LFANEW + 4},
        {.begin = nt, .end = nt + 4},
        {.begin = nt + 4 + 2, .end = nt + 4 + 4},
        {.begin = nt + 4 + 16, .end = nt + 4 + 18},
        {.begin = optional, .end = optional + 2},
        {.begin = optional + 32, .end = optional + 40},
        {.begin = optional + 56, .end = optional + 64},
        {.begin = optional + 70, .end = optional + 72},
        {.begin = directoryCountAt, .end = directoryCountAt + 4},
        {.begin = sectionsAt, .end = sectionsEnd},
    };
    for (const std::uint32_t index :
         {DIRECTORY_IMPORT, DIRECTORY_BASE_RELOCATION, DIRECTORY_TLS, DIRECTORY_LOAD_CONFIG, DIRECTORY_IAT, DIRECTORY_DELAY_IMPORT})
    {
        layout.steering.push_back({.begin = directoriesAt + (index * 8ULL), .end = directoriesAt + (index * 8ULL) + 8});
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
        Section section{
            .virtualAddress = u32(headers, at + 12),
            .length = virtualSize == 0 ? rawSize : std::min(rawSize, virtualSize),
            .rawPointer = u32(headers, at + 20),
            .characteristics = u32(headers, at + 36),
        };
        if (section.virtualAddress + section.length > layout.sizeOfImage || section.rawPointer + section.length > fileSize)
        {
            return damaged("a section runs past the end of its image or its file");
        }
        const std::uint64_t mappedLength = (section.length + PAGE - 1) / PAGE * PAGE;
        const std::uint64_t rawEnd = (section.rawPointer + rawSize + fileAlignment - 1) / fileAlignment * fileAlignment;
        section.fileLength = std::min({rawEnd - section.rawPointer, mappedLength, fileSize - section.rawPointer});
        section.comparedLength = (section.characteristics & SCN_MEM_WRITE) != 0 ? section.fileLength : mappedLength;
        if (!layout.sections.empty() && section.virtualAddress < layout.sections.back().comparedRange().end)
        {
            return damaged("its file's sections overlap");
        }
        if (section.virtualAddress < layout.headersSize)
        {
            return damaged("a section overlaps its file's headers");
        }
        // Windows maps no image whose sections don't start on a page.
        if (section.virtualAddress % PAGE != 0)
        {
            return damaged("a section doesn't start on a page");
        }
        // Windows maps one that starts within a sector from the sector's start, so its bytes aren't where they'd be read.
        if (section.length != 0 && section.rawPointer % SECTOR != 0)
        {
            return damaged("a section's data doesn't start on a sector of its file");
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

/// Walks @p payload as IMAGE_BASE_RELOCATION blocks (winnt.h: VirtualAddress, SizeOfBlock, then the records), as every
/// kind sized below lays its fixups out, calling @p each with the block's page and its records.
template<typename Each> [[nodiscard]] std::optional<Unreadable> forEachBlock(std::span<const std::byte> payload, Each each)
{
    for (std::uint64_t at = 0; at < payload.size();)
    {
        if (at + 8 > payload.size())
        {
            return Unreadable{.why = "its dynamic relocations are truncated"};
        }
        const std::uint64_t page = u32(payload, at);
        const std::uint64_t blockSize = u32(payload, at + 4);
        if (blockSize < 8 || at + blockSize > payload.size() || page % PAGE != 0)
        {
            return Unreadable{.why = "its dynamic relocations are damaged"};
        }
        if (std::optional<Unreadable> failed =
                each(page, payload.subspan(static_cast<std::size_t>(at + 8), static_cast<std::size_t>(blockSize - 8)));
            failed.has_value())
        {
            return failed;
        }
        at += blockSize;
    }
    return std::nullopt;
}

/// Where one fixed-size dynamic relocation record patches.
struct Place
{
    std::uint64_t offset = 0; ///< From the block's page
    std::uint64_t before = 0; ///< Bytes patched before it
    std::uint64_t width = 0;  ///< Bytes patched in all
};

/// The dynamic relocations' "damaged" verdict, shared by the readers below.
[[nodiscard]] Unreadable damagedDynamicRelocations()
{
    return Unreadable{.why = "its dynamic relocations are damaged"};
}

/// One IMAGE_BASE_RELOCATION block of ARM64X fixups at @p page, each one handed to @p add until @p outside is set. LLVM's Arm64XRelocRef
/// (IMAGE_DVRT_ARM64X_FIXUP_RECORD): a WORD of Offset:12, Type:2, Size:2. Type 0 zero-fills 1 << Size bytes; 1 writes the 1 << Size bytes
/// that follow the record; 2 adds a WORD that follows it (scaled by 4 or 8, signed by Size's bits) to a 32-bit value. A zero record ending
/// the block is padding.
template<typename Add>
[[nodiscard]] std::optional<Unreadable>
arm64xBlock(std::uint64_t page, std::span<const std::byte> block, const Add& add, const std::optional<Unreadable>& outside)
{
    for (std::uint64_t at = 0; at < block.size() && !outside.has_value();)
    {
        if (at + 2 > block.size())
        {
            return damagedDynamicRelocations();
        }
        const std::uint16_t record = u16(block, at);
        if (record == 0 && at + 2 == block.size())
        {
            break;
        }
        const std::uint64_t offset = record & 0xFFFU;
        const unsigned type = (record >> 12U) & 3U;
        const std::uint64_t size = 1ULL << (record >> 14U);
        Arm64xFixup fixup{.rva = page + offset, .width = size};
        at += 2;
        const std::uint64_t operand = at;
        if (type == 0)
        {
            // A zero fill: nothing follows the record.
        }
        else if (type == 1 && size >= 2)
        {
            at += size;
        }
        else if (type == 2)
        {
            fixup.width = 4;
            fixup.delta = true;
            at += 2;
        }
        else
        {
            return Unreadable{.why = std::format("it has an ARM64X fixup of a kind this can't size ({})", type)};
        }
        if (at > block.size())
        {
            return damagedDynamicRelocations();
        }
        if (fixup.delta)
        {
            const std::uint64_t distance = std::uint64_t{u16(block, operand)} * ((record & 0x8000U) != 0 ? 8U : 4U);
            fixup.value = (record & 0x4000U) != 0 ? 0 - distance : distance;
        }
        else if (type == 1)
        {
            fixup.value = readLe(block, operand, static_cast<unsigned>(size));
        }
        add(fixup);
    }
    return outside;
}

/// A function-override dynamic relocation's patched bytes, each handed to @p add until @p outside is set.
/// IMAGE_FUNCTION_OVERRIDE_HEADER (FuncOverrideSize), then that many bytes of IMAGE_FUNCTION_OVERRIDE_DYNAMIC_RELOCATION
/// (OriginalRva, BDDOffset, RvaSize, BaseRelocSize, the RVAs, then IMAGE_BASE_RELOCATION blocks whose records' types
/// are IMAGE_FUNCTION_OVERRIDE_*), then the BDD region, which patches nothing. X64_REL32 and ARM64_BRANCH26 patch 4
/// bytes; ARM64_THUNK's size isn't documented.
template<typename Add>
[[nodiscard]] std::optional<Unreadable>
functionOverrides(std::span<const std::byte> payload, const Add& add, const std::optional<Unreadable>& outside)
{
    if (payload.size() < 4 || u32(payload, 0) > payload.size() - 4)
    {
        return damagedDynamicRelocations();
    }
    const std::span<const std::byte> overrides = payload.subspan(4, u32(payload, 0));
    std::optional<Unreadable> failed;
    for (std::uint64_t at = 0; at < overrides.size() && !failed.has_value();)
    {
        constexpr std::uint64_t ENTRY = 16;
        if (at + ENTRY > overrides.size())
        {
            return damagedDynamicRelocations();
        }
        const std::uint64_t rvaSize = u32(overrides, at + 8);
        const std::uint64_t relocSize = u32(overrides, at + 12);
        if (rvaSize % 4 != 0 || rvaSize > overrides.size() - at - ENTRY || relocSize > overrides.size() - at - ENTRY - rvaSize)
        {
            return damagedDynamicRelocations();
        }
        failed = forEachBlock(overrides.subspan(static_cast<std::size_t>(at + ENTRY + rvaSize), static_cast<std::size_t>(relocSize)),
                              [&](std::uint64_t page, std::span<const std::byte> block) -> std::optional<Unreadable>
                              {
                                  if (block.size() % 2 != 0)
                                  {
                                      return damagedDynamicRelocations();
                                  }
                                  for (std::uint64_t entry = 0; entry < block.size() && !outside.has_value(); entry += 2)
                                  {
                                      const std::uint16_t record = u16(block, entry);
                                      const unsigned type = record >> 12U;
                                      if (type == 0) // IMAGE_FUNCTION_OVERRIDE_INVALID: padding
                                      {
                                          continue;
                                      }
                                      if (type != 1 && type != 2)
                                      {
                                          return Unreadable{
                                              .why = std::format("it has a function override of a kind this can't size ({})", type),
                                          };
                                      }
                                      add(page + (record & 0xFFFU), 4);
                                  }
                                  return outside;
                              });
        at += ENTRY + rvaSize + relocSize;
    }
    return failed;
}

/// The bytes one dynamic relocation (@p symbol, its fixups in @p payload) says Windows may patch, added to @p patches,
/// or, for ARM64X fixups, what Windows writes there, added to @p arm64x; how many fixups it has. A kind this can't size, or a damaged one,
/// is Unreadable.
[[nodiscard]] std::expected<std::size_t, Unreadable> dynamicFixups(const Layout& layout,
                                                                   std::uint64_t symbol,
                                                                   std::span<const std::byte> payload,
                                                                   std::vector<Range>& patches,
                                                                   std::vector<Arm64xFixup>& arm64x)
{
    std::size_t count = 0;
    std::optional<Unreadable> outside;
    const auto inImage = [&](std::uint64_t rva, std::uint64_t width)
    {
        if (rva + width > layout.sizeOfImage)
        {
            outside = Unreadable{.why = "a dynamic relocation is outside its image"};
            return false;
        }
        ++count;
        return true;
    };
    const auto add = [&](std::uint64_t rva, std::uint64_t width)
    {
        if (inImage(rva, width))
        {
            patches.push_back({.begin = rva, .end = rva + width, .kind = SlotKind::Opaque});
        }
    };
    const auto addArm64x = [&](const Arm64xFixup& fixup)
    {
        if (inImage(fixup.rva, fixup.width))
        {
            arm64x.push_back(fixup);
        }
    };
    const auto damaged = []
    {
        return damagedDynamicRelocations();
    };
    const auto unsizable = [symbol]
    {
        return std::unexpected(Unreadable{.why = std::format("it has a dynamic relocation of a kind this can't size ({})", symbol)});
    };
    // Fixed-size records of @p recordSize bytes; @p where gives each one's page offset and width. A zero WORD record
    // closing an even count is IMAGE_BASE_RELOCATION's padding to 4 bytes.
    const auto records = [&](unsigned recordSize, auto where)
    {
        return forEachBlock(payload,
                            [&](std::uint64_t page, std::span<const std::byte> block) -> std::optional<Unreadable>
                            {
                                if (block.size() % recordSize != 0)
                                {
                                    return damaged();
                                }
                                const std::uint64_t total = block.size() / recordSize;
                                for (std::uint64_t index = 0; index < total && !outside.has_value(); ++index)
                                {
                                    const std::uint64_t record = readLe(block, index * recordSize, recordSize);
                                    if (record == 0 && recordSize == 2 && index + 1 == total && total % 2 == 0)
                                    {
                                        break;
                                    }
                                    const auto [offset, before, width] = where(record);
                                    if (page + offset < before)
                                    {
                                        return damaged();
                                    }
                                    add(page + offset - before, width);
                                }
                                return outside;
                            });
    };

    std::optional<Unreadable> failed;
    switch (symbol)
    {
    case DVRT_IMPORT_CONTROL_TRANSFER:
        // IMAGE_IMPORT_CONTROL_TRANSFER_DYNAMIC_RELOCATION (DWORD: PageRelativeOffset:12, IndirectCall:1, IATIndex:19),
        // x64's layout: on ARM64 this kind is laid out as Symbol 8, so another machine's can't be read.
        if (layout.machine != MACHINE_AMD64)
        {
            return unsizable();
        }
        failed = records(4, [](std::uint64_t record) { return Place{.offset = record & 0xFFFU, .width = X64_IMPORT_CONTROL_WIDTH}; });
        break;
    case DVRT_INDIR_CONTROL_TRANSFER:
    case DVRT_SWITCHTABLE_BRANCH:
        // IMAGE_INDIR_CONTROL_TRANSFER_DYNAMIC_RELOCATION and IMAGE_SWITCHTABLE_BRANCH_DYNAMIC_RELOCATION (WORD:
        // PageRelativeOffset:12, then x64 flags or a register): x64 only.
        if (layout.machine != MACHINE_AMD64)
        {
            return unsizable();
        }
        failed = records(2, [](std::uint64_t record) { return Place{.offset = record & 0xFFFU, .width = X64_INDIRECT_BRANCH_WIDTH}; });
        break;
    case DVRT_ARM64_IMPORT_CALL_TRANSFER:
        // IMAGE_IMPORT_CONTROL_TRANSFER_ARM64_RELOCATION (DWORD: PageRelativeOffset:10, the call's offset >> 2, then
        // IndirectCall:1, RegisterIndex:5, ImportType:1, IATIndex:15).
        failed = records(4,
                         [](std::uint64_t record)
                         {
                             return Place{
                                 .offset = (record & 0x3FFU) << 2U,
                                 .before = ARM64_IMPORT_CALL_BEFORE,
                                 .width = ARM64_IMPORT_CALL_BEFORE + ARM64_INSTRUCTION,
                             };
                         });
        break;
    case DVRT_ARM64X:
        // LLVM's Arm64XRelocRef (IMAGE_DVRT_ARM64X_FIXUP_RECORD), read by arm64xBlock().
        failed = forEachBlock(
            payload, [&](std::uint64_t page, std::span<const std::byte> block) { return arm64xBlock(page, block, addArm64x, outside); });
        break;
    case DVRT_FUNCTION_OVERRIDE:
        failed = functionOverrides(payload, add, outside);
        break;
    case DVRT_RF_PROLOGUE: // Return Flow Guard's, which never shipped: how much each patches isn't documented
    case DVRT_RF_EPILOGUE:
    default:
        return unsizable();
    }
    if (failed.has_value())
    {
        return std::unexpected(std::move(*failed));
    }
    if (outside.has_value())
    {
        return std::unexpected(std::move(*outside));
    }
    return count;
}

/// @p ranges sorted, and those that overlap or touch merged into one.
[[nodiscard]] std::vector<Range> sortedAndMerged(std::vector<Range> ranges)
{
    std::ranges::sort(ranges, {}, [](const Range& range) { return std::pair{range.begin, range.end}; });
    std::vector<Range> merged;
    for (const Range& range : ranges)
    {
        if (!merged.empty() && range.begin <= merged.back().end)
        {
            merged.back().end = std::max(merged.back().end, range.end);
        }
        else
        {
            merged.push_back(range);
        }
    }
    return merged;
}

/// Whether @p range overlaps any of @p merged, which sortedAndMerged() returned: a search, not a scan, since a file may
/// hold a great many of both (#5044).
[[nodiscard]] bool overlapsAny(std::span<const Range> merged, const Range& range)
{
    const auto after = std::ranges::upper_bound(merged, range.begin, {}, &Range::end);
    return after != merged.end() && overlaps(range, *after);
}

/// Merges @p layout's patches once none of them can be dropped any more: the generous widths above may overlap.
void mergePatches(Layout& layout)
{
    layout.patches = sortedAndMerged(std::move(layout.patches));
}

/// What Windows may patch in the image itself, from the dynamic value relocation table its load configuration locates
/// (DynamicValueRelocTable, a VA, or DynamicValueRelocTableOffset into the 1-based DynamicValueRelocTableSection), into
/// @p layout's patches. The table follows winnt.h's IMAGE_DYNAMIC_RELOCATION_TABLE (Version 1 or 2, Size), then its
/// entries: version 1's IMAGE_DYNAMIC_RELOCATION32/64 (Symbol, BaseRelocSize, then the fixups), version 2's
/// IMAGE_DYNAMIC_RELOCATION32/64_V2 (HeaderSize, FixupInfoSize, Symbol, ..., the fixups at HeaderSize), the Symbol a
/// pointer wide. The load configuration and the table must be compared, so the file can't steer what is skipped; a
/// patch over them, or over a header field this reads, is dropped, with layout.patchedBy saying so. Unreadable when they
/// aren't compared or are damaged, or a kind can't be sized.
[[nodiscard]] std::expected<void, Unreadable> dynamicRelocations(Layout& layout, const ReadAt& file)
{
    const auto malformed = [](std::string why)
    {
        return std::unexpected(Unreadable{.why = std::move(why)});
    };
    const Directory& config = layout.directories[DIRECTORY_LOAD_CONFIG];
    if (config.rva == 0 || config.size == 0)
    {
        return {};
    }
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
    const unsigned p = layout.pointerSize;
    const std::uint64_t vaAt = layout.pe32Plus ? 0xC0 : 0x78;
    const std::uint64_t offsetAt = layout.pe32Plus ? 0xE0 : 0x88; // then the section's WORD
    const std::uint64_t va = vaAt + p <= size ? readLe(*bytes, vaAt, p) : 0;
    const std::uint64_t offset = offsetAt + 4 <= size ? u32(*bytes, offsetAt) : 0;
    const std::uint64_t sectionIndex = offsetAt + 6 <= size ? u16(*bytes, offsetAt + 4) : 0;
    if (va == 0 && offset == 0 && sectionIndex == 0)
    {
        return {};
    }
    layout.dynamicRelocations = true;
    // Placed by the section and offset, by the VA, or by both alike.
    std::uint64_t at = 0;
    if (sectionIndex != 0)
    {
        if (sectionIndex > layout.sections.size())
        {
            return malformed("its dynamic relocation table is in no section");
        }
        at = layout.sections[static_cast<std::size_t>(sectionIndex - 1)].virtualAddress + offset;
    }
    else if (offset != 0)
    {
        return malformed("its dynamic relocation table is in no section");
    }
    if (va != 0)
    {
        if (va < layout.preferredBase || va - layout.preferredBase >= layout.sizeOfImage ||
            (sectionIndex != 0 && at != va - layout.preferredBase))
        {
            return malformed("its load configuration places its dynamic relocation table in two places");
        }
        at = va - layout.preferredBase;
    }
    if (std::optional<Unreadable> notCompared =
            mustBeCompared(layout, {.begin = config.rva, .end = config.rva + size}, "load configuration");
        notCompared.has_value())
    {
        return std::unexpected(std::move(*notCompared));
    }
    auto tableHeader = readRva(layout, file, at, 8, "dynamic relocation table");
    if (!tableHeader.has_value())
    {
        return std::unexpected(std::move(tableHeader.error()));
    }
    const std::uint32_t version = u32(*tableHeader, 0);
    if (version != 1 && version != 2)
    {
        return malformed(std::format("its dynamic relocation table is of an unknown version ({})", version));
    }
    if (u32(*tableHeader, 4) > MAX_DYNAMIC_TABLE)
    {
        return malformed("its dynamic relocation table is implausibly large");
    }
    const Range table{.begin = at, .end = at + 8 + u32(*tableHeader, 4)};
    layout.dynamicTable = table;
    if (std::optional<Unreadable> notCompared = mustBeCompared(layout, table, "dynamic relocation table"); notCompared.has_value())
    {
        return std::unexpected(std::move(*notCompared));
    }
    auto data = readRva(layout, file, table.begin, table.end - table.begin, "dynamic relocation table");
    if (!data.has_value())
    {
        return std::unexpected(std::move(data.error()));
    }

    std::vector<Range> patches;
    std::vector<Arm64xFixup> arm64x;
    for (std::uint64_t entry = 8; entry < data->size();)
    {
        // Each entry is at least 8 bytes long, so this ends within the table's (bounded) size.
        const std::uint64_t fixedSize = version == 1 ? p + 4ULL : 8ULL + p + 8ULL;
        if (entry + fixedSize > data->size())
        {
            return malformed("its dynamic relocation table is truncated");
        }
        const std::uint64_t symbol = readLe(*data, version == 1 ? entry : entry + 8, p);
        const std::uint64_t headerSize = version == 1 ? fixedSize : u32(*data, entry);
        const std::uint64_t fixupSize = version == 1 ? u32(*data, entry + p) : u32(*data, entry + 4);
        if (headerSize < fixedSize || headerSize > data->size() - entry || fixupSize > data->size() - entry - headerSize)
        {
            return malformed("its dynamic relocation table is truncated");
        }
        const std::span<const std::byte> payload =
            std::span<const std::byte>(*data).subspan(static_cast<std::size_t>(entry + headerSize), static_cast<std::size_t>(fixupSize));
        std::expected<std::size_t, Unreadable> fixups = dynamicFixups(layout, symbol, payload, patches, arm64x);
        if (!fixups.has_value())
        {
            return std::unexpected(std::move(fixups.error()));
        }
        layout.patchKinds.emplace_back(symbol, *fixups);
        entry += headerSize + fixupSize;
    }

    // What says where the table is, or what is compared, is never skipped: a patch over it is dropped, so its bytes are
    // compared with the rest, and the others still hold. A mismatch in a section is then unreadable, not a change; one
    // in the headers, under a dropped patch too, is still a change. (ARM64X fixups aren't patches: emulatedView().)
    layout.dynamicPlacing = {
        {.begin = config.rva, .end = config.rva + 4},
        {.begin = config.rva + vaAt, .end = config.rva + vaAt + p},
        {.begin = config.rva + offsetAt, .end = config.rva + offsetAt + 6},
    };
    std::vector<Range> fixed = layout.steering;
    fixed.push_back(table);
    fixed.insert(fixed.end(), layout.dynamicPlacing.begin(), layout.dynamicPlacing.end());
    std::erase_if(patches,
                  [&fixed, &layout](const Range& patch)
                  {
                      const auto field = std::ranges::find_if(fixed, [&patch](const Range& range) { return overlaps(patch, range); });
                      if (field == fixed.end())
                      {
                          return false;
                      }
                      if (!layout.patchedBy.empty())
                      {
                          return true; // told of the first: a table may hold millions
                      }
                      // Which one, for whoever reads the refusal: its RVA, and in the optional header its offset there.
                      const bool inOptional = field->begin >= layout.optionalAt && field->end <= layout.optionalAt + layout.optionalSize;
                      layout.patchedBy =
                          std::format("dynamic relocations: a dynamic relocation patches what says what is compared, at RVA 0x{:X}{}",
                                      field->begin,
                                      inOptional ? std::format(" (optional header + 0x{:X})", field->begin - layout.optionalAt) : "");
                      return true;
                  });
    layout.patches = std::move(patches);
    layout.arm64x = std::move(arm64x);
    return {};
}

/// The file as Windows maps an ARM64X image for an emulated x64 process: @p file with every ARM64X fixup applied, read
/// at the same file offsets (#5042). Measured on Windows 11 ARM64: such a process has all of them, a native one none,
/// and no byte a fixup covers holds anything else, until the loader fills the slots loaderWrites() lists. Unreadable when what Windows
/// would map can't be said for certain: fixups that overlap, one across what a section's data holds, one over a header field other than the
/// machine, the entry point and the directories (@p layout was read from the rest) or over what says where the fixups are, and sections
/// that share the file's bytes, which a fixup to one would change in both.
[[nodiscard]] std::expected<ReadAt, Unreadable> emulatedView(const Layout& layout, const ReadAt& file)
{
    const auto uncertain = [](std::string_view why)
    {
        return std::unexpected(Unreadable{.why = std::format("it runs as emulated x64, and {}", why)});
    };
    std::vector<Range> inFile{{.begin = 0, .end = layout.headersSize}};
    for (const Section& section : layout.sections)
    {
        if (section.fileLength != 0)
        {
            inFile.push_back({.begin = section.rawPointer, .end = section.rawPointer + section.fileLength});
        }
    }
    std::ranges::sort(inFile, {}, &Range::begin);
    if (std::ranges::adjacent_find(inFile, [](const Range& a, const Range& b) { return a.end > b.begin; }) != inFile.end())
    {
        return uncertain("its file's sections share data");
    }

    const std::uint64_t directories = layout.optionalAt + (layout.pe32Plus ? 112 : 96);
    const std::uint64_t directoriesEnd =
        std::min<std::uint64_t>(directories + (DIRECTORY_COUNT * 8ULL), layout.optionalAt + layout.optionalSize);
    const std::array changeable = {
        Range{.begin = layout.machineAt, .end = layout.machineAt + 2},
        Range{.begin = layout.optionalAt + 16, .end = layout.optionalAt + 20}, // AddressOfEntryPoint
        Range{.begin = directories, .end = directoriesEnd},
    };
    struct Change
    {
        std::uint64_t offset = 0; ///< In the file
        std::uint64_t width = 0;
        std::array<std::byte, 8> bytes{};
    };
    std::vector<Change> changes;
    changes.reserve(layout.arm64x.size());
    for (const Arm64xFixup& fixup : layout.arm64x)
    {
        const Range range{.begin = fixup.rva, .end = fixup.rva + fixup.width};
        std::uint64_t offset = fixup.rva;
        if (range.begin < layout.headersSize)
        {
            if (std::ranges::none_of(changeable,
                                     [&range](const Range& field) { return range.begin >= field.begin && range.end <= field.end; }))
            {
                return uncertain("an ARM64X fixup changes a header field that places its sections");
            }
        }
        else if (const Section* section = sectionHolding(layout, range); section != nullptr)
        {
            if ((layout.dynamicTable.has_value() && overlaps(range, *layout.dynamicTable)) ||
                std::ranges::any_of(layout.dynamicPlacing, [&range](const Range& field) { return overlaps(range, field); }))
            {
                return uncertain("an ARM64X fixup changes what says where they are");
            }
            offset = section->rawPointer + (fixup.rva - section->virtualAddress);
        }
        else if (std::ranges::any_of(layout.sections,
                                     [&range](const Section& other) { return other.compared() && overlaps(range, other.comparedRange()); }))
        {
            return uncertain("an ARM64X fixup lies past a section's data");
        }
        else
        {
            continue; // in memory nothing here reads
        }
        std::uint64_t value = fixup.value;
        if (fixup.delta)
        {
            std::array<std::byte, 4> before{};
            if (!file(offset, before))
            {
                return uncertain("the value an ARM64X fixup adds to can't be read");
            }
            value += u32(before, 0);
        }
        Change change{.offset = offset, .width = fixup.width};
        for (std::uint64_t i = 0; i < fixup.width; ++i)
        {
            change.bytes[static_cast<std::size_t>(i)] = static_cast<std::byte>((value >> (8U * i)) & 0xFFU);
        }
        changes.push_back(change);
    }
    std::ranges::sort(changes, {}, &Change::offset);
    if (std::ranges::adjacent_find(changes, [](const Change& a, const Change& b) { return a.offset + a.width > b.offset; }) !=
        changes.end())
    {
        return uncertain("its ARM64X fixups overlap");
    }
    return [file, changes = std::move(changes)](std::uint64_t offset, std::span<std::byte> out)
    {
        if (!file(offset, out))
        {
            return false;
        }
        const std::uint64_t end = offset + out.size();
        // The first that ends past @p offset, then every one that begins before the end.
        for (auto change = std::ranges::upper_bound(changes, offset, {}, [](const Change& each) { return each.offset + each.width; });
             change != changes.end() && change->offset < end;
             ++change)
        {
            for (std::uint64_t i = 0; i < change->width; ++i)
            {
                if (const std::uint64_t at = change->offset + i; at >= offset && at < end)
                {
                    out[static_cast<std::size_t>(at - offset)] = change->bytes[static_cast<std::size_t>(i)];
                }
            }
        }
        return true;
    };
}

/// Whether @p mappedMachine, the image's in memory, is the one an ARM64X fixup gives it rather than its file's.
[[nodiscard]] bool runsEmulated(const Layout& layout, std::uint16_t mappedMachine)
{
    return mappedMachine != layout.machine &&
           std::ranges::any_of(
               layout.arm64x,
               [&](const Arm64xFixup& fixup)
               { return fixup.rva == layout.machineAt && fixup.width == 2 && !fixup.delta && fixup.value == mappedMachine; });
}

/// The thunk slots of one import table: @p count pointer-size slots from @p firstThunk, counted from the name table at
/// @p nameTable (the IAT itself where there is none). @p slotsLeft is how many more may be counted in this image.
[[nodiscard]] std::expected<Range, Unreadable>
thunkSlots(const Layout& layout, const ReadAt& file, std::uint64_t nameTable, std::uint64_t firstThunk, std::uint64_t& slotsLeft)
{
    const std::uint64_t table = nameTable != 0 ? nameTable : firstThunk;
    const Section* section = sectionHolding(layout, {.begin = table, .end = table + layout.pointerSize});
    if (section == nullptr)
    {
        return std::unexpected(Unreadable{.why = "an import's name table isn't in its file"});
    }
    const std::uint64_t inSection = (section->virtualAddress + section->length - table) / layout.pointerSize;
    const std::uint64_t room = std::min(inSection, slotsLeft + 1); // the null that ends the table isn't counted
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
                slotsLeft -= count;
                return Range{.begin = firstThunk, .end = firstThunk + (count * layout.pointerSize)};
            }
        }
    }
    return std::unexpected(Unreadable{.why = room < inSection ? "it has too many imports to check" : "an import's name table has no end"});
}

/// Whether the NUL-terminated module name at the start of @p bytes is Cygwin's or MSYS2's runtime, any case.
[[nodiscard]] bool isCygwinRuntime(std::span<const std::byte> bytes)
{
    std::string name;
    for (const std::byte byte : bytes)
    {
        const auto c = std::to_integer<char>(byte);
        if (c == '\0')
        {
            break;
        }
        name.push_back(c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c);
    }
    return name == "cygwin1.dll" || name == "msys-2.0.dll";
}

/// What an image's import descriptors say, walked once for loaderWrites() and pseudoRelocations() (#5142): the two
/// must agree on which slots are the imports', or the pseudo-relocation search could accept a slot the comparison
/// doesn't skip.
struct ImportWalk
{
    std::optional<Range> table;                   ///< The descriptors, through the null one; none without imports
    std::vector<Range> slots;                     ///< Each import's thunk slots, in descriptor order
    std::vector<std::optional<Range>> nameTables; ///< Each one's name table, with its null entry, where it has one
    std::vector<std::uint64_t> names;             ///< Each one's DLL name, as an RVA
};

/// Walks the import table; @p slotsLeft is how many more thunk slots may be counted in this image. Unreadable when a
/// descriptor or a table can't be read, or the table has no end.
[[nodiscard]] std::expected<ImportWalk, Unreadable> walkImports(const Layout& layout, const ReadAt& file, std::uint64_t& slotsLeft)
{
    ImportWalk walked;
    const Directory& imports = layout.directories[DIRECTORY_IMPORT];
    if (imports.rva == 0 || imports.size == 0)
    {
        return walked;
    }
    constexpr std::uint64_t DESCRIPTOR = 20;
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
        const std::uint64_t name = u32(*descriptor, 12);
        const std::uint64_t firstThunk = u32(*descriptor, 16);
        if (nameTable == 0 && firstThunk == 0)
        {
            walked.table = Range{.begin = imports.rva, .end = at + DESCRIPTOR};
            return walked;
        }
        auto slots = thunkSlots(layout, file, nameTable, firstThunk, slotsLeft);
        if (!slots.has_value())
        {
            return std::unexpected(std::move(slots.error()));
        }
        walked.slots.push_back(*slots);
        walked.nameTables.push_back(nameTable != 0 ? std::optional<Range>{Range{
                                                         .begin = nameTable,
                                                         .end = nameTable + (slots->end - slots->begin) + layout.pointerSize,
                                                     }}
                                                   : std::nullopt);
        walked.names.push_back(name);
    }
}

/// What loaderWrites() finds: the bytes, and the import walk they came from, which pseudoRelocations() searches by.
struct LoaderWrites
{
    std::vector<Range> ranges;
    ImportWalk imports;
};

/// What Cygwin's or MSYS2's runtime patches in an image that imports it (#4988), into @p layout's patches. Their
/// runtime (cygwin1.dll, msys-2.0.dll) applies the image's pseudo-relocations after the loader is done: references
/// to imported data, in read-only data too, rewritten from each import's slot. binutils' ld lays the list out at the
/// end of .rdata, between __RUNTIME_PSEUDO_RELOC_LIST__ and its _END__ (mingw-w64's and Cygwin's pseudo-reloc.c): in
/// version 2, a header of three DWORDs, 0, 0 and 1, then entries of three DWORDs: the RVA of the import slot read
/// (sym), the RVA patched (target), and flags whose low byte is the bits patched (8, 16, 32 or 64).
///
/// A stripped image says nowhere where the list is, so it is found in the file's bytes: the one place in read-only
/// data that holds the header followed by an entry whose sym is an import's slot; it ends where the next entry's
/// sym isn't. The list must lie in bytes compared as they are: none of it in @p skipped (what the loader writes, or
/// Windows may patch) or @p fixups (base relocations, sorted, which the runtime would read relocated), or a file could
/// name other targets than the image does. Each entry must patch whole bytes of one section, none another's, the
/// list itself, a header field, any table this reads (the dynamic relocation table too) or anything in @p skipped.
/// Unreadable when the list can't be found, is found twice, or breaks those rules; a version 1 list, which has no
/// header, can't be found. Nothing at all happens for an image that doesn't import the runtime, or whose imports
/// can't be followed (loaderWrites() refuses those).
[[nodiscard]] std::expected<void, Unreadable> pseudoRelocations(
    Layout& layout, const ReadAt& file, const ImportWalk& walked, std::span<const Range> skipped, std::span<const Fixup> fixups)
{
    const auto malformed = [](std::string why)
    {
        return std::unexpected(Unreadable{.why = std::move(why)});
    };
    if (!walked.table.has_value())
    {
        return {};
    }
    bool cygwin = false;
    std::vector<Range> slots = walked.slots;
    std::vector<Range> fixed = layout.steering; // what no pseudo-relocation may patch
    fixed.push_back(*walked.table);
    fixed.insert(fixed.end(), walked.slots.begin(), walked.slots.end());
    for (const std::optional<Range>& nameTable : walked.nameTables)
    {
        if (nameTable.has_value())
        {
            fixed.push_back(*nameTable);
        }
    }
    for (const std::uint64_t name : walked.names)
    {
        if (const Section* holding = sectionHolding(layout, {.begin = name, .end = name + 1}); holding != nullptr)
        {
            constexpr std::uint64_t MAX_NAME = 256;
            const std::uint64_t length = std::min(MAX_NAME, holding->virtualAddress + holding->length - name);
            auto bytes = readRva(layout, file, name, length, "import's name");
            cygwin = cygwin || (bytes.has_value() && isCygwinRuntime(*bytes));
        }
    }
    if (!cygwin)
    {
        return {};
    }
    for (const std::uint32_t index :
         {DIRECTORY_IMPORT, DIRECTORY_BASE_RELOCATION, DIRECTORY_TLS, DIRECTORY_LOAD_CONFIG, DIRECTORY_DELAY_IMPORT})
    {
        const Directory& directory = layout.directories[index];
        fixed.push_back({.begin = directory.rva, .end = directory.rva + directory.size});
    }
    if (layout.dynamicTable.has_value())
    {
        fixed.push_back(*layout.dynamicTable);
        fixed.insert(fixed.end(), layout.dynamicPlacing.begin(), layout.dynamicPlacing.end());
    }
    fixed.insert(fixed.end(), skipped.begin(), skipped.end());
    // A search, not a scan: a file may hold a great many list headers (#5051). No two of these overlap, or loaderWrites()
    // would have refused them, but for the same slots named twice.
    std::erase_if(slots, [](const Range& range) { return range.begin == range.end; });
    std::ranges::sort(slots, {}, &Range::begin);
    const auto isSlot = [&slots, &layout](std::uint64_t rva)
    {
        const auto after = std::ranges::upper_bound(slots, rva, {}, &Range::begin);
        if (after == slots.begin())
        {
            return false;
        }
        const Range& range = *std::prev(after);
        return rva + layout.pointerSize <= range.end && (rva - range.begin) % layout.pointerSize == 0;
    };

    constexpr std::uint64_t ENTRY = 12; // the header is as long as an entry
    constexpr std::uint64_t MAX_PSEUDO_RELOCATIONS = 1U << 16U;
    std::optional<Range> list;
    std::vector<Range> targets;
    for (const Section& section : layout.sections)
    {
        if (!section.compared() || (section.characteristics & SCN_MEM_EXECUTE) != 0 || section.length < 2 * ENTRY)
        {
            continue;
        }
        auto bytes = readRva(layout, file, section.virtualAddress, section.length, "read-only data");
        if (!bytes.has_value())
        {
            return std::unexpected(std::move(bytes.error()));
        }
        // Every field of an entry is nonzero, so no header can be read inside a list.
        for (std::uint64_t at = 0; at + (2 * ENTRY) <= bytes->size(); at += 4)
        {
            if (u32(*bytes, at) != 0 || u32(*bytes, at + 4) != 0 || u32(*bytes, at + 8) != 1 || !isSlot(u32(*bytes, at + ENTRY)))
            {
                continue;
            }
            if (list.has_value())
            {
                return malformed("its pseudo-relocation list can't be told apart from other data");
            }
            std::uint64_t entry = at + ENTRY;
            for (; entry + ENTRY <= bytes->size() && isSlot(u32(*bytes, entry)); entry += ENTRY)
            {
                const std::uint64_t target = u32(*bytes, entry + 4);
                const std::uint32_t flags = u32(*bytes, entry + 8);
                if (flags != 8 && flags != 16 && flags != 32 && flags != 64)
                {
                    return malformed(std::format("a pseudo-relocation is of a kind this can't size (0x{:X})", flags));
                }
                const Range range{.begin = target, .end = target + (flags / 8), .kind = SlotKind::Opaque};
                if (sectionHolding(layout, range) == nullptr || targets.size() >= MAX_PSEUDO_RELOCATIONS)
                {
                    return malformed("a pseudo-relocation patches outside its sections");
                }
                targets.push_back(range);
            }
            list = Range{.begin = section.virtualAddress + at, .end = section.virtualAddress + entry};
        }
    }
    if (!list.has_value())
    {
        return malformed("its pseudo-relocation list can't be found");
    }
    // The fixups don't overlap, so the first that ends past the list's start is the only one to ask.
    const auto fixup =
        std::ranges::partition_point(fixups, [&list](const Fixup& before) { return before.rva + before.width <= list->begin; });
    if (std::ranges::any_of(skipped, [&list](const Range& range) { return overlaps(range, *list); }) ||
        (fixup != fixups.end() && fixup->rva < list->end))
    {
        return malformed("its pseudo-relocation list lies where it isn't compared as it is");
    }
    fixed.push_back(*list);
    fixed = sortedAndMerged(std::move(fixed));
    std::ranges::sort(targets, {}, &Range::begin);
    for (std::size_t i = 0; i < targets.size(); ++i)
    {
        if ((i + 1 < targets.size() && targets[i].end > targets[i + 1].begin) || overlapsAny(fixed, targets[i]))
        {
            return malformed("a pseudo-relocation patches what says what is compared");
        }
    }
    targets.insert(targets.end(), layout.patches.begin(), layout.patches.end());
    layout.patches = sortedAndMerged(std::move(targets));
    return {};
}

/// The bytes the loader writes into the image, which are never compared: each import's and delay import's thunk slots
/// (and a delay import's module handle), the load configuration's function pointers and security cookie, and the TLS
/// index; with @p emulated (@p file is emulatedView()'s), what the loader fills for an emulated x64 process too.
/// Sorted; refused when one overlaps another, or a table it was worked out from. With them, the import walk they came
/// from (#5142).
[[nodiscard]] std::expected<LoaderWrites, Unreadable> loaderWrites(Layout& layout, const ReadAt& file, bool emulated)
{
    std::vector<Range> writes;
    std::vector<Table> tables;
    std::uint64_t slotsLeft = MAX_THUNKS;
    const auto table = [&](Range range, std::size_t firstWrite)
    {
        tables.push_back({.range = range, .firstWrite = firstWrite, .endWrite = writes.size()});
    };
    // Subtracted, not added up: with an ImageBase of 0, a VA near 2^64 would wrap round to a small end (#5044).
    const auto inImage = [&layout](std::uint64_t va, std::uint64_t width)
    {
        return va >= layout.preferredBase && va - layout.preferredBase < layout.sizeOfImage &&
               layout.sizeOfImage - (va - layout.preferredBase) >= width;
    };
    const auto pointerAt = [&](std::uint64_t va, SlotKind kind) -> std::optional<Unreadable>
    {
        if (va == 0)
        {
            return std::nullopt;
        }
        if (!inImage(va, layout.pointerSize))
        {
            return Unreadable{.why = "its load configuration points outside its image"};
        }
        writes.push_back({.begin = va - layout.preferredBase, .end = va - layout.preferredBase + layout.pointerSize, .kind = kind});
        return std::nullopt;
    };

    std::expected<ImportWalk, Unreadable> walked = walkImports(layout, file, slotsLeft);
    if (!walked.has_value())
    {
        return std::unexpected(std::move(walked.error()));
    }
    if (walked->table.has_value())
    {
        const std::size_t first = writes.size();
        for (std::size_t i = 0; i < walked->slots.size(); ++i)
        {
            writes.push_back(walked->slots[i]);
            if (const std::optional<Range>& nameTable = walked->nameTables[i]; nameTable.has_value())
            {
                table(*nameTable, writes.size() - 1);
            }
        }
        table(*walked->table, first);
    }
    const std::size_t importSlots = writes.size(); // the writes before this are the imports' slots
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
            auto slots = thunkSlots(layout, file, nameTable, iat, slotsLeft);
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
        // What the loader patches in the image itself, and what it can't be compared past. Dynamic relocations (ARM64X,
        // import control) are skipped where their table says (dynamicRelocations()), which set this when it couldn't
        // read it. Hot patches are applied by Windows to the code itself, at places nothing here locates.
        const bool wide = layout.pe32Plus;
        if (!layout.patchedBy.empty())
        {
            // Already: dynamic relocations this couldn't read, or that patch what says what is compared.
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
        // Measured with one program, cmd.exe, on Windows 11 ARM64 (#5042): run emulated, what is compared differs from
        // emulatedView() in these slots, the ones above, and a few words that differ in a native one too. A native one has
        // none of these filled. The auxiliary delay-load table isn't listed: cmd.exe hadn't used it, and a mismatch in an
        // image with this metadata is unreadable, not a change.
        if (const std::uint64_t metadata = emulated && wide ? field(0xC8) : 0; metadata != 0)
        {
            if (!inImage(metadata, EC_METADATA_SIZE))
            {
                return std::unexpected(Unreadable{.why = "its ARM64X metadata is outside its image"});
            }
            const std::uint64_t at = metadata - layout.preferredBase;
            auto ec = readRva(layout, file, at, EC_METADATA_SIZE, "ARM64X metadata");
            if (!ec.has_value())
            {
                return std::unexpected(std::move(ec.error()));
            }
            if (const std::uint32_t version = u32(*ec, 0); version != EC_METADATA_VERSION)
            {
                return std::unexpected(Unreadable{.why = std::format("its ARM64X metadata has an unknown version ({})", version)});
            }
            const std::size_t firstSlot = writes.size();
            for (const std::uint64_t routine : EC_ROUTINE_SLOTS)
            {
                if (const std::uint64_t slot = u32(*ec, routine); slot != 0)
                {
                    writes.push_back({.begin = slot, .end = slot + p});
                }
            }
            // Beside each import slot, at the same place in the auxiliary table as in the import address table. Only the
            // slots: what else lies there (the zeros that end each module's, padding) is compared. And only where the
            // import slot itself is compared, as then the tables that name it are too (steersAComparison, below).
            if (const std::uint64_t auxiliary = u32(*ec, EC_AUXILIARY_IAT); auxiliary != 0)
            {
                const Directory& thunks = layout.directories[DIRECTORY_IAT];
                for (std::size_t index = 0; index < importSlots; ++index)
                {
                    const Range slots = writes[index];
                    const Section* section = sectionHolding(layout, slots);
                    if (section != nullptr && section->compared() && slots.begin >= thunks.rva && slots.end <= thunks.rva + thunks.size)
                    {
                        const std::uint64_t begin = auxiliary + (slots.begin - thunks.rva);
                        writes.push_back({.begin = begin, .end = begin + (slots.end - slots.begin)});
                    }
                }
            }
            if (std::ranges::any_of(std::span(writes).subspan(firstSlot),
                                    [&layout](const Range& write) { return write.end > layout.sizeOfImage; }))
            {
                return std::unexpected(Unreadable{.why = "its ARM64X metadata points outside its image"});
            }
            table({.begin = at, .end = at + EC_METADATA_SIZE}, firstSlot);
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
            if (!inImage(index, 4))
            {
                return std::unexpected(Unreadable{.why = "its TLS index is outside its image"});
            }
            writes.push_back({.begin = index - layout.preferredBase, .end = index - layout.preferredBase + 4, .kind = SlotKind::Opaque});
        }
        table({.begin = tls.rva, .end = tls.rva + size}, first);
    }

    // A table need only be compared where something it says to skip lies in a compared section: a writable .idata
    // (MinGW, Go, Delphi) holds both its tables and its slots, and neither is compared.
    std::vector<Range> neverPatched;
    for (const Table& source : tables)
    {
        const bool steersAComparison =
            std::ranges::any_of(std::span(writes).subspan(source.firstWrite, source.endWrite - source.firstWrite),
                                [&layout](const Range& write)
                                {
                                    return std::ranges::any_of(layout.sections,
                                                               [&write](const Section& section)
                                                               { return section.compared() && overlaps(write, section.comparedRange()); });
                                });
        if (steersAComparison)
        {
            if (std::optional<Unreadable> notCompared = mustBeCompared(layout, source.range, "import or configuration table");
                notCompared.has_value())
            {
                return std::unexpected(std::move(*notCompared));
            }
            // Nor may Windows patch it, or the file could change it there unseen: a patch over it is dropped, so its bytes
            // are compared, the others still hold, and a mismatch is unreadable.
            neverPatched.push_back({.begin = source.range.begin, .end = source.range.end});
        }
    }
    // In one pass, not one per table: a file may have thousands of tables and millions of patches (#5044).
    neverPatched = sortedAndMerged(std::move(neverPatched));
    if (std::erase_if(layout.patches, [&neverPatched](const Range& patch) { return overlapsAny(neverPatched, patch); }) != 0)
    {
        layout.patchedBy = "dynamic relocations: they patch its import tables";
    }
    // Nothing the loader writes lies in code: a slot there would skip code that runs. Nor past a section's data, where
    // what the slot holds isn't checked, nor across a section's start, where no one section holds it.
    for (const Range& write : writes)
    {
        for (const Section& section : layout.sections)
        {
            if ((section.characteristics & SCN_MEM_EXECUTE) != 0 && overlaps(write, section.comparedRange()))
            {
                return std::unexpected(Unreadable{.why = "a slot its loader writes lies in its code"});
            }
            if (section.compared() &&
                overlaps(write, {.begin = section.virtualAddress + section.length, .end = section.comparedRange().end}))
            {
                return std::unexpected(Unreadable{.why = "a slot its loader writes lies past its section's data"});
            }
            if (section.compared() && write.begin < section.virtualAddress && write.end > section.virtualAddress)
            {
                return std::unexpected(Unreadable{.why = "a slot its loader writes starts before its section"});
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
    return LoaderWrites{.ranges = std::move(writes), .imports = std::move(*walked)};
}

/// Whether the import and delay-import descriptor tables read differently from the file and from memory. Both hold only
/// RVAs and the loader writes neither, so a difference means the file changed. A table that can't be read from either
/// side counts as no difference, as does one larger than any the comparison follows, which isn't read (#5051): the
/// caller then reports why it couldn't compare.
[[nodiscard]] bool importTablesDiffer(const Layout& layout, const ReadAt& file, const ReadAt& memory)
{
    for (const std::uint32_t index : {DIRECTORY_IMPORT, DIRECTORY_DELAY_IMPORT})
    {
        const Directory& directory = layout.directories[index];
        constexpr std::uint64_t MAX_IMPORT_TABLE = (MAX_DESCRIPTORS + 1) * 32; // a delay-import descriptor, the larger, is 32 bytes
        if (directory.rva == 0 || directory.size == 0 || directory.size > MAX_IMPORT_TABLE)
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

/// The base relocations in the sections compared, sorted. The relocation table must be in a compared section itself,
/// so the file can't invent it, and no dynamic relocation may patch it; a duplicate, an overlap, or one that crosses a
/// section's end is refused.
[[nodiscard]] std::expected<std::vector<Fixup>, Unreadable> relocations(const Layout& layout, const ReadAt& file)
{
    std::vector<Fixup> fixups;
    const Directory& directory = layout.directories[DIRECTORY_BASE_RELOCATION];
    if (directory.rva == 0 || directory.size == 0)
    {
        return fixups;
    }
    if (directory.size > MAX_RELOCATION_TABLE)
    {
        return std::unexpected(Unreadable{.why = "its relocation table is too large to check"});
    }
    const Range table{.begin = directory.rva, .end = directory.rva + directory.size};
    if (std::optional<Unreadable> notCompared = mustBeCompared(layout, table, "relocation table"); notCompared.has_value())
    {
        return std::unexpected(std::move(*notCompared));
    }
    if (std::ranges::any_of(layout.patches, [&table](const Range& patch) { return overlaps(patch, table); }))
    {
        return std::unexpected(Unreadable{.why = "its dynamic relocations patch its relocation table"});
    }
    auto bytes = readRva(layout, file, directory.rva, directory.size, "relocation table");
    if (!bytes.has_value())
    {
        return std::unexpected(std::move(bytes.error()));
    }
    // Counted first, padding left out: growing into the list could hold three times as much (#5051).
    std::size_t entries = 0;
    for (std::uint64_t block = 0; block + 8 <= bytes->size();)
    {
        const std::uint64_t blockSize = u32(*bytes, block + 4);
        if (blockSize < 8 || block + blockSize > bytes->size())
        {
            return std::unexpected(Unreadable{.why = "its relocations are damaged"});
        }
        for (std::uint64_t entry = block + 8; entry + 2 <= block + blockSize; entry += 2)
        {
            entries += (u16(*bytes, entry) >> 12U) != REL_ABSOLUTE ? 1U : 0U;
        }
        block += blockSize;
    }
    fixups.reserve(entries);
    for (std::uint64_t block = 0; block + 8 <= bytes->size();)
    {
        const std::uint64_t page = u32(*bytes, block);
        const std::uint64_t blockSize = u32(*bytes, block + 4); // checked above
        for (std::uint64_t entry = block + 8; entry + 2 <= block + blockSize; entry += 2)
        {
            const std::uint16_t value = u16(*bytes, entry);
            const auto type = static_cast<std::uint16_t>(value >> 12U);
            if (type == REL_ABSOLUTE)
            {
                continue;
            }
            // A DIR64 is wider than a PE32 image's pointers, so no linker writes one there.
            if (type != REL_HIGHLOW && (type != REL_DIR64 || !layout.pe32Plus))
            {
                return std::unexpected(Unreadable{.why = std::format("it has a relocation of a kind this can't apply ({})", type)});
            }
            const Fixup fixup{.rva = page + (value & 0x0FFFU), .width = type == REL_DIR64 ? 8U : 4U};
            const Range range{.begin = fixup.rva, .end = fixup.rva + fixup.width};
            const Section* section = sectionHolding(layout, range);
            if (section == nullptr)
            {
                // Not wholly in one section's data: in one that isn't compared, or past what is compared, it's left
                // alone; across the end of a compared section's data, or past it in its last page, refused.
                for (const Section& other : layout.sections)
                {
                    if (other.compared() && overlaps(range, other.comparedRange()))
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

void writeLe(std::span<std::byte> data, std::uint64_t at, unsigned width, std::uint64_t value) noexcept
{
    for (unsigned i = 0; i < width; ++i)
    {
        data[static_cast<std::size_t>(at + i)] = static_cast<std::byte>((value >> (8U * i)) & 0xFFU);
    }
}

void addDelta(std::span<std::byte> data, std::uint64_t at, unsigned width, std::uint64_t delta) noexcept
{
    writeLe(data, at, width, readLe(data, at, width) + delta);
}

/// Whether a 64-bit process runs @p layout's image as PE32+ (#5020): an "Any CPU" .NET image, PE32 and IL-only
/// (its CLI header's COMIMAGE_FLAGS_ILONLY set, COMIMAGE_FLAGS_32BITREQUIRED clear; one that requires 32 bits runs
/// under WOW64, unconverted). The CLI header must lie in a compared section, so the file can't claim the flags
/// unseen. Nothing else may be there that the loader writes into (a TLS directory, a load configuration, delay
/// imports): the comparison of a converted image skips nothing, as nothing in it runs natively.
[[nodiscard]] bool runsAsPe32Plus(const Layout& layout, const ReadAt& file)
{
    const Directory& clr = layout.directories[DIRECTORY_CLR];
    if (layout.pe32Plus || clr.rva == 0 || clr.size < CLR_FLAGS_AT + 4)
    {
        return false;
    }
    for (const std::uint32_t index : {DIRECTORY_TLS, DIRECTORY_LOAD_CONFIG, DIRECTORY_DELAY_IMPORT})
    {
        if (layout.directories[index].rva != 0 || layout.directories[index].size != 0)
        {
            return false;
        }
    }
    const Range header{.begin = clr.rva, .end = clr.rva + CLR_FLAGS_AT + 4};
    if (mustBeCompared(layout, header, "CLI header").has_value())
    {
        return false;
    }
    const std::expected<std::vector<std::byte>, Unreadable> bytes =
        readRva(layout, file, header.begin, header.end - header.begin, "CLI header");
    if (!bytes.has_value())
    {
        return false;
    }
    const std::uint32_t flags = u32(*bytes, CLR_FLAGS_AT);
    return (flags & CLR_IL_ONLY) != 0 && (flags & CLR_32BIT_REQUIRED) == 0;
}

/// A PE32 file's @p headers as a 64-bit Windows loader rewrites an IL-only image's in memory (#5020); nullopt when
/// they can't be (an optional header of other than PE32's size, or no room for the section table moved).
///
/// Microsoft's _CorValidateImage documentation says that on 64-bit Windows the image in memory is transformed "from
/// PE32 to PE32+ format". What that changes was read from the images themselves on Windows 11 x64 (build 26300):
/// SMSvcHost.exe and an Any CPU csc build, run as a 64-bit process and mapped as an image, compared with their files.
/// - SizeOfOptionalHeader 0xE0 becomes 0xF0, and the magic 0x10B becomes 0x20B;
/// - the optional header is laid out as IMAGE_OPTIONAL_HEADER64: BaseOfData dropped, ImageBase and the four stack and
///   heap sizes widened to 64 bits (zero-extended), every other field (AddressOfEntryPoint included) and all 16 data
///   directories the file's, 16 bytes further on;
/// - the section table follows it, 16 bytes further on, unchanged; the bytes past it are the file's, where they were.
/// Not changed: the file header's Machine (still 0x14C) and Characteristics, and ImageBase (still the file's, though
/// the image was mapped elsewhere). Nor was the image relocated, nor its imports bound: its sections were the file's
/// byte for byte. (Wine's convert_to_pe64() does more: it also sets Machine and clears the entry point and most data
/// directories. Windows, as read, does neither, so this follows Windows.)
[[nodiscard]] std::optional<std::vector<std::byte>> convertedToPe32Plus(const Layout& layout, std::span<const std::byte> headers)
{
    const std::uint64_t optional = layout.optionalAt;
    const std::uint64_t sectionsSize = static_cast<std::uint64_t>(layout.sections.size()) * SECTION_HEADER_SIZE;
    if (layout.optionalSize != PE32_OPTIONAL_SIZE || optional + PE32_PLUS_OPTIONAL_SIZE + sectionsSize > layout.headersSize)
    {
        return std::nullopt;
    }
    std::vector<std::byte> out(headers.begin(), headers.begin() + static_cast<std::ptrdiff_t>(layout.headersSize));
    writeLe(out, optional - 4, 2, PE32_PLUS_OPTIONAL_SIZE); // the file header's SizeOfOptionalHeader
    writeLe(out, optional, 2, PE32_PLUS_MAGIC);
    // Up to BaseOfCode (24 bytes) and from SectionAlignment to DllCharacteristics (40 bytes at 32) sit alike in both.
    writeLe(out, optional + 24, 8, u32(headers, optional + 28)); // ImageBase, over BaseOfData
    for (std::uint64_t field = 0; field < 4; ++field)            // SizeOfStackReserve .. SizeOfHeapCommit
    {
        writeLe(out, optional + 72 + (field * 8), 8, u32(headers, optional + 72 + (field * 4)));
    }
    writeLe(out, optional + 104, 4, u32(headers, optional + 88)); // LoaderFlags
    writeLe(out, optional + 108, 4, u32(headers, optional + 92)); // NumberOfRvaAndSizes
    // The data directories, then the section table, each 16 bytes on.
    const auto from = headers.begin() + static_cast<std::ptrdiff_t>(optional + 96);
    std::copy(from,
              from + static_cast<std::ptrdiff_t>((DIRECTORY_COUNT * 8ULL) + sectionsSize),
              out.begin() + static_cast<std::ptrdiff_t>(optional + 112));
    return out;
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
    // Where its dynamic relocations say Windows may patch it, those bytes alone are skipped. A table this can't read
    // leaves a mismatch anywhere unreadable, not changed, as before it was read.
    const std::expected<void, Unreadable> dynamic = dynamicRelocations(*layout, file);
    if (!dynamic.has_value())
    {
        layout->patches.clear();
        layout->patchedBy = std::format("dynamic relocations: {}", dynamic.error().why);
    }
    // The headers, section table included: the loader rewrites only ImageBase, when it relocates the image.
    fileHeaders.resize(static_cast<std::size_t>(layout->headersSize));
    std::vector<std::byte> mappedHeaders(fileHeaders.size());
    if (!memory(0, mappedHeaders))
    {
        return unreadable("its image's headers can't be read in memory");
    }
    // An ARM64X image is mapped as its file is, or, in an emulated x64 process, with every one of its ARM64X fixups
    // applied, its entry point and load configuration among them: then it is compared with its file changed the same way.
    ReadAt view = file;
    std::vector<Range> emulatedFixups;
    bool emulated = false;
    const std::uint16_t mappedMachine = u16(mappedHeaders, layout->machineAt);
    if (!dynamic.has_value() && mappedMachine != layout->machine)
    {
        return unreadable(std::format("it may run as emulated x64, and {}", dynamic.error().why));
    }
    if (runsEmulated(*layout, mappedMachine))
    {
        std::expected<ReadAt, Unreadable> fixedUp = emulatedView(*layout, file);
        if (!fixedUp.has_value())
        {
            return unreadable(std::move(fixedUp.error().why));
        }
        view = std::move(*fixedUp);
        emulated = true;
        if (!view(0, fileHeaders))
        {
            return unreadable("its file's headers can't be read");
        }
        std::expected<Layout, Unreadable> changed = parse(fileHeaders, fileSize);
        if (!changed.has_value())
        {
            return unreadable(std::move(changed.error().why));
        }
        // What else Windows may patch is as its file says: no fixup changes where that is.
        changed->patches = std::move(layout->patches);
        changed->patchedBy = std::move(layout->patchedBy);
        changed->dynamicTable = layout->dynamicTable;
        changed->dynamicPlacing = std::move(layout->dynamicPlacing);
        emulatedFixups.reserve(layout->arm64x.size());
        for (const Arm64xFixup& fixup : layout->arm64x)
        {
            emulatedFixups.push_back({.begin = fixup.rva, .end = fixup.rva + fixup.width});
        }
        emulatedFixups = sortedAndMerged(std::move(emulatedFixups));
        layout = std::move(changed);
    }
    // An Any CPU .NET image a 64-bit process runs: its PE32 headers are converted to PE32+ in memory (#5020), so they
    // are compared with the file's converted the same way. Anything else of it differs as before.
    bool asPe32Plus = false;
    if (!layout->pe32Plus && u16(mappedHeaders, layout->optionalAt) == PE32_PLUS_MAGIC && runsAsPe32Plus(*layout, view))
    {
        if (std::optional<std::vector<std::byte>> converted = convertedToPe32Plus(*layout, fileHeaders); converted.has_value())
        {
            fileHeaders = std::move(*converted);
            asPe32Plus = true;
        }
    }
    // Without NX_COMPAT, a 32-bit process has no DEP: data it writes can run, and that can't be compared. A converted
    // image runs in a 64-bit process, which always has DEP, whatever its file says (#5023).
    if (!layout->pe32Plus && !layout->nxCompat && !asPe32Plus)
    {
        return unreadable("it is a 32-bit program without DEP, whose data could run, so it can't be compared");
    }
    // A converted image isn't relocated, so its ImageBase is still the file's and is compared with the rest.
    if (!asPe32Plus)
    {
        const auto imageBase = static_cast<std::ptrdiff_t>(layout->imageBaseAt);
        std::fill_n(fileHeaders.begin() + imageBase, layout->pointerSize, std::byte{0});
        std::fill_n(mappedHeaders.begin() + imageBase, layout->pointerSize, std::byte{0});
    }
    for (const Range& patch : layout->patches)
    {
        for (std::uint64_t byte = patch.begin; byte < std::min(patch.end, layout->headersSize); ++byte)
        {
            fileHeaders[static_cast<std::size_t>(byte)] = mappedHeaders[static_cast<std::size_t>(byte)];
        }
    }
    if (fileHeaders != mappedHeaders)
    {
        return differs("its headers in memory aren't its file's");
    }

    // A converted image's loader writes nothing into it and doesn't relocate it (convertedToPe32Plus()): it is compared
    // whole, as its file. Its import slots lie in its code, which loaderWrites() would refuse.
    std::expected<LoaderWrites, Unreadable> writes =
        asPe32Plus ? std::expected<LoaderWrites, Unreadable>{} : loaderWrites(*layout, view, emulated);
    if (!writes.has_value())
    {
        // The file's import tables couldn't be followed. They hold only RVAs, which the loader never relocates or
        // rewrites, so where they differ from memory the file was changed: say so, rather than only that it couldn't be
        // confirmed.
        if (importTablesDiffer(*layout, view, memory))
        {
            return differs("its import tables in memory aren't its file's");
        }
        return unreadable(std::move(writes.error().why));
    }
    mergePatches(*layout);                                          // the last that could be dropped have been
    const std::uint64_t delta = mappedBase - layout->preferredBase; // modulo 2^64, as the loader adds it
    std::vector<Fixup> fixups;
    if (delta != 0 && !asPe32Plus)
    {
        std::expected<std::vector<Fixup>, Unreadable> read = relocations(*layout, view);
        if (!read.has_value())
        {
            return unreadable(std::move(read.error().why));
        }
        fixups = std::move(*read);
        // Which of the two Windows applies first isn't known, and nothing measured has both at one place.
        if (std::ranges::any_of(fixups,
                                [&emulatedFixups](const Fixup& fixup)
                                { return overlapsAny(emulatedFixups, {.begin = fixup.rva, .end = fixup.rva + fixup.width}); }))
        {
            return unreadable("it runs as emulated x64, and an ARM64X fixup changes a relocated value");
        }
    }
    // So, where Cygwin's or MSYS2's runtime applies pseudo-relocations, are those bytes alone (#4988), once what else
    // is skipped or relocated is known: the list must lie outside all of it. A list this can't find or read leaves a
    // mismatch anywhere unreadable. Its targets are never in the headers, compared above.
    if (layout->patchedBy.empty() && !asPe32Plus)
    {
        std::vector<Range> skipped = writes->ranges;
        skipped.insert(skipped.end(), layout->patches.begin(), layout->patches.end());
        if (std::expected<void, Unreadable> pseudo = pseudoRelocations(*layout, view, writes->imports, skipped, fixups);
            !pseudo.has_value())
        {
            layout->patchedBy = std::format("its Cygwin or MSYS2 runtime's pseudo-relocations: {}", pseudo.error().why);
        }
    }

    // A slot the loader writes is skipped below, but not what it holds: still the file's value (relocated), as an
    // unresolved delay import's is, or a pointer out of the image, to the DLL or ntdll routine it was resolved to. One
    // that points elsewhere into the image was written by something else, and could steer calls into chosen code.
    std::vector<std::byte> fileSlots;
    std::vector<std::byte> memorySlots;
    for (const Range& write : writes->ranges)
    {
        const Section* section = sectionHolding(*layout, write);
        if (write.kind == SlotKind::Opaque || section == nullptr || !section->compared())
        {
            continue;
        }
        const unsigned width = layout->pointerSize;
        // In blocks, not a slot at a time: each read of the file or the process is a system call (#5051).
        constexpr std::uint64_t BLOCK = 64ULL * 1024U;
        for (std::uint64_t slot = write.begin; slot + width <= write.end; slot += width)
        {
            const std::uint64_t at = (slot - write.begin) % BLOCK;
            if (at == 0)
            {
                const std::uint64_t whole = write.end - slot - ((write.end - slot) % width);
                fileSlots.resize(static_cast<std::size_t>(std::min(BLOCK, whole)));
                memorySlots.resize(fileSlots.size());
                if (!view(section->rawPointer + (slot - section->virtualAddress), fileSlots) || !memory(slot, memorySlots))
                {
                    return unreadable("a slot its loader fills can't be read");
                }
            }
            if (const auto fixup = std::ranges::lower_bound(fixups, slot, {}, &Fixup::rva); fixup != fixups.end() && fixup->rva == slot)
            {
                addDelta(fileSlots, at, fixup->width, delta);
            }
            const std::uint64_t value = readLe(memorySlots, at, width);
            if (readLe(fileSlots, at, width) == value)
            {
                continue;
            }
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
        const std::uint64_t sectionEnd = section.comparedRange().end;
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
            fromFile.assign(size, std::byte{0});
            fromMemory.resize(size);
            // Past the file's bytes, Windows fills the last page with zeros.
            const std::uint64_t offset = rva - section.virtualAddress;
            const std::uint64_t inFile = offset < section.fileLength ? std::min<std::uint64_t>(size, section.fileLength - offset) : 0;
            if (inFile != 0 && !view(section.rawPointer + offset, std::span(fromFile).first(static_cast<std::size_t>(inFile))))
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
            for (const Range& write : writes->ranges)
            {
                const std::uint64_t from = std::max(write.begin, rva);
                const std::uint64_t to = std::min(write.end, end);
                for (std::uint64_t byte = from; byte < to; ++byte)
                {
                    fromFile[static_cast<std::size_t>(byte - rva)] = fromMemory[static_cast<std::size_t>(byte - rva)];
                }
            }
            // What Windows may patch: sorted and disjoint, so the ones in this chunk follow the first that ends past it.
            for (auto patch = std::ranges::upper_bound(layout->patches, rva, {}, &Range::end);
                 patch != layout->patches.end() && patch->begin < end;
                 ++patch)
            {
                for (std::uint64_t byte = std::max(patch->begin, rva); byte < std::min(patch->end, end); ++byte)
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

std::expected<DynamicRelocationSummary, std::string> readDynamicRelocations(const ReadAt& file, std::uint64_t fileSize)
{
    std::vector<std::byte> headers(static_cast<std::size_t>(std::min(fileSize, MAX_HEADERS)));
    if (headers.empty() || !file(0, headers))
    {
        return std::unexpected(std::string("its file's headers can't be read"));
    }
    std::expected<Layout, Unreadable> layout = parse(headers, fileSize);
    if (!layout.has_value())
    {
        return std::unexpected(std::move(layout.error().why));
    }
    if (std::expected<void, Unreadable> dynamic = dynamicRelocations(*layout, file); !dynamic.has_value())
    {
        return std::unexpected(std::move(dynamic.error().why));
    }
    DynamicRelocationSummary summary{.declared = layout->dynamicRelocations, .fixupsBySymbol = std::move(layout->patchKinds)};
    mergePatches(*layout);
    for (const Range& patch : layout->patches)
    {
        summary.skippedBytes += patch.end - patch.begin;
    }
    return summary;
}

} // namespace Platform::PeImage
