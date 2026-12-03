#include "Rdna2.h"

#include <algorithm>
#include <array>
#include <initializer_list>
#include <utility>

namespace OpenEra::Graphics
{
namespace
{
#include "Graphics/Rdna2Opcodes.inc"

constexpr uint32_t Bits(uint32_t word, uint32_t offset, uint32_t count) noexcept
{
    return (word >> offset) & ((1U << count) - 1);
}

// Source operand values that put another dword after a VOP1, VOP2 or VOPC word.
constexpr uint32_t kLiteral = 0xFF;
constexpr uint32_t kSdwa = 0xF9;
constexpr uint32_t kDpp16 = 0xFA;
constexpr uint32_t kDpp8 = 0xE9;
constexpr uint32_t kDpp8Fetch = 0xEA;

// FLAT's SEG field.
constexpr uint32_t kScratchSegment = 1;
constexpr uint32_t kGlobalSegment = 2;

struct Shape
{
    Rdna2Encoding Encoding = Rdna2Encoding::Sop1;
    uint16_t Opcode = 0;
    size_t Words = 1; // Before any literal the opcode always carries.
};

// Opcode fields are at most 10 bits wide.
[[gsl::suppress("type.1")]] constexpr Shape MakeShape(Rdna2Encoding encoding, uint32_t opcode, size_t words) noexcept
{
    return Shape{.Encoding = encoding, .Opcode = static_cast<uint16_t>(opcode), .Words = words};
}

// The encoding, opcode and length of the instruction starting with `first` (and `second`, if it has one),
// per the encodings' fixed bits in AMD's RDNA2 ISA reference.
std::optional<Shape> Classify(uint32_t first, std::optional<uint32_t> second) noexcept
{
    const auto literalIf = [](std::initializer_list<uint32_t> sources) noexcept
    { return std::ranges::find(sources, kLiteral) == sources.end() ? size_t{0} : size_t{1}; };

    if (Bits(first, 31, 1) == 0)
    {
        const uint32_t source = Bits(first, 0, 9);
        const size_t extra =
            source == kLiteral || source == kSdwa || source == kDpp16 || source == kDpp8 || source == kDpp8Fetch ? 1
                                                                                                                 : 0;
        switch (Bits(first, 25, 7))
        {
        case 0x3F:
            return MakeShape(Rdna2Encoding::Vop1, Bits(first, 9, 8), 1 + extra);
        case 0x3E:
            return MakeShape(Rdna2Encoding::Vopc, Bits(first, 17, 8), 1 + extra);
        default:
            return MakeShape(Rdna2Encoding::Vop2, Bits(first, 25, 6), 1 + extra);
        }
    }
    if (Bits(first, 30, 2) == 2)
    {
        const uint32_t source0 = Bits(first, 0, 8);
        const uint32_t source1 = Bits(first, 8, 8);
        switch (Bits(first, 23, 9))
        {
        case 0x17D:
            return MakeShape(Rdna2Encoding::Sop1, Bits(first, 8, 8), 1 + literalIf({source0}));
        case 0x17E:
            return MakeShape(Rdna2Encoding::Sopc, Bits(first, 16, 7), 1 + literalIf({source0, source1}));
        case 0x17F:
            return MakeShape(Rdna2Encoding::Sopp, Bits(first, 16, 7), 1);
        default:
            break;
        }
        if (Bits(first, 28, 4) == 0xB)
        {
            return MakeShape(Rdna2Encoding::Sopk, Bits(first, 23, 5), 1);
        }
        return MakeShape(Rdna2Encoding::Sop2, Bits(first, 23, 7), 1 + literalIf({source0, source1}));
    }
    const uint32_t encoding = Bits(first, 26, 6);
    if (encoding == 0x32)
    {
        return MakeShape(Rdna2Encoding::Vintrp, Bits(first, 16, 2), 1);
    }
    if (!second)
    {
        return std::nullopt;
    }
    const uint32_t next = *second;
    switch (encoding)
    {
    case 0x3D:
        return MakeShape(Rdna2Encoding::Smem, Bits(first, 18, 8), 2);
    case 0x35:
        return MakeShape(Rdna2Encoding::Vop3, Bits(first, 16, 10),
                         2 + literalIf({Bits(next, 0, 9), Bits(next, 9, 9), Bits(next, 18, 9)}));
    case 0x33:
        return MakeShape(Rdna2Encoding::Vop3p, Bits(first, 16, 7),
                         2 + literalIf({Bits(next, 0, 9), Bits(next, 9, 9), Bits(next, 18, 9)}));
    case 0x36:
        return MakeShape(Rdna2Encoding::Ds, Bits(first, 18, 8), 2);
    case 0x37:
    {
        auto flat = Rdna2Encoding::Flat;
        if (const uint32_t segment = Bits(first, 14, 2); segment == kGlobalSegment)
        {
            flat = Rdna2Encoding::FlatGlobal;
        }
        else if (segment == kScratchSegment)
        {
            flat = Rdna2Encoding::FlatScratch;
        }
        return MakeShape(flat, Bits(first, 18, 7), 2);
    }
    case 0x38:
        return MakeShape(Rdna2Encoding::Mubuf, Bits(first, 18, 7) | (Bits(first, 25, 1) << 7), 2);
    case 0x3A:
        return MakeShape(Rdna2Encoding::Mtbuf, Bits(first, 16, 3) | (Bits(next, 21, 1) << 3), 2);
    case 0x3C:
        // NSA: how many dwords of extra addresses follow.
        return MakeShape(Rdna2Encoding::Mimg, Bits(first, 18, 7) | (Bits(first, 0, 1) << 7),
                         size_t{2} + Bits(first, 1, 2));
    case 0x3E:
        return MakeShape(Rdna2Encoding::Exp, 0, 2);
    default:
        return std::nullopt;
    }
}

constexpr uint16_t kEndProgram = 1; // s_endpgm, in SOPP.

constexpr auto kOrder = [](const Rdna2Opcode& entry) noexcept { return std::pair(entry.Encoding, entry.Opcode); };
} // namespace

std::span<const Rdna2Opcode> Rdna2Opcodes() noexcept
{
    return kRdna2Opcodes;
}

std::string_view Rdna2EncodingName(Rdna2Encoding encoding) noexcept
{
    constexpr std::array<std::string_view, 20> kNames{"SOP1",  "SOP2", "SOPK", "SOPC",  "SOPP",   "SMEM",   "VOP1",
                                                      "VOP2",  "VOPC", "VOP3", "VOP3P", "VINTRP", "DS",     "MUBUF",
                                                      "MTBUF", "MIMG", "EXP",  "FLAT",  "GLOBAL", "SCRATCH"};
    const auto index = static_cast<size_t>(encoding);
    return index < kNames.size() ? std::span(kNames).subspan(index).front() : std::string_view{};
}

std::optional<Rdna2Opcode> FindRdna2Opcode(Rdna2Encoding encoding, uint16_t opcode) noexcept
{
    const auto found = std::ranges::lower_bound(kRdna2Opcodes, std::pair(encoding, opcode), {}, kOrder);
    if (found == kRdna2Opcodes.end() || found->Encoding != encoding || found->Opcode != opcode)
    {
        return std::nullopt;
    }
    return *found;
}

std::optional<Rdna2Instruction> DecodeRdna2(std::span<const uint32_t> code) noexcept
{
    if (code.empty())
    {
        return std::nullopt;
    }
    const auto shape =
        Classify(code.front(), code.size() > 1 ? std::optional<uint32_t>(code.subspan(1).front()) : std::nullopt);
    if (!shape)
    {
        return std::nullopt;
    }
    size_t words = shape->Words;
    // An opcode that always carries a literal shares it with a literal source, so there's one literal dword either way.
    if (const auto opcode = FindRdna2Opcode(shape->Encoding, shape->Opcode); opcode && opcode->Literal)
    {
        words = std::max<size_t>(words, 2);
    }
    if (words > code.size())
    {
        return std::nullopt;
    }
    return Rdna2Instruction{.Encoding = shape->Encoding, .Opcode = shape->Opcode, .Words = code.first(words)};
}

std::optional<std::vector<Rdna2Instruction>> DecodeRdna2Program(std::span<const uint32_t> code)
{
    std::vector<Rdna2Instruction> program;
    while (!code.empty())
    {
        const auto instruction = DecodeRdna2(code);
        if (!instruction || !FindRdna2Opcode(instruction->Encoding, instruction->Opcode))
        {
            return std::nullopt;
        }
        program.push_back(*instruction);
        if (instruction->Encoding == Rdna2Encoding::Sopp && instruction->Opcode == kEndProgram)
        {
            return program;
        }
        code = code.subspan(instruction->Words.size());
    }
    return std::nullopt;
}
} // namespace OpenEra::Graphics
