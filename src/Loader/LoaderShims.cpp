// Runtime loader shims (LoadLibrary, GetModuleHandle{,Ex}, GetProcAddress,
// FreeLibrary) and the image-base lookups C++ exceptions need, resolved
// through the active ModuleManager.
#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <cstdlib>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <tuple>

#include <Windows.h>

#include "Kernel/CrtFileShims.h"
#include "Kernel/DebugOutputShims.h"
#include "Kernel/ExitShims.h"
#include "Kernel/FileShims.h"
#include "Kernel/MemoryShims.h"
#include "Kernel/ProcessShims.h"
#include "Kernel/ShimGuard.h"
#include "Kernel/ShimModule.h"
#include "Kernel/ThreadShims.h"
#include "Loader/CrashReporting.h"
#include "Loader/ModuleManager.h"

namespace OpenEra::Loader
{
namespace
{
// Low 16 bits (x64 is little-endian).
constexpr uint16_t LowWord(uintptr_t value) noexcept
{
    return std::bit_cast<std::array<uint16_t, sizeof(uintptr_t) / sizeof(uint16_t)>>(value).front();
}

std::string Narrow(LPCWSTR text)
{
    const int length = WideCharToMultiByte(CP_UTF8, 0, text, -1, nullptr, 0, nullptr, nullptr);
    if (length <= 1)
    {
        return {};
    }
    std::string result(static_cast<size_t>(length), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text, -1, result.data(), length, nullptr, nullptr);
    result.pop_back(); // Terminator.
    return result;
}

HMODULE LoadByName(std::string_view name)
{
    auto* manager = ModuleManager::Active();
    if (manager == nullptr || name.empty())
    {
        SetLastError(ERROR_INVALID_PARAMETER);
        return nullptr;
    }
    const uint64_t handle = manager->LoadForRuntime(name);
    if (handle == 0)
    {
        SetLastError(ERROR_MOD_NOT_FOUND);
    }
    return std::bit_cast<HMODULE>(handle);
}

HMODULE HandleByName(const char* name)
{
    auto* manager = ModuleManager::Active();
    if (manager == nullptr)
    {
        SetLastError(ERROR_INVALID_PARAMETER);
        return nullptr;
    }
    const uint64_t handle = name == nullptr ? manager->MainModuleHandle() : manager->HandleOf(name);
    if (handle == 0)
    {
        SetLastError(ERROR_MOD_NOT_FOUND);
    }
    return std::bit_cast<HMODULE>(handle);
}

// An export of the title's executable, for xmem's allocation hooks; 0 if there's none.
uint64_t MainModuleExport(const char* symbol) noexcept
{
    try
    {
        auto* const manager = ModuleManager::Active();
        const auto* const main = manager == nullptr ? nullptr : manager->FindByHandle(manager->MainModuleHandle());
        return main == nullptr ? 0 : manager->FindExport(main->Name, symbol).value_or(0);
    }
    catch (...)
    {
        return 0;
    }
}

HMODULE WINAPI LoadLibraryExWShim(LPCWSTR name, HANDLE /*file*/, DWORD /*flags*/) noexcept
{
    return Kernel::GuardShim<HMODULE>("LoadLibraryExW", nullptr, nullptr,
                                      [name] { return name == nullptr ? LoadByName({}) : LoadByName(Narrow(name)); });
}

HMODULE WINAPI LoadLibraryWShim(LPCWSTR name) noexcept
{
    return LoadLibraryExWShim(name, nullptr, 0);
}

HMODULE WINAPI LoadLibraryExAShim(LPCSTR name, HANDLE /*file*/, DWORD /*flags*/) noexcept
{
    return Kernel::GuardShim<HMODULE>("LoadLibraryExA", nullptr, nullptr,
                                      [name] { return LoadByName(name == nullptr ? std::string_view{} : name); });
}

HMODULE WINAPI LoadLibraryAShim(LPCSTR name) noexcept
{
    return LoadLibraryExAShim(name, nullptr, 0);
}

HMODULE WINAPI GetModuleHandleWShim(LPCWSTR name) noexcept
{
    return Kernel::GuardShim<HMODULE>("GetModuleHandleW", nullptr, nullptr,
                                      [name]
                                      {
                                          if (name == nullptr)
                                          {
                                              return HandleByName(nullptr);
                                          }
                                          const std::string narrow = Narrow(name);
                                          return HandleByName(narrow.c_str());
                                      });
}

HMODULE WINAPI GetModuleHandleAShim(LPCSTR name) noexcept
{
    return Kernel::GuardShim<HMODULE>("GetModuleHandleA", nullptr, nullptr, [name] { return HandleByName(name); });
}

// The title module's own path for NULL (the main module) or a title handle;
// anything else goes to the host.
std::optional<std::wstring> TitleImagePath(HMODULE module)
{
    const auto* manager = ModuleManager::Active();
    if (manager == nullptr)
    {
        return std::nullopt;
    }
    const auto path = manager->ImagePath(std::bit_cast<uint64_t>(module));
    return path ? std::optional(path->wstring()) : std::nullopt;
}

// GetModuleFileName's contract: the length copied, or the buffer size with
// ERROR_INSUFFICIENT_BUFFER when the path was cut short.
DWORD Finish(const Kernel::CopiedText& copied, DWORD size) noexcept
{
    if (copied.Truncated)
    {
        SetLastError(ERROR_INSUFFICIENT_BUFFER);
        return size;
    }
    SetLastError(ERROR_SUCCESS);
    return copied.Length;
}

DWORD WINAPI GetModuleFileNameWShim(HMODULE module, LPWSTR buffer, DWORD size) noexcept
{
    return Kernel::GuardShim<DWORD>("GetModuleFileNameW", 0, 0,
                                    [=]() -> DWORD
                                    {
                                        const auto path = TitleImagePath(module);
                                        if (!path || buffer == nullptr)
                                        {
                                            return GetModuleFileNameW(module, buffer, size);
                                        }
                                        return Finish(Kernel::CopyToBuffer(*path, std::span(buffer, size)), size);
                                    });
}

DWORD WINAPI GetModuleFileNameAShim(HMODULE module, LPSTR buffer, DWORD size) noexcept
{
    return Kernel::GuardShim<DWORD>(
        "GetModuleFileNameA", 0, 0,
        [=]() -> DWORD
        {
            const auto path = TitleImagePath(module);
            if (!path || buffer == nullptr)
            {
                return GetModuleFileNameA(module, buffer, size);
            }
            const int length = WideCharToMultiByte(CP_ACP, 0, path->c_str(), -1, nullptr, 0, nullptr, nullptr);
            std::string ansi(static_cast<size_t>(std::max(length, 1)), '\0');
            WideCharToMultiByte(CP_ACP, 0, path->c_str(), -1, ansi.data(), length, nullptr, nullptr);
            ansi.pop_back(); // Terminator.
            return Finish(Kernel::CopyToBuffer(ansi, std::span(buffer, size)), size);
        });
}

FARPROC WINAPI GetProcAddressShim(HMODULE module, LPCSTR name) noexcept
{
    return Kernel::GuardShim<FARPROC>("GetProcAddress", nullptr, nullptr,
                                      [module, name]() -> FARPROC
                                      {
                                          auto* manager = ModuleManager::Active();
                                          if (manager == nullptr || name == nullptr)
                                          {
                                              SetLastError(ERROR_INVALID_PARAMETER);
                                              return nullptr;
                                          }
                                          const auto handle = std::bit_cast<uint64_t>(module);
                                          const auto nameValue = std::bit_cast<uintptr_t>(name);
                                          // Values below 0x10000 are ordinals (MAKEINTRESOURCEA).
                                          const uint64_t address =
                                              nameValue <= 0xFFFF
                                                  ? manager->ProcAddress(handle, LowWord(nameValue))
                                                  : manager->ProcAddress(handle, std::string_view(name));
                                          if (address == 0)
                                          {
                                              SetLastError(ERROR_PROC_NOT_FOUND);
                                          }
                                          return std::bit_cast<FARPROC>(address);
                                      });
}

// Title modules are reference counted by the manager. Host and shim modules
// stay loaded for the life of the process.
BOOL WINAPI FreeLibraryShim(HMODULE module) noexcept
{
    return Kernel::GuardShim<BOOL>("FreeLibrary", FALSE, FALSE,
                                   [module]
                                   {
                                       if (auto* manager = ModuleManager::Active())
                                       {
                                           std::ignore = manager->Release(std::bit_cast<uint64_t>(module));
                                       }
                                       return TRUE;
                                   });
}

[[noreturn]] void WINAPI FreeLibraryAndExitThreadShim(HMODULE module, DWORD exitCode) noexcept
{
    FreeLibraryShim(module);
    ExitThread(exitCode);
}

// GetModuleHandleEx for title modules (by name, or by an address inside one);
// anything else goes to the host. `name` is the narrowed module name.
BOOL ModuleHandleEx(DWORD flags, const void* address, const std::optional<std::string>& name, HMODULE* module,
                    const auto& host)
{
    if (module == nullptr)
    {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    *module = nullptr;
    auto* manager = ModuleManager::Active();
    if (manager == nullptr)
    {
        return host();
    }
    uint64_t handle = 0;
    if ((flags & GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS) != 0)
    {
        handle = manager->ImageBaseFor(std::bit_cast<uint64_t>(address));
    }
    else
    {
        handle = name ? manager->HandleOf(*name) : manager->MainModuleHandle();
    }
    if (handle == 0 || manager->FindByHandle(handle) == nullptr)
    {
        if (handle != 0)
        {
            *module = std::bit_cast<HMODULE>(handle); // A shim or host module, never unloaded.
            return TRUE;
        }
        return host();
    }
    if ((flags & GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT) == 0 || (flags & GET_MODULE_HANDLE_EX_FLAG_PIN) != 0)
    {
        manager->AddReference(handle, (flags & GET_MODULE_HANDLE_EX_FLAG_PIN) != 0);
    }
    *module = std::bit_cast<HMODULE>(handle);
    return TRUE;
}

BOOL WINAPI GetModuleHandleExWShim(DWORD flags, LPCWSTR name, HMODULE* module) noexcept
{
    return Kernel::GuardShim<BOOL>("GetModuleHandleExW", FALSE, FALSE,
                                   [=]
                                   {
                                       const bool byAddress = (flags & GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS) != 0;
                                       const auto narrow =
                                           byAddress || name == nullptr ? std::nullopt : std::optional(Narrow(name));
                                       return ModuleHandleEx(flags, name, narrow, module, [=]() noexcept
                                                             { return GetModuleHandleExW(flags, name, module); });
                                   });
}

BOOL WINAPI GetModuleHandleExAShim(DWORD flags, LPCSTR name, HMODULE* module) noexcept
{
    return Kernel::GuardShim<BOOL>("GetModuleHandleExA", FALSE, FALSE,
                                   [=]
                                   {
                                       const bool byAddress = (flags & GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS) != 0;
                                       const auto text = byAddress || name == nullptr
                                                             ? std::nullopt
                                                             : std::optional<std::string>(name);
                                       return ModuleHandleEx(flags, name, text, module, [=]() noexcept
                                                             { return GetModuleHandleExA(flags, name, module); });
                                   });
}

// The OS only knows images its own loader mapped, so title modules are looked up first.
uint64_t ImageBaseOf(void* address)
{
    const auto* manager = ModuleManager::Active();
    if (manager != nullptr)
    {
        if (const uint64_t base = manager->ImageBaseFor(std::bit_cast<uint64_t>(address)); base != 0)
        {
            return base;
        }
    }
    PVOID base = nullptr;
    RtlPcToFileHeader(address, &base);
    return std::bit_cast<uint64_t>(base);
}

PVOID NTAPI RtlPcToFileHeaderShim(PVOID pc, PVOID* baseOfImage) noexcept
{
    return Kernel::GuardShim<PVOID>("RtlPcToFileHeader", nullptr, nullptr,
                                    [pc, baseOfImage]() -> PVOID
                                    {
                                        if (baseOfImage == nullptr)
                                        {
                                            return nullptr;
                                        }
                                        *baseOfImage = std::bit_cast<PVOID>(ImageBaseOf(pc));
                                        return *baseOfImage;
                                    });
}

// MSVC C++ exception record: code 0xE06D7363 ("msc"), then the magic number
// 0x19930520, the thrown object, its throw info, and the image base the throw
// info's RVAs are relative to. It only raises, so it's neither noexcept nor guarded.
constexpr DWORD kCxxExceptionCode = 0xE06D'7363;
constexpr ULONG_PTR kCxxMagic = 0x1993'0520;
constexpr DWORD kCxxParameterCount = 4;

[[gsl::suppress("f.6")]] [[noreturn]] void CxxThrowExceptionShim(void* object, void* throwInfo)
{
    // A rethrow (throw;) passes no throw info, so there's no image base either.
    const uint64_t imageBase = throwInfo == nullptr ? 0 : ImageBaseOf(throwInfo);
    const std::array<ULONG_PTR, kCxxParameterCount> parameters = {kCxxMagic, std::bit_cast<ULONG_PTR>(object),
                                                                  std::bit_cast<ULONG_PTR>(throwInfo), imageBase};
    RaiseException(kCxxExceptionCode, EXCEPTION_NONCONTINUABLE, kCxxParameterCount, parameters.data());
    std::abort(); // Non-continuable: never reached.
}
} // namespace

bool RegisterLoaderShims(Kernel::ShimRegistry& shims)
{
    Kernel::SetTitleExportLookup(&MainModuleExport);
    Kernel::ShimModule kernel("kernel32.dll", Kernel::StubKind::Win32Import);
    kernel.AddAlias("kernelbase.dll");
    kernel.AddAlias("api-ms-win-core-libraryloader-l1-2-0.dll");
    kernel.AddAlias("api-ms-win-core-libraryloader-l1-2-1.dll");
    for (const char* alias :
         {"api-ms-win-core-file-l1-1-0.dll", "api-ms-win-core-file-l1-2-0.dll", "api-ms-win-core-file-l1-2-1.dll",
          "api-ms-win-core-file-l1-2-2.dll", "api-ms-win-core-memory-l1-1-0.dll", "api-ms-win-core-memory-l1-1-1.dll",
          "api-ms-win-core-memory-l1-1-2.dll", "api-ms-win-core-debug-l1-1-0.dll", "api-ms-win-core-debug-l1-1-1.dll",
          "api-ms-win-core-processthreads-l1-1-0.dll", "api-ms-win-core-processthreads-l1-1-1.dll",
          "api-ms-win-core-processthreads-l1-1-2.dll", "api-ms-win-core-processthreads-l1-1-3.dll",
          "api-ms-win-core-errorhandling-l1-1-0.dll", "api-ms-win-core-errorhandling-l1-1-1.dll",
          "api-ms-win-core-errorhandling-l1-1-2.dll", "api-ms-win-core-errorhandling-l1-1-3.dll"})
    {
        kernel.AddAlias(alias);
    }
    const bool exported =
        kernel.Export("LoadLibraryExW", Kernel::ToShimProc(&LoadLibraryExWShim)) &&
        kernel.Export("LoadLibraryW", Kernel::ToShimProc(&LoadLibraryWShim)) &&
        kernel.Export("LoadLibraryExA", Kernel::ToShimProc(&LoadLibraryExAShim)) &&
        kernel.Export("LoadLibraryA", Kernel::ToShimProc(&LoadLibraryAShim)) &&
        kernel.Export("GetModuleHandleW", Kernel::ToShimProc(&GetModuleHandleWShim)) &&
        kernel.Export("GetModuleHandleA", Kernel::ToShimProc(&GetModuleHandleAShim)) &&
        kernel.Export("GetModuleFileNameW", Kernel::ToShimProc(&GetModuleFileNameWShim)) &&
        kernel.Export("GetModuleFileNameA", Kernel::ToShimProc(&GetModuleFileNameAShim)) &&
        kernel.Export("GetProcAddress", Kernel::ToShimProc(&GetProcAddressShim)) &&
        kernel.Export("FreeLibrary", Kernel::ToShimProc(&FreeLibraryShim)) &&
        kernel.Export("FreeLibraryAndExitThread", Kernel::ToShimProc(&FreeLibraryAndExitThreadShim)) &&
        kernel.Export("GetModuleHandleExW", Kernel::ToShimProc(&GetModuleHandleExWShim)) &&
        kernel.Export("GetModuleHandleExA", Kernel::ToShimProc(&GetModuleHandleExAShim)) &&
        kernel.Export("RtlPcToFileHeader", Kernel::ToShimProc(&RtlPcToFileHeaderShim)) &&
        Kernel::AddFileExports(kernel) && Kernel::AddMemoryExports(kernel) && Kernel::AddDebugOutputExports(kernel) &&
        Kernel::AddThreadExports(kernel) && Kernel::AddProcessExports(kernel) && Kernel::AddExitExports(kernel) &&
        AddCrashExports(kernel);

    Kernel::ShimModule ntdll("ntdll.dll", Kernel::StubKind::Win32Import);
    ntdll.AddAlias("api-ms-win-core-rtlsupport-l1-1-0.dll");
    ntdll.AddAlias("api-ms-win-core-rtlsupport-l1-2-0.dll");
    const bool ntdllExported = ntdll.Export("RtlPcToFileHeader", Kernel::ToShimProc(&RtlPcToFileHeaderShim));

    // The C runtime's and C++ library's file functions, through the title file layer.
    Kernel::ShimModule ucrtbase("ucrtbase.dll", Kernel::StubKind::Win32Import);
    ucrtbase.AddAlias("api-ms-win-crt-stdio-l1-1-0.dll");
    ucrtbase.AddAlias("api-ms-win-crt-filesystem-l1-1-0.dll");
    ucrtbase.AddAlias("api-ms-win-crt-runtime-l1-1-0.dll");
    Kernel::ShimModule msvcp("msvcp140.dll", Kernel::StubKind::Win32Import);
    const bool runtimeExported =
        Kernel::AddCrtFileExports(ucrtbase) && Kernel::AddCrtExitExports(ucrtbase) && Kernel::AddStlFileExports(msvcp);

    Kernel::ShimModule vcruntime("vcruntime140.dll", Kernel::StubKind::Win32Import);
    const bool vcruntimeExported = vcruntime.Export("_CxxThrowException", Kernel::ToShimProc(&CxxThrowExceptionShim));

    Kernel::ShimModule xmem("xmem.dll", Kernel::StubKind::Win32Import);
    const bool xmemExported = Kernel::AddXMemExports(xmem);

    return exported && ntdllExported && vcruntimeExported && runtimeExported && xmemExported &&
           shims.Register(std::move(kernel)) && shims.Register(std::move(ntdll)) &&
           shims.Register(std::move(vcruntime)) && shims.Register(std::move(ucrtbase)) &&
           shims.Register(std::move(msvcp)) && shims.Register(std::move(xmem));
}
} // namespace OpenEra::Loader
