#include "ShaderTranslator.h"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <optional>
#include <string>
#include <string_view>

#include "Graphics/Bitcode.h"
#include "Graphics/DxilContainer.h"
#include "Graphics/NativeProgram.h"
#include "Graphics/Rdna2.h"

namespace OpenEra::Graphics
{
namespace
{
std::optional<uint32_t> ReadWord(std::span<const std::byte> bytes, size_t offset) noexcept
{
    if (offset > bytes.size() || bytes.size() - offset < sizeof(uint32_t))
    {
        return std::nullopt;
    }
    uint32_t value = 0;
    std::memcpy(&value, bytes.subspan(offset).data(), sizeof(value));
    return value;
}

// The only functions a module handed to a desktop driver may declare: DXIL operations. Console intrinsics
// ("xbox.*") and bare LLVM intrinsics are left to the translator (#55).
constexpr std::string_view kDxilOperation = "dx.op.";

bool DesktopDeclarations(std::span<const std::string> declared) noexcept
{
    return std::ranges::all_of(declared, [](const std::string& name) { return name.starts_with(kDxilOperation); });
}

// A desktop container from the DXIL a native shader carries beside its native code: the program header and
// bitcode alone in its DXIL part, every other part as it was, and a new digest.
[[gsl::suppress("type.1")]] ShaderTranslation FromCarriedDxil(std::span<const std::byte> container)
{
    auto parts = ReadContainer(container);
    if (!parts)
    {
        return {.Dxil = {}, .Reason = "the container can't be read"};
    }
    const auto dxil = std::ranges::find(*parts, kDxilPart, &ContainerPart::FourCc);
    const auto bitcode = dxil == parts->end() ? std::nullopt : ProgramBitcode(dxil->Data);
    if (!bitcode)
    {
        const auto native = ReadNativeProgram(container);
        if (!native || !DecodeRdna2Program(native->Code))
        {
            return {.Dxil = {}, .Reason = "console GPU code with no DXIL beside it doesn't decode (#55)"};
        }
        return {.Dxil = {}, .Reason = "console GPU code with no DXIL beside it isn't translated yet (#55)"};
    }
    const auto declared = DeclaredFunctions(*bitcode);
    if (!declared)
    {
        return {.Dxil = {}, .Reason = "the DXIL beside its console GPU code can't be read"};
    }
    if (!DesktopDeclarations(*declared))
    {
        return {.Dxil = {}, .Reason = "the DXIL beside its console GPU code uses console intrinsics (#55)"};
    }
    ProgramHeader header{};
    std::memcpy(&header, dxil->Data.data(), sizeof(header));
    const size_t padded = (bitcode->size() + 3) / 4 * 4;
    header.BitcodeOffset = sizeof(ProgramHeader) - kBitcodeOffsetBase;
    header.BitcodeSize = static_cast<uint32_t>(bitcode->size());
    header.SizeInWords = static_cast<uint32_t>((sizeof(ProgramHeader) + padded) / 4);
    std::vector<std::byte> program(sizeof(ProgramHeader) + padded);
    std::memcpy(program.data(), &header, sizeof(header));
    std::ranges::copy(*bitcode, program.begin() + sizeof(ProgramHeader));
    dxil->Data = program;
    return {.Dxil = WriteContainer(*parts), .Reason = {}};
}
} // namespace

bool IsNativeShader(std::span<const std::byte> container) noexcept
{
    constexpr size_t kHeaderBytes = 0x20;
    constexpr size_t kPartCountOffset = 0x1C;
    constexpr size_t kPartHeaderBytes = 8;
    constexpr size_t kProgramHeaderBytes = 24;
    // "DXBC", "DXIL" and "XDAT" as little-endian words.
    constexpr uint32_t kDxbc = 0x4342'5844;
    constexpr uint32_t kDxil = 0x4C49'5844;
    constexpr uint32_t kXdat = 0x5441'4458;
    const auto parts = ReadWord(container, kPartCountOffset);
    if (container.size() < kHeaderBytes || ReadWord(container, 0) != kDxbc || !parts)
    {
        return false;
    }
    for (size_t part = 0; part < *parts; ++part)
    {
        const auto offset = ReadWord(container, kHeaderBytes + (part * sizeof(uint32_t)));
        if (!offset)
        {
            return false;
        }
        if (ReadWord(container, *offset) == kDxil)
        {
            return ReadWord(container, static_cast<size_t>(*offset) + kPartHeaderBytes + kProgramHeaderBytes) == kXdat;
        }
    }
    return false;
}

ShaderTranslation TranslateNativeShader(std::span<const std::byte> container)
{
    if (!IsNativeShader(container))
    {
        return {.Dxil = {}, .Reason = "not a native console shader"};
    }
    return FromCarriedDxil(container);
}
} // namespace OpenEra::Graphics
