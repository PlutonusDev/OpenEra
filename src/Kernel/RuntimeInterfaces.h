#pragma once

namespace OpenEra::Kernel
{
class ShimModule;
class StubRegistry;

// The entry points GDK titles find in xgameruntime.dll with GetProcAddress, instead of importing the
// documented functions (#101). Observed at run time, as CONTRIBUTING's "Observing undocumented
// console interfaces" describes:
// - InitializeApiImplEx2(first, second, flags, reserved): called before the title's first runtime
//   call and again each time it failed. Succeeds; the two version-like values are recorded.
// - QueryApiImpl(api, interface, out): called once per runtime API family with two GUID pointers.
//   Returns a recording stand-in for that pair, whose slots are recorded until they're mapped.
// - InitializeApiImpl, InitializeApiImplEx, UninitializeApiImpl and XErrorReport: looked up but not
//   called. The title only initializes when all six are found, so they're exported and record calls.
[[nodiscard]] bool ExportRuntimeInterfaces(ShimModule& runtime);

// Where the stand-ins record their calls; null stops recording.
void SetRuntimeInterfaceStubs(StubRegistry* stubs) noexcept;
} // namespace OpenEra::Kernel
