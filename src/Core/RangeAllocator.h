#pragma once

#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <utility>

namespace OpenEra::Core
{
// Hands out aligned ranges of [base, base + size): best fit, with freed ranges merged back into their
// neighbours. Allocation and free are O(log n) in the number of free ranges. Not thread-safe.
class RangeAllocator
{
public:
    RangeAllocator() = default;
    RangeAllocator(uint64_t base, uint64_t size);

    // The start of a free range of `size` bytes aligned to `alignment` (a power of two), or nothing
    // if no free range has room.
    [[nodiscard]] std::optional<uint64_t> Allocate(uint64_t size, uint64_t alignment);
    // Returns a range Allocate gave out. False, changing nothing, if any of it is already free or
    // outside the allocator.
    bool Free(uint64_t start, uint64_t size);

    [[nodiscard]] uint64_t FreeBytes() const noexcept { return m_freeBytes; }
    [[nodiscard]] uint64_t Size() const noexcept { return m_size; }
    [[nodiscard]] bool Empty() const noexcept { return m_freeBytes == m_size; }
    [[nodiscard]] size_t FreeRangeCount() const noexcept { return m_byStart.size(); }
    // The largest free range, which bounds the largest allocation that can succeed.
    [[nodiscard]] uint64_t LargestFree() const noexcept;

private:
    void Insert(uint64_t start, uint64_t size);
    void Erase(const std::map<uint64_t, uint64_t>::iterator& range);

    uint64_t m_base = 0;
    uint64_t m_size = 0;
    uint64_t m_freeBytes = 0;
    std::map<uint64_t, uint64_t> m_byStart;           // start -> size
    std::set<std::pair<uint64_t, uint64_t>> m_bySize; // (size, start)
};
} // namespace OpenEra::Core
