#pragma once

#include <atomic>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <utility>
#include <vector>

#include <d3d12.h>
#include <dxgi1_4.h>
#include <wrl/client.h>

#include "Core/RangeAllocator.h"
#include "Graphics/GpuAddressMap.h"
#include "Graphics/ShaderMemory.h"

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
// Blocks are carved out of arenas, so an allocation costs a range-allocator step rather than a new
// D3D12 heap. Blocks larger than an arena shares get one of their own.
// - Mapped arenas are D3D12 heaps the CPU maps, and a block is part of the mapping: CPU-cached heaps
//   for system memory, GPU upload heaps for video memory.
// - Page arenas are the process's own pages, each arena opened once as a D3D12 heap. A block is part
//   of them, so blocks that need an address of their own (a fixed address or an address limit) get
//   pages of their own there. They're also used before there's a device, and for system memory on
//   GPUs without CPU-cached heaps.
class UnifiedMemory
{
public:
    using DeviceFactory = Microsoft::WRL::ComPtr<ID3D12Device> (*)() noexcept;

    // Each shared arena's size, and the largest block that's carved out of one.
    static constexpr uint64_t kArenaBytes = uint64_t{64} << 20;
    static constexpr uint64_t kLargestShared = uint64_t{16} << 20;
    // CPU-visible heaps must be smaller than 4 GiB on some GPUs (#155); larger blocks are made of
    // parts of kSpanPart bytes.
    static constexpr uint64_t kLargestHeap = (uint64_t{4} << 30) - (uint64_t{1} << 16);
    static constexpr uint64_t kSpanPart = uint64_t{2} << 30;

    // The process-wide instance, as console graphics memory is. Never destroyed.
    [[nodiscard]] static UnifiedMemory& Instance() noexcept;

    // Allocates the address map's root table; failing that throws. `spanPart` is the part size for blocks
    // larger than it (smaller only in tests).
    [[gsl::suppress("f.6")]] explicit UnifiedMemory(uint64_t spanPart = kSpanPart);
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
    // `alignment` and ending below `limit` (if not 0), or null with the last error set. A placeholder at
    // `address` is replaced, and is a placeholder again once the memory is freed.
    [[nodiscard]] void* Allocate(void* address, uint64_t size, uint64_t alignment, uint64_t limit,
                                 bool writeCombined) noexcept;
    // VirtualFree for unified memory. False if `address` isn't in it; otherwise `result` is what
    // VirtualFree returns.
    bool Free(void* address, uint64_t size, uint32_t freeType, int& result) noexcept;
    // VirtualAlloc(MEM_COMMIT) of unified memory, which stays committed: what was decommitted is cleared.
    // False if `address` isn't in it.
    bool Commit(void* address, uint64_t size) noexcept;

    // The desktop GPU address for a title address, if it's in unified memory or an exposed range.
    [[nodiscard]] std::optional<uint64_t> Translate(uint64_t title) noexcept
    {
        if (const auto desktop = m_map.Translate(title))
        {
            return desktop;
        }
        return m_closedSections.load(std::memory_order_acquire) != 0 ? OpenAt(title) : std::nullopt;
    }

    // A desktop resource at title address `title` in unified memory (the console's placed resource at a
    // GPU address). Buffers share the memory; `offset` is set when the buffer had to be a view into a
    // larger one (it isn't 64 KiB-aligned) and is where it starts in `resource`. Textures are GPU-only.
    HRESULT CreatePlacedResource(uint64_t title, const D3D12_RESOURCE_DESC& desc, D3D12_RESOURCE_STATES state,
                                 const D3D12_CLEAR_VALUE* clear, Microsoft::WRL::ComPtr<ID3D12Resource>& resource,
                                 uint64_t& offset) noexcept;

    // The backing buffer a title GPU range in unified memory is in, and where in it, for commands that need a
    // resource rather than an address. Nothing if the range isn't all in one backing buffer.
    struct BufferRange
    {
        Microsoft::WRL::ComPtr<ID3D12Resource> Buffer;
        uint64_t Offset = 0;
    };
    [[nodiscard]] std::optional<BufferRange> BufferAt(uint64_t title, uint64_t size);

    // Title addresses for a desktop GPU range outside unified memory (a committed resource), so every
    // GPU address a title sees is in its own address space as on the console: reserved, never committed
    // address space mapped to the range. Resources at the same desktop address (aliased placed resources)
    // share one range, counted, so they share a title address too. 0 if it can't be reserved.
    [[nodiscard]] uint64_t Expose(uint64_t desktop, uint64_t size) noexcept;
    void Unexpose(uint64_t title) noexcept;

    // Console physical pages (Kernel::PhysicalMemory): each section's own view is opened as a heap, and title
    // addresses its pages are mapped at translate to that heap, so they're GPU-visible like unified memory.
    // The GPU locks all of a section's pages in RAM when it opens it, so a section is opened the first time
    // the GPU needs it.
    void AddSection(void* view, uint64_t bytes) noexcept;
    void RemoveSection(void* view) noexcept;
    // `bytes` at `title` now show `backing` in a section's view, or nothing if it's null.
    void MapPhysical(uint64_t title, uint64_t bytes, const void* backing) noexcept;

    struct Statistics
    {
        uint64_t SystemBytes = 0; // In blocks the title holds.
        uint64_t VideoBytes = 0;
        uint64_t Allocations = 0;
        uint64_t Arenas = 0;
        uint64_t ArenaBytes = 0;    // Reserved by arenas, used or not.
        uint64_t PhysicalBytes = 0; // Physical pages mapped where the GPU sees them.
    };
    [[nodiscard]] Statistics Stats() const;
    // Unified memory as recompiled shaders address it, attached to the device unified memory is on.
    [[nodiscard]] ShaderMemory& Shaders() noexcept { return m_shaderMemory; }
    [[nodiscard]] std::optional<MemoryPool> PoolOf(const void* address) const;

private:
    struct Arena;
    struct Block
    {
        uint64_t Title = 0;
        uint64_t Size = 0;
        Arena* Home = nullptr; // Null for an exposed range.
        uint64_t Offset = 0;   // Where the block starts in its arena.
        // A part of a block larger than one heap: the whole block's title address, on every part.
        uint64_t Group = 0;
    };

    ID3D12Device* DeviceLocked();
    // These two may let `lock` go while a new heap is made. `reused` is how much of the block to clear.
    void* AllocatePages(void* address, uint64_t size, uint64_t alignment, uint64_t limit,
                        std::unique_lock<std::mutex>& lock, uint64_t& reused);
    void* AllocateMapped(uint64_t size, uint64_t alignment, MemoryPool pool, std::unique_lock<std::mutex>& lock,
                         uint64_t& reused);
    void* AllocateSpanning(void* address, uint64_t size, uint64_t alignment, uint64_t limit);
    struct PagesFreer
    {
        uint64_t Placeholder = 0; // The pages' size, if they replaced a placeholder and go back to one.
        void operator()(void* pages) const noexcept;
    };
    using UniquePages = std::unique_ptr<void, PagesFreer>;
    Arena* NewPageArena(UniquePages pages, uint64_t size, bool dedicated, std::unique_lock<std::mutex>* lock);
    [[nodiscard]] std::unique_ptr<Arena> MakeMappedArena(ID3D12Device& device, uint64_t size, MemoryPool pool,
                                                         bool dedicated, bool& refused) const;
    bool OpenPages(Arena& arena, ID3D12Device& desktop);
    std::optional<uint64_t> OpenAt(uint64_t title) noexcept;
    bool OpenSectionLocked(Arena& arena);
    Arena* ArenaAt(uint64_t view) const noexcept;
    bool Back(Arena& arena, ID3D12Device& device, D3D12_RESOURCE_FLAGS flags);
    bool MapBlock(const Block& block);
    void UnmapBlock(const Block& block);
    static uint64_t ZeroReused(Arena& arena, uint64_t offset, uint64_t size) noexcept;
    void NoteGrowthLocked();
    void Release(Block block);
    void DestroyArena(Arena& arena);
    [[nodiscard]] bool VideoFits(uint64_t size) const;
    [[nodiscard]] const Block* FindLocked(uint64_t title) const;
    [[nodiscard]] uint64_t ContiguousLocked(const Block& block) const;
    std::vector<std::pair<uint64_t, uint64_t>> TakeDiscardedLocked(uint64_t start, uint64_t end);

    GpuAddressMap m_map;
    ShaderMemory m_shaderMemory;
    mutable std::mutex m_mutex;
    std::map<uint64_t, Block> m_blocks;
    struct Exposure
    {
        uint64_t Title = 0;
        uint64_t Size = 0;
        uint64_t References = 0;
    };
    std::map<uint64_t, Exposure> m_exposures; // By desktop address.
    // Decommitted ranges, start to end, to clear when they're committed again.
    std::map<uint64_t, uint64_t> m_discarded;
    std::vector<std::unique_ptr<Arena>> m_arenas;
    std::atomic<DeviceFactory> m_factory{nullptr};
    Microsoft::WRL::ComPtr<ID3D12Device> m_device;
    Microsoft::WRL::ComPtr<IDXGIAdapter3> m_adapter;
    // Sections with pages mapped that the GPU hasn't opened yet, or tried to.
    std::atomic<uint64_t> m_closedSections{0};
    // Read by heaps made without the lock.
    std::atomic<uint64_t> m_maxBuffer{uint64_t{1} << 36};
    // The held bytes last logged, in GiB.
    uint64_t m_loggedGiB = 0;
    bool m_configured = false;
    bool m_videoPool = false;
    // The process's own pages can be opened as heaps here, and CPU-cached heaps can be made.
    bool m_pageHeaps = true;
    bool m_cachedHeaps = true;
    uint64_t m_spanPart = kSpanPart;
};
} // namespace OpenEra::Graphics
