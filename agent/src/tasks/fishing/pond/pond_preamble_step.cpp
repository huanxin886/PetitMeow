#include "pond_session.hpp"

#include <algorithm>
#include <cmath>
#include <numbers>
#include <string>

#include "petit/bite_detector.hpp"
#include "petit/common/vision/motion_observability.hpp"
#include "petit/dialogue_detector.hpp"
#include "petit/hud_icon_tiny_classifier.hpp"
#include "petit/task_recovery.hpp"

namespace petit::pond_internal {

namespace {

// 仅在即将触发 pond_frame_unverified 熔断时做一次轻量 16x9 网格采样帧差，辅助区分截屏冻结与微弱画面变化。
double compute_frame_grid_sample_mad(const ImageView& a, const ImageView& b) noexcept {
    if (a.empty() || b.empty() || a.width() != b.width() || a.height() != b.height() ||
        a.channels() <= 0 || a.channels() != b.channels()) {
        return -1.0;
    }
    constexpr int kCols = 16;
    constexpr int kRows = 9;
    const int ch = std::min(3, a.channels());
    double diff_sum = 0.0;
    int samples = 0;
    for (int ry = 0; ry < kRows; ++ry) {
        const int y = (ry * 2 + 1) * a.height() / (kRows * 2);
        const std::uint8_t* ra = a.row(y);
        const std::uint8_t* rb = b.row(y);
        for (int rx = 0; rx < kCols; ++rx) {
            const int x = (rx * 2 + 1) * a.width() / (kCols * 2);
            const int base = x * a.channels();
            for (int c = 0; c < ch; ++c) {
                diff_sum += std::abs(static_cast<int>(ra[base + c]) - static_cast<int>(rb[base + c]));
                ++samples;
            }
        }
    }
    return samples > 0 ? (diff_sum / static_cast<double>(samples)) : -1.0;
}

} // namespace

bool PondPatrolSession::is_non_popup_frame_for_line_retract(const ImageView& frame) const {
    if (frame.empty() || ctx.mapper == nullptr) {
        return false;
    }
    if (is_map_overlay_frame(frame) || is_photo_mode_open(frame, *ctx.mapper)) {
        return false;
    }
    if (cfg.auto_accept_visit && visit_whitelist_enabled &&
        detect_visit_request(frame).has_value()) {
        return false;
    }
    if (detect_incoming_call_popup(frame, *ctx.mapper).has_value()) {
        return false;
    }
    if (detect_friend_summary_popup(frame, *ctx.mapper).has_value()) {
        return false;
    }
    if ((ctx.dialogue != nullptr && ctx.dialogue->detect(frame, *ctx.mapper).has_value()) ||
        DialogueDetector::has_cream_bubble_body(frame, *ctx.mapper)) {
        return false;
    }
    if (detail::has_center_guide_modal_cue(frame, *ctx.mapper) ||
        services::detect_dimmed_reward_overlay_cue_fast(frame, *ctx.mapper)) {
        return false;
    }
    if (frame.width() >= 320 && frame.height() >= 240) {
        const auto bag_pred =
            HudIconTinyClassifier::classify_slot(frame, *ctx.mapper, HudIconSlot::TopBackpack);
        if (bag_pred.has_value() && bag_pred->is(HudIconClass::UiCloseBtn, 0.78f)) {
            return false;
        }
    }
    return true;
}

bool PondPatrolSession::has_confirmed_active_fishing_line(const ImageView& frame,
                                                          bool* out_has_bite) const {
    if (out_has_bite != nullptr) {
        *out_has_bite = false;
    }
    if (frame.empty() || ctx.mapper == nullptr || ctx.hud_probe == nullptr) {
        return false;
    }
    if (ctx.hud_probe->is_idle_hud(frame, *ctx.mapper)) {
        return false;
    }
    const bool has_bite =
        ctx.bite != nullptr && ctx.bite->ready() &&
        ctx.bite->detect(frame, *ctx.mapper).has_value();
    if (out_has_bite != nullptr) {
        *out_has_bite = has_bite;
    }
    // 严格仅采信强正向活跃垂钓特征（咬钩图标 / 咬钩黄环 / 收线轮盘 / 确认抛竿待咬），
    // 绝不凭无钓竿的弱顶角暖色兜底抢跑遮挡守卫或触发误收竿。
    return has_bite || TemplateHudProbe::is_positive_active_fishing_hud(frame, *ctx.mapper);
}

bool PondPatrolSession::try_retract_stall_active_line(const ImageView& frame,
                                                      double now_s,
                                                      std::string_view stage_cn) {
    if (patrol_jump.in_hud_grace_window(now_s) || ctx.hud_probe == nullptr ||
        ctx.mapper == nullptr || frame.empty() || ctx.should_stop()) {
        return false;
    }
    if (stall_retract_attempts_in_episode >= 1) {
        return false;
    }
    if ((now_s - last_stall_retract_s) < 2.0 || (now_s - last_active_retract_fail_s) < 8.0) {
        return false;
    }
    if (!is_non_popup_frame_for_line_retract(frame)) {
        return false;
    }
    bool has_bite = false;
    if (!has_confirmed_active_fishing_line(frame, &has_bite)) {
        return false;
    }
    release_sprint_hold(TouchReleaseReason::Interact);
    ++stall_retract_attempts_in_episode;
    detail::emit_warn(
        ctx, "鱼塘" + std::string(stage_cn) +
                 "前检测到强正向活跃垂钓态（" + std::string(has_bite ? "咬钩信号" : "已抛竿待咬") +
                 "，疑似滞留水中导致无法移动），优先执行自动收竿恢复");
    Image live_after;
    const RetractLineOutcome rc = retract_line_if_active_detailed(ctx, frame, 0.12, &live_after);
    const double done_s = ctx.clock->now_s();
    last_stall_retract_s = done_s;
    if (rc == RetractLineOutcome::RetractedToIdle) {
        const bool still_active_after =
            !live_after.empty() &&
            TemplateHudProbe::is_positive_active_fishing_hud(live_after.view(), *ctx.mapper);
        if (!still_active_after) {
            reset_stall_heal();
            clear_motion_anchor();
            reliable_still = 0;
            non_idle_hud_ticks = 0;
            active_line_patrol_ticks = 0;
            active_line_since_s = -1.0;
            active_line_retract_fail_streak = 0;
            popup_state.hidden_hud_miss_streak = 0;
            detail::emit_info(ctx, "鱼塘停滞前置自动收竿已恢复空闲HUD，重置停滞状态继续沿线巡逻");
            return true;
        }
        last_active_retract_fail_s = done_s;
        detail::emit_warn(ctx, "鱼塘停滞前置自动收竿后末帧仍呈活跃垂钓态，拒绝重置停滞状态");
        return false;
    }
    if (rc == RetractLineOutcome::AlreadyIdle) {
        // 复核帧已空闲说明本轮停滞并非残留鱼线收杆解除，绝不清零停滞计数或跳过 Exhausted。
        detail::emit_info(ctx, "鱼塘停滞前置复核已为空闲HUD（未执行收竿），保留原有停滞自愈进度");
        return false;
    }
    if (rc == RetractLineOutcome::RetractFailed) {
        last_active_retract_fail_s = done_s;
        detail::emit_warn(ctx, "鱼塘停滞前置自动收竿未能在上限内恢复空闲HUD");
    }
    return false;
}

ResidualLineCheckOutcome PondPatrolSession::retract_residual_active_line_before_patrol(
    std::string_view scene_cn) {
    if (ctx.should_stop() || elapsed(ctx, deadline) ||
        ctx.frames == nullptr || ctx.hud_probe == nullptr || ctx.mapper == nullptr) {
        return ResidualLineCheckOutcome::Skipped;
    }
    if ((ctx.clock->now_s() - last_active_retract_fail_s) < 8.0) {
        return ResidualLineCheckOutcome::Skipped;
    }
    auto cap = ctx.frames->capture();
    if (!cap.ok() || cap.value.empty() || !frame_geometry_ok(ctx, cap.value.view(), geometry, safe)) {
        return ResidualLineCheckOutcome::Skipped;
    }
    const ImageView fv = cap.value.view();
    if (!is_non_popup_frame_for_line_retract(fv)) {
        return ResidualLineCheckOutcome::Skipped;
    }
    bool has_bite = false;
    if (!has_confirmed_active_fishing_line(fv, &has_bite)) {
        return ResidualLineCheckOutcome::CleanIdle;
    }
    release_sprint_hold(TouchReleaseReason::Interact);
    detail::emit_warn(
        ctx, "鱼塘" + std::string(scene_cn) + "前检测到残留活跃鱼线（" +
                 std::string(has_bite ? "咬钩信号" : "已抛竿待咬") + "），先执行自动收竿再恢复巡逻");
    const RetractLineOutcome rc = retract_line_if_active_detailed(ctx, fv, 0.12);
    if (rc == RetractLineOutcome::RetractedToIdle) {
        reset_stall_heal();
        clear_motion_anchor();
        reliable_still = 0;
        non_idle_hud_ticks = 0;
        active_line_patrol_ticks = 0;
        active_line_since_s = -1.0;
        active_line_retract_fail_streak = 0;
        popup_state.hidden_hud_miss_streak = 0;
        return ResidualLineCheckOutcome::RetractedToIdle;
    }
    if (rc == RetractLineOutcome::AlreadyIdle) {
        return ResidualLineCheckOutcome::CleanIdle;
    }
    if (rc == RetractLineOutcome::RetractFailed) {
        last_active_retract_fail_s = ctx.clock->now_s();
        detail::emit_warn(ctx, "鱼塘" + std::string(scene_cn) + "前置自动收竿失败，进入8s退避并交由主循环继续守护");
        return ResidualLineCheckOutcome::RetractFailed;
    }
    return ResidualLineCheckOutcome::Skipped;
}

PondFlow PondPatrolSession::run_preamble_and_watchdog(PondTickState& ts) {
    if (!tuning.running_mode && cfg.no_catch_notify) {
        pond_no_catch_alert.sync_paused_total(route_metrics.paused_s());
        pond_no_catch_alert.tick(ctx, ctx.clock->now_s());
    }
    if (tuning.running_mode && tuning.running_mode_target_laps > 0 &&
        running_mode_laps >= tuning.running_mode_target_laps) {
        out.message = "跑步模式已完成目标 " + std::to_string(running_mode_laps) + " 圈验证";
        detail::emit_info(
            ctx,
            "[跑步模式] 已跑满 " + std::to_string(running_mode_laps) +
                " 圈，安全停机（累计转角 " +
                std::to_string(static_cast<int>(std::lround(std::abs(running_mode_cum_yaw_deg)))) +
                "°，转镜 " + std::to_string(running_mode_slew_count) +
                " 次，拦截倒退 " + std::to_string(running_mode_backward_blocks) + " 次）");
        return PondFlow::BreakLoop;
    }
    if (catch_limit > 0 && out.total_catches >= catch_limit) {
        out.message = cfg.fishing.custom_stop ? "已达自定义钓获条数" : "达到鱼塘钓鱼数量上限";
        return PondFlow::BreakLoop;
    }
    const double cap_t0 = ctx.clock->now_s();
    auto cap_metric = route_metrics.measure(RoutePhase::Capture);
    auto cap = after.value.empty() ? ctx.frames->capture() : std::move(after);
    after = {};
    cap_metric.finish(cap.ok() ? RouteResult::Ok : RouteResult::Failed);
    if (ctx.should_stop()) return PondFlow::BreakLoop;
    funnel.record_stage_s(FunnelStage::Capture, std::max(0.0, ctx.clock->now_s() - cap_t0));
    if (!cap.ok() || !frame_geometry_ok(ctx, cap.value.view(), geometry, safe)) {
        fail("pond_capture", "鱼塘截屏失败或显示区域发生变化");
        return PondFlow::BreakLoop;
    }
    if (ctx.should_stop() || elapsed(ctx, deadline)) return PondFlow::BreakLoop;
    ts.frame_img = std::move(cap.value);
    ts.frame = ts.frame_img.view();
    // 主循环单帧挂载共享感知缓存，使同拍 inland_seg/fish_det/OCR 复用降采样与缓冲，拍末自动 detach。
    tick_fp.reset_for_frame(ts.frame, ++tick_fp_seq);
    ts.fp_scope.emplace(tick_fp, /*detach_on_exit=*/true);
    const auto frame = ts.frame;
    // 先将上一拍帧 O(1) 移入 ts.prev_frame_for_motion 供本拍鱼影运动初筛使用，再刷新会话 prev_main_frame。
    ts.prev_frame_for_motion = std::move(prev_main_frame);
    const bool had_prev_main_frame = !ts.prev_frame_for_motion.empty();
    ts.main_frame_fresh =
        had_prev_main_frame && route_frame_changed(ts.prev_frame_for_motion.view(), frame);
    prev_main_frame = ts.frame_img.clone();
    ts.thumb = FrameMotionGate::extract_thumb_64x36(frame);
    ts.jump_prompt_ready = false;
    const double net_now_s = ctx.clock->now_s();
    if (had_prev_main_frame && !ts.main_frame_fresh) {
        if (frozen_main_frame_since_s < 0.0) frozen_main_frame_since_s = net_now_s;
        ++frozen_main_frame_streak;
    } else {
        frozen_main_frame_streak = 0;
        frozen_main_frame_since_s = -1.0;
    }
    const bool frozen_net_trigger =
        (frozen_main_frame_streak >= 3) && (frozen_main_frame_since_s >= 0.0) &&
        ((net_now_s - frozen_main_frame_since_s) >= 2.5) &&
        ((net_now_s - last_frozen_net_ocr_s) >= 4.0);
    if (frozen_net_trigger) {
        last_frozen_net_ocr_s = net_now_s;
    }
    if (const int rc = handle_net_boundary(frame, /*require_visual_hint=*/!frozen_net_trigger); rc < 0) {
        return PondFlow::BreakLoop;
    } else if (rc > 0) {
        return PondFlow::ContinueTick;
    }

    ts.pending_low_texture_verify = false;
    ts.low_texture_dry_ground_mad = -1.0;
    bool& pending_low_texture_verify = ts.pending_low_texture_verify;
    double tick_motion_px = 0.0;
    if (before_step.empty()) {
        // 无运动锚帧时同步复位未变化帧计数与起始时钟，防止跨段残留计时污染下一次移动校验；
        // 同时清零旧步位移，防止看门狗复用上一拍位移导致 85s 卡死检测永不触发。
        unchanged_moves = 0;
        unchanged_moves_since_s = -1.0;
        last_motion_sample = {};
    } else {
        auto motion = route_motion_detail(before_step.view(), frame, before_step_water_mask.view());
        if (motion.frame_changed && motion.status == RouteMotionStatus::NoProgress) {
            // 三态运动可观测性复核：仅在 VO 报 NoProgress 时低频介入（<0.5ms），
            // 防止平坦地砖/雪地+1D直白线被 P85 拉普拉斯 VO 误判静止进而触发 reseat/绕障屏蔽找鱼。
            common::MotionObservabilityConfig pond_mcfg{};
            pond_mcfg.preset = common::MotionMaskPreset::ThirdPersonWorld;
            pond_mcfg.enable_far_band = true;
            pond_mcfg.stale_max_abs_diff = 0.0f;
            const common::MotionEvidence pond_me = common::evaluate_motion_evidence(
                before_step.view(), frame, before_step_water_mask.view(), pond_mcfg);
            const double diag_now_s = ctx.clock->now_s();
            if (pond_me.verdict == common::MotionVerdict::ConfirmedMoving) {
                ++kpi.vo_saved_moving;
                motion.status = RouteMotionStatus::Progress;
                const double s_eff = std::max(0.25, ctx.mapper->scale());
                const double zncc_norm = std::hypot(pond_me.zncc_dx_720, pond_me.zncc_dy_720) * s_eff;
                if (zncc_norm > std::hypot(motion.vo_dx_px, motion.vo_dy_px)) {
                    motion.vo_dx_px = pond_me.zncc_dx_720 * s_eff;
                    motion.vo_dy_px = pond_me.zncc_dy_720 * s_eff;
                } else if (std::hypot(motion.vo_dx_px, motion.vo_dy_px) < 4.0 * s_eff) {
                    motion.vo_dy_px = 4.0 * s_eff;
                }
                if ((diag_now_s - last_diag_motion_log_s) >= 1.5) {
                    last_diag_motion_log_s = diag_now_s;
                    PETIT_DBG_LOG(ctx, "[POND_DIAG][MOTION] vo_NoProgress->ConfirmedMoving r_edge=" +
                                           std::to_string(static_cast<int>(std::lround(pond_me.r_edge * 100.0))) +
                                           "% far=" + std::to_string(pond_me.used_far_band_veto ? 1 : 0));
                }
            } else if (pond_me.verdict == common::MotionVerdict::Unobservable ||
                       pond_me.verdict == common::MotionVerdict::CaptureStale) {
                ++kpi.vo_saved_unobs;
                motion.status = RouteMotionStatus::Unknown;
                motion.low_texture_vo = true;
                if ((diag_now_s - last_diag_motion_log_s) >= 1.5) {
                    last_diag_motion_log_s = diag_now_s;
                    PETIT_DBG_LOG(ctx, "[POND_DIAG][MOTION] vo_NoProgress->Unobservable supp=" +
                                           std::to_string(pond_me.support_pixels) +
                                           " lmin=" + std::to_string(static_cast<int>(std::lround(pond_me.lambda_min))) +
                                           " per=" + std::to_string(pond_me.periodic_ambiguous ? 1 : 0));
                }
            }
        }
        if (!motion.frame_changed) {
            last_motion_sample = {};
            release_sprint_hold(TouchReleaseReason::StaleFrame);
            reliable_still = 0;
            const double unverified_now_s = ctx.clock->now_s();
            if (unchanged_moves == 0 || unchanged_moves_since_s < 0.0 ||
                unverified_now_s < unchanged_moves_since_s) {
                unchanged_moves_since_s = unverified_now_s;
            }
            ++unchanged_moves;
            const double unchanged_elapsed_s = std::max(0.0, unverified_now_s - unchanged_moves_since_s);
            const int min_lost_frames = std::max(1, nav_profile.max_lost_frames);
            const int hard_lost_cap = std::max(min_lost_frames * 4, 12);
            // 双门限防瞬断：须同时满足连续未变化拍数与最小墙钟时长（1.5s），并设硬上限防静止测试时钟死循环。
            const bool reached_dual_gate =
                (unchanged_moves >= min_lost_frames) &&
                ((unchanged_elapsed_s + 1e-6) >= kPondFrameUnverifiedMinElapsedS);
            const bool reached_hard_cap = (unchanged_moves >= hard_lost_cap);
            if (reached_dual_gate || reached_hard_cap) {
                const int rc = handle_net_boundary(frame, /*require_visual_hint=*/false);
                if (rc < 0) return PondFlow::BreakLoop;
                if (rc > 0) return PondFlow::ContinueTick;
                const int unchanged_elapsed_ms =
                    static_cast<int>(std::lround(unchanged_elapsed_s * 1000.0));
                const int anchor_elapsed_ms =
                    (before_step_s > -1e8)
                        ? static_cast<int>(std::lround(std::max(0.0, unverified_now_s - before_step_s) * 1000.0))
                        : -1;
                const double sample_mad = compute_frame_grid_sample_mad(before_step.view(), frame);
                detail::emit_warn(
                    ctx,
                    "[pond_frame_unverified] 移动后画面未变化触发熔断：unchanged_moves=" +
                        std::to_string(unchanged_moves) + "/" + std::to_string(min_lost_frames) +
                        " (hard_cap=" + std::to_string(hard_lost_cap) + ")" +
                        ", unchanged_elapsed_ms=" + std::to_string(unchanged_elapsed_ms) +
                        ", anchor_elapsed_ms=" + std::to_string(anchor_elapsed_ms) +
                        ", frame=" + std::to_string(frame.width()) + "x" + std::to_string(frame.height()) +
                        ", sample_mad_x10=" +
                        std::to_string(sample_mad >= 0.0 ? static_cast<int>(std::lround(sample_mad * 10.0)) : -1) +
                        ", main_frame_fresh=" + std::to_string(ts.main_frame_fresh ? 1 : 0));
                fail("pond_frame_unverified", "移动后未能确认画面更新，已松开摇杆");
                return PondFlow::BreakLoop;
            }
            // 以当前时刻为基准实打实等待 150ms（覆盖 4-5 帧 30fps），禁止复用已过期 iter_start_s 导致 0ms 连抓同帧。
            detail::sleep_until_deadline(ctx.clock, unverified_now_s + kPondFrameUnverifiedRetryWaitS);
            return PondFlow::ContinueTick;
        }
        unchanged_moves = 0;
        unchanged_moves_since_s = -1.0;
        const double observed_s = ctx.clock->now_s();
        const double anchor_elapsed_s =
            (before_step_s > -1e8) ? std::max(0.0, observed_s - before_step_s) : 0.35;
        if (motion.status == RouteMotionStatus::Unknown && motion.low_texture_vo) {
            // 画面已刷新但低纹理场景 VO 不可信：先观察路线连续性与纯陆地帧差 MAD，避免 3 帧直接误熔断 ([H-05])；
            // 同时清零旧步位移，防止低纹理卡死期间旧位移反复刷新 85s 看门狗。
            last_motion_sample = {};
            reliable_still = 0;
            pending_low_texture_verify = true;
            ts.low_texture_dry_ground_mad =
                compute_pond_dry_ground_motion_mad(before_step.view(), frame, before_step_water_mask.view());
            if (++before_step_ticks >= 2 || anchor_elapsed_s >= 0.55) {
                clear_motion_anchor();
            }
        } else if (motion.status == RouteMotionStatus::NoProgress) {
            // 同拍仅调用一次全时段滑窗守卫并缓存结果与窗口推进证据，杜绝同拍二次调用 elapsed_s=0 误清 Exhausted。
            nav::StallCheckResult stall_rc = nav::StallCheckResult::ConfirmedStalled;
            bool stall_guard_confirmed_progress = false;
            if (cfg.route_material == "white_line") {
                stall_rc = pond_all_day_stall_guard.update(frame, observed_s, ctx.mapper->scale());
                stall_guard_confirmed_progress =
                    (stall_rc == nav::StallCheckResult::Ok) &&
                    pond_all_day_stall_guard.last_window_completed() &&
                    pond_all_day_stall_guard.last_window_progressed();
            }
            last_motion_sample = motion;
            const double no_progress_vo_norm = std::hypot(motion.vo_dx_px, motion.vo_dy_px);
            tick_motion_px = pond_watchdog_motion_px_from_sample(
                /*has_anchor=*/true, motion.frame_changed, motion.low_texture_vo,
                /*is_progress=*/false, motion.vo_dx_px, motion.vo_dy_px);
            stick.set_sprinting_state(false);
            low_texture_steps = 0;
            stall_progress_confirm = 0;
            if (reliable_still++ == 0) {
                reliable_still_since = observed_s;
                if (stall_heal_stage == StallHealStage::None) {
                    stall_episode_since = observed_s;
                }
            }
            // 保留 before_step 锚帧跨 2 拍累积微小位移，避免慢走/过弯单拍 <1.2px 被每拍清零误判停滞；
            // 仅轮换短周期锚帧，不重置长周期全时段滑窗守卫以便完成有效滑窗评估。
            if (++before_step_ticks >= 2 || anchor_elapsed_s >= 0.35) {
                clear_motion_anchor(/*reset_stall_guard=*/false);
            }
            const double stage_elapsed = observed_s - reliable_still_since;
            const double min_stage_s =
                (cfg.route_material == "white_line" && stall_heal_stage == StallHealStage::None) ? 0.70 : 0.90;
            const bool stage_stalled = (reliable_still >= 2 && stage_elapsed >= min_stage_s) || reliable_still >= 3;
            if (stage_stalled || (observed_s - last_diag_motion_log_s) >= 0.60) {
                last_diag_motion_log_s = observed_s;
                PETIT_DBG_LOG(ctx, "[POND_DIAG][MOTION] NoProgress vo=(" +
                                       std::to_string(static_cast<int>(std::lround(motion.vo_dx_px * 10.0))) + "/10," +
                                       std::to_string(static_cast<int>(std::lround(motion.vo_dy_px * 10.0))) + "/10)" +
                                       " tex=" + std::to_string(static_cast<int>(std::lround(motion.texture_score * 100.0))) + "%" +
                                       " inl=" + std::to_string(motion.inlier_cells) +
                                       " still=" + std::to_string(reliable_still) +
                                       " dt_ms=" + std::to_string(static_cast<int>(std::lround(stage_elapsed * 1000.0))) +
                                       " stage=" + std::to_string(static_cast<int>(stall_heal_stage)) +
                                       " stall_rc=" + std::to_string(static_cast<int>(stall_rc)));
            }
            if (stall_heal_stage == StallHealStage::None && stage_stalled) {
                // 停滞自愈阶段 1：先标记待原位 reseat，延后至本帧通过遮挡/HUD/持竿与水体守卫后再执行。
                need_stall_reseat = true;
            } else if (stall_heal_stage == StallHealStage::Reseated && stage_stalled) {
                // 停滞自愈阶段 2：reseat 后仍无位移，待本帧分割完成即基于 water_mask 规划无水侧正交绕障微步。
                need_stall_bypass_plan = true;
            } else if (stall_heal_stage == StallHealStage::Bypassing) {
                if ((stall_bypass_remaining > 0 && reliable_still >= 2) ||
                    (stall_bypass_remaining == 0 && stage_stalled && !stall_bypass_backout_tried)) {
                    if (!stall_bypass_backout_tried) {
                        // 白线保水侧锁定下不翻转主航向 heading（防与保水侧 180° 翻转打架并冲出草地），仅退离 1 步。
                        stall_bypass_backout_tried = true;
                        stall_bypass_base_angle =
                            std::remainder(stall_bypass_base_angle + std::numbers::pi, 2.0 * std::numbers::pi);
                        if (cfg.route_material != "white_line" || locked_water_side == 0) {
                            heading = stall_bypass_base_angle;
                            stall_bypass_remaining = 2;
                            stall_bypass_wrap_after_backout = false;
                            stall_bypass_side = -stall_bypass_side;
                        } else {
                            // 白线保水侧锁定下执行「第 1 步反向退离 + 第 2 步沿原阻塞前向向干侧斜绕」两步闭环，
                            // 保持 stall_bypass_side 指向干侧不翻转，避免退离 1 步后再次直顶同一路缘连烧 5s+ 二次 reseat。
                            stall_bypass_remaining = 2;
                            stall_bypass_wrap_after_backout = true;
                        }
                        reliable_still = 0;
                        reliable_still_since = observed_s;
                        release_sprint_hold(TouchReleaseReason::Risk);
                        detail::emit_warn(ctx, "正交绕障侧仍受阻（疑卡石/崖角），反向退离并换向脱困");
                    } else if (stall_bypass_remaining > 0 && !stall_bypass_narrow_rim) {
                        // 背水撤离首步仍受阻且尚有剩余步数时，先切纯 180° 反向窄堤撤离用完剩余 1 步，避免 1 步即误停。
                        stall_bypass_narrow_rim = true;
                        stall_bypass_wrap_after_backout = false;
                        stall_bypass_base_angle =
                            std::remainder(last_move_angle + std::numbers::pi, 2.0 * std::numbers::pi);
                        reliable_still = 0;
                        reliable_still_since = observed_s;
                        release_sprint_hold(TouchReleaseReason::Risk);
                        detail::emit_warn(ctx, "背水撤离首步仍受阻，切换纯 180° 反向窄堤撤离完成剩余脱困步");
                    } else {
                        stall_bypass_remaining = 0;
                        stall_heal_stage = StallHealStage::Exhausted;
                    }
                } else if (stall_bypass_remaining == 0 && stage_stalled) {
                    stall_heal_stage = StallHealStage::Exhausted;
                }
            }
            if (stall_heal_stage == StallHealStage::Exhausted &&
                (reliable_still >= 2 || (observed_s - stall_episode_since) >= 2.5)) {
                // 全时段滑窗受阻复核：复用本拍唯一一次 update() 结果，仅当完成有效窗口且确认真实推进返回 Ok 时才解除 Exhausted。
                if (cfg.route_material == "white_line" &&
                    stall_rc == nav::StallCheckResult::Ok &&
                    stall_guard_confirmed_progress) {
                    reliable_still = 0;
                    reset_stall_heal();
                    clear_motion_anchor();
                    return PondFlow::ContinueTick;
                }
                if (try_retract_stall_active_line(frame, observed_s, "停滞耗尽")) {
                    return PondFlow::ContinueTick;
                }
                stall_watchdog.mark_exhausted_stop();
                release_sprint_hold(TouchReleaseReason::Risk);
                const int elapsed_ms = static_cast<int>(std::lround((observed_s - stall_episode_since) * 1000.0));
                const double vo_norm = no_progress_vo_norm;
                fail("pond_movement_stalled",
                     "连续沿线移动未能造成有效位移，已完成摇杆重按(" + std::to_string(stall_reseat_count) +
                         "次)与无水侧正交绕障(" + std::to_string(stall_bypass_steps_total) +
                         "步)自愈仍受阻，已松开摇杆 [elapsed_ms=" + std::to_string(elapsed_ms) +
                         ", vo_px=" + std::to_string(static_cast<int>(std::lround(vo_norm * 10.0))) + "/10]");
                return PondFlow::BreakLoop;
            }
        } else {
            last_motion_sample = motion;
            const double vo_norm_px = std::hypot(motion.vo_dx_px, motion.vo_dy_px);
            tick_motion_px = pond_watchdog_motion_px_from_sample(
                /*has_anchor=*/true, motion.frame_changed, motion.low_texture_vo,
                motion.status == RouteMotionStatus::Progress, motion.vo_dx_px, motion.vo_dy_px);
            const double vo_norm_720 = vo_norm_px / std::max(0.25, ctx.mapper->scale());
            const bool real_step = reseat_guard.observe_moved(vo_norm_720);
            const bool npc_micro_jitter =
                (cfg.route_material == "white_line" && stall_heal_stage == StallHealStage::None &&
                 reliable_still > 0 && vo_norm_720 < 3.5);
            if (!npc_micro_jitter &&
                !(stall_heal_stage == StallHealStage::Bypassing && stall_bypass_remaining == 0 && !real_step)) {
                reliable_still = 0;
            }
            low_texture_steps = 0;
            clear_motion_anchor();
            if (returned_from_guide_back) {
                follow_progress_after_gb += vo_norm_px;
            }
            if (stall_heal_stage != StallHealStage::None && stall_bypass_remaining == 0) {
                if (stall_heal_stage == StallHealStage::Reseated) {
                    if (reseat_guard.confirmed_escaped()) {
                        reset_stall_heal();
                    }
                } else if (real_step && ++stall_progress_confirm >= 2) {
                    reset_stall_heal();
                }
            }
        }
    }
    if (stall_heal_stage == StallHealStage::Reseated && !need_stall_bypass_plan &&
        reseat_guard.should_escalate_to_bypass(ctx.clock->now_s())) {
        need_stall_bypass_plan = true;
    }

    // 上游 #727 运动感知 85s 真卡顿看门狗：保持初始锁定的保水侧（左/右）不变，确保脱困后继续按同一侧保水与同向环塘。
    const double wd_now = ctx.clock->now_s();
    const double wd_motion_px = tick_motion_px;
    const bool short_heal_active =
        (stall_heal_stage != StallHealStage::None) || need_stall_reseat || need_stall_bypass_plan;
    if (stall_watchdog.observe(wd_now, wd_motion_px, funnel.casts(), out.total_catches,
                               is_gold_only_quality(cfg.fishing.target_quality), short_heal_active) ==
        PondWatchdogAction::LongStallRescue) {
        const int idle_s = static_cast<int>(std::lround(stall_watchdog.idle_seconds(wd_now)));
        stall_watchdog.mark_rescue_executed(wd_now);
        detail::emit_warn(ctx, "防卡看门狗触发脱困：已连续 " + std::to_string(idle_s) +
                                   "s 无有效位移与抛竿进展，执行俯视复位与后退 0.45s 并重置巡逻锁");
        emit_stuck_shot(ctx, "pond_stall_watchdog", "idle_escape", nullptr, &shot_throttle);
        release_sprint_hold(TouchReleaseReason::Risk);
        reset_stall_heal();
        fail_skip_zone.clear();
        // 保持初始锁定的保水侧（左/右）不变，确保脱困后继续按同一侧保水与同向环塘。
        pivot_turn_active = false;
        turn_hint_sign = 0;
        turn_hint_ttl = 0;
        corner_turn_defer_ticks = 0;
        water_side_flip_guard.reset_streak();
        clear_motion_anchor();
        last_water_cam_align_s = -1e9;
        if (cfg.auto_lock_pitch && !ctx.should_stop() && !elapsed(ctx, deadline)) {
            (void)lock_top_down_pitch(ctx, stick, nav_profile.post_fish_pitch_passes_cap);
            need_water_cam_realign = true;
            water_cam_tracker.reset();
        }
        if (!ctx.should_stop() && !elapsed(ctx, deadline)) {
            const double back_angle = std::remainder(heading + std::numbers::pi, 2.0 * std::numbers::pi);
            (void)stick.step_move(back_angle, 0.72, 0.45, true);
            ctx.clock->sleep_s(0.08);
        }
        return PondFlow::ContinueTick;
    }

    ts.frame_rod_equipped.reset();
    auto& frame_rod_equipped = ts.frame_rod_equipped;
    const double guard_now_s = ctx.clock->now_s();
    const bool jump_hud_grace = patrol_jump.in_hud_grace_window(guard_now_s);
    // 活跃垂钓非空闲态优先拦截（置于 guard_pond_patrol_overlay 之前，不破坏其独立单测契约）：
    // 无论 rod_seen_once 真假，一律仅对非弹窗的强正向活跃垂钓证据（咬钩或 is_positive_active_fishing_hud）放行抢跑，
    // 绝不凭无钓竿弱顶角暖色抢跑未知弹窗/月卡/结算卡；连续收杆失败>=2次或处于失败退避期时交还遮挡守卫安全收敛。
    if (!jump_hud_grace && ctx.hud_probe != nullptr &&
        active_line_retract_fail_streak < 2 &&
        (active_line_retract_fail_streak > 0 || (guard_now_s - last_active_retract_fail_s) >= 8.0)) {
        const bool non_popup = is_non_popup_frame_for_line_retract(frame);
        bool active_bite = false;
        const bool confirmed_active_line =
            non_popup && has_confirmed_active_fishing_line(frame, &active_bite);
        if (confirmed_active_line) {
            release_sprint_hold(TouchReleaseReason::Interact);
            clear_motion_anchor();
            reliable_still = 0;
            need_stall_reseat = false;
            need_stall_bypass_plan = false;
            if (active_line_since_s < 0.0 || guard_now_s < active_line_since_s) {
                active_line_since_s = guard_now_s;
            }
            ++active_line_patrol_ticks;
            const double active_elapsed_s = std::max(0.0, guard_now_s - active_line_since_s);
            const bool debounced =
                active_bite || (active_line_patrol_ticks >= 3) || (active_elapsed_s >= 0.45);
            if (!debounced) {
                if (!ctx.should_stop() && !elapsed(ctx, deadline)) {
                    ctx.clock->sleep_s(0.15);
                }
                return PondFlow::ContinueTick;
            }
            auto fresh_cap = ctx.frames->capture();
            if (ctx.should_stop()) {
                return PondFlow::BreakLoop;
            }
            if (fresh_cap.ok() && !fresh_cap.value.empty() &&
                frame_geometry_ok(ctx, fresh_cap.value.view(), geometry, safe)) {
                const ImageView fresh_v = fresh_cap.value.view();
                if (ctx.hud_probe->is_idle_hud(fresh_v, *ctx.mapper)) {
                    active_line_patrol_ticks = 0;
                    active_line_since_s = -1.0;
                    active_line_retract_fail_streak = 0;
                    non_idle_hud_ticks = 0;
                    return PondFlow::ContinueTick;
                }
                if (is_non_popup_frame_for_line_retract(fresh_v)) {
                    bool fresh_bite = false;
                    if (has_confirmed_active_fishing_line(fresh_v, &fresh_bite)) {
                        detail::emit_warn(
                            ctx, "鱼塘巡航检测到明确活跃垂钓非空闲态（" +
                                     std::string(fresh_bite ? "咬钩信号" : "已抛竿待咬") + "，持续 " +
                                     std::to_string(static_cast<int>(std::lround(active_elapsed_s * 1000.0))) +
                                     "ms/" + std::to_string(active_line_patrol_ticks) +
                                     "拍），执行自动收竿恢复");
                        const RetractLineOutcome rc =
                            retract_line_if_active_detailed(ctx, fresh_v, 0.08);
                        if (rc == RetractLineOutcome::RetractedToIdle ||
                            rc == RetractLineOutcome::AlreadyIdle) {
                            if (rc == RetractLineOutcome::RetractedToIdle) {
                                reset_stall_heal();
                            }
                            clear_motion_anchor();
                            reliable_still = 0;
                            non_idle_hud_ticks = 0;
                            active_line_patrol_ticks = 0;
                            active_line_since_s = -1.0;
                            active_line_retract_fail_streak = 0;
                            popup_state.hidden_hud_miss_streak = 0;
                            return PondFlow::ContinueTick;
                        }
                        if (rc == RetractLineOutcome::Aborted) {
                            return ctx.should_stop() ? PondFlow::BreakLoop : PondFlow::ContinueTick;
                        }
                        ++active_line_retract_fail_streak;
                        last_active_retract_fail_s = ctx.clock->now_s();
                        active_line_patrol_ticks = 0;
                        active_line_since_s = -1.0;
                        detail::emit_warn(
                            ctx, "鱼塘巡航活跃垂钓自动收竿未能恢复空闲HUD（连续失败 " +
                                     std::to_string(active_line_retract_fail_streak) + "/2）");
                        if (!ctx.should_stop() && !elapsed(ctx, deadline)) {
                            ctx.clock->sleep_s(0.15);
                        }
                        return PondFlow::ContinueTick;
                    }
                }
                active_line_patrol_ticks = 0;
                active_line_since_s = -1.0;
            }
        } else if (!non_popup || ctx.hud_probe->is_idle_hud(frame, *ctx.mapper)) {
            active_line_patrol_ticks = 0;
            active_line_since_s = -1.0;
            if (non_popup) {
                active_line_retract_fail_streak = 0;
            }
        } else if (active_line_patrol_ticks > 0) {
            // 单拍瞬抖漏检活跃特征时采用衰减而非瞬间清零，防止跨帧反复复位延误收竿。
            --active_line_patrol_ticks;
            if (active_line_patrol_ticks == 0) {
                active_line_since_s = -1.0;
            }
        }
    }
    const auto guard_outcome = detail::guard_pond_patrol_overlay(
        ctx, stick, frame, popup_state, /*allow_blurred_rod_hint=*/rod_seen_once, &frame_rod_equipped,
        &overlay_guard, &dialogue_service,
        cfg.auto_accept_visit, cfg.visit_whitelist, jump_hud_grace);
    if (guard_outcome == detail::PondPopupGuardOutcome::Stopped) {
        return PondFlow::BreakLoop;
    }
    if (guard_outcome == detail::PondPopupGuardOutcome::OverlayBlocked) {
        release_sprint_hold(TouchReleaseReason::Risk);
        fail("pond_overlay_blocked", "主世界界面被遮挡且安全恢复失败，已停止触控");
        return PondFlow::BreakLoop;
    }
    if (guard_outcome == detail::PondPopupGuardOutcome::GameRestarted) {
        release_sprint_hold(TouchReleaseReason::Risk);
        fail("pond_game_restarted", "检测到游戏疑似重启并回到启动画面，已停止触控");
        return PondFlow::BreakLoop;
    }
    if (guard_outcome == detail::PondPopupGuardOutcome::Continue) {
        if (patrol_jump.enabled && !jump_hud_grace) {
            patrol_jump.interrupt();
        }
        release_sprint_hold(TouchReleaseReason::Interact);
        clear_motion_anchor();
        reliable_still = 0;
        need_stall_reseat = false;
        need_stall_bypass_plan = false;
        active_line_patrol_ticks = 0;
        active_line_since_s = -1.0;
        route_lost_frames = 0;
        dead_end_ticks = 0;
        return PondFlow::ContinueTick;
    }

    if (!is_pre_eat_hud_ready(ctx, frame, false)) {
        // #1630：起跳落地窗口内无弹窗但 HUD 短暂隐藏时等待恢复，严禁误触收竿或累计遮挡停机。
        const bool is_map = is_map_overlay_frame(frame);
        const bool has_call = !is_map && detect_incoming_call_popup(frame, *ctx.mapper).has_value();
        const bool has_friend = !is_map && !has_call && detect_friend_summary_popup(frame, *ctx.mapper).has_value();
        const bool has_dlg = !is_map && !has_call && !has_friend &&
                             ((ctx.dialogue != nullptr && ctx.dialogue->detect(frame, *ctx.mapper).has_value()) ||
                              DialogueDetector::has_cream_bubble_body(frame, *ctx.mapper));
        if (jump_hud_grace && !is_map && !has_call && !has_friend && !has_dlg) {
            ctx.clock->sleep_s(kPondJumpPollTickS);
            return PondFlow::ContinueTick;
        }
        release_sprint_hold(TouchReleaseReason::Interact);
        clear_motion_anchor();
        reliable_still = 0;
        need_stall_reseat = false;
        need_stall_bypass_plan = false;
        ++ui_blocked_frames;
        // 若因残留活动鱼线/黄钩咬钩图标触发 pre_eat_hud_ready 失败，主动收竿自愈，避免 3 帧内误停整个鱼塘任务；
        // 同帧结果缓存复用，杜绝重复扫描地图/来电/好友总结/咬钩信号。
        const bool has_bite = !is_map && !has_call && !has_friend &&
                              ctx.bite != nullptr && ctx.bite->detect(frame, *ctx.mapper).has_value();
        const bool active_line_signal =
            !is_map && !has_call && !has_friend &&
            (has_bite ||
             (rod_seen_once && ctx.hud_probe != nullptr && !ctx.hud_probe->is_idle_hud(frame, *ctx.mapper)));
        if (active_line_signal && (ui_blocked_frames == 2 || ui_blocked_frames == 6)) {
            detail::emit_warn(ctx, "鱼塘巡逻检测到活动鱼线/黄钩咬钩信号，执行自动收竿恢复");
            const RetractLineOutcome rc = retract_line_if_active_detailed(ctx, frame, 0.08);
            if (rc == RetractLineOutcome::RetractedToIdle || rc == RetractLineOutcome::AlreadyIdle) {
                reset_stall_heal();
                clear_motion_anchor();
                reliable_still = 0;
                ui_blocked_frames = 0;
            }
            ctx.clock->sleep_s(0.18);
            return PondFlow::ContinueTick;
        }
        constexpr int kPondMaxUiBlockedFrames = 12;
        if (ui_blocked_frames >= kPondMaxUiBlockedFrames) {
            const int rc = handle_net_boundary(frame, /*require_visual_hint=*/false);
            if (rc < 0) return PondFlow::BreakLoop;
            if (rc > 0) return PondFlow::ContinueTick;
            const std::string block_reason =
                is_map ? "map"
                : has_call ? "call"
                : has_friend ? "friend"
                : (ctx.dialogue != nullptr && ctx.dialogue->detect(frame, *ctx.mapper).has_value()) ? "dialogue"
                : DialogueDetector::has_cream_bubble_body(frame, *ctx.mapper) ? "cream_bubble"
                : has_bite ? "bite"
                : "other";
            detail::emit_warn(ctx, "鱼塘主世界 HUD 连续被遮挡（reason=" + block_reason + "）");
            fail("pond_ui_blocked", "主世界界面被遮挡或有活动鱼线，停止沿线移动");
            return PondFlow::BreakLoop;
        }
        ctx.clock->sleep_s(0.13);
        return PondFlow::ContinueTick;
    }
    ui_blocked_frames = 0;
    if (rod_seen_once && ctx.hud_probe != nullptr && !ctx.hud_probe->is_idle_hud(frame, *ctx.mapper)) {
        if (jump_hud_grace) {
            ctx.clock->sleep_s(kPondJumpPollTickS);
            return PondFlow::ContinueTick;
        }
        release_sprint_hold(TouchReleaseReason::Interact);
        clear_motion_anchor();
        reliable_still = 0;
        if (++non_idle_hud_ticks >= 5) {
            non_idle_hud_ticks = 0;
            // 与前置活跃垂钓拦截共享 active_line_retract_fail_streak < 2 上限，避免熔断后每 5 拍无限重复收杆。
            if (active_line_retract_fail_streak >= 2) {
                detail::emit_warn(ctx, "鱼塘巡逻非空闲HUD连续自动收竿恢复失败已达上限，停止沿线移动");
                fail("pond_ui_blocked", "主世界非空闲HUD连续自动收竿恢复失败，停止沿线移动");
                return PondFlow::BreakLoop;
            }
            // Run 34/85：单拍收竿动画最长约 1.80s；连续 5 拍（~0.9s+）仍非空闲再二次确认补收竿，
            // 避免零碰钩单拍收竿刚收尾时误点抛竿钮反甩 1.3s 空钩。
            auto fresh_cap = ctx.frames->capture();
            if (fresh_cap.ok() && !fresh_cap.value.empty() &&
                ctx.hud_probe->is_idle_hud(fresh_cap.value.view(), *ctx.mapper)) {
                active_line_retract_fail_streak = 0;
                return PondFlow::ContinueTick;
            }
            const ImageView retract_view =
                (fresh_cap.ok() && !fresh_cap.value.empty()) ? fresh_cap.value.view() : frame;
            detail::emit_warn(ctx, "鱼塘巡逻检测到非空闲HUD（疑似残留鱼线），执行自动收竿恢复");
            const RetractLineOutcome rc = retract_line_if_active_detailed(ctx, retract_view, 0.12);
            if (rc == RetractLineOutcome::RetractedToIdle || rc == RetractLineOutcome::AlreadyIdle) {
                if (rc == RetractLineOutcome::RetractedToIdle) {
                    reset_stall_heal();
                }
                clear_motion_anchor();
                reliable_still = 0;
                active_line_retract_fail_streak = 0;
            } else if (rc == RetractLineOutcome::RetractFailed) {
                ++active_line_retract_fail_streak;
                last_active_retract_fail_s = ctx.clock->now_s();
                detail::emit_warn(
                    ctx, "鱼塘巡逻非空闲HUD兜底收竿失败（连续失败 " +
                             std::to_string(active_line_retract_fail_streak) + "/2）");
            }
            return PondFlow::ContinueTick;
        }
        // Run 34：首拍非空闲 HUD 绝不穿透至下方 ensure_rod_equipped 长按切工具栏（弱帧下会把单次收竿放大成死循环）。
        if (!ctx.should_stop() && !elapsed(ctx, deadline)) {
            ctx.clock->sleep_s(0.18);
        }
        return PondFlow::ContinueTick;
    } else {
        non_idle_hud_ticks = 0;
    }
    if (patrol_jump.enabled) {
        ts.jump_prompt_ready = patrol_jump.observe(
            JumpPromptDetector::is_visible(frame, *ctx.mapper),
            ctx.clock->now_s(),
            ctx.should_stop(),
            patrol_jump_gen);
    }
    maybe_hot_reload_tuning(/*force=*/false);
    return PondFlow::NextStep;
}

} // namespace petit::pond_internal
