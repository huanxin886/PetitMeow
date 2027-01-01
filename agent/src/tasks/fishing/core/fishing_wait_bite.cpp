#include "fishing_core.hpp"
#include "async_catch_settler_internal.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "petit/common/runtime/log.hpp"
#include "petit/fishing_audio.hpp"
#include "petit/fishing_funnel.hpp"
#include "petit/fishing_tuning_profile.hpp"
#include "petit/json_lite.hpp"
#include "petit/route_metrics.hpp"
#include "petit/touch_guard.hpp"

namespace petit {

namespace fishing_core {

namespace {

const char* wait_bite_outcome_tag(WaitBiteOutcome oc) noexcept {
    switch (oc) {
    case WaitBiteOutcome::Bite: return "bite";
    case WaitBiteOutcome::EarlyDialogue: return "early_dialogue";
    case WaitBiteOutcome::Timeout: return "timeout";
    case WaitBiteOutcome::Stopped: return "stopped";
    case WaitBiteOutcome::DurationExpired: return "duration_expired";
    case WaitBiteOutcome::CaptureFailed: return "capture_failed";
    case WaitBiteOutcome::StaminaExhausted: return "stamina_exhausted";
    case WaitBiteOutcome::CastRejected: return "cast_rejected";
    case WaitBiteOutcome::CastCancelled: return "cast_cancelled";
    }
    return "unknown";
}

std::string format_audio_cast_diag_line(WaitBiteOutcome oc,
                                        double wait_s,
                                        bool avail,
                                        bool trusted,
                                        const AudioCastDiagStats& d) {
    char buf[448];
    const int n = std::snprintf(
        buf, sizeof(buf),
        "[AUDIO_CAST] outcome=%s wait_s=%.2f avail=%d trust=%d "
        "blocks=%llu nz=%llu eff=%llu "
        "rms_max=%.6f peak_max=%.5f kpeak_max=%.5f hfrac_max=%.3f z_max=%.2f "
        "cand=%llu rej=abs:%llu,dur:%llu,bnc:%llu,val:%llu,cr:%llu,hi2:%llu "
        "bite_s=%.3f bite_r=m1:%.2f,hi1:%.2f,hi2:%.2f hits=k:%llu,b:%llu",
        wait_bite_outcome_tag(oc),
        wait_s,
        avail ? 1 : 0,
        trusted ? 1 : 0,
        static_cast<unsigned long long>(d.blocks),
        static_cast<unsigned long long>(d.nonzero_blocks),
        static_cast<unsigned long long>(d.effective_blocks),
        d.rms_max,
        d.peak_max,
        d.knock_peak_max,
        d.high_frac_max,
        d.z_max,
        static_cast<unsigned long long>(d.cand_cnt),
        static_cast<unsigned long long>(d.shape_rej_abs),
        static_cast<unsigned long long>(d.shape_rej_dur),
        static_cast<unsigned long long>(d.shape_rej_bounce),
        static_cast<unsigned long long>(d.shape_rej_valley),
        static_cast<unsigned long long>(d.shape_rej_crest),
        static_cast<unsigned long long>(d.shape_rej_hi2),
        d.bite_s_max,
        d.bite_ratio_m1_max,
        d.bite_ratio_hi1_max,
        d.bite_ratio_hi2_max,
        static_cast<unsigned long long>(d.knock_hits),
        static_cast<unsigned long long>(d.bite_hits));
    if (n <= 0) {
        return "[AUDIO_CAST] format_error=1";
    }
    const std::size_t len = std::min<std::size_t>(static_cast<std::size_t>(n), sizeof(buf) - 1u);
    return std::string(buf, len);
}

} // namespace

BiteFrameEval evaluate_bite_frame(TaskContext& ctx,
                                  const ImageView& fv,
                                  std::optional<Point> bobber_hint,
                                  const BiteDetectThresholds* thresholds) {
    BiteFrameEval ev{};
    if (is_map_overlay_frame(fv)) {
        return ev;
    }
    if (ctx.bite != nullptr && ctx.bite->ready()) {
        const double det_t0 = ctx.clock ? ctx.clock->now_s() : 0.0;
        ev.bite_hit = ctx.bite->detect(fv, *ctx.mapper, nullptr, nullptr, thresholds, bobber_hint);
        if (ctx.clock) {
            ev.detect_ms = std::max(0.0, (ctx.clock->now_s() - det_t0) * 1000.0);
        }
        if (ev.bite_hit.has_value()) {
            ev.idle_checked = true;
            ev.idle_now = is_idle_hud(ctx, fv);
            ev.bite_by_icon = !ev.idle_now;
        }
    }
    return ev;
}

WaitBiteResult wait_for_bite_30hz(TaskContext& ctx,
                                  const WaitBiteOptions& opts,
                                  double& last_call_check_t) {
    PETIT_OP_SPAN(common::OpCategory::Action, "wait_bite");
    WaitBiteResult out{};
    if (!ctx.bite || !ctx.frames || !ctx.clock || !ctx.mapper || !ctx.touch) {
        out.outcome = WaitBiteOutcome::CaptureFailed;
        out.error_msg = "TaskContext 缺少必要依赖";
        return out;
    }
    const auto fishing_prof = load_fishing_tuning_profile(ctx.resolver);
    const BiteDetectProfile& bd = fishing_prof->bite_detect;
    const int safety_refine_stride = bd.safety_refine_stride;
    const int idle_check_stride_after_grace = bd.idle_check_stride_after_grace;
    const double fast_bite_full_scan_interval_s = bd.fast_bite_full_scan_interval_s;
    const double wait_bite_fast_poll_s = bd.wait_bite_fast_poll_s;
    const double calm_baseline_delay_s =
        (!opts.calm_baseline_delay_explicit && std::abs(opts.calm_baseline_delay_s - 0.20) < 1e-9)
            ? bd.calm_baseline_delay_s
            : opts.calm_baseline_delay_s;

    const double wait_start = ctx.clock->now_s();
    const double knock_silence_limit_s =
        (std::isfinite(opts.knock_silence_timeout_s) && opts.knock_silence_timeout_s > 0.0)
            ? opts.knock_silence_timeout_s
            : kKnockSilenceSeconds;
    IKnockGate* knock_gate = opts.use_knock_audio ? ctx.knock_gate : nullptr;
    bool knock_was_available = false;
    bool knock_failure_logged = false;
    bool knock_low_signal_logged = false;
    bool knock_veto_logged = false;
    int knock_logged_count = 0;
    if (knock_gate != nullptr) {
        knock_gate->arm(wait_start);
        knock_was_available = knock_gate->available(wait_start);
    }

    double last_wait_metric_t = wait_start;
    double last_stamina_check_t = wait_start - 1.0;
    double last_stamina_ocr_t = wait_start;
    double last_friend_popup_t = wait_start;
    double last_full_bite_scan_t = wait_start - 1.0;
    double prev_frame_t = -1.0;
    int wait_frame_idx = 0;
    int fast_local_scans = 0;
    int fast_full_scans = 0;
    int idle_streak = 0;
    int audio_relaxed_streak = 0;
    double effective_bite_timeout_s = opts.timeout_s;

    std::vector<double> frame_intervals_ms;
    std::vector<double> detect_costs_ms;
    frame_intervals_ms.reserve(256);
    detect_costs_ms.reserve(256);
    auto pct_ms = [](std::vector<double> vals, double q) -> int {
        if (vals.empty()) return 0;
        std::sort(vals.begin(), vals.end());
        const std::size_t idx = std::min(
            vals.size() - 1,
            static_cast<std::size_t>(std::floor(q * static_cast<double>(vals.size() - 1))));
        return static_cast<int>(std::lround(vals[idx]));
    };

    auto finish = [&](WaitBiteOutcome oc) -> WaitBiteResult {
        const double finish_now_s = ctx.clock->now_s();
        out.outcome = oc;
        out.wait_s = std::max(0.0, finish_now_s - wait_start);
        if (knock_gate != nullptr) {
            // 必须在 disarm() 前采样本竿音频电平与 DSP 拒收统计；生产运行时经 Logger::diag("petit-agent", ...)
            // 在 debugMode=false 下仍直达 agent_diag_tail.log / report.json 的 agent_diag_tail 与 logcat，
            // 并由 AgentDiagTailFilter 排除出 recentLogs（不挤占 80 行关键错误窗口，也不刷屏用户进度界面）。
            const bool avail_end = knock_gate->available(finish_now_s);
            const bool trust_end = knock_gate->silence_retract_trusted(finish_now_s);
            const AudioCastDiagStats diag = knock_gate->cast_diag_stats();
            const std::string diag_line =
                format_audio_cast_diag_line(oc, out.wait_s, avail_end, trust_end, diag);
            if (common::Logger::instance().has_sink()) {
                common::Logger::instance().diag("petit-agent", diag_line, /*to_stderr=*/false);
            } else {
                detail::emit_info(ctx, "[DBG] " + diag_line);
            }
        }
        // 除严格鱼塘超时需立即进入 0.07s 末帧复检外，离开等咬循环立即卸膛以停跑后台 FFT。
        if (knock_gate != nullptr && !(opts.strict_pond_result && oc == WaitBiteOutcome::Timeout)) {
            knock_gate->disarm();
        }
        out.bite_perf_log =
            " fast_bite=" + std::string(opts.fast_bite ? "1" : "0") +
            " frames=" + std::to_string(wait_frame_idx) +
            " local=" + std::to_string(fast_local_scans) +
            " full=" + std::to_string(fast_full_scans) +
            " frame_p50_ms=" + std::to_string(pct_ms(frame_intervals_ms, 0.50)) +
            " frame_p95_ms=" + std::to_string(pct_ms(frame_intervals_ms, 0.95)) +
            " det_p50_ms=" + std::to_string(pct_ms(detect_costs_ms, 0.50)) +
            " det_p95_ms=" + std::to_string(pct_ms(detect_costs_ms, 0.95));
        return out;
    };

    while ((ctx.clock->now_s() - wait_start) < effective_bite_timeout_s) {
        const double iter_start_s = ctx.clock->now_s();
        const double next_tick_s = iter_start_s + wait_bite_fast_poll_s;
        if (ctx.should_stop()) return finish(WaitBiteOutcome::Stopped);
        if (iter_start_s >= opts.deadline_s) return finish(WaitBiteOutcome::DurationExpired);

        auto cap = ctx.frames->capture();
        if (opts.strict_pond_result) {
            if (ctx.should_stop()) return finish(WaitBiteOutcome::Stopped);
            const double after_cap_s = ctx.clock->now_s();
            if (after_cap_s >= opts.deadline_s) return finish(WaitBiteOutcome::DurationExpired);
            if ((after_cap_s - wait_start) >= effective_bite_timeout_s) return finish(WaitBiteOutcome::Timeout);
        }
        if (!cap.ok() || (opts.strict_pond_result &&
                          (cap.value.empty() || cap.value.width() != ctx.mapper->frame_width() ||
                           cap.value.height() != ctx.mapper->frame_height()))) {
            out.error_msg = cap.ok() ? "等咬钩期间截屏失败" : cap.error;
            return finish(WaitBiteOutcome::CaptureFailed);
        }

        const ImageView fv = cap.value.view();
        const double now_t = ctx.clock->now_s();
        if (prev_frame_t >= 0.0 && now_t >= prev_frame_t) {
            frame_intervals_ms.push_back((now_t - prev_frame_t) * 1000.0);
        }
        prev_frame_t = now_t;

        bool knock_protects_visual = false;
        bool bite_by_audio_raw = false;
        if (knock_gate != nullptr) {
            const bool avail = knock_gate->available(now_t);
            if (avail) {
                knock_was_available = true;
                bite_by_audio_raw = knock_gate->bite_detected();
                const int k_cnt = knock_gate->knocks();
                const double k_silent = knock_gate->silent_seconds(now_t);
                if (k_cnt > knock_logged_count) {
                    knock_logged_count = k_cnt;
                    detail::emit_info(ctx, "检测到碰钩声（第 " + std::to_string(k_cnt) + " 次），继续等咬钩");
                }
                if (k_cnt > 0 && k_silent < knock_silence_limit_s) {
                    knock_protects_visual = true;
                    if (k_silent < 3.5) {
                        const double last_knock_elapsed = std::max(0.0, (now_t - wait_start) - k_silent);
                        const double cap = (k_cnt >= 2)
                                               ? std::min(17.5, std::max(opts.timeout_s + 4.5,
                                                                         last_knock_elapsed + 6.0))
                                               : std::min(14.5, std::max(opts.timeout_s + 3.0,
                                                                         last_knock_elapsed + 5.5));
                        effective_bite_timeout_s = std::max(effective_bite_timeout_s, cap);
                    }
                } else if (k_silent >= knock_silence_limit_s && !bite_by_audio_raw) {
                    if (!knock_gate->silence_retract_trusted(now_t)) {
                        // 流虽活跃（例如 1-LSB 量化底噪）但未观测到有效游戏音频电平：严禁误提前收竿，保持纯视觉等咬钩。
                        if (!knock_low_signal_logged) {
                            knock_low_signal_logged = true;
                            const AudioCastDiagStats d = knock_gate->cast_diag_stats();
                            char lvl_buf[96];
                            const int n = std::snprintf(
                                lvl_buf, sizeof(lvl_buf), "rms_max=%.6f peak_max=%.5f", d.rms_max, d.peak_max);
                            const std::string lvl_str =
                                (n > 0) ? std::string(lvl_buf, std::min<std::size_t>(static_cast<std::size_t>(n), sizeof(lvl_buf) - 1u))
                                        : std::string("rms_max=0 peak_max=0");
                            detail::emit_info(
                                ctx,
                                "音频电平过低（" + lvl_str +
                                    "），跳过静默提前收竿并保持纯视觉等咬钩");
                        }
                    } else {
                        // 提前收竿前先在当前帧快检黄钩图标（<2ms），避免静默阈值与真咬钩撞车错杀上鱼。
                        if (ctx.bite != nullptr && ctx.bite->ready() &&
                            ctx.bite->detect(fv, *ctx.mapper, nullptr, nullptr, &bd.thresholds).has_value()) {
                            detail::emit_info(ctx, "由黄钩图标极速命中咬钩");
                            return finish(WaitBiteOutcome::Bite);
                        }
                        const int limit_tenths = static_cast<int>(std::lround(knock_silence_limit_s * 10.0));
                        detail::emit_info(ctx, "连续 " + std::to_string(limit_tenths / 10) + "." +
                                                   std::to_string(std::abs(limit_tenths % 10)) +
                                                   " 秒未闻碰钩声，判定未入鱼口提前收竿");
                        if (opts.retract_with_wait_on_knock_silence) {
                            (void)retract_cast_and_wait(ctx);
                        } else {
                            const Point cp = ctx.mapper->point("cast_button");
                            (void)ctx.touch->click(cp.x, cp.y);
                            if (ctx.frames != nullptr && ctx.hud_probe != nullptr) {
                                // 单拍收竿动画实测约 1.25-1.35s；轮询空闲 HUD 期间同步检测黄钩图标，
                                // 自定义短静默档放宽至 1.35s 覆盖完整收竿动画，避免下拍误入非空闲 OCR 卡顿。
                                const double retract_wait_cap_s =
                                    (knock_silence_limit_s < kKnockSilenceSeconds - 1e-6) ? 1.35 : 0.95;
                                const double retract_deadline = ctx.clock->now_s() + retract_wait_cap_s;
                                ctx.clock->sleep_s(0.20);
                                while (!ctx.should_stop() && ctx.clock->now_s() < retract_deadline) {
                                    auto rcap = ctx.frames->capture();
                                    if (rcap.ok() && !rcap.value.empty()) {
                                        if (ctx.bite != nullptr && ctx.bite->ready() &&
                                            ctx.bite->detect(rcap.value.view(), *ctx.mapper, nullptr, nullptr, &bd.thresholds).has_value()) {
                                            detail::emit_info(ctx, "提前收竿竞态窗检出黄钩咬钩图标，直接转入收线");
                                            return finish(WaitBiteOutcome::Bite);
                                        }
                                        if (is_idle_hud(ctx, rcap.value.view())) {
                                            break;
                                        }
                                    }
                                    if (ctx.clock->now_s() + 0.06 >= retract_deadline) {
                                        break;
                                    }
                                    ctx.clock->sleep_s(0.06);
                                }
                            } else {
                                ctx.clock->sleep_s(0.45);
                            }
                        }
                        return finish(WaitBiteOutcome::CastCancelled);
                    }
                }
            } else if (knock_was_available && !knock_failure_logged) {
                knock_failure_logged = true;
                detail::emit_info(ctx, "碰钩声监听在等待中失效，降级为纯视觉等咬钩");
            }
        }

        const int cur_frame_idx = wait_frame_idx++;
        const bool safety_refine = ((cur_frame_idx % safety_refine_stride) == 0);
        BiteFrameEval ev{};
        auto check_idle_once = [&]() -> bool {
            if (!ev.idle_checked) {
                ev.idle_checked = true;
                ev.idle_now = is_idle_hud(ctx, fv);
            }
            return ev.idle_now;
        };

        // 30Hz 纯黄钩气泡图标主检测（< 2-3ms/帧全屏无漏检）；音频咬钩初报时同帧适度放宽图标门槛，
        // 仅靠放宽阈值边缘命中时须连续 2 帧确认防轻啄误提竿，满足严格阈值仍单帧零延迟瞬发。
        BiteDetectThresholds eff_thr = bd.thresholds;
        if (bite_by_audio_raw && bd.thresholds.audio_relax_margin > 0.0) {
            eff_thr.cc_threshold = std::max(0.50, bd.thresholds.cc_threshold - bd.thresholds.audio_relax_margin);
            eff_thr.sq_threshold = std::max(0.45, bd.thresholds.sq_threshold - bd.thresholds.audio_relax_margin);
        }
        WaitBiteHitDecision hit_dec{};
        if (ctx.bite != nullptr && ctx.bite->ready()) {
            const double det_t0 = ctx.clock->now_s();
            if (opts.fast_bite && opts.bobber_hint.has_value()) {
                const bool due_full = ((now_t - last_full_bite_scan_t) >= fast_bite_full_scan_interval_s);
                const Rect local_roi = due_full
                                           ? Rect{}
                                           : BiteDetector::fast_bite_local_roi(
                                                 *opts.bobber_hint, *ctx.mapper, fv.width(), fv.height());
                if (!due_full && !local_roi.empty()) {
                    ev.bite_hit = ctx.bite->detect(fv, *ctx.mapper, nullptr, &local_roi, &eff_thr, opts.bobber_hint);
                    ++fast_local_scans;
                    // 音频咬钩初报但浮漂局部 ROI 未命中时（如鱼漂漂出局部框），再回退全屏兜底，平时避免每帧全屏扫拖慢 30Hz。
                    if (!ev.bite_hit.has_value() && bite_by_audio_raw) {
                        ev.bite_hit = ctx.bite->detect(fv, *ctx.mapper, nullptr, nullptr, &eff_thr, opts.bobber_hint);
                        last_full_bite_scan_t = now_t;
                        ++fast_full_scans;
                    }
                } else {
                    ev.bite_hit = ctx.bite->detect(fv, *ctx.mapper, nullptr, nullptr, &eff_thr, opts.bobber_hint);
                    last_full_bite_scan_t = now_t;
                    ++fast_full_scans;
                }
            } else {
                ev.bite_hit = ctx.bite->detect(fv, *ctx.mapper, nullptr, nullptr, &eff_thr, opts.bobber_hint);
                ++fast_full_scans;
            }
            ev.detect_ms = std::max(0.0, (ctx.clock->now_s() - det_t0) * 1000.0);
            detect_costs_ms.push_back(ev.detect_ms);
            const bool valid_hit_candidate = ev.bite_hit.has_value() && !check_idle_once();
            hit_dec = confirm_wait_bite_hit(
                valid_hit_candidate ? ev.bite_hit : std::nullopt,
                bd.thresholds,
                bite_by_audio_raw,
                audio_relaxed_streak);
            if (hit_dec.confirmed) {
                ev.bite_by_audio = hit_dec.by_audio;
                ev.bite_by_icon = hit_dec.by_icon;
            } else if (hit_dec.pending_audio_relax) {
                // 未确认的音频放宽首帧不触发提竿，清理 ev.bite_hit 避免误导下游逻辑。
                ev.bite_hit.reset();
            }
        } else {
            audio_relaxed_streak = 0;
        }
        if (out.calm_button_baseline.empty() && !ev.got_bite() && !hit_dec.pending_audio_relax &&
            (now_t - wait_start) >= calm_baseline_delay_s) {
            out.calm_button_baseline = cap.value.clone();
        }

        const double cur_fps = base_fps(ActivityPhase::WaitBite);
        const double bite_cc = ev.bite_hit ? ev.bite_hit->cc_score : 0.0;

        if (ev.got_bite()) {
            out.bite_by_audio = ev.bite_by_audio;
            out.bite_cc = bite_cc;
            if (opts.emit_metrics_and_shots) {
                emit_wait_bite_metric(ctx, ev.detect_ms, bite_cc, cur_fps, true, safety_refine);
                JsonValue shot_meta = JsonValue::object();
                shot_meta.set("elapsed_ms", ev.detect_ms);
                shot_meta.set("by_audio", ev.bite_by_audio);
                shot_meta.set("cc_score", bite_cc);
                shot_meta.set("cast", opts.cast_number);
                detail::emit_shot(ctx, "bite", ev.bite_by_audio ? "audio_icon" : "icon", "bite", &shot_meta);
                if (ev.bite_by_audio) {
                    detail::emit_info(ctx, "第 " + std::to_string(opts.cast_number) +
                                               " 竿由音频+黄钩图标极速命中咬钩");
                } else {
                    detail::emit_info(ctx, "第 " + std::to_string(opts.cast_number) +
                                               " 竿由黄钩图标极速命中咬钩");
                }
            } else if (ev.bite_by_audio) {
                detail::emit_info(ctx, "由音频+黄钩图标极速命中咬钩");
            } else {
                detail::emit_info(ctx, "由黄钩图标极速命中咬钩");
            }
            return finish(WaitBiteOutcome::Bite);
        }
        if (opts.emit_metrics_and_shots && (now_t - last_wait_metric_t) >= 2.0) {
            last_wait_metric_t = now_t;
            emit_wait_bite_metric(ctx, ev.detect_ms, 0.0, cur_fps, false, safety_refine);
        }
        if (is_non_choice_dialogue(ctx.dialogue, fv, *ctx.mapper)) {
            out.early_frame = std::move(cap.value);
            return finish(WaitBiteOutcome::EarlyDialogue);
        }
        // #1518 安全点（等咬钩期间未按住抛竿/收线）：先于友邻来电检查被动拜访申请观察器，命中点击后直接换新帧继续。
        if (opts.passive_frame_poll && opts.passive_frame_poll(fv)) {
            if (ctx.should_stop()) return finish(WaitBiteOutcome::Stopped);
            idle_streak = 0;
            audio_relaxed_streak = 0;
            continue;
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
            audio_relaxed_streak = 0;
            continue;
        }
        if ((ctx.clock->now_s() - wait_start) >= opts.cancel_grace_s) {
            if (ev.idle_checked || idle_streak > 0 || (cur_frame_idx % idle_check_stride_after_grace) == 0) {
                const bool idle_now = check_idle_once();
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
                            if (ctx.ocr != nullptr &&
                                (idle_streak == 3 ||
                                 !should_veto_patrol_idle_hud_by_knock(knock_protects_visual, idle_streak))) {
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
                        if (should_veto_patrol_idle_hud_by_knock(knock_protects_visual, idle_streak)) {
                            if (!knock_veto_logged) {
                                knock_veto_logged = true;
                                detail::emit_info(
                                    ctx, "已检测到碰钩声（" + std::to_string(knock_logged_count) +
                                             " 次），暂停视觉提前收竿，继续等咬钩");
                            }
                            detail::sleep_until_deadline(ctx.clock, next_tick_s);
                            continue;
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
                                      double max_post_wait_s,
                                      bool fast_bite,
                                      const ImageView& pre_calm_button_baseline,
                                      std::function<bool(const ImageView&)> passive_frame_poll,
                                      double knock_silence_timeout_s,
                                      NetworkReconnectGuard* net_guard) {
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
    bool bite_by_audio = false;
    double bite_cc = 0.0;
    bool got_early_dialogue = false;
    bool duration_expired = false;
    Image early_frame;
    Image calm_button_baseline;
    std::string bite_perf_log;
    double bite_wait_s = 0.0;

    const auto fishing_prof = load_fishing_tuning_profile(ctx.resolver);
    IKnockGate* knock_gate = cfg.use_knock_audio ? ctx.knock_gate : nullptr;
    struct KnockDisarmOnExit {
        IKnockGate* gate = nullptr;
        ~KnockDisarmOnExit() {
            if (gate != nullptr) gate->disarm();
        }
    } disarm_knock_on_exit{knock_gate};

    if (!already_bitten) {
        WaitBiteOptions wopts{};
        wopts.timeout_s = cfg.bite_timeout_s;
        wopts.deadline_s = deadline_s;
        wopts.cancel_grace_s = 1.8;
        wopts.bobber_hint = bobber_hint;
        wopts.strict_pond_result = strict_pond_result;
        wopts.check_stamina_hot = true;
        wopts.use_knock_audio = cfg.use_knock_audio;
        wopts.fast_bite = fast_bite;
        wopts.knock_silence_timeout_s = knock_silence_timeout_s;
        wopts.calm_baseline_delay_s = fishing_prof->bite_detect.patrol_calm_baseline_delay_s;
        wopts.calm_baseline_delay_explicit = true;
        wopts.passive_frame_poll = passive_frame_poll;
        WaitBiteResult wr = wait_for_bite_30hz(ctx, wopts, last_call_check_t);
        bite_wait_s = wr.wait_s;
        bite_by_audio = wr.bite_by_audio;
        bite_cc = wr.bite_cc;
        calm_button_baseline = std::move(wr.calm_button_baseline);
        bite_perf_log = std::move(wr.bite_perf_log);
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

    bool pond_timeout_non_idle_hud = false;
    if (!got_early_dialogue && !got_bite && strict_pond_result) {
        if (can_start_pond() && ctx.clock->now_s() + 0.70 < deadline_s) {
            auto frame_ok = [&](const Image& f) {
                return can_start_pond() && !f.empty() && f.width() == ctx.mapper->frame_width() &&
                       f.height() == ctx.mapper->frame_height();
            };
            int last_chance_audio_relaxed_streak = 0;
            auto check_last_chance_bite = [&](Image& frame, bool* out_pending_relax = nullptr) -> bool {
                if (out_pending_relax != nullptr) *out_pending_relax = false;
                const ImageView fv_chk = frame.view();
                const double now_chk = ctx.clock->now_s();
                if (is_non_choice_dialogue(ctx.dialogue, fv_chk, *ctx.mapper)) {
                    got_early_dialogue = true;
                    early_frame = std::move(frame);
                    detail::emit_info(ctx, "等咬超时前复检帧捕获渔获对话，转入正常结算");
                    return true;
                }
                bool bite_by_audio_chk = false;
                if (knock_gate != nullptr && knock_gate->available(now_chk)) {
                    bite_by_audio_chk = knock_gate->bite_detected();
                }
                const BiteDetectThresholds& strict_chk_thr = fishing_prof->bite_detect.thresholds;
                BiteDetectThresholds chk_thr = strict_chk_thr;
                if (bite_by_audio_chk && chk_thr.audio_relax_margin > 0.0) {
                    chk_thr.cc_threshold = std::max(0.50, chk_thr.cc_threshold - chk_thr.audio_relax_margin);
                    chk_thr.sq_threshold = std::max(0.45, chk_thr.sq_threshold - chk_thr.audio_relax_margin);
                }
                const std::optional<BiteHit> hit =
                    (ctx.bite != nullptr && ctx.bite->ready())
                        ? ctx.bite->detect(fv_chk, *ctx.mapper, nullptr, nullptr, &chk_thr, bobber_hint)
                        : std::nullopt;
                const bool idle_chk = (ctx.hud_probe != nullptr) &&
                                      ctx.hud_probe->is_idle_hud(fv_chk, *ctx.mapper);
                const WaitBiteHitDecision hit_dec = confirm_wait_bite_hit(
                    (hit.has_value() && !idle_chk) ? hit : std::nullopt,
                    strict_chk_thr,
                    bite_by_audio_chk,
                    last_chance_audio_relaxed_streak);
                if (out_pending_relax != nullptr) {
                    *out_pending_relax = hit_dec.pending_audio_relax;
                }
                if (hit_dec.confirmed) {
                    got_bite = true;
                    bite_by_audio = hit_dec.by_audio;
                    bite_cc = hit->cc_score;
                    detail::emit_info(ctx, "等咬超时前复检帧捕获延迟黄钩咬钩图标，直接进入收线");
                    return true;
                }
                return false;
            };
            auto first = ctx.frames->capture();
            if (first.ok() && frame_ok(first.value)) {
                if (!check_last_chance_bite(first.value)) {
                    const bool first_non_idle =
                        (ctx.hud_probe != nullptr) && !ctx.hud_probe->is_idle_hud(first.value.view(), *ctx.mapper);
                    if (first_non_idle) {
                        ctx.clock->sleep_s(0.07);
                        if (!can_start_pond()) return CastReelOutcome::Stopped;
                        auto second = ctx.frames->capture();
                        if (second.ok() && frame_ok(second.value)) {
                            bool second_pending_relax = false;
                            if (!check_last_chance_bite(second.value, &second_pending_relax)) {
                                bool third_confirmed = false;
                                // 若第 2 帧恰好出现音频放宽边缘首帧，立即 35ms 快补采 1 帧复核，避免末帧延迟黄钩被 2 帧确认硬丢弃。
                                if (second_pending_relax && ctx.clock->now_s() + 0.08 < deadline_s) {
                                    ctx.clock->sleep_s(0.035);
                                    if (!can_start_pond()) return CastReelOutcome::Stopped;
                                    auto third = ctx.frames->capture();
                                    if (third.ok() && frame_ok(third.value)) {
                                        third_confirmed = check_last_chance_bite(third.value);
                                    }
                                }
                                if (!third_confirmed) {
                                    pond_timeout_non_idle_hud =
                                        !ctx.hud_probe->is_idle_hud(second.value.view(), *ctx.mapper);
                                }
                            }
                        }
                    }
                }
            }
        }
        if (!can_start_pond()) return CastReelOutcome::Stopped;
    }

    // 复检窗口已彻底结束，进入收线/结算或返回巡逻前显式卸膛，避免拉鱼阶段空跑 200Hz FFT。
    if (knock_gate != nullptr) {
        knock_gate->disarm();
    }
    auto format_bite_diag = [&]() -> std::string {
        char cc_buf[16];
        std::snprintf(cc_buf, sizeof(cc_buf), "%.3f", bite_cc);
        return " by_audio=" + std::string(bite_by_audio ? "1" : "0") +
               " bite_cc=" + std::string(cc_buf);
    };
    ReelResult rr{};
    if (got_early_dialogue) {
        PETIT_DBG_LOG(ctx, "[TELEM][BITE] algo=" + std::string(active_fishing_algo()) +
                               " outcome=early_dialogue wait_ms=" +
                               std::to_string(static_cast<int>(std::lround(bite_wait_ms))) +
                               format_bite_diag() +
                               bite_perf_log);
        rr.outcome = ReelOutcome::NewCatch;
        rr.dialogue_frame = std::move(early_frame);
    } else if (got_bite) {
        detail::emit_info(ctx, "检测到咬钩！开始收线控线……");
        PETIT_DBG_LOG(ctx, "[TELEM][BITE] algo=" + std::string(active_fishing_algo()) +
                               " outcome=bite wait_ms=" +
                               std::to_string(static_cast<int>(std::lround(bite_wait_ms))) +
                               format_bite_diag() +
                               bite_perf_log);
        FixedFishingConfig fcfg{};
        fcfg.reel_timeout_s = strict_pond_result
                                  ? std::min(cfg.reel_timeout_s, std::max(0.0, deadline_s - ctx.clock->now_s()))
                                  : cfg.reel_timeout_s;
        fcfg.gentle_redline = cfg.gentle_redline;
        fcfg.ocr_catch_name = cfg.ocr_catch_name || strict_pond_result || cfg.radiant_screenshot.enabled;
        fcfg.radiant_screenshot = cfg.radiant_screenshot;
        fcfg.cast_strategy = cfg.cast_strategy;
        const double reel_t0 = ctx.clock->now_s();
        const ImageView effective_calm_baseline =
            !calm_button_baseline.empty() ? calm_button_baseline.view() : pre_calm_button_baseline;
        rr = run_reel_loop(ctx, fcfg, illum_cache, effective_calm_baseline, net_guard);
        if (FishingFunnel* af = active_fishing_funnel()) {
            af->record_stage_s(FunnelStage::Reel, std::max(0.0, ctx.clock->now_s() - reel_t0));
        }
        out.red_events += rr.red_events;
        if (strict_pond_result && !can_start_pond()) {
            return CastReelOutcome::Stopped;
        }
        if (rr.outcome != ReelOutcome::Caught && rr.outcome != ReelOutcome::NewCatch) {
            if (rr.outcome == ReelOutcome::NetworkFatal) {
                out.ok = false;
                out.error_code = rr.network_error_code.empty() ? "NETWORK_DISCONNECTED" : rr.network_error_code;
                out.interrupt_reason = "network_fatal";
                out.message = rr.network_message.empty() ? "收线期间检测到致命断线弹窗，已安全停止" : rr.network_message;
                return CastReelOutcome::Stopped;
            }
            if (rr.outcome == ReelOutcome::NetworkRecovered) {
                detail::emit_info(ctx, "收线期间检测到网络断线弹窗并已自动重连恢复，跳过本竿继续巡逻");
                return CastReelOutcome::Escaped;
            }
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
        auto coastal_retract_to_idle = [&]() {
            if (ctx.frames != nullptr && ctx.mapper != nullptr && !ctx.should_stop()) {
                if (auto pre = ctx.frames->capture(); pre.ok() && !pre.value.empty() &&
                    is_idle_hud(ctx, pre.value.view())) {
                    return;
                }
            }
            const Point cp = ctx.mapper->point("cast_button");
            (void)ctx.touch->click(cp.x, cp.y);
            const double t0_ret = ctx.clock->now_s();
            ctx.clock->sleep_s(0.15);
            while (!ctx.should_stop() && (ctx.clock->now_s() - t0_ret) < 0.60) {
                if (ctx.frames != nullptr && ctx.mapper != nullptr) {
                    if (auto post = ctx.frames->capture(); post.ok() && !post.value.empty() &&
                        is_idle_hud(ctx, post.value.view())) {
                        break;
                    }
                }
                ctx.clock->sleep_s(0.06);
            }
        };
        if (duration_expired) {
            detail::emit_info(ctx, "等待咬钩期间达到巡海/自定义时长上限，收竿安全收尾");
            coastal_retract_to_idle();
            return CastReelOutcome::Stopped;
        }
        ++out.bite_timeouts;
        if (session_stats != nullptr) ++session_stats->bite_timeouts;
        PETIT_DBG_LOG(ctx, "[TELEM][BITE] algo=" + std::string(active_fishing_algo()) +
                               " outcome=timeout wait_ms=" +
                               std::to_string(static_cast<int>(std::lround(bite_wait_ms))) +
                               format_bite_diag() +
                               bite_perf_log);
        detail::emit_warn(ctx, "抛钩等咬超时（未出现黄钩咬钩图标），收竿继续巡逻");
        coastal_retract_to_idle();
        return CastReelOutcome::Miss;
    } else {
        // 仅鱼塘严格模式（strict_pond_result == true）：已在上方完成双帧咬钩/对话复检与空闲 HUD 判定，
        // 仅确认未咬钩、非对话后才计入 bite_timeouts 并执行有界安全收竿防挂线。
        ++out.bite_timeouts;
        if (session_stats != nullptr) ++session_stats->bite_timeouts;
        PETIT_DBG_LOG(ctx, "[TELEM][BITE] algo=" + std::string(active_fishing_algo()) +
                               " outcome=timeout_pond wait_ms=" +
                               std::to_string(static_cast<int>(std::lround(bite_wait_ms))) +
                               format_bite_diag() +
                               bite_perf_log);
        if (!can_start_pond()) return CastReelOutcome::Stopped;
        if (pond_timeout_non_idle_hud && ctx.clock->now_s() + 0.60 < deadline_s) {
            const Point cp = ctx.mapper->point("cast_button");
            if (ctx.touch->click(cp.x, cp.y)) ctx.clock->sleep_s(0.6);
            detail::emit_warn(ctx, "等咬超时且界面仍处于持线态，执行有界安全收竿");
        } else {
            detail::emit_warn(ctx, "等咬超时，当前已处于空闲界面，无需补点收竿");
        }
        return CastReelOutcome::Miss;
    }

    // #1518 收线松指后、渔获结算前安全抓帧点：避免结算 OCR 吃掉拜访申请弹窗剩余存活时间。
    if (passive_frame_poll && !ctx.should_stop() && (!strict_pond_result || can_start_pond())) {
        if (auto settle_probe = ctx.frames->capture(); settle_probe.ok() && !settle_probe.value.empty()) {
            (void)passive_frame_poll(settle_probe.value.view());
            if (ctx.should_stop() || (strict_pond_result && !can_start_pond())) {
                return CastReelOutcome::Stopped;
            }
        }
    }

    detail::SettleReelOptions sopts{};
    sopts.ocr_catch_name = cfg.ocr_catch_name;
    sopts.radiant_screenshot = cfg.radiant_screenshot.enabled;
    sopts.strict_pond_result = strict_pond_result;
    sopts.allow_visual_toast_fallback = allow_visual_toast_fallback;
    sopts.max_post_wait_s = max_post_wait_s;
    sopts.post_wait_poll_s = 0.10;
    sopts.max_dialogue_dismiss_clicks = 6;
    sopts.dialogue_dismiss_sleep_s = 0.40;
    sopts.deadline_s = deadline_s;
    if (strict_pond_result) {
        sopts.can_continue = can_start_pond;
    }
    if (ctx.async_catch_settler != nullptr) {
        ctx.async_catch_settler->poll_apply_completed();
    }
    // 异步渔获结算快通道：正常起鱼已由收线循环视觉确认左栏吐司弹出且非红线爆张力时，
    // 立即将已截好的吐司裁剪帧交由后台工作线程跑 PP-OCRv6 与上报指标，主线程 <1ms 放行开下一竿。
    if (fishing_core::can_submit_async_catch_job(ctx, rr, sopts)) {
        ++out.total_catches;
        const std::string_view mode_tag =
            (session_stats != nullptr && !session_stats->mode.empty())
                ? std::string_view(session_stats->mode)
                : (strict_pond_result ? std::string_view("pond") : std::string_view("patrol"));
        const std::string_view task_tag =
            (session_stats != nullptr && !session_stats->task.empty())
                ? std::string_view(session_stats->task)
                : (strict_pond_result ? std::string_view("PetitInlandLakeFishing") : std::string_view("coastal_fishing"));
        fishing_core::AsyncCatchJob job{};
        job.rr = std::move(rr);
        job.settle_opts = sopts;
        job.harvest_catalog = detail::resolve_fishing_harvest_catalog(ctx.resolver);
        job.mapper = *ctx.mapper;
        job.ocr_catch_name = cfg.ocr_catch_name;
        job.radiant_cfg = cfg.radiant_screenshot;
        job.task = std::string(task_tag);
        job.mode = std::string(mode_tag);
        job.session_id = session_stats ? session_stats->session_id : std::string{};
        job.log_prefix = "巡逻上鱼：";
        job.log_suffix = "｜累计上鱼 " + std::to_string(out.total_catches) +
                         " / 抛竿 " + std::to_string(out.casts_attempted) +
                         " / 鱼影 " + std::to_string(out.fish_sighted) +
                         " / 红线 " + std::to_string(out.red_events);
        job.is_gold_shadow = is_gold_shadow;
        job.emit_metrics = (session_stats != nullptr);
        job.casts = out.casts_attempted;
        job.catches = out.total_catches;
        job.red_events = out.red_events;
        job.eats = out.eat_attempts;
        job.escaped = session_stats ? session_stats->escaped : 0;
        job.bite_timeouts = session_stats ? session_stats->bite_timeouts : out.bite_timeouts;
        job.reel_timeouts = session_stats ? session_stats->reel_timeouts : out.reel_timeouts;
        job.timeouts = session_stats ? session_stats->timeouts() : (out.bite_timeouts + out.reel_timeouts);
        job.duration_s = (session_stats != nullptr && ctx.clock != nullptr)
                             ? std::max(0.0, ctx.clock->now_s() - session_stats->session_start_s)
                             : 0.0;
        PatrolFishingResult* out_ptr = &out;
        job.on_main_thread_apply = [out_ptr](const detail::SettleReelResult& settled,
                                             const std::optional<std::string>& recorded_name) {
            if (settled.outcome == detail::SettledReelOutcome::Caught) {
                if (settled.is_new_catch) ++out_ptr->new_catches;
                if (settled.is_radiant) ++out_ptr->radiant_catches;
                if (recorded_name.has_value() && !recorded_name->empty()) {
                    ++out_ptr->harvest_counts[*recorded_name];
                }
            } else {
                if (out_ptr->total_catches > 0) {
                    --out_ptr->total_catches;
                }
                ++out_ptr->escaped;
            }
        };
        fishing_core::submit_async_catch_job(*ctx.async_catch_settler, std::move(job));
        return CastReelOutcome::Caught;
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
        if (settled.is_radiant) {
            detail::emit_radiant_catch_alert(
                ctx, session_stats->task, session_stats->mode,
                recorded_name.value_or(""), out.casts_attempted);
        }
    } else if (settled.is_radiant) {
        const std::string_view fallback_mode =
            strict_pond_result ? std::string_view("pond") : std::string_view("coastal");
        const std::string_view fallback_task =
            strict_pond_result ? std::string_view("PetitInlandLakeFishing") : std::string_view("coastal_fishing");
        detail::emit_radiant_catch_alert(
            ctx, fallback_task, fallback_mode, recorded_name.value_or(""), out.casts_attempted);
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
                                               double max_post_wait_s,
                                               bool fast_bite,
                                               const ImageView& pre_calm_button_baseline,
                                               std::function<bool(const ImageView&)> passive_frame_poll,
                                               double knock_silence_timeout_s,
                                               NetworkReconnectGuard* net_guard) {
    fishing_core::PatrolSessionStats stats{
        "PetitInlandLakeFishing", "pond", session_id, session_start_s,
        escaped, result.bite_timeouts, result.reel_timeouts,
    };
    const auto outcome = fishing_core::run_one_bite_and_reel(
        ctx, cfg, illuminant, result, last_call_check_s,
        nullptr, deadline, bobber, &stats, gold, true, already_bitten,
        allow_visual_toast_fallback, max_post_wait_s, fast_bite, pre_calm_button_baseline,
        std::move(passive_frame_poll), knock_silence_timeout_s, net_guard);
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
