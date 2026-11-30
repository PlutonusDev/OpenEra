// Console physical pages and write watch: allocating pages, mapping and aliasing them, and the xmem shims.
#include <array>
#include <bit>
#include <cstdint>
#include <cstring>
#include <span>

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
    // Only whole 2 MiB clusters: 64 of the 70.
    REQUIRE(physical.Allocate(pages, true) == 64);
    for (size_t index = 1; index < 64; ++index)
    {
        CHECK(pages.at(index) == (index % 32 == 0 ? pages.at(index) : pages.at(index - 1) + 1));
    }
    CHECK(pages.front() % 32 == 0);
    CHECK(physical.AllocatedPages() == 64);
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
