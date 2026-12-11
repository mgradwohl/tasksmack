/// @file test_PeImageMatch.cpp
/// @brief Platform::PeImage::compareMappedImage() (#4022): a running image is compared with its file, so a file
/// rewritten after the image was made from it (Process Herpaderping) is refused. On a synthetic PE32+ image, mapped
/// into a buffer as the loader maps it.

#include "Platform/ImageReadRefusal.h"
#include "Platform/PeImageMatch.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <optional>
#include <span>
#include <string>
#include <system_error>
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
    EXPECT_EQ(compare(file, mapImage(makeFile(), PREFERRED_BASE), PREFERRED_BASE).verdict, Verdict::Unreadable);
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

TEST(PeImageMatchTest, BytesArm64xFixupsPatchAreSkipped)
{
    const auto file = withArm64xFixups();
    auto image = mapImage(file, PREFERRED_BASE);
    put32(image, TEXT_RVA + 0x40, 0xDEADBEEFU);                                                   // the value fixup
    put32(image, TEXT_RVA + 0x60, static_cast<std::uint32_t>(get64(image, TEXT_RVA + 0x60) + 4)); // the delta
    std::fill_n(image.begin() + TEXT_RVA + 0x100, 8, std::byte{0});                               // the zero fill
    const auto result = compare(file, image, PREFERRED_BASE);
    EXPECT_EQ(result.verdict, Verdict::Matches) << result.why;

    const auto summary = Platform::PeImage::readDynamicRelocations(reader(file), file.size());
    ASSERT_TRUE(summary.has_value()) << summary.error();
    EXPECT_TRUE(summary->declared);
    ASSERT_EQ(summary->fixupsBySymbol.size(), 1U);
    EXPECT_EQ(summary->fixupsBySymbol[0], (std::pair<std::uint64_t, std::size_t>{SYMBOL_ARM64X, 3}));
    EXPECT_EQ(summary->skippedBytes, 4U + 4U + 8U);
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

TEST(PeImageMatchTest, AnArm64xFixupOfTheMachineFieldIsSkippedInTheHeaders)
{
    // The EC view of an ARM64X image gets another Machine: in the headers, which are compared too.
    const auto file = withDynamicRelocations(makeFile(), SYMBOL_ARM64X, {static_cast<std::uint16_t>(0x4000 | (NT + 4)), 0x0000}, 0);
    auto image = mapImage(file, PREFERRED_BASE);
    put16(image, NT + 4, 0xAA64);
    const auto result = compare(file, image, PREFERRED_BASE);
    EXPECT_EQ(result.verdict, Verdict::Matches) << result.why;
}

TEST(PeImageMatchTest, ADynamicFixupOverWhatSteersTheComparisonIsntSkipped)
{
    // A zero fill over NumberOfSections: the table is refused, so the headers' mismatch there is a change.
    const auto file = withDynamicRelocations(makeFile(), SYMBOL_ARM64X, {static_cast<std::uint16_t>(0x4000 | (NT + 6)), 0x0000}, 0);
    const auto summary = Platform::PeImage::readDynamicRelocations(reader(file), file.size());
    EXPECT_FALSE(summary.has_value());
    auto image = mapImage(file, PREFERRED_BASE);
    put16(image, NT + 6, 0);
    EXPECT_EQ(compare(file, image, PREFERRED_BASE).verdict, Verdict::Differs);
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
