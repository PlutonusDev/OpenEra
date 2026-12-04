#include "ShaderTranslator.h"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <format>
#include <optional>
#include <string>
#include <string_view>

#include "Graphics/Bitcode.h"
#include "Graphics/DxilContainer.h"
#include "Graphics/NativeProgram.h"
#include "Graphics/Rdna2.h"
#include "Graphics/Rdna2Translator.h"
#include "Graphics/ShaderCompiler.h"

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
// ("xbox.*") and bare LLVM intrinsics aren't: shaders using them are recompiled from their native code.
constexpr std::string_view kDxilOperation = "dx.op.";

bool DesktopDeclarations(std::span<const std::string> declared) noexcept
{
    return std::ranges::all_of(declared, [](const std::string& name) { return name.starts_with(kDxilOperation); });
}

// The compiler's first error, without its place in the translation, so failures group by kind.
std::string FirstError(std::string_view errors)
{
    std::string_view line = errors.substr(0, errors.find('\n'));
    if (const auto at = line.find("error: "); at != std::string_view::npos)
    {
        line.remove_prefix(at + 7);
    }
    return std::string(line);
}

ShaderTranslation Failure(std::string reason) noexcept
{
    return {.Dxil = {}, .Reason = std::move(reason), .Detail = {}, .Unsupported = {}};
}

// Native code recompiled: RDNA2 to HLSL, then DXIL.
ShaderTranslation FromNativeCode(std::span<const std::byte> container)
{
    const auto native = ReadNativeProgram(container);
    if (!native || !DecodeRdna2Program(native->Code))
    {
        return Failure("console GPU code with no DXIL beside it doesn't decode");
    }
    Rdna2TranslateOptions options;
    switch (native->ProgramVersion >> 16)
    {
    case kPixelShaderKind:
        options.Stage = ShaderStage::Pixel;
        break;
    case kVertexShaderKind:
        options.Stage = ShaderStage::Vertex;
        break;
    case kComputeShaderKind:
        options.Stage = ShaderStage::Compute;
        options.ThreadGroup = native->ThreadGroup;
        // COMPUTE_PGM_RSRC2: the user SGPR count in bits 1-5, the group ID components enabled in bits 7-9.
        options.UserSgprs = (native->ComputeResources >> 1) & 0x1F;
        options.GroupIds = (native->ComputeResources >> 7) & 7;
        if (std::ranges::any_of(options.ThreadGroup, [](uint32_t size) noexcept { return size == 0; }))
        {
            return Failure("the compute shader's thread group size can't be read");
        }
        break;
    default:
        return Failure(
            std::format("console GPU code of shader kind {} isn't translated (#220)", native->ProgramVersion >> 16));
    }
    auto hlsl = TranslateRdna2(native->Code, options);
    if (!hlsl)
    {
        return Failure("console GPU code with no DXIL beside it doesn't decode");
    }
    auto compiled = CompileHlsl(hlsl->Source, hlsl->Profile);
    if (compiled.Dxil.empty())
    {
        return {.Dxil = {},
                .Reason = ShaderCompilerAvailable() ? "its translation doesn't compile"
                                                    : "the DirectX Shader Compiler isn't installed beside OpenEra",
                .Detail = FirstError(compiled.Errors),
                .Unsupported = std::move(hlsl->Unsupported)};
    }
    // Written again with its digest, so it loads whether or not dxil.dll signed it.
    const auto parts = ReadContainer(compiled.Dxil);
    if (!parts)
    {
        return Failure("its translation doesn't compile");
    }
    return {.Dxil = WriteContainer(*parts), .Reason = {}, .Detail = {}, .Unsupported = std::move(hlsl->Unsupported)};
}

// A desktop container from the DXIL a native shader carries beside its native code: the program header and
// bitcode alone in its DXIL part, every other part as it was, and a new digest.
[[gsl::suppress("type.1")]] ShaderTranslation FromCarriedDxil(std::span<const std::byte> container)
{
    auto parts = ReadContainer(container);
    if (!parts)
    {
        return Failure("the container can't be read");
    }
    const auto dxil = std::ranges::find(*parts, kDxilPart, &ContainerPart::FourCc);
    const auto bitcode = dxil == parts->end() ? std::nullopt : ProgramBitcode(dxil->Data);
    if (!bitcode)
    {
        return FromNativeCode(container);
    }
    const auto declared = DeclaredFunctions(*bitcode);
    if (!declared)
    {
        return Failure("the DXIL beside its console GPU code can't be read");
    }
    if (!DesktopDeclarations(*declared))
    {
        // Desktop drivers refuse it; the native code beside it is recompiled instead, if it carries any.
        if (!ReadNativeProgram(container))
        {
            return Failure("the DXIL beside its console GPU code uses console intrinsics, and there's no native code");
        }
        return FromNativeCode(container);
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
    return {.Dxil = WriteContainer(*parts), .Reason = {}, .Detail = {}, .Unsupported = {}};
}
} // namespace

bool IsNativeShader(std::span<const std::byte> container) noexcept
{
    if (IsBareProgram(container))
    {
        return true;
    }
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
        return Failure("not a native console shader");
    }
    return IsBareProgram(container) ? FromNativeCode(container) : FromCarriedDxil(container);
}
} // namespace OpenEra::Graphics
