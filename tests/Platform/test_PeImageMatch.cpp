/// @file test_PeImageMatch.cpp
/// @brief Platform::PeImage::compareMappedImage() (#4022): a running image is compared with its file, so a file
/// rewritten after the image was made from it (Process Herpaderping) is refused. On a synthetic PE32+ image, mapped
/// into a buffer as the loader maps it.

#include "Platform/ImageReadRefusal.h"
#include "Platform/PeImageMatch.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <initializer_list>
#include <iostream>
#include <iterator>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <tuple>
#include <utility>
#include <vector>

namespace
{

using Platform::PeImage::compareMappedImage;
using Platform::PeImage::ReadAt;
using Platform::PeImage::Verdict;

constexpr std::uint64_t PREFERRED_BASE = 0x140000000ULL;
constexpr std::uint32_t HEADERS = 0x400;
constexpr std::uint32_t TEXT_RVA = 0x1000;
constexpr std::uint32_t TEXT_RAW = 0x400;
constexpr std::uint32_t RDATA_RVA = 0x2000;
constexpr std::uint32_t RDATA_RAW = 0x600;
constexpr std::uint32_t DATA_RVA = 0x3000;
constexpr std::uint32_t DATA_RAW = 0x800;
constexpr std::uint32_t RELOC_RVA = 0x4000;
constexpr std::uint32_t RELOC_RAW = 0xA00;
constexpr std::uint32_t SECTION_SIZE = 0x200;
constexpr std::uint32_t IMAGE_SIZE = 0x5000;
constexpr std::uint32_t NT = 0x80;
constexpr std::uint32_t OPTIONAL = NT + 4 + 20;
constexpr std::uint32_t SECTION_TABLE = OPTIONAL + 240;
constexpr std::uint32_t FIXUP_RVA = TEXT_RVA + 0x10;  // a DIR64 in the code
constexpr std::uint32_t IMPORTS_RVA = RDATA_RVA;      // one import descriptor and the terminating one
constexpr std::uint32_t NAMES_RVA = RDATA_RVA + 0x40; // its name table: two entries and a zero
constexpr std::uint32_t IAT_RVA = RDATA_RVA + 0x80;   // its thunk slots, which the loader fills in
constexpr std::uint32_t IAT_SLOTS = 2;
constexpr std::uint32_t TEXT_FLAGS = 0x60000020U;  // code, execute, read
constexpr std::uint32_t RDATA_FLAGS = 0x40000040U; // read-only data

void put16(std::vector<std::byte>& bytes, std::size_t at, std::uint16_t value)
{
    bytes[at] = static_cast<std::byte>(value & 0xFFU);
    bytes[at + 1] = static_cast<std::byte>(value >> 8U);
}

void put32(std::vector<std::byte>& bytes, std::size_t at, std::uint32_t value)
{
    put16(bytes, at, static_cast<std::uint16_t>(value & 0xFFFFU));
    put16(bytes, at + 2, static_cast<std::uint16_t>(value >> 16U));
}

void put64(std::vector<std::byte>& bytes, std::size_t at, std::uint64_t value)
{
    put32(bytes, at, static_cast<std::uint32_t>(value & 0xFFFFFFFFU));
    put32(bytes, at + 4, static_cast<std::uint32_t>(value >> 32U));
}

std::uint64_t get64(const std::vector<std::byte>& bytes, std::size_t at)
{
    std::uint64_t value = 0;
    for (std::size_t i = 0; i < 8; ++i)
    {
        value |= static_cast<std::uint64_t>(std::to_integer<unsigned>(bytes[at + i])) << (8U * i);
    }
    return value;
}

void section(std::vector<std::byte>& file, std::uint32_t index, std::uint32_t rva, std::uint32_t raw, std::uint32_t characteristics)
{
    const std::size_t at = SECTION_TABLE + (static_cast<std::size_t>(index) * 40);
    put32(file, at + 8, SECTION_SIZE); // VirtualSize
    put32(file, at + 12, rva);
    put32(file, at + 16, SECTION_SIZE); // SizeOfRawData
    put32(file, at + 20, raw);
    put32(file, at + 36, characteristics);
}

void directory(std::vector<std::byte>& file, std::uint32_t index, std::uint32_t rva, std::uint32_t size)
{
    put32(file, OPTIONAL + 112 + (index * 8), rva);
    put32(file, OPTIONAL + 112 + (index * 8) + 4, size);
}

std::size_t rawOf(std::uint32_t rva)
{
    for (const auto& [sectionRva, raw] :
         {std::pair{TEXT_RVA, TEXT_RAW}, {RDATA_RVA, RDATA_RAW}, {DATA_RVA, DATA_RAW}, {RELOC_RVA, RELOC_RAW}})
    {
        if (rva >= sectionRva && rva < sectionRva + SECTION_SIZE)
        {
            return raw + (rva - sectionRva);
        }
    }
    return 0;
}

/// A PE32+ file: code with a DIR64 fixup, read-only data with one import's tables, writable data, and relocations.
/// @p relocationType is the fixup's type (10 = DIR64).
std::vector<std::byte> makeFile(std::uint16_t relocationType = 10)
{
    std::vector<std::byte> file(RELOC_RAW + SECTION_SIZE, std::byte{0});
    file[0] = std::byte{'M'};
    file[1] = std::byte{'Z'};
    put32(file, 0x3C, NT);
    put32(file, NT, 0x00004550U);
    put16(file, NT + 4, 0x8664);     // Machine
    put16(file, NT + 6, 4);          // NumberOfSections
    put32(file, NT + 8, 0x5F5E100U); // TimeDateStamp
    put16(file, NT + 20, 240);       // SizeOfOptionalHeader
    put16(file, OPTIONAL, 0x20B);    // PE32+
    put64(file, OPTIONAL + 24, PREFERRED_BASE);
    put32(file, OPTIONAL + 32, 0x1000); // SectionAlignment
    put32(file, OPTIONAL + 36, 0x200);  // FileAlignment
    put32(file, OPTIONAL + 56, IMAGE_SIZE);
    put32(file, OPTIONAL + 60, HEADERS);
    put32(file, OPTIONAL + 108, 16); // NumberOfRvaAndSizes
    directory(file, 1, IMPORTS_RVA, 40);
    directory(file, 5, RELOC_RVA, 12);
    directory(file, 12, IAT_RVA, IAT_SLOTS * 8);
    section(file, 0, TEXT_RVA, TEXT_RAW, TEXT_FLAGS);
    section(file, 1, RDATA_RVA, RDATA_RAW, RDATA_FLAGS);
    section(file, 2, DATA_RVA, DATA_RAW, 0xC0000040U);   // data, read, write
    section(file, 3, RELOC_RVA, RELOC_RAW, 0x42000040U); // relocations, read, discardable
    for (std::uint32_t i = 0; i < SECTION_SIZE; ++i)
    {
        file[TEXT_RAW + i] = static_cast<std::byte>(((i * 7U) + 3U) & 0xFFU);
        file[DATA_RAW + i] = static_cast<std::byte>(i & 0xFFU);
        if (i >= 0x100)
        {
            file[RDATA_RAW + i] = static_cast<std::byte>(((i * 5U) + 1U) & 0xFFU); // names, strings
        }
    }
    put64(file, TEXT_RAW + (FIXUP_RVA - TEXT_RVA), PREFERRED_BASE + 0x1234);
    put32(file, rawOf(IMPORTS_RVA), NAMES_RVA);              // OriginalFirstThunk
    put32(file, rawOf(IMPORTS_RVA) + 12, RDATA_RVA + 0x100); // Name
    put32(file, rawOf(IMPORTS_RVA) + 16, IAT_RVA);           // FirstThunk
    for (std::uint32_t slot = 0; slot < IAT_SLOTS; ++slot)
    {
        put64(file, rawOf(NAMES_RVA) + (static_cast<std::size_t>(slot) * 8), RDATA_RVA + 0x120 + (slot * 0x10));
        put64(file, rawOf(IAT_RVA) + (static_cast<std::size_t>(slot) * 8), RDATA_RVA + 0x120 + (slot * 0x10));
    }
    put32(file, RELOC_RAW, TEXT_RVA);
    put32(file, RELOC_RAW + 4, 12);
    put16(file, RELOC_RAW + 8, static_cast<std::uint16_t>((static_cast<std::uint32_t>(relocationType) << 12U) | (FIXUP_RVA - TEXT_RVA)));
    put16(file, RELOC_RAW + 10, 0); // ABSOLUTE padding
    return file;
}

/// @p file mapped at @p base as the loader maps it: the sections at their RVAs, the fixup and ImageBase moved by the
/// relocation, and the IAT filled in.
std::vector<std::byte> mapImage(const std::vector<std::byte>& file, std::uint64_t base)
{
    std::vector<std::byte> image(IMAGE_SIZE, std::byte{0});
    std::copy_n(file.begin(), HEADERS, image.begin());
    for (const auto& [rva, raw] : {std::pair{TEXT_RVA, TEXT_RAW}, {RDATA_RVA, RDATA_RAW}, {DATA_RVA, DATA_RAW}, {RELOC_RVA, RELOC_RAW}})
    {
        std::copy_n(file.begin() + raw, SECTION_SIZE, image.begin() + rva);
    }
    const std::uint64_t delta = base - PREFERRED_BASE;
    put64(image, OPTIONAL + 24, base);
    put64(image, FIXUP_RVA, get64(image, FIXUP_RVA) + delta);
    for (std::uint32_t i = 0; i < IAT_SLOTS * 8; ++i)
    {
        image[IAT_RVA + i] = std::byte{0xEE};
    }
    return image;
}

ReadAt reader(const std::vector<std::byte>& bytes)
{
    return [&bytes](std::uint64_t offset, std::span<std::byte> out)
    {
        if (offset > bytes.size() || out.size() > bytes.size() - offset)
        {
            return false;
        }
        std::copy_n(bytes.begin() + static_cast<std::ptrdiff_t>(offset), out.size(), out.begin());
        return true;
    };
}

Platform::PeImage::Result compare(const std::vector<std::byte>& file, const std::vector<std::byte>& image, std::uint64_t base)
{
    return compareMappedImage(reader(file), file.size(), reader(image), base);
}

constexpr std::uint32_t DVRT_CONFIG_RVA = RDATA_RVA + 0x100;
constexpr std::uint32_t DVRT_CONFIG_SIZE = 0xE8;
constexpr std::uint32_t DVRT_RVA = RELOC_RVA + 0x40;
constexpr std::uint64_t SYMBOL_IMPORT_CONTROL = 3;
constexpr std::uint64_t SYMBOL_ARM64X = 6;

/// @p file with a load configuration (in read-only data) that places a dynamic value relocation table, version 1, in
/// .reloc (DynamicValueRelocTableOffset/Section): one IMAGE_DYNAMIC_RELOCATION64 for @p symbol, whose fixups are one
/// block of @p records for the page at @p page.
std::vector<std::byte> withDynamicRelocations(std::vector<std::byte> file,
                                              std::uint64_t symbol,
                                              const std::vector<std::uint16_t>& records,
                                              std::uint32_t page = TEXT_RVA)
{
    const std::size_t config = rawOf(DVRT_CONFIG_RVA);
    std::fill_n(file.begin() + static_cast<std::ptrdiff_t>(config), DVRT_CONFIG_SIZE, std::byte{0});
    put32(file, config, DVRT_CONFIG_SIZE);
    put32(file, config + 0xE0, DVRT_RVA - RELOC_RVA); // DynamicValueRelocTableOffset
    put16(file, config + 0xE4, 4);                    // DynamicValueRelocTableSection: .reloc, counted from 1
    directory(file, 10, DVRT_CONFIG_RVA, DVRT_CONFIG_SIZE);
    const auto blockSize = static_cast<std::uint32_t>(8 + (records.size() * 2));
    const std::size_t at = rawOf(DVRT_RVA);
    put32(file, at, 1);                  // Version
    put32(file, at + 4, 12 + blockSize); // Size
    put64(file, at + 8, symbol);         // Symbol
    put32(file, at + 16, blockSize);     // BaseRelocSize
    put32(file, at + 20, page);          // VirtualAddress
    put32(file, at + 24, blockSize);     // SizeOfBlock
    for (std::size_t i = 0; i < records.size(); ++i)
    {
        put16(file, at + 28 + (i * 2), records[i]);
    }
    return file;
}

/// ARM64X fixups (LLVM's Arm64XRelocRef: Offset:12, Type:2, Size:2) at .text + 0x40, + 0x60 and + 0x100.
std::vector<std::byte> withArm64xFixups()
{
    return withDynamicRelocations(makeFile(),
                                  SYMBOL_ARM64X,
                                  {
                                      0x9040,
                                      0xBEEF,
                                      0xDEAD, // a value fixup of 4 bytes (Size 2) and its value
                                      0x2060,
                                      0x0001, // a delta fixup (+1 * 4) of a 32-bit value
                                      0xC100, // a zero fill of 8 bytes (Size 3)
                                  });
}

// Builders for the refusal tests (#4958): raw bytes for dynamic relocation tables, base relocations and the tables the
// loader's writes are worked out from.

using Bytes = std::vector<std::byte>;
using ReadFilter = bool (*)(std::uint64_t offset, std::size_t size);

constexpr std::uint32_t DELAY_RVA = RDATA_RVA + 0xB0; // two delay-load descriptors
constexpr std::uint32_t DELAY_IAT_RVA = RDATA_RVA + 0x90;
constexpr std::uint32_t DELAY_HANDLE_RVA = RDATA_RVA + 0xA0;
constexpr std::uint32_t TLS_RVA = RDATA_RVA + 0xC0;
constexpr std::uint32_t TLS_INDEX_RVA = RDATA_RVA + 0xF0;
constexpr std::uint64_t SYMBOL_RF_PROLOGUE = 1;
constexpr std::uint64_t SYMBOL_INDIR_CONTROL = 4;
constexpr std::uint64_t SYMBOL_SWITCHTABLE = 5;
constexpr std::uint64_t SYMBOL_FUNCTION_OVERRIDE = 7;
constexpr std::uint64_t SYMBOL_ARM64_IMPORT_CALL = 8;
constexpr std::uint64_t RELOCATED_BASE = 0x7FF600000000ULL;
constexpr std::uint16_t MACHINE_ARM64 = 0xAA64;

void append(Bytes& out, std::uint64_t value, unsigned width)
{
    for (unsigned i = 0; i < width; ++i)
    {
        out.push_back(static_cast<std::byte>((value >> (8U * i)) & 0xFFU));
    }
}

Bytes words(std::initializer_list<std::uint16_t> values)
{
    Bytes out;
    for (const std::uint16_t value : values)
    {
        append(out, value, 2);
    }
    return out;
}

Bytes dwords(std::initializer_list<std::uint32_t> values)
{
    Bytes out;
    for (const std::uint32_t value : values)
    {
        append(out, value, 4);
    }
    return out;
}

Bytes concat(std::initializer_list<Bytes> parts)
{
    Bytes out;
    for (const Bytes& part : parts)
    {
        out.insert(out.end(), part.begin(), part.end());
    }
    return out;
}

constexpr std::uint16_t relocEntry(unsigned type, unsigned offset)
{
    return static_cast<std::uint16_t>((type << 12U) | offset);
}

/// An IMAGE_BASE_RELOCATION block: the page, the size, then @p payload.
Bytes relocBlock(std::uint32_t page, const Bytes& payload)
{
    Bytes out;
    append(out, page, 4);
    append(out, 8 + payload.size(), 4);
    out.insert(out.end(), payload.begin(), payload.end());
    return out;
}

/// A version 1 entry (IMAGE_DYNAMIC_RELOCATION64): the Symbol, the fixups' size, then the fixups.
Bytes entryV1(std::uint64_t symbol, const Bytes& fixups)
{
    Bytes out;
    append(out, symbol, 8);
    append(out, fixups.size(), 4);
    out.insert(out.end(), fixups.begin(), fixups.end());
    return out;
}

/// A version 2 entry (IMAGE_DYNAMIC_RELOCATION64_V2): HeaderSize, FixupInfoSize, the Symbol, 8 more header bytes.
Bytes entryV2(std::uint64_t symbol, const Bytes& fixups, std::uint32_t headerSize = 24)
{
    Bytes out;
    append(out, headerSize, 4);
    append(out, fixups.size(), 4);
    append(out, symbol, 8);
    append(out, 0, 8);
    out.insert(out.end(), fixups.begin(), fixups.end());
    return out;
}

/// IMAGE_DYNAMIC_RELOCATION_TABLE: the Version, the entries' size, then the entries.
Bytes tableOf(std::uint32_t version, const Bytes& entries)
{
    Bytes out;
    append(out, version, 4);
    append(out, entries.size(), 4);
    out.insert(out.end(), entries.begin(), entries.end());
    return out;
}

/// One IMAGE_FUNCTION_OVERRIDE_DYNAMIC_RELOCATION: OriginalRva, BDDOffset, RvaSize, BaseRelocSize, the RVAs, the blocks.
Bytes overrideEntry(const Bytes& rvas, const Bytes& blocks)
{
    Bytes out;
    append(out, 0x1000, 4);
    append(out, 0, 4);
    append(out, rvas.size(), 4);
    append(out, blocks.size(), 4);
    out.insert(out.end(), rvas.begin(), rvas.end());
    out.insert(out.end(), blocks.begin(), blocks.end());
    return out;
}

/// IMAGE_FUNCTION_OVERRIDE_HEADER (FuncOverrideSize), then @p entries.
Bytes overridePayload(const Bytes& entries)
{
    Bytes out;
    append(out, entries.size(), 4);
    out.insert(out.end(), entries.begin(), entries.end());
    return out;
}

/// @p file with a load configuration that places @p table, in .reloc, as its dynamic value relocation table.
Bytes withTable(Bytes file, const Bytes& table)
{
    const std::size_t config = rawOf(DVRT_CONFIG_RVA);
    std::fill_n(file.begin() + static_cast<std::ptrdiff_t>(config), DVRT_CONFIG_SIZE, std::byte{0});
    put32(file, config, DVRT_CONFIG_SIZE);
    put32(file, config + 0xE0, DVRT_RVA - RELOC_RVA);
    put16(file, config + 0xE4, 4);
    directory(file, 10, DVRT_CONFIG_RVA, DVRT_CONFIG_SIZE);
    std::ranges::copy(table, file.begin() + static_cast<std::ptrdiff_t>(rawOf(DVRT_RVA)));
    return file;
}

/// @p file with section @p index's VirtualSize and characteristics set.
Bytes withSection(Bytes file, std::uint32_t index, std::uint32_t virtualSize, std::uint32_t characteristics)
{
    const std::size_t at = SECTION_TABLE + (static_cast<std::size_t>(index) * 40);
    put32(file, at + 8, virtualSize);
    put32(file, at + 36, characteristics);
    return file;
}

/// @p file with a zeroed load configuration of @p size bytes (in read-only data) and no dynamic relocations.
Bytes withLoadConfig(Bytes file, std::uint32_t size)
{
    const std::size_t at = rawOf(DVRT_CONFIG_RVA);
    std::fill_n(file.begin() + static_cast<std::ptrdiff_t>(at), 0x100, std::byte{0});
    put32(file, at, size);
    directory(file, 10, DVRT_CONFIG_RVA, size);
    return file;
}

/// @p file with a delay import whose two slots and module handle are in read-only data (its name table is the import's).
Bytes withDelayImport(Bytes file)
{
    directory(file, 13, DELAY_RVA, 64);
    const std::size_t at = rawOf(DELAY_RVA);
    put32(file, at + 4, RDATA_RVA + 0x100);
    put32(file, at + 8, DELAY_HANDLE_RVA);
    put32(file, at + 12, DELAY_IAT_RVA);
    put32(file, at + 16, NAMES_RVA);
    for (std::uint32_t slot = 0; slot < IAT_SLOTS; ++slot)
    {
        put64(file,
              rawOf(DELAY_IAT_RVA) + (static_cast<std::size_t>(slot) * 8),
              PREFERRED_BASE + TEXT_RVA + 0x100 + (static_cast<std::uint64_t>(slot) * 0x10));
    }
    return file;
}

/// @p file with a TLS directory at @p tlsRva whose AddressOfIndex is the VA @p indexVa.
Bytes withTls(Bytes file, std::uint32_t tlsRva, std::uint64_t indexVa)
{
    directory(file, 9, tlsRva, 40);
    put64(file, rawOf(tlsRva) + 16, indexVa);
    return file;
}

constexpr std::uint32_t EC_ENTRY_POINT = TEXT_RVA + 0x20;
constexpr std::uint32_t EC_CONFIG_RVA = RELOC_RVA + 0x100;
constexpr std::uint32_t EC_CONFIG_SIZE = 0xD0;
constexpr std::uint32_t EC_METADATA_RVA = RDATA_RVA + 0x90;
constexpr std::uint32_t EC_AUXILIARY_IAT_RVA = RDATA_RVA + 0x58;
/// Each field of the ARM64X metadata that names a slot the loader fills with a routine, and the slot.
constexpr std::array<std::pair<std::uint32_t, std::uint32_t>, 8> EC_ROUTINES = {
    {
        {20, RDATA_RVA + 0xE0},
        {24, RDATA_RVA + 0xE8},
        {28, RDATA_RVA + 0xF0},
        {32, RDATA_RVA + 0xF8},
        {36, RELOC_RVA + 0x1D0},
        {56, RELOC_RVA + 0x1D8},
        {60, RELOC_RVA + 0x1E0},
        {72, RELOC_RVA + 0x1E8},
    },
};
constexpr std::uint32_t EC_GUARD_SLOT = RDATA_RVA + 0x1F0; ///< What the EC load configuration says the loader fills
constexpr std::uint32_t LOAD_CONFIG_DIRECTORY = OPTIONAL + 112 + (10 * 8);

/// The records of an ARM64X value fixup of @p width bytes (2 or 4) at @p offset in its page.
Bytes valueFixup(std::uint32_t offset, std::uint32_t value, unsigned width)
{
    Bytes out;
    append(out, (width == 2 ? 0x5000U : 0x9000U) | offset, 2);
    append(out, value, width);
    return out;
}

/// An ARM64X file (#5042): fixups that give it another machine, entry point and load configuration directory in the
/// headers, as dllhost.exe's do, and change @p code in .text (by default a value, a delta and a zero fill).
Bytes withEmulatedView(const Bytes& code = concat({valueFixup(0x40, 0xDEADBEEF, 4), words({0x2060, 0x0001, 0xC100})}),
                       const Bytes& headers = {})
{
    auto file = withTable(makeFile(),
                          tableOf(1,
                                  entryV1(SYMBOL_ARM64X,
                                          concat({
                                              relocBlock(0,
                                                         concat({
                                                             valueFixup(NT + 4, MACHINE_ARM64, 2),
                                                             valueFixup(OPTIONAL + 16, EC_ENTRY_POINT, 4),
                                                             valueFixup(LOAD_CONFIG_DIRECTORY, EC_CONFIG_RVA, 4),
                                                             valueFixup(LOAD_CONFIG_DIRECTORY + 4, EC_CONFIG_SIZE, 4),
                                                             headers,
                                                         })),
                                              relocBlock(TEXT_RVA, code),
                                          }))));
    put32(file, rawOf(EC_CONFIG_RVA), EC_CONFIG_SIZE);
    put64(file, rawOf(EC_CONFIG_RVA) + 0x70, PREFERRED_BASE + EC_GUARD_SLOT);
    return file;
}

/// What Windows maps of withEmulatedView()'s file in an emulated process, written out by hand.
Bytes emulatedImage(Bytes file, std::uint64_t base)
{
    put16(file, NT + 4, MACHINE_ARM64);
    put32(file, OPTIONAL + 16, EC_ENTRY_POINT);
    directory(file, 10, EC_CONFIG_RVA, EC_CONFIG_SIZE);
    put32(file, TEXT_RAW + 0x40, 0xDEADBEEFU);
    put32(file, TEXT_RAW + 0x60, static_cast<std::uint32_t>(get64(file, TEXT_RAW + 0x60)) + 4);
    std::fill_n(file.begin() + TEXT_RAW + 0x100, 8, std::byte{0});
    return mapImage(file, base);
}

/// withEmulatedView()'s file with ARM64X metadata, which its emulated view's load configuration points to.
Bytes withEcMetadata(std::uint32_t version = 2)
{
    auto file = withEmulatedView();
    put64(file, rawOf(EC_CONFIG_RVA) + 0xC8, PREFERRED_BASE + EC_METADATA_RVA);
    const std::size_t at = rawOf(EC_METADATA_RVA);
    put32(file, at, version);
    for (const auto& [field, slot] : EC_ROUTINES)
    {
        put32(file, at + field, slot);
    }
    put32(file, at + 44, EC_AUXILIARY_IAT_RVA);
    directory(file, 12, IAT_RVA, (IAT_SLOTS + 1) * 8); // with the zero that ends the import's slots
    for (std::uint32_t slot = 0; slot < IAT_SLOTS; ++slot)
    {
        put64(file, rawOf(EC_AUXILIARY_IAT_RVA) + (static_cast<std::size_t>(slot) * 8), PREFERRED_BASE + TEXT_RVA + 0x80 + (slot * 8ULL));
    }
    return file;
}

struct RelocBlock
{
    RelocBlock(std::uint32_t onPage, std::vector<std::uint16_t> records) : page(onPage), entries(std::move(records))
    {}
    std::uint32_t page;
    std::vector<std::uint16_t> entries;
};

/// Replaces @p file's base relocations with @p blocks.
void setRelocations(Bytes& file, const std::vector<RelocBlock>& blocks)
{
    std::size_t at = RELOC_RAW;
    for (const RelocBlock& block : blocks)
    {
        put32(file, at, block.page);
        put32(file, at + 4, static_cast<std::uint32_t>(8 + (block.entries.size() * 2)));
        for (std::size_t i = 0; i < block.entries.size(); ++i)
        {
            put16(file, at + 8 + (i * 2), block.entries[i]);
        }
        at += 8 + (block.entries.size() * 2);
    }
    directory(file, 5, RELOC_RVA, static_cast<std::uint32_t>(at - RELOC_RAW));
}

/// @p bytes read as @p reader does, except where @p fails says a read (not the one at offset 0) can't be.
ReadAt failingReader(const Bytes& bytes, ReadFilter fails)
{
    return [&bytes, fails](std::uint64_t offset, std::span<std::byte> out)
    {
        if (offset != 0 && fails(offset, out.size()))
        {
            return false;
        }
        return reader(bytes)(offset, out);
    };
}

std::string dynamicError(const Bytes& file)
{
    const auto summary = Platform::PeImage::readDynamicRelocations(reader(file), file.size());
    EXPECT_FALSE(summary.has_value());
    return summary.has_value() ? std::string() : summary.error();
}

} // namespace

TEST(PeImageMatchTest, AnImageAtItsPreferredBaseMatchesItsFile)
{
    const auto file = makeFile();
    const auto result = compare(file, mapImage(file, PREFERRED_BASE), PREFERRED_BASE);
    EXPECT_EQ(result.verdict, Verdict::Matches) << result.why;
}

TEST(PeImageMatchTest, ARelocatedImageMatchesOnceItsRelocationsAreApplied)
{
    const auto file = makeFile();
    constexpr std::uint64_t base = 0x7FF600000000ULL;
    const auto result = compare(file, mapImage(file, base), base);
    EXPECT_EQ(result.verdict, Verdict::Matches) << result.why;
}

TEST(PeImageMatchTest, ARelocatedImageComparedAtTheWrongBaseDiffers)
{
    const auto file = makeFile();
    const auto result = compare(file, mapImage(file, 0x7FF600000000ULL), PREFERRED_BASE);
    EXPECT_EQ(result.verdict, Verdict::Differs);
}

// The Herpaderping case: the file's code was rewritten after the image was made from it.
TEST(PeImageMatchTest, CodeRewrittenInTheFileDiffers)
{
    auto file = makeFile();
    const auto image = mapImage(file, PREFERRED_BASE);
    file[TEXT_RAW + 0x80] ^= std::byte{0xFF};
    const auto result = compare(file, image, PREFERRED_BASE);
    EXPECT_EQ(result.verdict, Verdict::Differs);
    EXPECT_NE(result.why.find("0x1080"), std::string::npos) << result.why;
}

TEST(PeImageMatchTest, AHeaderRewrittenInTheFileDiffers)
{
    auto file = makeFile();
    const auto image = mapImage(file, PREFERRED_BASE);
    put32(file, NT + 8, 0x12345678U); // TimeDateStamp
    EXPECT_EQ(compare(file, image, PREFERRED_BASE).verdict, Verdict::Differs);
}

TEST(PeImageMatchTest, WhatTheLoaderWritesIsntCompared)
{
    // The import's thunk slots (in read-only data) are filled in; a writable section may hold anything by now.
    const auto file = makeFile();
    auto image = mapImage(file, PREFERRED_BASE);
    image[DATA_RVA + 5] ^= std::byte{0xFF};
    EXPECT_EQ(compare(file, image, PREFERRED_BASE).verdict, Verdict::Matches);
}

TEST(PeImageMatchTest, CodeThatCantBeReadInMemoryIsUnreadableNotAMatch)
{
    const auto file = makeFile();
    const auto image = mapImage(file, PREFERRED_BASE);
    const ReadAt headersOnly = [&image](std::uint64_t offset, std::span<std::byte> out)
    {
        if (offset + out.size() > HEADERS)
        {
            return false;
        }
        std::copy_n(image.begin() + static_cast<std::ptrdiff_t>(offset), out.size(), out.begin());
        return true;
    };
    const auto result = compareMappedImage(reader(file), file.size(), headersOnly, PREFERRED_BASE);
    EXPECT_EQ(result.verdict, Verdict::Unreadable);
    EXPECT_FALSE(result.why.empty());
}

TEST(PeImageMatchTest, AFileThatIsntAnExecutableIsUnreadable)
{
    auto file = makeFile();
    const auto image = mapImage(file, PREFERRED_BASE);
    file[0] = std::byte{'X'};
    EXPECT_EQ(compare(file, image, PREFERRED_BASE).verdict, Verdict::Unreadable);
    EXPECT_EQ(compare({}, image, PREFERRED_BASE).verdict, Verdict::Unreadable);
}

TEST(PeImageMatchTest, ARelocationOfAnUnknownKindIsUnreadableOnlyWhenItMatters)
{
    const auto file = makeFile(5); // MIPS_JMPADDR: not one this applies
    EXPECT_EQ(compare(file, mapImage(file, PREFERRED_BASE), PREFERRED_BASE).verdict, Verdict::Matches)
        << "at the preferred base nothing is relocated";
    constexpr std::uint64_t base = 0x7FF600000000ULL;
    EXPECT_EQ(compare(file, mapImage(file, base), base).verdict, Verdict::Unreadable);
}

TEST(PeImageMatchTest, ADamagedHeaderIsUnreadable)
{
    auto file = makeFile();
    const auto image = mapImage(file, PREFERRED_BASE);
    put16(file, NT + 6, 2000); // NumberOfSections
    EXPECT_EQ(compare(file, image, PREFERRED_BASE).verdict, Verdict::Unreadable);
    file = makeFile();
    put32(file, OPTIONAL + 60, 0x100000); // SizeOfHeaders past the limit
    EXPECT_EQ(compare(file, image, PREFERRED_BASE).verdict, Verdict::Unreadable);
}

// The review of #4022: what an attacker controls in the file can't steer the comparison away from what runs.

TEST(PeImageMatchTest, ReadOnlyDataRewrittenInTheFileDiffers)
{
    // An import's DLL name, say: changing it loads another DLL with the same code.
    auto file = makeFile();
    const auto image = mapImage(file, PREFERRED_BASE);
    file[RDATA_RAW + 0x104] ^= std::byte{0x01};
    const auto result = compare(file, image, PREFERRED_BASE);
    EXPECT_EQ(result.verdict, Verdict::Differs);
    EXPECT_NE(result.why.find("read-only data"), std::string::npos) << result.why;
}

// #4959: clang's coverage build adds .lcovfun and .lcovmap, flagged discardable and nothing else. Windows maps them
// PAGE_NOACCESS, so they can't be read in memory: they aren't compared, and the image still matches.
TEST(PeImageMatchTest, ASectionMappedWithNoAccessIsntCompared)
{
    auto file = makeFile();
    put32(file, SECTION_TABLE + (3 * 40) + 36, 0x02000000U); // .reloc: discardable, no read, write or execute
    const auto image = mapImage(file, PREFERRED_BASE);
    const ReadAt noAccessUnreadable = [&image](std::uint64_t offset, std::span<std::byte> out)
    {
        if (offset + out.size() > RELOC_RVA && offset < RELOC_RVA + SECTION_SIZE)
        {
            return false;
        }
        std::copy_n(image.begin() + static_cast<std::ptrdiff_t>(offset), out.size(), out.begin());
        return true;
    };
    const auto result = compareMappedImage(reader(file), file.size(), noAccessUnreadable, PREFERRED_BASE);
    EXPECT_EQ(result.verdict, Verdict::Matches) << result.why;
}

// A file rewritten so its code reads as no-access doesn't escape the comparison: the section header is compared.
TEST(PeImageMatchTest, CodeMarkedNoAccessInTheFileDiffers)
{
    auto file = makeFile();
    const auto image = mapImage(file, PREFERRED_BASE);
    put32(file, SECTION_TABLE + 36, 0x02000000U);
    file[TEXT_RAW + 0x80] ^= std::byte{0xFF};
    EXPECT_EQ(compare(file, image, PREFERRED_BASE).verdict, Verdict::Differs);
}

TEST(PeImageMatchTest, AWritableCodeSectionIsStillCompared)
{
    auto file = makeFile();
    put32(file, SECTION_TABLE + 36, TEXT_FLAGS | 0x80000000U); // execute, read, write
    const auto image = mapImage(file, PREFERRED_BASE);
    EXPECT_EQ(compare(file, image, PREFERRED_BASE).verdict, Verdict::Matches);
    file[TEXT_RAW + 0x80] ^= std::byte{0xFF};
    EXPECT_EQ(compare(file, image, PREFERRED_BASE).verdict, Verdict::Differs);
}

TEST(PeImageMatchTest, AnIatDirectoryOverTheCodeDoesntHideIt)
{
    // Only the import's real thunk slots are skipped, never the IAT directory's range.
    auto file = makeFile();
    directory(file, 12, TEXT_RVA, SECTION_SIZE);
    const auto image = mapImage(file, PREFERRED_BASE);
    file[TEXT_RAW + 0x80] ^= std::byte{0xFF};
    EXPECT_EQ(compare(file, image, PREFERRED_BASE).verdict, Verdict::Differs);
}

TEST(PeImageMatchTest, HeadersTooSmallForTheSectionTableAreUnreadable)
{
    // A SizeOfHeaders that leaves out the section table would leave it uncompared (and once wrote past a buffer).
    for (const std::uint32_t size : {1U, 0x40U, SECTION_TABLE + 40U})
    {
        auto file = makeFile();
        const auto image = mapImage(file, PREFERRED_BASE);
        put32(file, OPTIONAL + 60, size);
        EXPECT_EQ(compare(file, image, PREFERRED_BASE).verdict, Verdict::Unreadable) << "SizeOfHeaders " << size;
    }
}

TEST(PeImageMatchTest, DuplicateRelocationsAreUnreadable)
{
    // Each copy would add the delta again, turning any file bytes into any code.
    auto file = makeFile();
    put32(file, RELOC_RAW + 4, 12);
    put16(file, RELOC_RAW + 10, static_cast<std::uint16_t>((10U << 12U) | (FIXUP_RVA - TEXT_RVA)));
    constexpr std::uint64_t base = 0x7FF600000000ULL;
    const auto result = compare(file, mapImage(file, base), base);
    EXPECT_EQ(result.verdict, Verdict::Unreadable);
    EXPECT_NE(result.why.find("overlap"), std::string::npos) << result.why;
}

TEST(PeImageMatchTest, ARelocationTableInWritableDataIsUnreadable)
{
    // A table the process could have rewritten can't say what the loader did.
    auto file = makeFile();
    std::copy_n(file.begin() + RELOC_RAW, 12, file.begin() + DATA_RAW + 0x100);
    directory(file, 5, DATA_RVA + 0x100, 12);
    constexpr std::uint64_t base = 0x7FF600000000ULL;
    EXPECT_EQ(compare(file, mapImage(file, base), base).verdict, Verdict::Unreadable);
}

TEST(PeImageMatchTest, ASectionPastTheImageIsUnreadable)
{
    auto file = makeFile();
    put32(file, SECTION_TABLE + 12, 0xFFFFF000U); // .text's VirtualAddress
    const auto result = compare(file, mapImage(makeFile(), PREFERRED_BASE), PREFERRED_BASE);
    EXPECT_EQ(result.verdict, Verdict::Unreadable);
    EXPECT_EQ(result.why, "a section runs past the end of its image or its file");
}

TEST(PeImageMatchTest, ALowAlignmentImageIsUnreadable)
{
    // Mapped executable throughout, so data it writes could run.
    auto file = makeFile();
    put32(file, OPTIONAL + 32, 0x200);
    EXPECT_EQ(compare(file, mapImage(file, PREFERRED_BASE), PREFERRED_BASE).verdict, Verdict::Unreadable);
}

TEST(PeImageMatchTest, AMismatchInAnImageWindowsMayPatchIsUnreadableNotChanged)
{
    // A hot-patchable image: its load configuration (in read-only data) has a HotPatchTableOffset.
    constexpr std::uint32_t CONFIG_RVA = RDATA_RVA + 0x100;
    constexpr std::uint32_t CONFIG_SIZE = 0xF8;
    auto file = makeFile();
    std::fill_n(file.begin() + static_cast<std::ptrdiff_t>(rawOf(CONFIG_RVA)), CONFIG_SIZE, std::byte{0});
    put32(file, rawOf(CONFIG_RVA), CONFIG_SIZE);
    put32(file, rawOf(CONFIG_RVA) + 0xF0, 0x10); // HotPatchTableOffset
    directory(file, 10, CONFIG_RVA, CONFIG_SIZE);
    const auto image = mapImage(file, PREFERRED_BASE);
    const auto same = compare(file, image, PREFERRED_BASE);
    EXPECT_EQ(same.verdict, Verdict::Matches) << same.why;
    file[TEXT_RAW + 0x80] ^= std::byte{0xFF};
    const auto patched = compare(file, image, PREFERRED_BASE);
    EXPECT_EQ(patched.verdict, Verdict::Unreadable);
    EXPECT_NE(patched.why.find("hot patches"), std::string::npos) << patched.why;
}

TEST(PeImageMatchTest, AnImportTableWithNoEndIsUnreadable)
{
    // A name table with no zero entry before its section ends.
    auto file = makeFile();
    for (std::uint32_t at = NAMES_RVA; at + 8 <= RDATA_RVA + SECTION_SIZE; at += 8)
    {
        put64(file, rawOf(at), 0x1111);
    }
    EXPECT_EQ(compare(file, mapImage(file, PREFERRED_BASE), PREFERRED_BASE).verdict, Verdict::Unreadable);
}

// The second review of #4022.

TEST(PeImageMatchTest, AFilledSlotThatPointsBackIntoTheImageIsUnreadable)
{
    // A thunk slot is skipped, but what it holds isn't: resolved, it points out of the image to a DLL. Back into the
    // image it can't be confirmed (unreadable, not a mismatch: a program may hook its own imports).
    const auto file = makeFile();
    auto image = mapImage(file, PREFERRED_BASE);
    EXPECT_EQ(compare(file, image, PREFERRED_BASE).verdict, Verdict::Matches) << "0xEE... is outside the image";
    put64(image, IAT_RVA + 8, PREFERRED_BASE + TEXT_RVA + 0x40); // into its own code
    const auto result = compare(file, image, PREFERRED_BASE);
    EXPECT_EQ(result.verdict, Verdict::Unreadable);
    EXPECT_NE(result.why.find("slot"), std::string::npos) << result.why;
}

TEST(PeImageMatchTest, AnUnresolvedSlotStillHoldingItsFilesValueMatches)
{
    // A delay import's slot, not resolved yet, still holds what the file says (here an address in the image).
    auto file = makeFile();
    put64(file, rawOf(IAT_RVA), PREFERRED_BASE + TEXT_RVA + 0x40);
    auto image = mapImage(file, PREFERRED_BASE);
    put64(image, IAT_RVA, PREFERRED_BASE + TEXT_RVA + 0x40);
    const auto result = compare(file, image, PREFERRED_BASE);
    EXPECT_EQ(result.verdict, Verdict::Matches) << result.why;
}

TEST(PeImageMatchTest, ASlotInTheCodeIsUnreadable)
{
    // Thunk slots aimed into .text would skip code that runs.
    auto file = makeFile();
    put32(file, rawOf(IMPORTS_RVA) + 16, TEXT_RVA + 0x100); // FirstThunk
    const auto result = compare(file, mapImage(file, PREFERRED_BASE), PREFERRED_BASE);
    EXPECT_EQ(result.verdict, Verdict::Unreadable);
    EXPECT_NE(result.why.find("code"), std::string::npos) << result.why;
}

TEST(PeImageMatchTest, ImportTablesInAWritableSectionAreFine)
{
    // MinGW, Go and Delphi put the whole import table in a writable .idata: tables and slots alike aren't compared.
    auto file = makeFile();
    put32(file, SECTION_TABLE + 40 + 36, 0xC0000040U); // .rdata made writable
    const auto result = compare(file, mapImage(file, PREFERRED_BASE), PREFERRED_BASE);
    EXPECT_EQ(result.verdict, Verdict::Matches) << result.why;
}

TEST(PeImageMatchTest, TheSameLoadConfigSlotNamedTwiceIsOneSlot)
{
    // /OPT:ICF can fold identical read-only pointers: the CFG check and the XFG check pointer at one address.
    constexpr std::uint32_t CONFIG_RVA = RDATA_RVA + 0x100;
    constexpr std::uint32_t CONFIG_SIZE = 0xF8;
    constexpr std::uint32_t SLOT_RVA = RDATA_RVA + 0x1F8;
    auto file = makeFile();
    std::fill_n(file.begin() + static_cast<std::ptrdiff_t>(rawOf(CONFIG_RVA)), CONFIG_SIZE + 8, std::byte{0});
    put32(file, rawOf(CONFIG_RVA), CONFIG_SIZE);
    put64(file, rawOf(CONFIG_RVA) + 0x70, PREFERRED_BASE + SLOT_RVA); // GuardCFCheckFunctionPointer
    put64(file, rawOf(CONFIG_RVA) + 0xE8, PREFERRED_BASE + SLOT_RVA); // GuardRFVerifyStackPointerFunctionPointer
    directory(file, 10, CONFIG_RVA, CONFIG_SIZE);
    auto image = mapImage(file, PREFERRED_BASE);
    put64(image, SLOT_RVA, 0x7FFE00001000ULL); // the loader's: ntdll's check routine
    const auto result = compare(file, image, PREFERRED_BASE);
    EXPECT_EQ(result.verdict, Verdict::Matches) << result.why;
}

TEST(PeImageMatchTest, ALoadConfigPointerOutsideNtdllIsUnreadable)
{
    // With CFG on, the loader points the CFG check pointer into ntdll; anywhere else (a launcher turned CFG off and left
    // a chosen address) can't be confirmed, where the caller says where ntdll is.
    constexpr std::uint32_t CONFIG_RVA = RDATA_RVA + 0x100;
    constexpr std::uint32_t CONFIG_SIZE = 0xF8;
    constexpr std::uint32_t SLOT_RVA = RDATA_RVA + 0x1F8;
    constexpr Platform::PeImage::AddressSpan NTDLL{.begin = 0x7FFE00000000ULL, .end = 0x7FFE00200000ULL};
    auto file = makeFile();
    std::fill_n(file.begin() + static_cast<std::ptrdiff_t>(rawOf(CONFIG_RVA)), CONFIG_SIZE + 8, std::byte{0});
    put32(file, rawOf(CONFIG_RVA), CONFIG_SIZE);
    put64(file, rawOf(CONFIG_RVA) + 0x70, PREFERRED_BASE + SLOT_RVA); // GuardCFCheckFunctionPointer
    directory(file, 10, CONFIG_RVA, CONFIG_SIZE);
    auto image = mapImage(file, PREFERRED_BASE);
    put64(image, SLOT_RVA, NTDLL.begin + 0x1000);
    EXPECT_EQ(compareMappedImage(reader(file), file.size(), reader(image), PREFERRED_BASE, NTDLL).verdict, Verdict::Matches);
    put64(image, SLOT_RVA, 0x7FFB12340000ULL); // kernel32, say
    EXPECT_EQ(compareMappedImage(reader(file), file.size(), reader(image), PREFERRED_BASE, NTDLL).verdict, Verdict::Unreadable);
    put64(image, SLOT_RVA, get64(file, rawOf(SLOT_RVA))); // CFG off: the file's own value
    EXPECT_EQ(compareMappedImage(reader(file), file.size(), reader(image), PREFERRED_BASE, NTDLL).verdict, Verdict::Matches);
}

// #4917's CI run on real Windows: ordinary processes read as unconfirmed, and an overwritten file as unconfirmed, not
// changed.

TEST(PeImageMatchTest, TheSecurityCookieAndCastGuardsFailureModeAreValuesNotPointers)
{
    // The loader writes a random cookie: it points nowhere, so it must not be held to "points into ntdll".
    constexpr std::uint32_t CONFIG_RVA = RDATA_RVA + 0xA0;
    constexpr std::uint32_t CONFIG_SIZE = 0x140;
    constexpr std::uint32_t COOKIE_RVA = RDATA_RVA + 0x1E8;
    constexpr std::uint32_t FAILURE_MODE_RVA = RDATA_RVA + 0x1F0;
    constexpr Platform::PeImage::AddressSpan NTDLL{.begin = 0x7FFE00000000ULL, .end = 0x7FFE00200000ULL};
    auto file = makeFile();
    std::fill_n(file.begin() + static_cast<std::ptrdiff_t>(rawOf(CONFIG_RVA)), CONFIG_SIZE + 0x18, std::byte{0});
    put32(file, rawOf(CONFIG_RVA), CONFIG_SIZE);
    put64(file, rawOf(CONFIG_RVA) + 0x58, PREFERRED_BASE + COOKIE_RVA);        // SecurityCookie
    put64(file, rawOf(CONFIG_RVA) + 0x130, PREFERRED_BASE + FAILURE_MODE_RVA); // CastGuardOsDeterminedFailureMode
    put64(file, rawOf(COOKIE_RVA), 0x00002B992DDFA232ULL);                     // the compiler's default cookie
    directory(file, 10, CONFIG_RVA, CONFIG_SIZE);
    auto image = mapImage(file, PREFERRED_BASE);
    put64(image, COOKIE_RVA, 0x4D1C8A07B6E3ULL); // the loader's random one
    put64(image, FAILURE_MODE_RVA, 2);
    const auto result = compareMappedImage(reader(file), file.size(), reader(image), PREFERRED_BASE, NTDLL);
    EXPECT_EQ(result.verdict, Verdict::Matches) << result.why;
}

TEST(PeImageMatchTest, AnImportTableOverwrittenInTheFileDiffers)
{
    // Herpaderping that overwrites everything past the headers leaves the file's import tables unfollowable: that the
    // file changed is what matters, not only that it couldn't be confirmed.
    const auto original = makeFile();
    const auto image = mapImage(original, PREFERRED_BASE);
    auto file = original;
    put32(file, rawOf(IMPORTS_RVA), 0xCCCCCCCCU); // OriginalFirstThunk, out of every section
    const auto result = compare(file, image, PREFERRED_BASE);
    EXPECT_EQ(result.verdict, Verdict::Differs) << result.why;
    EXPECT_NE(result.why.find("import"), std::string::npos) << result.why;
}

// #4917's ARM64 run: an image whose dynamic value relocations say Windows may patch it skips just those bytes.

// #5042: measured on Windows 11 ARM64, a native process has none of an ARM64X image's fixups applied and an emulated one
// all of them, so either is compared exactly.
TEST(PeImageMatchTest, AnArm64xImageMatchesAsItsFileOrWithEveryFixupApplied)
{
    const auto file = withEmulatedView();
    for (const std::uint64_t base : {PREFERRED_BASE, RELOCATED_BASE})
    {
        SCOPED_TRACE(base);
        const auto native = compare(file, mapImage(file, base), base);
        EXPECT_EQ(native.verdict, Verdict::Matches) << native.why;
        const auto emulated = compare(file, emulatedImage(file, base), base);
        EXPECT_EQ(emulated.verdict, Verdict::Matches) << emulated.why;
    }
    const auto summary = Platform::PeImage::readDynamicRelocations(reader(file), file.size());
    ASSERT_TRUE(summary.has_value()) << summary.error();
    ASSERT_EQ(summary->fixupsBySymbol.size(), 1U);
    EXPECT_EQ(summary->fixupsBySymbol[0], (std::pair<std::uint64_t, std::size_t>{SYMBOL_ARM64X, 7}));
    EXPECT_EQ(summary->skippedBytes, 0U);
}

TEST(PeImageMatchTest, AnArm64xFixupsBytesHoldingAnythingElseDiffer)
{
    const auto file = withEmulatedView();
    const auto native = mapImage(file, PREFERRED_BASE);
    const auto emulated = emulatedImage(file, PREFERRED_BASE);
    struct Place
    {
        std::uint32_t rva;
        std::uint32_t width;
    };
    for (const Place& at : {
             Place{.rva = OPTIONAL + 16, .width = 4},
             Place{.rva = LOAD_CONFIG_DIRECTORY, .width = 8},
             Place{.rva = TEXT_RVA + 0x40, .width = 4},
             Place{.rva = TEXT_RVA + 0x60, .width = 4},
             Place{.rva = TEXT_RVA + 0x100, .width = 8},
         })
    {
        SCOPED_TRACE(at.rva);
        for (const auto& [view, other] : {std::pair{&native, &emulated}, std::pair{&emulated, &native}})
        {
            auto third = *view;
            third[at.rva] ^= std::byte{0x55};
            EXPECT_EQ(compare(file, third, PREFERRED_BASE).verdict, Verdict::Differs) << "a third value";
            auto mixed = *view;
            std::copy_n(other->begin() + at.rva, at.width, mixed.begin() + at.rva);
            EXPECT_EQ(compare(file, mixed, PREFERRED_BASE).verdict, Verdict::Differs) << "the other view's value";
        }
    }
    auto otherMachine = native;
    put16(otherMachine, NT + 4, 0x014C);
    EXPECT_EQ(compare(file, otherMachine, PREFERRED_BASE).verdict, Verdict::Differs);
}

// The loader fills what the emulated view's own load configuration names, not the file's.
TEST(PeImageMatchTest, AnEmulatedArm64xImageHasItsOwnLoadConfiguration)
{
    const auto file = withEmulatedView();
    constexpr std::uint64_t ROUTINE = 0x7FFA12345678ULL; // in another module
    auto emulated = emulatedImage(file, PREFERRED_BASE);
    put64(emulated, EC_GUARD_SLOT, ROUTINE);
    const auto filled = compare(file, emulated, PREFERRED_BASE);
    EXPECT_EQ(filled.verdict, Verdict::Matches) << filled.why;
    auto native = mapImage(file, PREFERRED_BASE);
    put64(native, EC_GUARD_SLOT, ROUTINE);
    EXPECT_EQ(compare(file, native, PREFERRED_BASE).verdict, Verdict::Differs);
}

// Once it runs, an emulated process also has the slots its ARM64X metadata names filled, with addresses in other modules.
TEST(PeImageMatchTest, TheSlotsAnEmulatedImagesMetadataNamesAreFilledByTheLoader)
{
    constexpr std::uint64_t ROUTINE = 0x7FFA12345678ULL; // in another module
    const auto file = withEcMetadata();
    const auto before = emulatedImage(file, PREFERRED_BASE);
    const auto suspended = compare(file, before, PREFERRED_BASE);
    EXPECT_EQ(suspended.verdict, Verdict::Matches) << suspended.why;

    std::vector<std::uint32_t> slots = {EC_AUXILIARY_IAT_RVA, EC_AUXILIARY_IAT_RVA + 8};
    const auto native = mapImage(file, PREFERRED_BASE);
    auto running = before;
    for (const auto& [field, slot] : EC_ROUTINES)
    {
        slots.push_back(slot);
    }
    for (const std::uint32_t slot : slots)
    {
        SCOPED_TRACE(slot);
        put64(running, slot, ROUTINE);
        auto redirected = before;
        put64(redirected, slot, PREFERRED_BASE + TEXT_RVA + 0x90);
        const auto own = compare(file, redirected, PREFERRED_BASE);
        EXPECT_EQ(own.verdict, Verdict::Unreadable) << "back into its own code";
        EXPECT_TRUE(own.why.contains("a slot its loader fills was redirected")) << own.why;
        auto filledNative = native;
        put64(filledNative, slot, ROUTINE);
        EXPECT_NE(compare(file, filledNative, PREFERRED_BASE).verdict, Verdict::Matches) << "a native one has none filled";
    }
    const auto filled = compare(file, running, PREFERRED_BASE);
    EXPECT_EQ(filled.verdict, Verdict::Matches) << filled.why;
    running[EC_AUXILIARY_IAT_RVA + 16] ^= std::byte{1}; // the zero after its slots, which the loader leaves
    EXPECT_NE(compare(file, running, PREFERRED_BASE).verdict, Verdict::Matches);

    // An import slot outside the import address table has no place in the auxiliary one.
    auto elsewhere = file;
    directory(elsewhere, 12, RDATA_RVA + 0x1E0, 16);
    auto auxiliaryFilled = emulatedImage(elsewhere, PREFERRED_BASE);
    EXPECT_EQ(compare(elsewhere, auxiliaryFilled, PREFERRED_BASE).verdict, Verdict::Matches);
    put64(auxiliaryFilled, EC_AUXILIARY_IAT_RVA, ROUTINE);
    EXPECT_NE(compare(elsewhere, auxiliaryFilled, PREFERRED_BASE).verdict, Verdict::Matches);
}

TEST(PeImageMatchTest, ArmMetadataThatCantBeFollowedIsUnreadable)
{
    const auto why = [](const Bytes& file)
    {
        const auto result = compare(file, emulatedImage(file, PREFERRED_BASE), PREFERRED_BASE);
        EXPECT_EQ(result.verdict, Verdict::Unreadable);
        return result.why;
    };
    EXPECT_EQ(why(withEcMetadata(1)), "its ARM64X metadata has an unknown version (1)");
    EXPECT_EQ(why(withEcMetadata(3)), "its ARM64X metadata has an unknown version (3)");

    auto file = withEcMetadata();
    put64(file, rawOf(EC_CONFIG_RVA) + 0xC8, PREFERRED_BASE + IMAGE_SIZE - 8);
    EXPECT_EQ(why(file), "its ARM64X metadata is outside its image");

    file = withEcMetadata();
    put32(file, rawOf(EC_METADATA_RVA) + 20, IMAGE_SIZE - 4);
    EXPECT_EQ(why(file), "its ARM64X metadata points outside its image");

    file = withEcMetadata();
    put32(file, rawOf(EC_METADATA_RVA) + 20, TEXT_RVA + 0x80);
    EXPECT_EQ(why(file), "a slot its loader writes lies in its code");

    file = withEcMetadata();
    put32(file, rawOf(EC_METADATA_RVA) + 44, IMAGE_SIZE - 8);
    EXPECT_EQ(why(file), "its ARM64X metadata points outside its image") << "the auxiliary table";

    // Where the process may change the metadata, what it names could be anything.
    file = withEcMetadata();
    put64(file, rawOf(EC_CONFIG_RVA) + 0xC8, PREFERRED_BASE + DATA_RVA);
    std::copy_n(file.begin() + static_cast<std::ptrdiff_t>(rawOf(EC_METADATA_RVA)), 76, file.begin() + DATA_RAW);
    EXPECT_FALSE(why(file).empty());
}

// What else Windows may patch is still skipped in the emulated view.
TEST(PeImageMatchTest, AnEmulatedArm64xImagesOtherPatchesAreSkipped)
{
    const auto fixups = entryV1(SYMBOL_ARM64X, relocBlock(0, valueFixup(NT + 4, MACHINE_ARM64, 2)));
    const auto file =
        withTable(makeFile(), tableOf(1, concat({fixups, entryV1(SYMBOL_IMPORT_CONTROL, relocBlock(TEXT_RVA, dwords({0x100})))})));
    auto image = mapImage(file, PREFERRED_BASE);
    put16(image, NT + 4, MACHINE_ARM64);
    std::fill_n(image.begin() + TEXT_RVA + 0x100, 12, std::byte{0xE8});
    const auto result = compare(file, image, PREFERRED_BASE);
    EXPECT_EQ(result.verdict, Verdict::Matches) << result.why;
    image[TEXT_RVA + 0x10C] ^= std::byte{0xFF};
    EXPECT_EQ(compare(file, image, PREFERRED_BASE).verdict, Verdict::Differs);
}

TEST(PeImageMatchTest, AnEmulatedViewThatCantBeWorkedOutIsUnreadable)
{
    struct Case
    {
        Case(const char* testName, Bytes testFile, std::string reason) : name(testName), file(std::move(testFile)), why(std::move(reason))
        {}
        const char* name;
        Bytes file;
        std::string why;
    };
    const auto withFixupsAt = [](std::uint32_t page, const Bytes& records)
    {
        return withTable(
            makeFile(),
            tableOf(1, entryV1(SYMBOL_ARM64X, concat({relocBlock(0, valueFixup(NT + 4, MACHINE_ARM64, 2)), relocBlock(page, records)}))));
    };
    const std::string steers = "an ARM64X fixup changes a header field that places its sections";
    const std::string places = "an ARM64X fixup changes what says where they are";
    auto shared = withEmulatedView();
    put32(shared, SECTION_TABLE + (2 * 40) + 20, TEXT_RAW); // .data reads .text's bytes
    const std::vector<Case> cases = {
        {"NumberOfSections", withEmulatedView(words({0xC100}), valueFixup(NT + 6, 3, 2)), steers},
        {"across the end of the headers", withEmulatedView(words({0xC100}), valueFixup(HEADERS - 2, 1, 4)), steers},
        {"overlapping", withEmulatedView(concat({valueFixup(0x40, 1, 4), valueFixup(0x42, 2, 4)})), "its ARM64X fixups overlap"},
        {"the table", withFixupsAt(RELOC_RVA, valueFixup(DVRT_RVA - RELOC_RVA, 1, 4)), places},
        {"what places the table", withFixupsAt(RDATA_RVA, valueFixup(DVRT_CONFIG_RVA - RDATA_RVA + 0xE0, 1, 4)), places},
        {"past a section's data", withFixupsAt(TEXT_RVA, valueFixup(SECTION_SIZE, 1, 4)), "an ARM64X fixup lies past a section's data"},
        {"shared data", shared, "its file's sections share data"},
    };
    for (const Case& test : cases)
    {
        SCOPED_TRACE(test.name);
        auto image = mapImage(test.file, PREFERRED_BASE);
        put16(image, NT + 4, MACHINE_ARM64);
        const auto result = compare(test.file, image, PREFERRED_BASE);
        EXPECT_EQ(result.verdict, Verdict::Unreadable);
        EXPECT_EQ(result.why, "it runs as emulated x64, and " + test.why);
    }
    // A fixup in data the process may write, past what the file holds, is nothing this compares.
    const auto beyond = withFixupsAt(DATA_RVA, valueFixup(SECTION_SIZE, 1, 4));
    auto image = mapImage(beyond, PREFERRED_BASE);
    put16(image, NT + 4, MACHINE_ARM64);
    const auto result = compare(beyond, image, PREFERRED_BASE);
    EXPECT_EQ(result.verdict, Verdict::Matches) << result.why;
}

// Whether Windows relocates a value before or after it applies a fixup there isn't known.
TEST(PeImageMatchTest, AnArm64xFixupOfARelocatedValueIsUnreadableWhereItIsRelocated)
{
    const auto file = withEmulatedView(valueFixup(FIXUP_RVA - TEXT_RVA, 0x40005678, 4));
    auto mapped = file;
    put16(mapped, NT + 4, MACHINE_ARM64);
    put32(mapped, OPTIONAL + 16, EC_ENTRY_POINT);
    directory(mapped, 10, EC_CONFIG_RVA, EC_CONFIG_SIZE);
    put32(mapped, rawOf(FIXUP_RVA), 0x40005678);
    const auto inPlace = compare(file, mapImage(mapped, PREFERRED_BASE), PREFERRED_BASE);
    EXPECT_EQ(inPlace.verdict, Verdict::Matches) << inPlace.why;
    const auto moved = compare(file, mapImage(mapped, RELOCATED_BASE), RELOCATED_BASE);
    EXPECT_EQ(moved.verdict, Verdict::Unreadable);
    EXPECT_EQ(moved.why, "it runs as emulated x64, and an ARM64X fixup changes a relocated value");
    const auto native = compare(file, mapImage(file, RELOCATED_BASE), RELOCATED_BASE);
    EXPECT_EQ(native.verdict, Verdict::Matches) << native.why;
}

// With a table this can't read, another machine may be the emulated view's: not known, so not a change.
TEST(PeImageMatchTest, AnotherMachineWithATableThatCantBeReadIsUnreadable)
{
    const auto file = withTable(makeFile(), tableOf(1, entryV1(SYMBOL_RF_PROLOGUE, relocBlock(0, words({0x0040, 0})))));
    auto image = mapImage(file, PREFERRED_BASE);
    put16(image, NT + 4, MACHINE_ARM64);
    const auto result = compare(file, image, PREFERRED_BASE);
    EXPECT_EQ(result.verdict, Verdict::Unreadable);
    EXPECT_EQ(result.why, "it may run as emulated x64, and it has a dynamic relocation of a kind this can't size (1)");
}

// The file's own load configuration places the fixups, though an emulated process has another one.
TEST(PeImageMatchTest, APseudoRelocationCantHideWhatPlacesAnEmulatedImagesFixups)
{
    constexpr std::uint32_t NAME_RVA = RDATA_RVA + 0x90;
    constexpr std::uint32_t LIST_RVA = RDATA_RVA + 0x1E8;
    constexpr std::uint32_t SLOT_RVA = IAT_RVA + 8;
    constexpr std::uint32_t PLACE_RVA = DVRT_CONFIG_RVA + 0xE0;
    auto file = withEmulatedView();
    put64(file, rawOf(EC_CONFIG_RVA) + 0x70, 0); // the list lies where its slot would
    put32(file, rawOf(IMPORTS_RVA) + 12, NAME_RVA);
    const std::string_view module = "msys-2.0.dll";
    for (std::size_t i = 0; i <= module.size(); ++i)
    {
        file[rawOf(NAME_RVA) + i] = i < module.size() ? static_cast<std::byte>(module[i]) : std::byte{0};
    }
    std::ranges::copy(dwords({0, 0, 1, SLOT_RVA, PLACE_RVA, 16}), file.begin() + static_cast<std::ptrdiff_t>(rawOf(LIST_RVA)));
    auto image = emulatedImage(file, PREFERRED_BASE);
    image[PLACE_RVA] ^= std::byte{0xFF};
    const auto result = compare(file, image, PREFERRED_BASE);
    EXPECT_EQ(result.verdict, Verdict::Unreadable);
    EXPECT_NE(result.why.find("pseudo-relocation"), std::string::npos) << result.why;
}

// A delta's sign and scale (bits 14 and 15 of its record), and an 8-byte value.
TEST(PeImageMatchTest, EveryKindOfArm64xFixupIsAppliedAsWindowsDoes)
{
    const auto file = withEmulatedView(words({0x6040, 0x0003, 0xA060, 0x0002, 0xE070, 0x0001, 0xD100, 0x2211, 0x4433, 0x6655, 0x8877}));
    auto expected = file;
    const auto shift = [&expected](std::uint32_t at, std::uint32_t by)
    {
        put32(expected, TEXT_RAW + at, static_cast<std::uint32_t>(get64(expected, TEXT_RAW + at)) + by);
    };
    shift(0x40, 0U - 12U);
    shift(0x60, 16U);
    shift(0x70, 0U - 8U);
    put64(expected, TEXT_RAW + 0x100, 0x8877665544332211ULL);
    put16(expected, NT + 4, MACHINE_ARM64);
    put32(expected, OPTIONAL + 16, EC_ENTRY_POINT);
    directory(expected, 10, EC_CONFIG_RVA, EC_CONFIG_SIZE);
    const auto result = compare(file, mapImage(expected, PREFERRED_BASE), PREFERRED_BASE);
    EXPECT_EQ(result.verdict, Verdict::Matches) << result.why;
}

TEST(PeImageMatchTest, CodeOutsideEveryDynamicFixupIsStillCompared)
{
    // Changed, not unreadable: the table was read, so a mismatch outside it is evidence.
    auto file = withArm64xFixups();
    auto image = mapImage(file, PREFERRED_BASE);
    image[TEXT_RVA + 0x44] ^= std::byte{0xFF}; // just past the value fixup
    const auto patchedPastIt = compare(file, image, PREFERRED_BASE);
    EXPECT_EQ(patchedPastIt.verdict, Verdict::Differs) << patchedPastIt.why;
    EXPECT_NE(patchedPastIt.why.find("0x1044"), std::string::npos) << patchedPastIt.why;

    image = mapImage(file, PREFERRED_BASE);
    file[TEXT_RAW + 0x80] ^= std::byte{0xFF}; // Herpaderping
    EXPECT_EQ(compare(file, image, PREFERRED_BASE).verdict, Verdict::Differs);
}

TEST(PeImageMatchTest, X64ImportControlSkipsTheCallAndItsPadding)
{
    // IMAGE_IMPORT_CONTROL_TRANSFER_DYNAMIC_RELOCATION at .text + 0x100: 12 bytes, the call and the nop after it.
    const auto file = withDynamicRelocations(makeFile(), SYMBOL_IMPORT_CONTROL, {0x0100, 0x0000});
    auto image = mapImage(file, PREFERRED_BASE);
    std::fill_n(image.begin() + TEXT_RVA + 0x100, 12, std::byte{0xE8});
    const auto inside = compare(file, image, PREFERRED_BASE);
    EXPECT_EQ(inside.verdict, Verdict::Matches) << inside.why;
    image[TEXT_RVA + 0x10C] ^= std::byte{0xFF};
    EXPECT_EQ(compare(file, image, PREFERRED_BASE).verdict, Verdict::Differs);
}

// #5041: Windows maps a section's last page whole, so code can run past its VirtualSize: the file's bytes there, and
// zeros past its raw data.
TEST(PeImageMatchTest, TheRestOfASectionsLastPageIsCompared)
{
    for (const auto& [index, rva, flags] : {std::tuple{0U, TEXT_RVA, TEXT_FLAGS}, std::tuple{1U, RDATA_RVA, RDATA_FLAGS}})
    {
        SCOPED_TRACE(index);
        const Bytes file = withSection(makeFile(), index, SECTION_SIZE - 0x20, flags);
        const Bytes image = mapImage(file, RELOCATED_BASE);
        const auto same = compare(file, image, RELOCATED_BASE);
        EXPECT_EQ(same.verdict, Verdict::Matches) << same.why;

        for (const std::uint32_t at : {SECTION_SIZE - 0x20, SECTION_SIZE - 1, SECTION_SIZE, 0xFFFU})
        {
            SCOPED_TRACE(at);
            Bytes changed = image;
            changed[rva + at] ^= std::byte{0xFF};
            EXPECT_EQ(compare(file, changed, RELOCATED_BASE).verdict, Verdict::Differs);
        }
    }
}

// A program may use the zeros after the raw data of a section it can write, but not the file's bytes before them.
TEST(PeImageMatchTest, TheZerosAfterAWritableCodeSectionsDataAreNotCompared)
{
    constexpr std::uint32_t WRITABLE = 0x80000000U;
    const Bytes file = withSection(makeFile(), 0, SECTION_SIZE - 0x20, TEXT_FLAGS | WRITABLE);
    Bytes image = mapImage(file, PREFERRED_BASE);
    image[TEXT_RVA + SECTION_SIZE] = std::byte{0xCC};
    const auto used = compare(file, image, PREFERRED_BASE);
    EXPECT_EQ(used.verdict, Verdict::Matches) << used.why;
    image[TEXT_RVA + SECTION_SIZE - 1] ^= std::byte{0xFF};
    EXPECT_EQ(compare(file, image, PREFERRED_BASE).verdict, Verdict::Differs);
}

// Windows maps the file's bytes on to the next FileAlignment boundary, past SizeOfRawData.
TEST(PeImageMatchTest, TheFilesBytesUpToItsAlignmentAreCompared)
{
    constexpr std::uint32_t WRITABLE = 0x80000000U;
    struct Case
    {
        std::uint32_t alignment;
        std::uint32_t rawSize;
        std::uint32_t past; ///< Offset in .text of a byte past its raw data that Windows takes from the file
    };
    for (const Case& test :
         {Case{.alignment = 0x200, .rawSize = 0x1F0, .past = 0x1F8}, Case{.alignment = 0x1000, .rawSize = 0x200, .past = 0x300}})
    {
        for (const std::uint32_t flags : {TEXT_FLAGS, TEXT_FLAGS | WRITABLE})
        {
            SCOPED_TRACE(test.alignment);
            SCOPED_TRACE(flags);
            Bytes file = withSection(makeFile(), 0, SECTION_SIZE, flags);
            put32(file, OPTIONAL + 36, test.alignment);
            put32(file, SECTION_TABLE + 16, test.rawSize);
            Bytes image = mapImage(file, PREFERRED_BASE);
            if (test.alignment > SECTION_SIZE)
            {
                for (const auto& [rva, raw] :
                     {std::pair{TEXT_RVA, TEXT_RAW}, {RDATA_RVA, RDATA_RAW}, {DATA_RVA, DATA_RAW}, {RELOC_RVA, RELOC_RAW}})
                {
                    std::copy(file.begin() + raw + SECTION_SIZE, file.end(), image.begin() + rva + SECTION_SIZE);
                }
            }
            const auto same = compare(file, image, PREFERRED_BASE);
            EXPECT_EQ(same.verdict, Verdict::Matches) << same.why;
            image[TEXT_RVA + test.past] ^= std::byte{0xFF};
            EXPECT_EQ(compare(file, image, PREFERRED_BASE).verdict, Verdict::Differs);
        }
    }
}

// A slot past a section's data isn't checked for where it points, so it can't be skipped there.
TEST(PeImageMatchTest, ALoaderSlotPastItsSectionsDataIsUnreadable)
{
    Bytes file = makeFile();
    put32(file, rawOf(IMPORTS_RVA) + 16, RDATA_RVA + SECTION_SIZE); // FirstThunk
    const auto result = compare(file, mapImage(file, PREFERRED_BASE), PREFERRED_BASE);
    EXPECT_EQ(result.verdict, Verdict::Unreadable);
    EXPECT_EQ(result.why, "a slot its loader writes lies past its section's data");
}

// No one section holds such a slot, so what it holds wouldn't be checked, though its bytes would be skipped.
TEST(PeImageMatchTest, ALoaderSlotAcrossASectionsStartIsUnreadable)
{
    auto file = withLoadConfig(makeFile(), 0xF8);
    put64(file, rawOf(DVRT_CONFIG_RVA) + 0x70, PREFERRED_BASE + RELOC_RVA - 4);
    const auto result = compare(file, mapImage(file, PREFERRED_BASE), PREFERRED_BASE);
    EXPECT_EQ(result.verdict, Verdict::Unreadable);
    EXPECT_EQ(result.why, "a slot its loader writes starts before its section");
}

// The import address table's directory places an emulated image's auxiliary slots, so a patch over it is dropped.
TEST(PeImageMatchTest, APatchOverTheImportAddressTablesDirectoryCantHideAChange)
{
    constexpr std::uint32_t IAT_DIRECTORY = OPTIONAL + 112 + (12 * 8);
    const auto file = withTable(makeFile(), tableOf(1, entryV1(SYMBOL_IMPORT_CONTROL, relocBlock(0, dwords({IAT_DIRECTORY})))));
    auto image = mapImage(file, PREFERRED_BASE);
    const auto same = compare(file, image, PREFERRED_BASE);
    EXPECT_EQ(same.verdict, Verdict::Matches) << same.why;
    put32(image, IAT_DIRECTORY + 4, 0x1000);
    EXPECT_EQ(compare(file, image, PREFERRED_BASE).verdict, Verdict::Differs);
}

TEST(PeImageMatchTest, ASectionThatDoesntStartOnAPageIsUnreadable)
{
    Bytes file = makeFile();
    put32(file, SECTION_TABLE + (3 * 40) + 12, RELOC_RVA + 0x10);
    const auto result = compare(file, mapImage(file, PREFERRED_BASE), PREFERRED_BASE);
    EXPECT_EQ(result.verdict, Verdict::Unreadable);
    EXPECT_NE(result.why.find("a section doesn't start on a page"), std::string::npos) << result.why;
}

// #4927: dllhost.exe and WWAHost.exe on ARM64. A patch over a header field this reads is dropped, and the rest still hold.
TEST(PeImageMatchTest, APatchOverASteeringFieldLeavesTheOtherPatchesSkipped)
{
    const std::string overDirectory = std::format(
        "a dynamic relocation patches what says what is compared, at RVA 0x{:X} (optional header + 0xC0)", LOAD_CONFIG_DIRECTORY);
    const auto file = withTable(makeFile(),
                                tableOf(1,
                                        concat({
                                            entryV1(SYMBOL_SWITCHTABLE, relocBlock(0, words({LOAD_CONFIG_DIRECTORY, 0}))),
                                            entryV1(SYMBOL_IMPORT_CONTROL, relocBlock(TEXT_RVA, dwords({0x100}))),
                                        })));
    const auto summary = Platform::PeImage::readDynamicRelocations(reader(file), file.size());
    ASSERT_TRUE(summary.has_value()) << summary.error();
    EXPECT_EQ(summary->skippedBytes, 12U) << "the import call alone";

    auto image = mapImage(file, PREFERRED_BASE);
    std::fill_n(image.begin() + TEXT_RVA + 0x100, 12, std::byte{0xE8});
    const auto patched = compare(file, image, PREFERRED_BASE);
    EXPECT_EQ(patched.verdict, Verdict::Matches) << patched.why;

    // The directory itself isn't skipped.
    auto otherDirectory = image;
    put32(otherDirectory, LOAD_CONFIG_DIRECTORY, 0);
    EXPECT_EQ(compare(file, otherDirectory, PREFERRED_BASE).verdict, Verdict::Differs);

    // Nor is code outside the import call, where a mismatch stays unreadable: the table said more than could be used.
    image[TEXT_RVA + 0x80] ^= std::byte{0xFF};
    const auto changed = compare(file, image, PREFERRED_BASE);
    EXPECT_EQ(changed.verdict, Verdict::Unreadable);
    EXPECT_NE(changed.why.find(overDirectory), std::string::npos) << changed.why;
}

// A patch dropped for lying over what must be compared leaves one that only touches it: neighbouring fixups aren't
// merged until then.
TEST(PeImageMatchTest, ADroppedPatchLeavesTheOneNextToItSkipped)
{
    // The end of the import descriptors, and the 12 bytes after them, which no table holds.
    constexpr std::uint32_t DESCRIPTORS_SIZE = 40;
    const auto imports = withTable(
        makeFile(), tableOf(1, entryV1(SYMBOL_IMPORT_CONTROL, relocBlock(RDATA_RVA, dwords({DESCRIPTORS_SIZE - 12, DESCRIPTORS_SIZE})))));
    auto after = mapImage(imports, PREFERRED_BASE);
    after[RDATA_RVA + DESCRIPTORS_SIZE] ^= std::byte{0xFF};
    const auto kept = compare(imports, after, PREFERRED_BASE);
    EXPECT_EQ(kept.verdict, Verdict::Matches) << kept.why;
    after[RDATA_RVA + DESCRIPTORS_SIZE - 1] ^= std::byte{0xFF};
    EXPECT_NE(compare(imports, after, PREFERRED_BASE).verdict, Verdict::Matches);
}

// A table that patches itself would hide that the file's record isn't the one that runs, and so a change to the code
// the file's record names.
TEST(PeImageMatchTest, APatchOverTheDynamicRelocationTableCantHideAChangedRecord)
{
    constexpr std::uint32_t RECORD_RVA = DVRT_RVA + 28; // the first entry's one record
    const auto build = [](std::uint32_t call)
    {
        return withTable(makeFile(),
                         tableOf(1,
                                 concat({
                                     entryV1(SYMBOL_IMPORT_CONTROL, relocBlock(TEXT_RVA, dwords({call}))),
                                     entryV1(SYMBOL_IMPORT_CONTROL, relocBlock(RELOC_RVA, dwords({RECORD_RVA - RELOC_RVA}))),
                                 })));
    };
    const Bytes running = build(0x100);
    EXPECT_EQ(compare(running, mapImage(running, PREFERRED_BASE), PREFERRED_BASE).verdict, Verdict::Matches);

    Bytes file = build(0x180);
    file[rawOf(TEXT_RVA + 0x180)] ^= std::byte{0xFF};
    const auto result = compare(file, mapImage(running, PREFERRED_BASE), PREFERRED_BASE);
    EXPECT_EQ(result.verdict, Verdict::Unreadable) << result.why;
    EXPECT_NE(result.why.find("a dynamic relocation patches what says what is compared"), std::string::npos) << result.why;
}

// The same for the load configuration's field that places the table: the image holds two, and the file names the other.
TEST(PeImageMatchTest, APatchOverTheFieldThatPlacesTheTableCantHideAnotherTable)
{
    constexpr std::uint32_t PLACE_RVA = DVRT_CONFIG_RVA + 0xE0;
    constexpr std::uint32_t OTHER_TABLE = 0x140; // in .reloc
    const auto table = [](std::uint32_t call)
    {
        return tableOf(1,
                       concat({
                           entryV1(SYMBOL_IMPORT_CONTROL, relocBlock(TEXT_RVA, dwords({call}))),
                           entryV1(SYMBOL_IMPORT_CONTROL, relocBlock(RDATA_RVA, dwords({PLACE_RVA - RDATA_RVA}))),
                       }));
    };
    Bytes running = withTable(makeFile(), table(0x100));
    std::ranges::copy(table(0x180), running.begin() + static_cast<std::ptrdiff_t>(rawOf(RELOC_RVA + OTHER_TABLE)));
    EXPECT_EQ(compare(running, mapImage(running, PREFERRED_BASE), PREFERRED_BASE).verdict, Verdict::Matches);

    Bytes file = running;
    put32(file, rawOf(PLACE_RVA), OTHER_TABLE);
    file[rawOf(TEXT_RVA + 0x180)] ^= std::byte{0xFF};
    const auto result = compare(file, mapImage(running, PREFERRED_BASE), PREFERRED_BASE);
    EXPECT_EQ(result.verdict, Verdict::Unreadable) << result.why;
    EXPECT_NE(result.why.find("a dynamic relocation patches what says what is compared"), std::string::npos) << result.why;
}

TEST(PeImageMatchTest, ADynamicRelocationOfAnUnknownKindIsUnreadableAsBefore)
{
    // Return Flow Guard's prologue fixups (1), and a Symbol nothing defines: what they patch can't be sized.
    for (const std::uint64_t symbol : {1ULL, 0x99ULL})
    {
        const auto file = withDynamicRelocations(makeFile(), symbol, {0x0040, 0x0000});
        auto image = mapImage(file, PREFERRED_BASE);
        EXPECT_EQ(compare(file, image, PREFERRED_BASE).verdict, Verdict::Matches) << "nothing differs";
        image[TEXT_RVA + 0x40] ^= std::byte{0xFF};
        const auto result = compare(file, image, PREFERRED_BASE);
        EXPECT_EQ(result.verdict, Verdict::Unreadable) << symbol;
        EXPECT_NE(result.why.find("Windows may change it (dynamic relocations"), std::string::npos) << result.why;
    }
}

TEST(PeImageMatchTest, ATruncatedDynamicRelocationTableIsUnreadableAsBefore)
{
    const auto whole = withArm64xFixups();
    std::vector<std::vector<std::byte>> damaged(3, whole);
    put32(damaged[0], rawOf(DVRT_RVA) + 4, 12 + 10); // Size: half the block
    put32(damaged[1], rawOf(DVRT_RVA) + 4, 0x1000);  // Size: past .reloc's end
    put32(damaged[2], rawOf(DVRT_RVA) + 24, 0x30);   // SizeOfBlock: past its entry's end
    for (std::size_t i = 0; i < damaged.size(); ++i)
    {
        auto image = mapImage(damaged[i], PREFERRED_BASE);
        put32(image, TEXT_RVA + 0x40, 0xDEADBEEFU);
        const auto result = compare(damaged[i], image, PREFERRED_BASE);
        EXPECT_EQ(result.verdict, Verdict::Unreadable) << i << ": " << result.why;
        EXPECT_NE(result.why.find("dynamic relocations"), std::string::npos) << result.why;
        EXPECT_FALSE(Platform::PeImage::readDynamicRelocations(reader(damaged[i]), damaged[i].size()).has_value()) << i;
    }
}

// #5044: a table of millions of patches would take minutes to check, so one far past any real file's is refused by its
// Size alone, before it is read.
TEST(PeImageMatchTest, AnImplausiblyLargeDynamicRelocationTableIsRefused)
{
    constexpr std::uint32_t LIMIT = 4U * 1024U * 1024U;
    for (const auto& [size, refusedForSize] : {std::pair{LIMIT, false}, std::pair{LIMIT + 1U, true}})
    {
        SCOPED_TRACE(size);
        auto file = withArm64xFixups();
        put32(file, rawOf(DVRT_RVA) + 4, size); // past .reloc's end either way
        const auto summary = Platform::PeImage::readDynamicRelocations(reader(file), file.size());
        ASSERT_FALSE(summary.has_value());
        EXPECT_EQ(summary.error().contains("its dynamic relocation table is implausibly large"), refusedForSize) << summary.error();
    }
}

TEST(PeImageMatchTest, ADynamicRelocationTableInWritableDataIsUnreadable)
{
    auto file = withArm64xFixups();
    std::copy_n(file.begin() + static_cast<std::ptrdiff_t>(rawOf(DVRT_RVA)), 0x40, file.begin() + DATA_RAW + 0x100);
    put32(file, rawOf(DVRT_CONFIG_RVA) + 0xE0, 0x100);
    put16(file, rawOf(DVRT_CONFIG_RVA) + 0xE4, 3); // .data
    auto image = mapImage(file, PREFERRED_BASE);
    put32(image, TEXT_RVA + 0x40, 0xDEADBEEFU);
    EXPECT_EQ(compare(file, image, PREFERRED_BASE).verdict, Verdict::Unreadable);
}

// #4958: the refusals, one test per family, each asserting the verdict and the reason.

TEST(PeImageMatchTest, DamagedHeadersAreRefusedWithTheirReason)
{
    struct Case
    {
        Case(const char* testName, std::function<void(Bytes&)> damageFile, std::string reason)
            : name(testName), damage(std::move(damageFile)), why(std::move(reason))
        {}
        const char* name;
        std::function<void(Bytes&)> damage;
        std::string why;
    };
    const std::string peDamaged = "its file's PE header is damaged";
    const std::vector<Case> cases = {
        {"not MZ", [](Bytes& f) { f[0] = std::byte{'X'}; }, "its file isn't a Windows executable"},
        {"no PE signature", [](Bytes& f) { put32(f, NT, 0); }, peDamaged},
        {"e_lfanew past the headers", [](Bytes& f) { put32(f, 0x3C, 0xFFFFFF00U); }, peDamaged},
        {"unknown optional header", [](Bytes& f) { put16(f, OPTIONAL, 0x1234); }, "its file's optional header is of an unknown kind"},
        {"optional header too small for its directories", [](Bytes& f) { put16(f, NT + 20, 100); }, peDamaged},
        {"section table past the headers", [](Bytes& f) { put16(f, NT + 6, 90); }, peDamaged},
        {
            "SizeOfHeaders past the limit",
            [](Bytes& f) { put32(f, OPTIONAL + 60, 0x100000); },
            "its file's headers have an implausible size",
        },
        {"no image size", [](Bytes& f) { put32(f, OPTIONAL + 56, 0); }, "its file's image size or base is implausible"},
        {"image past the limit", [](Bytes& f) { put32(f, OPTIONAL + 56, 0x80000001U); }, "its file's image size or base is implausible"},
        {
            "base off the allocation granularity",
            [](Bytes& f) { put64(f, OPTIONAL + 24, PREFERRED_BASE + 0x1000); },
            "its file's image size or base is implausible",
        },
        {
            "section alignment below a page",
            [](Bytes& f) { put32(f, OPTIONAL + 32, 0x200); },
            "its image is mapped executable throughout (section alignment below a page), so it can't be compared",
        },
        {
            "section past the image",
            [](Bytes& f) { put32(f, SECTION_TABLE + 12, 0xFFFFF000U); },
            "a section runs past the end of its image or its file",
        },
        {
            "section past the file",
            [](Bytes& f) { put32(f, SECTION_TABLE + 20, 0xFFFFFF00U); },
            "a section runs past the end of its image or its file",
        },
        {"no file alignment", [](Bytes& f) { put32(f, OPTIONAL + 36, 0); }, "its file alignment is implausible"},
        {"odd file alignment", [](Bytes& f) { put32(f, OPTIONAL + 36, 0x300); }, "its file alignment is implausible"},
        {
            "section data within a sector",
            [](Bytes& f) { put32(f, SECTION_TABLE + 20, TEXT_RAW + 0x10); },
            "a section's data doesn't start on a sector of its file",
        },
        {"sections overlap", [](Bytes& f) { put32(f, SECTION_TABLE + 40 + 12, TEXT_RVA + 0x100); }, "its file's sections overlap"},
        {"section over the headers", [](Bytes& f) { put32(f, SECTION_TABLE + 12, 0x100); }, "a section overlaps its file's headers"},
    };
    for (const Case& test : cases)
    {
        SCOPED_TRACE(test.name);
        auto file = makeFile();
        const auto image = mapImage(file, PREFERRED_BASE);
        test.damage(file);
        const auto result = compare(file, image, PREFERRED_BASE);
        EXPECT_EQ(result.verdict, Verdict::Unreadable);
        EXPECT_EQ(result.why, test.why);
    }
}

TEST(PeImageMatchTest, HeadersTheImageCantShowAreUnreadable)
{
    const auto file = makeFile();
    const auto image = mapImage(file, PREFERRED_BASE);
    const ReadAt nothing = [](std::uint64_t, std::span<std::byte>)
    {
        return false;
    };
    const auto inMemory = compareMappedImage(reader(file), file.size(), nothing, PREFERRED_BASE);
    EXPECT_EQ(inMemory.verdict, Verdict::Unreadable);
    EXPECT_EQ(inMemory.why, "its image's headers can't be read in memory");
    const auto inFile = compareMappedImage(nothing, file.size(), reader(image), PREFERRED_BASE);
    EXPECT_EQ(inFile.verdict, Verdict::Unreadable);
    EXPECT_EQ(inFile.why, "its file's headers can't be read");
    EXPECT_EQ(Platform::PeImage::readDynamicRelocations(nothing, file.size()).error(), "its file's headers can't be read");
}

TEST(PeImageMatchTest, AReadThatFailsMidwayIsUnreadableWithItsReason)
{
    struct Case
    {
        Case(const char* testName, ReadFilter inFile, ReadFilter inMemory, std::string reason)
            : name(testName), failsInFile(inFile), failsInMemory(inMemory), why(std::move(reason))
        {}
        const char* name;
        ReadFilter failsInFile;
        ReadFilter failsInMemory;
        std::string why;
    };
    const std::vector<Case> cases = {
        {
            "import descriptor",
            [](std::uint64_t, std::size_t size) { return size == 20; },
            {},
            "its import table can't be read from its file",
        },
        {
            "import name table",
            [](std::uint64_t offset, std::size_t) { return offset == rawOf(NAMES_RVA); },
            {},
            "an import's name table can't be read",
        },
        {"code in the file", [](std::uint64_t offset, std::size_t) { return offset == TEXT_RAW; }, {}, "its file can't be read"},
        {"code in memory", {}, [](std::uint64_t offset, std::size_t) { return offset == TEXT_RVA; }, "its image can't be read in memory"},
        {
            "import table in memory too",
            [](std::uint64_t, std::size_t size) { return size == 20; },
            [](std::uint64_t offset, std::size_t) { return offset == IMPORTS_RVA; },
            "its import table can't be read from its file",
        },
    };
    for (const Case& test : cases)
    {
        SCOPED_TRACE(test.name);
        const auto file = makeFile();
        const auto image = mapImage(file, PREFERRED_BASE);
        const ReadAt inFile = test.failsInFile ? failingReader(file, test.failsInFile) : reader(file);
        const ReadAt inMemory = test.failsInMemory ? failingReader(image, test.failsInMemory) : reader(image);
        const auto result = compareMappedImage(inFile, file.size(), inMemory, PREFERRED_BASE);
        EXPECT_EQ(result.verdict, Verdict::Unreadable);
        EXPECT_EQ(result.why, test.why);
    }
}

TEST(PeImageMatchTest, AnImportTableOutsideTheFileCantBeComparedEither)
{
    // The descriptor runs past its section: loaderWrites() refuses, and so does the comparison of the table itself.
    auto file = makeFile();
    directory(file, 1, RDATA_RVA + 0x1F0, 40);
    const auto result = compare(file, mapImage(file, PREFERRED_BASE), PREFERRED_BASE);
    EXPECT_EQ(result.verdict, Verdict::Unreadable);
    EXPECT_EQ(result.why, "its import table isn't in its file");
}

TEST(PeImageMatchTest, ADelayImportsSlotsAndModuleHandleArentCompared)
{
    const auto file = withDelayImport(makeFile());
    auto image = mapImage(file, PREFERRED_BASE);
    EXPECT_EQ(compare(file, image, PREFERRED_BASE).verdict, Verdict::Matches) << "unresolved: the file's own values";
    put64(image, DELAY_IAT_RVA, 0x7FFB00001000ULL);
    put64(image, DELAY_IAT_RVA + 8, 0x7FFB00002000ULL);
    put64(image, DELAY_HANDLE_RVA, 0x7FFB00000000ULL);
    const auto resolved = compare(file, image, PREFERRED_BASE);
    EXPECT_EQ(resolved.verdict, Verdict::Matches) << resolved.why;

    put32(image, DELAY_RVA + 4, 0x2222); // the descriptor's DLL name, which is compared
    const auto renamed = compare(file, image, PREFERRED_BASE);
    EXPECT_EQ(renamed.verdict, Verdict::Differs);
    EXPECT_NE(renamed.why.find("read-only data"), std::string::npos) << renamed.why;
}

TEST(PeImageMatchTest, ADelayImportTheFileCantFollowIsUnreadableOrChanged)
{
    auto outside = makeFile();
    directory(outside, 13, RDATA_RVA + 0x1F0, 32);
    const auto tableOutside = compare(outside, mapImage(outside, PREFERRED_BASE), PREFERRED_BASE);
    EXPECT_EQ(tableOutside.verdict, Verdict::Unreadable);
    EXPECT_EQ(tableOutside.why, "its delay-load table isn't in its file");

    const auto original = withDelayImport(makeFile());
    auto file = original;
    put32(file, rawOf(DELAY_RVA) + 16, 0xCCCCCC); // ImportNameTableRVA, out of every section
    const auto unfollowable = compare(file, mapImage(file, PREFERRED_BASE), PREFERRED_BASE);
    EXPECT_EQ(unfollowable.verdict, Verdict::Unreadable);
    EXPECT_EQ(unfollowable.why, "an import's name table isn't in its file");
    const auto rewritten = compare(file, mapImage(original, PREFERRED_BASE), PREFERRED_BASE);
    EXPECT_EQ(rewritten.verdict, Verdict::Differs) << "the delay table in memory isn't the file's";
    EXPECT_EQ(rewritten.why, "its import tables in memory aren't its file's");
}

TEST(PeImageMatchTest, TheTlsIndexTheLoaderWritesIsntCompared)
{
    const auto file = withTls(makeFile(), TLS_RVA, PREFERRED_BASE + TLS_INDEX_RVA);
    auto image = mapImage(file, PREFERRED_BASE);
    put32(image, TLS_INDEX_RVA, 5);
    const auto skipped = compare(file, image, PREFERRED_BASE);
    EXPECT_EQ(skipped.verdict, Verdict::Matches) << skipped.why;
    image[TLS_INDEX_RVA + 4] ^= std::byte{0xFF}; // past the 4-byte index
    EXPECT_EQ(compare(file, image, PREFERRED_BASE).verdict, Verdict::Differs);
}

TEST(PeImageMatchTest, ATlsDirectoryTheFileCantBackIsUnreadable)
{
    const auto outsideImage = withTls(makeFile(), TLS_RVA, PREFERRED_BASE + 0x100000);
    auto result = compare(outsideImage, mapImage(outsideImage, PREFERRED_BASE), PREFERRED_BASE);
    EXPECT_EQ(result.verdict, Verdict::Unreadable);
    EXPECT_EQ(result.why, "its TLS index is outside its image");

    // #5044: with an ImageBase of 0, the end of an index this near 2^64 wraps round to a small offset.
    auto wrapping = withTls(makeFile(), TLS_RVA, ~std::uint64_t{0} - 3);
    put64(wrapping, OPTIONAL + 24, 0);
    result = compare(wrapping, mapImage(wrapping, PREFERRED_BASE), PREFERRED_BASE);
    EXPECT_EQ(result.verdict, Verdict::Unreadable);
    EXPECT_EQ(result.why, "its TLS index is outside its image");

    auto missing = makeFile();
    directory(missing, 9, 0x9000, 40);
    result = compare(missing, mapImage(missing, PREFERRED_BASE), PREFERRED_BASE);
    EXPECT_EQ(result.verdict, Verdict::Unreadable);
    EXPECT_EQ(result.why, "its TLS directory isn't in its file");

    // A table in writable data that says to skip bytes in compared data can't be trusted: the process could rewrite it.
    const auto writable = withTls(makeFile(), DATA_RVA + 0x100, PREFERRED_BASE + TLS_INDEX_RVA);
    result = compare(writable, mapImage(writable, PREFERRED_BASE), PREFERRED_BASE);
    EXPECT_EQ(result.verdict, Verdict::Unreadable);
    EXPECT_EQ(result.why, "its import or configuration table isn't where it can be compared");
}

TEST(PeImageMatchTest, ALoadConfigurationTheFileCantBackIsUnreadable)
{
    struct Case
    {
        Case(const char* testName, std::function<Bytes()> makeFile, std::string reason)
            : name(testName), make(std::move(makeFile)), why(std::move(reason))
        {}
        const char* name;
        std::function<Bytes()> make;
        std::string why;
    };
    const std::vector<Case> cases = {
        {
            "outside every section",
            []
            {
                auto file = makeFile();
                directory(file, 10, 0x9000, 0xF8);
                return file;
            },
            "its load configuration isn't in its file",
        },
        {
            "a Size past its section",
            []
            {
                auto file = withLoadConfig(makeFile(), 0xF8);
                put32(file, rawOf(DVRT_CONFIG_RVA), 0x1000);
                return file;
            },
            "its load configuration isn't in its file",
        },
        {
            "a pointer past the image",
            []
            {
                auto file = withLoadConfig(makeFile(), 0xF8);
                put64(file, rawOf(DVRT_CONFIG_RVA) + 0x70, PREFERRED_BASE + 0x10000);
                return file;
            },
            "its load configuration points outside its image",
        },
        {
            "a pointer below the base",
            []
            {
                auto file = withLoadConfig(makeFile(), 0xF8);
                put64(file, rawOf(DVRT_CONFIG_RVA) + 0x78, PREFERRED_BASE - 0x10000);
                return file;
            },
            "its load configuration points outside its image",
        },
        {
            "a pointer whose end wraps round (#5044)",
            []
            {
                auto file = withLoadConfig(makeFile(), 0xF8);
                put64(file, OPTIONAL + 24, 0);
                put64(file, rawOf(DVRT_CONFIG_RVA) + 0x70, ~std::uint64_t{0} - 3);
                return file;
            },
            "its load configuration points outside its image",
        },
        {
            "two slots that partly overlap",
            []
            {
                auto file = withLoadConfig(makeFile(), 0x80);
                put64(file, rawOf(DVRT_CONFIG_RVA) + 0x70, PREFERRED_BASE + RDATA_RVA + 0x1C0);
                put64(file, rawOf(DVRT_CONFIG_RVA) + 0x78, PREFERRED_BASE + RDATA_RVA + 0x1C4);
                return file;
            },
            "the slots its loader writes overlap",
        },
        {
            "a slot inside the table it came from",
            []
            {
                auto file = withLoadConfig(makeFile(), 0x80);
                put64(file, rawOf(DVRT_CONFIG_RVA) + 0x70, PREFERRED_BASE + DVRT_CONFIG_RVA + 0x20);
                return file;
            },
            "the slots its loader writes overlap the tables they come from",
        },
    };
    for (const Case& test : cases)
    {
        SCOPED_TRACE(test.name);
        const auto file = test.make();
        const auto result = compare(file, mapImage(file, PREFERRED_BASE), PREFERRED_BASE);
        EXPECT_EQ(result.verdict, Verdict::Unreadable);
        EXPECT_EQ(result.why, test.why);
    }

    const auto file = withLoadConfig(makeFile(), 0xF8);
    const auto image = mapImage(file, PREFERRED_BASE);
    const ReadAt failing = failingReader(file, [](std::uint64_t offset, std::size_t) { return offset == rawOf(DVRT_CONFIG_RVA); });
    const auto result = compareMappedImage(failing, file.size(), reader(image), PREFERRED_BASE);
    EXPECT_EQ(result.verdict, Verdict::Unreadable);
    EXPECT_EQ(result.why, "its load configuration can't be read from its file");
}

TEST(PeImageMatchTest, AnImageWithArm64xMetadataReadsAMismatchAsUnreadable)
{
    auto file = withLoadConfig(makeFile(), 0xF8);
    put64(file, rawOf(DVRT_CONFIG_RVA) + 0xC8, 1); // the ARM64X metadata pointer
    const auto image = mapImage(file, PREFERRED_BASE);
    EXPECT_EQ(compare(file, image, PREFERRED_BASE).verdict, Verdict::Matches);
    file[TEXT_RAW + 0x80] ^= std::byte{0xFF};
    const auto result = compare(file, image, PREFERRED_BASE);
    EXPECT_EQ(result.verdict, Verdict::Unreadable);
    EXPECT_NE(result.why.find("ARM64X metadata"), std::string::npos) << result.why;
}

TEST(PeImageMatchTest, ADynamicRelocationTableIsFoundByItsVirtualAddressOrItsSection)
{
    const auto expected = std::pair<std::uint64_t, std::size_t>{SYMBOL_ARM64X, 3};
    {
        auto file = withArm64xFixups();
        put32(file, rawOf(DVRT_CONFIG_RVA) + 0xE0, 0);
        put16(file, rawOf(DVRT_CONFIG_RVA) + 0xE4, 0);
        put64(file, rawOf(DVRT_CONFIG_RVA) + 0xC0, PREFERRED_BASE + DVRT_RVA); // DynamicValueRelocTable, a VA, alone
        const auto summary = Platform::PeImage::readDynamicRelocations(reader(file), file.size());
        ASSERT_TRUE(summary.has_value()) << summary.error();
        EXPECT_TRUE(summary->declared);
        ASSERT_EQ(summary->fixupsBySymbol.size(), 1U);
        EXPECT_EQ(summary->fixupsBySymbol[0], expected);
    }
    {
        auto file = withArm64xFixups();
        put64(file, rawOf(DVRT_CONFIG_RVA) + 0xC0, PREFERRED_BASE + DVRT_RVA); // and the section and offset agree
        EXPECT_TRUE(Platform::PeImage::readDynamicRelocations(reader(file), file.size()).has_value());
    }
    const std::string twoPlaces = "its load configuration places its dynamic relocation table in two places";
    const std::string noSection = "its dynamic relocation table is in no section";
    auto disagree = withArm64xFixups();
    put64(disagree, rawOf(DVRT_CONFIG_RVA) + 0xC0, PREFERRED_BASE + DVRT_RVA + 0x10);
    EXPECT_EQ(dynamicError(disagree), twoPlaces);
    auto belowBase = withArm64xFixups();
    put64(belowBase, rawOf(DVRT_CONFIG_RVA) + 0xC0, 0x100);
    EXPECT_EQ(dynamicError(belowBase), twoPlaces);
    auto pastImage = withArm64xFixups();
    put64(pastImage, rawOf(DVRT_CONFIG_RVA) + 0xC0, PREFERRED_BASE + IMAGE_SIZE);
    EXPECT_EQ(dynamicError(pastImage), twoPlaces);
    auto noSuchSection = withArm64xFixups();
    put16(noSuchSection, rawOf(DVRT_CONFIG_RVA) + 0xE4, 9);
    EXPECT_EQ(dynamicError(noSuchSection), noSection);
    auto offsetOnly = withArm64xFixups();
    put16(offsetOnly, rawOf(DVRT_CONFIG_RVA) + 0xE4, 0);
    EXPECT_EQ(dynamicError(offsetOnly), noSection);
}

TEST(PeImageMatchTest, ADynamicRelocationTableTheFileCantBackIsRefused)
{
    auto writableConfig = withArm64xFixups();
    put32(writableConfig, SECTION_TABLE + 40 + 36, 0xC0000040U); // .rdata, which holds the load configuration, made writable
    EXPECT_EQ(dynamicError(writableConfig), "its load configuration isn't where it can be compared");

    auto headerOutside = withArm64xFixups();
    put32(headerOutside, rawOf(DVRT_CONFIG_RVA) + 0xE0, 0x1FC); // 8 bytes from here run past .reloc
    EXPECT_EQ(dynamicError(headerOutside), "its dynamic relocation table isn't in its file");

    const auto badVersion = withTable(makeFile(), tableOf(7, {}));
    EXPECT_EQ(dynamicError(badVersion), "its dynamic relocation table is of an unknown version (7)");

    const auto whole = withArm64xFixups();
    const auto failing = failingReader(whole, [](std::uint64_t offset, std::size_t size) { return offset == rawOf(DVRT_RVA) && size > 8; });
    const auto summary = Platform::PeImage::readDynamicRelocations(failing, whole.size());
    ASSERT_FALSE(summary.has_value());
    EXPECT_EQ(summary.error(), "its dynamic relocation table can't be read from its file");
}

TEST(PeImageMatchTest, ATruncatedDynamicRelocationEntryIsRefused)
{
    const std::string truncated = "its dynamic relocation table is truncated";
    EXPECT_EQ(dynamicError(withTable(makeFile(), tableOf(1, Bytes(4)))), truncated) << "version 1 entry shorter than its header";
    EXPECT_EQ(dynamicError(withTable(makeFile(), tableOf(2, Bytes(16)))), truncated) << "version 2 entry shorter than its header";
    EXPECT_EQ(dynamicError(withTable(makeFile(), tableOf(2, entryV2(SYMBOL_ARM64X, {}, 8)))), truncated)
        << "HeaderSize below the fixed part";
    Bytes tooMuch = entryV1(SYMBOL_ARM64X, {});
    tooMuch[8] = std::byte{0xFF}; // BaseRelocSize
    EXPECT_EQ(dynamicError(withTable(makeFile(), tableOf(1, tooMuch))), truncated) << "fixups past the table's end";
}

TEST(PeImageMatchTest, DynamicRelocationsThisCantSizeAreRefusedWithTheirSymbol)
{
    struct Case
    {
        Case(const char* testName, std::uint64_t kind, std::uint16_t onMachine) : name(testName), symbol(kind), machine(onMachine)
        {}
        const char* name;
        std::uint64_t symbol;
        std::uint16_t machine;
    };
    const Bytes anyFixup = relocBlock(TEXT_RVA, dwords({0x100}));
    const std::vector<Case> cases = {
        {"import control on ARM64", SYMBOL_IMPORT_CONTROL, MACHINE_ARM64},
        {"indirect control on ARM64", SYMBOL_INDIR_CONTROL, MACHINE_ARM64},
        {"switch-table branches on ARM64", SYMBOL_SWITCHTABLE, MACHINE_ARM64},
        {"Return Flow Guard prologue", SYMBOL_RF_PROLOGUE, 0x8664},
        {"Return Flow Guard epilogue", 2, 0x8664},
        {"a Symbol nothing defines", 0x99, 0x8664},
    };
    for (const Case& test : cases)
    {
        SCOPED_TRACE(test.name);
        auto file = withTable(makeFile(), tableOf(1, entryV1(test.symbol, anyFixup)));
        put16(file, NT + 4, test.machine);
        EXPECT_EQ(dynamicError(file), "it has a dynamic relocation of a kind this can't size (" + std::to_string(test.symbol) + ")");
    }
}

TEST(PeImageMatchTest, DamagedDynamicRelocationFixupsAreRefused)
{
    struct Case
    {
        Case(const char* testName, std::uint64_t kind, Bytes payload, std::string reason)
            : name(testName), symbol(kind), fixups(std::move(payload)), why(std::move(reason))
        {}
        const char* name;
        std::uint64_t symbol;
        Bytes fixups;
        std::string why;
    };
    const std::string damaged = "its dynamic relocations are damaged";
    const std::string outside = "a dynamic relocation is outside its image";
    const Bytes record = relocBlock(TEXT_RVA, dwords({0x100}));
    const Bytes aligned = relocBlock(TEXT_RVA, words({relocEntry(0, 0x40), 0}));
    const std::vector<Case> cases = {
        {"stray bytes after a block", SYMBOL_IMPORT_CONTROL, concat({record, Bytes(4)}), "its dynamic relocations are truncated"},
        {"a block smaller than its header", SYMBOL_IMPORT_CONTROL, dwords({TEXT_RVA, 4}), damaged},
        {"a block past the fixups", SYMBOL_IMPORT_CONTROL, dwords({TEXT_RVA, 0x100}), damaged},
        {"a block on no page", SYMBOL_IMPORT_CONTROL, relocBlock(TEXT_RVA + 0x10, dwords({0x100})), damaged},
        {"records of the wrong size", SYMBOL_ARM64_IMPORT_CALL, relocBlock(TEXT_RVA, Bytes(6)), damaged},
        {"a call before the image's start", SYMBOL_ARM64_IMPORT_CALL, relocBlock(0, dwords({0x1})), damaged},
        {"a patch past the image", SYMBOL_IMPORT_CONTROL, relocBlock(RELOC_RVA, dwords({0xFF8})), outside},
        {
            "ARM64X fixup of type 3",
            SYMBOL_ARM64X,
            relocBlock(TEXT_RVA, words({relocEntry(3, 0x40), 0})),
            "it has an ARM64X fixup of a kind this can't size (3)",
        },
        {
            "ARM64X value of one byte",
            SYMBOL_ARM64X,
            relocBlock(TEXT_RVA, words({relocEntry(1, 0x40), 0})),
            "it has an ARM64X fixup of a kind this can't size (1)",
        },
        {"ARM64X value past the block", SYMBOL_ARM64X, relocBlock(TEXT_RVA, words({0x9040})), damaged},
        {"ARM64X record cut in half", SYMBOL_ARM64X, relocBlock(TEXT_RVA, Bytes(3)), damaged},
        {"ARM64X zero fill past the image", SYMBOL_ARM64X, relocBlock(RELOC_RVA, words({0xCFFC, 0})), outside},
        {"function overrides cut off", SYMBOL_FUNCTION_OVERRIDE, Bytes(2), damaged},
        {"function overrides past the fixups", SYMBOL_FUNCTION_OVERRIDE, dwords({100}), damaged},
        {"a function override shorter than its header", SYMBOL_FUNCTION_OVERRIDE, concat({dwords({8}), Bytes(8)}), damaged},
        {"a function override with a ragged RVA list", SYMBOL_FUNCTION_OVERRIDE, overridePayload(overrideEntry(Bytes(2), {})), damaged},
        {
            "a function override with blocks past its end",
            SYMBOL_FUNCTION_OVERRIDE,
            overridePayload(concat({dwords({0x1000, 0, 0, 0x100})})),
            damaged,
        },
        {
            "a function override block of an odd size",
            SYMBOL_FUNCTION_OVERRIDE,
            overridePayload(overrideEntry({}, relocBlock(TEXT_RVA, Bytes(3)))),
            damaged,
        },
        {
            "a function override of an unknown kind",
            SYMBOL_FUNCTION_OVERRIDE,
            overridePayload(overrideEntry({}, relocBlock(TEXT_RVA, words({relocEntry(3, 0x50), 0})))),
            "it has a function override of a kind this can't size (3)",
        },
        {
            "a function override past the image",
            SYMBOL_FUNCTION_OVERRIDE,
            overridePayload(overrideEntry({}, relocBlock(IMAGE_SIZE, words({relocEntry(1, 0), 0})))),
            outside,
        },
        {
            "a function override block truncated",
            SYMBOL_FUNCTION_OVERRIDE,
            overridePayload(overrideEntry({}, concat({aligned, Bytes(4)}))),
            "its dynamic relocations are truncated",
        },
    };
    for (const Case& test : cases)
    {
        SCOPED_TRACE(test.name);
        const auto file = withTable(makeFile(), tableOf(1, entryV1(test.symbol, test.fixups)));
        EXPECT_EQ(dynamicError(file), test.why);
    }
}

TEST(PeImageMatchTest, DynamicRelocationKindsAreSizedByWhatTheyPatch)
{
    struct Case
    {
        Case(const char* testName,
             std::uint32_t tableVersion,
             Bytes tableEntries,
             std::vector<std::pair<std::uint64_t, std::size_t>> expectedKinds,
             std::uint64_t skippedBytes)
            : name(testName),
              version(tableVersion),
              entries(std::move(tableEntries)),
              kinds(std::move(expectedKinds)),
              skipped(skippedBytes)
        {}
        const char* name;
        std::uint32_t version;
        Bytes entries;
        std::vector<std::pair<std::uint64_t, std::size_t>> kinds;
        std::uint64_t skipped;
    };
    const Bytes overrides = overridePayload(concat({
        overrideEntry(dwords({0x1111}), relocBlock(TEXT_RVA, words({relocEntry(1, 0x50), relocEntry(2, 0x60), 0, 0}))),
        overrideEntry({}, relocBlock(TEXT_RVA, words({relocEntry(1, 0x90), 0}))),
    }));
    const std::vector<Case> cases = {
        {
            "import control records that overlap",
            1,
            entryV1(SYMBOL_IMPORT_CONTROL, relocBlock(TEXT_RVA, dwords({0x100, 0x104}))),
            {{3, 2}},
            16,
        },
        {"indirect control, with its padding", 1, entryV1(SYMBOL_INDIR_CONTROL, relocBlock(TEXT_RVA, words({0x100, 0}))), {{4, 1}}, 8},
        {"switch-table branches", 1, entryV1(SYMBOL_SWITCHTABLE, relocBlock(TEXT_RVA, words({0x100, 0x200}))), {{5, 2}}, 16},
        {"an ARM64 import call", 1, entryV1(SYMBOL_ARM64_IMPORT_CALL, relocBlock(TEXT_RVA, dwords({0x20}))), {{8, 1}}, 12},
        {"an ARM64X zero fill with its padding", 1, entryV1(SYMBOL_ARM64X, relocBlock(TEXT_RVA, words({0x0040, 0}))), {{6, 1}}, 0},
        {"a version 2 entry", 2, entryV2(SYMBOL_ARM64X, relocBlock(TEXT_RVA, words({0x0040, 0}))), {{6, 1}}, 0},
        {"function overrides", 1, entryV1(SYMBOL_FUNCTION_OVERRIDE, overrides), {{7, 3}}, 12},
        {
            "two entries",
            1,
            concat({
                entryV1(SYMBOL_IMPORT_CONTROL, relocBlock(TEXT_RVA, dwords({0x100}))),
                entryV1(SYMBOL_INDIR_CONTROL, relocBlock(TEXT_RVA, words({0x200, 0}))),
            }),
            {{3, 1}, {4, 1}},
            20,
        },
    };
    for (const Case& test : cases)
    {
        SCOPED_TRACE(test.name);
        const auto file = withTable(makeFile(), tableOf(test.version, test.entries));
        const auto summary = Platform::PeImage::readDynamicRelocations(reader(file), file.size());
        ASSERT_TRUE(summary.has_value()) << summary.error();
        EXPECT_TRUE(summary->declared);
        EXPECT_EQ(summary->fixupsBySymbol, test.kinds);
        EXPECT_EQ(summary->skippedBytes, test.skipped);
    }
}

TEST(PeImageMatchTest, TheBytesAFunctionOverrideAndASwitchTablePatchAreSkipped)
{
    const Bytes overrides =
        overridePayload(overrideEntry(dwords({0x1111}), relocBlock(TEXT_RVA, words({relocEntry(1, 0x50), relocEntry(2, 0x60)}))));
    const auto file = withTable(makeFile(), tableOf(1, entryV1(SYMBOL_FUNCTION_OVERRIDE, overrides)));
    auto image = mapImage(file, PREFERRED_BASE);
    image[TEXT_RVA + 0x50] ^= std::byte{0xFF};
    image[TEXT_RVA + 0x63] ^= std::byte{0xFF};
    const auto skipped = compare(file, image, PREFERRED_BASE);
    EXPECT_EQ(skipped.verdict, Verdict::Matches) << skipped.why;
    image[TEXT_RVA + 0x54] ^= std::byte{0xFF}; // just past the first
    const auto past = compare(file, image, PREFERRED_BASE);
    EXPECT_EQ(past.verdict, Verdict::Differs);
    EXPECT_NE(past.why.find("0x1054"), std::string::npos) << past.why;

    const auto branches = withTable(makeFile(), tableOf(1, entryV1(SYMBOL_SWITCHTABLE, relocBlock(TEXT_RVA, words({0x100, 0})))));
    auto branchImage = mapImage(branches, PREFERRED_BASE);
    branchImage[TEXT_RVA + 0x107] ^= std::byte{0xFF};
    EXPECT_EQ(compare(branches, branchImage, PREFERRED_BASE).verdict, Verdict::Matches);
    branchImage[TEXT_RVA + 0x108] ^= std::byte{0xFF};
    EXPECT_EQ(compare(branches, branchImage, PREFERRED_BASE).verdict, Verdict::Differs);
}

TEST(PeImageMatchTest, DynamicRelocationsThatPatchTheImportTablesAreNotTrusted)
{
    // Import control at the start of .rdata, over the import descriptors, and over a call in .text: only the call is
    // skipped (#4927), and a mismatch elsewhere is unreadable, not a change.
    const auto file = withTable(makeFile(),
                                tableOf(1,
                                        concat({
                                            entryV1(SYMBOL_IMPORT_CONTROL, relocBlock(RDATA_RVA, dwords({0}))),
                                            entryV1(SYMBOL_IMPORT_CONTROL, relocBlock(TEXT_RVA, dwords({0x100}))),
                                        })));
    auto image = mapImage(file, PREFERRED_BASE);
    EXPECT_EQ(compare(file, image, PREFERRED_BASE).verdict, Verdict::Matches);
    std::fill_n(image.begin() + TEXT_RVA + 0x100, 12, std::byte{0xE8});
    const auto call = compare(file, image, PREFERRED_BASE);
    EXPECT_EQ(call.verdict, Verdict::Matches) << call.why;

    // The descriptors' own bytes aren't skipped.
    auto otherTables = image;
    otherTables[RDATA_RVA + 4] ^= std::byte{0xFF};
    EXPECT_NE(compare(file, otherTables, PREFERRED_BASE).verdict, Verdict::Matches);

    image[TEXT_RVA + 0x80] ^= std::byte{0xFF};
    const auto result = compare(file, image, PREFERRED_BASE);
    EXPECT_EQ(result.verdict, Verdict::Unreadable);
    EXPECT_NE(result.why.find("dynamic relocations: they patch its import tables"), std::string::npos) << result.why;
}

// Patches are checked against every import table at once (#5044): one over each of two is dropped, the rest still hold.
TEST(PeImageMatchTest, PatchesOverTwoImportTablesAreBothDropped)
{
    const auto file = withTable(makeFile(),
                                tableOf(1,
                                        concat({
                                            entryV1(SYMBOL_IMPORT_CONTROL, relocBlock(RDATA_RVA, dwords({0, NAMES_RVA - RDATA_RVA}))),
                                            entryV1(SYMBOL_IMPORT_CONTROL, relocBlock(TEXT_RVA, dwords({0x100}))),
                                        })));
    auto image = mapImage(file, PREFERRED_BASE);
    std::fill_n(image.begin() + TEXT_RVA + 0x100, 12, std::byte{0xE8});
    const auto call = compare(file, image, PREFERRED_BASE);
    EXPECT_EQ(call.verdict, Verdict::Matches) << call.why;
    for (const std::uint32_t at : {IMPORTS_RVA, NAMES_RVA})
    {
        SCOPED_TRACE(at);
        auto changed = image;
        changed[at] ^= std::byte{0xFF};
        EXPECT_EQ(compare(file, changed, PREFERRED_BASE).verdict, Verdict::Unreadable);
    }
}

TEST(PeImageMatchTest, DynamicRelocationsThatPatchTheRelocationTableAreRefused)
{
    const auto file = withTable(makeFile(), tableOf(1, entryV1(SYMBOL_IMPORT_CONTROL, relocBlock(RELOC_RVA, dwords({0})))));
    const auto result = compare(file, mapImage(file, RELOCATED_BASE), RELOCATED_BASE);
    EXPECT_EQ(result.verdict, Verdict::Unreadable);
    EXPECT_EQ(result.why, "its dynamic relocations patch its relocation table");
}

TEST(PeImageMatchTest, TheRelocationTableMustBeReadableAndWholeToApplyIt)
{
    {
        const auto file = makeFile();
        const auto image = mapImage(file, RELOCATED_BASE);
        const ReadAt failing = failingReader(file, [](std::uint64_t offset, std::size_t) { return offset == RELOC_RAW; });
        const auto result = compareMappedImage(failing, file.size(), reader(image), RELOCATED_BASE);
        EXPECT_EQ(result.verdict, Verdict::Unreadable);
        EXPECT_EQ(result.why, "its relocation table can't be read from its file");
    }
    for (const std::uint32_t blockSize : {4U, 0x100U})
    {
        auto file = makeFile();
        const auto image = mapImage(file, RELOCATED_BASE);
        put32(file, RELOC_RAW + 4, blockSize);
        const auto result = compare(file, image, RELOCATED_BASE);
        EXPECT_EQ(result.verdict, Verdict::Unreadable) << blockSize;
        EXPECT_EQ(result.why, "its relocations are damaged") << blockSize;
    }
    // No relocation directory at all: the image was moved but nothing says how its code was fixed up.
    auto none = makeFile();
    directory(none, 5, 0, 0);
    const auto image = mapImage(none, RELOCATED_BASE);
    const auto result = compare(none, image, RELOCATED_BASE);
    EXPECT_EQ(result.verdict, Verdict::Differs);
    EXPECT_NE(result.why.find("0x1013"), std::string::npos) << "the first byte of the fixup that differs: " << result.why;
}

TEST(PeImageMatchTest, RelocationsOutsideTheComparedSectionsAreLeftAlone)
{
    auto file = makeFile();
    setRelocations(file,
                   {
                       {TEXT_RVA, {relocEntry(10, 0x10), 0}},
                       {DATA_RVA, {relocEntry(10, 0x10), 0}}, // in writable data
                   });
    const auto result = compare(file, mapImage(file, RELOCATED_BASE), RELOCATED_BASE);
    EXPECT_EQ(result.verdict, Verdict::Matches) << result.why;
}

TEST(PeImageMatchTest, ARelocationThatCrossesASectionOrHitsItsOwnTableIsRefused)
{
    auto crossing = makeFile();
    setRelocations(crossing, {{TEXT_RVA, {relocEntry(10, 0x10), relocEntry(10, 0x1FC)}}});
    auto result = compare(crossing, mapImage(crossing, RELOCATED_BASE), RELOCATED_BASE);
    EXPECT_EQ(result.verdict, Verdict::Unreadable);
    EXPECT_EQ(result.why, "a relocation crosses the end of a section");

    // Past .text's raw data, in its last page, which is compared (#5041).
    auto past = makeFile();
    setRelocations(past, {{TEXT_RVA, {relocEntry(10, 0x10), relocEntry(10, 0x300)}}});
    result = compare(past, mapImage(past, RELOCATED_BASE), RELOCATED_BASE);
    EXPECT_EQ(result.verdict, Verdict::Unreadable);
    EXPECT_EQ(result.why, "a relocation crosses the end of a section");

    auto inTable = makeFile();
    setRelocations(inTable, {{TEXT_RVA, {relocEntry(10, 0x10), 0}}, {RELOC_RVA, {relocEntry(10, 2), 0}}});
    result = compare(inTable, mapImage(inTable, RELOCATED_BASE), RELOCATED_BASE);
    EXPECT_EQ(result.verdict, Verdict::Unreadable);
    EXPECT_EQ(result.why, "a relocation falls in the relocation table");
}

TEST(PeImageMatchTest, ASlotTheLoaderFillsIsComparedRelocatedWhenARelocationCoversIt)
{
    // An unresolved slot holds the file's value, which the loader relocated like any other pointer.
    auto file = makeFile();
    put64(file, rawOf(IAT_RVA), PREFERRED_BASE + TEXT_RVA + 0x40);
    setRelocations(file, {{TEXT_RVA, {relocEntry(10, 0x10), 0}}, {RDATA_RVA, {relocEntry(10, 0x80), 0}}});
    auto image = mapImage(file, RELOCATED_BASE);
    put64(image, IAT_RVA, PREFERRED_BASE + TEXT_RVA + 0x40 + (RELOCATED_BASE - PREFERRED_BASE));
    const auto result = compare(file, image, RELOCATED_BASE);
    EXPECT_EQ(result.verdict, Verdict::Matches) << result.why;
}

TEST(PeImageMatchTest, ASectionOverAMegabyteIsComparedInChunksThatNeverSplitARelocation)
{
    constexpr std::uint32_t BIG_TEXT = 0x110000;
    constexpr std::uint32_t BIG_RELOC_RVA = TEXT_RVA + BIG_TEXT;
    constexpr std::uint32_t BIG_RELOC_RAW = TEXT_RAW + BIG_TEXT;
    constexpr std::uint32_t BIG_IMAGE = BIG_RELOC_RVA + 0x1000;
    constexpr std::uint32_t STRADDLE = TEXT_RVA + 0x100000 - 4; // a DIR64 across the first megabyte
    Bytes file(BIG_RELOC_RAW + SECTION_SIZE, std::byte{0});
    std::copy_n(makeFile().begin(), HEADERS, file.begin());
    put16(file, NT + 6, 2);
    put32(file, OPTIONAL + 56, BIG_IMAGE);
    directory(file, 1, 0, 0);
    directory(file, 12, 0, 0);
    directory(file, 5, BIG_RELOC_RVA, 12);
    std::fill_n(file.begin() + SECTION_TABLE, 4 * 40, std::byte{0});
    section(file, 0, TEXT_RVA, TEXT_RAW, TEXT_FLAGS);
    put32(file, SECTION_TABLE + 8, BIG_TEXT);
    put32(file, SECTION_TABLE + 16, BIG_TEXT);
    section(file, 1, BIG_RELOC_RVA, BIG_RELOC_RAW, 0x42000040U);
    for (std::uint32_t i = 0; i < BIG_TEXT; i += 0x40)
    {
        file[TEXT_RAW + i] = static_cast<std::byte>((i >> 6U) & 0xFFU);
    }
    put64(file, TEXT_RAW + (STRADDLE - TEXT_RVA), PREFERRED_BASE + 0x1234);
    put32(file, BIG_RELOC_RAW, STRADDLE & ~0xFFFU);
    put32(file, BIG_RELOC_RAW + 4, 12);
    put16(file, BIG_RELOC_RAW + 8, relocEntry(10, STRADDLE & 0xFFFU));

    Bytes image(BIG_IMAGE, std::byte{0});
    std::copy_n(file.begin(), HEADERS, image.begin());
    std::copy_n(file.begin() + TEXT_RAW, BIG_TEXT, image.begin() + TEXT_RVA);
    std::copy_n(file.begin() + BIG_RELOC_RAW, SECTION_SIZE, image.begin() + BIG_RELOC_RVA);
    put64(image, OPTIONAL + 24, RELOCATED_BASE);
    put64(image, STRADDLE, PREFERRED_BASE + 0x1234 + (RELOCATED_BASE - PREFERRED_BASE));
    const auto result = compare(file, image, RELOCATED_BASE);
    EXPECT_EQ(result.verdict, Verdict::Matches) << result.why;

    image[STRADDLE + 5] ^= std::byte{0xFF}; // in the part of the fixup past the megabyte
    const auto changed = compare(file, image, RELOCATED_BASE);
    EXPECT_EQ(changed.verdict, Verdict::Differs);
    EXPECT_NE(changed.why.find("0x101001"), std::string::npos) << changed.why;
}

TEST(PeImageMatchTest, ADynamicRelocationReadFromAnUnreadableFileSaysWhy)
{
    const auto file = makeFile();
    auto notExecutable = file;
    notExecutable[0] = std::byte{'X'};
    EXPECT_EQ(dynamicError(notExecutable), "its file isn't a Windows executable");
    EXPECT_EQ(Platform::PeImage::readDynamicRelocations(reader(file), 0).error(), "its file's headers can't be read");

    // No table, or a load configuration that places none: declared nothing, skipping nothing.
    for (const auto& whole : {file, withLoadConfig(file, 0xF8)})
    {
        const auto summary = Platform::PeImage::readDynamicRelocations(reader(whole), whole.size());
        ASSERT_TRUE(summary.has_value()) << summary.error();
        EXPECT_FALSE(summary->declared);
        EXPECT_TRUE(summary->fixupsBySymbol.empty());
        EXPECT_EQ(summary->skippedBytes, 0U);
    }
}

// Not a check of this machine: what the dynamic relocations of the system's own DLLs read as, printed, where there are
// any (Windows 11 x64 has import control on many). Skipped elsewhere.
TEST(PeImageMatchTest, SystemDllsDynamicRelocationsAreRead)
{
    std::size_t withTable = 0;
    for (const char* name : {"ntdll.dll", "kernel32.dll", "kernelbase.dll", "user32.dll", "combase.dll", "win32u.dll", "msvcrt.dll"})
    {
        const std::filesystem::path path = std::filesystem::path("C:/Windows/System32") / name;
        std::error_code error;
        if (!std::filesystem::is_regular_file(path, error))
        {
            continue;
        }
        std::ifstream in(path, std::ios::binary);
        std::vector<char> raw((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        std::vector<std::byte> bytes(raw.size());
        std::ranges::transform(raw, bytes.begin(), [](char c) { return static_cast<std::byte>(c); });
        const auto summary = Platform::PeImage::readDynamicRelocations(reader(bytes), bytes.size());
        if (!summary.has_value())
        {
            ++withTable;
            std::cout << name << ": not read: " << summary.error() << '\n';
            continue;
        }
        if (!summary->declared)
        {
            continue;
        }
        ++withTable;
        std::cout << name << ": " << summary->skippedBytes << " bytes skipped;";
        for (const auto& [symbol, fixups] : summary->fixupsBySymbol)
        {
            std::cout << " symbol " << symbol << " x" << fixups;
        }
        std::cout << '\n';
    }
    if (withTable == 0)
    {
        GTEST_SKIP() << "no system DLL with dynamic relocations here";
    }
}

// #4988: Cygwin's and MSYS2's runtime applies an image's pseudo-relocations after loading, in read-only data too, so
// those bytes alone are skipped, where the list is found in the file.
namespace
{

constexpr std::uint32_t RUNTIME_NAME_RVA = RDATA_RVA + 0x100;   // the import's module name
constexpr std::uint32_t PSEUDO_LIST_RVA = RDATA_RVA + 0x1C0;    // the list, at the end of read-only data, as ld puts it
constexpr std::uint32_t PSEUDO_DATA_TARGET = RDATA_RVA + 0x180; // 8 bytes of read-only data
constexpr std::uint32_t PSEUDO_CODE_TARGET = TEXT_RVA + 0x40;   // 4 bytes of code
constexpr std::uint32_t RUNTIME_SLOT = IAT_RVA + 8;             // the import slot an entry reads

/// A version 2 list: the header (0, 0, 1), then @p entries, three DWORDs each (sym, target, flags).
Bytes pseudoList(std::initializer_list<std::uint32_t> entries)
{
    return concat({dwords({0, 0, 1}), dwords(entries)});
}

/// The usual list: 64 bits of read-only data and 32 of code, both read from RUNTIME_SLOT.
Bytes usualPseudoList()
{
    return pseudoList({RUNTIME_SLOT, PSEUDO_DATA_TARGET, 64, RUNTIME_SLOT, PSEUDO_CODE_TARGET, 32});
}

/// @p file whose one import is @p module, with @p list (raw bytes) in its read-only data at @p at.
Bytes withPseudoRelocations(Bytes file, const Bytes& list, std::string_view module = "msys-2.0.dll", std::uint32_t at = PSEUDO_LIST_RVA)
{
    for (std::size_t i = 0; i < module.size(); ++i)
    {
        file[rawOf(RUNTIME_NAME_RVA) + i] = static_cast<std::byte>(module[i]);
    }
    file[rawOf(RUNTIME_NAME_RVA) + module.size()] = std::byte{0};
    std::ranges::copy(list, file.begin() + static_cast<std::ptrdiff_t>(rawOf(at)));
    return file;
}

/// The verdict on @p file mapped at @p base, with one byte at each RVA in @p rewritten changed in memory.
Platform::PeImage::Result
rewrittenAt(const Bytes& file, std::initializer_list<std::uint32_t> rewritten, std::uint64_t base = PREFERRED_BASE)
{
    auto image = mapImage(file, base);
    for (const std::uint32_t rva : rewritten)
    {
        image[rva] ^= std::byte{0x5A};
    }
    return compare(file, image, base);
}

} // namespace

TEST(PeImageMatchTest, WhatAnMsysRuntimesPseudoRelocationsPatchIsntCompared)
{
    for (const std::string_view module : {"msys-2.0.dll", "CYGWIN1.DLL"})
    {
        const Bytes file = withPseudoRelocations(makeFile(), usualPseudoList(), module);
        for (const std::uint64_t base : {PREFERRED_BASE, RELOCATED_BASE})
        {
            const auto result = rewrittenAt(file, {PSEUDO_DATA_TARGET, PSEUDO_DATA_TARGET + 7, PSEUDO_CODE_TARGET + 3}, base);
            EXPECT_EQ(result.verdict, Verdict::Matches) << module << ": " << result.why;
        }
    }
}

TEST(PeImageMatchTest, AByteAnMsysImagesPseudoRelocationsDontNameDiffers)
{
    const Bytes file = withPseudoRelocations(makeFile(), usualPseudoList());
    for (const std::uint32_t rva : {PSEUDO_DATA_TARGET + 8, PSEUDO_DATA_TARGET - 1, PSEUDO_CODE_TARGET + 4, TEXT_RVA + 0x80U})
    {
        const auto result = rewrittenAt(file, {PSEUDO_DATA_TARGET, rva});
        EXPECT_EQ(result.verdict, Verdict::Differs) << std::hex << rva << ": " << result.why;
    }
    // The list itself is compared: a file that changed it reads as changed.
    Bytes changed = file;
    put32(changed, rawOf(PSEUDO_LIST_RVA + 16), PSEUDO_DATA_TARGET + 0x10);
    EXPECT_EQ(compare(changed, mapImage(file, PREFERRED_BASE), PREFERRED_BASE).verdict, Verdict::Differs);
}

TEST(PeImageMatchTest, PseudoRelocationsInAnImageThatDoesntImportTheRuntimeArentSkipped)
{
    const Bytes file = withPseudoRelocations(makeFile(), usualPseudoList(), "msys-2.0.dll.bak");
    const auto result = rewrittenAt(file, {PSEUDO_DATA_TARGET});
    EXPECT_EQ(result.verdict, Verdict::Differs) << result.why;
    EXPECT_NE(result.why.find("read-only data"), std::string::npos) << result.why;
}

TEST(PeImageMatchTest, AnMsysImageWhosePseudoRelocationsCantBeReadIsUnreadableNotChanged)
{
    const std::vector<std::pair<std::string_view, Bytes>> lists = {
        {"no list", {}},
        {"a version 1 list (no header)", dwords({0x10, PSEUDO_DATA_TARGET})},
        {"an unknown version", dwords({0, 0, 2, RUNTIME_SLOT, PSEUDO_DATA_TARGET, 64})},
        {"a size this can't patch", pseudoList({RUNTIME_SLOT, PSEUDO_DATA_TARGET, 24})},
        {"flags beyond the size", pseudoList({RUNTIME_SLOT, PSEUDO_DATA_TARGET, 0x100 | 64})},
        {"a target past its section", pseudoList({RUNTIME_SLOT, RDATA_RVA + SECTION_SIZE - 4, 64})},
        {"a target in no section", pseudoList({RUNTIME_SLOT, IMAGE_SIZE - 0x100, 64})},
        {"overlapping targets", pseudoList({RUNTIME_SLOT, PSEUDO_DATA_TARGET, 64, RUNTIME_SLOT, PSEUDO_DATA_TARGET + 4, 32})},
        {"a target in the list", pseudoList({RUNTIME_SLOT, PSEUDO_LIST_RVA + 4, 32})},
        {"a target in an import slot", pseudoList({RUNTIME_SLOT, IAT_RVA + 4, 32})},
        {"a target in the import table", pseudoList({RUNTIME_SLOT, IMPORTS_RVA + 12, 32})},
        {"a target in the relocation table", pseudoList({RUNTIME_SLOT, RELOC_RVA + 8, 16})},
    };
    for (const auto& [what, list] : lists)
    {
        const Bytes file = withPseudoRelocations(makeFile(), list);
        const auto same = rewrittenAt(file, {});
        EXPECT_EQ(same.verdict, Verdict::Matches) << what << ": nothing skipped, and nothing differs: " << same.why;
        const auto result = rewrittenAt(file, {PSEUDO_DATA_TARGET});
        EXPECT_EQ(result.verdict, Verdict::Unreadable) << what << ": " << result.why;
        EXPECT_NE(result.why.find("pseudo-relocation"), std::string::npos) << what << ": " << result.why;
    }
    // Two lists: which one the runtime reads can't be told.
    const Bytes twice =
        withPseudoRelocations(withPseudoRelocations(makeFile(), usualPseudoList()), usualPseudoList(), "msys-2.0.dll", RDATA_RVA + 0x140);
    const auto result = rewrittenAt(twice, {PSEUDO_DATA_TARGET});
    EXPECT_EQ(result.verdict, Verdict::Unreadable) << result.why;
    EXPECT_NE(result.why.find("told apart"), std::string::npos) << result.why;
}

// #5000 review: a list where bytes aren't compared as they are could name other targets than the image's does.
TEST(PeImageMatchTest, APseudoRelocationListWhereBytesArentComparedIsUnreadable)
{
    // In the import's slots, which the loader fills: memory holds other values there.
    {
        const Bytes file = withPseudoRelocations(makeFile(), usualPseudoList(), "msys-2.0.dll", IAT_RVA);
        const auto result = rewrittenAt(file, {PSEUDO_DATA_TARGET, TEXT_RVA + 0x80});
        EXPECT_EQ(result.verdict, Verdict::Unreadable) << result.why;
        EXPECT_NE(result.why.find("isn't compared as it is"), std::string::npos) << result.why;
    }
    // Under a base relocation: the runtime reads the relocated value, which isn't the file's.
    {
        Bytes file = withPseudoRelocations(makeFile(), usualPseudoList());
        setRelocations(
            file,
            {{TEXT_RVA, {relocEntry(10, FIXUP_RVA - TEXT_RVA), 0}}, {RDATA_RVA, {relocEntry(10, PSEUDO_LIST_RVA + 12 - RDATA_RVA), 0}}});
        auto image = mapImage(file, RELOCATED_BASE);
        put64(image, PSEUDO_LIST_RVA + 12, get64(image, PSEUDO_LIST_RVA + 12) + (RELOCATED_BASE - PREFERRED_BASE));
        image[PSEUDO_DATA_TARGET] ^= std::byte{0x5A};
        const auto result = compare(file, image, RELOCATED_BASE);
        EXPECT_EQ(result.verdict, Verdict::Unreadable) << result.why;
        EXPECT_NE(result.why.find("isn't compared as it is"), std::string::npos) << result.why;
        // At its preferred base nothing is relocated, so the list is the image's.
        EXPECT_EQ(rewrittenAt(file, {PSEUDO_DATA_TARGET}).verdict, Verdict::Matches);
    }
}

// #5000 review: a pseudo-relocation over the dynamic value relocation table could hide a changed record there, which
// would move what Windows may patch onto changed code.
TEST(PeImageMatchTest, APseudoRelocationCantHideAChangedDynamicRelocation)
{
    // The load configuration fills read-only data from 0x100, so the module's name moves to 0x90 and the list to the end.
    constexpr std::uint32_t NAME_RVA = RDATA_RVA + 0x90;
    constexpr std::uint32_t LIST_RVA = RDATA_RVA + 0x1E8;
    constexpr std::uint32_t RECORD_RVA = DVRT_RVA + 28; // the table's one record
    const auto build = [](std::uint16_t record)
    {
        Bytes file = withDynamicRelocations(makeFile(), SYMBOL_INDIR_CONTROL, {record});
        put32(file, rawOf(IMPORTS_RVA) + 12, NAME_RVA);
        const std::string_view module = "msys-2.0.dll";
        for (std::size_t i = 0; i < module.size(); ++i)
        {
            file[rawOf(NAME_RVA) + i] = static_cast<std::byte>(module[i]);
        }
        std::ranges::copy(pseudoList({RUNTIME_SLOT, RECORD_RVA, 16}), file.begin() + static_cast<std::ptrdiff_t>(rawOf(LIST_RVA)));
        return file;
    };
    // What runs says Windows may patch the code at +0x100; the file says +0x180, where its code was changed.
    const Bytes running = build(0x0100);
    Bytes file = build(0x0180);
    file[rawOf(TEXT_RVA + 0x180)] ^= std::byte{0xFF};
    const auto result = compare(file, mapImage(running, PREFERRED_BASE), PREFERRED_BASE);
    EXPECT_EQ(result.verdict, Verdict::Unreadable) << result.why;
    EXPECT_NE(result.why.find("pseudo-relocation"), std::string::npos) << result.why;
    // Unchanged, it matches: the record's own bytes are compared, nothing skipped for the list.
    EXPECT_EQ(compare(running, mapImage(running, PREFERRED_BASE), PREFERRED_BASE).verdict, Verdict::Matches);
}

// #5020: an "Any CPU" .NET image is PE32 and IL-only. A 64-bit process runs it with its headers converted to PE32+ in
// memory, as Windows 11 x64 was seen to: magic, optional header widened, section table 16 bytes on, and nothing else
// (Machine, ImageBase and the entry point kept, the image neither relocated nor its import slots filled).
namespace
{

constexpr std::uint32_t IL_BASE = 0x400000;
constexpr std::uint64_t IL_MAPPED_AT = 0xEE0000; // where it was mapped: not its ImageBase, yet not relocated
constexpr std::uint32_t IL_IAT_RVA = TEXT_RVA;   // one 4-byte slot and a zero: _CorExeMain from mscoree.dll
constexpr std::uint32_t IL_CLR_RVA = TEXT_RVA + 8;
constexpr std::uint32_t IL_CLR_SIZE = 0x48;
constexpr std::uint32_t IL_IMPORTS_RVA = TEXT_RVA + 0x60;
constexpr std::uint32_t IL_NAMES_RVA = TEXT_RVA + 0x90;
constexpr std::uint32_t IL_STUB_FIXUP_RVA = TEXT_RVA + 0xA2; // the entry stub's jmp [IAT]: a HIGHLOW
constexpr std::uint32_t IL_ENTRY_RVA = TEXT_RVA + 0xA0;
constexpr std::uint32_t IL_ONLY = 0x1;
constexpr std::uint32_t IL_32BIT_REQUIRED = 0x2;

/// The optional header's fields, written for PE32 (@p pe32Plus false) or PE32+, the same values in both; the section
/// table after it. In @p out's headers, which hold the DOS and file headers already.
void writeIlOnlyHeaders(Bytes& out, bool pe32Plus)
{
    put16(out, NT + 4, 0x14C);                   // Machine: i386, in memory too
    put16(out, NT + 6, 3);                       // NumberOfSections
    put32(out, NT + 8, 0x5F5E100U);              // TimeDateStamp
    put16(out, NT + 20, pe32Plus ? 0xF0 : 0xE0); // SizeOfOptionalHeader
    put16(out, NT + 22, 0x0102);                 // Characteristics: executable, 32-bit machine
    put16(out, OPTIONAL, pe32Plus ? 0x20B : 0x10B);
    put16(out, OPTIONAL + 2, 0x0030);           // linker version
    put32(out, OPTIONAL + 4, SECTION_SIZE);     // SizeOfCode
    put32(out, OPTIONAL + 8, 2 * SECTION_SIZE); // SizeOfInitializedData
    put32(out, OPTIONAL + 16, IL_ENTRY_RVA);    // AddressOfEntryPoint
    put32(out, OPTIONAL + 20, TEXT_RVA);        // BaseOfCode
    if (pe32Plus)
    {
        put64(out, OPTIONAL + 24, IL_BASE);
    }
    else
    {
        put32(out, OPTIONAL + 24, RDATA_RVA); // BaseOfData
        put32(out, OPTIONAL + 28, IL_BASE);
    }
    put32(out, OPTIONAL + 32, 0x1000); // SectionAlignment
    put32(out, OPTIONAL + 36, 0x200);  // FileAlignment
    put16(out, OPTIONAL + 40, 4);      // MajorOperatingSystemVersion
    put16(out, OPTIONAL + 48, 6);      // MajorSubsystemVersion
    put32(out, OPTIONAL + 56, IMAGE_SIZE);
    put32(out, OPTIONAL + 60, HEADERS);
    put32(out, OPTIONAL + 64, 0x29773); // CheckSum
    put16(out, OPTIONAL + 68, 3);       // Subsystem: console
    put16(out, OPTIONAL + 70, 0x8560);  // DllCharacteristics: NX_COMPAT, DYNAMIC_BASE, NO_SEH, TS_AWARE
    // The stack's and the heap's reserve and commit.
    for (std::size_t i = 0; const std::uint32_t size : {0x100000U, 0x1000U, 0x100000U, 0x1000U})
    {
        if (pe32Plus)
        {
            put64(out, OPTIONAL + 72 + (i * 8), size);
        }
        else
        {
            put32(out, OPTIONAL + 72 + (i * 4), size);
        }
        ++i;
    }
    const std::size_t directories = OPTIONAL + (pe32Plus ? 112 : 96);
    put32(out, directories - 4, 16); // NumberOfRvaAndSizes
    const auto dir = [&](std::size_t index, std::uint32_t rva, std::uint32_t size)
    {
        put32(out, directories + (index * 8), rva);
        put32(out, directories + (index * 8) + 4, size);
    };
    dir(1, IL_IMPORTS_RVA, 40);
    dir(5, RELOC_RVA, 12);
    dir(12, IL_IAT_RVA, 8);
    dir(14, IL_CLR_RVA, IL_CLR_SIZE);
    const std::size_t table = OPTIONAL + (pe32Plus ? 240 : 224);
    const auto sectionAt = [&](std::uint32_t index, std::uint32_t rva, std::uint32_t raw, std::uint32_t characteristics)
    {
        const std::size_t at = table + (static_cast<std::size_t>(index) * 40);
        put32(out, at + 8, SECTION_SIZE);
        put32(out, at + 12, rva);
        put32(out, at + 16, SECTION_SIZE);
        put32(out, at + 20, raw);
        put32(out, at + 36, characteristics);
    };
    sectionAt(0, TEXT_RVA, TEXT_RAW, TEXT_FLAGS);
    sectionAt(1, RDATA_RVA, RDATA_RAW, RDATA_FLAGS); // .rsrc
    sectionAt(2, RELOC_RVA, RELOC_RAW, 0x42000040U); // .reloc
}

/// An Any CPU .NET executable: PE32, its IAT, CLI header (with @p clrFlags), import table and entry stub in .text.
Bytes makeIlOnlyFile(std::uint32_t clrFlags = IL_ONLY)
{
    Bytes file(RELOC_RAW + SECTION_SIZE, std::byte{0});
    file[0] = std::byte{'M'};
    file[1] = std::byte{'Z'};
    put32(file, 0x3C, NT);
    put32(file, NT, 0x00004550U);
    writeIlOnlyHeaders(file, false);
    for (std::uint32_t i = 0xC0; i < SECTION_SIZE; ++i)
    {
        file[TEXT_RAW + i] = static_cast<std::byte>(((i * 7U) + 3U) & 0xFFU); // IL and metadata
        file[RDATA_RAW + i] = static_cast<std::byte>(((i * 5U) + 1U) & 0xFFU);
    }
    put32(file, rawOf(IL_IAT_RVA), TEXT_RVA + 0xB0);  // the hint/name of _CorExeMain
    put32(file, rawOf(IL_CLR_RVA), IL_CLR_SIZE);      // cb
    put16(file, rawOf(IL_CLR_RVA) + 4, 2);            // MajorRuntimeVersion
    put16(file, rawOf(IL_CLR_RVA) + 6, 5);            // MinorRuntimeVersion
    put32(file, rawOf(IL_CLR_RVA) + 16, clrFlags);    // Flags
    put32(file, rawOf(IL_IMPORTS_RVA), IL_NAMES_RVA); // OriginalFirstThunk
    put32(file, rawOf(IL_IMPORTS_RVA) + 12, TEXT_RVA + 0xC0);
    put32(file, rawOf(IL_IMPORTS_RVA) + 16, IL_IAT_RVA); // FirstThunk
    put32(file, rawOf(IL_NAMES_RVA), TEXT_RVA + 0xB0);
    put16(file, rawOf(IL_ENTRY_RVA), 0x25FF);                    // jmp dword ptr [...]
    put32(file, rawOf(IL_STUB_FIXUP_RVA), IL_BASE + IL_IAT_RVA); // ... the IAT slot: relocated in a 32-bit process
    put32(file, RELOC_RAW, TEXT_RVA);
    put32(file, RELOC_RAW + 4, 12);
    put16(file, RELOC_RAW + 8, static_cast<std::uint16_t>((3U << 12U) | (IL_STUB_FIXUP_RVA - TEXT_RVA)));
    return file;
}

/// @p file as a 64-bit process maps it: its headers rewritten as PE32+, written field by field (not shifted from the
/// file's) but for the data directories, which are the file's; and its sections the file's, at their RVAs.
Bytes mapAsPe32Plus(const Bytes& file)
{
    Bytes image(IMAGE_SIZE, std::byte{0});
    std::copy_n(file.begin(), OPTIONAL, image.begin()); // the DOS header and stub, the signature, the file header
    writeIlOnlyHeaders(image, true);
    std::copy_n(file.begin() + OPTIONAL + 96, 16 * 8, image.begin() + OPTIONAL + 112);
    for (const auto& [rva, raw] : {std::pair{TEXT_RVA, TEXT_RAW}, {RDATA_RVA, RDATA_RAW}, {RELOC_RVA, RELOC_RAW}})
    {
        std::copy_n(file.begin() + raw, SECTION_SIZE, image.begin() + rva);
    }
    return image;
}

} // namespace

TEST(PeImageMatchTest, AnAnyCpuDotNetImageConvertedToPe32PlusMatchesItsFile)
{
    const Bytes file = makeIlOnlyFile();
    const auto result = compare(file, mapAsPe32Plus(file), IL_MAPPED_AT);
    EXPECT_EQ(result.verdict, Verdict::Matches) << result.why;
    // The same at its preferred base.
    EXPECT_EQ(compare(file, mapAsPe32Plus(file), IL_BASE).verdict, Verdict::Matches);
}

TEST(PeImageMatchTest, APe32ImageConvertedWithoutBeingIlOnlyDiffers)
{
    const auto refused = [](const Bytes& file)
    {
        const auto result = compare(file, mapAsPe32Plus(file), IL_MAPPED_AT);
        EXPECT_EQ(result.verdict, Verdict::Differs) << result.why;
        EXPECT_EQ(result.why, "its headers in memory aren't its file's");
    };
    // Not IL-only: its native code would run, and its headers are never converted.
    refused(makeIlOnlyFile(0));
    // 32BITREQUIRED: it runs under WOW64, unconverted.
    refused(makeIlOnlyFile(IL_ONLY | IL_32BIT_REQUIRED));
    // No CLI header at all.
    Bytes noClr = makeIlOnlyFile();
    put32(noClr, OPTIONAL + 96 + (14 * 8), 0);
    put32(noClr, OPTIONAL + 96 + (14 * 8) + 4, 0);
    refused(noClr);
    // A CLI header in no section compared (here, past every section's raw data).
    Bytes clrOutside = makeIlOnlyFile();
    put32(clrOutside, OPTIONAL + 96 + (14 * 8), RDATA_RVA + SECTION_SIZE + 0x10);
    refused(clrOutside);
    // Something the loader would write into: a TLS directory. (The image's directories are the file's, so each of
    // these differs from its image only in what the conversion is refused for.)
    Bytes withTlsDirectory = makeIlOnlyFile();
    put32(withTlsDirectory, OPTIONAL + 96 + (9 * 8), RDATA_RVA + 0xC0);
    put32(withTlsDirectory, OPTIONAL + 96 + (9 * 8) + 4, 24);
    refused(withTlsDirectory);
}

// #5023: an old Any CPU build has no NX_COMPAT. Run as 64-bit it has DEP all the same; run as 32-bit, it doesn't.
TEST(PeImageMatchTest, APe32ImageWithoutNxCompatIsComparedOnlyWhenConverted)
{
    constexpr std::uint16_t WITHOUT_NX_COMPAT = 0x8460;
    const std::string withoutDep = "it is a 32-bit program without DEP, whose data could run, so it can't be compared";
    Bytes file = makeIlOnlyFile();
    put16(file, OPTIONAL + 70, WITHOUT_NX_COMPAT);
    Bytes converted = mapAsPe32Plus(file);
    put16(converted, OPTIONAL + 70, WITHOUT_NX_COMPAT);
    const auto result = compare(file, converted, IL_MAPPED_AT);
    EXPECT_EQ(result.verdict, Verdict::Matches) << result.why;

    // Converted, but with its NX_COMPAT not the file's: its headers differ.
    EXPECT_EQ(compare(file, mapAsPe32Plus(file), IL_MAPPED_AT).verdict, Verdict::Differs);

    // The same file unconverted, as a 32-bit process maps it.
    Bytes unconverted = converted;
    std::copy_n(file.begin(), TEXT_RAW, unconverted.begin());
    const auto as32Bit = compare(file, unconverted, IL_BASE);
    EXPECT_EQ(as32Bit.verdict, Verdict::Unreadable);
    EXPECT_EQ(as32Bit.why, withoutDep);

    // Headers that read as converted, over a file that isn't IL-only: Windows wouldn't have converted it.
    Bytes native = makeIlOnlyFile(0);
    put16(native, OPTIONAL + 70, WITHOUT_NX_COMPAT);
    const auto notIlOnly = compare(native, converted, IL_MAPPED_AT);
    EXPECT_EQ(notIlOnly.verdict, Verdict::Unreadable);
    EXPECT_EQ(notIlOnly.why, withoutDep);
}

TEST(PeImageMatchTest, AConvertedHeaderChangedAnywhereElseDiffers)
{
    const Bytes file = makeIlOnlyFile();
    const auto changed = [&file](std::size_t at, std::uint32_t value, int width)
    {
        Bytes image = mapAsPe32Plus(file);
        if (width == 2)
        {
            put16(image, at, static_cast<std::uint16_t>(value));
        }
        else
        {
            put32(image, at, value);
        }
        const auto result = compare(file, image, IL_MAPPED_AT);
        EXPECT_EQ(result.verdict, Verdict::Differs) << "at 0x" << std::hex << at;
        EXPECT_EQ(result.why, "its headers in memory aren't its file's") << "at 0x" << std::hex << at;
    };
    changed(OPTIONAL + 16, IL_ENTRY_RVA + 0x10, 4);           // AddressOfEntryPoint
    changed(NT + 4, 0x8664, 2);                               // Machine: not seen changed, so not accepted
    changed(OPTIONAL + 24, IL_MAPPED_AT, 4);                  // ImageBase: the file's wherever it is mapped
    changed(OPTIONAL + 28, 1, 4);                             // ImageBase's high half
    changed(OPTIONAL + 76, 1, 4);                             // SizeOfStackReserve's high half
    changed(OPTIONAL + 112 + (14 * 8) + 4, 0x50, 4);          // the CLI header's size
    changed(SECTION_TABLE + 36, TEXT_FLAGS | 0x80000000U, 4); // .text made writable
    changed(SECTION_TABLE + (3 * 40), 0x2E, 2);               // a fourth section header, past the table
}

TEST(PeImageMatchTest, AConvertedImagesSectionsAreStillComparedWhole)
{
    // Nothing is skipped: not the import slot, which isn't filled, nor the stub's fixup, which isn't relocated.
    for (const std::uint32_t rva : {IL_IAT_RVA, IL_STUB_FIXUP_RVA, TEXT_RVA + 0x150U})
    {
        Bytes image = mapAsPe32Plus(makeIlOnlyFile());
        image[rva] ^= std::byte{0x5A};
        const auto result = compare(makeIlOnlyFile(), image, IL_MAPPED_AT);
        EXPECT_EQ(result.verdict, Verdict::Differs) << result.why;
        EXPECT_NE(result.why.find("its code in memory isn't its file's"), std::string::npos) << result.why;
    }
}

// #5051: what a specially made file can make the comparison read or hold is limited.
namespace
{

constexpr std::uint32_t BIG_RVA = IMAGE_SIZE;               // a fifth section, read-only data, after the others
constexpr std::uint32_t BIG_NAMES_RVA = BIG_RVA + 0x1000;   // one name table, after the import descriptors
constexpr std::uint32_t BIG_FIRST_NAME = RDATA_RVA + 0x120; // what every entry of it, and every unfilled slot, holds

/// Where the slots of a name table of @p slots are.
std::uint32_t bigIat(std::uint32_t slots)
{
    return BIG_NAMES_RVA + ((slots + 1) * 8);
}

/// makeFile() with a fifth section that holds its imports: @p descriptors import descriptors, all naming one name table
/// of @p slots entries and the same slots.
Bytes withBigImports(std::uint32_t descriptors, std::uint32_t slots)
{
    Bytes file = makeFile();
    const auto raw = static_cast<std::uint32_t>(file.size());
    const std::uint32_t size = (bigIat(slots) + ((slots + 1) * 8) - BIG_RVA + 0x1FF) & ~0x1FFU;
    file.resize(static_cast<std::size_t>(raw) + size);
    put16(file, NT + 6, 5); // NumberOfSections
    put32(file, OPTIONAL + 56, BIG_RVA + ((size + 0xFFF) & ~0xFFFU));
    section(file, 4, BIG_RVA, raw, RDATA_FLAGS);
    put32(file, SECTION_TABLE + (4 * 40) + 8, size);
    put32(file, SECTION_TABLE + (4 * 40) + 16, size);
    directory(file, 1, BIG_RVA, (descriptors + 1) * 20);
    for (std::uint32_t i = 0; i < descriptors; ++i)
    {
        const std::size_t at = raw + (static_cast<std::size_t>(i) * 20);
        put32(file, at, BIG_NAMES_RVA);
        put32(file, at + 12, RDATA_RVA + 0x100);
        put32(file, at + 16, bigIat(slots));
    }
    for (std::uint32_t i = 0; i < slots; ++i)
    {
        put64(file, raw + (BIG_NAMES_RVA - BIG_RVA) + (static_cast<std::size_t>(i) * 8), BIG_FIRST_NAME);
        put64(file, raw + (bigIat(slots) - BIG_RVA) + (static_cast<std::size_t>(i) * 8), BIG_FIRST_NAME);
    }
    return file;
}

/// withBigImports()'s file mapped at its preferred base, every one of its @p slots filled with a pointer out of it.
Bytes mapBigImports(const Bytes& file, std::uint32_t slots)
{
    Bytes image = mapImage(file, PREFERRED_BASE);
    std::copy_n(file.begin() + IAT_RVA - RDATA_RVA + RDATA_RAW, IAT_SLOTS * 8, image.begin() + IAT_RVA); // no import's now
    image.insert(image.end(), file.begin() + RELOC_RAW + SECTION_SIZE, file.end());
    image.resize((image.size() + 0xFFF) & ~static_cast<std::size_t>(0xFFF));
    for (std::uint32_t i = 0; i < slots; ++i)
    {
        put64(image, bigIat(slots) + (static_cast<std::size_t>(i) * 8), 0x7FFA00000000ULL + (i * 16ULL));
    }
    return image;
}

} // namespace

TEST(PeImageMatchTest, AnImplausiblyLargeRelocationTableIsRefused)
{
    constexpr auto LIMIT = static_cast<std::uint32_t>(Platform::PeImage::MAX_RELOCATION_TABLE); // 16 MB, more under ASan (#5121)
    for (const auto& [size, refusedForSize] : {std::pair{LIMIT, false}, std::pair{LIMIT + 1U, true}})
    {
        SCOPED_TRACE(size);
        auto file = makeFile();
        directory(file, 5, RELOC_RVA, size); // past .reloc's end either way
        const auto result = compare(file, mapImage(file, RELOCATED_BASE), RELOCATED_BASE);
        EXPECT_EQ(result.verdict, Verdict::Unreadable) << result.why;
        EXPECT_EQ(result.why.contains("its relocation table is too large to check"), refusedForSize) << result.why;
    }
}

TEST(PeImageMatchTest, ManyImportsOfOneLongNameTableAreRefused)
{
    // The limit is a million (2^20) slots in all; here a table of 1 MB that each import names. Eight reach it exactly.
    constexpr std::uint32_t SLOTS = 131072;
    for (const auto& [descriptors, tooMany] : {std::pair{7U, false}, std::pair{8U, false}, std::pair{9U, true}})
    {
        SCOPED_TRACE(descriptors);
        const Bytes file = withBigImports(descriptors, SLOTS);
        const auto result = compare(file, mapBigImports(file, SLOTS), PREFERRED_BASE);
        EXPECT_EQ(result.verdict, tooMany ? Verdict::Unreadable : Verdict::Matches) << result.why;
        EXPECT_EQ(result.why.contains("too many imports"), tooMany) << result.why;
    }
}

TEST(PeImageMatchTest, AnImportWithoutSlotsIsFineOnceTheLimitIsReached)
{
    constexpr std::uint32_t SLOTS = 131072;
    Bytes file = withBigImports(9, SLOTS);
    // The ninth import's name table is the null that ends the others'.
    const std::size_t ninth = makeFile().size() + (std::size_t{8} * 20);
    put32(file, ninth, BIG_NAMES_RVA + (SLOTS * 8));
    const auto result = compare(file, mapBigImports(file, SLOTS), PREFERRED_BASE);
    EXPECT_EQ(result.verdict, Verdict::Matches) << result.why;
}

TEST(PeImageMatchTest, AnImplausiblyLargeImportTableIsNeverReadWhole)
{
    // Too many slots to check, in a file that says its import table is the whole section, over a megabyte.
    constexpr std::uint32_t SLOTS = 131072;
    Bytes file = withBigImports(9, SLOTS);
    directory(file, 1, BIG_RVA, bigIat(SLOTS) - BIG_RVA);
    const Bytes image = mapBigImports(file, SLOTS);
    std::size_t largest = 0;
    const ReadAt memory = [&](std::uint64_t offset, std::span<std::byte> out)
    {
        largest = std::max(largest, out.size());
        return reader(image)(offset, out);
    };
    const auto result = compareMappedImage(reader(file), file.size(), memory, PREFERRED_BASE);
    EXPECT_EQ(result.verdict, Verdict::Unreadable) << result.why;
    EXPECT_TRUE(result.why.contains("too many imports")) << result.why;
    EXPECT_LT(largest, std::size_t{256} * 1024);
}

TEST(PeImageMatchTest, ImportSlotsAreReadInBlocksAndEachIsChecked)
{
    constexpr std::uint32_t SLOTS = 20000; // 160 KB: more than two blocks
    const Bytes file = withBigImports(1, SLOTS);
    Bytes image = mapBigImports(file, SLOTS);
    std::size_t slotReads = 0;
    const ReadAt memory = [&](std::uint64_t offset, std::span<std::byte> out)
    {
        slotReads += offset >= bigIat(SLOTS) ? 1U : 0U;
        return reader(image)(offset, out);
    };
    const auto matching = compareMappedImage(reader(file), file.size(), memory, PREFERRED_BASE);
    EXPECT_EQ(matching.verdict, Verdict::Matches) << matching.why;
    EXPECT_LT(slotReads, 10U);
    // One slot pointed back into the image is found wherever it is: at each side of a block's end, and last.
    for (const std::uint32_t slot : {0U, 8191U, 8192U, 12345U, SLOTS - 1U})
    {
        SCOPED_TRACE(slot);
        Bytes redirected = image;
        const std::uint32_t rva = bigIat(SLOTS) + (slot * 8);
        put64(redirected, rva, PREFERRED_BASE + TEXT_RVA);
        const auto result = compare(file, redirected, PREFERRED_BASE);
        EXPECT_EQ(result.verdict, Verdict::Unreadable) << result.why;
        EXPECT_TRUE(result.why.contains(std::format("RVA 0x{:X}", rva))) << result.why;
    }
}

TEST(PeImageMatchTest, APseudoRelocationReadsAnyImportsSlot)
{
    // A second import, whose slots come before the first's.
    constexpr std::uint32_t SECOND_IAT_RVA = RDATA_RVA + 0x60;
    const auto build = [](std::uint32_t firstSym, std::uint32_t secondSym)
    {
        Bytes file = withPseudoRelocations(makeFile(), pseudoList({firstSym, PSEUDO_DATA_TARGET, 64, secondSym, PSEUDO_CODE_TARGET, 32}));
        directory(file, 1, IMPORTS_RVA, 60);
        const std::size_t second = rawOf(IMPORTS_RVA) + 20;
        put32(file, second, NAMES_RVA);
        put32(file, second + 12, RUNTIME_NAME_RVA);
        put32(file, second + 16, SECOND_IAT_RVA);
        return file;
    };
    for (const auto& [first, second] : {std::pair{SECOND_IAT_RVA, IAT_RVA + 8}, std::pair{IAT_RVA, SECOND_IAT_RVA + 8}})
    {
        const auto result = rewrittenAt(build(first, second), {PSEUDO_DATA_TARGET, PSEUDO_CODE_TARGET});
        EXPECT_EQ(result.verdict, Verdict::Matches) << std::hex << first << ": " << result.why;
    }
    // Before every slot, inside one, just past the last of each import's: no list starts there.
    for (const std::uint32_t sym : {SECOND_IAT_RVA - 8, SECOND_IAT_RVA + 4, SECOND_IAT_RVA + 16, IAT_RVA + 16})
    {
        const auto result = rewrittenAt(build(sym, IAT_RVA), {PSEUDO_DATA_TARGET});
        EXPECT_EQ(result.verdict, Verdict::Unreadable) << std::hex << sym << ": " << result.why;
    }
}

TEST(PeImageMatchTest, A64BitRelocationInA32BitImageIsRefused)
{
    // On a 4-byte import slot, applying it would write 8 bytes.
    Bytes file = makeIlOnlyFile();
    put32(file, OPTIONAL + 96 + 8, IMPORTS_RVA); // the import table, its names and its slot, in read-only data
    put32(file, OPTIONAL + 96 + (12 * 8), IAT_RVA);
    std::fill_n(file.begin() + RDATA_RAW, 0x100, std::byte{0});
    put32(file, rawOf(IMPORTS_RVA), NAMES_RVA);
    put32(file, rawOf(IMPORTS_RVA) + 12, RDATA_RVA + 0x100);
    put32(file, rawOf(IMPORTS_RVA) + 16, IAT_RVA);
    put32(file, rawOf(NAMES_RVA), RDATA_RVA + 0x120);
    put32(file, rawOf(IAT_RVA), RDATA_RVA + 0x120);
    put32(file, RELOC_RAW, RDATA_RVA);
    put16(file, RELOC_RAW + 8, relocEntry(10, IAT_RVA - RDATA_RVA));
    Bytes image(IMAGE_SIZE, std::byte{0});
    std::copy_n(file.begin(), HEADERS, image.begin());
    for (const std::uint32_t rva : {TEXT_RVA, RDATA_RVA, RELOC_RVA})
    {
        std::copy_n(file.begin() + static_cast<std::ptrdiff_t>(rawOf(rva)), SECTION_SIZE, image.begin() + rva);
    }
    const auto result = compare(file, image, IL_BASE + 0x10000);
    EXPECT_EQ(result.verdict, Verdict::Unreadable) << result.why;
    EXPECT_TRUE(result.why.contains("a relocation of a kind this can't apply")) << result.why;
}

// #4022 review: Windows hides a service's, the system's and another user's token from a standard session, so a hidden
// token in another session is Windows' refusal (checked as its file, with a note), and one in TaskSmack's own session is
// the process's own (unconfirmed).
TEST(ImageReadRefusalTest, WhoRefusedTheRead)
{
    using Platform::ReadRefusalEvidence;
    using Platform::readRefusedByPrivilege;
    EXPECT_FALSE(readRefusedByPrivilege(ReadRefusalEvidence{.tokenShowsPrivilege = std::nullopt, .theirSession = 1, .ourSession = 1}))
        << "same session, token hidden: the process refused itself";
    EXPECT_TRUE(readRefusedByPrivilege(ReadRefusalEvidence{.tokenShowsPrivilege = std::nullopt, .theirSession = 0, .ourSession = 1}))
        << "a service in session 0, token hidden";
    EXPECT_TRUE(readRefusedByPrivilege(ReadRefusalEvidence{.tokenShowsPrivilege = true, .theirSession = 1, .ourSession = 1}))
        << "another account, or a higher integrity level";
    EXPECT_FALSE(readRefusedByPrivilege(ReadRefusalEvidence{.tokenShowsPrivilege = false, .theirSession = 0, .ourSession = 1}))
        << "a readable token showing the same account decides, whatever the session";
    EXPECT_FALSE(
        readRefusedByPrivilege(ReadRefusalEvidence{.tokenShowsPrivilege = std::nullopt, .theirSession = std::nullopt, .ourSession = 1}))
        << "nothing readable is no evidence";
}
