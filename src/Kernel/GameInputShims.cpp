#include "GameInputShims.h"

#include <bit>
#include <cstdint>
#include <format>
#include <utility>

#include <Windows.h>

#include "Kernel/ShimGuard.h"
#include "Kernel/ShimModule.h"
#include "Kernel/StubRegistry.h"

namespace OpenEra::Kernel
{
namespace
{
constexpr uint16_t kGameInputCreateOrdinal = 1;

using GameInputCreateFunction = HRESULT WINAPI(void**);

// The host's GameInputCreate, from System32's GameInput.dll; null if GameInput isn't installed.
GameInputCreateFunction* HostGameInputCreate() noexcept
{
    static GameInputCreateFunction* const kCreate = []() noexcept
    {
        const HMODULE module = LoadLibraryExW(L"GameInput.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        auto* const proc = module == nullptr ? nullptr : GetProcAddress(module, "GameInputCreate");
        return std::bit_cast<GameInputCreateFunction*>(std::bit_cast<uintptr_t>(proc));
    }();
    return kCreate;
}

// Formatting the note may throw; it's caught.
[[gsl::suppress("f.6")]] HRESULT WINAPI GameInputCreateShim(void** gameInput) noexcept
{
    if (gameInput == nullptr)
    {
        return E_POINTER;
    }
    *gameInput = nullptr;
    auto* const create = HostGameInputCreate();
    if (create == nullptr)
    {
        ReportPartialShim(StubKind::GameCoreApi, "GameInput.dll", "GameInputCreate", "GameInput isn't installed");
        return E_NOTIMPL;
    }
    const HRESULT result = create(gameInput);
    if (FAILED(result))
    {
        try
        {
            ReportPartialShim(StubKind::GameCoreApi, "GameInput.dll", "GameInputCreate",
                              std::format("{:#x} from the host's GameInput", std::bit_cast<uint32_t>(result)));
        }
        catch (...) // NOLINT(bugprone-empty-catch): recording is best effort.
        {
        }
    }
    return result;
}
} // namespace

bool RegisterGameInputShims(ShimRegistry& shims)
{
    ShimModule module("GameInput.dll", StubKind::GameCoreApi);
    return module.Export("GameInputCreate", ToShimProc(&GameInputCreateShim), kGameInputCreateOrdinal) &&
           shims.Register(std::move(module));
}
} // namespace OpenEra::Kernel
