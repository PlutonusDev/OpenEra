// The splash's animation timeline.
#include <optional>

#include <catch2/catch_test_macros.hpp>

#include "App/Splash.h"

using OpenEra::App::SplashFrameAt;

TEST_CASE("The splash fades in and stays until it is dismissed", "[splash]")
{
    const auto start = SplashFrameAt(0, std::nullopt);
    CHECK(start.Opacity == 0);
    CHECK(start.Reveal == 0);
    CHECK_FALSE(start.Done);

    const auto early = SplashFrameAt(0.1, std::nullopt);
    const auto later = SplashFrameAt(0.2, std::nullopt);
    CHECK(early.Opacity > 0);
    CHECK(later.Opacity > early.Opacity);
    CHECK(later.Spin > early.Spin);

    const auto settled = SplashFrameAt(60, std::nullopt);
    CHECK(settled.Opacity == 1);
    CHECK(settled.Reveal == 1);
    CHECK_FALSE(settled.Done);
}

TEST_CASE("A dismissed splash fades out and then is done", "[splash]")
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
}

TEST_CASE("A splash dismissed at once still finishes its intro", "[splash]")
{
    const auto intro = SplashFrameAt(1, 0.1);
    CHECK(intro.Opacity == 1);
    CHECK(intro.Reveal == 1);
    CHECK_FALSE(intro.Done);

    CHECK(SplashFrameAt(3, 0.1).Done);
}

TEST_CASE("Time before the splash appeared counts as its start", "[splash]")
{
    const auto frame = SplashFrameAt(-1, std::nullopt);
    CHECK(frame.Opacity == 0);
    CHECK(frame.Spin == 0);
}
