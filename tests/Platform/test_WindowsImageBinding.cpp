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
#include "Platform/Windows/WinString.h"
#include "Platform/Windows/WindowsHandles.h"
#include "Platform/Windows/WindowsImageFile.h"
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
#include <sddl.h>     // ConvertStringSecurityDescriptorToSecurityDescriptorW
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
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>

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
    static inline LONG kernelStatus = 0;             // what ProcessImageFileMapping answers
    static inline bool askerDenied = false;          // OpenProcess for PROCESS_QUERY_INFORMATION is refused
    static inline bool sameProcess = true;           // what CompareObjectHandles answers
    static inline DWORD reOpenError = ERROR_SUCCESS; // ReOpenFile fails with this, when not 0
    static inline bool userCanChange = true;         // what the file-change check answers
    static inline bool packaged = false;             // whether GetPackageFullName finds a package
    static inline ReadRefusalEvidence evidence{};    // what the refusal evidence says
    static inline int kernelQuestions = 0;
    static inline int mappedQueries = 0;
    static inline int handleComparisons = 0;
    static inline ACCESS_MASK reOpenAccess = 0;

    static void reset(const std::filesystem::path& image)
    {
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
        userCanChange = true;
        packaged = false;
        evidence = ReadRefusalEvidence{.tokenShowsPrivilege = false, .theirSession = 1, .ourSession = 1};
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
            PROCESS_BASIC_INFORMATION basic{};
            basic.PebBaseAddress = static_cast<PPEB>(fakeAddress(FAKE_PEB));
            std::memcpy(info, &basic, sizeof(basic));
            if (written != nullptr)
            {
                *written = sizeof(basic);
            }
            return 0;
        }
        if (infoClass == PROCESS_IMAGE_FILE_NAME_CLASS)
        {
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
        if (reinterpret_cast<std::uintptr_t>(address) == FAKE_PEB + (2 * sizeof(void*)) && size == sizeof(void*))
        {
            std::memcpy(buffer, &pebImageBase, sizeof(void*));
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
        return OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, GetCurrentProcessId());
    }
    static BOOL WINAPI compareObjectHandles(HANDLE /*first*/, HANDLE /*second*/)
    {
        ++handleComparisons;
        return sameProcess ? TRUE : FALSE;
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
    static bool fileUserCanChange(HANDLE /*file*/)
    {
        return userCanChange;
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
            .localFile = Windows::systemLocalFileFunctions(),
            .reOpenFile = &reOpenFile,
            .fileUserCanChange = &fileUserCanChange,
            .getPackageFullName = &getPackageFullName,
            .refusalEvidence = &refusalEvidence,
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
    FakeProcess::userCanChange = false;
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
    FakeProcess::userCanChange = false;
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
// signed exe from WindowsApps where it was. TaskSmack may read that file but not run it, and can't change it, so
// Windows can't be asked. The process isn't packaged, and the file at the name it was created from is its own exe:
// either refuses the decoy.
TEST_F(WindowsImageBindingTest, APackagedAppsFileAsADecoyAtTheEntryPointIsRefused)
{
    createdFromAnotherFile();
    FakeProcess::reOpenError = ERROR_ACCESS_DENIED;
    FakeProcess::userCanChange = false;
    const auto notPackaged = bind(false);
    ASSERT_FALSE(notPackaged.has_value());
    EXPECT_EQ(notPackaged.error(), unconfirmed("its file's permissions don't let TaskSmack ask, and it isn't a packaged app"));

    FakeProcess::packaged = true; // a sparse package, say: still created from its own exe
    const auto otherFile = bind(false);
    ASSERT_FALSE(otherFile.has_value());
    EXPECT_EQ(otherFile.error(), unconfirmed(std::string(PACKAGED) + ", and the file at the name it was started from isn't this one"));

    FakeProcess::creationName = L"\\Device\\HarddiskVolume999\\gone.exe"; // a volume that isn't there
    const auto gone = bind(false);
    ASSERT_FALSE(gone.has_value());
    EXPECT_TRUE(gone.error().starts_with(
        std::format("{}{}, and the file at the name it was started from can't be opened: ", UNCONFIRMED, PACKAGED)))
        << gone.error();
}

// A file the user can change or re-permit (whoever owns it: one Administrators own may still give Everyone full
// control) has permissions the user could have set to keep TaskSmack from asking, so it refuses the image.
TEST_F(WindowsImageBindingTest, AFileTheUserCanChangeIsTheUsersRefusal)
{
    FakeProcess::reOpenError = ERROR_ACCESS_DENIED;
    FakeProcess::userCanChange = true;
    FakeProcess::packaged = true;
    const auto refused = bind(false);
    ASSERT_FALSE(refused.has_value());
    EXPECT_EQ(refused.error(), unconfirmed("its file's permissions don't let TaskSmack ask, and TaskSmack's account can change them"));

    // Without the check, the same: taken as the user's to change.
    Windows::ImageFileFunctions fns = FakeProcess::functions(false);
    fns.fileUserCanChange = nullptr;
    const auto unknown = Windows::openProcessImageFile(fns, GetCurrentProcess(), FAKE_PID, {});
    ASSERT_FALSE(unknown.has_value());
    EXPECT_EQ(unknown.error(), refused.error());
}

// The process's refusal to be asked counts as Windows' only by its readable token, or, when its token is hidden too, by
// its session (#4075 review: a same-user task in session 0 can hide both). Either way the creation name must hold the
// held file, so a hidden token in another session can't keep a decoy bound.
TEST_F(WindowsImageBindingTest, AHiddenTokenInAnotherSessionKeepsTheBindingOnlyByItsCreationName)
{
    FakeProcess::askerDenied = true;
    FakeProcess::evidence = {.tokenShowsPrivilege = std::nullopt, .theirSession = 0, .ourSession = 1};
    const auto ownFile = bind(false);
    ASSERT_TRUE(ownFile.has_value()) << ownFile.error();
    EXPECT_TRUE(ownFile->notCompared.starts_with(NOTE)) << ownFile->notCompared;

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

    FakeProcess::reset(m_Image);
    FakeProcess::reOpenError = ERROR_SHARING_VIOLATION;
    const auto sharing = bind(false);
    ASSERT_FALSE(sharing.has_value());
    EXPECT_EQ(sharing.error(), unconfirmed("its file can't be opened to ask: " + WinString::win32ErrorText(ERROR_SHARING_VIOLATION)));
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

    static LONG NTAPI ntQueryInformationProcess(HANDLE process, ULONG infoClass, PVOID info, ULONG length, PULONG written)
    {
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
        return ReadProcessMemory(process, address, buffer, size, read);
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
    }

    [[nodiscard]] static Windows::ImageFileFunctions functions()
    {
        Windows::ImageFileFunctions fns = Windows::systemImageFileFunctions();
        fns.ntQueryInformationProcess = &ntQueryInformationProcess;
        fns.virtualQueryEx = &virtualQueryEx;
        fns.readProcessMemory = &readProcessMemory;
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

/// cmd.exe's image section, mapped into this process as Windows maps a program (PAGE_EXECUTE_WRITECOPY), as a process
/// that swaps a decoy in for its own image maps it. Nothing in it runs: no loader sees it, and no thread starts there.
/// Unmapped when it goes.
struct ProgramDecoy
{
    std::filesystem::path path = systemFile(L"cmd.exe");
    void* view = nullptr;
    ULONG size = fileSize(path);

    ProgramDecoy()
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

/// The file @p path, open for GENERIC_READ as openProcessImageFile() holds an image's file.
[[nodiscard]] Windows::UniqueHandle openForRead(const std::filesystem::path& path)
{
    return Windows::UniqueHandle(CreateFileW(
        path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
}

[[nodiscard]] std::filesystem::path ownExecutable()
{
    std::wstring path(32768, L'\0');
    path.resize(GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size())));
    return path;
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
        PSECURITY_DESCRIPTOR descriptor = nullptr;
        if (ConvertStringSecurityDescriptorToSecurityDescriptorW(std::wstring(sddl).c_str(), SDDL_REVISION_1, &descriptor, nullptr) == 0)
        {
            return {};
        }
        const std::unique_ptr<void, decltype(&LocalFree)> held(descriptor, &LocalFree);
        if (SetFileSecurityW(m_Scratch.c_str(), DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION, descriptor) == 0)
        {
            return {};
        }
        return m_Scratch;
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

// Whether the user can change a file is its effective access, not its owner (#4075 review): the test's own build output
// and a file whose DACL gives Everyone WRITE_DAC are the user's to change; System32's cmd.exe isn't, nor is a file of the
// user's whose OWNER RIGHTS entry takes the owner's implicit WRITE_DAC away and which grants the user only read and run.
TEST_F(WindowsImageBindingRealTest, WhetherTheUserCanChangeAFileIsItsEffectiveAccess)
{
    const Windows::UniqueHandle own = openForRead(ownExecutable());
    ASSERT_TRUE(own);
    EXPECT_TRUE(Windows::userCanChangeFile(own.get()));
    const Windows::UniqueHandle system = openForRead(systemFile(L"cmd.exe"));
    ASSERT_TRUE(system);
    EXPECT_FALSE(Windows::userCanChangeFile(system.get()));

    const std::filesystem::path readOnly = scratchWithDacl(L"D:P(A;;FR;;;OW)(A;;FRFX;;;WD)");
    ASSERT_FALSE(readOnly.empty()) << GetLastError();
    {
        const Windows::UniqueHandle file = openForRead(readOnly);
        ASSERT_TRUE(file) << GetLastError();
        EXPECT_FALSE(Windows::userCanChangeFile(file.get())) << "owner rights taken away, only read and run granted";
    }
    std::error_code ec;
    std::filesystem::remove(readOnly, ec);

    const std::filesystem::path everyone = scratchWithDacl(L"D:P(A;;FR;;;OW)(A;;0x40000;;;WD)(A;;FR;;;WD)"); // WRITE_DAC to Everyone
    ASSERT_FALSE(everyone.empty()) << GetLastError();
    const Windows::UniqueHandle file = openForRead(everyone);
    ASSERT_TRUE(file) << GetLastError();
    EXPECT_TRUE(Windows::userCanChangeFile(file.get())) << "Everyone may rewrite its DACL";
    EXPECT_TRUE(Windows::userCanChangeFile(INVALID_HANDLE_VALUE)) << "a descriptor that can't be read answers yes";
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
    const ProgramDecoy decoy;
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
    const ProgramDecoy decoy;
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

} // namespace
} // namespace Platform
