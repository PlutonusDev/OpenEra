#pragma once

#include <cstdint>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

namespace OpenEra::Graphics
{
// The instruction encodings of AMD's RDNA2 ISA, the native code console shaders carry. FLAT's segments are
// told apart, as each has its own opcodes.
enum class Rdna2Encoding : uint8_t
{
    Sop1,
    Sop2,
    Sopk,
    Sopc,
    Sopp,
    Smem,
    Vop1,
    Vop2,
    Vopc,
    Vop3,
    Vop3p,
    Vintrp,
    Ds,
    Mubuf,
    Mtbuf,
    Mimg,
    Exp,
    Flat,
    FlatGlobal,
    FlatScratch,
};

struct Rdna2Opcode
{
    Rdna2Encoding Encoding = Rdna2Encoding::Sop1;
    uint16_t Opcode = 0;
    std::string_view Mnemonic;
    bool Literal = false; // Always followed by a literal dword (s_setreg_imm32_b32, v_fmaak_f32, ...).
};

struct Rdna2Instruction
{
    Rdna2Encoding Encoding = Rdna2Encoding::Sop1;
    uint16_t Opcode = 0;
    std::span<const uint32_t> Words; // Every dword: extensions, extra addresses and literal included.
};

// Every opcode, from AMD's machine-readable ISA specification, sorted by encoding then opcode.
[[nodiscard]] std::span<const Rdna2Opcode> Rdna2Opcodes() noexcept;

[[nodiscard]] std::string_view Rdna2EncodingName(Rdna2Encoding encoding) noexcept;

// The opcode's entry; nothing if the specification doesn't name it.
[[nodiscard]] std::optional<Rdna2Opcode> FindRdna2Opcode(Rdna2Encoding encoding, uint16_t opcode) noexcept;

// The instruction `code` starts with; nothing if it isn't an RDNA2 encoding or runs past the end.
[[nodiscard]] std::optional<Rdna2Instruction> DecodeRdna2(std::span<const uint32_t> code) noexcept;

// A program's instructions, through its first s_endpgm; nothing if one doesn't decode, has an opcode the
// specification doesn't name, or the program doesn't end.
[[nodiscard]] std::optional<std::vector<Rdna2Instruction>> DecodeRdna2Program(std::span<const uint32_t> code);
} // namespace OpenEra::Graphics
