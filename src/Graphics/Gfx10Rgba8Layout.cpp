#include "Graphics/Gfx10Rgba8Layout.h"

#include <array>
#include <cstring>
#include <functional>
#include <limits>
#include <memory>

namespace OpenEra::Graphics
{
namespace
{
constexpr size_t kBytesPerTexel = 4;
constexpr size_t kTileEdge = 128;
constexpr size_t kTileSize = kTileEdge * kTileEdge * kBytesPerTexel;

// Address bits 2..15 within a 64 KiB block receive these coordinate bits in
// order: x0, x1, y0, y1, y2, x2, y3, x3, y4, x4, y5, x5, y6, x6.
constexpr auto kXAddressBits = std::to_array<unsigned>({2, 3, 7, 9, 11, 13, 15});
constexpr auto kYAddressBits = std::to_array<unsigned>({4, 5, 6, 8, 10, 12, 14});

constexpr auto AxisOffsets(const std::array<unsigned, 7>& addressBits)
{
    std::array<size_t, kTileEdge> offsets{};
    for (size_t coord = 0; coord < offsets.size(); ++coord)
    {
        for (size_t bit = 0; bit < addressBits.size(); ++bit)
        {
            offsets.at(coord) |= ((coord >> bit) & 1) << addressBits.at(bit);
        }
    }
    return offsets;
}

constexpr auto kXOffsets = AxisOffsets(kXAddressBits);
constexpr auto kYOffsets = AxisOffsets(kYAddressBits);
} // namespace

Gfx10Rgba8Layout::Gfx10Rgba8Layout(uint32_t width, uint32_t height, size_t tilesPerRow, size_t tiledSize) noexcept
    : m_width(width)
    , m_height(height)
    , m_tilesPerRow(tilesPerRow)
    , m_tiledSize(tiledSize)
{
}

std::optional<Gfx10Rgba8Layout> Gfx10Rgba8Layout::Create(uint32_t width, uint32_t height) noexcept
{
    if (width == 0 || height == 0)
    {
        return std::nullopt;
    }
    const size_t tilesPerRow = 1 + ((width - 1) / kTileEdge);
    const size_t tileRows = 1 + ((height - 1) / kTileEdge);
    if (tilesPerRow > std::numeric_limits<size_t>::max() / kTileSize / tileRows)
    {
        return std::nullopt;
    }
    return Gfx10Rgba8Layout(width, height, tilesPerRow, tilesPerRow * tileRows * kTileSize);
}

size_t Gfx10Rgba8Layout::TiledPitchInTexels() const noexcept
{
    return m_tilesPerRow * kTileEdge;
}

size_t Gfx10Rgba8Layout::TiledSize() const noexcept
{
    return m_tiledSize;
}

size_t Gfx10Rgba8Layout::Offset(uint32_t x, uint32_t y) const noexcept
{
    const size_t tileRow = y / kTileEdge;
    const size_t tile = (tileRow * m_tilesPerRow) + (x / kTileEdge);
    return (tile * kTileSize) + kYOffsets.at(y % kTileEdge) + kXOffsets.at(x % kTileEdge);
}

std::optional<size_t> Gfx10Rgba8Layout::TiledOffset(uint32_t x, uint32_t y) const noexcept
{
    if (x >= m_width || y >= m_height)
    {
        return std::nullopt;
    }
    return Offset(x, y);
}

std::optional<size_t> Gfx10Rgba8Layout::LinearSize(size_t rowPitch) const noexcept
{
    const size_t rowBytes = m_width * kBytesPerTexel;
    const size_t fullRows = m_height - 1;
    if (rowPitch < rowBytes || (fullRows != 0 && rowPitch > (std::numeric_limits<size_t>::max() - rowBytes) / fullRows))
    {
        return std::nullopt;
    }
    return (fullRows * rowPitch) + rowBytes;
}

bool Gfx10Rgba8Layout::Detile(std::span<const std::byte> tiled, std::span<std::byte> linear,
                              size_t rowPitch) const noexcept
{
    return Copy<true>(tiled, linear, rowPitch);
}

bool Gfx10Rgba8Layout::Retile(std::span<const std::byte> linear, std::span<std::byte> tiled,
                              size_t rowPitch) const noexcept
{
    return Copy<false>(linear, tiled, rowPitch);
}

template <bool ToLinear>
bool Gfx10Rgba8Layout::Copy(std::span<const std::byte> source, std::span<std::byte> destination,
                            size_t rowPitch) const noexcept
{
    const auto linearSize = LinearSize(rowPitch);
    if (!linearSize)
    {
        return false;
    }
    const size_t sourceSize = ToLinear ? m_tiledSize : *linearSize;
    const size_t destinationSize = ToLinear ? *linearSize : m_tiledSize;
    if (source.size() < sourceSize || destination.size() < destinationSize)
    {
        return false;
    }
    const std::less<> less;
    if (less(source.data(), std::to_address(destination.first(destinationSize).end())) &&
        less(destination.data(), std::to_address(source.first(sourceSize).end())))
    {
        return false;
    }

    for (uint32_t y = 0; y < m_height; ++y)
    {
        const size_t rowStart = y * rowPitch;
        for (uint32_t x = 0; x < m_width; ++x)
        {
            const size_t linearOffset = rowStart + (x * kBytesPerTexel);
            const size_t tiledOffset = Offset(x, y);
            const auto from = source.subspan(ToLinear ? tiledOffset : linearOffset, kBytesPerTexel);
            const auto to = destination.subspan(ToLinear ? linearOffset : tiledOffset, kBytesPerTexel);
            std::memcpy(to.data(), from.data(), kBytesPerTexel);
        }
    }
    return true;
}
} // namespace OpenEra::Graphics
