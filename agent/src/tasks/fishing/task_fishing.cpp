#include "petit/tasks.hpp"
#include "petit/tasks_v2.hpp"
#include "core/fishing_core.hpp"
#include "core/async_catch_settler_internal.hpp"
#include <algorithm>
#include <cmath>
#include <optional>
#include <string>
#include <vector>
#include "petit/fish_tracker.hpp"
#include "petit/fishing_funnel.hpp"
#include "petit/fishing_tuning_profile.hpp"
#include "petit/fixed_fishing_helper.hpp"
#include "petit/json_lite.hpp"
#include "petit/network_recovery.hpp"
#include "petit/task_recovery.hpp"
#include "petit/virtual_joystick.hpp"

namespace petit {

FixedFishingResult run_fixed_fishing(TaskContext& ctx, const FixedFishingConfig& cfg) {
    FixedFishingResult res{};
    int radiant_catches = 0;
    AsyncCatchSettler::ScopedDrain async_drain(ctx.async_catch_settler);
    if (ctx.frames == nullptr || ctx.touch == nullptr || ctx.clock == nullptr ||
        ctx.mapper == nullptr || ctx.bite == nullptr) {
        res.reason = FishingStopReason::CaptureFailed;
        res.message = "TaskContext 缺少必要依赖";
        return res;
    }

    if (custom_stop_is_unbounded(cfg.custom_stop, cfg.custom_target_catches, cfg.custom_max_duration_minutes)) {
        detail::emit_warn(ctx, "已启用自定义停止条件但未设置阈值，按不限执行（最长 1440 分钟）");
    }

    const bool use_custom_stop = cfg.custom_stop;
    const int max_casts = std::clamp(cfg.max_casts, 1, 200);
    const int max_loop_steps = use_custom_stop ? 100000 : (max_casts * 2 + 8);
    const double start_t = ctx.clock->now_s();
    const double eff_max_minutes = (cfg.custom_max_duration_minutes > 0.0)
                                       ? cfg.custom_max_duration_minutes
                                       : kUnboundedStopMinutes;
    const double custom_deadline = use_custom_stop ? (start_t + eff_max_minutes * 60.0) : 1e18;
    const Point cast_pt = ctx.mapper->point("cast_button");
    IlluminantCache illum_cache(IlluminantCache::kDefaultRefreshIntervalS);
    detail::HudFootprintsClaimState fp_state{};
    fp_state.configure_scheduler(cfg.footprints_schedule, start_t);
    FishingFunnel funnel{};
    ScopedFishingFunnelBinding funnel_bind(&funnel, "fixed");
    double fixed_find_t0 = start_t;
    NetworkReconnectGuard net_guard{};
    auto check_fixed_network = [&](const ImageView& frame, bool require_visual_hint) -> int {
        if (frame.empty() || ctx.should_stop()) return 0;
        const auto nr = require_visual_hint
                            ? net_guard.check_throttled(ctx, frame, nullptr, 2.0, true, 8.0)
                            : net_guard.check_and_recover(ctx, frame, nullptr, false);
        if (nr.outcome == NetworkRecoveryOutcome::Ok) return 0;
        if (nr.recovered()) {
            if (!nr.last_frame.empty()) detail::ensure_rod_equipped(ctx, nr.last_frame.view());
            return 1;
        }
        res.reason = nr.is_fatal() ? FishingStopReason::NetworkFatal : FishingStopReason::Stopped;
        if (nr.is_fatal()) res.error_code = nr.error_code;
        res.message = nr.error_code.empty() ? nr.message : ("[" + nr.error_code + "] " + nr.message);
        return -1;
    };
    int consecutive_eat_failures = 0;
    double last_call_check_t = -1e9;
    std::string target_note = "目标 " + std::to_string(max_casts) + " 竿";
    if (use_custom_stop) {
        target_note = "自定义停止(";
        if (cfg.custom_target_catches > 0) target_note += "目标 " + std::to_string(cfg.custom_target_catches) + " 条";
        if (cfg.custom_max_duration_minutes > 0.0) {
            if (cfg.custom_target_catches > 0) target_note += " / ";
            target_note += "最长 " + std::to_string(static_cast<int>(std::lround(cfg.custom_max_duration_minutes))) + " 分钟";
        }
        target_note += ")";
    }
    const FishDetectorOnnx* entry_fish_ai =
        (cfg.use_onnx && ctx.coastal_ai != nullptr) ? ctx.coastal_ai->resolve_fish_detector(ctx.resolver) : nullptr;
    detail::emit_info(ctx, "开始定点钓鱼：" + target_note + "，自动瞄准=" + (cfg.auto_aim ? "开" : "关") +
                               "，仅见鱼影=" + ((cfg.auto_aim && cfg.require_fish_shadow) ? "开" : "关") +
                               "，钓后回正=" + (cfg.recenter_water_after_catch ? "开" : "关") +
                               "，策略=" + std::string(cast_strategy_to_string(cfg.cast_strategy)) + "，ONNX=" +
                               ((entry_fish_ai != nullptr) ? "就绪" : "纯视觉") +
                               "，自动补食=" + (cfg.auto_eat ? "开" : "关") +
                               (cfg.auto_claim_footprints ? (" + 自动领足迹(" + fp_state.scheduler.describe_policy_cn() + ")") : ""));

    // 定点钓鱼专用的视角与受控转身句柄：平时仅走右侧 drag_camera(..., resume_move=false)，
    // 仅在镜头确认对准水面且检测到上鱼/红球早停/大水平回正后，允许极短原地微拨（0.06s/35%）对齐 3D 躯干。
    VirtualJoystick stick(*ctx.touch, *ctx.mapper, *ctx.clock);
    if (ctx.is_stopping) stick.set_external_stop_probe(ctx.is_stopping);
    fishing_core::ScopedStickReleaseGuard stick_guard(stick, TouchReleaseReason::Interact);

    const CastStrategyProfile cast_prof = resolve_effective_cast_strategy_profile(cfg.cast_strategy, ctx.resolver);
    FixedWaterAnchor water_anchor{};
    FixedBodyAlignState body_align_state{};
    FishShadowTracker fixed_fish_tracker;
    std::vector<FixedAvoidSpot> avoid_spots;
    FixedWaitFishState wait_state{};
    wait_state.last_call_check_t = last_call_check_t;
    if (cfg.auto_aim && cfg.require_fish_shadow && cfg.use_onnx && entry_fish_ai == nullptr) {
        wait_state.warned_missing_model = true;
        emit_fixed_missing_fish_model_warning(ctx);
    }

    auto has_more_casts_planned = [&]() -> bool {
        if (ctx.should_stop()) return false;
        if (!use_custom_stop) return res.casts_attempted < max_casts;
        return !(cfg.custom_target_catches > 0 && res.total_catches >= cfg.custom_target_catches) &&
               ctx.clock->now_s() < custom_deadline;
    };

    auto maybe_recenter_water = [&](double aim_cam_dx_720, bool body_skew_suspect = false) {
        if (!cfg.recenter_water_after_catch || ctx.should_stop()) return;
        const FixedRecenterResult rc = recenter_camera_on_water(
            ctx, stick, water_anchor, aim_cam_dx_720, cfg.use_onnx, cfg.recenter_tol_norm);
        if (rc.attempted) {
            fixed_fish_tracker.reset();
            if (rc.aligned) {
                detail::emit_info(ctx, "钓后视角已对准水面（步数=" + std::to_string(rc.steps_taken) + "，水面=" +
                                           std::to_string(static_cast<int>(std::lround(rc.final_water_ratio * 100.0))) + "%）");
            }
        }
        const bool large_horiz = (rc.total_abs_dx_720 >= kFixedBodyAlignLargeYawDx720) ||
                                 (std::abs(aim_cam_dx_720) >= kFixedBodyAlignLargeYawDx720);
        if (has_more_casts_planned() && (body_skew_suspect || large_horiz)) {
            if (align_fixed_spot_body_to_camera(ctx, stick, rc, water_anchor, true, res.casts_attempted, body_align_state).triggered) {
                fixed_fish_tracker.reset();
                detail::emit_info(ctx, "视角对准水面后已受控原地微拨对齐角色朝向（0.06s/35%）");
            }
        }
    };

    auto prune_avoid_spots = [&](double now_s) {
        std::erase_if(avoid_spots, [&](const FixedAvoidSpot& sp) { return sp.expire_at_s <= now_s; });
    };
    auto maybe_emit_periodic_funnel = [&]() {
        if (funnel.should_emit_periodic(10)) {
            funnel.mark_periodic_emitted();
            detail::emit_info(ctx, funnel.format_periodic_cn(ctx.clock->now_s() - start_t));
        }
    };
    detail::FishSessionMetricGuard session_guard(ctx, "fixed_fishing", "spot", start_t, [&]() {
        return fishing_core::make_fixed_session_end_metric(res, radiant_catches);
    });

    auto check_custom_stop = [&]() -> std::optional<FishingStopReason> {
        if (!use_custom_stop) return std::nullopt;
        if (cfg.custom_target_catches > 0 && res.total_catches >= cfg.custom_target_catches) {
            res.message = "已钓够 " + std::to_string(cfg.custom_target_catches) + " 条";
            return FishingStopReason::CustomTargetCatchesReached;
        }
        if (ctx.clock->now_s() >= custom_deadline) {
            res.message = "已达到 " + std::to_string(static_cast<int>(std::lround(eff_max_minutes))) + " 分钟";
            return FishingStopReason::CustomDurationReached;
        }
        return std::nullopt;
    };

    detail::EatDiagnostics eat_diag{};
    auto try_fallback_eat = [&](bool force, const ImageView& ref_frame = {}) -> std::optional<FishingStopReason> {
        return fishing_core::run_fixed_fallback_eat(
            ctx, cfg, force, ref_frame, consecutive_eat_failures, res.eat_attempts, eat_diag, res.message);
    };

    // 统一收尾（early_dialogue 与常规 run_reel_loop 共享）：结算、漏斗计数、足迹领奖、镜头回正与自定义停机。
    auto finalize_fixed_catch_cycle = [&](ReelResult& rr, bool is_gold_shadow, double cast_cycle_t0,
                                          double aim_cam_dx, bool emit_cycle_telem, double bite_wait_ms,
                                          double reel_ms) -> bool {
        (void)bite_wait_ms;
        (void)reel_ms;
        detail::SettleReelOptions sopts{};
        sopts.ocr_catch_name = cfg.ocr_catch_name;
        sopts.radiant_screenshot = cfg.radiant_screenshot.enabled;
        sopts.strict_pond_result = false;
        sopts.max_dialogue_dismiss_clicks = 8;
        sopts.dialogue_dismiss_sleep_s = 0.45;
        if (use_custom_stop) sopts.deadline_s = custom_deadline;
        if (ctx.async_catch_settler != nullptr) {
            ctx.async_catch_settler->poll_apply_completed();
        }
        bool caught_ok = false;
        if (fishing_core::can_submit_async_catch_job(ctx, rr, sopts)) {
            caught_ok = true;
            ++res.total_catches;
            fishing_core::AsyncCatchJob job{};
            job.rr = std::move(rr);
            job.settle_opts = sopts;
            job.harvest_catalog = detail::resolve_fishing_harvest_catalog(ctx.resolver);
            job.mapper = *ctx.mapper;
            job.ocr_catch_name = cfg.ocr_catch_name;
            job.radiant_cfg = cfg.radiant_screenshot;
            job.task = std::string(session_guard.task());
            job.mode = std::string(session_guard.mode());
            job.session_id = session_guard.session_id();
            job.log_prefix = "第 " + std::to_string(res.casts_attempted) +
                             (use_custom_stop ? std::string() : ("/" + std::to_string(max_casts))) +
                             " 竿上鱼：";
            job.log_suffix = "｜累计上鱼 " + std::to_string(res.total_catches) +
                             " / 等咬超时 " + std::to_string(res.bite_timeouts) + " / 收线超时 " +
                             std::to_string(res.reel_timeouts) + " / 断线脱钩 " + std::to_string(res.escaped) +
                             " / 红线 " + std::to_string(res.red_events) + " / 补食 " +
                             std::to_string(res.eat_attempts);
            job.is_gold_shadow = is_gold_shadow;
            job.emit_metrics = true;
            job.casts = res.casts_attempted;
            job.catches = res.total_catches;
            job.red_events = res.red_events;
            job.eats = res.eat_attempts;
            job.escaped = res.escaped;
            job.bite_timeouts = res.bite_timeouts;
            job.reel_timeouts = res.reel_timeouts;
            job.timeouts = res.bite_timeouts + res.reel_timeouts;
            job.duration_s = session_guard.elapsed_s();
            FixedFishingResult* res_ptr = &res;
            int* rad_ptr = &radiant_catches;
            job.on_main_thread_apply = [res_ptr, rad_ptr](const detail::SettleReelResult& settled,
                                                          const std::optional<std::string>& recorded_name) {
                if (settled.outcome == detail::SettledReelOutcome::Caught) {
                    if (settled.is_new_catch) ++res_ptr->new_catches;
                    if (settled.is_radiant) ++(*rad_ptr);
                    if (recorded_name.has_value() && !recorded_name->empty()) {
                        ++res_ptr->harvest_counts[*recorded_name];
                    }
                } else {
                    if (res_ptr->total_catches > 0) --res_ptr->total_catches;
                    ++res_ptr->escaped;
                }
            };
            fishing_core::submit_async_catch_job(*ctx.async_catch_settler, std::move(job));
        } else {
            const detail::SettleReelResult settled = detail::settle_reel_outcome(ctx, rr, sopts);
            if (settled.outcome == detail::SettledReelOutcome::Stopped) {
                res.reason = FishingStopReason::Stopped;
                if (res.message.empty()) res.message = detail::fishing_stop_reason_cn(res.reason);
            } else if (settled.outcome != detail::SettledReelOutcome::Caught) {
                ++res.escaped;
                detail::emit_fish_cast_result(ctx, "fixed_fishing", "fixed", session_guard.session_id(),
                                              "escaped", res.escaped, res.bite_timeouts, res.reel_timeouts);
                detail::emit_warn(ctx, "第 " + std::to_string(res.casts_attempted) +
                                           (settled.confirmed_by_line_snap_ocr
                                                ? " 竿检测到断线/脱钩提示，不计入钓获条数"
                                                : " 竿未检测到有效渔获提示，按断线/脱钩处理不计入钓获条数"));
            } else {
                caught_ok = true;
                std::optional<std::string> fish_name;
                const std::string fname = fishing_core::apply_settled_catch_record(
                    ctx, cfg.ocr_catch_name, cfg.radiant_screenshot, rr, settled, "fixed",
                    res.total_catches, res.new_catches, radiant_catches, res.harvest_counts, &fish_name);
                detail::emit_ok(ctx, "第 " + std::to_string(res.casts_attempted) +
                                         (use_custom_stop ? std::string() : ("/" + std::to_string(max_casts))) +
                                         " 竿上鱼：" + fname + "｜累计上鱼 " + std::to_string(res.total_catches) +
                                         " / 等咬超时 " + std::to_string(res.bite_timeouts) + " / 收线超时 " +
                                         std::to_string(res.reel_timeouts) + " / 断线脱钩 " + std::to_string(res.escaped) +
                                         " / 红线 " + std::to_string(res.red_events) + " / 补食 " +
                                         std::to_string(res.eat_attempts));
                fishing_core::emit_settled_fish_catch_metric(
                    ctx, session_guard.task(), session_guard.mode(), session_guard.session_id(),
                    settled, fish_name, is_gold_shadow, res.casts_attempted, res.total_catches,
                    res.red_events, res.eat_attempts, res.escaped, res.bite_timeouts, res.reel_timeouts,
                    res.bite_timeouts + res.reel_timeouts, session_guard.elapsed_s());
            }
        }
        if (caught_ok) funnel.record_catch(); else funnel.record_hooked_lost();
        const double cycle_ms = std::max(0.0, (ctx.clock->now_s() - cast_cycle_t0) * 1000.0);
        funnel.record_stage_ms(FunnelStage::Cycle, cycle_ms);
        if (emit_cycle_telem) {
            PETIT_DBG_LOG(ctx, "[TELEM][CYCLE] algo=fixed outcome=" + std::string(caught_ok ? "caught" : "miss") +
                                   " total_ms=" + std::to_string(static_cast<int>(std::lround(cycle_ms))) +
                                   " wait_ms=" + std::to_string(static_cast<int>(std::lround(bite_wait_ms))) +
                                   " reel_ms=" + std::to_string(static_cast<int>(std::lround(reel_ms))));
            fixed_find_t0 = ctx.clock->now_s();
        }
        maybe_emit_periodic_funnel();
        consecutive_eat_failures = 0;
        if (caught_ok && cfg.auto_claim_footprints && !ctx.should_stop() &&
            !fishing_core::claim_footprints_after_catch(ctx, fp_state, res.footprints_claimed)) {
            res.reason = FishingStopReason::Stopped;
            res.message = "钓获后足迹领奖未能确认返回主世界 HUD，安全停止定点钓鱼";
            detail::emit_warn(ctx, res.message);
            return true;
        }
        maybe_recenter_water(aim_cam_dx, caught_ok);
        if (const auto stop_r = check_custom_stop(); stop_r.has_value()) {
            res.reason = *stop_r;
            detail::emit_info(ctx, "已满足自定义停止条件（" + res.message + "），定点自动钓鱼安全收尾");
            return true;
        }
        return false;
    };

    FixedWaitCallbacks wait_cbs{};
    wait_cbs.check_network = [&](const ImageView& fv, bool require_visual_hint,
                                 FishingStopReason& out_reason, std::string& out_code, std::string& out_msg) -> int {
        const int rc = check_fixed_network(fv, require_visual_hint);
        if (rc < 0) { out_reason = res.reason; out_code = res.error_code; out_msg = res.message; }
        return rc;
    };
    wait_cbs.try_eat = [&](bool force, const ImageView& ref_fv) { return try_fallback_eat(force, ref_fv); };
    wait_cbs.claim_footprints = [&](const ImageView& fv, bool is_startup) -> FixedWaitFootprintsStatus {
        const auto fp_r = detail::maybe_claim_hud_footprints_scheduled(
            ctx, fv, fp_state, is_startup ? FootprintsBoundaryKind::Startup : FootprintsBoundaryKind::PatrolGap);
        res.footprints_claimed = fp_state.total_claimed;
        if (!fp_r.triggered) return FixedWaitFootprintsStatus::NotTriggered;
        return fp_r.returned_to_hud ? FixedWaitFootprintsStatus::ClaimedReturnedHud
                                    : FixedWaitFootprintsStatus::FailedReturnHud;
    };
    wait_cbs.prepare_before_first_cast = [&](const ImageView& fv) -> bool {
        if (res.casts_attempted != 0) return false;
        detail::ensure_rod_equipped(ctx, fv);
        return !ctx.should_stop() && detail::maybe_untrack_left_memo(ctx, fv);
    };

    // 统一处理 AimCastOutcome 致命停机状态（Stopped / CaptureFailed / 非早停的 CastRejected）。
    auto check_aim_fatal = [&](const AimCastOutcome& ar, bool allow_knob_skip) -> bool {
        if (ctx.should_stop() || ar.status == AimCastStatus::Stopped) { res.reason = FishingStopReason::Stopped; return true; }
        if (ar.status == AimCastStatus::CaptureFailed) {
            res.reason = FishingStopReason::CaptureFailed; res.message = "瞄准期间截屏失败，中止本轮抛竿"; return true;
        }
        if ((ar.status == AimCastStatus::CastRejected || ar.cast_rejected) &&
            !(allow_knob_skip && ar.invalid_knob_early_abort)) {
            funnel.record_verify_reject();
            res.reason = FishingStopReason::RejectCastSpot;
            res.message = "当前位置无法钓鱼，已停机";
            detail::emit_warn(ctx, res.message);
            return true;
        }
        return false;
    };

    // 等咬超时与收线超时共享收尾：指标上报、漏斗计数、周期日志、镜头回正与寻鱼计时重置。
    auto finish_timeout_cycle = [&](const char* kind, double cast_cycle_t0, double aim_cam_dx,
                                    const std::string& extra_telem, const std::string& warn_msg, bool retract) {
        (void)extra_telem;
        detail::emit_fish_cast_result(ctx, "fixed_fishing", "fixed", session_guard.session_id(),
                                      kind, res.escaped, res.bite_timeouts, res.reel_timeouts);
        const double cyc_ms = std::max(0.0, (ctx.clock->now_s() - cast_cycle_t0) * 1000.0);
        funnel.record_stage_ms(FunnelStage::Cycle, cyc_ms);
        PETIT_DBG_LOG(ctx, "[TELEM][CYCLE] algo=fixed outcome=" + std::string(kind) +
                               " total_ms=" + std::to_string(static_cast<int>(std::lround(cyc_ms))) + extra_telem);
        maybe_emit_periodic_funnel();
        detail::emit_warn(ctx, warn_msg);
        if (retract) (void)fishing_core::retract_cast_and_wait(ctx);
        maybe_recenter_water(aim_cam_dx);
        fixed_find_t0 = ctx.clock->now_s();
    };

    // 抛竿未确认或提前退回空闲后的统一复查（断网 / 意外对话 / 体力恢复），返回 -1 停机 / 1 跳过回正 / 0 继续回正。
    auto recover_post_cancel = [&](const std::optional<FishShadow>& reacquire_target,
                                   const FixedWaterScene& scene_ref) -> int {
        auto after = ctx.frames->capture();
        if (!after.ok()) return 0;
        const ImageView av = after.value.view();
        if (const int net_rc = check_fixed_network(av, /*require_visual_hint=*/false); net_rc != 0) {
            return net_rc < 0 ? -1 : 1;
        }
        if (recover_from_accidental_dialogue(ctx, nullptr, 12.0, /*relock_pitch_after=*/false, &av).was_blocked) {
            return 1;
        }
        if (ctx.food != nullptr) {
            const auto fst = ctx.food->inspect(av, *ctx.mapper);
            if (fst.hunger_zero || fst.low_stamina_toast) {
                if (const auto stop_r = try_fallback_eat(/*force=*/true, av); stop_r.has_value()) {
                    res.reason = *stop_r;
                    return -1;
                }
                if (reacquire_target.has_value() && scene_ref.kind != FixedWaterKind::Unknown && !ctx.should_stop()) {
                    const auto live_fn = make_fixed_spot_live_fish_fn(ctx, scene_ref, cfg.use_onnx, cfg.target_quality);
                    (void)reacquire_nearby_fish(
                        ctx, *reacquire_target, live_fn, nullptr, kReacquireFishRadiusPx720, 3, 0.15);
                }
            }
        }
        return 0;
    };

    for (int step = 0; step < max_loop_steps && (use_custom_stop || res.casts_attempted < max_casts); ++step) {
        PETIT_OP_ROUND(ctx);
        if (ctx.should_stop()) {
            res.reason = FishingStopReason::Stopped;
            break;
        }
        if (const auto stop_r = check_custom_stop(); stop_r.has_value()) {
            res.reason = *stop_r;
            detail::emit_info(ctx, "已满足自定义停止条件（" + res.message + "），定点自动钓鱼安全收尾");
            break;
        }

        const bool strict_shadow_mode = cfg.auto_aim && cfg.require_fish_shadow;
        double session_aim_cam_dx = 0.0;
        std::optional<Point> bobber_hint;
        bool target_is_gold_shadow = false;
        bool cast_confirmed = false;
        std::optional<FishShadow> last_aimed_fish;
        FixedWaterScene active_scene{};

        if (strict_shadow_mode) {
            prune_avoid_spots(ctx.clock->now_s());
            wait_state.last_call_check_t = last_call_check_t;
            const FixedWaitFishResult wr = wait_for_fish_shadow(
                ctx, cfg, stick, water_anchor, fixed_fish_tracker, avoid_spots,
                use_custom_stop, custom_deadline, wait_state, wait_cbs);
            last_call_check_t = wait_state.last_call_check_t;

            if (wr.status != FixedWaitStatus::Found && wr.status != FixedWaitStatus::AlreadyCast) {
                switch (wr.status) {
                case FixedWaitStatus::Stopped:
                    res.reason = FishingStopReason::Stopped;
                    if (!wr.message.empty()) { res.message = wr.message; detail::emit_warn(ctx, res.message); }
                    break;
                case FixedWaitStatus::CustomDurationReached:
                    res.reason = FishingStopReason::CustomDurationReached;
                    res.message = "已达到 " + std::to_string(static_cast<int>(std::lround(eff_max_minutes))) + " 分钟";
                    detail::emit_info(ctx, "已满足自定义停止条件（" + res.message + "），定点自动钓鱼安全收尾");
                    break;
                case FixedWaitStatus::BagFullOrToolBroken:
                    res.reason = FishingStopReason::BagFullOrToolBroken; res.message = wr.message; break;
                case FixedWaitStatus::OutOfStaminaNoFood: res.reason = FishingStopReason::OutOfStaminaNoFood; break;
                case FixedWaitStatus::EatCircuitBroken: res.reason = FishingStopReason::EatCircuitBroken; break;
                case FixedWaitStatus::NetworkFatal:
                    res.reason = FishingStopReason::NetworkFatal; res.error_code = wr.error_code; res.message = wr.message; break;
                case FixedWaitStatus::CaptureFailed:
                    res.reason = FishingStopReason::CaptureFailed; res.message = wr.message; break;
                default: break;
                }
                break;
            }
            if (wr.status == FixedWaitStatus::AlreadyCast) {
                cast_confirmed = true;
            } else {
                active_scene = wr.scene;
                FishShadow target_fish = wr.target_track.latest;
                std::optional<std::pair<double, double>> init_vel =
                    cast_prof.predictive_lead ? wr.init_vel : std::nullopt;
                const int next_cast = res.casts_attempted + 1;
                {
                    JsonValue shot_meta = JsonValue::object();
                    shot_meta.set("count", std::max(1, wr.visible_shadow_count));
                    shot_meta.set("quality", std::string(fish_quality_to_string(target_fish.quality)));
                    shot_meta.set("target", std::string(cfg.target_quality));
                    shot_meta.set("water_kind", std::string(fixed_water_kind_to_string(active_scene.kind)));
                    shot_meta.set("water_ratio", active_scene.water_ratio);
                    detail::emit_shot(ctx, "fish", "shadow_seen", "shadow_seen", &shot_meta);
                }

                bool aimed_released = false, fatal_abort = false, clamped_retried = false;
                bool invalid_knob_aborted = false, stamina_retried = false;
                const bool strict_hit_flag = has_effective_bobber_detector(ctx);
                const bool guard_bazaar_comp = (active_scene.kind == FixedWaterKind::BazaarCanal);

                while (!ctx.should_stop()) {
                    const auto live_fish_fn =
                        make_fixed_spot_live_fish_fn(ctx, active_scene, cfg.use_onnx, cfg.target_quality);
                    const LocalFishDetectFn local_fish_fn =
                        make_fixed_spot_local_fish_fn(ctx, active_scene, cfg.use_onnx, cfg.target_quality);
                    detail::emit_info(ctx, "第 " + std::to_string(next_cast) +
                                               (use_custom_stop ? std::string() : ("/" + std::to_string(max_casts))) +
                                               " 竿：已双帧确认鱼影（水域=" +
                                               std::string(fixed_water_kind_to_string(active_scene.kind)) +
                                               "，策略=" + std::string(cast_strategy_to_string(cfg.cast_strategy)) +
                                               "），瞄准 (" + std::to_string(target_fish.cx) + "," +
                                               std::to_string(target_fish.cy) + ")……");

                    const AimCastOutcome ar = aim_and_cast_reticle_guarded(
                        ctx, {target_fish.cx, target_fish.cy}, cfg.cast_hold_s, /*timeout_s=*/4.5,
                        strict_hit_flag, /*cancel_down=*/true, OceanSide::None, guard_bazaar_comp,
                        guard_bazaar_comp ? active_scene.water_mask_small.view() : ImageView{},
                        live_fish_fn, init_vel, cfg.cast_strategy, local_fish_fn, {}, cfg.use_onnx);

                    if (check_aim_fatal(ar, !clamped_retried)) {
                        fatal_abort = true;
                        break;
                    }
                    if (ar.status == AimCastStatus::CastRejected || ar.cast_rejected) {
                        clamped_retried = true;
                        invalid_knob_aborted = true;
                        avoid_spots.push_back({{target_fish.cx, target_fish.cy}, ctx.clock->now_s() + 3.0});
                        funnel.record_aim_cancel();
                        detail::emit_warn(ctx, "抛竿摇杆红球早停，暂避当前鱼影 3s 并继续等鱼（绝不移动站位）");
                        break;
                    }
                    if (ar.status == AimCastStatus::StaminaExhausted || ar.stamina_exhausted) {
                        if (const auto stop_r = try_fallback_eat(/*force=*/true, ar.last_frame.view());
                            stop_r.has_value()) {
                            res.reason = *stop_r;
                            fatal_abort = true;
                            break;
                        }
                        if (!stamina_retried && !ctx.should_stop()) {
                            stamina_retried = true;
                            if (const auto re = reacquire_nearby_fish(
                                    ctx, target_fish, live_fish_fn, nullptr, kReacquireFishRadiusPx720, 3, 0.15);
                                re.has_value()) {
                                target_fish = re->fish;
                                init_vel.reset();
                                detail::emit_info(ctx, "补食后原地重锁邻近鱼影 (" + std::to_string(target_fish.cx) +
                                                           "," + std::to_string(target_fish.cy) + ")，继续瞄准抛竿……");
                                continue;
                            }
                        }
                        break;
                    }
                    if (ar.status == AimCastStatus::Clamped) {
                        if (!clamped_retried && !ctx.should_stop()) {
                            clamped_retried = true;
                            if (ar.final_fish.x > 0 || ar.final_fish.y > 0) {
                                target_fish.cx = ar.final_fish.x;
                                target_fish.cy = ar.final_fish.y;
                            }
                            center_camera_yaw_only(ctx, stick, target_fish, live_fish_fn, session_aim_cam_dx,
                                                   std::min(cast_prof.clamp_retry_cam_max_total_dx, 260.0),
                                                   std::min(cast_prof.clamp_retry_cam_max_iters, 2),
                                                   cfg.cast_strategy);
                            if (auto rc_cap = ctx.frames->capture(); rc_cap.ok() && !rc_cap.value.empty()) {
                                const FixedWaterScene refreshed = detect_fixed_spot_scene_only(
                                    ctx, rc_cap.value.view(), cfg.use_onnx, water_anchor.anchor_kind);
                                if (refreshed.kind != FixedWaterKind::Unknown) active_scene = refreshed;
                            }
                            init_vel.reset();
                            continue;
                        }
                        avoid_spots.push_back({{target_fish.cx, target_fish.cy}, ctx.clock->now_s() + 3.0});
                        funnel.record_aim_cancel();
                        detail::emit_info(ctx, "鱼影超距触限，暂避该坐标 3s 并继续等待更近鱼影（绝不盲抛）");
                        break;
                    }
                    if (ar.cast_released) {
                        aimed_released = true;
                        last_aimed_fish = target_fish;
                        target_is_gold_shadow = target_fish.is_gold;
                        if (ar.final_bobber.x > 0 || ar.final_bobber.y > 0) bobber_hint = ar.final_bobber;
                        detail::emit_info(ctx, "第 " + std::to_string(next_cast) + " 竿：浮标锁鱼抛竿");
                        break;
                    }
                    funnel.record_aim_cancel();
                    detail::emit_info(ctx, "第 " + std::to_string(next_cast) +
                                               " 竿未锁中目标鱼影，已安全取消抛竿（绝不无鱼盲抛）");
                    break;
                }

                if (fatal_abort) break;
                if (!aimed_released) {
                    maybe_recenter_water(session_aim_cam_dx, invalid_knob_aborted);
                    fixed_fish_tracker.reset();
                    continue;
                }
            }
        } else {
            // 经典兼容模式（auto_aim=false 直抛，或 auto_aim=true && require_fish_shadow=false 兼容无鱼直抛）。
            const double cap_t0 = ctx.clock->now_s();
            auto cap = ctx.frames->capture();
            if (!cap.ok()) { res.reason = FishingStopReason::CaptureFailed; res.message = cap.error; break; }
            const double fv_cap_t = ctx.clock->now_s();
            funnel.record_stage_s(FunnelStage::Capture, std::max(0.0, fv_cap_t - cap_t0));
            const ImageView fv = cap.value.view();

            if (detail::dismiss_incoming_call_if_present(ctx, fv, last_call_check_t, 1.5)) continue;
            if (const int net_rc = check_fixed_network(fv, /*require_visual_hint=*/true); net_rc < 0) break;
            else if (net_rc > 0) continue;
            if (is_bag_full_texts(fishing_core::ocr_texts(ctx, fv, ctx.mapper->roi("center_toast")))) {
                res.reason = FishingStopReason::BagFullOrToolBroken;
                res.message = "检测到背包已满或鱼竿耐久/鱼饵不足";
                break;
            }
            if (recover_from_accidental_dialogue(ctx, nullptr, 12.0, /*relock_pitch_after=*/false, &fv).was_blocked) {
                continue;
            }
            const bool idle_now = fishing_core::is_idle_hud(ctx, fv);
            if (!idle_now) {
                if (const int net_rc = check_fixed_network(fv, /*require_visual_hint=*/false); net_rc < 0) break;
                else if (net_rc > 0) continue;
                if (detail::dismiss_blocking_overlay_if_safe(ctx, fv)) continue;
            }
            if (wait_cbs.prepare_before_first_cast(fv)) continue;
            if (cfg.auto_claim_footprints && idle_now && !ctx.should_stop() &&
                (!wait_state.startup_fp_checked || (fv_cap_t - wait_state.last_fp_poll_t) >= 3.0)) {
                const bool is_startup = !wait_state.startup_fp_checked;
                wait_state.startup_fp_checked = true;
                wait_state.last_fp_poll_t = fv_cap_t;
                const auto fp_st = wait_cbs.claim_footprints(fv, is_startup);
                if (fp_st == FixedWaitFootprintsStatus::FailedReturnHud) {
                    res.reason = FishingStopReason::Stopped;
                    res.message = "足迹领奖后未能确认返回主世界 HUD，安全停止定点钓鱼";
                    detail::emit_warn(ctx, res.message);
                    break;
                }
                if (fp_st == FixedWaitFootprintsStatus::ClaimedReturnedHud) continue;
            }
            bool zero_stamina = false;
            if (ctx.food != nullptr) {
                const FoodStatus fst = ctx.food->inspect(fv, *ctx.mapper);
                zero_stamina = fst.hunger_zero || fst.low_stamina_toast;
                if (zero_stamina) {
                    if (const auto stop_r = try_fallback_eat(/*force=*/false, fv); stop_r.has_value()) {
                        res.reason = *stop_r;
                        break;
                    }
                    continue;
                }
            }

            cast_confirmed = (!idle_now && !zero_stamina && ctx.hud_probe != nullptr);
            if (!cast_confirmed) {
                bool aimed_released = false, attempted_aim = false;
                const int next_cast = res.casts_attempted + 1;
                if (cfg.auto_aim && has_effective_bobber_detector(ctx)) {
                    const FixedSpotDetection det = detect_fixed_spot_scene_and_fish(
                        ctx, fv, cfg.use_onnx, cfg.target_quality, water_anchor.anchor_kind, false);
                    active_scene = det.scene;
                    if (!water_anchor.initialized && det.scene.water_ratio >= 0.05) {
                        water_anchor = build_fixed_water_anchor(det.scene);
                    }
                    const double s = std::max(0.25, ctx.mapper->scale());
                    (void)fixed_fish_tracker.update(
                        fv_cap_t, det.shadows, s, det.scene.water_mask_small.view(), fv.width(), fv.height());
                    const Rect safe_f = ctx.mapper->safe_rect();
                    const Point player_pt{
                        static_cast<int>(std::lround(safe_f.x + safe_f.w * 0.5)),
                        static_cast<int>(std::lround(safe_f.y + 410.0 * s)),
                    };
                    if (!det.shadows.empty()) {
                        FishShadow target_fish = det.shadows.front();
                        const double max_bearing_deg =
                            load_fishing_tuning_profile(ctx.resolver)->cast_aim.fixed_fishing.max_fish_bearing_deg;
                        if (const auto best = select_fixed_spot_target_fish(
                                fixed_fish_tracker, player_pt, cfg.target_quality, s, false, true, {}, 0.0,
                                max_bearing_deg);
                            best.has_value()) {
                            target_fish = best->latest;
                        }
                        attempted_aim = true;
                        const AimCastOutcome ar = aim_and_cast_reticle_guarded(
                            ctx, {target_fish.cx, target_fish.cy}, cfg.cast_hold_s, /*timeout_s=*/4.5,
                            /*strict_hit=*/false, /*cancel_down=*/true, OceanSide::None, false, {},
                            make_fixed_spot_live_fish_fn(ctx, active_scene, cfg.use_onnx, cfg.target_quality),
                            std::nullopt, cfg.cast_strategy,
                            make_fixed_spot_local_fish_fn(ctx, active_scene, cfg.use_onnx, cfg.target_quality),
                            {}, cfg.use_onnx);
                        if (check_aim_fatal(ar, false)) break;
                        if (ar.status == AimCastStatus::StaminaExhausted || ar.stamina_exhausted) {
                            if (const auto stop_r = try_fallback_eat(/*force=*/true, ar.last_frame.view());
                                stop_r.has_value()) {
                                res.reason = *stop_r;
                                break;
                            }
                            continue;
                        }
                        aimed_released = ar.cast_released;
                        if (ar.cancelled && !aimed_released) {
                            funnel.record_aim_cancel();
                            maybe_recenter_water(session_aim_cam_dx, ar.invalid_knob_early_abort);
                            continue;
                        }
                        if (aimed_released) {
                            target_is_gold_shadow = target_fish.is_gold;
                            if (ar.final_bobber.x > 0 || ar.final_bobber.y > 0) bobber_hint = ar.final_bobber;
                        }
                    } else {
                        detail::emit_info(ctx, "第 " + std::to_string(next_cast) + "/" + std::to_string(max_casts) +
                                                   " 竿：未发现目标鱼影，按兼容直抛模式抛竿");
                    }
                } else {
                    detail::emit_info(ctx, "第 " + std::to_string(next_cast) + "/" + std::to_string(max_casts) +
                                               " 竿：正在蓄力抛竿……");
                    if (cfg.recenter_water_after_catch && !water_anchor.initialized) {
                        const FixedWaterScene init_sc =
                            detect_fixed_spot_scene_only(ctx, fv, cfg.use_onnx, water_anchor.anchor_kind);
                        if (init_sc.water_ratio >= 0.05) water_anchor = build_fixed_water_anchor(init_sc);
                    }
                }
                if (!aimed_released && !attempted_aim) {
                    PETIT_OP_SPAN(common::OpCategory::Action, "cast");
                    if (ctx.touch->down(0, cast_pt.x, cast_pt.y)) {
                        ctx.clock->sleep_s(cfg.cast_hold_s);
                        if (!ctx.touch->up(0)) ctx.touch->release_all();
                    } else {
                        continue;
                    }
                } else if (!aimed_released) {
                    maybe_recenter_water(session_aim_cam_dx, false);
                    continue;
                }
            }
        }

        if (!cast_confirmed) {
            const double confirm_start = ctx.clock->now_s();
            const double confirm_deadline = confirm_start + cfg.cast_confirm_timeout_s;
            bool need_retry_loop = false, should_abort = false;
            for (int poll_idx = 0; ctx.clock->now_s() <= confirm_deadline; ++poll_idx) {
                if (poll_idx > 0) ctx.clock->sleep_s(cfg.cast_confirm_poll_s);
                if (ctx.should_stop()) { res.reason = FishingStopReason::Stopped; should_abort = true; break; }
                auto c = ctx.frames->capture();
                if (!c.ok()) { res.reason = FishingStopReason::CaptureFailed; res.message = c.error; should_abort = true; break; }
                if (ctx.hud_probe != nullptr && !fishing_core::is_idle_hud(ctx, c.value.view())) {
                    cast_confirmed = true;
                    break;
                }
                if (ctx.hud_probe == nullptr || poll_idx >= 2 || (ctx.clock->now_s() - confirm_start) >= 0.08) {
                    const auto ttexts = fishing_core::ocr_texts(ctx, c.value.view(), ctx.mapper->roi("center_toast"));
                    if (is_bag_full_texts(ttexts)) {
                        res.reason = FishingStopReason::BagFullOrToolBroken; should_abort = true; break;
                    }
                    if (is_reject_cast_texts(ttexts)) {
                        funnel.record_verify_reject();
                        res.reason = FishingStopReason::RejectCastSpot;
                        res.message = "当前位置无法钓鱼，已停机";
                        should_abort = true;
                        break;
                    }
                    if (is_no_stamina_texts(ttexts)) {
                        if (const auto stop_r = try_fallback_eat(/*force=*/true, c.value.view()); stop_r.has_value()) {
                            res.reason = *stop_r; should_abort = true;
                        } else {
                            need_retry_loop = true;
                        }
                        break;
                    }
                    if (ctx.hud_probe == nullptr) { cast_confirmed = true; break; }
                }
            }
            if (should_abort) break;
            if (need_retry_loop) continue;
            if (!cast_confirmed) {
                ++res.cancelled_casts;
                funnel.record_empty_cast();
                detail::emit_warn(ctx, "抛竿未确认生效（已取消/未离手，累计 " +
                                           std::to_string(res.cancelled_casts) + " 次），检查弹窗与体力后重试");
                const int rec = recover_post_cancel(std::nullopt, active_scene);
                if (rec < 0) break;
                if (rec == 0) maybe_recenter_water(session_aim_cam_dx, false);
                continue;
            }
        }

        ++res.casts_attempted;
        funnel.record_cast();
        const double cast_cycle_t0 = ctx.clock->now_s();
        const double find_ms = std::max(0.0, (cast_cycle_t0 - fixed_find_t0) * 1000.0);
        funnel.record_stage_ms(FunnelStage::FindFish, find_ms);
        PETIT_DBG_LOG(ctx, "[TELEM][FIND] algo=fixed cast=" + std::to_string(res.casts_attempted) +
                               " find_ms=" + std::to_string(static_cast<int>(std::lround(find_ms))));

        // Stage 2：30Hz 等咬钩（统一复用 fishing_core::wait_for_bite_30hz）。
        fishing_core::WaitBiteOptions wopts{};
        wopts.timeout_s = cfg.bite_timeout_s;
        wopts.deadline_s = use_custom_stop ? custom_deadline : 1e18;
        wopts.cancel_grace_s = cfg.bite_cancel_grace_s;
        wopts.bobber_hint = bobber_hint;
        wopts.emit_metrics_and_shots = true;
        wopts.use_knock_audio = cfg.use_knock_audio;
        wopts.retract_with_wait_on_knock_silence = true;
        wopts.calm_baseline_delay_s = 0.20;
        wopts.cast_number = res.casts_attempted;
        fishing_core::WaitBiteResult wr = fishing_core::wait_for_bite_30hz(ctx, wopts, last_call_check_t);

        if (wr.outcome == fishing_core::WaitBiteOutcome::Stopped) { res.reason = FishingStopReason::Stopped; break; }
        if (wr.outcome == fishing_core::WaitBiteOutcome::CaptureFailed) {
            res.reason = FishingStopReason::CaptureFailed; res.message = wr.error_msg; break;
        }
        if (wr.outcome == fishing_core::WaitBiteOutcome::DurationExpired) {
            res.reason = FishingStopReason::CustomDurationReached;
            res.message = "已达到 " + std::to_string(static_cast<int>(std::lround(eff_max_minutes))) + " 分钟";
            detail::emit_info(ctx, "已满足自定义停止条件（" + res.message + "），正在收竿并安全收尾");
            (void)fishing_core::retract_cast_and_wait(ctx);
            break;
        }
        funnel.record_stage_s(FunnelStage::WaitBite, wr.wait_s);
        if (wr.outcome == fishing_core::WaitBiteOutcome::CastCancelled) {
            ++res.cancelled_casts;
            funnel.record_pre_bite_escape();
            funnel.record_stage_s(FunnelStage::Cycle, std::max(0.0, ctx.clock->now_s() - cast_cycle_t0));
            maybe_emit_periodic_funnel();
            detail::emit_warn(ctx, "第 " + std::to_string(res.casts_attempted) +
                                       " 竿提前回到空闲态（累计取消 " + std::to_string(res.cancelled_casts) + " 次）");
            const int rec = recover_post_cancel(last_aimed_fish, active_scene);
            if (rec < 0) break;
            if (rec == 0) maybe_recenter_water(session_aim_cam_dx);
            continue;
        }
        if (wr.outcome == fishing_core::WaitBiteOutcome::EarlyDialogue) {
            ReelResult rr{};
            rr.outcome = ReelOutcome::NewCatch;
            rr.dialogue_frame = std::move(wr.early_frame);
            if (finalize_fixed_catch_cycle(rr, target_is_gold_shadow, cast_cycle_t0, session_aim_cam_dx, false, 0.0, 0.0)) break;
            continue;
        }
        if (wr.outcome != fishing_core::WaitBiteOutcome::Bite) {
            if (auto tc = ctx.frames->capture(); tc.ok() && !tc.value.empty()) {
                if (const int net_rc = check_fixed_network(tc.value.view(), /*require_visual_hint=*/false); net_rc < 0) break;
                else if (net_rc > 0) continue;
            }
            ++res.bite_timeouts;
            funnel.record_empty_cast();
            PETIT_DBG_LOG(ctx, "[TELEM][BITE] algo=fixed outcome=timeout wait_ms=" +
                                   std::to_string(static_cast<int>(std::lround(wr.wait_s * 1000.0))));
            finish_timeout_cycle(
                "bite_timeout", cast_cycle_t0, session_aim_cam_dx, "",
                "第 " + std::to_string(res.casts_attempted) +
                    " 竿抛钩等咬超时（未出现黄钩咬钩图标），收竿重试（累计等咬超时 " + std::to_string(res.bite_timeouts) + " 次）",
                /*retract=*/true);
            continue;
        }

        // Stage 3：收竿与红线控线。
        const double bite_wait_ms = wr.wait_s * 1000.0;
        PETIT_DBG_LOG(ctx, "[TELEM][BITE] algo=fixed outcome=bite wait_ms=" +
                               std::to_string(static_cast<int>(std::lround(bite_wait_ms))));
        const double reel_t0 = ctx.clock->now_s();
        detail::emit_info(ctx, "第 " + std::to_string(res.casts_attempted) + " 竿检测到咬钩，开始收线控线……");
        ReelResult rr = run_reel_loop(ctx, cfg, illum_cache, wr.calm_button_baseline.view(), &net_guard);
        const double reel_ms = std::max(0.0, (ctx.clock->now_s() - reel_t0) * 1000.0);
        funnel.record_stage_ms(FunnelStage::Reel, reel_ms);
        res.red_events += rr.red_events;
        res.pulse_taps += rr.pulse_taps;
        if (rr.outcome == ReelOutcome::Stopped) { res.reason = FishingStopReason::Stopped; break; }
        if (rr.outcome == ReelOutcome::NetworkFatal) {
            res.reason = FishingStopReason::NetworkFatal;
            res.error_code = rr.network_error_code;
            res.message = rr.network_message.empty() ? "收线期间检测到致命断线弹窗，已安全停止" : rr.network_message;
            break;
        }
        if (rr.outcome == ReelOutcome::NetworkRecovered) {
            detail::emit_info(ctx, "收线期间检测到网络断线弹窗并已自动重连恢复，继续下一竿");
            continue;
        }
        if (rr.outcome == ReelOutcome::CaptureFailed) {
            res.reason = FishingStopReason::CaptureFailed; res.message = "收线过程中截屏失败"; break;
        }
        if (rr.outcome == ReelOutcome::Timeout) {
            if (!rr.end_frame.empty()) {
                if (const int net_rc = check_fixed_network(rr.end_frame.view(), /*require_visual_hint=*/false); net_rc < 0) break;
                else if (net_rc > 0) continue;
            }
            ++res.reel_timeouts;
            funnel.record_hooked_lost();
            // Wave5 / Wave14 提前退环时若浮漂仍留在水中（非空闲 HUD），必须主动收线恢复空闲态避免下竿卡死。
            const bool need_retract =
                !rr.end_frame.empty() && !fishing_core::is_idle_hud(ctx, rr.end_frame.view());
            finish_timeout_cycle(
                "reel_timeout", cast_cycle_t0, session_aim_cam_dx,
                " wait_ms=" + std::to_string(static_cast<int>(std::lround(bite_wait_ms))) +
                    " reel_ms=" + std::to_string(static_cast<int>(std::lround(reel_ms))),
                "第 " + std::to_string(res.casts_attempted) +
                    " 竿收线拉鱼超时，鱼已脱钩（累计收线超时 " + std::to_string(res.reel_timeouts) +
                    " 次，成功 " + std::to_string(res.total_catches) + " 条）",
                /*retract=*/need_retract);
            continue;
        }

        // Stage 4：统一结算、足迹领奖、镜头回正与自定义停止检查。
        if (finalize_fixed_catch_cycle(rr, target_is_gold_shadow, cast_cycle_t0, session_aim_cam_dx,
                                       true, bite_wait_ms, reel_ms)) {
            break;
        }
    }

    if (!use_custom_stop && res.reason == FishingStopReason::CompletedMaxCasts && res.casts_attempted < max_casts) {
        res.reason = FishingStopReason::LoopLimitReached;
    }
    ctx.touch->release_all();
    if (ctx.async_catch_settler != nullptr) {
        ctx.async_catch_settler->drain();
    }
    res.footprints_claimed = fp_state.total_claimed;
    fishing_core::append_fixed_result_summary(res, radiant_catches);
    if (res.message.empty()) res.message = detail::fishing_stop_reason_cn(res.reason);
    if (funnel.casts() > 0 || funnel.verify_rejects() > 0) {
        detail::emit_info(ctx, funnel.format_summary_cn(ctx.clock->now_s() - start_t));
        funnel.emit_summary_metric(ctx, "PetitFixedFishing");
    }
    session_guard.finish(detail::fishing_stop_reason_to_metric_status(res.reason),
                         detail::resolve_fishing_interrupt_reason(res.reason, eat_diag.reason));
    return res;
}
} // namespace petit
