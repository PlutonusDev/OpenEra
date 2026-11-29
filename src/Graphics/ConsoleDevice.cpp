#include "ConsoleDevice.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstdint>
#include <format>
#include <memory>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include <Windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include "Graphics/DxgiFactory.h"
#include "Graphics/UnifiedMemory.h"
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
};

constexpr std::array kAllKinds = {Kind::Device,        Kind::Queue,    Kind::Allocator, Kind::List,
                                  Kind::Fence,         Kind::Heap,     Kind::Resource,  Kind::RootSignature,
                                  Kind::PipelineState, Kind::QueryHeap};
constexpr std::array<std::string_view, kAllKinds.size()> kKindNames = {
    "device", "queue",    "allocator",      "list",           "fence",
    "heap",   "resource", "root-signature", "pipeline-state", "query-heap"};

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
    // buffer, where it starts in it.
    std::atomic<uint64_t> TitleAddress{0};
    uint64_t Offset = 0;
    // TitleAddress is an exposed range (UnifiedMemory::Expose) this stand-in owns.
    std::atomic<bool> ExposedAddress{false};

    StandIn() = default;
    StandIn(const StandIn&) = delete;
    StandIn& operator=(const StandIn&) = delete;
    StandIn(StandIn&&) = delete;
    StandIn& operator=(StandIn&&) = delete;
    ~StandIn()
    {
        if (ExposedAddress)
        {
            UnifiedMemory::Instance().Unexpose(TitleAddress);
        }
    }
};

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

template <typename Interface>
Interface* InnerAs(const StandIn* self) noexcept
{
    return self == nullptr ? nullptr : static_cast<Interface*>(self->Inner.Get());
}

HRESULT QueryInterface(StandIn* self, uint64_t riid, uint64_t object)
{
    auto* const out = std::bit_cast<void**>(object);
    const auto* const id = std::bit_cast<const GUID*>(riid);
    if (out == nullptr || id == nullptr)
    {
        return E_POINTER;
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
                   std::format("recording stand-in; arguments {}, {}, {}, {}, {}", Describe(first), Describe(second),
                               Describe(third), Describe(fourth), Describe(fifth)));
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
    return ToHresult(Kernel::GuardHResult(method,
                                          [&]() -> Kernel::HResult
                                          {
                                              if (out == nullptr)
                                              {
                                                  return FromHresult(E_POINTER);
                                              }
                                              *out = nullptr;
                                              if (riid != __uuidof(Desktop))
                                              {
                                                  Record(std::format("{} {}", method, FormatGuid(riid)),
                                                         "asked for a console-only interface ID");
                                              }
                                              ComPtr<Desktop> desktop;
                                              const HRESULT result = create(desktop);
                                              if (FAILED(result))
                                              {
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
// exposed for desktop resources by resource::GetGPUVirtualAddress, so any other is recorded and passed on.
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
    Record("list GPU address", "outside GPU-visible memory; passed on unchanged");
    return address;
}

// device slot 73: the console's CreateCommandList. Observed at the known call (after the
// allocators) as (structure, allocator stand-in, null initial state, the desktop
// ID3D12GraphicsCommandList IID, out pointer), with the structure's first 16 bytes all zero
// for a direct list on node 0. Only that observed case is forwarded; any other structure is
// recorded with its bytes until its layout has been observed too.
HRESULT STDMETHODCALLTYPE DeviceCreateCommandListConsole(const StandIn* self, const std::array<uint64_t, 2>* parameters,
                                                         void* allocator, void* initialState, REFIID riid,
                                                         void** list) noexcept
{
    auto* const device = InnerAs<ID3D12Device>(self);
    if (device == nullptr || parameters == nullptr)
    {
        Record("device::slot073", "no desktop device, or no parameters");
        return E_NOTIMPL;
    }
    if (parameters->at(0) != 0 || parameters->at(1) != 0)
    {
        try
        {
            Record(std::format("device::slot073 parameters {:016x}{:016x}", parameters->at(0), parameters->at(1)),
                   "command list parameters not observed yet");
        }
        catch (...) // NOLINT(bugprone-empty-catch): recording is best effort.
        {
        }
        return E_NOTIMPL;
    }
    return CreateChild<ID3D12GraphicsCommandList>(
        Kind::List, riid, list, "device::CreateCommandList",
        [&](ComPtr<ID3D12GraphicsCommandList>& created) noexcept
        {
            return device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT,
                                             Unwrap<ID3D12CommandAllocator>(allocator),
                                             Unwrap<ID3D12PipelineState>(initialState), IID_PPV_ARGS(&created));
        });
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

// device slot 14: CreateDescriptorHeap. Observed at the known call as (description, the desktop
// ID3D12DescriptorHeap IID, out pointer), the description reading Type 2 (RTV), 2 descriptors,
// no flags: the desktop slot, with the desktop D3D12_DESCRIPTOR_HEAP_DESC layout.
HRESULT STDMETHODCALLTYPE DeviceCreateDescriptorHeap(const StandIn* self, const D3D12_DESCRIPTOR_HEAP_DESC* desc,
                                                     REFIID riid, void** heap) noexcept
{
    auto* const device = InnerAs<ID3D12Device>(self);
    if (device == nullptr)
    {
        Record("device::slot014", "no desktop device");
        return E_NOTIMPL;
    }
    return CreateChild<ID3D12DescriptorHeap>(Kind::Heap, riid, heap, "device::CreateDescriptorHeap",
                                             [&](ComPtr<ID3D12DescriptorHeap>& created) noexcept
                                             { return device->CreateDescriptorHeap(desc, IID_PPV_ARGS(&created)); });
}

// device slot 15: GetDescriptorHandleIncrementSize. Observed at the known call with argument 2
// (D3D12_DESCRIPTOR_HEAP_TYPE_RTV), the same as the desktop slot. Returns a UINT, not an HRESULT.
[[gsl::suppress("f.6")]] UINT STDMETHODCALLTYPE
DeviceGetDescriptorHandleIncrementSize(const StandIn* self, D3D12_DESCRIPTOR_HEAP_TYPE type) noexcept
{
    auto* const device = InnerAs<ID3D12Device>(self);
    return device == nullptr ? 0 : device->GetDescriptorHandleIncrementSize(type);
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
    const HRESULT created = CreateChild<ID3D12Resource>(
        Kind::Resource, riid, resource, "device::CreateCommittedResource",
        [&](ComPtr<ID3D12Resource>& created) noexcept
        {
            HRESULT result =
                device->CreateCommittedResource(heap, flags, desc, desktopState, clear, IID_PPV_ARGS(&created));
            if (FAILED(result) && (flags & D3D12_HEAP_FLAG_ALLOW_DISPLAY) != 0)
            {
                Record("device::CreateCommittedResource ALLOW_DISPLAY", "refused by the desktop; dropped");
                result = device->CreateCommittedResource(heap, flags & ~D3D12_HEAP_FLAG_ALLOW_DISPLAY, desc,
                                                         desktopState, clear, IID_PPV_ARGS(&created));
            }
            return result;
        });
    if (SUCCEEDED(created) && resource != nullptr && *resource != nullptr)
    {
        static_cast<StandIn*>(*resource)->Display = (flags & D3D12_HEAP_FLAG_ALLOW_DISPLAY) != 0;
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
            const HRESULT result =
                UnifiedMemory::Instance().CreatePlacedResource(address, *desc, state, clear, placed, offset);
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
        if (desc->Dimension != D3D12_RESOURCE_DIMENSION_BUFFER)
        {
            Record("device::CreatePlacedResourceX texture", "GPU-only; the CPU's writes to its memory aren't seen");
        }
        else if (offset != 0)
        {
            Record("device::CreatePlacedResourceX unaligned buffer", "a view into its allocation's backing buffer");
        }
    }
    return created;
}

// heap slot 9: GetCPUDescriptorHandleForHeapStart. Observed returning the handle in the return
// register: a provisional 0x12340000 came back as the handles the title passed to the next
// view-creation calls (0x12340000, then 0x12340020). The desktop C++ method returns it through
// a hidden pointer instead, so this adapts the convention.
[[gsl::suppress("f.6")]] uint64_t STDMETHODCALLTYPE HeapGetCpuStart(const StandIn* self) noexcept
{
    auto* const heap = InnerAs<ID3D12DescriptorHeap>(self);
    return heap == nullptr ? 0 : heap->GetCPUDescriptorHandleForHeapStart().ptr;
}

// device slot 20: CreateRenderTargetView. Observed as (back buffer stand-in, null, handle), twice,
// with handles one RTV increment apart: the desktop slot.
[[gsl::suppress("f.6")]] void STDMETHODCALLTYPE
DeviceCreateRenderTargetView(const StandIn* self, void* resource, const D3D12_RENDER_TARGET_VIEW_DESC* desc,
                             D3D12_CPU_DESCRIPTOR_HANDLE handle) noexcept
{
    if (auto* const device = InnerAs<ID3D12Device>(self))
    {
        device->CreateRenderTargetView(Unwrap<ID3D12Resource>(resource), desc, handle);
    }
}

// device slot 18: CreateShaderResourceView. Observed as (texture stand-in, null, handle): the desktop slot.
[[gsl::suppress("f.6")]] void STDMETHODCALLTYPE
DeviceCreateShaderResourceView(const StandIn* self, void* resource, const D3D12_SHADER_RESOURCE_VIEW_DESC* desc,
                               D3D12_CPU_DESCRIPTOR_HANDLE handle) noexcept
{
    if (auto* const device = InnerAs<ID3D12Device>(self))
    {
        device->CreateShaderResourceView(Unwrap<ID3D12Resource>(resource), desc, handle);
    }
}

// device slot 16: CreateRootSignature. Observed as (0, a blob starting "DXBC", its size, riid, out):
// the desktop slot. The blob is the title's own compiled root signature.
HRESULT STDMETHODCALLTYPE DeviceCreateRootSignature(const StandIn* self, UINT nodeMask, const void* blob, SIZE_T size,
                                                    REFIID riid, void** signature) noexcept
{
    auto* const device = InnerAs<ID3D12Device>(self);
    if (device == nullptr)
    {
        Record("device::slot016", "no desktop device");
        return E_NOTIMPL;
    }
    return CreateChild<ID3D12RootSignature>(
        Kind::RootSignature, riid, signature, "device::CreateRootSignature",
        [&](ComPtr<ID3D12RootSignature>& created)
        {
            const HRESULT result = device->CreateRootSignature(nodeMask, blob, size, IID_PPV_ARGS(&created));
            if (FAILED(result))
            {
                Record(std::format("device::CreateRootSignature {:#x}", std::bit_cast<uint32_t>(result)),
                       "refused by the desktop device");
            }
            return result;
        });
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
    return CreateChild<ID3D12PipelineState>(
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
        });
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
    D3D12_COMPUTE_PIPELINE_STATE_DESC desktop = *desc;
    desktop.pRootSignature = Unwrap<ID3D12RootSignature>(desc->pRootSignature);
    return CreateChild<ID3D12PipelineState>(
        Kind::PipelineState, riid, pipeline, "device::CreateComputePipelineState",
        [&](ComPtr<ID3D12PipelineState>& created)
        {
            const HRESULT result = device->CreateComputePipelineState(&desktop, IID_PPV_ARGS(&created));
            if (FAILED(result))
            {
                Record(std::format("device::CreateComputePipelineState {:#x}", std::bit_cast<uint32_t>(result)),
                       "refused by the desktop device");
            }
            return result;
        });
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

// queue slot 18: GetTimestampFrequency (desktop 16). Observed as (&frequency) before timing GPU work.
[[gsl::suppress("f.6")]] HRESULT STDMETHODCALLTYPE QueueGetTimestampFrequency(const StandIn* self,
                                                                              UINT64* frequency) noexcept
{
    auto* const queue = InnerAs<ID3D12CommandQueue>(self);
    return queue == nullptr ? E_NOTIMPL : queue->GetTimestampFrequency(frequency);
}

// ---- Compute -----------------------------------------------------------------
// Matched against a test title's compute passes, each recorded with its arguments: pipeline, root
// signature, root constants, two root UAVs from GetGPUVirtualAddress, a dispatch with timestamps
// around it, and a copy of the results into a readback buffer.

// list slot 14: Dispatch (desktop slot). Observed as (4096, 1, 1).
[[gsl::suppress("f.6")]] void STDMETHODCALLTYPE ListDispatch(const StandIn* self, UINT x, UINT y, UINT z) noexcept
{
    if (auto* const list = InnerAs<ID3D12GraphicsCommandList>(self))
    {
        list->Dispatch(x, y, z);
    }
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
    if (auto* const list = InnerAs<ID3D12GraphicsCommandList>(self))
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
    return allocator == nullptr ? E_NOTIMPL : allocator->Reset();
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
    return list->Reset(Unwrap<ID3D12CommandAllocator>(allocator), Unwrap<ID3D12PipelineState>(pipeline));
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
}

// list slot 34: SetGraphicsRootSignature (desktop 30). Observed with the root-signature stand-in.
[[gsl::suppress("f.6")]] void STDMETHODCALLTYPE ListSetGraphicsRootSignature(const StandIn* self,
                                                                             void* signature) noexcept
{
    if (auto* const list = InnerAs<ID3D12GraphicsCommandList>(self))
    {
        list->SetGraphicsRootSignature(Unwrap<ID3D12RootSignature>(signature));
    }
}

// list slot 36: SetGraphicsRootDescriptorTable (desktop 32). Observed as (index, GPU handle).
[[gsl::suppress("f.6")]] void STDMETHODCALLTYPE
ListSetGraphicsRootDescriptorTable(const StandIn* self, UINT index, D3D12_GPU_DESCRIPTOR_HANDLE handle) noexcept
{
    if (auto* const list = InnerAs<ID3D12GraphicsCommandList>(self))
    {
        list->SetGraphicsRootDescriptorTable(index, handle);
    }
}

// list slot 50: OMSetRenderTargets (desktop 46). Observed as (1, &RTV handle, ...), the same handle
// the title then clears.
[[gsl::suppress("f.6")]] void STDMETHODCALLTYPE
ListOMSetRenderTargets(const StandIn* self, UINT count, const D3D12_CPU_DESCRIPTOR_HANDLE* targets, BOOL single,
                       const D3D12_CPU_DESCRIPTOR_HANDLE* depth) noexcept
{
    if (auto* const list = InnerAs<ID3D12GraphicsCommandList>(self))
    {
        list->OMSetRenderTargets(count, targets, single, depth);
    }
}

// list slot 52: ClearRenderTargetView (desktop 48). Observed as (RTV handle, color, 0, null).
[[gsl::suppress("f.6")]] void STDMETHODCALLTYPE ListClearRenderTargetView(const StandIn* self,
                                                                          D3D12_CPU_DESCRIPTOR_HANDLE target,
                                                                          const FLOAT* color, UINT count,
                                                                          const D3D12_RECT* rects) noexcept
{
    if (auto* const list = InnerAs<ID3D12GraphicsCommandList>(self); list != nullptr && color != nullptr)
    {
        list->ClearRenderTargetView(target, color, count, rects);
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

// list slot 20: IASetPrimitiveTopology (desktop slot). Observed as (4, triangle list).
[[gsl::suppress("f.6")]] void STDMETHODCALLTYPE ListIASetPrimitiveTopology(const StandIn* self,
                                                                           D3D12_PRIMITIVE_TOPOLOGY topology) noexcept
{
    if (auto* const list = InnerAs<ID3D12GraphicsCommandList>(self))
    {
        list->IASetPrimitiveTopology(topology);
    }
}

// list slot 12: DrawInstanced (desktop slot). Observed as (3, 1, 0, 0).
[[gsl::suppress("f.6")]] void STDMETHODCALLTYPE ListDrawInstanced(const StandIn* self, UINT vertices, UINT instances,
                                                                  UINT firstVertex, UINT firstInstance) noexcept
{
    if (auto* const list = InnerAs<ID3D12GraphicsCommandList>(self))
    {
        list->DrawInstanced(vertices, instances, firstVertex, firstInstance);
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
    }
    catch (...) // NOLINT(bugprone-empty-catch): nothing is executed if the list can't be built.
    {
    }
}

// queue slot 16: Signal (desktop 14). Observed as (fence stand-in, value) after each frame.
[[gsl::suppress("f.6")]] HRESULT STDMETHODCALLTYPE QueueSignal(const StandIn* self, void* fence, UINT64 value) noexcept
{
    auto* const queue = InnerAs<ID3D12CommandQueue>(self);
    return queue == nullptr ? E_NOTIMPL : queue->Signal(Unwrap<ID3D12Fence>(fence), value);
}

// queue slot 32: the console's present, called once per frame between ExecuteCommandLists and Signal.
// Its arguments describe console display planes, which OpenEra doesn't use: it shows the display
// resource the frame made presentable, through its own swap chain on the title's window.
HRESULT STDMETHODCALLTYPE QueuePresent(StandIn* self, uint64_t first, uint64_t second, uint64_t third, uint64_t fourth,
                                       uint64_t fifth) noexcept;

template <typename Function>
[[gsl::suppress("type.1")]] SlotFunction AsSlot(Function* function) noexcept
{
    // Through void(*)(), the type-erased function pointer every compiler accepts a cast from.
    return reinterpret_cast<SlotFunction>(Kernel::ToShimProc(function));
}

Vtable MakeVtable(Kind kind) noexcept
{
    Vtable table = MakeRecordingVtable(std::make_index_sequence<kRecordedSlots>{});
    if (kind == Kind::Device)
    {
        table.at(8) = AsSlot(&DeviceCreateCommandQueue);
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
        table.at(62) = AsSlot(&DeviceCreateComputePipelineStateConsole);
        table.at(73) = AsSlot(&DeviceCreateCommandListConsole);
    }
    else if (kind == Kind::List)
    {
        table.at(9) = AsSlot(&ListClose);
        table.at(10) = AsSlot(&ListReset);
        table.at(12) = AsSlot(&ListDrawInstanced);
        table.at(20) = AsSlot(&ListIASetPrimitiveTopology);
        table.at(21) = AsSlot(&ListRSSetViewports);
        table.at(22) = AsSlot(&ListRSSetScissorRects);
        table.at(26) = AsSlot(&ListResourceBarrier);
        table.at(32) = AsSlot(&ListSetDescriptorHeaps);
        table.at(34) = AsSlot(&ListSetGraphicsRootSignature);
        table.at(36) = AsSlot(&ListSetGraphicsRootDescriptorTable);
        table.at(50) = AsSlot(&ListOMSetRenderTargets);
        table.at(52) = AsSlot(&ListClearRenderTargetView);
        table.at(85) = AsSlot(&ListCopyTextureRegion);
        table.at(14) = AsSlot(&ListDispatch);
        table.at(15) = AsSlot(&ListCopyBufferRegion);
        table.at(25) = AsSlot(&ListSetPipelineState);
        table.at(29) = AsSlot(&ListEndQuery);
        table.at(30) = AsSlot(&ListResolveQueryData);
        table.at(33) = AsSlot(&ListSetComputeRootSignature);
        table.at(39) = AsSlot(&ListSetComputeRoot32BitConstants);
        table.at(45) = AsSlot(&ListSetComputeRootUnorderedAccessView);
    }
    else if (kind == Kind::Queue)
    {
        table.at(10) = AsSlot(&QueueExecuteCommandLists);
        table.at(16) = AsSlot(&QueueSignal);
        table.at(18) = AsSlot(&QueueGetTimestampFrequency);
        table.at(32) = &QueuePresent;
    }
    else if (kind == Kind::Fence)
    {
        table.at(8) = AsSlot(&FenceGetCompletedValue);
        table.at(9) = AsSlot(&FenceSetEventOnCompletion);
    }
    else if (kind == Kind::Allocator)
    {
        table.at(8) = AsSlot(&AllocatorReset);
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

// The title's main window: a visible top-level window of this process that isn't OpenEra's log window.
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
                std::wstring_view(className.data()) != L"OpenEraLogWindow")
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
    ComPtr<ID3D12Device> device;
    if (FAILED(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&device))))
    {
        return nullptr;
    }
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
} // namespace

bool AddConsoleDeviceExports(Kernel::ShimModule& module, Kernel::StubRegistry* stubs)
{
    Stubs().store(stubs);
    UnifiedMemory::Instance().SetDeviceFactory(&CreateDesktopDevice);
    return module.Export("D3D12XboxCreateDevice", Kernel::ToShimProc(&D3D12XboxCreateDeviceShim));
}
} // namespace OpenEra::Graphics
