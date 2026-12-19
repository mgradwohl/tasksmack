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
// that rewrites its own code pages to match the new file. The comparison, the hash and the signature check read the held
// file in turn; nothing can write it in between, not even a writable view mapped before it was opened, which makes the
// open fail instead (#4986, measured: see openProcessImageFile()).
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
// packaged app, whose file under WindowsApps the user may read but not run) leaves the binding as it was, with a note,
// but only when the held file is also the file at the name the kernel recorded when it created the process
// (ProcessImageFileName, which a rename doesn't change) and TaskSmack's user couldn't have put it there: none of the
// file and the folders from the volume's root down is the user's to change, and each is owned by TrustedInstaller,
// LocalSystem or Administrators; each folder is opened relative to the one above it, the file relative to its folder (a
// folder the user may not open at all, WindowsApps, passes only when every change to it is refused when tried). A
// same-user process can hide its token in another session, lock a file of its own, or rename its exe away and put
// another file at its name, but can't do that with a file in System32, Program Files or WindowsApps. The owner then
// decides whether the location is confirmed, not whether the image binds (#5239): with every owner TrustedInstaller or
// LocalSystem it is; with Administrators anywhere (a vendor's folder an elevated installer made, C:\Program Files\NVIDIA
// Corporation) it isn't, since an elevated process of TaskSmack's own user makes what Administrators own too, and the
// signature and publisher are read and shown as "location not confirmed" (HeldImageFile::locationConfirmed). A folder
// the user may not open isn't confirmed either: its owner can't be read. Except the system volume's
// %ProgramFiles%\WindowsApps, where packaged apps live, which TrustedInstaller owns and only the AppX deployment service
// writes (#5290): it counts as Windows' when the process is packaged and the folder under it on the way is its own
// package's install folder, by identity (the folder GetPackagePathByFullName names, opened as the walk opens one), and
// its parent is %ProgramFiles% by identity. Any other owner, the user's own included, refuses the image. The process's own DACL refuses the
// image. Without the calls to ask at all, every image is refused.
//
// The mapping taken as the image, at the entry point or the PEB's hint, must also be mapped as Windows maps a program
// (AllocationProtect PAGE_EXECUTE_WRITECOPY, as every executable image on a measured machine was): a decoy mapped as
// a resource (LoadLibraryExW(LOAD_LIBRARY_AS_IMAGE_RESOURCE), SEC_IMAGE_NO_EXECUTE) isn't taken. This doesn't prove the
// mapping's file may be run: a SEC_IMAGE section with PAGE_READONLY can be made from a file opened for reading only,
// and its view reads PAGE_EXECUTE_WRITECOPY too (measured, #4075), which is why a kept binding needs the checks above.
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

#include "Platform/ImageReadRefusal.h"
#include "Platform/PeImageMatch.h"
#include "WindowsHandles.h"
#include "WindowsImageSignature.h"
#include "WindowsLocalNtFile.h"
#include "WindowsNtQuery.h"

#include <cstddef>
#include <cstdint>
#include <expected>
#include <list>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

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
    /// file needs (#4075, askWhetherImageFile()). Null: Windows can't be asked, and the image is refused.
    HANDLE(WINAPI* reOpenFile)(HANDLE file, DWORD access, DWORD share, DWORD flags) = nullptr;
    /// Who could have changed a file or folder on the way to the name a process was started from, so put another file
    /// there (#4075, whoCouldHavePlaced()): an image whose binding is kept without Windows' answer must be at a name
    /// TaskSmack's account couldn't have, and is confirmed only where Windows placed everything (#5239). Given the
    /// walk's one token (#5241). Null: taken as one TaskSmack's account could have (PlacedBy::User).
    PlacedBy (*whoCouldHavePlaced)(HANDLE object, PlacedObject kind, PlacementToken& token) = nullptr;
    /// GetPackageFullName(): whether the process is a packaged app (#4075), which only words why Windows couldn't be
    /// asked. Null: taken as not packaged.
    LONG(WINAPI* getPackageFullName)(HANDLE process, UINT32* length, PWSTR name) = nullptr;
    /// What TaskSmack can learn about a process that refused it access (Platform/ImageReadRefusal.h): its token and
    /// session against TaskSmack's. Null: read from the process (tests' fakes replace it).
    ReadRefusalEvidence (*refusalEvidence)(HANDLE process, std::int32_t pid) = nullptr;
    /// What makes the token a walk down the name a process was started from checks each step's rights with (#5241,
    /// PlacementToken), at most once a walk. Null: identificationToken().
    PlacementToken::Make identificationToken = nullptr;
    /// ReadFile(), for the held file's side of the comparison with the image in memory (#4022). Null: kernel32's.
    BOOL(WINAPI* readFile)(HANDLE file, LPVOID buffer, DWORD size, LPDWORD read, LPOVERLAPPED overlapped) = nullptr;
    /// The NT name of the install folder of @p process's package (#5290, packageInstallFolder()), which confirms a
    /// WindowsApps image under it; nullopt for a process with no package, or one whose folder can't be read. Null:
    /// none is looked up, and a WindowsApps image stays not confirmed.
    std::optional<std::wstring> (*packageInstallFolder)(HANDLE process) = nullptr;
    /// The NT name of %ProgramFiles% on the system volume (#5290, programFilesFolder()), the WindowsApps folder's
    /// parent; nullopt when it can't be read. Null: a WindowsApps image stays not confirmed.
    std::optional<std::wstring> (*programFilesFolder)() = nullptr;
};

/// @p path, a Win32 path on a drive ("C:\Program Files"), as an NT name on the system volume
/// ("\Device\HarddiskVolume3\Program Files", #5290), given @p systemDirectory (GetSystemDirectoryW's
/// "C:\WINDOWS\system32") and @p ntdllName, the NT name the kernel mapped this process's ntdll.dll from: the system
/// volume's device is the one ntdll is on, and @p path's drive must be the system folder's. No drive letter is ever
/// looked up, so a drive the user redefined for its own logon session can't change the answer. nullopt when @p path
/// isn't a plain path on that drive ("D:\...", a share's, "\\?\..."), or ntdll's name isn't the system folder's.
[[nodiscard]] std::optional<std::wstring>
systemVolumeNtName(std::wstring_view path, std::wstring_view systemDirectory, std::wstring_view ntdllName);

/// The system folder (@p systemDirectory, GetSystemDirectoryW's "C:\WINDOWS\system32") as an NT name on the system
/// volume ("\Device\HarddiskVolume3\WINDOWS\system32", #5346): systemVolumeNtName() of it, so the owner inference
/// and the image-file check share one rule and no drive letter is looked up. nullopt when @p ntdllName isn't the
/// system folder's ntdll.dll or the folder isn't a plain path on a drive.
[[nodiscard]] std::optional<std::wstring> systemDirectoryNtName(std::wstring_view systemDirectory, std::wstring_view ntdllName);

/// systemDirectoryNtName() with this system's folder and this process's ntdll.dll; nullopt when either can't be read.
[[nodiscard]] std::optional<std::wstring> systemDirectoryNtName();

/// The system's answer for ImageFileFunctions::packageInstallFolder (#5290): GetPackageFullName() on @p process
/// (PROCESS_QUERY_LIMITED_INFORMATION is enough; APPMODEL_ERROR_NO_PACKAGE for an unpackaged one), then
/// GetPackagePathByFullName(), the package's install folder, as an NT name by systemVolumeNtName(). nullopt for a
/// process with no package, a failed call, or a folder off the system volume.
[[nodiscard]] std::optional<std::wstring> packageInstallFolder(HANDLE process);

/// The system's answer for ImageFileFunctions::programFilesFolder (#5290): SHGetKnownFolderPath(FOLDERID_ProgramFiles),
/// never the environment, as an NT name by systemVolumeNtName(). nullopt when it can't be read.
[[nodiscard]] std::optional<std::wstring> programFilesFolder();

/// TaskSmack's own token, duplicated at identification level for AccessCheck, or a null handle when it can't be.
[[nodiscard]] UniqueHandle identificationToken();

/// Whether @p owner (a file's or folder's) is one TaskSmack's user can't have set or be: LocalSystem or NT SERVICE\
/// TrustedInstaller, which own what Windows and its installers put in System32, Program Files and WindowsApps (#4075).
/// This decides whether a kept binding's location is confirmed, not whether it is kept (#5239): any other owner,
/// Administrators included (what an elevated process of the user's creates is theirs), isn't one, and only
/// Administrators (ownerIsAdministrators()) is still bound, as not confirmed.
[[nodiscard]] bool ownerKeepsBinding(PSID owner) noexcept;

/// Whether @p owner is BUILTIN\Administrators, which owns what an elevated installer makes (C:\Program Files\NVIDIA
/// Corporation, \Google, a game launcher's folder) and what an elevated process of TaskSmack's own user makes (#5239).
[[nodiscard]] bool ownerIsAdministrators(PSID owner) noexcept;

/// Who could have changed @p object (a handle with READ_CONTROL), as @p kind, so put another file where an image's file
/// is (#4075, #5239). PlacedBy::User when an AccessCheck of its security descriptor (integrity label included) with
/// TaskSmack's token grants a file WRITE_DAC, WRITE_OWNER, FILE_WRITE_DATA or DELETE; a folder FILE_ADD_FILE,
/// FILE_ADD_SUBDIRECTORY, FILE_DELETE_CHILD, WRITE_DAC, WRITE_OWNER or DELETE; or a volume's root FILE_ADD_FILE,
/// FILE_DELETE_CHILD, WRITE_DAC or WRITE_OWNER (FILE_ADD_SUBDIRECTORY there is every user's on a system drive, and adds
/// a name without replacing one); when its owner is neither one ownerKeepsBinding() accepts nor Administrators; or when
/// anything can't be read. Otherwise PlacedBy::Windows for an owner ownerKeepsBinding() accepts, and
/// PlacedBy::Administrators for Administrators. ImageFileFunctions' whoCouldHavePlaced for the system's calls. The
/// descriptor and its owner are read first: @p token is made only for an AccessCheck (#5241).
[[nodiscard]] PlacedBy whoCouldHavePlaced(HANDLE object, PlacedObject kind, PlacementToken& token);

/// The rights whoCouldHavePlaced() answers PlacedBy::User for @p kind for, any one of them granted to TaskSmack's token.
[[nodiscard]] std::span<const DWORD> changeRights(PlacedObject kind) noexcept;
/// Whether @p process (PROCESS_QUERY_LIMITED_INFORMATION) runs with a package identity, by fns.getPackageFullName.
/// No call, or no package, answers false.
[[nodiscard]] bool isPackagedProcess(const ImageFileFunctions& fns, HANDLE process);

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
    /// Why Windows wasn't asked, in words to follow "couldn't be confirmed (", or empty when it was.
    std::string why;
    /// Whether it wasn't asked for a reason the process can't give itself from inside: it runs as another account or
    /// with more privilege (by its token, or, when the token is hidden too, by its session), its file may be read but
    /// not run (a packaged app's), or this Windows can't be asked. Each can still be arranged by a process of
    /// TaskSmack's user (a hidden token in a session-0 task, a file it locked, a decoy mapped from another's file), so
    /// openProcessImageFile() keeps an image's binding only when the file at the name the kernel recorded when the
    /// process was created is the held file and one TaskSmack's user couldn't have put there (whoCouldHavePlaced()).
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

/// The bytes the comparison with the image in memory read from image files (#5241), so N processes of one file (a
/// dozen svchost.exe, an Electron app's fifteen) read the file's side once and only their memory each time. Kept per
/// file by its whole stamp (WindowsSignature::FileStamp: file ID, ChangeTime, size and change-journal USN, read through
/// the held handle, as the signature cache keys its answers): a file changed in any way since, or another file in its
/// place, is read again, and its old bytes are dropped. A file whose stamp can't be read, or that has no file ID, isn't
/// kept. The bytes are the file's own, in BLOCK_BYTES blocks, served to the comparison exactly as reading the file
/// would have, so every answer it gives, a refusal or a match, is the one it gave reading the file.
///
/// Bounded by maxBytes in all, least recently used file dropped first; a file larger than that alone keeps what fits
/// and reads the rest from the file each time. At most MAX_FILES files. Unsynchronized: the signature worker keeps one
/// on its thread and empties it when its queue does (WindowsSignatureCheck.cpp), so its memory is held only while it
/// works through a batch.
class ImageFileCache
{
  public:
    using Stamp = std::optional<WindowsSignature::FileStamp> (*)(HANDLE file);

    static constexpr std::size_t BLOCK_BYTES = std::size_t{1024} * 1024U;
    static constexpr std::size_t DEFAULT_MAX_BYTES = std::size_t{64} * 1024U * 1024U;
    static constexpr std::size_t MAX_FILES = 16;

    /// @p stamp reads a held file's stamp (readFileStamp() for the system's); null keeps nothing.
    explicit ImageFileCache(Stamp stamp, std::size_t maxBytes = DEFAULT_MAX_BYTES) : m_Stamp(stamp), m_MaxBytes(maxBytes)
    {}

    /// The reader the comparison reads @p file (held, so nothing writes it meanwhile; @p fileSize bytes) through:
    /// from the blocks kept for its stamp, else through @p direct, and what it reads is kept. Just @p direct when the
    /// file's stamp can't be read or names no file ID. Valid until the next reader() or clear().
    [[nodiscard]] PeImage::ReadAt reader(HANDLE file, std::uint64_t fileSize, PeImage::ReadAt direct);

    /// Drops every file's bytes.
    void clear() noexcept;

    /// The bytes kept, of every file.
    [[nodiscard]] std::size_t bytes() const noexcept
    {
        return m_Bytes;
    }
    /// The files kept.
    [[nodiscard]] std::size_t files() const noexcept
    {
        return m_Files.size();
    }

  private:
    struct File
    {
        WindowsSignature::FileStamp stamp;
        std::unordered_map<std::uint64_t, std::vector<std::byte>> blocks; ///< By block index (offset / BLOCK_BYTES)
        std::size_t bytes = 0;
    };
    using Files = std::list<File>; ///< Most recently used first

    /// Reads @p out at @p offset of the file @p at holds (@p fileSize bytes), from its blocks or through @p direct.
    [[nodiscard]] bool
    read(const Files::iterator& at, std::uint64_t fileSize, const PeImage::ReadAt& direct, std::uint64_t offset, std::span<std::byte> out);
    /// Makes room for @p wanted more bytes by dropping the least recently used files but @p keep: false when there
    /// still isn't room.
    [[nodiscard]] bool makeRoom(const Files::const_iterator& keep, std::size_t wanted);

    Stamp m_Stamp;
    std::size_t m_MaxBytes;
    Files m_Files;
    std::size_t m_Bytes = 0;
};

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
    /// False when the binding was kept without Windows' answer and an administrator, not Windows, owns the file or a
    /// folder on the way to the name the process was started from, or a folder there TaskSmack can't open has an owner
    /// it couldn't read (PlacedBy::Administrators, #5239): TaskSmack's account couldn't change any of it, but an
    /// elevated process of its user could have put the file there. The signature and publisher are still read, and the
    /// file hashed, but shown as "location not confirmed". The one folder TaskSmack can't open that counts as Windows'
    /// is the system volume's %ProgramFiles%\WindowsApps, for a packaged process whose image is under its own
    /// package's install folder there (#5290).
    bool locationConfirmed = true;
};

/// The file @p process's image was mapped from (see the top of this file), open for GENERIC_READ and shared for read
/// only, or why not. @p process is a handle with PROCESS_QUERY_LIMITED_INFORMATION, already checked to be the
/// process meant (Windows::openProcessVerified()); @p pid names it in the messages. An image that isn't at its entry
/// point is bound only when Windows confirms its file (see the top of this file), and a protected process's is
/// refused, saying so. @p notDone (may be empty) ends a refusal that says what wasn't done with the file ("it wasn't
/// hashed"). @p cache (nullable) serves the file's side of the comparison with the image in memory when it has read
/// the same file at the same stamp before (#5241); the image's memory is read every time.
[[nodiscard]] std::expected<HeldImageFile, std::string> openProcessImageFile(
    const ImageFileFunctions& fns, HANDLE process, std::int32_t pid, std::string_view notDone, ImageFileCache* cache = nullptr);

/// The name @p file has now (GetFinalPathNameByHandleW): a drive-letter path where its volume has one, else its NT
/// name under \\?\GLOBALROOT. Empty when it can't be read. While the file is held without FILE_SHARE_DELETE (as
/// openProcessImageFile() holds it) it can't be renamed, so the name stays its.
[[nodiscard]] std::wstring heldFileName(HANDLE file);

/// The string @p key (CompanyName, FileDescription) in the version info block @p block (VS_VERSIONINFO, as
/// GetFileVersionInfoW or heldFilePublisher() reads it), in the first of its translations that has it, else in US
/// English's Unicode or Windows-1252 table; trailing spaces dropped, and one of nothing but spaces isn't one. Empty
/// when no table has it. @p block is read with VerQueryValueW, so it is given room after the block
/// (GetFileVersionInfoSizeW's). Nothing outside @p block is read, whatever length a node declares (#4057). The one
/// reader of these strings: the publisher, the Startup page and the drivers all use it (#4376).
[[nodiscard]] std::string versionInfoString(std::span<BYTE> block, std::wstring_view key);

/// The publisher (the version info's CompanyName) of the file @p file is open on (GENERIC_READ), read through that
/// handle and never by a name (#4057): a read-only data mapping of the file, its PE resource directory walked to
/// RT_VERSION (Windows::findVersionResource(), every offset checked against the file), and versionInfoString().
/// So a drive letter or subst that points elsewhere by the time a name is opened, or a language .mui beside the
/// file, can't supply it. Empty when the file names none, isn't a PE file, or can't be mapped or read.
[[nodiscard]] std::string heldFilePublisher(HANDLE file);

// NOLINTEND(misc-include-cleaner)

} // namespace Platform::Windows

#endif // _WIN32
