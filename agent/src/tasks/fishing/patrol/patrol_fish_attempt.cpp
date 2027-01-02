#include "patrol_internal.hpp"

#include <algorithm>
#include <cmath>
#include <string>

#include "petit/cast_calibration.hpp"
#include "petit/common/runtime/telemetry.hpp"
#include "petit/fishing_tuning_profile.hpp"
#include "petit/route_metrics.hpp"
#include "petit/services/eat_service.hpp"
#include "petit/task_recovery.hpp"

namespace petit::patrol_internal {

PatrolGuardAction run_patrol_tick_guards(TaskContext& ctx,
                                         VirtualJoystick& stick,
                                         const PatrolFishingConfig& cfg,
                                         const ImageView& fv,
                                         double now,
                                         NetworkReconnectGuard& net_guard,
                                         PatrolTickGuardState& gs,
                                         PatrolFishingResult& res,
                                         bool& session_interrupted,
                                         bool& network_fatal_triggered,
                                         const char* mode_label_cn,
                                         bool check_rod_before_stamina,
                                         bool* out_call_dismissed) {
    if (out_call_dismissed) *out_call_dismissed = false;
    if (detail::dismiss_incoming_call_if_present(ctx, fv, gs.last_call_check_t, 1.5)) {
        if (!stick.is_multitouch()) stick.release_move();
        if (out_call_dismissed) *out_call_dismissed = true;
    }
    {
        // 正常巡逻期取消 8s 无条件 OCR，仅在弹窗视觉线索出现时触发核验（HUD 失常路径由调用方兜底）。
        const auto nr = net_guard.check_throttled(ctx, fv, &stick, 2.0, true, 0.0);
        const auto na = fishing_core::apply_patrol_network_result(
            nr, res, session_interrupted, network_fatal_triggered);
        if (na == fishing_core::PatrolNetAction::Abort) return PatrolGuardAction::Abort;
        if (na == fishing_core::PatrolNetAction::Recovered) return PatrolGuardAction::RecoveredNet;
    }
    if (detail::dismiss_friend_summary_if_present(ctx, fv, gs.last_friend_popup_t, 1.2)) {
        stick.release_move();
        return PatrolGuardAction::RecoveredOverlay;
    }
    if ((now - gs.last_dlg_check_t) >= 3.0) {
        gs.last_dlg_check_t = now;
        if (recover_from_accidental_dialogue(ctx, &stick, 12.0, /*relock_pitch_after=*/true, &fv).was_blocked) {
            return PatrolGuardAction::Continue;
        }
    }
    if (fishing_core::check_bag_full(ctx, fv, &gs.last_bag_ocr_t, 0.8)) {
        res.message = std::string("背包已满或工具损坏，停止") + mode_label_cn;
        session_interrupted = true;
        detail::emit_warn(ctx, res.message);
        return PatrolGuardAction::Abort;
    }
    auto check_rod = [&]() -> bool {
        if (gs.rod_checked) return false;
        gs.rod_checked = true;
        if (ctx.hud_probe && !ctx.hud_probe->is_rod_equipped(fv, *ctx.mapper)) {
            stick.release_move();
            detail::ensure_rod_equipped(ctx, fv);
            return true;
        }
        return false;
    };
    if (check_rod_before_stamina && check_rod()) return PatrolGuardAction::RodEquipped;
    if (!fishing_core::ensure_patrol_stamina_ok(ctx, stick, fv, cfg.auto_eat, res.eat_attempts, nullptr,
                                                cfg.auto_refill_food_bag)) {
        res.message = std::string("体力不足且无法自动补食，停止") + mode_label_cn;
        session_interrupted = true;
        detail::emit_warn(ctx, res.message);
        return PatrolGuardAction::Abort;
    }
    if (!check_rod_before_stamina && check_rod()) return PatrolGuardAction::RodEquipped;
    return PatrolGuardAction::Ok;
}

void record_patrol_fish_cycle_metrics(TaskContext& ctx,
                                      FishingFunnel& funnel,
                                      const char* algo_name,
                                      FishAttemptResult f_res,
                                      int delta_casts,
                                      int d_hooked_lost,
                                      int d_bite_to,
                                      bool detail_miss_funnel,
                                      double cycle_t0,
                                      double start_t,
                                      bool emit_periodic) {
    (void)algo_name;
    for (int dc = 0; dc < delta_casts; ++dc) funnel.record_cast();
    if (f_res == FishAttemptResult::Caught) {
        funnel.record_catch();
    } else if (f_res == FishAttemptResult::CastRejected) {
        funnel.record_verify_reject();
    } else if (detail_miss_funnel &&
               (f_res == FishAttemptResult::Missed || f_res == FishAttemptResult::OutOfRange)) {
        if (d_hooked_lost > 0 || d_bite_to > 0) {
            for (int i = 0; i < d_hooked_lost; ++i) funnel.record_hooked_lost();
            for (int i = 0; i < d_bite_to; ++i) funnel.record_empty_cast();
        } else if (delta_casts > 0) {
            funnel.record_hooked_lost();
        } else {
            funnel.record_aim_cancel();
        }
    }
    const double cycle_s = std::max(0.0, ctx.clock->now_s() - cycle_t0);
    funnel.record_stage_s(FunnelStage::Cycle, cycle_s);
    PETIT_DBG_LOG(ctx, "[TELEM][CYCLE] algo=" + std::string(algo_name) + " outcome=" +
                           std::string(f_res == FishAttemptResult::Caught ? "caught"
                                       : (f_res == FishAttemptResult::CastRejected ? "rejected" : "miss")) +
                           " total_ms=" + std::to_string(static_cast<int>(std::lround(cycle_s * 1000.0))) +
                           " casts=" + std::to_string(delta_casts));
    if (emit_periodic && funnel.should_emit_periodic(10)) {
        funnel.mark_periodic_emitted();
        detail::emit_info(ctx, funnel.format_periodic_cn(ctx.clock->now_s() - start_t));
    }
}

FishAttemptResult attempt_fish_with_stamina_retry(
    TaskContext& ctx,
    VirtualJoystick& stick,
    const PatrolFishingConfig& cfg,
    IlluminantCache& illum,
    PatrolFishingResult& res,
    double& last_call_check_t,
    FishShadow target,
    bool strict_hit,
    bool cancel_down,
    OceanSide side,
    const std::function<std::vector<FishShadow>(const ImageView&)>& detect_fn,
    bool guard_competitor,
    const ImageView& canal_mask_small,
    double deadline_s,
    double* io_aim_cam_dx,
    const std::function<std::vector<FishShadow>(const ImageView&)>& aim_detect_fn,
    const std::function<void()>& refresh_aim_cache_fn,
    const std::function<Image(const ImageView&)>& approach_water_mask_fn,
    fishing_core::PatrolSessionStats* session_stats,
    std::optional<double> initial_body_heading_screen_deg,
    const LocalFishDetectFn& local_aim_detect_fn,
    bool coastal_patrol) {
    const CastStrategyProfile prof = resolve_effective_cast_strategy_profile(cfg.cast_strategy, ctx.resolver);
    // 进抛竿前强制释放任何残留镜头按住，防止 contact 1 与抛竿 contact 0 并发抢占。
    stick.release_camera(TouchReleaseReason::Interact);
    auto fishing_timing = RouteMetrics::measure_active(ctx, RoutePhase::Fishing);
    bool stamina_retried = false;
    bool invalid_knob_retried = false;
    bool clamped_turn_retried = false;
    int escaped_retries = 0;
    constexpr int kMaxEscapedRetries = 2;
    std::optional<double> tracked_body_heading_deg = initial_body_heading_screen_deg;
    const auto& live_detect_fn = aim_detect_fn ? aim_detect_fn : detect_fn;
    while (!ctx.should_stop()) {
        if (ctx.clock->now_s() >= deadline_s) {
            fishing_timing.finish(RouteResult::Timeout);
            return FishAttemptResult::Aborted;
        }
        // 按策略决定是否做双帧 0.08s 初速预采样：
        // v034_classic 始终采样注入初速；mobile_refined 首次 ONNX 跳过；center_recheck/flick_cast 关闭提前量不采样。
        std::optional<std::pair<double, double>> init_vel;
        const bool need_pre_vel_probe =
            prof.predictive_lead &&
            (!prof.skip_initial_onnx_vel_probe || !target.from_onnx || escaped_retries > 0 || clamped_turn_retried);
        if (need_pre_vel_probe && live_detect_fn && ctx.frames && ctx.clock && ctx.mapper &&
            ctx.vision && ctx.vision->bobber.has_templates() && !ctx.should_stop()) {
            const double s = std::max(0.25, ctx.mapper->scale());
            const double match_r = 130.0 * s;
            auto match_nearest = [&](const std::vector<FishShadow>& list, const FishShadow& ref) -> const FishShadow* {
                const FishShadow* best = nullptr;
                double best_d = match_r + 1.0;
                for (const auto& f : list) {
                    const double d = std::hypot(static_cast<double>(f.cx - ref.cx),
                                                static_cast<double>(f.cy - ref.cy));
                    if (d <= match_r && d < best_d) {
                        best_d = d;
                        best = &f;
                    }
                }
                return best;
            };
            if (auto c1 = ctx.frames->capture(); c1.ok() && !c1.value.empty()) {
                const double t1 = ctx.clock->now_s();
                const auto f1s = live_detect_fn(c1.value.view());
                if (const FishShadow* m1 = match_nearest(f1s, target); m1 != nullptr) {
                    target = *m1;
                    if (!ctx.should_stop()) {
                        ctx.clock->sleep_s(0.08);
                    }
                    if (!ctx.should_stop()) {
                        if (auto c2 = ctx.frames->capture(); c2.ok() && !c2.value.empty()) {
                            const double t2 = ctx.clock->now_s();
                            const double dt = t2 - t1;
                            if (dt >= 0.04) {
                                const auto f2s = live_detect_fn(c2.value.view());
                                if (const FishShadow* m2 = match_nearest(f2s, target); m2 != nullptr) {
                                    const double vx = static_cast<double>(m2->cx - target.cx) / dt;
                                    const double vy = static_cast<double>(m2->cy - target.cy) / dt;
                                    const double sp = std::hypot(vx, vy);
                                    target = *m2;
                                    if (sp >= 4.0 * s && sp <= 220.0 * s) {
                                        init_vel = std::make_pair(vx, vy);
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }
        if (ctx.should_stop()) {
            fishing_timing.finish(RouteResult::Cancelled);
            return FishAttemptResult::Aborted;
        }
        // #712 按下抛竿前强制身体朝向预对准门禁（|θ_fish - ψ_body| <= 45°）：
        // 若此前仅转镜未转身（或鱼影在侧后方/近距盲区），短推左摇杆 0.08-0.12s 面向鱼影再长按抛竿，根治背身死锁干沙红叉；
        // 若 center_camera_on_fish 已完成身体朝向对齐且当前偏角 <= 45°，则零冗余推杆直接起手抛竿。
        if (ctx.mapper != nullptr && ctx.clock != nullptr && !ctx.should_stop()) {
            const double body_heading_screen_deg = tracked_body_heading_deg.has_value()
                ? *tracked_body_heading_deg
                : ((io_aim_cam_dx != nullptr)
                       ? (-std::clamp(*io_aim_cam_dx, -1200.0, 1200.0) * stick.effective_deg_per_camera_px720())
                       : 0.0);
            const auto pre_align = ensure_body_facing_fish_before_cast(
                ctx, stick, {target.cx, target.cy}, body_heading_screen_deg,
                /*mid_oblique_pitch=*/false, /*adjust_too_close_sector=*/true);
            tracked_body_heading_deg = pre_align.new_body_heading_screen_deg;
            if (pre_align.aligned_pushed && live_detect_fn && ctx.frames && !ctx.should_stop()) {
                if (refresh_aim_cache_fn) {
                    refresh_aim_cache_fn();
                }
                if (auto fc = ctx.frames->capture(); fc.ok() && !fc.value.empty()) {
                    const auto fresh = live_detect_fn(fc.value.view());
                    const double s_pa = std::max(0.25, ctx.mapper->scale());
                    if (const FishShadow* best_f = find_nearest_fish_shadow(fresh, target.cx, target.cy, 220.0 * s_pa)) {
                        target = *best_f;
                    }
                }
            }
        }
        const double eff_max_aim_s = prof.fast_damped_first_jump ? 2.8 : 5.5;
        // 0.3.7 极速精准严格遵循热配置 cast_hold_before_drag_s（默认 0.22s），避免硬编码 0.35s 覆盖掉 130ms 起手加速；
        // 同时为海岸巡逻安装收紧版 ScopedPondHotTuningProfile：海鱼持续游动，实测 <=30px 放竿 100% 秒咬，
        // 而 43~50px 零微调外缘放竿易在 0.35s 落钩期被游离导致 10s 空竿超时，迫使 >28px 先花 ~0.18s 收心 1 拍再松手（零影响鱼塘）。
        const auto tuning_prof = load_fishing_tuning_profile(ctx.resolver);
        PondHotTuningProfile coastal_hot =
            (tuning_prof != nullptr && tuning_prof->has_data)
                ? tuning_prof->pond_hot_tuning
                : PondHotTuningProfile{};
        // 海岸极速首跳与白线平权参数（零影响鱼塘、零依赖外部调试覆盖文件）：
        // 起手按压降至 0.11s + 首跳阻尼 0.96 + 在途防重发窗 0.10s + 实线圈零微调放宽至 34px/dy<=24px（消除 R0/R1 多余微调反推歪）。
        coastal_hot.cast_hold_before_drag_s = std::min(coastal_hot.cast_hold_before_drag_s, 0.11);
        coastal_hot.first_jump_frac_override = std::max(coastal_hot.first_jump_frac_override, 0.96);
        coastal_hot.v040_inflight_fresh_s = (coastal_hot.v040_inflight_fresh_s > 0.0)
            ? std::min(coastal_hot.v040_inflight_fresh_s, 0.10)
            : 0.10;
        double eff_hold_before_drag_s = 0.35;
        if (prof.fast_damped_first_jump) {
            eff_hold_before_drag_s = std::clamp(coastal_hot.cast_hold_before_drag_s, 0.11, 0.35);
        }
        coastal_hot.solid_zero_nudge_max_dist_720 = std::min(coastal_hot.solid_zero_nudge_max_dist_720, 34.0);
        coastal_hot.solid_zero_nudge_low_conf_dist_720 = std::min(coastal_hot.solid_zero_nudge_low_conf_dist_720, 26.0);
        coastal_hot.solid_zero_nudge_max_dy_720 = std::min(coastal_hot.solid_zero_nudge_max_dy_720, 24.0);
        coastal_hot.solid_one_nudge_max_dist_720 = std::min(coastal_hot.solid_one_nudge_max_dist_720, 40.0);
        coastal_hot.solid_wide_max_dist_720 = std::min(coastal_hot.solid_wide_max_dist_720, 44.0);
        // 海岸模式抬高普通鱼黄波确认窗（0.22s / 0.42s + 严格 2 帧确认）：
        // RMX3888 实测咬钩黄钩残影可持续 ~165ms，0.14s 仍可能被 2 帧残影在渔轮切出前误锁连点；
        // 0.22s 彻底跨过残影切换期，零影响白线鱼塘热调参（0.09s/0.13s）。
        coastal_hot.reel_confirm_min_s = std::max(coastal_hot.reel_confirm_min_s, 0.22);
        coastal_hot.reel_confirm_fallback_s = std::max(coastal_hot.reel_confirm_fallback_s, 0.42);
        std::optional<Point> coastal_feet;
        if (!canal_mask_small.empty() && ctx.mapper != nullptr) {
            const Rect safe_f = ctx.mapper->safe_rect();
            const double s_f = std::max(0.25, ctx.mapper->scale());
            coastal_feet = Point{
                static_cast<int>(std::lround(static_cast<double>(safe_f.x) + static_cast<double>(safe_f.w) * 0.5)),
                static_cast<int>(std::lround(static_cast<double>(safe_f.y) + 420.0 * s_f))
            };
        }
        ScopedPondHotTuningProfile coastal_hot_scope(&coastal_hot);
        const AimCastOutcome ar = aim_and_cast_reticle_guarded(
            ctx, {target.cx, target.cy}, eff_hold_before_drag_s, eff_max_aim_s, strict_hit, cancel_down,
            side, guard_competitor, canal_mask_small, live_detect_fn, init_vel, cfg.cast_strategy,
            local_aim_detect_fn, {}, cfg.use_onnx, coastal_feet, coastal_patrol);
        if (ar.status == AimCastStatus::Stopped || ctx.should_stop()) {
            fishing_timing.finish(RouteResult::Cancelled);
            return FishAttemptResult::Aborted;
        }
        if (ar.status == AimCastStatus::CaptureFailed) {
            fishing_timing.finish(RouteResult::Failed);
            res.ok = false;
            res.message = "瞄准期间截屏失败";
            return FishAttemptResult::Aborted;
        }
        if (ar.competitor_aborted) {
            fishing_timing.finish(RouteResult::Cancelled);
            return FishAttemptResult::CompetitorAborted;
        }
        // #712 t=0.30s 右下红球极速早停后自动强制转向面对鱼影并重瞄一次，避免白丢有效鱼影；
        // 使用独立 invalid_knob_retried 标志不占用后续 Clamped 超距重试额度，并刷新鱼影坐标与必要转镜居中，避免重试斜抛超距。
        if (ar.invalid_knob_early_abort && !invalid_knob_retried && !ctx.should_stop()) {
            invalid_knob_retried = true;
            const double cur_heading_deg = tracked_body_heading_deg.value_or(0.0);
            const auto forced_align = ensure_body_facing_fish_before_cast(
                ctx, stick, {target.cx, target.cy}, cur_heading_deg,
                /*mid_oblique_pitch=*/false, /*adjust_too_close_sector=*/false, /*force_align=*/true);
            tracked_body_heading_deg = forced_align.new_body_heading_screen_deg;
            if (refresh_aim_cache_fn) {
                refresh_aim_cache_fn();
            }
            if (live_detect_fn && ctx.frames && ctx.mapper && !ctx.should_stop()) {
                if (auto fc = ctx.frames->capture(); fc.ok() && !fc.value.empty()) {
                    const auto fresh = live_detect_fn(fc.value.view());
                    const double s_rf = std::max(0.25, ctx.mapper->scale());
                    if (const FishShadow* best_f = find_nearest_fish_shadow(fresh, target.cx, target.cy, 240.0 * s_rf)) {
                        target = *best_f;
                    }
                    const Rect safe_rf = ctx.mapper->safe_rect();
                    const double mid_x_rf = static_cast<double>(safe_rf.x) + static_cast<double>(safe_rf.w) * 0.5;
                    if (std::abs(static_cast<double>(target.cx) - mid_x_rf) / s_rf > 110.0) {
                        double extra_cam_dx = (io_aim_cam_dx != nullptr) ? *io_aim_cam_dx : 0.0;
                        double recentered_deg = 9999.0;
                        center_camera_on_fish(ctx, stick, target, detect_fn, extra_cam_dx,
                                              prof.clamp_retry_cam_max_total_dx, 2, cfg.cast_strategy,
                                              std::nullopt, &recentered_deg);
                        if (io_aim_cam_dx != nullptr) {
                            *io_aim_cam_dx = extra_cam_dx;
                        }
                        if (recentered_deg < 9000.0) {
                            tracked_body_heading_deg = recentered_deg;
                        }
                        if (refresh_aim_cache_fn) {
                            refresh_aim_cache_fn();
                        }
                    }
                }
            }
            continue;
        }
        bool cast_rejected_is_stamina = false;
        if (ar.status == AimCastStatus::CastRejected || ar.cast_rejected) {
            if (!ar.last_frame.empty() && fishing_core::has_no_stamina_toast(ctx, ar.last_frame.view(), /*allow_ocr=*/true)) {
                cast_rejected_is_stamina = true;
            } else {
                fishing_timing.finish(RouteResult::Failed);
                return FishAttemptResult::CastRejected;
            }
        }

        // 手机端单指抛竿摇杆半径与射程均受限：首次触限时接续鱼身最新坐标重新转屏居中、再尝试靠岸走近后重瞄一次。
        if (ar.status == AimCastStatus::Clamped && !clamped_turn_retried && !ctx.should_stop()) {
            auto retry_timing = RouteMetrics::measure_active(ctx, RoutePhase::Retry);
            clamped_turn_retried = true;
            if (ar.final_fish.x > 0 || ar.final_fish.y > 0) {
                target.cx = ar.final_fish.x;
                target.cy = ar.final_fish.y;
            }
            detail::emit_info(ctx, "浮标触及限位，按鱼身最新坐标 (" + std::to_string(target.cx) + "," +
                                       std::to_string(target.cy) + ") 重新转屏靠岸并重瞄一次……");
            double extra_cam_dx = (io_aim_cam_dx != nullptr) ? *io_aim_cam_dx : 0.0;
            center_camera_on_fish(ctx, stick, target, detect_fn, extra_cam_dx,
                                  prof.clamp_retry_cam_max_total_dx, prof.clamp_retry_cam_max_iters, cfg.cast_strategy);
            if (approach_water_mask_fn) {
                const double retry_trigger_720 = prof.fast_damped_first_jump ? 215.0 : 155.0;
                const double retry_ideal_720 = prof.fast_damped_first_jump ? 185.0 : 130.0;
                const int retry_max_steps = prof.fast_damped_first_jump ? 1 : 4;
                const auto ap_retry = approach_fish_in_topdown_view(
                    ctx, stick, target, detect_fn, approach_water_mask_fn,
                    retry_trigger_720, retry_ideal_720,
                    retry_max_steps, &extra_cam_dx);
                if (prof.recenter_after_approach && ap_retry.reacquired && ctx.mapper && !ctx.should_stop()) {
                    const double s_r = std::max(0.25, ctx.mapper->scale());
                    const Rect safe_r = ctx.mapper->safe_rect();
                    const double mid_x_r = static_cast<double>(safe_r.x) + static_cast<double>(safe_r.w) * 0.5;
                    if (std::abs(static_cast<double>(target.cx) - mid_x_r) / s_r > 45.0) {
                        center_camera_on_fish(ctx, stick, target, detect_fn, extra_cam_dx,
                                              prof.recenter_max_total_dx, prof.recenter_max_iters, cfg.cast_strategy);
                    }
                }
            }
            if (io_aim_cam_dx != nullptr) {
                *io_aim_cam_dx = extra_cam_dx;
            }
            if (refresh_aim_cache_fn) {
                refresh_aim_cache_fn();
            }
            continue;
        }

        bool hit_stamina = ar.stamina_exhausted || cast_rejected_is_stamina;
        const bool from_aim_stamina = hit_stamina;
        Image stamina_frame = ar.last_frame;
        if (!hit_stamina) {
            if (!ar.cast_released) {
                fishing_timing.finish(RouteResult::Failed);
                return (ar.status == AimCastStatus::Clamped) ? FishAttemptResult::OutOfRange : FishAttemptResult::Missed;
            }
            ++res.casts_attempted;
            const std::optional<Point> b_hint =
                (ar.final_bobber.x > 0 || ar.final_bobber.y > 0) ? std::optional<Point>(ar.final_bobber) : std::nullopt;
            // 巡逻高吞吐档沿用 6.8s 静默提前收竿阈值（与 wl_knock_silence_s 一致，覆盖 6.0-6.6s 慢鱼首碰且区别于定点默认
            // kKnockSilenceSeconds=7.5s）；该止损受 AudioKnockGate::silence_retract_trusted 门控，低电平/底噪时自动跳过。
            const fishing_core::CastReelOutcome co =
                fishing_core::run_one_bite_and_reel(ctx, cfg, illum, res, last_call_check_t, &stamina_frame, deadline_s,
                                      b_hint, session_stats, target.is_gold,
                                      /*strict_pond_result=*/false, /*already_bitten=*/false,
                                      /*allow_visual_toast_fallback=*/false, /*max_post_wait_s=*/0.55,
                                      /*fast_bite=*/true, /*pre_calm_button_baseline=*/{},
                                      /*passive_frame_poll=*/{}, /*knock_silence_timeout_s=*/6.8);
            if (co == fishing_core::CastReelOutcome::Caught) {
                fishing_timing.finish(RouteResult::Ok);
                return FishAttemptResult::Caught;
            }
            if (co == fishing_core::CastReelOutcome::Stopped || co == fishing_core::CastReelOutcome::CaptureFailed) {
                fishing_timing.finish(co == fishing_core::CastReelOutcome::Stopped ? RouteResult::Cancelled : RouteResult::Failed);
                return FishAttemptResult::Aborted;
            }
            if (co == fishing_core::CastReelOutcome::CastRejected) {
                fishing_timing.finish(RouteResult::Failed);
                return FishAttemptResult::CastRejected;
            }
            if (co == fishing_core::CastReelOutcome::Escaped) {
                // 紫鱼/拉线鱼脱钩或断线后若鱼影仍在原处，严禁直接拉黑走开，原地等待回空闲后重锁补抛（最多 2 次）。
                stick.release_camera(TouchReleaseReason::Interact);
                stick.release_move(TouchReleaseReason::Interact);
                if (escaped_retries < kMaxEscapedRetries && detect_fn && !ctx.should_stop()) {
                    auto retry_timing = RouteMetrics::measure_active(ctx, RoutePhase::Retry);
                    ctx.clock->sleep_s(0.30);
                    if (ctx.frames && !ctx.should_stop()) {
                        if (auto ec = ctx.frames->capture(); ec.ok() && !ec.value.empty()) {
                            (void)retract_if_line_still_active(ctx, ec.value.view(), 0.15);
                        }
                    }
                    const auto refreshed = reacquire_nearby_fish(
                        ctx, target, detect_fn, nullptr, 265.0, /*max_frames=*/4, /*interval_s=*/0.16);
                    if (refreshed.has_value()) {
                        ++escaped_retries;
                        target = refreshed->fish;
                        clamped_turn_retried = false;
                        detail::emit_info(ctx, "鱼影脱钩后仍在附近 (" + std::to_string(target.cx) + "," +
                                                   std::to_string(target.cy) + ")，原地重锁补抛第 " +
                                                   std::to_string(escaped_retries) + "/" +
                                                   std::to_string(kMaxEscapedRetries) + " 次……");
                        double extra_cam_dx = (io_aim_cam_dx != nullptr) ? *io_aim_cam_dx : 0.0;
                        center_camera_on_fish(ctx, stick, target, detect_fn, extra_cam_dx,
                                              prof.clamp_retry_cam_max_total_dx, prof.clamp_retry_cam_max_iters,
                                              cfg.cast_strategy);
                        if (io_aim_cam_dx != nullptr) {
                            *io_aim_cam_dx = extra_cam_dx;
                        }
                        if (refresh_aim_cache_fn) {
                            refresh_aim_cache_fn();
                        }
                        retry_timing.finish(RouteResult::Recovered);
                        continue;
                    }
                    retry_timing.finish(RouteResult::Failed);
                }
                fishing_timing.finish(RouteResult::Failed);
                return FishAttemptResult::Missed;
            }
            if (co == fishing_core::CastReelOutcome::Miss) {
                fishing_timing.finish(RouteResult::Failed);
                return FishAttemptResult::Missed;
            }
            hit_stamina = (co == fishing_core::CastReelOutcome::StaminaExhausted);
        }

        // 命中体力耗尽：收竿 -> 安全补食 -> 原地重锁同品质鱼影补抛一次。
        stick.release_camera();
        stick.release_move();
        if (!cfg.auto_eat || ctx.food == nullptr) {
            fishing_timing.finish(RouteResult::Failed);
            return FishAttemptResult::StaminaStop;
        }
        auto retry_timing = RouteMetrics::measure_active(ctx, RoutePhase::Retry);
        (void)retract_if_line_still_active(ctx, stamina_frame.view(), 0.18);
        const services::AimStaminaAbortRecord aim_abort =
            from_aim_stamina ? services::last_aim_stamina_abort_record() : services::AimStaminaAbortRecord{};
        if (from_aim_stamina) {
            services::clear_last_aim_stamina_abort_record();
        }
        const services::EatTriggerSource trigger_src =
            from_aim_stamina
                ? (aim_abort.valid() ? aim_abort.trigger : services::EatTriggerSource::AimLowStaminaToast)
                : services::EatTriggerSource::ReelStamina;
        services::ScopedEatTriggerSource trigger_scope(trigger_src);
        AutoEatConfig ecfg{};
        ecfg.defer_when_slot_hidden = false;
        ecfg.poll_interval_s = 0.15;
        ecfg.auto_refill_food_bag = cfg.auto_refill_food_bag;
        bool pre_blocked = false;
        const AutoEatResult er = fishing_core::run_safe_eat_with_rod_retry(
            ctx, ecfg, /*force_attempt=*/true, res.eat_attempts, pre_blocked);
        const bool eat_ok = !pre_blocked && (er.outcome == EatOutcome::AteRestored ||
                                             er.outcome == EatOutcome::OvereatDismissed ||
                                             er.outcome == EatOutcome::NotNeeded);
        if (!eat_ok) {
            retry_timing.finish(RouteResult::Failed);
            fishing_timing.finish(RouteResult::Failed);
            return FishAttemptResult::StaminaStop;
        }
        if (stamina_retried || !detect_fn) {
            retry_timing.finish(RouteResult::Failed);
            fishing_timing.finish(RouteResult::Failed);
            return FishAttemptResult::Missed;
        }
        stamina_retried = true;
        detail::emit_info(ctx, "体力已恢复，原地重锁原鱼影并补抛一次……");
        const auto refreshed = reacquire_nearby_fish(
            ctx, target, detect_fn, nullptr, kReacquireFishRadiusPx720, /*max_frames=*/3, /*interval_s=*/0.15);
        if (!refreshed.has_value()) {
            detail::emit_info(ctx, "补食后原鱼影已游离，恢复巡逻");
            retry_timing.finish(RouteResult::Failed);
            fishing_timing.finish(RouteResult::Failed);
            return FishAttemptResult::Missed;
        }
        retry_timing.finish(RouteResult::Recovered);
        target = refreshed->fish;
    }
    fishing_timing.finish(RouteResult::Cancelled);
    return FishAttemptResult::Aborted;
}

// 守卫式海岸移动：每 step_s 检查前方海面/岸道/丢海/木码头/草地内陆边界/卡顿，防止绕障冲进深海、退回木坡道或扎进草地纵深。

} // namespace petit::patrol_internal
