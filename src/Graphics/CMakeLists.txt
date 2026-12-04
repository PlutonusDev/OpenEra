add_library(OpenEraGraphics STATIC
    AdapterSelection.h
    AdapterSelection.cpp
    Bitcode.h
    Bitcode.cpp
    DeviceDiagnostics.h
    DeviceDiagnostics.cpp
    DxgiFactory.h
    DxgiFactory.cpp
    DxilContainer.h
    DxilContainer.cpp
    GraphicsShims.h
    GraphicsShims.cpp
    NativeProgram.h
    NativeProgram.cpp
    Rdna2.h
    Rdna2.cpp
    Rdna2Opcodes.inc
    Rdna2Translator.h
    Rdna2Translator.cpp
    ShaderCompiler.h
    ShaderCompiler.cpp
    ShaderMemory.h
    ShaderMemory.cpp
    ConsoleDevice.h
    ConsoleDevice.cpp
    ConsoleFormats.h
    ConsoleFormats.cpp
    ShaderCache.h
    ShaderCache.cpp
    ShaderTranslator.h
    ShaderTranslator.cpp
    TextureComputer.h
    TextureComputer.cpp
    TextureLayout.h
    TextureLayout.cpp
    GpuAddressMap.h
    GpuAddressMap.cpp
    UserData.h
    UserData.cpp
    UnifiedMemory.h
    UnifiedMemory.cpp)
add_library(OpenEra::Graphics ALIAS OpenEraGraphics)

target_link_libraries(OpenEraGraphics
    PUBLIC
        OpenEra::Core
        OpenEra::Kernel
    PRIVATE
        OpenEra::CompileOptions
        OpenEra::CoreCheck
        bcrypt
        dxgi
        d3d12)

# The DirectX Shader Compiler translated console shaders are compiled with: dxcompiler.dll, and dxil.dll to
# sign its output. Both are redistributable files of the Windows SDK, copied beside the targets that need them.
find_file(OPENERA_DXCOMPILER dxcompiler.dll
    PATHS "$ENV{WindowsSdkDir}/Redist/D3D/x64" "C:/Program Files (x86)/Windows Kits/10/Redist/D3D/x64"
    NO_DEFAULT_PATH)
find_file(OPENERA_DXIL dxil.dll
    PATHS "$ENV{WindowsSdkDir}/Redist/D3D/x64" "C:/Program Files (x86)/Windows Kits/10/Redist/D3D/x64"
    NO_DEFAULT_PATH)
if(NOT OPENERA_DXCOMPILER OR NOT OPENERA_DXIL)
    message(WARNING "The Windows SDK's dxcompiler.dll and dxil.dll weren't found: console shaders won't be translated.")
endif()

function(openera_copy_shader_compiler target)
    foreach(file IN ITEMS ${OPENERA_DXCOMPILER} ${OPENERA_DXIL})
        add_custom_command(TARGET ${target} POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_if_different "${file}" $<TARGET_FILE_DIR:${target}>)
    endforeach()
endfunction()
