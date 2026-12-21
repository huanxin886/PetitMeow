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
    // 水体侧几何不变量校验：若水体落在 -locked_water_side 则立刻翻转 ±180°，消灭拐角 +180/-180 乒乓拉扯与掉头逆行。
    if (cfg.route_material == "white_line" && !guiding_back && !bypass_step_active &&
        move_step.status == RouteStatus::Follow && locked_water_side != 0 && !safe_water.empty()) {
        const double step_feet_x_720 = static_cast<double>(move_step.feet.x) / std::max(0.25, cur_scale);
        const double step_feet_y_720 = static_cast<double>(move_step.feet.y) / std::max(0.25, cur_scale);
        bool arm_flipped = false;
        const double fixed_angle = enforce_pond_water_side_angle_720(
            safe_water, geometry, cur_scale, step_feet_x_720, step_feet_y_720,
            move_step.angle, locked_water_side, &arm_flipped);
        if (arm_flipped) {
            constexpr double kRadToDeg = 180.0 / std::numbers::pi;
            const int old_err_deg = static_cast<int>(std::lround(
                std::remainder(move_step.angle - kHeadingForward, 2.0 * std::numbers::pi) * kRadToDeg));
            const int new_err_deg = static_cast<int>(std::lround(
                std::remainder(fixed_angle - kHeadingForward, 2.0 * std::numbers::pi) * kRadToDeg));
            move_step.angle = fixed_angle;
            move_step.heading = std::remainder(move_step.heading + std::numbers::pi, 2.0 * std::numbers::pi);
            detail::emit_info(
                ctx,
                std::string("白线航向与固定保水侧反向，已翻转 180° 对齐前进臂（偏角 ") +
                    std::to_string(old_err_deg) + "° -> " + std::to_string(new_err_deg) + "°）");
        }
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
    // 单镜头控制器 · 严禁边跑边转 + 正常巡逻纯前向摇杆 + 拐角停步单次校准转镜到位。
    bool upcoming_corner = false;
    if (cfg.auto_lock_pitch && cfg.route_material == "white_line" &&
        !guiding_back && !bypass_step_active && move_step.status == RouteStatus::Follow &&
        locked_water_side != 0) {
        constexpr double kRadToDeg = 180.0 / std::numbers::pi;
        const double now_corner_s = ctx.clock->now_s();
        if (now_corner_s - last_corner_turn_s > 4.2) {
            last_corner_turn_sign = 0;
            corner_turn_burst_steps = 0;
            corner_turn_burst_deg = 0.0;
        }
        const double heading_err_deg =
            std::remainder(move_step.heading - kHeadingForward, 2.0 * std::numbers::pi) * kRadToDeg;
        const double fwd_err_deg =
            std::remainder(move_step.angle - kHeadingForward, 2.0 * std::numbers::pi) * kRadToDeg;
        const double corner_trigger_deg = (corner_turn_burst_steps > 0) ? 50.0 : 44.0;
        const bool in_corner_cooldown = (now_corner_s < corner_turn_cooldown_until_s) || (post_turn_forward_steps > 0);
        const bool need_stop_turn = !in_corner_cooldown && std::abs(heading_err_deg) > corner_trigger_deg;
        if (need_stop_turn) {
            if (corner_turn_burst_steps >= 2 || corner_turn_burst_deg >= 135.0) {
                detail::emit_info(
                    ctx,
                    std::string("拐角停步转镜已达单弯上限（连转 ") +
                        std::to_string(corner_turn_burst_steps) + " 拍/" +
                        std::to_string(static_cast<int>(std::lround(corner_turn_burst_deg))) +
                        "°），立即正前迈步走出拐角");
                corner_turn_burst_steps = 0;
                corner_turn_burst_deg = 0.0;
                last_corner_turn_sign = 0;
                corner_turn_cooldown_until_s = now_corner_s + 1.0;
                post_turn_forward_steps = 2;
                const double escape_err_deg =
                    (std::abs(fwd_err_deg) > 120.0)
                        ? (static_cast<double>(-locked_water_side) * 12.0)
                        : std::clamp(fwd_err_deg, -18.0, 18.0);
                move_step.angle = kHeadingForward + escape_err_deg * (std::numbers::pi / 180.0);
            } else {
                ++running_mode_backward_blocks;
                release_sprint_hold(TouchReleaseReason::Interact);
                double turn_deg = heading_err_deg;
                if (std::abs(turn_deg) >= 165.0) {
                    const int locked_turn_sign =
                        (last_corner_turn_sign != 0) ? last_corner_turn_sign : -locked_water_side;
                    turn_deg = static_cast<double>(locked_turn_sign) * 90.0;
                } else if (std::abs(turn_deg) > 135.0) {
                    turn_deg = (turn_deg >= 0.0 ? 1.0 : -1.0) * 90.0;
                } else {
                    turn_deg = std::clamp(turn_deg, -95.0, 95.0);
                }
                const double yaw_dx = pond_corner_yaw_dx(turn_deg);
                const int cand_turn_sign = (yaw_dx > 0.0) ? 1 : (yaw_dx < 0.0 ? -1 : 0);
                const bool bounce_locked =
                    (cand_turn_sign != 0 && last_corner_turn_sign != 0 &&
                     cand_turn_sign == -last_corner_turn_sign &&
                     (now_corner_s - last_corner_turn_s) < 4.0);
                if (std::abs(yaw_dx) >= 20.0 && !bounce_locked) {
                    last_corner_turn_sign = cand_turn_sign;
                    last_corner_turn_s = now_corner_s;
                    ++corner_turn_burst_steps;
                    corner_turn_burst_deg += std::abs(turn_deg);
                    post_turn_forward_steps = 3;
                    detail::emit_info(
                        ctx,
                        std::string("拐角停步单次校准转镜（切向偏角 ") +
                            std::to_string(static_cast<int>(std::lround(heading_err_deg))) +
                            "°，dx=" + std::to_string(static_cast<int>(std::lround(yaw_dx))) +
                            "，第 " + std::to_string(corner_turn_burst_steps) +
                            "/2 拍，保水" + (locked_water_side < 0 ? "左侧" : "右侧") + "）");
                    nav::drag_camera_yaw_calibrated(
                        stick, turn_deg, 105.0, 1.89,
                        [&]() { return ctx.should_stop() || elapsed(ctx, deadline); },
                        [&](double s_wait) { ctx.clock->sleep_s(s_wait); });
                    apply_camera_yaw_rotation(turn_deg);
                    if (std::abs(turn_deg) >= 45.0) {
                        fail_skip_zone.clear();
                    }
                    const double post_turn_now_s = ctx.clock->now_s();
                    last_corner_turn_s = post_turn_now_s;
                    corner_turn_cooldown_until_s = post_turn_now_s + 0.90;
                    last_water_cam_align_s = post_turn_now_s;
                    need_water_cam_realign = false;
                    water_cam_tracker.reset();
                    // 停步转镜后等待 1 帧镜头画面稳定。
                    ctx.clock->sleep_s(0.04);
                    return PondFlow::ContinueTick;
                }
            }
        } else {
            if (post_turn_forward_steps > 0) {
                --post_turn_forward_steps;
            } else if (std::abs(heading_err_deg) <= 25.0) {
                corner_turn_burst_steps = 0;
                corner_turn_burst_deg = 0.0;
                if (std::abs(heading_err_deg) <= 18.0) {
                    last_corner_turn_sign = 0;
                }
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
            if (upcoming_corner && sprint_state.last_visual_sprinting) {
                release_sprint_hold(TouchReleaseReason::NormalHold);
            }
        }
    }
    const bool continuous_hold = stick.is_multitouch();
    const bool gentle_mode =
        move_step.bend || upcoming_corner || pivot_turn_active || guiding_back || canopy_coasting ||
        bypass_step_active || water_edge_nudged;
    const bool want_sprint = cfg.enable_sprint && continuous_hold && !gentle_mode && dead_end_ticks == 0;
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
        const bool forbid_moving_slew =
            (cfg.route_material == "white_line" && locked_water_side != 0);
        PondWaterSlewDecision slew_dec{};
        if (!forbid_moving_slew && cfg.auto_lock_pitch && cfg.fishing.use_onnx &&
            (!safe_water.empty() || (inland_ai != nullptr && locked_water_side != 0)) &&
            stall_heal_stage == StallHealStage::None && stall_bypass_remaining == 0) {
            const double deg_per_px = kPondTopDownDegPerPx720;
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
            const double est_yaw_deg = sr.applied_dx_720 * kPondTopDownDegPerPx720;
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
        const double gentle_slice_s =
            (tuning.cruise_step_s > 0.0)
                ? std::min(kPondBendCruiseStepDurS, tuning.cruise_step_s)
                : ((cfg.route_material == "white_line" && tuning.water_watch_enabled)
                       ? std::max(kPondBendCruiseStepDurS, 0.28)
                       : kPondBendCruiseStepDurS);
        const double step_slice_s =
            guiding_back
                ? guide_back_slice_s
                : (sharp_steering
                       ? kPondSharpBendCruiseStepDurS
                       : (gentle_mode ? gentle_slice_s
                                      : (tuning.cruise_step_s > 0.0 ? tuning.cruise_step_s : kPondSprintStepDurS)));
        const double rem_slice_s = std::max(0.0, step_slice_s - slew_spent_s);
        if (rem_slice_s > 0.005 && !ctx.should_stop() && !elapsed(ctx, deadline)) {
            const double slice_end_s = ctx.clock->now_s() + rem_slice_s;
            const double watch_slice_s = std::clamp(tuning.water_watch_slice_ms / 1000.0, 0.02, 0.20);
            const bool can_water_watch =
                !tuning.running_mode && tuning.water_watch_enabled &&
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
        // 多指连续持杆下正常弯道（move_step.bend）与白线水缘微调不再每拍松杆（避免 400ms 推理期原地刹车），
        // 仅原地 pivot 或非白线水缘避让触发时松杆保安全。
        const bool need_release_after_step =
            pivot_turn_active || (water_edge_nudged && cfg.route_material != "white_line");
        if (need_release_after_step && stick.is_move_held()) {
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
    if (!guiding_back && !bypass_step_active && move_step.status == RouteStatus::Follow) {
        ++running_mode_lap_move_steps;
        maybe_count_running_lap();
    }
    if (!continuous_hold) {
        ctx.clock->sleep_s(0.10);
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

    PondRunningHooks hooks(ctx, geometry, ctx.mapper->scale(), tuning.running_mode_target_laps);
    nav::WhiteLineNavigator navigator(ctx, nav_cfg, &hooks);
    const nav::WhiteLineRunStats stats = navigator.run();
    out.ok = stats.completed;
    out.message = stats.reason;
    return stats.completed;
}

} // namespace petit::pond_internal
