#include "coastal_session.hpp"

#include <algorithm>
#include <cmath>
#include <string>

#include "petit/common/vision/motion_observability.hpp"

namespace petit::patrol_internal {

TickFlow CoastalPatrolSession::run_stall_step(CoastalTickState& ts) {
    bool trigger_stall = false;
    const TickFlow detect_flow = detect_stall_and_self_heal(ts, trigger_stall);
    if (detect_flow != TickFlow::NextStep) {
        return detect_flow;
    }
    if (trigger_stall) {
        return recover_from_stall(ts);
    }
    return TickFlow::NextStep;
}

TickFlow CoastalPatrolSession::detect_stall_and_self_heal(CoastalTickState& ts, bool& out_trigger_stall) {
    const ImageView fv = ts.fv;
    const double now = ts.now;
    const auto& scene = ts.scene;
    const auto& steer_mask_view = ts.steer_mask_view;
    const CoastlineAnalysis& coast = ts.s3_dec.coast;
    const auto& b3d = ts.b3d;
    const bool commanded_walk = ts.commanded_walk;
    const double walk_angle = ts.walk_angle;
    const double walk_mag = ts.walk_mag;
    const bool frame_vis_sprinting_known = ts.frame_vis_sprinting_known;
    const bool frame_vis_sprinting = ts.frame_vis_sprinting;
    auto& tick_cam_yaw_dx = ts.tick_cam_yaw_dx;
    bool& trigger_stall = out_trigger_stall;
    auto reset_unconfirmed_walk = [&]() {
        unconfirmed_walk_s = 0.0;
        unconfirmed_post_reseat_s = 0.0;
        unconfirmed_reseated = false;
    };
    auto clear_post_reseat_progress = [&]() {
        place_reseated_since_progress = false;
        place_reseat_wall_t = -1e9;
        post_reseat_fwd_count = 0;
    };
    auto stamp_fresh_reseat_baseline = [&](bool set_unconfirmed_reseated) {
        last_motion_t = ctx.clock->now_s();
        walk_yaw_accum_dx = 0.0;
        tick_cam_yaw_dx = 0.0;
        prev_frame_refreshed_this_tick = true;
        last_confirmed_fwd_progress_t = last_motion_t;
        unconfirmed_walk_s = 0.0;
        unconfirmed_post_reseat_s = 0.0;
        unconfirmed_reseated = set_unconfirmed_reseated;
    };

    // 6. 双层防卡死检测 + 起步摇杆空圈自愈（已从 stall_grace_until 解耦）：
    //    - 起步/巡航全期视觉左摇杆空圈检测：一旦持指 >=0.25s 仍为空圈，立即补 calibrate_from_frame 并重按自愈；
    //      连续 2 次重按仍空圈时经 should_skip_stall_turn_after_reseat_fail 防止把触控/HUD 异常误转为原地掉头；
    //    - 主层：抗旋转/抗侧滑 4-DOF 陆地地标里程计 place_history；
    //    - 兜底层：0.40s 短时屏蔽摇杆陆地帧差。
    out_trigger_stall = false;
    const bool vis_sprinting_now =
        commanded_walk && ctx.mapper != nullptr &&
        (frame_vis_sprinting_known ? frame_vis_sprinting : detect_is_sprinting(fv, *ctx.mapper));
    bool joy_vis_idle = false;
    if (commanded_walk && stick.is_multitouch() && stick.is_move_held() && ctx.mapper != nullptr) {
        const double held_since = stick.move_full_outer_since_s();
        const double hold_age_s = (held_since >= 0.0) ? std::max(0.0, now - held_since) : 0.40;
        const bool fast_moving_now =
            last_land_ok && (last_land_shift >= 16.0 || last_land_mad >= 10.0);
        const bool raw_joy_idle =
            !vis_sprinting_now &&
            !fast_moving_now &&
            (hold_age_s >= 0.25) &&
            VirtualJoystick::is_hud_joystick_idle(fv, *ctx.mapper, stick.calibrated_center());
        joy_vis_idle = petit::coastal::should_reseat_idle_joystick(hold_age_s, raw_joy_idle, vis_sprinting_now);
        if (joy_vis_idle) {
            const int required_idle_ticks = (hold_age_s >= 0.45 && !fast_moving_now) ? 1 : 2;
            if (++idle_joy_streak >= required_idle_ticks && now >= idle_joy_cooldown_until) {
                idle_joy_streak = 0;
                if (idle_joy_reseat_streak < 2) {
                    detail::emit_warn(ctx, "检测到左摇杆视觉呈空圈未推起，立即抬镜指、重校准圆心并重按左摇杆自愈……");
                    stick.release_camera(TouchReleaseReason::Interact);
                    stick.release_move(TouchReleaseReason::Interact);
                    (void)dismiss_photo_mode_if_open(ctx, fv, &stick);
                    bool recal_ok = stick.calibrate_from_frame(fv);
                    if (ctx.frames && !ctx.should_stop()) {
                        if (auto rc = ctx.frames->capture(); rc.ok() && !rc.value.empty()) {
                            (void)dismiss_photo_mode_if_open(ctx, rc.value.view(), &stick);
                            recal_ok = stick.calibrate_from_frame(rc.value.view()) || recal_ok;
                        }
                    }
                    (void)recal_ok;
                    (void)stick.reseat(walk_angle, walk_mag > 0.0 ? walk_mag : 1.0, 0.08);
                    sync_sprint_rearm_on_stick_drop();
                    ++idle_joy_reseat_streak;
                    idle_joy_cooldown_until = ctx.clock->now_s() + 1.0;
                    prev_frame = ts.frame.clone();
                    last_motion_t = ctx.clock->now_s();
                    walk_yaw_accum_dx = 0.0;
                    tick_cam_yaw_dx = 0.0;
                    prev_frame_refreshed_this_tick = true;
                } else {
                    ++consecutive_idle_reseat_fails;
                    const bool recal_ok = stick.calibrate_from_frame(fv);
                    if (now < stall_grace_until &&
                        petit::coastal::should_skip_stall_turn_after_reseat_fail(idle_joy_reseat_streak, recal_ok)) {
                        detail::emit_warn(ctx, "起步观察期内连续 2 次左摇杆空圈重按仍未推起（第 " +
                                                   std::to_string(consecutive_idle_reseat_fails) +
                                                   " 轮，圆心已校准），跳过误触发原地掉头并延后复核……");
                        idle_joy_reseat_streak = 0;
                        idle_joy_cooldown_until = ctx.clock->now_s() + 2.0;
                    } else {
                        detail::emit_warn(ctx, "连续 2 次左摇杆空圈重按仍未恢复推进，强制触发绕障/掉头脱困……");
                        idle_joy_reseat_streak = 0;
                        unconfirmed_walk_s = 0.0;
                        unconfirmed_post_reseat_s = 0.0;
                        unconfirmed_reseated = false;
                        trigger_stall = true;
                    }
                }
            }
        } else {
            idle_joy_streak = 0;
            if (hold_age_s >= 0.35) {
                idle_joy_reseat_streak = 0;
                consecutive_idle_reseat_fails = 0;
            }
        }
    } else {
        idle_joy_streak = 0;
    }

    if (now < stall_grace_until) {
        if (place_history.size() > 1) {
            place_history.erase(place_history.begin(), place_history.end() - 1);
        }
        place_warned = false;
        last_place_sample_walk = walk_time_s;
        lowres_anchors.clear();
        lowres_stall_streak = 0;
        last_lowres_sample_t = -1e9;
        stall_ticks = 0;
        joy_zero_shift_ticks = 0;
        joy_reseated_since_move = false;
        place_reseated_since_progress = false;
        place_reseat_wall_t = -1e9;
        post_reseat_fwd_count = 0;
        unconfirmed_walk_s = 0.0;
        unconfirmed_post_reseat_s = 0.0;
        unconfirmed_reseated = false;
        last_step_had_fwd_scroll = false;
        last_orb_real_progress_t = -1e9;
        if (!prev_frame_refreshed_this_tick) {
            prev_frame = ts.frame.clone();
            last_motion_t = now;
            walk_yaw_accum_dx = tick_cam_yaw_dx;
        } else {
            walk_yaw_accum_dx += tick_cam_yaw_dx;
        }
    } else {

        const bool boulder_blocking_front =
            b3d.detected ||
            (b3d.area_px_720 >= 22000 && b3d.center_rock >= 0.20) ||
            (b3d.area_px_720 >= 28000 && b3d.left_walkable < 0.18 && b3d.right_walkable < 0.18 &&
             b3d.v_span >= 36.0) ||
            ((now - last_boulder_pressure_t) <= 6.5);

        const bool place_near_a4_alert =
            (last_confirmed_fwd_progress_t > 0.0 && (now - last_confirmed_fwd_progress_t) >= 4.5);
        const double place_sample_walk_gap = place_near_a4_alert ? 0.40 : 0.55;
        const double place_sample_wall_gap = place_near_a4_alert ? 0.55 : 0.85;
        if (!trigger_stall && commanded_walk &&
            (place_history.empty() || (walk_time_s - last_place_sample_walk) >= place_sample_walk_gap ||
             (now - place_history.back().wall_time) >= place_sample_wall_gap)) {
            ShoreFeatures curr_feat = extract_shore_features(fv, steer_mask_view);
            bool found_stagnant = false;
            bool found_real_progress = false;
            bool strong_recent_progress = false;
            double stag_dt = 0.0;
            double stag_wall_dt = 0.0;
            double stag_fwd_px = 0.0;
            ShoreMatchResult stag_m{};
            for (const auto& old_s : place_history) {
                const double dt_w = walk_time_s - old_s.walk_time;
                const double dt_wall = now - old_s.wall_time;
                if (dt_w < 1.5 && dt_wall < 2.2) continue;
                if (dt_w > 7.5 || dt_wall > 9.5) continue;
                const ShoreMatchResult sm = match_shore_progress(old_s.feat, curr_feat);
                if (!sm.matched) continue;
                const double fwd_px =
                    use_contour_2d ? curved_forward_progress_px(sm.dx_1280, sm.dy_1280, sm.angle_deg)
                                   : sm.dy_1280;
                // 抬升墙钟权重至 0.80 并同步记录真实墙钟 stag_wall_dt，杜绝 0.55 系数把 6s A.4 墙钟红线迟滞至 11.4s。
                const double eff_dt = std::max(0.6, std::max(dt_w, 0.80 * dt_wall));
                const double rate = fwd_px / eff_dt;
                const double foot_travel = std::hypot(sm.dx_1280, sm.dy_1280);
                const double foot_speed = foot_travel / eff_dt;
                if (detail::is_oblique_foot_travel_progress(
                        boulder_blocking_front, sm.inliers, sm.dx_1280, sm.dy_1280, eff_dt)) {
                    found_real_progress = true;
                    // 急弯斜向高速地面实移 (>=42px/s) 同等视为近期强推进，避免同拍短窗口弧线抵消误置 found_stagnant。
                    if (dt_wall <= 4.0 && foot_speed >= 42.0) {
                        strong_recent_progress = true;
                    }
                } else if (rate <= 24.0) {
                    const bool likely_scroll_wrap =
                        (last_confirmed_fwd_progress_t > 0.0) &&
                        (((now - last_confirmed_fwd_progress_t) <= 1.2 &&
                          (sm.dy_1280 < -60.0 ||
                           (dt_wall >= 3.5 && last_step_had_fwd_scroll && last_land_shift >= 48.0))) ||
                         ((now - last_confirmed_fwd_progress_t) <= 2.5 && sm.dy_1280 <= -20.0 &&
                          last_step_had_fwd_scroll && last_land_shift >= 24.0));
                    if (!found_stagnant && !likely_scroll_wrap) {
                        found_stagnant = true;
                        stag_dt = eff_dt;
                        stag_wall_dt = dt_wall;
                        stag_fwd_px = fwd_px;
                        stag_m = sm;
                    }
                } else if (rate >= 34.0) {
                    found_real_progress = true;
                    // 近期样本实测高速前向推进 (>=42px/s, inliers>=10) 时，拒绝更早旧帧的周期纹理误匹配假停滞。
                    if (dt_wall <= 4.0 && sm.inliers >= 10 && rate >= 42.0) {
                        strong_recent_progress = true;
                    }
                }
            }
            if (strong_recent_progress) {
                found_stagnant = false;
            }
            bool skip_place_push_this_tick = false;
            if (found_stagnant) {
                const double safe_stag_dt = std::max(0.6, stag_dt);
                const double safe_wall_dt = std::max(0.6, stag_wall_dt);
                const double fwd_rate = stag_fwd_px / safe_stag_dt;
                const double abs_dy_rate = std::abs(stag_m.dy_1280) / safe_stag_dt;
                const double fwd_wall_rate = stag_fwd_px / safe_wall_dt;
                const double abs_dy_wall_rate = std::abs(stag_m.dy_1280) / safe_wall_dt;
                // 速率兜底 + 岩壁加速兜底 + A.4 真实墙钟硬底线：
                // 直接同时受真实墙钟 stag_wall_dt >= 5.2s 约束（结合低前向净位移 <= 12 px/s），死守 <7.0s 脱困。
                const bool rate_pinned =
                    (stag_dt >= 3.5 && stag_m.inliers >= 8 && fwd_rate <= 14.0 && abs_dy_rate <= 14.0);
                const bool boulder_rate_pinned =
                    boulder_blocking_front && (stag_dt >= 2.8) && (stag_m.inliers >= 6) &&
                    (fwd_rate <= 14.0 || abs_dy_rate <= 12.0);
                const bool a4_hard_floor =
                    (stag_m.inliers >= 6) &&
                    ((stag_dt >= 5.2 && abs_dy_rate <= 12.0) ||
                     (stag_wall_dt >= 5.2 && abs_dy_wall_rate <= 12.0 && fwd_wall_rate <= 14.0));
                const bool hard_pinned =
                    (stag_m.inliers >= 10 && std::abs(stag_m.dy_1280) <= 14.0 && std::abs(stag_m.dx_1280) <= 20.0) ||
                    (stag_dt >= 2.2 && stag_m.inliers >= 8 &&
                     std::hypot(stag_m.dx_1280, stag_m.dy_1280) <= 44.0) ||
                    rate_pinned || boulder_rate_pinned || a4_hard_floor;
                PETIT_DBG_LOG(ctx, "[STALL] place_stag dt=" +
                                       std::to_string(static_cast<int>(std::lround(stag_dt * 10.0))) +
                                       "ds wall=" + std::to_string(static_cast<int>(std::lround(stag_wall_dt * 10.0))) +
                                       "ds dy=" + std::to_string(static_cast<int>(std::lround(stag_m.dy_1280))) +
                                       " dx=" + std::to_string(static_cast<int>(std::lround(stag_m.dx_1280))) +
                                       " inliers=" + std::to_string(stag_m.inliers) +
                                       " hard=" + std::to_string(hard_pinned ? 1 : 0) +
                                       " warned=" + std::to_string(place_warned ? 1 : 0) +
                                       " reseated=" + std::to_string(place_reseated_since_progress ? 1 : 0));
                if (place_warned || hard_pinned) {
                    // 对齐 L6861：持续疾跑开启且黄圈常亮（证明左摇杆未断触）或近 6.5s 存在巨石压力或触发 A.4 硬底线时，
                    // 严禁浪费重按并清空 place_history！
                    // 若无巨石压境且尚未达 A.4 硬底线，首拍先置 place_warned 复核 1 拍 (+0.55s) 防孤立单帧重复纹理误掉头
                    // （并保留首轮沙滩守护回切的复检窗口），确认停滞后立即 0 重按直切绕障/掉头脱困。
                    const bool sprint_proves_stick_alive =
                        vis_sprinting_now && cfg.effective_continuous_sprint();
                    const bool defer_sprint_confirm_or_bg =
                        sprint_proves_stick_alive && !boulder_blocking_front && !a4_hard_floor &&
                        (stag_wall_dt < 5.0) &&
                        (!place_warned ||
                         (!beach_guard_history.empty() &&
                          (now - beach_guard_history.back().wall_time) < 6.2 && stag_dt < 4.5));
                    const bool hud_missing_for_retract =
                        !cfg.patrol_only && hud_missing_since >= 0.0 && (now - hud_missing_since) >= 3.0;
                    if (defer_sprint_confirm_or_bg) {
                        place_warned = true;
                    } else if (!place_reseated_since_progress && !boulder_blocking_front &&
                               !sprint_proves_stick_alive && !a4_hard_floor &&
                               !hud_missing_for_retract && stick.is_multitouch()) {
                        // 首次检出开阔滩面原地零推进（且非黄圈疾跑态、前方无巨石阻挡）时优先抬镜头指+校准重按左摇杆自愈。
                        detail::emit_warn(ctx, "视觉地标检出原地零推进，先松开校准并重按左摇杆尝试恢复移动……");
                        stick.release_camera(TouchReleaseReason::Interact);
                        stick.release_move(TouchReleaseReason::Interact);
                        Image reseat_frame;
                        if (ctx.frames && !ctx.should_stop()) {
                            if (auto rc = ctx.frames->capture(); rc.ok() && !rc.value.empty()) {
                                (void)dismiss_photo_mode_if_open(ctx, rc.value.view(), &stick);
                                (void)stick.calibrate_from_frame(rc.value.view());
                                reseat_frame = std::move(rc.value);
                            }
                        }
                        (void)stick.reseat(walk_angle, walk_mag > 0.0 ? walk_mag : 1.0, 0.04);
                        sync_sprint_rearm_on_stick_drop();
                        joy_reseated_since_move = true;
                        place_reseated_since_progress = true;
                        place_reseat_wall_t = ctx.clock->now_s();
                        post_reseat_fwd_count = 0;
                        joy_zero_shift_ticks = 0;
                        place_history.clear();
                        if (!reseat_frame.empty()) {
                            curr_feat = extract_shore_features(reseat_frame.view(), steer_mask_view);
                        }
                        // 立即以重按后的基线帧入队，确保若二次断触可在 <=2.2~4.0s 内快速检出绝不逼近 10s 红线。
                        skip_place_push_this_tick = false;
                        place_warned = false;
                        prev_frame = reseat_frame.empty() ? Image{} : std::move(reseat_frame);
                        stamp_fresh_reseat_baseline(/*set_unconfirmed_reseated=*/true);
                    } else {
                        detail::emit_info(
                            ctx, "视觉地标持续未前进（" +
                                     std::to_string(static_cast<int>(std::lround(stag_dt * 10.0)) / 10) + "." +
                                     std::to_string(static_cast<int>(std::lround(stag_dt * 10.0)) % 10) +
                                     "s 内纵向位移 " +
                                     std::to_string(static_cast<int>(std::lround(stag_m.dy_1280))) + "px，横向 " +
                                     std::to_string(static_cast<int>(std::lround(stag_m.dx_1280))) + "px，匹配 " +
                                     std::to_string(stag_m.inliers) + " 点），触发绕障/掉头");
                        joy_reseated_since_move = false;
                        clear_post_reseat_progress();
                        reset_unconfirmed_walk();
                        trigger_stall = true;
                    }
                } else {
                    place_warned = true;
                }
            } else if (found_real_progress) {
                // 仅在真正检出有效前向位移 (>=34px/s) 时才清除 place_warned 与 post_reseat 硬熔断计时，
                // 严防转屏过渡拍 ORB 未匹配 (!sm.matched) 或拍岸白浪假 mot/shift 无限豁免真实卡滞！
                place_warned = false;
                clear_post_reseat_progress();
                progress_since_last_bg = true;
                last_confirmed_fwd_progress_t = now;
                last_orb_real_progress_t = now;
                lowres_anchors.clear();
                lowres_stall_streak = 0;
                reset_unconfirmed_walk();
            }
            // 修复死锁：此前 (!place_history.empty() || !joy_reseated_since_move) 在重按清空 place_history 后
            // 永远不再 push 新采样点，导致斜顶巨石伴随转屏时 4-DOF 里程计永久瘫痪！仅跳过刚 clear 的当前拍。
            if (!trigger_stall && !skip_place_push_this_tick) {
                place_history.push_back({walk_time_s, now, std::move(curr_feat)});
                std::erase_if(place_history, [&](const PlaceHistorySample& item) {
                    return (walk_time_s - item.walk_time) > 7.5 || (now - item.wall_time) > 9.5;
                });
                last_place_sample_walk = walk_time_s;
            }
        }

        bool cur_tick_unobservable = false;
        if (!trigger_stall && !prev_frame_refreshed_this_tick && !prev_frame.empty() && (now - last_motion_t) >= 0.40) {
            const double motion_dt = std::clamp(now - last_motion_t, 0.40, 2.0);
            const double mot = coastal_scene_motion(prev_frame.view(), fv, side);
            // 02-01 + 09-H: 传入 &land_ok 区分真实陆地 MAD 与无陆地默认返回值 10.0。
            bool land_ok = false;
            const double land_mad = inland_ground_motion_mad(prev_frame.view(), fv, steer_mask_view, &land_ok);
            const auto [sdx, sdy] = estimate_inland_shift_720(prev_frame.view(), fv, side);
            const double land_shift = std::hypot(sdx, sdy);
            last_scene_motion = mot;
            last_land_shift = land_shift;
            last_land_mad = land_ok ? land_mad : 0.0;
            last_land_ok = land_ok;
            // 统一三态运动可观测性门控（传入海面排除掩膜 steer_mask_view，自动免疫纯白/冷蓝雪岸与平滑纯色沙滩误判）。
            // 使用极严阈值 stale_max_abs_diff = 0.05f 仅区分「高对比度陆地逐比特完全未变」与「低纹理/周期不可观测」；
            // 纯白雪地因动态范围 < 6 恒落入 Unobservable，真实移动帧因微噪/暗角恒 > 0.05f。
            common::MotionObservabilityConfig patrol_mcfg{};
            patrol_mcfg.preset = common::MotionMaskPreset::ThirdPersonWorld;
            patrol_mcfg.enable_far_band = true;
            patrol_mcfg.stale_max_abs_diff = 0.05f;
            const common::MotionEvidence patrol_me =
                common::evaluate_motion_evidence(prev_frame.view(), fv, steer_mask_view, patrol_mcfg);
            const bool patrol_unobservable = (patrol_me.verdict == common::MotionVerdict::Unobservable);
            const bool patrol_moving = (patrol_me.verdict == common::MotionVerdict::ConfirmedMoving);
            const bool patrol_stationary = (patrol_me.verdict == common::MotionVerdict::ConfirmedStationary);
            cur_tick_unobservable = patrol_unobservable;

            // 09-K: 使用本拍捕获前积累的 walk_yaw_accum_dx 旋转解释 prev_frame -> fv，而非本拍后发的 tick_cam_yaw_dx。
            const double window_yaw_dx = walk_yaw_accum_dx;
            const double deg_per_px = nav.active() ? std::max(0.05, nav.calibration().deg_per_camera_px) : 0.112;
            const detail::PatrolGroundMotionEval gm = detail::evaluate_patrol_ground_motion(
                commanded_walk, land_ok, land_mad, land_shift, mot, sdx, sdy, window_yaw_dx, deg_per_px,
                /*land_observable=*/!patrol_unobservable);
            walk_yaw_accum_dx = 0.0;
            const bool had_cam_yaw = gm.had_cam_yaw;
            const double thr = coast.has_ahead_coast ? 2.2 : 3.2;
            const bool genuine_fwd_scroll = gm.genuine_fwd_scroll;
            last_step_had_fwd_scroll = genuine_fwd_scroll;
            const bool curved_moving = gm.curved_moving;
            // 确认存在真实纵向推进（而非纯水平偏航、浪花抖动或原地亮暗闪动），供疾跑盲点与无推进看门狗门控使用。
            // 严禁把 vis_sprinting_now 视作前向推进实证（端点 B 顶礁原地踏步时黄圈仍常亮）。
            const bool confirmed_fwd_this_step = gm.confirmed_fwd_this_step;

            // 闭环纯陆地摇杆断触自愈看门狗：
            // 结合三态运动证据与多帧周期条纹防混叠：
            // - patrol_unobservable（纯雪岸/平滑沙滩/无远景周期砖）绝不判陆地静止；
            // - patrol_moving（且非原地纯水平摆镜）直接否决假静止；
            // - patrol_stationary 在推杆且无前向光流时正向确认陆地静止。
            bool strobe_fwd_scroll = false;
            if ((gm.land_stationary || patrol_stationary) && !last_tick_frame.empty()) {
                const auto [sdx1, sdy1] = estimate_inland_shift_720(last_tick_frame.view(), fv, side);
                strobe_fwd_scroll = (std::abs(sdy1) >= 8.0);
            }
            const bool pure_horiz_yaw_stall = gm.pure_horiz_yaw_stall;
            const bool land_stationary =
                !patrol_unobservable &&
                !(patrol_moving && !pure_horiz_yaw_stall) &&
                !strobe_fwd_scroll &&
                (gm.land_stationary || (patrol_stationary && commanded_walk && !curved_moving));
            const bool eff_confirmed_fwd = confirmed_fwd_this_step || strobe_fwd_scroll;
            const bool mot_low_stall =
                (mot < thr) && !patrol_unobservable && !(patrol_moving && !pure_horiz_yaw_stall);

            const bool positive_stall_evidence =
                joy_vis_idle || land_stationary || mot_low_stall || place_warned || pure_horiz_yaw_stall;

            // 纯只读推进观测，独立于阶段 G 看门狗且绝不干预任何巡海状态或摇杆控制律。
            route_metrics.observe_movement(
                !commanded_walk ? MovementEvidence::Idle
                : confirmed_fwd_this_step ? MovementEvidence::Progress
                : (positive_stall_evidence && land_stationary && !had_cam_yaw && mot > 0.0)
                    ? MovementEvidence::NoProgress
                    : MovementEvidence::Unknown,
                fv);

            if (eff_confirmed_fwd) {
                last_confirmed_fwd_progress_t = now;
                unconfirmed_walk_s = 0.0;
                unconfirmed_post_reseat_s = 0.0;
                unconfirmed_reseated = false;
                lowres_anchors.clear();
                lowres_stall_streak = 0;
                // R20-B：低纹理平滑浅滩重按后，累计 >= 2 拍实测光流推进且无巨石/告警/空圈/静止时解除 4.0s ORB 盲熔断。
                if (place_reseated_since_progress && place_reseat_wall_t > 0.0 &&
                    now > place_reseat_wall_t) {
                    ++post_reseat_fwd_count;
                    if (detail::should_clear_post_reseat_on_tidal_flow(
                            scene.on_tidal_flat, scene.tidal_ratio, boulder_blocking_front,
                            place_warned, joy_vis_idle, land_stationary,
                            post_reseat_fwd_count, last_confirmed_fwd_progress_t,
                            place_reseat_wall_t)) {
                        place_reseated_since_progress = false;
                        place_reseat_wall_t = -1e9;
                        post_reseat_fwd_count = 0;
                        PETIT_DBG_LOG(ctx, "[STALL] tidal_flat post_reseat cleared by confirmed optical flow");
                    }
                }
            } else if (commanded_walk) {
                if (place_reseated_since_progress &&
                    (boulder_blocking_front || joy_vis_idle || land_stationary || place_warned)) {
                    post_reseat_fwd_count = 0;
                }
                if (positive_stall_evidence) {
                    if (unconfirmed_reseated) {
                        unconfirmed_post_reseat_s += motion_dt;
                    } else {
                        unconfirmed_walk_s += motion_dt;
                    }
                } else {
                    // 未观测到正向停滞证据（如低纹理沙滩/高速步进使 shift=(0,0)）：
                    // 重按前平滑衰减避免偶发噪声积攒误杀；重按后观察窗内保持不累加，仅在确认恢复推进时清零。
                    if (!unconfirmed_reseated) {
                        unconfirmed_walk_s = std::max(0.0, unconfirmed_walk_s - 0.5 * motion_dt);
                    }
                }
            }

            auto mark_reseat_done = [&](Image&& new_prev, bool stamp_fwd) {
                sync_sprint_rearm_on_stick_drop();
                joy_reseated_since_move = true;
                prev_frame = std::move(new_prev);
                last_motion_t = ctx.clock->now_s();
                walk_yaw_accum_dx = 0.0;
                tick_cam_yaw_dx = 0.0;
                prev_frame_refreshed_this_tick = true;
                if (stamp_fwd) last_confirmed_fwd_progress_t = last_motion_t;
                unconfirmed_walk_s = 0.0;
                unconfirmed_post_reseat_s = 0.0;
                unconfirmed_reseated = true;
            };
            auto abort_to_stall = [&](bool clear_place = false) {
                joy_reseated_since_move = false;
                unconfirmed_walk_s = 0.0;
                unconfirmed_post_reseat_s = 0.0;
                unconfirmed_reseated = false;
                if (clear_place) {
                    place_reseated_since_progress = false;
                    place_reseat_wall_t = -1e9;
                    post_reseat_fwd_count = 0;
                }
                trigger_stall = true;
            };
            if (land_stationary && !(place_reseated_since_progress && scene.on_tidal_flat)) {
                ++joy_zero_shift_ticks;
                if (joy_zero_shift_ticks >= 3) {
                    joy_zero_shift_ticks = 0;
                    if (!joy_reseated_since_move) {
                        detail::emit_warn(
                            ctx, "检测到连续推杆 1.2s 陆地零位移，疑似左摇杆断触丢失，立即松开校准并重按摇杆……");
                        stick.release_camera(TouchReleaseReason::Interact);
                        stick.release_move(TouchReleaseReason::Interact);
                        Image refreshed;
                        if (ctx.frames && !ctx.should_stop()) {
                            if (auto rc = ctx.frames->capture(); rc.ok() && !rc.value.empty()) {
                                (void)dismiss_photo_mode_if_open(ctx, rc.value.view(), &stick);
                                (void)stick.calibrate_from_frame(rc.value.view());
                                refreshed = std::move(rc.value);
                            }
                        }
                        (void)stick.reseat(walk_angle, walk_mag > 0.0 ? walk_mag : 1.0, 0.06);
                        joy_zero_shift_ticks = 1;
                        stall_ticks = 2;
                        mark_reseat_done(refreshed.empty() ? ts.frame.clone() : std::move(refreshed), /*stamp_fwd=*/true);
                    } else {
                        abort_to_stall();
                    }
                }
            } else if (confirmed_fwd_this_step) {
                joy_zero_shift_ticks = 0;
                joy_reseated_since_move = false;
            }

            // 无推进兜底看门狗（仅在存在正向停滞证据时生效，严禁因 vis_sprinting_now 吞掉真顶墙停滞）
            if (!trigger_stall && !prev_frame_refreshed_this_tick && commanded_walk && positive_stall_evidence) {
                if (!unconfirmed_reseated && unconfirmed_walk_s >= 3.2) {
                    if (vis_sprinting_now) {
                        detail::emit_warn(
                            ctx, "黄圈疾跑态累计 3.2s 检出正向停滞（摇杆未断触，疑似顶礁/岩壁），强制触发绕障/掉头脱困……");
                        abort_to_stall();
                    } else if (stick.is_multitouch()) {
                        detail::emit_warn(
                            ctx, "连续推杆 3.2s 未检出有效前向推进（疑似断触或摆镜原地卡滞），先抬镜并重按左摇杆自愈……");
                        stick.release_camera(TouchReleaseReason::Interact);
                        stick.release_move(TouchReleaseReason::Interact);
                        (void)stick.reseat(walk_angle, walk_mag > 0.0 ? walk_mag : 1.0, 0.06);
                        mark_reseat_done(ts.frame.clone(), /*stamp_fwd=*/false);
                    } else if (unconfirmed_walk_s >= 5.2) {
                        detail::emit_warn(ctx, "累计 5.2s 仍无有效前向推进，强制触发绕障/掉头脱困……");
                        abort_to_stall();
                    }
                } else if (unconfirmed_reseated && unconfirmed_post_reseat_s >= 2.0 &&
                           !(place_reseated_since_progress && scene.on_tidal_flat)) {
                    detail::emit_warn(
                        ctx, "重按后独立观察 2.0s（累计 5.2s）仍无有效前向推进，强制触发绕障/掉头脱困……");
                    abort_to_stall();
                }
            }

            if (!trigger_stall && !prev_frame_refreshed_this_tick && mot_low_stall && !curved_moving &&
                !strobe_fwd_scroll &&
                !(place_reseated_since_progress && scene.on_tidal_flat)) {
                if (++stall_ticks >= 4) {
                    if (commanded_walk && !joy_reseated_since_move && stick.is_multitouch()) {
                        detail::emit_warn(ctx, "检测到帧间运动停滞，先校准并重按左摇杆确认是否断触……");
                        stick.release_camera(TouchReleaseReason::Interact);
                        stick.release_move(TouchReleaseReason::Interact);
                        (void)stick.calibrate_from_frame(fv);
                        (void)stick.reseat(walk_angle, walk_mag > 0.0 ? walk_mag : 1.0, 0.06);
                        stall_ticks = 2;
                        mark_reseat_done(ts.frame.clone(), /*stamp_fwd=*/true);
                    } else {
                        abort_to_stall();
                    }
                }
            } else if (!prev_frame_refreshed_this_tick && !land_stationary && !patrol_unobservable) {
                stall_ticks = 0;
                if (mot > 4.0 && land_ok && land_mad >= 2.0 && confirmed_fwd_this_step) bypass_stage = 0;
            }
            if (!prev_frame_refreshed_this_tick && !prev_frame.empty()) {
                if (!patrol_unobservable || (now - last_motion_t) >= 3.5) {
                    prev_frame = ts.frame.clone();
                    last_motion_t = ctx.clock->now_s();
                    walk_yaw_accum_dx = tick_cam_yaw_dx;
                } else {
                    walk_yaw_accum_dx += tick_cam_yaw_dx;
                }
            } else {
                walk_yaw_accum_dx += tick_cam_yaw_dx;
            }
        } else if (!prev_frame_refreshed_this_tick && prev_frame.empty()) {
            prev_frame = ts.frame.clone();
            last_motion_t = ctx.clock->now_s();
            walk_yaw_accum_dx = tick_cam_yaw_dx;
        } else {
            walk_yaw_accum_dx += tick_cam_yaw_dx;
        }
        last_tick_frame = ts.frame.clone();

        // post_reseat 无进展硬墙钟熔断：地标停滞重按后 4.0s 内仍无 ORB 真实前向位移即强制脱困，死守总停滞 <8.0s。
        if (!trigger_stall && commanded_walk && place_reseated_since_progress && place_reseat_wall_t > 0.0) {
            const double post_reseat_wall_s = now - place_reseat_wall_t;
            if (post_reseat_wall_s >= 4.0 && last_orb_real_progress_t < place_reseat_wall_t) {
                detail::emit_warn(
                    ctx, "重按后墙钟 " +
                             std::to_string(static_cast<int>(std::lround(post_reseat_wall_s * 10.0)) / 10) + "." +
                             std::to_string(static_cast<int>(std::lround(post_reseat_wall_s * 10.0)) % 10) +
                             "s 仍无视觉地标真实前向推进（不受白浪伪运动豁免），强制触发绕障/掉头脱困……");
                joy_reseated_since_move = false;
                place_reseated_since_progress = false;
                place_reseat_wall_t = -1e9;
                post_reseat_fwd_count = 0;
                unconfirmed_walk_s = 0.0;
                unconfirmed_post_reseat_s = 0.0;
                unconfirmed_reseated = false;
                trigger_stall = true;
            }
        }

        // 低频宏观场景锚点防卡死兜底（抗平滑沙滩 ORB 稀疏 + 抗近岸翻涌白浪高 MAD）：
        // 连续 >=5.5s 无确认前向推进且 32x18 宏观灰度与 4.5~14s 前锚点 MAD < 8.0 连续 2 拍时，
        // 实证角色原地受阻或小幅摆镜滞留——海角场景顺向转角 80° 滑出保持巡海方向，否则走标准绕障脱困。
        if (!trigger_stall && commanded_walk && !fv.empty() &&
            (now - last_confirmed_fwd_progress_t) >= 1.0 &&
            (now - last_lowres_sample_t) >= 0.55) {
            last_lowres_sample_t = now;
            const auto cur_lr = sample_lowres_scene_32x18(fv);
            double min_lr_mad = 999.0;
            bool has_aged_anchor = false;
            for (const auto& anc : lowres_anchors) {
                const double age_s = now - anc.wall_t;
                if (age_s >= 4.5 && age_s <= 14.0) {
                    has_aged_anchor = true;
                    min_lr_mad = std::min(min_lr_mad, compute_lowres_scene_mad(anc.gray, cur_lr));
                }
            }
            const bool no_fwd_long =
                (now - last_confirmed_fwd_progress_t) >= 5.5 &&
                (now - last_orb_real_progress_t) >= 5.5;
            // 宏观构图结构强度门控：仅当 32x18 宏观图具备显著结构方差（如清晰海岸线/礁石/山崖，std >= 10.0）
            // 或已存在独立实证时才允许 5.5s 宏观兜底，彻底防止全屏纯白/冷蓝雪地平坦低方差误触发假掉头。
            double lr_mean = 0.0;
            for (std::uint8_t v : cur_lr) lr_mean += static_cast<double>(v);
            lr_mean /= static_cast<double>(cur_lr.size());
            double lr_var = 0.0;
            for (std::uint8_t v : cur_lr) {
                const double dv = static_cast<double>(v) - lr_mean;
                lr_var += dv * dv;
            }
            const double cur_lr_std = std::sqrt(lr_var / static_cast<double>(cur_lr.size()));
            const bool lowres_observable_ok =
                !cur_tick_unobservable || (cur_lr_std >= 10.0) ||
                boulder_blocking_front || joy_vis_idle || place_warned;
            if (no_fwd_long && has_aged_anchor && min_lr_mad < 8.0 && lowres_observable_ok) {
                if (++lowres_stall_streak >= 2) {
                    lowres_anchors.clear();
                    lowres_stall_streak = 0;
                    const bool pier_near =
                        ts.s3_dec.pier_in_no_go_zone || ts.s3_dec.pier.detected ||
                        ts.pier_early_warning || ts.s3_dec.pier.ahead_px >= 5000 ||
                        ts.s3_dec.pier.near_feet_px >= 900;
                    const bool at_sea_corner =
                        (side != OceanSide::None) && !pier_near &&
                        (scene.raw_deep_ocean_ratio >= 0.14 || coast.ocean_ratio >= 0.14 ||
                         coast.feet_water_ratio >= 0.10) &&
                        (scene.inland_grass_ratio < 0.35);
                    if (at_sea_corner && !one_way && can_try_corner_slide(now) && !ctx.should_stop()) {
                        const std::string tag =
                            "低频宏观锚点检出海角零推进（MAD=" +
                            std::to_string(static_cast<int>(std::lround(min_lr_mad * 10.0)) / 10) + "." +
                            std::to_string(static_cast<int>(std::lround(min_lr_mad * 10.0)) % 10) + "）";
                        if (execute_closed_loop_corner_slide(tag.c_str())) {
                            reset_stall_motion_counters(ctx.clock->now_s());
                            prev_frame = {};
                            return TickFlow::ContinueTick;
                        }
                    }
                    detail::emit_warn(
                        ctx, "低频宏观锚点连续 5.5s 未见位移（MAD=" +
                                 std::to_string(static_cast<int>(std::lround(min_lr_mad * 10.0)) / 10) + "." +
                                 std::to_string(static_cast<int>(std::lround(min_lr_mad * 10.0)) % 10) +
                                 "），触发绕障/掉头脱困……");
                    joy_reseated_since_move = false;
                    clear_post_reseat_progress();
                    reset_unconfirmed_walk();
                    trigger_stall = true;
                }
            } else {
                lowres_stall_streak = 0;
            }
            if (!trigger_stall &&
                (lowres_anchors.empty() || (now - lowres_anchors.back().wall_t) >= 1.2)) {
                lowres_anchors.push_back({now, cur_lr});
                std::erase_if(lowres_anchors, [&](const LowresSceneAnchor& a) {
                    return (now - a.wall_t) > 14.0;
                });
            }
        }
    }
    return TickFlow::NextStep;
}

} // namespace petit::patrol_internal
