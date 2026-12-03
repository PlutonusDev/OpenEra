// Console-only formats and the desktop formats that stand in for them.
#include <cstdint>

#include <catch2/catch_test_macros.hpp>

#include "Graphics/ConsoleFormats.h"

using OpenEra::Graphics::DesktopFormat;

TEST_CASE("Console 16-bit depth formats become the desktop's 24-bit ones", "[graphics][formats]")
{
    CHECK(DesktopFormat(118) == 45); // D16_UNORM_S8_UINT to D24_UNORM_S8_UINT.
    CHECK(DesktopFormat(119) == 46); // R16_UNORM_X8_TYPELESS to R24_UNORM_X8_TYPELESS.
    CHECK(DesktopFormat(120) == 47); // X16_TYPELESS_G8_UINT to X24_TYPELESS_G8_UINT.
}

TEST_CASE("Desktop formats are left as they are", "[graphics][formats]")
{
    for (const uint32_t format : {0U, 28U, 40U, 45U, 55U, 87U, 115U, 116U, 117U, 130U})
    {
        CHECK(DesktopFormat(format) == format);
    }
}
