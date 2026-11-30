// Crash test executable, built without the C runtime. It writes through a null pointer, which
// nothing handles. With --filter on its command line it first installs its own unhandled-exception
// filter, which prints "title filter ran" and ends the process. With --wait it runs quietly for
// 11 s first, long enough for OpenEra's first "still running" line.
#include <string_view>

#include <Windows.h>

namespace
{
// `needle` appears in `text`.
bool Contains(const wchar_t* text, const wchar_t* needle) noexcept
{
    const int length = lstrlenW(needle);
    for (; *text != L'\0'; ++text) // NOLINT(cppcoreguidelines-pro-bounds-pointer-arithmetic)
    {
        if (CompareStringOrdinal(text, length, needle, length, FALSE) == CSTR_EQUAL)
        {
            return true;
        }
    }
    return false;
}

LONG WINAPI TitleFilter(EXCEPTION_POINTERS* /*exception*/) noexcept
{
    constexpr std::string_view kMessage = "title filter ran\n";
    DWORD written = 0;
    WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), kMessage.data(), static_cast<DWORD>(kMessage.size()), &written, nullptr);
    return EXCEPTION_EXECUTE_HANDLER;
}
} // namespace

extern "C" DWORD WINAPI CrashImageStart(LPVOID /*parameter*/) noexcept
{
    if (Contains(GetCommandLineW(), L"--filter"))
    {
        SetUnhandledExceptionFilter(&TitleFilter);
    }
    if (Contains(GetCommandLineW(), L"--wait"))
    {
        Sleep(11'000);
    }
    volatile int* volatile target = nullptr;
    *target = 1;
    return 0;
}
