#include "AudioShims.h"

#include <bit>
#include <cstdint>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <utility>

#include <Windows.h>

#include "Core/RangeAllocator.h"
#include "Kernel/ShimModule.h"
#include "Kernel/StubRegistry.h"

namespace OpenEra::Kernel::Apu
{
namespace
{
constexpr HResult kHResultPointer = std::bit_cast<HResult>(0x8000'4003U);
constexpr uint64_t kDefaultAlignment = 16;
constexpr uint64_t kMaxHeapBytes = 0x1'0000'0000ULL - kAddressBase;

struct VirtualFreeDeleter
{
    void operator()(std::byte* block) const noexcept { VirtualFree(block, 0, MEM_RELEASE); }
};

struct Heap
{
    std::unique_ptr<std::byte, VirtualFreeDeleter> Block;
    uint64_t Size = 0;
    Core::RangeAllocator Free;                // Offsets into Block.
    std::map<uint64_t, uint64_t> Allocations; // Offset -> size.
};

struct State
{
    std::mutex Mutex;
    std::unique_ptr<Heap> Heap;
};

State& Global() noexcept
{
    static State state;
    return state;
}

// Offset of `address` into the heap, if it's inside.
std::optional<uint64_t> OffsetOf(const Heap& heap, const void* address) noexcept
{
    const auto start = std::bit_cast<uintptr_t>(heap.Block.get());
    const auto value = std::bit_cast<uintptr_t>(address);
    if (value < start || value - start >= heap.Size)
    {
        return std::nullopt;
    }
    return value - start;
}

[[gsl::suppress("bounds.1")]] void* AddressAt(const Heap& heap, uint64_t offset) noexcept
{
    return heap.Block.get() + offset; // NOLINT(cppcoreguidelines-pro-bounds-pointer-arithmetic)
}

HResult WINAPI CreateHeapShim(uint32_t cachedBytes, uint32_t nonCachedBytes) noexcept
{
    return CreateHeap(cachedBytes, nonCachedBytes);
}

HResult WINAPI AllocShim(void** virtualAddress, ApuAddress* apuAddress, uint32_t sizeInBytes, uint32_t alignment,
                         uint32_t flags) noexcept
{
    return Alloc(virtualAddress, apuAddress, sizeInBytes, alignment, flags);
}

HResult WINAPI FreeShim(void* virtualAddress) noexcept
{
    return Free(virtualAddress);
}

bool WINAPI IsVirtualAddressValidShim(const void* virtualAddress, uint32_t sizeInBytes) noexcept
{
    return IsVirtualAddressValid(virtualAddress, sizeInBytes);
}

ApuAddress WINAPI MapVirtualAddressShim(const void* virtualAddress) noexcept
{
    return MapVirtualAddress(virtualAddress);
}

void* WINAPI MapApuAddressShim(ApuAddress apuAddress) noexcept
{
    return MapApuAddress(apuAddress);
}
} // namespace

HResult CreateHeap(uint32_t cachedBytes, uint32_t nonCachedBytes) noexcept
{
    return GuardHResult("ApuCreateHeap",
                        [&]
                        {
                            const uint64_t size = uint64_t{cachedBytes} + nonCachedBytes;
                            if (size == 0 || size > kMaxHeapBytes)
                            {
                                return kHResultInvalidArgument;
                            }
                            State& state = Global();
                            const std::scoped_lock lock(state.Mutex);
                            if (state.Heap != nullptr)
                            {
                                ReportPartialShim(StubKind::Win32Import, "AcpHal.dll", "ApuCreateHeap",
                                                  "called again after the heap was created");
                                return kHResultFail;
                            }
                            auto* const block = static_cast<std::byte*>(
                                VirtualAlloc(nullptr, size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
                            if (block == nullptr)
                            {
                                return kHResultOutOfMemory;
                            }
                            auto heap = std::make_unique<Heap>();
                            heap->Block.reset(block);
                            heap->Size = size;
                            heap->Free = Core::RangeAllocator(0, size);
                            state.Heap = std::move(heap);
                            return kHResultOk;
                        });
}

HResult Alloc(void** virtualAddress, ApuAddress* apuAddress, uint32_t sizeInBytes, uint32_t alignment,
              uint32_t /*flags*/) noexcept
{
    return GuardHResult("ApuAlloc",
                        [&]
                        {
                            if (virtualAddress == nullptr)
                            {
                                return kHResultPointer;
                            }
                            *virtualAddress = nullptr;
                            if (apuAddress != nullptr)
                            {
                                *apuAddress = 0;
                            }
                            if (sizeInBytes == 0 || (alignment != 0 && !std::has_single_bit(alignment)))
                            {
                                return kHResultInvalidArgument;
                            }
                            State& state = Global();
                            const std::scoped_lock lock(state.Mutex);
                            if (state.Heap == nullptr)
                            {
                                return kHResultFail;
                            }
                            Heap& heap = *state.Heap;
                            const auto offset =
                                heap.Free.Allocate(sizeInBytes, alignment == 0 ? kDefaultAlignment : alignment);
                            if (!offset)
                            {
                                return kHResultOutOfMemory;
                            }
                            heap.Allocations.emplace(*offset, sizeInBytes);
                            *virtualAddress = AddressAt(heap, *offset);
                            if (apuAddress != nullptr)
                            {
                                *apuAddress = kAddressBase + static_cast<ApuAddress>(*offset);
                            }
                            return kHResultOk;
                        });
}

HResult Free(void* virtualAddress) noexcept
{
    return GuardHResult("ApuFree",
                        [&]
                        {
                            State& state = Global();
                            const std::scoped_lock lock(state.Mutex);
                            if (state.Heap == nullptr)
                            {
                                return kHResultFail;
                            }
                            Heap& heap = *state.Heap;
                            const auto offset = OffsetOf(heap, virtualAddress);
                            const auto allocation = offset ? heap.Allocations.find(*offset) : heap.Allocations.end();
                            if (allocation == heap.Allocations.end())
                            {
                                return kHResultInvalidArgument;
                            }
                            heap.Free.Free(allocation->first, allocation->second);
                            heap.Allocations.erase(allocation);
                            return kHResultOk;
                        });
}

bool IsVirtualAddressValid(const void* virtualAddress, uint32_t sizeInBytes) noexcept
{
    return GuardShim<bool>("ApuIsVirtualAddressValid", false, false,
                           [&]
                           {
                               State& state = Global();
                               const std::scoped_lock lock(state.Mutex);
                               if (state.Heap == nullptr)
                               {
                                   return false;
                               }
                               const Heap& heap = *state.Heap;
                               const auto offset = OffsetOf(heap, virtualAddress);
                               // The allocation starting at or before the offset.
                               const auto after =
                                   offset ? heap.Allocations.upper_bound(*offset) : heap.Allocations.begin();
                               if (after == heap.Allocations.begin())
                               {
                                   return false;
                               }
                               const auto allocation = std::prev(after);
                               return *offset + sizeInBytes <= allocation->first + allocation->second;
                           });
}

ApuAddress MapVirtualAddress(const void* virtualAddress) noexcept
{
    State& state = Global();
    const std::scoped_lock lock(state.Mutex);
    if (state.Heap == nullptr)
    {
        return 0;
    }
    const auto offset = OffsetOf(*state.Heap, virtualAddress);
    return offset ? kAddressBase + static_cast<ApuAddress>(*offset) : 0;
}

void* MapApuAddress(ApuAddress apuAddress) noexcept
{
    State& state = Global();
    const std::scoped_lock lock(state.Mutex);
    if (state.Heap == nullptr || apuAddress < kAddressBase || apuAddress - kAddressBase >= state.Heap->Size)
    {
        return nullptr;
    }
    return AddressAt(*state.Heap, apuAddress - kAddressBase);
}

void DestroyHeap() noexcept
{
    State& state = Global();
    std::unique_ptr<Heap> heap;
    {
        const std::scoped_lock lock(state.Mutex);
        heap = std::move(state.Heap);
    }
}
} // namespace OpenEra::Kernel::Apu

namespace OpenEra::Kernel
{
bool RegisterAudioShims(ShimRegistry& shims)
{
    ShimModule module("AcpHal.dll", StubKind::Win32Import);
    return module.Export("ApuCreateHeap", ToShimProc(&Apu::CreateHeapShim)) &&
           module.Export("ApuAlloc", ToShimProc(&Apu::AllocShim)) &&
           module.Export("ApuFree", ToShimProc(&Apu::FreeShim)) &&
           module.Export("ApuIsVirtualAddressValid", ToShimProc(&Apu::IsVirtualAddressValidShim)) &&
           module.Export("ApuMapVirtualAddress", ToShimProc(&Apu::MapVirtualAddressShim)) &&
           module.Export("ApuMapApuAddress", ToShimProc(&Apu::MapApuAddressShim)) && shims.Register(std::move(module));
}
} // namespace OpenEra::Kernel
