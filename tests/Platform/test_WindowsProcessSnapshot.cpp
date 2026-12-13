/// @file test_WindowsProcessSnapshot.cpp
/// @brief The walk every reader of the kernel's process list shares (#4377): what it gives for a good list, and that
/// no link, thread count or name in a bad one takes it outside the list or into an endless loop. The readers' own
/// tests cover the query and its growing buffer.

#ifdef _WIN32

#include "Platform/Windows/WindowsProcessSnapshot.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace Platform::Windows
{
namespace
{

constexpr std::size_t ENTRY_BYTES = sizeof(SystemProcessInfo);
constexpr std::size_t NAME_BYTES = 16; // Room for a name of up to 8 characters after each entry
constexpr std::size_t STRIDE = ENTRY_BYTES + sizeof(SYSTEM_THREAD_INFORMATION) + NAME_BYTES;

/// Processes 1 to @p count, each with one thread and the name "p<id>".
[[nodiscard]] std::vector<std::byte> processList(std::uint32_t count)
{
    std::vector<std::byte> bytes(count * STRIDE);
    for (std::uint32_t i = 0; i < count; ++i)
    {
        const std::size_t nameAt = (i * STRIDE) + ENTRY_BYTES + sizeof(SYSTEM_THREAD_INFORMATION);
        const std::wstring name = L"p" + std::to_wstring(i + 1);
        std::memcpy(&bytes.at(nameAt), name.data(), name.size() * sizeof(wchar_t));
        SystemProcessInfo info{};
        info.nextEntryOffset = i + 1 < count ? static_cast<ULONG>(STRIDE) : 0;
        info.numberOfThreads = 1;
        info.uniqueProcessId =
            reinterpret_cast<HANDLE>(static_cast<std::uintptr_t>(i + 1)); // NOLINT(performance-no-int-to-ptr) - the kernel's type for a PID
        info.imageName.Buffer = reinterpret_cast<wchar_t*>(&bytes.at(nameAt));
        info.imageName.Length = static_cast<USHORT>(name.size() * sizeof(wchar_t));
        std::memcpy(&bytes.at(i * STRIDE), &info, sizeof(info));
    }
    return bytes;
}

/// Changes the first entry of @p bytes with @p change.
template<typename Change> void changeFirst(std::vector<std::byte>& bytes, const Change& change)
{
    SystemProcessInfo info{};
    std::memcpy(&info, bytes.data(), sizeof(info));
    change(info);
    std::memcpy(bytes.data(), &info, sizeof(info));
}

struct Seen
{
    std::uint32_t pid = 0;
    std::wstring name;
    bool nameRejected = false;
    bool threadsRead = false;
    std::size_t threadBytes = 0;

    [[nodiscard]] bool operator==(const Seen&) const = default;
};

[[nodiscard]] std::vector<Seen> walk(std::span<const std::byte> bytes)
{
    std::vector<Seen> seen;
    forEachProcess(bytes,
                   [&seen](const ProcessSnapshotEntry& entry)
                   {
                       seen.push_back({
                           .pid = entry.pid,
                           .name = std::wstring(entry.imageName),
                           .nameRejected = entry.imageNameRejected,
                           .threadsRead = entry.threads.has_value(),
                           .threadBytes = entry.threads.value_or(std::span<const std::byte>{}).size(),
                       });
                       return true;
                   });
    return seen;
}

[[nodiscard]] Seen process(std::uint32_t pid)
{
    return {
        .pid = pid,
        .name = L"p" + std::to_wstring(pid),
        .nameRejected = false,
        .threadsRead = true,
        .threadBytes = sizeof(SYSTEM_THREAD_INFORMATION),
    };
}

TEST(WindowsProcessSnapshotTest, EachProcessIsGivenWithItsThreadsAndName)
{
    EXPECT_EQ(walk(processList(3)), (std::vector<Seen>{process(1), process(2), process(3)}));
    EXPECT_TRUE(walk({}).empty());
}

TEST(WindowsProcessSnapshotTest, TheWalkStopsWhenTheCallbackSaysSo)
{
    int calls = 0;
    forEachProcess(processList(3),
                   [&calls](const ProcessSnapshotEntry& entry)
                   {
                       ++calls;
                       return entry.pid != 2;
                   });
    EXPECT_EQ(calls, 2);
}

TEST(WindowsProcessSnapshotTest, ALinkInsideTheEntryOrPastTheListEndsTheWalk)
{
    for (const ULONG link : {ULONG{1}, static_cast<ULONG>(ENTRY_BYTES - 1), ULONG{0xFFFFFFFF}})
    {
        std::vector<std::byte> bytes = processList(3);
        changeFirst(bytes, [link](SystemProcessInfo& info) { info.nextEntryOffset = link; });
        const std::vector<Seen> seen = walk(bytes);
        ASSERT_EQ(seen.size(), 1U) << "link " << link;
        EXPECT_EQ(seen.front().pid, 1U);
    }
}

TEST(WindowsProcessSnapshotTest, AnEntryCutShortIsLeftOut)
{
    const std::vector<std::byte> bytes = processList(2);
    EXPECT_EQ(walk(std::span<const std::byte>(bytes).first(STRIDE + ENTRY_BYTES - 1)), (std::vector<Seen>{process(1)}));
}

TEST(WindowsProcessSnapshotTest, ThreadsThatRunPastTheirEntryAreNotGiven)
{
    for (const ULONG threads : {ULONG{2}, ULONG{0xFFFFFFFF}})
    {
        std::vector<std::byte> bytes = processList(2);
        changeFirst(bytes, [threads](SystemProcessInfo& info) { info.numberOfThreads = threads; });
        const std::vector<Seen> seen = walk(bytes);
        ASSERT_EQ(seen.size(), 2U);
        EXPECT_FALSE(seen.front().threadsRead) << threads << " threads";
        EXPECT_EQ(seen.back(), process(2));
    }
}

TEST(WindowsProcessSnapshotTest, ANameOutsideTheListIsRejected)
{
    const std::wstring_view elsewhere = L"elsewhere";
    std::vector<std::byte> bytes = processList(2);
    const auto expectRejected = [&bytes](const char* what)
    {
        const std::vector<Seen> seen = walk(bytes);
        ASSERT_EQ(seen.size(), 2U) << what;
        EXPECT_TRUE(seen.front().nameRejected) << what;
        EXPECT_TRUE(seen.front().name.empty()) << what;
        EXPECT_EQ(seen.back(), process(2)) << what;
    };
    changeFirst(bytes,
                [&](SystemProcessInfo& info) { info.imageName.Buffer = const_cast<wchar_t*>(elsewhere.data()); }); // NOLINT(*-const-cast)
    expectRejected("another buffer");
    bytes = processList(2);
    changeFirst(bytes, [](SystemProcessInfo& info) { ++info.imageName.Length; });
    expectRejected("half a character after the name");
    changeFirst(bytes,
                [&](SystemProcessInfo& info)
                {
                    info.imageName.Buffer = reinterpret_cast<wchar_t*>(&bytes.at(bytes.size() - 2));
                    info.imageName.Length = 4;
                });
    expectRejected("runs past the end");
    changeFirst(bytes,
                [&](SystemProcessInfo& info)
                {
                    info.imageName.Buffer = reinterpret_cast<wchar_t*>(&bytes.at(ENTRY_BYTES + 1));
                    info.imageName.Length = 2;
                });
    expectRejected("starts in the middle of a character");
}

} // namespace
} // namespace Platform::Windows

#endif // _WIN32
