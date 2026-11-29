#include <cstdint>
#include <random>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "Core/RangeAllocator.h"

using OpenEra::Core::RangeAllocator;

namespace
{
constexpr uint64_t k64K = 0x1'0000;
} // namespace

TEST_CASE("Ranges are handed out aligned and best fit", "[core][allocator]")
{
    RangeAllocator ranges(0x10'0000, 24 * k64K);
    CHECK(ranges.FreeBytes() == 24 * k64K);
    const auto first = ranges.Allocate(k64K, k64K);
    REQUIRE(first == 0x10'0000);
    // Aligned to 512 KiB: skips ahead and leaves the gap free.
    const auto aligned = ranges.Allocate(k64K, 8 * k64K);
    REQUIRE(aligned.has_value());
    CHECK(*aligned % (8 * k64K) == 0);
    CHECK(ranges.FreeBytes() == 22 * k64K);
    CHECK(ranges.FreeRangeCount() == 2);

    // Best fit: a one-page request goes into the small gap, not the big tail.
    const auto fitted = ranges.Allocate(k64K, k64K);
    REQUIRE(fitted.has_value());
    CHECK(*fitted < *aligned);

    CHECK_FALSE(ranges.Allocate(32 * k64K, k64K).has_value());
    CHECK_FALSE(ranges.Allocate(0, k64K).has_value());
    CHECK_FALSE(ranges.Allocate(k64K, 3).has_value());
}

TEST_CASE("Freed ranges merge with their neighbours", "[core][allocator]")
{
    RangeAllocator ranges(0, 4 * k64K);
    const auto a = *ranges.Allocate(k64K, k64K);
    const auto b = *ranges.Allocate(k64K, k64K);
    const auto c = *ranges.Allocate(k64K, k64K);
    CHECK(ranges.LargestFree() == k64K);
    REQUIRE(ranges.Free(a, k64K));
    REQUIRE(ranges.Free(c, k64K));
    CHECK(ranges.FreeRangeCount() == 2);
    REQUIRE(ranges.Free(b, k64K));
    CHECK(ranges.FreeRangeCount() == 1);
    CHECK(ranges.Empty());
    CHECK(ranges.LargestFree() == 4 * k64K);

    // Freeing what's already free, or outside, is refused.
    CHECK_FALSE(ranges.Free(a, k64K));
    CHECK_FALSE(ranges.Free(4 * k64K, k64K));
    const auto d = *ranges.Allocate(2 * k64K, k64K);
    CHECK_FALSE(ranges.Free(d, 3 * k64K));
    CHECK(ranges.Free(d, 2 * k64K));
    CHECK(ranges.Empty());
}

TEST_CASE("Random allocations and frees keep the free space consistent", "[core][allocator]")
{
    constexpr uint64_t kPages = 1024;
    RangeAllocator ranges(0, kPages * k64K);
    std::mt19937_64 random(1234); // NOLINT(bugprone-random-generator-seed): the same sequence every run.
    struct Block
    {
        uint64_t Start;
        uint64_t Size;
    };
    std::vector<Block> live;
    uint64_t used = 0;
    for (int step = 0; step < 20'000; ++step)
    {
        if (live.empty() || random() % 3 != 0)
        {
            const uint64_t size = ((random() % 16) + 1) * k64K;
            const uint64_t alignment = k64K << (random() % 4);
            if (const auto start = ranges.Allocate(size, alignment))
            {
                REQUIRE(*start % alignment == 0);
                live.push_back({.Start = *start, .Size = size});
                used += size;
            }
        }
        else
        {
            const size_t index = random() % live.size();
            REQUIRE(ranges.Free(live.at(index).Start, live.at(index).Size));
            used -= live.at(index).Size;
            live.at(index) = live.back();
            live.pop_back();
        }
        REQUIRE(ranges.FreeBytes() == (kPages * k64K) - used);
    }
    for (const Block& block : live)
    {
        REQUIRE(ranges.Free(block.Start, block.Size));
    }
    CHECK(ranges.Empty());
    CHECK(ranges.FreeRangeCount() == 1);
}
