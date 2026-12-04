#include "PerformanceStats.h"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <format>
#include <functional>
#include <iterator>
#include <map>
#include <numeric>
#include <utility>

namespace OpenEra::App
{
namespace
{
// The text after `key` in `name` up to the next '_' (or the end), and where that ends.
std::optional<std::pair<std::wstring_view, size_t>> Field(std::wstring_view name, std::wstring_view key, size_t from)
{
    const size_t start = name.find(key, from);
    if (start == std::wstring_view::npos)
    {
        return std::nullopt;
    }
    const size_t value = start + key.size();
    const size_t end = std::min(name.find(L'_', value), name.size());
    return std::pair{name.substr(value, end - value), end};
}

[[gsl::suppress("type.1")]] std::string Narrow(std::wstring_view text)
{
    std::string result;
    result.reserve(text.size());
    for (const wchar_t character : text)
    {
        result += character < 0x80 ? static_cast<char>(character) : '?';
    }
    return result;
}
} // namespace

[[gsl::suppress("type.1")]] FrameSummary SummarizeFrames(std::span<const double> frameMs)
{
    FrameSummary summary;
    if (frameMs.empty())
    {
        return summary;
    }
    summary.Frames = frameMs.size();
    summary.CurrentMs = frameMs.back();
    const double total = std::accumulate(frameMs.begin(), frameMs.end(), 0.0);
    summary.AverageMs = total / static_cast<double>(frameMs.size());
    summary.Fps = summary.AverageMs > 0 ? 1000.0 / summary.AverageMs : 0;

    std::vector<double> sorted(frameMs.begin(), frameMs.end());
    std::ranges::sort(sorted, std::greater{});
    const auto slowest = std::max<size_t>(1, (sorted.size() + 99) / 100);
    const double slowTotal =
        std::accumulate(sorted.begin(), std::next(sorted.begin(), static_cast<std::ptrdiff_t>(slowest)), 0.0);
    const double slowMs = slowTotal / static_cast<double>(slowest);
    summary.OnePercentLowFps = slowMs > 0 ? 1000.0 / slowMs : 0;
    return summary;
}

[[gsl::suppress("type.1")]] double CpuPercent(uint64_t cpu, uint64_t wall, uint32_t processors) noexcept
{
    if (wall == 0 || processors == 0)
    {
        return 0;
    }
    return 100.0 * static_cast<double>(cpu) / (static_cast<double>(wall) * processors);
}

std::optional<GpuEngineInstance> ParseGpuEngineInstance(std::wstring_view name)
{
    const auto process = Field(name, L"pid_", 0);
    if (!process || !name.starts_with(L"pid_"))
    {
        return std::nullopt;
    }
    const auto high = Field(name, L"luid_", process->second);
    const auto low = high ? Field(name, L"_", high->second) : std::nullopt;
    const size_t typeAt = name.find(L"engtype_");
    if (!low || typeAt == std::wstring_view::npos)
    {
        return std::nullopt;
    }
    const std::string digits = Narrow(process->first);
    GpuEngineInstance instance;
    const char* const last = std::next(digits.data(), std::ssize(digits));
    const auto [end, error] = std::from_chars(digits.data(), last, instance.Process);
    if (digits.empty() || error != std::errc{} || end != last)
    {
        return std::nullopt;
    }
    instance.Adapter = Narrow(high->first) + "_" + Narrow(low->first);
    instance.Type = Narrow(name.substr(typeAt + std::wstring_view(L"engtype_").size()));
    if (instance.Type.empty())
    {
        return std::nullopt;
    }
    return instance;
}

double ProcessGpuUtilization(std::span<const GpuEngineSample> samples, uint32_t process)
{
    std::map<std::pair<std::string, std::string>, double> byType;
    for (const auto& sample : samples)
    {
        const auto instance = ParseGpuEngineInstance(sample.Instance);
        if (instance && instance->Process == process && sample.Utilization > 0)
        {
            byType[{instance->Adapter, instance->Type}] += sample.Utilization;
        }
    }
    double busiest = 0;
    for (const auto& [type, utilization] : byType)
    {
        busiest = std::max(busiest, utilization);
    }
    return std::min(busiest, 100.0);
}

std::vector<ThreadUse> BusiestThreads(std::span<const ThreadTimes> before, std::span<const ThreadTimes> after,
                                      uint64_t wall, size_t count)
{
    std::map<uint32_t, uint64_t> earlier;
    for (const auto& thread : before)
    {
        earlier[thread.Id] = thread.Cpu;
    }
    std::vector<ThreadUse> uses;
    uses.reserve(after.size());
    for (const auto& thread : after)
    {
        const auto found = earlier.find(thread.Id);
        const uint64_t start = found == earlier.end() ? 0 : found->second;
        const uint64_t used = thread.Cpu > start ? thread.Cpu - start : 0;
        uses.push_back({.Id = thread.Id, .Percent = std::min(CpuPercent(used, wall, 1), 100.0), .Name = thread.Name});
    }
    std::ranges::stable_sort(uses, std::greater{}, &ThreadUse::Percent);
    if (uses.size() > count)
    {
        uses.resize(count);
    }
    return uses;
}

[[gsl::suppress("type.1")]] std::wstring FormatBytes(uint64_t bytes)
{
    constexpr double kKilo = 1024.0;
    const auto value = static_cast<double>(bytes);
    if (value < kKilo * kKilo)
    {
        return std::format(L"{:.0f} KB", value / kKilo);
    }
    if (value < kKilo * kKilo * kKilo)
    {
        return std::format(L"{:.0f} MB", value / (kKilo * kKilo));
    }
    const double gigabytes = value / (kKilo * kKilo * kKilo);
    return gigabytes < 10 ? std::format(L"{:.2f} GB", gigabytes) : std::format(L"{:.1f} GB", gigabytes);
}
} // namespace OpenEra::App
