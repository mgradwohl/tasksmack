/// @file test_ProcessSignatureText.cpp
/// @brief How the Signature column and Process Details' Signature row colour and word an image's
/// signature (#3070): ProcessSignatureText's colour per result, and the row's value with its check mark.

#include "App/Panels/ProcessSignatureText.h"
#include "Platform/ImageSignature.h"
#include "UI/Theme.h"

#include <gtest/gtest.h>
#include <imgui.h>

#include <string>
#include <string_view>

namespace
{

using Platform::ImageSignature;

/// A scheme whose signature colours are all distinct, so a test can tell which one was chosen.
UI::ColorScheme signatureDistinctScheme()
{
    UI::ColorScheme scheme{};
    scheme.textPrimary = ImVec4(1.0F, 0.0F, 0.0F, 1.0F);
    scheme.textWarning = ImVec4(0.0F, 1.0F, 0.0F, 1.0F);
    scheme.textError = ImVec4(0.0F, 0.0F, 1.0F, 1.0F);
    scheme.textMuted = ImVec4(0.5F, 0.5F, 0.5F, 1.0F);
    return scheme;
}

void expectSameSignatureColor(const ImVec4& actual, const ImVec4& expected)
{
    EXPECT_FLOAT_EQ(actual.x, expected.x);
    EXPECT_FLOAT_EQ(actual.y, expected.y);
    EXPECT_FLOAT_EQ(actual.z, expected.z);
    EXPECT_FLOAT_EQ(actual.w, expected.w);
}

TEST(ProcessSignatureTextTest, EachResultHasItsColour)
{
    const UI::ColorScheme scheme = signatureDistinctScheme();
    expectSameSignatureColor(App::ProcessSignatureText::textColor(ImageSignature::Embedded, scheme), scheme.textPrimary);
    expectSameSignatureColor(App::ProcessSignatureText::textColor(ImageSignature::Catalog, scheme), scheme.textPrimary);
    expectSameSignatureColor(App::ProcessSignatureText::textColor(ImageSignature::Unsigned, scheme), scheme.textWarning);
    expectSameSignatureColor(App::ProcessSignatureText::textColor(ImageSignature::Untrusted, scheme), scheme.textError);
    expectSameSignatureColor(App::ProcessSignatureText::textColor(ImageSignature::Unknown, scheme), scheme.textMuted);
    expectSameSignatureColor(App::ProcessSignatureText::textColor(ImageSignature::NotChecked, scheme), scheme.textMuted);
}

TEST(ProcessSignatureTextTest, TheRowMarksAVerifiedSignerAndSaysWhenNotCheckedYet)
{
    const Platform::SignatureCheck verified{.signature = ImageSignature::Catalog, .note = {}, .signer = "Microsoft Windows"};
    EXPECT_EQ(App::ProcessSignatureText::detailsValue(verified, Platform::signatureLabel(verified)),
              std::string(App::ProcessSignatureText::VERIFIED_MARK) + " Microsoft Windows");
    const Platform::SignatureCheck invalid{.signature = ImageSignature::Untrusted, .note = "expired", .signer = {}};
    EXPECT_EQ(App::ProcessSignatureText::detailsValue(invalid, Platform::signatureLabel(invalid)), "Invalid");
    EXPECT_EQ(App::ProcessSignatureText::detailsValue({}, ""), "Not checked yet");
}

// #5239: a check bound at a location an administrator, not Windows, owns says so after the row's text, verified or not.
TEST(ProcessSignatureTextTest, TheRowSaysWhenTheLocationIsntConfirmed)
{
    const Platform::SignatureCheck verified{
        .signature = ImageSignature::Embedded,
        .note = {},
        .signer = "NVIDIA Corporation",
        .locationConfirmed = false,
    };
    EXPECT_EQ(App::ProcessSignatureText::detailsValue(verified, Platform::signatureLabel(verified)),
              std::string(App::ProcessSignatureText::VERIFIED_MARK) + " NVIDIA Corporation (location not confirmed)");
    const Platform::SignatureCheck unsignedFile{
        .signature = ImageSignature::Unsigned,
        .note = {},
        .signer = {},
        .locationConfirmed = false,
    };
    EXPECT_EQ(App::ProcessSignatureText::detailsValue(unsignedFile, Platform::signatureLabel(unsignedFile)),
              "Unsigned (location not confirmed)");
    EXPECT_EQ(App::ProcessSignatureText::detailsValue(unsignedFile, ""), "Not checked yet");
}

// #4755: Process Details' Publisher is what the file says of itself; its tooltip says so and points at the Signature.
TEST(ProcessSignatureTextTest, ThePublisherTooltipSaysItIsUnverifiedAndPointsAtTheSignature)
{
    const std::string_view tip = App::ProcessSignatureText::PUBLISHER_TOOLTIP;
    EXPECT_TRUE(tip.contains("unverified")) << tip;
    EXPECT_TRUE(tip.contains("Signature")) << tip;
}

} // namespace
