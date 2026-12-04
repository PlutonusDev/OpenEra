#include "NativeProgram.h"

#include <algorithm>
#include <cstring>

#include "Core/Inflate.h"
#include "Graphics/DxilContainer.h"

namespace OpenEra::Graphics
{
namespace
{
template <typename T>
std::optional<T> ReadAt(std::span<const std::byte> bytes, size_t offset) noexcept
{
    if (offset > bytes.size() || bytes.size() - offset < sizeof(T))
    {
        return std::nullopt;
    }
    T value{};
    std::memcpy(&value, bytes.subspan(offset).data(), sizeof(T));
    return value;
}

constexpr uint32_t kIndexMagic = FourCc('X', 'D', 'A', 'T');
constexpr uint32_t kCompressedMagic = FourCc('X', 'B', 'C', 'H');
constexpr uint32_t kBlockMagic = FourCc('F', 'S', 'S', 'M');
// Where an FSSM block gives its code's offset and size (64-bit each), which count from kCodeBase.
constexpr size_t kCodeRangeOffset = 0xC0;
constexpr size_t kCodeBase = 0x10;
constexpr uint32_t kLargestBlock = 64U << 20;
// Where an FSSM block gives a compute shader's thread group size.
constexpr size_t kThreadGroupOffset = 0x13C;
constexpr size_t kComputeResourcesOffset = 0x138;
// Where it gives its user data table's offset (64-bit, from kCodeBase) and entry count.
constexpr size_t kUserDataOffset = 0xE8;
constexpr size_t kUserDataCount = 0xF8;
constexpr uint32_t kLargestUserData = 4096;

// WriteBareProgram's header: "OENP", the layout's version, then the program's fields and its code's size.
#pragma pack(push, 1)
struct BareProgramHeader
{
    uint32_t Magic;
    uint32_t Version;
    uint32_t ProgramVersion;
    std::array<uint32_t, 3> ThreadGroup;
    uint32_t ComputeResources;
    uint32_t CodeBytes;
};
static_assert(sizeof(BareProgramHeader) == 32);
#pragma pack(pop)
constexpr uint32_t kBareMagic = FourCc('O', 'E', 'N', 'P');
constexpr uint32_t kBareVersion = 1;

std::optional<NativeProgram> ReadBareProgram(std::span<const std::byte> bytes)
{
    const auto header = ReadAt<BareProgramHeader>(bytes, 0);
    if (!header || header->Magic != kBareMagic || header->Version != kBareVersion ||
        header->CodeBytes % sizeof(uint32_t) != 0 || header->CodeBytes != bytes.size() - sizeof(BareProgramHeader))
    {
        return std::nullopt;
    }
    NativeProgram native{.ProgramVersion = header->ProgramVersion,
                         .Code = std::vector<uint32_t>(header->CodeBytes / sizeof(uint32_t)),
                         .ThreadGroup = header->ThreadGroup,
                         .ComputeResources = header->ComputeResources,
                         .UserData = {}};
    std::memcpy(native.Code.data(), bytes.subspan(sizeof(BareProgramHeader)).data(), header->CodeBytes);
    return native;
}

std::optional<std::span<const std::byte>> CompressedProgram(std::span<const std::byte> dxilPart) noexcept
{
    const auto index = ReadAt<NativeIndexHeader>(dxilPart, sizeof(ProgramHeader));
    if (!index || index->Magic != kIndexMagic)
    {
        return std::nullopt;
    }
    constexpr size_t kTable = sizeof(ProgramHeader) + sizeof(NativeIndexHeader);
    for (size_t entry = 0; entry < index->TableBytes / sizeof(NativeIndexEntry); ++entry)
    {
        const auto found = ReadAt<NativeIndexEntry>(dxilPart, kTable + (entry * sizeof(NativeIndexEntry)));
        if (!found)
        {
            return std::nullopt;
        }
        if (found->Kind == kCompressedProgramKind && found->Offset <= dxilPart.size() &&
            found->Size <= dxilPart.size() - found->Offset)
        {
            return dxilPart.subspan(found->Offset, found->Size);
        }
    }
    return std::nullopt;
}
} // namespace

bool IsBareProgram(std::span<const std::byte> bytes) noexcept
{
    const auto magic = ReadAt<uint32_t>(bytes, 0);
    return magic && *magic == kBareMagic;
}

[[gsl::suppress("type.1")]] std::vector<std::byte> WriteBareProgram(const NativeProgram& program)
{
    const BareProgramHeader header{.Magic = kBareMagic,
                                   .Version = kBareVersion,
                                   .ProgramVersion = program.ProgramVersion,
                                   .ThreadGroup = program.ThreadGroup,
                                   .ComputeResources = program.ComputeResources,
                                   .CodeBytes = static_cast<uint32_t>(program.Code.size() * sizeof(uint32_t))};
    std::vector<std::byte> bytes(sizeof(header) + header.CodeBytes);
    std::memcpy(bytes.data(), &header, sizeof(header));
    std::memcpy(std::span(bytes).subspan(sizeof(header)).data(), program.Code.data(), header.CodeBytes);
    return bytes;
}

std::optional<NativeProgram> ReadNativeProgram(std::span<const std::byte> container)
{
    if (IsBareProgram(container))
    {
        return ReadBareProgram(container);
    }
    const auto parts = ReadContainer(container);
    if (!parts)
    {
        return std::nullopt;
    }
    const auto dxil = std::ranges::find(*parts, kDxilPart, &ContainerPart::FourCc);
    const auto program = dxil == parts->end() ? std::nullopt : ReadAt<ProgramHeader>(dxil->Data, 0);
    const auto compressed = program ? CompressedProgram(dxil->Data) : std::nullopt;
    const auto header = compressed ? ReadAt<CompressedProgramHeader>(*compressed, 0) : std::nullopt;
    if (!header || header->Magic != kCompressedMagic || header->UncompressedBytes > kLargestBlock ||
        header->UncompressedBytes < kCodeRangeOffset + (2 * sizeof(uint64_t)))
    {
        return std::nullopt;
    }
    std::vector<std::byte> block(header->UncompressedBytes);
    const auto inflated = Core::InflateZlib(compressed->subspan(sizeof(CompressedProgramHeader)), block);
    if (!inflated || *inflated != block.size() || ReadAt<uint32_t>(block, 0) != kBlockMagic)
    {
        return std::nullopt;
    }
    const auto offset = ReadAt<uint64_t>(block, kCodeRangeOffset);
    const auto size = ReadAt<uint64_t>(block, kCodeRangeOffset + sizeof(uint64_t));
    const size_t available = block.size() - kCodeBase;
    if (!offset || !size || *offset > available || *size > available - *offset || *size % sizeof(uint32_t) != 0)
    {
        return std::nullopt;
    }
    NativeProgram native{.ProgramVersion = program->ProgramVersion,
                         .Code = std::vector<uint32_t>(static_cast<size_t>(*size) / sizeof(uint32_t)),
                         .ThreadGroup = {},
                         .ComputeResources = 0,
                         .UserData = {}};
    const auto code =
        std::span<const std::byte>(block).subspan(kCodeBase + static_cast<size_t>(*offset), static_cast<size_t>(*size));
    std::memcpy(native.Code.data(), code.data(), code.size());
    if (const auto group = ReadAt<std::array<uint32_t, 3>>(block, kThreadGroupOffset))
    {
        native.ThreadGroup = *group;
    }
    native.ComputeResources = ReadAt<uint32_t>(block, kComputeResourcesOffset).value_or(0);
    const auto table = ReadAt<uint64_t>(block, kUserDataOffset);
    const auto entries = ReadAt<uint32_t>(block, kUserDataCount);
    if (table && entries && *entries <= kLargestUserData && *table <= available)
    {
        for (uint32_t entry = 0; entry < *entries; ++entry)
        {
            const auto read = ReadAt<UserDataEntry>(block, kCodeBase + static_cast<size_t>(*table) +
                                                               (static_cast<size_t>(entry) * sizeof(UserDataEntry)));
            if (!read)
            {
                native.UserData.clear();
                break;
            }
            native.UserData.push_back(*read);
        }
    }
    return native;
}
} // namespace OpenEra::Graphics
