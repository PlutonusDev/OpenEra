#pragma once

#include <cstdint>
#include <span>
#include <string>
#include <string_view>

namespace OpenEra::Core
{
class Logger;
}

namespace OpenEra::Kernel
{
class ShimModule;
}

namespace OpenEra::Loader
{
// Called once, after the crash is logged, with its description.
using CrashCallback = void (*)(void* context, std::string_view description) noexcept;

// Installs OpenEra's unhandled-exception filter for a title. When an exception in any thread
// isn't handled, it logs the exception, where it happened and the thread. Then the title's own
// filter runs (SetUnhandledExceptionFilter is shimmed to chain it). Unless that resumes the
// title, `callback` runs once. Without a title filter the process ends with the exception code,
// instead of showing Windows' crash dialog.
void ArmCrashReporting(Core::Logger& logger, CrashCallback callback, void* context) noexcept;
// Restores the filter that was installed before arming.
void DisarmCrashReporting() noexcept;

// SetUnhandledExceptionFilter: while armed, a title's filter is kept and chained after OpenEra's.
[[nodiscard]] bool AddCrashExports(Kernel::ShimModule& kernel32);

// "game.exe+0x1a2b" for an address in a title or host module, or the bare address.
[[nodiscard]] std::string DescribeCodeAddress(uint64_t address);
// "0xC0000005 (access violation writing 0x0) at game.exe+0x1a2b", from an exception record's
// code, address and parameters.
[[nodiscard]] std::string DescribeException(uint32_t code, uint64_t address, std::span<const uint64_t> parameters);

// OpenEra's filter, for tests: takes EXCEPTION_POINTERS* and returns an EXCEPTION_* disposition.
[[nodiscard]] long FilterUnhandledException(void* exception) noexcept;
} // namespace OpenEra::Loader
