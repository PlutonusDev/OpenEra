#pragma once

#include <memory>
#include <optional>
#include <string>
#include <string_view>

namespace OpenEra::App
{
// How the splash looks `seconds` after it appeared, and `dismissed` seconds after it if it's leaving.
struct SplashFrame
{
    double Opacity = 0; // Of the whole splash: fades in, and out once dismissed.
    double Rings = 0;   // How much of the mark's two rings has been drawn.
    double Bars = 0;    // How much of the mark's E, traced out of the rings, has been drawn.
    double Words = 0;   // Of the wordmark, loading line and status, which rise into place as they fade in.
    double Sweep = 0;   // Where the loading line's moving segment is, 0 to 1 and round again.
    bool Done = false;  // Faded out.
};
[[nodiscard]] SplashFrame SplashFrameAt(double seconds, std::optional<double> dismissed) noexcept;

// The splash's status line for a title with `displayName` (UTF-8, from its config): "Starting <name>", or
// "Starting the title" when it has none or names a resource. Long names are cut short.
[[nodiscard]] std::wstring SplashStatus(std::string_view displayName);

// An animated OpenEra splash over a console title's window while it starts: the OpenEra mark drawing
// itself in, the wordmark, a loading line and `status`. It appears once the title shows its first window,
// covers that window's client area and lets clicks through, and fades out as soon as OpenEra presents the
// title's first frame. Runs on its own thread; destroying it closes the splash at once.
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
