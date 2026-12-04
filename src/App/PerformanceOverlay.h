#pragma once

#include <memory>

namespace OpenEra::App
{
// A performance overlay in the top-left corner of a running title's window: frame rate, frame times (latest,
// average, 1% low and a graph of recent frames), the process's CPU use and busiest threads, its GPU use, video
// memory against the GPU's budget, and its working set. Shift+F1 shows or hides it while the title's window
// is in front.
//
// It's a window of its own above the title's, so it shows whether or not the title's presents reach the
// screen, on any GPU. Frame times come from the title's console presents. Runs on its own thread, and only
// samples while shown; destroying it closes the overlay at once.
class PerformanceOverlay
{
public:
    explicit PerformanceOverlay(bool shown);
    ~PerformanceOverlay();
    PerformanceOverlay(const PerformanceOverlay&) = delete;
    PerformanceOverlay& operator=(const PerformanceOverlay&) = delete;
    PerformanceOverlay(PerformanceOverlay&&) = delete;
    PerformanceOverlay& operator=(PerformanceOverlay&&) = delete;

private:
    struct State;
    std::unique_ptr<State> m_state;
};
} // namespace OpenEra::App
