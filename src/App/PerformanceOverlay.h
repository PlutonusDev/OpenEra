#pragma once

#include <memory>

namespace OpenEra::App
{
// Frame times, CPU, GPU and memory over the title's window, in a window of its own. Shift+F1 toggles it.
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
