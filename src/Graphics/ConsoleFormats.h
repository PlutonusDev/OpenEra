#pragma once

#include <cstdint>

namespace OpenEra::Graphics
{
// DXGI formats only the console has, in the gap the desktop leaves between 116 and 129. Named as the
// open-source DirectXTex library (MIT) names them in its DDS support.
// NOLINTNEXTLINE(performance-enum-size): DXGI_FORMAT values.
enum class ConsoleFormat : uint32_t
{
    D16UnormS8Uint = 118,     // 16-bit depth and 8-bit stencil.
    R16UnormX8Typeless = 119, // Its depth, for shader reads.
    X16TypelessG8Uint = 120,  // Its stencil, for shader reads.
};

// The desktop format a console format is created and viewed as; any other format as it is. The 16-bit depth
// formats become their 24-bit desktop equivalents: the same planes, with more depth precision.
[[nodiscard]] uint32_t DesktopFormat(uint32_t format) noexcept;
} // namespace OpenEra::Graphics
