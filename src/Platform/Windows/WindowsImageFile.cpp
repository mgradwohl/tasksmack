#include "WindowsImageFile.h"

#include "OrdinalCase.h"
#include "Platform/ImageReadRefusal.h"
#include "Platform/PeImageMatch.h"
#include "WinString.h"
#include "WindowsCoTaskMem.h"
#include "WindowsHandles.h"
#include "WindowsHeldFileVersion.h"
#include "WindowsLocalNtFile.h"
#include "WindowsNtQuery.h"
#include "WindowsProcAddress.h"

// clang-format off
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h> // NOLINT(misc-include-cleaner) - umbrella header; symbols reside in sub-headers
#include <aclapi.h>   // GetSecurityInfo (whoCouldHavePlaced())
#include <appmodel.h> // GetPackageFullName, GetPackagePathByFullName (isPackagedProcess(), packageInstallFolder())
#include <psapi.h>    // GetMappedFileNameW (K32GetMappedFileNameW, in kernel32)
#include <shlobj.h>   // SHGetKnownFolderPath (programFilesFolder())
#include <winternl.h> // PROCESS_BASIC_INFORMATION (the PEB's address, #4075)
#include <winver.h>   // VerQueryValueW
// clang-format on

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <cwchar>
#include <expected>
#include <format>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Platform::Windows
{

// NOLINTBEGIN(misc-include-cleaner) - Windows APIs; Win32 types come from windows.h sub-headers

CompareObjectHandlesFn compareObjectHandlesFunction() noexcept
{
    // kernelbase.dll is in every process from Windows 7 on, so it's never loaded here, only found.
    static const auto compare = getProcAddress<CompareObjectHandlesFn>(GetModuleHandleW(L"kernelbase.dll"), "CompareObjectHandles");
    return compare;
}
namespace
{

/// Win32 error @p error as the system words it.
[[nodiscard]] std::string describe(DWORD error)
{
    return Platform::WinString::win32ErrorText(error);
}

/// SECTION_IMAGE_INFORMATION, which NtQueryInformationProcess's ProcessImageInformation (class 37) fills from the
/// image section the process was created from (#3861); winternl.h has neither. Only TransferAddress (the entry
/// point, in the process's address space, so inside its mapped image) and ImageFileSize are read.
struct SectionImageInformation
{
    void* TransferAddress = nullptr;
    ULONG ZeroBits = 0;
    SIZE_T MaximumStackSize = 0;
    SIZE_T CommittedStackSize = 0;
    ULONG SubSystemType = 0;
    ULONG SubSystemVersion = 0;
    ULONG OperatingSystemVersion = 0;
    USHORT ImageCharacteristics = 0;
    USHORT DllCharacteristics = 0;
    USHORT Machine = 0;
    BOOLEAN ImageContainsCode = 0;
    UCHAR ImageFlags = 0;
    ULONG LoaderFlags = 0;
    ULONG ImageFileSize = 0;
    ULONG CheckSum = 0;
};
static_assert(sizeof(void*) != 8 || sizeof(SectionImageInformation) == 64, "ntdll's 64-bit SECTION_IMAGE_INFORMATION");
constexpr ULONG PROCESS_IMAGE_INFORMATION_CLASS = 37;
constexpr DWORD IMAGE_NAME_CHARS = 32768; // the longest path Windows allows, with its terminator

/// NtQueryInformationProcess's ProcessImageFileMapping (#4075): given a file handle with FILE_EXECUTE, STATUS_SUCCESS
/// when it is the file the process's image section was made from, and STATUS_UNSUCCESSFUL when it is another file
/// (measured on Windows 11; phnt documents the class as "q: HANDLE (input)").
constexpr ULONG PROCESS_IMAGE_FILE_MAPPING_CLASS = 44;
constexpr ULONG PROCESS_IMAGE_FILE_NAME_CLASS = 27; // ProcessImageFileName: the NT name at creation, as a UNICODE_STRING
constexpr LONG STATUS_ACCESS_DENIED_VALUE = static_cast<LONG>(0xC0000022UL);
constexpr LONG STATUS_UNSUCCESSFUL_VALUE = static_cast<LONG>(0xC0000001UL);
constexpr LONG STATUS_NOT_IMPLEMENTED_VALUE = static_cast<LONG>(0xC0000002UL);
constexpr LONG STATUS_INVALID_INFO_CLASS_VALUE = static_cast<LONG>(0xC0000003UL);
/// The PEB's ImageBaseAddress, after its four flag bytes and Mutant: at 0x10 in a 64-bit PEB, 0x8 in a 32-bit one. The
/// native PEB of a 32-bit process under WOW64 has it too (#4075, measured).
constexpr std::uintptr_t PEB_IMAGE_BASE_OFFSET = 2 * sizeof(void*);

/// The refusal for an image mapping at the entry point that wasn't made to run (#4075): a decoy mapped as a resource.
constexpr std::string_view NOT_A_PROGRAM =
    "Its executable's image isn't mapped where Windows says it is the way Windows maps a program, so it couldn't be confirmed";

/// The refusal for an image that isn't at its entry point and that Windows didn't confirm by its file (#4057, #4075).
constexpr std::string_view NOT_AT_ENTRY_POINT = "Its executable's image isn't where Windows says it is, so it couldn't be confirmed";

/// The refusal for a protected process's image (#3861, #4057): never hashed or checked by its path here.
constexpr std::string_view PROTECTED_REFUSAL = "Its executable can't be read: Windows doesn't show which file a protected process runs";

/// The NT name of the file mapped at @p address in @p process now (GetMappedFileNameW), or its Win32 error.
[[nodiscard]] std::expected<std::wstring, DWORD> mappedFileName(const ImageFileFunctions& fns, HANDLE process, void* address)
{
    std::wstring name(IMAGE_NAME_CHARS, L'\0');
    const DWORD length = fns.getMappedFileName(process, address, name.data(), IMAGE_NAME_CHARS);
    if (length == 0)
    {
        return std::unexpected(GetLastError());
    }
    if (length >= IMAGE_NAME_CHARS - 1)
    {
        return std::unexpected(static_cast<DWORD>(ERROR_FILENAME_EXCED_RANGE)); // GetMappedFileNameW truncates silently
    }
    name.resize(length);
    return name;
}

/// The refusal when the file at the image's name isn't the image (#3861): said so, never read as if it were. Only
/// for a real mismatch (another file, another size); a check that can't be made says so instead (unconfirmed()).
[[nodiscard]] std::string imageReplaced(std::string_view notDone)
{
    return std::format("Its executable was renamed or replaced while it was read, so the file there isn't the image it runs{}{}",
                       notDone.empty() ? "" : "; ",
                       notDone);
}

/// The refusal when Windows says the held file isn't the one the process was started from (#4075): a decoy mapped where
/// the image is, or named by the PEB's hint.
[[nodiscard]] std::string notItsImage(std::string_view notDone)
{
    return std::format("Its executable isn't the file Windows started the process from, so the file there isn't the image it runs{}{}",
                       notDone.empty() ? "" : "; ",
                       notDone);
}

/// The refusal when the image's file can't be confirmed for a reason that isn't a mismatch (#3861): @p why.
[[nodiscard]] std::string unconfirmed(std::string_view why, std::string_view notDone)
{
    return std::format("Its executable couldn't be confirmed as the image it runs ({}){}{}", why, notDone.empty() ? "" : ", so ", notDone);
}

/// Opens the NT name @p ntName (\Device\HarddiskVolumeN\..., as GetMappedFileNameW writes it) for @p access, by
/// Windows::openLocalNtFile() through fns.localFile (#4482): no link on the way or at the name followed, no network
/// share's name opened, identification-level security, and a handle off a local disk refused. Or why not, in words.
[[nodiscard]] std::expected<UniqueHandle, std::string>
openNtName(const ImageFileFunctions& fns, std::wstring_view ntName, const LocalFileAccess& access)
{
    std::expected<UniqueHandle, LocalFileError> file = openLocalNtFile(ntName, access, fns.localFile);
    if (!file.has_value())
    {
        return std::unexpected(describeLocalFileError(file.error()));
    }
    return std::move(*file);
}

/// Where @p process's image is mapped and its file's NT name now.
struct ImageLocation
{
    void* address = nullptr;
    std::wstring name;
    /// At the section's entry point; else found by the PEB's hint, and bound only by Windows' answer (#4075).
    bool atEntryPoint = true;
};

#if defined(_M_X64) || defined(__x86_64__)
/// The end of the image mapping that starts at @p base, in this process: past @p imageEnd (its SizeOfImage) while
/// VirtualQuery's regions still belong to the same allocation and are image pages. @p imageEnd when it can't tell.
[[nodiscard]] std::uintptr_t imageAllocationEnd(std::uintptr_t base, std::uintptr_t imageEnd) noexcept
{
    constexpr int MAX_REGIONS = 16; // a few stub pages at most; bounded so a strange layout can't loop
    std::uintptr_t end = imageEnd;
    for (int region = 0; region < MAX_REGIONS; ++region)
    {
        MEMORY_BASIC_INFORMATION info{};
        // NOLINTNEXTLINE(performance-no-int-to-ptr) - an address in this process, only queried
        if (VirtualQuery(reinterpret_cast<const void*>(end), &info, sizeof(info)) != sizeof(info) ||
            reinterpret_cast<std::uintptr_t>(info.AllocationBase) != base || info.Type != MEM_IMAGE || info.State != MEM_COMMIT)
        {
            break;
        }
        end = reinterpret_cast<std::uintptr_t>(info.BaseAddress) + info.RegionSize;
    }
    return end;
}
#endif

/// What is mapped at an address in a process, for the image's binding.
enum class MappedAt : std::uint8_t
{
    Program,    ///< An image mapping made to run: the loader's PAGE_EXECUTE_WRITECOPY
    OtherImage, ///< An image mapping made otherwise, such as a resource or a SEC_IMAGE_NO_EXECUTE view (#4075)
    NoImage,    ///< No image mapping
};

/// A region's mapping, by VirtualQueryEx's Type and AllocationProtect. Every executable image's whole allocation is
/// mapped PAGE_EXECUTE_WRITECOPY (#4075: measured on all 152 processes this machine showed, .NET, WOW64, relocated and
/// packaged ones included), and an image mapped as data or a resource (LoadLibraryExW(LOAD_LIBRARY_AS_IMAGE_RESOURCE))
/// isn't, so a decoy mapped that way is never taken as the image. A SEC_IMAGE view of a file TaskSmack's user may only
/// read still reads PAGE_EXECUTE_WRITECOPY, so this says nothing about whether the file may be run.
[[nodiscard]] MappedAt mappedAt(const MEMORY_BASIC_INFORMATION& region) noexcept
{
    if (region.Type != MEM_IMAGE)
    {
        return MappedAt::NoImage;
    }
    return region.AllocationProtect == PAGE_EXECUTE_WRITECOPY ? MappedAt::Program : MappedAt::OtherImage;
}

/// What is mapped at @p address in @p process (mappedAt()), or the call's Win32 error when it fails: a failed query
/// isn't an answer that the image is elsewhere. Without the call, assumed to be the program.
[[nodiscard]] std::expected<MappedAt, DWORD> isImageAt(const ImageFileFunctions& fns, HANDLE process, const void* address)
{
    if (fns.virtualQueryEx == nullptr)
    {
        return MappedAt::Program;
    }
    MEMORY_BASIC_INFORMATION region{};
    if (fns.virtualQueryEx(process, address, &region, sizeof(region)) == 0)
    {
        return std::unexpected(GetLastError());
    }
    return mappedAt(region);
}

/// Whether @p process has exited, by GetExitCodeProcess (no call, or a failed one: not known to have).
[[nodiscard]] bool hasExited(const ImageFileFunctions& fns, HANDLE process)
{
    DWORD exitCode = STILL_ACTIVE;
    return fns.getExitCodeProcess != nullptr && fns.getExitCodeProcess(process, &exitCode) != 0 && exitCode != STILL_ACTIVE;
}

/// @p text, then "; @p notDone" when there is one.
[[nodiscard]] std::string withNotDone(std::string text, std::string_view notDone)
{
    if (!notDone.empty())
    {
        text += "; ";
        text += notDone;
    }
    return text;
}

/// Whether every call askWhetherImageFile() and locateImageByHint() make is there (the system's always are).
[[nodiscard]] bool canAskWindows(const ImageFileFunctions& fns) noexcept
{
    return fns.ntQueryInformationProcess != nullptr && fns.openProcess != nullptr && fns.reOpenFile != nullptr &&
           fns.readProcessMemory != nullptr && fns.virtualQueryEx != nullptr;
}

/// Where the loader mapped @p process's image when it isn't at its entry point (#4075): the image mapping that starts
/// at the PEB's ImageBaseAddress, and its file's name now. The PEB is the process's to write, so this is a hint only:
/// openProcessImageFile() binds the file there only when Windows says it is the process's image file. Refused, with
/// NOT_AT_ENTRY_POINT, when there's no image mapping there or it can't be read.
[[nodiscard]] std::expected<ImageLocation, std::string>
locateImageByHint(const ImageFileFunctions& fns, HANDLE process, std::int32_t pid, std::string_view notDone)
{
    const auto refused = [notDone]
    {
        return std::unexpected(withNotDone(std::string(NOT_AT_ENTRY_POINT), notDone));
    };
    if (!canAskWindows(fns))
    {
        return refused();
    }
    const UniqueHandle reader(fns.openProcess(PROCESS_VM_READ | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, static_cast<DWORD>(pid)));
    if (!reader || (fns.compareObjectHandles != nullptr && fns.compareObjectHandles(process, reader.get()) == 0))
    {
        return refused();
    }
    PROCESS_BASIC_INFORMATION basic{};
    ULONG written = 0;
    if (fns.ntQueryInformationProcess(reader.get(), PROCESS_BASIC_INFORMATION_CLASS, &basic, sizeof(basic), &written) < 0 ||
        basic.PebBaseAddress == nullptr)
    {
        return refused();
    }
    void* base = nullptr;
    SIZE_T read = 0;
    // NOLINTNEXTLINE(performance-no-int-to-ptr) - an address in the other process, never dereferenced here
    const auto* const field = reinterpret_cast<const void*>(reinterpret_cast<std::uintptr_t>(basic.PebBaseAddress) + PEB_IMAGE_BASE_OFFSET);
    if (fns.readProcessMemory(reader.get(), field, static_cast<void*>(&base), sizeof(base), &read) == 0 || read != sizeof(base) ||
        base == nullptr)
    {
        return refused();
    }
    MEMORY_BASIC_INFORMATION region{};
    if (fns.virtualQueryEx(reader.get(), base, &region, sizeof(region)) == 0 || mappedAt(region) != MappedAt::Program ||
        region.AllocationBase != base)
    {
        return refused();
    }
    const std::expected<std::wstring, DWORD> name = mappedFileName(fns, process, base);
    if (!name.has_value())
    {
        return refused();
    }
    return ImageLocation{.address = base, .name = *name, .atEntryPoint = false};
}

/// Where @p process's image is and its file's name now (#3861): at its entry point (ProcessImageInformation's
/// TransferAddress). An image the loader mapped elsewhere (a .NET executable, one relocated from its preferred base)
/// is found by the PEB's hint (locateImageByHint()), never looked for by the name the process started with, which the
/// process can put a decoy under (#4021, #4057, #4075; see WindowsImageFile.h).
[[nodiscard]] std::expected<ImageLocation, std::string>
locateImage(const ImageFileFunctions& fns, HANDLE process, std::int32_t pid, void* entryPoint, std::string_view notDone)
{
    const std::expected<MappedAt, DWORD> isImage = isImageAt(fns, process, entryPoint);
    if (!isImage.has_value())
    {
        return std::unexpected(std::format("Its executable can't be read: {}", describe(isImage.error())));
    }
    if (*isImage == MappedAt::NoImage)
    {
        return locateImageByHint(fns, process, pid, notDone);
    }
    if (*isImage == MappedAt::OtherImage)
    {
        return std::unexpected(withNotDone(std::string(NOT_A_PROGRAM), notDone));
    }
    const std::expected<std::wstring, DWORD> name = mappedFileName(fns, process, entryPoint);
    if (name.has_value())
    {
        return ImageLocation{.address = entryPoint, .name = *name};
    }
    // Access denied is a protected process's answer, but not only theirs: openProcessImageFile() says protected only
    // when the process is one.
    return std::unexpected(std::format("Its executable can't be read: {}", describe(name.error())));
}

} // namespace

namespace
{

using HeldDescriptor = std::unique_ptr<void, decltype(&LocalFree)>;

/// @p object's whole security descriptor (owner, group, DACL and integrity label, so AccessCheck applies integrity as
/// Windows does) and its owner, or nullopt when it can't be read.
struct ObjectSecurity
{
    HeldDescriptor descriptor{nullptr, &LocalFree};
    PSID owner = nullptr;
};
[[nodiscard]] std::optional<ObjectSecurity> objectSecurity(HANDLE object)
{
    constexpr SECURITY_INFORMATION WHAT =
        OWNER_SECURITY_INFORMATION | GROUP_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION | LABEL_SECURITY_INFORMATION;
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    PSID owner = nullptr;
    if (GetSecurityInfo(object, SE_FILE_OBJECT, WHAT, &owner, nullptr, nullptr, nullptr, &descriptor) != ERROR_SUCCESS)
    {
        return std::nullopt;
    }
    return ObjectSecurity{.descriptor = HeldDescriptor(descriptor, &LocalFree), .owner = owner};
}

} // namespace

UniqueHandle identificationToken()
{
    HANDLE processToken = nullptr;
    if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY | TOKEN_DUPLICATE, &processToken) == 0)
    {
        return UniqueHandle(nullptr);
    }
    const UniqueHandle ownToken(processToken);
    HANDLE impersonation = nullptr;
    if (DuplicateToken(ownToken.get(), SecurityIdentification, &impersonation) == 0)
    {
        return UniqueHandle(nullptr);
    }
    return UniqueHandle(impersonation);
}

namespace
{

/// Whether @p token is granted any one of @p rights by @p security; a check that fails answers true.
[[nodiscard]] bool grantsAny(const ObjectSecurity& security, HANDLE token, std::span<const DWORD> rights)
{
    GENERIC_MAPPING mapping{
        .GenericRead = FILE_GENERIC_READ,
        .GenericWrite = FILE_GENERIC_WRITE,
        .GenericExecute = FILE_GENERIC_EXECUTE,
        .GenericAll = FILE_ALL_ACCESS,
    };
    for (const DWORD right : rights)
    {
        DWORD wanted = right;
        MapGenericMask(&wanted, &mapping);
        std::array<std::byte, 256> privileges{};
        auto privilegesSize = static_cast<DWORD>(privileges.size());
        DWORD granted = 0;
        BOOL allowed = FALSE;
        if (AccessCheck(security.descriptor.get(),
                        token,
                        wanted,
                        &mapping,
                        reinterpret_cast<PPRIVILEGE_SET>(privileges.data()), // the buffer AccessCheck fills
                        &privilegesSize,
                        &granted,
                        &allowed) == 0 ||
            allowed != FALSE)
        {
            return true;
        }
    }
    return false;
}

// Any one of these on the file lets the user rewrite it, replace it, or give itself FILE_EXECUTE back.
constexpr std::array<DWORD, 4> FILE_CHANGES{WRITE_DAC, WRITE_OWNER, FILE_WRITE_DATA, DELETE};
// Any one of these on a folder lets the user put a file or folder in it, take one out, rename the folder, or give itself
// any of them.
constexpr std::array<DWORD, 6> FOLDER_CHANGES{FILE_ADD_FILE, FILE_ADD_SUBDIRECTORY, FILE_DELETE_CHILD, WRITE_DAC, WRITE_OWNER, DELETE};
// A volume's root: Windows grants every signed-in user FILE_ADD_SUBDIRECTORY on a system drive's root (so anyone may make
// C:\something), which adds a new name but can't replace one, and the root itself can't be renamed.
constexpr std::array<DWORD, 4> ROOT_CHANGES{FILE_ADD_FILE, FILE_DELETE_CHILD, WRITE_DAC, WRITE_OWNER};

/// NT SERVICE\TrustedInstaller: S-1-5-80-956008885-3418522649-1831038044-1853292631-2271478464.
[[nodiscard]] bool isTrustedInstaller(PSID sid) noexcept
{
    constexpr std::array<DWORD, 6> SUB_AUTHORITIES{80, 956008885, 3418522649, 1831038044, 1853292631, 2271478464};
    if (IsValidSid(sid) == 0 || *GetSidSubAuthorityCount(sid) != SUB_AUTHORITIES.size())
    {
        return false;
    }
    const SID_IDENTIFIER_AUTHORITY* const authority = GetSidIdentifierAuthority(sid);
    constexpr SID_IDENTIFIER_AUTHORITY NT_AUTHORITY = SECURITY_NT_AUTHORITY;
    if (std::memcmp(authority, &NT_AUTHORITY, sizeof(NT_AUTHORITY)) != 0)
    {
        return false;
    }
    for (DWORD i = 0; i < SUB_AUTHORITIES.size(); ++i)
    {
        if (*GetSidSubAuthority(sid, i) != SUB_AUTHORITIES.at(i))
        {
            return false;
        }
    }
    return true;
}

} // namespace

bool ownerKeepsBinding(PSID owner) noexcept
{
    return owner != nullptr && IsValidSid(owner) != 0 && (IsWellKnownSid(owner, WinLocalSystemSid) != 0 || isTrustedInstaller(owner));
}

bool ownerIsAdministrators(PSID owner) noexcept
{
    return owner != nullptr && IsValidSid(owner) != 0 && IsWellKnownSid(owner, WinBuiltinAdministratorsSid) != 0;
}

PlacedBy whoCouldHavePlaced(HANDLE object, PlacedObject kind, PlacementToken& token)
{
    // The descriptor and the owner first: either can refuse the object before a token is needed (#5241).
    const std::optional<ObjectSecurity> security = objectSecurity(object);
    if (!security.has_value())
    {
        return PlacedBy::User;
    }
    // Any owner but these is the user's own or one it could be (#4075): the owner gets WRITE_DAC whatever the DACL
    // says, unless OWNER RIGHTS takes it away, which a same-user process can set on a file of its own.
    const bool windows = ownerKeepsBinding(security->owner);
    if (!windows && !ownerIsAdministrators(security->owner))
    {
        return PlacedBy::User;
    }
    HANDLE checker = token.get();
    if (checker == nullptr || grantsAny(*security, checker, changeRights(kind)))
    {
        return PlacedBy::User;
    }
    return windows ? PlacedBy::Windows : PlacedBy::Administrators;
}

std::span<const DWORD> changeRights(PlacedObject kind) noexcept
{
    switch (kind)
    {
    case PlacedObject::File:
        return FILE_CHANGES;
    case PlacedObject::Folder:
        return FOLDER_CHANGES;
    case PlacedObject::VolumeRoot:
        return ROOT_CHANGES;
    }
    return FOLDER_CHANGES; // LCOV_EXCL_LINE - the switch above returns for every enum value
}
bool isPackagedProcess(const ImageFileFunctions& fns, HANDLE process)
{
    if (fns.getPackageFullName == nullptr)
    {
        return false;
    }
    UINT32 length = 0;
    const LONG result = fns.getPackageFullName(process, &length, nullptr);
    return result == ERROR_INSUFFICIENT_BUFFER || result == ERROR_SUCCESS;
}
ImageFileFunctions systemImageFileFunctions() noexcept
{
    return {
        .ntQueryInformationProcess = ntQueryInformationProcess(),
        .getMappedFileName = &GetMappedFileNameW,
        .virtualQueryEx = &VirtualQueryEx,
        .getExitCodeProcess = &GetExitCodeProcess,
        .getProcessInformation = &GetProcessInformation,
        .readProcessMemory = &ReadProcessMemory,
        .openProcess = &OpenProcess,
        .compareObjectHandles = compareObjectHandlesFunction(),
        .localFile = systemLocalFileFunctions(),
        .reOpenFile = &ReOpenFile,
        .whoCouldHavePlaced = &whoCouldHavePlaced,
        .getPackageFullName = &GetPackageFullName,
        .refusalEvidence = nullptr,
        .identificationToken = &identificationToken,
        .readFile = &ReadFile,
        .packageInstallFolder = &packageInstallFolder,
        .programFilesFolder = &programFilesFolder,
    };
}

bool isProtectedProcess(const ImageFileFunctions& fns, HANDLE process)
{
    if (fns.getProcessInformation == nullptr)
    {
        return false;
    }
    PROCESS_PROTECTION_LEVEL_INFORMATION protection{};
    if (fns.getProcessInformation(process, ProcessProtectionLevelInfo, &protection, sizeof(protection)) == 0)
    {
        return false;
    }
    return protection.ProtectionLevel != PROTECTION_LEVEL_NONE;
}

bool FileIdentity::operator==(const FileIdentity& other) const noexcept
{
    return volume == other.volume && std::memcmp(id.Identifier, other.id.Identifier, sizeof(id.Identifier)) == 0;
}

std::optional<FileIdentity> fileIdentity(HANDLE file)
{
    FILE_ID_INFO info{};
    if (GetFileInformationByHandleEx(file, FileIdInfo, &info, sizeof(info)) != 0)
    {
        return FileIdentity{.volume = info.VolumeSerialNumber, .id = info.FileId};
    }
    BY_HANDLE_FILE_INFORMATION basic{};
    if (GetFileInformationByHandle(file, &basic) == 0)
    {
        return std::nullopt;
    }
    FileIdentity identity{.volume = basic.dwVolumeSerialNumber, .id = {}};
    const ULONGLONG index = (static_cast<ULONGLONG>(basic.nFileIndexHigh) << 32U) | basic.nFileIndexLow;
    std::memcpy(identity.id.Identifier, &index, sizeof(index));
    return identity;
}

PeImage::ReadAt ImageFileCache::reader(HANDLE file, std::uint64_t fileSize, PeImage::ReadAt direct)
{
    const std::optional<WindowsSignature::FileStamp> stamp = m_Stamp != nullptr ? m_Stamp(file) : std::nullopt;
    if (!stamp.has_value() || !stamp->fileId.has_value() || stamp->size != fileSize)
    {
        return direct; // nothing would say it's the same file next time
    }
    // The same file at another stamp has been changed (or its ID reused): what was kept of it is dropped.
    auto at = m_Files.end();
    for (auto it = m_Files.begin(); it != m_Files.end();)
    {
        if (it->stamp == *stamp)
        {
            at = it++;
        }
        else if (it->stamp.fileId == stamp->fileId)
        {
            m_Bytes -= it->bytes;
            it = m_Files.erase(it);
        }
        else
        {
            ++it;
        }
    }
    if (at == m_Files.end())
    {
        if (m_Files.size() >= MAX_FILES)
        {
            m_Bytes -= m_Files.back().bytes;
            m_Files.pop_back();
        }
        m_Files.emplace_front().stamp = *stamp;
        at = m_Files.begin();
    }
    else
    {
        m_Files.splice(m_Files.begin(), m_Files, at); // the most recently used; the iterator stays valid
    }
    return [this, at, fileSize, direct = std::move(direct)](std::uint64_t offset, std::span<std::byte> out)
    {
        return read(at, fileSize, direct, offset, out);
    };
}

bool ImageFileCache::read(
    const Files::iterator& at, std::uint64_t fileSize, const PeImage::ReadAt& direct, std::uint64_t offset, std::span<std::byte> out)
{
    // Nothing, or anything past the end: as the file itself answers it.
    if (out.empty() || offset > fileSize || out.size() > fileSize - offset)
    {
        return direct(offset, out);
    }
    while (!out.empty())
    {
        const std::uint64_t index = offset / BLOCK_BYTES;
        const std::uint64_t start = index * BLOCK_BYTES;
        std::span<const std::byte> block;
        if (const auto found = at->blocks.find(index); found != at->blocks.end())
        {
            block = found->second;
        }
        else
        {
            const auto size = static_cast<std::size_t>(std::min<std::uint64_t>(BLOCK_BYTES, fileSize - start));
            if (!makeRoom(at, size))
            {
                // No room to keep it (this file holds the whole budget): the rest is read as asked, never more than
                // the uncached read would, rather than a whole block for each unaligned request.
                return direct(offset, out);
            }
            std::vector<std::byte> read(size);
            if (!direct(start, read))
            {
                // The block couldn't be read whole: the rest of what was asked for is read as asked, with its own answer.
                return direct(offset, out);
            }
            block = at->blocks.emplace(index, std::move(read)).first->second;
            at->bytes += size;
            m_Bytes += size;
        }
        const auto from = static_cast<std::size_t>(offset - start);
        const std::size_t count = std::min(out.size(), block.size() - from);
        std::copy_n(block.subspan(from).begin(), count, out.begin());
        offset += count;
        out = out.subspan(count);
    }
    return true;
}

bool ImageFileCache::makeRoom(const Files::const_iterator& keep, std::size_t wanted)
{
    if (wanted > m_MaxBytes)
    {
        return false;
    }
    // From the least recently used, the file being read kept.
    auto it = m_Files.cend();
    while (m_Bytes + wanted > m_MaxBytes && it != m_Files.cbegin())
    {
        --it;
        if (it != keep)
        {
            m_Bytes -= it->bytes;
            it = m_Files.erase(it);
        }
    }
    return m_Bytes + wanted <= m_MaxBytes;
}

void ImageFileCache::clear() noexcept
{
    m_Files.clear();
    m_Bytes = 0;
}

namespace
{

/// What TaskSmack can learn about why @p process (PID @p pid) refused it a reader handle (Platform/ImageReadRefusal.h):
/// whether its token, if TaskSmack may read it, shows another account or more privilege, and both processes' sessions.
[[nodiscard]] ReadRefusalEvidence readRefusalEvidence(HANDLE process, std::int32_t pid)
{
    ReadRefusalEvidence evidence;
    if (DWORD session = 0; ProcessIdToSessionId(static_cast<DWORD>(pid), &session) != 0)
    {
        evidence.theirSession = session;
    }
    if (DWORD session = 0; ProcessIdToSessionId(GetCurrentProcessId(), &session) != 0)
    {
        evidence.ourSession = session;
    }
    const auto openToken = [](HANDLE of) -> UniqueHandle
    {
        HANDLE token = nullptr;
        return UniqueHandle(OpenProcessToken(of, TOKEN_QUERY, &token) != 0 ? token : nullptr);
    };
    const UniqueHandle theirs = openToken(process);
    const UniqueHandle ours = openToken(GetCurrentProcess());
    if (!theirs || !ours)
    {
        return evidence; // hidden: the sessions decide
    }
    const auto information = [](HANDLE token, TOKEN_INFORMATION_CLASS kind) -> std::vector<std::byte>
    {
        DWORD size = 0;
        static_cast<void>(GetTokenInformation(token, kind, nullptr, 0, &size));
        std::vector<std::byte> buffer(size);
        if (size == 0 || GetTokenInformation(token, kind, buffer.data(), size, &size) == 0)
        {
            buffer.clear();
        }
        return buffer;
    };
    const std::vector<std::byte> theirUser = information(theirs.get(), TokenUser);
    const std::vector<std::byte> ourUser = information(ours.get(), TokenUser);
    const std::vector<std::byte> theirLabel = information(theirs.get(), TokenIntegrityLevel);
    const std::vector<std::byte> ourLabel = information(ours.get(), TokenIntegrityLevel);
    if (theirUser.empty() || ourUser.empty() || theirLabel.empty() || ourLabel.empty())
    {
        return evidence;
    }
    // GetTokenInformation's buffers hold these structures
    PSID const theirSid = reinterpret_cast<const TOKEN_USER*>(theirUser.data())->User.Sid;
    PSID const ourSid = reinterpret_cast<const TOKEN_USER*>(ourUser.data())->User.Sid;
    const auto level = [](const std::vector<std::byte>& label) -> DWORD
    {
        PSID const sid = reinterpret_cast<const TOKEN_MANDATORY_LABEL*>(label.data())->Label.Sid;
        const UCHAR count = *GetSidSubAuthorityCount(sid);
        return count == 0 ? 0 : *GetSidSubAuthority(sid, count - 1U);
    };
    evidence.tokenShowsPrivilege = EqualSid(theirSid, ourSid) == 0 || level(theirLabel) > level(ourLabel);
    return evidence;
}

/// What fns.refusalEvidence says about @p process, or readRefusalEvidence()'s answer without that call.
[[nodiscard]] ReadRefusalEvidence evidenceFor(const ImageFileFunctions& fns, HANDLE process, std::int32_t pid)
{
    return fns.refusalEvidence != nullptr ? fns.refusalEvidence(process, pid) : readRefusalEvidence(process, pid);
}
/// The held @p file compared with the image @p process (PID @p pid) runs from @p entryPoint (#4022,
/// Platform/PeImageMatch.h): an empty string when they match, why not when the comparison wasn't allowed
/// (HeldImageFile::notCompared), or the refusal when they differ or can't be compared. @p atEntryPoint false: the image
/// was found by the PEB's hint (#4075), and a difference refuses it as unconfirmed, not as changed. Leaves @p file read
/// from its start again, as the hash and the signature check read it. The file's side through @p cache (nullable) when
/// it has the file at its stamp (#5241); the memory's always from the process.
[[nodiscard]] std::expected<std::string, std::string> compareWithImage(const ImageFileFunctions& fns,
                                                                       HANDLE process,
                                                                       std::int32_t pid,
                                                                       const void* entryPoint,
                                                                       bool atEntryPoint,
                                                                       HANDLE file,
                                                                       LONGLONG fileSize,
                                                                       std::string_view notDone,
                                                                       ImageFileCache* cache)
{
    if (fns.virtualQueryEx == nullptr || fns.readProcessMemory == nullptr)
    {
        return std::string{};
    }
    // The caller's handle has limited query access, which can't read memory: a second one is opened with
    // PROCESS_VM_READ, and checked to be the same process object, so a PID reused since isn't read.
    UniqueHandle reader;
    if (fns.openProcess != nullptr)
    {
        reader.reset(fns.openProcess(PROCESS_VM_READ | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, static_cast<DWORD>(pid)));
        if (!reader)
        {
            const DWORD error = GetLastError();
            if (error == ERROR_ACCESS_DENIED && readRefusedByPrivilege(evidenceFor(fns, process, pid)))
            {
                return std::string("its image in memory wasn't compared with its file: it runs as another account or "
                                   "with more privilege, which only an administrator can read");
            }
            if (error == ERROR_ACCESS_DENIED)
            {
                // Same account at the same or a lower level, or a hidden token in TaskSmack's own session: the process
                // refuses to be read itself.
                return std::unexpected(unconfirmed("the process refuses to let its memory be read", notDone));
            }
            return std::unexpected(unconfirmed(std::format("its memory can't be opened: {}", describe(error)), notDone));
        }
        if (fns.compareObjectHandles != nullptr && fns.compareObjectHandles(process, reader.get()) == 0)
        {
            return std::unexpected(unconfirmed("its process ID now names another process", notDone));
        }
        process = reader.get();
    }
    // The image's base: the allocation the entry point is in, as the kernel keeps it. Not the PEB's ImageBaseAddress,
    // which the process writes.
    MEMORY_BASIC_INFORMATION region{};
    if (fns.virtualQueryEx(process, entryPoint, &region, sizeof(region)) == 0 || region.AllocationBase == nullptr)
    {
        return std::unexpected(unconfirmed(std::format("its image's base can't be found: {}", describe(GetLastError())), notDone));
    }
    const auto base = reinterpret_cast<std::uintptr_t>(region.AllocationBase);
    const auto readFile = fns.readFile != nullptr ? fns.readFile : &ReadFile;
    PeImage::ReadAt fromFile = [file, readFile](std::uint64_t offset, std::span<std::byte> out)
    {
        while (!out.empty())
        {
            OVERLAPPED at{};
            // NOLINTBEGIN(cppcoreguidelines-pro-type-union-access) - OVERLAPPED's file offset is a union member by design
            at.Offset = static_cast<DWORD>(offset & 0xFFFFFFFFU);
            at.OffsetHigh = static_cast<DWORD>(offset >> 32U);
            // NOLINTEND(cppcoreguidelines-pro-type-union-access)
            const auto want = static_cast<DWORD>(std::min<std::size_t>(out.size(), 1U << 30U));
            DWORD got = 0;
            if (readFile(file, out.data(), want, &got, &at) == 0 || got == 0)
            {
                return false;
            }
            offset += got;
            out = out.subspan(got);
        }
        return true;
    };
    if (cache != nullptr)
    {
        fromFile = cache->reader(file, static_cast<std::uint64_t>(fileSize), std::move(fromFile));
    }
    const PeImage::ReadAt fromMemory = [&fns, process, base](std::uint64_t rva, std::span<std::byte> out)
    {
        SIZE_T got = 0;
        // NOLINTNEXTLINE(performance-no-int-to-ptr) - an address in the other process, never dereferenced here
        const auto* address = reinterpret_cast<const void*>(base + rva);
        return fns.readProcessMemory(process, address, out.data(), out.size(), &got) != 0 && got == out.size();
    };
    // ntdll is mapped at one address in every process of a boot, so TaskSmack's own says where the target's is: a 64-bit
    // image's CFG pointers must point there. Only on x64, where TaskSmack's ntdll is the one a 64-bit image loads. The
    // span is ntdll's whole image mapping, not its SizeOfImage: Windows maps the CFG and XFG dispatch stubs the loader
    // points those slots at on a page past SizeOfImage, in the same allocation (#4917's CI: every CFG pointer read as
    // outside ntdll).
    PeImage::AddressSpan loaderModule{};
#if defined(_M_X64) || defined(__x86_64__)
    if (const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll"); ntdll != nullptr)
    {
        if (MODULEINFO info{}; GetModuleInformation(GetCurrentProcess(), ntdll, &info, sizeof(info)) != 0)
        {
            const auto start = reinterpret_cast<std::uintptr_t>(info.lpBaseOfDll);
            loaderModule = {.begin = start, .end = imageAllocationEnd(start, start + info.SizeOfImage)};
        }
    }
#endif
    const PeImage::Result result =
        PeImage::compareMappedImage(fromFile, static_cast<std::uint64_t>(fileSize), fromMemory, base, loaderModule);
    const LARGE_INTEGER start{};
    if (SetFilePointerEx(file, start, nullptr, FILE_BEGIN) == 0)
    {
        return std::unexpected(
            unconfirmed(std::format("its file can't be read from the start again: {}", describe(GetLastError())), notDone));
    }
    switch (result.verdict)
    {
    case PeImage::Verdict::Matches:
        return std::string{};
    case PeImage::Verdict::Differs:
        // An image the loader mapped itself, away from its entry point, may be laid out unlike its file: .NET's loader
        // rewrites the headers of a 32-bit IL-only (Any CPU) executable it runs as 64-bit (#4075, measured). That isn't
        // evidence of a changed file, so it stays unconfirmed.
        if (!atEntryPoint)
        {
            break;
        }
        // Not "the file was changed": a debugger's breakpoint or a packer's decrypted code differ too (PeImageMatch.h).
        return std::unexpected(
            std::format("Its image in memory doesn't match its executable ({}), so the file there isn't the code it runs{}{}",
                        result.why,
                        notDone.empty() ? "" : "; ",
                        notDone));
    case PeImage::Verdict::Unreadable:
        break;
    }
    return std::unexpected(unconfirmed(result.why, notDone));
}

} // namespace

namespace
{

/// An NT name split as "\Device\<volume>\" (its root) and the plain names under it, folders first, the file last.
struct SplitNtName
{
    std::wstring_view root;
    std::vector<std::wstring_view> names;
};

/// @p name split (SplitNtName), or nullopt when it isn't "\Device\<volume>\<name>\...\<name>" with plain names.
[[nodiscard]] std::optional<SplitNtName> splitNtName(std::wstring_view name)
{
    constexpr std::wstring_view DEVICE = L"\\Device\\";
    if (!name.starts_with(DEVICE))
    {
        return std::nullopt;
    }
    const std::size_t volumeEnd = name.find(L'\\', DEVICE.size());
    if (volumeEnd == std::wstring_view::npos || volumeEnd == DEVICE.size())
    {
        return std::nullopt;
    }
    SplitNtName split{.root = name.substr(0, volumeEnd + 1), .names = {}};
    std::wstring_view rest = name.substr(volumeEnd + 1);
    while (!rest.empty())
    {
        const std::size_t slash = rest.find(L'\\');
        const std::wstring_view part = rest.substr(0, slash);
        if (part.empty() || part == L"." || part == L"..")
        {
            return std::nullopt;
        }
        split.names.push_back(part);
        if (slash == std::wstring_view::npos)
        {
            break;
        }
        rest = rest.substr(slash + 1);
        if (rest.empty())
        {
            return std::nullopt; // a trailing separator: no file named
        }
    }
    if (split.names.empty())
    {
        return std::nullopt;
    }
    return split;
}

/// NtQueryVolumeInformationFile's FileFsDeviceInformation (4) and FileFsAttributeInformation (5), and the bits read.
constexpr ULONG FS_DEVICE_INFORMATION_CLASS = 4;
constexpr ULONG FS_ATTRIBUTE_INFORMATION_CLASS = 5;
constexpr ULONG PERSISTENT_ACLS = 0x00000008;   // FILE_PERSISTENT_ACLS
constexpr ULONG REMOVABLE_MEDIA = 0x00000001;   // FILE_REMOVABLE_MEDIA
constexpr ULONG READ_ONLY_DEVICE = 0x00000002;  // FILE_READ_ONLY_DEVICE
constexpr ULONG REMOTE_DEVICE_BIT = 0x00000010; // FILE_REMOTE_DEVICE
constexpr ULONG DEVICE_TYPE_DISK = 0x00000007;  // FILE_DEVICE_DISK
struct FsDeviceInformation
{
    ULONG deviceType = 0;
    ULONG characteristics = 0;
};
struct FsAttributeInformation
{
    ULONG fileSystemAttributes = 0;
    LONG maximumComponentNameLength = 0;
    ULONG fileSystemNameLength = 0;
    std::array<wchar_t, 64> fileSystemName{};
};

/// Whether the volume @p root (a handle on its root folder) is a fixed, writable, local disk whose file system keeps
/// permissions (#4075): a kept binding rests on owners and DACLs, which a volume the user mounts (an ISO whose UDF
/// descriptors it wrote, a removable drive) or one without persistent ACLs (FAT) can say anything about. A query that
/// fails answers no.
[[nodiscard]] bool isFixedDiskWithPermissions(const ImageFileFunctions& fns, HANDLE root)
{
    // LCOV_EXCL_START - unreachable: openLocalNtFile() refuses a table without ntQueryVolumeInformationFile, so no root
    // handle is ever got here without it (openNtName() fails first, "Windows' calls to open it aren't available")
    if (fns.localFile.ntQueryVolumeInformationFile == nullptr)
    {
        return false;
    }
    // LCOV_EXCL_STOP
    IO_STATUS_BLOCK status{};
    FsDeviceInformation device{};
    if (fns.localFile.ntQueryVolumeInformationFile(root, &status, &device, sizeof(device), FS_DEVICE_INFORMATION_CLASS) < 0 ||
        device.deviceType != DEVICE_TYPE_DISK || (device.characteristics & (REMOVABLE_MEDIA | READ_ONLY_DEVICE | REMOTE_DEVICE_BIT)) != 0)
    {
        return false;
    }
    FsAttributeInformation attributes{};
    return fns.localFile.ntQueryVolumeInformationFile(root, &status, &attributes, sizeof(attributes), FS_ATTRIBUTE_INFORMATION_CLASS) >=
               0 &&
           (attributes.fileSystemAttributes & PERSISTENT_ACLS) != 0;
}

/// The refusal for a file TaskSmack's user could have put where the process was started from.
constexpr std::string_view COULD_HAVE_PLACED = "TaskSmack's account could have put the file at the name it was started from";

/// The identity of the folder at the NT name @p ntName, opened by openLocalNtFile() for @p access (the walk's own open:
/// no link followed, a local disk's only); nullopt when it can't be opened or read.
[[nodiscard]] std::optional<FileIdentity>
folderIdentityAt(const ImageFileFunctions& fns, std::wstring_view ntName, const LocalFileAccess& access)
{
    const std::expected<UniqueHandle, LocalFileError> opened = openLocalNtFile(ntName, access, fns.localFile);
    return opened.has_value() ? fileIdentity(opened->get()) : std::nullopt;
}

/// The identity the folder under @p name must have for the walk to count @p name as Windows' own (#5290), or nullopt
/// when it can't count, which leaves it not confirmed. @p name is a folder TaskSmack can't open, under the checked
/// folder @p parent is open on (the walk's own handle), and counts only when it is the system volume's
/// %ProgramFiles%\WindowsApps: it is named WindowsApps, and @p parent is %ProgramFiles% by identity
/// (fns.programFilesFolder, never the environment). Then the folder under it must be the install folder of @p process's
/// package by identity (fns.packageInstallFolder: none for an unpackaged process). TrustedInstaller owns that tree and
/// only the AppX deployment service writes it, so a package's folder there is where Windows put that package. A folder
/// has one parent and the walk follows no link, so a folder that is the install folder by identity is in WindowsApps.
[[nodiscard]] std::optional<FileIdentity>
expectedPackageFolder(const ImageFileFunctions& fns, HANDLE process, HANDLE parent, std::wstring_view name, const LocalFileAccess& access)
{
    if (fns.programFilesFolder == nullptr || fns.packageInstallFolder == nullptr ||
        !equalsOrdinalIgnoreCase(name, std::wstring_view(L"WindowsApps")))
    {
        return std::nullopt;
    }
    const std::optional<std::wstring> programFiles = fns.programFilesFolder();
    if (!programFiles.has_value())
    {
        return std::nullopt;
    }
    const std::optional<FileIdentity> parentIdentity = fileIdentity(parent);
    const std::optional<FileIdentity> programFilesIdentity = folderIdentityAt(fns, *programFiles, access);
    if (!parentIdentity.has_value() || !programFilesIdentity.has_value() || *parentIdentity != *programFilesIdentity)
    {
        return std::nullopt;
    }
    const std::optional<std::wstring> install = fns.packageInstallFolder(process);
    if (!install.has_value())
    {
        return std::nullopt;
    }
    return folderIdentityAt(fns, *install, access);
}

/// Who could have put the file at @p started (the NT name the process was created from), when it is the file @p held
/// and one TaskSmack's user couldn't have put there (#4075): PlacedBy::Windows when Windows placed everything on the
/// way, PlacedBy::Administrators when an administrator owns any of it or a folder's owner can't be read (#5239, not
/// confirmed). Else why not. The name
/// proves only which file is there now: a process can rename its own exe away and put another file there. So every
/// folder from the volume's root down is opened by a handle relative to the one above it (no link followed, so a folder
/// swapped at its name since isn't read), and must be owned by TrustedInstaller, LocalSystem or Administrators and not
/// let the user add, remove or rename what is in it (whoCouldHavePlaced()); then the file, opened relative to its
/// folder, must be the held one and pass the same owner rule and not be the user's to change. A folder the user may not
/// open at all (C:\Program Files\WindowsApps) passes only under a checked folder and when each change, tried on its
/// own, is refused, and then as not confirmed, since its owner is unknown (expectedPackageFolder() has the one
/// exception, #5290: the system's WindowsApps, with @p process's own package's folder under it, counts as Windows');
/// below it names are opened whole, through folders the user can't change. Anything else that can't be opened or read
/// refuses it.
[[nodiscard]] std::expected<PlacedBy, std::string>
placement(const ImageFileFunctions& fns, HANDLE process, std::wstring_view started, const FileIdentity& held)
{
    const std::optional<SplitNtName> split = splitNtName(started);
    if (!split.has_value())
    {
        return std::unexpected(std::string("the name it was started from can't be read"));
    }
    constexpr ULONG SHARE_ALL = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;
    constexpr LocalFileAccess FOLDER_ACCESS{
        .access = FILE_READ_ATTRIBUTES | READ_CONTROL,
        .share = SHARE_ALL,
        .sequential = false,
        .directory = true,
        .probe = false,
    };
    constexpr LocalFileAccess FILE_ACCESS{
        .access = FILE_READ_ATTRIBUTES | READ_CONTROL,
        .share = SHARE_ALL,
        .sequential = false,
        .directory = false,
        .probe = false,
    };
    // Windows until an administrator's object is met on the way; the user's refuses the image at once.
    PlacedBy placedBy = PlacedBy::Windows;
    // One token for the whole walk (#5241), made at its first AccessCheck.
    PlacementToken token(fns.identificationToken != nullptr ? fns.identificationToken : &identificationToken);
    const auto couldChange = [&fns, &placedBy, &token](HANDLE object, PlacedObject kind)
    {
        const PlacedBy by = fns.whoCouldHavePlaced == nullptr ? PlacedBy::User : fns.whoCouldHavePlaced(object, kind, token);
        if (by == PlacedBy::Administrators)
        {
            placedBy = PlacedBy::Administrators;
        }
        return by == PlacedBy::User;
    };
    std::expected<UniqueHandle, std::string> root = openNtName(fns, split->root, FOLDER_ACCESS);
    if (!root.has_value())
    {
        return std::unexpected(std::format("the folder it was started from can't be opened: {}", root.error()));
    }
    if (!isFixedDiskWithPermissions(fns, root->get()))
    {
        return std::unexpected(std::string("its volume isn't a fixed disk that keeps file permissions"));
    }
    if (couldChange(root->get(), PlacedObject::VolumeRoot))
    {
        return std::unexpected(std::string(COULD_HAVE_PLACED));
    }
    // The folder last opened, or none after one TaskSmack may not open at all (WindowsApps, which its user can't
    // open): below that, each is opened by its whole name, which only checked folders lead to.
    UniqueHandle folder = std::move(*root);
    std::wstring path(split->root);
    bool parentChecked = false; // the folder above is a checked folder, not the root, where anyone may add folders
    // Set at the system's WindowsApps: the identity the package folder under it must have (expectedPackageFolder()).
    std::optional<FileIdentity> packageFolder;
    const auto open = [&](std::wstring_view name, const LocalFileAccess& access)
    {
        return folder ? openLocalNtFileAt(folder.get(), name, access, fns.localFile)
                      : openLocalNtFile(std::wstring(path) + std::wstring(name), access, fns.localFile);
    };
    for (std::size_t i = 0; i + 1 < split->names.size(); ++i)
    {
        const std::wstring_view name = split->names[i];
        std::expected<UniqueHandle, LocalFileError> next = open(name, FOLDER_ACCESS);
        if (!next.has_value())
        {
            const LocalFileError& error = next.error();
            const bool denied = error.reason == LocalFileRefusal::OpenFailed && error.status == STATUS_ACCESS_DENIED_VALUE;
            // A folder the user can't open isn't one it made (it couldn't have, under a checked folder that lets it add
            // nothing) and must not let it change anything in it either: each change is tried on its own, and only a
            // refusal of every one lets it pass.
            if (!denied || !parentChecked)
            {
                return std::unexpected(std::format("the folder it was started from can't be opened: {}", describeLocalFileError(error)));
            }
            for (const DWORD change : FOLDER_CHANGES)
            {
                const std::expected<UniqueHandle, LocalFileError> tried =
                    open(name, {.access = change, .share = SHARE_ALL, .sequential = false, .directory = true, .probe = true});
                if (tried.has_value() || tried.error().reason != LocalFileRefusal::OpenFailed ||
                    tried.error().status != STATUS_ACCESS_DENIED_VALUE)
                {
                    return std::unexpected(std::string(COULD_HAVE_PLACED));
                }
            }
            // Its owner was never read, so an administrator could have made it: bound, but not confirmed (#5239 review).
            // Except the system's WindowsApps (#5290), decided at the folder under it, which must be the process's own
            // package's: so only with a folder between it and the file.
            packageFolder =
                i + 2 < split->names.size() ? expectedPackageFolder(fns, process, folder.get(), name, FOLDER_ACCESS) : std::nullopt;
            if (!packageFolder.has_value())
            {
                placedBy = PlacedBy::Administrators;
            }
            folder = UniqueHandle(nullptr);
            parentChecked = false; // its own permissions weren't read: an unopenable folder under it is refused
        }
        else
        {
            if (couldChange(next->get(), PlacedObject::Folder))
            {
                return std::unexpected(std::string(COULD_HAVE_PLACED));
            }
            if (packageFolder.has_value())
            {
                // Under WindowsApps: Windows' only when this is the process's own package's install folder (#5290).
                const std::optional<FileIdentity> identity = fileIdentity(next->get());
                if (!identity.has_value() || *identity != *packageFolder)
                {
                    placedBy = PlacedBy::Administrators;
                }
                packageFolder.reset();
            }
            folder = std::move(*next);
            parentChecked = true;
        }
        path += name;
        path += L'\\';
    }
    const std::expected<UniqueHandle, LocalFileError> there = open(split->names.back(), FILE_ACCESS);
    if (!there.has_value())
    {
        return std::unexpected(
            std::format("the file at the name it was started from can't be opened: {}", describeLocalFileError(there.error())));
    }
    const std::optional<FileIdentity> identity = fileIdentity(there->get());
    if (!identity.has_value() || *identity != held)
    {
        return std::unexpected(std::string("the file at the name it was started from isn't this one"));
    }
    if (couldChange(there->get(), PlacedObject::File))
    {
        return std::unexpected(std::string(COULD_HAVE_PLACED));
    }
    return placedBy;
}
/// Who could have put the file at the name the kernel recorded for @p process when it created it (ProcessImageFileName,
/// class 27: an NT name that a rename doesn't change, unlike QueryFullProcessImageNameW's), when it is the file @p held
/// (#4075, placement()), or why it isn't. Opened as the held file was, by Windows::openLocalNtFile(): no link followed,
/// no share opened.
[[nodiscard]] std::expected<PlacedBy, std::string>
creationPlacement(const ImageFileFunctions& fns, HANDLE process, const FileIdentity& held)
{
    std::vector<std::byte> buffer(sizeof(UNICODE_STRING) + (IMAGE_NAME_CHARS * sizeof(wchar_t)));
    ULONG written = 0;
    if (fns.ntQueryInformationProcess == nullptr ||
        fns.ntQueryInformationProcess(process, PROCESS_IMAGE_FILE_NAME_CLASS, buffer.data(), static_cast<ULONG>(buffer.size()), &written) <
            0)
    {
        return std::unexpected(std::string("the name it was started from can't be read"));
    }
    UNICODE_STRING name{};
    std::memcpy(&name, buffer.data(), sizeof(name));
    const auto* const first = reinterpret_cast<const std::byte*>(name.Buffer);
    if (name.Buffer == nullptr || name.Length == 0 || first < buffer.data() + sizeof(name) ||
        first + name.Length > buffer.data() + buffer.size())
    {
        return std::unexpected(std::string("the name it was started from can't be read"));
    }
    return placement(fns, process, std::wstring_view(name.Buffer, name.Length / sizeof(wchar_t)), held);
}
} // namespace

std::optional<std::wstring> systemVolumeNtName(std::wstring_view path, std::wstring_view systemDirectory, std::wstring_view ntdllName)
{
    // "X:\..." and nothing else: no "\\?\", no share, no drive-relative "X:name".
    const auto onDrive = [](std::wstring_view name)
    {
        return name.size() >= 3 && ((name[0] >= L'A' && name[0] <= L'Z') || (name[0] >= L'a' && name[0] <= L'z')) && name[1] == L':' &&
               name[2] == L'\\';
    };
    if (!onDrive(path) || !onDrive(systemDirectory) || !equalsOrdinalIgnoreCase(path.substr(0, 2), systemDirectory.substr(0, 2)))
    {
        return std::nullopt;
    }
    // ntdll's NT name is "\Device\<volume>" then the system folder's path on that volume and "\ntdll.dll": that ties the
    // system folder's drive to the device the kernel loaded ntdll from.
    constexpr std::wstring_view DEVICE = L"\\Device\\";
    const std::size_t deviceEnd = ntdllName.starts_with(DEVICE) ? ntdllName.find(L'\\', DEVICE.size()) : std::wstring_view::npos;
    if (deviceEnd == std::wstring_view::npos || deviceEnd == DEVICE.size() ||
        !equalsOrdinalIgnoreCase(ntdllName.substr(deviceEnd), std::wstring(systemDirectory.substr(2)) + L"\\ntdll.dll"))
    {
        return std::nullopt;
    }
    std::wstring_view rest = path.substr(2);
    if (rest.size() > 1 && rest.ends_with(L'\\'))
    {
        rest.remove_suffix(1);
    }
    std::wstring name = std::wstring(ntdllName.substr(0, deviceEnd)) + std::wstring(rest);
    // Plain names only, as the walk takes them (no ".", "..", empty name or trailing separator), and a stream never.
    if (rest.contains(L':') || !splitNtName(name).has_value())
    {
        return std::nullopt;
    }
    return name;
}

std::optional<std::wstring> systemDirectoryNtName(std::wstring_view systemDirectory, std::wstring_view ntdllName)
{
    return systemVolumeNtName(systemDirectory, systemDirectory, ntdllName);
}

namespace
{
/// This process's ntdll.dll's NT name as the kernel mapped it, or empty when it can't be read.
[[nodiscard]] std::wstring ntdllMappedName()
{
    std::wstring ntdll(IMAGE_NAME_CHARS, L'\0');
    const DWORD named = GetMappedFileNameW(GetCurrentProcess(), GetModuleHandleW(L"ntdll.dll"), ntdll.data(), IMAGE_NAME_CHARS);
    if (named == 0 || named >= IMAGE_NAME_CHARS - 1)
    {
        return {};
    }
    ntdll.resize(named);
    return ntdll;
}

/// GetSystemDirectoryW's path ("C:\WINDOWS\system32"), or empty when it can't be read.
[[nodiscard]] std::wstring systemDirectoryPath()
{
    std::array<wchar_t, MAX_PATH> systemDirectory{};
    const UINT length = GetSystemDirectoryW(systemDirectory.data(), static_cast<UINT>(systemDirectory.size()));
    if (length == 0 || length >= systemDirectory.size())
    {
        return {};
    }
    return {systemDirectory.data(), length};
}

/// systemVolumeNtName() with this system's folder and this process's ntdll.dll.
[[nodiscard]] std::optional<std::wstring> onSystemVolume(std::wstring_view path)
{
    const std::wstring systemDirectory = systemDirectoryPath();
    const std::wstring ntdll = ntdllMappedName();
    if (systemDirectory.empty() || ntdll.empty())
    {
        return std::nullopt;
    }
    return systemVolumeNtName(path, systemDirectory, ntdll);
}
} // namespace

std::optional<std::wstring> systemDirectoryNtName()
{
    const std::wstring systemDirectory = systemDirectoryPath();
    const std::wstring ntdll = ntdllMappedName();
    if (systemDirectory.empty() || ntdll.empty())
    {
        return std::nullopt;
    }
    return systemDirectoryNtName(systemDirectory, ntdll);
}

std::optional<std::wstring> packageInstallFolder(HANDLE process)
{
    UINT32 length = 0;
    if (GetPackageFullName(process, &length, nullptr) != ERROR_INSUFFICIENT_BUFFER || length == 0)
    {
        return std::nullopt; // APPMODEL_ERROR_NO_PACKAGE: not packaged
    }
    std::wstring fullName(length, L'\0');
    if (GetPackageFullName(process, &length, fullName.data()) != ERROR_SUCCESS)
    {
        return std::nullopt;
    }
    fullName.resize(std::wcslen(fullName.c_str()));
    UINT32 pathLength = 0;
    if (GetPackagePathByFullName(fullName.c_str(), &pathLength, nullptr) != ERROR_INSUFFICIENT_BUFFER || pathLength == 0)
    {
        return std::nullopt;
    }
    std::wstring path(pathLength, L'\0');
    if (GetPackagePathByFullName(fullName.c_str(), &pathLength, path.data()) != ERROR_SUCCESS)
    {
        return std::nullopt;
    }
    path.resize(std::wcslen(path.c_str()));
    return onSystemVolume(path);
}

std::optional<std::wstring> programFilesFolder()
{
    UniqueCoTaskMem<wchar_t> path;
    // Freed whether or not the call succeeded, as SHGetKnownFolderPath's contract asks. Its own statement: std::out_ptr
    // sets path only when the full expression ends.
    const HRESULT result = SHGetKnownFolderPath(FOLDERID_ProgramFiles, KF_FLAG_DEFAULT, nullptr, std::out_ptr(path));
    if (FAILED(result) || path == nullptr)
    {
        return std::nullopt;
    }
    return onSystemVolume(path.get());
}

KernelImageAnswer askWhetherImageFile(const ImageFileFunctions& fns, HANDLE process, std::int32_t pid, HANDLE file)
{
    if (fns.ntQueryInformationProcess == nullptr || fns.openProcess == nullptr || fns.reOpenFile == nullptr)
    {
        return {
            .answer = ImageFileAnswer::NotAsked,
            .why = "Windows' calls to ask which file it runs aren't available",
            .windowsRefused = false,
        };
    }
    // The caller's handle has limited query access, which ProcessImageFileMapping refuses: a second one, checked to be
    // the same process object, so a PID reused since isn't asked about.
    const UniqueHandle asker(fns.openProcess(PROCESS_QUERY_INFORMATION, FALSE, static_cast<DWORD>(pid)));
    if (!asker)
    {
        const DWORD error = GetLastError();
        if (error == ERROR_ACCESS_DENIED && readRefusedByPrivilege(evidenceFor(fns, process, pid)))
        {
            return {
                .answer = ImageFileAnswer::NotAsked,
                .why = "it runs as another account or with more privilege, which only an administrator can ask about",
                .windowsRefused = true,
            };
        }
        if (error == ERROR_ACCESS_DENIED)
        {
            return {.answer = ImageFileAnswer::NotAsked, .why = "the process refuses to be asked", .windowsRefused = false};
        }
        return {
            .answer = ImageFileAnswer::NotAsked,
            .why = std::format("the process can't be opened to ask: {}", describe(error)),
            .windowsRefused = false,
        };
    }
    if (fns.compareObjectHandles != nullptr && fns.compareObjectHandles(process, asker.get()) == 0)
    {
        return {.answer = ImageFileAnswer::NotAsked, .why = "its process ID now names another process", .windowsRefused = false};
    }
    // The question needs FILE_EXECUTE on the file: the same file, reopened from the held handle and never by a name.
    const UniqueHandle executable(
        fns.reOpenFile(file, SYNCHRONIZE | FILE_EXECUTE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, 0));
    if (!executable)
    {
        const DWORD error = GetLastError();
        // A file the user may read but not run, a packaged app's under WindowsApps: Windows' refusal only if TaskSmack's
        // account couldn't have arranged it, which openProcessImageFile() checks at the name the process was started
        // from before it keeps the binding.
        if (error == ERROR_ACCESS_DENIED)
        {
            return {
                .answer = ImageFileAnswer::NotAsked,
                .why = isPackagedProcess(fns, process) ? "it is a packaged app, whose file TaskSmack may read but not ask about"
                                                       : "its file's permissions don't let TaskSmack ask",
                .windowsRefused = true,
            };
        }
        return {
            .answer = ImageFileAnswer::NotAsked,
            .why = std::format("its file can't be opened to ask: {}", describe(error)),
            .windowsRefused = false,
        };
    }
    HANDLE question = executable.get();
    const LONG status = fns.ntQueryInformationProcess(
        asker.get(), PROCESS_IMAGE_FILE_MAPPING_CLASS, static_cast<void*>(&question), sizeof(question), nullptr);
    // Only STATUS_SUCCESS is Windows' yes: a nonzero success or informational status isn't the recognized answer.
    if (status == 0)
    {
        return {.answer = ImageFileAnswer::IsItsImage, .why = {}, .windowsRefused = false};
    }
    if (status == STATUS_UNSUCCESSFUL_VALUE)
    {
        return {.answer = ImageFileAnswer::IsntItsImage, .why = {}, .windowsRefused = false};
    }
    if (status == STATUS_INVALID_INFO_CLASS_VALUE || status == STATUS_NOT_IMPLEMENTED_VALUE)
    {
        return {.answer = ImageFileAnswer::NotAsked, .why = "this version of Windows can't be asked", .windowsRefused = true};
    }
    return {
        .answer = ImageFileAnswer::NotAsked,
        .why = std::format("the answer was NTSTATUS 0x{:08X}", static_cast<ULONG>(status)),
        .windowsRefused = false,
    };
}

std::expected<HeldImageFile, std::string>
openProcessImageFile(const ImageFileFunctions& fns, HANDLE process, std::int32_t pid, std::string_view notDone, ImageFileCache* cache)
{
    if (fns.ntQueryInformationProcess == nullptr || fns.getMappedFileName == nullptr)
    {
        return std::unexpected(std::string("Its executable can't be read: Windows' calls to find it aren't available"));
    }
    SectionImageInformation info{};
    ULONG written = 0;
    const LONG status = fns.ntQueryInformationProcess(process, PROCESS_IMAGE_INFORMATION_CLASS, &info, sizeof(info), &written);
    if (status < 0)
    {
        // The kernel's own processes (Registry, Memory Compression, Secure System) have no image file.
        return std::unexpected(
            std::format("Its executable can't be read: its image can't be found (NTSTATUS 0x{:08X})", static_cast<ULONG>(status)));
    }
    if (info.TransferAddress == nullptr)
    {
        return std::unexpected(std::string("Its executable can't be read: Windows reports no image for it"));
    }
    const std::expected<ImageLocation, std::string> image = locateImage(fns, process, pid, info.TransferAddress, notDone);
    if (!image.has_value())
    {
        // A query that failed because the process has ended says so. A protected process (or PPL) may not show its
        // memory map at all: said so, only when it is one, rather than that its image is elsewhere or can't be read.
        // It is never looked up by its path instead.
        if (hasExited(fns, process))
        {
            return std::unexpected(std::format("Process {} has exited", pid));
        }
        if (isProtectedProcess(fns, process))
        {
            return std::unexpected(withNotDone(std::string(PROTECTED_REFUSAL), notDone));
        }
        return std::unexpected(image.error());
    }
    // Shared for read only, so the file held can't be renamed, deleted or written while it is held. The image comparison,
    // the hash and the signature check each read it again through this handle, which is sound because nothing can write
    // it in between (#4986, measured on NTFS and pinned by WindowsImageBindingRealTest): a writable view or section of
    // the file made before this open, even with its handles closed, fails this open as a sharing violation; once it is
    // held, a writer is refused, and a writable section needs one; and a running image's file refuses writers anyway.
    std::expected<UniqueHandle, std::string> opened =
        openNtName(fns, image->name, {.access = GENERIC_READ, .share = FILE_SHARE_READ, .sequential = true});
    if (!opened.has_value())
    {
        return std::unexpected(std::format("Its executable can't be read: {}", opened.error()));
    }
    UniqueHandle file = std::move(*opened);
    const std::expected<std::wstring, DWORD> now = mappedFileName(fns, process, image->address);
    if (!now.has_value())
    {
        if (hasExited(fns, process))
        {
            return std::unexpected(std::format("Process {} has exited", pid));
        }
        return std::unexpected(unconfirmed(std::format("its name can't be read again: {}", describe(now.error())), notDone));
    }
    const std::optional<FileIdentity> held = fileIdentity(file.get());
    if (!held.has_value())
    {
        return std::unexpected(unconfirmed("the file's identity can't be read", notDone));
    }
    const std::expected<UniqueHandle, std::string> there = openNtName(
        fns, *now, {.access = FILE_READ_ATTRIBUTES, .share = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, .sequential = false});
    if (!there.has_value())
    {
        return std::unexpected(unconfirmed(std::format("the file under its name now can't be opened: {}", there.error()), notDone));
    }
    const std::optional<FileIdentity> named = fileIdentity(there->get());
    if (!named.has_value())
    {
        return std::unexpected(unconfirmed("the identity of the file under its name now can't be read", notDone));
    }
    if (*held != *named)
    {
        return std::unexpected(imageReplaced(notDone));
    }
    LARGE_INTEGER size{};
    if (GetFileSizeEx(file.get(), &size) == 0)
    {
        return std::unexpected(unconfirmed(std::format("its size can't be read: {}", describe(GetLastError())), notDone));
    }
    // ImageFileSize is 0 where Windows doesn't fill it in (it isn't documented), and then there is no size to compare.
    if (info.ImageFileSize != 0 && std::cmp_not_equal(size.QuadPart, info.ImageFileSize))
    {
        return std::unexpected(imageReplaced(notDone));
    }
    // Before the comparison, which a decoy mapped where the image would be passes (#4075): Windows says whether the held
    // file is the one the process's image section was made from, which no mapping or name can change.
    std::string notAsked;
    bool locationConfirmed = true;
    const KernelImageAnswer kernel = askWhetherImageFile(fns, process, pid, file.get());
    switch (kernel.answer)
    {
    case ImageFileAnswer::IsItsImage:
        break;
    case ImageFileAnswer::IsntItsImage:
        return std::unexpected(notItsImage(notDone));
    case ImageFileAnswer::NotAsked:
    {
        // An image found only by the PEB's hint is bound by Windows' answer alone. One at its entry point keeps the
        // binding it had only when Windows, not the process or its user, kept the question from being asked, and the
        // held file is the one at the name the kernel recorded when it created the process (a packaged app's file
        // mapped as a decoy isn't, nor is anything a hidden token in another session hides).
        if (!image->atEntryPoint || !kernel.windowsRefused)
        {
            return std::unexpected(unconfirmed(kernel.why, notDone));
        }
        const std::expected<PlacedBy, std::string> placed = creationPlacement(fns, process, *held);
        if (!placed.has_value())
        {
            return std::unexpected(unconfirmed(std::format("{}, and {}", kernel.why, placed.error()), notDone));
        }
        // Bound either way (#5239), but confirmed only where Windows placed everything: an administrator's folder (a
        // vendor's under Program Files) is one an elevated process of TaskSmack's user could have made.
        locationConfirmed = *placed == PlacedBy::Windows;
        notAsked = std::format("its file wasn't confirmed by Windows as the one it started from: {}", kernel.why);
        break;
    }
    }
    std::expected<std::string, std::string> compared =
        compareWithImage(fns, process, pid, image->address, image->atEntryPoint, file.get(), size.QuadPart, notDone, cache);
    if (!compared.has_value())
    {
        return std::unexpected(std::move(compared.error()));
    }
    std::string note = std::move(*compared);
    if (!notAsked.empty())
    {
        note = note.empty() ? std::move(notAsked) : std::format("{}; {}", note, notAsked);
    }
    return HeldImageFile{.file = std::move(file), .notCompared = std::move(note), .locationConfirmed = locationConfirmed};
}

std::wstring heldFileName(HANDLE file)
{
    const auto finalName = [file](DWORD flags) -> std::wstring
    {
        std::wstring name(IMAGE_NAME_CHARS, L'\0');
        const DWORD length = GetFinalPathNameByHandleW(file, name.data(), IMAGE_NAME_CHARS, flags);
        if (length == 0 || length >= IMAGE_NAME_CHARS)
        {
            return {};
        }
        name.resize(length);
        return name;
    };
    if (const std::wstring dos = finalName(FILE_NAME_NORMALIZED | VOLUME_NAME_DOS); !dos.empty())
    {
        return dos;
    }
    if (const std::wstring nt = finalName(FILE_NAME_NORMALIZED | VOLUME_NAME_NT); !nt.empty())
    {
        return L"\\\\?\\GLOBALROOT" + nt;
    }
    return {};
}

std::string versionInfoString(std::span<BYTE> block, std::wstring_view key)
{
    // VerQueryValueW hands back a pointer and the length the block's own node declares, which a file can make up
    // (#4057): only bytes inside block are read, however long a value says it is.
    const BYTE* const begin = block.data();
    const BYTE* const end = begin + block.size();
    const auto inBlock = [begin, end](LPVOID value) -> std::size_t
    {
        const auto* const at = static_cast<const BYTE*>(value);
        return (at == nullptr || at < begin || at >= end) ? 0 : static_cast<std::size_t>(end - at);
    };
    const auto textAt = [block, &inBlock](const std::wstring& subBlock) -> std::string
    {
        LPVOID value = nullptr;
        UINT length = 0;
        if (VerQueryValueW(block.data(), subBlock.c_str(), &value, &length) == 0 || length == 0)
        {
            return {};
        }
        // A StringFileInfo value is a wide string, length characters with its terminator, inside block.
        const std::size_t room = inBlock(value) / sizeof(wchar_t);
        const auto* const text = static_cast<const wchar_t*>(value);
        std::wstring_view found(text, wcsnlen(text, std::min<std::size_t>(length, room)));
        found = found.substr(0, found.find_last_not_of(L' ') + 1); // npos + 1 is 0: nothing but spaces is none
        return WinString::wideToUtf8(found);
    };

    // Each translation is a DWORD: the language ID in its low word, the code page in its high word. Copied out, since
    // the value needn't be aligned.
    LPVOID translations = nullptr;
    UINT translationBytes = 0;
    if (VerQueryValueW(block.data(), L"\\VarFileInfo\\Translation", &translations, &translationBytes) != 0)
    {
        const std::size_t bytes = std::min<std::size_t>(translationBytes, inBlock(translations));
        const auto* const first = static_cast<const BYTE*>(translations);
        for (std::size_t at = 0; at + sizeof(DWORD) <= bytes; at += sizeof(DWORD))
        {
            DWORD entry = 0;
            std::memcpy(&entry, first + at, sizeof(entry));
            std::string text = textAt(std::format(L"\\StringFileInfo\\{:04X}{:04X}\\{}", LOWORD(entry), HIWORD(entry), key));
            if (!text.empty())
            {
                return text;
            }
        }
    }
    // No translation table, or none of its tables has it: US English, Unicode then Windows-1252.
    if (std::string text = textAt(std::format(L"\\StringFileInfo\\040904B0\\{}", key)); !text.empty())
    {
        return text;
    }
    return textAt(std::format(L"\\StringFileInfo\\040904E4\\{}", key));
}

std::string heldFilePublisher(HANDLE file)
{
    HeldVersionBlock held = heldVersionBlock(file);
    if (held.length == 0)
    {
        return {};
    }
    return versionInfoString(held.buffer, L"CompanyName");
}

// NOLINTEND(misc-include-cleaner)

} // namespace Platform::Windows
