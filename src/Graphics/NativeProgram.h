#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

namespace OpenEra::Graphics
{
// What the console compiler puts after a native shader's program header, as observed in shipped titles:
// "XDAT", a version, the table's size in bytes, then entries locating blobs within the DXIL part.
#pragma pack(push, 1)
struct NativeIndexHeader
{
    uint32_t Magic; // "XDAT"
    uint32_t Version;
    uint32_t TableBytes;
};
static_assert(sizeof(NativeIndexHeader) == 12);

struct NativeIndexEntry
{
    uint32_t Kind;
    uint32_t Offset; // From the DXIL part's start.
    uint32_t Size;
};
static_assert(sizeof(NativeIndexEntry) == 12);

// The entry holding the program: this header, then a zlib stream of the "FSSM" block the GPU code is in.
struct CompressedProgramHeader
{
    uint32_t Magic; // "XBCH"
    uint32_t Version;
    uint32_t CompressedBytes;
    uint32_t Reserved0;
    uint32_t UncompressedBytes;
    uint32_t Reserved1;
};
static_assert(sizeof(CompressedProgramHeader) == 24);
#pragma pack(pop)

inline constexpr uint32_t kCompressedProgramKind = 13;

struct NativeProgram
{
    uint32_t ProgramVersion = 0;           // The program header's: shader kind and model.
    std::vector<uint32_t> Code;            // RDNA2 machine code.
    std::array<uint32_t, 3> ThreadGroup{}; // Compute shaders' [numthreads], from the FSSM block.
};

// The native GPU code a console shader container carries; nothing if it has none this can read.
[[nodiscard]] std::optional<NativeProgram> ReadNativeProgram(std::span<const std::byte> container);
} // namespace OpenEra::Graphics
