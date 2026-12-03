// The splash's animation timeline.
#include <optional>
#include <string>

#include <catch2/catch_test_macros.hpp>

#include "App/Splash.h"

using OpenEra::App::SplashFrameAt;
using OpenEra::App::SplashStatus;

TEST_CASE("The splash draws its mark in, then its words, and stays until it is dismissed", "[splash]")
{
    const auto start = SplashFrameAt(0, std::nullopt);
    CHECK(start.Opacity == 0);
    CHECK(start.Rings == 0);
    CHECK(start.Bars == 0);
    CHECK(start.Words == 0);
    CHECK_FALSE(start.Done);

    const auto early = SplashFrameAt(0.4, std::nullopt);
    CHECK(early.Opacity == 1);
    CHECK(early.Rings > 0);
    CHECK(early.Bars == 0); // The E is traced out of rings that are already there.
    CHECK(early.Words == 0);

    const auto later = SplashFrameAt(0.8, std::nullopt);
    CHECK(later.Rings > early.Rings);
    CHECK(later.Bars > 0);
    CHECK(later.Words > 0);

    const auto settled = SplashFrameAt(60, std::nullopt);
    CHECK(settled.Opacity == 1);
    CHECK(settled.Rings == 1);
    CHECK(settled.Bars == 1);
    CHECK(settled.Words == 1);
    CHECK_FALSE(settled.Done);
}

TEST_CASE("The splash's loading line keeps running round", "[splash]")
{
    for (const double seconds : {0.0, 0.3, 1.1, 2.9, 61.7})
    {
        const auto frame = SplashFrameAt(seconds, std::nullopt);
        CHECK(frame.Sweep >= 0);
        CHECK(frame.Sweep < 1);
    }
    CHECK(SplashFrameAt(0.5, std::nullopt).Sweep > SplashFrameAt(0.2, std::nullopt).Sweep);
}

TEST_CASE("A dismissed splash fades out at once and then is done", "[splash]")
{
    const auto dismissed = SplashFrameAt(5, 5.0);
    CHECK(dismissed.Opacity == 1);
    CHECK_FALSE(dismissed.Done);

    const auto leaving = SplashFrameAt(5.2, 5.0);
    CHECK(leaving.Opacity > 0);
    CHECK(leaving.Opacity < 1);
    CHECK_FALSE(leaving.Done);

    const auto gone = SplashFrameAt(6, 5.0);
    CHECK(gone.Opacity == 0);
    CHECK(gone.Done);

    // A title that presents straight away isn't kept waiting for the intro.
    CHECK(SplashFrameAt(0.6, 0.1).Done);
}

TEST_CASE("Time before the splash appeared counts as its start", "[splash]")
{
    const auto frame = SplashFrameAt(-1, std::nullopt);
    CHECK(frame.Opacity == 0);
    CHECK(frame.Rings == 0);
    CHECK(frame.Sweep == 0);
}

TEST_CASE("The splash names the title it is starting", "[splash]")
{
    CHECK(SplashStatus("A Series X|S Title") == L"Starting A Series X|S Title");
    CHECK(SplashStatus("  Spaced\n") == L"Starting Spaced");
    CHECK(SplashStatus("Caf\xC3\xA9") == L"Starting Caf\xE9");
    CHECK(SplashStatus("") == L"Starting the title");
    CHECK(SplashStatus("   ") == L"Starting the title");
    CHECK(SplashStatus("ms-resource:DisplayName") == L"Starting the title");
    CHECK(SplashStatus("\xFF\xFE") == L"Starting the title");

    const auto cut = SplashStatus(std::string(60, 'x'));
    CHECK(cut == L"Starting " + std::wstring(39, L'x') + L"\x2026");
}
