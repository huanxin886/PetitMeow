#include "coastal_session.hpp"

#include <algorithm>
#include <cmath>
#include <string>

namespace petit::patrol_internal {

TickFlow CoastalPatrolSession::run_steer_step(CoastalTickState& ts) {
    const ImageView fv = ts.fv;
    const double now = ts.now;
    const auto& scene = ts.scene;
    const Image& pier_mask = ts.scene.pier_mask_small;
    const auto& steer_mask_view = ts.steer_mask_view;
    const auto& coast = ts.s3_dec.coast;
    const double deep_ahead_water_ratio = ts.deep_ahead_water_ratio;
    const auto& contour_plan = ts.contour_plan;

    if (now >= glide_until && contour_plan.has_value()) {
    const double raw_b = contour_plan->bearing_deg;
    const bool same_sign_ema =
        smoothed_bearing_deg.has_value() && (raw_b * (*smoothed_bearing_deg) > 0.0) &&
        std::abs(raw_b - *smoothed_bearing_deg) <= 50.0;
    const double eff_b = same_sign_ema ? (0.72 * raw_b + 0.28 * (*smoothed_bearing_deg)) : raw_b;
    prev_raw_bearing_deg = raw_b;
    smoothed_bearing_deg = eff_b;
    const auto st = contour_2d_steer_step(side, eff_b, last_steer_input);
    const double abs_b = std::abs(eff_b);
    const double abs_pb = std::abs(contour_plan->preview_bearing_deg);
    const double seaward_bearing = (side == OceanSide::Left) ? (-eff_b) : eff_b;
    const double seaward_preview =
        (side == OceanSide::Left) ? (-contour_plan->preview_bearing_deg) : contour_plan->preview_bearing_deg;
    const bool pure_yaw_patrol_active =
        pier_tuning.pure_yaw_steer_enabled && stick.is_multitouch() && side != OceanSide::None;
    const double raw_ocean_dist_px = contour_plan->player_ocean_dist_px;
    // 浅滩上只要 raw>48px 即测算含连通浪花/浅水的真实水线距；
    // pure_yaw 模式由 PureYawEdgePDController 直接消费 raw_ocean_dist_px，跳过冗余的 BFS+双 EDT+HSV 浪花距离场计算。
    const double guard_ocean_dist_px =
        (!pure_yaw_patrol_active &&
         (raw_ocean_dist_px > 80.0 || (scene.on_tidal_flat && raw_ocean_dist_px > 48.0)))
            ? compute_surf_aware_shore_dist_px(
                  fv, steer_mask_view, pier_mask.view(), ctx.mapper, raw_ocean_dist_px)
            : raw_ocean_dist_px;
    const TidalDeepWallGuardDecision pre_tidal_guard = evaluate_tidal_deep_wall_guard(
        scene.on_tidal_flat, raw_ocean_dist_px, guard_ocean_dist_px, coast.ocean_ratio,
        false, false, side);
    const double eff_water_dist = pre_tidal_guard.effective_water_dist_px;
    // 急弯保护策略，兼顾浅滩防打转与高速疾跑防沿切线甩出沙滩：
    // 1) 非疾跑下维持浅滩/内陆缓弯放宽门槛，避免在珊瑚浅滩原地打转；
    // 2) 高速疾跑中若遇大曲率急弯 (>46°) 或向海侧外拐伴随快速外漂/低海面，短暂松杆退疾跑并转正对准水线，
    //    彻底阻止角色以疾跑惯性沿切线滑上干沙滩丢海。
    // R50：浅滩贴深海巡航时，仅真正深海前墙（deep_ahead_water_ratio >= 0.42）才视为水墙，
    // 浅水走廊不提前触发 pivot，改由行进中连续平滑 slew_camera 吃掉弯道。
    const bool wading_open_tidal =
        stick.is_multitouch() && scene.on_tidal_flat &&
        (coast.ahead_corridor_water_ratio < 0.36 || deep_ahead_water_ratio < 0.42);
    const bool open_inland_bend =
        stick.is_multitouch() && !st.turning_seaward &&
        coast.ahead_corridor_water_ratio < 0.18 && coast.feet_water_ratio < 0.18;
    const double pivot_bearing_thr =
        stick.is_multitouch()
            ? (wading_open_tidal ? 94.0 : 86.0)
            : (wading_open_tidal ? 82.0 : (open_inland_bend ? 76.0 : 54.0));
    const bool same_sign_curve = (eff_b * contour_plan->preview_bearing_deg) > 0.0;
    // 多指贴海侧滑模式：常规弯道（< 82°）全部由行进中连续 slew_camera + 满顶左摇杆吃掉，
    // 仅极端折返急弯（>= 82°）或前方走廊高占比水墙迎面封死才进入 pivot。
    const bool true_sharp_bend =
        stick.is_multitouch()
            ? ((same_sign_curve && abs_b >= 82.0 && abs_pb >= 68.0) ||
               (coast.ahead_corridor_water_ratio >= 0.64 && abs_b >= 78.0))
            : (same_sign_curve &&
               ((!wading_open_tidal && abs_b >= 38.0 && abs_pb >= 38.0) ||
                (seaward_bearing >= 42.0 && seaward_preview >= 34.0 &&
                 (eff_water_dist >= 135.0 || coast.ocean_ratio < 0.14)) ||
                (wading_open_tidal && seaward_bearing >= 48.0 && seaward_preview >= 42.0 &&
                 eff_water_dist >= 180.0)));
    const bool sprint_curve_guard =
        stick.is_multitouch() && sprint_state.last_visual_sprinting && true_sharp_bend;
    // 侧滑防内陆假折返：当视野海面已偏少（oc < 28%）且前方无水墙（aw < 22%）时，
    // 向陆侧大偏角多为浅滩边缘等高线噪声，禁止停步 pivot 断疾跑或继续往陆地甩镜，交由海面闭环拉回。
    const bool suppress_inland_low_ocean_pivot =
        stick.is_multitouch() &&
        !st.turning_seaward &&
        (coast.ocean_ratio < 0.28) &&
        (coast.ahead_corridor_water_ratio < 0.22);
    // R68：纯视角+固定侧顶角模式下彻底禁用常规巡海 force_pivot，杜绝停步原地甩镜打转。
    const bool force_pivot =
        !pure_yaw_patrol_active &&
        !suppress_inland_low_ocean_pivot &&
        (sprint_curve_guard ||
         (st.need_pivot &&
          (!stick.is_multitouch() || abs_b > pivot_bearing_thr ||
           (!wading_open_tidal && abs_b > 76.0 && coast.ahead_corridor_water_ratio >= 0.52))));
        ContourSteerPrecomp precomp{};
        precomp.raw_b = raw_b;
        precomp.eff_b = eff_b;
        precomp.st = st;
        precomp.abs_b = abs_b;
        precomp.abs_pb = abs_pb;
        precomp.seaward_bearing = seaward_bearing;
        precomp.seaward_preview = seaward_preview;
        precomp.raw_ocean_dist_px = raw_ocean_dist_px;
        precomp.guard_ocean_dist_px = guard_ocean_dist_px;
        precomp.pre_tidal_guard = pre_tidal_guard;
        precomp.eff_water_dist = eff_water_dist;
        precomp.wading_open_tidal = wading_open_tidal;
        precomp.sprint_curve_guard = sprint_curve_guard;
        precomp.pure_yaw_patrol_active = pure_yaw_patrol_active;
        precomp.force_pivot = force_pivot;

        const TickFlow steer_flow =
            precomp.force_pivot ? run_contour_pivot_step(ts, precomp) : run_contour_cruise_step(ts, precomp);
        if (steer_flow != TickFlow::NextStep) {
            return steer_flow;
        }
        last_steer_input = precomp.eff_b;
        return TickFlow::NextStep;
    }
    return run_legacy_1d_and_fallback_drive(ts);
}

TickFlow CoastalPatrolSession::run_contour_pivot_step(CoastalTickState& ts, const ContourSteerPrecomp& p) {
    const ImageView fv = ts.fv;
    const double now = ts.now;
    const auto& scene = ts.scene;
    const auto& s3_dec = ts.s3_dec;
    const PierObstacleState& pier_state = ts.s3_dec.pier;
    const CoastlineAnalysis& coast = ts.s3_dec.coast;
    const double deep_ahead_water_ratio = ts.deep_ahead_water_ratio;
    const bool pier_signal_valid = ts.pier_signal_valid;
    const bool feet_on_real_pier = ts.feet_on_real_pier;
    const bool massive_boulder_face = ts.massive_boulder_face;
    const auto& contour_plan = ts.contour_plan;
    auto& commanded_walk = ts.commanded_walk;
    auto& walk_angle = ts.walk_angle;
    auto& walk_mag = ts.walk_mag;
    auto& tick_cam_yaw_dx = ts.tick_cam_yaw_dx;
    const auto& st = p.st;
    const double abs_b = p.abs_b;
    const bool sprint_curve_guard = p.sprint_curve_guard;
    const bool pure_yaw_patrol_active = p.pure_yaw_patrol_active;
    (void)tick_cam_yaw_dx;

    beach_guard_streak = 0;
    prev_raw_ocean_dist_px.reset();
    // 多指高速滚弯（Rolling Pivot）：不因踩水或正常海侧偏角松开左摇杆，
    // 只要无木码头/巨石/深度内陆草地（>=12%）且前方水墙未彻底封死（<72%）、弯角 <96°，
    // 全程保持左摇杆满顶不断触、疾跑不断档，靠高速 slew_camera 顺弯侧滑。
    const bool pier_block_roll =
        pier_signal_valid &&
        (s3_dec.pier_in_no_go_zone || feet_on_real_pier ||
         (pier_state.ahead_px >= 22000 && pier_state.blocking_center));
    const bool boulder_block_roll = (close_boulder_sec >= 0.35) || massive_boulder_face;
    const bool rolling_pivot =
        stick.is_multitouch() &&
        !pier_block_roll && !boulder_block_roll &&
        (turn_in_place_ticks < 8);
    bool roll_spr_fired = false;
    if (rolling_pivot) {
        constexpr double kRollFwd = -VirtualJoystick::kPi * 0.5;
        double roll_offset = 0.0;
        // R65：纯视角转向模式下滚弯同样锁定左摇杆正前 0°，仅由右手镜头转向顺弯，杜绝蟹行打转。
        if (!pure_yaw_patrol_active && side != OceanSide::None) {
            double roll_sea_rad = 0.24;
            if (scene.inland_grass_ratio >= 0.04 || scene.inland_snow_ratio >= 0.06 || coast.ocean_ratio < 0.24) {
                roll_sea_rad = 0.58;
            } else if (deep_ahead_water_ratio < 0.42) {
                roll_sea_rad = 0.46;
            }
            roll_offset = (side == OceanSide::Left) ? -roll_sea_rad : roll_sea_rad;
        }
        const double roll_angle = kRollFwd + roll_offset;
        CruiseControlOptions roll_opts{};
        roll_opts.enforce_outer_ring = true;
        roll_opts.min_outer_ratio =
            cfg.effective_continuous_sprint() ? kSprintMinOuterRatio : VirtualJoystick::kMinOuterRingRatio;
        roll_opts.sprint_requested = cfg.effective_continuous_sprint();
        stick.set_motion_intent("coastal_cruise");
        if (observed_cruise([&]() { return stick.drive_cruise(roll_angle, 1.0, roll_opts); })) {
            commanded_walk = true;
            walk_angle = roll_angle;
            walk_mag = 1.0;
            bool roll_vis_spr = false;
            const bool allow_roll_sprint =
                !route_recast.active() && stall_ticks == 0 && coastal_fish_confirm_streak == 0 &&
                coast.ahead_corridor_water_ratio < 0.78;
            update_continuous_sprint(fv, allow_roll_sprint, /*pier_early_warning_now=*/false,
                                     roll_vis_spr, roll_spr_fired);
        }
    } else {
        stick.set_motion_intent("sharp_turn_pivot");
        if (!stick.is_multitouch()) {
            stick.release_camera(TouchReleaseReason::SharpTurn);
        }
        stick.release_move(TouchReleaseReason::SharpTurn);
        sync_sprint_rearm_on_stick_drop();
        commanded_walk = false;
    }
    double pivot_dx = 0.0;
    if (st.dx != 0) {
        const double pivot_gain = sprint_curve_guard ? 0.92 : 0.90;
        const double pivot_cap =
            stick.is_multitouch()
                ? (rolling_pivot ? std::clamp(abs_b * 0.82, 44.0, 72.0)
                                 : std::clamp(abs_b * 0.90, 52.0, 96.0))
                : 210.0;
        double req_pivot_dx = std::clamp(std::round(static_cast<double>(st.dx) * pivot_gain), -pivot_cap, pivot_cap);
        // 反号回摆阻尼：若与上一拍转向反号且间隔在 2.8s 内，衰减步幅 0.55x 防止 ±60° 过冲乒乓。
        const int req_sign = (req_pivot_dx > 0.0) ? 1 : -1;
        if (last_pivot_sign != 0 && req_sign != last_pivot_sign && (now - last_pivot_t) <= 2.8) {
            req_pivot_dx = std::round(req_pivot_dx * 0.55);
        }
        // R45：前方正对大片深海/水墙时（aw>=38% 或 deep_ahead>=30%），严禁因切线角跨越 ±180°
        // 出现负号（如 +115° -> -141°）把 turning_seaward 置真而向深海反拉 -112px 造成反号乒乓！
        const bool hard_ahead_water_wall =
            (coast.ahead_corridor_water_ratio >= 0.38 || deep_ahead_water_ratio >= 0.30);
        const bool inland_terrain_seen =
            (scene.inland_grass_ratio >= 0.10 || scene.inland_snow_ratio >= 0.18);
        if (stick.is_multitouch() && side != OceanSide::None && hard_ahead_water_wall &&
            !inland_terrain_seen) {
            const double away_sign = (side == OceanSide::Left) ? 1.0 : -1.0;
            const double wall_turn_cap = (coast.ocean_ratio < 0.25) ? 28.0 : 34.0;
            if (req_pivot_dx * away_sign <= 0.0) {
                req_pivot_dx = away_sign * 30.0;
            } else {
                req_pivot_dx = std::clamp(req_pivot_dx, -wall_turn_cap, wall_turn_cap);
            }
        } else if (!st.turning_seaward) {
            if (stick.is_multitouch() && side != OceanSide::None) {
                const bool has_ahead_water_wall =
                    (coast.ahead_corridor_water_ratio >= 0.25 || deep_ahead_water_ratio >= 0.20);
                if (has_ahead_water_wall && !inland_terrain_seen) {
                    const double wall_turn_cap = (coast.ocean_ratio < 0.25) ? 36.0 : 44.0;
                    req_pivot_dx = std::clamp(req_pivot_dx, -wall_turn_cap, wall_turn_cap);
                } else if (inland_terrain_seen && coast.ocean_ratio < 0.34) {
                    req_pivot_dx = (side == OceanSide::Left) ? -42.0 : 42.0;
                } else {
                    req_pivot_dx = 0.0;
                }
            } else if (inland_terrain_seen && coast.ocean_ratio < 0.25) {
                req_pivot_dx = 0.0;
            } else if (coast.ocean_ratio < 0.20) {
                req_pivot_dx = std::clamp(req_pivot_dx, -14.0, 14.0);
            } else if (coast.ocean_ratio < 0.30 || scene.inland_grass_ratio >= 0.08 ||
                       scene.inland_snow_ratio >= 0.10) {
                req_pivot_dx = std::clamp(req_pivot_dx, -24.0, 24.0);
            } else if (coast.ahead_corridor_water_ratio < 0.38 &&
                       std::abs(turn_in_place_yaw_accum_dx) >= 180.0) {
                req_pivot_dx = std::clamp(req_pivot_dx, -32.0, 32.0);
            }
        }
        if (stick.is_multitouch()) {
            if (roll_spr_fired) {
                // 滚弯本拍刚触发右屏疾跑点按，跳过同拍右屏转镜拖拽以消除三指触控抢占。
            } else {
                CameraSlewConfig pivot_slew_cfg{};
                pivot_slew_cfg.max_yaw_rate_px720_s = rolling_pivot ? 780.0 : 1020.0;
                pivot_slew_cfg.max_yaw_accel_px720_s2 = 4200.0;
                const auto slew = stick.slew_camera(req_pivot_dx, 0.0, /*keep_contact_held=*/true, pivot_slew_cfg);
                if (slew.ok && std::abs(slew.applied_dx_720) > 0.5) {
                    pivot_dx = slew.applied_dx_720;
                    if (nav.active()) nav_trk.pending_cam_dx += pivot_dx;
                }
            }
        } else if (stick.drag_camera(req_pivot_dx, 0.0, 4, 0.014, false)) {
            pivot_dx = req_pivot_dx;
            if (nav.active()) nav_trk.pending_cam_dx += pivot_dx;
        }
    }
    ++turn_in_place_ticks;
    turn_in_place_yaw_accum_dx += pivot_dx;
    if (std::abs(pivot_dx) >= 10.0) {
        const int cur_sign = (pivot_dx > 0.0) ? 1 : -1;
        if (last_pivot_sign != 0 && cur_sign != last_pivot_sign) {
            ++pivot_sign_flips;
        }
        last_pivot_sign = cur_sign;
        last_pivot_t = now;
    }
    if (turn_in_place_ticks == 1 || (turn_in_place_ticks % 3 == 0)) {
        PETIT_DBG_LOG(
            ctx, "[PATROL_EVT] pivot tick=" + std::to_string(turn_in_place_ticks) +
                     " side=" + (side == OceanSide::Left ? "L" : "R") +
                     " roll=" + std::to_string(rolling_pivot ? 1 : 0) +
                     " b=" + std::to_string(static_cast<int>(std::lround(p.eff_b))) +
                     "° pb=" + std::to_string(static_cast<int>(std::lround(contour_plan->preview_bearing_deg))) +
                     "° aw=" + std::to_string(static_cast<int>(std::lround(coast.ahead_corridor_water_ratio * 100.0))) +
                     "% spr_g=" + std::to_string(sprint_curve_guard ? 1 : 0) +
                     " app=" + std::to_string(static_cast<int>(std::lround(pivot_dx))) +
                     "px accum=" + std::to_string(static_cast<int>(std::lround(turn_in_place_yaw_accum_dx))) + "px");
    }
    // 适配手机低灵敏度 (~24°/拍)：向海侧外折急弯原地转满 6 拍 (~135°) 后主动向海探步 1.15s 贴回出弯岸线！
    if (turn_in_place_ticks == 6 && st.turning_seaward &&
        coast.ocean_ratio >= 0.03 && coast.front_ocean_ratio < 0.25 && !ctx.should_stop()) {
        const auto step_res = walk_coastal_guarded(
            ctx, stick, nav, -VirtualJoystick::kPi * 0.5, 1.15, side, coast_track_offset,
            /*stop_on_ocean=*/false, /*stop_on_front_ocean=*/true,
            /*stop_on_shore_lane=*/false, /*stop_if_ocean_lost=*/false,
            0.06, 0.10, 3, nullptr, false, seg_ai);
        if (step_res == GuardWalkStatus::Stopped) return TickFlow::BreakLoop;
        if (step_res == GuardWalkStatus::Ocean || step_res == GuardWalkStatus::Done) {
            turn_in_place_ticks = 0;
            turn_in_place_yaw_accum_dx = 0.0;
            smoothed_bearing_deg.reset();
            cruise_yaw_ctrl.reset();
            prev_frame = {};
            return TickFlow::ContinueTick;
        }
        if (step_res == GuardWalkStatus::Stalled) {
            if (std::abs(turn_in_place_yaw_accum_dx) >= 15.0 && !ctx.should_stop()) {
                if (stick.drag_camera(-turn_in_place_yaw_accum_dx, 0.0, 5, 0.014, false)) {
                    nav::record_cam_drag_yaw(nav, -turn_in_place_yaw_accum_dx);
                }
            }
            turn_in_place_ticks = 0;
            turn_in_place_yaw_accum_dx = 0.0;
            const auto p_budget = select_inland_nudge_budget(
                use_contour_2d, quick_stall_streak, coast.ocean_ratio,
                walk_time_s, last_inland_nudge_walk_s, coast.ahead_corridor_water_ratio,
                contour_plan->player_ocean_dist_px);
            if (!scene.on_tidal_flat && p_budget.max_stages > 0) {
                last_inland_nudge_walk_s = walk_time_s;
                ++res.obstacle_bypass_attempts;
                const int cleared = try_inland_bypass_with_recovery(
                    ctx, stick, nav, side, coast_track_offset, p_budget.max_stages,
                    p_budget.min_ocean_ratio, seg_ai, cfg.effective_continuous_sprint(),
                    /*avoid_pier=*/(pier_state.total_px >= 3500 || pier_state.in_no_go_zone));
                if (cleared > 0) {
                    ++res.obstacle_bypasses;
                    bypass_stage = cleared;
                    contour_bump_boost_until = ctx.clock->now_s() + 3.5;
                    stall_ticks = 0;
                    lost_coast_streak = 0;
                    glide_until = -1e9;
                    prev_ahead_x.reset();
                    prev_frame = {};
                    return TickFlow::ContinueTick;
                }
            }
            if (one_way) { res.message = "单程到达内凹湾或礁石死角"; return TickFlow::BreakLoop; }
            detail::emit_info(ctx, "向海探路遇内凹湾或礁石受阻，执行优雅 S-curve 掉头");
            do_turn_around();
            prev_frame = {};
            return TickFlow::ContinueTick;
        }
    }
    // R33：滚弯行进中若前方既无水墙 (aw<22%) 又无卡滞/巨石 (stall==0 && !boulder)，
    // 属于开放海滩/浅滩正常贴海顺弯，严禁因切线抖动反号误触发 180° 掉头把人反弹回码头。
    const bool rolling_open_beach_moving =
        rolling_pivot && stall_ticks == 0 && !boulder_block_roll &&
        (coast.ahead_corridor_water_ratio < 0.22);
    const bool pivot_pingpong_bail =
        !rolling_open_beach_moving &&
        (pivot_sign_flips >= 2 && turn_in_place_ticks >= 4) &&
        (!rolling_pivot || stall_ticks > 0 || boulder_block_roll || turn_in_place_ticks >= 6);
    if (pivot_pingpong_bail || turn_in_place_ticks >= 7) {
        const int bail_ticks = turn_in_place_ticks;
        const int bail_flips = pivot_sign_flips;
        turn_in_place_ticks = 0;
        turn_in_place_yaw_accum_dx = 0.0;
        pivot_sign_flips = 0;
        last_pivot_sign = 0;
        wall_stick_ticks = 0;
        if ((rolling_open_beach_moving || (scene.on_tidal_flat && coast.ahead_corridor_water_ratio < 0.22)) &&
            !pivot_pingpong_bail && !ctx.should_stop()) {
            detail::emit_info(ctx, "开放海滩/浅滩滚弯达上限且无阻挡，保持左摇杆贴海直行跨过折角……");
            const double keep_ang =
                -VirtualJoystick::kPi * 0.5 + ((side == OceanSide::Left) ? -0.14 : 0.14);
            (void)stick.step_move(keep_ang, 1.0, 0.45, /*release_after=*/false);
            nav::record_kinematic_step(nav, keep_ang, 1.0, 0.45);
            smoothed_bearing_deg.reset();
            cruise_yaw_ctrl.reset();
            prev_frame = {};
            return TickFlow::ContinueTick;
        }
        if (one_way) { res.message = "单程到达急弯死角"; return TickFlow::BreakLoop; }
        if ((now - last_corner_slide_t) > 15.0) {
            corner_slide_streak = 0;
        }
        if (side != OceanSide::None &&
            (coast.ahead_corridor_water_ratio >= 0.24 || coast.feet_water_ratio >= 0.14) &&
            corner_slide_streak < 3 && scene.inland_grass_ratio < 0.35 && !ctx.should_stop()) {
            ++corner_slide_streak;
            last_corner_slide_t = now;
            detail::emit_info(
                ctx, "深海直角原地转向达上限（第 " + std::to_string(corner_slide_streak) +
                         "/3 次），改为顺向转角 80° 滑出（保持原巡海方向、严禁错误掉头）……");
            const double turn_seg = (side == OceanSide::Left) ? 170.0 : -170.0;
            for (int ts_i = 0; ts_i < 2 && !ctx.should_stop(); ++ts_i) {
                if (stick.drag_camera(turn_seg, 0.0, 4, 0.015, false)) {
                    if (nav.active()) nav_trk.pending_cam_dx += turn_seg;
                }
                if (ts_i == 0) ctx.clock->sleep_s(0.03);
            }
            if (!ctx.should_stop()) {
                const double slide_ang = (side == OceanSide::Left)
                                             ? (-VirtualJoystick::kPi * 0.5 + 0.25)
                                             : (-VirtualJoystick::kPi * 0.5 - 0.25);
                (void)stick.step_move(slide_ang, 0.90, 0.65, /*release_after=*/false);
                nav::record_kinematic_step(nav, slide_ang, 0.90, 0.65);
            }
            smoothed_bearing_deg.reset();
            cruise_yaw_ctrl.reset();
            prev_frame = {};
            return TickFlow::ContinueTick;
        }
        detail::emit_info(
            ctx, "原地转向" + std::to_string(bail_ticks) + "拍（反号 " +
                     std::to_string(bail_flips) + " 次）触发急弯/岩壁死角快退脱困，先退步离墙再执行优雅 S-curve 掉头");
        if (!ctx.should_stop()) {
            (void)stick.step_move(VirtualJoystick::kPi * 0.5, 0.85, 0.40, /*release_after=*/true);
            nav::record_kinematic_step(nav, VirtualJoystick::kPi * 0.5, 0.85, 0.40);
        }
        do_turn_around();
        prev_frame = {};
        return TickFlow::ContinueTick;
    }
    return TickFlow::NextStep;
}

TickFlow CoastalPatrolSession::run_legacy_1d_and_fallback_drive(CoastalTickState& ts) {
    const double now = ts.now;
    const auto& s3_dec = ts.s3_dec;
    const PierObstacleState& pier_state = ts.s3_dec.pier;
    const CoastlineAnalysis& coast = ts.s3_dec.coast;
    const bool frame_sprint_ring_lit = ts.frame_sprint_ring_lit;
    const bool pier_early_warning = ts.pier_early_warning;
    auto& commanded_walk = ts.commanded_walk;
    auto& tick_cam_yaw_dx = ts.tick_cam_yaw_dx;

    if (now >= glide_until && coast.steer_err_x_720.has_value()) {
        turn_in_place_ticks = 0;
        const double eff_err = apply_concave_bay_steering(
            side, *coast.steer_err_x_720,
            coast.front_ocean_ratio, coast.ahead_corridor_water_ratio, coast.inward_bend_px);
        const auto st = legacy_1d_steer_step(side, eff_err, last_steer_input);
        const bool force_pivot =
            st.need_pivot &&
            (!stick.is_multitouch() || std::abs(eff_err) > 220.0 || coast.ahead_corridor_water_ratio >= 0.28);
        if (force_pivot) {
            stick.release_camera(TouchReleaseReason::SharpTurn);
            stick.release_move(TouchReleaseReason::SharpTurn);
            sync_sprint_rearm_on_stick_drop();
            commanded_walk = false;
            if (st.dx != 0) {
                const double p_dx = std::clamp(std::round(static_cast<double>(st.dx) * 1.22), -215.0, 215.0);
                if (stick.drag_camera(p_dx, 0.0, 4, 0.015, false)) {
                    if (nav.active()) nav_trk.pending_cam_dx += p_dx;
                }
            }
        } else {
            const bool pier_ahead_1d =
                s3_dec.pier_in_no_go_zone || pier_state.detected || pier_early_warning || pier_state.total_px >= 2500;
            const bool smart_1d_ok = !cfg.effective_smart_sprint() || (std::abs(eff_err) <= 95.0 && !s3_dec.inland_boundary_risk);
            const bool outer_held_1d = stick.is_move_outer_ring_held(kSprintMinOuterRatio);
            const bool vis_sprinting_now_1d = frame_sprint_ring_lit && outer_held_1d;
            const bool sprinting_or_dark_tap_1d =
                vis_sprinting_now_1d ||
                (cfg.effective_continuous_sprint() && sprint_state.fired_in_current_hold && outer_held_1d);
            const bool pier_brake_1d =
                pier_early_warning && sprinting_or_dark_tap_1d && stick.is_move_held() &&
                ((now - last_pier_brake_t) >= 0.45);
            const bool smart_slowdown_1d =
                cfg.effective_smart_sprint() && vis_sprinting_now_1d && stick.is_move_held() &&
                ((now - last_smart_slowdown_t) >= 2.50) && (!smart_1d_ok || pier_ahead_1d);
            if (pier_brake_1d || smart_slowdown_1d) {
                stick.release_move(pier_brake_1d ? TouchReleaseReason::Interact : TouchReleaseReason::SharpTurn);
                sync_sprint_rearm_on_stick_drop();
                if (pier_brake_1d) {
                    last_pier_brake_t = now;
                }
                last_smart_slowdown_t = now;
                if (!ctx.should_stop()) {
                    ctx.clock->sleep_s(0.060);
                }
            }
            const bool allow_sprint_1d =
                !route_recast.active() && !pier_ahead_1d && stall_ticks == 0 && coastal_fish_confirm_streak == 0 &&
                coast.ocean_ratio >= 0.08 && coast.ahead_corridor_water_ratio < 0.22 && smart_1d_ok;
            if (const TickFlow cf = drive_cruise_tick(
                    ts, -VirtualJoystick::kPi * 0.5, 1.0, "legacy_1d_cruise",
                    allow_sprint_1d, pier_early_warning);
                cf != TickFlow::NextStep) {
                return cf;
            }
            if (st.dx != 0) {
                const double smooth_dx =
                    stick.is_multitouch()
                        ? std::clamp(std::round(static_cast<double>(st.dx) * 1.22), -210.0, 210.0)
                        : std::clamp(std::round(static_cast<double>(st.dx) * 1.15), -210.0, 210.0);
                if (stick.is_multitouch()) {
                    const CameraSlewResult slew =
                        stick.slew_camera(smooth_dx, 0.0, /*keep_contact_held=*/true);
                    if (slew.ok && std::abs(slew.applied_dx_720) > 0.5) {
                        if (nav.active()) nav_trk.pending_cam_dx += slew.applied_dx_720;
                        tick_cam_yaw_dx += slew.applied_dx_720;
                    }
                } else {
                    if (stick.drag_camera(smooth_dx, 0.0, 4, 0.012, true)) {
                        if (nav.active()) nav_trk.pending_cam_dx += smooth_dx;
                        tick_cam_yaw_dx += smooth_dx;
                    }
                }
            } else if (stick.is_camera_held()) {
                stick.release_camera(TouchReleaseReason::NormalHold);
            }
        }
        last_steer_input = eff_err;
    } else if (coast.ocean_ratio >= 0.03 || now < glide_until || (coast_patrol_use_map_nav && nav.active())) {
        turn_in_place_ticks = 0;
        const bool pier_ahead_st =
            s3_dec.pier_in_no_go_zone || pier_state.detected || pier_early_warning || pier_state.total_px >= 2500;
        const bool outer_held_st = stick.is_move_outer_ring_held(kSprintMinOuterRatio);
        const bool vis_sprinting_now_st = frame_sprint_ring_lit && outer_held_st;
        const bool sprinting_or_dark_tap_st =
            vis_sprinting_now_st ||
            (cfg.effective_continuous_sprint() && sprint_state.fired_in_current_hold && outer_held_st);
        if (pier_early_warning && sprinting_or_dark_tap_st && stick.is_move_held() &&
            ((now - last_pier_brake_t) >= 0.45)) {
            stick.release_move(TouchReleaseReason::Interact);
            sync_sprint_rearm_on_stick_drop();
            last_pier_brake_t = now;
            last_smart_slowdown_t = now;
            if (!ctx.should_stop()) {
                ctx.clock->sleep_s(0.060);
            }
        }
        const bool smart_st_ok = !cfg.effective_smart_sprint() || (s3_dec.sprinting && !s3_dec.inland_boundary_risk);
        const bool allow_sprint_st =
            !route_recast.active() && !pier_ahead_st && stall_ticks == 0 && coastal_fish_confirm_streak == 0 &&
            coast.ocean_ratio >= 0.08 && coast.ahead_corridor_water_ratio < 0.22 && smart_st_ok;
        if (const TickFlow cf = drive_cruise_tick(
                ts, -VirtualJoystick::kPi * 0.5, 1.0, "straight_cruise",
                allow_sprint_st, pier_early_warning);
            cf != TickFlow::NextStep) {
            return cf;
        }
    } else {
        // 已在海岸纯视觉模式下视野彻底无海面且不在过桥短滑期内：原地保持松杆，绝不盲走冲入内陆。
        stick.release_camera(TouchReleaseReason::StaleFrame);
        stick.release_move(TouchReleaseReason::StaleFrame);
        sync_sprint_rearm_on_stick_drop();
        commanded_walk = false;
    }
    return TickFlow::NextStep;
}

} // namespace petit::patrol_internal
