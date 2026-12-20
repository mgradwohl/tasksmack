#pragma once

// The app's fonts baked into the current ImGui context's atlas and registered with Theme (#1547):
// Inter (regular, large, bold and chart) with Font Awesome merged in, the Sixtyfour wordmark and the title bar's chrome icons, at the Font
// size setting. Needs only an ImGui context, not a window or renderer: UILayer calls it at startup and on a display-scale or font-size
// change (#943, #3375), the headless PGO UI training driver (#880) loads the app's own fonts through it, and the real-Theme tests check it
// without a GL context.

#include "Core/WindowGeometry.h"
#include "UI/FontFileCache.h"

#include <filesystem>

namespace UI
{
/// From this size in rendered pixels, ImGui's embedded font is its vector one (ProggyForever), below it the pixel one
/// (ProggyClean): the threshold ImGui's own AddFontDefault() uses. Decided here by the size asked for, not by the
/// style at load time as AddFontDefault() does, so a later Interface scale change can't trip ImGui 1.93.1's check that
/// those parameters haven't changed since the font was loaded.
inline constexpr float EMBEDDED_VECTOR_FONT_MIN_PX = 15.0F;

/// Whether ImGui's embedded font asked for at @p sizeUnits window units is the vector one. A font's size is in window
/// units and ImGui rasterizes it at the window's @p pixelDensity (2 on native Wayland at 200%, #1096), so the choice
/// goes by their product. A density no real window has counts as 1, as in UI::windowUnitScale().
[[nodiscard]] constexpr bool embeddedFontIsVector(float sizeUnits, float pixelDensity = 1.0F) noexcept
{
    const float density = Core::WindowGeometry::isPlausiblePixelDensity(pixelDensity) ? pixelDensity : 1.0F;
    return sizeUnits * density >= EMBEDDED_VECTOR_FONT_MIN_PX;
}

/// Adds the fonts for Theme's Font size setting at @p displayScale to the atlas and registers them with Theme, for a
/// window ImGui renders at @p pixelDensity (which picks the embedded font's face, embeddedFontIsVector()). A
/// font file that cannot be read falls back to ImGui's embedded font (or, for the bold face, the
/// wordmark and the chrome icons, to none). @p fontFiles must outlive the atlas.
void loadAllFonts(FontFileCache& fontFiles, const std::filesystem::path& assetsDir, float displayScale, float pixelDensity = 1.0F);

/// ImGui's embedded font at the Font size setting's sizes, with Font Awesome merged in when it can be read;
/// for when loadAllFonts() threw. Cannot fail for want of the font files. @p fontFiles must outlive
/// the atlas.
void loadFallbackFonts(FontFileCache& fontFiles, const std::filesystem::path& assetsDir, float displayScale, float pixelDensity = 1.0F);

} // namespace UI
