/// @file test_IconTextureCache.cpp
/// @brief UI::IconTextureCache (#1800): each icon's texture is made once, the least recently drawn is
/// deleted when the cache is full, a failed one is not retried every frame, and every texture is
/// deleted by clear() and by the destructor. A fake backend counts the calls; no GL context.

#include "Core/GraphicsReset.h"
#include "Domain/AllocationFailureHook.h"
#include "UI/IconTextureCache.h"

#include <glad/gl.h>
#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <new>
#include <span>
#include <vector>

namespace UI
{
namespace
{

struct BackendLog
{
    std::vector<std::uint32_t> created;
    std::vector<std::uint32_t> destroyed;
    std::uint32_t next = 1;
    bool fail = false;
};

[[nodiscard]] IconTextureBackend fakeBackend(const std::shared_ptr<BackendLog>& log)
{
    return IconTextureBackend{
        .create = [log](int /*width*/, int /*height*/, std::span<const std::uint8_t> /*rgba*/) -> std::uint32_t
        {
            if (log->fail)
            {
                return 0U;
            }
            log->created.push_back(log->next);
            return log->next++;
        },
        .destroy = [log](std::uint32_t texture) { log->destroyed.push_back(texture); },
    };
}

/// A 4x4 icon's pixels.
[[nodiscard]] std::vector<std::uint8_t> pixels()
{
    constexpr std::size_t BYTES = static_cast<std::size_t>(4) * 4 * 4;
    std::vector<std::uint8_t> bytes(BYTES, 255U);
    return bytes;
}

TEST(IconTextureCacheTest, MakesEachIconsTextureOnce)
{
    const auto log = std::make_shared<BackendLog>();
    IconTextureCache cache(8, fakeBackend(log));
    const std::uint32_t first = cache.texture(100, 4, 4, pixels());
    EXPECT_NE(first, 0U);
    EXPECT_EQ(cache.texture(100, 4, 4, pixels()), first);
    EXPECT_EQ(log->created.size(), 1U);
    EXPECT_NE(cache.texture(101, 4, 4, pixels()), first);
    EXPECT_EQ(log->created.size(), 2U);
}

TEST(IconTextureCacheTest, DeletesTheLeastRecentlyDrawnWhenFull)
{
    const auto log = std::make_shared<BackendLog>();
    IconTextureCache cache(2, fakeBackend(log));
    const std::uint32_t a = cache.texture(1, 4, 4, pixels());
    static_cast<void>(cache.texture(2, 4, 4, pixels()));
    static_cast<void>(cache.texture(1, 4, 4, pixels())); // 1 drawn again; 2 is now the oldest
    const std::uint32_t c = cache.texture(3, 4, 4, pixels());
    ASSERT_EQ(log->destroyed.size(), 1U);
    EXPECT_EQ(log->destroyed[0], 2U);
    EXPECT_EQ(cache.size(), 2U);
    EXPECT_EQ(cache.texture(1, 4, 4, pixels()), a);
    EXPECT_EQ(cache.texture(3, 4, 4, pixels()), c);
}

TEST(IconTextureCacheTest, AFailedTextureIsNotRetriedEveryFrame)
{
    const auto log = std::make_shared<BackendLog>();
    log->fail = true;
    IconTextureCache cache(8, fakeBackend(log));
    EXPECT_EQ(cache.texture(1, 4, 4, pixels()), 0U);
    log->fail = false;
    EXPECT_EQ(cache.texture(1, 4, 4, pixels()), 0U); // Remembered
    EXPECT_TRUE(log->created.empty());
    cache.clear();
    EXPECT_TRUE(log->destroyed.empty());             // Nothing was made, so nothing is deleted
    EXPECT_NE(cache.texture(1, 4, 4, pixels()), 0U); // Cleared: tried again
}

TEST(IconTextureCacheTest, ClearAndTheDestructorDeleteEveryTexture)
{
    const auto log = std::make_shared<BackendLog>();
    {
        IconTextureCache cache(8, fakeBackend(log));
        static_cast<void>(cache.texture(1, 4, 4, pixels()));
        static_cast<void>(cache.texture(2, 4, 4, pixels()));
        cache.clear();
        EXPECT_EQ(log->destroyed.size(), 2U);
        EXPECT_EQ(cache.size(), 0U);
        static_cast<void>(cache.texture(3, 4, 4, pixels()));
    }
    EXPECT_EQ(log->destroyed.size(), 3U); // The destructor deleted the last one
    EXPECT_EQ(log->created.size(), log->destroyed.size());
}

TEST(IconTextureCacheTest, AReplacedContextsTexturesAreForgottenNotDeleted)
{
    // #3484: after a GPU reset Application replaces the OpenGL context. The cache's names belonged
    // to the old one; deleting them could delete the new context's objects that reuse the names.
    const auto log = std::make_shared<BackendLog>();
    {
        IconTextureCache cache(8, fakeBackend(log));
        const std::uint32_t before = cache.texture(1, 4, 4, pixels());
        static_cast<void>(cache.texture(2, 4, 4, pixels()));
        ASSERT_EQ(log->created.size(), 2U);

        Core::advanceGraphicsContextGeneration();
        // Drawn again: made again in the new context, and nothing deleted.
        const std::uint32_t after = cache.texture(1, 4, 4, pixels());
        EXPECT_NE(after, before);
        EXPECT_EQ(log->created.size(), 3U);
        EXPECT_TRUE(log->destroyed.empty());
        EXPECT_EQ(cache.size(), 1U);

        // A later replacement, then clear(): still nothing of the old contexts deleted.
        Core::advanceGraphicsContextGeneration();
        cache.clear();
        EXPECT_TRUE(log->destroyed.empty());
        EXPECT_EQ(cache.size(), 0U);
    }
    EXPECT_TRUE(log->destroyed.empty()); // and nothing at destruction either
}

TEST(IconTextureCacheTest, TheOpenGLBackendMakesNothingWithoutGL)
{
    // A headless panel test draws with the real backend and no GL loaded: it must refuse rather than
    // call a null function. (A test that opened a real window earlier in this run loaded GL.)
    if (glGenTextures != nullptr)
    {
        GTEST_SKIP() << "GL was loaded by an earlier test";
    }
    const IconTextureBackend gl = IconTextureBackend::openGL();
    EXPECT_EQ(gl.create(4, 4, pixels()), 0U);
    EXPECT_EQ(gl.create(0, 4, pixels()), 0U);
    gl.destroy(1U); // No-op, no crash
}

TEST(IconTextureCacheTest, ATextureTheCacheCouldNotTakeIsDestroyed)
{
#ifdef TASKSMACK_NO_ALLOCATOR_HOOK
    GTEST_SKIP() << TASKSMACK_NO_ALLOCATOR_HOOK;
#else
    // #5247: put() allocates a list node and then an index node; either can throw after the texture was made.
    for (const std::int64_t failing : {0, 1})
    {
        SCOPED_TRACE(failing);
        std::uint64_t created = 0;
        std::vector<std::uint32_t> destroyed;
        destroyed.reserve(4);
        IconTextureBackend backend{
            .create = [&created, failing](int /*width*/, int /*height*/, std::span<const std::uint8_t> /*rgba*/) -> std::uint32_t
            {
                ++created;
                TestSupport::armAllocationFailure(failing); // The next allocations are the cache's own
                return 7U;
            },
            .destroy = [&destroyed](std::uint32_t texture) { destroyed.push_back(texture); },
        };
        {
            IconTextureCache cache(8, std::move(backend));
            const std::vector<std::uint8_t> icon = pixels();
            EXPECT_THROW((void) cache.texture(1, 4, 4, icon), std::bad_alloc);
            TestSupport::armAllocationFailure(-1);
            EXPECT_EQ(destroyed, (std::vector<std::uint32_t>{7U})) << "the texture the cache never took was leaked";
            EXPECT_EQ(cache.size(), 0U);
            cache.clear();
        }
        EXPECT_EQ(created, 1U);
        EXPECT_EQ(destroyed.size(), 1U) << "destroyed once, not again by clear() or the destructor";
    }
#endif
}

} // namespace
} // namespace UI
