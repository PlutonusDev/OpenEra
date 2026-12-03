#include "ShaderCompiler.h"

#include <array>
#include <cstring>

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
} // namespace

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
    std::array<LPCWSTR, 8> arguments{L"-E", L"main", L"-T", target.c_str(), L"-HV", L"2021", L"-O0", L"-Qstrip_debug"};
    const DxcBuffer buffer{.Ptr = source.data(), .Size = source.size(), .Encoding = DXC_CP_UTF8};
    ComPtr<IDxcResult> result;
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
