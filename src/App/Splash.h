#pragma once

#include <memory>
#include <optional>
#include <string>

namespace OpenEra::App
{
// How the splash looks `seconds` after it appeared, and `dismissed` seconds after it if it's leaving
// (it stays at least a moment either way).
struct SplashFrame
{
    double Opacity = 0; // Of the whole splash: fades in, and out once dismissed.
    double Reveal = 0;  // Of the wordmark and text, which rise into place as they fade in.
    double Spin = 0;    // Turns of the spinner so far.
    bool Done = false;  // Faded out.
};
[[nodiscard]] SplashFrame SplashFrameAt(double seconds, std::optional<double> dismissed) noexcept;

// An animated OpenEra splash over a console title's window while it starts: the wordmark, a spinner and
// `status`. It appears once the title shows its first window, covers that window's client area and lets
// clicks through, and fades out once OpenEra presents the title's first frame. Runs on its own thread;
// destroying it closes the splash at once.
class SplashScreen
{
public:
    SplashScreen(std::wstring status, std::wstring version);
    ~SplashScreen();
    SplashScreen(const SplashScreen&) = delete;
    SplashScreen& operator=(const SplashScreen&) = delete;
    SplashScreen(SplashScreen&&) = delete;
    SplashScreen& operator=(SplashScreen&&) = delete;

private:
    struct State;
    std::unique_ptr<State> m_state;
};
} // namespace OpenEra::App
