// OpenEra's unhandled-exception filter for titles, called directly as Windows would.
#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <string>
#include <string_view>

#include <Windows.h>
#include <catch2/catch_test_macros.hpp>

#include "Core/Logger.h"
#include "Kernel/ShimModule.h"
#include "Loader/CrashReporting.h"
#include "Loader/ModuleManager.h"

namespace
{
struct Calls
{
    int Count = 0;
    std::string Description;
};

void Record(void* context, std::string_view description) noexcept
{
    auto* const calls = static_cast<Calls*>(context);
    ++calls->Count;
    try
    {
        calls->Description = description;
    }
    catch (...) // NOLINT(bugprone-empty-catch): the count still shows the call.
    {
    }
}

LONG WINAPI Resume(EXCEPTION_POINTERS* /*exception*/) noexcept
{
    return EXCEPTION_CONTINUE_EXECUTION;
}

LONG WINAPI Search(EXCEPTION_POINTERS* /*exception*/) noexcept
{
    return EXCEPTION_CONTINUE_SEARCH;
}
} // namespace

TEST_CASE("Exceptions are described with their kind and where they happened", "[loader][crash]")
{
    using OpenEra::Loader::DescribeException;
    const std::array<uint64_t, 2> write = {1, 0x10};
    CHECK(DescribeException(0xC000'0005, 0x10, write) == "0xC0000005 (access violation writing 0x10) at 0x10");
    const std::array<uint64_t, 2> execute = {8, 0x20};
    CHECK(DescribeException(0xC000'0005, 0x20, execute).starts_with("0xC0000005 (access violation executing 0x20)"));
    CHECK(DescribeException(0xC000'00FD, 0x30, {}) == "0xC00000FD (stack overflow) at 0x30");
    CHECK(DescribeException(0x1234'5678, 0x40, {}) == "0x12345678 at 0x40");

    // An address in a module Windows loaded is named with its offset.
    const auto here = std::bit_cast<uint64_t>(&Record);
    const auto described = OpenEra::Loader::DescribeCodeAddress(here);
    CHECK(described.starts_with("OpenEraTests.exe+0x"));
}

TEST_CASE("The crash filter chains the title's filter and reports once", "[loader][crash]")
{
    OpenEra::Kernel::ShimRegistry shims;
    REQUIRE(OpenEra::Loader::RegisterLoaderShims(shims));
    const auto resolved = shims.Resolve("api-ms-win-core-errorhandling-l1-1-0.dll", "SetUnhandledExceptionFilter");
    REQUIRE(resolved.has_value());
    auto* const setFilter =
        OpenEra::Kernel::FromShimProc<LPTOP_LEVEL_EXCEPTION_FILTER WINAPI(LPTOP_LEVEL_EXCEPTION_FILTER)>(
            resolved->Export->Proc);

    OpenEra::Core::Logger log;
    Calls calls;
    OpenEra::Loader::ArmCrashReporting(log, &Record, &calls);

    std::array<ULONG_PTR, 2> information = {0, 0x8};
    EXCEPTION_RECORD record{};
    record.ExceptionCode = 0xC000'0005;
    record.ExceptionAddress = std::bit_cast<PVOID>(uint64_t{0x8});
    record.NumberParameters = 2;
    std::ranges::copy(information, std::begin(record.ExceptionInformation));
    CONTEXT context{};
    EXCEPTION_POINTERS pointers{.ExceptionRecord = &record, .ContextRecord = &context};

    // The title's filter is kept, not installed; one that resumes isn't a crash.
    CHECK(setFilter(&Resume) == nullptr);
    CHECK(OpenEra::Loader::FilterUnhandledException(&pointers) == EXCEPTION_CONTINUE_EXECUTION);
    CHECK(calls.Count == 0);

    // One that lets it through is, reported once with what happened.
    CHECK(setFilter(&Search) == &Resume);
    CHECK(OpenEra::Loader::FilterUnhandledException(&pointers) == EXCEPTION_CONTINUE_SEARCH);
    CHECK(OpenEra::Loader::FilterUnhandledException(&pointers) == EXCEPTION_CONTINUE_SEARCH);
    CHECK(calls.Count == 1);
    CHECK(calls.Description == "0xC0000005 (access violation reading 0x8) at 0x8");

    OpenEra::Loader::DisarmCrashReporting();
}
