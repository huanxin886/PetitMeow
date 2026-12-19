#include "fishing_core.hpp"

#include <algorithm>
#include <cmath>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "petit/common/runtime/telemetry.hpp"
#include "petit/fishing_funnel.hpp"
#include "petit/harvest_catalog.hpp"
#include "petit/json_lite.hpp"
#include "petit/radiant_screenshot.hpp"
#include "petit/route_metrics.hpp"
#include "petit/task_recovery.hpp"
#include "petit/touch_guard.hpp"

namespace petit {

namespace {

double round_metric(double v, int digits) {
    if (!std::isfinite(v)) return 0.0;
    double scale = 1.0;
    for (int i = 0; i < digits; ++i) scale *= 10.0;
    const double r = std::round(v * scale) / scale;
    return (r == 0.0) ? 0.0 : r;
}

} // namespace

namespace fishing_core {

detail::FishSessionEndMetric make_patrol_session_end_metric(const PatrolFishingResult& res,
                                                            const PatrolSessionStats& stats) {
    detail::FishSessionEndMetric m{};
    m.interrupt_reason = res.interrupt_reason;
    m.casts = res.casts_attempted;
    m.catches = res.total_catches;
    m.radiant_catches = res.radiant_catches;
    m.new_catches = res.new_catches;
    m.red_events = res.red_events;
    m.eats = res.eat_attempts;
    m.escaped = stats.escaped;
    m.bite_timeouts = stats.bite_timeouts;
    m.reel_timeouts = stats.reel_timeouts;
    m.timeouts = stats.timeouts();
    return m;
}

detail::FishSessionEndMetric make_fixed_session_end_metric(const FixedFishingResult& res,
                                                           int radiant_catches) {
    detail::FishSessionEndMetric m{};
    m.casts = res.casts_attempted;
    m.catches = res.total_catches;
    m.radiant_catches = radiant_catches;
    m.new_catches = res.new_catches;
    m.red_events = res.red_events;
    m.eats = res.eat_attempts;
    m.escaped = res.escaped;
    m.bite_timeouts = res.bite_timeouts;
    m.reel_timeouts = res.reel_timeouts;
    m.timeouts = res.bite_timeouts + res.reel_timeouts;
    return m;
}

void append_patrol_result_summary(PatrolFishingResult& res, std::string_view radiant_prefix) {
    res.summary = format_harvest_summary(res.harvest_counts, res.total_catches);
    if (res.radiant_catches > 0) {
        if (!res.summary.empty()) res.summary += "｜";
        res.summary += std::string(radiant_prefix) + std::to_string(res.radiant_catches);
    }
    if (res.footprints_claimed > 0) {
        if (!res.summary.empty()) res.summary += "｜";
        res.summary += "顺手领足迹 " + std::to_string(res.footprints_claimed) + " 项";
    }
}

void append_fixed_result_summary(FixedFishingResult& res, int radiant_catches) {
    res.summary = format_harvest_summary(res.harvest_counts, res.total_catches);
    if (radiant_catches > 0) {
        if (!res.summary.empty()) res.summary += "｜";
        res.summary += "【焕彩】×" + std::to_string(radiant_catches);
    }
    if (res.footprints_claimed > 0) {
        if (!res.summary.empty()) res.summary += "｜";
        res.summary += "顺手领足迹 " + std::to_string(res.footprints_claimed) + " 项";
    }
}

void finalize_patrol_session(TaskContext& ctx,
                             VirtualJoystick& stick,
                             PatrolFishingResult& res,
                             detail::FishSessionMetricGuard& session_guard,
                             bool session_interrupted,
                             bool network_fatal_triggered,
                             std::string_view default_timeout_msg,
                             const std::string& funnel_summary_cn) {
    stick.release_all();
    append_patrol_result_summary(res);
    if (!funnel_summary_cn.empty()) {
        detail::emit_info(ctx, funnel_summary_cn);
    }
    const bool manual_stopped = ctx.should_stop() && !network_fatal_triggered;
    if (manual_stopped) {
        res.ok = false;
        res.interrupt_reason.clear();
        res.message = "已手动停止";
    } else if (res.message.empty()) {
        res.message = std::string(default_timeout_msg);
    }
    const std::string_view final_status =
        manual_stopped ? "stopped" : ((!res.ok || session_interrupted) ? "interrupted" : "completed");
    session_guard.finish(
        final_status,
        (final_status == "interrupted") ? std::string_view(res.interrupt_reason) : std::string_view{});
}

void save_settled_radiant_screenshot(TaskContext& ctx,
                                     const RadiantScreenshotConfig& rcfg,
                                     const ReelResult& rr,
                                     const detail::SettleReelResult& settled,
                                     const std::optional<std::string>& fish_name,
                                     std::string_view mode_tag) {
    if (!rcfg.enabled || !settled.is_radiant) return;
    const ImageView primary_shot =
        (settled.is_new_catch && !rr.dialogue_frame.empty())
            ? rr.dialogue_frame.view()
            : (!settled.radiant_live_frame.empty()
                   ? settled.radiant_live_frame.view()
                   : (!rr.best_toast_full_frame.empty() ? rr.best_toast_full_frame.view()
                                                        : rr.end_frame.view()));
    const ImageView fallback_shot =
        !rr.end_frame.empty() ? rr.end_frame.view() : rr.dialogue_frame.view();
    (void)save_radiant_catch_screenshot(
        ctx, rcfg, primary_shot, fallback_shot, fish_name.value_or(""), mode_tag);
}

void emit_settled_fish_catch_metric(TaskContext& ctx,
                                    std::string_view task,
                                    std::string_view mode,
                                    std::string_view session_id,
                                    const detail::SettleReelResult& settled,
                                    const std::optional<std::string>& fish_name,
                                    bool is_gold_shadow,
                                    int casts,
                                    int catches,
                                    int red_events,
                                    int eats,
                                    int escaped,
                                    int bite_timeouts,
                                    int reel_timeouts,
                                    int timeouts,
                                    double duration_s) {
    detail::FishCatchMetric cm{};
    cm.task = task;
    cm.mode = mode;
    cm.session_id = session_id;
    cm.fish_name = fish_name.value_or("");
    cm.is_radiant = settled.is_radiant;
    cm.is_new = settled.is_new_catch;
    cm.is_gold_shadow = is_gold_shadow;
    cm.casts = casts;
    cm.catches = catches;
    cm.red_events = red_events;
    cm.eats = eats;
    cm.escaped = escaped;
    cm.bite_timeouts = bite_timeouts;
    cm.reel_timeouts = reel_timeouts;
    cm.timeouts = timeouts;
    cm.duration_s = duration_s;
    detail::emit_fish_catch(ctx, cm);
}

void emit_wait_bite_metric(TaskContext& ctx,
                           double gate_ms,
                           double gold_ratio,
                           double bite_cc,
                           double fps,
                           bool gate_triggered,
                           bool safety_refine) {
    if (!ctx.log) return;
    JsonValue obj = JsonValue::object();
    obj.set("task", "fixed_fishing");
    obj.set("phase", "wait_bite");
    obj.set("gate_ms", round_metric(gate_ms, 3));
    obj.set("gold_ratio", round_metric(gold_ratio, 4));
    obj.set("bite_cc", round_metric(bite_cc, 4));
    obj.set("fps", round_metric(fps, 1));
    obj.set("gate", gate_triggered);
    obj.set("safety", safety_refine);
    common::ProtocolEmitter([&ctx](std::string_view line) { ctx.emit_log(line); }).emit_metric_json(obj);
}

void emit_reel_metric(TaskContext& ctx,
                      bool locked,
                      int roi_px,
                      bool has_red,
                      double fps) {
    if (!ctx.log) return;
    JsonValue obj = JsonValue::object();
    obj.set("task", "fixed_fishing");
    obj.set("phase", "reel");
    obj.set("locked", locked);
    obj.set("roi_px", roi_px);
    obj.set("red", has_red);
    obj.set("fps", round_metric(fps, 1));
    common::ProtocolEmitter([&ctx](std::string_view line) { ctx.emit_log(line); }).emit_metric_json(obj);
}

double resolve_patrol_effective_minutes(const PatrolFishingConfig& cfg) noexcept {
    if (cfg.custom_stop) {
        return (cfg.custom_max_duration_minutes > 0.0) ? cfg.custom_max_duration_minutes
                                                       : kUnboundedStopMinutes;
    }
    return cfg.patrol_minutes;
}

PatrolNetAction apply_patrol_network_result(const NetworkRecoveryResult& nr,
                                            PatrolFishingResult& res,
                                            bool& session_interrupted,
                                            bool& network_fatal_triggered) {
    if (!nr.ok_to_continue()) {
        res.ok = false;
        res.error_code = nr.error_code;
        if (nr.is_fatal()) {
            network_fatal_triggered = true;
            res.interrupt_reason = "network_fatal";
        }
        res.message = nr.error_code.empty() ? nr.message : ("[" + nr.error_code + "] " + nr.message);
        session_interrupted = true;
        return PatrolNetAction::Abort;
    }
    return nr.recovered() ? PatrolNetAction::Recovered : PatrolNetAction::Ok;
}

bool has_no_stamina_toast(TaskContext& ctx, const ImageView& fv, bool allow_ocr) {
    if (ctx.food != nullptr) {
        const FoodStatus fst = ctx.food->inspect(fv, *ctx.mapper);
        if (fst.hunger_zero || fst.low_stamina_toast) {
            return true;
        }
    }
    if (allow_ocr && ctx.ocr != nullptr) {
        std::vector<std::string> texts;
        for (const auto& h : detail::ocr_roi(ctx, fv, ctx.mapper->roi("center_toast"))) {
            texts.push_back(h.text);
        }
        if (is_no_stamina_texts(texts)) return true;
    }
    return false;
}

bool check_bag_full(TaskContext& ctx, const ImageView& fv) {
    std::vector<std::string> texts;
    for (const auto& h : detail::ocr_roi(ctx, fv, ctx.mapper->roi("center_toast"))) {
        texts.push_back(h.text);
    }
    return is_bag_full_texts(texts);
}

bool ensure_patrol_stamina_ok(TaskContext& ctx,
                              VirtualJoystick& stick,
                              const ImageView& fv,
                              bool auto_eat,
                              int& eat_attempts,
                              bool* out_ate) {
    if (out_ate != nullptr) *out_ate = false;
    if (!ctx.food) return true;
    const FoodStatus st = ctx.food->inspect(fv, *ctx.mapper);
    if (!st.hunger_zero && !st.low_stamina_toast) return true;
    if (!auto_eat) return false;
    stick.release_camera();
    stick.release_move();
    // 空手巡海/未持竿态下 is_idle_hud 会返回 false 导致预检阻塞，补食前先确保装备鱼竿。
    if (ctx.hud_probe != nullptr && !ctx.hud_probe->is_rod_equipped(fv, *ctx.mapper)) {
        detail::ensure_rod_equipped(ctx, fv);
    }
    AutoEatConfig ecfg{};
    ecfg.defer_when_slot_hidden = false;
    bool force_eat = st.low_stamina_toast && !st.hunger_zero;
    bool pre_blocked = false;
    AutoEatResult er = run_safe_eat_guarded(ctx, ecfg, force_eat, 2.6, 0.12, &pre_blocked);
    eat_attempts += er.attempts;
    if ((pre_blocked || (er.outcome == EatOutcome::CircuitBroken && !er.food_bag_circuit_broken)) &&
        !ctx.should_stop() && ctx.frames != nullptr) {
        if (auto retry_cap = ctx.frames->capture(); retry_cap.ok() && !retry_cap.value.empty()) {
            const ImageView retry_fv = retry_cap.value.view();
            // 先尝试清理误开背包/面板/意外弹窗，避免在背包界面上盲点工具轮盘切鱼竿。
            const auto rec =
                recover_from_accidental_dialogue(ctx, &stick, 6.0, /*relock_pitch_after=*/false, &retry_fv);
            if (rec.recovered) {
                pre_blocked = false;
                er = run_safe_eat_guarded(ctx, ecfg, force_eat, 2.6, 0.12, &pre_blocked);
                eat_attempts += er.attempts;
            } else if (pre_blocked && ctx.hud_probe != nullptr &&
                       !ctx.hud_probe->is_rod_equipped(retry_fv, *ctx.mapper)) {
                detail::ensure_rod_equipped(ctx, retry_fv);
                pre_blocked = false;
                er = run_safe_eat_guarded(ctx, ecfg, force_eat, 2.6, 0.12, &pre_blocked);
                eat_attempts += er.attempts;
            }
        }
    }
    if (!pre_blocked && er.outcome == EatOutcome::NotNeeded && !force_eat && !ctx.should_stop()) {
        // 已确认低体力但吐司在等待 HUD 期间淡出，补试一次强制进食防止静默跳过。
        force_eat = true;
        pre_blocked = false;
        er = run_safe_eat_guarded(ctx, ecfg, /*force_attempt=*/true, 2.6, 0.12, &pre_blocked);
        eat_attempts += er.attempts;
    }
    if (pre_blocked) {
        // 已确认低体力/空体力前提下严禁将前置阻塞静默当作已恢复放行。
        detail::emit_shot(ctx, "stuck", "eat_blocked", "eat_blocked");
        detail::emit_warn(ctx, "检测到体力不足但补食前主界面持续受阻，拒绝静默放行");
        return false;
    }
    const bool restored = (er.outcome == EatOutcome::AteRestored ||
                           er.outcome == EatOutcome::OvereatDismissed);
    if (!restored && er.outcome == EatOutcome::NotNeeded) {
        detail::emit_warn(ctx, "检测到体力不足但补食返回无需进食，拒绝静默放行");
    }
    if (out_ate != nullptr && er.outcome == EatOutcome::AteRestored) *out_ate = true;
    return restored;
}

bool claim_footprints_after_catch(TaskContext& ctx,
                                  detail::HudFootprintsClaimState& fp_state,
                                  int& out_footprints_claimed,
                                  bool* out_triggered) {
    if (out_triggered) *out_triggered = false;
    if (!ctx.frames || ctx.should_stop()) return true;
    auto fc = ctx.frames->capture();
    if (!fc.ok() || fc.value.empty()) return true;
    const auto fp_r = detail::maybe_claim_hud_footprints_scheduled(
        ctx, fc.value.view(), fp_state, FootprintsBoundaryKind::AfterCatch);
    out_footprints_claimed = fp_state.total_claimed;
    if (out_triggered) *out_triggered = fp_r.triggered;
    return !fp_r.triggered || fp_r.returned_to_hud || ctx.should_stop();
}

BiteFrameEval evaluate_bite_frame(TaskContext& ctx,
                                  const ImageView& fv,
                                  CastButtonWatcher& btn_watcher,
                                  double now_t,
                                  bool safety_refine,
                                  std::optional<Point> bobber_hint) {
    BiteFrameEval ev{};
    ev.btn = btn_watcher.step(fv, *ctx.mapper, now_t);
    auto check_idle_once = [&]() -> bool {
        if (!ev.idle_checked) {
            ev.idle_checked = true;
            ev.idle_now = is_idle_hud(ctx, fv);
        }
        return ev.idle_now;
    };
    // 按钮小 ROI 黄波/金环优先：命中候选时仅按需核查 1 次 !is_idle_hud() 即刻提竿，消除每帧多尺度模板空跑。
    ev.bite_by_ring = ev.btn.triggered && !check_idle_once();
    if (!ev.bite_by_ring && ctx.bite != nullptr && ctx.bite->ready()) {
        ev.gate = BiteDetector::evaluate_bite_gate(fv, *ctx.mapper, bobber_hint, /*sample_cast_ring=*/false);
        if (ev.gate.bobber_triggered || ev.btn.candidate || safety_refine) {
            ev.bite_hit = ctx.bite->detect(fv, *ctx.mapper);
            ev.bite_by_icon = ev.bite_hit.has_value();
        }
    }
    return ev;
}

WaitBiteResult wait_for_bite_30hz(TaskContext& ctx,
                                  const WaitBiteOptions& opts,
                                  double& last_call_check_t) {
    WaitBiteResult out{};
    if (!ctx.bite || !ctx.frames || !ctx.clock || !ctx.mapper || !ctx.touch) {
        out.outcome = WaitBiteOutcome::CaptureFailed;
        out.error_msg = "TaskContext 缺少必要依赖";
        return out;
    }
    constexpr int kSafetyRefineStride = 6;
    constexpr int kIdleCheckStrideAfterGrace = 6;
    CastButtonWatcher btn_watcher;
    const double wait_start = ctx.clock->now_s();
    double last_wait_metric_t = wait_start;
    double last_stamina_check_t = wait_start - 1.0;
    double last_stamina_ocr_t = wait_start;
    double last_friend_popup_t = wait_start;
    int wait_frame_idx = 0;
    int idle_streak = 0;

    auto finish = [&](WaitBiteOutcome oc) -> WaitBiteResult {
        out.outcome = oc;
        out.wait_s = std::max(0.0, ctx.clock->now_s() - wait_start);
        return out;
    };

    while ((ctx.clock->now_s() - wait_start) < opts.timeout_s) {
        const double iter_start_s = ctx.clock->now_s();
        const double next_tick_s = iter_start_s + kWaitBiteFastPollS;
        if (ctx.should_stop()) return finish(WaitBiteOutcome::Stopped);
        if (iter_start_s >= opts.deadline_s) return finish(WaitBiteOutcome::DurationExpired);

        auto cap = ctx.frames->capture();
        if (opts.strict_pond_result) {
            if (ctx.should_stop()) return finish(WaitBiteOutcome::Stopped);
            const double after_cap_s = ctx.clock->now_s();
            if (after_cap_s >= opts.deadline_s) return finish(WaitBiteOutcome::DurationExpired);
            if ((after_cap_s - wait_start) >= opts.timeout_s) return finish(WaitBiteOutcome::Timeout);
        }
        if (!cap.ok() || (opts.strict_pond_result &&
                          (cap.value.empty() || cap.value.width() != ctx.mapper->frame_width() ||
                           cap.value.height() != ctx.mapper->frame_height()))) {
            out.error_msg = cap.ok() ? "等咬钩期间截屏失败" : cap.error;
            return finish(WaitBiteOutcome::CaptureFailed);
        }

        const ImageView fv = cap.value.view();
        const double now_t = ctx.clock->now_s();
        const int cur_frame_idx = wait_frame_idx++;
        const bool safety_refine = ((cur_frame_idx % kSafetyRefineStride) == 0);
        const BiteFrameEval ev = evaluate_bite_frame(ctx, fv, btn_watcher, now_t, safety_refine, opts.bobber_hint);
        const double cur_fps = base_fps(ActivityPhase::WaitBite);
        const double best_gold_ratio = std::max({ev.btn.ring_ratio, ev.btn.wave_ratio, ev.gate.bobber_gold_ratio});
        const double total_gate_ms = ev.btn.elapsed_ms + ev.gate.elapsed_ms;

        if (ev.got_bite()) {
            out.bite_by_ring = ev.bite_by_ring;
            if (opts.emit_metrics_and_shots) {
                emit_wait_bite_metric(ctx, total_gate_ms, best_gold_ratio, ev.bite_hit ? ev.bite_hit->cc_score : 0.0,
                                      cur_fps, ev.btn.candidate || ev.gate.bobber_triggered, safety_refine);
                JsonValue shot_meta = JsonValue::object();
                shot_meta.set("elapsed_ms", total_gate_ms);
                shot_meta.set("by_ring", ev.bite_by_ring);
                shot_meta.set("cc_score", ev.bite_hit ? ev.bite_hit->cc_score : 0.0);
                shot_meta.set("cast", opts.cast_number);
                detail::emit_shot(ctx, "bite", ev.bite_by_ring ? "ring" : "icon", "bite", &shot_meta);
                if (ev.bite_by_ring) {
                    detail::emit_info(ctx, "第 " + std::to_string(opts.cast_number) +
                                               " 竿由主按钮小 ROI 黄波极速命中咬钩");
                }
            } else if (ev.bite_by_ring) {
                detail::emit_info(ctx, "由主按钮小 ROI 黄波极速命中咬钩");
            }
            return finish(WaitBiteOutcome::Bite);
        }
        if (opts.emit_metrics_and_shots && (now_t - last_wait_metric_t) >= 2.0) {
            last_wait_metric_t = now_t;
            emit_wait_bite_metric(ctx, total_gate_ms, best_gold_ratio, 0.0, cur_fps,
                                  ev.btn.candidate || ev.gate.bobber_triggered, safety_refine);
        }
        if (is_non_choice_dialogue(ctx.dialogue, fv, *ctx.mapper)) {
            out.early_frame = std::move(cap.value);
            return finish(WaitBiteOutcome::EarlyDialogue);
        }
        if (opts.check_stamina_hot && (now_t - last_stamina_check_t) >= 0.45) {
            // 热循环内仅跑 <0.5ms 的低体力颜色检测，严禁高频全区 OCR 拖慢咬钩帧率。
            last_stamina_check_t = now_t;
            const bool allow_fallback_ocr = (ctx.food == nullptr && (now_t - last_stamina_ocr_t) >= 2.5);
            if (allow_fallback_ocr) last_stamina_ocr_t = now_t;
            if (has_no_stamina_toast(ctx, fv, allow_fallback_ocr)) {
                out.stamina_frame = std::move(cap.value);
                return finish(WaitBiteOutcome::StaminaExhausted);
            }
        }
        (void)detail::dismiss_incoming_call_if_present(ctx, fv, last_call_check_t, 1.5);
        if (detail::dismiss_friend_summary_if_present(ctx, fv, last_friend_popup_t, 1.2)) {
            idle_streak = 0;
            continue;
        }
        if ((ctx.clock->now_s() - wait_start) >= opts.cancel_grace_s) {
            if (ev.idle_checked || idle_streak > 0 || (cur_frame_idx % kIdleCheckStrideAfterGrace) == 0) {
                const bool idle_now = ev.idle_checked ? ev.idle_now : is_idle_hud(ctx, fv);
                if (idle_now) {
                    if (++idle_streak >= 3) {
                        if (opts.check_stamina_hot) {
                            if (ctx.food != nullptr) {
                                const FoodStatus fst = ctx.food->inspect(fv, *ctx.mapper);
                                if (fst.hunger_zero || fst.low_stamina_toast) {
                                    out.stamina_frame = std::move(cap.value);
                                    return finish(WaitBiteOutcome::StaminaExhausted);
                                }
                            }
                            if (ctx.ocr != nullptr) {
                                const auto texts = ocr_texts(ctx, fv, ctx.mapper->roi("center_toast"));
                                if (is_no_stamina_texts(texts)) {
                                    out.stamina_frame = std::move(cap.value);
                                    return finish(WaitBiteOutcome::StaminaExhausted);
                                }
                                if (is_reject_cast_texts(texts)) {
                                    detail::emit_info(ctx, "检测到游戏提示当前位置无法钓鱼/离水面近一点");
                                    return finish(WaitBiteOutcome::CastRejected);
                                }
                            }
                        }
                        return finish(WaitBiteOutcome::CastCancelled);
                    }
                } else {
                    idle_streak = 0;
                }
            }
        } else {
            idle_streak = 0;
        }
        detail::sleep_until_deadline(ctx.clock, next_tick_s);
    }
    return finish(WaitBiteOutcome::Timeout);
}

CastReelOutcome run_one_bite_and_reel(TaskContext& ctx,
                                      const PatrolFishingConfig& cfg,
                                      IlluminantCache& illum_cache,
                                      PatrolFishingResult& out,
                                      double& last_call_check_t,
                                      Image* out_stamina_frame,
                                      double deadline_s,
                                      std::optional<Point> bobber_hint,
                                      PatrolSessionStats* session_stats,
                                      bool is_gold_shadow,
                                      bool strict_pond_result,
                                      bool already_bitten,
                                      bool allow_visual_toast_fallback,
                                      double max_post_wait_s) {
    if (!ctx.bite || !ctx.frames || !ctx.clock || !ctx.mapper || !ctx.touch) {
        return CastReelOutcome::CaptureFailed;
    }
    const auto can_start_pond = [&] { return !ctx.should_stop() && ctx.clock->now_s() < deadline_s; };
    std::optional<TouchCommandScope> pond_guard;
    if (strict_pond_result) {
        pond_guard.emplace(*ctx.touch, can_start_pond);
    }
    auto bite_timing = RouteMetrics::measure_active(ctx, RoutePhase::BiteWait);
    bool got_bite = already_bitten;
    bool got_early_dialogue = false;
    bool duration_expired = false;
    Image early_frame;
    double bite_wait_s = 0.0;

    if (!already_bitten) {
        WaitBiteOptions wopts{};
        wopts.timeout_s = cfg.bite_timeout_s;
        wopts.deadline_s = deadline_s;
        wopts.cancel_grace_s = 1.8;
        wopts.bobber_hint = bobber_hint;
        wopts.strict_pond_result = strict_pond_result;
        wopts.check_stamina_hot = true;
        WaitBiteResult wr = wait_for_bite_30hz(ctx, wopts, last_call_check_t);
        bite_wait_s = wr.wait_s;
        switch (wr.outcome) {
        case WaitBiteOutcome::Bite: got_bite = true; break;
        case WaitBiteOutcome::EarlyDialogue:
            got_early_dialogue = true;
            early_frame = std::move(wr.early_frame);
            break;
        case WaitBiteOutcome::DurationExpired: duration_expired = true; break;
        case WaitBiteOutcome::Timeout: break;
        case WaitBiteOutcome::Stopped:
            bite_timing.finish(RouteResult::Cancelled);
            return CastReelOutcome::Stopped;
        case WaitBiteOutcome::CaptureFailed:
            out.ok = false;
            out.message = "等咬钩期间截屏失败";
            bite_timing.finish(RouteResult::Failed);
            return CastReelOutcome::CaptureFailed;
        case WaitBiteOutcome::StaminaExhausted:
            if (out_stamina_frame) *out_stamina_frame = std::move(wr.stamina_frame);
            bite_timing.finish(RouteResult::Failed);
            return CastReelOutcome::StaminaExhausted;
        case WaitBiteOutcome::CastRejected:
            bite_timing.finish(RouteResult::Failed);
            return CastReelOutcome::CastRejected;
        case WaitBiteOutcome::CastCancelled:
            bite_timing.finish(RouteResult::Failed);
            return CastReelOutcome::Miss;
        }
    }
    bite_timing.finish(got_bite || got_early_dialogue ? RouteResult::Ok
                                                      : (ctx.should_stop() ? RouteResult::Cancelled : RouteResult::Timeout));
    if (strict_pond_result && !can_start_pond()) {
        // 鱼塘到达截止时间时若鱼线仍在水中（非空闲 HUD），在无外部停止时有界收竿防挂线 ([C-02])。
        if (!ctx.should_stop() && duration_expired && ctx.hud_probe) {
            pond_guard.reset();
            auto fin = ctx.frames->capture();
            if (fin.ok() && !fin.value.empty() && !ctx.hud_probe->is_idle_hud(fin.value.view(), *ctx.mapper)) {
                const Point cp = ctx.mapper->point("cast_button");
                if (ctx.touch->click(cp.x, cp.y)) ctx.clock->sleep_s(0.45);
            }
        }
        return CastReelOutcome::Stopped;
    }
    [[maybe_unused]] const double bite_wait_ms = bite_wait_s * 1000.0;
    if (FishingFunnel* af = active_fishing_funnel()) {
        af->record_stage_s(FunnelStage::WaitBite, bite_wait_s);
    }

    ReelResult rr{};
    if (got_early_dialogue) {
        PETIT_DBG_LOG(ctx, "[TELEM][BITE] algo=" + std::string(active_fishing_algo()) +
                               " outcome=early_dialogue wait_ms=" +
                               std::to_string(static_cast<int>(std::lround(bite_wait_ms))));
        rr.outcome = ReelOutcome::NewCatch;
        rr.dialogue_frame = std::move(early_frame);
    } else if (got_bite) {
        detail::emit_info(ctx, "检测到咬钩！开始收线控线……");
        PETIT_DBG_LOG(ctx, "[TELEM][BITE] algo=" + std::string(active_fishing_algo()) +
                               " outcome=bite wait_ms=" +
                               std::to_string(static_cast<int>(std::lround(bite_wait_ms))));
        FixedFishingConfig fcfg{};
        fcfg.reel_timeout_s = strict_pond_result
                                  ? std::min(cfg.reel_timeout_s, std::max(0.0, deadline_s - ctx.clock->now_s()))
                                  : cfg.reel_timeout_s;
        fcfg.gentle_redline = cfg.gentle_redline;
        fcfg.ocr_catch_name = cfg.ocr_catch_name || strict_pond_result || cfg.radiant_screenshot.enabled;
        fcfg.radiant_screenshot = cfg.radiant_screenshot;
        fcfg.cast_strategy = cfg.cast_strategy;
        const double reel_t0 = ctx.clock->now_s();
        rr = run_reel_loop(ctx, fcfg, illum_cache);
        if (FishingFunnel* af = active_fishing_funnel()) {
            af->record_stage_s(FunnelStage::Reel, std::max(0.0, ctx.clock->now_s() - reel_t0));
        }
        out.red_events += rr.red_events;
        if (strict_pond_result && !can_start_pond()) {
            return CastReelOutcome::Stopped;
        }
        if (rr.outcome != ReelOutcome::Caught && rr.outcome != ReelOutcome::NewCatch) {
            if (rr.outcome == ReelOutcome::Timeout) {
                ++out.reel_timeouts;
                if (session_stats != nullptr) ++session_stats->reel_timeouts;
                detail::emit_warn(ctx, "收线拉鱼超时，鱼已脱钩（累计上鱼 " + std::to_string(out.total_catches) + " 条）");
                return CastReelOutcome::Escaped;
            }
            if (rr.outcome == ReelOutcome::CaptureFailed) {
                out.ok = false;
                out.message = "收线过程中截屏失败";
                return CastReelOutcome::CaptureFailed;
            }
            return CastReelOutcome::Stopped;
        }
    } else if (!strict_pond_result) {
        // 根治 [C-02]：100% 完整保留海岸/河钓/街市钓的到时安全收竿与等咬超时直接点按收竿，绝不跨模式调用鱼塘浮漂校验。
        if (duration_expired) {
            detail::emit_info(ctx, "等待咬钩期间达到巡海/自定义时长上限，收竿安全收尾");
            const Point cp = ctx.mapper->point("cast_button");
            (void)ctx.touch->click(cp.x, cp.y);
            ctx.clock->sleep_s(0.6);
            return CastReelOutcome::Stopped;
        }
        ++out.bite_timeouts;
        if (session_stats != nullptr) ++session_stats->bite_timeouts;
        PETIT_DBG_LOG(ctx, "[TELEM][BITE] algo=" + std::string(active_fishing_algo()) +
                               " outcome=timeout wait_ms=" +
                               std::to_string(static_cast<int>(std::lround(bite_wait_ms))));
        detail::emit_warn(ctx, "抛钩等咬超时（未亮黄圈），收竿继续巡逻");
        const Point cp = ctx.mapper->point("cast_button");
        (void)ctx.touch->click(cp.x, cp.y);
        ctx.clock->sleep_s(0.6);
        return CastReelOutcome::Miss;
    } else {
        ++out.bite_timeouts;
        if (session_stats != nullptr) ++session_stats->bite_timeouts;
        PETIT_DBG_LOG(ctx, "[TELEM][BITE] algo=" + std::string(active_fishing_algo()) +
                               " outcome=timeout_pond wait_ms=" +
                               std::to_string(static_cast<int>(std::lround(bite_wait_ms))));
        bool non_idle_hud = false;
        if (ctx.hud_probe && can_start_pond() && ctx.clock->now_s() + 0.70 < deadline_s) {
            auto frame_ok = [&](const Image& f) {
                return can_start_pond() && !f.empty() && f.width() == ctx.mapper->frame_width() &&
                       f.height() == ctx.mapper->frame_height();
            };
            auto first = ctx.frames->capture();
            if (first.ok() && frame_ok(first.value)) {
                if (!ctx.hud_probe->is_idle_hud(first.value.view(), *ctx.mapper)) {
                    ctx.clock->sleep_s(0.07);
                    if (!can_start_pond()) return CastReelOutcome::Stopped;
                    auto second = ctx.frames->capture();
                    if (second.ok() && frame_ok(second.value)) {
                        non_idle_hud = !ctx.hud_probe->is_idle_hud(second.value.view(), *ctx.mapper);
                    }
                }
            }
        }
        if (!can_start_pond()) return CastReelOutcome::Stopped;
        if (non_idle_hud && ctx.clock->now_s() + 0.60 < deadline_s) {
            const Point cp = ctx.mapper->point("cast_button");
            if (ctx.touch->click(cp.x, cp.y)) ctx.clock->sleep_s(0.6);
            detail::emit_warn(ctx, "等咬超时且界面仍处于持线态，执行有界安全收竿");
        } else {
            detail::emit_warn(ctx, "等咬超时，当前已处于空闲界面，无需补点收竿");
        }
        return CastReelOutcome::Miss;
    }

    detail::SettleReelOptions sopts{};
    sopts.ocr_catch_name = cfg.ocr_catch_name;
    sopts.radiant_screenshot = cfg.radiant_screenshot.enabled;
    sopts.strict_pond_result = strict_pond_result;
    sopts.allow_visual_toast_fallback = allow_visual_toast_fallback;
    sopts.max_post_wait_s = max_post_wait_s;
    sopts.max_dialogue_dismiss_clicks = 6;
    sopts.dialogue_dismiss_sleep_s = 0.40;
    sopts.deadline_s = deadline_s;
    if (strict_pond_result) {
        sopts.can_continue = can_start_pond;
    }
    const detail::SettleReelResult settled = detail::settle_reel_outcome(ctx, rr, sopts);
    if (settled.outcome == detail::SettledReelOutcome::Stopped || (strict_pond_result && !can_start_pond())) {
        return CastReelOutcome::Stopped;
    }
    if (settled.outcome != detail::SettledReelOutcome::Caught) {
        ++out.escaped;
        if (session_stats != nullptr) ++session_stats->escaped;
        if (strict_pond_result) {
            detail::emit_warn(ctx, settled.confirmed_by_line_snap_ocr
                                       ? "鱼塘收线检测到断线/脱钩提示，不计入钓获条数"
                                       : "鱼塘未识别到可信的渔获提示，按断线/脱钩处理不计数也不关闭弹窗");
        } else {
            detail::emit_warn(ctx, settled.confirmed_by_line_snap_ocr
                                       ? "检测到断线/脱钩提示，不计入钓获条数"
                                       : "收竿未检测到有效渔获提示，按断线/脱钩处理不计入钓获条数");
        }
        return CastReelOutcome::Escaped;
    }

    const std::string_view mode_tag =
        (session_stats != nullptr && !session_stats->mode.empty())
            ? std::string_view(session_stats->mode)
            : (strict_pond_result ? std::string_view("pond") : std::string_view("patrol"));
    std::optional<std::string> recorded_name;
    const std::string display_name = apply_settled_catch_record(
        ctx, cfg.ocr_catch_name, cfg.radiant_screenshot, rr, settled, mode_tag,
        out.total_catches, out.new_catches, out.radiant_catches, out.harvest_counts, &recorded_name);
    detail::emit_ok(ctx, "巡逻上鱼：" + display_name +
                             "｜累计上鱼 " + std::to_string(out.total_catches) +
                             " / 抛竿 " + std::to_string(out.casts_attempted) +
                             " / 鱼影 " + std::to_string(out.fish_sighted) +
                             " / 红线 " + std::to_string(out.red_events));
    if (session_stats != nullptr) {
        const double dur_s = ctx.clock ? std::max(0.0, ctx.clock->now_s() - session_stats->session_start_s) : 0.0;
        emit_settled_fish_catch_metric(ctx, session_stats->task, session_stats->mode, session_stats->session_id,
                                       settled, recorded_name, is_gold_shadow, out.casts_attempted, out.total_catches,
                                       out.red_events, out.eat_attempts, session_stats->escaped,
                                       session_stats->bite_timeouts, session_stats->reel_timeouts,
                                       session_stats->timeouts(), dur_s);
    }
    return CastReelOutcome::Caught;
}

} // namespace fishing_core

detail::PondReelOutcome detail::reel_pond_cast(TaskContext& ctx,
                                               const PatrolFishingConfig& cfg,
                                               IlluminantCache& illuminant,
                                               PatrolFishingResult& result,
                                               double& last_call_check_s,
                                               double deadline,
                                               Point bobber,
                                               bool gold,
                                               const std::string& session_id,
                                               double session_start_s,
                                               int& escaped,
                                               int& timeouts,
                                               bool already_bitten,
                                               bool allow_visual_toast_fallback,
                                               double max_post_wait_s) {
    fishing_core::PatrolSessionStats stats{
        "PetitInlandLakeFishing", "pond", session_id, session_start_s,
        escaped, result.bite_timeouts, result.reel_timeouts,
    };
    const auto outcome = fishing_core::run_one_bite_and_reel(
        ctx, cfg, illuminant, result, last_call_check_s,
        nullptr, deadline, bobber, &stats, gold, true, already_bitten,
        allow_visual_toast_fallback, max_post_wait_s);
    escaped = stats.escaped;
    timeouts = stats.timeouts();
    switch (outcome) {
    case fishing_core::CastReelOutcome::Caught: return PondReelOutcome::Caught;
    case fishing_core::CastReelOutcome::StaminaExhausted: return PondReelOutcome::Stamina;
    case fishing_core::CastReelOutcome::Stopped: return PondReelOutcome::Stopped;
    case fishing_core::CastReelOutcome::CaptureFailed: return PondReelOutcome::CaptureFailed;
    case fishing_core::CastReelOutcome::Miss:
    case fishing_core::CastReelOutcome::Escaped:
    case fishing_core::CastReelOutcome::CastRejected: return PondReelOutcome::Miss;
    }
    return PondReelOutcome::CaptureFailed;
}

} // namespace petit
