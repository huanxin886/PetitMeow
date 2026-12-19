#include "pond_session.hpp"

#include <algorithm>
#include <cmath>
#include <numbers>
#include <string>

#include "../water_mask_common.hpp"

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
    if (cfg.fishing.auto_claim_footprints && !ctx.should_stop() && !elapsed(ctx, deadline)) {
        const double fp_now = ctx.clock->now_s();
        if (!pond_startup_fp_checked || (fp_now - last_pond_fp_poll_s) >= 3.0) {
            const FootprintsBoundaryKind boundary =
                pond_startup_fp_checked ? FootprintsBoundaryKind::PatrolGap : FootprintsBoundaryKind::Startup;
            pond_startup_fp_checked = true;
            last_pond_fp_poll_s = fp_now;
            if (stick.is_camera_held()) {
                stick.release_camera(TouchReleaseReason::Interact);
            }
            const auto fp_r = detail::maybe_claim_hud_footprints_scheduled(ctx, step_frame, fp_state, boundary);
            out.footprints_claimed = fp_state.total_claimed;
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
    bool water_edge_nudged = false;
    // guiding_back 与窄白线反向撤离步已做过校验，严禁再被水缘切线微调偏转方向。
    if (!guiding_back && !(bypass_step_active && stall_bypass_backout_tried) &&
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
    const bool continuous_hold = stick.is_multitouch();
    const bool gentle_mode =
        move_step.bend || pivot_turn_active || guiding_back || canopy_coasting || bypass_step_active ||
        water_edge_nudged;
    const bool want_sprint = cfg.enable_sprint && continuous_hold && !gentle_mode && dead_end_ticks == 0;
    const bool step_visual_sprinting =
        want_sprint ? detect_is_sprinting(step_frame, *ctx.mapper) : false;
    if (before_step.empty() || bypass_step_active || guiding_back ||
        std::abs(std::remainder(move_step.angle - before_step_move_angle, 2.0 * std::numbers::pi)) > 0.785) {
        set_motion_anchor(step_frame, safe_water, ctx.clock->now_s(), move_step.angle);
    }
    after = {};
    last_move_angle = move_step.angle;
    last_move_mag = gentle_mode ? 0.86 : 1.0;
    bool slewed_camera_this_tick = false;
    auto nav_metric = route_metrics.measure(RoutePhase::Navigation);
    const double pond_nav_t0 = ctx.clock->now_s();
    if (continuous_hold) {
        if (!route_cruise(ctx, stick, move_step, gentle_mode, want_sprint)) {
            release_sprint_hold(TouchReleaseReason::Risk);
            if (!ctx.should_stop() && !elapsed(ctx, deadline)) {
                fail("pond_touch_unconfirmed", "沿线触控未成功，已松开摇杆");
            }
            return PondFlow::BreakLoop;
        }
        if (want_sprint) {
            const double full_since = stick.move_full_outer_since_s();
            if (full_since >= 0.0) {
                const double held_s = std::max(0.0, ctx.clock->now_s() - full_since);
                if (held_s < kPondSprintFullHoldSettleS && !ctx.should_stop() && !elapsed(ctx, deadline)) {
                    ctx.clock->sleep_s(kPondSprintFullHoldSettleS - held_s);
                }
            }
            const std::uint64_t cur_gen = stick.move_hold_generation();
            if (cur_gen != sprint_state.last_hold_gen) {
                sprint_state.last_hold_gen = cur_gen;
                sprint_state.same_gen_dark_taps = 0;
            }
            if (step_visual_sprinting) {
                sprint_state.last_visual_sprinting = true;
                sprint_state.same_gen_dark_taps = 0;
                stick.set_sprinting_state(true);
            } else {
                sprint_state.last_visual_sprinting = false;
                stick.set_sprinting_state(false);
                const double sp_now = ctx.clock->now_s();
                const double hold_s = (stick.move_full_outer_since_s() >= 0.0)
                                          ? std::max(0.0, sp_now - stick.move_full_outer_since_s())
                                          : 0.0;
                if (stick.is_move_outer_ring_held() &&
                    hold_s >= kPondSprintFullHoldSettleS - 1e-6 &&
                    (sp_now - sprint_state.last_tap_s) >= kPondSprintTapDebounceS &&
                    sprint_state.same_gen_dark_taps < kPondSprintMaxDarkTapsPerGen) {
                    if (stick.tap_slot("sprint_button", 0.04, /*resume_move=*/true)) {
                        sprint_state.last_tap_s = ctx.clock->now_s();
                        ++sprint_state.same_gen_dark_taps;
                        stick.set_sprinting_state(true);
                    }
                }
            }
        } else {
            sprint_state.last_visual_sprinting = false;
            stick.set_sprinting_state(false);
        }
        double slew_spent_s = 0.0;
        PondWaterSlewDecision slew_dec{};
        if (cfg.auto_lock_pitch && cfg.fishing.use_onnx && !safe_water.empty() &&
            stall_heal_stage == StallHealStage::None && stall_bypass_remaining == 0) {
            const double deg_per_px = stick.effective_deg_per_camera_px720();
            const double feet_x_720 = static_cast<double>(move_step.feet.x) / std::max(0.25, cur_scale);
            const double feet_y_720 = static_cast<double>(move_step.feet.y) / std::max(0.25, cur_scale);
            if (const auto wc = compute_weighted_water_centroid_720(
                    safe_water, geometry, cur_scale, feet_x_720, feet_y_720);
                wc.has_value()) {
                slew_dec = water_cam_tracker.evaluate(wc->x, wc->y, feet_x_720, feet_y_720, deg_per_px);
            } else {
                slew_dec = water_cam_tracker.observe_skipped();
            }
        } else {
            slew_dec = water_cam_tracker.observe_skipped();
        }
        if (slew_dec.prefer_stop_realign) {
            need_water_cam_realign = true;
        }
        if (slew_dec.should_slew) {
            const auto sr = stick.slew_camera(slew_dec.dx_720, 0.0, /*keep_contact_held=*/true);
            if (sr.ok && std::abs(sr.expected_yaw_deg) > 1e-3) {
                apply_camera_yaw_rotation(sr.expected_yaw_deg);
                move_step.heading = rotate_pond_angle_by_camera_yaw(move_step.heading, sr.expected_yaw_deg);
                move_step.angle = rotate_pond_angle_by_camera_yaw(move_step.angle, sr.expected_yaw_deg);
                last_move_angle = move_step.angle;
                if (std::abs(sr.expected_yaw_deg) >= 5.0 && !ctx.should_stop() && !elapsed(ctx, deadline)) {
                    (void)route_cruise(ctx, stick, move_step, gentle_mode, want_sprint);
                }
                last_water_cam_align_s = ctx.clock->now_s();
                slew_spent_s = std::max(0.0, sr.actual_segment_ms * 0.001);
                slewed_camera_this_tick = true;
            }
        } else if (slew_dec.should_release_camera && stick.is_camera_held()) {
            stick.release_camera(TouchReleaseReason::NormalHold);
        }
        // 急弯判定应按相对上一步航向的真实转向角（而非相对屏幕正上方 -90°），
        // 否则面向水域后沿水平岸线直行时每步都误判 sharp_steering=true 被锁死在 80ms 龟速步长。
        const double turn_delta_deg =
            moved ? std::abs(std::remainder(move_step.angle - last_move_angle, 2.0 * std::numbers::pi)) *
                        (180.0 / std::numbers::pi)
                  : 0.0;
        const bool sharp_steering = pivot_turn_active || turn_delta_deg >= 40.0;
        const double guide_back_slice_s =
            (last_guide_back_dist >= 55.0 * cur_scale) ? 0.26 : 0.14;
        const double gentle_slice_s =
            (cfg.route_material == "white_line" && tuning.water_watch_enabled)
                ? std::max(kPondBendCruiseStepDurS, 0.28)
                : kPondBendCruiseStepDurS;
        const double step_slice_s =
            guiding_back
                ? guide_back_slice_s
                : (sharp_steering
                       ? kPondSharpBendCruiseStepDurS
                       : (gentle_mode ? gentle_slice_s
                                      : (tuning.cruise_step_s > 0.0 ? tuning.cruise_step_s : kPondSprintStepDurS)));
        const double rem_slice_s = std::max(0.0, step_slice_s - slew_spent_s);
        if (rem_slice_s > 0.005 && !ctx.should_stop() && !elapsed(ctx, deadline)) {
            // 持续水体算法检测水中鱼影（替代固定间隔盲目 sleep_s）：
            // 在巡航切片窗口内高频抓帧并运行轻量水体掩膜背景差分算法，一见鱼影即刻松杆刹停。
            const double slice_end_s = ctx.clock->now_s() + rem_slice_s;
            const double watch_slice_s = std::clamp(tuning.water_watch_slice_ms / 1000.0, 0.02, 0.20);
            const bool can_water_watch =
                tuning.water_watch_enabled &&
                (tuning.water_watch_during_guide_back || !guiding_back) &&
                !bypass_step_active && !skip_search_once && pond_scene_water_valid(active_scene);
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
                if (water_watch_sees_fish(watch_cap.value.view(), active_scene, move_step.mask.view(),
                                          move_step.feet)) {
                    release_sprint_hold(TouchReleaseReason::Interact);
                    early_water_fish_braked = true;
                    PETIT_DBG_LOG(ctx, "[水体连续找鱼] 巡航切片中命中水中鱼影，立即松杆刹停");
                    break;
                }
            }
        }
        // 90° 拐角/弯道短步结束后先松杆，避免在 ~350-500ms 分割推理期间继续全速冲出白线引发 guide_back/误掉头。
        if ((move_step.bend || pivot_turn_active) && stick.is_move_held()) {
            release_sprint_hold(TouchReleaseReason::NormalHold);
        }
    } else {
        release_sprint_hold(TouchReleaseReason::NormalHold);
        if (!route_step(ctx, stick, move_step)) {
            if (!ctx.should_stop() && !elapsed(ctx, deadline)) {
                fail("pond_touch_unconfirmed", "沿线触控未成功，已松开摇杆");
            }
            return PondFlow::BreakLoop;
        }
    }
    if (!slewed_camera_this_tick) {
        prev_nearest = move_step.nearest;
        prev_heading = move_step.heading;
        has_prev_route = true;
    }
    heading = move_step.heading;
    moved = true;
    if (!continuous_hold) {
        ctx.clock->sleep_s(0.10);
    }
    pond_nav_step_sum_s += std::max(0.0, ctx.clock->now_s() - pond_nav_t0);
    ++pond_nav_steps;
    last_cast_released_here = false;
    return PondFlow::NextStep;
}

} // namespace petit::pond_internal
