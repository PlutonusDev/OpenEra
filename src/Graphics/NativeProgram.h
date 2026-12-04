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

// Where a shader's user SGPRs come from, one entry per resource or constant block it uses: the table an FSSM
// block gives after its code (observed in shipped titles).
struct UserDataEntry
{
    uint32_t Kind;     // UserDataKind.
    uint32_t Offset;   // Within the parameter (observed in 8-byte steps).
    uint32_t Count;    // Dwords, for root constants and descriptors.
    uint32_t Register; // The resource's shader register (500 and up: root constants).
    uint32_t Location; // The root parameter in bits 8-15, the first SGPR in bits 0-7.
};
static_assert(sizeof(UserDataEntry) == 20);
#pragma pack(pop)

// The width of UserDataEntry::Kind, so unknown kinds read as themselves.
enum class UserDataKind : uint32_t // NOLINT(performance-enum-size)
{
    RootConstants = 0,   // Count dwords of the parameter's constants.
    RootDescriptor = 1,  // The parameter's 64-bit GPU address.
    TableDescriptor = 3, // The low 32 bits of the descriptor table's GPU address.
};

inline constexpr uint32_t kCompressedProgramKind = 13;

struct NativeProgram
{
    uint32_t ProgramVersion = 0;           // The program header's: shader kind and model.
    std::vector<uint32_t> Code;            // RDNA2 machine code.
    std::array<uint32_t, 3> ThreadGroup{}; // Compute shaders' [numthreads], from the FSSM block.
    uint32_t ComputeResources = 0;         // Compute shaders' COMPUTE_PGM_RSRC2: user SGPRs, group IDs.
    std::vector<UserDataEntry> UserData;
};

// The program header's shader kind, in ProgramVersion's upper 16 bits.
inline constexpr uint32_t kPixelShaderKind = 0;
inline constexpr uint32_t kVertexShaderKind = 1;
inline constexpr uint32_t kComputeShaderKind = 5;

// The native GPU code a console shader container carries, or a bare program's; nothing if it has none this can
// read.
[[nodiscard]] std::optional<NativeProgram> ReadNativeProgram(std::span<const std::byte> container);

// A native program that came without a container, as console pipelines made from native code give theirs, written
// so the shader cache can name, keep and bake it like a container: OpenEra's header, then the code.
[[nodiscard]] std::vector<std::byte> WriteBareProgram(const NativeProgram& program);
[[nodiscard]] bool IsBareProgram(std::span<const std::byte> bytes) noexcept;
} // namespace OpenEra::Graphics
