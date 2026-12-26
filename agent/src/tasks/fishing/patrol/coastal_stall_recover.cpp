#include "coastal_session.hpp"

#include <algorithm>
#include <cmath>
#include <string>

#include "petit/nav/camera_control.hpp"

namespace petit::patrol_internal {

TickFlow CoastalPatrolSession::recover_from_stall(CoastalTickState& ts) {
    const ImageView fv = ts.fv;
    const double now = ts.now;
    const auto& scene = ts.scene;
    const auto& s3_dec = ts.s3_dec;
    const PierObstacleState& pier_state = ts.s3_dec.pier;
    const CoastlineAnalysis& coast = ts.s3_dec.coast;
    const bool pier_cooldown_penetrate = ts.pier_cooldown_penetrate;
    const auto& b3d = ts.b3d;
    const auto& contour_plan = ts.contour_plan;
    auto& commanded_walk = ts.commanded_walk;
    const double walk_angle = ts.walk_angle;
    const double walk_mag = ts.walk_mag;
    auto& nav_did_discrete_step = ts.nav_did_discrete_step;

    // 仅在 HUD 失常、连续停帧（画面零位移）或弹窗视觉线索命中时才触发断网/顶号 OCR 核验，
    // 取消普通地形卡滞期每 4s 无条件 OCR，兼顾陌生暗色弹窗兜底与挂机功耗控制。
    const bool frozen_or_hud_lost =
        (hud_missing_since >= 0.0) ||
        (frozen_frame_streak >= 3) ||
        (stall_ticks >= 3 && last_scene_motion < 1.2 && last_land_mad < 1.2);
    if (const TickFlow net_flow = apply_network_check_flow(net_guard.check_throttled(
            ctx, fv, &stick,
            frozen_or_hud_lost ? 4.0 : 2.0,
            /*require_visual_hint=*/!frozen_or_hud_lost,
            /*unconditional_ocr_interval_s=*/0.0));
        net_flow != TickFlow::NextStep) {
        if (net_flow == TickFlow::ContinueTick) {
            stall_ticks = 0;
            place_warned = false;
        }
        return net_flow;
    }
    const auto rec = recover_from_accidental_dialogue(
        ctx, &stick, 12.0, /*relock_pitch_after=*/true, &fv);
    if (rec.was_blocked) {
        last_dlg_check_t = ctx.clock->now_s();
        last_pitch_t = last_dlg_check_t;
        stall_ticks = 0;
        place_history.clear();
        place_warned = false;
        stall_grace_until = last_dlg_check_t + 2.0;
        prev_frame = {};
        if (nav.active()) nav_trk.reset(last_dlg_check_t);
        return TickFlow::ContinueTick;
    }
    if (ctx.hud_probe != nullptr && ctx.mapper != nullptr &&
        should_try_stall_line_retract(
            cfg.patrol_only,
            ctx.hud_probe->is_idle_hud(fv, *ctx.mapper),
            now, hud_missing_since, last_stall_retract_t)) {
        stick.release_move();
        sync_sprint_rearm_on_stick_drop();
        last_stall_retract_t = ctx.clock->now_s();
        detail::emit_warn(ctx, "卡滞自检发现空闲 HUD 持续消失（疑似误抛鱼线在水中导致左摇杆隐藏），执行安全收线脱困……");
        if (retract_if_line_still_active(ctx, fv, 0.12)) {
            const double after_t = ctx.clock->now_s();
            hud_missing_since = -1.0;
            hud_no_ocean_since = -1.0;
            stall_ticks = 0;
            quick_stall_streak = 0;
            place_history.clear();
            place_warned = false;
            place_reseated_since_progress = false;
            stall_grace_until = after_t + 2.0;
            prev_frame = {};
            if (nav.active()) nav_trk.reset(after_t);
            return TickFlow::ContinueTick;
        }
    }
    if (coast_patrol_use_map_nav && nav.active()) {
        nav_trk.flush_yaw();
        if (!stick.is_multitouch() && commanded_walk) {
            nav::record_kinematic_step(nav, walk_angle, walk_mag, kAccessibilityPushDtS);
        }
    }
    commanded_walk = false;
    if ((walk_time_s - last_stall_walk_s) < 14.0) {
        ++quick_stall_streak;
    } else {
        quick_stall_streak = 0;
    }
    last_stall_walk_s = walk_time_s;

    // 若在浅沙滩/宽滩（纯深海占比 <8%）首次偶发卡滞（且非巨石堆连续卡滞），优先切平视左右扫海找真海面并贴岸；
    // 若已短时连卡（quick_stall_streak >= 1）或正前方有近距巨石，直接跳过扫海走下方 S-curve 掉头，防止撞死在尽头石头上！
    if (scene.raw_deep_ocean_ratio < 0.08 && quick_stall_streak == 0 && close_boulder_sec < 0.3 &&
        (now - last_raised_scan_t) >= 18.0 && (deadline - ctx.clock->now_s()) >= 5.0) {
        stick.release_move();
        detail::emit_info(ctx, "浅滩区域卡滞且深海视野不足，切平视视角左右扫海脱困……");
        const bool require_turn_away = should_require_turn_on_shallow_stall_scan(side);
        const bool raised_ok = scan_360_in_place(ctx, stick, nav, deadline, /*raised=*/true, side,
                                                 coast_track_offset, seg_ai, require_turn_away,
                                                 /*deep_confirm_min=*/0.025);
        last_raised_scan_t = ctx.clock->now_s();
        last_lost_scan_t = last_raised_scan_t;
        low_raw_ocean_ticks = 0;
        place_history.clear();
        place_warned = false;
        stall_ticks = 0;
        stall_grace_until = ctx.clock->now_s() + 2.0;
        prev_frame = {};
        if (ctx.should_stop()) return TickFlow::BreakLoop;
        if (raised_ok) {
            coastal_tracker.reset(side);
            detail::emit_info(ctx, std::string("平视扫海脱困成功，重新锁定海岸：海面在") + coastal_side_cn(side));
            if (nav.active()) nav_trk.reset(ctx.clock->now_s());
            return TickFlow::ContinueTick;
        }
        if (run_map_nav_to_coast("浅滩卡滞平视扫海未见大海，切换地图寻路返回海边……") != MapCoastNavOutcome::NotRun) {
            return TickFlow::ContinueTick;
        }
    }

    // 卡死瞬间前方检测到木码头禁区时优先走绕码头状态机。
    if (use_contour_2d &&
        (s3_dec.pier_in_no_go_zone || pier_state.detected || pier_cooldown_penetrate) &&
        side != OceanSide::None &&
        (now >= pier_bypass_cooldown_until || pier_cooldown_penetrate)) {
        stick.release_move();
        sync_sprint_rearm_on_stick_drop();
        detail::emit_info(ctx, "2D 贴岸绕行木码头受阻（前方像素 " +
                                   std::to_string(pier_state.ahead_px / 1000) + "k），切换内陆绕码头避让");
        const int stall_eff_feet_px = std::max(pier_state.near_feet_px, pier_state.under_feet_px);
        pier_under_feet_streak = 0;
        stop_cruise_timing();
        const bool bypassed = bypass_pier_obstacle(
            ctx, stick, nav, side, coast_track_offset, deadline, stall_eff_feet_px, seg_ai,
            cfg.effective_continuous_sprint(), nullptr, &shot_throttle, &pier_tuning);
        pier_bypass_cooldown_until = ctx.clock->now_s() + (bypassed ? 18.0 : 3.0);
        pier_cooldown_from_failure = !bypassed;
        place_history.clear();
        place_warned = false;
        stall_ticks = 0;
        stall_grace_until = ctx.clock->now_s() + 2.0;
        prev_frame = {};
        if (ctx.should_stop()) return TickFlow::BreakLoop;
        if (bypassed) {
            dock_trap_failures.reset();
            ++res.obstacle_bypasses;
            post_pier_return_until = ctx.clock->now_s() + 14.0;
            if (auto post_cap = ctx.frames->capture(); post_cap.ok()) {
                const CoastalSceneSegment post_sc =
                    seg_frame(post_cap.value.view());
                if (post_sc.raw_deep_ocean_ratio < 0.05) {
                    return_seaward_after_bypass(ctx, stick, nav, side, coast_track_offset, 2.4, seg_ai, 0.0,
                                                /*stop_on_pier=*/true);
                }
            }
            contour_bump_boost_until = ctx.clock->now_s() + 3.5;
            return TickFlow::ContinueTick;
        }
        const int trap_rc = try_escape_trapped_on_dock();
        if (trap_rc == 1) return TickFlow::ContinueTick;
        if (trap_rc == 2) return TickFlow::BreakLoop;
    }

    // 实心死角/峭壁 max_stages==0、正前巨石死角（内陆侧无可走干滩）或短时连卡时不浪费时间轻绕，直接 S-curve 掉头；
    // 开阔海葵浅滩卡滞于深水凹湾时放行 1 阶内陆轻绕（跳过无端 191° 中途折返）。
    const double inland_lane_walkable =
        (side == OceanSide::Left) ? b3d.right_walkable : b3d.left_walkable;
    const bool boulder_deadend_stall =
        b3d.detected ||
        ((now - last_boulder_pressure_t) <= 6.5) ||
        (b3d.area_px_720 >= 22000 && b3d.center_rock >= 0.20 && inland_lane_walkable < 0.18) ||
        (b3d.area_px_720 >= 28000 && b3d.left_walkable < 0.18 && b3d.right_walkable < 0.18 &&
         b3d.v_span >= 36.0);
    const InlandNudgeBudget budget = detail::select_inland_nudge_budget_for_terrain(
        use_contour_2d,
        quick_stall_streak,
        coast.ocean_ratio,
        walk_time_s,
        last_inland_nudge_walk_s,
        coast.ahead_corridor_water_ratio,
        contour_plan.has_value()
            ? std::optional<double>(contour_plan->player_ocean_dist_px)
            : std::nullopt,
        scene.on_tidal_flat,
        boulder_deadend_stall,
        scene.inland_grass_ratio);
    const bool force_turn_quick_stall = ((quick_stall_streak >= 1 || boulder_deadend_stall) && !one_way);
    if (!force_turn_quick_stall && budget.max_stages > 0 && quick_stall_streak == 0 && !ctx.should_stop()) {
        (void)stick.tap_slot("jump_button", 0.04, stick.is_multitouch());
    }
    int cleared = 0;
    // R119 一级脱困（深海直角单向转角滑出，不改变海侧方向、严禁中途错误掉头）：
    // 当角色顶在 90° 深海空气墙转角停滞时，分段向陆侧转镜头约 80°（2×175px，而非旧版 47°），
    // 并关闭 stop_on_front_ocean 避免刚转身即被拐角残余前水秒中断，沿带陆侧偏移方向滑步 0.80s 彻底脱离直角；
    // 仅当 15s 内连续 3 次滑出仍卡死才降级进入后续绕障/掉头。
    if ((ctx.clock->now_s() - last_corner_slide_t) > 15.0) {
        corner_slide_streak = 0;
    }
    // 仅在真正贴近深海/前水转角时才走深海转角一级滑出；
    // 若在宽浅滩/沙滩中部顶到珊瑚礁石（aw<16% 且 fw<8% 且离海>95px），直接交由下方阶梯内陆绕障绕过礁石，
    // 避免连触发 3 次无效滑出耗尽 quick_stall_streak 后被迫中途错误掉头。
    const double deep_ahead_water_ratio = ts.deep_ahead_water_ratio;
    const bool at_water_corner =
        (deep_ahead_water_ratio >= 0.16 ||
         coast.ahead_corridor_water_ratio >= 0.16 ||
         coast.feet_water_ratio >= 0.08 ||
         (contour_plan.has_value() && contour_plan->player_ocean_dist_px <= 95.0));
    const bool can_corner_slide_escape =
        !boulder_deadend_stall && side != OceanSide::None &&
        at_water_corner &&
        corner_slide_streak < 3 &&
        (coast.ocean_ratio >= 0.05 || scene.tidal_ratio >= 0.25) &&
        scene.inland_grass_ratio < 0.35 && !ctx.should_stop();
    if (can_corner_slide_escape) {
        ++corner_slide_streak;
        last_corner_slide_t = ctx.clock->now_s();
        const bool deep_right_angle =
            (deep_ahead_water_ratio >= 0.28 || coast.feet_water_ratio >= 0.16);
        const int turn_segs = deep_right_angle ? 2 : 1;
        const double turn_seg_px =
            (side == OceanSide::Left)
                ? (deep_right_angle ? 175.0 : 210.0)
                : (deep_right_angle ? -175.0 : -210.0);
        stick.release_camera(TouchReleaseReason::SharpTurn);
        stick.release_move(TouchReleaseReason::SharpTurn);
        nav::SegmentedYawConfig yaw_cfg{};
        yaw_cfg.max_seg_px = std::abs(turn_seg_px);
        yaw_cfg.steps = 4;
        yaw_cfg.step_dt_s = 0.015;
        yaw_cfg.inter_seg_wait_s = 0.03;
        yaw_cfg.wait_after_last = false;
        yaw_cfg.release_before = false;
        yaw_cfg.resume_move = false;
        yaw_cfg.stop_on_drag_fail = false;
        yaw_cfg.even_split = true;
        yaw_cfg.min_segments = turn_segs;
        yaw_cfg.max_segments = turn_segs;
        (void)nav::drag_yaw_segmented(
            stick, turn_seg_px * static_cast<double>(turn_segs), yaw_cfg,
            [&]() { return ctx.should_stop(); },
            [&](double w) { ctx.clock->sleep_s(w); },
            [&](double seg_dx, bool ok) {
                if (ok && nav.active()) nav_trk.pending_cam_dx += seg_dx;
            });
        if (!ctx.should_stop()) {
            const double slide_ang = (side == OceanSide::Left)
                                         ? (-VirtualJoystick::kPi * 0.5 + 0.30)
                                         : (-VirtualJoystick::kPi * 0.5 - 0.30);
            const auto sr = walk_coastal_guarded(
                ctx, stick, nav, slide_ang, 0.80, side, coast_track_offset,
                /*stop_on_ocean=*/false, /*stop_on_front_ocean=*/false,
                /*stop_on_shore_lane=*/false, /*stop_if_ocean_lost=*/false,
                0.02, 0.14, 3, nullptr, /*stop_on_pier=*/true, seg_ai, false, 0.90, true, true);
            if (sr != GuardWalkStatus::Stopped && sr != GuardWalkStatus::Stalled) {
                cleared = 1;
                detail::emit_info(ctx, "深海转角一级滑出脱困完成（第 " +
                                           std::to_string(corner_slide_streak) +
                                           "/3 次，保持原方向继续巡海）");
            }
        }
    }
    if (cleared == 0 && !force_turn_quick_stall && budget.max_stages > 0 && side != OceanSide::None) {
        last_inland_nudge_walk_s = walk_time_s;
        ++res.obstacle_bypass_attempts;
        // 开阔沙滩/浅滩上首次卡滞且非巨石死角、非草坪内陆时（例如夕阳/灰木码头未被木色掩码命中，
        // 角色顶在码头护栏/木箱/宽坡道边），放行至多 3 阶渐进内陆绕障（每步仍受草地/雪地硬边界与海面门控保护），
        // 避免 1 阶 0.28s 横移不够绕过宽码头而提前 180° 折返。
        const int eff_max_stages =
            (!boulder_deadend_stall && scene.inland_grass_ratio < 0.12 &&
             coast.ocean_ratio >= 0.08 && quick_stall_streak == 0)
                ? std::max(budget.max_stages, 3)
                : budget.max_stages;
        cleared = try_inland_bypass_with_recovery(
            ctx, stick, nav, side, coast_track_offset,
            eff_max_stages, std::min(budget.min_ocean_ratio, 0.02), seg_ai,
            cfg.effective_continuous_sprint(),
            /*avoid_pier=*/(pier_state.total_px >= 3500 || pier_state.in_no_go_zone));
        // 内陆阶梯绕障受阻时（例如贴靠木桥外侧桥柱，内陆侧即为木桥栏杆/坡道），
        // 若海侧仍有充裕干滩缓冲（>=110px）且未涉水、非巨石死角，先尝试单次受保护海侧微绕，
        // 绕过单根桥柱/路标即可继续巡海，避免在桥边提前 180° 折返。
        if (cleared == 0 && !ctx.should_stop() && !boulder_deadend_stall &&
            coast.feet_water_ratio < 0.05 && coast.ahead_corridor_water_ratio < 0.15 &&
            contour_plan.has_value() && contour_plan->player_ocean_dist_px >= 110.0) {
            const double seaward_ang = (side == OceanSide::Left) ? VirtualJoystick::kPi : 0.0;
            const double back_seaward_ang =
                (side == OceanSide::Left) ? (VirtualJoystick::kPi * 0.75) : (VirtualJoystick::kPi * 0.25);
            const double fwd_ang = -VirtualJoystick::kPi * 0.5;
            const auto r_bs = walk_coastal_guarded(
                ctx, stick, nav, back_seaward_ang, 0.28, side, coast_track_offset,
                /*stop_on_ocean=*/false, /*stop_on_front_ocean=*/true,
                /*stop_on_shore_lane=*/true, /*stop_if_ocean_lost=*/false,
                0.04, 0.10, 3, nullptr, /*stop_on_pier=*/false, seg_ai, false, 0.80);
            if (r_bs != GuardWalkStatus::Stopped) {
                const auto r_sw = walk_coastal_guarded(
                    ctx, stick, nav, seaward_ang, 0.42, side, coast_track_offset,
                    /*stop_on_ocean=*/false, /*stop_on_front_ocean=*/true,
                    /*stop_on_shore_lane=*/true, /*stop_if_ocean_lost=*/false,
                    0.04, 0.10, 3, nullptr, /*stop_on_pier=*/false, seg_ai, false, 0.80);
                if (r_sw == GuardWalkStatus::Done || r_sw == GuardWalkStatus::Ocean) {
                    const auto r_fw = walk_coastal_guarded(
                        ctx, stick, nav, fwd_ang, 0.95, side, coast_track_offset,
                        /*stop_on_ocean=*/true, /*stop_on_front_ocean=*/true,
                        /*stop_on_shore_lane=*/false, /*stop_if_ocean_lost=*/false,
                        0.04, 0.12, 3, nullptr, /*stop_on_pier=*/true, seg_ai, false, 0.85);
                    if (r_fw == GuardWalkStatus::Done) {
                        cleared = 1;
                        PETIT_DBG_LOG(ctx, "[PATROL_EVT] seaward_post_bypass_ok side=" +
                                               std::string(side == OceanSide::Left ? "L" : "R") +
                                               " dist=" +
                                               std::to_string(static_cast<int>(contour_plan->player_ocean_dist_px)) +
                                               "px");
                    }
                }
            }
        }
    }
    if (cleared > 0) {
        ++res.obstacle_bypasses;
        bypass_stage = cleared;
        if (use_contour_2d) {
            contour_bump_boost_until = ctx.clock->now_s() + 3.5;
        }
        nav_trk.recovery_cooldown_until = -1e9;
        detail::emit_info(ctx, "阶梯内陆绕障成功（第 " + std::to_string(cleared) + " 阶），继续巡海");
        nav_did_discrete_step = true;
    } else {
        if (one_way) {
            abort_with_error(nullptr, "ONE_WAY_STALL_BLOCKED", "one_way_stall_blocked",
                             "单程遇阻绕障失败结束");
            return TickFlow::BreakLoop;
        }
        if (budget.max_stages == 0) {
            detail::emit_info(ctx, "当前卡死不满足内陆轻绕预算，直接执行 S-curve 掉头");
        } else {
            detail::emit_warn(ctx, "阶梯绕障受阻，已退回海侧并执行 S-curve 掉头");
        }
        do_turn_around();
        nav_did_discrete_step = true;
    }
    if (cleared > 0) {
        place_history.clear();
        place_warned = false;
        last_place_sample_walk = walk_time_s;
        stall_grace_until = ctx.clock->now_s() + 0.8;
        stall_ticks = 0;
    }
    // 掉头成功时上面已保留最近样本；失败时这里绝不能把 stall 状态一并清空。
    prev_frame = {};
    return TickFlow::NextStep;
}

} // namespace petit::patrol_internal
