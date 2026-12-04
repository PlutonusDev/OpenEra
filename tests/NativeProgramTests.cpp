// The native GPU code console shaders carry: found through XDAT, inflated from XBCH, cut from its FSSM block.
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <map>
#include <span>
#include <string>
#include <system_error>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "Graphics/DxilContainer.h"
#include "Graphics/NativeProgram.h"
#include "Graphics/ShaderCache.h"
#include "Graphics/ShaderCompiler.h"
#include "Graphics/ShaderTranslator.h"

using namespace OpenEra::Graphics;

namespace
{
template <typename T>
void Append(std::vector<std::byte>& bytes, const T& value)
{
    const auto raw = std::as_bytes(std::span(&value, 1));
    bytes.insert(bytes.end(), raw.begin(), raw.end());
}

// A zlib stream of one stored (uncompressed) DEFLATE block.
std::vector<std::byte> StoredZlib(std::span<const std::byte> data)
{
    std::vector<std::byte> stream{std::byte{0x78}, std::byte{0x01}, std::byte{0x01}};
    const auto length = static_cast<uint16_t>(data.size());
    Append(stream, length);
    Append(stream, static_cast<uint16_t>(~length));
    stream.insert(stream.end(), data.begin(), data.end());
    uint32_t low = 1;
    uint32_t high = 0;
    for (const std::byte value : data)
    {
        low = (low + std::to_integer<uint32_t>(value)) % 65521;
        high = (high + low) % 65521;
    }
    const uint32_t adler = (high << 16) | low;
    for (int shift = 24; shift >= 0; shift -= 8)
    {
        stream.push_back(static_cast<std::byte>(adler >> shift));
    }
    return stream;
}

constexpr uint32_t kComputeProgram = 0x0005'0066;
constexpr std::array<uint32_t, 3> kCode{0xBF80'0000, 0xBE80'0301, 0xBF81'0000}; // s_nop, s_mov_b32, s_endpgm

constexpr std::array<uint32_t, 3> kThreadGroup{64, 1, 1};

// A container whose DXIL part indexes, with XDAT, an XBCH entry holding `code` in an FSSM block, which gives
// `threadGroup` as the compute shader's size.
std::vector<std::byte> NativeShader(std::span<const uint32_t> code, uint32_t blockMagic = FourCc('F', 'S', 'S', 'M'),
                                    std::array<uint32_t, 3> threadGroup = kThreadGroup)
{
    constexpr size_t kCodeAt = 0x150;
    std::vector<std::byte> block(kCodeAt);
    std::memcpy(block.data(), &blockMagic, sizeof(blockMagic));
    std::memcpy(std::span(block).subspan(0x13C).data(), threadGroup.data(), sizeof(threadGroup));
    const std::array<uint64_t, 2> range{kCodeAt - 0x10, code.size_bytes()};
    std::memcpy(std::span(block).subspan(0xC0).data(), range.data(), sizeof(range));
    const auto codeBytes = std::as_bytes(code);
    block.insert(block.end(), codeBytes.begin(), codeBytes.end());
    const auto stream = StoredZlib(block);

    std::vector<std::byte> part;
    const size_t entryAt = sizeof(ProgramHeader) + sizeof(NativeIndexHeader) + sizeof(NativeIndexEntry);
    Append(part, ProgramHeader{.ProgramVersion = kComputeProgram,
                               .SizeInWords = 0,
                               .DxilMagic = kDxilPart,
                               .DxilVersion = 0,
                               .BitcodeOffset = 0,
                               .BitcodeSize = 0});
    Append(part, NativeIndexHeader{.Magic = FourCc('X', 'D', 'A', 'T'), .Version = 3, .TableBytes = 12});
    Append(part, NativeIndexEntry{.Kind = kCompressedProgramKind,
                                  .Offset = static_cast<uint32_t>(entryAt),
                                  .Size = static_cast<uint32_t>(sizeof(CompressedProgramHeader) + stream.size())});
    Append(part, CompressedProgramHeader{.Magic = FourCc('X', 'B', 'C', 'H'),
                                         .Version = 3,
                                         .CompressedBytes = static_cast<uint32_t>(stream.size()),
                                         .Reserved0 = 0,
                                         .UncompressedBytes = static_cast<uint32_t>(block.size()),
                                         .Reserved1 = 0});
    part.insert(part.end(), stream.begin(), stream.end());
    part.resize((part.size() + 3) / 4 * 4);
    const std::array parts{ContainerPart{.FourCc = kDxilPart, .Data = part}};
    return WriteContainer(parts);
}
} // namespace

TEST_CASE("Native GPU code is read out of a console shader", "[graphics][shaders]")
{
    const auto container = NativeShader(kCode);
    CHECK(IsNativeShader(container));
    const auto program = ReadNativeProgram(container);
    REQUIRE(program);
    CHECK(program->ProgramVersion == kComputeProgram);
    CHECK(program->Code == std::vector<uint32_t>(kCode.begin(), kCode.end()));
    CHECK(program->ThreadGroup == kThreadGroup);

    // A block that isn't FSSM, a damaged stream, and a desktop container give nothing.
    CHECK_FALSE(ReadNativeProgram(NativeShader(kCode, FourCc('X', 'X', 'X', 'X'))));
    auto damaged = container;
    damaged.at(damaged.size() - 8) ^= std::byte{0xFF};
    CHECK_FALSE(ReadNativeProgram(damaged));
    CHECK_FALSE(ReadNativeProgram({}));
}

TEST_CASE("Native code is recompiled to DXIL", "[graphics][shaders]")
{
    const auto translation = TranslateNativeShader(NativeShader(kCode));
    if (!ShaderCompilerAvailable())
    {
        CHECK(translation.Reason.find("isn't installed") != std::string::npos);
        SKIP("dxcompiler.dll isn't beside the tests");
    }
    INFO(translation.Reason << ": " << translation.Detail);
    REQUIRE_FALSE(translation.Dxil.empty());
    CHECK(translation.Unsupported.empty());
    const auto parts = ReadContainer(translation.Dxil);
    REQUIRE(parts);
    CHECK(std::ranges::any_of(*parts, [](const ContainerPart& part) { return part.FourCc == kDxilPart; }));
}

TEST_CASE("Native code that came without a container is kept and recompiled like a container's", "[graphics][shaders]")
{
    const NativeProgram program{.ProgramVersion = kComputeShaderKind << 16,
                                .Code = std::vector<uint32_t>(kCode.begin(), kCode.end()),
                                .ThreadGroup = kThreadGroup,
                                .ComputeResources = 0x80,
                                .UserData = {}};
    const auto bare = WriteBareProgram(program);
    CHECK(IsBareProgram(bare));
    CHECK(IsNativeShader(bare));
    const auto read = ReadNativeProgram(bare);
    REQUIRE(read);
    CHECK(read->ProgramVersion == program.ProgramVersion);
    CHECK(read->Code == program.Code);
    CHECK(read->ThreadGroup == kThreadGroup);
    CHECK(read->ComputeResources == 0x80);

    // Cut short, its code no longer matches the size it gives.
    CHECK_FALSE(ReadNativeProgram(std::span(bare).first(bare.size() - 4)));
    CHECK_FALSE(IsBareProgram(NativeShader(kCode)));

    const auto translation = TranslateNativeShader(bare);
    if (!ShaderCompilerAvailable())
    {
        SKIP("dxcompiler.dll isn't beside the tests");
    }
    INFO(translation.Reason << ": " << translation.Detail);
    CHECK_FALSE(translation.Dxil.empty());
}

TEST_CASE("Untranslated native code is decoded and its opcodes counted", "[graphics][shaders]")
{
    // A compute shader whose thread group size isn't given, and code that doesn't decode.
    const auto sizeless = NativeShader(kCode, FourCc('F', 'S', 'S', 'M'), {});
    CHECK(TranslateNativeShader(sizeless).Reason.find("thread group size") != std::string::npos);
    const std::array<uint32_t, 1> unended{0xBF80'0000};
    CHECK(TranslateNativeShader(NativeShader(unended)).Reason.find("doesn't decode") != std::string::npos);

    const auto folder = std::filesystem::temp_directory_path() / "OpenEraTests" / "NativeOpcodes";
    std::filesystem::remove_all(folder);
    const ShaderCache cache(folder);
    for (const auto& container : {sizeless, NativeShader(unended)})
    {
        const auto hash = HashShader(container);
        REQUIRE(hash);
        REQUIRE(cache.Remember(*hash, container));
    }
    const auto result = BakeShaders(cache, 1);
    CHECK(result.Untranslated == 2);
    CHECK(result.NativeDecoded == 1);
    CHECK(result.NativeInstructions == 3);
    CHECK(result.NativeOpcodes ==
          std::map<std::string, size_t>{{"SOP1 s_mov_b32", 1}, {"SOPP s_endpgm", 1}, {"SOPP s_nop", 1}});
    std::error_code error;
    std::filesystem::remove_all(folder, error);
}
