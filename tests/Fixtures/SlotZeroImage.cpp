// An executable that reaches its static TLS through slot 0 of the TLS array directly, as console executables
// do: the OS loader always gives the executable that slot. Its TLS is larger than OpenEra's own was.
#include <cstring>

#include <Windows.h>
#include <intrin.h>

extern "C" unsigned long _tls_index; // NOLINT(readability-identifier-naming): the C runtime's.

namespace
{
__declspec(thread) unsigned char t_data[0x3000] = {7}; // NOLINT: fixture.
__declspec(thread) int t_marker = 0x5107;              // NOLINT: fixture.

// 0 if slot 0 is this image's TLS with its template, written through without harm; a failure code otherwise.
DWORD CheckSlotZero()
{
    auto* const* const array = reinterpret_cast<void* const*>(__readgsqword(0x58)); // NOLINT: fixture.
    if (_tls_index != 0 || array[0] != array[_tls_index])
    {
        return 1;
    }
    if (t_marker != 0x5107 || t_data[0] != 7 || t_data[sizeof(t_data) - 1] != 0)
    {
        return 2;
    }
    std::memset(t_data, 0x5A, sizeof(t_data)); // NOLINT(cppcoreguidelines-pro-bounds-array-to-pointer-decay): fixture.
    t_marker = 0;
    return HeapValidate(GetProcessHeap(), 0, nullptr) != FALSE ? 0 : 3;
}

DWORD WINAPI OtherThread(LPVOID /*unused*/)
{
    return CheckSlotZero();
}
} // namespace

int main()
{
    if (const DWORD result = CheckSlotZero(); result != 0)
    {
        return static_cast<int>(result);
    }
    HANDLE thread = CreateThread(nullptr, 0, &OtherThread, nullptr, 0, nullptr);
    if (thread == nullptr)
    {
        return 4;
    }
    WaitForSingleObject(thread, INFINITE);
    DWORD other = 5;
    GetExitCodeThread(thread, &other);
    CloseHandle(thread);
    return other == 0 ? 42 : static_cast<int>(10 + other);
}
