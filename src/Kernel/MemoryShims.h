#pragma once

#include <cstdint>

namespace OpenEra::Kernel
{
class ShimModule;

// Documented VirtualAlloc and VirtualAlloc2 allocation types and protections (Microsoft Learn:
// VirtualAlloc, VirtualAlloc2, Memory Protection Constants).
inline constexpr uint32_t kMemReservePlaceholder = 0x0004'0000;
inline constexpr uint32_t kMemReplacePlaceholder = 0x0000'4000;
inline constexpr uint32_t kKnownAllocationTypes =
    0x0000'1000 /*MEM_COMMIT*/ | 0x0000'2000 /*MEM_RESERVE*/ | 0x0008'0000 /*MEM_RESET*/ |
    0x0100'0000 /*MEM_RESET_UNDO*/ | 0x0010'0000 /*MEM_TOP_DOWN*/ | 0x0020'0000 /*MEM_WRITE_WATCH*/ |
    0x0040'0000 /*MEM_PHYSICAL*/ | 0x2000'0000 /*MEM_LARGE_PAGES*/ | kMemReservePlaceholder | kMemReplacePlaceholder;
inline constexpr uint32_t kKnownProtections = 0x0000'00FF /*PAGE_NOACCESS ... PAGE_EXECUTE_WRITECOPY*/ |
                                              0x0000'0100 /*PAGE_GUARD*/ | 0x0000'0200 /*PAGE_NOCACHE*/ |
                                              0x0000'0400 /*PAGE_WRITECOMBINE*/ | 0x4000'0000 /*PAGE_TARGETS_INVALID*/;

// Console memory flags, from the values a test title's allocations pass:
// - large pages alone ask for 2 MiB pages, and large pages with 0x400000 for 64 KiB pages;
// - GPU access in the protection: 0x1000 read-only, 0x2000 read-write, 0x10000 execute and
//   read-write, with 0x20000 for GPU-coherent and 0x40000 for GPU-uncached memory.
inline constexpr uint32_t kMemCommit = 0x0000'1000;
inline constexpr uint32_t kMemReserve = 0x0000'2000;
inline constexpr uint32_t kLargePages = 0x2000'0000;
inline constexpr uint32_t k64KPages = 0x0040'0000;
inline constexpr uint32_t kWriteCombine = 0x0000'0400;
inline constexpr uint32_t kGpuAccess = 0x0000'1000 | 0x0000'2000 | 0x0001'0000;
inline constexpr uint32_t kGpuProtections = kGpuAccess | 0x0002'0000 | 0x0004'0000;

// XMemVirtualAlloc's allocator attributes, likewise observed: 0x1 for CPU memory, 0x2 for graphics
// memory, 0x4 for graphics memory below 4 GiB, 0x20 for a reservation physical pages are mapped into,
// and a 7 in bits 12-15 for an address below 2^40.
inline constexpr uint64_t kXMemGraphics = 0x2;
inline constexpr uint64_t kXMem32BitAddress = 0x4;
inline constexpr uint64_t kXMemAddressBitsMask = 0xF000;
inline constexpr uint64_t kXMem40BitAddress = 0x7000;
// Reservations physical pages are mapped into (XMemMapPhysicalPages).
inline constexpr uint64_t kXMemMappable = 0x20;

// VirtualAlloc flags split into what desktop Windows documents and the rest.
struct VirtualAllocFlags
{
    uint32_t AllocationType = 0; // Documented MEM_* bits only.
    uint32_t Protection = 0;     // Documented PAGE_* value and modifiers only.
    uint32_t UnknownAllocationType = 0;
    uint32_t UnknownProtection = 0; // Neither documented nor console GPU protection.
    uint64_t Alignment = 0;         // Console page size asked for, or 0.
    bool GpuVisible = false;        // Console GPU protection.
    bool WriteCombined = false;
};

[[nodiscard]] constexpr VirtualAllocFlags SanitizeVirtualAllocFlags(uint32_t allocationType,
                                                                    uint32_t protection) noexcept
{
    VirtualAllocFlags flags{.AllocationType = allocationType & kKnownAllocationTypes,
                            .Protection = protection & kKnownProtections,
                            .UnknownAllocationType = allocationType & ~kKnownAllocationTypes,
                            .UnknownProtection = protection & ~(kKnownProtections | kGpuProtections)};
    if ((allocationType & (kLargePages | k64KPages)) == (kLargePages | k64KPages))
    {
        // Console 64 KiB pages: the normal allocation granularity on the desktop.
        flags.AllocationType &= ~(kLargePages | k64KPages);
        flags.Alignment = 0x1'0000;
    }
    else if ((allocationType & kLargePages) != 0)
    {
        flags.Alignment = 0x20'0000;
    }
    flags.GpuVisible = (protection & kGpuAccess) != 0;
    flags.WriteCombined = (protection & kWriteCombine) != 0;
    return flags;
}

// The address an XMemVirtualAlloc block must end below, or 0 for no limit.
[[nodiscard]] constexpr uint64_t AddressLimit(uint64_t attributes) noexcept
{
    if ((attributes & kXMem32BitAddress) != 0)
    {
        return uint64_t{1} << 32;
    }
    if ((attributes & kXMemAddressBitsMask) == kXMem40BitAddress)
    {
        return uint64_t{1} << 40;
    }
    return 0;
}

// Console graphics memory, which the GPU addresses at the same addresses as the CPU. Graphics
// provides it; until then graphics allocations are plain memory.
struct GraphicsMemory
{
    // Committed, zero-filled memory at `address` (or anywhere if null), aligned to `alignment` and
    // ending below `limit` (if not 0), or null with the last error set.
    void* (*Allocate)(void* address, uint64_t size, uint64_t alignment, uint64_t limit,
                      bool writeCombined) noexcept = nullptr;
    // True if `address` is in graphics memory, with VirtualFree's result in `result`.
    bool (*Free)(void* address, uint64_t size, uint32_t freeType, int& result) noexcept = nullptr;
    // True if `address` is in graphics memory, which stays committed: what was decommitted is cleared.
    bool (*Commit)(void* address, uint64_t size) noexcept = nullptr;
};

void SetGraphicsMemory(GraphicsMemory memory) noexcept;

// The address of an export of the title's executable, or 0 if it has none. The loader provides it, so
// XMemAlloc can find the allocation routines a title exports.
using TitleExportLookup = uint64_t (*)(const char* symbol) noexcept;
void SetTitleExportLookup(TitleExportLookup lookup) noexcept;

// Memory from the title's own allocation routines (__XMemAllocationHooks__), as the console runtime gets
// it for its own objects, so a title can choose where they go. Null if the title exports none or they
// gave none. FreeThroughTitle hands such memory back.
[[nodiscard]] void* AllocateThroughTitle(uint64_t size, uint64_t attributes) noexcept;
void FreeThroughTitle(void* address, uint64_t attributes) noexcept;

// Adds VirtualAlloc and VirtualFree to a kernel32 shim module. Undocumented allocation-type and
// protection bits are reported (ReportPartialShim) and dropped, and a large-page request falls back
// to normal pages when the process lacks the lock-pages privilege, which console titles never have
// to ask for. VirtualFree releases graphics memory. Other memory functions behave as on desktop and
// pass through to the host.
bool AddMemoryExports(ShimModule& kernel32);

// Adds XMemVirtualAlloc to an xmem shim module: VirtualAlloc with allocator attributes before the
// protection. Graphics memory (by attribute or GPU protection) comes from GraphicsMemory, and address
// limits are kept. Also the general allocator: XMemAlloc and XMemFree call the routines the title
// exports as __XMemAllocationHooks__ (its own allocator, which its middleware shares), or the default
// allocator (XMemAllocDefault, XMemFreeDefault) if it exports none.
bool AddXMemExports(ShimModule& xmem);
} // namespace OpenEra::Kernel
