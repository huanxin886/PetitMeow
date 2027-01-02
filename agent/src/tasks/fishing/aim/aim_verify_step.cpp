#include "aim_session.hpp"

#include <algorithm>
#include <cmath>
#include <string>
#include <utility>
#include <vector>

namespace petit::aim_internal {

AimFlow AimSession::run_hit_verify_step(AimTickState& ts) {
    const BobberHit& bh = ts.bh;
    const double now = ts.now;
    const double d_body_720 = ts.d_body_720;

    if (bh.state != BobberState::Hit || !ts.reticle_solid_verified) {
        hit_confirm_streak = 0;
        hit_refine_started_s = -1.0;
        hit_refine_ticks = 0;
        return AimFlow::NextStep;
    }

    if (telem.first_hit_ms < 0.0) {
        telem.first_hit_ms = std::max(0.0, (ctx.clock->now_s() - telem.aim_started_s) * 1000.0);
    }
    direct_pending = false;

    const bool use_classic_verify2 = prof.verify_fish_before_release && static_cast<bool>(live_fish_detect_fn);
    const bool use_v037_verify2 = !use_classic_verify2 && prof.fast_damped_first_jump &&
                                  static_cast<bool>(live_fish_detect_fn);

    if (use_classic_verify2 || use_v037_verify2) {
        if (use_v037_verify2 && v037_verify_cooldown_frames > 0) {
            const double outer_signed_dy_720 =
                static_cast<double>(bh.center.y - res.final_fish.y) / s;
            if (!should_bypass_v037_verify_cooldown(
                    bh.ai_used, bh.ai_label == ReticleClass::Solid, bh.ai_confidence,
                    d_body_720, outer_signed_dy_720, hot.solid_zero_nudge_max_dy_720)) {
                return AimFlow::NextStep;
            }
            v037_verify_cooldown_frames = 0;
        }
        const double v2_t0 = ctx.clock->now_s();
        const int verify_max_passes = use_v037_verify2 ? std::clamp(hot.verify_max_passes, 4, 10) : 2;
        bool confirmed_hit = false;
        bool relocated_target = false;
        bool stale_abort = false;
        bool nudge_edge_saturated = false;
        std::optional<Point> first_nudge_bobber;
        int v037_nudges = 0;
        int v037_nudge_waits = 0;
        const bool outer_inflight_settled =
            in_flight_moves.empty() || ((now - in_flight_moves.back().ts) >= eff_v037_nudge_settle_s);
        const double outer_d_body_720 =
            std::hypot(static_cast<double>(bh.center.x) - ts.cur_fx,
                       static_cast<double>(bh.center.y) - ts.cur_fy) / s;
        const bool seed_outer_solid_frame1 =
            use_v037_verify2 && hot.allow_outer_solid_frame1_seed && outer_inflight_settled &&
            (bh.state == BobberState::Hit) && is_verified_solid_reticle(bh, d_body_720) &&
            (!bh.ai_used || (bh.ai_label == ReticleClass::Solid && bh.ai_confidence >= 0.80)) &&
            (outer_d_body_720 <= hot.solid_zero_nudge_max_dist_720);
        int v037_solid_confirm_streak = seed_outer_solid_frame1 ? 1 : 0;
        const double solid_confirm_sleep_s = std::clamp(hot.solid_confirm_sleep_ms * 0.001, 0.034, 0.080);
        Image verified_frame;
        Point verified_bobber = bh.center;
        Point anchor_bobber = bh.center;

        for (int verify_pass = 0; verify_pass < verify_max_passes && !ctx.should_stop(); ++verify_pass) {
            ++telem.verify2_passes;
            // 外层已稳停高置信实线直接计第 1 帧时，仅补齐距外层帧剩余的渲染帧间隔（~8-14ms），
            // 确保第 2 帧实测为独立 30 FPS 渲染帧而非同帧被清零重跑整轮检测。
            if (verify_pass == 0 && seed_outer_solid_frame1 && !ctx.should_stop()) {
                const double elapsed_since_outer = ctx.clock->now_s() - now;
                if (elapsed_since_outer < solid_confirm_sleep_s) {
                    ctx.clock->sleep_s(solid_confirm_sleep_s - elapsed_since_outer);
                }
                if (ctx.should_stop()) {
                    break;
                }
            }
            auto rcap = capture_aim_frame();
            if (!rcap.ok()) {
                capture_aborted = true;
                break;
            }
            const ImageView rfv = rcap.value.view();
            // 嵌套绑定复核帧感知缓存，不触碰外层 ts.fp_scope 持有的 aim_fp，离拍自动恢复外层帧上下文。
            perception::FramePerception verify_fp;
            verify_fp.reset_for_frame(rfv, ++aim_frame_seq);
            perception::onnx::ScopedFramePerception verify_scope(verify_fp, /*detach_on_exit=*/true);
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
                    const double d_reloc_prev_720 = std::hypot(
                        static_cast<double>(scan.relocated->cx - res.final_fish.x),
                        static_cast<double>(scan.relocated->cy - res.final_fish.y)) / s;
                    const bool ll_reloc_ok =
                        !guard_lower_left || (d_reloc_prev_720 <= kCoastalLowerLeftHitRadius720);
                    if (ll_reloc_ok && (!use_v037_verify2 || d_reloc_prev_720 <= 85.0 || v037_jump_resets < 1)) {
                        apply_relocated_fish(ts, *scan.relocated, rnow, use_v037_verify2, use_v037_verify2);
                        if (use_v037_verify2 && scan.relocated_d_720 > kVerifyRelocFastJumpMinDist720 && v037_jump_resets < 1) {
                            ++v037_jump_resets;
                            fast_jump_done = false;
                            fast_jump_ts = -1.0;
                            fast_jump_was_clipped = false;
                            clear_in_flight();
                        } else if (!use_v037_verify2) {
                            recheck_center_nudge_count = 0;
                        }
                        relocated_target = true;
                    }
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
            if (use_v037_verify2) {
                // 同步记录 v037 实线安全摇杆位，若后续收心微调意外拖红可直接一键回拉救鱼。
                best_hit_sx = stick_x;
                best_hit_sy = stick_y;
                best_hit_t = rnow;
            }

            const auto [r_pred_fx, r_pred_fy] = prof.predictive_lead
                ? tracker.predict_position(rnow, s)
                : std::make_pair(ts.cur_fx, ts.cur_fy);

            // 实线安全门禁：统一走检鱼距离校验 + 跨帧 2 帧实线确认，禁止 verify_pass==0 跳过检鱼直抛。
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
            double relocated_d_720 = scan.relocated_d_720;
            if (guard_lower_left) {
                // #47 海岸左下护栏：严禁把距原锁目标或浮标 > 95px 的邻鱼当成 nearby/relocated 放竿或跳锁。
                if (nearby != nullptr) {
                    const double d_nearby_to_locked_720 = std::hypot(
                        static_cast<double>(nearby->cx - res.final_fish.x),
                        static_cast<double>(nearby->cy - res.final_fish.y)) / s;
                    if (!coastal_lower_left_hit_allowed(guard_lower_left, nearby_d_720, lower_left_lost_frames) ||
                        d_nearby_to_locked_720 > kCoastalLowerLeftHitRadius720) {
                        nearby = nullptr;
                    }
                }
                if (relocated != nullptr) {
                    const double d_reloc_to_locked_720 = std::hypot(
                        static_cast<double>(relocated->cx - res.final_fish.x),
                        static_cast<double>(relocated->cy - res.final_fish.y)) / s;
                    if (d_reloc_to_locked_720 > kCoastalLowerLeftHitRadius720) {
                        relocated = nullptr;
                    }
                }
            }

            const bool v037_origin_fresh =
                origin_guard.has_anchor() &&
                (ever_saw_real_fish ? ((rnow - last_real_fish_obs_t) <= kAimR24SolidOriginFreshS)
                                    : ((rnow - started) <= kAimR24SolidOriginFreshS));
            const double d_bob_to_pred_v037_720 =
                std::hypot(static_cast<double>(rbh.center.x) - r_pred_fx,
                           static_cast<double>(rbh.center.y) - r_pred_fy) / s;
            const double d_bob_to_origin_v037_720 = origin_guard.dist_720(rbh.center, s);
            const double d_solid_anchor_720 = compute_solid_anchor_dist_720(
                d_bob_to_pred_v037_720, d_bob_to_origin_v037_720, v037_origin_fresh);
            const bool solid_protected_on_origin = should_protect_solid_on_origin(AimSolidOriginProtectInput{
                /*is_hit_state=*/rbh.state == BobberState::Hit,
                /*is_verified_solid=*/is_verified_solid_reticle(rbh, d_body_720),
                /*ai_used=*/rbh.ai_used,
                /*ai_confidence=*/rbh.ai_confidence,
                /*drift_720=*/drift_720,
                /*max_drift_720=*/eff_v037_release_max_drift_720,
                /*d_solid_anchor_720=*/d_solid_anchor_720,
                /*origin_fresh=*/v037_origin_fresh,
            });
            // 仅浮漂死心贴原锚 (<=22px) 或现鱼远于圈缘 (>75px) 时防邻鱼覆写，防单鱼缩放平移误抹 nearby。
            if (use_v037_verify2 && nearby != nullptr &&
                (d_bob_to_origin_v037_720 <= 22.0 || nearby_d_720 > 75.0) &&
                should_block_relocate_overwrite(AimRelocateGuardInput{
                    /*is_hit_state=*/rbh.state == BobberState::Hit,
                    /*ai_confidence=*/rbh.ai_confidence,
                    /*d_bob_to_origin_720=*/d_bob_to_origin_v037_720,
                    /*d_relocated_to_origin_720=*/origin_guard.dist_720(Point{nearby->cx, nearby->cy}, s),
                    /*origin_fresh=*/v037_origin_fresh,
                })) {
                if (relocated == nullptr) {
                    relocated = nearby;
                    relocated_d_720 = nearby_d_720;
                }
                nearby = nullptr;
            }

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
                origin_guard.try_follow(res.final_fish, s);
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
                    if (!coastal_lower_left_allow_center_nudge(guard_lower_left, lower_left_lost_frames)) {
                        do_center_nudge = false;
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
                    if (!coastal_lower_left_hit_allowed(guard_lower_left, nearby_d_720, lower_left_lost_frames)) {
                        last_sent_dx = 0.0;
                        last_sent_dy = 0.0;
                        break;
                    }
                    verified_bobber = rbh.center;
                    verified_frame = std::move(rcap.value);
                    confirmed_hit = true;
                    break;
                }

                // v037/v040 实心命中收心微调、顶边上限门控（严守 !nudge_edge_saturated）与 2 帧实线确认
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
                const bool below_dy_ok = (static_cast<double>(rbh.center.y - nearby->cy) / s) <= hot.solid_zero_nudge_max_dy_720;
                const bool high_conf_solid_fast_release =
                    (v037_nudges >= 1 || remain_s < 0.85) && (nudge_edge_saturated || remain_s < 0.65 || below_dy_ok) &&
                    (rbh.state == BobberState::Hit) && is_verified_solid_reticle(rbh, d_body_720) &&
                    (!rbh.ai_used || rbh.ai_confidence >= 0.84) && (nearby_d_720 <= hot.solid_zero_nudge_max_dist_720) &&
                    (drift_720 <= eff_v037_release_max_drift_720);
                const double nearby_dy_720 = std::abs(static_cast<double>(rbh.center.y - nearby->cy)) / s;
                const bool inner_shore_edge_solid =
                    rbh.ai_used && is_verified_solid_reticle(rbh, d_body_720) &&
                    (rbh.ai_label == ReticleClass::Solid) && (rbh.ai_confidence >= 0.92) &&
                    (nearby_dy_720 <= 42.0) &&
                    is_inner_shore_near_feet(rbh.center, Point{nearby->cx, nearby->cy}, nearby_d_720);
                const double edge_sat_max_dist = resolve_edge_saturated_solid_max_dist_720(
                    hot.solid_edge_saturated_max_dist_720, rbh.ai_confidence, nearby_dy_720);
                const double edge_sat_req_conf =
                    (nearby_d_720 > 62.0) ? 0.95 : ((nearby_d_720 > 52.0) ? 0.85 : 0.82);
                const bool edge_sat_solid_geom_ok =
                    (prof.strategy == CastStrategy::V040Adaptive ||
                     prof.strategy == CastStrategy::V037FastPrecise ||
                     prof.strategy == CastStrategy::AdaptiveFlick) &&
                    rbh.ai_used && is_verified_solid_reticle(rbh, d_body_720) &&
                    (rbh.ai_label == ReticleClass::Solid) &&
                    (((rbh.ai_confidence >= edge_sat_req_conf) && (nearby_d_720 <= edge_sat_max_dist)) ||
                     inner_shore_edge_solid);
                // 物理顶边饱和检测：已微调但浮漂总位移 <4px 标记边沿饱和，且首微调未动前禁借 origin 抢跑。
                const double total_nudge_move_720 = first_nudge_bobber.has_value()
                    ? (std::hypot(static_cast<double>(rbh.center.x - first_nudge_bobber->x),
                                  static_cast<double>(rbh.center.y - first_nudge_bobber->y)) / s)
                    : 1e9;
                const bool nudge_settled_for_sat =
                    in_flight_moves.empty() ||
                    ((post_det_now - in_flight_moves.back().ts) >= eff_v037_nudge_settle_s);
                if (!nudge_edge_saturated && first_nudge_bobber.has_value() && drift_720 < 2.0 &&
                    total_nudge_move_720 < 4.0 && nudge_settled_for_sat &&
                    (v037_nudges >= 2 || (v037_nudges >= 1 &&
                     (is_stick_pinned_at_drag_edge() || std::hypot(stick_x, stick_y) >= max_stick_radius_720 * 0.85)))) {
                    nudge_edge_saturated = true;
                }
                const bool nudge_unmoved_guard =
                    (v037_nudges >= 1) && first_nudge_bobber.has_value() && (total_nudge_move_720 < 4.0);
                // 当同帧已亲眼检出真实 nearby 鱼影时，origin 保护不得覆盖超宽距离或大纵向偏差（防切鱼伪速度误放空竿）。
                const bool visible_origin_geom_ok =
                    (nearby_d_720 <= hot.solid_wide_max_dist_720) && (nearby_dy_720 <= 36.0);
                const bool zero_nudge_dy_ok = (nearby_dy_720 <= hot.solid_zero_nudge_max_dy_720);
                // 真实高速游动鱼（55..145px/s，避开静态鱼单帧 YOLO 框微抖 >145px/s 伪速度）在零微调直放前同时校验预测落点距，
                // 避免在游离鱼尾后方放空钩浪费 9.7s 等咬超时，同时防止伪速度误阻放竿拖红。
                const double zero_nudge_check_d =
                    should_apply_zero_nudge_lead_check(valid_lead_speed, v_sp_720)
                        ? std::max(nearby_d_720, pred_d_720)
                        : nearby_d_720;
                const bool full_wide_lock_ready = (v037_nudges >= 2 || nudge_edge_saturated || remain_s < 0.65);
                const bool stick_pegged_or_sat =
                    nudge_edge_saturated || is_stick_pinned_at_drag_edge() ||
                    (std::hypot(stick_x, stick_y) >= max_stick_radius_720 * 0.85);
                const bool full_wide_below_dy_ok =
                    should_allow_full_wide_solid_below_dy(below_dy_ok, nudge_edge_saturated, remain_s);
                const bool v040_ai_solid_lock =
                    (prof.strategy == CastStrategy::V040Adaptive ||
                     prof.strategy == CastStrategy::V037FastPrecise ||
                     prof.strategy == CastStrategy::AdaptiveFlick) &&
                    rbh.ai_used && is_verified_solid_reticle(rbh, d_body_720) &&
                    (rbh.ai_label == ReticleClass::Solid) &&
                    (drift_720 <= eff_v037_release_max_drift_720) &&
                    (full_wide_lock_ready
                         ? ((full_wide_below_dy_ok &&
                             ((!nudge_edge_saturated && rbh.ai_confidence >= 0.82 && nearby_d_720 <= hot.solid_wide_max_dist_720) ||
                              (!nudge_edge_saturated && rbh.ai_confidence >= 0.72 && nearby_d_720 <= hot.solid_one_nudge_max_dist_720) ||
                              (rbh.ai_confidence >= 0.60 && nearby_d_720 <= 35.0) ||
                              (rbh.ai_confidence >= hot.solid_dead_center_min_conf && nearby_d_720 <= 18.0) ||
                              (!nudge_edge_saturated && !nudge_unmoved_guard && visible_origin_geom_ok && solid_protected_on_origin))) ||
                            inner_shore_edge_solid ||
                            (stick_pegged_or_sat && edge_sat_solid_geom_ok))
                         : (v037_nudges >= 1
                                ? (below_dy_ok && ((!nudge_edge_saturated && rbh.ai_confidence >= 0.82 && nearby_d_720 <= hot.solid_one_nudge_max_dist_720) ||
                                    (rbh.ai_confidence >= 0.72 && nearby_d_720 <= std::min(44.0, hot.solid_one_nudge_max_dist_720)) ||
                                    (rbh.ai_confidence >= 0.60 && nearby_d_720 <= std::min(35.0, hot.solid_one_nudge_max_dist_720)) ||
                                    (rbh.ai_confidence >= hot.solid_dead_center_min_conf && nearby_d_720 <= 18.0) ||
                                    (!nudge_edge_saturated && !nudge_unmoved_guard && visible_origin_geom_ok && solid_protected_on_origin)))
                                : ((rbh.ai_confidence >= 0.80 && zero_nudge_check_d <= hot.solid_zero_nudge_max_dist_720 && zero_nudge_dy_ok) ||
                                   should_fast_release_ultra_solid_zero_nudge(
                                       rbh.ai_confidence, zero_nudge_check_d,
                                       static_cast<double>(rbh.center.y - nearby->cy) / s,
                                       hot.solid_zero_nudge_max_dist_720, hot.solid_zero_nudge_max_dy_720) ||
                                   (rbh.ai_confidence >= 0.65 && zero_nudge_check_d <= hot.solid_zero_nudge_low_conf_dist_720 && zero_nudge_dy_ok) ||
                                   (rbh.ai_confidence >= hot.solid_dead_center_min_conf && nearby_d_720 <= 18.0))));
                const bool solid_core_ready =
                    high_conf_solid_fast_release ||
                    v040_ai_solid_lock ||
                    (rbh.ai_used && is_verified_solid_reticle(rbh, d_body_720) &&
                     rbh.ai_label == ReticleClass::Solid && rbh.ai_confidence >= 0.85 &&
                     nearby_d_720 <= std::min(32.0, hot.solid_zero_nudge_max_dist_720) &&
                     ((v037_nudges >= 1 && below_dy_ok) || zero_nudge_dy_ok)) ||
                    ((nearby_d_720 <= core_release_r_720) &&
                     (nudge_edge_saturated || remain_s < 0.65 || (v037_nudges >= 1 ? below_dy_ok : zero_nudge_dy_ok)) &&
                     (!valid_lead_speed || v_sp_720 < 18.0 || dynamic_or_reloc) && (!rbh.ai_used || rbh.ai_confidence >= 0.65));
                const double nudge_thresh_720 = (valid_lead_speed && v_sp_720 >= 18.0) ? 16.0 : 18.0;
                const double max_off_720 = (valid_lead_speed && v_sp_720 >= 18.0)
                    ? std::max(nearby_d_720, pred_d_720)
                    : nearby_d_720;
                const bool need_nudge =
                    coastal_lower_left_allow_center_nudge(guard_lower_left, lower_left_lost_frames) &&
                    !solid_core_ready && (max_off_720 >= nudge_thresh_720);
                const int max_v037_nudges =
                    (nearby_d_720 > eff_v037_release_max_dist_720 || !below_dy_ok)
                        ? 2
                        : (((prof.strategy == CastStrategy::V040Adaptive && rbh.ai_used && rbh.ai_label == ReticleClass::Solid) ||
                            (rbh.ai_used && dynamic_or_reloc && nearby_d_720 <= eff_v037_release_max_dist_720)) ? 1 : 2);

                auto reject_or_reanchor_far_v037 = [&](bool update_intercept, bool sat_edge) {
                    ++v037_far_release_rejects;
                    if (should_abort_verify2_far_release(v037_far_release_rejects, sat_edge, remain_s)) {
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
                        // 放宽实测 kx/ky 钳制区间 [0.65,2.40]/[0.55,2.40]，避免 kx=1.75–1.93 被硬压至 1.35 致收心微调过冲反复横跳。
                        const double kx = std::clamp(active_kx(), 0.65, 2.40);
                        const double ky = std::clamp(active_ky(), 0.55, 2.40);
                        const AntiWindupStickStep aw = compute_reticle_anti_windup_step(
                            stick_x, stick_y, edge_dx_720 * step_frac, edge_dy_720 * step_frac,
                            1.0 / kx, 1.0 / ky, max_step_720, max_stick_radius_720);
                        const int nax = std::clamp(static_cast<int>(std::lround(cast_pt.x + aw.next_sx * s)), drag_x0, drag_x1);
                        const int nay = std::clamp(static_cast<int>(std::lround(cast_pt.y + aw.next_sy * s)), drag_y0, drag_y1);
                        const double actual_delta_720 =
                            std::hypot(static_cast<double>(nax - cur_ax), static_cast<double>(nay - cur_ay)) / s;
                        if (std::hypot(aw.delta_sx, aw.delta_sy) >= 1.5 && actual_delta_720 >= 1.5) {
                            if (!first_nudge_bobber.has_value()) {
                                first_nudge_bobber = rbh.center;
                            }
                            if (commit_stick_move(nax, nay, ctx.clock->now_s())) {
                                ++v037_nudges;
                                ctx.clock->sleep_s(0.045);
                                continue;
                            }
                            v037_solid_confirm_streak = 0;
                            break;
                        }
                        // 摇杆已顶死物理边界无法再向鱼心推进：标记边沿饱和而不污染 v037_nudges 计数。
                        nudge_edge_saturated = true;
                        const bool edge_solid_ok = edge_sat_solid_geom_ok && (drift_720 <= eff_v037_release_max_drift_720);
                        if (!edge_solid_ok && edge_sat_solid_geom_ok &&
                            should_wait_verify2_edge_solid_settle(
                                drift_720, eff_v037_release_max_drift_720,
                                verify_pass, verify_max_passes, remain_s, v037_nudge_waits)) {
                            ++v037_nudge_waits;
                            v037_solid_confirm_streak = 0;
                            ctx.clock->sleep_s(0.035);
                            continue;
                        }
                        if (!edge_solid_ok && nearby_d_720 > eff_v037_release_max_dist_720) {
                            reject_or_reanchor_far_v037(/*update_intercept=*/true, /*sat_edge=*/true);
                            break;
                        }
                    } else if (nearby_d_720 > eff_v037_release_max_dist_720) {
                        const bool inflight_settled =
                            in_flight_moves.empty() ||
                            ((post_det_now - in_flight_moves.back().ts) >= eff_v037_nudge_settle_s);
                        if (should_wait_verify2_nudge_settle(
                                v037_nudges, inflight_settled, drift_720,
                                eff_v037_release_max_drift_720, verify_pass,
                                verify_max_passes, remain_s, v037_nudge_waits)) {
                            ++v037_nudge_waits;
                            v037_solid_confirm_streak = 0;
                            ctx.clock->sleep_s(0.035);
                            continue;
                        }
                        if (!nudge_edge_saturated &&
                            ((nearby_d_720 <= hot.solid_wide_max_dist_720 && rbh.ai_confidence >= 0.80) ||
                             (telem.verify2_relocates >= 1 && nearby_d_720 <= 66.0 && rbh.ai_confidence >= 0.76)) &&
                            inflight_settled && drift_720 <= eff_v037_release_max_drift_720) {
                            verified_bobber = rbh.center;
                            verified_frame = std::move(rcap.value);
                            confirmed_hit = true;
                            break;
                        }
                        reject_or_reanchor_far_v037(/*update_intercept=*/true, nudge_edge_saturated);
                        break;
                    }
                }

                const bool pending_nudge_inflight =
                    (v037_nudges > 0) && !in_flight_moves.empty() &&
                    ((post_det_now - in_flight_moves.back().ts) < eff_v037_nudge_settle_s);
                if ((pending_nudge_inflight || drift_720 > eff_v037_release_max_drift_720) &&
                    verify_pass < (verify_max_passes - 1) && remain_s > 0.20) {
                    v037_solid_confirm_streak = 0;
                    ctx.clock->sleep_s(0.035);
                    continue;
                }
                // 跨渲染帧 2 帧实线确认：外层种子仅在跨帧达标、零微调、低漂移、核心距内且高置信 Solid 时沿用。
                if (verify_pass == 0 && seed_outer_solid_frame1 && v037_solid_confirm_streak == 1 &&
                    ((rnow - now) < solid_confirm_sleep_s ||
                     v037_nudges > 0 || drift_720 > 12.0 ||
                     nearby_d_720 > hot.solid_zero_nudge_max_dist_720 ||
                     (rbh.ai_used && (rbh.ai_label != ReticleClass::Solid || rbh.ai_confidence < 0.80)))) {
                    v037_solid_confirm_streak = 0;
                }
                ++v037_solid_confirm_streak;
                if (v037_solid_confirm_streak < 2) {
                    if (verify_pass < (verify_max_passes - 1) && remain_s > 0.20) {
                        ctx.clock->sleep_s(solid_confirm_sleep_s);
                        continue;
                    }
                    break;
                }
                if (!coastal_lower_left_hit_allowed(guard_lower_left, nearby_d_720, lower_left_lost_frames)) {
                    reject_or_reanchor_far_v037(/*update_intercept=*/false, nudge_edge_saturated);
                    break;
                }
                if (nearby_d_720 > eff_v037_release_max_dist_720) {
                    const bool wide_release_ok =
                        v040_ai_solid_lock || inner_shore_edge_solid ||
                        (guard_lower_left && is_verified_solid_reticle(rbh, nearby_d_720)) ||
                        (nudge_edge_saturated && edge_sat_solid_geom_ok) ||
                        (!nudge_edge_saturated && v037_nudges >= max_v037_nudges &&
                         rbh.ai_used && is_verified_solid_reticle(rbh, d_body_720) &&
                         nearby_d_720 <= hot.solid_wide_max_dist_720 && rbh.ai_confidence >= 0.80);
                    if (wide_release_ok && !pending_nudge_inflight &&
                        drift_720 <= eff_v037_release_max_drift_720) {
                        detail::emit_info(
                            ctx, "抛竿圈实线2帧确认松手 [reticle_cls=solid conf=" +
                                     std::to_string(static_cast<int>(std::lround(rbh.ai_confidence * 100.0))) +
                                     "% dist=" + std::to_string(static_cast<int>(std::lround(nearby_d_720))) +
                                     "px streak=" + std::to_string(v037_solid_confirm_streak) + "]");
                        verified_bobber = rbh.center;
                        verified_frame = std::move(rcap.value);
                        confirmed_hit = true;
                        break;
                    }
                    reject_or_reanchor_far_v037(/*update_intercept=*/false, nudge_edge_saturated);
                    break;
                }
                detail::emit_info(
                    ctx, "抛竿圈实线2帧确认松手 [reticle_cls=solid conf=" +
                             std::to_string(static_cast<int>(std::lround(rbh.ai_confidence * 100.0))) +
                             "% dist=" + std::to_string(static_cast<int>(std::lround(nearby_d_720))) +
                             "px streak=" + std::to_string(v037_solid_confirm_streak) + "]");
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

            // v037 亮圈遮挡鱼影豁免 / 鱼群防跳 / 重锚判定（全部放竿分支严守 2 帧确认与 !nudge_edge_saturated）
            const double d_solid_to_pred_720 = d_bob_to_pred_v037_720;
            const bool strong_frame1_solid_occluded =
                !ever_saw_real_fish && ((rnow - started) <= 2.2) &&
                (d_solid_anchor_720 <= 55.0) && rbh.ai_used && is_verified_solid_reticle(rbh, d_body_720) &&
                rbh.ai_label == ReticleClass::Solid && rbh.ai_confidence >= 0.88;
            const bool pre_cast_occluded_fresh =
                ((!eff_v037_require_real_fish && !ever_saw_real_fish && ((rnow - started) <= 2.4) &&
                  (d_solid_to_pred_720 <= eff_v037_occluded_max_dist_720)) ||
                 strong_frame1_solid_occluded);
            const bool locked_real_fish_occluded =
                ever_saw_real_fish && ((rnow - last_real_fish_obs_t) <= 1.8) &&
                (d_solid_to_pred_720 <= eff_v037_occluded_max_dist_720);
            const bool obs_fresh =
                (ever_saw_real_fish && ((rnow - last_real_fish_obs_t) <= 2.2) &&
                 (d_solid_anchor_720 <= eff_v037_occluded_max_dist_720)) ||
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
            const bool occluded_origin_in_range =
                solid_protected_on_origin &&
                (d_solid_anchor_720 <= std::min(kAimR24SolidOriginMaxDist720, hot.solid_wide_max_dist_720));
            const bool allow_occluded_release =
                !guard_lower_left &&
                ((relocated == nullptr)
                     ? (stable_occluded || (inflight_done && !nudge_edge_saturated && occluded_origin_in_range))
                     : (inflight_done && locked_real_fish_occluded &&
                        (drift_720 <= eff_v037_release_max_drift_720) && strong_ai_solid));
            if (allow_occluded_release) {
                if (verify_pass == 0 && seed_outer_solid_frame1 && v037_solid_confirm_streak == 1) {
                    v037_solid_confirm_streak = 0;
                }
                ++v037_solid_confirm_streak;
                if (v037_solid_confirm_streak < 2) {
                    if (verify_pass < (verify_max_passes - 1) && (timeout_s - (ctx.clock->now_s() - started)) > 0.20) {
                        ctx.clock->sleep_s(solid_confirm_sleep_s);
                        continue;
                    }
                    break;
                }
                detail::emit_info(
                    ctx, "抛竿圈实线2帧确认松手(遮挡) [reticle_cls=solid conf=" +
                             std::to_string(static_cast<int>(std::lround(rbh.ai_confidence * 100.0))) +
                             "% dist=" + std::to_string(static_cast<int>(std::lround(d_solid_anchor_720))) +
                             "px streak=" + std::to_string(v037_solid_confirm_streak) + "]");
                verified_bobber = rbh.center;
                verified_frame = std::move(rcap.value);
                confirmed_hit = true;
                break;
            }

            if (relocated != nullptr) {
                const bool high_conf_school_occluded_hit =
                    inflight_done && !nudge_edge_saturated &&
                    rbh.state == BobberState::Hit && rbh.ai_used &&
                    is_verified_solid_reticle(rbh, d_body_720) &&
                    (rbh.ai_label == ReticleClass::Solid) &&
                    (rbh.ai_confidence >= 0.87) &&
                    (rbh.ai_probs[static_cast<std::size_t>(ReticleClass::Miss)] <= 0.10) &&
                    (drift_720 <= eff_v037_release_max_drift_720) &&
                    (relocated_d_720 <= 210.0 && d_solid_anchor_720 <= hot.solid_zero_nudge_max_dist_720) &&
                    (ever_saw_real_fish && ((rnow - last_real_fish_obs_t) <= 2.2));
                const bool solid_locked_on_school =
                    !guard_lower_left &&
                    ((inflight_done && !nudge_edge_saturated && solid_protected_on_origin) ||
                     high_conf_school_occluded_hit ||
                     (rbh.state == BobberState::Hit && is_verified_solid_reticle(rbh, d_body_720) &&
                      (!rbh.ai_used || rbh.ai_confidence >= 0.82) &&
                      (d_bob_to_pred_v037_720 <= 62.0) &&
                      (drift_720 <= eff_v037_release_max_drift_720) &&
                      (telem.verify2_relocates >= 1 ||
                       (ever_saw_real_fish && ((rnow - last_real_fish_obs_t) <= 1.8)))));
                if (solid_locked_on_school) {
                    if (verify_pass == 0 && seed_outer_solid_frame1 && v037_solid_confirm_streak == 1) {
                        v037_solid_confirm_streak = 0;
                    }
                    ++v037_solid_confirm_streak;
                    if (v037_solid_confirm_streak < 2) {
                        if (verify_pass < (verify_max_passes - 1) && (timeout_s - (ctx.clock->now_s() - started)) > 0.20) {
                            ctx.clock->sleep_s(solid_confirm_sleep_s);
                            continue;
                        }
                        break;
                    }
                    detail::emit_info(
                        ctx, "抛竿圈实线2帧确认松手(鱼群) [reticle_cls=solid conf=" +
                                 std::to_string(static_cast<int>(std::lround(rbh.ai_confidence * 100.0))) +
                                 "% dist=" + std::to_string(static_cast<int>(std::lround(d_solid_anchor_720))) +
                                 "px streak=" + std::to_string(v037_solid_confirm_streak) + "]");
                    if (!coastal_lower_left_hit_allowed(guard_lower_left, nearby_d_720, lower_left_lost_frames)) {
                        last_sent_dx = 0.0;
                        last_sent_dy = 0.0;
                        break;
                    }
                    verified_bobber = rbh.center;
                    verified_frame = std::move(rcap.value);
                    confirmed_hit = true;
                    break;
                }
                const double d_reloc_to_origin_720 =
                    origin_guard.dist_720(Point{relocated->cx, relocated->cy}, s);
                if (!should_block_relocate_overwrite(AimRelocateGuardInput{
                        /*is_hit_state=*/rbh.state == BobberState::Hit,
                        /*ai_confidence=*/rbh.ai_confidence,
                        /*d_bob_to_origin_720=*/d_bob_to_origin_v037_720,
                        /*d_relocated_to_origin_720=*/d_reloc_to_origin_720,
                        /*origin_fresh=*/v037_origin_fresh,
                    })) {
                    v037_occluded_reject_streak = 0;
                    apply_relocated_fish(ts, *relocated, rnow, /*allow_predictive_lead=*/true);
                    last_sent_dx = 0.0;
                    last_sent_dy = 0.0;
                    if (relocated_d_720 > 90.0 && v037_jump_resets < 1 &&
                        !(rbh.ai_used && rbh.ai_label == ReticleClass::Solid && rbh.ai_confidence >= 0.85)) {
                        ++v037_jump_resets;
                        fast_jump_done = false;
                        fast_jump_ts = -1.0;
                        fast_jump_was_clipped = false;
                        clear_in_flight();
                    }
                    relocated_target = true;
                    break;
                }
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
            if (!guard_lower_left && (v037_occluded_reject_streak >= 2) && (v037_solid_confirm_streak >= 2) &&
                !obs_truly_stale && !nudge_edge_saturated &&
                is_verified_solid_reticle(rbh, d_body_720) && (rbh.ai_confidence >= 0.85) &&
                (d_solid_anchor_720 <= 68.0) && inflight_done &&
                (drift_720 <= eff_v037_release_max_drift_720)) {
                detail::emit_info(
                    ctx, "抛竿圈实线2帧确认松手(高置信遮挡) [reticle_cls=solid conf=" +
                             std::to_string(static_cast<int>(std::lround(rbh.ai_confidence * 100.0))) +
                             "% dist=" + std::to_string(static_cast<int>(std::lround(d_solid_anchor_720))) +
                             "px streak=" + std::to_string(v037_solid_confirm_streak) + "]");
                verified_bobber = rbh.center;
                verified_frame = std::move(rcap.value);
                confirmed_hit = true;
                break;
            }
            if (v037_occluded_reject_streak >= 2) {
                v037_verify_cooldown_frames = 1;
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
            pace_aim_tick(ts.iter_start_t, use_v037_verify2 ? eff_loop_sleep_s : 0.05);
            return AimFlow::ContinueTick;
        }
        return AimFlow::NextStep;
    }

    return run_hit_verify_classic_fallback(ts);
}

} // namespace petit::aim_internal
