#pragma once

// The file a running process's image was mapped from, opened and held (#3861, #4021): the one Look up on VirusTotal
// hashes (WindowsProcessActions::imageSha256()) and the one the Signature and Publisher columns check
// (WindowsProcessProbe's signature worker). Not the file at QueryFullProcessImageNameW's path: that is the name at
// creation, and a running image can be renamed (its section shares delete) and another file put at the old name.
//
// GetMappedFileNameW at the image's entry point (ProcessImageInformation's TransferAddress) names the image's file as
// it is named now. That name is opened without FILE_SHARE_DELETE, so the file held can't be renamed or deleted while
// it is held, by Windows::openLocalNtFile() (WindowsLocalNtFile.h, #4482): NtCreateFile on the NT name itself, never
// through \\?\GLOBALROOT, with no junction or symlink on the way or at the name followed and identification-level
// security, so a link the process swaps in under its image's name can't make TaskSmack connect to a share; a network
// share's image, or one on a device TaskSmack can't tell is a local disk, isn't opened or read, and so isn't hashed or
// checked ("it isn't on a drive TaskSmack can check"). Then the image's name is read again, and the file at that name,
// opened the same way, must be the held one by identity (volume serial and file ID, never by name, so a short 8.3
// name's or another case's form of the same name matches), and the held file must have the image's size.
//
// A file rewritten after its image section was made (Process Herpaderping: the section keeps the original pages while
// the file on disk holds other bytes) is caught by comparing the image in memory with the file (#4022,
// Platform/PeImageMatch.h): the headers, and the code in every executable section that isn't writable, read at the
// image's base (VirtualQueryEx's AllocationBase at the entry point, which the kernel keeps and the process can't
// write). A mismatch refuses the image as changed after the process started; a comparison that can't be made refuses
// it as unconfirmed. What that can't rule out: a file that keeps the code and changes only data, a file changed only in
// the bytes its dynamic relocations say Windows may patch (a few at each patched call or ARM64X fixup), and a process
// that rewrites its own code pages to match the new file.
//
// What the mapping alone can't rule out is a process that maps another image where its own would be: it unmaps its
// image (or its parent does, while it is suspended), maps a signed decoy's image section at the same address, and pads
// its own exe to the decoy's size beforehand. The entry point then lies in the decoy's mapping, under the decoy's
// name, and the decoy's memory matches the decoy's file (#4075, measured). So once the file is held, Windows is asked
// whether it is the file the process's image section was made from (askWhetherImageFile(): ProcessImageFileMapping).
// The kernel answers from the section it created the process from and keeps for its life, which no mapping, PEB or
// name can change; a decoy is refused as another file. Windows can't always be asked: the question needs
// PROCESS_QUERY_INFORMATION on the process and FILE_EXECUTE on the file. For an image at its entry point, a refusal
// that Windows made (a process of another account or with more privilege, which TaskSmack can't ask unelevated; a
// file another account owns, such as a packaged app's under WindowsApps) leaves the binding as it was, with a note; a
// refusal the process or its user could have arranged (its own DACL, its own file's permissions) refuses the image.
//
// An image that isn't mapped at its entry point (a .NET Framework executable, or a native one relocated off a
// preferred base that was taken) is bound only by that answer (#4075). Its mapping is found from the PEB's
// ImageBaseAddress, which the process writes, so it is only a hint: the file under the mapping there is held and must
// be the process's image file by Windows' answer, or the image is refused, and the comparison with the image in memory
// is made at that mapping. A difference there refuses the image as unconfirmed, not as changed: .NET's loader rewrites
// the headers of a 32-bit IL-only (Any CPU) executable it runs as 64-bit, and the import slot in a 32-bit one's code
// can't be compared, so most 32-bit and Any CPU .NET Framework executables stay refused. A process can still point the hint at a mapping it
// made of its own file, which is the same file, and rewrite its pages there as anywhere (above). Without the answer (any refusal, Windows'
// included) such an image is refused, never looked for elsewhere (#4021, #4057): the name the process started with can hold any file (it
// renames its own exe away, copies a signed one to the old name and maps that decoy with
// LoadLibraryExW(LOAD_LIBRARY_AS_IMAGE_RESOURCE)), and the PEB and the process's own headers can't tell the two apart,
// because the process writes both. Then Look up on VirusTotal doesn't hash it, and the Signature and Publisher columns
// don't check it.

#ifdef _WIN32
// clang-format off
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h> // NOLINT(misc-include-cleaner) - umbrella header; symbols reside in sub-headers
// clang-format on

#include "WindowsHandles.h"
#include "WindowsLocalNtFile.h"
#include "WindowsNtQuery.h"

#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace Platform::Windows
{

// NOLINTBEGIN(misc-include-cleaner) - Win32 types come from windows.h sub-headers

/// The calls openProcessImageFile() makes: kernel32's and ntdll's, or a test's fakes.
/// CompareObjectHandles(), looked up in kernelbase.dll at run time (#4022): the SDK ships no import library for it.
/// Null where Windows lacks it (before Windows 10 1607), and then a reader handle isn't compared with the verified one.
using CompareObjectHandlesFn = BOOL(WINAPI*)(HANDLE first, HANDLE second);
[[nodiscard]] CompareObjectHandlesFn compareObjectHandlesFunction() noexcept;

struct ImageFileFunctions
{
    /// ntdll's NtQueryInformationProcess, for ProcessImageInformation (the entry point and the image's size).
    NtQueryInformationProcessFn ntQueryInformationProcess = nullptr;
    /// GetMappedFileNameW() (K32GetMappedFileNameW): the NT name of the file mapped at an address now.
    DWORD(WINAPI* getMappedFileName)(HANDLE process, LPVOID address, LPWSTR name, DWORD size) = nullptr;
    /// VirtualQueryEx(): whether the entry point is in an image mapping. Null: the entry point is taken as the image.
    SIZE_T(WINAPI* virtualQueryEx)(HANDLE process, LPCVOID address, PMEMORY_BASIC_INFORMATION info, SIZE_T size) = nullptr;
    /// GetExitCodeProcess(): whether a process whose image's name can't be read again has exited. Nullable.
    BOOL(WINAPI* getExitCodeProcess)(HANDLE process, LPDWORD exitCode) = nullptr;
    /// GetProcessInformation(), for ProcessProtectionLevelInfo: whether a process whose image can't be found is a
    /// protected one, so the refusal says so (#4057). Nullable: then it reads as not protected.
    BOOL(WINAPI* getProcessInformation)(HANDLE process, PROCESS_INFORMATION_CLASS infoClass, LPVOID info, DWORD size) = nullptr;
    /// ReadProcessMemory(): the image's headers and code, compared with its file's (#4022). Null, or virtualQueryEx null:
    /// not compared (tests' fakes; the system's calls always have both).
    BOOL(WINAPI* readProcessMemory)(HANDLE process, LPCVOID address, LPVOID buffer, SIZE_T size, SIZE_T* read) = nullptr;
    /// OpenProcess(): a second handle, with PROCESS_VM_READ, for the comparison, which the caller's handle (limited
    /// query access) can't read with. Null: the caller's handle is read with (tests' fakes).
    HANDLE(WINAPI* openProcess)(DWORD access, BOOL inherit, DWORD pid) = nullptr;
    /// CompareObjectHandles(): that the second handle is the caller's process, not one that took its PID since.
    BOOL(WINAPI* compareObjectHandles)(HANDLE first, HANDLE second) = nullptr;
    /// The calls the image's file is opened by its NT name with (Windows::openLocalNtFile(), #4482): the held file and
    /// the file under the image's name again. Without them nothing is opened, and the image reads as unreadable.
    LocalFileFunctions localFile{};
    /// ReOpenFile(): the held file again, for FILE_EXECUTE, which Windows' answer to whether it is the process's image
    /// file needs (#4075, askWhetherImageFile()). Null: Windows isn't asked (tests' fakes; the system's calls have it).
    HANDLE(WINAPI* reOpenFile)(HANDLE file, DWORD access, DWORD share, DWORD flags) = nullptr;
    /// Whether the file a handle is open on is owned by the account TaskSmack runs as (#4075): when its permissions
    /// keep TaskSmack from asking Windows, only a file another account owns is let through. Null: taken as owned by it.
    bool (*fileOwnedByUser)(HANDLE file) = nullptr;
};

/// Whether the file @p file is open on (with READ_CONTROL) is owned by the account TaskSmack runs as: its owner SID is
/// TaskSmack's token user (#4075). An owner that can't be read counts as TaskSmack's account. ImageFileFunctions'
/// fileOwnedByUser for the system's calls.
[[nodiscard]] bool fileOwnedByCurrentUser(HANDLE file);

/// Windows' answer to whether a held file is the one a process's image section was made from (#4075).
enum class ImageFileAnswer : std::uint8_t
{
    IsItsImage,   ///< It is: the kernel compared it with the process's own image section
    IsntItsImage, ///< It isn't: another file, whatever its name, content or mapping
    NotAsked,     ///< Windows couldn't be asked (KernelImageAnswer::why)
};

struct KernelImageAnswer
{
    ImageFileAnswer answer = ImageFileAnswer::NotAsked;
    /// Why Windows wasn't asked, beginning "its" or "the", or empty when it was (and when the calls aren't there).
    std::string why;
    /// Whether it wasn't asked because Windows refused it, not the process or the file's owner: the process runs as
    /// another account or with more privilege, the file's permissions were set by another account, or this Windows
    /// can't be asked. The process can choose none of these, unlike its own DACL or its own file's.
    bool windowsRefused = false;
};

/// Asks Windows whether @p file (open with GENERIC_READ) is the file @p process (PID @p pid, a handle with
/// PROCESS_QUERY_LIMITED_INFORMATION, already verified) was started from: NtQueryInformationProcess's
/// ProcessImageFileMapping (class 44), given the file reopened for FILE_EXECUTE, on a second handle to the process
/// with PROCESS_QUERY_INFORMATION. The kernel compares the file with the image section the process was created from
/// and keeps for its life, which nothing in the process (its PEB, its memory, its mappings) and no name can change:
/// the answer is the same wherever the image is mapped, or whether it is mapped at all.
[[nodiscard]] KernelImageAnswer askWhetherImageFile(const ImageFileFunctions& fns, HANDLE process, std::int32_t pid, HANDLE file);

/// The system's calls.
[[nodiscard]] ImageFileFunctions systemImageFileFunctions() noexcept;

/// Whether @p process is a protected process (or a PPL), by fns.getProcessInformation's ProcessProtectionLevelInfo.
/// No call, or a failed one, reads as not protected.
[[nodiscard]] bool isProtectedProcess(const ImageFileFunctions& fns, HANDLE process);

/// A file's identity: its volume's serial and its file ID, the 128-bit one (FileIdInfo, which ReFS needs) or, where
/// the file system has none, the 64-bit index (GetFileInformationByHandle, as FAT and some redirectors answer).
struct FileIdentity
{
    ULONGLONG volume = 0;
    FILE_ID_128 id{};

    [[nodiscard]] bool operator==(const FileIdentity& other) const noexcept;
};

/// @p file's identity, or nullopt when neither call answers.
[[nodiscard]] std::optional<FileIdentity> fileIdentity(HANDLE file);

/// The file a process's image was mapped from, held (openProcessImageFile()).
struct HeldImageFile
{
    UniqueHandle file;
    /// Empty when its image in memory was compared with it (#4022) and Windows confirmed it as the process's image
    /// file (#4075); else what wasn't done, beginning "its": Windows refused TaskSmack the read access the comparison
    /// needs, or the question (a process of another user or an elevated one, when TaskSmack isn't elevated; a file
    /// another account owns). The file is still the one the image is mapped from at its entry point, checked by name
    /// and identity, and is used as before.
    std::string notCompared;
};

/// The file @p process's image was mapped from (see the top of this file), open for GENERIC_READ and shared for read
/// only, or why not. @p process is a handle with PROCESS_QUERY_LIMITED_INFORMATION, already checked to be the
/// process meant (Windows::openProcessVerified()); @p pid names it in the messages. An image that isn't at its entry
/// point is bound only when Windows confirms its file (see the top of this file), and a protected process's is
/// refused, saying so. @p notDone (may be empty) ends a refusal that says what wasn't done with the file ("it wasn't
/// hashed").
[[nodiscard]] std::expected<HeldImageFile, std::string>
openProcessImageFile(const ImageFileFunctions& fns, HANDLE process, std::int32_t pid, std::string_view notDone);

/// The name @p file has now (GetFinalPathNameByHandleW): a drive-letter path where its volume has one, else its NT
/// name under \\?\GLOBALROOT. Empty when it can't be read. While the file is held without FILE_SHARE_DELETE (as
/// openProcessImageFile() holds it) it can't be renamed, so the name stays its.
[[nodiscard]] std::wstring heldFileName(HANDLE file);

/// The CompanyName in the version info block @p block (VS_VERSIONINFO, as GetFileVersionInfoW or
/// heldFilePublisher() reads it), in the first of its translations that names one, else in US English's Unicode
/// or Windows-1252 table. Empty when it names none. @p block is read with VerQueryValueW, so it is given room after
/// the block (GetFileVersionInfoSizeW's). Nothing outside @p block is read, whatever length a node declares (#4057).
[[nodiscard]] std::string versionInfoCompanyName(std::span<BYTE> block);

/// The publisher (the version info's CompanyName) of the file @p file is open on (GENERIC_READ), read through that
/// handle and never by a name (#4057): a read-only data mapping of the file, its PE resource directory walked to
/// RT_VERSION (Windows::findVersionResource(), every offset checked against the file), and versionInfoCompanyName().
/// So a drive letter or subst that points elsewhere by the time a name is opened, or a language .mui beside the
/// file, can't supply it. Empty when the file names none, isn't a PE file, or can't be mapped or read.
[[nodiscard]] std::string heldFilePublisher(HANDLE file);

// NOLINTEND(misc-include-cleaner)

} // namespace Platform::Windows

#endif // _WIN32
