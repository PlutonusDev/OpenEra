// Shader containers, their digest, the functions a DXIL module declares, and console shaders that carry DXIL.
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "Graphics/Bitcode.h"
#include "Graphics/DxilContainer.h"
#include "Graphics/ShaderCompiler.h"
#include "Graphics/ShaderTranslator.h"

using namespace OpenEra::Graphics;

namespace
{
std::string Hex(std::span<const uint8_t> bytes)
{
    constexpr std::string_view kDigits = "0123456789abcdef";
    std::string text;
    for (const uint8_t byte : bytes)
    {
        text += kDigits.at(byte >> 4);
        text += kDigits.at(byte & 0xF);
    }
    return text;
}

std::vector<std::byte> Pattern(size_t size)
{
    std::vector<std::byte> bytes(size);
    for (size_t index = 0; index < size; ++index)
    {
        bytes.at(index) = static_cast<std::byte>(((index * 7) + 1) & 0xFF);
    }
    return bytes;
}

template <typename T>
void Append(std::vector<std::byte>& bytes, const T& value)
{
    const auto raw = std::as_bytes(std::span(&value, 1));
    bytes.insert(bytes.end(), raw.begin(), raw.end());
}

// Writes an LLVM bitstream, LSB first.
class BitWriter
{
public:
    void Fixed(uint64_t value, unsigned width)
    {
        for (unsigned bit = 0; bit < width; ++bit, ++m_bit)
        {
            if (m_bit % 8 == 0)
            {
                m_bytes.push_back(std::byte{0});
            }
            if (((value >> bit) & 1U) != 0)
            {
                m_bytes.back() |= std::byte{static_cast<uint8_t>(1U << (m_bit % 8))};
            }
        }
    }

    void Vbr(uint64_t value, unsigned width)
    {
        const uint64_t more = uint64_t{1} << (width - 1);
        while (value >= more)
        {
            Fixed((value & (more - 1)) | more, width);
            value >>= width - 1;
        }
        Fixed(value, width);
    }

    void Align32()
    {
        while (m_bit % 32 != 0)
        {
            Fixed(0, 1);
        }
    }

    // Enters a block; End closes the innermost one and fills in its length.
    void Enter(uint64_t blockId, unsigned outerWidth, unsigned innerWidth)
    {
        Fixed(1, outerWidth);
        Vbr(blockId, 8);
        Vbr(innerWidth, 4);
        Align32();
        m_lengths.push_back(m_bytes.size());
        Fixed(0, 32);
    }

    void End(unsigned width)
    {
        Fixed(0, width);
        Align32();
        const size_t at = m_lengths.back();
        m_lengths.pop_back();
        const auto words = static_cast<uint32_t>((m_bytes.size() - at - 4) / 4);
        std::memcpy(m_bytes.data() + at, &words, sizeof(words));
    }

    void Unabbreviated(unsigned width, uint64_t code, std::span<const uint64_t> operands)
    {
        Fixed(3, width);
        Vbr(code, 6);
        Vbr(operands.size(), 6);
        for (const uint64_t operand : operands)
        {
            Vbr(operand, 6);
        }
    }

    [[nodiscard]] const std::vector<std::byte>& Bytes() const noexcept { return m_bytes; }

private:
    std::vector<std::byte> m_bytes;
    std::vector<size_t> m_lengths;
    size_t m_bit = 0;
};

std::vector<uint64_t> Chars(std::string_view text)
{
    return {text.begin(), text.end()};
}

uint64_t Char6Index(char c)
{
    constexpr std::string_view kChars = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._";
    return kChars.find(c);
}

// A module with a global, a declared function named `first` (unabbreviated symbol entry), a defined "main",
// and a declared function named `second` (char6 entry through an abbreviation from BLOCKINFO). With
// `nameAll` false the second declaration has no name.
std::vector<std::byte> Module(std::string_view first, std::string_view second, bool nameAll = true)
{
    constexpr unsigned kModuleWidth = 3;
    constexpr unsigned kInfoWidth = 2;
    constexpr unsigned kSymbolWidth = 4;
    BitWriter writer;
    constexpr std::array<uint8_t, 4> kMagic{'B', 'C', 0xC0, 0xDE};
    for (const uint8_t byte : kMagic)
    {
        writer.Fixed(byte, 8);
    }
    writer.Enter(8, 2, kModuleWidth);

    writer.Enter(0, kModuleWidth, kInfoWidth);
    const std::array<uint64_t, 1> symtab{14};
    writer.Unabbreviated(kInfoWidth, 1, symtab); // SETBID
    writer.Fixed(2, kInfoWidth);                 // DEFINE_ABBREV: [1, vbr8, array of char6]
    writer.Vbr(4, 5);
    writer.Fixed(1, 1);
    writer.Vbr(1, 8);
    writer.Fixed(0, 1);
    writer.Fixed(2, 3);
    writer.Vbr(8, 5);
    writer.Fixed(0, 1);
    writer.Fixed(3, 3);
    writer.Fixed(0, 1);
    writer.Fixed(4, 3);
    writer.End(kInfoWidth);

    const std::array<uint64_t, 3> global{1, 0, 0};
    writer.Unabbreviated(kModuleWidth, 7, global); // value 0
    const std::array<uint64_t, 4> declared{2, 0, 1, 0};
    const std::array<uint64_t, 4> defined{2, 0, 0, 0};
    writer.Unabbreviated(kModuleWidth, 8, declared); // value 1
    writer.Unabbreviated(kModuleWidth, 8, defined);  // value 2
    writer.Unabbreviated(kModuleWidth, 8, declared); // value 3

    // A function body, skipped by its length.
    writer.Enter(12, kModuleWidth, 4);
    const std::array<uint64_t, 1> blocks{1};
    writer.Unabbreviated(4, 1, blocks);
    writer.End(4);

    writer.Enter(14, kModuleWidth, kSymbolWidth);
    auto entry = Chars(first);
    entry.insert(entry.begin(), 1);
    writer.Unabbreviated(kSymbolWidth, 1, entry);
    auto main = Chars("main");
    main.insert(main.begin(), 2);
    writer.Unabbreviated(kSymbolWidth, 1, main);
    if (nameAll)
    {
        writer.Fixed(4, kSymbolWidth); // the BLOCKINFO abbreviation
        writer.Vbr(3, 8);
        writer.Vbr(second.size(), 6);
        for (const char c : second)
        {
            writer.Fixed(Char6Index(c), 6);
        }
    }
    writer.End(kSymbolWidth);

    writer.End(kModuleWidth);
    return writer.Bytes();
}

// A console shader container: a DXIL part whose program header is followed by XDAT and native code, then
// `bitcode`, where the header's BitcodeOffset points; and an unrelated part kept as it is.
std::vector<std::byte> ConsoleShader(std::span<const std::byte> bitcode)
{
    constexpr std::array<std::byte, 12> kNative{std::byte{'X'}, std::byte{'D'}, std::byte{'A'}, std::byte{'T'},
                                                std::byte{1},   std::byte{2},   std::byte{3},   std::byte{4},
                                                std::byte{5},   std::byte{6},   std::byte{7},   std::byte{8}};
    const ProgramHeader header{.ProgramVersion = 0x0006'0065,
                               .SizeInWords = 0,
                               .DxilMagic = kDxilPart,
                               .DxilVersion = 0x0106,
                               .BitcodeOffset =
                                   static_cast<uint32_t>(sizeof(ProgramHeader) + kNative.size() - kBitcodeOffsetBase),
                               .BitcodeSize = static_cast<uint32_t>(bitcode.size())};
    std::vector<std::byte> program;
    Append(program, header);
    program.insert(program.end(), kNative.begin(), kNative.end());
    program.insert(program.end(), bitcode.begin(), bitcode.end());
    const auto other = Pattern(8);
    const std::array<ContainerPart, 2> parts{ContainerPart{.FourCc = FourCc('S', 'F', 'I', '0'), .Data = other},
                                             ContainerPart{.FourCc = kDxilPart, .Data = program}};
    return WriteContainer(parts);
}
} // namespace

TEST_CASE("Container digests match the shader compiler's", "[graphics][shaders]")
{
    // Every length that lays the final block out differently: empty, short, the last that shares a block
    // with the lengths, the first that doesn't, whole blocks and more.
    const std::array<std::pair<size_t, std::string_view>, 9> expected{{
        {0, "140d60f6b775e2ba4e4abed401b2e9a1"},
        {3, "747b039de0c1b3897dd12db165ff8bd5"},
        {55, "bb92ef5a0eb00c3c1b8717a32509c363"},
        {56, "131a7d1e12491e5c04b302fa7f876a5e"},
        {63, "4b0fe5c55e51803e823a8d2dd78a3b7f"},
        {64, "95eddafd81063d1d83f9c0f71230816e"},
        {119, "1f4437e338d31c2ae3ad317dfd270569"},
        {120, "433475c18392f1c774cffdbfd8bff99b"},
        {200, "28871789e75e34eb739e2e09fabf9cc4"},
    }};
    for (const auto& [size, digest] : expected)
    {
        INFO(size);
        CHECK(Hex(ContainerDigest(Pattern(size))) == digest);
    }
}

TEST_CASE("Containers are read back as they were written", "[graphics][shaders]")
{
    const auto first = Pattern(5);
    const auto second = Pattern(12);
    const std::array<ContainerPart, 2> parts{ContainerPart{.FourCc = FourCc('A', 'B', 'C', 'D'), .Data = first},
                                             ContainerPart{.FourCc = kDxilPart, .Data = second}};
    const auto container = WriteContainer(parts);
    ContainerHeader header{};
    std::memcpy(&header, container.data(), sizeof(header));
    CHECK(header.ContainerSize == container.size());
    CHECK(header.PartCount == 2);
    CHECK(header.Digest == ContainerDigest(std::span(container).subspan(20)));

    const auto read = ReadContainer(container);
    REQUIRE(read);
    REQUIRE(read->size() == 2);
    CHECK(read->at(0).FourCc == FourCc('A', 'B', 'C', 'D'));
    CHECK(std::ranges::equal(read->at(0).Data, first));
    CHECK(std::ranges::equal(read->at(1).Data, second));

    CHECK_FALSE(ReadContainer({}));
    CHECK_FALSE(ReadContainer(std::span(container).first(container.size() - 1)));
    auto broken = container;
    broken.at(sizeof(ContainerHeader)) = std::byte{0xFF}; // The first part's offset, past the end.
    CHECK_FALSE(ReadContainer(broken));
}

TEST_CASE("A DXIL module's declared functions are read from its symbol table", "[graphics][shaders]")
{
    const auto module = Module("dx.op.sample.f32", "xbox.wave.f32");
    const auto declared = DeclaredFunctions(module);
    REQUIRE(declared);
    CHECK(*declared == std::vector<std::string>{"dx.op.sample.f32", "xbox.wave.f32"});

    // A declaration without a name, a bad magic and a cut-short module can't be judged.
    CHECK_FALSE(DeclaredFunctions(Module("dx.op.sample.f32", "", false)));
    auto bad = module;
    bad.at(0) = std::byte{'X'};
    CHECK_FALSE(DeclaredFunctions(bad));
    CHECK_FALSE(DeclaredFunctions(std::span(module).first(module.size() / 2)));
    CHECK_FALSE(DeclaredFunctions({}));
}

TEST_CASE("Console shaders that carry plain DXIL become desktop containers", "[graphics][shaders]")
{
    const auto bitcode = Module("dx.op.sample.f32", "dx.op.storeOutput.f32");
    const auto console = ConsoleShader(bitcode);
    REQUIRE(IsNativeShader(console));

    const auto translation = TranslateNativeShader(console);
    INFO(translation.Reason);
    REQUIRE_FALSE(translation.Dxil.empty());
    CHECK_FALSE(IsNativeShader(translation.Dxil));
    const auto parts = ReadContainer(translation.Dxil);
    REQUIRE(parts);
    REQUIRE(parts->size() == 2);
    CHECK(parts->at(0).FourCc == FourCc('S', 'F', 'I', '0'));
    CHECK(std::ranges::equal(parts->at(0).Data, Pattern(8)));

    // The program header points straight at the bitcode, padded to whole words.
    ProgramHeader header{};
    std::memcpy(&header, parts->at(1).Data.data(), sizeof(header));
    CHECK(header.ProgramVersion == 0x0006'0065);
    CHECK(header.DxilVersion == 0x0106);
    CHECK(header.BitcodeOffset == sizeof(ProgramHeader) - kBitcodeOffsetBase);
    CHECK(size_t{header.SizeInWords} * 4 == parts->at(1).Data.size());
    const auto carried = ProgramBitcode(parts->at(1).Data);
    REQUIRE(carried);
    CHECK(std::ranges::equal(*carried, bitcode));
}

TEST_CASE("Console shaders whose DXIL uses console intrinsics stay untranslated", "[graphics][shaders]")
{
    const auto translation = TranslateNativeShader(ConsoleShader(Module("dx.op.sample.f32", "xbox.wave.f32")));
    CHECK(translation.Dxil.empty());
    CHECK(translation.Reason.find("console intrinsics") != std::string::npos);

    const auto unnamed = TranslateNativeShader(ConsoleShader(Module("dx.op.sample.f32", "", false)));
    CHECK(unnamed.Dxil.empty());
    CHECK(unnamed.Reason.find("can't be read") != std::string::npos);
}

TEST_CASE("A compiled shader's bindings show the register spaces it uses", "[graphics][shaders]")
{
    if (!ShaderCompilerAvailable())
    {
        SKIP("the DirectX Shader Compiler isn't here");
    }
    const auto memory = CompileHlsl("ByteAddressBuffer pages : register(t0, space100); "
                                    "Texture2D<float4> image : register(t3, space2); "
                                    "float4 main() : SV_Target { return image.Load(int3(0, 0, 0)) + "
                                    "asfloat(pages.Load(0)); }",
                                    "ps_6_0");
    INFO(memory.Errors);
    REQUIRE_FALSE(memory.Dxil.empty());
    CHECK(BindsRegisterSpace(memory.Dxil, 100));
    CHECK(BindsRegisterSpace(memory.Dxil, 2));
    CHECK_FALSE(BindsRegisterSpace(memory.Dxil, 0));

    const auto plain = CompileHlsl("float4 main() : SV_Target { return 1.0f; }", "ps_6_0");
    REQUIRE_FALSE(plain.Dxil.empty());
    CHECK_FALSE(BindsRegisterSpace(plain.Dxil, 100));
    CHECK_FALSE(BindsRegisterSpace({}, 100));
}
