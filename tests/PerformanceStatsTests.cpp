// The performance overlay's frame-time and counter maths.
#include <string>
#include <vector>

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include "App/PerformanceStats.h"

using Catch::Approx;
using namespace OpenEra::App;

TEST_CASE("Frame summaries give the latest, average and 1% low frame rates", "[overlay]")
{
    CHECK(SummarizeFrames({}).Frames == 0);
    CHECK(SummarizeFrames({}).Fps == 0);

    std::vector<double> frames(99, 10.0);
    frames.push_back(50.0); // One slow frame in a hundred.
    const auto summary = SummarizeFrames(frames);
    CHECK(summary.Frames == 100);
    CHECK(summary.CurrentMs == 50.0);
    CHECK(summary.AverageMs == Approx(10.4));
    CHECK(summary.Fps == Approx(1000.0 / 10.4));
    CHECK(summary.OnePercentLowFps == Approx(20.0));

    // With 150 frames the slowest 1% is two of them.
    std::vector<double> more(148, 10.0);
    more.push_back(40.0);
    more.push_back(20.0);
    CHECK(SummarizeFrames(more).OnePercentLowFps == Approx(1000.0 / 30.0));
    CHECK(SummarizeFrames(more).CurrentMs == 20.0);

    const std::vector<double> one{25.0};
    CHECK(SummarizeFrames(one).Fps == Approx(40.0));
    CHECK(SummarizeFrames(one).OnePercentLowFps == Approx(40.0));
}

TEST_CASE("CPU use is a share of every processor's time", "[overlay]")
{
    CHECK(CpuPercent(1000, 1000, 1) == Approx(100.0));
    CHECK(CpuPercent(2000, 1000, 8) == Approx(25.0));
    CHECK(CpuPercent(0, 1000, 4) == 0);
    CHECK(CpuPercent(100, 0, 4) == 0);
    CHECK(CpuPercent(100, 1000, 0) == 0);
}

TEST_CASE("GPU engine counter instances name their process, adapter and engine type", "[overlay]")
{
    const auto engine = ParseGpuEngineInstance(L"pid_1234_luid_0x00000000_0x0000D1B4_phys_0_eng_3_engtype_3D");
    REQUIRE(engine);
    CHECK(engine->Process == 1234);
    CHECK(engine->Adapter == "0x00000000_0x0000D1B4");
    CHECK(engine->Type == "3D");

    const auto compute = ParseGpuEngineInstance(L"pid_7_luid_0x00000000_0x0001_phys_0_eng_1_engtype_Compute_0");
    REQUIRE(compute);
    CHECK(compute->Type == "Compute_0");

    CHECK_FALSE(ParseGpuEngineInstance(L"_Total"));
    CHECK_FALSE(ParseGpuEngineInstance(L"pid_x_luid_0x0_0x1_phys_0_eng_0_engtype_3D"));
    CHECK_FALSE(ParseGpuEngineInstance(L"pid_12_luid_0x0_0x1_phys_0_eng_0"));
}

TEST_CASE("A process's GPU use is its busiest engine type", "[overlay]")
{
    const std::vector<GpuEngineSample> samples{
        {.Instance = L"pid_10_luid_0x0_0x1_phys_0_eng_0_engtype_3D", .Utilization = 30},
        {.Instance = L"pid_10_luid_0x0_0x1_phys_0_eng_1_engtype_3D", .Utilization = 25},
        {.Instance = L"pid_10_luid_0x0_0x1_phys_0_eng_2_engtype_Copy", .Utilization = 40},
        {.Instance = L"pid_10_luid_0x0_0x2_phys_0_eng_0_engtype_3D", .Utilization = 50}, // Another adapter.
        {.Instance = L"pid_11_luid_0x0_0x1_phys_0_eng_0_engtype_3D", .Utilization = 90}, // Another process.
    };
    CHECK(ProcessGpuUtilization(samples, 10) == Approx(55.0));
    CHECK(ProcessGpuUtilization(samples, 11) == Approx(90.0));
    CHECK(ProcessGpuUtilization(samples, 12) == 0);

    const std::vector<GpuEngineSample> saturated{
        {.Instance = L"pid_1_luid_0x0_0x1_phys_0_eng_0_engtype_3D", .Utilization = 80},
        {.Instance = L"pid_1_luid_0x0_0x1_phys_0_eng_1_engtype_3D", .Utilization = 80},
    };
    CHECK(ProcessGpuUtilization(saturated, 1) == 100);
}

TEST_CASE("The busiest threads come first, counting new threads from zero", "[overlay]")
{
    const std::vector<ThreadTimes> before{{.Id = 1, .Cpu = 100, .Name = L"main"}, {.Id = 2, .Cpu = 500, .Name = {}}};
    const std::vector<ThreadTimes> after{{.Id = 1, .Cpu = 600, .Name = L"main"},
                                         {.Id = 2, .Cpu = 600, .Name = {}},
                                         {.Id = 3, .Cpu = 250, .Name = L"render"}};
    const auto busiest = BusiestThreads(before, after, 1000, 2);
    REQUIRE(busiest.size() == 2);
    CHECK(busiest.at(0).Id == 1);
    CHECK(busiest.at(0).Percent == Approx(50.0));
    CHECK(busiest.at(0).Name == L"main");
    CHECK(busiest.at(1).Id == 3);
    CHECK(busiest.at(1).Percent == Approx(25.0));
    CHECK(BusiestThreads(before, after, 1000, 5).size() == 3);

    // A tick of scheduler rounding can't make one thread busier than a whole processor.
    const std::vector<ThreadTimes> rounded{{.Id = 1, .Cpu = 1200, .Name = {}}};
    CHECK(BusiestThreads(before, rounded, 1000, 1).at(0).Percent == 100);
}

TEST_CASE("Byte counts read in binary units", "[overlay]")
{
    CHECK(FormatBytes(512ull * 1024) == L"512 KB");
    CHECK(FormatBytes(300ull * 1024 * 1024) == L"300 MB");
    CHECK(FormatBytes(1280ull * 1024 * 1024) == L"1.25 GB");
    CHECK(FormatBytes(12ull * 1024 * 1024 * 1024) == L"12.0 GB");
}
