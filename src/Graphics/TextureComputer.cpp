#include "TextureComputer.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <span>
#include <type_traits>

#include <Windows.h>
#include <d3d12.h>

#include "Core/Logger.h"
#include "Graphics/TextureLayout.h"
#include "Kernel/ShimModule.h"

// Bit-level decoding and addressing: conversions between integer widths are the work here, and every index is checked
// against its buffer before use.
#pragma warning(disable : 26446 26451 26472)
// Methods are called on the object the title holds, never null.
#pragma warning(disable : 26429)

namespace OpenEra::Graphics
{
namespace
{
// The layout field of a console resource description carries 0x100 | the swizzle mode (1 is row major,
// 0 "pick one").
constexpr uint32_t kSwizzled = 0x100;
constexpr uint32_t kRowMajor = 1;

// The mode the library picks: linear for 1D, the XOR render and depth modes for targets, else 4 KiB standard.
uint32_t SuggestedSwizzle(const D3D12_RESOURCE_DESC& desc) noexcept
{
    if (desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE1D)
    {
        return SwizzleMode::kLinear;
    }
    if ((desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0)
    {
        return SwizzleMode::kDepth64KBX;
    }
    if ((desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) != 0)
    {
        return SwizzleMode::kRender64KBX;
    }
    return SwizzleMode::kStandard4KB;
}

// The layout a texture computer reports, as titles read it.
constexpr size_t kLayoutMips = 15;
constexpr size_t kLayoutPlanes = 4;

struct alignas(8) MipOut
{
    uint64_t Size;
    uint64_t Offset;
    uint64_t SliceSize;
    uint32_t PitchTexels;
    uint32_t PitchBytes;
    uint32_t Alignment;
    std::array<uint32_t, 3> Padded; // Width and height in elements, depth or array size.
    std::array<uint32_t, 2> Elements;
    std::array<uint32_t, 2> Texels;
    uint32_t DepthOrArray;
    uint32_t Samples;
    uint32_t Swizzle;
    std::array<uint64_t, 2> BankRotation;
    uint32_t SliceDepth;
    uint32_t InTail;
    uint32_t TailPosition; // Where a tail mip starts, in elements: x in bits 0-10, y in 11-21.
};
static_assert(sizeof(MipOut) == 0x70);

struct alignas(8) PlaneOut
{
    uint32_t Usage; // 1 data, 7 depth, 8 stencil.
    uint64_t Size;
    uint64_t SliceSize;
    uint64_t Offset;
    uint64_t Alignment;
    uint32_t ElementBytes;
    uint32_t StandardMips;
    uint32_t TailMips;
    std::array<MipOut, kLayoutMips> Mips;
};
static_assert(sizeof(PlaneOut) == 0x6C8);

struct alignas(8) LayoutOut
{
    uint64_t Size;
    uint64_t Alignment;
    uint32_t Mips;
    uint32_t Planes;
    std::array<PlaneOut, kLayoutPlanes> Plane;
    uint32_t Dimension;
};
static_assert(sizeof(LayoutOut) == 0x1B40);

struct alignas(4) PackedMips
{
    uint8_t Standard;
    uint8_t Packed;
    uint32_t Tiles;
    uint32_t Start;
};
static_assert(sizeof(PackedMips) == 12);

struct alignas(4) SubresourceTiling
{
    uint32_t Width;
    uint16_t Height;
    uint16_t Depth;
    uint32_t Start;
};
static_assert(sizeof(SubresourceTiling) == 12);

constexpr size_t kComputerSlots = 13;
using ComputerVtable = std::array<Kernel::ShimProc, kComputerSlots>;

struct ComputerState
{
    std::atomic<uint32_t> References{1};
    D3D12_RESOURCE_DESC Desc{};
    uint32_t Mips = 0;
    TextureLayout Texture;
};

// The object a title holds: its vtable first.
struct Computer
{
    const ComputerVtable* Vtable = nullptr;
    std::unique_ptr<ComputerState> State;
};
static_assert(std::is_standard_layout_v<Computer>, "the title's pointer is the vtable's address");

// The mode a tail mip is reported in: the 256-byte one of its kind (3 for the render kind), the depth mode
// itself.
uint32_t TailSwizzle(uint32_t mode) noexcept
{
    switch (mode)
    {
    case 2:
    case 6:
    case 10:
    case 18:
    case 22:
    case 26:
        return SwizzleMode::kDisplay256B;
    case 23:
    case 27:
        return 3;
    case 24:
        return mode;
    default:
        return SwizzleMode::kStandard256B;
    }
}

MipOut DescribeMip(const D3D12_RESOURCE_DESC& desc, const PlaneLayout& layout, uint32_t index)
{
    const MipLayout& mip = layout.Mips().at(index);
    const PlaneDesc& plane = layout.Desc();
    const bool threeD = desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D;
    const uint32_t array = std::max<uint32_t>(desc.DepthOrArraySize, 1);
    MipOut out{};
    out.PitchTexels = mip.Pitch * plane.Block;
    out.PitchBytes = mip.Pitch * plane.ElementBytes;
    out.Padded = {mip.Pitch, mip.Rows, threeD ? mip.DepthPitch : array};
    out.Elements = {mip.Width, mip.Height};
    out.Texels = {std::max<uint32_t>(static_cast<uint32_t>(desc.Width >> index), 1),
                  std::max<uint32_t>(desc.Height >> index, 1)};
    out.DepthOrArray = threeD ? mip.Depth : array;
    out.Samples = plane.Samples;
    out.SliceDepth = layout.Block().at(2);
    const uint64_t slice = static_cast<uint64_t>(mip.Pitch) * mip.Rows * plane.ElementBytes;
    const uint64_t depth = threeD ? mip.DepthPitch : 1;
    if (!mip.Tail)
    {
        out.Offset = mip.Offset;
        out.SliceSize = slice * plane.Samples;
        out.Size = out.SliceSize * depth;
        out.Alignment = static_cast<uint32_t>(layout.Alignment());
        out.Swizzle = plane.Swizzle;
        return out;
    }
    constexpr uint32_t kTailAlignment = 256;
    constexpr uint32_t kTailYShift = 11;
    out.InTail = 1;
    out.Alignment = kTailAlignment;
    out.Swizzle = TailSwizzle(plane.Swizzle);
    if (layout.Thick())
    {
        // A 3D tail mip is placed by position, not by offset.
        out.SliceSize = layout.Alignment() / layout.Block().at(2);
        out.TailPosition = mip.Tail->X | (mip.Tail->Y << kTailYShift);
    }
    else
    {
        out.Offset = mip.Tail->Offset;
        out.SliceSize = slice;
    }
    out.Size = out.SliceSize * depth;
    return out;
}

// Logs a call to a method the title wasn't seen calling, once per method.
[[gsl::suppress("f.6")]] HRESULT Unused(const Computer* /*self*/) noexcept
{
    static std::atomic<bool> logged{false};
    if (!logged.exchange(true))
    {
        Core::DefaultLogger().Warn("xg_xs.dll: a texture computer method OpenEra doesn't implement was called");
    }
    return E_NOTIMPL;
}

ULONG STDMETHODCALLTYPE AddRef(const Computer* self) noexcept
{
    return self->State->References.fetch_add(1) + 1;
}

ULONG STDMETHODCALLTYPE Release(Computer* self) noexcept
{
    const uint32_t left = self->State->References.fetch_sub(1) - 1;
    if (left == 0)
    {
        std::unique_ptr<Computer>{self}.reset();
    }
    return left;
}

// slot 2: the whole layout.
HRESULT STDMETHODCALLTYPE GetLayout(const Computer* self, LayoutOut* out) noexcept
{
    if (out == nullptr)
    {
        return E_INVALIDARG;
    }
    try
    {
        *out = LayoutOut{};
        const TextureLayout& texture = self->State->Texture;
        out->Size = texture.Size;
        out->Alignment = texture.Alignment;
        out->Mips = self->State->Mips;
        out->Planes = static_cast<uint32_t>(texture.Planes.size());
        out->Dimension = static_cast<uint32_t>(self->State->Desc.Dimension);
        // The library calls a depth plane "depth" only beside stencil or without mips.
        const bool depth = (self->State->Desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0 &&
                           (texture.Planes.size() > 1 || self->State->Mips == 1);
        constexpr uint32_t kData = 1;
        constexpr uint32_t kDepth = 7;
        constexpr uint32_t kStencil = 8;
        for (size_t index = 0; index < texture.Planes.size() && index < kLayoutPlanes; ++index)
        {
            const TexturePlane& plane = texture.Planes.at(index);
            const PlaneLayout& layout = plane.Layout;
            PlaneOut& described = out->Plane.at(index);
            described.Usage = depth ? kDepth : kData;
            if (plane.Stencil)
            {
                described.Usage = kStencil;
            }
            described.Size = layout.Size();
            described.SliceSize = layout.SliceSize();
            described.Offset = plane.Offset;
            described.Alignment = layout.Alignment();
            described.ElementBytes = layout.Desc().ElementBytes;
            described.StandardMips = layout.FirstTailMip();
            described.TailMips = self->State->Mips - layout.FirstTailMip();
            for (uint32_t mip = 0; mip < layout.Mips().size() && mip < kLayoutMips; ++mip)
            {
                described.Mips.at(mip) = DescribeMip(self->State->Desc, layout, mip);
            }
        }
        return S_OK;
    }
    catch (...)
    {
        return E_FAIL;
    }
}

HRESULT ResultOf(LayoutError error) noexcept
{
    switch (error)
    {
    case LayoutError::None:
        return S_OK;
    case LayoutError::Unsupported:
        return E_NOTIMPL;
    default:
        return E_INVALIDARG;
    }
}

// The plane, mip and slice of a subresource, and the linear bytes a copy of it touches.
struct CopyTarget
{
    const TexturePlane* Plane = nullptr;
    uint32_t Mip = 0;
    uint32_t Slice = 0;
    size_t LinearBytes = 0;
};

std::optional<CopyTarget> TargetOf(const Computer& self, uint32_t plane, uint32_t subresource, uint32_t rowPitch,
                                   uint32_t depthPitch)
{
    if (plane >= self.State->Texture.Planes.size() || self.State->Mips == 0)
    {
        return std::nullopt;
    }
    const TexturePlane& target = self.State->Texture.Planes.at(plane);
    const uint32_t mip = subresource % self.State->Mips;
    if (mip >= target.Layout.Mips().size())
    {
        return std::nullopt;
    }
    const MipLayout& level = target.Layout.Mips().at(mip);
    const size_t rowBytes = static_cast<size_t>(level.Width) * target.Layout.Desc().ElementBytes;
    const size_t linear = (static_cast<size_t>(level.Depth - 1) * depthPitch) +
                          (static_cast<size_t>(level.Height - 1) * rowPitch) + rowBytes;
    return CopyTarget{.Plane = &target, .Mip = mip, .Slice = subresource / self.State->Mips, .LinearBytes = linear};
}

// slot 8: (tiled texture, plane, subresource, linear rows, row pitch, depth pitch).
[[gsl::suppress("bounds.1")]] HRESULT STDMETHODCALLTYPE CopyInto(const Computer* self, std::byte* tiled, uint32_t plane,
                                                                 uint32_t subresource, const std::byte* linear,
                                                                 uint32_t rowPitch, uint32_t depthPitch) noexcept
{
    try
    {
        const auto target = TargetOf(*self, plane, subresource, rowPitch, depthPitch);
        if (!target || tiled == nullptr || linear == nullptr)
        {
            return E_INVALIDARG;
        }
        // The title's memory holds the whole texture, and its rows.
        const std::span<std::byte> texture(tiled, self->State->Texture.Size);
        const auto result = target->Plane->Layout.Tile(
            texture.subspan(target->Plane->Offset, target->Plane->Layout.Size()), target->Mip, target->Slice,
            std::span(linear, target->LinearBytes), rowPitch, depthPitch);
        return ResultOf(result);
    }
    catch (...)
    {
        return E_FAIL;
    }
}

// slot 9: (linear rows, plane, subresource, sample, tiled texture, row pitch, depth pitch).
[[gsl::suppress("bounds.1")]] HRESULT STDMETHODCALLTYPE CopyFrom(const Computer* self, std::byte* linear,
                                                                 uint32_t plane, uint32_t subresource,
                                                                 uint32_t /*sample*/, const std::byte* tiled,
                                                                 uint32_t rowPitch, uint32_t depthPitch) noexcept
{
    try
    {
        const auto target = TargetOf(*self, plane, subresource, rowPitch, depthPitch);
        if (!target || tiled == nullptr || linear == nullptr)
        {
            return E_INVALIDARG;
        }
        const std::span<const std::byte> texture(tiled, self->State->Texture.Size);
        const auto result = target->Plane->Layout.Detile(
            texture.subspan(target->Plane->Offset, target->Plane->Layout.Size()), target->Mip, target->Slice,
            std::span(linear, target->LinearBytes), rowPitch, depthPitch);
        return ResultOf(result);
    }
    catch (...)
    {
        return E_FAIL;
    }
}

// slot 6: (plane, mip, x, y, z or slice, sample, bit position out): an element's byte offset from the texture's
// start, 0 outside it.
uint64_t STDMETHODCALLTYPE ElementOffset(const Computer* self, uint32_t plane, uint32_t mip, uint64_t x, uint32_t y,
                                         uint32_t z, uint32_t /*sample*/, uint32_t* bit) noexcept
{
    if (bit != nullptr)
    {
        *bit = 0;
    }
    try
    {
        if (plane >= self->State->Texture.Planes.size() || x > UINT32_MAX)
        {
            return 0;
        }
        const TexturePlane& target = self->State->Texture.Planes.at(plane);
        uint64_t offset = 0;
        if (target.Layout.Offset(mip, static_cast<uint32_t>(x), y, z, offset) != LayoutError::None)
        {
            return 0;
        }
        return target.Offset + offset;
    }
    catch (...)
    {
        return 0;
    }
}

// slot 10: (total tiles, packed mips, tile shape in texels, in: room / out: count, first, subresource tilings),
// in 64 KiB tiles of plane 0, for 2D 64 KiB modes only. The mip tail is the packed part, tile 0 of each slice;
// tilings list the standard mips of every slice in turn (with a tail, two slices at most, all but the first
// zeroed, as the console's library does).
[[gsl::suppress("bounds.1")]] HRESULT STDMETHODCALLTYPE Tiling(const Computer* self, uint32_t* tiles,
                                                               PackedMips* packed, std::array<uint32_t, 3>* shape,
                                                               uint32_t* count, uint32_t first,
                                                               SubresourceTiling* out) noexcept
{
    try
    {
        constexpr uint64_t kTile = 0x1'0000;
        const PlaneLayout& layout = self->State->Texture.Planes.front().Layout;
        if (layout.Alignment() != kTile)
        {
            return E_FAIL;
        }
        if (layout.Thick())
        {
            return E_NOTIMPL;
        }
        const uint32_t standard = layout.FirstTailMip();
        const bool tail = standard < self->State->Mips;
        uint64_t tailTiles = 0;
        if (standard == 0)
        {
            tailTiles = layout.SliceSize() / kTile;
        }
        else if (tail)
        {
            tailTiles = layout.Mips().at(standard - 1).Offset / kTile;
        }
        if (tiles != nullptr)
        {
            *tiles = static_cast<uint32_t>(layout.Size() / kTile);
        }
        if (packed != nullptr)
        {
            *packed = PackedMips{.Standard = static_cast<uint8_t>(standard),
                                 .Packed = static_cast<uint8_t>(self->State->Mips - standard),
                                 .Tiles = static_cast<uint32_t>(tailTiles),
                                 .Start = 0};
        }
        const uint32_t block = layout.Desc().Block;
        if (shape != nullptr)
        {
            *shape = {layout.Block().at(0) * block, layout.Block().at(1) * block, layout.Block().at(2)};
        }
        if (count != nullptr)
        {
            const uint32_t slices = tail ? std::min(layout.Slices(), 2U) : layout.Slices();
            const uint32_t total = standard * slices;
            const uint32_t wanted = std::min(total > first ? total - first : 0, *count);
            if (wanted != 0 && out == nullptr)
            {
                return E_INVALIDARG;
            }
            const std::span entries(out, wanted);
            uint32_t index = 0;
            for (SubresourceTiling& entry : entries)
            {
                const uint32_t slice = (first + index) / standard;
                const MipLayout& mip = layout.Mips().at((first + index) % standard);
                entry = tail && slice > 0
                            ? SubresourceTiling{}
                            : SubresourceTiling{
                                  .Width = mip.Pitch / layout.Block().at(0),
                                  .Height = static_cast<uint16_t>(mip.Rows / layout.Block().at(1)),
                                  .Depth = 1,
                                  .Start = static_cast<uint32_t>(
                                      ((static_cast<uint64_t>(slice) * layout.SliceSize()) + mip.Offset) / kTile)};
                ++index;
            }
            *count = wanted;
        }
        return S_OK;
    }
    catch (...)
    {
        return E_FAIL;
    }
}

const ComputerVtable& Vtable() noexcept
{
    static const ComputerVtable kVtable = {
        Kernel::ToShimProc(&AddRef),        // 0 (no QueryInterface: the library's objects aren't COM)
        Kernel::ToShimProc(&Release),       // 1
        Kernel::ToShimProc(&GetLayout),     // 2
        Kernel::ToShimProc(&Unused),        // 3 size
        Kernel::ToShimProc(&Unused),        // 4 alignment
        Kernel::ToShimProc(&Unused),        // 5 mip offset
        Kernel::ToShimProc(&ElementOffset), // 6
        Kernel::ToShimProc(&Unused),        // 7 element coordinate
        Kernel::ToShimProc(&CopyInto),      // 8
        Kernel::ToShimProc(&CopyFrom),      // 9
        Kernel::ToShimProc(&Tiling),        // 10
        Kernel::ToShimProc(&Unused),        // 11 view descriptor
        Kernel::ToShimProc(&Unused),        // 12
    };
    return kVtable;
}

std::optional<TextureLayout> LayoutOf(const D3D12_RESOURCE_DESC& desc)
{
    TextureDimension dimension = TextureDimension::Texture2D;
    switch (desc.Dimension)
    {
    case D3D12_RESOURCE_DIMENSION_TEXTURE1D:
        dimension = TextureDimension::Texture1D;
        break;
    case D3D12_RESOURCE_DIMENSION_TEXTURE2D:
        break;
    case D3D12_RESOURCE_DIMENSION_TEXTURE3D:
        dimension = TextureDimension::Texture3D;
        break;
    default:
        return std::nullopt;
    }
    const auto layout = static_cast<uint32_t>(desc.Layout);
    uint32_t swizzle = SwizzleMode::kLinear;
    if (layout == 0)
    {
        swizzle = SuggestedSwizzle(desc);
    }
    else if ((layout & ~0xFFU) == kSwizzled)
    {
        swizzle = layout & 0xFFU;
    }
    else if (layout != kRowMajor)
    {
        return std::nullopt;
    }
    if (desc.Width > UINT32_MAX)
    {
        return std::nullopt;
    }
    auto texture = TextureLayout::Create(TextureDesc{.Dimension = dimension,
                                                     .Width = static_cast<uint32_t>(desc.Width),
                                                     .Height = desc.Height,
                                                     .DepthOrArray = desc.DepthOrArraySize,
                                                     .Mips = desc.MipLevels,
                                                     .Format = static_cast<uint32_t>(desc.Format),
                                                     .Samples = std::max<uint32_t>(desc.SampleDesc.Count, 1),
                                                     .Swizzle = swizzle});
    if (!texture || texture->Planes.front().Layout.Mips().size() > kLayoutMips)
    {
        return std::nullopt;
    }
    return texture;
}

// (description, flags, layout out): the title passes flags 0 and puts the result in its description's layout.
HRESULT WINAPI XGSuggestSwizzleMode(const D3D12_RESOURCE_DESC* desc, uint32_t /*flags*/, uint32_t* layout) noexcept
{
    if (desc == nullptr || layout == nullptr)
    {
        return E_INVALIDARG;
    }
    *layout = kSwizzled | SuggestedSwizzle(*desc);
    return S_OK;
}

HRESULT WINAPI XGCreateTextureComputer(const D3D12_RESOURCE_DESC* desc, Computer** out) noexcept
{
    if (desc == nullptr || out == nullptr)
    {
        return E_INVALIDARG;
    }
    *out = nullptr;
    try
    {
        auto texture = LayoutOf(*desc);
        if (!texture)
        {
            Core::DefaultLogger().Warn("xg_xs.dll: no texture layout for dimension {} format {} layout {:#x} {}x{}",
                                       static_cast<int>(desc->Dimension), static_cast<int>(desc->Format),
                                       static_cast<int>(desc->Layout), desc->Width, desc->Height);
            return E_INVALIDARG;
        }
        auto computer = std::make_unique<Computer>();
        computer->State = std::make_unique<ComputerState>();
        computer->Vtable = &Vtable();
        computer->State->Desc = *desc;
        computer->State->Mips = static_cast<uint32_t>(texture->Planes.front().Layout.Mips().size());
        computer->State->Texture = std::move(*texture);
        *out = computer.release();
        return S_OK;
    }
    catch (...)
    {
        return E_OUTOFMEMORY;
    }
}
} // namespace

bool AddTextureComputerExports(Kernel::ShimModule& module)
{
    return module.Export("XGCreateTextureComputer", Kernel::ToShimProc(&XGCreateTextureComputer)) &&
           module.Export("XGSuggestSwizzleMode", Kernel::ToShimProc(&XGSuggestSwizzleMode));
}
} // namespace OpenEra::Graphics
