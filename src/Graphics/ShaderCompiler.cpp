#include "ShaderCompiler.h"

#include <algorithm>
#include <array>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <mutex>

#include <Windows.h>
#include <oleauto.h>
#include <unknwn.h>
// After the COM headers WIN32_LEAN_AND_MEAN leaves out.
#include <dxcapi.h>
#include <wrl/client.h>

namespace OpenEra::Graphics
{
namespace
{
using Microsoft::WRL::ComPtr;

// dxcompiler.dll's one export: from beside the executable, or from the Windows SDK.
[[gsl::suppress("type.1")]] DxcCreateInstanceProc LoadCreateInstance() noexcept
{
    HMODULE module = LoadLibraryExW(L"dxcompiler.dll", nullptr,
                                    LOAD_LIBRARY_SEARCH_APPLICATION_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
    if (module == nullptr)
    {
        module = LoadLibraryW(L"dxcompiler.dll");
    }
    if (module == nullptr)
    {
        return nullptr;
    }
    return reinterpret_cast<DxcCreateInstanceProc>( // NOLINT(*-reinterpret-cast)
        GetProcAddress(module, "DxcCreateInstance"));
}

// Loaded once.
DxcCreateInstanceProc CreateInstance() noexcept
{
    static const auto kCreate = LoadCreateInstance();
    return kCreate;
}

std::wstring Widen(std::string_view text)
{
    return {text.begin(), text.end()};
}

// Memory the compiles running at once may take: what was free when the first started, less some for the rest of
// the system. Each holds an estimate from its source's size while it runs, so many small shaders compile on every
// processor while the largest wait for room.
class CompileBudget
{
public:
    static CompileBudget& Instance() noexcept
    {
        static CompileBudget budget;
        return budget;
    }

    // At most the whole budget, so one larger than it still runs, alone.
    uint64_t Take(size_t sourceBytes)
    {
        constexpr uint64_t kBase = uint64_t{32} << 20;
        constexpr uint64_t kPerSourceByte = 120; // Observed: about 100 for the largest translations.
        const uint64_t wanted = std::min(m_total, kBase + (uint64_t{sourceBytes} * kPerSourceByte));
        std::unique_lock lock(m_mutex);
        ++m_waiting;
        m_changed.wait(lock, [&] { return m_free >= wanted; });
        --m_waiting;
        m_free -= wanted;
        return wanted;
    }

    [[gsl::suppress("f.6")]] bool Waiting() noexcept
    {
        const std::scoped_lock lock(m_mutex);
        return m_waiting != 0;
    }

    [[gsl::suppress("f.6")]] void Give(uint64_t bytes) noexcept
    {
        {
            const std::scoped_lock lock(m_mutex);
            m_free += bytes;
        }
        m_changed.notify_all();
    }

private:
    CompileBudget() noexcept
        : m_total(Total())
        , m_free(m_total)
    {
    }

    [[gsl::suppress("type.1")]] static uint64_t Total() noexcept
    {
        constexpr uint64_t kReserved = uint64_t{1} << 30;
        constexpr uint64_t kSmallest = uint64_t{512} << 20;
        MEMORYSTATUSEX memory{};
        memory.dwLength = sizeof(memory);
        const uint64_t available = GlobalMemoryStatusEx(&memory) != FALSE ? memory.ullAvailPhys : 0;
        return std::max(kSmallest, available > kReserved ? available - kReserved : 0);
    }

    std::mutex m_mutex;
    std::condition_variable m_changed;
    uint64_t m_total = 0;
    uint64_t m_free = 0;
    unsigned m_waiting = 0;
};

// Holds its share of the budget for one compile.
class BudgetShare
{
public:
    explicit BudgetShare(size_t sourceBytes)
        : m_bytes(CompileBudget::Instance().Take(sourceBytes))
    {
    }
    ~BudgetShare() { CompileBudget::Instance().Give(m_bytes); }
    BudgetShare(const BudgetShare&) = delete;
    BudgetShare& operator=(const BudgetShare&) = delete;
    BudgetShare(BudgetShare&&) = delete;
    BudgetShare& operator=(BudgetShare&&) = delete;

private:
    uint64_t m_bytes;
};
} // namespace

bool CompilesWaitingForMemory() noexcept
{
    return CompileBudget::Instance().Waiting();
}

bool ShaderCompilerAvailable() noexcept
{
    return CreateInstance() != nullptr;
}

CompiledShader CompileHlsl(std::string_view source, std::string_view profile)
{
    const auto create = CreateInstance();
    if (create == nullptr)
    {
        return {.Dxil = {}, .Errors = "the DirectX Shader Compiler (dxcompiler.dll) isn't installed beside OpenEra"};
    }
    ComPtr<IDxcCompiler3> compiler;
    if (FAILED(create(CLSID_DxcCompiler, IID_PPV_ARGS(&compiler))))
    {
        return {.Dxil = {}, .Errors = "the DirectX Shader Compiler couldn't be started"};
    }
    const std::wstring target = Widen(profile);
    // -O0: large translated shaders compile several times faster, and the driver optimizes the DXIL anyway.
    // HLSL 2018: its ?: and logical operators evaluate both sides, so they compile to selects. 2021's short-circuit
    // makes each a branch, and a translation has thousands, which take most of the compile time.
    // No warnings: their analyses of a large translation's one function take longer than the rest of the compile.
    std::array<LPCWSTR, 9> arguments{L"-E",  L"main",          L"-T",          target.c_str(), L"-HV", L"2018",
                                     L"-O0", L"-Qstrip_debug", L"-no-warnings"};
    const DxcBuffer buffer{.Ptr = source.data(), .Size = source.size(), .Encoding = DXC_CP_UTF8};
    ComPtr<IDxcResult> result;
    const BudgetShare share(source.size());
    if (FAILED(compiler->Compile(&buffer, arguments.data(), static_cast<UINT32>(arguments.size()), nullptr,
                                 IID_PPV_ARGS(&result))))
    {
        return {.Dxil = {}, .Errors = "the DirectX Shader Compiler failed"};
    }
    CompiledShader compiled;
    ComPtr<IDxcBlobUtf8> errors;
    if (SUCCEEDED(result->GetOutput(DXC_OUT_ERRORS, IID_PPV_ARGS(&errors), nullptr)) && errors != nullptr &&
        errors->GetStringLength() != 0)
    {
        compiled.Errors.assign(errors->GetStringPointer(), errors->GetStringLength());
    }
    HRESULT status = E_FAIL;
    ComPtr<IDxcBlob> object;
    if (SUCCEEDED(result->GetStatus(&status)) && SUCCEEDED(status) &&
        SUCCEEDED(result->GetOutput(DXC_OUT_OBJECT, IID_PPV_ARGS(&object), nullptr)) && object != nullptr)
    {
        compiled.Dxil.resize(object->GetBufferSize());
        std::memcpy(compiled.Dxil.data(), object->GetBufferPointer(), compiled.Dxil.size());
    }
    return compiled;
}
} // namespace OpenEra::Graphics
