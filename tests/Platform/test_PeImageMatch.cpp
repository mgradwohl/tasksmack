/// @file test_PeImageMatch.cpp
/// @brief Platform::PeImage::compareMappedImage() (#4022): a running image is compared with its file, so a file
/// rewritten after the image was made from it (Process Herpaderping) is refused. On a synthetic PE32+ image, mapped
/// into a buffer as the loader maps it.

#include "Platform/PeImageMatch.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <span>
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
constexpr std::uint32_t DATA_RVA = 0x2000;
constexpr std::uint32_t DATA_RAW = 0x600;
constexpr std::uint32_t RELOC_RVA = 0x3000;
constexpr std::uint32_t RELOC_RAW = 0x800;
constexpr std::uint32_t SECTION_SIZE = 0x200;
constexpr std::uint32_t IMAGE_SIZE = 0x4000;
constexpr std::uint32_t NT = 0x80;
constexpr std::uint32_t OPTIONAL = NT + 4 + 20;
constexpr std::uint32_t FIXUP_RVA = TEXT_RVA + 0x10; // a DIR64 in the code
constexpr std::uint32_t IAT_RVA = TEXT_RVA + 0x100;  // the import address table, in the code section here
constexpr std::uint32_t IAT_SIZE = 16;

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
    const std::size_t at = OPTIONAL + 240 + (static_cast<std::size_t>(index) * 40);
    put32(file, at + 8, SECTION_SIZE); // VirtualSize
    put32(file, at + 12, rva);
    put32(file, at + 16, SECTION_SIZE); // SizeOfRawData
    put32(file, at + 20, raw);
    put32(file, at + 36, characteristics);
}

/// A PE32+ file: code (with a DIR64 fixup and the IAT), writable data, and relocations. @p relocationType is the
/// fixup's type (10 = DIR64).
std::vector<std::byte> makeFile(std::uint16_t relocationType = 10)
{
    std::vector<std::byte> file(RELOC_RAW + SECTION_SIZE, std::byte{0});
    file[0] = std::byte{'M'};
    file[1] = std::byte{'Z'};
    put32(file, 0x3C, NT);
    put32(file, NT, 0x00004550U);
    put16(file, NT + 4, 0x8664);     // Machine
    put16(file, NT + 6, 3);          // NumberOfSections
    put32(file, NT + 8, 0x5F5E100U); // TimeDateStamp
    put16(file, NT + 20, 240);       // SizeOfOptionalHeader
    put16(file, OPTIONAL, 0x20B);    // PE32+
    put64(file, OPTIONAL + 24, PREFERRED_BASE);
    put32(file, OPTIONAL + 56, IMAGE_SIZE);
    put32(file, OPTIONAL + 60, HEADERS);
    put32(file, OPTIONAL + 108, 16); // NumberOfRvaAndSizes
    put32(file, OPTIONAL + 112 + (5 * 8), RELOC_RVA);
    put32(file, OPTIONAL + 112 + (5 * 8) + 4, 12);
    put32(file, OPTIONAL + 112 + (12 * 8), IAT_RVA);
    put32(file, OPTIONAL + 112 + (12 * 8) + 4, IAT_SIZE);
    section(file, 0, TEXT_RVA, TEXT_RAW, 0x60000020U);   // code, execute, read
    section(file, 1, DATA_RVA, DATA_RAW, 0xC0000040U);   // data, read, write
    section(file, 2, RELOC_RVA, RELOC_RAW, 0x42000040U); // relocations, read, discardable
    for (std::uint32_t i = 0; i < SECTION_SIZE; ++i)
    {
        file[TEXT_RAW + i] = static_cast<std::byte>(((i * 7U) + 3U) & 0xFFU);
        file[DATA_RAW + i] = static_cast<std::byte>(i & 0xFFU);
    }
    put64(file, TEXT_RAW + (FIXUP_RVA - TEXT_RVA), PREFERRED_BASE + 0x1234);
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
    std::copy_n(file.begin() + TEXT_RAW, SECTION_SIZE, image.begin() + TEXT_RVA);
    std::copy_n(file.begin() + DATA_RAW, SECTION_SIZE, image.begin() + DATA_RVA);
    std::copy_n(file.begin() + RELOC_RAW, SECTION_SIZE, image.begin() + RELOC_RVA);
    const std::uint64_t delta = base - PREFERRED_BASE;
    put64(image, OPTIONAL + 24, base);
    put64(image, FIXUP_RVA, get64(image, FIXUP_RVA) + delta);
    for (std::uint32_t i = 0; i < IAT_SIZE; ++i)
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
    // The IAT (here in the code section) is filled in; a writable section may hold anything by now.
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
