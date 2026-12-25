#include "patrol_internal.hpp"

#include <algorithm>
#include <cmath>
#include <string>

#include "petit/task_recovery.hpp"

namespace petit {

namespace detail {

// 安全步长钳制（★V33f）：当 min_floor > max_cap（如 back_rem ∈ (0.04, 0.08)）时自动收紧下界，彻底杜绝 std::clamp lo > hi UB。
double clamp_inland_bypass_elapsed_s(double dt, double min_floor, double max_cap) noexcept {
    const double hi = std::max(0.0, max_cap);
    const double lo = std::clamp(min_floor, 0.0, hi);
    return std::clamp(dt, lo, hi);
}

} // namespace detail

namespace patrol_internal {

bool return_seaward_after_bypass(TaskContext& ctx,
                                 VirtualJoystick& stick,
                                 nav::NavSession& nav,
                                 OceanSide side,
                                 double desired_offset_px,
                                 double max_duration_s,
                                 const CoastalSegmenterAI* seg_ai,
                                 double target_max_ocean_dist_px,
                                 bool stop_on_pier) {
    if (side == OceanSide::None || max_duration_s <= 0.0) return false;
    const double seaward_angle = (side == OceanSide::Left) ? VirtualJoystick::kPi : 0.0;
    const double diag_angle = (side == OceanSide::Left) ? (-VirtualJoystick::kPi * 0.75) : (-VirtualJoystick::kPi * 0.25);
    const double t0 = ctx.clock->now_s();
    int stall_cnt = 0;
    int step_idx = 0;
    int tidal_confirm_streak = 0;
    bool stalled_out = false;
    bool hit_pier = false;
    bool hit_inland_abort = false;
    bool reached_lane = false;
    bool saw_tidal_flat = false;
    double initial_grass_ratio = -1.0;
    double last_dist_px = 1e9;
    double last_ocean_r = 0.0;
    double last_deep_ocean_r = 0.0;
    Image prev_f;

    while ((ctx.clock->now_s() - t0) < max_duration_s && !ctx.should_stop()) {
        auto cap = ctx.frames->capture();
        if (!cap.ok()) break;
        const ImageView fv = cap.value.view();
        const CoastalSceneSegment sc = segment_patrol_frame(ctx, fv, seg_ai);
        if (stop_on_pier) {
            const PierObstacleState pst = analyze_pier_obstacle(sc.pier_mask_small.view());
            if (is_pier_guarded_walk_blocked(pst) || is_pier_in_side_front(pst) || pst.ahead_px >= 4000) {
                hit_pier = true;
                break;
            }
        }
        const Image surf_oc = (sc.ocean.ocean_ratio >= 0.03)
                                  ? extend_ocean_with_surf(fv, sc.ocean.mask_small.view(), sc.pier_mask_small.view())
                                  : Image{};
        const ImageView mask_v = surf_oc.empty() ? sc.ocean.mask_small.view() : surf_oc.view();
        const auto ca = analyze_coastline(mask_v, side, desired_offset_px);
        last_ocean_r = ca.ocean_ratio;
        last_deep_ocean_r = sc.raw_deep_ocean_ratio;
        if (sc.on_tidal_flat) {
            saw_tidal_flat = true;
        }
        const double front_star_grass = detail::detect_front_star_grass_ratio(
            fv, mask_v, sc.pier_mask_small.view(), sc.tidal_mask_small.view());
        const double eff_grass = std::max(sc.inland_grass_ratio, front_star_grass);
        if (initial_grass_ratio < 0.0) {
            initial_grass_ratio = eff_grass;
        }
        const bool terrain_abort_hint =
            detail::should_abort_inland_bypass_for_terrain(fv, sc, ca.ocean_ratio, /*blind_bridge_mode=*/false);

        double raw_d = 1e9, surf_d = 1e9;
        bool has_cp = false;
        bool on_lane = false;
        if (target_max_ocean_dist_px > 0.0) {
            const auto cp = plan_coastal_contour_2d(mask_v, side, sc.pier_mask_small.view(), desired_offset_px);
            has_cp = cp.has_value();
            if (has_cp) {
                raw_d = cp->player_ocean_dist_px;
                surf_d = (raw_d > target_max_ocean_dist_px)
                             ? compute_surf_aware_shore_dist_px(
                                   fv, mask_v, sc.pier_mask_small.view(), ctx.mapper, raw_d)
                             : raw_d;
            }
        } else {
            on_lane = ca.steer_err_x_720.has_value() &&
                      ((side == OceanSide::Left && *ca.steer_err_x_720 >= -85.0) ||
                       (side == OceanSide::Right && *ca.steer_err_x_720 <= 85.0));
        }
        const SeawardReturnStepDecision step_dec = evaluate_seaward_return_step(
            sc.on_tidal_flat, ca.ocean_ratio, sc.raw_deep_ocean_ratio,
            ca.front_ocean_ratio, ca.ahead_corridor_water_ratio,
            sc.beach_sand_ratio, eff_grass, sc.inland_snow_ratio, initial_grass_ratio,
            step_idx, has_cp, raw_d, surf_d, target_max_ocean_dist_px,
            target_max_ocean_dist_px <= 0.0 && ca.steer_err_x_720.has_value(), on_lane, terrain_abort_hint);
        if (has_cp) last_dist_px = step_dec.effective_dist_px;
        if (step_dec.abort_inland) {
            hit_inland_abort = true;
            break;
        }
        if (step_dec.reached_lane) {
            if (!sc.on_tidal_flat || (++tidal_confirm_streak >= 2) ||
                (sc.raw_deep_ocean_ratio >= 0.14 && ca.ocean_ratio >= 0.16)) {
                reached_lane = true;
                break;
            }
        } else {
            tidal_confirm_streak = 0;
        }
        auto check_stall_motion = [&](double min_elapsed_s) -> bool {
            if (prev_f.empty() || (ctx.clock->now_s() - t0) < min_elapsed_s) return false;
            if (symmetric_bypass_scene_motion(prev_f.view(), fv, side, sc.ocean.mask_small.view()) < 1.25) {
                if (++stall_cnt >= 3) { stalled_out = true; return true; }
            } else {
                stall_cnt = 0;
            }
            return false;
        };
        if (target_max_ocean_dist_px > 0.0 && check_stall_motion(0.10)) break;
        const bool need_pure_seaward = (target_max_ocean_dist_px > 0.0)
                                           ? (ca.ocean_ratio < 0.06 || !has_cp || last_dist_px > target_max_ocean_dist_px + 22.0)
                                           : (ca.ocean_ratio < 0.05);
        const double move_ang = need_pure_seaward ? seaward_angle : diag_angle;
        (void)stick.step_move(move_ang, 1.0, 0.12, /*release_after=*/false);
        nav::record_kinematic_step(nav, move_ang, 1.0, 0.12);
        if (target_max_ocean_dist_px <= 0.0 && check_stall_motion(0.25)) break;
        prev_f = std::move(cap.value);
        ++step_idx;
    }
    stick.release_move();
    if (hit_pier || hit_inland_abort) return false;
    if (reached_lane) return true;
    if (saw_tidal_flat) {
        // 宽浅滩场景严禁仅凭 oc>=3% 假判归岸成功，必须确认实测真实深海且未失步。
        return !stalled_out && (last_deep_ocean_r >= 0.10) && (last_ocean_r >= 0.12) &&
               (target_max_ocean_dist_px <= 0.0 || last_dist_px <= target_max_ocean_dist_px + 30.0);
    }
    if (target_max_ocean_dist_px > 0.0) {
        // 指定贴岸距离目标时必须校验真实水岸距确已收敛，严禁仅凭远海占比 >=4.5% 误报成功导致顶墙循环。
        return !stalled_out && (last_dist_px <= target_max_ocean_dist_px + 30.0);
    }
    return !stalled_out && (last_ocean_r >= 0.045);
}

// 阶梯内陆绕障 + 实时草地/雪地早停守卫 + 任意中止对称回退海侧恢复：
// - 全程记录 inland_walked_s 与 applied_yaw_dx，并在无海盲推（绕桥）或持续疾跑模式下断疾跑降幅至 0.72 控速推进；
// - 每拍检查实时草地/雪地边界早停，严禁穿透沙滩冲进内陆果树草地纵深；
// - 任意中止先回正偏航，再按 1.45x（常规 1.20x）对称补偿退回海侧并支持码头防踩（遇码头自动改斜退绕回沙滩）。
int try_inland_bypass_with_recovery(TaskContext& ctx,
                                    VirtualJoystick& stick,
                                    nav::NavSession& nav,
                                    OceanSide side,
                                    double desired_offset_px,
                                    int max_stages,
                                    double min_ocean_ratio,
                                    const CoastalSegmenterAI* seg_ai,
                                    bool continuous_sprint_active,
                                    bool avoid_pier) {
    const bool blind_bridge_mode = (min_ocean_ratio <= 0.01);
    const int stage_limit = std::clamp(max_stages, 0, blind_bridge_mode ? 2 : 3);
    if (side == OceanSide::None || stage_limit <= 0) return 0;
    struct StickReleaseGuard {
        VirtualJoystick& stick_ref;
        ~StickReleaseGuard() noexcept { stick_ref.release_move(); }
    } exit_guard{stick};
    stick.release_move();

    const double inland_angle = (side == OceanSide::Left) ? 0.0 : VirtualJoystick::kPi;
    const double seaward_angle = (side == OceanSide::Left) ? VirtualJoystick::kPi : 0.0;
    const double back_inland_angle = (side == OceanSide::Left) ? (VirtualJoystick::kPi * 0.25) : (VirtualJoystick::kPi * 0.75);
    const double back_seaward_angle = (side == OceanSide::Left) ? (VirtualJoystick::kPi * 0.75) : (VirtualJoystick::kPi * 0.25);
    const double fwd_angle = -VirtualJoystick::kPi * 0.5;
    const double inland_yaw = (side == OceanSide::Left) ? 55.0 : -55.0;

    // 入口预检：若进入前已触及内陆草地/雪地边界，严禁继续向内陆盲推，直接带码头保护向海回拉返回。
    if (auto pre_cap = ctx.frames->capture(); pre_cap.ok() && !pre_cap.value.empty()) {
        const ImageView pfv = pre_cap.value.view();
        const CoastalSceneSegment psc = segment_patrol_frame(ctx, pfv, seg_ai);
        if (detail::should_abort_inland_bypass_for_terrain(pfv, psc, psc.ocean.ocean_ratio, blind_bridge_mode)) {
            detail::emit_warn(ctx, "当前已逼近内陆草地/雪地边界，中止深内陆绕行并向海侧回拉……");
            (void)return_seaward_after_bypass(ctx, stick, nav, side, desired_offset_px, 1.4, seg_ai, 0.0, avoid_pier);
            return 0;
        }
    }

    if ((blind_bridge_mode || continuous_sprint_active) && !ctx.should_stop()) {
        // 断开持续疾跑惯性，后续内陆横推统一降幅至 0.72 步行控速，防止高移速一脚冲穿宽沙滩。
        stick.set_sprinting_state(false);
        ctx.clock->sleep_s(0.08);
        if (ctx.should_stop()) return 0;
    }

    const double inland_mag = (blind_bridge_mode || continuous_sprint_active) ? 0.72 : 1.0;
    const double inland_step_s = (blind_bridge_mode || continuous_sprint_active) ? 0.08 : 0.10;
    const double sprint_dur_scale = continuous_sprint_active ? 0.80 : 1.0;
    // 无海盲推（木码头深内陆绕桥）累计内陆横推封顶 1.85s（仍受实时草地/雪地早停保护），兼顾宽码头+灯塔绕行纵深。
    const double max_total_inland_s = blind_bridge_mode ? 1.85 : 2.20;

    double applied_yaw_dx = 0.0;
    double inland_walked_s = 0.0;

    auto unwind_yaw = [&]() {
        if (std::abs(applied_yaw_dx) > 1e-3 && !ctx.should_stop()) {
            (void)stick.drag_camera(-applied_yaw_dx, 0.0, 3, 0.015, false);
            nav::record_cam_drag_yaw(nav, -applied_yaw_dx);
            applied_yaw_dx = 0.0;
        }
    };

    auto step_off_pier_if_needed = [&](const PierObstacleState& pst) {
        if (ctx.should_stop()) return;
        const bool on_or_hugging_pier =
            is_pier_guarded_walk_blocked(pst) || is_pier_in_side_front(pst) || pst.ahead_px >= 4000;
        if (!on_or_hugging_pier) return;
        const int eff_feet_px = std::max(pst.near_feet_px, pst.under_feet_px);
        detail::emit_warn(ctx, "深内陆绕桥末检仍存在木码头/甲板威胁（前方 " +
                                   std::to_string(pst.ahead_px / 1000) + "k，脚下 " +
                                   std::to_string(eff_feet_px / 1000) +
                                   "k），禁止误报成功并沿后内陆撤离甲板……");
        const bool need_jump = (eff_feet_px >= 2000 || pst.in_no_go_zone);
        const double escape_dur = need_jump ? 0.55 : 0.38;
        (void)walk_coastal_guarded(ctx, stick, nav, back_inland_angle, escape_dur, side, desired_offset_px,
                                   /*stop_on_ocean=*/false, /*stop_on_front_ocean=*/false,
                                   /*stop_on_shore_lane=*/false, /*stop_if_ocean_lost=*/false,
                                   0.0, 0.10, 3, nullptr, /*stop_on_pier=*/false, seg_ai, false,
                                   inland_mag, /*stop_on_inland_terrain=*/true,
                                   /*blind_bridge_terrain_guard=*/true);
        if (need_jump && !ctx.should_stop()) {
            (void)stick.tap_slot("jump_button", 0.04);
        }
    };

    auto abort_and_recover = [&](bool hit_inland_terrain = false) -> int {
        if (ctx.should_stop()) return 0;
        if (hit_inland_terrain) {
            detail::emit_warn(ctx, "深内陆绕障触及内陆草地/雪地边界立即早停，对称回退海侧……");
        }
        unwind_yaw();
        if (avoid_pier && !hit_inland_terrain && !ctx.should_stop()) {
            // 若中止瞬间已经贴近或踏上木码头/甲板，严禁再向海侧回推把角色送进甲板深处，改沿后内陆下坡撤离。
            if (auto ab_cap = ctx.frames->capture(); ab_cap.ok() && !ab_cap.value.empty()) {
                const CoastalSceneSegment ab_sc = segment_patrol_frame(ctx, ab_cap.value.view(), seg_ai);
                const PierObstacleState ab_pst = analyze_pier_obstacle(ab_sc.pier_mask_small.view());
                if (is_pier_guarded_walk_blocked(ab_pst) || is_pier_in_side_front(ab_pst)) {
                    step_off_pier_if_needed(ab_pst);
                    return 0;
                }
            }
        }
        if (inland_walked_s > 0.0 && !ctx.should_stop()) {
            const double ret_scale = (continuous_sprint_active || blind_bridge_mode) ? 1.45 : 1.20;
            const double ret_dur = std::clamp(inland_walked_s * ret_scale + 0.25, 0.45, 2.8);
            const auto ret_st = walk_coastal_guarded(ctx, stick, nav, seaward_angle, ret_dur, side, desired_offset_px,
                                                     /*stop_on_ocean=*/false, /*stop_on_front_ocean=*/true,
                                                     /*stop_on_shore_lane=*/true, /*stop_if_ocean_lost=*/false,
                                                     0.075, 0.12, 3, nullptr, /*stop_on_pier=*/avoid_pier, seg_ai);
            if (ret_st == GuardWalkStatus::Pier && !ctx.should_stop()) {
                // 正向回海遇木码头禁区时改沿「后+海」斜退，绕回码头后方沙滩水线且 0 踩码头。
                const double back_ret_dur = std::clamp(inland_walked_s * 1.15 + 0.35, 0.55, 2.2);
                (void)walk_coastal_guarded(ctx, stick, nav, back_seaward_angle, back_ret_dur, side, desired_offset_px,
                                           false, true, true, false, 0.075, 0.12, 3, nullptr,
                                           /*stop_on_pier=*/true, seg_ai);
            }
            if (!ctx.should_stop()) {
                if (auto post_cap = ctx.frames->capture(); post_cap.ok() && !post_cap.value.empty()) {
                    const CoastalSceneSegment post_sc = segment_patrol_frame(ctx, post_cap.value.view(), seg_ai);
                    if (post_sc.ocean.ocean_ratio < 0.04) {
                        (void)return_seaward_after_bypass(ctx, stick, nav, side, desired_offset_px, 1.4, seg_ai, 0.0,
                                                          avoid_pier);
                    }
                }
            }
        }
        return 0;
    };

    // 初始斜退脱钩。
    const double init_dur = (blind_bridge_mode ? 0.22 : 0.30) * sprint_dur_scale;
    double dt_init = 0.0;
    bool hit_terrain_init = false;
    const auto r_init = walk_coastal_guarded(ctx, stick, nav, back_inland_angle, init_dur, side, desired_offset_px,
                                             false, false, false, true, min_ocean_ratio, inland_step_s, 3, &dt_init,
                                             false, seg_ai, false, inland_mag,
                                             /*stop_on_inland_terrain=*/true,
                                             /*blind_bridge_terrain_guard=*/blind_bridge_mode, &hit_terrain_init);
    if (r_init == GuardWalkStatus::Stopped) return 0;
    if (r_init == GuardWalkStatus::OceanLost) {
        inland_walked_s += detail::clamp_inland_bypass_elapsed_s(dt_init, 0.12, init_dur);
        return abort_and_recover(hit_terrain_init);
    }
    if (r_init != GuardWalkStatus::Done && r_init != GuardWalkStatus::Stalled) return 0;
    if (r_init == GuardWalkStatus::Done) {
        inland_walked_s += init_dur;
    } else {
        inland_walked_s += detail::clamp_inland_bypass_elapsed_s(dt_init, 0.0, init_dur);
    }

    const std::array<std::pair<double, double>, 3> stages =
        blind_bridge_mode
            ? std::array<std::pair<double, double>, 3>{{{0.42, 0.80}, {0.48, 1.15}, {0.0, 0.0}}}
            : std::array<std::pair<double, double>, 3>{{{0.35, 0.90}, {0.65, 1.40}, {0.75, 1.70}}};
    for (int idx = 0; idx < stage_limit; ++idx) {
        const auto [raw_inland_dur, fwd_dur] = stages[static_cast<std::size_t>(idx)];
        if (raw_inland_dur <= 1e-3 || fwd_dur <= 1e-3) {
            break;
        }
        if (idx > 0) {
            const double back_rem = std::min((blind_bridge_mode ? 0.18 : 0.25) * sprint_dur_scale,
                                             std::max(0.0, max_total_inland_s - inland_walked_s));
            if (back_rem <= 0.04) {
                return abort_and_recover();
            }
            double dt_b = 0.0;
            bool hit_terrain_b = false;
            const auto rb = walk_coastal_guarded(ctx, stick, nav, back_inland_angle, back_rem, side, desired_offset_px,
                                                 false, false, false, true, min_ocean_ratio, inland_step_s, 3, &dt_b,
                                                 false, seg_ai, false, inland_mag,
                                                 /*stop_on_inland_terrain=*/true,
                                                 /*blind_bridge_terrain_guard=*/blind_bridge_mode, &hit_terrain_b);
            if (rb == GuardWalkStatus::Done) inland_walked_s += back_rem;
            else if (rb == GuardWalkStatus::OceanLost) {
                inland_walked_s += detail::clamp_inland_bypass_elapsed_s(dt_b, 0.08, back_rem);
            } else if (rb == GuardWalkStatus::Stalled) {
                inland_walked_s += detail::clamp_inland_bypass_elapsed_s(dt_b, 0.0, back_rem);
            }
            if (rb == GuardWalkStatus::Stopped || rb == GuardWalkStatus::OceanLost) {
                return abort_and_recover(hit_terrain_b);
            }
        }

        const double inland_dur = std::min(raw_inland_dur * sprint_dur_scale,
                                           std::max(0.0, max_total_inland_s - inland_walked_s));
        if (inland_dur <= 0.04) {
            return abort_and_recover();
        }
        double dt_in = 0.0;
        bool hit_terrain_in = false;
        const auto rin = walk_coastal_guarded(ctx, stick, nav, inland_angle, inland_dur, side, desired_offset_px,
                                              false, false, false, true, min_ocean_ratio, inland_step_s, 3, &dt_in,
                                              false, seg_ai, false, inland_mag,
                                              /*stop_on_inland_terrain=*/true,
                                              /*blind_bridge_terrain_guard=*/blind_bridge_mode, &hit_terrain_in);
        if (rin == GuardWalkStatus::OceanLost) {
            inland_walked_s += detail::clamp_inland_bypass_elapsed_s(dt_in, 0.35 * inland_dur, inland_dur);
            return abort_and_recover(hit_terrain_in);
        }
        if (rin == GuardWalkStatus::Stopped) return abort_and_recover();

        bool inland_blocked_deep = false;
        if (rin != GuardWalkStatus::Done) {
            inland_walked_s += detail::clamp_inland_bypass_elapsed_s(dt_in, 0.0, inland_dur);
            // Stalled 也可能只是被石头顶住；先继续尝试前进腿，让 P1-2 的内陆偏移真正生效。
            inland_blocked_deep = true;
        } else {
            inland_walked_s += inland_dur;
        }

        if (avoid_pier && !ctx.should_stop()) {
            // 绕桥前走腿前硬复检木坡道包络：若坡道仍封锁中线或侧隙不足 50px，先有界补一段纯内陆横移；
            // 若仍未清出包络则直接安全中止撤离，严禁仅横移 ~0.2-0.3s 就直推 0.8s 爬上木坡道中段。
            auto pier_blocks_fwd_leg = [&](const PierObstacleState& pst_chk) -> bool {
                if (is_pier_guarded_walk_blocked(pst_chk)) return true;
                if (pst_chk.total_px < 3500) return false;
                const PierPhase1MoveDecision p1_chk =
                    evaluate_pier_phase1_step(side, pst_chk, /*prev_shifting_inland=*/true,
                                              /*seen_pier_beside=*/true, /*forward_s=*/0.0, /*stall_cnt=*/0);
                return !p1_chk.cleared_pier && (p1_chk.wide_wall_ahead || p1_chk.clearance_px < 50.0);
            };
            auto check_fwd_pier_blocked = [&]() -> int {
                auto fc = ctx.frames->capture();
                if (!fc.ok() || fc.value.empty()) return -1;
                const CoastalSceneSegment fsc = segment_patrol_frame(ctx, fc.value.view(), seg_ai);
                const PierObstacleState fpst = analyze_pier_obstacle(fsc.pier_mask_small.view());
                return pier_blocks_fwd_leg(fpst) ? 1 : 0;
            };
            int blk = check_fwd_pier_blocked();
            if (blk < 0) return abort_and_recover();
            if (blk > 0 && !inland_blocked_deep) {
                const double extra_inland = std::min(0.42 * sprint_dur_scale,
                                                     std::max(0.0, max_total_inland_s - inland_walked_s));
                if (extra_inland > 0.06) {
                    double dt_ex = 0.0;
                    bool hit_terrain_ex = false;
                    const auto rex = walk_coastal_guarded(ctx, stick, nav, inland_angle, extra_inland, side,
                                                          desired_offset_px, false, false, false, true,
                                                          min_ocean_ratio, inland_step_s, 3, &dt_ex, false, seg_ai,
                                                          false, inland_mag, /*stop_on_inland_terrain=*/true,
                                                          /*blind_bridge_terrain_guard=*/blind_bridge_mode,
                                                          &hit_terrain_ex);
                    if (rex == GuardWalkStatus::OceanLost) {
                        inland_walked_s += detail::clamp_inland_bypass_elapsed_s(dt_ex, 0.35 * extra_inland, extra_inland);
                        return abort_and_recover(hit_terrain_ex);
                    }
                    if (rex == GuardWalkStatus::Stopped) return abort_and_recover();
                    inland_walked_s +=
                        (rex == GuardWalkStatus::Done)
                            ? extra_inland
                            : detail::clamp_inland_bypass_elapsed_s(dt_ex, 0.0, extra_inland);
                    blk = check_fwd_pier_blocked();
                    if (blk < 0) return abort_and_recover();
                }
            }
            if (blk > 0) {
                return abort_and_recover();
            }
        }

        if (idx <= 1) {
            (void)stick.drag_camera(inland_yaw, 0.0, 3, 0.015, false);
            nav::record_cam_drag_yaw(nav, inland_yaw);
            applied_yaw_dx += inland_yaw;
            ctx.clock->sleep_s(0.06);
            if (ctx.should_stop()) return 0;
        }

        const double fwd_mag = (blind_bridge_mode || continuous_sprint_active) ? 0.80 : 1.0;
        bool hit_terrain_f = false;
        const auto rf = walk_coastal_guarded(ctx, stick, nav, fwd_angle, fwd_dur, side, desired_offset_px,
                                             false, true, false, true, min_ocean_ratio, 0.10, 3, nullptr,
                                             /*stop_on_pier=*/avoid_pier, seg_ai, false, fwd_mag,
                                             /*stop_on_inland_terrain=*/true,
                                             /*blind_bridge_terrain_guard=*/blind_bridge_mode, &hit_terrain_f);
        if (rf == GuardWalkStatus::Stopped || rf == GuardWalkStatus::OceanLost) {
            return abort_and_recover(hit_terrain_f);
        }
        if (!avoid_pier && rf == GuardWalkStatus::Ocean && !ctx.should_stop()) {
            // R20-C：非码头浅滩凹湾轻绕前走腿遇前方海面安全停步时，复抓 1 帧确认处于浅滩且无巨石死角，
            // 保留当前内陆偏转角（跳过 unwind_yaw 与 return_seaward_after_bypass）直接交回巡海。
            if (auto oc_cap = ctx.frames->capture(); oc_cap.ok() && !oc_cap.value.empty()) {
                const ImageView oc_fv = oc_cap.value.view();
                const CoastalSceneSegment sc_oc = segment_patrol_frame(ctx, oc_fv, seg_ai);
                Image oc_steer = extend_ocean_with_surf(
                    oc_fv, sc_oc.ocean.mask_small.view(), sc_oc.pier_mask_small.view());
                if (oc_steer.empty()) {
                    oc_steer = sc_oc.ocean.mask_small.clone();
                }
                oc_steer = coastal::CoastalContourTracker::apply_mobile_hud_mask(oc_steer.view(), ctx.mapper);
                const Close3DBoulderHit oc_b3d =
                    detect_close_3d_boulder_block(oc_fv, oc_steer.view(), sc_oc.pier_mask_small.view());
                if (detail::should_accept_tidal_bypass_ocean_turn(avoid_pier, sc_oc, oc_b3d, side)) {
                    detail::emit_info(
                        ctx, "浅滩凹湾轻绕前走遇水安全收步，保留内陆偏转角直接交回巡海");
                    return idx + 1;
                }
            }
        }
        if (rf == GuardWalkStatus::Done) {
            unwind_yaw();
            if (ctx.should_stop()) return 0;

            bool pre_off_lane_inland = false;
            if (avoid_pier) {
                auto pre_chk = ctx.frames->capture();
                if (!pre_chk.ok() || pre_chk.value.empty()) {
                    return 0;
                }
                const CoastalSceneSegment sc_pre = segment_patrol_frame(ctx, pre_chk.value.view(), seg_ai);
                const PierObstacleState pst_pre = analyze_pier_obstacle(sc_pre.pier_mask_small.view());
                if (!is_pier_clear_for_inland_bypass_success(pst_pre)) {
                    if (is_pier_guarded_walk_blocked(pst_pre)) {
                        step_off_pier_if_needed(pst_pre);
                        return 0;
                    }
                    // 第 1 阶前走完结仍见侧前木码头且内陆未受阻时深化至第 2 阶绕行；否则拒绝报成功并撤离。
                    if (idx + 1 < stage_limit && !inland_blocked_deep) {
                        continue;
                    }
                    step_off_pier_if_needed(pst_pre);
                    return 0;
                }
                const auto ca_pre = analyze_coastline(sc_pre.ocean.mask_small.view(), side, desired_offset_px);
                pre_off_lane_inland =
                    ca_pre.ocean_ratio < 0.14 || !ca_pre.steer_err_x_720.has_value() ||
                    (side == OceanSide::Left && *ca_pre.steer_err_x_720 < -85.0) ||
                    (side == OceanSide::Right && *ca_pre.steer_err_x_720 > 85.0);
            }

            bool need_seaward = (idx >= 1) || blind_bridge_mode || pre_off_lane_inland;
            if (!need_seaward && !avoid_pier) {
                if (auto chk = ctx.frames->capture(); chk.ok()) {
                    const CoastalSceneSegment sc_chk = segment_patrol_frame(ctx, chk.value.view(), seg_ai);
                    const auto ca_chk = analyze_coastline(sc_chk.ocean.mask_small.view(), side, desired_offset_px);
                    const bool off_lane_inland =
                        ca_chk.ocean_ratio < 0.14 || !ca_chk.steer_err_x_720.has_value() ||
                        (side == OceanSide::Left && *ca_chk.steer_err_x_720 < -85.0) ||
                        (side == OceanSide::Right && *ca_chk.steer_err_x_720 > 85.0);
                    if (off_lane_inland) need_seaward = true;
                }
            }
            if (need_seaward) {
                (void)return_seaward_after_bypass(ctx, stick, nav, side, desired_offset_px,
                                                  (idx >= 1) ? 2.8 : 1.6, seg_ai, 0.0, avoid_pier);
            }
            if (ctx.should_stop()) return 0;

            // avoid_pier==true 终检硬门禁：即便外海 oc=17..33% 清晰可见，只要仍处于甲板/禁区/侧前码头威胁下，
            // 严禁报「深内陆绕桥成功」，必须按失败撤离甲板！
            if (avoid_pier) {
                auto post_chk = ctx.frames->capture();
                if (!post_chk.ok() || post_chk.value.empty()) {
                    return 0;
                }
                const CoastalSceneSegment sc_post = segment_patrol_frame(ctx, post_chk.value.view(), seg_ai);
                const PierObstacleState pst_post = analyze_pier_obstacle(sc_post.pier_mask_small.view());
                if (!is_pier_clear_for_inland_bypass_success(pst_post)) {
                    step_off_pier_if_needed(pst_post);
                    return 0;
                }
            }
            return idx + 1;
        }
        if (inland_blocked_deep) return abort_and_recover();
    }
    return abort_and_recover();
}

} // namespace patrol_internal

namespace detail {

int run_inland_bypass_with_recovery_for_test(TaskContext& ctx,
                                             VirtualJoystick& stick,
                                             nav::NavSession& nav,
                                             OceanSide side,
                                             double desired_offset_px,
                                             int max_stages,
                                             double min_ocean_ratio,
                                             const CoastalSegmenterAI* seg_ai,
                                             bool continuous_sprint_active,
                                             bool avoid_pier) {
    return patrol_internal::try_inland_bypass_with_recovery(
        ctx, stick, nav, side, desired_offset_px, max_stages, min_ocean_ratio, seg_ai,
        continuous_sprint_active, avoid_pier);
}

} // namespace detail

} // namespace petit
