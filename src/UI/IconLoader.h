#pragma once

#include "Core/GraphicsReset.h"

#include <imgui.h>

#include <cstdint>
#include <filesystem>
#include <vector>

namespace UI
{

/// A decoded image: 8-bit RGBA rows, top first. Kept by a layer, it makes the texture again after a GPU reset with no
/// file read on the UI thread (#5039).
struct Image
{
    int width = 0;
    int height = 0;
    std::vector<std::uint8_t> rgba; ///< width * height * 4 bytes; empty: no image
};

/// RAII wrapper for OpenGL texture resources.
/// Move-only type that automatically releases the texture on destruction.
/// Typical usage: auto tex = uploadTexture(decodeImage("path/to/icon.png")); ImGui::Image(tex.textureId(), tex.size());
/// Default-constructed instances are invalid (valid() returns false).
/// After a GPU reset replaces the OpenGL context (Core::graphicsContextGeneration() moves on, #3484)
/// a texture made in the old context is invalid too: it draws as no texture, and is not deleted, as
/// the new context may already use its name for another object.
class Texture
{
  public:
    Texture() = default;
    ~Texture();

    Texture(const Texture&) = delete;
    Texture& operator=(const Texture&) = delete;

    Texture(Texture&& other) noexcept;
    Texture& operator=(Texture&& other) noexcept;

    /// Returns true if this texture holds a valid OpenGL texture ID.
    /// Default-constructed or moved-from textures return false.
    [[nodiscard]] bool valid() const noexcept
    {
        return m_Id != 0U && m_ContextGeneration == Core::graphicsContextGeneration();
    }

    /// Returns the OpenGL texture ID as ImTextureID for use with ImGui::Image().
    /// Returns nullptr if the texture is invalid.
    [[nodiscard]] ImTextureID textureId() const noexcept
    {
        // ImTextureID may be void* or an integer type depending on ImGui's backend configuration.
        // Cast from GLuint (m_Id) to the target type. Using static_cast for integer-to-integer,
        // reinterpret_cast would be needed for integer-to-pointer but ImGui typically uses integers.
        return static_cast<ImTextureID>(valid() ? m_Id : 0U); // NOLINT(performance-no-int-to-ptr)
    }

    /// Returns the texture dimensions as an ImVec2 for convenience with ImGui.
    /// Returns (0, 0) if the texture is invalid.
    [[nodiscard]] ImVec2 size() const noexcept
    {
        return {static_cast<float>(m_Width), static_cast<float>(m_Height)};
    }

  private:
    void destroy() noexcept;

    std::uint32_t m_Id = 0U;
    int m_Width = 0;
    int m_Height = 0;
    std::uint64_t m_ContextGeneration = 0; // Core::graphicsContextGeneration() m_Id was made in

    friend class TextureLoader;
    friend auto uploadTexture(const Image& image) -> Texture;
};

/// Reads and decodes a PNG file. An empty image if it can't be.
[[nodiscard]] auto decodeImage(const std::filesystem::path& path) -> Image;

/// Makes an OpenGL texture of @p image in the current context.
/// Returns an invalid Texture (valid() == false) for an empty image, or if there is no texture to be had.
/// The returned Texture owns the OpenGL resource and will release it on destruction.
[[nodiscard]] auto uploadTexture(const Image& image) -> Texture;

} // namespace UI
