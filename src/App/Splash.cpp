#include "Splash.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <numbers>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

#include <Windows.h>

#include "Graphics/ConsoleDevice.h"

namespace OpenEra::App
{
namespace
{
constexpr const wchar_t* kClassName = L"OpenEraSplash";
constexpr UINT_PTR kFrameTimer = 1;
constexpr UINT kFrameMs = 16;
// Title windows are looked for every few frames until one shows.
constexpr int kSearchEvery = 6;
// The most of a display name the status shows.
constexpr size_t kLongestName = 40;

// The timeline, in seconds.
constexpr double kFadeIn = 0.25;
constexpr double kRingsFrom = 0.05;
constexpr double kRingsFor = 0.7;
constexpr double kBarsFrom = 0.45;
constexpr double kBarsFor = 0.6;
constexpr double kWordsFrom = 0.7;
constexpr double kWordsFor = 0.5;
constexpr double kSweepEvery = 1.4;
constexpr double kFadeOut = 0.35;

struct Colour
{
    double Red = 0;
    double Green = 0;
    double Blue = 0;
};

// openera.space's palette.
constexpr Colour kBackground{.Red = 0x11, .Green = 0x11, .Blue = 0x11};
constexpr Colour kLine{.Red = 0x26, .Green = 0x26, .Blue = 0x26};
constexpr Colour kForeground{.Red = 0xEC, .Green = 0xEB, .Blue = 0xE6};
constexpr Colour kMuted{.Red = 0xA0, .Green = 0x9F, .Blue = 0x99};
constexpr Colour kFaint{.Red = 0x6D, .Green = 0x6C, .Blue = 0x67};
constexpr Colour kAccent{.Red = 0x23, .Green = 0xA9, .Blue = 0x5C};

constexpr Colour Mix(const Colour& from, const Colour& to, double amount) noexcept
{
    return {.Red = from.Red + ((to.Red - from.Red) * amount),
            .Green = from.Green + ((to.Green - from.Green) * amount),
            .Blue = from.Blue + ((to.Blue - from.Blue) * amount)};
}

// lround of a value clamped to 0-255 always fits.
[[gsl::suppress("type.1")]] uint32_t Channel(double value) noexcept
{
    return static_cast<uint32_t>(std::lround(std::clamp(value, 0.0, 255.0)));
}

COLORREF ToColorRef(const Colour& colour) noexcept
{
    return Channel(colour.Red) | (Channel(colour.Green) << 8) | (Channel(colour.Blue) << 16);
}

// A DIB section pixel: blue in the low byte.
uint32_t ToPixel(const Colour& colour) noexcept
{
    return Channel(colour.Blue) | (Channel(colour.Green) << 8) | (Channel(colour.Red) << 16);
}

[[gsl::suppress("type.1")]] constexpr Colour FromPixel(uint32_t pixel) noexcept
{
    return {.Red = static_cast<double>((pixel >> 16) & 0xFF),
            .Green = static_cast<double>((pixel >> 8) & 0xFF),
            .Blue = static_cast<double>(pixel & 0xFF)};
}

constexpr double EaseOut(double amount) noexcept
{
    const double rest = 1 - std::clamp(amount, 0.0, 1.0);
    return 1 - (rest * rest * rest);
}

constexpr double EaseInOut(double amount) noexcept
{
    const double t = std::clamp(amount, 0.0, 1.0);
    const double rest = 2 - (2 * t);
    return t < 0.5 ? 4 * t * t * t : 1 - (rest * rest * rest / 2);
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
            std::array<wchar_t, 64> className{};
            GetClassNameW(window, className.data(), 64);
            RECT client{};
            if (process != GetCurrentProcessId() || IsWindowVisible(window) == FALSE ||
                std::wstring_view(className.data()).starts_with(L"OpenEra") ||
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

// The first installed face of `preferred`, else `fallback`.
std::wstring_view FontFace(std::wstring_view preferred, std::wstring_view fallback) noexcept
{
    LOGFONTW query{};
    query.lfCharSet = DEFAULT_CHARSET;
    std::ranges::copy(preferred.substr(0, LF_FACESIZE - 1), std::begin(query.lfFaceName));
    HDC screen = GetDC(nullptr);
    // NOLINTNEXTLINE(misc-const-correctness): written through the callback context.
    bool found = false;
    EnumFontFamiliesExW(
        screen, &query,
        [](const LOGFONTW*, const TEXTMETRICW*, DWORD, LPARAM context) noexcept -> int
        {
            *std::bit_cast<bool*>(context) = true;
            return 0;
        },
        std::bit_cast<LPARAM>(&found), 0);
    ReleaseDC(nullptr, screen);
    return found ? preferred : fallback;
}

struct Point
{
    double X = 0;
    double Y = 0;
};

[[nodiscard]] double Distance(const Point& from, const Point& to) noexcept
{
    return std::hypot(to.X - from.X, to.Y - from.Y);
}

// Distance from `point` to the segment from `start` to `end`.
[[nodiscard]] double DistanceToSegment(const Point& point, const Point& start, const Point& end) noexcept
{
    const double dx = end.X - start.X;
    const double dy = end.Y - start.Y;
    const double length = (dx * dx) + (dy * dy);
    const double along =
        length <= 0 ? 0 : std::clamp((((point.X - start.X) * dx) + ((point.Y - start.Y) * dy)) / length, 0.0, 1.0);
    return Distance(point, {.X = start.X + (along * dx), .Y = start.Y + (along * dy)});
}

// The mark, in units of its outer ring's radius around that ring's centre (y down): two rings, and an E of
// three outlined bars traced out of them. Every stroke is kStroke wide.
constexpr double kStroke = 0.135;
constexpr double kInnerRing = 0.63;
constexpr std::array<Point, 5> kTopBar{{{.X = 0.81, .Y = -0.70},
                                        {.X = 2.33, .Y = -0.70},
                                        {.X = 2.33, .Y = -1.03},
                                        {.X = 0.66, .Y = -1.03},
                                        {.X = 0.46, .Y = -0.90}}};
constexpr std::array<Point, 4> kMiddleBar{
    {{.X = 1.06, .Y = 0.13}, {.X = 2.05, .Y = 0.13}, {.X = 2.05, .Y = -0.13}, {.X = 1.06, .Y = -0.13}}};
constexpr std::array<Point, 5> kBottomBar{{{.X = 0.81, .Y = 0.70},
                                           {.X = 2.33, .Y = 0.70},
                                           {.X = 2.33, .Y = 1.03},
                                           {.X = 0.66, .Y = 1.03},
                                           {.X = 0.46, .Y = 0.90}}};
constexpr double kMarkLeft = -1.0 - (kStroke / 2);
constexpr double kMarkRight = 2.33 + (kStroke / 2);
constexpr double kMarkHalfHeight = 1.03 + (kStroke / 2);

// Distance to the part of a ring drawn so far: `drawn` of a turn from the top, clockwise or not.
[[nodiscard]] double DistanceToRing(const Point& point, double radius, double drawn, bool clockwise) noexcept
{
    if (drawn <= 0)
    {
        return 1e9;
    }
    constexpr double kTurn = 2 * std::numbers::pi;
    double angle = std::atan2(point.Y, point.X) + (std::numbers::pi / 2); // From the top, clockwise on screen.
    if (!clockwise)
    {
        angle = -angle;
    }
    angle = std::fmod(angle + (2 * kTurn), kTurn);
    if (angle <= drawn * kTurn)
    {
        return std::abs(std::hypot(point.X, point.Y) - radius);
    }
    const double end = ((clockwise ? drawn : -drawn) * kTurn) - (std::numbers::pi / 2);
    return std::min(Distance(point, {.X = 0, .Y = -radius}),
                    Distance(point, {.X = radius * std::cos(end), .Y = radius * std::sin(end)}));
}

// Distance to the first `drawn` of a bar's length.
[[nodiscard]] double DistanceToBar(const Point& point, std::span<const Point> bar, double drawn) noexcept
{
    double total = 0;
    for (size_t i = 1; i < bar.size(); ++i)
    {
        total += Distance(bar.subspan(i - 1).front(), bar.subspan(i).front());
    }
    double left = drawn * total;
    double nearest = 1e9;
    for (size_t i = 1; i < bar.size() && left > 0; ++i)
    {
        const Point& start = bar.subspan(i - 1).front();
        const Point& end = bar.subspan(i).front();
        const double length = Distance(start, end);
        const double part = length <= 0 ? 1 : std::min(1.0, left / length);
        nearest = std::min(nearest, DistanceToSegment(point, start,
                                                      {.X = start.X + ((end.X - start.X) * part),
                                                       .Y = start.Y + ((end.Y - start.Y) * part)}));
        left -= length;
    }
    return nearest;
}

// The mark centred on (`centreX`, `centreY`) with an outer ring `radius` pixels across, antialiased into a
// top-down 32-bit DIB `width` pixels wide.
[[gsl::suppress("type.1")]] void DrawMark(std::span<uint32_t> pixels, int width, double centreX, double centreY,
                                          double radius, const SplashFrame& frame) noexcept
{
    if (width <= 0 || radius <= 0)
    {
        return;
    }
    const int height = static_cast<int>(pixels.size()) / width;
    const int left = std::max(0, static_cast<int>(centreX + (kMarkLeft * radius)) - 2);
    const int right = std::min(width - 1, static_cast<int>(centreX + (kMarkRight * radius)) + 2);
    const int top = std::max(0, static_cast<int>(centreY - (kMarkHalfHeight * radius)) - 2);
    const int bottom = std::min(height - 1, static_cast<int>(centreY + (kMarkHalfHeight * radius)) + 2);
    const double halfStroke = kStroke * radius / 2;
    const double barsTop = std::clamp(frame.Bars * 1.25, 0.0, 1.0);
    const double barsMiddle = std::clamp((frame.Bars * 1.25) - 0.25, 0.0, 1.0);
    for (int y = top; y <= bottom; ++y)
    {
        for (int x = left; x <= right; ++x)
        {
            const Point point{.X = (x + 0.5 - centreX) / radius, .Y = (y + 0.5 - centreY) / radius};
            const double ring = std::min(DistanceToRing(point, 1.0, frame.Rings, true),
                                         DistanceToRing(point, kInnerRing, frame.Rings, false));
            const double bar =
                std::min({DistanceToBar(point, kTopBar, barsTop), DistanceToBar(point, kMiddleBar, barsMiddle),
                          DistanceToBar(point, kBottomBar, barsTop)});
            const double white = std::clamp(halfStroke + 0.5 - (ring * radius), 0.0, 1.0);
            const double green = std::clamp(halfStroke + 0.5 - (bar * radius), 0.0, 1.0);
            if (white <= 0 && green <= 0)
            {
                continue;
            }
            uint32_t& pixel =
                pixels.subspan((static_cast<size_t>(y) * static_cast<size_t>(width)) + static_cast<size_t>(x)).front();
            pixel = ToPixel(Mix(Mix(FromPixel(pixel), kForeground, white), kAccent, green));
        }
    }
}

// A solid rectangle, clipped to the DIB.
[[gsl::suppress("type.1")]] void FillArea(std::span<uint32_t> pixels, int width, RECT area,
                                          const Colour& colour) noexcept
{
    if (width <= 0)
    {
        return;
    }
    const int height = static_cast<int>(pixels.size()) / width;
    const uint32_t value = ToPixel(colour);
    for (int y = std::max(0, static_cast<int>(area.top)); y < std::min(height, static_cast<int>(area.bottom)); ++y)
    {
        for (int x = std::max(0, static_cast<int>(area.left)); x < std::min(width, static_cast<int>(area.right)); ++x)
        {
            pixels.subspan((static_cast<size_t>(y) * static_cast<size_t>(width)) + static_cast<size_t>(x)).front() =
                value;
        }
    }
}

struct Font
{
    HFONT Handle = nullptr;
    int Height = 0;

    Font() = default;
    Font(const Font&) = delete;
    Font& operator=(const Font&) = delete;
    Font(Font&&) = delete;
    Font& operator=(Font&&) = delete;
    ~Font() { Reset(); }

    void Reset() noexcept
    {
        if (Handle != nullptr)
        {
            DeleteObject(Handle);
            Handle = nullptr;
        }
    }

    void Make(int height, int weight, std::wstring_view face) noexcept
    {
        if (Handle != nullptr && Height == height)
        {
            return;
        }
        Reset();
        Height = height;
        std::array<wchar_t, LF_FACESIZE> name{};
        std::ranges::copy(face.substr(0, LF_FACESIZE - 1), name.begin());
        Handle = CreateFontW(-height, 0, 0, 0, weight, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                             CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, name.data());
    }
};
} // namespace

[[gsl::suppress("f.4")]] SplashFrame SplashFrameAt(double seconds, std::optional<double> dismissed) noexcept
{
    const double shown = std::max(seconds, 0.0);
    SplashFrame frame;
    frame.Opacity = EaseOut(shown / kFadeIn);
    frame.Rings = EaseInOut((shown - kRingsFrom) / kRingsFor);
    frame.Bars = EaseOut((shown - kBarsFrom) / kBarsFor);
    frame.Words = EaseOut((shown - kWordsFrom) / kWordsFor);
    frame.Sweep = std::fmod(shown, kSweepEvery) / kSweepEvery;
    if (dismissed)
    {
        const double leaving = std::clamp((shown - *dismissed) / kFadeOut, 0.0, 1.0);
        frame.Opacity *= 1 - (leaving * leaving);
        frame.Done = leaving >= 1;
    }
    return frame;
}

struct SplashScreen::State
{
    std::wstring Status;
    std::wstring Version;
    std::atomic<bool> Stop{false};
    std::thread Thread;

    // The rest belongs to the splash thread.
    HWND Window = nullptr;
    HWND Title = nullptr;
    int Searches = 0;
    std::chrono::steady_clock::time_point Shown;
    std::optional<double> Dismissed;
    SplashFrame Frame;
    BYTE Alpha = 0;
    RECT Placed{};
    std::wstring_view SansFace;
    std::wstring_view MonoFace;
    Font Wordmark;
    Font Mono;

    [[nodiscard]] double Elapsed() const noexcept
    {
        return std::chrono::duration<double>(std::chrono::steady_clock::now() - Shown).count();
    }

    [[gsl::suppress("type.1")]] [[nodiscard]] double Scale() const noexcept
    {
        RECT client{};
        GetClientRect(Window, &client);
        return std::clamp(static_cast<double>(client.bottom) / 1080.0, 0.5, 2.5);
    }

    // Where the mark, wordmark, loading line and status go, centred in the window.
    [[gsl::suppress("type.1")]] [[nodiscard]] RECT Content() const noexcept
    {
        RECT client{};
        GetClientRect(Window, &client);
        const double scale = Scale();
        const int width = std::min(static_cast<int>(client.right), static_cast<int>(640 * scale));
        const int height = std::min(static_cast<int>(client.bottom), static_cast<int>(400 * scale));
        const int left = (client.right - width) / 2;
        const int top = (client.bottom - height) / 2;
        return {.left = left, .top = top, .right = left + width, .bottom = top + height};
    }

    [[gsl::suppress("type.1")]] void Tick() noexcept
    {
        if (Stop.load())
        {
            DestroyWindow(Window);
            return;
        }
        if (Title == nullptr)
        {
            if (Searches++ % kSearchEvery != 0)
            {
                return;
            }
            Title = FindTitleWindow();
            if (Title == nullptr)
            {
                return;
            }
            Shown = std::chrono::steady_clock::now();
        }
        if (IsWindow(Title) == FALSE)
        {
            DestroyWindow(Window);
            return;
        }
        const double elapsed = Elapsed();
        if (!Dismissed && Graphics::PresentedFrames() != 0)
        {
            Dismissed = elapsed;
        }
        Frame = SplashFrameAt(elapsed, Dismissed);
        if (Frame.Done)
        {
            DestroyWindow(Window);
            return;
        }
        Follow();
        if (const auto alpha = static_cast<BYTE>(Channel(Frame.Opacity * 255)); alpha != Alpha)
        {
            Alpha = alpha;
            SetLayeredWindowAttributes(Window, 0, Alpha, LWA_ALPHA);
        }
        const RECT content = Content();
        InvalidateRect(Window, &content, FALSE);
    }

    // Covers the title window's client area, just above it, and hides while it's minimised.
    void Follow() noexcept
    {
        RECT client{};
        POINT origin{};
        if (IsIconic(Title) != FALSE || IsWindowVisible(Title) == FALSE || GetClientRect(Title, &client) == FALSE ||
            ClientToScreen(Title, &origin) == FALSE)
        {
            ShowWindow(Window, SW_HIDE);
            return;
        }
        const RECT placed{
            .left = origin.x, .top = origin.y, .right = origin.x + client.right, .bottom = origin.y + client.bottom};
        // Directly above the title: after whatever is above it (none: the top, HWND_TOP), unless that's the splash.
        HWND above = GetWindow(Title, GW_HWNDPREV);
        UINT flags = SWP_NOACTIVATE | SWP_SHOWWINDOW;
        if (above == Window)
        {
            flags |= SWP_NOZORDER;
        }
        const bool moved = placed.left != Placed.left || placed.top != Placed.top || placed.right != Placed.right ||
                           placed.bottom != Placed.bottom;
        if (!moved && (flags & SWP_NOZORDER) != 0 && IsWindowVisible(Window) != FALSE)
        {
            return;
        }
        Placed = placed;
        SetWindowPos(Window, above, placed.left, placed.top, placed.right - placed.left, placed.bottom - placed.top,
                     flags);
    }

    [[gsl::suppress("type.1")]] void Paint(HDC target) noexcept
    {
        const RECT content = Content();
        const int width = content.right - content.left;
        const int height = content.bottom - content.top;
        if (width <= 0 || height <= 0)
        {
            return;
        }
        BITMAPINFO info{};
        info.bmiHeader.biSize = sizeof(info.bmiHeader);
        info.bmiHeader.biWidth = width;
        info.bmiHeader.biHeight = -height; // Top-down.
        info.bmiHeader.biPlanes = 1;
        info.bmiHeader.biBitCount = 32;
        info.bmiHeader.biCompression = BI_RGB;
        void* bits = nullptr;
        HDC memory = CreateCompatibleDC(target);
        HBITMAP bitmap = CreateDIBSection(target, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
        if (memory == nullptr || bitmap == nullptr || bits == nullptr)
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
        HGDIOBJ previous = SelectObject(memory, bitmap);
        const std::span pixels(static_cast<uint32_t*>(bits), static_cast<size_t>(width) * static_cast<size_t>(height));
        std::ranges::fill(pixels, ToPixel(kBackground));
        Draw(memory, pixels, width);
        BitBlt(target, content.left, content.top, width, height, memory, 0, 0, SRCCOPY);
        SelectObject(memory, previous);
        DeleteObject(bitmap);
        DeleteDC(memory);
    }

    // The mark, OPENERA under it, then the loading line and the status.
    [[gsl::suppress("type.1")]] void Draw(HDC memory, std::span<uint32_t> pixels, int width) noexcept
    {
        const double scale = Scale();
        const double words = Frame.Words;
        const double radius = 58 * scale;
        const double markWidth = (kMarkRight - kMarkLeft) * radius;
        const double centreX = (width / 2.0) - (markWidth / 2) - (kMarkLeft * radius);
        const double centreY = (40 * scale) + (kMarkHalfHeight * radius);
        DrawMark(pixels, width, centreX, centreY, radius, Frame);

        // OPENERA, tracked out like the site's wordmark.
        const int rise = static_cast<int>((1 - words) * 10 * scale);
        const int wordHeight = static_cast<int>(30 * scale);
        const int tracking = static_cast<int>(std::lround(wordHeight * 0.12));
        Wordmark.Make(wordHeight, FW_SEMIBOLD, SansFace);
        SetBkMode(memory, TRANSPARENT);
        HGDIOBJ previous = SelectObject(memory, Wordmark.Handle);
        constexpr std::wstring_view kName = L"OPENERA";
        SetTextCharacterExtra(memory, tracking);
        SIZE name{};
        GetTextExtentPoint32W(memory, kName.data(), static_cast<int>(kName.size()), &name);
        const int nameTop = static_cast<int>(centreY + (kMarkHalfHeight * radius) + (34 * scale)) + rise;
        SetTextColor(memory, ToColorRef(Mix(kBackground, kForeground, words)));
        TextOutW(memory, (width - (name.cx - tracking)) / 2, nameTop, kName.data(), static_cast<int>(kName.size()));
        SetTextCharacterExtra(memory, 0);

        // A thin line with a green segment running along it.
        const int lineWidth = static_cast<int>(200 * scale);
        const int lineHeight = std::max(1, static_cast<int>(std::lround(2 * scale)));
        const int lineLeft = (width - lineWidth) / 2;
        const int lineTop = nameTop + name.cy + static_cast<int>(26 * scale);
        FillArea(pixels, width,
                 {.left = lineLeft, .top = lineTop, .right = lineLeft + lineWidth, .bottom = lineTop + lineHeight},
                 Mix(kBackground, kLine, words));
        const double segment = 0.3 * lineWidth;
        const double head = EaseInOut(Frame.Sweep) * (lineWidth + segment);
        const int from = lineLeft + std::max(0, static_cast<int>(head - segment));
        const int to = lineLeft + std::min(lineWidth, static_cast<int>(head));
        FillArea(pixels, width, {.left = from, .top = lineTop, .right = to, .bottom = lineTop + lineHeight},
                 Mix(kBackground, kAccent, words));

        Mono.Make(static_cast<int>(15 * scale), FW_NORMAL, MonoFace);
        SelectObject(memory, Mono.Handle);
        SIZE status{};
        GetTextExtentPoint32W(memory, Status.data(), static_cast<int>(Status.size()), &status);
        SetTextColor(memory, ToColorRef(Mix(kBackground, kMuted, words)));
        TextOutW(memory, (width - status.cx) / 2, lineTop + lineHeight + static_cast<int>(20 * scale), Status.data(),
                 static_cast<int>(Status.size()));
        SelectObject(memory, previous);
    }

    // OpenEra's version in the bottom-right corner, drawn on full repaints.
    [[gsl::suppress("type.1")]] void PaintVersion(HDC target) noexcept
    {
        RECT client{};
        GetClientRect(Window, &client);
        const double scale = Scale();
        Mono.Make(static_cast<int>(15 * scale), FW_NORMAL, MonoFace);
        HGDIOBJ previous = SelectObject(target, Mono.Handle);
        SetBkMode(target, TRANSPARENT);
        SetTextColor(target, ToColorRef(kFaint));
        const int margin = static_cast<int>(24 * scale);
        RECT corner{.left = 0, .top = 0, .right = client.right - margin, .bottom = client.bottom - margin};
        DrawTextW(target, Version.data(), static_cast<int>(Version.size()), &corner,
                  DT_RIGHT | DT_BOTTOM | DT_SINGLELINE | DT_NOPREFIX);
        SelectObject(target, previous);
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
                state->PaintVersion(target);
            }
            EndPaint(window, &paint);
            return 0;
        }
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
        SansFace = FontFace(L"IBM Plex Sans", L"Segoe UI");
        MonoFace = FontFace(L"IBM Plex Mono", L"Consolas");
        HINSTANCE instance = GetModuleHandleW(nullptr);
        HBRUSH background = CreateSolidBrush(ToColorRef(kBackground));
        WNDCLASSEXW windowClass{};
        windowClass.cbSize = sizeof(windowClass);
        windowClass.lpfnWndProc = &Procedure;
        windowClass.hInstance = instance;
        windowClass.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        windowClass.hbrBackground = background;
        windowClass.lpszClassName = kClassName;
        if (RegisterClassExW(&windowClass) == 0 && GetLastError() != ERROR_CLASS_ALREADY_EXISTS)
        {
            DeleteObject(background);
            return;
        }
        // Layered for its fades, transparent so clicks reach the title, and never activated or on the taskbar.
        Window = CreateWindowExW(WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW, kClassName,
                                 L"OpenEra", WS_POPUP, 0, 0, 0, 0, nullptr, nullptr, instance, this);
        if (Window != nullptr)
        {
            SetLayeredWindowAttributes(Window, 0, 0, LWA_ALPHA);
            SetTimer(Window, kFrameTimer, kFrameMs, nullptr);
            MSG message{};
            while (GetMessageW(&message, nullptr, 0, 0) > 0)
            {
                TranslateMessage(&message);
                DispatchMessageW(&message);
            }
        }
        UnregisterClassW(kClassName, instance);
        DeleteObject(background);
    }
};

[[gsl::suppress("type.1")]] std::wstring SplashStatus(std::string_view displayName)
{
    constexpr std::wstring_view kStarting = L"Starting ";
    constexpr std::string_view kSpace = " \t\r\n";
    const auto first = displayName.find_first_not_of(kSpace);
    const auto last = displayName.find_last_not_of(kSpace);
    const auto name =
        first == std::string_view::npos ? std::string_view{} : displayName.substr(first, last - first + 1);
    const int length = name.empty() || name.starts_with("ms-resource:")
                           ? 0
                           : MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, name.data(),
                                                 static_cast<int>(name.size()), nullptr, 0);
    if (length <= 0)
    {
        return std::wstring(kStarting) + L"the title";
    }
    std::wstring wide(static_cast<size_t>(length), L'\0');
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, name.data(), static_cast<int>(name.size()), wide.data(), length);
    if (wide.size() > kLongestName)
    {
        wide.resize(kLongestName - 1);
        wide += L'\x2026';
    }
    return std::wstring(kStarting) + wide;
}

SplashScreen::SplashScreen(std::wstring status, std::wstring version)
    : m_state(std::make_unique<State>())
{
    m_state->Status = std::move(status);
    m_state->Version = std::move(version);
    m_state->Thread = std::thread([state = m_state.get()]() noexcept { state->Run(); });
}

SplashScreen::~SplashScreen()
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
