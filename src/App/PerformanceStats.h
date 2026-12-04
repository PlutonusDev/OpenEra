#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace OpenEra::App
{
// Frame times over a window of frames, in milliseconds.
struct FrameSummary
{
    size_t Frames = 0;
    double CurrentMs = 0; // The latest frame.
    double AverageMs = 0;
    double Fps = 0;              // From the average frame time.
    double OnePercentLowFps = 0; // From the average of the slowest 1% of frames (at least one).
};

// Summarises `frameMs`, oldest first. No frames: all zero.
[[nodiscard]] FrameSummary SummarizeFrames(std::span<const double> frameMs);

// `cpu` time over `wall` time across `processors`, in percent. Zero if either is zero.
[[nodiscard]] double CpuPercent(uint64_t cpu, uint64_t wall, uint32_t processors) noexcept;

// One instance of the "GPU Engine" performance counter set:
// pid_<process>_luid_<high>_<low>_phys_<n>_eng_<n>_engtype_<type>.
struct GpuEngineInstance
{
    uint32_t Process = 0;
    std::string Adapter; // "<high>_<low>", as the instance spells the adapter's LUID.
    std::string Type;    // The engine type, such as 3D, Compute_0 or Copy.
};
[[nodiscard]] std::optional<GpuEngineInstance> ParseGpuEngineInstance(std::wstring_view name);

struct GpuEngineSample
{
    std::wstring Instance;
    double Utilization = 0; // Percent.
};

// `process`'s busiest engine type (engines of a type summed), as Task Manager counts it. Capped at 100.
[[nodiscard]] double ProcessGpuUtilization(std::span<const GpuEngineSample> samples, uint32_t process);

// A thread's CPU time at two samples.
struct ThreadTimes
{
    uint32_t Id = 0;
    uint64_t Cpu = 0; // Kernel plus user time, 100 ns units.
    std::wstring Name;
};

struct ThreadUse
{
    uint32_t Id = 0;
    double Percent = 0; // Of one processor.
    std::wstring Name;
};

// The `count` busiest threads between `before` and `after`, `wall` apart, in percent of one core (capped at 100).
[[nodiscard]] std::vector<ThreadUse> BusiestThreads(std::span<const ThreadTimes> before,
                                                    std::span<const ThreadTimes> after, uint64_t wall, size_t count);

// "512 MB", "1.25 GB".
[[nodiscard]] std::wstring FormatBytes(uint64_t bytes);
} // namespace OpenEra::App
