#pragma once

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

namespace OpenEra::Graphics
{
// A shader container: a header with a digest, then fourCC-tagged parts ("DXIL", "PSV0", "RTS0", ...).
#pragma pack(push, 1)
struct ContainerHeader
{
    uint32_t Magic; // "DXBC"
    std::array<uint8_t, 16> Digest;
    uint16_t MajorVersion;
    uint16_t MinorVersion;
    uint32_t ContainerSize;
    uint32_t PartCount;
    // PartCount offsets (from the container's start) follow, one per part.
};
static_assert(sizeof(ContainerHeader) == 32);

struct PartHeader
{
    uint32_t FourCc;
    uint32_t PartSize; // Bytes after this header.
};
static_assert(sizeof(PartHeader) == 8);

// The start of a DXIL part.
struct ProgramHeader
{
    uint32_t ProgramVersion; // Shader kind and model.
    uint32_t SizeInWords;    // The whole part, in 32-bit words.
    uint32_t DxilMagic;      // "DXIL"
    uint32_t DxilVersion;
    uint32_t BitcodeOffset; // From DxilMagic.
    uint32_t BitcodeSize;
};
static_assert(sizeof(ProgramHeader) == 24);
#pragma pack(pop)

constexpr uint32_t FourCc(char a, char b, char c, char d) noexcept
{
    return std::bit_cast<uint32_t>(std::array<char, 4>{a, b, c, d});
}
inline constexpr uint32_t kContainerMagic = FourCc('D', 'X', 'B', 'C');
inline constexpr uint32_t kDxilPart = FourCc('D', 'X', 'I', 'L');
// The offset ProgramHeader::BitcodeOffset counts from.
inline constexpr size_t kBitcodeOffsetBase = 8;

struct ContainerPart
{
    uint32_t FourCc = 0;
    std::span<const std::byte> Data;
};

// A container's parts, in order; nothing if it isn't a well-formed container.
[[nodiscard]] std::optional<std::vector<ContainerPart>> ReadContainer(std::span<const std::byte> container);

// A DXIL part's LLVM bitcode, where its program header points; nothing if it has none there.
[[nodiscard]] std::optional<std::span<const std::byte>> ProgramBitcode(std::span<const std::byte> dxilPart) noexcept;

// Whether a container's shader binds a resource in register space `space`, from its pipeline state validation part
// (PSV0), which the compiler keeps when it strips reflection and resource names.
[[nodiscard]] bool BindsRegisterSpace(std::span<const std::byte> container, uint32_t space) noexcept;

// A version 1.0 container of `parts`, in order, with its digest.
[[nodiscard]] std::vector<std::byte> WriteContainer(std::span<const ContainerPart> parts);

// The digest a container's header carries, of everything after it: MD5's rounds with the final block laid out
// as DirectXShaderCompiler (University of Illinois/NCSA licence) lays it out. The D3D12 runtime checks it.
[[nodiscard]] std::array<uint8_t, 16> ContainerDigest(std::span<const std::byte> afterDigest) noexcept;
} // namespace OpenEra::Graphics
