#pragma once

// Whether a running process's image still matches the file it was mapped from (#4022, Process Herpaderping): the
// launcher writes the file after its image section is made, so the section keeps the original pages while the file
// on disk holds other bytes. The Signature and Publisher columns and Look up on VirusTotal read the file, so a file
// that no longer matches what runs is refused.
//
// Compared, from the file and from the image in memory:
// - the headers, byte for byte, except the optional header's ImageBase, which the loader rewrites when it relocates
//   the image;
// - every executable section that isn't writable, over its raw data (the smaller of SizeOfRawData and VirtualSize):
//   the code that runs. Where the image was relocated, the file's bytes get the same base relocations the loader
//   applied (HIGHLOW and DIR64) before they're compared. The import address table, which the loader fills in, is
//   skipped wherever it lies.
//
// Not compared: writable sections and read-only data, which the loader or the process itself writes (the IAT, the
// control-flow guard pointers, the security cookie). A payload must run, so it lives in executable pages, and those
// are compared; one that keeps the file's code and changes only data isn't caught. Nor is a process that rewrites
// its own executable pages to match the new file. A debugger's breakpoints in the code read as a mismatch.
//
// Portable and with no Windows types, so it is tested on both platforms; the Windows image check supplies the two
// readers (WindowsImageFile.cpp).

#include <cstddef>
#include <cstdint>
#include <functional>
#include <span>
#include <string>

namespace Platform::PeImage
{

/// Reads @p out.size() bytes at @p offset into @p out: a file offset, or an offset from the image's base in memory
/// (an RVA). False when they can't all be read.
using ReadAt = std::function<bool(std::uint64_t offset, std::span<std::byte> out)>;

enum class Verdict : std::uint8_t
{
    Matches,    ///< The headers and the code in memory are the file's
    Differs,    ///< They aren't: the file was changed after the image was made from it
    Unreadable, ///< They couldn't be compared (see Result::why)
};

struct Result
{
    Verdict verdict = Verdict::Unreadable;
    std::string why; ///< What differs, or why nothing could be compared; empty when they match
};

/// Compares the image mapped at @p mappedBase, read through @p memory, with the file it was made from, @p fileSize
/// bytes read through @p file.
[[nodiscard]] Result compareMappedImage(const ReadAt& file, std::uint64_t fileSize, const ReadAt& memory, std::uint64_t mappedBase);

} // namespace Platform::PeImage
