/// @file test_CiRealSystemImageMatch.cpp
/// @brief #4022 on a CI runner: Process Herpaderping is refused, and no real image is refused as changed.
///
/// openProcessImageFile() compares a process's image in memory with its file (Platform/PeImageMatch.h). Here, on the
/// runner's real processes: a process made the Herpaderping way (an image section from a file, then the file
/// overwritten through the handle it was made from) is refused as changed; and no process the runner can open is
/// refused as changed when nothing was done to it, which would be a false refusal in the Signature column.

#include "Core/Utf8Path.h"
#include "Platform/Windows/WindowsHandles.h"
#include "Platform/Windows/WindowsHeldFileVersion.h"
#include "Platform/Windows/WindowsImageFile.h"
#include "Platform/Windows/WindowsNtQuery.h"
#include "Platform/Windows/WindowsSignatureCheck.h"
#include "Support/CiRealSystem.h"
#include "Support/ImageMatchReport.h"

#include <gtest/gtest.h>

// clang-format off
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <psapi.h> // EnumProcesses
// clang-format on

#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <format>
#include <iostream>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace
{

using Platform::Windows::openProcessImageFile;
using Platform::Windows::systemImageFileFunctions;
using Platform::Windows::UniqueHandle;

constexpr std::string_view CHANGED = "image in memory doesn't match its executable";
/// Windows' answer that the file isn't the process's image file (#4075): never true of an untouched process.
constexpr std::string_view NOT_ITS_IMAGE = "isn't the file Windows started the process from";

class CiRealSystemImageMatchTest : public ::TestSupport::CiRealSystemTest
{};

/// The matched programs the log lists before it says "and N more": the refused ones are never cut (#5314).
constexpr std::size_t MATCHED_LOGGED = 40;

/// What can be told about @p path's program, by read-only calls: its file version and its signer (the embedded
/// signature's, else the catalog's). Each stays empty when it can't be read. For the log of a refusal only.
void describeProgram(const std::filesystem::path& path, TestSupport::RefusedProcess& into)
{
    const UniqueHandle file(
        CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
    if (!file)
    {
        return;
    }
    if (const auto version = Platform::Windows::heldFileVersion(file.get()); version.has_value())
    {
        into.version = std::format("{}.{}.{}.{}",
                                   version->mostSignificant >> 16U,
                                   version->mostSignificant & 0xFFFFU,
                                   version->leastSignificant >> 16U,
                                   version->leastSignificant & 0xFFFFU);
    }
    const Platform::Windows::TrustApiFunctions trust;
    auto signed_ = Platform::Windows::verifyEmbeddedSignature(trust, path.wstring(), file.get());
    if (signed_.result != 0 || signed_.signer.empty())
    {
        if (const auto catalog = Platform::Windows::verifyCatalogSignature(trust, path.wstring(), file.get());
            catalog.has_value() && catalog->result == 0)
        {
            signed_ = *catalog;
        }
    }
    into.signer = signed_.result == 0 ? signed_.signer : std::string();
}

using NtCreateSectionFn = LONG(NTAPI*)(PHANDLE, ACCESS_MASK, void*, PLARGE_INTEGER, ULONG, ULONG, HANDLE);
using NtCreateProcessExFn = LONG(NTAPI*)(PHANDLE, ACCESS_MASK, void*, HANDLE, ULONG, HANDLE, HANDLE, HANDLE, ULONG);

/// The processes made here, ended however the test leaves, and the scratch folder removed.
struct Scratch
{
    std::filesystem::path folder;
    HANDLE process = nullptr;

    Scratch() = default;
    Scratch(const Scratch&) = delete;
    Scratch& operator=(const Scratch&) = delete;
    Scratch(Scratch&&) = delete;
    Scratch& operator=(Scratch&&) = delete;
    ~Scratch()
    {
        if (process != nullptr)
        {
            TerminateProcess(process, 1);
            CloseHandle(process);
        }
        // remove_all() can still throw std::bad_alloc; a destructor mustn't.
        try
        {
            std::error_code ignored;
            std::filesystem::remove_all(folder, ignored);
        }
        catch (...) // NOLINT(bugprone-empty-catch) - cleanup only: a folder left in %TEMP% is harmless
        {}
    }
};

} // namespace

// Herpaderping itself: the section is made from a file opened for writing, the process from the section, and then the
// file's code is overwritten through the same handle. The process has no thread, so nothing of it runs.
TEST_F(CiRealSystemImageMatchTest, AnImageWhoseFileWasOverwrittenAfterwardsIsRefused)
{
    const auto ntCreateSection = Platform::Windows::ntdllProc<NtCreateSectionFn>("NtCreateSection");
    const auto ntCreateProcessEx = Platform::Windows::ntdllProc<NtCreateProcessExFn>("NtCreateProcessEx");
    ASSERT_NE(ntCreateSection, nullptr);
    ASSERT_NE(ntCreateProcessEx, nullptr);

    Scratch scratch;
    scratch.folder = std::filesystem::temp_directory_path() / std::format(L"tasksmack-4022-{}", GetCurrentProcessId());
    std::filesystem::create_directories(scratch.folder);
    std::array<wchar_t, MAX_PATH> system{};
    ASSERT_GT(GetSystemDirectoryW(system.data(), static_cast<UINT>(system.size())), 0U);
    const std::filesystem::path image = scratch.folder / L"herpaderped.exe";
    ASSERT_TRUE(std::filesystem::copy_file(std::filesystem::path(system.data()) / L"notepad.exe", image));

    {
        const UniqueHandle file(CreateFileW(image.c_str(),
                                            GENERIC_READ | GENERIC_WRITE,
                                            FILE_SHARE_READ | FILE_SHARE_WRITE,
                                            nullptr,
                                            OPEN_EXISTING,
                                            FILE_ATTRIBUTE_NORMAL,
                                            nullptr));
        ASSERT_TRUE(file) << GetLastError();
        HANDLE section = nullptr;
        constexpr ULONG SEC_IMAGE_ATTRIBUTE = 0x1000000;
        LONG status = ntCreateSection(&section, SECTION_ALL_ACCESS, nullptr, nullptr, PAGE_READONLY, SEC_IMAGE_ATTRIBUTE, file.get());
        ASSERT_GE(status, 0) << std::format("NtCreateSection: 0x{:08X}", static_cast<ULONG>(status));
        const UniqueHandle sectionHandle(section);
        status = ntCreateProcessEx(&scratch.process, PROCESS_ALL_ACCESS, nullptr, GetCurrentProcess(), 0, section, nullptr, nullptr, 0);
        ASSERT_GE(status, 0) << std::format("NtCreateProcessEx: 0x{:08X}", static_cast<ULONG>(status));

        // The code, overwritten in place: same file, same name, same size, other bytes. The headers (the first page)
        // are left, so only the code comparison can catch it.
        LARGE_INTEGER size{};
        ASSERT_NE(GetFileSizeEx(file.get(), &size), 0);
        std::vector<char> junk(static_cast<std::size_t>(size.QuadPart) - 0x1000, '\xCC');
        LARGE_INTEGER at{};
        at.QuadPart = 0x1000;
        ASSERT_NE(SetFilePointerEx(file.get(), at, nullptr, FILE_BEGIN), 0);
        DWORD written = 0;
        ASSERT_NE(WriteFile(file.get(), junk.data(), static_cast<DWORD>(junk.size()), &written, nullptr), 0) << GetLastError();
        ASSERT_EQ(written, junk.size());
    }

    const auto opened =
        openProcessImageFile(systemImageFileFunctions(), scratch.process, static_cast<std::int32_t>(GetProcessId(scratch.process)), {});
    ASSERT_FALSE(opened.has_value()) << "the overwritten file was accepted as the image it runs";
    EXPECT_NE(opened.error().find(CHANGED), std::string::npos) << opened.error();
}

// ARM64 requires ASLR, so no image can be linked at a base Windows must move it from: the relocated stub and its test
// are x64 only (tests/CMakeLists.txt). Left out, not skipped, so the ARM64 job's skip allowlist needn't name it.
#if !defined(_M_ARM64) && !defined(__aarch64__)
#ifndef TASKSMACK_CI_STUB_RELOCATED_PATH
#error "TASKSMACK_CI_STUB_RELOCATED_PATH must name TaskSmackCiStubRelocated.exe (tests/CMakeLists.txt)"
#endif

// #4075: an image Windows relocated, so it isn't at its entry point (as a .NET Framework executable's isn't), is bound
// by Windows' answer that its file is the process's image file, and compared with it where the loader mapped it.
TEST_F(CiRealSystemImageMatchTest, ARelocatedImageIsBoundByWindowsAnswer)
{
    const std::filesystem::path stub = std::filesystem::path(TASKSMACK_CI_STUB_RELOCATED_PATH).make_preferred();
    Scratch scratch;
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION started{};
    std::wstring command = std::format(L"\"{}\" 60000", stub.wstring());
    ASSERT_NE(CreateProcessW(stub.c_str(), command.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &startup, &started), 0)
        << GetLastError();
    scratch.process = started.hProcess;
    CloseHandle(started.hThread);

    // It isn't at its entry point: the section's entry point (at the taken preferred base) is in no image mapping.
    const UniqueHandle process(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, started.dwProcessId));
    ASSERT_TRUE(process);
    struct
    {
        void* transferAddress = nullptr;
        std::array<std::byte, 56> rest{};
    } image;
    ASSERT_GE(Platform::Windows::ntQueryInformationProcess()(process.get(), 37, &image, sizeof(image), nullptr), 0);
    MEMORY_BASIC_INFORMATION region{};
    ASSERT_NE(VirtualQueryEx(process.get(), image.transferAddress, &region, sizeof(region)), 0U);
    ASSERT_NE(region.Type, static_cast<DWORD>(MEM_IMAGE)) << "Windows mapped the stub at its preferred base after all";

    // Bound once the loader has finished with it (its relocations and load configuration written), within seconds.
    std::expected<Platform::Windows::HeldImageFile, std::string> bound = std::unexpected(std::string("not tried"));
    for (int attempt = 0; attempt < 50 && !bound.has_value(); ++attempt)
    {
        bound = openProcessImageFile(systemImageFileFunctions(), process.get(), static_cast<std::int32_t>(started.dwProcessId), {});
        if (!bound.has_value())
        {
            Sleep(200);
        }
    }
    ASSERT_TRUE(bound.has_value()) << bound.error();
    EXPECT_TRUE(bound->notCompared.empty()) << bound->notCompared;
    const UniqueHandle file(
        CreateFileW(stub.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr));
    ASSERT_TRUE(file);
    EXPECT_EQ(Platform::Windows::fileIdentity(bound->file.get()), Platform::Windows::fileIdentity(file.get()));
}
#endif

#if defined(_M_ARM64) || defined(__aarch64__)
// #5042: cmd.exe on ARM64 is an ARM64X image, so as an emulated x64 process it has another machine, entry point and load
// configuration in memory than its file. It must not read as changed, whichever way it runs.
TEST_F(CiRealSystemImageMatchTest, AnArm64xProgramMatchesItsFileNativeAndEmulated)
{
    std::array<wchar_t, MAX_PATH> system{};
    ASSERT_GT(GetSystemDirectoryW(system.data(), static_cast<UINT>(system.size())), 0U);
    // PROC_THREAD_ATTRIBUTE_MACHINE_TYPE, which the SDK declares only for a newer _WIN32_WINNT than the project's.
    constexpr DWORD_PTR MACHINE_TYPE_ATTRIBUTE = 0x00020019;
    const std::filesystem::path program = std::filesystem::path(system.data()) / L"cmd.exe";
    for (const WORD machine : {static_cast<WORD>(IMAGE_FILE_MACHINE_ARM64), static_cast<WORD>(IMAGE_FILE_MACHINE_AMD64)})
    {
        SCOPED_TRACE(std::format("machine 0x{:X}", machine));
        SIZE_T size = 0;
        InitializeProcThreadAttributeList(nullptr, 1, 0, &size);
        std::vector<std::byte> storage(size);
        auto* const attributes = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(storage.data());
        ASSERT_NE(InitializeProcThreadAttributeList(attributes, 1, 0, &size), 0) << GetLastError();
        WORD requested = machine;
        const BOOL set = UpdateProcThreadAttribute(attributes, 0, MACHINE_TYPE_ATTRIBUTE, &requested, sizeof(requested), nullptr, nullptr);
        STARTUPINFOEXW startup{};
        startup.StartupInfo.cb = sizeof(startup);
        startup.lpAttributeList = attributes;
        PROCESS_INFORMATION started{};
        std::wstring command = std::format(L"\"{}\" /d /k", program.wstring());
        const BOOL created = set != 0 ? CreateProcessW(program.c_str(),
                                                       command.data(),
                                                       nullptr,
                                                       nullptr,
                                                       FALSE,
                                                       EXTENDED_STARTUPINFO_PRESENT | CREATE_NO_WINDOW,
                                                       nullptr,
                                                       nullptr,
                                                       &startup.StartupInfo,
                                                       &started)
                                      : FALSE;
        const DWORD error = GetLastError();
        DeleteProcThreadAttributeList(attributes);
        ASSERT_NE(created, 0) << error;
        Scratch scratch;
        scratch.process = started.hProcess;
        CloseHandle(started.hThread);

        const UniqueHandle process(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, started.dwProcessId));
        ASSERT_TRUE(process);
        // Once the loader has finished with it, within seconds.
        std::expected<Platform::Windows::HeldImageFile, std::string> bound = std::unexpected(std::string("not tried"));
        for (int attempt = 0; attempt < 50 && !bound.has_value(); ++attempt)
        {
            Sleep(200);
            bound = openProcessImageFile(systemImageFileFunctions(), process.get(), static_cast<std::int32_t>(started.dwProcessId), {});
        }
        ASSERT_TRUE(bound.has_value()) << bound.error();
        EXPECT_TRUE(bound->notCompared.empty()) << bound->notCompared;
    }
}
#endif

// No false refusal: every process the runner can open is its file's image, so none may read as changed. The ones that
// can't be compared at all are listed, so a kind that can't be is seen.
TEST_F(CiRealSystemImageMatchTest, NoRunningProcessIsRefusedAsChanged)
{
    std::vector<DWORD> pids(4096);
    DWORD bytes = 0;
    ASSERT_NE(EnumProcesses(pids.data(), static_cast<DWORD>(pids.size() * sizeof(DWORD)), &bytes), 0);
    pids.resize(bytes / sizeof(DWORD));
    int matched = 0;
    int notCompared = 0;
    int unconfirmedCount = 0;
    std::string unconfirmed;
    std::vector<TestSupport::RefusedProcess> refused;
    std::map<std::string, int> matchedPrograms; // by file name, so the log shows that a program was compared, not just absent
    // The path the log names a process by (#4927); none when Windows won't say, so nothing is opened by a made-up name.
    const auto imagePathOf = [](HANDLE process) -> std::optional<std::filesystem::path>
    {
        std::array<wchar_t, 1024> path{};
        auto length = static_cast<DWORD>(path.size());
        if (QueryFullProcessImageNameW(process, 0, path.data(), &length) == 0)
        {
            return std::nullopt;
        }
        return std::filesystem::path(std::wstring_view(path.data(), length));
    };
    const auto pathOf = [&imagePathOf](HANDLE process)
    {
        return imagePathOf(process).value_or(std::filesystem::path("(path unreadable)"));
    };
    for (const DWORD pid : pids)
    {
        // The access the Signature column and Look up on VirusTotal open with: the comparison opens its own reader.
        const UniqueHandle process(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid));
        if (!process)
        {
            continue;
        }
        const auto opened = openProcessImageFile(systemImageFileFunctions(), process.get(), static_cast<std::int32_t>(pid), {});
        if (opened.has_value())
        {
            if (opened->notCompared.empty())
            {
                ++matched;
                ++matchedPrograms[Core::pathToUtf8(pathOf(process.get()).filename())];
            }
            else
            {
                ++notCompared;
            }
            continue;
        }
        if (opened.error().contains(CHANGED) || opened.error().contains(NOT_ITS_IMAGE))
        {
            // Named by its path, version and signer (#5314), so a one-off refusal on a runner can be diagnosed.
            // No allow-list: no program is known to need one. If one turns out to patch itself, skip it here by its
            // image path AND signer (never the file name alone), with a comment saying why that program does.
            // The version and signer are the file's now at that path: the refusal holds no handle to the one the
            // process runs, and the report says whose they are (formatRefusal()).
            const std::optional<std::filesystem::path> path = imagePathOf(process.get());
            TestSupport::RefusedProcess one{
                .pid = pid,
                .path = path.has_value() ? Core::pathToUtf8(*path) : std::string("(path unreadable)"),
                .version = {},
                .signer = {},
                .error = opened.error(),
            };
            if (path.has_value())
            {
                describeProgram(*path, one);
            }
            refused.push_back(std::move(one));
            continue;
        }
        if (opened.error().contains("couldn't be confirmed"))
        {
            // Its path, so the log says which program it is (#4927): a kind of image that can't be confirmed is seen.
            unconfirmed += std::format("\n  PID {} ({}): {}", pid, Core::pathToUtf8(pathOf(process.get())), opened.error());
            ++unconfirmedCount;
        }
    }
    // The refused first and in full, then the counts, then the matched list (trimmed): printed before any check, so a
    // failure's log always has it.
    const std::string report =
        TestSupport::formatImageMatchReport(refused, matched, notCompared, unconfirmed, matchedPrograms, MATCHED_LOGGED);
    std::cout << report << '\n';
    EXPECT_TRUE(refused.empty()) << report;
    EXPECT_GE(matched, 10) << "too few processes were compared to mean anything";
    // A comparison that refuses ordinary programs isn't one: most of what the runner can read must compare and match.
    EXPECT_LT(unconfirmedCount, matched) << "more processes couldn't be confirmed than matched:" << unconfirmed;
}
