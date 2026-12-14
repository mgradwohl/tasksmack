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
//   changes what runs). Over its raw data and on to the end of its last page, which Windows maps too (#5041): the
//   file's bytes (its raw data, rounded up to FileAlignment), then zeros, though not the zeros of a writable section. Where the image was
//   relocated, the file's bytes get the base relocations the loader applied (HIGHLOW and DIR64) first; the
//   relocation table must lie in a compared section, and duplicate, overlapping or section-crossing ones are refused.
//
// Skipped: only what the loader writes into the image: each import's and delay import's thunk slots (from the name
// tables, never the IAT directory's size), a delay import's module handle, the load configuration's function pointers
// and security cookie, and the TLS index. Never one in an executable section; a table they come from must itself be
// compared wherever a slot it names is in a compared section; and a skipped pointer slot must still hold its file's
// value (relocated) or point out of the image, as a resolved import does; a 64-bit image's load-configuration pointers
// into ntdll (where the caller says where ntdll is). One pointing back into the image is unreadable (a program may hook
// its own imports). Not caught: an import slot pointed at another module's code, which only the loader's own
// bookkeeping could tell apart.
//
// An ARM64X image's fixups, which its dynamic value relocation table lists, aren't skipped (#5042). Windows maps the
// image as its file is, or, for an emulated x64 process, with every fixup applied, which gives it another machine, entry
// point and load configuration. The machine in memory says which, and the image is compared with the file as it is or
// with the file changed by all of them. Unreadable when they can't be applied for certain: they overlap, they change where the
// sections or the fixups themselves are, or the file's sections share data. Once the emulated process runs, the loader
// has also filled the slots its ARM64X metadata names (the emulator's and ntdll's routines, and the auxiliary import
// table's, one beside each import slot): each must hold its file's value or point out of the image, as an import's does.
//
// Also skipped: what that table says of other kinds (x64 and ARM64 import control, x64 indirect-branch and
// switch-table fixups, function overrides) Windows may patch, byte range by byte range, in the
// headers and the code alike. The table and the load-configuration fields that place it must be compared. A patch over
// them, the header fields read here or the import tables is dropped: its bytes are compared, the other patches still hold, and a mismatch
// in a section is unreadable (#4927). One over the relocation table makes a relocated image unreadable. Not caught: a file changed only
// within those ranges (a few bytes at each patched call or fixup).
//
// And in an image that imports Cygwin's or MSYS2's runtime (cygwin1.dll, msys-2.0.dll), the bytes its pseudo-relocations
// name (#4988): the runtime rewrites references to imported data after loading, read-only data included. The list is
// found in the file's read-only data by its version 2 header and entries that read import slots, and must be the only
// one, in bytes compared as they are (no slot the loader fills, patch or base relocation); no entry may patch the
// list, a header field, a table read here (the dynamic relocation table too) or a skipped slot. A list that can't be found (version 1, or
// none) or read leaves a mismatch unreadable, not changed. Not caught: a file changed only at those targets.
//
// An "Any CPU" .NET image (PE32, IL-only, not 32BITREQUIRED, with no TLS, load configuration or delay imports) that a
// 64-bit process runs has its headers converted to PE32+ in memory by Windows (#5020): they are compared with the
// file's converted the same way (magic, optional header widened, directories and section table 16 bytes on), and
// everything else exactly; its loader neither relocates it nor fills its import slots, so nothing in it is skipped.
// A PE32 image whose headers read as PE32+ in memory without all of that still differs.
//
// Not compared, so refused as unreadable: a low-alignment image, and a 32-bit one without NX_COMPAT unless it was
// converted as above (a 64-bit process always has DEP, #5023), whose data can run. An image Windows may patch at places nothing here
// locates (hot patches, an ARM64X image's auxiliary delay-load table, or dynamic relocations this can't read: a kind it can't size, or a
// damaged table) is compared, but a mismatch there is reported as unreadable, not as a changed file. Not caught: writable data, and a
// process that rewrites its own pages to match the new file. A debugger's breakpoints, or a packer that decrypts its code, read as a
// mismatch: the result says the image in memory isn't its file's, never that the file was changed.
//
// What a file can make this read or hold is limited (#5051): past those limits (a relocation table over MAX_RELOCATION_TABLE, over about a
// million import slots in all) it is unreadable. They are several times the largest seen in real programs.
//
// Portable and with no Windows types, so it is tested on both platforms; the Windows image check supplies the two
// readers (WindowsImageFile.cpp).

#include <cstddef>
#include <cstdint>
#include <expected>
#include <functional>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace Platform::PeImage
{

// clang says it with __has_feature, GCC and MSVC with a macro of their own.
#if defined(__has_feature)
#if __has_feature(address_sanitizer)
#define TASKSMACK_PE_IMAGE_SANITIZED
#endif
#endif
#if defined(__SANITIZE_ADDRESS__) && !defined(TASKSMACK_PE_IMAGE_SANITIZED)
#define TASKSMACK_PE_IMAGE_SANITIZED
#endif

/// The largest base relocation table read: each 2 bytes of it may be a fixup, held in 16 (#5051). The largest of 27,000
/// installed programs and DLLs is 3.6 MB (Microsoft Office's msmdlocal.dll). More under AddressSanitizer, whose build of
/// the tests is over 16 MB and checks its own image (#5121); such a build is never shipped.
#ifdef TASKSMACK_PE_IMAGE_SANITIZED
inline constexpr std::uint64_t MAX_RELOCATION_TABLE = 64ULL * 1024U * 1024U;
#else
inline constexpr std::uint64_t MAX_RELOCATION_TABLE = 16ULL * 1024U * 1024U;
#endif
#undef TASKSMACK_PE_IMAGE_SANITIZED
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

/// [begin, end) in the process's address space.
struct AddressSpan
{
    std::uint64_t begin = 0;
    std::uint64_t end = 0;
};

/// Compares the image mapped at @p mappedBase, read through @p memory, with the file it was made from, @p fileSize
/// bytes read through @p file. @p loaderModule, where given (not empty), is ntdll's image in the process: a 64-bit
/// image's load-configuration pointers (the CFG and XFG routines) that aren't the file's own must point into it.
[[nodiscard]] Result compareMappedImage(
    const ReadAt& file, std::uint64_t fileSize, const ReadAt& memory, std::uint64_t mappedBase, AddressSpan loaderModule = {});

/// What compareMappedImage() reads from a file's dynamic value relocation table.
struct DynamicRelocationSummary
{
    bool declared = false;                                             ///< Its load configuration locates such a table
    std::vector<std::pair<std::uint64_t, std::size_t>> fixupsBySymbol; ///< Each entry's Symbol, and its fixups
    std::uint64_t skippedBytes = 0;                                    ///< The bytes they leave uncompared
};

/// The file's dynamic value relocations, as compareMappedImage() skips them; why it can't read them otherwise. For tests
/// and diagnostics.
[[nodiscard]] std::expected<DynamicRelocationSummary, std::string> readDynamicRelocations(const ReadAt& file, std::uint64_t fileSize);

} // namespace Platform::PeImage
