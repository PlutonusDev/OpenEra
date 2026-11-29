#pragma once

#include <array>
#include <compare>
#include <cstdint>
#include <string>

namespace OpenEra::Kernel
{
// A GUID as it's laid out in memory.
struct GuidBytes
{
    uint32_t Data1 = 0;
    uint16_t Data2 = 0;
    uint16_t Data3 = 0;
    std::array<uint8_t, 8> Data4{};

    auto operator<=>(const GuidBytes&) const = default;
};
static_assert(sizeof(GuidBytes) == 16);

constexpr GuidBytes MakeGuid(uint32_t first, uint16_t second, uint16_t third, std::array<uint8_t, 8> rest) noexcept
{
    return {.Data1 = first, .Data2 = second, .Data3 = third, .Data4 = rest};
}

// "{XXXXXXXX-XXXX-XXXX-XXXX-XXXXXXXXXXXX}".
[[nodiscard]] std::string FormatGuid(const GuidBytes& id);

// A register argument for the stub log: its value and, if it points at readable memory, the
// first 16 bytes there read as a GUID (an interface ID, or the start of a structure).
[[nodiscard]] std::string DescribeArgument(uint64_t value);
} // namespace OpenEra::Kernel
