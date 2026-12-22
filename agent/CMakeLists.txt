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

# 轻量 JSON 公共基础库：由 L0 petit_common 与隔离蓝图库 petit_blueprint_b0 共同链接，避免重复编译与 ODR 冲突。
add_library(petit_json_lite STATIC
    src/common/json/json_lite.cpp
)
target_include_directories(petit_json_lite PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)
target_compile_definitions(petit_json_lite PUBLIC PETIT_ABI_LAYOUT_REV=2026122202)
if (MSVC)
    target_compile_options(petit_json_lite PRIVATE /W4 /utf-8)
else()
    target_compile_options(petit_json_lite PRIVATE -Wall -Wextra -Wpedantic)
    if (CMAKE_BUILD_TYPE STREQUAL "Release")
        target_compile_options(petit_json_lite PRIVATE -O2 -ffunction-sections -fdata-sections)
    endif()
endif()
petit_apply_android_release_lto(petit_json_lite)

# L0 通用基础设施静态库：仅依赖 petit_json_lite 与标准库，严禁依赖 petit_perception / petit_services / petit_tasks 或上层业务头。
add_library(petit_common STATIC
    src/common/io/atomic_file.cpp
    src/common/io/npy_reader.cpp
    src/common/text/sha256.cpp
    src/common/text/zh_text.cpp
    src/common/text/intl_lexicon.cpp
    src/common/vision/morphology.cpp
    src/common/vision/connected_components.cpp
    src/common/vision/mask_ops.cpp
    src/common/vision/resize_area.cpp
    src/common/vision/image.cpp
    src/common/vision/image_ops.cpp
    src/common/vision/image_match.cpp
    src/common/vision/png_loader.cpp
    src/common/vision/illuminant.cpp
    src/common/runtime/telemetry.cpp
    src/common/runtime/coord_mapper.cpp
    src/common/runtime/resource_resolver.cpp
    src/common/runtime/frame_stamp.cpp
    src/common/runtime/model_metrics.cpp
    src/common/input/touch_guard.cpp
)
target_include_directories(petit_common PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)
target_link_libraries(petit_common PUBLIC petit_json_lite)
target_compile_definitions(petit_common PUBLIC PETIT_ABI_LAYOUT_REV=2026122202)
# Android NDK 原生自带 libz；宿主机若检测到 zlib 则优先使用，否则启用 png_loader 内置 DEFLATE 解压。
if (ANDROID)
    target_compile_definitions(petit_common PRIVATE PETIT_HAS_ZLIB=1)
    target_link_libraries(petit_common PUBLIC z)
else()
    find_package(ZLIB QUIET)
    if (ZLIB_FOUND)
        target_compile_definitions(petit_common PRIVATE PETIT_HAS_ZLIB=1)
        target_link_libraries(petit_common PUBLIC ZLIB::ZLIB)
    endif()
endif()
if (MSVC)
    target_compile_options(petit_common PRIVATE /W4 /utf-8)
else()
    target_compile_options(petit_common PRIVATE -Wall -Wextra -Wpedantic)
    if (CMAKE_BUILD_TYPE STREQUAL "Release")
        target_compile_options(petit_common PRIVATE -O2 -ffunction-sections -fdata-sections)
    endif()
endif()
petit_apply_android_release_lto(petit_common)

# L1 统一感知静态库（纯只读、零触控）：仅依赖 L0 petit_common，编译期物理隔离上层 petit_services / petit_tasks。
add_library(petit_perception STATIC
    src/perception/lexicon/ui_lexicon.cpp
    src/perception/frame_perception.cpp
    src/perception/onnx/model_probe.cpp
    src/perception/onnx/ep_policy.cpp
    src/perception/onnx/ops.cpp
    src/perception/onnx/ops_seg.cpp
    src/perception/onnx/fish_fusion.cpp
    src/perception/onnx/model_executor.cpp
    src/perception/onnx/model_registry.cpp
    src/perception/onnx/ort_session.cpp
    src/perception/onnx/fish_det_lut.cpp
    src/perception/onnx/coastal_ai.cpp
    src/perception/onnx/chop_tile_ai.cpp
    src/perception/onnx/chop_viewgen_ai.cpp
    src/perception/onnx/chop_viewgen_geometry.cpp
    src/perception/dialogue_detector.cpp
    src/perception/food_vision.cpp
    src/perception/food_overlay_cues.cpp
    src/perception/tongs_catch_detector.cpp
    src/perception/exploration_vision.cpp
    src/perception/claim_vision.cpp
    src/perception/rhythm_vision.cpp
    src/perception/bobber_vision.cpp
    src/perception/coastal_contour.cpp
    src/perception/beach_vision.cpp
    src/perception/water_vision.cpp
    src/perception/water_river_vision.cpp
    src/perception/water_fish_vision.cpp
    src/perception/fishing_audio.cpp
    src/perception/flower/flower_npy_utils.cpp
    src/perception/flower/flower_grid.cpp
    src/perception/flower/flower_preview.cpp
    src/perception/flower/flower_inventory.cpp
    src/perception/rhythm/rhythm_audio_dsp.cpp
    src/perception/rhythm/rhythm_audio_detector.cpp
    src/perception/rhythm/rhythm_chart_library.cpp
    src/perception/rhythm/rhythm_chart_grid.cpp
    src/perception/rhythm/rhythm_chart_tracker.cpp
    src/perception/rhythm/rhythm_song_card.cpp
    src/perception/rhythm/rhythm_audio_runtime.cpp
    src/perception/rhythm/rhythm_sign.cpp
)
target_include_directories(petit_perception PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)
target_include_directories(petit_perception SYSTEM PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party
)
target_link_libraries(petit_perception PUBLIC petit_common)
if (ANDROID)
    target_link_libraries(petit_perception PUBLIC dl)
elseif (UNIX)
    target_link_libraries(petit_perception PUBLIC ${CMAKE_DL_LIBS})
endif()
target_compile_definitions(petit_perception PUBLIC PETIT_ABI_LAYOUT_REV=2026122202)
if (MSVC)
    target_compile_options(petit_perception PRIVATE /W4 /utf-8)
else()
    target_compile_options(petit_perception PRIVATE -Wall -Wextra -Wpedantic)
    if (CMAKE_BUILD_TYPE STREQUAL "Release")
        target_compile_options(petit_perception PRIVATE -O2 -ffunction-sections -fdata-sections)
    endif()
endif()
petit_apply_android_release_lto(petit_perception)

# L2 跨任务统一服务静态库（GuardPolicy / GuardArbiter / 对话 / 弹窗与断网守卫 / 手机菜单 / 工具与进食）：
# 仅链 petit_perception + petit_common，从编译与链接期物理锁死零反向依赖 petit_tasks。
add_library(petit_services STATIC
    src/services/dialogue_service.cpp
    src/services/overlay_guard.cpp
    src/services/overlay_network.cpp
    src/services/phone_menu.cpp
    src/services/guard_arbiter.cpp
    src/services/tool_service.cpp
    src/services/eat_service.cpp
    src/services/eat_miracle_modal.cpp
)
target_include_directories(petit_services PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)
target_link_libraries(petit_services PUBLIC petit_perception petit_common)
target_compile_definitions(petit_services PUBLIC PETIT_ABI_LAYOUT_REV=2026122202)
if (MSVC)
    target_compile_options(petit_services PRIVATE /W4 /utf-8)
else()
    target_compile_options(petit_services PRIVATE -Wall -Wextra -Wpedantic)
    if (CMAKE_BUILD_TYPE STREQUAL "Release")
        target_compile_options(petit_services PRIVATE -O2 -ffunction-sections -fdata-sections)
    endif()
endif()
petit_apply_android_release_lto(petit_services)

# 星球蓝图隔离静态库（坐标、只读 BPP 快照与 PetitPlanetBlueprintBuild 动作），保持独立不依赖 petit_tasks。
add_library(petit_blueprint_b0 STATIC
    src/tasks/blueprint/world_grid_transform.cpp
    src/tasks/blueprint/blueprint_snapshot.cpp
    src/tasks/blueprint/task_blueprint_build.cpp
)
target_include_directories(petit_blueprint_b0 PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)
target_link_libraries(petit_blueprint_b0 PUBLIC petit_json_lite petit_common)
target_compile_definitions(petit_blueprint_b0 PUBLIC PETIT_ABI_LAYOUT_REV=2026122202)
if (MSVC)
    target_compile_options(petit_blueprint_b0 PRIVATE /W4 /utf-8)
else()
    target_compile_options(petit_blueprint_b0 PRIVATE -Wall -Wextra -Wpedantic)
    if (CMAKE_BUILD_TYPE STREQUAL "Release")
        target_compile_options(petit_blueprint_b0 PRIVATE -O2 -ffunction-sections -fdata-sections)
    endif()
endif()
petit_apply_android_release_lto(petit_blueprint_b0)

# L3 业务任务静态库（替代历史单一 petit_core）：
# 仅单向依赖 L2 petit_services 与独立隔离库 petit_blueprint_b0（L0/L1 由 petit_services PUBLIC 传递），
# 按 8 大业务域组织源码，并保留 petit_core ALIAS 兼容全部既有单测与脚本。
add_library(petit_tasks STATIC
    # Domain 1: lifecycle（启动/复位/断网恢复/弹窗守卫/离线探针）
    src/tasks/lifecycle/task_start_game.cpp
    src/tasks/lifecycle/task_recovery.cpp
    src/tasks/lifecycle/recovery_dock_exit.cpp
    src/tasks/lifecycle/recovery_friend_paging.cpp
    src/tasks/lifecycle/recovery_in_place.cpp
    src/tasks/lifecycle/recovery_star_code.cpp
    src/tasks/lifecycle/visit_failure_reasons.cpp
    src/tasks/lifecycle/network_recovery.cpp
    src/tasks/lifecycle/reward_popup_guard.cpp
    src/tasks/lifecycle/probe_runner.cpp
    src/tasks/lifecycle/probe_vision_ops.cpp
    src/tasks/lifecycle/task_inspect_ui.cpp

    # Domain 2: fishing（定点/巡海/鱼塘/瞄准/白线/赶海巡逻控制器）
    src/tasks/fishing/task_fishing.cpp
    src/tasks/fishing/task_fishing_aim.cpp
    src/tasks/fishing/task_auto_reel.cpp
    src/tasks/fishing/task_pond.cpp
    src/tasks/fishing/core/fishing_eat_rod.cpp
    src/tasks/fishing/core/fishing_hud_probe.cpp
    src/tasks/fishing/core/fishing_reel_loop.cpp
    src/tasks/fishing/core/fishing_session_common.cpp
    src/tasks/fishing/core/fishing_settle.cpp
    src/tasks/fishing/core/fishing_wait_bite.cpp
    src/tasks/fishing/aim/fish_trajectory.cpp
    src/tasks/fishing/aim/aim_observe_step.cpp
    src/tasks/fishing/aim/aim_verify_step.cpp
    src/tasks/fishing/aim/aim_steer_step.cpp
    src/tasks/fishing/patrol/patrol_config.cpp
    src/tasks/fishing/patrol/patrol_terrain.cpp
    src/tasks/fishing/patrol/patrol_terrain_masks.cpp
    src/tasks/fishing/patrol/patrol_motion.cpp
    src/tasks/fishing/patrol/patrol_approach.cpp
    src/tasks/fishing/patrol/patrol_fish_attempt.cpp
    src/tasks/fishing/patrol/patrol_coast_scan.cpp
    src/tasks/fishing/patrol/patrol_pier_bypass.cpp
    src/tasks/fishing/patrol/patrol_inland_bypass.cpp
    src/tasks/fishing/patrol/patrol_river.cpp
    src/tasks/fishing/patrol/patrol_bazaar_bridge.cpp
    src/tasks/fishing/patrol/patrol_coastal.cpp
    src/tasks/fishing/patrol/coastal_recovery.cpp
    src/tasks/fishing/patrol/coastal_dock_escape.cpp
    src/tasks/fishing/patrol/coastal_turnaround.cpp
    src/tasks/fishing/patrol/coastal_startup_step.cpp
    src/tasks/fishing/patrol/coastal_fish_step.cpp
    src/tasks/fishing/patrol/coastal_obstacle_step.cpp
    src/tasks/fishing/patrol/coastal_contour_step.cpp
    src/tasks/fishing/patrol/coastal_lost_coast.cpp
    src/tasks/fishing/patrol/coastal_steer_pivot.cpp
    src/tasks/fishing/patrol/coastal_steer_cruise.cpp
    src/tasks/fishing/patrol/coastal_stall_step.cpp
    src/tasks/fishing/patrol/coastal_stall_recover.cpp
    src/tasks/fishing/pond/pond_vision_ops.cpp
    src/tasks/fishing/pond/pond_vision_filters.cpp
    src/tasks/fishing/pond/pond_config_guard.cpp
    src/tasks/fishing/pond/pond_preamble_step.cpp
    src/tasks/fishing/pond/pond_align_stall.cpp
    src/tasks/fishing/pond/pond_route_resolve.cpp
    src/tasks/fishing/pond/pond_fish_confirm.cpp
    src/tasks/fishing/pond/pond_cast_aim.cpp
    src/tasks/fishing/pond/pond_reel_post.cpp
    src/tasks/fishing/pond/pond_cruise_step.cpp
    src/tasks/fishing/pond/pond_inner_bank_mask.cpp
    src/tasks/fishing/pond/pond_inner_bank_geom.cpp
    src/tasks/fishing/pond/pond_inner_bank_route.cpp
    src/tasks/fishing/fixed_fishing_helper.cpp
    src/tasks/fishing/bite_detector.cpp
    src/tasks/fishing/reel_background.cpp
    src/tasks/fishing/redline_detector.cpp
    src/tasks/fishing/cast_adaptive_v2.cpp
    src/tasks/fishing/cast_reticle_v2.cpp
    src/tasks/fishing/cast_calibration.cpp
    src/tasks/fishing/fish_tracker.cpp
    src/tasks/fishing/fishing_funnel.cpp
    src/tasks/fishing/line_route.cpp
    src/tasks/fishing/line_route_yaw.cpp
    src/tasks/fishing/paving.cpp
    src/tasks/fishing/water_mask_common.cpp
    src/tasks/fishing/pond_water_edge.cpp
    src/tasks/fishing/pond_cast_gate.cpp
    src/tasks/fishing/pond_cast_audit.cpp
    src/tasks/fishing/pond_stall_watchdog.cpp
    src/tasks/fishing/pond_patrol_guard.cpp
    src/tasks/fishing/pond_recheck_guard.cpp
    src/tasks/fishing/coastal/coastal_contour_tracker.cpp
    src/tasks/fishing/coastal/coastal_obstacle_avoidance.cpp
    src/tasks/fishing/coastal/large_dock_escape.cpp
    src/tasks/fishing/coastal/pure_yaw_edge_pd.cpp
    src/tasks/fishing/coastal/smooth_turn_servo.cpp
    src/tasks/fishing/coastal/mobile_cast_controller.cpp
    src/tasks/fishing/coastal/coastal_micro_runner.cpp

    # Domain 3: routine（日常领取/图鉴同步/星码拜访/足迹/收获目录与 UID）
    src/tasks/routine/routine_common.cpp
    src/tasks/routine/task_claim_basic.cpp
    src/tasks/routine/task_claim_footprints.cpp
    src/tasks/routine/hud_footprints_claim.cpp
    src/tasks/routine/task_claim_encyclopedia.cpp
    src/tasks/routine/task_redeem_codes.cpp
    src/tasks/routine/npc_chat_dialogue.cpp
    src/tasks/routine/task_npc_chat.cpp
    src/tasks/routine/task_routine_ext.cpp
    src/tasks/routine/open_meteors_vision.cpp
    src/tasks/routine/task_open_meteors.cpp
    src/tasks/routine/album_sync_catalog.cpp
    src/tasks/routine/task_album_sync.cpp
    src/tasks/routine/task_star_visit.cpp
    src/tasks/routine/footprints_scheduler.cpp
    src/tasks/routine/harvest_catalog.cpp
    src/tasks/routine/harvest_toast_ocr.cpp
    src/tasks/routine/account_uid_reader.cpp

    # Domain 4: craft_shop（做菜/烹饪计划/手工制作/商店采购/格连卖鱼/便携厨具/体力补给）
    src/tasks/craft_shop/task_cook.cpp
    src/tasks/craft_shop/cooking_plan_inventory.cpp
    src/tasks/craft_shop/cooking_plan_runner.cpp
    src/tasks/craft_shop/cooking_recipe_selector.cpp
    src/tasks/craft_shop/task_craft.cpp
    src/tasks/craft_shop/task_shop.cpp
    src/tasks/craft_shop/shop_nav_helpers.cpp
    src/tasks/craft_shop/glen_sell_planner.cpp
    src/tasks/craft_shop/glen_sell.cpp
    src/tasks/craft_shop/portable_appliance.cpp
    src/tasks/craft_shop/stamina_resupply.cpp
    src/tasks/craft_shop/crafting_vision.cpp
    src/tasks/craft_shop/shop_vision.cpp
    src/tasks/craft_shop/radiant_screenshot.cpp

    # Domain 5: explore（常驻探索辅助/节奏挑战/拾取/自定义序列/移动控制与运行期诊断）
    src/tasks/explore/tasks.cpp
    src/tasks/explore/task_assist.cpp
    src/tasks/explore/task_assist_single.cpp
    src/tasks/explore/task_rhythm_challenge.cpp
    src/tasks/explore/resident_tracking.cpp
    src/tasks/explore/task_auto_navigate.cpp
    src/tasks/explore/task_patrol_pickup.cpp
    src/tasks/explore/task_custom_sequence_config.cpp
    src/tasks/explore/task_custom_sequence.cpp
    src/tasks/explore/explore_auto_sprint.cpp
    src/tasks/explore/movement_steps_common.cpp
    src/tasks/explore/pitch_control.cpp
    src/tasks/explore/eat_diagnostics.cpp
    src/tasks/explore/route_metrics.cpp
    src/tasks/explore/runtime_shot.cpp
    src/tasks/explore/virtual_joystick.cpp

    # Domain 6: woodcutting（白线砍树/低视角倒走/侧向平移/果园选树/长按挥斧/斧头探针）
    src/tasks/woodcutting/task_woodcutting.cpp
    src/tasks/woodcutting/woodcut_wl_hooks.cpp
    src/tasks/woodcutting/woodcut_low_angle.cpp
    src/tasks/woodcutting/woodcut_hold.cpp
    src/tasks/woodcutting/woodcutting_vision.cpp
    src/tasks/woodcutting/chop_tile_ai_logic.cpp
    src/tasks/woodcutting/axe_probe.cpp
    src/tasks/woodcutting/side/side_vision.cpp
    src/tasks/woodcutting/side/side_tiles_motion.cpp
    src/tasks/woodcutting/side/side_track_actions.cpp
    src/tasks/woodcutting/side/side_runner.cpp
    src/tasks/woodcutting/orchard/orchard_selection_terrain.cpp
    src/tasks/woodcutting/orchard/orchard_route.cpp
    src/tasks/woodcutting/orchard/orchard_receipts_ledger.cpp
    src/tasks/woodcutting/orchard/orchard_runtime.cpp

    # Domain 7: nav（岛屿地图建图/拼接/定位/路径规划与导航会话）
    src/tasks/nav/homography_stitch.cpp
    src/tasks/nav/spherical_stitch.cpp
    src/tasks/nav/spherical_graph.cpp
    src/tasks/nav/spherical_affine.cpp
    src/tasks/nav/spherical_blend.cpp
    src/tasks/nav/spherical_grid.cpp
    src/tasks/nav/flat_grid_stitch.cpp
    src/tasks/nav/island_cache.cpp
    src/tasks/nav/bpp_map_rebuild.cpp
    src/tasks/nav/voxel_detector.cpp
    src/tasks/nav/pose_estimator.cpp
    src/tasks/nav/map_player_locator.cpp
    src/tasks/nav/player_locator.cpp
    src/tasks/nav/player_locator_offscreen.cpp
    src/tasks/nav/player_locator_adaptive.cpp
    src/tasks/nav/route_planner.cpp
    src/tasks/nav/mobile_map_io.cpp
    src/tasks/nav/nav_session.cpp
    src/tasks/nav/coast_navigator.cpp
    src/tasks/nav/map_sweep_calib.cpp
    src/tasks/nav/task_nav_actions.cpp
    src/tasks/nav/camera_control.cpp
    src/tasks/nav/white_line_vision.cpp
    src/tasks/nav/white_line_yaw.cpp
    src/tasks/nav/white_line_navigator.cpp

    # Domain 8: flower（白线自动采花/自动花朵摆阵）
    src/tasks/flower/task_flower_picking.cpp
    src/tasks/flower/flower_placement_geometry.cpp
    src/tasks/flower/flower_placement_inventory.cpp
    src/tasks/flower/flower_placement_runner.cpp
)

target_include_directories(petit_tasks PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)
target_include_directories(petit_tasks SYSTEM PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party
)
target_link_libraries(petit_tasks PUBLIC petit_services petit_blueprint_b0)
# 跨时区补丁解压防陈旧 .o ABI 错配：修改公共头文件结构体布局或四层目标拓扑时递增该宏，强制 Ninja 全量重编。
target_compile_definitions(petit_tasks PUBLIC PETIT_ABI_LAYOUT_REV=2026122202)
if (PETIT_DEBUG_PACKAGE OR CMAKE_BUILD_TYPE STREQUAL "Debug")
    target_compile_definitions(petit_tasks PUBLIC PETIT_DEBUG_LOG=1)
endif()

if (MSVC)
    target_compile_options(petit_tasks PRIVATE /W4 /utf-8)
else()
    target_compile_options(petit_tasks PRIVATE -Wall -Wextra -Wpedantic)
    if (CMAKE_BUILD_TYPE STREQUAL "Release")
        target_compile_options(petit_tasks PRIVATE -O2 -ffunction-sections -fdata-sections)
    endif()
endif()
petit_apply_android_release_lto(petit_tasks)

# 兼容所有既有单测与脚本的历史库名别名（L3 真实目标已收编为 petit_tasks）。
add_library(petit_core ALIAS petit_tasks)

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
    target_link_libraries(petit_agent_inproc PRIVATE petit_tasks)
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
    target_include_directories(test_eat_diagnostics PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests)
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
    target_include_directories(test_stamina_toast_latch PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests)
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
    target_include_directories(test_pond_water_edge PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests)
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
    target_include_directories(test_chop_tile_ai PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests)
    if (NOT MSVC)
        target_compile_options(test_chop_tile_ai PRIVATE -Wall -Wextra -Wpedantic)
    endif()
    if (MINGW)
        target_link_options(test_chop_tile_ai PRIVATE -static-libgcc -static-libstdc++ -static)
    endif()
    add_test(NAME test_chop_tile_ai COMMAND test_chop_tile_ai)
    petit_configure_test_env(test_chop_tile_ai 60)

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

    # 鱼塘白线巡逻与钓鱼优化（失败跳过区、候选审计、水侧锁、碰钩音频、v040 与白线拐角）独立离线单测
    add_executable(test_pond_whiteline_opt
        tests/test_pond_whiteline_opt.cpp
        tests/test_pond_whiteline_opt_p2.cpp
    )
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

    # Wave P2 协作体力耗尽词表与过期拒抛词清理离线单测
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

    # Wave P2 白线拐角直道斜率估计与前向余量离线单测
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

    # Wave P2 分段环塘内岸与贴岸转身规划离线单测
    add_executable(test_pond_inner_bank tests/test_pond_inner_bank.cpp)
    target_link_libraries(test_pond_inner_bank PRIVATE petit_core)
    target_include_directories(test_pond_inner_bank PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests)
    if (NOT MSVC)
        target_compile_options(test_pond_inner_bank PRIVATE -Wall -Wextra -Wpedantic)
    endif()
    if (MINGW)
        target_link_options(test_pond_inner_bank PRIVATE -static-libgcc -static-libstdc++ -static)
    endif()
    add_test(NAME test_pond_inner_bank COMMAND test_pond_inner_bank)
    petit_configure_test_env(test_pond_inner_bank)

    # Wave P2 4.0 自适应抛竿 / 独立准星与鱼塘走廊门控离线单测
    add_executable(test_unit7_cast_and_pond tests/test_unit7_cast_and_pond.cpp)
    target_link_libraries(test_unit7_cast_and_pond PRIVATE petit_core)
    target_include_directories(test_unit7_cast_and_pond PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests)
    if (NOT MSVC)
        target_compile_options(test_unit7_cast_and_pond PRIVATE -Wall -Wextra -Wpedantic)
    endif()
    if (MINGW)
        target_link_options(test_unit7_cast_and_pond PRIVATE -static-libgcc -static-libstdc++ -static)
    endif()
    add_test(NAME test_unit7_cast_and_pond COMMAND test_unit7_cast_and_pond)
    petit_configure_test_env(test_unit7_cast_and_pond)

    # Wave P2 全时段通用白线寻路与滑窗受阻守卫离线单测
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

    # M0 宿主机全现役 8 个非 OCR ONNX 模型分阶段耗时与确定性输出黄金基线测试
    add_executable(test_m0_model_baseline tests/test_m0_model_baseline.cpp)
    target_link_libraries(test_m0_model_baseline PRIVATE petit_core)
    target_include_directories(test_m0_model_baseline PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests)
    if (NOT MSVC)
        target_compile_options(test_m0_model_baseline PRIVATE -Wall -Wextra -Wpedantic)
    endif()
    if (MINGW)
        target_link_options(test_m0_model_baseline PRIVATE -static-libgcc -static-libstdc++ -static)
    endif()
    add_test(NAME test_m0_model_baseline COMMAND test_m0_model_baseline)
    petit_configure_test_env(test_m0_model_baseline 60)

    # M1 L0 独立静态库纯链接与接口回归（仅链接 petit_common，物理保证零向上依赖 petit_core）
    add_executable(test_m1_common_l0 tests/test_m1_common_l0.cpp)
    target_link_libraries(test_m1_common_l0 PRIVATE petit_common)
    target_include_directories(test_m1_common_l0 PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests)
    if (NOT MSVC)
        target_compile_options(test_m1_common_l0 PRIVATE -Wall -Wextra -Wpedantic)
    endif()
    if (MINGW)
        target_link_options(test_m1_common_l0 PRIVATE -static-libgcc -static-libstdc++ -static)
    endif()
    add_test(NAME test_m1_common_l0 COMMAND test_m1_common_l0)
    petit_configure_test_env(test_m1_common_l0)

    # Wave D1 L0 底座去重与 I/O 原语单测（仅链接 petit_common，物理验证 L0 零向上依赖）
    add_executable(test_common_io_dedup tests/test_common_io_dedup.cpp)
    target_link_libraries(test_common_io_dedup PRIVATE petit_common)
    target_include_directories(test_common_io_dedup PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests)
    if (NOT MSVC)
        target_compile_options(test_common_io_dedup PRIVATE -Wall -Wextra -Wpedantic)
    endif()
    if (MINGW)
        target_link_options(test_common_io_dedup PRIVATE -static-libgcc -static-libstdc++ -static)
    endif()
    add_test(NAME test_common_io_dedup COMMAND test_common_io_dedup)
    petit_configure_test_env(test_common_io_dedup 20)

    # M1-A 全量基座单测：common 全模块、resize_area 精度对比、ErrorCode/Result/LogRateLimiter 与 37 Action TASK_RESULT
    add_executable(test_m1_common_base
        tests/test_m1_common_base.cpp
        src/maa_api_dispatch.cpp
        src/maa_agent_adapters.cpp
        src/maa_agent_runtime.cpp
        src/maa_agent_actions.cpp
    )
    target_compile_definitions(test_m1_common_base PRIVATE PETIT_INPROC_AGENT_STATIC=1)
    target_link_libraries(test_m1_common_base PRIVATE petit_core)
    target_include_directories(test_m1_common_base PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests)
    if (NOT MSVC)
        target_compile_options(test_m1_common_base PRIVATE -Wall -Wextra -Wpedantic)
    endif()
    if (MINGW)
        target_link_options(test_m1_common_base PRIVATE -static-libgcc -static-libstdc++ -static)
    endif()
    add_test(NAME test_m1_common_base COMMAND test_m1_common_base)
    petit_configure_test_env(test_m1_common_base 60)

    # M2 L1 感知缓存与单一真源词表单测（仅链接 petit_perception，物理验证 L1 零向上依赖）
    add_executable(test_m2_perception_cache tests/test_m2_perception_cache.cpp)
    target_link_libraries(test_m2_perception_cache PRIVATE petit_perception)
    target_include_directories(test_m2_perception_cache PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests)
    if (NOT MSVC)
        target_compile_options(test_m2_perception_cache PRIVATE -Wall -Wextra -Wpedantic)
    endif()
    if (MINGW)
        target_link_options(test_m2_perception_cache PRIVATE -static-libgcc -static-libstdc++ -static)
    endif()
    add_test(NAME test_m2_perception_cache COMMAND test_m2_perception_cache)
    petit_configure_test_env(test_m2_perception_cache 30)

    # M2 L1 统一模型推理引擎、算子等价性、懒加载/空闲释放与 NNAPI 自检回退/熔断单测（仅链接 petit_perception）
    add_executable(test_m2_perception_engine tests/test_m2_perception_engine.cpp)
    target_link_libraries(test_m2_perception_engine PRIVATE petit_perception)
    target_include_directories(test_m2_perception_engine PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests)
    if (NOT MSVC)
        target_compile_options(test_m2_perception_engine PRIVATE -Wall -Wextra -Wpedantic)
    endif()
    if (MINGW)
        target_link_options(test_m2_perception_engine PRIVATE -static-libgcc -static-libstdc++ -static)
    endif()
    add_test(NAME test_m2_perception_engine COMMAND test_m2_perception_engine)
    petit_configure_test_env(test_m2_perception_engine 60)

    # M3-A L2 统一服务与 GuardPolicy / GuardArbiter / 对话 / 弹窗断网守卫 / 手机菜单离线单测（仅链接 petit_services，物理验证零向上依赖）
    add_executable(test_m3_services tests/test_m3_services.cpp)
    target_link_libraries(test_m3_services PRIVATE petit_services)
    target_include_directories(test_m3_services PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests)
    if (NOT MSVC)
        target_compile_options(test_m3_services PRIVATE -Wall -Wextra -Wpedantic)
    endif()
    if (MINGW)
        target_link_options(test_m3_services PRIVATE -static-libgcc -static-libstdc++ -static)
    endif()
    add_test(NAME test_m3_services COMMAND test_m3_services)
    petit_configure_test_env(test_m3_services 30)

    # M3-A L2 工具识别管理与统一进食策略服务离线单测（仅链接 petit_services，物理验证零向上依赖）
    add_executable(test_m3_tools_and_eat tests/test_m3_tools_and_eat.cpp)
    target_link_libraries(test_m3_tools_and_eat PRIVATE petit_services)
    target_include_directories(test_m3_tools_and_eat PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests)
    if (NOT MSVC)
        target_compile_options(test_m3_tools_and_eat PRIVATE -Wall -Wextra -Wpedantic)
    endif()
    if (MINGW)
        target_link_options(test_m3_tools_and_eat PRIVATE -static-libgcc -static-libstdc++ -static)
    endif()
    add_test(NAME test_m3_tools_and_eat COMMAND test_m3_tools_and_eat)
    petit_configure_test_env(test_m3_tools_and_eat 30)

    # M5 L0 37 任务静态描述符表与 TASK_RESULT domain/maturity 透传单测（仅链接 petit_common）
    add_executable(test_m5_task_descriptor tests/test_m5_task_descriptor.cpp)
    target_link_libraries(test_m5_task_descriptor PRIVATE petit_common)
    target_include_directories(test_m5_task_descriptor PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests)
    if (NOT MSVC)
        target_compile_options(test_m5_task_descriptor PRIVATE -Wall -Wextra -Wpedantic)
    endif()
    if (MINGW)
        target_link_options(test_m5_task_descriptor PRIVATE -static-libgcc -static-libstdc++ -static)
    endif()
    add_test(NAME test_m5_task_descriptor COMMAND test_m5_task_descriptor)
    petit_configure_test_env(test_m5_task_descriptor 30)

    # L0 统一低延迟触控调度层专项单测（仅链接 petit_common，验证零上层依赖与 bench21 流重置防吞）
    add_executable(test_touch_scheduler tests/test_touch_scheduler.cpp)
    target_link_libraries(test_touch_scheduler PRIVATE petit_common)
    target_include_directories(test_touch_scheduler PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests)
    if (NOT MSVC)
        target_compile_options(test_touch_scheduler PRIVATE -Wall -Wextra -Wpedantic)
    endif()
    if (MINGW)
        target_link_options(test_touch_scheduler PRIVATE -static-libgcc -static-libstdc++ -static)
    endif()
    add_test(NAME test_touch_scheduler COMMAND test_touch_scheduler)
    petit_configure_test_env(test_touch_scheduler 30)

    # Wave P1 L0/L1 繁简文本归一化与多语言词表单测（仅链接 petit_perception，物理验证零向上依赖）
    add_executable(test_zh_text tests/test_zh_text.cpp)
    target_link_libraries(test_zh_text PRIVATE petit_perception)
    target_include_directories(test_zh_text PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests)
    if (NOT MSVC)
        target_compile_options(test_zh_text PRIVATE -Wall -Wextra -Wpedantic)
    endif()
    if (MINGW)
        target_link_options(test_zh_text PRIVATE -static-libgcc -static-libstdc++ -static)
    endif()
    add_test(NAME test_zh_text COMMAND test_zh_text)
    petit_configure_test_env(test_zh_text 20)

    # Wave P1 L1 低视角倒走砍树 5 类分割模型与 ModelRegistry 集成单测（仅链接 petit_perception）
    add_executable(test_chop_viewgen_ai tests/test_chop_viewgen_ai.cpp)
    target_link_libraries(test_chop_viewgen_ai PRIVATE petit_perception)
    target_include_directories(test_chop_viewgen_ai PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests)
    if (NOT MSVC)
        target_compile_options(test_chop_viewgen_ai PRIVATE -Wall -Wextra -Wpedantic)
    endif()
    if (MINGW)
        target_link_options(test_chop_viewgen_ai PRIVATE -static-libgcc -static-libstdc++ -static)
    endif()
    add_test(NAME test_chop_viewgen_ai COMMAND test_chop_viewgen_ai)
    petit_configure_test_env(test_chop_viewgen_ai 40)

    # Wave P1 L1 节拍音频/谱面追踪/曲目卡/碰钩声/展牌与种花视觉离线单测（仅链接 petit_perception）
    add_executable(test_rhythm_audio tests/test_rhythm_audio.cpp)
    target_link_libraries(test_rhythm_audio PRIVATE petit_perception)
    target_include_directories(test_rhythm_audio PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests)
    if (NOT MSVC)
        target_compile_options(test_rhythm_audio PRIVATE -Wall -Wextra -Wpedantic)
    endif()
    if (MINGW)
        target_link_options(test_rhythm_audio PRIVATE -static-libgcc -static-libstdc++ -static)
    endif()
    add_test(NAME test_rhythm_audio COMMAND test_rhythm_audio)
    petit_configure_test_env(test_rhythm_audio 40)

    # ---- Wave P3 新增离线单测目标 ----
    # #789 格连每日渔获自动勾选（硬禁区、零PII账号、单格保留、物种/堆叠核对）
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

    # 便携厨具放置/收起与自动体力食物补给单测
    add_executable(test_portable_stamina_resupply tests/test_portable_stamina_resupply.cpp)
    target_link_libraries(test_portable_stamina_resupply PRIVATE petit_core)
    target_include_directories(test_portable_stamina_resupply PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests)
    if (NOT MSVC)
        target_compile_options(test_portable_stamina_resupply PRIVATE -Wall -Wextra -Wpedantic)
    endif()
    if (MINGW)
        target_link_options(test_portable_stamina_resupply PRIVATE -static-libgcc -static-libstdc++ -static)
    endif()
    add_test(NAME test_portable_stamina_resupply COMMAND test_portable_stamina_resupply)
    petit_configure_test_env(test_portable_stamina_resupply)

    # S8 Astra Low 批处理 C++ 专项（NAV-13/02-10/02-11/02-14/02-25/02-33/VIS-01/#836）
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

    # S8 自动复位友呼好友列表分页、切页重试与挚友置顶偏移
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

    # S8 自动进食奇迹料理自动确认与瀑布岸壁好友弹窗防误判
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

    # Unit 4 #1031/#1099/#421 策略元数据、收获单调时间戳、空会话复位与拾取统计指标
    add_executable(test_unit4_stats_metrics tests/test_unit4_stats_metrics.cpp)
    target_link_libraries(test_unit4_stats_metrics PRIVATE petit_core)
    target_include_directories(test_unit4_stats_metrics PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src ${CMAKE_CURRENT_SOURCE_DIR}/tests)
    if (NOT MSVC)
        target_compile_options(test_unit4_stats_metrics PRIVATE -Wall -Wextra -Wpedantic)
    endif()
    if (MINGW)
        target_link_options(test_unit4_stats_metrics PRIVATE -static-libgcc -static-libstdc++ -static)
    endif()
    add_test(NAME test_unit4_stats_metrics COMMAND test_unit4_stats_metrics)
    petit_configure_test_env(test_unit4_stats_metrics)

    # Unit 8 白线侧向平移、闭环转向、重连状态清理与路尽头亚像素边界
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

    # Unit 9 林区地图选树、禁行标注、分段导航、逐棵核对木材到账与按账号日账本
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

    # Unit 13A 自动花朵摆阵（.npy 资源加载 / 网格与预览识别 / 几何与断点恢复 / 动作护栏）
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

    # 白线自动采花（配置解析、原地侧向角度与拐角转镜几何）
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

    # Unit A6 #1195/#1266 自动打开流星（双模板 WTA+NMS / OCR 复核 / 背包满阻断 / 全流程）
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

    # Unit C4 #992 星空街市循环节奏挑战（参数校验 / 展牌视觉搜索与回扫 / OCR 状态机 / 结算闭环）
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
endif()
