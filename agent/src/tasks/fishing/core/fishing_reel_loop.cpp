#include "fishing_core.hpp"
#include "fishing_reel_guards.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "petit/common/input/input_guards.hpp"
#include "petit/fishing_funnel.hpp"
#include "petit/hud_icon_tiny_classifier.hpp"
#include "petit/network_recovery.hpp"
#include "petit/redline_detector.hpp"
#include "petit/reel_background.hpp"

namespace petit {

ReelResult run_reel_loop(TaskContext& ctx,
                         const FixedFishingConfig& cfg,
                         IlluminantCache& illum_cache,
                         const ImageView& calm_button_baseline,
                         NetworkReconnectGuard* net_guard) {
    PETIT_OP_SPAN(common::OpCategory::Action, "reel");
    ReelResult res{};
    if (ctx.frames == nullptr || ctx.touch == nullptr || ctx.clock == nullptr || ctx.mapper == nullptr) {
        res.outcome = ReelOutcome::CaptureFailed;
        return res;
    }

    const auto fishing_prof = load_fishing_tuning_profile(ctx.resolver);
    const ReelTuningProfile& rp = fishing_prof->reel;
    const double eff_initial_lift_hold_s =
        (std::abs(cfg.initial_lift_hold_s - FixedFishingConfig{}.initial_lift_hold_s) < 1e-9)
            ? rp.initial_lift_hold_s : cfg.initial_lift_hold_s;

    const Point cast_pt = ctx.mapper->point("cast_button");
    const double start_s = ctx.clock->now_s();
    ReelTensionConfig tension_cfg{};
    tension_cfg.round1_red_min_grace_s = rp.round1_red_min_grace_s;
    tension_cfg.round1_red_max_grace_s = rp.round1_red_max_grace_s;
    tension_cfg.late_red_min_grace_s = rp.late_red_min_grace_s;
    tension_cfg.late_red_max_grace_s = rp.late_red_max_grace_s;
    tension_cfg.yellow_preempt_s = rp.yellow_preempt_s;
    tension_cfg.missing_line_release_s = rp.missing_line_release_s;
    tension_cfg.approach_min_vel_720 = rp.approach_min_vel_720;
    tension_cfg.late_pulse_tap_scale = rp.late_pulse_tap_scale;
    tension_cfg.yellow_clear_confirm_s = rp.yellow_clear_confirm_s;
    tension_cfg.yellow_preempt_enabled = rp.yellow_preempt_enabled;
    tension_cfg.non_red_missing_line_release = rp.non_red_missing_line_release;
    RedLinePulser pulser(ctx.touch->capability(),
                         rp.redline_clear_confirm_frames,
                         rp.redline_event_debounce_s,
                         tension_cfg);
    MaaPetitRedFlushConfig mp_flush_cfg{};
    mp_flush_cfg.red_hold_s = rp.red_flush_hold_s;
    mp_flush_cfg.red_release_s = rp.red_flush_release_s;
    mp_flush_cfg.entry_min_hold_s = rp.red_entry_min_hold_s;
    mp_flush_cfg.event_debounce_s = rp.redline_event_debounce_s;
    MaaPetitRedFlushController maapetit_ctrl(ctx.touch->capability(), mp_flush_cfg);
    auto active_red_events = [&]() noexcept -> int {
        return rp.maapetit_red_flush ? maapetit_ctrl.red_event_count() : pulser.red_event_count();
    };
    RoundLineLock line_lock(ctx.mapper->roi("red_line"), ctx.mapper->scale(), rp.round_lock_pad_x_720, rp.round_lock_pad_y_720);
    ReelBackgroundModel bg_model(ctx.mapper->roi("red_line"), ctx.mapper->scale());
    ReelLineProgressTracker progress_tracker(rp.approach_min_vel_720);
    LineTensionLevel prev_tension_level = LineTensionLevel::None;

    bool holding = false;
    double pull_phase_start_s = -1.0;
    double pull_hold_started_s = -1.0;
    double pull_hold_time_sum_s = 0.0;
    auto reset_tension_trackers = [&]() {
        pulser.reset();
        maapetit_ctrl.reset();
        if (holding) {
            maapetit_ctrl.note_hold_started(ctx.clock->now_s());
        }
        line_lock.reset();
        bg_model.reset();
        progress_tracker.reset();
        prev_tension_level = LineTensionLevel::None;
    };
    auto ensure_hold = [&]() {
        if (!holding && ctx.touch->down(0, cast_pt.x, cast_pt.y)) {
            holding = true;
            const double t_now = ctx.clock->now_s();
            maapetit_ctrl.note_hold_started(t_now);
            if (pull_hold_started_s < 0.0) {
                pull_hold_started_s = t_now;
            }
        }
    };
    auto ensure_release = [&]() {
        if (holding || ctx.touch->is_pressed(0)) {
            (void)ctx.touch->up(0);
            if (holding && pull_hold_started_s >= 0.0 && pull_phase_start_s >= 0.0) {
                const double seg_start = std::max(pull_hold_started_s, pull_phase_start_s);
                pull_hold_time_sum_s += std::max(0.0, ctx.clock->now_s() - seg_start);
            }
            holding = false;
            pull_hold_started_s = -1.0;
            maapetit_ctrl.note_released();
        }
    };

    const CastStrategyProfile cast_prof = resolve_effective_cast_strategy_profile(cfg.cast_strategy, ctx.resolver);
    double first_hold_down_s = -1.0;
    if (cast_prof.reel_immediate_hold_on_bite) {
        // 咬钩瞬间即刻长按起竿，消除 60ms+55ms 短点松手空窗，并记录落指时刻供防 9ms 护栏使用。
        ensure_hold();
        first_hold_down_s = ctx.clock->now_s();
    } else {
        // mobile_refined：咬钩后先执行一次起竿短点，让客户端切换出「普通鱼黄色波动」或「拉线鱼白色渔轮」。
        ensure_hold();
        ctx.clock->sleep_s(0.060);
        ensure_release();
        ctx.clock->sleep_s(0.055);
    }

    fishing_core::ReelModeState mode_state{};
    fishing_core::ReelToastPauseState toast_pause_state{};
    fishing_core::ReelEarlyPullRecoveryState early_pull_recovery{};
    fishing_core::ReelOrdinaryWatchdogState ordinary_watchdog{};
    double ordinary_entered_s = -1e9;
    [[maybe_unused]] double reel_cap_ms_sum = 0.0;
    [[maybe_unused]] double reel_det_ms_sum = 0.0;
    double reel_proc_ema_s = 0.0;
    [[maybe_unused]] int reel_frames = 0;
    [[maybe_unused]] int reel_none_frames = 0;
    [[maybe_unused]] int reel_release_frames = 0;
    [[maybe_unused]] int reel_non_red_release_frames = 0;
    [[maybe_unused]] int reel_red_release_frames = 0;
    [[maybe_unused]] int reel_hold_frames = 0;
    [[maybe_unused]] float max_ml_wheel_prob = 0.0f;
    [[maybe_unused]] float max_ml_yellow_prob = 0.0f;
    [[maybe_unused]] int mode_switch_ms = -1;
    bool logged_long_pull_25s = false;
    bool logged_long_pull_45s = false;
    [[maybe_unused]] auto reel_outcome_str = [](ReelOutcome oc) noexcept -> const char* {
        switch (oc) {
        case ReelOutcome::Caught: return "caught";
        case ReelOutcome::NewCatch: return "new_catch";
        case ReelOutcome::Timeout: return "timeout";
        case ReelOutcome::Stopped: return "stopped";
        case ReelOutcome::CaptureFailed: return "capture_failed";
        case ReelOutcome::NetworkRecovered: return "network_recovered";
        case ReelOutcome::NetworkFatal: return "network_fatal";
        }
        return "unknown";
    };
    auto reel_telem_guard = common::make_scope_guard(
        [&]() {
            const double end_s = ctx.clock->now_s();
            [[maybe_unused]] const double total_ms = std::max(0.0, (end_s - start_s) * 1000.0);
            [[maybe_unused]] const int hold_pct =
                (reel_hold_frames + reel_release_frames > 0)
                    ? static_cast<int>(std::lround(100.0 * reel_hold_frames /
                                                   static_cast<double>(reel_hold_frames + reel_release_frames)))
                    : 100;
            double held_time_s = pull_hold_time_sum_s;
            if (holding && pull_hold_started_s >= 0.0 && pull_phase_start_s >= 0.0) {
                held_time_s += std::max(0.0, end_s - std::max(pull_hold_started_s, pull_phase_start_s));
            }
            const double pull_span_s =
                (pull_phase_start_s >= 0.0) ? std::max(0.0, end_s - pull_phase_start_s) : 0.0;
            [[maybe_unused]] const int duty_pct =
                (pull_span_s > 0.05)
                    ? std::clamp(static_cast<int>(std::lround(100.0 * held_time_s / pull_span_s)), 0, 100)
                    : hold_pct;
            const std::string_view algo_tag = active_fishing_algo();
            const bool emit_coastal_summary = (algo_tag == "coastal");
            if (emit_coastal_summary || ::petit::common::is_debug_log_enabled()) {
                const std::string telem_line =
                    "[TELEM][REEL] algo=" + std::string(algo_tag) +
                    " outcome=" + std::string(reel_outcome_str(res.outcome)) +
                    " total_ms=" + std::to_string(static_cast<int>(std::lround(total_ms))) +
                    " cap_ms=" + std::to_string(static_cast<int>(std::lround(reel_cap_ms_sum))) +
                    " det_ms=" + std::to_string(static_cast<int>(std::lround(reel_det_ms_sum))) +
                    " frames=" + std::to_string(reel_frames) +
                    " mode=" + std::string(mode_state.line_pull_confirmed ? "pull" : (mode_state.ordinary_ripple_mode ? "tap" : "init")) +
                    " red_ev=" + std::to_string(res.red_events) +
                    " y_pre=" + std::to_string(pulser.yellow_preempt_count()) +
                    " none_f=" + std::to_string(reel_none_frames) +
                    " rel_f=" + std::to_string(reel_release_frames) +
                    " nred_rel=" + std::to_string(reel_non_red_release_frames) +
                    " red_rel=" + std::to_string(reel_red_release_frames) +
                    " hold_pct=" + std::to_string(hold_pct) +
                    " duty_pct=" + std::to_string(duty_pct) +
                    " mp_flush=" + std::to_string(rp.maapetit_red_flush ? 1 : 0) +
                    " taps=" + std::to_string(res.pulse_taps) +
                    " mode_ms=" + std::to_string(mode_switch_ms) +
                    " w_max=" + std::to_string(static_cast<int>(std::lround(max_ml_wheel_prob * 100.0f))) +
                    " y_max=" + std::to_string(static_cast<int>(std::lround(max_ml_yellow_prob * 100.0f))) +
                    " pop_in=" + std::to_string(res.saw_toast_visual_pop_in ? 1 : 0) +
                    " near_red=" + std::to_string(res.ended_near_red_tension ? 1 : 0) +
                    " toast_n=" + std::to_string(res.catch_toast_frames.size());
                if (emit_coastal_summary) {
                    detail::emit_info(ctx, telem_line);
                } else {
                    detail::emit_debug(ctx, telem_line);
                }
            }
        },
        [&ctx](std::string_view err) {
            ctx.emit_log(std::string("[warn] ReelTelemGuard 退出日志异常: ") + std::string(err));
        });
    int idle_streak = 0;
    double last_ordinary_tap_up_s = -1.0;
    double last_reel_metric_t = start_s;
    double last_popup_check_t = start_s;
    double last_net_check_t = start_s;
    NetworkReconnectGuard local_net_guard{};
    NetworkReconnectGuard& active_net_guard = (net_guard != nullptr) ? *net_guard : local_net_guard;
    auto check_reel_network_prompt =
        [&](const ImageView& frame_v) -> std::pair<bool, std::optional<ReelOutcome>> {
        if (!detect_center_prompt_modal(frame_v, *ctx.mapper)) {
            return {false, std::nullopt};
        }
        ensure_release();
        const NetworkRecoveryResult nr = active_net_guard.check_and_recover(
            ctx, frame_v, nullptr, /*require_visual_hint=*/false);
        if (nr.outcome == NetworkRecoveryOutcome::Recovered) {
            return {true, ReelOutcome::NetworkRecovered};
        }
        if (nr.outcome == NetworkRecoveryOutcome::Fatal) {
            res.network_error_code = nr.error_code;
            res.network_message = nr.message;
            return {true, ReelOutcome::NetworkFatal};
        }
        if (nr.outcome == NetworkRecoveryOutcome::Stopped) {
            return {true, ReelOutcome::Stopped};
        }
        return {true, std::nullopt};
    };
    double last_bg_red_sample_t = start_s - 1.0;
    std::vector<Segment> bg_pending_segments;
    bg_pending_segments.reserve(6);
    std::vector<Segment> bg_ignore_segments;
    bg_ignore_segments.reserve(6);
    const int full_red_roi_px = ctx.mapper->roi("red_line").area();
    struct ToastCand {
        double score = 0.0;
        double t_s = 0.0;
        CatchToastFrame frame;
    };
    std::vector<ToastCand> toast_buf;
    toast_buf.reserve(4);
    std::vector<std::pair<double, CatchToastFrame>> recent_reel_frames;
    recent_reel_frames.reserve(6);
    double best_toast_full_score = 0.0;
    double best_toast_full_t_s = -1e9;
    Image best_toast_full_frame;
    const bool track_catch_toasts = cfg.ocr_catch_name || cfg.radiant_screenshot.enabled;
    bool toast_baseline_captured = false;
    double baseline_toast_score = 0.0;
    Image baseline_toast_crop;
    bool saw_toast_visual_pop_in = false;
    double last_red_tension_t = -1e9;
    // 拉线鱼确认后连续未见渔轮帧数：1 帧闪烁不丢真实红线，连续 >=2 帧无渔轮（~2.6s 庆祝动画期）不更新 last_red_tension_t；
    // 同时记录未按压态连续无渔轮帧数/起始时间，以及按压态/抬指态无渔轮+无张力鱼线静默起始时间（防死按瞄准态 60s 超时）。
    int pull_no_spool_streak = 0;
    int pull_unheld_no_spool_streak = 0;
    double pull_unheld_no_spool_since_s = -1.0;
    double pull_held_silent_since_s = -1.0;
    double pull_unheld_silent_since_s = -1.0;
    double pull_dead_hold_probe_until_s = -1e9;
    double pull_dead_hold_probe_cooldown_until_s = -1e9;
    Image last_pre_idle_snap_crop;
    Image first_idle_snap_crop;
    const Rect snap_roi_full = detail::line_snap_roi(*ctx.mapper);
    const Rect toast_primary_roi = ctx.mapper->roi("catch_toast");
    auto make_snap_crop = [&](const Image& frame) -> Image {
        const Rect r = snap_roi_full.clamped(frame.width(), frame.height());
        return r.empty() ? Image{} : frame.crop(r);
    };
    auto eval_toast_visual_pop_in = [&](const Image& frame, double ts) -> bool {
        if (ts <= 0.0) return false;
        const Rect r = toast_primary_roi.clamped(frame.width(), frame.height());
        if (r.empty()) return false;
        const Image cur_crop = frame.crop(r);
        return fishing_core::is_new_catch_toast_pop_in(
            ts, cur_crop.view(), baseline_toast_score, baseline_toast_crop.view(), &rp);
    };
    auto make_toast_frame = [&](const Image& frame) {
        const Rect crop = catch_toast_capture_roi(ctx.mapper->roi("catch_toast"), frame.width(), frame.height());
        return CatchToastFrame{frame.crop(crop), crop};
    };
    double last_recent_reel_t = start_s - 1.0;
    auto finalize_toasts = [&]() {
        const double end_t = ctx.clock->now_s();
        toast_buf.erase(std::remove_if(toast_buf.begin(), toast_buf.end(),
                                       [&](const ToastCand& tc) { return (end_t - tc.t_s) > rp.toast_window_s; }),
                        toast_buf.end());
        std::sort(toast_buf.begin(), toast_buf.end(),
                  [](const ToastCand& a, const ToastCand& b) { return a.score > b.score; });
        const double best_ts = toast_buf.empty() ? 0.0 : toast_buf.front().score;
        (void)best_ts;
        bool has_fresh_toast = false;
        res.catch_toast_frames.clear();
        for (auto& tc : toast_buf) {
            if ((end_t - tc.t_s) <= rp.toast_fresh_cutoff_s) has_fresh_toast = true;
            res.catch_toast_frames.push_back(std::move(tc.frame));
        }
        const bool stale_without_pop = (baseline_toast_score > 0.0) && !saw_toast_visual_pop_in;
        if (!stale_without_pop && (res.catch_toast_frames.empty() || !has_fresh_toast) && !recent_reel_frames.empty()) {
            const double target_t = end_t - 1.4;
            std::size_t best_idx = 0;
            double best_dt = 1e9;
            for (std::size_t i = 0; i < recent_reel_frames.size(); ++i) {
                const double dt = std::abs(recent_reel_frames[i].first - target_t);
                if (dt < best_dt) {
                    best_dt = dt;
                    best_idx = i;
                }
            }
            res.catch_toast_frames.push_back(std::move(recent_reel_frames[best_idx].second));
        }
        res.saw_toast_visual_pop_in = saw_toast_visual_pop_in;
        if (cfg.radiant_screenshot.enabled && !best_toast_full_frame.empty()) {
            res.best_toast_full_frame = std::move(best_toast_full_frame);
        }
        PETIT_DBG_LOG(ctx, std::string("[REEL] Done ms=") +
                               std::to_string(static_cast<int>(std::lround((ctx.clock->now_s() - start_s) * 1000.0))) +
                               " mode=" + (mode_state.line_pull_confirmed ? "spool" : (mode_state.logged_ordinary_mode ? "yellow" : "fast")) +
                               " taps=" + std::to_string(res.pulse_taps) +
                               " red_ev=" + std::to_string(active_red_events()) +
                               " toasts=" + std::to_string(res.catch_toast_frames.size()) +
                               " pop_in=" + (saw_toast_visual_pop_in ? "1" : "0") +
                               " best_ts=" + std::to_string(static_cast<int>(std::lround(best_ts))));
    };

    while (true) {
        const double now_s = ctx.clock->now_s();
        const double elapsed = now_s - start_s;
        if (ctx.should_stop()) {
            ensure_release();
            res.outcome = ReelOutcome::Stopped;
            res.red_events = active_red_events();
            return res;
        }
        if (elapsed >= cfg.reel_timeout_s) {
            ensure_release();
            if (auto end_cap = ctx.frames->capture(); end_cap.ok() && !end_cap.value.empty()) {
                res.end_frame = std::move(end_cap.value);
            }
            res.outcome = ReelOutcome::Timeout;
            res.red_events = active_red_events();
            return res;
        }
        // 不变量：旧脉冲模式下进入红线控线态后每次抓帧期间全程保持松键；
        // MaaPetit 高占空比瞬时泄压模式下抓帧期间保持按住，仅达 red_hold_s 阈值时干脆松手 45ms 清零断线计时器。
        if (!rp.maapetit_red_flush && pulser.should_be_released_for_capture()) {
            ensure_release();
        }

        const double pre_cap_s = ctx.clock->now_s();
        auto cap = ctx.frames->capture();
        if (!cap.ok()) {
            ensure_release();
            res.outcome = ReelOutcome::CaptureFailed;
            res.red_events = active_red_events();
            return res;
        }
        const ImageView fv = cap.value.view();
        const double post_cap_s = ctx.clock->now_s();
        const double raw_cap_ms = std::max(0.0, (post_cap_s - pre_cap_s) * 1000.0);
        reel_cap_ms_sum += raw_cap_ms;
        ++reel_frames;
        if (auto* f = active_fishing_funnel(); f && raw_cap_ms > 0.0) {
            f->record_stage_ms(FunnelStage::Capture, raw_cap_ms);
        }
        const double cap_cost_s = std::clamp(post_cap_s - pre_cap_s, 0.0, 0.08);
        const double post_elapsed = post_cap_s - start_s;

        if (!toast_baseline_captured && post_elapsed < 0.35) {
            const bool early_idle = (cfg.idle_confirm_min_s <= 0.01) && fishing_core::is_idle_hud(ctx, fv);
            if (!early_idle) {
                baseline_toast_score = fishing_core::score_catch_toast_frame(fv, *ctx.mapper, &rp);
                res.had_stale_baseline_toast = (baseline_toast_score > 0.0);
                const Rect r = toast_primary_roi.clamped(cap.value.width(), cap.value.height());
                if (!r.empty()) baseline_toast_crop = cap.value.crop(r);
            }
            toast_baseline_captured = true;
        }

        const ReelButtonVisual btn_vis = inspect_reel_button_visual(fv, *ctx.mapper, calm_button_baseline);
        if (btn_vis.ml_wheel_prob > max_ml_wheel_prob) max_ml_wheel_prob = btn_vis.ml_wheel_prob;
        if (btn_vis.ml_yellow_prob > max_ml_yellow_prob) max_ml_yellow_prob = btn_vis.ml_yellow_prob;
        const bool any_spool_now = btn_vis.has_reel_spool || btn_vis.soft_reel_spool;
        // 当帧右下角仍可见渔轮或普通鱼黄波时，说明战斗明确未结束：既禁止暂止拉线/连点，也避免把海浪/好友吐司误锁为本竿弹出证据。
        const bool active_fight_btn_now =
            any_spool_now || (!mode_state.line_pull_confirmed && btn_vis.has_yellow_ripple);
        bool toast_pop_this_frame = false;

        if (post_elapsed >= 0.35 || cfg.idle_confirm_min_s <= 0.01) {
            const double ts = fishing_core::score_catch_toast_frame(fv, *ctx.mapper, &rp);
            toast_pop_this_frame = eval_toast_visual_pop_in(cap.value, ts);
            // 拉线鱼战斗中镜头大幅晃动易把左栏海浪白沫误判为 pop_in，导致退环时吐司尚未淡入就跳过同步补等窗被离线 OCR 误回退；
            // 仅在普通鱼/未锁态或拉线鱼渔轮已连续消失 >=2 帧（进入真实结算庆祝期）后才置位 saw_toast_visual_pop_in。
            const bool allow_mid_fight_pop_in =
                !mode_state.line_pull_confirmed || (pull_no_spool_streak >= 2);
            if (toast_pop_this_frame && !active_fight_btn_now && allow_mid_fight_pop_in) {
                saw_toast_visual_pop_in = true;
            }
            if (track_catch_toasts) {
                if ((post_cap_s - last_recent_reel_t) >= 0.35) {
                    last_recent_reel_t = post_cap_s;
                    recent_reel_frames.emplace_back(post_cap_s, make_toast_frame(cap.value));
                    if (recent_reel_frames.size() > 6) {
                        recent_reel_frames.erase(recent_reel_frames.begin());
                    }
                }
                const bool fresh_toast_allowed = (baseline_toast_score <= 0.0) || saw_toast_visual_pop_in;
                if (ts > 0.0 && fresh_toast_allowed) {
                    toast_buf.erase(
                        std::remove_if(toast_buf.begin(), toast_buf.end(),
                                       [&](const ToastCand& tc) { return (post_cap_s - tc.t_s) > rp.toast_window_s; }),
                        toast_buf.end());
                    if (cfg.radiant_screenshot.enabled &&
                        (ts > best_toast_full_score || (post_cap_s - best_toast_full_t_s) > rp.toast_window_s)) {
                        best_toast_full_score = ts;
                        best_toast_full_t_s = post_cap_s;
                        best_toast_full_frame = cap.value.clone();
                    }
                    bool merged_recent = false;
                    for (auto& tc : toast_buf) {
                        if (std::abs(post_cap_s - tc.t_s) < 0.18) {
                            merged_recent = true;
                            if (ts > tc.score) {
                                tc.score = ts;
                                tc.t_s = post_cap_s;
                                tc.frame = make_toast_frame(cap.value);
                            }
                            break;
                        }
                    }
                    if (!merged_recent) {
                        if (toast_buf.size() < 3) {
                            toast_buf.push_back({ts, post_cap_s, make_toast_frame(cap.value)});
                        } else {
                            auto min_it = std::min_element(
                                toast_buf.begin(), toast_buf.end(),
                                [](const ToastCand& a, const ToastCand& b) { return a.score < b.score; });
                            if (min_it != toast_buf.end() && ts > min_it->score) {
                                min_it->score = ts;
                                min_it->t_s = post_cap_s;
                                min_it->frame = make_toast_frame(cap.value);
                            }
                        }
                    }
                }
            }
        }

        // 优先级 1：新图鉴/特殊渔获对话气泡（排除 DialogueKind::Choice 普通选项气泡）。
        if (fishing_core::is_non_choice_dialogue(ctx.dialogue, fv, *ctx.mapper)) {
            ensure_release();
            finalize_toasts();
            res.outcome = ReelOutcome::NewCatch;
            res.red_events = active_red_events();
            res.ended_near_red_tension = (last_red_tension_t > -1e8) && ((post_cap_s - last_red_tension_t) <= 1.2);
            res.dialogue_frame = std::move(cap.value);
            return res;
        }

        // 优先级 1.2（#1854）：1.0s 节流检测居中网络断线弹窗，命中视觉门控即松手核验并在未确认断线时屏蔽空闲 HUD 误判。
        bool center_modal_hint = false;
        if ((post_cap_s - last_net_check_t) >= 1.0) {
            last_net_check_t = post_cap_s;
            const auto [modal_hint, net_oc] = check_reel_network_prompt(fv);
            center_modal_hint = modal_hint;
            if (net_oc.has_value()) {
                res.outcome = *net_oc;
                res.red_events = active_red_events();
                res.end_frame = std::move(cap.value);
                return res;
            }
        }

        // 优先级 2：起竿 0.80s 后恢复空闲 HUD -> 退出收线循环。
        // - 常规路径保持连续 2 帧确认防抖；
        // - 普通鱼庆祝尾段（>=3.6s 且吐司暂止）与海岸拉线鱼庆祝尾段（>=3.6s、已松手且连续 >=2 帧 >=0.14s 无渔轮、
        //   无活跃战斗按钮）下，若常驻 25 类 HUD 模型高置信确认持竿常态（RodCastNormal >= 0.88），直接单帧瞬退省 35~60ms。
        if (!center_modal_hint && post_elapsed >= cfg.idle_confirm_min_s && fishing_core::is_idle_hud(ctx, fv)) {
            // 防止 1.0s 节流间隙刚弹出的断线弹窗在模糊背景上透出空闲 HUD 图标导致误判收竿完成。
            const auto [idle_modal_hint, idle_net_oc] = check_reel_network_prompt(fv);
            if (idle_modal_hint) {
                last_net_check_t = post_cap_s;
                if (idle_net_oc.has_value()) {
                    res.outcome = *idle_net_oc;
                    res.red_events = active_red_events();
                    res.end_frame = std::move(cap.value);
                    return res;
                }
                idle_streak = 0;
                first_idle_snap_crop = Image{};
                continue;
            }
            ++idle_streak;
            if (post_elapsed >= 0.35 || cfg.idle_confirm_min_s <= 0.01) {
                if (toast_pop_this_frame) {
                    saw_toast_visual_pop_in = true;
                }
            } else {
                const double ts_idle = fishing_core::score_catch_toast_frame(fv, *ctx.mapper, &rp);
                if (eval_toast_visual_pop_in(cap.value, ts_idle)) {
                    toast_pop_this_frame = true;
                    saw_toast_visual_pop_in = true;
                }
            }
            const bool ordinary_fast_eligible =
                toast_pause_state.paused && !active_fight_btn_now &&
                post_elapsed >= std::max(cfg.idle_confirm_min_s, 3.6);
            const double unheld_no_spool_dur_s =
                (pull_unheld_no_spool_since_s >= 0.0) ? (post_cap_s - pull_unheld_no_spool_since_s) : 0.0;
            const bool coastal_pull_fast_eligible =
                (active_fishing_algo() == "coastal") &&
                mode_state.line_pull_confirmed &&
                !holding && !any_spool_now && !active_fight_btn_now &&
                pull_unheld_no_spool_streak >= fishing_core::kReelPostFightUnheldNoSpoolFrames &&
                unheld_no_spool_dur_s >= fishing_core::kReelPostFightUnheldNoSpoolMinS &&
                post_elapsed >= std::max(cfg.idle_confirm_min_s, 3.6);
            bool fast_ml_idle_exit = false;
            if (idle_streak == 1 && (ordinary_fast_eligible || coastal_pull_fast_eligible)) {
                const auto hud_snap = HudIconTinyClassifier::probe_fishing_hud(fv, *ctx.mapper);
                fast_ml_idle_exit = ordinary_fast_eligible
                    ? hud_snap.is_idle_rod_equipped(0.88f)
                    : hud_snap.cast.is(HudIconClass::RodCastNormal, 0.88f);
            }
            if (idle_streak == 1 && !fast_ml_idle_exit) {
                first_idle_snap_crop = make_snap_crop(cap.value);
            } else if (idle_streak >= 2 || fast_ml_idle_exit) {
                ensure_release();
                finalize_toasts();
                res.outcome = ReelOutcome::Caught;
                res.red_events = active_red_events();
                res.ended_near_red_tension =
                    (last_red_tension_t > -1e8) && ((post_cap_s - last_red_tension_t) <= 1.2);
                res.snap_check_crops.clear();
                res.snap_check_crops.reserve(3);
                if (!first_idle_snap_crop.empty()) res.snap_check_crops.push_back(std::move(first_idle_snap_crop));
                if (Image end_snap = make_snap_crop(cap.value); !end_snap.empty()) {
                    res.snap_check_crops.push_back(std::move(end_snap));
                }
                if (!last_pre_idle_snap_crop.empty()) {
                    res.snap_check_crops.push_back(std::move(last_pre_idle_snap_crop));
                }
                res.end_frame = std::move(cap.value);
                return res;
            }
        } else {
            idle_streak = 0;
            first_idle_snap_crop = Image{};
            if (post_elapsed >= std::max(0.35, cfg.idle_confirm_min_s - 0.35)) {
                last_pre_idle_snap_crop = make_snap_crop(cap.value);
            }
        }

        // 优先级 2.1（#1854）：首帧已见空闲 HUD 时先松手复核退环，严禁进入弹窗检测分支执行重按而误开新一竿。
        if (idle_streak > 0) {
            ensure_release();
            last_ordinary_tap_up_s = -1.0;
            ctx.clock->sleep_s(fishing_core::kReelIdlePopSleepS);
            continue;
        }

        // 优先级 2.2：收线期间零 OCR 节流检测「好友互动总结」、「学会了/知道了」教学及月卡/季卡暗幕奖励弹窗。
        // 核验/关窗期间动画可能已结束，严禁在弹窗分支内直接 ensure_hold()，统一 continue 交由下一新鲜帧先复核停止/网络/空闲 HUD。
        if (post_elapsed >= 0.60 && (post_cap_s - last_popup_check_t) >= 1.0) {
            last_popup_check_t = post_cap_s;
            if (detect_friend_summary_popup(fv, *ctx.mapper).has_value() ||
                detail::has_center_guide_modal_cue(fv, *ctx.mapper) ||
                services::detect_dimmed_reward_overlay_cue_fast(fv, *ctx.mapper)) {
                ensure_release();
                if (detail::dismiss_blocking_overlay_if_safe(ctx, fv)) {
                    idle_streak = 0;
                    pull_no_spool_streak = 0;
                    pull_unheld_no_spool_streak = 0;
                    pull_unheld_no_spool_since_s = -1.0;
                    pull_held_silent_since_s = -1.0;
                    pull_unheld_silent_since_s = -1.0;
                    pull_dead_hold_probe_until_s = -1e9;
                    toast_pause_state = {};
                    early_pull_recovery = {};
                    ordinary_watchdog = {};
                    reset_tension_trackers();
                    continue;
                }
                last_popup_check_t = post_cap_s + 4.0;
                continue;
            }
        }

        // 优先级 2.5：区分普通鱼黄色波动连点 vs 拉线鱼渔轮常按+红线放拉（含首击防 9ms 护栏、2 帧确认窗与普通鱼单向锁）。
        const bool in_first_hold_guard = fishing_core::is_in_reel_first_hold_guard(
            cast_prof.reel_immediate_hold_on_bite, first_hold_down_s, post_cap_s);
        const fishing_core::EffectiveReelHotParams hot_reel =
            fishing_core::resolve_effective_reel_hot_params(*fishing_prof);
        const bool require_two_frame_ordinary = (hot_reel.confirm_min_s >= 0.18);
        const auto mode_ev = fishing_core::step_reel_mode_state(
            mode_state, btn_vis, post_elapsed,
            hot_reel.confirm_min_s, hot_reel.confirm_fallback_s,
            require_two_frame_ordinary);
        if (mode_ev == fishing_core::ReelModeLogEvent::SwitchedToPull) {
            if (mode_switch_ms < 0) mode_switch_ms = static_cast<int>(std::lround(post_elapsed * 1000.0));
            detail::emit_info(ctx, "识别到拉线鱼状态（渔轮无黄色波动），启用持续拉线 + 红线频率松断控线");
        } else if (mode_ev == fishing_core::ReelModeLogEvent::SwitchedToOrdinary) {
            if (mode_switch_ms < 0) mode_switch_ms = static_cast<int>(std::lround(post_elapsed * 1000.0));
            ordinary_entered_s = post_cap_s;
            detail::emit_info(ctx, "识别到普通鱼按钮黄色波动，切换高频连续点击收竿");
        }
        if (any_spool_now) {
            pull_no_spool_streak = 0;
            pull_unheld_no_spool_streak = 0;
            pull_unheld_no_spool_since_s = -1.0;
        } else if (mode_state.line_pull_confirmed) {
            ++pull_no_spool_streak;
            if (!holding) {
                ++pull_unheld_no_spool_streak;
                if (pull_unheld_no_spool_since_s < 0.0) {
                    pull_unheld_no_spool_since_s = post_cap_s;
                }
            } else {
                pull_unheld_no_spool_streak = 0;
                pull_unheld_no_spool_since_s = -1.0;
            }
        }

        // 仅允许空闲确认过渡帧（idle_streak > 0）或经多帧确认且可逆的普通鱼吐司暂止松手；
        // 拉线鱼严禁受左栏 catch_toast 弱视觉信号阻断，避免海浪/好友吐司/背景白字触发永久松手脱钩。
        const auto pause_ev = fishing_core::step_reel_toast_pause_state(
            toast_pause_state, btn_vis, mode_state.ordinary_ripple_mode,
            mode_state.line_pull_confirmed, toast_pop_this_frame,
            post_elapsed, post_cap_s, cfg.idle_confirm_min_s);
        if (pause_ev == fishing_core::ReelToastPauseEvent::EnteredPause) {
            PETIT_DBG_LOG(ctx, "[REEL] 普通鱼战斗按钮消失且左栏吐司连续确认，暂止连点等待结算");
        } else if (pause_ev == fishing_core::ReelToastPauseEvent::ResumedByFightButton) {
            detail::emit_info(ctx, "检测到渔轮/黄波战斗按钮活跃，已取消吐司暂止并恢复收线");
        } else if (pause_ev == fishing_core::ReelToastPauseEvent::ResumedByTimeout) {
            detail::emit_info(ctx, "吐司暂止超限仍未返回空闲界面，已自动解除暂止恢复收线");
        }

        // 普通鱼连点早期反证自愈：进入连点 >=0.75s 且连续 >=3 帧无黄环（含模型黄环概率 <0.35）时轻量探测张力线，
        // 连续 2 帧检出拉线特征即在 <1s 内切回持续拉线，避免长线误入普通鱼模式后空点 9.5 秒。
        if (cfg.gentle_redline &&
            fishing_core::should_probe_early_pull_recovery(
                early_pull_recovery, btn_vis, mode_state.ordinary_ripple_mode,
                mode_state.line_pull_confirmed, toast_pause_state.paused,
                post_cap_s, (ordinary_entered_s > -1e8) ? ordinary_entered_s : start_s)) {
            const auto& early_illum = illum_cache.get(fv, post_cap_s);
            const TensionLineHit early_hit = RedLineDetector::detect_tension(
                fv, *ctx.mapper, early_illum, nullptr, &bg_model, LineTensionLevel::None);
            // R2 实机证实普通鱼全程 w_max=1..3%、red_ev=0，仅海面暖反光可误报弱 YellowCaution；
            // 因此早期自愈仅采信真红线（RedDanger）或伴随轮盘迹象（ml_wheel_prob >= 0.22）的黄/白张力线。
            const bool pull_ev =
                early_hit.is_red_danger() ||
                ((early_hit.level == LineTensionLevel::YellowCaution ||
                  early_hit.level == LineTensionLevel::WhiteSafe) &&
                 btn_vis.ml_wheel_prob >= 0.22f);
            if (fishing_core::observe_early_pull_recovery_tension(early_pull_recovery, pull_ev)) {
                mode_state.line_pull_confirmed = true;
                mode_state.ordinary_ripple_mode = false;
                mode_state.ordinary_ripple_streak = 0;
                mode_state.logged_pull_mode = true;
                early_pull_recovery = {};
                reset_tension_trackers();
                detail::emit_info(ctx, "普通鱼连点期早期检出拉线张力特征，立即切回持续拉线控线");
            }
        }

        // 普通鱼超时静默探针看门狗：仅在已进入探针的 1.6s 内按需探测黄/红张力线，平时零开销。
        bool probe_active_tension = false;
        if (ordinary_watchdog.probing && !toast_pause_state.paused && cfg.gentle_redline &&
            !btn_vis.has_reel_spool && !btn_vis.has_yellow_ripple) {
            const auto& probe_illum = illum_cache.get(fv, post_cap_s);
            const TensionLineHit probe_hit = RedLineDetector::detect_tension(
                fv, *ctx.mapper, probe_illum, nullptr, &bg_model, LineTensionLevel::None);
            probe_active_tension =
                (probe_hit.level == LineTensionLevel::YellowCaution || probe_hit.is_red_danger());
        }
        const auto watchdog_ev = fishing_core::step_reel_ordinary_watchdog(
            ordinary_watchdog, btn_vis, mode_state.ordinary_ripple_mode,
            mode_state.line_pull_confirmed, toast_pause_state.paused,
            probe_active_tension, post_elapsed, post_cap_s,
            (ordinary_entered_s > -1e8) ? ordinary_entered_s : start_s);
        if (watchdog_ev == fishing_core::ReelOrdinaryWatchdogEvent::EnteredProbe) {
            detail::emit_info(ctx, "普通鱼连点持续无黄波超时，暂止点击 1.6s 探查空闲结算/拉线切换……");
        } else if (watchdog_ev == fishing_core::ReelOrdinaryWatchdogEvent::ResumedByYellow) {
            detail::emit_info(ctx, "静默探针复现普通鱼黄波，抬高按压时长恢复连点收竿");
        } else if (watchdog_ev == fishing_core::ReelOrdinaryWatchdogEvent::SwitchedToPullByTension) {
            mode_state.line_pull_confirmed = true;
            mode_state.ordinary_ripple_mode = false;
            mode_state.ordinary_ripple_streak = 0;
            mode_state.logged_pull_mode = true;
            reset_tension_trackers();
            detail::emit_info(ctx, "静默探针检出活跃张力鱼线，自动由普通鱼连点切入持续拉线控线");
        } else if (watchdog_ev == fishing_core::ReelOrdinaryWatchdogEvent::AbortedDeadLoop) {
            ensure_release();
            res.end_frame = std::move(cap.value);
            res.outcome = ReelOutcome::Timeout;
            res.red_events = active_red_events();
            detail::emit_warn(ctx, "普通鱼连点长时间无黄波且静默探查无战斗/空闲信号，提前结束收线避免 60s 空转死锁");
            return res;
        }

        if (idle_streak > 0 || toast_pause_state.paused || ordinary_watchdog.probing) {
            ensure_release();
            last_ordinary_tap_up_s = -1.0;
            ctx.clock->sleep_s(fishing_core::kReelIdlePopSleepS);
            continue;
        }

        if (mode_state.ordinary_ripple_mode && !in_first_hold_guard) {
            reset_tension_trackers();
            ensure_release();
            // Shift Left：将上一轮抬指后的抓帧/视觉判定耗时计入指离间隔，避免串行叠加导致 30 FPS 下 93ms/次慢拍；
            // 仅补齐距 pulse_gap_s 的剩余差值，保证真实抬指窗 >=pulse_gap_s 且贴近 2 帧物理极速。
            if (last_ordinary_tap_up_s >= 0.0) {
                const double since_up_s = ctx.clock->now_s() - last_ordinary_tap_up_s;
                if (since_up_s < hot_reel.pulse_gap_s) {
                    ctx.clock->sleep_s(hot_reel.pulse_gap_s - since_up_s);
                    if (ctx.should_stop()) {
                        res.outcome = ReelOutcome::Stopped;
                        res.red_events = active_red_events();
                        return res;
                    }
                }
            }
            const double eff_pulse_hold_s =
                fishing_core::resolve_ordinary_tap_hold_s(hot_reel.pulse_hold_s, post_elapsed, raw_cap_ms);
            if (ctx.touch->down(0, cast_pt.x, cast_pt.y)) holding = true;
            ctx.clock->sleep_s(eff_pulse_hold_s);
            ensure_release();
            ++res.pulse_taps;
            last_ordinary_tap_up_s = ctx.clock->now_s();
            continue;
        }

        // 优先级 3：起竿保护期与红线控线。
        if (cfg.gentle_redline && post_elapsed < eff_initial_lift_hold_s) {
            if (post_elapsed >= 0.50) {
                (void)bg_model.observe_safe(post_cap_s, fv);
            }
            if (post_elapsed >= rp.bg_red_sample_min_s && post_elapsed <= std::min(0.95, eff_initial_lift_hold_s - 0.10) &&
                bg_ignore_segments.size() < 6 && (post_cap_s - last_bg_red_sample_t) >= rp.bg_red_sample_gap_s) {
                last_bg_red_sample_t = post_cap_s;
                const auto& illum = illum_cache.get(fv, post_cap_s);
                if (auto bg_hit = RedLineDetector::detect(fv, *ctx.mapper, illum, nullptr, nullptr); bg_hit.has_value()) {
                    bool already_ignored = false;
                    for (const auto& old_seg : bg_ignore_segments) {
                        if (red_lines_compatible(bg_hit->segment, old_seg, 18.0, 28.0)) {
                            already_ignored = true;
                            break;
                        }
                    }
                    if (!already_ignored) {
                        bool confirmed_pending = false;
                        for (const auto& pend : bg_pending_segments) {
                            if (red_lines_compatible(bg_hit->segment, pend, 18.0, 28.0)) {
                                confirmed_pending = true;
                                break;
                            }
                        }
                        if (confirmed_pending) {
                            bg_ignore_segments.push_back(bg_hit->segment);
                        } else if (bg_pending_segments.size() < 6) {
                            bg_pending_segments.push_back(bg_hit->segment);
                        }
                    }
                }
            }
            ensure_hold();
        } else if (cfg.gentle_redline && post_elapsed >= eff_initial_lift_hold_s) {
            if (pull_phase_start_s < 0.0) {
                pull_phase_start_s = post_cap_s;
                if (holding && pull_hold_started_s < 0.0) {
                    pull_hold_started_s = post_cap_s;
                    maapetit_ctrl.note_hold_started(post_cap_s);
                }
            }
            const auto& illum = illum_cache.get(fv, post_cap_s);
            const auto pre_lock = line_lock.region();
            const double det_t0 = ctx.clock->now_s();
            // MaaPetit 瞬时泄压模式下禁用跨帧暖反光滞回黏连（保留全 Tier-1 红线 + Tier-2 严格红线 100% 召回），
            // 防止海面夕阳/橙反光将已转黄/转白的鱼线继续黏连为 RedDanger。
            const LineTensionLevel det_prev_level =
                rp.maapetit_red_flush ? LineTensionLevel::None : prev_tension_level;
            TensionLineHit tension_hit = RedLineDetector::detect_tension(
                fv, *ctx.mapper, illum, &line_lock, &bg_model, det_prev_level);
            const double det_t1 = ctx.clock->now_s();
            reel_det_ms_sum += std::max(0.0, (det_t1 - det_t0) * 1000.0);
            const double cur_proc_s = std::clamp(det_t1 - post_cap_s, 0.0, 0.08);
            reel_proc_ema_s = (reel_proc_ema_s <= 0.0) ? cur_proc_s : (0.65 * reel_proc_ema_s + 0.35 * cur_proc_s);
            const double frame_overhead_s = cap_cost_s + reel_proc_ema_s;
            bool bg_red_suppressed = false;
            if (tension_hit.is_red_danger() && !bg_ignore_segments.empty()) {
                for (const auto& bg_seg : bg_ignore_segments) {
                    if (red_lines_compatible(tension_hit.segment, bg_seg, 18.0, 28.0)) {
                        tension_hit = TensionLineHit{};
                        line_lock.reset();
                        bg_red_suppressed = true;
                        break;
                    }
                }
            }
            if (!tension_hit.has_line_evidence() && !bg_red_suppressed) {
                ++reel_none_frames;
            }
            prev_tension_level = tension_hit.level;
            const bool is_fish_stalled = progress_tracker.observe(det_t1, tension_hit, ctx.mapper->scale());
            const bool has_red_danger = tension_hit.is_red_danger();
            const bool was_in_red_mode = rp.maapetit_red_flush ? maapetit_ctrl.red_active() : pulser.in_red_mode();
            PulseAction act = PulseAction::HoldContinuous;
            MaaPetitFlushAction mp_act = MaaPetitFlushAction::HoldContinuous;
            if (rp.maapetit_red_flush) {
                if (holding && maapetit_ctrl.current_held_s(det_t1) <= 0.0) {
                    maapetit_ctrl.note_hold_started(start_s);
                }
                mp_act = (bg_red_suppressed && !maapetit_ctrl.red_active())
                             ? MaaPetitFlushAction::HoldContinuous
                             : maapetit_ctrl.step(tension_hit, det_t1, frame_overhead_s);
            } else {
                // 静态背景红线被白名单抑制时，不可作为「真鱼线失踪」喂入 lost_after_evidence 触发松手；
                // 若当前本不在红线恢复/早红锁中，直接维持满拉。
                // 传入 detect_tension 后的真实时刻 det_t1（FakeClock 下与 post_cap_s 完全等价），
                // 与 PulseTapNow 扣减 frame_overhead_s 精准对齐，消除松手后首帧因时刻偏早 18ms 额外插入 ReleaseAndWait。
                act = (bg_red_suppressed && !pulser.in_red_mode() && !pulser.red_latched())
                          ? PulseAction::HoldContinuous
                          : pulser.update_tension(TensionStepInput{
                                tension_hit.level,
                                det_t1,
                                is_fish_stalled,
                                tension_hit.has_line_evidence(),
                            });
            }
            if (active_fishing_algo() == "coastal" && mode_state.line_pull_confirmed &&
                ((post_elapsed >= 25.0 && !logged_long_pull_25s) ||
                 (post_elapsed >= 45.0 && !logged_long_pull_45s))) {
                if (post_elapsed >= 45.0) {
                    logged_long_pull_45s = true;
                } else {
                    logged_long_pull_25s = true;
                }
                detail::emit_info(
                    ctx,
                    "[REEL_LONG] t=" + std::to_string(static_cast<int>(std::lround(post_elapsed))) +
                        "s lvl=" + std::to_string(static_cast<int>(tension_hit.level)) +
                        " len=" + std::to_string(static_cast<int>(std::lround(tension_hit.length))) +
                        " vel=" + std::to_string(static_cast<int>(std::lround(progress_tracker.approach_vel_720()))) +
                        " stall=" + std::to_string(is_fish_stalled ? 1 : 0) +
                        " spool=" + std::to_string(any_spool_now ? 1 : 0) +
                        " w=" + std::to_string(static_cast<int>(std::lround(btn_vis.ml_wheel_prob * 100.0f))) +
                        " red_ev=" + std::to_string(active_red_events()) +
                        " taps=" + std::to_string(res.pulse_taps) +
                        " red_rel=" + std::to_string(reel_red_release_frames));
            }
            const bool in_true_red_tension =
                rp.maapetit_red_flush
                    ? (has_red_danger || maapetit_ctrl.red_active())
                    : (has_red_danger || pulser.red_latched() ||
                       (pulser.in_red_mode() && !pulser.yellow_preempt_active()));
            if (in_true_red_tension &&
                !(mode_state.line_pull_confirmed && pull_no_spool_streak >= 2)) {
                last_red_tension_t = post_cap_s;
            }
            const bool safe_for_bg_obs =
                rp.maapetit_red_flush
                    ? (!has_red_danger && !was_in_red_mode && !maapetit_ctrl.red_active())
                    : (!has_red_danger && !was_in_red_mode && !pulser.in_red_mode() && !pulser.red_latched());
            if (safe_for_bg_obs) {
                (void)bg_model.observe_safe(post_cap_s, fv);
            }
            const bool emit_event =
                (rp.maapetit_red_flush ? (mp_act == MaaPetitFlushAction::FlushAndRehold)
                                       : (act == PulseAction::PulseTapNow)) ||
                (has_red_danger && !pre_lock.has_value() && line_lock.region().has_value());
            if (emit_event || (post_cap_s - last_reel_metric_t) >= 2.0) {
                last_reel_metric_t = post_cap_s;
                const double fps = base_fps(ActivityPhase::Reel);
                const int active_px = pre_lock.has_value() ? pre_lock->area() : full_red_roi_px;
                fishing_core::emit_reel_metric(ctx, line_lock.region().has_value(), active_px, has_red_danger, fps);
            }
            if (!mode_state.line_pull_confirmed || btn_vis.has_reel_spool || tension_hit.has_line_evidence()) {
                pull_held_silent_since_s = -1.0;
                pull_unheld_silent_since_s = -1.0;
                pull_dead_hold_probe_until_s = -1e9;
            } else if (holding) {
                pull_unheld_silent_since_s = -1.0;
                if (pull_held_silent_since_s < 0.0) {
                    pull_held_silent_since_s = post_cap_s;
                }
            } else {
                pull_held_silent_since_s = -1.0;
                if (pull_unheld_silent_since_s < 0.0) {
                    pull_unheld_silent_since_s = post_cap_s;
                }
            }
            const double held_silent_dur_s =
                (pull_held_silent_since_s >= 0.0) ? std::max(0.0, post_cap_s - pull_held_silent_since_s) : 0.0;
            if (fishing_core::should_probe_release_pull_dead_hold(
                    mode_state.line_pull_confirmed, holding, held_silent_dur_s,
                    post_cap_s, pull_dead_hold_probe_cooldown_until_s)) {
                ++reel_release_frames;
                ensure_release();
                pull_held_silent_since_s = -1.0;
                pull_dead_hold_probe_until_s = post_cap_s + 0.30;
                pull_dead_hold_probe_cooldown_until_s =
                    post_cap_s + fishing_core::kReelPullDeadHoldProbeCooldownS;
                detail::emit_info(ctx, "拉线持续按压 3.5s 无渔轮且无鱼线证据，短暂松指自检（防误按抛竿瞄准态死锁 60s）……");
                ctx.clock->sleep_s(0.06);
                continue;
            }
            const double unheld_silent_dur_s =
                (pull_unheld_silent_since_s >= 0.0) ? std::max(0.0, post_cap_s - pull_unheld_silent_since_s) : 0.0;
            if (fishing_core::should_abort_pull_unheld_dead_loop(
                    mode_state.line_pull_confirmed, holding, unheld_silent_dur_s, post_elapsed)) {
                ensure_release();
                res.end_frame = std::move(cap.value);
                res.outcome = ReelOutcome::Timeout;
                res.red_events = active_red_events();
                detail::emit_warn(ctx, "拉线抬指后连续 4.2s 无渔轮、无张力鱼线且未回空闲 HUD，提前退环收线避免 60s 死锁");
                return res;
            }
            const double unheld_no_spool_dur_s =
                (pull_unheld_no_spool_since_s >= 0.0) ? std::max(0.0, post_cap_s - pull_unheld_no_spool_since_s) : 0.0;
            const bool suppress_post_fight_rehold =
                (post_cap_s < pull_dead_hold_probe_until_s) ||
                fishing_core::should_suppress_post_fight_rehold(
                    mode_state.line_pull_confirmed, holding,
                    unheld_no_spool_dur_s, pull_unheld_no_spool_streak,
                    tension_hit.has_line_evidence());
            if (rp.maapetit_red_flush) {
                if (mp_act == MaaPetitFlushAction::FlushAndRehold) {
                    ++reel_release_frames;
                    ++reel_red_release_frames;
                    ensure_release();
                    ctx.clock->sleep_s(maapetit_ctrl.red_release_s());
                    if (ctx.should_stop()) {
                        res.outcome = ReelOutcome::Stopped;
                        res.red_events = active_red_events();
                        return res;
                    }
                    if (!suppress_post_fight_rehold) {
                        ensure_hold();
                        ++res.pulse_taps;
                    }
                    continue;
                }
                if (suppress_post_fight_rehold) {
                    ++reel_release_frames;
                    ensure_release();
                } else {
                    ++reel_hold_frames;
                    ensure_hold();
                }
            } else if (act == PulseAction::HoldContinuous) {
                if (suppress_post_fight_rehold) {
                    ++reel_release_frames;
                    ensure_release();
                } else {
                    ++reel_hold_frames;
                    ensure_hold();
                }
            } else if (act == PulseAction::RedGraceHold) {
                ++reel_release_frames;
                ++reel_red_release_frames;
                // 保持红线抓帧期零按压不变量：仅在当前已按住时于单帧内走完当轮剩余宽限前冲，
                // 随后立刻抬指并切入红线冷却，杜绝带按压进入下一次抓帧。
                if (holding) {
                    const double grace_s = pulser.remaining_red_grace_s(det_t1, is_fish_stalled);
                    if (grace_s > 0.0) {
                        ctx.clock->sleep_s(grace_s);
                    }
                }
                ensure_release();
                const double grace_end_s = ctx.clock->now_s();
                pulser.finish_red_grace(grace_end_s);
                const double remain_s = pulser.next_tap_at() - grace_end_s;
                if (remain_s > frame_overhead_s + 0.002) {
                    const double wait_s = std::clamp(
                        remain_s - frame_overhead_s, 0.002, base_frame_interval_s(ActivityPhase::Reel));
                    ctx.clock->sleep_s(wait_s);
                    continue;
                }
                if (remain_s > 0.0) {
                    continue;
                }
            } else if (act == PulseAction::ReleaseAndWait) {
                ++reel_release_frames;
                if (pulser.in_red_mode() || pulser.red_latched() || has_red_danger) {
                    ++reel_red_release_frames;
                } else {
                    ++reel_non_red_release_frames;
                }
                ensure_release();
                if (pulser.in_red_mode() && pulser.safe_streak() == 0) {
                    const double remain_s = pulser.next_tap_at() - ctx.clock->now_s();
                    if (remain_s > frame_overhead_s + 0.002) {
                        const double wait_s = std::clamp(
                            remain_s - frame_overhead_s, 0.002, base_frame_interval_s(ActivityPhase::Reel));
                        ctx.clock->sleep_s(wait_s);
                        continue;
                    }
                    if (remain_s > 0.0) {
                        continue;
                    }
                }
            } else if (act == PulseAction::PulseTapNow) {
                if (suppress_post_fight_rehold) {
                    ++reel_release_frames;
                    ensure_release();
                } else {
                    ++reel_hold_frames;
                    const double steady_pull_s = pulser.pulse_duration_s();
                    ensure_hold();
                    ctx.clock->sleep_s(steady_pull_s);
                    ensure_release();
                    const double finish_t = ctx.clock->now_s();
                    pulser.mark_pulse_finished(finish_t);
                    ++res.pulse_taps;
                    const double pre_release_wait_s = std::max(0.0, pulser.release_duration_s() - frame_overhead_s);
                    if (pre_release_wait_s > 0.002) ctx.clock->sleep_s(pre_release_wait_s);
                    continue;
                }
            }
        } else {
            ensure_hold();
        }

        // 从本帧截屏落盘时刻 post_cap_s 起按 1/26s 定周期稳控，自动扣减帧后视觉/红线处理耗时，
        // 既避免处理加速时反增抓帧率，也防止把 15-25ms 截屏耗时吞掉而反手将抓帧率推高至 26Hz 击穿 2 帧防抖窗。
        const double interval = base_frame_interval_s(ActivityPhase::Reel);
        if (interval > 0.0) {
            detail::sleep_until_deadline(ctx.clock, post_cap_s + interval);
        }
    }
}

} // namespace petit
