// Hand-assembled RDNA2 shaders, translated and compiled, drawing through Direct3D 12 on WARP: the pixels show
// what the translated instructions computed.
#include <array>
#include <bit>
#include <cstdint>
#include <cstring>
#include <initializer_list>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include <Windows.h>
#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <wrl/client.h>

#include "Graphics/Rdna2Translator.h"
#include "Graphics/ShaderCompiler.h"
#include "Graphics/ShaderMemory.h"
#include "Support/Rdna2Assembler.h"

using namespace OpenEra::Graphics;
using namespace OpenEra::Tests::Rdna2;
using Microsoft::WRL::ComPtr;

namespace
{
constexpr uint32_t kSize = 4;
using Pixel = std::array<float, 4>;
// Where the test's memory is, as title GPU addresses; its first words are the draw's user data.
constexpr uint64_t kTitle = 0x12'3450'0000;
constexpr uint64_t kMemoryBytes = 0x1'0000;
constexpr uint32_t kPixelUserData = UserDataOffset(ShaderStage::Pixel) / 4;

std::optional<std::vector<std::byte>> Compile(std::span<const uint32_t> code, ShaderStage stage,
                                              std::vector<std::string>* unsupported = nullptr)
{
    const auto hlsl = TranslateRdna2(code, {.Stage = stage});
    REQUIRE(hlsl);
    if (unsupported != nullptr)
    {
        *unsupported = hlsl->Unsupported;
    }
    auto compiled = CompileHlsl(hlsl->Source, hlsl->Profile);
    INFO(hlsl->Source);
    INFO(compiled.Errors);
    REQUIRE_FALSE(compiled.Dxil.empty());
    return std::move(compiled.Dxil);
}

// A WARP device, if this machine has one that runs the translated shaders (shader model 6.0, 64-bit integers).
ComPtr<ID3D12Device> WarpDevice()
{
    ComPtr<IDXGIFactory4> factory;
    ComPtr<IDXGIAdapter> adapter;
    ComPtr<ID3D12Device> device;
    if (FAILED(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory))) ||
        FAILED(factory->EnumWarpAdapter(IID_PPV_ARGS(&adapter))) ||
        FAILED(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device))))
    {
        return nullptr;
    }
    D3D12_FEATURE_DATA_SHADER_MODEL model{D3D_SHADER_MODEL_6_0};
    D3D12_FEATURE_DATA_D3D12_OPTIONS1 options{};
    if (FAILED(device->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &model, sizeof(model))) ||
        FAILED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS1, &options, sizeof(options))) ||
        options.Int64ShaderOps == FALSE)
    {
        return nullptr;
    }
    return device;
}

// Draws the full-screen triangle with `pixelCode` into a 4x4 RGBA32F target; the pixels, row by row. `memory`
// starts at kTitle, and the pixel shader's user SGPRs are its words from kPixelUserData on.
std::vector<Pixel> Render(std::span<const uint32_t> pixelCode, std::span<const uint32_t> memory = {})
{
    const auto device = WarpDevice();
    if (device == nullptr)
    {
        SKIP("no WARP device with shader model 6.0 and 64-bit integers");
    }
    if (!ShaderCompilerAvailable())
    {
        SKIP("dxcompiler.dll isn't beside the tests");
    }
    const auto vertex = Compile(FullScreenVertexShader(), ShaderStage::Vertex);
    const auto pixel = Compile(pixelCode, ShaderStage::Pixel);

    const D3D12_ROOT_SIGNATURE_DESC rootDesc{};
    ComPtr<ID3DBlob> serialized;
    REQUIRE(SUCCEEDED(D3D12SerializeRootSignature(&rootDesc, D3D_ROOT_SIGNATURE_VERSION_1, &serialized, nullptr)));
    uint32_t first = 0;
    const auto extended = ExtendRootSignature(
        std::span(static_cast<const std::byte*>(serialized->GetBufferPointer()), serialized->GetBufferSize()), first);
    REQUIRE(extended);
    ComPtr<ID3D12RootSignature> root;
    REQUIRE(SUCCEEDED(device->CreateRootSignature(0, extended->data(), extended->size(), IID_PPV_ARGS(&root))));

    // The memory, CPU-cached and GPU-visible as unified memory is, with views in a shader-visible heap.
    ShaderMemory shaderMemory;
    REQUIRE(shaderMemory.Attach(*device.Get()));
    const D3D12_HEAP_PROPERTIES cached{.Type = D3D12_HEAP_TYPE_CUSTOM,
                                       .CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_WRITE_BACK,
                                       .MemoryPoolPreference = D3D12_MEMORY_POOL_L0,
                                       .CreationNodeMask = 0,
                                       .VisibleNodeMask = 0};
    D3D12_RESOURCE_DESC memoryDesc{};
    memoryDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    memoryDesc.Width = kMemoryBytes;
    memoryDesc.Height = 1;
    memoryDesc.DepthOrArraySize = 1;
    memoryDesc.MipLevels = 1;
    memoryDesc.SampleDesc.Count = 1;
    memoryDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    memoryDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    ComPtr<ID3D12Resource> memoryBuffer;
    REQUIRE(SUCCEEDED(device->CreateCommittedResource(&cached, D3D12_HEAP_FLAG_NONE, &memoryDesc,
                                                      D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
                                                      IID_PPV_ARGS(&memoryBuffer))));
    void* memoryWords = nullptr;
    REQUIRE(SUCCEEDED(memoryBuffer->Map(0, nullptr, &memoryWords)));
    REQUIRE(memory.size_bytes() <= kMemoryBytes);
    std::memcpy(memoryWords, memory.data(), memory.size_bytes());
    REQUIRE(shaderMemory.Map(kTitle, kMemoryBytes, *memoryBuffer.Get(), 0));
    D3D12_DESCRIPTOR_HEAP_DESC viewsDesc{};
    viewsDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    viewsDesc.NumDescriptors = ShaderMemory::kViews;
    viewsDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    ComPtr<ID3D12DescriptorHeap> views;
    REQUIRE(SUCCEEDED(device->CreateDescriptorHeap(&viewsDesc, IID_PPV_ARGS(&views))));
    shaderMemory.AddViewTable(views->GetCPUDescriptorHandleForHeapStart());

    D3D12_GRAPHICS_PIPELINE_STATE_DESC pipelineDesc{}; // NOLINT(bugprone-invalid-enum-default-initialization)
    pipelineDesc.pRootSignature = root.Get();
    pipelineDesc.VS = {.pShaderBytecode = vertex->data(), .BytecodeLength = vertex->size()};
    pipelineDesc.PS = {.pShaderBytecode = pixel->data(), .BytecodeLength = pixel->size()};
    pipelineDesc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    pipelineDesc.SampleMask = UINT_MAX;
    pipelineDesc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    pipelineDesc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    pipelineDesc.RasterizerState.DepthClipEnable = TRUE;
    pipelineDesc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pipelineDesc.NumRenderTargets = 1;
    pipelineDesc.RTVFormats[0] = DXGI_FORMAT_R32G32B32A32_FLOAT;
    pipelineDesc.SampleDesc.Count = 1;
    ComPtr<ID3D12PipelineState> pipeline;
    REQUIRE(SUCCEEDED(device->CreateGraphicsPipelineState(&pipelineDesc, IID_PPV_ARGS(&pipeline))));

    const auto heap = [](D3D12_HEAP_TYPE type)
    {
        return D3D12_HEAP_PROPERTIES{.Type = type,
                                     .CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
                                     .MemoryPoolPreference = D3D12_MEMORY_POOL_UNKNOWN,
                                     .CreationNodeMask = 0,
                                     .VisibleNodeMask = 0};
    };
    const auto defaultHeap = heap(D3D12_HEAP_TYPE_DEFAULT);
    const auto readbackHeap = heap(D3D12_HEAP_TYPE_READBACK);
    D3D12_RESOURCE_DESC targetDesc{};
    targetDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    targetDesc.Width = kSize;
    targetDesc.Height = kSize;
    targetDesc.DepthOrArraySize = 1;
    targetDesc.MipLevels = 1;
    targetDesc.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
    targetDesc.SampleDesc.Count = 1;
    targetDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    ComPtr<ID3D12Resource> target;
    REQUIRE(
        SUCCEEDED(device->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &targetDesc,
                                                  D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&target))));
    constexpr uint32_t kPitch = D3D12_TEXTURE_DATA_PITCH_ALIGNMENT;
    D3D12_RESOURCE_DESC bufferDesc{};
    bufferDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bufferDesc.Width = uint64_t{kPitch} * kSize;
    bufferDesc.Height = 1;
    bufferDesc.DepthOrArraySize = 1;
    bufferDesc.MipLevels = 1;
    bufferDesc.SampleDesc.Count = 1;
    bufferDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ComPtr<ID3D12Resource> readback;
    REQUIRE(
        SUCCEEDED(device->CreateCommittedResource(&readbackHeap, D3D12_HEAP_FLAG_NONE, &bufferDesc,
                                                  D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&readback))));

    D3D12_DESCRIPTOR_HEAP_DESC heapDesc{};
    heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    heapDesc.NumDescriptors = 1;
    ComPtr<ID3D12DescriptorHeap> rtvHeap;
    REQUIRE(SUCCEEDED(device->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&rtvHeap))));
    const auto rtv = rtvHeap->GetCPUDescriptorHandleForHeapStart();
    device->CreateRenderTargetView(target.Get(), nullptr, rtv);

    const D3D12_COMMAND_QUEUE_DESC queueDesc{};
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    REQUIRE(SUCCEEDED(device->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(&queue))));
    REQUIRE(SUCCEEDED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator))));
    REQUIRE(SUCCEEDED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), pipeline.Get(),
                                                IID_PPV_ARGS(&list))));
    constexpr std::array<float, 4> kClear{0.0f, 0.0f, 0.0f, 0.0f};
    list->ClearRenderTargetView(rtv, kClear.data(), 0, nullptr);
    list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
    const D3D12_VIEWPORT viewport{.TopLeftX = 0.0f,
                                  .TopLeftY = 0.0f,
                                  .Width = static_cast<float>(kSize),
                                  .Height = static_cast<float>(kSize),
                                  .MinDepth = 0.0f,
                                  .MaxDepth = 1.0f};
    const D3D12_RECT scissor{.left = 0, .top = 0, .right = kSize, .bottom = kSize};
    list->RSSetViewports(1, &viewport);
    list->RSSetScissorRects(1, &scissor);
    list->SetGraphicsRootSignature(root.Get());
    std::array<ID3D12DescriptorHeap*, 1> heaps{views.Get()};
    list->SetDescriptorHeaps(1, heaps.data());
    list->SetGraphicsRootDescriptorTable(first, views->GetGPUDescriptorHandleForHeapStart());
    list->SetGraphicsRootShaderResourceView(first + 1, shaderMemory.PageTable());
    const std::array<uint32_t, 2> userData{static_cast<uint32_t>(kTitle), static_cast<uint32_t>(kTitle >> 32)};
    list->SetGraphicsRoot32BitConstants(first + 2, 2, userData.data(), 0);
    list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    list->DrawInstanced(3, 1, 0, 0);
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Transition = {.pResource = target.Get(),
                          .Subresource = 0,
                          .StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET,
                          .StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE};
    list->ResourceBarrier(1, &barrier);
    D3D12_TEXTURE_COPY_LOCATION source{};
    source.pResource = target.Get();
    source.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    source.SubresourceIndex = 0;
    D3D12_TEXTURE_COPY_LOCATION destination{};
    destination.pResource = readback.Get();
    destination.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    destination.PlacedFootprint.Footprint = {
        .Format = DXGI_FORMAT_R32G32B32A32_FLOAT, .Width = kSize, .Height = kSize, .Depth = 1, .RowPitch = kPitch};
    list->CopyTextureRegion(&destination, 0, 0, 0, &source, nullptr);
    REQUIRE(SUCCEEDED(list->Close()));
    std::array<ID3D12CommandList*, 1> lists{list.Get()};
    queue->ExecuteCommandLists(1, lists.data());

    ComPtr<ID3D12Fence> fence;
    REQUIRE(SUCCEEDED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))));
    REQUIRE(SUCCEEDED(queue->Signal(fence.Get(), 1)));
    auto* const done = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    REQUIRE(done != nullptr);
    REQUIRE(SUCCEEDED(fence->SetEventOnCompletion(1, done)));
    WaitForSingleObject(done, INFINITE);
    CloseHandle(done);

    void* mapped = nullptr;
    REQUIRE(SUCCEEDED(readback->Map(0, nullptr, &mapped)));
    const auto bytes = std::span(static_cast<const std::byte*>(mapped), bufferDesc.Width);
    std::vector<Pixel> pixels(size_t{kSize} * kSize);
    for (uint32_t row = 0; row < kSize; ++row)
    {
        std::memcpy(pixels.at(size_t{row} * kSize).data(), bytes.subspan(size_t{row} * kPitch).data(),
                    sizeof(Pixel) * kSize);
    }
    readback->Unmap(0, nullptr);
    memoryBuffer->Unmap(0, nullptr);
    return pixels;
}

// A pixel shader that runs `body`, then exports v2..v5 to mrt0.
std::vector<uint32_t> PixelShader(Program body)
{
    body.Export(0, 2).Sopp("s_endpgm");
    return body.Words;
}

void CheckEveryPixel(const std::vector<Pixel>& pixels, const Pixel& expected)
{
    REQUIRE(pixels.size() == size_t{kSize} * kSize);
    for (const auto& pixel : pixels)
    {
        for (size_t channel = 0; channel < 4; ++channel)
        {
            CHECK(pixel.at(channel) == Catch::Approx(expected.at(channel)));
        }
    }
}
} // namespace

TEST_CASE("A hand-assembled vertex and pixel shader pair renders", "[graphics][shaders][rdna2]")
{
    // The pixel shader interpolates param0 into v2..v5 and exports it.
    Program pixel;
    for (uint32_t channel = 0; channel < 4; ++channel)
    {
        pixel.Interp("v_interp_p1_f32", 2 + channel, V(0), 0, channel)
            .Interp("v_interp_p2_f32", 2 + channel, V(1), 0, channel);
    }
    CheckEveryPixel(Render(PixelShader(pixel)), {0.25f, 0.5f, 0.75f, 1.0f});
}

TEST_CASE("Scalar instructions run", "[graphics][shaders][rdna2]")
{
    Program body;
    body.Sop1("s_mov_b32", S(0), Int(7))
        .Sop2("s_add_u32", S(1), S(0), Int(5))  // 12
        .Sop2("s_lshl_b32", S(2), S(1), Int(1)) // 24
        .Sopc("s_cmp_eq_u32", S(2), Int(24))
        .Sop2("s_cselect_b32", S(3), Int(1), Int(0)) // 1
        .Sopk("s_movk_i32", S(4), 0xFFFD)            // -3
        .Sop1("s_abs_i32", S(5), S(4))               // 3
        .Sopk("s_mulk_i32", S(5), 3)                 // 9
        .Vop1("v_cvt_f32_u32", 2, S(2))
        .Vop1("v_cvt_f32_u32", 3, S(3))
        .Vop1("v_cvt_f32_u32", 4, S(5))
        .Vop1("v_cvt_f32_i32", 5, S(4));
    CheckEveryPixel(Render(PixelShader(body)), {24.0f, 1.0f, 9.0f, -3.0f});
}

TEST_CASE("Branches and loops run", "[graphics][shaders][rdna2]")
{
    Program body;
    body.Sop1("s_mov_b32", S(0), Int(0)).Sop1("s_mov_b32", S(1), Int(0));
    const size_t loop = body.Words.size();
    body.Sop2("s_add_u32", S(0), S(0), Int(1)).Sop2("s_add_u32", S(1), S(1), S(0)).Sopc("s_cmp_lt_u32", S(0), Int(5));
    body.Sopp("s_cbranch_scc1", body.BranchTo(loop)); // s0 = 5, s1 = 1 + 2 + 3 + 4 + 5
    // A forward branch over an instruction.
    body.Vop1("v_mov_b32", 4, kOne);
    body.Sopp("s_branch", body.BranchTo(body.Words.size() + 2));
    body.Vop1("v_mov_b32", 4, kTwo);
    body.Vop1("v_cvt_f32_u32", 2, S(0)).Vop1("v_cvt_f32_u32", 3, S(1)).Vop1("v_mov_b32", 5, kFour);
    CheckEveryPixel(Render(PixelShader(body)), {5.0f, 15.0f, 1.0f, 4.0f});
}

TEST_CASE("EXEC masks vector writes", "[graphics][shaders][rdna2]")
{
    Program body;
    body.Vop1("v_mov_b32", 2, kOne)
        .Vop1("v_mov_b32", 6, kTwo)
        .Vopc("v_cmp_gt_f32", kOne, V(6)) // 1 > 2: no lanes
        .Sop1("s_and_saveexec_b32", S(6), kVccLo)
        .Vop1("v_mov_b32", 2, kFour) // Masked off.
        .Sop1("s_mov_b32", kExecLo, S(6))
        .Vop1("v_mov_b32", 3, kTwo)
        .Vopc("v_cmpx_lt_f32", kOne, V(6)) // 1 < 2: every lane
        .Vop1("v_mov_b32", 4, kHalf)
        .Vop3("v_cndmask_b32", 5, kOne, kFour, S(6)); // Every lane's bit is set in s6: 4.
    CheckEveryPixel(Render(PixelShader(body)), {1.0f, 2.0f, 0.5f, 4.0f});
}

TEST_CASE("Vector ALU instructions run", "[graphics][shaders][rdna2]")
{
    Program body;
    body.Vop1("v_mov_b32", 6, kFour)
        .Vop1("v_rcp_f32", 2, V(6)) // 0.25
        .Vop1("v_mov_b32", 7, kLiteral)
        .Raw({0x0000'AB00})
        .Vop1("v_cvt_f32_ubyte1", 3, V(7)) // 171
        .Vop2("v_fmaak_f32", 4, kTwo, V(6))
        .Raw({0x3F00'0000})                                            // 2 * 4 + 0.5
        .Vop3("v_add_f32", 5, kTwo, kFour, 0, {.Neg = 1})              // -2 + 4
        .Vop3("v_fma_f32", 8, kTwo, kFour, kMinusOne, {.Omod = 3})     // (2 * 4 - 1) / 2
        .Vop3("v_fma_f32", 9, kTwo, kFour, kMinusOne, {.Clamp = true}) // 1
        .Vop2("v_mul_f32", 4, V(4), V(9))                              // 8.5
        .Vop2("v_add_f32", 5, V(5), V(8));                             // 2 + 3.5
    CheckEveryPixel(Render(PixelShader(body)), {0.25f, 171.0f, 8.5f, 5.5f});
}

TEST_CASE("Packed and mixed-precision instructions run", "[graphics][shaders][rdna2]")
{
    Program body;
    // v_fma_mix_f32: an f16 1.5 (0x3E00) times f32 2 plus f32 1.
    body.Vop1("v_mov_b32", 6, kLiteral)
        .Raw({0x3E00})
        .Vop3p("v_fma_mix_f32", 2, V(6), kTwo, kOne, 0, 1) // 4
        // v_pk_add_f16 of (1, 2) and (0.5, 0.5) as halves.
        .Vop1("v_mov_b32", 7, kLiteral)
        .Raw({0x4000'3C00})
        .Vop1("v_mov_b32", 8, kLiteral)
        .Raw({0x3800'3800})
        .Vop3p("v_pk_add_f16", 9, V(7), V(8), 0, 0, 3)
        .Vop1("v_cvt_f32_f16", 3, V(9)) // 1.5
        .Vop2("v_lshrrev_b32", 9, Int(16), V(9))
        .Vop1("v_cvt_f32_f16", 4, V(9)) // 2.5
        .Vop1("v_mov_b32", 5, kOne);
    CheckEveryPixel(Render(PixelShader(body)), {4.0f, 1.5f, 2.5f, 1.0f});
}

TEST_CASE("A pixel shader with untranslated instructions shows magenta", "[graphics][shaders][rdna2]")
{
    Program body;
    // Typed buffer loads aren't translated yet.
    body.Mubuf("buffer_load_format_x", 6, 0, 0, 0).Vop1("v_mov_b32", 2, kOne);
    std::vector<std::string> unsupported;
    std::ignore = Compile(PixelShader(body), ShaderStage::Pixel, &unsupported);
    CHECK(unsupported == std::vector<std::string>{"buffer_load_format_x"});
    CheckEveryPixel(Render(PixelShader(body)), {1.0f, 0.0f, 1.0f, 1.0f});
}

namespace
{
// Memory for a test: `words` at byte offsets from kTitle, the pixel shader's s[0:1] pointing at kTitle + `pointer`.
std::vector<uint32_t> Memory(uint32_t pointer, std::initializer_list<std::pair<uint32_t, uint32_t>> words)
{
    std::vector<uint32_t> memory(kMemoryBytes / 4);
    memory.at(kPixelUserData) = static_cast<uint32_t>(kTitle + pointer);
    memory.at(kPixelUserData + 1) = static_cast<uint32_t>((kTitle + pointer) >> 32);
    for (const auto& [offset, value] : words)
    {
        memory.at(offset / 4) = value;
    }
    return memory;
}

uint32_t Bits(float value)
{
    return std::bit_cast<uint32_t>(value);
}

} // namespace

TEST_CASE("Scalar loads read constants from an address in user SGPRs", "[graphics][shaders][rdna2]")
{
    Program body;
    body.Smem("s_load_dword", 8, 0, 0x10)
        .Smem("s_load_dwordx4", 4, 0, 0)
        .Sopp("s_waitcnt")
        .Vop1("v_mov_b32", 2, S(4))
        .Vop1("v_mov_b32", 3, S(5))
        .Vop1("v_mov_b32", 4, S(6))
        .Vop1("v_mov_b32", 5, S(8));
    const auto memory = Memory(
        0x100,
        {{0x100, Bits(1.5f)}, {0x104, Bits(2.5f)}, {0x108, Bits(3.5f)}, {0x10C, Bits(4.5f)}, {0x110, Bits(9.0f)}});
    CheckEveryPixel(Render(PixelShader(body), memory), {1.5f, 2.5f, 3.5f, 9.0f});
}

TEST_CASE("Scalar buffer loads read within their descriptor's range", "[graphics][shaders][rdna2]")
{
    Program body;
    body.Smem("s_load_dwordx4", 4, 0, 0)
        .Sopp("s_waitcnt")
        .Smem("s_buffer_load_dwordx4", 8, 4, 0)
        .Sopp("s_waitcnt")
        .Vop1("v_cvt_f32_u32", 2, S(8))
        .Vop1("v_cvt_f32_u32", 3, S(9))
        .Vop1("v_cvt_f32_u32", 4, S(10))
        .Vop1("v_cvt_f32_u32", 5, S(11));
    // An 8-byte buffer: the last two dwords are past it and read zero.
    const auto base = kTitle + 0x300;
    const auto memory = Memory(0x200, {{0x200, static_cast<uint32_t>(base)},
                                       {0x204, static_cast<uint32_t>(base >> 32)},
                                       {0x208, 8},
                                       {0x300, 10},
                                       {0x304, 20},
                                       {0x308, 30},
                                       {0x30C, 40}});
    CheckEveryPixel(Render(PixelShader(body), memory), {10.0f, 20.0f, 0.0f, 0.0f});
}

TEST_CASE("Buffer and global loads and stores reach memory", "[graphics][shaders][rdna2]")
{
    Program body;
    body.Smem("s_load_dwordx4", 4, 0, 0)
        .Sopp("s_waitcnt")
        .Vop1("v_mov_b32", 6, Int(4))
        .Mubuf("buffer_load_dword", 2, 6, 4, 0) // 0x404: 3
        .Vop1("v_mov_b32", 7, kTwo)
        .Mubuf("buffer_store_dword", 7, 6, 4, 0x20) // 0x424 = 2
        .Mubuf("buffer_load_dword", 3, 6, 4, 0x20)
        .Vop1("v_mov_b32", 8, Int(0))
        .Global("global_load_dword", 4, 8, 0, 0, 0x208) // 0x408: 5
        .Vop1("v_mov_b32", 9, kFour)
        .Global("global_store_dword", 0, 8, 9, 0, 0x230) // 0x430 = 4
        .Mubuf("buffer_load_dword", 5, 6, 4, 0x2C)       // 0x430
        .Sopp("s_waitcnt");
    const auto base = kTitle + 0x400;
    const auto memory = Memory(0x200, {{0x200, static_cast<uint32_t>(base)},
                                       {0x204, static_cast<uint32_t>(base >> 32)},
                                       {0x208, 0x100},
                                       {0x404, Bits(3.0f)},
                                       {0x408, Bits(5.0f)}});
    CheckEveryPixel(Render(PixelShader(body), memory), {3.0f, 2.0f, 5.0f, 4.0f});
}

TEST_CASE("Typed buffer loads convert their format", "[graphics][shaders][rdna2]")
{
    // Element 1 of an 8-byte-stride buffer: 8_8_8_8 unorm, then an 8-bit unorm and a 16-bit float.
    Program body;
    body.Smem("s_load_dwordx4", 4, 0, 0)
        .Sopp("s_waitcnt")
        .Vop1("v_mov_b32", 6, Int(1))
        .Mtbuf("tbuffer_load_format_x", 2, 6, 4, 1, 4)      // 8 unorm
        .Mtbuf("tbuffer_load_format_x", 3, 6, 4, 13, 6)     // 16 float
        .Mtbuf("tbuffer_load_format_xyzw", 10, 6, 4, 56, 0) // 8_8_8_8 unorm
        .Mtbuf("tbuffer_load_format_xy", 14, 6, 4, 1, 0)    // y is past the format: 0
        .Sopp("s_waitcnt")
        .Vop2("v_add_f32", 4, V(11), V(15))
        .Vop1("v_mov_b32", 5, V(13));
    const auto base = kTitle + 0x400;
    const auto memory = Memory(0x200, {{0x200, static_cast<uint32_t>(base)},
                                       {0x204, static_cast<uint32_t>(base >> 32) | (8U << 16)},
                                       {0x208, 4},
                                       {0x408, 0xFF66'3300},
                                       {0x40C, 0x3C00'0080}});
    CheckEveryPixel(Render(PixelShader(body), memory), {128.0f / 255.0f, 1.0f, 0.2f, 1.0f});
}
