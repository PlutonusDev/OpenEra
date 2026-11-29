#include "RangeAllocator.h"

#include <iterator>

namespace OpenEra::Core
{
RangeAllocator::RangeAllocator(uint64_t base, uint64_t size)
    : m_base(base)
    , m_size(size)
{
    if (size != 0)
    {
        Insert(base, size);
    }
}

void RangeAllocator::Insert(uint64_t start, uint64_t size)
{
    m_byStart.emplace(start, size);
    m_bySize.emplace(size, start);
    m_freeBytes += size;
}

void RangeAllocator::Erase(const std::map<uint64_t, uint64_t>::iterator& range)
{
    m_bySize.erase({range->second, range->first});
    m_freeBytes -= range->second;
    m_byStart.erase(range);
}

std::optional<uint64_t> RangeAllocator::Allocate(uint64_t size, uint64_t alignment)
{
    if (size == 0 || alignment == 0 || (alignment & (alignment - 1)) != 0)
    {
        return std::nullopt;
    }
    // The smallest free ranges that are large enough, in order, until one has room once aligned.
    for (auto candidate = m_bySize.lower_bound({size, 0}); candidate != m_bySize.end(); ++candidate)
    {
        const auto [rangeSize, rangeStart] = *candidate;
        const uint64_t start = (rangeStart + alignment - 1) & ~(alignment - 1);
        const uint64_t lead = start - rangeStart;
        if (start < rangeStart || lead > rangeSize || rangeSize - lead < size)
        {
            continue;
        }
        Erase(m_byStart.find(rangeStart));
        if (lead != 0)
        {
            Insert(rangeStart, lead);
        }
        if (const uint64_t tail = rangeSize - lead - size; tail != 0)
        {
            Insert(start + size, tail);
        }
        return start;
    }
    return std::nullopt;
}

bool RangeAllocator::Free(uint64_t start, uint64_t size)
{
    if (size == 0 || start < m_base || start - m_base > m_size || size > m_size - (start - m_base))
    {
        return false;
    }
    auto next = m_byStart.lower_bound(start);
    if (next != m_byStart.end() && next->first < start + size)
    {
        return false; // Overlaps a free range.
    }
    if (next != m_byStart.begin())
    {
        const auto previous = std::prev(next);
        if (previous->first + previous->second > start)
        {
            return false;
        }
    }
    uint64_t mergedStart = start;
    uint64_t mergedSize = size;
    if (next != m_byStart.end() && next->first == start + size)
    {
        mergedSize += next->second;
        const auto after = std::next(next);
        Erase(next);
        next = after;
    }
    if (next != m_byStart.begin())
    {
        const auto previous = std::prev(next);
        if (previous->first + previous->second == start)
        {
            mergedStart = previous->first;
            mergedSize += previous->second;
            Erase(previous);
        }
    }
    Insert(mergedStart, mergedSize);
    return true;
}

uint64_t RangeAllocator::LargestFree() const noexcept
{
    return m_bySize.empty() ? 0 : m_bySize.rbegin()->first;
}
} // namespace OpenEra::Core
