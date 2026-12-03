#pragma once

#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <vector>

#include "Core/RangeAllocator.h"

namespace OpenEra::Kernel
{
// Console physical pages on desktop Windows. A title allocates page numbers, then maps them into
// reservations, the same page at several addresses if it likes.
// - A page is 64 KiB of a pagefile section. Pages are numbered across sections and handed out by a
//   range allocator, so a 2 MiB cluster is 32 consecutive pages of one section.
// - Titles see a page's number as its first 4 KiB frame, as on the console: a multiple of 16. They
//   keep numbers shifted right by 4 and shift them back, so 64 KiB page numbers would alias.
// - A reservation is a placeholder. Mapping a page there splits off the entry's placeholder and maps a
//   view of the frame into it; unmapping puts the placeholder back.
// - Views keep their section's pages alive, so freeing pages while they're mapped doesn't unmap them.
// - Each section also has a view of its own, which the GPU opens, so what's mapped is GPU-visible (GpuObserver).
// - A title's own graphics placeholder (AddGraphicsPlaceholder) gets a section of its own, as large as it. A
//   page mapped there that isn't mapped anywhere else moves into that section, at its offset in the
//   placeholder, so pages mapped there are one range for the GPU whatever their numbers.
// Thread-safe.
class PhysicalMemory
{
public:
    static constexpr uint64_t kPageBytes = 0x1'0000;
    static constexpr uint64_t kClusterPages = 32; // 2 MiB.
    static constexpr uint64_t kFramesPerPage = kPageBytes / 0x1000;
    // Sections are at most this large: the GPU locks a section's pages all at once when it opens it, which fails
    // for a few GiB at a time.
    static constexpr uint64_t kLargestSectionPages = 0x1000; // 256 MiB.

    // Told about sections and mappings, with this instance's lock held, so the GPU can see the same memory.
    struct GpuObserver
    {
        // A section's own view, `bytes` long, and when it goes (after its mappings).
        void (*SectionAdded)(void* view, uint64_t bytes) noexcept = nullptr;
        void (*SectionRemoved)(void* view) noexcept = nullptr;
        // `bytes` at `address` show the section memory at `backing` in its section's view; null when unmapped.
        void (*Mapped)(uint64_t address, uint64_t bytes, const void* backing) noexcept = nullptr;
    };
    // Tells `observer` about the sections and mappings there are already, then what changes.
    void SetGpuObserver(const GpuObserver& observer);

    // The process-wide instance. Never destroyed: views of its sections may outlive anything.
    [[nodiscard]] static PhysicalMemory& Instance() noexcept;

    // The standard containers may allocate; failing that throws.
    [[gsl::suppress("f.6")]] PhysicalMemory();
    ~PhysicalMemory();
    PhysicalMemory(const PhysicalMemory&) = delete;
    PhysicalMemory& operator=(const PhysicalMemory&) = delete;
    PhysicalMemory(PhysicalMemory&&) = delete;
    PhysicalMemory& operator=(PhysicalMemory&&) = delete;

    // Whether placeholders and section views are available (Windows 10 1803+).
    [[nodiscard]] static bool Supported() noexcept;

    // Fills `pages` with the numbers of zero-filled pages, in runs of kClusterPages consecutive pages when
    // `clusters` is set (then only whole clusters). Returns how many it filled.
    [[nodiscard]] uint64_t Allocate(std::span<uint64_t> pages, bool clusters);
    // Returns pages Allocate gave out. False if any isn't allocated; the others are still freed.
    bool Free(std::span<const uint64_t> pages);

    // Address space pages can be mapped into, `entryBytes` (64 KiB or 2 MiB) per page-array entry,
    // aligned to it and ending below `limit` if not 0. Null with the last error set if it can't be made.
    [[nodiscard]] void* Reserve(uint64_t size, uint64_t entryBytes, bool readOnly, uint64_t limit);
    // Makes the title's own placeholder at `address` (`size` bytes, all of it) such a reservation, in place
    // of replacing it with one. Null with the last error set if it isn't a placeholder of that size.
    [[nodiscard]] void* Adopt(void* address, uint64_t size, uint64_t entryBytes, bool readOnly);
    // Whether `address` is in a reservation.
    [[nodiscard]] bool Owns(const void* address) const;
    // Maps `count` entries from `address`: entry i gets the page run starting at pages[i] (an entry of
    // a 2 MiB reservation takes kClusterPages consecutive pages). Empty `pages` unmaps them instead, and a
    // page number of 0 (never a page's) unmaps its entry.
    bool Map(void* address, uint64_t count, std::span<const uint64_t> pages);
    // Maps pages[i] at addresses[i], each the start of an entry of some reservation; 0 unmaps it.
    bool MapScatter(std::span<void* const> addresses, std::span<const uint64_t> pages);
    // VirtualFree(MEM_RELEASE) of a reservation: unmaps what's mapped and frees the address space.
    bool Release(void* reservation);
    // A placeholder the title reserved for graphics memory, to split and map pages into itself.
    void AddGraphicsPlaceholder(void* base, uint64_t size);

    [[nodiscard]] uint64_t AllocatedPages() const;
    [[nodiscard]] size_t SectionCount() const;

private:
    struct Section;
    struct Region;
    struct Span;
    // Where a page's memory is: its section's, or a span's it moved to.
    struct Backing
    {
        void* Handle = nullptr;
        uint64_t Offset = 0;
        void* View = nullptr; // At the page, in a view of the whole section; null if there's none.
    };

    Section* NewSection(uint64_t pages);
    Section* SectionOf(uint64_t page) const;
    // A title's page number as the page it names, if it names one.
    static std::optional<uint64_t> PageOf(uint64_t number) noexcept;
    static void Zero(Section& section, uint64_t first, uint64_t count) noexcept;
    bool MapEntry(Region& region, uint64_t entry, uint64_t number);
    void UnmapEntry(Region& region, uint64_t entry);
    [[nodiscard]] std::optional<Backing> BackingOf(uint64_t page) const;
    Span* SpanOf(uint64_t address) const;
    // Moves `count` pages from `page` into `span` at `slot`, if none is mapped anywhere.
    void Gather(Span& span, uint64_t slot, uint64_t page, uint64_t count);
    void MoveHome(uint64_t page);
    void DropSpan(uint64_t base);
    void DropFreedSpans();
    void RemoveSection(const Section& section) const noexcept;
    Region* RegionOf(uint64_t address) const;
    // The reservation at `address`, taking in a placeholder the title made and split itself.
    Region* RegionOrPlaceholder(uint64_t address);

    mutable std::mutex m_mutex;
    std::map<uint64_t, std::unique_ptr<Section>> m_sections; // By first page number.
    std::map<uint64_t, std::unique_ptr<Region>> m_regions;   // By base address.
    std::map<uint64_t, std::unique_ptr<Span>> m_spans;       // By base address.
    std::map<uint64_t, uint64_t> m_moved;                    // Page to the span slot it's in, as base + offset.
    std::map<uint64_t, uint32_t> m_mappings;                 // How many times each mapped page is.
    uint64_t m_nextPage = 0x1000;
    uint64_t m_allocated = 0;
    GpuObserver m_observer;
};
} // namespace OpenEra::Kernel
