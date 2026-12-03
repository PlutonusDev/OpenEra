// Console physical pages and write watch: allocating pages, mapping and aliasing them, and the xmem shims.
#include <array>
#include <atomic>
#include <bit>
#include <cstdint>
#include <cstring>
#include <span>
#include <string_view>

#include <Windows.h>
#include <catch2/catch_test_macros.hpp>

#include "Kernel/MemoryShims.h"
#include "Kernel/PhysicalMemory.h"
#include "Kernel/ShimModule.h"
#include "Loader/ModuleManager.h"

using OpenEra::Kernel::PhysicalMemory;

namespace
{
constexpr uint64_t k64K = PhysicalMemory::kPageBytes;
constexpr uint64_t k2M = k64K * PhysicalMemory::kClusterPages;

uint32_t& Word(void* base, uint64_t offset)
{
    return *std::bit_cast<uint32_t*>(std::bit_cast<uint64_t>(base) + offset);
}

template <typename Function>
Function* XMem(const OpenEra::Kernel::ShimRegistry& shims, std::string_view symbol)
{
    const auto resolved = shims.Resolve("xmem.dll", symbol);
    REQUIRE(resolved.has_value());
    return OpenEra::Kernel::FromShimProc<Function>(resolved->Export->Proc);
}
} // namespace

TEST_CASE("Physical pages come in clusters and are freed back", "[memory][physical]")
{
    if (!PhysicalMemory::Supported())
    {
        SKIP("no placeholders on this system");
    }
    PhysicalMemory physical;
    std::array<uint64_t, 70> pages{};
    // Only whole 2 MiB clusters: 64 of the 70. Numbers are 4 KiB frames, 16 to a page.
    constexpr uint64_t kFrames = PhysicalMemory::kFramesPerPage;
    REQUIRE(physical.Allocate(pages, true) == 64);
    for (size_t index = 1; index < 64; ++index)
    {
        CHECK(pages.at(index) == (index % 32 == 0 ? pages.at(index) : pages.at(index - 1) + kFrames));
    }
    CHECK(pages.front() % (32 * kFrames) == 0);
    CHECK(physical.AllocatedPages() == 64);
    // A number that isn't a page's first frame isn't a page.
    const std::array inside = {pages.front() + 1};
    CHECK_FALSE(physical.Free(inside));
    CHECK(physical.Free(std::span(pages).first(64)));
    CHECK(physical.AllocatedPages() == 0);
    CHECK_FALSE(physical.Free(std::span(pages).first(1))); // Already free.
    CHECK(physical.SectionCount() == 1);                   // Kept for the next allocation.
}

TEST_CASE("Physical pages map at several addresses, and scattered", "[memory][physical]")
{
    if (!PhysicalMemory::Supported())
    {
        SKIP("no placeholders on this system");
    }
    PhysicalMemory physical;
    std::array<uint64_t, 64> pages{};
    REQUIRE(physical.Allocate(pages, true) == 64);
    constexpr uint64_t kSize = 64 * k64K;

    void* const writable = physical.Reserve(kSize, k64K, false, 0);
    void* const readable = physical.Reserve(kSize, k2M, true, 0);
    REQUIRE(writable != nullptr);
    REQUIRE(readable != nullptr);
    CHECK(std::bit_cast<uint64_t>(readable) % k2M == 0);
    CHECK(physical.Owns(std::bit_cast<void*>(std::bit_cast<uint64_t>(writable) + k64K)));

    REQUIRE(physical.Map(writable, 64, pages));
    const std::array clusters = {pages.at(0), pages.at(32)};
    REQUIRE(physical.Map(readable, 2, clusters));
    // Fresh pages are zero; then what's written through one mapping reads back through the other.
    CHECK(Word(readable, 5 * k64K) == 0);
    for (uint64_t page = 0; page < 64; ++page)
    {
        Word(writable, page * k64K) = 0xC0DE'0000U + static_cast<uint32_t>(page);
    }
    for (uint64_t page = 0; page < 64; ++page)
    {
        REQUIRE(Word(readable, page * k64K) == 0xC0DE'0000U + static_cast<uint32_t>(page));
    }
    MEMORY_BASIC_INFORMATION info{};
    REQUIRE(VirtualQuery(readable, &info, sizeof(info)) == sizeof(info));
    CHECK(info.Protect == PAGE_READONLY);

    // Scattered into a new reservation, swapped.
    void* const scatter = physical.Reserve(2 * k64K, k64K, false, 0);
    REQUIRE(scatter != nullptr);
    const std::array<void*, 2> addresses = {std::bit_cast<void*>(std::bit_cast<uint64_t>(scatter) + k64K), scatter};
    const std::array two = {pages.at(0), pages.at(1)};
    REQUIRE(physical.MapScatter(addresses, two));
    CHECK(Word(scatter, 0) == 0xC0DE'0001U);
    CHECK(Word(scatter, k64K) == 0xC0DE'0000U);

    // Page 0 unmaps its entry, as a retail title's page-mapping queue passes it.
    const std::array<void*, 1> second = {addresses.front()};
    const std::array none = {uint64_t{0}};
    REQUIRE(physical.MapScatter(second, none));
    REQUIRE(VirtualQuery(addresses.front(), &info, sizeof(info)) == sizeof(info));
    CHECK(info.State == MEM_RESERVE);
    CHECK(Word(scatter, 0) == 0xC0DE'0001U);
    REQUIRE(physical.MapScatter(second, std::span(two).first(1)));
    CHECK(Word(scatter, k64K) == 0xC0DE'0000U);

    // Unmapping leaves address space again; a misaligned address or an unknown page is refused.
    REQUIRE(physical.Map(scatter, 2, {}));
    REQUIRE(VirtualQuery(scatter, &info, sizeof(info)) == sizeof(info));
    CHECK(info.State == MEM_RESERVE);
    CHECK_FALSE(physical.Map(std::bit_cast<void*>(std::bit_cast<uint64_t>(writable) + 0x1000), 1, pages));
    const std::array unknown = {uint64_t{1}};
    CHECK_FALSE(physical.Map(scatter, 1, unknown));

    // Releasing a reservation unmaps it and frees its address space, however it was split.
    for (void* const reservation : {writable, readable, scatter})
    {
        CHECK(physical.Release(reservation));
        REQUIRE(VirtualQuery(reservation, &info, sizeof(info)) == sizeof(info));
        CHECK(info.State == MEM_FREE);
        CHECK_FALSE(physical.Owns(reservation));
    }
    CHECK(physical.Free(pages));

    // Pages handed out again start zeroed.
    std::array<uint64_t, 32> again{};
    REQUIRE(physical.Allocate(again, true) == 32);
    void* const view = physical.Reserve(k2M, k2M, false, 0);
    REQUIRE(physical.Map(view, 1, again));
    CHECK(Word(view, 0) == 0);
    CHECK(Word(view, 31 * k64K) == 0);
    CHECK(physical.Release(view));
    CHECK(physical.Free(again));
}

TEST_CASE("The xmem shims map physical pages and report writes per 64 KiB page", "[memory][physical]")
{
    if (!PhysicalMemory::Supported())
    {
        SKIP("no placeholders on this system");
    }
    OpenEra::Kernel::ShimRegistry shims;
    REQUIRE(OpenEra::Loader::RegisterLoaderShims(shims));
    auto* const virtualAlloc = XMem<LPVOID WINAPI(LPVOID, SIZE_T, DWORD, ULONG64, DWORD)>(shims, "XMemVirtualAlloc");
    auto* const allocatePages = XMem<BOOL WINAPI(DWORD, ULONG_PTR*, ULONG_PTR*)>(shims, "XMemAllocatePhysicalPages");
    auto* const mapPages = XMem<PVOID WINAPI(PVOID, ULONG_PTR, const ULONG_PTR*)>(shims, "XMemMapPhysicalPages");
    auto* const freePages = XMem<BOOL WINAPI(ULONG_PTR, const ULONG_PTR*)>(shims, "XMemFreePhysicalPages");
    auto* const getWatch =
        XMem<UINT WINAPI(DWORD, PVOID, SIZE_T, PVOID*, ULONG_PTR*, ULONG*)>(shims, "XMemGetWriteWatch");
    auto* const resetWatch = XMem<UINT WINAPI(PVOID, SIZE_T)>(shims, "XMemResetWriteWatch");
    const auto free = shims.Resolve("api-ms-win-core-memory-l1-1-0.dll", "VirtualFree");
    REQUIRE(free.has_value());
    auto* const virtualFree = OpenEra::Kernel::FromShimProc<BOOL WINAPI(LPVOID, SIZE_T, DWORD)>(free->Export->Proc);

    std::array<ULONG_PTR, 2> pages{};
    ULONG_PTR count = pages.size();
    REQUIRE(allocatePages(0, &count, pages.data()) == TRUE);
    REQUIRE(count == 2);
    // A mappable reservation (CPU memory, mappable), 64 KiB pages.
    void* const reservation = virtualAlloc(nullptr, 2 * k64K, 0x2040'2000, 0x21, PAGE_READWRITE);
    REQUIRE(reservation != nullptr);
    CHECK(mapPages(reservation, 2, pages.data()) == reservation);
    Word(reservation, k64K) = 42;
    CHECK(mapPages(reservation, 2, nullptr) == reservation);
    CHECK(virtualFree(reservation, 0, MEM_RELEASE) == TRUE);
    CHECK(freePages(2, pages.data()) == TRUE);

    // Write watch, one address per 64 KiB page written.
    constexpr SIZE_T kSize = 8 * k64K;
    auto* const watched = static_cast<uint8_t*>(
        virtualAlloc(nullptr, kSize, MEM_RESERVE | MEM_COMMIT | 0x2040'0000 | MEM_WRITE_WATCH, 0x1, PAGE_READWRITE));
    REQUIRE(watched != nullptr);
    CHECK(resetWatch(watched, kSize) == 0);
    std::memset(watched, 1, 0x3000); // Three 4 KiB pages in the first 64 KiB page.
    Word(watched, (3 * k64K) + 0x2000) = 2;
    std::array<PVOID, 8> hits{};
    ULONG_PTR found = hits.size();
    ULONG granularity = 0;
    REQUIRE(getWatch(WRITE_WATCH_FLAG_RESET, watched, kSize, hits.data(), &found, &granularity) == 0);
    CHECK(granularity == k64K);
    REQUIRE(found == 2);
    CHECK(hits.at(0) == watched);
    CHECK(hits.at(1) == watched + (3 * k64K));
    found = hits.size();
    REQUIRE(getWatch(0, watched, kSize, hits.data(), &found, &granularity) == 0);
    CHECK(found == 0);
    CHECK(VirtualFree(watched, 0, MEM_RELEASE));
}

namespace
{
// What the hooks below were called with, and the block they hand out.
struct HookCalls
{
    std::atomic<int> Allocs{0};
    std::atomic<int> Frees{0};
    std::array<std::byte, 64> Block{};
};

HookCalls& Hooks() noexcept
{
    static HookCalls calls;
    return calls;
}

PVOID WINAPI HookAlloc(SIZE_T /*size*/, ULONG64 /*attributes*/)
{
    ++Hooks().Allocs;
    return Hooks().Block.data();
}

VOID WINAPI HookFree(PVOID /*address*/, ULONG64 /*attributes*/)
{
    ++Hooks().Frees;
}

const std::array<uint64_t, 2> kHooks = {std::bit_cast<uint64_t>(&HookAlloc), std::bit_cast<uint64_t>(&HookFree)};

uint64_t HooksLookup(const char* symbol) noexcept
{
    return std::string_view(symbol) == "__XMemAllocationHooks__" ? std::bit_cast<uint64_t>(kHooks.data()) : 0;
}
} // namespace

TEST_CASE("XMemAlloc uses the title's allocation hooks, or an aligned default", "[memory]")
{
    OpenEra::Kernel::ShimRegistry shims;
    REQUIRE(OpenEra::Loader::RegisterLoaderShims(shims));
    auto* const allocDefault = XMem<PVOID WINAPI(SIZE_T, ULONG64)>(shims, "XMemAllocDefault");
    auto* const freeDefault = XMem<VOID WINAPI(PVOID, ULONG64)>(shims, "XMemFreeDefault");
    auto* const alloc = XMem<PVOID WINAPI(SIZE_T, ULONG64)>(shims, "XMemAlloc");
    auto* const free = XMem<VOID WINAPI(PVOID, ULONG64)>(shims, "XMemFree");
    auto* const toolsMemory = XMem<BOOL WINAPI()>(shims, "XMemIsToolsMemAvailable");
    CHECK(toolsMemory() == FALSE);

    // The alignment is a power of two in bits 24 to 28 of the attributes.
    constexpr ULONG64 kAligned1K = ULONG64{10} << 24;
    auto* const block = static_cast<std::byte*>(allocDefault(100, kAligned1K));
    REQUIRE(block != nullptr);
    CHECK(std::bit_cast<uint64_t>(block) % 1024 == 0);
    std::memset(block, 0x5A, 100);
    freeDefault(block, kAligned1K);
    CHECK(HeapValidate(GetProcessHeap(), 0, nullptr) != FALSE);

    // Bit 33 asks for an address below 4 GiB.
    constexpr ULONG64 kLow = ULONG64{1} << 33;
    void* const low = allocDefault(0x1000, kLow);
    REQUIRE(low != nullptr);
    CHECK(std::bit_cast<uint64_t>(low) < (uint64_t{1} << 32));
    freeDefault(low, kLow);

    // With the title's hooks exported, XMemAlloc and XMemFree go to them.
    OpenEra::Kernel::SetTitleExportLookup(&HooksLookup);
    CHECK(alloc(32, 0) == Hooks().Block.data());
    free(Hooks().Block.data(), 0);
    CHECK(Hooks().Allocs == 1);
    CHECK(Hooks().Frees == 1);
    OpenEra::Kernel::SetTitleExportLookup(nullptr);
}

TEST_CASE("A title's own placeholder can be split and have physical pages mapped into it", "[memory]")
{
    OpenEra::Kernel::ShimRegistry shims;
    REQUIRE(OpenEra::Loader::RegisterLoaderShims(shims));
    if (!OpenEra::Kernel::PhysicalMemory::Supported())
    {
        SKIP("no placeholders on this system");
    }
    auto* const virtualAlloc = XMem<LPVOID WINAPI(LPVOID, SIZE_T, DWORD, ULONG64, DWORD)>(shims, "XMemVirtualAlloc");
    auto* const allocatePages = XMem<BOOL WINAPI(DWORD, ULONG_PTR*, ULONG_PTR*)>(shims, "XMemAllocatePhysicalPages");
    auto* const mapPages = XMem<PVOID WINAPI(PVOID, ULONG_PTR, const ULONG_PTR*)>(shims, "XMemMapPhysicalPages");
    auto* const freePages = XMem<BOOL WINAPI(ULONG_PTR, const ULONG_PTR*)>(shims, "XMemFreePhysicalPages");
    const auto resolved = shims.Resolve("kernel32.dll", "VirtualFree");
    REQUIRE(resolved.has_value());
    auto* const virtualFree = OpenEra::Kernel::FromShimProc<BOOL WINAPI(LPVOID, SIZE_T, DWORD)>(resolved->Export->Proc);

    // As a retail title reserves its descriptor memory: a placeholder below 4 GiB (MEM_RESERVE |
    // MEM_RESERVE_PLACEHOLDER, CPU, graphics and 32-bit attributes), split with VirtualFree.
    constexpr SIZE_T kPiece = 0x10'0000;
    auto* const base = static_cast<std::byte*>(virtualAlloc(nullptr, 4 * kPiece, 0x42000, 0x7, PAGE_NOACCESS));
    REQUIRE(base != nullptr);
    CHECK(std::bit_cast<uint64_t>(base) + (4 * kPiece) <= (uint64_t{1} << 32));
    REQUIRE(virtualFree(base, kPiece, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER) != FALSE);

    // The piece becomes a reservation pages are mapped into (MEM_REPLACE_PLACEHOLDER, 64 KiB pages, mappable).
    REQUIRE(virtualAlloc(base, kPiece, 0x20406000, 0x27, PAGE_READWRITE) == base);
    std::array<ULONG_PTR, kPiece / 0x1'0000> pages{};
    ULONG_PTR count = pages.size();
    REQUIRE(allocatePages(0, &count, pages.data()) != FALSE);
    REQUIRE(count == pages.size());
    REQUIRE(mapPages(base, count, pages.data()) == base);
    std::memset(base, 0x5A, kPiece);
    CHECK(base[kPiece - 1] == std::byte{0x5A});

    CHECK(mapPages(base, count, nullptr) == base);
    CHECK(freePages(count, pages.data()) != FALSE);
}
