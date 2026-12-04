#pragma once

#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

namespace OpenEra::Graphics
{
// A compiled DXIL container, or the compiler's errors (Dxil empty).
struct CompiledShader
{
    std::vector<std::byte> Dxil;
    std::string Errors;
};

// Whether the DirectX Shader Compiler (dxcompiler.dll, with dxil.dll to sign its output) can be loaded:
// beside the executable, or from the Windows SDK's redistributables.
[[nodiscard]] bool ShaderCompilerAvailable() noexcept;

// Compiles HLSL with the DirectX Shader Compiler: entry point "main", the given profile ("ps_6_0", ...). Compiles
// running at once share the memory free when the first started; one waits until its estimated share is free.
[[nodiscard]] CompiledShader CompileHlsl(std::string_view source, std::string_view profile);

// Whether a compile is waiting for memory, so other work is better started than another large compile.
[[nodiscard]] bool CompilesWaitingForMemory() noexcept;
} // namespace OpenEra::Graphics
