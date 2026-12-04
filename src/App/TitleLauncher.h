#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "Loader/GameConfig.h"

namespace OpenEra::Core
{
class Logger;
} // namespace OpenEra::Core

namespace OpenEra::App
{
inline constexpr std::string_view kConfigFileName = "MicrosoftGame.config";

enum class LaunchError : uint8_t
{
    None,
    NotAFolder,
    PackagedInput, // An .xvc / .msixvc package: OpenEra never decrypts or unpacks them.
    NoConfig,
    BadConfig,
    NoExecutable,
    BadExecutablePath,
    LoadFailed,
    StartFailed,
};

[[nodiscard]] std::string_view ToString(LaunchError error) noexcept;

struct TitleConfigResult
{
    LaunchError Error = LaunchError::None;
    std::optional<Loader::GameConfig> Config; // Set exactly when Error == LaunchError::None.
};

// Reads MicrosoftGame.config from an unpacked title folder.
[[nodiscard]] TitleConfigResult ReadTitleConfig(const std::filesystem::path& folder, Core::Logger& logger);

struct LaunchOptions
{
    std::filesystem::path Folder;
    std::string ExecutableId;            // Empty: Loader::SelectExecutable's choice.
    bool Start = true;                   // False: map and link only.
    std::filesystem::path TlsSlot;       // Empty: next to the running executable.
    std::filesystem::path WorkDirectory; // Empty: OpenEra under the temp directory.
    // Where the title's writes go (the folder itself is never modified).
    // Empty: Overlay in App::TitleDataDirectory(identity).
    std::filesystem::path OverlayDirectory;
    // Arguments for the title's own command line, after its executable.
    std::vector<std::wstring> Arguments;
    // Where this run's summary.txt is kept current (see RunReport.h). Empty: no report.
    std::filesystem::path ReportDirectory;
    // OpenEra's version, for the report and the splash.
    std::string OpenEraVersion;
    // Show the splash over a console title's window while it starts (see Splash.h).
    bool Splash = false;
    // Show the performance overlay from the start (Shift+F1 toggles it; see PerformanceOverlay.h).
    bool ShowPerformance = false;
};

struct LaunchResult
{
    LaunchError Error = LaunchError::None;
    std::string Executable;           // Name from the config.
    std::optional<uint32_t> ExitCode; // Set when the entry point ran and returned.
    bool ExitRequested = false;       // The title ended "the process" itself (ExitProcess, exit).
    // Title threads were still running, so the title was left loaded: the
    // caller should end the process without tearing down around them.
    bool LeftRunning = false;
};

// Loads a title folder's main executable with its own DLLs, links it, and
// (with Start) runs its start-up and entry point. Logs the unimplemented-call
// summary at the end.
[[nodiscard]] LaunchResult RunTitleFolder(const LaunchOptions& options, Core::Logger& logger);
} // namespace OpenEra::App
