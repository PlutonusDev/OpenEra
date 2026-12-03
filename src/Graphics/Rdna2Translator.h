#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace OpenEra::Graphics
{
enum class ShaderStage : uint8_t
{
    Vertex,
    Pixel,
    Compute,
};

struct Rdna2TranslateOptions
{
    ShaderStage Stage = ShaderStage::Compute;
    std::array<uint32_t, 3> ThreadGroup{64, 1, 1}; // Compute only.
    // Compute: user SGPRs before the thread group ID (s[UserSgprs + 0..2]).
    uint32_t UserSgprs = 0;
};

// What native code becomes. Inputs, as the translator lays them out:
// - Vertex: v0 is the vertex index, v1 the instance index. Exports pos0 and param0..30 are its outputs.
// - Pixel: params 0..30 are read with v_interp_*; exports mrt0..7 and mrtz are its outputs.
// - Compute: v0..v2 are the thread's index in its group, s[UserSgprs + 0..2] the group's index.
struct HlslShader
{
    std::string Source;
    std::string Profile; // "vs_6_0", ...
    bool Wave64 = false;
    // Instructions with no translation, by mnemonic: they do nothing, and a pixel shader with any outputs magenta.
    std::vector<std::string> Unsupported;
};

// HLSL for native code; nothing if it doesn't decode.
[[nodiscard]] std::optional<HlslShader> TranslateRdna2(std::span<const uint32_t> code,
                                                       const Rdna2TranslateOptions& options);
} // namespace OpenEra::Graphics
