#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

namespace OpenEra::Graphics
{
// Texture layouts of the Xbox Series X|S GPU (RDNA2): a texture's size and alignment, where each mip and array
// slice starts, each element's address, and copies between tiled memory and linear rows. Titles get these from
// the console's texture library (xg_xs.dll) and place and fill textures in their own memory by them.
//
// Units: an element is a texel, or a 4x4 block of a block-compressed format. The mips of one array slice (or of
// one depth slab of a thick 3D texture) are stored together, smallest first: the mip tail (the small mips
// sharing one block) at offset 0, mip 0 last.

// Swizzle modes, by their hardware numbers.
namespace SwizzleMode
{
inline constexpr uint32_t kLinear = 0;
inline constexpr uint32_t kStandard256B = 1;
inline constexpr uint32_t kDisplay256B = 2;
inline constexpr uint32_t kStandard4KB = 5;
inline constexpr uint32_t kDisplay4KB = 6;
inline constexpr uint32_t kStandard64KB = 9;
inline constexpr uint32_t kDisplay64KB = 10;
inline constexpr uint32_t kStandard64KBT = 17;
inline constexpr uint32_t kDisplay64KBT = 18;
inline constexpr uint32_t kStandard4KBX = 21;
inline constexpr uint32_t kDisplay4KBX = 22;
inline constexpr uint32_t kRender4KBX = 23;
inline constexpr uint32_t kDepth64KBX = 24;
inline constexpr uint32_t kStandard64KBX = 25;
inline constexpr uint32_t kDisplay64KBX = 26;
inline constexpr uint32_t kRender64KBX = 27;
} // namespace SwizzleMode

enum class TextureDimension : uint8_t
{
    Texture1D,
    Texture2D,
    Texture3D,
};

enum class LayoutError : uint8_t
{
    None,
    Invalid,     // Outside the texture, or a buffer that doesn't fit the description.
    Unsupported, // A valid layout whose addressing isn't implemented (pipe and bank XOR modes, MSAA).
    TooSmall,    // A buffer smaller than the layout or the rows need.
};

// One plane of a texture.
struct PlaneDesc
{
    TextureDimension Dimension = TextureDimension::Texture2D;
    uint32_t Width = 1; // In texels.
    uint32_t Height = 1;
    uint32_t Depth = 1; // Of a 3D texture, else the array size.
    uint32_t Mips = 1;
    uint32_t ElementBytes = 4; // 1, 2, 4, 8 or 16.
    uint32_t Block = 1;        // Texels per element side: 1, or 4 for block compression.
    uint32_t Samples = 1;
    uint32_t Swizzle = SwizzleMode::kLinear;
};

// Where a mip in the mip tail starts: its byte offset in the tail block, and its element position.
struct MipTail
{
    uint32_t Offset = 0;
    uint32_t X = 0;
    uint32_t Y = 0;
};

// Where one mip lives inside a slice.
struct MipLayout
{
    uint32_t Width = 0; // In elements; depth 1 unless the texture is 3D.
    uint32_t Height = 0;
    uint32_t Depth = 0;
    uint32_t Pitch = 0; // Padded size in elements: whole blocks, or the tail's share of one.
    uint32_t Rows = 0;
    uint32_t DepthPitch = 0;
    uint64_t Offset = 0; // Of its first block in the slice (0 in the tail).
    std::optional<MipTail> Tail;
};

class PlaneLayout
{
public:
    // Nothing for a description that makes no texture: a zero or oversized extent, a bad element size, a mode
    // the dimension can't use, too many mips.
    [[nodiscard]] static std::optional<PlaneLayout> Create(const PlaneDesc& desc);

    [[nodiscard]] const PlaneDesc& Desc() const noexcept { return m_desc; }
    // Block dimensions in elements (linear: the pitch alignment, 1, 1).
    [[nodiscard]] const std::array<uint32_t, 3>& Block() const noexcept { return m_block; }
    // 3D blocks span Block()[2] depth slices (3D standard and display modes).
    [[nodiscard]] bool Thick() const noexcept { return m_thick; }
    // Array slices, depth slabs (thick), or depth slices (thin and linear 3D).
    [[nodiscard]] uint32_t Slices() const noexcept { return m_slices; }
    // Bytes of one slice: its whole mip chain.
    [[nodiscard]] uint64_t SliceSize() const noexcept { return m_sliceSize; }
    [[nodiscard]] uint64_t Size() const noexcept { return m_size; }
    [[nodiscard]] uint64_t Alignment() const noexcept { return m_alignment; }
    // The first mip in the tail; Mips().size() without one.
    [[nodiscard]] uint32_t FirstTailMip() const noexcept { return m_firstTailMip; }
    [[nodiscard]] const std::vector<MipLayout>& Mips() const noexcept { return m_mips; }

    // Whether Offset and the copies work: linear, and the modes without pipe or bank XOR, single-sampled.
    [[nodiscard]] bool Addressable() const noexcept;
    // Byte offset of element (x, y) of `mip` in array slice or depth slice `z`.
    [[nodiscard]] LayoutError Offset(uint32_t mip, uint32_t x, uint32_t y, uint32_t z, uint64_t& offset) const;
    // Bytes from the texture's start that `first` and the smaller mips take (streamed textures hold only those).
    [[nodiscard]] uint64_t BytesFrom(uint32_t first) const;
    // Copies one subresource between tiled memory and linear rows: `mip` of array slice `slice` (3D: every
    // depth slice of the mip, `slice` 0). Rows are `rowPitch` bytes apart, depth slices `depthPitch`.
    [[nodiscard]] LayoutError Tile(std::span<std::byte> tiled, uint32_t mip, uint32_t slice,
                                   std::span<const std::byte> linear, size_t rowPitch, size_t depthPitch) const;
    [[nodiscard]] LayoutError Detile(std::span<const std::byte> tiled, uint32_t mip, uint32_t slice,
                                     std::span<std::byte> linear, size_t rowPitch, size_t depthPitch) const;

private:
    // Byte offsets inside a block for each coordinate, per axis; empty when not addressable.
    using Pattern = std::array<std::vector<uint32_t>, 3>;

    static PlaneLayout Linear(const PlaneDesc& desc);
    static PlaneLayout Tiled(const PlaneDesc& desc, uint32_t blockLog2);
    [[nodiscard]] std::pair<uint32_t, uint32_t> Split(uint32_t z) const noexcept;
    [[nodiscard]] uint64_t Row(const MipLayout& mip, uint32_t y, uint32_t z) const;
    [[nodiscard]] uint64_t Column(const MipLayout& mip, uint32_t x) const;
    struct Copy;
    [[nodiscard]] LayoutError Walk(const Copy& copy) const;

    PlaneDesc m_desc;
    std::array<uint32_t, 3> m_block{};
    bool m_thick = false;
    uint32_t m_slices = 0;
    uint64_t m_sliceSize = 0;
    uint64_t m_size = 0;
    uint64_t m_alignment = 0;
    uint32_t m_firstTailMip = 0;
    std::vector<MipLayout> m_mips;
    const Pattern* m_pattern = nullptr;
};

// What a DXGI format stores per element: bytes, texels per element side (4 for block compression), and whether
// its stencil is a second plane. Nothing for 96-bit, 1-bit, packed 4:2:2 and video formats.
struct FormatLayout
{
    uint32_t Bytes = 0;
    uint32_t Block = 1;
    bool Stencil = false;
};
[[nodiscard]] std::optional<FormatLayout> FormatLayoutOf(uint32_t dxgiFormat) noexcept;

// A texture as the console allocates it: a resource description with a swizzle mode.
struct TextureDesc
{
    TextureDimension Dimension = TextureDimension::Texture2D;
    uint32_t Width = 1;
    uint32_t Height = 1;
    uint32_t DepthOrArray = 1;
    uint32_t Mips = 0; // 0: the full chain.
    uint32_t Format = 0;
    uint32_t Samples = 1;
    uint32_t Swizzle = SwizzleMode::kLinear;
};

struct TexturePlane
{
    uint64_t Offset = 0; // From the texture's start.
    bool Stencil = false;
    PlaneLayout Layout;
};

// Every data plane of a texture (depth, then stencil), placed one after the other. Compression metadata planes
// aren't made: the host renders render targets and depth, so nothing reads them.
struct TextureLayout
{
    std::vector<TexturePlane> Planes;
    uint64_t Size = 0;
    uint64_t Alignment = 0;

    [[nodiscard]] static std::optional<TextureLayout> Create(const TextureDesc& desc);
};
} // namespace OpenEra::Graphics
