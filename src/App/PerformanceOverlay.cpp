#include "PerformanceOverlay.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <exception>
#include <format>
#include <iterator>
#include <memory>
#include <optional>
#include <ranges>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#include <Windows.h>
#include <dxgi1_6.h>
#include <pdh.h>
#include <pdhmsg.h>
#include <psapi.h>
#include <tlhelp32.h>
#include <wrl/client.h>

#include "App/PerformanceStats.h"
#include "Graphics/ConsoleDevice.h"
#include "Graphics/DxgiFactory.h"

namespace OpenEra::App
{
namespace
{
using Clock = std::chrono::steady_clock;
using Microsoft::WRL::ComPtr;

constexpr const wchar_t* kClassName = L"OpenEraPerformance";
constexpr UINT_PTR kFrameTimer = 1;
constexpr UINT kFrameMs = 16;
// Title windows are looked for every few ticks until one shows.
constexpr int kSearchEvery = 15;
constexpr auto kSampleEvery = std::chrono::milliseconds(500);
// The frame summary covers the latest few seconds of frames.
constexpr double kSummaryMs = 5'000;
constexpr size_t kGraphFrames = 120;
constexpr size_t kTopThreads = 4;
constexpr BYTE kOpacity = 230;
// The GPU engine counters are opened again while they show nothing of this process.
constexpr auto kReopenEvery = std::chrono::seconds(5);
// Frame times the graph's height covers, at least.
constexpr double kGraphFloorMs = 50;

constexpr COLORREF Rgb(uint32_t red, uint32_t green, uint32_t blue) noexcept
{
    return red | (green << 8) | (blue << 16);
}

// openera.space's palette, as the splash uses it.
constexpr COLORREF kBackground = Rgb(0x11, 0x11, 0x11);
constexpr COLORREF kLine = Rgb(0x26, 0x26, 0x26);
constexpr COLORREF kForeground = Rgb(0xEC, 0xEB, 0xE6);
constexpr COLORREF kMuted = Rgb(0xA0, 0x9F, 0x99);
constexpr COLORREF kFaint = Rgb(0x6D, 0x6C, 0x67);
constexpr COLORREF kAccent = Rgb(0x23, 0xA9, 0x5C);
constexpr COLORREF kSlow = Rgb(0xE0, 0xA4, 0x3A);
constexpr COLORREF kStall = Rgb(0xE0, 0x5A, 0x4A);

struct HandleCloser
{
    void operator()(HANDLE handle) const noexcept
    {
        if (handle != nullptr && handle != INVALID_HANDLE_VALUE)
        {
            CloseHandle(handle);
        }
    }
};
using Handle = std::unique_ptr<void, HandleCloser>;

struct GdiDeleter
{
    void operator()(HGDIOBJ object) const noexcept
    {
        if (object != nullptr)
        {
            DeleteObject(object);
        }
    }
};
using Font = std::unique_ptr<std::remove_pointer_t<HFONT>, GdiDeleter>;

struct QueryCloser
{
    void operator()(PDH_HQUERY query) const noexcept
    {
        if (query != nullptr)
        {
            PdhCloseQuery(query);
        }
    }
};
using Query = std::unique_ptr<void, QueryCloser>;

uint64_t Ticks(const FILETIME& time) noexcept
{
    ULARGE_INTEGER value{};
    value.LowPart = time.dwLowDateTime;
    value.HighPart = time.dwHighDateTime;
    return value.QuadPart;
}

// 100 ns units, like FILETIME.
[[gsl::suppress("type.1")]] uint64_t Now100ns() noexcept
{
    return static_cast<uint64_t>(
               std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch()).count()) /
           100;
}

bool IsOpenEraWindow(HWND window) noexcept
{
    std::array<wchar_t, 64> className{};
    GetClassNameW(window, className.data(), 64);
    return std::wstring_view(className.data()).starts_with(L"OpenEra");
}

// The title's window: a visible top-level window of this process that isn't one of OpenEra's own.
HWND FindTitleWindow() noexcept
{
    // NOLINTNEXTLINE(misc-const-correctness): written through the callback context.
    struct Search
    {
        HWND Found = nullptr;
    } search;
    EnumWindows(
        [](HWND window, LPARAM context) noexcept -> BOOL
        {
            DWORD process = 0;
            GetWindowThreadProcessId(window, &process);
            RECT client{};
            if (process != GetCurrentProcessId() || IsWindowVisible(window) == FALSE || IsOpenEraWindow(window) ||
                GetClientRect(window, &client) == FALSE || client.right <= 0 || client.bottom <= 0)
            {
                return TRUE;
            }
            std::bit_cast<Search*>(context)->Found = window;
            return FALSE;
        },
        std::bit_cast<LPARAM>(&search));
    return search.Found;
}

// This process's threads and their CPU time so far, except `skip`.
std::vector<ThreadTimes> SampleThreads(DWORD process, DWORD skip)
{
    std::vector<ThreadTimes> threads;
    const Handle snapshot(CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0));
    if (snapshot.get() == INVALID_HANDLE_VALUE)
    {
        return threads;
    }
    THREADENTRY32 entry{};
    entry.dwSize = sizeof(entry);
    for (BOOL more = Thread32First(snapshot.get(), &entry); more != FALSE; more = Thread32Next(snapshot.get(), &entry))
    {
        if (entry.th32OwnerProcessID != process || entry.th32ThreadID == skip)
        {
            continue;
        }
        const Handle thread(OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, entry.th32ThreadID));
        FILETIME created{};
        FILETIME exited{};
        FILETIME kernel{};
        FILETIME user{};
        if (!thread || GetThreadTimes(thread.get(), &created, &exited, &kernel, &user) == FALSE)
        {
            continue;
        }
        ThreadTimes times{.Id = entry.th32ThreadID, .Cpu = Ticks(kernel) + Ticks(user), .Name = {}};
        PWSTR description = nullptr;
        if (SUCCEEDED(GetThreadDescription(thread.get(), &description)) && description != nullptr)
        {
            times.Name = description;
            LocalFree(description);
        }
        threads.push_back(std::move(times));
    }
    return threads;
}

// The "GPU Engine" performance counters, read through PDH: they cover every GPU vendor's WDDM driver.
class GpuEngines
{
public:
    // How busy this process keeps the GPU, once two samples have been taken.
    [[nodiscard]] std::optional<double> Sample()
    {
        const auto now = Clock::now();
        if (!m_query || (!m_found && now - m_opened > kReopenEvery))
        {
            Open(now);
        }
        if (!m_query || PdhCollectQueryData(m_query.get()) != ERROR_SUCCESS)
        {
            return std::nullopt;
        }
        if (!std::exchange(m_primed, true))
        {
            return std::nullopt;
        }
        DWORD size = 0;
        DWORD count = 0;
        constexpr DWORD kFormat = PDH_FMT_DOUBLE | PDH_FMT_NOCAP100;
        const PDH_STATUS sized = PdhGetFormattedCounterArrayW(m_counter, kFormat, &size, &count, nullptr);
        if (std::bit_cast<DWORD>(sized) != PDH_MORE_DATA || size == 0)
        {
            return std::nullopt;
        }
        std::vector<PDH_FMT_COUNTERVALUE_ITEM_W> items((size / sizeof(PDH_FMT_COUNTERVALUE_ITEM_W)) + 1);
        if (PdhGetFormattedCounterArrayW(m_counter, kFormat, &size, &count, items.data()) != ERROR_SUCCESS)
        {
            return std::nullopt;
        }
        const std::wstring prefix = std::format(L"pid_{}_", GetCurrentProcessId());
        std::vector<GpuEngineSample> samples;
        for (const auto& item : std::span(items).first(std::min<size_t>(count, items.size())))
        {
            if (item.szName != nullptr && std::wstring_view(item.szName).starts_with(prefix) &&
                item.FmtValue.CStatus == PDH_CSTATUS_VALID_DATA)
            {
                samples.push_back({.Instance = item.szName, .Utilization = item.FmtValue.doubleValue});
            }
        }
        m_found = m_found || !samples.empty();
        return ProcessGpuUtilization(samples, GetCurrentProcessId());
    }

private:
    void Open(Clock::time_point now) noexcept
    {
        m_query.reset();
        m_counter = nullptr;
        m_primed = false;
        m_opened = now;
        PDH_HQUERY query = nullptr;
        if (PdhOpenQueryW(nullptr, 0, &query) != ERROR_SUCCESS)
        {
            return;
        }
        m_query.reset(query);
        if (PdhAddEnglishCounterW(query, L"\\GPU Engine(*)\\Utilization Percentage", 0, &m_counter) != ERROR_SUCCESS)
        {
            m_query.reset();
        }
    }

    Query m_query;
    PDH_HCOUNTER m_counter = nullptr;
    Clock::time_point m_opened;
    bool m_primed = false;
    bool m_found = false;
};

// The GPU the title's device is made on (graphics.gpu), for its memory budget.
struct VideoAdapter
{
    ComPtr<IDXGIAdapter3> Adapter;
    std::wstring Name;

    [[gsl::suppress("f.6")]] void Open() noexcept
    {
        try
        {
            ComPtr<IDXGIFactory1> factory;
            if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))))
            {
                return;
            }
            const auto preferred = Graphics::PreferredAdapter(*factory.Get());
            DXGI_ADAPTER_DESC1 desc{};
            if (preferred && SUCCEEDED(preferred.As(&Adapter)) && SUCCEEDED(preferred->GetDesc1(&desc)))
            {
                Name = std::wstring(std::begin(desc.Description), std::ranges::find(desc.Description, L'\0'));
            }
        }
        catch (...) // NOLINT(bugprone-empty-catch): the overlay shows no video memory then.
        {
        }
    }
};

// Everything the overlay shows, sampled every kSampleEvery.
struct Readings
{
    std::optional<double> Cpu;
    uint32_t Processors = 0;
    std::vector<ThreadUse> Threads;
    std::optional<double> Gpu;
    std::optional<DXGI_QUERY_VIDEO_MEMORY_INFO> Video;
    uint64_t WorkingSet = 0;
    uint64_t Private = 0;
};

struct Line
{
    std::wstring Text;
    COLORREF Colour = kForeground;
};
} // namespace

struct PerformanceOverlay::State
{
    std::atomic<bool> Stop{false};
    std::thread Thread;

    // The rest belongs to the overlay thread.
    bool Shown = false;
    HWND Window = nullptr;
    HWND Title = nullptr;
    int Searches = 0;
    bool KeyDown = false;
    RECT Placed{};
    Font Mono;
    int FontHeight = 0;

    std::deque<double> FrameMs;
    Clock::time_point Sampled;
    uint64_t SampledAt = 0;
    uint64_t ProcessCpu = 0;
    std::vector<ThreadTimes> ThreadCpu;
    GpuEngines Engines;
    VideoAdapter Video;
    Readings Now;

    [[gsl::suppress("type.1")]] [[nodiscard]] double Scale() const noexcept
    {
        RECT client{};
        GetClientRect(Title, &client);
        return std::clamp(static_cast<double>(client.bottom) / 1080.0, 0.75, 2.0);
    }

    void Tick() noexcept
    {
        if (Stop.load())
        {
            DestroyWindow(Window);
            return;
        }
        TakeFrames();
        PollToggle();
        if (Title == nullptr || IsWindow(Title) == FALSE)
        {
            Title = nullptr;
            ShowWindow(Window, SW_HIDE);
            if (Searches++ % kSearchEvery != 0)
            {
                return;
            }
            Title = FindTitleWindow();
            if (Title == nullptr)
            {
                return;
            }
        }
        if (!Shown)
        {
            ShowWindow(Window, SW_HIDE);
            return;
        }
        if (Clock::now() - Sampled >= kSampleEvery)
        {
            Sample();
        }
        Follow();
        InvalidateRect(Window, nullptr, FALSE);
    }

    [[gsl::suppress("type.1")]] [[gsl::suppress("f.6")]] void TakeFrames() noexcept
    {
        try
        {
            for (const double frame : Graphics::TakeFrameTimes())
            {
                FrameMs.push_back(frame);
            }
            double kept = 0;
            for (auto frame = FrameMs.rbegin(); frame != FrameMs.rend(); ++frame)
            {
                kept += *frame;
                if (kept > kSummaryMs &&
                    std::distance(FrameMs.rbegin(), frame) >= static_cast<std::ptrdiff_t>(kGraphFrames))
                {
                    FrameMs.erase(FrameMs.begin(), frame.base());
                    break;
                }
            }
        }
        catch (...) // NOLINT(bugprone-empty-catch): frames are shown when memory allows.
        {
        }
    }

    // Shift+F1, while one of this process's windows is in front, shows or hides the overlay.
    void PollToggle() noexcept
    {
        DWORD process = 0;
        GetWindowThreadProcessId(GetForegroundWindow(), &process);
        const bool down = process == GetCurrentProcessId() && (GetAsyncKeyState(VK_F1) & 0x8000) != 0 &&
                          (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0;
        if (down && !KeyDown)
        {
            Shown = !Shown;
            if (Shown)
            {
                Restart();
            }
        }
        KeyDown = down;
    }

    // Counters start over when the overlay shows, so its first readings cover only the time it's been shown.
    [[gsl::suppress("f.6")]] void Restart() noexcept
    {
        try
        {
            Now = {};
            SampledAt = 0;
            ThreadCpu.clear();
            Sample();
        }
        catch (...) // NOLINT(bugprone-empty-catch): shown on the next sample.
        {
        }
    }

    [[gsl::suppress("f.6")]] [[gsl::suppress("type.1")]] void Sample() noexcept
    {
        try
        {
            Sampled = Clock::now();
            const uint64_t now = Now100ns();
            const uint64_t wall = SampledAt == 0 ? 0 : now - SampledAt;
            SampledAt = now;
            Now.Processors = GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);

            FILETIME created{};
            FILETIME exited{};
            FILETIME kernel{};
            FILETIME user{};
            if (GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user) != FALSE)
            {
                const uint64_t cpu = Ticks(kernel) + Ticks(user);
                Now.Cpu = wall == 0 ? std::nullopt : std::optional(CpuPercent(cpu - ProcessCpu, wall, Now.Processors));
                ProcessCpu = cpu;
            }
            auto threads = SampleThreads(GetCurrentProcessId(), GetCurrentThreadId());
            Now.Threads = wall == 0 ? std::vector<ThreadUse>{} : BusiestThreads(ThreadCpu, threads, wall, kTopThreads);
            ThreadCpu = std::move(threads);

            if (const auto gpu = Engines.Sample())
            {
                Now.Gpu = gpu;
            }
            if (!Video.Adapter && Video.Name.empty())
            {
                Video.Open();
                if (Video.Name.empty())
                {
                    Video.Name = L"no GPU";
                }
            }
            DXGI_QUERY_VIDEO_MEMORY_INFO video{};
            if (Video.Adapter &&
                SUCCEEDED(Video.Adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &video)))
            {
                Now.Video = video;
            }
            PROCESS_MEMORY_COUNTERS_EX memory{};
            memory.cb = sizeof(memory);
            if (GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PPROCESS_MEMORY_COUNTERS>(&memory),
                                     sizeof(memory)) != FALSE)
            {
                Now.WorkingSet = memory.WorkingSetSize;
                Now.Private = memory.PrivateUsage;
            }
        }
        catch (...) // NOLINT(bugprone-empty-catch): the last readings stay up.
        {
        }
    }

    [[nodiscard]] std::vector<Line> Lines() const
    {
        std::vector<Line> lines;
        const std::vector<double> frames(FrameMs.begin(), FrameMs.end());
        double kept = 0;
        size_t first = frames.size();
        while (first > 0 && kept < kSummaryMs)
        {
            kept += frames.at(--first);
        }
        const auto summary = SummarizeFrames(std::span(frames).subspan(first));
        if (summary.Frames == 0)
        {
            lines.push_back({.Text = L"FPS    -", .Colour = kForeground});
            lines.push_back({.Text = Graphics::ConsolePresents() == 0 ? L"Frame  no console presents yet" : L"Frame  -",
                             .Colour = kMuted});
        }
        else
        {
            lines.push_back(
                {.Text = std::format(L"FPS    {:5.1f}   1% low {:5.1f}", summary.Fps, summary.OnePercentLowFps),
                 .Colour = kForeground});
            lines.push_back(
                {.Text = std::format(L"Frame  {:5.1f} ms  avg {:5.1f} ms", summary.CurrentMs, summary.AverageMs),
                 .Colour = kMuted});
        }
        lines.push_back({.Text = {}, .Colour = kForeground}); // The graph goes here.
        lines.push_back({.Text = Now.Cpu ? std::format(L"CPU    {:5.1f}%  of {} threads", *Now.Cpu, Now.Processors)
                                         : std::format(L"CPU    -       of {} threads", Now.Processors),
                         .Colour = kForeground});
        for (const auto& thread : Now.Threads)
        {
            std::wstring name = thread.Name.empty() ? std::format(L"thread {}", thread.Id) : thread.Name;
            constexpr size_t kLongestName = 22;
            if (name.size() > kLongestName)
            {
                name.resize(kLongestName - 1);
                name += L'\x2026';
            }
            lines.push_back({.Text = std::format(L"  {:5.1f}%  {}", thread.Percent, name), .Colour = kMuted});
        }
        lines.push_back({.Text = Now.Gpu ? std::format(L"GPU    {:5.1f}%  {}", *Now.Gpu, Video.Name)
                                         : std::format(L"GPU    -       {}", Video.Name),
                         .Colour = kForeground});
        if (Now.Video)
        {
            lines.push_back({.Text = std::format(L"VRAM   {} of {} budget", FormatBytes(Now.Video->CurrentUsage),
                                                 FormatBytes(Now.Video->Budget)),
                             .Colour = Now.Video->CurrentUsage > Now.Video->Budget ? kStall : kMuted});
        }
        lines.push_back({.Text = std::format(L"RAM    {} working set, {} private", FormatBytes(Now.WorkingSet),
                                             FormatBytes(Now.Private)),
                         .Colour = kMuted});
        if (Graphics::ConsolePresents() != 0 && Graphics::PresentedFrames() == 0)
        {
            lines.push_back({.Text = L"Nothing shown yet: no frame was made presentable", .Colour = kSlow});
        }
        lines.push_back({.Text = L"Shift+F1 hides", .Colour = kFaint});
        return lines;
    }

    [[gsl::suppress("type.1")]] void MakeFont(int height) noexcept
    {
        if (Mono && FontHeight == height)
        {
            return;
        }
        FontHeight = height;
        Mono.reset(CreateFontW(-height, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                               CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, FIXED_PITCH | FF_MODERN, L"Consolas"));
    }

    // The panel's size for `lines` at the current scale.
    [[gsl::suppress("type.1")]] [[nodiscard]] SIZE Measure(HDC target, std::span<const Line> lines) const noexcept
    {
        const double scale = Scale();
        const int padding = static_cast<int>(10 * scale);
        int width = static_cast<int>(kGraphFrames) * std::max(1, static_cast<int>(2 * scale));
        int height = 0;
        for (const auto& line : lines)
        {
            if (line.Text.empty())
            {
                height += GraphHeight() + (padding / 2);
                continue;
            }
            SIZE size{};
            GetTextExtentPoint32W(target, line.Text.data(), static_cast<int>(line.Text.size()), &size);
            width = std::max(width, static_cast<int>(size.cx));
            height += size.cy;
        }
        return {.cx = width + (2 * padding), .cy = height + (2 * padding)};
    }

    [[gsl::suppress("type.1")]] [[nodiscard]] int GraphHeight() const noexcept
    {
        return static_cast<int>(48 * Scale());
    }

    // Covers the top-left corner of the title's client area, just above it, and hides while it's minimised.
    [[gsl::suppress("type.1")]] [[gsl::suppress("f.6")]] void Follow() noexcept
    {
        RECT client{};
        POINT origin{};
        if (IsIconic(Title) != FALSE || IsWindowVisible(Title) == FALSE || GetClientRect(Title, &client) == FALSE ||
            ClientToScreen(Title, &origin) == FALSE)
        {
            ShowWindow(Window, SW_HIDE);
            return;
        }
        HDC screen = GetDC(Window);
        if (screen == nullptr)
        {
            return;
        }
        MakeFont(static_cast<int>(14 * Scale()));
        HGDIOBJ previous = SelectObject(screen, Mono.get());
        std::vector<Line> lines;
        try
        {
            lines = Lines();
        }
        catch (...) // NOLINT(bugprone-empty-catch): measured as empty.
        {
        }
        const SIZE size = Measure(screen, lines);
        SelectObject(screen, previous);
        ReleaseDC(Window, screen);

        const int margin = static_cast<int>(12 * Scale());
        const RECT placed{.left = origin.x + margin,
                          .top = origin.y + margin,
                          .right = origin.x + margin + std::min(size.cx, client.right - margin),
                          .bottom = origin.y + margin + std::min(size.cy, client.bottom - margin)};
        // Above the title and any other OpenEra window right over it (the splash, which stays until a frame shows),
        // unless it's already there.
        HWND below = Title;
        for (HWND window = GetWindow(Title, GW_HWNDPREV); window != nullptr && IsOpenEraWindow(window);
             window = GetWindow(window, GW_HWNDPREV))
        {
            below = window;
        }
        const bool above = below == Window;
        UINT flags = SWP_NOACTIVATE | SWP_SHOWWINDOW;
        if (above)
        {
            flags |= SWP_NOZORDER;
        }
        const bool moved = placed.left != Placed.left || placed.top != Placed.top || placed.right != Placed.right ||
                           placed.bottom != Placed.bottom;
        if (!moved && above && IsWindowVisible(Window) != FALSE)
        {
            return;
        }
        Placed = placed;
        SetWindowPos(Window, GetWindow(below, GW_HWNDPREV), placed.left, placed.top, placed.right - placed.left,
                     placed.bottom - placed.top, flags);
    }

    [[gsl::suppress("type.1")]] [[gsl::suppress("f.6")]] void Paint(HDC target) const noexcept
    {
        RECT client{};
        GetClientRect(Window, &client);
        if (client.right <= 0 || client.bottom <= 0)
        {
            return;
        }
        HDC memory = CreateCompatibleDC(target);
        HBITMAP bitmap = CreateCompatibleBitmap(target, client.right, client.bottom);
        if (memory == nullptr || bitmap == nullptr)
        {
            if (bitmap != nullptr)
            {
                DeleteObject(bitmap);
            }
            if (memory != nullptr)
            {
                DeleteDC(memory);
            }
            return;
        }
        HGDIOBJ previousBitmap = SelectObject(memory, bitmap);
        HGDIOBJ previousFont = SelectObject(memory, Mono.get());
        Fill(memory, client, kBackground);
        try
        {
            Draw(memory, Lines());
        }
        catch (...) // NOLINT(bugprone-empty-catch): drawn blank.
        {
        }
        BitBlt(target, 0, 0, client.right, client.bottom, memory, 0, 0, SRCCOPY);
        SelectObject(memory, previousFont);
        SelectObject(memory, previousBitmap);
        DeleteObject(bitmap);
        DeleteDC(memory);
    }

    static void Fill(HDC target, const RECT& area, COLORREF colour) noexcept
    {
        SetBkColor(target, colour);
        ExtTextOutW(target, 0, 0, ETO_OPAQUE, &area, nullptr, 0, nullptr);
    }

    [[gsl::suppress("type.1")]] void Draw(HDC memory, std::span<const Line> lines) const noexcept
    {
        const double scale = Scale();
        const int padding = static_cast<int>(10 * scale);
        SetBkMode(memory, TRANSPARENT);
        int top = padding;
        for (const auto& line : lines)
        {
            if (line.Text.empty())
            {
                DrawGraph(memory, padding, top);
                top += GraphHeight() + (padding / 2);
                continue;
            }
            SetTextColor(memory, line.Colour);
            TextOutW(memory, padding, top, line.Text.data(), static_cast<int>(line.Text.size()));
            SIZE size{};
            GetTextExtentPoint32W(memory, line.Text.data(), static_cast<int>(line.Text.size()), &size);
            top += size.cy;
        }
    }

    // The latest kGraphFrames frame times as bars, newest on the right, with 16.7 and 33.3 ms guides.
    [[gsl::suppress("type.1")]] void DrawGraph(HDC memory, int left, int top) const noexcept
    {
        const int height = GraphHeight();
        const int bar = std::max(1, static_cast<int>(2 * Scale()));
        const int width = static_cast<int>(kGraphFrames) * bar;
        Fill(memory, {.left = left, .top = top, .right = left + width, .bottom = top + height}, kLine);
        const auto shown = static_cast<std::ptrdiff_t>(std::min(FrameMs.size(), kGraphFrames));
        const auto recent = std::ranges::subrange(std::prev(FrameMs.end(), shown), FrameMs.end());
        double ceiling = kGraphFloorMs;
        for (const double ms : recent)
        {
            ceiling = std::max(ceiling, ms);
        }
        const auto rowOf = [&](double ms) noexcept { return top + height - BarHeight(ms / ceiling, height); };
        for (const double guide : {1000.0 / 60, 1000.0 / 30})
        {
            const int row = rowOf(guide);
            Fill(memory, {.left = left, .top = row, .right = left + width, .bottom = row + 1}, kFaint);
        }
        int x = left + width - (static_cast<int>(shown) * bar);
        for (const double ms : recent)
        {
            COLORREF colour = kAccent;
            if (ms > 1000.0 / 20)
            {
                colour = kStall;
            }
            else if (ms > 1000.0 / 30)
            {
                colour = kSlow;
            }
            Fill(memory, {.left = x, .top = rowOf(ms), .right = x + std::max(1, bar - 1), .bottom = top + height},
                 colour);
            x += bar;
        }
    }

    // `share` (0 to 1) of `height` pixels.
    [[gsl::suppress("type.1")]] static int BarHeight(double share, int height) noexcept
    {
        return static_cast<int>(std::lround(std::clamp(share, 0.0, 1.0) * height));
    }

    static LRESULT CALLBACK Procedure(HWND window, UINT message, WPARAM wParam, LPARAM lParam) noexcept
    {
        auto* const state = std::bit_cast<State*>(GetWindowLongPtrW(window, GWLP_USERDATA));
        switch (message)
        {
        case WM_NCCREATE:
        {
            const auto* const create = std::bit_cast<const CREATESTRUCTW*>(lParam);
            SetWindowLongPtrW(window, GWLP_USERDATA, std::bit_cast<LONG_PTR>(create->lpCreateParams));
            break;
        }
        case WM_TIMER:
            if (state != nullptr && wParam == kFrameTimer)
            {
                state->Tick();
            }
            return 0;
        case WM_PAINT:
        {
            PAINTSTRUCT paint{};
            HDC target = BeginPaint(window, &paint);
            if (state != nullptr && target != nullptr)
            {
                state->Paint(target);
            }
            EndPaint(window, &paint);
            return 0;
        }
        case WM_ERASEBKGND:
            return 1;
        case WM_MOUSEACTIVATE:
            return MA_NOACTIVATE;
        case WM_DESTROY:
            KillTimer(window, kFrameTimer);
            PostQuitMessage(0);
            return 0;
        default:
            break;
        }
        return DefWindowProcW(window, message, wParam, lParam);
    }

    void Run() noexcept
    {
        HINSTANCE instance = GetModuleHandleW(nullptr);
        WNDCLASSEXW windowClass{};
        windowClass.cbSize = sizeof(windowClass);
        windowClass.lpfnWndProc = &Procedure;
        windowClass.hInstance = instance;
        windowClass.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        windowClass.lpszClassName = kClassName;
        if (RegisterClassExW(&windowClass) == 0 && GetLastError() != ERROR_CLASS_ALREADY_EXISTS)
        {
            return;
        }
        // Layered to show the title through it, transparent so clicks reach the title, and never activated or on
        // the taskbar.
        Window = CreateWindowExW(WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW, kClassName,
                                 L"OpenEra performance", WS_POPUP, 0, 0, 0, 0, nullptr, nullptr, instance, this);
        if (Window != nullptr)
        {
            SetLayeredWindowAttributes(Window, 0, kOpacity, LWA_ALPHA);
            SetTimer(Window, kFrameTimer, kFrameMs, nullptr);
            MSG message{};
            while (GetMessageW(&message, nullptr, 0, 0) > 0)
            {
                TranslateMessage(&message);
                DispatchMessageW(&message);
            }
        }
        UnregisterClassW(kClassName, instance);
    }
};

PerformanceOverlay::PerformanceOverlay(bool shown)
    : m_state(std::make_unique<State>())
{
    m_state->Shown = shown;
    m_state->Thread = std::thread(
        [state = m_state.get()]() noexcept
        {
            if (state->Shown)
            {
                state->Restart();
            }
            state->Run();
        });
}

PerformanceOverlay::~PerformanceOverlay()
{
    m_state->Stop.store(true);
    try
    {
        if (m_state->Thread.joinable())
        {
            m_state->Thread.join();
        }
    }
    catch (...)
    {
        // A join can't fail for a running thread of ours; leave it rather than end the process.
        [[maybe_unused]] const State* const leaked = m_state.release();
    }
}
} // namespace OpenEra::App
