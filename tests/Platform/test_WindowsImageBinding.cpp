/// @file test_WindowsImageBinding.cpp
/// @brief #4075: Windows is asked whether the file a process's image was mapped from is the process's image file
/// (Windows::askWhetherImageFile(), ProcessImageFileMapping), so a decoy mapped where the image is, or named by the
/// PEB's ImageBaseAddress, is refused; an image away from its entry point (a .NET Framework executable, a relocated
/// one) is bound by that answer alone; and one at its entry point keeps its binding, with a note, only when Windows
/// kept the question from being asked and the file at the name the process was created from is the one held. A
/// mapping taken as the image must be mapped as a program (PAGE_EXECUTE_WRITECOPY). Through fakes, and on this test
/// process with the real calls, a few of them wrapped to stage the attacks: a decoy (cmd.exe, mapped here as an
/// executable image section, never run, or as an image resource) at the entry point or at the PEB's hint. Nothing here
/// is privileged, nothing is started and nothing outside the temp folder changes.

#include "Platform/ImageReadRefusal.h"
#include "Platform/PeImageMatch.h"
#include "Platform/Windows/OrdinalCase.h"
#include "Platform/Windows/WinString.h"
#include "Platform/Windows/WindowsHandles.h"
#include "Platform/Windows/WindowsImageFile.h"
#include "Platform/Windows/WindowsImageSignature.h"
#include "Platform/Windows/WindowsLocalNtFile.h"
#include "Platform/Windows/WindowsNtQuery.h"

#include <gtest/gtest.h>

// clang-format off
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <aclapi.h>   // GetSecurityInfo (an elevated test's locked file's owner)
#include <sddl.h>     // ConvertStringSecurityDescriptorToSecurityDescriptorW, ConvertStringSidToSidW
#include <shlobj.h>   // SHGetKnownFolderPath (the %ProgramFiles% lookup, #5290)
#include <tlhelp32.h> // CreateToolhelp32Snapshot (a running packaged process, #5290)
#include <winternl.h> // PROCESS_BASIC_INFORMATION, UNICODE_STRING
// clang-format on

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <expected>
#include <filesystem>
#include <format>
#include <fstream>
#include <ios>
#include <iterator>
#include <memory>
#include <optional>
#include <print>
#include <ranges>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace Platform
{
namespace
{

/// ntdll's 64-bit SECTION_IMAGE_INFORMATION, as ProcessImageInformation (class 37) fills it.
struct FakeSectionImageInformation
{
    void* transferAddress = nullptr;
    ULONG zeroBits = 0;
    SIZE_T maximumStackSize = 0;
    SIZE_T committedStackSize = 0;
    ULONG subSystemType = 0;
    ULONG subSystemVersion = 0;
    ULONG operatingSystemVersion = 0;
    USHORT imageCharacteristics = 0;
    USHORT dllCharacteristics = 0;
    USHORT machine = 0;
    BOOLEAN imageContainsCode = 0;
    UCHAR imageFlags = 0;
    ULONG loaderFlags = 0;
    ULONG imageFileSize = 0;
    ULONG checkSum = 0;
};
static_assert(sizeof(void*) != 8 || sizeof(FakeSectionImageInformation) == 64);

constexpr ULONG PROCESS_BASIC_INFORMATION_CLASS = 0;
constexpr ULONG PROCESS_IMAGE_FILE_NAME_CLASS = 27;
constexpr ULONG PROCESS_IMAGE_INFORMATION_CLASS = 37;
constexpr ULONG PROCESS_IMAGE_FILE_MAPPING_CLASS = 44;
constexpr LONG STATUS_UNSUCCESSFUL_VALUE = static_cast<LONG>(0xC0000001UL);
constexpr LONG STATUS_INVALID_INFO_CLASS_VALUE = static_cast<LONG>(0xC0000003UL);
constexpr LONG STATUS_INVALID_HANDLE_VALUE = static_cast<LONG>(0xC0000008UL);

/// The refusals, as openProcessImageFile() words them with nothing to add.
constexpr std::string_view NOT_AT_ENTRY_POINT = "Its executable's image isn't where Windows says it is, so it couldn't be confirmed";
constexpr std::string_view NOT_A_PROGRAM =
    "Its executable's image isn't mapped where Windows says it is the way Windows maps a program, so it couldn't be confirmed";
constexpr std::string_view NOT_ITS_IMAGE =
    "Its executable isn't the file Windows started the process from, so the file there isn't the image it runs";
constexpr std::string_view UNCONFIRMED = "Its executable couldn't be confirmed as the image it runs (";
constexpr std::string_view PACKAGED = "it is a packaged app, whose file TaskSmack may read but not ask about";
constexpr std::string_view NOTE = "its file wasn't confirmed by Windows as the one it started from: ";

/// @p why as the refusal unconfirmed() words it, with nothing to add.
[[nodiscard]] std::string unconfirmed(std::string_view why)
{
    return std::format("{}{})", UNCONFIRMED, why);
}

/// The NT name (\Device\HarddiskVolumeN\...) of the file at @p path, as GetMappedFileNameW writes one.
[[nodiscard]] std::wstring ntNameOf(const std::filesystem::path& path)
{
    const Windows::UniqueHandle file(CreateFileW(path.c_str(),
                                                 FILE_READ_ATTRIBUTES,
                                                 FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                                 nullptr,
                                                 OPEN_EXISTING,
                                                 FILE_ATTRIBUTE_NORMAL,
                                                 nullptr));
    if (!file)
    {
        return {};
    }
    std::wstring name(32768, L'\0');
    const DWORD length = GetFinalPathNameByHandleW(file.get(), name.data(), static_cast<DWORD>(name.size()), VOLUME_NAME_NT);
    name.resize(length);
    return name;
}

/// The NT name of the folder at @p path, or empty.
[[nodiscard]] std::wstring ntFolderNameOf(const std::filesystem::path& path)
{
    const Windows::UniqueHandle folder(CreateFileW(path.c_str(),
                                                   FILE_READ_ATTRIBUTES,
                                                   FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                                   nullptr,
                                                   OPEN_EXISTING,
                                                   FILE_FLAG_BACKUP_SEMANTICS,
                                                   nullptr));
    if (!folder)
    {
        return {};
    }
    std::wstring name(32768, L'\0');
    name.resize(GetFinalPathNameByHandleW(folder.get(), name.data(), static_cast<DWORD>(name.size()), VOLUME_NAME_NT));
    return name;
}

/// The file at @p path, open only to read its identity.
[[nodiscard]] Windows::UniqueHandle openForIdentity(const std::filesystem::path& path)
{
    return Windows::UniqueHandle(CreateFileW(path.c_str(),
                                             FILE_READ_ATTRIBUTES,
                                             FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                             nullptr,
                                             OPEN_EXISTING,
                                             FILE_ATTRIBUTE_NORMAL,
                                             nullptr));
}

/// A fake address in the faked process: an integer, never dereferenced.
[[nodiscard]] void* fakeAddress(std::uintptr_t value)
{
    return reinterpret_cast<void*>(value); // NOLINT(performance-no-int-to-ptr) - a fake address
}

/// The faked process: free memory below EXE_BASE, an image mapping from EXE_BASE to EXE_END (named mappedName), free
/// memory above. ENTRY is in the mapping; RELOCATED_ENTRY, in free memory, is where the section says the entry point
/// is when the image was mapped elsewhere. FAKE_PEB is the PEB's address; its ImageBaseAddress reads as pebImageBase.
constexpr std::uintptr_t EXE_BASE = 0x20000;
constexpr std::uintptr_t EXE_END = 0x30000;
constexpr std::uintptr_t ENTRY = EXE_BASE + 0x1234;
constexpr std::uintptr_t RELOCATED_ENTRY = 0x50000;
constexpr std::uintptr_t SPACE_END = 0x60000;
constexpr std::uintptr_t FAKE_PEB = 0x7000;

struct FakeProcess
{
    static inline std::wstring mappedName;
    static inline std::wstring creationName; // what ProcessImageFileName answers: the name at creation
    static inline ULONG imageFileSize = 3;
    static inline bool relocated = false;
    static inline bool resourceMapping = false; // the image mapping isn't mapped as a program
    static inline std::uintptr_t pebImageBase = EXE_BASE;
    static inline LONG kernelStatus = 0;                           // what ProcessImageFileMapping answers
    static inline bool askerDenied = false;                        // OpenProcess for PROCESS_QUERY_INFORMATION is refused
    static inline bool sameProcess = true;                         // what CompareObjectHandles answers
    static inline DWORD reOpenError = ERROR_SUCCESS;               // ReOpenFile fails with this, when not 0
    static inline bool couldHavePlaced = false;                    // whether the placement check says the user could change the file
    static inline std::vector<std::wstring> changeable;            // NT names of folders the placement check says the user could change
    static inline bool fileByAdministrators = false;               // whether it says an administrator owns the file (#5239)
    static inline std::vector<std::wstring> administratorsFolders; // NT names of folders it says an administrator owns
    static inline std::vector<Windows::PlacedObject> placementChecks;
    static inline std::wstring swapAtFolder;             // the folder name whose relative open triggers swap
    static inline void (*swap)() = nullptr;              // run just after that open: the folder swapped at its name
    static inline std::vector<std::wstring> denyFolders; // folder names every open of which is refused, as WindowsApps'
    static inline std::optional<ULONG> deviceType;       // what FileFsDeviceInformation says, when set
    static inline std::optional<ULONG> deviceCharacteristics;
    static inline std::optional<ULONG> fileSystemAttributes; // what FileFsAttributeInformation says, when set
    static inline ACCESS_MASK grantProbe = 0;                // except one for exactly this access
    static inline bool packaged = false;                     // whether GetPackageFullName finds a package
    static inline ReadRefusalEvidence evidence{};            // what the refusal evidence says
    // Failure knobs (#5192): each is off after reset()
    static inline DWORD vmReadError = ERROR_SUCCESS;       // OpenProcess for PROCESS_VM_READ fails with this
    static inline DWORD askerError = ERROR_SUCCESS;        // OpenProcess for PROCESS_QUERY_INFORMATION fails with this
    static inline int mappedFailFrom = 0;                  // GetMappedFileNameW fails from this call on (1 = the first)
    static inline DWORD mappedError = ERROR_ACCESS_DENIED; // ... with this error
    static inline int mappedCalls = 0;
    static inline int differFromComparison = 0; // CompareObjectHandles says another process from this call on
    static inline int queryFailFrom = 0;        // VirtualQueryEx fails from this call on
    static inline int queryCalls = 0;
    static inline bool basicQueryFails = false; // ProcessBasicInformation fails
    static inline bool noPeb = false;           // ... or answers a null PEB
    static inline bool pebUnreadable = false;   // the PEB's ImageBaseAddress can't be read
    static inline bool memoryAsZeros = false;   // every other read of the image's memory gives zeros
    static inline int creationQuery = 0;        // ProcessImageFileName: 0 answers, 1 fails, 2 answers no name
    static inline int kernelQuestions = 0;
    static inline int mappedQueries = 0;
    static inline int handleComparisons = 0;
    static inline ACCESS_MASK reOpenAccess = 0;
    static inline int tokensMade = 0;                        // identification tokens made for a placement walk (#5241)
    static inline std::optional<std::wstring> programFiles;  // what the %ProgramFiles% lookup answers (#5290)
    static inline std::optional<std::wstring> packageFolder; // what the package install folder lookup answers
    static inline int packageLookups = 0;

    static void reset(const std::filesystem::path& image)
    {
        tokensMade = 0;
        programFiles.reset();
        packageFolder.reset();
        packageLookups = 0;
        mappedName = ntNameOf(image);
        creationName = mappedName;
        imageFileSize = 3;
        relocated = false;
        resourceMapping = false;
        pebImageBase = EXE_BASE;
        kernelStatus = 0;
        askerDenied = false;
        sameProcess = true;
        reOpenError = ERROR_SUCCESS;
        couldHavePlaced = false;
        changeable.clear();
        fileByAdministrators = false;
        administratorsFolders.clear();
        placementChecks.clear();
        swapAtFolder.clear();
        swap = nullptr;
        denyFolders.clear();
        deviceType.reset();
        deviceCharacteristics.reset();
        fileSystemAttributes.reset();
        grantProbe = 0;
        packaged = false;
        evidence = ReadRefusalEvidence{.tokenShowsPrivilege = false, .theirSession = 1, .ourSession = 1};
        vmReadError = ERROR_SUCCESS;
        askerError = ERROR_SUCCESS;
        mappedFailFrom = 0;
        mappedError = ERROR_ACCESS_DENIED;
        mappedCalls = 0;
        differFromComparison = 0;
        queryFailFrom = 0;
        queryCalls = 0;
        basicQueryFails = false;
        noPeb = false;
        pebUnreadable = false;
        memoryAsZeros = false;
        creationQuery = 0;
        kernelQuestions = 0;
        mappedQueries = 0;
        handleComparisons = 0;
        reOpenAccess = 0;
    }

    static LONG NTAPI ntQueryInformationProcess(HANDLE /*process*/, ULONG infoClass, PVOID info, ULONG length, PULONG written)
    {
        if (infoClass == PROCESS_IMAGE_INFORMATION_CLASS && length >= sizeof(FakeSectionImageInformation))
        {
            const FakeSectionImageInformation image{
                .transferAddress = fakeAddress(relocated ? RELOCATED_ENTRY : ENTRY),
                .imageFileSize = imageFileSize,
            };
            std::memcpy(info, &image, sizeof(image));
            if (written != nullptr)
            {
                *written = sizeof(image);
            }
            return 0;
        }
        if (infoClass == PROCESS_BASIC_INFORMATION_CLASS && length >= sizeof(PROCESS_BASIC_INFORMATION))
        {
            if (basicQueryFails)
            {
                return STATUS_INVALID_INFO_CLASS_VALUE;
            }
            PROCESS_BASIC_INFORMATION basic{};
            basic.PebBaseAddress = noPeb ? nullptr : static_cast<PPEB>(fakeAddress(FAKE_PEB));
            std::memcpy(info, &basic, sizeof(basic));
            if (written != nullptr)
            {
                *written = sizeof(basic);
            }
            return 0;
        }
        if (infoClass == PROCESS_IMAGE_FILE_NAME_CLASS)
        {
            if (creationQuery == 1)
            {
                return STATUS_INVALID_INFO_CLASS_VALUE;
            }
            if (creationQuery == 2)
            {
                std::memset(info, 0, sizeof(UNICODE_STRING)); // no characters, no buffer
                return 0;
            }
            // As the kernel writes it: the UNICODE_STRING, then its characters right after it.
            const std::size_t bytes = creationName.size() * sizeof(wchar_t);
            if (length < sizeof(UNICODE_STRING) + bytes)
            {
                return STATUS_INVALID_INFO_CLASS_VALUE;
            }
            auto* const text = static_cast<std::byte*>(info) + sizeof(UNICODE_STRING);
            std::memcpy(text, creationName.data(), bytes);
            UNICODE_STRING name{};
            name.Length = static_cast<USHORT>(bytes);
            name.MaximumLength = static_cast<USHORT>(bytes);
            name.Buffer = reinterpret_cast<PWSTR>(text); // the characters just written
            std::memcpy(info, &name, sizeof(name));
            return 0;
        }
        if (infoClass == PROCESS_IMAGE_FILE_MAPPING_CLASS && length == sizeof(HANDLE))
        {
            ++kernelQuestions;
            return kernelStatus;
        }
        return STATUS_INVALID_INFO_CLASS_VALUE;
    }
    static DWORD WINAPI getMappedFileName(HANDLE /*process*/, LPVOID address, LPWSTR name, DWORD size)
    {
        const auto at = reinterpret_cast<std::uintptr_t>(address);
        if (mappedFailFrom != 0 && ++mappedCalls >= mappedFailFrom)
        {
            SetLastError(mappedError);
            return 0;
        }
        if (at < EXE_BASE || at >= EXE_END)
        {
            SetLastError(ERROR_INVALID_ADDRESS);
            return 0;
        }
        ++mappedQueries;
        const DWORD count = std::min<DWORD>(size, static_cast<DWORD>(mappedName.size()));
        std::copy_n(mappedName.begin(), count, name);
        return count;
    }
    static SIZE_T WINAPI virtualQueryEx(HANDLE /*process*/, LPCVOID address, PMEMORY_BASIC_INFORMATION info, SIZE_T size)
    {
        const auto at = reinterpret_cast<std::uintptr_t>(address);
        if (queryFailFrom != 0 && ++queryCalls >= queryFailFrom)
        {
            SetLastError(ERROR_NOACCESS);
            return 0;
        }
        if (at >= SPACE_END || size < sizeof(MEMORY_BASIC_INFORMATION))
        {
            SetLastError(ERROR_INVALID_PARAMETER);
            return 0;
        }
        const bool image = at >= EXE_BASE && at < EXE_END;
        *info = MEMORY_BASIC_INFORMATION{};
        info->BaseAddress = fakeAddress(image ? EXE_BASE : at);
        info->AllocationBase = image ? fakeAddress(EXE_BASE) : nullptr;
        const DWORD programProtect = resourceMapping ? PAGE_READONLY : PAGE_EXECUTE_WRITECOPY;
        info->AllocationProtect = image ? programProtect : 0;
        info->RegionSize = image ? EXE_END - EXE_BASE : 0x1000;
        info->State = image ? MEM_COMMIT : MEM_FREE;
        info->Type = image ? MEM_IMAGE : 0;
        return sizeof(MEMORY_BASIC_INFORMATION);
    }
    /// Only the PEB's ImageBaseAddress reads; the image's memory doesn't, so a comparison can't be made.
    static BOOL WINAPI readProcessMemory(HANDLE /*process*/, LPCVOID address, LPVOID buffer, SIZE_T size, SIZE_T* read)
    {
        if (reinterpret_cast<std::uintptr_t>(address) == FAKE_PEB + (2 * sizeof(void*)) && size == sizeof(void*) && !pebUnreadable)
        {
            std::memcpy(buffer, &pebImageBase, sizeof(void*));
            *read = size;
            return TRUE;
        }
        if (memoryAsZeros)
        {
            std::memset(buffer, 0, size);
            *read = size;
            return TRUE;
        }
        SetLastError(ERROR_PARTIAL_COPY);
        return FALSE;
    }
    /// This test process, for query only (what the image check asks for is never more than it needs here).
    static HANDLE WINAPI openProcess(DWORD access, BOOL /*inherit*/, DWORD /*pid*/)
    {
        if (askerDenied && (access & PROCESS_QUERY_INFORMATION) != 0)
        {
            SetLastError(ERROR_ACCESS_DENIED);
            return nullptr;
        }
        if (askerError != ERROR_SUCCESS && (access & PROCESS_QUERY_INFORMATION) != 0)
        {
            SetLastError(askerError);
            return nullptr;
        }
        if (vmReadError != ERROR_SUCCESS && (access & PROCESS_VM_READ) != 0)
        {
            SetLastError(vmReadError);
            return nullptr;
        }
        return OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, GetCurrentProcessId());
    }
    static BOOL WINAPI compareObjectHandles(HANDLE /*first*/, HANDLE /*second*/)
    {
        ++handleComparisons;
        return (sameProcess && (differFromComparison == 0 || handleComparisons < differFromComparison)) ? TRUE : FALSE;
    }
    static HANDLE WINAPI reOpenFile(HANDLE file, DWORD access, DWORD share, DWORD flags)
    {
        reOpenAccess = access;
        if (reOpenError != ERROR_SUCCESS)
        {
            SetLastError(reOpenError);
            return INVALID_HANDLE_VALUE;
        }
        return ReOpenFile(file, access, share, flags);
    }
    /// The handle must be a real one, a folder exactly when @p kind says so: the user for the file when couldHavePlaced,
    /// for a folder whose NT name is in changeable, and for anything else wrong; an administrator for the file when
    /// fileByAdministrators and for a folder in administratorsFolders (#5239); else Windows.
    static Windows::PlacedBy whoCouldHavePlaced(HANDLE object, Windows::PlacedObject kind, Windows::PlacementToken& token)
    {
        using Windows::PlacedBy;
        placementChecks.push_back(kind);
        static_cast<void>(token.get()); // as the system's asks for it, at every AccessCheck
        BY_HANDLE_FILE_INFORMATION info{};
        if (GetFileInformationByHandle(object, &info) == 0 ||
            ((info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) == (kind == Windows::PlacedObject::File))
        {
            return PlacedBy::User;
        }
        if (kind == Windows::PlacedObject::File)
        {
            if (couldHavePlaced)
            {
                return PlacedBy::User;
            }
            return fileByAdministrators ? PlacedBy::Administrators : PlacedBy::Windows;
        }
        std::wstring name(32768, L'\0');
        name.resize(GetFinalPathNameByHandleW(object, name.data(), static_cast<DWORD>(name.size()), VOLUME_NAME_NT));
        const auto named = [&name](const std::vector<std::wstring>& folders)
        {
            return std::ranges::any_of(folders,
                                       [&name](const std::wstring& folder)
                                       { return CompareStringOrdinal(name.c_str(), -1, folder.c_str(), -1, TRUE) == CSTR_EQUAL; });
        };
        if (name.empty() || named(changeable))
        {
            return PlacedBy::User;
        }
        return named(administratorsFolders) ? PlacedBy::Administrators : PlacedBy::Windows;
    }
    /// NtQueryVolumeInformationFile, its device type and characteristics (class 4) or file system attributes (class 5)
    /// replaced when set.
    static NTSTATUS NTAPI ntQueryVolumeInformationFile(HANDLE file, PIO_STATUS_BLOCK status, PVOID info, ULONG length, ULONG infoClass)
    {
        const NTSTATUS result = Windows::systemLocalFileFunctions().ntQueryVolumeInformationFile(file, status, info, length, infoClass);
        if (result >= 0 && infoClass == 4 && length >= 2 * sizeof(ULONG))
        {
            auto* const fields = static_cast<ULONG*>(info);
            fields[0] = deviceType.value_or(fields[0]);
            fields[1] = deviceCharacteristics.value_or(fields[1]);
        }
        if (result >= 0 && infoClass == 5 && length >= sizeof(ULONG) && fileSystemAttributes.has_value())
        {
            *static_cast<ULONG*>(info) = *fileSystemAttributes;
        }
        return result;
    }
    /// NtCreateFile, then swap() after the relative open of the folder named swapAtFolder.
    static NTSTATUS NTAPI ntCreateFile(PHANDLE handle,
                                       ACCESS_MASK access,
                                       POBJECT_ATTRIBUTES attributes,
                                       PIO_STATUS_BLOCK status,
                                       PLARGE_INTEGER size,
                                       ULONG fileAttributes,
                                       ULONG share,
                                       ULONG disposition,
                                       ULONG options,
                                       PVOID ea,
                                       ULONG eaLength)
    {
        if (!denyFolders.empty() && (options & FILE_DIRECTORY_FILE) != 0 && attributes->ObjectName != nullptr)
        {
            const std::wstring_view name(attributes->ObjectName->Buffer, attributes->ObjectName->Length / sizeof(wchar_t));
            const std::size_t slash = name.rfind(L'\\');
            if (std::ranges::contains(denyFolders, name.substr(slash == std::wstring_view::npos ? 0 : slash + 1)) &&
                (grantProbe == 0 || access != grantProbe))
            {
                return static_cast<NTSTATUS>(0xC0000022L); // STATUS_ACCESS_DENIED
            }
        }
        const NTSTATUS result = Windows::systemLocalFileFunctions().ntCreateFile(
            handle, access, attributes, status, size, fileAttributes, share, disposition, options, ea, eaLength);
        if (result >= 0 && swap != nullptr && attributes->RootDirectory != nullptr && attributes->ObjectName != nullptr &&
            std::wstring_view(attributes->ObjectName->Buffer, attributes->ObjectName->Length / sizeof(wchar_t)) == swapAtFolder)
        {
            swap();
        }
        return result;
    }
    static LONG WINAPI getPackageFullName(HANDLE /*process*/, UINT32* length, PWSTR /*name*/)
    {
        *length = packaged ? 64 : 0;
        return packaged ? ERROR_INSUFFICIENT_BUFFER : APPMODEL_ERROR_NO_PACKAGE;
    }
    static ReadRefusalEvidence refusalEvidence(HANDLE /*process*/, std::int32_t /*pid*/)
    {
        return evidence;
    }
    /// The system's token, counted.
    static Windows::UniqueHandle identificationToken()
    {
        ++tokensMade;
        return Windows::identificationToken();
    }

    static std::optional<std::wstring> packageInstallFolder(HANDLE /*process*/)
    {
        ++packageLookups;
        return packageFolder;
    }
    static std::optional<std::wstring> programFilesFolder()
    {
        return programFiles;
    }

    /// Every call faked but the file opens. @p compare: whether the image's memory can be read (fails: unreadable),
    /// which an image away from its entry point needs for its PEB.
    [[nodiscard]] static Windows::ImageFileFunctions functions(bool compare)
    {
        return {
            .ntQueryInformationProcess = &ntQueryInformationProcess,
            .getMappedFileName = &getMappedFileName,
            .virtualQueryEx = &virtualQueryEx,
            .getExitCodeProcess = nullptr,
            .getProcessInformation = nullptr,
            .readProcessMemory = compare ? &readProcessMemory : nullptr,
            .openProcess = &openProcess,
            .compareObjectHandles = &compareObjectHandles,
            .localFile =
                {
                    .ntCreateFile = &ntCreateFile,
                    .ntQueryVolumeInformationFile = &ntQueryVolumeInformationFile,
                    .getFileInformationByHandleEx = Windows::systemLocalFileFunctions().getFileInformationByHandleEx,
                },
            .reOpenFile = &reOpenFile,
            .whoCouldHavePlaced = &whoCouldHavePlaced,
            .getPackageFullName = &getPackageFullName,
            .refusalEvidence = &refusalEvidence,
            .identificationToken = &identificationToken,
            .readFile = nullptr,
            .packageInstallFolder = &packageInstallFolder,
            .programFilesFolder = &programFilesFolder,
        };
    }
};

constexpr std::int32_t FAKE_PID = 4242;

class WindowsImageBindingTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        m_Image = fileNamed(L".exe");
        std::ofstream(m_Image, std::ios::binary) << "abc";
        FakeProcess::reset(m_Image);
        ASSERT_FALSE(FakeProcess::mappedName.empty());
    }
    void TearDown() override
    {
        std::error_code ec;
        std::filesystem::remove(m_Image, ec);
        std::filesystem::remove(m_Other, ec);
        for (const std::filesystem::path& folder : m_Folders)
        {
            std::filesystem::remove_all(folder, ec);
        }
    }

    /// A path in the temp folder, this process's and this test's own, ending in @p suffix.
    [[nodiscard]] static std::filesystem::path fileNamed(std::wstring_view suffix)
    {
        const auto* const info = ::testing::UnitTest::GetInstance()->current_test_info();
        std::filesystem::path path =
            std::filesystem::temp_directory_path() / std::format("tasksmack-image-binding-{}-{}", GetCurrentProcessId(), info->name());
        path += suffix;
        return path;
    }

    /// The faked process created from another file than the one mapped: the attacker's own exe, while the mapping at
    /// its entry point is a decoy's.
    void createdFromAnotherFile()
    {
        m_Other = fileNamed(L"-started.exe");
        std::ofstream(m_Other, std::ios::binary) << "xyz";
        FakeProcess::creationName = ntNameOf(m_Other);
    }

    [[nodiscard]] static std::expected<Windows::HeldImageFile, std::string> bind(bool compare)
    {
        return Windows::openProcessImageFile(FakeProcess::functions(compare), GetCurrentProcess(), FAKE_PID, {});
    }

    std::filesystem::path m_Image;
    std::filesystem::path m_Other;
    std::vector<std::filesystem::path> m_Folders;
};

// Without the calls that ask Windows, no image is bound (#4075): one away from its entry point is refused as before
// (#4057), with nothing looked up by a name, and one at it says Windows can't be asked.
TEST_F(WindowsImageBindingTest, WithoutTheCallsToAskWindowsNoImageIsBound)
{
    FakeProcess::relocated = true;
    Windows::ImageFileFunctions fns = FakeProcess::functions(true);
    fns.reOpenFile = nullptr;
    const auto away = Windows::openProcessImageFile(fns, GetCurrentProcess(), FAKE_PID, {});
    ASSERT_FALSE(away.has_value());
    EXPECT_EQ(away.error(), NOT_AT_ENTRY_POINT);
    EXPECT_EQ(FakeProcess::mappedQueries, 0);

    FakeProcess::reset(m_Image);
    fns = FakeProcess::functions(false);
    fns.reOpenFile = nullptr;
    const auto atEntry = Windows::openProcessImageFile(fns, GetCurrentProcess(), FAKE_PID, {});
    ASSERT_FALSE(atEntry.has_value());
    EXPECT_EQ(atEntry.error(), unconfirmed("Windows' calls to ask which file it runs aren't available"));

    fns = FakeProcess::functions(false);
    fns.openProcess = nullptr;
    const auto noOpen = Windows::openProcessImageFile(fns, GetCurrentProcess(), FAKE_PID, {});
    ASSERT_FALSE(noOpen.has_value());
    EXPECT_EQ(noOpen.error(), unconfirmed("Windows' calls to ask which file it runs aren't available"));
    EXPECT_EQ(FakeProcess::kernelQuestions, 0);
}

// #4057's attack, aimed at the PEB's hint: the process points its ImageBaseAddress at a decoy it mapped (padded to the
// decoy's size). Windows says the decoy isn't the file the process was started from, so it is refused.
TEST_F(WindowsImageBindingTest, ADecoyNamedByThePebIsRefusedByWindowsAnswer)
{
    FakeProcess::relocated = true;
    FakeProcess::kernelStatus = STATUS_UNSUCCESSFUL_VALUE;
    const auto refused = bind(true);
    ASSERT_FALSE(refused.has_value());
    EXPECT_EQ(refused.error(), NOT_ITS_IMAGE);
    EXPECT_EQ(FakeProcess::kernelQuestions, 1);
    EXPECT_EQ(FakeProcess::reOpenAccess, static_cast<ACCESS_MASK>(SYNCHRONIZE | FILE_EXECUTE));
}

// The hint is only taken where an image mapping made to run starts: free memory, a page inside a mapping, or a mapping
// made as a resource refuses the image.
TEST_F(WindowsImageBindingTest, AHintThatIsntWhereAProgramMappingStartsIsRefused)
{
    FakeProcess::relocated = true;
    for (const std::uintptr_t hint : {RELOCATED_ENTRY, EXE_BASE + 0x1000, std::uintptr_t{0}})
    {
        FakeProcess::pebImageBase = hint;
        const auto refused = bind(true);
        ASSERT_FALSE(refused.has_value()) << std::format("{:#x}", hint);
        EXPECT_EQ(refused.error(), NOT_AT_ENTRY_POINT) << std::format("{:#x}", hint);
    }
    FakeProcess::pebImageBase = EXE_BASE;
    FakeProcess::resourceMapping = true;
    const auto resource = bind(true);
    ASSERT_FALSE(resource.has_value());
    EXPECT_EQ(resource.error(), NOT_AT_ENTRY_POINT);
    EXPECT_EQ(FakeProcess::kernelQuestions, 0);
}

// A decoy mapped as a resource where the entry point is (LoadLibraryExW(LOAD_LIBRARY_AS_IMAGE_RESOURCE), or a
// SEC_IMAGE_NO_EXECUTE view of a packaged app's file, which needs only read access) isn't taken as the image.
TEST_F(WindowsImageBindingTest, AResourceMappingAtTheEntryPointIsRefused)
{
    FakeProcess::resourceMapping = true;
    const auto refused = bind(false);
    ASSERT_FALSE(refused.has_value());
    EXPECT_EQ(refused.error(), NOT_A_PROGRAM);
    EXPECT_EQ(FakeProcess::mappedQueries, 0);
    EXPECT_EQ(FakeProcess::kernelQuestions, 0);
}

// Windows' answer binds the file, not the memory: the image there is still compared with it (#4022), and one that can't
// be compared isn't bound.
TEST_F(WindowsImageBindingTest, AConfirmedImageAwayFromItsEntryPointIsStillCompared)
{
    FakeProcess::relocated = true;
    const auto refused = bind(true);
    ASSERT_FALSE(refused.has_value());
    EXPECT_TRUE(refused.error().starts_with(UNCONFIRMED)) << refused.error();
    EXPECT_EQ(FakeProcess::kernelQuestions, 1);
}

// Away from its entry point, the answer is the binding: any reason Windows wasn't asked refuses the image, even one
// Windows made.
TEST_F(WindowsImageBindingTest, AnImageAwayFromItsEntryPointIsRefusedWheneverWindowsIsntAsked)
{
    FakeProcess::relocated = true;
    FakeProcess::reOpenError = ERROR_ACCESS_DENIED;
    FakeProcess::packaged = true;
    const auto packagedApp = bind(true);
    ASSERT_FALSE(packagedApp.has_value());
    EXPECT_EQ(packagedApp.error(), unconfirmed(PACKAGED));

    FakeProcess::reset(m_Image);
    FakeProcess::relocated = true;
    FakeProcess::kernelStatus = STATUS_INVALID_INFO_CLASS_VALUE;
    const auto unknown = bind(true);
    ASSERT_FALSE(unknown.has_value());
    EXPECT_EQ(unknown.error(), unconfirmed("this version of Windows can't be asked"));

    FakeProcess::reset(m_Image);
    FakeProcess::relocated = true;
    FakeProcess::askerDenied = true;
    FakeProcess::evidence = {.tokenShowsPrivilege = true, .theirSession = 0, .ourSession = 1};
    const auto privileged = bind(true);
    ASSERT_FALSE(privileged.has_value());
    EXPECT_EQ(privileged.error(),
              unconfirmed("it runs as another account or with more privilege, which only an administrator can ask about"));
    EXPECT_EQ(FakeProcess::kernelQuestions, 0);
}

// The decoy at the entry point (#4075): the process's image unmapped and a signed file's image mapped at its address,
// under that file's name, with the process's exe padded to its size. Every other check passes; Windows' answer refuses it.
TEST_F(WindowsImageBindingTest, ADecoyAtTheEntryPointIsRefusedByWindowsAnswer)
{
    FakeProcess::kernelStatus = STATUS_UNSUCCESSFUL_VALUE;
    const auto refused = bind(false);
    ASSERT_FALSE(refused.has_value());
    EXPECT_EQ(refused.error(), NOT_ITS_IMAGE);
    EXPECT_EQ(FakeProcess::kernelQuestions, 1);

    FakeProcess::reset(m_Image);
    const auto bound = bind(false);
    ASSERT_TRUE(bound.has_value()) << bound.error();
    EXPECT_TRUE(bound->notCompared.empty()) << bound->notCompared;
    EXPECT_EQ(FakeProcess::kernelQuestions, 1);
}

// The handle Windows is asked through must be the process meant: a PID that names another process now isn't asked about.
TEST_F(WindowsImageBindingTest, APidThatNamesAnotherProcessNowIsntAskedAbout)
{
    FakeProcess::sameProcess = false;
    const auto refused = bind(false);
    ASSERT_FALSE(refused.has_value());
    EXPECT_EQ(refused.error(), unconfirmed("its process ID now names another process"));
    EXPECT_GE(FakeProcess::handleComparisons, 1);
    EXPECT_EQ(FakeProcess::kernelQuestions, 0);
}

// At the entry point, a question Windows kept from being asked (a packaged app's file the user may read but not run or
// change; a Windows that doesn't know it; a process of another account) leaves the binding as it was, with a note, when
// the file at the name the process was created from is the held one.
TEST_F(WindowsImageBindingTest, AtTheEntryPointARefusalWindowsMadeKeepsTheBindingWithANote)
{
    FakeProcess::reOpenError = ERROR_ACCESS_DENIED;
    FakeProcess::packaged = true;
    const auto packagedApp = bind(false);
    ASSERT_TRUE(packagedApp.has_value()) << packagedApp.error();
    EXPECT_EQ(packagedApp->notCompared, std::string(NOTE) + std::string(PACKAGED));

    FakeProcess::reset(m_Image);
    FakeProcess::kernelStatus = STATUS_INVALID_INFO_CLASS_VALUE;
    const auto unknown = bind(false);
    ASSERT_TRUE(unknown.has_value()) << unknown.error();
    EXPECT_EQ(unknown->notCompared, std::string(NOTE) + "this version of Windows can't be asked");

    FakeProcess::reset(m_Image);
    FakeProcess::askerDenied = true;
    FakeProcess::evidence = {.tokenShowsPrivilege = true, .theirSession = 1, .ourSession = 1};
    const auto privileged = bind(false);
    ASSERT_TRUE(privileged.has_value()) << privileged.error();
    EXPECT_EQ(privileged->notCompared,
              std::string(NOTE) + "it runs as another account or with more privilege, which only an administrator can ask about");
}

// The Store-app decoy (#4075 review): a same-user process pads its exe, unmaps its image and maps a packaged app's
// signed exe from WindowsApps where it was. TaskSmack may read that file but not run it, so Windows can't be asked; the
// file at the name the process was created from is still its own exe, which refuses the decoy, packaged or not.
TEST_F(WindowsImageBindingTest, APackagedAppsFileAsADecoyAtTheEntryPointIsRefused)
{
    createdFromAnotherFile();
    FakeProcess::reOpenError = ERROR_ACCESS_DENIED;
    const auto notPackaged = bind(false);
    ASSERT_FALSE(notPackaged.has_value());
    EXPECT_EQ(notPackaged.error(),
              unconfirmed("its file's permissions don't let TaskSmack ask, and the file at the name it was started from isn't this one"));

    FakeProcess::packaged = true; // package claims are a same-user process's to get (a packaged parent, a loose package)
    const auto otherFile = bind(false);
    ASSERT_FALSE(otherFile.has_value());
    EXPECT_EQ(otherFile.error(), unconfirmed(std::string(PACKAGED) + ", and the file at the name it was started from isn't this one"));

    FakeProcess::creationName = L"\\Device\\HarddiskVolume999\\gone.exe"; // a volume that isn't there
    FakeProcess::placementChecks.clear();
    const auto gone = bind(false);
    ASSERT_FALSE(gone.has_value());
    EXPECT_TRUE(gone.error().starts_with(std::format("{}{}, and the folder it was started from can't be opened: ", UNCONFIRMED, PACKAGED)))
        << gone.error();
    EXPECT_TRUE(FakeProcess::placementChecks.empty());
}

// N1 and N3 of the #4075 re-review: the process renames its own exe away and puts the decoy at the name it was created
// from, a copy of its own that it locked (OWNER RIGHTS taking its own WRITE_DAC away, so FILE_EXECUTE is denied) or a
// plain copy, then hides behind a packaged identity or a hidden token in session 0. The creation name holds the held
// file, but TaskSmack's user could have put it there (its owner, or a folder it can add files to), so neither path
// keeps the binding.
TEST_F(WindowsImageBindingTest, AFileTheUserCouldHavePutAtItsCreationNameIsRefusedOnEveryKeptPath)
{
    constexpr std::string_view PLACED = ", and TaskSmack's account could have put the file at the name it was started from";
    FakeProcess::couldHavePlaced = true;
    FakeProcess::reOpenError = ERROR_ACCESS_DENIED;
    FakeProcess::packaged = true;
    const auto packagedApp = bind(false);
    ASSERT_FALSE(packagedApp.has_value());
    EXPECT_EQ(packagedApp.error(), unconfirmed(std::string(PACKAGED) + std::string(PLACED)));
    ASSERT_GE(FakeProcess::placementChecks.size(), 3U) << "the root, each folder, then the file";
    EXPECT_EQ(FakeProcess::placementChecks.front(), Windows::PlacedObject::VolumeRoot);
    EXPECT_EQ(FakeProcess::placementChecks.back(), Windows::PlacedObject::File);

    FakeProcess::reset(m_Image);
    FakeProcess::couldHavePlaced = true;
    FakeProcess::askerDenied = true;
    FakeProcess::evidence = {.tokenShowsPrivilege = std::nullopt, .theirSession = 0, .ourSession = 1};
    const auto hiddenToken = bind(false);
    ASSERT_FALSE(hiddenToken.has_value());
    EXPECT_EQ(
        hiddenToken.error(),
        unconfirmed("it runs as another account or with more privilege, which only an administrator can ask about" + std::string(PLACED)));

    FakeProcess::reset(m_Image);
    FakeProcess::couldHavePlaced = true;
    FakeProcess::kernelStatus = STATUS_INVALID_INFO_CLASS_VALUE;
    const auto oldWindows = bind(false);
    ASSERT_FALSE(oldWindows.has_value());
    EXPECT_EQ(oldWindows.error(), unconfirmed("this version of Windows can't be asked" + std::string(PLACED)));

    // Without the check: taken as one the user could have put there.
    FakeProcess::reset(m_Image);
    FakeProcess::reOpenError = ERROR_ACCESS_DENIED;
    Windows::ImageFileFunctions fns = FakeProcess::functions(false);
    fns.whoCouldHavePlaced = nullptr;
    const auto unknown = Windows::openProcessImageFile(fns, GetCurrentProcess(), FAKE_PID, {});
    ASSERT_FALSE(unknown.has_value());
    EXPECT_EQ(unknown.error(), unconfirmed("its file's permissions don't let TaskSmack ask" + std::string(PLACED)));
}

// #5241: a walk down the name it was started from makes TaskSmack's token once for all its checks, the root, each
// folder and the file, and a walk that stops before its first check makes none.
TEST_F(WindowsImageBindingTest, AWalkToTheNameItWasStartedFromMakesOneTokenForAllItsChecks)
{
    FakeProcess::reOpenError = ERROR_ACCESS_DENIED;
    FakeProcess::packaged = true;
    const auto kept = bind(false);
    ASSERT_TRUE(kept.has_value()) << kept.error();
    ASSERT_GE(FakeProcess::placementChecks.size(), 3U) << "the root, each folder, then the file";
    EXPECT_EQ(FakeProcess::tokensMade, 1);

    FakeProcess::tokensMade = 0;
    const auto again = bind(false);
    ASSERT_TRUE(again.has_value()) << again.error();
    EXPECT_EQ(FakeProcess::tokensMade, 1) << "one a walk: the next binding's walk makes its own";

    FakeProcess::reset(m_Image);
    FakeProcess::reOpenError = ERROR_ACCESS_DENIED;
    FakeProcess::packaged = true;
    FakeProcess::deviceType = 0x2; // FILE_DEVICE_CD_ROM: refused before anything on the volume is judged
    const auto refused = bind(false);
    ASSERT_FALSE(refused.has_value());
    EXPECT_TRUE(FakeProcess::placementChecks.empty());
    EXPECT_EQ(FakeProcess::tokensMade, 0);
}

// Round three of the #4075 review: a file another account owns but the user could write (one an elevated process of
// theirs made, owned by Administrators) is rewritten as a decoy and moved into a folder the user made and then locked
// with OWNER RIGHTS. Every folder from the root down is checked, so a folder the user could change refuses the image,
// whether it is the file's own folder or one above it, and the file itself isn't reached.
TEST_F(WindowsImageBindingTest, AFolderOnTheWayTheUserCouldChangeIsRefused)
{
    constexpr std::string_view PLACED = ", and TaskSmack's account could have put the file at the name it was started from";
    const std::filesystem::path parent = m_Image.parent_path();
    for (const std::filesystem::path& folder : {parent, parent.parent_path()})
    {
        FakeProcess::reset(m_Image);
        FakeProcess::reOpenError = ERROR_ACCESS_DENIED;
        FakeProcess::packaged = true;
        FakeProcess::changeable = {ntFolderNameOf(folder)};
        ASSERT_FALSE(FakeProcess::changeable.front().empty());
        const auto refused = bind(false);
        ASSERT_FALSE(refused.has_value()) << folder.string();
        EXPECT_EQ(refused.error(), unconfirmed(std::string(PACKAGED) + std::string(PLACED))) << folder.string();
        EXPECT_EQ(FakeProcess::placementChecks.back(), Windows::PlacedObject::Folder) << folder.string();
    }
}

// #5239: a service's or an elevated app's file under a vendor's folder an elevated installer made (C:\Program
// Files\NVIDIA Corporation, owned by Administrators) binds when Windows can't be asked, as one under a folder Windows
// owns does, but with its location not confirmed: an elevated process of TaskSmack's own user makes what Administrators
// own too. The folder's place on the way, or the file itself, doesn't matter; the note is the same as a confirmed one's.
TEST_F(WindowsImageBindingTest, AnAdministratorsFolderOrFileOnTheWayBindsWithItsLocationNotConfirmed)
{
    FakeProcess::reOpenError = ERROR_ACCESS_DENIED;
    FakeProcess::packaged = true;
    const auto confirmed = bind(false);
    ASSERT_TRUE(confirmed.has_value()) << confirmed.error();
    EXPECT_TRUE(confirmed->locationConfirmed) << "every owner on the way is Windows'";

    const std::filesystem::path parent = m_Image.parent_path();
    for (const std::filesystem::path& folder : {parent, parent.parent_path()})
    {
        FakeProcess::reset(m_Image);
        FakeProcess::reOpenError = ERROR_ACCESS_DENIED;
        FakeProcess::packaged = true;
        FakeProcess::administratorsFolders = {ntFolderNameOf(folder)};
        ASSERT_FALSE(FakeProcess::administratorsFolders.front().empty());
        const auto bound = bind(false);
        ASSERT_TRUE(bound.has_value()) << folder.string() << ": " << bound.error();
        EXPECT_FALSE(bound->locationConfirmed) << folder.string();
        EXPECT_EQ(bound->notCompared, std::string(NOTE) + std::string(PACKAGED)) << folder.string();
        EXPECT_EQ(FakeProcess::placementChecks.back(), Windows::PlacedObject::File) << "the walk goes on to the file";
    }

    FakeProcess::reset(m_Image);
    FakeProcess::askerDenied = true; // a service: another account, which only an administrator can ask about
    FakeProcess::evidence = {.tokenShowsPrivilege = true, .theirSession = 0, .ourSession = 1};
    FakeProcess::fileByAdministrators = true;
    const auto service = bind(false);
    ASSERT_TRUE(service.has_value()) << service.error();
    EXPECT_FALSE(service->locationConfirmed);

    // Windows' own answer confirms the file whoever owns its folders: the placement isn't even read.
    FakeProcess::reset(m_Image);
    FakeProcess::fileByAdministrators = true;
    const auto asked = bind(false);
    ASSERT_TRUE(asked.has_value()) << asked.error();
    EXPECT_TRUE(asked->locationConfirmed);
    EXPECT_TRUE(FakeProcess::placementChecks.empty());
}

// #5239 binds an administrator's location only where the owner was the one thing missing: every other refusal stands
// with an Administrators-owned folder on the way. A folder the user could change below or above it, a file at the
// creation name that isn't the held one, Windows saying it isn't the image, an image away from its entry point, and a size
// that isn't the image's are all refused (and a file that doesn't match its image in memory: the test after
// AFileThatDiffersFromItsImageIsRefusedAndOneThatCantBeReadIsUnconfirmed).
TEST_F(WindowsImageBindingTest, AnAdministratorsFolderOnTheWayKeepsEveryOtherRefusal)
{
    constexpr std::string_view PLACED = ", and TaskSmack's account could have put the file at the name it was started from";
    const std::filesystem::path parent = m_Image.parent_path();
    const auto setUp = [&]
    {
        FakeProcess::reset(m_Image);
        FakeProcess::reOpenError = ERROR_ACCESS_DENIED;
        FakeProcess::packaged = true;
        FakeProcess::administratorsFolders = {ntFolderNameOf(parent.parent_path())};
    };

    setUp();
    FakeProcess::changeable = {ntFolderNameOf(parent)}; // the user's folder under the administrator's
    const auto userFolder = bind(false);
    ASSERT_FALSE(userFolder.has_value());
    EXPECT_EQ(userFolder.error(), unconfirmed(std::string(PACKAGED) + std::string(PLACED)));

    setUp();
    FakeProcess::couldHavePlaced = true; // the file is the user's to change
    const auto userFile = bind(false);
    ASSERT_FALSE(userFile.has_value());
    EXPECT_EQ(userFile.error(), unconfirmed(std::string(PACKAGED) + std::string(PLACED)));

    setUp();
    createdFromAnotherFile();
    const auto otherFile = bind(false);
    ASSERT_FALSE(otherFile.has_value());
    EXPECT_EQ(otherFile.error(), unconfirmed(std::string(PACKAGED) + ", and the file at the name it was started from isn't this one"));

    setUp();
    FakeProcess::reOpenError = ERROR_SUCCESS;
    FakeProcess::kernelStatus = STATUS_UNSUCCESSFUL_VALUE;
    const auto notItsImage = bind(false);
    ASSERT_FALSE(notItsImage.has_value());
    EXPECT_EQ(notItsImage.error(), NOT_ITS_IMAGE);

    setUp();
    FakeProcess::relocated = true;
    const auto away = bind(true);
    ASSERT_FALSE(away.has_value());
    EXPECT_EQ(away.error(), unconfirmed(PACKAGED));

    setUp();
    FakeProcess::imageFileSize = 4; // the file held is 3 bytes
    const auto otherSize = bind(false);
    ASSERT_FALSE(otherSize.has_value());
    EXPECT_TRUE(otherSize.error().starts_with("Its executable was renamed or replaced")) << otherSize.error();
}

/// The names in @p ntName, "\Device\HarddiskVolumeN\a\b" as {"Device", "HarddiskVolumeN", "a", "b"}.
[[nodiscard]] std::vector<std::wstring> namesIn(std::wstring_view ntName)
{
    std::vector<std::wstring> names;
    for (const auto part : std::views::split(ntName, L'\\'))
    {
        if (!std::ranges::empty(part))
        {
            names.emplace_back(std::ranges::begin(part), std::ranges::end(part));
        }
    }
    return names;
}

// A folder the user can't open at all (C:\Program Files\WindowsApps refuses even FILE_READ_ATTRIBUTES): its owner and
// permissions can't be read, so it passes only under a checked folder (not the root, where anyone may add one) and only
// when each change (FILE_ADD_FILE, FILE_ADD_SUBDIRECTORY, FILE_DELETE_CHILD, WRITE_DAC, WRITE_OWNER, DELETE) is refused
// when tried on its own; below it, names are opened whole. Its owner is never read, so an administrator could have made
// it: it binds, but not confirmed, even with every other folder and the file Windows' own (#5239 review).
TEST_F(WindowsImageBindingTest, AFolderTheUserCantOpenPassesOnlyWhenEveryChangeIsRefused)
{
    const std::vector<std::wstring> names = namesIn(FakeProcess::creationName);
    ASSERT_GE(names.size(), 5U);
    FakeProcess::reOpenError = ERROR_ACCESS_DENIED;
    FakeProcess::packaged = true;
    const auto open = bind(false);
    ASSERT_TRUE(open.has_value()) << open.error();
    EXPECT_TRUE(open->locationConfirmed) << "every folder opened and every owner on the way Windows'";

    FakeProcess::denyFolders = {names[names.size() - 2]}; // the file's own folder
    const auto kept = bind(false);
    ASSERT_TRUE(kept.has_value()) << kept.error();
    EXPECT_EQ(kept->notCompared, std::string(NOTE) + std::string(PACKAGED));
    EXPECT_EQ(FakeProcess::placementChecks.back(), Windows::PlacedObject::File);
    EXPECT_FALSE(kept->locationConfirmed) << "the unopenable folder's owner is unknown";

    for (const ACCESS_MASK change : std::array<ACCESS_MASK, 5>{FILE_ADD_FILE, FILE_ADD_SUBDIRECTORY, FILE_DELETE_CHILD, WRITE_DAC, DELETE})
    {
        FakeProcess::grantProbe = change;
        const auto refused = bind(false);
        ASSERT_FALSE(refused.has_value()) << std::format("{:#x}", change);
        EXPECT_EQ(refused.error(),
                  unconfirmed(std::string(PACKAGED) + ", and TaskSmack's account could have put the file at the name it was started from"))
            << std::format("{:#x}", change);
    }

    FakeProcess::grantProbe = 0;
    FakeProcess::denyFolders = {names[2]}; // right under the volume's root
    const auto underRoot = bind(false);
    ASSERT_FALSE(underRoot.has_value());
    EXPECT_TRUE(underRoot.error().contains("the folder it was started from can't be opened")) << underRoot.error();
}
// Two unopenable folders, one right under the other: the lower one's parent had its permissions tried but not read, so
// it isn't a checked folder, and the lower one is refused even with every change refused.
TEST_F(WindowsImageBindingTest, AnUnopenableFolderUnderAnotherIsRefused)
{
    const std::vector<std::wstring> names = namesIn(FakeProcess::creationName);
    ASSERT_GE(names.size(), 6U);
    FakeProcess::reOpenError = ERROR_ACCESS_DENIED;
    FakeProcess::packaged = true;
    FakeProcess::denyFolders = {names[names.size() - 3], names[names.size() - 2]};
    const auto refused = bind(false);
    ASSERT_FALSE(refused.has_value());
    EXPECT_TRUE(refused.error().contains("the folder it was started from can't be opened")) << refused.error();
}

/// A stand-in for %ProgramFiles%\WindowsApps in the temp folder (#5290): two packages' folders, a file in each, one in a
/// folder below the first's, and one loose in WindowsApps itself. The fakes refuse every open of a folder named
/// WindowsApps, as the real one refuses an unelevated TaskSmack.
struct WindowsAppsTree
{
    std::filesystem::path programFiles;
    std::filesystem::path windowsApps;
    std::filesystem::path package;
    std::filesystem::path otherPackage;
};

class WindowsAppsBindingTest : public WindowsImageBindingTest
{
  protected:
    void SetUp() override
    {
        WindowsImageBindingTest::SetUp();
        m_Tree.programFiles = fileNamed(L"-pf");
        m_Folders.push_back(m_Tree.programFiles);
        m_Tree.windowsApps = m_Tree.programFiles / L"WindowsApps";
        m_Tree.package = m_Tree.windowsApps / L"Contoso.App_1.0.0.0_x64__8wekyb3d8bbwe";
        m_Tree.otherPackage = m_Tree.windowsApps / L"Fabrikam.App_1.0.0.0_x64__8wekyb3d8bbwe";
        std::filesystem::create_directories(m_Tree.package / L"bin");
        std::filesystem::create_directories(m_Tree.otherPackage);
        for (const std::filesystem::path& file : {
                 m_Tree.package / L"App.exe",
                 m_Tree.package / L"bin" / L"Tool.exe",
                 m_Tree.otherPackage / L"Other.exe",
                 m_Tree.windowsApps / L"Loose.exe",
             })
        {
            std::ofstream(file, std::ios::binary) << "abc";
        }
    }

    /// The faked process as a packaged app started from @p image, which Windows can't be asked about, with
    /// %ProgramFiles% the tree's and its package's install folder @p install (nullopt: no package).
    void startedFrom(const std::filesystem::path& image, const std::optional<std::filesystem::path>& install) const
    {
        FakeProcess::reset(image);
        FakeProcess::reOpenError = ERROR_ACCESS_DENIED;
        FakeProcess::packaged = install.has_value();
        FakeProcess::denyFolders = {L"WindowsApps"};
        FakeProcess::programFiles = ntFolderNameOf(m_Tree.programFiles);
        if (install.has_value())
        {
            FakeProcess::packageFolder = ntFolderNameOf(*install);
        }
    }

    /// Whether the faked process binds with its location confirmed; a refusal fails the test.
    [[nodiscard]] static bool boundConfirmed()
    {
        const auto bound = bind(false);
        EXPECT_TRUE(bound.has_value()) << bound.error();
        return bound.has_value() && bound->locationConfirmed;
    }

    WindowsAppsTree m_Tree;
};

// #5290: a packaged process's image under its own package's install folder in the system's WindowsApps is confirmed,
// though TaskSmack can't open WindowsApps: TrustedInstaller owns it and only the AppX deployment service writes it. A
// file in a folder below the package's is confirmed too. Every other check stands: an administrator's package folder
// still leaves it not confirmed.
TEST_F(WindowsAppsBindingTest, APackagedAppUnderItsOwnPackageFolderIsConfirmed)
{
    startedFrom(m_Tree.package / L"App.exe", m_Tree.package);
    const auto bound = bind(false);
    ASSERT_TRUE(bound.has_value()) << bound.error();
    EXPECT_TRUE(bound->locationConfirmed);
    EXPECT_EQ(bound->notCompared, std::string(NOTE) + std::string(PACKAGED));
    EXPECT_EQ(FakeProcess::packageLookups, 1);
    EXPECT_EQ(FakeProcess::placementChecks.back(), Windows::PlacedObject::File) << "the walk goes on to the file";

    startedFrom(m_Tree.package / L"bin" / L"Tool.exe", m_Tree.package);
    EXPECT_TRUE(boundConfirmed()) << "a folder below the package's";

    startedFrom(m_Tree.package / L"App.exe", m_Tree.package);
    FakeProcess::administratorsFolders = {ntFolderNameOf(m_Tree.package)};
    EXPECT_FALSE(boundConfirmed()) << "an administrator's package folder";

    startedFrom(m_Tree.package / L"App.exe", m_Tree.package);
    FakeProcess::grantProbe = FILE_ADD_FILE; // WindowsApps lets the user add a file
    const auto refused = bind(false);
    ASSERT_FALSE(refused.has_value());
    EXPECT_EQ(refused.error(),
              unconfirmed(std::string(PACKAGED) + ", and TaskSmack's account could have put the file at the name it was started from"));
}

// An image under another package's folder (a decoy copied from another app, or a framework's), or loose in WindowsApps
// itself, isn't confirmed: the folder under WindowsApps must be the process's own package's install folder.
TEST_F(WindowsAppsBindingTest, AnImageUnderAnotherPackagesFolderIsntConfirmed)
{
    startedFrom(m_Tree.otherPackage / L"Other.exe", m_Tree.package);
    EXPECT_FALSE(boundConfirmed());
    EXPECT_EQ(FakeProcess::packageLookups, 1);

    startedFrom(m_Tree.package / L"App.exe", m_Tree.otherPackage);
    EXPECT_FALSE(boundConfirmed()) << "its package's folder is the other one";

    startedFrom(m_Tree.package / L"bin" / L"Tool.exe", m_Tree.package / L"bin");
    EXPECT_FALSE(boundConfirmed()) << "an install folder that isn't the one under WindowsApps";

    startedFrom(m_Tree.windowsApps / L"Loose.exe", m_Tree.package);
    EXPECT_FALSE(boundConfirmed()) << "no package folder on the way";
    EXPECT_EQ(FakeProcess::packageLookups, 0);
}

// An unpackaged process has no package to have an install folder: its image under WindowsApps isn't confirmed, and
// the system's lookup answers no folder for this test process, which runs unpackaged.
TEST_F(WindowsAppsBindingTest, AnUnpackagedProcessUnderWindowsAppsIsntConfirmed)
{
    startedFrom(m_Tree.package / L"App.exe", std::nullopt);
    EXPECT_FALSE(boundConfirmed());
    EXPECT_EQ(FakeProcess::packageLookups, 1);

    EXPECT_FALSE(Windows::packageInstallFolder(GetCurrentProcess()).has_value());
}

// A folder named WindowsApps that isn't the system's %ProgramFiles%\WindowsApps, by its parent's identity (here one in
// the temp folder, as one on another drive or anywhere else), isn't confirmed even for its own package; nor is an
// unopenable folder of another name.
TEST_F(WindowsAppsBindingTest, AWindowsAppsFolderOffTheSystemsProgramFilesIsntConfirmed)
{
    const std::optional<std::wstring> systemProgramFiles = Windows::programFilesFolder();
    ASSERT_TRUE(systemProgramFiles.has_value());
    startedFrom(m_Tree.package / L"App.exe", m_Tree.package);
    FakeProcess::programFiles = systemProgramFiles;
    EXPECT_FALSE(boundConfirmed());
    EXPECT_EQ(FakeProcess::packageLookups, 0) << "decided before the package is looked up";

    startedFrom(m_Tree.package / L"App.exe", m_Tree.package);
    FakeProcess::denyFolders = {L"WindowsApps", m_Tree.package.filename().wstring()};
    const auto underIt = bind(false);
    ASSERT_FALSE(underIt.has_value()) << "an unopenable folder under an unopenable one";

    const std::filesystem::path other = m_Tree.programFiles / L"OtherApps" / L"Contoso";
    std::filesystem::create_directories(other);
    std::ofstream(other / L"App.exe", std::ios::binary) << "abc";
    startedFrom(other / L"App.exe", other);
    FakeProcess::denyFolders = {L"OtherApps"};
    EXPECT_FALSE(boundConfirmed()) << "an unopenable folder not named WindowsApps";
    EXPECT_EQ(FakeProcess::packageLookups, 0);
}

// A lookup that fails leaves it not confirmed: no %ProgramFiles%, an install folder that can't be opened, and no
// lookups at all (TaskSmackHelper.exe's table, a test's).
TEST_F(WindowsAppsBindingTest, ALookupFailureIsntConfirmed)
{
    startedFrom(m_Tree.package / L"App.exe", m_Tree.package);
    FakeProcess::programFiles.reset();
    EXPECT_FALSE(boundConfirmed()) << "no %ProgramFiles%";

    startedFrom(m_Tree.package / L"App.exe", m_Tree.package);
    FakeProcess::packageFolder = ntFolderNameOf(m_Tree.windowsApps.parent_path()) + L"\\WindowsApps\\Missing_1.0";
    EXPECT_FALSE(boundConfirmed()) << "an install folder that isn't there";

    startedFrom(m_Tree.package / L"App.exe", m_Tree.package);
    FakeProcess::packageFolder = ntFolderNameOf(m_Tree.package) + L"\\..";
    EXPECT_FALSE(boundConfirmed()) << "an install folder name that can't be opened as it is";

    for (const bool programFiles : {false, true})
    {
        startedFrom(m_Tree.package / L"App.exe", m_Tree.package);
        Windows::ImageFileFunctions fns = FakeProcess::functions(false);
        if (programFiles)
        {
            fns.programFilesFolder = nullptr;
        }
        else
        {
            fns.packageInstallFolder = nullptr;
        }
        const auto bound = Windows::openProcessImageFile(fns, GetCurrentProcess(), FAKE_PID, {});
        ASSERT_TRUE(bound.has_value()) << bound.error();
        EXPECT_FALSE(bound->locationConfirmed) << (programFiles ? "no %ProgramFiles% lookup" : "no package lookup");
    }
}

// The system volume's NT name of a Win32 path: its drive must be the system folder's, and the device is the one the
// kernel loaded ntdll.dll from, so no drive letter is looked up. Anything but a plain path on that drive answers none.
TEST(WindowsSystemVolumeNtNameTest, OnlyAPlainPathOnTheSystemDriveIsNamed)
{
    constexpr std::wstring_view SYSTEM = L"C:\\WINDOWS\\system32";
    constexpr std::wstring_view NTDLL = L"\\Device\\HarddiskVolume3\\Windows\\System32\\ntdll.dll";
    const auto named = [&](std::wstring_view path)
    {
        return Windows::systemVolumeNtName(path, SYSTEM, NTDLL);
    };
    EXPECT_EQ(named(L"C:\\Program Files"), L"\\Device\\HarddiskVolume3\\Program Files");
    EXPECT_EQ(named(L"c:\\Program Files\\WindowsApps\\Contoso_1.0\\"),
              L"\\Device\\HarddiskVolume3\\Program Files\\WindowsApps\\Contoso_1.0");
    EXPECT_FALSE(named(L"D:\\Program Files").has_value()) << "another drive";
    EXPECT_FALSE(named(L"\\\\server\\share\\Program Files").has_value());
    EXPECT_FALSE(named(L"\\\\?\\C:\\Program Files").has_value());
    EXPECT_FALSE(named(L"C:Program Files").has_value());
    EXPECT_FALSE(named(L"C:\\").has_value());
    EXPECT_FALSE(named(L"C:\\Program Files\\..\\Users").has_value());
    EXPECT_FALSE(named(L"C:\\Program Files\\\\WindowsApps").has_value());
    EXPECT_FALSE(named(L"C:\\Program Files:stream").has_value());
    EXPECT_FALSE(named(L"").has_value());
    EXPECT_FALSE(Windows::systemVolumeNtName(L"C:\\Program Files", L"D:\\Windows\\system32", NTDLL).has_value());
    EXPECT_FALSE(Windows::systemVolumeNtName(L"C:\\Program Files", SYSTEM, L"\\Device\\HarddiskVolume3\\Temp\\ntdll.dll").has_value());
    EXPECT_FALSE(Windows::systemVolumeNtName(L"C:\\Program Files", SYSTEM, L"\\??\\C:\\Windows\\System32\\ntdll.dll").has_value());
    EXPECT_FALSE(Windows::systemVolumeNtName(L"C:\\Program Files", SYSTEM, L"\\Device\\\\Windows\\System32\\ntdll.dll").has_value());
}

// The system's %ProgramFiles% lookup names the folder the known-folder path opens, as the kernel names it.
TEST(WindowsSystemVolumeNtNameTest, ProgramFilesIsTheKnownFoldersNtName)
{
    wchar_t* path = nullptr;
    const HRESULT result = SHGetKnownFolderPath(FOLDERID_ProgramFiles, KF_FLAG_DEFAULT, nullptr, &path);
    const std::unique_ptr<wchar_t, decltype(&::CoTaskMemFree)> owned(path, &::CoTaskMemFree);
    ASSERT_TRUE(SUCCEEDED(result) && owned != nullptr);
    const std::wstring named = Windows::programFilesFolder().value_or(std::wstring());
    ASSERT_FALSE(named.empty());
    const std::wstring expected = ntFolderNameOf(owned.get());
    ASSERT_FALSE(expected.empty());
    EXPECT_EQ(CompareStringOrdinal(named.c_str(), -1, expected.c_str(), -1, TRUE), CSTR_EQUAL)
        << std::filesystem::path(named).string() << " vs " << std::filesystem::path(expected).string();
}

// A packaged process already running (Windows Terminal, a Store app, a shell host), read and never started: the
// system's lookup names its package's install folder as the kernel names the folder its image is in. Skipped when no
// packaged process with its image under its own WindowsApps folder is running.
TEST(WindowsSystemVolumeNtNameTest, ARunningPackagedProcesssInstallFolderHoldsItsImage)
{
    const std::wstring programFiles = Windows::programFilesFolder().value_or(std::wstring());
    ASSERT_FALSE(programFiles.empty());
    const std::wstring windowsApps = programFiles + L"\\WindowsApps\\";
    const Windows::UniqueHandle snapshot(CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0));
    ASSERT_TRUE(snapshot);
    PROCESSENTRY32W entry{};
    entry.dwSize = sizeof(entry);
    const auto startsWith = [](std::wstring_view text, std::wstring_view prefix)
    {
        return text.size() > prefix.size() && Windows::equalsOrdinalIgnoreCase(text.substr(0, prefix.size()), prefix);
    };
    for (BOOL more = Process32FirstW(snapshot.get(), &entry); more != FALSE; more = Process32NextW(snapshot.get(), &entry))
    {
        const Windows::UniqueHandle process(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, entry.th32ProcessID));
        if (!process)
        {
            continue;
        }
        const std::optional<std::wstring> install = Windows::packageInstallFolder(process.get());
        std::wstring image(32768, L'\0');
        auto length = static_cast<DWORD>(image.size());
        if (!install.has_value() || QueryFullProcessImageNameW(process.get(), PROCESS_NAME_NATIVE, image.data(), &length) == 0)
        {
            continue;
        }
        image.resize(length);
        if (!startsWith(*install, windowsApps) || !startsWith(image, *install + L"\\"))
        {
            continue; // a package installed elsewhere (SystemApps), or an image in another package's folder
        }
        const auto installFolder = Windows::openLocalNtFile(
            *install, {.access = FILE_READ_ATTRIBUTES, .share = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, .directory = true});
        ASSERT_TRUE(installFolder.has_value()) << std::filesystem::path(*install).string();
        SUCCEED() << std::filesystem::path(image).string();
        return;
    }
    GTEST_SKIP() << "no packaged process with its image under its own WindowsApps folder is running";
}

// A kept binding rests on owners and permissions, so only on a fixed local disk whose file system keeps them: a volume
// without persistent ACLs (FAT), a CD-ROM (a mounted ISO, whose UDF descriptors the user wrote), and removable or
// read-only media are refused before anything on them is read.
TEST_F(WindowsImageBindingTest, AVolumeThatIsntAFixedDiskKeepingPermissionsIsRefused)
{
    constexpr std::string_view VOLUME = ", and its volume isn't a fixed disk that keeps file permissions";
    const auto refusedWith = [&](auto&& configure)
    {
        FakeProcess::reset(m_Image);
        FakeProcess::reOpenError = ERROR_ACCESS_DENIED;
        FakeProcess::packaged = true;
        configure();
        const auto refused = bind(false);
        return refused.has_value() ? std::string("bound") : refused.error();
    };
    const std::string expected = unconfirmed(std::string(PACKAGED) + std::string(VOLUME));
    EXPECT_EQ(refusedWith([] { FakeProcess::fileSystemAttributes = 0x3; }), expected) << "no FILE_PERSISTENT_ACLS";
    EXPECT_EQ(refusedWith([] { FakeProcess::deviceType = 0x2; }), expected) << "FILE_DEVICE_CD_ROM";
    EXPECT_EQ(refusedWith([] { FakeProcess::deviceCharacteristics = 0x1; }), expected) << "FILE_REMOVABLE_MEDIA";
    EXPECT_EQ(refusedWith([] { FakeProcess::deviceCharacteristics = 0x2; }), expected) << "FILE_READ_ONLY_DEVICE";
    EXPECT_TRUE(FakeProcess::placementChecks.empty()) << "nothing on the volume is judged";
}
/// The folders the swap test moves: the folder the process was started from, where it goes, and the new one put there.
struct SwapPaths
{
    static inline std::filesystem::path folder;
    static inline std::filesystem::path movedTo;
    static inline std::filesystem::path decoy; // the held file, linked into the new folder under the started name
    static inline std::wstring leaf;
    static inline bool swapped = false;
};

// The folder swapped at its name between two lookups: the walk has opened the folder the process was started from when
// the process renames it away and makes a new folder there, holding a link to the decoy under the started name. A
// lookup by name would now find the decoy, but the file is opened relative to the folder handle the walk checked, so it
// is the original file, which isn't the decoy.
TEST_F(WindowsImageBindingTest, AFolderSwappedAtItsNameBetweenLookupsIsntRead)
{
    SwapPaths::folder = fileNamed(L"-started");
    SwapPaths::movedTo = fileNamed(L"-moved");
    SwapPaths::decoy = m_Image;
    SwapPaths::leaf = L"E.exe";
    SwapPaths::swapped = false;
    m_Folders = {SwapPaths::folder, SwapPaths::movedTo};
    ASSERT_TRUE(std::filesystem::create_directory(SwapPaths::folder));
    std::ofstream(SwapPaths::folder / SwapPaths::leaf, std::ios::binary) << "xyz";
    FakeProcess::creationName = ntNameOf(SwapPaths::folder / SwapPaths::leaf);
    ASSERT_FALSE(FakeProcess::creationName.empty());
    FakeProcess::reOpenError = ERROR_ACCESS_DENIED;
    FakeProcess::packaged = true;
    FakeProcess::swapAtFolder = SwapPaths::folder.filename().wstring();
    FakeProcess::swap = []
    {
        std::error_code ec;
        std::filesystem::rename(SwapPaths::folder, SwapPaths::movedTo, ec);
        SwapPaths::swapped = !ec && std::filesystem::create_directory(SwapPaths::folder, ec) &&
                             CreateHardLinkW((SwapPaths::folder / SwapPaths::leaf).c_str(), SwapPaths::decoy.c_str(), nullptr) != 0;
    };
    const auto refused = bind(false);
    ASSERT_TRUE(SwapPaths::swapped) << "the swap must have happened, mid-walk";
    ASSERT_FALSE(refused.has_value()) << "bound to the decoy at the swapped folder";
    EXPECT_EQ(refused.error(), unconfirmed(std::string(PACKAGED) + ", and the file at the name it was started from isn't this one"));
    // A lookup by the name now finds the decoy: only the handle kept it out.
    const Windows::UniqueHandle byName = openForIdentity(SwapPaths::folder / SwapPaths::leaf);
    const Windows::UniqueHandle decoy = openForIdentity(m_Image);
    ASSERT_TRUE(byName);
    ASSERT_TRUE(decoy);
    EXPECT_EQ(Windows::fileIdentity(byName.get()), Windows::fileIdentity(decoy.get()));
}
// The process's refusal to be asked counts as Windows' only by its readable token, or, when its token is hidden too, by
// its session (#4075 review: a same-user task in session 0 can hide both). Either way the creation name must hold the
// held file, and one TaskSmack's user couldn't have put there.
TEST_F(WindowsImageBindingTest, AHiddenTokenInAnotherSessionKeepsTheBindingOnlyByItsCreationName)
{
    FakeProcess::askerDenied = true;
    FakeProcess::evidence = {.tokenShowsPrivilege = std::nullopt, .theirSession = 0, .ourSession = 1};
    const auto systemFile = bind(false); // a service's file in System32, say
    ASSERT_TRUE(systemFile.has_value()) << systemFile.error();
    EXPECT_TRUE(systemFile->notCompared.starts_with(NOTE)) << systemFile->notCompared;
    ASSERT_GE(FakeProcess::placementChecks.size(), 3U);
    EXPECT_EQ(FakeProcess::placementChecks.front(), Windows::PlacedObject::VolumeRoot);
    EXPECT_TRUE(std::all_of(FakeProcess::placementChecks.begin() + 1,
                            FakeProcess::placementChecks.end() - 1,
                            [](Windows::PlacedObject kind) { return kind == Windows::PlacedObject::Folder; }));
    EXPECT_EQ(FakeProcess::placementChecks.back(), Windows::PlacedObject::File);

    createdFromAnotherFile();
    const auto decoy = bind(false);
    ASSERT_FALSE(decoy.has_value());
    EXPECT_EQ(decoy.error(),
              unconfirmed("it runs as another account or with more privilege, which only an administrator can ask about, and the file at "
                          "the name it was started from isn't this one"));
    // Same session, token hidden: the process's own refusal.
    FakeProcess::reset(m_Image);
    FakeProcess::askerDenied = true;
    FakeProcess::evidence = {.tokenShowsPrivilege = std::nullopt, .theirSession = 1, .ourSession = 1};
    const auto sameSession = bind(false);
    ASSERT_FALSE(sameSession.has_value());
    EXPECT_EQ(sameSession.error(), unconfirmed("the process refuses to be asked"));

    // Same account at the same level, token readable: its own refusal too.
    FakeProcess::evidence = {.tokenShowsPrivilege = false, .theirSession = 0, .ourSession = 1};
    const auto readable = bind(false);
    ASSERT_FALSE(readable.has_value());
    EXPECT_EQ(readable.error(), unconfirmed("the process refuses to be asked"));
}

// An answer that is neither yes nor no refuses the image.
TEST_F(WindowsImageBindingTest, AnOddAnswerRefusesTheImage)
{
    FakeProcess::kernelStatus = STATUS_INVALID_HANDLE_VALUE;
    const auto odd = bind(false);
    ASSERT_FALSE(odd.has_value());
    EXPECT_EQ(odd.error(), unconfirmed("the answer was NTSTATUS 0xC0000008"));

    // A nonzero success or informational status isn't Windows' yes either.
    FakeProcess::reset(m_Image);
    FakeProcess::kernelStatus = 0x00000103; // STATUS_PENDING
    const auto pending = bind(false);
    ASSERT_FALSE(pending.has_value());
    EXPECT_EQ(pending.error(), unconfirmed("the answer was NTSTATUS 0x00000103"));

    FakeProcess::reset(m_Image);
    FakeProcess::reOpenError = ERROR_SHARING_VIOLATION;
    const auto sharing = bind(false);
    ASSERT_FALSE(sharing.has_value());
    EXPECT_EQ(sharing.error(), unconfirmed("its file can't be opened to ask: " + WinString::win32ErrorText(ERROR_SHARING_VIOLATION)));
}

// --- Failure branches (#5192) -----------------------------------------------------------------------------------

/// The first @p bytes of a small system executable (all of it when 0), as the file the faked process's image is made
/// from: a real PE file, which the comparison with the image's memory can read and the fake's zeros then differ from.
void useSystemExeAsImage(const std::filesystem::path& image, std::size_t bytes)
{
    std::wstring directory(MAX_PATH, L'\0');
    directory.resize(GetSystemDirectoryW(directory.data(), static_cast<UINT>(directory.size())));
    std::ifstream source(std::filesystem::path(directory) / L"attrib.exe", std::ios::binary);
    const std::vector<char> content((std::istreambuf_iterator<char>(source)), std::istreambuf_iterator<char>());
    ASSERT_GT(content.size(), std::size_t{0x400}) << "attrib.exe not read";
    std::ofstream(image, std::ios::binary | std::ios::trunc)
        .write(content.data(), static_cast<std::streamsize>(bytes != 0 ? bytes : content.size()));
}

// An image away from its entry point is found by the PEB's hint, and each thing that can go wrong on the way to it
// refuses the image as not where Windows says it is, never as found elsewhere.
TEST_F(WindowsImageBindingTest, AHintThatCantBeFollowedRefusesTheImage)
{
    const auto expectRefused = [this](const char* what)
    {
        const auto refused = bind(true);
        ASSERT_FALSE(refused.has_value()) << what;
        EXPECT_EQ(refused.error(), NOT_AT_ENTRY_POINT) << what;
        FakeProcess::reset(m_Image);
        FakeProcess::relocated = true;
    };
    FakeProcess::relocated = true;

    FakeProcess::vmReadError = ERROR_ACCESS_DENIED;
    expectRefused("a reader that can't be opened");

    FakeProcess::sameProcess = false;
    expectRefused("a PID that names another process now");

    FakeProcess::basicQueryFails = true;
    expectRefused("a PEB's address that can't be asked for");

    FakeProcess::noPeb = true;
    expectRefused("a null PEB");

    FakeProcess::pebUnreadable = true;
    expectRefused("an ImageBaseAddress that can't be read");

    FakeProcess::mappedFailFrom = 1;
    expectRefused("a mapping whose file name can't be read");
}

// What the image's memory is read with: a process that refuses a reader handle is read as far as Windows, not the
// process itself, refused it (a note), else the image is unconfirmed, saying why; a PID that names another process, or
// a base that can't be found, is unconfirmed too.
TEST_F(WindowsImageBindingTest, AReaderThatCantBeOpenedOrFollowedLeavesTheImageUnconfirmedOrNoted)
{
    FakeProcess::vmReadError = ERROR_ACCESS_DENIED;
    FakeProcess::evidence = {.tokenShowsPrivilege = true, .theirSession = 1, .ourSession = 1};
    const auto privileged = bind(true);
    ASSERT_TRUE(privileged.has_value());
    EXPECT_EQ(privileged->notCompared,
              "its image in memory wasn't compared with its file: it runs as another account or with more privilege, which only an "
              "administrator can read");

    FakeProcess::evidence = {.tokenShowsPrivilege = false, .theirSession = 1, .ourSession = 1};
    const auto itself = bind(true);
    ASSERT_FALSE(itself.has_value());
    EXPECT_EQ(itself.error(), unconfirmed("the process refuses to let its memory be read"));

    FakeProcess::vmReadError = ERROR_NOT_ENOUGH_MEMORY;
    const auto other = bind(true);
    ASSERT_FALSE(other.has_value());
    EXPECT_EQ(other.error(), unconfirmed("its memory can't be opened: " + WinString::win32ErrorText(ERROR_NOT_ENOUGH_MEMORY)));

    FakeProcess::reset(m_Image);
    FakeProcess::differFromComparison = 2; // Windows' question was asked of the first; the reader is the second
    const auto reused = bind(true);
    ASSERT_FALSE(reused.has_value());
    EXPECT_EQ(reused.error(), unconfirmed("its process ID now names another process"));
    EXPECT_EQ(FakeProcess::handleComparisons, 2);

    FakeProcess::reset(m_Image);
    FakeProcess::queryFailFrom = 2; // the entry point's mapping was found; its base, from the reader, isn't
    const auto noBase = bind(true);
    ASSERT_FALSE(noBase.has_value());
    EXPECT_EQ(noBase.error(), unconfirmed("its image's base can't be found: " + WinString::win32ErrorText(ERROR_NOACCESS)));
}

// The comparison with the image in memory, on a real executable's bytes and a memory of zeros: at its entry point a
// difference says the image doesn't match its file; away from it (a loader that rewrites headers, #4075) it is only
// unconfirmed; and a file too short to hold what its headers describe can't be compared at all.
TEST_F(WindowsImageBindingTest, AFileThatDiffersFromItsImageIsRefusedAndOneThatCantBeReadIsUnconfirmed)
{
    useSystemExeAsImage(m_Image, 0);
    FakeProcess::imageFileSize = 0; // no size to compare: the file is not 3 bytes now
    FakeProcess::memoryAsZeros = true;
    const auto differs = bind(true);
    ASSERT_FALSE(differs.has_value());
    EXPECT_TRUE(differs.error().starts_with("Its image in memory doesn't match its executable (")) << differs.error();

    FakeProcess::reset(m_Image);
    FakeProcess::imageFileSize = 0;
    FakeProcess::memoryAsZeros = true;
    FakeProcess::relocated = true;
    const auto away = bind(true);
    ASSERT_FALSE(away.has_value());
    EXPECT_TRUE(away.error().starts_with(UNCONFIRMED)) << away.error();
    EXPECT_FALSE(away.error().contains("doesn't match its executable")) << "not 'changed' when the loader may have rewritten it";

    useSystemExeAsImage(m_Image, 0x40); // the DOS header only: the rest can't be read from the file
    FakeProcess::reset(m_Image);
    FakeProcess::imageFileSize = 0;
    FakeProcess::memoryAsZeros = true;
    const auto shortFile = bind(true);
    ASSERT_FALSE(shortFile.has_value());
    EXPECT_TRUE(shortFile.error().starts_with(UNCONFIRMED)) << shortFile.error();
}

// Process Herpaderping under an administrator's folder (#5239): the file held doesn't match the image in memory, and the
// image is refused as changed, even though its location alone would now bind it, not confirmed.
TEST_F(WindowsImageBindingTest, AFileThatDiffersFromItsImageUnderAnAdministratorsFolderIsRefused)
{
    useSystemExeAsImage(m_Image, 0);
    FakeProcess::imageFileSize = 0;
    FakeProcess::reOpenError = ERROR_ACCESS_DENIED;
    FakeProcess::packaged = true;
    FakeProcess::administratorsFolders = {ntFolderNameOf(m_Image.parent_path())};
    FakeProcess::memoryAsZeros = true;
    const auto differs = bind(true);
    ASSERT_FALSE(differs.has_value());
    EXPECT_TRUE(differs.error().starts_with("Its image in memory doesn't match its executable (")) << differs.error();
}

// A process that can't be opened to ask Windows, for a reason that isn't a refusal, is unconfirmed with that reason.
TEST_F(WindowsImageBindingTest, AProcessThatCantBeOpenedToAskIsUnconfirmedWithWhy)
{
    FakeProcess::askerError = ERROR_NOT_ENOUGH_MEMORY;
    const auto failed = bind(false);
    ASSERT_FALSE(failed.has_value());
    EXPECT_EQ(failed.error(), unconfirmed("the process can't be opened to ask: " + WinString::win32ErrorText(ERROR_NOT_ENOUGH_MEMORY)));
}

// Without the call that reads the image's information there's nothing to find it by.
TEST_F(WindowsImageBindingTest, WithoutTheCallsToFindTheImageNoImageIsBound)
{
    Windows::ImageFileFunctions fns = FakeProcess::functions(false);
    fns.ntQueryInformationProcess = nullptr;
    const auto noQuery = Windows::openProcessImageFile(fns, GetCurrentProcess(), FAKE_PID, {});
    ASSERT_FALSE(noQuery.has_value());
    EXPECT_EQ(noQuery.error(), "Its executable can't be read: Windows' calls to find it aren't available");

    fns = FakeProcess::functions(false);
    fns.getMappedFileName = nullptr;
    const auto noName = Windows::openProcessImageFile(fns, GetCurrentProcess(), FAKE_PID, {});
    ASSERT_FALSE(noName.has_value());
    EXPECT_EQ(noName.error(), "Its executable can't be read: Windows' calls to find it aren't available");
}

// Whether a process is a packaged app is false without the call, and true for either answer that means a package.
TEST_F(WindowsImageBindingTest, AProcessIsPackagedOnlyWhenTheCallFindsAPackage)
{
    Windows::ImageFileFunctions fns = FakeProcess::functions(false);
    fns.getPackageFullName = nullptr;
    EXPECT_FALSE(Windows::isPackagedProcess(fns, GetCurrentProcess()));

    fns = FakeProcess::functions(false);
    EXPECT_FALSE(Windows::isPackagedProcess(fns, GetCurrentProcess()));
    FakeProcess::packaged = true;
    EXPECT_TRUE(Windows::isPackagedProcess(fns, GetCurrentProcess()));
}

// A refusal Windows made keeps the binding only when the name the kernel recorded can be read, and read as the NT name
// of a file on a volume: every shape of a name that isn't one says it can't be read, in the refusal.
TEST_F(WindowsImageBindingTest, ANameItWasStartedFromThatCantBeReadRefusesEveryKeptPath)
{
    constexpr std::string_view UNREADABLE = ", and the name it was started from can't be read";
    const std::string unasked = "its file's permissions don't let TaskSmack ask";
    const auto expectRefused = [&](const char* what)
    {
        FakeProcess::reOpenError = ERROR_ACCESS_DENIED;
        const auto refused = bind(false);
        ASSERT_FALSE(refused.has_value()) << what;
        EXPECT_EQ(refused.error(), unconfirmed(unasked + std::string(UNREADABLE))) << what;
    };

    FakeProcess::creationQuery = 1;
    expectRefused("a name Windows can't be asked for");
    FakeProcess::creationQuery = 2;
    expectRefused("an answer with no name in it");
    FakeProcess::creationQuery = 0;
    for (const wchar_t* name : {
             L"C:\\Windows\\System32\\cmd.exe", // not an NT name
             L"\\Device\\HarddiskVolume3",      // no folder or file under the volume
             L"\\Device\\\\cmd.exe",            // no volume named
             L"\\Device\\HarddiskVolume3\\",    // nothing under the volume
             L"\\Device\\HarddiskVolume3\\a\\", // a trailing separator: no file named
             L"\\Device\\HarddiskVolume3\\a\\\\b.exe",
             L"\\Device\\HarddiskVolume3\\.\\b.exe",
             L"\\Device\\HarddiskVolume3\\a\\..\\b.exe",
         })
    {
        FakeProcess::creationName = name;
        expectRefused(WinString::wideToUtf8(name).c_str());
    }
}

// The file at the name the kernel recorded can be gone: the held file was renamed away and nothing is there.
TEST_F(WindowsImageBindingTest, AFileThatIsntAtTheNameItWasStartedFromRefusesEveryKeptPath)
{
    FakeProcess::creationName = FakeProcess::mappedName + L".gone";
    FakeProcess::reOpenError = ERROR_ACCESS_DENIED;
    const auto refused = bind(false);
    ASSERT_FALSE(refused.has_value());
    EXPECT_TRUE(refused.error().starts_with(
        std::string(UNCONFIRMED) +
        std::string("its file's permissions don't let TaskSmack ask, and the file at the name it was started from can't be opened: ")))
        << refused.error();
}

// The evidence for a refusal is read from the process when the calls don't supply it: a handle that can't give its token
// leaves the sessions to decide, and the same session is the process itself refusing.
TEST_F(WindowsImageBindingTest, ARefusalOfAProcessWhoseTokenCantBeReadIsDecidedBySessions)
{
    FakeProcess::askerDenied = true;
    Windows::ImageFileFunctions fns = FakeProcess::functions(false);
    fns.refusalEvidence = nullptr;
    const Windows::UniqueHandle synchronizeOnly(OpenProcess(SYNCHRONIZE, FALSE, GetCurrentProcessId()));
    ASSERT_TRUE(synchronizeOnly);
    // The handle and the PID are this process's: its session is ours, so the sessions say the process itself refused. (A process of another
    // session can't be read here: ProcessIdToSessionId() answers only for the processes this account can open, so that branch has no live
    // test.)
    const auto refused = Windows::openProcessImageFile(fns, synchronizeOnly.get(), static_cast<std::int32_t>(GetCurrentProcessId()), {});
    ASSERT_FALSE(refused.has_value());
    EXPECT_EQ(refused.error(), unconfirmed("the process refuses to be asked"));
}

/// This test process, with the real calls, three of them wrapped to stage an attack on it: ProcessImageInformation can
/// report another entry point or image size, VirtualQueryEx can report free memory at the real entry point, and a read
/// of the PEB's ImageBaseAddress can answer another address. Windows' answer itself is never wrapped.
struct StagedSelf
{
    static inline void* realEntry = nullptr;
    static inline void* pretendEntry = nullptr;
    static inline ULONG pretendSize = 0;
    static inline bool entryNotImage = false;
    static inline std::uintptr_t pebField = 0;
    static inline std::uintptr_t pebHint = 0;
    static inline std::wstring creationName;   // what ProcessImageFileName answers, when set
    static inline bool askerDenied = false;    // OpenProcess for PROCESS_QUERY_INFORMATION is refused, as by privilege
    static inline bool reOpenDenied = false;   // ReOpenFile for FILE_EXECUTE is refused
    static inline int fileReads = 0;           // ReadFile calls on the held file (#5241)
    static inline std::uintptr_t tamperAt = 0; // when set, this byte of the image reads changed in memory
    static inline std::uint64_t stampTime = 1; // the ChangeTime stampOf() answers

    static LONG NTAPI ntQueryInformationProcess(HANDLE process, ULONG infoClass, PVOID info, ULONG length, PULONG written)
    {
        if (infoClass == PROCESS_IMAGE_FILE_NAME_CLASS && !creationName.empty())
        {
            const std::size_t bytes = creationName.size() * sizeof(wchar_t);
            if (length < sizeof(UNICODE_STRING) + bytes)
            {
                return STATUS_INVALID_INFO_CLASS_VALUE;
            }
            auto* const text = static_cast<std::byte*>(info) + sizeof(UNICODE_STRING);
            std::memcpy(text, creationName.data(), bytes);
            UNICODE_STRING name{};
            name.Length = static_cast<USHORT>(bytes);
            name.MaximumLength = static_cast<USHORT>(bytes);
            name.Buffer = reinterpret_cast<PWSTR>(text); // the characters just written
            std::memcpy(info, &name, sizeof(name));
            return 0;
        }
        const LONG status = Windows::ntQueryInformationProcess()(process, infoClass, info, length, written);
        if (status >= 0 && infoClass == PROCESS_IMAGE_INFORMATION_CLASS)
        {
            auto* const image = static_cast<FakeSectionImageInformation*>(info);
            image->transferAddress = pretendEntry != nullptr ? pretendEntry : image->transferAddress;
            image->imageFileSize = pretendSize != 0 ? pretendSize : image->imageFileSize;
        }
        return status;
    }
    static SIZE_T WINAPI virtualQueryEx(HANDLE process, LPCVOID address, PMEMORY_BASIC_INFORMATION info, SIZE_T size)
    {
        if (entryNotImage && address == realEntry)
        {
            *info = MEMORY_BASIC_INFORMATION{};
            info->BaseAddress = const_cast<void*>(address); // NOLINT(cppcoreguidelines-pro-type-const-cast) - the API's type
            info->RegionSize = 0x1000;
            info->State = MEM_FREE;
            return sizeof(MEMORY_BASIC_INFORMATION);
        }
        return VirtualQueryEx(process, address, info, size);
    }
    static BOOL WINAPI readProcessMemory(HANDLE process, LPCVOID address, LPVOID buffer, SIZE_T size, SIZE_T* read)
    {
        if (pebHint != 0 && reinterpret_cast<std::uintptr_t>(address) == pebField && size == sizeof(void*))
        {
            std::memcpy(buffer, &pebHint, sizeof(void*));
            *read = size;
            return TRUE;
        }
        const BOOL done = ReadProcessMemory(process, address, buffer, size, read);
        const auto from = reinterpret_cast<std::uintptr_t>(address);
        if (done != FALSE && tamperAt != 0 && tamperAt >= from && tamperAt - from < *read)
        {
            static_cast<std::byte*>(buffer)[tamperAt - from] ^= std::byte{0xFF}; // the code that runs isn't the file's
        }
        return done;
    }
    static BOOL WINAPI readFile(HANDLE file, LPVOID buffer, DWORD size, LPDWORD read, LPOVERLAPPED overlapped)
    {
        ++fileReads;
        return ReadFile(file, buffer, size, read, overlapped);
    }
    /// The held file's identity and size, read through it, at ChangeTime stampTime: a new stampTime is the file
    /// changed (#5241).
    static std::optional<WindowsSignature::FileStamp> stampOf(HANDLE file)
    {
        FILE_ID_INFO id{};
        FILE_STANDARD_INFO standard{};
        if (GetFileInformationByHandleEx(file, FileIdInfo, &id, sizeof(id)) == 0 ||
            GetFileInformationByHandleEx(file, FileStandardInfo, &standard, sizeof(standard)) == 0)
        {
            return std::nullopt;
        }
        return WindowsSignature::FileStamp{
            .fileId = WindowsSignature::makeFileId(id.VolumeSerialNumber,
                                                   std::span<const std::uint8_t, WindowsSignature::FileId::SIZE>(id.FileId.Identifier)),
            .changeTime = stampTime,
            .size = static_cast<std::uint64_t>(standard.EndOfFile.QuadPart),
            .usn = 0,
        };
    }
    static HANDLE WINAPI openProcess(DWORD access, BOOL inherit, DWORD pid)
    {
        if (askerDenied && (access & PROCESS_QUERY_INFORMATION) != 0)
        {
            SetLastError(ERROR_ACCESS_DENIED);
            return nullptr;
        }
        return OpenProcess(access, inherit, pid);
    }
    static HANDLE WINAPI reOpenFile(HANDLE file, DWORD access, DWORD share, DWORD flags)
    {
        if (reOpenDenied)
        {
            SetLastError(ERROR_ACCESS_DENIED);
            return INVALID_HANDLE_VALUE;
        }
        return ReOpenFile(file, access, share, flags);
    }
    /// As a process that hides its token in session 0 looks.
    static ReadRefusalEvidence refusalEvidence(HANDLE /*process*/, std::int32_t /*pid*/)
    {
        return {.tokenShowsPrivilege = std::nullopt, .theirSession = 0, .ourSession = 1};
    }

    static void reset()
    {
        FakeSectionImageInformation image{};
        ASSERT_GE(
            Windows::ntQueryInformationProcess()(GetCurrentProcess(), PROCESS_IMAGE_INFORMATION_CLASS, &image, sizeof(image), nullptr), 0);
        realEntry = image.transferAddress;
        PROCESS_BASIC_INFORMATION basic{};
        ASSERT_GE(
            Windows::ntQueryInformationProcess()(GetCurrentProcess(), PROCESS_BASIC_INFORMATION_CLASS, &basic, sizeof(basic), nullptr), 0);
        pebField = reinterpret_cast<std::uintptr_t>(basic.PebBaseAddress) + (2 * sizeof(void*));
        pretendEntry = nullptr;
        pretendSize = 0;
        entryNotImage = false;
        pebHint = 0;
        creationName.clear();
        askerDenied = false;
        reOpenDenied = false;
        fileReads = 0;
        tamperAt = 0;
        stampTime = 1;
    }

    [[nodiscard]] static Windows::ImageFileFunctions functions()
    {
        Windows::ImageFileFunctions fns = Windows::systemImageFileFunctions();
        fns.readFile = &readFile;
        fns.ntQueryInformationProcess = &ntQueryInformationProcess;
        fns.virtualQueryEx = &virtualQueryEx;
        fns.readProcessMemory = &readProcessMemory;
        fns.openProcess = &openProcess;
        fns.reOpenFile = &reOpenFile;
        fns.refusalEvidence = &refusalEvidence;
        return fns;
    }
};

/// @p name in the system folder (System32).
[[nodiscard]] std::filesystem::path systemFile(std::wstring_view name)
{
    std::array<wchar_t, MAX_PATH> system{};
    const UINT length = GetSystemDirectoryW(system.data(), static_cast<UINT>(system.size()));
    return std::filesystem::path(std::wstring(system.data(), length)) / name;
}

/// @p path's size, or 0 when it can't be read.
[[nodiscard]] ULONG fileSize(const std::filesystem::path& path)
{
    std::error_code ec;
    const std::uintmax_t size = std::filesystem::file_size(path, ec);
    return ec ? 0 : static_cast<ULONG>(size);
}

/// cmd.exe, mapped into this process as an image resource: a decoy that isn't mapped as a program. Unmapped when it goes.
struct ResourceDecoy
{
    std::filesystem::path path = systemFile(L"cmd.exe");
    HMODULE module = LoadLibraryExW(path.c_str(), nullptr, LOAD_LIBRARY_AS_IMAGE_RESOURCE);
    std::uintptr_t base = reinterpret_cast<std::uintptr_t>(module) & ~std::uintptr_t{3}; // the low bits mark a resource mapping
    ULONG size = fileSize(path);

    ResourceDecoy() = default;
    ResourceDecoy(const ResourceDecoy&) = delete;
    ResourceDecoy& operator=(const ResourceDecoy&) = delete;
    ResourceDecoy(ResourceDecoy&&) = delete;
    ResourceDecoy& operator=(ResourceDecoy&&) = delete;
    ~ResourceDecoy()
    {
        if (module != nullptr)
        {
            FreeLibrary(module);
        }
    }
};

using NtCreateSectionFn = LONG(NTAPI*)(PHANDLE, ACCESS_MASK, void*, PLARGE_INTEGER, ULONG, ULONG, HANDLE);
using NtMapViewOfSectionFn = LONG(NTAPI*)(HANDLE, HANDLE, PVOID*, ULONG_PTR, SIZE_T, PLARGE_INTEGER, PSIZE_T, ULONG, ULONG, ULONG);
using NtUnmapViewOfSectionFn = LONG(NTAPI*)(HANDLE, PVOID);

/// An image section (of a copy of cmd.exe), mapped into this process as Windows maps a program
/// (PAGE_EXECUTE_WRITECOPY), as a process that swaps a decoy in for its own image maps it. Nothing in it runs: no loader
/// sees it, and no thread starts there. Unmapped when it goes.
struct ProgramDecoy
{
    std::filesystem::path path;
    void* view = nullptr;
    ULONG size = 0;

    explicit ProgramDecoy(std::filesystem::path image) : path(std::move(image)), size(fileSize(path))
    {
        const auto createSection = Windows::ntdllProc<NtCreateSectionFn>("NtCreateSection");
        const auto mapView = Windows::ntdllProc<NtMapViewOfSectionFn>("NtMapViewOfSection");
        const Windows::UniqueHandle file(CreateFileW(
            path.c_str(), GENERIC_READ | FILE_EXECUTE, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
        if (createSection == nullptr || mapView == nullptr || !file)
        {
            return;
        }
        HANDLE section = nullptr;
        constexpr ULONG SEC_IMAGE_ATTRIBUTE = 0x1000000;
        if (createSection(&section,
                          SECTION_MAP_READ | SECTION_MAP_EXECUTE | SECTION_QUERY,
                          nullptr,
                          nullptr,
                          PAGE_EXECUTE_READ,
                          SEC_IMAGE_ATTRIBUTE,
                          file.get()) < 0)
        {
            return;
        }
        const Windows::UniqueHandle held(section);
        SIZE_T viewSize = 0;
        constexpr ULONG VIEW_UNMAP = 2;
        if (mapView(held.get(), GetCurrentProcess(), &view, 0, 0, nullptr, &viewSize, VIEW_UNMAP, 0, PAGE_EXECUTE_WRITECOPY) < 0)
        {
            view = nullptr;
        }
    }
    ProgramDecoy(const ProgramDecoy&) = delete;
    ProgramDecoy& operator=(const ProgramDecoy&) = delete;
    ProgramDecoy(ProgramDecoy&&) = delete;
    ProgramDecoy& operator=(ProgramDecoy&&) = delete;
    ~ProgramDecoy()
    {
        if (view != nullptr)
        {
            if (const auto unmap = Windows::ntdllProc<NtUnmapViewOfSectionFn>("NtUnmapViewOfSection"); unmap != nullptr)
            {
                unmap(GetCurrentProcess(), view);
            }
        }
    }
    [[nodiscard]] std::uintptr_t base() const noexcept
    {
        return reinterpret_cast<std::uintptr_t>(view);
    }
};

/// This test process, opened for query only, as the signature check and the hash open a process.
[[nodiscard]] Windows::UniqueHandle openSelf()
{
    return Windows::UniqueHandle(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, GetCurrentProcessId()));
}

/// The folder @p path, open for READ_CONTROL as itself (no link followed).
[[nodiscard]] Windows::UniqueHandle openFolder(const std::filesystem::path& path)
{
    return Windows::UniqueHandle(CreateFileW(path.c_str(),
                                             READ_CONTROL,
                                             FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                             nullptr,
                                             OPEN_EXISTING,
                                             FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT,
                                             nullptr));
}

/// The file @p path, open for GENERIC_READ as openProcessImageFile() holds an image's file.
[[nodiscard]] Windows::UniqueHandle openForRead(const std::filesystem::path& path)
{
    return Windows::UniqueHandle(CreateFileW(
        path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
}

/// Whether this process's token is elevated (TokenElevation); true when it can't be read, so the checks that assume a
/// standard user are left out rather than failing on an administrator's full token (CI's runners run elevated).
[[nodiscard]] bool tokenIsElevated()
{
    HANDLE token = nullptr;
    if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token) == FALSE)
    {
        return true;
    }
    const Windows::UniqueHandle owned{token};
    TOKEN_ELEVATION elevation{};
    DWORD size = 0;
    return GetTokenInformation(owned.get(), TokenElevation, &elevation, sizeof(elevation), &size) == FALSE ||
           elevation.TokenIsElevated != 0;
}

[[nodiscard]] std::filesystem::path ownExecutable()
{
    std::wstring path(32768, L'\0');
    path.resize(GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size())));
    return path;
}

/// What the cache and token tests count and answer.
struct Counted
{
    static inline int tokensMade = 0;                                    ///< tokens countedToken() made
    static inline std::optional<WindowsSignature::FileStamp> cacheStamp; ///< what cacheStamp() answers
};
/// The system's token, counted.
[[nodiscard]] Windows::UniqueHandle countedToken()
{
    ++Counted::tokensMade;
    return Windows::identificationToken();
}

/// Windows::whoCouldHavePlaced() for @p object, as a walk of its own.
[[nodiscard]] Windows::PlacedBy placedBy(HANDLE object, Windows::PlacedObject kind)
{
    Windows::PlacementToken token(&Windows::identificationToken);
    return Windows::whoCouldHavePlaced(object, kind, token);
}

class WindowsImageBindingRealTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        StagedSelf::reset();
    }
    void TearDown() override
    {
        StagedSelf::reset();
        std::error_code ec;
        std::filesystem::remove(m_Scratch, ec);
    }

    /// A scratch file in the temp folder with @p sddl as its whole DACL (protected, so nothing is inherited), or empty
    /// when it can't be made.
    [[nodiscard]] std::filesystem::path scratchWithDacl(std::wstring_view sddl)
    {
        const auto* const info = ::testing::UnitTest::GetInstance()->current_test_info();
        m_Scratch =
            std::filesystem::temp_directory_path() / std::format("tasksmack-image-binding-{}-{}.bin", GetCurrentProcessId(), info->name());
        std::ofstream(m_Scratch, std::ios::binary) << "abc";
        return lockedWith(m_Scratch, sddl) ? m_Scratch : std::filesystem::path{};
    }

    /// A copy of cmd.exe in the temp folder, or empty when it can't be made. Not the system's own file: in Windows
    /// Sandbox that one is the host's (\Device\vmsmb), which the image check refuses to read before it asks Windows
    /// anything (#5137).
    [[nodiscard]] std::filesystem::path copyOfCmd()
    {
        const auto* const info = ::testing::UnitTest::GetInstance()->current_test_info();
        m_Scratch =
            std::filesystem::temp_directory_path() / std::format("tasksmack-image-binding-{}-{}.exe", GetCurrentProcessId(), info->name());
        std::error_code ec;
        const bool copied =
            std::filesystem::copy_file(systemFile(L"cmd.exe"), m_Scratch, std::filesystem::copy_options::overwrite_existing, ec);
        return copied ? m_Scratch : std::filesystem::path{};
    }

    /// Gives @p path @p sddl as its whole DACL (protected, so nothing is inherited).
    [[nodiscard]] static bool lockedWith(const std::filesystem::path& path, std::wstring_view sddl)
    {
        PSECURITY_DESCRIPTOR descriptor = nullptr;
        if (ConvertStringSecurityDescriptorToSecurityDescriptorW(std::wstring(sddl).c_str(), SDDL_REVISION_1, &descriptor, nullptr) == 0)
        {
            return false;
        }
        const std::unique_ptr<void, decltype(&LocalFree)> held(descriptor, &LocalFree);
        return SetFileSecurityW(path.c_str(), DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION, descriptor) != 0;
    }

    std::filesystem::path m_Scratch;
};

// The kernel's own answer, on this process: its own executable is its image file, and a signed system file isn't.
TEST_F(WindowsImageBindingRealTest, WindowsSaysThisProcesssExecutableIsItsImageFileAndAnotherFileIsnt)
{
    const Windows::UniqueHandle self = openSelf();
    ASSERT_TRUE(self);
    const auto pid = static_cast<std::int32_t>(GetCurrentProcessId());
    const Windows::UniqueHandle own = openForRead(ownExecutable());
    ASSERT_TRUE(own) << GetLastError();
    const Windows::KernelImageAnswer yes = Windows::askWhetherImageFile(Windows::systemImageFileFunctions(), self.get(), pid, own.get());
    EXPECT_EQ(yes.answer, Windows::ImageFileAnswer::IsItsImage) << yes.why;

    const Windows::UniqueHandle other = openForRead(systemFile(L"cmd.exe"));
    ASSERT_TRUE(other) << GetLastError();
    const Windows::KernelImageAnswer no = Windows::askWhetherImageFile(Windows::systemImageFileFunctions(), self.get(), pid, other.get());
    EXPECT_EQ(no.answer, Windows::ImageFileAnswer::IsntItsImage) << no.why;

    EXPECT_FALSE(Windows::isPackagedProcess(Windows::systemImageFileFunctions(), self.get())) << "the test runs unpackaged";
}

/// The SID @p sddl names (a string SID or an SDDL alias such as "SY"), freed when it goes.
using HeldSid = std::unique_ptr<void, decltype(&LocalFree)>;
[[nodiscard]] HeldSid sidOf(const wchar_t* sddl)
{
    PSID sid = nullptr;
    if (ConvertStringSidToSidW(sddl, &sid) == 0)
    {
        return {nullptr, &LocalFree};
    }
    return {sid, &LocalFree};
}

// Round three of the #4075 review: only LocalSystem and TrustedInstaller own what a confirmed binding may rest on. The
// user's own SID and Administrators (an elevated process of an admin user's makes files Administrators own) don't; of
// those, only Administrators still binds, as not confirmed (#5239).
TEST_F(WindowsImageBindingRealTest, OnlyTheSystemAndTrustedInstallerAreOwnersABindingMayRestOn)
{
    EXPECT_TRUE(Windows::ownerKeepsBinding(sidOf(L"SY").get()));
    EXPECT_TRUE(Windows::ownerKeepsBinding(sidOf(L"S-1-5-80-956008885-3418522649-1831038044-1853292631-2271478464").get()));
    EXPECT_FALSE(Windows::ownerKeepsBinding(sidOf(L"BA").get())) << "Administrators";
    EXPECT_FALSE(Windows::ownerKeepsBinding(sidOf(L"WD").get())) << "Everyone";
    EXPECT_FALSE(Windows::ownerKeepsBinding(sidOf(L"S-1-5-80-956008885-3418522649-1831038044-1853292631-2271478465").get()))
        << "a service SID one off TrustedInstaller's";
    EXPECT_FALSE(Windows::ownerKeepsBinding(nullptr));
    HANDLE token = nullptr;
    ASSERT_NE(OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token), 0);
    const Windows::UniqueHandle held(token);
    std::array<std::byte, 256> user{};
    DWORD size = 0;
    ASSERT_NE(GetTokenInformation(held.get(), TokenUser, user.data(), static_cast<DWORD>(user.size()), &size), 0);
    EXPECT_FALSE(Windows::ownerKeepsBinding(reinterpret_cast<const TOKEN_USER*>(user.data())->User.Sid)) << "the user";

    EXPECT_TRUE(Windows::ownerIsAdministrators(sidOf(L"BA").get()));
    EXPECT_FALSE(Windows::ownerIsAdministrators(sidOf(L"SY").get()));
    EXPECT_FALSE(Windows::ownerIsAdministrators(sidOf(L"WD").get())) << "Everyone";
    EXPECT_FALSE(Windows::ownerIsAdministrators(sidOf(L"BU").get())) << "Users";
    EXPECT_FALSE(Windows::ownerIsAdministrators(nullptr));
    EXPECT_FALSE(Windows::ownerIsAdministrators(reinterpret_cast<const TOKEN_USER*>(user.data())->User.Sid)) << "the user";
}

// The rights each kind is refused for: a volume's root may let every user add a folder (Windows grants that on a system
// drive's root, and it adds a name without replacing one), but not a file; any other folder may let them add neither.
TEST(WindowsImageBindingRightsTest, TheRootRefusesAddingAFileButNotAFolder)
{
    using Windows::PlacedObject;
    const auto has = [](PlacedObject kind, DWORD right)
    {
        return std::ranges::contains(Windows::changeRights(kind), right);
    };
    EXPECT_TRUE(has(PlacedObject::VolumeRoot, FILE_ADD_FILE));
    EXPECT_FALSE(has(PlacedObject::VolumeRoot, FILE_ADD_SUBDIRECTORY));
    EXPECT_TRUE(has(PlacedObject::VolumeRoot, FILE_DELETE_CHILD));
    EXPECT_TRUE(has(PlacedObject::VolumeRoot, WRITE_DAC));
    for (const DWORD right : std::array<DWORD, 3>{FILE_ADD_FILE, FILE_ADD_SUBDIRECTORY, FILE_DELETE_CHILD})
    {
        EXPECT_TRUE(has(PlacedObject::Folder, right)) << right;
    }
    for (const DWORD right : std::array<DWORD, 3>{WRITE_DAC, WRITE_OWNER, DELETE})
    {
        EXPECT_TRUE(has(PlacedObject::Folder, right)) << right;
        EXPECT_TRUE(has(PlacedObject::File, right)) << right;
    }
    EXPECT_TRUE(has(PlacedObject::File, FILE_WRITE_DATA));
}
// Who could have changed real files and folders: System32, its cmd.exe and the volume's root it is on are Windows'; the
// test's own build output and folder, the temp folder and anything that can't be read are the user's; a file whose
// OWNER RIGHTS entry takes the owner's implicit WRITE_DAC away, and a folder locked the same way, are the user's when
// the user owns them and an administrator's when Administrators does (an elevated test's, #5239).
TEST_F(WindowsImageBindingRealTest, WhetherTheUserCouldHaveChangedAFileOrFolder)
{
    using Windows::PlacedBy;
    using Windows::PlacedObject;
    const Windows::UniqueHandle own = openForRead(ownExecutable());
    ASSERT_TRUE(own);
    EXPECT_EQ(placedBy(own.get(), PlacedObject::File), PlacedBy::User);
    const Windows::UniqueHandle ownFolder = openFolder(ownExecutable().parent_path());
    ASSERT_TRUE(ownFolder) << GetLastError();
    EXPECT_EQ(placedBy(ownFolder.get(), PlacedObject::Folder), PlacedBy::User);

    const Windows::UniqueHandle system = openForRead(systemFile(L"cmd.exe"));
    ASSERT_TRUE(system);
    EXPECT_EQ(placedBy(system.get(), PlacedObject::File), PlacedBy::Windows);
    const Windows::UniqueHandle systemFolder = openFolder(systemFile(L"cmd.exe").parent_path());
    ASSERT_TRUE(systemFolder) << GetLastError();
    const Windows::UniqueHandle windowsFolder = openFolder(systemFile(L"cmd.exe").parent_path().parent_path());
    ASSERT_TRUE(windowsFolder) << GetLastError();
    const Windows::UniqueHandle root = openFolder(systemFile(L"cmd.exe").root_path());
    ASSERT_TRUE(root) << GetLastError();
    // An administrator's full token may change System32, the Windows folder and the root, so an elevated TaskSmack
    // keeps fewer bindings (it fails closed, and can usually ask Windows anyway); these hold for a standard token.
    if (!tokenIsElevated())
    {
        EXPECT_EQ(placedBy(systemFolder.get(), PlacedObject::Folder), PlacedBy::Windows);
        EXPECT_EQ(placedBy(windowsFolder.get(), PlacedObject::Folder), PlacedBy::Windows);
        EXPECT_EQ(placedBy(root.get(), PlacedObject::VolumeRoot), PlacedBy::Windows);
    }
    EXPECT_EQ(placedBy(root.get(), PlacedObject::Folder), PlacedBy::User) << "any user may add a folder to the root";

    const Windows::UniqueHandle temp = openFolder(std::filesystem::temp_directory_path());
    ASSERT_TRUE(temp) << GetLastError();
    EXPECT_EQ(placedBy(temp.get(), PlacedObject::Folder), PlacedBy::User);
    EXPECT_EQ(placedBy(INVALID_HANDLE_VALUE, PlacedObject::File), PlacedBy::User) << "a descriptor that can't be read";

    // A locked file or folder this test makes is the user's own, which refuses it; but an elevated test's is owned by
    // Administrators (an administrator's default owner), which TaskSmack's account can't change either: bound, not
    // confirmed (#5239). Either way it isn't Windows'.
    const auto lockedOwnersAnswer = [](HANDLE object)
    {
        PSID owner = nullptr;
        PSECURITY_DESCRIPTOR descriptor = nullptr;
        if (GetSecurityInfo(object, SE_FILE_OBJECT, OWNER_SECURITY_INFORMATION, &owner, nullptr, nullptr, nullptr, &descriptor) !=
            ERROR_SUCCESS)
        {
            return PlacedBy::User;
        }
        const bool administrators = Windows::ownerIsAdministrators(owner);
        LocalFree(descriptor);
        return administrators ? PlacedBy::Administrators : PlacedBy::User;
    };
    const std::filesystem::path locked = scratchWithDacl(L"D:P(A;;FR;;;OW)(A;;FRFX;;;WD)");
    ASSERT_FALSE(locked.empty()) << GetLastError();
    {
        const Windows::UniqueHandle file = openForRead(locked);
        ASSERT_TRUE(file) << GetLastError();
        EXPECT_EQ(placedBy(file.get(), PlacedObject::File), lockedOwnersAnswer(file.get())) << "locked";
    }
    std::error_code ec;
    std::filesystem::remove(locked, ec);

    const auto* const info = ::testing::UnitTest::GetInstance()->current_test_info();
    const std::filesystem::path folder =
        std::filesystem::temp_directory_path() / std::format("tasksmack-image-binding-{}-{}-folder", GetCurrentProcessId(), info->name());
    ASSERT_TRUE(std::filesystem::create_directory(folder, ec)) << ec.message();
    ASSERT_TRUE(lockedWith(folder, L"D:P(A;;FR;;;OW)(A;;FR;;;WD)")) << GetLastError();
    {
        const Windows::UniqueHandle handle = openFolder(folder);
        ASSERT_TRUE(handle) << GetLastError();
        EXPECT_EQ(placedBy(handle.get(), PlacedObject::Folder), lockedOwnersAnswer(handle.get())) << "locked";
    }
    std::filesystem::remove(folder, ec); // the temp folder's FILE_DELETE_CHILD removes it
    EXPECT_FALSE(ec) << ec.message();
}
// This process bound with the real calls is bound with Windows' answer and compared: nothing left unconfirmed.
TEST_F(WindowsImageBindingRealTest, ThisProcessBindsAtItsEntryPointWithWindowsAnswer)
{
    const Windows::UniqueHandle self = openSelf();
    ASSERT_TRUE(self);
    const auto bound = Windows::openProcessImageFile(
        Windows::systemImageFileFunctions(), self.get(), static_cast<std::int32_t>(GetCurrentProcessId()), {});
    ASSERT_TRUE(bound.has_value()) << bound.error();
    EXPECT_TRUE(bound->notCompared.empty()) << bound->notCompared;
}

/// A cache with room for the whole of this test's own executable.
[[nodiscard]] Windows::ImageFileCache cacheForOwnExecutable()
{
    std::error_code ec;
    const auto size = static_cast<std::size_t>(std::filesystem::file_size(ownExecutable(), ec));
    return Windows::ImageFileCache(&StagedSelf::stampOf, size + Windows::ImageFileCache::BLOCK_BYTES);
}

// #5241: the file's side of the comparison is read once for every process of one file, and only the image's memory
// each time after; a changed stamp (the file written since) reads the file again and drops what was kept of it.
TEST_F(WindowsImageBindingRealTest, AnImagesFileIsReadOnceForEveryBindingOfItAtOneStamp)
{
    const Windows::UniqueHandle self = openSelf();
    ASSERT_TRUE(self);
    const auto pid = static_cast<std::int32_t>(GetCurrentProcessId());
    Windows::ImageFileCache cache = cacheForOwnExecutable();
    const auto bindSelf = [&](Windows::ImageFileCache* through)
    {
        const auto bound = Windows::openProcessImageFile(StagedSelf::functions(), self.get(), pid, {}, through);
        EXPECT_TRUE(bound.has_value()) << bound.error();
        if (bound.has_value())
        {
            EXPECT_TRUE(bound->notCompared.empty()) << bound->notCompared;
        }
    };

    bindSelf(nullptr);
    const int uncached = StagedSelf::fileReads;
    ASSERT_GT(uncached, 0);

    StagedSelf::fileReads = 0;
    bindSelf(&cache);
    const int first = StagedSelf::fileReads;
    EXPECT_GT(first, 0) << "the first binding reads the file";
    EXPECT_GT(cache.bytes(), 0U);
    EXPECT_EQ(cache.files(), 1U);

    StagedSelf::fileReads = 0;
    for (int process = 0; process < 3; ++process)
    {
        bindSelf(&cache);
    }
    EXPECT_EQ(StagedSelf::fileReads, 0) << "three more processes of the same file read only their memory";

    bindSelf(nullptr);
    EXPECT_EQ(StagedSelf::fileReads, uncached) << "without the cache each binding reads the file, as before";

    StagedSelf::fileReads = 0;
    StagedSelf::stampTime = 2; // the file written since: its stamp is another
    bindSelf(&cache);
    EXPECT_EQ(StagedSelf::fileReads, first) << "a changed file is read again, all of it";
    EXPECT_EQ(cache.files(), 1U) << "what was kept of it at its old stamp is dropped";

    cache.clear();
    EXPECT_EQ(cache.bytes(), 0U);
    EXPECT_EQ(cache.files(), 0U);
}

// #5241: Process Herpaderping's check holds with the file's side from the cache. The image's memory is still read for
// each process, so one whose code differs is refused exactly as reading the file refuses it.
TEST_F(WindowsImageBindingRealTest, AnImageThatDiffersFromItsFileIsRefusedWhenTheFileComesFromTheCache)
{
    const Windows::UniqueHandle self = openSelf();
    ASSERT_TRUE(self);
    const auto pid = static_cast<std::int32_t>(GetCurrentProcessId());
    Windows::ImageFileCache cache = cacheForOwnExecutable();
    const auto kept = Windows::openProcessImageFile(StagedSelf::functions(), self.get(), pid, {}, &cache);
    ASSERT_TRUE(kept.has_value()) << kept.error();

    StagedSelf::tamperAt = reinterpret_cast<std::uintptr_t>(StagedSelf::realEntry); // its code in memory changed
    StagedSelf::fileReads = 0;
    const auto cached = Windows::openProcessImageFile(StagedSelf::functions(), self.get(), pid, {}, &cache);
    EXPECT_EQ(StagedSelf::fileReads, 0) << "the file's side came from the cache";
    const auto read = Windows::openProcessImageFile(StagedSelf::functions(), self.get(), pid, {});
    ASSERT_FALSE(cached.has_value());
    ASSERT_FALSE(read.has_value());
    EXPECT_EQ(cached.error(), read.error()) << "the same refusal as reading the file";
    EXPECT_TRUE(cached.error().starts_with("Its image in memory doesn't match its executable (")) << cached.error();
}

/// The stamp the cache tests' file has, whatever the handle.
[[nodiscard]] std::optional<WindowsSignature::FileStamp> cacheStamp(HANDLE /*file*/)
{
    return Counted::cacheStamp;
}
/// A stamp for file @p id (0: none, as a file system without file IDs) of @p size bytes.
[[nodiscard]] WindowsSignature::FileStamp stampFor(std::uint8_t id, std::uint64_t size, std::uint64_t changeTime = 1)
{
    std::array<std::uint8_t, WindowsSignature::FileId::SIZE> bytes{};
    bytes.front() = id;
    return {.fileId = WindowsSignature::makeFileId(7, bytes), .changeTime = changeTime, .size = size, .usn = 0};
}

/// A file's bytes, each its offset's low byte plus @p seed, and how many reads of it were made.
struct FakeFileBytes
{
    std::vector<std::byte> bytes;
    int reads = 0;
    std::uint64_t bytesRead = 0; // every byte asked of the file

    FakeFileBytes(std::size_t size, std::uint8_t seed) : bytes(size)
    {
        for (std::size_t i = 0; i < size; ++i)
        {
            bytes[i] = static_cast<std::byte>((i + seed) & 0xFFU);
        }
    }
    /// Reads them as the file's own reader does: false when any of what is asked for is past the end.
    [[nodiscard]] PeImage::ReadAt reader()
    {
        return [this](std::uint64_t offset, std::span<std::byte> out)
        {
            ++reads;
            bytesRead += out.size();
            if (offset > bytes.size() || out.size() > bytes.size() - offset)
            {
                return false;
            }
            std::copy_n(bytes.begin() + static_cast<std::ptrdiff_t>(offset), out.size(), out.begin());
            return true;
        };
    }
};

// #5241: what the cache serves is the file's bytes exactly, across blocks and to the end, and a read past the end
// fails as the file's does; a second read of a file at the same stamp reads nothing.
TEST(WindowsImageFileCacheTest, ItServesTheFilesOwnBytesAndReadsAFileOnce)
{
    constexpr std::size_t BLOCK = Windows::ImageFileCache::BLOCK_BYTES;
    FakeFileBytes file((2 * BLOCK) + 123, 5);
    Counted::cacheStamp = stampFor(1, file.bytes.size());
    Windows::ImageFileCache cache(&cacheStamp, 8 * BLOCK);
    const std::uint64_t size = file.bytes.size();
    const auto expectBytes = [&](const PeImage::ReadAt& read, std::uint64_t offset, std::size_t count)
    {
        std::vector<std::byte> out(count);
        ASSERT_TRUE(read(offset, out)) << offset;
        EXPECT_TRUE(std::ranges::equal(out, std::span(file.bytes).subspan(static_cast<std::size_t>(offset), count))) << offset;
    };
    {
        const PeImage::ReadAt read = cache.reader(nullptr, size, file.reader());
        expectBytes(read, BLOCK - 10, 20); // across a block's end
        expectBytes(read, 0, 64);
        expectBytes(read, size - 7, 7); // the file's last bytes, in its short last block
        std::vector<std::byte> past(8);
        EXPECT_FALSE(read(size - 7, past)) << "past the end, as the file answers";
    }
    EXPECT_EQ(cache.bytes(), size);
    file.reads = 0;
    {
        const PeImage::ReadAt read = cache.reader(nullptr, size, file.reader());
        expectBytes(read, 0, static_cast<std::size_t>(size));
    }
    EXPECT_EQ(file.reads, 0) << "the same file at the same stamp";

    Counted::cacheStamp = stampFor(1, size, 2); // written since
    {
        const PeImage::ReadAt read = cache.reader(nullptr, size, file.reader());
        expectBytes(read, 0, 16);
    }
    EXPECT_EQ(file.reads, 1);
    EXPECT_EQ(cache.files(), 1U);
    EXPECT_EQ(cache.bytes(), BLOCK) << "only the new stamp's block";
}

// #5241: the cache holds at most its bytes, dropping the least recently used file first; a file larger than all of it
// keeps what fits and reads the rest each time, still correctly; a file with no ID, or whose stamp can't be read, isn't
// kept at all.
TEST(WindowsImageFileCacheTest, ItKeepsAtMostItsBytesAndNothingOfAFileItCantKnowAgain)
{
    constexpr std::size_t BLOCK = Windows::ImageFileCache::BLOCK_BYTES;
    Windows::ImageFileCache cache(&cacheStamp, 2 * BLOCK);
    FakeFileBytes first(BLOCK, 1);
    FakeFileBytes second(BLOCK, 2);
    FakeFileBytes third(BLOCK, 3);
    const auto readAll = [&](FakeFileBytes& file, std::uint8_t id)
    {
        Counted::cacheStamp = stampFor(id, file.bytes.size());
        const PeImage::ReadAt read = cache.reader(nullptr, file.bytes.size(), file.reader());
        std::vector<std::byte> out(file.bytes.size());
        EXPECT_TRUE(read(0, out));
        EXPECT_TRUE(out == file.bytes);
    };
    readAll(first, 1);
    readAll(second, 2);
    EXPECT_EQ(cache.bytes(), 2 * BLOCK);
    readAll(first, 1); // the most recently used now
    readAll(third, 3); // drops the second, the least recently used
    EXPECT_EQ(cache.files(), 2U);
    EXPECT_EQ(cache.bytes(), 2 * BLOCK);
    first.reads = 0;
    second.reads = 0;
    readAll(first, 1);
    EXPECT_EQ(first.reads, 0) << "kept";
    readAll(second, 2);
    EXPECT_EQ(second.reads, 1) << "dropped, and read again";

    cache.clear();
    FakeFileBytes large(3 * BLOCK, 4);
    readAll(large, 4);
    EXPECT_EQ(cache.bytes(), 2 * BLOCK) << "what fits";
    large.reads = 0;
    readAll(large, 4);
    EXPECT_EQ(large.reads, 1) << "the block that didn't fit, read again";
    // Small unaligned reads where nothing more fits each read only what they ask, never a whole block they can't keep.
    large.bytesRead = 0;
    {
        Counted::cacheStamp = stampFor(4, large.bytes.size());
        const PeImage::ReadAt read = cache.reader(nullptr, large.bytes.size(), large.reader());
        std::uint64_t asked = 0;
        for (std::size_t offset = (2 * BLOCK) + 3; offset + 100 <= large.bytes.size(); offset += 4093)
        {
            std::vector<std::byte> out(100);
            ASSERT_TRUE(read(offset, out));
            EXPECT_TRUE(std::ranges::equal(out, std::span(large.bytes).subspan(offset, out.size()))) << offset;
            asked += out.size();
        }
        EXPECT_EQ(large.bytesRead, asked) << "no more than an uncached read";
    }
    EXPECT_EQ(cache.bytes(), 2 * BLOCK);

    cache.clear();
    FakeFileBytes unknown(BLOCK, 6);
    readAll(unknown, 0); // no file ID
    unknown.reads = 0;
    readAll(unknown, 0);
    EXPECT_EQ(unknown.reads, 1);
    Counted::cacheStamp.reset(); // a stamp that can't be read
    const PeImage::ReadAt read = cache.reader(nullptr, unknown.bytes.size(), unknown.reader());
    std::vector<std::byte> out(16);
    EXPECT_TRUE(read(0, out));
    EXPECT_EQ(unknown.reads, 2);
    EXPECT_EQ(cache.files(), 0U);
    EXPECT_EQ(cache.bytes(), 0U);
}

// #5241: a walk's token is made at its first AccessCheck and kept for the rest; an object whose descriptor can't be
// read, or whose owner is the user's, is answered before any token is made.
TEST_F(WindowsImageBindingRealTest, ThePlacementTokenIsMadeOnceAndOnlyForAnAccessCheck)
{
    using Windows::PlacedBy;
    using Windows::PlacedObject;
    Counted::tokensMade = 0;
    Windows::PlacementToken token(&countedToken);
    // Open without READ_CONTROL, so its descriptor can't be read (INVALID_HANDLE_VALUE wouldn't do: it is this
    // process's pseudo-handle, whose descriptor can be).
    const Windows::UniqueHandle unreadable = openForIdentity(ownExecutable());
    ASSERT_TRUE(unreadable);
    EXPECT_EQ(Windows::whoCouldHavePlaced(unreadable.get(), PlacedObject::File, token), PlacedBy::User);
    EXPECT_EQ(Counted::tokensMade, 0) << "a descriptor that can't be read needs no token";
    // An elevated test's build output is owned by Administrators, which goes on to the AccessCheck.
    if (!tokenIsElevated())
    {
        const Windows::UniqueHandle own = openForRead(ownExecutable());
        ASSERT_TRUE(own);
        EXPECT_EQ(Windows::whoCouldHavePlaced(own.get(), PlacedObject::File, token), PlacedBy::User);
        EXPECT_EQ(Counted::tokensMade, 0) << "nor does the user's own file";
    }
    Counted::tokensMade = 0;
    Windows::PlacementToken walk(&countedToken);

    const Windows::UniqueHandle system = openForRead(systemFile(L"cmd.exe"));
    ASSERT_TRUE(system);
    const PlacedBy cmd = Windows::whoCouldHavePlaced(system.get(), PlacedObject::File, walk);
    EXPECT_EQ(cmd, placedBy(system.get(), PlacedObject::File)) << "the same answer as a token of its own";
    EXPECT_EQ(Windows::whoCouldHavePlaced(system.get(), PlacedObject::File, walk), cmd);
    EXPECT_EQ(Counted::tokensMade, 1) << "made at the first AccessCheck and kept";

    Windows::PlacementToken none(nullptr);
    EXPECT_EQ(Windows::whoCouldHavePlaced(system.get(), PlacedObject::File, none), PlacedBy::User) << "no token: the user's";
}

// The image away from its entry point (#4075), as a .NET Framework executable's or a relocated one's is: found by the
// PEB's hint, confirmed by Windows, compared with its file at that mapping, and bound to this process's own file.
TEST_F(WindowsImageBindingRealTest, AnImageAwayFromItsEntryPointIsBoundByWindowsAnswer)
{
    StagedSelf::entryNotImage = true;
    const Windows::UniqueHandle self = openSelf();
    ASSERT_TRUE(self);
    const auto bound =
        Windows::openProcessImageFile(StagedSelf::functions(), self.get(), static_cast<std::int32_t>(GetCurrentProcessId()), {});
    ASSERT_TRUE(bound.has_value()) << bound.error();
    EXPECT_TRUE(bound->notCompared.empty()) << bound->notCompared;
    const Windows::UniqueHandle own = openForRead(ownExecutable());
    ASSERT_TRUE(own);
    EXPECT_EQ(Windows::fileIdentity(bound->file.get()), Windows::fileIdentity(own.get()));
}

// #4057's attack on the hint: the PEB names a signed file's image, mapped as a program, and the exe was padded to its
// size. It is an image mapping made to run, under that file's name, of that size; Windows' answer refuses it.
TEST_F(WindowsImageBindingRealTest, ADecoyAtThePebsHintIsRefused)
{
    const ProgramDecoy decoy(copyOfCmd());
    ASSERT_NE(decoy.view, nullptr);
    StagedSelf::entryNotImage = true;
    StagedSelf::pebHint = decoy.base();
    StagedSelf::pretendSize = decoy.size;
    const Windows::UniqueHandle self = openSelf();
    ASSERT_TRUE(self);
    const auto refused =
        Windows::openProcessImageFile(StagedSelf::functions(), self.get(), static_cast<std::int32_t>(GetCurrentProcessId()), {});
    ASSERT_FALSE(refused.has_value()) << "bound " << WinString::wideToUtf8(Windows::heldFileName(refused->file.get()));
    EXPECT_EQ(refused.error(), NOT_ITS_IMAGE);
}

// #4075's attack at the entry point: a signed file's image mapped as a program where the entry point is (here: the entry
// point reported inside the decoy's mapping), and the exe padded to its size. Its mapping, name, identity and size are
// all the decoy's; Windows' answer refuses it before its memory is compared.
TEST_F(WindowsImageBindingRealTest, ADecoyAtTheEntryPointIsRefused)
{
    const ProgramDecoy decoy(copyOfCmd());
    ASSERT_NE(decoy.view, nullptr);
    StagedSelf::pretendEntry = reinterpret_cast<void*>(decoy.base() + 0x1000); // NOLINT(performance-no-int-to-ptr) - inside the decoy
    StagedSelf::pretendSize = decoy.size;
    const Windows::UniqueHandle self = openSelf();
    ASSERT_TRUE(self);
    const auto refused =
        Windows::openProcessImageFile(StagedSelf::functions(), self.get(), static_cast<std::int32_t>(GetCurrentProcessId()), {});
    ASSERT_FALSE(refused.has_value()) << "bound " << WinString::wideToUtf8(Windows::heldFileName(refused->file.get()));
    EXPECT_EQ(refused.error(), NOT_ITS_IMAGE);
}

// A decoy mapped as a resource, which needs only read access to its file (so a packaged app's file can be one), isn't
// taken as the image at the entry point or at the PEB's hint (#4075 review).
TEST_F(WindowsImageBindingRealTest, AResourceMappedDecoyIsNeverTakenAsTheImage)
{
    const ResourceDecoy decoy;
    ASSERT_NE(decoy.module, nullptr) << GetLastError();
    const Windows::UniqueHandle self = openSelf();
    ASSERT_TRUE(self);
    const auto pid = static_cast<std::int32_t>(GetCurrentProcessId());

    StagedSelf::pretendEntry = reinterpret_cast<void*>(decoy.base + 0x1000); // NOLINT(performance-no-int-to-ptr) - inside the decoy
    StagedSelf::pretendSize = decoy.size;
    const auto atEntry = Windows::openProcessImageFile(StagedSelf::functions(), self.get(), pid, {});
    ASSERT_FALSE(atEntry.has_value());
    EXPECT_EQ(atEntry.error(), NOT_A_PROGRAM);

    StagedSelf::reset();
    StagedSelf::entryNotImage = true;
    StagedSelf::pebHint = decoy.base;
    StagedSelf::pretendSize = decoy.size;
    const auto atHint = Windows::openProcessImageFile(StagedSelf::functions(), self.get(), pid, {});
    ASSERT_FALSE(atHint.has_value());
    EXPECT_EQ(atHint.error(), NOT_AT_ENTRY_POINT);
}

// N1 and N3 of the #4075 re-review with the real calls: this process maps a copy of cmd.exe it made as a program where
// its entry point is said to be, and says it was created from that copy's name (renaming its exe away and putting the
// copy there). Then it keeps Windows from being asked, by hiding its token in session 0 and denying the query, or by
// locking the copy so it may read it but not run it. The creation name holds the held file, but TaskSmack's user owns
// it, in a folder it can write, so neither path keeps the binding.
TEST_F(WindowsImageBindingRealTest, ADecoyThisUserPutAtItsCreationNameIsRefused)
{
    ASSERT_FALSE(copyOfCmd().empty());
    constexpr std::string_view PLACED = ", and TaskSmack's account could have put the file at the name it was started from";
    {
        const ProgramDecoy decoy(m_Scratch);
        ASSERT_NE(decoy.view, nullptr);
        StagedSelf::pretendEntry = reinterpret_cast<void*>(decoy.base() + 0x1000); // NOLINT(performance-no-int-to-ptr) - inside the decoy
        StagedSelf::pretendSize = decoy.size;
        StagedSelf::creationName = ntNameOf(m_Scratch);
        ASSERT_FALSE(StagedSelf::creationName.empty());
        const Windows::UniqueHandle self = openSelf();
        ASSERT_TRUE(self);
        const auto pid = static_cast<std::int32_t>(GetCurrentProcessId());

        StagedSelf::askerDenied = true;
        const auto hiddenToken = Windows::openProcessImageFile(StagedSelf::functions(), self.get(), pid, {});
        ASSERT_FALSE(hiddenToken.has_value()) << "bound with " << hiddenToken->notCompared;
        EXPECT_EQ(hiddenToken.error(),
                  unconfirmed("it runs as another account or with more privilege, which only an administrator can ask about" +
                              std::string(PLACED)));

        StagedSelf::askerDenied = false;
        StagedSelf::reOpenDenied = true;
        ASSERT_TRUE(lockedWith(m_Scratch, L"D:P(A;;FR;;;OW)(A;;FR;;;WD)")) << GetLastError();
        const auto locked = Windows::openProcessImageFile(StagedSelf::functions(), self.get(), pid, {});
        ASSERT_FALSE(locked.has_value()) << "bound with " << locked->notCompared;
        EXPECT_EQ(locked.error(), unconfirmed("its file's permissions don't let TaskSmack ask" + std::string(PLACED)));
    }
}

// Finding 6's assumption, measured (#4075 re-review): an image section made from a handle without FILE_EXECUTE (all a
// packaged app's file under WindowsApps gives its user) can still be mapped as a program. SEC_IMAGE with PAGE_READONLY
// or PAGE_WRITECOPY is allowed on a GENERIC_READ handle, and its view's allocation reads PAGE_EXECUTE_WRITECOPY, just
// as the loader's does; only an executable section protection needs FILE_EXECUTE. So the PAGE_EXECUTE_WRITECOPY test
// refuses resource mappings (SEC_IMAGE_NO_EXECUTE, LOAD_LIBRARY_AS_IMAGE_RESOURCE), whose views never read so, but not
// a read-only decoy: that one is stopped by the creation name and the placement check, which this proves are needed.
TEST_F(WindowsImageBindingRealTest, AnImageSectionFromAFileThatCantBeRunStillReadsAsAProgram)
{
    const auto createSection = Windows::ntdllProc<NtCreateSectionFn>("NtCreateSection");
    const auto mapView = Windows::ntdllProc<NtMapViewOfSectionFn>("NtMapViewOfSection");
    const auto unmap = Windows::ntdllProc<NtUnmapViewOfSectionFn>("NtUnmapViewOfSection");
    ASSERT_NE(createSection, nullptr);
    ASSERT_NE(mapView, nullptr);
    ASSERT_NE(unmap, nullptr);
    const Windows::UniqueHandle file = openForRead(systemFile(L"cmd.exe"));
    ASSERT_TRUE(file) << GetLastError();

    /// The AllocationProtect of a view of a section made with @p attribute and @p protect, or 0 when either fails.
    const auto allocationProtect = [&](ULONG attribute, ULONG protect) -> DWORD
    {
        HANDLE section = nullptr;
        if (createSection(&section, SECTION_MAP_READ | SECTION_QUERY, nullptr, nullptr, protect, attribute, file.get()) < 0)
        {
            return 0;
        }
        const Windows::UniqueHandle held(section);
        void* view = nullptr;
        SIZE_T viewSize = 0;
        constexpr ULONG VIEW_UNMAP = 2;
        if (mapView(held.get(), GetCurrentProcess(), &view, 0, 0, nullptr, &viewSize, VIEW_UNMAP, 0, PAGE_READONLY) < 0 || view == nullptr)
        {
            return 0;
        }
        MEMORY_BASIC_INFORMATION region{};
        const SIZE_T queried = VirtualQuery(view, &region, sizeof(region));
        unmap(GetCurrentProcess(), view);
        return queried == 0 ? 0 : region.AllocationProtect;
    };
    constexpr ULONG SEC_IMAGE_ATTRIBUTE = 0x1000000;
    constexpr ULONG SEC_IMAGE_NO_EXECUTE_ATTRIBUTE = 0x11000000;
    EXPECT_EQ(allocationProtect(SEC_IMAGE_ATTRIBUTE, PAGE_EXECUTE_READ), 0U) << "an executable section needs FILE_EXECUTE";
    EXPECT_NE(allocationProtect(SEC_IMAGE_NO_EXECUTE_ATTRIBUTE, PAGE_READONLY), static_cast<DWORD>(PAGE_EXECUTE_WRITECOPY));
    // What this Windows does with a read-only image section, recorded, not asserted: the binding mustn't depend on it.
    const DWORD readOnly = allocationProtect(SEC_IMAGE_ATTRIBUTE, PAGE_READONLY);
    RecordProperty("ReadOnlyImageSectionAllocationProtect", std::format("{:#x}", readOnly));
    std::println("SEC_IMAGE PAGE_READONLY from a GENERIC_READ handle: AllocationProtect {:#x}", readOnly);
}

// #4986: the image comparison, the hash and the signature check each read the held file again, which is sound only if
// nothing can write it while it is held. A running image's file can't be opened for writing at all (its image section
// is in use), and a writable section needs a handle that can write, so none can be made of it now.
TEST_F(WindowsImageBindingRealTest, ARunningImagesFileRefusesAWriterAndAWritableSection)
{
    const std::filesystem::path own = ownExecutable();
    constexpr DWORD SHARE_ALL = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;
    const Windows::UniqueHandle writer(CreateFileW(own.c_str(), FILE_WRITE_DATA, SHARE_ALL, nullptr, OPEN_EXISTING, 0, nullptr));
    const DWORD writerError = GetLastError();
    EXPECT_FALSE(writer);
    EXPECT_EQ(writerError, static_cast<DWORD>(ERROR_SHARING_VIOLATION));

    const Windows::UniqueHandle reader(CreateFileW(own.c_str(), GENERIC_READ, SHARE_ALL, nullptr, OPEN_EXISTING, 0, nullptr));
    ASSERT_TRUE(reader) << GetLastError();
    const Windows::UniqueHandle section(CreateFileMappingW(reader.get(), nullptr, PAGE_READWRITE, 0, 0, nullptr));
    const DWORD sectionError = GetLastError();
    EXPECT_FALSE(section);
    EXPECT_EQ(sectionError, static_cast<DWORD>(ERROR_ACCESS_DENIED));
}

// #4986: what share modes don't name, a writable mapping, still refuses an open that denies write sharing, as the held
// file's does (measured on NTFS, Windows 11). A view mapped earlier, its file and section handles closed, refuses it; so
// does a writable section with no view; once both are gone the open succeeds. The other way round, a file held so can't
// be opened for writing, so no writable section can be made of it while it is held. So no write can land between the
// image comparison and the hash or the signature check.
TEST_F(WindowsImageBindingRealTest, AWritableMappingRefusesTheHeldOpenAndTheHeldOpenRefusesAWriter)
{
    const auto* const info = ::testing::UnitTest::GetInstance()->current_test_info();
    m_Scratch =
        std::filesystem::temp_directory_path() / std::format("tasksmack-image-binding-{}-{}.bin", GetCurrentProcessId(), info->name());
    std::ofstream(m_Scratch, std::ios::binary) << std::string(4096, 'x');

    constexpr DWORD SHARE_ALL = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;
    const auto openWriter = [&]
    {
        return Windows::UniqueHandle(
            CreateFileW(m_Scratch.c_str(), GENERIC_READ | GENERIC_WRITE, SHARE_ALL, nullptr, OPEN_EXISTING, 0, nullptr));
    };
    /// The held open's outcome: 0 when it succeeds, else its error.
    const auto heldOpenError = [&] -> DWORD
    {
        const Windows::UniqueHandle held = openForRead(m_Scratch);
        return held ? 0 : GetLastError();
    };

    std::unique_ptr<void, decltype(&UnmapViewOfFile)> view(nullptr, &UnmapViewOfFile);
    {
        const Windows::UniqueHandle writer = openWriter();
        ASSERT_TRUE(writer) << GetLastError();
        const Windows::UniqueHandle section(CreateFileMappingW(writer.get(), nullptr, PAGE_READWRITE, 0, 0, nullptr));
        ASSERT_TRUE(section) << GetLastError();
        view.reset(MapViewOfFile(section.get(), FILE_MAP_WRITE, 0, 0, 0));
        ASSERT_NE(view, nullptr) << GetLastError();
    }
    EXPECT_EQ(heldOpenError(), static_cast<DWORD>(ERROR_SHARING_VIOLATION)) << "a writable view, its handles closed";
    view.reset();
    EXPECT_EQ(heldOpenError(), 0U) << "the view unmapped";

    {
        Windows::UniqueHandle section;
        {
            const Windows::UniqueHandle writer = openWriter();
            ASSERT_TRUE(writer) << GetLastError();
            section.reset(CreateFileMappingW(writer.get(), nullptr, PAGE_READWRITE, 0, 0, nullptr));
            ASSERT_TRUE(section) << GetLastError();
        }
        EXPECT_EQ(heldOpenError(), static_cast<DWORD>(ERROR_SHARING_VIOLATION)) << "a writable section with no view";
    }
    EXPECT_EQ(heldOpenError(), 0U) << "the section closed";

    const Windows::UniqueHandle held = openForRead(m_Scratch);
    ASSERT_TRUE(held) << GetLastError();
    const Windows::UniqueHandle lateWriter = openWriter();
    const DWORD lateError = GetLastError();
    EXPECT_FALSE(lateWriter);
    EXPECT_EQ(lateError, static_cast<DWORD>(ERROR_SHARING_VIOLATION)) << "a writer while the file is held";
    const Windows::UniqueHandle lateSection(CreateFileMappingW(held.get(), nullptr, PAGE_READWRITE, 0, 0, nullptr));
    EXPECT_FALSE(lateSection) << "a writable section from the held, read-only handle";
}
} // namespace
} // namespace Platform
