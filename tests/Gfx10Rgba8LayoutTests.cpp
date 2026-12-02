#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <format>
#include <iostream>
#include <limits>
#include <memory>
#include <span>
#include <string_view>
#include <vector>

#include <Windows.h>
#include <catch2/catch_test_macros.hpp>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include "Graphics/DxgiFactory.h"
#include "Graphics/Gfx10Rgba8Layout.h"

using Microsoft::WRL::ComPtr;
using OpenEra::Graphics::Gfx10Rgba8Layout;

namespace
{
constexpr size_t kBytesPerTexel = 4;
constexpr std::byte kPadding{0xA5};
constexpr uint32_t kOddWidth = 263;
constexpr uint32_t kOddHeight = 137;

std::vector<std::byte> Pattern(uint32_t width, uint32_t height)
{
    std::vector<std::byte> bytes(width * kBytesPerTexel * height);
    for (uint32_t y = 0; y < height; ++y)
    {
        for (uint32_t x = 0; x < width; ++x)
        {
            const size_t offset = ((static_cast<size_t>(y) * width) + x) * kBytesPerTexel;
            bytes.at(offset) = static_cast<std::byte>(static_cast<uint8_t>((x * 11) + (y * 5)));
            bytes.at(offset + 1) = static_cast<std::byte>(static_cast<uint8_t>(x ^ (y * 17)));
            bytes.at(offset + 2) = static_cast<std::byte>(static_cast<uint8_t>((x * 3) + (y * 23)));
            bytes.at(offset + 3) = static_cast<std::byte>(static_cast<uint8_t>(x + (y * 7) + 128));
        }
    }
    return bytes;
}

uint64_t Fnv1a(std::span<const std::byte> bytes)
{
    uint64_t hash = 14695981039346656037ULL;
    for (const auto byte : bytes)
    {
        hash = (hash ^ std::to_integer<uint64_t>(byte)) * 1099511628211ULL;
    }
    return hash;
}

bool RowsMatch(std::span<const std::byte> packed, std::span<const std::byte> pitched, size_t rowBytes, size_t rowPitch,
               uint32_t height)
{
    for (uint32_t y = 0; y < height; ++y)
    {
        if (!std::ranges::equal(packed.subspan(y * rowBytes, rowBytes), pitched.subspan(y * rowPitch, rowBytes)))
        {
            return false;
        }
    }
    return true;
}

ComPtr<ID3D12Resource> Committed(ID3D12Device& device, const D3D12_RESOURCE_DESC& desc, D3D12_HEAP_TYPE type,
                                 D3D12_RESOURCE_STATES state)
{
    const D3D12_HEAP_PROPERTIES heap{.Type = type,
                                     .CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
                                     .MemoryPoolPreference = D3D12_MEMORY_POOL_UNKNOWN,
                                     .CreationNodeMask = 1,
                                     .VisibleNodeMask = 1};
    ComPtr<ID3D12Resource> resource;
    REQUIRE(SUCCEEDED(
        device.CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, state, nullptr, IID_PPV_ARGS(&resource))));
    return resource;
}

ComPtr<ID3D12Device> CreateDevice(IDXGIAdapter& adapter)
{
    ComPtr<ID3D12Device> device;
    REQUIRE(SUCCEEDED(D3D12CreateDevice(&adapter, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device))));
    return device;
}

// Microsoft Learn: Uploading texture data through buffers.
// https://learn.microsoft.com/windows/win32/direct3d12/upload-and-readback-of-texture-data
void CopyThroughTexture(ID3D12Device& device, ID3D12Resource& upload, ID3D12Resource& texture, ID3D12Resource& readback,
                        const D3D12_PLACED_SUBRESOURCE_FOOTPRINT& footprint)
{
    const D3D12_COMMAND_QUEUE_DESC desc{};
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Fence> fence;
    REQUIRE(SUCCEEDED(device.CreateCommandQueue(&desc, IID_PPV_ARGS(&queue))));
    REQUIRE(SUCCEEDED(device.CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator))));
    REQUIRE(SUCCEEDED(
        device.CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS(&list))));
    REQUIRE(SUCCEEDED(device.CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))));
    const std::unique_ptr<void, decltype(&CloseHandle)> done{CreateEventW(nullptr, FALSE, FALSE, nullptr),
                                                             &CloseHandle};
    REQUIRE(done != nullptr);

    const D3D12_TEXTURE_COPY_LOCATION uploadLocation{
        .pResource = &upload, .Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, .PlacedFootprint = footprint};
    const D3D12_TEXTURE_COPY_LOCATION textureLocation{
        .pResource = &texture, .Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, .SubresourceIndex = 0};
    const D3D12_TEXTURE_COPY_LOCATION readbackLocation{
        .pResource = &readback, .Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, .PlacedFootprint = footprint};
    list->CopyTextureRegion(&textureLocation, 0, 0, 0, &uploadLocation, nullptr);
    const D3D12_RESOURCE_BARRIER barrier{.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION,
                                         .Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE,
                                         .Transition = {.pResource = &texture,
                                                        .Subresource = 0,
                                                        .StateBefore = D3D12_RESOURCE_STATE_COPY_DEST,
                                                        .StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE}};
    list->ResourceBarrier(1, &barrier);
    list->CopyTextureRegion(&readbackLocation, 0, 0, 0, &textureLocation, nullptr);
    REQUIRE(SUCCEEDED(list->Close()));

    const std::array<ID3D12CommandList*, 1> lists{list.Get()};
    queue->ExecuteCommandLists(1, lists.data());
    REQUIRE(SUCCEEDED(queue->Signal(fence.Get(), 1)));
    REQUIRE(SUCCEEDED(fence->SetEventOnCompletion(1, done.get())));
    REQUIRE(WaitForSingleObject(done.get(), 30000) == WAIT_OBJECT_0);
    REQUIRE(SUCCEEDED(device.GetDeviceRemovedReason()));
}

void CheckD3D12Transfer(ID3D12Device& device, uint32_t width, uint32_t height, uint64_t referenceHash)
{
    using Clock = std::chrono::steady_clock;
    using Milliseconds = std::chrono::duration<double, std::milli>;

    const auto layout = Gfx10Rgba8Layout::Create(width, height);
    REQUIRE(layout.has_value());
    const auto expected = Pattern(width, height);
    const size_t rowBytes = width * kBytesPerTexel;
    std::vector<std::byte> tiled(layout->TiledSize(), kPadding);
    REQUIRE(layout->Retile(expected, tiled, rowBytes));
    REQUIRE(Fnv1a(tiled) == referenceHash);
    std::vector<std::byte> retiled(layout->TiledSize(), kPadding);

    const D3D12_RESOURCE_DESC textureDesc{.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D,
                                          .Alignment = 0,
                                          .Width = width,
                                          .Height = height,
                                          .DepthOrArraySize = 1,
                                          .MipLevels = 1,
                                          .Format = DXGI_FORMAT_R8G8B8A8_UNORM,
                                          .SampleDesc = {.Count = 1, .Quality = 0},
                                          .Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN,
                                          .Flags = D3D12_RESOURCE_FLAG_NONE};
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
    uint64_t footprintBytes = 0;
    device.GetCopyableFootprints(&textureDesc, 0, 1, 0, &footprint, nullptr, nullptr, &footprintBytes);
    const size_t pitch = footprint.Footprint.RowPitch;
    REQUIRE(layout->LinearSize(pitch) == footprintBytes);
    footprint.Offset = D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT;
    const size_t bufferBytes = footprint.Offset + footprintBytes;
    const D3D12_RESOURCE_DESC bufferDesc{.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER,
                                         .Alignment = 0,
                                         .Width = bufferBytes,
                                         .Height = 1,
                                         .DepthOrArraySize = 1,
                                         .MipLevels = 1,
                                         .Format = DXGI_FORMAT_UNKNOWN,
                                         .SampleDesc = {.Count = 1, .Quality = 0},
                                         .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                                         .Flags = D3D12_RESOURCE_FLAG_NONE};
    const auto texture = Committed(device, textureDesc, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COPY_DEST);
    const auto upload = Committed(device, bufferDesc, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
    const auto readback = Committed(device, bufferDesc, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
    const D3D12_RANGE noAccess{.Begin = 0, .End = 0};
    const D3D12_RANGE access{.Begin = footprint.Offset, .End = bufferBytes};
    void* mapped = nullptr;
    REQUIRE(SUCCEEDED(upload->Map(0, &noAccess, &mapped)));
    const auto uploadBytes = std::span(static_cast<std::byte*>(mapped), bufferBytes).subspan(footprint.Offset);
    const auto detileBegin = Clock::now();
    const bool uploaded = layout->Detile(tiled, uploadBytes, pitch);
    const auto detileEnd = Clock::now();
    upload->Unmap(0, &access);
    REQUIRE(uploaded);

    CopyThroughTexture(device, *upload.Get(), *texture.Get(), *readback.Get(), footprint);
    const auto transferEnd = Clock::now();
    REQUIRE(SUCCEEDED(readback->Map(0, &access, &mapped)));
    const auto readbackBytes = std::span(static_cast<const std::byte*>(mapped), bufferBytes).subspan(footprint.Offset);
    const auto retileBegin = Clock::now();
    const bool restored = layout->Retile(readbackBytes, retiled, pitch);
    const auto retileEnd = Clock::now();
    const bool rowsMatch = RowsMatch(expected, readbackBytes, rowBytes, pitch, height);
    readback->Unmap(0, &noAccess);
    REQUIRE(restored);
    REQUIRE(rowsMatch);
    REQUIRE(retiled == tiled);

    std::cout << std::format("{}x{} pitch={} bytes, CPU detile={:.3f} ms, D3D12 copy setup+wait={:.3f} ms, "
                             "CPU retile={:.3f} ms\n",
                             width, height, pitch, Milliseconds(detileEnd - detileBegin).count(),
                             Milliseconds(transferEnd - detileEnd).count(),
                             Milliseconds(retileEnd - retileBegin).count());
}

// Generated by AMD AddrLib in Mesa 25.1.0, using Addr2ComputeSurfaceInfo and
// Addr2ComputeSurfaceAddrFromCoord on Navi 21 (same results on Navi 10).
// FNV-1a over each full tiled allocation populated with Pattern() over an 0xA5 fill.
constexpr uint64_t kOddHash = 0x451597770D2E9BB1;
constexpr uint64_t k1080pHash = 0xD4187C921778CC25;
constexpr uint64_t k4kHash = 0x911F873E204B8125;
} // namespace

TEST_CASE("GFX10 RGBA8 layout matches AMD AddrLib", "[graphics][texture-layout]")
{
    const auto layout = Gfx10Rgba8Layout::Create(kOddWidth, kOddHeight);
    REQUIRE(layout.has_value());
    CHECK(layout->TiledPitchInTexels() == 384);
    CHECK(layout->TiledSize() == 393216);
    CHECK(layout->TiledOffset(3, 5) == 92);
    CHECK(layout->TiledOffset(127, 127) == 65532);
    CHECK(layout->TiledOffset(128, 0) == 65536);
    CHECK(layout->TiledOffset(0, 128) == 196608);
    CHECK(layout->TiledOffset(256, 128) == 327680);
    CHECK(layout->TiledOffset(262, 136) == 328072);
    CHECK_FALSE(layout->TiledOffset(kOddWidth, 0).has_value());
    CHECK_FALSE(layout->TiledOffset(0, kOddHeight).has_value());

    constexpr size_t kRowBytes = kOddWidth * kBytesPerTexel;
    constexpr size_t kLinearPitch = 1280;
    const auto pattern = Pattern(kOddWidth, kOddHeight);
    const auto linearSize = layout->LinearSize(kLinearPitch);
    REQUIRE(linearSize == 175132);
    std::vector<std::byte> tiled(layout->TiledSize(), kPadding);
    std::vector<std::byte> linear(*linearSize, kPadding);
    REQUIRE(layout->Retile(pattern, tiled, kRowBytes));
    CHECK(Fnv1a(tiled) == kOddHash);
    REQUIRE(layout->Detile(tiled, linear, kLinearPitch));
    CHECK(RowsMatch(pattern, linear, kRowBytes, kLinearPitch, kOddHeight));
    for (uint32_t y = 0; y < kOddHeight - 1; ++y)
    {
        const auto padding = std::span(linear).subspan((y * kLinearPitch) + kRowBytes, kLinearPitch - kRowBytes);
        REQUIRE(std::ranges::all_of(padding, [](std::byte value) { return value == kPadding; }));
    }
    std::vector<std::byte> restored(layout->TiledSize(), kPadding);
    REQUIRE(layout->Retile(linear, restored, kLinearPitch));
    CHECK(restored == tiled);
}

TEST_CASE("GFX10 RGBA8 layout validates footprints before copying", "[graphics][texture-layout]")
{
    constexpr size_t kMaxSize = std::numeric_limits<size_t>::max();
    constexpr uint32_t kMaxDimension = std::numeric_limits<uint32_t>::max();
    CHECK_FALSE(Gfx10Rgba8Layout::Create(0, 1).has_value());
    CHECK_FALSE(Gfx10Rgba8Layout::Create(1, 0).has_value());
    CHECK_FALSE(Gfx10Rgba8Layout::Create(kMaxDimension, kMaxDimension).has_value());
    const auto single = Gfx10Rgba8Layout::Create(1, 1);
    REQUIRE(single.has_value());
    CHECK(single->LinearSize(kMaxSize) == 4);

    const auto layout = Gfx10Rgba8Layout::Create(2, 2);
    REQUIRE(layout.has_value());
    CHECK_FALSE(layout->LinearSize(7).has_value());
    CHECK_FALSE(layout->LinearSize(kMaxSize).has_value());
    std::vector<std::byte> tiled(layout->TiledSize(), kPadding);
    const std::vector<std::byte> shortTiled(layout->TiledSize() - 1);
    const std::vector<std::byte> input(16);
    std::vector<std::byte> linear(16, kPadding);
    CHECK_FALSE(layout->Detile(shortTiled, linear, 8));
    CHECK_FALSE(layout->Detile(tiled, std::span(linear).first(15), 8));
    CHECK_FALSE(layout->Detile(tiled, linear, 7));
    CHECK_FALSE(layout->Retile(std::span(input).first(15), tiled, 8));
    CHECK_FALSE(layout->Retile(input, std::span(tiled).first(tiled.size() - 1), 8));
    CHECK_FALSE(layout->Retile(input, tiled, kMaxSize));
    CHECK_FALSE(layout->Detile(tiled, std::span(tiled).subspan(8, 16), 8));
    CHECK_FALSE(layout->Retile(std::span(tiled).subspan(8, 16), tiled, 8));
    CHECK(std::ranges::all_of(tiled, [](std::byte value) { return value == kPadding; }));
    CHECK(std::ranges::all_of(linear, [](std::byte value) { return value == kPadding; }));
}

TEST_CASE("GFX10 RGBA8 layout uploads and reads back through D3D12 WARP", "[graphics][texture-layout]")
{
    ComPtr<IDXGIFactory4> factory;
    ComPtr<IDXGIAdapter> adapter;
    REQUIRE(SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))));
    REQUIRE(SUCCEEDED(factory->EnumWarpAdapter(IID_PPV_ARGS(&adapter))));
    const auto device = CreateDevice(*adapter.Get());
    CheckD3D12Transfer(*device.Get(), kOddWidth, kOddHeight, kOddHash);
}

// Opt in by selecting this tag and supplying the exact DXGI adapter name.
TEST_CASE("GFX10 RGBA8 layout uploads and reads back through a selected D3D12 adapter", "[.hardware-texture-layout]")
{
    std::array<char, 512> name{};
    const DWORD length =
        GetEnvironmentVariableA("OPENERA_TEXTURE_TEST_ADAPTER", name.data(), static_cast<DWORD>(name.size()));
    REQUIRE(length > 0);
    REQUIRE(length < name.size());
    const std::string_view selected(name.data(), length);
    ComPtr<IDXGIFactory1> factory;
    REQUIRE(SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))));
    const auto adapters = OpenEra::Graphics::DescribeAdapters(*factory.Get());
    const auto matches = [selected](const OpenEra::Graphics::AdapterInfo& candidate)
    { return !candidate.Software && candidate.Description == selected; };
    REQUIRE(std::ranges::count_if(adapters, matches) == 1);
    const auto index = static_cast<UINT>(std::ranges::find_if(adapters, matches) - adapters.begin());
    ComPtr<IDXGIAdapter1> adapter;
    REQUIRE(SUCCEEDED(factory->EnumAdapters1(index, &adapter)));
    DXGI_ADAPTER_DESC1 desc{};
    REQUIRE(SUCCEEDED(adapter->GetDesc1(&desc)));
    const auto device = CreateDevice(*adapter.Get());
    const auto luid = device->GetAdapterLuid();
    REQUIRE(luid.HighPart == desc.AdapterLuid.HighPart);
    REQUIRE(luid.LowPart == desc.AdapterLuid.LowPart);
    std::cout << std::format("D3D12 adapter: {} (vendor={:04X}, device={:04X})\n", selected, desc.VendorId,
                             desc.DeviceId);
    CheckD3D12Transfer(*device.Get(), kOddWidth, kOddHeight, kOddHash);
    CheckD3D12Transfer(*device.Get(), 1920, 1080, k1080pHash);
    CheckD3D12Transfer(*device.Get(), 3840, 2160, k4kHash);
}
