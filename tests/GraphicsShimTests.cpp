// Runs against the machine's real DXGI adapters, whatever they are (on CI only
// the software adapter), comparing the shims with SelectAdapter's choice.
#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstdint>
#include <cstring>
#include <memory>
#include <optional>
#include <span>
#include <string_view>
#include <tuple>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include "Core/Logger.h"
#include "Graphics/AdapterSelection.h"
#include "Graphics/DeviceDiagnostics.h"
#include "Graphics/DxgiFactory.h"
#include "Graphics/DxilContainer.h"
#include "Graphics/GraphicsShims.h"
#include "Graphics/ShaderCache.h"
#include "Graphics/ShaderCompiler.h"
#include "Graphics/UnifiedMemory.h"
#include "Kernel/MemoryShims.h"
#include "Kernel/ShimModule.h"
#include "Kernel/StubRegistry.h"
#include "Support/Rdna2Assembler.h"
#include "Support/TempFolder.h"

using namespace OpenEra::Graphics;
using Microsoft::WRL::ComPtr;
using OpenEra::Kernel::FromShimProc;
using OpenEra::Kernel::ShimRegistry;

namespace
{
using CreateFactory2Function = HRESULT WINAPI(UINT, REFIID, void**);
using CreateDeviceFunction = HRESULT WINAPI(IUnknown*, D3D_FEATURE_LEVEL, REFIID, void**);

template <typename Function>
Function* Shim(const ShimRegistry& shims, std::string_view module, std::string_view symbol)
{
    const auto resolved = shims.Resolve(module, symbol);
    REQUIRE(resolved.has_value());
    return FromShimProc<Function>(resolved->Export->Proc);
}

uint64_t LuidOf(IDXGIAdapter1& adapter)
{
    DXGI_ADAPTER_DESC1 desc{};
    REQUIRE(SUCCEEDED(adapter.GetDesc1(&desc)));
    return std::bit_cast<uint64_t>(desc.AdapterLuid);
}

// What SelectAdapter picks from the real adapters, with the default preference.
std::optional<uint64_t> ExpectedLuid()
{
    ComPtr<IDXGIFactory1> factory;
    REQUIRE(SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))));
    const auto adapters = DescribeAdapters(*factory.Get());
    const auto chosen = SelectAdapter(adapters, {});
    return chosen ? std::optional(adapters.at(*chosen).Luid) : std::nullopt;
}

class GraphicsFixture
{
public:
    GraphicsFixture()
    {
        SetGpuPreference({});
        REQUIRE(RegisterGraphicsShims(m_shims));
    }

    [[nodiscard]] const ShimRegistry& Shims() const noexcept { return m_shims; }

private:
    ShimRegistry m_shims;
};
} // namespace

TEST_CASE("Shimmed DXGI factories list the preferred GPU first", "[graphics][dxgi]")
{
    const GraphicsFixture fixture;
    auto* const create = Shim<CreateFactory2Function>(fixture.Shims(), "dxgi.dll", "CreateDXGIFactory2");

    ComPtr<IDXGIFactory1> factory;
    REQUIRE(SUCCEEDED(create(0, IID_PPV_ARGS(&factory))));
    const auto expected = ExpectedLuid();
    ComPtr<IDXGIAdapter1> first;
    if (!expected)
    {
        CHECK(factory->EnumAdapters1(0, &first) == DXGI_ERROR_NOT_FOUND);
        return;
    }
    REQUIRE(SUCCEEDED(factory->EnumAdapters1(0, &first)));
    CHECK(LuidOf(*first.Get()) == *expected);

    // The same adapters, each exactly once.
    ComPtr<IDXGIFactory1> real;
    REQUIRE(SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&real))));
    const auto realAdapters = DescribeAdapters(*real.Get());
    const auto wrappedAdapters = DescribeAdapters(*factory.Get());
    REQUIRE(wrappedAdapters.size() == realAdapters.size());
    for (const auto& adapter : realAdapters)
    {
        CHECK(std::ranges::count_if(wrappedAdapters, [&adapter](const AdapterInfo& wrapped)
                                    { return wrapped.Luid == adapter.Luid; }) == 1);
    }

    // DXGI_GPU_PREFERENCE_UNSPECIFIED follows the same order.
    ComPtr<IDXGIFactory6> factory6;
    REQUIRE(SUCCEEDED(factory.As(&factory6)));
    ComPtr<IDXGIAdapter1> unspecified;
    REQUIRE(SUCCEEDED(
        factory6->EnumAdapterByGpuPreference(0, DXGI_GPU_PREFERENCE_UNSPECIFIED, IID_PPV_ARGS(&unspecified))));
    CHECK(LuidOf(*unspecified.Get()) == *expected);
}

TEST_CASE("Shimmed DXGI factories keep COM identity and reference counts", "[graphics][dxgi]")
{
    const GraphicsFixture fixture;
    auto* const create = Shim<CreateFactory2Function>(fixture.Shims(), "dxgi.dll", "CreateDXGIFactory2");

    ComPtr<IDXGIFactory2> factory;
    REQUIRE(SUCCEEDED(create(0, IID_PPV_ARGS(&factory))));
    ComPtr<IUnknown> unknownA;
    ComPtr<IUnknown> unknownB;
    ComPtr<IDXGIFactory4> factory4;
    REQUIRE(SUCCEEDED(factory.As(&unknownA)));
    REQUIRE(SUCCEEDED(factory.As(&factory4)));
    REQUIRE(SUCCEEDED(factory4.As(&unknownB)));
    CHECK(unknownA.Get() == unknownB.Get());

    factory->AddRef();
    CHECK(factory->Release() >= 1);
    void* nothing = nullptr;
    CHECK(factory->QueryInterface(__uuidof(ID3D12Device), &nothing) == E_NOINTERFACE);
    CHECK(nothing == nullptr);
}

TEST_CASE("D3D12CreateDevice without an adapter uses the preferred GPU", "[graphics][d3d12]")
{
    const GraphicsFixture fixture;
    auto* const create = Shim<CreateDeviceFunction>(fixture.Shims(), "d3d12.dll", "D3D12CreateDevice");
    const auto expected = ExpectedLuid();
    if (!expected)
    {
        SKIP("no DXGI adapters");
    }
    ComPtr<ID3D12Device> device;
    if (FAILED(create(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device))))
    {
        SKIP("the preferred adapter has no Direct3D 12 driver");
    }
    CHECK(std::bit_cast<uint64_t>(device->GetAdapterLuid()) == *expected);
}

TEST_CASE("The console device is a recording stand-in", "[graphics][console]")
{
    OpenEra::Core::Logger log;
    OpenEra::Kernel::StubRegistry stubs(log);
    ShimRegistry shims;
    REQUIRE(RegisterGraphicsShims(shims, &stubs));
    using CreateConsoleDevice = HRESULT WINAPI(IUnknown*, const void*, REFIID, void**);
    auto* const create = Shim<CreateConsoleDevice>(shims, "d3d12_xs.dll", "D3D12XboxCreateDevice");
    CHECK(Shim<CreateConsoleDevice>(shims, "d3d12_x.dll", "D3D12XboxCreateDevice") == create);

    void* raw = nullptr;
    REQUIRE(create(nullptr, nullptr, __uuidof(ID3D12Device), &raw) == S_OK);
    REQUIRE(raw != nullptr);
    auto* const device = static_cast<IUnknown*>(raw);

    // Unconfirmed slots record themselves and fail cleanly.
    using Slot = HRESULT(STDMETHODCALLTYPE*)(void*, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
    const auto* const vtable = *static_cast<Slot* const*>(raw);
    CHECK(vtable[100](raw, 1, 2, 3, 4, 5) == E_NOTIMPL); // NOLINT(cppcoreguidelines-pro-bounds-pointer-arithmetic)
    CHECK(vtable[100](raw, 0, 0, 0, 0, 0) == E_NOTIMPL); // NOLINT(cppcoreguidelines-pro-bounds-pointer-arithmetic)
    CHECK(vtable[255](raw, 0, 0, 0, 0, 0) == E_NOTIMPL); // NOLINT(cppcoreguidelines-pro-bounds-pointer-arithmetic)
    using OpenEra::Kernel::StubKind;
    CHECK(stubs.GetHitCount(StubKind::Win32Import, "d3d12_xs.dll", "device::slot100") == 2);
    CHECK(stubs.GetHitCount(StubKind::Win32Import, "d3d12_xs.dll", "device::slot255") == 1);
    CHECK(stubs.GetHitCount(StubKind::Win32Import, "d3d12_xs.dll",
                            "D3D12XboxCreateDevice {189819F1-1DB6-4B57-BE54-1821339B85F7}") == 1);

    // COM identity and reference counting.
    void* again = nullptr;
    REQUIRE(device->QueryInterface(__uuidof(ID3D12Device), &again) == S_OK);
    CHECK(again == raw);
    CHECK(stubs.GetHitCount(StubKind::Win32Import, "d3d12_xs.dll",
                            "device::QueryInterface {189819F1-1DB6-4B57-BE54-1821339B85F7}") == 1);
    CHECK(device->QueryInterface(__uuidof(ID3D12Device), nullptr) == E_POINTER);
    CHECK(device->AddRef() == 3);
    CHECK(device->Release() == 2);
    CHECK(device->Release() == 1);
    CHECK(device->Release() == 0); // Freed.
}

TEST_CASE("Confirmed console device slots forward to a desktop device", "[graphics][console]")
{
    OpenEra::Core::Logger log;
    OpenEra::Kernel::StubRegistry stubs(log);
    ShimRegistry shims;
    REQUIRE(RegisterGraphicsShims(shims, &stubs));
    using CreateConsoleDevice = HRESULT WINAPI(IUnknown*, const void*, REFIID, void**);
    auto* const create = Shim<CreateConsoleDevice>(shims, "d3d12_xs.dll", "D3D12XboxCreateDevice");
    void* device = nullptr;
    REQUIRE(create(nullptr, nullptr, __uuidof(ID3D12Device), &device) == S_OK);
    using OpenEra::Kernel::StubKind;
    if (stubs.GetHitCount(StubKind::Win32Import, "d3d12_xs.dll",
                          "D3D12XboxCreateDevice {189819F1-1DB6-4B57-BE54-1821339B85F7}") == 0)
    {
        FAIL("device creation wasn't recorded");
    }
    // The slots the console device was observed to use, called the way titles call them.
    using Method = void (*)();
    const auto* const vtable = *static_cast<Method* const*>(device);
    const auto slot =
        [vtable]<typename Function>(size_t index) // NOLINT(cppcoreguidelines-pro-bounds-pointer-arithmetic)
    { return OpenEra::Kernel::FromShimProc<Function>(vtable[index]); };

    const D3D12_COMMAND_QUEUE_DESC queueDesc{};
    void* queue = nullptr;
    const HRESULT queueResult =
        slot.operator()<HRESULT STDMETHODCALLTYPE(void*, const D3D12_COMMAND_QUEUE_DESC*, REFIID, void**)>(8)(
            device, &queueDesc, __uuidof(ID3D12CommandQueue), &queue);
    if (queueResult == E_NOTIMPL)
    {
        SKIP("no Direct3D 12 device on this machine");
    }
    REQUIRE(queueResult == S_OK);

    void* allocator = nullptr;
    REQUIRE(slot.operator()<HRESULT STDMETHODCALLTYPE(void*, D3D12_COMMAND_LIST_TYPE, REFIID, void**)>(9)(
                device, D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator), &allocator) == S_OK);

    // The console CreateCommandList: (type, flags, node mask, barrier batch size). Types the desktop
    // doesn't have are refused; the flags and node mask a retail title passes are taken.
    const std::array<uint64_t, 2> zeros{};
    const std::array<uint64_t, 2> other{5, 0};
    const std::array<uint64_t, 2> retail{uint64_t{2} << 32, 1};
    using CreateList = HRESULT STDMETHODCALLTYPE(void*, const std::array<uint64_t, 2>*, void*, void*, REFIID, void**);
    void* list = nullptr;
    CHECK(slot.operator()<CreateList>(73)(device, &other, allocator, nullptr, __uuidof(ID3D12GraphicsCommandList),
                                          &list) == E_NOTIMPL);
    REQUIRE(slot.operator()<CreateList>(73)(device, &retail, allocator, nullptr, __uuidof(ID3D12GraphicsCommandList),
                                            &list) == S_OK);
    CHECK(OpenEra::Kernel::FromShimProc<ULONG STDMETHODCALLTYPE(void*)>((*static_cast<Method* const*>(list))[2])(
              list) == 0);
    REQUIRE(slot.operator()<CreateList>(73)(device, &zeros, allocator, nullptr, __uuidof(ID3D12GraphicsCommandList),
                                            &list) == S_OK);
    const auto* const listVtable = *static_cast<Method* const*>(list);
    CHECK(OpenEra::Kernel::FromShimProc<HRESULT STDMETHODCALLTYPE(void*)>(listVtable[9])(list) ==
          S_OK); // NOLINT(cppcoreguidelines-pro-bounds-pointer-arithmetic): Close

    // A compute list: type 2 in the block, on a compute allocator.
    void* computeAllocator = nullptr; // NOLINT(misc-const-correctness): written by the call.
    REQUIRE(slot.operator()<HRESULT STDMETHODCALLTYPE(void*, D3D12_COMMAND_LIST_TYPE, REFIID, void**)>(9)(
                device, D3D12_COMMAND_LIST_TYPE_COMPUTE, __uuidof(ID3D12CommandAllocator), &computeAllocator) == S_OK);
    const std::array<uint64_t, 2> compute{D3D12_COMMAND_LIST_TYPE_COMPUTE, 0};
    void* computeList = nullptr; // NOLINT(misc-const-correctness): written by the call.
    REQUIRE(slot.operator()<CreateList>(73)(device, &compute, computeAllocator, nullptr,
                                            __uuidof(ID3D12GraphicsCommandList), &computeList) == S_OK);
    const auto* const computeVtable = *static_cast<Method* const*>(computeList);
    CHECK(OpenEra::Kernel::FromShimProc<HRESULT STDMETHODCALLTYPE(void*)>(computeVtable[9])(computeList) ==
          S_OK); // NOLINT(cppcoreguidelines-pro-bounds-pointer-arithmetic): Close

    void* fence = nullptr;
    REQUIRE(slot.operator()<HRESULT STDMETHODCALLTYPE(void*, UINT64, D3D12_FENCE_FLAGS, REFIID, void**)>(36)(
                device, 0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), &fence) == S_OK);

    const D3D12_DESCRIPTOR_HEAP_DESC heapDesc{.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV,
                                              .NumDescriptors = 2,
                                              .Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE,
                                              .NodeMask = 0};
    void* heap = nullptr;
    REQUIRE(slot.operator()<HRESULT STDMETHODCALLTYPE(void*, const D3D12_DESCRIPTOR_HEAP_DESC*, REFIID, void**)>(14)(
                device, &heapDesc, __uuidof(ID3D12DescriptorHeap), &heap) == S_OK);
    CHECK(slot.operator()<UINT STDMETHODCALLTYPE(void*, D3D12_DESCRIPTOR_HEAP_TYPE)>(15)(
              device, D3D12_DESCRIPTOR_HEAP_TYPE_RTV) > 0);

    // A console back buffer: display heap flag and the console-only initial state 0x100000, which is
    // recorded and created as COMMON.
    const D3D12_HEAP_PROPERTIES heapProperties{.Type = D3D12_HEAP_TYPE_DEFAULT,
                                               .CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
                                               .MemoryPoolPreference = D3D12_MEMORY_POOL_UNKNOWN,
                                               .CreationNodeMask = 0,
                                               .VisibleNodeMask = 0};
    const D3D12_RESOURCE_DESC bufferDesc{.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D,
                                         .Alignment = 0,
                                         .Width = 64,
                                         .Height = 64,
                                         .DepthOrArraySize = 1,
                                         .MipLevels = 1,
                                         .Format = DXGI_FORMAT_B8G8R8A8_UNORM,
                                         .SampleDesc = {.Count = 1, .Quality = 0},
                                         .Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN,
                                         .Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};
    D3D12_CLEAR_VALUE clearValue{};
    clearValue.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    void* backBuffer = nullptr;
    using CreateResource =
        HRESULT STDMETHODCALLTYPE(void*, const D3D12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS, const D3D12_RESOURCE_DESC*,
                                  D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE*, REFIID, void**);
    REQUIRE(slot.operator()<CreateResource>(27)(device, &heapProperties, D3D12_HEAP_FLAG_ALLOW_DISPLAY, &bufferDesc,
                                                std::bit_cast<D3D12_RESOURCE_STATES>(0x0010'0000), &clearValue,
                                                __uuidof(ID3D12Resource), &backBuffer) == S_OK);
    CHECK(stubs.GetHitCount(StubKind::Win32Import, "d3d12_xs.dll", "device::CreateCommittedResource state 0x100000") ==
          1);
    REQUIRE(backBuffer != nullptr);

    // heap slot 9 returns the handle in the return register; device slot 20 then creates a view there.
    const auto* const heapVtable = *static_cast<Method* const*>(heap);
    const uint64_t start = OpenEra::Kernel::FromShimProc<uint64_t STDMETHODCALLTYPE(void*)>(heapVtable[9])(
        heap); // NOLINT(cppcoreguidelines-pro-bounds-pointer-arithmetic)
    CHECK(start != 0);
    using CreateView = void STDMETHODCALLTYPE(void*, void*, const void*, D3D12_CPU_DESCRIPTOR_HANDLE);
    slot.operator()<CreateView>(20)(device, backBuffer, nullptr, D3D12_CPU_DESCRIPTOR_HANDLE{.ptr = start});

    // device slot 16: a root signature serialized by the desktop runtime, as a title's own blob would be.
    const D3D12_ROOT_SIGNATURE_DESC rootDesc{.NumParameters = 0,
                                             .pParameters = nullptr,
                                             .NumStaticSamplers = 0,
                                             .pStaticSamplers = nullptr,
                                             .Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE};
    ComPtr<ID3DBlob> serialized;
    REQUIRE(SUCCEEDED(D3D12SerializeRootSignature(&rootDesc, D3D_ROOT_SIGNATURE_VERSION_1, &serialized, nullptr)));
    void* rootSignature = nullptr;
    using CreateRoot = HRESULT STDMETHODCALLTYPE(void*, UINT, const void*, SIZE_T, REFIID, void**);
    REQUIRE(slot.operator()<CreateRoot>(16)(device, 0, serialized->GetBufferPointer(), serialized->GetBufferSize(),
                                            __uuidof(ID3D12RootSignature), &rootSignature) == S_OK);
    CHECK(slot.operator()<CreateRoot>(16)(device, 0, serialized->GetBufferPointer(), 4, __uuidof(ID3D12RootSignature),
                                          &rootSignature) != S_OK); // A truncated blob is refused and recorded.
    CHECK(stubs.GetHitCount(StubKind::Win32Import, "d3d12_xs.dll", "device::CreateRootSignature 0x80070057") == 1);
    REQUIRE(rootSignature == nullptr);
    REQUIRE(slot.operator()<CreateRoot>(16)(device, 0, serialized->GetBufferPointer(), serialized->GetBufferSize(),
                                            __uuidof(ID3D12RootSignature), &rootSignature) == S_OK);
    CHECK(static_cast<IUnknown*>(rootSignature)->Release() == 0);

    // resource slot 8: Map, on an upload buffer.
    const D3D12_HEAP_PROPERTIES uploadHeap{.Type = D3D12_HEAP_TYPE_UPLOAD,
                                           .CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
                                           .MemoryPoolPreference = D3D12_MEMORY_POOL_UNKNOWN,
                                           .CreationNodeMask = 0,
                                           .VisibleNodeMask = 0};
    const D3D12_RESOURCE_DESC uploadDesc{.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER,
                                         .Alignment = 0,
                                         .Width = 256,
                                         .Height = 1,
                                         .DepthOrArraySize = 1,
                                         .MipLevels = 1,
                                         .Format = DXGI_FORMAT_UNKNOWN,
                                         .SampleDesc = {.Count = 1, .Quality = 0},
                                         .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                                         .Flags = D3D12_RESOURCE_FLAG_NONE};
    void* upload = nullptr;
    REQUIRE(slot.operator()<CreateResource>(27)(device, &uploadHeap, D3D12_HEAP_FLAG_NONE, &uploadDesc,
                                                D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, __uuidof(ID3D12Resource),
                                                &upload) == S_OK);
    const auto* const uploadVtable = *static_cast<Method* const*>(upload);
    void* mapped = nullptr;
    CHECK(OpenEra::Kernel::FromShimProc<HRESULT STDMETHODCALLTYPE(void*, UINT, const D3D12_RANGE*, void**)>(
              uploadVtable[8])(upload, 0, nullptr, &mapped) ==
          S_OK); // NOLINT(cppcoreguidelines-pro-bounds-pointer-arithmetic)
    CHECK(mapped != nullptr);
    CHECK(static_cast<IUnknown*>(upload)->Release() == 0);

    // A frame, in the order the title records it: allocator slot 8 and list slot 10 reset, list slot 26
    // barriers (from and back to the console display state), slot 52 clear, slot 9 close; then queue
    // slot 10 executes, slot 32 presents and slot 16 signals, and fence slots 9 and 8 wait for it.
    const auto* const allocatorVtable = *static_cast<Method* const*>(allocator);
    const auto* const queueVtable = *static_cast<Method* const*>(queue);
    const auto* const fenceVtable = *static_cast<Method* const*>(fence);
    const auto method = []<typename Function>(const Method* table,
                                              size_t index) // NOLINT(cppcoreguidelines-pro-bounds-pointer-arithmetic)
    { return OpenEra::Kernel::FromShimProc<Function>(table[index]); };
    CHECK(method.operator()<HRESULT STDMETHODCALLTYPE(void*)>(allocatorVtable, 8)(allocator) == S_OK);
    CHECK(method.operator()<HRESULT STDMETHODCALLTYPE(void*, void*, void*)>(listVtable, 10)(list, allocator, nullptr) ==
          S_OK);
    constexpr auto kConsoleDisplay = std::bit_cast<D3D12_RESOURCE_STATES>(0x0010'0000);
    const auto barrier = [backBuffer](D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after)
    {
        D3D12_RESOURCE_BARRIER result{};
        result.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        result.Transition.pResource = static_cast<ID3D12Resource*>(backBuffer);
        result.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        result.Transition.StateBefore = before;
        result.Transition.StateAfter = after;
        return result;
    };
    using Barrier = void STDMETHODCALLTYPE(void*, UINT, const D3D12_RESOURCE_BARRIER*);
    const D3D12_RESOURCE_BARRIER toTarget = barrier(kConsoleDisplay, D3D12_RESOURCE_STATE_RENDER_TARGET);
    method.operator()<Barrier>(listVtable, 26)(list, 1, &toTarget);
    const std::array<FLOAT, 4> black = {0.0F, 0.0F, 0.0F, 1.0F};
    method
        .operator()<void STDMETHODCALLTYPE(void*, D3D12_CPU_DESCRIPTOR_HANDLE, const FLOAT*, UINT, const D3D12_RECT*)>(
            listVtable, 52)(list, D3D12_CPU_DESCRIPTOR_HANDLE{.ptr = start}, black.data(), 0, nullptr);
    const D3D12_RESOURCE_BARRIER toDisplay = barrier(D3D12_RESOURCE_STATE_RENDER_TARGET, kConsoleDisplay);
    method.operator()<Barrier>(listVtable, 26)(list, 1, &toDisplay);
    REQUIRE(method.operator()<HRESULT STDMETHODCALLTYPE(void*)>(listVtable, 9)(list) == S_OK);
    const std::array<void*, 1> lists = {list};
    method.operator()<void STDMETHODCALLTYPE(void*, UINT, void* const*)>(queueVtable, 10)(queue, 1, lists.data());
    // There's no window in a test, so the present is recorded and skipped.
    using Present = HRESULT STDMETHODCALLTYPE(void*, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
    CHECK(method.operator()<Present>(queueVtable, 32)(queue, 1, 0, 0, 0, 1) == S_OK);
    CHECK(stubs.GetHitCount(StubKind::Win32Import, "d3d12_xs.dll", "queue::present") == 1);
    REQUIRE(method.operator()<HRESULT STDMETHODCALLTYPE(void*, void*, UINT64)>(queueVtable, 16)(queue, fence, 1) ==
            S_OK);
    const std::unique_ptr<void, decltype(&CloseHandle)> done{CreateEventW(nullptr, FALSE, FALSE, nullptr),
                                                             &CloseHandle};
    REQUIRE(method.operator()<HRESULT STDMETHODCALLTYPE(void*, UINT64, HANDLE)>(fenceVtable, 9)(fence, 1, done.get()) ==
            S_OK);
    CHECK(WaitForSingleObject(done.get(), 5'000) == WAIT_OBJECT_0);
    CHECK(method.operator()<UINT64 STDMETHODCALLTYPE(void*)>(fenceVtable, 8)(fence) == 1);
    CHECK(static_cast<IUnknown*>(backBuffer)->Release() == 0);

    // Every child is a stand-in that records its own unconfirmed slots, and releases its desktop object.
    for (void* child : {queue, allocator, list, fence, heap})
    {
        REQUIRE(child != nullptr);
        CHECK(static_cast<IUnknown*>(child)->Release() == 0);
    }
    CHECK(static_cast<IUnknown*>(device)->Release() == 0);
}

TEST_CASE("Console heaps, placed resources, fences and queue timing forward to the desktop", "[graphics][console]")
{
    OpenEra::Core::Logger log;
    OpenEra::Kernel::StubRegistry stubs(log);
    ShimRegistry shims;
    REQUIRE(RegisterGraphicsShims(shims, &stubs));
    using CreateConsoleDevice = HRESULT WINAPI(IUnknown*, const void*, REFIID, void**);
    auto* const create = Shim<CreateConsoleDevice>(shims, "d3d12_xs.dll", "D3D12XboxCreateDevice");
    void* device = nullptr; // NOLINT(misc-const-correctness): written by the call.
    REQUIRE(create(nullptr, nullptr, __uuidof(ID3D12Device), &device) == S_OK);
    using Method = void (*)();
    // NOLINTBEGIN(cppcoreguidelines-pro-bounds-pointer-arithmetic): vtable slots
    const auto slot = [](void* object, size_t index) { return (*static_cast<Method* const*>(object))[index]; };
    const D3D12_COMMAND_QUEUE_DESC queueDesc{};
    void* queue = nullptr; // NOLINT(misc-const-correctness): written by the call.
    if (FromShimProc<HRESULT STDMETHODCALLTYPE(void*, const D3D12_COMMAND_QUEUE_DESC*, REFIID, void**)>(
            slot(device, 8))(device, &queueDesc, __uuidof(ID3D12CommandQueue), &queue) == E_NOTIMPL)
    {
        SKIP("no Direct3D 12 device on this machine");
    }
    CHECK(FromShimProc<UINT STDMETHODCALLTYPE(void*)>(slot(device, 7))(device) >= 1);

    // device 28 and 29: a heap, and two buffers placed at the same offset in it.
    const D3D12_HEAP_DESC heapDesc{.SizeInBytes = 0x2'0000,
                                   .Properties = {.Type = D3D12_HEAP_TYPE_DEFAULT,
                                                  .CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
                                                  .MemoryPoolPreference = D3D12_MEMORY_POOL_UNKNOWN,
                                                  .CreationNodeMask = 0,
                                                  .VisibleNodeMask = 0},
                                   .Alignment = 0,
                                   .Flags = D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS};
    void* heap = nullptr; // NOLINT(misc-const-correctness): written by the call.
    REQUIRE(FromShimProc<HRESULT STDMETHODCALLTYPE(void*, const D3D12_HEAP_DESC*, REFIID, void**)>(slot(device, 28))(
                device, &heapDesc, __uuidof(ID3D12Heap), &heap) == S_OK);
    const D3D12_RESOURCE_DESC buffer{.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER,
                                     .Alignment = 0,
                                     .Width = 0x1'0000,
                                     .Height = 1,
                                     .DepthOrArraySize = 1,
                                     .MipLevels = 1,
                                     .Format = DXGI_FORMAT_UNKNOWN,
                                     .SampleDesc = {.Count = 1, .Quality = 0},
                                     .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                                     .Flags = D3D12_RESOURCE_FLAG_NONE};
    using CreatePlaced = HRESULT STDMETHODCALLTYPE(void*, void*, UINT64, const D3D12_RESOURCE_DESC*,
                                                   D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE*, REFIID, void**);
    std::array<void*, 2> placed{};
    for (void*& resource : placed)
    {
        REQUIRE(FromShimProc<CreatePlaced>(slot(device, 29))(device, heap, 0, &buffer, D3D12_RESOURCE_STATE_COMMON,
                                                             nullptr, __uuidof(ID3D12Resource), &resource) == S_OK);
    }
    // Aliased buffers share their title GPU address.
    using GetAddress = uint64_t STDMETHODCALLTYPE(void*);
    CHECK(FromShimProc<GetAddress>(slot(placed.at(0), 11))(placed.at(0)) ==
          FromShimProc<GetAddress>(slot(placed.at(1), 11))(placed.at(1)));

    // device 25: the return buffer comes first, then the device.
    D3D12_RESOURCE_ALLOCATION_INFO info{};
    using AllocationInfo = D3D12_RESOURCE_ALLOCATION_INFO* STDMETHODCALLTYPE(D3D12_RESOURCE_ALLOCATION_INFO*, void*,
                                                                             UINT, UINT, const D3D12_RESOURCE_DESC*);
    CHECK(FromShimProc<AllocationInfo>(slot(device, 25))(&info, device, 0, 1, &buffer) == &info);
    CHECK(info.SizeInBytes == 0x1'0000);
    CHECK(info.Alignment == D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT);

    // fence 10, queue 17 and 19.
    void* fence = nullptr; // NOLINT(misc-const-correctness): written by the call.
    REQUIRE(FromShimProc<HRESULT STDMETHODCALLTYPE(void*, UINT64, D3D12_FENCE_FLAGS, REFIID, void**)>(slot(device, 36))(
                device, 0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), &fence) == S_OK);
    REQUIRE(FromShimProc<HRESULT STDMETHODCALLTYPE(void*, UINT64)>(slot(fence, 10))(fence, 3) == S_OK);
    CHECK(FromShimProc<UINT64 STDMETHODCALLTYPE(void*)>(slot(fence, 8))(fence) == 3);
    CHECK(FromShimProc<HRESULT STDMETHODCALLTYPE(void*, void*, UINT64)>(slot(queue, 17))(queue, fence, 3) == S_OK);
    UINT64 gpu = 0;
    UINT64 cpu = 0;
    CHECK(FromShimProc<HRESULT STDMETHODCALLTYPE(void*, UINT64*, UINT64*)>(slot(queue, 19))(queue, &gpu, &cpu) == S_OK);
    CHECK(cpu != 0);

    for (void* const object : {placed.at(0), placed.at(1), heap, fence, queue, device})
    {
        CHECK(FromShimProc<ULONG STDMETHODCALLTYPE(void*)>(slot(object, 2))(object) == 0);
    }
    // NOLINTEND(cppcoreguidelines-pro-bounds-pointer-arithmetic)
}

TEST_CASE("Console footprints and pipeline streams forward to the desktop", "[graphics][console]")
{
    OpenEra::Core::Logger log;
    OpenEra::Kernel::StubRegistry stubs(log);
    ShimRegistry shims;
    REQUIRE(RegisterGraphicsShims(shims, &stubs));
    using CreateConsoleDevice = HRESULT WINAPI(IUnknown*, const void*, REFIID, void**);
    auto* const create = Shim<CreateConsoleDevice>(shims, "d3d12_xs.dll", "D3D12XboxCreateDevice");
    void* device = nullptr; // NOLINT(misc-const-correctness): written by the call.
    REQUIRE(create(nullptr, nullptr, __uuidof(ID3D12Device), &device) == S_OK);
    using Method = void (*)();
    // NOLINTBEGIN(cppcoreguidelines-pro-bounds-pointer-arithmetic): vtable slots
    const auto slot = [](void* object, size_t index) { return (*static_cast<Method* const*>(object))[index]; };
    const D3D12_COMMAND_QUEUE_DESC queueDesc{};
    void* queue = nullptr; // NOLINT(misc-const-correctness): written by the call.
    if (FromShimProc<HRESULT STDMETHODCALLTYPE(void*, const D3D12_COMMAND_QUEUE_DESC*, REFIID, void**)>(
            slot(device, 8))(device, &queueDesc, __uuidof(ID3D12CommandQueue), &queue) == E_NOTIMPL)
    {
        SKIP("no Direct3D 12 device on this machine");
    }
    CHECK(FromShimProc<ULONG STDMETHODCALLTYPE(void*)>(slot(queue, 2))(queue) == 0);

    // device 38: a 64x64 texture's seven mips.
    const D3D12_RESOURCE_DESC texture{.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D,
                                      .Alignment = 0,
                                      .Width = 64,
                                      .Height = 64,
                                      .DepthOrArraySize = 1,
                                      .MipLevels = 7,
                                      .Format = DXGI_FORMAT_R8G8B8A8_UNORM,
                                      .SampleDesc = {.Count = 1, .Quality = 0},
                                      .Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN,
                                      .Flags = D3D12_RESOURCE_FLAG_NONE};
    std::array<D3D12_PLACED_SUBRESOURCE_FOOTPRINT, 7> layouts{};
    UINT64 total = 0;
    using Footprints = void STDMETHODCALLTYPE(void*, const D3D12_RESOURCE_DESC*, UINT, UINT, UINT64,
                                              D3D12_PLACED_SUBRESOURCE_FOOTPRINT*, UINT*, UINT64*, UINT64*);
    FromShimProc<Footprints>(slot(device, 38))(device, &texture, 0, 7, 0, layouts.data(), nullptr, nullptr, &total);
    CHECK(layouts.front().Footprint.Width == 64);
    CHECK(layouts.back().Footprint.Width == 1);
    CHECK(total > UINT64{64} * 64 * 4);

    // device 86: a subobject type that isn't known stops the stream; the console's mesh-shader type is
    // read as the desktop's, so its stream reaches the desktop device (which refuses empty bytecode).
    struct alignas(void*) Shader
    {
        uint32_t Type;
        D3D12_SHADER_BYTECODE Code;
    };
    using CreateStream = HRESULT STDMETHODCALLTYPE(void*, const D3D12_PIPELINE_STATE_STREAM_DESC*, REFIID, void**);
    void* pipeline = nullptr; // NOLINT(misc-const-correctness): written by the call.
    Shader unknown{.Type = 23, .Code = {}};
    const D3D12_PIPELINE_STATE_STREAM_DESC unknownStream{.SizeInBytes = sizeof(unknown),
                                                         .pPipelineStateSubobjectStream = &unknown};
    CHECK(FromShimProc<CreateStream>(slot(device, 86))(device, &unknownStream, __uuidof(ID3D12PipelineState),
                                                       &pipeline) == E_NOTIMPL);
    CHECK(stubs.GetHitCount(OpenEra::Kernel::StubKind::Win32Import, "d3d12_xs.dll",
                            "device::CreatePipelineState subobject 23") == 1);
    Shader mesh{.Type = 24, .Code = {}};
    const D3D12_PIPELINE_STATE_STREAM_DESC meshStream{.SizeInBytes = sizeof(mesh),
                                                      .pPipelineStateSubobjectStream = &mesh};
    CHECK(FAILED(
        FromShimProc<CreateStream>(slot(device, 86))(device, &meshStream, __uuidof(ID3D12PipelineState), &pipeline)));
    CHECK(stubs.GetHitCount(OpenEra::Kernel::StubKind::Win32Import, "d3d12_xs.dll",
                            "device::CreatePipelineState subobject 24") == 0);
    CHECK(mesh.Type == 24); // The title's own stream isn't changed.

    CHECK(FromShimProc<ULONG STDMETHODCALLTYPE(void*)>(slot(device, 2))(device) == 0);
    // NOLINTEND(cppcoreguidelines-pro-bounds-pointer-arithmetic)
}

namespace
{
// A root signature container as the console's compiler leaves it: `flags` in its RTS0 part's flags (offset 20).
std::vector<std::byte> ConsoleRootSignature(uint32_t flags)
{
    const D3D12_VERSIONED_ROOT_SIGNATURE_DESC desc{
        .Version = D3D_ROOT_SIGNATURE_VERSION_1_1,
        .Desc_1_1 = {.NumParameters = 0,
                     .pParameters = nullptr,
                     .NumStaticSamplers = 0,
                     .pStaticSamplers = nullptr,
                     .Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT}};
    ComPtr<ID3DBlob> blob;
    if (FAILED(D3D12SerializeVersionedRootSignature(&desc, &blob, nullptr)))
    {
        return {};
    }
    const std::span<const std::byte> container(static_cast<const std::byte*>(blob->GetBufferPointer()),
                                               blob->GetBufferSize());
    auto parts = OpenEra::Graphics::ReadContainer(container);
    if (!parts)
    {
        return {};
    }
    std::vector<std::byte> signature;
    for (auto& part : *parts)
    {
        if (part.FourCc == OpenEra::Graphics::FourCc('R', 'T', 'S', '0') && part.Data.size() >= 24)
        {
            signature.assign(part.Data.begin(), part.Data.end());
            uint32_t value = 0;
            std::memcpy(&value, std::span(signature).subspan(20).data(), sizeof(value));
            value |= flags;
            std::memcpy(std::span(signature).subspan(20).data(), &value, sizeof(value));
            part.Data = signature;
        }
    }
    return OpenEra::Graphics::WriteContainer(*parts);
}
} // namespace

TEST_CASE("d3d12_xs configures virtual memory and serializes root signatures", "[graphics][console]")
{
    OpenEra::Core::Logger log;
    OpenEra::Kernel::StubRegistry stubs(log);
    ShimRegistry shims;
    REQUIRE(RegisterGraphicsShims(shims, &stubs));

    // A zeroed 32-byte description with a count at offset 4 is accepted and recorded.
    using Configure = HRESULT WINAPI(const void*);
    auto* const configure = Shim<Configure>(shims, "d3d12_xs.dll", "D3D12ConfigureVirtualMemoryX");
    REQUIRE(configure != nullptr);
    std::array<uint32_t, 8> description{};
    description.at(1) = 0x22;
    CHECK(configure(description.data()) == S_OK);
    CHECK(configure(nullptr) == E_POINTER);
    CHECK(stubs.GetHitCount(OpenEra::Kernel::StubKind::Win32Import, "d3d12_xs.dll", "D3D12ConfigureVirtualMemoryX") ==
          1);

    // Serializing goes to the desktop export.
    using Serialize = HRESULT WINAPI(const D3D12_VERSIONED_ROOT_SIGNATURE_DESC*, ID3DBlob**, ID3DBlob**);
    auto* const serialize = Shim<Serialize>(shims, "d3d12_xs.dll", "D3D12SerializeVersionedRootSignature");
    REQUIRE(serialize != nullptr);
    const D3D12_VERSIONED_ROOT_SIGNATURE_DESC signature{
        .Version = D3D_ROOT_SIGNATURE_VERSION_1_1,
        .Desc_1_1 = {.NumParameters = 0,
                     .pParameters = nullptr,
                     .NumStaticSamplers = 0,
                     .pStaticSamplers = nullptr,
                     .Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT}};
    ComPtr<ID3DBlob> blob;
    ComPtr<ID3DBlob> error;
    REQUIRE(serialize(&signature, &blob, &error) == S_OK);
    REQUIRE(blob);
    CHECK(blob->GetBufferSize() > 0);

    // Console-only flags in the top byte are dropped and recorded.
    D3D12_VERSIONED_ROOT_SIGNATURE_DESC console = signature;
    console.Desc_1_1.Flags |= static_cast<D3D12_ROOT_SIGNATURE_FLAGS>(0x0300'0000);
    ComPtr<ID3DBlob> consoleBlob;
    CHECK(serialize(&console, &consoleBlob, nullptr) == S_OK);
    CHECK(consoleBlob);
    CHECK(stubs.GetHitCount(OpenEra::Kernel::StubKind::Win32Import, "d3d12_xs.dll",
                            "D3D12SerializeVersionedRootSignature flags 0x3000000") == 1);

    // Deserializers go to the desktop exports, which read console-only flags back as they are.
    using Deserialize = HRESULT WINAPI(LPCVOID, SIZE_T, REFIID, void**);
    auto* const deserialize = Shim<Deserialize>(shims, "d3d12_xs.dll", "D3D12CreateRootSignatureDeserializer");
    auto* const versioned = Shim<Deserialize>(shims, "d3d12_xs.dll", "D3D12CreateVersionedRootSignatureDeserializer");
    REQUIRE(deserialize != nullptr);
    REQUIRE(versioned != nullptr);
    ComPtr<ID3D12RootSignatureDeserializer> reader;
    REQUIRE(deserialize(blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&reader)) == S_OK);
    CHECK(reader->GetRootSignatureDesc()->Flags == D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT);

    const std::vector<std::byte> consoleContainer = ConsoleRootSignature(0x0100'0000);
    REQUIRE_FALSE(consoleContainer.empty());
    ComPtr<ID3D12VersionedRootSignatureDeserializer> versionedReader;
    REQUIRE(versioned(consoleContainer.data(), consoleContainer.size(), IID_PPV_ARGS(&versionedReader)) == S_OK);
    const D3D12_VERSIONED_ROOT_SIGNATURE_DESC* read = nullptr;
    REQUIRE(versionedReader->GetRootSignatureDescAtVersion(D3D_ROOT_SIGNATURE_VERSION_1_1, &read) == S_OK);
    CHECK((static_cast<uint32_t>(read->Desc_1_1.Flags) & 0xFF00'0000) == 0x0100'0000);

    ComPtr<ID3D12RootSignatureDeserializer> refused;
    const std::array<std::byte, 4> garbage{};
    CHECK(FAILED(deserialize(garbage.data(), garbage.size(), IID_PPV_ARGS(&refused))));
    CHECK(stubs.GetHitCount(OpenEra::Kernel::StubKind::Win32Import, "d3d12_xs.dll",
                            "D3D12CreateRootSignatureDeserializer") == 1);
}

TEST_CASE("Console device set-up: queues, custom heap properties and IDXGIDevice", "[graphics][console]")
{
    OpenEra::Core::Logger log;
    OpenEra::Kernel::StubRegistry stubs(log);
    ShimRegistry shims;
    REQUIRE(RegisterGraphicsShims(shims, &stubs));
    using CreateConsoleDevice = HRESULT WINAPI(IUnknown*, const void*, REFIID, void**);
    auto* const create = Shim<CreateConsoleDevice>(shims, "d3d12_xs.dll", "D3D12XboxCreateDevice");
    void* device = nullptr; // NOLINT(misc-const-correctness): written by the call.
    REQUIRE(create(nullptr, nullptr, __uuidof(ID3D12Device), &device) == S_OK);
    using Method = void (*)();
    // NOLINTBEGIN(cppcoreguidelines-pro-bounds-pointer-arithmetic): vtable slots
    const auto slot = [](void* object, size_t index) { return (*static_cast<Method* const*>(object))[index]; };
    if (FromShimProc<UINT STDMETHODCALLTYPE(void*)>(slot(device, 7))(device) == 1 &&
        stubs.GetHitCount(OpenEra::Kernel::StubKind::Win32Import, "d3d12_xs.dll",
                          "D3D12XboxCreateDevice {189819F1-1DB6-4B57-BE54-1821339B85F7}") == 0)
    {
        SKIP("no Direct3D 12 device on this machine");
    }

    // device 48: the console's queue description (type, flags, engine or pipe, queue).
    const std::array<uint32_t, 4> queueDesc{D3D12_COMMAND_LIST_TYPE_DIRECT, 0, 2, 1};
    using CreateQueue = HRESULT STDMETHODCALLTYPE(void*, const void*, REFIID, void**);
    void* queue = nullptr; // NOLINT(misc-const-correctness): written by the call.
    REQUIRE(FromShimProc<CreateQueue>(slot(device, 48))(device, queueDesc.data(), __uuidof(ID3D12CommandQueue),
                                                        &queue) == S_OK);
    CHECK(FromShimProc<ULONG STDMETHODCALLTYPE(void*)>(slot(queue, 2))(queue) == 0);

    // device 26: GetCustomHeapProperties, its result's address first.
    D3D12_HEAP_PROPERTIES properties{.Type = D3D12_HEAP_TYPE_DEFAULT,
                                     .CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
                                     .MemoryPoolPreference = D3D12_MEMORY_POOL_UNKNOWN,
                                     .CreationNodeMask = 0,
                                     .VisibleNodeMask = 0};
    using HeapProperties =
        D3D12_HEAP_PROPERTIES* STDMETHODCALLTYPE(D3D12_HEAP_PROPERTIES*, void*, UINT, D3D12_HEAP_TYPE);
    CHECK(FromShimProc<HeapProperties>(slot(device, 26))(&properties, device, 1, D3D12_HEAP_TYPE_DEFAULT) ==
          &properties);
    CHECK(properties.Type == D3D12_HEAP_TYPE_CUSTOM);

    // IDXGIDevice, and its adapter.
    using Query = HRESULT STDMETHODCALLTYPE(void*, REFIID, void**);
    IDXGIDevice* dxgi = nullptr;
    REQUIRE(FromShimProc<Query>(slot(device, 0))(device, __uuidof(IDXGIDevice), reinterpret_cast<void**>(&dxgi)) ==
            S_OK);
    REQUIRE(dxgi != nullptr);
    ComPtr<IDXGIAdapter> adapter;
    CHECK(dxgi->GetAdapter(&adapter) == S_OK);
    CHECK(adapter);
    CHECK(dxgi->Release() == 0);
    adapter.Reset();

    CHECK(FromShimProc<ULONG STDMETHODCALLTYPE(void*)>(slot(device, 2))(device) == 0);
    // NOLINTEND(cppcoreguidelines-pro-bounds-pointer-arithmetic)
}

namespace
{
// A title's allocation routines that place descriptor heaps (object type 4) in a block of its own.
struct TitleDescriptors
{
    alignas(256) std::array<std::byte, 0x1000> Block{};
    std::atomic<uint64_t> Asked{0};
    std::atomic<int> Frees{0};
};

TitleDescriptors& Descriptors() noexcept
{
    static TitleDescriptors descriptors;
    return descriptors;
}

PVOID WINAPI DescriptorAlloc(SIZE_T size, ULONG64 attributes)
{
    // Object type 4 (descriptor heap), allocator 128.
    if ((attributes & 0x3FFF) != 4 || ((attributes >> 16) & 0xFF) != 128 || size > Descriptors().Block.size())
    {
        return nullptr;
    }
    Descriptors().Asked = size;
    return Descriptors().Block.data();
}

VOID WINAPI DescriptorFree(PVOID address, ULONG64 /*attributes*/)
{
    if (address == Descriptors().Block.data())
    {
        ++Descriptors().Frees;
    }
}

const std::array<uint64_t, 2> kDescriptorHooks = {std::bit_cast<uint64_t>(&DescriptorAlloc),
                                                  std::bit_cast<uint64_t>(&DescriptorFree)};

uint64_t DescriptorHooksLookup(const char* symbol) noexcept
{
    return std::string_view(symbol) == "__XMemAllocationHooks__" ? std::bit_cast<uint64_t>(kDescriptorHooks.data()) : 0;
}
} // namespace

TEST_CASE("Console descriptor heaps start in the title's memory", "[graphics][console]")
{
    OpenEra::Core::Logger log;
    OpenEra::Kernel::StubRegistry stubs(log);
    ShimRegistry shims;
    REQUIRE(RegisterGraphicsShims(shims, &stubs));
    using CreateConsoleDevice = HRESULT WINAPI(IUnknown*, const void*, REFIID, void**);
    auto* const create = Shim<CreateConsoleDevice>(shims, "d3d12_xs.dll", "D3D12XboxCreateDevice");
    void* device = nullptr; // NOLINT(misc-const-correctness): written by the call.
    REQUIRE(create(nullptr, nullptr, __uuidof(ID3D12Device), &device) == S_OK);
    using Method = void (*)();
    // NOLINTBEGIN(cppcoreguidelines-pro-bounds-pointer-arithmetic): vtable slots
    const auto slot = [](void* object, size_t index) { return (*static_cast<Method* const*>(object))[index]; };
    using CreateHeap = HRESULT STDMETHODCALLTYPE(void*, const D3D12_DESCRIPTOR_HEAP_DESC*, REFIID, void**);
    const D3D12_DESCRIPTOR_HEAP_DESC desc{.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV,
                                          .NumDescriptors = 2,
                                          .Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE,
                                          .NodeMask = 0};
    OpenEra::Kernel::SetTitleExportLookup(&DescriptorHooksLookup);
    void* heap = nullptr; // NOLINT(misc-const-correctness): written by the call.
    if (FromShimProc<CreateHeap>(slot(device, 14))(device, &desc, __uuidof(ID3D12DescriptorHeap), &heap) == E_NOTIMPL)
    {
        OpenEra::Kernel::SetTitleExportLookup(nullptr);
        SKIP("no Direct3D 12 device on this machine");
    }
    REQUIRE(heap != nullptr);

    // The heap starts where the title put it, sized at the increment the title is told.
    const auto increment = FromShimProc<UINT STDMETHODCALLTYPE(void*, D3D12_DESCRIPTOR_HEAP_TYPE)>(slot(device, 15))(
        device, D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    const auto start = FromShimProc<uint64_t STDMETHODCALLTYPE(void*)>(slot(heap, 9))(heap);
    CHECK(start == std::bit_cast<uint64_t>(Descriptors().Block.data()));
    CHECK(Descriptors().Asked == uint64_t{2} * increment);

    // Views made at its handles go to the desktop heap, leaving the title's memory alone.
    const D3D12_RENDER_TARGET_VIEW_DESC view{
        .Format = DXGI_FORMAT_R8G8B8A8_UNORM, .ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D, .Texture2D = {}};
    using CreateView =
        void STDMETHODCALLTYPE(void*, void*, const D3D12_RENDER_TARGET_VIEW_DESC*, D3D12_CPU_DESCRIPTOR_HANDLE);
    FromShimProc<CreateView>(slot(device, 20))(device, nullptr, &view, D3D12_CPU_DESCRIPTOR_HANDLE{start + increment});
    CHECK(std::ranges::all_of(Descriptors().Block, [](std::byte value) { return value == std::byte{0}; }));

    // The increments the title asks for are recorded, and a handle between them means it assumed its own.
    CHECK(stubs.GetHitCount(OpenEra::Kernel::StubKind::Win32Import, "d3d12_xs.dll",
                            "device::GetDescriptorHandleIncrementSize type 2") == 1);
    using CopySimple = void STDMETHODCALLTYPE(void*, UINT, D3D12_CPU_DESCRIPTOR_HANDLE, D3D12_CPU_DESCRIPTOR_HANDLE,
                                              D3D12_DESCRIPTOR_HEAP_TYPE);
    FromShimProc<CopySimple>(slot(device, 24))(device, 0, D3D12_CPU_DESCRIPTOR_HANDLE{start + increment},
                                               D3D12_CPU_DESCRIPTOR_HANDLE{start}, D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    CHECK(stubs.GetHitCount(OpenEra::Kernel::StubKind::Win32Import, "d3d12_xs.dll", "device::CopyDescriptorsSimple") ==
          0);
    FromShimProc<CopySimple>(slot(device, 24))(device, 0, D3D12_CPU_DESCRIPTOR_HANDLE{start + 1},
                                               D3D12_CPU_DESCRIPTOR_HANDLE{start}, D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    CHECK(stubs.GetHitCount(OpenEra::Kernel::StubKind::Win32Import, "d3d12_xs.dll", "device::CopyDescriptorsSimple") ==
          1);

    // device 16: a console root signature is created without its console-only flags.
    const std::vector<std::byte> signature = ConsoleRootSignature(0x0300'0000);
    REQUIRE_FALSE(signature.empty());
    using CreateSignature = HRESULT STDMETHODCALLTYPE(void*, UINT, const void*, SIZE_T, REFIID, void**);
    void* rootSignature = nullptr; // NOLINT(misc-const-correctness): written by the call.
    CHECK(FromShimProc<CreateSignature>(slot(device, 16))(device, 0, signature.data(), signature.size(),
                                                          __uuidof(ID3D12RootSignature), &rootSignature) == S_OK);
    REQUIRE(rootSignature != nullptr);
    CHECK(stubs.GetHitCount(OpenEra::Kernel::StubKind::Win32Import, "d3d12_xs.dll",
                            "device::CreateRootSignature flags 0x3000000") == 1);
    CHECK(FromShimProc<ULONG STDMETHODCALLTYPE(void*)>(slot(rootSignature, 2))(rootSignature) == 0);

    // Releasing the heap hands the memory back.
    CHECK(FromShimProc<ULONG STDMETHODCALLTYPE(void*)>(slot(heap, 2))(heap) == 0);
    CHECK(Descriptors().Frees == 1);
    OpenEra::Kernel::SetTitleExportLookup(nullptr);

    // device 25: a console tiling layout (0x105) and console-only flags still get a size.
    const D3D12_RESOURCE_DESC volume{.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE3D,
                                     .Alignment = 0,
                                     .Width = 64,
                                     .Height = 64,
                                     .DepthOrArraySize = 64,
                                     .MipLevels = 1,
                                     .Format = DXGI_FORMAT_R8G8B8A8_UNORM,
                                     .SampleDesc = {.Count = 1, .Quality = 0},
                                     .Layout = static_cast<D3D12_TEXTURE_LAYOUT>(0x105),
                                     .Flags = static_cast<D3D12_RESOURCE_FLAGS>(0x300000)};
    D3D12_RESOURCE_ALLOCATION_INFO info{};
    using AllocationInfo = D3D12_RESOURCE_ALLOCATION_INFO* STDMETHODCALLTYPE(D3D12_RESOURCE_ALLOCATION_INFO*, void*,
                                                                             UINT, UINT, const D3D12_RESOURCE_DESC*);
    CHECK(FromShimProc<AllocationInfo>(slot(device, 25))(&info, device, 0, 1, &volume) == &info);
    CHECK(info.SizeInBytes != UINT64_MAX);
    CHECK(info.SizeInBytes >= uint64_t{64} * 64 * 64 * 4);
    CHECK(FromShimProc<ULONG STDMETHODCALLTYPE(void*)>(slot(device, 2))(device) == 0);
    // NOLINTEND(cppcoreguidelines-pro-bounds-pointer-arithmetic)
}

namespace
{
// A title's allocation routines that count resource memory: allocator 128 in 64 KiB pages (2 in bits 14-15).
struct TitleResources
{
    alignas(256) std::array<std::byte, 0x4'0000> Block{};
    std::atomic<uint64_t> Asked{0};
    std::atomic<int> Frees{0};
};

TitleResources& Resources() noexcept
{
    static TitleResources resources;
    return resources;
}

PVOID WINAPI ResourceAlloc(SIZE_T size, ULONG64 attributes)
{
    if (((attributes >> 14) & 3) != 2 || ((attributes >> 16) & 0xFF) != 128 || size > Resources().Block.size())
    {
        return nullptr;
    }
    Resources().Asked = size;
    return Resources().Block.data();
}

VOID WINAPI ResourceFree(PVOID address, ULONG64 /*attributes*/)
{
    if (address == Resources().Block.data())
    {
        ++Resources().Frees;
    }
}

const std::array<uint64_t, 2> kResourceHooks = {std::bit_cast<uint64_t>(&ResourceAlloc),
                                                std::bit_cast<uint64_t>(&ResourceFree)};

uint64_t ResourceHooksLookup(const char* symbol) noexcept
{
    return std::string_view(symbol) == "__XMemAllocationHooks__" ? std::bit_cast<uint64_t>(kResourceHooks.data()) : 0;
}

// What device slot 70 takes: a shader resource view description, then the buffer's GPU address.
struct BufferViewAtAddress
{
    D3D12_SHADER_RESOURCE_VIEW_DESC View;
    D3D12_GPU_VIRTUAL_ADDRESS Address;
};
} // namespace

TEST_CASE("Console committed resources count in the title's memory, and buffer views take GPU addresses",
          "[graphics][console]")
{
    OpenEra::Core::Logger log;
    OpenEra::Kernel::StubRegistry stubs(log);
    ShimRegistry shims;
    REQUIRE(RegisterGraphicsShims(shims, &stubs));
    using CreateConsoleDevice = HRESULT WINAPI(IUnknown*, const void*, REFIID, void**);
    auto* const create = Shim<CreateConsoleDevice>(shims, "d3d12_xs.dll", "D3D12XboxCreateDevice");
    void* device = nullptr; // NOLINT(misc-const-correctness): written by the call.
    REQUIRE(create(nullptr, nullptr, __uuidof(ID3D12Device), &device) == S_OK);
    if (UnifiedMemory::Instance().Device() == nullptr)
    {
        SKIP("no Direct3D 12 device on this machine");
    }
    using Method = void (*)();
    // NOLINTBEGIN(cppcoreguidelines-pro-bounds-pointer-arithmetic): vtable slots
    const auto slot = [](void* object, size_t index) { return (*static_cast<Method* const*>(object))[index]; };

    // device 127: CreateCommittedResource3, with console-only flags. Its memory is counted through the title's
    // allocation routines and handed back on release.
    const D3D12_HEAP_PROPERTIES heap{.Type = D3D12_HEAP_TYPE_DEFAULT,
                                     .CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
                                     .MemoryPoolPreference = D3D12_MEMORY_POOL_UNKNOWN,
                                     .CreationNodeMask = 1,
                                     .VisibleNodeMask = 1};
    const D3D12_RESOURCE_DESC1 texture{.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D,
                                       .Alignment = 0,
                                       .Width = 64,
                                       .Height = 64,
                                       .DepthOrArraySize = 1,
                                       .MipLevels = 1,
                                       .Format = DXGI_FORMAT_R8G8B8A8_UNORM,
                                       .SampleDesc = {.Count = 1, .Quality = 0},
                                       .Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN,
                                       .Flags = static_cast<D3D12_RESOURCE_FLAGS>(0x30'0000) |
                                                D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,
                                       .SamplerFeedbackMipRegion = {.Width = 0, .Height = 0, .Depth = 0}};
    const D3D12_CLEAR_VALUE clear{.Format = DXGI_FORMAT_R8G8B8A8_UNORM, .Color = {0, 0, 0, 1}};
    using CreateCommitted3 = HRESULT STDMETHODCALLTYPE(void*, const D3D12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS,
                                                       const D3D12_RESOURCE_DESC1*, UINT, const D3D12_CLEAR_VALUE*,
                                                       const void*, UINT, const DXGI_FORMAT*, REFIID, void**);
    OpenEra::Kernel::SetTitleExportLookup(&ResourceHooksLookup);
    void* resource = nullptr; // NOLINT(misc-const-correctness): written by the call.
    CHECK(FromShimProc<CreateCommitted3>(slot(device, 127))(device, &heap, D3D12_HEAP_FLAG_NONE, &texture, 2, &clear,
                                                            nullptr, 0, nullptr, __uuidof(ID3D12Resource),
                                                            &resource) == S_OK);
    REQUIRE(resource != nullptr);
    CHECK(Resources().Asked >= uint64_t{64} * 64 * 4);

    // Every object's slot 6 is SetName.
    CHECK(FromShimProc<HRESULT STDMETHODCALLTYPE(void*, LPCWSTR)>(slot(resource, 6))(resource, L"target") == S_OK);
    CHECK(FromShimProc<ULONG STDMETHODCALLTYPE(void*)>(slot(resource, 2))(resource) == 0);
    CHECK(Resources().Frees == 1);
    OpenEra::Kernel::SetTitleExportLookup(nullptr);

    // device 70: a raw buffer view by GPU address, here in unified memory.
    constexpr uint64_t k64K = 0x1'0000;
    auto* const block = UnifiedMemory::Instance().Allocate(nullptr, k64K, k64K, 0, false);
    REQUIRE(block != nullptr);
    const D3D12_DESCRIPTOR_HEAP_DESC heapDesc{.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,
                                              .NumDescriptors = 1,
                                              .Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE,
                                              .NodeMask = 0};
    void* views = nullptr; // NOLINT(misc-const-correctness): written by the call.
    REQUIRE(FromShimProc<HRESULT STDMETHODCALLTYPE(void*, const D3D12_DESCRIPTOR_HEAP_DESC*, REFIID, void**)>(
                slot(device, 14))(device, &heapDesc, __uuidof(ID3D12DescriptorHeap), &views) == S_OK);
    const auto start = FromShimProc<uint64_t STDMETHODCALLTYPE(void*)>(slot(views, 9))(views);
    BufferViewAtAddress view{.View = {.Format = DXGI_FORMAT_R32_TYPELESS,
                                      .ViewDimension = D3D12_SRV_DIMENSION_BUFFER,
                                      .Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING,
                                      .Buffer = {.FirstElement = 0,
                                                 .NumElements = k64K / 4,
                                                 .StructureByteStride = 0,
                                                 .Flags = D3D12_BUFFER_SRV_FLAG_RAW}},
                             .Address = std::bit_cast<uint64_t>(block)};
    using CreateViewAtAddress = void STDMETHODCALLTYPE(void*, const D3D12_RESOURCE_DESC*, const BufferViewAtAddress*,
                                                       D3D12_CPU_DESCRIPTOR_HANDLE);
    FromShimProc<CreateViewAtAddress>(slot(device, 70))(device, nullptr, &view, D3D12_CPU_DESCRIPTOR_HANDLE{start});
    const char* const refused = "device::CreateShaderResourceViewAtAddress";
    CHECK(stubs.GetHitCount(OpenEra::Kernel::StubKind::Win32Import, "d3d12_xs.dll", refused) == 0);
    // An address outside GPU-visible memory is recorded, and nothing is written.
    view.Address = 0x1000;
    FromShimProc<CreateViewAtAddress>(slot(device, 70))(device, nullptr, &view, D3D12_CPU_DESCRIPTOR_HANDLE{start});
    CHECK(stubs.GetHitCount(OpenEra::Kernel::StubKind::Win32Import, "d3d12_xs.dll", refused) == 1);

    int freed = 0;
    CHECK(UnifiedMemory::Instance().Free(block, 0, MEM_RELEASE, freed));
    CHECK(FromShimProc<ULONG STDMETHODCALLTYPE(void*)>(slot(views, 2))(views) == 0);
    CHECK(FromShimProc<ULONG STDMETHODCALLTYPE(void*)>(slot(device, 2))(device) == 0);
    // NOLINTEND(cppcoreguidelines-pro-bounds-pointer-arithmetic)
}

namespace
{
// A DXBC container with one DXIL part whose program header is followed by "XDAT", as the console compiler
// stores native GPU code: 0x20-byte header, one part offset, then the part (tag, size, 24-byte header, XDAT).
std::array<uint32_t, 18> NativeShader() noexcept
{
    // "DXBC", "DXIL" and "XDAT" as little-endian words.
    constexpr uint32_t kDxbc = 0x4342'5844;
    constexpr uint32_t kDxil = 0x4C49'5844;
    constexpr uint32_t kXdat = 0x5441'4458;
    std::array<uint32_t, 18> words{};
    words.at(0) = kDxbc;
    words.at(6) = sizeof(words); // container size
    words.at(7) = 1;             // part count
    words.at(8) = 0x24;          // part offset
    words.at(9) = kDxil;
    words.at(10) = 28;    // part size; its data starts at word 11
    words.at(13) = kDxil; // program header: version, size, "DXIL", ...
    words.at(17) = kXdat; // right after the 24-byte program header
    return words;
}
} // namespace

TEST_CASE("Native console shaders never reach the desktop driver", "[graphics][console]")
{
    OpenEra::Core::Logger log;
    OpenEra::Kernel::StubRegistry stubs(log);
    ShimRegistry shims;
    REQUIRE(RegisterGraphicsShims(shims, &stubs));
    using CreateConsoleDevice = HRESULT WINAPI(IUnknown*, const void*, REFIID, void**);
    auto* const create = Shim<CreateConsoleDevice>(shims, "d3d12_xs.dll", "D3D12XboxCreateDevice");
    void* device = nullptr; // NOLINT(misc-const-correctness): written by the call.
    REQUIRE(create(nullptr, nullptr, __uuidof(ID3D12Device), &device) == S_OK);
    using Method = void (*)();
    // NOLINTBEGIN(cppcoreguidelines-pro-bounds-pointer-arithmetic): vtable slots
    const auto slot = [](void* object, size_t index) { return (*static_cast<Method* const*>(object))[index]; };
    void* allocator = nullptr; // NOLINT(misc-const-correctness): written by the call.
    if (FromShimProc<HRESULT STDMETHODCALLTYPE(void*, D3D12_COMMAND_LIST_TYPE, REFIID, void**)>(slot(device, 9))(
            device, D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator), &allocator) != S_OK)
    {
        SKIP("no Direct3D 12 device on this machine");
    }
    using OpenEra::Kernel::StubKind;
    const auto hits = [&](const char* name) { return stubs.GetHitCount(StubKind::Win32Import, "d3d12_xs.dll", name); };

    // device 62: a compute pipeline of native code is a stand-in with no desktop pipeline.
    const auto shader = NativeShader();
    const D3D12_COMPUTE_PIPELINE_STATE_DESC compute{
        .pRootSignature = nullptr,
        .CS = {.pShaderBytecode = shader.data(), .BytecodeLength = sizeof(shader)},
        .NodeMask = 0,
        .CachedPSO = {.pCachedBlob = nullptr, .CachedBlobSizeInBytes = 0},
        .Flags = D3D12_PIPELINE_STATE_FLAG_NONE};
    using CreateCompute =
        HRESULT STDMETHODCALLTYPE(void*, const D3D12_COMPUTE_PIPELINE_STATE_DESC*, uint64_t, uint64_t, REFIID, void**);
    void* pipeline = nullptr; // NOLINT(misc-const-correctness): written by the call.
    REQUIRE(FromShimProc<CreateCompute>(slot(device, 62))(device, &compute, 0, 0, __uuidof(ID3D12PipelineState),
                                                          &pipeline) == S_OK);
    REQUIRE(pipeline != nullptr);
    CHECK(hits("device::CreateComputePipelineState native shaders") == 1);

    // A list it's set on skips its dispatches.
    const std::array<uint64_t, 2> listDesc{};
    using CreateList = HRESULT STDMETHODCALLTYPE(void*, const std::array<uint64_t, 2>*, void*, void*, REFIID, void**);
    void* list = nullptr; // NOLINT(misc-const-correctness): written by the call.
    REQUIRE(FromShimProc<CreateList>(slot(device, 73))(device, &listDesc, allocator, nullptr,
                                                       __uuidof(ID3D12GraphicsCommandList), &list) == S_OK);
    FromShimProc<void STDMETHODCALLTYPE(void*, void*)>(slot(list, 25))(list, pipeline);
    FromShimProc<void STDMETHODCALLTYPE(void*, UINT, UINT, UINT)>(slot(list, 14))(list, 1, 1, 1);
    CHECK(hits("list::Dispatch with native shaders") == 1);
    CHECK(FromShimProc<HRESULT STDMETHODCALLTYPE(void*)>(slot(list, 9))(list) == S_OK);

    // device 41: the console's single-pass dispatch argument (type 105) is a desktop dispatch.
    D3D12_INDIRECT_ARGUMENT_DESC argument{};
    argument.Type = static_cast<D3D12_INDIRECT_ARGUMENT_TYPE>(105);
    const D3D12_COMMAND_SIGNATURE_DESC signatureDesc{
        .ByteStride = 12, .NumArgumentDescs = 1, .pArgumentDescs = &argument, .NodeMask = 0};
    void* signature = nullptr; // NOLINT(misc-const-correctness): written by the call.
    CHECK(FromShimProc<HRESULT STDMETHODCALLTYPE(void*, const D3D12_COMMAND_SIGNATURE_DESC*, void*, REFIID, void**)>(
              slot(device, 41))(device, &signatureDesc, nullptr, __uuidof(ID3D12CommandSignature), &signature) == S_OK);
    CHECK(hits("device::CreateCommandSignature type 105") == 1);

    for (void* const object : {signature, list, pipeline, allocator, device})
    {
        CHECK(FromShimProc<ULONG STDMETHODCALLTYPE(void*)>(slot(object, 2))(object) == 0);
    }
    // NOLINTEND(cppcoreguidelines-pro-bounds-pointer-arithmetic)
}

TEST_CASE("Console compute pipelines from native code are recompiled and dispatch", "[graphics][console][shaders]")
{
    OpenEra::Core::Logger log;
    OpenEra::Kernel::StubRegistry stubs(log);
    ShimRegistry shims;
    REQUIRE(RegisterGraphicsShims(shims, &stubs));
    using CreateConsoleDevice = HRESULT WINAPI(IUnknown*, const void*, REFIID, void**);
    auto* const create = Shim<CreateConsoleDevice>(shims, "d3d12_xs.dll", "D3D12XboxCreateDevice");
    void* device = nullptr; // NOLINT(misc-const-correctness): written by the call.
    REQUIRE(create(nullptr, nullptr, __uuidof(ID3D12Device), &device) == S_OK);
    if (UnifiedMemory::Instance().Device() == nullptr)
    {
        SKIP("no Direct3D 12 device on this machine");
    }
    if (!ShaderCompilerAvailable())
    {
        SKIP("dxcompiler.dll isn't beside the tests");
    }
    const OpenEra::Tests::TempFolder folder("NativeCompute");
    ConfigureShaderCache(folder.Path(), ShaderMode::Runtime);
    using Method = void (*)();
    // NOLINTBEGIN(cppcoreguidelines-pro-bounds-pointer-arithmetic): vtable slots
    const auto slot = [](void* object, size_t index) { return (*static_cast<Method* const*>(object))[index]; };

    constexpr uint64_t k64K = 0x1'0000;
    auto* const memory = static_cast<uint32_t*>(UnifiedMemory::Instance().Allocate(nullptr, k64K, k64K, 0, false));
    REQUIRE(memory != nullptr);
    const auto base = std::bit_cast<uint64_t>(memory);
    const std::span words(memory, 4);

    // Each thread group stores its index plus one at base + 4 * index: s0 is the group's index, after no user
    // SGPRs, and s[2:3] the address.
    using namespace OpenEra::Tests::Rdna2;
    Program shader;
    shader.Sop1("s_mov_b32", 2, kLiteral)
        .Raw({static_cast<uint32_t>(base)})
        .Sop1("s_mov_b32", 3, kLiteral)
        .Raw({static_cast<uint32_t>(base >> 32)})
        .Sop2("s_lshl_b32", 4, 0, Int(2))
        .Sop2("s_add_u32", 5, 0, Int(1))
        .Vop1("v_mov_b32", 1, 4)
        .Vop1("v_mov_b32", 2, 5)
        .Global("global_store_dword", 0, 1, 2, 2)
        .Sopp("s_endpgm");
    // The header: three words not read, 64 x 1 x 1 threads in 16-bit halves (a flag seen beside z), then
    // COMPUTE_PGM_RSRC1 and RSRC2 with the group's x index enabled.
    const std::array<uint32_t, 7> header{0, 0, 0, 64 | (1U << 16), 1 | (0x10U << 16), 0, 0x80};
    std::array<uint64_t, 9> description{}; // Root signature, header, shader record, code, metadata.
    description.at(1) = std::bit_cast<uint64_t>(header.data());
    description.at(2) = sizeof(header);
    description.at(5) = std::bit_cast<uint64_t>(shader.Words.data());
    description.at(6) = shader.Words.size() * sizeof(uint32_t);

    // device 16: an empty root signature, which gets the memory parameters.
    const D3D12_ROOT_SIGNATURE_DESC rootDesc{};
    ComPtr<ID3DBlob> serialized;
    REQUIRE(SUCCEEDED(D3D12SerializeRootSignature(&rootDesc, D3D_ROOT_SIGNATURE_VERSION_1, &serialized, nullptr)));
    void* root = nullptr; // NOLINT(misc-const-correctness): written by the call.
    REQUIRE(FromShimProc<HRESULT STDMETHODCALLTYPE(void*, UINT, const void*, SIZE_T, REFIID, void**)>(slot(device, 16))(
                device, 0, serialized->GetBufferPointer(), serialized->GetBufferSize(), __uuidof(ID3D12RootSignature),
                &root) == S_OK);
    description.at(0) = std::bit_cast<uint64_t>(root);

    // device 67: the pipeline, recompiled.
    void* pipeline = nullptr; // NOLINT(misc-const-correctness): written by the call.
    REQUIRE(FromShimProc<HRESULT STDMETHODCALLTYPE(void*, const void*, REFIID, void**)>(slot(device, 67))(
                device, description.data(), __uuidof(ID3D12PipelineState), &pipeline) == S_OK);
    const auto hits = [&](const char* name)
    { return stubs.GetHitCount(OpenEra::Kernel::StubKind::Win32Import, "d3d12_xs.dll", name); };
    CHECK(hits("device::CreateNativeComputePipeline native shaders") == 0);
    CHECK(hits("device::CreateNativeComputePipeline translated shaders refused") == 0);

    // A shader-visible view heap, which ends with the memory views.
    const D3D12_DESCRIPTOR_HEAP_DESC heapDesc{.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,
                                              .NumDescriptors = 4,
                                              .Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE,
                                              .NodeMask = 0};
    void* heap = nullptr; // NOLINT(misc-const-correctness): written by the call.
    REQUIRE(FromShimProc<HRESULT STDMETHODCALLTYPE(void*, const D3D12_DESCRIPTOR_HEAP_DESC*, REFIID, void**)>(
                slot(device, 14))(device, &heapDesc, __uuidof(ID3D12DescriptorHeap), &heap) == S_OK);

    const D3D12_COMMAND_QUEUE_DESC queueDesc{};
    void* queue = nullptr;     // NOLINT(misc-const-correctness): written by the call.
    void* allocator = nullptr; // NOLINT(misc-const-correctness): written by the call.
    void* list = nullptr;      // NOLINT(misc-const-correctness): written by the call.
    void* fence = nullptr;     // NOLINT(misc-const-correctness): written by the call.
    REQUIRE(FromShimProc<HRESULT STDMETHODCALLTYPE(void*, const D3D12_COMMAND_QUEUE_DESC*, REFIID, void**)>(
                slot(device, 8))(device, &queueDesc, __uuidof(ID3D12CommandQueue), &queue) == S_OK);
    REQUIRE(FromShimProc<HRESULT STDMETHODCALLTYPE(void*, D3D12_COMMAND_LIST_TYPE, REFIID, void**)>(slot(device, 9))(
                device, D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator), &allocator) == S_OK);
    const std::array<uint64_t, 2> direct{};
    REQUIRE(
        FromShimProc<HRESULT STDMETHODCALLTYPE(void*, const std::array<uint64_t, 2>*, void*, void*, REFIID, void**)>(
            slot(device, 73))(device, &direct, allocator, nullptr, __uuidof(ID3D12GraphicsCommandList), &list) == S_OK);
    REQUIRE(FromShimProc<HRESULT STDMETHODCALLTYPE(void*, UINT64, D3D12_FENCE_FLAGS, REFIID, void**)>(slot(device, 36))(
                device, 0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), &fence) == S_OK);

    // list 33, 32, 25 and 14: root signature, heaps, pipeline, then three groups.
    FromShimProc<void STDMETHODCALLTYPE(void*, void*)>(slot(list, 33))(list, root);
    const std::array heaps{heap};
    FromShimProc<void STDMETHODCALLTYPE(void*, UINT, void* const*)>(slot(list, 32))(list, 1, heaps.data());
    FromShimProc<void STDMETHODCALLTYPE(void*, void*)>(slot(list, 25))(list, pipeline);
    FromShimProc<void STDMETHODCALLTYPE(void*, UINT, UINT, UINT)>(slot(list, 14))(list, 3, 1, 1);
    REQUIRE(FromShimProc<HRESULT STDMETHODCALLTYPE(void*)>(slot(list, 9))(list) == S_OK);
    CHECK(hits("list::Dispatch with native shaders") == 0);
    const std::array lists{list};
    FromShimProc<void STDMETHODCALLTYPE(void*, UINT, void* const*)>(slot(queue, 10))(queue, 1, lists.data());
    REQUIRE(FromShimProc<HRESULT STDMETHODCALLTYPE(void*, void*, UINT64)>(slot(queue, 16))(queue, fence, 1) == S_OK);
    REQUIRE(FromShimProc<HRESULT STDMETHODCALLTYPE(void*, UINT64, HANDLE)>(slot(fence, 9))(fence, 1, nullptr) == S_OK);

    CHECK(std::vector(words.begin(), words.end()) == std::vector<uint32_t>{1, 2, 3, 0});
    for (void* const object : {list, allocator, fence, queue, heap, pipeline, root, device})
    {
        std::ignore = FromShimProc<ULONG STDMETHODCALLTYPE(void*)>(slot(object, 2))(object);
    }
    // NOLINTEND(cppcoreguidelines-pro-bounds-pointer-arithmetic)
    int result = 0;
    CHECK(UnifiedMemory::Instance().Free(memory, 0, MEM_RELEASE, result));
    ResetShaderCache();
}

TEST_CASE("Console graphics pipelines from native code are recompiled and draw", "[graphics][console][shaders]")
{
    OpenEra::Core::Logger log;
    OpenEra::Kernel::StubRegistry stubs(log);
    ShimRegistry shims;
    REQUIRE(RegisterGraphicsShims(shims, &stubs));
    using CreateConsoleDevice = HRESULT WINAPI(IUnknown*, const void*, REFIID, void**);
    auto* const create = Shim<CreateConsoleDevice>(shims, "d3d12_xs.dll", "D3D12XboxCreateDevice");
    void* device = nullptr; // NOLINT(misc-const-correctness): written by the call.
    REQUIRE(create(nullptr, nullptr, __uuidof(ID3D12Device), &device) == S_OK);
    if (UnifiedMemory::Instance().Device() == nullptr)
    {
        SKIP("no Direct3D 12 device on this machine");
    }
    if (!ShaderCompilerAvailable())
    {
        SKIP("dxcompiler.dll isn't beside the tests");
    }
    const OpenEra::Tests::TempFolder folder("NativeGraphics");
    ConfigureShaderCache(folder.Path(), ShaderMode::Runtime);
    using Method = void (*)();
    // NOLINTBEGIN(cppcoreguidelines-pro-bounds-pointer-arithmetic): vtable slots
    const auto slot = [](void* object, size_t index) { return (*static_cast<Method* const*>(object))[index]; };
    const auto hits = [&](const char* name)
    { return stubs.GetHitCount(OpenEra::Kernel::StubKind::Win32Import, "d3d12_xs.dll", name); };

    constexpr uint64_t k64K = 0x1'0000;
    auto* const memory = static_cast<uint32_t*>(UnifiedMemory::Instance().Allocate(nullptr, k64K, k64K, 0, false));
    REQUIRE(memory != nullptr);
    const auto base = std::bit_cast<uint64_t>(memory);
    const std::span words(memory, 4);

    // The vertex shader stores its vertex index plus one at base + 4 * index, and puts the vertex at the origin.
    using namespace OpenEra::Tests::Rdna2;
    Program vertex;
    vertex.Sop1("s_mov_b32", 2, kLiteral)
        .Raw({static_cast<uint32_t>(base)})
        .Sop1("s_mov_b32", 3, kLiteral)
        .Raw({static_cast<uint32_t>(base >> 32)})
        .Vop2("v_lshlrev_b32", 1, Int(2), V(0))
        .Vop2("v_add_nc_u32", 2, Int(1), V(0))
        .Global("global_store_dword", 0, 1, 2, 2)
        .Vop1("v_mov_b32", 3, Int(0))
        .Vop1("v_mov_b32", 4, Int(0))
        .Vop1("v_mov_b32", 5, Int(0))
        .Vop1("v_mov_b32", 6, kOne)
        .Export(12, 3)
        .Sopp("s_endpgm");
    Program pixel;
    for (uint32_t channel = 0; channel < 4; ++channel)
    {
        pixel.Vop1("v_mov_b32", 2 + channel, kOne);
    }
    pixel.Export(0, 2).Sopp("s_endpgm");
    // Root signature, register state, input layout, then seven stages of code and metadata: the pixel shader
    // first, then the vertex shader.
    std::array<uint64_t, 34> description{};
    description.at(5) = std::bit_cast<uint64_t>(pixel.Words.data());
    description.at(6) = pixel.Words.size() * sizeof(uint32_t);
    description.at(9) = std::bit_cast<uint64_t>(vertex.Words.data());
    description.at(10) = vertex.Words.size() * sizeof(uint32_t);

    const D3D12_ROOT_SIGNATURE_DESC rootDesc{};
    ComPtr<ID3DBlob> serialized;
    REQUIRE(SUCCEEDED(D3D12SerializeRootSignature(&rootDesc, D3D_ROOT_SIGNATURE_VERSION_1, &serialized, nullptr)));
    void* root = nullptr; // NOLINT(misc-const-correctness): written by the call.
    REQUIRE(FromShimProc<HRESULT STDMETHODCALLTYPE(void*, UINT, const void*, SIZE_T, REFIID, void**)>(slot(device, 16))(
                device, 0, serialized->GetBufferPointer(), serialized->GetBufferSize(), __uuidof(ID3D12RootSignature),
                &root) == S_OK);
    description.at(0) = std::bit_cast<uint64_t>(root);

    // device 57: the pipeline, recompiled; its desktop pipeline waits for a draw.
    void* pipeline = nullptr; // NOLINT(misc-const-correctness): written by the call.
    REQUIRE(FromShimProc<HRESULT STDMETHODCALLTYPE(void*, const void*, REFIID, void**)>(slot(device, 57))(
                device, description.data(), __uuidof(ID3D12PipelineState), &pipeline) == S_OK);
    CHECK(hits("device::CreateNativeGraphicsPipeline native shaders") == 0);

    using CreateHeap = HRESULT STDMETHODCALLTYPE(void*, const D3D12_DESCRIPTOR_HEAP_DESC*, REFIID, void**);
    const D3D12_DESCRIPTOR_HEAP_DESC viewHeapDesc{.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,
                                                  .NumDescriptors = 4,
                                                  .Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE,
                                                  .NodeMask = 0};
    const D3D12_DESCRIPTOR_HEAP_DESC targetHeapDesc{.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV,
                                                    .NumDescriptors = 1,
                                                    .Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE,
                                                    .NodeMask = 0};
    void* viewHeap = nullptr;   // NOLINT(misc-const-correctness): written by the call.
    void* targetHeap = nullptr; // NOLINT(misc-const-correctness): written by the call.
    REQUIRE(FromShimProc<CreateHeap>(slot(device, 14))(device, &viewHeapDesc, __uuidof(ID3D12DescriptorHeap),
                                                       &viewHeap) == S_OK);
    REQUIRE(FromShimProc<CreateHeap>(slot(device, 14))(device, &targetHeapDesc, __uuidof(ID3D12DescriptorHeap),
                                                       &targetHeap) == S_OK);
    // device 20: a null view of an RGBA8 target, at the target heap's start.
    const D3D12_CPU_DESCRIPTOR_HANDLE target{
        FromShimProc<uint64_t STDMETHODCALLTYPE(void*)>(slot(targetHeap, 9))(targetHeap)};
    const D3D12_RENDER_TARGET_VIEW_DESC view{
        .Format = DXGI_FORMAT_R8G8B8A8_UNORM, .ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D, .Texture2D = {}};
    FromShimProc<void STDMETHODCALLTYPE(void*, void*, const D3D12_RENDER_TARGET_VIEW_DESC*,
                                        D3D12_CPU_DESCRIPTOR_HANDLE)>(slot(device, 20))(device, nullptr, &view, target);

    const D3D12_COMMAND_QUEUE_DESC queueDesc{};
    void* queue = nullptr;     // NOLINT(misc-const-correctness): written by the call.
    void* allocator = nullptr; // NOLINT(misc-const-correctness): written by the call.
    void* list = nullptr;      // NOLINT(misc-const-correctness): written by the call.
    void* fence = nullptr;     // NOLINT(misc-const-correctness): written by the call.
    REQUIRE(FromShimProc<HRESULT STDMETHODCALLTYPE(void*, const D3D12_COMMAND_QUEUE_DESC*, REFIID, void**)>(
                slot(device, 8))(device, &queueDesc, __uuidof(ID3D12CommandQueue), &queue) == S_OK);
    REQUIRE(FromShimProc<HRESULT STDMETHODCALLTYPE(void*, D3D12_COMMAND_LIST_TYPE, REFIID, void**)>(slot(device, 9))(
                device, D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator), &allocator) == S_OK);
    const std::array<uint64_t, 2> direct{};
    REQUIRE(
        FromShimProc<HRESULT STDMETHODCALLTYPE(void*, const std::array<uint64_t, 2>*, void*, void*, REFIID, void**)>(
            slot(device, 73))(device, &direct, allocator, nullptr, __uuidof(ID3D12GraphicsCommandList), &list) == S_OK);
    REQUIRE(FromShimProc<HRESULT STDMETHODCALLTYPE(void*, UINT64, D3D12_FENCE_FLAGS, REFIID, void**)>(slot(device, 36))(
                device, 0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), &fence) == S_OK);

    // list 34, 32, 25, 50, 20, 21, 22 and 12: root signature, heaps, pipeline, target, topology, viewport,
    // scissor, then three vertices.
    FromShimProc<void STDMETHODCALLTYPE(void*, void*)>(slot(list, 34))(list, root);
    const std::array heaps{viewHeap};
    FromShimProc<void STDMETHODCALLTYPE(void*, UINT, void* const*)>(slot(list, 32))(list, 1, heaps.data());
    FromShimProc<void STDMETHODCALLTYPE(void*, void*)>(slot(list, 25))(list, pipeline);
    FromShimProc<void STDMETHODCALLTYPE(void*, UINT, const D3D12_CPU_DESCRIPTOR_HANDLE*, BOOL,
                                        const D3D12_CPU_DESCRIPTOR_HANDLE*)>(slot(list, 50))(list, 1, &target, FALSE,
                                                                                             nullptr);
    FromShimProc<void STDMETHODCALLTYPE(void*, D3D12_PRIMITIVE_TOPOLOGY)>(slot(list, 20))(
        list, D3D_PRIMITIVE_TOPOLOGY_POINTLIST);
    const D3D12_VIEWPORT viewport{.TopLeftX = 0, .TopLeftY = 0, .Width = 1, .Height = 1, .MinDepth = 0, .MaxDepth = 1};
    const D3D12_RECT scissor{.left = 0, .top = 0, .right = 1, .bottom = 1};
    FromShimProc<void STDMETHODCALLTYPE(void*, UINT, const D3D12_VIEWPORT*)>(slot(list, 21))(list, 1, &viewport);
    FromShimProc<void STDMETHODCALLTYPE(void*, UINT, const D3D12_RECT*)>(slot(list, 22))(list, 1, &scissor);
    FromShimProc<void STDMETHODCALLTYPE(void*, UINT, UINT, UINT, UINT)>(slot(list, 12))(list, 3, 1, 0, 0);
    REQUIRE(FromShimProc<HRESULT STDMETHODCALLTYPE(void*)>(slot(list, 9))(list) == S_OK);
    CHECK(hits("list::DrawInstanced with native shaders") == 0);
    CHECK(hits("list::DrawInstanced with a native graphics pipeline") == 0);
    const std::array lists{list};
    FromShimProc<void STDMETHODCALLTYPE(void*, UINT, void* const*)>(slot(queue, 10))(queue, 1, lists.data());
    REQUIRE(FromShimProc<HRESULT STDMETHODCALLTYPE(void*, void*, UINT64)>(slot(queue, 16))(queue, fence, 1) == S_OK);
    REQUIRE(FromShimProc<HRESULT STDMETHODCALLTYPE(void*, UINT64, HANDLE)>(slot(fence, 9))(fence, 1, nullptr) == S_OK);

    CHECK(std::vector(words.begin(), words.end()) == std::vector<uint32_t>{1, 2, 3, 0});
    for (void* const object : {list, allocator, fence, queue, targetHeap, viewHeap, pipeline, root, device})
    {
        std::ignore = FromShimProc<ULONG STDMETHODCALLTYPE(void*)>(slot(object, 2))(object);
    }
    // NOLINTEND(cppcoreguidelines-pro-bounds-pointer-arithmetic)
    int result = 0;
    CHECK(UnifiedMemory::Instance().Free(memory, 0, MEM_RELEASE, result));
    ResetShaderCache();
}

TEST_CASE("Console samplers, page pools, fence addresses and resource descriptions", "[graphics][console]")
{
    OpenEra::Core::Logger log;
    OpenEra::Kernel::StubRegistry stubs(log);
    ShimRegistry shims;
    REQUIRE(RegisterGraphicsShims(shims, &stubs));
    using CreateConsoleDevice = HRESULT WINAPI(IUnknown*, const void*, REFIID, void**);
    auto* const create = Shim<CreateConsoleDevice>(shims, "d3d12_xs.dll", "D3D12XboxCreateDevice");
    void* device = nullptr; // NOLINT(misc-const-correctness): written by the call.
    REQUIRE(create(nullptr, nullptr, __uuidof(ID3D12Device), &device) == S_OK);
    if (UnifiedMemory::Instance().Device() == nullptr)
    {
        SKIP("no Direct3D 12 device on this machine");
    }
    using Method = void (*)();
    // NOLINTBEGIN(cppcoreguidelines-pro-bounds-pointer-arithmetic): vtable slots
    const auto slot = [](void* object, size_t index) { return (*static_cast<Method* const*>(object))[index]; };
    using OpenEra::Kernel::StubKind;
    const auto hits = [&](const char* name) { return stubs.GetHitCount(StubKind::Win32Import, "d3d12_xs.dll", name); };

    // device 61: a console sampler description (bilinear, linear mips, clamp) into a sampler heap.
    const D3D12_DESCRIPTOR_HEAP_DESC samplerHeap{.Type = D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER,
                                                 .NumDescriptors = 2,
                                                 .Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE,
                                                 .NodeMask = 0};
    void* heap = nullptr; // NOLINT(misc-const-correctness): written by the call.
    REQUIRE(FromShimProc<HRESULT STDMETHODCALLTYPE(void*, const D3D12_DESCRIPTOR_HEAP_DESC*, REFIID, void**)>(
                slot(device, 14))(device, &samplerHeap, __uuidof(ID3D12DescriptorHeap), &heap) == S_OK);
    const auto start = FromShimProc<uint64_t STDMETHODCALLTYPE(void*)>(slot(heap, 9))(heap);
    std::array<uint32_t, 27> sampler{};
    sampler.at(1) = 1;
    sampler.at(2) = 1;
    sampler.at(3) = 2;
    sampler.at(6) = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sampler.at(7) = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sampler.at(8) = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sampler.at(10) = std::bit_cast<uint32_t>(1000.0F);
    using CreateSampler = void STDMETHODCALLTYPE(void*, const void*, D3D12_CPU_DESCRIPTOR_HANDLE);
    FromShimProc<CreateSampler>(slot(device, 61))(device, sampler.data(), D3D12_CPU_DESCRIPTOR_HANDLE{start});
    // device 24: copied to the next slot.
    const auto increment = FromShimProc<UINT STDMETHODCALLTYPE(void*, D3D12_DESCRIPTOR_HEAP_TYPE)>(slot(device, 15))(
        device, D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
    using CopySimple = void STDMETHODCALLTYPE(void*, UINT, D3D12_CPU_DESCRIPTOR_HANDLE, D3D12_CPU_DESCRIPTOR_HANDLE,
                                              D3D12_DESCRIPTOR_HEAP_TYPE);
    FromShimProc<CopySimple>(slot(device, 24))(device, 1, D3D12_CPU_DESCRIPTOR_HANDLE{start + increment},
                                               D3D12_CPU_DESCRIPTOR_HANDLE{start}, D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);

    // device 74 and 75: page pools are registered and unregistered by handle.
    using Register = HRESULT STDMETHODCALLTYPE(void*, uint64_t, uint32_t, uint64_t*);
    using Unregister = HRESULT STDMETHODCALLTYPE(void*, uint64_t);
    uint64_t pool = 0;
    REQUIRE(FromShimProc<Register>(slot(device, 74))(device, 0x10'0000'0000, 16, &pool) == S_OK);
    CHECK(pool != 0);
    uint64_t unaligned = 0;
    CHECK(FromShimProc<Register>(slot(device, 74))(device, 0x10'0000'1000, 16, &unaligned) == E_INVALIDARG);
    CHECK(FromShimProc<Unregister>(slot(device, 75))(device, pool) == S_OK);
    CHECK(FromShimProc<Unregister>(slot(device, 75))(device, pool) == E_INVALIDARG);

    // device 67 and 57: pipelines from native code are stand-ins; descriptions with no code are refused.
    const std::array<std::byte, 0x200> code{};
    const auto codeAddress = std::bit_cast<uint64_t>(code.data());
    std::array<uint64_t, 9> compute{}; // Root signature, header, shader record, code, metadata.
    compute.at(5) = codeAddress;
    compute.at(6) = code.size();
    std::array<uint64_t, 34> graphics{}; // Root signature, state, input layout, seven stages, one more word.
    graphics.at(9) = codeAddress;
    graphics.at(10) = code.size();
    using ConsolePipeline = HRESULT STDMETHODCALLTYPE(void*, const void*, REFIID, void**);
    for (const auto& [index, description] : {std::pair{size_t{67}, static_cast<const void*>(compute.data())},
                                             std::pair{size_t{57}, static_cast<const void*>(graphics.data())}})
    {
        void* pipeline = nullptr; // NOLINT(misc-const-correctness): written by the call.
        REQUIRE(FromShimProc<ConsolePipeline>(slot(device, index))(device, description, __uuidof(ID3D12PipelineState),
                                                                   &pipeline) == S_OK);
        REQUIRE(pipeline != nullptr);
        CHECK(FromShimProc<ULONG STDMETHODCALLTYPE(void*)>(slot(pipeline, 2))(pipeline) == 0);
    }
    CHECK(hits("device::CreateNativeComputePipeline native shaders") == 1);
    CHECK(hits("device::CreateNativeGraphicsPipeline native shaders") == 1);
    void* refused = &pool;
    const std::array<uint64_t, 34> empty{};
    CHECK(FromShimProc<ConsolePipeline>(slot(device, 67))(device, empty.data(), __uuidof(ID3D12PipelineState),
                                                          &refused) == E_INVALIDARG);
    CHECK(refused == nullptr);
    refused = &pool;
    CHECK(FromShimProc<ConsolePipeline>(slot(device, 57))(device, empty.data(), __uuidof(ID3D12PipelineState),
                                                          &refused) == E_INVALIDARG);
    CHECK(refused == nullptr);

    // fence 12: the fence's value in memory, kept up to date by CPU and GPU signals.
    void* fence = nullptr; // NOLINT(misc-const-correctness): written by the call.
    REQUIRE(FromShimProc<HRESULT STDMETHODCALLTYPE(void*, UINT64, D3D12_FENCE_FLAGS, REFIID, void**)>(slot(device, 36))(
                device, 1, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), &fence) == S_OK);
    const auto address = FromShimProc<uint64_t STDMETHODCALLTYPE(void*)>(slot(fence, 12))(fence);
    REQUIRE(address != 0);
    const auto value = [&] { return std::atomic_ref<uint64_t>(*std::bit_cast<uint64_t*>(address)).load(); };
    CHECK(value() == 1);
    REQUIRE(FromShimProc<HRESULT STDMETHODCALLTYPE(void*, UINT64)>(slot(fence, 10))(fence, 5) == S_OK);
    CHECK(value() == 5);
    const D3D12_COMMAND_QUEUE_DESC queueDesc{};
    void* queue = nullptr; // NOLINT(misc-const-correctness): written by the call.
    REQUIRE(FromShimProc<HRESULT STDMETHODCALLTYPE(void*, const D3D12_COMMAND_QUEUE_DESC*, REFIID, void**)>(
                slot(device, 8))(device, &queueDesc, __uuidof(ID3D12CommandQueue), &queue) == S_OK);
    REQUIRE(FromShimProc<HRESULT STDMETHODCALLTYPE(void*, void*, UINT64)>(slot(queue, 16))(queue, fence, 9) == S_OK);
    for (int wait = 0; wait < 2000 && value() != 9; ++wait)
    {
        Sleep(1);
    }
    CHECK(value() == 9);

    // device 108 and resource 10: sizes for D3D12_RESOURCE_DESC1, and a resource's description as made.
    const D3D12_RESOURCE_DESC1 texture{.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D,
                                       .Alignment = 0,
                                       .Width = 64,
                                       .Height = 64,
                                       .DepthOrArraySize = 1,
                                       .MipLevels = 1,
                                       .Format = DXGI_FORMAT_R8G8B8A8_UNORM,
                                       .SampleDesc = {.Count = 1, .Quality = 0},
                                       .Layout = static_cast<D3D12_TEXTURE_LAYOUT>(0x105),
                                       .Flags = D3D12_RESOURCE_FLAG_NONE,
                                       .SamplerFeedbackMipRegion = {.Width = 0, .Height = 0, .Depth = 0}};
    D3D12_RESOURCE_ALLOCATION_INFO info{};
    using AllocationInfo2 = D3D12_RESOURCE_ALLOCATION_INFO* STDMETHODCALLTYPE(D3D12_RESOURCE_ALLOCATION_INFO*, void*,
                                                                              UINT, UINT, const D3D12_RESOURCE_DESC1*,
                                                                              D3D12_RESOURCE_ALLOCATION_INFO1*);
    CHECK(FromShimProc<AllocationInfo2>(slot(device, 108))(&info, device, 0, 1, &texture, nullptr) == &info);
    CHECK(info.SizeInBytes >= uint64_t{64} * 64 * 4);
    CHECK(info.SizeInBytes < UINT32_MAX);
    const D3D12_HEAP_PROPERTIES heapProperties{.Type = D3D12_HEAP_TYPE_DEFAULT,
                                               .CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
                                               .MemoryPoolPreference = D3D12_MEMORY_POOL_UNKNOWN,
                                               .CreationNodeMask = 1,
                                               .VisibleNodeMask = 1};
    using CreateCommitted3 = HRESULT STDMETHODCALLTYPE(void*, const D3D12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS,
                                                       const D3D12_RESOURCE_DESC1*, UINT, const D3D12_CLEAR_VALUE*,
                                                       const void*, UINT, const DXGI_FORMAT*, REFIID, void**);
    void* resource = nullptr; // NOLINT(misc-const-correctness): written by the call.
    REQUIRE(FromShimProc<CreateCommitted3>(slot(device, 127))(device, &heapProperties, D3D12_HEAP_FLAG_NONE, &texture,
                                                              0, nullptr, nullptr, 0, nullptr, __uuidof(ID3D12Resource),
                                                              &resource) == S_OK);
    D3D12_RESOURCE_DESC described{};
    using GetDesc = D3D12_RESOURCE_DESC* STDMETHODCALLTYPE(void*, D3D12_RESOURCE_DESC*);
    CHECK(FromShimProc<GetDesc>(slot(resource, 10))(resource, &described) == &described);
    CHECK(static_cast<uint32_t>(described.Layout) == 0x105);
    CHECK(described.Width == 64);

    // A format the desktop can't give unordered access to still gets a size, without it.
    const D3D12_RESOURCE_DESC unordered{.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D,
                                        .Alignment = 0,
                                        .Width = 64,
                                        .Height = 64,
                                        .DepthOrArraySize = 1,
                                        .MipLevels = 1,
                                        .Format = DXGI_FORMAT_B5G5R5A1_UNORM,
                                        .SampleDesc = {.Count = 1, .Quality = 0},
                                        .Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN,
                                        .Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
    using AllocationInfo = D3D12_RESOURCE_ALLOCATION_INFO* STDMETHODCALLTYPE(D3D12_RESOURCE_ALLOCATION_INFO*, void*,
                                                                             UINT, UINT, const D3D12_RESOURCE_DESC*);
    FromShimProc<AllocationInfo>(slot(device, 25))(&info, device, 0, 1, &unordered);
    CHECK(info.SizeInBytes != UINT64_MAX);
    CHECK(hits("device::CreateNativeComputePipeline") == 1);
    CHECK(hits("device::CreateNativeGraphicsPipeline") == 1);

    for (void* const object : {resource, queue, fence, heap, device})
    {
        CHECK(FromShimProc<ULONG STDMETHODCALLTYPE(void*)>(slot(object, 2))(object) == 0);
    }
    // NOLINTEND(cppcoreguidelines-pro-bounds-pointer-arithmetic)
}

TEST_CASE("A device that isn't removed has no removal to describe", "[graphics][d3d12]")
{
    ComPtr<ID3D12Device> device;
    if (FAILED(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device))))
    {
        SKIP("no Direct3D 12 device on this machine");
    }
    CHECK(DescribeRemoval(*device.Get()).empty());
}

TEST_CASE("Console executions run lists and land their writes to title memory", "[graphics][console]")
{
    OpenEra::Core::Logger log;
    OpenEra::Kernel::StubRegistry stubs(log);
    ShimRegistry shims;
    REQUIRE(RegisterGraphicsShims(shims, &stubs));
    using CreateConsoleDevice = HRESULT WINAPI(IUnknown*, const void*, REFIID, void**);
    auto* const create = Shim<CreateConsoleDevice>(shims, "d3d12_xs.dll", "D3D12XboxCreateDevice");
    void* device = nullptr; // NOLINT(misc-const-correctness): written by the call.
    REQUIRE(create(nullptr, nullptr, __uuidof(ID3D12Device), &device) == S_OK);
    using Method = void (*)();
    // NOLINTBEGIN(cppcoreguidelines-pro-bounds-pointer-arithmetic): vtable slots
    const auto slot = [](void* object, size_t index) { return (*static_cast<Method* const*>(object))[index]; };
    const D3D12_COMMAND_QUEUE_DESC queueDesc{};
    void* queue = nullptr; // NOLINT(misc-const-correctness): written by the call.
    if (FromShimProc<HRESULT STDMETHODCALLTYPE(void*, const D3D12_COMMAND_QUEUE_DESC*, REFIID, void**)>(
            slot(device, 8))(device, &queueDesc, __uuidof(ID3D12CommandQueue), &queue) == E_NOTIMPL)
    {
        SKIP("no Direct3D 12 device on this machine");
    }
    void* allocator = nullptr; // NOLINT(misc-const-correctness): written by the call.
    REQUIRE(FromShimProc<HRESULT STDMETHODCALLTYPE(void*, D3D12_COMMAND_LIST_TYPE, REFIID, void**)>(slot(device, 9))(
                device, D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator), &allocator) == S_OK);
    const std::array<uint64_t, 2> listDesc{};
    using CreateList = HRESULT STDMETHODCALLTYPE(void*, const std::array<uint64_t, 2>*, void*, void*, REFIID, void**);
    void* list = nullptr; // NOLINT(misc-const-correctness): written by the call.
    REQUIRE(FromShimProc<CreateList>(slot(device, 73))(device, &listDesc, allocator, nullptr,
                                                       __uuidof(ID3D12GraphicsCommandList), &list) == S_OK);

    // list 71: a 32-bit value into memory the GPU can't address lands when the list is executed.
    uint32_t marker = 7; // NOLINT(misc-const-correctness): the list writes it through its address.
    using Write32 = void STDMETHODCALLTYPE(void*, uint64_t, UINT, UINT, UINT);
    FromShimProc<Write32>(slot(list, 71))(list, std::bit_cast<uint64_t>(&marker), 42, 0, 0);
    // list 146: barrier groups; 101: driver hints answer 0.
    FromShimProc<void STDMETHODCALLTYPE(void*, UINT, const void*)>(slot(list, 146))(list, 1, nullptr);
    CHECK(FromShimProc<uint64_t STDMETHODCALLTYPE(void*, uint64_t, uint64_t)>(slot(list, 101))(list, 1, 2) == 0);
    // list 20: a console-only topology is recorded and becomes a triangle list; a desktop one isn't recorded.
    using SetTopology = void STDMETHODCALLTYPE(void*, D3D12_PRIMITIVE_TOPOLOGY);
    constexpr auto kConsoleTopology = static_cast<D3D12_PRIMITIVE_TOPOLOGY>(17);
    FromShimProc<SetTopology>(slot(list, 20))(list, kConsoleTopology);
    FromShimProc<SetTopology>(slot(list, 20))(list, D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    constexpr auto kImport = OpenEra::Kernel::StubKind::Win32Import;
    CHECK(stubs.GetHitCount(kImport, "d3d12_xs.dll", "list::IASetPrimitiveTopology 17") == 1);
    CHECK(stubs.GetHitCount(kImport, "d3d12_xs.dll", "list::IASetPrimitiveTopology 5") == 0);
    REQUIRE(FromShimProc<HRESULT STDMETHODCALLTYPE(void*)>(slot(list, 9))(list) == S_OK);
    CHECK(marker == 7);

    // queue 35: the console's execution, (count, lists, frame token, flags).
    using ExecuteConsole = void STDMETHODCALLTYPE(void*, UINT, void* const*, uint64_t, UINT);
    const std::array<void*, 1> lists{list};
    FromShimProc<ExecuteConsole>(slot(queue, 35))(queue, 1, lists.data(), 0, 0);
    CHECK(marker == 42);

    // queue 34: the console's signal, with sync settings.
    void* fence = nullptr; // NOLINT(misc-const-correctness): written by the call.
    REQUIRE(FromShimProc<HRESULT STDMETHODCALLTYPE(void*, UINT64, D3D12_FENCE_FLAGS, REFIID, void**)>(slot(device, 36))(
                device, 0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), &fence) == S_OK);
    using SignalConsole = HRESULT STDMETHODCALLTYPE(void*, void*, UINT64, const void*, const void*);
    REQUIRE(FromShimProc<SignalConsole>(slot(queue, 34))(queue, fence, 3, nullptr, nullptr) == S_OK);
    for (int wait = 0; wait < 2000 && FromShimProc<UINT64 STDMETHODCALLTYPE(void*)>(slot(fence, 8))(fence) != 3; ++wait)
    {
        Sleep(1);
    }
    CHECK(FromShimProc<UINT64 STDMETHODCALLTYPE(void*)>(slot(fence, 8))(fence) == 3);

    for (void* const object : {fence, list, allocator, queue, device})
    {
        CHECK(FromShimProc<ULONG STDMETHODCALLTYPE(void*)>(slot(object, 2))(object) == 0);
    }
    // NOLINTEND(cppcoreguidelines-pro-bounds-pointer-arithmetic)
}
