#pragma once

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

// AcpHal.dll: the heap calls above.
[[nodiscard]] bool RegisterAudioShims(ShimRegistry& shims);
} // namespace OpenEra::Kernel
