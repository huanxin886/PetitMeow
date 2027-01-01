#include "coastal_session.hpp"

#include <algorithm>
#include <cmath>
#include <string>

namespace petit::patrol_internal {

TickFlow CoastalPatrolSession::run_contour_and_lost_step(CoastalTickState& ts) {
    const ImageView fv = ts.fv;
    const double now = ts.now;
    const double frame_age_s = ts.frame_age_s;
    const auto& scene = ts.scene;
    const OceanSegmentResult& ocean = ts.scene.ocean;
    const Image& pier_mask = ts.scene.pier_mask_small;
    const auto& steer_mask_view = ts.steer_mask_view;
    const auto& s3_dec = ts.s3_dec;
    const PierObstacleState& pier_state = ts.s3_dec.pier;
    const CoastlineAnalysis& coast = ts.s3_dec.coast;
    const bool feet_on_real_pier = ts.feet_on_real_pier;
    const bool pier_signal_valid = ts.pier_signal_valid;
    const bool pier_early_warning = ts.pier_early_warning;
    const double deep_ahead_water_ratio = ts.deep_ahead_water_ratio;
    const bool out_of_zone = ts.out_of_zone;
    auto& eff_contour_offset = ts.eff_contour_offset;
    auto& contour_plan = ts.contour_plan;
    auto& glide = ts.glide;
    auto& contour_or_1d_lost = ts.contour_or_1d_lost;
    auto& vision_trust = ts.vision_trust;
    auto& did_nav_recovery = ts.did_nav_recovery;
    auto& commanded_walk = ts.commanded_walk;
    auto& walk_angle = ts.walk_angle;
    auto& walk_mag = ts.walk_mag;
    (void)ocean;
    (void)feet_on_real_pier;

    // 4. 2D 距离场等高线规划（消费 S3 tight_shore 推荐偏移 ~50px，常规巡航直接复用 s3_dec.plan_2d 零重复 EDT）：
    //    ONNX 模式下不再叠加自创 wading_bias，避免把紧贴海边的巡逻轨推向干沙滩。
    const double wading_bias = (!scene.used_coastal_seg_onnx && !scene.on_tidal_flat && coast.feet_water_ratio >= 0.45) ? 20.0 : 0.0;
    const double s3_base_offset = std::clamp(s3_dec.recommended_offset_px_720, 38.0, 90.0);
    const double contour_offset =
        std::clamp(s3_base_offset + ((now < contour_bump_boost_until) ? 65.0 : 0.0) + wading_bias,
                   38.0, 120.0);
    ts.eff_contour_offset =
        pier_tuning.pure_yaw_steer_enabled
            ? 36.0
            : (scene.on_tidal_flat
                   ? std::min(contour_offset, 55.0)
                   : ((scene.tidal_ratio >= 0.05) ? std::min(contour_offset, 50.0) : contour_offset));
    const bool can_reuse_s3_plan =
        s3_dec.plan_2d.has_value() && !pier_state.detected &&
        std::abs(eff_contour_offset - s3_dec.recommended_offset_px_720) <= 3.0;
    ts.contour_plan =
        (use_contour_2d && (coast.ocean_ratio >= 0.03 || pier_state.detected) && side != OceanSide::None)
            ? (can_reuse_s3_plan
                   ? s3_dec.plan_2d
                   : plan_coastal_contour_2d(steer_mask_view, side, pier_mask.view(), eff_contour_offset,
                                             (pier_state.detected || pier_tuning.pure_yaw_steer_enabled) ? 135.0 : 165.0,
                                             280.0, 640.0, 420.0,
                                             kDefaultPierExtraPadPx720, /*allow_pier_only=*/pier_state.detected))
            : std::nullopt;

    ts.glide = evaluate_bridge_glide(coast, prev_ahead_x);
    ts.contour_or_1d_lost =
        (coast.ocean_ratio < 0.03) || (!contour_plan.has_value() && glide.should_glide);
    ts.vision_trust =
        vision_hysteresis.evaluate(now, frame_age_s, !contour_or_1d_lost && !s3_dec.ocean_lost);

    if (glide.abort_water_ahead && !contour_plan.has_value()) {
        glide_until = -1e9;
        if (pier_tuning.pure_yaw_steer_enabled && stick.is_multitouch() && side != OceanSide::None) {
            // R139：纯镜头模式下绝不松杆且绝不 185px 猛甩+横移退上干沙滩，仅保持正前微向陆顺转 26px 贴浪滑过。
            CruiseControlOptions aw_opts{};
            aw_opts.enforce_outer_ring = true;
            aw_opts.min_outer_ratio = VirtualJoystick::kMinOuterRingRatio;
            stick.set_motion_intent("coastal_cruise");
            (void)observed_cruise([&]() { return stick.drive_cruise(-VirtualJoystick::kPi * 0.5, 1.0, aw_opts); });
            const double gentle_away = (side == OceanSide::Left) ? 26.0 : -26.0;
            CameraSlewConfig aw_slew{};
            aw_slew.max_yaw_rate_px720_s = 580.0;
            aw_slew.max_yaw_accel_px720_s2 = 3200.0;
            const auto slew = stick.slew_camera(gentle_away, 0.0, /*keep_contact_held=*/true, aw_slew);
            if (slew.ok && std::abs(slew.applied_dx_720) > 0.5 && nav.active()) {
                nav_trk.pending_cam_dx += slew.applied_dx_720;
            }
            prev_frame = {};
            detail::sleep_until_deadline(ctx.clock, ts.iter_start_t + 0.10);
            return TickFlow::ContinueTick;
        }
        stick.release_camera(TouchReleaseReason::SharpTurn);
        stick.release_move(TouchReleaseReason::SharpTurn);
        const double away = (side == OceanSide::Left) ? 185.0 : -185.0;
        if (stick.drag_camera(away, 0.0, 3, 0.015, false)) {
            if (nav.active()) nav_trk.pending_cam_dx += away;
        }
        if (!ctx.should_stop()) {
            const double step_inland = (side == OceanSide::Left) ? 0.0 : VirtualJoystick::kPi;
            (void)stick.step_move(step_inland, 0.90, 0.38, true);
        }
        if (now - last_water_log_t >= 5.0) {
            last_water_log_t = now;
            detail::emit_info(ctx, "前方涉水风险，自动向内陆退回干滩并修正航向");
        }
        prev_frame = {};
        if (nav.active()) nav_trk.reset(ctx.clock->now_s());
        return TickFlow::ContinueTick;
    } else if (contour_or_1d_lost) {
        ++lost_coast_streak;
        prev_raw_ocean_dist_px.reset();
        // 区分「真实过窄桥瞬间岸线跳变」与「常规失海/无等高线」：
        // evaluate_bridge_glide 在 ocean_ratio<0.03 或缺 steer_err 时恒置 should_glide=true，
        // 若继续拿 !glide.should_glide 门控下方向海探视与切入归岸，会使两段恢复逻辑 100% 成为死代码。
        const bool on_true_inland_turf =
            (scene.inland_grass_ratio >= 0.22 || scene.inland_snow_ratio >= 0.28);
        const bool true_bridge_jump_glide =
            glide.inland_jump && !glide.coast_lost && (coast.ocean_ratio >= 0.03);
        const bool pier_or_inland_risk_peek_pre =
            (pier_signal_valid &&
             (pier_state.in_no_go_zone ||
              pier_state.ahead_px >= 12000 || feet_on_real_pier)) ||
            scene.inland_grass_ratio >= 0.20 || scene.inland_snow_ratio >= 0.20;
        const int soft_keep_max_streak = stick.is_multitouch() ? 5 : ((scene.tidal_ratio >= 0.30) ? 3 : 2);
        const bool will_soft_keep_lost_peek =
            stick.is_multitouch() && side != OceanSide::None &&
            !on_true_inland_turf && !true_bridge_jump_glide &&
            !pier_or_inland_risk_peek_pre &&
            (lost_coast_streak >= 1 && lost_coast_streak <= soft_keep_max_streak);
        // 远海地平线返岸（上游 #1789）：仅限 patrol_band 真正入海或近前走廊见海才停步，
        // 加 8s 冷却与最多连续 2 次上限，且不提前清零 lost_coast_streak，杜绝仅顶部远海导致的 ~1s 空转活锁。
        if (((!will_soft_keep_lost_peek && lost_coast_streak == 1) || lost_coast_streak == 2) &&
            horizon_return_streak < kHorizonReturnMaxStreak &&
            now >= horizon_return_cooldown_until &&
            coast.horizon_ocean_ratio >= 0.08 && !will_soft_keep_lost_peek) {
            ++horizon_return_streak;
            stick.release_move();
            const auto hr = walk_coastal_guarded(ctx, stick, nav, -VirtualJoystick::kPi * 0.5, 2.2,
                                                 side, coast_track_offset,
                                                 /*stop_on_ocean=*/false, /*stop_on_front_ocean=*/true,
                                                 /*stop_on_shore_lane=*/false, /*stop_if_ocean_lost=*/false,
                                                 0.075, 0.12, 3, nullptr, /*stop_on_pier=*/true, seg_ai,
                                                 /*require_deep_ocean_stop=*/false, 1.0, false, false, nullptr,
                                                 /*stop_on_patrol_ocean=*/true);
            if (hr == GuardWalkStatus::Stopped) return TickFlow::BreakLoop;
            horizon_return_cooldown_until = ctx.clock->now_s() + kHorizonReturnCooldownS;
            if (hr == GuardWalkStatus::Ocean) {
                // 保留 lost_coast_streak 非零，等待下一巡逻拍确认中带海岸真正恢复后再清零，防止活锁。
                glide_until = -1e9;
                prev_frame = {};
                const double align_dx = (side == OceanSide::Left) ? 260.0 : -260.0;
                if (stick.drag_camera(align_dx, 0.0, 4, 0.015, false)) {
                    nav::record_cam_drag_yaw(nav, align_dx);
                }
                detail::emit_info(ctx, "检测到前方远处海面，已直行贴回海岸线继续巡逻");
                nav_trk.reset(ctx.clock->now_s());
                return TickFlow::ContinueTick;
            }
        }
        // 仅在真正过窄桥且仍有海面时短时滑行 1.2s；单帧抖动或即将进入多指保活 lost_peek 时绝不提前松杆断疾跑，
        // 仅在真丢海且无法保活时才以 StaleFrame 安全释放触点，严禁盲走冲入内陆。
        if (true_bridge_jump_glide) {
            if (glide_until < now) glide_until = now + 1.2;
        } else if (will_soft_keep_lost_peek && stick.is_move_held()) {
            stick.set_motion_intent("coastal_cruise");
        } else if (vision_trust == VisionTrustState::JitterHold && lost_coast_streak <= 1 &&
                   coast.ocean_ratio >= 0.015 && stick.is_moving()) {
            stick.set_motion_intent("jitter_hold");
        } else {
            glide_until = -1e9;
            stick.release_camera(TouchReleaseReason::StaleFrame);
            stick.release_move(TouchReleaseReason::StaleFrame);
            sync_sprint_rearm_on_stick_drop();
        }
        if (coast_patrol_use_map_nav && nav.active() && !did_nav_recovery && lost_coast_streak >= 6 &&
            now >= nav_trk.recovery_cooldown_until) {
            if (try_nav_recovery_tick(ts, /*target_missing=*/true, /*out_of_zone_only=*/false, /*flush_yaw_first=*/true)) {
                return TickFlow::ContinueTick;
            }
            nav_trk.recovery_cooldown_until = now + 1.0;
        }
        if (now < post_pier_return_until && lost_coast_streak >= 3 && side != OceanSide::None &&
            !ctx.should_stop()) {
            if (petit::coastal::post_pier_return_has_water_sign(
                    scene.on_tidal_flat, scene.tidal_ratio, coast.feet_water_ratio,
                    coast.ahead_corridor_water_ratio)) {
                detail::emit_info(ctx, "刚绕过木码头附近已有水线/浅滩迹象，禁止纯横切冲海，轻偏视角重锁海岸……");
                const double peek_dx = (side == OceanSide::Left) ? -110.0 : 110.0;
                if (stick.is_multitouch() && stick.is_move_held()) {
                    const double sea_nudge = (side == OceanSide::Left) ? -0.10 : 0.10;
                    const double post_walk = -VirtualJoystick::kPi * 0.5 + sea_nudge;
                    CruiseControlOptions post_opts{};
                    post_opts.enforce_outer_ring = true;
                    post_opts.min_outer_ratio =
                        cfg.effective_continuous_sprint() ? kSprintMinOuterRatio
                                                          : VirtualJoystick::kMinOuterRingRatio;
                    post_opts.sprint_requested =
                        cfg.effective_continuous_sprint() && sprint_state.last_visual_sprinting;
                    stick.set_motion_intent("coastal_cruise");
                    if (observed_cruise([&]() { return stick.drive_cruise(post_walk, 1.0, post_opts); })) {
                        bool post_vis_spr = false;
                        bool post_spr_fired = false;
                        update_continuous_sprint(fv, /*allow_sprint=*/false,
                                                 /*pier_hazard=*/true, post_vis_spr, post_spr_fired);
                    }
                    CameraSlewConfig post_slew_cfg{};
                    post_slew_cfg.max_yaw_rate_px720_s = 760.0;
                    post_slew_cfg.max_yaw_accel_px720_s2 = 3800.0;
                    const CameraSlewResult slew =
                        stick.slew_camera(peek_dx, 0.0, /*keep_contact_held=*/true, post_slew_cfg);
                    if (slew.ok && std::abs(slew.applied_dx_720) > 0.5) {
                        if (nav.active()) nav_trk.pending_cam_dx += slew.applied_dx_720;
                    }
                } else {
                    stick.release_move();
                    nav_trk.flush_yaw();
                    if (stick.drag_camera(peek_dx, 0.0, 4, 0.014, false)) {
                        nav::record_cam_drag_yaw(nav, peek_dx);
                    }
                }
                smoothed_bearing_deg.reset();
                cruise_yaw_ctrl.reset();
                prev_frame = {};
                ctx.clock->sleep_s(0.03);
                return TickFlow::ContinueTick;
            }
            if (!on_true_inland_turf && scene.inland_grass_ratio < 0.04 &&
                scene.inland_snow_ratio < 0.06 &&
                (pier_state.detected || pier_early_warning || pier_state.ahead_px >= 3000 ||
                 pier_state.near_feet_px >= 600)) {
                detail::emit_info(ctx, "刚绕过木码头仍见码头边缘，保持沿岸直行拉开安全距再回贴海岸……");
                const double inland_nudge = (side == OceanSide::Left) ? 0.06 : -0.06;
                const double safe_walk_angle = -VirtualJoystick::kPi * 0.5 + inland_nudge;
                if (stick.is_multitouch()) {
                    CruiseControlOptions safe_opts{};
                    safe_opts.enforce_outer_ring = true;
                    safe_opts.min_outer_ratio = cfg.effective_continuous_sprint()
                                                    ? kSprintMinOuterRatio
                                                    : VirtualJoystick::kMinOuterRingRatio;
                    safe_opts.sprint_requested =
                        cfg.effective_continuous_sprint() && sprint_state.last_visual_sprinting;
                    stick.set_motion_intent("coastal_cruise");
                    stick.drive_cruise(safe_walk_angle, 1.0, safe_opts);
                }
                ctx.clock->sleep_s(0.12);
                return TickFlow::ContinueTick;
            }
            stick.release_move();
            nav_trk.flush_yaw();
            detail::emit_info(ctx, "刚绕过木码头暂处于干沙滩盲区，斜前向海贴回水线（保护距 75px）……");
            if (return_seaward_after_bypass(ctx, stick, nav, side, coast_track_offset, 2.2, seg_ai, 75.0,
                                            /*stop_on_pier=*/true)) {
                lost_coast_streak = 0;
                false_lost_gate.reset();
                glide_until = -1e9;
                smoothed_bearing_deg.reset();
                cruise_yaw_ctrl.reset();
                prev_frame = {};
                nav_trk.reset(ctx.clock->now_s());
                return TickFlow::ContinueTick;
            }
        }
        // 丢海恢复（仅在非真草地/雪地内陆时执行，真进入绿草/星草/雪地则快进至 completely_inland 立刻 180° 折返）：
        // - 多指第 1 拍（或浅滩/浪花边第 1..2 拍）严禁松左摇杆断疾跑，改为保活前推 + 柔和 slew_camera (±75px) 拉回海面，彻底消灭 pivot<->lost_peek 乒乓；
        // - 仅干沙滩第 2 拍或单指模式才松杆停冲并用较柔和步幅偏转视角；
        // - 第 3 拍主动向海侧/浅滩横切走近 (return_seaward_after_bypass，带码头防踩)，找回水线后沿原方向续巡。
        if (lost_coast_streak >= 1 && lost_coast_streak <= soft_keep_max_streak && side != OceanSide::None &&
            !on_true_inland_turf && !true_bridge_jump_glide && !ctx.should_stop()) {
            glide_until = -1e9;
            // 浅滩前方已见高占比纯深水 (>=35%) 或前方木码头明确遮挡海面时严禁继续向海侧偏头（避免直插木码头坡道V形夹角），
            // 改为向内陆侧偏转找回绕弯走廊（L/R 对称）；严禁用宽松 total_px，避免干沙/泥土误触发把角色拉向草地。
            const bool pier_blocking_ocean =
                (pier_state.ahead_px >= 18000 || pier_state.in_no_go_zone ||
                 pier_state.under_feet_px >= 5000 ||
                 (pier_state.side_front_px >= 12000 && scene.inland_grass_ratio < 0.08));
            const bool tidal_bay_ahead =
                (scene.on_tidal_flat && (deep_ahead_water_ratio >= 0.35)) ||
                pier_blocking_ocean;
            // R103 全天候浅滩抗闪烁：早晨/白天/黄昏/夜晚光照变化下，浅滩区域常出现 deep 瞬降为 0% 但 tidal 仍 >=35% 的语义抖动。
            // 此时角色仍在浅滩水域边，严禁大角度 (-32°/-38°) 猛拐把角色按进深海空气墙拐角卡死；
            // 改为轻柔探海 (12px/18px + 10° 轻贴海)，仅在真离海 (tidal<35% 或见草/雪) 时加大向海拉回。
            const bool tidal_shallow_flicker =
                (scene.tidal_ratio >= 0.35) &&
                (scene.inland_grass_ratio < 0.08) && (scene.inland_snow_ratio < 0.12);
            const bool tidal_single_frame_flicker = (lost_coast_streak == 1) && tidal_shallow_flicker;
            const bool tidal_second_frame_gentle = (lost_coast_streak == 2) && tidal_shallow_flicker;
            const bool soft_keep_move = will_soft_keep_lost_peek;
            const bool dry_zero_water =
                !pier_blocking_ocean && (coast.ocean_ratio < 0.02) && (scene.tidal_ratio < 0.15);
            const double dry_ramp_mag =
                pier_blocking_ocean
                    ? ((lost_coast_streak == 1) ? 24.0 : 32.0)
                    : (dry_zero_water
                           ? ((lost_coast_streak == 1) ? 48.0 : ((lost_coast_streak == 2) ? 64.0 : 72.0))
                           : ((lost_coast_streak == 1) ? 36.0 : ((lost_coast_streak == 2) ? 48.0 : 58.0)));
            const double peek_mag =
                pier_tuning.pure_yaw_steer_enabled
                    ? (soft_keep_move ? dry_ramp_mag : 64.0)
                    : (tidal_single_frame_flicker
                           ? 18.0
                           : (tidal_second_frame_gentle
                                  ? 28.0
                                  : (soft_keep_move
                                         ? ((!tidal_bay_ahead && coast.ocean_ratio < 0.08)
                                                ? ((scene.tidal_ratio >= 0.35) ? 65.0 : 75.0)
                                                : ((scene.tidal_ratio >= 0.35) ? 55.0 : 65.0))
                                         : 120.0)));
            const double peek_dx = tidal_bay_ahead
                                       ? ((side == OceanSide::Left) ? peek_mag : -peek_mag)
                                       : ((side == OceanSide::Left) ? -peek_mag : peek_mag);
            PETIT_DBG_LOG(
                ctx, "[PATROL_EVT] lost_peek streak=" + std::to_string(lost_coast_streak) +
                         " side=" + (side == OceanSide::Left ? "L" : "R") +
                         " keep=" + std::to_string(soft_keep_move ? 1 : 0) +
                         " oc=" + std::to_string(static_cast<int>(std::lround(coast.ocean_ratio * 100.0))) +
                         "% deep=" + std::to_string(static_cast<int>(std::lround(scene.raw_deep_ocean_ratio * 100.0))) +
                         "% tr=" + std::to_string(static_cast<int>(std::lround(scene.tidal_ratio * 100.0))) +
                         "% aw=" + std::to_string(static_cast<int>(std::lround(coast.ahead_corridor_water_ratio * 100.0))) +
                         "% grass=" + std::to_string(static_cast<int>(std::lround(scene.inland_grass_ratio * 100.0))) +
                         "% dx=" + std::to_string(static_cast<int>(std::lround(peek_dx))) + "px");
            if (soft_keep_move) {
                // R129：纯镜头模式下丢海探视同样锁死左摇杆正前 0°，仅靠右手平滑小步转镜找回海面。
                const double sea_nudge_rad =
                    pier_tuning.pure_yaw_steer_enabled
                        ? 0.0
                        : (tidal_single_frame_flicker
                               ? 0.18
                               : (tidal_second_frame_gentle
                                      ? 0.24
                                      : (tidal_shallow_flicker ? 0.30 : 0.62)));
                const double sea_nudge = tidal_bay_ahead
                                             ? 0.0
                                             : ((side == OceanSide::Left) ? -sea_nudge_rad : sea_nudge_rad);
                const double peek_walk_angle = -VirtualJoystick::kPi * 0.5 + sea_nudge;
                const double peek_walk_mag = 1.0;
                CruiseControlOptions peek_opts{};
                peek_opts.enforce_outer_ring = true;
                peek_opts.min_outer_ratio =
                    cfg.effective_continuous_sprint() ? kSprintMinOuterRatio : VirtualJoystick::kMinOuterRingRatio;
                peek_opts.sprint_requested =
                    cfg.effective_continuous_sprint() && sprint_state.last_visual_sprinting;
                stick.set_motion_intent("coastal_cruise");
                if (observed_cruise([&]() {
                        return stick.drive_cruise(peek_walk_angle, peek_walk_mag, peek_opts);
                    })) {
                    commanded_walk = true;
                    walk_angle = peek_walk_angle;
                    walk_mag = peek_walk_mag;
                    bool peek_vis_spr = false;
                    bool peek_spr_fired = false;
                    const bool allow_peek_spr =
                        !pier_tuning.pure_yaw_steer_enabled &&
                        !route_recast.active() && stall_ticks == 0 && coastal_fish_confirm_streak == 0 &&
                        coast.ahead_corridor_water_ratio < 0.45;
                    update_continuous_sprint(fv, allow_peek_spr, /*pier_early_warning_now=*/false,
                                             peek_vis_spr, peek_spr_fired);
                }
                CameraSlewConfig peek_slew_cfg{};
                peek_slew_cfg.max_yaw_rate_px720_s = pier_tuning.pure_yaw_steer_enabled ? 720.0 : 1050.0;
                peek_slew_cfg.max_yaw_accel_px720_s2 = pier_tuning.pure_yaw_steer_enabled ? 3200.0 : 4800.0;
                const auto slew = stick.slew_camera(peek_dx, 0.0, /*keep_contact_held=*/true, peek_slew_cfg);
                if (slew.ok && std::abs(slew.applied_dx_720) > 0.5) {
                    if (nav.active()) nav_trk.pending_cam_dx += slew.applied_dx_720;
                }
                detail::sleep_until_deadline(ctx.clock, ts.iter_start_t + 0.10);
            } else {
                stick.release_camera(TouchReleaseReason::StaleFrame);
                stick.release_move(TouchReleaseReason::StaleFrame);
                sync_sprint_rearm_on_stick_drop();
                smoothed_bearing_deg.reset();
                cruise_yaw_ctrl.reset();
                if (stick.drag_camera(peek_dx, 0.0, 4, 0.012, false)) {
                    if (nav.active()) nav_trk.pending_cam_dx += peek_dx;
                }
                ctx.clock->sleep_s(0.05);
            }
            return TickFlow::ContinueTick;
        }
        if (lost_coast_streak == (soft_keep_max_streak + 1) && side != OceanSide::None &&
            !on_true_inland_turf && !true_bridge_jump_glide && !ctx.should_stop()) {
            glide_until = -1e9;
            stick.release_camera(TouchReleaseReason::StaleFrame);
            stick.release_move(TouchReleaseReason::StaleFrame);
            sync_sprint_rearm_on_stick_drop();
            nav_trk.flush_yaw();
            // 浅滩前方已见高占比纯深水 (>=35%) 时，说明角色正顶向深水凹湾边缘而非远离海岸，
            // 严禁执行 return_seaward_after_bypass 往深水里切，改为向内陆侧偏转并斜步脱离深水凹湾（L/R 对称）。
            if (scene.on_tidal_flat && deep_ahead_water_ratio >= 0.35) {
                detail::emit_info(ctx, "浅滩前方已见高占比深水凹湾，改为向内陆侧偏转脱离深水边界……");
                const double away_dx = (side == OceanSide::Left) ? 185.0 : -185.0;
                if (stick.drag_camera(away_dx, 0.0, 4, 0.014, false)) {
                    nav::record_cam_drag_yaw(nav, away_dx);
                }
                const double step_inland_diag =
                    (side == OceanSide::Left) ? (-VirtualJoystick::kPi * 0.25) : (-VirtualJoystick::kPi * 0.75);
                (void)stick.step_move(step_inland_diag, 0.92, 0.45, /*release_after=*/true);
                nav::record_kinematic_step(nav, step_inland_diag, 0.92, 0.45);
                lost_coast_streak = 0;
                smoothed_bearing_deg.reset();
                cruise_yaw_ctrl.reset();
                prev_raw_bearing_deg.reset();
                prev_frame = {};
                nav_trk.reset(ctx.clock->now_s());
                return TickFlow::ContinueTick;
            }
            const bool pier_blocking_before_seaward =
                (pier_state.ahead_px >= 10000 || pier_state.in_no_go_zone ||
                 pier_state.under_feet_px >= 3000 ||
                 (pier_state.side_front_px >= 8000 && scene.inland_grass_ratio < 0.10));
            if (pier_blocking_before_seaward) {
                // 木码头本身遮挡海面导致的短暂丢海：严禁向海横切直撞引桥靠海侧护栏，
                // 改为轻向陆侧微离护栏并清零丢海计数，立即由绕码头状态机从陆侧平顺绕过（L/R 对称）。
                detail::emit_info(ctx, "前方木码头遮挡海面视野，禁止向海横切撞护栏，改向陆侧平顺交接绕桥……");
                const double inland_step_ang = (side == OceanSide::Left) ? 0.0 : VirtualJoystick::kPi;
                (void)stick.step_move(inland_step_ang, 0.85, 0.35, /*release_after=*/true);
                nav::record_kinematic_step(nav, inland_step_ang, 0.85, 0.35);
                lost_coast_streak = 0;
                smoothed_bearing_deg.reset();
                cruise_yaw_ctrl.reset();
                prev_raw_bearing_deg.reset();
                prev_frame = {};
                nav_trk.reset(ctx.clock->now_s());
                return TickFlow::ContinueTick;
            }
            // 若角色本就踩在宽浅滩上 (scene.on_tidal_flat) 且前方无深水阻挡，向深水侧横移贴近并微回正。
            detail::emit_info(ctx, scene.on_tidal_flat
                                       ? "宽浅滩外侧深水线暂出视野，向深水侧轻切重锁水线……"
                                       : "干沙滩暂时偏离水线，主动向海侧/浅滩切入重锁海岸……");
            if (return_seaward_after_bypass(ctx, stick, nav, side, coast_track_offset,
                                            scene.on_tidal_flat ? 1.4 : 2.1, seg_ai,
                                            /*target_max_ocean_dist_px=*/80.0, /*stop_on_pier=*/true)) {
                lost_coast_streak = 0;
                glide_until = -1e9;
                smoothed_bearing_deg.reset();
                cruise_yaw_ctrl.reset();
                prev_raw_bearing_deg.reset();
                prev_frame = {};
                const double align_dx = (side == OceanSide::Left) ? 135.0 : -135.0;
                if (stick.drag_camera(align_dx, 0.0, 4, 0.014, false)) {
                    nav::record_cam_drag_yaw(nav, align_dx);
                }
                nav_trk.reset(ctx.clock->now_s());
                return TickFlow::ContinueTick;
            }
        }
        if (const TickFlow lost_flow = handle_lost_coast_escape(ts); lost_flow != TickFlow::NextStep) {
            return lost_flow;
        }
    } else {
        lost_coast_streak = 0;
        if (coast.ocean_ratio >= kHorizonReturnRecoveredOceanRatio) {
            horizon_return_streak = 0;
        }
        map_nav_fail_streak = 0;
        glide_until = -1e9;
        prev_ahead_x = coast.ahead_edge_x_720;
        if (bypass_stage == 0 && !out_of_zone) {
            nav_trk.recovery_stalls = 0;
            nav_trk.recovery_cooldown_until = -1e9;
        }
        // 绿色海草浅沙滩主动脱困：按纯深海 raw_deep_ocean_ratio 判定，但当日间青绿可钓海面清晰可见 (ocean_ratio>=0.08 且非潮滩补洞) 时豁免，
        // 彻底杜绝青绿浅滩边走边每 12 拍停步平视 360° 乱转头。
        const bool cyan_ocean_clear = (scene.ocean.ocean_ratio >= 0.08 && !scene.used_tidal_fallback);
        if (!out_of_zone && !cyan_ocean_clear && scene.raw_deep_ocean_ratio < 0.015) {
            ++low_raw_ocean_ticks;
            if (low_raw_ocean_ticks >= 12 && (now - last_raised_scan_t) >= 18.0 &&
                (deadline - ctx.clock->now_s()) >= 5.0) {
                low_raw_ocean_ticks = 0;
                stick.release_move();
                nav_trk.flush_yaw();
                const OceanSide pre_shallow_side = (side != OceanSide::None) ? side : last_known_side;
                detail::emit_info(ctx, "浅沙滩区域深海占比持续偏低，切平视视角左右扫海寻找真海面并贴岸……");
                const bool locked = scan_360_in_place(ctx, stick, nav, deadline, /*raised=*/true, side, coast_track_offset, seg_ai);
                last_raised_scan_t = ctx.clock->now_s();
                last_lost_scan_t = last_raised_scan_t;
                if (ctx.should_stop()) return TickFlow::BreakLoop;
                if (locked) {
                    flip_back_to_side_180(pre_shallow_side, "浅滩平视扫海方向与原巡逻侧相反，经海面回正 180° 保持原方向：海面在");
                    coastal_tracker.reset(side);
                    shallow_patrol_sec = 0.0;
                    stall_ticks = 0;
                    place_history.clear();
                    place_warned = false;
                    stall_grace_until = ctx.clock->now_s() + 2.0;
                    prev_ahead_x.reset();
                    prev_frame = {};
                    detail::emit_info(ctx, std::string("平视扫海走出浅滩，重新锁定海岸：海面在") + coastal_side_cn(side));
                    if (nav.active()) nav_trk.reset(ctx.clock->now_s());
                    return TickFlow::ContinueTick;
                }
                if (run_map_nav_to_coast("浅滩平视未找到开阔深海，切换地图寻路返回海边……") != MapCoastNavOutcome::NotRun) {
                    return TickFlow::ContinueTick;
                }
                prev_frame = {};
            }
        } else {
            low_raw_ocean_ticks = 0;
        }
    }

    if (coast_patrol_use_map_nav && nav.active() && !did_nav_recovery && bypass_stage >= 1 &&
        now >= nav_trk.recovery_cooldown_until) {
        if (try_nav_recovery_tick(ts, lost_coast_streak >= 6, /*out_of_zone_only=*/false, /*flush_yaw_first=*/true)) {
            return TickFlow::ContinueTick;
        }
        nav_trk.recovery_cooldown_until = now + 1.0;
    }

    if (nav.active()) nav.publish_state("patrol_coast", std::nullopt, {}, false);

    return TickFlow::NextStep;
}

} // namespace petit::patrol_internal
