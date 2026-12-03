#include "PhysicalMemory.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cstring>
#include <iterator>
#include <optional>
#include <utility>

#include <Windows.h>

namespace OpenEra::Kernel
{
namespace
{
using VirtualAlloc2Function = PVOID WINAPI(HANDLE, PVOID, SIZE_T, ULONG, ULONG, MEM_EXTENDED_PARAMETER*, ULONG);
using MapViewOfFile3Function = PVOID WINAPI(HANDLE, HANDLE, PVOID, ULONG64, SIZE_T, ULONG, ULONG,
                                            MEM_EXTENDED_PARAMETER*, ULONG);
using UnmapViewOfFile2Function = BOOL WINAPI(HANDLE, PVOID, ULONG);

template <typename Function>
Function* FindKernelBase(const char* name) noexcept
{
    const HMODULE kernelBase = GetModuleHandleW(L"kernelbase.dll");
    auto* const proc = kernelBase == nullptr ? nullptr : GetProcAddress(kernelBase, name);
    return std::bit_cast<Function*>(std::bit_cast<uintptr_t>(proc));
}

// Looked up so systems before Windows 10 1803 still load.
struct Functions
{
    VirtualAlloc2Function* VirtualAlloc2 = FindKernelBase<VirtualAlloc2Function>("VirtualAlloc2");
    MapViewOfFile3Function* MapViewOfFile3 = FindKernelBase<MapViewOfFile3Function>("MapViewOfFile3");
    UnmapViewOfFile2Function* UnmapViewOfFile2 = FindKernelBase<UnmapViewOfFile2Function>("UnmapViewOfFile2");
};

const Functions& Api() noexcept
{
    static const Functions kFunctions;
    return kFunctions;
}

struct HandleCloser
{
    void operator()(HANDLE handle) const noexcept { CloseHandle(handle); }
};
using UniqueHandle = std::unique_ptr<void, HandleCloser>;

struct ViewUnmapper
{
    void operator()(void* view) const noexcept { UnmapViewOfFile(view); }
};
using UniqueView = std::unique_ptr<void, ViewUnmapper>;

void* At(void* view, uint64_t offset) noexcept
{
    return std::bit_cast<void*>(std::bit_cast<uint64_t>(view) + offset);
}

// Sections are made at least this large, in whole clusters.
constexpr uint64_t kSectionPages = 1024;

enum class EntryState : uint8_t
{
    Unsplit, // Still part of a larger placeholder.
    Placeholder,
    Mapped,
};
} // namespace

struct PhysicalMemory::Section
{
    UniqueHandle Handle;
    // The whole section, for zeroing pages and for the GPU. Null if it couldn't be mapped.
    UniqueView View;
    uint64_t First = 0;
    uint64_t Pages = 0;
    Core::RangeAllocator Free;
    // Page indices from here up have never been handed out, so they're still zero.
    uint64_t HighWater = 0;
};

struct PhysicalMemory::Span
{
    uint64_t Base = 0;
    uint64_t Size = 0;
    // Made the first time a page moves in.
    UniqueHandle Handle;
    UniqueView View;
    std::vector<uint64_t> Slots; // The page in each slot, or 0.
};

struct PhysicalMemory::Region
{
    uint64_t Base = 0;
    uint64_t Size = 0;
    uint64_t EntryBytes = 0;
    bool ReadOnly = false;
    std::vector<EntryState> Entries;
    std::vector<uint64_t> Pages; // The page each mapped entry starts at.
};

// Running out of memory for it ends the process, as it would for any static.
// NOLINTNEXTLINE(bugprone-exception-escape): see above.
[[gsl::suppress("f.6")]] PhysicalMemory& PhysicalMemory::Instance() noexcept
{
    static PhysicalMemory& instance = *std::make_unique<PhysicalMemory>().release();
    return instance;
}

PhysicalMemory::PhysicalMemory() = default;

// Unmapping and freeing address space doesn't throw.
[[gsl::suppress("f.6")]] PhysicalMemory::~PhysicalMemory()
{
    try
    {
        while (!m_regions.empty())
        {
            Release(std::bit_cast<void*>(m_regions.begin()->first));
        }
        const std::scoped_lock lock(m_mutex);
        while (!m_spans.empty())
        {
            DropSpan(m_spans.begin()->first);
        }
        for (const auto& [first, section] : m_sections)
        {
            RemoveSection(*section);
        }
    }
    catch (...) // NOLINT(bugprone-empty-catch): what's left goes with the process.
    {
    }
}

bool PhysicalMemory::Supported() noexcept
{
    const auto& api = Api();
    return api.VirtualAlloc2 != nullptr && api.MapViewOfFile3 != nullptr && api.UnmapViewOfFile2 != nullptr;
}

PhysicalMemory::Section* PhysicalMemory::NewSection(uint64_t pages)
{
    const uint64_t count =
        ((std::min(std::max(pages, kSectionPages), kLargestSectionPages) + kClusterPages - 1) / kClusterPages) *
        kClusterPages;
    // The size goes in as its high and low halves.
    const auto halves = std::bit_cast<std::array<DWORD, 2>>(count * kPageBytes);
    UniqueHandle handle(CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE | SEC_COMMIT, halves.back(),
                                           halves.front(), nullptr));
    if (!handle)
    {
        return nullptr;
    }
    auto section = std::make_unique<Section>();
    section->View.reset(MapViewOfFile(handle.get(), FILE_MAP_WRITE, 0, 0, count * kPageBytes));
    section->Handle = std::move(handle);
    section->First = m_nextPage;
    section->Pages = count;
    section->Free = Core::RangeAllocator(m_nextPage, count);
    m_nextPage += count;
    Section* const added = m_sections.emplace(section->First, std::move(section)).first->second.get();
    if (m_observer.SectionAdded != nullptr && added->View)
    {
        m_observer.SectionAdded(added->View.get(), added->Pages * kPageBytes);
    }
    return added;
}

// Called with the lock held, before the section goes.
void PhysicalMemory::RemoveSection(const Section& section) const noexcept
{
    if (m_observer.SectionRemoved != nullptr && section.View)
    {
        m_observer.SectionRemoved(section.View.get());
    }
}

void PhysicalMemory::SetGpuObserver(const GpuObserver& observer)
{
    const std::scoped_lock lock(m_mutex);
    m_observer = observer;
    for (const auto& [first, section] : m_sections)
    {
        if (m_observer.SectionAdded != nullptr && section->View)
        {
            m_observer.SectionAdded(section->View.get(), section->Pages * kPageBytes);
        }
    }
    for (const auto& [base, span] : m_spans)
    {
        if (m_observer.SectionAdded != nullptr && span->View)
        {
            m_observer.SectionAdded(span->View.get(), span->Size);
        }
    }
    for (const auto& [base, region] : m_regions)
    {
        for (uint64_t entry = 0; entry < region->Entries.size() && m_observer.Mapped != nullptr; ++entry)
        {
            const auto backing =
                region->Entries.at(entry) == EntryState::Mapped ? BackingOf(region->Pages.at(entry)) : std::nullopt;
            if (backing && backing->View != nullptr)
            {
                m_observer.Mapped(base + (entry * region->EntryBytes), region->EntryBytes, backing->View);
            }
        }
    }
}

PhysicalMemory::Section* PhysicalMemory::SectionOf(uint64_t page) const
{
    const auto found = m_sections.upper_bound(page);
    if (found == m_sections.begin())
    {
        return nullptr;
    }
    Section* const section = std::prev(found)->second.get();
    return page - section->First < section->Pages ? section : nullptr;
}

std::optional<uint64_t> PhysicalMemory::PageOf(uint64_t number) noexcept
{
    if (number % kFramesPerPage != 0)
    {
        return std::nullopt;
    }
    return number / kFramesPerPage;
}

// Clears pages that were handed out before, through a view of their own.
void PhysicalMemory::Zero(Section& section, uint64_t first, uint64_t count) noexcept
{
    const uint64_t index = first - section.First;
    if (index < section.HighWater)
    {
        const uint64_t used = std::min(count, section.HighWater - index);
        if (section.View)
        {
            std::memset(At(section.View.get(), index * kPageBytes), 0, used * kPageBytes);
            section.HighWater = std::max(section.HighWater, index + count);
            return;
        }
        const auto offset = std::bit_cast<std::array<DWORD, 2>>(index * kPageBytes);
        if (void* const view =
                MapViewOfFile(section.Handle.get(), FILE_MAP_WRITE, offset.back(), offset.front(), used * kPageBytes))
        {
            std::memset(view, 0, used * kPageBytes);
            UnmapViewOfFile(view);
        }
    }
    section.HighWater = std::max(section.HighWater, index + count);
}

uint64_t PhysicalMemory::Allocate(std::span<uint64_t> pages, bool clusters)
{
    const std::scoped_lock lock(m_mutex);
    const uint64_t run = clusters ? kClusterPages : 1;
    const uint64_t wanted = pages.size() - (pages.size() % run);
    uint64_t filled = 0;
    while (filled < wanted)
    {
        Section* home = nullptr;
        std::optional<uint64_t> first;
        for (const auto& [start, section] : m_sections)
        {
            first = section->Free.Allocate(run, run);
            if (first)
            {
                home = section.get();
                break;
            }
        }
        if (home == nullptr)
        {
            home = NewSection(wanted - filled);
            first = home == nullptr ? std::nullopt : home->Free.Allocate(run, run);
            if (!first)
            {
                break;
            }
        }
        Zero(*home, *first, run);
        for (uint64_t page = 0; page < run; ++page)
        {
            pages.subspan(filled + page).front() = (*first + page) * kFramesPerPage;
        }
        filled += run;
    }
    m_allocated += filled;
    return filled;
}

bool PhysicalMemory::Free(std::span<const uint64_t> pages)
{
    const std::scoped_lock lock(m_mutex);
    bool all = true;
    for (const uint64_t number : pages)
    {
        const auto page = PageOf(number);
        Section* const section = page ? SectionOf(*page) : nullptr;
        if (section == nullptr || !section->Free.Free(page.value_or(0), 1))
        {
            all = false;
            continue;
        }
        --m_allocated;
        // A freed page's memory in a span is free for others.
        if (const auto moved = m_moved.find(*page); moved != m_moved.end())
        {
            if (Span* const span = SpanOf(moved->second))
            {
                span->Slots.at((moved->second - span->Base) / kPageBytes) = 0;
            }
            m_moved.erase(moved);
        }
    }
    // Empty sections go, but one is kept for the next allocation. Mapped views keep their pages alive.
    bool spare = false;
    std::erase_if(m_sections,
                  [this, &spare](const auto& entry) noexcept
                  {
                      if (!entry.second->Free.Empty())
                      {
                          return false;
                      }
                      if (!spare)
                      {
                          spare = true;
                          return false;
                      }
                      RemoveSection(*entry.second);
                      return true;
                  });
    return all;
}

// MEM_EXTENDED_PARAMETER is a union by its API definition.
[[gsl::suppress("type.7")]] void* PhysicalMemory::Reserve(uint64_t size, uint64_t entryBytes, bool readOnly,
                                                          uint64_t limit)
{
    if (!Supported() || size == 0 || (entryBytes != kPageBytes && entryBytes != kPageBytes * kClusterPages))
    {
        SetLastError(ERROR_INVALID_PARAMETER);
        return nullptr;
    }
    const uint64_t bytes = ((size + entryBytes - 1) / entryBytes) * entryBytes;
    MEM_ADDRESS_REQUIREMENTS requirements{};
    requirements.Alignment = entryBytes > kPageBytes ? entryBytes : 0;
    requirements.HighestEndingAddress = limit == 0 ? nullptr : std::bit_cast<void*>(limit - 1);
    MEM_EXTENDED_PARAMETER parameter{};
    parameter.Type = MemExtendedParameterAddressRequirements;
    parameter.Pointer = &requirements;
    const bool placed = requirements.Alignment != 0 || limit != 0;
    void* const base = Api().VirtualAlloc2(GetCurrentProcess(), nullptr, bytes, MEM_RESERVE | MEM_RESERVE_PLACEHOLDER,
                                           PAGE_NOACCESS, placed ? &parameter : nullptr, placed ? 1 : 0);
    if (base == nullptr)
    {
        return nullptr;
    }
    const std::scoped_lock lock(m_mutex);
    auto region = std::make_unique<Region>();
    region->Base = std::bit_cast<uint64_t>(base);
    region->Size = bytes;
    region->EntryBytes = entryBytes;
    region->ReadOnly = readOnly;
    // A one-entry reservation is already that entry's own placeholder.
    region->Entries.assign(bytes / entryBytes, bytes == entryBytes ? EntryState::Placeholder : EntryState::Unsplit);
    m_regions.emplace(region->Base, std::move(region));
    return base;
}

PhysicalMemory::Region* PhysicalMemory::RegionOf(uint64_t address) const
{
    const auto found = m_regions.upper_bound(address);
    if (found == m_regions.begin())
    {
        return nullptr;
    }
    Region* const region = std::prev(found)->second.get();
    return address - region->Base < region->Size ? region : nullptr;
}

void* PhysicalMemory::Adopt(void* address, uint64_t size, uint64_t entryBytes, bool readOnly)
{
    const auto base = std::bit_cast<uint64_t>(address);
    MEMORY_BASIC_INFORMATION info{};
    if (!Supported() || size == 0 || (entryBytes != kPageBytes && entryBytes != kPageBytes * kClusterPages) ||
        base % entryBytes != 0 || size % entryBytes != 0 || VirtualQuery(address, &info, sizeof(info)) == 0 ||
        info.State != MEM_RESERVE || info.AllocationBase != address || info.RegionSize != size)
    {
        SetLastError(ERROR_INVALID_ADDRESS);
        return nullptr;
    }
    const std::scoped_lock lock(m_mutex);
    if (RegionOf(base) != nullptr)
    {
        SetLastError(ERROR_INVALID_ADDRESS);
        return nullptr;
    }
    auto region = std::make_unique<Region>();
    region->Base = base;
    region->Size = size;
    region->EntryBytes = entryBytes;
    region->ReadOnly = readOnly;
    region->Entries.assign(size / entryBytes, size == entryBytes ? EntryState::Placeholder : EntryState::Unsplit);
    m_regions.emplace(base, std::move(region));
    return address;
}

// Titles also reserve placeholders themselves (VirtualAlloc2 with MEM_RESERVE_PLACEHOLDER, through
// XMemVirtualAlloc), split them with VirtualFree and map pages into the pieces: a retail title does for its
// descriptor memory. Such a piece becomes a reservation of 64 KiB entries the first time pages are mapped
// into it. Called with the lock held.
PhysicalMemory::Region* PhysicalMemory::RegionOrPlaceholder(uint64_t address)
{
    if (Region* const region = RegionOf(address))
    {
        return region;
    }
    MEMORY_BASIC_INFORMATION info{};
    if (VirtualQuery(std::bit_cast<void*>(address), &info, sizeof(info)) == 0 || info.State != MEM_RESERVE)
    {
        return nullptr;
    }
    const auto base = std::bit_cast<uint64_t>(info.AllocationBase);
    MEMORY_BASIC_INFORMATION piece{};
    if (VirtualQuery(info.AllocationBase, &piece, sizeof(piece)) == 0 || piece.State != MEM_RESERVE ||
        base % kPageBytes != 0 || piece.RegionSize % kPageBytes != 0)
    {
        return nullptr;
    }
    auto region = std::make_unique<Region>();
    region->Base = base;
    region->Size = piece.RegionSize;
    region->EntryBytes = kPageBytes;
    region->Entries.assign(piece.RegionSize / kPageBytes,
                           piece.RegionSize == kPageBytes ? EntryState::Placeholder : EntryState::Unsplit);
    return m_regions.emplace(base, std::move(region)).first->second.get();
}

bool PhysicalMemory::Owns(const void* address) const
{
    const std::scoped_lock lock(m_mutex);
    return RegionOf(std::bit_cast<uint64_t>(address)) != nullptr;
}

void PhysicalMemory::UnmapEntry(Region& region, uint64_t entry)
{
    if (region.Entries.at(entry) == EntryState::Mapped)
    {
        const uint64_t address = region.Base + (entry * region.EntryBytes);
        for (uint64_t page = 0; page < region.EntryBytes / kPageBytes; ++page)
        {
            if (const auto mapped = m_mappings.find(region.Pages.at(entry) + page);
                mapped != m_mappings.end() && --mapped->second == 0)
            {
                m_mappings.erase(mapped);
            }
        }
        if (m_observer.Mapped != nullptr)
        {
            m_observer.Mapped(address, region.EntryBytes, nullptr);
        }
        Api().UnmapViewOfFile2(GetCurrentProcess(), std::bit_cast<void*>(address), MEM_PRESERVE_PLACEHOLDER);
        region.Entries.at(entry) = EntryState::Placeholder;
    }
}

bool PhysicalMemory::MapEntry(Region& region, uint64_t entry, uint64_t number)
{
    const uint64_t pages = region.EntryBytes / kPageBytes;
    const auto found = PageOf(number);
    const uint64_t page = found.value_or(0);
    const Section* const section = found ? SectionOf(page) : nullptr;
    if (section == nullptr || page + pages > section->First + section->Pages)
    {
        SetLastError(ERROR_INVALID_PARAMETER);
        return false;
    }
    void* const address = std::bit_cast<void*>(region.Base + (entry * region.EntryBytes));
    if (region.Entries.at(entry) == EntryState::Unsplit)
    {
        // Splits the entry's range off the placeholder it's part of; it may be all that's left of it.
        if (VirtualFree(address, region.EntryBytes, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER) == FALSE)
        {
            MEMORY_BASIC_INFORMATION info{};
            if (VirtualQuery(address, &info, sizeof(info)) == 0 || info.AllocationBase != address ||
                info.RegionSize != region.EntryBytes)
            {
                return false;
            }
        }
        region.Entries.at(entry) = EntryState::Placeholder;
    }
    if (Span* const span = SpanOf(std::bit_cast<uint64_t>(address)))
    {
        Gather(*span, (std::bit_cast<uint64_t>(address) - span->Base) / kPageBytes, page, pages);
    }
    // An entry's pages must be one run, wherever they are: pages moved but not mapped go back.
    const auto inOneRun = [this, page, pages]
    {
        const auto first = BackingOf(page);
        for (uint64_t index = 1; first && index < pages; ++index)
        {
            const auto next = BackingOf(page + index);
            if (!next || next->Handle != first->Handle || next->Offset != first->Offset + (index * kPageBytes))
            {
                return false;
            }
        }
        return first.has_value();
    };
    for (uint64_t index = 0; index < pages && !inOneRun(); ++index)
    {
        if (m_moved.contains(page + index) && !m_mappings.contains(page + index))
        {
            MoveHome(page + index);
        }
    }
    const auto backing = BackingOf(page);
    if (!backing || !inOneRun())
    {
        SetLastError(ERROR_INVALID_PARAMETER);
        return false;
    }
    const void* const view =
        Api().MapViewOfFile3(backing->Handle, GetCurrentProcess(), address, backing->Offset, region.EntryBytes,
                             MEM_REPLACE_PLACEHOLDER, region.ReadOnly ? PAGE_READONLY : PAGE_READWRITE, nullptr, 0);
    if (view == nullptr)
    {
        return false;
    }
    region.Entries.at(entry) = EntryState::Mapped;
    region.Pages.resize(region.Entries.size());
    region.Pages.at(entry) = page;
    for (uint64_t index = 0; index < pages; ++index)
    {
        ++m_mappings[page + index];
    }
    if (m_observer.Mapped != nullptr && backing->View != nullptr)
    {
        m_observer.Mapped(std::bit_cast<uint64_t>(address), region.EntryBytes, backing->View);
    }
    return true;
}

std::optional<PhysicalMemory::Backing> PhysicalMemory::BackingOf(uint64_t page) const
{
    if (const auto moved = m_moved.find(page); moved != m_moved.end())
    {
        const Span* const span = SpanOf(moved->second);
        if (span == nullptr)
        {
            return std::nullopt;
        }
        const uint64_t offset = moved->second - span->Base;
        return Backing{.Handle = span->Handle.get(), .Offset = offset, .View = At(span->View.get(), offset)};
    }
    const Section* const section = SectionOf(page);
    if (section == nullptr)
    {
        return std::nullopt;
    }
    const uint64_t offset = (page - section->First) * kPageBytes;
    return Backing{.Handle = section->Handle.get(),
                   .Offset = offset,
                   .View = section->View ? At(section->View.get(), offset) : nullptr};
}

PhysicalMemory::Span* PhysicalMemory::SpanOf(uint64_t address) const
{
    const auto found = m_spans.upper_bound(address);
    if (found == m_spans.begin())
    {
        return nullptr;
    }
    Span* const span = std::prev(found)->second.get();
    return address - span->Base < span->Size ? span : nullptr;
}

void PhysicalMemory::AddGraphicsPlaceholder(void* base, uint64_t size)
{
    const auto at = std::bit_cast<uint64_t>(base);
    if (base == nullptr || size == 0 || at % kPageBytes != 0 || size % kPageBytes != 0)
    {
        return;
    }
    const std::scoped_lock lock(m_mutex);
    DropFreedSpans();
    auto span = std::make_unique<Span>();
    span->Base = at;
    span->Size = size;
    span->Slots.assign(size / kPageBytes, 0);
    m_spans.insert_or_assign(at, std::move(span));
}

// Moves the run only if none of its pages is mapped: a mapped page's memory can't move under it. Pages that were in
// the slots go back to their sections.
void PhysicalMemory::Gather(Span& span, uint64_t slot, uint64_t page, uint64_t count)
{
    if (slot + count > span.Slots.size())
    {
        return;
    }
    for (uint64_t index = 0; index < count; ++index)
    {
        const uint64_t occupant = span.Slots.at(slot + index);
        const auto backing = BackingOf(page + index);
        if (m_mappings.contains(page + index) || (occupant != 0 && m_mappings.contains(occupant)) || !backing ||
            backing->View == nullptr)
        {
            return;
        }
    }
    if (!span.View)
    {
        const auto halves = std::bit_cast<std::array<DWORD, 2>>(span.Size);
        UniqueHandle handle(CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE | SEC_COMMIT,
                                               halves.back(), halves.front(), nullptr));
        UniqueView view(handle ? MapViewOfFile(handle.get(), FILE_MAP_WRITE, 0, 0, span.Size) : nullptr);
        if (!view)
        {
            return;
        }
        span.Handle = std::move(handle);
        span.View = std::move(view);
        if (m_observer.SectionAdded != nullptr)
        {
            m_observer.SectionAdded(span.View.get(), span.Size);
        }
    }
    for (uint64_t index = 0; index < count; ++index)
    {
        const uint64_t moving = page + index;
        const uint64_t occupant = span.Slots.at(slot + index);
        if (occupant == moving)
        {
            continue;
        }
        if (occupant != 0)
        {
            MoveHome(occupant);
        }
        const uint64_t offset = (slot + index) * kPageBytes;
        std::memcpy(At(span.View.get(), offset), BackingOf(moving).value_or(Backing{}).View, kPageBytes);
        if (const auto moved = m_moved.find(moving); moved != m_moved.end())
        {
            if (Span* const from = SpanOf(moved->second))
            {
                from->Slots.at((moved->second - from->Base) / kPageBytes) = 0;
            }
        }
        span.Slots.at(slot + index) = moving;
        m_moved.insert_or_assign(moving, span.Base + offset);
    }
}

// Back to its section, with what it holds.
void PhysicalMemory::MoveHome(uint64_t page)
{
    const auto moved = m_moved.find(page);
    if (moved == m_moved.end())
    {
        return;
    }
    Span* const span = SpanOf(moved->second);
    const Section* const section = SectionOf(page);
    if (span != nullptr)
    {
        const uint64_t offset = moved->second - span->Base;
        if (section != nullptr && section->View)
        {
            std::memcpy(At(section->View.get(), (page - section->First) * kPageBytes), At(span->View.get(), offset),
                        kPageBytes);
        }
        span->Slots.at(offset / kPageBytes) = 0;
    }
    m_moved.erase(moved);
}

void PhysicalMemory::DropSpan(uint64_t base)
{
    const auto found = m_spans.find(base);
    if (found == m_spans.end())
    {
        return;
    }
    for (const uint64_t page : std::vector<uint64_t>(found->second->Slots))
    {
        if (page != 0)
        {
            MoveHome(page);
        }
    }
    if (m_observer.SectionRemoved != nullptr && found->second->View)
    {
        m_observer.SectionRemoved(found->second->View.get());
    }
    m_spans.erase(found);
}

// Spans whose placeholder the title has freed all of.
void PhysicalMemory::DropFreedSpans()
{
    std::vector<uint64_t> freed;
    for (const auto& [base, span] : m_spans)
    {
        MEMORY_BASIC_INFORMATION info{};
        if (VirtualQuery(std::bit_cast<void*>(base), &info, sizeof(info)) != 0 && info.State == MEM_FREE &&
            std::bit_cast<uint64_t>(info.BaseAddress) + info.RegionSize >= base + span->Size)
        {
            freed.push_back(base);
        }
    }
    for (const uint64_t base : freed)
    {
        DropSpan(base);
    }
}

bool PhysicalMemory::Map(void* address, uint64_t count, std::span<const uint64_t> pages)
{
    const std::scoped_lock lock(m_mutex);
    const auto at = std::bit_cast<uint64_t>(address);
    Region* const region = RegionOrPlaceholder(at);
    if (region == nullptr || (at - region->Base) % region->EntryBytes != 0 ||
        count > region->Entries.size() - ((at - region->Base) / region->EntryBytes) ||
        (!pages.empty() && pages.size() < count))
    {
        SetLastError(ERROR_INVALID_PARAMETER);
        return false;
    }
    const uint64_t first = (at - region->Base) / region->EntryBytes;
    for (uint64_t index = 0; index < count; ++index)
    {
        UnmapEntry(*region, first + index);
        if (!pages.empty() && pages.subspan(index).front() != 0 &&
            !MapEntry(*region, first + index, pages.subspan(index).front()))
        {
            return false;
        }
    }
    return true;
}

bool PhysicalMemory::MapScatter(std::span<void* const> addresses, std::span<const uint64_t> pages)
{
    if (pages.size() < addresses.size())
    {
        SetLastError(ERROR_INVALID_PARAMETER);
        return false;
    }
    const std::scoped_lock lock(m_mutex);
    for (size_t index = 0; index < addresses.size(); ++index)
    {
        const auto at = std::bit_cast<uint64_t>(addresses.subspan(index).front());
        Region* const region = RegionOrPlaceholder(at);
        if (region == nullptr || (at - region->Base) % region->EntryBytes != 0)
        {
            SetLastError(ERROR_INVALID_PARAMETER);
            return false;
        }
        const uint64_t entry = (at - region->Base) / region->EntryBytes;
        UnmapEntry(*region, entry);
        if (pages.subspan(index).front() != 0 && !MapEntry(*region, entry, pages.subspan(index).front()))
        {
            return false;
        }
    }
    return true;
}

bool PhysicalMemory::Release(void* reservation)
{
    const std::scoped_lock lock(m_mutex);
    const auto found = m_regions.find(std::bit_cast<uint64_t>(reservation));
    if (found == m_regions.end())
    {
        SetLastError(ERROR_INVALID_ADDRESS);
        return false;
    }
    Region& region = *found->second;
    for (uint64_t entry = 0; entry < region.Entries.size(); ++entry)
    {
        UnmapEntry(region, entry);
    }
    // Each placeholder the reservation was split into is freed on its own.
    for (uint64_t at = region.Base; at < region.Base + region.Size;)
    {
        MEMORY_BASIC_INFORMATION info{};
        if (VirtualQuery(std::bit_cast<void*>(at), &info, sizeof(info)) == 0)
        {
            break;
        }
        const uint64_t next = std::bit_cast<uint64_t>(info.BaseAddress) + info.RegionSize;
        VirtualFree(info.AllocationBase, 0, MEM_RELEASE);
        at = next;
    }
    m_regions.erase(found);
    DropFreedSpans();
    return true;
}

uint64_t PhysicalMemory::AllocatedPages() const
{
    const std::scoped_lock lock(m_mutex);
    return m_allocated;
}

size_t PhysicalMemory::SectionCount() const
{
    const std::scoped_lock lock(m_mutex);
    return m_sections.size();
}
} // namespace OpenEra::Kernel
