// openera: command-line launcher for unpacked title folders.
#include <algorithm>
#include <array>
#include <bit>
#include <charconv>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <iostream>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <Windows.h>

#include "App/LogWindow.h"
#include "App/RunReport.h"
#include "App/Settings.h"
#include "App/TitleLauncher.h"
#include "Core/Config.h"
#include "Core/Logger.h"
#include "Graphics/AdapterSelection.h"
#include "Graphics/ShaderCache.h"
#include "Loader/GameConfig.h"
#include "Loader/ImageInitializer.h"

// A title's executable gets TLS slot 0. OpenEra's own TLS leaves it before main, while nothing holds a
// thread-local address yet.
// Runs before main on purpose; the lambda catches everything.
#pragma warning(suppress : 26426)                             // i.22: it calls a function on purpose.
[[maybe_unused]] const bool kTlsSlotZeroFreed = []() noexcept // NOLINT(bugprone-throwing-static-initialization)
{
    try
    {
        return OpenEra::Loader::ImageInitializer::FreeTlsSlotZero(
            OpenEra::Loader::ImageInitializer::DefaultTlsSlotPath(),
            std::filesystem::temp_directory_path() / "OpenEra");
    }
    catch (...)
    {
        return false; // Attaching a title's executable tries again.
    }
}();

// Ask hybrid-graphics drivers for the high-performance GPU, as NVIDIA (Optimus
// rendering policies) and AMD (PowerXpress) document. The drivers look for these
// exports in the process executable, which is openera.exe rather than the title.
extern "C"
{
    // NOLINTBEGIN(readability-identifier-naming): names fixed by the drivers.
    __declspec(dllexport) extern const DWORD NvOptimusEnablement = 1;
    __declspec(dllexport) extern const int AmdPowerXpressRequestHighPerformance = 1;
    // NOLINTEND(readability-identifier-naming)
}

namespace
{
using OpenEra::App::LaunchError;
using OpenEra::Core::Config;
using OpenEra::Core::ConfigIssue;
using OpenEra::Core::Logger;
using OpenEra::Core::LogLevel;
namespace Setting = OpenEra::App::Setting;

// Exit codes. After a title runs, openera exits with the title's own exit code.
constexpr int kExitSuccess = 0;
constexpr int kExitFailure = 1; // Unexpected error.
constexpr int kExitUsage = 2;
constexpr int kExitInput = 3;  // Not a folder, or a package.
constexpr int kExitConfig = 4; // MicrosoftGame.config missing or unusable, or no such executable.
constexpr int kExitLoad = 5;   // Loading or linking failed.
constexpr int kExitStart = 6;  // Start-up or the entry point failed.

#ifndef OPENERA_VERSION_STRING
#    define OPENERA_VERSION_STRING "unknown" // NOLINT(cppcoreguidelines-macro-usage): set by the build.
#endif
constexpr std::string_view kVersion = OPENERA_VERSION_STRING;

constexpr std::string_view kUsage = R"(Usage:
  openera run <title folder> [options] [-- <title arguments>]
                                         Load and start a title
  openera info <title folder>            Show what MicrosoftGame.config describes
  openera bake <title folder> [--scan] [--jobs <n>]
                                         Translate the title's console shaders ahead of time
  openera config [<title folder>]        List every setting, its value and where it came from
  openera --version                      Show the version

The title folder is an unpacked title: the folder containing MicrosoftGame.config.

Settings come from %LOCALAPPDATA%\OpenEra\openera.toml, then the title's own
%LOCALAPPDATA%\OpenEra\Titles\<identity>\openera.toml, then the command line.

Options:
  --set <key>=<value>   Override a setting (see openera config)
  --config <path>       Read user settings from this file instead
  --exe <Id>            Executable to start (title.executable)
  --no-start            Load and link only
  --gpu <choice>        auto, nvidia, amd, intel or an adapter index (graphics.gpu)
  --shaders <mode>      runtime, cache or off: when console shaders are translated (graphics.shaders)
  --log-level <level>   trace, info, warn or error (log.level)
  --log-file <path>     Also write the log to a file (log.file)
  --log-window          Also show the log in a window (log.window)
  --                    Pass the rest of the command line to the title

Baking translates the console shaders runs of the title have met, and with --scan any
stored uncompressed in its files, into %LOCALAPPDATA%\OpenEra\Titles\<identity>\Shaders.
Runs then use them; shaders still untranslated are skipped. --jobs sets how many threads
translate (default: one per processor, as far as free memory allows).
)";

struct CommandLine
{
    std::string Command;
    std::optional<std::filesystem::path> Folder;
    std::optional<std::filesystem::path> ConfigFile;
    std::vector<std::string> Overrides;       // key=value, in command-line order.
    std::vector<std::wstring> TitleArguments; // After --, for the title's own command line.
    bool Start = true;
    bool Scan = false; // bake: also look through the title's files.
    unsigned Jobs = 0; // bake: translating threads (0: one per processor, as memory allows).
};

std::string Narrow(const std::wstring& text)
{
    const int length = WideCharToMultiByte(CP_UTF8, 0, text.c_str(), -1, nullptr, 0, nullptr, nullptr);
    if (length <= 1)
    {
        return {};
    }
    std::string result(static_cast<size_t>(length), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.c_str(), -1, result.data(), length, nullptr, nullptr);
    result.pop_back(); // Terminator.
    return result;
}

std::string Assign(std::string_view key, const std::string& text)
{
    return std::format("{}={}", key, OpenEra::Core::FormatSettingValue(text));
}

std::optional<CommandLine> ParseCommandLine(const std::vector<std::wstring>& arguments)
{
    if (arguments.empty())
    {
        return std::nullopt;
    }
    CommandLine line;
    line.Command = Narrow(arguments.at(0));
    if (line.Command != "run" && line.Command != "info" && line.Command != "config" && line.Command != "bake")
    {
        return std::nullopt;
    }
    for (size_t index = 1; index < arguments.size(); ++index)
    {
        const std::string option = Narrow(arguments.at(index));
        const bool hasValue = index + 1 < arguments.size();
        if (option == "--")
        {
            for (size_t rest = index + 1; rest < arguments.size(); ++rest)
            {
                line.TitleArguments.push_back(arguments.at(rest));
            }
            break;
        }
        if (!option.starts_with("--") && !line.Folder)
        {
            line.Folder = arguments.at(index);
        }
        else if (option == "--no-start")
        {
            line.Start = false;
        }
        else if (option == "--log-window")
        {
            line.Overrides.push_back(std::string(Setting::kLogWindow) + "=true");
        }
        else if (option == "--set" && hasValue)
        {
            line.Overrides.push_back(Narrow(arguments.at(++index)));
        }
        else if (option == "--config" && hasValue)
        {
            line.ConfigFile = arguments.at(++index);
        }
        else if (option == "--exe" && hasValue)
        {
            line.Overrides.push_back(Assign(Setting::kExecutable, Narrow(arguments.at(++index))));
        }
        else if (option == "--gpu" && hasValue)
        {
            line.Overrides.push_back(Assign(Setting::kGpu, Narrow(arguments.at(++index))));
        }
        else if (option == "--shaders" && hasValue)
        {
            line.Overrides.push_back(Assign(Setting::kShaders, Narrow(arguments.at(++index))));
        }
        else if (option == "--scan" && line.Command == "bake")
        {
            line.Scan = true;
        }
        else if (option == "--jobs" && hasValue && line.Command == "bake")
        {
            const std::string jobs = Narrow(arguments.at(++index));
            const auto [end, error] = std::from_chars(jobs.data(), std::next(jobs.data(), std::ssize(jobs)), line.Jobs);
            if (error != std::errc{} || end != std::next(jobs.data(), std::ssize(jobs)))
            {
                return std::nullopt;
            }
        }
        else if (option == "--log-file" && hasValue)
        {
            line.Overrides.push_back(Assign(Setting::kLogFile, Narrow(arguments.at(++index))));
        }
        else if (option == "--log-level" && hasValue)
        {
            line.Overrides.push_back(Assign(Setting::kLogLevel, Narrow(arguments.at(++index))));
        }
        else
        {
            return std::nullopt;
        }
    }
    if (line.Command != "config" && !line.Folder)
    {
        return std::nullopt;
    }
    return line;
}

constexpr int ExitCodeFor(LaunchError error) noexcept
{
    switch (error)
    {
    case LaunchError::None:
        return kExitSuccess;
    case LaunchError::NotAFolder:
    case LaunchError::PackagedInput:
        return kExitInput;
    case LaunchError::NoConfig:
    case LaunchError::BadConfig:
    case LaunchError::NoExecutable:
    case LaunchError::BadExecutablePath:
        return kExitConfig;
    case LaunchError::LoadFailed:
        return kExitLoad;
    case LaunchError::StartFailed:
        return kExitStart;
    }
    return kExitFailure;
}

void Append(std::vector<ConfigIssue>& issues, std::vector<ConfigIssue> more)
{
    issues.insert(issues.end(), std::make_move_iterator(more.begin()), std::make_move_iterator(more.end()));
}

struct LoadedSettings
{
    std::vector<ConfigIssue> Issues;
    std::filesystem::path UserFile;
    std::optional<std::filesystem::path> TitleFile;
    std::optional<std::string> Identity; // The title's, when the config could be read.
};

// Defaults, the user's file, the title's file, then the command line.
LoadedSettings LoadSettings(Config& config, const CommandLine& line)
{
    LoadedSettings loaded;
    loaded.UserFile = line.ConfigFile.value_or(OpenEra::App::UserConfigPath());
    Append(loaded.Issues, config.LoadFile(loaded.UserFile));
    if (line.Folder)
    {
        // Only the identity is needed here; a broken config is reported when the title runs.
        Logger quiet;
        const auto title = OpenEra::App::ReadTitleConfig(*line.Folder, quiet);
        if (title.Config)
        {
            loaded.TitleFile = OpenEra::App::TitleDataDirectory(title.Config->IdentityName) / "openera.toml";
            loaded.Identity = title.Config->IdentityName;
            Append(loaded.Issues, config.LoadFile(*loaded.TitleFile));
        }
    }
    for (const auto& assignment : line.Overrides)
    {
        Append(loaded.Issues, config.ApplyOverride(assignment));
    }
    return loaded;
}

LogLevel LevelOf(const Config& config) noexcept
{
    try
    {
        const auto& level = config.GetString(Setting::kLogLevel);
        if (level == "trace")
        {
            return LogLevel::Trace;
        }
        if (level == "warn")
        {
            return LogLevel::Warn;
        }
        if (level == "error")
        {
            return LogLevel::Error;
        }
    }
    catch (const std::exception&)
    {
        return LogLevel::Info;
    }
    return LogLevel::Info;
}

int ShowInfo(const std::filesystem::path& folder, Logger& logger)
{
    const auto result = OpenEra::App::ReadTitleConfig(folder, logger);
    if (!result.Config)
    {
        return ExitCodeFor(result.Error);
    }
    const auto& config = *result.Config;
    const auto* selected = OpenEra::Loader::SelectExecutable(config);
    std::cout << std::format(
        "Title:        {} {}\nPublisher:    {}\nTitle ID:     {}\nDisplay name: {}\nExecutables:\n",
        config.IdentityName, config.Version, config.Publisher, config.TitleId, config.DisplayName);
    for (const auto& executable : config.Executables)
    {
        std::cout << std::format("  {} {}  Id={}  TargetDeviceFamily={}\n", &executable == selected ? '*' : ' ',
                                 executable.Name, executable.Id, executable.TargetDeviceFamily);
    }
    std::cout << "(* starts by default)\n";
    return kExitSuccess;
}

int ShowSettings(const Config& config, const LoadedSettings& loaded)
{
    std::cout << std::format("User settings:  {}\n", loaded.UserFile.string());
    if (loaded.TitleFile)
    {
        std::cout << std::format("Title settings: {}\n", loaded.TitleFile->string());
    }
    for (const auto& setting : config.Schema())
    {
        std::cout << std::format("\n{} = {}  ({})\n    {}\n", setting.Key, config.FormatValue(setting.Key),
                                 config.SourceOf(setting.Key), setting.Description);
        std::string details = std::format("    {}, default {}", OpenEra::Core::ToString(setting.Type),
                                          OpenEra::Core::FormatSettingValue(setting.Default));
        if (!setting.Choices.empty())
        {
            details += "; one of";
            for (const auto& choice : setting.Choices)
            {
                details += " " + choice;
            }
        }
        std::cout << details << '\n';
    }
    return kExitSuccess;
}

// With the log in its own window, a console that only openera uses (one
// Windows opened for it, rather than the terminal it was started from) just
// shows a blank window, so let it go.
void DetachOwnConsole() noexcept
{
    constexpr DWORD kProcessSlots = 2;
    std::array<DWORD, kProcessSlots> processes{};
    if (GetConsoleProcessList(processes.data(), kProcessSlots) == 1)
    {
        FreeConsole();
    }
}

struct RunOutcome
{
    int ExitCode = kExitSuccess;
    bool LeftRunning = false; // Title threads still running: end without tearing down.
};

// Where translated shaders are kept, and when they're used (graphics.shaders).
void ConfigureShaders(const Config& config, const std::optional<std::string>& identity, Logger& logger)
{
    const auto& text = config.GetString(Setting::kShaders);
    auto mode = OpenEra::Graphics::ParseShaderMode(text);
    if (!mode)
    {
        logger.Warn("Settings: {} \"{}\" isn't runtime, cache or off; using runtime", Setting::kShaders, text);
        mode = OpenEra::Graphics::ShaderMode::Runtime;
    }
    if (!identity)
    {
        return;
    }
    const auto directory = OpenEra::App::ShaderCacheDirectory(*identity);
    OpenEra::Graphics::ConfigureShaderCache(directory, *mode);
    logger.Info("Shaders: {}, translated shaders in {}", mode == OpenEra::Graphics::ShaderMode::Off ? "off" : text,
                directory.string());
}

// The opcodes untranslated native code uses, most used first: "<instructions> <encoding> <mnemonic>" a line.
void WriteOpcodeReport(const std::filesystem::path& path, const std::map<std::string, size_t>& opcodes)
{
    std::vector<std::pair<std::string, size_t>> sorted(opcodes.begin(), opcodes.end());
    std::ranges::stable_sort(sorted, std::greater{}, &std::pair<std::string, size_t>::second);
    std::ofstream out(path, std::ios::trunc);
    for (const auto& [opcode, count] : sorted)
    {
        out << std::format("{} {}\x0A", count, opcode);
    }
}

// openera bake: translates the console shaders the cache has met (and with --scan, those in the title's files).
int Bake(const CommandLine& line, const std::optional<std::string>& identity, Logger& logger)
{
    if (!line.Folder)
    {
        return kExitUsage;
    }
    const std::filesystem::path& folder = *line.Folder;
    if (!identity)
    {
        logger.Error("Bake: {} has no readable MicrosoftGame.config", folder.string());
        return kExitConfig;
    }
    const OpenEra::Graphics::ShaderCache cache(OpenEra::App::ShaderCacheDirectory(*identity));
    if (line.Scan)
    {
        logger.Info("Bake: looking for console shaders in {}", folder.string());
        logger.Info("Bake: found {} stored uncompressed", OpenEra::Graphics::ScanForNativeShaders(cache, folder));
    }
    const auto result = OpenEra::Graphics::BakeShaders(cache, line.Jobs);
    logger.Info("Bake: {} console shaders in {}: {} translated now, {} already, {} not translated, {} unreadable",
                result.Shaders, cache.Directory().string(), result.Translated, result.AlreadyCached,
                result.Untranslated, result.Unreadable);
    for (const auto& [reason, count] : result.Reasons)
    {
        logger.Info("Bake: {} not translated: {}", count, reason);
    }
    if (result.NativeDecoded != 0)
    {
        const auto report = cache.Directory() / "NativeOpcodes.txt";
        WriteOpcodeReport(report, result.NativeOpcodes);
        logger.Info("Bake: native code of {} untranslated shaders is {} instructions using {} opcodes, counted in {}",
                    result.NativeDecoded, result.NativeInstructions, result.NativeOpcodes.size(), report.string());
    }
    if (!result.Unsupported.empty())
    {
        const auto report = cache.Directory() / "UnsupportedInstructions.txt";
        WriteOpcodeReport(report, result.Unsupported);
        logger.Info("Bake: {} instructions have no translation yet; the shaders using each are counted in {}",
                    result.Unsupported.size(), report.string());
    }
    if (result.Shaders == 0)
    {
        logger.Info("Bake: no console shaders yet. Run the title once (or bake with --scan) to collect them.");
    }
    return kExitSuccess;
}

RunOutcome Run(const CommandLine& line, const Config& config, const std::filesystem::path& reportFolder, Logger& logger)
{
    OpenEra::App::LaunchOptions options;
    options.ReportDirectory = reportFolder;
    options.OpenEraVersion = kVersion;
    options.Splash = config.GetBool(Setting::kSplash);
    options.ShowPerformance = config.GetBool(Setting::kPerformanceOverlay);
    options.Folder = *line.Folder;
    options.ExecutableId = config.GetString(Setting::kExecutable);
    options.Start = line.Start;
    options.Arguments = line.TitleArguments;
    options.OverlayDirectory = std::filesystem::path(
        std::u8string(config.GetString(Setting::kOverlay).begin(), config.GetString(Setting::kOverlay).end()));
    const auto& gpu = config.GetString(Setting::kGpu);
    const auto preference = OpenEra::Graphics::ParseGpuPreference(gpu);
    if (!preference)
    {
        logger.Warn("Settings: {} \"{}\" isn't auto, nvidia, amd, intel or an adapter index; using auto", Setting::kGpu,
                    gpu);
    }
    OpenEra::Graphics::SetGpuPreference(preference.value_or(OpenEra::Graphics::GpuPreference{}));
    const auto result = OpenEra::App::RunTitleFolder(options, logger);
    if (result.Error != LaunchError::None)
    {
        return {.ExitCode = ExitCodeFor(result.Error), .LeftRunning = result.LeftRunning};
    }
    return {.ExitCode = result.ExitCode ? std::bit_cast<int>(*result.ExitCode) : kExitSuccess,
            .LeftRunning = result.LeftRunning};
}
} // namespace

// NOLINTNEXTLINE(misc-use-internal-linkage): the program entry point.
int wmain(int argc, wchar_t** argv)
{
    try
    {
        const std::span<wchar_t*> raw(argv, argc);
        const std::vector<std::wstring> arguments(raw.begin() + 1, raw.end());
        if (!arguments.empty() && (arguments.front() == L"--help" || arguments.front() == L"-h"))
        {
            std::cout << kUsage;
            return kExitSuccess;
        }
        if (!arguments.empty() && arguments.front() == L"--version")
        {
            std::cout << "openera " << kVersion << '\n';
            return kExitSuccess;
        }
        const auto line = ParseCommandLine(arguments);
        if (!line)
        {
            std::cerr << kUsage;
            return kExitUsage;
        }

        Config config(OpenEra::App::LauncherSettings());
        const auto loaded = LoadSettings(config, *line);
        if (line->Command == "config")
        {
            for (const auto& issue : loaded.Issues)
            {
                std::cerr << "openera: " << ToString(issue) << '\n';
            }
            return ShowSettings(config, loaded);
        }

        // The default logger, so shims that log through it (graphics) reach the same sinks.
        Logger& logger = OpenEra::Core::DefaultLogger();
        logger.SetMinimumLevel(LevelOf(config));
        const bool useWindow = config.GetBool(Setting::kLogWindow) && line->Command == "run";
        if (!useWindow)
        {
            logger.AddSink(std::make_shared<OpenEra::Core::StderrSink>());
        }
        if (const auto& file = config.GetString(Setting::kLogFile); !file.empty())
        {
            const auto mode = config.GetString(Setting::kLogFileMode) == "truncate" ? OpenEra::Core::FileMode::Truncate
                                                                                    : OpenEra::Core::FileMode::Append;
            logger.AddSink(std::make_shared<OpenEra::Core::FileSink>(
                std::filesystem::path(std::u8string(file.begin(), file.end())), mode));
        }
        if (config.GetBool(Setting::kLogDebugger))
        {
            logger.AddSink(std::make_shared<OpenEra::Core::DebuggerSink>());
        }
        std::shared_ptr<OpenEra::App::LogWindowSink> window;
        if (useWindow)
        {
            window = std::make_shared<OpenEra::App::LogWindowSink>(L"OpenEra log");
            logger.AddSink(window);
            DetachOwnConsole();
        }
        // Every run keeps a report: the whole log, and a summary kept current as the title runs.
        std::filesystem::path reportFolder;
        if (line->Command == "run" && loaded.Identity)
        {
            try
            {
                reportFolder = OpenEra::App::CreateReportFolder(OpenEra::App::TitleDataDirectory(*loaded.Identity));
                logger.AddSink(std::make_shared<OpenEra::Core::FileSink>(reportFolder / "openera.log",
                                                                         OpenEra::Core::FileMode::Truncate));
                logger.Info("Report: openera {}, writing to {}", kVersion, reportFolder.string());
            }
            catch (const std::exception& exception)
            {
                logger.Warn("Report: couldn't create a report folder ({})", exception.what());
                reportFolder.clear();
            }
        }
        for (const auto& issue : loaded.Issues)
        {
            logger.Warn("Settings: {}", ToString(issue));
        }

        RunOutcome outcome;
        if (line->Command == "info")
        {
            outcome.ExitCode = ShowInfo(*line->Folder, logger);
        }
        else if (line->Command == "bake")
        {
            outcome.ExitCode = Bake(*line, loaded.Identity, logger);
        }
        else
        {
            ConfigureShaders(config, loaded.Identity, logger);
            outcome = Run(*line, config, reportFolder, logger);
        }
        const int exitCode = outcome.ExitCode;
        if (outcome.LeftRunning)
        {
            OpenEra::App::FinishRunReport(std::format("finished: exit code {:#x}, with title threads still running",
                                                      std::bit_cast<uint32_t>(exitCode)));
        }
        if (!reportFolder.empty())
        {
            logger.Info("Report: saved in {}", reportFolder.string());
        }
        if (window && window->IsOpen())
        {
            logger.Info("openera: finished with exit code {}. Close the log window to exit.", exitCode);
            window->WaitUntilClosed();
        }
        logger.ClearSinks(); // The default logger outlives main; release the window now (and flush the log file).
        if (outcome.LeftRunning)
        {
            // The title asked the process to end and its threads still run: end it the way
            // its ExitProcess would have, rather than unwinding OpenEra around them.
            std::cout.flush();
            std::cerr.flush();
            TerminateProcess(GetCurrentProcess(), std::bit_cast<UINT>(exitCode));
        }
        return exitCode;
    }
    catch (const std::exception& exception)
    {
        std::cerr << "openera: " << exception.what() << '\n';
        return kExitFailure;
    }
}
