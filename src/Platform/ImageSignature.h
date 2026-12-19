#pragma once

// An executable image's Authenticode signature (#1661, #3070): what WinVerifyTrust says of a driver's
// image (the Drivers section) and of a process's (the Processes table's Signature column and Process
// Details' Signature row). Checked offline: no revocation check, no URL fetched beyond the cache, so a
// revoked certificate still reads as trusted. Pure, so the wording and the order are tested on every
// platform; Linux never fills it (ProcessCapabilities::hasSignature is false there).

#include "Platform/AsciiCase.h"

#include <compare>
#include <cstdint>
#include <format>
#include <memory>
#include <string>
#include <string_view>
#include <utility>

namespace Platform
{

/// How an image is signed, from WinVerifyTrust: embedded in the file, or its hash in a signed catalog.
enum class ImageSignature : std::uint8_t
{
    NotChecked, ///< Not read (yet): Linux, no image path, or the check is still to come
    Embedded,   ///< A trusted signature in the file itself
    Catalog,    ///< A trusted catalog holds the file's hash (most of Windows' own files)
    Unsigned,   ///< No signature, embedded or in a catalog
    Untrusted,  ///< Signed, but the signature doesn't verify (bad digest, distrusted, expired...)
    Unknown,    ///< The check itself failed (the file couldn't be opened, say); the note says why
};

/// What checking an image's signature found.
struct SignatureCheck
{
    ImageSignature signature = ImageSignature::NotChecked;
    std::string note;   ///< Untrusted or Unknown: the failing result's text; otherwise what wasn't done beside it (#4022)
    std::string signer; ///< Embedded or Catalog: the signing certificate's name ("Microsoft Windows")
    /// False when the file checked was bound to the process at a name whose file or a folder isn't known to be
    /// Windows' own (#5239): an administrator owns it, or a folder TaskSmack can't open has an owner it couldn't read
    /// (WindowsApps counts as Windows' for a Store app under its own package's folder there, #5290). TaskSmack's
    /// account couldn't change it, but an elevated process of its user could have put the file there. Shown as
    /// "location not confirmed" (SIGNATURE_LOCATION_SUFFIX). True on Linux, which never fills a check.
    bool locationConfirmed = true;

    friend bool operator==(const SignatureCheck&, const SignatureCheck&) = default;
};

/// A SignatureCheck that the copies of a process's counters and snapshots share (#3244). ProcessModel
/// hands its snapshots out by value, and a SignatureCheck's two strings made every copy dearer -- a signer
/// longer than a string's inline buffer, as most are, allocating. Copying this copies a pointer, and one
/// not checked yet (every process on Linux) holds none. Reads as the SignatureCheck it holds, via get().
class SharedSignatureCheck
{
  public:
    SharedSignatureCheck() = default;
    // Implicit on purpose: `counters.signature = check;` reads as for the SignatureCheck it replaces.
    SharedSignatureCheck(SignatureCheck check) // NOLINT(cppcoreguidelines-explicit-constructor,misc-explicit-constructor)
        : m_Check(check == SignatureCheck{} ? nullptr : std::make_shared<const SignatureCheck>(std::move(check)))
    {}

    /// The check, or a NotChecked one when none was made.
    [[nodiscard]] const SignatureCheck& get() const noexcept
    {
        static const SignatureCheck NOT_CHECKED;
        return m_Check == nullptr ? NOT_CHECKED : *m_Check;
    }

    friend bool operator==(const SharedSignatureCheck& a, const SharedSignatureCheck& b)
    {
        return a.get() == b.get();
    }

  private:
    std::shared_ptr<const SignatureCheck> m_Check; // null: not checked
};

/// What a signature not checked yet says (the Signature cell's dash, Process Details' row): the check runs in
/// the background, one file at a time. One Windows won't name the executable of is Unknown instead, with
/// SIGNATURE_PATH_REFUSED_NOTE (#5169), so this never promises a check that won't come.
inline constexpr const char* SIGNATURE_NOT_CHECKED_NOTE = "Not checked yet: signatures are checked in the background, one file at a time.";

/// The note of an Unknown check for a process whose executable Windows won't name to TaskSmack (#5169): most
/// services, which run as other accounts, when TaskSmack isn't elevated; and a system process with no executable
/// file at all (System Idle Process, System, Registry), however TaskSmack runs. Follows "The signature couldn't
/// be checked: " (signatureTooltip()).
inline constexpr const char* SIGNATURE_PATH_REFUSED_NOTE =
    "Windows doesn't show TaskSmack this process's executable, so there is no file to check. Another account's "
    "process, such as a service, is shown only to an administrator; a system process such as System or Registry "
    "has no executable file";

/// What follows a check's text when its location isn't confirmed (SignatureCheck::locationConfirmed, #5239): the
/// Signature cell's and Process Details' row's.
inline constexpr std::string_view SIGNATURE_LOCATION_SUFFIX = " (location not confirmed)";

/// The tooltip's line for a check whose location isn't confirmed (#5239), after the check's own text.
inline constexpr std::string_view SIGNATURE_LOCATION_NOTE =
    "Location not confirmed: its file or a folder above it isn't known to be Windows' own, so an administrator's "
    "program could have put this file where the process was started from.";

/// SIGNATURE_LOCATION_SUFFIX when @p check's location isn't confirmed, else nothing. A view of a constant: allocates
/// nothing.
[[nodiscard]] constexpr std::string_view signatureLocationSuffix(const SignatureCheck& check) noexcept
{
    return check.locationConfirmed ? std::string_view{} : SIGNATURE_LOCATION_SUFFIX;
}

/// Whether @p signature is a trusted one, embedded or through a catalog.
[[nodiscard]] constexpr bool isVerifiedSignature(ImageSignature signature) noexcept
{
    return signature == ImageSignature::Embedded || signature == ImageSignature::Catalog;
}

/// The Signature column's text (#3070): the signer of a verified image ("Signed" when its certificate
/// names no one), "Unsigned", "Invalid", or "Not checked" when the check failed. Empty while not
/// checked yet: the cell shows the unavailable dash. The UI puts a check mark before a verified signer.
/// A view of @p check's signer or of a fixed label, valid while @p check is, so it allocates nothing: the
/// UI words the signature where it draws it, rather than each snapshot carrying the text for every copy
/// of the published snapshots to copy (#3244).
[[nodiscard]] inline std::string_view signatureLabel(const SignatureCheck& check) noexcept
{
    switch (check.signature)
    {
    case ImageSignature::Embedded:
    case ImageSignature::Catalog:
        return check.signer.empty() ? std::string_view("Signed") : std::string_view(check.signer);
    case ImageSignature::Unsigned:
        return "Unsigned";
    case ImageSignature::Untrusted:
        return "Invalid";
    case ImageSignature::Unknown:
        return "Not checked";
    case ImageSignature::NotChecked:
        break;
    }
    return {};
}

/// A verified or unsigned check's note on its own line ("\n<note>."), or nothing: a note there says what wasn't done
/// beside the check, such as its image in memory not being compared with the file (#4022).
[[nodiscard]] inline std::string withNote(const SignatureCheck& check)
{
    return check.note.empty() ? std::string{} : std::format("\n{}.", check.note);
}

/// signatureTooltip() without the location's line.
[[nodiscard]] inline std::string signatureVerdictTooltip(const SignatureCheck& check)
{
    constexpr std::string_view OFFLINE = "Checked offline: certificate revocation isn't checked.";
    const std::string signer = check.signer.empty() ? std::string("an unnamed signer") : check.signer;
    switch (check.signature)
    {
    case ImageSignature::Embedded:
        return std::format("Verified: the file carries an Authenticode signature by {}.\n{}{}", signer, OFFLINE, withNote(check));
    case ImageSignature::Catalog:
        return std::format("Verified: the file's hash is in a Windows catalog signed by {}.\n{}{}", signer, OFFLINE, withNote(check));
    case ImageSignature::Unsigned:
        return std::format("Not signed: the file carries no signature, and no Windows catalog holds its hash.{}", withNote(check));
    case ImageSignature::Untrusted:
        return check.note.empty() ? std::string("Invalid or untrusted signature.")
                                  : std::format("Invalid or untrusted signature: {}.", check.note);
    case ImageSignature::Unknown:
        return check.note.empty() ? std::string("The signature couldn't be checked.")
                                  : std::format("The signature couldn't be checked: {}.", check.note);
    case ImageSignature::NotChecked:
        break;
    }
    return SIGNATURE_NOT_CHECKED_NOTE;
}

/// What hovering the Signature cell or Process Details' row says: how the image is signed and by whom, or
/// why it isn't verified. Revocation isn't checked (the check never goes to the network), so it says so. A check
/// whose location isn't confirmed (#5239) says so on a line of its own.
[[nodiscard]] inline std::string signatureTooltip(const SignatureCheck& check)
{
    std::string tooltip = signatureVerdictTooltip(check);
    if (!check.locationConfirmed && check.signature != ImageSignature::NotChecked)
    {
        tooltip += '\n';
        tooltip += SIGNATURE_LOCATION_NOTE;
    }
    return tooltip;
}

/// The Signature column's order: verified images first, by signer (ASCII case ignored), then unsigned,
/// invalid, unchecked and not yet checked. Embedded and catalog signatures rank together: both are verified.
[[nodiscard]] constexpr std::strong_ordering compareSignature(const SignatureCheck& a, const SignatureCheck& b) noexcept
{
    const auto rank = [](ImageSignature signature) noexcept -> int
    {
        switch (signature)
        {
        case ImageSignature::Embedded:
        case ImageSignature::Catalog:
            return 0;
        case ImageSignature::Unsigned:
            return 1;
        case ImageSignature::Untrusted:
            return 2;
        case ImageSignature::Unknown:
            return 3;
        case ImageSignature::NotChecked:
            break;
        }
        return 4;
    };
    if (const std::strong_ordering byKind = rank(a.signature) <=> rank(b.signature); byKind != 0)
    {
        return byKind;
    }
    return compareIgnoreCase(a.signer, b.signer);
}

} // namespace Platform
