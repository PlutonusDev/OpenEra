// RDNA2 instruction lengths, encodings and opcodes, from words encoded by hand per AMD's ISA reference.
#include <algorithm>
#include <array>
#include <cstdint>
#include <span>
#include <string_view>
#include <utility>

#include <catch2/catch_test_macros.hpp>

#include "Graphics/Rdna2.h"

using namespace OpenEra::Graphics;

namespace
{
// The mnemonic of the instruction `words` starts with, and its length in dwords.
std::pair<std::string_view, size_t> Decode(std::span<const uint32_t> words)
{
    const auto instruction = DecodeRdna2(words);
    if (!instruction)
    {
        return {};
    }
    const auto opcode = FindRdna2Opcode(instruction->Encoding, instruction->Opcode);
    return {opcode ? opcode->Mnemonic : std::string_view{}, instruction->Words.size()};
}

constexpr uint32_t kEndProgram = 0xBF81'0000;
constexpr uint32_t kNop = 0xBF80'0000;
constexpr uint32_t kLiteralValue = 0x3F80'0000;
} // namespace

TEST_CASE("The opcode table is sorted and has the common opcodes", "[graphics][rdna2]")
{
    const auto opcodes = Rdna2Opcodes();
    CHECK(opcodes.size() > 1000);
    CHECK(std::ranges::is_sorted(opcodes, {},
                                 [](const Rdna2Opcode& entry) { return std::pair(entry.Encoding, entry.Opcode); }));
    CHECK(std::ranges::adjacent_find(opcodes, {}, [](const Rdna2Opcode& entry)
                                     { return std::pair(entry.Encoding, entry.Opcode); }) == opcodes.end());
    CHECK(FindRdna2Opcode(Rdna2Encoding::Sopp, 1)->Mnemonic == "s_endpgm");
    CHECK(FindRdna2Opcode(Rdna2Encoding::Vop3, 259)->Mnemonic == "v_add_f32");
    // RDNA1's, which the console GPU keeps.
    CHECK(FindRdna2Opcode(Rdna2Encoding::Vop2, 31)->Mnemonic == "v_mac_f32");
    CHECK(FindRdna2Opcode(Rdna2Encoding::Vop2, 33)->Literal);
    CHECK_FALSE(FindRdna2Opcode(Rdna2Encoding::Sopp, 127));
    CHECK(Rdna2EncodingName(Rdna2Encoding::FlatGlobal) == "GLOBAL");
}

TEST_CASE("Scalar instructions", "[graphics][rdna2]")
{
    CHECK(Decode(std::array{kEndProgram}) == std::pair(std::string_view("s_endpgm"), size_t{1}));
    // s_mov_b32 s0, s1 and s_mov_b32 s0, <literal>.
    CHECK(Decode(std::array<uint32_t, 1>{0xBE80'0301}) == std::pair(std::string_view("s_mov_b32"), size_t{1}));
    CHECK(Decode(std::array{0xBE80'03FFU, kLiteralValue}) == std::pair(std::string_view("s_mov_b32"), size_t{2}));
    CHECK_FALSE(DecodeRdna2(std::array<uint32_t, 1>{0xBE80'03FF})); // Its literal is missing.
    // s_add_u32 s0, <literal>, s1 (SOP2), s_cmp_eq_u32 s0, <literal> (SOPC).
    CHECK(Decode(std::array{0x8000'01FFU, kLiteralValue}) == std::pair(std::string_view("s_add_u32"), size_t{2}));
    CHECK(Decode(std::array{0xBF06'FF00U, kLiteralValue}) == std::pair(std::string_view("s_cmp_eq_u32"), size_t{2}));
    // s_movk_i32 s0, 1 and s_setreg_imm32_b32, which always has a literal.
    CHECK(Decode(std::array<uint32_t, 1>{0xB000'0001}) == std::pair(std::string_view("s_movk_i32"), size_t{1}));
    CHECK(Decode(std::array{0xBA80'0001U, kLiteralValue}) ==
          std::pair(std::string_view("s_setreg_imm32_b32"), size_t{2}));
    // s_load_dwordx4 s[0:3], s[0:1], 0.
    CHECK(Decode(std::array{0xF408'0000U, 0xFA00'0000U}) == std::pair(std::string_view("s_load_dwordx4"), size_t{2}));
}

TEST_CASE("Vector ALU instructions", "[graphics][rdna2]")
{
    // v_add_f32 v0, v1, v2; with a literal; with DPP16 and SDWA dwords.
    CHECK(Decode(std::array<uint32_t, 1>{0x0600'0501}) == std::pair(std::string_view("v_add_f32"), size_t{1}));
    CHECK(Decode(std::array{0x0600'04FFU, kLiteralValue}) == std::pair(std::string_view("v_add_f32"), size_t{2}));
    CHECK(Decode(std::array{0x0600'04FAU, 0U}) == std::pair(std::string_view("v_add_f32"), size_t{2}));
    CHECK(Decode(std::array{0x0600'04F9U, 0U}) == std::pair(std::string_view("v_add_f32"), size_t{2}));
    // v_fmaak_f32 v0, v1, v2, K and v_madak_f32: a literal however src0 is given.
    CHECK(Decode(std::array{0x5A00'0501U, kLiteralValue}) == std::pair(std::string_view("v_fmaak_f32"), size_t{2}));
    CHECK(Decode(std::array{0x4200'05FFU, kLiteralValue}) == std::pair(std::string_view("v_madak_f32"), size_t{2}));
    // v_mov_b32 v0, v1 (VOP1); v_cmp_lt_f32 vcc, v1, v2 (VOPC).
    CHECK(Decode(std::array<uint32_t, 1>{0x7E00'0301}) == std::pair(std::string_view("v_mov_b32"), size_t{1}));
    CHECK(Decode(std::array<uint32_t, 1>{0x7C02'0501}) == std::pair(std::string_view("v_cmp_lt_f32"), size_t{1}));
    // v_add_f32 v0, v1, v2 as VOP3, then with a literal src1.
    CHECK(Decode(std::array{0xD503'0000U, 0x0004'0501U}) == std::pair(std::string_view("v_add_f32"), size_t{2}));
    CHECK(Decode(std::array{0xD503'0000U, 0x0001'FF01U, kLiteralValue}) ==
          std::pair(std::string_view("v_add_f32"), size_t{3}));
    CHECK_FALSE(DecodeRdna2(std::array<uint32_t, 1>{0xD503'0000})); // Its second dword is missing.
}

TEST_CASE("Memory and export instructions", "[graphics][rdna2]")
{
    // buffer_load_dword, tbuffer_store_format_xyzw, ds_read_b32, exp.
    CHECK(Decode(std::array{0xE030'0000U, 0U}) == std::pair(std::string_view("buffer_load_dword"), size_t{2}));
    CHECK(Decode(std::array{0xE807'0000U, 0U}) == std::pair(std::string_view("tbuffer_store_format_xyzw"), size_t{2}));
    CHECK(Decode(std::array{0xD8D8'0000U, 0U}) == std::pair(std::string_view("ds_read_b32"), size_t{2}));
    CHECK(Decode(std::array{0xF800'0000U, 0U}) == std::pair(std::string_view("exp"), size_t{2}));
    // flat_, global_ and scratch_load_dword share an opcode and differ in SEG.
    CHECK(Decode(std::array{0xDC30'0000U, 0U}) == std::pair(std::string_view("flat_load_dword"), size_t{2}));
    CHECK(Decode(std::array{0xDC30'8000U, 0U}) == std::pair(std::string_view("global_load_dword"), size_t{2}));
    CHECK(Decode(std::array{0xDC30'4000U, 0U}) == std::pair(std::string_view("scratch_load_dword"), size_t{2}));
    // image_sample, then with two dwords of extra addresses (NSA).
    CHECK(Decode(std::array{0xF080'0000U, 0U}) == std::pair(std::string_view("image_sample"), size_t{2}));
    CHECK(Decode(std::array{0xF080'0004U, 0U, 0U, 0U}) == std::pair(std::string_view("image_sample"), size_t{4}));
}

TEST_CASE("Programs decode through s_endpgm", "[graphics][rdna2]")
{
    const std::array program{kNop, 0xBE80'03FFU, kLiteralValue, 0xD503'0000U, 0x0004'0501U, kEndProgram, kNop};
    const auto decoded = DecodeRdna2Program(program);
    REQUIRE(decoded);
    REQUIRE(decoded->size() == 4);
    CHECK(decoded->back().Encoding == Rdna2Encoding::Sopp);
    CHECK(decoded->at(1).Words.size() == 2);

    CHECK_FALSE(DecodeRdna2Program(std::array{kNop, kNop}));                // No end.
    CHECK_FALSE(DecodeRdna2Program(std::array{0xBFFF'0000U, kEndProgram})); // SOPP opcode 127 isn't one.
    CHECK_FALSE(DecodeRdna2Program({}));
}
