add_library(OpenEraGraphics STATIC
    AdapterSelection.h
    AdapterSelection.cpp
    DxgiFactory.h
    DxgiFactory.cpp
    Gfx10Rgba8Layout.h
    Gfx10Rgba8Layout.cpp
    GraphicsShims.h
    GraphicsShims.cpp
    ConsoleDevice.h
    ConsoleDevice.cpp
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
        dxgi
        d3d12)
