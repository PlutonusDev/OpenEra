#include "UnifiedMemory.h"

#include <algorithm>
#include <bit>
#include <iterator>
#include <memory>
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
// Backing buffers are split down to this size when the GPU refuses larger ones.
constexpr uint64_t kMinimumBuffer = uint64_t{256} << 20;
constexpr uint64_t kMaximumBuffer = uint64_t{1} << 36;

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

// Counts a desktop resource as using an opened segment's pages for as long as it exists: it holds the
// lease as private data, which D3D12 releases with the resource. (Placed resources don't hold their heap.)
class Lease final : public IUnknown
{
public:
    explicit Lease(std::shared_ptr<std::atomic<uint32_t>> users) noexcept
        : m_users(std::move(users))
    {
        m_users->fetch_add(1);
    }
    Lease(const Lease&) = delete;
    [[gsl::suppress("c.128")]] Lease& operator=(const Lease&) = delete;
    Lease(Lease&&) = delete;
    [[gsl::suppress("c.128")]] Lease& operator=(Lease&&) = delete;
    ~Lease() { m_users->fetch_sub(1); }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** object) noexcept override
    {
        if (object == nullptr)
        {
            return E_POINTER;
        }
        *object = nullptr;
        if (riid != __uuidof(IUnknown))
        {
            return E_NOINTERFACE;
        }
        AddRef();
        *object = this;
        return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() noexcept override { return m_references.fetch_add(1) + 1; }
    ULONG STDMETHODCALLTYPE Release() noexcept override
    {
        const ULONG remaining = m_references.fetch_sub(1) - 1;
        if (remaining == 0)
        {
            std::unique_ptr<Lease>{this}.reset();
        }
        return remaining;
    }

private:
    std::atomic<ULONG> m_references{1};
    std::shared_ptr<std::atomic<uint32_t>> m_users;
};

// OpenEra's own private-data GUID for the lease.
constexpr GUID kLeaseId = {
    .Data1 = 0x6f1c2a7e, .Data2 = 0x3b4d, .Data3 = 0x4e8a, .Data4 = {0x9c, 0x51, 0x2d, 0x7e, 0x0b, 0x6a, 0x93, 0x14}};

void AttachLease(ID3D12Resource& resource, const std::shared_ptr<std::atomic<uint32_t>>& users)
{
    if (!users)
    {
        return;
    }
    auto lease = std::make_unique<Lease>(users);
    std::ignore = resource.SetPrivateDataInterface(kLeaseId, lease.get());
    lease.release()->Release(); // The resource's reference is the one left, if it took one.
}

using VirtualAlloc2Function = PVOID WINAPI(HANDLE, PVOID, SIZE_T, ULONG, ULONG, MEM_EXTENDED_PARAMETER*, ULONG);

// Committed read-write memory aligned to `alignment` and ending below `limit` (VirtualAlloc2, Windows
// 10 1803+, looked up so older systems still load; without it, neither is kept).
// MEM_EXTENDED_PARAMETER is a union by its API definition.
[[gsl::suppress("type.7")]] void* CommitAligned(void* address, uint64_t size, uint64_t alignment,
                                                uint64_t limit) noexcept
{
    constexpr DWORD kType = MEM_RESERVE | MEM_COMMIT;
    static auto* const kVirtualAlloc2 = []() noexcept
    {
        const HMODULE kernelBase = GetModuleHandleW(L"kernelbase.dll");
        auto* const proc = kernelBase == nullptr ? nullptr : GetProcAddress(kernelBase, "VirtualAlloc2");
        return std::bit_cast<VirtualAlloc2Function*>(std::bit_cast<uintptr_t>(proc));
    }();
    if (address != nullptr || (alignment <= kPage && limit == 0) || kVirtualAlloc2 == nullptr)
    {
        return VirtualAlloc(address, size, kType, PAGE_READWRITE);
    }
    MEM_ADDRESS_REQUIREMENTS requirements{};
    requirements.Alignment = alignment > kPage ? alignment : 0;
    requirements.HighestEndingAddress = limit == 0 ? nullptr : std::bit_cast<void*>(limit - 1);
    MEM_EXTENDED_PARAMETER parameter{};
    parameter.Type = MemExtendedParameterAddressRequirements;
    parameter.Pointer = &requirements;
    return kVirtualAlloc2(GetCurrentProcess(), nullptr, size, kType, PAGE_READWRITE, &parameter, 1);
}
} // namespace

// Running out of memory for it ends the process, as it would for any static.
// NOLINTNEXTLINE(bugprone-exception-escape): see above.
[[gsl::suppress("f.6")]] UnifiedMemory& UnifiedMemory::Instance() noexcept
{
    // Never destroyed: D3D12 objects can't safely be released while the process exits.
    static UnifiedMemory& instance = *std::make_unique<UnifiedMemory>().release();
    return instance;
}

UnifiedMemory::UnifiedMemory() = default;

// Releasing COM objects and freeing pages doesn't throw.
[[gsl::suppress("f.6")]] UnifiedMemory::~UnifiedMemory()
{
    try
    {
        for (auto& [title, segment] : m_segments)
        {
            Release(std::move(segment));
        }
    }
    catch (...) // NOLINT(bugprone-empty-catch): what's left goes with the process.
    {
    }
    for (auto& segment : m_retired)
    {
        segment.Heap.Reset();
        VirtualFree(std::bit_cast<void*>(segment.Title), 0, MEM_RELEASE);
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

// The device, created if there's none; on first use, its abilities are read and memory allocated
// before it is opened for it. Called with the lock held.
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
    m_maxBuffer = kMaximumBuffer;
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
    Core::LogInfo("Unified memory: {}; write-combined memory in {}",
                  uma ? "the GPU shares system memory" : "system memory shared with the GPU over the bus",
                  m_videoPool ? "video memory (resizable BAR)" : "system memory too");

    // Fixed-address memory allocated before the device is opened for it now.
    for (auto& [title, segment] : m_segments)
    {
        if (segment.Opened && !segment.Heap && !Back(segment, D3D12_RESOURCE_FLAG_NONE))
        {
            ReportPartial("XMemVirtualAlloc GPU-visible", "memory the GPU couldn't open; plain memory");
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
        SweepRetired();
        // Whole pages, as console graphics memory is.
        const uint64_t bytes = RoundUp(size, kPage);
        const uint64_t aligned = std::max(alignment, kPage);
        void* memory = nullptr;
        // A mapping goes wherever D3D12 puts it, so a block that must end below a limit is the title's own pages.
        if (address == nullptr && limit == 0 && DeviceLocked() != nullptr)
        {
            auto mapped = [&](MemoryPool pool)
            {
                void* const block = AllocateMapped(bytes, aligned, pool, aligned > kPage);
                // Small heaps can be mapped at less than 64 KiB: once more with room to align.
                return block != nullptr || aligned > kPage ? block : AllocateMapped(bytes, aligned, pool, true);
            };
            if (writeCombined && m_videoPool)
            {
                memory = mapped(MemoryPool::Video);
            }
            if (memory == nullptr && m_cachedHeaps)
            {
                memory = mapped(MemoryPool::System);
            }
        }
        if (memory == nullptr)
        {
            memory = AllocateOpened(address, bytes, aligned, limit);
        }
        if (const Segment* const segment = FindLocked(std::bit_cast<uint64_t>(memory)))
        {
            std::string_view where = "system memory";
            if (segment->Opened)
            {
                where = "the title's pages opened for the GPU";
            }
            else if (segment->Pool == MemoryPool::Video)
            {
                where = "video memory";
            }
            Core::LogTrace("Unified memory: {} KiB at {}, {}", bytes >> 10, memory, where);
        }
        return memory;
    }
    catch (...)
    {
        SetLastError(ERROR_NOT_ENOUGH_MEMORY);
        return nullptr;
    }
}

// A D3D12 heap the CPU maps, with one buffer over it: the title's address is in the CPU mapping, at the
// alignment asked for. With `slack` the heap is `alignment` larger, so it can be aligned anywhere in the
// mapping. Null if the heap can't be made or aligned.
void* UnifiedMemory::AllocateMapped(uint64_t size, uint64_t alignment, MemoryPool pool, bool slack)
{
    const uint64_t heapSize = size + (slack ? alignment : 0);
    // One buffer, so the CPU mapping is one contiguous range.
    if (heapSize > m_maxBuffer || (pool == MemoryPool::Video && !VideoFits(heapSize)))
    {
        return nullptr;
    }
    const D3D12_HEAP_DESC heapDesc{
        .SizeInBytes = heapSize,
        .Properties =
            pool == MemoryPool::Video
                ? HeapProperties(D3D12_HEAP_TYPE_GPU_UPLOAD, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN)
                : HeapProperties(D3D12_HEAP_TYPE_CUSTOM, D3D12_CPU_PAGE_PROPERTY_WRITE_BACK, D3D12_MEMORY_POOL_L0),
        .Alignment = 0,
        .Flags = D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS};
    Segment segment;
    segment.Size = size;
    segment.Pool = pool;
    segment.Piece = size;
    if (const HRESULT created = m_device->CreateHeap(&heapDesc, IID_PPV_ARGS(&segment.Heap)); FAILED(created))
    {
        if (pool == MemoryPool::System && created == E_INVALIDARG)
        {
            m_cachedHeaps = false; // This GPU has no CPU-cached heaps: the title's own pages are opened instead.
        }
        return nullptr;
    }
    ComPtr<ID3D12Resource> buffer;
    void* cpu = nullptr;
    const auto desc = BufferDesc(heapSize, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    if (FAILED(m_device->CreatePlacedResource(segment.Heap.Get(), 0, &desc, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                              IID_PPV_ARGS(&buffer))) ||
        FAILED(buffer->Map(0, nullptr, &cpu)) || cpu == nullptr)
    {
        return nullptr;
    }
    const auto mapped = std::bit_cast<uint64_t>(cpu);
    segment.Title = RoundUp(mapped, alignment);
    segment.Skew = segment.Title - mapped;
    segment.Backing.push_back(std::move(buffer));
    if (segment.Skew + size > heapSize || !MapBacking(segment))
    {
        segment.Backing.front()->Unmap(0, nullptr);
        return nullptr;
    }
    const auto title = segment.Title;
    m_segments.emplace(title, std::move(segment));
    (pool == MemoryPool::Video ? m_videoBytes : m_systemBytes) += size;
    return std::bit_cast<void*>(title);
}

// The title's own pages, opened as a heap: for a fixed address or an address limit, or a GPU without
// CPU-cached heaps.
void* UnifiedMemory::AllocateOpened(void* address, uint64_t size, uint64_t alignment, uint64_t limit)
{
    if (m_device == nullptr && m_factory.load() != nullptr)
    {
        std::ignore = DeviceLocked();
    }
    void* const memory = CommitAligned(address, size, alignment, limit);
    if (memory == nullptr)
    {
        return nullptr;
    }
    Segment segment;
    segment.Title = std::bit_cast<uint64_t>(memory);
    segment.Size = size;
    segment.Opened = true;
    if (m_device && !Back(segment, D3D12_RESOURCE_FLAG_NONE))
    {
        ReportPartial("XMemVirtualAlloc GPU-visible", "memory the GPU couldn't open; plain memory");
    }
    m_segments.emplace(segment.Title, std::move(segment));
    m_systemBytes += size;
    return memory;
}

// Buffers over the segment's memory, as large as the GPU allows and halved while it refuses them.
// An opened segment's heap is opened first.
bool UnifiedMemory::Back(Segment& segment, D3D12_RESOURCE_FLAGS flags)
{
    if (segment.Opened)
    {
        ComPtr<ID3D12Device3> device;
        if (FAILED(m_device.As(&device)) || FAILED(device->OpenExistingHeapFromAddress(
                                                std::bit_cast<void*>(segment.Title), IID_PPV_ARGS(&segment.Heap))))
        {
            segment.Heap.Reset();
            return false;
        }
        flags |= D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER;
        segment.Users = std::make_shared<std::atomic<uint32_t>>(0);
    }
    for (uint64_t piece = std::min(m_maxBuffer, segment.Size);; piece = RoundUp(piece / 2, kPage))
    {
        segment.Backing.clear();
        segment.Piece = piece;
        bool created = true;
        for (uint64_t offset = 0; offset < segment.Size && created; offset += piece)
        {
            const auto desc =
                BufferDesc(std::min(piece, segment.Size - offset), flags | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
            ComPtr<ID3D12Resource> buffer;
            created = SUCCEEDED(m_device->CreatePlacedResource(
                segment.Heap.Get(), offset, &desc, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&buffer)));
            if (created)
            {
                AttachLease(*buffer.Get(), segment.Users);
            }
            segment.Backing.push_back(std::move(buffer));
        }
        if (created && MapBacking(segment))
        {
            if (piece < segment.Size)
            {
                m_maxBuffer = std::min(m_maxBuffer, piece);
            }
            return true;
        }
        if (created || piece <= kMinimumBuffer)
        {
            break;
        }
    }
    segment.Backing.clear();
    segment.Heap.Reset();
    return false;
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

bool UnifiedMemory::MapBacking(const Segment& segment)
{
    for (size_t piece = 0; piece < segment.Backing.size(); ++piece)
    {
        const uint64_t offset = piece * segment.Piece;
        const uint64_t skew = piece == 0 ? segment.Skew : 0;
        if (!m_map.Map(segment.Title + offset, std::min(segment.Piece, segment.Size - offset),
                       segment.Backing.at(piece)->GetGPUVirtualAddress() + skew))
        {
            for (size_t mapped = 0; mapped < piece; ++mapped)
            {
                m_map.Unmap(segment.Title + (mapped * segment.Piece));
            }
            return false;
        }
    }
    return true;
}

void UnifiedMemory::UnmapBacking(const Segment& segment)
{
    for (size_t piece = 0; piece < segment.Backing.size(); ++piece)
    {
        m_map.Unmap(segment.Title + (piece * segment.Piece));
    }
}

const UnifiedMemory::Segment* UnifiedMemory::FindLocked(uint64_t title) const
{
    const auto found = m_segments.upper_bound(title);
    if (found == m_segments.begin())
    {
        return nullptr;
    }
    const Segment& segment = std::prev(found)->second;
    return title - segment.Title < segment.Size ? &segment : nullptr;
}

bool UnifiedMemory::Free(void* address, uint64_t size, uint32_t freeType, int& result) noexcept
{
    try
    {
        const std::scoped_lock lock(m_mutex);
        const auto title = std::bit_cast<uint64_t>(address);
        const Segment* const segment = FindLocked(title);
        if (segment == nullptr || segment->Exposed)
        {
            return false;
        }
        result = FALSE;
        if ((freeType & MEM_RELEASE) != 0)
        {
            if (title != segment->Title || size != 0)
            {
                SetLastError(ERROR_INVALID_PARAMETER);
                return true;
            }
            Core::LogTrace("Unified memory: freed {}", address);
            const auto found = m_segments.find(title);
            Segment released = std::move(found->second);
            m_segments.erase(found);
            Release(std::move(released));
            SweepRetired();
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

// Called with the lock held.
void UnifiedMemory::Release(Segment segment)
{
    if (segment.Exposed)
    {
        m_map.Unmap(segment.Title);
        VirtualFree(std::bit_cast<void*>(segment.Title), 0, MEM_RELEASE);
        return;
    }
    UnmapBacking(segment);
    if (!segment.Opened)
    {
        if (!segment.Backing.empty())
        {
            segment.Backing.front()->Unmap(0, nullptr);
        }
        // D3D12 frees the heap once no title resource placed in it is left.
        (segment.Pool == MemoryPool::Video ? m_videoBytes : m_systemBytes) -= segment.Size;
        return;
    }
    segment.Backing.clear();
    if (segment.Users && segment.Users->load() != 0)
    {
        // A title resource still uses these pages: they go once it does.
        m_retired.push_back(std::move(segment));
        return;
    }
    segment.Heap.Reset();
    VirtualFree(std::bit_cast<void*>(segment.Title), 0, MEM_RELEASE);
    m_systemBytes -= segment.Size;
}

// Called with the lock held.
void UnifiedMemory::SweepRetired()
{
    std::erase_if(m_retired,
                  [this](Segment& segment)
                  {
                      if (segment.Users && segment.Users->load() != 0)
                      {
                          return false;
                      }
                      segment.Heap.Reset();
                      VirtualFree(std::bit_cast<void*>(segment.Title), 0, MEM_RELEASE);
                      m_systemBytes -= segment.Size;
                      return true;
                  });
}

HRESULT UnifiedMemory::CreatePlacedResource(uint64_t title, const D3D12_RESOURCE_DESC& desc,
                                            D3D12_RESOURCE_STATES state, const D3D12_CLEAR_VALUE* clear,
                                            ComPtr<ID3D12Resource>& resource, uint64_t& offset) noexcept
{
    try
    {
        const std::scoped_lock lock(m_mutex);
        offset = 0;
        const Segment* const segment = FindLocked(title);
        if (!m_device || segment == nullptr || segment->Exposed)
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
        const uint64_t at = title - segment->Title;
        if (desc.Width > segment->Size - at || segment->Backing.empty())
        {
            return E_INVALIDARG;
        }
        auto placed = desc;
        if (segment->Opened)
        {
            placed.Flags |= D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER;
        }
        const uint64_t inHeap = at + segment->Skew;
        if ((inHeap % D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT) == 0 &&
            SUCCEEDED(m_device->CreatePlacedResource(segment->Heap.Get(), inHeap, &placed, state, nullptr,
                                                     IID_PPV_ARGS(&resource))))
        {
            AttachLease(*resource.Get(), segment->Users);
            return S_OK;
        }
        // A buffer that can't be placed is a view into the backing buffer it sits in.
        const uint64_t piece = at / segment->Piece;
        const uint64_t inPiece = at - (piece * segment->Piece);
        if (desc.Width > std::min(segment->Piece, segment->Size - (piece * segment->Piece)) - inPiece)
        {
            return E_INVALIDARG;
        }
        resource = segment->Backing.at(piece);
        offset = inPiece + (piece == 0 ? segment->Skew : 0);
        return S_OK;
    }
    catch (...)
    {
        return E_OUTOFMEMORY;
    }
}

uint64_t UnifiedMemory::Expose(uint64_t desktop, uint64_t size) noexcept
{
    try
    {
        const std::scoped_lock lock(m_mutex);
        const uint64_t bytes = RoundUp(std::max<uint64_t>(size, 1), kPage);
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
        Segment segment;
        segment.Title = title;
        segment.Size = bytes;
        segment.Exposed = true;
        m_segments.emplace(title, std::move(segment));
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
        const auto found = m_segments.find(title);
        if (found == m_segments.end() || !found->second.Exposed)
        {
            return;
        }
        Segment segment = std::move(found->second);
        m_segments.erase(found);
        Release(std::move(segment));
    }
    catch (...) // NOLINT(bugprone-empty-catch): the reservation stays; it's only address space.
    {
    }
}

UnifiedMemory::Statistics UnifiedMemory::Stats() const
{
    const std::scoped_lock lock(m_mutex);
    uint64_t allocations = 0;
    for (const auto& [title, segment] : m_segments)
    {
        allocations += segment.Exposed ? 0 : 1;
    }
    return {.SystemBytes = m_systemBytes.load(),
            .VideoBytes = m_videoBytes.load(),
            .Allocations = allocations,
            .Retired = m_retired.size()};
}

std::optional<MemoryPool> UnifiedMemory::PoolOf(const void* address) const
{
    const std::scoped_lock lock(m_mutex);
    const Segment* const segment = FindLocked(std::bit_cast<uint64_t>(address));
    if (segment == nullptr || segment->Exposed)
    {
        return std::nullopt;
    }
    return segment->Pool;
}
} // namespace OpenEra::Graphics
