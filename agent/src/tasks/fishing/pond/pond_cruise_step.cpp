#include "pond_session.hpp"

#include <algorithm>
#include <cmath>
#include <ctime>
#include <numbers>
#include <string>

#include "../water_mask_common.hpp"
#include "petit/common/math/angle.hpp"
#include "petit/nav/corner_turn_gate.hpp"

namespace petit::pond_internal {

PondFlow PondPatrolSession::run_cruise_step(PondTickState& ts) {
    const ImageView frame = ts.frame;
    const auto& scene = ts.scene;
    const auto& route = ts.route;
    const double cur_scale = ts.cur_scale;
    const bool guiding_back = ts.guiding_back;
    const bool canopy_coasting = ts.canopy_coasting;
    const bool bypass_step_active = ts.bypass_step_active;
    auto& cached_after_scene = ts.cached_after_scene;
    auto& cached_after_route = ts.cached_after_route;

    const auto after_scene =
        !after.value.empty()
            ? (cached_after_scene.has_value() ? std::move(*cached_after_scene) : segment_frame(after.value.view()))
            : detail::PondSceneSegment{};
    const auto step_route =
        !after.value.empty()
            ? (cached_after_route.has_value() ? std::move(*cached_after_route)
                                              : observe_pond_route(after.value.view(), heading, after_scene))
            : LineObservation{};
    const auto& step = after.value.empty() ? route : step_route;
    if (step.status != RouteStatus::Follow) {
        corner_approach_guard.reset_on_lost_or_dead_end();
        release_sprint_hold(TouchReleaseReason::NormalHold);
        return PondFlow::ContinueTick;
    }
    const auto step_frame = after.value.empty() ? frame : after.value.view();
    if (ctx.should_stop() || elapsed(ctx, deadline)) return PondFlow::BreakLoop;
    if (!after.value.empty() && !is_pre_eat_hud_ready(ctx, step_frame, false)) {
        release_sprint_hold(TouchReleaseReason::Interact);
        return PondFlow::ContinueTick;
    }
    if (!ctx.hud_probe->is_rod_equipped(step_frame, *ctx.mapper)) {
        release_sprint_hold(TouchReleaseReason::Interact);
        return PondFlow::ContinueTick;
    }
    // #1514：巡逻空闲边界整点优先查星订单，查单返回主世界后再补领络米足迹，避免先领奖错过整点查单窗口。
    if (!tuning.running_mode && !ctx.should_stop() && !elapsed(ctx, deadline)) {
        StarOrderPatrolGate* order_gate =
            (fp_state.star_order_gate != nullptr) ? fp_state.star_order_gate : active_star_order_patrol();
        if (order_gate != nullptr) {
            const double order_epoch_now =
                fp_state.epoch_now_fn
                    ? fp_state.epoch_now_fn()
                    : ((cfg.now_epoch_sec_override > 0)
                           ? (static_cast<double>(cfg.now_epoch_sec_override) +
                              std::max(0.0, ctx.clock->now_s() - start_s))
                           : static_cast<double>(std::time(nullptr)));
            if (order_gate->pending(order_epoch_now) && ctx.hud_probe->is_idle_hud(step_frame, *ctx.mapper)) {
                release_sprint_hold(TouchReleaseReason::Interact);
                const bool checked =
                    order_gate->check_runner &&
                    order_gate->check_runner(StarOrderPatrolGate::hour_epoch_of(order_epoch_now));
                if (checked && !ctx.should_stop() && !elapsed(ctx, deadline)) {
                    if (cfg.auto_lock_pitch && nav_profile.post_fish_pitch_passes_cap > 0) {
                        (void)lock_top_down_pitch(ctx, stick, nav_profile.post_fish_pitch_passes_cap);
                    }
                    fail_skip_zone.clear();
                    skip_zone_walk_steps = 0;
                    clear_motion_anchor();
                }
                return PondFlow::ContinueTick;
            }
        }
    }
    if (cfg.fishing.auto_claim_footprints && !ctx.should_stop() && !elapsed(ctx, deadline)) {
        const double fp_now = ctx.clock->now_s();
        const bool resume_deferred_fp = fp_state.order_deferred || fp_state.resume_realtime_after_order;
        if (!pond_startup_fp_checked || resume_deferred_fp || (fp_now - last_pond_fp_poll_s) >= 3.0) {
            const FootprintsBoundaryKind boundary =
                pond_startup_fp_checked ? FootprintsBoundaryKind::PatrolGap : FootprintsBoundaryKind::Startup;
            last_pond_fp_poll_s = fp_now;
            if (stick.is_camera_held()) {
                stick.release_camera(TouchReleaseReason::Interact);
            }
            const auto fp_r = detail::maybe_claim_hud_footprints_scheduled(ctx, step_frame, fp_state, boundary);
            out.footprints_claimed = fp_state.total_claimed;
            if (fp_r.reason == "order_pending") {
                if (ctx.hud_probe->is_idle_hud(step_frame, *ctx.mapper)) {
                    ctx.clock->sleep_s(0.2);
                    return PondFlow::ContinueTick;
                }
            } else {
                pond_startup_fp_checked = true;
            }
            if (fp_r.triggered && !ctx.should_stop()) {
                release_sprint_hold(TouchReleaseReason::Interact);
                if (!fp_r.returned_to_hud) {
                    fail("pond_footprints_unclosed", "足迹领奖后未能确认返回主世界 HUD，停止鱼塘钓鱼");
                    return PondFlow::BreakLoop;
                }
                clear_motion_anchor();
                return PondFlow::ContinueTick;
            }
        }
    }

    const auto& active_scene = after.value.empty() ? scene : after_scene;
    const Image protected_water = build_soil_protected_water_mask(
        active_scene.water.mask_small.view(), active_scene.soil_mask.view(), step.mask.view());
    const ImageView safe_water =
        protected_water.empty() ? active_scene.water.mask_small.view() : protected_water.view();
    LineObservation move_step = step;
    // 水体侧几何不变量校验：连续 2 帧判错且距上次翻转 >=2.5s 才放行 180° 翻转，消除单帧噪声连环振荡。
    bool water_side_flip_pending = false;
    if (!inner_bank_enabled && cfg.route_material == "white_line" && !guiding_back && !bypass_step_active &&
        move_step.status == RouteStatus::Follow && locked_water_side != 0 && !safe_water.empty()) {
        const double step_feet_x_720 = static_cast<double>(move_step.feet.x) / std::max(0.25, cur_scale);
        const double step_feet_y_720 = static_cast<double>(move_step.feet.y) / std::max(0.25, cur_scale);
        bool arm_flipped = false;
        const double fixed_angle = enforce_pond_water_side_angle_720(
            safe_water, geometry, cur_scale, step_feet_x_720, step_feet_y_720,
            move_step.angle, locked_water_side, &arm_flipped);
        const double flip_now_s = ctx.clock->now_s();
        if (water_side_flip_guard.observe(flip_now_s, arm_flipped)) {
            constexpr double kRadToDeg = 180.0 / std::numbers::pi;
            const int old_err_deg = static_cast<int>(std::lround(
                std::remainder(move_step.angle - kHeadingForward, 2.0 * std::numbers::pi) * kRadToDeg));
            const int new_err_deg = static_cast<int>(std::lround(
                std::remainder(fixed_angle - kHeadingForward, 2.0 * std::numbers::pi) * kRadToDeg));
            move_step.angle = fixed_angle;
            move_step.heading = std::remainder(move_step.heading + std::numbers::pi, 2.0 * std::numbers::pi);
            corner_turn_guard.record_180_flip(flip_now_s);
            corner_gate.cooldown_until_s = std::max(corner_gate.cooldown_until_s, flip_now_s + 1.25);
            corner_gate.post_turn_forward_steps = std::max(corner_gate.post_turn_forward_steps, 2);
            detail::emit_info(
                ctx,
                std::string("白线航向与固定保水侧反向，已翻转 180° 对齐前进臂（偏角 ") +
                    std::to_string(old_err_deg) + "° -> " + std::to_string(new_err_deg) + "°）");
        } else if (arm_flipped) {
            // Run 47-A：首拍已检出保水侧反向但尚在 2 拍防抖等待期时，挂起本拍拐角校准转镜并稳直前行。
            water_side_flip_pending = true;
            if (std::abs(std::remainder(move_step.angle - kHeadingForward, 2.0 * std::numbers::pi)) > 2.1) {
                move_step.angle = kHeadingForward;
            }
        }
    } else {
        water_side_flip_guard.reset_streak();
    }
    bool water_edge_nudged = false;
    // 白线鱼塘岸边有实体碰撞不会落水，严禁在白线巡逻期间触发水缘避让扭偏或降速；
    // 仅非白线铺装/水缘模式保留水缘切线微调。
    if (cfg.route_material != "white_line" && !guiding_back && !(bypass_step_active && stall_bypass_backout_tried) &&
        ray_hits_water(safe_water, geometry, move_step.feet, move_step.angle, ctx.mapper->scale(), false)) {
        if (const auto adj = pick_tangent_water_avoid_angle(
                safe_water, geometry, move_step.feet, move_step.angle, move_step.heading, ctx.mapper->scale());
            adj.has_value()) {
            move_step.angle = *adj;
            move_step.bend = true;
            water_edge_nudged = true;
            detail::emit_info(ctx, "路线前方贴近水缘，已向干燥侧切线微调避让");
        } else {
            // 三面贴水/岸边空气墙不直接触发致命误停，降速推进并统一交由既有 pond_movement_stalled 兜底。
            move_step.bend = true;
            water_edge_nudged = true;
            detail::emit_info(ctx, "路线前方紧贴水缘，保持低速推进并交由停滞自愈兜底");
        }
    }
    // P0-1 解耦「持续持杆推摇杆」与「副指点击疾跑」：
    // - 多指后端（Shizuku/Root）无论 enable_sprint 开关与否、直道或平缓弯道均经 route_cruise -> drive_cruise
    //   持续按住 contact 0 平滑更新角度与幅值，彻底消除逐帧 release_all + sleep_s(0.10) 的 ~571ms 抬指空窗；
    // - enable_sprint 仅控制是否在直道外圈稳态下通过副指 contact 2 点按 sprint_button；
    // - 单指无障碍后端继续降级至 route_step。
    // #1655 分段环塘内岸原地转向与树影震荡守卫：大偏角 (>34°) 或背对岸线回正时停步转向，
    // 统一纳入 InnerBankTurnGuard 计数，避免弯道前移踏入塘间岔路或在镜头仰起/树影干扰下无限原地摆头。
    if (inner_bank_enabled && cfg.auto_lock_pitch && !guiding_back && !bypass_step_active &&
        move_step.status == RouteStatus::Follow) {
        constexpr double kRadToDeg = 180.0 / std::numbers::pi;
        const double ib_bearing_deg =
            petit::common::wrap_rad_pi(move_step.angle - kHeadingForward) * kRadToDeg;
        const bool ib_realigning = after.value.empty() && last_inner_bank_plan.realigning;
        if (std::abs(ib_bearing_deg) > kInnerBankStandPivotBearingDeg || ib_realigning) {
            const double raw_dx_720 = compute_inner_bank_pivot_dx_720(
                ib_bearing_deg, nav_profile.top_down_deg_per_px_720);
            inner_bank_turns.last_pivot_dx_720 = raw_dx_720;
            return execute_inner_bank_turn(raw_dx_720, /*is_missing=*/false);
        }
    }
    // 单镜头控制器 · 严禁边跑边转 + 正常巡逻纯前向摇杆 + 拐角停步单次校准转镜到位。
    bool upcoming_corner = false;
    if (!inner_bank_enabled && cfg.auto_lock_pitch && cfg.route_material == "white_line" &&
        !guiding_back && !bypass_step_active && move_step.status == RouteStatus::Follow &&
        locked_water_side != 0) {
        constexpr double kRadToDeg = 180.0 / std::numbers::pi;
        const double now_corner_s = ctx.clock->now_s();
        auto& gate = corner_gate;
        gate.expire_burst_if_stale(now_corner_s);
        corner_approach_guard.update_pause_edge(now_corner_s);
        const double heading_err_deg =
            petit::common::wrap_rad_pi(move_step.heading - kHeadingForward) * kRadToDeg;
        const double fwd_err_deg =
            petit::common::wrap_rad_pi(move_step.angle - kHeadingForward) * kRadToDeg;
        const double corner_trigger_deg = (gate.burst_steps > 0) ? 56.0 : 48.0;
        const bool in_corner_cooldown = gate.in_cooldown(now_corner_s);
        if (!in_corner_cooldown && !water_side_flip_pending && ahead_fish_slowdown_ticks == 0 &&
            move_step.target_xy.has_value() && move_step.preview_xy.has_value()) {
            const CornerStepDecision cdec = corner_approach_guard.plan_bidirectional_step(
                move_step,
                /*align_camera=*/true,
                /*pivoting=*/pivot_turn_active,
                /*walking=*/stick.is_move_held(),
                now_corner_s,
                cur_scale);
            if (cdec.action == CornerStepDecision::Action::StopAndSettle) {
                release_sprint_hold(TouchReleaseReason::NormalHold);
                clear_motion_anchor();
                ctx.clock->sleep_s(CornerApproachGuard::kCornerSettleS);
                return PondFlow::ContinueTick;
            }
            if (cdec.action == CornerStepDecision::Action::ForwardTap) {
                release_sprint_hold(TouchReleaseReason::NormalHold);
                (void)stick.step_move(kHeadingForward, 0.78, cdec.held_s, /*release_after=*/true);
                clear_motion_anchor();
                ctx.clock->sleep_s(CornerApproachGuard::kCornerSettleS);
                return PondFlow::ContinueTick;
            }
            if (cdec.action == CornerStepDecision::Action::BackwardTap) {
                release_sprint_hold(TouchReleaseReason::NormalHold);
                const double back_rad = common::wrap_rad_pi(kHeadingForward + common::kPi);
                detail::emit_info(
                    ctx, "前方白线拐点已越线，执行有界后退回位（第 " +
                             std::to_string(corner_approach_guard.back_steps) + "/" +
                             std::to_string(CornerApproachGuard::kCornerMaxBackSteps) + " 步）");
                (void)stick.step_move(back_rad, 0.78, cdec.held_s, /*release_after=*/true);
                clear_motion_anchor();
                ctx.clock->sleep_s(CornerApproachGuard::kCornerSettleS);
                return PondFlow::ContinueTick;
            }
            if (cdec.action == CornerStepDecision::Action::PivotAtCorner) {
                upcoming_corner = true;
            }
        }
        // 若已恢复直道对齐（|heading_err_deg| < 25° 且距上次转镜 >= 3.5s），再清零连转拍数与暂缓计数。
        if (std::abs(heading_err_deg) < 25.0) {
            if (gate.burst_steps > 0 && (now_corner_s - gate.last_turn_s) >= 3.5) {
                gate.burst_steps = 0;
                gate.burst_deg = 0.0;
            }
            if (!ts.vertex_deferred_this_tick) {
                corner_turn_defer_ticks = 0;
            }
        }
        const bool raw_need_stop_turn =
            !in_corner_cooldown && !water_side_flip_pending && std::abs(heading_err_deg) > corner_trigger_deg;
        // Run 38：仅普通近岸预制动在切向偏角 <= corner_defer_max_heading_err_deg（默认 55°）时暂缓。
        const bool defer_stop_turn_for_fish =
            raw_need_stop_turn &&
            (ahead_fish_slowdown_ticks > 0 &&
             std::abs(heading_err_deg) <= std::clamp(hot_tuning.corner_defer_max_heading_err_deg, 20.0, 105.0)) &&
            corner_turn_defer_ticks < 2;
        if (defer_stop_turn_for_fish) {
            ++corner_turn_defer_ticks;
            move_step.bend = true;
            detail::emit_info(
                ctx, std::string("近岸预制动/红球补钓保护期暂缓拐角校准转镜（") +
                         std::to_string(corner_turn_defer_ticks) + "/2 拍，切向偏角 " +
                         std::to_string(static_cast<int>(std::lround(heading_err_deg))) + "°）");
        }
        const bool need_stop_turn = raw_need_stop_turn && !defer_stop_turn_for_fish;
        if (need_stop_turn) {
            double planned_turn_deg = heading_err_deg;
            if (std::abs(planned_turn_deg) >= 165.0) {
                const int locked_turn_sign =
                    (gate.last_turn_sign != 0) ? gate.last_turn_sign : -locked_water_side;
                planned_turn_deg = static_cast<double>(locked_turn_sign) * 90.0;
            } else if (std::abs(planned_turn_deg) > 135.0) {
                planned_turn_deg = (planned_turn_deg >= 0.0 ? 1.0 : -1.0) * 90.0;
            } else {
                planned_turn_deg = std::clamp(planned_turn_deg, -95.0, 95.0);
            }
            if (should_block_pond_corner_turn_burst(gate.burst_steps, gate.burst_deg, planned_turn_deg)) {
                detail::emit_info(
                    ctx,
                    std::string("拐角停步转镜已达单弯上限（连转 ") +
                        std::to_string(gate.burst_steps) + " 拍/" +
                        std::to_string(static_cast<int>(std::lround(gate.burst_deg))) +
                        "°），立即正前迈步走出拐角");
                gate.reset_burst_with_cooldown(now_corner_s, /*cooldown_s=*/1.0, /*exit_steps=*/2);
                const double escape_err_deg =
                    (std::abs(fwd_err_deg) > 120.0)
                        ? (static_cast<double>(-locked_water_side) * 12.0)
                        : std::clamp(fwd_err_deg, -18.0, 18.0);
                move_step.angle = kHeadingForward + escape_err_deg * (std::numbers::pi / 180.0);
            } else {
                ++running_mode_backward_blocks;
                release_sprint_hold(TouchReleaseReason::Interact);
                const double turn_deg = planned_turn_deg;
                const double yaw_dx = nav::compute_linear_yaw_dx_720(turn_deg, 105.0, 1.89);
                const int cand_turn_sign = (yaw_dx > 0.0) ? 1 : (yaw_dx < 0.0 ? -1 : 0);
                const bool concave_into_open_water =
                    locked_water_side != 0 &&
                    cand_turn_sign == locked_water_side &&
                    std::abs(heading_err_deg) >= 95.0 &&
                    !safe_water.empty() &&
                    ray_hits_water(safe_water, geometry, move_step.feet, move_step.heading, cur_scale, false);
                const bool concave_confirmed =
                    !concave_into_open_water &&
                    corner_turn_guard.confirm_concave_turn(now_corner_s, cand_turn_sign, locked_water_side);
                if (!concave_confirmed) {
                    detail::emit_info(
                        ctx, std::string("拐角检测到水体侧反弯（切向偏角 ") +
                                 std::to_string(static_cast<int>(std::lround(heading_err_deg))) +
                                 "°），首帧暂缓转镜防单帧噪声误转入水");
                    move_step.bend = true;
                    const double hold_err_deg =
                        (std::abs(fwd_err_deg) > 120.0)
                            ? (static_cast<double>(-locked_water_side) * 12.0)
                            : std::clamp(fwd_err_deg, -18.0, 18.0);
                    move_step.angle = kHeadingForward + hold_err_deg * (std::numbers::pi / 180.0);
                } else {
                    const bool severe_overshoot_recovery = (std::abs(heading_err_deg) >= 115.0);
                    const bool right_angle_corner = (std::abs(heading_err_deg) >= 82.0);
                    const auto guard_block = corner_turn_guard.evaluate_with_recovery(
                        now_corner_s, cand_turn_sign, locked_water_side,
                        severe_overshoot_recovery, right_angle_corner);
                    const bool bounce_locked = (guard_block != PondCornerTurnBlockReason::Allowed);
                    if (std::abs(yaw_dx) >= 20.0 && !bounce_locked) {
                        gate.record_turn(cand_turn_sign, now_corner_s, /*current_step=*/0, std::abs(turn_deg));
                        gate.post_turn_forward_steps = std::clamp(hot_tuning.corner_turn_post_steps, 1, 4);
                        detail::emit_info(
                            ctx,
                            std::string("拐角停步单次校准转镜（切向偏角 ") +
                                std::to_string(static_cast<int>(std::lround(heading_err_deg))) +
                                "°，dx=" + std::to_string(static_cast<int>(std::lround(yaw_dx))) +
                                "，第 " + std::to_string(gate.burst_steps) +
                                "/2 拍，保水" + (locked_water_side < 0 ? "左侧" : "右侧") + "）");
                        nav::CalibratedYawConfig pond_yaw_cfg{};
                        pond_yaw_cfg.deadzone_px = 105.0;
                        pond_yaw_cfg.px_per_deg = 1.89;
                        pond_yaw_cfg.inter_seg_wait_s = 0.04;
                        (void)nav::drag_yaw_calibrated_ex(
                            stick, turn_deg, pond_yaw_cfg,
                            [&]() { return ctx.should_stop() || elapsed(ctx, deadline); },
                            [&](double s_wait) { ctx.clock->sleep_s(s_wait); });
                        apply_camera_yaw_rotation(turn_deg);
                        if (std::abs(turn_deg) >= 35.0) {
                            fail_skip_zone.clear();
                            skip_zone_walk_steps = 0;
                        }
                        const double post_turn_now_s = ctx.clock->now_s();
                        corner_turn_defer_ticks = 0;
                        corner_approach_guard.reset();
                        water_side_flip_guard.reset_streak();
                        corner_turn_guard.record_turn(post_turn_now_s, cand_turn_sign);
                        gate.refresh_cooldown(
                            post_turn_now_s, std::clamp(hot_tuning.corner_turn_cooldown_s, 0.20, 1.20));
                        last_water_cam_align_s = post_turn_now_s;
                        need_water_cam_realign = false;
                        water_cam_tracker.reset();
                        early_water_fish_braked = false;
                        // drag_camera_yaw_calibrated 末尾已等待 inter_seg_wait_s=0.08s（wait_after_last=true），免重复 40ms 睡眠。
                        return PondFlow::ContinueTick;
                    } else if (bounce_locked) {
                        const char* block_cn =
                            (guard_block == PondCornerTurnBlockReason::BounceReversed)
                                ? "7.5s内反向回转"
                                : ((guard_block == PondCornerTurnBlockReason::BurstWindowLimit)
                                       ? "12s内连转达上限"
                                       : "180°翻转后冷却");
                        detail::emit_info(
                            ctx, std::string("拐角校准转镜触发防震荡保护（") + block_cn +
                                     "，切向偏角 " + std::to_string(static_cast<int>(std::lround(heading_err_deg))) +
                                     "°），强制正前迈步脱离拐角");
                        gate.burst_steps = 0;
                        gate.burst_deg = 0.0;
                        gate.cooldown_until_s =
                            std::max(gate.cooldown_until_s, now_corner_s + hot_tuning.corner_bounce_cooldown_s);
                        gate.post_turn_forward_steps =
                            std::max(gate.post_turn_forward_steps, hot_tuning.corner_bounce_forward_steps);
                        const double escape_err_deg =
                            (std::abs(fwd_err_deg) > 120.0)
                                ? (static_cast<double>(-locked_water_side) * 12.0)
                                : std::clamp(fwd_err_deg, -18.0, 18.0);
                        move_step.angle = kHeadingForward + escape_err_deg * (std::numbers::pi / 180.0);
                        // Run 28：窄堤拐角防震荡直接迈出单次果断脱角步（默认 320ms@0.72）。
                        if (hot_tuning.corner_bounce_escape_step_s > 0.01 &&
                            !ctx.should_stop() && !elapsed(ctx, deadline)) {
                            release_sprint_hold(TouchReleaseReason::NormalHold);
                            if (stick.step_move(move_step.angle, 0.72, hot_tuning.corner_bounce_escape_step_s,
                                                /*release_after=*/true)) {
                                last_move_angle = move_step.angle;
                                clear_motion_anchor();
                                ctx.clock->sleep_s(0.04);
                                return PondFlow::ContinueTick;
                            }
                        }
                    }
                }
            }
        } else {
            if (std::abs(heading_err_deg) < 35.0) {
                corner_turn_guard.reset_concave_confirm();
            }
            if (gate.post_turn_forward_steps > 0) {
                --gate.post_turn_forward_steps;
            } else if (corner_turn_guard.observe_straight_aligned(now_corner_s, std::abs(heading_err_deg))) {
                gate.burst_steps = 0;
                gate.burst_deg = 0.0;
                gate.last_turn_sign = 0;
            }
            // 正常巡逻摇杆始终保持正前（仅 ±18° 居中防偏微调），严禁用摇杆在拐角转弯。
            const double clamped_err =
                (std::abs(fwd_err_deg) > 120.0)
                    ? (static_cast<double>(-locked_water_side) * 12.0)
                    : std::clamp(fwd_err_deg, -18.0, 18.0);
            move_step.angle = kHeadingForward + clamped_err * (std::numbers::pi / 180.0);
            const ImageView corner_mask =
                !move_step.mask.empty() ? move_step.mask.view() : active_scene.white_line_mask.view();
            if (!corner_mask.empty() && std::abs(heading_err_deg) <= 35.0) {
                const double fx720 = static_cast<double>(move_step.feet.x) / std::max(0.25, cur_scale);
                const double fy720 = static_cast<double>(move_step.feet.y) / std::max(0.25, cur_scale);
                upcoming_corner = detect_pond_upcoming_corner_720(
                    corner_mask, geometry, cur_scale, fx720, fy720, move_step.heading);
            }
            if (upcoming_corner && stick.last_visual_sprinting()) {
                release_sprint_hold(TouchReleaseReason::NormalHold);
            }
        }
    }
    const bool continuous_hold = stick.is_multitouch();
    const bool gentle_mode =
        move_step.bend || upcoming_corner || pivot_turn_active || guiding_back || canopy_coasting ||
        bypass_step_active || water_edge_nudged || (ahead_fish_slowdown_ticks > 0);
    const double sprint_heading_err_deg =
        std::remainder(move_step.heading - kHeadingForward, 2.0 * std::numbers::pi) * (180.0 / std::numbers::pi);
    // #1630：白线直道前进时若出现黄色跳跃提示（或持续提示满足 2.5s 有限补跳），先于推进尝试翻越台地。
    if (patrol_jump.enabled && ts.jump_prompt_ready && !guiding_back && !bypass_step_active &&
        move_step.status == RouteStatus::Follow) {
        constexpr double kRadToDeg = 180.0 / std::numbers::pi;
        const double jump_now_s = ctx.clock->now_s();
        const double preview_err_deg =
            move_step.preview_xy.has_value()
                ? (std::remainder(
                       std::atan2(static_cast<double>(move_step.preview_xy->y - move_step.feet.y),
                                  static_cast<double>(move_step.preview_xy->x - move_step.feet.x)) -
                           kHeadingForward,
                       2.0 * std::numbers::pi) *
                   kRadToDeg)
                : sprint_heading_err_deg;
        const bool after_pause =
            (last_patrol_step_s > -1e8) && ((jump_now_s - last_patrol_step_s) > kPondJumpAdvanceFreshWindowS);
        PondJumpRouteQuery jq{};
        jq.status = move_step.status;
        jq.pivoting = pivot_turn_active;
        jq.at_corner = corner_approach_guard.is_in_corner_approach();
        jq.corner_deferred = (corner_turn_defer_ticks > 0);
        jq.guiding_back = guiding_back;
        jq.bypass_active = bypass_step_active;
        jq.lost_frames = route_lost_frames;
        jq.last_seen_straight = last_seen_straight;
        jq.after_pause = after_pause;
        jq.heading_err_deg = sprint_heading_err_deg;
        jq.preview_err_deg = preview_err_deg;
        jq.upcoming_corner = upcoming_corner;
        jq.has_fish_candidate = (ahead_fish_slowdown_ticks > 0);
        if (patrol_jump.can_jump_on_route(jq) && execute_patrol_jump_step()) {
            return PondFlow::ContinueTick;
        }
    }
    const double sprint_now_s = ctx.clock->now_s();
    const bool in_corner_cooldown_sprint = corner_gate.in_cooldown(sprint_now_s);
    // 直岸安全疾跑：在 !move_step.bend / !upcoming_corner / 非拐角冷却 / 无前方近岸预警鱼的严格前提下，
    // 允许直线偏角 <= 28.0° 开启自动疾跑（适配钓后轻偏视角直岸转场）。
    const bool straight_sprint_safe =
        (cfg.route_material != "white_line") ||
        (!in_corner_cooldown_sprint && std::abs(sprint_heading_err_deg) <= 28.0);
    const bool want_sprint =
        cfg.enable_sprint && continuous_hold && !gentle_mode && straight_sprint_safe &&
        !in_corner_cooldown_sprint &&
        (sprint_now_s >= recent_too_far_no_sprint_until_s) &&
        dead_end_ticks == 0;
    const bool step_visual_sprinting =
        want_sprint ? detect_is_sprinting(step_frame, *ctx.mapper) : false;
    if (before_step.empty() || bypass_step_active || guiding_back ||
        std::abs(std::remainder(move_step.angle - before_step_move_angle, 2.0 * std::numbers::pi)) > 0.785) {
        set_motion_anchor(step_frame, safe_water, ctx.clock->now_s(), move_step.angle);
    }
    after = {};
    double prev_move_angle = last_move_angle;
    last_move_angle = move_step.angle;
    last_move_mag = gentle_mode ? 0.86 : 1.0;
    bool slewed_camera_this_tick = false;
    bool ahead_warn_set_in_cruise = false;
    auto nav_metric = route_metrics.measure(RoutePhase::Navigation);
    const double pond_nav_t0 = ctx.clock->now_s();
    if (continuous_hold) {
        if (!route_cruise(ctx, stick, move_step, gentle_mode, want_sprint)) {
            release_sprint_hold(TouchReleaseReason::Risk);
            if (!ctx.should_stop() && !elapsed(ctx, deadline)) {
                ++consecutive_touch_failures;
                if (should_retry_pond_cruise_touch_failure(consecutive_touch_failures)) {
                    detail::emit_warn(ctx, "[沿线触控重试] 连续巡航短暂触控未确认（第 " +
                                            std::to_string(consecutive_touch_failures) + "/" +
                                            std::to_string(kPondMaxTransientTouchRetries) +
                                            " 次），等待 220ms 后重检重试");
                    clear_motion_anchor();
                    ctx.clock->sleep_s(kPondTransientTouchRetryBackoffS);
                    return PondFlow::ContinueTick;
                }
                fail("pond_touch_unconfirmed", "沿线触控未成功，已松开摇杆");
            }
            return PondFlow::BreakLoop;
        }
        consecutive_touch_failures = 0;
        SprintHoldConfig sprint_cfg{};
        sprint_cfg.mode = SprintControlMode::VisualTap;
        sprint_cfg.full_hold_settle_s = kPondSprintFullHoldSettleS;
        sprint_cfg.tap_debounce_s = kPondSprintTapDebounceS;
        sprint_cfg.tap_hold_s = 0.04;
        sprint_cfg.max_dark_taps_per_gen = kPondSprintMaxDarkTapsPerGen;
        sprint_cfg.resume_move_on_tap = true;
        (void)stick.maintain_sprint_hold(want_sprint, step_visual_sprinting, sprint_cfg);
        double slew_spent_s = 0.0;
        const bool forbid_moving_slew =
            (cfg.route_material == "white_line" && locked_water_side != 0);
        PondWaterSlewDecision slew_dec{};
        if (!forbid_moving_slew && cfg.auto_lock_pitch && cfg.fishing.use_onnx &&
            (!safe_water.empty() || (inland_ai != nullptr && locked_water_side != 0)) &&
            stall_heal_stage == StallHealStage::None && stall_bypass_remaining == 0) {
            const double deg_per_px = nav_profile.top_down_deg_per_px_720;
            const double feet_x_720 = static_cast<double>(move_step.feet.x) / std::max(0.25, cur_scale);
            const double feet_y_720 = static_cast<double>(move_step.feet.y) / std::max(0.25, cur_scale);
            if (!safe_water.empty()) {
                if (const auto wc = compute_weighted_water_centroid_720(
                        safe_water, geometry, cur_scale, feet_x_720, feet_y_720);
                    wc.has_value()) {
                    const std::optional<double> follow_heading =
                        (cfg.route_material == "white_line" && move_step.status == RouteStatus::Follow)
                            ? std::optional<double>(move_step.heading)
                            : std::nullopt;
                    slew_dec = water_cam_tracker.evaluate_with_heading(
                        wc->x, wc->y, feet_x_720, feet_y_720, follow_heading, deg_per_px, locked_water_side);
                } else if (locked_water_side != 0) {
                    slew_dec = water_cam_tracker.observe_missing_water(locked_water_side, deg_per_px);
                } else {
                    slew_dec = water_cam_tracker.observe_skipped();
                }
            } else if (locked_water_side != 0) {
                slew_dec = water_cam_tracker.observe_missing_water(locked_water_side, deg_per_px);
            } else {
                slew_dec = water_cam_tracker.observe_skipped();
            }
        } else {
            slew_dec = water_cam_tracker.observe_skipped();
        }
        if (!forbid_moving_slew && slew_dec.prefer_stop_realign && !slew_dec.should_slew &&
            (ctx.clock->now_s() - last_water_cam_align_s) >= 1.5) {
            need_water_cam_realign = true;
        }
        if (!forbid_moving_slew && slew_dec.should_slew) {
            const double damped_slew_dx = std::clamp(slew_dec.dx_720, -180.0, 180.0);
            const auto sr = stick.slew_camera(damped_slew_dx, 0.0, /*keep_contact_held=*/true);
            const double est_yaw_deg = sr.applied_dx_720 * nav_profile.top_down_deg_per_px_720;
            if (sr.ok && std::abs(est_yaw_deg) > 0.5) {
                apply_camera_yaw_rotation(est_yaw_deg);
                move_step.heading = rotate_pond_angle_by_camera_yaw(move_step.heading, est_yaw_deg);
                move_step.angle = rotate_pond_angle_by_camera_yaw(move_step.angle, est_yaw_deg);
                prev_move_angle = rotate_pond_angle_by_camera_yaw(prev_move_angle, est_yaw_deg);
                last_move_angle = move_step.angle;
                if (std::abs(est_yaw_deg) >= 5.0 && !ctx.should_stop() && !elapsed(ctx, deadline)) {
                    (void)route_cruise(ctx, stick, move_step, gentle_mode, want_sprint);
                }
                const double slew_now = ctx.clock->now_s();
                if (std::abs(sr.applied_dx_720) >= 15.0 && (slew_now - last_water_cam_align_s) >= 1.2) {
                    detail::emit_info(
                        ctx,
                        std::string("鱼塘巡逻主动转镜（dx=") +
                            std::to_string(static_cast<int>(std::lround(sr.applied_dx_720))) +
                            "，保水" + (locked_water_side < 0 ? "左侧" : (locked_water_side > 0 ? "右侧" : "前方")) +
                            "）");
                }
                last_water_cam_align_s = slew_now;
                slew_spent_s = std::max(0.0, sr.actual_segment_ms * 0.001);
                slewed_camera_this_tick = true;
            }
        } else if ((forbid_moving_slew || slew_dec.should_release_camera) && stick.is_camera_held()) {
            stick.release_camera(TouchReleaseReason::NormalHold);
        }
        // 急弯判定应按相对上一步航向的真实转向角（而非相对屏幕正上方 -90°），
        // 否则面向水域后沿水平岸线直行时每步都误判 sharp_steering=true 被锁死在 80ms 龟速步长。
        const double turn_delta_deg =
            moved ? std::abs(std::remainder(move_step.angle - prev_move_angle, 2.0 * std::numbers::pi)) *
                        (180.0 / std::numbers::pi)
                  : 0.0;
        const bool sharp_steering = pivot_turn_active || turn_delta_deg >= 40.0;
        const double guide_back_slice_s =
            (last_guide_back_dist >= 55.0 * cur_scale) ? 0.26 : 0.14;
        const double bend_dur_s = nav_profile.bend_cruise_step_dur_s;
        const double sharp_bend_dur_s = nav_profile.sharp_bend_cruise_step_dur_s;
        const double sprint_dur_s = nav_profile.sprint_step_dur_s;
        const double gentle_slice_s =
            (tuning.cruise_step_s > 0.0)
                ? std::min(std::max(bend_dur_s, 0.16), tuning.cruise_step_s)
                : ((cfg.route_material == "white_line" && tuning.water_watch_enabled)
                       ? std::max(bend_dur_s, 0.28)
                       : bend_dur_s);
        const double step_slice_s = resolve_pond_cruise_step_slice_s(
            guiding_back, bypass_step_active, sharp_steering, gentle_mode,
            guide_back_slice_s, sharp_bend_dur_s, gentle_slice_s,
            tuning.cruise_step_s, sprint_dur_s);
        const double rem_slice_s = std::max(0.0, step_slice_s - slew_spent_s);
        if (rem_slice_s > 0.005 && !ctx.should_stop() && !elapsed(ctx, deadline)) {
            const double slice_end_s = ctx.clock->now_s() + rem_slice_s;
            const double watch_slice_s = std::clamp(tuning.water_watch_slice_ms / 1000.0, 0.02, 0.20);
            const bool can_water_watch =
                !tuning.running_mode && tuning.water_watch_enabled &&
                (tuning.water_watch_during_guide_back || !guiding_back) &&
                !bypass_step_active && !skip_search_once && pond_scene_water_valid(active_scene);
            // 多核白线巡航切片内每隔 ~115ms 穿插一次 ~20ms 轻量 ONNX fish_det 预刹；
            // 拍首 pre_seg 刚完成同帧全图推理，起始锚定 now-40ms 让切片内仅在中点 ~75ms 触发 1 次（免 t=30ms 紧贴重跑）。
            const bool use_onnx_slice_watch = should_use_onnx_pre_seg_fish_check(
                cfg.route_material == "white_line",
                cfg.fishing.use_onnx,
                ctx.coastal_ai != nullptr && ctx.coastal_ai->fish.ready(),
                ctx.coastal_ai != nullptr && ctx.coastal_ai->allow_parallel());
            double last_onnx_slice_watch_s = ctx.clock->now_s() - 0.040;
            while (!ctx.should_stop() && !elapsed(ctx, deadline)) {
                const double left_s = slice_end_s - ctx.clock->now_s();
                if (left_s <= 0.005) break;
                ctx.clock->sleep_s(std::min(left_s, watch_slice_s));
                if (!can_water_watch || ctx.should_stop() || elapsed(ctx, deadline)) continue;
                auto watch_cap = ctx.frames->capture();
                if (!watch_cap.ok() || !frame_geometry_ok(ctx, watch_cap.value.view(), geometry, safe)) {
                    continue;
                }
                if (!route_frame_changed(step_frame, watch_cap.value.view())) {
                    continue;
                }
                const double slice_now_s = ctx.clock->now_s();
                bool watch_ahead_warn = false;
                if (use_onnx_slice_watch) {
                    if ((slice_now_s - last_onnx_slice_watch_s) < 0.115) {
                        continue;
                    }
                    last_onnx_slice_watch_s = slice_now_s;
                    if (onnx_watch_sees_reachable_fish(
                            watch_cap.value.view(), active_scene, move_step.mask.view(),
                            move_step.feet, /*chain_relaxed=*/false, nullptr, nullptr, &watch_ahead_warn)) {
                        release_sprint_hold(TouchReleaseReason::Interact);
                        clear_motion_anchor();
                        early_water_fish_braked = true;
                        PETIT_DBG_LOG(ctx, "[水体连续找鱼] 巡航切片 ONNX 命中可达鱼影，立即松杆刹停");
                        break;
                    }
                } else if (water_watch_sees_fish(watch_cap.value.view(), active_scene, move_step.mask.view(),
                                                 move_step.feet, &watch_ahead_warn)) {
                    release_sprint_hold(TouchReleaseReason::Interact);
                    clear_motion_anchor();
                    early_water_fish_braked = true;
                    PETIT_DBG_LOG(ctx, "[水体连续找鱼] 巡航切片中命中水中鱼影，立即松杆刹停");
                    break;
                }
                if (watch_ahead_warn) {
                    if (stick.last_visual_sprinting()) {
                        release_sprint_hold(TouchReleaseReason::NormalHold);
                    }
                    stick.set_sprinting_state(false);
                    ahead_fish_slowdown_ticks = std::max(ahead_fish_slowdown_ticks, 2);
                    ahead_warn_set_in_cruise = true;
                    PETIT_DBG_LOG(ctx, "[水体连续找鱼] 巡航切片发现本侧前方近岸预警鱼，立即断疾跑切入缓步接鱼");
                    break;
                }
            }
        }
        // 多指连续持杆下正常弯道与白线水缘微调不再每拍松杆；
        // 原地 pivot、脱线重获（guiding_back）、避障脱困（bypass_step_active）或非白线水缘避让必须步后松杆防过冲。
        const bool need_release_after_step =
            pivot_turn_active || guiding_back || bypass_step_active ||
            (water_edge_nudged && cfg.route_material != "white_line");
        if (need_release_after_step && stick.is_move_held()) {
            release_sprint_hold(TouchReleaseReason::NormalHold);
        }
    } else {
        release_sprint_hold(TouchReleaseReason::NormalHold);
        if (!route_step(ctx, stick, move_step)) {
            if (!ctx.should_stop() && !elapsed(ctx, deadline)) {
                ++consecutive_touch_failures;
                if (should_retry_pond_cruise_touch_failure(consecutive_touch_failures)) {
                    detail::emit_warn(ctx, "[沿线触控重试] 步进巡航短暂触控未确认（第 " +
                                            std::to_string(consecutive_touch_failures) + "/" +
                                            std::to_string(kPondMaxTransientTouchRetries) +
                                            " 次），等待 220ms 后重检重试");
                    clear_motion_anchor();
                    ctx.clock->sleep_s(kPondTransientTouchRetryBackoffS);
                    return PondFlow::ContinueTick;
                }
                fail("pond_touch_unconfirmed", "沿线触控未成功，已松开摇杆");
            }
            return PondFlow::BreakLoop;
        }
        consecutive_touch_failures = 0;
    }
    if (!slewed_camera_this_tick) {
        prev_nearest = move_step.nearest;
        prev_heading = move_step.heading;
        has_prev_route = true;
    }
    heading = move_step.heading;
    moved = true;
    const double step_done_s = ctx.clock->now_s();
    last_patrol_step_s = step_done_s;
    const bool step_was_straight =
        !guiding_back && !bypass_step_active && move_step.status == RouteStatus::Follow &&
        !move_step.bend && !upcoming_corner &&
        std::abs(sprint_heading_err_deg) <= kPondJumpMaxStraightHeadingDeg;
    last_seen_straight = step_was_straight;
    if (patrol_jump.enabled && patrol_jump.consumed && step_was_straight && ahead_fish_slowdown_ticks == 0) {
        patrol_jump.mark_straight_advance(step_done_s);
    }
    if (inner_bank_enabled && !guiding_back && !bypass_step_active &&
        move_step.status == RouteStatus::Follow) {
        inner_bank_turns.record_forward_step();
    }
    if (!guiding_back && !bypass_step_active && move_step.status == RouteStatus::Follow) {
        ++running_mode_lap_move_steps;
        maybe_count_running_lap();
        if (fail_skip_zone.size() > 0) {
            ++skip_zone_walk_steps;
            if (skip_zone_walk_steps >= 3) {
                fail_skip_zone.clear();
                skip_zone_walk_steps = 0;
                PETIT_DBG_LOG(ctx, "[跳过区自动失效] 沿线正常直行满 3 步已换站位，清空旧屏幕跳过区");
            }
        }
    }
    if (ahead_fish_slowdown_ticks > 0 && !ahead_warn_set_in_cruise) {
        --ahead_fish_slowdown_ticks;
    }
    if (red_retry_protect_ticks > 0) {
        --red_retry_protect_ticks;
    }
    // 主巡逻步末拍尾白名单授权：仅健康直行无转向/无水缘微调/无减速/无刹停时，才允许下拍按 L1 运动门控复用分割。
    const bool steady_straight_for_pond_seg =
        step_was_straight && !slewed_camera_this_tick && !pivot_turn_active && !water_edge_nudged &&
        !need_water_cam_realign && ahead_fish_slowdown_ticks == 0 &&
        red_retry_protect_ticks == 0 && !early_water_fish_braked && !chain_fish_ready &&
        cfg.fishing.use_onnx && ts.scene.from_onnx && pond_scene_water_valid(ts.scene);
    if (steady_straight_for_pond_seg) {
        allow_next_pond_seg_reuse_ = true;
    } else {
        invalidate_pond_seg_reuse();
    }
    // 主巡逻步末按拍首定周期控频：非连续持杆步封顶 0.12s，连续持杆步亦设 0.10s 下限防短路空转；
    // 若巡航切片内已因命中可达鱼影提前松杆刹停（early_water_fish_braked），立即交接下拍锁鱼，省去剩余拍尾空等。
    if (!early_water_fish_braked) {
        const double target_period_s = continuous_hold ? 0.10 : 0.12;
        detail::sleep_until_deadline(ctx.clock, ts.iter_start_s + target_period_s);
    }
    pond_nav_step_sum_s += std::max(0.0, ctx.clock->now_s() - pond_nav_t0);
    ++pond_nav_steps;
    last_cast_released_here = false;
    return PondFlow::NextStep;
}

bool PondPatrolSession::run_white_line_running_mode() {
    detail::emit_info(
        ctx,
        std::string("白线鱼塘（全时段通用寻路 / 跑步模式）：已切换至 WhiteLineNavigator 统一内核（目标 ") +
            (tuning.running_mode_target_laps > 0
                 ? (std::to_string(tuning.running_mode_target_laps) + " 圈")
                 : std::string("持续绕塘")) +
            "）");
    class PondRunningHooks final : public nav::IWhiteLineTaskHooks {
    public:
        PondRunningHooks(TaskContext& c, Size geom, double sc, int target_laps)
            : ctx_(c), geometry_(geom), scale_(sc), target_laps_(target_laps) {}

        nav::WhiteLineHookResult on_start_ready(Image& /*frame*/,
                                                const nav::WhiteLineSnapshot& snap,
                                                VirtualJoystick& /*j*/) override {
            lock_water_side_if_needed(snap);
            return {};
        }

        nav::WhiteLineHookResult on_frame_observed(Image& /*frame*/,
                                                   int /*forward_steps*/,
                                                   const nav::WhiteLineSnapshot& snap,
                                                   VirtualJoystick& /*j*/) override {
            lock_water_side_if_needed(snap);
            return {};
        }

        nav::WhiteLineHookResult on_corner_before_turn(Image& /*frame*/,
                                                       double /*heading*/,
                                                       VirtualJoystick& /*j*/) override {
            ++corner_turns_;
            if (target_laps_ > 0 && corner_turns_ >= target_laps_ * 4) {
                return {nav::HookDecision::Complete,
                        "跑步模式已完成目标 " + std::to_string(target_laps_) + " 圈验证"};
            }
            return {};
        }

        int preferred_turn_sign() const override {
            return (locked_water_side_ != 0) ? -locked_water_side_ : 0;
        }

    private:
        void lock_water_side_if_needed(const nav::WhiteLineSnapshot& snap) {
            if (locked_water_side_ != 0 || snap.water_mask.empty()) return;
            if (const auto wc = water_mask_centroid_720(snap.water_mask.view(), geometry_, scale_);
                wc.has_value()) {
                const double fx720 = static_cast<double>(snap.route.feet.x) / std::max(0.25, scale_);
                locked_water_side_ = (wc->x < fx720) ? -1 : 1;
                detail::emit_info(
                    ctx_,
                    locked_water_side_ < 0
                        ? "白线鱼塘（通用寻路）：水体位于视角左侧，锁定左侧保水"
                        : "白线鱼塘（通用寻路）：水体位于视角右侧，锁定右侧保水");
            }
        }

        TaskContext& ctx_;
        Size geometry_{};
        double scale_ = 1.0;
        int target_laps_ = 0;
        int locked_water_side_ = 0;
        int corner_turns_ = 0;
    };

    nav::WhiteLineNavConfig nav_cfg{};
    nav_cfg.task_label = "白线鱼塘";
    nav_cfg.line_detector = (inland_ai != nullptr) ? "ai" : "cv";
    nav_cfg.dead_end_mode = "uturn";
    nav_cfg.auto_lock_pitch = cfg.auto_lock_pitch;
    nav_cfg.auto_jump = cfg.fishing.auto_jump;
    nav_cfg.continuous_cruise = true;
    nav_cfg.max_total_minutes = std::max(1.0, (deadline - start_s) / 60.0);
    nav_cfg.hot_reload_path = "/data/local/tmp/petit_pond_white_line_tuning.json";
    nav_cfg.profile_rel_path = "task_profiles/fishing.json";
    nav_cfg.profile_section = "pond_white_line";

    PondRunningHooks hooks(ctx, geometry, ctx.mapper->scale(), tuning.running_mode_target_laps);
    nav::WhiteLineNavigator navigator(ctx, nav_cfg, &hooks);
    const nav::WhiteLineRunStats stats = navigator.run();
    out.ok = stats.completed;
    out.message = stats.reason;
    return stats.completed;
}

} // namespace petit::pond_internal
