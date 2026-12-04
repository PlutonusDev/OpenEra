// Console unified memory on a desktop GPU: the address map, the console memory flags, and memory the
// CPU and GPU share, on the software adapter so it runs anywhere.
#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstdint>
#include <cstring>
#include <span>
#include <thread>
#include <tuple>
#include <vector>

#include <Windows.h>
#include <catch2/catch_test_macros.hpp>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include "Core/Logger.h"
#include "Graphics/GpuAddressMap.h"
#include "Graphics/GraphicsShims.h"
#include "Graphics/UnifiedMemory.h"
#include "Kernel/MemoryShims.h"
#include "Kernel/PhysicalMemory.h"
#include "Kernel/ShimModule.h"
#include "Kernel/StubRegistry.h"
#include "Loader/ModuleManager.h"

using Microsoft::WRL::ComPtr;
using OpenEra::Graphics::GpuAddressMap;
using OpenEra::Graphics::MemoryPool;
using OpenEra::Graphics::UnifiedMemory;

namespace
{
constexpr uint64_t k64K = 0x1'0000;
constexpr uint64_t k2M = 0x20'0000;

ComPtr<ID3D12Device> WarpDevice()
{
    ComPtr<IDXGIFactory4> factory;
    ComPtr<IDXGIAdapter> warp;
    ComPtr<ID3D12Device> device;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) || FAILED(factory->EnumWarpAdapter(IID_PPV_ARGS(&warp))) ||
        FAILED(D3D12CreateDevice(warp.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device))))
    {
        return nullptr;
    }
    return device;
}

D3D12_RESOURCE_DESC Buffer(uint64_t width)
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
            .Flags = D3D12_RESOURCE_FLAG_NONE};
}

ComPtr<ID3D12Resource> Committed(ID3D12Device& device, D3D12_HEAP_TYPE type, uint64_t width,
                                 D3D12_RESOURCE_STATES state)
{
    const D3D12_HEAP_PROPERTIES heap{.Type = type,
                                     .CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
                                     .MemoryPoolPreference = D3D12_MEMORY_POOL_UNKNOWN,
                                     .CreationNodeMask = 0,
                                     .VisibleNodeMask = 0};
    const auto desc = Buffer(width);
    ComPtr<ID3D12Resource> resource;
    REQUIRE(SUCCEEDED(
        device.CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, state, nullptr, IID_PPV_ARGS(&resource))));
    return resource;
}

// Records one copy, runs it and waits for it.
class Copier
{
public:
    explicit Copier(ID3D12Device& device)
        : m_device(&device)
    {
        const D3D12_COMMAND_QUEUE_DESC desc{};
        REQUIRE(SUCCEEDED(device.CreateCommandQueue(&desc, IID_PPV_ARGS(&m_queue))));
        REQUIRE(SUCCEEDED(device.CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&m_allocator))));
        REQUIRE(SUCCEEDED(device.CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&m_fence))));
    }

    void Copy(ID3D12Resource& destination, uint64_t destinationOffset, ID3D12Resource& source, uint64_t sourceOffset,
              uint64_t bytes)
    {
        ComPtr<ID3D12GraphicsCommandList> list;
        REQUIRE(SUCCEEDED(m_device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, m_allocator.Get(), nullptr,
                                                      IID_PPV_ARGS(&list))));
        list->CopyBufferRegion(&destination, destinationOffset, &source, sourceOffset, bytes);
        REQUIRE(SUCCEEDED(list->Close()));
        const std::array<ID3D12CommandList*, 1> lists = {list.Get()};
        m_queue->ExecuteCommandLists(1, lists.data());
        REQUIRE(SUCCEEDED(m_queue->Signal(m_fence.Get(), ++m_value)));
        REQUIRE(SUCCEEDED(m_fence->SetEventOnCompletion(m_value, nullptr)));
        REQUIRE(SUCCEEDED(m_allocator->Reset()));
    }

private:
    ID3D12Device* m_device;
    ComPtr<ID3D12CommandQueue> m_queue;
    ComPtr<ID3D12CommandAllocator> m_allocator;
    ComPtr<ID3D12Fence> m_fence;
    uint64_t m_value = 0;
};
} // namespace

TEST_CASE("The GPU address map translates whole pages and refuses overlaps", "[graphics][memory]")
{
    GpuAddressMap map;
    constexpr uint64_t kTitle = 0x10'0000'0000;
    constexpr uint64_t kDesktop = 0x8000'0000;
    CHECK_FALSE(map.Translate(kTitle).has_value());
    REQUIRE(map.Map(kTitle, 3 * k64K, kDesktop));
    CHECK(map.Translate(kTitle) == kDesktop);
    CHECK(map.Translate(kTitle + (2 * k64K) + 0x1234) == kDesktop + (2 * k64K) + 0x1234);
    CHECK_FALSE(map.Translate(kTitle + (3 * k64K)).has_value());
    CHECK_FALSE(map.Translate(kTitle - 1).has_value());

    // Overlapping, unaligned, empty and kernel-mode ranges are refused.
    CHECK_FALSE(map.Map(kTitle + (2 * k64K), k64K, 0x9000'0000));
    CHECK_FALSE(map.Map(kTitle - k64K, 2 * k64K, 0x9000'0000));
    CHECK_FALSE(map.Map(kTitle + (5 * k64K) + 0x100, k64K, 0x9000'0000));
    CHECK_FALSE(map.Map(kTitle + (5 * k64K), 0, 0x9000'0000));
    CHECK_FALSE(map.Map(uint64_t{1} << 47, k64K, 0x9000'0000));
    CHECK_FALSE(map.Translate(~uint64_t{0}).has_value());

    // A range just after it is fine, across a 4 GiB leaf boundary too.
    constexpr uint64_t kAcross = 0x11'0000'0000 - k64K;
    REQUIRE(map.Map(kAcross, 2 * k64K, 0xA000'0000));
    CHECK(map.Translate(kAcross + k64K + 8) == 0xA000'0000 + k64K + 8);
    CHECK(map.Find(kTitle + 5)->Desktop == kDesktop);
    CHECK(map.RangeCount() == 2);

    CHECK(map.Unmap(kTitle) == 3 * k64K);
    CHECK(map.Unmap(kTitle) == 0);
    CHECK_FALSE(map.Translate(kTitle + 0x10).has_value());
    CHECK_FALSE(map.Find(kTitle).has_value());
    CHECK(map.Translate(kAcross) == 0xA000'0000);
}

TEST_CASE("Console memory flags give page sizes, GPU access and address limits", "[memory]")
{
    using OpenEra::Kernel::AddressLimit;
    using OpenEra::Kernel::SanitizeVirtualAllocFlags;
    const auto onion64K = SanitizeVirtualAllocFlags(0x2040'3000, 0x2'2004);
    CHECK(onion64K.AllocationType == (MEM_COMMIT | MEM_RESERVE));
    CHECK(onion64K.Alignment == k64K);
    CHECK(onion64K.Protection == PAGE_READWRITE);
    CHECK(onion64K.GpuVisible);
    CHECK_FALSE(onion64K.WriteCombined);
    CHECK(onion64K.UnknownProtection == 0);

    const auto garlic2M = SanitizeVirtualAllocFlags(0x2000'3000, 0x2404);
    CHECK(garlic2M.AllocationType == (MEM_COMMIT | MEM_RESERVE | MEM_LARGE_PAGES));
    CHECK(garlic2M.Alignment == k2M);
    CHECK(garlic2M.GpuVisible);
    CHECK(garlic2M.WriteCombined);

    CHECK(SanitizeVirtualAllocFlags(MEM_COMMIT, 0x1004).GpuVisible);   // GPU read-only
    CHECK(SanitizeVirtualAllocFlags(MEM_COMMIT, 0x5'0404).GpuVisible); // GPU execute, uncached
    CHECK_FALSE(SanitizeVirtualAllocFlags(MEM_COMMIT, PAGE_READWRITE).GpuVisible);

    CHECK(AddressLimit(0x1) == 0);
    CHECK(AddressLimit(0x3) == 0);
    CHECK(AddressLimit(0x7) == uint64_t{1} << 32);
    CHECK(AddressLimit(0x7001) == uint64_t{1} << 40);
}

TEST_CASE("XMemVirtualAlloc keeps console page sizes and address limits", "[memory]")
{
    OpenEra::Kernel::ShimRegistry shims;
    REQUIRE(OpenEra::Loader::RegisterLoaderShims(shims));
    const auto resolved = shims.Resolve("xmem.dll", "XMemVirtualAlloc");
    REQUIRE(resolved.has_value());
    auto* const allocate =
        OpenEra::Kernel::FromShimProc<LPVOID WINAPI(LPVOID, SIZE_T, DWORD, ULONG64, DWORD)>(resolved->Export->Proc);

    void* const cpu2M = allocate(nullptr, k2M, 0x2000'3000, 0x1, PAGE_READWRITE);
    REQUIRE(cpu2M != nullptr);
    CHECK(std::bit_cast<uint64_t>(cpu2M) % k2M == 0);
    std::memset(cpu2M, 0x5A, k2M);
    CHECK(VirtualFree(cpu2M, 0, MEM_RELEASE));

    void* const below40 = allocate(nullptr, k64K, 0x2040'3000, 0x7001, PAGE_READWRITE);
    REQUIRE(below40 != nullptr);
    CHECK(std::bit_cast<uint64_t>(below40) + k64K <= uint64_t{1} << 40);
    CHECK(VirtualFree(below40, 0, MEM_RELEASE));
}

TEST_CASE("Unified memory is shared by the CPU and the GPU", "[graphics][memory]")
{
    const auto device = WarpDevice();
    if (!device)
    {
        SKIP("no Direct3D 12 software adapter");
    }
    UnifiedMemory memory;
    REQUIRE(memory.AttachDevice(*device.Get()));
    Copier copier(*device.Get());

    auto* const block = static_cast<uint8_t*>(memory.Allocate(nullptr, 4 * k64K, k64K, 0, false));
    REQUIRE(block != nullptr);
    const auto title = std::bit_cast<uint64_t>(block);
    CHECK(title % k64K == 0);
    CHECK(memory.PoolOf(block + k64K).has_value());
    CHECK(memory.Translate(title + 0x10).has_value());
    const std::span bytes(block, 4 * k64K);
    CHECK(std::ranges::all_of(bytes, [](uint8_t value) { return value == 0; }));

    // The title's placed buffer is the same memory: the GPU sees what the CPU wrote, and the other way.
    ComPtr<ID3D12Resource> placed;
    uint64_t offset = 0;
    REQUIRE(SUCCEEDED(
        memory.CreatePlacedResource(title, Buffer(k64K), D3D12_RESOURCE_STATE_COMMON, nullptr, placed, offset)));
    CHECK(*memory.Translate(title + 0x20) == placed->GetGPUVirtualAddress() + offset + 0x20);
    std::memset(block, 0xC3, 0x100);
    const auto readback = Committed(*device.Get(), D3D12_HEAP_TYPE_READBACK, 0x100, D3D12_RESOURCE_STATE_COPY_DEST);
    copier.Copy(*readback.Get(), 0, *placed.Get(), offset, 0x100);
    void* seen = nullptr;
    REQUIRE(SUCCEEDED(readback->Map(0, nullptr, &seen)));
    CHECK(std::ranges::all_of(std::span(static_cast<const uint8_t*>(seen), 0x100),
                              [](uint8_t value) { return value == 0xC3; }));
    readback->Unmap(0, nullptr);

    const auto upload = Committed(*device.Get(), D3D12_HEAP_TYPE_UPLOAD, 0x100, D3D12_RESOURCE_STATE_GENERIC_READ);
    void* filled = nullptr;
    REQUIRE(SUCCEEDED(upload->Map(0, nullptr, &filled)));
    std::memset(filled, 0x3C, 0x100);
    upload->Unmap(0, nullptr);
    copier.Copy(*placed.Get(), offset + 0x100, *upload.Get(), 0, 0x100);
    CHECK(std::ranges::all_of(bytes.subspan(0x100, 0x100), [](uint8_t value) { return value == 0x3C; }));

    // A buffer that isn't 64 KiB-aligned is a view into the backing buffer, at the same GPU address.
    ComPtr<ID3D12Resource> view;
    uint64_t viewOffset = 0;
    REQUIRE(SUCCEEDED(memory.CreatePlacedResource(title + k64K + 0x100, Buffer(0x100), D3D12_RESOURCE_STATE_COMMON,
                                                  nullptr, view, viewOffset)));
    CHECK(viewOffset != 0);
    CHECK(view->GetGPUVirtualAddress() + viewOffset == *memory.Translate(title + k64K + 0x100));
    CHECK(FAILED(memory.CreatePlacedResource(title + (4 * k64K), Buffer(0x100), D3D12_RESOURCE_STATE_COMMON, nullptr,
                                             view, viewOffset)));

    // VirtualFree: a size or an inner address is refused for a release. Decommitted pages stay mapped for the GPU,
    // and committing them again clears them, but only them.
    int result = TRUE;
    CHECK(memory.Free(block, k64K, MEM_RELEASE, result));
    CHECK(result == FALSE);
    CHECK(memory.Free(block + k64K, 0, MEM_RELEASE, result));
    CHECK(result == FALSE);
    std::ranges::fill(bytes.subspan(0x1000, 0x3000), uint8_t{0x4D});
    CHECK(memory.Free(block + 0x1000, 0x1000, MEM_DECOMMIT, result));
    CHECK(result == TRUE);
    CHECK(memory.Translate(title + 0x1000).has_value());
    CHECK(memory.Commit(block, uint64_t{3} * 0x1000));
    CHECK(bytes.front() == 0xC3);
    CHECK(std::ranges::all_of(bytes.subspan(0x1000, 0x1000), [](uint8_t value) { return value == 0; }));
    CHECK(bytes.subspan(0x2000).front() == 0x4D);
    CHECK(memory.Commit(block + 0x1000, 0x1000)); // Committed already: nothing to clear.
    CHECK_FALSE(memory.Commit(&result, 4));
    placed.Reset();
    view.Reset();
    CHECK(memory.Free(block, 0, MEM_RELEASE, result));
    CHECK(result == TRUE);
    CHECK_FALSE(memory.PoolOf(block).has_value());
    CHECK_FALSE(memory.Translate(title).has_value());
    int ignored = 0;
    CHECK_FALSE(memory.Free(block, 0, MEM_RELEASE, ignored));

    // A 2 MiB-aligned, write-combined block keeps its alignment.
    void* const aligned = memory.Allocate(nullptr, k2M, k2M, 0, true);
    REQUIRE(aligned != nullptr);
    CHECK(std::bit_cast<uint64_t>(aligned) % k2M == 0);
    CHECK(memory.Free(aligned, 0, MEM_RELEASE, result));

    // The process's own pages (an address limit keeps a block in them) go back to the system when decommitted.
    auto* const paged = static_cast<uint8_t*>(memory.Allocate(nullptr, 2 * k64K, k64K, uint64_t{1} << 40, false));
    REQUIRE(paged != nullptr);
    const std::span pagedBytes(paged, 2 * k64K);
    std::ranges::fill(pagedBytes, uint8_t{0x77});
    CHECK(memory.Free(paged, k64K, MEM_DECOMMIT, result));
    CHECK(memory.Commit(paged, k64K));
    CHECK(std::ranges::all_of(pagedBytes.first(k64K), [](uint8_t value) { return value == 0; }));
    CHECK(std::ranges::all_of(pagedBytes.subspan(k64K), [](uint8_t value) { return value == 0x77; }));
    CHECK(memory.Free(paged, 0, MEM_RELEASE, result));
    CHECK(memory.Stats().Allocations == 0);
}

TEST_CASE("Small unified memory blocks share arenas, and freed memory comes back zeroed", "[graphics][memory]")
{
    const auto device = WarpDevice();
    if (!device)
    {
        SKIP("no Direct3D 12 software adapter");
    }
    UnifiedMemory memory;
    REQUIRE(memory.AttachDevice(*device.Get()));

    // Sixteen 64 KiB blocks: one arena, every block GPU-visible at its own address.
    std::array<uint8_t*, 16> blocks{};
    for (auto& block : blocks)
    {
        block = static_cast<uint8_t*>(memory.Allocate(nullptr, k64K, k64K, 0, false));
        REQUIRE(block != nullptr);
        REQUIRE(memory.Translate(std::bit_cast<uint64_t>(block) + 8).has_value());
        std::memset(block, 0xA7, k64K);
    }
    CHECK(memory.Stats().Arenas == 1);
    CHECK(memory.Stats().Allocations == blocks.size());
    CHECK(memory.Stats().SystemBytes == blocks.size() * k64K);

    // Freed blocks go back to the arena; a block reusing that memory starts zeroed.
    int result = 0;
    for (auto* const block : blocks)
    {
        CHECK(memory.Free(block, 0, MEM_RELEASE, result));
    }
    CHECK(memory.Stats().Allocations == 0);
    CHECK(memory.Stats().Arenas == 1); // Kept as a spare.
    auto* const reused = static_cast<uint8_t*>(memory.Allocate(nullptr, 4 * k64K, k64K, 0, false));
    REQUIRE(reused != nullptr);
    CHECK(std::ranges::all_of(std::span(reused, 4 * k64K), [](uint8_t value) { return value == 0; }));
    CHECK(memory.Stats().Arenas == 1);
    CHECK(memory.Free(reused, 0, MEM_RELEASE, result));

    // A block larger than an arena gets one of its own. Freed, it's the larger empty arena, so it's the
    // one kept, and the next blocks are carved out of it.
    void* const large = memory.Allocate(nullptr, UnifiedMemory::kArenaBytes + k64K, k64K, 0, false);
    REQUIRE(large != nullptr);
    CHECK(memory.Stats().Arenas == 2);
    CHECK(memory.Free(large, 0, MEM_RELEASE, result));
    CHECK(memory.Stats().Arenas == 1);
    CHECK(memory.Stats().ArenaBytes > UnifiedMemory::kArenaBytes);
    void* const again = memory.Allocate(nullptr, UnifiedMemory::kArenaBytes, k2M, 0, false);
    REQUIRE(again != nullptr);
    CHECK(memory.Stats().Arenas == 1);
    CHECK(memory.Free(again, 0, MEM_RELEASE, result));
}

TEST_CASE("Unified memory honours address limits, fixed addresses and alignment", "[graphics][memory]")
{
    const auto device = WarpDevice();
    if (!device)
    {
        SKIP("no Direct3D 12 software adapter");
    }
    UnifiedMemory memory;
    REQUIRE(memory.AttachDevice(*device.Get()));
    int result = 0;

    constexpr uint64_t kLimit = uint64_t{1} << 32;
    auto* const low = static_cast<uint8_t*>(memory.Allocate(nullptr, k64K, k64K, kLimit, false));
    REQUIRE(low != nullptr);
    CHECK(std::bit_cast<uint64_t>(low) + k64K <= kLimit);
    CHECK(memory.PoolOf(low) == MemoryPool::System);

    // The GPU sees the block below the limit, placed resources included.
    ComPtr<ID3D12Resource> placed;
    uint64_t offset = 0;
    REQUIRE(SUCCEEDED(memory.CreatePlacedResource(std::bit_cast<uint64_t>(low), Buffer(k64K),
                                                  D3D12_RESOURCE_STATE_COMMON, nullptr, placed, offset)));
    CHECK(*memory.Translate(std::bit_cast<uint64_t>(low) + 0x40) == placed->GetGPUVirtualAddress() + offset + 0x40);
    placed.Reset();

    // A fixed address: one that was free a moment ago.
    void* const freeRange = VirtualAlloc(nullptr, 2 * k64K, MEM_RESERVE, PAGE_NOACCESS);
    REQUIRE(freeRange != nullptr);
    const auto at = std::bit_cast<uint64_t>(freeRange);
    REQUIRE(VirtualFree(freeRange, 0, MEM_RELEASE));
    void* const fixed = memory.Allocate(std::bit_cast<void*>(at), 2 * k64K, k64K, 0, false);
    CHECK(std::bit_cast<uint64_t>(fixed) == at);
    // The same address again is taken.
    CHECK(memory.Allocate(std::bit_cast<void*>(at), k64K, k64K, 0, false) == nullptr);

    void* const aligned = memory.Allocate(nullptr, k64K, k2M, kLimit, false);
    REQUIRE(aligned != nullptr);
    CHECK(std::bit_cast<uint64_t>(aligned) % k2M == 0);

    CHECK(memory.Free(low, 0, MEM_RELEASE, result));
    // Freed, a fixed address can be had again, zeroed.
    std::memset(fixed, 0x5A, k64K);
    CHECK(memory.Free(fixed, 0, MEM_RELEASE, result));
    auto* const again = static_cast<uint8_t*>(memory.Allocate(std::bit_cast<void*>(at), k64K, k64K, 0, false));
    REQUIRE(std::bit_cast<uint64_t>(again) == at);
    CHECK(again[0x10] == 0);
    CHECK(memory.Free(again, 0, MEM_RELEASE, result));
    CHECK(memory.Free(aligned, 0, MEM_RELEASE, result));
    CHECK(memory.Stats().Allocations == 0);
}

TEST_CASE("Desktop resources get GPU addresses in the title's address space", "[graphics][memory]")
{
    const auto device = WarpDevice();
    if (!device)
    {
        SKIP("no Direct3D 12 software adapter");
    }
    UnifiedMemory memory;
    REQUIRE(memory.AttachDevice(*device.Get()));
    const auto buffer = Committed(*device.Get(), D3D12_HEAP_TYPE_DEFAULT, 0x100, D3D12_RESOURCE_STATE_COMMON);
    const uint64_t desktop = buffer->GetGPUVirtualAddress();
    const uint64_t title = memory.Expose(desktop, 0x100);
    REQUIRE(title != 0);
    CHECK(title % k64K == 0);
    CHECK(memory.Translate(title + 0x40) == desktop + 0x40);
    MEMORY_BASIC_INFORMATION info{};
    REQUIRE(VirtualQuery(std::bit_cast<void*>(title), &info, sizeof(info)) == sizeof(info));
    CHECK(info.State == MEM_RESERVE); // Address space only.
    int result = 0;
    CHECK_FALSE(memory.Free(std::bit_cast<void*>(title), 0, MEM_RELEASE, result));
    memory.Unexpose(title);
    CHECK_FALSE(memory.Translate(title).has_value());
}

TEST_CASE("Console placed resources live at their GPU address", "[graphics][console][memory]")
{
    OpenEra::Core::Logger log;
    OpenEra::Kernel::StubRegistry stubs(log);
    OpenEra::Kernel::ShimRegistry shims;
    REQUIRE(OpenEra::Graphics::RegisterGraphicsShims(shims, &stubs));
    const auto resolved = shims.Resolve("d3d12_xs.dll", "D3D12XboxCreateDevice");
    REQUIRE(resolved.has_value());
    using CreateConsoleDevice = HRESULT WINAPI(IUnknown*, const void*, REFIID, void**);
    void* device = nullptr; // NOLINT(misc-const-correctness): written by the call.
    REQUIRE(OpenEra::Kernel::FromShimProc<CreateConsoleDevice>(resolved->Export->Proc)(
                nullptr, nullptr, __uuidof(ID3D12Device), &device) == S_OK);
    if (UnifiedMemory::Instance().Device() == nullptr)
    {
        SKIP("no Direct3D 12 device on this machine");
    }
    auto* const block = static_cast<uint8_t*>(UnifiedMemory::Instance().Allocate(nullptr, k64K, k64K, 0, false));
    REQUIRE(block != nullptr);
    const auto title = std::bit_cast<uint64_t>(block);

    using Method = void (*)();
    const auto* const vtable = *static_cast<Method* const*>(device);
    using CreatePlaced = HRESULT STDMETHODCALLTYPE(void*, D3D12_GPU_VIRTUAL_ADDRESS, const D3D12_RESOURCE_DESC*,
                                                   D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE*, REFIID, void**);
    const auto desc = Buffer(k64K);
    void* resource = nullptr; // NOLINT(misc-const-correctness): written by the call.
    REQUIRE(OpenEra::Kernel::FromShimProc<CreatePlaced>(
                vtable[44])( // NOLINT(cppcoreguidelines-pro-bounds-pointer-arithmetic)
                device, title, &desc, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, __uuidof(ID3D12Resource),
                &resource) == S_OK);
    const auto* const resourceVtable = *static_cast<Method* const*>(resource);
    // NOLINTBEGIN(cppcoreguidelines-pro-bounds-pointer-arithmetic): vtable slots
    CHECK(OpenEra::Kernel::FromShimProc<uint64_t STDMETHODCALLTYPE(void*)>(resourceVtable[11])(resource) == title);
    void* mapped = nullptr;
    CHECK(OpenEra::Kernel::FromShimProc<HRESULT STDMETHODCALLTYPE(void*, UINT, const D3D12_RANGE*, void**)>(
              resourceVtable[8])(resource, 0, nullptr, &mapped) == S_OK);
    CHECK(mapped == block);
    CHECK(OpenEra::Kernel::FromShimProc<ULONG STDMETHODCALLTYPE(void*)>(resourceVtable[2])(resource) == 0);
    CHECK(OpenEra::Kernel::FromShimProc<ULONG STDMETHODCALLTYPE(void*)>(vtable[2])(device) == 0);
    // NOLINTEND(cppcoreguidelines-pro-bounds-pointer-arithmetic)
    int result = 0;
    CHECK(UnifiedMemory::Instance().Free(block, 0, MEM_RELEASE, result));
}

TEST_CASE("Console resources at an address drop unordered access beside depth", "[graphics][console][memory]")
{
    OpenEra::Core::Logger log;
    OpenEra::Kernel::StubRegistry stubs(log);
    OpenEra::Kernel::ShimRegistry shims;
    REQUIRE(OpenEra::Graphics::RegisterGraphicsShims(shims, &stubs));
    const auto resolved = shims.Resolve("d3d12_xs.dll", "D3D12XboxCreateDevice");
    REQUIRE(resolved.has_value());
    using CreateConsoleDevice = HRESULT WINAPI(IUnknown*, const void*, REFIID, void**);
    void* device = nullptr; // NOLINT(misc-const-correctness): written by the call.
    REQUIRE(OpenEra::Kernel::FromShimProc<CreateConsoleDevice>(resolved->Export->Proc)(
                nullptr, nullptr, __uuidof(ID3D12Device), &device) == S_OK);
    if (UnifiedMemory::Instance().Device() == nullptr)
    {
        SKIP("no Direct3D 12 device on this machine");
    }
    // A cube depth texture the title also writes from shaders, as a retail title makes one, in memory that isn't
    // GPU-visible: a GPU-only resource stands in, which the desktop only takes without unordered access.
    D3D12_RESOURCE_DESC1 cube{};
    cube.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    cube.Width = 64;
    cube.Height = 64;
    cube.DepthOrArraySize = 6;
    cube.MipLevels = 1;
    cube.Format = DXGI_FORMAT_R16_TYPELESS;
    cube.SampleDesc.Count = 1;
    cube.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    constexpr D3D12_GPU_VIRTUAL_ADDRESS kUnmapped = 0x10000;

    using Method = void (*)();
    const auto* const vtable = *static_cast<Method* const*>(device);
    using CreateAtAddress = HRESULT STDMETHODCALLTYPE(void*, D3D12_GPU_VIRTUAL_ADDRESS, const D3D12_RESOURCE_DESC1*,
                                                      UINT, const D3D12_CLEAR_VALUE*, REFIID, void**);
    void* resource = nullptr; // NOLINT(misc-const-correctness): written by the call.
    // NOLINTBEGIN(cppcoreguidelines-pro-bounds-pointer-arithmetic): vtable slots
    REQUIRE(OpenEra::Kernel::FromShimProc<CreateAtAddress>(vtable[133])(device, kUnmapped, &cube, 0, nullptr,
                                                                        __uuidof(ID3D12Resource), &resource) == S_OK);
    CHECK(stubs.GetHitCount(OpenEra::Kernel::StubKind::Win32Import, "d3d12_xs.dll",
                            "device::CreateResourceAtAddress format 53 flags 0x4") == 1);

    // Its unordered access view isn't made: one of a resource without that use would remove the device.
    const D3D12_DESCRIPTOR_HEAP_DESC heapDesc{.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,
                                              .NumDescriptors = 1,
                                              .Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE,
                                              .NodeMask = 0};
    void* heap = nullptr; // NOLINT(misc-const-correctness): written by the call.
    REQUIRE(OpenEra::Kernel::FromShimProc<HRESULT STDMETHODCALLTYPE(void*, const D3D12_DESCRIPTOR_HEAP_DESC*, REFIID,
                                                                    void**)>(vtable[14])(
                device, &heapDesc, __uuidof(ID3D12DescriptorHeap), &heap) == S_OK);
    const auto* const heapVtable = *static_cast<Method* const*>(heap);
    const uint64_t start = OpenEra::Kernel::FromShimProc<uint64_t STDMETHODCALLTYPE(void*)>(heapVtable[9])(heap);
    D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
    uav.Format = DXGI_FORMAT_R16_FLOAT;
    uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2DARRAY;
    uav.Texture2DArray.ArraySize = 6;
    OpenEra::Kernel::FromShimProc<void STDMETHODCALLTYPE(void*, void*, void*, const D3D12_UNORDERED_ACCESS_VIEW_DESC*,
                                                         D3D12_CPU_DESCRIPTOR_HANDLE)>(vtable[19])(
        device, resource, nullptr, &uav, D3D12_CPU_DESCRIPTOR_HANDLE{.ptr = start});
    CHECK(stubs.GetHitCount(OpenEra::Kernel::StubKind::Win32Import, "d3d12_xs.dll",
                            "device::CreateUnorderedAccessView") == 1);
    CHECK(SUCCEEDED(UnifiedMemory::Instance().Device()->GetDeviceRemovedReason()));

    const auto* const resourceVtable = *static_cast<Method* const*>(resource);
    CHECK(OpenEra::Kernel::FromShimProc<ULONG STDMETHODCALLTYPE(void*)>(heapVtable[2])(heap) == 0);
    CHECK(OpenEra::Kernel::FromShimProc<ULONG STDMETHODCALLTYPE(void*)>(resourceVtable[2])(resource) == 0);
    CHECK(OpenEra::Kernel::FromShimProc<ULONG STDMETHODCALLTYPE(void*)>(vtable[2])(device) == 0);
    // NOLINTEND(cppcoreguidelines-pro-bounds-pointer-arithmetic)
}

TEST_CASE("Aliased desktop resources share an exposed address, and blocks resolve to their buffer",
          "[graphics][memory]")
{
    const auto device = WarpDevice();
    if (!device)
    {
        SKIP("no Direct3D 12 software adapter");
    }
    UnifiedMemory memory;
    REQUIRE(memory.AttachDevice(*device.Get()));
    const auto buffer = Committed(*device.Get(), D3D12_HEAP_TYPE_DEFAULT, 0x100, D3D12_RESOURCE_STATE_COMMON);
    const uint64_t desktop = buffer->GetGPUVirtualAddress();
    const uint64_t first = memory.Expose(desktop, 0x100);
    const uint64_t second = memory.Expose(desktop, 0x100);
    REQUIRE(first != 0);
    CHECK(second == first);
    memory.Unexpose(first);
    CHECK(memory.Translate(first) == desktop); // Still held by the second.
    memory.Unexpose(second);
    CHECK_FALSE(memory.Translate(first).has_value());

    auto* const block = static_cast<uint8_t*>(memory.Allocate(nullptr, 2 * k64K, k64K, 0, false));
    REQUIRE(block != nullptr);
    const auto title = std::bit_cast<uint64_t>(block);
    const auto range = memory.BufferAt(title + 0x100, 0x200);
    REQUIRE(range.has_value());
    CHECK(range->Buffer->GetGPUVirtualAddress() + range->Offset == *memory.Translate(title + 0x100));
    CHECK_FALSE(memory.BufferAt(title + (2 * k64K) - 4, 8).has_value()); // Runs past the block.
    CHECK_FALSE(memory.BufferAt(0x1000, 4).has_value());
    int result = 0;
    CHECK(memory.Free(block, 0, MEM_RELEASE, result));
}

TEST_CASE("Console GPU memory commands write unified memory", "[graphics][console][memory]")
{
    OpenEra::Core::Logger log;
    OpenEra::Kernel::StubRegistry stubs(log);
    OpenEra::Kernel::ShimRegistry shims;
    REQUIRE(OpenEra::Graphics::RegisterGraphicsShims(shims, &stubs));
    const auto resolved = shims.Resolve("d3d12_xs.dll", "D3D12XboxCreateDevice");
    REQUIRE(resolved.has_value());
    using CreateConsoleDevice = HRESULT WINAPI(IUnknown*, const void*, REFIID, void**);
    void* device = nullptr; // NOLINT(misc-const-correctness): written by the call.
    REQUIRE(OpenEra::Kernel::FromShimProc<CreateConsoleDevice>(resolved->Export->Proc)(
                nullptr, nullptr, __uuidof(ID3D12Device), &device) == S_OK);
    if (UnifiedMemory::Instance().Device() == nullptr)
    {
        SKIP("no Direct3D 12 device on this machine");
    }
    constexpr uint64_t kWords = 1024;
    auto* const memory = static_cast<uint32_t*>(UnifiedMemory::Instance().Allocate(nullptr, k64K, k64K, 0, false));
    REQUIRE(memory != nullptr);
    const auto base = std::bit_cast<uint64_t>(memory);
    const std::span words(memory, k64K / 4);

    using Method = void (*)();
    // NOLINTBEGIN(cppcoreguidelines-pro-bounds-pointer-arithmetic): vtable slots
    const auto slot = [](void* object, size_t index) { return (*static_cast<Method* const*>(object))[index]; };
    const D3D12_COMMAND_QUEUE_DESC queueDesc{};
    void* queue = nullptr;
    void* allocator = nullptr;
    void* list = nullptr;
    void* fence = nullptr;
    REQUIRE(OpenEra::Kernel::FromShimProc<HRESULT STDMETHODCALLTYPE(void*, const D3D12_COMMAND_QUEUE_DESC*, REFIID,
                                                                    void**)>(slot(device, 8))(
                device, &queueDesc, __uuidof(ID3D12CommandQueue), &queue) == S_OK);
    REQUIRE(OpenEra::Kernel::FromShimProc<HRESULT STDMETHODCALLTYPE(void*, D3D12_COMMAND_LIST_TYPE, REFIID, void**)>(
                slot(device, 9))(device, D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator),
                                 &allocator) == S_OK);
    const std::array<uint64_t, 2> direct{};
    REQUIRE(OpenEra::Kernel::FromShimProc<HRESULT STDMETHODCALLTYPE(void*, const std::array<uint64_t, 2>*, void*, void*,
                                                                    REFIID, void**)>(slot(device, 73))(
                device, &direct, allocator, nullptr, __uuidof(ID3D12GraphicsCommandList), &list) == S_OK);
    REQUIRE(OpenEra::Kernel::FromShimProc<HRESULT STDMETHODCALLTYPE(void*, UINT64, D3D12_FENCE_FLAGS, REFIID, void**)>(
                slot(device, 36))(device, 0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), &fence) == S_OK);

    // Fill a range, copy it within the same block, write a value and a timestamp.
    OpenEra::Kernel::FromShimProc<void STDMETHODCALLTYPE(void*, uint64_t, UINT64, UINT, UINT)>(slot(list, 63))(
        list, base, kWords * 4, 0xFEED'FACEU, 0);
    OpenEra::Kernel::FromShimProc<void STDMETHODCALLTYPE(void*, uint64_t, uint64_t, UINT64, UINT)>(slot(list, 62))(
        list, base + (kWords * 4), base, kWords * 4, 0);
    using Write64 = void STDMETHODCALLTYPE(void*, uint64_t, UINT64, UINT, UINT);
    OpenEra::Kernel::FromShimProc<Write64>(slot(list, 72))(list, base + (3 * kWords * 4), 0x1122'3344'5566'7788ULL, 0,
                                                           0);
    OpenEra::Kernel::FromShimProc<Write64>(slot(list, 72))(list, base + (3 * kWords * 4) + 8, 0, 0, 1);
    REQUIRE(OpenEra::Kernel::FromShimProc<HRESULT STDMETHODCALLTYPE(void*)>(slot(list, 9))(list) == S_OK);

    const std::array lists = {list};
    OpenEra::Kernel::FromShimProc<void STDMETHODCALLTYPE(void*, UINT, void* const*)>(slot(queue, 10))(queue, 1,
                                                                                                      lists.data());
    REQUIRE(OpenEra::Kernel::FromShimProc<HRESULT STDMETHODCALLTYPE(void*, void*, UINT64)>(slot(queue, 16))(
                queue, fence, 1) == S_OK);
    REQUIRE(OpenEra::Kernel::FromShimProc<HRESULT STDMETHODCALLTYPE(void*, UINT64, HANDLE)>(slot(fence, 9))(
                fence, 1, nullptr) == S_OK);

    CHECK(std::ranges::all_of(words.first(2 * kWords), [](uint32_t word) { return word == 0xFEED'FACEU; }));
    uint64_t value = 0;
    uint64_t stamp = 0;
    std::memcpy(&value, words.subspan(3 * kWords).data(), sizeof(value));
    std::memcpy(&stamp, words.subspan((3 * kWords) + 2).data(), sizeof(stamp));
    CHECK(value == 0x1122'3344'5566'7788ULL);
    CHECK(stamp != 0);
    for (void* const object : {list, allocator, fence, queue, device})
    {
        std::ignore = OpenEra::Kernel::FromShimProc<ULONG STDMETHODCALLTYPE(void*)>(slot(object, 2))(object);
    }
    // NOLINTEND(cppcoreguidelines-pro-bounds-pointer-arithmetic)
    int result = 0;
    CHECK(UnifiedMemory::Instance().Free(memory, 0, MEM_RELEASE, result));
}

TEST_CASE("Blocks larger than one heap are made of parts the CPU sees as one range", "[graphics][memory]")
{
    const auto device = WarpDevice();
    if (!device)
    {
        SKIP("no Direct3D 12 software adapter");
    }
    // Parts of 1 MiB stand in for the 2 GiB ones, so a 3.5 MiB block has four.
    constexpr uint64_t kPart = uint64_t{1} << 20;
    UnifiedMemory memory(kPart);
    REQUIRE(memory.AttachDevice(*device.Get()));
    constexpr uint64_t kSize = (3 * kPart) + (kPart / 2);
    // An address limit keeps it out of mapped heaps, as a block too large for one would be.
    auto* const block = static_cast<uint8_t*>(memory.Allocate(nullptr, kSize, k64K, uint64_t{1} << 40, false));
    REQUIRE(block != nullptr);
    const auto title = std::bit_cast<uint64_t>(block);
    CHECK(memory.Stats().Allocations == 1);
    CHECK(memory.Stats().Arenas == 4);

    // One CPU range, zero-filled and writable across the part boundaries.
    const std::span bytes(block, kSize);
    CHECK(std::ranges::all_of(bytes, [](uint8_t value) { return value == 0; }));
    std::ranges::fill(bytes, uint8_t{0x5A});
    MEMORY_BASIC_INFORMATION info{};
    REQUIRE(VirtualQuery(block + kPart - 1, &info, sizeof(info)) == sizeof(info));
    CHECK(info.State == MEM_COMMIT);

    // The GPU sees every part; resources are placed within a part, not across one.
    for (uint64_t offset = 0; offset < kSize; offset += kPart / 2)
    {
        REQUIRE(memory.Translate(title + offset).has_value());
        CHECK(memory.PoolOf(block + offset) == MemoryPool::System);
    }
    ComPtr<ID3D12Resource> placed;
    uint64_t at = 0;
    CHECK(SUCCEEDED(memory.CreatePlacedResource(title + (2 * kPart), Buffer(kPart), D3D12_RESOURCE_STATE_COMMON,
                                                nullptr, placed, at)));
    CHECK(*memory.Translate(title + (2 * kPart) + 0x10) == placed->GetGPUVirtualAddress() + at + 0x10);
    CHECK(FAILED(memory.CreatePlacedResource(title + kPart - k64K, Buffer(2 * k64K), D3D12_RESOURCE_STATE_COMMON,
                                             nullptr, placed, at)));
    placed.Reset();

    // Freed only as a whole, from its start; then every part goes.
    int result = 0;
    CHECK(memory.Free(block + kPart, 0, MEM_RELEASE, result));
    CHECK(result == FALSE);
    CHECK(memory.Free(block, 0, MEM_RELEASE, result));
    CHECK(result == TRUE);
    CHECK(memory.Stats().Allocations == 0);
    CHECK(memory.Stats().Arenas == 0);
    CHECK_FALSE(memory.Translate(title + (3 * kPart)).has_value());
    REQUIRE(VirtualQuery(block, &info, sizeof(info)) == sizeof(info));
    CHECK(info.State == MEM_FREE);
    CHECK(info.RegionSize >= kSize);
}

TEST_CASE("Unified memory is allocated and freed from many threads at once", "[graphics][memory]")
{
    const auto device = WarpDevice();
    if (!device)
    {
        SKIP("no Direct3D 12 software adapter");
    }
    UnifiedMemory memory;
    REQUIRE(memory.AttachDevice(*device.Get()));
    // Heaps are made and reused memory is cleared without the lock: every block still comes back zeroed and
    // the GPU still sees it.
    constexpr int kThreads = 8;
    constexpr int kRounds = 40;
    std::atomic<int> failures{0};
    std::vector<std::thread> threads;
    threads.reserve(kThreads);
    for (int thread = 0; thread < kThreads; ++thread)
    {
        threads.emplace_back(
            [&memory, &failures, thread]
            {
                for (int round = 0; round < kRounds; ++round)
                {
                    // Mostly blocks that share arenas, with one that needs a heap of its own now and then.
                    const uint64_t size = (round % 13 == 0) ? (20 * k64K * 16) : ((1 + ((thread + round) % 7)) * k64K);
                    const bool video = (round % 2) == 0;
                    auto* const block = static_cast<uint8_t*>(memory.Allocate(nullptr, size, k64K, 0, video));
                    if (block == nullptr)
                    {
                        ++failures;
                        continue;
                    }
                    const std::span bytes(block, size);
                    const bool zeroed = std::ranges::all_of(bytes, [](uint8_t value) { return value == 0; });
                    const bool visible = memory.Translate(std::bit_cast<uint64_t>(block) + size - 1).has_value();
                    std::ranges::fill(bytes, static_cast<uint8_t>(thread + 1));
                    int result = FALSE;
                    const bool freed = memory.Free(block, 0, MEM_RELEASE, result) && result == TRUE;
                    failures += zeroed && visible && freed ? 0 : 1;
                }
            });
    }
    for (auto& thread : threads)
    {
        thread.join();
    }
    CHECK(failures.load() == 0);
    CHECK(memory.Stats().Allocations == 0);
}

namespace
{
// The unified memory a test's physical pages report to: observers are plain functions.
UnifiedMemory*& PhysicalTarget() noexcept
{
    static UnifiedMemory* target = nullptr;
    return target;
}

OpenEra::Kernel::PhysicalMemory::GpuObserver ObserverFor(UnifiedMemory& memory)
{
    PhysicalTarget() = &memory;
    return {.SectionAdded = [](void* view, uint64_t bytes) noexcept { PhysicalTarget()->AddSection(view, bytes); },
            .SectionRemoved = [](void* view) noexcept { PhysicalTarget()->RemoveSection(view); },
            .Mapped = [](uint64_t address, uint64_t bytes, const void* backing) noexcept
            { PhysicalTarget()->MapPhysical(address, bytes, backing); }};
}
} // namespace

TEST_CASE("Physical pages are GPU-visible where they're mapped", "[graphics][memory]")
{
    using OpenEra::Kernel::PhysicalMemory;
    const auto device = WarpDevice();
    if (!device || !PhysicalMemory::Supported())
    {
        SKIP("no Direct3D 12 software adapter or placeholders");
    }
    // Declared first, so the pages' sections leave it before it goes.
    UnifiedMemory memory;
    REQUIRE(memory.AttachDevice(*device.Get()));
    PhysicalMemory physical;
    Copier copier(*device.Get());

    // A cluster mapped before the observer is set is replayed to it.
    std::array<uint64_t, PhysicalMemory::kClusterPages> pages{};
    REQUIRE(physical.Allocate(pages, true) == pages.size());
    auto* const base = static_cast<uint8_t*>(physical.Reserve(2 * k2M, k64K, false, 0));
    REQUIRE(base != nullptr);
    const auto title = std::bit_cast<uint64_t>(base);
    REQUIRE(physical.Map(base, pages.size(), pages));
    CHECK_FALSE(memory.Translate(title).has_value());
    physical.SetGpuObserver(ObserverFor(memory));
    REQUIRE(memory.Translate(title).has_value());
    CHECK(memory.Stats().PhysicalBytes == k2M);
    CHECK(memory.Stats().Allocations == 0);

    // Consecutive pages are one GPU range, so a buffer can be placed across them.
    CHECK(*memory.Translate(title + (5 * k64K) + 0x40) == *memory.Translate(title) + (5 * k64K) + 0x40);
    ComPtr<ID3D12Resource> placed;
    uint64_t offset = 0;
    REQUIRE(SUCCEEDED(
        memory.CreatePlacedResource(title, Buffer(k2M), D3D12_RESOURCE_STATE_COMMON, nullptr, placed, offset)));
    CHECK(placed->GetGPUVirtualAddress() + offset == *memory.Translate(title));

    // The GPU reads what the CPU wrote, across a page boundary.
    const std::span bytes(base, 2 * k2M);
    std::ranges::fill(bytes.subspan(k64K - 0x80, 0x100), uint8_t{0xA7});
    const auto readback = Committed(*device.Get(), D3D12_HEAP_TYPE_READBACK, 0x100, D3D12_RESOURCE_STATE_COPY_DEST);
    copier.Copy(*readback.Get(), 0, *placed.Get(), offset + k64K - 0x80, 0x100);
    void* seen = nullptr;
    REQUIRE(SUCCEEDED(readback->Map(0, nullptr, &seen)));
    CHECK(std::ranges::all_of(std::span(static_cast<const uint8_t*>(seen), 0x100),
                              [](uint8_t value) { return value == 0xA7; }));
    readback->Unmap(0, nullptr);

    // A page mapped a second time is the same memory: the GPU's write shows through both addresses.
    REQUIRE(physical.Map(bytes.subspan(k2M).data(), 1, std::span(pages).first(1)));
    REQUIRE(memory.Translate(title + k2M).has_value());
    const auto upload = Committed(*device.Get(), D3D12_HEAP_TYPE_UPLOAD, 0x100, D3D12_RESOURCE_STATE_GENERIC_READ);
    void* filled = nullptr;
    REQUIRE(SUCCEEDED(upload->Map(0, nullptr, &filled)));
    std::memset(filled, 0x5E, 0x100);
    upload->Unmap(0, nullptr);
    copier.Copy(*placed.Get(), offset, *upload.Get(), 0, 0x100);
    CHECK(bytes.front() == 0x5E);
    CHECK(bytes.subspan(k2M + 0xFF).front() == 0x5E);

    // Unmapping and releasing take the GPU's view away too.
    placed.Reset();
    REQUIRE(physical.Map(bytes.subspan(k2M).data(), 1, {}));
    CHECK_FALSE(memory.Translate(title + k2M).has_value());
    REQUIRE(physical.Release(base));
    CHECK_FALSE(memory.Translate(title).has_value());
    CHECK(memory.Stats().PhysicalBytes == 0);
    CHECK(physical.Free(pages));
}

namespace
{
// The unified memory a test's graphics memory shims use: hooks are plain functions.
UnifiedMemory*& GraphicsTarget() noexcept
{
    static UnifiedMemory* target = nullptr;
    return target;
}

void UseGraphicsMemory(UnifiedMemory* memory) noexcept
{
    GraphicsTarget() = memory;
    if (memory == nullptr)
    {
        OpenEra::Kernel::SetGraphicsMemory({});
        return;
    }
    OpenEra::Kernel::SetGraphicsMemory(
        {.Allocate = [](void* address, uint64_t size, uint64_t alignment, uint64_t limit, bool writeCombined) noexcept
         { return GraphicsTarget()->Allocate(address, size, alignment, limit, writeCombined); },
         .Free = [](void* address, uint64_t size, uint32_t freeType, int& result) noexcept
         { return GraphicsTarget()->Free(address, size, freeType, result); },
         .Commit = [](void* address, uint64_t size) noexcept { return GraphicsTarget()->Commit(address, size); }});
}

// Whether the GPU reads `bytes` of `value` at title address `title`.
bool GpuReads(UnifiedMemory& memory, ID3D12Device& device, uint64_t title, uint64_t bytes, uint8_t value)
{
    const auto buffer = memory.BufferAt(title, bytes);
    if (!buffer)
    {
        return false;
    }
    Copier copier(device);
    const auto readback = Committed(device, D3D12_HEAP_TYPE_READBACK, bytes, D3D12_RESOURCE_STATE_COPY_DEST);
    copier.Copy(*readback.Get(), 0, *buffer->Buffer.Get(), buffer->Offset, bytes);
    void* seen = nullptr;
    REQUIRE(SUCCEEDED(readback->Map(0, nullptr, &seen)));
    const bool same = std::ranges::all_of(std::span(static_cast<const uint8_t*>(seen), bytes),
                                          [value](uint8_t byte) { return byte == value; });
    readback->Unmap(0, nullptr);
    return same;
}
} // namespace

TEST_CASE("Graphics memory reserved and committed in separate calls is GPU-visible", "[graphics][memory]")
{
    const auto device = WarpDevice();
    if (!device)
    {
        SKIP("no Direct3D 12 software adapter");
    }
    OpenEra::Kernel::ShimRegistry shims;
    REQUIRE(OpenEra::Loader::RegisterLoaderShims(shims));
    const auto xmem = shims.Resolve("xmem.dll", "XMemVirtualAlloc");
    const auto free = shims.Resolve("kernel32.dll", "VirtualFree");
    const auto alloc = shims.Resolve("kernel32.dll", "VirtualAlloc");
    REQUIRE((xmem && free && alloc));
    auto* const virtualAlloc =
        OpenEra::Kernel::FromShimProc<LPVOID WINAPI(LPVOID, SIZE_T, DWORD, ULONG64, DWORD)>(xmem->Export->Proc);
    auto* const virtualFree = OpenEra::Kernel::FromShimProc<BOOL WINAPI(LPVOID, SIZE_T, DWORD)>(free->Export->Proc);
    auto* const plainAlloc =
        OpenEra::Kernel::FromShimProc<LPVOID WINAPI(LPVOID, SIZE_T, DWORD, DWORD)>(alloc->Export->Proc);
    UnifiedMemory memory;
    REQUIRE(memory.AttachDevice(*device.Get()));
    UseGraphicsMemory(&memory);

    // As a retail title reserves its graphics memory: 64 KiB pages, reserved only, GPU read-write.
    constexpr uint64_t kReserved = uint64_t{64} << 20;
    auto* const base = static_cast<uint8_t*>(virtualAlloc(nullptr, kReserved, 0x2040'2000, 0x2, 0x2004));
    REQUIRE(base != nullptr);
    const auto title = std::bit_cast<uint64_t>(base);
    CHECK(title % k64K == 0);
    CHECK_FALSE(memory.Translate(title).has_value());

    // Two commits, the second through VirtualAlloc and not on a page boundary, each get GPU addresses.
    REQUIRE(virtualAlloc(base, 4 * k64K, MEM_COMMIT, 0x2, 0x2004) == base);
    const uint64_t second = 16 * k64K;
    REQUIRE(plainAlloc(base + second + 0x100, k2M, MEM_COMMIT, PAGE_READWRITE) == base + second + 0x100);
    REQUIRE(memory.Translate(title).has_value());
    REQUIRE(memory.Translate(title + second + k2M + 0x100 - 1).has_value());
    CHECK_FALSE(memory.Translate(title + (4 * k64K)).has_value());
    CHECK(memory.Stats().Allocations == 2);
    std::memset(base, 0x3C, 4 * k64K);
    std::memset(base + second, 0xC3, k2M);
    CHECK(GpuReads(memory, *device.Get(), title, 4 * k64K, 0x3C));
    CHECK(GpuReads(memory, *device.Get(), title + second + 0x1000, 0x1000, 0xC3));

    // A commit across committed and uncommitted pages commits the rest and keeps what's there.
    REQUIRE(virtualAlloc(base + (2 * k64K), 8 * k64K, MEM_COMMIT, 0x2, 0x2004) == base + (2 * k64K));
    CHECK(base[(2 * k64K) + 5] == 0x3C);
    CHECK(base[(9 * k64K) + 5] == 0);
    CHECK(memory.Translate(title + (9 * k64K)).has_value());

    // Part of a block decommitted is cleared when it's committed again; a whole block goes.
    REQUIRE(virtualFree(base + 0x1000, 0x1000, MEM_DECOMMIT) != FALSE);
    REQUIRE(virtualAlloc(base + 0x1000, 0x1000, MEM_COMMIT, 0x2, 0x2004) == base + 0x1000);
    CHECK(base[0x1000] == 0);
    CHECK(base[0] == 0x3C);
    REQUIRE(virtualFree(base + second, k2M + k64K, MEM_DECOMMIT) != FALSE);
    CHECK_FALSE(memory.Translate(title + second).has_value());
    MEMORY_BASIC_INFORMATION info{};
    REQUIRE(VirtualQuery(base + second, &info, sizeof(info)) != 0);
    CHECK(info.State == MEM_RESERVE);
    REQUIRE(virtualAlloc(base + second, k64K, MEM_COMMIT, 0x2, 0x2004) == base + second);
    CHECK(base[second] == 0);
    CHECK(GpuReads(memory, *device.Get(), title + second, k64K, 0));

    // Only the whole reservation is released, and its memory goes with it.
    CHECK(virtualFree(base + k64K, 0, MEM_RELEASE) == FALSE);
    REQUIRE(virtualFree(base, 0, MEM_RELEASE) != FALSE);
    CHECK_FALSE(memory.Translate(title).has_value());
    CHECK(memory.Stats().Allocations == 0);
    REQUIRE(VirtualQuery(base, &info, sizeof(info)) != 0);
    CHECK(info.State == MEM_FREE);
    CHECK(info.RegionSize >= kReserved);

    // With large pages, commits are in whole 2 MiB pages.
    auto* const large = static_cast<uint8_t*>(virtualAlloc(nullptr, 2 * k2M, 0x2000'2000, 0x2, 0x2004));
    REQUIRE(large != nullptr);
    CHECK(std::bit_cast<uint64_t>(large) % k2M == 0);
    REQUIRE(virtualAlloc(large + k2M + 0x1000, 0x1000, MEM_COMMIT, 0x2, 0x2004) != nullptr);
    CHECK(memory.Translate(std::bit_cast<uint64_t>(large) + k2M).has_value());
    CHECK(memory.Translate(std::bit_cast<uint64_t>(large) + (2 * k2M) - 1).has_value());
    CHECK_FALSE(memory.Translate(std::bit_cast<uint64_t>(large)).has_value());
    CHECK(virtualAlloc(large + (2 * k2M), 0x1000, MEM_COMMIT, 0x2, 0x2004) == nullptr);
    REQUIRE(virtualFree(large, 0, MEM_RELEASE) != FALSE);

    // A commit with no address reserves too, as a retail title's does.
    void* const committed = virtualAlloc(nullptr, k64K, 0x2040'1000, 0x283, 0x4'2404);
    REQUIRE(committed != nullptr);
    CHECK(memory.Translate(std::bit_cast<uint64_t>(committed)).has_value());
    CHECK(virtualFree(committed, 0, MEM_RELEASE) != FALSE);
    UseGraphicsMemory(nullptr);
}

TEST_CASE("Physical pages mapped into a title's own graphics placeholder are one GPU range", "[graphics][memory]")
{
    using OpenEra::Kernel::PhysicalMemory;
    const auto device = WarpDevice();
    if (!device || !PhysicalMemory::Supported())
    {
        SKIP("no Direct3D 12 software adapter or placeholders");
    }
    UnifiedMemory memory;
    REQUIRE(memory.AttachDevice(*device.Get()));
    PhysicalMemory physical;
    physical.SetGpuObserver(ObserverFor(memory));

    // As a retail title does for its descriptor memory: a graphics placeholder of its own, split into pieces, with
    // pages mapped into each piece in an order of their own.
    using VirtualAlloc2Function = PVOID WINAPI(HANDLE, PVOID, SIZE_T, ULONG, ULONG, MEM_EXTENDED_PARAMETER*, ULONG);
    auto* const virtualAlloc2 = std::bit_cast<VirtualAlloc2Function*>(
        std::bit_cast<uintptr_t>(GetProcAddress(GetModuleHandleW(L"kernelbase.dll"), "VirtualAlloc2")));
    REQUIRE(virtualAlloc2 != nullptr);
    constexpr uint64_t kPieces = 3;
    constexpr uint64_t kPiecePages = 4;
    constexpr uint64_t kPiece = kPiecePages * k64K;
    auto* const base =
        static_cast<uint8_t*>(virtualAlloc2(GetCurrentProcess(), nullptr, (kPieces + 1) * kPiece,
                                            MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS, nullptr, 0));
    REQUIRE(base != nullptr);
    physical.AddGraphicsPlaceholder(base, (kPieces + 1) * kPiece);
    for (uint64_t piece = 0; piece < kPieces; ++piece)
    {
        REQUIRE(VirtualFree(base + (piece * kPiece), kPiece, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER) != FALSE);
    }
    std::array<uint64_t, kPieces * kPiecePages> pages{};
    REQUIRE(physical.Allocate(pages, false) == pages.size());

    // A page written where it was mapped before keeps what it holds.
    auto* const elsewhere = static_cast<uint8_t*>(physical.Reserve(k64K, k64K, false, 0));
    REQUIRE(elsewhere != nullptr);
    REQUIRE(physical.Map(elsewhere, 1, std::span(pages).last(1)));
    std::memset(elsewhere, 0x4B, k64K);
    REQUIRE(physical.Map(elsewhere, 1, {}));

    // The last piece gets the first pages, the first the last.
    for (uint64_t piece = 0; piece < kPieces; ++piece)
    {
        const auto run = std::span(pages).subspan((kPieces - 1 - piece) * kPiecePages, kPiecePages);
        REQUIRE(physical.Map(base + (piece * kPiece), kPiecePages, run));
    }
    CHECK(base[kPiece - 1] == 0x4B);
    const auto title = std::bit_cast<uint64_t>(base);
    REQUIRE(memory.Translate(title).has_value());
    CHECK(*memory.Translate(title + (2 * kPiece)) == *memory.Translate(title) + (2 * kPiece));

    // A buffer across the pieces reads on the GPU what the CPU wrote.
    ComPtr<ID3D12Resource> placed;
    uint64_t offset = 0;
    REQUIRE(SUCCEEDED(memory.CreatePlacedResource(title, Buffer(kPieces * kPiece), D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                  placed, offset)));
    std::memset(base + kPiece - 0x80, 0x6D, 0x100);
    std::memset(base + (2 * kPiece) - 0x80, 0x6D, 0x100);
    Copier copier(*device.Get());
    const auto readback = Committed(*device.Get(), D3D12_HEAP_TYPE_READBACK, 0x100, D3D12_RESOURCE_STATE_COPY_DEST);
    for (const uint64_t at : {kPiece - 0x80, (2 * kPiece) - 0x80})
    {
        copier.Copy(*readback.Get(), 0, *placed.Get(), offset + at, 0x100);
        void* seen = nullptr;
        REQUIRE(SUCCEEDED(readback->Map(0, nullptr, &seen)));
        CHECK(std::ranges::all_of(std::span(static_cast<const uint8_t*>(seen), 0x100),
                                  [](uint8_t value) { return value == 0x6D; }));
        readback->Unmap(0, nullptr);
    }
    REQUIRE(memory.BufferAt(title + 0x40, (kPieces * kPiece) - 0x80).has_value());

    // Pages mapped again elsewhere are the same memory.
    REQUIRE(physical.Map(elsewhere, 1, std::span(pages).first(1)));
    CHECK(elsewhere[0x40] == base[(2 * kPiece) + 0x40]);
    base[(2 * kPiece) + 0x40] = 0x19;
    CHECK(elsewhere[0x40] == 0x19);

    // Once the title frees the whole placeholder, the pages keep what they hold.
    placed.Reset();
    for (uint64_t piece = 0; piece < kPieces; ++piece)
    {
        REQUIRE(physical.Release(base + (piece * kPiece)));
    }
    CHECK(VirtualFree(base + (kPieces * kPiece), 0, MEM_RELEASE) != FALSE);
    REQUIRE(physical.Release(elsewhere));
    auto* const again = static_cast<uint8_t*>(physical.Reserve(k64K, k64K, false, 0));
    REQUIRE(again != nullptr);
    REQUIRE(physical.Map(again, 1, std::span(pages).last(1)));
    CHECK(again[k64K - 0x81] == 0x4B);
    CHECK(again[k64K - 0x80] == 0x6D);
    REQUIRE(physical.Release(again));
    CHECK(memory.Stats().PhysicalBytes == 0);
    CHECK(physical.Free(pages));
}
