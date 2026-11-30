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

// The placeholder and view functions (Windows 10 1803+), looked up so older systems still load;
// without them, system memory arenas are mapped heaps.
using VirtualAlloc2Function = PVOID WINAPI(HANDLE, PVOID, SIZE_T, ULONG, ULONG, MEM_EXTENDED_PARAMETER*, ULONG);
using MapViewOfFile3Function = PVOID WINAPI(HANDLE, HANDLE, PVOID, ULONG64, SIZE_T, ULONG, ULONG,
                                            MEM_EXTENDED_PARAMETER*, ULONG);
using UnmapViewOfFile2Function = BOOL WINAPI(HANDLE, PVOID, ULONG);

struct ViewFunctions
{
    VirtualAlloc2Function* VirtualAlloc2 = nullptr;
    MapViewOfFile3Function* MapViewOfFile3 = nullptr;
    UnmapViewOfFile2Function* UnmapViewOfFile2 = nullptr;

    [[nodiscard]] bool Available() const noexcept
    {
        return VirtualAlloc2 != nullptr && MapViewOfFile3 != nullptr && UnmapViewOfFile2 != nullptr;
    }
};

template <typename Function>
Function* FindKernelBase(const char* name) noexcept
{
    const HMODULE kernelBase = GetModuleHandleW(L"kernelbase.dll");
    auto* const proc = kernelBase == nullptr ? nullptr : GetProcAddress(kernelBase, name);
    return std::bit_cast<Function*>(std::bit_cast<uintptr_t>(proc));
}

const ViewFunctions& Views() noexcept
{
    static const ViewFunctions kViews{.VirtualAlloc2 = FindKernelBase<VirtualAlloc2Function>("VirtualAlloc2"),
                                      .MapViewOfFile3 = FindKernelBase<MapViewOfFile3Function>("MapViewOfFile3"),
                                      .UnmapViewOfFile2 = FindKernelBase<UnmapViewOfFile2Function>("UnmapViewOfFile2")};
    return kViews;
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
    return Views().VirtualAlloc2(GetCurrentProcess(), address, size, type, protection, placed ? &parameter : nullptr,
                                 placed ? 1 : 0);
}

struct HandleCloser
{
    void operator()(HANDLE handle) const noexcept { CloseHandle(handle); }
};
using UniqueHandle = std::unique_ptr<void, HandleCloser>;
} // namespace

struct UnifiedMemory::Arena
{
    MemoryPool Pool = MemoryPool::System;
    // A pagefile section the blocks are views of; otherwise a heap the CPU maps, at Mapped.
    UniqueHandle Section;
    uint64_t Mapped = 0;
    uint64_t Size = 0;
    bool Dedicated = false; // Holds one block, and goes with it.
    bool Spanning = false;  // A part of a block larger than one heap: never kept as a spare.
    ComPtr<ID3D12Heap> Heap;
    // Buffers over the whole heap, each Piece bytes but the last.
    std::vector<ComPtr<ID3D12Resource>> Backing;
    uint64_t Piece = 0;
    // Offsets (sections) or addresses (mapped heaps) free for blocks.
    Core::RangeAllocator Free;
    // Offsets from here up have never been handed out, so they're still zero.
    uint64_t HighWater = 0;
    uint64_t Blocks = 0;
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

// Releasing COM objects and unmapping views doesn't throw.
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
            DestroyArena(m_arenas.back().get());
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

// The device, created if there's none; on first use, its abilities are read and the sections made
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
    m_sections = m_sections && Views().Available() && SUCCEEDED(m_device.As(&device3));
    Core::LogInfo("Unified memory: {}; write-combined memory in {}",
                  uma ? "the GPU shares system memory" : "system memory shared with the GPU over the bus",
                  m_videoPool ? "video memory (resizable BAR)" : "system memory too");

    // Sections made before the device are opened for it now.
    for (const auto& arena : m_arenas)
    {
        if (arena->Section && !arena->Heap && !OpenSection(*arena))
        {
            ReportPartial("XMemVirtualAlloc GPU-visible", "memory the GPU couldn't open; plain memory");
        }
    }
    for (const auto& [title, block] : m_blocks)
    {
        if (block.Home != nullptr && block.Home->Section && block.Home->Heap)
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
        const std::scoped_lock lock(m_mutex);
        // Whole pages, as console graphics memory is.
        const uint64_t bytes = RoundUp(size, kPage);
        const uint64_t aligned = std::max(alignment, kPage);
        std::ignore = DeviceLocked();
        m_sections = m_sections && Views().Available();
        void* memory = nullptr;
        // A mapping goes wherever D3D12 puts it, so only blocks that may go anywhere can be in one.
        const bool anywhere = address == nullptr && limit == 0;
        if (writeCombined && m_videoPool && anywhere)
        {
            memory = AllocateMapped(bytes, aligned, MemoryPool::Video);
        }
        // CPU-cached heaps give the GPU about twice the read bandwidth of a section, so sections are
        // only for blocks that need an address of their own, or come before the device.
        if (memory == nullptr && m_cachedHeaps && anywhere && m_device)
        {
            memory = AllocateMapped(bytes, aligned, MemoryPool::System);
        }
        if (memory == nullptr && m_sections)
        {
            memory = AllocateViewed(address, bytes, aligned, limit);
        }
        if (memory == nullptr && !m_sections && !m_cachedHeaps && Views().VirtualAlloc2 != nullptr)
        {
            ReportPartial("XMemVirtualAlloc GPU-visible", "no memory both the CPU and GPU see here; plain memory");
            return AllocateAt(address, bytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE, aligned, limit);
        }
        if (const Block* const block = memory == nullptr ? nullptr : FindLocked(std::bit_cast<uint64_t>(memory)))
        {
            Core::LogTrace("Unified memory: {} KiB at {}, {} memory{}", bytes >> 10, memory,
                           block->Home->Pool == MemoryPool::Video ? "video" : "system",
                           block->Home->Dedicated ? "" : " (shared arena)");
        }
        return memory;
    }
    catch (...)
    {
        SetLastError(ERROR_NOT_ENOUGH_MEMORY);
        return nullptr;
    }
}

UnifiedMemory::Arena* UnifiedMemory::NewSectionArena(uint64_t size, bool dedicated)
{
    // The size goes in as its high and low halves.
    const auto halves = std::bit_cast<std::array<DWORD, 2>>(size);
    UniqueHandle section(CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE | SEC_COMMIT, halves.back(),
                                            halves.front(), nullptr));
    if (!section)
    {
        return nullptr;
    }
    auto arena = std::make_unique<Arena>();
    arena->Section = std::move(section);
    arena->Size = size;
    arena->Dedicated = dedicated;
    arena->Free = Core::RangeAllocator(0, size);
    if (m_device && !OpenSection(*arena))
    {
        if (m_arenas.empty())
        {
            m_sections = false; // This GPU can't open sections: system memory arenas are mapped heaps.
            return nullptr;
        }
        ReportPartial("XMemVirtualAlloc GPU-visible", "memory the GPU couldn't open; plain memory");
    }
    return m_arenas.emplace_back(std::move(arena)).get();
}

bool UnifiedMemory::OpenSection(Arena& arena)
{
    ComPtr<ID3D12Device3> device;
    if (FAILED(m_device.As(&device)) ||
        FAILED(device->OpenExistingHeapFromFileMapping(arena.Section.get(), IID_PPV_ARGS(&arena.Heap))))
    {
        arena.Heap.Reset();
        return false;
    }
    return Back(arena, D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER);
}

// Buffers over the arena's heap, as large as the GPU allows and halved while it refuses them.
bool UnifiedMemory::Back(Arena& arena, D3D12_RESOURCE_FLAGS flags)
{
    for (uint64_t piece = std::min(m_maxBuffer, arena.Size);; piece = RoundUp(piece / 2, kPage))
    {
        arena.Backing.clear();
        arena.Piece = piece;
        bool created = true;
        for (uint64_t offset = 0; offset < arena.Size && created; offset += piece)
        {
            const auto desc =
                BufferDesc(std::min(piece, arena.Size - offset), flags | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
            ComPtr<ID3D12Resource> buffer;
            created = SUCCEEDED(m_device->CreatePlacedResource(
                arena.Heap.Get(), offset, &desc, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&buffer)));
            arena.Backing.push_back(std::move(buffer));
        }
        if (created)
        {
            if (piece < arena.Size)
            {
                m_maxBuffer = std::min(m_maxBuffer, piece);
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

// A block that's a view of a section: carved out of a shared arena when it's small, or a section of
// its own, and mapped into a placeholder where the title needs it.
// A block larger than one heap can be: D3D12 refuses CPU-visible heaps of 4 GiB or more on some GPUs
// (#155). It's sections of m_spanPart bytes each, opened as heaps of their own, with their views side by
// side in one placeholder: one CPU range for the title, one GPU buffer per part. Each part is a block
// of its own, tagged with the whole block's address, so placed resources and GPU addresses resolve part
// by part.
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
        Arena* const arena = NewSectionArena(part, true);
        if (arena == nullptr)
        {
            error = GetLastError() == ERROR_SUCCESS ? ERROR_NOT_ENOUGH_MEMORY : GetLastError();
            break;
        }
        arena->Spanning = true;
        std::ignore = arena->Free.Allocate(part, kPage);
        if (Views().MapViewOfFile3(arena->Section.get(), GetCurrentProcess(), at, 0, part, MEM_REPLACE_PLACEHOLDER,
                                   PAGE_READWRITE, nullptr, 0) == nullptr)
        {
            error = GetLastError();
            DestroyArena(arena);
            break;
        }
        arena->HighWater = part;
        ++arena->Blocks;
        parts.push_back(Block{.Title = base + done, .Size = part, .Home = arena, .Offset = 0, .Group = base});
        done += part;
    }
    if (error != ERROR_SUCCESS)
    {
        // Back to one placeholder, then freed.
        for (const Block& part : parts)
        {
            Views().UnmapViewOfFile2(GetCurrentProcess(), std::bit_cast<void*>(part.Title), MEM_PRESERVE_PLACEHOLDER);
            DestroyArena(part.Home);
        }
        VirtualFree(placeholder, size, MEM_RELEASE | MEM_COALESCE_PLACEHOLDERS);
        VirtualFree(placeholder, 0, MEM_RELEASE);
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

void* UnifiedMemory::AllocateViewed(void* address, uint64_t size, uint64_t alignment, uint64_t limit)
{
    if (size > m_spanPart)
    {
        return AllocateSpanning(address, size, alignment, limit);
    }
    Arena* arena = nullptr;
    std::optional<uint64_t> offset;
    for (const auto& candidate : m_arenas)
    {
        if (candidate->Section && !candidate->Dedicated && candidate->Free.LargestFree() >= size)
        {
            offset = candidate->Free.Allocate(size, kPage);
            if (offset)
            {
                arena = candidate.get();
                break;
            }
        }
    }
    if (arena == nullptr)
    {
        const bool dedicated = size > kLargestShared;
        arena = NewSectionArena(dedicated ? size : kArenaBytes, dedicated);
        if (arena == nullptr)
        {
            return nullptr;
        }
        offset = arena->Free.Allocate(size, kPage);
    }

    void* const placeholder =
        AllocateAt(address, size, MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS, alignment, limit);
    void* const view = placeholder == nullptr
                           ? nullptr
                           : Views().MapViewOfFile3(arena->Section.get(), GetCurrentProcess(), placeholder, *offset,
                                                    size, MEM_REPLACE_PLACEHOLDER, PAGE_READWRITE, nullptr, 0);
    if (view == nullptr)
    {
        const DWORD error = GetLastError();
        if (placeholder != nullptr)
        {
            VirtualFree(placeholder, 0, MEM_RELEASE);
        }
        std::ignore = arena->Free.Free(*offset, size);
        if (arena->Blocks == 0 && arena->Dedicated)
        {
            DestroyArena(arena);
        }
        SetLastError(error);
        return nullptr;
    }
    ZeroReused(*arena, *offset, size, view);
    const Block block{
        .Title = std::bit_cast<uint64_t>(view), .Size = size, .Home = arena, .Offset = *offset, .Group = 0};
    if (arena->Heap && !MapBlock(block))
    {
        ReportPartial("XMemVirtualAlloc GPU-visible", "an address the GPU couldn't map; plain memory");
    }
    ++arena->Blocks;
    m_blocks.emplace(block.Title, block);
    return view;
}

UnifiedMemory::Arena* UnifiedMemory::NewMappedArena(uint64_t size, MemoryPool pool, bool dedicated)
{
    // One buffer, so the CPU mapping is one contiguous range.
    if (size > m_maxBuffer || size > kLargestHeap || (pool == MemoryPool::Video && !VideoFits(size)))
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
    if (const HRESULT created = m_device->CreateHeap(&heapDesc, IID_PPV_ARGS(&arena->Heap));
        created == E_INVALIDARG && pool == MemoryPool::System)
    {
        m_cachedHeaps = false; // No CPU-cached heaps on this GPU: system memory is sections only.
        return nullptr;
    }
    if (!arena->Heap ||
        FAILED(m_device->CreatePlacedResource(arena->Heap.Get(), 0, &desc, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                              IID_PPV_ARGS(&buffer))) ||
        FAILED(buffer->Map(0, nullptr, &cpu)) || cpu == nullptr)
    {
        return nullptr;
    }
    arena->Mapped = std::bit_cast<uint64_t>(cpu);
    arena->Free = Core::RangeAllocator(arena->Mapped, size);
    arena->Backing.push_back(std::move(buffer));
    return m_arenas.emplace_back(std::move(arena)).get();
}

// A block in a heap the CPU maps: its address is wherever the mapping is.
void* UnifiedMemory::AllocateMapped(uint64_t size, uint64_t alignment, MemoryPool pool)
{
    Arena* arena = nullptr;
    std::optional<uint64_t> address;
    auto carve = [&](Arena* candidate)
    {
        if (candidate != nullptr && candidate->Free.LargestFree() >= size)
        {
            address = candidate->Free.Allocate(size, alignment);
            arena = address ? candidate : nullptr;
        }
        return arena != nullptr;
    };
    for (const auto& candidate : m_arenas)
    {
        if (!candidate->Section && candidate->Pool == pool && !candidate->Dedicated && carve(candidate.get()))
        {
            break;
        }
    }
    if (arena == nullptr && size <= kLargestShared)
    {
        std::ignore = carve(NewMappedArena(kArenaBytes, pool, false));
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
        if (arena != nullptr)
        {
            break;
        }
        Arena* const own = NewMappedArena(size + slack, pool, true);
        if (own != nullptr && !carve(own))
        {
            DestroyArena(own);
        }
    }
    if (arena == nullptr)
    {
        return nullptr;
    }
    const Block block{.Title = *address, .Size = size, .Home = arena, .Offset = *address - arena->Mapped, .Group = 0};
    ZeroReused(*arena, block.Offset, size, std::bit_cast<void*>(block.Title));
    if (!MapBlock(block))
    {
        std::ignore = arena->Free.Free(block.Title, size);
        if (arena->Blocks == 0 && arena->Dedicated)
        {
            DestroyArena(arena);
        }
        return nullptr;
    }
    ++arena->Blocks;
    m_blocks.emplace(block.Title, block);
    return std::bit_cast<void*>(block.Title);
}

// Committed memory is zero-filled: what's been handed out before is cleared again.
void UnifiedMemory::ZeroReused(Arena& arena, uint64_t offset, uint64_t size, void* cpu) noexcept
{
    if (offset < arena.HighWater)
    {
        std::memset(cpu, 0, std::min(size, arena.HighWater - offset));
    }
    arena.HighWater = std::max(arena.HighWater, offset + size);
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
        if (block == nullptr || block->Home == nullptr)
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
                Release(part);
            }
            result = TRUE;
        }
        else if ((freeType & MEM_DECOMMIT) != 0)
        {
            // The GPU's buffers cover the whole block, so its pages stay committed.
            ReportPartial("VirtualFree GPU-visible", "decommitting graphics memory keeps it committed");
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

// Called with the lock held, the block already out of m_blocks.
void UnifiedMemory::Release(Block block)
{
    UnmapBlock(block);
    if (block.Home == nullptr)
    {
        VirtualFree(std::bit_cast<void*>(block.Title), 0, MEM_RELEASE); // An exposed range's reservation.
        return;
    }
    Arena* const arena = block.Home;
    if (arena->Section)
    {
        Views().UnmapViewOfFile2(GetCurrentProcess(), std::bit_cast<void*>(block.Title), 0);
        std::ignore = arena->Free.Free(block.Offset, block.Size);
    }
    else
    {
        std::ignore = arena->Free.Free(block.Title, block.Size);
    }
    if (--arena->Blocks != 0)
    {
        return;
    }
    if (arena->Spanning)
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
        if (other.get() != arena && other->Blocks == 0 && other->Pool == arena->Pool &&
            (other->Section != nullptr) == (arena->Section != nullptr))
        {
            spare = other.get();
        }
    }
    if (spare != nullptr && spare->Size >= arena->Size)
    {
        DestroyArena(arena);
        return;
    }
    if (spare != nullptr)
    {
        DestroyArena(spare);
    }
    arena->Dedicated = false;
}

// D3D12 keeps a heap's memory until no resource placed in it is left, and the kernel keeps a
// section's pages until its heap is gone.
void UnifiedMemory::DestroyArena(Arena* arena)
{
    if (!arena->Section && !arena->Backing.empty())
    {
        arena->Backing.front()->Unmap(0, nullptr);
    }
    std::erase_if(m_arenas, [arena](const std::unique_ptr<Arena>& owned) noexcept { return owned.get() == arena; });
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
        if (desc.Width > block->Size - inBlock)
        {
            return E_INVALIDARG;
        }
        const Arena& arena = *block->Home;
        const uint64_t inHeap = block->Offset + inBlock;
        auto placed = desc;
        if (arena.Section)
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

std::optional<UnifiedMemory::BufferRange> UnifiedMemory::BufferAt(uint64_t title, uint64_t size) const
{
    const std::scoped_lock lock(m_mutex);
    const Block* const block = FindLocked(title);
    if (block == nullptr || block->Home == nullptr || block->Home->Backing.empty() || size > block->Size ||
        title - block->Title > block->Size - size)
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

UnifiedMemory::Statistics UnifiedMemory::Stats() const
{
    const std::scoped_lock lock(m_mutex);
    Statistics stats;
    for (const auto& [title, block] : m_blocks)
    {
        if (block.Home != nullptr)
        {
            stats.Allocations += block.Group == 0 || block.Group == title ? 1 : 0;
            (block.Home->Pool == MemoryPool::Video ? stats.VideoBytes : stats.SystemBytes) += block.Size;
        }
    }
    stats.Arenas = m_arenas.size();
    for (const auto& arena : m_arenas)
    {
        stats.ArenaBytes += arena->Size;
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
