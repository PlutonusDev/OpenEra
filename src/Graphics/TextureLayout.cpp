// The layout rules follow AMD's address library (addrlib), as shipped in Mesa under src/amd/addrlib: block
// dimensions, mip placement and mip tails from gfx10addrlib.cpp and addrlib2.cpp (ComputeSurfaceInfoMacroTiled,
// ComputeThinBlockDimension, ComputeThickBlockDimension, GetMipTailDim, GetMaxNumMipsInTail,
// HwlComputeSurfaceInfoLinear, ComputeSurfaceAddrFromCoordMacroTiled), and the 256-byte micro tile patterns
// from gfx10SwizzlePattern.h (the RB+ tables, as on RDNA2). addrlib carries this notice:
//
// Copyright (C) 2007-2026 Advanced Micro Devices, Inc. All rights reserved.
// SPDX-License-Identifier: MIT
//
// Permission is hereby granted, free of charge, to any person obtaining a copy of this software and associated
// documentation files (the "Software"), to deal in the Software without restriction, including without
// limitation the rights to use, copy, modify, merge, publish, distribute, sublicense, and/or sell copies of the
// Software, and to permit persons to whom the Software is furnished to do so, subject to the following
// conditions: the above copyright notice and this permission notice shall be included in all copies or
// substantial portions of the Software. THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS
// OR IMPLIED.
#include "TextureLayout.h"

#include <algorithm>
#include <bit>
#include <cstring>
#include <string_view>
#include <utility>

// Bit-level decoding and addressing: conversions between integer widths are the work here, and every index is checked
// against its buffer before use.
#pragma warning(disable : 26446 26451 26472)

namespace OpenEra::Graphics
{
namespace
{
constexpr uint32_t DivideUp(uint32_t value, uint32_t divisor) noexcept
{
    return (value + divisor - 1) / divisor;
}

constexpr uint32_t RoundUp(uint32_t value, uint32_t multiple) noexcept
{
    return DivideUp(value, multiple) * multiple;
}

// Elements along one side of `mip`, as data and copies see it: texels halve rounding down (to at least 1), then
// round up to whole elements.
constexpr uint32_t Elements(uint32_t texels, uint32_t mip, uint32_t block) noexcept
{
    return DivideUp(std::max(texels >> mip, 1U), block);
}

// Elements along one side of `mip` for placement: addrlib halves mip 0's elements rounding up, which can be one
// more than Elements for odd sizes.
constexpr uint32_t PaddedElements(uint32_t texels, uint32_t mip, uint32_t block) noexcept
{
    return DivideUp(DivideUp(std::max(texels, 1U), block), 1U << mip);
}

// log2 of a mode's block size in bytes (0 for linear); nothing for modes RDNA2 doesn't have.
constexpr std::optional<uint32_t> BlockLog2(uint32_t mode) noexcept
{
    switch (mode)
    {
    case 0:
        return 0;
    case 1:
    case 2:
        return 8;
    case 5:
    case 6:
    case 21:
    case 22:
    case 23:
        return 12;
    case 9:
    case 10:
    case 17:
    case 18:
    case 24:
    case 25:
    case 26:
    case 27:
        return 16;
    default:
        return std::nullopt;
    }
}

constexpr bool IsStandard(uint32_t mode) noexcept
{
    return mode == 1 || mode == 5 || mode == 9 || mode == 17 || mode == 21 || mode == 25;
}

constexpr bool IsDisplay(uint32_t mode) noexcept
{
    return mode == 2 || mode == 6 || mode == 10 || mode == 18 || mode == 22 || mode == 26;
}

// Pipe and bank XOR modes (_T, _X): their addresses depend on the GPU's pipe configuration.
constexpr bool IsXor(uint32_t mode) noexcept
{
    return mode >= SwizzleMode::kStandard64KBT;
}

constexpr uint32_t kMaxMips = 16;
// The largest extent accepted, in texels: the GPU's image descriptors hold at most 16384 per side. It also keeps
// every size below within 64 bits.
constexpr uint32_t kMaxExtent = 1U << 14;

// 256-byte micro tile dimensions by log2 element size, 2D and 3D, and 1 KiB 3D blocks.
constexpr std::array<std::array<uint32_t, 2>, 5> kBlock256Thin{{{16, 16}, {16, 8}, {8, 8}, {8, 4}, {4, 4}}};
constexpr std::array<std::array<uint32_t, 3>, 5> kBlock256Thick{
    {{8, 4, 8}, {4, 4, 8}, {4, 4, 4}, {4, 2, 4}, {2, 2, 4}}};
constexpr std::array<std::array<uint32_t, 3>, 5> kBlock1KThick{
    {{16, 8, 8}, {8, 8, 8}, {8, 8, 4}, {8, 4, 4}, {4, 4, 4}}};

// Micro tile (256-byte) patterns by log2 element size: for each address bit, the element coordinate bit it
// takes ("x0", "y1", "z0"), "--" for bits inside an element. Thin standard, thin display, thick standard (also the
// 3D display modes). Larger blocks add bits y, x (thin) or y, x, z (thick) in turn.
constexpr std::array<std::array<std::string_view, 5>, 3> kMicro{{
    {"x0x1x2x3y0y1y2y3", "--x0x1x2y0y1y2x3", "----x0x1y0y1y2x2", "------x0y0y1x1x2", "--------y0y1x0x1"},
    {"x0x1x2y1y0y2x3y3", "--x0x1x2y0y1y2x3", "----x0x1y0y1x2y2", "------x0y0x1x2y1", "--------x0y0x1y1"},
    {"x0x1z0y0z1y1x2z2", "--x0z0y0z1y1x1z2", "----x0y0z0y1x1z1", "------x0z0y0x1z1", "--------z0y0x0z1"},
}};
constexpr size_t kThickKind = 2;

using Pattern = std::array<std::vector<uint32_t>, 3>;

// For each axis, the byte offset inside a block of each coordinate up to the block's side.
Pattern BuildPattern(size_t kind, uint32_t elementLog2, uint32_t blockLog2)
{
    constexpr uint32_t kMicroBits = 8;
    std::array<std::vector<uint32_t>, 3> bits; // The address bit each coordinate bit lands on.
    const std::string_view micro = kMicro.at(kind).at(elementLog2);
    for (uint32_t bit = 0; bit < kMicroBits; ++bit)
    {
        const char axisName = micro.at(static_cast<size_t>(2) * bit);
        const size_t index = std::string_view("0123456789").find(micro.at((static_cast<size_t>(2) * bit) + 1));
        const size_t axis = std::string_view("xyz").find(axisName);
        if (axis == std::string_view::npos)
        {
            continue;
        }
        auto& to = bits.at(axis);
        if (to.size() <= index)
        {
            to.resize(index + 1);
        }
        to.at(index) = bit;
    }
    const std::array<size_t, 3> order{1, 0, 2};
    const size_t axes = kind == kThickKind ? 3 : 2;
    for (uint32_t bit = kMicroBits; bit < blockLog2; ++bit)
    {
        bits.at(order.at((bit - kMicroBits) % axes)).push_back(bit);
    }
    Pattern pattern;
    for (size_t axis = 0; axis < bits.size(); ++axis)
    {
        const auto& from = bits.at(axis);
        auto& offsets = pattern.at(axis);
        offsets.resize(static_cast<size_t>(1) << from.size());
        for (size_t coordinate = 0; coordinate < offsets.size(); ++coordinate)
        {
            uint32_t offset = 0;
            for (size_t index = 0; index < from.size(); ++index)
            {
                offset |= ((coordinate >> index) & 1U) != 0 ? 1U << from.at(index) : 0U;
            }
            offsets.at(coordinate) = offset;
        }
    }
    return pattern;
}

// Patterns depend only on the micro tile kind, block size (256 B, 4 KiB, 64 KiB) and element size, so layouts
// share them. Built once.
const Pattern& SharedPattern(size_t kind, uint32_t elementLog2, uint32_t blockLog2)
{
    using Table = std::array<std::array<std::array<Pattern, 5>, 3>, 3>;
    static const Table kPatterns = []
    {
        Table table;
        for (size_t kindIndex = 0; kindIndex < table.size(); ++kindIndex)
        {
            for (uint32_t block = 0; block < 3; ++block)
            {
                for (uint32_t element = 0; element < 5; ++element)
                {
                    table.at(kindIndex).at(block).at(element) = BuildPattern(kindIndex, element, 8 + (4 * block));
                }
            }
        }
        return table;
    }();
    return kPatterns.at(kind).at((blockLog2 - 8) / 4).at(elementLog2);
}
} // namespace

std::optional<PlaneLayout> PlaneLayout::Create(const PlaneDesc& desc)
{
    const auto blockLog2 = BlockLog2(desc.Swizzle);
    const auto inRange = [](uint32_t value) noexcept { return value >= 1 && value <= kMaxExtent; };
    const uint32_t mode = desc.Swizzle;
    const bool threeDMode =
        mode == 0 || mode == 5 || mode == 9 || mode == 17 || mode == 21 || (mode >= 24 && mode <= 27);
    const bool valid =
        blockLog2 && inRange(desc.Width) && inRange(desc.Height) && inRange(desc.Depth) && desc.Mips >= 1 &&
        desc.Mips <= kMaxMips && std::has_single_bit(desc.ElementBytes) && desc.ElementBytes <= 16 &&
        (desc.Block == 1 || desc.Block == 4) && std::has_single_bit(desc.Samples) && desc.Samples <= 8 &&
        (desc.Samples == 1 ||
         (desc.Dimension == TextureDimension::Texture2D && desc.Mips == 1 && mode != SwizzleMode::kLinear)) &&
        (desc.Dimension != TextureDimension::Texture1D || desc.Height == 1) &&
        (desc.Dimension != TextureDimension::Texture3D || threeDMode);
    if (!valid)
    {
        return std::nullopt;
    }
    return *blockLog2 == 0 ? Linear(desc) : Tiled(desc, *blockLog2);
}

// HwlComputeSurfaceInfoLinear: rows aligned to 256 bytes, mips packed smallest first, each depth slice of a 3D
// texture holding the chain.
PlaneLayout PlaneLayout::Linear(const PlaneDesc& desc)
{
    constexpr uint32_t kRowAlignment = 256;
    const uint64_t elementBytes = desc.ElementBytes;
    const uint32_t alignment = kRowAlignment / desc.ElementBytes;
    const bool threeD = desc.Dimension == TextureDimension::Texture3D;
    PlaneLayout layout;
    layout.m_desc = desc;
    layout.m_mips.resize(desc.Mips);
    uint64_t offset = 0;
    for (uint32_t mip = desc.Mips; mip-- > 0;)
    {
        const uint32_t rows = PaddedElements(desc.Height, mip, desc.Block);
        const uint32_t pitch = RoundUp(PaddedElements(desc.Width, mip, desc.Block), alignment);
        layout.m_mips.at(mip) = MipLayout{.Width = Elements(desc.Width, mip, desc.Block),
                                          .Height = Elements(desc.Height, mip, desc.Block),
                                          .Depth = threeD ? Elements(desc.Depth, mip, 1) : 1,
                                          .Pitch = pitch,
                                          .Rows = rows,
                                          .DepthPitch = threeD ? desc.Depth : 1,
                                          .Offset = offset,
                                          .Tail = std::nullopt};
        offset += static_cast<uint64_t>(pitch) * rows * elementBytes;
    }
    layout.m_block = {alignment, 1, 1};
    layout.m_slices = desc.Depth;
    layout.m_sliceSize = offset;
    layout.m_size = offset * desc.Depth;
    layout.m_alignment = kRowAlignment;
    layout.m_firstTailMip = desc.Mips;
    return layout;
}

PlaneLayout PlaneLayout::Tiled(const PlaneDesc& desc, uint32_t blockLog2)
{
    const auto elementLog2 = static_cast<uint32_t>(std::countr_zero(desc.ElementBytes));
    const uint64_t elementBytes = desc.ElementBytes;
    const uint64_t blockBytes = static_cast<uint64_t>(1) << blockLog2;
    const bool threeD = desc.Dimension == TextureDimension::Texture3D;
    const bool thick = threeD && (IsStandard(desc.Swizzle) || IsDisplay(desc.Swizzle));
    std::array<uint32_t, 3> block{};
    if (thick)
    {
        // ComputeThickBlockDimension
        constexpr uint32_t kThickBase = 10;
        const uint32_t amplify = (blockLog2 - kThickBase) / 3;
        const uint32_t rest = (blockLog2 - kThickBase) % 3;
        const auto& base = kBlock1KThick.at(elementLog2);
        block = {base.at(0) << amplify, base.at(1) << (amplify + (rest / 2)),
                 base.at(2) << (amplify + (rest != 0 ? 1U : 0U))};
    }
    else
    {
        // ComputeThinBlockDimension
        const auto samplesLog2 = static_cast<uint32_t>(std::countr_zero(desc.Samples));
        const uint32_t elementsLog2 = blockLog2 - elementLog2 - samplesLog2;
        const bool wide = (samplesLog2 & 1U) == 0 || (blockLog2 & 1U) != 0;
        const uint32_t width = (elementsLog2 + (wide ? 1U : 0U)) / 2;
        block = {1U << width, 1U << (elementsLog2 - width), 1};
    }
    const uint32_t slices = RoundUp(desc.Depth, block.at(2));
    // Mip depths a thick layout places (thin ones store depth as slices).
    const auto mipDepth = [&](uint32_t mip) noexcept { return thick ? PaddedElements(desc.Depth, mip, 1) : 1U; };
    const auto depthOf = [&](uint32_t mip) noexcept { return threeD ? Elements(desc.Depth, mip, 1) : 1U; };
    const auto width = [&](uint32_t mip) noexcept { return Elements(desc.Width, mip, desc.Block); };
    const auto height = [&](uint32_t mip) noexcept { return Elements(desc.Height, mip, desc.Block); };

    PlaneLayout layout;
    layout.m_desc = desc;
    layout.m_block = block;
    layout.m_thick = thick;
    layout.m_firstTailMip = desc.Mips;
    auto& mips = layout.m_mips;
    uint64_t sliceSize = 0;
    if (desc.Mips == 1)
    {
        const uint32_t pitch = RoundUp(width(0), block.at(0));
        const uint32_t rows = RoundUp(height(0), block.at(1));
        mips.push_back(MipLayout{.Width = width(0),
                                 .Height = height(0),
                                 .Depth = depthOf(0),
                                 .Pitch = pitch,
                                 .Rows = rows,
                                 .DepthPitch = threeD ? slices : 1,
                                 .Offset = 0,
                                 .Tail = std::nullopt});
        sliceSize = static_cast<uint64_t>(pitch) * rows * elementBytes * desc.Samples;
    }
    else
    {
        // GetMipTailDim: the largest mip the tail takes.
        std::array<uint32_t, 3> tailMax = block;
        if (thick)
        {
            switch (blockLog2 % 3)
            {
            case 0:
                tailMax.at(1) >>= 1U;
                break;
            case 1:
                tailMax.at(0) >>= 1U;
                break;
            default:
                tailMax.at(2) >>= 1U;
                break;
            }
        }
        else
        {
            tailMax.at(0) >>= 1U;
        }
        // GetMaxNumMipsInTail; 256-byte blocks have no tail.
        const uint32_t effective = thick ? blockLog2 - ((blockLog2 - 8) / 3) : blockLog2;
        uint32_t maxInTail = effective - 4;
        if (effective == 8)
        {
            maxInTail = 0;
        }
        else if (effective <= 11)
        {
            maxInTail = 1 + (1U << (effective - 9));
        }
        // dsMipmapHtileFix: 8- and 16-bit depth enter the tail as 32-bit.
        std::array<uint32_t, 3> fixed = tailMax;
        if (desc.Swizzle == SwizzleMode::kDepth64KBX && elementLog2 <= 1)
        {
            const auto& micro = kBlock256Thin.at(elementLog2);
            fixed.at(0) /= micro.at(0) / kBlock256Thin.at(2).at(0);
            fixed.at(1) /= micro.at(1) / kBlock256Thin.at(2).at(1);
        }
        std::vector<uint64_t> sizes;
        for (uint32_t mip = 0; mip < desc.Mips; ++mip)
        {
            const uint32_t paddedWidth = PaddedElements(desc.Width, mip, desc.Block);
            const uint32_t paddedHeight = PaddedElements(desc.Height, mip, desc.Block);
            if (paddedWidth <= fixed.at(0) && paddedHeight <= fixed.at(1) && desc.Mips - mip <= maxInTail)
            {
                layout.m_firstTailMip = mip;
                sliceSize += blockBytes / block.at(2);
                break;
            }
            const uint32_t pitch = RoundUp(paddedWidth, block.at(0));
            const uint32_t rows = RoundUp(paddedHeight, block.at(1));
            const uint32_t depth = RoundUp(mipDepth(mip), block.at(2));
            const uint64_t one = static_cast<uint64_t>(pitch) * rows * elementBytes;
            sliceSize += one;
            sizes.push_back(one * block.at(2));
            mips.push_back(MipLayout{.Width = width(mip),
                                     .Height = height(mip),
                                     .Depth = depthOf(mip),
                                     .Pitch = pitch,
                                     .Rows = rows,
                                     .DepthPitch = threeD ? depth : 1,
                                     .Offset = 0,
                                     .Tail = std::nullopt});
        }
        // Standard mips from the smallest up, after the tail block.
        const uint32_t firstTail = layout.m_firstTailMip;
        uint64_t offset = firstTail < desc.Mips ? blockBytes : 0;
        for (size_t mip = firstTail; mip-- > 0;)
        {
            mips.at(mip).Offset = offset;
            offset += sizes.at(mip);
        }
        const std::array<uint32_t, 2> micro =
            thick ? std::array{kBlock256Thick.at(elementLog2).at(0), kBlock256Thick.at(elementLog2).at(1)}
                  : kBlock256Thin.at(elementLog2);
        uint32_t pitch = tailMax.at(0);
        uint32_t rows = tailMax.at(1);
        for (uint32_t mip = firstTail; mip < desc.Mips; ++mip)
        {
            constexpr uint32_t kLargeTail = 6;
            const uint32_t position = maxInTail - 1 - (mip - firstTail);
            const uint32_t tailOffset = position > kLargeTail ? 16U << position : position << 8U;
            // Address bits 8 and up of the offset: odd ones x, even ones y.
            const auto bits = [&](uint32_t from) noexcept
            {
                uint32_t value = 0;
                for (uint32_t bit = 0; bit < 6; ++bit)
                {
                    value |= ((tailOffset >> (from + (2 * bit))) & 1U) << bit;
                }
                return value;
            };
            uint32_t x = bits(9);
            uint32_t y = bits(8);
            if ((blockLog2 & 1U) != 0)
            {
                std::swap(x, y);
                if ((elementLog2 & 1U) != 0)
                {
                    y = (y << 1U) | (x & 1U);
                    x >>= 1U;
                }
            }
            mips.push_back(
                MipLayout{.Width = width(mip),
                          .Height = height(mip),
                          .Depth = depthOf(mip),
                          .Pitch = pitch,
                          .Rows = rows,
                          .DepthPitch = thick ? RoundUp(mipDepth(mip), kBlock256Thick.at(elementLog2).at(2)) : 1,
                          .Offset = 0,
                          .Tail = MipTail{.Offset = tailOffset, .X = x * micro.at(0), .Y = y * micro.at(1)}});
            pitch = std::max(pitch >> 1U, micro.at(0));
            rows = std::max(rows >> 1U, micro.at(1));
        }
    }
    // Thick layouts store each depth slab's chain together.
    const uint64_t slab = thick ? block.at(2) : 1;
    layout.m_sliceSize = sliceSize * slab;
    layout.m_slices = slices / block.at(2);
    layout.m_size = layout.m_sliceSize * layout.m_slices;
    layout.m_alignment = blockBytes;
    if (!IsXor(desc.Swizzle) && desc.Samples == 1)
    {
        size_t kind = IsDisplay(desc.Swizzle) ? 1 : 0;
        if (thick)
        {
            kind = kThickKind;
        }
        layout.m_pattern = &SharedPattern(kind, elementLog2, blockLog2);
    }
    return layout;
}

bool PlaneLayout::Addressable() const noexcept
{
    return m_desc.Swizzle == SwizzleMode::kLinear || m_pattern != nullptr;
}

std::pair<uint32_t, uint32_t> PlaneLayout::Split(uint32_t z) const noexcept
{
    return m_thick ? std::pair{z / m_block.at(2), z % m_block.at(2)} : std::pair{z, 0U};
}

uint64_t PlaneLayout::Row(const MipLayout& mip, uint32_t y, uint32_t z) const
{
    const uint32_t blockWidth = m_block.at(0);
    const uint32_t blockHeight = m_block.at(1);
    const auto log2 = static_cast<uint32_t>(std::countr_zero(m_alignment));
    // In the tail, the pattern of the shifted position gives the mip's offset inside the tail block.
    const uint32_t row = y + (mip.Tail ? mip.Tail->Y : 0);
    const uint64_t blocks = static_cast<uint64_t>(row / blockHeight) * (mip.Pitch / blockWidth);
    return (blocks << log2) + (m_pattern->at(1).at(row % blockHeight) | m_pattern->at(2).at(z));
}

uint64_t PlaneLayout::Column(const MipLayout& mip, uint32_t x) const
{
    const uint32_t blockWidth = m_block.at(0);
    const uint32_t column = x + (mip.Tail ? mip.Tail->X : 0);
    return (static_cast<uint64_t>(column / blockWidth) << static_cast<uint32_t>(std::countr_zero(m_alignment))) +
           m_pattern->at(0).at(column % blockWidth);
}

LayoutError PlaneLayout::Offset(uint32_t mip, uint32_t x, uint32_t y, uint32_t z, uint64_t& offset) const
{
    if (mip >= m_mips.size())
    {
        return LayoutError::Invalid;
    }
    const MipLayout& level = m_mips.at(mip);
    const uint32_t depth = m_desc.Dimension == TextureDimension::Texture3D ? level.Depth : m_slices;
    if (x >= level.Width || y >= level.Height || z >= depth)
    {
        return LayoutError::Invalid;
    }
    if (!Addressable())
    {
        return LayoutError::Unsupported;
    }
    const auto [slice, inner] = Split(z);
    const uint64_t base = (static_cast<uint64_t>(slice) * m_sliceSize) + level.Offset;
    if (m_desc.Swizzle == SwizzleMode::kLinear)
    {
        offset = base + (((static_cast<uint64_t>(y) * level.Pitch) + x) * m_desc.ElementBytes);
        return LayoutError::None;
    }
    offset = base + Row(level, y, inner) + Column(level, x);
    return LayoutError::None;
}

uint64_t PlaneLayout::BytesFrom(uint32_t first) const
{
    const bool whole = first == 0 || m_slices != 1 || m_thick || m_desc.Dimension == TextureDimension::Texture3D ||
                       m_desc.Samples != 1 || first >= m_desc.Mips;
    if (whole)
    {
        return m_size;
    }
    uint64_t end = 0;
    for (size_t mip = first; mip < m_mips.size(); ++mip)
    {
        const MipLayout& level = m_mips.at(mip);
        end = std::max(end, level.Tail ? m_alignment
                                       : level.Offset +
                                             (static_cast<uint64_t>(level.Pitch) * level.Rows * m_desc.ElementBytes));
    }
    return std::min(end, m_size);
}

struct PlaneLayout::Copy
{
    std::span<const std::byte> Source;
    std::span<std::byte> Destination;
    bool Detile = false; // Tiled to linear.
    uint32_t Mip = 0;
    uint32_t Slice = 0;
    size_t RowPitch = 0;
    size_t DepthPitch = 0;
};

LayoutError PlaneLayout::Tile(std::span<std::byte> tiled, uint32_t mip, uint32_t slice,
                              std::span<const std::byte> linear, size_t rowPitch, size_t depthPitch) const
{
    return Walk(Copy{.Source = linear,
                     .Destination = tiled,
                     .Detile = false,
                     .Mip = mip,
                     .Slice = slice,
                     .RowPitch = rowPitch,
                     .DepthPitch = depthPitch});
}

LayoutError PlaneLayout::Detile(std::span<const std::byte> tiled, uint32_t mip, uint32_t slice,
                                std::span<std::byte> linear, size_t rowPitch, size_t depthPitch) const
{
    return Walk(Copy{.Source = tiled,
                     .Destination = linear,
                     .Detile = true,
                     .Mip = mip,
                     .Slice = slice,
                     .RowPitch = rowPitch,
                     .DepthPitch = depthPitch});
}

LayoutError PlaneLayout::Walk(const Copy& copy) const
{
    if (copy.Mip >= m_mips.size())
    {
        return LayoutError::Invalid;
    }
    const MipLayout& level = m_mips.at(copy.Mip);
    const bool threeD = m_desc.Dimension == TextureDimension::Texture3D;
    if ((threeD && copy.Slice != 0) || copy.Slice >= m_slices)
    {
        return LayoutError::Invalid;
    }
    if (!Addressable())
    {
        return LayoutError::Unsupported;
    }
    const size_t elementBytes = m_desc.ElementBytes;
    const size_t rowBytes = static_cast<size_t>(level.Width) * elementBytes;
    const size_t sliceBytes = (static_cast<size_t>(level.Height - 1) * copy.RowPitch) + rowBytes;
    if (level.Depth > 1 && copy.DepthPitch < sliceBytes)
    {
        return LayoutError::TooSmall;
    }
    const size_t linearNeed = (static_cast<size_t>(level.Depth - 1) * copy.DepthPitch) + sliceBytes;
    const size_t tiledNeed = copy.Detile ? BytesFrom(copy.Mip) : m_size;
    const size_t tiledSize = copy.Detile ? copy.Source.size() : copy.Destination.size();
    const size_t linearSize = copy.Detile ? copy.Destination.size() : copy.Source.size();
    if (tiledSize < tiledNeed || linearSize < linearNeed || copy.RowPitch < rowBytes)
    {
        return LayoutError::TooSmall;
    }
    // Copies `bytes` between a tiled and a linear offset, checked against both buffers.
    bool inside = true;
    const auto run = [&](size_t tiled, size_t linear, size_t bytes)
    {
        const size_t from = copy.Detile ? tiled : linear;
        const size_t to = copy.Detile ? linear : tiled;
        if (from > copy.Source.size() || copy.Source.size() - from < bytes || to > copy.Destination.size() ||
            copy.Destination.size() - to < bytes)
        {
            inside = false;
            return;
        }
        std::memcpy(copy.Destination.subspan(to).data(), copy.Source.subspan(from).data(), bytes);
    };
    const bool linear = m_desc.Swizzle == SwizzleMode::kLinear;
    // The row and depth add one base to every column, so a row's contiguous runs repeat on every row.
    struct Run
    {
        size_t Tiled;
        size_t Linear;
        size_t Bytes;
    };
    std::vector<Run> runs;
    if (!linear)
    {
        size_t firstLinear = 0;
        auto firstTiled = static_cast<size_t>(Column(level, 0));
        for (uint32_t x = 1; x < level.Width; ++x)
        {
            const auto offset = static_cast<size_t>(Column(level, x));
            const size_t at = static_cast<size_t>(x) * elementBytes;
            if (offset != firstTiled + (at - firstLinear))
            {
                runs.push_back(Run{.Tiled = firstTiled, .Linear = firstLinear, .Bytes = at - firstLinear});
                firstTiled = offset;
                firstLinear = at;
            }
        }
        runs.push_back(Run{.Tiled = firstTiled, .Linear = firstLinear, .Bytes = rowBytes - firstLinear});
    }
    const uint32_t first = threeD ? 0 : copy.Slice;
    for (uint32_t z = 0; z < level.Depth && inside; ++z)
    {
        const auto [slice, inner] = Split(first + z);
        const uint64_t base = (static_cast<uint64_t>(slice) * m_sliceSize) + level.Offset;
        for (uint32_t y = 0; y < level.Height && inside; ++y)
        {
            const size_t linearRow =
                (static_cast<size_t>(z) * copy.DepthPitch) + (static_cast<size_t>(y) * copy.RowPitch);
            if (linear)
            {
                run(static_cast<size_t>(base + (static_cast<uint64_t>(y) * level.Pitch * elementBytes)), linearRow,
                    rowBytes);
                continue;
            }
            const auto tiledRow = static_cast<size_t>(base + Row(level, y, inner));
            for (const Run& piece : runs)
            {
                run(tiledRow + piece.Tiled, linearRow + piece.Linear, piece.Bytes);
            }
        }
    }
    return inside ? LayoutError::None : LayoutError::TooSmall;
}

std::optional<FormatLayout> FormatLayoutOf(uint32_t dxgiFormat) noexcept
{
    const auto in = [&](uint32_t first, uint32_t last) noexcept { return dxgiFormat >= first && dxgiFormat <= last; };
    const auto is = [&](std::initializer_list<uint32_t> formats) noexcept
    { return std::ranges::find(formats, dxgiFormat) != formats.end(); };
    if (in(1, 4))
    {
        return FormatLayout{.Bytes = 16, .Block = 1, .Stencil = false};
    }
    if (in(9, 18))
    {
        return FormatLayout{.Bytes = 8, .Block = 1, .Stencil = false};
    }
    if (in(19, 22) || in(44, 47))
    {
        return FormatLayout{.Bytes = 4, .Block = 1, .Stencil = true};
    }
    if (in(23, 43) || in(87, 93) || is({67, 116, 117}))
    {
        return FormatLayout{.Bytes = 4, .Block = 1, .Stencil = false};
    }
    if (in(48, 59) || is({85, 86, 115}))
    {
        return FormatLayout{.Bytes = 2, .Block = 1, .Stencil = false};
    }
    if (in(118, 120))
    {
        return FormatLayout{.Bytes = 2, .Block = 1, .Stencil = true};
    }
    if (in(60, 65))
    {
        return FormatLayout{.Bytes = 1, .Block = 1, .Stencil = false};
    }
    if (in(70, 72) || in(79, 81))
    {
        return FormatLayout{.Bytes = 8, .Block = 4, .Stencil = false};
    }
    if (in(73, 78) || in(82, 84) || in(94, 99))
    {
        return FormatLayout{.Bytes = 16, .Block = 4, .Stencil = false};
    }
    return std::nullopt;
}

std::optional<TextureLayout> TextureLayout::Create(const TextureDesc& desc)
{
    const auto format = FormatLayoutOf(desc.Format);
    if (!format)
    {
        return std::nullopt;
    }
    const uint32_t depth3d = desc.Dimension == TextureDimension::Texture3D ? desc.DepthOrArray : 1;
    const uint32_t mips = desc.Mips != 0
                              ? desc.Mips
                              : static_cast<uint32_t>(std::bit_width(std::max({desc.Width, desc.Height, depth3d, 1U})));
    const auto plane = [&](uint32_t bytes) noexcept
    {
        return PlaneDesc{.Dimension = desc.Dimension,
                         .Width = desc.Width,
                         .Height = desc.Height,
                         .Depth = desc.DepthOrArray,
                         .Mips = mips,
                         .ElementBytes = bytes,
                         .Block = format->Block,
                         .Samples = std::max(desc.Samples, 1U),
                         .Swizzle = desc.Swizzle};
    };
    auto data = PlaneLayout::Create(plane(format->Bytes));
    if (!data)
    {
        return std::nullopt;
    }
    TextureLayout texture;
    texture.Planes.push_back(TexturePlane{.Offset = 0, .Stencil = false, .Layout = std::move(*data)});
    if (format->Stencil)
    {
        auto stencil = PlaneLayout::Create(plane(1));
        if (!stencil)
        {
            return std::nullopt;
        }
        const uint64_t alignment = stencil->Alignment();
        const uint64_t offset = ((texture.Planes.front().Layout.Size() + alignment - 1) / alignment) * alignment;
        texture.Planes.push_back(TexturePlane{.Offset = offset, .Stencil = true, .Layout = std::move(*stencil)});
    }
    const TexturePlane& last = texture.Planes.back();
    texture.Size = last.Offset + last.Layout.Size();
    for (const TexturePlane& each : texture.Planes)
    {
        texture.Alignment = std::max(texture.Alignment, each.Layout.Alignment());
    }
    return texture;
}
} // namespace OpenEra::Graphics
