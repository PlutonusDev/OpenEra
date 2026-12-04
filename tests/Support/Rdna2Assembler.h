#pragma once

// Hand-assembles RDNA2 instructions, per the encodings in AMD's RDNA2 ISA reference guide, for tests.
#include <cstdint>
#include <initializer_list>
#include <stdexcept>
#include <string_view>
#include <vector>

#include "Graphics/Rdna2.h"

namespace OpenEra::Tests::Rdna2
{
using Graphics::Rdna2Encoding;

// Operand codes.
constexpr uint32_t S(uint32_t index) noexcept
{
    return index;
}
constexpr uint32_t V(uint32_t index) noexcept
{
    return 256 + index;
}
constexpr uint32_t Int(uint32_t value) noexcept
{
    return 128 + value; // 0..64
}
constexpr uint32_t kVccLo = 106;
constexpr uint32_t kExecLo = 126;
constexpr uint32_t kHalf = 240;
constexpr uint32_t kOne = 242;
constexpr uint32_t kMinusOne = 243;
constexpr uint32_t kTwo = 244;
constexpr uint32_t kMinusTwo = 245;
constexpr uint32_t kFour = 246;
constexpr uint32_t kLiteral = 255;

inline uint32_t Op(Rdna2Encoding encoding, std::string_view mnemonic)
{
    for (const auto& opcode : Graphics::Rdna2Opcodes())
    {
        if (opcode.Encoding == encoding && opcode.Mnemonic == mnemonic)
        {
            return opcode.Opcode;
        }
    }
    throw std::invalid_argument("no such opcode");
}

class Program
{
public:
    std::vector<uint32_t> Words;

    Program& Raw(std::initializer_list<uint32_t> words)
    {
        Words.insert(Words.end(), words);
        return *this;
    }
    Program& Sop1(std::string_view name, uint32_t sdst, uint32_t ssrc0)
    {
        return Raw({0xBE80'0000U | (sdst << 16) | (Op(Rdna2Encoding::Sop1, name) << 8) | ssrc0});
    }
    Program& Sop2(std::string_view name, uint32_t sdst, uint32_t ssrc0, uint32_t ssrc1)
    {
        return Raw({0x8000'0000U | (Op(Rdna2Encoding::Sop2, name) << 23) | (sdst << 16) | (ssrc1 << 8) | ssrc0});
    }
    Program& Sopk(std::string_view name, uint32_t sdst, uint16_t immediate)
    {
        return Raw({0xB000'0000U | (Op(Rdna2Encoding::Sopk, name) << 23) | (sdst << 16) | immediate});
    }
    Program& Sopc(std::string_view name, uint32_t ssrc0, uint32_t ssrc1)
    {
        return Raw({0xBF00'0000U | (Op(Rdna2Encoding::Sopc, name) << 16) | (ssrc1 << 8) | ssrc0});
    }
    Program& Sopp(std::string_view name, uint16_t immediate = 0)
    {
        return Raw({0xBF80'0000U | (Op(Rdna2Encoding::Sopp, name) << 16) | immediate});
    }
    Program& Vop1(std::string_view name, uint32_t vdst, uint32_t src0)
    {
        return Raw({0x7E00'0000U | (vdst << 17) | (Op(Rdna2Encoding::Vop1, name) << 9) | src0});
    }
    Program& Vop2(std::string_view name, uint32_t vdst, uint32_t src0, uint32_t vsrc1)
    {
        return Raw({(Op(Rdna2Encoding::Vop2, name) << 25) | (vdst << 17) | ((vsrc1 - 256) << 9) | src0});
    }
    Program& Vopc(std::string_view name, uint32_t src0, uint32_t vsrc1)
    {
        return Raw({0x7C00'0000U | (Op(Rdna2Encoding::Vopc, name) << 17) | ((vsrc1 - 256) << 9) | src0});
    }
    struct Modifiers
    {
        uint32_t Abs = 0;
        uint32_t Neg = 0;
        bool Clamp = false;
        uint32_t Omod = 0;
        uint32_t Opsel = 0;
    };
    Program& Vop3(std::string_view name, uint32_t vdst, uint32_t src0, uint32_t src1, uint32_t src2,
                  Modifiers modifiers)
    {
        return Raw({0xD400'0000U | (Op(Rdna2Encoding::Vop3, name) << 16) | (modifiers.Clamp ? 0x8000U : 0U) |
                        (modifiers.Opsel << 11) | (modifiers.Abs << 8) | vdst,
                    src0 | (src1 << 9) | (src2 << 18) | (modifiers.Omod << 27) | (modifiers.Neg << 29)});
    }
    Program& Vop3(std::string_view name, uint32_t vdst, uint32_t src0, uint32_t src1, uint32_t src2 = 0)
    {
        return Vop3(name, vdst, src0, src1, src2, Modifiers{});
    }
    Program& Vop3p(std::string_view name, uint32_t vdst, uint32_t src0, uint32_t src1, uint32_t src2, uint32_t opsel,
                   uint32_t opselHi)
    {
        return Raw({0xCC00'0000U | (Op(Rdna2Encoding::Vop3p, name) << 16) | (((opselHi >> 2) & 1U) << 14) |
                        (opsel << 11) | vdst,
                    src0 | (src1 << 9) | (src2 << 18) | ((opselHi & 3U) << 27)});
    }
    Program& Interp(std::string_view name, uint32_t vdst, uint32_t vsrc, uint32_t attribute, uint32_t channel)
    {
        return Raw({0xC800'0000U | (vdst << 18) | (Op(Rdna2Encoding::Vintrp, name) << 16) | (attribute << 10) |
                    (channel << 8) | (vsrc - 256)});
    }
    Program& Export(uint32_t target, uint32_t first, bool done = true)
    {
        return Raw({0xF800'0000U | (done ? 0x1800U : 0U) | (target << 4) | 0xFU,
                    first | ((first + 1) << 8) | ((first + 2) << 16) | ((first + 3) << 24)});
    }
    Program& Ds(std::string_view name, uint32_t vdst, uint32_t address, uint32_t data0, uint32_t data1,
                uint32_t offset0 = 0, uint32_t offset1 = 0)
    {
        return Raw({0xD800'0000U | (Op(Rdna2Encoding::Ds, name) << 18) | (offset1 << 8) | offset0,
                    address | (data0 << 8) | (data1 << 16) | (vdst << 24)});
    }
    // s_load_* and s_buffer_load_*: from the SGPR pair (or descriptor) at `sbase` plus `offset`.
    Program& Smem(std::string_view name, uint32_t sdata, uint32_t sbase, uint32_t offset)
    {
        return Raw({0xF400'0000U | (Op(Rdna2Encoding::Smem, name) << 18) | (sdata << 6) | (sbase / 2),
                    (0x7DU << 25) | (offset & 0x1F'FFFFU)});
    }
    // buffer_*: the descriptor in s[resource..resource + 3], v[vaddr] as the offset (offen) or the index.
    Program& Mubuf(std::string_view name, uint32_t vdata, uint32_t vaddr, uint32_t resource, uint32_t offset,
                   bool indexed = false, bool returns = false)
    {
        return Raw({0xE000'0000U | (Op(Rdna2Encoding::Mubuf, name) << 18) | (returns ? 1U << 14 : 0) |
                        (indexed ? 1U << 13 : 1U << 12) | offset,
                    vaddr | (vdata << 8) | ((resource / 4) << 16) | (0x80U << 24)});
    }
    // tbuffer_*: as buffer_* with an index, the element's format (BUF_FMT) given in the instruction.
    Program& Mtbuf(std::string_view name, uint32_t vdata, uint32_t vaddr, uint32_t resource, uint32_t format,
                   uint32_t offset)
    {
        const uint32_t op = Op(Rdna2Encoding::Mtbuf, name);
        return Raw({0xE800'0000U | (format << 19) | ((op & 7U) << 16) | (1U << 13) | offset,
                    vaddr | (vdata << 8) | ((resource / 4) << 16) | (((op >> 3) & 1U) << 21) | (0x80U << 24)});
    }
    // global_*: s[saddr..saddr + 1] plus v[vaddr] plus `offset`.
    Program& Global(std::string_view name, uint32_t vdst, uint32_t vaddr, uint32_t data, uint32_t saddr,
                    uint32_t offset = 0)
    {
        return Raw({0xDC00'0000U | (Op(Rdna2Encoding::FlatGlobal, name) << 18) | (2U << 14) | (offset & 0xFFFU),
                    vaddr | (data << 8) | (saddr << 16) | (vdst << 24)});
    }
    // The SOPP branch offset from the next instruction's word to `target`'s.
    [[nodiscard]] uint16_t BranchTo(size_t target) const
    {
        return static_cast<uint16_t>(static_cast<int32_t>(target) - static_cast<int32_t>(Words.size() + 1));
    }
};

// A vertex shader drawing a triangle that covers the viewport, with param0 = (0.25, 0.5, 0.75, 1).
inline std::vector<uint32_t> FullScreenVertexShader()
{
    Program program;
    program
        .Vop2("v_lshlrev_b32", 1, Int(1), V(0)) // v1 = id << 1
        .Vop2("v_and_b32", 1, Int(2), V(1))     // x = (id << 1) & 2
        .Vop2("v_and_b32", 2, Int(2), V(0))     // y = id & 2
        .Vop1("v_cvt_f32_u32", 1, V(1))
        .Vop1("v_cvt_f32_u32", 2, V(2))
        .Vop3("v_fma_f32", 1, V(1), kTwo, kMinusOne) // x * 2 - 1
        .Vop3("v_fma_f32", 2, V(2), kMinusTwo, kOne) // 1 - y * 2
        .Vop1("v_mov_b32", 3, Int(0))
        .Vop1("v_mov_b32", 4, kOne)
        .Export(12, 1, false) // pos0 = v1..v4
        .Vop1("v_mov_b32", 5, kLiteral)
        .Raw({0x3E80'0000}) // 0.25
        .Vop1("v_mov_b32", 6, kHalf)
        .Vop1("v_mov_b32", 7, kLiteral)
        .Raw({0x3F40'0000}) // 0.75
        .Vop1("v_mov_b32", 8, kOne)
        .Export(32, 5) // param0 = v5..v8
        .Sopp("s_endpgm");
    return program.Words;
}
} // namespace OpenEra::Tests::Rdna2
