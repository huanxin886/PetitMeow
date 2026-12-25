#include "coastal_session.hpp"

#include <algorithm>
#include <cmath>
#include <string>

namespace petit::patrol_internal {
namespace {

void pull_angle_seaward(double& angle, OceanSide side, double fwd_angle, double rad) noexcept {
    const double target = (side == OceanSide::Left) ? (fwd_angle - rad) : (fwd_angle + rad);
    if ((side == OceanSide::Left && angle > target) || (side == OceanSide::Right && angle < target)) {
        angle = target;
    }
}

void clamp_angle_no_seaward(double& angle, OceanSide side, double fwd_angle) noexcept {
    if ((side == OceanSide::Left && angle < fwd_angle) || (side == OceanSide::Right && angle > fwd_angle)) {
        angle = fwd_angle;
    }
}

void enforce_seaward_yaw(double& yaw_dx, OceanSide side, double min_sea_yaw) noexcept {
    if (side == OceanSide::Left) {
        yaw_dx = std::min(yaw_dx, -min_sea_yaw);
    } else if (side == OceanSide::Right) {
        yaw_dx = std::max(yaw_dx, min_sea_yaw);
    }
}

void clamp_inland_yaw(double& yaw_dx, OceanSide side, double max_inland) noexcept {
    if (side == OceanSide::Left && yaw_dx > max_inland) {
        yaw_dx = max_inland;
    } else if (side == OceanSide::Right && yaw_dx < -max_inland) {
        yaw_dx = -max_inland;
    }
}

} // namespace

TickFlow CoastalPatrolSession::run_contour_cruise_step(CoastalTickState& ts, const ContourSteerPrecomp& p) {
    const ImageView fv = ts.fv;
    const double now = ts.now;
    const double frame_age_s = ts.frame_age_s;
    const auto& scene = ts.scene;
    const auto& steer_mask_view = ts.steer_mask_view;
    const auto& s3_dec = ts.s3_dec;
    const PierObstacleState& pier_state = ts.s3_dec.pier;
    const CoastlineAnalysis& coast = ts.s3_dec.coast;
    const double deep_ahead_water_ratio = ts.deep_ahead_water_ratio;
    const bool frame_sprint_ring_lit = ts.frame_sprint_ring_lit;
    const bool pier_early_warning = ts.pier_early_warning;
    const bool pier_cooldown_penetrate = ts.pier_cooldown_penetrate;
    const bool pier_signal_valid = ts.pier_signal_valid;
    const bool feet_on_real_pier = ts.feet_on_real_pier;
    const bool massive_boulder_face = ts.massive_boulder_face;
    const double eff_contour_offset = ts.eff_contour_offset;
    const auto& contour_plan = ts.contour_plan;
    auto& commanded_walk = ts.commanded_walk;
    auto& tick_cam_yaw_dx = ts.tick_cam_yaw_dx;
    const double raw_b = p.raw_b;
    const double eff_b = p.eff_b;
    const double abs_b = p.abs_b;
    const double abs_pb = p.abs_pb;
    const double seaward_bearing = p.seaward_bearing;
    const double seaward_preview = p.seaward_preview;
    const double raw_ocean_dist_px = p.raw_ocean_dist_px;
    const double guard_ocean_dist_px = p.guard_ocean_dist_px;
    const double eff_water_dist = p.eff_water_dist;
    const bool pure_yaw_patrol_active = p.pure_yaw_patrol_active;

    turn_in_place_ticks = 0;
    turn_in_place_yaw_accum_dx = 0.0;
    if ((now - last_pivot_t) > 2.8) {
        pivot_sign_flips = 0;
        last_pivot_sign = 0;
    }
    // S3 紧贴海边沙滩守护：接入 BeachGuardGateConfig（165px / 135px / 4 拍 / 12s 冷却）与真死锁门控（>=6s && >=3 次），
    // 中度偏离 127~158px 交由平滑偏航自然拉回，彻底消灭高频回切拉锯与 2.8s 抢跑假死锁掉头。
    const bool dry_sand_beside_shoal =
        (!scene.on_tidal_flat &&
         (scene.tidal_ratio >= 0.14 || (scene.tidal_ratio >= 0.05 && scene.raw_deep_ocean_ratio < 0.08)));
    const bool boulder_pressure_recent = (now - last_boulder_pressure_t) <= 3.5;
    const petit::coastal::BeachGuardGateConfig bg_cfg{};
    petit::coastal::BeachGuardGateInput bg_in{};
    bg_in.guard_ocean_dist_px = guard_ocean_dist_px;
    bg_in.dry_sand_beside_shoal = dry_sand_beside_shoal;
    bg_in.inland_boundary_risk = s3_dec.inland_boundary_risk;
    bg_in.inland_grass_ratio = scene.inland_grass_ratio;
    bg_in.inland_snow_ratio = scene.inland_snow_ratio;
    bg_in.contour_bump_boost_active = (now < contour_bump_boost_until);
    bg_in.ocean_ratio = coast.ocean_ratio;
    bg_in.boulder_pressure_recent = boulder_pressure_recent;
    const auto bg_out = petit::coastal::evaluate_beach_guard_gate(bg_cfg, bg_in);
    const bool shoal_far_drift = dry_sand_beside_shoal && bg_out.shoal_far_drift;
    const int beach_guard_need_ticks = bg_cfg.need_ticks;
    const double beach_guard_target_px = dry_sand_beside_shoal ? 68.0 : 75.0;
    const bool pier_ahead =
        s3_dec.pier_in_no_go_zone || pier_state.detected || pier_early_warning || pier_state.total_px >= 2500;
    const bool boulder_ahead = (close_boulder_sec >= 0.35) || massive_boulder_face;
    const bool on_connected_tidal = scene.on_tidal_flat;
    if (!stick.is_multitouch() && !on_connected_tidal &&
        bg_out.trigger &&
        coast.ahead_corridor_water_ratio < 0.20 && !pier_ahead && !boulder_ahead) {
        std::erase_if(beach_guard_history, [&](const BeachGuardEvent& ev) {
            return (now - ev.wall_time) > 32.0;
        });
        const double since_last_bg =
            beach_guard_history.empty() ? 0.0 : (now - beach_guard_history.back().wall_time);
        const bool pinned_repeat_candidate =
            !beach_guard_history.empty() &&
            (since_last_bg >= 2.2) &&
            (boulder_pressure_recent || guard_ocean_dist_px > 180.0 || bg_out.hard_inland_risk);
        const bool early_loop_recheck =
            pinned_repeat_candidate ||
            (!beach_guard_history.empty() &&
             (since_last_bg >= bg_cfg.deadlock_recheck_min_s) &&
             (beach_guard_history.size() >= bg_cfg.deadlock_history_min));
        const int eff_bg_need_ticks = pinned_repeat_candidate ? 2 : beach_guard_need_ticks;
        if ((now >= beach_guard_cooldown_until || early_loop_recheck) &&
            ++beach_guard_streak >= eff_bg_need_ticks) {
            beach_guard_streak = 0;
            const ShoreFeatures curr_bg_feat = extract_shore_features(fv, steer_mask_view);
            bool same_spot_revisit = false;
            for (const auto& ev : beach_guard_history) {
                const double dt_bg = std::max(1.0, now - ev.wall_time);
                const ShoreMatchResult sm = match_shore_progress(ev.anchor_feat, curr_bg_feat);
                if (!sm.matched) continue;
                const double fwd_px =
                    use_contour_2d ? curved_forward_progress_px(sm.dx_1280, sm.dy_1280, sm.angle_deg)
                                   : sm.dy_1280;
                if ((fwd_px / dt_bg) <= 28.0) {
                    same_spot_revisit = true;
                    break;
                }
            }
            const bool pinned_same_spot_deadlock =
                pinned_repeat_candidate && same_spot_revisit && !progress_since_last_bg;
            const bool beach_guard_deadlock =
                pinned_same_spot_deadlock ||
                petit::coastal::beach_guard_deadlock_ready(
                    bg_cfg, since_last_bg, beach_guard_history.size(),
                    same_spot_revisit, progress_since_last_bg);

            // 仅当真死锁确认（>=6s && >=3 次同点无进展）时才允许越过 12s 冷却。
            if (now < beach_guard_cooldown_until && !beach_guard_deadlock) {
                beach_guard_streak = beach_guard_need_ticks - 1;
            } else {
                stick.release_move();
                commanded_walk = false;
                smoothed_bearing_deg.reset();
                cruise_yaw_ctrl.reset();
                prev_raw_bearing_deg.reset();
                beach_guard_cooldown_until = now + bg_cfg.cooldown_s;
                if (beach_guard_deadlock && !one_way) {
                    detail::emit_warn(
                        ctx, "检测到沙滩守护短窗高频回切循环死锁（32s 内第 " +
                                 std::to_string(beach_guard_history.size() + 1) +
                                 " 次，岩壁压境或原地拉锯无净进展），放弃重复回切并执行 S-curve 掉头脱困……");
                    do_turn_around();
                    prev_frame = {};
                    return TickFlow::ContinueTick;
                }
                beach_guard_history.push_back(
                    {now, walk_time_s, guard_ocean_dist_px, boulder_pressure_recent, curr_bg_feat});
                progress_since_last_bg = false;
                const double pre_pull_dist_px = guard_ocean_dist_px;
                if (side != OceanSide::None) {
                    detail::emit_info(
                        ctx, shoal_far_drift
                                 ? ("当前位于干沙滩（距水线 " +
                                    std::to_string(static_cast<int>(pre_pull_dist_px)) +
                                    "px），主动向海侧走入浅滩贴近钓线……")
                                 : ("离海岸 " +
                                    std::to_string(static_cast<int>(pre_pull_dist_px)) +
                                    "px 已超出沙滩守护范围，先向海侧横移切回水线……"));
                    const bool seaward_ok = return_seaward_after_bypass(
                        ctx, stick, nav, side, eff_contour_offset, 2.4, seg_ai,
                        /*target_max_ocean_dist_px=*/beach_guard_target_px);
                    const double yaw_sea_dx = (side == OceanSide::Left) ? -95.0 : 95.0;
                    if (stick.drag_camera(yaw_sea_dx, 0.0, 4, 0.014, /*resume_move=*/false)) {
                        if (nav.active()) nav::record_cam_drag_yaw(nav, yaw_sea_dx);
                    }
                    if (seaward_ok) {
                        // 严禁在沙滩守护分支清零 stall_ticks 或 place_history，确保卡死检测始终诚实生效。
                        prev_frame = {};
                        if (nav.active()) nav_trk.reset(ctx.clock->now_s());
                        return TickFlow::ContinueTick;
                    }
                }
                if (run_map_nav_to_coast("沙滩守护：向海直切受阻，启用地图寻路返回海岸……") !=
                    MapCoastNavOutcome::NotRun) {
                    prev_frame = {};
                    return TickFlow::ContinueTick;
                }
                if (!one_way) {
                    detail::emit_info(ctx, "沙滩守护向海回切受阻，执行 S-curve 掉头脱出死角");
                    do_turn_around();
                    prev_frame = {};
                    return TickFlow::ContinueTick;
                }
            }
        }
    } else {
        beach_guard_streak = 0;
    }
    // S4 单一执行者持续外圈满推 (>=95% 外圈半径，直行与弧线只更新方向不断触)，疾跑作为独立显式状态控制。
    const double throttle = 1.0;
    const bool pier_any_nearby =
        pier_ahead || (pier_state.ahead_px >= 5000) || (pier_state.near_feet_px >= 900);
    // 统一以 evaluate_tidal_deep_wall_guard 区分真贴深水空气墙 (raw<=230px, oc>=14%) 与宽海葵滩腹地远离深水 (raw>=250px || oc<12%)：
    // 前者保留 <=84px 禁向海压弯与 <=50px 5° 微向陆保通，后者立即解除浅滩向海压制允许正常向深海收敛。
    const TidalDeepWallGuardDecision tidal_wall_guard = evaluate_tidal_deep_wall_guard(
        scene.on_tidal_flat, raw_ocean_dist_px, guard_ocean_dist_px, coast.ocean_ratio,
        pier_any_nearby, boulder_ahead, side);
    const double seaward_carve_guard_px =
        (scene.on_tidal_flat && !tidal_wall_guard.far_from_deep_ocean) ? 84.0 : 76.0;
    const bool surf_shore_close = tidal_wall_guard.surf_shore_close;
    const bool drifting_outward =
        prev_raw_ocean_dist_px.has_value() &&
        (eff_water_dist >= *prev_raw_ocean_dist_px + 10.0) &&
        (eff_water_dist >= 84.0);
    prev_raw_ocean_dist_px = eff_water_dist;
    const bool pier_first_tick_evade =
        ((pier_seen_ticks > 0 && now >= pier_bypass_cooldown_until) || pier_cooldown_penetrate) &&
        (s3_dec.pier_in_no_go_zone || pier_state.detected || pier_cooldown_penetrate) &&
        side != OceanSide::None;
    const bool use_s3_shore_angle =
        !pier_any_nearby && !boulder_ahead &&
        ((s3_dec.should_converge_seaward && !surf_shore_close) || s3_dec.too_close_to_water);
    const bool safe_to_carve_seaward =
        !pier_any_nearby && !boulder_ahead && !s3_dec.too_close_to_water &&
        !surf_shore_close &&
        (side != OceanSide::None) &&
        (eff_water_dist > seaward_carve_guard_px) &&
        (coast.feet_water_ratio < 0.16) &&
        (coast.ahead_corridor_water_ratio < 0.16);
    const bool need_curve_sea_carve =
        safe_to_carve_seaward &&
        (seaward_bearing >= 14.0 ||
         (seaward_preview >= 24.0 && eff_water_dist >= 88.0) ||
         drifting_outward ||
         (tidal_wall_guard.far_from_deep_ocean && raw_ocean_dist_px >= 140.0 &&
          coast.front_ocean_ratio < 0.20));
    constexpr double kFwdAngle = -VirtualJoystick::kPi * 0.5;
    double desired_walk_angle =
        pier_first_tick_evade
            ? s3_dec.recommended_move_angle_rad
            : (use_s3_shore_angle ? s3_dec.recommended_move_angle_rad : kFwdAngle);
    if (!pier_first_tick_evade && need_curve_sea_carve) {
        // 高速巡海遇向海侧外拐凸弯或外扩漂移时，左摇杆同步向海侧压弯切入（10°..45°），
        // 与相机偏航双协同紧贴水线，杜绝沿切线滑上干沙滩，同时受真近岸硬保护零顶深水墙。
        const double drift_term = std::max(0.0, eff_water_dist - 52.0) / 210.0;
        const double bend_term =
            std::max(0.0, seaward_bearing - 10.0) * 0.014 +
            std::max(0.0, seaward_preview - 20.0) * 0.005;
        const double carve_rad =
            std::clamp(0.14 + drift_term + bend_term + (drifting_outward ? 0.10 : 0.0), 0.18, 0.78);
        pull_angle_seaward(desired_walk_angle, side, kFwdAngle, carve_rad);
    }
    const bool tidal_deep_wall_close = tidal_wall_guard.tidal_deep_wall_close;
    if (!pier_first_tick_evade && !s3_dec.too_close_to_water && tidal_deep_wall_close) {
        // 紧贴海葵浅滩深水落差空气墙 (raw<=230px, oc>=14%, gdist<=50px)：严禁任何向海侧分量，保持直行或 5° 微向陆保通（L/R 严格对称）。
        const double inland_nudge_rad =
            (seaward_bearing > 8.0 || raw_ocean_dist_px >= 110.0) ? 0.08726646259971647 : 0.0;
        desired_walk_angle =
            (side == OceanSide::Left) ? (kFwdAngle + inland_nudge_rad) : (kFwdAngle - inland_nudge_rad);
    }
    // R29：多指贴海侧滑模式禁用深水凹湾向陆大角蟹行（原 45° 往沙滩外拉），
    // 凹湾顺弯全权交由右手平滑偏航完成，左摇杆始终保持正前或微向海贴着碰撞体侧滑。
    const bool need_deep_bay_carve = !stick.is_multitouch();
    const double bay_inland_carve_rad =
        (need_deep_bay_carve && !pier_first_tick_evade && !pier_any_nearby && !boulder_ahead)
            ? detail::compute_deep_bay_inland_carve_rad(side, eff_b, coast.ahead_corridor_water_ratio)
            : 0.0;
    const bool deep_bay_inland_carve = (std::abs(bay_inland_carve_rad) > 1e-6);
    if (deep_bay_inland_carve) {
        const double existing_inland_rad =
            (side == OceanSide::Left) ? (desired_walk_angle - kFwdAngle) : (kFwdAngle - desired_walk_angle);
        const double eff_inland_rad = std::max(existing_inland_rad, std::abs(bay_inland_carve_rad));
        desired_walk_angle =
            (side == OceanSide::Left) ? (kFwdAngle + eff_inland_rad) : (kFwdAngle - eff_inland_rad);
    }
    if (!pier_first_tick_evade && (surf_shore_close || pier_early_warning) && side != OceanSide::None) {
        // 硬不变量：近岸保护区或前方木码头初露端倪时，绝不允许任何残留向海侧偏角分量（L/R 严格对称）。
        clamp_angle_no_seaward(desired_walk_angle, side, kFwdAngle);
    }
    // 平滑连续巡航偏航与贴海碰撞体侧滑控制器：
    // 撤除防踩水向陆推，将视野海面占比（ocean_ratio）与切线/贴边/防怼墙全部融进右手 slew_camera，
    // 左摇杆全程满顶外圈只做 ±3°..±8° 微调贴海侧滑。
    petit::coastal::CoastalCruiseYawInput yaw_in{};
    yaw_in.ocean_side = side;
    yaw_in.bearing_deg = raw_b;
    yaw_in.preview_bearing_deg = contour_plan->preview_bearing_deg;
    yaw_in.target_lane_px = eff_contour_offset;
    yaw_in.eff_water_dist_px =
        (scene.on_tidal_flat && coast.ocean_ratio < 0.30)
            ? std::max(eff_water_dist, raw_ocean_dist_px)
            : eff_water_dist;
    yaw_in.feet_water_ratio = coast.feet_water_ratio;
    yaw_in.ahead_corridor_water_ratio = deep_ahead_water_ratio;
    yaw_in.ocean_ratio =
        (scene.on_tidal_flat && scene.raw_deep_ocean_ratio > 0.0)
            ? std::min(coast.ocean_ratio, std::max(scene.raw_deep_ocean_ratio + 0.14, 0.36))
            : coast.ocean_ratio;
    yaw_in.pier_nearby = pier_any_nearby;
    yaw_in.pier_early_warning = pier_early_warning;
    yaw_in.boulder_ahead = boulder_ahead;
    yaw_in.too_close_to_water = false;
    yaw_in.pier_first_tick_evade = pier_first_tick_evade;
    yaw_in.deep_bay_inland_carve = deep_bay_inland_carve;
    yaw_in.on_tidal_flat = scene.on_tidal_flat;
    yaw_in.dt_s = std::clamp(frame_age_s, 0.05, 0.50);
    yaw_in.safe_walk_angle_rad = desired_walk_angle;
    const auto yaw_out = cruise_yaw_ctrl.step(yaw_in);
    desired_walk_angle = yaw_out.walk_angle_rad;
    // R37：侧边紧顶深海碰撞体（Collider-Hug Rail）——涉浅水直进，恒定 26°..34° (0.45..0.60 rad) 向海斜顶；
    // 离岸干沙/远深海浅滩加压 29°..35.5° (0.50..0.62 rad)；草地/雪坡露头立刻 35°..50° 强行横切回海；
    // 仅纯深海前墙 (>=42%) 才降至 14° (0.24 rad) 贴壁交由右手镜头顺弯。
    const bool heading_into_bay =
        (side == OceanSide::Left && eff_b > 20.0) ||
        (side == OceanSide::Right && eff_b < -20.0);
    // R43：冬日雪岛海岸边缘常态含 6%~14% 雪地，严禁在海面充裕 (>=34%) 或前方有水墙 (>=30%) / 正在顺湾时误触 inland_grass_guard
    // （否则会与 pivot 形成 +68px <-> -96px 剧烈拉扯振荡）。
    const bool inland_grass_guard =
        (side != OceanSide::None) &&
        (((scene.inland_grass_ratio >= 0.08 || scene.inland_snow_ratio >= 0.16) &&
          coast.ocean_ratio < 0.34 && coast.ahead_corridor_water_ratio < 0.30 && !heading_into_bay) ||
         ((scene.inland_grass_ratio >= 0.18 || scene.inland_snow_ratio >= 0.24) &&
          coast.ocean_ratio < 0.20));
    const double min_ahead_water_ratio =
        std::min(deep_ahead_water_ratio, coast.ahead_corridor_water_ratio);
    const bool dry_sand_drift_pull =
        !inland_grass_guard &&
        !heading_into_bay &&
        !boulder_ahead &&
        (side != OceanSide::None) &&
        (((!scene.on_tidal_flat || scene.raw_deep_ocean_ratio < 0.22) && eff_water_dist >= 80.0) ||
         (eff_water_dist >= 115.0 && coast.ocean_ratio < 0.42)) &&
        (min_ahead_water_ratio < 0.32);
    const bool far_inland_pull =
        !inland_grass_guard &&
        !heading_into_bay &&
        !boulder_ahead &&
        (side != OceanSide::None) &&
        (min_ahead_water_ratio < 0.28) &&
        ((!scene.on_tidal_flat && eff_water_dist >= 130.0) || eff_water_dist >= 150.0 ||
         coast.ocean_ratio < 0.26);
    const bool pier_close_clamp_slide =
        stick.is_multitouch()
            ? (pier_signal_valid && (pier_state.ahead_px >= 26000 || feet_on_real_pier))
            : (pier_signal_valid &&
               (pier_state.ahead_px >= 14000 || pier_state.in_no_go_zone || feet_on_real_pier));
    if (pure_yaw_patrol_active) {
        // R129：摇杆严格锁死正前 0° (kFwdAngle)，彻底禁止左右斜顶蟹行与右手镜头打架。
        // 全部贴边、绕深海直角弯与防进草拉回均由单一高频平滑纯镜头 P/PD 控制器闭环完成。
        desired_walk_angle = kFwdAngle;
    } else if (!boulder_ahead && side != OceanSide::None && stick.is_multitouch()) {
        // 多指贴海侧滑全程硬禁止向沙滩/草地外拉（即使远处有码头也不例外），
        // 仅当近前真码头堵路 (pier_close_clamp_slide) 时把侧滑拉直为 0°，绝不向内陆偏角。
        if (side == OceanSide::Left && desired_walk_angle > kFwdAngle) {
            desired_walk_angle = kFwdAngle;
        } else if (side == OceanSide::Right && desired_walk_angle < kFwdAngle) {
            desired_walk_angle = kFwdAngle;
        }
        double sea_slide_rad = 0.0;
        if (inland_grass_guard) {
            sea_slide_rad =
                (scene.inland_grass_ratio >= 0.10 || scene.inland_snow_ratio >= 0.12)
                    ? 0.88
                    : 0.62;
        } else if (far_inland_pull) {
            sea_slide_rad = (coast.ocean_ratio < 0.20) ? 0.68 : 0.52;
        } else if (dry_sand_drift_pull) {
            const double dry_extra = std::clamp((eff_water_dist - 80.0) * 0.0020, 0.0, 0.12);
            sea_slide_rad = std::clamp(0.50 + dry_extra, 0.50, 0.62);
        } else if (!pier_close_clamp_slide) {
            if (deep_ahead_water_ratio < 0.42) {
                if (scene.on_tidal_flat && guard_ocean_dist_px <= 75.0 &&
                    scene.raw_deep_ocean_ratio >= 0.18) {
                    // R124：已在浅滩紧贴深海边 (gdist<=75px) 时禁止大角度猛拐入深水引发打转，仅保留 8° 轻贴水线前进。
                    sea_slide_rad = 0.14;
                } else {
                    const double dist_extra =
                        std::clamp((eff_water_dist - 40.0) * 0.0020, 0.0, 0.12);
                    const double oc_extra =
                        (coast.ocean_ratio < 0.30)
                            ? std::clamp((0.30 - coast.ocean_ratio) * 0.55, 0.0, 0.12)
                            : 0.0;
                    sea_slide_rad = std::clamp(0.24 + std::max(dist_extra, oc_extra), 0.24, 0.40);
                }
            } else {
                // 纯深海凹湾前墙保留 10° (0.18 rad) 贴壁不离墙，转弯全权交给右手镜头。
                sea_slide_rad = 0.18;
            }
        }
        if (sea_slide_rad > 0.0) {
            pull_angle_seaward(desired_walk_angle, side, kFwdAngle, sea_slide_rad);
        }
    } else if (inland_grass_guard) {
        const double pull_rad =
            (scene.inland_grass_ratio >= 0.14 || scene.inland_snow_ratio >= 0.16) ? 0.44 : 0.38;
        pull_angle_seaward(desired_walk_angle, side, kFwdAngle, pull_rad);
    } else if (far_inland_pull) {
        pull_angle_seaward(desired_walk_angle, side, kFwdAngle, (coast.ocean_ratio < 0.16) ? 0.36 : 0.22);
    }
    if (!pier_first_tick_evade && !inland_grass_guard && pier_close_clamp_slide && side != OceanSide::None) {
        clamp_angle_no_seaward(desired_walk_angle, side, kFwdAngle);
    }
    // R32：多指贴海模式彻底关闭 pier_auto_pre_steer（严禁以躲码头名义向内陆草地拉杆）。
    bool pier_auto_pre_steer = false;
    const bool pier_front_approach =
        !stick.is_multitouch() &&
        pier_signal_valid &&
        ((pier_state.ahead_px >= 16000) || feet_on_real_pier);
    const bool pier_y_in_corridor =
        (pier_state.pier_bottom_y_720.value_or(0.0) >= 240.0) &&
        (pier_state.pier_top_y_720.value_or(999.0) < 430.0);
    if (!pier_first_tick_evade && side != OceanSide::None &&
        pier_front_approach && pier_y_in_corridor &&
        (coast.ocean_ratio >= 0.12 || pier_state.ahead_px >= 16000 || feet_on_real_pier)) {
        double pier_clr_px = 999.0;
        if (side == OceanSide::Left && pier_state.pier_right_x_720.has_value()) {
            pier_clr_px = 640.0 - *pier_state.pier_right_x_720;
        } else if (side == OceanSide::Right && pier_state.pier_left_x_720.has_value()) {
            pier_clr_px = *pier_state.pier_left_x_720 - 640.0;
        }
        const bool pier_encroaching_corridor =
            ((pier_clr_px >= -200.0) && (pier_clr_px < 95.0)) || feet_on_real_pier;
        if (pier_encroaching_corridor) {
            pier_auto_pre_steer = true;
            const double eff_clr = std::clamp(pier_clr_px, -120.0, 95.0);
            const double evade_rad =
                std::clamp(0.18 + (95.0 - eff_clr) * 0.0006, 0.18, 0.30);
            const double evade_angle =
                (side == OceanSide::Left) ? (kFwdAngle + evade_rad) : (kFwdAngle - evade_rad);
            if ((side == OceanSide::Left && desired_walk_angle < evade_angle) ||
                (side == OceanSide::Right && desired_walk_angle > evade_angle)) {
                desired_walk_angle = evade_angle;
            }
            PETIT_DBG_LOG(
                ctx, std::string("[PATROL_EVT] pier_pre_steer side=") +
                         (side == OceanSide::Left ? "L" : "R") +
                         " clr=" + std::to_string(static_cast<int>(std::lround(pier_clr_px))) + "px" +
                         " ahead=" + std::to_string(pier_state.ahead_px / 1000) + "k" +
                         " walk=" + std::to_string(static_cast<int>(std::lround((desired_walk_angle - kFwdAngle) * 180.0 / VirtualJoystick::kPi))) + "°" +
                         " 海面视野占比=" + std::to_string(static_cast<int>(std::lround(coast.ocean_ratio * 100.0))) + "%");
        }
    }
    // R29：多指贴海侧滑全程严禁松开左摇杆停步（零 pier_brake / slowdown 断触），
    // 仅单指模式保留原有松杆刹车。
    constexpr double kReleaseRepressDwellS = 0.060;
    const bool outer_held_pre = stick.is_move_outer_ring_held(kSprintMinOuterRatio);
    const bool vis_sprinting_now_pre = frame_sprint_ring_lit && outer_held_pre;
    const bool sprinting_or_dark_tap_pre =
        vis_sprinting_now_pre ||
        (cfg.effective_continuous_sprint() && sprint_state.fired_in_current_hold && outer_held_pre);
    if (!stick.is_multitouch() && pier_first_tick_evade && sprinting_or_dark_tap_pre && stick.is_move_held()) {
        stick.release_move(TouchReleaseReason::Interact);
        sync_sprint_rearm_on_stick_drop();
        last_pier_brake_t = now;
        if (!ctx.should_stop()) {
            ctx.clock->sleep_s(kReleaseRepressDwellS);
        }
    }
    const bool sprint_ocean_ok =
        (coast.ocean_ratio >= 0.04) || scene.on_tidal_flat;
    const bool pier_close_for_sprint =
        pier_signal_valid &&
        (pier_state.in_no_go_zone || feet_on_real_pier ||
         ((pier_state.ahead_px >= 16000 || pier_state.side_front_px >= 12000) && pier_auto_pre_steer));
    const bool pier_high_risk_brake =
        pier_state.in_no_go_zone || feet_on_real_pier ||
        (pier_state.ahead_px >= 22000 && pier_auto_pre_steer);
    const bool pier_early_brake =
        !stick.is_multitouch() &&
        pier_early_warning && pier_high_risk_brake &&
        sprinting_or_dark_tap_pre && stick.is_move_held() &&
        !pier_first_tick_evade && ((now - last_pier_brake_t) >= 0.45);
    const bool boulder_close_for_sprint =
        (close_boulder_sec >= 0.25) || massive_boulder_face;
    const bool smart_need_slowdown =
        !stick.is_multitouch() &&
        cfg.effective_smart_sprint() && vis_sprinting_now_pre && stick.is_move_held() &&
        !pier_first_tick_evade && ((now - last_smart_slowdown_t) >= 2.50) &&
        (pier_close_for_sprint || boulder_close_for_sprint);
    if (pier_early_brake || smart_need_slowdown) {
        PETIT_DBG_LOG(
            ctx, std::string("[PATROL_EVT] slowdown reason=") +
                     (pier_early_brake ? "pier_brake"
                      : pier_close_for_sprint ? "pier_near"
                                              : "boulder") +
                     " b=" + std::to_string(static_cast<int>(std::lround(eff_b))) +
                     "° pb=" + std::to_string(static_cast<int>(std::lround(contour_plan->preview_bearing_deg))) +
                     "° dist=" + std::to_string(static_cast<int>(std::lround(raw_ocean_dist_px))) + "px" +
                     " 海面视野占比=" + std::to_string(static_cast<int>(std::lround(coast.ocean_ratio * 100.0))) + "%");
        stick.release_move(pier_early_brake ? TouchReleaseReason::Interact : TouchReleaseReason::SharpTurn);
        sync_sprint_rearm_on_stick_drop();
        if (pier_early_brake) {
            last_pier_brake_t = now;
        }
        last_smart_slowdown_t = now;
        if (!ctx.should_stop()) {
            ctx.clock->sleep_s(kReleaseRepressDwellS);
        }
    }
    const bool sprint_curve_ok =
        (coast.ahead_corridor_water_ratio < 0.60) || ((abs_b <= 115.0) && (abs_pb <= 115.0));
    const double sprint_max_aw = 0.78;
    // R142: 统一连续 P/PD 边缘碰撞贴岸控制器（先于疾跑门控与 drive_cruise 求值，
    // 以便曲率安全窗与 need_pivot 直接联动控制直道满速疾跑、弯道/临桥自动退跑）。
    petit::coastal::PureYawEdgePDOutput pure_pd_out{};
    if (pure_yaw_patrol_active) {
        const double pd_dt_s =
            (last_pure_yaw_t > 0.0 && now > last_pure_yaw_t)
                ? std::clamp(now - last_pure_yaw_t, 0.04, 0.75)
                : 0.10;
        last_pure_yaw_t = now;
        petit::coastal::PureYawEdgePDInput pd_in{};
        pd_in.ocean_side = side;
        pd_in.contour_bearing_deg = contour_plan->bearing_deg;
        pd_in.preview_bearing_deg = contour_plan->preview_bearing_deg;
        pd_in.dist_to_lane_px = contour_plan->dist_to_lane_px;
        pd_in.raw_deep_ocean_ratio = scene.raw_deep_ocean_ratio;
        pd_in.tidal_ratio = scene.tidal_ratio;
        pd_in.raw_ahead_water_ratio =
            std::min(deep_ahead_water_ratio, coast.ahead_corridor_water_ratio);
        pd_in.feet_water_ratio = coast.feet_water_ratio;
        pd_in.ctrl_ocean_dist_px = raw_ocean_dist_px;
        pd_in.line_bearing_deg = eff_b;
        pd_in.inland_grass_ratio = scene.inland_grass_ratio;
        pd_in.inland_snow_ratio = scene.inland_snow_ratio;
        pd_in.dt_s = pd_dt_s;
        pure_pd_out = pure_yaw_pd.step(pd_in);
    }
    const bool pure_yaw_wall_pivot =
        pure_yaw_patrol_active && pure_pd_out.need_pivot && !pier_auto_pre_steer;
    // 纯镜头巡航解锁曲率门控安全疾跑：直道/缓弯且远离木桥、巨石与草/雪边界时满速疾跑，
    // 兼容冬日雪岛岸边常态 15%~26% 积雪与平缓弧湾（48°/58°），遇急弯、深海墙或临桥早警自动抑制续跑，
    // 兼顾巡航满速提效与 0 冲海/0 撞桥。
    const bool pure_yaw_sprint_safe =
        !pure_yaw_patrol_active ||
        (!pier_early_warning && !pure_pd_out.need_pivot && !pure_pd_out.urgent &&
         coast.ahead_corridor_water_ratio < 0.48 &&
         std::abs(contour_plan->bearing_deg) <= 48.0 &&
         std::abs(contour_plan->preview_bearing_deg) <= 58.0 &&
         scene.inland_grass_ratio < 0.16 && scene.inland_snow_ratio < 0.28);
    const bool allow_sprint_now =
        pure_yaw_sprint_safe &&
        !route_recast.active() && !pier_close_for_sprint &&
        !boulder_close_for_sprint &&
        stall_ticks == 0 && coastal_fish_confirm_streak == 0 && sprint_ocean_ok &&
        coast.ahead_corridor_water_ratio < sprint_max_aw && sprint_curve_ok;
    // 多指纯镜头疾跑态突发临桥高危预警时主动短松杆退跑，防止 2x 高速冲上木码头斜坡。
    if (pure_yaw_patrol_active && stick.is_multitouch() &&
        pier_early_warning && pier_high_risk_brake &&
        sprinting_or_dark_tap_pre && stick.is_move_held() &&
        ((now - last_pier_brake_t) >= 0.45)) {
        stick.release_move(TouchReleaseReason::Interact);
        sync_sprint_rearm_on_stick_drop();
        last_pier_brake_t = now;
        if (!ctx.should_stop()) {
            ctx.clock->sleep_s(kReleaseRepressDwellS);
        }
    }
    bool sprint_fired = false;
    [[maybe_unused]] bool cruise_ok = true;
    if (pure_yaw_wall_pivot) {
        // 极端贴脸 90° 深海墙（对齐 PC _contour_2d_steer_step need_pivot）：短暂松开左摇杆原地向陆转出，避免顶墙干磨。
        stick.set_motion_intent("coastal_wall_pivot");
        if (stick.is_move_held()) {
            stick.release_move(TouchReleaseReason::SharpTurn);
            sync_sprint_rearm_on_stick_drop();
        }
        commanded_walk = false;
    } else {
        if (const TickFlow cf = drive_cruise_tick(
                ts, desired_walk_angle, throttle,
                yaw_out.safety_pass_through ? "shore_converge_cruise" : "coastal_cruise",
                allow_sprint_now, pier_close_for_sprint || pier_early_warning, /*reset_false_lost=*/true,
                &sprint_fired, /*sprint_disabled_mode=*/false);
            cf != TickFlow::NextStep) {
            return cf;
        }
        cruise_ok = ts.commanded_walk;
    }
    double yaw_dx_cmd = std::clamp(yaw_out.yaw_dx_px, -118.0, 118.0);
    if (pure_yaw_patrol_active) {
        yaw_dx_cmd = pure_pd_out.yaw_dx_px;
        if (pier_auto_pre_steer && side != OceanSide::None) {
            // R135：纯镜头模式下发现前方木码头时，禁止向海转镜冲坡道，轻向陆预偏顺利绕过桥口。
            if (side == OceanSide::Left) {
                yaw_dx_cmd = std::clamp(std::max(yaw_dx_cmd, 22.0), 0.0, 42.0);
            } else if (side == OceanSide::Right) {
                yaw_dx_cmd = std::clamp(std::min(yaw_dx_cmd, -22.0), -42.0, 0.0);
            }
        }
    } else if (inland_grass_guard) {
        // R43 内陆草地/雪坡柔和硬拉回：使用 68px/48px 持续回海，避免 118px/96px 单拍暴力过冲。
        enforce_seaward_yaw(yaw_dx_cmd, side, (coast.ocean_ratio < 0.22) ? 68.0 : 48.0);
    } else if (far_inland_pull && (coast.ocean_ratio < 0.30 || eff_water_dist >= 150.0)) {
        // R42 离岸/低海面柔和归海：避免 ±88px 单拍把海面甩出视野引发 lost_peek 转圈，改用 48px 持续稳态拉回。
        enforce_seaward_yaw(yaw_dx_cmd, side, 48.0);
    } else if (dry_sand_drift_pull && side != OceanSide::None) {
        // R42 干沙外漂柔和镜头跟转 (38px)，稳定拉回水线而不单拍过冲丢海。
        enforce_seaward_yaw(yaw_dx_cmd, side, 38.0);
    } else if (pier_auto_pre_steer && side != OceanSide::None) {
        // 预绕码头期间禁止向海侧转镜把角色带向坡道，放宽向陆限幅至 54px 让视角顺畅转过桥口。
        if (side == OceanSide::Left && yaw_dx_cmd < 0.0) yaw_dx_cmd = 0.0;
        if (side == OceanSide::Right && yaw_dx_cmd > 0.0) yaw_dx_cmd = 0.0;
        yaw_dx_cmd = std::clamp(yaw_dx_cmd, -54.0, 54.0);
    }
    if (!pure_yaw_patrol_active && stick.is_multitouch() && side != OceanSide::None && !pier_auto_pre_steer) {
        // R48：当离岸已偏远 (dist>=110px) 或海面偏低 (<30%) 且前方无水墙 (aw<36%) 时，
        // 严禁 heading_into_bay 绕过 0.0 限幅把角色从干沙滩转进内陆草坡。
        const double max_inland_yaw =
            (min_ahead_water_ratio >= 0.36)
                ? 36.0
                : ((scene.raw_deep_ocean_ratio < 0.20 || coast.ocean_ratio < 0.30 || eff_water_dist >= 110.0)
                       ? 0.0
                       : (heading_into_bay ? 32.0 : 24.0));
        clamp_inland_yaw(yaw_dx_cmd, side, max_inland_yaw);
    }
    CameraSlewConfig cruise_slew_cfg{};
    cruise_slew_cfg.max_yaw_rate_px720_s =
        pure_yaw_patrol_active ? (pure_yaw_wall_pivot ? 960.0 : 860.0) : 950.0;
    cruise_slew_cfg.max_yaw_accel_px720_s2 =
        pure_yaw_patrol_active ? (pure_yaw_wall_pivot ? 5200.0 : 4600.0) : 5500.0;
    const double yaw_trigger_thresh =
        pure_yaw_patrol_active ? pure_yaw_pd.config().deadband_px
                               : cruise_yaw_ctrl.config().keep_dx_threshold_px;
    double applied_yaw_px = 0.0;
    if (stick.is_multitouch()) {
        if (sprint_fired) {
            // 本拍刚触发右屏疾跑点按，跳过同拍右屏转镜拖拽以彻底消除三指触控抢占。
        } else if (std::abs(yaw_dx_cmd) >= yaw_trigger_thresh) {
            const CameraSlewResult slew =
                stick.slew_camera(yaw_dx_cmd, 0.0, /*keep_contact_held=*/true, cruise_slew_cfg);
            if (slew.ok && std::abs(slew.applied_dx_720) > 0.5) {
                applied_yaw_px = slew.applied_dx_720;
                if (nav.active()) nav_trk.pending_cam_dx += slew.applied_dx_720;
                tick_cam_yaw_dx += slew.applied_dx_720;
            } else if (!slew.ok || (std::abs(yaw_dx_cmd) >= 25.0 && std::abs(slew.applied_dx_720) < std::abs(yaw_dx_cmd) * 0.35)) {
                PETIT_DBG_LOG(
                    ctx, "[PATROL_EVT] slew_warn ok=" + std::to_string(slew.ok ? 1 : 0) +
                             " req=" + std::to_string(static_cast<int>(std::lround(yaw_dx_cmd))) +
                             "px app=" + std::to_string(static_cast<int>(std::lround(slew.applied_dx_720))) +
                             "px cam=" + std::to_string(stick.is_camera_held() ? 1 : 0));
            }
        } else if ((pure_yaw_patrol_active || yaw_out.hold_release) && stick.is_camera_held()) {
            stick.release_camera(TouchReleaseReason::NormalHold);
        }
    } else if (std::abs(yaw_dx_cmd) >= 8.0) {
        const double drag_dx = std::clamp(std::round(yaw_dx_cmd), -210.0, 210.0);
        if (stick.drag_camera(drag_dx, 0.0, 4, 0.012, true)) {
            applied_yaw_px = drag_dx;
            if (nav.active()) nav_trk.pending_cam_dx += drag_dx;
            tick_cam_yaw_dx += drag_dx;
        }
    }
    (void)applied_yaw_px;
    PETIT_IF_DEBUG(
    if (cruise_ok && (now - last_patrol_telemetry_log_t) >= 2.0) {
        last_patrol_telemetry_log_t = now;
        const double tel_el = std::max(1.0, now - start_t);
        auto round_i = [](double v) { return static_cast<int>(std::lround(v)); };
        const int mot_x10 = round_i(last_land_mad * 10.0);
        const bool vis_spr = ts.frame_vis_sprinting;
        PETIT_DBG_LOG(
            ctx, std::string("[PATROL] t=") + std::to_string(round_i(tel_el)) +
                     "s side=" + (side == OceanSide::Left ? "L" : "R") +
                     " tidal=" + std::to_string(scene.on_tidal_flat ? 1 : 0) +
                     " 海面视野占比=" + std::to_string(round_i(coast.ocean_ratio * 100.0)) +
                     "% oc=" + std::to_string(round_i(coast.ocean_ratio * 100.0)) +
                     "% deep=" + std::to_string(round_i(scene.raw_deep_ocean_ratio * 100.0)) +
                     "% tr=" + std::to_string(round_i(scene.tidal_ratio * 100.0)) +
                     "% dist=" + std::to_string(round_i(raw_ocean_dist_px)) +
                     "px gdist=" + std::to_string(round_i(guard_ocean_dist_px)) +
                     "px lane=" + std::to_string(round_i(contour_plan->dist_to_lane_px)) +
                     "px b=" + std::to_string(round_i(eff_b)) +
                     "° pb=" + std::to_string(round_i(contour_plan->preview_bearing_deg)) +
                     "° cfg_spr=" + std::to_string(cfg.effective_continuous_sprint() ? 1 : 0) +
                     " sm=" + std::string(patrol_sprint_mode_name(cfg.effective_sprint_mode())) +
                     " vis_spr=" + std::to_string(vis_spr ? 1 : 0) +
                     " rearm=" + std::to_string(sprint_state.needs_rearm ? 1 : 0) +
                     " fired=" + std::to_string(sprint_fired ? 1 : 0) +
                     " taps=" + std::to_string(sprint_state.tap_count) +
                     " rate=" + std::to_string(round_i(res.total_catches * 3600.0 / tel_el)) + "/h" +
                     " walk=" + std::to_string(round_i((desired_walk_angle - kFwdAngle) * 180.0 / VirtualJoystick::kPi)) +
                     "° yaw=" + std::to_string(round_i(pure_yaw_patrol_active ? yaw_dx_cmd : yaw_out.yaw_dx_px)) + "px" +
                     " app=" + std::to_string(round_i(applied_yaw_px)) + "px" +
                     " sm_b=" + std::to_string(round_i(yaw_out.smoothed_bearing_deg)) +
                     "° db=" + std::to_string(round_i(yaw_out.dist_bias_deg)) +
                     "° oab=" + std::to_string(round_i(yaw_out.ocean_area_bias_deg)) +
                     "° ff=" + std::to_string(round_i(yaw_out.feedforward_deg)) + "°" +
                     " urg=" + std::to_string(yaw_out.urgent ? 1 : 0) +
                     " safe=" + std::to_string(yaw_out.safety_pass_through ? 1 : 0) +
                     " cam=" + std::to_string(stick.is_camera_held() ? 1 : 0) +
                     " fw=" + std::to_string(round_i(coast.feet_water_ratio * 100.0)) +
                     "% aw=" + std::to_string(round_i(coast.ahead_corridor_water_ratio * 100.0)) + "%" +
                     " mad=" + std::to_string(mot_x10 / 10) + "." + std::to_string(std::abs(mot_x10) % 10) +
                     " sh=" + std::to_string(round_i(last_land_shift)) + "px" +
                     " spr_ok=" + std::to_string(allow_sprint_now ? 1 : 0) +
                     " hold=" + std::to_string(stick.is_move_outer_ring_held(kSprintMinOuterRatio) ? 1 : 0) +
                     " ut=" + std::to_string(res.turnarounds) +
                     " by=" + std::to_string(res.obstacle_bypasses));
    }
    );
    // 防卡墙快退脱困：仅在有效陆地样本且已确认非断触（亮黄圈疾跑或已重按过左摇杆）、无近期前向推进且不在浅滩/重按观察窗内，
    // 持续满推但陆地画面几乎零位移（mad<2.2 且 sh<=4px）连续 6 拍，立即后退离墙并掉头，避免贴岩壁/栏杆干磨 6~15s。
    if (commanded_walk && !pier_any_nearby && !scene.on_tidal_flat &&
        last_land_ok && (vis_sprinting_now_pre || joy_reseated_since_move) &&
        !place_reseated_since_progress && !last_step_had_fwd_scroll &&
        (now - last_orb_real_progress_t) > 3.0 && (now - start_t) >= 4.0 &&
        last_land_mad < 2.2 && last_land_shift <= 4.0) {
        if (++wall_stick_ticks >= 6 && !one_way && !ctx.should_stop()) {
            wall_stick_ticks = 0;
            const bool at_deep_water_corner =
                side != OceanSide::None &&
                (deep_ahead_water_ratio >= 0.22 || coast.feet_water_ratio >= 0.14 ||
                 scene.raw_deep_ocean_ratio >= 0.10);
            if ((now - last_corner_slide_t) > 15.0) {
                corner_slide_streak = 0;
            }
            if (at_deep_water_corner && corner_slide_streak < 3 && scene.inland_grass_ratio < 0.35) {
                ++corner_slide_streak;
                last_corner_slide_t = now;
                detail::emit_info(
                    ctx, "深海直角防卡死：顺向转角 80° 滑出（第 " +
                             std::to_string(corner_slide_streak) + "/3 次，保持原巡海方向、严禁错误掉头）");
                stick.release_camera(TouchReleaseReason::SharpTurn);
                stick.release_move(TouchReleaseReason::SharpTurn);
                sync_sprint_rearm_on_stick_drop();
                const double turn_seg = (side == OceanSide::Left) ? 175.0 : -175.0;
                for (int ts_i = 0; ts_i < 2 && !ctx.should_stop(); ++ts_i) {
                    if (stick.drag_camera(turn_seg, 0.0, 4, 0.015, false)) {
                        if (nav.active()) nav_trk.pending_cam_dx += turn_seg;
                    }
                    if (ts_i == 0) ctx.clock->sleep_s(0.03);
                }
                if (!ctx.should_stop()) {
                    const double slide_ang = (side == OceanSide::Left)
                                                 ? (-VirtualJoystick::kPi * 0.5 + 0.28)
                                                 : (-VirtualJoystick::kPi * 0.5 - 0.28);
                    (void)walk_coastal_guarded(
                        ctx, stick, nav, slide_ang, 0.75, side, coast_track_offset,
                        /*stop_on_ocean=*/false, /*stop_on_front_ocean=*/false,
                        /*stop_on_shore_lane=*/false, /*stop_if_ocean_lost=*/false,
                        0.02, 0.14, 3, nullptr, /*stop_on_pier=*/true, seg_ai, false, 0.90, true, true);
                }
                stall_ticks = 0;
                prev_frame = {};
                return TickFlow::ContinueTick;
            }
            PETIT_DBG_LOG(
                ctx, "[PATROL_EVT] wall_escape side=" + std::string(side == OceanSide::Left ? "L" : "R") +
                         " mad=" + std::to_string(static_cast<int>(std::lround(last_land_mad * 10.0)) / 10) +
                         " sh=" + std::to_string(static_cast<int>(std::lround(last_land_shift))) +
                         "px -> 后退离墙并执行 S-curve 掉头");
            stick.release_move(TouchReleaseReason::SharpTurn);
            sync_sprint_rearm_on_stick_drop();
            (void)stick.step_move(VirtualJoystick::kPi * 0.5, 0.85, 0.45, /*release_after=*/true);
            nav::record_kinematic_step(nav, VirtualJoystick::kPi * 0.5, 0.85, 0.45);
            do_turn_around();
            prev_frame = {};
            return TickFlow::ContinueTick;
        }
    } else if (last_land_mad >= 6.0 || last_land_shift >= 18.0) {
        wall_stick_ticks = 0;
    }
    return TickFlow::NextStep;
}

} // namespace petit::patrol_internal
