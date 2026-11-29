#pragma once

#include <filesystem>
#include <string>
#include <string_view>

namespace OpenEra::Kernel
{
class StubRegistry;
}

namespace OpenEra::App
{
// A run's report folder, <title data>\Reports\<UTC time>, created now. The newest `keep`
// report folders are kept and older ones removed. Throws std::filesystem::filesystem_error.
[[nodiscard]] std::filesystem::path CreateReportFolder(const std::filesystem::path& titleData, size_t keep = 10);

// Keeps <folder>\summary.txt current while a title runs: `header`, a status line and the
// unimplemented-call summary from `stubs`. It's rewritten (through a temporary file, so it's
// never half-written) within about a second of a change, so a crash or a killed process
// leaves the last state behind. Closing the console finishes it as ended early. One report
// runs at a time; starting another finishes the first.
void StartRunReport(const std::filesystem::path& folder, Kernel::StubRegistry& stubs, std::string header);

// Writes the final summary with `status` and stops updating. Does nothing without a running
// report, so every exit path can call it.
void FinishRunReport(std::string_view status) noexcept;
} // namespace OpenEra::App
