cmake_minimum_required(VERSION 3.22.1)

project("bridge")

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

add_compile_options(-Os -flto -ffunction-sections -fdata-sections -fvisibility=hidden -fvisibility-inlines-hidden)
add_link_options(-flto -Wl,--exclude-libs,ALL -Wl,--gc-sections -Wl,--strip-all)

add_library(bridge SHARED
        bridge.cpp
        bridge.h
        bridge_internal.h
        preview_contract.h
        preview_history_pool.h
        preview_interpolator.h
        preview_interpolator.cpp
        preview_telemetry.h
        preview_telemetry.cpp
        preview_pacer.h
        preview_pacer.cpp
        bridge_frame_buffer.h
        bridge_frame_buffer.cpp
        bridge_preview.h
        bridge_preview_internal.h
        bridge_preview.cpp
        bridge_preview_egl.cpp
        bridge_preview_render.cpp
        bridge_preview_loop.cpp
        bridge_preview_vsync.h
        bridge_preview_vsync.cpp
        bridge_preview_memc.h
        bridge_preview_memc.cpp
        bridge_capture.h
        bridge_capture.cpp
        bridge_input.h
        bridge_input.cpp
        bridge_benchmark.cpp
        misc.cpp)
set_source_files_properties(
        bridge.cpp
        preview_interpolator.cpp
        preview_telemetry.cpp
        preview_pacer.cpp
        bridge_frame_buffer.cpp
        bridge_preview.cpp
        bridge_preview_egl.cpp
        bridge_preview_render.cpp
        bridge_preview_loop.cpp
        bridge_preview_vsync.cpp
        bridge_preview_memc.cpp
        bridge_capture.cpp
        bridge_input.cpp
        bridge_benchmark.cpp
        PROPERTIES COMPILE_OPTIONS "-O2")
option(ENABLE_FRAME_TIMING "Enable per-frame timing logs" OFF)
if (ENABLE_FRAME_TIMING)
    target_compile_definitions(bridge PRIVATE ENABLE_FRAME_TIMING)
endif ()
add_executable(launcher launcher.c)
set_target_properties(launcher PROPERTIES
        OUTPUT_NAME "liblauncher"
        SUFFIX ".so"
        LINKER_LANGUAGE C)

add_executable(agentexec agent_exec.c)
set_target_properties(agentexec PROPERTIES
        OUTPUT_NAME "libagentexec"
        SUFFIX ".so"
        LINKER_LANGUAGE C)

target_link_libraries(bridge log android jnigraphics mediandk EGL GLESv3 dl)
target_link_libraries(launcher log)

# 无障碍 + MediaProjection 自定义控制器 JNI 桥接库（仅 App 进程使用）
add_library(custom_controller SHARED custom_controller.cpp)
set_source_files_properties(custom_controller.cpp PROPERTIES COMPILE_OPTIONS "-O2")
set(MAA_SDK_INCLUDE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../../../../.maa-cache/v6.0.0-sdk/include")
if (EXISTS "${MAA_SDK_INCLUDE_DIR}/MaaFramework/Instance/MaaCustomController.h")
    target_include_directories(custom_controller PRIVATE "${MAA_SDK_INCLUDE_DIR}")
    target_compile_definitions(custom_controller PRIVATE HAS_MAA_FRAMEWORK_HEADERS=1)
endif ()
target_link_libraries(custom_controller log dl)
