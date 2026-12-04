// Hand-assembled RDNA2 code, one program per encoding family, translated to HLSL and compiled with DXC.
#include <array>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "Graphics/Rdna2Translator.h"
#include "Graphics/ShaderCompiler.h"
#include "Support/Rdna2Assembler.h"

using namespace OpenEra::Graphics;
using namespace OpenEra::Tests::Rdna2;

namespace
{
// Translates `code`, which must have a translation for every instruction, and compiles it if DXC is here.
HlslShader Translate(std::span<const uint32_t> code, ShaderStage stage, std::array<uint32_t, 3> group = {64, 1, 1})
{
    const auto hlsl = TranslateRdna2(code, {.Stage = stage, .ThreadGroup = group, .UserSgprs = 0});
    REQUIRE(hlsl);
    INFO(hlsl->Source);
    CHECK(hlsl->Unsupported.empty());
    if (ShaderCompilerAvailable())
    {
        const auto compiled = CompileHlsl(hlsl->Source, hlsl->Profile);
        INFO(compiled.Errors);
        CHECK_FALSE(compiled.Dxil.empty());
    }
    return *hlsl;
}

std::vector<uint32_t> Ended(Program program)
{
    program.Sopp("s_endpgm");
    return program.Words;
}
} // namespace

TEST_CASE("Scalar encodings translate", "[graphics][shaders][rdna2]")
{
    Program program;
    program.Sop1("s_mov_b32", S(0), Int(3))
        .Sop1("s_not_b32", S(1), S(0))
        .Sop1("s_brev_b32", S(2), S(1))
        .Sop1("s_ff1_i32_b32", S(3), S(2))
        .Sop1("s_bcnt1_i32_b32", S(4), S(0))
        .Sop2("s_add_u32", S(5), S(0), S(1))
        .Sop2("s_addc_u32", S(6), S(0), S(1))
        .Sop2("s_lshr_b32", S(7), S(5), Int(2))
        .Sop2("s_bfe_u32", S(8), S(7), kLiteral)
        .Raw({0x0004'0002})
        .Sop2("s_and_b64", S(10), S(0), S(2))
        .Sop2("s_mul_i32", S(12), S(8), S(7))
        .Sopk("s_movk_i32", S(13), 0x1234)
        .Sopk("s_cmpk_eq_u32", S(13), 0x1234)
        .Sopk("s_addk_i32", S(13), 4)
        .Sopc("s_cmp_lg_u32", S(13), S(12))
        .Sop2("s_cselect_b32", S(14), S(13), S(12))
        .Sopp("s_waitcnt")
        .Sopp("s_nop");
    const auto hlsl = Translate(Ended(program), ShaderStage::Compute);
    CHECK(hlsl.Profile == "cs_6_0");
    CHECK_FALSE(hlsl.Wave64);
}

TEST_CASE("Branches translate", "[graphics][shaders][rdna2]")
{
    Program program;
    program.Sop1("s_mov_b32", S(0), Int(0));
    const size_t loop = program.Words.size();
    program.Sop2("s_add_u32", S(0), S(0), Int(1)).Sopc("s_cmp_lt_u32", S(0), Int(4));
    program.Sopp("s_cbranch_scc1", program.BranchTo(loop));
    program.Sopp("s_cbranch_execz", program.BranchTo(program.Words.size() + 2));
    program.Vop1("v_mov_b32", 0, S(0));
    program.Sopp("s_branch", program.BranchTo(program.Words.size() + 1));
    std::ignore = Translate(Ended(program), ShaderStage::Compute);
}

TEST_CASE("Vector encodings translate", "[graphics][shaders][rdna2]")
{
    Program program;
    program.Vop1("v_mov_b32", 3, kHalf)
        .Vop1("v_cvt_f32_u32", 4, V(0))
        .Vop1("v_rsq_f32", 5, V(4))
        .Vop1("v_readfirstlane_b32", 6, V(0))
        .Vop2("v_add_nc_u32", 7, Int(1), V(0))
        .Vop2("v_mul_f32", 8, V(3), V(4))
        .Vop2("v_fmac_f32", 8, kTwo, V(5))
        .Vop2("v_madak_f32", 9, V(8), V(3))
        .Raw({0x4000'0000})
        .Vopc("v_cmp_lt_u32", Int(3), V(0))
        .Vop2("v_cndmask_b32", 10, V(3), V(8))
        .Vopc("v_cmpx_gt_u32", Int(60), V(0))
        .Vop3("v_mad_u32_u24", 11, V(0), V(7), Int(5))
        .Vop3("v_bfe_u32", 12, V(11), Int(4), Int(8))
        .Vop3("v_min3_f32", 13, V(3), V(8), V(9), {.Abs = 1, .Neg = 2, .Clamp = true, .Omod = 1})
        .Vop3("v_mul_lo_u32", 14, V(11), V(12))
        .Vop3("v_cvt_f32_i32", 18, V(0), 0, 0, {.Omod = 1}) // A conversion with an output modifier.
        .Vop3("v_mbcnt_lo_u32_b32", 15, kMinusOne, Int(0))
        .Vop3("v_cmp_lt_u32", S(20), V(0), Int(8))
        .Vop3p("v_pk_fma_f16", 16, V(3), V(3), V(3), 0, 3)
        .Vop3p("v_fma_mix_f32", 17, V(3), V(8), V(9), 1, 1);
    std::ignore = Translate(Ended(program), ShaderStage::Compute);
}

TEST_CASE("Compute shaders share LDS and wait at barriers", "[graphics][shaders][rdna2]")
{
    Program program;
    program.Vop2("v_lshlrev_b32", 1, Int(2), V(0))
        .Ds("ds_write_b32", 0, V(1), V(0), 0)
        .Sopp("s_waitcnt")
        .Sopp("s_barrier")
        .Ds("ds_read_b32", 2, V(1), 0, 0, 4)
        .Ds("ds_add_u32", 0, V(1), V(2), 0)
        .Ds("ds_max_i32", 0, V(1), V(0), 0)
        .Ds("ds_min_rtn_i32", 4, V(1), V(0), 0)
        .Ds("ds_read_u16_d16_hi", 5, V(1), 0, 0, 2)
        .Ds("ds_write_b16_d16_hi", 0, V(1), V(5), 0)
        .Ds("ds_swizzle_b32", 3, V(2), 0, 0, 0x1F, 0x04);
    const auto hlsl = Translate(Ended(program), ShaderStage::Compute, {8, 8, 1});
    CHECK(hlsl.Source.find("[numthreads(8, 8, 1)]") != std::string::npos);
    CHECK(hlsl.Source.find("groupshared") != std::string::npos);
    CHECK(hlsl.Source.find("GroupMemoryBarrierWithGroupSync") != std::string::npos);
}

TEST_CASE("Vertex and pixel interfaces translate", "[graphics][shaders][rdna2]")
{
    const auto vertex = Translate(FullScreenVertexShader(), ShaderStage::Vertex);
    CHECK(vertex.Profile == "vs_6_0");
    CHECK(vertex.Source.find("SV_Position") != std::string::npos);

    Program pixel;
    pixel.Interp("v_interp_p1_f32", 2, V(0), 0, 0)
        .Interp("v_interp_p2_f32", 2, V(1), 0, 0)
        .Interp("v_interp_mov_f32", 3, V(2), 0, 1)
        .Vop1("v_mov_b32", 4, kOne)
        .Vop1("v_mov_b32", 5, kOne)
        .Export(0, 2);
    const auto hlsl = Translate(Ended(pixel), ShaderStage::Pixel);
    CHECK(hlsl.Profile == "ps_6_0");
    CHECK(hlsl.Source.find("SV_Target0") != std::string::npos);
}

TEST_CASE("Wave64 code is told from wave32", "[graphics][shaders][rdna2]")
{
    Program program;
    program.Vopc("v_cmp_lt_u32", Int(3), V(0)).Sop1("s_and_saveexec_b64", S(0), kVccLo).Vop1("v_mov_b32", 1, kOne);
    CHECK(Translate(Ended(program), ShaderStage::Compute).Wave64);
}

TEST_CASE("A wave64 mask with no register after its destination is unsupported", "[graphics][shaders][rdna2]")
{
    // m0 has no register pair, so a wave64 compare can't write its mask there.
    constexpr uint32_t kM0 = 124;
    Program program;
    program.Sop1("s_and_saveexec_b64", S(0), kVccLo).Vop3("v_cmp_lt_u32", kM0, Int(3), V(0));
    const auto code = Ended(program);
    const auto hlsl = TranslateRdna2(code, {.Stage = ShaderStage::Compute, .ThreadGroup = {64, 1, 1}, .UserSgprs = 0});
    REQUIRE(hlsl);
    CHECK(hlsl->Wave64);
    CHECK(hlsl->Unsupported == std::vector<std::string>{"mask destination 124"});
}

TEST_CASE("Scalar, buffer and global memory instructions translate", "[graphics][shaders][rdna2]")
{
    Program program;
    program.Smem("s_load_dwordx8", 8, 0, 0x40)
        .Smem("s_load_dwordx16", 16, 2, 0)
        .Smem("s_buffer_load_dword", 32, 8, 4)
        .Smem("s_buffer_load_dwordx2", 34, 8, 8)
        .Sopp("s_waitcnt")
        .Mubuf("buffer_load_dwordx4", 4, 0, 8, 16)
        .Mubuf("buffer_load_dwordx3", 4, 0, 8, 0, true)
        .Mubuf("buffer_load_sbyte", 8, 0, 8, 1)
        .Mubuf("buffer_load_ushort", 9, 0, 8, 2)
        .Mubuf("buffer_store_dwordx2", 4, 0, 8, 0)
        .Mubuf("buffer_store_byte", 4, 0, 8, 3)
        .Mubuf("buffer_atomic_add", 10, 0, 8, 0, false, true)
        .Mubuf("buffer_atomic_cmpswap", 10, 0, 8, 0, false, true)
        .Mubuf("buffer_atomic_smax", 10, 0, 8, 0)
        .Global("global_load_dwordx2", 12, 0, 0, 0, 0xFFC)
        .Global("global_load_ubyte", 14, 0, 0, 0)
        .Global("global_store_short", 0, 0, 14, 0)
        .Global("global_atomic_umin", 15, 0, 14, 0)
        .Smem("s_dcache_inv", 0, 0, 0);
    const auto hlsl = Translate(Ended(program), ShaderStage::Compute);
    CHECK(hlsl.Source.find("g_memory") != std::string::npos);
}

TEST_CASE("User SGPRs come from user data and the group ID follows them", "[graphics][shaders][rdna2]")
{
    Program program;
    program.Sop2("s_add_u32", S(0), S(1), S(5)).Sop2("s_add_u32", S(0), S(0), S(6));
    const auto hlsl = TranslateRdna2(
        Ended(program), {.Stage = ShaderStage::Compute, .ThreadGroup = {64, 1, 1}, .UserSgprs = 5, .GroupIds = 5});
    REQUIRE(hlsl);
    CHECK(hlsl->Source.find("s1 = MemLoad(userData + 4u);") != std::string::npos);
    CHECK(hlsl->Source.find("s5 = groupId.x;") != std::string::npos);
    CHECK(hlsl->Source.find("s6 = groupId.z;") != std::string::npos);
    CHECK(hlsl->Source.find("s5 = MemLoad") == std::string::npos);
}

TEST_CASE("Typed buffer loads and 64-bit atomics are recorded as unsupported", "[graphics][shaders][rdna2]")
{
    Program program;
    program.Mubuf("buffer_load_format_xyzw", 4, 0, 8, 0).Mubuf("buffer_atomic_add_x2", 4, 0, 8, 0);
    const auto hlsl = TranslateRdna2(Ended(program), {});
    REQUIRE(hlsl);
    CHECK(hlsl->Unsupported == std::vector<std::string>{"buffer_atomic_add_x2", "buffer_load_format_xyzw"});
}

TEST_CASE("Code that doesn't decode or end isn't translated", "[graphics][shaders][rdna2]")
{
    CHECK_FALSE(TranslateRdna2({}, {}));
    const std::array<uint32_t, 1> unended{0xBF80'0000};
    CHECK_FALSE(TranslateRdna2(unended, {}));
    // A VOP3 word with no second word.
    const std::array<uint32_t, 1> truncated{0xD501'0000};
    CHECK_FALSE(TranslateRdna2(truncated, {}));
}
