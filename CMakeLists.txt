cmake_minimum_required(VERSION 3.24)
project(AsyncWarp VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT WIN32)
    message(FATAL_ERROR "AsyncWarp targets Windows 10 (2004+) / Windows 11 only.")
endif()

include(FetchContent)

# Fetch Dear ImGui v1.91.8
FetchContent_Declare(
    imgui
    GIT_REPOSITORY https://github.com/ocornut/imgui.git
    GIT_TAG        v1.91.8
    GIT_SHALLOW    TRUE
)
FetchContent_MakeAvailable(imgui)

add_library(imgui STATIC
    ${imgui_SOURCE_DIR}/imgui.cpp
    ${imgui_SOURCE_DIR}/imgui_draw.cpp
    ${imgui_SOURCE_DIR}/imgui_tables.cpp
    ${imgui_SOURCE_DIR}/imgui_widgets.cpp
    ${imgui_SOURCE_DIR}/backends/imgui_impl_win32.cpp
    ${imgui_SOURCE_DIR}/backends/imgui_impl_dx11.cpp
)
target_include_directories(imgui PUBLIC
    ${imgui_SOURCE_DIR}
    ${imgui_SOURCE_DIR}/backends
)
target_compile_definitions(imgui PUBLIC
    UNICODE
    _UNICODE
    NOMINMAX
    WIN32_LEAN_AND_MEAN
)

# Common Windows / MSVC definitions
function(asyncwarp_apply_common_options target_name)
    target_compile_definitions(${target_name} PRIVATE
        UNICODE
        _UNICODE
        NOMINMAX
        WIN32_LEAN_AND_MEAN
        _WIN32_WINNT=0x0A00
        WINVER=0x0A00
        ASYNCWARP_SOURCE_SHADERS_DIR=L"${CMAKE_SOURCE_DIR}/shaders"
    )
    if(MSVC)
        target_compile_options(${target_name} PRIVATE
            /W4
            /permissive-
            /Zc:__cplusplus
            /MP
            /utf-8
            /EHsc
            /bigobj
            /wd4100 # unreferenced formal parameter in callbacks
        )
    endif()
endfunction()

# Main AsyncWarp application
add_executable(AsyncWarp WIN32
    src/main.cpp
    src/core/Logger.cpp
    src/core/Config.cpp
    src/core/Hotkeys.cpp
    src/core/WindowEnumerator.cpp
    src/input/RawInputManager.cpp
    src/input/MenuDetector.cpp
    src/capture/WgcCapture.cpp
    src/overlay/OverlayWindow.cpp
    src/overlay/OverscanManager.cpp
    src/pipeline/Dx11Device.cpp
    src/pipeline/ShaderManager.cpp
    src/pipeline/GpuProfiler.cpp
    src/pipeline/SensitivityCalibrator.cpp
    src/pipeline/LatencyCalibrator.cpp
    src/pipeline/ReprojectionPipeline.cpp
    src/pipeline/ReprojectionEngine.cpp
    src/ui/ControlPanel.cpp
    src/bench/LiveBenchmark.cpp
)

target_include_directories(AsyncWarp PRIVATE
    ${CMAKE_SOURCE_DIR}/src
)

target_link_libraries(AsyncWarp PRIVATE
    imgui
    d3d11
    dxgi
    d3dcompiler
    dwmapi
    avrt
    windowsapp
    user32
    gdi32
    shell32
    ole32
    winmm
    windowscodecs
)

asyncwarp_apply_common_options(AsyncWarp)

# Copy shaders alongside the built executable
add_custom_command(TARGET AsyncWarp POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E make_directory "$<TARGET_FILE_DIR:AsyncWarp>/shaders"
    COMMAND ${CMAKE_COMMAND} -E copy_directory
        "${CMAKE_SOURCE_DIR}/shaders"
        "$<TARGET_FILE_DIR:AsyncWarp>/shaders"
    COMMENT "Copying HLSL shaders to output directory"
)

# Built-in 30 FPS Synthetic Test Scene
add_executable(AsyncWarpTestScene WIN32
    src/test_app/TestSceneMain.cpp
)

target_include_directories(AsyncWarpTestScene PRIVATE
    ${CMAKE_SOURCE_DIR}/src
)

target_link_libraries(AsyncWarpTestScene PRIVATE
    imgui
    d3d11
    dxgi
    d3dcompiler
    dwmapi
    winmm
    user32
    gdi32
)

asyncwarp_apply_common_options(AsyncWarpTestScene)
