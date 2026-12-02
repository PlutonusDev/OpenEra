#include "MemoryShims.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstdint>
#include <format>
#include <span>
#include <string>
#include <string_view>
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

// A commit of graphics memory that's already there (it stays committed): true if graphics memory took it.
bool CommitGraphics(LPVOID address, SIZE_T size, DWORD allocationType) noexcept
{
    auto* const commit = Hooks().Commit.load();
    return commit != nullptr && address != nullptr && (allocationType & kMemCommit) != 0 &&
           (allocationType & kMemReserve) == 0 && commit(address, size);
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
                                 if (CommitGraphics(address, size, flags.AllocationType))
                                 {
                                     return address;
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
            if (CommitGraphics(address, size, flags.AllocationType))
            {
                return address;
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
                // Graphics memory is made GPU-visible as a whole, so only a block reserved and committed at once is.
                const bool whole = (flags.AllocationType & (kMemCommit | kMemReserve)) == (kMemCommit | kMemReserve);
                if (auto* const graphics = Hooks().Allocate.load(); graphics != nullptr && whole)
                {
                    return graphics(address, size, flags.Alignment, limit, flags.WriteCombined);
                }
                ReportPartialShim(StubKind::Win32Import, "xmem", "XMemVirtualAlloc GPU-visible",
                                  whole ? "no graphics memory yet; plain memory"
                                        : "reserved and committed separately; plain memory the GPU can't see");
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
