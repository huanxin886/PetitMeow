#include "aim_session.hpp"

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
    PETIT_IF_DEBUG(++dbg_aim_frames;);
    ts.frame = std::move(cap.value);
    ts.fv = ts.frame.view();
    const ImageView fv = ts.fv;
    ts.now = ctx.clock->now_s();
    const double now = ts.now;

    ts.bh = detect_bobber_now(fv, prev_bobber);
    const BobberHit& bh = ts.bh;
    last_seen_state = bh.state;
    if (bh.state == BobberState::Hit || bh.state == BobberState::Miss) {
        reticle_ever_seen = true;
    }
    // #983 直推快瞄引入 reticle_ever_seen + food_vision 门控；无实时体力视觉读数时按 fail-safe 保守放行 OCR。
    const bool allow_ocr = should_run_aim_stamina_ocr(
        prof.strategy,
        reticle_ever_seen,
        /*food_vision_ready=*/ctx.food != nullptr,
        /*toast_ready=*/ctx.food != nullptr,
        /*has_center_toast_pill=*/false,
        /*stamina_healthy=*/false,
        (bh.state == BobberState::None) ? none_streak : 0,
        (bh.state == BobberState::Red) ? red_streak : 0,
        now - last_stamina_ocr_t);
    if (allow_ocr) {
        last_stamina_ocr_t = now;
    }
    bool toast_rejected = false;
    if (check_aim_toasts(fv, allow_ocr, &toast_rejected)) {
        res = abort_stamina(ts.frame);
        return AimFlow::ReturnOutcome;
    }
    if (toast_rejected) {
        detail::emit_info(ctx, "检测到游戏提示当前位置无法钓鱼/离水面近一点，立即取消本竿");
        res = abort_cast_rejected(ts.frame, /*already_invalid=*/false);
        return AimFlow::ReturnOutcome;
    }
    // #712 t=0.30s 右下摇杆鲜红小球极速无效早停检测。
    if (bh.state != BobberState::Hit && (now - down_ts) >= kCastInvalidEarlyCheckS) {
        const auto knob_red = BobberDetector::detect_cast_knob_red_invalid(fv, *ctx.mapper, cast_pt);
        if (knob_red.is_red_invalid) {
            if (check_aim_toasts(fv, /*allow_ocr=*/true, nullptr)) {
                res = abort_stamina(ts.frame);
                return AimFlow::ReturnOutcome;
            }
            detail::emit_info(ctx, "t=" +
                                       std::to_string(static_cast<int>(std::lround((now - down_ts) * 1000.0))) +
                                       "ms 检测到右下抛竿摇杆红球无效态（red_px=" +
                                       std::to_string(knob_red.red_pixels) +
                                       "），提前中止本竿并重新对准");
            res = abort_cast_rejected(ts.frame, /*already_invalid=*/true, /*early_knob_abort=*/true);
            return AimFlow::ReturnOutcome;
        }
    }
    if (bh.state == BobberState::Red) {
        if (red_started_s < 0.0) red_started_s = now;
        ++red_streak;
        if (red_streak >= 10 && (now - red_started_s) >= 1.2) {
            if (check_aim_toasts(fv, /*allow_ocr=*/true, nullptr)) {
                res = abort_stamina(ts.frame);
                return AimFlow::ReturnOutcome;
            }
            detail::emit_info(ctx, "抛竿圈持续处于红圈不可抛区（疑似浅滩/岸上），提前取消本竿避免空耗");
            res = abort_cast_rejected(ts.frame, /*already_invalid=*/true);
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
            cancel_cast();
            return AimFlow::ReturnOutcome;
        }
    }

    if (bh.state == BobberState::None) {
        ++dbg_none_frames;
        hit_confirm_streak = 0;
        miss_center_streak = 0;
        near_miss_streak = 0;
        hit_refine_started_s = -1.0;
        hit_refine_ticks = 0;
        reset_direct_settling(/*clear_anchor=*/true);
        direct_settle_samples = 0;
        last_step_was_direct = false;
        last_step_boundary_clipped = false;
        last_sent_dx = 0.0;
        last_sent_dy = 0.0;
        clear_in_flight();
        if (++none_streak >= 2) {
            prev_bobber.reset();
            prev_bobber_scale = 1.0;
        }
        // 全程从未检出浮标时的零检出自愈：轻推唤醒 -> 抬手重按 -> 提前早退。
        if (!v037_origin_bobber.has_value() && !prev_bobber.has_value()) {
            const double zero_elapsed = now - started;
            if (!zero_detect_nudged && none_streak >= 3 && std::hypot(stick_x, stick_y) < 1.0) {
                double vx = static_cast<double>(target_xy.x) - static_cast<double>(fv.width()) * 0.5;
                double vy = static_cast<double>(target_xy.y) - static_cast<double>(fv.height()) * 0.5;
                const double vn = std::hypot(vx, vy);
                if (vn < 1.0) {
                    vx = 0.0;
                    vy = -1.0;
                } else {
                    vx /= vn;
                    vy /= vn;
                }
                stick_x = vx * 20.0;
                stick_y = vy * 20.0;
                cur_ax = std::clamp(cast_pt.x + static_cast<int>(std::lround(stick_x * s)), safe_x0, safe_x1);
                cur_ay = std::clamp(cast_pt.y + static_cast<int>(std::lround(stick_y * s)), safe_y0, safe_y1);
                (void)ctx.touch->move(0, cur_ax, cur_ay);
                zero_detect_nudged = true;
            } else if (!zero_detect_repressed && zero_elapsed >= 1.5) {
                (void)ctx.touch->up(0);
                ctx.clock->sleep_s(0.15);
                if (ctx.should_stop()) return AimFlow::BreakLoop;
                if (!ctx.touch->down(0, cast_pt.x, cast_pt.y)) return AimFlow::BreakLoop;
                ctx.clock->sleep_s(0.32);
                stick_x = 0.0;
                stick_y = 0.0;
                cur_ax = std::clamp(cast_pt.x, safe_x0, safe_x1);
                cur_ay = std::clamp(cast_pt.y, safe_y0, safe_y1);
                zero_detect_repressed = true;
                none_streak = 0;
                return AimFlow::ContinueTick;
            } else if (zero_detect_repressed && zero_elapsed >= 2.5) {
                return AimFlow::BreakLoop;
            }
        } else if (prof.fast_damped_first_jump && v037_origin_bobber.has_value() && none_streak >= 6) {
            return AimFlow::BreakLoop;
        }
        ctx.clock->sleep_s(0.06);
        return AimFlow::ContinueTick;
    }
    none_streak = 0;
    if (!v037_origin_bobber.has_value() && bh.state != BobberState::Red &&
        std::hypot(stick_x, stick_y) < 1.0) {
        v037_origin_bobber = bh.center;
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

        if (prof.fast_damped_first_jump && !use_online_calib &&
            bh.state != BobberState::Red && !last_step_boundary_clipped &&
            (!partial_x || !partial_y) &&
            std::hypot(stick_x, stick_y) < kMaxStickRadius720 * 0.94) {
            const double cal_mag = std::hypot(cal_dx, cal_dy);
            const double dr_mag = std::hypot(drx, dry);
            const double dot = cal_dx * drx + cal_dy * dry;
            const double min_mag = cast_gain_calibrated ? 10.0 : 8.0;
            const double min_cos = cast_gain_calibrated ? 0.78 : 0.68;
            if (cal_mag >= min_mag && dr_mag >= min_mag && dot > min_cos * cal_mag * dr_mag) {
                const double k_lo = std::min(0.45, default_gain * 0.28);
                const double k_hi = default_gain * 1.12;
                const double est_iso = std::clamp(dr_mag / cal_mag, k_lo, k_hi);
                const bool clean_x = (!partial_x && std::abs(cal_dx) >= min_mag && std::abs(drx) >= 6.0 && (cal_dx * drx > 0.0));
                const bool clean_y = (!partial_y && std::abs(cal_dy) >= min_mag && std::abs(dry) >= 6.0 && (cal_dy * dry > 0.0));
                if (clean_x || clean_y) {
                    const double est_kx = clean_x ? std::clamp(drx / cal_dx, k_lo, k_hi) : est_iso;
                    const double est_ky = clean_y ? std::clamp(dry / cal_dy, k_lo, k_hi) : est_iso;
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
        const bool allow_gain_cal =
            use_online_calib && (bh.state != BobberState::Red) &&
            (std::hypot(stick_x, stick_y) < kMaxStickRadius720 * 0.92);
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
            (std::hypot(stick_x, stick_y) >= kMaxStickRadius720 * 0.90) && (moved < 10.0);
        const auto [c_fx, c_fy] = prof.predictive_lead
            ? tracker.predict_position(now, s)
            : std::make_pair(static_cast<double>(res.final_fish.x), static_cast<double>(res.final_fish.y));
        const double approx_d_720 =
            std::hypot(static_cast<double>(bh.center.x) - c_fx, static_cast<double>(bh.center.y) - c_fy) / s;
        const bool allow_clamp_check = (bh.state != BobberState::Hit) || (approx_d_720 > 38.0);
        const bool edge_pinned_far = pinned_on_edge && (approx_d_720 > 45.0);
        const bool mid_stick_stalled =
            (sent >= prof.motion_clamp_min_sent_720 || pending_meaningful_move) && (moved < 6.0);
        if (allow_clamp_check && (mid_stick_stalled || edge_pinned_far)) {
            // 摇杆已顶边 (>=0.90*R_max) 且距鱼影仍远 (>45px) 时 2 帧快撤；
            // 中段摇杆（非顶边）保留 3 帧门槛，防止 2 帧采集管线延迟或低 Y 增益在途等待误判 clamped。
            const int clamp_streak_limit = edge_pinned_far ? 2 : 3;
            if (++motion_clamp_streak >= clamp_streak_limit) {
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
    const double fish_sync_interval_s = prof.fast_damped_first_jump ? 0.06 : 0.12;
    if (has_live_fish_fn && (first_live_snap || (now - last_fish_sync_t) >= fish_sync_interval_s)) {
        const auto [pred_now_x, pred_now_y] = prof.predictive_lead
            ? tracker.predict_position(now, s)
            : std::make_pair(static_cast<double>(res.final_fish.x), static_cast<double>(res.final_fish.y));
        const bool solid_lock_active =
            !first_live_snap && (last_seen_state == BobberState::Hit || bh.state == BobberState::Hit);
        const double match_r =
            first_live_snap ? (250.0 * s)
            : solid_lock_active ? (75.0 * s)
            : (ever_saw_real_fish && fish_miss_ticks < 2) ? (88.0 * s)
                                                           : (165.0 * s);
        const bool allow_local_crop = (prof.fast_damped_first_jump || !first_live_snap) &&
                                      last_sync_saw_fish && (fish_miss_ticks == 0) &&
                                      static_cast<bool>(local_fish_detect_fn);
        const Point pred_pt{
            std::clamp(static_cast<int>(std::lround(pred_now_x)), 0, std::max(0, fv.width() - 1)),
            std::clamp(static_cast<int>(std::lround(pred_now_y)), 0, std::max(0, fv.height() - 1)),
        };
        const double fish_t0 = ctx.clock->now_s();
        const AimLocalCropMatchResult match_res = detect_aim_fish_coarse_to_fine(
            fv, pred_pt, bh.center, bh.state, s, match_r, allow_local_crop,
            local_fish_detect_fn, live_fish_detect_fn);
        const double fish_dt_ms = std::max(0.0, (ctx.clock->now_s() - fish_t0) * 1000.0);
        telem.fish_ms += fish_dt_ms;
        ++telem.fish_calls;
        if (auto* f = active_fishing_funnel(); f && fish_dt_ms > 0.0) {
            f->record_stage_ms(FunnelStage::Recognition, fish_dt_ms);
        }
        if (match_res.matched.has_value()) {
            const FishShadow& matched_fish = *match_res.matched;
            const bool was_first_live_snap = first_live_snap;
            const double mx = static_cast<double>(matched_fish.cx);
            const double my = static_cast<double>(matched_fish.cy);
            const double obs_jump = std::hypot(mx - pred_now_x, my - pred_now_y);
            if (first_live_snap) {
                if (prof.predictive_lead && initial_fish_velocity.has_value()) {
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
                first_live_snap = false;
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
            const double moved_from_prev_720 =
                std::hypot(static_cast<double>(matched_fish.cx - res.final_fish.x),
                           static_cast<double>(matched_fish.cy - res.final_fish.y)) / s;
            if (moved_from_prev_720 > 16.0) {
                v037_occluded_sweep_steps = 0;
            }
            res.final_fish = Point{matched_fish.cx, matched_fish.cy};
            fish_miss_ticks = 0;
            last_sync_saw_fish = true;
            ever_saw_real_fish = true;
            last_real_fish_obs_t = now;
        } else {
            last_sync_saw_fish = false;
            tracker.note_miss();
            if (prof.predictive_lead) {
                (void)kalman_tracker.update(now, {}, s);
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
            : (d_abort_720 <= 36.0 && v037_occluded_sweep_steps < 4) ? 7
            : 5;
        const double empty_abort_min_s =
            (d_abort_720 > 120.0) ? 0.40
            : (d_abort_720 <= 36.0 && v037_occluded_sweep_steps < 4) ? 1.25
            : (v037_occluded_sweep_steps >= 4) ? 0.90
            : 0.95;
        if (prof.fast_damped_first_jump && strict_hit && bh.state != BobberState::Hit &&
            !ever_saw_real_fish && fish_miss_ticks >= empty_abort_ticks && (now - started) >= empty_abort_min_s) {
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
    // 4.0 反尾追画圈：近距 (<=50px) 白圈遮挡鱼影会导致 YOLO 框中心抖动产生伪速度，
    // 故 4.0 仅在远距 (>50px) 且连续 >=3 帧平滑游动 (22..120px/s) 时启用提前量，近距严格直指真实鱼心。
    const bool outer_valid_lead =
        (prof.strategy == CastStrategy::V040Adaptive)
            ? (prof.predictive_lead && pre_d_body_720 > 50.0 &&
               tracker.observation_count() >= 3 && ts.fish_sp_720 >= 22.0 && ts.fish_sp_720 <= 120.0)
            : (prof.predictive_lead && (ts.fish_sp_720 <= 145.0));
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
    ts.reticle_solid_verified = is_verified_solid_reticle(bh, ts.d_body_720);

    // 4.0 全时段自适应虚线防死磕门禁：
    // 当落点圈已逼近目标附近 (<=38px) 但持续显示虚线达连续 4 帧或累计 5 帧，立刻果断撤竿并标记 dashed_aborted。
    if (prof.strategy == CastStrategy::V040Adaptive) {
        const bool v040_dashed_near =
            (bh.state == BobberState::Miss) && !ts.reticle_solid_verified && (ts.d_body_720 <= 38.0) &&
            (!bh.ai_used || (bh.ai_label == ReticleClass::Miss && eff_p_solid_now < 0.25));
        v040_dashed_target_streak = v040_dashed_near ? (v040_dashed_target_streak + 1) : 0;
        if (v040_dashed_near) {
            ++v040_dashed_near_total;
        }
        if (v040_dashed_target_streak >= 4 || v040_dashed_near_total >= 5) {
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

    // 静止假鱼影快速甄别。
    if (prof.enable_static_rock_fast_miss) {
        const bool static_rock_miss =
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
        (ts.d_body_720 <= (prof.strict_geometric_candidate ? 18.0 : 20.0));
    miss_center_streak = geometric_candidate ? (miss_center_streak + 1) : 0;
    if (geometric_candidate && miss_center_streak >= 2) {
        detail::emit_info(ctx, "抛竿圈几何连续实线居中（dist=" +
                                   std::to_string(static_cast<int>(std::lround(ts.d_body_720))) +
                                   "px cov=" + std::to_string(static_cast<int>(std::lround(bh.ring_cov * 100.0))) +
                                   "% solid=" + std::to_string(static_cast<int>(std::lround(ts.p_solid_now * 100.0))) +
                                   "%），连续 2 帧确认松手抛竿");
        res = finish_hit_cast(bh.center, std::move(ts.frame));
        return AimFlow::ReturnOutcome;
    }
    return AimFlow::NextStep;
}

} // namespace petit::aim_internal
