#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

#include "Kernel/ShimGuard.h"

namespace OpenEra::Kernel
{
class ShimRegistry;

// AcpHal.dll's audio memory heap. On the console, audio memory is shared with the CPU and the audio
// processor sees it at 32-bit APU addresses. Here the heap is one block of committed memory, and an
// APU address is a fixed base plus the offset into that block. Signatures follow titles' calls.
namespace Apu
{
using ApuAddress = uint32_t;

// APU address of the heap's first byte, so 0 is never a valid APU address.
constexpr ApuAddress kAddressBase = 0x1000'0000U;

// Commits the heap: cached and non-cached memory share one block. Fails if a heap already exists.
HResult CreateHeap(uint32_t cachedBytes, uint32_t nonCachedBytes) noexcept;
// `alignment` 0 means the default; otherwise a power of two. `apuAddress` is optional. `flags`
// pick the cache mode on the console and are accepted but not used.
HResult Alloc(void** virtualAddress, ApuAddress* apuAddress, uint32_t sizeInBytes, uint32_t alignment,
              uint32_t flags) noexcept;
// Takes back an allocation from Alloc, given its start.
HResult Free(void* virtualAddress) noexcept;
// Whether [virtualAddress, virtualAddress + sizeInBytes) is inside one live allocation.
bool IsVirtualAddressValid(const void* virtualAddress, uint32_t sizeInBytes) noexcept;
// 0 / null for addresses outside the heap.
ApuAddress MapVirtualAddress(const void* virtualAddress) noexcept;
void* MapApuAddress(ApuAddress apuAddress) noexcept;

// Releases the heap and every allocation in it. Titles never do; tests do.
void DestroyHeap() noexcept;
} // namespace Apu

// The rest of AcpHal.dll: the audio processor's contexts and its control object. Nothing is played yet;
// the calls succeed so a title's audio start-up goes on.
namespace AcpHal
{
// What a title asks AcpHalAllocateShapeContexts for, as titles lay it out: a count of contexts of each
// kind, and where the call puts each kind's array.
#pragma pack(push, 1)
struct ShapeContexts
{
    std::array<uint32_t, 6> Counts;
    std::array<void*, 6> Contexts;
};
#pragma pack(pop)
static_assert(sizeof(ShapeContexts) == 0x48);

constexpr uint32_t kShapeContextBytes = 64;
// The most contexts of one kind a call hands out.
constexpr uint32_t kMaxShapeContexts = 4096;

// Each kind's contexts come from the APU heap, zeroed and 64-byte aligned. Fails without a heap.
HResult AllocateShapeContexts(ShapeContexts* contexts) noexcept;
HResult ReleaseShapeContexts(ShapeContexts* contexts) noexcept;
// A control object whose methods succeed. It lives as long as the process.
HResult Create(void** object) noexcept;
} // namespace AcpHal

// xapu.dll: the command queue titles send audio work through. Commands are taken and dropped; no results
// come back.
namespace XApu
{
#pragma pack(push, 1)
struct ConnectOptions
{
    uint32_t Version;
    uint32_t CommandCount;
    uint32_t Reserved;
    uint32_t SharedBytes; // The memory the queue shares with the title, handed back by Connect.
    uint64_t Context;
};
#pragma pack(pop)
static_assert(sizeof(ConnectOptions) == 0x18);

// The most shared memory one connection gets.
constexpr uint32_t kMaxSharedBytes = 64U << 20U;

HResult Connect(const ConnectOptions* options, void** shared, void** connection) noexcept;
HResult Disconnect(void* connection) noexcept;
HResult EnqueueCommand(void* connection, const void* command, uint32_t flags) noexcept;
uint32_t GetResultCount(void* connection, uint32_t flags) noexcept;
HResult DequeueResult(void* connection, void* result) noexcept;
} // namespace XApu

// chad.dll: the audio DSP's streams. Connecting hands back a handle; the other calls succeed and do nothing.
namespace XDsp
{
HResult ConnectWithMaximumStreamLimit(void* owner, uint32_t kind, uint32_t streamLimit, uint32_t blockBytes,
                                      uint32_t flags, void** connection) noexcept;
HResult Disconnect(void* connection) noexcept;
HResult Activate(void* connection, uint64_t first, uint64_t second, uint64_t third) noexcept;
HResult Deactivate(void* connection, uint64_t stream) noexcept;
HResult SubmitCommand(void* command, void* connection) noexcept;
} // namespace XDsp

// AcpHal.dll, xapu.dll and chad.dll: the calls above.
[[nodiscard]] bool RegisterAudioShims(ShimRegistry& shims);
} // namespace OpenEra::Kernel
