#pragma once

// How the Processes table's Signature column and Process Details' Signature row show a process image's
// Authenticode signature (#3070), shared so the two say and colour it the same way: a check mark before
// a verified signer, Unsigned in the warning colour, Invalid in the error colour, a check that failed
// muted. The words themselves are Platform::signatureLabel()'s, a view of the snapshot's signature worded
// where it is drawn (#3244). Pure: it reads a ColorScheme and makes no ImGui calls.

#include "Platform/ImageSignature.h"
#include "UI/IconsFontAwesome6.h"
#include "UI/Theme.h"

#include <imgui.h>

#include <string>
#include <string_view>

namespace App::ProcessSignatureText
{

/// The check mark drawn before a verified signer.
inline constexpr std::string_view VERIFIED_MARK = ICON_FA_CHECK;

/// Process Details' Publisher tooltip (#4755): the Publisher is the company the file names in its own version
/// information, which any file can claim; the Signature row is the one Windows verifies.
inline constexpr std::string_view PUBLISHER_TOOLTIP =
    "As the file names itself, in its version information, unverified: any file can claim a company. The Signature is who "
    "Windows verifies signed it.";

/// The theme colour of a signature's text: the primary text for a verified signer (its mark is in the
/// success colour), the warning colour for Unsigned, the error colour for Invalid, muted otherwise.
[[nodiscard]] inline ImVec4 textColor(Platform::ImageSignature signature, const UI::ColorScheme& scheme) noexcept
{
    switch (signature)
    {
    case Platform::ImageSignature::Embedded:
    case Platform::ImageSignature::Catalog:
        return scheme.textPrimary;
    case Platform::ImageSignature::Unsigned:
        return scheme.textWarning;
    case Platform::ImageSignature::Untrusted:
        return scheme.textError;
    case Platform::ImageSignature::Unknown:
    case Platform::ImageSignature::NotChecked:
        break;
    }
    return scheme.textMuted;
}

/// Process Details' value for the row: the check mark and the signer when verified, else the column's
/// text; "Not checked yet" before the check is in. " (location not confirmed)" after it when the check's
/// location isn't (#5239, Platform::signatureLocationSuffix()).
[[nodiscard]] inline std::string detailsValue(const Platform::SignatureCheck& check, std::string_view label)
{
    if (label.empty())
    {
        return "Not checked yet";
    }
    std::string value;
    if (Platform::isVerifiedSignature(check.signature))
    {
        value = VERIFIED_MARK;
        value += ' ';
    }
    value += label;
    value += Platform::signatureLocationSuffix(check);
    return value;
}

} // namespace App::ProcessSignatureText
