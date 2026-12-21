cmake_minimum_required(VERSION 3.22)

# 自动接入 ccache 跨 worktree 共享编译缓存（未安装或显式关闭时无感降级，零报错）。
option(PETIT_USE_CCACHE "Use ccache as compiler launcher when available" ON)
if (PETIT_USE_CCACHE)
    if (NOT CMAKE_CXX_COMPILER_LAUNCHER)
        find_program(CCACHE_PROGRAM ccache)
        if (CCACHE_PROGRAM)
            set(CMAKE_CXX_COMPILER_LAUNCHER "${CCACHE_PROGRAM}")
            if (NOT CMAKE_C_COMPILER_LAUNCHER)
                set(CMAKE_C_COMPILER_LAUNCHER "${CCACHE_PROGRAM}")
            endif()
            message(STATUS "petit_agent: using ccache (${CCACHE_PROGRAM})")
        endif()
    endif()
else()
    # 显式关闭 PETIT_USE_CCACHE 时清理既有 CMakeCache 中残留的 ccache launcher，避免不带 -Clean 重配静默沿用。
    if (CMAKE_CXX_COMPILER_LAUNCHER)
        string(TOLOWER "${CMAKE_CXX_COMPILER_LAUNCHER}" _petit_cxx_launcher_lc)
        if (_petit_cxx_launcher_lc MATCHES "ccache")
            set(CMAKE_CXX_COMPILER_LAUNCHER "" CACHE STRING "Compiler launcher for C++" FORCE)
        endif()
    endif()
    if (CMAKE_C_COMPILER_LAUNCHER)
        string(TOLOWER "${CMAKE_C_COMPILER_LAUNCHER}" _petit_c_launcher_lc)
        if (_petit_c_launcher_lc MATCHES "ccache")
            set(CMAKE_C_COMPILER_LAUNCHER "" CACHE STRING "Compiler launcher for C" FORCE)
        endif()
    endif()
    if (ANDROID_CCACHE)
        string(TOLOWER "${ANDROID_CCACHE}" _petit_android_ccache_lc)
        if (_petit_android_ccache_lc MATCHES "ccache")
            set(ANDROID_CCACHE "" CACHE STRING "" FORCE)
        endif()
    endif()
endif()

project(petit_agent VERSION 0.3.4 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if (NOT MSVC)
    # 规范化源码绝对路径，避免不同 Git worktree 路径污染 __FILE__/调试信息导致 ccache 跨目录失配。
    add_compile_options("-ffile-prefix-map=${CMAKE_SOURCE_DIR}=.")
endif()

# Android Release 专属包体优化（-Os + ThinLTO + 隐藏内部符号可见性），严禁作用于宿主机 MinGW 单测构建。
# 使用 -Os 替代默认 -O2/-O3 防止跨 TU 过度内联与循环展开反向撑大 .text。
function(petit_apply_android_release_lto target_name)
    if (ANDROID AND CMAKE_BUILD_TYPE STREQUAL "Release")
        target_compile_options("${target_name}" PRIVATE
            -Os
            -flto=thin
            -fvisibility=hidden
            -fvisibility-inlines-hidden
        )
    endif()
endfunction()

option(PETIT_BUILD_AGENT_BIN "Build libpetit_agent.so executable linked against MaaAgentServer" ON)
option(PETIT_BUILD_TESTS "Build offline host unit tests" ON)
option(PETIT_DEBUG_PACKAGE "Compile debug-only diagnostic fishing/patrol telemetry (enabled only for debug APK packaging)" OFF)
set(MAA_SDK_INCLUDE_DIR "" CACHE PATH "Path to MaaFramework SDK include directory")
set(MAA_SDK_LIB_DIR "" CACHE PATH "Path to directory containing libMaaAgentServer.so")

# 轻量 JSON 公共基础库：由 petit_core 与隔离蓝图库 petit_blueprint_b0 共同链接，避免重复编译与 ODR 冲突。
add_library(petit_json_lite STATIC
    src/json_lite.cpp
)
target_include_directories(petit_json_lite PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)
target_compile_definitions(petit_json_lite PUBLIC PETIT_ABI_LAYOUT_REV=2026122005)
if (MSVC)
    target_compile_options(petit_json_lite PRIVATE /W4 /utf-8)
else()
    target_compile_options(petit_json_lite PRIVATE -Wall -Wextra -Wpedantic)
    if (CMAKE_BUILD_TYPE STREQUAL "Release")
        target_compile_options(petit_json_lite PRIVATE -O2 -ffunction-sections -fdata-sections)
    endif()
endif()
petit_apply_android_release_lto(petit_json_lite)

# 星球蓝图隔离静态库（坐标、只读 BPP 快照与 PetitPlanetBlueprintBuild 动作），Android 与宿主机共享零侵入生产导航路径。
add_library(petit_blueprint_b0 STATIC
    src/blueprint/world_grid_transform.cpp
    src/blueprint/blueprint_snapshot.cpp
    src/blueprint/task_blueprint_build.cpp
)
target_include_directories(petit_blueprint_b0 PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)
target_link_libraries(petit_blueprint_b0 PUBLIC petit_json_lite)
target_compile_definitions(petit_blueprint_b0 PUBLIC PETIT_ABI_LAYOUT_REV=2026122005)
if (MSVC)
    target_compile_options(petit_blueprint_b0 PRIVATE /W4 /utf-8)
else()
    target_compile_options(petit_blueprint_b0 PRIVATE -Wall -Wextra -Wpedantic)
    if (CMAKE_BUILD_TYPE STREQUAL "Release")
        target_compile_options(petit_blueprint_b0 PRIVATE -O2 -ffunction-sections -fdata-sections)
    endif()
endif()
petit_apply_android_release_lto(petit_blueprint_b0)

add_library(petit_core STATIC
    src/zh_text.cpp
    src/axe_probe.cpp
    src/eat_diagnostics.cpp
    src/frame_stamp.cpp
    src/line_route.cpp
    src/water_mask_common.cpp
    src/pond_water_edge.cpp
    src/pond_inner_bank.cpp
    src/pond_cast_gate.cpp
    src/pond_cast_audit.cpp
    src/pond_recheck_guard.cpp
    src/pond_stall_watchdog.cpp
    src/pond_patrol_guard.cpp
    src/cast_adaptive_v2.cpp
    src/paving.cpp
    src/task_pond.cpp
    src/image.cpp
    src/image_ops.cpp
    src/image_match.cpp
    src/png_loader.cpp
    src/coord_mapper.cpp
    src/resource_resolver.cpp
    src/touch_guard.cpp
    src/virtual_joystick.cpp
    src/pitch_control.cpp
    src/illuminant.cpp
    src/bite_detector.cpp
    src/fishing_audio.cpp
    src/reel_background.cpp
    src/redline_detector.cpp
    src/radiant_screenshot.cpp
    src/food_vision.cpp
    src/dialogue_detector.cpp
    src/fish_onnx.cpp
    src/ort_fish_engine.cpp
    src/ort_session.cpp
    src/fish_det_lut.cpp
    src/coastal_ai.cpp
    src/chop_tile_ai.cpp
    src/chop_tile_ai_logic.cpp
    src/chop_viewgen_ai.cpp
    src/beach_vision.cpp
    src/water_vision.cpp
    src/water_river_vision.cpp
    src/water_fish_vision.cpp
    src/fish_tracker.cpp
    src/coastal_contour.cpp
    src/coastal/tongs_catch_detector.cpp
    src/coastal/coastal_contour_tracker.cpp
    src/coastal/coastal_obstacle_avoidance.cpp
    src/coastal/large_dock_escape.cpp
    src/coastal/smooth_turn_servo.cpp
    src/coastal/mobile_cast_controller.cpp
    src/coastal/coastal_micro_runner.cpp
    src/bobber_vision.cpp
    src/exploration_vision.cpp
    src/crafting_vision.cpp
    src/shop_vision.cpp
    src/claim_vision.cpp
    src/footprints_scheduler.cpp
    src/fishing_funnel.cpp
    src/movement_steps_common.cpp
    src/task_custom_sequence_config.cpp
    src/task_custom_sequence.cpp
    src/rhythm_vision.cpp
    src/rhythm_audio_dsp.cpp
    src/rhythm_chart_tracker.cpp
    src/rhythm_audio_runtime.cpp
    src/flower_vision.cpp
    src/task_flower_placement.cpp
    src/probe_runner.cpp
    src/probe_vision_ops.cpp
    src/route_metrics.cpp
    src/model_metrics.cpp
    src/harvest_catalog.cpp
    src/harvest_toast_ocr.cpp
    src/account_uid_reader.cpp
    src/task_album_sync.cpp
    src/tasks.cpp
    src/cast_calibration.cpp
    src/task_fishing.cpp
    src/task_fishing_aim.cpp
    src/fixed_fishing_helper.cpp
    src/task_start_game.cpp
    src/task_routine.cpp
    src/task_routine_extra.cpp
    src/task_routine_ext.cpp
    src/task_open_meteors.cpp
    src/task_star_visit.cpp
    src/intl_lexicon.cpp
    src/task_patrol.cpp
    src/task_patrol_pickup.cpp
    src/task_assist.cpp
    src/rhythm_sign.cpp
    src/task_rhythm_challenge.cpp
    src/explore_auto_sprint.cpp
    src/task_cook.cpp
    src/cooking_plan_runner.cpp
    src/task_craft.cpp
    src/task_shop.cpp
    src/glen_sell.cpp
    src/portable_appliance.cpp
    src/stamina_resupply.cpp
    src/task_recovery.cpp
    src/recovery_friend_paging.cpp
    src/recovery_in_place.cpp
    src/visit_failure_reasons.cpp
    src/recovery_star_code.cpp
    src/network_recovery.cpp
    src/reward_popup_guard.cpp
    src/runtime_shot.cpp
    src/nav/homography_stitch.cpp
    src/nav/spherical_stitch.cpp
    src/nav/spherical_graph.cpp
    src/nav/spherical_affine.cpp
    src/nav/spherical_blend.cpp
    src/nav/spherical_grid.cpp
    src/nav/flat_grid_stitch.cpp
    src/nav/island_cache.cpp
    src/nav/bpp_map_rebuild.cpp
    src/nav/voxel_detector.cpp
    src/nav/pose_estimator.cpp
    src/nav/map_player_locator.cpp
    src/nav/player_locator.cpp
    src/nav/player_locator_offscreen.cpp
    src/nav/player_locator_adaptive.cpp
    src/nav/woodcutting_vision.cpp
    src/nav/route_planner.cpp
    src/nav/mobile_map_io.cpp
    src/nav/nav_session.cpp
    src/nav/coast_navigator.cpp
    src/nav/map_sweep_calib.cpp
    src/nav/task_nav_actions.cpp
    src/nav/white_line_navigator.cpp
    src/nav/task_woodcutting.cpp
    src/nav/task_flower_picking.cpp
    src/nav/woodcut_hold.cpp
    src/nav/woodcut_orchard.cpp
    src/nav/woodcut_side.cpp
)

target_include_directories(petit_core PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)
target_include_directories(petit_core SYSTEM PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party
)
target_link_libraries(petit_core PUBLIC petit_json_lite petit_blueprint_b0)
# 跨时区补丁解压防陈旧 .o ABI 错配：修改公共头文件结构体布局时递增该宏，强制 Ninja 全量重编所有编译单元。
target_compile_definitions(petit_core PUBLIC PETIT_ABI_LAYOUT_REV=2026122005)
if (PETIT_DEBUG_PACKAGE OR CMAKE_BUILD_TYPE STREQUAL "Debug")
    target_compile_definitions(petit_core PUBLIC PETIT_DEBUG_LOG=1)
endif()

if (MSVC)
    target_compile_options(petit_core PRIVATE /W4 /utf-8)
else()
    target_compile_options(petit_core PRIVATE -Wall -Wextra -Wpedantic)
    if (CMAKE_BUILD_TYPE STREQUAL "Release")
        target_compile_options(petit_core PRIVATE -O2 -ffunction-sections -fdata-sections)
    endif()
endif()
petit_apply_android_release_lto(petit_core)

# Android NDK 原生自带 libz 与 libdl；宿主机若检测到 zlib 则优先使用，否则启用内置 DEFLATE 解压。
if (ANDROID)
    target_compile_definitions(petit_core PRIVATE PETIT_HAS_ZLIB=1)
    target_link_libraries(petit_core PUBLIC z dl)
else()
    find_package(ZLIB QUIET)
    if (ZLIB_FOUND)
        target_compile_definitions(petit_core PRIVATE PETIT_HAS_ZLIB=1)
        target_link_libraries(petit_core PUBLIC ZLIB::ZLIB)
    endif()
    if (UNIX AND NOT ANDROID)
        target_link_libraries(petit_core PUBLIC ${CMAKE_DL_LIBS})
    endif()
endif()

if (PETIT_BUILD_AGENT_BIN)
    if (NOT MAA_SDK_INCLUDE_DIR OR NOT EXISTS "${MAA_SDK_INCLUDE_DIR}/MaaAgentServer/MaaAgentServerAPI.h")
        message(FATAL_ERROR "MAA_SDK_INCLUDE_DIR must point to MaaFramework v6.0.x include/ directory")
    endif()

    # 进程内核心共享库（libpetit_agent_inproc.so）：
    # 所有 MaaFramework / MaaAgentServer C 符号均在运行期通过 dlopen/dlsym 动态解析，
    # 绝不在链接期依赖 libMaaFramework.so 或 libMaaAgentServer.so，从而一份二进制同时服务
    # 进程内直连（零 TCP 回环 / 零 ZeroMQ）与遗留 CLI 子进程/离线探针，且零符号冲突、零体积翻倍。
    add_library(petit_agent_inproc SHARED
        src/maa_api_dispatch.cpp
        src/maa_agent_adapters.cpp
        src/maa_agent_runtime.cpp
        src/maa_agent_actions.cpp
    )
    set_target_properties(petit_agent_inproc PROPERTIES
        OUTPUT_NAME "libpetit_agent_inproc"
        PREFIX ""
        SUFFIX ".so"
        POSITION_INDEPENDENT_CODE ON
    )
    target_compile_definitions(petit_agent_inproc PRIVATE
        PETIT_HAS_MAA_SDK=1
        PETIT_INPROC_AGENT_EXPORTS=1
    )
    target_include_directories(petit_agent_inproc PRIVATE "${MAA_SDK_INCLUDE_DIR}")
    target_link_libraries(petit_agent_inproc PRIVATE petit_core)
    if (NOT MSVC)
        target_compile_options(petit_agent_inproc PRIVATE -Wall -Wextra -Wpedantic -fvisibility=hidden)
        if (CMAKE_BUILD_TYPE STREQUAL "Release")
            target_compile_options(petit_agent_inproc PRIVATE -O2 -ffunction-sections -fdata-sections)
        endif()
    endif()
    petit_apply_android_release_lto(petit_agent_inproc)

    if (ANDROID)
        target_link_options(petit_agent_inproc PRIVATE
            -Wl,-z,max-page-size=16384
            -Wl,-rpath,$ORIGIN
            -Wl,--gc-sections
        )
        if (CMAKE_BUILD_TYPE STREQUAL "Release")
            target_link_options(petit_agent_inproc PRIVATE
                -Os
                -flto=thin
                -Wl,--icf=safe
                -Wl,--exclude-libs,ALL
                -Wl,--strip-debug
            )
        endif()
    endif()

    # MaaFwApp nativeLibs 约定：轻薄 CLI 可执行桩 libpetit_agent.so（约 6KB），
    # 仅链接 libpetit_agent_inproc.so 并转调 petit_agent_cli_main，完整保留 --probe 与子进程回退兼容。
    add_executable(petit_agent src/maa_agent_cli_stub.cpp)
    set_target_properties(petit_agent PROPERTIES
        OUTPUT_NAME "libpetit_agent"
        PREFIX ""
        SUFFIX ".so"
        POSITION_INDEPENDENT_CODE ON
    )
    target_include_directories(petit_agent PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
    target_link_libraries(petit_agent PRIVATE petit_agent_inproc)
    if (NOT MSVC)
        target_compile_options(petit_agent PRIVATE -Wall -Wextra -Wpedantic)
        if (CMAKE_BUILD_TYPE STREQUAL "Release")
            target_compile_options(petit_agent PRIVATE -O2 -ffunction-sections -fdata-sections)
        endif()
    endif()

    if (ANDROID)
        target_link_options(petit_agent PRIVATE
            -Wl,-z,max-page-size=16384
            -Wl,-rpath,$ORIGIN
            -Wl,--gc-sections
        )
        if (CMAKE_BUILD_TYPE STREQUAL "Release")
            target_link_options(petit_agent PRIVATE
                -Os
                -Wl,--strip-debug
            )
        endif()
    endif()
endif()

if (PETIT_BUILD_TESTS)
    enable_testing()
    set(PETIT_AGENT_TEST_SHARDS 16 CACHE STRING "Number of CTest shards for petit_agent_tests")
    get_filename_component(PETIT_REPO_RESOURCE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../resource/resource" ABSOLUTE)
    get_filename_component(PETIT_REPO_RESOURCE_1080P_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../resource/resource_1080p" ABSOLUTE)

    # 通过 CTest 运行期环境变量注入资源路径而非编译期宏，防止 worktree 绝对路径破坏 ccache 跨目录复用；
    # 统一设置 PETIT_ORT_THREADS=2，防止多进程并发跑测时 ONNX Runtime 线程池过订阅抢核。
    function(petit_configure_test_env test_name)
        set(_cost 10)
        if (ARGC GREATER 1)
            set(_cost "${ARGV1}")
        endif()
        set_property(TEST "${test_name}" APPEND PROPERTY ENVIRONMENT
            "PETIT_REPO_RESOURCE_DIR=${PETIT_REPO_RESOURCE_DIR}"
            "PETIT_REPO_RESOURCE_1080P_DIR=${PETIT_REPO_RESOURCE_1080P_DIR}"
            "PETIT_ORT_THREADS=2"
        )
        set_tests_properties("${test_name}" PROPERTIES COST "${_cost}")
    endfunction()

    add_executable(petit_agent_tests
        tests/test_core.cpp
        tests/test_vision.cpp
        tests/test_tasks.cpp
        tests/test_v2_vision.cpp
        tests/test_v2_tasks.cpp
        tests/test_probe.cpp
        tests/test_v3_vision.cpp
        tests/test_paving.cpp
        tests/test_line_route.cpp
        tests/test_axe_probe.cpp
        tests/test_pond.cpp
        tests/test_reel_background.cpp
        tests/test_v3_nav.cpp
        tests/test_v4_nav_migration.cpp
        tests/test_v5_multiclass_nn.cpp
        tests/test_v6_nav_upgrade.cpp
        tests/test_v6_nav_pose_session.cpp
        tests/test_v6_coastal_social.cpp
        tests/test_v7_ort_models.cpp
        tests/test_v7_bpp_map_rebuild.cpp
        tests/test_v8_pr54_and_fixes.cpp
        tests/test_v9_main_coastal_modules.cpp
        tests/test_v10_coastal_seg_vision.cpp
        tests/test_v10_s1_s3_patrol.cpp
        tests/test_v10_touch_and_turn.cpp
        tests/test_v11_fish_l1_engine.cpp
        tests/test_fish_det_lut.cpp
        tests/test_ai_runtime_config.cpp
        tests/test_beach_synergy.cpp
        tests/test_beach_detector.cpp
        tests/test_route_metrics.cpp
        tests/test_user_log.cpp
        tests/test_network_recovery.cpp
        tests/test_coastal_nocatch_and_attribution.cpp
        tests/test_dock_unstuck_recovery.cpp
        tests/test_notification_metrics.cpp
    )
    target_link_libraries(petit_agent_tests PRIVATE petit_core)
    target_include_directories(petit_agent_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests)
    if (NOT MSVC)
        target_compile_options(petit_agent_tests PRIVATE -Wall -Wextra -Wpedantic)
    endif()
    if (MINGW)
        # 避免宿主机 PATH 中其他软件携带的旧版 libstdc++-6.dll 导致 STATUS_ENTRYPOINT_NOT_FOUND (0xc0000139)。
        target_link_options(petit_agent_tests PRIVATE -static-libgcc -static-libstdc++ -static)
    endif()
    if (PETIT_AGENT_TEST_SHARDS GREATER 1)
        math(EXPR _petit_last_shard "${PETIT_AGENT_TEST_SHARDS} - 1")
        foreach(_shard RANGE 0 ${_petit_last_shard})
            add_test(
                NAME "petit_agent_tests_s${_shard}"
                COMMAND petit_agent_tests "--shard=${_shard}/${PETIT_AGENT_TEST_SHARDS}"
            )
            petit_configure_test_env("petit_agent_tests_s${_shard}" 100)
        endforeach()
    else()
        add_test(NAME petit_agent_tests COMMAND petit_agent_tests)
        petit_configure_test_env(petit_agent_tests 200)
    endif()

    # 宿主机离线探针 CLI 包装，便于直接以 `--probe` 命令行实测 PNG 样本（不链接 MaaAgentServer）。
    add_executable(petit_probe tests/probe_main.cpp)
    target_link_libraries(petit_probe PRIVATE petit_core)
    if (NOT MSVC)
        target_compile_options(petit_probe PRIVATE -Wall -Wextra -Wpedantic)
    endif()
    if (MINGW)
        target_link_options(petit_probe PRIVATE -static-libgcc -static-libstdc++ -static)
    endif()

    # 星球蓝图 B0 离线隔离 CTest（仅链接 petit_blueprint_b0，零依赖 petit_core 与生产导航）
    add_executable(test_bp_b0_grid tests/test_bp_b0_grid.cpp)
    target_link_libraries(test_bp_b0_grid PRIVATE petit_blueprint_b0)
    target_include_directories(test_bp_b0_grid PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests)
    if (NOT MSVC)
        target_compile_options(test_bp_b0_grid PRIVATE -Wall -Wextra -Wpedantic)
    endif()
    if (MINGW)
        target_link_options(test_bp_b0_grid PRIVATE -static-libgcc -static-libstdc++ -static)
    endif()
    add_test(NAME test_bp_b0_grid COMMAND test_bp_b0_grid)
    petit_configure_test_env(test_bp_b0_grid)

    add_executable(test_bp_b0_snapshot tests/test_bp_b0_snapshot.cpp)
    target_link_libraries(test_bp_b0_snapshot PRIVATE petit_blueprint_b0)
    target_include_directories(test_bp_b0_snapshot PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests)
    if (NOT MSVC)
        target_compile_options(test_bp_b0_snapshot PRIVATE -Wall -Wextra -Wpedantic)
    endif()
    if (MINGW)
        target_link_options(test_bp_b0_snapshot PRIVATE -static-libgcc -static-libstdc++ -static)
    endif()
    add_test(NAME test_bp_b0_snapshot COMMAND test_bp_b0_snapshot)
    petit_configure_test_env(test_bp_b0_snapshot)

    add_executable(test_bp_b0_action tests/test_bp_b0_action.cpp)
    target_link_libraries(test_bp_b0_action PRIVATE petit_blueprint_b0)
    target_include_directories(test_bp_b0_action PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests)
    if (NOT MSVC)
        target_compile_options(test_bp_b0_action PRIVATE -Wall -Wextra -Wpedantic)
    endif()
    if (MINGW)
        target_link_options(test_bp_b0_action PRIVATE -static-libgcc -static-libstdc++ -static)
    endif()
    add_test(NAME test_bp_b0_action COMMAND test_bp_b0_action)
    petit_configure_test_env(test_bp_b0_action)

    # 运行期 6 类脱敏截图节流发射独立离线单测
    add_executable(test_runtime_shot tests/test_runtime_shot.cpp)
    target_link_libraries(test_runtime_shot PRIVATE petit_core)
    target_include_directories(test_runtime_shot PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests)
    if (NOT MSVC)
        target_compile_options(test_runtime_shot PRIVATE -Wall -Wextra -Wpedantic)
    endif()
    if (MINGW)
        target_link_options(test_runtime_shot PRIVATE -static-libgcc -static-libstdc++ -static)
    endif()
    add_test(NAME test_runtime_shot COMMAND test_runtime_shot)
    petit_configure_test_env(test_runtime_shot)

    # 恒定像素速度转镜、DPI 补偿与抛竿扇区闭环独立离线单测
    add_executable(test_cast_yaw_calib tests/test_cast_yaw_calib.cpp)
    target_link_libraries(test_cast_yaw_calib PRIVATE petit_core)
    target_include_directories(test_cast_yaw_calib PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests)
    if (NOT MSVC)
        target_compile_options(test_cast_yaw_calib PRIVATE -Wall -Wextra -Wpedantic)
    endif()
    if (MINGW)
        target_link_options(test_cast_yaw_calib PRIVATE -static-libgcc -static-libstdc++ -static)
    endif()
    add_test(NAME test_cast_yaw_calib COMMAND test_cast_yaw_calib)
    petit_configure_test_env(test_cast_yaw_calib)

    # P1-3 手工制作与商店批量采购离线独立单测
    add_executable(test_p1_shop_craft tests/test_p1_shop_craft.cpp)
    target_link_libraries(test_p1_shop_craft PRIVATE petit_core)
    target_include_directories(test_p1_shop_craft PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests)
    if (NOT MSVC)
        target_compile_options(test_p1_shop_craft PRIVATE -Wall -Wextra -Wpedantic)
    endif()
    if (MINGW)
        target_link_options(test_p1_shop_craft PRIVATE -static-libgcc -static-libstdc++ -static)
    endif()
    add_test(NAME test_p1_shop_craft COMMAND test_p1_shop_craft)
    petit_configure_test_env(test_p1_shop_craft)

    # #789 格连每日渔获自动勾选（硬禁区、零PII账号、单格保留、物种/堆叠核对）独立离线单测
    add_executable(test_glen_sell tests/test_glen_sell.cpp)
    target_link_libraries(test_glen_sell PRIVATE petit_core)
    target_include_directories(test_glen_sell PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests)
    if (NOT MSVC)
        target_compile_options(test_glen_sell PRIVATE -Wall -Wextra -Wpedantic)
    endif()
    if (MINGW)
        target_link_options(test_glen_sell PRIVATE -static-libgcc -static-libstdc++ -static)
    endif()
    add_test(NAME test_glen_sell COMMAND test_glen_sell)
    petit_configure_test_env(test_glen_sell)

    # P1-1 主动 5 连做菜（配置解析、品质/炫彩守卫、5 份拉满、HQ 弹窗、#558 稳定性、奇迹盛宴截图）独立离线单测
    add_executable(test_p1_autocook tests/test_p1_autocook.cpp)
    target_link_libraries(test_p1_autocook PRIVATE petit_core)
    target_include_directories(test_p1_autocook PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests)
    if (NOT MSVC)
        target_compile_options(test_p1_autocook PRIVATE -Wall -Wextra -Wpedantic)
    endif()
    if (MINGW)
        target_link_options(test_p1_autocook PRIVATE -static-libgcc -static-libstdc++ -static)
    endif()
    add_test(NAME test_p1_autocook COMMAND test_p1_autocook)
    petit_configure_test_env(test_p1_autocook)

    add_executable(test_portable_stamina_resupply tests/test_portable_stamina_resupply.cpp)
    target_link_libraries(test_portable_stamina_resupply PRIVATE petit_core)
    target_include_directories(test_portable_stamina_resupply PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests)
    if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
        target_compile_options(test_portable_stamina_resupply PRIVATE -Wall -Wextra -Wpedantic)
    endif()
    if(MINGW)
        target_link_options(test_portable_stamina_resupply PRIVATE -static-libgcc -static-libstdc++ -static)
    endif()
    add_test(NAME test_portable_stamina_resupply COMMAND test_portable_stamina_resupply)
    petit_configure_test_env(test_portable_stamina_resupply)

    # P1-2 FoodBag 防误开熔断与常驻探索防呆独立离线单测
    add_executable(test_p1_food_explore tests/test_p1_food_explore.cpp)
    target_link_libraries(test_p1_food_explore PRIVATE petit_core)
    target_include_directories(test_p1_food_explore PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests)
    if (NOT MSVC)
        target_compile_options(test_p1_food_explore PRIVATE -Wall -Wextra -Wpedantic)
    endif()
    if (MINGW)
        target_link_options(test_p1_food_explore PRIVATE -static-libgcc -static-libstdc++ -static)
    endif()
    add_test(NAME test_p1_food_explore COMMAND test_p1_food_explore)
    petit_configure_test_env(test_p1_food_explore)

    # 进食停止原因细分诊断独立离线单测
    add_executable(test_eat_diagnostics tests/test_eat_diagnostics.cpp)
    target_link_libraries(test_eat_diagnostics PRIVATE petit_core)
    target_include_directories(test_eat_diagnostics PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests ${CMAKE_CURRENT_SOURCE_DIR}/src)
    if (NOT MSVC)
        target_compile_options(test_eat_diagnostics PRIVATE -Wall -Wextra -Wpedantic)
    endif()
    if (MINGW)
        target_link_options(test_eat_diagnostics PRIVATE -static-libgcc -static-libstdc++ -static)
    endif()
    add_test(NAME test_eat_diagnostics COMMAND test_eat_diagnostics)
    petit_configure_test_env(test_eat_diagnostics)

    # 探索/伴随自动吃食体力吐司单次锁存器离线单测（#729）
    add_executable(test_stamina_toast_latch tests/test_stamina_toast_latch.cpp)
    target_link_libraries(test_stamina_toast_latch PRIVATE petit_core)
    target_include_directories(test_stamina_toast_latch PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests ${CMAKE_CURRENT_SOURCE_DIR}/src)
    if (NOT MSVC)
        target_compile_options(test_stamina_toast_latch PRIVATE -Wall -Wextra -Wpedantic)
    endif()
    if (MINGW)
        target_link_options(test_stamina_toast_latch PRIVATE -static-libgcc -static-libstdc++ -static)
    endif()
    add_test(NAME test_stamina_toast_latch COMMAND test_stamina_toast_latch)
    petit_configure_test_env(test_stamina_toast_latch)

    # P1-5 络米足迹动态轮询双确认、细分化足迹调度器与 #563 钓鱼漏斗独立离线单测
    add_executable(test_p1_footprints_and_funnel tests/test_p1_footprints_and_funnel.cpp)
    target_link_libraries(test_p1_footprints_and_funnel PRIVATE petit_core)
    target_include_directories(test_p1_footprints_and_funnel PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests)
    if (NOT MSVC)
        target_compile_options(test_p1_footprints_and_funnel PRIVATE -Wall -Wextra -Wpedantic)
    endif()
    if (MINGW)
        target_link_options(test_p1_footprints_and_funnel PRIVATE -static-libgcc -static-libstdc++ -static)
    endif()
    add_test(NAME test_p1_footprints_and_funnel COMMAND test_p1_footprints_and_funnel)
    petit_configure_test_env(test_p1_footprints_and_funnel)

    # P1-4 抛竿稳定化/持久化/RouteRecast、巡海绕码头与安全停自救、触控回执与 Astra 收口独立离线单测
    add_executable(test_p1_cast_patrol tests/test_p1_cast_patrol.cpp)
    target_link_libraries(test_p1_cast_patrol PRIVATE petit_core)
    target_include_directories(test_p1_cast_patrol PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests)
    if (NOT MSVC)
        target_compile_options(test_p1_cast_patrol PRIVATE -Wall -Wextra -Wpedantic)
    endif()
    if (MINGW)
        target_link_options(test_p1_cast_patrol PRIVATE -static-libgcc -static-libstdc++ -static)
    endif()
    add_test(NAME test_p1_cast_patrol COMMAND test_p1_cast_patrol)
    petit_configure_test_env(test_p1_cast_patrol)

    # P1-6 自研导航债（elevation/跳跃代价、NAV-04/08/12/14/15）、#414 光流俯仰控制器与 #385 回家自定义步进独立离线单测
    add_executable(test_p1_nav_pitch tests/test_p1_nav_pitch.cpp)
    target_link_libraries(test_p1_nav_pitch PRIVATE petit_core)
    target_include_directories(test_p1_nav_pitch PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests)
    if (NOT MSVC)
        target_compile_options(test_p1_nav_pitch PRIVATE -Wall -Wextra -Wpedantic)
    endif()
    if (MINGW)
        target_link_options(test_p1_nav_pitch PRIVATE -static-libgcc -static-libstdc++ -static)
    endif()
    add_test(NAME test_p1_nav_pitch COMMAND test_p1_nav_pitch)
    petit_configure_test_env(test_p1_nav_pitch 120)

    # P1-7B 日常/辅助 C++ Astra medium 专项修复（02-04/05/08/20/27）独立离线单测
    add_executable(test_p1_routine_assist_fixes tests/test_p1_routine_assist_fixes.cpp)
    target_link_libraries(test_p1_routine_assist_fixes PRIVATE petit_core)
    target_include_directories(test_p1_routine_assist_fixes PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests)
    if (NOT MSVC)
        target_compile_options(test_p1_routine_assist_fixes PRIVATE -Wall -Wextra -Wpedantic)
    endif()
    if (MINGW)
        target_link_options(test_p1_routine_assist_fixes PRIVATE -static-libgcc -static-libstdc++ -static)
    endif()
    add_test(NAME test_p1_routine_assist_fixes COMMAND test_p1_routine_assist_fixes)
    petit_configure_test_env(test_p1_routine_assist_fixes 80)

    # Issue #16 钓鱼断线误判「未知渔获」与统一收竿结算器离线独立单测
    add_executable(test_p1_issue16_line_snap tests/test_p1_issue16_line_snap.cpp)
    target_link_libraries(test_p1_issue16_line_snap PRIVATE petit_core)
    target_include_directories(test_p1_issue16_line_snap PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests)
    if (NOT MSVC)
        target_compile_options(test_p1_issue16_line_snap PRIVATE -Wall -Wextra -Wpedantic)
    endif()
    if (MINGW)
        target_link_options(test_p1_issue16_line_snap PRIVATE -static-libgcc -static-libstdc++ -static)
    endif()
    add_test(NAME test_p1_issue16_line_snap COMMAND test_p1_issue16_line_snap)
    petit_configure_test_env(test_p1_issue16_line_snap 40)

    # 定点钓鱼鱼影模型识别、海钓策略复用与钓后纯镜头水面回正离线独立单测
    add_executable(test_fixed_fishing_model_and_camera tests/test_fixed_fishing_model_and_camera.cpp)
    target_link_libraries(test_fixed_fishing_model_and_camera PRIVATE petit_core)
    target_include_directories(test_fixed_fishing_model_and_camera PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests)
    if (NOT MSVC)
        target_compile_options(test_fixed_fishing_model_and_camera PRIVATE -Wall -Wextra -Wpedantic)
    endif()
    if (MINGW)
        target_link_options(test_fixed_fishing_model_and_camera PRIVATE -static-libgcc -static-libstdc++ -static)
    endif()
    add_test(NAME test_fixed_fishing_model_and_camera COMMAND test_fixed_fishing_model_and_camera)
    petit_configure_test_env(test_fixed_fishing_model_and_camera 40)

    # 海岸巡逻平滑偏航与前向解耦控制器、假丢海复核、沙滩守护门控与起步防呆独立离线单测
    add_executable(test_coastal_smooth_yaw tests/test_coastal_smooth_yaw.cpp)
    target_link_libraries(test_coastal_smooth_yaw PRIVATE petit_core)
    target_include_directories(test_coastal_smooth_yaw PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests)
    if (NOT MSVC)
        target_compile_options(test_coastal_smooth_yaw PRIVATE -Wall -Wextra -Wpedantic)
    endif()
    if (MINGW)
        target_link_options(test_coastal_smooth_yaw PRIVATE -static-libgcc -static-libstdc++ -static)
    endif()
    add_test(NAME test_coastal_smooth_yaw COMMAND test_coastal_smooth_yaw)
    petit_configure_test_env(test_coastal_smooth_yaw)

    # G-10 模型级推理耗时统计（per-model / per-action 分桶、p50/p95、冷启动计数与开关）离线独立单测
    add_executable(test_model_metrics tests/test_model_metrics.cpp)
    target_link_libraries(test_model_metrics PRIVATE petit_core)
    target_include_directories(test_model_metrics PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests)
    if (NOT MSVC)
        target_compile_options(test_model_metrics PRIVATE -Wall -Wextra -Wpedantic)
    endif()
    if (MINGW)
        target_link_options(test_model_metrics PRIVATE -static-libgcc -static-libstdc++ -static)
    endif()
    add_test(NAME test_model_metrics COMMAND test_model_metrics)
    petit_configure_test_env(test_model_metrics)

    # 领奖弹窗左侧空白避让、「持有」误触自愈与返回键兜底离线单测
    add_executable(test_reward_popup_guard tests/test_reward_popup_guard.cpp)
    target_link_libraries(test_reward_popup_guard PRIVATE petit_core)
    target_include_directories(test_reward_popup_guard PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests)
    if (NOT MSVC)
        target_compile_options(test_reward_popup_guard PRIVATE -Wall -Wextra -Wpedantic)
    endif()
    if (MINGW)
        target_link_options(test_reward_popup_guard PRIVATE -static-libgcc -static-libstdc++ -static)
    endif()
    add_test(NAME test_reward_popup_guard COMMAND test_reward_popup_guard)
    petit_configure_test_env(test_reward_popup_guard 30)

    # 独立「自动复位」任务前置校验、原地脱困位移检测与提前中止离线单测
    add_executable(test_recovery_in_place tests/test_recovery_in_place.cpp)
    target_link_libraries(test_recovery_in_place PRIVATE petit_core)
    target_include_directories(test_recovery_in_place PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests)
    if (NOT MSVC)
        target_compile_options(test_recovery_in_place PRIVATE -Wall -Wextra -Wpedantic)
    endif()
    if (MINGW)
        target_link_options(test_recovery_in_place PRIVATE -static-libgcc -static-libstdc++ -static)
    endif()
    add_test(NAME test_recovery_in_place COMMAND test_recovery_in_place)
    petit_configure_test_env(test_recovery_in_place 30)

    # 317 种生物统一收获目录加载与 OCR 归一匹配离线单测
    add_executable(test_harvest_catalog tests/test_harvest_catalog.cpp)
    target_link_libraries(test_harvest_catalog PRIVATE petit_core)
    target_include_directories(test_harvest_catalog PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests)
    if (NOT MSVC)
        target_compile_options(test_harvest_catalog PRIVATE -Wall -Wextra -Wpedantic)
    endif()
    if (MINGW)
        target_link_options(test_harvest_catalog PRIVATE -static-libgcc -static-libstdc++ -static)
    endif()
    add_test(NAME test_harvest_catalog COMMAND test_harvest_catalog)
    petit_configure_test_env(test_harvest_catalog)

    # S6 公共移动步骤解析、校验与序列化独立离线单测（对齐上游 #744）
    add_executable(test_movement_steps_common tests/test_movement_steps_common.cpp)
    target_link_libraries(test_movement_steps_common PRIVATE petit_core)
    target_include_directories(test_movement_steps_common PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests)
    if (NOT MSVC)
        target_compile_options(test_movement_steps_common PRIVATE -Wall -Wextra -Wpedantic)
    endif()
    if (MINGW)
        target_link_options(test_movement_steps_common PRIVATE -static-libgcc -static-libstdc++ -static)
    endif()
    add_test(NAME test_movement_steps_common COMMAND test_movement_steps_common)
    petit_configure_test_env(test_movement_steps_common)

    # S7 扩展日常子任务配置与算法离线独立单测
    add_executable(test_daily_ext tests/test_daily_ext.cpp)
    target_link_libraries(test_daily_ext PRIVATE petit_core)
    target_include_directories(test_daily_ext PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests)
    if (NOT MSVC)
        target_compile_options(test_daily_ext PRIVATE -Wall -Wextra -Wpedantic)
    endif()
    if (MINGW)
        target_link_options(test_daily_ext PRIVATE -static-libgcc -static-libstdc++ -static)
    endif()
    add_test(NAME test_daily_ext COMMAND test_daily_ext)
    petit_configure_test_env(test_daily_ext 40)

    # S7 独立星码拜访与国际化 OCR 词库结构离线独立单测
    add_executable(test_star_visit_intl tests/test_star_visit_intl.cpp)
    target_link_libraries(test_star_visit_intl PRIVATE petit_core)
    target_include_directories(test_star_visit_intl PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests)
    if (NOT MSVC)
        target_compile_options(test_star_visit_intl PRIVATE -Wall -Wextra -Wpedantic)
    endif()
    if (MINGW)
        target_link_options(test_star_visit_intl PRIVATE -static-libgcc -static-libstdc++ -static)
    endif()
    add_test(NAME test_star_visit_intl COMMAND test_star_visit_intl)
    petit_configure_test_env(test_star_visit_intl 40)

    # 进程内 Agent 动态符号派发、35 Action 注册/回滚与生命周期离线单测
    add_executable(test_inproc_agent
        tests/test_inproc_agent.cpp
        src/maa_api_dispatch.cpp
        src/maa_agent_adapters.cpp
        src/maa_agent_runtime.cpp
        src/maa_agent_actions.cpp
    )
    target_compile_definitions(test_inproc_agent PRIVATE PETIT_INPROC_AGENT_STATIC=1)
    target_link_libraries(test_inproc_agent PRIVATE petit_core)
    target_include_directories(test_inproc_agent PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests)
    if (NOT MSVC)
        target_compile_options(test_inproc_agent PRIVATE -Wall -Wextra -Wpedantic)
    endif()
    if (MINGW)
        target_link_options(test_inproc_agent PRIVATE -static-libgcc -static-libstdc++ -static)
    endif()
    add_test(NAME test_inproc_agent COMMAND test_inproc_agent)
    petit_configure_test_env(test_inproc_agent)

    # Astra 09-N 跨框架帧代次透传与旧帧拒绝离线单测
    add_executable(test_frame_stamp tests/test_frame_stamp.cpp)
    target_link_libraries(test_frame_stamp PRIVATE petit_core)
    target_include_directories(test_frame_stamp PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests)
    if (NOT MSVC)
        target_compile_options(test_frame_stamp PRIVATE -Wall -Wextra -Wpedantic)
    endif()
    if (MINGW)
        target_link_options(test_frame_stamp PRIVATE -static-libgcc -static-libstdc++ -static)
    endif()
    add_test(NAME test_frame_stamp COMMAND test_frame_stamp)
    petit_configure_test_env(test_frame_stamp 40)

    # 鱼塘贴岸水缘巡逻、出杆可达门控、真静止看门狗与摆头防锁离线独立单测
    add_executable(test_pond_water_edge tests/test_pond_water_edge.cpp)
    target_link_libraries(test_pond_water_edge PRIVATE petit_core)
    target_include_directories(test_pond_water_edge PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests ${CMAKE_CURRENT_SOURCE_DIR}/src)
    if (NOT MSVC)
        target_compile_options(test_pond_water_edge PRIVATE -Wall -Wextra -Wpedantic)
    endif()
    if (MINGW)
        target_link_options(test_pond_water_edge PRIVATE -static-libgcc -static-libstdc++ -static)
    endif()
    add_test(NAME test_pond_water_edge COMMAND test_pond_water_edge)
    petit_configure_test_env(test_pond_water_edge 40)

    # #739 砍树点 3 类语义分割模型、树冠遮挡半块砖两帧复核与拐角脚下白线锚定离线单测
    add_executable(test_chop_tile_ai tests/test_chop_tile_ai.cpp)
    target_link_libraries(test_chop_tile_ai PRIVATE petit_core)
    target_include_directories(test_chop_tile_ai PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests ${CMAKE_CURRENT_SOURCE_DIR}/src)
    if (NOT MSVC)
        target_compile_options(test_chop_tile_ai PRIVATE -Wall -Wextra -Wpedantic)
    endif()
    if (MINGW)
        target_link_options(test_chop_tile_ai PRIVATE -static-libgcc -static-libstdc++ -static)
    endif()
    add_test(NAME test_chop_tile_ai COMMAND test_chop_tile_ai)
    petit_configure_test_env(test_chop_tile_ai 60)

    add_executable(test_chop_viewgen_ai tests/test_chop_viewgen_ai.cpp)
    target_link_libraries(test_chop_viewgen_ai PRIVATE petit_core)
    target_include_directories(test_chop_viewgen_ai PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests ${CMAKE_CURRENT_SOURCE_DIR}/src)
    if(NOT MSVC)
        target_compile_options(test_chop_viewgen_ai PRIVATE -Wall -Wextra -Wpedantic)
    endif()
    if(MINGW)
        target_link_options(test_chop_viewgen_ai PRIVATE -static-libgcc -static-libstdc++ -static)
    endif()
    add_test(NAME test_chop_viewgen_ai COMMAND test_chop_viewgen_ai)
    petit_configure_test_env(test_chop_viewgen_ai 60)

    # 白线砍树长按连续挥斧离线独立单测
    add_executable(test_woodcut_hold tests/test_woodcut_hold.cpp)
    target_link_libraries(test_woodcut_hold PRIVATE petit_core)
    target_include_directories(test_woodcut_hold PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests)
    if (NOT MSVC)
        target_compile_options(test_woodcut_hold PRIVATE -Wall -Wextra -Wpedantic)
    endif()
    if (MINGW)
        target_link_options(test_woodcut_hold PRIVATE -static-libgcc -static-libstdc++ -static)
    endif()
    add_test(NAME test_woodcut_hold COMMAND test_woodcut_hold)
    petit_configure_test_env(test_woodcut_hold)

    # 拜访失败原因公共词表与客户端版本不一致识别独立离线单测
    add_executable(test_visit_failure_reasons tests/test_visit_failure_reasons.cpp)
    target_link_libraries(test_visit_failure_reasons PRIVATE petit_core)
    target_include_directories(test_visit_failure_reasons PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests)
    if (NOT MSVC)
        target_compile_options(test_visit_failure_reasons PRIVATE -Wall -Wextra -Wpedantic)
    endif()
    if (MINGW)
        target_link_options(test_visit_failure_reasons PRIVATE -static-libgcc -static-libstdc++ -static)
    endif()
    add_test(NAME test_visit_failure_reasons COMMAND test_visit_failure_reasons)
    petit_configure_test_env(test_visit_failure_reasons)

    # 独立自动复位指定星空码拜访与零隐私泄漏离线单测
    add_executable(test_recovery_star_code tests/test_recovery_star_code.cpp)
    target_link_libraries(test_recovery_star_code PRIVATE petit_core)
    target_include_directories(test_recovery_star_code PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests)
    if (NOT MSVC)
        target_compile_options(test_recovery_star_code PRIVATE -Wall -Wextra -Wpedantic)
    endif()
    if (MINGW)
        target_link_options(test_recovery_star_code PRIVATE -static-libgcc -static-libstdc++ -static)
    endif()
    add_test(NAME test_recovery_star_code COMMAND test_recovery_star_code)
    petit_configure_test_env(test_recovery_star_code)

    # 拾取提示/Toast 物种 OCR 钩子与去重上报离线单测
    add_executable(test_harvest_toast_ocr tests/test_harvest_toast_ocr.cpp)
    target_link_libraries(test_harvest_toast_ocr PRIVATE petit_core)
    target_include_directories(test_harvest_toast_ocr PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests)
    if (NOT MSVC)
        target_compile_options(test_harvest_toast_ocr PRIVATE -Wall -Wextra -Wpedantic)
    endif()
    if (MINGW)
        target_link_options(test_harvest_toast_ocr PRIVATE -static-libgcc -static-libstdc++ -static)
    endif()
    add_test(NAME test_harvest_toast_ocr COMMAND test_harvest_toast_ocr)
    petit_configure_test_env(test_harvest_toast_ocr)

    # 右下角 UID OCR、严格 9 位截断保护与本地加盐 SHA-256 隐私哈希离线单测
    add_executable(test_account_uid_reader tests/test_account_uid_reader.cpp)
    target_link_libraries(test_account_uid_reader PRIVATE petit_core)
    target_include_directories(test_account_uid_reader PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests)
    if (NOT MSVC)
        target_compile_options(test_account_uid_reader PRIVATE -Wall -Wextra -Wpedantic)
    endif()
    if (MINGW)
        target_link_options(test_account_uid_reader PRIVATE -static-libgcc -static-libstdc++ -static)
    endif()
    add_test(NAME test_account_uid_reader COMMAND test_account_uid_reader)
    petit_configure_test_env(test_account_uid_reader)

    # 万象收藏生物图鉴同步（翻页触底、断点续扫、指标上报）离线单测
    add_executable(test_task_album_sync tests/test_task_album_sync.cpp)
    target_link_libraries(test_task_album_sync PRIVATE petit_core)
    target_include_directories(test_task_album_sync PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests)
    if (NOT MSVC)
        target_compile_options(test_task_album_sync PRIVATE -Wall -Wextra -Wpedantic)
    endif()
    if (MINGW)
        target_link_options(test_task_album_sync PRIVATE -static-libgcc -static-libstdc++ -static)
    endif()
    add_test(NAME test_task_album_sync COMMAND test_task_album_sync)
    petit_configure_test_env(test_task_album_sync)

    # 常驻探索自动疾跑控制器（#146）与虚拟摇杆外圈驻留协同离线独立单测
    add_executable(test_explore_auto_sprint tests/test_explore_auto_sprint.cpp)
    target_link_libraries(test_explore_auto_sprint PRIVATE petit_core)
    target_include_directories(test_explore_auto_sprint PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests)
    if (NOT MSVC)
        target_compile_options(test_explore_auto_sprint PRIVATE -Wall -Wextra -Wpedantic)
    endif()
    if (MINGW)
        target_link_options(test_explore_auto_sprint PRIVATE -static-libgcc -static-libstdc++ -static)
    endif()
    add_test(NAME test_explore_auto_sprint COMMAND test_explore_auto_sprint)
    petit_configure_test_env(test_explore_auto_sprint)

    # S6 自定义动作序列执行器（MOVE/WAIT/TAP/OCR_TAP、Display #0 防护与 dry_run）独立离线单测
    add_executable(test_custom_sequence tests/test_custom_sequence.cpp)
    target_link_libraries(test_custom_sequence PRIVATE petit_core)
    target_include_directories(test_custom_sequence PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests)
    if (NOT MSVC)
        target_compile_options(test_custom_sequence PRIVATE -Wall -Wextra -Wpedantic)
    endif()
    if (MINGW)
        target_link_options(test_custom_sequence PRIVATE -static-libgcc -static-libstdc++ -static)
    endif()
    add_test(NAME test_custom_sequence COMMAND test_custom_sequence)
    petit_configure_test_env(test_custom_sequence)

    # 鱼塘白线巡逻与钓鱼优化（失败跳过区、候选审计、拐点斜率中位数与连钓/缓存复用）独立离线单测
    add_executable(test_pond_whiteline_opt tests/test_pond_whiteline_opt.cpp)
    target_link_libraries(test_pond_whiteline_opt PRIVATE petit_core)
    target_include_directories(test_pond_whiteline_opt PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests)
    if (NOT MSVC)
        target_compile_options(test_pond_whiteline_opt PRIVATE -Wall -Wextra -Wpedantic)
    endif()
    if (MINGW)
        target_link_options(test_pond_whiteline_opt PRIVATE -static-libgcc -static-libstdc++ -static)
    endif()
    add_test(NAME test_pond_whiteline_opt COMMAND test_pond_whiteline_opt)
    petit_configure_test_env(test_pond_whiteline_opt)

    # S8 Astra Low 批处理 C++ 专项（NAV-13/02-10/02-11/02-14/02-25/02-33/VIS-01/#836）离线单测
    add_executable(test_s8_astra_low_cpp tests/test_s8_astra_low_cpp.cpp)
    target_link_libraries(test_s8_astra_low_cpp PRIVATE petit_core)
    target_include_directories(test_s8_astra_low_cpp PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests)
    if (NOT MSVC)
        target_compile_options(test_s8_astra_low_cpp PRIVATE -Wall -Wextra -Wpedantic)
    endif()
    if (MINGW)
        target_link_options(test_s8_astra_low_cpp PRIVATE -static-libgcc -static-libstdc++ -static)
    endif()
    add_test(NAME test_s8_astra_low_cpp COMMAND test_s8_astra_low_cpp)
    petit_configure_test_env(test_s8_astra_low_cpp)

    # S8 自动复位友呼好友列表分页、切页重试与挚友置顶偏移离线单测
    add_executable(test_recovery_friend_paging tests/test_recovery_friend_paging.cpp)
    target_link_libraries(test_recovery_friend_paging PRIVATE petit_core)
    target_include_directories(test_recovery_friend_paging PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests)
    if (NOT MSVC)
        target_compile_options(test_recovery_friend_paging PRIVATE -Wall -Wextra -Wpedantic)
    endif()
    if (MINGW)
        target_link_options(test_recovery_friend_paging PRIVATE -static-libgcc -static-libstdc++ -static)
    endif()
    add_test(NAME test_recovery_friend_paging COMMAND test_recovery_friend_paging)
    petit_configure_test_env(test_recovery_friend_paging)

    # S7 烹饪计划执行器与非 16:9 缩放单测
    add_executable(test_cooking_plan_runner tests/test_cooking_plan_runner.cpp)
    target_link_libraries(test_cooking_plan_runner PRIVATE petit_core)
    target_include_directories(test_cooking_plan_runner PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests)
    if (NOT MSVC)
        target_compile_options(test_cooking_plan_runner PRIVATE -Wall -Wextra -Wpedantic)
    endif()
    if (MINGW)
        target_link_options(test_cooking_plan_runner PRIVATE -static-libgcc -static-libstdc++ -static)
    endif()
    add_test(NAME test_cooking_plan_runner COMMAND test_cooking_plan_runner)
    petit_configure_test_env(test_cooking_plan_runner 40)

    # S7 联机生机耗尽停机与抛竿拒绝词清理单测
    add_executable(test_coop_stamina tests/test_coop_stamina.cpp)
    target_link_libraries(test_coop_stamina PRIVATE petit_core)
    target_include_directories(test_coop_stamina PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests)
    if (NOT MSVC)
        target_compile_options(test_coop_stamina PRIVATE -Wall -Wextra -Wpedantic)
    endif()
    if (MINGW)
        target_link_options(test_coop_stamina PRIVATE -static-libgcc -static-libstdc++ -static)
    endif()
    add_test(NAME test_coop_stamina COMMAND test_coop_stamina)
    petit_configure_test_env(test_coop_stamina 40)

    # 繁体中文 OCR 归一化与地区术语别名表（#726）离线单测
    add_executable(test_zh_text tests/test_zh_text.cpp)
    target_link_libraries(test_zh_text PRIVATE petit_core)
    target_include_directories(test_zh_text PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests)
    if (NOT MSVC)
        target_compile_options(test_zh_text PRIVATE -Wall -Wextra -Wpedantic)
    endif()
    if (MINGW)
        target_link_options(test_zh_text PRIVATE -static-libgcc -static-libstdc++ -static)
    endif()
    add_test(NAME test_zh_text COMMAND test_zh_text)
    petit_configure_test_env(test_zh_text)

    # S8 自动进食奇迹料理自动确认与瀑布岸壁好友弹窗防误判离线单测
    add_executable(test_eat_popup_timeout tests/test_eat_popup_timeout.cpp)
    target_link_libraries(test_eat_popup_timeout PRIVATE petit_core)
    target_include_directories(test_eat_popup_timeout PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests)
    if (NOT MSVC)
        target_compile_options(test_eat_popup_timeout PRIVATE -Wall -Wextra -Wpedantic)
    endif()
    if (MINGW)
        target_link_options(test_eat_popup_timeout PRIVATE -static-libgcc -static-libstdc++ -static)
    endif()
    add_test(NAME test_eat_popup_timeout COMMAND test_eat_popup_timeout)
    petit_configure_test_env(test_eat_popup_timeout)

    # S8 #758 鱼塘白线直角弯斜率中值与防早转/误停滞离线单测
    add_executable(test_pond_line_corner tests/test_pond_line_corner.cpp)
    target_link_libraries(test_pond_line_corner PRIVATE petit_core)
    target_include_directories(test_pond_line_corner PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests)
    if (NOT MSVC)
        target_compile_options(test_pond_line_corner PRIVATE -Wall -Wextra -Wpedantic)
    endif()
    if (MINGW)
        target_link_options(test_pond_line_corner PRIVATE -static-libgcc -static-libstdc++ -static)
    endif()
    add_test(NAME test_pond_line_corner COMMAND test_pond_line_corner)
    petit_configure_test_env(test_pond_line_corner)

    # Unit 4 #1031/#1099/#421 策略元数据、收获单调时间戳、空会话复位与拾取统计指标单测
    add_executable(test_unit4_stats_metrics tests/test_unit4_stats_metrics.cpp)
    target_link_libraries(test_unit4_stats_metrics PRIVATE petit_core)
    target_include_directories(test_unit4_stats_metrics PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests)
    if (NOT MSVC)
        target_compile_options(test_unit4_stats_metrics PRIVATE -Wall -Wextra -Wpedantic)
    endif()
    if (MINGW)
        target_link_options(test_unit4_stats_metrics PRIVATE -static-libgcc -static-libstdc++ -static)
    endif()
    add_test(NAME test_unit4_stats_metrics COMMAND test_unit4_stats_metrics)
    petit_configure_test_env(test_unit4_stats_metrics)

    # Unit 6 #885/#890/#900/#1006 分段环塘内岸巡逻、凸包凹岸、岔路恢复、靠岸钓位与贴岸转身单测
    add_executable(test_pond_inner_bank tests/test_pond_inner_bank.cpp)
    target_link_libraries(test_pond_inner_bank PRIVATE petit_core)
    target_include_directories(test_pond_inner_bank PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src ${CMAKE_CURRENT_SOURCE_DIR}/tests)
    if (NOT MSVC)
        target_compile_options(test_pond_inner_bank PRIVATE -Wall -Wextra -Wpedantic)
    endif()
    if (MINGW)
        target_link_options(test_pond_inner_bank PRIVATE -static-libgcc -static-libstdc++ -static)
    endif()
    add_test(NAME test_pond_inner_bank COMMAND test_pond_inner_bank)
    petit_configure_test_env(test_pond_inner_bank)

    # Unit 7 #793/#884/#887/#896/#905/#937/#983 甩狙2.0/独立标定/40px门禁/白线控制/OCR门控/试投单测
    add_executable(test_unit7_cast_and_pond tests/test_unit7_cast_and_pond.cpp)
    target_link_libraries(test_unit7_cast_and_pond PRIVATE petit_core)
    target_include_directories(test_unit7_cast_and_pond PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src ${CMAKE_CURRENT_SOURCE_DIR}/tests)
    if (NOT MSVC)
        target_compile_options(test_unit7_cast_and_pond PRIVATE -Wall -Wextra -Wpedantic)
    endif()
    if (MINGW)
        target_link_options(test_unit7_cast_and_pond PRIVATE -static-libgcc -static-libstdc++ -static)
    endif()
    add_test(NAME test_unit7_cast_and_pond COMMAND test_unit7_cast_and_pond)
    petit_configure_test_env(test_unit7_cast_and_pond)

    # Unit 8 #763/#1038/#1047/#1061 白线侧向平移、无 60 格上限、闭环灵敏度自适应转向、重连状态清理与路尽头亚像素边界单测
    add_executable(test_woodcut_side_and_yaw tests/test_woodcut_side_and_yaw.cpp)
    target_link_libraries(test_woodcut_side_and_yaw PRIVATE petit_core)
    target_include_directories(test_woodcut_side_and_yaw PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src ${CMAKE_CURRENT_SOURCE_DIR}/tests)
    if (NOT MSVC)
        target_compile_options(test_woodcut_side_and_yaw PRIVATE -Wall -Wextra -Wpedantic)
    endif()
    if (MINGW)
        target_link_options(test_woodcut_side_and_yaw PRIVATE -static-libgcc -static-libstdc++ -static)
    endif()
    add_test(NAME test_woodcut_side_and_yaw COMMAND test_woodcut_side_and_yaw)
    petit_configure_test_env(test_woodcut_side_and_yaw)

    # Unit 9 #568/#584 林区地图选树、禁行标注、分段导航、逐棵核对木材到账与按账号日账本单测
    add_executable(test_woodcut_orchard tests/test_woodcut_orchard.cpp)
    target_link_libraries(test_woodcut_orchard PRIVATE petit_core)
    target_include_directories(test_woodcut_orchard PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src ${CMAKE_CURRENT_SOURCE_DIR}/tests)
    if (NOT MSVC)
        target_compile_options(test_woodcut_orchard PRIVATE -Wall -Wextra -Wpedantic)
    endif()
    if (MINGW)
        target_link_options(test_woodcut_orchard PRIVATE -static-libgcc -static-libstdc++ -static)
    endif()
    add_test(NAME test_woodcut_orchard COMMAND test_woodcut_orchard)
    petit_configure_test_env(test_woodcut_orchard)

    # Unit 12 #145 节拍演奏音频识别（.npy 模板 / BlockCorrelator / 谱面追踪器 / 曲目卡 / 音频运行时）单测
    add_executable(test_rhythm_audio tests/test_rhythm_audio.cpp)
    target_link_libraries(test_rhythm_audio PRIVATE petit_core)
    target_include_directories(test_rhythm_audio PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src ${CMAKE_CURRENT_SOURCE_DIR}/tests)
    if (NOT MSVC)
        target_compile_options(test_rhythm_audio PRIVATE -Wall -Wextra -Wpedantic)
    endif()
    if (MINGW)
        target_link_options(test_rhythm_audio PRIVATE -static-libgcc -static-libstdc++ -static)
    endif()
    add_test(NAME test_rhythm_audio COMMAND test_rhythm_audio)
    petit_configure_test_env(test_rhythm_audio)

    # Unit 13A 自动花朵摆阵（.npy 资源加载 / 网格与预览识别 / 几何与断点恢复 / 动作护栏）单测
    add_executable(test_flower_placement tests/test_flower_placement.cpp)
    target_link_libraries(test_flower_placement PRIVATE petit_core)
    target_include_directories(test_flower_placement PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src ${CMAKE_CURRENT_SOURCE_DIR}/tests)
    if (NOT MSVC)
        target_compile_options(test_flower_placement PRIVATE -Wall -Wextra -Wpedantic)
    endif()
    if (MINGW)
        target_link_options(test_flower_placement PRIVATE -static-libgcc -static-libstdc++ -static)
    endif()
    add_test(NAME test_flower_placement COMMAND test_flower_placement)
    petit_configure_test_env(test_flower_placement)

    # Unit A6 #1195/#1266 自动打开流星（双模板 WTA+NMS / OCR 复核 / 背包满阻断 / 全流程单测）
    add_executable(test_open_meteors tests/test_open_meteors.cpp)
    target_link_libraries(test_open_meteors PRIVATE petit_core)
    target_include_directories(test_open_meteors PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src ${CMAKE_CURRENT_SOURCE_DIR}/tests)
    if (NOT MSVC)
        target_compile_options(test_open_meteors PRIVATE -Wall -Wextra -Wpedantic)
    endif()
    if (MINGW)
        target_link_options(test_open_meteors PRIVATE -static-libgcc -static-libstdc++ -static)
    endif()
    add_test(NAME test_open_meteors COMMAND test_open_meteors)
    petit_configure_test_env(test_open_meteors)

    # Unit C4 #992 星空街市循环节奏挑战（参数校验 / 展牌视觉搜索与回扫 / OCR 状态机 / 结算闭环）单测
    add_executable(test_rhythm_challenge tests/test_rhythm_challenge.cpp)
    target_link_libraries(test_rhythm_challenge PRIVATE petit_core)
    target_include_directories(test_rhythm_challenge PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src ${CMAKE_CURRENT_SOURCE_DIR}/tests)
    if (NOT MSVC)
        target_compile_options(test_rhythm_challenge PRIVATE -Wall -Wextra -Wpedantic)
    endif()
    if (MINGW)
        target_link_options(test_rhythm_challenge PRIVATE -static-libgcc -static-libstdc++ -static)
    endif()
    add_test(NAME test_rhythm_challenge COMMAND test_rhythm_challenge)
    petit_configure_test_env(test_rhythm_challenge)
    # 白线自动采花（配置解析、原地侧向角度与拐角转镜几何）独立离线单测
    add_executable(test_flower_picking tests/test_flower_picking.cpp)
    target_link_libraries(test_flower_picking PRIVATE petit_core)
    target_include_directories(test_flower_picking PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests)
    if (NOT MSVC)
        target_compile_options(test_flower_picking PRIVATE -Wall -Wextra -Wpedantic)
    endif()
    if (MINGW)
        target_link_options(test_flower_picking PRIVATE -static-libgcc -static-libstdc++ -static)
    endif()
    add_test(NAME test_flower_picking COMMAND test_flower_picking)
    petit_configure_test_env(test_flower_picking)

    add_executable(test_white_line_navigator tests/test_white_line_navigator.cpp)
    target_link_libraries(test_white_line_navigator PRIVATE petit_core)
    target_include_directories(test_white_line_navigator PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests)
    if (NOT MSVC)
        target_compile_options(test_white_line_navigator PRIVATE -Wall -Wextra -Wpedantic)
    endif()
    if (MINGW)
        target_link_options(test_white_line_navigator PRIVATE -static-libgcc -static-libstdc++ -static)
    endif()
    add_test(NAME test_white_line_navigator COMMAND test_white_line_navigator)
    petit_configure_test_env(test_white_line_navigator)
endif()
