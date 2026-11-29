#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>

namespace OpenEra::Kernel
{
class ShimRegistry;
class StubRegistry;

// What the Gaming Runtime reports about the running title.
enum class DeviceType : uint32_t // NOLINT(performance-enum-size): ABI type.
{
    Unknown = 0x00,
    Pc = 0x01,
    XboxOne = 0x02,
    XboxScarlettAnaconda = 0x07, // Xbox Series X.
};

struct GameRuntimeTitle
{
    std::optional<uint32_t> TitleId; // From MicrosoftGame.config.
    DeviceType Device = DeviceType::Unknown;
};

// Set by the launcher for the title being run; the default reports no title id.
void SetGameRuntimeTitle(const GameRuntimeTitle& title) noexcept;
[[nodiscard]] GameRuntimeTitle CurrentGameRuntimeTitle() noexcept;

namespace Gdk
{
// XGameGetXboxTitleId, XSystemGetConsoleId and XSystemGetXboxLiveSandboxId.
int32_t GameGetXboxTitleId(uint32_t* titleId) noexcept;
int32_t SystemGetConsoleId(size_t size, char* consoleId, size_t* used) noexcept;
int32_t SystemGetXboxLiveSandboxId(size_t size, char* sandboxId, size_t* used) noexcept;
} // namespace Gdk
// From MicrosoftGame.config: a hex title id ("1A2B3C4D", optionally 0x-prefixed).
[[nodiscard]] std::optional<uint32_t> ParseTitleId(std::string_view text) noexcept;
// From an executable's TargetDeviceFamily: "Scarlett", "XboxOne" or "PC".
[[nodiscard]] DeviceType DeviceForFamily(std::string_view family) noexcept;

// xgameruntime.dll: XGameRuntimeInitialize / Uninitialize / IsFeatureAvailable,
// XGameGetXboxTitleId, XSystemGetDeviceType / GetConsoleId / GetXboxLiveSandboxId,
// the XTaskQueue and XAsync families (Gdk::TaskQueue*, Gdk::Async*), and the entry points titles
// look up at run time (RuntimeInterfaces.h), which record into `stubs`.
bool RegisterGameRuntimeShims(ShimRegistry& shims, StubRegistry* stubs = nullptr);
} // namespace OpenEra::Kernel
