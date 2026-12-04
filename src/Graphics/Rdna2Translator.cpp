#include "Rdna2Translator.h"

#include <algorithm>
#include <format>
#include <functional>
#include <map>
#include <set>
#include <string_view>
#include <unordered_map>
#include <utility>

#include "Graphics/Rdna2.h"
#include "Graphics/ShaderMemory.h"

// RDNA2 machine code to HLSL. Instruction semantics follow AMD's public RDNA2 ISA reference guide.
//
// Each native lane is an HLSL thread. Scalar registers are kept by every thread of a native wave, which
// computes them alike. EXEC and VCC are lane masks a wave ballot builds; a native wave is the 32 or 64 host
// lanes it lands on, so wave32 code keeps working where the host runs 64 lanes, and the other way round.
// Vector results are kept only where the lane's EXEC bit is set. Control flow is a loop over a switch on the
// byte offset of the next block, capped so a shader that would spin ends instead.
namespace OpenEra::Graphics
{
namespace
{
constexpr uint32_t kEnd = 0xFFFF'FFFF;
constexpr uint32_t kMaxSteps = 1U << 16;
constexpr uint32_t kParams = 31;
constexpr uint32_t kLdsWords = 8192; // 32 KiB, Direct3D 12's group-shared limit.

// Scalar operand codes with names of their own.
constexpr uint32_t kSgprCount = 106;
constexpr uint32_t kVccLo = 106;
constexpr uint32_t kVccHi = 107;
constexpr uint32_t kM0 = 124;
constexpr uint32_t kNull = 125;
constexpr uint32_t kExecLo = 126;
constexpr uint32_t kExecHi = 127;
constexpr uint32_t kLiteral = 255;
constexpr uint32_t kFirstVgpr = 256;

constexpr std::string_view kPreamble = R"(
static uint g_lane;
static uint g_wave;
uint2 Ballot(bool c)
{
    uint4 b = WaveActiveBallot(c);
#if WAVE64
    return g_wave == 0u ? b.xy : b.zw;
#else
    return uint2(g_wave == 0u ? b.x : g_wave == 1u ? b.y : g_wave == 2u ? b.z : b.w, 0u);
#endif
}
bool LaneBit(uint lo, uint hi) { return (((g_lane < 32u ? lo : hi) >> (g_lane & 31u)) & 1u) != 0u; }
uint ReadLane(uint v, uint i) { return WaveReadLaneAt(v, g_wave * WAVE + (i & (WAVE - 1u))); }
uint FirstLane(uint lo, uint hi) { return lo != 0u ? firstbitlow(lo) : (hi != 0u ? 32u + firstbitlow(hi) : 0u); }
uint64_t U64(uint lo, uint hi) { return (uint64_t(hi) << 32) | uint64_t(lo); }
uint Lo(uint64_t v) { return uint(v); }
uint Hi(uint64_t v) { return uint(v >> 32); }
double D64(uint lo, uint hi) { return asdouble(lo, hi); }
float H(uint v) { return f16tof32(v & 0xFFFFu); }
uint ToH(float v) { return f32tof16(v) & 0xFFFFu; }
float LegacyMul(float a, float b) { return (a == 0.0f || b == 0.0f) ? 0.0f : a * b; }
float Med3(float a, float b, float c) { return max(min(a, b), min(max(a, b), c)); }
uint Med3U(uint a, uint b, uint c) { return max(min(a, b), min(max(a, b), c)); }
int Med3I(int a, int b, int c) { return max(min(a, b), min(max(a, b), c)); }
uint Bfe(uint v, uint o, uint w)
{
    o &= 31u;
    w &= 31u;
    if (w == 0u) { return 0u; }
    return (v >> o) & ((1u << w) - 1u);
}
int BfeI(uint v, uint o, uint w)
{
    o &= 31u;
    w &= 31u;
    if (w == 0u) { return 0; }
    if (o + w >= 32u) { return int(v) >> o; }
    return int(v << (32u - o - w)) >> (32u - w);
}
uint SBfe(uint v, uint s)
{
    uint o = s & 31u;
    uint w = min((s >> 16) & 127u, 32u);
    if (w == 0u) { return 0u; }
    v >>= o;
    return w >= 32u ? v : v & ((1u << w) - 1u);
}
int SBfeI(uint v, uint s)
{
    uint o = s & 31u;
    uint w = min((s >> 16) & 127u, 32u);
    if (w == 0u) { return 0; }
    if (o + w >= 32u) { return int(v) >> o; }
    return int(v << (32u - o - w)) >> (32u - w);
}
uint Ffbh(uint v) { return v == 0u ? 0xFFFFFFFFu : 31u - firstbithigh(v); }
uint FfbhI(int v) { return (v == 0 || v == -1) ? 0xFFFFFFFFu : 31u - firstbithigh(v); }
uint CvtU32(float a) { return !(a > 0.0f) ? 0u : (a >= 4294967296.0f ? 0xFFFFFFFFu : uint(a)); }
int CvtI32(float a)
{
    if (a != a) { return 0; }
    if (a <= -2147483648.0f) { return int(0x80000000u); }
    return a >= 2147483648.0f ? 0x7FFFFFFF : int(a);
}
uint CvtU32D(double a) { return !(a > 0.0) ? 0u : (a >= 4294967296.0 ? 0xFFFFFFFFu : uint(a)); }
int CvtI32D(double a)
{
    if (a != a) { return 0; }
    if (a <= -2147483648.0) { return int(0x80000000u); }
    return a >= 2147483647.0 ? 0x7FFFFFFF : int(a);
}
int Sext24(uint v) { return int(v << 8) >> 8; }
uint PermByte(uint s0, uint s1, uint sel)
{
    sel &= 0xFFu;
    if (sel < 4u) { return (s1 >> (sel * 8u)) & 0xFFu; }
    if (sel < 8u) { return (s0 >> ((sel - 4u) * 8u)) & 0xFFu; }
    if (sel == 8u) { return ((s1 >> 15) & 1u) * 0xFFu; }
    if (sel == 9u) { return ((s1 >> 31) & 1u) * 0xFFu; }
    if (sel == 10u) { return ((s0 >> 15) & 1u) * 0xFFu; }
    if (sel == 11u) { return ((s0 >> 31) & 1u) * 0xFFu; }
    return sel == 12u ? 0u : 0xFFu;
}
uint Perm(uint s0, uint s1, uint s2)
{
    return PermByte(s0, s1, s2) | (PermByte(s0, s1, s2 >> 8) << 8) | (PermByte(s0, s1, s2 >> 16) << 16) |
           (PermByte(s0, s1, s2 >> 24) << 24);
}
uint Wqm(uint v)
{
    uint r = 0u;
    for (uint i = 0u; i < 32u; i += 4u) { r |= ((v >> i) & 15u) != 0u ? (15u << i) : 0u; }
    return r;
}
bool ClassBit(uint mask, uint bit) { return ((mask >> bit) & 1u) != 0u; }
bool ClassF(uint x, uint mask)
{
    uint e = (x >> 23) & 0xFFu;
    uint m = x & 0x7FFFFFu;
    bool n = (x >> 31) != 0u;
    if (e == 0xFFu) { return ClassBit(mask, m != 0u ? ((m & 0x400000u) != 0u ? 1u : 0u) : (n ? 2u : 9u)); }
    if (e == 0u) { return ClassBit(mask, m != 0u ? (n ? 4u : 7u) : (n ? 5u : 6u)); }
    return ClassBit(mask, n ? 3u : 8u);
}
bool ClassH(uint x, uint mask)
{
    uint e = (x >> 10) & 0x1Fu;
    uint m = x & 0x3FFu;
    bool n = ((x >> 15) & 1u) != 0u;
    if (e == 0x1Fu) { return ClassBit(mask, m != 0u ? ((m & 0x200u) != 0u ? 1u : 0u) : (n ? 2u : 9u)); }
    if (e == 0u) { return ClassBit(mask, m != 0u ? (n ? 4u : 7u) : (n ? 5u : 6u)); }
    return ClassBit(mask, n ? 3u : 8u);
}
uint CubeAxis(float x, float y, float z)
{
    float ax = abs(x);
    float ay = abs(y);
    float az = abs(z);
    if (az >= ax && az >= ay) { return 2u; }
    return ay >= ax ? 1u : 0u;
}
float CubeMa(float x, float y, float z)
{
    uint a = CubeAxis(x, y, z);
    return 2.0f * (a == 2u ? z : (a == 1u ? y : x));
}
float CubeId(float x, float y, float z)
{
    uint a = CubeAxis(x, y, z);
    if (a == 2u) { return z < 0.0f ? 5.0f : 4.0f; }
    if (a == 1u) { return y < 0.0f ? 3.0f : 2.0f; }
    return x < 0.0f ? 1.0f : 0.0f;
}
float CubeSc(float x, float y, float z)
{
    uint a = CubeAxis(x, y, z);
    if (a == 2u) { return z < 0.0f ? -x : x; }
    if (a == 1u) { return x; }
    return x < 0.0f ? z : -z;
}
float CubeTc(float x, float y, float z)
{
    uint a = CubeAxis(x, y, z);
    if (a == 1u) { return y < 0.0f ? -z : z; }
    return -y;
}
uint PkU8(float v, uint index, uint acc)
{
    uint s = (index & 3u) * 8u;
    uint b = min(CvtU32(round(v)), 255u);
    return (acc & ~(0xFFu << s)) | (b << s);
}
uint SdwaSel(uint v, uint sel, bool sext)
{
    if (sel >= 6u) { return v; }
    uint s = sel < 4u ? sel * 8u : (sel - 4u) * 16u;
    uint w = sel < 4u ? 8u : 16u;
    uint r = (v >> s) & ((1u << w) - 1u);
    return sext ? uint(int(r << (32u - w)) >> (32u - w)) : r;
}
uint SdwaDst(uint r, uint old, uint sel, uint unused)
{
    if (sel >= 6u) { return r; }
    uint s = sel < 4u ? sel * 8u : (sel - 4u) * 16u;
    uint w = sel < 4u ? 8u : 16u;
    uint m = ((1u << w) - 1u) << s;
    uint v = (r << s) & m;
    if (unused == 2u) { return (old & ~m) | v; }
    if (unused == 1u && ((r >> (w - 1u)) & 1u) != 0u) { return v | (0xFFFFFFFFu << (s + w)); }
    return v;
}
)";

// Title GPU memory (ShaderMemory): a page table maps 64 KiB pages to raw views over unified memory.
std::string MemoryPreamble()
{
    return std::format(R"(
RWByteAddressBuffer g_memory[{0}] : register(u0, space{1});
ByteAddressBuffer g_pages : register(t0, space{1});
cbuffer OpenEraUserData : register(b0, space{1}) {{ uint2 g_userData; }};
// The view and offset of an address, without branches: an unmapped page's entry is 0, view 0 is null.
uint2 Locate(uint64_t a)
{{
    uint root = uint(a >> 32);
    uint leaf = g_pages.Load(min(root, {2}u - 1u) * 4u);
    leaf = root < {2}u ? leaf : 0u;
    uint e = g_pages.Load(({2}u + (max(leaf, 1u) - 1u) * {3}u + ((uint(a) >> 16) & 0xFFFFu)) * 4u);
    e = leaf != 0u ? e : 0u;
    return uint2(e >> {4}, ((e & {5}u) << 16) | (uint(a) & 0xFFFCu));
}}
uint MemLoad(uint64_t a)
{{
    uint2 l = Locate(a);
    return g_memory[NonUniformResourceIndex(l.x)].Load(l.y);
}}
void MemStore(uint64_t a, uint d, uint mask)
{{
    uint2 l = Locate(a);
    if (mask == 0xFFFFFFFFu) {{ g_memory[NonUniformResourceIndex(l.x)].Store(l.y, d); return; }}
    uint p;
    g_memory[NonUniformResourceIndex(l.x)].InterlockedAnd(l.y, ~mask, p);
    g_memory[NonUniformResourceIndex(l.x)].InterlockedOr(l.y, d & mask, p);
}}
uint MemAtomic(uint op, uint64_t a, uint d, uint c)
{{
    uint2 l = Locate(a);
    uint v = l.x;
    uint o = l.y;
    uint r = 0u;
    int s = 0;
    switch (op)
    {{
    case 0u: g_memory[NonUniformResourceIndex(v)].InterlockedExchange(o, d, r); break;
    case 1u: g_memory[NonUniformResourceIndex(v)].InterlockedCompareExchange(o, c, d, r); break;
    case 2u: g_memory[NonUniformResourceIndex(v)].InterlockedAdd(o, d, r); break;
    case 3u: g_memory[NonUniformResourceIndex(v)].InterlockedAdd(o, 0u - d, r); break;
    case 4u: g_memory[NonUniformResourceIndex(v)].InterlockedMin(o, int(d), s); r = uint(s); break;
    case 5u: g_memory[NonUniformResourceIndex(v)].InterlockedMin(o, d, r); break;
    case 6u: g_memory[NonUniformResourceIndex(v)].InterlockedMax(o, int(d), s); r = uint(s); break;
    case 7u: g_memory[NonUniformResourceIndex(v)].InterlockedMax(o, d, r); break;
    case 8u: g_memory[NonUniformResourceIndex(v)].InterlockedAnd(o, d, r); break;
    case 9u: g_memory[NonUniformResourceIndex(v)].InterlockedOr(o, d, r); break;
    default: g_memory[NonUniformResourceIndex(v)].InterlockedXor(o, d, r); break;
    }}
    return r;
}}
)",
                       ShaderMemory::kViews, ShaderMemory::kSpace, ShaderMemory::kRootEntries,
                       ShaderMemory::kLeafEntries, ShaderMemory::kWindowBits - ShaderMemory::kPageBits,
                       (1U << (ShaderMemory::kWindowBits - ShaderMemory::kPageBits)) - 1);
}

// The atomics MemAtomic does, by the name after "atomic_".
const std::map<std::string_view, uint32_t>& MemoryAtomics()
{
    static const std::map<std::string_view, uint32_t> kAtomics{{"swap", 0}, {"cmpswap", 1}, {"add", 2},  {"sub", 3},
                                                               {"smin", 4}, {"umin", 5},    {"smax", 6}, {"umax", 7},
                                                               {"and", 8},  {"or", 9},      {"xor", 10}};
    return kAtomics;
}

// Dwords a "..._dword", "..._dwordx2", ... memory access moves; 0 if it isn't one.
uint32_t MemoryDwords(std::string_view name) noexcept
{
    const auto at = name.rfind("_dword");
    if (at == std::string_view::npos)
    {
        return 0;
    }
    const std::string_view width = name.substr(at + 6);
    if (width.empty())
    {
        return 1;
    }
    static constexpr std::array<std::pair<std::string_view, uint32_t>, 4> kWidths{
        {{"x2", 2}, {"x3", 3}, {"x4", 4}, {"x8", 8}}};
    for (const auto& entry : kWidths)
    {
        if (width == entry.first)
        {
            return entry.second;
        }
    }
    return width == "x16" ? 16 : 0;
}

// Whether a buffer or global operation (the name after "buffer_" or "global_") is translated.
bool IsVectorMemory(std::string_view op)
{
    if (op.starts_with("atomic_"))
    {
        return MemoryAtomics().contains(op.substr(7));
    }
    if (op.starts_with("load_dword") || op.starts_with("store_dword"))
    {
        const uint32_t count = MemoryDwords(op);
        return count != 0 && count <= 4;
    }
    static constexpr std::array<std::string_view, 6> kNarrow{"load_ubyte",  "load_sbyte", "load_ushort",
                                                             "load_sshort", "store_byte", "store_short"};
    return std::ranges::find(kNarrow, op) != kNarrow.end();
}

// A typed buffer format: RDNA's unified BUF_FMT, numbered as in LLVM's AMDGPU backend. Formats whose components
// are all 8, 16 or 32 bits are read; packed ones (10_11_11, 2_10_10_10 and the like) aren't.
enum class Numeric : uint8_t
{
    Unorm,
    Snorm,
    Uscaled,
    Sscaled,
    Uint,
    Sint,
    Float
};

struct BufferFormat
{
    uint32_t Components = 0;
    uint32_t Bits = 0;
    Numeric Kind = Numeric::Uint;
};

std::optional<BufferFormat> TypedBufferFormat(uint32_t format) noexcept
{
    struct Family
    {
        uint32_t First;
        uint32_t Components;
        uint32_t Bits;
    };
    // 8- and 16-bit families run unorm, snorm, uscaled, sscaled, uint, sint, then float for 16 bits.
    static constexpr std::array<Family, 6> kNarrow{{{.First = 1, .Components = 1, .Bits = 8},
                                                    {.First = 7, .Components = 1, .Bits = 16},
                                                    {.First = 14, .Components = 2, .Bits = 8},
                                                    {.First = 23, .Components = 2, .Bits = 16},
                                                    {.First = 56, .Components = 4, .Bits = 8},
                                                    {.First = 65, .Components = 4, .Bits = 16}}};
    // 32-bit families run uint, sint, float.
    static constexpr std::array<Family, 4> kWide{{{.First = 20, .Components = 1, .Bits = 32},
                                                  {.First = 62, .Components = 2, .Bits = 32},
                                                  {.First = 72, .Components = 3, .Bits = 32},
                                                  {.First = 75, .Components = 4, .Bits = 32}}};
    for (const Family& family : kNarrow)
    {
        const uint32_t kinds = family.Bits == 16 ? 7 : 6;
        if (format >= family.First && format < family.First + kinds)
        {
            return BufferFormat{.Components = family.Components,
                                .Bits = family.Bits,
                                .Kind = static_cast<Numeric>(format - family.First)};
        }
    }
    for (const Family& family : kWide)
    {
        if (format >= family.First && format < family.First + 3)
        {
            return BufferFormat{.Components = family.Components,
                                .Bits = family.Bits,
                                .Kind =
                                    static_cast<Numeric>(static_cast<uint32_t>(Numeric::Uint) + format - family.First)};
        }
    }
    return std::nullopt;
}

// A component's raw bits `raw` (an HLSL uint) converted as `format` says, as the bits a VGPR gets.
std::string ConvertComponent(const BufferFormat& format, const std::string& raw)
{
    const uint32_t shift = 32 - format.Bits;
    const std::string signedValue =
        shift == 0 ? std::format("int({})", raw) : std::format("(int({} << {}u) >> {})", raw, shift, shift);
    const uint32_t largest = format.Bits == 32 ? 0 : (1U << format.Bits) - 1;
    switch (format.Kind)
    {
    case Numeric::Unorm:
        return std::format("asuint(float({}) / {}.0)", raw, largest);
    case Numeric::Snorm:
        return std::format("asuint(max(float({}) / {}.0, -1.0))", signedValue, largest >> 1);
    case Numeric::Uscaled:
        return std::format("asuint(float({}))", raw);
    case Numeric::Sscaled:
        return std::format("asuint(float({}))", signedValue);
    case Numeric::Sint:
        return std::format("uint({})", signedValue);
    case Numeric::Float:
        return format.Bits == 16 ? std::format("asuint(f16tof32({}))", raw) : raw;
    case Numeric::Uint:
        break;
    }
    return raw;
}

uint32_t Bits(uint32_t word, uint32_t offset, uint32_t count) noexcept
{
    return (word >> offset) & ((count >= 32 ? 0U : (1U << count)) - 1U);
}

// How an operand's inline constants read.
enum class Width : uint8_t
{
    B32,
    F16,
    B64,
    F64,
};

struct Decoded
{
    uint32_t Offset = 0;
    Rdna2Instruction Instruction;
    std::string_view Name;
};

// A count or index that fits in 32 bits.
[[gsl::suppress("type.1")]] constexpr uint32_t ToU32(size_t value) noexcept
{
    return static_cast<uint32_t>(value);
}

// A SOPP branch's target, from its signed word offset.
[[gsl::suppress("type.1")]] constexpr uint32_t BranchTarget(uint32_t offset, uint32_t immediate) noexcept
{
    return offset + 4 + static_cast<uint32_t>(static_cast<int32_t>(static_cast<int16_t>(immediate & 0xFFFFU)) * 4);
}

// A typed source or result: f f32, h f16, d f64, u u32, i i32, U u64, I i64.
constexpr bool IsFloat(char type) noexcept
{
    return type == 'f' || type == 'h' || type == 'd';
}

constexpr bool Is64(char type) noexcept
{
    return type == 'd' || type == 'U' || type == 'I';
}

std::string_view HlslType(char type) noexcept
{
    switch (type)
    {
    case 'f':
    case 'h':
        return "float";
    case 'd':
        return "double";
    case 'i':
        return "int";
    case 'U':
        return "uint64_t";
    case 'I':
        return "int64_t";
    default:
        return "uint";
    }
}

// How inline constants read for operands of these types.
Width OperandWidth(std::string_view types) noexcept
{
    if (types.find('d') != std::string_view::npos)
    {
        return Width::F64;
    }
    if (types.find('h') != std::string_view::npos)
    {
        return Width::F16;
    }
    if (types.find('U') != std::string_view::npos || types.find('I') != std::string_view::npos)
    {
        return Width::B64;
    }
    return Width::B32;
}

// The dwords a DS access of _b64, _b96 or _b128 moves.
uint32_t Dwords(std::string_view name) noexcept
{
    if (name.ends_with("b128"))
    {
        return 4;
    }
    return name.ends_with("b96") ? 3 : 2;
}

struct ValuOp
{
    std::string_view Types;      // Sources, '>', result: "ff>f".
    std::string_view Expression; // $0..$2 sources, $D the old destination, $K the literal.
};

const std::unordered_map<std::string_view, ValuOp>& ValuOps()
{
    // NOLINTBEGIN(modernize-use-designated-initializers): a table.
    static const std::unordered_map<std::string_view, ValuOp> kOps{
        {"v_mov_b32", {"u>u", "$0"}},
        {"v_add_f32", {"ff>f", "$0 + $1"}},
        {"v_sub_f32", {"ff>f", "$0 - $1"}},
        {"v_subrev_f32", {"ff>f", "$1 - $0"}},
        {"v_mul_f32", {"ff>f", "$0 * $1"}},
        {"v_mul_legacy_f32", {"ff>f", "LegacyMul($0, $1)"}},
        {"v_min_f32", {"ff>f", "min($0, $1)"}},
        {"v_max_f32", {"ff>f", "max($0, $1)"}},
        {"v_fma_f32", {"fff>f", "mad($0, $1, $2)"}},
        {"v_mad_f32", {"fff>f", "mad($0, $1, $2)"}},
        {"v_fma_legacy_f32", {"fff>f", "LegacyMul($0, $1) + $2"}},
        {"v_mad_legacy_f32", {"fff>f", "LegacyMul($0, $1) + $2"}},
        {"v_fmac_f32", {"ff>f", "mad($0, $1, $D)"}},
        {"v_mac_f32", {"ff>f", "mad($0, $1, $D)"}},
        {"v_mac_legacy_f32", {"ff>f", "LegacyMul($0, $1) + $D"}},
        {"v_fmac_legacy_f32", {"ff>f", "LegacyMul($0, $1) + $D"}},
        {"v_fmaak_f32", {"ff>f", "mad($0, $1, $K)"}},
        {"v_madak_f32", {"ff>f", "mad($0, $1, $K)"}},
        {"v_fmamk_f32", {"ff>f", "mad($0, $K, $1)"}},
        {"v_madmk_f32", {"ff>f", "mad($0, $K, $1)"}},
        {"v_min3_f32", {"fff>f", "min(min($0, $1), $2)"}},
        {"v_max3_f32", {"fff>f", "max(max($0, $1), $2)"}},
        {"v_med3_f32", {"fff>f", "Med3($0, $1, $2)"}},
        {"v_rcp_f32", {"f>f", "1.0f / $0"}},
        {"v_rcp_iflag_f32", {"f>f", "1.0f / $0"}},
        {"v_rsq_f32", {"f>f", "rsqrt($0)"}},
        {"v_sqrt_f32", {"f>f", "sqrt($0)"}},
        {"v_exp_f32", {"f>f", "exp2($0)"}},
        {"v_log_f32", {"f>f", "log2($0)"}},
        {"v_sin_f32", {"f>f", "sin($0 * 6.28318530718f)"}},
        {"v_cos_f32", {"f>f", "cos($0 * 6.28318530718f)"}},
        {"v_fract_f32", {"f>f", "frac($0)"}},
        {"v_floor_f32", {"f>f", "floor($0)"}},
        {"v_ceil_f32", {"f>f", "ceil($0)"}},
        {"v_trunc_f32", {"f>f", "trunc($0)"}},
        {"v_rndne_f32", {"f>f", "round($0)"}},
        {"v_ldexp_f32", {"fi>f", "$0 * exp2(float($1))"}},
        {"v_cubeid_f32", {"fff>f", "CubeId($0, $1, $2)"}},
        {"v_cubesc_f32", {"fff>f", "CubeSc($0, $1, $2)"}},
        {"v_cubetc_f32", {"fff>f", "CubeTc($0, $1, $2)"}},
        {"v_cubema_f32", {"fff>f", "CubeMa($0, $1, $2)"}},
        {"v_cvt_f32_u32", {"u>f", "float($0)"}},
        {"v_cvt_f32_i32", {"i>f", "float($0)"}},
        {"v_cvt_u32_f32", {"f>u", "CvtU32($0)"}},
        {"v_cvt_i32_f32", {"f>i", "CvtI32($0)"}},
        {"v_cvt_flr_i32_f32", {"f>i", "CvtI32(floor($0))"}},
        {"v_cvt_rpi_i32_f32", {"f>i", "CvtI32(floor($0 + 0.5f))"}},
        {"v_cvt_f32_ubyte0", {"u>f", "float($0 & 0xFFu)"}},
        {"v_cvt_f32_ubyte1", {"u>f", "float(($0 >> 8) & 0xFFu)"}},
        {"v_cvt_f32_ubyte2", {"u>f", "float(($0 >> 16) & 0xFFu)"}},
        {"v_cvt_f32_ubyte3", {"u>f", "float($0 >> 24)"}},
        {"v_cvt_f16_f32", {"f>h", "$0"}},
        {"v_cvt_f32_f16", {"h>f", "$0"}},
        {"v_cvt_f32_f64", {"d>f", "float($0)"}},
        {"v_cvt_f64_f32", {"f>d", "double($0)"}},
        {"v_cvt_f64_i32", {"i>d", "double($0)"}},
        {"v_cvt_f64_u32", {"u>d", "double($0)"}},
        {"v_cvt_i32_f64", {"d>i", "CvtI32D($0)"}},
        {"v_cvt_u32_f64", {"d>u", "CvtU32D($0)"}},
        {"v_cvt_pkrtz_f16_f32", {"ff>u", "ToH($0) | (ToH($1) << 16)"}},
        {"v_cvt_pknorm_u16_f32",
         {"ff>u", "uint(round(saturate($0) * 65535.0f)) | (uint(round(saturate($1) * 65535.0f)) << 16)"}},
        {"v_cvt_pk_u8_f32", {"fuu>u", "PkU8($0, $1, $2)"}},
        {"v_pack_b32_f16", {"hh>u", "ToH($0) | (ToH($1) << 16)"}},
        {"v_add_f16", {"hh>h", "$0 + $1"}},
        {"v_sub_f16", {"hh>h", "$0 - $1"}},
        {"v_subrev_f16", {"hh>h", "$1 - $0"}},
        {"v_mul_f16", {"hh>h", "$0 * $1"}},
        {"v_min_f16", {"hh>h", "min($0, $1)"}},
        {"v_max_f16", {"hh>h", "max($0, $1)"}},
        {"v_fma_f16", {"hhh>h", "mad($0, $1, $2)"}},
        {"v_fmac_f16", {"hh>h", "mad($0, $1, $D)"}},
        {"v_rcp_f16", {"h>h", "1.0f / $0"}},
        {"v_sqrt_f16", {"h>h", "sqrt($0)"}},
        {"v_rsq_f16", {"h>h", "rsqrt($0)"}},
        {"v_exp_f16", {"h>h", "exp2($0)"}},
        {"v_log_f16", {"h>h", "log2($0)"}},
        {"v_sin_f16", {"h>h", "sin($0 * 6.28318530718f)"}},
        {"v_cos_f16", {"h>h", "cos($0 * 6.28318530718f)"}},
        {"v_fract_f16", {"h>h", "frac($0)"}},
        {"v_floor_f16", {"h>h", "floor($0)"}},
        {"v_ceil_f16", {"h>h", "ceil($0)"}},
        {"v_trunc_f16", {"h>h", "trunc($0)"}},
        {"v_rndne_f16", {"h>h", "round($0)"}},
        {"v_add_f64", {"dd>d", "$0 + $1"}},
        {"v_mul_f64", {"dd>d", "$0 * $1"}},
        {"v_fma_f64", {"ddd>d", "fma($0, $1, $2)"}},
        {"v_min_f64", {"dd>d", "min($0, $1)"}},
        {"v_max_f64", {"dd>d", "max($0, $1)"}},
        {"v_add_nc_u32", {"uu>u", "$0 + $1"}},
        {"v_sub_nc_u32", {"uu>u", "$0 - $1"}},
        {"v_subrev_nc_u32", {"uu>u", "$1 - $0"}},
        {"v_add_nc_u16", {"uu>u", "($0 + $1) & 0xFFFFu"}},
        {"v_sub_nc_u16", {"uu>u", "($0 - $1) & 0xFFFFu"}},
        {"v_mul_lo_u16", {"uu>u", "($0 * $1) & 0xFFFFu"}},
        {"v_lshlrev_b16", {"uu>u", "(($1 & 0xFFFFu) << ($0 & 15u)) & 0xFFFFu"}},
        {"v_lshrrev_b16", {"uu>u", "($1 & 0xFFFFu) >> ($0 & 15u)"}},
        {"v_and_b32", {"uu>u", "$0 & $1"}},
        {"v_or_b32", {"uu>u", "$0 | $1"}},
        {"v_xor_b32", {"uu>u", "$0 ^ $1"}},
        {"v_xnor_b32", {"uu>u", "~($0 ^ $1)"}},
        {"v_not_b32", {"u>u", "~$0"}},
        {"v_bfrev_b32", {"u>u", "reversebits($0)"}},
        {"v_ffbl_b32", {"u>u", "firstbitlow($0)"}},
        {"v_ffbh_u32", {"u>u", "Ffbh($0)"}},
        {"v_ffbh_i32", {"i>u", "FfbhI($0)"}},
        {"v_lshlrev_b32", {"uu>u", "$1 << ($0 & 31u)"}},
        {"v_lshrrev_b32", {"uu>u", "$1 >> ($0 & 31u)"}},
        {"v_ashrrev_i32", {"ui>i", "$1 >> ($0 & 31u)"}},
        {"v_lshlrev_b64", {"uU>U", "$1 << ($0 & 63u)"}},
        {"v_lshrrev_b64", {"uU>U", "$1 >> ($0 & 63u)"}},
        {"v_ashrrev_i64", {"uI>I", "$1 >> ($0 & 63u)"}},
        {"v_mul_lo_u32", {"uu>u", "$0 * $1"}},
        {"v_mul_hi_u32", {"uu>u", "uint((uint64_t($0) * uint64_t($1)) >> 32)"}},
        {"v_mul_hi_i32", {"ii>u", "uint(uint64_t(int64_t($0) * int64_t($1)) >> 32)"}},
        {"v_mul_u32_u24", {"uu>u", "($0 & 0xFFFFFFu) * ($1 & 0xFFFFFFu)"}},
        {"v_mul_hi_u32_u24", {"uu>u", "uint((uint64_t($0 & 0xFFFFFFu) * uint64_t($1 & 0xFFFFFFu)) >> 32)"}},
        {"v_mul_i32_i24", {"uu>i", "Sext24($0) * Sext24($1)"}},
        {"v_mad_u32_u24", {"uuu>u", "($0 & 0xFFFFFFu) * ($1 & 0xFFFFFFu) + $2"}},
        {"v_mad_i32_i24", {"uui>i", "Sext24($0) * Sext24($1) + $2"}},
        {"v_min_u32", {"uu>u", "min($0, $1)"}},
        {"v_max_u32", {"uu>u", "max($0, $1)"}},
        {"v_min_i32", {"ii>i", "min($0, $1)"}},
        {"v_max_i32", {"ii>i", "max($0, $1)"}},
        {"v_min3_u32", {"uuu>u", "min(min($0, $1), $2)"}},
        {"v_max3_u32", {"uuu>u", "max(max($0, $1), $2)"}},
        {"v_med3_u32", {"uuu>u", "Med3U($0, $1, $2)"}},
        {"v_min3_i32", {"iii>i", "min(min($0, $1), $2)"}},
        {"v_max3_i32", {"iii>i", "max(max($0, $1), $2)"}},
        {"v_med3_i32", {"iii>i", "Med3I($0, $1, $2)"}},
        {"v_bfe_u32", {"uuu>u", "Bfe($0, $1, $2)"}},
        {"v_bfe_i32", {"uuu>i", "BfeI($0, $1, $2)"}},
        {"v_bfi_b32", {"uuu>u", "($0 & $1) | (~$0 & $2)"}},
        {"v_bfm_b32", {"uu>u", "((1u << ($0 & 31u)) - 1u) << ($1 & 31u)"}},
        {"v_lshl_add_u32", {"uuu>u", "($0 << ($1 & 31u)) + $2"}},
        {"v_add_lshl_u32", {"uuu>u", "($0 + $1) << ($2 & 31u)"}},
        {"v_lshl_or_b32", {"uuu>u", "($0 << ($1 & 31u)) | $2"}},
        {"v_and_or_b32", {"uuu>u", "($0 & $1) | $2"}},
        {"v_or3_b32", {"uuu>u", "$0 | $1 | $2"}},
        {"v_xor3_b32", {"uuu>u", "$0 ^ $1 ^ $2"}},
        {"v_add3_u32", {"uuu>u", "$0 + $1 + $2"}},
        {"v_xad_u32", {"uuu>u", "($0 ^ $1) + $2"}},
        {"v_alignbit_b32", {"uuu>u", "uint(U64($1, $0) >> ($2 & 31u))"}},
        {"v_alignbyte_b32", {"uuu>u", "uint(U64($1, $0) >> (($2 & 3u) * 8u))"}},
        {"v_perm_b32", {"uuu>u", "Perm($0, $1, $2)"}},
        {"v_bcnt_u32_b32", {"uu>u", "countbits($0) + $1"}},
        {"v_mbcnt_lo_u32_b32", {"uu>u", "countbits($0 & (g_lane >= 32u ? 0xFFFFFFFFu : ((1u << g_lane) - 1u))) + $1"}},
        {"v_mbcnt_hi_u32_b32", {"uu>u", "countbits($0 & (g_lane <= 32u ? 0u : ((1u << (g_lane - 32u)) - 1u))) + $1"}},
    };
    // NOLINTEND(modernize-use-designated-initializers)
    return kOps;
}

// "v_cmp_lt_f32" and the like: the comparison, its source type, and whether it writes EXEC.
struct Compare
{
    std::string Expression; // Of a and b.
    char Type = 'f';
    bool Exec = false;
    bool Low16 = false; // 16-bit integers: the low halves.
};

std::optional<Compare> ParseCompare(std::string_view name)
{
    Compare compare;
    if (name.starts_with("v_cmpx_"))
    {
        compare.Exec = true;
        name.remove_prefix(7);
    }
    else if (name.starts_with("v_cmp_"))
    {
        name.remove_prefix(6);
    }
    else
    {
        return std::nullopt;
    }
    const size_t split = name.rfind('_');
    if (split == std::string_view::npos)
    {
        return std::nullopt;
    }
    const std::string_view op = name.substr(0, split);
    const std::string_view type = name.substr(split + 1);
    static const std::map<std::string_view, char> kTypes{{"f32", 'f'}, {"f16", 'h'}, {"f64", 'd'},
                                                         {"u32", 'u'}, {"i32", 'i'}, {"u64", 'U'},
                                                         {"i64", 'I'}, {"u16", 'u'}, {"i16", 'i'}};
    const auto typeFound = kTypes.find(type);
    if (typeFound == kTypes.end())
    {
        return std::nullopt;
    }
    compare.Type = typeFound->second;
    if (op == "class")
    {
        if (compare.Type != 'h' && compare.Type != 'f')
        {
            return std::nullopt;
        }
        compare.Expression = compare.Type == 'h' ? "ClassH(ra, rb)" : "ClassF(ra, rb)";
        return compare;
    }
    static const std::map<std::string_view, std::string_view> kOps{{"f", "false"},
                                                                   {"lt", "a < b"},
                                                                   {"eq", "a == b"},
                                                                   {"le", "a <= b"},
                                                                   {"gt", "a > b"},
                                                                   {"lg", "(a < b || a > b)"},
                                                                   {"ne", "a != b"},
                                                                   {"ge", "a >= b"},
                                                                   {"o", "(a == a && b == b)"},
                                                                   {"u", "(a != a || b != b)"},
                                                                   {"nge", "!(a >= b)"},
                                                                   {"nlg", "!(a < b || a > b)"},
                                                                   {"ngt", "!(a > b)"},
                                                                   {"nle", "!(a <= b)"},
                                                                   {"neq", "!(a == b)"},
                                                                   {"nlt", "!(a < b)"},
                                                                   {"tru", "true"},
                                                                   {"t", "true"}};
    const auto opFound = kOps.find(op);
    if (opFound == kOps.end())
    {
        return std::nullopt;
    }
    compare.Expression = opFound->second;
    compare.Low16 = type == "u16" || type == "i16";
    return compare;
}

// A VALU instruction's operands, whatever its encoding.
struct ValuForm
{
    std::array<std::string, 3> Sources;     // Raw 32-bit values (the low word of 64-bit ones).
    std::array<std::string, 3> HighSources; // High words of 64-bit sources.
    std::array<uint32_t, 3> Codes{};        // Operand codes, for 64-bit sources.
    std::array<bool, 3> Abs{};
    std::array<bool, 3> Neg{};
    uint32_t Opsel = 0;
    bool Clamp = false;
    uint32_t Omod = 0;
    uint32_t Vdst = 0;                                    // Or the scalar destination of VOP3 compares and readlane.
    std::optional<uint32_t> Sdst;                         // VOP3b's carry out, VOPC SDWA's mask.
    std::string Guard;                                    // Extra lanes that don't write (DPP).
    std::optional<std::pair<uint32_t, uint32_t>> SdwaDst; // dst_sel, dst_unused.
    bool Vop3 = false;
    bool Vop2 = false;
    uint32_t Count = 0;
};

class Translator
{
public:
    Translator(const Rdna2TranslateOptions& options, std::vector<Decoded> program, bool wave64)
        : m_options(options)
        , m_program(std::move(program))
        , m_wave64(wave64)
    {
    }

    HlslShader Run();

private:
    void Line(std::string_view text)
    {
        m_body.append(m_indent, ' ');
        m_body.append(text);
        m_body.push_back('\n');
    }
    void Unsupported(std::string_view what)
    {
        m_unsupported.emplace(what);
        Line(std::format("// unsupported: {}", what));
    }

    std::string Sgpr(uint32_t index)
    {
        auto name = std::format("s{}", index);
        m_sgprs.insert(index);
        return name;
    }
    std::string Vgpr(uint32_t index)
    {
        m_vgprs.insert(index & 0xFF);
        return std::format("v{}", index & 0xFF);
    }
    std::optional<std::string> ScalarName(uint32_t code);
    std::string Source(uint32_t code, Width width);
    std::pair<std::string, std::string> Source64(uint32_t code, Width width);
    std::pair<std::string, std::string> Mask(uint32_t code);
    void WriteScalar(uint32_t code, const std::string& value);
    void WriteScalar64(uint32_t code, const std::string& value);
    void WriteMask(uint32_t code, const std::string& condition);
    void WriteVector(uint32_t index, const std::string& value, const std::string& guard = {});
    void RefreshActive() { Line("act = LaneBit(exec_lo, exec_hi);"); }

    [[nodiscard]] std::optional<uint32_t> Literal() const noexcept;
    [[nodiscard]] std::string LiteralText() const;

    // One instruction; returns the next block offset if it ends the block.
    std::optional<uint32_t> Emit(const Decoded& decoded, uint32_t next);
    std::optional<uint32_t> EmitSopp(const Decoded& decoded, uint32_t next);
    void EmitSop1(const Decoded& decoded, uint32_t next, std::optional<uint32_t>& jump);
    void EmitSop2(const Decoded& decoded);
    void EmitSopk(const Decoded& decoded, uint32_t next, std::optional<uint32_t>& jump);
    void EmitSopc(const Decoded& decoded);
    void EmitValu(const Decoded& decoded);
    void EmitVop3p(const Decoded& decoded);
    void EmitVintrp(const Decoded& decoded);
    void EmitExport(const Decoded& decoded);
    void EmitDs(const Decoded& decoded);
    void EmitSmem(const Decoded& decoded);
    void EmitMubuf(const Decoded& decoded);
    void EmitMtbuf(const Decoded& decoded);
    void EmitGlobal(const Decoded& decoded);
    // A buffer or global operation `op` at `a` (a uint64_t in scope), its dword `i` in range where `inRange(i)`.
    void EmitVectorMemory(std::string_view op, uint32_t data, uint32_t vdst, bool returns,
                          const std::function<std::string(uint32_t)>& inRange);
    bool EmitValuSpecial(std::string_view name, const ValuForm& form);
    void EmitValuOp(std::string_view name, const ValuOp& op, const ValuForm& form);
    void EmitCompare(const Compare& compare, const ValuForm& form);
    static std::string TypedSource(const ValuForm& form, size_t index, char type);

    Rdna2TranslateOptions m_options;
    std::vector<Decoded> m_program;
    const Decoded* m_current = nullptr;
    bool m_wave64 = false;
    bool m_usesLds = false;
    bool m_usesMemory = false;
    std::string m_body;
    size_t m_indent = 0;
    std::set<std::string> m_unsupported;
    std::set<uint32_t> m_sgprs;
    std::set<uint32_t> m_vgprs;
    std::set<uint32_t> m_leaders;
};

std::optional<uint32_t> Translator::Literal() const noexcept
{
    const auto words = m_current->Instruction.Words;
    const auto opcode = FindRdna2Opcode(m_current->Instruction.Encoding, m_current->Instruction.Opcode);
    const bool fixed = opcode && opcode->Literal;
    // The literal is the last dword of an instruction that has one beyond its encoding's words.
    size_t base = 1;
    switch (m_current->Instruction.Encoding)
    {
    case Rdna2Encoding::Vop3:
    case Rdna2Encoding::Vop3p:
        base = 2;
        break;
    default:
        break;
    }
    if (words.size() > base || fixed)
    {
        return words.back();
    }
    return std::nullopt;
}

std::string Translator::LiteralText() const
{
    return std::format("{:#x}u", Literal().value_or(0));
}

std::optional<std::string> Translator::ScalarName(uint32_t code)
{
    if (code < kSgprCount)
    {
        return Sgpr(code);
    }
    switch (code)
    {
    case kVccLo:
        return "vcc_lo";
    case kVccHi:
        return "vcc_hi";
    case kM0:
        return "m0";
    case kExecLo:
        return "exec_lo";
    case kExecHi:
        return "exec_hi";
    default:
        return std::nullopt;
    }
}

std::string Translator::Source(uint32_t code, Width width)
{
    if (code >= kFirstVgpr)
    {
        return Vgpr(code - kFirstVgpr);
    }
    if (auto name = ScalarName(code))
    {
        return *name;
    }
    constexpr uint32_t kZero = 128;
    constexpr uint32_t kLargestPositive = 192;
    constexpr uint32_t kLargestNegative = 208;
    if (code == kNull)
    {
        return "0u";
    }
    if (code >= kZero && code <= kLargestPositive)
    {
        return std::format("{}u", code - kZero);
    }
    if (code > kLargestPositive && code <= kLargestNegative)
    {
        return std::format("{:#x}u", 0U - (code - kLargestPositive));
    }
    constexpr std::array<uint32_t, 9> kF32{0x3F00'0000, 0xBF00'0000, 0x3F80'0000, 0xBF80'0000, 0x4000'0000,
                                           0xC000'0000, 0x4080'0000, 0xC080'0000, 0x3E22'F983};
    constexpr std::array<uint32_t, 9> kF16{0x3800, 0xB800, 0x3C00, 0xBC00, 0x4000, 0xC000, 0x4400, 0xC400, 0x3118};
    constexpr std::array<uint32_t, 9> kF64{0x3FE0'0000, 0xBFE0'0000, 0x3FF0'0000, 0xBFF0'0000, 0x4000'0000,
                                           0xC000'0000, 0x4010'0000, 0xC010'0000, 0x3FC4'5F30};
    constexpr uint32_t kFirstFloat = 240;
    constexpr uint32_t kLastFloat = 248;
    if (code >= kFirstFloat && code <= kLastFloat)
    {
        const size_t index = code - kFirstFloat;
        const auto& table = width == Width::F16 ? kF16 : kF32;
        const auto& wide = width == Width::F64 ? kF64 : table;
        // A 64-bit float constant's low word is zero; this is its high word, which Source64 places.
        return std::format("{:#x}u", std::span(wide).subspan(index).front());
    }
    switch (code)
    {
    case 251:
        return "((vcc_lo | vcc_hi) == 0u ? 1u : 0u)";
    case 252:
        return "((exec_lo | exec_hi) == 0u ? 1u : 0u)";
    case 253:
        return "(scc ? 1u : 0u)";
    case kLiteral:
        return LiteralText();
    default:
        Unsupported(std::format("operand {}", code));
        return "0u";
    }
}

std::pair<std::string, std::string> Translator::Source64(uint32_t code, Width width)
{
    if (code >= kFirstVgpr)
    {
        return {Vgpr(code - kFirstVgpr), Vgpr(code - kFirstVgpr + 1)};
    }
    if (code < kSgprCount - 1 || code == kVccLo || code == kExecLo)
    {
        return {*ScalarName(code), *ScalarName(code + 1)};
    }
    constexpr uint32_t kFirstFloat = 240;
    constexpr uint32_t kLastFloat = 248;
    constexpr uint32_t kLargestPositive = 192;
    constexpr uint32_t kLargestNegative = 208;
    if (code >= kFirstFloat && code <= kLastFloat)
    {
        if (width == Width::F64)
        {
            return {"0u", Source(code, Width::F64)};
        }
        return {Source(code, Width::B32), "0u"};
    }
    if (code > kLargestPositive && code <= kLargestNegative)
    {
        return {Source(code, width), "0xffffffffu"};
    }
    if (code == kLiteral && width == Width::F64)
    {
        return {"0u", LiteralText()};
    }
    return {Source(code, width), "0u"};
}

std::pair<std::string, std::string> Translator::Mask(uint32_t code)
{
    if (m_wave64)
    {
        return Source64(code, Width::B64);
    }
    return {Source(code, Width::B32), "0u"};
}

void Translator::WriteScalar(uint32_t code, const std::string& value)
{
    if (code == kNull)
    {
        return;
    }
    const auto name = ScalarName(code);
    if (!name)
    {
        Unsupported(std::format("scalar destination {}", code));
        return;
    }
    Line(std::format("{} = {};", *name, value));
    if (code == kExecLo || code == kExecHi)
    {
        RefreshActive();
    }
}

void Translator::WriteScalar64(uint32_t code, const std::string& value)
{
    if (code == kNull)
    {
        return;
    }
    const auto lo = ScalarName(code);
    const auto hi = ScalarName(code + 1);
    if (!lo || !hi || (code >= kSgprCount && code != kVccLo && code != kExecLo))
    {
        Unsupported(std::format("scalar destination {}", code));
        return;
    }
    Line(std::format("{{ uint64_t t = {}; {} = Lo(t); {} = Hi(t); }}", value, *lo, *hi));
    if (code == kExecLo)
    {
        RefreshActive();
    }
}

void Translator::WriteMask(uint32_t code, const std::string& condition)
{
    const auto lo = ScalarName(code);
    // A wave64 mask fills a register pair.
    const auto hi = m_wave64 ? ScalarName(code + 1) : lo;
    if (code == kNull)
    {
        return;
    }
    if (!lo || !hi)
    {
        Unsupported(std::format("mask destination {}", code));
        return;
    }
    if (m_wave64)
    {
        Line(std::format("{{ uint2 m = Ballot({}); {} = m.x; {} = m.y; }}", condition, *lo, *hi));
    }
    else
    {
        Line(std::format("{} = Ballot({}).x;", *lo, condition));
    }
    if (code == kExecLo)
    {
        RefreshActive();
    }
}

void Translator::WriteVector(uint32_t index, const std::string& value, const std::string& guard)
{
    const auto name = Vgpr(index);
    Line(std::format("{} = (act{}) ? ({}) : {};", name, guard, value, name));
}

std::string Translator::TypedSource(const ValuForm& form, size_t index, char type)
{
    std::string raw = form.Sources.at(index);
    const bool hiHalf = ((form.Opsel >> index) & 1U) != 0;
    switch (type)
    {
    case 'f':
        if (form.Abs.at(index))
        {
            raw = std::format("({} & 0x7fffffffu)", raw);
        }
        if (form.Neg.at(index))
        {
            raw = std::format("({} ^ 0x80000000u)", raw);
        }
        return std::format("asfloat({})", raw);
    case 'h':
        if (hiHalf)
        {
            raw = std::format("({} >> 16)", raw);
        }
        if (form.Abs.at(index))
        {
            raw = std::format("({} & 0x7fffu)", raw);
        }
        if (form.Neg.at(index))
        {
            raw = std::format("({} ^ 0x8000u)", raw);
        }
        return std::format("H({})", raw);
    case 'd':
    {
        std::string high = form.HighSources.at(index);
        if (form.Abs.at(index))
        {
            high = std::format("({} & 0x7fffffffu)", high);
        }
        if (form.Neg.at(index))
        {
            high = std::format("({} ^ 0x80000000u)", high);
        }
        return std::format("D64({}, {})", raw, high);
    }
    case 'i':
        return std::format("int({})", raw);
    case 'U':
        return std::format("U64({}, {})", raw, form.HighSources.at(index));
    case 'I':
        return std::format("int64_t(U64({}, {}))", raw, form.HighSources.at(index));
    default:
        return raw;
    }
}

void Translator::EmitValuOp(std::string_view name, const ValuOp& op, const ValuForm& form)
{
    const auto arrow = op.Types.find('>');
    const std::string_view sources = op.Types.substr(0, arrow);
    const char result = op.Types.at(arrow + 1);
    std::string expression(op.Expression);
    for (size_t index = 0; index < sources.size(); ++index)
    {
        const auto token = std::format("${}", index);
        const auto typed = std::format("({})", TypedSource(form, index, sources.at(index)));
        for (size_t at = expression.find(token); at != std::string::npos;
             at = expression.find(token, at + typed.size()))
        {
            expression.replace(at, token.size(), typed);
        }
    }
    const auto replaceAll = [&expression](std::string_view token, const std::string& value)
    {
        for (size_t at = expression.find(token); at != std::string::npos;
             at = expression.find(token, at + value.size()))
        {
            expression.replace(at, token.size(), value);
        }
    };
    const auto vdst = Vgpr(form.Vdst);
    switch (result)
    {
    case 'f':
        replaceAll("$D", std::format("asfloat({})", vdst));
        replaceAll("$K", std::format("asfloat({})", LiteralText()));
        break;
    case 'h':
        replaceAll("$D", std::format("H({})", vdst));
        replaceAll("$K", std::format("H({})", LiteralText()));
        break;
    default:
        replaceAll("$D", vdst);
        replaceAll("$K", LiteralText());
        break;
    }
    if (IsFloat(result))
    {
        // The factor first: HLSL reads "(float(x)) * 2.0f" as a cast of "*2.0f".
        constexpr std::array<std::string_view, 4> kOmod{"", "2.0f * ", "4.0f * ", "0.5f * "};
        if (form.Omod != 0)
        {
            expression = std::format("{}({})", std::span(kOmod).subspan(form.Omod).front(), expression);
        }
        if (form.Clamp)
        {
            expression = std::format("saturate({})", expression);
        }
    }
    std::string value;
    switch (result)
    {
    case 'f':
        value = std::format("asuint(float({}))", expression);
        break;
    case 'h':
        // 16-bit results go to one half and keep the other.
        value = ((form.Opsel >> 3) & 1U) != 0 ? std::format("({} & 0xFFFFu) | (ToH({}) << 16)", vdst, expression)
                                              : std::format("({} & 0xFFFF0000u) | ToH({})", vdst, expression);
        break;
    case 'd':
        Line(std::format("{{ double r = {}; uint lo; uint hi; asuint(r, lo, hi); {} = (act{}) ? lo : {}; {} = "
                         "(act{}) ? hi : {}; }}",
                         expression, vdst, form.Guard, vdst, Vgpr(form.Vdst + 1), form.Guard, Vgpr(form.Vdst + 1)));
        return;
    case 'U':
    case 'I':
        Line(std::format("{{ uint64_t r = uint64_t({}); {} = (act{}) ? Lo(r) : {}; {} = (act{}) ? Hi(r) : {}; }}",
                         expression, vdst, form.Guard, vdst, Vgpr(form.Vdst + 1), form.Guard, Vgpr(form.Vdst + 1)));
        return;
    default:
        value = std::format("uint({})", expression);
        break;
    }
    if (form.SdwaDst)
    {
        value = std::format("SdwaDst({}, {}, {}u, {}u)", value, vdst, form.SdwaDst->first, form.SdwaDst->second);
    }
    std::ignore = name;
    WriteVector(form.Vdst, value, form.Guard);
}

void Translator::EmitCompare(const Compare& compare, const ValuForm& form)
{
    const char type = compare.Type;
    const std::string a = TypedSource(form, 0, type);
    const std::string b = (compare.Expression.find("ClassF") != std::string::npos ||
                           compare.Expression.find("ClassH") != std::string::npos)
                              ? form.Sources.at(1)
                              : TypedSource(form, 1, type);
    std::string expression = compare.Expression;
    std::string declare;
    if (compare.Expression.starts_with("Class"))
    {
        const std::string raw =
            ((form.Opsel & 1U) != 0) ? std::format("({} >> 16)", form.Sources.at(0)) : form.Sources.at(0);
        declare = std::format("uint ra = {}; uint rb = {};", raw, b);
    }
    else
    {
        const std::string_view typeName = HlslType(type);
        declare = std::format("{} a = {}; {} b = {};", typeName, a, typeName, b);
        if (compare.Low16)
        {
            declare = type == 'i' ? std::format("int a = int({} << 16) >> 16; int b = int({} << 16) >> 16;",
                                                form.Sources.at(0), form.Sources.at(1))
                                  : std::format("uint a = {} & 0xFFFFu; uint b = {} & 0xFFFFu;", form.Sources.at(0),
                                                form.Sources.at(1));
        }
    }
    Line(std::format("{{ {}", declare));
    m_indent += 4;
    const std::string condition = std::format("act && ({})", expression);
    if (compare.Exec)
    {
        WriteMask(kExecLo, condition);
    }
    else
    {
        WriteMask(form.Sdst.value_or(kVccLo), condition);
    }
    m_indent -= 4;
    Line("}");
}

bool Translator::EmitValuSpecial(std::string_view name, const ValuForm& form)
{
    const uint32_t width = m_wave64 ? 64 : 32;
    if (name == "v_nop" || name == "v_pipeflush")
    {
        return true;
    }
    if (name == "v_cndmask_b32")
    {
        const auto [lo, hi] =
            form.Vop3 ? Mask(form.Codes.at(2)) : std::pair<std::string, std::string>{"vcc_lo", "vcc_hi"};
        const std::string a = form.Abs.at(0) || form.Neg.at(0) ? std::format("asuint({})", TypedSource(form, 0, 'f'))
                                                               : form.Sources.at(0);
        const std::string b = form.Abs.at(1) || form.Neg.at(1) ? std::format("asuint({})", TypedSource(form, 1, 'f'))
                                                               : form.Sources.at(1);
        WriteVector(form.Vdst, std::format("LaneBit({}, {}) ? {} : {}", lo, hi, b, a), form.Guard);
        return true;
    }
    if (name == "v_readfirstlane_b32")
    {
        WriteScalar(form.Vdst, std::format("ReadLane({}, FirstLane(exec_lo, exec_hi))", form.Sources.at(0)));
        return true;
    }
    if (name == "v_readlane_b32")
    {
        WriteScalar(form.Vdst, std::format("ReadLane({}, {})", form.Sources.at(0), form.Sources.at(1)));
        return true;
    }
    if (name == "v_writelane_b32")
    {
        const auto vdst = Vgpr(form.Vdst);
        Line(std::format("{} = (g_lane == ({} & {}u)) ? {} : {};", vdst, form.Sources.at(1), width - 1,
                         form.Sources.at(0), vdst));
        return true;
    }
    if (name == "v_swap_b32")
    {
        const auto a = Vgpr(form.Vdst);
        const auto b = form.Sources.at(0);
        Line(std::format("{{ uint t = {}; {} = act ? {} : {}; {} = act ? t : {}; }}", a, a, b, a, b, b));
        return true;
    }
    if (name == "v_permlanex16_b32" || name == "v_permlane16_b32")
    {
        const bool cross = name == "v_permlanex16_b32";
        Line(std::format("{{ uint r = g_lane & 15u; uint sel = ((r < 8u ? {} : {}) >> ((r & 7u) * 4u)) & 15u;",
                         form.Sources.at(1), form.Sources.at(2)));
        WriteVector(form.Vdst, std::format("ReadLane({}, ((g_lane >> 4){}) * 16u + sel)", form.Sources.at(0),
                                           cross ? " ^ 1u" : ""));
        Line("}");
        return true;
    }
    const bool carryIn = name.ends_with("_co_ci_u32");
    const bool carryOut = carryIn || name == "v_add_co_u32" || name == "v_sub_co_u32" || name == "v_subrev_co_u32";
    if (carryOut)
    {
        const uint32_t carryMask = form.Vop3 ? form.Codes.at(2) : kVccLo;
        const uint32_t carryDst = form.Sdst.value_or(kVccLo);
        const auto [lo, hi] = Mask(carryMask);
        const std::string cin = carryIn ? std::format("(LaneBit({}, {}) ? 1u : 0u)", lo, hi) : "0u";
        std::string a = form.Sources.at(0);
        std::string b = form.Sources.at(1);
        if (name.starts_with("v_subrev"))
        {
            std::swap(a, b);
        }
        const bool add = name.starts_with("v_add");
        Line(std::format("{{ uint a = {}; uint b = {}; uint c = {};", a, b, cin));
        m_indent += 4;
        if (add)
        {
            Line("uint64_t t = uint64_t(a) + uint64_t(b) + uint64_t(c); uint r = uint(t); bool co = (t >> 32) != 0;");
        }
        else
        {
            Line("uint r = a - b - c; bool co = uint64_t(b) + uint64_t(c) > uint64_t(a);");
        }
        WriteMask(carryDst, "act && co");
        WriteVector(form.Vdst, "r", form.Guard);
        m_indent -= 4;
        Line("}");
        return true;
    }
    return false;
}

void Translator::EmitValu(const Decoded& decoded)
{
    const auto& instruction = decoded.Instruction;
    const auto words = instruction.Words;
    const uint32_t first = words.front();
    ValuForm form;
    const std::string_view name = decoded.Name;
    const auto compare = ParseCompare(name);
    const auto op = ValuOps().find(name);
    // Sources read as 64-bit, so constants come out right.
    Width width = Width::B32;
    if (op != ValuOps().end())
    {
        const auto types = op->second.Types;
        width = OperandWidth(types);
    }
    else if (compare)
    {
        width = OperandWidth(std::string_view(&compare->Type, 1));
    }
    const auto source = [&](size_t index, uint32_t code)
    {
        form.Codes.at(index) = code;
        const bool wide =
            (op != ValuOps().end() && Is64(op->second.Types.at(index < op->second.Types.find('>') ? index : 0))) ||
            (compare && Is64(compare->Type));
        if (wide)
        {
            auto [lo, hi] = Source64(code, width);
            form.Sources.at(index) = lo;
            form.HighSources.at(index) = hi;
        }
        else
        {
            form.Sources.at(index) = Source(code, width);
        }
    };
    if (instruction.Encoding == Rdna2Encoding::Vop3)
    {
        const uint32_t second = words.subspan(1).front();
        form.Vop3 = true;
        form.Vdst = Bits(first, 0, 8);
        form.Clamp = Bits(first, 15, 1) != 0;
        form.Opsel = Bits(first, 11, 4);
        form.Omod = Bits(second, 27, 2);
        const bool sdstForm = name == "v_add_co_u32" || name == "v_sub_co_u32" || name == "v_subrev_co_u32" ||
                              name.ends_with("_co_ci_u32") || name.starts_with("v_div_scale") ||
                              name.starts_with("v_mad_u64") || name.starts_with("v_mad_i64");
        if (sdstForm)
        {
            form.Sdst = Bits(first, 8, 7);
        }
        else
        {
            for (size_t index = 0; index < 3; ++index)
            {
                form.Abs.at(index) = Bits(first, 8 + ToU32(index), 1) != 0;
            }
        }
        for (size_t index = 0; index < 3; ++index)
        {
            form.Neg.at(index) = Bits(second, 29 + ToU32(index), 1) != 0;
            source(index, Bits(second, ToU32(index) * 9, 9));
        }
        if (compare && !compare->Exec)
        {
            form.Sdst = form.Vdst;
        }
    }
    else
    {
        const uint32_t src0 = Bits(first, 0, 9);
        const bool vop2 = instruction.Encoding == Rdna2Encoding::Vop2;
        const bool vopc = instruction.Encoding == Rdna2Encoding::Vopc;
        form.Vop2 = vop2;
        form.Vdst = Bits(first, 17, 8);
        constexpr uint32_t kSdwa = 0xF9;
        constexpr uint32_t kDpp16 = 0xFA;
        constexpr uint32_t kDpp8 = 0xE9;
        constexpr uint32_t kDpp8Fetch = 0xEA;
        const uint32_t vsrc1 = Bits(first, 9, 8) + kFirstVgpr;
        if (src0 == kSdwa || src0 == kDpp16 || src0 == kDpp8 || src0 == kDpp8Fetch)
        {
            const uint32_t extension = words.subspan(1).front();
            const uint32_t real = Bits(extension, 0, 8);
            if (src0 == kSdwa)
            {
                const bool sgpr0 = Bits(extension, 23, 1) != 0;
                source(0, sgpr0 ? real : real + kFirstVgpr);
                form.Sources.at(0) = std::format("SdwaSel({}, {}u, {})", form.Sources.at(0), Bits(extension, 16, 3),
                                                 Bits(extension, 19, 1) != 0 ? "true" : "false");
                form.Neg.at(0) = Bits(extension, 20, 1) != 0;
                form.Abs.at(0) = Bits(extension, 21, 1) != 0;
                const bool sgpr1 = Bits(extension, 31, 1) != 0;
                if (vop2 || vopc)
                {
                    source(1, sgpr1 ? Bits(first, 9, 8) : vsrc1);
                    form.Sources.at(1) = std::format("SdwaSel({}, {}u, {})", form.Sources.at(1), Bits(extension, 24, 3),
                                                     Bits(extension, 27, 1) != 0 ? "true" : "false");
                    form.Neg.at(1) = Bits(extension, 28, 1) != 0;
                    form.Abs.at(1) = Bits(extension, 29, 1) != 0;
                }
                if (vopc)
                {
                    if (Bits(extension, 15, 1) != 0)
                    {
                        form.Sdst = Bits(extension, 8, 7);
                    }
                }
                else
                {
                    form.SdwaDst = std::pair(Bits(extension, 8, 3), Bits(extension, 11, 2));
                    form.Clamp = Bits(extension, 13, 1) != 0;
                    form.Omod = Bits(extension, 14, 2);
                }
            }
            else
            {
                source(0, real + kFirstVgpr);
                std::string lane;
                if (src0 == kDpp16)
                {
                    const uint32_t control = Bits(extension, 8, 9);
                    const uint32_t n = control & 15;
                    std::string valid = "true";
                    if (control <= 0xFF)
                    {
                        lane = std::format("(g_lane & ~3u) | (({}u >> ((g_lane & 3u) * 2u)) & 3u)", control);
                    }
                    else if (control > 0x100 && control <= 0x10F)
                    {
                        lane = std::format("g_lane + {}u", n);
                        valid = std::format("(g_lane & 15u) + {}u < 16u", n);
                    }
                    else if (control > 0x110 && control <= 0x11F)
                    {
                        lane = std::format("g_lane - {}u", n);
                        valid = std::format("(g_lane & 15u) >= {}u", n);
                    }
                    else if (control > 0x120 && control <= 0x12F)
                    {
                        lane = std::format("(g_lane & ~15u) | ((g_lane + {}u) & 15u)", n);
                    }
                    else if (control == 0x140)
                    {
                        lane = "(g_lane & ~15u) | (15u - (g_lane & 15u))";
                    }
                    else if (control == 0x141)
                    {
                        lane = "(g_lane & ~7u) | (7u - (g_lane & 7u))";
                    }
                    else if (control >= 0x150 && control <= 0x15F)
                    {
                        lane = std::format("(g_lane & ~15u) | {}u", n);
                    }
                    else if (control >= 0x160 && control <= 0x16F)
                    {
                        lane = std::format("(g_lane & ~15u) | ((g_lane & 15u) ^ {}u)", n);
                    }
                    else
                    {
                        Unsupported(std::format("{} (dpp control {:#x})", name, control));
                        lane = "g_lane";
                    }
                    const bool boundControl = Bits(extension, 19, 1) != 0;
                    form.Sources.at(0) = std::format("(({}) ? ReadLane({}, {}) : 0u)", valid, form.Sources.at(0), lane);
                    if (!boundControl && valid != "true")
                    {
                        form.Guard += std::format(" && ({})", valid);
                    }
                    form.Neg.at(0) = Bits(extension, 20, 1) != 0;
                    form.Abs.at(0) = Bits(extension, 21, 1) != 0;
                    form.Neg.at(1) = Bits(extension, 22, 1) != 0;
                    form.Abs.at(1) = Bits(extension, 23, 1) != 0;
                    const uint32_t rowMask = Bits(extension, 28, 4);
                    const uint32_t bankMask = Bits(extension, 24, 4);
                    if (rowMask != 15 || bankMask != 15)
                    {
                        form.Guard += std::format(" && ((({}u >> ((g_lane >> 4) & 3u)) & 1u) != 0u) && ((({}u >> "
                                                  "((g_lane >> 2) & 3u)) & 1u) != 0u)",
                                                  rowMask, bankMask);
                    }
                }
                else
                {
                    lane = std::format("(g_lane & ~7u) | (({}u >> ((g_lane & 7u) * 3u)) & 7u)", Bits(extension, 8, 24));
                    form.Sources.at(0) = std::format("ReadLane({}, {})", form.Sources.at(0), lane);
                }
                if (vop2 || vopc)
                {
                    source(1, vsrc1);
                }
            }
        }
        else
        {
            source(0, src0);
            if (vop2 || vopc)
            {
                source(1, vsrc1);
            }
        }
    }
    if (EmitValuSpecial(name, form))
    {
        return;
    }
    if (compare)
    {
        EmitCompare(*compare, form);
        return;
    }
    if (op == ValuOps().end())
    {
        Unsupported(name);
        return;
    }
    EmitValuOp(name, op->second, form);
}

void Translator::EmitVop3p(const Decoded& decoded)
{
    const auto words = decoded.Instruction.Words;
    const uint32_t first = words.front();
    const uint32_t second = words.subspan(1).front();
    const std::string_view name = decoded.Name;
    const uint32_t vdst = Bits(first, 0, 8);
    const uint32_t negHi = Bits(first, 8, 3);
    const uint32_t opsel = Bits(first, 11, 3);
    const uint32_t opselHi = Bits(second, 27, 2) | (Bits(first, 14, 1) << 2);
    const uint32_t neg = Bits(second, 29, 3);
    const bool clamp = Bits(first, 15, 1) != 0;
    std::array<std::string, 3> sources;
    for (size_t index = 0; index < 3; ++index)
    {
        sources.at(index) = Source(Bits(second, ToU32(index) * 9, 9), Width::F16);
    }
    const auto bit = [](uint32_t mask, size_t index) { return ((mask >> index) & 1U) != 0; };
    if (name.starts_with("v_fma_mix"))
    {
        std::array<std::string, 3> typed;
        for (size_t index = 0; index < 3; ++index)
        {
            // An f32 operand's inline constants are f32 ones.
            const std::string raw =
                bit(opselHi, index) ? sources.at(index) : Source(Bits(second, ToU32(index) * 9, 9), Width::B32);
            std::string value = bit(opselHi, index)
                                    ? std::format("H({})", bit(opsel, index) ? std::format("({} >> 16)", raw) : raw)
                                    : std::format("asfloat({})", raw);
            if (bit(negHi, index))
            {
                value = std::format("abs({})", value);
            }
            if (bit(neg, index))
            {
                value = std::format("-({})", value);
            }
            typed.at(index) = value;
        }
        std::string result = std::format("mad({}, {}, {})", typed.at(0), typed.at(1), typed.at(2));
        if (clamp)
        {
            result = std::format("saturate({})", result);
        }
        const auto dst = Vgpr(vdst);
        if (name == "v_fma_mix_f32")
        {
            WriteVector(vdst, std::format("asuint({})", result));
        }
        else if (name == "v_fma_mixlo_f16")
        {
            WriteVector(vdst, std::format("({} & 0xFFFF0000u) | ToH({})", dst, result));
        }
        else
        {
            WriteVector(vdst, std::format("({} & 0xFFFFu) | (ToH({}) << 16)", dst, result));
        }
        return;
    }
    static const std::map<std::string_view, std::pair<bool, std::string_view>> kPacked{
        {"v_pk_fma_f16", {true, "mad(a, b, c)"}},
        {"v_pk_add_f16", {true, "a + b"}},
        {"v_pk_mul_f16", {true, "a * b"}},
        {"v_pk_min_f16", {true, "min(a, b)"}},
        {"v_pk_max_f16", {true, "max(a, b)"}},
        {"v_pk_add_u16", {false, "a + b"}},
        {"v_pk_sub_u16", {false, "a - b"}},
        {"v_pk_mul_lo_u16", {false, "a * b"}},
        {"v_pk_lshlrev_b16", {false, "b << (a & 15u)"}},
        {"v_pk_lshrrev_b16", {false, "b >> (a & 15u)"}},
        {"v_pk_max_u16", {false, "max(a, b)"}},
        {"v_pk_min_u16", {false, "min(a, b)"}},
        {"v_pk_mad_u16", {false, "a * b + c"}}};
    const auto packed = kPacked.find(name);
    if (packed == kPacked.end())
    {
        Unsupported(name);
        return;
    }
    const bool isFloat = packed->second.first;
    std::array<std::string, 2> halves;
    for (size_t half = 0; half < 2; ++half)
    {
        const uint32_t select = half == 0 ? opsel : opselHi;
        const uint32_t negate = half == 0 ? neg : negHi;
        std::string declare;
        for (size_t index = 0; index < 3; ++index)
        {
            const std::string raw =
                std::format("(({} >> {}u) & 0xFFFFu)", sources.at(index), bit(select, index) ? 16 : 0);
            const char letter = std::string_view{"abc"}.at(index);
            if (isFloat)
            {
                declare += std::format("float {} = {}H({}); ", letter, bit(negate, index) ? "-" : "", raw);
            }
            else
            {
                declare += std::format("uint {} = {}; ", letter, raw);
            }
        }
        std::string expression(packed->second.second);
        if (isFloat)
        {
            expression = std::format("ToH({}({}))", clamp ? "saturate" : "", expression);
        }
        else
        {
            expression = std::format("(({}) & 0xFFFFu)", expression);
        }
        halves.at(half) = std::format("{}uint r = {};", declare, expression);
    }
    Line("{");
    m_indent += 4;
    Line("uint lo; uint hi;");
    Line(std::format("{{ {} lo = r; }}", halves.at(0)));
    Line(std::format("{{ {} hi = r; }}", halves.at(1)));
    WriteVector(vdst, "lo | (hi << 16)");
    m_indent -= 4;
    Line("}");
}

void Translator::EmitVintrp(const Decoded& decoded)
{
    const uint32_t word = decoded.Instruction.Words.front();
    const uint32_t channel = Bits(word, 8, 2);
    const uint32_t attribute = Bits(word, 10, 6);
    const uint32_t vdst = Bits(word, 18, 8);
    if (m_options.Stage != ShaderStage::Pixel || attribute >= kParams)
    {
        Unsupported(decoded.Name);
        return;
    }
    // v_interp_p1 and _p2 together interpolate an attribute; here the rasterizer has, so both give it.
    constexpr std::string_view kChannels = "xyzw";
    WriteVector(vdst, std::format("asuint(input.P{}.{})", attribute, kChannels.at(channel)));
}

void Translator::EmitExport(const Decoded& decoded)
{
    const auto words = decoded.Instruction.Words;
    const uint32_t first = words.front();
    const uint32_t second = words.subspan(1).front();
    const uint32_t enable = Bits(first, 0, 4);
    const uint32_t target = Bits(first, 4, 6);
    const bool compressed = Bits(first, 10, 1) != 0;
    std::array<std::string, 4> values;
    for (size_t index = 0; index < 4; ++index)
    {
        values.at(index) = Vgpr(Bits(second, ToU32(index) * 8, 8));
    }
    std::array<std::string, 4> components;
    std::array<bool, 4> enabled{};
    for (size_t index = 0; index < 4; ++index)
    {
        if (compressed)
        {
            const std::string& packed = values.at(index / 2);
            components.at(index) = std::format("H({}{})", packed, index % 2 == 0 ? "" : " >> 16");
            enabled.at(index) = Bits(enable, ToU32(index / 2) * 2, 1) != 0 || Bits(enable, ToU32(index), 1) != 0;
        }
        else
        {
            components.at(index) = std::format("asfloat({})", values.at(index));
            enabled.at(index) = Bits(enable, ToU32(index), 1) != 0;
        }
    }
    constexpr uint32_t kMrtz = 8;
    constexpr uint32_t kNullTarget = 9;
    constexpr uint32_t kPosition0 = 12;
    constexpr uint32_t kParam0 = 32;
    std::string output;
    if (m_options.Stage == ShaderStage::Pixel && target < kMrtz)
    {
        output = std::format("o.Target{}", target);
    }
    else if (m_options.Stage == ShaderStage::Pixel && target == kMrtz)
    {
        Line(std::format("if (act) {{ o.Depth = {}; }}", components.front()));
        return;
    }
    else if (target == kNullTarget ||
             (m_options.Stage == ShaderStage::Vertex && target > kPosition0 && target < kParam0))
    {
        // Further positions (clip and cull distances) and primitive data have no desktop output here.
        return;
    }
    else if (m_options.Stage == ShaderStage::Vertex && target == kPosition0)
    {
        output = "o.Position";
    }
    else if (m_options.Stage == ShaderStage::Vertex && target >= kParam0 && target < kParam0 + kParams)
    {
        output = std::format("o.P{}", target - kParam0);
    }
    else
    {
        Unsupported(std::format("exp target {}", target));
        return;
    }
    constexpr std::string_view kChannels = "xyzw";
    for (size_t index = 0; index < 4; ++index)
    {
        if (enabled.at(index))
        {
            Line(std::format("if (act) {{ {}.{} = {}; }}", output, kChannels.at(index), components.at(index)));
        }
    }
}

void Translator::EmitDs(const Decoded& decoded)
{
    const auto words = decoded.Instruction.Words;
    const uint32_t first = words.front();
    const uint32_t second = words.subspan(1).front();
    const uint32_t offset0 = Bits(first, 0, 8);
    const uint32_t offset1 = Bits(first, 8, 8);
    const std::string address = Vgpr(Bits(second, 0, 8));
    const uint32_t data0 = Bits(second, 8, 8);
    const uint32_t data1 = Bits(second, 16, 8);
    const uint32_t vdst = Bits(second, 24, 8);
    const std::string_view name = decoded.Name;
    const uint32_t offset = offset0 | (offset1 << 8);
    const uint32_t width = m_wave64 ? 64 : 32;
    if (name == "ds_swizzle_b32")
    {
        std::string lane;
        if ((offset & 0x8000) != 0)
        {
            lane = std::format("(g_lane & ~3u) | (({}u >> ((g_lane & 3u) * 2u)) & 3u)", offset & 0xFF);
        }
        else
        {
            lane = std::format("(g_lane & ~31u) | ((((g_lane & 31u) & {}u) | {}u) ^ {}u)", offset & 31,
                               (offset >> 5) & 31, (offset >> 10) & 31);
        }
        WriteVector(vdst, std::format("ReadLane({}, {})", Vgpr(data0), lane));
        return;
    }
    if (name == "ds_bpermute_b32")
    {
        WriteVector(vdst,
                    std::format("ReadLane({}, (({} + {}u) >> 2) & {}u)", Vgpr(data0), address, offset, width - 1));
        return;
    }
    if (m_options.Stage != ShaderStage::Compute)
    {
        Unsupported(name);
        return;
    }
    m_usesLds = true;
    const auto at = [&](uint32_t byteOffset)
    { return std::format("g_lds[(({} + {}u) >> 2) & {}u]", address, byteOffset, kLdsWords - 1); };
    const uint32_t stride = name.find("st64") != std::string_view::npos ? 256 : 4;
    static const std::map<std::string_view, std::string_view> kAtomics{
        {"add_u32", "InterlockedAdd"},        {"max_u32", "InterlockedMax"}, {"min_u32", "InterlockedMin"},
        {"or_b32", "InterlockedOr"},          {"and_b32", "InterlockedAnd"}, {"xor_b32", "InterlockedXor"},
        {"wrxchg_b32", "InterlockedExchange"}};
    if (name == "ds_write_b32")
    {
        Line(std::format("if (act) {{ {} = {}; }}", at(offset), Vgpr(data0)));
    }
    else if (name == "ds_write_b64" || name == "ds_write_b96" || name == "ds_write_b128")
    {
        const uint32_t count = Dwords(name);
        for (uint32_t index = 0; index < count; ++index)
        {
            Line(std::format("if (act) {{ {} = {}; }}", at(offset + (index * 4)), Vgpr(data0 + index)));
        }
    }
    else if (name == "ds_write2_b32" || name == "ds_write2st64_b32")
    {
        Line(std::format("if (act) {{ {} = {}; {} = {}; }}", at(offset0 * stride), Vgpr(data0), at(offset1 * stride),
                         Vgpr(data1)));
    }
    else if (name == "ds_read_b32")
    {
        WriteVector(vdst, at(offset));
    }
    else if (name == "ds_read_b64" || name == "ds_read_b96" || name == "ds_read_b128")
    {
        const uint32_t count = Dwords(name);
        for (uint32_t index = 0; index < count; ++index)
        {
            WriteVector(vdst + index, at(offset + (index * 4)));
        }
    }
    else if (name == "ds_read2_b32" || name == "ds_read2st64_b32")
    {
        Line(std::format("{{ uint a = {}; uint b = {};", at(offset0 * stride), at(offset1 * stride)));
        WriteVector(vdst, "a");
        WriteVector(vdst + 1, "b");
        Line("}");
    }
    else if (name == "ds_read_u16" || name == "ds_read_u16_d16_hi")
    {
        const auto half = std::format("(({} >> ((({} + {}u) & 2u) * 8u)) & 0xFFFFu)", at(offset), address, offset);
        // d16_hi: into the high half, keeping the low.
        WriteVector(vdst, name == "ds_read_u16" ? half : std::format("({} & 0xFFFFu) | ({} << 16)", Vgpr(vdst), half));
    }
    else if (name == "ds_write_b16" || name == "ds_write_b16_d16_hi")
    {
        const auto data = name == "ds_write_b16" ? Vgpr(data0) : std::format("({} >> 16)", Vgpr(data0));
        Line(std::format("if (act) {{ uint s = (({} + {}u) & 2u) * 8u; InterlockedAnd({}, ~(0xFFFFu << s)); "
                         "InterlockedOr({}, ({} & 0xFFFFu) << s); }}",
                         address, offset, at(offset), at(offset), data));
    }
    else if (name.starts_with("ds_max_i32") || name.starts_with("ds_min_i32") || name.starts_with("ds_max_rtn_i32") ||
             name.starts_with("ds_min_rtn_i32"))
    {
        // Signed, on LDS kept as uint: compare-exchange until no other thread came between.
        const std::string_view pick = name.starts_with("ds_max") ? "max" : "min";
        Line(std::format("{{ uint o = 0u; if (act) {{ uint seen = {}; [loop] for (;;) {{ uint prior; "
                         "InterlockedCompareExchange({}, seen, uint({}(int(seen), int({}))), prior); "
                         "if (prior == seen) {{ break; }} seen = prior; }} o = seen; }}",
                         at(offset), at(offset), pick, Vgpr(data0)));
        if (name.find("_rtn") != std::string_view::npos)
        {
            WriteVector(vdst, "o");
        }
        Line("}");
    }
    else if (name == "ds_cmpst_rtn_b32")
    {
        Line(std::format("{{ uint o = 0u; if (act) {{ InterlockedCompareExchange({}, {}, {}, o); }}", at(offset),
                         Vgpr(data0), Vgpr(data1)));
        WriteVector(vdst, "o");
        Line("}");
    }
    else
    {
        std::string key(name.substr(3));
        const bool returns = key.find("_rtn") != std::string::npos;
        if (returns)
        {
            key.erase(key.find("_rtn"), 4);
        }
        const auto atomic = kAtomics.find(key);
        if (atomic == kAtomics.end())
        {
            Unsupported(name);
            return;
        }
        Line(std::format("{{ uint o = 0u; if (act) {{ {}({}, {}, o); }}", atomic->second, at(offset), Vgpr(data0)));
        if (returns)
        {
            WriteVector(vdst, "o");
        }
        Line("}");
    }
}
// SOP2 and SOP1 operations: the result of a and b (64-bit for "_b64" names), and SCC after, if it changes.
struct ScalarOp
{
    std::string_view Expression;
    std::string_view Scc; // Of a, b and r; empty if SCC is kept.
};

const std::unordered_map<std::string_view, ScalarOp>& ScalarOps()
{
    // NOLINTBEGIN(modernize-use-designated-initializers): a table.
    static const std::unordered_map<std::string_view, ScalarOp> kOps{
        {"s_add_u32", {"a + b", "r < a"}},
        {"s_sub_u32", {"a - b", "b > a"}},
        {"s_add_i32", {"a + b", "((~(a ^ b) & (a ^ r)) >> 31) != 0u"}},
        {"s_sub_i32", {"a - b", "(((a ^ b) & (a ^ r)) >> 31) != 0u"}},
        {"s_addc_u32",
         {"uint(uint64_t(a) + uint64_t(b) + (scc ? 1ull : 0ull))",
          "(uint64_t(a) + uint64_t(b) + (scc ? 1ull : 0ull)) > 0xFFFFFFFFull"}},
        {"s_subb_u32", {"a - b - (scc ? 1u : 0u)", "uint64_t(b) + (scc ? 1ull : 0ull) > uint64_t(a)"}},
        {"s_min_i32", {"int(a) < int(b) ? a : b", "int(a) < int(b)"}},
        {"s_min_u32", {"a < b ? a : b", "a < b"}},
        {"s_max_i32", {"int(a) > int(b) ? a : b", "int(a) > int(b)"}},
        {"s_max_u32", {"a > b ? a : b", "a > b"}},
        {"s_cselect_b32", {"scc ? a : b", ""}},
        {"s_cselect_b64", {"scc ? a : b", ""}},
        {"s_and_b32", {"a & b", "r != 0u"}},
        {"s_and_b64", {"a & b", "r != 0ull"}},
        {"s_or_b32", {"a | b", "r != 0u"}},
        {"s_or_b64", {"a | b", "r != 0ull"}},
        {"s_xor_b32", {"a ^ b", "r != 0u"}},
        {"s_xor_b64", {"a ^ b", "r != 0ull"}},
        {"s_andn2_b32", {"a & ~b", "r != 0u"}},
        {"s_andn2_b64", {"a & ~b", "r != 0ull"}},
        {"s_orn2_b32", {"a | ~b", "r != 0u"}},
        {"s_orn2_b64", {"a | ~b", "r != 0ull"}},
        {"s_nand_b32", {"~(a & b)", "r != 0u"}},
        {"s_nand_b64", {"~(a & b)", "r != 0ull"}},
        {"s_nor_b32", {"~(a | b)", "r != 0u"}},
        {"s_nor_b64", {"~(a | b)", "r != 0ull"}},
        {"s_xnor_b32", {"~(a ^ b)", "r != 0u"}},
        {"s_xnor_b64", {"~(a ^ b)", "r != 0ull"}},
        {"s_lshl_b32", {"a << (b & 31u)", "r != 0u"}},
        {"s_lshl_b64", {"a << (uint(b) & 63u)", "r != 0ull"}},
        {"s_lshr_b32", {"a >> (b & 31u)", "r != 0u"}},
        {"s_lshr_b64", {"a >> (uint(b) & 63u)", "r != 0ull"}},
        {"s_ashr_i32", {"uint(int(a) >> (b & 31u))", "r != 0u"}},
        {"s_ashr_i64", {"uint64_t(int64_t(a) >> (uint(b) & 63u))", "r != 0ull"}},
        {"s_bfm_b32", {"((1u << (a & 31u)) - 1u) << (b & 31u)", ""}},
        {"s_mul_i32", {"a * b", ""}},
        {"s_mul_hi_u32", {"uint((uint64_t(a) * uint64_t(b)) >> 32)", ""}},
        {"s_mul_hi_i32", {"uint(uint64_t(int64_t(int(a)) * int64_t(int(b))) >> 32)", ""}},
        {"s_bfe_u32", {"SBfe(a, b)", "r != 0u"}},
        {"s_bfe_i32", {"uint(SBfeI(a, b))", "r != 0u"}},
        {"s_absdiff_i32", {"uint(abs(int(a) - int(b)))", "r != 0u"}},
        {"s_lshl1_add_u32", {"(a << 1) + b", "r < (a << 1)"}},
        {"s_lshl2_add_u32", {"(a << 2) + b", "r < (a << 2)"}},
        {"s_lshl3_add_u32", {"(a << 3) + b", "r < (a << 3)"}},
        {"s_lshl4_add_u32", {"(a << 4) + b", "r < (a << 4)"}},
        {"s_pack_ll_b32_b16", {"(a & 0xFFFFu) | (b << 16)", ""}},
        {"s_pack_lh_b32_b16", {"(a & 0xFFFFu) | (b & 0xFFFF0000u)", ""}},
        {"s_pack_hh_b32_b16", {"(a >> 16) | (b & 0xFFFF0000u)", ""}},
        {"s_mov_b32", {"a", ""}},
        {"s_mov_b64", {"a", ""}},
        {"s_cmov_b32", {"scc ? a : d", ""}},
        {"s_cmov_b64", {"scc ? a : d", ""}},
        {"s_not_b32", {"~a", "r != 0u"}},
        {"s_not_b64", {"~a", "r != 0ull"}},
        {"s_brev_b32", {"reversebits(a)", ""}},
        {"s_bcnt0_i32_b32", {"countbits(~a)", "r != 0u"}},
        {"s_bcnt1_i32_b32", {"countbits(a)", "r != 0u"}},
        {"s_ff0_i32_b32", {"firstbitlow(~a)", ""}},
        {"s_ff1_i32_b32", {"firstbitlow(a)", ""}},
        {"s_flbit_i32_b32", {"Ffbh(a)", ""}},
        {"s_flbit_i32", {"FfbhI(int(a))", ""}},
        {"s_abs_i32", {"uint(abs(int(a)))", "r != 0u"}},
        {"s_sext_i32_i8", {"uint(int(a << 24) >> 24)", ""}},
        {"s_sext_i32_i16", {"uint(int(a << 16) >> 16)", ""}},
        {"s_wqm_b32", {"Wqm(a)", "r != 0u"}},
        {"s_wqm_b64", {"U64(Wqm(Lo(a)), Wqm(Hi(a)))", "r != 0ull"}},
        {"s_bitset0_b32", {"d & ~(1u << (a & 31u))", ""}},
        {"s_bitset1_b32", {"d | (1u << (a & 31u))", ""}},
        {"s_bitset0_b64", {"d & ~(1ull << (uint(a) & 63u))", ""}},
        {"s_bitset1_b64", {"d | (1ull << (uint(a) & 63u))", ""}},
    };
    // NOLINTEND(modernize-use-designated-initializers)
    return kOps;
}

// Ops on 64-bit operands that give 32-bit results.
const std::unordered_map<std::string_view, ScalarOp>& NarrowingScalarOps()
{
    // NOLINTBEGIN(modernize-use-designated-initializers): a table.
    static const std::unordered_map<std::string_view, ScalarOp> kOps{
        {"s_bcnt0_i32_b64", {"countbits(~Lo(a)) + countbits(~Hi(a))", "r != 0u"}},
        {"s_bcnt1_i32_b64", {"countbits(Lo(a)) + countbits(Hi(a))", "r != 0u"}},
        {"s_ff1_i32_b64",
         {"Lo(a) != 0u ? firstbitlow(Lo(a)) : (Hi(a) != 0u ? 32u + firstbitlow(Hi(a)) : 0xFFFFFFFFu)", ""}},
        {"s_ff0_i32_b64",
         {"~Lo(a) != 0u ? firstbitlow(~Lo(a)) : (~Hi(a) != 0u ? 32u + firstbitlow(~Hi(a)) : 0xFFFFFFFFu)", ""}},
        {"s_flbit_i32_b64", {"Hi(a) != 0u ? Ffbh(Hi(a)) : (Lo(a) != 0u ? 32u + Ffbh(Lo(a)) : 0xFFFFFFFFu)", ""}},
    };
    // NOLINTEND(modernize-use-designated-initializers)
    return kOps;
}

void Translator::EmitSop2(const Decoded& decoded)
{
    const uint32_t word = decoded.Instruction.Words.front();
    const std::string_view name = decoded.Name;
    const uint32_t sdst = Bits(word, 16, 7);
    const auto op = ScalarOps().find(name);
    if (op == ScalarOps().end())
    {
        Unsupported(name);
        return;
    }
    const bool wide = name.ends_with("_b64") || name.ends_with("_i64");
    // Shifts and bit masks of 64-bit values take a 32-bit second operand.
    const bool narrowSecond =
        name.starts_with("s_lshl_b64") || name.starts_with("s_lshr_b64") || name.starts_with("s_ashr_i64");
    std::string declare;
    if (wide)
    {
        const auto [a0, a1] = Source64(Bits(word, 0, 8), Width::B64);
        declare = std::format("uint64_t a = U64({}, {}); ", a0, a1);
        if (narrowSecond)
        {
            declare += std::format("uint64_t b = uint64_t({}); ", Source(Bits(word, 8, 8), Width::B32));
        }
        else
        {
            const auto [b0, b1] = Source64(Bits(word, 8, 8), Width::B64);
            declare += std::format("uint64_t b = U64({}, {}); ", b0, b1);
        }
        declare += std::format("uint64_t r = {};", op->second.Expression);
    }
    else
    {
        declare = std::format("uint a = {}; uint b = {}; uint r = {};", Source(Bits(word, 0, 8), Width::B32),
                              Source(Bits(word, 8, 8), Width::B32), op->second.Expression);
    }
    Line(std::format("{{ {}", declare));
    m_indent += 4;
    if (!op->second.Scc.empty())
    {
        Line(std::format("scc = {};", op->second.Scc));
    }
    if (wide)
    {
        WriteScalar64(sdst, "r");
    }
    else
    {
        WriteScalar(sdst, "r");
    }
    m_indent -= 4;
    Line("}");
}

void Translator::EmitSop1(const Decoded& decoded, uint32_t next, std::optional<uint32_t>& jump)
{
    const uint32_t word = decoded.Instruction.Words.front();
    const std::string_view name = decoded.Name;
    const uint32_t sdst = Bits(word, 16, 7);
    const uint32_t ssrc = Bits(word, 0, 8);
    const bool wide = name.ends_with("_b64");
    if (name == "s_getpc_b64")
    {
        WriteScalar64(sdst, std::format("uint64_t({}u)", next));
        return;
    }
    if (name == "s_setpc_b64" || name == "s_swappc_b64")
    {
        const auto [lo, hi] = Source64(ssrc, Width::B64);
        std::ignore = hi;
        Line(std::format("{{ uint target = {};", lo));
        if (name == "s_swappc_b64")
        {
            WriteScalar64(sdst, std::format("uint64_t({}u)", next));
        }
        Line("pc = target; }");
        jump = kEnd - 1; // The jump is already set.
        return;
    }
    const size_t saveexec = name.find("_saveexec_");
    const size_t wrexec = name.find("_wrexec_");
    if (saveexec != std::string_view::npos || wrexec != std::string_view::npos)
    {
        static const std::map<std::string_view, std::string_view> kExecOps{
            {"s_and", "a & e"},    {"s_or", "a | e"},      {"s_xor", "a ^ e"},    {"s_andn2", "a & ~e"},
            {"s_orn2", "a | ~e"},  {"s_nand", "~(a & e)"}, {"s_nor", "~(a | e)"}, {"s_xnor", "~(a ^ e)"},
            {"s_andn1", "~a & e"}, {"s_orn1", "~a | e"}};
        const std::string_view base = name.substr(0, saveexec != std::string_view::npos ? saveexec : wrexec);
        const auto found = kExecOps.find(base);
        if (found == kExecOps.end())
        {
            Unsupported(name);
            return;
        }
        const bool keepNew = wrexec != std::string_view::npos;
        if (wide)
        {
            const auto [a0, a1] = Source64(ssrc, Width::B64);
            Line(std::format("{{ uint64_t a = U64({}, {}); uint64_t e = U64(exec_lo, exec_hi); uint64_t r = {}; "
                             "exec_lo = Lo(r); exec_hi = Hi(r); scc = r != 0ull;",
                             a0, a1, found->second));
            m_indent += 4;
            WriteScalar64(sdst, keepNew ? "r" : "e");
        }
        else
        {
            Line(std::format("{{ uint a = {}; uint e = exec_lo; uint r = {}; exec_lo = r; scc = r != 0u;",
                             Source(ssrc, Width::B32), found->second));
            m_indent += 4;
            WriteScalar(sdst, keepNew ? "r" : "e");
        }
        RefreshActive();
        m_indent -= 4;
        Line("}");
        return;
    }
    const auto narrowing = NarrowingScalarOps().find(name);
    if (narrowing != NarrowingScalarOps().end())
    {
        const auto [a0, a1] = Source64(ssrc, Width::B64);
        Line(std::format("{{ uint64_t a = U64({}, {}); uint r = {};", a0, a1, narrowing->second.Expression));
        m_indent += 4;
        if (!narrowing->second.Scc.empty())
        {
            Line(std::format("scc = {};", narrowing->second.Scc));
        }
        WriteScalar(sdst, "r");
        m_indent -= 4;
        Line("}");
        return;
    }
    const auto op = ScalarOps().find(name);
    if (op == ScalarOps().end())
    {
        Unsupported(name);
        return;
    }
    if (wide)
    {
        const auto [a0, a1] = Source64(ssrc, Width::B64);
        const auto [d0, d1] = Source64(sdst, Width::B64);
        Line(std::format("{{ uint64_t a = U64({}, {}); uint64_t d = U64({}, {}); uint64_t r = {};", a0, a1,
                         sdst == kNull ? "0u" : d0, sdst == kNull ? "0u" : d1, op->second.Expression));
    }
    else
    {
        Line(std::format("{{ uint a = {}; uint d = {}; uint r = {};", Source(ssrc, Width::B32),
                         sdst == kNull ? "0u" : Source(sdst, Width::B32), op->second.Expression));
    }
    m_indent += 4;
    if (!op->second.Scc.empty())
    {
        Line(std::format("scc = {};", op->second.Scc));
    }
    if (wide)
    {
        WriteScalar64(sdst, "r");
    }
    else
    {
        WriteScalar(sdst, "r");
    }
    m_indent -= 4;
    Line("}");
}

void Translator::EmitSopk(const Decoded& decoded, uint32_t next, std::optional<uint32_t>& jump)
{
    const uint32_t word = decoded.Instruction.Words.front();
    const std::string_view name = decoded.Name;
    const uint32_t sdst = Bits(word, 16, 7);
    const uint32_t immediate = Bits(word, 0, 16);
    const auto signedImmediate =
        std::format("{:#x}u", static_cast<uint32_t>(static_cast<int32_t>(static_cast<int16_t>(immediate))));
    if (name == "s_movk_i32")
    {
        WriteScalar(sdst, signedImmediate);
        return;
    }
    if (name == "s_cmovk_i32")
    {
        Line("if (scc) {");
        m_indent += 4;
        WriteScalar(sdst, signedImmediate);
        m_indent -= 4;
        Line("}");
        return;
    }
    if (name == "s_addk_i32")
    {
        const auto d = Source(sdst, Width::B32);
        Line(std::format("{{ uint a = {}; uint b = {}; uint r = a + b; scc = ((~(a ^ b) & (a ^ r)) >> 31) != 0u;", d,
                         signedImmediate));
        WriteScalar(sdst, "r");
        Line("}");
        return;
    }
    if (name == "s_mulk_i32")
    {
        WriteScalar(sdst, std::format("{} * {}", Source(sdst, Width::B32), signedImmediate));
        return;
    }
    if (name.starts_with("s_cmpk_"))
    {
        const std::string_view op = name.substr(7, name.size() - 11);
        const bool isSigned = name.ends_with("_i32");
        static const std::map<std::string_view, std::string_view> kOps{{"eq", "=="}, {"lg", "!="}, {"gt", ">"},
                                                                       {"ge", ">="}, {"lt", "<"},  {"le", "<="}};
        const auto found = kOps.find(op);
        if (found == kOps.end())
        {
            Unsupported(name);
            return;
        }
        const auto d = Source(sdst, Width::B32);
        Line(isSigned ? std::format("scc = int({}) {} int({});", d, found->second, signedImmediate)
                      : std::format("scc = {} {} {}u;", d, found->second, immediate));
        return;
    }
    if (name == "s_call_b64")
    {
        WriteScalar64(sdst, std::format("uint64_t({}u)", next));
        jump = decoded.Offset + 4 + static_cast<uint32_t>(static_cast<int32_t>(static_cast<int16_t>(immediate)) * 4);
        return;
    }
    if (name.starts_with("s_waitcnt") || name == "s_setreg_imm32_b32" || name == "s_setreg_b32" || name == "s_version")
    {
        return;
    }
    if (name == "s_getreg_b32")
    {
        Unsupported(name);
        WriteScalar(sdst, "0u");
        return;
    }
    Unsupported(name);
}

void Translator::EmitSopc(const Decoded& decoded)
{
    const uint32_t word = decoded.Instruction.Words.front();
    const std::string_view name = decoded.Name;
    const uint32_t ssrc0 = Bits(word, 0, 8);
    const uint32_t ssrc1 = Bits(word, 8, 8);
    if (name.starts_with("s_bitcmp"))
    {
        const bool one = name.starts_with("s_bitcmp1");
        if (name.ends_with("_b64"))
        {
            const auto [a0, a1] = Source64(ssrc0, Width::B64);
            Line(std::format("scc = ((U64({}, {}) >> ({} & 63u)) & 1ull) == {};", a0, a1, Source(ssrc1, Width::B32),
                             one ? "1ull" : "0ull"));
        }
        else
        {
            Line(std::format("scc = (({} >> ({} & 31u)) & 1u) == {};", Source(ssrc0, Width::B32),
                             Source(ssrc1, Width::B32), one ? "1u" : "0u"));
        }
        return;
    }
    if (!name.starts_with("s_cmp_"))
    {
        Unsupported(name);
        return;
    }
    const std::string_view op = name.substr(6, name.size() - 10);
    static const std::map<std::string_view, std::string_view> kOps{{"eq", "=="}, {"lg", "!="}, {"gt", ">"},
                                                                   {"ge", ">="}, {"lt", "<"},  {"le", "<="}};
    const auto found = kOps.find(op);
    if (found == kOps.end())
    {
        Unsupported(name);
        return;
    }
    if (name.ends_with("_u64"))
    {
        const auto [a0, a1] = Source64(ssrc0, Width::B64);
        const auto [b0, b1] = Source64(ssrc1, Width::B64);
        Line(std::format("scc = U64({}, {}) {} U64({}, {});", a0, a1, found->second, b0, b1));
        return;
    }
    const bool isSigned = name.ends_with("_i32");
    const auto a = Source(ssrc0, Width::B32);
    const auto b = Source(ssrc1, Width::B32);
    Line(isSigned ? std::format("scc = int({}) {} int({});", a, found->second, b)
                  : std::format("scc = {} {} {};", a, found->second, b));
}

std::optional<uint32_t> Translator::EmitSopp(const Decoded& decoded, uint32_t next)
{
    const std::string_view name = decoded.Name;
    const uint32_t word = decoded.Instruction.Words.front();
    const auto target = BranchTarget(decoded.Offset, word);
    if (name.starts_with("s_endpgm"))
    {
        return kEnd;
    }
    if (name == "s_branch")
    {
        return target;
    }
    static const std::map<std::string_view, std::string_view> kConditions{
        {"s_cbranch_scc0", "!scc"},
        {"s_cbranch_scc1", "scc"},
        {"s_cbranch_vccz", "(vcc_lo | vcc_hi) == 0u"},
        {"s_cbranch_vccnz", "(vcc_lo | vcc_hi) != 0u"},
        {"s_cbranch_execz", "(exec_lo | exec_hi) == 0u"},
        {"s_cbranch_execnz", "(exec_lo | exec_hi) != 0u"}};
    if (const auto condition = kConditions.find(name); condition != kConditions.end())
    {
        Line(std::format("pc = ({}) ? {}u : {}u;", condition->second, target, next));
        return kEnd - 1;
    }
    if (name == "s_barrier")
    {
        if (m_options.Stage == ShaderStage::Compute)
        {
            Line("GroupMemoryBarrierWithGroupSync();");
        }
        return std::nullopt;
    }
    static const std::set<std::string_view> kIgnored{
        "s_nop",          "s_waitcnt",      "s_sendmsg",        "s_sendmsghalt",   "s_inst_prefetch",
        "s_sleep",        "s_setprio",      "s_icache_inv",     "s_clause",        "s_code_end",
        "s_ttracedata",   "s_denorm_mode",  "s_round_mode",     "s_wakeup",        "s_trap",
        "s_incperflevel", "s_decperflevel", "s_ttracedata_imm", "s_waitcnt_depctr"};
    if (kIgnored.contains(name))
    {
        return std::nullopt;
    }
    Unsupported(name);
    return std::nullopt;
}

[[gsl::suppress("type.1")]] void Translator::EmitSmem(const Decoded& decoded)
{
    const std::string_view name = decoded.Name;
    if (name == "s_dcache_inv" || name == "s_gl1_inv")
    {
        return;
    }
    const bool buffer = name.starts_with("s_buffer_load_dword");
    const uint32_t count = MemoryDwords(name);
    if ((!buffer && !name.starts_with("s_load_dword")) || count == 0)
    {
        Unsupported(name);
        return;
    }
    m_usesMemory = true;
    const auto words = decoded.Instruction.Words;
    const uint32_t first = words.front();
    const uint32_t second = words.subspan(1).front();
    const uint32_t base = Bits(first, 0, 6) * 2;
    const uint32_t sdata = Bits(first, 6, 7);
    // A 21-bit signed offset, and an SGPR added to it unless it's null.
    const auto offset = static_cast<int32_t>(Bits(second, 0, 21) << 11) >> 11;
    const std::string soffset = Source(Bits(second, 25, 7), Width::B32);
    if (buffer)
    {
        // A buffer descriptor in four SGPRs: loads past its size read zero.
        Line(std::format("{{ uint d1 = {}; uint stride = (d1 >> 16) & 0x3FFFu; uint limit = stride == 0u ? {} : {} * "
                         "stride; uint off = {}u + {}; uint64_t a = U64({}, d1 & 0xFFFFu) + uint64_t(off);",
                         Sgpr(base + 1), Sgpr(base + 2), Sgpr(base + 2), static_cast<uint32_t>(offset), soffset,
                         Sgpr(base)));
    }
    else
    {
        Line(std::format("{{ uint64_t a = U64({}, {}) + uint64_t(int64_t({})) + uint64_t({});", Sgpr(base),
                         Sgpr(base + 1), offset, soffset));
    }
    for (uint32_t index = 0; index < count; ++index)
    {
        Line(buffer ? std::format("uint r{0} = off + {1}u < limit ? MemLoad(a + {1}u) : 0u;", index, index * 4)
                    : std::format("uint r{0} = MemLoad(a + {1}u);", index, index * 4));
    }
    for (uint32_t index = 0; index < count; ++index)
    {
        WriteScalar(sdata + index, std::format("r{}", index));
    }
    Line("}");
}

void Translator::EmitVectorMemory(std::string_view op, uint32_t data, uint32_t vdst, bool returns,
                                  const std::function<std::string(uint32_t)>& inRange)
{
    m_usesMemory = true;
    if (op.starts_with("atomic_"))
    {
        Line(std::format("{{ uint o = 0u; if (act && ({})) {{ o = MemAtomic({}u, a, {}, {}); }}", inRange(0),
                         MemoryAtomics().at(op.substr(7)), Vgpr(data),
                         op == "atomic_cmpswap" ? Vgpr(data + 1) : std::string("0u")));
        if (returns)
        {
            WriteVector(vdst, "o");
        }
        Line("}");
        return;
    }
    if (op.starts_with("load_dword"))
    {
        const uint32_t count = MemoryDwords(op);
        Line("{");
        for (uint32_t index = 0; index < count; ++index)
        {
            Line(std::format("uint r{0} = ({1}) ? MemLoad(a + {2}u) : 0u;", index, inRange(index), index * 4));
        }
        for (uint32_t index = 0; index < count; ++index)
        {
            WriteVector(vdst + index, std::format("r{}", index));
        }
        Line("}");
        return;
    }
    if (op.starts_with("store_dword"))
    {
        for (uint32_t index = 0; index < MemoryDwords(op); ++index)
        {
            Line(std::format("if (act && ({})) {{ MemStore(a + {}u, {}, 0xFFFFFFFFu); }}", inRange(index), index * 4,
                             Vgpr(data + index)));
        }
        return;
    }
    // Bytes and halves, within the dword they're in.
    const bool half = op.ends_with("short");
    if (op.starts_with("store_"))
    {
        Line(std::format("if (act && ({})) {{ uint sh = (uint(a) & {}u) * 8u; MemStore(a, {} << sh, {}u << sh); }}",
                         inRange(0), half ? 2 : 3, Vgpr(data), half ? 0xFFFF : 0xFF));
        return;
    }
    const uint32_t bits = half ? 16 : 8;
    Line(std::format("{{ uint w = ({}) ? MemLoad(a) : 0u; uint sh = (uint(a) & {}u) * 8u;", inRange(0), half ? 2 : 3));
    WriteVector(vdst, op.at(5) == 's' ? std::format("uint(int(w << ({}u - sh)) >> {})", 32 - bits, 32 - bits)
                                      : std::format("(w >> sh) & {}u", (1U << bits) - 1));
    Line("}");
}

void Translator::EmitMubuf(const Decoded& decoded)
{
    const std::string_view name = decoded.Name;
    if (name == "buffer_gl0_inv" || name == "buffer_gl1_inv")
    {
        return;
    }
    const auto words = decoded.Instruction.Words;
    const uint32_t first = words.front();
    const uint32_t second = words.subspan(1).front();
    const std::string_view op = name.substr(7);
    const bool lds = Bits(first, 16, 1) != 0;
    if (lds || !IsVectorMemory(op))
    {
        Unsupported(name);
        return;
    }
    const uint32_t offset = Bits(first, 0, 12);
    const bool offen = Bits(first, 12, 1) != 0;
    const bool idxen = Bits(first, 13, 1) != 0;
    const bool glc = Bits(first, 14, 1) != 0;
    const uint32_t vaddr = Bits(second, 0, 8);
    const uint32_t vdata = Bits(second, 8, 8);
    const uint32_t resource = Bits(second, 16, 5) * 4;
    const std::string soffset = Source(Bits(second, 24, 8), Width::B32);
    // A buffer descriptor: base address, stride and record count. Structured (indexed) accesses are in range
    // below the record count, raw ones below as many bytes.
    Line(std::format("{{ uint d1 = {}; uint stride = (d1 >> 16) & 0x3FFFu; uint records = {}; uint index = {}; "
                     "uint off = {} + {}u;",
                     Sgpr(resource + 1), Sgpr(resource + 2), idxen ? Vgpr(vaddr) : std::string("0u"),
                     offen ? Vgpr(vaddr + (idxen ? 1 : 0)) : std::string("0u"), offset));
    Line(std::format("uint64_t a = U64({}, d1 & 0xFFFFu) + uint64_t({}) + uint64_t(off) + uint64_t(index) * "
                     "uint64_t(stride);",
                     Sgpr(resource), soffset));
    EmitVectorMemory(
        op, vdata, vdata, glc, [idxen](uint32_t dword)
        { return idxen ? std::string("index < records") : std::format("off + {}u < records", dword * 4); });
    Line("}");
}

// tbuffer_load_format_*: a buffer load whose instruction gives the element's format, converted per component.
// Components the format lacks read 0, and 1 for w.
void Translator::EmitMtbuf(const Decoded& decoded)
{
    const std::string_view name = decoded.Name;
    constexpr std::string_view kLoad = "tbuffer_load_format_";
    const std::string_view channels = name.starts_with(kLoad) ? name.substr(kLoad.size()) : std::string_view{};
    if (channels.empty() || channels.size() > 4 || channels.starts_with("d16"))
    {
        Unsupported(name);
        return;
    }
    const auto words = decoded.Instruction.Words;
    const uint32_t first = words.front();
    const uint32_t second = words.subspan(1).front();
    const uint32_t formatCode = Bits(first, 19, 7);
    const auto format = TypedBufferFormat(formatCode);
    if (!format)
    {
        Unsupported(std::format("{} format {}", name, formatCode));
        return;
    }
    m_usesMemory = true;
    const uint32_t offset = Bits(first, 0, 12);
    const bool offen = Bits(first, 12, 1) != 0;
    const bool idxen = Bits(first, 13, 1) != 0;
    const uint32_t vaddr = Bits(second, 0, 8);
    const uint32_t vdata = Bits(second, 8, 8);
    const uint32_t resource = Bits(second, 16, 5) * 4;
    const std::string soffset = Source(Bits(second, 24, 8), Width::B32);
    Line(std::format("{{ uint d1 = {}; uint stride = (d1 >> 16) & 0x3FFFu; uint records = {}; uint index = {}; "
                     "uint off = {} + {}u;",
                     Sgpr(resource + 1), Sgpr(resource + 2), idxen ? Vgpr(vaddr) : std::string("0u"),
                     offen ? Vgpr(vaddr + (idxen ? 1 : 0)) : std::string("0u"), offset));
    Line(std::format("uint64_t a = U64({}, d1 & 0xFFFFu) + uint64_t({}) + uint64_t(off) + uint64_t(index) * "
                     "uint64_t(stride);",
                     Sgpr(resource), soffset));
    const uint32_t bytes = format->Bits / 8;
    const bool integer = format->Kind == Numeric::Uint || format->Kind == Numeric::Sint;
    for (uint32_t component = 0; component < channels.size(); ++component)
    {
        std::string value;
        if (component < format->Components)
        {
            const uint32_t at = component * bytes;
            const std::string inRange = idxen ? std::string("index < records") : std::format("off + {}u < records", at);
            const std::string raw = bytes == 4
                                        ? std::format("MemLoad(a + {}u)", at)
                                        : std::format("((MemLoad(a + {0}u) >> (((uint(a) + {0}u) & 3u) * 8u)) & {1}u)",
                                                      at, (1U << format->Bits) - 1);
            Line(std::format("uint r{} = ({}) ? {} : 0u;", component, inRange, raw));
            value = ConvertComponent(*format, std::format("r{}", component));
        }
        else
        {
            const std::string_view one = integer ? "1u" : "0x3F800000u";
            value = component == 3 ? one : "0u";
        }
        WriteVector(vdata + component, value);
    }
    Line("}");
}

[[gsl::suppress("type.1")]] void Translator::EmitGlobal(const Decoded& decoded)
{
    const std::string_view name = decoded.Name;
    const auto words = decoded.Instruction.Words;
    const uint32_t first = words.front();
    const uint32_t second = words.subspan(1).front();
    const std::string_view op = name.substr(7);
    if (Bits(first, 13, 1) != 0 || !IsVectorMemory(op))
    {
        Unsupported(name);
        return;
    }
    const auto offset = static_cast<int32_t>(Bits(first, 0, 12) << 20) >> 20;
    const bool glc = Bits(first, 16, 1) != 0;
    const uint32_t vaddr = Bits(second, 0, 8);
    const uint32_t saddr = Bits(second, 16, 7);
    // A 64-bit VGPR address, or an SGPR pair plus a 32-bit VGPR offset.
    std::string address;
    if (saddr == kNull)
    {
        address = std::format("U64({}, {})", Vgpr(vaddr), Vgpr(vaddr + 1));
    }
    else
    {
        const auto [lo, hi] = Source64(saddr, Width::B64);
        address = std::format("U64({}, {}) + uint64_t({})", lo, hi, Vgpr(vaddr));
    }
    Line(std::format("{{ uint64_t a = {} + uint64_t(int64_t({}));", address, offset));
    EmitVectorMemory(op, Bits(second, 8, 8), Bits(second, 24, 8), glc, [](uint32_t) { return std::string("true"); });
    Line("}");
}

std::optional<uint32_t> Translator::Emit(const Decoded& decoded, uint32_t next)
{
    m_current = &decoded;
    std::optional<uint32_t> jump;
    switch (decoded.Instruction.Encoding)
    {
    case Rdna2Encoding::Sopp:
        return EmitSopp(decoded, next);
    case Rdna2Encoding::Sop1:
        EmitSop1(decoded, next, jump);
        return jump;
    case Rdna2Encoding::Sop2:
        EmitSop2(decoded);
        return std::nullopt;
    case Rdna2Encoding::Sopk:
        EmitSopk(decoded, next, jump);
        return jump;
    case Rdna2Encoding::Sopc:
        EmitSopc(decoded);
        return std::nullopt;
    case Rdna2Encoding::Vop1:
    case Rdna2Encoding::Vop2:
    case Rdna2Encoding::Vopc:
    case Rdna2Encoding::Vop3:
        EmitValu(decoded);
        return std::nullopt;
    case Rdna2Encoding::Vop3p:
        EmitVop3p(decoded);
        return std::nullopt;
    case Rdna2Encoding::Vintrp:
        EmitVintrp(decoded);
        return std::nullopt;
    case Rdna2Encoding::Exp:
        EmitExport(decoded);
        return std::nullopt;
    case Rdna2Encoding::Ds:
        EmitDs(decoded);
        return std::nullopt;
    case Rdna2Encoding::Smem:
        EmitSmem(decoded);
        return std::nullopt;
    case Rdna2Encoding::Mubuf:
        EmitMubuf(decoded);
        return std::nullopt;
    case Rdna2Encoding::Mtbuf:
        EmitMtbuf(decoded);
        return std::nullopt;
    case Rdna2Encoding::FlatGlobal:
        EmitGlobal(decoded);
        return std::nullopt;
    default:
        // Images, flat and scratch.
        Unsupported(decoded.Name);
        return std::nullopt;
    }
}

HlslShader Translator::Run()
{
    // Blocks start at the program's start, at branch targets and after branches, and where s_getpc and
    // s_swappc say a jump might come back to.
    m_leaders.insert(0);
    for (const auto& decoded : m_program)
    {
        const uint32_t next = decoded.Offset + ToU32(decoded.Instruction.Words.size() * 4);
        const std::string_view name = decoded.Name;
        const bool branch = name == "s_branch" || name.starts_with("s_cbranch_");
        if (branch || name == "s_call_b64")
        {
            const uint32_t word = decoded.Instruction.Words.front();
            m_leaders.insert(BranchTarget(decoded.Offset, word));
        }
        if (branch || name == "s_call_b64" || name.starts_with("s_endpgm") || name == "s_setpc_b64" ||
            name == "s_swappc_b64" || name == "s_getpc_b64")
        {
            m_leaders.insert(next);
        }
    }

    m_indent = 12;
    for (size_t index = 0; index < m_program.size(); ++index)
    {
        const auto& decoded = m_program.at(index);
        const uint32_t next = decoded.Offset + ToU32(decoded.Instruction.Words.size() * 4);
        if (m_leaders.contains(decoded.Offset))
        {
            m_body.append(std::format("        case {}u:\n", decoded.Offset));
            Line("act = LaneBit(exec_lo, exec_hi);");
        }
        Line(std::format("// {:#x}: {}", decoded.Offset, decoded.Name));
        const auto jump = Emit(decoded, next);
        if (jump)
        {
            if (*jump != kEnd - 1)
            {
                Line(std::format("pc = {}u;", *jump));
            }
            Line("break;");
        }
        else if (m_leaders.contains(next) || index + 1 == m_program.size())
        {
            Line(std::format("pc = {}u;", index + 1 == m_program.size() ? kEnd : next));
            Line("break;");
        }
    }

    const uint32_t waveSize = m_wave64 ? 64 : 32;
    std::string source = std::format("#define WAVE64 {}\n#define WAVE {}u\n", m_wave64 ? 1 : 0, waveSize);
    source += kPreamble;
    const auto params = [](std::string& out, std::string_view kind)
    {
        out += std::format("struct {}\n{{\n    float4 Position : SV_Position;\n", kind);
        for (uint32_t param = 0; param < kParams; ++param)
        {
            out += std::format("    float4 P{} : TEXCOORD{};\n", param, param);
        }
        out += "};\n";
    };
    std::string signature;
    std::string profile;
    std::string inputs;
    switch (m_options.Stage)
    {
    case ShaderStage::Vertex:
        params(source, "VsOut");
        signature = "VsOut main(uint vertexId : SV_VertexID, uint instanceId : SV_InstanceID)";
        inputs = "    VsOut o = (VsOut)0;\n";
        profile = "vs_6_0";
        m_vgprs.insert(0);
        m_vgprs.insert(1);
        break;
    case ShaderStage::Pixel:
        params(source, "PsIn");
        source += "struct PsOut\n{\n";
        for (uint32_t target = 0; target < 8; ++target)
        {
            source += std::format("    float4 Target{} : SV_Target{};\n", target, target);
        }
        source += "};\n";
        signature = "PsOut main(PsIn input)";
        inputs = "    PsOut o = (PsOut)0;\n";
        profile = "ps_6_0";
        break;
    case ShaderStage::Compute:
        if (m_usesLds)
        {
            source += std::format("groupshared uint g_lds[{}];\n", kLdsWords);
        }
        signature = std::format("[numthreads({}, {}, {})]\nvoid main(uint3 threadId : SV_GroupThreadID, uint3 groupId "
                                ": SV_GroupID)",
                                m_options.ThreadGroup.at(0), m_options.ThreadGroup.at(1), m_options.ThreadGroup.at(2));
        profile = "cs_6_0";
        for (uint32_t index = 0; index < 3; ++index)
        {
            m_vgprs.insert(index);
        }
        break;
    }
    // User SGPRs the code reads come from the draw's user data; a compute shader's group ID follows them.
    const uint32_t userSgprs =
        m_options.Stage == ShaderStage::Compute ? std::min(m_options.UserSgprs, kUserSgprs) : kUserSgprs;
    std::string prologue;
    for (const uint32_t index : m_sgprs)
    {
        if (index < userSgprs)
        {
            m_usesMemory = true;
            prologue += std::format("    s{} = MemLoad(userData + {}u);\n", index, index * 4);
        }
    }
    if (!prologue.empty())
    {
        prologue = std::format("    uint64_t userData = U64(g_userData.x, g_userData.y) + {}u;\n",
                               UserDataOffset(m_options.Stage)) +
                   prologue;
    }
    if (m_options.Stage == ShaderStage::Compute)
    {
        uint32_t next = m_options.UserSgprs;
        for (uint32_t index = 0; index < 3; ++index)
        {
            if (((m_options.GroupIds >> index) & 1U) != 0)
            {
                m_sgprs.insert(next);
                prologue += std::format("    s{} = groupId.{};\n", next++, std::string_view{"xyz"}.at(index));
            }
        }
    }
    if (m_usesMemory)
    {
        source += MemoryPreamble();
    }
    // Pixel shaders with untranslated instructions show it.
    const bool fallback = m_options.Stage == ShaderStage::Pixel && !m_unsupported.empty();

    source += signature;
    source += "\n{\n";
    source += inputs;
    source += "    uint hostLane = WaveGetLaneIndex();\n";
    source += std::format("    g_lane = hostLane & {}u;\n    g_wave = hostLane / {}u;\n", waveSize - 1, waveSize);
    for (const uint32_t index : m_sgprs)
    {
        source += std::format("    uint s{} = 0u;\n", index);
    }
    for (const uint32_t index : m_vgprs)
    {
        source += std::format("    uint v{} = 0u;\n", index);
    }
    source += "    uint vcc_lo = 0u;\n    uint vcc_hi = 0u;\n    uint m0 = 0u;\n    bool scc = false;\n";
    source += "    uint2 initial = Ballot(true);\n    uint exec_lo = initial.x;\n    uint exec_hi = initial.y;\n";
    source += "    bool act = true;\n";
    switch (m_options.Stage)
    {
    case ShaderStage::Vertex:
        source += "    v0 = vertexId;\n    v1 = instanceId;\n";
        break;
    case ShaderStage::Compute:
        source += "    v0 = threadId.x;\n    v1 = threadId.y;\n    v2 = threadId.z;\n";
        break;
    default:
        break;
    }
    source += prologue;
    source +=
        std::format("    uint pc = 0u;\n    uint steps = 0u;\n    [loop] while (pc != {}u && steps < {}u)\n    {{\n"
                    "        steps++;\n        switch (pc)\n        {{\n",
                    kEnd, kMaxSteps);
    source += m_body;
    source += std::format("        default:\n            pc = {}u;\n            break;\n        }}\n    }}\n", kEnd);
    if (fallback)
    {
        source += "    o.Target0 = float4(1.0f, 0.0f, 1.0f, 1.0f);\n";
    }
    if (m_options.Stage != ShaderStage::Compute)
    {
        source += "    return o;\n";
    }
    source += "}\n";

    HlslShader shader;
    shader.Source = std::move(source);
    shader.Profile = profile;
    shader.Wave64 = m_wave64;
    shader.Unsupported.assign(m_unsupported.begin(), m_unsupported.end());
    return shader;
}

// Whether code runs 64 lanes a wave: it treats EXEC or VCC as 64-bit.
bool IsWave64(std::span<const Decoded> program)
{
    for (const auto& decoded : program)
    {
        const std::string_view name = decoded.Name;
        const uint32_t word = decoded.Instruction.Words.front();
        if (name.find("exec_b64") != std::string_view::npos || name.find("saveexec_b64") != std::string_view::npos ||
            name.find("wrexec_b64") != std::string_view::npos)
        {
            return true;
        }
        const bool scalar =
            decoded.Instruction.Encoding == Rdna2Encoding::Sop1 || decoded.Instruction.Encoding == Rdna2Encoding::Sop2;
        if (scalar && name.ends_with("_b64"))
        {
            const uint32_t sdst = Bits(word, 16, 7);
            const uint32_t src0 = Bits(word, 0, 8);
            const uint32_t src1 = Bits(word, 8, 8);
            const auto special = [](uint32_t code) { return code == kExecLo || code == kVccLo; };
            if (special(sdst) || special(src0) ||
                (decoded.Instruction.Encoding == Rdna2Encoding::Sop2 && special(src1)))
            {
                return true;
            }
        }
    }
    return false;
}
} // namespace

std::optional<HlslShader> TranslateRdna2(std::span<const uint32_t> code, const Rdna2TranslateOptions& options)
{
    // The whole program, past its first s_endpgm (branches can lead beyond it), to s_code_end padding.
    std::vector<Decoded> program;
    uint32_t offset = 0;
    std::span<const uint32_t> rest = code;
    constexpr uint16_t kCodeEnd = 31;
    while (!rest.empty())
    {
        const auto instruction = DecodeRdna2(rest);
        const auto opcode = instruction ? FindRdna2Opcode(instruction->Encoding, instruction->Opcode) : std::nullopt;
        if (!opcode)
        {
            break;
        }
        if (instruction->Encoding == Rdna2Encoding::Sopp && instruction->Opcode == kCodeEnd)
        {
            break;
        }
        program.push_back(Decoded{.Offset = offset, .Instruction = *instruction, .Name = opcode->Mnemonic});
        offset += ToU32(instruction->Words.size() * 4);
        rest = rest.subspan(instruction->Words.size());
    }
    const bool ends =
        std::ranges::any_of(program, [](const Decoded& decoded) { return decoded.Name.starts_with("s_endpgm"); });
    if (program.empty() || !ends)
    {
        return std::nullopt;
    }
    const bool wave64 = IsWave64(program);
    Translator translator(options, std::move(program), wave64);
    return translator.Run();
}
} // namespace OpenEra::Graphics
