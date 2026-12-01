#include <array>
#include <cstddef>
#include <cstdint>
#include <set>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <d3d12.h>

#include "Graphics/GraphicsShims.h"
#include "Graphics/TextureLayout.h"
#include "Kernel/ShimModule.h"

using namespace OpenEra::Graphics;

namespace
{
std::vector<std::byte> Pattern(size_t size)
{
    std::vector<std::byte> bytes(size);
    for (size_t index = 0; index < size; ++index)
    {
        bytes.at(index) = static_cast<std::byte>(((index * 7) + 3) & 0xFF);
    }
    return bytes;
}
} // namespace

TEST_CASE("Linear and 4 KiB texture layouts", "[graphics][textures]")
{
    // Linear rows are 256-byte aligned.
    const auto linear = PlaneLayout::Create(PlaneDesc{.Dimension = TextureDimension::Texture2D,
                                                      .Width = 100,
                                                      .Height = 10,
                                                      .Depth = 1,
                                                      .Mips = 1,
                                                      .ElementBytes = 4,
                                                      .Block = 1,
                                                      .Samples = 1,
                                                      .Swizzle = SwizzleMode::kLinear});
    REQUIRE(linear);
    CHECK(linear->Mips().front().Pitch == 128);
    CHECK(linear->Size() == uint64_t{128} * 10 * 4);

    // A 4 KiB standard block of 4-byte elements is 32x32; a 64x64 texture is four blocks.
    const auto tiled = PlaneLayout::Create(PlaneDesc{.Dimension = TextureDimension::Texture2D,
                                                     .Width = 64,
                                                     .Height = 64,
                                                     .Depth = 1,
                                                     .Mips = 1,
                                                     .ElementBytes = 4,
                                                     .Block = 1,
                                                     .Samples = 1,
                                                     .Swizzle = SwizzleMode::kStandard4KB});
    REQUIRE(tiled);
    CHECK(tiled->Block() == std::array<uint32_t, 3>{32, 32, 1});
    CHECK(tiled->Size() == uint64_t{64} * 64 * 4);
    CHECK(tiled->Alignment() == 0x1000);
    // Every element has its own place inside the texture.
    std::set<uint64_t> offsets;
    for (uint32_t y = 0; y < 64; ++y)
    {
        for (uint32_t x = 0; x < 64; ++x)
        {
            uint64_t offset = 0;
            REQUIRE(tiled->Offset(0, x, y, 0, offset) == LayoutError::None);
            CHECK(offset % 4 == 0);
            CHECK(offset < tiled->Size());
            offsets.insert(offset);
        }
    }
    CHECK(offsets.size() == size_t{64} * 64);
    uint64_t outside = 0;
    CHECK(tiled->Offset(0, 64, 0, 0, outside) == LayoutError::Invalid);

    // Invalid descriptions make no layout.
    CHECK_FALSE(PlaneLayout::Create(PlaneDesc{.Width = 0}));
    CHECK_FALSE(PlaneLayout::Create(PlaneDesc{.ElementBytes = 3}));
}

TEST_CASE("Tiled textures with mips round-trip through their layouts", "[graphics][textures]")
{
    // BC7, a full chain in 64 KiB standard tiles: the small mips share the tail block.
    const auto texture = TextureLayout::Create(TextureDesc{.Dimension = TextureDimension::Texture2D,
                                                           .Width = 256,
                                                           .Height = 256,
                                                           .DepthOrArray = 1,
                                                           .Mips = 0,
                                                           .Format = DXGI_FORMAT_BC7_UNORM,
                                                           .Samples = 1,
                                                           .Swizzle = SwizzleMode::kStandard64KB});
    REQUIRE(texture);
    const PlaneLayout& layout = texture->Planes.front().Layout;
    CHECK(layout.Mips().size() == 9);
    CHECK(layout.FirstTailMip() < layout.Mips().size());
    CHECK(layout.Mips().at(layout.FirstTailMip()).Tail.has_value());
    std::vector<std::byte> tiled(layout.Size());
    for (uint32_t mip = 0; mip < layout.Mips().size(); ++mip)
    {
        const MipLayout& level = layout.Mips().at(mip);
        const size_t row = size_t{level.Width} * 16;
        const auto source = Pattern(row * level.Height);
        REQUIRE(layout.Tile(tiled, mip, 0, source, row, 0) == LayoutError::None);
        std::vector<std::byte> back(source.size());
        REQUIRE(layout.Detile(tiled, mip, 0, back, row, 0) == LayoutError::None);
        CHECK(back == source);
    }
    // Rows too short are refused.
    std::vector<std::byte> rows(16);
    CHECK(layout.Tile(tiled, 0, 0, rows, 1, 0) == LayoutError::TooSmall);

    // Depth formats with stencil get a second plane after the first.
    const auto depth = TextureLayout::Create(TextureDesc{.Dimension = TextureDimension::Texture2D,
                                                         .Width = 128,
                                                         .Height = 128,
                                                         .DepthOrArray = 1,
                                                         .Mips = 1,
                                                         .Format = DXGI_FORMAT_D32_FLOAT_S8X24_UINT,
                                                         .Samples = 1,
                                                         .Swizzle = SwizzleMode::kDepth64KBX});
    REQUIRE(depth);
    REQUIRE(depth->Planes.size() == 2);
    CHECK(depth->Planes.at(1).Stencil);
    CHECK(depth->Planes.at(1).Offset >= depth->Planes.at(0).Layout.Size());
    CHECK_FALSE(depth->Planes.front().Layout.Addressable()); // XOR modes have no addressing here.
}

TEST_CASE("xg_xs.dll hands out texture computers", "[graphics][textures]")
{
    OpenEra::Kernel::ShimRegistry shims;
    REQUIRE(RegisterGraphicsShims(shims, nullptr));
    const auto suggest = shims.Resolve("xg_xs.dll", "XGSuggestSwizzleMode");
    const auto create = shims.Resolve("xg_xs.dll", "XGCreateTextureComputer");
    REQUIRE(suggest.has_value());
    REQUIRE(create.has_value());
    D3D12_RESOURCE_DESC desc{.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D,
                             .Alignment = 0,
                             .Width = 64,
                             .Height = 64,
                             .DepthOrArraySize = 1,
                             .MipLevels = 1,
                             .Format = DXGI_FORMAT_R8G8B8A8_UNORM,
                             .SampleDesc = {.Count = 1, .Quality = 0},
                             .Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN,
                             .Flags = D3D12_RESOURCE_FLAG_NONE};
    uint32_t layout = 0;
    using Suggest = HRESULT WINAPI(const D3D12_RESOURCE_DESC*, uint32_t, uint32_t*);
    REQUIRE(OpenEra::Kernel::FromShimProc<Suggest>(suggest->Export->Proc)(&desc, 0, &layout) == S_OK);
    CHECK(layout == (0x100 | SwizzleMode::kStandard4KB));
    desc.Layout = static_cast<D3D12_TEXTURE_LAYOUT>(layout);

    void* computer = nullptr; // NOLINT(misc-const-correctness): written by the call.
    using Create = HRESULT WINAPI(const D3D12_RESOURCE_DESC*, void**);
    REQUIRE(OpenEra::Kernel::FromShimProc<Create>(create->Export->Proc)(&desc, &computer) == S_OK);
    REQUIRE(computer != nullptr);
    using Method = void (*)();
    // NOLINTBEGIN(cppcoreguidelines-pro-bounds-pointer-arithmetic): vtable slots
    const auto slot = [&](size_t index) { return (*static_cast<Method* const*>(computer))[index]; };
    // slot 2: the layout; its size is the texture's.
    std::vector<uint64_t> out(0x1B40 / sizeof(uint64_t));
    REQUIRE(OpenEra::Kernel::FromShimProc<HRESULT STDMETHODCALLTYPE(void*, void*)>(slot(2))(computer, out.data()) ==
            S_OK);
    CHECK(out.at(0) == uint64_t{64} * 64 * 4);
    CHECK(out.at(1) == 0x1000);
    // slot 6: an element's offset.
    using ElementOffset =
        uint64_t STDMETHODCALLTYPE(void*, uint32_t, uint32_t, uint64_t, uint32_t, uint32_t, uint32_t, uint32_t*);
    uint32_t bit = 1;
    CHECK(OpenEra::Kernel::FromShimProc<ElementOffset>(slot(6))(computer, 0, 0, 1, 0, 0, 0, &bit) == 4);
    CHECK(bit == 0);
    // slots 8 and 9: copies in and out.
    const auto source = Pattern(size_t{64} * 64 * 4);
    std::vector<std::byte> tiled(source.size());
    std::vector<std::byte> back(source.size());
    using Into = HRESULT STDMETHODCALLTYPE(void*, std::byte*, uint32_t, uint32_t, const std::byte*, uint32_t, uint32_t);
    using From = HRESULT STDMETHODCALLTYPE(void*, std::byte*, uint32_t, uint32_t, uint32_t, const std::byte*, uint32_t,
                                           uint32_t);
    REQUIRE(OpenEra::Kernel::FromShimProc<Into>(slot(8))(computer, tiled.data(), 0, 0, source.data(), 256, 0) == S_OK);
    REQUIRE(OpenEra::Kernel::FromShimProc<From>(slot(9))(computer, back.data(), 0, 0, 0, tiled.data(), 256, 0) == S_OK);
    CHECK(back == source);
    CHECK(tiled != source);
    CHECK(OpenEra::Kernel::FromShimProc<ULONG STDMETHODCALLTYPE(void*)>(slot(1))(computer) == 0);
    // NOLINTEND(cppcoreguidelines-pro-bounds-pointer-arithmetic)
}
