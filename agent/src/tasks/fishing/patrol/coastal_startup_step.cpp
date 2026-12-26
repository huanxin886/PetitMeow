#include "coastal_session.hpp"

#include <algorithm>
#include <cmath>
#include <string>

#include "petit/nav/start_point_navigator.hpp"

namespace petit::patrol_internal {

TickFlow CoastalPatrolSession::run_startup_and_side_lock(CoastalTickState& ts) {
    const ImageView fv = ts.fv;
    const double now = ts.now;
    const bool walked_prev_tick = ts.walked_prev_tick;
    auto& scene = ts.scene;
    const OceanSegmentResult& ocean = ts.scene.ocean;
    const Image& pier_mask = ts.scene.pier_mask_small;
    auto& steer_ocean_mask = ts.steer_ocean_mask;
    auto& steer_mask_view = ts.steer_mask_view;
    auto& s3_dec = ts.s3_dec;
    auto& deep_ahead_water_ratio = ts.deep_ahead_water_ratio;
    auto& out_of_zone = ts.out_of_zone;

    if (!startup_coast_checked) {
        startup_coast_checked = true;
        bool confirmed_friend_home_cue =
            cfg.enable_visit_unstuck && has_top_home_return_visual_cue(fv, *ctx.mapper);
        if (confirmed_friend_home_cue && ctx.ocr != nullptr) {
            const Rect home_lbl_roi = detail::map_720(*ctx.mapper, 660.0, 56.0, 140.0, 46.0);
            const auto ocr_hits = ctx.ocr->recognize(fv, home_lbl_roi);
            std::string joined;
            for (const auto& item : ocr_hits) {
                joined += item.text;
            }
            // 仅当顶部图标下方文字实测含「回家」时才判定为好友星球，避免误点本岛「沐雪季/活动中心」。
            if (joined.find("回家") == std::string::npos) {
                confirmed_friend_home_cue = false;
                detail::emit_info(ctx, "顶部金门色块未通过 OCR「回家」复核（识别=" +
                                           (joined.empty() ? std::string("<空>") : joined) +
                                           "），判定为本岛活动图标并跳过误返航");
            }
        }
        if (confirmed_friend_home_cue &&
            !ctx.should_stop() && ctx.clock->now_s() < deadline) {
            const auto vr = try_coastal_visit_reset("开局检测到滞留好友星球，自动返航本岛并固定出港",
                                                    /*reset_no_catch_after=*/false);
            if (vr == CoastalVisitResetOutcome::RecoveredToCoast) {
                lost_coast_streak = 0;
                unknown_side_scan_fails = 0;
                stall_ticks = 0;
                pier_bypass_cooldown_until = ctx.clock->now_s() + 10.0;
                prev_frame = {};
                return TickFlow::ContinueTick;
            }
            if (vr == CoastalVisitResetOutcome::GoalReached || vr == CoastalVisitResetOutcome::Stopped) {
                return TickFlow::BreakLoop;
            }
        }
        const bool startup_on_inland_grass_or_snow =
            !scene.on_tidal_flat && scene.tidal_ratio < 0.12 && scene.beach_sand_ratio < 0.18 &&
            scene.raw_deep_ocean_ratio < 0.05 && scene.ocean.ocean_ratio < 0.10 &&
            (scene.inland_grass_ratio >= 0.24 || scene.inland_snow_ratio >= 0.24);
        if (cfg.enable_visit_unstuck && startup_on_inland_grass_or_snow && !ctx.should_stop() &&
            ctx.clock->now_s() < deadline) {
            const auto vr =
                try_coastal_visit_reset("开局草地/雪地占比超限自动回码头复位", /*reset_no_catch_after=*/false);
            if (vr == CoastalVisitResetOutcome::RecoveredToCoast) {
                lost_coast_streak = 0;
                unknown_side_scan_fails = 0;
                stall_ticks = 0;
                prev_frame = {};
                return TickFlow::ContinueTick;
            }
            if (vr == CoastalVisitResetOutcome::GoalReached || vr == CoastalVisitResetOutcome::Stopped) {
                return TickFlow::BreakLoop;
            }
        }
        const PierObstacleState startup_pier = analyze_pier_obstacle(scene.pier_mask_small.view());
        detail::emit_info(
            ctx, "开局出生点探针: oc=" + std::to_string(static_cast<int>(scene.ocean.ocean_ratio * 100.0)) +
                     "% deep=" + std::to_string(static_cast<int>(scene.raw_deep_ocean_ratio * 100.0)) +
                     "% sand=" + std::to_string(static_cast<int>(scene.beach_sand_ratio * 100.0)) +
                     "% pier=" + std::to_string(static_cast<int>(scene.pier_ratio * 100.0)) +
                     "% under=" + std::to_string(startup_pier.under_feet_px) +
                     " near=" + std::to_string(startup_pier.near_feet_px) +
                     " grass=" + std::to_string(static_cast<int>(scene.inland_grass_ratio * 100.0)) +
                     "% snow=" + std::to_string(static_cast<int>(scene.inland_snow_ratio * 100.0)) + "%");
        const bool startup_dock_facing_bridge =
            scene.ocean.ocean_ratio < 0.14 &&
            scene.raw_deep_ocean_ratio < 0.11 &&
            (scene.pier_ratio >= 0.12 || startup_pier.near_feet_px >= 2500 ||
             startup_pier.under_feet_px >= 1200);
        const bool startup_dock_facing_sea =
            (scene.ocean.ocean_ratio >= 0.14 || scene.raw_deep_ocean_ratio >= 0.11) &&
            (scene.pier_ratio >= 0.16 ||
             (startup_pier.under_feet_px >= 3500 && startup_pier.near_feet_px >= 7000));
        const bool startup_on_home_dock =
            !startup_on_inland_grass_or_snow &&
            !confirmed_friend_home_cue &&
            (startup_dock_facing_bridge || startup_dock_facing_sea);
        if (startup_on_home_dock && eff_patrol_minutes >= 0.10 &&
            !ctx.should_stop() && (deadline - ctx.clock->now_s()) >= 12.0) {
            detail::emit_info(ctx, startup_dock_facing_sea && !startup_dock_facing_bridge
                                       ? "开局检测到位于本岛标准大码头出生点（面向大海），先转镜对准角色背后并执行固定出港动作……"
                                       : "开局检测到位于本岛标准大码头出生点（已对准码头桥），执行固定出港动作直抵海岸线……");
            DockExitToCoastConfig dock_cfg{};
            dock_cfg.align_camera_behind_spawn = true;
            dock_cfg.force_turn_180_to_bridge = startup_dock_facing_sea && !startup_dock_facing_bridge;
            const auto dock_res = navigate_out_of_dock_to_coast(ctx, stick, dock_cfg);
            if (ctx.should_stop()) {
                return TickFlow::BreakLoop;
            }
            if (dock_res.final_side != OceanSide::None &&
                (dock_res.reached_coast || !dock_res.final_pier_detected)) {
                side = dock_res.final_side;
                last_known_side = side;
                coast_patrol_use_map_nav = false;
                coastal_tracker.reset(side);
                lost_coast_streak = 0;
                unknown_side_scan_fails = 0;
                stall_ticks = 0;
                pier_bypass_cooldown_until = ctx.clock->now_s() + 10.0;
                pier_post_uturn_grace_until = ctx.clock->now_s() + 6.0;
                prev_frame = {};
                if (nav.active()) nav_trk.reset(ctx.clock->now_s());
                detail::emit_info(ctx, std::string("本岛码头固定出港完成：海面在") + coastal_side_cn(side) +
                                           "，直接进入贴岸巡海");
                return TickFlow::ContinueTick;
            }
            // 出港动作已位移 20s+，严禁沿用出港前旧帧 ts.scene 继续执行本拍（否则会拿 24s 前码头旧帧触发误绕桥），
            // 无论是否当场锁岸均须立即结束本拍并重采新鲜帧。
            side = OceanSide::None;
            coastal_tracker.reset(side);
            lost_coast_streak = 0;
            unknown_side_scan_fails = 0;
            stall_ticks = 0;
            pier_bypass_cooldown_until = ctx.clock->now_s() + 6.0;
            prev_frame = {};
            if (nav.active()) nav_trk.reset(ctx.clock->now_s());
            return TickFlow::ContinueTick;
        }
        double startup_ocean_ratio = ocean.ocean_ratio;
        if (startup_ocean_ratio >= 0.06 && startup_onnx_coast_conflicts_with_land(fv, scene, ctx.mapper)) {
            detail::emit_info(ctx, "开局模型海面与同帧草地证据冲突，不直接锁岸");
            startup_ocean_ratio = 0.0;
        }
        auto scan_startup_coast = [&](bool raised) {
            return scan_360_in_place(ctx, stick, nav, deadline, raised, side, coast_track_offset, seg_ai,
                                     /*require_turn=*/false, /*deep_confirm_min=*/0.025, nullptr,
                                     /*max_sweep_s=*/0.0, /*force_scan_sign=*/0.0, /*startup_land_veto=*/true);
        };
        bool ran_auto_nav = false;
        bool arrived_via_nav = false;
        if (eff_auto_nav_to_coast && startup_ocean_ratio < 0.06 && !ctx.should_stop() &&
            (deadline - ctx.clock->now_s()) >= 20.0) {
            detail::emit_info(ctx, "开局当前朝向未见海面，先快速原地 360°（含平视）扫海确认是否已在海边……");
            if (scan_startup_coast(/*raised=*/false) ||
                (!ctx.should_stop() && (deadline - ctx.clock->now_s()) >= 12.0 &&
                 scan_startup_coast(/*raised=*/true))) {
                arrived_via_nav = true;
                startup_ocean_ratio = 0.12;
                coast_patrol_use_map_nav = false;
                coastal_tracker.reset(side);
                detail::emit_info(ctx, std::string("开局 360° 扫海确认已在海边：海面在") + coastal_side_cn(side) +
                                           "，直接开始巡海（不开地图）");
                prev_frame = {};
                return TickFlow::ContinueTick;
            }
        }
        if (should_run_startup_map_nav_block(
                arrived_via_nav, startup_skipped_map_attach, use_map_enabled, cfg.effective_map_nav_to_start())) {
            const double rem_s = std::max(0.0, deadline - ctx.clock->now_s());
            const double cfg_timeout_s = std::clamp(cfg.map_nav_timeout_s, 15.0, 600.0);
            const double coast_timeout_s = std::min(cfg_timeout_s, std::max(1.5, rem_s * 0.85));
            if (eff_use_cached_map && eff_patrol_minutes >= 0.10) {
                (void)ensure_island_map_ready(
                    ctx, nav, "coastal_fishing", nav_opt, /*require_valid_ocean=*/true, &auto_map_init_tried);
            }
            if (nav.active()) {
                if (const auto sp = nav::find_task_start_point(nav.overrides(), "coastal_fishing");
                    sp.has_value() && eff_patrol_minutes >= 0.10) {
                    ran_auto_nav = true;
                    const nav::TileCoord goal_tile{
                        static_cast<int>(std::floor(sp->x)),
                        static_cast<int>(std::floor(sp->y)),
                    };
                    detail::emit_info(ctx, "开局启用地图寻路前往已标定海钓开始点(" +
                                               std::to_string(goal_tile.gx) + "," +
                                               std::to_string(goal_tile.gy) + ")……");
                    arrived_via_nav = nav::navigate_session_to_tile(
                        nav, ctx, stick, goal_tile, coast_timeout_s, /*arrival_radius_tiles=*/2.0);
                    detail::emit_info(ctx, arrived_via_nav
                                               ? "已抵达海钓开始点，立即停止地图寻路并交由当前寻路模式运行"
                                               : "地图寻路前往海钓开始点未完全到位，继续按当前模式尝试巡海");
                    reset_after_pitch_relock(4);
                    last_map_nav_coast_t = last_pitch_t;
                    side = OceanSide::None;
                }
            }
            if (!ran_auto_nav && eff_auto_nav_to_coast && startup_ocean_ratio < 0.06) {
                const bool use_offline_nav = (nav.active() && eff_patrol_minutes >= 0.10);
                if (use_offline_nav || (!nav.active() && eff_patrol_minutes >= 0.50)) {
                    ran_auto_nav = true;
                    detail::emit_info(ctx, use_offline_nav
                                               ? "开局未检测到海面，先使用离线地图自动寻路前往海边……"
                                               : "开局未检测到海面且无地图缓存，先按大地图朝向自动前往海边……");
                    const auto cn = nav.navigate_to_coast(
                        ctx, stick, coast_timeout_s,
                        /*allow_uncached_map_fallback=*/(!use_offline_nav || eff_patrol_minutes >= 0.50));
                    arrived_via_nav = cn.arrived;
                    detail::emit_info(ctx, cn.arrived ? "已抵达海岸，立即停止地图寻路并切回纯视觉+ONNX 巡海算法"
                                                      : ("自动前往海边未完全抵达，继续巡海：" + cn.message));
                    reset_after_pitch_relock(4);
                    last_map_nav_coast_t = last_pitch_t;
                    side = OceanSide::None;
                }
            }
            if (ran_auto_nav && !ctx.should_stop() && ctx.clock->now_s() < deadline) {
                if (auto post_cap = ctx.frames->capture(); post_cap.ok() && !post_cap.value.empty()) {
                    startup_ocean_ratio =
                        seg_frame(post_cap.value.view())
                            .ocean.ocean_ratio;
                }
            }
        }
        if (arrived_via_nav || startup_ocean_ratio >= 0.06) {
            const bool keep_map_patrol = (cfg.nav_mode == "map_patrol") && nav.active();
            if (coast_patrol_use_map_nav && !arrived_via_nav && !keep_map_patrol) {
                detail::emit_info(ctx, "开局已处于海岸视野，停止地图寻路并直接使用纯视觉算法巡海");
            }
            coast_patrol_use_map_nav = keep_map_patrol;
            // 未勾选「不在海边时优先自动寻路到海边」子配置且非地图巡逻时，彻底锁定本局不再开图；
            // 勾选了该子配置时，常规海岸巡海同样零开图，仅在中途真迷失内陆时按需触发紧急返海并在连败后熔断。
            if (!keep_map_patrol && !eff_auto_nav_to_coast) {
                map_nav_disabled = true;
            }
        }
        const bool skip_short_nav_startup =
            use_map_enabled && nav.active() && eff_auto_nav_to_coast && (eff_patrol_minutes < 0.10);
        if (!ctx.should_stop() && !skip_short_nav_startup &&
            startup_ocean_ratio < 0.06 && (deadline - ctx.clock->now_s() >= 3.5)) {
            bool locked = false;
            if (ran_auto_nav) {
                // 地图寻路刚结束且接近海边时，只做一次平视远海确认，不再在内陆做两次 360° 瞎转。
                detail::emit_info(ctx, "地图寻路后微调平视确认海岸方向……");
                locked = scan_startup_coast(/*raised=*/true);
            } else {
                // 真机极性：-dy 抬头望远，+dy 压回俯视。仅非高占比草/雪内陆时先试 1 拍轻抬头确认是否浅滩绿海/低俯角假丢海，
                // 命中直接跳过 360° 干转；纯草/雪内陆直接走水平 360° 扫海，避免多余俯仰拉镜。
                bool light_peek_locked = false;
                petit::coastal::FalseLostSeaRecheckInput startup_recheck_in{};
                startup_recheck_in.raw_deep_ocean_ratio = scene.raw_deep_ocean_ratio;
                startup_recheck_in.ocean_ratio = scene.ocean.ocean_ratio;
                startup_recheck_in.on_tidal_flat = scene.on_tidal_flat;
                startup_recheck_in.inland_grass_ratio = scene.inland_grass_ratio;
                startup_recheck_in.inland_snow_ratio = scene.inland_snow_ratio;
                if (petit::coastal::should_recheck_false_lost_sea(startup_recheck_in) &&
                    !ctx.should_stop() && ctx.clock->now_s() < deadline) {
                    const bool up_ok = stick.drag_camera(0.0, -135.0, 5, 0.014, false);
                    if (up_ok) {
                        ctx.clock->sleep_s(0.12);
                    }
                    if (up_ok && !ctx.should_stop() && ctx.clock->now_s() < deadline) {
                        if (auto peek_cap = ctx.frames->capture(); peek_cap.ok() && !peek_cap.value.empty()) {
                            const ImageView pfv = peek_cap.value.view();
                            const CoastalSceneSegment psc = seg_frame(pfv);
                            petit::coastal::FalseLostSeaRecheckInput recheck_in{};
                            recheck_in.raw_deep_ocean_ratio = psc.raw_deep_ocean_ratio;
                            recheck_in.ocean_ratio = psc.ocean.ocean_ratio;
                            recheck_in.on_tidal_flat = psc.on_tidal_flat;
                            recheck_in.inland_grass_ratio = psc.inland_grass_ratio;
                            recheck_in.inland_snow_ratio = psc.inland_snow_ratio;
                            OceanSide confirmed_side = OceanSide::None;
                            if (!psc.ocean.mask_small.empty()) {
                                recheck_in.horizon_ocean_ratio =
                                    ahead_horizon_ocean_ratio(psc.ocean.mask_small.view());
                                confirmed_side = detect_ocean_side(psc.ocean.mask_small.view());
                                if (confirmed_side == OceanSide::None) {
                                    const CoastlineAnalysis pca = analyze_coastline(
                                        psc.ocean.mask_small.view(), side, coast_track_offset);
                                    recheck_in.horizon_ocean_ratio =
                                        std::max(recheck_in.horizon_ocean_ratio, pca.horizon_ocean_ratio);
                                    recheck_in.ocean_ratio = std::max(recheck_in.ocean_ratio, pca.ocean_ratio);
                                    if (pca.side != OceanSide::None) {
                                        confirmed_side = pca.side;
                                    }
                                }
                            }
                            if (confirmed_side == OceanSide::None && !psc.raw_deep_mask_small.empty()) {
                                confirmed_side = detect_ocean_side(psc.raw_deep_mask_small.view());
                            }
                            if (petit::coastal::false_lost_sea_confirmed_sea(recheck_in) &&
                                confirmed_side != OceanSide::None &&
                                !startup_onnx_coast_conflicts_with_land(pfv, psc, ctx.mapper)) {
                                // 受 TopDownPitchGuard 净抬升上限约束回压（单次最多保留 65px 净抬升，后续自动补压回俯视）。
                                const double return_press =
                                    pitch_guard.compute_return_press_px(135.0, 70.0, ctx.clock->now_s());
                                (void)stick.drag_camera(0.0, return_press, 4, 0.014, false);
                                side = confirmed_side;
                                locked = true;
                                light_peek_locked = true;
                                coast_patrol_use_map_nav = false;
                                coastal_tracker.reset(side);
                                prev_frame = {};
                                detail::emit_info(
                                    ctx,
                                    std::string("开局轻抬头确认前方海面（跳过 360° 扫海），海面在") +
                                        coastal_side_cn(side) + "，直接切回纯视觉贴岸巡海");
                            } else {
                                (void)stick.drag_camera(0.0, 135.0, 5, 0.014, false);
                            }
                        } else {
                            (void)stick.drag_camera(0.0, 135.0, 5, 0.014, false);
                        }
                    } else if (up_ok) {
                        (void)stick.drag_camera(0.0, 135.0, 5, 0.014, false);
                    }
                }
                if (!light_peek_locked) {
                    detail::emit_info(ctx, "开局视野未见海面，执行原地 360° 扫海定位海岸……");
                    locked = scan_startup_coast(/*raised=*/false);
                    // R69：干沙滩紧邻/背对小码头被挡住视线时，不要原地死转 48s！
                    // 先沿干沙滩（避开草地一侧）走 2.0s 走出码头遮挡（见海即停），再决定是否抬头扫海。
                    if (!locked && !ctx.should_stop() && ctx.clock->now_s() < deadline) {
                        if (auto sand_cap = ctx.frames->capture(); sand_cap.ok() && !sand_cap.value.empty()) {
                            const ImageView sfv = sand_cap.value.view();
                            const CoastalSceneSegment ssc = seg_frame(sfv);
                            const PierObstacleState s_pier = analyze_pier_obstacle(ssc.pier_mask_small.view());
                            if (ssc.beach_sand_ratio >= 0.20 || s_pier.total_px >= 2000) {
                                detail::emit_info(ctx, "开局位于干沙滩/木码头旁，沿沙滩快走 2.0s 走出遮挡寻海……");
                                const auto wr = walk_coastal_guarded(
                                    ctx, stick, nav, -VirtualJoystick::kPi * 0.5, 2.0, OceanSide::None,
                                    coast_track_offset, /*stop_on_ocean=*/true, /*stop_on_front_ocean=*/true,
                                    /*stop_on_shore_lane=*/false, /*stop_if_ocean_lost=*/false,
                                    /*min_ocean_ratio=*/0.04, /*step_s=*/0.12, /*stall_confirm_ticks=*/3,
                                    nullptr, /*stop_on_pier=*/false, seg_ai, false, 0.95,
                                    /*stop_on_inland_terrain=*/true, /*blind_bridge_terrain_guard=*/false);
                                if (wr == GuardWalkStatus::Ocean && !ctx.should_stop()) {
                                    if (auto oc_cap = ctx.frames->capture(); oc_cap.ok() && !oc_cap.value.empty()) {
                                        const CoastalSceneSegment osc = seg_frame(oc_cap.value.view());
                                        const OceanSide found_s = detect_ocean_side(osc.ocean.mask_small.view());
                                        if (found_s != OceanSide::None) {
                                            side = found_s;
                                            locked = true;
                                        }
                                    }
                                }
                                if (!locked && !ctx.should_stop() && ctx.clock->now_s() < deadline) {
                                    locked = scan_startup_coast(/*raised=*/false);
                                }
                            }
                        }
                    }
                    if (!locked && !ctx.should_stop() && ctx.clock->now_s() < deadline) {
                        detail::emit_info(ctx, "常规视角未见海面，抬头分级 360° 扫海定位远海……");
                        locked = scan_startup_coast(/*raised=*/true);
                    }
                }
            }
            if (locked) {
                coast_patrol_use_map_nav = false;
                coastal_tracker.reset(side);
                detail::emit_info(ctx, std::string("开局 360° 扫海锁定海岸：海面在") + coastal_side_cn(side) +
                                           "，切回纯视觉+ONNX 贴岸巡海");
            } else if ((!cfg.patrol_only || cfg.enable_visit_unstuck) && !ctx.should_stop()) {
                if (ctx.clock->now_s() >= deadline) {
                    return TickFlow::BreakLoop;
                }
                if (try_lost_coast_backoff_rescan(/*startup_land_veto=*/true)) {
                    return TickFlow::ContinueTick;
                }
                // R52：地图寻路或后退重扫后必须抓当前最新帧判定草地/雪地占比，严禁复用寻路前旧帧 scene 导致身处绿草内陆仍漏触 VisitUnstuck。
                double cur_grass = scene.inland_grass_ratio;
                double cur_snow = scene.inland_snow_ratio;
                double cur_tidal = scene.tidal_ratio;
                double cur_sand = scene.beach_sand_ratio;
                double cur_ocean = scene.ocean.ocean_ratio;
                double cur_deep = scene.raw_deep_ocean_ratio;
                bool cur_on_tidal = scene.on_tidal_flat;
                if (auto fresh_cap = ctx.frames->capture(); fresh_cap.ok() && !fresh_cap.value.empty()) {
                    const CoastalSceneSegment fresh_sc = seg_frame(fresh_cap.value.view());
                    cur_grass = fresh_sc.inland_grass_ratio;
                    cur_snow = fresh_sc.inland_snow_ratio;
                    cur_tidal = fresh_sc.tidal_ratio;
                    cur_sand = fresh_sc.beach_sand_ratio;
                    cur_ocean = fresh_sc.ocean.ocean_ratio;
                    cur_deep = fresh_sc.raw_deep_ocean_ratio;
                    cur_on_tidal = fresh_sc.on_tidal_flat;
                }
                const bool cur_inland_confirmed = should_trigger_startup_coast_visit_reset(
                    cfg.enable_visit_unstuck, cur_on_tidal, cur_tidal, cur_ocean, cur_deep,
                    cur_grass, cur_snow, cur_sand);
                if (cur_inland_confirmed) {
                    const auto vr = try_coastal_visit_reset("开局未检测到海岸", /*reset_no_catch_after=*/false);
                    if (vr == CoastalVisitResetOutcome::RecoveredToCoast) {
                        return TickFlow::ContinueTick;
                    }
                    if (vr == CoastalVisitResetOutcome::GoalReached || vr == CoastalVisitResetOutcome::Stopped) {
                        return TickFlow::BreakLoop;
                    }
                    if (vr == CoastalVisitResetOutcome::RecoveryFailed) {
                        abort_with_error(&fv, "VISIT_RECOVERY_FAILED", "visit_recovery_failed",
                                         "开局寻岸失败且拜访回家复位未能完成，海岸巡逻安全停止");
                        return TickFlow::BreakLoop;
                    }
                    if (vr == CoastalVisitResetOutcome::CoastNotFoundAfterReset) {
                        abort_with_error(&fv, "COAST_SEARCH_FAILED", "coast_search_failed",
                                         "开局拜访回家复位后仍未找到海岸，海岸巡逻安全停止");
                        return TickFlow::BreakLoop;
                    }
                }
                // 未开启拜访脱卡且仍有充足剩余时长时，记录明确寻岸失败中断归因（#571）。
                if (eff_patrol_minutes >= 0.10 && ctx.clock->now_s() < deadline) {
                    abort_with_error(&fv, "COAST_SEARCH_FAILED", "coast_search_failed",
                                     "开局附近未检测到海岸，海岸巡逻安全停止");
                    return TickFlow::BreakLoop;
                }
            }
            prev_frame = {};
            if (nav.active()) nav_trk.reset(ctx.clock->now_s());
            return TickFlow::ContinueTick;
        }
        if (ran_auto_nav) {
            return TickFlow::ContinueTick;
        }
    }

    // 近海白浪扩展 + 手机 HUD 遮罩，统一交由 CoastalContourTracker::step_from_scene 零重复 ONNX 推理产出 S3 贴岸决策。
    ts.steer_ocean_mask = Image{};
    if (ocean.ocean_ratio >= 0.03) {
        steer_ocean_mask = extend_ocean_with_surf(fv, ocean.mask_small.view(), pier_mask.view());
    }
    const ImageView raw_steer_view =
        steer_ocean_mask.empty() ? ocean.mask_small.view() : steer_ocean_mask.view();
    ts.steer_mask_hud =
        petit::coastal::CoastalContourTracker::apply_mobile_hud_mask(raw_steer_view, ctx.mapper);
    ts.steer_mask_view = ts.steer_mask_hud.view();

    if (side == OceanSide::None) {
        side = detect_ocean_side(steer_mask_view);
        if (side != OceanSide::None) {
            unknown_side_scan_fails = 0;
            unknown_side_first_lost_t = -1e9;
            last_known_side = side;
            coastal_tracker.reset(side);
            if (coast_patrol_use_map_nav && ocean.ocean_ratio >= 0.06) {
                coast_patrol_use_map_nav = false;
            }
            detail::emit_info(ctx, std::string("锁定海岸方向：海面在") + coastal_side_cn(side));
        } else {
            // 认不出海面方向时绝不能按默认方向继续前进：那等于蒙眼往内陆冲。
            // 先停住按手机窄视角门槛 (0.040) 原地扫海；use_map=true 连续 2 次交由地图返海；
            // use_map=false 连续 >=2 次后执行有界折返探海（最多 2 次），触达上限或超 90s 优雅退出防 >200s 假活空转。
            stick.release_move();
            if (unknown_side_first_lost_t < 0.0) {
                unknown_side_first_lost_t = now;
            }
            if ((now - last_side_scan_t) >= 6.0) {
                last_side_scan_t = now;
                detail::emit_info(ctx, "连续未见海面，原地扫海重新定位海岸……");
                OceanSide probe_side = side;
                if (scan_360_in_place(ctx, stick, nav, deadline, /*raised=*/true, probe_side,
                                      coast_track_offset, seg_ai, /*require_turn=*/false,
                                      /*deep_confirm_min=*/0.040, nullptr, /*max_sweep_s=*/12.0)) {
                    side = probe_side;
                    unknown_side_scan_fails = 0;
                    unknown_side_first_lost_t = -1e9;
                    last_known_side = side;
                    coastal_tracker.reset(side);
                    detail::emit_info(ctx, std::string("扫海重新锁定：海面在") + coastal_side_cn(side));
                } else {
                    ++unknown_side_scan_fails;
                    auto finish_map_nav_coast_loss = [&]() -> TickFlow {
                        if (ctx.clock->now_s() >= deadline) {
                            return TickFlow::BreakLoop;
                        }
                        if (try_lost_coast_backoff_rescan()) {
                            return TickFlow::ContinueTick;
                        }
                        const auto vr =
                            (scene.inland_grass_ratio >= 0.24 || scene.inland_snow_ratio >= 0.24)
                                ? try_coastal_visit_reset("巡逻丢海且扫海与地图返海均失败",
                                                          /*reset_no_catch_after=*/false)
                                : CoastalVisitResetOutcome::Unavailable;
                        if (vr == CoastalVisitResetOutcome::RecoveredToCoast) {
                            return TickFlow::ContinueTick;
                        }
                        if (vr == CoastalVisitResetOutcome::GoalReached ||
                            vr == CoastalVisitResetOutcome::Stopped) {
                            return TickFlow::BreakLoop;
                        }
                        if (vr == CoastalVisitResetOutcome::RecoveryFailed) {
                            abort_with_error(&fv, "VISIT_RECOVERY_FAILED", "visit_recovery_failed",
                                             "巡逻丢海且拜访回家复位失败，海岸巡逻安全停止");
                        } else {
                            abort_with_error(
                                &fv, "COAST_SEARCH_FAILED", "coast_search_failed",
                                (vr == CoastalVisitResetOutcome::CoastNotFoundAfterReset)
                                    ? "巡逻丢海后拜访回家复位仍未找到海岸，海岸巡逻安全停止"
                                    : (std::string("巡逻丢失海岸且扫海与地图返海均失败，海岸巡逻安全停止") +
                                       (visit_reset_used_since_catch ? "（已复位一次）" : "")));
                        }
                        return TickFlow::BreakLoop;
                    };
                    if (unknown_side_scan_fails >= 2 &&
                        run_map_nav_to_coast("连续原地扫海仍未找到海面，启用地图寻路返回海边……",
                                             /*ignore_cooldown=*/true) != MapCoastNavOutcome::NotRun) {
                        if (side != OceanSide::None || !map_nav_disabled) {
                            return TickFlow::ContinueTick;
                        }
                        // 地图返海连续失败并已停用本局地图：若有 VisitUnstuck 额度先尝试一次拜访回家复位续钓，
                        // 无额度或未开启时直接安全收竿止损，避免空转多等一轮扫海。
                        if (!cfg.patrol_only && !ctx.should_stop()) {
                            return finish_map_nav_coast_loss();
                        }
                        return TickFlow::ContinueTick;
                    }
                    if (use_map_enabled && map_nav_disabled && unknown_side_scan_fails >= 2 &&
                        !cfg.patrol_only && !ctx.should_stop()) {
                        return finish_map_nav_coast_loss();
                    }
                    const double lost_elapsed_s = ctx.clock->now_s() - unknown_side_first_lost_t;
                    if (!use_map_enabled &&
                        (unknown_side_scan_fails >= 4 ||
                         (unknown_side_scan_fails >= 2 && lost_elapsed_s >= 90.0))) {
                        if (try_lost_coast_backoff_rescan()) {
                            return TickFlow::ContinueTick;
                        }
                        if (!cfg.patrol_only && !ctx.should_stop() && ctx.clock->now_s() < deadline &&
                            (scene.inland_grass_ratio >= 0.24 || scene.inland_snow_ratio >= 0.24)) {
                            const auto vr = try_coastal_visit_reset(
                                "纯视觉巡逻连续丢海", /*reset_no_catch_after=*/false);
                            if (vr == CoastalVisitResetOutcome::RecoveredToCoast) {
                                return TickFlow::ContinueTick;
                            }
                            if (vr == CoastalVisitResetOutcome::GoalReached ||
                                vr == CoastalVisitResetOutcome::Stopped) {
                                return TickFlow::BreakLoop;
                            }
                            if (vr == CoastalVisitResetOutcome::RecoveryFailed) {
                                abort_with_error(&fv, "VISIT_RECOVERY_FAILED", "visit_recovery_failed",
                                                 "纯视觉巡逻丢海且拜访回家复位失败，海岸巡逻安全停止");
                                return TickFlow::BreakLoop;
                            }
                        }
                        detail::emit_warn(ctx, "纯海岸视觉模式连续 " + std::to_string(unknown_side_scan_fails) +
                                                   " 轮原地扫海与折返探海均未发现海面（失海 " +
                                                   std::to_string(static_cast<int>(std::lround(lost_elapsed_s))) +
                                                   "s），优雅停止巡海防无限空转");
                        abort_with_error(&fv, "COAST_LOST_NO_MAP", "coast_search_failed",
                                         "纯海岸视觉模式连续多轮扫海与折返探海均未发现海面，已安全停止");
                        return TickFlow::BreakLoop;
                    }
                    if (!use_map_enabled && unknown_side_scan_fails >= 2 && !ctx.should_stop()) {
                        const int probe_round = unknown_side_scan_fails - 1; // 1: 180° 折返探海；2: 90° 正交探海
                        const double probe_sign = (last_known_side == OceanSide::Left) ? -1.0 : 1.0;
                        const double probe_yaw_dx = (probe_round == 1) ? (probe_sign * 1600.0) : (probe_sign * 800.0);
                        detail::emit_info(ctx, "纯海岸视觉模式连续扫海未见海面，执行有界折返探海（第 " +
                                                   std::to_string(probe_round) + "/2 次）……");
                        double rem_yaw = probe_yaw_dx;
                        while (std::abs(rem_yaw) >= 12.0 && !ctx.should_stop()) {
                            const double seg = std::clamp(rem_yaw, -215.0, 215.0);
                            if (!stick.drag_camera(seg, 0.0, 4, 0.012, false)) {
                                break;
                            }
                            nav::record_cam_drag_yaw(nav, seg);
                            rem_yaw -= seg;
                            ctx.clock->sleep_s(0.03);
                        }
                        if (ctx.should_stop()) return TickFlow::BreakLoop;
                        const double probe_walk_s = std::min(2.0, std::max(0.0, deadline - ctx.clock->now_s()));
                        if (probe_walk_s > 0.15) {
                            const auto wr = walk_coastal_guarded(
                                ctx, stick, nav, -VirtualJoystick::kPi * 0.5, probe_walk_s,
                                OceanSide::None, coast_track_offset,
                                /*stop_on_ocean=*/true, /*stop_on_front_ocean=*/true,
                                /*stop_on_shore_lane=*/false, /*stop_if_ocean_lost=*/false,
                                0.075, 0.12, 3, nullptr, /*stop_on_pier=*/true, seg_ai,
                                /*require_deep_ocean_stop=*/true);
                            if (wr == GuardWalkStatus::Stopped) return TickFlow::BreakLoop;
                        }
                        if (auto pc = ctx.frames->capture(); pc.ok() && !pc.value.empty()) {
                            const ImageView pfv = pc.value.view();
                            const CoastalSceneSegment psc =
                                seg_frame(pfv);
                            const ImageView p_deep = psc.raw_deep_mask_small.empty()
                                                         ? psc.ocean.mask_small.view()
                                                         : psc.raw_deep_mask_small.view();
                            const Image p_ext = extend_ocean_with_surf(pfv, p_deep, psc.pier_mask_small.view());
                            const Image p_deep_hud =
                                petit::coastal::CoastalContourTracker::apply_mobile_hud_mask(p_deep, ctx.mapper);
                            const Image p_ext_hud =
                                petit::coastal::CoastalContourTracker::apply_mobile_hud_mask(p_ext.view(), ctx.mapper);
                            const ScanLockOceanValidity pv = evaluate_scan_lock_ocean_validity(
                                p_deep_hud.view(), p_ext_hud.view(),
                                psc.raw_deep_ocean_ratio, psc.ocean.ocean_ratio,
                                psc.on_tidal_flat, psc.tidal_ratio,
                                psc.beach_sand_ratio, psc.inland_grass_ratio, psc.inland_snow_ratio,
                                /*deep_confirm_min=*/0.040, /*allow_seg_ratio_boost=*/true);
                            if (pv.valid && pv.confirmed_side != OceanSide::None) {
                                side = pv.confirmed_side;
                                unknown_side_scan_fails = 0;
                                unknown_side_first_lost_t = -1e9;
                                last_known_side = side;
                                coastal_tracker.reset(side);
                                detail::emit_info(ctx, std::string("折返探海重新锁定海岸：海面在") + coastal_side_cn(side));
                                prev_frame = {};
                                if (nav.active()) nav_trk.reset(ctx.clock->now_s());
                                return TickFlow::ContinueTick;
                            }
                        }
                        last_side_scan_t = ctx.clock->now_s() - 3.0;
                    } else {
                        detail::emit_info(ctx, "扫海仍未找到海面，原地等待下一轮");
                    }
                }
            }
            prev_frame = {};
            if (nav.active()) nav_trk.reset(ctx.clock->now_s());
            ctx.clock->sleep_s(0.25);
            return TickFlow::ContinueTick;
        }
    }
    last_known_side = side;
    unknown_side_first_lost_t = -1e9;
    if (coastal_tracker.active_side() != side) {
        coastal_tracker.reset(side);
    }
    petit::coastal::CoastalPatrolContext tracker_ctx{};
    // 复用拍初保存的上一拍步行态（prev_tick_walked 已在拍初清零），确保直道智能疾跑状态机正常推进。
    tracker_ctx.walking = walked_prev_tick;
    tracker_ctx.has_fish_candidate = (!cfg.patrol_only && coastal_fish_confirm_streak > 0);
    tracker_ctx.fish_confirm_streak = coastal_fish_confirm_streak;
    tracker_ctx.pier_seen_ticks = pier_seen_ticks;
    tracker_ctx.stall_ticks = stall_ticks;
    ts.s3_dec =
        coastal_tracker.step_from_scene(scene, steer_mask_view, tracker_ctx, ctx.mapper);
    const CoastlineAnalysis& coast = s3_dec.coast;
    // R37：分离纯深海前向走廊占比 (deep_ahead_water_ratio) 与含浅水/浪花的 coast.ahead_corridor_water_ratio，
    // 涉浅水区照常贴深海碰撞体推进，仅纯深海空气墙迎面封路时收敛向海推角。
    ts.deep_ahead_water_ratio = coast.ahead_corridor_water_ratio;
    if (!scene.raw_deep_mask_small.empty()) {
        const Image deep_mask_hud =
            petit::coastal::CoastalContourTracker::apply_mobile_hud_mask(
                scene.raw_deep_mask_small.view(), ctx.mapper);
        deep_ahead_water_ratio =
            compute_corridor_water_ratio(deep_mask_hud.view(), 496, 784, 160, 372);
    }
    // R47/R70：纯代码地形门控（海水/浅滩/沙滩/草地(雪地)），不额外调用 ONNX 模型增加资源占用：
    // 只要仍在浅滩 (tidal_ratio>=12%)、沙滩 (beach_sand_ratio>=18%) 或深海/浅水即不触发草地/雪地复位；
    // 严禁单帧暗光绿色海葵浅滩闪断直接触发拜访切星球！必须连续 >=6 帧且失海 >=8.0s 才触发。
    if (scene.ocean.ocean_ratio >= 0.10 || scene.raw_deep_ocean_ratio >= 0.08 ||
        scene.on_tidal_flat || scene.tidal_ratio >= 0.15) {
        last_real_ocean_t = now;
        inland_grass_visit_streak = 0;
    }
    const bool grass_or_snow_over_limit =
        !scene.on_tidal_flat && scene.tidal_ratio < 0.12 && scene.beach_sand_ratio < 0.18 &&
        scene.raw_deep_ocean_ratio < 0.05 && scene.ocean.ocean_ratio < 0.10 &&
        (scene.inland_grass_ratio >= 0.24 || scene.inland_snow_ratio >= 0.24);
    inland_grass_visit_streak = grass_or_snow_over_limit ? (inland_grass_visit_streak + 1) : 0;
    const bool sustained_lost_ocean_for_visit = (last_real_ocean_t < -1e8) || ((now - last_real_ocean_t) >= 8.0);
    if (cfg.enable_visit_unstuck && inland_grass_visit_streak >= 6 && sustained_lost_ocean_for_visit &&
        !ctx.should_stop() && ctx.clock->now_s() < deadline) {
        inland_grass_visit_streak = 0;
        detail::emit_info(
            ctx,
            "[PATROL_EVT] visit_unstuck_fire oc=" +
                std::to_string(static_cast<int>(std::lround(scene.ocean.ocean_ratio * 100.0))) +
                "% deep=" + std::to_string(static_cast<int>(std::lround(scene.raw_deep_ocean_ratio * 100.0))) +
                "% tr=" + std::to_string(static_cast<int>(std::lround(scene.tidal_ratio * 100.0))) +
                "% sand=" + std::to_string(static_cast<int>(std::lround(scene.beach_sand_ratio * 100.0))) +
                "% grass=" + std::to_string(static_cast<int>(std::lround(scene.inland_grass_ratio * 100.0))) +
                "% snow=" + std::to_string(static_cast<int>(std::lround(scene.inland_snow_ratio * 100.0))) + "%");
        if (const auto vr = try_coastal_visit_reset("草地/雪地占比超限自动回码头复位", false);
            vr == CoastalVisitResetOutcome::RecoveredToCoast) {
            lost_coast_streak = 0; unknown_side_scan_fails = 0; stall_ticks = 0; prev_frame = {};
            return TickFlow::ContinueTick;
        } else if (vr == CoastalVisitResetOutcome::GoalReached || vr == CoastalVisitResetOutcome::Stopped) {
            return TickFlow::BreakLoop;
        }
    }
    if (now - last_hb_t >= 15.0) {
        last_hb_t = now;
        const int hb_oc_pct = static_cast<int>(std::lround(coast.ocean_ratio * 100.0));
        detail::emit_info(ctx, "巡海推进中（" + std::to_string(static_cast<int>(std::lround(now - start_t))) +
                                   "s｜海面在" + coastal_side_cn(side) + "｜海面视野占比 " +
                                   std::to_string(hb_oc_pct) + "%）：上鱼 " + std::to_string(res.total_catches) +
                                   " / 抛竿 " + std::to_string(res.casts_attempted) +
                                   " / 鱼影 " + std::to_string(res.fish_sighted) +
                                   " / 掉头 " + std::to_string(res.turnarounds) +
                                   " / 绕障成功 " + std::to_string(res.obstacle_bypasses) +
                                   "（尝试 " + std::to_string(res.obstacle_bypass_attempts) + "）" +
                                   (res.footprints_claimed > 0
                                        ? (" / 足迹 " + std::to_string(res.footprints_claimed))
                                        : std::string()));
    }

    // 0. 仅在尚未抵达海岸、仍处于地图返海过渡态时允许地图区域检查；抵达海边后全程使用纯视觉+ONNX 巡海。
    ts.out_of_zone = false;
    if (coast_patrol_use_map_nav && nav.active()) {
        const nav::Pose2D pose = nav.pose();
        out_of_zone = nav.has_zone_constraints("coastal_fishing") &&
                      !nav.is_point_allowed(static_cast<float>(pose.x), static_cast<float>(pose.y), "coastal_fishing");
        if (out_of_zone && !nav_trk.prev_out_of_zone) {
            nav_trk.recovery_cooldown_until = -1e9;
            nav_trk.recovery_stalls = 0;
        }
        nav_trk.prev_out_of_zone = out_of_zone;
        if (out_of_zone && now >= nav_trk.recovery_cooldown_until) {
            if (try_nav_recovery_tick(ts, lost_coast_streak >= 6,
                                      (lost_coast_streak < 6 && bypass_stage == 0), /*flush_yaw_first=*/false)) {
                return TickFlow::ContinueTick;
            }
            const nav::Pose2D post_p = nav.pose();
            out_of_zone = nav.has_zone_constraints("coastal_fishing") &&
                          !nav.is_point_allowed(static_cast<float>(post_p.x), static_cast<float>(post_p.y), "coastal_fishing");
            if (out_of_zone) nav_trk.recovery_cooldown_until = now + 1.0;
        }
    }
    return TickFlow::NextStep;
}

} // namespace petit::patrol_internal
