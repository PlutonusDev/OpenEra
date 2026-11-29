#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <vector>

namespace OpenEra::Graphics
{
// Console titles use CPU addresses as GPU addresses. This maps those title addresses to desktop GPU
// virtual addresses, in whole 64 KiB pages. Translate is lock-free (two loads, no allocation) so the
// command-list hot path can call it for every address; Map and Unmap take a lock.
class GpuAddressMap
{
public:
    static constexpr unsigned kPageBits = 16;
    static constexpr uint64_t kPageSize = uint64_t{1} << kPageBits;
    // x64 user-mode addresses.
    static constexpr unsigned kAddressBits = 47;

    struct Range
    {
        uint64_t Title = 0;
        uint64_t Size = 0;
        uint64_t Desktop = 0;
    };

    GpuAddressMap();
    ~GpuAddressMap();
    GpuAddressMap(const GpuAddressMap&) = delete;
    GpuAddressMap& operator=(const GpuAddressMap&) = delete;
    GpuAddressMap(GpuAddressMap&&) = delete;
    GpuAddressMap& operator=(GpuAddressMap&&) = delete;

    // Maps [title, title + size) to [desktop, desktop + size). False, mapping nothing, if `title` isn't
    // page-aligned, `desktop` is odd, the range is empty or outside user mode, or it overlaps a mapped
    // page.
    bool Map(uint64_t title, uint64_t size, uint64_t desktop);
    // Unmaps the range that starts at `title`; returns its size, or 0 if none starts there.
    uint64_t Unmap(uint64_t title);

    // The desktop address for a title address in a mapped page.
    [[nodiscard]] std::optional<uint64_t> Translate(uint64_t title) const noexcept;
    // The mapped range containing `title`.
    [[nodiscard]] std::optional<Range> Find(uint64_t title) const;
    [[nodiscard]] size_t RangeCount() const;

private:
    static constexpr unsigned kLeafBits = 16;
    static constexpr unsigned kRootBits = kAddressBits - kPageBits - kLeafBits;
    // Per page: the desktop address of the page's first byte, with bit 0 set; 0 when unmapped.
    using Leaf = std::array<std::atomic<uint64_t>, size_t{1} << kLeafBits>;

    void Fill(uint64_t title, uint64_t size, uint64_t desktop);

    std::vector<std::atomic<Leaf*>> m_root;
    // Leaves are kept until the map goes, so a concurrent Translate never reads a freed one.
    std::vector<std::unique_ptr<Leaf>> m_leaves;
    std::map<uint64_t, Range> m_ranges;
    mutable std::mutex m_mutex;
};
} // namespace OpenEra::Graphics
