#include "WindowsSignatureCheck.h"

// clang-format off
#include <softpub.h> // WINTRUST_ACTION_GENERIC_VERIFY_V2, DRIVER_ACTION_VERIFY
#include <winioctl.h> // FSCTL_READ_FILE_USN_DATA, USN_RECORD_V2/V3
// clang-format on

#pragma comment(lib, "wintrust.lib")
#pragma comment(lib, "crypt32.lib")

#include "Platform/IProcessActions.h"
#include "WinString.h"
#include "WindowsHandles.h"
#include "WindowsImageFile.h"
#include "WindowsImageSignature.h"
#include "WindowsProcessIdentity.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <expected>
#include <format>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Platform::Windows
{

// NOLINTBEGIN(misc-include-cleaner) - Win32 types come from windows.h sub-headers

namespace
{

using WindowsSignature::TrustCheck;

/// WinVerifyTrust's settings for a quiet, offline check: no UI, no revocation, no URL fetched (cached only).
[[nodiscard]] WINTRUST_DATA offlineTrustData()
{
    WINTRUST_DATA data{};
    data.cbStruct = sizeof(data);
    data.dwUIChoice = WTD_UI_NONE;
    data.fdwRevocationChecks = WTD_REVOKE_NONE;
    data.dwStateAction = WTD_STATEACTION_IGNORE;
    data.dwProvFlags = WTD_CACHE_ONLY_URL_RETRIEVAL | WTD_REVOCATION_CHECK_NONE;
    return data;
}

/// The leaf signing certificate's simple name ("Microsoft Windows") from a verified WinVerifyTrust state.
[[nodiscard]] std::string signerName(const TrustApiFunctions& fns, HANDLE state)
{
    CRYPT_PROVIDER_DATA* provider = fns.provDataFromStateData(state);
    if (provider == nullptr)
    {
        return {};
    }
    const CRYPT_PROVIDER_SGNR* signer = fns.provSignerFromChain(provider, 0, FALSE, 0);
    if (signer == nullptr || signer->csCertChain == 0 || signer->pasCertChain == nullptr || signer->pasCertChain->pCert == nullptr)
    {
        return {};
    }
    std::array<wchar_t, 256> name{};
    const DWORD length = fns.certGetNameString(
        signer->pasCertChain->pCert, CERT_NAME_SIMPLE_DISPLAY_TYPE, 0, nullptr, name.data(), static_cast<DWORD>(name.size()));
    if (length <= 1 || length > name.size())
    {
        return {}; // length counts the NUL: 1 is the empty name
    }
    return fns.wideToUtf8(std::wstring_view(name.data(), length - 1));
}

/// Closes a WTD_STATEACTION_VERIFY call's state (WTD_STATEACTION_CLOSE) when it goes out of scope, on every
/// path out, a throw from reading the signer's name included (#3339).
class TrustStateCloser
{
  public:
    TrustStateCloser(const TrustApiFunctions& fns, HWND window, GUID& action, WINTRUST_DATA& data) noexcept
        : m_Fns(&fns), m_Window(window), m_Action(&action), m_Data(&data)
    {}
    TrustStateCloser(const TrustStateCloser&) = delete;
    TrustStateCloser& operator=(const TrustStateCloser&) = delete;
    TrustStateCloser(TrustStateCloser&&) = delete;
    TrustStateCloser& operator=(TrustStateCloser&&) = delete;
    ~TrustStateCloser()
    {
        m_Data->dwStateAction = WTD_STATEACTION_CLOSE;
        (void) m_Fns->winVerifyTrust(m_Window, m_Action, m_Data);
    }

  private:
    const TrustApiFunctions* m_Fns;
    HWND m_Window;
    GUID* m_Action;
    WINTRUST_DATA* m_Data;
};

/// WinVerifyTrust without an interactive user (INVALID_HANDLE_VALUE as the window: no UI at all), and the
/// signer's name when the signature is trusted. The verification state is always closed, even when
/// reading the name throws.
[[nodiscard]] TrustCheck verifyTrust(const TrustApiFunctions& fns, WINTRUST_DATA& data)
{
    GUID action = WINTRUST_ACTION_GENERIC_VERIFY_V2;
    // NOLINTNEXTLINE(performance-no-int-to-ptr) - WinVerifyTrust's documented "no interactive user" window
    auto* const noUser = static_cast<HWND>(INVALID_HANDLE_VALUE);
    data.dwStateAction = WTD_STATEACTION_VERIFY;
    const TrustStateCloser closer(fns, noUser, action, data);
    TrustCheck check{.result = fns.winVerifyTrust(noUser, &action, &data), .signer = {}};
    if (check.result == 0)
    {
        check.signer = signerName(fns, data.hWVTStateData);
    }
    return check;
}

/// The HRESULT for the calling thread's last Win32 error.
[[nodiscard]] std::int32_t lastErrorResult()
{
    return HRESULT_FROM_WIN32(GetLastError());
}

/// A catalog admin context and the catalog found through it, released in that order.
class CatalogAdmin
{
  public:
    explicit CatalogAdmin(const TrustApiFunctions& fns) noexcept : m_Fns(&fns)
    {}
    CatalogAdmin(const CatalogAdmin&) = delete;
    CatalogAdmin& operator=(const CatalogAdmin&) = delete;
    CatalogAdmin(CatalogAdmin&&) = delete;
    CatalogAdmin& operator=(CatalogAdmin&&) = delete;
    ~CatalogAdmin()
    {
        if (m_Catalog != nullptr)
        {
            (void) m_Fns->releaseCatalogContext(m_Handle, m_Catalog, 0);
        }
        if (m_Handle != nullptr)
        {
            (void) m_Fns->releaseContext(m_Handle, 0);
        }
    }

    HCATADMIN* handleSlot() noexcept
    {
        return &m_Handle;
    }
    [[nodiscard]] HCATADMIN handle() const noexcept
    {
        return m_Handle;
    }
    void setCatalog(HCATINFO catalog) noexcept
    {
        m_Catalog = catalog;
    }
    [[nodiscard]] HCATINFO catalog() const noexcept
    {
        return m_Catalog;
    }

  private:
    const TrustApiFunctions* m_Fns;
    HCATADMIN m_Handle = nullptr;
    HCATINFO m_Catalog = nullptr;
};

/// Moves @p file's pointer to its start; false (with the last error set) when it can't.
[[nodiscard]] bool rewind(HANDLE file)
{
    const LARGE_INTEGER start{};
    return SetFilePointerEx(file, start, nullptr, FILE_BEGIN) != FALSE;
}

/// @p file's hash under @p admin's algorithm, from its start; nullopt (with the last error set) when it
/// can't be computed.
[[nodiscard]] std::optional<std::vector<BYTE>> hashFile(const TrustApiFunctions& fns, HCATADMIN admin, HANDLE file)
{
    DWORD hashSize = 0;
    if (!rewind(file) || (fns.calcHashFromFileHandle2(admin, file, &hashSize, nullptr, 0) == FALSE && hashSize == 0))
    {
        return std::nullopt;
    }
    std::vector<BYTE> hash(hashSize);
    if (!rewind(file) || fns.calcHashFromFileHandle2(admin, file, &hashSize, hash.data(), 0) == FALSE)
    {
        return std::nullopt;
    }
    hash.resize(hashSize);
    return hash;
}

/// The Usn field of the USN record FSCTL_READ_FILE_USN_DATA wrote (@p record, the bytes it returned): a
/// version 2 record (NTFS) or a version 3 one (ReFS); 0 when it's neither, too short, or not positive.
[[nodiscard]] std::uint64_t usnOfRecord(std::span<const std::byte> record)
{
    USN_RECORD_COMMON_HEADER header{};
    if (record.size() < sizeof(header))
    {
        return 0;
    }
    std::memcpy(&header, record.data(), sizeof(header));
    std::size_t offset = 0;
    if (header.MajorVersion == 2)
    {
        offset = offsetof(USN_RECORD_V2, Usn);
    }
    else if (header.MajorVersion == 3)
    {
        offset = offsetof(USN_RECORD_V3, Usn);
    }
    else
    {
        return 0;
    }
    USN usn = 0;
    if (record.size() < offset + sizeof(usn))
    {
        return 0;
    }
    std::memcpy(&usn, record.subspan(offset).data(), sizeof(usn));
    return usn > 0 ? static_cast<std::uint64_t>(usn) : 0;
}

/// The USN of @p file's last change journal record, read through the handle the check holds (#3313);
/// 0 when the volume keeps no journal (FAT, most network shares, a journal turned off) or the read fails.
/// FSCTL_READ_FILE_USN_DATA needs no access beyond the open handle, so no elevation.
[[nodiscard]] std::uint64_t readFileUsn(const TrustApiFunctions& fns, HANDLE file)
{
    READ_FILE_USN_DATA request{.MinMajorVersion = 2, .MaxMajorVersion = 3};
    // A record is its fixed part and the file's name (at most MAX_PATH UTF-16 units).
    alignas(USN_RECORD_V3) std::array<std::byte, sizeof(USN_RECORD_V3) + (MAX_PATH * sizeof(WCHAR))> record{};
    DWORD returned = 0;
    if (fns.deviceIoControl(file,
                            FSCTL_READ_FILE_USN_DATA,
                            &request,
                            sizeof(request),
                            record.data(),
                            static_cast<DWORD>(record.size()),
                            &returned,
                            nullptr) == FALSE)
    {
        return 0;
    }
    return usnOfRecord(std::span<const std::byte>(record).first(std::min<std::size_t>(returned, record.size())));
}

} // namespace

std::optional<WindowsSignature::FileStamp> readFileStamp(const TrustApiFunctions& fns, HANDLE file)
{
    FILE_BASIC_INFO basic{};
    FILE_STANDARD_INFO standard{};
    if (fns.getFileInformationByHandleEx(file, FileBasicInfo, &basic, sizeof(basic)) == FALSE ||
        fns.getFileInformationByHandleEx(file, FileStandardInfo, &standard, sizeof(standard)) == FALSE)
    {
        return std::nullopt;
    }
    std::optional<WindowsSignature::FileId> fileId;
    FILE_ID_INFO id{};
    if (fns.getFileInformationByHandleEx(file, FileIdInfo, &id, sizeof(id)) != FALSE)
    {
        fileId = WindowsSignature::makeFileId(id.VolumeSerialNumber,
                                              std::span<const std::uint8_t, WindowsSignature::FileId::SIZE>(id.FileId.Identifier));
    }
    return WindowsSignature::FileStamp{
        .fileId = fileId,
        .changeTime = static_cast<std::uint64_t>(basic.ChangeTime.QuadPart),
        .size = static_cast<std::uint64_t>(standard.EndOfFile.QuadPart),
        .usn = readFileUsn(fns, file),
    };
}

namespace
{

/// @p file, which stays open until the last owner goes.
[[nodiscard]] WindowsSignature::HeldFile heldFile(UniqueHandle file) noexcept
{
    return {file.release(), [](void* held) { UniqueHandle{held}.reset(); }};
}

} // namespace

std::optional<WindowsSignature::OpenedImage> openImage(const TrustApiFunctions& fns, const std::wstring& path)
{
    // Shared for read only: no writer, rename or delete while it's held, and none already open.
    UniqueHandle file(CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
    if (!file)
    {
        return std::nullopt;
    }
    const std::optional<WindowsSignature::FileStamp> stamp = readFileStamp(fns, file.get());
    if (!stamp.has_value())
    {
        return std::nullopt;
    }
    return WindowsSignature::OpenedImage{.file = heldFile(std::move(file)), .stamp = *stamp};
}

TrustCheck verifyEmbeddedSignature(const TrustApiFunctions& fns, const std::wstring& path, HANDLE file)
{
    if (!rewind(file))
    {
        return TrustCheck{.result = lastErrorResult(), .signer = {}};
    }
    WINTRUST_FILE_INFO info{};
    info.cbStruct = sizeof(info);
    info.pcwszFilePath = path.c_str();
    info.hFile = file; // read through the check's handle, not by opening the path again
    WINTRUST_DATA data = offlineTrustData();
    data.dwUnionChoice = WTD_CHOICE_FILE;
    data.pFile = &info; // NOLINT(cppcoreguidelines-pro-type-union-access) - the member dwUnionChoice selects
    return verifyTrust(fns, data);
}

std::optional<TrustCheck> verifyCatalogSignature(const TrustApiFunctions& fns, const std::wstring& path, HANDLE file)
{
    const GUID subsystem = DRIVER_ACTION_VERIFY; // the system catalog database, where Windows' own catalogs are
    for (const wchar_t* algorithm : {BCRYPT_SHA256_ALGORITHM, BCRYPT_SHA1_ALGORITHM})
    {
        CatalogAdmin catalogAdmin(fns);
        if (fns.acquireContext2(catalogAdmin.handleSlot(), &subsystem, algorithm, nullptr, 0) == FALSE)
        {
            return TrustCheck{.result = lastErrorResult(), .signer = {}};
        }
        std::optional<std::vector<BYTE>> hash = hashFile(fns, catalogAdmin.handle(), file);
        if (!hash.has_value())
        {
            return TrustCheck{.result = lastErrorResult(), .signer = {}};
        }
        const auto hashSize = static_cast<DWORD>(hash->size());
        catalogAdmin.setCatalog(fns.enumCatalogFromHash(catalogAdmin.handle(), hash->data(), hashSize, 0, nullptr));
        if (catalogAdmin.catalog() == nullptr)
        {
            continue; // not in a catalog under this algorithm's hash
        }
        CATALOG_INFO info{};
        info.cbStruct = sizeof(info);
        if (fns.catalogInfoFromContext(catalogAdmin.catalog(), &info, 0) == FALSE)
        {
            return TrustCheck{.result = lastErrorResult(), .signer = {}};
        }
        // The catalog names its members by their hash, in upper-case hex.
        const std::wstring memberTag = WinString::utf8ToWide(WindowsSignature::catalogMemberTag(std::span<const std::uint8_t>(*hash)));
        WINTRUST_CATALOG_INFO member{};
        member.cbStruct = sizeof(member);
        member.pcwszCatalogFilePath = info.wszCatalogFile;
        member.pcwszMemberTag = memberTag.c_str();
        member.pcwszMemberFilePath = path.c_str();
        member.hMemberFile = file;
        member.pbCalculatedFileHash = hash->data();
        member.cbCalculatedFileHash = hashSize;
        member.hCatAdmin = catalogAdmin.handle();
        WINTRUST_DATA data = offlineTrustData();
        data.dwUnionChoice = WTD_CHOICE_CATALOG;
        data.pCatalog = &member; // NOLINT(cppcoreguidelines-pro-type-union-access) - the member dwUnionChoice selects
        return verifyTrust(fns, data);
    }
    return std::nullopt;
}

std::string signatureErrorMessage(std::uint32_t code)
{
    const auto format = [code](DWORD source, HMODULE module)
    {
        std::array<wchar_t, 512> text{};
        const DWORD length =
            FormatMessageW(source | FORMAT_MESSAGE_IGNORE_INSERTS, module, code, 0, text.data(), static_cast<DWORD>(text.size()), nullptr);
        return length == 0 ? std::string{} : WinString::wideToUtf8(std::wstring_view(text.data(), length));
    };
    std::string text = format(FORMAT_MESSAGE_FROM_SYSTEM, nullptr);
    if (text.empty())
    {
        if (const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll"); ntdll != nullptr)
        {
            text = format(FORMAT_MESSAGE_FROM_HMODULE, ntdll);
        }
    }
    return text;
}

namespace
{

/// Why openProcessVerified() refused a process whose image a signature check wanted (#4021), in words.
[[nodiscard]] std::string identityRefusal(const IdentityFailure& failure)
{
    switch (failure.kind)
    {
    case IdentityFailureKind::InvalidPid:
        return "Its process ID isn't valid";
    case IdentityFailureKind::IdentityUnknown:
        return "Its start time isn't known, so it can't be told from a process that reused its ID";
    case IdentityFailureKind::AccessDenied:
        return "Its process can't be opened: access is denied";
    case IdentityFailureKind::ProcessGone:
    case IdentityFailureKind::Exited:
        return "The process has exited";
    case IdentityFailureKind::Mismatch:
        return "The process has exited, and another process now has its ID";
    case IdentityFailureKind::TimesFailed:
    case IdentityFailureKind::OpenFailed:
        break;
    }
    return std::format("Its process can't be opened: {}", signatureErrorMessage(failure.win32Error));
}

} // namespace

namespace
{

/// The image files' bytes the comparisons on this thread read (#5241): the signature worker's, kept while it works
/// through its queue and dropped when the queue empties (releaseImageReadsForCheck()).
thread_local std::optional<ImageFileCache> t_ImageReads; // NOLINT(cppcoreguidelines-avoid-non-const-global-variables) - per thread

/// The calling thread's cache, made on first use.
[[nodiscard]] ImageFileCache& threadImageReads()
{
    if (!t_ImageReads.has_value())
    {
        t_ImageReads.emplace([](HANDLE file) { return readFileStamp(TrustApiFunctions{}, file); });
    }
    return *t_ImageReads;
}

} // namespace

void releaseImageReadsForCheck() noexcept
{
    t_ImageReads.reset();
}

/// The file the image of @p process was mapped from, bound and held for its signature check (#4021).
std::expected<WindowsSignature::BoundImage, WindowsSignature::BindFailure>
openProcessImageForCheck(const WindowsSignature::ImageProcess& process)
{
    using WindowsSignature::BindFailure;
    const ProcessTarget target{.pid = process.pid, .startTimeTicks = process.startTimeTicks};
    std::expected<InjectableHandle, IdentityFailure> opened =
        openProcessVerified(ProcessIdentityFunctions{}, target, PROCESS_QUERY_LIMITED_INFORMATION);
    if (!opened.has_value())
    {
        return std::unexpected(BindFailure{.why = identityRefusal(opened.error()), .protectedProcess = false});
    }
    // Only an image at its entry point, or one Windows confirms as the process's image file, binds (WindowsImageFile.h):
    // one found by the name it started with could be any file mapped under it.
    const ImageFileFunctions fns = systemImageFileFunctions();
    std::expected<HeldImageFile, std::string> file = openProcessImageFile(fns, opened->get(), process.pid, {}, &threadImageReads());
    if (!file.has_value())
    {
        // A protected process's memory map isn't shown to TaskSmack, so it never binds; code integrity required a
        // protected signer to start it, so it is checked by its path instead (a failed query reads as not protected,
        // so such a process stays unconfirmed). Look up on VirusTotal never does this: it refuses a protected process.
        return std::unexpected(BindFailure{.why = std::move(file.error()), .protectedProcess = isProtectedProcess(fns, opened->get())});
    }
    const std::optional<WindowsSignature::FileStamp> stamp = readFileStamp(TrustApiFunctions{}, file->file.get());
    if (!stamp.has_value())
    {
        return std::unexpected(BindFailure{.why = "Its executable's stamp can't be read", .protectedProcess = false});
    }
    const std::wstring name = heldFileName(file->file.get());
    if (name.empty())
    {
        return std::unexpected(BindFailure{.why = "Its executable's name can't be read", .protectedProcess = false});
    }
    return WindowsSignature::BoundImage{
        .image = {.file = heldFile(std::move(file->file)), .stamp = *stamp},
        .path = WinString::wideToUtf8(name),
        .notCompared = std::move(file->notCompared),
        .locationConfirmed = file->locationConfirmed,
    };
}

/// Whether @p process has exited, for the signature worker to drop it unchecked (#4059).
bool processExitedForCheck(const WindowsSignature::ImageProcess& process)
{
    const ProcessTarget target{.pid = process.pid, .startTimeTicks = process.startTimeTicks};
    const std::expected<InjectableHandle, IdentityFailure> opened =
        openProcessVerified(ProcessIdentityFunctions{}, target, PROCESS_QUERY_LIMITED_INFORMATION);
    if (opened.has_value())
    {
        return false;
    }
    switch (opened.error().kind)
    {
    case IdentityFailureKind::ProcessGone:
    case IdentityFailureKind::Mismatch:
    case IdentityFailureKind::Exited:
        return true;
    case IdentityFailureKind::InvalidPid:
    case IdentityFailureKind::IdentityUnknown:
    case IdentityFailureKind::AccessDenied:
    case IdentityFailureKind::OpenFailed:
    case IdentityFailureKind::TimesFailed:
        break;
    }
    return false; // can't tell: the check runs, and its binding says why it can't be made
}

WindowsSignature::SignatureFunctions systemSignatureFunctions() noexcept
{
    return {
        .errorMessage = &signatureErrorMessage,
        .openImage = [](const std::string& path) { return openImage(TrustApiFunctions{}, WinString::utf8ToWide(path)); },
        .verifyEmbeddedSignature = [](const std::string& path, void* file)
        { return verifyEmbeddedSignature(TrustApiFunctions{}, WinString::utf8ToWide(path), file); },
        .verifyCatalogSignature = [](const std::string& path, void* file)
        { return verifyCatalogSignature(TrustApiFunctions{}, WinString::utf8ToWide(path), file); },
    };
}

// NOLINTEND(misc-include-cleaner)

} // namespace Platform::Windows
