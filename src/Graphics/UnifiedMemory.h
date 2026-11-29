#pragma once

#include <atomic>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <vector>

#include <d3d12.h>
#include <dxgi1_4.h>
#include <wrl/client.h>

#include "Graphics/GpuAddressMap.h"

namespace OpenEra::Graphics
{
// Where a block of unified memory lives on the desktop.
enum class MemoryPool : uint8_t
{
    // CPU-cached system memory the GPU reads and writes over the bus. Both sides stay coherent with
    // only a fence between them, as console GPU-coherent memory is.
    System,
    // Video memory the CPU maps through resizable BAR (a GPU upload heap): write-combined for the CPU,
    // full speed for the GPU. Used for console write-combined memory, which titles fill for the GPU.
    Video,
};

// Console graphics memory on a desktop GPU. On the console the CPU and GPU share one memory and one
// address space: a title allocates GPU-visible memory, writes it through CPU pointers and hands the
// same addresses to the GPU. This allocates such memory so both sides address it, and translates the
// title's addresses to desktop GPU addresses (GpuAddressMap) for the command lists.
//
// Memory comes from D3D12 heaps the CPU maps, so the CPU pointer the title gets and the GPU's buffer
// over the heap are the same pages, and D3D12 frees them only once no resource uses them. A title
// asking for a fixed address gets its own pages opened as a heap instead.
class UnifiedMemory
{
public:
    using DeviceFactory = Microsoft::WRL::ComPtr<ID3D12Device> (*)() noexcept;

    // The process-wide instance, as console graphics memory is. Never destroyed.
    [[nodiscard]] static UnifiedMemory& Instance() noexcept;

    // Allocates the address map's root table; failing that throws.
    [[gsl::suppress("f.6")]] UnifiedMemory();
    ~UnifiedMemory();
    UnifiedMemory(const UnifiedMemory&) = delete;
    UnifiedMemory& operator=(const UnifiedMemory&) = delete;
    UnifiedMemory(UnifiedMemory&&) = delete;
    UnifiedMemory& operator=(UnifiedMemory&&) = delete;

    // Creates the desktop device the first time one is needed: memory may be allocated before the
    // title creates its device, and both must be on the same one.
    void SetDeviceFactory(DeviceFactory factory) noexcept;
    // The device unified memory is on, created with the factory if there's none yet; null if none can be.
    [[nodiscard]] Microsoft::WRL::ComPtr<ID3D12Device> Device();
    // Uses `device` if there's no device yet. Returns whether it's the one in use.
    bool AttachDevice(ID3D12Device& device);

    // Committed, zero-filled memory at `address` (or anywhere if null), aligned to at least
    // `alignment` and ending below `limit` (if not 0), or null with the last error set.
    [[nodiscard]] void* Allocate(void* address, uint64_t size, uint64_t alignment, uint64_t limit,
                                 bool writeCombined) noexcept;
    // VirtualFree for unified memory. False if `address` isn't in it; otherwise `result` is what
    // VirtualFree returns.
    bool Free(void* address, uint64_t size, uint32_t freeType, int& result) noexcept;

    // The desktop GPU address for a title address, if it's in unified memory or an exposed range.
    [[nodiscard]] std::optional<uint64_t> Translate(uint64_t title) const noexcept { return m_map.Translate(title); }

    // A desktop resource at title address `title` in unified memory (the console's placed resource at a
    // GPU address). Buffers share the memory; `offset` is set when the buffer had to be a view into a
    // larger one (it isn't 64 KiB-aligned) and is where it starts in `resource`. Textures are GPU-only.
    HRESULT CreatePlacedResource(uint64_t title, const D3D12_RESOURCE_DESC& desc, D3D12_RESOURCE_STATES state,
                                 const D3D12_CLEAR_VALUE* clear, Microsoft::WRL::ComPtr<ID3D12Resource>& resource,
                                 uint64_t& offset) noexcept;

    // Title addresses for a desktop GPU range outside unified memory (a committed resource), so every
    // GPU address a title sees is in its own address space as on the console: reserved, never committed
    // address space mapped to the range. 0 if it can't be reserved.
    [[nodiscard]] uint64_t Expose(uint64_t desktop, uint64_t size) noexcept;
    void Unexpose(uint64_t title) noexcept;

    struct Statistics
    {
        uint64_t SystemBytes = 0;
        uint64_t VideoBytes = 0;
        uint64_t Allocations = 0;
        // Fixed-address memory freed by the title but still used by its resources.
        uint64_t Retired = 0;
    };
    [[nodiscard]] Statistics Stats() const;
    [[nodiscard]] std::optional<MemoryPool> PoolOf(const void* address) const;

private:
    struct Segment
    {
        uint64_t Title = 0;
        uint64_t Size = 0;
        MemoryPool Pool = MemoryPool::System;
        // Reserved address space standing for a desktop resource (Expose).
        bool Exposed = false;
        // The title's own pages, opened as a heap: freed with VirtualFree once the heap is unused.
        bool Opened = false;
        // Size of each backing buffer but the last.
        uint64_t Piece = 0;
        // Where Title starts in the heap and its first backing buffer (a mapping aligned up).
        uint64_t Skew = 0;
        Microsoft::WRL::ComPtr<ID3D12Heap> Heap;
        // Buffers over the whole heap.
        std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>> Backing;
        // Opened segments: how many desktop resources still use the title's pages (Lease).
        std::shared_ptr<std::atomic<uint32_t>> Users;
    };

    ID3D12Device* DeviceLocked();
    void* AllocateMapped(uint64_t size, uint64_t alignment, MemoryPool pool, bool slack);
    void* AllocateOpened(void* address, uint64_t size, uint64_t alignment, uint64_t limit);
    bool Back(Segment& segment, D3D12_RESOURCE_FLAGS flags);
    bool MapBacking(const Segment& segment);
    void UnmapBacking(const Segment& segment);
    void Release(Segment segment);
    void SweepRetired();
    [[nodiscard]] bool VideoFits(uint64_t size) const;
    [[nodiscard]] const Segment* FindLocked(uint64_t title) const;

    GpuAddressMap m_map;
    mutable std::mutex m_mutex;
    std::map<uint64_t, Segment> m_segments;
    std::vector<Segment> m_retired;
    std::atomic<DeviceFactory> m_factory{nullptr};
    Microsoft::WRL::ComPtr<ID3D12Device> m_device;
    Microsoft::WRL::ComPtr<IDXGIAdapter3> m_adapter;
    uint64_t m_maxBuffer = uint64_t{1} << 32;
    bool m_configured = false;
    bool m_videoPool = false;
    bool m_cachedHeaps = true;
    std::atomic<uint64_t> m_systemBytes{0};
    std::atomic<uint64_t> m_videoBytes{0};
};
} // namespace OpenEra::Graphics
