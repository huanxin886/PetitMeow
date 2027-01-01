#include "petit/tasks_v2.hpp"
#include "core/fishing_core.hpp"

#include <algorithm>
#include <optional>
#include <string>

#include "petit/common/input/input_guards.hpp"
#include "petit/common/runtime/timing.hpp"
#include "petit/fishing_tuning_profile.hpp"
#include "petit/json_lite.hpp"

namespace petit {

AutoReelConfig AutoReelConfig::from_json(std::string_view json_text) {
    AutoReelConfig cfg{};
    if (json_text.empty()) return cfg;
    auto parsed = parse_json(json_text);
    if (!parsed.ok() || !parsed.value.is_object()) return cfg;
    const auto& obj = parsed.value;
    if (const auto* v = obj.find("max_catches"); v && v->is_number()) {
        cfg.max_catches = std::clamp(v->as_int(0), 0, 200);
    }
    if (const auto* v = obj.find("auto_eat"); v && v->is_bool()) cfg.auto_eat = v->as_bool();
    if (const auto* v = obj.find("auto_refill_food_bag"); v && v->is_bool()) {
        cfg.auto_refill_food_bag = v->as_bool();
    }
    if (const auto* v = obj.find("ocr_catch_name"); v && v->is_bool()) cfg.ocr_catch_name = v->as_bool();
    if (const auto* v = obj.find("auto_radiant_screenshot"); v && v->is_bool()) {
        cfg.radiant_screenshot.enabled = v->as_bool();
    }
    if (const auto* v = obj.find("radiant_screenshot_dir"); v && v->is_string()) {
        cfg.radiant_screenshot.dir = v->as_string();
    }
    if (const auto* v = obj.find("radiant_screenshot_mask_uid"); v && v->is_bool()) {
        cfg.radiant_screenshot.mask_uid = v->as_bool();
    }
    if (const auto* v = obj.find("gentle_redline"); v && v->is_bool()) cfg.gentle_redline = v->as_bool();
    if (const auto* v = obj.find("use_knock_audio"); v && v->is_bool()) cfg.use_knock_audio = v->as_bool();
    if (const auto* v = obj.find("reel_timeout_s"); v && v->is_number()) {
        cfg.reel_timeout_s = std::clamp(v->as_double(60.0), 15.0, 120.0);
    }
    return cfg;
}

FixedFishingResult run_auto_reel(TaskContext& ctx, const AutoReelConfig& cfg) {
    FixedFishingResult res{};
    if (!ctx.frames || !ctx.touch || !ctx.clock || !ctx.mapper || !ctx.bite) {
        res.reason = FishingStopReason::CaptureFailed;
        res.message = "缺少必要依赖";
        return res;
    }

    IlluminantCache illum(IlluminantCache::kDefaultRefreshIntervalS);
    const double start_t = ctx.clock->now_s();
    double last_activity = start_t;
    double last_hb = start_t;
    int radiant_catches = 0;
    detail::emit_info(ctx, "开始自动提竿收线监听（目标=" +
                               (cfg.max_catches > 0 ? (std::to_string(cfg.max_catches) + " 条") : std::string("持续")) +
                               "，请手动抛竿）");

    detail::EatDiagnostics eat_diag{};
    detail::FishSessionMetricGuard session_guard(
        ctx, "auto_reel", "assist", start_t, [&]() {
            return fishing_core::make_fixed_session_end_metric(res, radiant_catches);
        });

    constexpr int kAutoEatCheckStride = 4;
    int poll_idx = 0;
    bool eat_disabled_for_run = false;
    detail::TransientCaptureTracker capture_tracker{};
    Image calm_button_baseline;
    double calm_baseline_t = -1e9;
    common::ThrottleTimer portrait_log_timer(10.0);
    bool was_portrait = false;

    const auto fishing_prof = load_fishing_tuning_profile(ctx.resolver);
    const BiteDetectThresholds base_thr = fishing_prof->bite_detect.thresholds;
    IKnockGate* knock_gate = cfg.use_knock_audio ? ctx.knock_gate : nullptr;
    bool knock_was_available = false;
    bool knock_failure_logged = false;
    int knock_logged_count = 0;
    auto rearm_knock_gate = [&](double now_s) {
        if (knock_gate != nullptr) {
            knock_gate->arm(now_s);
            knock_logged_count = 0;
        }
    };
    if (knock_gate != nullptr) {
        rearm_knock_gate(start_t);
        knock_was_available = knock_gate->available(start_t);
    }
    auto disarm_on_exit = common::make_scope_guard([&]() {
        if (knock_gate != nullptr) knock_gate->disarm();
    });

    while (!ctx.should_stop()) {
        const int cur_frame_idx = poll_idx++;
        const double iter_start_s = ctx.clock->now_s();
        const double next_tick_s = iter_start_s + kWaitBiteFastPollS;
        if (cfg.max_catches > 0 && res.total_catches >= cfg.max_catches) {
            res.reason = FishingStopReason::CompletedMaxCasts;
            res.message = "已达目标上鱼数";
            break;
        }
        if (cfg.max_idle_s > 0.0 && (iter_start_s - last_activity) >= cfg.max_idle_s) {
            res.reason = FishingStopReason::Stopped;
            res.message = "长时间未检测到咬钩，空闲自动结束";
            break;
        }
        if (iter_start_s - last_hb >= 20.0) {
            last_hb = iter_start_s;
            detail::emit_info(ctx, "等待咬钩中（已上鱼 " + std::to_string(res.total_catches) +
                                       " 条，收线超时 " + std::to_string(res.reel_timeouts) +
                                       " 次，断线脱钩 " + std::to_string(res.escaped) + " 次）……");
        }
        Result<Image> cap = Result<Image>::failure("uninitialized");
        std::string cap_err;
        if (const auto ca = capture_tracker.capture(ctx, cap, cap_err);
            ca != detail::TransientCaptureAction::Ok) {
            if (ca == detail::TransientCaptureAction::Retry) continue;
            res.reason = FishingStopReason::CaptureFailed;
            res.message = cap_err;
            break;
        }
        const ImageView fv = cap.value.view();
        // 前台竖屏画面门控（如停留在 App 日志页）：严禁对竖屏 UI 做咬钩判定与触控注入，切回横屏自动恢复。
        if (fv.height() > fv.width()) {
            if (knock_gate != nullptr) knock_gate->disarm();
            calm_button_baseline = {};
            calm_baseline_t = -1e9;
            was_portrait = true;
            if (portrait_log_timer.try_acquire(iter_start_s)) {
                detail::emit_warn(ctx, "当前为竖屏画面，等待切回横屏游戏后再自动收线");
            }
            detail::sleep_until_deadline(ctx.clock, next_tick_s);
            continue;
        }
        if (was_portrait) {
            was_portrait = false;
            rearm_knock_gate(ctx.clock->now_s());
        }

        const double now_t = ctx.clock->now_s();
        bool bite_by_audio_raw = false;
        if (knock_gate != nullptr) {
            if (knock_gate->available(now_t)) {
                knock_was_available = true;
                bite_by_audio_raw = knock_gate->bite_detected();
                const int k_cnt = knock_gate->knocks();
                if (k_cnt > knock_logged_count) {
                    knock_logged_count = k_cnt;
                    detail::emit_info(ctx, "检测到碰钩声（第 " + std::to_string(k_cnt) + " 次），继续监听咬钩");
                }
                // 手动抛竿模式严禁因 7.5s 无碰钩声自动点击收竿（玩家可能发呆或暂未抛竿）。
            } else if (knock_was_available && !knock_failure_logged) {
                knock_failure_logged = true;
                detail::emit_info(ctx, "碰钩声监听在等待中失效，降级为纯视觉监听咬钩");
            }
        }

        // 咬钩检测优先于补食，避免鱼已上钩时强行点食物槽既吞食又错过提竿。
        const bool map_overlay = is_map_overlay_frame(fv);
        BiteDetectThresholds eff_thr = base_thr;
        if (bite_by_audio_raw && eff_thr.audio_relax_margin > 0.0) {
            eff_thr.cc_threshold = std::max(0.50, eff_thr.cc_threshold - eff_thr.audio_relax_margin);
            eff_thr.sq_threshold = std::max(0.45, eff_thr.sq_threshold - eff_thr.audio_relax_margin);
        }
        const fishing_core::BiteFrameEval ev =
            fishing_core::evaluate_bite_frame(ctx, fv, std::nullopt, &eff_thr);
        bool trigger_bite = false;
        bool trigger_audio_icon = false;
        bool trigger_audio_fallback = false;
        if (ev.bite_by_icon) {
            trigger_bite = true;
            trigger_audio_icon = bite_by_audio_raw;
        } else if (bite_by_audio_raw && !map_overlay && ctx.hud_probe != nullptr) {
            const bool idle_now = ev.idle_checked ? ev.idle_now : fishing_core::is_idle_hud(ctx, fv);
            const bool in_dialogue = fishing_core::is_non_choice_dialogue(ctx.dialogue, fv, *ctx.mapper);
            if (!idle_now && !in_dialogue) {
                trigger_bite = true;
                trigger_audio_fallback = true;
            } else if (idle_now) {
                // 空闲 HUD 下的大世界杂音必须严格拦截并立即重上膛，防止后续抛竿被陈旧音频锁存误触。
                rearm_knock_gate(now_t);
            }
        } else if (bite_by_audio_raw && map_overlay) {
            rearm_knock_gate(now_t);
        }

        if (trigger_bite) {
            if (knock_gate != nullptr) knock_gate->disarm();
            auto rearm_after_reel = common::make_scope_guard([&]() {
                rearm_knock_gate(ctx.clock->now_s());
            });
            ++res.casts_attempted;
            last_activity = ctx.clock->now_s();
            last_hb = last_activity;
            if (trigger_audio_icon) {
                detail::emit_info(ctx, "碰钩声音+黄钩图标命中咬钩！开始自动收线控线……");
            } else if (trigger_audio_fallback) {
                detail::emit_info(ctx, "碰钩声音命中咬钩（视觉兜底）！开始自动收线控线……");
            } else {
                detail::emit_info(ctx, "黄钩图标命中咬钩！开始自动收线控线……");
            }
            FixedFishingConfig fcfg{};
            fcfg.reel_timeout_s = cfg.reel_timeout_s;
            fcfg.gentle_redline = cfg.gentle_redline;
            fcfg.ocr_catch_name = cfg.ocr_catch_name || cfg.radiant_screenshot.enabled;
            fcfg.radiant_screenshot = cfg.radiant_screenshot;
            ReelResult rr = run_reel_loop(ctx, fcfg, illum, calm_button_baseline.view());
            calm_button_baseline = {};
            calm_baseline_t = -1e9;
            res.red_events += rr.red_events;
            res.pulse_taps += rr.pulse_taps;
            if (rr.outcome == ReelOutcome::Caught || rr.outcome == ReelOutcome::NewCatch) {
                detail::SettleReelOptions sopts{};
                sopts.ocr_catch_name = cfg.ocr_catch_name;
                sopts.radiant_screenshot = cfg.radiant_screenshot.enabled;
                sopts.strict_pond_result = false;
                sopts.max_dialogue_dismiss_clicks = 6;
                sopts.dialogue_dismiss_sleep_s = 0.40;
                const detail::SettleReelResult settled = detail::settle_reel_outcome(ctx, rr, sopts);
                if (settled.outcome == detail::SettledReelOutcome::Stopped) {
                    res.reason = FishingStopReason::Stopped;
                    res.message = "已手动停止";
                    break;
                }
                if (settled.outcome != detail::SettledReelOutcome::Caught) {
                    ++res.escaped;
                    detail::emit_warn(ctx, settled.confirmed_by_line_snap_ocr
                                               ? "检测到断线/脱钩提示，不计入钓获条数"
                                               : "收竿未检测到有效渔获提示，按断线/脱钩处理不计入钓获条数");
                    ctx.clock->sleep_s(0.35);
                    continue;
                }
                std::optional<std::string> fish_name;
                const std::string display_name = fishing_core::apply_settled_catch_record(
                    ctx, cfg.ocr_catch_name, cfg.radiant_screenshot, rr, settled, "auto_reel",
                    res.total_catches, res.new_catches, radiant_catches, res.harvest_counts, &fish_name);
                detail::emit_ok(ctx, "上鱼：" + display_name +
                                         "｜累计 " + std::to_string(res.total_catches) + " 条（红线 " +
                                         std::to_string(res.red_events) + "）");
                fishing_core::emit_settled_fish_catch_metric(
                    ctx, session_guard.task(), session_guard.mode(), session_guard.session_id(),
                    settled, fish_name, /*is_gold_shadow=*/false, res.casts_attempted, res.total_catches,
                    res.red_events, res.eat_attempts, res.escaped, 0, res.reel_timeouts,
                    res.reel_timeouts, session_guard.elapsed_s());
            } else if (rr.outcome == ReelOutcome::Stopped) {
                res.reason = FishingStopReason::Stopped;
                res.message = "已手动停止";
                break;
            } else if (rr.outcome == ReelOutcome::NetworkFatal) {
                res.reason = FishingStopReason::NetworkFatal;
                res.error_code = rr.network_error_code;
                res.message = rr.network_message.empty() ? "收线期间检测到致命断线弹窗，已安全停止" : rr.network_message;
                break;
            } else if (rr.outcome == ReelOutcome::NetworkRecovered) {
                detail::emit_info(ctx, "收线期间检测到网络断线弹窗并已自动重连恢复，继续待机监听");
            } else if (rr.outcome == ReelOutcome::CaptureFailed) {
                if (capture_tracker.on_failure(ctx, "收线过程中截屏失败", cap_err) ==
                    detail::TransientCaptureAction::Retry) {
                    continue;
                }
                res.reason = FishingStopReason::CaptureFailed;
                res.message = "收线过程中截屏失败";
                break;
            } else if (rr.outcome == ReelOutcome::Timeout) {
                ++res.reel_timeouts;
                detail::emit_fish_cast_result(ctx, "auto_reel", "auto_reel", session_guard.session_id(),
                                              "reel_timeout", 0, 0, res.reel_timeouts);
                detail::emit_warn(ctx, "收线拉鱼超时，鱼已脱钩（累计收线超时 " + std::to_string(res.reel_timeouts) + " 次）");
            }
            ctx.clock->sleep_s(0.35);
            continue;
        }
        // 持续刷新咬钩前的最新冷静帧作为收线按钮基线，防止黄昏暖金背景把拉线鱼误判为普通鱼连点。
        if (calm_button_baseline.empty() || (iter_start_s - calm_baseline_t) >= 0.35) {
            calm_button_baseline = cap.value.clone();
            calm_baseline_t = iter_start_s;
        }
        if (cfg.auto_eat && !eat_disabled_for_run && ctx.food &&
            !ctx.food->within_post_eat_grace(iter_start_s) &&
            (cur_frame_idx % kAutoEatCheckStride) == 0 &&
            is_pre_eat_hud_ready(ctx, fv, /*require_idle_hud=*/true)) {
            const auto fst = ctx.food->inspect(fv, *ctx.mapper);
            if (fst.hunger_zero || fst.low_stamina_toast) {
                AutoEatConfig ecfg{};
                ecfg.defer_when_slot_hidden = false;
                ecfg.auto_refill_food_bag = cfg.auto_refill_food_bag;
                const bool force_eat = fst.low_stamina_toast && !fst.hunger_zero;
                bool pre_blocked = false;
                AutoEatResult er = run_safe_eat_guarded(ctx, ecfg, force_eat, 2.6, 0.12, &pre_blocked);
                res.eat_attempts += er.attempts;
                if (ecfg.auto_refill_food_bag && !pre_blocked && er.outcome == EatOutcome::NoFoodConfigured &&
                    !ctx.should_stop() && fishing_core::try_refill_portable_food_bag(ctx, nullptr, 3)) {
                    pre_blocked = false;
                    er = run_safe_eat_guarded(ctx, ecfg, /*force_attempt=*/true, 2.6, 0.12, &pre_blocked);
                    res.eat_attempts += er.attempts;
                }
                if (!pre_blocked) {
                    calm_button_baseline = {};
                    calm_baseline_t = -1e9;
                    rearm_knock_gate(ctx.clock->now_s());
                    if (er.outcome == EatOutcome::Stopped) {
                        res.reason = FishingStopReason::Stopped;
                        res.message = er.message;
                        break;
                    }
                    if (er.outcome == EatOutcome::NoFoodConfigured) {
                        // 对齐 PetitExplorationAssist：常驻自动收线遇无食物时不中断主循环，仅本次运行关闭补食。
                        eat_disabled_for_run = true;
                        detail::emit_warn(ctx, "快捷食物槽未配置食物或已耗尽，本次运行暂停自动补食，继续监听自动收线");
                    } else if (er.outcome == EatOutcome::CircuitBroken) {
                        eat_disabled_for_run = true;
                        detail::emit_warn(ctx, "自动补食已触发安全熔断，本次运行暂停自动补食，继续监听自动收线");
                    } else if (er.outcome == EatOutcome::CaptureFailed) {
                        if (capture_tracker.on_failure(ctx, er.message, cap_err) ==
                            detail::TransientCaptureAction::Retry) {
                            continue;
                        }
                        res.reason = FishingStopReason::CaptureFailed;
                        res.message = cap_err;
                        break;
                    }
                }
            }
        }
        detail::sleep_until_deadline(ctx.clock, next_tick_s);
    }
    if (ctx.should_stop()) {
        res.reason = FishingStopReason::Stopped;
        res.message = "已手动停止";
    }
    if (res.message.empty()) {
        res.message = detail::fishing_stop_reason_cn(res.reason);
    }
    ctx.touch->release_all();
    fishing_core::append_fixed_result_summary(res, radiant_catches);
    session_guard.finish(detail::fishing_stop_reason_to_metric_status(res.reason),
                         detail::resolve_fishing_interrupt_reason(res.reason, eat_diag.reason));
    return res;
}

} // namespace petit
