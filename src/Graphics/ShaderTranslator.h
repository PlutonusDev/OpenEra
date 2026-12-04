#pragma once

#include <cstddef>
#include <span>
#include <string>
#include <vector>

namespace OpenEra::Graphics
{
// Whether a shader is a native console program: a DXBC container whose DXIL part has "XDAT", the console
// compiler's index of native GPU code, right after its 24-byte program header where LLVM bitcode would be; or a
// bare program (WriteBareProgram).
// No desktop driver takes these, whatever its GPU.
[[nodiscard]] bool IsNativeShader(std::span<const std::byte> container) noexcept;

// A native shader translated to a DXIL container, or why it couldn't be (Dxil empty).
struct ShaderTranslation
{
    std::vector<std::byte> Dxil;
    std::string Reason;
    std::string Detail;                   // The compiler's first error, if that's the reason.
    std::vector<std::string> Unsupported; // Native instructions translated as nothing.
};

// Translates a native console shader to DXIL that any desktop driver takes. Shaders that carry DXIL beside
// their native code, using only DXIL operations, come back as a desktop container of it. Other vertex, pixel
// and compute shaders have their RDNA2 code recompiled (TranslateRdna2, then the DirectX Shader Compiler).
[[nodiscard]] ShaderTranslation TranslateNativeShader(std::span<const std::byte> container);
} // namespace OpenEra::Graphics
