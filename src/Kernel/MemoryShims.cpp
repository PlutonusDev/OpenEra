#include "MemoryShims.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstdint>
#include <format>
#include <map>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

#include <Windows.h>

#include "Core/Logger.h"
#include "Kernel/PhysicalMemory.h"
#include "Kernel/ShimGuard.h"
#include "Kernel/ShimModule.h"

namespace OpenEra::Kernel
{
namespace
{
using VirtualAlloc2Function = PVOID WINAPI(HANDLE, PVOID, SIZE_T, ULONG, ULONG, MEM_EXTENDED_PARAMETER*, ULONG);

constexpr uint64_t kGranularity = 0x1'0000;

struct GraphicsHooks
{
    std::atomic<decltype(GraphicsMemory::Allocate)> Allocate{nullptr};
    std::atomic<decltype(GraphicsMemory::Free)> Free{nullptr};
    std::atomic<decltype(GraphicsMemory::Commit)> Commit{nullptr};
};

GraphicsHooks& Hooks() noexcept
{
    static GraphicsHooks hooks;
    return hooks;
}

// VirtualAlloc2 (Windows 10 1803+), looked up so older systems still load.
VirtualAlloc2Function* FindVirtualAlloc2() noexcept
{
    const HMODULE kernelBase = GetModuleHandleW(L"kernelbase.dll");
    auto* const proc = kernelBase == nullptr ? nullptr : GetProcAddress(kernelBase, "VirtualAlloc2");
    return std::bit_cast<VirtualAlloc2Function*>(std::bit_cast<uintptr_t>(proc));
}

// VirtualAlloc, through VirtualAlloc2 when the block must be aligned past the allocation granularity
// or end below `limit` and the system picks the address.
// MEM_EXTENDED_PARAMETER is a union by its API definition.
[[gsl::suppress("type.7")]] LPVOID AllocateAt(LPVOID address, SIZE_T size, DWORD allocationType, DWORD protection,
                                              uint64_t alignment, uint64_t limit) noexcept
{
    static VirtualAlloc2Function* const kVirtualAlloc2 = FindVirtualAlloc2();
    // Replacing a placeholder needs its address: without one there's nothing to replace.
    if (address == nullptr)
    {
        allocationType &= ~kMemReplacePlaceholder;
    }
    // Placeholders, which titles split and map pages into, only come from VirtualAlloc2.
    if (kVirtualAlloc2 != nullptr && (allocationType & (kMemReservePlaceholder | kMemReplacePlaceholder)) != 0 &&
        address != nullptr)
    {
        return kVirtualAlloc2(GetCurrentProcess(), address, size, allocationType, protection, nullptr, 0);
    }
    if (address != nullptr || kVirtualAlloc2 == nullptr ||
        (alignment <= kGranularity && limit == 0 && (allocationType & kMemReservePlaceholder) == 0))
    {
        return VirtualAlloc(address, size, allocationType, protection);
    }
    MEM_ADDRESS_REQUIREMENTS requirements{};
    requirements.Alignment = alignment > kGranularity ? alignment : 0;
    requirements.HighestEndingAddress = limit == 0 ? nullptr : std::bit_cast<PVOID>(limit - 1);
    MEM_EXTENDED_PARAMETER parameter{};
    parameter.Type = MemExtendedParameterAddressRequirements;
    parameter.Pointer = &requirements;
    return kVirtualAlloc2(GetCurrentProcess(), nullptr, size, allocationType, protection, &parameter, 1);
}

// Plain memory for sanitized flags. A large-page request falls back to normal pages, keeping the
// large-page alignment titles rely on, when the process lacks the lock-pages privilege.
LPVOID AllocatePlain(LPVOID address, SIZE_T size, const VirtualAllocFlags& flags, uint64_t limit)
{
    LPVOID result = AllocateAt(address, size, flags.AllocationType, flags.Protection, flags.Alignment, limit);
    if (result == nullptr && (flags.AllocationType & kLargePages) != 0 && GetLastError() == ERROR_PRIVILEGE_NOT_HELD)
    {
        static std::atomic<bool> warned{false};
        if (!warned.exchange(true))
        {
            Core::LogWarn("Memory: no lock-pages privilege, so large-page allocations use normal pages");
        }
        result = AllocateAt(address, size, flags.AllocationType & ~kLargePages, flags.Protection,
                            std::max<uint64_t>(flags.Alignment, GetLargePageMinimum()), limit);
    }
    return result;
}

constexpr uint64_t kSmallPage = 0x1000;
// Commits in a graphics reservation become graphics memory in parts of at most this size.
constexpr uint64_t kCommitPart = uint64_t{1} << 30;

constexpr uint64_t RoundUp(uint64_t value, uint64_t alignment) noexcept
{
    return (value + alignment - 1) & ~(alignment - 1);
}

// Placeholders are reserved with no access; what replaced one (or part of it, once decommitted) keeps
// the protection it was committed with.
bool IsPlaceholder(const MEMORY_BASIC_INFORMATION& info) noexcept
{
    return info.State == MEM_RESERVE && info.AllocationProtect == PAGE_NOACCESS;
}

// Graphics memory reserved in one call and committed in later ones, as a retail title does once its
// GPU virtual memory is configured. The reservation is placeholders; a commit replaces the
// placeholders it covers with graphics memory, so what's committed is GPU-visible, and a decommit puts
// whole blocks back. Commits are in whole pages of the reservation's page size.
class GraphicsReservations
{
public:
    void* Reserve(void* address, uint64_t size, uint64_t granularity, uint64_t limit, bool writeCombined)
    {
        const uint64_t bytes = RoundUp(size, granularity);
        void* const base = size == 0 ? nullptr
                                     : AllocateAt(address, bytes, kMemReserve | kMemReservePlaceholder, PAGE_NOACCESS,
                                                  granularity, limit);
        if (base == nullptr)
        {
            return nullptr;
        }
        const std::scoped_lock lock(m_mutex);
        m_reservations.insert_or_assign(std::bit_cast<uint64_t>(base),
                                        Reservation{.Base = std::bit_cast<uint64_t>(base),
                                                    .Size = bytes,
                                                    .Granularity = granularity,
                                                    .WriteCombined = writeCombined});
        Core::LogTrace("Graphics reservation: {} MiB at {}", bytes >> 20, base);
        return base;
    }

    // -1 if `address` isn't in a reservation; otherwise whether it's committed.
    int Commit(void* address, uint64_t size)
    {
        const std::scoped_lock lock(m_mutex);
        const auto at = std::bit_cast<uint64_t>(address);
        const Reservation* const reservation = Find(at);
        if (reservation == nullptr)
        {
            return -1;
        }
        const uint64_t start = at & ~(reservation->Granularity - 1);
        const uint64_t end = RoundUp(at + size, reservation->Granularity);
        if (size == 0 || end > reservation->Base + reservation->Size || end < at)
        {
            SetLastError(ERROR_INVALID_PARAMETER);
            return 0;
        }
        uint64_t run = 0; // Where the placeholders not yet replaced start, or 0.
        for (uint64_t next = start; next < end;)
        {
            MEMORY_BASIC_INFORMATION info{};
            if (VirtualQuery(std::bit_cast<void*>(next), &info, sizeof(info)) == 0)
            {
                return 0;
            }
            const uint64_t to = std::min(end, std::bit_cast<uint64_t>(info.BaseAddress) + info.RegionSize);
            if (IsPlaceholder(info))
            {
                run = run == 0 ? next : run;
                next = to;
                continue;
            }
            if (run != 0 && !CommitPlaceholders(*reservation, run, next))
            {
                return 0;
            }
            run = 0;
            if (info.State == MEM_COMMIT)
            {
                // Graphics memory stays committed; what was decommitted is cleared.
                if (auto* const commit = Hooks().Commit.load(); commit != nullptr)
                {
                    std::ignore = commit(std::bit_cast<void*>(next), to - next);
                }
            }
            else if (VirtualAlloc(std::bit_cast<void*>(next), to - next, MEM_COMMIT, PAGE_READWRITE) == nullptr)
            {
                return 0;
            }
            next = to;
        }
        return run == 0 || CommitPlaceholders(*reservation, run, end) ? 1 : 0;
    }

    // -1 if `address` isn't in a reservation; otherwise VirtualFree's result.
    int Free(void* address, uint64_t size, uint32_t freeType)
    {
        const std::scoped_lock lock(m_mutex);
        const auto at = std::bit_cast<uint64_t>(address);
        const Reservation* const reservation = Find(at);
        if (reservation == nullptr || (freeType & (MEM_RELEASE | MEM_DECOMMIT)) == 0)
        {
            return -1;
        }
        const uint64_t reservationEnd = reservation->Base + reservation->Size;
        if ((freeType & MEM_RELEASE) != 0)
        {
            if (at != reservation->Base || size != 0)
            {
                SetLastError(ERROR_INVALID_PARAMETER);
                return FALSE;
            }
            for (const auto& [base, end] : Allocations(at, reservationEnd, true))
            {
                std::ignore = ReleaseGraphics(base);
                VirtualFree(std::bit_cast<void*>(base), 0, MEM_RELEASE);
            }
            m_reservations.erase(at);
            return TRUE;
        }
        const uint64_t start = at & ~(kSmallPage - 1);
        const uint64_t end = size == 0 ? reservationEnd : RoundUp(at + size, kSmallPage);
        if ((size == 0 && at != reservation->Base) || end > reservationEnd || end < at)
        {
            SetLastError(ERROR_INVALID_PARAMETER);
            return FALSE;
        }
        for (const auto& [base, allocationEnd] : Allocations(start, end, false))
        {
            const uint64_t from = std::max(base, start);
            const uint64_t to = std::min(allocationEnd, end);
            if (from == base && to == allocationEnd)
            {
                // A whole block goes back to a placeholder, to be committed again.
                if (!ReleaseGraphics(base))
                {
                    VirtualFree(std::bit_cast<void*>(base), 0, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER);
                }
                continue;
            }
            int result = FALSE;
            if (auto* const free = Hooks().Free.load();
                free == nullptr || !free(std::bit_cast<void*>(from), to - from, MEM_DECOMMIT, result))
            {
                VirtualFree(std::bit_cast<void*>(from), to - from, MEM_DECOMMIT);
            }
        }
        return TRUE;
    }

private:
    struct Reservation
    {
        uint64_t Base = 0;
        uint64_t Size = 0;
        uint64_t Granularity = 0;
        bool WriteCombined = false;
    };

    struct Extent
    {
        uint64_t Base = 0;
        uint64_t End = 0;
    };

    [[nodiscard]] const Reservation* Find(uint64_t address) const
    {
        const auto found = m_reservations.upper_bound(address);
        if (found == m_reservations.begin())
        {
            return nullptr;
        }
        const Reservation& reservation = std::prev(found)->second;
        return address - reservation.Base < reservation.Size ? &reservation : nullptr;
    }

    // The allocations that overlap [start, end), whole, with the placeholders too if `placeholders`.
    static std::vector<Extent> Allocations(uint64_t start, uint64_t end, bool placeholders)
    {
        std::vector<Extent> found;
        for (uint64_t at = start;;)
        {
            MEMORY_BASIC_INFORMATION info{};
            if (VirtualQuery(std::bit_cast<void*>(at), &info, sizeof(info)) == 0)
            {
                break;
            }
            const auto base = std::bit_cast<uint64_t>(info.AllocationBase);
            const uint64_t next = std::bit_cast<uint64_t>(info.BaseAddress) + info.RegionSize;
            if (!found.empty() && found.back().Base == base)
            {
                found.back().End = next;
            }
            else if (at >= end)
            {
                break;
            }
            else if (info.State != MEM_FREE && (placeholders || !IsPlaceholder(info)))
            {
                found.push_back({.Base = base, .End = next});
            }
            at = next;
        }
        return found;
    }

    // Frees graphics memory at `base` back to a placeholder; false if it isn't graphics memory.
    static bool ReleaseGraphics(uint64_t base) noexcept
    {
        int result = FALSE;
        auto* const free = Hooks().Free.load();
        return free != nullptr && free(std::bit_cast<void*>(base), 0, MEM_RELEASE, result) && result != FALSE;
    }

    // Makes [start, end), all placeholders, one placeholder.
    static bool Isolate(uint64_t start, uint64_t end) noexcept
    {
        uint64_t pieces = 0;
        for (uint64_t at = start; at < end; ++pieces)
        {
            MEMORY_BASIC_INFORMATION info{};
            if (VirtualQuery(std::bit_cast<void*>(at), &info, sizeof(info)) == 0)
            {
                return false;
            }
            const auto base = std::bit_cast<uint64_t>(info.AllocationBase);
            const uint64_t pieceEnd = std::bit_cast<uint64_t>(info.BaseAddress) + info.RegionSize;
            const uint64_t to = std::min(pieceEnd, end);
            if ((at != base || to != pieceEnd) &&
                VirtualFree(std::bit_cast<void*>(at), to - at, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER) == FALSE)
            {
                return false;
            }
            at = to;
        }
        return pieces < 2 ||
               VirtualFree(std::bit_cast<void*>(start), end - start, MEM_RELEASE | MEM_COALESCE_PLACEHOLDERS) != FALSE;
    }

    // Replaces the placeholders in [start, end) with graphics memory, or plain memory if there's none.
    static bool CommitPlaceholders(const Reservation& reservation, uint64_t start, uint64_t end) noexcept
    {
        for (uint64_t part = start; part < end;)
        {
            const uint64_t bytes = std::min(kCommitPart, end - part);
            void* const at = std::bit_cast<void*>(part);
            if (!Isolate(part, part + bytes))
            {
                return false;
            }
            auto* const allocate = Hooks().Allocate.load();
            if (allocate == nullptr ||
                allocate(at, bytes, reservation.Granularity, 0, reservation.WriteCombined) == nullptr)
            {
                ReportPartialShim(StubKind::Win32Import, "xmem", "XMemVirtualAlloc GPU-visible",
                                  "a commit graphics memory couldn't take; plain memory");
                if (AllocateAt(at, bytes, kMemReserve | kMemCommit | kMemReplacePlaceholder, PAGE_READWRITE, 0, 0) ==
                    nullptr)
                {
                    return false;
                }
            }
            part += bytes;
        }
        return true;
    }

    std::mutex m_mutex;
    std::map<uint64_t, Reservation> m_reservations;
};

GraphicsReservations& Reservations()
{
    static GraphicsReservations reservations;
    return reservations;
}

// A commit of graphics memory, which stays committed once it is: -1 if it isn't graphics memory,
// otherwise whether it's committed.
int CommitGraphics(LPVOID address, SIZE_T size, DWORD allocationType)
{
    if (address == nullptr || (allocationType & kMemCommit) == 0 || (allocationType & kMemReserve) != 0)
    {
        return -1;
    }
    if (const int reserved = Reservations().Commit(address, size); reserved != -1)
    {
        return reserved;
    }
    auto* const commit = Hooks().Commit.load();
    return commit != nullptr && commit(address, size) ? 1 : -1;
}

VirtualAllocFlags Sanitize(std::string_view module, std::string_view api, DWORD allocationType, DWORD protection)
{
    const auto flags = SanitizeVirtualAllocFlags(allocationType, protection);
    if (flags.UnknownAllocationType != 0 || flags.UnknownProtection != 0)
    {
        ReportPartialShim(StubKind::Win32Import, module, api,
                          std::format("dropped allocation type {:#x}, protection {:#x}", flags.UnknownAllocationType,
                                      flags.UnknownProtection));
    }
    return flags;
}

LPVOID WINAPI VirtualAllocShim(LPVOID address, SIZE_T size, DWORD allocationType, DWORD protection) noexcept
{
    return GuardShim<LPVOID>("VirtualAlloc", nullptr, nullptr,
                             [=]
                             {
                                 const auto flags = Sanitize("kernel32", "VirtualAlloc", allocationType, protection);
                                 if (const int graphics = CommitGraphics(address, size, flags.AllocationType);
                                     graphics != -1)
                                 {
                                     return graphics != 0 ? address : nullptr;
                                 }
                                 if (flags.GpuVisible)
                                 {
                                     ReportPartialShim(StubKind::Win32Import, "kernel32", "VirtualAlloc GPU-visible",
                                                       "graphics memory comes from XMemVirtualAlloc; plain memory");
                                 }
                                 return AllocatePlain(address, size, flags, 0);
                             });
}

// The trace line's formatting may throw only on a bad format string.
[[gsl::suppress("f.6")]] BOOL WINAPI VirtualFreeShim(LPVOID address, SIZE_T size, DWORD freeType) noexcept
{
    // Reservations physical pages are mapped into are released as a whole.
    const int physical = GuardShim<int>("VirtualFree", FALSE, FALSE,
                                        [=]
                                        {
                                            auto& pages = PhysicalMemory::Instance();
                                            if (!pages.Owns(address))
                                            {
                                                return -1;
                                            }
                                            if ((freeType & MEM_RELEASE) == 0 || size != 0)
                                            {
                                                SetLastError(ERROR_INVALID_PARAMETER);
                                                return FALSE;
                                            }
                                            return pages.Release(address) ? TRUE : FALSE;
                                        });
    if (physical != -1)
    {
        return physical;
    }
    if (const int reserved =
            GuardShim<int>("VirtualFree", FALSE, FALSE, [=] { return Reservations().Free(address, size, freeType); });
        reserved != -1)
    {
        return reserved;
    }
    int result = FALSE;
    if (auto* const graphics = Hooks().Free.load(); graphics != nullptr && graphics(address, size, freeType, result))
    {
        return result;
    }
    const BOOL freed = VirtualFree(address, size, freeType);
    Core::LogTrace("VirtualFree({}, {:#x}, {:#x}) = {} (error {})", address, size, freeType, freed,
                   freed != FALSE ? 0 : GetLastError());
    return freed;
}

LPVOID WINAPI XMemVirtualAllocShim(LPVOID address, SIZE_T size, DWORD allocationType, ULONG64 attributes,
                                   DWORD protection) noexcept
{
    return GuardShim<LPVOID>(
        "XMemVirtualAlloc", nullptr, nullptr,
        [=]
        {
            Core::LogTrace("XMemVirtualAlloc({}, {:#x}, type {:#x}, attributes {:#x}, protection {:#x})", address, size,
                           allocationType, attributes, protection);
            auto flags = Sanitize("xmem", "XMemVirtualAlloc", allocationType, protection);
            if (const int graphics = CommitGraphics(address, size, flags.AllocationType); graphics != -1)
            {
                return graphics != 0 ? address : nullptr;
            }
            const uint64_t limit = AddressLimit(attributes);
            // Address space physical pages are mapped into later: new, or a placeholder of the title's own
            // that it replaces with such a reservation (a retail title does, for its descriptor memory).
            if ((attributes & kXMemMappable) != 0 && (flags.AllocationType & kMemCommit) == 0)
            {
                const uint64_t entryBytes =
                    flags.Alignment > PhysicalMemory::kPageBytes ? flags.Alignment : PhysicalMemory::kPageBytes;
                const bool readOnly = (protection & 0xFF) == PAGE_READONLY;
                if (address == nullptr)
                {
                    return PhysicalMemory::Instance().Reserve(size, entryBytes, readOnly, limit);
                }
                if ((flags.AllocationType & kMemReplacePlaceholder) != 0)
                {
                    return PhysicalMemory::Instance().Adopt(address, size, entryBytes, readOnly);
                }
            }
            if ((attributes & kXMemGraphics) != 0 || flags.GpuVisible)
            {
                constexpr uint32_t kKinds = kMemCommit | kMemReserve | kMemReservePlaceholder | kMemReplacePlaceholder;
                // A commit with no address reserves too.
                const bool whole = (flags.AllocationType & kKinds) == (kMemCommit | kMemReserve) ||
                                   (address == nullptr && (flags.AllocationType & kKinds) == kMemCommit);
                const bool reserve = (flags.AllocationType & kKinds) == kMemReserve;
                auto* const graphics = Hooks().Allocate.load();
                if (graphics != nullptr && whole)
                {
                    return graphics(address, size, flags.Alignment, limit, flags.WriteCombined);
                }
                if (graphics != nullptr && reserve)
                {
                    if (void* const reserved = Reservations().Reserve(
                            address, size, std::max(flags.Alignment, kGranularity), limit, flags.WriteCombined))
                    {
                        return reserved;
                    }
                }
                // A title's own placeholders have physical pages mapped into them, which are GPU-visible.
                if ((flags.AllocationType & kMemReservePlaceholder) != 0)
                {
                    void* const placeholder = AllocatePlain(address, size, flags, limit);
                    if (placeholder != nullptr && address == nullptr)
                    {
                        PhysicalMemory::Instance().AddGraphicsPlaceholder(placeholder, size);
                    }
                    return placeholder;
                }
                ReportPartialShim(StubKind::Win32Import, "xmem", "XMemVirtualAlloc GPU-visible",
                                  graphics == nullptr ? "no graphics memory yet; plain memory"
                                                      : "memory graphics memory couldn't take; plain memory");
                flags.Protection &= ~kWriteCombine;
            }
            return AllocatePlain(address, size, flags, limit);
        });
}
// The console's physical pages (PhysicalMemory), observed called as (flags, &count, pages) with 2 MiB
// clusters asked for by the large-pages bit; count is the array's size in and the pages filled out.
BOOL WINAPI XMemAllocatePhysicalPagesShim(DWORD flags, ULONG_PTR* count, ULONG_PTR* pages) noexcept
{
    return GuardShim<BOOL>("XMemAllocatePhysicalPages", FALSE, FALSE,
                           [=]
                           {
                               if (count == nullptr || pages == nullptr || !PhysicalMemory::Supported())
                               {
                                   SetLastError(ERROR_INVALID_PARAMETER);
                                   return FALSE;
                               }
                               if ((flags & ~kLargePages) != 0)
                               {
                                   ReportPartialShim(StubKind::Win32Import, "xmem", "XMemAllocatePhysicalPages",
                                                     std::format("flags {:#x} not used", flags & ~kLargePages));
                               }
                               const std::span page(pages, *count);
                               const ULONG_PTR asked = *count;
                               *count = PhysicalMemory::Instance().Allocate(page, (flags & kLargePages) != 0);
                               Core::LogTrace("XMemAllocatePhysicalPages({:#x}, {}) = {}", flags, asked, *count);
                               if (*count == 0)
                               {
                                   SetLastError(ERROR_NOT_ENOUGH_MEMORY);
                                   return FALSE;
                               }
                               return TRUE;
                           });
}

BOOL WINAPI XMemFreePhysicalPagesShim(ULONG_PTR count, const ULONG_PTR* pages) noexcept
{
    return GuardShim<BOOL>(
        "XMemFreePhysicalPages", FALSE, FALSE,
        [=] { return pages != nullptr && PhysicalMemory::Instance().Free(std::span(pages, count)) ? TRUE : FALSE; });
}

// (address, count, pages): null pages unmaps. Returns the address, or null.
PVOID WINAPI XMemMapPhysicalPagesShim(PVOID address, ULONG_PTR count, const ULONG_PTR* pages) noexcept
{
    return GuardShim<PVOID>("XMemMapPhysicalPages", nullptr, nullptr,
                            [=]() -> PVOID
                            {
                                const auto list =
                                    pages == nullptr ? std::span<const ULONG_PTR>() : std::span(pages, count);
                                const bool mapped = PhysicalMemory::Instance().Map(address, count, list);
                                Core::LogTrace("XMemMapPhysicalPages({}, {}) = {} (error {})", address, count, mapped,
                                               mapped ? 0 : GetLastError());
                                return mapped ? address : nullptr;
                            });
}

// (addresses, count, pages): pages[i] at addresses[i].
BOOL WINAPI XMemMapPhysicalPagesScatter(PVOID* addresses, ULONG_PTR count, const ULONG_PTR* pages) noexcept
{
    return GuardShim<BOOL>(
        "XMemMapPhysicalPagesScatter", FALSE, FALSE,
        [=]
        {
            if (addresses == nullptr || pages == nullptr)
            {
                SetLastError(ERROR_INVALID_PARAMETER);
                return FALSE;
            }
            return PhysicalMemory::Instance().MapScatter(std::span(addresses, count), std::span(pages, count)) ? TRUE
                                                                                                               : FALSE;
        });
}

// Write watch at the console's 64 KiB page size: observed called like GetWriteWatch (flags, base, size,
// addresses, &count, &granularity), with written addresses reported once per 64 KiB page.
UINT WINAPI XMemGetWriteWatchShim(DWORD flags, PVOID base, SIZE_T size, PVOID* addresses, ULONG_PTR* count,
                                  ULONG* granularity) noexcept
{
    return GuardShim<UINT>("XMemGetWriteWatch", ERROR_INVALID_PARAMETER, ERROR_NOT_ENOUGH_MEMORY,
                           [=]() -> UINT
                           {
                               if (addresses == nullptr || count == nullptr || granularity == nullptr)
                               {
                                   return ERROR_INVALID_PARAMETER;
                               }
                               ULONG_PTR found = (size / 0x1000) + 1;
                               std::vector<PVOID> pages(found);
                               ULONG pageBytes = 0;
                               if (GetWriteWatch(flags, base, size, pages.data(), &found, &pageBytes) != 0)
                               {
                                   return ERROR_INVALID_PARAMETER;
                               }
                               std::vector<PVOID> written;
                               for (const void* const page : std::span(pages).first(found))
                               {
                                   auto* const start =
                                       std::bit_cast<PVOID>(std::bit_cast<uint64_t>(page) & ~(kGranularity - 1));
                                   if (written.empty() || written.back() != start)
                                   {
                                       written.push_back(start);
                                   }
                               }
                               const size_t stored = std::min<size_t>(written.size(), *count);
                               std::ranges::copy(std::span(written).first(stored), addresses);
                               *count = stored;
                               *granularity = ULONG{0x1'0000};
                               return ERROR_SUCCESS;
                           });
}

UINT WINAPI XMemResetWriteWatchShim(PVOID base, SIZE_T size) noexcept
{
    return ResetWriteWatch(base, size);
}
// ---- The general allocator -------------------------------------------------------------------

// XALLOC_ATTRIBUTES (the public GDK reference): the alignment as a power of two in bits 24 to 28, and
// bit 33 for an address below 4 GiB.
constexpr uint32_t kXAllocAlignmentShift = 24;
constexpr uint64_t kXAllocAlignmentMask = 0x1F;
constexpr uint64_t kXAlloc32BitAddress = uint64_t{1} << 33;
// The default allocator's blocks are at least this aligned, which leaves room for the heap block's
// address just below each one.
constexpr uint64_t kXAllocMinimumAlignment = 16;

std::atomic<TitleExportLookup>& ExportLookup() noexcept
{
    static std::atomic<TitleExportLookup> lookup{nullptr};
    return lookup;
}

using XMemAllocRoutine = PVOID WINAPI(SIZE_T, ULONG64);
using XMemFreeRoutine = VOID WINAPI(PVOID, ULONG64);

struct AllocationHooks
{
    XMemAllocRoutine* Alloc = nullptr;
    XMemFreeRoutine* Free = nullptr;
};

// Where the title's __XMemAllocationHooks__ export is, once found.
std::atomic<uint64_t>& FoundHooks() noexcept
{
    static std::atomic<uint64_t> found{0};
    return found;
}

// The routines the title exports as __XMemAllocationHooks__ (two routine pointers), once it's mapped.
AllocationHooks TitleAllocationHooks() noexcept
{
    auto& found = FoundHooks();
    uint64_t at = found.load();
    if (at == 0)
    {
        auto* const lookup = ExportLookup().load();
        at = lookup == nullptr ? 0 : lookup("__XMemAllocationHooks__");
        if (at == 0)
        {
            return {};
        }
        found.store(at);
    }
    const auto routines = *std::bit_cast<const std::array<uint64_t, 2>*>(at);
    return {.Alloc = std::bit_cast<XMemAllocRoutine*>(routines.front()),
            .Free = std::bit_cast<XMemFreeRoutine*>(routines.back())};
}

PVOID WINAPI XMemAllocDefaultShim(SIZE_T size, ULONG64 attributes) noexcept
{
    if ((attributes & kXAlloc32BitAddress) != 0)
    {
        return XMemVirtualAllocShim(nullptr, size, MEM_RESERVE | MEM_COMMIT, kXMem32BitAddress, PAGE_READWRITE);
    }
    const uint64_t alignment = std::max(uint64_t{1} << ((attributes >> kXAllocAlignmentShift) & kXAllocAlignmentMask),
                                        kXAllocMinimumAlignment);
    if (size > SIZE_MAX - alignment)
    {
        return nullptr;
    }
    void* const block = HeapAlloc(GetProcessHeap(), 0, size + alignment);
    if (block == nullptr)
    {
        return nullptr;
    }
    // Aligned past the heap block's start, which is kept just below.
    const uint64_t user = (std::bit_cast<uint64_t>(block) + alignment) & ~(alignment - 1);
    *std::bit_cast<void**>(user - sizeof(void*)) = block;
    return std::bit_cast<PVOID>(user);
}

VOID WINAPI XMemFreeDefaultShim(PVOID address, ULONG64 attributes) noexcept
{
    if (address == nullptr)
    {
        return;
    }
    if ((attributes & kXAlloc32BitAddress) != 0)
    {
        VirtualFree(address, 0, MEM_RELEASE);
        return;
    }
    HeapFree(GetProcessHeap(), 0, *std::bit_cast<void**>(std::bit_cast<uint64_t>(address) - sizeof(void*)));
}

PVOID WINAPI XMemAllocShim(SIZE_T size, ULONG64 attributes) noexcept
{
    const auto hooks = TitleAllocationHooks();
    return hooks.Alloc != nullptr ? hooks.Alloc(size, attributes) : XMemAllocDefaultShim(size, attributes);
}

VOID WINAPI XMemFreeShim(PVOID address, ULONG64 attributes) noexcept
{
    const auto hooks = TitleAllocationHooks();
    if (hooks.Free != nullptr)
    {
        hooks.Free(address, attributes);
        return;
    }
    XMemFreeDefaultShim(address, attributes);
}

// A retail console has no tools memory.
BOOL WINAPI XMemIsToolsMemAvailableShim() noexcept
{
    return FALSE;
}
} // namespace

void SetTitleExportLookup(TitleExportLookup lookup) noexcept
{
    ExportLookup().store(lookup);
    FoundHooks().store(0);
}

void* AllocateThroughTitle(uint64_t size, uint64_t attributes) noexcept
{
    const auto hooks = TitleAllocationHooks();
    return hooks.Alloc != nullptr ? hooks.Alloc(size, attributes) : nullptr;
}

void FreeThroughTitle(void* address, uint64_t attributes) noexcept
{
    if (const auto hooks = TitleAllocationHooks(); hooks.Free != nullptr && address != nullptr)
    {
        hooks.Free(address, attributes);
    }
}

void SetGraphicsMemory(GraphicsMemory memory) noexcept
{
    Hooks().Allocate.store(memory.Allocate);
    Hooks().Free.store(memory.Free);
    Hooks().Commit.store(memory.Commit);
}

bool AddMemoryExports(ShimModule& kernel32)
{
    return kernel32.Export("VirtualAlloc", ToShimProc(&VirtualAllocShim)) &&
           kernel32.Export("VirtualFree", ToShimProc(&VirtualFreeShim));
}

bool AddXMemExports(ShimModule& xmem)
{
    return xmem.Export("XMemVirtualAlloc", ToShimProc(&XMemVirtualAllocShim)) &&
           xmem.Export("XMemAllocatePhysicalPages", ToShimProc(&XMemAllocatePhysicalPagesShim)) &&
           xmem.Export("XMemFreePhysicalPages", ToShimProc(&XMemFreePhysicalPagesShim)) &&
           xmem.Export("XMemMapPhysicalPages", ToShimProc(&XMemMapPhysicalPagesShim)) &&
           xmem.Export("XMemMapPhysicalPagesScatter", ToShimProc(&XMemMapPhysicalPagesScatter)) &&
           xmem.Export("XMemGetWriteWatch", ToShimProc(&XMemGetWriteWatchShim)) &&
           xmem.Export("XMemResetWriteWatch", ToShimProc(&XMemResetWriteWatchShim)) &&
           xmem.Export("XMemAlloc", ToShimProc(&XMemAllocShim)) && xmem.Export("XMemFree", ToShimProc(&XMemFreeShim)) &&
           xmem.Export("XMemAllocDefault", ToShimProc(&XMemAllocDefaultShim)) &&
           xmem.Export("XMemFreeDefault", ToShimProc(&XMemFreeDefaultShim)) &&
           xmem.Export("XMemIsToolsMemAvailable", ToShimProc(&XMemIsToolsMemAvailableShim));
}
} // namespace OpenEra::Kernel
