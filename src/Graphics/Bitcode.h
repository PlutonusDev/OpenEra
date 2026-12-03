#pragma once

#include <cstddef>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace OpenEra::Graphics
{
// The functions an LLVM bitcode module (a DXIL program's) declares without defining: its intrinsics, such as
// "dx.op.sample.f32". Read from the module's function records and value symbol table, following the LLVM
// bitstream format. Nothing if the module can't be read.
[[nodiscard]] std::optional<std::vector<std::string>> DeclaredFunctions(std::span<const std::byte> bitcode) noexcept;
} // namespace OpenEra::Graphics
