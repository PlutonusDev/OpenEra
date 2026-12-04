#pragma once

#include <cstdint>
#include <span>

namespace OpenEra::Kernel
{
// Instructions the console's CPU (AMD Zen 2) runs that a desktop CPU may not, emulated when they fault, so
// titles run on Intel and AMD CPUs alike:
// - CLZERO (0F 01 FC) zeroes the 64-byte cache line at rAX. Titles clear memory with it in a loop
//   (CLZERO; ADD RAX, 40h; CMP RAX, reg; JB back), which is recognised and run in one go.
// - MONITORX (0F 01 FA) and MWAITX (0F 01 FB) wait for a write to an address or a timeout. Titles spin on them;
//   both do nothing here, so the spin goes round again at once.
// Installs a first vectored exception handler once; later calls do nothing.
void InstallCpuEmulation() noexcept;

// Emulates the instruction at `code` (the bytes from rip on) if it's one handled here, updating the general
// registers (by x86 number: RAX 0 ... R15 15), rip and the flags; false otherwise. Exposed for tests.
[[nodiscard]] bool EmulateInstruction(std::span<const uint8_t> code, std::span<uint64_t, 16> registers, uint64_t& rip,
                                      uint64_t& flags) noexcept;
} // namespace OpenEra::Kernel
