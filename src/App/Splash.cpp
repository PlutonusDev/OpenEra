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
constexpr double kFadeIn = 0.35;
constexpr double kRise = 0.9;
constexpr double kFadeOut = 0.45;
// Titles that present at once still get the whole intro rather than a flicker.
constexpr double kLeastShown = 1.4;
constexpr double kTurnsPerSecond = 0.85;
constexpr int kDots = 12;
// Title windows are looked for every few frames until one shows.
constexpr int kSearchEvery = 6;

struct Colour
{
    double Red = 0;
    double Green = 0;
    double Blue = 0;
};

constexpr Colour kBackground{.Red = 11, .Green = 13, .Blue = 18};
constexpr Colour kWordmark{.Red = 240, .Green = 242, .Blue = 246};
constexpr Colour kAccent{.Red = 92, .Green = 168, .Blue = 255};
constexpr Colour kDim{.Red = 120, .Green = 128, .Blue = 142};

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

// An antialiased disc in a top-down 32-bit DIB `width` pixels wide.
[[gsl::suppress("type.1")]] void FillDisc(std::span<uint32_t> pixels, int width, double centreX, double centreY,
                                          double radius, const Colour& colour) noexcept
{
    if (width <= 0)
    {
        return;
    }
    const int height = static_cast<int>(pixels.size()) / width;
    const int left = std::max(0, static_cast<int>(centreX - radius - 1));
    const int right = std::min(width - 1, static_cast<int>(centreX + radius + 1));
    const int top = std::max(0, static_cast<int>(centreY - radius - 1));
    const int bottom = std::min(height - 1, static_cast<int>(centreY + radius + 1));
    for (int y = top; y <= bottom; ++y)
    {
        for (int x = left; x <= right; ++x)
        {
            const double distance = std::hypot(x + 0.5 - centreX, y + 0.5 - centreY);
            const double coverage = std::clamp(radius + 0.5 - distance, 0.0, 1.0);
            if (coverage <= 0)
            {
                continue;
            }
            uint32_t& pixel =
                pixels.subspan((static_cast<size_t>(y) * static_cast<size_t>(width)) + static_cast<size_t>(x)).front();
            pixel = ToPixel(Mix(FromPixel(pixel), colour, coverage));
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

    void Make(int height, int weight) noexcept
    {
        if (Handle != nullptr && Height == height)
        {
            return;
        }
        Reset();
        Height = height;
        Handle = CreateFontW(-height, 0, 0, 0, weight, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                             CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
    }
};
} // namespace

[[gsl::suppress("f.4")]] SplashFrame SplashFrameAt(double seconds, std::optional<double> dismissed) noexcept
{
    const double shown = std::max(seconds, 0.0);
    SplashFrame frame;
    frame.Opacity = EaseOut(shown / kFadeIn);
    frame.Reveal = EaseOut(shown / kRise);
    frame.Spin = shown * kTurnsPerSecond;
    if (dismissed)
    {
        const double leaving = std::clamp((shown - std::max(*dismissed, kLeastShown)) / kFadeOut, 0.0, 1.0);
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
    Font Wordmark;
    Font Small;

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

    // Where the wordmark, spinner and status go, centred in the window.
    [[gsl::suppress("type.1")]] [[nodiscard]] RECT Content() const noexcept
    {
        RECT client{};
        GetClientRect(Window, &client);
        const double scale = Scale();
        const int width = std::min(static_cast<int>(client.right), static_cast<int>(760 * scale));
        const int height = std::min(static_cast<int>(client.bottom), static_cast<int>(300 * scale));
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

    // The wordmark ("Open" and "Era" in the accent), the spinner under it and the status under that.
    [[gsl::suppress("type.1")]] void Draw(HDC memory, std::span<uint32_t> pixels, int width) noexcept
    {
        const double scale = Scale();
        const double reveal = Frame.Reveal;
        const int rise = static_cast<int>((1 - reveal) * 28 * scale);
        Wordmark.Make(static_cast<int>(96 * scale), FW_SEMIBOLD);
        Small.Make(static_cast<int>(22 * scale), FW_NORMAL);
        SetBkMode(memory, TRANSPARENT);

        HGDIOBJ previous = SelectObject(memory, Wordmark.Handle);
        constexpr std::wstring_view kOpen = L"Open";
        constexpr std::wstring_view kEra = L"Era";
        SIZE open{};
        SIZE era{};
        GetTextExtentPoint32W(memory, kOpen.data(), static_cast<int>(kOpen.size()), &open);
        GetTextExtentPoint32W(memory, kEra.data(), static_cast<int>(kEra.size()), &era);
        const int wordTop = static_cast<int>(24 * scale) + rise;
        const int wordLeft = (width - (open.cx + era.cx)) / 2;
        SetTextColor(memory, ToColorRef(Mix(kBackground, kWordmark, reveal)));
        TextOutW(memory, wordLeft, wordTop, kOpen.data(), static_cast<int>(kOpen.size()));
        SetTextColor(memory, ToColorRef(Mix(kBackground, kAccent, reveal)));
        TextOutW(memory, wordLeft + open.cx, wordTop, kEra.data(), static_cast<int>(kEra.size()));

        // Dots around a ring, brightest at the head and fading behind it.
        const double ringRadius = 22 * scale;
        const double dotRadius = 3.6 * scale;
        const double centreX = width / 2.0;
        const double centreY = static_cast<double>(wordTop) + static_cast<double>(open.cy) + (44 * scale);
        const double head = std::fmod(Frame.Spin, 1.0) * kDots;
        for (int dot = 0; dot < kDots; ++dot)
        {
            const double angle = (2 * std::numbers::pi * dot / kDots) - (std::numbers::pi / 2);
            const double behind = std::fmod(head - dot + kDots, static_cast<double>(kDots)) / kDots;
            const double strength = 0.15 + (0.85 * (1 - behind) * (1 - behind));
            FillDisc(pixels, width, centreX + (ringRadius * std::cos(angle)), centreY + (ringRadius * std::sin(angle)),
                     dotRadius * (0.75 + (0.25 * (1 - behind))), Mix(kBackground, kAccent, strength * reveal));
        }

        SelectObject(memory, Small.Handle);
        SIZE status{};
        GetTextExtentPoint32W(memory, Status.data(), static_cast<int>(Status.size()), &status);
        SetTextColor(memory, ToColorRef(Mix(kBackground, kDim, reveal)));
        TextOutW(memory, (width - status.cx) / 2, static_cast<int>(centreY + ringRadius + (30 * scale)), Status.data(),
                 static_cast<int>(Status.size()));
        SelectObject(memory, previous);
    }

    // OpenEra's version in the bottom-right corner, drawn on full repaints.
    [[gsl::suppress("type.1")]] void PaintVersion(HDC target) noexcept
    {
        RECT client{};
        GetClientRect(Window, &client);
        const double scale = Scale();
        Small.Make(static_cast<int>(22 * scale), FW_NORMAL);
        HGDIOBJ previous = SelectObject(target, Small.Handle);
        SetBkMode(target, TRANSPARENT);
        SetTextColor(target, ToColorRef(Mix(kBackground, kDim, 0.6)));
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
