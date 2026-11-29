// A run's report: summary.txt kept current while a title runs, then finished.
#include <chrono>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <thread>

#include <catch2/catch_test_macros.hpp>

#include "App/RunReport.h"
#include "Core/Logger.h"
#include "Kernel/StubRegistry.h"

namespace
{
using namespace std::chrono_literals;
namespace Fs = std::filesystem;

std::string ReadAll(const Fs::path& path)
{
    const std::ifstream in(path, std::ios::binary);
    std::ostringstream text;
    text << in.rdbuf();
    return text.str();
}

struct TempFolder
{
    Fs::path Path = Fs::temp_directory_path() / "OpenEraRunReportTests";

    TempFolder()
    {
        Fs::remove_all(Path);
        Fs::create_directories(Path);
    }
    ~TempFolder()
    {
        try
        {
            std::error_code error;
            Fs::remove_all(Path, error);
        }
        catch (...) // NOLINT(bugprone-empty-catch): cleanup is best effort.
        {
        }
    }
    TempFolder(const TempFolder&) = delete;
    TempFolder& operator=(const TempFolder&) = delete;
    TempFolder(TempFolder&&) = delete;
    TempFolder& operator=(TempFolder&&) = delete;
};
} // namespace

TEST_CASE("A run report keeps its summary current and finishes once", "[app][report]")
{
    const TempFolder folder;
    OpenEra::Core::Logger log;
    OpenEra::Kernel::StubRegistry stubs(log);
    const auto summary = folder.Path / "summary.txt";

    OpenEra::App::StartRunReport(folder.Path, stubs, "OpenEra report\r\n");
    std::string text = ReadAll(summary);
    CHECK(text.starts_with("OpenEra report\r\nStatus: running"));
    CHECK(text.find("no unimplemented calls") != std::string::npos);

    // A new unimplemented call reaches the file without the report being finished.
    std::ignore = stubs.RecordHit(OpenEra::Kernel::StubKind::Win32Import, "test.dll", "Missing", "unresolved import");
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while (ReadAll(summary).find("test.dll!Missing") == std::string::npos &&
           std::chrono::steady_clock::now() < deadline)
    {
        std::this_thread::sleep_for(50ms);
    }
    CHECK(ReadAll(summary).find("test.dll!Missing - unresolved import") != std::string::npos);
    CHECK_FALSE(Fs::exists(folder.Path / "summary.txt.tmp"));

    OpenEra::App::FinishRunReport("finished: test");
    text = ReadAll(summary);
    CHECK(text.find("Status: finished: test\r\n") != std::string::npos);
    CHECK(text.find("test.dll!Missing") != std::string::npos);

    // Finishing again, or after more calls, changes nothing.
    std::ignore = stubs.RecordHit(OpenEra::Kernel::StubKind::Win32Import, "test.dll", "Later");
    OpenEra::App::FinishRunReport("finished: again");
    CHECK(ReadAll(summary) == text);
}

TEST_CASE("Report folders are named by time and only the newest are kept", "[app][report]")
{
    const TempFolder folder;
    const auto first = OpenEra::App::CreateReportFolder(folder.Path, 2);
    const auto second = OpenEra::App::CreateReportFolder(folder.Path, 2);
    const auto third = OpenEra::App::CreateReportFolder(folder.Path, 2);
    CHECK(first.parent_path() == folder.Path / "Reports");
    CHECK(first != second);
    CHECK(second != third);
    CHECK_FALSE(Fs::exists(first));
    CHECK(Fs::is_directory(second));
    CHECK(Fs::is_directory(third));
}
