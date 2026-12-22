#include "aim_session.hpp"

#include <algorithm>
#include <cmath>
#include <string>
#include <utility>
#include <vector>

namespace petit::aim_internal {

AimFlow AimSession::run_hit_verify_step(AimTickState& ts) {
    const double centered_hit_dist_720 = verify_step_prof.centered_hit_dist_720;
    const double refine_fallback_dist_720 = verify_step_prof.refine_fallback_dist_720;
    const double hit_refine_budget_s = verify_step_prof.hit_refine_budget_s;

    const BobberHit& bh = ts.bh;
    const double now = ts.now;
    const double d_body_720 = ts.d_body_720;
    const double d_center_720 = ts.d_center_720;
    const double p_solid_now = ts.p_solid_now;

    if (bh.state != BobberState::Hit || !ts.reticle_solid_verified) {
        hit_confirm_streak = 0;
        hit_refine_started_s = -1.0;
        hit_refine_ticks = 0;
        return AimFlow::NextStep;
    }

    if (telem.first_hit_ms < 0.0) {
        telem.first_hit_ms = std::max(0.0, (ctx.clock->now_s() - telem.aim_started_s) * 1000.0);
    }
    // 一旦进入 Hit 态即关闭首段甩枪，后续走常规微调或落点复核。
    direct_pending = false;

    const bool use_classic_verify2 = prof.verify_fish_before_release && static_cast<bool>(live_fish_detect_fn);
    const bool use_v037_verify2 = !use_classic_verify2 && prof.fast_damped_first_jump &&
                                  static_cast<bool>(live_fish_detect_fn);

    if (use_classic_verify2 || use_v037_verify2) {
        if (use_v037_verify2 && v037_verify_cooldown_frames > 0) {
            // r90: 冷却期间绝不掉入非 v037 的 else 分支强抛，直接落入下方摇杆追踪拉近鱼心！
            return AimFlow::NextStep;
        }
        const double v2_t0 = ctx.clock->now_s();
        const int max_passes = use_v037_verify2 ? 4 : 2;
        bool confirmed_hit = false;
        bool relocated_target = false;
        bool stale_abort = false;
        int v037_nudges = 0;
        int v037_nudge_waits = 0;
        int v037_solid_confirm_streak = 0;
        Image verified_frame;
        Point verified_bobber = bh.center;
        Point anchor_bobber = bh.center;

        for (int verify_pass = 0; verify_pass < max_passes && !ctx.should_stop(); ++verify_pass) {
            ++telem.verify2_passes;
            auto rcap = capture_aim_frame();
            if (!rcap.ok()) {
                capture_aborted = true;
                break;
            }
            const ImageView rfv = rcap.value.view();
            const double rnow = ctx.clock->now_s();
            const BobberHit rbh = detect_bobber_now(rfv, anchor_bobber);
            if (rbh.state == BobberState::Red) {
                last_seen_state = BobberState::Red;
                prev_bobber = rbh.center;
                prev_bobber_scale = rbh.scale;
                res.final_bobber = rbh.center;
                last_sent_dx = 0.0;
                last_sent_dy = 0.0;
                clear_in_flight();
                break;
            }
            if (rbh.state != BobberState::Hit || !is_verified_solid_reticle(rbh, d_body_720)) {
                const Point ref_pt = (rbh.state == BobberState::Miss) ? rbh.center : anchor_bobber;
                if (rbh.state == BobberState::Miss) {
                    prev_bobber = rbh.center;
                    prev_bobber_scale = rbh.scale;
                    res.final_bobber = rbh.center;
                    ts.active_bobber_center = rbh.center;
                }
                const auto full_fishes = live_fish_detect_fn(rfv);
                const VerifyFishScan scan = scan_fishes_for_verify(full_fishes, ref_pt, /*split_nearby=*/false);
                if (scan.relocated != nullptr) {
                    apply_relocated_fish(ts, *scan.relocated, rnow, /*allow_predictive_lead=*/use_v037_verify2);
                    if (use_v037_verify2) {
                        if (scan.relocated_d_720 > 55.0) {
                            // 鱼影逃逸至远端：重置首跳标志以立刻用已标定增益一步跃迁追击。
                            fast_jump_done = false;
                            clear_in_flight();
                        }
                    } else {
                        recheck_center_nudge_count = 0;
                    }
                    relocated_target = true;
                }
                last_sent_dx = 0.0;
                last_sent_dy = 0.0;
                break;
            }

            const double drift_720 = std::hypot(static_cast<double>(rbh.center.x - anchor_bobber.x),
                                                static_cast<double>(rbh.center.y - anchor_bobber.y)) / s;
            if (use_v037_verify2 && v037_nudges > 0 && drift_720 >= 4.0) {
                clear_in_flight();
            }
            anchor_bobber = rbh.center;
            ts.active_bobber_center = rbh.center;
            prev_bobber = rbh.center;
            prev_bobber_scale = rbh.scale;
            res.final_bobber = rbh.center;

            const auto [r_pred_fx, r_pred_fy] = prof.predictive_lead
                ? tracker.predict_position(rnow, s)
                : std::make_pair(ts.cur_fx, ts.cur_fy);
            const double r_fish_sp_720 = prof.predictive_lead ? (tracker.speed() / s) : 0.0;

            if (use_v037_verify2) {
                // Round 20/25/r88 抛竿判定加速：无在途推杆、浮标停稳且慢速鱼已居中时跳过重复检鱼直抛。
                const bool inflight_settled =
                    in_flight_moves.empty() || ((rnow - in_flight_moves.back().ts) >= eff_v037_nudge_settle_s);
                if (verify_pass == 0 && inflight_settled && drift_720 <= eff_v037_release_max_drift_720 &&
                    ever_saw_real_fish && last_sync_saw_fish &&
                    (rnow - last_real_fish_obs_t) <= 0.25 &&
                    (!prof.predictive_lead || tracker.observation_count() >= 2) &&
                    r_fish_sp_720 < 15.0) {
                    const double cur_d_720 = std::hypot(
                        static_cast<double>(rbh.center.x) - r_pred_fx,
                        static_cast<double>(rbh.center.y) - r_pred_fy) / s;
                    if (cur_d_720 < std::min(16.0, eff_v037_release_max_dist_720)) {
                        verified_bobber = rbh.center;
                        verified_frame = std::move(rcap.value);
                        confirmed_hit = true;
                        break;
                    }
                }
            }

            std::vector<FishShadow> full_fishes;
            if (use_v037_verify2) {
                const double vfish_t0 = ctx.clock->now_s();
                if (local_fish_detect_fn) {
                    const int crop_half = std::max(120, static_cast<int>(std::lround(150.0 * s)));
                    const int cx0 = std::clamp(rbh.center.x - crop_half, 0, std::max(0, rfv.width() - 1));
                    const int cy0 = std::clamp(rbh.center.y - crop_half, 0, std::max(0, rfv.height() - 1));
                    const int cx1 = std::clamp(rbh.center.x + crop_half, cx0 + 1, rfv.width());
                    const int cy1 = std::clamp(rbh.center.y + crop_half, cy0 + 1, rfv.height());
                    full_fishes = local_fish_detect_fn(rfv, Rect{cx0, cy0, cx1 - cx0, cy1 - cy0});
                }
                if (full_fishes.empty()) {
                    full_fishes = live_fish_detect_fn(rfv);
                }
                const double vfish_dt_ms = std::max(0.0, (ctx.clock->now_s() - vfish_t0) * 1000.0);
                telem.fish_ms += vfish_dt_ms;
                ++telem.fish_calls;
                if (auto* f = active_fishing_funnel(); f && vfish_dt_ms > 0.0) {
                    f->record_stage_ms(FunnelStage::Recognition, vfish_dt_ms);
                }
            } else {
                full_fishes = live_fish_detect_fn(rfv);
            }
            const VerifyFishScan scan = scan_fishes_for_verify(full_fishes, rbh.center, /*split_nearby=*/true);
            const FishShadow* nearby = scan.nearby;
            const double nearby_d_720 = scan.nearby_d_720;
            const FishShadow* relocated = scan.relocated;
            const double relocated_d_720 = scan.relocated_d_720;

            if (nearby != nullptr) {
                v037_occluded_reject_streak = 0;
                if (use_v037_verify2) {
                    if (prof.predictive_lead) {
                        const auto [epx, epy] = tracker.predict_position(rnow, s);
                        if (std::hypot(static_cast<double>(nearby->cx) - epx,
                                       static_cast<double>(nearby->cy) - epy) <= 72.0 * s) {
                            tracker.observe(rnow, static_cast<double>(nearby->cx), static_cast<double>(nearby->cy), s);
                        } else {
                            tracker.reset(rnow, static_cast<double>(nearby->cx), static_cast<double>(nearby->cy), s);
                        }
                        (void)kalman_tracker.update(rnow, {*nearby}, s);
                    } else {
                        tracker.observe(rnow, static_cast<double>(nearby->cx), static_cast<double>(nearby->cy), s);
                    }
                } else if (prof.predictive_lead) {
                    tracker.observe(rnow, static_cast<double>(nearby->cx), static_cast<double>(nearby->cy), s);
                    (void)kalman_tracker.update(rnow, {*nearby}, s);
                } else {
                    tracker.reset(rnow, static_cast<double>(nearby->cx), static_cast<double>(nearby->cy), s);
                }
                res.final_fish = Point{nearby->cx, nearby->cy};
                fish_miss_ticks = 0;
                last_sync_saw_fish = true;
                ever_saw_real_fish = true;
                last_real_fish_obs_t = rnow;
                last_fish_sync_t = rnow;

                const double post_det_now = ctx.clock->now_s();
                const double det_elapsed = std::clamp(post_det_now - rnow, 0.0, 0.20);
                const double remain_s = timeout_s - (post_det_now - started);

                if (!use_v037_verify2) {
                    const double v_sp_720 = prof.predictive_lead ? (tracker.speed() / s) : 0.0;
                    double target_cx = static_cast<double>(nearby->cx);
                    double target_cy = static_cast<double>(nearby->cy);
                    double pred_d_720 = nearby_d_720;
                    if (prof.predictive_lead && v_sp_720 >= 12.0) {
                        const auto [lx, ly] = compute_lead_offset_720(det_elapsed + 0.12, 28.0);
                        target_cx += lx * s;
                        target_cy += ly * s;
                        pred_d_720 = std::hypot(
                            static_cast<double>(rbh.center.x) - target_cx,
                            static_cast<double>(rbh.center.y) - target_cy) / s;
                    }
                    const double eff_offset_720 = std::max(nearby_d_720, pred_d_720);
                    const bool is_adaptive_v2 =
                        (prof.strategy == CastStrategy::AdaptiveFlick ||
                         prof.strategy == CastStrategy::IndependentReticle);
                    bool do_center_nudge = false;
                    double center_base_frac = kCastCenterMaxFrac;
                    double center_max_step_720 = kCastCenterMaxStepPx720;
                    double center_nudge_sleep_s = kCastCenterNudgeSleepS;
                    if (is_adaptive_v2) {
                        const ReleaseSafetyGateDecision gate = evaluate_release_safety_gate(ReleaseSafetyGateInput{
                            .has_fish = true,
                            .solid_line_stable = true,
                            .offset_720 = eff_offset_720,
                            .clamped_at_edge = (edge_clamp_streak > 0),
                            .in_direct_or_predict_tier = (prof.strategy == CastStrategy::IndependentReticle),
                            .tracked_target = ever_saw_real_fish,
                            .recenter_count = recheck_center_nudge_count,
                            .min_offset_720 = resolve_recenter_min_offset_720(prof.strategy, recheck_center_nudge_count),
                            .has_time_budget = (remain_s > kCastCenterMinRemainS),
                        });
                        if (gate.action == ReleaseSafetyAction::Recenter) {
                            do_center_nudge = true;
                            center_base_frac = (recheck_center_nudge_count >= 1) ? 0.70 : prof.solid_nudge_frac;
                            center_max_step_720 = prof.solid_nudge_cap_px_720;
                            center_nudge_sleep_s = prof.solid_nudge_sleep_s;
                        } else if (gate.action == ReleaseSafetyAction::ContinueAimOrCancel) {
                            detail::emit_info(ctx, "落点复核偏心 " +
                                                       std::to_string(static_cast<int>(std::lround(eff_offset_720))) +
                                                       "px >= 40px 安全门禁，拦截直接松手继续闭环瞄准");
                            continue;
                        }
                    } else if (recheck_center_nudge_count == 0 && eff_offset_720 >= kCastCenterMinOffset720 &&
                               remain_s > kCastCenterMinRemainS) {
                        do_center_nudge = true;
                    }
                    if (do_center_nudge) {
                        ++recheck_center_nudge_count;
                        const double edge_dx_720 = (target_cx - static_cast<double>(rbh.center.x)) / s;
                        const double edge_dy_720 = (target_cy - static_cast<double>(rbh.center.y)) / s;
                        const double edge_dist_720 = std::max(1e-3, std::hypot(edge_dx_720, edge_dy_720));
                        const double step_frac = std::min(center_base_frac, center_max_step_720 / edge_dist_720);
                        if (try_commit_anti_windup_nudge(
                                edge_dx_720 * step_frac, edge_dy_720 * step_frac,
                                std::max(1.0, reticle_aim_calib().live_kx()),
                                std::max(1.0, reticle_aim_calib().live_ky()),
                                center_max_step_720, 1.5, rnow)) {
                            reticle_aim_calib().record_trial_motion(/*is_direct=*/false, /*is_probing=*/false, /*is_retry=*/false);
                            detail::emit_info(ctx, "落点复核检出偏心 " +
                                                       std::to_string(static_cast<int>(std::lround(nearby_d_720))) +
                                                       "px，执行第 " + std::to_string(recheck_center_nudge_count) +
                                                       " 次柔和居中后重核");
                            ctx.clock->sleep_s(center_nudge_sleep_s);
                            continue;
                        }
                    }
                    verified_bobber = rbh.center;
                    verified_frame = std::move(rcap.value);
                    confirmed_hit = true;
                    break;
                }

                // v037 实心命中收心微调与停稳放竿判断
                const double v_sp_720 = tracker.speed() / s;
                const bool valid_lead_speed = prof.predictive_lead && (v_sp_720 >= 12.0) && (v_sp_720 <= 145.0);
                double pred_d_720 = nearby_d_720;
                if (valid_lead_speed) {
                    const auto [rlx, rly] = compute_lead_offset_720(det_elapsed + 0.12, 28.0);
                    pred_d_720 = std::hypot(
                        static_cast<double>(rbh.center.x) - (static_cast<double>(nearby->cx) + rlx * s),
                        static_cast<double>(rbh.center.y) - (static_cast<double>(nearby->cy) + rly * s)) / s;
                }
                const bool pseudo_speed = (v_sp_720 > 145.0);
                const bool dynamic_or_reloc =
                    pseudo_speed || (telem.verify2_relocates > 0) || (v037_nudges >= 1 && v_sp_720 >= 20.0);
                const double core_release_r_720 = (telem.verify2_relocates > 0)
                    ? eff_v037_release_max_dist_720
                    : (dynamic_or_reloc ? 36.0 : 18.0);
                const bool high_conf_solid_fast_release =
                    (v037_nudges >= 1 || remain_s < 0.85) &&
                    (rbh.state == BobberState::Hit) &&
                    is_verified_solid_reticle(rbh, d_body_720) &&
                    (!rbh.ai_used || rbh.ai_confidence >= 0.84) &&
                    (nearby_d_720 <= 46.0) &&
                    (drift_720 <= eff_v037_release_max_drift_720);
                const bool v040_ai_solid_lock =
                    (prof.strategy == CastStrategy::V040Adaptive ||
                     prof.strategy == CastStrategy::V037FastPrecise ||
                     prof.strategy == CastStrategy::AdaptiveFlick) &&
                    rbh.ai_used &&
                    (rbh.ai_label == ReticleClass::Solid) &&
                    (drift_720 <= eff_v037_release_max_drift_720) &&
                    ((rbh.ai_confidence >= 0.78 && nearby_d_720 <= 85.0) ||
                     (rbh.ai_confidence >= 0.68 && nearby_d_720 <= 62.0));
                const bool solid_core_ready =
                    high_conf_solid_fast_release ||
                    v040_ai_solid_lock ||
                    ((nearby_d_720 <= core_release_r_720) &&
                     (!valid_lead_speed || v_sp_720 < 18.0 || dynamic_or_reloc) &&
                     (!rbh.ai_used || rbh.ai_confidence >= 0.65));
                const double nudge_thresh_720 = (valid_lead_speed && v_sp_720 >= 18.0) ? 16.0 : 18.0;
                const double max_off_720 = (valid_lead_speed && v_sp_720 >= 18.0)
                    ? std::max(nearby_d_720, pred_d_720)
                    : nearby_d_720;
                const bool need_nudge = !solid_core_ready && (max_off_720 >= nudge_thresh_720);
                const int max_v037_nudges =
                    ((prof.strategy == CastStrategy::V040Adaptive && rbh.ai_used && rbh.ai_label == ReticleClass::Solid) ||
                     (rbh.ai_used && dynamic_or_reloc && nearby_d_720 <= eff_v037_release_max_dist_720)) ? 1 : 2;
                auto reject_or_reanchor_far_v037 = [&](bool update_intercept) {
                    ++v037_far_release_rejects;
                    if (remain_s <= 0.25 || v037_far_release_rejects >= 2) {
                        stale_abort = true;
                        return;
                    }
                    if (update_intercept) {
                        const auto [pfx, pfy] = tracker.predict_position(post_det_now, s);
                        ts.cur_fx = pfx;
                        ts.cur_fy = pfy;
                        const auto [pax, pay] = valid_lead_speed
                            ? tracker.predict_intercept(post_det_now, rbh.center, s, ts.intercept_reticle_speed_720)
                            : std::make_pair(pfx, pfy);
                        ts.aim_tx = std::clamp(pax, static_cast<double>(safe_x0), static_cast<double>(safe_x1));
                        ts.aim_ty = std::clamp(pay, static_cast<double>(safe_y0), static_cast<double>(safe_y1));
                    }
                    clear_in_flight();
                    last_sent_dx = 0.0;
                    last_sent_dy = 0.0;
                    v037_verify_cooldown_frames = 1;
                    relocated_target = true;
                };
                if (need_nudge && remain_s > 0.22) {
                    if (v037_nudges > 0 && drift_720 < 4.0 && v037_nudge_waits < 4 &&
                        !in_flight_moves.empty() &&
                        (post_det_now - in_flight_moves.back().ts) <= eff_v037_nudge_settle_s) {
                        ++v037_nudge_waits;
                        ctx.clock->sleep_s(0.035);
                        continue;
                    }
                    if (v037_nudges < max_v037_nudges) {
                        ++v037_nudges;
                        double target_cx = static_cast<double>(nearby->cx);
                        double target_cy = static_cast<double>(nearby->cy);
                        if (valid_lead_speed && v_sp_720 >= 18.0 && v_sp_720 <= 110.0) {
                            const auto [lx, ly] = compute_lead_offset_720(det_elapsed + 0.12, 16.0);
                            target_cx += lx * s;
                            target_cy += ly * s;
                        }
                        const double edge_dx_720 = (target_cx - static_cast<double>(rbh.center.x)) / s;
                        const double edge_dy_720 = (target_cy - static_cast<double>(rbh.center.y)) / s;
                        const double edge_dist_720 = std::hypot(edge_dx_720, edge_dy_720);
                        const double max_step_720 = verify_step_prof.max_step_720;
                        const double nudge_gain = verify_step_prof.nudge_gain;
                        const double step_frac = (edge_dist_720 > 1e-3)
                            ? std::min(nudge_gain, max_step_720 / edge_dist_720)
                            : nudge_gain;
                        if (try_commit_anti_windup_nudge(
                                edge_dx_720 * step_frac, edge_dy_720 * step_frac,
                                std::clamp(active_kx(), 0.75, 1.35),
                                std::clamp(active_ky(), 0.60, 1.35),
                                max_step_720, 1.5, ctx.clock->now_s())) {
                            ctx.clock->sleep_s(0.045);
                            continue;
                        }
                    } else if (nearby_d_720 > eff_v037_release_max_dist_720) {
                        const bool inflight_settled =
                            in_flight_moves.empty() ||
                            ((post_det_now - in_flight_moves.back().ts) >= eff_v037_nudge_settle_s);
                        if (((nearby_d_720 <= 70.0 && rbh.ai_confidence >= 0.80) ||
                             (telem.verify2_relocates >= 1 && nearby_d_720 <= 66.0 && rbh.ai_confidence >= 0.76)) &&
                            inflight_settled && drift_720 <= eff_v037_release_max_drift_720) {
                            verified_bobber = rbh.center;
                            verified_frame = std::move(rcap.value);
                            confirmed_hit = true;
                            break;
                        }
                        reject_or_reanchor_far_v037(/*update_intercept=*/true);
                        break;
                    }
                }
                const bool pending_nudge_inflight =
                    (v037_nudges > 0) && !in_flight_moves.empty() &&
                    ((post_det_now - in_flight_moves.back().ts) < eff_v037_nudge_settle_s);
                if ((pending_nudge_inflight || drift_720 > eff_v037_release_max_drift_720) &&
                    verify_pass < 3 && remain_s > 0.20) {
                    v037_solid_confirm_streak = 0;
                    ctx.clock->sleep_s(0.035);
                    continue;
                }
                // 实心亮圈松手稳定门：高速游动鱼 (|v|>80px/s) 或直达首跳后的首帧实线必须连续 2 帧确认实心亮圈未掉线再松手。
                ++v037_solid_confirm_streak;
                const bool need_two_frame_solid_confirm =
                    (v_sp_720 > 80.0) || (fast_jump_done && verify_pass == 0);
                if (need_two_frame_solid_confirm && v037_solid_confirm_streak < 2 &&
                    verify_pass < 3 && remain_s > 0.20) {
                    ctx.clock->sleep_s(0.035);
                    continue;
                }
                if (nearby_d_720 > eff_v037_release_max_dist_720) {
                    if ((v040_ai_solid_lock ||
                         (v037_nudges >= 2 && nearby_d_720 <= 70.0 && rbh.ai_confidence >= 0.80)) &&
                        !pending_nudge_inflight && drift_720 <= eff_v037_release_max_drift_720) {
                        verified_bobber = rbh.center;
                        verified_frame = std::move(rcap.value);
                        confirmed_hit = true;
                        break;
                    }
                    reject_or_reanchor_far_v037(/*update_intercept=*/false);
                    break;
                }
                verified_bobber = rbh.center;
                verified_frame = std::move(rcap.value);
                confirmed_hit = true;
                break;
            }

            if (!use_v037_verify2) {
                if (relocated != nullptr) {
                    v037_occluded_reject_streak = 0;
                    apply_relocated_fish(ts, *relocated, rnow, /*allow_predictive_lead=*/true);
                    last_sent_dx = 0.0;
                    last_sent_dy = 0.0;
                    recheck_center_nudge_count = 0;
                    relocated_target = true;
                    detail::emit_info(ctx, "落点复核发现鱼影已游离至 " +
                                               std::to_string(static_cast<int>(std::lround(relocated_d_720))) +
                                               "px，保持按竿原地重锚重瞄");
                    break;
                }
                const bool obs_fresh = ever_saw_real_fish && ((rnow - last_real_fish_obs_t) <= 3.0);
                if (drift_720 <= kCastRecheckDrift720 && obs_fresh) {
                    verified_bobber = rbh.center;
                    verified_frame = std::move(rcap.value);
                    confirmed_hit = true;
                    detail::emit_info(ctx, "落点复核白圈遮挡鱼影（drift=" +
                                               std::to_string(static_cast<int>(std::lround(drift_720))) +
                                               "px），确认豁免松手抛竿");
                    break;
                }
                if (strict_hit && !obs_fresh) {
                    stale_abort = true;
                    detail::emit_info(ctx, "落点复核期间鱼影缺失超过 3 秒，放弃本次陈旧亮圈并取消抛竿");
                    break;
                }
                last_sent_dx = 0.0;
                last_sent_dy = 0.0;
                break;
            }

            // v037 亮圈遮挡鱼影豁免 / 重锚 / 死锁冷却判定
            const double d_solid_to_pred_720 =
                std::hypot(static_cast<double>(rbh.center.x) - r_pred_fx,
                           static_cast<double>(rbh.center.y) - r_pred_fy) / s;
            const bool pre_cast_occluded_fresh =
                !eff_v037_require_real_fish && !ever_saw_real_fish && ((rnow - started) <= 2.4) &&
                (d_solid_to_pred_720 <= eff_v037_occluded_max_dist_720);
            const bool locked_real_fish_occluded =
                ever_saw_real_fish && ((rnow - last_real_fish_obs_t) <= 1.8) &&
                (d_solid_to_pred_720 <= eff_v037_occluded_max_dist_720);
            const bool obs_fresh =
                (ever_saw_real_fish && ((rnow - last_real_fish_obs_t) <= 2.2) &&
                 (d_solid_to_pred_720 <= eff_v037_occluded_max_dist_720)) ||
                pre_cast_occluded_fresh;
            const bool obs_truly_stale =
                ever_saw_real_fish ? ((rnow - last_real_fish_obs_t) > 2.6) : ((rnow - started) > 2.4);
            const bool inflight_done =
                in_flight_moves.empty() || ((rnow - in_flight_moves.back().ts) >= eff_v037_nudge_settle_s);
            const bool stable_occluded =
                inflight_done && obs_fresh && (drift_720 <= eff_v037_release_max_drift_720);
            const double strong_ai_solid_conf =
                (prof.strategy == CastStrategy::V040Adaptive) ? 0.72 : 0.80;
            const bool strong_ai_solid =
                rbh.ai_used && is_verified_solid_reticle(rbh, d_body_720) &&
                (rbh.ai_label == ReticleClass::Solid && rbh.ai_confidence >= strong_ai_solid_conf);
            const bool allow_occluded_release =
                (relocated == nullptr)
                    ? stable_occluded
                    : (inflight_done && locked_real_fish_occluded &&
                       (drift_720 <= eff_v037_release_max_drift_720) && strong_ai_solid);
            if (allow_occluded_release) {
                verified_bobber = rbh.center;
                verified_frame = std::move(rcap.value);
                confirmed_hit = true;
                break;
            }
            if (relocated != nullptr) {
                const bool solid_locked_on_school =
                    rbh.state == BobberState::Hit && is_verified_solid_reticle(rbh, d_body_720) &&
                    (!rbh.ai_used || rbh.ai_confidence >= 0.82) &&
                    (d_solid_to_pred_720 <= 62.0) &&
                    (drift_720 <= eff_v037_release_max_drift_720) &&
                    (telem.verify2_relocates >= 1 ||
                     (ever_saw_real_fish && ((rnow - last_real_fish_obs_t) <= 1.8)));
                if (solid_locked_on_school) {
                    verified_bobber = rbh.center;
                    verified_frame = std::move(rcap.value);
                    confirmed_hit = true;
                    break;
                }
                v037_occluded_reject_streak = 0;
                apply_relocated_fish(ts, *relocated, rnow, /*allow_predictive_lead=*/true);
                last_sent_dx = 0.0;
                last_sent_dy = 0.0;
                if (relocated_d_720 > 90.0 && v037_jump_resets < 1) {
                    ++v037_jump_resets;
                    fast_jump_done = false;
                    clear_in_flight();
                }
                relocated_target = true;
                break;
            }
            if (strict_hit && obs_truly_stale) {
                stale_abort = true;
                break;
            }
            if (verify_pass == 0 && drift_720 <= eff_v037_release_max_drift_720 * 1.5 && obs_fresh) {
                ctx.clock->sleep_s(0.035);
                continue;
            }
            ++v037_occluded_reject_streak;
            if ((v037_occluded_reject_streak >= 2) && !obs_truly_stale && (rbh.ai_confidence >= 0.85) &&
                (d_solid_to_pred_720 <= 68.0) && inflight_done &&
                (drift_720 <= eff_v037_release_max_drift_720)) {
                verified_bobber = rbh.center;
                verified_frame = std::move(rcap.value);
                confirmed_hit = true;
                break;
            }
            if (v037_occluded_reject_streak >= 2) {
                v037_verify_cooldown_frames = 3;
            }
            last_sent_dx = 0.0;
            last_sent_dy = 0.0;
            break;
        }

        telem.verify2_ms += std::max(0.0, (ctx.clock->now_s() - v2_t0) * 1000.0);
        telem.verify2_nudges += v037_nudges;
        if (relocated_target) {
            ++telem.verify2_relocates;
        }
        if (capture_aborted || stale_abort) {
            return AimFlow::BreakLoop;
        }
        if (confirmed_hit) {
            res = finish_hit_cast(verified_bobber, std::move(verified_frame), /*already_verified=*/true);
            return AimFlow::ReturnOutcome;
        }
        hit_confirm_streak = 0;
        hit_refine_started_s = -1.0;
        hit_refine_ticks = 0;
        if (!relocated_target) {
            ctx.clock->sleep_s(use_v037_verify2 ? eff_loop_sleep_s : 0.05);
            return AimFlow::ContinueTick;
        }
        return AimFlow::NextStep;
    }

    // 非 verify2 模式：实线偏心收心 + 精调放行路径
    const bool solid_occluding_fish = ever_saw_real_fish && should_exempt_solid_occlusion(
        bh.ai_used, p_solid_now, d_body_720, now - last_real_fish_obs_t, fish_miss_ticks);
    const bool stale_fish_obs =
        has_live_fish_fn && !solid_occluding_fish &&
        ((!ever_saw_real_fish && fish_miss_ticks >= 2) ||
         (fish_miss_ticks >= 6) || ((now - last_real_fish_obs_t) > 2.2));
    const bool mirage_far_empty =
        (has_live_fish_fn && (fish_miss_ticks >= 4) && (d_body_720 > 130.0)) || stale_fish_obs;
    if (!mirage_far_empty) {
        lost_hit_recover_tries = 0;
        if (solid_center_nudges < prof.max_solid_center_nudges && bh.ai_used &&
            reticle_aim_calib().total_samples() >= 2) {
            const double edge_dx = (ts.cur_fx - bh.center.x) / s;
            const double edge_dy = (ts.cur_fy - bh.center.y) / s;
            const double edge_dist = std::hypot(edge_dx, edge_dy);
            if (edge_dist > prof.solid_nudge_min_edge_720 && edge_dist <= prof.solid_nudge_max_edge_720) {
                ++solid_center_nudges;
                const double frac =
                    std::min(prof.solid_nudge_cap_px_720, edge_dist * prof.solid_nudge_frac) / edge_dist;
                if (try_commit_anti_windup_nudge(
                        edge_dx * frac, edge_dy * frac,
                        std::max(1.0, reticle_aim_calib().live_kx()),
                        std::max(1.0, reticle_aim_calib().live_ky()),
                        prof.solid_nudge_max_stick_step, 2.0, now)) {
                    detail::emit_info(ctx, "抛竿圈已实线但偏心 " +
                                               std::to_string(static_cast<int>(std::lround(edge_dist))) +
                                               "px，向鱼心滑动收心一次");
                    ctx.clock->sleep_s(prof.solid_nudge_sleep_s);
                    return AimFlow::ContinueTick;
                }
            }
        }
        if (d_center_720 <= 48.0 &&
            (best_hit_t < 0.0 || (now - best_hit_t) > 0.80 || d_center_720 <= best_hit_d + 2.0)) {
            best_hit_sx = stick_x;
            best_hit_sy = stick_y;
            best_hit_d = d_center_720;
            best_hit_t = now;
        }
    }
    if (strict_hit && stale_fish_obs && (now - last_real_fish_obs_t) > 3.0) {
        detail::emit_info(ctx, "瞄准期间鱼影持续缺失超过 3 秒，放弃本次陈旧亮圈并取消抛竿");
        return AimFlow::BreakLoop;
    }
    if (hit_refine_started_s < 0.0) {
        hit_refine_started_s = now;
        hit_refine_ticks = 0;
    }
    ++hit_refine_ticks;
    const double hit_refine_elapsed = now - hit_refine_started_s;
    const bool centered_now = (d_center_720 <= centered_hit_dist_720);
    const bool refined_close_enough =
        (d_center_720 <= refine_fallback_dist_720) &&
        (hit_refine_elapsed >= hit_refine_budget_s && hit_refine_ticks >= 3);
    const bool high_conf_solid =
        (p_solid_now >= 0.80) || (bh.ai_label == ReticleClass::Solid && bh.ai_confidence >= 0.82);
    const bool close_enough_for_ai_solid =
        !prof.require_ai_solid_dist_gate ||
        (d_body_720 <= (high_conf_solid ? 96.0 : 64.0)) || solid_occluding_fish ||
        (hit_refine_ticks >= 4 && d_body_720 <= 96.0);
    const bool ai_solid_confirmed =
        bh.ai_used && ts.reticle_solid_verified && close_enough_for_ai_solid &&
        (!has_live_fish_fn || fish_miss_ticks <= 2 || solid_occluding_fish) &&
        (p_solid_now >= 0.78 || (bh.ai_label == ReticleClass::Solid && bh.ai_confidence >= 0.80));

    if (!mirage_far_empty && ts.reticle_solid_verified &&
        (ai_solid_confirmed || centered_now || refined_close_enough)) {
        if (ai_solid_confirmed || ++hit_confirm_streak >= 2) {
            if (bh.ai_used) {
                detail::emit_info(ctx, "抛竿圈居中锁定鱼身 [reticle_cls=" +
                                           std::string(reticle_class_to_string(bh.ai_label)) +
                                           " solid=" + std::to_string(static_cast<int>(std::lround(p_solid_now * 100.0))) +
                                           "% dist=" + std::to_string(static_cast<int>(std::lround(d_body_720))) +
                                           "px ellip=" + std::to_string(static_cast<int>(std::lround(d_center_720))) +
                                           "px pos=(" + std::to_string(bh.center.x) + "," + std::to_string(bh.center.y) +
                                           ") body=(" + std::to_string(res.final_fish.x) + "," + std::to_string(res.final_fish.y) +
                                           ")]，松手抛竿");
            } else {
                detail::emit_info(ctx, "抛竿圈居中连续 2 帧视觉确认实线命中（dist=" +
                                           std::to_string(static_cast<int>(std::lround(d_body_720))) +
                                           "px），松手抛竿");
            }
            res = finish_hit_cast(bh.center, std::move(ts.frame));
            return AimFlow::ReturnOutcome;
        }
        last_sent_dx = 0.0;
        last_sent_dy = 0.0;
        ctx.clock->sleep_s(0.05);
        return AimFlow::ContinueTick;
    }
    hit_confirm_streak = 0;
    return AimFlow::NextStep;
}

} // namespace petit::aim_internal
