add_library(OpenEraGraphics STATIC
    AdapterSelection.h
    AdapterSelection.cpp
    DeviceDiagnostics.h
    DeviceDiagnostics.cpp
    DxgiFactory.h
    DxgiFactory.cpp
    Gfx10Rgba8Layout.h
    Gfx10Rgba8Layout.cpp
    GraphicsShims.h
    GraphicsShims.cpp
    ConsoleDevice.h
    ConsoleDevice.cpp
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
