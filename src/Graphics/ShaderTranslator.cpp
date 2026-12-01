#include "ShaderTranslator.h"

#include <cstdint>
#include <cstring>
#include <optional>

namespace OpenEra::Graphics
{
namespace
{
std::optional<uint32_t> ReadWord(std::span<const std::byte> bytes, size_t offset) noexcept
{
    if (offset > bytes.size() || bytes.size() - offset < sizeof(uint32_t))
    {
        return std::nullopt;
    }
    uint32_t value = 0;
    std::memcpy(&value, bytes.subspan(offset).data(), sizeof(value));
    return value;
}
} // namespace

bool IsNativeShader(std::span<const std::byte> container) noexcept
{
    constexpr size_t kHeaderBytes = 0x20;
    constexpr size_t kPartCountOffset = 0x1C;
    constexpr size_t kPartHeaderBytes = 8;
    constexpr size_t kProgramHeaderBytes = 24;
    // "DXBC", "DXIL" and "XDAT" as little-endian words.
    constexpr uint32_t kDxbc = 0x4342'5844;
    constexpr uint32_t kDxil = 0x4C49'5844;
    constexpr uint32_t kXdat = 0x5441'4458;
    const auto parts = ReadWord(container, kPartCountOffset);
    if (container.size() < kHeaderBytes || ReadWord(container, 0) != kDxbc || !parts)
    {
        return false;
    }
    for (size_t part = 0; part < *parts; ++part)
    {
        const auto offset = ReadWord(container, kHeaderBytes + (part * sizeof(uint32_t)));
        if (!offset)
        {
            return false;
        }
        if (ReadWord(container, *offset) == kDxil)
        {
            return ReadWord(container, static_cast<size_t>(*offset) + kPartHeaderBytes + kProgramHeaderBytes) == kXdat;
        }
    }
    return false;
}

ShaderTranslation TranslateNativeShader(std::span<const std::byte> container)
{
    if (!IsNativeShader(container))
    {
        return {.Dxil = {}, .Reason = "not a native console shader"};
    }
    return {.Dxil = {}, .Reason = "console GPU code isn't translated to DXIL yet (#56)"};
}
} // namespace OpenEra::Graphics
