#include "aim_session.hpp"
#include "../core/fishing_core.hpp"

#include <algorithm>
#include <cmath>
#include <string>
#include <utility>

namespace petit::aim_internal {

AimFlow AimSession::run_observe_and_sync_step(AimTickState& ts) {
    auto cap = capture_aim_frame();
    if (!cap.ok()) {
        capture_aborted = true;
        return AimFlow::BreakLoop;
    }
    ++aim_loop_frames;
    if (v037_verify_cooldown_frames > 0) --v037_verify_cooldown_frames;
    ++telem.loop_frames;
    ++dbg_aim_frames;
    ts.frame = std::move(cap.value);
    ts.fv = ts.frame.view();
    // 绑定本拍瞄准帧感知缓存（退出或移交 ts.frame 前自动解绑），供 reticle_cls / fish_det / OCR 共享帧上下文。
    aim_fp.reset_for_frame(ts.fv, ++aim_frame_seq);
    ts.fp_scope.emplace(aim_fp, /*detach_on_exit=*/true);
    const ImageView fv = ts.fv;
    ts.now = ctx.clock->now_s();
    const double now = ts.now;

    ts.bh = detect_bobber_now(fv, prev_bobber);
    const BobberHit& bh = ts.bh;
    last_seen_state = bh.state;
    if (bh.state == BobberState::Hit || bh.state == BobberState::Miss) {
        if (!reticle_ever_seen) {
            first_reticle_seen_t = now;
        }
        reticle_ever_seen = true;
    }
    // 实时接入 center_toast 胶囊视觉门控与 FoodVision 读数，单帧仅执行 1 次 inspect；
    // 背包打开早退时未完成体力检查，stamina_healthy 保持 false 维持 fail-safe。
    const bool has_toast_pill = fishing_core::has_center_toast_pill(fv, *ctx.mapper);
    bool stamina_healthy = false;
    bool food_inspected_this_frame = false;
    if (ctx.food != nullptr) {
        const FoodStatus fst = ctx.food->inspect(fv, *ctx.mapper);
        food_inspected_this_frame = true;
        if (observe_visual_stamina_frame(fv, fst, aim_frame_seq)) {
            res = abort_stamina(ts.frame, pending_stamina_trigger);
            return AimFlow::ReturnOutcome;
        }
        // 单帧纯视觉命中但尚未满 2 帧确认时，stamina_healthy 保持 false 以放行下方同帧 OCR 即时复核。
        stamina_healthy = !fst.food_bag_open && !fst.hunger_zero && !fst.low_stamina_toast;
    }
    // 抛竿圈已可见（Hit/Miss）或首 2 帧淡入且体力健康时，海面浪花/白线白圈易在 center_toast (y=110..360) 误报白胶囊；
    // 经统一门控仅在体力异常、红圈、见圈后骤失或连续 >=2 帧无圈时放行 pill 触发同步 OCR，消除起手 ~45ms 误 OCR。
    const bool toast_pill_for_aim = should_trigger_aim_toast_pill_ocr(
        has_toast_pill,
        /*reticle_visible=*/(bh.state == BobberState::Hit || bh.state == BobberState::Miss),
        /*reticle_is_red=*/(bh.state == BobberState::Red),
        stamina_healthy,
        reticle_ever_seen,
        none_streak);
    const bool allow_ocr = should_run_aim_stamina_ocr(
        prof.strategy,
        reticle_ever_seen,
        /*food_vision_ready=*/ctx.food != nullptr,
        /*toast_ready=*/(ctx.food != nullptr) && ctx.food->has_no_stamina_template(),
        toast_pill_for_aim,
        stamina_healthy,
        (bh.state == BobberState::None) ? none_streak : 0,
        (bh.state == BobberState::Red) ? red_streak : 0,
        now - last_stamina_ocr_t);
    if (allow_ocr) {
        last_stamina_ocr_t = now;
    }
    bool toast_rejected = false;
    if (check_aim_toasts(fv, allow_ocr, &toast_rejected, /*skip_food_inspect=*/food_inspected_this_frame)) {
        res = abort_stamina(ts.frame);
        return AimFlow::ReturnOutcome;
    }
    if (toast_rejected) {
        detail::emit_info(ctx, "检测到游戏提示当前位置无法钓鱼/离水面近一点，立即取消本竿");
        res = abort_cast_rejected(ts.frame, /*already_invalid=*/false);
        return AimFlow::ReturnOutcome;
    }
    // #712 + P0-3 + Run 24/28：t>=0.28s 右下摇杆红球挽救、近鱼拖红单次内收与砖角早退。
    if (bh.state != BobberState::Hit && (now - down_ts) >= kCastInvalidEarlyCheckS) {
        const auto knob_red = BobberDetector::detect_cast_knob_red_invalid(fv, *ctx.mapper, cast_pt);
        if (knob_red.is_red_invalid) {
            return handle_knob_red_invalid(ts, knob_red);
        }
    }
    if (bh.state == BobberState::Red) {
        if (red_started_s < 0.0) red_started_s = now;
        ++red_streak;
        if (red_streak >= 4 && (now - red_started_s) >= 0.45) {
            if (check_aim_toasts(fv, /*allow_ocr=*/true, nullptr, /*skip_food_inspect=*/food_inspected_this_frame)) {
                res = abort_stamina(ts.frame);
                return AimFlow::ReturnOutcome;
            }
            const auto knob_chk = BobberDetector::detect_cast_knob_red_invalid(fv, *ctx.mapper, cast_pt);
            detail::emit_info(ctx, "抛竿圈持续处于红圈不可抛区（疑似浅滩/岸上），提前取消本竿避免空耗");
            res = abort_cast_rejected(ts.frame, /*already_invalid=*/true, /*early_knob_abort=*/false,
                                      knob_chk.red_pixels_720);
            return AimFlow::ReturnOutcome;
        }
    } else {
        red_streak = 0;
        red_started_s = -1.0;
    }

    if (guard_competitor && !canal_mask_small.empty()) {
        const std::optional<Point> self_pt =
            (bh.state != BobberState::None) ? std::optional<Point>(bh.center) : std::nullopt;
        if (detail::two_frame_competitor_check(ctx, fv, canal_mask_small, 0.09, self_pt)) {
            res.competitor_aborted = true;
            res.status = AimCastStatus::CompetitorAborted;
            cancel_cast(/*already_invalid=*/false);
            return AimFlow::ReturnOutcome;
        }
    }

    if (bh.state == BobberState::None) {
        return handle_zero_detect_none(ts);
    }
    none_streak = 0;
    if (bh.state != BobberState::None && bh.state != BobberState::Red) {
        if (!reticle_ever_seen) {
            first_reticle_seen_t = now;
            if (telem.first_reticle_ms < 0.0) {
                telem.first_reticle_ms = std::max(0.0, (now - telem.aim_started_s) * 1000.0);
            }
        }
        reticle_ever_seen = true;
    }
    if (fast_jump_done && telem.jump1_err_720 < 0.0 &&
        bh.state != BobberState::None && bh.center.x > 0 && bh.center.y > 0 &&
        (bh.state == BobberState::Hit || (now - fast_jump_ts) >= 0.15)) {
        telem.jump1_err_720 = std::hypot(
            static_cast<double>(bh.center.x - res.final_fish.x),
            static_cast<double>(bh.center.y - res.final_fish.y)) / std::max(0.25, s);
    }
    if (!v037_origin_bobber.has_value() && bh.state != BobberState::Red &&
        bh.center.x > 0 && bh.center.y > 0 &&
        std::hypot(stick_x, stick_y) < 1.0) {
        v037_origin_bobber = bh.center;
        if (!res.initial_bobber.has_value()) {
            res.initial_bobber = bh.center;
        }
    }

    // FlickCast（PR #429/#536/#603）首段甩指后稳态观测。
    if (direct_settling) {
        if (bh.state == BobberState::Hit || bh.state == BobberState::Red) {
            if (bh.state == BobberState::Hit) {
                reticle_aim_calib().record_flick_result(/*overshot=*/false);
            } else {
                reticle_aim_calib().reject_trial("red_ring");
            }
            reset_direct_settling(/*clear_anchor=*/true);
        } else {
            const bool has_prev_sample = direct_settle_prev_pt.has_value();
            const double drift_720 = has_prev_sample
                ? (std::hypot(static_cast<double>(bh.center.x - direct_settle_prev_pt->x),
                              static_cast<double>(bh.center.y - direct_settle_prev_pt->y)) / s)
                : 0.0;
            const double gap_720 = std::hypot(
                static_cast<double>(bh.center.x - res.final_fish.x),
                static_cast<double>(bh.center.y - res.final_fish.y)) / s;
            if (direct_settle_prev_gap_720.has_value()) {
                reticle_aim_calib().record_trial_rebound(*direct_settle_prev_gap_720, gap_720);
            }
            const bool moving = has_prev_sample && (drift_720 > kCastDirectDriftPx720);
            if ((!has_prev_sample || moving) && direct_settle_samples < 2) {
                direct_settle_prev_pt = bh.center;
                direct_settle_prev_gap_720 = gap_720;
                ++direct_settle_samples;
                ctx.clock->sleep_s((gap_720 <= 50.0 || moving) ? kCastDirectSlowGapS : kCastDirectSampleGapS);
                return AimFlow::ContinueTick;
            }
            reset_direct_settling(/*clear_anchor=*/false);
            if (direct_start_bobber.has_value() && direct_target_pt.has_value()) {
                const double sx0 = static_cast<double>(direct_start_bobber->x);
                const double sy0 = static_cast<double>(direct_start_bobber->y);
                const double tx0 = static_cast<double>(direct_target_pt->x);
                const double ty0 = static_cast<double>(direct_target_pt->y);
                const double cx0 = static_cast<double>(bh.center.x);
                const double cy0 = static_cast<double>(bh.center.y);
                const bool crossed_x =
                    ((sx0 - tx0) * (cx0 - tx0) < 0.0) && (std::abs(cx0 - tx0) > kCastDirectDriftPx720 * s);
                const bool crossed_y =
                    ((sy0 - ty0) * (cy0 - ty0) < 0.0) && (std::abs(cy0 - ty0) > kCastDirectDriftPx720 * s);
                reticle_aim_calib().record_flick_result(crossed_x || crossed_y);
            }
            direct_start_bobber.reset();
            direct_target_pt.reset();
            if (moving) {
                reticle_aim_calib().reject_trial("unsettled_drift");
                prev_bobber.reset();
                prev_bobber_scale = 1.0;
                last_sent_dx = 0.0;
                last_sent_dy = 0.0;
                clear_in_flight();
                last_step_was_direct = false;
                last_step_boundary_clipped = false;
            }
        }
    }

    // 自校准单指摇杆增益 + 在途 FIFO 核销 + 顶边/停滞限位检测。
    const double inflight_expire_s =
        (prof.strategy == CastStrategy::V040Adaptive)
            ? 0.46
            : (prof.fast_damped_first_jump ? 0.38 : kInFlightMoveExpireS);
    while (!in_flight_moves.empty() && (now - in_flight_moves.front().ts) > inflight_expire_s) {
        in_flight_moves.pop_front();
    }
    last_bobber_step_720 = 0.0;
    if (prev_bobber.has_value()) {
        const double drx = (bh.center.x - prev_bobber->x) / s;
        const double dry = (bh.center.y - prev_bobber->y) / s;
        last_bobber_step_720 = std::hypot(drx, dry);
        const bool had_in_flight = !in_flight_moves.empty();
        auto consume_in_flight_axis = [&](int axis, double dr, double live_k, bool& out_partial) -> double {
            out_partial = false;
            if (std::abs(dr) < 4.0) return 0.0;
            const double safe_k = std::max(0.5, live_k);
            double rem = dr;
            double paired_d = 0.0;
            for (auto& m : in_flight_moves) {
                double& md = (axis == 0) ? m.dx : m.dy;
                if (std::abs(md) < 0.5 || md * rem <= 0.0) continue;
                const double expected_dr = md * safe_k;
                if (std::abs(rem) >= 0.40 * std::abs(expected_dr)) {
                    paired_d += md;
                    const double consumed_dr =
                        std::copysign(std::min(std::abs(rem), std::abs(expected_dr)), rem);
                    md = 0.0;
                    rem -= consumed_dr;
                    if (std::abs(rem) < 4.0) break;
                } else {
                    const double consumed_d = rem / safe_k;
                    paired_d += consumed_d;
                    md -= consumed_d;
                    rem = 0.0;
                    out_partial = true;
                    break;
                }
            }
            while (!in_flight_moves.empty() &&
                   std::abs(in_flight_moves.front().dx) < 0.5 &&
                   std::abs(in_flight_moves.front().dy) < 0.5) {
                in_flight_moves.pop_front();
            }
            return paired_d;
        };
        bool partial_x = false;
        bool partial_y = false;
        const double paired_dx = consume_in_flight_axis(0, drx, active_kx(), partial_x);
        const double paired_dy = consume_in_flight_axis(1, dry, active_ky(), partial_y);
        const double cal_dx = had_in_flight ? paired_dx : last_sent_dx;
        const double cal_dy = had_in_flight ? paired_dy : last_sent_dy;

        // 优先使用端到端稳态累计斜率 (bobber - v037_origin_bobber) / (stick_x, stick_y) 更新竿内增益：
        // 相比逐帧差分彻底免疫 Unity 1~2 帧弹簧在途滞后，仅在线性摇杆区（<=152px@720p）且首跳沉降（>=0.22s 且单帧漂移 <=4px）后生效；
        // 单轴分量需 >=28px（响应 >=18px）防止斜向大推附带微小侧轴抖动把 ky 拉出异常低值。
        constexpr double kPhysicalAimStickLinearCap720 = 152.0;
        const double linear_stick_cap = std::min(max_stick_radius_720 * 0.94, kPhysicalAimStickLinearCap720);
        const bool stick_in_linear_zone = std::hypot(stick_x, stick_y) <= linear_stick_cap;
        const bool jump_spring_settled = !fast_jump_done || ((now - fast_jump_ts) >= 0.14);
        if (prof.fast_damped_first_jump && !use_online_calib &&
            bh.state != BobberState::Red && !last_step_boundary_clipped &&
            jump_spring_settled && stick_in_linear_zone) {
            const double k_lo_x = std::max(0.95, default_gain * 0.56);
            const double k_lo_y = std::clamp(default_gain * 0.34, 0.55, 0.72);
            const double k_hi = default_gain * 1.12;
            bool updated_from_cumulative = false;
            if (v037_origin_bobber.has_value() && fast_jump_done &&
                (now - fast_jump_ts) >= 0.22 && std::hypot(drx, dry) <= 4.0) {
                const double tot_drx = static_cast<double>(bh.center.x - v037_origin_bobber->x) / s;
                const double tot_dry = static_cast<double>(bh.center.y - v037_origin_bobber->y) / s;
                const bool cum_x = (std::abs(stick_x) >= 28.0 && std::abs(tot_drx) >= 18.0 && (tot_drx * stick_x > 0.0));
                const bool cum_y = (std::abs(stick_y) >= 28.0 && std::abs(tot_dry) >= 18.0 && (tot_dry * stick_y > 0.0));
                if (cum_x) {
                    const double est_kx = std::clamp(tot_drx / stick_x, k_lo_x, k_hi);
                    cast_kx = cast_kx_axis_obs ? (0.55 * cast_kx + 0.45 * est_kx) : (0.35 * cast_kx + 0.65 * est_kx);
                    cast_kx_axis_obs = true;
                    cast_gain_calibrated = true;
                    updated_from_cumulative = true;
                }
                if (cum_y) {
                    const double est_ky = std::clamp(tot_dry / stick_y, k_lo_y, k_hi);
                    cast_ky = cast_ky_axis_obs ? (0.55 * cast_ky + 0.45 * est_ky) : (0.35 * cast_ky + 0.65 * est_ky);
                    cast_ky_axis_obs = true;
                    cast_gain_calibrated = true;
                    updated_from_cumulative = true;
                }
            }
            if (!updated_from_cumulative && (!partial_x || !partial_y)) {
                const double cal_mag = std::hypot(cal_dx, cal_dy);
                const double dr_mag = std::hypot(drx, dry);
                const double dot = cal_dx * drx + cal_dy * dry;
                const double min_mag = cast_gain_calibrated ? 10.0 : 8.0;
                const double min_axis_cal = std::max(min_mag, 18.0);
                const double min_cos = cast_gain_calibrated ? 0.78 : 0.68;
                if (cal_mag >= min_mag && dr_mag >= min_mag && dot > min_cos * cal_mag * dr_mag) {
                    const double est_iso = std::clamp(dr_mag / cal_mag, k_lo_y, k_hi);
                    const bool clean_x = (!partial_x && std::abs(cal_dx) >= min_axis_cal && std::abs(drx) >= 10.0 && (cal_dx * drx > 0.0));
                    const bool clean_y = (!partial_y && std::abs(cal_dy) >= min_axis_cal && std::abs(dry) >= 10.0 && (cal_dy * dry > 0.0));
                    if (clean_x || clean_y) {
                        const double est_kx = clean_x ? std::clamp(drx / cal_dx, k_lo_x, k_hi) : est_iso;
                        const double est_ky = clean_y ? std::clamp(dry / cal_dy, k_lo_y, k_hi) : est_iso;
                        if (!cast_gain_calibrated) {
                            cast_kx = est_kx;
                            cast_ky = est_ky;
                            cast_kx_axis_obs = clean_x;
                            cast_ky_axis_obs = clean_y;
                            cast_gain_calibrated = true;
                        } else {
                            auto refine_axis = [&](double& k_val, bool& obs_flag, bool clean, bool partial, double est_k) {
                                if (clean) {
                                    k_val = obs_flag ? (0.65 * k_val + 0.35 * est_k) : (0.50 * k_val + 0.50 * est_k);
                                    obs_flag = true;
                                } else if (!obs_flag && !partial) {
                                    k_val = 0.65 * k_val + 0.35 * est_iso;
                                }
                            };
                            refine_axis(cast_kx, cast_kx_axis_obs, clean_x, partial_x, est_kx);
                            refine_axis(cast_ky, cast_ky_axis_obs, clean_y, partial_y, est_ky);
                        }
                    }
                }
            }
        }
        const bool allow_gain_cal =
            use_online_calib && (bh.state != BobberState::Red) &&
            (std::hypot(stick_x, stick_y) < max_stick_radius_720 * 0.92);
        const bool scale_stable =
            (bh.scale <= 0.0 || prev_bobber_scale <= 0.0 ||
             std::abs(bh.scale / prev_bobber_scale - 1.0) <= 0.18);
        if (allow_gain_cal && scale_stable) {
            bool accept_obs = true;
            if (last_step_was_direct) {
                const double exp_x = cal_dx * reticle_aim_calib().live_kx();
                const double exp_y = cal_dy * reticle_aim_calib().live_ky();
                const double tol_x = std::max(kCastDirectDriftPx720, std::abs(exp_x) * kCastDirectMaxTravelError);
                const double tol_y = std::max(kCastDirectDriftPx720, std::abs(exp_y) * kCastDirectMaxTravelError);
                accept_obs = !last_step_boundary_clipped &&
                             (std::abs(drx - exp_x) <= tol_x) && (std::abs(dry - exp_y) <= tol_y);
            }
            if (accept_obs) {
                reticle_aim_calib().observe_live_axis(0, cal_dx, drx);
                reticle_aim_calib().observe_live_axis(1, cal_dy, dry);
            }
        }
        const double sent = std::hypot(last_sent_dx, last_sent_dy);
        const double moved = std::hypot(drx, dry);
        double pending_stick_sum = 0.0;
        for (const auto& m : in_flight_moves) {
            pending_stick_sum += std::hypot(m.dx, m.dy);
        }
        const bool pending_meaningful_move =
            !in_flight_moves.empty() && (pending_stick_sum >= prof.motion_clamp_min_sent_720);
        const bool pinned_on_edge =
            ((std::hypot(stick_x, stick_y) >= max_stick_radius_720 * 0.90) ||
             is_stick_pinned_at_drag_edge()) &&
            (moved < 10.0);
        const auto [c_fx, c_fy] = prof.predictive_lead
            ? tracker.predict_position(now, s)
            : std::make_pair(static_cast<double>(res.final_fish.x), static_cast<double>(res.final_fish.y));
        const double approx_d_720 =
            std::hypot(static_cast<double>(bh.center.x) - c_fx, static_cast<double>(bh.center.y) - c_fy) / s;
        const double d_bob_to_origin_clamp_720 = origin_guard.dist_720(bh.center, s);
        const bool clamp_origin_fresh =
            origin_guard.has_anchor() &&
            (ever_saw_real_fish ? ((now - last_real_fish_obs_t) <= kAimR24SolidOriginFreshS)
                                : ((now - started) <= kAimR24SolidOriginFreshS));
        const bool allow_clamp_check = should_allow_clamp_check(AimClampCheckInput{
            /*is_hit_state=*/bh.state == BobberState::Hit,
            /*is_verified_solid=*/is_verified_solid_reticle_at(
                bh, std::min(approx_d_720, d_bob_to_origin_clamp_720)),
            /*ai_used=*/bh.ai_used,
            /*ai_confidence=*/bh.ai_confidence,
            /*approx_d_720=*/approx_d_720,
            /*d_bob_to_origin_720=*/d_bob_to_origin_clamp_720,
            /*origin_fresh=*/clamp_origin_fresh,
        });
        // Run 110/118 回归：距鱼 <=45px 的近鱼微扫/遮挡期严禁被中环停滞误判为 Clamped 撤竿（严格对齐 pinned_edge >45px 与 dist_stall >46px，
        // 避免如 Run 118 r=68 在 d_body=34px 实线边缘被 mot=4 误撤白烧 4.76s）。
        const bool motion_stalled_mid =
            approx_d_720 > 45.0 &&
            (sent >= prof.motion_clamp_min_sent_720 || pending_meaningful_move) && (moved < 6.0);
        const bool first_jump_glide_guard = should_guard_first_jump_glide(FirstJumpGlideGuardInput{
            /*fast_jump_done=*/fast_jump_done,
            /*first_jump_was_clipped=*/fast_jump_was_clipped,
            /*elapsed_since_first_jump_s=*/(fast_jump_ts > 0.0) ? (now - fast_jump_ts) : 1e9,
            /*glide_guard_s=*/hot.first_jump_glide_guard_s,
            /*last_bobber_step_720=*/last_bobber_step_720,
        });
        const bool pinned_edge_stalled = (!first_jump_glide_guard && pinned_on_edge && approx_d_720 > 45.0);
        if (allow_clamp_check && !first_jump_glide_guard && (motion_stalled_mid || pinned_edge_stalled)) {
            // Run 46-A：真顶边在 14Hz 下维持 2 帧快退(~143ms)，中环未顶边反向追鱼需连续 4 帧(~285ms)；
            // 当作用域启用更高瞄准拍频时两者均按墙钟等比折算帧数，避免 24Hz 下 2 帧仅 84ms 提前误杀首跳滑行。
            const int mid_stall_frames =
                (hot.aim_min_loop_period_ms >= 20.0)
                    ? std::max(4, static_cast<int>(std::ceil(260.0 / std::clamp(hot.aim_min_loop_period_ms, 20.0, 71.4))))
                    : 4;
            const int pinned_edge_frames =
                resolve_aim_edge_clamp_streak_frames(hot.aim_min_loop_period_ms);
            const int required_motion_streak = pinned_edge_stalled ? pinned_edge_frames : mid_stall_frames;
            if (++motion_clamp_streak >= required_motion_streak) {
                res.clamped = true;
                return AimFlow::BreakLoop;
            }
        } else if (!prof.enable_dist_stall_clamp || moved >= 7.0) {
            motion_clamp_streak = 0;
        }
        if (prof.enable_dist_stall_clamp) {
            if (allow_clamp_check && approx_d_720 > 46.0) {
                if (approx_d_720 + 4.5 < best_stall_dist_720) {
                    best_stall_dist_720 = approx_d_720;
                    dist_stall_streak = 0;
                } else if (sent >= 4.0 || std::hypot(stick_x, stick_y) >= 34.0) {
                    if (++dist_stall_streak >= 3) {
                        res.clamped = true;
                        return AimFlow::BreakLoop;
                    }
                }
            } else {
                dist_stall_streak = 0;
                best_stall_dist_720 = std::min(best_stall_dist_720, approx_d_720);
            }
        }
    }
    last_step_was_direct = false;
    last_step_boundary_clipped = false;
    prev_bobber = bh.center;
    prev_bobber_scale = bh.scale;
    res.final_bobber = bh.center;

    // 实时鱼影位置同步前置到 Hit 判定之前。
    // 两次 ONNX 重锚定之间优先走 <0.3ms 局部 ZNCC 30Hz 跟踪；失锁/超 4 步/超 0.35s 或终审阶段立即回退 ONNX ROI。
    const double fish_sync_interval_s = prof.fast_damped_first_jump ? 0.06 : 0.12;
    // 若外部（如 verify_step / apply_relocated_fish）刷新了 ONNX 观测时间，立刻作废旧模板防止跟错邻鱼。
    if (zncc_tracker.valid() && (last_real_fish_obs_t > zncc_tracker.last_onnx_confirm_s() + 1e-6)) {
        zncc_tracker.invalidate();
    }
    const bool in_non_verify_phase =
        !guard_lower_left &&
        !first_live_snap &&
        (bh.state != BobberState::Hit) &&
        (bh.state != BobberState::Red) &&
        (hit_refine_started_s < 0.0) &&
        (hit_refine_ticks == 0) &&
        ever_saw_real_fish &&
        last_sync_saw_fish &&
        (fish_miss_ticks == 0);
    const bool zncc_window_open = in_non_verify_phase && zncc_tracker.can_pure_track(now);
    const bool zncc_reanchor_due =
        in_non_verify_phase && zncc_tracker.valid() && !zncc_tracker.can_pure_track(now);
    const bool zncc_due =
        zncc_window_open && ((now - last_fish_sync_t) >= LocalFishZnccTracker::kMinTrackIntervalS);
    const bool onnx_due =
        first_live_snap || zncc_reanchor_due ||
        (guard_lower_left && lower_left_lost_frames > 0) ||
        ((now - last_fish_sync_t) >= fish_sync_interval_s);
    if (has_live_fish_fn && (onnx_due || zncc_due)) {
        const auto [pred_now_x, pred_now_y] = prof.predictive_lead
            ? tracker.predict_position(now, s)
            : std::make_pair(static_cast<double>(res.final_fish.x), static_cast<double>(res.final_fish.y));
        const Point pred_pt{
            std::clamp(static_cast<int>(std::lround(pred_now_x)), 0, std::max(0, fv.width() - 1)),
            std::clamp(static_cast<int>(std::lround(pred_now_y)), 0, std::max(0, fv.height() - 1)),
        };

        bool zncc_accepted = false;
        if (zncc_due) {
            const double anchor_jump_px = std::hypot(
                pred_now_x - static_cast<double>(zncc_tracker.last_anchor().x),
                pred_now_y - static_cast<double>(zncc_tracker.last_anchor().y));
            if (anchor_jump_px > 72.0 * s) {
                zncc_tracker.invalidate();
            } else {
                const Rect valid_rect{safe_x0, safe_y0, safe_x1 - safe_x0 + 1, safe_y1 - safe_y0 + 1};
                const auto zr = zncc_tracker.track(fv, pred_pt, s, valid_rect, now);
                if (zr.accepted) {
                    const double zx = static_cast<double>(zr.pos.x);
                    const double zy = static_cast<double>(zr.pos.y);
                    const double d_prev_720 =
                        std::hypot(zx - static_cast<double>(res.final_fish.x),
                                   zy - static_cast<double>(res.final_fish.y)) / s;
                    const double obs_jump = std::hypot(zx - pred_now_x, zy - pred_now_y);
                    if (prof.predictive_lead && obs_jump <= 72.0 * s) {
                        tracker.observe(now, zx, zy, s);
                    } else {
                        tracker.reset(now, zx, zy, s);
                    }
                    if (d_prev_720 > 16.0) {
                        v037_occluded_sweep_steps = 0;
                    }
                    res.final_fish = zr.pos;
                    origin_guard.try_follow(res.final_fish, s);
                    last_fish_sync_t = now;
                    zncc_accepted = true;
                }
            }
        }

        if (!zncc_accepted) {
        zncc_tracker.invalidate();
        const double d_bob_to_pred_720 =
            std::hypot(static_cast<double>(bh.center.x) - pred_now_x,
                       static_cast<double>(bh.center.y) - pred_now_y) / s;
        const double snap_window_base_t = (first_reticle_seen_t >= 0.0) ? first_reticle_seen_t : started;
        if (first_live_snap && telem.fish_calls > 0 &&
            should_close_first_live_snap(FirstLiveSnapCloseInput{
                /*fast_damped_first_jump=*/prof.fast_damped_first_jump,
                /*matched_this_frame=*/false,
                /*bobber_is_hit=*/bh.state == BobberState::Hit,
                /*ever_saw_real_fish=*/ever_saw_real_fish,
                /*d_bob_to_pred_720=*/d_bob_to_pred_720,
                /*elapsed_since_reticle_s=*/now - snap_window_base_t,
                /*retry_window_s=*/hot.first_snap_retry_window_s,
            })) {
            first_live_snap = false;
        }
        const bool solid_lock_active =
            !first_live_snap && (last_seen_state == BobberState::Hit || bh.state == BobberState::Hit);
        const double match_r = effective_aim_match_radius_720(AimMatchRadiusInput{
            /*first_live_snap=*/first_live_snap,
            /*fast_damped_first_jump=*/prof.fast_damped_first_jump,
            /*solid_lock_active=*/solid_lock_active,
            /*ever_saw_real_fish=*/ever_saw_real_fish,
            /*fish_miss_ticks=*/fish_miss_ticks,
            /*d_bob_to_pred_720=*/d_bob_to_pred_720,
        }) * s;
        const bool allow_local_crop = (prof.fast_damped_first_jump || !first_live_snap) &&
                                      last_sync_saw_fish && (fish_miss_ticks == 0) &&
                                      static_cast<bool>(local_fish_detect_fn);
        const bool was_first_live_snap = first_live_snap;
        const double fish_t0 = ctx.clock->now_s();
        AimLocalCropMatchResult match_res{};
        if (guard_lower_left) {
            // #47 海岸左下护栏：严格按首帧 145px / 跟踪 75..145px 半径关联锁定鱼影，禁止 camera-shift 跳锁远邻鱼。
            const double ll_radius_720 = was_first_live_snap
                ? kCoastalLowerLeftSnapRadius720
                : coastal_lower_left_tracking_radius_720(now - last_real_fish_obs_t);
            bool need_full_fallback = true;
            if (local_fish_detect_fn && !fv.empty()) {
                const Rect crop = compute_aim_local_crop_rect(
                    pred_pt, fv.width(), fv.height(), s, kAimR24FirstSnapWindowPx720);
                if (!crop.empty()) {
                    match_res.crop_roi = crop;
                    match_res.used_local_crop = true;
                    const auto local_fishes = local_fish_detect_fn(fv, crop);
                    const auto local_hit = select_coastal_lower_left_fish(
                        local_fishes, pred_pt, ll_radius_720, s);
                    if (local_hit.has_value()) {
                        const bool near_edge = is_point_near_local_crop_edge(
                            Point{local_hit->cx, local_hit->cy}, crop,
                            fv.width(), fv.height(), s, kAimR24FirstSnapEdgeMarginPx720);
                        match_res.matched = local_hit;
                        if (!near_edge) {
                            need_full_fallback = false;
                        } else {
                            match_res.fallback_due_to_edge = true;
                        }
                    }
                }
            }
            if (need_full_fallback && live_fish_detect_fn) {
                if (match_res.used_local_crop) {
                    match_res.fell_back_to_full = true;
                }
                const auto full_fishes = live_fish_detect_fn(fv);
                const auto full_hit = select_coastal_lower_left_fish(
                    full_fishes, pred_pt, ll_radius_720, s);
                if (full_hit.has_value()) {
                    match_res.matched = full_hit;
                }
            }
        } else if (should_use_first_snap_camera_shift_path(
                prof.fast_damped_first_jump, was_first_live_snap, ever_saw_real_fish,
                bh.state == BobberState::Miss)) {
            const bool bob_is_hit = (bh.state == BobberState::Hit);
            const bool bob_is_miss = (bh.state == BobberState::Miss);
            bool need_full_fallback = true;
            if (local_fish_detect_fn && !fv.empty()) {
                const Rect crop = compute_aim_local_crop_rect(
                    pred_pt, fv.width(), fv.height(), s, kAimR24FirstSnapWindowPx720);
                if (!crop.empty()) {
                    match_res.crop_roi = crop;
                    match_res.used_local_crop = true;
                    const auto local_fishes = local_fish_detect_fn(fv, crop);
                    const auto local_hit = select_first_live_snap_fish(
                        local_fishes, pred_pt, bh.center, bob_is_hit, bob_is_miss, s);
                    if (local_hit.has_value()) {
                        const bool near_edge = is_point_near_local_crop_edge(
                            Point{local_hit->cx, local_hit->cy}, crop,
                            fv.width(), fv.height(), s, kAimR24FirstSnapEdgeMarginPx720);
                        if (!near_edge) {
                            match_res.matched = local_hit;
                            need_full_fallback = false;
                        } else {
                            match_res.fallback_due_to_edge = true;
                            match_res.matched = local_hit;
                        }
                    }
                }
            }
            if (need_full_fallback && live_fish_detect_fn) {
                if (match_res.used_local_crop) {
                    match_res.fell_back_to_full = true;
                }
                const auto full_fishes = live_fish_detect_fn(fv);
                auto full_hit = select_first_live_snap_fish(
                    full_fishes, pred_pt, bh.center, bob_is_hit, bob_is_miss, s);
                if (!full_hit.has_value() && !match_res.matched.has_value()) {
                    const bool allow_shift_near_pred = should_allow_camera_shift_near_pred(
                        ever_saw_real_fish, bob_is_miss, v037_occluded_sweep_steps,
                        telem.fish_calls, now - snap_window_base_t);
                    full_hit = select_first_live_snap_camera_shift_fish(
                        full_fishes, pred_pt, bh.center, bob_is_hit, bob_is_miss, s, allow_shift_near_pred);
                }
                if (full_hit.has_value()) {
                    match_res.matched = full_hit;
                }
            }
        } else {
            match_res = detect_aim_fish_coarse_to_fine(
                fv, pred_pt, bh.center, bh.state, s, match_r, allow_local_crop,
                local_fish_detect_fn, live_fish_detect_fn);
        }
        if (should_close_first_live_snap(FirstLiveSnapCloseInput{
                /*fast_damped_first_jump=*/prof.fast_damped_first_jump,
                /*matched_this_frame=*/match_res.matched.has_value(),
                /*bobber_is_hit=*/bh.state == BobberState::Hit,
                /*ever_saw_real_fish=*/ever_saw_real_fish,
                /*d_bob_to_pred_720=*/d_bob_to_pred_720,
                /*elapsed_since_reticle_s=*/now - snap_window_base_t,
                /*retry_window_s=*/hot.first_snap_retry_window_s,
            })) {
            first_live_snap = false;
        }
        const double fish_dt_ms = std::max(0.0, (ctx.clock->now_s() - fish_t0) * 1000.0);
        telem.fish_ms += fish_dt_ms;
        ++telem.fish_calls;
        if (auto* f = active_fishing_funnel(); f && fish_dt_ms > 0.0) {
            f->record_stage_ms(FunnelStage::Recognition, fish_dt_ms);
        }
        if (match_res.matched.has_value()) {
            const FishShadow& matched_fish = *match_res.matched;
            const double mx = static_cast<double>(matched_fish.cx);
            const double my = static_cast<double>(matched_fish.cy);
            const double d_match_to_bob_720 =
                std::hypot(mx - static_cast<double>(bh.center.x), my - static_cast<double>(bh.center.y)) / s;
            const double d_match_to_prev_720 =
                std::hypot(mx - static_cast<double>(res.final_fish.x), my - static_cast<double>(res.final_fish.y)) / s;
            // 多鱼群防劫持护栏：准星已处于高置信实线态（>=85%）时，白圈遮挡正下方真鱼极易让 YOLO 只检出百像素外邻鱼；
            // 严禁把 body 瞬移到 >85px 外邻鱼并注入假速度把已锁定实线拖飞。
            const bool block_solid_neighbor_hijack =
                !was_first_live_snap &&
                (bh.state == BobberState::Hit) && bh.ai_used &&
                (bh.ai_label == ReticleClass::Solid) && (bh.ai_confidence >= 0.85) &&
                (d_match_to_bob_720 > 85.0) && (d_match_to_prev_720 > 85.0);
            if (!block_solid_neighbor_hijack) {
                const double obs_jump = std::hypot(mx - pred_now_x, my - pred_now_y);
                if (was_first_live_snap) {
                    if (prof.fast_damped_first_jump) {
                        // 首帧静态重标定直接重置位置基准，避免把进瞄前转身/镜头缩放的位移误算成鱼影初速。
                        tracker.reset(now, mx, my, s);
                        if (prof.predictive_lead && initial_fish_velocity.has_value()) {
                            tracker.seed_velocity(initial_fish_velocity->first, initial_fish_velocity->second, s);
                        }
                    } else if (prof.predictive_lead && initial_fish_velocity.has_value()) {
                        if (obs_jump <= 140.0 * s && (now - started) >= 0.05) {
                            tracker.observe(now, mx, my, s);
                        } else {
                            tracker.reset(now, mx, my, s);
                            tracker.seed_velocity(initial_fish_velocity->first, initial_fish_velocity->second, s);
                        }
                    } else if (prof.predictive_lead && obs_jump <= 110.0 * s && (now - started) >= 0.04) {
                        tracker.observe(now, mx, my, s);
                    } else {
                        tracker.reset(now, mx, my, s);
                    }
                } else if (prof.predictive_lead && obs_jump <= 72.0 * s) {
                    tracker.observe(now, mx, my, s);
                } else {
                    tracker.reset(now, mx, my, s);
                }
                if (prof.predictive_lead) {
                    (void)kalman_tracker.update(now, {matched_fish}, s);
                    if (!was_first_live_snap) {
                        if (const auto kf = kalman_tracker.match_near({matched_fish.cx, matched_fish.cy}, 90.0, s, false);
                            kf.has_value() && kf->confirm_streak >= 3 && kf->has_reliable_velocity()) {
                            tracker.blend_velocity(kf->vx, kf->vy, 0.35, s);
                        }
                    }
                }
                const double moved_from_prev_720 = d_match_to_prev_720;
                if (moved_from_prev_720 > 16.0) {
                    v037_occluded_sweep_steps = 0;
                }
                res.final_fish = Point{matched_fish.cx, matched_fish.cy};
                if (was_first_live_snap) {
                    ++aim_target_id;
                    origin_guard.reset(res.final_fish);
                    if (!res.initial_fish.has_value() && std::hypot(stick_x, stick_y) < 1.0 &&
                        res.final_fish.x > 0 && res.final_fish.y > 0) {
                        res.initial_fish = res.final_fish;
                    }
                } else {
                    if (obs_jump > 72.0 * s) {
                        ++aim_target_id;
                    }
                    origin_guard.try_follow(res.final_fish, s);
                }
                (void)zncc_tracker.capture(fv, Point{matched_fish.cx, matched_fish.cy}, s, now);
            }
            stale_micro_probe_active = false;
            stale_micro_probe_steps = 0;
            fish_miss_ticks = 0;
            lower_left_lost_frames = 0;
            last_sync_saw_fish = true;
            ever_saw_real_fish = true;
            last_real_fish_obs_t = now;
        } else {
            zncc_tracker.invalidate();
            last_sync_saw_fish = false;
            tracker.note_miss();
            if (prof.predictive_lead) {
                (void)kalman_tracker.update(now, {}, s);
            }
            if (guard_lower_left) {
                // #47 海岸左下护栏：目标鱼影失锁仅原地重看 1 帧（零推杆/禁微调），第 2 帧失锁立即撤竿。
                ++fish_miss_ticks;
                last_fish_sync_t = now;
                last_sent_dx = 0.0;
                last_sent_dy = 0.0;
                clear_in_flight();
                if (evaluate_coastal_lower_left_miss(lower_left_lost_frames) ==
                    CoastalLowerLeftMissAction::Cancel) {
                    detail::emit_info(ctx, "海岸左下护栏：左下鱼影连续失锁，取消抛竿防错锁邻鱼");
                    return AimFlow::BreakLoop;
                }
                ctx.clock->sleep_s(kCoastalLowerLeftMissSleepS);
                return AimFlow::ContinueTick;
            }
            const double d_reticle_fish_720 =
                std::hypot(static_cast<double>(bh.center.x) - pred_now_x,
                           static_cast<double>(bh.center.y) - pred_now_y) / s;
            if (ever_saw_real_fish && d_reticle_fish_720 <= 58.0 && (now - last_real_fish_obs_t) <= 1.6) {
                fish_miss_ticks = 0;
            } else {
                ++fish_miss_ticks;
            }
        }
        last_fish_sync_t = now;
        const double d_abort_720 =
            std::hypot(static_cast<double>(bh.center.x) - pred_now_x,
                       static_cast<double>(bh.center.y) - pred_now_y) / s;
        const int empty_abort_ticks =
            (d_abort_720 > 120.0) ? 3
            : (d_abort_720 <= 36.0 && v037_occluded_sweep_steps < 4) ? 5
            : 4;
        const double empty_abort_min_s =
            (d_abort_720 > 120.0) ? 0.40
            : (d_abort_720 <= 36.0 && v037_occluded_sweep_steps < 4) ? 0.90
            : (v037_occluded_sweep_steps >= 4) ? 0.75
            : 0.70;
        const double empty_abort_base_t = (first_reticle_seen_t >= 0.0) ? first_reticle_seen_t : started;
        const bool first_jump_glide_active_now = should_guard_first_jump_glide(FirstJumpGlideGuardInput{
            /*fast_jump_done=*/fast_jump_done,
            /*first_jump_was_clipped=*/fast_jump_was_clipped,
            /*elapsed_since_first_jump_s=*/(fast_jump_ts > 0.0) ? (now - fast_jump_ts) : 1e9,
            /*glide_guard_s=*/hot.first_jump_glide_guard_s,
            /*last_bobber_step_720=*/last_bobber_step_720,
        });
        // 满幅顶边追远目标时，先放行首跳滑行保护与顶边限幅判定，严禁 0.40s 空水快撤抢跑截胡 Clamped 定性。
        const bool edge_clamp_in_progress =
            (d_abort_720 > 120.0) &&
            (std::hypot(stick_x, stick_y) >= max_stick_radius_720 * 0.85 || is_stick_pinned_at_drag_edge()) &&
            (first_jump_glide_active_now || motion_clamp_streak > 0 || persistent_clamp_since_s >= 0.0);
        if (prof.fast_damped_first_jump && strict_hit && bh.state != BobberState::Hit &&
            !ever_saw_real_fish && !edge_clamp_in_progress &&
            fish_miss_ticks >= empty_abort_ticks &&
            (now - empty_abort_base_t) >= empty_abort_min_s) {
            detail::emit_info(ctx, "瞄准起始未检出真实鱼影，快速取消抛竿");
            return AimFlow::BreakLoop;
        }
        if (prof.fast_damped_first_jump && strict_hit && bh.state != BobberState::Hit &&
            ever_saw_real_fish &&
            ((v037_occluded_sweep_steps >= 4 && fish_miss_ticks >= 6 &&
              (now - last_real_fish_obs_t) >= 1.20) ||
             (v037_occluded_sweep_steps >= 8 && best_hit_t < 0.0 && (now - started) >= 2.20))) {
            detail::emit_info(ctx, "近距四向微扫后鱼影仍无命中，快速取消抛竿");
            return AimFlow::BreakLoop;
        }
        const double miss_abort_min_d = (prof.fast_fish_miss_abort_ticks < 8) ? 90.0 : 110.0;
        const double miss_abort_min_s = (prof.fast_fish_miss_abort_ticks < 8) ? 0.8 : 1.2;
        if (strict_hit && bh.state != BobberState::Hit &&
            fish_miss_ticks >= prof.fast_fish_miss_abort_ticks && d_abort_720 > miss_abort_min_d &&
            (now - started) >= miss_abort_min_s) {
            detail::emit_info(ctx, "瞄准期间鱼影连续消失（疑似浅滩误报或已游离），取消抛竿");
            return AimFlow::BreakLoop;
        }
        }
    }

    const auto [cur_fx, cur_fy] = prof.predictive_lead
        ? tracker.predict_position(now, s)
        : std::make_pair(static_cast<double>(res.final_fish.x), static_cast<double>(res.final_fish.y));
    ts.cur_fx = cur_fx;
    ts.cur_fy = cur_fy;
    res.final_fish = Point{
        std::clamp(static_cast<int>(std::lround(cur_fx)), safe_x0, safe_x1),
        std::clamp(static_cast<int>(std::lround(cur_fy)), safe_y0, safe_y1),
    };
    ts.fish_sp_720 = prof.predictive_lead ? (tracker.speed() / s) : 0.0;
    const double pre_d_body_720 = std::hypot(static_cast<double>(bh.center.x) - cur_fx,
                                             static_cast<double>(bh.center.y) - cur_fy) / s;
    const bool target_stale_for_lead =
        has_live_fish_fn && is_target_stale_for_micro_probe(now - last_real_fish_obs_t);
    const bool outer_valid_lead =
        !target_stale_for_lead &&
        ((prof.strategy == CastStrategy::V040Adaptive)
             ? (prof.predictive_lead && pre_d_body_720 > 50.0 &&
                tracker.observation_count() >= 3 && ts.fish_sp_720 >= 22.0 && ts.fish_sp_720 <= 120.0)
             : (prof.predictive_lead && (ts.fish_sp_720 <= 145.0)));
    ts.intercept_reticle_speed_720 = prof.fast_damped_first_jump ? 460.0 : 260.0;
    const auto [raw_aim_x, raw_aim_y] = outer_valid_lead
        ? tracker.predict_intercept(now, bh.center, s, ts.intercept_reticle_speed_720)
        : std::make_pair(cur_fx, cur_fy);
    ts.aim_tx = std::clamp(raw_aim_x, static_cast<double>(safe_x0), static_cast<double>(safe_x1));
    ts.aim_ty = std::clamp(raw_aim_y, static_cast<double>(safe_y0), static_cast<double>(safe_y1));
    ts.active_bobber_center = bh.center;
    ts.d_body_720 = pre_d_body_720;
    auto ellip_dist_720 = [&](double x1, double y1, double x2, double y2) {
        return std::hypot((x1 - x2) / s, ((y1 - y2) / s) * 1.35);
    };
    const double d_body_ellip = ellip_dist_720(bh.center.x, bh.center.y, cur_fx, cur_fy);
    const double d_aim_ellip = ellip_dist_720(bh.center.x, bh.center.y, ts.aim_tx, ts.aim_ty);
    if (prof.fast_damped_first_jump && prof.strategy != CastStrategy::V040Adaptive &&
        outer_valid_lead && ts.fish_sp_720 >= 12.0 && ts.d_body_720 <= 28.0) {
        const auto [ffx, ffy] = compute_lead_offset_720(0.09, 14.0);
        ts.aim_tx = std::clamp(ts.aim_tx + ffx * s, static_cast<double>(safe_x0), static_cast<double>(safe_x1));
        ts.aim_ty = std::clamp(ts.aim_ty + ffy * s, static_cast<double>(safe_y0), static_cast<double>(safe_y1));
    }
    ts.d_center_720 = (ts.fish_sp_720 >= 15.0) ? std::max(d_body_ellip, d_aim_ellip * 0.85) : d_body_ellip;
    ts.p_solid_now = bh.ai_probs[static_cast<std::size_t>(ReticleClass::Solid)];
    const double p_miss_now = bh.ai_probs[static_cast<std::size_t>(ReticleClass::Miss)];
    const double eff_p_solid_now =
        (bh.ai_label == ReticleClass::Solid) ? std::max(ts.p_solid_now, bh.ai_confidence) : ts.p_solid_now;
    last_d_body_720 = ts.d_body_720;
    ts.reticle_solid_verified =
        is_verified_solid_reticle(bh, ts.d_body_720) &&
        coastal_lower_left_hit_allowed(guard_lower_left, ts.d_body_720, lower_left_lost_frames);
    if (bh.state == BobberState::Hit) {
        stale_micro_probe_active = false;
    }

    // #1533 瞄准停滞提前止损守卫：过期目标 (>4.0s 未重检) 与持续偏离无进展 (>40px 连续 4.5s 未拉近 >=10px) 提前撤竿。
    const AimEarlyStopReason early_reason = early_stop_guard.observe(
        aim_target_id,
        bh.state == BobberState::Hit,
        stale_micro_probe_active,
        has_live_fish_fn,
        last_real_fish_obs_t,
        ts.d_body_720,
        now);
    if (early_reason != AimEarlyStopReason::None) {
        early_stopped = true;
        early_stop_reason = aim_early_stop_reason_str(early_reason);
        if (early_reason == AimEarlyStopReason::OutOfRange) {
            res.clamped = true;
        }
        detail::emit_info(ctx, std::string("提前结束瞄准：") + early_stop_reason +
                                   "（dist=" + std::to_string(static_cast<int>(std::lround(ts.d_body_720))) +
                                   "px age=" + std::to_string(static_cast<int>(std::lround(std::max(0.0, now - last_real_fish_obs_t) * 1000.0))) +
                                   "ms）");
        return AimFlow::BreakLoop;
    }

    // 4.0 全时段自适应虚线防死磕门禁：
    // 仅在已完成实时平移锁鱼 (ever_saw_real_fish)、渡过首跳落地稳定期且紧贴真实鱼心 (<=28px) 持续 6 帧或累计 8 帧时撤竿。
    if (prof.strategy == CastStrategy::V040Adaptive) {
        const double since_first_jump_s = (fast_jump_done && fast_jump_ts > 0.0) ? (now - fast_jump_ts) : 1e9;
        const bool jump_settling =
            (fast_jump_done && since_first_jump_s < 0.45) ||
            should_guard_first_jump_glide(FirstJumpGlideGuardInput{
                /*fast_jump_done=*/fast_jump_done,
                /*first_jump_was_clipped=*/fast_jump_was_clipped,
                /*elapsed_since_first_jump_s=*/since_first_jump_s,
                /*glide_guard_s=*/hot.first_jump_glide_guard_s,
                /*last_bobber_step_720=*/last_bobber_step_720,
            });
        const double reticle_age_s = (first_reticle_seen_t >= 0.0) ? (now - first_reticle_seen_t) : (now - started);
        const bool v040_dashed_near = is_v040_dashed_near_sample(V040DashedNearSampleInput{
            /*is_miss_state=*/bh.state == BobberState::Miss,
            /*reticle_solid_verified=*/ts.reticle_solid_verified,
            /*ever_saw_real_fish=*/ever_saw_real_fish,
            /*jump_settling=*/jump_settling,
            /*ai_used=*/bh.ai_used,
            /*ai_label_is_miss=*/bh.ai_label == ReticleClass::Miss,
            /*eff_p_solid=*/eff_p_solid_now,
            /*d_body_720=*/ts.d_body_720,
            /*elapsed_since_reticle_s=*/reticle_age_s,
        });
        v040_dashed_target_streak = v040_dashed_near ? (v040_dashed_target_streak + 1) : 0;
        if (v040_dashed_near) {
            ++v040_dashed_near_total;
        }
        if (v040_dashed_target_streak >= 6 || v040_dashed_near_total >= 8) {
            dashed_cancel_abort = true;
            res.dashed_aborted = true;
            detail::emit_info(ctx, "4.0 准星持续虚线（dist=" +
                                       std::to_string(static_cast<int>(std::lround(ts.d_body_720))) +
                                       "px solid=" + std::to_string(static_cast<int>(std::lround(eff_p_solid_now * 100.0))) +
                                       "% streak=" + std::to_string(v040_dashed_target_streak) +
                                       " total=" + std::to_string(v040_dashed_near_total) +
                                       "），立刻撤竿并跳过该点");
            return AimFlow::BreakLoop;
        }
    }

    // 静止假鱼影快速甄别：必须以 ever_saw_real_fish 为前提，严禁把未完成镜头平移重标定的旧巡逻空水误杀为礁石误报。
    if (prof.enable_static_rock_fast_miss) {
        const bool static_rock_miss =
            ever_saw_real_fish &&
            (bh.state == BobberState::Miss) && bh.ai_used && (ts.d_body_720 <= 22.0) &&
            (ts.fish_sp_720 < 14.0) && (eff_p_solid_now < 0.08);
        static_rock_miss_streak = static_rock_miss ? (static_rock_miss_streak + 1) : 0;
        const int static_rock_limit = prof.fast_damped_first_jump ? 8 : 6;
        if (static_rock_miss_streak >= static_rock_limit) {
            dashed_cancel_abort = true;
            res.dashed_aborted = true;
            detail::emit_info(ctx, "静止阴影中心持续无亮圈（dist=" +
                                       std::to_string(static_cast<int>(std::lround(ts.d_body_720))) +
                                       "px solid=" + std::to_string(static_cast<int>(std::lround(eff_p_solid_now * 100.0))) +
                                       "%），判定海底礁石/水草误报并取消抛竿");
            return AimFlow::BreakLoop;
        }
        ai_dashed_center_streak = 0;
    } else {
        static_rock_miss_streak = 0;
        const bool ai_confirmed_dashed_center =
            ever_saw_real_fish &&
            bh.ai_used && !ts.reticle_solid_verified && (ts.d_body_720 <= 24.0) &&
            (ts.fish_sp_720 < 14.0) && (bh.ai_label == ReticleClass::Miss) && (eff_p_solid_now < 0.15);
        ai_dashed_center_streak = ai_confirmed_dashed_center ? (ai_dashed_center_streak + 1) : 0;
        if (ai_dashed_center_streak >= 10) {
            dashed_cancel_abort = true;
            res.dashed_aborted = true;
            detail::emit_info(ctx, "准星居中持续为虚线框未转实线（dist=" +
                                       std::to_string(static_cast<int>(std::lround(ts.d_body_720))) +
                                       "px solid=" + std::to_string(static_cast<int>(std::lround(eff_p_solid_now * 100.0))) +
                                       "%），判定鱼影误报并取消抛竿");
            return AimFlow::BreakLoop;
        }
    }

    // 深色鱼身上极窄几何实线兜底。
    const bool geom_strong_solid_ring = (bh.ring_cov >= 0.68) && (bh.ring_transitions <= 8);
    const bool ai_allows_geom_solid =
        bh.ai_used && (bh.ai_label != ReticleClass::Miss) &&
        (ts.p_solid_now >= 0.55) && (ts.p_solid_now > p_miss_now);
    const bool geom_obs_fresh =
        !has_live_fish_fn ||
        (ever_saw_real_fish && fish_miss_ticks < 6 && (now - last_real_fish_obs_t) <= 2.2);
    const bool geometric_candidate =
        !prof.verify_fish_before_release && (bh.state == BobberState::Miss) &&
        geom_strong_solid_ring && ai_allows_geom_solid && geom_obs_fresh &&
        coastal_lower_left_hit_allowed(guard_lower_left, ts.d_body_720, lower_left_lost_frames) &&
        (ts.d_body_720 <= (prof.strict_geometric_candidate ? 18.0 : 20.0));
    miss_center_streak = geometric_candidate ? (miss_center_streak + 1) : 0;
    if (geometric_candidate && miss_center_streak >= 2) {
        detail::emit_info(ctx, "抛竿圈几何连续实线居中（dist=" +
                                   std::to_string(static_cast<int>(std::lround(ts.d_body_720))) +
                                   "px cov=" + std::to_string(static_cast<int>(std::lround(bh.ring_cov * 100.0))) +
                                   "% solid=" + std::to_string(static_cast<int>(std::lround(ts.p_solid_now * 100.0))) +
                                   "%），连续 2 帧确认松手抛竿");
        ts.fp_scope.reset();
        res = finish_hit_cast(bh.center, std::move(ts.frame));
        return AimFlow::ReturnOutcome;
    }
    return AimFlow::NextStep;
}

} // namespace petit::aim_internal
