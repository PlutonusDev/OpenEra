// AcpHal's audio memory heap, called the way a title calls it.
#include <bit>
#include <cstdint>
#include <cstring>

#include <catch2/catch_test_macros.hpp>

#include "Kernel/AudioShims.h"
#include "Kernel/ShimModule.h"

using namespace OpenEra::Kernel;
using namespace OpenEra::Kernel::Apu;

namespace
{
constexpr uint32_t kMiB = 1U << 20U;

// A heap destroyed at the end of the test.
class ScopedHeap
{
public:
    ScopedHeap(uint32_t cached, uint32_t nonCached) { REQUIRE(CreateHeap(cached, nonCached) == kHResultOk); }
    ~ScopedHeap() { DestroyHeap(); }
    ScopedHeap(const ScopedHeap&) = delete;
    ScopedHeap& operator=(const ScopedHeap&) = delete;
    ScopedHeap(ScopedHeap&&) = delete;
    ScopedHeap& operator=(ScopedHeap&&) = delete;
};

bool Exports(const ShimRegistry& shims, const char* module, const char* symbol)
{
    const auto resolution = shims.Resolve(module, symbol);
    return resolution && resolution->Export != nullptr;
}
} // namespace

TEST_CASE("AcpHal exports the heap calls", "[audio]")
{
    ShimRegistry shims;
    REQUIRE(RegisterAudioShims(shims));
    for (const char* name : {"ApuCreateHeap", "ApuAlloc", "ApuFree", "ApuIsVirtualAddressValid", "ApuMapVirtualAddress",
                             "ApuMapApuAddress"})
    {
        CHECK(Exports(shims, "acphal", name));
    }
    CHECK_FALSE(Exports(shims, "AcpHal.dll", "AcpHalCreate"));
}

TEST_CASE("ApuCreateHeap commits one heap", "[audio]")
{
    CHECK(CreateHeap(0, 0) == kHResultInvalidArgument);
    const ScopedHeap heap(4 * kMiB, 0x226e00);
    CHECK(CreateHeap(kMiB, 0) == kHResultFail);
}

TEST_CASE("ApuAlloc fails without a heap", "[audio]")
{
    int local = 0;
    void* memory = &local;
    CHECK(Alloc(&memory, nullptr, 0x100, 0x800, 0) == kHResultFail);
    CHECK(memory == nullptr);
    CHECK_FALSE(IsVirtualAddressValid(&local, 1));
    CHECK(MapVirtualAddress(&local) == 0);
    CHECK(MapApuAddress(kAddressBase) == nullptr);
}

TEST_CASE("ApuAlloc hands out aligned, writable memory with APU addresses", "[audio]")
{
    const ScopedHeap heap(kMiB, 0x226e00);

    void* first = nullptr;
    ApuAddress firstApu = 0;
    REQUIRE(Alloc(&first, &firstApu, 0x222e00, 0x800, 2) == kHResultOk);
    REQUIRE(first != nullptr);
    CHECK(std::bit_cast<uintptr_t>(first) % 0x800 == 0);
    CHECK(firstApu >= kAddressBase);
    std::memset(first, 0xab, 0x222e00);

    void* second = nullptr;
    REQUIRE(Alloc(&second, nullptr, 0x40, 0, 0) == kHResultOk);
    CHECK(second != first);

    CHECK(MapVirtualAddress(first) == firstApu);
    CHECK(MapApuAddress(firstApu) == first);
    CHECK(MapApuAddress(MapVirtualAddress(second)) == second);

    CHECK(IsVirtualAddressValid(first, 0x800));
    CHECK(IsVirtualAddressValid(second, 0x40));
    CHECK_FALSE(IsVirtualAddressValid(second, 0x80000));
    CHECK_FALSE(IsVirtualAddressValid(&heap, 1));

    CHECK(Free(second) == kHResultOk);
    CHECK_FALSE(IsVirtualAddressValid(second, 0x40));
    CHECK(Free(second) == kHResultInvalidArgument);
    CHECK(Free(first) == kHResultOk);
}

TEST_CASE("ApuAlloc checks its arguments and the heap's size", "[audio]")
{
    const ScopedHeap heap(kMiB, 0);
    void* memory = nullptr;
    CHECK(Alloc(nullptr, nullptr, 0x40, 0, 0) != kHResultOk);
    CHECK(Alloc(&memory, nullptr, 0, 0, 0) == kHResultInvalidArgument);
    CHECK(Alloc(&memory, nullptr, 0x40, 3, 0) == kHResultInvalidArgument);
    CHECK(Alloc(&memory, nullptr, 2 * kMiB, 0, 0) == kHResultOutOfMemory);

    // Freed memory is reused.
    REQUIRE(Alloc(&memory, nullptr, kMiB, 0, 0) == kHResultOk);
    void* again = nullptr;
    CHECK(Alloc(&again, nullptr, 0x40, 0, 0) == kHResultOutOfMemory);
    CHECK(Free(memory) == kHResultOk);
    CHECK(Alloc(&again, nullptr, kMiB, 0, 0) == kHResultOk);
}
