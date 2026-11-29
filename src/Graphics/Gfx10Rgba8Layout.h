#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>

namespace OpenEra::Graphics
{
// One uncompressed, single-sample 2D RGBA8 image with one slice and one mip.
// Layout facts come from AMD AddrLib in Mesa (MIT), ADDR_SW_64KB_S (non-XOR).
// https://gitlab.freedesktop.org/mesa/mesa/-/tree/5c142e46f3f6e752ed745fd48912ebb8fad67145/src/amd/addrlib
// The implementation uses layout facts only; no source code was copied.
class Gfx10Rgba8Layout
{
public:
    [[nodiscard]] static std::optional<Gfx10Rgba8Layout> Create(uint32_t width, uint32_t height) noexcept;

    // The tiled allocation uses 64 KiB blocks and the minimum tile-aligned pitch.
    [[nodiscard]] size_t TiledPitchInTexels() const noexcept;
    [[nodiscard]] size_t TiledSize() const noexcept;
    [[nodiscard]] std::optional<size_t> TiledOffset(uint32_t x, uint32_t y) const noexcept;

    // Minimum span length for a linear footprint. The last row needs no trailing padding.
    [[nodiscard]] std::optional<size_t> LinearSize(size_t rowPitch) const noexcept;

    // Pass linear bytes starting at the footprint offset with its row pitch.
    // These copies preserve destination padding. Invalid pitches, short spans, and overlapping
    // footprints fail before any writes.
    [[nodiscard]] bool Detile(std::span<const std::byte> tiled, std::span<std::byte> linear,
                              size_t rowPitch) const noexcept;
    [[nodiscard]] bool Retile(std::span<const std::byte> linear, std::span<std::byte> tiled,
                              size_t rowPitch) const noexcept;

private:
    Gfx10Rgba8Layout(uint32_t width, uint32_t height, size_t tilesPerRow, size_t tiledSize) noexcept;
    [[nodiscard]] size_t Offset(uint32_t x, uint32_t y) const noexcept;

    template <bool ToLinear>
    [[nodiscard]] bool Copy(std::span<const std::byte> source, std::span<std::byte> destination,
                            size_t rowPitch) const noexcept;

    uint32_t m_width;
    uint32_t m_height;
    size_t m_tilesPerRow;
    size_t m_tiledSize;
};
} // namespace OpenEra::Graphics
