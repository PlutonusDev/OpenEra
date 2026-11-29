#include "MemoryShims.h"

#include <algorithm>
#include <atomic>
#include <bit>
#include <cstdint>
#include <format>
#include <string>
#include <string_view>

#include <Windows.h>

#include "Core/Logger.h"
#include "Kernel/ShimGuard.h"
#include "Kernel/ShimModule.h"

namespace OpenEra::Kernel
{
namespace
{
using VirtualAlloc2Function = PVOID WINAPI(HANDLE, PVOID, SIZE_T, ULONG, ULONG, MEM_EXTENDED_PARAMETER*, ULONG);

constexpr uint64_t kGranularity = 0x1'0000;

struct GraphicsHooks
{
    std::atomic<decltype(GraphicsMemory::Allocate)> Allocate{nullptr};
    std::atomic<decltype(GraphicsMemory::Free)> Free{nullptr};
};

GraphicsHooks& Hooks() noexcept
{
    static GraphicsHooks hooks;
    return hooks;
}

// VirtualAlloc2 (Windows 10 1803+), looked up so older systems still load.
VirtualAlloc2Function* FindVirtualAlloc2() noexcept
{
    const HMODULE kernelBase = GetModuleHandleW(L"kernelbase.dll");
    auto* const proc = kernelBase == nullptr ? nullptr : GetProcAddress(kernelBase, "VirtualAlloc2");
    return std::bit_cast<VirtualAlloc2Function*>(std::bit_cast<uintptr_t>(proc));
}

// VirtualAlloc, through VirtualAlloc2 when the block must be aligned past the allocation granularity
// or end below `limit` and the system picks the address.
// MEM_EXTENDED_PARAMETER is a union by its API definition.
[[gsl::suppress("type.7")]] LPVOID AllocateAt(LPVOID address, SIZE_T size, DWORD allocationType, DWORD protection,
                                              uint64_t alignment, uint64_t limit) noexcept
{
    static VirtualAlloc2Function* const kVirtualAlloc2 = FindVirtualAlloc2();
    if (address != nullptr || kVirtualAlloc2 == nullptr || (alignment <= kGranularity && limit == 0))
    {
        return VirtualAlloc(address, size, allocationType, protection);
    }
    MEM_ADDRESS_REQUIREMENTS requirements{};
    requirements.Alignment = alignment > kGranularity ? alignment : 0;
    requirements.HighestEndingAddress = limit == 0 ? nullptr : std::bit_cast<PVOID>(limit - 1);
    MEM_EXTENDED_PARAMETER parameter{};
    parameter.Type = MemExtendedParameterAddressRequirements;
    parameter.Pointer = &requirements;
    return kVirtualAlloc2(GetCurrentProcess(), nullptr, size, allocationType, protection, &parameter, 1);
}

// Plain memory for sanitized flags. A large-page request falls back to normal pages, keeping the
// large-page alignment titles rely on, when the process lacks the lock-pages privilege.
LPVOID AllocatePlain(LPVOID address, SIZE_T size, const VirtualAllocFlags& flags, uint64_t limit)
{
    LPVOID result = AllocateAt(address, size, flags.AllocationType, flags.Protection, flags.Alignment, limit);
    if (result == nullptr && (flags.AllocationType & kLargePages) != 0 && GetLastError() == ERROR_PRIVILEGE_NOT_HELD)
    {
        static std::atomic<bool> warned{false};
        if (!warned.exchange(true))
        {
            Core::LogWarn("Memory: no lock-pages privilege, so large-page allocations use normal pages");
        }
        result = AllocateAt(address, size, flags.AllocationType & ~kLargePages, flags.Protection,
                            std::max<uint64_t>(flags.Alignment, GetLargePageMinimum()), limit);
    }
    return result;
}

VirtualAllocFlags Sanitize(std::string_view module, std::string_view api, DWORD allocationType, DWORD protection)
{
    const auto flags = SanitizeVirtualAllocFlags(allocationType, protection);
    if (flags.UnknownAllocationType != 0 || flags.UnknownProtection != 0)
    {
        ReportPartialShim(StubKind::Win32Import, module, api,
                          std::format("dropped allocation type {:#x}, protection {:#x}", flags.UnknownAllocationType,
                                      flags.UnknownProtection));
    }
    return flags;
}

LPVOID WINAPI VirtualAllocShim(LPVOID address, SIZE_T size, DWORD allocationType, DWORD protection) noexcept
{
    return GuardShim<LPVOID>("VirtualAlloc", nullptr, nullptr,
                             [=]
                             {
                                 const auto flags = Sanitize("kernel32", "VirtualAlloc", allocationType, protection);
                                 if (flags.GpuVisible)
                                 {
                                     ReportPartialShim(StubKind::Win32Import, "kernel32", "VirtualAlloc GPU-visible",
                                                       "graphics memory comes from XMemVirtualAlloc; plain memory");
                                 }
                                 return AllocatePlain(address, size, flags, 0);
                             });
}

BOOL WINAPI VirtualFreeShim(LPVOID address, SIZE_T size, DWORD freeType) noexcept
{
    int result = FALSE;
    if (auto* const graphics = Hooks().Free.load(); graphics != nullptr && graphics(address, size, freeType, result))
    {
        return result;
    }
    return VirtualFree(address, size, freeType);
}

LPVOID WINAPI XMemVirtualAllocShim(LPVOID address, SIZE_T size, DWORD allocationType, ULONG64 attributes,
                                   DWORD protection) noexcept
{
    return GuardShim<LPVOID>(
        "XMemVirtualAlloc", nullptr, nullptr,
        [=]
        {
            Core::LogTrace("XMemVirtualAlloc({}, {:#x}, type {:#x}, attributes {:#x}, protection {:#x})", address, size,
                           allocationType, attributes, protection);
            auto flags = Sanitize("xmem", "XMemVirtualAlloc", allocationType, protection);
            const uint64_t limit = AddressLimit(attributes);
            if ((attributes & kXMemGraphics) != 0 || flags.GpuVisible)
            {
                // Graphics memory is made GPU-visible as a whole, so only a block reserved and committed at once is.
                const bool whole = (flags.AllocationType & (kMemCommit | kMemReserve)) == (kMemCommit | kMemReserve);
                if (auto* const graphics = Hooks().Allocate.load(); graphics != nullptr && whole)
                {
                    return graphics(address, size, flags.Alignment, limit, flags.WriteCombined);
                }
                ReportPartialShim(StubKind::Win32Import, "xmem", "XMemVirtualAlloc GPU-visible",
                                  whole ? "no graphics memory yet; plain memory"
                                        : "reserved and committed separately; plain memory the GPU can't see");
                flags.Protection &= ~kWriteCombine;
            }
            return AllocatePlain(address, size, flags, limit);
        });
}
} // namespace

void SetGraphicsMemory(GraphicsMemory memory) noexcept
{
    Hooks().Allocate.store(memory.Allocate);
    Hooks().Free.store(memory.Free);
}

bool AddMemoryExports(ShimModule& kernel32)
{
    return kernel32.Export("VirtualAlloc", ToShimProc(&VirtualAllocShim)) &&
           kernel32.Export("VirtualFree", ToShimProc(&VirtualFreeShim));
}

bool AddXMemExports(ShimModule& xmem)
{
    return xmem.Export("XMemVirtualAlloc", ToShimProc(&XMemVirtualAllocShim));
}
} // namespace OpenEra::Kernel
