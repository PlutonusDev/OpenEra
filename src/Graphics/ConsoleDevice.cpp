#include "ConsoleDevice.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <climits>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <format>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include <Windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <intrin.h>
#include <wrl/client.h>

#include "Core/Logger.h"
#include "Graphics/ConsoleFormats.h"
#include "Graphics/DeviceDiagnostics.h"
#include "Graphics/DxgiFactory.h"
#include "Graphics/DxilContainer.h"
#include "Graphics/NativeProgram.h"
#include "Graphics/ShaderCache.h"
#include "Graphics/ShaderTranslator.h"
#include "Graphics/UnifiedMemory.h"
#include "Graphics/UserData.h"
#include "Kernel/MemoryShims.h"
#include "Kernel/Recording.h"
#include "Kernel/ShimGuard.h"
#include "Kernel/ShimModule.h"
#include "Kernel/StubRegistry.h"

namespace OpenEra::Graphics
{
namespace
{
using Microsoft::WRL::ComPtr;

constexpr std::string_view kModule = "d3d12_xs.dll";
// The 64-bit write's flag for writing the GPU timestamp instead of the value (observed as 1).
constexpr uint32_t kBottomOfPipeTimestamp = 0x1;

// HRESULT is long and Kernel::HResult is int32_t: the same 32 bits.
HRESULT ToHresult(Kernel::HResult value) noexcept
{
    return std::bit_cast<HRESULT>(value);
}

Kernel::HResult FromHresult(HRESULT value) noexcept
{
    return std::bit_cast<Kernel::HResult>(value);
}

std::atomic<Kernel::StubRegistry*>& Stubs() noexcept
{
    static std::atomic<Kernel::StubRegistry*> stubs{nullptr};
    return stubs;
}

void Record(std::string_view symbol, std::string_view note) noexcept
{
    if (auto* const stubs = Stubs().load())
    {
        std::ignore = stubs->RecordHit(Kernel::StubKind::Win32Import, kModule, symbol, note);
    }
}

std::string FormatGuid(const GUID& id)
{
    return Kernel::FormatGuid(std::bit_cast<Kernel::GuidBytes>(id));
}

// The kinds of console object OpenEra hands out. Each has its own vtable.
enum class Kind : uint8_t
{
    Device,
    Queue,
    Allocator,
    List,
    Fence,
    Heap,
    Resource,
    RootSignature,
    PipelineState,
    QueryHeap,
    MemoryHeap,
    CommandSignature,
};

constexpr std::array kAllKinds = {Kind::Device,        Kind::Queue,     Kind::Allocator,  Kind::List,
                                  Kind::Fence,         Kind::Heap,      Kind::Resource,   Kind::RootSignature,
                                  Kind::PipelineState, Kind::QueryHeap, Kind::MemoryHeap, Kind::CommandSignature};
constexpr std::array<std::string_view, kAllKinds.size()> kKindNames = {
    "device",   "queue",          "allocator",      "list",       "fence",       "heap",
    "resource", "root-signature", "pipeline-state", "query-heap", "memory-heap", "command-signature"};

constexpr std::string_view NameOf(Kind kind) noexcept
{
    return kKindNames.at(static_cast<size_t>(kind));
}

struct StandIn;
// Every recorded slot has this shape: `this`, three register arguments and the
// first two stack arguments. On x64 the caller reserves and cleans up the stack,
// so reading two stack slots is safe even when a method takes fewer arguments.
using SlotFunction = HRESULT(STDMETHODCALLTYPE*)(StandIn* self, uint64_t first, uint64_t second, uint64_t third,
                                                 uint64_t fourth, uint64_t fifth) noexcept;

// A COM object as callers see it: a vtable pointer first. `Inner` is the desktop
// object it stands for, or null when there's none.
struct Presentation;

// Buffers GPU memory commands on a list use, kept until the list is reset, and their timestamp query.
// A value a list writes to memory the GPU can't address: written by the CPU when the list is executed.
struct CpuWrite
{
    uint64_t Address = 0;
    uint64_t Value = 0;
    size_t Bytes = 0;
};

struct ListCommands
{
    std::vector<ComPtr<ID3D12Resource>> Scratch;
    ComPtr<ID3D12QueryHeap> Stamps;
    std::vector<CpuWrite> CpuWrites;
};

// Console descriptor heaps live in the title's memory: the runtime asks the title's allocation routines
// for them (XALLOC object type 4 in bits 0-13, allocator 128 in bits 16-23: a retail title's routines
// look up the callbacks it registered for that allocator), and a title can hand back an address it
// picked and then check the heap starts there. The title sees that address as the heap's CPU start;
// descriptor handles in it are the same offsets into the desktop heap.
constexpr uint64_t kDescriptorHeapAllocation = 4 | (uint64_t{128} << 16);
// The console takes a committed resource's memory through them too, in 64 KiB pages (2 in bits 14-15): a retail
// title registers a callback for allocator 128 that hands out such allocations from a block of its own while it
// creates its render targets, then checks the block was used up.
constexpr uint64_t kResourceAllocation = (uint64_t{2} << 14) | (uint64_t{128} << 16);

struct DescriptorRange
{
    uint64_t Title = 0;
    uint64_t TitleBytes = 0;
    uint64_t Desktop = 0;
    // The desktop heap may be smaller (a capped view heap); handles past it have no desktop place.
    uint64_t DesktopBytes = 0;
    uint64_t Increment = 0;
};

struct DesktopDescriptor
{
    uint64_t Handle = 0;
    // Not a whole number of increments into its heap: the title stepped by sizes of its own.
    bool OffIncrement = false;
};

class DescriptorRanges
{
public:
    static DescriptorRanges& Instance() noexcept
    {
        static DescriptorRanges ranges;
        return ranges;
    }

    bool Add(DescriptorRange range) noexcept
    {
        const std::scoped_lock lock(m_lock);
        try
        {
            m_ranges.push_back(range);
            return true;
        }
        catch (...)
        {
            return false;
        }
    }

    void Remove(uint64_t title) noexcept
    {
        const std::scoped_lock lock(m_lock);
        std::erase_if(m_ranges, [&](const DescriptorRange& range) noexcept { return range.Title == title; });
    }

    // The desktop handle for a title one: unchanged outside title ranges, 0 past the desktop heap.
    DesktopDescriptor ToDesktop(uint64_t handle) noexcept
    {
        const std::scoped_lock lock(m_lock);
        for (const DescriptorRange& range : m_ranges)
        {
            if (handle >= range.Title && handle - range.Title < range.TitleBytes)
            {
                const uint64_t offset = handle - range.Title;
                return {.Handle = offset < range.DesktopBytes ? range.Desktop + offset : 0,
                        .OffIncrement = range.Increment != 0 && offset % range.Increment != 0};
            }
        }
        return {.Handle = handle};
    }

private:
    std::mutex m_lock;
    std::vector<DescriptorRange> m_ranges;
};

// Logs why the desktop device was removed, once.
void ReportRemoval(ID3D12Device& device) noexcept
{
    static std::atomic<bool> reported{false};
    if (reported.exchange(true))
    {
        return;
    }
    try
    {
        for (const auto& line : DescribeRemoval(device))
        {
            Core::DefaultLogger().Error("Graphics: {}", line);
        }
    }
    catch (...) // NOLINT(bugprone-empty-catch): reporting is best effort.
    {
    }
}

// A fence reads UINT64_MAX once the device is removed.
[[gsl::suppress("f.6")]] void ReportRemoval(ID3D12Fence& fence) noexcept
{
    ComPtr<ID3D12Device> device;
    if (SUCCEEDED(fence.GetDevice(IID_PPV_ARGS(&device))))
    {
        ReportRemoval(*device.Get());
    }
}

// A fence's value in memory titles read directly (fence slot 12), kept up to date: CPU signals write it, and GPU
// signals reach it through a thread pool wait on the desktop fence's completion event.
struct FenceMirror
{
    uint64_t* Value = nullptr; // In unified memory, so GPU commands can address it too.
    HANDLE Event = nullptr;
    HANDLE Wait = nullptr;
    ComPtr<ID3D12Fence> Fence;

    FenceMirror() = default;
    FenceMirror(const FenceMirror&) = delete;
    FenceMirror& operator=(const FenceMirror&) = delete;
    FenceMirror(FenceMirror&&) = delete;
    FenceMirror& operator=(FenceMirror&&) = delete;
    ~FenceMirror()
    {
        if (Wait != nullptr)
        {
            UnregisterWaitEx(Wait, INVALID_HANDLE_VALUE);
        }
        if (Event != nullptr)
        {
            CloseHandle(Event);
        }
        if (Value != nullptr)
        {
            int freed = 0;
            std::ignore = UnifiedMemory::Instance().Free(Value, 0, MEM_RELEASE, freed);
        }
    }

    // Raises the value in memory to the fence's, never lowering it.
    [[gsl::suppress("f.6")]] void Update() const noexcept
    {
        const uint64_t completed = Fence->GetCompletedValue();
        if (completed == UINT64_MAX)
        {
            ReportRemoval(*Fence.Get());
        }
        const std::atomic_ref<uint64_t> value(*Value);
        uint64_t seen = value.load();
        while (seen < completed && !value.compare_exchange_weak(seen, completed))
        {
        }
    }
};

// Allocators: memory for the user data of draws with recompiled shaders, in unified memory so the shaders read it
// by address. Reused once the allocator is reset, when the GPU is done with what was recorded from it.
class UserDataPool
{
public:
    static constexpr uint64_t kBlockBytes = uint64_t{64} << 10;
    static constexpr uint64_t kAlignment = 256;

    UserDataPool() = default;
    UserDataPool(const UserDataPool&) = delete;
    UserDataPool& operator=(const UserDataPool&) = delete;
    UserDataPool(UserDataPool&&) = delete;
    UserDataPool& operator=(UserDataPool&&) = delete;
    ~UserDataPool()
    {
        for (void* const block : m_blocks)
        {
            int freed = 0;
            std::ignore = UnifiedMemory::Instance().Free(block, 0, MEM_RELEASE, freed);
        }
    }

    // `values` copied into the pool; their title address, or 0 if there's no memory for them.
    [[gsl::suppress("bounds.1")]] uint64_t Allocate(std::span<const uint32_t> values) noexcept
    {
        const uint64_t bytes = (values.size_bytes() + kAlignment - 1) / kAlignment * kAlignment;
        if (bytes > kBlockBytes)
        {
            return 0;
        }
        if (m_block < m_blocks.size() && m_used + bytes > kBlockBytes)
        {
            ++m_block;
            m_used = 0;
        }
        if (m_block == m_blocks.size())
        {
            void* const block = UnifiedMemory::Instance().Allocate(nullptr, kBlockBytes, kBlockBytes, 0, false);
            if (block == nullptr)
            {
                return 0;
            }
            try
            {
                m_blocks.push_back(block);
            }
            catch (...)
            {
                int freed = 0;
                std::ignore = UnifiedMemory::Instance().Free(block, 0, MEM_RELEASE, freed);
                return 0;
            }
        }
        auto* const at = static_cast<std::byte*>(m_blocks.at(m_block)) + m_used;
        std::memcpy(at, values.data(), values.size_bytes());
        m_used += bytes;
        return std::bit_cast<uint64_t>(at);
    }

    void Reset() noexcept
    {
        m_block = 0;
        m_used = 0;
    }

private:
    std::vector<void*> m_blocks;
    size_t m_block = 0;
    uint64_t m_used = 0;
};

// What a draw's desktop graphics pipeline must match: the bound targets' formats and the topology type.
struct DrawTargets
{
    std::array<DXGI_FORMAT, D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT> Formats{};
    UINT Count = 0;
    DXGI_FORMAT Depth = DXGI_FORMAT_UNKNOWN;
    UINT Samples = 1;
    D3D12_PRIMITIVE_TOPOLOGY_TYPE Topology = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;

    bool operator==(const DrawTargets&) const = default;
};

// A graphics pipeline made from native code (device slot 57): its recompiled shaders, and the desktop pipelines
// made from them as lists draw, one per DrawTargets. Its description has no target formats, so it can't be
// made sooner.
struct NativeGraphics
{
    ComPtr<ID3D12Device> Device;
    ComPtr<ID3D12RootSignature> RootSignature;
    std::vector<std::byte> Vertex;
    std::vector<std::byte> Pixel; // Empty without a pixel shader.
    std::mutex Lock;
    std::vector<std::pair<DrawTargets, ComPtr<ID3D12PipelineState>>> Made; // Null where the desktop refused.
};

// Lists: what draws and dispatches with recompiled shaders need, as the title last set it.
struct ListBindings
{
    RootArguments Graphics;
    RootArguments Compute;
    // The bound root signatures' first ShaderMemory parameter, if they have them.
    std::optional<uint32_t> GraphicsMemory;
    std::optional<uint32_t> ComputeMemory;
    std::shared_ptr<const PipelineUserData> Pipeline;
    std::shared_ptr<const std::wstring> Label;        // The pipeline's.
    std::optional<D3D12_GPU_DESCRIPTOR_HANDLE> Views; // ShaderMemory's views in the bound view heap.
    UserDataPool* Pool = nullptr;                     // The list's allocator's.
    DrawTargets Targets;
    std::shared_ptr<NativeGraphics> Native; // The pipeline set, if it's one.
    ID3D12PipelineState* Applied = nullptr; // Native's desktop pipeline last set on the list.
};

struct StandIn
{
    const SlotFunction* Vtable = nullptr;
    std::atomic<uint32_t> References{1};
    Kind Type = Kind::Device;
    ComPtr<IUnknown> Inner;
    // Resources: created with D3D12_HEAP_FLAG_ALLOW_DISPLAY (a console back buffer).
    bool Display = false;
    // Lists: the display resource last transitioned for presenting. Queues: the one from the
    // last executed list that had one, which the next present shows.
    ComPtr<ID3D12Resource> Shown;
    // Queues: OpenEra's own presentation to the title's window.
    std::shared_ptr<Presentation> Present;
    // Resources: the GPU address the title sees, and for a buffer that's a view into a larger desktop
    // buffer, where it starts in it. Descriptor heaps: the CPU start the title sees, in its own memory.
    std::atomic<uint64_t> TitleAddress{0};
    uint64_t Offset = 0;
    // TitleAddress is an exposed range (UnifiedMemory::Expose) this stand-in owns.
    std::atomic<bool> ExposedAddress{false};
    // Lists: what GPU memory commands use, made on first use (ListCommands).
    std::unique_ptr<struct ListCommands> Commands;
    // Resources: the title's own memory counted for a committed resource (kResourceAllocation).
    void* TitleMemory = nullptr;
    // Fences: the value in memory, once the title asks where it is, and the last value a queue signalled.
    std::unique_ptr<FenceMirror> Mirror;
    std::once_flag MirrorMade;
    std::atomic<uint64_t> LastSignaled{0};
    // Resources: the description the title made it with (console layout and flags), for GetDesc.
    std::optional<D3D12_RESOURCE_DESC> ConsoleDesc;
    // Lists: the pipeline set last has no desktop pipeline (IsUntranslated), so draws and dispatches are skipped.
    mutable std::atomic<bool> SkipWork{false};
    // Root signatures: where ShaderMemory's parameters start, if it was made with them.
    std::optional<uint32_t> MemoryParameter;
    // Shader-visible view heaps: ShaderMemory's views at the heap's end.
    std::optional<D3D12_CPU_DESCRIPTOR_HANDLE> ViewTable;
    std::optional<D3D12_GPU_DESCRIPTOR_HANDLE> ViewTableGpu;
    // Pipelines with recompiled shaders: the user data they read.
    std::shared_ptr<const PipelineUserData> UserData;
    // Pipelines made from native graphics code: their desktop pipelines, made as lists draw.
    std::shared_ptr<NativeGraphics> Native;
    // Pipelines: each stage and the start of its shader's hash, to mark their work for DRED.
    std::shared_ptr<const std::wstring> Label;
    // Lists: made on first use. Allocators: made when a list first needs it.
    mutable std::unique_ptr<ListBindings> Bindings;
    std::unique_ptr<UserDataPool> Pool;

    StandIn() = default;
    StandIn(const StandIn&) = delete;
    StandIn& operator=(const StandIn&) = delete;
    StandIn(StandIn&&) = delete;
    StandIn& operator=(StandIn&&) = delete;
    ~StandIn()
    {
        if (ViewTable)
        {
            UnifiedMemory::Instance().Shaders().RemoveViewTable(*ViewTable);
        }
        if (ExposedAddress)
        {
            UnifiedMemory::Instance().Unexpose(TitleAddress);
        }
        else if (Type == Kind::Heap && TitleAddress != 0)
        {
            DescriptorRanges::Instance().Remove(TitleAddress);
            Kernel::FreeThroughTitle(std::bit_cast<void*>(TitleAddress.load()), kDescriptorHeapAllocation);
        }
        if (TitleMemory != nullptr)
        {
            Kernel::FreeThroughTitle(TitleMemory, kResourceAllocation);
        }
    }
};

// The desktop handle for a title's CPU descriptor handle, or nothing if it's past the desktop heap.
std::optional<D3D12_CPU_DESCRIPTOR_HANDLE> DesktopHandle(D3D12_CPU_DESCRIPTOR_HANDLE handle,
                                                         std::string_view method) noexcept
{
    const DesktopDescriptor desktop = DescriptorRanges::Instance().ToDesktop(handle.ptr);
    if (desktop.OffIncrement)
    {
        static std::atomic<bool> reported{false};
        if (!reported.exchange(true))
        {
            Record(method, "descriptor handle between the desktop's increments; the title assumed its own sizes");
        }
    }
    if (desktop.Handle == 0 && handle.ptr != 0)
    {
        Record(method, "descriptor past the desktop heap");
        return std::nullopt;
    }
    return D3D12_CPU_DESCRIPTOR_HANDLE{.ptr = desktop.Handle};
}

// The state a title last gave a desktop resource: when it was made, or by a barrier of its own (list slot 26).
// Titles using the console's enhanced barriers (list slot 146) never do, and their resources stay in COMMON.
// {5B0E9C2A-7F3D-4E61-9A84-2C6D1B7E0F35}
constexpr GUID kTitleState = {
    .Data1 = 0x5b0e9c2a, .Data2 = 0x7f3d, .Data3 = 0x4e61, .Data4 = {0x9a, 0x84, 0x2c, 0x6d, 0x1b, 0x7e, 0x0f, 0x35}};

[[gsl::suppress("f.6")]] void RememberState(ID3D12Resource* resource, D3D12_RESOURCE_STATES state) noexcept
{
    if (resource != nullptr)
    {
        std::ignore = resource->SetPrivateData(kTitleState, sizeof(state), &state);
    }
}

[[gsl::suppress("f.6")]] D3D12_RESOURCE_STATES RememberedState(ID3D12Resource& resource) noexcept
{
    D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COMMON;
    UINT size = sizeof(state);
    if (FAILED(resource.GetPrivateData(kTitleState, &size, &state)) || size != sizeof(state))
    {
        return D3D12_RESOURCE_STATE_COMMON;
    }
    return state;
}

// The resource each render target and depth view was made for, by desktop descriptor, so a clear can move it to
// the state it needs. Overwriting a descriptor replaces its entry.
class ViewTargets
{
public:
    static ViewTargets& Instance() noexcept
    {
        static ViewTargets views;
        return views;
    }

    // `format` is the view's; unknown takes the resource's.
    void Set(D3D12_CPU_DESCRIPTOR_HANDLE view, ID3D12Resource* resource, DXGI_FORMAT format) noexcept
    {
        try
        {
            UINT samples = 1;
            if (resource != nullptr)
            {
                const D3D12_RESOURCE_DESC desc = resource->GetDesc();
                samples = desc.SampleDesc.Count;
                format = format == DXGI_FORMAT_UNKNOWN ? desc.Format : format;
            }
            const std::scoped_lock lock(m_lock);
            const auto at = std::ranges::lower_bound(m_targets, view.ptr, {}, &Target::View);
            const Target target{.View = view.ptr, .Resource = resource, .Format = format, .Samples = samples};
            if (at != m_targets.end() && at->View == view.ptr)
            {
                *at = target;
            }
            else
            {
                m_targets.insert(at, target);
            }
        }
        catch (...) // NOLINT(bugprone-empty-catch): its clears go without a transition.
        {
        }
    }

    ComPtr<ID3D12Resource> Get(D3D12_CPU_DESCRIPTOR_HANDLE view) noexcept
    {
        const std::scoped_lock lock(m_lock);
        const auto at = std::ranges::lower_bound(m_targets, view.ptr, {}, &Target::View);
        return at != m_targets.end() && at->View == view.ptr ? at->Resource : nullptr;
    }

    // The view's format and sample count; unknown and 1 for a view not made here.
    std::pair<DXGI_FORMAT, UINT> Format(D3D12_CPU_DESCRIPTOR_HANDLE view) noexcept
    {
        const std::scoped_lock lock(m_lock);
        const auto at = std::ranges::lower_bound(m_targets, view.ptr, {}, &Target::View);
        if (at == m_targets.end() || at->View != view.ptr)
        {
            return {DXGI_FORMAT_UNKNOWN, 1};
        }
        return {at->Format, at->Samples};
    }

private:
    struct Target
    {
        uint64_t View = 0;
        ComPtr<ID3D12Resource> Resource;
        DXGI_FORMAT Format = DXGI_FORMAT_UNKNOWN;
        UINT Samples = 1;
    };

    std::mutex m_lock;
    std::vector<Target> m_targets; // By view.
};

// Records `clear` on the resource behind `view`, in `needed` for it and back to its state after, unless it's in
// a state with `needed` already. The desktop clears only what's in the state.
template <typename Clear>
[[gsl::suppress("f.6")]] void ClearInState(ID3D12GraphicsCommandList& list, D3D12_CPU_DESCRIPTOR_HANDLE view,
                                           D3D12_RESOURCE_STATES needed, const Clear& clear) noexcept
{
    const auto target = ViewTargets::Instance().Get(view);
    const D3D12_RESOURCE_STATES state = target ? RememberedState(*target.Get()) : needed;
    if ((state & needed) == needed)
    {
        clear();
        return;
    }
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = target.Get();
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barrier.Transition.StateBefore = state;
    barrier.Transition.StateAfter = needed;
    list.ResourceBarrier(1, &barrier);
    clear();
    std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
    list.ResourceBarrier(1, &barrier);
}

// A format as the desktop takes it (DesktopFormat): console-only depth formats become desktop ones.
DXGI_FORMAT ToDesktopFormat(DXGI_FORMAT format) noexcept
{
    return static_cast<DXGI_FORMAT>(DesktopFormat(static_cast<uint32_t>(format)));
}

D3D12_RESOURCE_DESC WithDesktopFormat(D3D12_RESOURCE_DESC desc) noexcept
{
    desc.Format = ToDesktopFormat(desc.Format);
    return desc;
}

// A clear value in the format the resource is created with on the desktop; nothing for none.
std::optional<D3D12_CLEAR_VALUE> DesktopClear(const D3D12_CLEAR_VALUE* clear) noexcept
{
    if (clear == nullptr)
    {
        return std::nullopt;
    }
    D3D12_CLEAR_VALUE desktop = *clear;
    desktop.Format = ToDesktopFormat(clear->Format);
    return desktop;
}

const D3D12_CLEAR_VALUE* Pointer(const std::optional<D3D12_CLEAR_VALUE>& value) noexcept
{
    return value ? &*value : nullptr;
}

// A console resource description as the desktop takes it. The desktop's flags are the low byte; console-only
// ones above it (0x20000 observed) are dropped. Layouts past the desktop's are console tilings (0x105
// observed on 3D textures), which become UNKNOWN so the desktop picks its own.
D3D12_RESOURCE_DESC DesktopDescription(const D3D12_RESOURCE_DESC& console, std::string_view method) noexcept
{
    constexpr auto kDesktopFlags = static_cast<D3D12_RESOURCE_FLAGS>(0xFF);
    constexpr auto kLastDesktopLayout = D3D12_TEXTURE_LAYOUT_64KB_STANDARD_SWIZZLE;
    D3D12_RESOURCE_DESC desktop = WithDesktopFormat(console);
    desktop.Flags = console.Flags & kDesktopFlags;
    if (console.Layout > kLastDesktopLayout)
    {
        desktop.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    }
    if (desktop.Flags != console.Flags || desktop.Layout != console.Layout)
    {
        try
        {
            Record(std::format("{} flags {:#x} layout {:#x}", method, static_cast<int>(console.Flags & ~kDesktopFlags),
                               static_cast<int>(console.Layout)),
                   "console-only flags or layout; the desktop's own used");
        }
        catch (...) // NOLINT(bugprone-empty-catch): recording is best effort.
        {
        }
    }
    return desktop;
}

// The desktop device's support for a format (D3D12_FORMAT_SUPPORT1), asked once per format; nothing if it
// can't be asked.
std::optional<uint32_t> FormatSupport(DXGI_FORMAT format) noexcept
{
    try
    {
        static std::mutex lock;
        static std::vector<std::optional<uint32_t>> known(256);
        const auto index = static_cast<size_t>(format);
        const std::scoped_lock guard(lock);
        if (index < known.size() && known.at(index))
        {
            return known.at(index);
        }
        const auto device = UnifiedMemory::Instance().Device();
        D3D12_FEATURE_DATA_FORMAT_SUPPORT data{
            .Format = format, .Support1 = D3D12_FORMAT_SUPPORT1_NONE, .Support2 = D3D12_FORMAT_SUPPORT2_NONE};
        if (!device || FAILED(device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &data, sizeof(data))))
        {
            return std::nullopt;
        }
        const auto support = static_cast<uint32_t>(data.Support1);
        if (index < known.size())
        {
            known.at(index) = support;
        }
        return support;
    }
    catch (...)
    {
        return std::nullopt;
    }
}

// A description the desktop refused, without the render target, depth or unordered access its format doesn't
// support there (console GPUs allow unordered access on formats desktop ones don't, such as B5G5R5A1). What's
// dropped is recorded. Used only to try again after a refusal, so descriptions the desktop takes are left alone.
D3D12_RESOURCE_DESC WithoutUnsupportedUses(D3D12_RESOURCE_DESC desc, std::string_view method) noexcept
{
    if (desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER || desc.Format == DXGI_FORMAT_UNKNOWN)
    {
        return desc;
    }
    D3D12_RESOURCE_FLAGS dropped = D3D12_RESOURCE_FLAG_NONE;
    // The desktop never takes unordered access beside depth.
    if ((desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0 &&
        (desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0)
    {
        dropped |= D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    }
    // A typeless format's support is reported without the uses its typed views have; those are left as they are.
    constexpr std::array<DXGI_FORMAT, 22> kTypeless{
        DXGI_FORMAT_R32G32B32A32_TYPELESS, DXGI_FORMAT_R32G32B32_TYPELESS, DXGI_FORMAT_R16G16B16A16_TYPELESS,
        DXGI_FORMAT_R32G32_TYPELESS,       DXGI_FORMAT_R32G8X24_TYPELESS,  DXGI_FORMAT_R10G10B10A2_TYPELESS,
        DXGI_FORMAT_R8G8B8A8_TYPELESS,     DXGI_FORMAT_R16G16_TYPELESS,    DXGI_FORMAT_R32_TYPELESS,
        DXGI_FORMAT_R24G8_TYPELESS,        DXGI_FORMAT_R8G8_TYPELESS,      DXGI_FORMAT_R16_TYPELESS,
        DXGI_FORMAT_R8_TYPELESS,           DXGI_FORMAT_BC1_TYPELESS,       DXGI_FORMAT_BC2_TYPELESS,
        DXGI_FORMAT_BC3_TYPELESS,          DXGI_FORMAT_BC4_TYPELESS,       DXGI_FORMAT_BC5_TYPELESS,
        DXGI_FORMAT_B8G8R8A8_TYPELESS,     DXGI_FORMAT_B8G8R8X8_TYPELESS,  DXGI_FORMAT_BC6H_TYPELESS,
        DXGI_FORMAT_BC7_TYPELESS};
    const auto support = FormatSupport(desc.Format);
    const bool known = support && std::ranges::find(kTypeless, desc.Format) == kTypeless.end();
    struct Use
    {
        D3D12_RESOURCE_FLAGS Flag;
        D3D12_FORMAT_SUPPORT1 Needs;
    };
    constexpr std::array<Use, 3> kUses{
        Use{.Flag = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, .Needs = D3D12_FORMAT_SUPPORT1_RENDER_TARGET},
        Use{.Flag = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL, .Needs = D3D12_FORMAT_SUPPORT1_DEPTH_STENCIL},
        Use{.Flag = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
            .Needs = D3D12_FORMAT_SUPPORT1_TYPED_UNORDERED_ACCESS_VIEW}};
    for (const Use& use : kUses)
    {
        if (known && (desc.Flags & use.Flag) != 0 && (*support & static_cast<uint32_t>(use.Needs)) == 0)
        {
            dropped |= use.Flag;
        }
    }
    if (dropped != D3D12_RESOURCE_FLAG_NONE)
    {
        desc.Flags &= ~dropped;
        try
        {
            Record(std::format("{} format {} flags {:#x}", method, static_cast<int>(desc.Format),
                               static_cast<int>(dropped)),
                   "not supported for the format on the desktop; dropped");
        }
        catch (...) // NOLINT(bugprone-empty-catch): recording is best effort.
        {
        }
    }
    return desc;
}

// The description a title made a resource with, kept for GetDesc.
void KeepConsoleDesc(HRESULT created, void** resource, const D3D12_RESOURCE_DESC& desc) noexcept
{
    if (SUCCEEDED(created) && resource != nullptr && *resource != nullptr)
    {
        static_cast<StandIn*>(*resource)->ConsoleDesc = desc;
    }
}

// D3D12_RESOURCE_DESC1 is D3D12_RESOURCE_DESC with the sampler feedback region after it.
constexpr D3D12_RESOURCE_DESC PlainDescription(const D3D12_RESOURCE_DESC1& desc) noexcept
{
    return D3D12_RESOURCE_DESC{.Dimension = desc.Dimension,
                               .Alignment = desc.Alignment,
                               .Width = desc.Width,
                               .Height = desc.Height,
                               .DepthOrArraySize = desc.DepthOrArraySize,
                               .MipLevels = desc.MipLevels,
                               .Format = desc.Format,
                               .SampleDesc = desc.SampleDesc,
                               .Layout = desc.Layout,
                               .Flags = desc.Flags};
}

D3D12_RESOURCE_DESC DesktopDescription(const D3D12_RESOURCE_DESC1& console, std::string_view method) noexcept
{
    return DesktopDescription(PlainDescription(console), method);
}

// Titles keep state of their own inside console command lists: a test title's compute passes write 32
// bytes at offset 0x544 of each list it records into (observed by filling the memory after a list
// stand-in with a pattern). List stand-ins carry room for that, so those writes don't land in
// whatever the heap put next to them.
constexpr size_t kListStateBytes = 0x1000;

struct ListStandIn
{
    StandIn Base;
    std::array<std::byte, kListStateBytes> State{};
};
static_assert(std::is_standard_layout_v<ListStandIn>, "a list stand-in starts with its StandIn");

const SlotFunction* VtableFor(Kind kind) noexcept;

StandIn* Wrap(Kind kind, ComPtr<IUnknown> inner)
{
    auto set = [&](StandIn& object) noexcept
    {
        object.Vtable = VtableFor(kind);
        object.Type = kind;
        object.Inner = std::move(inner);
    };
    if (kind == Kind::List)
    {
        auto list = std::make_unique<ListStandIn>();
        set(list->Base);
        return &list.release()->Base;
    }
    auto object = std::make_unique<StandIn>();
    set(*object);
    return object.release();
}

// Frees a stand-in Wrap made, as the type it was made as.
[[gsl::suppress("type.1")]] void Destroy(StandIn* object) noexcept
{
    if (object->Type == Kind::List)
    {
        // A list stand-in's StandIn is its first member, at the same address.
        std::unique_ptr<ListStandIn>{reinterpret_cast<ListStandIn*>(object)}.reset();
        return;
    }
    std::unique_ptr<StandIn>{object}.reset();
}

bool IsStandIn(const void* object) noexcept;

// A register argument for the log: its value, and which stand-in it is if it's one of ours.
std::string Describe(uint64_t value);

// A list's bindings, made on first use; null if there's no memory for them.
ListBindings* BindingsOf(const StandIn* list) noexcept
{
    if (list == nullptr)
    {
        return nullptr;
    }
    if (!list->Bindings)
    {
        try
        {
            list->Bindings = std::make_unique<ListBindings>();
        }
        catch (...)
        {
            return nullptr;
        }
    }
    return list->Bindings.get();
}

// An allocator stand-in's user data pool, made on first use.
UserDataPool* PoolOf(void* allocator) noexcept
{
    if (!IsStandIn(allocator) || static_cast<StandIn*>(allocator)->Type != Kind::Allocator)
    {
        return nullptr;
    }
    auto& pool = static_cast<StandIn*>(allocator)->Pool;
    if (!pool)
    {
        try
        {
            pool = std::make_unique<UserDataPool>();
        }
        catch (...)
        {
            return nullptr;
        }
    }
    return pool.get();
}

// The user data a pipeline stand-in's recompiled shaders read; null for other pipelines.
std::shared_ptr<const PipelineUserData> UserDataOf(const void* pipeline) noexcept
{
    return IsStandIn(pipeline) ? static_cast<const StandIn*>(pipeline)->UserData : nullptr;
}

std::shared_ptr<const std::wstring> LabelOf(const void* pipeline) noexcept
{
    return IsStandIn(pipeline) ? static_cast<const StandIn*>(pipeline)->Label : nullptr;
}

std::shared_ptr<NativeGraphics> NativeOf(const void* pipeline) noexcept
{
    return IsStandIn(pipeline) ? static_cast<const StandIn*>(pipeline)->Native : nullptr;
}

// A list's pipeline is set: its user data, label and, for a native graphics one, its desktop pipelines.
void NotePipeline(ListBindings& bindings, const void* pipeline) noexcept
{
    bindings.Pipeline = UserDataOf(pipeline);
    bindings.Label = LabelOf(pipeline);
    bindings.Native = NativeOf(pipeline);
    bindings.Applied = nullptr;
}

// A list starts over (created or reset): nothing bound, user data from `allocator`.
void ResetBindings(const StandIn* list, void* allocator, const void* pipeline) noexcept
{
    if (ListBindings* const bindings = BindingsOf(list))
    {
        bindings->Graphics.clear();
        bindings->Compute.clear();
        bindings->GraphicsMemory.reset();
        bindings->ComputeMemory.reset();
        bindings->Views.reset();
        bindings->Targets = {};
        NotePipeline(*bindings, pipeline);
        bindings->Pool = PoolOf(allocator);
    }
    if (list != nullptr && RemovalDataEnabled())
    {
        ForgetWork(list->Inner.Get());
    }
}

// The root arguments the list's graphics or compute root signature has.
RootArguments* ArgumentsOf(const StandIn* list, bool compute) noexcept
{
    ListBindings* const bindings = BindingsOf(list);
    if (bindings == nullptr)
    {
        return nullptr;
    }
    return compute ? &bindings->Compute : &bindings->Graphics;
}

void NoteRootSignature(const StandIn* list, bool compute, const void* signature) noexcept
{
    if (ListBindings* const bindings = BindingsOf(list))
    {
        (compute ? bindings->Compute : bindings->Graphics).clear();
        const std::optional<uint32_t> memory =
            IsStandIn(signature) ? static_cast<const StandIn*>(signature)->MemoryParameter : std::nullopt;
        (compute ? bindings->ComputeMemory : bindings->GraphicsMemory) = memory;
    }
}

void NoteRootAddress(const StandIn* list, bool compute, uint32_t parameter, uint64_t address) noexcept
{
    try
    {
        if (RootArguments* const arguments = ArgumentsOf(list, compute))
        {
            (*arguments)[parameter].Address = address;
        }
    }
    catch (...) // NOLINT(bugprone-empty-catch): the user data then lacks it.
    {
    }
}

[[gsl::suppress("bounds.1")]] void NoteRootConstants(const StandIn* list, bool compute, uint32_t parameter,
                                                     uint32_t count, const void* data, uint32_t offset) noexcept
{
    try
    {
        if (RootArguments* const arguments = ArgumentsOf(list, compute); arguments != nullptr && data != nullptr)
        {
            SetRootConstants(*arguments, parameter, std::span(static_cast<const uint32_t*>(data), count), offset);
        }
    }
    catch (...) // NOLINT(bugprone-empty-catch): the user data then lacks them.
    {
    }
}

// Before a draw or dispatch with recompiled shaders: their user data, written to the allocator's memory now,
// the memory views and the page table. False if they can't be bound; the work is then skipped, since the
// shaders would read unbound views.
[[gsl::suppress("f.6"), gsl::suppress("type.1")]] bool BindStageUserData(const StandIn* self,
                                                                         ID3D12GraphicsCommandList& list, bool compute,
                                                                         std::string_view method) noexcept
{
    const ListBindings* const bindings = self == nullptr ? nullptr : self->Bindings.get();
    if (bindings == nullptr || bindings->Pipeline == nullptr)
    {
        return true;
    }
    try
    {
        const PipelineUserData& pipeline = *bindings->Pipeline;
        const auto parameter = compute ? bindings->ComputeMemory : bindings->GraphicsMemory;
        const D3D12_GPU_VIRTUAL_ADDRESS pages = UnifiedMemory::Instance().Shaders().PageTable();
        std::string_view missing;
        if (!parameter)
        {
            missing = "the root signature has no memory parameters";
        }
        else if (!bindings->Views)
        {
            missing = "no view heap with memory views is set";
        }
        else if (bindings->Pool == nullptr || pages == 0)
        {
            missing = "no memory for user data";
        }
        if (!missing.empty())
        {
            Record(std::format("{} with recompiled shaders", method), std::format("skipped: {}", missing));
            return false;
        }
        std::array<uint32_t, size_t{kUserSgprs} * 2> values{};
        const auto first = StageUserSgprs(compute ? pipeline.Compute : pipeline.Vertex,
                                          compute ? bindings->Compute : bindings->Graphics);
        std::ranges::copy(first, values.begin());
        if (!compute)
        {
            std::ranges::copy(StageUserSgprs(pipeline.Pixel, bindings->Graphics), values.begin() + kUserSgprs);
        }
        const uint64_t address =
            bindings->Pool->Allocate(std::span(values).first(compute ? kUserSgprs : values.size()));
        if (address == 0)
        {
            Record(std::format("{} with recompiled shaders", method), "skipped: no memory for user data");
            return false;
        }
        const std::array<uint32_t, 2> words{static_cast<uint32_t>(address), static_cast<uint32_t>(address >> 32)};
        if (compute)
        {
            list.SetComputeRootDescriptorTable(*parameter, *bindings->Views);
            list.SetComputeRootShaderResourceView(*parameter + 1, pages);
            list.SetComputeRoot32BitConstants(*parameter + 2, 2, words.data(), 0);
        }
        else
        {
            list.SetGraphicsRootDescriptorTable(*parameter, *bindings->Views);
            list.SetGraphicsRootShaderResourceView(*parameter + 1, pages);
            list.SetGraphicsRoot32BitConstants(*parameter + 2, 2, words.data(), 0);
        }
        return true;
    }
    catch (...)
    {
        return false;
    }
}

// BindStageUserData, then, with removal data on, notes the shaders the work about to be recorded runs.
bool BindUserData(const StandIn* self, ID3D12GraphicsCommandList& list, bool compute, std::string_view method) noexcept
{
    if (!BindStageUserData(self, list, compute, method))
    {
        return false;
    }
    if (RemovalDataEnabled())
    {
        const ListBindings* const bindings = self == nullptr ? nullptr : self->Bindings.get();
        NoteWork(&list, bindings != nullptr && bindings->Label != nullptr ? std::wstring_view(*bindings->Label)
                                                                          : std::wstring_view());
    }
    return true;
}

template <typename Interface>
Interface* InnerAs(const StandIn* self) noexcept
{
    return self == nullptr ? nullptr : static_cast<Interface*>(self->Inner.Get());
}

// IDXGIDevice for the console device, which a retail title asks it for (and then for its adapter) while
// setting the device up. A desktop D3D12 device doesn't answer it, so this one stands in: its adapter is
// the desktop device's, so everything the title does from there on is the desktop's DXGI.
class DxgiDeviceStandIn final : public IDXGIDevice
{
public:
    explicit DxgiDeviceStandIn(ComPtr<IDXGIAdapter> adapter) noexcept
        : m_adapter(std::move(adapter))
    {
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** object) noexcept override
    {
        if (object == nullptr)
        {
            return E_POINTER;
        }
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IDXGIObject) || riid == __uuidof(IDXGIDevice))
        {
            AddRef();
            *object = static_cast<IDXGIDevice*>(this);
            return S_OK;
        }
        *object = nullptr;
        return E_NOINTERFACE;
    }

    ULONG STDMETHODCALLTYPE AddRef() noexcept override { return ++m_references; }

    ULONG STDMETHODCALLTYPE Release() noexcept override
    {
        const ULONG remaining = --m_references;
        if (remaining == 0)
        {
            std::unique_ptr<DxgiDeviceStandIn>{this}.reset();
        }
        return remaining;
    }

    HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID /*name*/, UINT /*size*/, const void* /*data*/) noexcept override
    {
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID /*name*/, const IUnknown* /*data*/) noexcept override
    {
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID /*name*/, UINT* /*size*/, void* /*data*/) noexcept override
    {
        return DXGI_ERROR_NOT_FOUND;
    }

    HRESULT STDMETHODCALLTYPE GetParent(REFIID riid, void** parent) override
    {
        return m_adapter->QueryInterface(riid, parent);
    }

    HRESULT STDMETHODCALLTYPE GetAdapter(IDXGIAdapter** adapter) noexcept override
    {
        return adapter == nullptr ? E_POINTER : m_adapter.CopyTo(adapter);
    }

    HRESULT STDMETHODCALLTYPE CreateSurface(const DXGI_SURFACE_DESC* /*desc*/, UINT /*count*/, DXGI_USAGE /*usage*/,
                                            const DXGI_SHARED_RESOURCE* /*shared*/,
                                            IDXGISurface** /*surface*/) noexcept override
    {
        return E_NOTIMPL;
    }

    HRESULT STDMETHODCALLTYPE QueryResourceResidency(IUnknown* const* /*resources*/, DXGI_RESIDENCY* /*status*/,
                                                     UINT /*count*/) noexcept override
    {
        return E_NOTIMPL;
    }

    HRESULT STDMETHODCALLTYPE SetGPUThreadPriority(INT priority) noexcept override
    {
        m_priority = priority;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE GetGPUThreadPriority(INT* priority) noexcept override
    {
        if (priority == nullptr)
        {
            return E_POINTER;
        }
        *priority = m_priority;
        return S_OK;
    }

private:
    ComPtr<IDXGIAdapter> m_adapter;
    std::atomic<ULONG> m_references{1};
    INT m_priority = 0;
};

// The device's desktop adapter, as the console's: its outputs are the displays. On a laptop the GPU
// that renders often drives no display (they're on the integrated GPU), where a console title's device
// set-up fails, so the displays come from the adapters that have them. Everything else is the adapter's.
class DisplayAdapter final : public IDXGIAdapter
{
public:
    DisplayAdapter(ComPtr<IDXGIAdapter> inner, std::vector<ComPtr<IDXGIOutput>> outputs) noexcept
        : m_inner(std::move(inner))
        , m_outputs(std::move(outputs))
    {
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** object) override
    {
        if (object == nullptr)
        {
            return E_POINTER;
        }
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IDXGIObject) || riid == __uuidof(IDXGIAdapter))
        {
            AddRef();
            *object = static_cast<IDXGIAdapter*>(this);
            return S_OK;
        }
        return m_inner->QueryInterface(riid, object); // Later adapter interfaces are the desktop adapter's.
    }

    ULONG STDMETHODCALLTYPE AddRef() noexcept override { return ++m_references; }

    ULONG STDMETHODCALLTYPE Release() noexcept override
    {
        const ULONG remaining = --m_references;
        if (remaining == 0)
        {
            std::unique_ptr<DisplayAdapter>{this}.reset();
        }
        return remaining;
    }

    HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID name, UINT size, const void* data) override
    {
        return m_inner->SetPrivateData(name, size, data);
    }

    HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID name, const IUnknown* data) override
    {
        return m_inner->SetPrivateDataInterface(name, data);
    }

    HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID name, UINT* size, void* data) override
    {
        return m_inner->GetPrivateData(name, size, data);
    }

    HRESULT STDMETHODCALLTYPE GetParent(REFIID riid, void** parent) override
    {
        return m_inner->GetParent(riid, parent);
    }

    HRESULT STDMETHODCALLTYPE EnumOutputs(UINT index, IDXGIOutput** output) override
    {
        if (output == nullptr)
        {
            return E_POINTER;
        }
        if (index >= m_outputs.size())
        {
            *output = nullptr;
            return DXGI_ERROR_NOT_FOUND;
        }
        return m_outputs.at(index).CopyTo(output);
    }

    HRESULT STDMETHODCALLTYPE GetDesc(DXGI_ADAPTER_DESC* desc) override { return m_inner->GetDesc(desc); }

    HRESULT STDMETHODCALLTYPE CheckInterfaceSupport(REFGUID name, LARGE_INTEGER* version) override
    {
        return m_inner->CheckInterfaceSupport(name, version);
    }

private:
    ComPtr<IDXGIAdapter> m_inner;
    std::vector<ComPtr<IDXGIOutput>> m_outputs;
    std::atomic<ULONG> m_references{1};
};

// Every output of `adapter`.
std::vector<ComPtr<IDXGIOutput>> OutputsOf(IDXGIAdapter& adapter)
{
    std::vector<ComPtr<IDXGIOutput>> outputs;
    ComPtr<IDXGIOutput> output;
    for (UINT index = 0; adapter.EnumOutputs(index, &output) != DXGI_ERROR_NOT_FOUND; ++index)
    {
        outputs.push_back(output);
    }
    return outputs;
}

// The desktop adapter a device is on, with the displays as its outputs.
ComPtr<IDXGIAdapter> AdapterOf(ID3D12Device& device)
{
    ComPtr<IDXGIFactory4> factory;
    ComPtr<IDXGIAdapter> adapter;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) ||
        FAILED(factory->EnumAdapterByLuid(device.GetAdapterLuid(), IID_PPV_ARGS(&adapter))))
    {
        return nullptr;
    }
    auto outputs = OutputsOf(*adapter.Get());
    ComPtr<IDXGIAdapter> other;
    for (UINT index = 0; outputs.empty() && factory->EnumAdapters(index, &other) != DXGI_ERROR_NOT_FOUND; ++index)
    {
        outputs = OutputsOf(*other.Get());
    }
    ComPtr<IDXGIAdapter> display;
    display.Attach(std::make_unique<DisplayAdapter>(std::move(adapter), std::move(outputs)).release());
    return display;
}

HRESULT QueryInterface(StandIn* self, uint64_t riid, uint64_t object)
{
    auto* const out = std::bit_cast<void**>(object);
    const auto* const id = std::bit_cast<const GUID*>(riid);
    if (out == nullptr || id == nullptr)
    {
        return E_POINTER;
    }
    if (*id == __uuidof(IDXGIDevice) && self->Type == Kind::Device)
    {
        auto* const device = InnerAs<ID3D12Device>(self);
        auto adapter = device == nullptr ? nullptr : AdapterOf(*device);
        Record(std::format("{}::QueryInterface {}", NameOf(self->Type), FormatGuid(*id)),
               adapter ? "IDXGIDevice over the desktop adapter" : "IDXGIDevice without a desktop adapter");
        if (!adapter)
        {
            *out = nullptr;
            return E_NOINTERFACE;
        }
        *out = static_cast<IDXGIDevice*>(std::make_unique<DxgiDeviceStandIn>(std::move(adapter)).release());
        return S_OK;
    }
    Record(std::format("{}::QueryInterface {}", NameOf(self->Type), FormatGuid(*id)), "recording stand-in");
    self->References.fetch_add(1);
    *out = self;
    return S_OK;
}

// Unconfirmed slots record themselves; 0-2 are IUnknown.
template <size_t Slot>
[[gsl::suppress("con.3")]] HRESULT STDMETHODCALLTYPE Dispatch(StandIn* self, uint64_t first, uint64_t second,
                                                              uint64_t third, uint64_t fourth, uint64_t fifth) noexcept
{
    if (self == nullptr)
    {
        return E_POINTER;
    }
    if constexpr (Slot == 0)
    {
        return ToHresult(Kernel::GuardHResult("stand-in QueryInterface",
                                              [&] { return FromHresult(QueryInterface(self, first, second)); }));
    }
    else if constexpr (Slot == 1)
    {
        return std::bit_cast<HRESULT>(self->References.fetch_add(1) + 1);
    }
    else if constexpr (Slot == 2)
    {
        const uint32_t remaining = self->References.fetch_sub(1) - 1;
        if (remaining == 0)
        {
            Destroy(self);
        }
        return std::bit_cast<HRESULT>(remaining);
    }
    else
    {
        try
        {
            // The first hit is logged with its register arguments, which is what matches a slot to a method.
            Record(std::format("{}::slot{:03}", NameOf(self->Type), Slot),
                   std::format("recording stand-in; arguments {}, {}, {}, {}, {}; called from {:#x}", Describe(first),
                               Describe(second), Describe(third), Describe(fourth), Describe(fifth),
                               std::bit_cast<uintptr_t>(_ReturnAddress())));
        }
        catch (...) // NOLINT(bugprone-empty-catch): recording is best effort.
        {
        }
        return E_NOTIMPL;
    }
}

// Console-only calls OpenEra deliberately does nothing for: recorded (with arguments on the first
// call) and answered with success. Used for the console display set-up, which OpenEra replaces with
// its own presentation (#121).
template <size_t Slot>
[[gsl::suppress("con.3")]] HRESULT STDMETHODCALLTYPE Ignore(StandIn* self, uint64_t first, uint64_t second,
                                                            uint64_t third, uint64_t fourth, uint64_t fifth) noexcept
{
    if (self == nullptr)
    {
        return E_POINTER;
    }
    try
    {
        Record(std::format("{}::slot{:03} ignored", NameOf(self->Type), Slot),
               std::format("console-only; arguments {}, {}, {}, {}, {}", Describe(first), Describe(second),
                           Describe(third), Describe(fourth), Describe(fifth)));
    }
    catch (...) // NOLINT(bugprone-empty-catch): recording is best effort.
    {
    }
    return S_OK;
}

template <size_t... Slots>
constexpr std::array<SlotFunction, sizeof...(Slots)> MakeRecordingVtable(
    std::index_sequence<Slots...> /*slots*/) noexcept
{
    return {&Dispatch<Slots>...};
}

using Vtable = std::array<SlotFunction, kRecordedSlots>;

// Creates `Desktop` through `create` and returns it to the title as a `kind` stand-in.
template <typename Desktop, typename Create>
HRESULT CreateChild(Kind kind, REFIID riid, void** out, std::string_view method, Create create) noexcept
{
    return ToHresult(Kernel::GuardHResult(
        method,
        [&]() -> Kernel::HResult
        {
            if (out == nullptr)
            {
                return FromHresult(E_POINTER);
            }
            *out = nullptr;
            if (riid != __uuidof(Desktop))
            {
                Record(std::format("{} {}", method, FormatGuid(riid)), "asked for a console-only interface ID");
            }
            ComPtr<Desktop> desktop;
            const HRESULT result = create(desktop);
            if (FAILED(result))
            {
                Record(std::format("{} {:#x}", method, std::bit_cast<uint32_t>(result)),
                       "the desktop device refused it");
                if (result == DXGI_ERROR_DEVICE_REMOVED)
                {
                    if (const auto device = UnifiedMemory::Instance().Device())
                    {
                        ReportRemoval(*device.Get());
                    }
                }
                return FromHresult(result);
            }
            *out = Wrap(kind, std::move(desktop));
            return Kernel::kHResultOk;
        }));
}

// ---- Confirmed slots ---------------------------------------------------------
// Each forwards to the desktop method in the same slot, and is listed with the
// observation that confirmed it (CONTRIBUTING: observing undocumented interfaces).

// device slot 8: CreateCommandQueue. A known first call after device creation landed here.
HRESULT STDMETHODCALLTYPE DeviceCreateCommandQueue(const StandIn* self, const D3D12_COMMAND_QUEUE_DESC* desc,
                                                   REFIID riid, void** queue) noexcept
{
    auto* const device = InnerAs<ID3D12Device>(self);
    if (device == nullptr)
    {
        Record("device::slot008", "no desktop device");
        return E_NOTIMPL;
    }
    return CreateChild<ID3D12CommandQueue>(Kind::Queue, riid, queue, "device::CreateCommandQueue",
                                           [&](ComPtr<ID3D12CommandQueue>& created) noexcept
                                           { return device->CreateCommandQueue(desc, IID_PPV_ARGS(&created)); });
}

// device slot 48: the console's queue creation, (description, riid, out). Its description is the queue's
// type and flags, then the engine or pipe and the queue on it in place of the priority and node mask.
// Observed creating four queues during a retail title's device set-up. The desktop driver picks its own
// engines, so the queue is made from the type and flags.
struct QueueDescX
{
    uint32_t Type;
    uint32_t Flags;
    uint32_t EngineOrPipe;
    uint32_t Queue;
};
static_assert(sizeof(QueueDescX) == 16);

HRESULT STDMETHODCALLTYPE DeviceCreateCommandQueueX(const StandIn* self, const QueueDescX* desc, REFIID riid,
                                                    void** queue) noexcept
{
    if (desc == nullptr)
    {
        return E_INVALIDARG;
    }
    const D3D12_COMMAND_QUEUE_DESC desktop{.Type = static_cast<D3D12_COMMAND_LIST_TYPE>(desc->Type),
                                           .Priority = D3D12_COMMAND_QUEUE_PRIORITY_NORMAL,
                                           .Flags = static_cast<D3D12_COMMAND_QUEUE_FLAGS>(desc->Flags),
                                           .NodeMask = 0};
    return DeviceCreateCommandQueue(self, &desktop, riid, queue);
}

// device slot 26: GetCustomHeapProperties, which returns its 20-byte structure through a hidden pointer.
// Observed with that pointer first and the device second, then the node mask (1) and the heap type (1,
// default), during a retail title's device set-up. Answered with the desktop device's properties, since
// its heaps are made on that device.
[[gsl::suppress("f.6")]] D3D12_HEAP_PROPERTIES* STDMETHODCALLTYPE DeviceGetCustomHeapProperties(
    D3D12_HEAP_PROPERTIES* result, const StandIn* self, UINT nodeMask, D3D12_HEAP_TYPE type) noexcept
{
    auto* const device = InnerAs<ID3D12Device>(self);
    if (result == nullptr)
    {
        return result;
    }
    if (device == nullptr)
    {
        Record("device::GetCustomHeapProperties", "no desktop device");
        *result = D3D12_HEAP_PROPERTIES{.Type = D3D12_HEAP_TYPE_CUSTOM,
                                        .CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
                                        .MemoryPoolPreference = D3D12_MEMORY_POOL_UNKNOWN,
                                        .CreationNodeMask = 0,
                                        .VisibleNodeMask = 0};
        return result;
    }
    *result = device->GetCustomHeapProperties(nodeMask, type);
    return result;
}

// device slot 9: CreateCommandAllocator. The known next call (after the queue) landed here.
HRESULT STDMETHODCALLTYPE DeviceCreateCommandAllocator(const StandIn* self, D3D12_COMMAND_LIST_TYPE type, REFIID riid,
                                                       void** allocator) noexcept
{
    auto* const device = InnerAs<ID3D12Device>(self);
    if (device == nullptr)
    {
        Record("device::slot009", "no desktop device");
        return E_NOTIMPL;
    }
    return CreateChild<ID3D12CommandAllocator>(
        Kind::Allocator, riid, allocator, "device::CreateCommandAllocator",
        [&](ComPtr<ID3D12CommandAllocator>& created) noexcept
        { return device->CreateCommandAllocator(type, IID_PPV_ARGS(&created)); });
}

// The desktop object behind an argument the title passes back, if it's one of our stand-ins.
// Each stand-in's Inner was stored from that exact interface, so the downcast is exact.
template <typename Interface>
[[gsl::suppress("type.2")]] Interface* Unwrap(void* object) noexcept
{
    if (object == nullptr || !IsStandIn(object))
    {
        return static_cast<Interface*>(object);
    }
    return static_cast<Interface*>(static_cast<StandIn*>(object)->Inner.Get());
}

// Where a buffer stand-in starts in the desktop buffer behind it (non-zero for views into unified memory).
uint64_t OffsetOf(void* resource) noexcept
{
    return resource != nullptr && IsStandIn(resource) ? static_cast<StandIn*>(resource)->Offset : 0;
}

// The desktop GPU address for one the title passes. Titles only get addresses in unified memory, or
// exposed for desktop resources by resource::GetGPUVirtualAddress. Any other is recorded and becomes 0: the
// desktop GPU can't reach it, and a null view reads zeros where an unknown address may fault.
D3D12_GPU_VIRTUAL_ADDRESS DesktopAddress(D3D12_GPU_VIRTUAL_ADDRESS address) noexcept
{
    if (address == 0)
    {
        return 0;
    }
    if (const auto desktop = UnifiedMemory::Instance().Translate(address))
    {
        return *desktop;
    }
    Record("list GPU address", "outside GPU-visible memory; made null");
    return 0;
}

// device slot 73: the console's CreateCommandList. Observed at the known call (after the
// allocators) as (description, allocator stand-in, null initial state, the desktop
// ID3D12GraphicsCommandList IID, out pointer). The description is four 32-bit fields: the desktop list
// type, flags, the node mask and a barrier batch size. A test build passed only the type (direct,
// bundle, compute and copy, #112); a retail title passes direct lists with flags 2 and node mask 1.
// The type and node mask are forwarded; flags and the batch size have no desktop equivalent and are
// recorded when set.
struct ListDescX
{
    uint32_t Type;
    uint32_t Flags;
    uint32_t NodeMask;
    uint32_t BarrierBatchSize;
};
static_assert(sizeof(ListDescX) == 16);

HRESULT STDMETHODCALLTYPE DeviceCreateCommandListConsole(const StandIn* self, const ListDescX* desc, void* allocator,
                                                         void* initialState, REFIID riid, void** list) noexcept
{
    auto* const device = InnerAs<ID3D12Device>(self);
    if (device == nullptr || desc == nullptr)
    {
        Record("device::slot073", "no desktop device, or no description");
        return E_NOTIMPL;
    }
    const uint32_t type = desc->Type;
    if (type > D3D12_COMMAND_LIST_TYPE_COPY)
    {
        try
        {
            Record(std::format("device::slot073 type {}", type), "command list type not observed yet");
        }
        catch (...) // NOLINT(bugprone-empty-catch): recording is best effort.
        {
        }
        return E_NOTIMPL;
    }
    if (desc->Flags != 0 || desc->BarrierBatchSize != 0)
    {
        try
        {
            Record(std::format("device::slot073 flags {:#x} barrier batch {}", desc->Flags, desc->BarrierBatchSize),
                   "no desktop equivalent; ignored");
        }
        catch (...) // NOLINT(bugprone-empty-catch): recording is best effort.
        {
        }
    }
    const uint32_t nodeMask = desc->NodeMask;
    const HRESULT result = CreateChild<ID3D12GraphicsCommandList>(
        Kind::List, riid, list, "device::CreateCommandList",
        [&](ComPtr<ID3D12GraphicsCommandList>& created) noexcept
        {
            return device->CreateCommandList(nodeMask, static_cast<D3D12_COMMAND_LIST_TYPE>(type),
                                             Unwrap<ID3D12CommandAllocator>(allocator),
                                             Unwrap<ID3D12PipelineState>(initialState), IID_PPV_ARGS(&created));
        });
    if (SUCCEEDED(result) && list != nullptr && *list != nullptr)
    {
        ResetBindings(static_cast<const StandIn*>(*list), allocator, initialState);
    }
    return result;
}

// device slot 36: CreateFence. Observed at the known call as (0, D3D12_FENCE_FLAG_NONE, the desktop
// ID3D12Fence IID, out pointer), the same as the desktop slot.
HRESULT STDMETHODCALLTYPE DeviceCreateFence(const StandIn* self, UINT64 initialValue, D3D12_FENCE_FLAGS flags,
                                            REFIID riid, void** fence) noexcept
{
    auto* const device = InnerAs<ID3D12Device>(self);
    if (device == nullptr)
    {
        Record("device::slot036", "no desktop device");
        return E_NOTIMPL;
    }
    return CreateChild<ID3D12Fence>(Kind::Fence, riid, fence, "device::CreateFence",
                                    [&](ComPtr<ID3D12Fence>& created) noexcept
                                    { return device->CreateFence(initialValue, flags, IID_PPV_ARGS(&created)); });
}

// list slot 9: Close. Observed as the known call right after the list was created, the same as
// the desktop slot.
// COM methods report failure through HRESULTs and never throw.
[[gsl::suppress("f.6")]] HRESULT STDMETHODCALLTYPE ListClose(const StandIn* self) noexcept
{
    auto* const list = InnerAs<ID3D12GraphicsCommandList>(self);
    return list == nullptr ? E_NOTIMPL : list->Close();
}

// Puts ShaderMemory's views at the end of a new shader-visible view heap, past the descriptors the title uses.
[[gsl::suppress("f.6")]] void AddMemoryViews(ID3D12Device& device, StandIn& heap) noexcept
{
    auto* const desktop = InnerAs<ID3D12DescriptorHeap>(&heap);
    if (desktop == nullptr || desktop->GetDesc().NumDescriptors < ShaderMemory::kViews)
    {
        return;
    }
    const uint64_t offset =
        static_cast<uint64_t>(device.GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV)) *
        (desktop->GetDesc().NumDescriptors - ShaderMemory::kViews);
    heap.ViewTable = D3D12_CPU_DESCRIPTOR_HANDLE{desktop->GetCPUDescriptorHandleForHeapStart().ptr + offset};
    heap.ViewTableGpu = D3D12_GPU_DESCRIPTOR_HANDLE{desktop->GetGPUDescriptorHandleForHeapStart().ptr + offset};
    UnifiedMemory::Instance().Shaders().AddViewTable(*heap.ViewTable);
}

// Gives a new heap its place in the title's memory (DescriptorRanges), sized for the descriptors the
// title asked for at the increment it's told. Without one, the title sees the desktop heap's start.
// COM methods report failure through HRESULTs and never throw.
[[gsl::suppress("f.6")]] void PlaceInTitleMemory(ID3D12Device& device, const D3D12_DESCRIPTOR_HEAP_DESC& desc,
                                                 StandIn& heap) noexcept
{
    auto* const desktop = InnerAs<ID3D12DescriptorHeap>(&heap);
    if (desktop == nullptr)
    {
        return;
    }
    const uint64_t increment = device.GetDescriptorHandleIncrementSize(desc.Type);
    const uint64_t bytes = increment * desc.NumDescriptors;
    void* const title = bytes == 0 ? nullptr : Kernel::AllocateThroughTitle(bytes, kDescriptorHeapAllocation);
    if (title == nullptr)
    {
        return;
    }
    const uint64_t titleDescriptors = desktop->GetDesc().NumDescriptors - (heap.ViewTable ? ShaderMemory::kViews : 0);
    const DescriptorRange range{.Title = std::bit_cast<uint64_t>(title),
                                .TitleBytes = bytes,
                                .Desktop = desktop->GetCPUDescriptorHandleForHeapStart().ptr,
                                .DesktopBytes = increment * titleDescriptors,
                                .Increment = increment};
    if (!DescriptorRanges::Instance().Add(range))
    {
        Kernel::FreeThroughTitle(title, kDescriptorHeapAllocation);
        return;
    }
    heap.TitleAddress.store(range.Title);
}

// device slot 14: CreateDescriptorHeap. Observed at the known call as (description, the desktop
// ID3D12DescriptorHeap IID, out pointer), the description reading Type 2 (RTV), 2 descriptors,
// no flags: the desktop slot, with the desktop D3D12_DESCRIPTOR_HEAP_DESC layout.
[[gsl::suppress("f.6")]] HRESULT STDMETHODCALLTYPE DeviceCreateDescriptorHeap(const StandIn* self,
                                                                              const D3D12_DESCRIPTOR_HEAP_DESC* desc,
                                                                              REFIID riid, void** heap) noexcept
{
    auto* const device = InnerAs<ID3D12Device>(self);
    if (device == nullptr)
    {
        Record("device::slot014", "no desktop device");
        return E_NOTIMPL;
    }
    // Shader-visible view heaps end with ShaderMemory's views, for recompiled shaders, when unified memory is on
    // this device.
    const bool shaderVisible = desc != nullptr && desc->Type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV &&
                               (desc->Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE) != 0;
    const bool views = shaderVisible && desc->NumDescriptors <= UINT_MAX - ShaderMemory::kViews &&
                       UnifiedMemory::Instance().Device().Get() == device;
    D3D12_DESCRIPTOR_HEAP_DESC asked{};
    if (desc != nullptr)
    {
        asked = *desc;
        asked.NumDescriptors += views ? ShaderMemory::kViews : 0;
    }
    const HRESULT created = CreateChild<ID3D12DescriptorHeap>(
        Kind::Heap, riid, heap, "device::CreateDescriptorHeap",
        [&](ComPtr<ID3D12DescriptorHeap>& created) noexcept
        {
            HRESULT result = device->CreateDescriptorHeap(desc == nullptr ? nullptr : &asked, IID_PPV_ARGS(&created));
            // A retail title asks for a shader-visible view heap of 1,245,184 descriptors, more than the
            // desktop's 1,000,000. It gets the most the desktop allows; indices past that would be lost.
            constexpr UINT kDesktopViewHeapLimit = 1'000'000;
            if (FAILED(result) && shaderVisible && asked.NumDescriptors > kDesktopViewHeapLimit)
            {
                D3D12_DESCRIPTOR_HEAP_DESC capped = asked;
                capped.NumDescriptors = kDesktopViewHeapLimit;
                result = device->CreateDescriptorHeap(&capped, IID_PPV_ARGS(&created));
                if (SUCCEEDED(result))
                {
                    try
                    {
                        Record(std::format("device::CreateDescriptorHeap {} descriptors", desc->NumDescriptors),
                               "shader-visible view heap capped at the desktop's 1,000,000");
                    }
                    catch (...) // NOLINT(bugprone-empty-catch): recording is best effort.
                    {
                    }
                }
            }
            if (FAILED(result) && desc != nullptr)
            {
                try
                {
                    Record(std::format("device::CreateDescriptorHeap type {} count {} flags {:#x} node mask {}",
                                       static_cast<int>(desc->Type), desc->NumDescriptors,
                                       static_cast<int>(desc->Flags), desc->NodeMask),
                           "refused description");
                }
                catch (...) // NOLINT(bugprone-empty-catch): recording is best effort.
                {
                }
            }
            return result;
        });
    if (SUCCEEDED(created) && desc != nullptr && heap != nullptr && *heap != nullptr)
    {
        auto& standIn = *static_cast<StandIn*>(*heap);
        if (views)
        {
            AddMemoryViews(*device, standIn);
        }
        PlaceInTitleMemory(*device, *desc, standIn);
    }
    return created;
}

// device slot 15: GetDescriptorHandleIncrementSize. Observed at the known call with argument 2
// (D3D12_DESCRIPTOR_HEAP_TYPE_RTV), the same as the desktop slot. Returns a UINT, not an HRESULT.
// The console's views take 32 bytes and its samplers 16; a desktop GPU's may differ. Titles that ask step
// their handles by the desktop's sizes, and heaps in title memory are laid out at those (PlaceInTitleMemory).
[[gsl::suppress("f.6")]] UINT STDMETHODCALLTYPE
DeviceGetDescriptorHandleIncrementSize(const StandIn* self, D3D12_DESCRIPTOR_HEAP_TYPE type) noexcept
{
    auto* const device = InnerAs<ID3D12Device>(self);
    const UINT increment = device == nullptr ? 0 : device->GetDescriptorHandleIncrementSize(type);
    static std::array<std::atomic<bool>, D3D12_DESCRIPTOR_HEAP_TYPE_NUM_TYPES> asked{};
    const auto index = static_cast<size_t>(type);
    if (index < asked.size() && !asked.at(index).exchange(true))
    {
        try
        {
            Record(std::format("device::GetDescriptorHandleIncrementSize type {}", index),
                   std::format("the desktop's {} bytes", increment));
        }
        catch (...) // NOLINT(bugprone-empty-catch): recording is best effort.
        {
        }
    }
    return increment;
}

// device slot 27: CreateCommittedResource. Observed for the back buffers as (heap properties,
// heap flags 0x8, a 2D texture description, initial state 0x100000, a clear value, then the
// riid and out pointer on the stack): the desktop slot and argument order. 0x100000 isn't a
// desktop state, so states the desktop doesn't have are recorded and created as COMMON (the
// desktop PRESENT state); a display heap flag the desktop refuses is dropped and recorded.
HRESULT STDMETHODCALLTYPE DeviceCreateCommittedResource(const StandIn* self, const D3D12_HEAP_PROPERTIES* heap,
                                                        D3D12_HEAP_FLAGS flags, const D3D12_RESOURCE_DESC* desc,
                                                        D3D12_RESOURCE_STATES state, const D3D12_CLEAR_VALUE* clear,
                                                        REFIID riid, void** resource) noexcept
{
    auto* const device = InnerAs<ID3D12Device>(self);
    if (device == nullptr)
    {
        Record("device::slot027", "no desktop device");
        return E_NOTIMPL;
    }
    // The bit seen on console back buffers, which no desktop state uses.
    constexpr uint32_t kConsoleDisplayState = 0x0010'0000;
    auto desktopState = state;
    if ((std::bit_cast<uint32_t>(state) & kConsoleDisplayState) != 0)
    {
        try
        {
            Record(std::format("device::CreateCommittedResource state {:#x}", std::bit_cast<uint32_t>(state)),
                   "not a desktop state; created as COMMON");
        }
        catch (...) // NOLINT(bugprone-empty-catch): recording is best effort.
        {
        }
        desktopState = D3D12_RESOURCE_STATE_COMMON;
    }
    const std::optional<D3D12_RESOURCE_DESC> desktopDesc =
        desc == nullptr ? std::nullopt : std::optional(WithDesktopFormat(*desc));
    const std::optional<D3D12_CLEAR_VALUE> desktopClear = DesktopClear(clear);
    const HRESULT created = CreateChild<ID3D12Resource>(
        Kind::Resource, riid, resource, "device::CreateCommittedResource",
        [&](ComPtr<ID3D12Resource>& created)
        {
            const D3D12_RESOURCE_DESC* const desktopDescription = desktopDesc ? &*desktopDesc : nullptr;
            const D3D12_CLEAR_VALUE* const desktopClearValue = Pointer(desktopClear);
            HRESULT result = device->CreateCommittedResource(heap, flags, desktopDescription, desktopState,
                                                             desktopClearValue, IID_PPV_ARGS(&created));
            if (FAILED(result) && (flags & D3D12_HEAP_FLAG_ALLOW_DISPLAY) != 0)
            {
                Record("device::CreateCommittedResource ALLOW_DISPLAY", "refused by the desktop; dropped");
                result =
                    device->CreateCommittedResource(heap, flags & ~D3D12_HEAP_FLAG_ALLOW_DISPLAY, desktopDescription,
                                                    desktopState, desktopClearValue, IID_PPV_ARGS(&created));
            }
            if (FAILED(result) && desktopDescription != nullptr)
            {
                const D3D12_RESOURCE_DESC fitted =
                    WithoutUnsupportedUses(*desktopDescription, "device::CreateCommittedResource");
                const bool cleared = (fitted.Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET |
                                                      D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)) != 0;
                result =
                    device->CreateCommittedResource(heap, flags & ~D3D12_HEAP_FLAG_ALLOW_DISPLAY, &fitted, desktopState,
                                                    cleared ? desktopClearValue : nullptr, IID_PPV_ARGS(&created));
            }
            return result;
        });
    if (SUCCEEDED(created) && resource != nullptr && *resource != nullptr)
    {
        static_cast<StandIn*>(*resource)->Display = (flags & D3D12_HEAP_FLAG_ALLOW_DISPLAY) != 0;
        RememberState(Unwrap<ID3D12Resource>(*resource), desktopState);
    }
    if (desc != nullptr)
    {
        KeepConsoleDesc(created, resource, *desc);
    }
    return created;
}

// device slot 39: CreateQueryHeap. Observed as (a timestamp heap description, the desktop ID3D12QueryHeap
// IID, out pointer): the desktop slot.
HRESULT STDMETHODCALLTYPE DeviceCreateQueryHeap(const StandIn* self, const D3D12_QUERY_HEAP_DESC* desc, REFIID riid,
                                                void** heap) noexcept
{
    auto* const device = InnerAs<ID3D12Device>(self);
    if (device == nullptr)
    {
        Record("device::slot039", "no desktop device");
        return E_NOTIMPL;
    }
    return CreateChild<ID3D12QueryHeap>(Kind::QueryHeap, riid, heap, "device::CreateQueryHeap",
                                        [&](ComPtr<ID3D12QueryHeap>& created) noexcept
                                        { return device->CreateQueryHeap(desc, IID_PPV_ARGS(&created)); });
}

// device slot 44: the console's placed resource at a GPU address. Observed as (GPU address, a buffer
// description, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, null clear value, the desktop ID3D12Resource IID,
// out pointer), the address one returned for GPU-visible memory. It's placed in unified memory.
HRESULT STDMETHODCALLTYPE DeviceCreatePlacedResourceX(const StandIn* self, D3D12_GPU_VIRTUAL_ADDRESS address,
                                                      const D3D12_RESOURCE_DESC* desc, D3D12_RESOURCE_STATES state,
                                                      const D3D12_CLEAR_VALUE* clear, REFIID riid,
                                                      void** resource) noexcept
{
    if (InnerAs<ID3D12Device>(self) == nullptr || desc == nullptr)
    {
        Record("device::slot044", "no desktop device");
        return E_NOTIMPL;
    }
    uint64_t offset = 0;
    const HRESULT created = CreateChild<ID3D12Resource>(
        Kind::Resource, riid, resource, "device::CreatePlacedResourceX",
        [&](ComPtr<ID3D12Resource>& placed) noexcept
        {
            const auto desktopClear = DesktopClear(clear);
            const HRESULT result = UnifiedMemory::Instance().CreatePlacedResource(
                address, WithoutUnsupportedUses(WithDesktopFormat(*desc), "device::CreatePlacedResourceX"), state,
                Pointer(desktopClear), placed, offset);
            if (FAILED(result))
            {
                try
                {
                    Record(std::format("device::CreatePlacedResourceX {:#x}", std::bit_cast<uint32_t>(result)),
                           std::format("at {:#x}, which isn't GPU-visible memory", address));
                }
                catch (...) // NOLINT(bugprone-empty-catch): recording is best effort.
                {
                }
            }
            return result;
        });
    if (SUCCEEDED(created) && resource != nullptr && *resource != nullptr)
    {
        auto* const standIn = static_cast<StandIn*>(*resource);
        standIn->TitleAddress.store(address);
        standIn->Offset = offset;
        RememberState(Unwrap<ID3D12Resource>(*resource), state);
        if (desc->Dimension != D3D12_RESOURCE_DIMENSION_BUFFER)
        {
            Record("device::CreatePlacedResourceX texture", "GPU-only; the CPU's writes to its memory aren't seen");
        }
        else if (offset != 0)
        {
            Record("device::CreatePlacedResourceX unaligned buffer", "a view into its allocation's backing buffer");
        }
    }
    KeepConsoleDesc(created, resource, *desc);
    return created;
}

// device slot 133: a resource at an address the title mapped itself, (address, D3D12_RESOURCE_DESC1,
// initial barrier layout, clear value, riid, out). Observed placing a retail title's resources in physical
// pages it mapped into placeholders of its own. In GPU-visible memory it's placed there, as at slot 44;
// elsewhere, or across physical pages that aren't mapped in order, a GPU-only resource stands in for it.
HRESULT STDMETHODCALLTYPE DeviceCreateResourceAtAddress(const StandIn* self, D3D12_GPU_VIRTUAL_ADDRESS address,
                                                        const D3D12_RESOURCE_DESC1* desc1, UINT /*layout*/,
                                                        const D3D12_CLEAR_VALUE* clear, REFIID riid,
                                                        void** resource) noexcept
{
    auto* const device = InnerAs<ID3D12Device>(self);
    if (device == nullptr || desc1 == nullptr)
    {
        Record("device::slot133", "no desktop device, or no description");
        return E_NOTIMPL;
    }
    const D3D12_RESOURCE_DESC desc = WithoutUnsupportedUses(
        DesktopDescription(*desc1, "device::CreateResourceAtAddress"), "device::CreateResourceAtAddress");
    if (UnifiedMemory::Instance().Translate(address))
    {
        const HRESULT placed =
            DeviceCreatePlacedResourceX(self, address, &desc, D3D12_RESOURCE_STATE_COMMON, clear, riid, resource);
        if (SUCCEEDED(placed))
        {
            KeepConsoleDesc(placed, resource, PlainDescription(*desc1));
            return placed;
        }
    }
    try
    {
        Record(std::format("device::CreateResourceAtAddress dimension {} format {} layout {} flags {:#x} "
                           "alignment {:#x} size {}x{}x{} mips {}",
                           static_cast<int>(desc.Dimension), static_cast<int>(desc.Format),
                           static_cast<int>(desc.Layout), static_cast<int>(desc.Flags), desc.Alignment, desc.Width,
                           desc.Height, desc.DepthOrArraySize, desc.MipLevels),
               "in memory the title mapped itself, which isn't GPU-visible; a GPU-only resource stands in");
    }
    catch (...) // NOLINT(bugprone-empty-catch): recording is best effort.
    {
    }
    const bool cleared =
        (desc.Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)) != 0;
    const D3D12_HEAP_PROPERTIES heap{.Type = D3D12_HEAP_TYPE_DEFAULT,
                                     .CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
                                     .MemoryPoolPreference = D3D12_MEMORY_POOL_UNKNOWN,
                                     .CreationNodeMask = 0,
                                     .VisibleNodeMask = 0};
    const D3D12_RESOURCE_DESC desktopDesc = WithDesktopFormat(desc);
    const auto desktopClear = DesktopClear(clear);
    const HRESULT created =
        CreateChild<ID3D12Resource>(Kind::Resource, riid, resource, "device::CreateResourceAtAddress",
                                    [&](ComPtr<ID3D12Resource>& standIn)
                                    {
                                        return device->CreateCommittedResource(
                                            &heap, D3D12_HEAP_FLAG_NONE, &desktopDesc, D3D12_RESOURCE_STATE_COMMON,
                                            cleared ? Pointer(desktopClear) : nullptr, IID_PPV_ARGS(&standIn));
                                    });
    if (SUCCEEDED(created) && resource != nullptr && *resource != nullptr)
    {
        static_cast<StandIn*>(*resource)->TitleAddress.store(address);
    }
    KeepConsoleDesc(created, resource, PlainDescription(*desc1));
    return created;
}

// device slot 127: CreateCommittedResource3 (ID3D12Device10's), (heap properties, heap flags,
// D3D12_RESOURCE_DESC1, initial barrier layout, clear value, protected session, castable format count and
// formats, riid, out). Observed in a retail title's texture set-up with the desktop ID3D12Resource IID. It's
// created as at slot 27, in COMMON as at slot 133.
[[gsl::suppress("f.6")]] HRESULT STDMETHODCALLTYPE DeviceCreateCommittedResource3(
    const StandIn* self, const D3D12_HEAP_PROPERTIES* heap, D3D12_HEAP_FLAGS flags, const D3D12_RESOURCE_DESC1* desc1,
    UINT /*layout*/, const D3D12_CLEAR_VALUE* clear, const void* session, UINT castableCount,
    const DXGI_FORMAT* /*castable*/, REFIID riid, void** resource) noexcept
{
    if (desc1 == nullptr)
    {
        Record("device::slot127", "no description");
        return E_INVALIDARG;
    }
    if (session != nullptr || castableCount != 0)
    {
        Record("device::CreateCommittedResource3", "protected session or castable formats; not used");
    }
    const D3D12_RESOURCE_DESC desc = DesktopDescription(*desc1, "device::CreateCommittedResource3");
    const bool cleared =
        (desc.Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)) != 0;
    const HRESULT created = DeviceCreateCommittedResource(self, heap, flags, &desc, D3D12_RESOURCE_STATE_COMMON,
                                                          cleared ? clear : nullptr, riid, resource);
    auto* const device = InnerAs<ID3D12Device>(self);
    if (SUCCEEDED(created) && device != nullptr && resource != nullptr && *resource != nullptr)
    {
        const uint64_t bytes = device->GetResourceAllocationInfo(0, 1, &desc).SizeInBytes;
        static_cast<StandIn*>(*resource)->TitleMemory = Kernel::AllocateThroughTitle(bytes, kResourceAllocation);
    }
    KeepConsoleDesc(created, resource, PlainDescription(*desc1));
    return created;
}

// heap slot 9: GetCPUDescriptorHandleForHeapStart. Observed returning the handle in the return
// register: a provisional 0x12340000 came back as the handles the title passed to the next
// view-creation calls (0x12340000, then 0x12340020). The desktop C++ method returns it through
// a hidden pointer instead, so this adapts the convention.
[[gsl::suppress("f.6")]] uint64_t STDMETHODCALLTYPE HeapGetCpuStart(const StandIn* self) noexcept
{
    auto* const heap = InnerAs<ID3D12DescriptorHeap>(self);
    if (heap == nullptr)
    {
        return 0;
    }
    const uint64_t title = self->TitleAddress.load();
    return title != 0 ? title : heap->GetCPUDescriptorHandleForHeapStart().ptr;
}

// Whether `resource` was made with `use`. A use the desktop couldn't give it was dropped when it was made
// (WithoutUnsupportedUses), and a view for that use would remove the device, so it isn't made.
[[gsl::suppress("f.6")]] bool MadeFor(ID3D12Resource* resource, D3D12_RESOURCE_FLAGS use,
                                      std::string_view method) noexcept
{
    if (resource == nullptr || (resource->GetDesc().Flags & use) != 0)
    {
        return true;
    }
    Record(method, "of a resource made without that use on the desktop; not made");
    return false;
}

// device slot 20: CreateRenderTargetView. Observed as (back buffer stand-in, null, handle), twice,
// with handles one RTV increment apart: the desktop slot.
[[gsl::suppress("f.6")]] void STDMETHODCALLTYPE
DeviceCreateRenderTargetView(const StandIn* self, void* resource, const D3D12_RENDER_TARGET_VIEW_DESC* desc,
                             D3D12_CPU_DESCRIPTOR_HANDLE handle) noexcept
{
    const auto desktop = DesktopHandle(handle, "device::CreateRenderTargetView");
    if (auto* const device = InnerAs<ID3D12Device>(self);
        device != nullptr && desktop &&
        MadeFor(Unwrap<ID3D12Resource>(resource), D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,
                "device::CreateRenderTargetView"))
    {
        auto view = desc == nullptr ? std::nullopt : std::optional(*desc);
        if (view)
        {
            view->Format = ToDesktopFormat(view->Format);
        }
        device->CreateRenderTargetView(Unwrap<ID3D12Resource>(resource), view ? &*view : nullptr, *desktop);
        ViewTargets::Instance().Set(*desktop, Unwrap<ID3D12Resource>(resource),
                                    view ? view->Format : DXGI_FORMAT_UNKNOWN);
    }
}

// device slot 18: CreateShaderResourceView. Observed as (texture stand-in, null, handle): the desktop slot.
[[gsl::suppress("f.6")]] void STDMETHODCALLTYPE
DeviceCreateShaderResourceView(const StandIn* self, void* resource, const D3D12_SHADER_RESOURCE_VIEW_DESC* desc,
                               D3D12_CPU_DESCRIPTOR_HANDLE handle) noexcept
{
    const auto desktop = DesktopHandle(handle, "device::CreateShaderResourceView");
    if (auto* const device = InnerAs<ID3D12Device>(self); device != nullptr && desktop)
    {
        auto view = desc == nullptr ? std::nullopt : std::optional(*desc);
        if (view)
        {
            view->Format = ToDesktopFormat(view->Format);
        }
        device->CreateShaderResourceView(Unwrap<ID3D12Resource>(resource), view ? &*view : nullptr, *desktop);
    }
}

// device slot 22: CreateSampler (desktop slot).
[[gsl::suppress("f.6")]] void STDMETHODCALLTYPE DeviceCreateSampler(const StandIn* self, const D3D12_SAMPLER_DESC* desc,
                                                                    D3D12_CPU_DESCRIPTOR_HANDLE handle) noexcept
{
    const auto desktop = DesktopHandle(handle, "device::CreateSampler");
    if (auto* const device = InnerAs<ID3D12Device>(self); device != nullptr && desc != nullptr && desktop)
    {
        device->CreateSampler(desc, *desktop);
    }
}

// The console's sampler description (device slot 61), 27 words naming the GPU's sampler fields: flags,
// magnification, minification, mip and depth filters, filter mode, three address modes, minimum and maximum
// LOD, LOD bias, a second bias, anisotropy with its bias and threshold, comparison, border color, then tuning.
struct alignas(4) ConsoleSamplerDesc
{
    std::array<uint32_t, 27> Words;
};
static_assert(sizeof(ConsoleSamplerDesc) == 108);

// A console sampler description as the desktop's. Filters: point 0, bilinear 1, anisotropic point 2,
// anisotropic bilinear 3 (magnification and minification); none 0, point 1, linear 2 (mip). Modes: plain 0,
// minimum 1, maximum 2. Address modes and comparison functions are numbered as on the desktop.
D3D12_SAMPLER_DESC DesktopSampler(const ConsoleSamplerDesc& console) noexcept
{
    const auto word = [&](size_t index) noexcept { return console.Words.at(index); };
    const auto real = [&](size_t index) noexcept { return std::bit_cast<float>(console.Words.at(index)); };
    const auto finite = [](float value, float fallback) noexcept
    { return std::isnan(value) ? fallback : std::clamp(value, -D3D12_FLOAT32_MAX, D3D12_FLOAT32_MAX); };
    const auto address = [&](size_t index) noexcept
    {
        const uint32_t mode = word(index);
        return mode >= D3D12_TEXTURE_ADDRESS_MODE_WRAP && mode <= D3D12_TEXTURE_ADDRESS_MODE_MIRROR_ONCE
                   ? static_cast<D3D12_TEXTURE_ADDRESS_MODE>(mode)
                   : D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    };
    constexpr uint32_t kAnisotropicPoint = 2;
    const uint32_t magnify = word(1);
    const uint32_t minify = word(2);
    const uint32_t mip = word(3);
    const uint32_t mode = word(5);
    const uint32_t compare = word(16);
    const bool anisotropic = magnify >= kAnisotropicPoint || minify >= kAnisotropicPoint;
    const auto linear = [](uint32_t filter) noexcept { return filter == 1 || filter == 3 ? 1U : 0U; };
    // A real test (LESS to GREATER_EQUAL) makes a comparison sampler; never and always don't.
    const bool compares = compare >= D3D12_COMPARISON_FUNC_LESS && compare <= D3D12_COMPARISON_FUNC_GREATER_EQUAL;
    uint32_t reduction = compares ? 1U : 0U; // D3D12_FILTER_REDUCTION_TYPE
    if (mode == 1 || mode == 2)
    {
        reduction = mode + 1; // Minimum, maximum.
    }
    constexpr uint32_t kAnisotropicFilter = 0x55;
    const uint32_t filter =
        anisotropic ? kAnisotropicFilter : (linear(minify) << 4U) | (linear(magnify) << 2U) | (mip == 2 ? 1U : 0U);
    const float minLod = finite(real(9), 0.0F);
    // Without a mip filter the console samples at the minimum LOD.
    const float maxLod = mip == 0 ? minLod : std::max(finite(real(10), minLod), minLod);
    const float bias = real(11);
    return D3D12_SAMPLER_DESC{
        .Filter = static_cast<D3D12_FILTER>((reduction << 7U) | filter),
        .AddressU = address(6),
        .AddressV = address(7),
        .AddressW = address(8),
        .MipLODBias = std::isnan(bias) ? 0.0F : std::clamp(bias, D3D12_MIP_LOD_BIAS_MIN, D3D12_MIP_LOD_BIAS_MAX),
        .MaxAnisotropy = anisotropic ? std::clamp<uint32_t>(word(13), 1, D3D12_MAX_MAXANISOTROPY) : 1,
        .ComparisonFunc = reduction == 1 ? static_cast<D3D12_COMPARISON_FUNC>(compare) : D3D12_COMPARISON_FUNC_NEVER,
        .BorderColor = {real(17), real(18), real(19), real(20)},
        .MinLOD = minLod,
        .MaxLOD = maxLod};
}

// device slot 61: the console's CreateSampler, (ConsoleSamplerDesc, handle). Observed in a retail title
// building samplers from its packed sampler states, then copying each into place with slot 24.
[[gsl::suppress("f.6")]] void STDMETHODCALLTYPE DeviceCreateSamplerConsole(const StandIn* self,
                                                                           const ConsoleSamplerDesc* desc,
                                                                           D3D12_CPU_DESCRIPTOR_HANDLE handle) noexcept
{
    if (desc != nullptr)
    {
        const D3D12_SAMPLER_DESC desktop = DesktopSampler(*desc);
        DeviceCreateSampler(self, &desktop, handle);
    }
}

// device slot 24: CopyDescriptorsSimple (desktop slot). Observed as (1, destination, source, 1 (sampler)).
[[gsl::suppress("f.6")]] void STDMETHODCALLTYPE DeviceCopyDescriptorsSimple(const StandIn* self, UINT count,
                                                                            D3D12_CPU_DESCRIPTOR_HANDLE destination,
                                                                            D3D12_CPU_DESCRIPTOR_HANDLE source,
                                                                            D3D12_DESCRIPTOR_HEAP_TYPE type) noexcept
{
    const auto to = DesktopHandle(destination, "device::CopyDescriptorsSimple");
    const auto from = DesktopHandle(source, "device::CopyDescriptorsSimple");
    if (auto* const device = InnerAs<ID3D12Device>(self); device != nullptr && to && from && count != 0)
    {
        device->CopyDescriptorsSimple(count, *to, *from, type);
    }
}

// device slot 23: CopyDescriptors (desktop slot), each range's start made the desktop's.
[[gsl::suppress("f.6")]] void STDMETHODCALLTYPE
DeviceCopyDescriptors(const StandIn* self, UINT destinationRanges, const D3D12_CPU_DESCRIPTOR_HANDLE* destinationStarts,
                      const UINT* destinationSizes, UINT sourceRanges, const D3D12_CPU_DESCRIPTOR_HANDLE* sourceStarts,
                      const UINT* sourceSizes, D3D12_DESCRIPTOR_HEAP_TYPE type) noexcept
{
    auto* const device = InnerAs<ID3D12Device>(self);
    if (device == nullptr || destinationStarts == nullptr || sourceStarts == nullptr)
    {
        return;
    }
    try
    {
        const auto desktop = [](std::span<const D3D12_CPU_DESCRIPTOR_HANDLE> starts)
        {
            std::vector<D3D12_CPU_DESCRIPTOR_HANDLE> handles;
            handles.reserve(starts.size());
            for (const auto start : starts)
            {
                handles.push_back(DesktopHandle(start, "device::CopyDescriptors").value_or(start));
            }
            return handles;
        };
        const auto to = desktop(std::span(destinationStarts, destinationRanges));
        const auto from = desktop(std::span(sourceStarts, sourceRanges));
        device->CopyDescriptors(destinationRanges, to.data(), destinationSizes, sourceRanges, from.data(), sourceSizes,
                                type);
    }
    catch (...) // NOLINT(bugprone-empty-catch): nothing is copied if the handles can't be gathered.
    {
    }
}

// Page pools a title registered (device slot 74): 64 KiB pages it maps into tiled resources by index. A
// handle is an index plus one; an unregistered pool leaves an empty entry.
class PagePools
{
public:
    static PagePools& Instance() noexcept
    {
        static PagePools pools;
        return pools;
    }
    std::optional<uint64_t> Add(uint64_t address, uint32_t pages) noexcept
    {
        try
        {
            const std::scoped_lock lock(m_lock);
            m_pools.emplace_back(Pool{.Address = address, .Pages = pages});
            return m_pools.size();
        }
        catch (...)
        {
            return std::nullopt;
        }
    }
    bool Remove(uint64_t handle) noexcept
    {
        const std::scoped_lock lock(m_lock);
        if (handle == 0 || handle > m_pools.size() || !m_pools.at(handle - 1))
        {
            return false;
        }
        m_pools.at(handle - 1).reset();
        return true;
    }

private:
    struct Pool
    {
        uint64_t Address = 0;
        uint32_t Pages = 0;
    };
    std::mutex m_lock;
    std::vector<std::optional<Pool>> m_pools;
};

// device slot 74: registers a page pool, (address, 64 KiB page count, handle out). Observed in a retail title
// registering the address space it maps its streaming pages into. Recorded; tiled mappings by page index aren't
// made on the desktop yet.
HRESULT STDMETHODCALLTYPE DeviceRegisterPagePool(const StandIn* /*self*/, uint64_t address, uint32_t pages,
                                                 uint64_t* handle) noexcept
{
    constexpr uint64_t kPageBytes = 0x1'0000;
    if (handle == nullptr || pages == 0 || address % kPageBytes != 0)
    {
        return E_INVALIDARG;
    }
    const auto added = PagePools::Instance().Add(address, pages);
    if (!added)
    {
        return E_OUTOFMEMORY;
    }
    *handle = *added;
    try
    {
        Record("device::RegisterPagePool",
               std::format("{} pages at {:#x}; mapping by page index isn't done yet", pages, address));
    }
    catch (...) // NOLINT(bugprone-empty-catch): recording is best effort.
    {
    }
    return S_OK;
}

// device slot 75: unregisters a page pool slot 74 registered.
HRESULT STDMETHODCALLTYPE DeviceUnregisterPagePool(const StandIn* /*self*/, uint64_t handle) noexcept
{
    return PagePools::Instance().Remove(handle) ? S_OK : E_INVALIDARG;
}

// The view description device slot 70 takes: a D3D12_SHADER_RESOURCE_VIEW_DESC, then the buffer's GPU address.
struct alignas(8) ConsoleBufferView
{
    D3D12_SHADER_RESOURCE_VIEW_DESC View;
    D3D12_GPU_VIRTUAL_ADDRESS Address;
};
static_assert(sizeof(ConsoleBufferView) == 0x30);

// device slot 70: a buffer view by GPU address, (buffer description, ConsoleBufferView, handle). Observed in a
// retail title as a raw R32_TYPELESS view, the address its resource's GPU address, written to its shader-visible
// heap. The desktop views a resource, so the view is of the unified memory buffer behind the address.
[[gsl::suppress("f.6")]] void STDMETHODCALLTYPE
DeviceCreateShaderResourceViewAtAddress(const StandIn* self, const D3D12_RESOURCE_DESC* /*buffer*/,
                                        const ConsoleBufferView* view, D3D12_CPU_DESCRIPTOR_HANDLE handle) noexcept
{
    constexpr std::string_view kMethod = "device::CreateShaderResourceViewAtAddress";
    auto* const device = InnerAs<ID3D12Device>(self);
    const auto desktop = DesktopHandle(handle, kMethod);
    if (device == nullptr || view == nullptr || !desktop)
    {
        return;
    }
    if (view->View.ViewDimension != D3D12_SRV_DIMENSION_BUFFER)
    {
        Record(kMethod, "not a buffer view; nothing written");
        return;
    }
    D3D12_SHADER_RESOURCE_VIEW_DESC desc = view->View;
    // Raw views count 4-byte elements; typed views' element sizes aren't known here, so they must start at 0.
    constexpr uint64_t kRawElement = 4;
    uint64_t element = desc.Buffer.StructureByteStride;
    if (element == 0 && (desc.Buffer.Flags & D3D12_BUFFER_SRV_FLAG_RAW) != 0)
    {
        element = kRawElement;
    }
    const uint64_t start = view->Address + (desc.Buffer.FirstElement * element);
    const uint64_t bytes = std::max<uint64_t>(desc.Buffer.NumElements * element, 1);
    const auto range = UnifiedMemory::Instance().BufferAt(start, bytes);
    if (!range || (range->Offset != 0 && (element == 0 || range->Offset % element != 0)))
    {
        try
        {
            Record(kMethod, std::format("{:#x} isn't in GPU-visible memory a view can start at; nothing written",
                                        view->Address));
        }
        catch (...) // NOLINT(bugprone-empty-catch): recording is best effort.
        {
        }
        return;
    }
    desc.Buffer.FirstElement = element == 0 ? 0 : range->Offset / element;
    device->CreateShaderResourceView(range->Buffer.Get(), &desc, *desktop);
}

// Console root signatures carry flags in the top byte (0x01000000 and 0x02000000 observed, in a retail title's
// version 1.2 signatures) that the desktop refuses.
constexpr uint32_t kConsoleRootSignatureFlags = 0xFF00'0000;

// A root signature container with the console-only flags cleared from its RTS0 part, and the flags it had; nothing
// if it carries none. The part starts with its version, parameter count and offset, sampler count and offset, then
// its flags.
std::optional<std::pair<std::vector<std::byte>, uint32_t>> ClearConsoleRootFlags(std::span<const std::byte> container)
{
    constexpr uint32_t kRootSignaturePart = FourCc('R', 'T', 'S', '0');
    constexpr size_t kFlagsOffset = 20;
    auto parts = ReadContainer(container);
    if (!parts)
    {
        return std::nullopt;
    }
    std::vector<std::byte> signature;
    uint32_t console = 0;
    for (ContainerPart& part : *parts)
    {
        if (part.FourCc != kRootSignaturePart || part.Data.size() < kFlagsOffset + sizeof(uint32_t))
        {
            continue;
        }
        signature.assign(part.Data.begin(), part.Data.end());
        const std::span<std::byte> flags = std::span(signature).subspan(kFlagsOffset, sizeof(uint32_t));
        uint32_t value = 0;
        std::memcpy(&value, flags.data(), sizeof(value));
        console = value & kConsoleRootSignatureFlags;
        value &= ~kConsoleRootSignatureFlags;
        std::memcpy(flags.data(), &value, sizeof(value));
        part.Data = signature;
        break;
    }
    if (console == 0)
    {
        return std::nullopt;
    }
    return std::pair{WriteContainer(*parts), console};
}

// After the desktop refused a root signature container (`refused`), retries `use` with its console-only flags
// cleared, recording them. Formatting the notes may throw; it's caught.
template <typename Use>
[[gsl::suppress("f.6")]] HRESULT WithoutConsoleRootFlags(const void* blob, SIZE_T size, std::string_view method,
                                                         HRESULT refused, Use use) noexcept
{
    if (blob == nullptr || size == 0)
    {
        return refused;
    }
    try
    {
        const auto cleared = ClearConsoleRootFlags(std::span(static_cast<const std::byte*>(blob), size));
        if (!cleared)
        {
            return refused;
        }
        const HRESULT result = use(std::span<const std::byte>(cleared->first));
        Record(std::format("{} flags {:#x}", method, cleared->second),
               SUCCEEDED(result) ? "console-only; dropped" : "console-only; dropped, still refused");
        return result;
    }
    catch (...)
    {
        return refused;
    }
}

// device slot 16: CreateRootSignature. Observed as (0, a blob starting "DXBC", its size, riid, out):
// the desktop slot. The blob is the title's own compiled root signature. It's made with ShaderMemory's
// parameters after the title's, so pipelines with recompiled shaders can be made with it; without them if that's
// refused (too large).
[[gsl::suppress("bounds.1")]] HRESULT STDMETHODCALLTYPE DeviceCreateRootSignature(const StandIn* self, UINT nodeMask,
                                                                                  const void* blob, SIZE_T size,
                                                                                  REFIID riid,
                                                                                  void** signature) noexcept
{
    auto* const device = InnerAs<ID3D12Device>(self);
    if (device == nullptr)
    {
        Record("device::slot016", "no desktop device");
        return E_NOTIMPL;
    }
    std::optional<uint32_t> memory;
    const HRESULT result = CreateChild<ID3D12RootSignature>(
        Kind::RootSignature, riid, signature, "device::CreateRootSignature",
        [&](ComPtr<ID3D12RootSignature>& created) noexcept
        {
            const auto create = [&](std::span<const std::byte> desktop) noexcept
            {
                try
                {
                    uint32_t first = 0;
                    if (const auto extended = ExtendRootSignature(desktop, first);
                        extended && SUCCEEDED(device->CreateRootSignature(nodeMask, extended->data(), extended->size(),
                                                                          IID_PPV_ARGS(&created))))
                    {
                        memory = first;
                        return S_OK;
                    }
                }
                catch (...) // NOLINT(bugprone-empty-catch): made as it is instead.
                {
                }
                [[gsl::suppress("f.6")]] return device->CreateRootSignature(nodeMask, desktop.data(), desktop.size(),
                                                                            IID_PPV_ARGS(&created));
            };
            const HRESULT made =
                blob == nullptr ? E_INVALIDARG : create(std::span(static_cast<const std::byte*>(blob), size));
            return FAILED(made) ? WithoutConsoleRootFlags(blob, size, "device::CreateRootSignature", made, create)
                                : made;
        });
    if (SUCCEEDED(result) && signature != nullptr && *signature != nullptr)
    {
        static_cast<StandIn*>(*signature)->MemoryParameter = memory;
    }
    return result;
}

// A shader's bytes.
[[gsl::suppress("bounds.1")]] std::span<const std::byte> BytesOf(const D3D12_SHADER_BYTECODE& shader) noexcept
{
    return shader.pShaderBytecode == nullptr
               ? std::span<const std::byte>()
               : std::span(static_cast<const std::byte*>(shader.pShaderBytecode), shader.BytecodeLength);
}

// Whether recompiled DXIL reads user data or memory through ShaderMemory: it binds ShaderMemory's register space.
// Its resource names aren't there to look for; the compiler strips them.
bool UsesShaderMemory(std::span<const std::byte> dxil) noexcept
{
    return BindsRegisterSpace(dxil, ShaderMemory::kSpace);
}

// The user data a pipeline's recompiled shaders read, and its label, kept on its stand-in.
void KeepUserData(void** pipeline, HRESULT result, const std::optional<PipelineUserData>& userData,
                  const std::wstring& label) noexcept
{
    if (FAILED(result) || pipeline == nullptr || *pipeline == nullptr || !IsStandIn(*pipeline))
    {
        return;
    }
    try
    {
        auto& standIn = *static_cast<StandIn*>(*pipeline);
        if (userData)
        {
            standIn.UserData = std::make_shared<const PipelineUserData>(*userData);
        }
        if (!label.empty())
        {
            standIn.Label = std::make_shared<const std::wstring>(label);
        }
    }
    catch (...) // NOLINT(bugprone-empty-catch): its draws are then made without user data.
    {
    }
}

// Adds a shader to a pipeline's label: its stage and the start of its hash, the native container's or, for DXIL
// the title passed as it is, the container's own.
[[gsl::suppress("bounds.1")]] void AddToLabel(std::wstring& label, std::wstring_view stage,
                                              const D3D12_SHADER_BYTECODE& shader) noexcept
{
    try
    {
        const auto bytes = BytesOf(shader);
        std::string digits;
        if (IsNativeShader(bytes))
        {
            if (const auto hash = HashShader(bytes))
            {
                constexpr size_t kHashDigits = 16;
                digits = ToHex(*hash).substr(0, kHashDigits);
            }
        }
        else if (constexpr size_t kDigestEnd = 12; bytes.size() >= kDigestEnd)
        {
            digits = "dxil ";
            for (const std::byte value : bytes.subspan(4, kDigestEnd - 4))
            {
                digits += std::format("{:02x}", static_cast<unsigned>(value));
            }
        }
        if (digits.empty())
        {
            return;
        }
        if (!label.empty())
        {
            label += L' ';
        }
        label += stage;
        label += L' ';
        label.append(digits.begin(), digits.end());
    }
    catch (...) // NOLINT(bugprone-empty-catch): a label is only for diagnostics.
    {
    }
}

// Swaps a native console shader for its DXIL, if the shader cache has it or translates it now
// (ResolveNativeShader); `kept` holds the DXIL until the pipeline is made. Native shaders reach no desktop
// driver, whatever its GPU: handing one over can end the process in the driver. False if this one has no DXIL.
// A recompiled shader that reads user data or memory sets `userData` and its stage's user data table.
[[gsl::suppress("f.23")]] bool ResolveShader(D3D12_SHADER_BYTECODE& shader, std::vector<std::vector<std::byte>>& kept,
                                             std::optional<PipelineUserData>* userData = nullptr,
                                             std::vector<UserDataEntry> PipelineUserData::* stage = nullptr) noexcept
{
    if (!IsNativeShader(BytesOf(shader)))
    {
        return true;
    }
    try
    {
        auto dxil = ResolveNativeShader(BytesOf(shader));
        if (!dxil)
        {
            return false;
        }
        if (userData != nullptr && UsesShaderMemory(*dxil))
        {
            if (!*userData)
            {
                userData->emplace();
            }
            if (const auto native = ReadNativeProgram(BytesOf(shader)); native && stage != nullptr)
            {
                (**userData).*stage = native->UserData;
            }
        }
        kept.push_back(std::move(*dxil));
        shader = D3D12_SHADER_BYTECODE{.pShaderBytecode = kept.back().data(), .BytecodeLength = kept.back().size()};
        return true;
    }
    catch (...)
    {
        return false;
    }
}

// Gives the title a pipeline stand-in with no desktop pipeline, for one made from native console shaders that
// have no DXIL translation. Lists skip the work recorded with it.
HRESULT UntranslatedPipeline(REFIID riid, void** pipeline, std::string_view method) noexcept
{
    if (pipeline == nullptr)
    {
        return E_POINTER;
    }
    *pipeline = nullptr;
    try
    {
        if (riid != __uuidof(ID3D12PipelineState))
        {
            Record(std::format("{} {}", method, FormatGuid(riid)), "asked for a console-only interface ID");
        }
        Record(std::format("{} native shaders", method),
               "console GPU code with no DXIL translation; work using the pipeline is skipped");
        *pipeline = Wrap(Kind::PipelineState, nullptr);
        return S_OK;
    }
    catch (...)
    {
        return E_OUTOFMEMORY;
    }
}

// A pipeline's creation result; one of translated shaders the desktop refused is a stand-in instead, as an
// untranslated one is, rather than a failure the title doesn't expect.
HRESULT OrUntranslated(REFIID riid, void** pipeline, std::string_view method, bool translated, HRESULT result) noexcept
{
    if (SUCCEEDED(result) || !translated)
    {
        return result;
    }
    try
    {
        Record(std::format("{} translated shaders refused", method), "the desktop refused their DXIL; a stand-in");
    }
    catch (...) // NOLINT(bugprone-empty-catch): recording is best effort.
    {
    }
    return UntranslatedPipeline(riid, pipeline, method);
}

// Whether `pipeline` is a stand-in UntranslatedPipeline made.
bool IsUntranslated(const void* pipeline) noexcept
{
    if (!IsStandIn(pipeline))
    {
        return false;
    }
    const auto* const standIn = static_cast<const StandIn*>(pipeline);
    return standIn->Type == Kind::PipelineState && standIn->Inner.Get() == nullptr && standIn->Native == nullptr;
}

// Whether a list's draw or dispatch is skipped for its untranslated pipeline, recording it if so.
bool SkipsWork(const StandIn* list, std::string_view method) noexcept
{
    if (list == nullptr || !list->SkipWork)
    {
        return false;
    }
    try
    {
        Record(std::format("{} with native shaders", method), "skipped; the pipeline's shaders aren't translated");
    }
    catch (...) // NOLINT(bugprone-empty-catch): recording is best effort.
    {
    }
    return true;
}

// A native graphics pipeline's desktop pipeline for `targets`, made the first time they're drawn to; null if the
// desktop refuses it. Its state is the desktop's default, culling nothing: the register state in its
// description isn't read yet.
ID3D12PipelineState* NativePipelineFor(NativeGraphics& native, const DrawTargets& targets) noexcept
{
    try
    {
        const std::scoped_lock lock(native.Lock);
        if (const auto made = std::ranges::find(native.Made, targets, &decltype(native.Made)::value_type::first);
            made != native.Made.end())
        {
            return made->second.Get();
        }
        // NOLINTNEXTLINE(bugprone-invalid-enum-default-initialization): its enums are set below.
        D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
        desc.pRootSignature = native.RootSignature.Get();
        desc.VS = {.pShaderBytecode = native.Vertex.data(), .BytecodeLength = native.Vertex.size()};
        if (!native.Pixel.empty())
        {
            desc.PS = {.pShaderBytecode = native.Pixel.data(), .BytecodeLength = native.Pixel.size()};
        }
        for (D3D12_RENDER_TARGET_BLEND_DESC& blend : desc.BlendState.RenderTarget)
        {
            blend = {.BlendEnable = FALSE,
                     .LogicOpEnable = FALSE,
                     .SrcBlend = D3D12_BLEND_ONE,
                     .DestBlend = D3D12_BLEND_ZERO,
                     .BlendOp = D3D12_BLEND_OP_ADD,
                     .SrcBlendAlpha = D3D12_BLEND_ONE,
                     .DestBlendAlpha = D3D12_BLEND_ZERO,
                     .BlendOpAlpha = D3D12_BLEND_OP_ADD,
                     .LogicOp = D3D12_LOGIC_OP_NOOP,
                     .RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL};
        }
        desc.SampleMask = UINT_MAX;
        desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        desc.RasterizerState.DepthClipEnable = TRUE;
        constexpr D3D12_DEPTH_STENCILOP_DESC kKeep{.StencilFailOp = D3D12_STENCIL_OP_KEEP,
                                                   .StencilDepthFailOp = D3D12_STENCIL_OP_KEEP,
                                                   .StencilPassOp = D3D12_STENCIL_OP_KEEP,
                                                   .StencilFunc = D3D12_COMPARISON_FUNC_ALWAYS};
        desc.DepthStencilState = {.DepthEnable = FALSE,
                                  .DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO,
                                  .DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS,
                                  .StencilEnable = FALSE,
                                  .StencilReadMask = D3D12_DEFAULT_STENCIL_READ_MASK,
                                  .StencilWriteMask = D3D12_DEFAULT_STENCIL_WRITE_MASK,
                                  .FrontFace = kKeep,
                                  .BackFace = kKeep};
        desc.PrimitiveTopologyType = targets.Topology;
        desc.NumRenderTargets = targets.Count;
        std::ranges::copy(targets.Formats, std::begin(desc.RTVFormats));
        desc.DSVFormat = targets.Depth;
        desc.SampleDesc = {.Count = targets.Samples, .Quality = 0};
        ComPtr<ID3D12PipelineState> created;
        if (const HRESULT result = native.Device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&created));
            FAILED(result))
        {
            Record(std::format("device::CreateNativeGraphicsPipeline {:#x}", std::bit_cast<uint32_t>(result)),
                   std::format("refused by the desktop device for {} targets, first {}, depth {}", targets.Count,
                               static_cast<int>(targets.Formats.front()), static_cast<int>(targets.Depth)));
            created.Reset();
        }
        native.Made.emplace_back(targets, created);
        return created.Get();
    }
    catch (...)
    {
        return nullptr;
    }
}

// Before a draw: for a native graphics pipeline, its desktop pipeline for the bound targets, set on the list.
// False if there's none; the draw is then skipped.
[[gsl::suppress("f.6")]] bool ApplyNativePipeline(const StandIn* self, ID3D12GraphicsCommandList& list,
                                                  std::string_view method) noexcept
{
    ListBindings* const bindings = self == nullptr ? nullptr : self->Bindings.get();
    if (bindings == nullptr || bindings->Native == nullptr)
    {
        return true;
    }
    ID3D12PipelineState* const made = NativePipelineFor(*bindings->Native, bindings->Targets);
    if (made == nullptr)
    {
        try
        {
            Record(std::format("{} with a native graphics pipeline", method),
                   "skipped; the desktop refused a pipeline for its targets");
        }
        catch (...) // NOLINT(bugprone-empty-catch): recording is best effort.
        {
        }
        return false;
    }
    if (made != bindings->Applied)
    {
        list.SetPipelineState(made);
        bindings->Applied = made;
    }
    return true;
}

// device slot 10: CreateGraphicsPipelineState. Observed as (&description, riid, out), the
// description starting like the desktop one: root signature, then the vertex and pixel shader
// pointer/size pairs. The desktop description is used, with our root signature unwrapped.
HRESULT STDMETHODCALLTYPE DeviceCreateGraphicsPipelineState(const StandIn* self,
                                                            const D3D12_GRAPHICS_PIPELINE_STATE_DESC* desc, REFIID riid,
                                                            void** pipeline) noexcept
{
    auto* const device = InnerAs<ID3D12Device>(self);
    if (device == nullptr || desc == nullptr)
    {
        Record("device::slot010", "no desktop device, or no description");
        return E_NOTIMPL;
    }
    D3D12_GRAPHICS_PIPELINE_STATE_DESC desktop = *desc;
    desktop.pRootSignature = Unwrap<ID3D12RootSignature>(desc->pRootSignature);
    desktop.DSVFormat = ToDesktopFormat(desktop.DSVFormat);
    std::ranges::transform(desktop.RTVFormats, std::begin(desktop.RTVFormats), ToDesktopFormat);
    std::vector<std::vector<std::byte>> kept;
    std::optional<PipelineUserData> userData;
    std::wstring label;
    AddToLabel(label, L"vs", desktop.VS);
    AddToLabel(label, L"ps", desktop.PS);
    if (!ResolveShader(desktop.VS, kept, &userData, &PipelineUserData::Vertex) ||
        !ResolveShader(desktop.PS, kept, &userData, &PipelineUserData::Pixel))
    {
        return UntranslatedPipeline(riid, pipeline, "device::CreateGraphicsPipelineState");
    }
    for (const auto shader : std::array{std::ref(desktop.DS), std::ref(desktop.HS), std::ref(desktop.GS)})
    {
        if (!ResolveShader(shader.get(), kept))
        {
            return UntranslatedPipeline(riid, pipeline, "device::CreateGraphicsPipelineState");
        }
    }
    const HRESULT result = OrUntranslated(
        riid, pipeline, "device::CreateGraphicsPipelineState", !kept.empty(),
        CreateChild<ID3D12PipelineState>(
            Kind::PipelineState, riid, pipeline, "device::CreateGraphicsPipelineState",
            [&](ComPtr<ID3D12PipelineState>& created)
            {
                const HRESULT result = device->CreateGraphicsPipelineState(&desktop, IID_PPV_ARGS(&created));
                if (FAILED(result))
                {
                    Record(std::format("device::CreateGraphicsPipelineState {:#x}", std::bit_cast<uint32_t>(result)),
                           "refused by the desktop device");
                }
                return result;
            }));
    KeepUserData(pipeline, result, userData, label);
    return result;
}

// A compute pipeline from a desktop-shaped description whose shader may be native: recompiled, or a stand-in.
HRESULT CreateComputePipeline(ID3D12Device& device, const D3D12_COMPUTE_PIPELINE_STATE_DESC& desc, REFIID riid,
                              void** pipeline, std::string_view method) noexcept
{
    D3D12_COMPUTE_PIPELINE_STATE_DESC desktop = desc;
    desktop.pRootSignature = Unwrap<ID3D12RootSignature>(desc.pRootSignature);
    std::vector<std::vector<std::byte>> kept;
    std::optional<PipelineUserData> userData;
    std::wstring label;
    AddToLabel(label, L"cs", desktop.CS);
    if (!ResolveShader(desktop.CS, kept, &userData, &PipelineUserData::Compute))
    {
        return UntranslatedPipeline(riid, pipeline, method);
    }
    if (userData)
    {
        userData->IsCompute = true;
    }
    const HRESULT result = OrUntranslated(
        riid, pipeline, method, !kept.empty(),
        CreateChild<ID3D12PipelineState>(
            Kind::PipelineState, riid, pipeline, method,
            [&](ComPtr<ID3D12PipelineState>& created)
            {
                const HRESULT result = device.CreateComputePipelineState(&desktop, IID_PPV_ARGS(&created));
                if (FAILED(result))
                {
                    uint32_t magic = 0;
                    if (desktop.CS.pShaderBytecode != nullptr && desktop.CS.BytecodeLength >= sizeof(magic))
                    {
                        std::memcpy(&magic, desktop.CS.pShaderBytecode, sizeof(magic));
                    }
                    Record(std::format("{} {:#x}", method, std::bit_cast<uint32_t>(result)),
                           std::format("refused by the desktop device; shader starts {:#010x}, {} bytes", magic,
                                       desktop.CS.BytecodeLength));
                }
                return result;
            }));
    KeepUserData(pipeline, result, userData, label);
    return result;
}

// device slot 62: the console's CreateComputePipelineState. Observed as (&description, 0, 0, the desktop
// ID3D12PipelineState IID, out), the description starting like the desktop one: root signature, then
// the compute shader pointer and size. The two extra arguments are recorded when they aren't zero.
HRESULT STDMETHODCALLTYPE DeviceCreateComputePipelineStateConsole(const StandIn* self,
                                                                  const D3D12_COMPUTE_PIPELINE_STATE_DESC* desc,
                                                                  uint64_t first, uint64_t second, REFIID riid,
                                                                  void** pipeline) noexcept
{
    auto* const device = InnerAs<ID3D12Device>(self);
    if (device == nullptr || desc == nullptr)
    {
        Record("device::slot062", "no desktop device, or no description");
        return E_NOTIMPL;
    }
    if (first != 0 || second != 0)
    {
        try
        {
            Record("device::CreateComputePipelineState arguments",
                   std::format("extra arguments {:#x}, {:#x} not used", first, second));
        }
        catch (...) // NOLINT(bugprone-empty-catch): recording is best effort.
        {
        }
    }
    return CreateComputePipeline(*device, *desc, riid, pipeline, "device::CreateComputePipelineState");
}

// resource slot 8: Map. Observed as (0, null, &out) on the upload buffers: the desktop slot.
[[gsl::suppress("f.6")]] HRESULT STDMETHODCALLTYPE ResourceMap(const StandIn* self, UINT subresource,
                                                               const D3D12_RANGE* range, void** data) noexcept
{
    // A resource in unified memory is already mapped, at its GPU address.
    if (self != nullptr && !self->ExposedAddress.load() && self->TitleAddress.load() != 0)
    {
        if (data != nullptr)
        {
            *data = std::bit_cast<void*>(self->TitleAddress.load());
        }
        return S_OK;
    }
    auto* const resource = InnerAs<ID3D12Resource>(self);
    return resource == nullptr ? E_NOTIMPL : resource->Map(subresource, range, data);
}

// resource slot 9: Unmap (desktop slot). Observed as (0, &written range) after reading back results.
[[gsl::suppress("f.6")]] void STDMETHODCALLTYPE ResourceUnmap(const StandIn* self, UINT subresource,
                                                              const D3D12_RANGE* range) noexcept
{
    if (self == nullptr || (!self->ExposedAddress.load() && self->TitleAddress.load() != 0))
    {
        return;
    }
    if (auto* const resource = InnerAs<ID3D12Resource>(self))
    {
        resource->Unmap(subresource, range);
    }
}

// resource slot 11: GetGPUVirtualAddress (desktop slot). Observed with no arguments on placed buffers,
// the result going straight to SetComputeRootUnorderedAccessView. As on the console, it's an address in
// the title's own address space: the placed address, or an exposed range for a desktop resource.
[[gsl::suppress("f.6")]] D3D12_GPU_VIRTUAL_ADDRESS STDMETHODCALLTYPE
ResourceGetGpuVirtualAddress(StandIn* self) noexcept
{
    auto* const resource = InnerAs<ID3D12Resource>(self);
    if (resource == nullptr)
    {
        return 0;
    }
    if (const uint64_t title = self->TitleAddress.load(); title != 0)
    {
        return title;
    }
    const D3D12_GPU_VIRTUAL_ADDRESS desktop = resource->GetGPUVirtualAddress();
    if (desktop == 0)
    {
        return 0; // Not a buffer.
    }
    const uint64_t exposed = UnifiedMemory::Instance().Expose(desktop, resource->GetDesc().Width);
    if (exposed == 0)
    {
        Record("resource::GetGPUVirtualAddress", "no address space left to expose it; the desktop address");
        return desktop;
    }
    uint64_t expected = 0;
    if (!self->TitleAddress.compare_exchange_strong(expected, exposed))
    {
        UnifiedMemory::Instance().Unexpose(exposed); // Another thread exposed it first.
        return expected;
    }
    self->ExposedAddress.store(true);
    return exposed;
}

// resource slot 10: GetDesc (desktop slot), (this, return buffer). The description the title made the resource
// with, console layout and flags included, which it hands to the texture layout library; the desktop's own for
// resources made otherwise.
[[gsl::suppress("f.6")]] D3D12_RESOURCE_DESC* STDMETHODCALLTYPE ResourceGetDesc(const StandIn* self,
                                                                                D3D12_RESOURCE_DESC* desc) noexcept
{
    if (desc == nullptr)
    {
        return desc;
    }
    if (self != nullptr && self->ConsoleDesc)
    {
        *desc = *self->ConsoleDesc;
    }
    else if (auto* const resource = InnerAs<ID3D12Resource>(self))
    {
        *desc = resource->GetDesc();
    }
    return desc;
}

// queue slot 18: GetTimestampFrequency (desktop 16). Observed as (&frequency) before timing GPU work.
[[gsl::suppress("f.6")]] HRESULT STDMETHODCALLTYPE QueueGetTimestampFrequency(const StandIn* self,
                                                                              UINT64* frequency) noexcept
{
    auto* const queue = InnerAs<ID3D12CommandQueue>(self);
    return queue == nullptr ? E_NOTIMPL : queue->GetTimestampFrequency(frequency);
}

// ---- Graphics checks (#143) ----------------------------------------------------
// Matched against a test title's graphics checks, each recorded with its arguments; list methods from
// desktop slot 28 on sit four slots later, and queue methods from 10 on two later.

// device slot 7: GetNodeCount (desktop slot). Observed with no arguments at feature support.
[[gsl::suppress("f.6")]] UINT STDMETHODCALLTYPE DeviceGetNodeCount(const StandIn* self) noexcept
{
    auto* const device = InnerAs<ID3D12Device>(self);
    return device == nullptr ? 1 : device->GetNodeCount();
}

// device slot 21: CreateDepthStencilView (desktop slot). Observed as (resource stand-in, description,
// handle) in the depth checks.
[[gsl::suppress("f.6")]] void STDMETHODCALLTYPE
DeviceCreateDepthStencilView(const StandIn* self, void* resource, const D3D12_DEPTH_STENCIL_VIEW_DESC* desc,
                             D3D12_CPU_DESCRIPTOR_HANDLE handle) noexcept
{
    const auto desktop = DesktopHandle(handle, "device::CreateDepthStencilView");
    if (auto* const device = InnerAs<ID3D12Device>(self);
        device != nullptr && desktop &&
        MadeFor(Unwrap<ID3D12Resource>(resource), D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL,
                "device::CreateDepthStencilView"))
    {
        auto view = desc == nullptr ? std::nullopt : std::optional(*desc);
        if (view)
        {
            view->Format = ToDesktopFormat(view->Format);
        }
        device->CreateDepthStencilView(Unwrap<ID3D12Resource>(resource), view ? &*view : nullptr, *desktop);
        ViewTargets::Instance().Set(*desktop, Unwrap<ID3D12Resource>(resource),
                                    view ? view->Format : DXGI_FORMAT_UNKNOWN);
    }
}

// device slot 28: CreateHeap (desktop slot). Observed as (description, the desktop ID3D12Heap IID, out)
// in the placed-resource aliasing check.
HRESULT STDMETHODCALLTYPE DeviceCreateHeap(const StandIn* self, const D3D12_HEAP_DESC* desc, REFIID riid,
                                           void** heap) noexcept
{
    auto* const device = InnerAs<ID3D12Device>(self);
    if (device == nullptr)
    {
        Record("device::slot028", "no desktop device");
        return E_NOTIMPL;
    }
    return CreateChild<ID3D12Heap>(Kind::MemoryHeap, riid, heap, "device::CreateHeap",
                                   [&](ComPtr<ID3D12Heap>& created) noexcept
                                   { return device->CreateHeap(desc, IID_PPV_ARGS(&created)); });
}

// device slot 25: GetResourceAllocationInfo (desktop slot), which returns a 16-byte structure. Observed with
// the return buffer in the first register and the device in the second, then (0, 1, &description): the
// hidden return pointer comes before `this`. The device is checked before anything is written.
[[gsl::suppress("type.1"), gsl::suppress("f.6")]] D3D12_RESOURCE_ALLOCATION_INFO* STDMETHODCALLTYPE
DeviceGetResourceAllocationInfo(D3D12_RESOURCE_ALLOCATION_INFO* info, void* self, UINT visibleMask, UINT count,
                                const D3D12_RESOURCE_DESC* descs) noexcept
{
    if (info == nullptr || !IsStandIn(self) || static_cast<const StandIn*>(self)->Type != Kind::Device)
    {
        Record("device::slot025", "not called with a return buffer and the device");
        return info;
    }
    *info = D3D12_RESOURCE_ALLOCATION_INFO{.SizeInBytes = UINT64_MAX, .Alignment = 0};
    auto* const device = InnerAs<ID3D12Device>(static_cast<const StandIn*>(self));
    if (device == nullptr || descs == nullptr)
    {
        return info;
    }
    try
    {
        std::vector<D3D12_RESOURCE_DESC> desktop;
        desktop.reserve(count);
        for (const D3D12_RESOURCE_DESC& desc : std::span(descs, count))
        {
            desktop.push_back(DesktopDescription(desc, "device::GetResourceAllocationInfo"));
        }
        *info = device->GetResourceAllocationInfo(visibleMask, count, desktop.data());
        // A title may first ask for small (4 KiB) alignment, which the desktop refuses for most resources,
        // and then ask again without it; only a refusal of the second is worth retrying and recording.
        const bool defaultAlignment =
            std::ranges::all_of(desktop, [](const D3D12_RESOURCE_DESC& desc) { return desc.Alignment == 0; });
        if (info->SizeInBytes == UINT64_MAX && defaultAlignment)
        {
            for (D3D12_RESOURCE_DESC& desc : desktop)
            {
                desc = WithoutUnsupportedUses(desc, "device::GetResourceAllocationInfo");
            }
            *info = device->GetResourceAllocationInfo(visibleMask, count, desktop.data());
        }
        if (info->SizeInBytes == UINT64_MAX && count == 1 && desktop.front().Alignment == 0)
        {
            const D3D12_RESOURCE_DESC& desc = desktop.front();
            Record(std::format("device::GetResourceAllocationInfo dimension {} format {} layout {} flags {:#x} "
                               "size {}x{}x{} mips {} samples {}",
                               static_cast<int>(desc.Dimension), static_cast<int>(desc.Format),
                               static_cast<int>(desc.Layout), static_cast<int>(desc.Flags), desc.Width, desc.Height,
                               desc.DepthOrArraySize, desc.MipLevels, desc.SampleDesc.Count),
                   "refused description");
        }
    }
    catch (...) // NOLINT(bugprone-empty-catch): the size stays UINT64_MAX, which callers treat as refused.
    {
    }
    return info;
}

// device slot 108: GetResourceAllocationInfo2 (ID3D12Device8's), (return buffer, device, visible mask, count,
// D3D12_RESOURCE_DESC1s, per-resource placements or null), the return buffer first as at slot 25. Observed
// asking first with 4 KiB alignment and then without it, then breaking on a size past 32 bits.
[[gsl::suppress("type.1"), gsl::suppress("f.6")]] D3D12_RESOURCE_ALLOCATION_INFO* STDMETHODCALLTYPE
DeviceGetResourceAllocationInfo2(D3D12_RESOURCE_ALLOCATION_INFO* info, void* self, UINT visibleMask, UINT count,
                                 const D3D12_RESOURCE_DESC1* descs, D3D12_RESOURCE_ALLOCATION_INFO1* each) noexcept
{
    if (info == nullptr || !IsStandIn(self) || static_cast<const StandIn*>(self)->Type != Kind::Device)
    {
        Record("device::slot108", "not called with a return buffer and the device");
        return info;
    }
    *info = D3D12_RESOURCE_ALLOCATION_INFO{.SizeInBytes = UINT64_MAX, .Alignment = 0};
    ComPtr<ID3D12Device4> device;
    if (auto* const inner = InnerAs<ID3D12Device>(static_cast<const StandIn*>(self));
        inner == nullptr || descs == nullptr || FAILED(inner->QueryInterface(IID_PPV_ARGS(&device))))
    {
        return info;
    }
    try
    {
        std::vector<D3D12_RESOURCE_DESC> desktop;
        desktop.reserve(count);
        for (const D3D12_RESOURCE_DESC1& desc : std::span(descs, count))
        {
            desktop.push_back(DesktopDescription(desc, "device::GetResourceAllocationInfo2"));
        }
        *info = device->GetResourceAllocationInfo1(visibleMask, count, desktop.data(), each);
        const bool defaultAlignment =
            std::ranges::all_of(desktop, [](const D3D12_RESOURCE_DESC& desc) { return desc.Alignment == 0; });
        if (info->SizeInBytes == UINT64_MAX && defaultAlignment)
        {
            for (D3D12_RESOURCE_DESC& desc : desktop)
            {
                desc = WithoutUnsupportedUses(desc, "device::GetResourceAllocationInfo2");
            }
            *info = device->GetResourceAllocationInfo1(visibleMask, count, desktop.data(), each);
        }
    }
    catch (...) // NOLINT(bugprone-empty-catch): the size stays UINT64_MAX, which callers treat as refused.
    {
    }
    return info;
}

// A piece of a console pipeline description: an address and its size in bytes.
#pragma pack(push, 1)
struct ConsoleBlock
{
    uint64_t Address;
    uint64_t Size;
};
static_assert(sizeof(ConsoleBlock) == 16);

// One shader stage of a console pipeline: its native GPU code, already in GPU-visible memory, and the
// metadata the console's driver reads beside it.
struct ConsoleStage
{
    ConsoleBlock Code;
    ConsoleBlock Metadata;
};
static_assert(sizeof(ConsoleStage) == 32);

// The 28-byte header a slot 67 description points to, shared by pipelines with the same thread group size and
// registers. Observed in a retail title: three words not yet understood, the thread group size in 16-bit halves,
// then the shader's COMPUTE_PGM_RSRC1 and COMPUTE_PGM_RSRC2. The half after z is 0x10 for the 32-thread groups
// seen, 0 for the others.
struct ConsoleComputeHeader
{
    std::array<uint32_t, 3> Unknown;
    uint16_t ThreadsX;
    uint16_t ThreadsY;
    uint16_t ThreadsZ;
    uint16_t Flags;
    uint32_t ProgramResources1;
    uint32_t ProgramResources2;
};
static_assert(sizeof(ConsoleComputeHeader) == 28);

// Device slot 67's description, a compute pipeline from native code. Observed in a retail title with a
// header (ConsoleComputeHeader), then a 20-byte shader record and its metadata, which follow one another in the
// title's packed shader data. The metadata's records, which place root arguments in user SGPRs, aren't read
// yet (#239). The root signature may be null.
struct ConsoleComputePipelineDesc
{
    void* RootSignature;
    ConsoleBlock Header;
    ConsoleBlock Shader;
    ConsoleStage Stage;
};
static_assert(sizeof(ConsoleComputePipelineDesc) == 0x48);

// Device slot 57's description, a graphics pipeline from native code: the GPU's register state (0x17c or 0x184
// bytes observed), the input layout, then seven stage slots. A retail title fills the second slot, its vertex
// shader, always and the first, its pixel shader, sometimes; the rest were empty.
struct ConsoleGraphicsPipelineDesc
{
    void* RootSignature;
    ConsoleBlock State;
    ConsoleBlock InputLayout;
    std::array<ConsoleStage, 7> Stages;
    uint64_t Reserved;
};
static_assert(sizeof(ConsoleGraphicsPipelineDesc) == 0x110);
#pragma pack(pop)

bool HasCode(const ConsoleStage& stage) noexcept
{
    return stage.Code.Address != 0 && stage.Code.Size != 0;
}

// A block of title memory; empty if it has no address or is larger than `largest`.
[[gsl::suppress("type.1")]] std::span<const std::byte> TitleBytes(const ConsoleBlock& block, uint64_t largest) noexcept
{
    if (block.Address == 0 || block.Size == 0 || block.Size > largest)
    {
        return {};
    }
    return {std::bit_cast<const std::byte*>(block.Address), static_cast<size_t>(block.Size)};
}

// A slot 67 description's shader as a bare native program (WriteBareProgram), so it's recompiled and cached as
// container shaders are; nothing if its header or code can't be read.
std::optional<std::vector<std::byte>> NativeComputeProgram(const ConsoleComputePipelineDesc& desc)
{
    constexpr uint64_t kLargestHeader = 0x100;
    constexpr uint64_t kLargestCode = 1U << 20;
    const auto header = TitleBytes(desc.Header, kLargestHeader);
    const auto code = TitleBytes(desc.Stage.Code, kLargestCode);
    if (header.size() < sizeof(ConsoleComputeHeader) || code.empty() || code.size() % sizeof(uint32_t) != 0)
    {
        return std::nullopt;
    }
    ConsoleComputeHeader fields{};
    std::memcpy(&fields, header.data(), sizeof(fields));
    NativeProgram program{.ProgramVersion = kComputeShaderKind << 16,
                          .Code = std::vector<uint32_t>(code.size() / sizeof(uint32_t)),
                          .ThreadGroup = {fields.ThreadsX, fields.ThreadsY, fields.ThreadsZ},
                          .ComputeResources = fields.ProgramResources2,
                          .UserData = {}};
    std::memcpy(program.Code.data(), code.data(), code.size());
    return WriteBareProgram(program);
}

// device slot 67: the console's compute pipeline from native code, (ConsoleComputePipelineDesc, riid, out). The
// code is recompiled as container shaders are; the title gets a stand-in if it can't be.
HRESULT STDMETHODCALLTYPE DeviceCreateNativeComputePipeline(const StandIn* self, const ConsoleComputePipelineDesc* desc,
                                                            REFIID riid, void** pipeline) noexcept
{
    constexpr std::string_view kMethod = "device::CreateNativeComputePipeline";
    if (desc == nullptr || !HasCode(desc->Stage))
    {
        if (pipeline != nullptr)
        {
            *pipeline = nullptr;
        }
        Record(kMethod, "no description, or no code; refused");
        return E_INVALIDARG;
    }
    auto* const device = InnerAs<ID3D12Device>(self);
    try
    {
        const auto program = NativeComputeProgram(*desc);
        if (device == nullptr || !program)
        {
            Record(std::format("{} header {:#x} code {:#x}", kMethod, desc->Header.Size, desc->Stage.Code.Size),
                   "header or code not readable; a stand-in");
            return UntranslatedPipeline(riid, pipeline, kMethod);
        }
        const D3D12_COMPUTE_PIPELINE_STATE_DESC compute{
            .pRootSignature = static_cast<ID3D12RootSignature*>(desc->RootSignature),
            .CS = {.pShaderBytecode = program->data(), .BytecodeLength = program->size()},
            .NodeMask = 0,
            .CachedPSO = {},
            .Flags = D3D12_PIPELINE_STATE_FLAG_NONE};
        return CreateComputePipeline(*device, compute, riid, pipeline, kMethod);
    }
    catch (...)
    {
        return UntranslatedPipeline(riid, pipeline, kMethod);
    }
}

// A slot 57 stage's code as a bare native program of shader kind `kind`; nothing if it can't be read.
std::optional<std::vector<std::byte>> NativeStageProgram(const ConsoleStage& stage, uint32_t kind)
{
    constexpr uint64_t kLargestCode = 1U << 20;
    const auto code = TitleBytes(stage.Code, kLargestCode);
    if (code.empty() || code.size() % sizeof(uint32_t) != 0)
    {
        return std::nullopt;
    }
    NativeProgram program{.ProgramVersion = kind << 16,
                          .Code = std::vector<uint32_t>(code.size() / sizeof(uint32_t)),
                          .ThreadGroup = {},
                          .ComputeResources = 0,
                          .UserData = {}};
    std::memcpy(program.Code.data(), code.data(), code.size());
    return WriteBareProgram(program);
}

// device slot 57: the console's graphics pipeline from native code, (ConsoleGraphicsPipelineDesc, riid, out). Its
// vertex and pixel shaders are recompiled now; its desktop pipelines are made as lists draw with it, for the
// targets they draw to (NativePipelineFor). The title gets a stand-in with no desktop pipeline if a shader
// can't be recompiled, or it uses other stages.
HRESULT STDMETHODCALLTYPE DeviceCreateNativeGraphicsPipeline(const StandIn* self,
                                                             const ConsoleGraphicsPipelineDesc* desc, REFIID riid,
                                                             void** pipeline) noexcept
{
    constexpr std::string_view kMethod = "device::CreateNativeGraphicsPipeline";
    if (desc == nullptr || pipeline == nullptr || std::ranges::none_of(desc->Stages, HasCode))
    {
        if (pipeline != nullptr)
        {
            *pipeline = nullptr;
        }
        Record(kMethod, "no description, or no stage with code; refused");
        return E_INVALIDARG;
    }
    auto* const device = InnerAs<ID3D12Device>(self);
    try
    {
        constexpr size_t kPixelStage = 0;
        constexpr size_t kVertexStage = 1;
        if (device == nullptr || !HasCode(desc->Stages.at(kVertexStage)) ||
            std::ranges::any_of(std::span(desc->Stages).subspan(kVertexStage + 1), HasCode))
        {
            Record(std::format("{} stages", kMethod), "no vertex shader, or stages past it; a stand-in");
            return UntranslatedPipeline(riid, pipeline, kMethod);
        }
        const auto vertex = NativeStageProgram(desc->Stages.at(kVertexStage), kVertexShaderKind);
        const auto pixel = HasCode(desc->Stages.at(kPixelStage))
                               ? NativeStageProgram(desc->Stages.at(kPixelStage), kPixelShaderKind)
                               : std::optional<std::vector<std::byte>>(std::vector<std::byte>{});
        if (!vertex || !pixel)
        {
            Record(std::format("{} code", kMethod), "not readable; a stand-in");
            return UntranslatedPipeline(riid, pipeline, kMethod);
        }
        D3D12_SHADER_BYTECODE vs{.pShaderBytecode = vertex->data(), .BytecodeLength = vertex->size()};
        D3D12_SHADER_BYTECODE ps{.pShaderBytecode = pixel->data(), .BytecodeLength = pixel->size()};
        std::vector<std::vector<std::byte>> kept;
        std::optional<PipelineUserData> userData;
        std::wstring label;
        AddToLabel(label, L"vs", vs);
        AddToLabel(label, L"ps", ps);
        if (!ResolveShader(vs, kept, &userData, &PipelineUserData::Vertex) ||
            (!pixel->empty() && !ResolveShader(ps, kept, &userData, &PipelineUserData::Pixel)))
        {
            return UntranslatedPipeline(riid, pipeline, kMethod);
        }
        auto native = std::make_shared<NativeGraphics>();
        native->Device = device;
        native->RootSignature = Unwrap<ID3D12RootSignature>(desc->RootSignature);
        // `kept` holds the vertex shader's DXIL, then the pixel shader's.
        native->Vertex = std::move(kept.at(0));
        if (kept.size() > 1)
        {
            native->Pixel = std::move(kept.at(1));
        }
        if (riid != __uuidof(ID3D12PipelineState))
        {
            Record(std::format("{} {}", kMethod, FormatGuid(riid)), "asked for a console-only interface ID");
        }
        auto* const standIn = Wrap(Kind::PipelineState, nullptr);
        standIn->Native = std::move(native);
        *pipeline = standIn;
        KeepUserData(pipeline, S_OK, userData, label);
        return S_OK;
    }
    catch (...)
    {
        return UntranslatedPipeline(riid, pipeline, kMethod);
    }
}

// device slot 29: CreatePlacedResource (desktop slot). Observed as (memory-heap stand-in, 0, buffer
// description, COPY_DEST, null, riid, out) in the placed-resource aliasing check.
HRESULT STDMETHODCALLTYPE DeviceCreatePlacedResource(const StandIn* self, void* heap, UINT64 offset,
                                                     const D3D12_RESOURCE_DESC* desc, D3D12_RESOURCE_STATES state,
                                                     const D3D12_CLEAR_VALUE* clear, REFIID riid,
                                                     void** resource) noexcept
{
    auto* const device = InnerAs<ID3D12Device>(self);
    if (device == nullptr)
    {
        Record("device::slot029", "no desktop device");
        return E_NOTIMPL;
    }
    const HRESULT placed = CreateChild<ID3D12Resource>(
        Kind::Resource, riid, resource, "device::CreatePlacedResource",
        [&](ComPtr<ID3D12Resource>& created)
        {
            const std::optional<D3D12_RESOURCE_DESC> desktopDesc =
                desc == nullptr ? std::nullopt : std::optional(WithDesktopFormat(*desc));
            const auto desktopClear = DesktopClear(clear);
            const D3D12_CLEAR_VALUE* const desktopClearValue = Pointer(desktopClear);
            const D3D12_RESOURCE_DESC* const desktopDescription = desktopDesc ? &*desktopDesc : nullptr;
            HRESULT result = device->CreatePlacedResource(Unwrap<ID3D12Heap>(heap), offset, desktopDescription, state,
                                                          desktopClearValue, IID_PPV_ARGS(&created));
            if (FAILED(result) && desktopDescription != nullptr)
            {
                const D3D12_RESOURCE_DESC fitted =
                    WithoutUnsupportedUses(*desktopDescription, "device::CreatePlacedResource");
                const bool cleared = (fitted.Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET |
                                                      D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)) != 0;
                result = device->CreatePlacedResource(Unwrap<ID3D12Heap>(heap), offset, &fitted, state,
                                                      cleared ? desktopClearValue : nullptr, IID_PPV_ARGS(&created));
            }
            return result;
        });
    if (SUCCEEDED(placed) && resource != nullptr && *resource != nullptr)
    {
        RememberState(Unwrap<ID3D12Resource>(*resource), state);
    }
    if (desc != nullptr)
    {
        KeepConsoleDesc(placed, resource, *desc);
    }
    return placed;
}

// device slot 41: CreateCommandSignature (desktop slot). Observed as (description, null root signature,
// the desktop ID3D12CommandSignature IID, out) in the indirect-execution check.
HRESULT STDMETHODCALLTYPE DeviceCreateCommandSignature(const StandIn* self, const D3D12_COMMAND_SIGNATURE_DESC* desc,
                                                       void* signature, REFIID riid, void** commandSignature) noexcept
{
    auto* const device = InnerAs<ID3D12Device>(self);
    if (device == nullptr)
    {
        Record("device::slot041", "no desktop device");
        return E_NOTIMPL;
    }
    return CreateChild<ID3D12CommandSignature>(
        Kind::CommandSignature, riid, commandSignature, "device::CreateCommandSignature",
        [&](ComPtr<ID3D12CommandSignature>& created)
        {
            // Console type 105, a single-pass dispatch: its records are the three group counts (stride 12), so
            // it runs as a desktop dispatch.
            constexpr uint32_t kConsoleDispatch = 105;
            std::vector<D3D12_INDIRECT_ARGUMENT_DESC> arguments;
            D3D12_COMMAND_SIGNATURE_DESC desktop{};
            if (desc != nullptr)
            {
                desktop = *desc;
                if (desc->pArgumentDescs != nullptr)
                {
                    arguments.assign(desc->pArgumentDescs, std::next(desc->pArgumentDescs, desc->NumArgumentDescs));
                    for (auto& argument : arguments)
                    {
                        if (static_cast<uint32_t>(argument.Type) == kConsoleDispatch)
                        {
                            argument.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH;
                            Record("device::CreateCommandSignature type 105",
                                   "console single-pass dispatch; a dispatch");
                        }
                    }
                    desktop.pArgumentDescs = arguments.data();
                }
            }
            const HRESULT result = device->CreateCommandSignature(
                desc == nullptr ? nullptr : &desktop, Unwrap<ID3D12RootSignature>(signature), IID_PPV_ARGS(&created));
            if (FAILED(result) && desc != nullptr && desc->pArgumentDescs != nullptr)
            {
                std::string types;
                for (const auto& argument : std::span(desc->pArgumentDescs, desc->NumArgumentDescs))
                {
                    types += std::format(" {}", static_cast<int>(argument.Type));
                }
                Record("device::CreateCommandSignature refused",
                       std::format("stride {}, {} arguments, types{}, root signature {}", desc->ByteStride,
                                   desc->NumArgumentDescs, types, signature != nullptr));
            }
            return result;
        });
}

// list slot 27: ExecuteBundle (desktop slot). Observed with the bundle's list stand-in.
[[gsl::suppress("f.6")]] void STDMETHODCALLTYPE ListExecuteBundle(const StandIn* self, void* bundle) noexcept
{
    if (auto* const list = InnerAs<ID3D12GraphicsCommandList>(self))
    {
        list->ExecuteBundle(Unwrap<ID3D12GraphicsCommandList>(bundle));
    }
}

// list slot 61: ExecuteIndirect (desktop 59). Observed as (command-signature stand-in, 1, argument buffer,
// 0, null, 0) in the indirect-execution check.
[[gsl::suppress("f.6")]] void STDMETHODCALLTYPE ListExecuteIndirect(const StandIn* self, void* signature, UINT count,
                                                                    void* arguments, UINT64 argumentOffset,
                                                                    void* counts, UINT64 countOffset) noexcept
{
    if (SkipsWork(self, "list::ExecuteIndirect"))
    {
        return;
    }
    const bool compute = self->Bindings && self->Bindings->Pipeline && self->Bindings->Pipeline->IsCompute;
    if (auto* const list = InnerAs<ID3D12GraphicsCommandList>(self);
        list != nullptr && (compute || ApplyNativePipeline(self, *list, "list::ExecuteIndirect")) &&
        BindUserData(self, *list, compute, "list::ExecuteIndirect"))
    {
        list->ExecuteIndirect(Unwrap<ID3D12CommandSignature>(signature), count, Unwrap<ID3D12Resource>(arguments),
                              argumentOffset + OffsetOf(arguments), Unwrap<ID3D12Resource>(counts),
                              countOffset + OffsetOf(counts));
    }
}

// list slot 86: CopyResource (desktop 17). Observed as (readback buffer, results buffer) after the compute
// dispatch, next to CopyTextureRegion at its console-only slot 85.
[[gsl::suppress("f.6")]] void STDMETHODCALLTYPE ListCopyResource(const StandIn* self, void* destination,
                                                                 void* source) noexcept
{
    if (auto* const list = InnerAs<ID3D12GraphicsCommandList>(self))
    {
        list->CopyResource(Unwrap<ID3D12Resource>(destination), Unwrap<ID3D12Resource>(source));
    }
}

// device slot 38: GetCopyableFootprints (desktop slot). Observed as (texture description, 0, 7, 0, …) in
// the shader texture check, for a texture's 7 mips.
[[gsl::suppress("f.6")]] void STDMETHODCALLTYPE DeviceGetCopyableFootprints(
    const StandIn* self, const D3D12_RESOURCE_DESC* desc, UINT first, UINT count, UINT64 baseOffset,
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT* layouts, UINT* rows, UINT64* rowBytes, UINT64* totalBytes) noexcept
{
    if (auto* const device = InnerAs<ID3D12Device>(self); device != nullptr && desc != nullptr)
    {
        device->GetCopyableFootprints(desc, first, count, baseOffset, layouts, rows, rowBytes, totalBytes);
    }
}

// The size of a pipeline-state stream subobject of each type: its type, then its payload, aligned to a
// pointer, as the stream format lays them out (Microsoft Learn: D3D12_PIPELINE_STATE_STREAM_DESC).
template <typename Payload>
constexpr size_t SubobjectBytes() noexcept
{
    constexpr size_t kPayload =
        ((sizeof(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE) + alignof(Payload) - 1) / alignof(Payload)) * alignof(Payload);
    return ((kPayload + sizeof(Payload) + alignof(void*) - 1) / alignof(void*)) * alignof(void*);
}
static_assert(SubobjectBytes<ID3D12RootSignature*>() == 16 && SubobjectBytes<UINT>() == 8 &&
              SubobjectBytes<D3D12_SHADER_BYTECODE>() == 24);

// The console numbers the mesh-shader subobject 24, where the desktop has the amplification shader (its
// mesh shader is 25): observed as the only shader before the pixel shader in a mesh-only pipeline. Console
// values from 23 on are otherwise unknown.
constexpr uint32_t kConsoleMeshShaderSubobject = 24;

// The desktop type of a console subobject type, or nothing for one not observed.
constexpr std::optional<uint32_t> DesktopSubobjectType(uint32_t type) noexcept
{
    if (type == kConsoleMeshShaderSubobject)
    {
        return D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS;
    }
    if (type >= D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VIEW_INSTANCING + 1)
    {
        return std::nullopt;
    }
    return type;
}

// The size of the subobject of desktop `type`, or 0 for a type this doesn't know.
constexpr size_t SubobjectBytes(uint32_t type) noexcept
{
    switch (static_cast<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE>(type))
    {
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE:
        return SubobjectBytes<ID3D12RootSignature*>();
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DS:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_HS:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_GS:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_AS:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS:
        return SubobjectBytes<D3D12_SHADER_BYTECODE>();
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_STREAM_OUTPUT:
        return SubobjectBytes<D3D12_STREAM_OUTPUT_DESC>();
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND:
        return SubobjectBytes<D3D12_BLEND_DESC>();
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_MASK:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_NODE_MASK:
        return SubobjectBytes<UINT>();
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER:
        return SubobjectBytes<D3D12_RASTERIZER_DESC>();
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL:
        return SubobjectBytes<D3D12_DEPTH_STENCIL_DESC>();
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_INPUT_LAYOUT:
        return SubobjectBytes<D3D12_INPUT_LAYOUT_DESC>();
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_IB_STRIP_CUT_VALUE:
        return SubobjectBytes<D3D12_INDEX_BUFFER_STRIP_CUT_VALUE>();
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY:
        return SubobjectBytes<D3D12_PRIMITIVE_TOPOLOGY_TYPE>();
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS:
        return SubobjectBytes<D3D12_RT_FORMAT_ARRAY>();
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT:
        return SubobjectBytes<DXGI_FORMAT>();
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_DESC:
        return SubobjectBytes<DXGI_SAMPLE_DESC>();
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CACHED_PSO:
        return SubobjectBytes<D3D12_CACHED_PIPELINE_STATE>();
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_FLAGS:
        return SubobjectBytes<D3D12_PIPELINE_STATE_FLAGS>();
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL1:
        return SubobjectBytes<D3D12_DEPTH_STENCIL_DESC1>();
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VIEW_INSTANCING:
        return SubobjectBytes<D3D12_VIEW_INSTANCING_DESC>();
    default:
        return 0;
    }
}

constexpr bool IsShaderSubobject(uint32_t type) noexcept
{
    switch (static_cast<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE>(type))
    {
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DS:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_HS:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_GS:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_AS:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS:
        return true;
    default:
        return false;
    }
}

// device slot 86: the pipeline-stream CreatePipelineState (ID3D12Device2's, desktop 47), reached after a
// QueryInterface for ID3D12Device2. Observed as (&{0xD0, stream}, the desktop ID3D12PipelineState IID, out)
// in the mesh-shader check. The stream is copied with its root signature unwrapped and its subobject
// types made the desktop's; a subobject type this doesn't know is recorded, since the rest of the stream
// can't be read past it.
[[gsl::suppress("type.1"), gsl::suppress("f.6")]] HRESULT STDMETHODCALLTYPE DeviceCreatePipelineState(
    const StandIn* self, const D3D12_PIPELINE_STATE_STREAM_DESC* desc, REFIID riid, void** pipeline) noexcept
{
    ComPtr<ID3D12Device2> device;
    auto* const inner = InnerAs<ID3D12Device>(self);
    if (inner == nullptr || desc == nullptr || desc->pPipelineStateSubobjectStream == nullptr ||
        FAILED(inner->QueryInterface(IID_PPV_ARGS(&device))))
    {
        Record("device::slot086", "no desktop device with pipeline streams, or no description");
        return E_NOTIMPL;
    }
    try
    {
        // Pointer-aligned, as the stream is.
        std::vector<uint64_t> words((desc->SizeInBytes + 7) / 8);
        std::vector<std::vector<std::byte>> kept; // DXIL for native shaders, until the pipeline is made.
        std::optional<PipelineUserData> userData;
        std::wstring label;
        std::memcpy(words.data(), desc->pPipelineStateSubobjectStream, desc->SizeInBytes);
        const auto stream = std::as_writable_bytes(std::span(words)).first(desc->SizeInBytes);
        for (size_t offset = 0; offset + sizeof(uint32_t) <= stream.size();)
        {
            uint32_t console = 0;
            std::memcpy(&console, stream.subspan(offset).data(), sizeof(console));
            const auto desktopType = DesktopSubobjectType(console);
            const size_t bytes = desktopType ? SubobjectBytes(*desktopType) : 0;
            if (bytes == 0 || offset + bytes > stream.size())
            {
                Record(std::format("device::CreatePipelineState subobject {}", console), "not a known subobject type");
                return E_NOTIMPL;
            }
            const uint32_t type = *desktopType;
            std::memcpy(stream.subspan(offset).data(), &type, sizeof(type));
            if (IsShaderSubobject(type))
            {
                D3D12_SHADER_BYTECODE shader{};
                const auto value = stream.subspan(offset + sizeof(void*), sizeof(shader));
                std::memcpy(&shader, value.data(), sizeof(shader));
                std::vector<UserDataEntry> PipelineUserData::* stage = nullptr;
                using namespace std::string_view_literals;
                std::wstring_view name = L"shader"sv;
                switch (type)
                {
                case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS:
                    stage = &PipelineUserData::Vertex;
                    name = L"vs"sv;
                    break;
                case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS:
                    stage = &PipelineUserData::Pixel;
                    name = L"ps"sv;
                    break;
                case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS:
                    stage = &PipelineUserData::Compute;
                    name = L"cs"sv;
                    break;
                default:
                    break;
                }
                AddToLabel(label, name, shader);
                if (!ResolveShader(shader, kept, stage == nullptr ? nullptr : &userData, stage))
                {
                    return UntranslatedPipeline(riid, pipeline, "device::CreatePipelineState");
                }
                std::memcpy(value.data(), &shader, sizeof(shader));
            }
            if (type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT)
            {
                DXGI_FORMAT format{};
                const auto value = stream.subspan(offset + sizeof(uint32_t), sizeof(format));
                std::memcpy(&format, value.data(), sizeof(format));
                format = ToDesktopFormat(format);
                std::memcpy(value.data(), &format, sizeof(format));
            }
            if (type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS)
            {
                D3D12_RT_FORMAT_ARRAY formats{};
                const auto value = stream.subspan(offset + sizeof(uint32_t), sizeof(formats));
                std::memcpy(&formats, value.data(), sizeof(formats));
                std::ranges::transform(formats.RTFormats, std::begin(formats.RTFormats), ToDesktopFormat);
                std::memcpy(value.data(), &formats, sizeof(formats));
            }
            if (type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE)
            {
                void* signature = nullptr;
                const auto value = stream.subspan(offset + sizeof(void*), sizeof(void*));
                std::memcpy(static_cast<void*>(&signature), value.data(), sizeof(void*));
                auto* const desktop = Unwrap<ID3D12RootSignature>(signature);
                std::memcpy(value.data(), static_cast<const void*>(&desktop), sizeof(void*));
            }
            offset += bytes;
        }
        const D3D12_PIPELINE_STATE_STREAM_DESC copied{.SizeInBytes = desc->SizeInBytes,
                                                      .pPipelineStateSubobjectStream = words.data()};
        if (userData)
        {
            userData->IsCompute = !userData->Compute.empty();
        }
        const HRESULT result = OrUntranslated(
            riid, pipeline, "device::CreatePipelineState", !kept.empty(),
            CreateChild<ID3D12PipelineState>(
                Kind::PipelineState, riid, pipeline, "device::CreatePipelineState",
                [&](ComPtr<ID3D12PipelineState>& created)
                {
                    const HRESULT result = device->CreatePipelineState(&copied, IID_PPV_ARGS(&created));
                    if (FAILED(result))
                    {
                        Record(std::format("device::CreatePipelineState {:#x}", std::bit_cast<uint32_t>(result)),
                               "refused by the desktop device");
                    }
                    return result;
                }));
        KeepUserData(pipeline, result, userData, label);
        return result;
    }
    catch (...)
    {
        return E_OUTOFMEMORY;
    }
}

// device slot 19: CreateUnorderedAccessView (desktop slot). Observed as (texture stand-in, null counter,
// description, handle) in the shader texture check.
[[gsl::suppress("f.6")]] void STDMETHODCALLTYPE DeviceCreateUnorderedAccessView(
    const StandIn* self, void* resource, void* counter, const D3D12_UNORDERED_ACCESS_VIEW_DESC* desc,
    D3D12_CPU_DESCRIPTOR_HANDLE handle) noexcept
{
    const auto desktop = DesktopHandle(handle, "device::CreateUnorderedAccessView");
    if (auto* const device = InnerAs<ID3D12Device>(self);
        device != nullptr && desktop &&
        MadeFor(Unwrap<ID3D12Resource>(resource), D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                "device::CreateUnorderedAccessView"))
    {
        auto view = desc == nullptr ? std::nullopt : std::optional(*desc);
        if (view)
        {
            view->Format = ToDesktopFormat(view->Format);
        }
        device->CreateUnorderedAccessView(Unwrap<ID3D12Resource>(resource), Unwrap<ID3D12Resource>(counter),
                                          view ? &*view : nullptr, *desktop);
    }
}

// list slot 129: DispatchMesh (ID3D12GraphicsCommandList6's, desktop 79). Observed as (1, 1, 1) in the
// mesh-shader check, after a QueryInterface on the list for a console interface ID.
[[gsl::suppress("f.6")]] void STDMETHODCALLTYPE ListDispatchMesh(const StandIn* self, UINT x, UINT y, UINT z) noexcept
{
    if (SkipsWork(self, "list::DispatchMesh"))
    {
        return;
    }
    ComPtr<ID3D12GraphicsCommandList6> list;
    if (auto* const inner = InnerAs<ID3D12GraphicsCommandList>(self);
        inner != nullptr && SUCCEEDED(inner->QueryInterface(IID_PPV_ARGS(&list))) &&
        BindUserData(self, *inner, false, "list::DispatchMesh"))
    {
        list->DispatchMesh(x, y, z);
    }
}

// list slot 35: SetComputeRootDescriptorTable (desktop 31). Observed as (1, GPU handle) in the shader
// texture check.
[[gsl::suppress("f.6")]] void STDMETHODCALLTYPE
ListSetComputeRootDescriptorTable(const StandIn* self, UINT index, D3D12_GPU_DESCRIPTOR_HANDLE handle) noexcept
{
    if (auto* const list = InnerAs<ID3D12GraphicsCommandList>(self))
    {
        list->SetComputeRootDescriptorTable(index, handle);
        NoteRootAddress(self, true, index, handle.ptr);
    }
}

// fence slot 10: Signal (desktop slot). Observed as (1) in the CPU-side signal check.
[[gsl::suppress("f.6")]] HRESULT STDMETHODCALLTYPE FenceSignal(const StandIn* self, UINT64 value) noexcept
{
    auto* const fence = InnerAs<ID3D12Fence>(self);
    if (fence == nullptr)
    {
        return E_NOTIMPL;
    }
    const HRESULT result = fence->Signal(value);
    if (self->Mirror)
    {
        self->Mirror->Update();
    }
    return result;
}

// The thread pool passes the mirror it was registered with.
[[gsl::suppress("f.23")]] void CALLBACK UpdateFenceMirror(void* mirror, BOOLEAN /*timedOut*/) noexcept
{
    static_cast<const FenceMirror*>(mirror)->Update();
}

// fence slot 12: the console fence's GPU address, where its value lives; titles read it there. GPU addresses are
// the title's own addresses, so this is unified memory kept at the fence's value. 0 if it can't be made.
[[gsl::suppress("f.6")]] uint64_t STDMETHODCALLTYPE FenceGetGpuAddress(StandIn* self) noexcept
{
    auto* const fence = InnerAs<ID3D12Fence>(self);
    if (fence == nullptr)
    {
        return 0;
    }
    std::call_once(self->MirrorMade,
                   [&]() noexcept
                   {
                       try
                       {
                           auto mirror = std::make_unique<FenceMirror>();
                           mirror->Fence = fence;
                           mirror->Value = static_cast<uint64_t*>(UnifiedMemory::Instance().Allocate(
                               nullptr, sizeof(uint64_t), sizeof(uint64_t), 0, false));
                           mirror->Event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
                           if (mirror->Value == nullptr || mirror->Event == nullptr ||
                               !RegisterWaitForSingleObject(&mirror->Wait, mirror->Event, &UpdateFenceMirror,
                                                            mirror.get(), INFINITE, WT_EXECUTEDEFAULT))
                           {
                               Record("fence::GetGPUAddress", "no memory or wait for the fence's value");
                               return;
                           }
                           *mirror->Value = fence->GetCompletedValue();
                           if (const uint64_t pending = self->LastSignaled.load(); pending > *mirror->Value)
                           {
                               fence->SetEventOnCompletion(pending, mirror->Event);
                           }
                           self->Mirror = std::move(mirror);
                       }
                       catch (...) // NOLINT(bugprone-empty-catch): the title gets 0.
                       {
                       }
                   });
    return self->Mirror ? std::bit_cast<uint64_t>(self->Mirror->Value) : 0;
}

// queue slot 17: Wait (desktop 15). Observed as (fence stand-in, 1) in the GPU wait check.
[[gsl::suppress("f.6")]] HRESULT STDMETHODCALLTYPE QueueWait(const StandIn* self, void* fence, UINT64 value) noexcept
{
    auto* const queue = InnerAs<ID3D12CommandQueue>(self);
    return queue == nullptr ? E_NOTIMPL : queue->Wait(Unwrap<ID3D12Fence>(fence), value);
}

// queue slot 19: GetClockCalibration (desktop 17). Observed as (&gpu, &cpu) in the clock check.
[[gsl::suppress("f.6")]] HRESULT STDMETHODCALLTYPE QueueGetClockCalibration(const StandIn* self, UINT64* gpu,
                                                                            UINT64* cpu) noexcept
{
    auto* const queue = InnerAs<ID3D12CommandQueue>(self);
    return queue == nullptr ? E_NOTIMPL : queue->GetClockCalibration(gpu, cpu);
}

// list slot 40: SetGraphicsRoot32BitConstants (desktop 36). Observed as (0, 4, &constants, 0) in the
// triangle check.
[[gsl::suppress("f.6")]] void STDMETHODCALLTYPE ListSetGraphicsRoot32BitConstants(const StandIn* self, UINT index,
                                                                                  UINT count, const void* data,
                                                                                  UINT offset) noexcept
{
    if (auto* const list = InnerAs<ID3D12GraphicsCommandList>(self))
    {
        list->SetGraphicsRoot32BitConstants(index, count, data, offset);
        NoteRootConstants(self, false, index, count, data, offset);
    }
}

// list slot 48: IASetVertexBuffers (desktop 44). Observed as (0, 1, &views) in the triangle check, the
// views' addresses from GetGPUVirtualAddress, so they're translated.
[[gsl::suppress("f.6")]] void STDMETHODCALLTYPE ListIASetVertexBuffers(const StandIn* self, UINT start, UINT count,
                                                                       const D3D12_VERTEX_BUFFER_VIEW* views) noexcept
{
    auto* const list = InnerAs<ID3D12GraphicsCommandList>(self);
    if (list == nullptr)
    {
        return;
    }
    if (views == nullptr || count == 0)
    {
        list->IASetVertexBuffers(start, count, nullptr);
        return;
    }
    // D3D12 has at most 32 input slots.
    std::array<D3D12_VERTEX_BUFFER_VIEW, D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT> desktop{};
    const UINT used = std::min(count, UINT{D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT});
    const auto input = std::span(views, used);
    std::ranges::transform(input, desktop.begin(),
                           [](D3D12_VERTEX_BUFFER_VIEW view) noexcept
                           {
                               view.BufferLocation = DesktopAddress(view.BufferLocation);
                               if (view.BufferLocation == 0)
                               {
                                   view.SizeInBytes = 0;
                               }
                               return view;
                           });
    list->IASetVertexBuffers(start, used, desktop.data());
}

// list slot 51: ClearDepthStencilView (desktop 47). Observed as (DSV handle, 1 (depth), 0, 0) in the
// depth checks.
[[gsl::suppress("f.6")]] void STDMETHODCALLTYPE ListClearDepthStencilView(const StandIn* self,
                                                                          D3D12_CPU_DESCRIPTOR_HANDLE view,
                                                                          D3D12_CLEAR_FLAGS flags, FLOAT depth,
                                                                          UINT8 stencil, UINT count,
                                                                          const D3D12_RECT* rects) noexcept
{
    const auto desktop = DesktopHandle(view, "list::ClearDepthStencilView");
    if (auto* const list = InnerAs<ID3D12GraphicsCommandList>(self); list != nullptr && desktop)
    {
        ClearInState(*list, *desktop, D3D12_RESOURCE_STATE_DEPTH_WRITE,
                     [&]() noexcept { list->ClearDepthStencilView(*desktop, flags, depth, stencil, count, rects); });
    }
}

// ---- GPU memory commands (#150) ------------------------------------------------
// Console command lists write GPU memory by address: fill, copy, and a 64-bit write once earlier work is
// done. Matched against a test title's GPU-memory check, each recorded with its arguments. The addresses
// are in unified memory, so each becomes the backing buffer and offset it's in, moved out of COMMON for
// the command and back after it.

D3D12_RESOURCE_BARRIER StateBarrier(ID3D12Resource* resource, D3D12_RESOURCE_STATES before,
                                    D3D12_RESOURCE_STATES after) noexcept
{
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = resource;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barrier.Transition.StateBefore = before;
    barrier.Transition.StateAfter = after;
    return barrier;
}

// Earlier GPU work, through any resource or address, is done with the memory first.
[[gsl::suppress("f.6")]] void WaitForEarlierWork(ID3D12GraphicsCommandList& list) noexcept
{
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    barrier.UAV.pResource = nullptr;
    list.ResourceBarrier(1, &barrier);
}

ListCommands& CommandsOf(StandIn& list)
{
    if (!list.Commands)
    {
        list.Commands = std::make_unique<ListCommands>();
    }
    return *list.Commands;
}

// The backing buffer behind a title GPU range, kept alive with the list until it's reset.
std::optional<UnifiedMemory::BufferRange> ListBuffer(StandIn& list, D3D12_GPU_VIRTUAL_ADDRESS address, uint64_t bytes)
{
    auto range = UnifiedMemory::Instance().BufferAt(address, bytes);
    if (range)
    {
        CommandsOf(list).Scratch.push_back(range->Buffer);
    }
    return range;
}

// A buffer of `bytes` the list keeps until it's reset.
ID3D12Resource* ListScratch(StandIn& list, ID3D12Device& device, D3D12_HEAP_TYPE type, uint64_t bytes,
                            D3D12_RESOURCE_STATES state)
{
    const D3D12_HEAP_PROPERTIES heap{.Type = type,
                                     .CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
                                     .MemoryPoolPreference = D3D12_MEMORY_POOL_UNKNOWN,
                                     .CreationNodeMask = 0,
                                     .VisibleNodeMask = 0};
    const D3D12_RESOURCE_DESC desc{.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER,
                                   .Alignment = 0,
                                   .Width = bytes,
                                   .Height = 1,
                                   .DepthOrArraySize = 1,
                                   .MipLevels = 1,
                                   .Format = DXGI_FORMAT_UNKNOWN,
                                   .SampleDesc = {.Count = 1, .Quality = 0},
                                   .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                                   .Flags = D3D12_RESOURCE_FLAG_NONE};
    ComPtr<ID3D12Resource> buffer;
    if (FAILED(
            device.CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, state, nullptr, IID_PPV_ARGS(&buffer))))
    {
        return nullptr;
    }
    return CommandsOf(list).Scratch.emplace_back(std::move(buffer)).Get();
}

[[gsl::suppress("f.6")]] ComPtr<ID3D12Device> DeviceOf(ID3D12GraphicsCommandList& list) noexcept
{
    ComPtr<ID3D12Device> device;
    std::ignore = list.GetDevice(IID_PPV_ARGS(&device));
    return device;
}

void RecordArguments(std::string_view symbol, std::string_view note) noexcept
{
    try
    {
        Record(symbol, note);
    }
    catch (...) // NOLINT(bugprone-empty-catch): recording is best effort.
    {
    }
}

// list slot 63: fill with a 32-bit value. Observed as (GPU address, 0x4000, 0xFEEDFACE, 0). Small fills are
// written as immediates; larger ones are copied from a buffer of the value.
// The immediates are at most 256 KiB / 4 of them, so their count fits a UINT.
[[gsl::suppress("f.6"), gsl::suppress("type.1")]] void STDMETHODCALLTYPE
ListFillMemory(StandIn* self, D3D12_GPU_VIRTUAL_ADDRESS address, UINT64 bytes, UINT value, UINT flags) noexcept
{
    auto* const list = InnerAs<ID3D12GraphicsCommandList>(self);
    ComPtr<ID3D12GraphicsCommandList2> immediate;
    if (self == nullptr || list == nullptr || FAILED(list->QueryInterface(IID_PPV_ARGS(&immediate))) || bytes == 0 ||
        bytes % 4 != 0)
    {
        RecordArguments("list::FillMemory", "no desktop list, or not whole 32-bit values");
        return;
    }
    try
    {
        if (flags != 0)
        {
            Record(std::format("list::FillMemory flags {:#x}", flags), "not used");
        }
        const auto range = ListBuffer(*self, address, bytes);
        if (!range)
        {
            Record("list::FillMemory address", "not in GPU-visible memory");
            return;
        }
        ID3D12Resource* const buffer = range->Buffer.Get();
        if (buffer == nullptr)
        {
            return;
        }
        WaitForEarlierWork(*list);
        const auto before = StateBarrier(buffer, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
        list->ResourceBarrier(1, &before);
        constexpr uint64_t kImmediateBytes = uint64_t{256} << 10;
        if (bytes <= kImmediateBytes)
        {
            std::vector<D3D12_WRITEBUFFERIMMEDIATE_PARAMETER> values(bytes / 4);
            const uint64_t start = buffer->GetGPUVirtualAddress() + range->Offset;
            for (size_t index = 0; index < values.size(); ++index)
            {
                values.at(index) = {.Dest = start + (index * 4), .Value = value};
            }
            immediate->WriteBufferImmediate(static_cast<UINT>(values.size()), values.data(), nullptr);
        }
        else
        {
            const auto device = DeviceOf(*list);
            const uint64_t chunk = std::min<uint64_t>(bytes, uint64_t{1} << 20);
            ID3D12Resource* const pattern = device ? ListScratch(*self, *device.Get(), D3D12_HEAP_TYPE_UPLOAD, chunk,
                                                                 D3D12_RESOURCE_STATE_GENERIC_READ)
                                                   : nullptr;
            void* mapped = nullptr;
            if (pattern != nullptr && SUCCEEDED(pattern->Map(0, nullptr, &mapped)))
            {
                std::ranges::fill(std::span(static_cast<UINT*>(mapped), chunk / 4), value);
                pattern->Unmap(0, nullptr);
                for (uint64_t done = 0; done < bytes; done += chunk)
                {
                    list->CopyBufferRegion(buffer, range->Offset + done, pattern, 0, std::min(chunk, bytes - done));
                }
            }
        }
        const auto after = StateBarrier(buffer, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
        list->ResourceBarrier(1, &after);
    }
    catch (...) // NOLINT(bugprone-empty-catch): nothing more is recorded if the values can't be built.
    {
    }
}

// list slot 62: copy between GPU addresses. Observed as (destination, source, 0x4000, 0). A copy within one
// backing buffer goes through a scratch buffer, as a buffer can't be both copied from and to at once.
[[gsl::suppress("f.6")]] void STDMETHODCALLTYPE ListCopyMemory(StandIn* self, D3D12_GPU_VIRTUAL_ADDRESS destination,
                                                               D3D12_GPU_VIRTUAL_ADDRESS source, UINT64 bytes,
                                                               UINT flags) noexcept
{
    auto* const list = InnerAs<ID3D12GraphicsCommandList>(self);
    if (self == nullptr || list == nullptr || bytes == 0)
    {
        return;
    }
    try
    {
        if (flags != 0)
        {
            Record(std::format("list::CopyMemory flags {:#x}", flags), "not used");
        }
        const auto to = ListBuffer(*self, destination, bytes);
        const auto from = ListBuffer(*self, source, bytes);
        if (!to || !from)
        {
            Record("list::CopyMemory address", "not in GPU-visible memory");
            return;
        }
        WaitForEarlierWork(*list);
        ID3D12Resource* const target = to->Buffer.Get();
        ID3D12Resource* const origin = from->Buffer.Get();
        if (target == nullptr || origin == nullptr)
        {
            return;
        }
        if (target != origin)
        {
            const std::array before = {
                StateBarrier(origin, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE),
                StateBarrier(target, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST)};
            list->ResourceBarrier(UINT{2}, before.data());
            list->CopyBufferRegion(target, to->Offset, origin, from->Offset, bytes);
            const std::array after = {
                StateBarrier(origin, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON),
                StateBarrier(target, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON)};
            list->ResourceBarrier(UINT{2}, after.data());
            return;
        }
        const auto device = DeviceOf(*list);
        ID3D12Resource* const staging =
            device ? ListScratch(*self, *device.Get(), D3D12_HEAP_TYPE_DEFAULT, bytes, D3D12_RESOURCE_STATE_COPY_DEST)
                   : nullptr;
        if (staging == nullptr)
        {
            Record("list::CopyMemory staging", "no scratch buffer for a copy within one buffer");
            return;
        }
        const auto read = StateBarrier(origin, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
        list->ResourceBarrier(1, &read);
        list->CopyBufferRegion(staging, 0, origin, from->Offset, bytes);
        const std::array swap = {
            StateBarrier(origin, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_DEST),
            StateBarrier(staging, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE)};
        list->ResourceBarrier(UINT{2}, swap.data());
        list->CopyBufferRegion(target, to->Offset, staging, 0, bytes);
        const auto done = StateBarrier(target, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
        list->ResourceBarrier(1, &done);
    }
    catch (...) // NOLINT(bugprone-empty-catch): recording is best effort.
    {
    }
}

// list slot 72: write a 64-bit value once earlier work is done. Observed as (GPU address, value, 0, 0), and
// with a flag for the GPU timestamp instead of the value. The value is two marker-mode immediates; the
// timestamp is a timestamp query resolved into the address.
[[gsl::suppress("f.6")]] void STDMETHODCALLTYPE ListWrite64BottomOfPipe(StandIn* self,
                                                                        D3D12_GPU_VIRTUAL_ADDRESS address, UINT64 value,
                                                                        UINT flush, UINT flags) noexcept
{
    auto* const list = InnerAs<ID3D12GraphicsCommandList>(self);
    ComPtr<ID3D12GraphicsCommandList2> immediate;
    if (self == nullptr || list == nullptr || FAILED(list->QueryInterface(IID_PPV_ARGS(&immediate))))
    {
        return;
    }
    try
    {
        Core::LogTrace("list::Write64BottomOfPipe({:#x}, {:#x}, flush {:#x}, flags {:#x})", address, value, flush,
                       flags);
        if (flush != 0 || (flags & ~kBottomOfPipeTimestamp) != 0)
        {
            Record(std::format("list::Write64BottomOfPipe flush {:#x} flags {:#x}", flush, flags), "not used");
        }
        const auto range = ListBuffer(*self, address, sizeof(uint64_t));
        if (!range)
        {
            if ((flags & kBottomOfPipeTimestamp) == 0 && address != 0)
            {
                CommandsOf(*self).CpuWrites.push_back(
                    CpuWrite{.Address = address, .Value = value, .Bytes = sizeof(uint64_t)});
            }
            return;
        }
        ID3D12Resource* const buffer = range->Buffer.Get();
        if (buffer == nullptr)
        {
            return;
        }
        const auto before = StateBarrier(buffer, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
        list->ResourceBarrier(1, &before);
        if ((flags & kBottomOfPipeTimestamp) != 0)
        {
            if (!CommandsOf(*self).Stamps)
            {
                const auto device = DeviceOf(*list);
                const D3D12_QUERY_HEAP_DESC desc{.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP, .Count = 1, .NodeMask = 0};
                if (device)
                {
                    std::ignore = device->CreateQueryHeap(&desc, IID_PPV_ARGS(&CommandsOf(*self).Stamps));
                }
            }
            if (CommandsOf(*self).Stamps)
            {
                list->EndQuery(CommandsOf(*self).Stamps.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0);
                list->ResolveQueryData(CommandsOf(*self).Stamps.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0, 1, buffer,
                                       range->Offset);
            }
        }
        else
        {
            const uint64_t start = buffer->GetGPUVirtualAddress() + range->Offset;
            const auto halves = std::bit_cast<std::array<UINT, 2>>(value);
            const std::array values = {D3D12_WRITEBUFFERIMMEDIATE_PARAMETER{.Dest = start, .Value = halves.front()},
                                       D3D12_WRITEBUFFERIMMEDIATE_PARAMETER{.Dest = start + 4, .Value = halves.back()}};
            const std::array modes = {D3D12_WRITEBUFFERIMMEDIATE_MODE_MARKER_OUT,
                                      D3D12_WRITEBUFFERIMMEDIATE_MODE_MARKER_OUT};
            immediate->WriteBufferImmediate(UINT{2}, values.data(), modes.data());
        }
        const auto after = StateBarrier(buffer, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
        list->ResourceBarrier(1, &after);
    }
    catch (...) // NOLINT(bugprone-empty-catch): recording is best effort.
    {
    }
}

// list slot 71: write a 32-bit value once earlier work is done, (GPU address, value, flush, flags), as slot 72
// writes 64 bits. Observed writing 0 into memory the title then reads.
[[gsl::suppress("f.6"), gsl::suppress("f.23")]] void STDMETHODCALLTYPE ListWrite32BottomOfPipe(
    StandIn* self, D3D12_GPU_VIRTUAL_ADDRESS address, UINT value, UINT /*flush*/, UINT /*flags*/) noexcept
{
    auto* const list = InnerAs<ID3D12GraphicsCommandList>(self);
    ComPtr<ID3D12GraphicsCommandList2> immediate;
    if (self == nullptr || list == nullptr || address == 0 || FAILED(list->QueryInterface(IID_PPV_ARGS(&immediate))))
    {
        return;
    }
    try
    {
        const auto range = ListBuffer(*self, address, sizeof(uint32_t));
        if (!range || range->Buffer == nullptr)
        {
            CommandsOf(*self).CpuWrites.push_back(CpuWrite{.Address = address, .Value = value, .Bytes = sizeof(value)});
            return;
        }
        ID3D12Resource* const buffer = range->Buffer.Get(); // Tested just above.
        const auto before = StateBarrier(buffer, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
        list->ResourceBarrier(1, &before);
        const D3D12_WRITEBUFFERIMMEDIATE_PARAMETER parameter{.Dest = buffer->GetGPUVirtualAddress() + range->Offset,
                                                             .Value = value};
        const D3D12_WRITEBUFFERIMMEDIATE_MODE mode = D3D12_WRITEBUFFERIMMEDIATE_MODE_MARKER_OUT;
        immediate->WriteBufferImmediate(1, &parameter, &mode);
        const auto after = StateBarrier(buffer, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
        list->ResourceBarrier(1, &after);
    }
    catch (...) // NOLINT(bugprone-empty-catch): the write is dropped.
    {
    }
}

// list slot 146: the enhanced barriers, (group count, groups). Every desktop use of a resource moves it to the
// state it needs first, so only their ordering matters: a barrier on all UAV work.
[[gsl::suppress("f.6")]] void STDMETHODCALLTYPE ListBarrierGroups(const StandIn* self, UINT count,
                                                                  const void* /*groups*/) noexcept
{
    if (auto* const list = InnerAs<ID3D12GraphicsCommandList>(self); list != nullptr && count != 0)
    {
        WaitForEarlierWork(*list);
    }
}

// list slot 101: a console driver hint, (feature, value). None apply on the desktop.
uint64_t STDMETHODCALLTYPE ListDriverHint(const StandIn* /*self*/, uint64_t /*feature*/, uint64_t /*value*/) noexcept
{
    return 0;
}

// ---- Compute -----------------------------------------------------------------
// Matched against a test title's compute passes, each recorded with its arguments: pipeline, root
// signature, root constants, two root UAVs from GetGPUVirtualAddress, a dispatch with timestamps
// around it, and a copy of the results into a readback buffer.

// list slot 14: Dispatch (desktop slot). Observed as (4096, 1, 1).
[[gsl::suppress("f.6")]] void STDMETHODCALLTYPE ListDispatch(const StandIn* self, UINT x, UINT y, UINT z) noexcept
{
    if (SkipsWork(self, "list::Dispatch"))
    {
        return;
    }
    if (auto* const list = InnerAs<ID3D12GraphicsCommandList>(self);
        list != nullptr && BindUserData(self, *list, true, "list::Dispatch"))
    {
        list->Dispatch(x, y, z);
    }
}

// list slot 80: the console's dispatch, (x, y, z, flags); the flags tune the console's thread launch.
[[gsl::suppress("f.6")]] void STDMETHODCALLTYPE ListDispatchConsole(const StandIn* self, UINT x, UINT y, UINT z,
                                                                    UINT /*flags*/) noexcept
{
    ListDispatch(self, x, y, z);
}

// list slot 15: CopyBufferRegion (desktop slot). Observed as (readback buffer, 0, results buffer, 0, size).
[[gsl::suppress("f.6")]] void STDMETHODCALLTYPE ListCopyBufferRegion(const StandIn* self, void* destination,
                                                                     UINT64 destinationOffset, void* source,
                                                                     UINT64 sourceOffset, UINT64 bytes) noexcept
{
    if (auto* const list = InnerAs<ID3D12GraphicsCommandList>(self))
    {
        list->CopyBufferRegion(Unwrap<ID3D12Resource>(destination), destinationOffset + OffsetOf(destination),
                               Unwrap<ID3D12Resource>(source), sourceOffset + OffsetOf(source), bytes);
    }
}

// list slot 25: SetPipelineState (desktop slot). Observed with the compute pipeline-state stand-in.
[[gsl::suppress("f.6")]] void STDMETHODCALLTYPE ListSetPipelineState(const StandIn* self, void* pipeline) noexcept
{
    auto* const list = InnerAs<ID3D12GraphicsCommandList>(self);
    if (list == nullptr)
    {
        return;
    }
    self->SkipWork = IsUntranslated(pipeline);
    if (ListBindings* const bindings = BindingsOf(self))
    {
        NotePipeline(*bindings, pipeline);
    }
    // A native graphics pipeline's desktop one is set when the list draws.
    if (!self->SkipWork && NativeOf(pipeline) == nullptr)
    {
        list->SetPipelineState(Unwrap<ID3D12PipelineState>(pipeline));
    }
}

// list slot 29: EndQuery (desktop 53). Observed as (query-heap stand-in, 2 (timestamp), index).
[[gsl::suppress("f.6")]] void STDMETHODCALLTYPE ListEndQuery(const StandIn* self, void* heap, D3D12_QUERY_TYPE type,
                                                             UINT index) noexcept
{
    if (auto* const list = InnerAs<ID3D12GraphicsCommandList>(self))
    {
        list->EndQuery(Unwrap<ID3D12QueryHeap>(heap), type, index);
    }
}

// list slot 30: ResolveQueryData (desktop 54). Observed as (query-heap stand-in, 2, 0, 2, readback
// buffer, offset), right after the second timestamp.
[[gsl::suppress("f.6")]] void STDMETHODCALLTYPE ListResolveQueryData(const StandIn* self, void* heap,
                                                                     D3D12_QUERY_TYPE type, UINT start, UINT count,
                                                                     void* destination, UINT64 offset) noexcept
{
    if (auto* const list = InnerAs<ID3D12GraphicsCommandList>(self))
    {
        list->ResolveQueryData(Unwrap<ID3D12QueryHeap>(heap), type, start, count, Unwrap<ID3D12Resource>(destination),
                               offset + OffsetOf(destination));
    }
}

// list slot 33: SetComputeRootSignature (desktop 29). Observed with the root-signature stand-in.
[[gsl::suppress("f.6")]] void STDMETHODCALLTYPE ListSetComputeRootSignature(const StandIn* self,
                                                                            void* signature) noexcept
{
    if (auto* const list = InnerAs<ID3D12GraphicsCommandList>(self))
    {
        list->SetComputeRootSignature(Unwrap<ID3D12RootSignature>(signature));
        NoteRootSignature(self, true, signature);
    }
}

// list slot 39: SetComputeRoot32BitConstants (desktop 35). Observed as (0, 5, &constants, 0).
[[gsl::suppress("f.6")]] void STDMETHODCALLTYPE ListSetComputeRoot32BitConstants(const StandIn* self, UINT index,
                                                                                 UINT count, const void* data,
                                                                                 UINT offset) noexcept
{
    if (auto* const list = InnerAs<ID3D12GraphicsCommandList>(self))
    {
        list->SetComputeRoot32BitConstants(index, count, data, offset);
        NoteRootConstants(self, true, index, count, data, offset);
    }
}

// list slot 45: SetComputeRootUnorderedAccessView (desktop 41). Observed as (1, GPU address) and
// (2, GPU address), the addresses from GetGPUVirtualAddress plus an offset.
[[gsl::suppress("f.6")]] void STDMETHODCALLTYPE
ListSetComputeRootUnorderedAccessView(const StandIn* self, UINT index, D3D12_GPU_VIRTUAL_ADDRESS address) noexcept
{
    if (auto* const list = InnerAs<ID3D12GraphicsCommandList>(self))
    {
        list->SetComputeRootUnorderedAccessView(index, DesktopAddress(address));
        NoteRootAddress(self, true, index, address);
    }
}

// list slots 37 and 38: SetComputeRoot32BitConstant and SetGraphicsRoot32BitConstant (desktop 33 and 34), placed
// as the documented methods around them are.
[[gsl::suppress("f.6")]] void STDMETHODCALLTYPE ListSetComputeRoot32BitConstant(const StandIn* self, UINT index,
                                                                                UINT value, UINT offset) noexcept
{
    if (auto* const list = InnerAs<ID3D12GraphicsCommandList>(self))
    {
        list->SetComputeRoot32BitConstant(index, value, offset);
        NoteRootConstants(self, true, index, 1, &value, offset);
    }
}

[[gsl::suppress("f.6")]] void STDMETHODCALLTYPE ListSetGraphicsRoot32BitConstant(const StandIn* self, UINT index,
                                                                                 UINT value, UINT offset) noexcept
{
    if (auto* const list = InnerAs<ID3D12GraphicsCommandList>(self))
    {
        list->SetGraphicsRoot32BitConstant(index, value, offset);
        NoteRootConstants(self, false, index, 1, &value, offset);
    }
}

// list slots 41 to 46: the root CBV, SRV and UAV setters (desktop 37 to 42), compute then graphics for each.
// Observed: slot 44 (graphics SRV) as (0, an address below 4 GiB) in a retail title's frames.
template <void (STDMETHODCALLTYPE ID3D12GraphicsCommandList::*Set)(UINT, D3D12_GPU_VIRTUAL_ADDRESS), bool Compute>
[[gsl::suppress("f.6")]] void STDMETHODCALLTYPE ListSetRootView(const StandIn* self, UINT index,
                                                                D3D12_GPU_VIRTUAL_ADDRESS address) noexcept
{
    if (auto* const list = InnerAs<ID3D12GraphicsCommandList>(self))
    {
        (list->*Set)(index, DesktopAddress(address));
        NoteRootAddress(self, Compute, index, address);
    }
}

// ---- Frame loop --------------------------------------------------------------
// Matched against the title's known frame order in an observed run (see #121): reset, barriers,
// texture upload, clear, draw, execute, present, signal. Command-list methods from desktop slot 28
// on sit four slots later on the console; CopyTextureRegion moved to slot 85; the queue's Signal
// sits two slots later.

// The console back buffers' state (0x100000) isn't a desktop state; the desktop uses COMMON.
constexpr D3D12_RESOURCE_STATES DesktopState(D3D12_RESOURCE_STATES state) noexcept
{
    constexpr uint32_t kConsoleDisplayState = 0x0010'0000;
    return (std::bit_cast<uint32_t>(state) & kConsoleDisplayState) != 0 ? D3D12_RESOURCE_STATE_COMMON : state;
}

// fence slot 8: GetCompletedValue (desktop slot). Observed before the first frame's reset.
[[gsl::suppress("f.6")]] UINT64 STDMETHODCALLTYPE FenceGetCompletedValue(const StandIn* self) noexcept
{
    auto* const fence = InnerAs<ID3D12Fence>(self);
    return fence == nullptr ? 0 : fence->GetCompletedValue();
}

// fence slot 9: SetEventOnCompletion (desktop slot), next to GetCompletedValue in the frame wait.
[[gsl::suppress("f.6")]] HRESULT STDMETHODCALLTYPE FenceSetEventOnCompletion(const StandIn* self, UINT64 value,
                                                                             HANDLE event) noexcept
{
    auto* const fence = InnerAs<ID3D12Fence>(self);
    return fence == nullptr ? E_NOTIMPL : fence->SetEventOnCompletion(value, event);
}

// allocator slot 8: Reset (desktop slot). Observed first in each frame.
[[gsl::suppress("f.6")]] HRESULT STDMETHODCALLTYPE AllocatorReset(const StandIn* self) noexcept
{
    auto* const allocator = InnerAs<ID3D12CommandAllocator>(self);
    if (allocator == nullptr)
    {
        return E_NOTIMPL;
    }
    const HRESULT result = allocator->Reset();
    if (SUCCEEDED(result) && self->Pool)
    {
        self->Pool->Reset();
    }
    return result;
}

// list slot 10: Reset (desktop slot). Observed as (allocator stand-in, pipeline-state stand-in).
[[gsl::suppress("f.6")]] HRESULT STDMETHODCALLTYPE ListReset(StandIn* self, void* allocator, void* pipeline) noexcept
{
    auto* const list = InnerAs<ID3D12GraphicsCommandList>(self);
    if (list == nullptr)
    {
        return E_NOTIMPL;
    }
    self->Shown.Reset();
    if (self->Commands)
    {
        self->Commands->Scratch.clear();
        self->Commands->CpuWrites.clear();
    }
    self->SkipWork = IsUntranslated(pipeline);
    ResetBindings(self, allocator, pipeline);
    return list->Reset(Unwrap<ID3D12CommandAllocator>(allocator), Unwrap<ID3D12PipelineState>(pipeline));
}

// list slot 139: the console's Reset, (allocator, pipeline, flags). The flags tune the console's command
// memory. Newer console lists have two more methods before ExecuteIndirect, so their slots from 59 on are two
// later than older titles' (ExecuteIndirect 61, DispatchMesh 129).
[[gsl::suppress("f.6")]] HRESULT STDMETHODCALLTYPE ListResetConsole(StandIn* self, void* allocator, void* pipeline,
                                                                    uint32_t /*flags*/) noexcept
{
    return ListReset(self, allocator, pipeline);
}

// list slots 131 and 132: the console's pipeline syncs at the top and bottom of the pipe, (flags, control,
// address, size): waits for earlier work and cache flushes. On the desktop, a barrier on all UAV work.
[[gsl::suppress("f.6")]] void STDMETHODCALLTYPE ListPipelineSync(const StandIn* self, uint32_t /*flags*/,
                                                                 uint32_t /*control*/, uint64_t /*address*/,
                                                                 uint64_t /*size*/) noexcept
{
    if (auto* const list = InnerAs<ID3D12GraphicsCommandList>(self))
    {
        WaitForEarlierWork(*list);
    }
}

// list slot 26: ResourceBarrier (desktop slot). Observed as (2, barriers). Resources are unwrapped,
// console-only states mapped, and a display resource moved to a presentable state is remembered.
[[gsl::suppress("f.6")]] void STDMETHODCALLTYPE ListResourceBarrier(StandIn* self, UINT count,
                                                                    const D3D12_RESOURCE_BARRIER* barriers) noexcept
{
    auto* const list = InnerAs<ID3D12GraphicsCommandList>(self);
    if (list == nullptr || barriers == nullptr || count == 0)
    {
        return;
    }
    try
    {
        std::vector<D3D12_RESOURCE_BARRIER> desktop(std::span(barriers, count).begin(),
                                                    std::span(barriers, count).end());
        for (auto& barrier : desktop)
        {
            if (barrier.Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION)
            {
                void* const original = barrier.Transition.pResource;
                barrier.Transition.pResource = Unwrap<ID3D12Resource>(original);
                barrier.Transition.StateBefore = DesktopState(barrier.Transition.StateBefore);
                barrier.Transition.StateAfter = DesktopState(barrier.Transition.StateAfter);
                RememberState(barrier.Transition.pResource, barrier.Transition.StateAfter);
                if (IsStandIn(original) && static_cast<const StandIn*>(original)->Display &&
                    barrier.Transition.StateAfter == D3D12_RESOURCE_STATE_COMMON)
                {
                    self->Shown = barrier.Transition.pResource;
                }
            }
            else if (barrier.Type == D3D12_RESOURCE_BARRIER_TYPE_ALIASING)
            {
                barrier.Aliasing.pResourceBefore = Unwrap<ID3D12Resource>(barrier.Aliasing.pResourceBefore);
                barrier.Aliasing.pResourceAfter = Unwrap<ID3D12Resource>(barrier.Aliasing.pResourceAfter);
            }
            else
            {
                barrier.UAV.pResource = Unwrap<ID3D12Resource>(barrier.UAV.pResource);
            }
        }
        list->ResourceBarrier(count, desktop.data());
    }
    catch (...) // NOLINT(bugprone-empty-catch): a barrier that can't be copied is dropped.
    {
    }
}

// list slot 85: CopyTextureRegion. Observed as (destination, 0, 0, 0, source) at the title's
// texture upload: the desktop arguments, at a console-only slot.
[[gsl::suppress("f.6")]] void STDMETHODCALLTYPE ListCopyTextureRegion(const StandIn* self,
                                                                      const D3D12_TEXTURE_COPY_LOCATION* destination,
                                                                      UINT x, UINT y, UINT z,
                                                                      const D3D12_TEXTURE_COPY_LOCATION* source,
                                                                      const D3D12_BOX* box) noexcept
{
    auto* const list = InnerAs<ID3D12GraphicsCommandList>(self);
    if (list == nullptr || destination == nullptr || source == nullptr)
    {
        return;
    }
    D3D12_TEXTURE_COPY_LOCATION to = *destination;
    D3D12_TEXTURE_COPY_LOCATION from = *source;
    to.pResource = Unwrap<ID3D12Resource>(to.pResource);
    from.pResource = Unwrap<ID3D12Resource>(from.pResource);
    list->CopyTextureRegion(&to, x, y, z, &from, box);
}

// list slot 32: SetDescriptorHeaps (desktop 28). Observed as (1, &heap stand-in).
[[gsl::suppress("f.6")]] void STDMETHODCALLTYPE ListSetDescriptorHeaps(const StandIn* self, UINT count,
                                                                       ID3D12DescriptorHeap* const* heaps) noexcept
{
    auto* const list = InnerAs<ID3D12GraphicsCommandList>(self);
    if (list == nullptr || heaps == nullptr || count == 0 || count > 2)
    {
        return;
    }
    std::array<ID3D12DescriptorHeap*, 2> desktop{};
    std::ranges::transform(std::span(heaps, count), desktop.begin(),
                           [](ID3D12DescriptorHeap* heap) noexcept { return Unwrap<ID3D12DescriptorHeap>(heap); });
    list->SetDescriptorHeaps(count, desktop.data());
    if (ListBindings* const bindings = BindingsOf(self))
    {
        bindings->Views.reset();
        for (const void* const heap : std::span(heaps, count))
        {
            if (IsStandIn(heap) && static_cast<const StandIn*>(heap)->ViewTableGpu)
            {
                bindings->Views = static_cast<const StandIn*>(heap)->ViewTableGpu;
            }
        }
    }
}

// list slot 34: SetGraphicsRootSignature (desktop 30). Observed with the root-signature stand-in.
[[gsl::suppress("f.6")]] void STDMETHODCALLTYPE ListSetGraphicsRootSignature(const StandIn* self,
                                                                             void* signature) noexcept
{
    if (auto* const list = InnerAs<ID3D12GraphicsCommandList>(self))
    {
        list->SetGraphicsRootSignature(Unwrap<ID3D12RootSignature>(signature));
        NoteRootSignature(self, false, signature);
    }
}

// list slot 36: SetGraphicsRootDescriptorTable (desktop 32). Observed as (index, GPU handle).
[[gsl::suppress("f.6")]] void STDMETHODCALLTYPE
ListSetGraphicsRootDescriptorTable(const StandIn* self, UINT index, D3D12_GPU_DESCRIPTOR_HANDLE handle) noexcept
{
    if (auto* const list = InnerAs<ID3D12GraphicsCommandList>(self))
    {
        list->SetGraphicsRootDescriptorTable(index, handle);
        NoteRootAddress(self, false, index, handle.ptr);
    }
}

// The bound targets' formats, for native graphics pipelines. With `single`, the first handle starts a range.
[[gsl::suppress("f.6")]] void NoteTargets(ID3D12GraphicsCommandList& list, DrawTargets& targets, UINT count,
                                          bool single, std::span<const D3D12_CPU_DESCRIPTOR_HANDLE> handles,
                                          const std::optional<D3D12_CPU_DESCRIPTOR_HANDLE>& depth) noexcept
{
    UINT increment = 0;
    if (ComPtr<ID3D12Device> device; single && count > 1 && SUCCEEDED(list.GetDevice(IID_PPV_ARGS(&device))))
    {
        increment = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    }
    targets.Formats = {};
    targets.Count = std::min<UINT>(count, D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT);
    targets.Samples = 1;
    for (UINT index = 0; index < targets.Count; ++index)
    {
        D3D12_CPU_DESCRIPTOR_HANDLE handle = handles.front();
        if (single)
        {
            handle.ptr += static_cast<size_t>(index) * increment;
        }
        else
        {
            handle = handles.subspan(index).front();
        }
        const auto [format, samples] = ViewTargets::Instance().Format(handle);
        targets.Formats.at(index) = format;
        targets.Samples = samples;
    }
    targets.Depth = DXGI_FORMAT_UNKNOWN;
    if (depth)
    {
        const auto [format, samples] = ViewTargets::Instance().Format(*depth);
        targets.Depth = format;
        targets.Samples = samples;
    }
}

// list slot 50: OMSetRenderTargets (desktop 46). Observed as (1, &RTV handle, ...), the same handle
// the title then clears.
[[gsl::suppress("f.6")]] void STDMETHODCALLTYPE
ListOMSetRenderTargets(const StandIn* self, UINT count, const D3D12_CPU_DESCRIPTOR_HANDLE* targets, BOOL single,
                       const D3D12_CPU_DESCRIPTOR_HANDLE* depth) noexcept
{
    auto* const list = InnerAs<ID3D12GraphicsCommandList>(self);
    if (list == nullptr)
    {
        return;
    }
    // One handle starts a contiguous range when `single` is set; otherwise one per target.
    const UINT perTarget = single != FALSE ? std::min(count, 1U) : count;
    const UINT given = targets == nullptr ? 0 : perTarget;
    std::array<D3D12_CPU_DESCRIPTOR_HANDLE, D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT> desktop{};
    if (given > desktop.size())
    {
        return;
    }
    const std::span<const D3D12_CPU_DESCRIPTOR_HANDLE> titleTargets(targets, given);
    for (size_t index = 0; index < titleTargets.size(); ++index)
    {
        const auto handle = DesktopHandle(titleTargets.subspan(index).front(), "list::OMSetRenderTargets");
        if (!handle)
        {
            return;
        }
        desktop.at(index) = *handle;
    }
    std::optional<D3D12_CPU_DESCRIPTOR_HANDLE> desktopDepth;
    if (depth != nullptr)
    {
        desktopDepth = DesktopHandle(*depth, "list::OMSetRenderTargets");
        if (!desktopDepth)
        {
            return;
        }
    }
    list->OMSetRenderTargets(count, given == 0 ? nullptr : desktop.data(), single,
                             desktopDepth ? &*desktopDepth : nullptr);
    if (ListBindings* const bindings = BindingsOf(self))
    {
        NoteTargets(*list, bindings->Targets, given == 0 ? 0 : count, single != FALSE, desktop, desktopDepth);
    }
}

// list slot 52: ClearRenderTargetView (desktop 48). Observed as (RTV handle, color, 0, null).
[[gsl::suppress("f.6")]] void STDMETHODCALLTYPE ListClearRenderTargetView(const StandIn* self,
                                                                          D3D12_CPU_DESCRIPTOR_HANDLE target,
                                                                          const FLOAT* color, UINT count,
                                                                          const D3D12_RECT* rects) noexcept
{
    const auto desktop = DesktopHandle(target, "list::ClearRenderTargetView");
    if (auto* const list = InnerAs<ID3D12GraphicsCommandList>(self); list != nullptr && color != nullptr && desktop)
    {
        ClearInState(*list, *desktop, D3D12_RESOURCE_STATE_RENDER_TARGET,
                     [&]() noexcept { list->ClearRenderTargetView(*desktop, color, count, rects); });
    }
}

// list slots 21 and 22: RSSetViewports / RSSetScissorRects (desktop slots). Observed as (1, 1920x1080).
[[gsl::suppress("f.6")]] void STDMETHODCALLTYPE ListRSSetViewports(const StandIn* self, UINT count,
                                                                   const D3D12_VIEWPORT* viewports) noexcept
{
    if (auto* const list = InnerAs<ID3D12GraphicsCommandList>(self))
    {
        list->RSSetViewports(count, viewports);
    }
}

[[gsl::suppress("f.6")]] void STDMETHODCALLTYPE ListRSSetScissorRects(const StandIn* self, UINT count,
                                                                      const D3D12_RECT* rects) noexcept
{
    if (auto* const list = InnerAs<ID3D12GraphicsCommandList>(self))
    {
        list->RSSetScissorRects(count, rects);
    }
}

// list slot 23: OMSetBlendFactor (desktop slot). Observed with factors of 1.0.
[[gsl::suppress("f.6")]] void STDMETHODCALLTYPE ListOMSetBlendFactor(const StandIn* self, const FLOAT* factor) noexcept
{
    if (auto* const list = InnerAs<ID3D12GraphicsCommandList>(self))
    {
        list->OMSetBlendFactor(factor);
    }
}

// list slot 24: OMSetStencilRef (desktop slot). Observed as (0).
[[gsl::suppress("f.6")]] void STDMETHODCALLTYPE ListOMSetStencilRef(const StandIn* self, UINT reference) noexcept
{
    if (auto* const list = InnerAs<ID3D12GraphicsCommandList>(self))
    {
        list->OMSetStencilRef(reference);
    }
}

// list slot 47: IASetIndexBuffer (desktop 43). Observed with a null view; a view's address is translated, as
// IASetVertexBuffers' are.
[[gsl::suppress("f.6")]] void STDMETHODCALLTYPE ListIASetIndexBuffer(const StandIn* self,
                                                                     const D3D12_INDEX_BUFFER_VIEW* view) noexcept
{
    auto* const list = InnerAs<ID3D12GraphicsCommandList>(self);
    if (list == nullptr)
    {
        return;
    }
    if (view == nullptr)
    {
        list->IASetIndexBuffer(nullptr);
        return;
    }
    D3D12_INDEX_BUFFER_VIEW desktop = *view;
    desktop.BufferLocation = DesktopAddress(view->BufferLocation);
    if (desktop.BufferLocation == 0)
    {
        desktop.SizeInBytes = 0;
    }
    list->IASetIndexBuffer(&desktop);
}

// The pipeline topology type a desktop primitive topology draws with.
D3D12_PRIMITIVE_TOPOLOGY_TYPE TopologyType(D3D12_PRIMITIVE_TOPOLOGY topology) noexcept
{
    switch (topology)
    {
    case D3D_PRIMITIVE_TOPOLOGY_POINTLIST:
        return D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT;
    case D3D_PRIMITIVE_TOPOLOGY_LINELIST:
    case D3D_PRIMITIVE_TOPOLOGY_LINESTRIP:
    case D3D_PRIMITIVE_TOPOLOGY_LINELIST_ADJ:
    case D3D_PRIMITIVE_TOPOLOGY_LINESTRIP_ADJ:
        return D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE;
    case D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST:
    case D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP:
    case D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST_ADJ:
    case D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP_ADJ:
        return D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    default:
        return D3D12_PRIMITIVE_TOPOLOGY_TYPE_PATCH;
    }
}

// list slot 20: IASetPrimitiveTopology (desktop slot). Observed as (4, triangle list).
[[gsl::suppress("f.6")]] void STDMETHODCALLTYPE ListIASetPrimitiveTopology(const StandIn* self,
                                                                           D3D12_PRIMITIVE_TOPOLOGY topology) noexcept
{
    auto* const list = InnerAs<ID3D12GraphicsCommandList>(self);
    if (list == nullptr)
    {
        return;
    }
    // The desktop's: lists and strips (1-5), with adjacency (10-13), and patch lists (33-64). Titles also use
    // console-only ones (17 observed), which hang the desktop GPU even with nothing drawn.
    const auto value = static_cast<int>(topology);
    const bool desktop =
        (value >= D3D_PRIMITIVE_TOPOLOGY_POINTLIST && value <= D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP) ||
        (value >= D3D_PRIMITIVE_TOPOLOGY_LINELIST_ADJ && value <= D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP_ADJ) ||
        (value >= D3D_PRIMITIVE_TOPOLOGY_1_CONTROL_POINT_PATCHLIST &&
         value <= D3D_PRIMITIVE_TOPOLOGY_32_CONTROL_POINT_PATCHLIST);
    if (!desktop)
    {
        try
        {
            Record(std::format("list::IASetPrimitiveTopology {}", value), "console-only; a triangle list instead");
        }
        catch (...) // NOLINT(bugprone-empty-catch): recording is best effort.
        {
        }
        topology = D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
    }
    if (ListBindings* const bindings = BindingsOf(self))
    {
        bindings->Targets.Topology = TopologyType(topology);
    }
    list->IASetPrimitiveTopology(topology);
}

// list slot 12: DrawInstanced (desktop slot). Observed as (3, 1, 0, 0).
[[gsl::suppress("f.6")]] void STDMETHODCALLTYPE ListDrawInstanced(const StandIn* self, UINT vertices, UINT instances,
                                                                  UINT firstVertex, UINT firstInstance) noexcept
{
    if (SkipsWork(self, "list::DrawInstanced"))
    {
        return;
    }
    if (auto* const list = InnerAs<ID3D12GraphicsCommandList>(self);
        list != nullptr && ApplyNativePipeline(self, *list, "list::DrawInstanced") &&
        BindUserData(self, *list, false, "list::DrawInstanced"))
    {
        list->DrawInstanced(vertices, instances, firstVertex, firstInstance);
    }
}

// list slot 13: DrawIndexedInstanced (desktop slot), next to DrawInstanced.
[[gsl::suppress("f.6")]] void STDMETHODCALLTYPE ListDrawIndexedInstanced(const StandIn* self, UINT indices,
                                                                         UINT instances, UINT firstIndex,
                                                                         INT baseVertex, UINT firstInstance) noexcept
{
    if (SkipsWork(self, "list::DrawIndexedInstanced"))
    {
        return;
    }
    if (auto* const list = InnerAs<ID3D12GraphicsCommandList>(self);
        list != nullptr && ApplyNativePipeline(self, *list, "list::DrawIndexedInstanced") &&
        BindUserData(self, *list, false, "list::DrawIndexedInstanced"))
    {
        list->DrawIndexedInstanced(indices, instances, firstIndex, baseVertex, firstInstance);
    }
}

// heap slot 10: GetGPUDescriptorHandleForHeapStart. Like slot 9, observed returning the handle in the
// return register: our provisional return value came back as the title's descriptor-table handle.
[[gsl::suppress("f.6")]] uint64_t STDMETHODCALLTYPE HeapGetGpuStart(const StandIn* self) noexcept
{
    auto* const heap = InnerAs<ID3D12DescriptorHeap>(self);
    return heap == nullptr ? 0 : heap->GetGPUDescriptorHandleForHeapStart().ptr;
}

// device slot 13: CheckFeatureSupport (desktop slot). Observed as (feature, data, 0x40).
[[gsl::suppress("f.6")]] HRESULT STDMETHODCALLTYPE DeviceCheckFeatureSupport(const StandIn* self, D3D12_FEATURE feature,
                                                                             void* data, UINT size) noexcept
{
    auto* const device = InnerAs<ID3D12Device>(self);
    return device == nullptr ? E_NOTIMPL : device->CheckFeatureSupport(feature, data, size);
}

// queue slot 10: ExecuteCommandLists (desktop slot). Observed as (1, &list stand-in). A list that moved
// a display resource to a presentable state makes it the one the next present shows.
[[gsl::suppress("f.6")]] void STDMETHODCALLTYPE QueueExecuteCommandLists(StandIn* self, UINT count,
                                                                         void* const* lists) noexcept
{
    auto* const queue = InnerAs<ID3D12CommandQueue>(self);
    if (queue == nullptr || lists == nullptr || count == 0)
    {
        return;
    }
    try
    {
        std::vector<ID3D12CommandList*> desktop;
        desktop.reserve(count);
        for (void* const list : std::span(lists, count))
        {
            desktop.push_back(Unwrap<ID3D12CommandList>(list));
            if (IsStandIn(list) && static_cast<StandIn*>(list)->Shown)
            {
                self->Shown = static_cast<StandIn*>(list)->Shown;
            }
        }
        queue->ExecuteCommandLists(count, desktop.data());
        // Values the lists write to memory the GPU can't address, written now, in list order.
        for (const void* const list : std::span(lists, count))
        {
            const auto* const standIn = IsStandIn(list) ? static_cast<const StandIn*>(list) : nullptr;
            if (standIn == nullptr || !standIn->Commands)
            {
                continue;
            }
            for (const CpuWrite& write : standIn->Commands->CpuWrites)
            {
                std::memcpy(std::bit_cast<void*>(write.Address), &write.Value, write.Bytes);
            }
        }
    }
    catch (...) // NOLINT(bugprone-empty-catch): nothing is executed if the list can't be built.
    {
    }
}

// queue slot 35: the console's ExecuteCommandLists, (count, lists, frame token, flags). Frames are paced by
// OpenEra's own presentation, so it runs as a plain execution.
[[gsl::suppress("f.6")]] void STDMETHODCALLTYPE QueueExecuteCommandListsConsole(StandIn* self, UINT count,
                                                                                void* const* lists, uint64_t /*token*/,
                                                                                UINT /*flags*/) noexcept
{
    QueueExecuteCommandLists(self, count, lists);
}

// queue slot 16: Signal (desktop 14). Observed as (fence stand-in, value) after each frame.
[[gsl::suppress("f.6")]] HRESULT STDMETHODCALLTYPE QueueSignal(const StandIn* self, void* fence, UINT64 value) noexcept
{
    auto* const queue = InnerAs<ID3D12CommandQueue>(self);
    if (queue == nullptr)
    {
        return E_NOTIMPL;
    }
    auto* const desktop = Unwrap<ID3D12Fence>(fence);
    const HRESULT result = queue->Signal(desktop, value);
    if (SUCCEEDED(result) && desktop != nullptr && IsStandIn(fence))
    {
        auto* const standIn = static_cast<StandIn*>(fence);
        uint64_t last = standIn->LastSignaled.load();
        while (last < value && !standIn->LastSignaled.compare_exchange_weak(last, value))
        {
        }
        if (standIn->Mirror)
        {
            desktop->SetEventOnCompletion(value, standIn->Mirror->Event);
        }
    }
    return result;
}

// queue slot 34: the console's Signal, (fence, value, bottom-of-pipe and top-of-pipe sync settings). The settings
// tune when the console's GPU flushes its caches; the desktop signals after all earlier work.
[[gsl::suppress("f.6")]] HRESULT STDMETHODCALLTYPE QueueSignalConsole(const StandIn* self, void* fence, UINT64 value,
                                                                      const void* /*bottom*/,
                                                                      const void* /*top*/) noexcept
{
    return QueueSignal(self, fence, value);
}

// queue slot 32: the console's present, called once per frame between ExecuteCommandLists and Signal.
// Its arguments describe console display planes, which OpenEra doesn't use: it shows the display
// resource the frame made presentable, through its own swap chain on the title's window.
HRESULT STDMETHODCALLTYPE QueuePresent(StandIn* self, uint64_t first, uint64_t second, uint64_t third, uint64_t fourth,
                                       uint64_t fifth) noexcept;

// slot 6 of every object: ID3D12Object::SetName. Observed on root signatures and pipeline states with a
// UTF-16 name.
[[gsl::suppress("f.6")]] HRESULT STDMETHODCALLTYPE ObjectSetName(const StandIn* self, LPCWSTR name) noexcept
{
    ComPtr<ID3D12Object> object;
    if (self == nullptr || !self->Inner || FAILED(self->Inner.As(&object)))
    {
        return S_OK;
    }
    return object->SetName(name);
}

template <typename Function>
[[gsl::suppress("type.1")]] SlotFunction AsSlot(Function* function) noexcept
{
    // Through void(*)(), the type-erased function pointer every compiler accepts a cast from.
    return reinterpret_cast<SlotFunction>(Kernel::ToShimProc(function));
}

Vtable MakeVtable(Kind kind) noexcept
{
    Vtable table = MakeRecordingVtable(std::make_index_sequence<kRecordedSlots>{});
    table.at(6) = AsSlot(&ObjectSetName);
    if (kind == Kind::Device)
    {
        table.at(8) = AsSlot(&DeviceCreateCommandQueue);
        table.at(48) = AsSlot(&DeviceCreateCommandQueueX);
        table.at(26) = AsSlot(&DeviceGetCustomHeapProperties);
        table.at(9) = AsSlot(&DeviceCreateCommandAllocator);
        table.at(10) = AsSlot(&DeviceCreateGraphicsPipelineState);
        table.at(14) = AsSlot(&DeviceCreateDescriptorHeap);
        table.at(15) = AsSlot(&DeviceGetDescriptorHandleIncrementSize);
        table.at(16) = AsSlot(&DeviceCreateRootSignature);
        table.at(18) = AsSlot(&DeviceCreateShaderResourceView);
        table.at(20) = AsSlot(&DeviceCreateRenderTargetView);
        table.at(27) = AsSlot(&DeviceCreateCommittedResource);
        // Console-only display set-up, called while the title creates its back buffers, both with the
        // same block (back-buffer format first). OpenEra presents for the title instead (#121).
        table.at(78) = &Ignore<78>;
        table.at(79) = &Ignore<79>;
        // Console-only, called once right before the first frame with (0, 0xFFFFFFFF, ...).
        table.at(80) = &Ignore<80>;
        table.at(13) = AsSlot(&DeviceCheckFeatureSupport);
        table.at(36) = AsSlot(&DeviceCreateFence);
        table.at(39) = AsSlot(&DeviceCreateQueryHeap);
        table.at(44) = AsSlot(&DeviceCreatePlacedResourceX);
        table.at(133) = AsSlot(&DeviceCreateResourceAtAddress);
        table.at(127) = AsSlot(&DeviceCreateCommittedResource3);
        table.at(70) = AsSlot(&DeviceCreateShaderResourceViewAtAddress);
        table.at(22) = AsSlot(&DeviceCreateSampler);
        table.at(23) = AsSlot(&DeviceCopyDescriptors);
        table.at(24) = AsSlot(&DeviceCopyDescriptorsSimple);
        table.at(61) = AsSlot(&DeviceCreateSamplerConsole);
        table.at(74) = AsSlot(&DeviceRegisterPagePool);
        table.at(75) = AsSlot(&DeviceUnregisterPagePool);
        table.at(108) = AsSlot(&DeviceGetResourceAllocationInfo2);
        table.at(57) = AsSlot(&DeviceCreateNativeGraphicsPipeline);
        table.at(67) = AsSlot(&DeviceCreateNativeComputePipeline);
        table.at(62) = AsSlot(&DeviceCreateComputePipelineStateConsole);
        table.at(7) = AsSlot(&DeviceGetNodeCount);
        table.at(21) = AsSlot(&DeviceCreateDepthStencilView);
        table.at(28) = AsSlot(&DeviceCreateHeap);
        table.at(29) = AsSlot(&DeviceCreatePlacedResource);
        table.at(38) = AsSlot(&DeviceGetCopyableFootprints);
        table.at(19) = AsSlot(&DeviceCreateUnorderedAccessView);
        table.at(86) = AsSlot(&DeviceCreatePipelineState);
        table.at(25) = AsSlot(&DeviceGetResourceAllocationInfo);
        table.at(41) = AsSlot(&DeviceCreateCommandSignature);
        table.at(73) = AsSlot(&DeviceCreateCommandListConsole);
    }
    else if (kind == Kind::List)
    {
        table.at(9) = AsSlot(&ListClose);
        table.at(10) = AsSlot(&ListReset);
        table.at(12) = AsSlot(&ListDrawInstanced);
        table.at(20) = AsSlot(&ListIASetPrimitiveTopology);
        table.at(23) = AsSlot(&ListOMSetBlendFactor);
        table.at(24) = AsSlot(&ListOMSetStencilRef);
        table.at(47) = AsSlot(&ListIASetIndexBuffer);
        table.at(21) = AsSlot(&ListRSSetViewports);
        table.at(22) = AsSlot(&ListRSSetScissorRects);
        table.at(26) = AsSlot(&ListResourceBarrier);
        table.at(32) = AsSlot(&ListSetDescriptorHeaps);
        table.at(34) = AsSlot(&ListSetGraphicsRootSignature);
        table.at(36) = AsSlot(&ListSetGraphicsRootDescriptorTable);
        table.at(50) = AsSlot(&ListOMSetRenderTargets);
        table.at(52) = AsSlot(&ListClearRenderTargetView);
        table.at(85) = AsSlot(&ListCopyTextureRegion);
        table.at(40) = AsSlot(&ListSetGraphicsRoot32BitConstants);
        table.at(48) = AsSlot(&ListIASetVertexBuffers);
        table.at(51) = AsSlot(&ListClearDepthStencilView);
        table.at(27) = AsSlot(&ListExecuteBundle);
        table.at(86) = AsSlot(&ListCopyResource);
        table.at(35) = AsSlot(&ListSetComputeRootDescriptorTable);
        table.at(129) = AsSlot(&ListDispatchMesh);
        table.at(131) = AsSlot(&ListPipelineSync);
        table.at(132) = AsSlot(&ListPipelineSync);
        table.at(71) = AsSlot(&ListWrite32BottomOfPipe);
        table.at(80) = AsSlot(&ListDispatchConsole);
        table.at(101) = AsSlot(&ListDriverHint);
        table.at(146) = AsSlot(&ListBarrierGroups);
        // Waits on a 32- or 64-bit value in memory: the desktop GPU can't wait on memory, and each list's work
        // runs after what was submitted before it. Pixel shader depth order and shading rate hints.
        table.at(73) = &Ignore<73>;
        table.at(74) = &Ignore<74>;
        table.at(75) = &Ignore<75>;
        table.at(126) = &Ignore<126>;
        table.at(139) = AsSlot(&ListResetConsole);
        table.at(61) = AsSlot(&ListExecuteIndirect);
        table.at(62) = AsSlot(&ListCopyMemory);
        table.at(63) = AsSlot(&ListFillMemory);
        table.at(72) = AsSlot(&ListWrite64BottomOfPipe);
        table.at(14) = AsSlot(&ListDispatch);
        table.at(15) = AsSlot(&ListCopyBufferRegion);
        table.at(25) = AsSlot(&ListSetPipelineState);
        table.at(29) = AsSlot(&ListEndQuery);
        table.at(30) = AsSlot(&ListResolveQueryData);
        table.at(33) = AsSlot(&ListSetComputeRootSignature);
        table.at(39) = AsSlot(&ListSetComputeRoot32BitConstants);
        table.at(45) = AsSlot(&ListSetComputeRootUnorderedAccessView);
        table.at(13) = AsSlot(&ListDrawIndexedInstanced);
        table.at(37) = AsSlot(&ListSetComputeRoot32BitConstant);
        table.at(38) = AsSlot(&ListSetGraphicsRoot32BitConstant);
        table.at(41) = AsSlot(&ListSetRootView<&ID3D12GraphicsCommandList::SetComputeRootConstantBufferView, true>);
        table.at(42) = AsSlot(&ListSetRootView<&ID3D12GraphicsCommandList::SetGraphicsRootConstantBufferView, false>);
        table.at(43) = AsSlot(&ListSetRootView<&ID3D12GraphicsCommandList::SetComputeRootShaderResourceView, true>);
        table.at(44) = AsSlot(&ListSetRootView<&ID3D12GraphicsCommandList::SetGraphicsRootShaderResourceView, false>);
        table.at(46) = AsSlot(&ListSetRootView<&ID3D12GraphicsCommandList::SetGraphicsRootUnorderedAccessView, false>);
    }
    else if (kind == Kind::Queue)
    {
        table.at(10) = AsSlot(&QueueExecuteCommandLists);
        table.at(35) = AsSlot(&QueueExecuteCommandListsConsole);
        table.at(34) = AsSlot(&QueueSignalConsole);
        // Profiler markers and events.
        table.at(13) = &Ignore<13>;
        table.at(14) = &Ignore<14>;
        table.at(15) = &Ignore<15>;
        table.at(16) = AsSlot(&QueueSignal);
        table.at(18) = AsSlot(&QueueGetTimestampFrequency);
        table.at(17) = AsSlot(&QueueWait);
        table.at(19) = AsSlot(&QueueGetClockCalibration);
        table.at(32) = &QueuePresent;
    }
    else if (kind == Kind::Fence)
    {
        table.at(8) = AsSlot(&FenceGetCompletedValue);
        table.at(9) = AsSlot(&FenceSetEventOnCompletion);
        table.at(10) = AsSlot(&FenceSignal);
        table.at(12) = AsSlot(&FenceGetGpuAddress);
    }
    else if (kind == Kind::Allocator)
    {
        table.at(8) = AsSlot(&AllocatorReset);
        // A console-only allocation callback (function, context): the desktop allocates its own command memory.
        table.at(9) = &Ignore<9>;
    }
    else if (kind == Kind::Heap)
    {
        table.at(9) = AsSlot(&HeapGetCpuStart);
        table.at(10) = AsSlot(&HeapGetGpuStart);
    }
    else if (kind == Kind::Resource)
    {
        table.at(8) = AsSlot(&ResourceMap);
        table.at(9) = AsSlot(&ResourceUnmap);
        table.at(11) = AsSlot(&ResourceGetGpuVirtualAddress);
        table.at(10) = AsSlot(&ResourceGetDesc);
    }
    return table;
}

bool IsStandIn(const void* object) noexcept
{
    if (object == nullptr)
    {
        return false;
    }
    // Only objects whose first word is one of our vtables: compare the address, never dereference unknown memory twice.
    MEMORY_BASIC_INFORMATION info{};
    if (VirtualQuery(object, &info, sizeof(info)) == 0 || info.State != MEM_COMMIT ||
        (info.Protect & (PAGE_NOACCESS | PAGE_GUARD)) != 0)
    {
        return false;
    }
    const auto* const vtable = *static_cast<const SlotFunction* const*>(object);
    return std::ranges::any_of(kAllKinds, [vtable](Kind kind) noexcept { return vtable == VtableFor(kind); });
}

std::string Describe(uint64_t value)
{
    const auto* const object = std::bit_cast<const void*>(value);
    if (!IsStandIn(object))
    {
        return Kernel::DescribeArgument(value);
    }
    return std::format("{:#x} ({} stand-in)", value, NameOf(static_cast<const StandIn*>(object)->Type));
}

const SlotFunction* VtableFor(Kind kind) noexcept
{
    static const auto kTables = []
    {
        std::array<Vtable, kAllKinds.size()> tables{};
        for (size_t index = 0; index < kAllKinds.size(); ++index)
        {
            tables.at(index) = MakeVtable(kAllKinds.at(index));
        }
        return tables;
    }();
    return kTables.at(static_cast<size_t>(kind)).data();
}

// OpenEra's own presentation for a console queue: a flip swap chain on the title's window, and a
// copy of the frame's display resource into it.
struct HandleCloser
{
    void operator()(HANDLE handle) const noexcept
    {
        if (handle != nullptr)
        {
            CloseHandle(handle);
        }
    }
};
using Handle = std::unique_ptr<void, HandleCloser>;

struct Presentation
{
    HWND Window = nullptr;
    ComPtr<IDXGISwapChain3> SwapChain;
    ComPtr<ID3D12CommandAllocator> Allocator;
    ComPtr<ID3D12GraphicsCommandList> List;
    ComPtr<ID3D12Fence> Fence;
    UINT64 FenceValue = 0;
    Handle Done;
};

std::atomic<uint64_t>& Presented() noexcept
{
    static std::atomic<uint64_t> presented{0};
    return presented;
}

// Console present times, for the performance overlay.
struct FrameClock
{
    std::mutex Lock;
    std::optional<std::chrono::steady_clock::time_point> Last;
    std::vector<double> Times;
    std::atomic<uint64_t> Presents{0};
};

FrameClock& Frames() noexcept
{
    static FrameClock clock;
    return clock;
}

void NoteConsolePresent() noexcept
{
    auto& clock = Frames();
    clock.Presents.fetch_add(1);
    const auto now = std::chrono::steady_clock::now();
    try
    {
        const std::scoped_lock lock(clock.Lock);
        if (clock.Last)
        {
            if (clock.Times.size() >= kKeptFrameTimes)
            {
                clock.Times.erase(clock.Times.begin());
            }
            clock.Times.push_back(std::chrono::duration<double, std::milli>(now - *clock.Last).count());
        }
        clock.Last = now;
    }
    catch (...) // NOLINT(bugprone-empty-catch): timing is best effort.
    {
    }
}

// The title's main window: a visible top-level window of this process that isn't one of OpenEra's own (its log
// window and splash).
HWND TitleWindow() noexcept
{
    // NOLINTNEXTLINE(misc-const-correctness): written through the callback context.
    struct Search
    {
        HWND Found = nullptr;
    } search;
    EnumWindows(
        [](HWND window, LPARAM context) noexcept -> BOOL
        {
            DWORD process = 0;
            GetWindowThreadProcessId(window, &process);
            std::array<wchar_t, 64> className{};
            GetClassNameW(window, className.data(), 64);
            if (process == GetCurrentProcessId() && IsWindowVisible(window) != FALSE &&
                !std::wstring_view(className.data()).starts_with(L"OpenEra"))
            {
                std::bit_cast<Search*>(context)->Found = window;
                return FALSE;
            }
            return TRUE;
        },
        std::bit_cast<LPARAM>(&search));
    return search.Found;
}

// Creates the swap chain and copy objects for the queue, sized like the shown resource.
[[gsl::suppress("type.1")]] std::shared_ptr<Presentation> CreatePresentation(ID3D12CommandQueue& queue,
                                                                             ID3D12Resource& shown)
{
    auto present = std::make_shared<Presentation>();
    present->Window = TitleWindow();
    if (present->Window == nullptr)
    {
        Record("queue::present", "no title window to present to");
        return nullptr;
    }
    ComPtr<ID3D12Device> device;
    ComPtr<IDXGIFactory2> factory;
    if (FAILED(queue.GetDevice(IID_PPV_ARGS(&device))) || FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))))
    {
        return nullptr;
    }
    const D3D12_RESOURCE_DESC desc = shown.GetDesc();
    DXGI_SWAP_CHAIN_DESC1 chain{};
    chain.Width = static_cast<UINT>(desc.Width);
    chain.Height = desc.Height;
    chain.Format = desc.Format;
    chain.SampleDesc.Count = 1;
    chain.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    chain.BufferCount = 2;
    chain.Scaling = DXGI_SCALING_STRETCH;
    chain.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    ComPtr<IDXGISwapChain1> created;
    const HRESULT result = factory->CreateSwapChainForHwnd(&queue, present->Window, &chain, nullptr, nullptr, &created);
    if (FAILED(result))
    {
        Record(std::format("queue::present CreateSwapChainForHwnd {:#x}", std::bit_cast<uint32_t>(result)),
               "swap chain refused");
        return nullptr;
    }
    std::ignore = factory->MakeWindowAssociation(present->Window, DXGI_MWA_NO_ALT_ENTER);
    if (FAILED(created.As(&present->SwapChain)) ||
        FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&present->Allocator))) ||
        FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, present->Allocator.Get(), nullptr,
                                         IID_PPV_ARGS(&present->List))) ||
        FAILED(present->List->Close()) ||
        FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&present->Fence))))
    {
        return nullptr;
    }
    present->Done.reset(CreateEventW(nullptr, FALSE, FALSE, nullptr));
    std::array<char, 64> className{};
    GetClassNameA(present->Window, className.data(), 64);
    Record("queue::present", std::format("presenting {}x{} through a desktop swap chain on window class {}",
                                         chain.Width, chain.Height, std::string_view(className.data())));
    return present;
}

D3D12_RESOURCE_BARRIER Transition(ID3D12Resource* resource, D3D12_RESOURCE_STATES before,
                                  D3D12_RESOURCE_STATES after) noexcept
{
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = resource;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barrier.Transition.StateBefore = before;
    barrier.Transition.StateAfter = after;
    return barrier;
}

// Copies the shown resource into the swap chain's current buffer and presents it, then waits for the copy.
HRESULT ShowFrame(ID3D12CommandQueue& queue, Presentation& present, ID3D12Resource& shown)
{
    // The allocator can only be reused once the GPU is done with the last copy. While the title keeps the
    // GPU busy for longer than that, the frame isn't shown.
    if (present.Fence->GetCompletedValue() < present.FenceValue &&
        (FAILED(present.Fence->SetEventOnCompletion(present.FenceValue, present.Done.get())) ||
         WaitForSingleObject(present.Done.get(), 1'000) != WAIT_OBJECT_0))
    {
        return S_FALSE;
    }
    ComPtr<ID3D12Resource> target;
    HRESULT result =
        present.SwapChain->GetBuffer(present.SwapChain->GetCurrentBackBufferIndex(), IID_PPV_ARGS(&target));
    if (SUCCEEDED(result))
    {
        result = present.Allocator->Reset();
    }
    if (SUCCEEDED(result))
    {
        result = present.List->Reset(present.Allocator.Get(), nullptr);
    }
    if (FAILED(result))
    {
        return result;
    }
    const std::array before = {Transition(&shown, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE),
                               Transition(target.Get(), D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_DEST)};
    present.List->ResourceBarrier(UINT{2}, before.data());
    present.List->CopyResource(target.Get(), &shown);
    const std::array after = {Transition(&shown, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON),
                              Transition(target.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PRESENT)};
    present.List->ResourceBarrier(UINT{2}, after.data());
    result = present.List->Close();
    if (FAILED(result))
    {
        return result;
    }
    std::array<ID3D12CommandList*, 1> lists = {present.List.Get()};
    queue.ExecuteCommandLists(1, lists.data());
    result = present.SwapChain->Present(1, 0);
    if (SUCCEEDED(result))
    {
        Presented().fetch_add(1);
    }
    // The copy reads the title's buffer, so it finishes before the title draws into it again.
    ++present.FenceValue;
    if (SUCCEEDED(queue.Signal(present.Fence.Get(), present.FenceValue)) &&
        present.Fence->GetCompletedValue() < present.FenceValue &&
        SUCCEEDED(present.Fence->SetEventOnCompletion(present.FenceValue, present.Done.get())))
    {
        WaitForSingleObject(present.Done.get(), 1'000);
    }
    return result;
}

HRESULT STDMETHODCALLTYPE QueuePresent(StandIn* self, uint64_t first, uint64_t second, uint64_t third, uint64_t fourth,
                                       uint64_t fifth) noexcept
{
    auto* const queue = InnerAs<ID3D12CommandQueue>(self);
    if (queue == nullptr)
    {
        return E_NOTIMPL;
    }
    return ToHresult(Kernel::GuardHResult(
        "queue::present",
        [&]() -> Kernel::HResult
        {
            NoteConsolePresent();
            Record("queue::slot032 present",
                   std::format("console present; arguments {}, {}, {}, {}, {}", Describe(first), Describe(second),
                               Describe(third), Describe(fourth), Describe(fifth)));
            if (!self->Shown)
            {
                Record("queue::present", "nothing to show: no display resource was made presentable");
                return Kernel::kHResultOk;
            }
            if (!self->Present)
            {
                self->Present = CreatePresentation(*queue, *self->Shown.Get());
                if (!self->Present)
                {
                    return Kernel::kHResultOk;
                }
            }
            const HRESULT result = ShowFrame(*queue, *self->Present, *self->Shown.Get());
            if (FAILED(result))
            {
                Record(std::format("queue::present {:#x}", std::bit_cast<uint32_t>(result)), "presenting failed");
            }
            return Kernel::kHResultOk;
        }));
}

// A desktop device on the preferred GPU, or null if there's none.
ComPtr<ID3D12Device> CreateDesktopDevice() noexcept
{
    ComPtr<IDXGIFactory1> factory;
    ComPtr<IDXGIAdapter1> adapter;
    if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))))
    {
        try
        {
            adapter = PreferredAdapter(*factory.Get());
        }
        catch (...) // NOLINT(bugprone-empty-catch): fall back to the default adapter.
        {
        }
    }
    EnableDiagnostics();
    ComPtr<ID3D12Device> device;
    if (FAILED(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&device))))
    {
        return nullptr;
    }
    WatchMessages(*device.Get());
    return device;
}

HRESULT WINAPI D3D12XboxCreateDeviceShim(IUnknown* /*adapter*/, const void* /*parameters*/, REFIID riid,
                                         void** device) noexcept
{
    return ToHresult(Kernel::GuardHResult("D3D12XboxCreateDevice",
                                          [&]() -> Kernel::HResult
                                          {
                                              if (device == nullptr)
                                              {
                                                  return FromHresult(E_POINTER);
                                              }
                                              *device = nullptr;
                                              // The device unified memory is on, so resources can be placed in it.
                                              auto desktop = UnifiedMemory::Instance().Device();
                                              Record(std::format("D3D12XboxCreateDevice {}", FormatGuid(riid)),
                                                     desktop ? "stand-in over a desktop device"
                                                             : "stand-in without a desktop device");
                                              *device = Wrap(Kind::Device, std::move(desktop));
                                              return Kernel::kHResultOk;
                                          }));
}

// Observed as the first call a title makes: one pointer to a 32-byte description it zeroes, with a
// 32-bit count at offset 4, and only the sign of the result checked. Unified memory already manages the
// address space, so the description is accepted and recorded. Formatting the note may throw; it's caught.
[[gsl::suppress("f.6")]] HRESULT WINAPI D3D12ConfigureVirtualMemoryXShim(const void* description) noexcept
{
    if (description == nullptr)
    {
        return E_POINTER;
    }
    std::array<uint32_t, 8> fields{};
    std::memcpy(fields.data(), description, sizeof(fields));
    try
    {
        RecordArguments("D3D12ConfigureVirtualMemoryX", std::format("accepted; {:#x} at offset 4", fields.at(1)));
    }
    catch (...) // NOLINT(bugprone-empty-catch): recording is best effort.
    {
    }
    return S_OK;
}

// A root signature description's flags, whichever version it is.
D3D12_ROOT_SIGNATURE_FLAGS& RootSignatureFlags(D3D12_VERSIONED_ROOT_SIGNATURE_DESC& desc) noexcept
{
    switch (desc.Version)
    {
    case D3D_ROOT_SIGNATURE_VERSION_1_0:
        return desc.Desc_1_0.Flags;
    case D3D_ROOT_SIGNATURE_VERSION_1_1:
        return desc.Desc_1_1.Flags;
    default:
        return desc.Desc_1_2.Flags;
    }
}

// The desktop export of the same name, which the console one shares. Console-only flags are dropped. Formatting
// the notes may throw; it's caught.
[[gsl::suppress("f.6")]] HRESULT WINAPI D3D12SerializeVersionedRootSignatureShim(
    const D3D12_VERSIONED_ROOT_SIGNATURE_DESC* desc, ID3DBlob** blob, ID3DBlob** error) noexcept
{
    if (desc == nullptr)
    {
        return D3D12SerializeVersionedRootSignature(desc, blob, error);
    }
    D3D12_VERSIONED_ROOT_SIGNATURE_DESC desktop = *desc;
    D3D12_ROOT_SIGNATURE_FLAGS& flags = RootSignatureFlags(desktop);
    const uint32_t console = static_cast<uint32_t>(flags) & kConsoleRootSignatureFlags;
    flags &= static_cast<D3D12_ROOT_SIGNATURE_FLAGS>(~kConsoleRootSignatureFlags);
    ComPtr<ID3DBlob> message;
    const HRESULT result = D3D12SerializeVersionedRootSignature(&desktop, blob, message.GetAddressOf());
    try
    {
        if (console != 0)
        {
            RecordArguments(std::format("D3D12SerializeVersionedRootSignature flags {:#x}", console),
                            "console-only; dropped");
        }
        if (FAILED(result))
        {
            std::string reason;
            if (message && message->GetBufferSize() != 0)
            {
                reason.assign(static_cast<const char*>(message->GetBufferPointer()), message->GetBufferSize() - 1);
            }
            RecordArguments("D3D12SerializeVersionedRootSignature",
                            std::format("{:#x} from the desktop: {}", std::bit_cast<uint32_t>(result), reason));
        }
    }
    catch (...) // NOLINT(bugprone-empty-catch): recording is best effort.
    {
    }
    if (error != nullptr)
    {
        *error = message.Detach();
    }
    return result;
}
// The desktop exports of the same names, which the console ones share: D3D12CreateRootSignatureDeserializer and
// D3D12CreateVersionedRootSignatureDeserializer. The desktop reads console-only flags back as they are.
template <auto Create>
[[gsl::suppress("f.6")]] HRESULT WINAPI CreateDeserializerShim(LPCVOID blob, SIZE_T size, REFIID riid,
                                                               void** deserializer) noexcept
{
    constexpr std::string_view kName = Create == &D3D12CreateRootSignatureDeserializer
                                           ? "D3D12CreateRootSignatureDeserializer"
                                           : "D3D12CreateVersionedRootSignatureDeserializer";
    const HRESULT result = Create(blob, size, riid, deserializer);
    if (FAILED(result))
    {
        try
        {
            Record(kName, std::format("{:#x} from the desktop", std::bit_cast<uint32_t>(result)));
        }
        catch (...) // NOLINT(bugprone-empty-catch): recording is best effort.
        {
        }
    }
    return result;
}
} // namespace

uint64_t PresentedFrames() noexcept
{
    return Presented().load();
}

uint64_t ConsolePresents() noexcept
{
    return Frames().Presents.load();
}

std::vector<double> TakeFrameTimes()
{
    auto& clock = Frames();
    const std::scoped_lock lock(clock.Lock);
    return std::exchange(clock.Times, {});
}

bool AddConsoleDeviceExports(Kernel::ShimModule& module, Kernel::StubRegistry* stubs)
{
    Stubs().store(stubs);
    UnifiedMemory::Instance().SetDeviceFactory(&CreateDesktopDevice);
    SetUnsupportedInstructionHandler([](std::string_view mnemonic) noexcept
                                     { Record("shader instruction", mnemonic); });
    return module.Export("D3D12XboxCreateDevice", Kernel::ToShimProc(&D3D12XboxCreateDeviceShim)) &&
           module.Export("D3D12ConfigureVirtualMemoryX", Kernel::ToShimProc(&D3D12ConfigureVirtualMemoryXShim)) &&
           module.Export("D3D12SerializeVersionedRootSignature",
                         Kernel::ToShimProc(&D3D12SerializeVersionedRootSignatureShim)) &&
           module.Export("D3D12CreateRootSignatureDeserializer",
                         Kernel::ToShimProc(&CreateDeserializerShim<&D3D12CreateRootSignatureDeserializer>)) &&
           module.Export("D3D12CreateVersionedRootSignatureDeserializer",
                         Kernel::ToShimProc(&CreateDeserializerShim<&D3D12CreateVersionedRootSignatureDeserializer>));
}
} // namespace OpenEra::Graphics
