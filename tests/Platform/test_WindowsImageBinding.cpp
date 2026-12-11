/// @file test_WindowsImageBinding.cpp
/// @brief #4075: Windows is asked whether the file a process's image was mapped from is the process's image file
/// (Windows::askWhetherImageFile(), ProcessImageFileMapping), so a decoy mapped where the image is, or named by the
/// PEB's ImageBaseAddress, is refused; an image away from its entry point (a .NET Framework executable, a relocated
/// one) is bound by that answer alone; and one at its entry point keeps its binding, with a note, only when Windows
/// kept the question from being asked. Through fakes, and on this test process with the real calls, a few of them
/// wrapped to stage the attacks: a decoy (cmd.exe, mapped here as an image resource) at the entry point or at the PEB's
/// hint. Nothing here is privileged, nothing is started and nothing changes the machine.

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
#include <winternl.h> // PROCESS_BASIC_INFORMATION
// clang-format on

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <expected>
#include <filesystem>
#include <format>
#include <fstream>
#include <ios>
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
constexpr ULONG PROCESS_IMAGE_INFORMATION_CLASS = 37;
constexpr ULONG PROCESS_IMAGE_FILE_MAPPING_CLASS = 44;
constexpr LONG STATUS_UNSUCCESSFUL_VALUE = static_cast<LONG>(0xC0000001UL);
constexpr LONG STATUS_INVALID_INFO_CLASS_VALUE = static_cast<LONG>(0xC0000003UL);
constexpr LONG STATUS_INVALID_HANDLE_VALUE = static_cast<LONG>(0xC0000008UL);

/// The refusals, as openProcessImageFile() words them with nothing to add.
constexpr std::string_view NOT_AT_ENTRY_POINT = "Its executable's image isn't where Windows says it is, so it couldn't be confirmed";
constexpr std::string_view NOT_ITS_IMAGE =
    "Its executable isn't the file Windows started the process from, so the file there isn't the image it runs";
constexpr std::string_view UNCONFIRMED = "Its executable couldn't be confirmed as the image it runs (";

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
    static inline ULONG imageFileSize = 3;
    static inline bool relocated = false;
    static inline std::uintptr_t pebImageBase = EXE_BASE;
    static inline LONG kernelStatus = 0;             // what ProcessImageFileMapping answers
    static inline bool askerDenied = false;          // OpenProcess for PROCESS_QUERY_INFORMATION is refused
    static inline DWORD reOpenError = ERROR_SUCCESS; // ReOpenFile fails with this, when not 0
    static inline bool ownedByUser = true;           // what the file-owner check answers
    static inline int kernelQuestions = 0;
    static inline int mappedQueries = 0;
    static inline ACCESS_MASK reOpenAccess = 0;

    static void reset(const std::filesystem::path& image)
    {
        mappedName = ntNameOf(image);
        imageFileSize = 3;
        relocated = false;
        pebImageBase = EXE_BASE;
        kernelStatus = 0;
        askerDenied = false;
        reOpenError = ERROR_SUCCESS;
        ownedByUser = true;
        kernelQuestions = 0;
        mappedQueries = 0;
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
    static bool fileOwnedByUser(HANDLE /*file*/)
    {
        return ownedByUser;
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
            .compareObjectHandles = nullptr,
            .localFile = Windows::systemLocalFileFunctions(),
            .reOpenFile = &reOpenFile,
            .fileOwnedByUser = &fileOwnedByUser,
        };
    }
};

constexpr std::int32_t FAKE_PID = 4242;

class WindowsImageBindingTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        const auto* const info = ::testing::UnitTest::GetInstance()->current_test_info();
        m_Image =
            std::filesystem::temp_directory_path() / std::format("tasksmack-image-binding-{}-{}.exe", GetCurrentProcessId(), info->name());
        std::ofstream(m_Image, std::ios::binary) << "abc";
        FakeProcess::reset(m_Image);
        ASSERT_FALSE(FakeProcess::mappedName.empty());
    }
    void TearDown() override
    {
        std::error_code ec;
        std::filesystem::remove(m_Image, ec);
    }

    [[nodiscard]] static std::expected<Windows::HeldImageFile, std::string> bind(bool compare)
    {
        return Windows::openProcessImageFile(FakeProcess::functions(compare), GetCurrentProcess(), FAKE_PID, {});
    }

    std::filesystem::path m_Image;
};

// Without the calls that ask Windows, an image away from its entry point is refused as before (#4057), and nothing is
// looked up by a name.
TEST_F(WindowsImageBindingTest, AnImageAwayFromItsEntryPointIsntBoundWithoutWindowsAnswer)
{
    FakeProcess::relocated = true;
    Windows::ImageFileFunctions fns = FakeProcess::functions(true);
    fns.reOpenFile = nullptr;
    const auto refused = Windows::openProcessImageFile(fns, GetCurrentProcess(), FAKE_PID, {});
    ASSERT_FALSE(refused.has_value());
    EXPECT_EQ(refused.error(), NOT_AT_ENTRY_POINT);
    EXPECT_EQ(FakeProcess::mappedQueries, 0);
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

// The hint is only taken where an image mapping starts: free memory, or a page inside a mapping, refuses the image.
TEST_F(WindowsImageBindingTest, AHintThatIsntWhereAnImageMappingStartsIsRefused)
{
    FakeProcess::relocated = true;
    for (const std::uintptr_t hint : {RELOCATED_ENTRY, EXE_BASE + 0x1000, std::uintptr_t{0}})
    {
        FakeProcess::pebImageBase = hint;
        const auto refused = bind(true);
        ASSERT_FALSE(refused.has_value()) << std::format("{:#x}", hint);
        EXPECT_EQ(refused.error(), NOT_AT_ENTRY_POINT) << std::format("{:#x}", hint);
    }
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
    FakeProcess::ownedByUser = false; // a packaged app's file, say
    const auto permissions = bind(true);
    ASSERT_FALSE(permissions.has_value());
    EXPECT_EQ(permissions.error(),
              std::string(UNCONFIRMED) + "its file's permissions, which another account set, don't let TaskSmack ask)");

    FakeProcess::reset(m_Image);
    FakeProcess::relocated = true;
    FakeProcess::kernelStatus = STATUS_INVALID_INFO_CLASS_VALUE;
    const auto unknown = bind(true);
    ASSERT_FALSE(unknown.has_value());
    EXPECT_EQ(unknown.error(), std::string(UNCONFIRMED) + "this version of Windows can't be asked)");

    FakeProcess::reset(m_Image);
    FakeProcess::relocated = true;
    FakeProcess::askerDenied = true;
    const auto asker = bind(true);
    ASSERT_FALSE(asker.has_value());
    EXPECT_EQ(asker.error(), std::string(UNCONFIRMED) + "the process refuses to be asked)");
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

// At the entry point, a question Windows kept from being asked (the file's permissions set by another account, as a
// packaged app's are; a Windows that doesn't know it) leaves the binding as it was, with a note saying so.
TEST_F(WindowsImageBindingTest, AtTheEntryPointARefusalWindowsMadeKeepsTheBindingWithANote)
{
    FakeProcess::reOpenError = ERROR_ACCESS_DENIED;
    FakeProcess::ownedByUser = false;
    const auto permissions = bind(false);
    ASSERT_TRUE(permissions.has_value()) << permissions.error();
    EXPECT_EQ(permissions->notCompared,
              "its file wasn't confirmed by Windows as the one it started from: its file's permissions, which another account set, "
              "don't let TaskSmack ask");

    FakeProcess::reset(m_Image);
    FakeProcess::kernelStatus = STATUS_INVALID_INFO_CLASS_VALUE;
    const auto unknown = bind(false);
    ASSERT_TRUE(unknown.has_value()) << unknown.error();
    EXPECT_EQ(unknown->notCompared,
              "its file wasn't confirmed by Windows as the one it started from: this version of Windows can't be asked");

    // Without the calls (a table that has none), as before #4075 and with no note.
    Windows::ImageFileFunctions fns = FakeProcess::functions(false);
    fns.reOpenFile = nullptr;
    const auto noCalls = Windows::openProcessImageFile(fns, GetCurrentProcess(), FAKE_PID, {});
    ASSERT_TRUE(noCalls.has_value()) << noCalls.error();
    EXPECT_TRUE(noCalls->notCompared.empty()) << noCalls->notCompared;
}

// At the entry point, a refusal the process or its user could have arranged refuses the image: the process's own DACL,
// the permissions of a file the user owns (or one whose owner can't be told), or an answer that isn't yes or no.
TEST_F(WindowsImageBindingTest, AtTheEntryPointARefusalTheProcessCouldArrangeRefusesIt)
{
    FakeProcess::reOpenError = ERROR_ACCESS_DENIED;
    const auto owned = bind(false);
    ASSERT_FALSE(owned.has_value());
    EXPECT_EQ(owned.error(),
              std::format("{}its file can't be opened to ask: {})", UNCONFIRMED, WinString::win32ErrorText(ERROR_ACCESS_DENIED)));

    Windows::ImageFileFunctions fns = FakeProcess::functions(false);
    fns.fileOwnedByUser = nullptr;
    FakeProcess::ownedByUser = false; // not asked: no call
    const auto unknownOwner = Windows::openProcessImageFile(fns, GetCurrentProcess(), FAKE_PID, {});
    ASSERT_FALSE(unknownOwner.has_value());
    EXPECT_EQ(unknownOwner.error(), owned.error());

    FakeProcess::reset(m_Image);
    FakeProcess::askerDenied = true; // this test process's token: the same account at the same level
    const auto asker = bind(false);
    ASSERT_FALSE(asker.has_value());
    EXPECT_EQ(asker.error(), std::string(UNCONFIRMED) + "the process refuses to be asked)");

    FakeProcess::reset(m_Image);
    FakeProcess::kernelStatus = STATUS_INVALID_HANDLE_VALUE;
    const auto odd = bind(false);
    ASSERT_FALSE(odd.has_value());
    EXPECT_EQ(odd.error(), std::string(UNCONFIRMED) + "the answer was NTSTATUS 0xC0000008)");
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

/// A signed system file, mapped into this process as an image resource: the decoy. Unmapped when it goes.
struct Decoy
{
    std::filesystem::path path = systemFile(L"cmd.exe");
    HMODULE module = LoadLibraryExW(path.c_str(), nullptr, LOAD_LIBRARY_AS_IMAGE_RESOURCE);
    std::uintptr_t base = reinterpret_cast<std::uintptr_t>(module) & ~std::uintptr_t{3}; // the low bits mark a resource mapping
    ULONG size = fileSize(path);

    Decoy() = default;
    Decoy(const Decoy&) = delete;
    Decoy& operator=(const Decoy&) = delete;
    Decoy(Decoy&&) = delete;
    Decoy& operator=(Decoy&&) = delete;
    ~Decoy()
    {
        if (module != nullptr)
        {
            FreeLibrary(module);
        }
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
    }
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

    const Decoy decoy;
    const Windows::UniqueHandle other = openForRead(decoy.path);
    ASSERT_TRUE(other) << GetLastError();
    const Windows::KernelImageAnswer no = Windows::askWhetherImageFile(Windows::systemImageFileFunctions(), self.get(), pid, other.get());
    EXPECT_EQ(no.answer, Windows::ImageFileAnswer::IsntItsImage) << no.why;

    EXPECT_TRUE(Windows::fileOwnedByCurrentUser(own.get())) << "the test's own build output is the user's";
    EXPECT_FALSE(Windows::fileOwnedByCurrentUser(other.get())) << "System32's files are TrustedInstaller's";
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

// #4057's attack on the hint: the PEB names a signed file's image mapping, and the exe was padded to its size. Every
// other check passes (it is an image mapping, under that file's name, of that size); Windows' answer refuses it.
TEST_F(WindowsImageBindingRealTest, ADecoyAtThePebsHintIsRefused)
{
    const Decoy decoy;
    ASSERT_NE(decoy.module, nullptr) << GetLastError();
    StagedSelf::entryNotImage = true;
    StagedSelf::pebHint = decoy.base;
    StagedSelf::pretendSize = decoy.size;
    const Windows::UniqueHandle self = openSelf();
    ASSERT_TRUE(self);
    const auto refused =
        Windows::openProcessImageFile(StagedSelf::functions(), self.get(), static_cast<std::int32_t>(GetCurrentProcessId()), {});
    ASSERT_FALSE(refused.has_value()) << "bound " << WinString::wideToUtf8(Windows::heldFileName(refused->file.get()));
    EXPECT_EQ(refused.error(), NOT_ITS_IMAGE);
}

// #4075's attack at the entry point: a signed file's image where the entry point is (here: the entry point reported
// inside the decoy's mapping), and the exe padded to its size. Its mapping, name, identity and size are all the decoy's;
// Windows' answer refuses it before its memory is compared.
TEST_F(WindowsImageBindingRealTest, ADecoyAtTheEntryPointIsRefused)
{
    const Decoy decoy;
    ASSERT_NE(decoy.module, nullptr) << GetLastError();
    StagedSelf::pretendEntry = reinterpret_cast<void*>(decoy.base + 0x1000); // NOLINT(performance-no-int-to-ptr) - inside the decoy
    StagedSelf::pretendSize = decoy.size;
    const Windows::UniqueHandle self = openSelf();
    ASSERT_TRUE(self);
    const auto pid = static_cast<std::int32_t>(GetCurrentProcessId());
    const auto refused = Windows::openProcessImageFile(StagedSelf::functions(), self.get(), pid, {});
    ASSERT_FALSE(refused.has_value()) << "bound " << WinString::wideToUtf8(Windows::heldFileName(refused->file.get()));
    EXPECT_EQ(refused.error(), NOT_ITS_IMAGE);

    // Without Windows' answer, the mapping, name, identity and size checks all pass, and only the comparison is left:
    // here it refuses the resource mapping, whose load-configuration pointers no loader wrote, but a process can write
    // those into a decoy it maps (#4075 measured the full attack on a suspended child, which bound cmd.exe).
    Windows::ImageFileFunctions unasked = StagedSelf::functions();
    unasked.reOpenFile = nullptr;
    const auto unaskedResult = Windows::openProcessImageFile(unasked, self.get(), pid, {});
    ASSERT_FALSE(unaskedResult.has_value());
    EXPECT_TRUE(unaskedResult.error().starts_with(UNCONFIRMED)) << unaskedResult.error();
}

} // namespace
} // namespace Platform
