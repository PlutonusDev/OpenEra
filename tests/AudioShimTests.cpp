// AcpHal's audio memory heap, called the way a title calls it.
#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <cstring>
#include <span>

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
    for (const char* name :
         {"ApuCreateHeap", "ApuAlloc", "ApuFree", "ApuIsVirtualAddressValid", "ApuMapVirtualAddress",
          "ApuMapApuAddress", "AcpHalAllocateShapeContexts", "AcpHalReleaseShapeContexts", "AcpHalCreate"})
    {
        CHECK(Exports(shims, "acphal", name));
    }
    for (const char* name :
         {"XApuConnect", "XApuDisconnect", "XApuEnqueueCommand", "XApuGetResultCount", "XApuDequeueResult"})
    {
        CHECK(Exports(shims, "xapu.dll", name));
    }
    for (const char* name :
         {"XDspConnectWithMaximumStreamLimit", "XDspDisconnect", "XDspActivate", "XDspDeactivate", "XDspSubmitCommand"})
    {
        CHECK(Exports(shims, "chad.dll", name));
    }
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

TEST_CASE("AcpHalAllocateShapeContexts hands out zeroed contexts from the APU heap", "[audio]")
{
    AcpHal::ShapeContexts contexts{};
    contexts.Counts.at(4) = 350;
    CHECK(AcpHal::AllocateShapeContexts(&contexts) == kHResultFail); // No heap yet.
    CHECK(contexts.Contexts.at(4) == nullptr);

    const ScopedHeap heap(4 * kMiB, 0x226e00);
    CHECK(AcpHal::AllocateShapeContexts(nullptr) != kHResultOk);
    REQUIRE(AcpHal::AllocateShapeContexts(&contexts) == kHResultOk);
    const void* const kind = contexts.Contexts.at(4);
    REQUIRE(kind != nullptr);
    CHECK(contexts.Contexts.at(0) == nullptr);
    CHECK(std::bit_cast<uintptr_t>(kind) % AcpHal::kShapeContextBytes == 0);
    CHECK(IsVirtualAddressValid(kind, 350 * AcpHal::kShapeContextBytes));
    // A context's APU address maps back to it, as titles use them.
    const auto apu = MapVirtualAddress(kind);
    CHECK(MapApuAddress(apu) == kind);
    const std::span bytes(static_cast<const std::byte*>(kind), size_t{350} * AcpHal::kShapeContextBytes);
    CHECK(std::ranges::all_of(bytes, [](std::byte value) { return value == std::byte{0}; }));

    CHECK(AcpHal::ReleaseShapeContexts(&contexts) == kHResultOk);
    CHECK(contexts.Contexts.at(4) == nullptr);
    CHECK_FALSE(IsVirtualAddressValid(kind, 1));

    contexts.Counts.at(0) = AcpHal::kMaxShapeContexts + 1;
    CHECK(AcpHal::AllocateShapeContexts(&contexts) == kHResultInvalidArgument);
    CHECK(contexts.Contexts.at(4) == nullptr);
}

TEST_CASE("AcpHalCreate's control object succeeds where titles call it", "[audio]")
{
    CHECK(AcpHal::Create(nullptr) != kHResultOk);
    void* object = nullptr;
    REQUIRE(AcpHal::Create(&object) == kHResultOk);
    REQUIRE(object != nullptr);
    using Method = uint64_t (*)(void*, uint64_t, uint64_t, uint64_t, uint64_t) noexcept;
    const auto* const methods = *static_cast<const Method* const*>(object);
    const auto call = [&](size_t slot, uint64_t first, uint64_t second, uint64_t third, uint64_t fourth)
    { return std::span(methods, 8).subspan(slot).front()(object, first, second, third, fourth); };
    const uint32_t value = 0xc0;
    CHECK(call(0, 0x1000, 0x1000, 0, 0) == 0);
    CHECK(call(2, 2, 0xf0f0f0f0, 0xffffffff, std::bit_cast<uint64_t>(&value)) == 0);
    CHECK(call(1, 0, 0, 0, 0) == 0);
    CHECK(call(3, 0, 0, 0, 0) == std::bit_cast<uint32_t>(kHResultNotImplemented));
    CHECK(call(5, 0, 0, 0, 0) == 0);
}

TEST_CASE("XApu connections share memory and take commands", "[audio]")
{
    const XApu::ConnectOptions options{
        .Version = 1, .CommandCount = 256, .Reserved = 2, .SharedBytes = 0x104000, .Context = 0};
    void* shared = nullptr;
    void* connection = nullptr;
    CHECK(XApu::Connect(&options, nullptr, &connection) != kHResultOk);
    REQUIRE(XApu::Connect(&options, &shared, &connection) == kHResultOk);
    REQUIRE(shared != nullptr);
    REQUIRE(connection != nullptr);
    std::memset(shared, 0x5a, options.SharedBytes);

    const std::array<uint32_t, 16> command{1, 7};
    CHECK(XApu::EnqueueCommand(connection, command.data(), 0) == kHResultOk);
    int other = 0;
    CHECK(XApu::EnqueueCommand(&other, command.data(), 0) == kHResultInvalidArgument);
    CHECK(XApu::GetResultCount(connection, 0) == 0);
    std::array<uint32_t, 16> result{};
    CHECK(XApu::DequeueResult(connection, result.data()) != kHResultOk);

    CHECK(XApu::Disconnect(connection) == kHResultOk);
    CHECK(XApu::Disconnect(connection) == kHResultInvalidArgument);
    CHECK(XApu::EnqueueCommand(connection, command.data(), 0) == kHResultInvalidArgument);

    const XApu::ConnectOptions tooBig{
        .Version = 1, .CommandCount = 1, .Reserved = 0, .SharedBytes = XApu::kMaxSharedBytes + 1, .Context = 0};
    CHECK(XApu::Connect(&tooBig, &shared, &connection) == kHResultInvalidArgument);
}

TEST_CASE("XDsp connections hand back a handle the other calls take", "[audio]")
{
    CHECK(XDsp::ConnectWithMaximumStreamLimit(nullptr, 0, 64, 0x80, 1, nullptr) != kHResultOk);
    void* connection = nullptr;
    REQUIRE(XDsp::ConnectWithMaximumStreamLimit(nullptr, 0, 64, 0x80, 1, &connection) == kHResultOk);
    REQUIRE(connection != nullptr);
    std::array<uint32_t, 8> command{};
    CHECK(XDsp::Activate(connection, 0, 0, 0) == kHResultOk);
    CHECK(XDsp::SubmitCommand(command.data(), connection) == kHResultOk);
    CHECK(XDsp::SubmitCommand(nullptr, connection) == kHResultInvalidArgument);
    CHECK(XDsp::Deactivate(connection, 0) == kHResultOk);
    CHECK(XDsp::Activate(command.data(), 0, 0, 0) == kHResultInvalidArgument);
    CHECK(XDsp::Disconnect(connection) == kHResultOk);
}
