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

// The share of one processor `cpu` time used over `wall` time, both in the same units, across `processors`
// processors: 100 means all of them were busy the whole time. Zero when `wall` or `processors` is zero.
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

// How busy `process` keeps its busiest GPU engine type, the way Task Manager shows a process's GPU use: the
// utilization of every engine of one type (on one adapter) adds up, and the busiest type is the answer.
// Capped at 100.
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

// The `count` threads that used the most CPU between `before` and `after` (`wall` 100 ns units apart),
// busiest first, each capped at 100 (times are only as fine as the scheduler's tick). Threads not in `before`
// count from zero.
[[nodiscard]] std::vector<ThreadUse> BusiestThreads(std::span<const ThreadTimes> before,
                                                    std::span<const ThreadTimes> after, uint64_t wall, size_t count);

// "512 MB", "1.25 GB": bytes in binary units, to three significant figures from GB on.
[[nodiscard]] std::wstring FormatBytes(uint64_t bytes);
} // namespace OpenEra::App
