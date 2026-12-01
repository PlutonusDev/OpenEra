#pragma once

namespace OpenEra::Kernel
{
class ShimRegistry;

// GameInput.dll: the GameInput API is the same on PC and console, so titles get the host's own GameInput.
// Console builds import GameInputCreate by ordinal 1.
[[nodiscard]] bool RegisterGameInputShims(ShimRegistry& shims);
} // namespace OpenEra::Kernel
