cmake_minimum_required(VERSION 3.26)
project(uvcViewer LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "" FORCE)
endif()

if(NOT WIN32)
    message(FATAL_ERROR "uvcViewer is Windows-only (uses Media Foundation + D3D11).")
endif()

add_compile_definitions(
    UNICODE _UNICODE
    NOMINMAX
    WIN32_LEAN_AND_MEAN
    _CRT_SECURE_NO_WARNINGS
    WINVER=0x0A00
    _WIN32_WINNT=0x0A00
)

if(MSVC)
    add_compile_options(/W4 /permissive- /Zc:preprocessor /Zc:__cplusplus /EHsc /MP /utf-8)
    add_compile_options("$<$<CONFIG:Release>:/O2>" "$<$<CONFIG:Release>:/Oi>")
    add_compile_options("$<$<CONFIG:Debug>:/Od>"  "$<$<CONFIG:Debug>:/Zi>")
    add_link_options("$<$<CONFIG:Release>:/OPT:REF>" "$<$<CONFIG:Release>:/OPT:ICF>")
endif()

include(FetchContent)
set(FETCHCONTENT_QUIET OFF)

FetchContent_Declare(
    imgui
    GIT_REPOSITORY https://github.com/ocornut/imgui.git
    GIT_TAG        v1.91.5
    GIT_SHALLOW    TRUE
)
FetchContent_MakeAvailable(imgui)

add_library(imgui STATIC
    ${imgui_SOURCE_DIR}/imgui.cpp
    ${imgui_SOURCE_DIR}/imgui_draw.cpp
    ${imgui_SOURCE_DIR}/imgui_tables.cpp
    ${imgui_SOURCE_DIR}/imgui_widgets.cpp
    ${imgui_SOURCE_DIR}/imgui_demo.cpp
    ${imgui_SOURCE_DIR}/backends/imgui_impl_win32.cpp
    ${imgui_SOURCE_DIR}/backends/imgui_impl_dx11.cpp
)
target_include_directories(imgui PUBLIC
    ${imgui_SOURCE_DIR}
    ${imgui_SOURCE_DIR}/backends
)
target_compile_definitions(imgui PUBLIC IMGUI_DISABLE_OBSOLETE_FUNCTIONS)

add_executable(uvcViewer WIN32
    src/main.cpp
    src/app/App.cpp
    src/capture/DeviceEnumerator.cpp
    src/capture/FormatEnumerator.cpp
    src/capture/HwMjpgDecoder.cpp
    src/capture/WmfCapture.cpp
    src/render/D3D11Context.cpp
    src/render/Renderer.cpp
    src/ui/ImGuiBackend.cpp
    src/ui/ControlsPanel.cpp
    src/util/Log.cpp
)

target_include_directories(uvcViewer PRIVATE src)
target_link_libraries(uvcViewer PRIVATE
    imgui
    d3d11.lib dxgi.lib d3dcompiler.lib
    mf.lib mfplat.lib mfreadwrite.lib mfuuid.lib
    avrt.lib
    ole32.lib oleaut32.lib
    runtimeobject.lib
    dwmapi.lib
)

set_target_properties(uvcViewer PROPERTIES
    VS_DPI_AWARE "PerMonitor"
    WIN32_EXECUTABLE TRUE
)
