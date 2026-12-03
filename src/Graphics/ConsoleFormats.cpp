#include "ConsoleFormats.h"

namespace OpenEra::Graphics
{
uint32_t DesktopFormat(uint32_t format) noexcept
{
    // DXGI_FORMAT_D24_UNORM_S8_UINT, DXGI_FORMAT_R24_UNORM_X8_TYPELESS and DXGI_FORMAT_X24_TYPELESS_G8_UINT.
    constexpr uint32_t kD24UnormS8Uint = 45;
    constexpr uint32_t kR24UnormX8Typeless = 46;
    constexpr uint32_t kX24TypelessG8Uint = 47;
    switch (static_cast<ConsoleFormat>(format))
    {
    case ConsoleFormat::D16UnormS8Uint:
        return kD24UnormS8Uint;
    case ConsoleFormat::R16UnormX8Typeless:
        return kR24UnormX8Typeless;
    case ConsoleFormat::X16TypelessG8Uint:
        return kX24TypelessG8Uint;
    default:
        return format;
    }
}
} // namespace OpenEra::Graphics
