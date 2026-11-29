#include "Recording.h"

#include <bit>
#include <format>

#include <Windows.h>

namespace OpenEra::Kernel
{
std::string FormatGuid(const GuidBytes& id)
{
    const auto& bytes = id.Data4;
    return std::format("{{{:08X}-{:04X}-{:04X}-{:02X}{:02X}-{:02X}{:02X}{:02X}{:02X}{:02X}{:02X}}}", id.Data1, id.Data2,
                       id.Data3, bytes.at(0), bytes.at(1), bytes.at(2), bytes.at(3), bytes.at(4), bytes.at(5),
                       bytes.at(6), bytes.at(7));
}

std::string DescribeArgument(uint64_t value)
{
    const auto* const object = std::bit_cast<const void*>(value);
    MEMORY_BASIC_INFORMATION info{};
    if (value > 0xFFFF && VirtualQuery(object, &info, sizeof(info)) != 0 && info.State == MEM_COMMIT &&
        (info.Protect & (PAGE_NOACCESS | PAGE_GUARD)) == 0 &&
        std::bit_cast<uint64_t>(info.BaseAddress) + info.RegionSize - value >= sizeof(GuidBytes))
    {
        const GuidBytes peek = *static_cast<const GuidBytes*>(object);
        return std::format("{:#x} -> {}", value, FormatGuid(peek));
    }
    return std::format("{:#x}", value);
}
} // namespace OpenEra::Kernel
