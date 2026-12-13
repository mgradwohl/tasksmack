#include "UI/IconLoader.h"

#include "Core/GraphicsReset.h"
#include "Core/Utf8Path.h"

#include <glad/gl.h>
#include <spdlog/spdlog.h>

// The declarations only: the implementation is compiled once, in Platform/StbImage.cpp (#1800). It is
// built with STBI_WINDOWS_UTF8, so stbi_load() takes a UTF-8 file name and opens it with _wfopen,
// never through the code page (#1648).
// NOLINTNEXTLINE(misc-include-cleaner) - stb_image.h macros generate scanner errors
#include <stb_image.h>

#include <cstddef>
#include <filesystem>
#include <memory>
#include <span>
#include <utility>

namespace UI
{
namespace
{
[[nodiscard]] auto bindTexture(GLuint textureId) -> GLuint
{
    // glGetIntegerv expects GLint*, but texture IDs are GLuint.
    // Use intermediate variable to avoid reinterpret_cast.
    GLint temp = 0;
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &temp);
    const auto previous = static_cast<GLuint>(temp);
    glBindTexture(GL_TEXTURE_2D, textureId);
    return previous;
}

/// glGenerateMipmap() for the bound 2D texture, and nothing else. A frame of its own, never inlined, so
/// the LeakSanitizer suppression for the allocations Mesa's software driver keeps from building
/// mipmaps (tests/sanitizer-suppressions/lsan.supp) can name it: a suppression on uploadTexture() would
/// also hide a leak of its own (#2166).
[[gnu::noinline]] void generateBoundTextureMipmaps()
{
    glGenerateMipmap(GL_TEXTURE_2D);
}
} // namespace

Texture::~Texture()
{
    destroy();
}

Texture::Texture(Texture&& other) noexcept
    : m_Id(std::exchange(other.m_Id, 0U)),
      m_Width(std::exchange(other.m_Width, 0)),
      m_Height(std::exchange(other.m_Height, 0)),
      m_ContextGeneration(other.m_ContextGeneration)
{}

Texture& Texture::operator=(Texture&& other) noexcept
{
    if (this != &other)
    {
        destroy();
        m_Id = std::exchange(other.m_Id, 0U);
        m_Width = std::exchange(other.m_Width, 0);
        m_Height = std::exchange(other.m_Height, 0);
        m_ContextGeneration = other.m_ContextGeneration;
    }
    return *this;
}

void Texture::destroy() noexcept
{
    // A texture of a context a GPU reset replaced (#3484) went with it: its name is only forgotten.
    if (m_Id != 0U && m_ContextGeneration == Core::graphicsContextGeneration())
    {
        glDeleteTextures(1, &m_Id);
    }
    m_Id = 0U;
    m_Width = 0;
    m_Height = 0;
}

auto decodeImage(const std::filesystem::path& path) -> Image
{
    if (path.empty())
    {
        return {};
    }

    int width = 0;
    int height = 0;
    int channels = 0;
    // UTF-8, not path.string(): with STBI_WINDOWS_UTF8 (above) stb_image converts the name from
    // UTF-8 and opens it with _wfopen. A narrowed name went through the active code page, so an
    // install under a non-ASCII directory failed in every binary without the UTF-8 manifest (#1648).
    const std::unique_ptr<stbi_uc, decltype([](stbi_uc* loaded) { stbi_image_free(loaded); })> pixels(
        stbi_load(Core::pathToUtf8(path).c_str(), &width, &height, &channels, STBI_rgb_alpha));
    if (pixels == nullptr)
    {
        spdlog::warn("Failed to load icon {}: {}", Core::pathToUtf8(path), stbi_failure_reason());
        return {};
    }
    constexpr std::size_t BYTES_PER_PIXEL = 4;
    const std::span<const stbi_uc> bytes(pixels.get(),
                                         static_cast<std::size_t>(width) * static_cast<std::size_t>(height) * BYTES_PER_PIXEL);
    return {.width = width, .height = height, .rgba = {bytes.begin(), bytes.end()}};
}

auto uploadTexture(const Image& image) -> Texture
{
    if (image.rgba.empty())
    {
        return {};
    }

    GLuint textureId = 0U;
    glGenTextures(1, &textureId);
    if (textureId == 0U)
    {
        spdlog::warn("Failed to allocate OpenGL texture for icon");
        return {};
    }

    const GLuint previousBinding = bindTexture(textureId);

    // Mipmapped, so an icon drawn well below its size -- the About dialog's 256 px icon at 72-96 px --
    // is filtered from a level near the drawn size instead of aliasing from single samples of the
    // full image (#1169).
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, image.width, image.height, 0, GL_RGBA, GL_UNSIGNED_BYTE, image.rgba.data());
    generateBoundTextureMipmaps();

    glBindTexture(GL_TEXTURE_2D, previousBinding);

    Texture texture;
    texture.m_Id = textureId;
    texture.m_Width = image.width;
    texture.m_Height = image.height;
    texture.m_ContextGeneration = Core::graphicsContextGeneration();
    return texture;
}

} // namespace UI
