#pragma once

namespace OpenEra::Kernel
{
class ShimRegistry;
class StubRegistry;

// XCRDAPI.dll: console DirectStorage. DStorageGetFactory hands back a stand-in factory whose queues
// and other objects are recorded until each method is mapped from observed calls (#56).
[[nodiscard]] bool RegisterStorageShims(ShimRegistry& shims, StubRegistry* stubs);
} // namespace OpenEra::Kernel
