#pragma once

namespace OpenEra::Kernel
{
class ShimModule;
} // namespace OpenEra::Kernel

namespace OpenEra::Graphics
{
// xg_xs.dll, the console's texture layout library: titles ask it which swizzle mode a texture should use
// (XGSuggestSwizzleMode), and for a texture computer (XGCreateTextureComputer) that gives its size, where each
// mip and slice lies, element offsets, its 64 KiB tiling, and copies linear data into tiled memory and back.
// Served from TextureLayout.
bool AddTextureComputerExports(Kernel::ShimModule& module);
} // namespace OpenEra::Graphics
