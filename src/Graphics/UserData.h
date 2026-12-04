#pragma once

#include <array>
#include <cstdint>
#include <map>
#include <span>
#include <string>
#include <vector>

#include "Graphics/NativeProgram.h"
#include "Graphics/Rdna2Translator.h"

namespace OpenEra::Graphics
{
// What a command list last set for one root parameter.
struct RootArgument
{
    uint64_t Address = 0; // Root descriptors and descriptor tables.
    std::vector<uint32_t> Constants;
};
using RootArguments = std::map<uint32_t, RootArgument>;

// The user data each stage of a pipeline made from native shaders reads, from their FSSM blocks.
struct PipelineUserData
{
    bool IsCompute = false;
    std::vector<UserDataEntry> Vertex;
    std::vector<UserDataEntry> Pixel;
    std::vector<UserDataEntry> Compute;
    std::wstring Shaders; // Each stage and the start of its shader's hash, to mark its work for DRED.
};

void SetRootConstants(RootArguments& arguments, uint32_t parameter, std::span<const uint32_t> values, uint32_t offset);

// A stage's user SGPRs: root arguments where its native code expects them. Descriptor tables are left zero:
// their GPU handles aren't title addresses of console descriptors yet.
[[nodiscard]] std::array<uint32_t, kUserSgprs> StageUserSgprs(std::span<const UserDataEntry> entries,
                                                              const RootArguments& arguments);
} // namespace OpenEra::Graphics
