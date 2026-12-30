#include "pond_session.hpp"

#include <algorithm>
#include <cmath>
#include <numbers>
#include <string>
#include <vector>

namespace petit::pond_internal {

void PondPatrolSession::recover_or_alt_retry_aim(PondAimAttemptCtx& ac,
                                                 AimCastOutcome& aim,
                                                 double aim_t0,
                                                 double aim_budget_s) {
    recovery_walked_this_tick = false;
    aim_recovery_verified_idle_this_tick = false;
    auto& confirmed_scene = ac.cc.confirmed_scene;
    auto& confirmed_route = ac.cc.confirmed_route;
    auto& confirmed_fish = ac.cc.confirmed_fish;

    double clamp_bob_fish_dist_720 =
        (aim.final_bobber.x > 0 && aim.final_fish.x > 0)
            ? (distance(aim.final_bobber, aim.final_fish) / std::max(0.25, ctx.mapper->scale()))
            : 1e9;
    bool far_unreach_clamp =
        aim.clamped &&
        (cfg.route_material == "white_line" || clamp_bob_fish_dist_720 > 60.0);
    bool wl_force_skip_red = false;
    bool wl_soft_near_clamp = false;
    bool wl_has_closer_alt_fish = false;
    bool wl_sector_realign_retried = false;
    PondClampRecoveryPlan clamp_recovery{};

    // 1. 若仅因物理限幅取消（非红球/非虚线），先检查原地脚边 <=235px 是否已有另一条可达近鱼；
    //    若无近鱼则执行闭环限幅几何诊断与单次朝鱼转正重瞄自愈。
    if (!aim.cast_released && far_unreach_clamp &&
        !aim.invalid_knob_early_abort && !aim.dashed_aborted &&
        !aim.stamina_exhausted && cfg.route_material == "white_line") {
        const double alt_s = std::max(0.25, ctx.mapper->scale());
        const Point cur_t = center(ac.tracked);
        const double chk_now = ctx.clock->now_s();
        for (const auto& cf_item : confirmed_fish) {
            const Point cp = center(cf_item);
            if (distance(cp, cur_t) <= 65.0 * alt_s ||
                distance(cp, ac.initial_locked_pt) <= 65.0 * alt_s) {
                continue;
            }
            if (distance(cp, confirmed_route.feet) / alt_s > 235.0) continue;
            if (cfg.auto_lock_pitch && locked_water_side != 0) {
                const double alt_opp_dx_720 =
                    -static_cast<double>(cp.x - confirmed_route.feet.x) *
                    static_cast<double>(locked_water_side) / alt_s;
                if (alt_opp_dx_720 > hot_tuning.opposite_side_max_dx_720) continue;
            }
            if (fail_skip_zone.contains(cp, cf_item.is_gold, chk_now, alt_s)) continue;
            if (!wl_fish_reachable_effective(
                    cf_item, confirmed_route.feet, alt_s, confirmed_scene, confirmed_route.mask.view())) {
                continue;
            }
            if (!is_safe_target(confirmed_scene, *ctx.mapper, confirmed_route.feet,
                                cp, confirmed_route.mask.view(), 0.0, &nav_profile)) {
                continue;
            }
            wl_has_closer_alt_fish = true;
            break;
        }
        clamp_recovery = assess_pond_clamp_recovery(PondClampRecoveryInput{
            /*pre_aim_feet=*/confirmed_route.feet,
            /*pre_aim_fish=*/cur_t,
            /*initial_bobber=*/aim.initial_bobber,
            /*initial_fish=*/aim.initial_fish,
            /*final_fish=*/aim.final_fish,
            /*scale=*/alt_s,
            /*heading=*/heading,
            /*locked_water_side=*/locked_water_side,
            /*min_misalign_deg=*/hot_tuning.sector_clamp_realign_min_deg,
            /*inner_blind_max_dist_720=*/hot_tuning.inner_blind_zone_max_dist_720,
            /*max_catchable_dist_720=*/std::min(tuning.wl_max_fish_dist_720, 330.0),
            /*enable_realign=*/hot_tuning.enable_sector_clamp_realign,
            /*already_retried=*/false,
        });
        const double first_aim_elapsed_s = std::max(0.0, ctx.clock->now_s() - aim_t0);
        if (!wl_has_closer_alt_fish &&
            !should_skip_clamp_retry_after_heavy_cancel(first_aim_elapsed_s) &&
            clamp_recovery.action == PondClampRecoveryAction::RealignBodyAndRetryOnce &&
            !frames.failed() && !ctx.should_stop() &&
            deadline - ctx.clock->now_s() >= 2.8) {
            double safe_realign_ang = clamp_recovery.realign_angle_rad;
            bool realign_water_ok = true;
            if (locked_water_side != 0 && pond_scene_water_valid(confirmed_scene)) {
                const double water_normal =
                    heading + static_cast<double>(locked_water_side) * (std::numbers::pi * 0.5);
                const double rel_deg =
                    std::remainder(safe_realign_ang - water_normal, 2.0 * std::numbers::pi) *
                    (180.0 / std::numbers::pi);
                if (std::abs(rel_deg) > 95.0 &&
                    !ray_hits_water(confirmed_scene.water.mask_small.view(), confirmed_scene.size,
                                    confirmed_route.feet, safe_realign_ang, alt_s,
                                    /*include_far_probe=*/true)) {
                    realign_water_ok = false;
                }
            }
            if (realign_water_ok) {
                double realign_mag =
                    std::clamp(std::max(hot_tuning.pre_cast_turn_min_mag + 0.04, 0.58), 0.52, 0.62);
                if (clamp_recovery.cap_realign_gentle_mag) {
                    realign_mag = std::min(realign_mag, 0.52);
                }
                const double realign_dur =
                    std::clamp(hot_tuning.pre_cast_turn_large_dur_s, 0.135, 0.175);
                const double realign_settle =
                    std::clamp(hot_tuning.pre_cast_turn_settle_s + 0.015, 0.045, 0.10);
                if (stick.step_move(safe_realign_ang, realign_mag, realign_dur, /*release_after=*/true)) {
                    detail::emit_info(
                        ctx, "白线扇区限幅闭环自愈（实测偏角 " +
                                 std::to_string(static_cast<int>(std::lround(clamp_recovery.measured_angle_err_deg))) +
                                 "°, 距脚 " +
                                 std::to_string(static_cast<int>(std::lround(clamp_recovery.measured_fish_dist_720))) +
                                 "px），朝鱼实向转正后单次重瞄");
                    last_move_angle = safe_realign_ang;
                    if (!ctx.should_stop()) ctx.clock->sleep_s(realign_settle);
                    // Run 78 坐标系隔离不变量：恢复进瞄前巡逻锚点 initial_locked_pt，严禁用瞄准态平移坐标覆写。
                    const Point patrol_anchor =
                        resolve_patrol_skip_zone_point(ac.initial_locked_pt, center(ac.tracked));
                    ac.tracked.cx = patrol_anchor.x;
                    ac.tracked.cy = patrol_anchor.y;
                    const bool realign_rematched = reacquire_fish_after_align(
                        ac, /*force_resegment=*/false, /*resegment_on_retry=*/true, /*relax_opp_dx=*/true);
                    if (realign_rematched) {
                        ac.initial_locked_pt = center(ac.tracked);
                    }
                    if (realign_rematched && !frames.failed() && !ctx.should_stop() &&
                        deadline - ctx.clock->now_s() >= 1.6) {
                        wl_sector_realign_retried = true;
                        ac.reset_live_attempt();
                        double realign_budget_s = 0.0;
                        aim = invoke_pond_aim_attempt(ac, 2.4, realign_budget_s, /*pass_player_feet=*/true);
                        clamp_bob_fish_dist_720 =
                            (aim.final_bobber.x > 0 && aim.final_fish.x > 0)
                                ? (distance(aim.final_bobber, aim.final_fish) / std::max(0.25, ctx.mapper->scale()))
                                : 1e9;
                        far_unreach_clamp =
                            aim.clamped &&
                            (cfg.route_material == "white_line" || clamp_bob_fish_dist_720 > 60.0);
                    } else {
                        PETIT_DBG_LOG(ctx, "[白线闭环自愈] 转正后未重匹配到目标鱼影，回退常规限幅脱困");
                    }
                } else {
                    detail::emit_warn(ctx, "白线扇区限幅闭环自愈触控下发失败，未能执行转正移步");
                }
            }
        }
    }

    // 2. 判定近岸首次软限幅与连续红球计数。
    if (!aim.cast_released && !frames.failed() && !ctx.should_stop() && !aim.stamina_exhausted) {
        const bool legacy_near_soft =
            aim.clamped && hot_tuning.near_clamp_soft_retry_dist_720 > 0.0 &&
            clamp_bob_fish_dist_720 <= hot_tuning.near_clamp_soft_retry_dist_720;
        const bool inner_blind_soft =
            aim.clamped && !wl_sector_realign_retried &&
            clamp_recovery.action == PondClampRecoveryAction::TangentialSoftStep;
        if (cfg.route_material == "white_line" && (legacy_near_soft || inner_blind_soft)) {
            const double clamp_now_s = ctx.clock->now_s();
            wl_consec_near_clamps =
                ((clamp_now_s - wl_last_near_clamp_t) <= 10.0) ? (wl_consec_near_clamps + 1) : 1;
            wl_last_near_clamp_t = clamp_now_s;
            if (wl_consec_near_clamps == 1) {
                wl_soft_near_clamp = true;
            } else {
                wl_consec_near_clamps = 0;
            }
        }
        if (cfg.route_material == "white_line" && aim.invalid_knob_early_abort) {
            const double red_now_s = ctx.clock->now_s();
            wl_consec_red_knobs =
                ((red_now_s - wl_last_red_knob_t) <= 10.0) ? (wl_consec_red_knobs + 1) : 1;
            wl_last_red_knob_t = red_now_s;
            if (wl_consec_red_knobs >= 2) {
                wl_consec_red_knobs = 0;
                wl_force_skip_red = true;
            }
        }
    }

    const double aim_elapsed_s = ctx.clock->now_s() - aim_t0;
    const bool aim_timed_out = !aim.cast_released && aim_elapsed_s >= aim_budget_s * 0.90;
    fast_aim_window.observe(
        ac.tracked, geometry, aim.cast_released && aim.hit_fish, aim_timed_out, aim_elapsed_s);

    // 3. 记录主抛取消诊断、Run 78 巡逻视角跳过区与审计。
    std::vector<Point> stop_cancelled_pts;
    if (!aim.cast_released && !frames.failed() && !ctx.should_stop() &&
        !aim.stamina_exhausted &&
        aim.status != AimCastStatus::Stopped && aim.status != AimCastStatus::CaptureFailed) {
        detail::emit_info(
            ctx, "[鱼塘瞄准诊断] status=" + std::to_string(static_cast<int>(aim.status)) +
                     " ms=" + std::to_string(static_cast<int>(std::lround(aim_elapsed_s * 1000.0))) +
                     " knob_red=" + std::to_string(aim.invalid_knob_early_abort ? 1 : 0) +
                     " dashed=" + std::to_string(aim.dashed_aborted ? 1 : 0) +
                     " clamped=" + std::to_string(aim.clamped ? 1 : 0) +
                     " saw_live=" + std::to_string(ac.aim_live.saw_live_fish ? 1 : 0) +
                     " bob=(" + std::to_string(aim.final_bobber.x) + "," +
                     std::to_string(aim.final_bobber.y) + ") fish=(" +
                     std::to_string(aim.final_fish.x) + "," +
                     std::to_string(aim.final_fish.y) + ")");
        detail::emit_warn(
            ctx, aim.dashed_aborted
                     ? "[鱼塘瞄准取消] 准星持续虚线已跳过该点，禁止重复抛竿"
                     : (aim.invalid_knob_early_abort
                            ? (wl_force_skip_red
                                   ? "[鱼塘瞄准取消] 连续2次红球早停，已加入跳过区"
                                   : "[鱼塘瞄准取消] 红球站位早停，不拉黑鱼影以便移步后立即补钓")
                            : (wl_soft_near_clamp
                                   ? "[鱼塘瞄准取消] 近岸首次限幅，不拉黑鱼影以便轻挪后立即补钓"
                                   : "[鱼塘瞄准取消] 首次瞄准未抛竿，已加入跳过区")));
        emit_cast_shot(ctx, "pond_aim_cancelled", "primary", nullptr, &shot_throttle);
        const double cancel_now_s = ctx.clock->now_s();
        const Point patrol_cancel_pt =
            resolve_patrol_skip_zone_point(ac.initial_locked_pt, center(ac.tracked));
        stop_cancelled_pts.push_back(patrol_cancel_pt);
        if (should_add_clamped_final_fish_to_same_spot_cancelled(
                aim.clamped, patrol_cancel_pt, aim.initial_fish, aim.final_fish,
                ctx.mapper->scale())) {
            stop_cancelled_pts.push_back(aim.final_fish);
        }
        if ((!aim.invalid_knob_early_abort || wl_force_skip_red) && !wl_soft_near_clamp) {
            const bool stance_related_cancel = aim.clamped || wl_force_skip_red;
            const double skip_ttl =
                stance_related_cancel ? kPondFailSkipStanceTtlS : kPondFailSkipDefaultTtlS;
            fail_skip_zone.add(patrol_cancel_pt, ac.tracked.is_gold, cancel_now_s,
                               ctx.mapper->scale(), skip_ttl);
            skip_zone_walk_steps = 0;
        }
        if (const auto line = skip_audit.observe(
                PondSkipAuditReason::AimCancelled, patrol_cancel_pt, ac.tracked.is_gold,
                cancel_now_s, ctx.mapper->scale());
            line.has_value() && ctx.log) {
            ctx.log(*line);
        }
    }

    // 4. 多鱼同屏原地换鱼（单停点至多换 1~2 条，优先于移步离池；白线起手红球说明站位偏内陆，先贴水边不原地连红）。
    const bool can_try_same_spot_alt =
        !aim.cast_released && !frames.failed() && !ctx.should_stop() &&
        aim.status != AimCastStatus::Stopped && aim.status != AimCastStatus::CaptureFailed &&
        !aim.stamina_exhausted && !wl_force_skip_red &&
        !(cfg.route_material == "white_line" && aim.invalid_knob_early_abort) &&
        (aim.status != AimCastStatus::CastRejected || aim.invalid_knob_early_abort) &&
        deadline - ctx.clock->now_s() >= 1.2;
    if (can_try_same_spot_alt) {
        const int max_alt_retries = resolve_pond_alt_retry_budget(
            aim.invalid_knob_early_abort, ac.aim_live.saw_live_fish, aim.clamped, aim.dashed_aborted);
        for (int alt_try = 0; alt_try < max_alt_retries && !aim.cast_released &&
                              !frames.failed() && !ctx.should_stop() &&
                              deadline - ctx.clock->now_s() >= 1.2;
             ++alt_try) {
            const bool prev_was_knob_red = aim.invalid_knob_early_abort;
            const double alt_scale = ctx.mapper->scale();
            const double alt_now_s = ctx.clock->now_s();
            fail_skip_zone.prune(alt_now_s);
            std::vector<FishShadow> alt_pool = confirmed_fish;
            if (cfg.route_material == "white_line") {
                alt_pool.clear();
                if (auto alt_cap = ctx.frames->capture();
                    alt_cap.ok() && frame_geometry_ok(ctx, alt_cap.value.view(), geometry, safe)) {
                    // 取消刚收竿时水面余波未散，采用常规巡逻阈值 (confirming=false) 杜绝水花误报空水换鱼。
                    alt_pool = pond_fish(
                        ctx, cfg, alt_cap.value.view(), confirmed_scene,
                        confirmed_route.feet, confirmed_route.mask.view(), /*confirming=*/false);
                }
            }
            std::vector<FishShadow> alt_eligible;
            const double alt_s_safe = std::max(0.25, alt_scale);
            const bool prev_right_edge_clamped =
                aim.clamped && aim.final_bobber.x > 0 && aim.final_fish.x > 0 &&
                ((static_cast<double>(aim.final_fish.x - aim.final_bobber.x) / alt_s_safe) >= 80.0);
            for (const auto& cand : alt_pool) {
                if (cfg.route_material == "white_line" && !cand.is_gold &&
                    fish_score_pct(cand) < tuning.confirm_min_score) {
                    continue;
                }
                const Point cand_pt = center(cand);
                // 刚因右侧物理屏墙（+132px）限幅取消时，跳过同站位仍偏右 >=240px 的远鱼，避免原地连续撞墙白耗 2.2s。
                if (prev_right_edge_clamped &&
                    ((static_cast<double>(cand_pt.x - confirmed_route.feet.x) / alt_s_safe) >= 240.0)) {
                    continue;
                }
                if (!is_distinct_same_spot_alt_fish_720(
                        cand_pt, confirmed_route.feet, stop_cancelled_pts, alt_scale, prev_was_knob_red)) {
                    continue;
                }
                if (wl_soft_near_clamp &&
                    !is_alt_fish_outside_soft_near_clamp_blind_ring(
                        cand_pt, confirmed_route.feet, alt_scale)) {
                    continue;
                }
                if (cfg.route_material == "white_line" && cfg.auto_lock_pitch && locked_water_side != 0) {
                    const double alt_opp_dx_720 =
                        -static_cast<double>(cand_pt.x - confirmed_route.feet.x) *
                        static_cast<double>(locked_water_side) / std::max(0.25, alt_scale);
                    if (alt_opp_dx_720 > hot_tuning.opposite_side_max_dx_720) continue;
                }
                if (!wl_fish_reachable_effective(
                        cand, confirmed_route.feet, alt_scale, confirmed_scene, confirmed_route.mask.view())) {
                    continue;
                }
                if (fail_skip_zone.contains(cand_pt, cand.is_gold, alt_now_s, alt_scale)) {
                    continue;
                }
                if (!is_safe_target(confirmed_scene, *ctx.mapper, confirmed_route.feet,
                                    cand_pt, confirmed_route.mask.view(), 0.0, &nav_profile)) {
                    continue;
                }
                alt_eligible.push_back(cand);
            }
            if (alt_eligible.empty()) {
                break;
            }
            const bool alt_gold_prio = is_gold_priority_quality(cfg.fishing.target_quality);
            std::stable_sort(alt_eligible.begin(), alt_eligible.end(),
                             [&](const FishShadow& a, const FishShadow& b) {
                                 if (alt_gold_prio && a.is_gold != b.is_gold) return a.is_gold;
                                 return distance(center(a), confirmed_route.feet) <
                                        distance(center(b), confirmed_route.feet);
                             });
            ac.tracked = alt_eligible.front();
            ac.initial_locked_pt = center(ac.tracked);
            ac.reset_live_attempt();
            ac.confirmed_fish_t = ctx.clock->now_s();
            ac.initial_locked_t = ac.confirmed_fish_t;
            detail::emit_info(
                ctx, "鱼塘首条鱼瞄准取消，原地切换同屏次优鱼影重试（第 " +
                         std::to_string(alt_try + 1) + "/" + std::to_string(max_alt_retries) +
                         " 次，同屏剩余 " + std::to_string(alt_eligible.size()) + " 条）");
            const double alt_fish_ang = std::atan2(
                static_cast<double>(center(ac.tracked).y - confirmed_route.feet.y),
                static_cast<double>(center(ac.tracked).x - confirmed_route.feet.x));
            const double alt_dx_720 =
                static_cast<double>(center(ac.tracked).x - confirmed_route.feet.x) / std::max(0.25, alt_scale);
            const double alt_dy_720 =
                static_cast<double>(center(ac.tracked).y - confirmed_route.feet.y) / std::max(0.25, alt_scale);
            const PondPreCastTurnPlan alt_turn = plan_pond_pre_cast_turn(PondPreCastTurnInput{
                /*fish_turn_ang=*/alt_fish_ang,
                /*heading=*/heading,
                /*last_move_angle=*/last_move_angle,
                /*locked_water_side=*/locked_water_side,
                /*last_cast_released_here=*/false,
                /*fish_ground_dist_720=*/estimate_pond_ground_dist_720(alt_dx_720, alt_dy_720),
                /*base_mag=*/tuning.turn_to_fish_mag,
                /*min_turn_mag=*/hot_tuning.pre_cast_turn_min_mag,
                /*large_turn_dur_s=*/hot_tuning.pre_cast_turn_large_dur_s,
                /*settle_s=*/hot_tuning.pre_cast_turn_settle_s,
                /*fish_dy_720=*/alt_dy_720,
                /*skip_turn_max_deg=*/hot_tuning.pre_cast_turn_skip_deg,
            });
            if (alt_turn.should_turn) {
                if (stick.step_move(alt_turn.effective_turn_ang, alt_turn.turn_mag, alt_turn.turn_dur_s,
                                    /*release_after=*/true)) {
                    last_move_angle = alt_turn.effective_turn_ang;
                    if (!ctx.should_stop()) ctx.clock->sleep_s(alt_turn.settle_s);
                    const bool alt_reacquired = reacquire_fish_after_align(
                        ac, /*force_resegment=*/false, /*resegment_on_retry=*/true, /*relax_opp_dx=*/true);
                    if (!alt_reacquired) {
                        detail::emit_info(ctx, "次优鱼影预对准后复检消失，跳过空水换鱼重试");
                        stop_cancelled_pts.push_back(ac.initial_locked_pt);
                        continue;
                    }
                } else {
                    detail::emit_warn(ctx, "次优鱼影预对准触控下发失败，未能执行转向移步");
                }
            }
            const double alt_t0 = ctx.clock->now_s();
            const double alt_base_s = (cfg.route_material == "white_line") ? 2.8 : 5.5;
            double alt_budget_s = 0.0;
            aim = invoke_pond_aim_attempt(ac, alt_base_s, alt_budget_s, /*pass_player_feet=*/true);
            const double alt_elapsed_s = ctx.clock->now_s() - alt_t0;
            const bool alt_timed_out = !aim.cast_released && alt_elapsed_s >= alt_budget_s * 0.90;
            fast_aim_window.observe(
                ac.tracked, geometry, aim.cast_released && aim.hit_fish, alt_timed_out, alt_elapsed_s);
            if (aim.cast_released) {
                break;
            }
            if (!frames.failed() && !ctx.should_stop() && !aim.stamina_exhausted &&
                aim.status != AimCastStatus::Stopped && aim.status != AimCastStatus::CaptureFailed) {
                detail::emit_warn(
                    ctx, "[鱼塘瞄准取消] 次优鱼影换鱼重试仍未抛竿，elapsed=" +
                             std::to_string(static_cast<int>(std::lround(alt_elapsed_s * 1000.0))) +
                             "ms hit=" + std::to_string(aim.hit_fish ? 1 : 0) +
                             " knob_red=" + std::to_string(aim.invalid_knob_early_abort ? 1 : 0) +
                             " dashed=" + std::to_string(aim.dashed_aborted ? 1 : 0) +
                             " clamped=" + std::to_string(aim.clamped ? 1 : 0) +
                             " saw_live=" + std::to_string(ac.aim_live.saw_live_fish ? 1 : 0) +
                             " bob=(" + std::to_string(aim.final_bobber.x) + "," +
                             std::to_string(aim.final_bobber.y) + ") fish=(" +
                             std::to_string(aim.final_fish.x) + "," +
                             std::to_string(aim.final_fish.y) + ")");
                emit_cast_shot(ctx, "pond_aim_cancelled", "alt_retry", nullptr, &shot_throttle);
                const double alt_cancel_s = ctx.clock->now_s();
                const Point alt_pt =
                    resolve_patrol_skip_zone_point(ac.initial_locked_pt, center(ac.tracked));
                stop_cancelled_pts.push_back(alt_pt);
                fail_skip_zone.add(alt_pt, ac.tracked.is_gold, alt_cancel_s, ctx.mapper->scale(),
                                   aim.clamped ? kPondFailSkipStanceTtlS : kPondFailSkipDefaultTtlS);
                if (const auto line = skip_audit.observe(
                        PondSkipAuditReason::AimCancelled, alt_pt, ac.tracked.is_gold,
                        alt_cancel_s, ctx.mapper->scale(), "alt_retry");
                    line.has_value() && ctx.log) {
                    ctx.log(*line);
                }
                if (cfg.route_material == "white_line" && aim.invalid_knob_early_abort) {
                    // 次优鱼影触发起手红球说明站位偏内陆，立即结束原地换鱼防连续连红白耗时间。
                    break;
                }
                if (should_stop_pond_alt_retries_after_fail(
                        aim.invalid_knob_early_abort, ac.aim_live.saw_live_fish,
                        aim.clamped, aim.dashed_aborted)) {
                    break;
                }
            }
        }
    }

    // 5. 同屏换鱼未抛竿时，先核验无残留活跃鱼线再按最终取消原因执行一次移步脱困（轻挪/绕石埂/大步脱困）。
    clamp_bob_fish_dist_720 =
        (aim.final_bobber.x > 0 && aim.final_fish.x > 0)
            ? (distance(aim.final_bobber, aim.final_fish) / std::max(0.25, ctx.mapper->scale()))
            : 1e9;
    far_unreach_clamp =
        aim.clamped && (cfg.route_material == "white_line" || clamp_bob_fish_dist_720 > 60.0);
    const bool will_step_escape =
        !aim.cast_released && !frames.failed() && !ctx.should_stop() && !aim.stamina_exhausted &&
        deadline - ctx.clock->now_s() >= 1.5 &&
        (((far_unreach_clamp || aim.status == AimCastStatus::Cancelled) &&
          cfg.route_material == "white_line") ||
         (!far_unreach_clamp && !aim.dashed_aborted &&
          (aim.invalid_knob_early_abort || aim.status == AimCastStatus::CastRejected)));
    bool step_escape_blocked_by_retract_fail = false;
    if (will_step_escape) {
        const auto check_rc = retract_residual_active_line_before_patrol("瞄准取消移步脱困");
        if (check_rc == ResidualLineCheckOutcome::CleanIdle ||
            check_rc == ResidualLineCheckOutcome::RetractedToIdle) {
            aim_recovery_verified_idle_this_tick = true;
        } else if (check_rc == ResidualLineCheckOutcome::RetractFailed) {
            step_escape_blocked_by_retract_fail = true;
        }
    }
    if (!step_escape_blocked_by_retract_fail && !aim.cast_released &&
        !frames.failed() && !ctx.should_stop() && !aim.stamina_exhausted &&
        (far_unreach_clamp || aim.status == AimCastStatus::Cancelled) &&
        cfg.route_material == "white_line" &&
        deadline - ctx.clock->now_s() >= 1.5) {
        const double step_mag = wl_soft_near_clamp ? 0.68 : 0.66;
        const double step_dur = wl_soft_near_clamp ? 0.32 : 0.26;
        const std::string step_desc =
            std::to_string(static_cast<int>(std::lround(step_dur * 1000.0))) +
            "ms@" + std::to_string(step_mag).substr(0, 4);
        if (stick.step_move(heading, step_mag, step_dur, /*release_after=*/true)) {
            last_move_angle = heading;
            recovery_walked_this_tick = true;
            detail::emit_info(
                ctx, wl_soft_near_clamp
                         ? ("白线近岸内盲环限幅取消（首次不拉黑），沿巡逻方向切向轻挪 " + step_desc + " 打开斜距复钓")
                         : (far_unreach_clamp
                                ? ("白线远距限幅取消，沿巡逻方向前推 " + step_desc + " 绕离阻挡/切换角度")
                                : ("白线瞄准超时/隔墙取消，沿巡逻方向前推 " + step_desc + " 绕离隔板并切换鱼位")));
        } else {
            detail::emit_warn(ctx, "白线瞄准取消脱困触控下发失败，未能执行前推移步（" + step_desc + "）");
        }
    }
    if (!step_escape_blocked_by_retract_fail && !aim.cast_released &&
        !frames.failed() && !ctx.should_stop() && !aim.stamina_exhausted &&
        !far_unreach_clamp && !aim.dashed_aborted &&
        (aim.invalid_knob_early_abort || aim.status == AimCastStatus::CastRejected) &&
        deadline - ctx.clock->now_s() >= 1.5) {
        bool is_corner_red = false;
        if (cfg.route_material == "white_line" && tuning.corner_red_sidestep_ms > 0) {
            const double fwd_ang = heading;
            const double bwd_ang = std::remainder(heading + std::numbers::pi, 2.0 * std::numbers::pi);
            const bool fwd_wet = ray_hits_water(
                confirmed_scene.water.mask_small.view(), confirmed_scene.size,
                confirmed_route.feet, fwd_ang, ctx.mapper->scale(), /*include_far_probe=*/true);
            const bool bwd_wet = ray_hits_water(
                confirmed_scene.water.mask_small.view(), confirmed_scene.size,
                confirmed_route.feet, bwd_ang, ctx.mapper->scale(), /*include_far_probe=*/true);
            if (fwd_wet != bwd_wet) {
                is_corner_red = true;
            }
        }
        if (cfg.route_material == "white_line") {
            if (!aim.invalid_knob_early_abort) {
                if (stick.step_move(heading, 0.68, 0.38, /*release_after=*/true)) {
                    last_move_angle = heading;
                    recovery_walked_this_tick = true;
                    detail::emit_info(ctx, "白线不可抛区/浅滩拒抛，沿巡逻方向前推 380ms@0.68 换位继续巡逻");
                } else {
                    detail::emit_warn(ctx, "白线不可抛区/浅滩拒抛触控下发失败，未能执行前推换位（380ms@0.68）");
                }
            } else if (wl_force_skip_red) {
                if (stick.step_move(heading, 0.80, 0.75, /*release_after=*/true)) {
                    last_move_angle = heading;
                    recovery_walked_this_tick = true;
                    detail::emit_info(ctx, "白线连续2次红球早停，沿巡逻方向大步 750ms@0.80 脱困并拉黑当前阻挡鱼位");
                } else {
                    detail::emit_warn(ctx, "白线连续2次红球早停触控下发失败，未能执行大步脱困（750ms@0.80）");
                }
            } else {
                // Run 88：白线首遇起手红球且非砖角时，先测脚底距水缘距离；若仍偏内陆（>42px），
                // 垂直朝水缘石坎贴步并立即补抛 1 次，避免平行白线空走继续连红。
                bool stepped_to_shore_retry = false;
                bool shore_retry_skipped_stale = false;
                if (should_allow_post_red_shore_retry(is_corner_red, ac.shore_step_pushed) &&
                    pond_scene_water_valid(confirmed_scene)) {
                    const std::optional<double> water_norm =
                        (locked_water_side != 0)
                            ? std::optional<double>(heading + static_cast<double>(locked_water_side) * (std::numbers::pi * 0.5))
                            : std::nullopt;
                    const auto shore_plan = detail::plan_pond_pre_cast_shore_approach(
                        confirmed_route.feet, center(ac.tracked), confirmed_scene.water.mask_small.view(),
                        confirmed_scene.size, ctx.mapper->scale(), water_norm,
                        /*trigger_px_720=*/85.0, /*target_px_720=*/24.0);
                    if (shore_plan.needs_step) {
                        const double step_dur = std::clamp(shore_plan.step_dur_s, 0.22, 0.44);
                        if (stick.step_move(shore_plan.step_angle, 0.74, step_dur, /*release_after=*/true)) {
                            stepped_to_shore_retry = true;
                            last_move_angle = shore_plan.step_angle;
                            if (!ctx.should_stop()) ctx.clock->sleep_s(0.06);
                            detail::emit_info(
                                ctx, "白线红球早停距水岸较远（" +
                                         std::to_string(static_cast<int>(std::lround(shore_plan.shore_dist_px_720.value_or(0.0)))) +
                                         "px），朝水缘石坎贴近 " +
                                         std::to_string(static_cast<int>(std::lround(step_dur * 1000.0))) +
                                         "ms 后立即补钓");
                            const bool rematched = reacquire_fish_after_align(ac, /*force_resegment=*/true);
                            ac.reset_live_attempt();
                            ac.confirmed_fish_t = ctx.clock->now_s();
                            if (!should_run_post_red_shore_retry_aim(rematched)) {
                                ac.initial_locked_t = -1e9;
                                shore_retry_skipped_stale = true;
                                detail::emit_info(ctx, "白线贴岸移步后未复检到可达鱼影，跳过旧坐标盲抛并交由下帧重扫");
                            } else if (!frames.failed() && !ctx.should_stop() && deadline - ctx.clock->now_s() >= 1.2) {
                                aim_recovery_verified_idle_this_tick = false;
                                double retry_budget_s = 0.0;
                                aim = invoke_pond_aim_attempt(ac, 2.4, retry_budget_s, /*pass_player_feet=*/true);
                            }
                        } else {
                            detail::emit_warn(ctx, "白线红球早停贴岸触控下发失败，未能执行朝水缘石坎贴近移步");
                        }
                    }
                }
                if (!aim.cast_released && !frames.failed() && !ctx.should_stop() &&
                    !shore_retry_skipped_stale &&
                    (!stepped_to_shore_retry || aim.invalid_knob_early_abort)) {
                    bool retry_retract_failed = false;
                    if (stepped_to_shore_retry) {
                        const auto rc2 = retract_residual_active_line_before_patrol("贴岸补瞄取消移步");
                        if (rc2 == ResidualLineCheckOutcome::CleanIdle ||
                            rc2 == ResidualLineCheckOutcome::RetractedToIdle) {
                            aim_recovery_verified_idle_this_tick = true;
                        } else if (rc2 == ResidualLineCheckOutcome::RetractFailed) {
                            retry_retract_failed = true;
                        }
                    }
                    red_retry_protect_ticks = 0;
                    if (!retry_retract_failed && !frames.failed() && !ctx.should_stop() &&
                        (deadline - ctx.clock->now_s()) >= 1.5) {
                        if (stick.step_move(heading, 0.78, 0.50, /*release_after=*/true)) {
                            last_move_angle = heading;
                            recovery_walked_this_tick = true;
                            detail::emit_info(ctx, is_corner_red
                                                       ? "白线砖角处红球早停，沿巡逻方向前推 500ms@0.78 绕角继续巡逻"
                                                       : "白线直岸红球早停，沿巡逻方向前推 500ms@0.78 绕离石埂");
                        } else {
                            detail::emit_warn(ctx, is_corner_red
                                                       ? "白线砖角处红球早停触控下发失败，未能执行前推绕角（500ms@0.78）"
                                                       : "白线直岸红球早停触控下发失败，未能执行前推绕离石埂（500ms@0.78）");
                        }
                    }
                } else if (!aim.cast_released && stepped_to_shore_retry) {
                    recovery_walked_this_tick = true;
                }
            }
        } else {
            const double turn_ang = std::atan2(
                static_cast<double>(center(ac.tracked).y - confirmed_route.feet.y),
                static_cast<double>(center(ac.tracked).x - confirmed_route.feet.x));
            const double retry_mag = 0.62;
            const double retry_dur_s = 0.24;
            if (stick.step_move(turn_ang, retry_mag, retry_dur_s, /*release_after=*/true)) {
                if (!ctx.should_stop()) ctx.clock->sleep_s(0.10);
                detail::emit_info(
                    ctx, "红球早停二次强对准，推左摇杆 " +
                             std::to_string(static_cast<int>(std::lround(retry_dur_s * 1000.0))) + "ms@" +
                             std::to_string(retry_mag).substr(0, 4) +
                             " 贴近水缘石坎面对鱼影");
                last_move_angle = turn_ang;
                const bool retry_rematched = reacquire_fish_after_align(ac, /*force_resegment=*/true);
                ac.reset_live_attempt();
                ac.confirmed_fish_t = ctx.clock->now_s();
                if (!retry_rematched) {
                    ac.initial_locked_t = -1e9;
                }
                aim_recovery_verified_idle_this_tick = false;
                double retry_budget_s = 0.0;
                aim = invoke_pond_aim_attempt(ac, 3.2, retry_budget_s, /*pass_player_feet=*/false);
            } else {
                detail::emit_warn(ctx, "红球早停二次强对准触控下发失败，未能执行左摇杆贴近移步");
            }
        }
    }
    if (aim.cast_released) {
        wl_consec_red_knobs = 0;
        wl_consec_near_clamps = 0;
    }
}

LocalFishDetectFn PondPatrolSession::make_pond_local_fish_fn(const PondAimAttemptCtx& ac) const {
    const FishDetectorOnnx* fish_ai =
        cfg.fishing.use_onnx && ctx.coastal_ai && ctx.coastal_ai->fish.ready()
            ? &ctx.coastal_ai->fish
            : nullptr;
    if (fish_ai == nullptr) return {};
    const detail::PondSceneSegment& sc =
        (ac.aim_live.has_live_aim_scene && pond_scene_water_valid(ac.live_aim_scene))
            ? ac.live_aim_scene
            : ac.cc.confirmed_scene;
    if (!pond_scene_water_valid(sc)) return {};
    LocalFishCropFilterOptions fopts{};
    fopts.min_y_720 = (cfg.route_material == "white_line" && tuning.wl_min_fish_cy_720 > 0.0)
                          ? std::max(0.0, std::min(tuning.wl_min_fish_cy_720, 195.0) - 15.0)
                          : 0.0;
    fopts.max_y_720 = 720.0;
    fopts.conf_fish = 0.20;
    fopts.conf_gold = 0.22;
    fopts.pond_circular_joystick = true;
    return make_water_mask_local_fish_detect_fn(
        *ctx.mapper, sc.water.mask_small.view(), fish_ai,
        cfg.fishing.target_quality, {}, 28.0, fopts);
}

void PondPatrolSession::sync_pond_local_fish_tracked(PondAimAttemptCtx& ac,
                                                     const std::vector<FishShadow>& fishes) {
    if (ctx.should_stop() || elapsed(ctx, deadline) || fishes.empty()) return;
    const double s = std::max(0.25, ctx.mapper->scale());
    const detail::PondSceneSegment& sc =
        (ac.aim_live.has_live_aim_scene && pond_scene_water_valid(ac.live_aim_scene))
            ? ac.live_aim_scene
            : ac.cc.confirmed_scene;
    const ImageView route_mask = sc.white_line_mask.empty() ? ImageView{} : sc.white_line_mask.view();
    const double live_min_cy_720 =
        (cfg.route_material == "white_line" && tuning.wl_min_fish_cy_720 > 0.0)
            ? tuning.wl_min_fish_cy_720
            : 0.0;
    std::vector<PondLocalSyncCandidate> cands;
    cands.reserve(fishes.size());
    for (const auto& f : fishes) {
        const bool reachable =
            !ac.aim_live.saw_live_fish || cfg.route_material != "white_line" ||
            wl_fish_reachable_effective(f, ac.cc.confirmed_route.feet, s, sc, route_mask);
        cands.push_back(PondLocalSyncCandidate{center(f), f.is_gold, reachable});
    }
    const auto picked = select_pond_local_sync_fish_idx(
        cands, center(ac.tracked), ac.tracked.is_gold, ac.cc.confirmed_route.feet, s,
        ac.aim_live.saw_live_fish, live_min_cy_720, cfg.fishing.target_quality);
    if (!picked.has_value()) return;
    const double now_s = ctx.clock->now_s();
    ac.tracked = fishes[*picked];
    ac.confirmed_fish_t = now_s;
    // 仅在 detect_live_aim_fish 已建立 live 后才刷新 last_live_fish_t，保留首帧 220px 缩放重标定窗口。
    if (ac.aim_live.saw_live_fish) {
        ac.aim_live.last_live_fish_t = now_s;
    }
}

} // namespace petit::pond_internal
