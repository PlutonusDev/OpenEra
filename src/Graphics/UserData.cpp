#include "UserData.h"

#include <algorithm>

namespace OpenEra::Graphics
{
void SetRootConstants(RootArguments& arguments, uint32_t parameter, std::span<const uint32_t> values, uint32_t offset)
{
    auto& constants = arguments[parameter].Constants;
    if (constants.size() < offset + values.size())
    {
        constants.resize(offset + values.size());
    }
    std::ranges::copy(values, constants.begin() + offset);
}

[[gsl::suppress("type.1")]] std::array<uint32_t, kUserSgprs> StageUserSgprs(std::span<const UserDataEntry> entries,
                                                                            const RootArguments& arguments)
{
    std::array<uint32_t, kUserSgprs> sgprs{};
    const auto set = [&sgprs](uint32_t index, uint32_t value) noexcept
    {
        if (index < sgprs.size())
        {
            sgprs.at(index) = value;
        }
    };
    for (const auto& entry : entries)
    {
        const uint32_t sgpr = entry.Location & 0xFF;
        const auto found = arguments.find((entry.Location >> 8) & 0xFF);
        if (found == arguments.end())
        {
            continue;
        }
        const RootArgument& argument = found->second;
        switch (static_cast<UserDataKind>(entry.Kind))
        {
        case UserDataKind::RootConstants:
            for (uint32_t index = 0; index < entry.Count && index < argument.Constants.size(); ++index)
            {
                set(sgpr + index, argument.Constants.at(index));
            }
            break;
        case UserDataKind::RootDescriptor:
            set(sgpr, static_cast<uint32_t>(argument.Address));
            set(sgpr + 1, static_cast<uint32_t>(argument.Address >> 32));
            break;
        default:
            break;
        }
    }
    return sgprs;
}
} // namespace OpenEra::Graphics
