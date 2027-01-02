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

# Android Release 专属优化（默认 -Os + -g0 + -fno-rtti + ThinLTO + 隐藏内部符号可见性），
# 热路径库可传 -O3 覆盖；严禁作用于宿主机构建，且保留 C++ 异常支持（不启用 -fno-exceptions）。
function(petit_apply_android_release_lto target_name)
    if (ANDROID AND CMAKE_BUILD_TYPE STREQUAL "Release")
        set(_opt_flag "-Os")
        if (ARGC GREATER 1 AND NOT "${ARGV1}" STREQUAL "")
            set(_opt_flag "${ARGV1}")
        endif()
        target_compile_options("${target_name}" PRIVATE
            ${_opt_flag}
            -g0
            -fno-rtti
            -flto=thin
            -fvisibility=hidden
            -fvisibility-inlines-hidden
        )
    endif()
endfunction()

option(PETIT_BUILD_AGENT_BIN "Build libpetit_agent.so executable linked against MaaAgentServer" ON)
option(PETIT_BUILD_TESTS "Build offline host unit tests" ON)
option(PETIT_DEBUG_PACKAGE "Compile debug-only diagnostic fishing/patrol telemetry (enabled only for debug APK packaging)" OFF)
option(PETIT_ENABLE_SANITIZERS "Enable AddressSanitizer and UndefinedBehaviorSanitizer for Linux/macOS host builds" OFF)
set(MAA_SDK_INCLUDE_DIR "" CACHE PATH "Path to MaaFramework SDK include directory")
set(MAA_SDK_LIB_DIR "" CACHE PATH "Path to directory containing libMaaAgentServer.so")

if (PETIT_ENABLE_SANITIZERS)
    if (ANDROID OR MSVC OR MINGW)
        message(FATAL_ERROR "PETIT_ENABLE_SANITIZERS is only supported on Linux/macOS host GCC/Clang builds (unsupported on Android/MSVC/MinGW)")
    endif()
    if (PETIT_BUILD_AGENT_BIN)
        message(FATAL_ERROR "PETIT_ENABLE_SANITIZERS is for offline host tests only; pass -DPETIT_BUILD_AGENT_BIN=OFF")
    endif()
    message(STATUS "petit_agent: enabling AddressSanitizer + UndefinedBehaviorSanitizer for host targets")
    add_compile_options(
        -fsanitize=address,undefined
        -fno-omit-frame-pointer
        -fno-sanitize-recover=undefined
        -g
    )
    add_link_options(-fsanitize=address,undefined)
endif()

# 轻量 JSON 公共基础库：由 L0 petit_common 与隔离蓝图库 petit_blueprint_b0 共同链接，避免重复编译与 ODR 冲突。
add_library(petit_json_lite STATIC
    src/common/json/json_lite.cpp
)
target_include_directories(petit_json_lite PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)
target_compile_definitions(petit_json_lite PUBLIC PETIT_ABI_LAYOUT_REV=2026122401)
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
    src/common/io/dir_quota.cpp
    src/common/io/npy_reader.cpp
    src/common/text/sha256.cpp
    src/common/text/zh_text.cpp
    src/common/text/intl_lexicon.cpp
    src/common/vision/morphology.cpp
    src/common/vision/connected_components.cpp
    src/common/vision/mask_ops.cpp
    src/common/vision/motion_observability.cpp
    src/common/vision/resize_area.cpp
    src/common/vision/image.cpp
    src/common/vision/image_ops.cpp
    src/common/vision/image_match.cpp
    src/common/vision/png_loader.cpp
    src/common/vision/illuminant.cpp
    src/common/runtime/log.cpp
    src/common/runtime/runtime_env.cpp
    src/common/runtime/telemetry.cpp
    src/common/runtime/telemetry_redact.cpp
    src/common/runtime/coord_mapper.cpp
    src/common/runtime/resource_resolver.cpp
    src/common/runtime/task_profile.cpp
    src/common/runtime/frame_stamp.cpp
    src/common/runtime/cpu_affinity.cpp
    src/common/runtime/model_metrics.cpp
    src/common/runtime/op_tracer.cpp
    src/common/runtime/op_span.cpp
    src/common/input/touch_guard.cpp
)
target_include_directories(petit_common PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)
target_link_libraries(petit_common PUBLIC petit_json_lite)
target_compile_definitions(petit_common PUBLIC PETIT_ABI_LAYOUT_REV=2026122401)
if (PETIT_DEBUG_PACKAGE OR CMAKE_BUILD_TYPE STREQUAL "Debug")
    target_compile_definitions(petit_common PUBLIC PETIT_DEBUG_LOG=1)
endif()
# Android NDK 原生自带 libz；宿主机若检测到 zlib 则优先使用，并以 PUBLIC 传递给 petit_tasks（如 island_cache.cpp），
# 否则由 png_loader 内置 RFC 1950/1951 DEFLATE 解压兜底。
if (ANDROID)
    target_compile_definitions(petit_common PUBLIC PETIT_HAS_ZLIB=1)
    target_link_libraries(petit_common PUBLIC z)
else()
    find_package(ZLIB QUIET)
    if (ZLIB_FOUND)
        target_compile_definitions(petit_common PUBLIC PETIT_HAS_ZLIB=1)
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
petit_apply_android_release_lto(petit_common -O3)

# L1 统一感知静态库（纯只读、零触控）：仅依赖 L0 petit_common，编译期物理隔离上层 petit_services / petit_tasks。
add_library(petit_perception STATIC
    src/perception/lexicon/ui_lexicon.cpp
    src/perception/frame_perception.cpp
    src/perception/frame_motion_gate.cpp
    src/perception/onnx/model_probe.cpp
    src/perception/onnx/model_benchmark.cpp
    src/perception/onnx/ep_policy.cpp
    src/perception/onnx/ops.cpp
    src/perception/onnx/ops_seg.cpp
    src/perception/onnx/fish_fusion.cpp
    src/perception/onnx/model_executor.cpp
    src/perception/onnx/model_registry.cpp
    src/perception/onnx/vision_telemetry_observer.cpp
    src/perception/onnx/ort_cache.cpp
    src/perception/onnx/ort_session.cpp
    src/perception/ncnn_session.cpp
    src/perception/onnx/mobile_exp_models.cpp
    src/perception/onnx/backpack_item_recognizer.cpp
    src/perception/onnx/fish_det_lut.cpp
    src/perception/onnx/coastal_ai.cpp
    src/perception/onnx/coastal_seg_ai.cpp
    src/perception/reticle_tiny_classifier.cpp
    src/perception/hud_icon_tiny_classifier.cpp
    src/perception/onnx/fish_beach_ai.cpp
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
    src/perception/rhythm_free_press.cpp
    src/perception/bobber_vision.cpp
    src/perception/coastal_contour.cpp
    src/perception/beach_vision.cpp
    src/perception/water_vision.cpp
    src/perception/water_tidal_cross_light.cpp
    src/perception/water_tidal_nearshore.cpp
    src/perception/water_beach_synergy.cpp
    src/perception/water_coastal_dispatch.cpp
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
target_compile_definitions(petit_perception PUBLIC PETIT_ABI_LAYOUT_REV=2026122401)
if (MSVC)
    target_compile_options(petit_perception PRIVATE /W4 /utf-8)
else()
    target_compile_options(petit_perception PRIVATE -Wall -Wextra -Wpedantic)
    if (CMAKE_BUILD_TYPE STREQUAL "Release")
        target_compile_options(petit_perception PRIVATE -O2 -ffunction-sections -fdata-sections)
    endif()
endif()
petit_apply_android_release_lto(petit_perception -O3)

# L2 跨任务统一服务静态库（GuardPolicy / GuardArbiter / 对话 / 弹窗与断网守卫 / 手机菜单 / 工具与进食）：
# 仅链 petit_perception + petit_common，从编译与链接期物理锁死零反向依赖 petit_tasks。
add_library(petit_services STATIC
    src/services/dialogue_service.cpp
    src/services/overlay_guard.cpp
    src/services/overlay_network.cpp
    src/services/phone_menu.cpp
    src/services/guard_arbiter.cpp
    src/services/tool_service.cpp
    src/services/tool_probe_ops.cpp
    src/services/eat_service.cpp
    src/services/eat_miracle_modal.cpp
)
target_include_directories(petit_services PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)
target_link_libraries(petit_services PUBLIC petit_perception petit_common)
target_compile_definitions(petit_services PUBLIC PETIT_ABI_LAYOUT_REV=2026122401)
if (MSVC)
    target_compile_options(petit_services PRIVATE /W4 /utf-8)
else()
    target_compile_options(petit_services PRIVATE -Wall -Wextra -Wpedantic)
    if (CMAKE_BUILD_TYPE STREQUAL "Release")
        target_compile_options(petit_services PRIVATE -O2 -ffunction-sections -fdata-sections)
    endif()
endif()
petit_apply_android_release_lto(petit_services)

# 星球蓝图隔离静态库（坐标、只读 BPP/UBLK 快照、3x3 连铺规划与 PetitPlanetBlueprintBuild 动作），保持独立不依赖 petit_tasks。
add_library(petit_blueprint_b0 STATIC
    src/tasks/blueprint/world_grid_transform.cpp
    src/tasks/blueprint/ublk_parser.cpp
    src/tasks/blueprint/blueprint_snapshot.cpp
    src/tasks/blueprint/blueprint_plan_compiler.cpp
    src/tasks/blueprint/task_blueprint_build.cpp
)
target_include_directories(petit_blueprint_b0 PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)
target_link_libraries(petit_blueprint_b0 PUBLIC petit_json_lite petit_common)
target_compile_definitions(petit_blueprint_b0 PUBLIC PETIT_ABI_LAYOUT_REV=2026122401)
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
    src/tasks/lifecycle/recovery_modal_safety.cpp
    src/tasks/lifecycle/recovery_hud_cues.cpp
    src/tasks/lifecycle/recovery_post_home.cpp
    src/tasks/lifecycle/recovery_visit_unstuck.cpp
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
    src/tasks/fishing/core/async_catch_settler.cpp
    src/tasks/fishing/core/fishing_eat_rod.cpp
    src/tasks/fishing/core/fishing_hud_probe.cpp
    src/tasks/fishing/core/fishing_reel_loop.cpp
    src/tasks/fishing/core/fishing_reel_visual.cpp
    src/tasks/fishing/core/fishing_session_common.cpp
    src/tasks/fishing/core/fishing_settle.cpp
    src/tasks/fishing/core/fishing_wait_bite.cpp
    src/tasks/fishing/core/inland_audit_log.cpp
    src/tasks/fishing/aim/fish_trajectory.cpp
    src/tasks/fishing/aim/aim_observe_step.cpp
    src/tasks/fishing/aim/aim_recovery_helpers.cpp
    src/tasks/fishing/aim/aim_verify_step.cpp
    src/tasks/fishing/aim/aim_verify_classic.cpp
    src/tasks/fishing/aim/aim_steer_step.cpp
    src/tasks/fishing/aim/aim_exit_cancel.cpp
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
    src/tasks/fishing/pond/pond_watch_reuse.cpp
    src/tasks/fishing/pond/pond_align_stall.cpp
    src/tasks/fishing/pond/pond_route_resolve.cpp
    src/tasks/fishing/pond/pond_fish_confirm.cpp
    src/tasks/fishing/pond/pond_cast_aim.cpp
    src/tasks/fishing/pond/pond_cast_aim_recovery.cpp
    src/tasks/fishing/pond/pond_reel_post.cpp
    src/tasks/fishing/pond/pond_cruise_step.cpp
    src/tasks/fishing/pond/pond_inner_bank_mask.cpp
    src/tasks/fishing/pond/pond_inner_bank_geom.cpp
    src/tasks/fishing/pond/pond_inner_bank_route.cpp
    src/tasks/fishing/pond/pond_patrol_jump.cpp
    src/tasks/fishing/fixed_fishing_helper.cpp
    src/tasks/fishing/bite_detector.cpp
    src/tasks/fishing/reel_background.cpp
    src/tasks/fishing/redline_detector.cpp
    src/tasks/fishing/cast_adaptive_v2.cpp
    src/tasks/fishing/cast_reticle_v2.cpp
    src/tasks/fishing/cast_calibration.cpp
    src/tasks/fishing/fish_tracker.cpp
    src/tasks/fishing/fishing_funnel.cpp
    src/tasks/fishing/fishing_tuning_profile.cpp
    src/tasks/fishing/fishing_tuning_pond_hot.cpp
    src/tasks/fishing/line_route.cpp
    src/tasks/fishing/line_route_scene.cpp
    src/tasks/fishing/line_route_station.cpp
    src/tasks/fishing/line_route_corridor.cpp
    src/tasks/fishing/line_route_control.cpp
    src/tasks/fishing/line_route_yaw.cpp
    src/tasks/fishing/paving.cpp
    src/tasks/fishing/water_mask_common.cpp
    src/tasks/fishing/pond_water_edge.cpp
    src/tasks/fishing/pond_cast_gate.cpp
    src/tasks/fishing/pond_cast_audit.cpp
    src/tasks/fishing/pond_stall_watchdog.cpp
    src/tasks/fishing/pond_patrol_guard.cpp
    src/tasks/fishing/coastal/coastal_contour_tracker.cpp
    src/tasks/fishing/coastal/coastal_obstacle_avoidance.cpp
    src/tasks/fishing/coastal/large_dock_escape.cpp
    src/tasks/fishing/coastal/pure_yaw_edge_pd.cpp
    src/tasks/fishing/coastal/smooth_turn_servo.cpp
    src/tasks/fishing/coastal/mobile_cast_controller.cpp
    src/tasks/fishing/coastal/coastal_micro_runner.cpp
    src/tasks/fishing/six_pond/six_pond_vision.cpp
    src/tasks/fishing/six_pond/six_pond_calibration.cpp
    src/tasks/fishing/six_pond/six_pond_turbo_cast.cpp
    src/tasks/fishing/six_pond/six_pond_session.cpp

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
    src/tasks/routine/task_daily_friend_chat.cpp
    src/tasks/routine/task_daily_neighbor.cpp
    src/tasks/routine/task_neighbor_pref_scan.cpp
    src/tasks/routine/task_furniture_dyeing.cpp
    src/tasks/routine/glen_sell_dishes.cpp
    src/tasks/routine/footprints_scheduler.cpp
    src/tasks/routine/harvest_catalog.cpp
    src/tasks/routine/harvest_toast_ocr.cpp
    src/tasks/routine/account_uid_reader.cpp
    src/tasks/routine/backpack_grid.cpp
    src/tasks/routine/backpack_numbers.cpp
    src/tasks/routine/task_backpack_scan.cpp

    # Domain 4: craft_shop（做菜/烹饪计划/手工制作/商店采购/格连卖鱼/便携厨具/体力补给）
    src/tasks/craft_shop/task_cook.cpp
    src/tasks/craft_shop/value_cook_plan.cpp
    src/tasks/craft_shop/value_cook_task.cpp
    src/tasks/craft_shop/cooking_vision.cpp
    src/tasks/craft_shop/cooking_slot_vision.cpp
    src/tasks/craft_shop/cooking_skip_controller.cpp
    src/tasks/craft_shop/cooking_plan_inventory.cpp
    src/tasks/craft_shop/cooking_plan_runner.cpp
    src/tasks/craft_shop/cooking_recipe_selector.cpp
    src/tasks/craft_shop/task_cooking_scan_explore.cpp
    src/tasks/craft_shop/task_craft.cpp
    src/tasks/craft_shop/craft_queue_vision.cpp
    src/tasks/craft_shop/task_craft_queue.cpp
    src/tasks/craft_shop/task_shop.cpp
    src/tasks/craft_shop/task_shop_item_scan.cpp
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
    src/tasks/explore/planet_gift.cpp
    src/tasks/explore/task_assist.cpp
    src/tasks/explore/task_assist_single.cpp
    src/tasks/explore/task_rhythm_challenge.cpp
    src/tasks/explore/resident_tracking.cpp
    src/tasks/explore/task_auto_navigate.cpp
    src/tasks/explore/coastal_shoal_planner.cpp
    src/tasks/explore/coastal_pickup_pd_adapter.cpp
    src/tasks/explore/beach_capture_tracker.cpp
    src/tasks/explore/task_patrol_pickup.cpp
    src/tasks/explore/task_custom_sequence_config.cpp
    src/tasks/explore/task_custom_sequence.cpp
    src/tasks/explore/task_music_play.cpp
    src/tasks/explore/explore_auto_sprint.cpp
    src/tasks/explore/movement_steps_common.cpp
    src/tasks/explore/pitch_control.cpp
    src/tasks/explore/eat_diagnostics.cpp
    src/tasks/explore/route_metrics.cpp
    src/tasks/explore/runtime_shot.cpp
    src/tasks/explore/virtual_joystick.cpp

    # Domain 6: woodcutting（白线砍树/低视角倒走/侧向平移/果园选树/长按挥斧/斧头探针）
    src/tasks/woodcutting/task_woodcutting.cpp
    src/tasks/woodcutting/task_woodcut_pickup.cpp
    src/tasks/woodcutting/woodcut_wl_hooks.cpp
    src/tasks/woodcutting/woodcut_wl_startup.cpp
    src/tasks/woodcutting/woodcut_low_angle.cpp
    src/tasks/woodcutting/woodcut_hold.cpp
    src/tasks/woodcutting/woodcutting_vision.cpp
    src/tasks/woodcutting/woodcutting_tuning_profile.cpp
    src/tasks/woodcutting/chop_tile_ai_logic.cpp
    src/tasks/woodcutting/chop_tile_tracker.cpp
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
    src/tasks/nav/flat_grid_crop_hud.cpp
    src/tasks/nav/flat_grid_chunk_rectify.cpp
    src/tasks/nav/flat_grid_keystone.cpp
    src/tasks/nav/flat_grid_match_pair.cpp
    src/tasks/nav/flat_grid_match_9patch.cpp
    src/tasks/nav/flat_grid_shading.cpp
    src/tasks/nav/flat_grid_blend.cpp
    src/tasks/nav/flat_grid_stitch.cpp
    src/tasks/nav/hd_stitch_only.cpp
    src/tasks/nav/island_cache.cpp
    src/tasks/nav/terrain_zones.cpp
    src/tasks/nav/bpp_map_tuning_profile.cpp
    src/tasks/nav/bpp_map_io_parse.cpp
    src/tasks/nav/bpp_map_snapshot_discovery.cpp
    src/tasks/nav/bpp_map_snapshot_sync.cpp
    src/tasks/nav/bpp_map_rasterize.cpp
    src/tasks/nav/bpp_map_fusion.cpp
    src/tasks/nav/bpp_map_chunk_rectify.cpp
    src/tasks/nav/bpp_map_pano_align.cpp
    src/tasks/nav/bpp_map_rebuild.cpp
    src/tasks/nav/voxel_color_morph.cpp
    src/tasks/nav/voxel_tree_fruit.cpp
    src/tasks/nav/voxel_water_cliff.cpp
    src/tasks/nav/voxel_classical_objects.cpp
    src/tasks/nav/voxel_classical_grid.cpp
    src/tasks/nav/voxel_detector.cpp
    src/tasks/nav/pose_estimator.cpp
    src/tasks/nav/map_player_locator.cpp
    src/tasks/nav/player_locator.cpp
    src/tasks/nav/player_locator_offscreen.cpp
    src/tasks/nav/player_locator_adaptive.cpp
    src/tasks/nav/route_planner.cpp
    src/tasks/nav/session_obstacle_overlay.cpp
    src/tasks/nav/dock_departure.cpp
    src/tasks/nav/spot_tour_planner.cpp
    src/tasks/nav/mobile_map_io.cpp
    src/tasks/nav/grid_diff_localizer.cpp
    src/tasks/nav/nav_session.cpp
    src/tasks/nav/coast_navigator.cpp
    src/tasks/nav/start_point_navigator.cpp
    src/tasks/nav/map_sweep_calib.cpp
    src/tasks/nav/nav_bpp_align.cpp
    src/tasks/nav/nav_map_init_action.cpp
    src/tasks/nav/nav_map_update_action.cpp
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

    # Domain 9: blueprint live（L3 移动端实机视觉标定与自动铺装引擎，严格隔离在 petit_tasks 绝不污染 L0 petit_blueprint_b0）
    src/tasks/blueprint/blueprint_live_runner.cpp
)

target_include_directories(petit_tasks PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)
target_include_directories(petit_tasks SYSTEM PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party
)
target_link_libraries(petit_tasks PUBLIC petit_services petit_blueprint_b0)
# 跨时区补丁解压防陈旧 .o ABI 错配：修改公共头文件结构体布局或四层目标拓扑时递增该宏，强制 Ninja 全量重编。
target_compile_definitions(petit_tasks PUBLIC PETIT_ABI_LAYOUT_REV=2026122401)

if (MSVC)
    target_compile_options(petit_tasks PRIVATE /W4 /utf-8)
else()
    target_compile_options(petit_tasks PRIVATE -Wall -Wextra -Wpedantic)
    if (CMAKE_BUILD_TYPE STREQUAL "Release")
        target_compile_options(petit_tasks PRIVATE -O2 -ffunction-sections -fdata-sections)
    endif()
endif()
petit_apply_android_release_lto(petit_tasks)
if (ANDROID AND CMAKE_BUILD_TYPE STREQUAL "Release")
    # 像素级高频数学热路径（拉线张力形态学/背景相位对齐/2D FFT）单独启用 -O3 解锁 ARM64 NEON 自动向量化，
    # 体积增量可忽略且将单帧红线张力检测耗时压缩数倍。
    set_source_files_properties(
        src/tasks/fishing/redline_detector.cpp
        src/tasks/fishing/reel_background.cpp
        src/tasks/nav/homography_stitch.cpp
        PROPERTIES COMPILE_OPTIONS "-O3"
    )
endif()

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
        src/maa_agent_recognitions.cpp
    )
    set_target_properties(petit_agent_inproc PROPERTIES
        OUTPUT_NAME "libpetit_agent_inproc"
        PREFIX ""
        SUFFIX ".so"
        POSITION_INDEPENDENT_CODE ON
    )
    # 仅 Debug 免重装热插拔单独编译版本化 .so 时允许显式去 SONAME，避免 Android Bionic 按旧 SONAME 复用缓存句柄。
    option(PETIT_INPROC_NO_SONAME "Omit DT_SONAME on petit_agent_inproc for Debug hot-swap .so" OFF)
    if (PETIT_INPROC_NO_SONAME)
        set_target_properties(petit_agent_inproc PROPERTIES NO_SONAME ON)
    endif()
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
                -Wl,--strip-all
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
        if (CMAKE_BUILD_TYPE STREQUAL "Release")
            target_compile_options(petit_agent PRIVATE -Os -g0 -fno-rtti)
        endif()
        target_link_options(petit_agent PRIVATE
            -Wl,-z,max-page-size=16384
            -Wl,-rpath,$ORIGIN
            -Wl,--gc-sections
        )
        if (CMAKE_BUILD_TYPE STREQUAL "Release")
            target_link_options(petit_agent PRIVATE
                -Os
                -Wl,--strip-all
            )
        endif()
    endif()
endif()

if (PETIT_BUILD_TESTS)
    enable_testing()
    set(PETIT_AGENT_TEST_SHARDS 16 CACHE STRING "Number of CTest shards for petit_agent_tests")
    get_filename_component(PETIT_REPO_RESOURCE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../resource/resource" ABSOLUTE)
    get_filename_component(PETIT_REPO_RESOURCE_1080P_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../resource/resource_1080p" ABSOLUTE)

    # 宿主机离线单测在 Release（非 Sanitizer）下以 -O1 覆盖 CMake 默认 -O3，加速测试文件编译链接；
    # 核心生产静态库仍保持 -O2，绝不削弱任何断言、数值精度或测试覆盖。
    function(petit_apply_host_test_compile_options target_name)
        if (MSVC)
            target_compile_options("${target_name}" PRIVATE /W4 /utf-8)
        else()
            target_compile_options("${target_name}" PRIVATE -Wall -Wextra -Wpedantic)
            if (NOT ANDROID AND CMAKE_BUILD_TYPE STREQUAL "Release" AND NOT PETIT_ENABLE_SANITIZERS)
                target_compile_options("${target_name}" PRIVATE -O1)
            endif()
        endif()
    endfunction()

    # 宿主机离线单测共享的进程内 Agent 桥接 OBJECT 库（PETIT_INPROC_AGENT_STATIC=1）：
    # 供多个桥接/遥测/缓存/策略单测共同链接，避免 5 个 maa_*.cpp 跨测试目标重复编译。
    add_library(petit_inproc_agent_test_objs OBJECT
        src/maa_api_dispatch.cpp
        src/maa_agent_adapters.cpp
        src/maa_agent_runtime.cpp
        src/maa_agent_actions.cpp
        src/maa_agent_recognitions.cpp
    )
    target_compile_definitions(petit_inproc_agent_test_objs PUBLIC PETIT_INPROC_AGENT_STATIC=1)
    target_link_libraries(petit_inproc_agent_test_objs PUBLIC petit_core)
    petit_apply_host_test_compile_options(petit_inproc_agent_test_objs)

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
        tests/test_map_nav_calibration.cpp
    )
    target_link_libraries(petit_agent_tests PRIVATE petit_core)
    target_include_directories(petit_agent_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests)
    petit_apply_host_test_compile_options(petit_agent_tests)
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
    petit_apply_host_test_compile_options(petit_probe)
    if (MINGW)
        target_link_options(petit_probe PRIVATE -static-libgcc -static-libstdc++ -static)
    endif()

    # 宿主机离线独立 CTest 统一注册函数：自动补齐 tests/ 头文件目录、编译告警、MinGW 静态链接与 CTest 资源环境。
    function(petit_add_host_test target_name)
        cmake_parse_arguments(ARG "" "COST" "SOURCES;LIBS;INCLUDES;DEFINES" ${ARGN})
        if (NOT ARG_SOURCES)
            set(ARG_SOURCES "tests/${target_name}.cpp")
        endif()
        if (NOT ARG_LIBS)
            set(ARG_LIBS petit_core)
        endif()
        add_executable(${target_name} ${ARG_SOURCES})
        target_link_libraries(${target_name} PRIVATE ${ARG_LIBS})
        target_include_directories(${target_name} PRIVATE ${ARG_INCLUDES} ${CMAKE_CURRENT_SOURCE_DIR}/tests)
        if (ARG_DEFINES)
            target_compile_definitions(${target_name} PRIVATE ${ARG_DEFINES})
        endif()
        petit_apply_host_test_compile_options(${target_name})
        if (MINGW)
            target_link_options(${target_name} PRIVATE -static-libgcc -static-libstdc++ -static)
        endif()
        add_test(NAME ${target_name} COMMAND ${target_name})
        if (ARG_COST)
            petit_configure_test_env(${target_name} ${ARG_COST})
        else()
            petit_configure_test_env(${target_name})
        endif()
    endfunction()

    # 星球蓝图 B0 离线隔离 CTest（仅链接 petit_blueprint_b0，零依赖 petit_core 与生产导航）
    petit_add_host_test(test_bp_b0_grid LIBS petit_blueprint_b0)
    petit_add_host_test(test_bp_b0_snapshot LIBS petit_blueprint_b0)
    petit_add_host_test(test_bp_b0_action LIBS petit_blueprint_b0)
    petit_add_host_test(test_bp_ublk_and_plan LIBS petit_blueprint_b0)
    # 星球蓝图 L3 移动端实时自动建设引擎独立离线单测（动态槽位发现/红绿预览/3x3连铺/保存/断点幂等）
    petit_add_host_test(test_bp_live_runner)
    # 运行期 6 类脱敏截图节流发射独立离线单测
    petit_add_host_test(test_runtime_shot)
    # 恒定像素速度转镜、DPI 补偿与抛竿扇区闭环独立离线单测
    petit_add_host_test(test_cast_yaw_calib)
    # P1-3 手工制作与商店批量采购离线独立单测
    petit_add_host_test(test_p1_shop_craft)
    # P1-1 主动 5 连做菜（配置解析、品质/炫彩守卫、5 份拉满、HQ 弹窗、#558 稳定性、奇迹盛宴截图）独立离线单测
    petit_add_host_test(test_p1_autocook)
    # P1-2 FoodBag 防误开熔断与常驻探索防呆独立离线单测
    petit_add_host_test(test_p1_food_explore)
    # 进食停止原因细分诊断独立离线单测
    petit_add_host_test(test_eat_diagnostics)
    # P1-5 络米足迹动态轮询双确认、细分化足迹调度器与 #563 钓鱼漏斗独立离线单测
    petit_add_host_test(test_p1_footprints_and_funnel)
    # P1-4 抛竿稳定化/持久化/RouteRecast、巡海绕码头与安全停自救、触控回执与 Astra 收口独立离线单测
    petit_add_host_test(test_p1_cast_patrol)
    # P1-6 自研导航债（elevation/跳跃代价、NAV-04/08/12/14/15）、#414 光流俯仰控制器与 #385 回家自定义步进独立离线单测
    petit_add_host_test(test_p1_nav_pitch COST 120)
    # P1-7B 日常/辅助 C++ Astra medium 专项修复（02-04/05/08/20/27）独立离线单测
    petit_add_host_test(test_p1_routine_assist_fixes COST 80)
    # Issue #16 钓鱼断线误判「未知渔获」与统一收竿结算器离线独立单测
    petit_add_host_test(test_p1_issue16_line_snap COST 40)
    # 定点钓鱼鱼影模型识别、海钓策略复用与钓后纯镜头水面回正离线独立单测
    petit_add_host_test(test_fixed_fishing_model_and_camera COST 40)
    # 海岸巡逻平滑偏航与前向解耦控制器、假丢海复核、沙滩守护门控与起步防呆独立离线单测
    petit_add_host_test(test_coastal_smooth_yaw)
    # G-10 模型级推理耗时统计（per-model / per-action 分桶、p50/p95、冷启动计数与开关）离线独立单测
    petit_add_host_test(test_model_metrics)
    # 领奖弹窗左侧空白避让、「持有」误触自愈与返回键兜底离线单测
    petit_add_host_test(test_reward_popup_guard COST 30)
    # 独立「自动复位」任务前置校验、原地脱困位移检测与提前中止离线单测
    petit_add_host_test(test_recovery_in_place COST 30)
    # 317 种生物统一收获目录加载与 OCR 归一匹配离线单测
    petit_add_host_test(test_harvest_catalog)
    # S6 公共移动步骤解析、校验与序列化独立离线单测（对齐上游 #744）
    petit_add_host_test(test_movement_steps_common)
    # S7 扩展日常子任务配置与算法离线独立单测
    petit_add_host_test(test_daily_ext COST 40)
    # S7 独立星码拜访与国际化 OCR 词库结构离线独立单测
    petit_add_host_test(test_star_visit_intl COST 40)
    # 进程内 Agent 动态符号派发、46 Action + 3 Recognition 注册/回滚与生命周期离线单测
    petit_add_host_test(test_inproc_agent
        LIBS petit_inproc_agent_test_objs petit_core
    )
    # Astra 09-N 跨框架帧代次透传与旧帧拒绝离线单测
    petit_add_host_test(test_frame_stamp COST 40)
    # 鱼塘贴岸水缘巡逻、出杆可达门控、真静止看门狗与摆头防锁离线独立单测
    petit_add_host_test(test_pond_water_edge COST 40)
    # #739 砍树点 3 类语义分割模型、树冠遮挡半块砖两帧复核与拐角脚下白线锚定离线单测
    petit_add_host_test(test_chop_tile_ai COST 60)
    # 白线砍树长按连续挥斧离线独立单测
    petit_add_host_test(test_woodcut_hold)
    # 拜访失败原因公共词表与客户端版本不一致识别独立离线单测
    petit_add_host_test(test_visit_failure_reasons)
    # 独立自动复位指定星空码拜访与零隐私泄漏离线单测
    petit_add_host_test(test_recovery_star_code)
    # 拾取提示/Toast 物种 OCR 钩子与去重上报离线单测
    petit_add_host_test(test_harvest_toast_ocr)
    # 右下角 UID OCR、严格 9 位截断保护与本地加盐 SHA-256 隐私哈希离线单测
    petit_add_host_test(test_account_uid_reader)
    # 万象收藏生物图鉴同步（翻页触底、断点续扫、指标上报）离线单测
    petit_add_host_test(test_task_album_sync)
    # 常驻探索自动疾跑控制器（#146）与虚拟摇杆外圈驻留协同离线独立单测
    petit_add_host_test(test_explore_auto_sprint)
    # S6 自定义动作序列执行器（MOVE/WAIT/TAP/OCR_TAP、Display #0 防护与 dry_run）独立离线单测
    petit_add_host_test(test_custom_sequence)
    # 鱼塘白线巡逻与钓鱼优化（失败跳过区、候选审计、水侧锁、碰钩音频、v040 与白线拐角）独立离线单测
    petit_add_host_test(test_pond_whiteline_opt SOURCES tests/test_pond_whiteline_opt.cpp tests/test_pond_whiteline_opt_p2.cpp)
    # Wave P2 协作体力耗尽词表与过期拒抛词清理离线单测
    petit_add_host_test(test_coop_stamina COST 40)
    # Wave P2 白线拐角直道斜率估计与前向余量离线单测
    petit_add_host_test(test_pond_line_corner)
    # Wave P2 分段环塘内岸与贴岸转身规划离线单测
    petit_add_host_test(test_pond_inner_bank)
    # Wave P2 4.0 自适应抛竿 / 独立准星与鱼塘走廊门控离线单测
    petit_add_host_test(test_unit7_cast_and_pond)
    # Wave P2 全时段通用白线寻路与滑窗受阻守卫离线单测
    petit_add_host_test(test_white_line_navigator)
    # PR #777 控制帧纯白线跳模、起步偏离/近分支/正交试探及 35° 大角偏斜闭环回正离线单测
    petit_add_host_test(test_white_line_pr777)
    # M0 宿主机全现役 8 个非 OCR ONNX 模型分阶段耗时与确定性输出黄金基线测试
    petit_add_host_test(test_m0_model_baseline COST 60)
    # M1 L0 独立静态库纯链接与接口回归（仅链接 petit_common，物理保证零向上依赖 petit_core）
    petit_add_host_test(test_m1_common_l0 LIBS petit_common)
    # Wave D1 L0 底座去重与 I/O 原语单测（仅链接 petit_common，物理验证 L0 零向上依赖）
    petit_add_host_test(test_common_io_dedup LIBS petit_common COST 20)
    # M1-A 全量基座单测：common 全模块、resize_area 精度对比、ErrorCode/Result/LogRateLimiter 与 37 Action TASK_RESULT
    petit_add_host_test(test_m1_common_base
        LIBS petit_inproc_agent_test_objs petit_core
        COST 60
    )
    # M2 L1 感知缓存与单一真源词表单测（仅链接 petit_perception，物理验证 L1 零向上依赖）
    petit_add_host_test(test_m2_perception_cache LIBS petit_perception COST 30)
    # M2 L1 统一模型推理引擎、算子等价性、懒加载/空闲释放与 XNNPACK/CPU EP 策略单测（仅链接 petit_perception）
    petit_add_host_test(test_m2_perception_engine LIBS petit_perception INCLUDES ${CMAKE_CURRENT_SOURCE_DIR}/src COST 60)
    # M3-A L2 统一服务与 GuardPolicy / GuardArbiter / 对话 / 弹窗断网守卫 / 手机菜单离线单测（仅链接 petit_services，物理验证零向上依赖）
    petit_add_host_test(test_m3_services LIBS petit_services COST 30)
    # M3-A L2 工具识别管理与统一进食策略服务离线单测（仅链接 petit_services，物理验证零向上依赖）
    petit_add_host_test(test_m3_tools_and_eat LIBS petit_services COST 30)
    # Wave D3 L0/L1/L2 统一 ToolService（手机端双段斧/暗树冠圆环/鱼竿多尺度/woodcutting_startup）与 AutoEatService 便携餐食包前置清理离线单测
    petit_add_host_test(test_d3_l0l1l2_services LIBS petit_services COST 30)
    # M5 L0 37 任务静态描述符表与 TASK_RESULT domain/maturity 透传单测（仅链接 petit_common）
    petit_add_host_test(test_m5_task_descriptor LIBS petit_common COST 30)
    # L0 统一低延迟触控调度层专项单测（仅链接 petit_common，验证零上层依赖与 bench21 流重置防吞）
    petit_add_host_test(test_touch_scheduler LIBS petit_common COST 30)
    # Wave P1 L0/L1 繁简文本归一化与多语言词表单测（仅链接 petit_perception，物理验证零向上依赖）
    petit_add_host_test(test_zh_text LIBS petit_perception COST 20)
    # Wave P1 L1 低视角倒走砍树 5 类分割模型与 ModelRegistry 集成单测（仅链接 petit_perception）
    petit_add_host_test(test_chop_viewgen_ai LIBS petit_perception COST 40)
    # Wave P1 L1 节拍音频/谱面追踪/曲目卡/碰钩声/展牌与种花视觉离线单测（仅链接 petit_perception）
    petit_add_host_test(test_rhythm_audio LIBS petit_perception COST 40)
    # ---- Wave P3 新增离线单测目标 ----
    # #789 格连每日渔获自动勾选（硬禁区、零PII账号、单格保留、物种/堆叠核对）
    petit_add_host_test(test_glen_sell)
    # S7 烹饪计划执行器与非 16:9 缩放单测
    petit_add_host_test(test_cooking_plan_runner COST 40)
    # 便携厨具放置/收起与自动体力食物补给单测
    petit_add_host_test(test_portable_stamina_resupply)
    # S8 Astra Low 批处理 C++ 专项（NAV-13/02-10/02-11/02-14/02-25/02-33/VIS-01/#836）
    petit_add_host_test(test_s8_astra_low_cpp)
    # S8 自动复位友呼好友列表分页、切页重试与挚友置顶偏移
    petit_add_host_test(test_recovery_friend_paging)
    # 每日好友聊天（黑白名单全名匹配、卡片聚类、消息/表情按钮与翻页固定/随机发送）
    petit_add_host_test(test_daily_friend_chat)
    petit_add_host_test(test_daily_neighbor)
    # S8 自动进食奇迹料理自动确认与瀑布岸壁好友弹窗防误判
    petit_add_host_test(test_eat_popup_timeout)
    # Unit 4 #1031/#1099/#421 策略元数据、收获单调时间戳、空会话复位与拾取统计指标
    petit_add_host_test(test_unit4_stats_metrics INCLUDES ${CMAKE_CURRENT_SOURCE_DIR}/src)
    # Unit 8 白线侧向平移、闭环转向、重连状态清理与路尽头亚像素边界
    petit_add_host_test(test_woodcut_side_and_yaw INCLUDES ${CMAKE_CURRENT_SOURCE_DIR}/src)
    # Unit 9 林区地图选树、禁行标注、分段导航、逐棵核对木材到账与按账号日账本
    petit_add_host_test(test_woodcut_orchard INCLUDES ${CMAKE_CURRENT_SOURCE_DIR}/src)
    # Unit 13A 自动花朵摆阵（.npy 资源加载 / 网格与预览识别 / 几何与断点恢复 / 动作护栏）
    petit_add_host_test(test_flower_placement INCLUDES ${CMAKE_CURRENT_SOURCE_DIR}/src)
    # 白线自动采花（配置解析、原地侧向角度与拐角转镜几何）
    petit_add_host_test(test_flower_picking)
    # Unit A6 #1195/#1266 自动打开流星（双模板 WTA+NMS / OCR 复核 / 背包满阻断 / 全流程）
    petit_add_host_test(test_open_meteors INCLUDES ${CMAKE_CURRENT_SOURCE_DIR}/src)
    # Unit C4 #992 星空街市循环节奏挑战（参数校验 / 展牌视觉搜索与回扫 / OCR 状态机 / 结算闭环）
    petit_add_host_test(test_rhythm_challenge INCLUDES ${CMAKE_CURRENT_SOURCE_DIR}/src)
    # Phase U1 统一日志上下文、协议发射器收口与敏感参数递归脱敏回归单测
    petit_add_host_test(test_u1_logging_redaction
        LIBS petit_inproc_agent_test_objs petit_core
        INCLUDES ${CMAKE_CURRENT_SOURCE_DIR}/src
        COST 40
    )
    # Phase U2 L0 零堆分配每轮每项操作耗时追踪引擎纯 L0 链接隔离单测（仅链接 petit_common）
    petit_add_host_test(test_u2_op_tracer_l0
        SOURCES tests/test_u2_op_tracer.cpp
        LIBS petit_common
        COST 20
    )
    # Phase U2 操作耗时追踪引擎全量回归单测（含 FishingFunnel、bind_task_metrics 与 run_guarded_action 异常/早退顺序集成）
    petit_add_host_test(test_u2_op_tracer
        SOURCES
            tests/test_u2_op_tracer.cpp
            tests/test_u2_op_tracer_integration.cpp
        LIBS petit_inproc_agent_test_objs petit_core
        COST 40
    )
    # Phase U5 L0 原语补齐（binary_le / checked_math / timing UTC+8 & 日照解析）纯 L0 链接隔离单测
    petit_add_host_test(test_u5_l0_primitives
        SOURCES tests/test_u5_l0_primitives.cpp
        LIBS petit_common
        COST 20
    )
    # Phase U5 轻量组合 TaskServiceBundle、bag_backoff 自动双向同步、通用轮询与模板匹配原语回归单测
    petit_add_host_test(test_u5_common_and_bundle
        INCLUDES ${CMAKE_CURRENT_SOURCE_DIR}/src
        COST 30
    )
    # Phase U6 运行期动态日志级别、跨端 Trace/Span 上下文贯通与 L0 右下角 UID 涂黑规范回归单测
    petit_add_host_test(test_u6_log_trace_uid_mask
        LIBS petit_inproc_agent_test_objs petit_core
        INCLUDES ${CMAKE_CURRENT_SOURCE_DIR}/src
        COST 30
    )
    # Phase U7 统一模型加载层生命周期耗时日志、ModelLoad 遥测、推理保活与真按需懒加载回归单测
    petit_add_host_test(test_u7_model_lifecycle_telemetry
        SOURCES tests/test_u7_model_lifecycle_telemetry.cpp
        COST 35
    )
    # Phase U8 单帧共享感知缓存全铺开、单体模块拆分与轻量 op_span 头文件解耦回归单测
    petit_add_host_test(test_u8_frame_perception_and_split
        SOURCES
            tests/test_u8_frame_perception_and_split.cpp
            tests/test_u8_op_span_standalone.cpp
        COST 35
    )
    # Phase H1 独立热更叠加层（hotfix/resource & hotfix/resource_1080p）与 data_layer_paths 纯 L0 隔离单测
    petit_add_host_test(test_h1_hotfix_resolver
        SOURCES tests/test_h1_hotfix_resolver.cpp
        LIBS petit_common
        COST 15
    )
    # Phase H2 + R2 TaskProfileLoader 深度合并、指纹缓存失效、UiLexicon 并发安全及钓鱼/采花热更新剖面单测
    # （纯 L0/L1 隔离继续由 test_h1_hotfix_resolver / test_m1_common_l0 / test_m2_perception_cache 及 Gate 3.1 物理锁定）
    petit_add_host_test(test_h2_task_profiles
        SOURCES
            tests/test_h2_task_profiles.cpp
            tests/test_h2_task_profiles_p3a.cpp
        INCLUDES ${CMAKE_CURRENT_SOURCE_DIR}/src
        COST 20
    )
    # Phase H3 声明式 Pipeline 3 个薄 CustomRecognition 与 2 个薄 CustomAction 叶子回归单测
    petit_add_host_test(test_h3_pipeline_leaves
        LIBS petit_inproc_agent_test_objs petit_core
        COST 30
    )
    # 鱼塘高吞吐移植 Commit A：统一 TaskProfile 44 项热调参/越界诊断、Lab LUT、圆形摇杆 HUD、pre_fused 白线去重离线单测
    petit_add_host_test(test_pond_commit_a_foundation COST 25)
    # 鱼塘高吞吐移植 Commit B：动态碰钩超时、超时前双帧复检、收线防 9ms 与普通鱼单向锁、热调参拍频离线单测
    petit_add_host_test(test_pond_commit_b_bite_reel COST 25)
    # 鱼塘高吞吐移植 Commit C：瞄准护栏纯函数（R24/R27/R28/Run 78 坐标系隔离/cast_cancel 默认点位）离线单测
    petit_add_host_test(test_aim_r24_guards INCLUDES ${CMAKE_CURRENT_SOURCE_DIR}/src COST 20)
    # 鱼塘高吞吐移植 Commit C：瞄准实线收心、镜头平移重标定、verify2 边缘稳定与热调参端到端离线单测
    petit_add_host_test(test_aim_r24_e2e INCLUDES ${CMAKE_CURRENT_SOURCE_DIR}/src COST 30)
    # 鱼塘高吞吐移植 Commit C：起手红球挽救、零检出 3 段防重按与 Run 78 坐标系隔离离线单测
    petit_add_host_test(test_aim_recovery_p0 INCLUDES ${CMAKE_CURRENT_SOURCE_DIR}/src COST 25)
    # 鱼塘高吞吐移植 Commit C：Run 82 取消前拖入红球取消区状态机离线单测
    petit_add_host_test(test_aim_cancel_r82 INCLUDES ${CMAKE_CURRENT_SOURCE_DIR}/src COST 25)
    # 鱼塘高吞吐移植 Commit D：白线可达带、拐角守卫与水侧法线钳制 P1 离线单测
    petit_add_host_test(test_pond_p1_fixes INCLUDES ${CMAKE_CURRENT_SOURCE_DIR}/src COST 20)
    # 鱼塘高吞吐移植 Commit D：R24 Walk1/2/4/5 与 R28 统一热调参覆写/越界诊断回归单测（Part 1）
    petit_add_host_test(test_pond_r24_opt_part1 INCLUDES ${CMAKE_CURRENT_SOURCE_DIR}/src COST 25)
    # 鱼塘高吞吐移植 Commit D：预转向、限幅自愈、多鱼换鱼与 Run 67-81 复用/ONNX 门控回归单测（Part 2）
    petit_add_host_test(test_pond_r24_opt_part2 INCLUDES ${CMAKE_CURRENT_SOURCE_DIR}/src COST 20)
    # Wave 4A 双排六池自动巡回钓鱼与一键校准（标定表加载校验、路径安全、视觉算子、状态机与停步取消响应）离线单测
    petit_add_host_test(test_six_pond_fishing INCLUDES ${CMAKE_CURRENT_SOURCE_DIR}/src COST 30)
    # BPP 张力控线增强（帧间色相滞回、_redLatched 防抖锁、第2+轮 YellowPreempt 预泄压与普通鱼连点不变量）离线单测
    petit_add_host_test(test_reel_tension_bpp COST 25)
    # BPP P0 二次确认单格动态障碍持久化、3x3 楼梯/桥梁/窄口豁免区与有向步进封禁离线单测
    petit_add_host_test(test_bpp_session_obstacles COST 25)
    # BPP P0 大码头桥面中心线 Dijkstra 脱困、摊位避让、4 格安全围裙禁停/加罚与视觉中心线离线单测
    petit_add_host_test(test_bpp_dock_departure COST 25)
    # BPP P1 SpotTour 加权集合覆盖（1-for-k / 3-for-2 / 小池单点）与有向 2-opt/Or-opt 闭环路径优化离线单测
    petit_add_host_test(test_bpp_spot_tour COST 25)
    # 前台自动收线治本修复（竖屏画面门控）与手动/常驻自动收杆声音识别 + 鱼钩图标增强离线单测
    petit_add_host_test(test_fg_reel_and_bite_audio COST 25)
    # L0-3 EP 策略与 V-01 MaaFramework CPU EP 显式锁定离线单测
    petit_add_host_test(test_ep_policy
        LIBS petit_inproc_agent_test_objs petit_core
        COST 20
    )
    # L0-4 & L1-1 同帧/跨帧 ROI 像素指纹 OCR 短路缓存与 ops.cpp TLS 膨胀复用离线单测
    petit_add_host_test(test_ocr_roi_cache
        LIBS petit_inproc_agent_test_objs petit_core
        COST 20
    )
    # L3-3 ARM64 异构多簇中核能效亲和性纯 L0 隔离离线单测（仅链接 petit_common）
    petit_add_host_test(test_cpu_affinity LIBS petit_common COST 15)
    # 第一性原理三态运动可观测性引擎（雪地/周期砖/孔径退化/冻结锚帧与亚毫秒微基准，纯 L0 隔离单测）
    petit_add_host_test(test_motion_observability LIBS petit_common COST 20)
    # L1-4 零 ORT 纯 C++ 极速两级准星分类器（独立 Eval 一致性、红叉不误判、微基准与 ORT 回退 A/B）单测（仅链接 petit_perception）
    petit_add_host_test(test_reticle_tiny_classifier LIBS petit_perception COST 30)
    # 25 类统一 HUD 与全工具极轻量 INT8 分类器（PyTorch QAT INT8 数值逐类对齐、状态机快照、顶部栏扫描与微基准）单测
    petit_add_host_test(test_hud_icon_tiny_classifier LIBS petit_perception COST 30)
    # L1-2/L1-3 FrameMotionGate 帧间运动门控、静态/直行分割复用与真实 140 帧鱼影初筛召回率验证单测
    petit_add_host_test(test_frame_motion_gate COST 35)
    # Phase 3 全模型统一视觉遥测观测层纯 L1 隔离离线单测（仅链接 petit_perception，物理验证零向上依赖）
    petit_add_host_test(test_vision_telemetry_observer LIBS petit_perception COST 25)
    # Phase 3 NCNN 纯动态 C-API 双轨后端、coastal_unified_seg 五类直通管线与手游极速模型灰度开关离线单测
    petit_add_host_test(test_ncnn_mobile_exp
        LIBS petit_inproc_agent_test_objs petit_core
        COST 25
    )
    # P0 L1 共享背包物品识别器（BPBK v1 原型库、FP16 解包、三头解析、3 连败熔断与 ModelRegistry 集成，仅链 petit_perception）
    petit_add_host_test(test_backpack_item_recognizer LIBS petit_perception COST 40)
    # 赶海全面升级 Commit 1：terrain_zones.bin 只读侧车（PMTZ v1）、双轨真浅滩几何分类器、单侧外海内缩与 208x192 热回退单测
    petit_add_host_test(test_terrain_zones COST 25)
    # 赶海全面升级 Commit 2：PCA 弓字形扫滩、断点续扫、沙滩车道软代价、环岛排序与草地 Dijkstra 归岸单测
    petit_add_host_test(test_coastal_shoal_planner COST 25)
    # 赶海全面升级 Commit 4：赶海五态互斥与 PD 重置、纯 P/PD 禁捡贝壳、靠海/内陆偏置、浅滩解禁、草地迟滞回岸与海钓黄金回归单测
    petit_add_host_test(test_coastal_pickup_pd_state_machine INCLUDES ${CMAKE_CURRENT_SOURCE_DIR}/src COST 25)
    petit_add_host_test(test_beach_capture_tracker COST 25)
    # Upstream 2027-01-01 sync Wave 3C–3F host unit tests
    petit_add_host_test(test_value_cook COST 25)
    petit_add_host_test(test_nav_v2_phase_jump COST 25)
    petit_add_host_test(test_woodcut_pickup_and_recenter COST 25)
    petit_add_host_test(test_benchmark_and_free_press LIBS petit_perception COST 25)
    petit_add_host_test(test_perception_clamp_audit COST 25)
    petit_add_host_test(test_backpack_scan COST 30)
    petit_add_host_test(test_craft_queue COST 30)
    petit_add_host_test(test_shop_item_scan COST 25)
    # Wave 3: 家具染色（#1918）与格连料理逐份扫价预选（#1510）离线单测
    petit_add_host_test(test_furniture_dyeing COST 25)
    petit_add_host_test(test_glen_sell_dishes COST 25)
    # Wave 4: 料理只读扫描（库存/菜谱）与独立菜谱探索离线单测
    petit_add_host_test(test_cooking_scan_explore COST 30)
    # Wave 5: 自动音乐触控演奏与全岛高清「仅拼图」离线单测
    petit_add_host_test(test_music_play COST 25)
    petit_add_host_test(test_hd_stitch_only COST 30)
endif()
