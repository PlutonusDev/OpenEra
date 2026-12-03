// Where root arguments land in a stage's user SGPRs.
#include <array>
#include <cstdint>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "Graphics/UserData.h"

using namespace OpenEra::Graphics;

TEST_CASE("User SGPRs hold root constants and root descriptors where the native code reads them", "[rdna2]")
{
    RootArguments arguments;
    const std::array<uint32_t, 3> constants{7, 8, 9};
    SetRootConstants(arguments, 0, constants, 1);
    arguments[2].Address = 0x1234'5678'9ABC'DEF0;
    arguments[3].Address = 0x4000;

    const std::vector<UserDataEntry> entries{
        {.Kind = 0, .Offset = 0, .Count = 4, .Register = 500, .Location = (0U << 8) | 2},
        {.Kind = 1, .Offset = 0, .Count = 2, .Register = 0, .Location = (2U << 8) | 10},
        {.Kind = 3, .Offset = 0, .Count = 1, .Register = 0, .Location = (3U << 8) | 12},
        {.Kind = 1, .Offset = 0, .Count = 2, .Register = 1, .Location = (5U << 8) | 14}, // Not set.
        {.Kind = 1, .Offset = 0, .Count = 2, .Register = 2, .Location = (2U << 8) | 31}, // Past the last SGPR.
    };
    const auto sgprs = StageUserSgprs(entries, arguments);
    CHECK(sgprs.at(2) == 0);
    CHECK(sgprs.at(3) == 7);
    CHECK(sgprs.at(4) == 8);
    CHECK(sgprs.at(5) == 9);
    CHECK(sgprs.at(6) == 0);
    CHECK(sgprs.at(10) == 0x9ABC'DEF0);
    CHECK(sgprs.at(11) == 0x1234'5678);
    CHECK(sgprs.at(12) == 0);
    CHECK(sgprs.at(14) == 0);
    CHECK(sgprs.at(31) == 0x9ABC'DEF0);
}
