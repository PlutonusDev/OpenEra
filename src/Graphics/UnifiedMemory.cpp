#include "UnifiedMemory.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cstring>
#include <iterator>
#include <memory>
#include <string_view>
#include <tuple>
#include <utility>

#include <Windows.h>
#include <dxgi1_6.h>

#include "Core/Logger.h"
#include "Kernel/ShimGuard.h"
#include "Kernel/StubRegistry.h"

namespace OpenEra::Graphics
{
namespace
{
using Microsoft::WRL::ComPtr;

constexpr uint64_t kPage = GpuAddressMap::kPageSize;
constexpr uint64_t kSmallPage = 0x1000;
constexpr uint64_t kLargePage = uint64_t{2} << 20;
// Backing buffers are split down to this size when the GPU refuses larger ones.
constexpr uint64_t kMinimumBuffer = uint64_t{256} << 20;

constexpr uint64_t RoundUp(uint64_t value, uint64_t alignment) noexcept
{
    return (value + alignment - 1) & ~(alignment - 1);
}

void ReportPartial(std::string_view symbol, std::string_view note) noexcept
{
    Kernel::ReportPartialShim(Kernel::StubKind::Win32Import, "xmem", symbol, note);
}

constexpr D3D12_RESOURCE_DESC BufferDesc(uint64_t width, D3D12_RESOURCE_FLAGS flags) noexcept
{
    return {.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER,
            .Alignment = 0,
            .Width = width,
            .Height = 1,
            .DepthOrArraySize = 1,
            .MipLevels = 1,
            .Format = DXGI_FORMAT_UNKNOWN,
            .SampleDesc = {.Count = 1, .Quality = 0},
            .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
            .Flags = flags};
}

constexpr D3D12_HEAP_PROPERTIES HeapProperties(D3D12_HEAP_TYPE type, D3D12_CPU_PAGE_PROPERTY page,
                                               D3D12_MEMORY_POOL pool) noexcept
{
    return {.Type = type,
            .CPUPageProperty = page,
            .MemoryPoolPreference = pool,
            .CreationNodeMask = 0,
            .VisibleNodeMask = 0};
}

// VirtualAlloc2 (Windows 10 1803+), looked up so older systems still load; without it, system memory
// arenas are mapped heaps.
using VirtualAlloc2Function = PVOID WINAPI(HANDLE, PVOID, SIZE_T, ULONG, ULONG, MEM_EXTENDED_PARAMETER*, ULONG);

VirtualAlloc2Function* FindVirtualAlloc2() noexcept
{
    const HMODULE kernelBase = GetModuleHandleW(L"kernelbase.dll");
    auto* const proc = kernelBase == nullptr ? nullptr : GetProcAddress(kernelBase, "VirtualAlloc2");
    return std::bit_cast<VirtualAlloc2Function*>(std::bit_cast<uintptr_t>(proc));
}

VirtualAlloc2Function* VirtualAlloc2Proc() noexcept
{
    static VirtualAlloc2Function* const kProc = FindVirtualAlloc2();
    return kProc;
}

// VirtualAlloc2 with an address at `address`, or anywhere aligned to `alignment` and ending below
// `limit`. MEM_EXTENDED_PARAMETER is a union by its API definition.
[[gsl::suppress("type.7")]] void* AllocateAt(void* address, uint64_t size, ULONG type, ULONG protection,
                                             uint64_t alignment, uint64_t limit) noexcept
{
    MEM_ADDRESS_REQUIREMENTS requirements{};
    requirements.Alignment = alignment > kPage ? alignment : 0;
    requirements.HighestEndingAddress = limit == 0 ? nullptr : std::bit_cast<void*>(limit - 1);
    MEM_EXTENDED_PARAMETER parameter{};
    parameter.Type = MemExtendedParameterAddressRequirements;
    parameter.Pointer = &requirements;
    const bool placed = address == nullptr && (requirements.Alignment != 0 || limit != 0);
    return VirtualAlloc2Proc()(GetCurrentProcess(), address, size, type, protection, placed ? &parameter : nullptr,
                               placed ? 1 : 0);
}

} // namespace

void UnifiedMemory::PagesFreer::operator()(void* pages) const noexcept
{
    VirtualFree(pages, Placeholder, Placeholder != 0 ? MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER : MEM_RELEASE);
}

struct UnifiedMemory::Arena
{
    // Pages of the process's own, opened as a heap; otherwise a heap the CPU maps. Either way at Mapped.
    // Declared first, so the pages outlive the heap.
    UniquePages Pages;
    MemoryPool Pool = MemoryPool::System;
    uint64_t Mapped = 0;
    uint64_t Size = 0;
    bool Dedicated = false; // Holds one block, and goes with it.
    bool Spanning = false;  // A part of a block larger than one heap: never kept as a spare.
    bool External = false;  // A physical memory section's own view: its blocks are mappings of its pages.
    bool Refused = false;   // A section the GPU couldn't open.
    ComPtr<ID3D12Heap> Heap;
    // Buffers over the whole heap, each Piece bytes but the last.
    std::vector<ComPtr<ID3D12Resource>> Backing;
    uint64_t Piece = 0;
    // Addresses free for blocks.
    Core::RangeAllocator Free;
    // Offsets from here up have never been handed out, so they're still zero.
    uint64_t HighWater = 0;
    uint64_t Blocks = 0;

    // Opened by address (the process's own pages or a section's view) rather than mapped from a heap.
    [[nodiscard]] bool ByAddress() const noexcept { return Pages != nullptr || External; }
};

// Running out of memory for it ends the process, as it would for any static.
// NOLINTNEXTLINE(bugprone-exception-escape): see above.
[[gsl::suppress("f.6")]] UnifiedMemory& UnifiedMemory::Instance() noexcept
{
    // Never destroyed: D3D12 objects can't safely be released while the process exits.
    static UnifiedMemory& instance = *std::make_unique<UnifiedMemory>().release();
    return instance;
}

UnifiedMemory::UnifiedMemory(uint64_t spanPart)
    : m_spanPart(spanPart)
{
}

// Releasing COM objects and freeing pages doesn't throw.
[[gsl::suppress("f.6")]] UnifiedMemory::~UnifiedMemory()
{
    try
    {
        while (!m_blocks.empty())
        {
            const Block block = m_blocks.begin()->second;
            m_blocks.erase(m_blocks.begin());
            Release(block);
        }
        while (!m_arenas.empty())
        {
            DestroyArena(*m_arenas.back());
        }
    }
    catch (...) // NOLINT(bugprone-empty-catch): what's left goes with the process.
    {
    }
}

void UnifiedMemory::SetDeviceFactory(DeviceFactory factory) noexcept
{
    m_factory.store(factory);
}

ComPtr<ID3D12Device> UnifiedMemory::Device()
{
    const std::scoped_lock lock(m_mutex);
    return DeviceLocked();
}

bool UnifiedMemory::AttachDevice(ID3D12Device& device)
{
    const std::scoped_lock lock(m_mutex);
    if (m_device)
    {
        return m_device.Get() == &device;
    }
    m_device = &device;
    std::ignore = DeviceLocked();
    return true;
}

// The device, created if there's none; on first use, its abilities are read and the pages allocated
// before it are opened for it. Called with the lock held.
ID3D12Device* UnifiedMemory::DeviceLocked()
{
    if (!m_device)
    {
        auto* const factory = m_factory.load();
        m_device = factory == nullptr ? nullptr : factory();
        if (!m_device)
        {
            return nullptr;
        }
    }
    if (m_configured)
    {
        return m_device.Get();
    }
    m_configured = true;
    ID3D12Device& device = *m_device.Get();
    if (!m_shaderMemory.Attach(device))
    {
        Core::LogWarn("Unified memory: no page table for recompiled shaders; they read zeros");
    }
    D3D12_FEATURE_DATA_GPU_VIRTUAL_ADDRESS_SUPPORT addresses{};
    if (SUCCEEDED(
            device.CheckFeatureSupport(D3D12_FEATURE_GPU_VIRTUAL_ADDRESS_SUPPORT, &addresses, sizeof(addresses))) &&
        addresses.MaxGPUVirtualAddressBitsPerResource >= 28 && addresses.MaxGPUVirtualAddressBitsPerResource < 36)
    {
        m_maxBuffer = uint64_t{1} << addresses.MaxGPUVirtualAddressBitsPerResource;
    }
    D3D12_FEATURE_DATA_ARCHITECTURE1 architecture{};
    const bool uma =
        SUCCEEDED(device.CheckFeatureSupport(D3D12_FEATURE_ARCHITECTURE1, &architecture, sizeof(architecture))) &&
        architecture.UMA != FALSE;
    D3D12_FEATURE_DATA_D3D12_OPTIONS16 options{};
    const bool rebar =
        SUCCEEDED(device.CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS16, &options, sizeof(options))) &&
        options.GPUUploadHeapSupported != FALSE;
    // On a GPU that shares system memory, system memory is already its own memory.
    m_videoPool = rebar && !uma;
    ComPtr<IDXGIFactory4> factory;
    if (m_videoPool && SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))))
    {
        std::ignore = factory->EnumAdapterByLuid(device.GetAdapterLuid(), IID_PPV_ARGS(&m_adapter));
    }
    ComPtr<ID3D12Device3> device3;
    m_pageHeaps = m_pageHeaps && VirtualAlloc2Proc() != nullptr && SUCCEEDED(m_device.As(&device3));
    Core::LogInfo("Unified memory: {}; write-combined memory in {}",
                  uma ? "the GPU shares system memory" : "system memory shared with the GPU over the bus",
                  m_videoPool ? "video memory (resizable BAR)" : "system memory too");

    // Pages allocated before the device are opened for it now.
    for (const auto& arena : m_arenas)
    {
        if (arena->Pages != nullptr && !arena->Heap && !OpenPages(*arena, device))
        {
            ReportPartial("XMemVirtualAlloc GPU-visible", "memory the GPU couldn't open; plain memory");
        }
    }
    for (const auto& [title, block] : m_blocks)
    {
        if (block.Home != nullptr && block.Home->ByAddress() && block.Home->Heap)
        {
            std::ignore = MapBlock(block);
        }
    }
    return m_device.Get();
}

void* UnifiedMemory::Allocate(void* address, uint64_t size, uint64_t alignment, uint64_t limit,
                              bool writeCombined) noexcept
{
    if (size == 0)
    {
        SetLastError(ERROR_INVALID_PARAMETER);
        return nullptr;
    }
    try
    {
        std::unique_lock lock(m_mutex);
        // Whole pages, as console graphics memory is.
        const uint64_t bytes = RoundUp(size, kPage);
        const uint64_t aligned = std::max(alignment, kPage);
        std::ignore = DeviceLocked();
        m_pageHeaps = m_pageHeaps && VirtualAlloc2Proc() != nullptr;
        void* memory = nullptr;
        // Memory handed out before is cleared once the lock is let go: the block is the caller's already.
        uint64_t reused = 0;
        // A mapping goes wherever D3D12 puts it, so only blocks that may go anywhere can be in one.
        const bool anywhere = address == nullptr && limit == 0;
        if (writeCombined && m_videoPool && anywhere)
        {
            memory = AllocateMapped(bytes, aligned, MemoryPool::Video, lock, reused);
        }
        // CPU-cached heaps give the GPU about twice the read bandwidth of the process's own pages, so
        // those are only for blocks that need an address of their own, or come before the device.
        if (memory == nullptr && m_cachedHeaps && anywhere && m_device)
        {
            memory = AllocateMapped(bytes, aligned, MemoryPool::System, lock, reused);
        }
        if (memory == nullptr && m_pageHeaps)
        {
            memory = AllocatePages(address, bytes, aligned, limit, lock, reused);
        }
        if (memory == nullptr && !m_pageHeaps && !m_cachedHeaps && VirtualAlloc2Proc() != nullptr)
        {
            ReportPartial("XMemVirtualAlloc GPU-visible", "no memory both the CPU and GPU see here; plain memory");
            return AllocateAt(address, bytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE, aligned, limit);
        }
        if (const Block* const block = memory == nullptr ? nullptr : FindLocked(std::bit_cast<uint64_t>(memory)))
        {
            Core::LogTrace("Unified memory: {} KiB at {}, {} memory{}", bytes >> 10, memory,
                           block->Home->Pool == MemoryPool::Video ? "video" : "system",
                           block->Home->Dedicated ? "" : " (shared arena)");
            NoteGrowthLocked();
        }
        lock.unlock();
        if (memory != nullptr && reused != 0)
        {
            std::memset(memory, 0, reused);
        }
        return memory;
    }
    catch (...)
    {
        SetLastError(ERROR_NOT_ENOUGH_MEMORY);
        return nullptr;
    }
}

// An arena of the process's own pages, opened as a heap once there's a device. Null if this GPU can't
// open them; the pages go with it. With `lock`, the GPU opens them with it let go: it locks the pages,
// which takes a while for a large arena, and the arena isn't anyone else's until it's added.
UnifiedMemory::Arena* UnifiedMemory::NewPageArena(UniquePages pages, uint64_t size, bool dedicated,
                                                  std::unique_lock<std::mutex>* lock)
{
    auto arena = std::make_unique<Arena>();
    arena->Mapped = std::bit_cast<uint64_t>(pages.get());
    arena->Pages = std::move(pages);
    arena->Size = size;
    arena->Dedicated = dedicated;
    arena->Free = Core::RangeAllocator(arena->Mapped, size);
    if (const ComPtr<ID3D12Device> device = m_device)
    {
        if (lock != nullptr)
        {
            lock->unlock();
        }
        const bool opened = OpenPages(*arena, *device.Get());
        if (lock != nullptr)
        {
            lock->lock();
        }
        if (!opened && m_arenas.empty())
        {
            m_pageHeaps = false; // This GPU can't open them: system memory arenas are mapped heaps.
            return nullptr;
        }
        if (!opened)
        {
            ReportPartial("XMemVirtualAlloc GPU-visible", "memory the GPU couldn't open; plain memory");
        }
    }
    return m_arenas.emplace_back(std::move(arena)).get();
}

// Pages opened with OpenExistingHeapFromFileMapping (a pagefile section) keep their commit charge
// after the process exits, so arenas are the process's own pages, opened by address. A section's own
// view, opened the same way, doesn't. Touches only `arena` and m_maxBuffer, so it can run unlocked.
bool UnifiedMemory::OpenPages(Arena& arena, ID3D12Device& desktop)
{
    ComPtr<ID3D12Device3> device;
    HRESULT opened = desktop.QueryInterface(IID_PPV_ARGS(&device));
    if (SUCCEEDED(opened))
    {
        opened = device->OpenExistingHeapFromAddress(std::bit_cast<void*>(arena.Mapped), IID_PPV_ARGS(&arena.Heap));
    }
    if (FAILED(opened))
    {
        // The GPU locks the pages, which fails past its budget for system memory (about half of it).
        DXGI_QUERY_VIDEO_MEMORY_INFO system{};
        DXGI_QUERY_VIDEO_MEMORY_INFO video{};
        if (m_adapter)
        {
            std::ignore = m_adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_NON_LOCAL, &system);
            std::ignore = m_adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &video);
        }
        Core::LogWarn("Unified memory: the GPU couldn't open {} MiB at {:#x}: {:#010x} ({} of {} MiB of system memory "
                      "and {} of {} MiB of video memory used)",
                      arena.Size >> 20, arena.Mapped, static_cast<uint32_t>(opened), system.CurrentUsage >> 20,
                      system.Budget >> 20, video.CurrentUsage >> 20, video.Budget >> 20);
        arena.Heap.Reset();
        return false;
    }
    return Back(arena, desktop, D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER);
}

// Buffers over the arena's heap, as large as the GPU allows and halved while it refuses them.
bool UnifiedMemory::Back(Arena& arena, ID3D12Device& device, D3D12_RESOURCE_FLAGS flags)
{
    for (uint64_t piece = std::min(m_maxBuffer.load(), arena.Size);; piece = RoundUp(piece / 2, kPage))
    {
        arena.Backing.clear();
        arena.Piece = piece;
        bool created = true;
        for (uint64_t offset = 0; offset < arena.Size && created; offset += piece)
        {
            const auto desc =
                BufferDesc(std::min(piece, arena.Size - offset), flags | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
            ComPtr<ID3D12Resource> buffer;
            created = SUCCEEDED(device.CreatePlacedResource(
                arena.Heap.Get(), offset, &desc, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&buffer)));
            arena.Backing.push_back(std::move(buffer));
        }
        if (created)
        {
            for (uint64_t largest = m_maxBuffer.load();
                 piece < arena.Size && piece < largest && !m_maxBuffer.compare_exchange_weak(largest, piece);)
            {
            }
            return true;
        }
        if (piece <= kMinimumBuffer)
        {
            break;
        }
    }
    arena.Backing.clear();
    arena.Heap.Reset();
    return false;
}

// A block larger than one heap can be: D3D12 refuses CPU-visible heaps of 4 GiB or more on some GPUs
// (#155). One placeholder is split into parts of m_spanPart bytes, each replaced with pages of its own
// and opened as a heap of its own: one CPU range for the title, one GPU buffer per part. Each part is a
// block of its own, tagged with the whole block's address, so placed resources and GPU addresses
// resolve part by part.
void* UnifiedMemory::AllocateSpanning(void* address, uint64_t size, uint64_t alignment, uint64_t limit)
{
    void* const placeholder =
        AllocateAt(address, size, MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS, alignment, limit);
    if (placeholder == nullptr)
    {
        return nullptr;
    }
    const auto base = std::bit_cast<uint64_t>(placeholder);
    std::vector<Block> parts;
    DWORD error = ERROR_SUCCESS;
    for (uint64_t done = 0; done < size;)
    {
        const uint64_t part = std::min(m_spanPart, size - done);
        void* const at = std::bit_cast<void*>(base + done);
        // Splits this part's range off the rest of the placeholder; the last part is what's left of it.
        if (done + part < size && VirtualFree(at, part, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER) == FALSE)
        {
            error = GetLastError();
            break;
        }
        UniquePages pages(
            AllocateAt(at, part, MEM_RESERVE | MEM_COMMIT | MEM_REPLACE_PLACEHOLDER, PAGE_READWRITE, 0, 0));
        Arena* const arena = pages ? NewPageArena(std::move(pages), part, true, nullptr) : nullptr;
        if (arena == nullptr)
        {
            error = GetLastError() == ERROR_SUCCESS ? ERROR_NOT_ENOUGH_MEMORY : GetLastError();
            break;
        }
        arena->Spanning = true;
        std::ignore = arena->Free.Allocate(part, kPage);
        arena->HighWater = part;
        ++arena->Blocks;
        parts.push_back(Block{.Title = base + done, .Size = part, .Home = arena, .Offset = 0, .Group = base});
        done += part;
    }
    if (error != ERROR_SUCCESS)
    {
        for (const Block& part : parts)
        {
            DestroyArena(*part.Home);
        }
        // What's left of the placeholder, in up to two pieces.
        for (uint64_t at = base; at < base + size;)
        {
            MEMORY_BASIC_INFORMATION info{};
            if (VirtualQuery(std::bit_cast<void*>(at), &info, sizeof(info)) == 0)
            {
                break;
            }
            if (info.State == MEM_RESERVE)
            {
                VirtualFree(info.AllocationBase, 0, MEM_RELEASE);
            }
            at = std::bit_cast<uint64_t>(info.BaseAddress) + info.RegionSize;
        }
        SetLastError(error);
        return nullptr;
    }
    for (const Block& part : parts)
    {
        if (part.Home->Heap && !MapBlock(part))
        {
            ReportPartial("XMemVirtualAlloc GPU-visible", "an address the GPU couldn't map; plain memory");
        }
        m_blocks.emplace(part.Title, part);
    }
    return placeholder;
}

// A block of the process's own pages: carved out of a shared arena when it's small and may go anywhere
// below `limit`, or pages of its own, at `address` if it's given.
void* UnifiedMemory::AllocatePages(void* address, uint64_t size, uint64_t alignment, uint64_t limit,
                                   std::unique_lock<std::mutex>& lock, uint64_t& reused)
{
    // An empty arena kept for reuse may hold the address the title wants back.
    const auto wanted = std::bit_cast<uint64_t>(address);
    for (size_t index = m_arenas.size(); address != nullptr && index-- != 0;)
    {
        Arena& empty = *m_arenas.at(index);
        if (empty.Pages && empty.Blocks == 0 && empty.Mapped < wanted + size && wanted < empty.Mapped + empty.Size)
        {
            DestroyArena(empty);
        }
    }
    if (size > m_spanPart)
    {
        return AllocateSpanning(address, size, alignment, limit);
    }
    Arena* arena = nullptr;
    std::optional<uint64_t> title;
    for (const auto& candidate : m_arenas)
    {
        if (address != nullptr)
        {
            break;
        }
        if (candidate->Pages && !candidate->Dedicated && candidate->Free.LargestFree() >= size &&
            (limit == 0 || candidate->Mapped + candidate->Size <= limit))
        {
            title = candidate->Free.Allocate(size, alignment);
            if (title)
            {
                arena = candidate.get();
                break;
            }
        }
    }
    if (arena == nullptr)
    {
        // A shared arena made for a block with a limit is below it too, for the next ones.
        const bool dedicated = address != nullptr || size > kLargestShared;
        const uint64_t bytes = dedicated ? size : kArenaBytes;
        UniquePages pages(AllocateAt(address, bytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE, alignment, limit));
        if (!pages && address != nullptr)
        {
            // A placeholder there (graphics memory reserved and committed in separate calls) is replaced.
            pages = UniquePages(
                AllocateAt(address, bytes, MEM_RESERVE | MEM_COMMIT | MEM_REPLACE_PLACEHOLDER, PAGE_READWRITE, 0, 0),
                PagesFreer{.Placeholder = bytes});
        }
        arena = pages ? NewPageArena(std::move(pages), bytes, dedicated, &lock) : nullptr;
        title = arena == nullptr ? std::nullopt : arena->Free.Allocate(size, alignment);
        if (!title)
        {
            if (arena != nullptr)
            {
                DestroyArena(*arena);
            }
            SetLastError(ERROR_NOT_ENOUGH_MEMORY);
            return nullptr;
        }
    }
    const Block block{.Title = *title, .Size = size, .Home = arena, .Offset = *title - arena->Mapped, .Group = 0};
    reused = ZeroReused(*arena, block.Offset, size);
    if (arena->Heap && !MapBlock(block))
    {
        ReportPartial("XMemVirtualAlloc GPU-visible", "an address the GPU couldn't map; plain memory");
    }
    ++arena->Blocks;
    m_blocks.emplace(block.Title, block);
    return std::bit_cast<void*>(block.Title);
}

// A heap the CPU maps. Touches only m_maxBuffer and the adapter, so it's made with the lock let go: creating and
// mapping a heap takes the driver a while. Null if it can't be made; `refused` is set when this GPU has no
// CPU-cached heaps at all.
std::unique_ptr<UnifiedMemory::Arena> UnifiedMemory::MakeMappedArena(ID3D12Device& device, uint64_t size,
                                                                     MemoryPool pool, bool dedicated,
                                                                     bool& refused) const
{
    // One buffer, so the CPU mapping is one contiguous range.
    if (size > m_maxBuffer.load() || size > kLargestHeap || (pool == MemoryPool::Video && !VideoFits(size)))
    {
        return nullptr;
    }
    const D3D12_HEAP_DESC heapDesc{
        .SizeInBytes = size,
        .Properties =
            pool == MemoryPool::Video
                ? HeapProperties(D3D12_HEAP_TYPE_GPU_UPLOAD, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN)
                : HeapProperties(D3D12_HEAP_TYPE_CUSTOM, D3D12_CPU_PAGE_PROPERTY_WRITE_BACK, D3D12_MEMORY_POOL_L0),
        .Alignment = 0,
        .Flags = D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS};
    auto arena = std::make_unique<Arena>();
    arena->Pool = pool;
    arena->Size = size;
    arena->Piece = size;
    arena->Dedicated = dedicated;
    ComPtr<ID3D12Resource> buffer;
    void* cpu = nullptr;
    const auto desc = BufferDesc(size, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    if (const HRESULT created = device.CreateHeap(&heapDesc, IID_PPV_ARGS(&arena->Heap));
        created == E_INVALIDARG && pool == MemoryPool::System)
    {
        refused = true; // No CPU-cached heaps on this GPU: system memory is page arenas only.
        return nullptr;
    }
    if (!arena->Heap ||
        FAILED(device.CreatePlacedResource(arena->Heap.Get(), 0, &desc, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                           IID_PPV_ARGS(&buffer))) ||
        FAILED(buffer->Map(0, nullptr, &cpu)) || cpu == nullptr)
    {
        return nullptr;
    }
    // Video memory is what the GPU reads fastest; when it runs short, the driver evicts other memory first.
    ComPtr<ID3D12Device1> residency;
    if (pool == MemoryPool::Video && SUCCEEDED(device.QueryInterface(IID_PPV_ARGS(&residency))))
    {
        const std::array<ID3D12Pageable*, 1> pageables{arena->Heap.Get()};
        constexpr D3D12_RESIDENCY_PRIORITY kPriority = D3D12_RESIDENCY_PRIORITY_HIGH;
        std::ignore = residency->SetResidencyPriority(1, pageables.data(), &kPriority);
    }
    arena->Mapped = std::bit_cast<uint64_t>(cpu);
    arena->Free = Core::RangeAllocator(arena->Mapped, size);
    // A new heap may hold what a heap of an earlier device left there, so every block is cleared on first use.
    arena->HighWater = size;
    arena->Backing.push_back(std::move(buffer));
    return arena;
}

// A block in a heap the CPU maps: its address is wherever the mapping is. A new heap is made with `lock` let go.
void* UnifiedMemory::AllocateMapped(uint64_t size, uint64_t alignment, MemoryPool pool,
                                    std::unique_lock<std::mutex>& lock, uint64_t& reused)
{
    Arena* arena = nullptr;
    std::optional<uint64_t> address;
    for (const auto& candidate : m_arenas)
    {
        if (!candidate->Pages && !candidate->External && candidate->Pool == pool && !candidate->Dedicated &&
            candidate->Free.LargestFree() >= size)
        {
            address = candidate->Free.Allocate(size, alignment);
            if (address)
            {
                arena = candidate.get();
                break;
            }
        }
    }
    if (arena == nullptr)
    {
        const ComPtr<ID3D12Device> device = m_device;
        std::unique_ptr<Arena> made;
        bool refused = false;
        const auto carve = [&](std::unique_ptr<Arena> candidate)
        {
            address = candidate ? candidate->Free.Allocate(size, alignment) : std::nullopt;
            made = address ? std::move(candidate) : nullptr;
        };
        lock.unlock();
        if (size <= kLargestShared)
        {
            carve(MakeMappedArena(*device.Get(), kArenaBytes, pool, false, refused));
        }
        // A heap of its own, with room to align the block in it. A large one has room for a 2 MiB-aligned
        // block too, so once freed it can be reused for a block of the same size at either page size.
        uint64_t room = alignment > kPage ? alignment : 0;
        if (size > kLargestShared)
        {
            room = std::max(alignment, kLargePage);
        }
        for (const uint64_t slack : {room, std::max(alignment, kPage) + room})
        {
            if (made || refused)
            {
                break;
            }
            carve(MakeMappedArena(*device.Get(), size + slack, pool, true, refused));
        }
        lock.lock();
        m_cachedHeaps = m_cachedHeaps && !refused;
        if (!made)
        {
            return nullptr;
        }
        arena = m_arenas.emplace_back(std::move(made)).get();
    }
    if (arena == nullptr || !address)
    {
        return nullptr;
    }
    const Block block{.Title = *address, .Size = size, .Home = arena, .Offset = *address - arena->Mapped, .Group = 0};
    reused = ZeroReused(*arena, block.Offset, size);
    if (!MapBlock(block))
    {
        std::ignore = arena->Free.Free(block.Title, size);
        if (arena->Blocks == 0 && arena->Dedicated)
        {
            DestroyArena(*arena);
        }
        return nullptr;
    }
    ++arena->Blocks;
    m_blocks.emplace(block.Title, block);
    return std::bit_cast<void*>(block.Title);
}

// Committed memory is zero-filled: how much of a block was handed out before, so has to be cleared again.
uint64_t UnifiedMemory::ZeroReused(Arena& arena, uint64_t offset, uint64_t size) noexcept
{
    const uint64_t reused = offset < arena.HighWater ? std::min(size, arena.HighWater - offset) : 0;
    arena.HighWater = std::max(arena.HighWater, offset + size);
    return reused;
}

bool UnifiedMemory::VideoFits(uint64_t size) const
{
    if (!m_adapter)
    {
        return true;
    }
    DXGI_QUERY_VIDEO_MEMORY_INFO info{};
    if (FAILED(m_adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &info)))
    {
        return true;
    }
    // Leaves an eighth of the budget for the title's own video memory and everyone else.
    return info.CurrentUsage + size <= info.Budget - (info.Budget / 8);
}

// Maps a block's title addresses to its arena's backing buffers, one range per buffer it spans.
bool UnifiedMemory::MapBlock(const Block& block)
{
    const Arena& arena = *block.Home;
    for (uint64_t done = 0; done < block.Size;)
    {
        const uint64_t at = block.Offset + done;
        const uint64_t piece = at / arena.Piece;
        const uint64_t within = at - (piece * arena.Piece);
        const uint64_t chunk = std::min(block.Size - done, arena.Piece - within);
        if (piece >= arena.Backing.size() ||
            !m_map.Map(block.Title + done, chunk, arena.Backing.at(piece)->GetGPUVirtualAddress() + within))
        {
            UnmapBlock(block);
            return false;
        }
        // Recompiled shaders reach it too, where the page table has room.
        std::ignore = m_shaderMemory.Map(block.Title + done, chunk, *arena.Backing.at(piece).Get(), within);
        done += chunk;
    }
    return true;
}

void UnifiedMemory::UnmapBlock(const Block& block)
{
    for (uint64_t done = 0; done < block.Size;)
    {
        const uint64_t size = m_map.Unmap(block.Title + done);
        if (size == 0)
        {
            return; // Never mapped (no device yet), or mapped only this far.
        }
        m_shaderMemory.Unmap(block.Title + done, size);
        done += size;
    }
}

const UnifiedMemory::Block* UnifiedMemory::FindLocked(uint64_t title) const
{
    const auto found = m_blocks.upper_bound(title);
    if (found == m_blocks.begin())
    {
        return nullptr;
    }
    const Block& block = std::prev(found)->second;
    return title - block.Title < block.Size ? &block : nullptr;
}

bool UnifiedMemory::Free(void* address, uint64_t size, uint32_t freeType, int& result) noexcept
{
    try
    {
        const std::scoped_lock lock(m_mutex);
        const auto title = std::bit_cast<uint64_t>(address);
        const Block* const block = FindLocked(title);
        if (block == nullptr || block->Home == nullptr || block->Home->External)
        {
            return false;
        }
        result = FALSE;
        if ((freeType & MEM_RELEASE) != 0)
        {
            const uint64_t start = block->Group != 0 ? block->Group : block->Title;
            if (title != start || size != 0)
            {
                SetLastError(ERROR_INVALID_PARAMETER);
                return true;
            }
            Core::LogTrace("Unified memory: freed {}", address);
            // A block larger than one heap goes with all its parts.
            std::vector<Block> released;
            if (block->Group == 0)
            {
                released.push_back(*block);
                m_blocks.erase(title);
            }
            for (auto part = m_blocks.find(title); part != m_blocks.end() && part->second.Group == title;)
            {
                released.push_back(part->second);
                part = m_blocks.erase(part);
            }
            for (const Block& part : released)
            {
                std::ignore = TakeDiscardedLocked(part.Title, part.Title + part.Size);
                Release(part);
            }
            result = TRUE;
        }
        else if ((freeType & MEM_DECOMMIT) != 0)
        {
            // The GPU's buffers cover the whole block, so its pages stay committed. The process's own pages go
            // back to the system, though, and all are cleared when committed again, as decommitted memory is.
            const uint64_t end = block->Title + block->Size;
            const uint64_t first = title & ~(kSmallPage - 1);
            const uint64_t last = size == 0 ? end : std::min(end, RoundUp(title + size, kSmallPage));
            if (size == 0 && title != block->Title)
            {
                SetLastError(ERROR_INVALID_PARAMETER);
                return true;
            }
            if (block->Home->Pages)
            {
                std::ignore = DiscardVirtualMemory(std::bit_cast<void*>(first), last - first);
            }
            std::ignore = TakeDiscardedLocked(first, last);
            m_discarded.emplace(first, last);
            result = TRUE;
        }
        else
        {
            SetLastError(ERROR_INVALID_PARAMETER);
        }
        return true;
    }
    catch (...)
    {
        return false;
    }
}

bool UnifiedMemory::Commit(void* address, uint64_t size) noexcept
{
    try
    {
        std::unique_lock lock(m_mutex);
        const auto title = std::bit_cast<uint64_t>(address);
        const Block* const block = FindLocked(title);
        if (block == nullptr || block->Home == nullptr || block->Home->External)
        {
            return false;
        }
        const uint64_t end =
            std::min(block->Title + block->Size, RoundUp(title + std::max<uint64_t>(size, 1), kSmallPage));
        const auto cleared = TakeDiscardedLocked(title & ~(kSmallPage - 1), end);
        lock.unlock();
        for (const auto& [from, to] : cleared)
        {
            std::memset(std::bit_cast<void*>(from), 0, to - from);
        }
        return true;
    }
    catch (...)
    {
        return false;
    }
}

// Takes [start, end) out of the decommitted ranges, returning the parts of it that were in them.
std::vector<std::pair<uint64_t, uint64_t>> UnifiedMemory::TakeDiscardedLocked(uint64_t start, uint64_t end)
{
    std::vector<std::pair<uint64_t, uint64_t>> taken;
    auto at = m_discarded.upper_bound(start);
    if (at != m_discarded.begin())
    {
        at = std::prev(at);
    }
    while (at != m_discarded.end() && at->first < end)
    {
        const auto [from, to] = *at;
        if (to <= start)
        {
            ++at;
            continue;
        }
        at = m_discarded.erase(at);
        if (from < start)
        {
            m_discarded.emplace(from, start);
        }
        if (to > end)
        {
            m_discarded.emplace(end, to);
        }
        taken.emplace_back(std::max(from, start), std::min(to, end));
    }
    return taken;
}

// Called with the lock held, the block already out of m_blocks.
void UnifiedMemory::Release(Block block)
{
    UnmapBlock(block);
    if (block.Home == nullptr)
    {
        VirtualFree(std::bit_cast<void*>(block.Title), 0, MEM_RELEASE); // An exposed range's reservation.
        return;
    }
    Arena& arena = *block.Home;
    if (arena.External)
    {
        --arena.Blocks;
        return;
    }
    std::ignore = arena.Free.Free(block.Title, block.Size);
    if (--arena.Blocks != 0)
    {
        return;
    }
    if (arena.Spanning || arena.Pages.get_deleter().Placeholder != 0)
    {
        DestroyArena(arena);
        return;
    }
    // One empty arena of each kind, the largest, is kept for the next blocks. A title freeing and
    // allocating again then reuses it rather than making and destroying heaps, and a large video heap
    // that's freed and asked for again stays in video memory: a new one made while the old one is still
    // being released can land in system memory instead.
    Arena* spare = nullptr;
    for (const auto& other : m_arenas)
    {
        if (other.get() != &arena && !other->External && other->Blocks == 0 && other->Pool == arena.Pool &&
            (other->Pages != nullptr) == (arena.Pages != nullptr))
        {
            spare = other.get();
        }
    }
    if (spare != nullptr && spare->Size >= arena.Size)
    {
        DestroyArena(arena);
        return;
    }
    if (spare != nullptr)
    {
        DestroyArena(*spare);
    }
    arena.Dedicated = false;
}

// D3D12 keeps a heap's memory until no resource placed in it is left; an arena's own pages are freed
// after its heap.
void UnifiedMemory::DestroyArena(Arena& arena)
{
    if (!arena.ByAddress() && !arena.Backing.empty())
    {
        arena.Backing.front()->Unmap(0, nullptr);
    }
    for (const auto& buffer : arena.Backing)
    {
        m_shaderMemory.Forget(*buffer.Get());
    }
    std::erase_if(m_arenas, [&arena](const std::unique_ptr<Arena>& owned) noexcept { return owned.get() == &arena; });
}

HRESULT UnifiedMemory::CreatePlacedResource(uint64_t title, const D3D12_RESOURCE_DESC& desc,
                                            D3D12_RESOURCE_STATES state, const D3D12_CLEAR_VALUE* clear,
                                            ComPtr<ID3D12Resource>& resource, uint64_t& offset) noexcept
{
    try
    {
        const std::scoped_lock lock(m_mutex);
        offset = 0;
        const Block* const block = FindLocked(title);
        if (block != nullptr && block->Home != nullptr)
        {
            OpenSectionLocked(*block->Home);
        }
        if (!m_device || block == nullptr || block->Home == nullptr || !block->Home->Heap)
        {
            return E_INVALIDARG;
        }
        if (desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER)
        {
            // Console texture layouts aren't the desktop's, so the CPU's bytes wouldn't read as the same
            // texture: a GPU-only texture stands in.
            const auto heap =
                HeapProperties(D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN);
            return m_device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, state, clear,
                                                     IID_PPV_ARGS(&resource));
        }
        const uint64_t inBlock = title - block->Title;
        if (desc.Width > ContiguousLocked(*block) - inBlock)
        {
            return E_INVALIDARG;
        }
        const Arena& arena = *block->Home;
        const uint64_t inHeap = block->Offset + inBlock;
        auto placed = desc;
        if (arena.ByAddress())
        {
            placed.Flags |= D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER;
        }
        if ((inHeap % D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT) == 0 &&
            SUCCEEDED(m_device->CreatePlacedResource(arena.Heap.Get(), inHeap, &placed, state, nullptr,
                                                     IID_PPV_ARGS(&resource))))
        {
            return S_OK;
        }
        // A buffer that can't be placed is a view into the backing buffer it sits in.
        const uint64_t piece = inHeap / arena.Piece;
        const uint64_t within = inHeap - (piece * arena.Piece);
        if (piece >= arena.Backing.size() ||
            desc.Width > std::min(arena.Piece, arena.Size - (piece * arena.Piece)) - within)
        {
            return E_INVALIDARG;
        }
        resource = arena.Backing.at(piece);
        offset = within;
        return S_OK;
    }
    catch (...)
    {
        return E_OUTOFMEMORY;
    }
}

std::optional<UnifiedMemory::BufferRange> UnifiedMemory::BufferAt(uint64_t title, uint64_t size)
{
    const std::scoped_lock lock(m_mutex);
    const Block* const block = FindLocked(title);
    if (block != nullptr && block->Home != nullptr)
    {
        OpenSectionLocked(*block->Home);
    }
    const uint64_t extent = block == nullptr ? 0 : ContiguousLocked(*block);
    if (block == nullptr || block->Home == nullptr || block->Home->Backing.empty() || size > extent ||
        title - block->Title > extent - size)
    {
        return std::nullopt;
    }
    const Arena& arena = *block->Home;
    const uint64_t inHeap = block->Offset + (title - block->Title);
    const uint64_t piece = inHeap / arena.Piece;
    const uint64_t within = inHeap - (piece * arena.Piece);
    if (piece >= arena.Backing.size() || size > std::min(arena.Piece, arena.Size - (piece * arena.Piece)) - within)
    {
        return std::nullopt;
    }
    return BufferRange{.Buffer = arena.Backing.at(piece), .Offset = within};
}

uint64_t UnifiedMemory::Expose(uint64_t desktop, uint64_t size) noexcept
{
    try
    {
        const std::scoped_lock lock(m_mutex);
        const uint64_t bytes = RoundUp(std::max<uint64_t>(size, 1), kPage);
        if (const auto shared = m_exposures.find(desktop); shared != m_exposures.end() && shared->second.Size >= bytes)
        {
            ++shared->second.References;
            return shared->second.Title;
        }
        void* const reserved = VirtualAlloc(nullptr, bytes, MEM_RESERVE, PAGE_NOACCESS);
        if (reserved == nullptr)
        {
            return 0;
        }
        const auto title = std::bit_cast<uint64_t>(reserved);
        if (!m_map.Map(title, bytes, desktop))
        {
            VirtualFree(reserved, 0, MEM_RELEASE);
            return 0;
        }
        m_blocks.emplace(title, Block{.Title = title, .Size = bytes, .Home = nullptr, .Offset = desktop, .Group = 0});
        // A larger range at an address already exposed gets its own; the first stays the shared one.
        m_exposures.try_emplace(desktop, Exposure{.Title = title, .Size = bytes, .References = 0});
        if (m_exposures.at(desktop).Title == title)
        {
            m_exposures.at(desktop).References = 1;
        }
        return title;
    }
    catch (...)
    {
        return 0;
    }
}

void UnifiedMemory::Unexpose(uint64_t title) noexcept
{
    try
    {
        const std::scoped_lock lock(m_mutex);
        const auto found = m_blocks.find(title);
        if (found == m_blocks.end() || found->second.Home != nullptr)
        {
            return;
        }
        if (const auto shared = m_exposures.find(found->second.Offset);
            shared != m_exposures.end() && shared->second.Title == title)
        {
            if (--shared->second.References != 0)
            {
                return;
            }
            m_exposures.erase(shared);
        }
        const Block block = found->second;
        m_blocks.erase(found);
        Release(block);
    }
    catch (...) // NOLINT(bugprone-empty-catch): the reservation stays; it's only address space.
    {
    }
}

// Logs what unified memory holds each time it passes another GiB, to see where a title's memory goes.
void UnifiedMemory::NoteGrowthLocked()
{
    uint64_t arenas = 0;
    uint64_t video = 0;
    uint64_t physical = 0;
    for (const auto& arena : m_arenas)
    {
        (arena->External ? physical : arenas) += arena->Size;
        video += arena->Pool == MemoryPool::Video && !arena->External ? arena->Size : 0;
    }
    if (const uint64_t gib = arenas >> 30; gib > m_loggedGiB)
    {
        m_loggedGiB = gib;
        DXGI_QUERY_VIDEO_MEMORY_INFO system{};
        if (m_adapter)
        {
            std::ignore = m_adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_NON_LOCAL, &system);
        }
        Core::LogInfo("Unified memory: {} MiB in {} arenas, {} MiB of it video memory; {} MiB of physical pages; the "
                      "GPU uses {} of {} MiB of system memory",
                      arenas >> 20, m_arenas.size(), video >> 20, physical >> 20, system.CurrentUsage >> 20,
                      system.Budget >> 20);
    }
}

UnifiedMemory::Arena* UnifiedMemory::ArenaAt(uint64_t view) const noexcept
{
    for (const auto& arena : m_arenas)
    {
        if (arena->External && view - arena->Mapped < arena->Size)
        {
            return arena.get();
        }
    }
    return nullptr;
}

void UnifiedMemory::AddSection(void* view, uint64_t bytes) noexcept
{
    try
    {
        const std::scoped_lock lock(m_mutex);
        auto arena = std::make_unique<Arena>();
        arena->Mapped = std::bit_cast<uint64_t>(view);
        arena->Size = bytes;
        arena->Dedicated = true;
        arena->External = true;
        m_arenas.emplace_back(std::move(arena));
        m_closedSections.fetch_add(1, std::memory_order_release);
    }
    catch (...) // NOLINT(bugprone-empty-catch): the section stays CPU-only.
    {
    }
}

void UnifiedMemory::RemoveSection(void* view) noexcept
{
    try
    {
        const std::scoped_lock lock(m_mutex);
        Arena* const arena = ArenaAt(std::bit_cast<uint64_t>(view));
        if (arena == nullptr)
        {
            return;
        }
        if (!arena->Heap && !arena->Refused)
        {
            m_closedSections.fetch_sub(1, std::memory_order_release);
        }
        for (auto block = m_blocks.begin(); block != m_blocks.end();)
        {
            if (block->second.Home == arena)
            {
                UnmapBlock(block->second);
                block = m_blocks.erase(block);
                continue;
            }
            ++block;
        }
        DestroyArena(*arena);
    }
    catch (...) // NOLINT(bugprone-empty-catch): an arena left behind is only address space.
    {
    }
}

void UnifiedMemory::MapPhysical(uint64_t title, uint64_t bytes, const void* backing) noexcept
{
    try
    {
        const std::scoped_lock lock(m_mutex);
        if (const auto mapped = m_blocks.find(title);
            mapped != m_blocks.end() && mapped->second.Home != nullptr && mapped->second.Home->External)
        {
            const Block block = mapped->second;
            m_blocks.erase(mapped);
            Release(block);
        }
        Arena* const arena = backing == nullptr ? nullptr : ArenaAt(std::bit_cast<uint64_t>(backing));
        if (arena == nullptr || FindLocked(title) != nullptr)
        {
            return;
        }
        const Block block{.Title = title,
                          .Size = bytes,
                          .Home = arena,
                          .Offset = std::bit_cast<uint64_t>(backing) - arena->Mapped,
                          .Group = 0};
        if (arena->Heap && !MapBlock(block))
        {
            ReportPartial("XMemMapPhysicalPages", "an address the GPU couldn't map; only the CPU sees it");
        }
        ++arena->Blocks;
        m_blocks.emplace(title, block);
    }
    catch (...) // NOLINT(bugprone-empty-catch): the mapping stays CPU-only.
    {
    }
}

// A section is opened when the GPU first needs one of its addresses.
std::optional<uint64_t> UnifiedMemory::OpenAt(uint64_t title) noexcept
{
    try
    {
        const std::scoped_lock lock(m_mutex);
        if (const Block* const block = FindLocked(title); block != nullptr && block->Home != nullptr)
        {
            OpenSectionLocked(*block->Home);
        }
        return m_map.Translate(title);
    }
    catch (...)
    {
        return std::nullopt;
    }
}

// Opens a section for the GPU, once, and maps the addresses its pages are mapped at. True if it's open.
bool UnifiedMemory::OpenSectionLocked(Arena& arena)
{
    if (!arena.External || arena.Heap || arena.Refused || !m_device)
    {
        return arena.Heap != nullptr;
    }
    m_closedSections.fetch_sub(1, std::memory_order_release);
    if (!OpenPages(arena, *m_device.Get()))
    {
        arena.Refused = true;
        ReportPartial("XMemAllocatePhysicalPages", "pages the GPU couldn't open; only the CPU sees them");
        return false;
    }
    for (const auto& [title, block] : m_blocks)
    {
        if (block.Home == &arena && !MapBlock(block))
        {
            ReportPartial("XMemMapPhysicalPages", "an address the GPU couldn't map; only the CPU sees it");
        }
    }
    return true;
}

// How far a block's memory runs on in its arena: physical pages mapped in order are one range for the GPU too.
uint64_t UnifiedMemory::ContiguousLocked(const Block& block) const
{
    uint64_t bytes = block.Size;
    if (block.Home == nullptr || !block.Home->External)
    {
        return bytes;
    }
    for (auto next = m_blocks.find(block.Title + block.Size); next != m_blocks.end();
         next = m_blocks.find(next->second.Title + next->second.Size))
    {
        if (next->second.Home != block.Home || next->second.Offset != block.Offset + bytes)
        {
            break;
        }
        bytes += next->second.Size;
    }
    return bytes;
}

UnifiedMemory::Statistics UnifiedMemory::Stats() const
{
    const std::scoped_lock lock(m_mutex);
    Statistics stats;
    for (const auto& [title, block] : m_blocks)
    {
        if (block.Home != nullptr && block.Home->External)
        {
            stats.PhysicalBytes += block.Size;
        }
        else if (block.Home != nullptr)
        {
            stats.Allocations += block.Group == 0 || block.Group == title ? 1 : 0;
            (block.Home->Pool == MemoryPool::Video ? stats.VideoBytes : stats.SystemBytes) += block.Size;
        }
    }
    stats.Arenas = m_arenas.size();
    for (const auto& arena : m_arenas)
    {
        stats.Arenas -= arena->External ? 1 : 0;
        stats.ArenaBytes += arena->External ? 0 : arena->Size;
    }
    return stats;
}

std::optional<MemoryPool> UnifiedMemory::PoolOf(const void* address) const
{
    const std::scoped_lock lock(m_mutex);
    const Block* const block = FindLocked(std::bit_cast<uint64_t>(address));
    if (block == nullptr || block->Home == nullptr)
    {
        return std::nullopt;
    }
    return block->Home->Pool;
}
} // namespace OpenEra::Graphics
