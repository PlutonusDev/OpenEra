#include "GpuAddressMap.h"

#include <iterator>

namespace OpenEra::Graphics
{
namespace
{
constexpr uint64_t kMapped = 1;
constexpr uint64_t kAddressLimit = uint64_t{1} << GpuAddressMap::kAddressBits;

// Pages touched by [address, address + size), as [first, last].
constexpr uint64_t FirstPage(uint64_t address) noexcept
{
    return address >> GpuAddressMap::kPageBits;
}

constexpr uint64_t LastPage(uint64_t address, uint64_t size) noexcept
{
    return (address + size - 1) >> GpuAddressMap::kPageBits;
}
} // namespace

// Allocates the root table: failing that throws, as any allocation does.
[[gsl::suppress("f.6")]] GpuAddressMap::GpuAddressMap()
    : m_root(size_t{1} << kRootBits)
{
}

GpuAddressMap::~GpuAddressMap() = default;

bool GpuAddressMap::Map(uint64_t title, uint64_t size, uint64_t desktop)
{
    if (size == 0 || (title & (kPageSize - 1)) != 0 || (desktop & kMapped) != 0 || title >= kAddressLimit ||
        size > kAddressLimit - title)
    {
        return false;
    }
    const std::scoped_lock lock(m_mutex);
    // The nearest ranges on either side are the only ones that can overlap.
    const auto next = m_ranges.lower_bound(title);
    if (next != m_ranges.end() && FirstPage(next->first) <= LastPage(title, size))
    {
        return false;
    }
    if (next != m_ranges.begin())
    {
        const auto& previous = std::prev(next)->second;
        if (LastPage(previous.Title, previous.Size) >= FirstPage(title))
        {
            return false;
        }
    }
    m_ranges.emplace(title, Range{.Title = title, .Size = size, .Desktop = desktop});
    Fill(title, size, desktop);
    return true;
}

uint64_t GpuAddressMap::Unmap(uint64_t title)
{
    const std::scoped_lock lock(m_mutex);
    const auto found = m_ranges.find(title);
    if (found == m_ranges.end())
    {
        return 0;
    }
    const uint64_t size = found->second.Size;
    m_ranges.erase(found);
    Fill(title, size, 0);
    return size;
}

// Called with the lock held. A zero `desktop` clears the pages.
void GpuAddressMap::Fill(uint64_t title, uint64_t size, uint64_t desktop)
{
    const uint64_t first = FirstPage(title);
    const uint64_t last = LastPage(title, size);
    for (uint64_t page = first; page <= last; ++page)
    {
        auto& slot = m_root.at(page >> kLeafBits);
        Leaf* leaf = slot.load(std::memory_order_relaxed);
        if (leaf == nullptr)
        {
            if (desktop == 0)
            {
                continue;
            }
            leaf = m_leaves.emplace_back(std::make_unique<Leaf>()).get();
            if (leaf == nullptr)
            {
                continue;
            }
            slot.store(leaf, std::memory_order_release);
        }
        const uint64_t entry = desktop == 0 ? 0 : (desktop + ((page - first) << kPageBits)) | kMapped;
        leaf->at(page & ((uint64_t{1} << kLeafBits) - 1)).store(entry, std::memory_order_release);
    }
}

// The root and leaf indices are in range by construction: `title` is below kAddressLimit.
[[gsl::suppress("bounds.2"), gsl::suppress("bounds.4")]] std::optional<uint64_t> GpuAddressMap::Translate(
    uint64_t title) const noexcept
{
    if (title >= kAddressLimit)
    {
        return std::nullopt;
    }
    const uint64_t page = title >> kPageBits;
    // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-avoid-unchecked-container-access): in range, see above.
    const Leaf* const leaf = m_root[page >> kLeafBits].load(std::memory_order_acquire);
    if (leaf == nullptr)
    {
        return std::nullopt;
    }
    // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-avoid-unchecked-container-access,cppcoreguidelines-pro-bounds-constant-array-index)
    const uint64_t entry = (*leaf)[page & ((uint64_t{1} << kLeafBits) - 1)].load(std::memory_order_acquire);
    if (entry == 0)
    {
        return std::nullopt;
    }
    return (entry & ~kMapped) + (title & (kPageSize - 1));
}

std::optional<GpuAddressMap::Range> GpuAddressMap::Find(uint64_t title) const
{
    const std::scoped_lock lock(m_mutex);
    const auto found = m_ranges.upper_bound(title);
    if (found == m_ranges.begin())
    {
        return std::nullopt;
    }
    const Range& range = std::prev(found)->second;
    if (title - range.Title >= range.Size)
    {
        return std::nullopt;
    }
    return range;
}

size_t GpuAddressMap::RangeCount() const
{
    const std::scoped_lock lock(m_mutex);
    return m_ranges.size();
}
} // namespace OpenEra::Graphics
