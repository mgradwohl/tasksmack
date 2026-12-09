#pragma once

// Whether a running process's image still matches the file it was mapped from (#4022, Process Herpaderping): the
// launcher writes the file after its image section is made, so the section keeps the original pages while the file
// on disk holds other bytes. The Signature and Publisher columns and Look up on VirusTotal read the file, so a file
// that no longer matches what runs is refused.
//
// Compared, from the file and from the image in memory:
// - the headers, section table included, byte for byte, except the optional header's ImageBase, which the loader
//   rewrites when it relocates the image. The headers must hold the section table and every field read from them;
// - every section the process can't write without changing its protection: each one that is executable, writable or
//   not, and each read-only one (read-only data holds import names, TLS callbacks and the manifest, any of which
//   changes what runs). Over its raw data (the smaller of SizeOfRawData and VirtualSize). Where the image was
//   relocated, the file's bytes get the base relocations the loader applied (HIGHLOW and DIR64) first; the
//   relocation table must lie in a compared section, and duplicate, overlapping or section-crossing ones are refused.
//
// Skipped: only what the loader writes into the image: each import's and delay import's thunk slots (from the name
// tables, never the IAT directory's size), a delay import's module handle, the load configuration's function pointers
// and security cookie, and the TLS index. Never one in an executable section; a table they come from must itself be
// compared wherever a slot it names is in a compared section; and a skipped pointer slot must still hold its file's
// value (relocated) or point out of the image, as a resolved import or ntdll's CFG routine does. One pointing elsewhere
// into the image is a mismatch. (Not caught: a slot pointed at another module's code, which only the loader's own
// bookkeeping could tell apart.)
//
// Not compared, so refused as unreadable: a low-alignment image and a 32-bit one without NX_COMPAT, whose data can
// run. An image Windows may patch itself (dynamic relocations, hot patches) is compared, but a mismatch there is
// reported as unreadable, not as a changed file. Not caught: writable data, and a process that rewrites its own pages
// to match the new file. A debugger's breakpoints, or a packer that decrypts its code, read as a mismatch: the result
// says the image in memory isn't its file's, never that the file was changed.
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
    Differs,    ///< They aren't: the file isn't the image that runs (rewritten, or the image patched in memory)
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
