cmake_minimum_required(VERSION 3.22.1)

project("petit_preview_host_tests" LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

enable_testing()

set(NATIVE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/..")

function(configure_preview_test target_name)
    target_include_directories(${target_name} PRIVATE "${NATIVE_DIR}")
    if (MSVC)
        target_compile_options(${target_name} PRIVATE /W4 /WX)
    else ()
        target_compile_options(${target_name} PRIVATE -Wall -Wextra -Wpedantic)
        if (MINGW)
            target_link_options(${target_name} PRIVATE -static-libgcc -static-libstdc++ -static -lpthread)
        endif ()
    endif ()
    add_test(NAME ${target_name} COMMAND ${target_name})
endfunction()

add_executable(test_preview_p0_telemetry_and_buffer
    "${CMAKE_CURRENT_SOURCE_DIR}/test_preview_p0_telemetry_and_buffer.cpp"
    "${NATIVE_DIR}/preview_telemetry.cpp"
)
configure_preview_test(test_preview_p0_telemetry_and_buffer)

if (EXISTS "${NATIVE_DIR}/preview_pacer.cpp" AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/test_preview_pacer.cpp")
    add_executable(test_preview_pacer
        "${CMAKE_CURRENT_SOURCE_DIR}/test_preview_pacer.cpp"
        "${NATIVE_DIR}/preview_pacer.cpp"
    )
    configure_preview_test(test_preview_pacer)
endif ()

if (EXISTS "${NATIVE_DIR}/preview_pacer.cpp" AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/test_preview_p1_wiring.cpp")
    add_executable(test_preview_p1_wiring
        "${CMAKE_CURRENT_SOURCE_DIR}/test_preview_p1_wiring.cpp"
        "${NATIVE_DIR}/preview_pacer.cpp"
        "${NATIVE_DIR}/preview_telemetry.cpp"
    )
    configure_preview_test(test_preview_p1_wiring)
endif ()

if (EXISTS "${NATIVE_DIR}/preview_history_pool.h" AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/test_preview_p2_history_pool.cpp")
    add_executable(test_preview_p2_history_pool
        "${CMAKE_CURRENT_SOURCE_DIR}/test_preview_p2_history_pool.cpp"
    )
    configure_preview_test(test_preview_p2_history_pool)
endif ()

if (EXISTS "${NATIVE_DIR}/preview_interpolator.cpp" AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/test_preview_p3_interpolator.cpp")
    add_executable(test_preview_p3_interpolator
        "${CMAKE_CURRENT_SOURCE_DIR}/test_preview_p3_interpolator.cpp"
        "${NATIVE_DIR}/preview_interpolator.cpp"
    )
    configure_preview_test(test_preview_p3_interpolator)
endif ()

if (EXISTS "${NATIVE_DIR}/bridge_frame_buffer.cpp" AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/test_deferred_frame_buffer.cpp")
    add_executable(test_deferred_frame_buffer
        "${CMAKE_CURRENT_SOURCE_DIR}/test_deferred_frame_buffer.cpp"
        "${NATIVE_DIR}/bridge_frame_buffer.cpp"
    )
    target_include_directories(test_deferred_frame_buffer BEFORE PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/stubs")
    configure_preview_test(test_deferred_frame_buffer)
endif ()
