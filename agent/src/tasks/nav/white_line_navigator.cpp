#include "white_line_internal.hpp"

#include <algorithm>
#include <cmath>
#include <string>

#include "../task_internal.hpp"
#include "petit/exploration_vision.hpp"
#include "petit/fishing_tuning_profile.hpp"
#include "petit/network_recovery.hpp"
#include "petit/perception/frame_perception.hpp"
#include "petit/perception/onnx/model_registry.hpp"
#include "petit/pitch_control.hpp"
#include "petit/runtime_shot.hpp"
#include "petit/task_recovery.hpp"

namespace petit::nav {

using namespace wl_detail;

bool WhiteLineNavigator::is_turn_blocked(int turn_sign, bool check_repeat_spot) const noexcept {
    return corner_gate_.is_turn_blocked(turn_sign, now(), forward_steps_, check_repeat_spot);
}

std::optional<WhiteLineRunStats> WhiteLineNavigator::execute_corner_turn(
    Image& frame,
    int turn_sign,
    double turn_deg,
    std::string_view log_msg,
    bool invoke_before_turn_hook,
    bool moved) {
    PETIT_OP_SPAN(common::OpCategory::CameraTurn, "corner_turn");
    state_ = WhiteLineNavState::CornerTurn;
    joy_.release_all();
    if (invoke_before_turn_hook && hooks_ != nullptr && moved) {
        const auto hr = hooks_->on_corner_before_turn(frame, heading_, joy_);
        if (hr.decision == HookDecision::Complete) return finish_ok(hr.reason);
        if (hr.decision == HookDecision::Abort) return finish_err(hr.reason);
    }
    detail::emit_info(ctx_, std::string(log_msg));
    rotate_camera_to_vertical(turn_deg);

    // 对齐上游 #1801：严格模式下完成 ±90° 拐角转镜后校验新轴向是否存在有效续臂，
    // 若误拐入空白草地/伪分支（无前臂、无主腿、无近分支），立刻回滚原朝向并屏蔽该侧防反复误拐。
    std::optional<WhiteLineSnapshot> verified_post_snap;
    if (cfg_.strict_vertical_align && !stopped() && turn_sign != 0 &&
        std::abs(turn_deg) >= 75.0 && std::abs(turn_deg) <= 105.0) {
        if (Image post = capture(); !post.empty()) {
            WhiteLineSnapshot post_snap = observe_snapshot(post.view(), /*line_only=*/true);
            const bool has_continuation =
                post_snap.up_px >= std::min(12, cfg_.dead_end_up_max_px) ||
                post_snap.line_px >= 120 ||
                post_snap.rail_x_720.has_value() ||
                post_snap.has_near_branch;
            if (!has_continuation) {
                failed_side_turn_mask_ |= (turn_sign < 0 ? 1 : 2);
                failed_side_turn_step_ = forward_steps_;
                detail::emit_warn(
                    ctx_,
                    cfg_.task_label + "：转镜 " + (turn_sign < 0 ? "左转 90°" : "右转 90°") +
                        " 后前方无白线续臂，回滚原朝向并暂屏蔽该侧转向");
                rotate_camera_to_vertical(-turn_deg);
                state_ = WhiteLineNavState::CruiseStraight;
                return std::nullopt;
            }
            verified_post_snap = std::move(post_snap);
        }
    }

    failed_side_turn_mask_ = 0;
    failed_side_turn_step_ = -1;
    corner_gate_.record_turn(turn_sign, now(), forward_steps_, std::abs(turn_deg));
    // 严格模式下转角完成后立即检查新白线横向偏移，若因进弯惯性偏离新线中心 >22px 且新段前向白线清晰则就地横移回中
    // （转角顶点处旧来路仍会呈现水平分支，因此不再用 has_near_branch 拦截转后回中，改用 ahead_px_720 >= 60 判定新段有效）。
    if (cfg_.strict_vertical_align && !stopped()) {
        for (int rc = 0; rc < 2 && !stopped(); ++rc) {
            WhiteLineSnapshot post_snap;
            if (rc == 0 && verified_post_snap.has_value()) {
                post_snap = std::move(*verified_post_snap);
                verified_post_snap.reset();
            } else {
                Image post = capture();
                if (post.empty()) break;
                post_snap = observe_snapshot(post.view(), /*line_only=*/true);
            }
            if (!post_snap.rail_x_720.has_value() || post_snap.leg_rows < 30 ||
                post_snap.ahead_px_720 < 60.0) {
                break;
            }
            const double lat = post_snap.lateral_offset_720;
            if (std::abs(lat) <= 22.0 || std::abs(lat) > 165.0) {
                break;
            }
            const double move_ang = (lat > 0.0) ? 0.0 : kPi;
            const double dur = std::clamp(0.14 + std::max(0.0, std::abs(lat) - 8.0) / 480.0, 0.16, 0.34);
            if (!joy_.step_move(move_ang, 0.78, dur, /*release_after=*/true)) {
                break;
            }
            joy_.release_all();
            wait(0.08);
        }
    }
    if (hooks_ != nullptr && turn_sign != 0) {
        const int q_turns = (std::abs(turn_deg) >= 135.0) ? (turn_sign * 2) : turn_sign;
        hooks_->on_corner_turned(q_turns);
    }
    state_ = WhiteLineNavState::CornerExit;
    return std::nullopt;
}

WhiteLineRunStats WhiteLineNavigator::finish_timeout_or_err(std::string_view fail_msg) {
    if (!ctx_.should_stop() && now() >= deadline_) {
        return cfg_.complete_on_timeout ? finish_ok("已达自定义最长时长")
                                        : finish_err("运行时间已到");
    }
    return finish_err(fail_msg);
}

std::optional<WhiteLineRunStats> WhiteLineNavigator::dispatch_step_progress_hook(
    const WhiteLineSnapshot& snap,
    Image& prev_frame) {
    if (hooks_ == nullptr) {
        return std::nullopt;
    }
    const auto hr = hooks_->on_step_progress(forward_steps_, snap);
    if (hr.decision == HookDecision::Complete) return finish_ok(hr.reason);
    if (hr.decision == HookDecision::Abort) return finish_err(hr.reason);
    if (hr.decision == HookDecision::PauseAndAct) {
        joy_.release_all();
        wait(0.10);
        Image stop_frame = capture();
        if (!stop_frame.empty()) {
            ++pause_actions_;
            const auto act_r = hooks_->on_pause_act(stop_frame, heading_, joy_);
            stall_guard_.mark_non_cruise_event();
            if (act_r.decision == HookDecision::Complete) return finish_ok(act_r.reason);
            if (act_r.decision == HookDecision::Abort) return finish_err(act_r.reason);
        }
        prev_frame = {};
    }
    return std::nullopt;
}

std::optional<WhiteLineRunStats> WhiteLineNavigator::step_forward_resume(
    const Image& frame,
    const WhiteLineSnapshot& snap,
    Image& prev_frame,
    int& lost,
    bool& moved,
    std::string_view fail_msg) {
    lost = 0;
    LineObservation fwd = snap.route;
    fwd.status = RouteStatus::Follow;
    fwd.angle = kUpHeadingRad;
    fwd.heading = kUpHeadingRad;
    fwd.bend = true;
    prev_frame = frame.clone();
    if (!advance_step_or_cruise(fwd, /*force_step=*/true)) {
        return finish_timeout_or_err(fail_msg);
    }
    moved = true;
    heading_ = kUpHeadingRad;
    ++forward_steps_;
    if (cfg_.post_step_wait_s > 0.0) {
        wait(cfg_.post_step_wait_s);
    }
    return dispatch_step_progress_hook(snap, prev_frame);
}

WhiteLineRunStats WhiteLineNavigator::run() {
    ScopedLineRouteProfile line_route_scope(ctx_.resolver);
    const bool live_runtime = (ctx_.resolver != nullptr || ctx_.coastal_ai != nullptr);
    if (cfg_.auto_lock_pitch && live_runtime && !stopped()) {
        (void)lock_top_down_pitch(ctx_, joy_, 5);
        if (!stopped()) {
            detail::emit_info(ctx_, cfg_.task_label + "：开局已自动压至俯视角");
            wait(0.15);
        }
    }
    if (live_runtime && !stopped() && hooks_ != nullptr) {
        const auto hr = hooks_->on_pitch_locked(joy_);
        if (hr.decision == HookDecision::Complete) return finish_ok(hr.reason);
        if (hr.decision == HookDecision::Abort) return finish_err(hr.reason);
    }

    Image prev_frame;
    int unchanged = 0;
    int lost = 0;
    int offtrack_steps = 0;
    int guide_back_steps = 0;
    int overshoot_back_steps = 0;
    bool moved = false;
    bool startup_aligned = false;
    bool startup_flipped_180 = false;
    bool start_hook_done = false;
    bool uturn_done = false;
    int corner_confirm_frames = 0;
    int corner_confirm_sign = 0;
    double last_auto_jump_s = -1e9;
    const int max_unchanged = std::max(1, cfg_.max_unchanged_frames);
    perception::FramePerception wl_fp;
    std::uint64_t wl_frame_seq = 0u;
    RuntimeShotThrottle lost_shot_throttle(10.0);

    while (!stopped()) {
        PETIT_OP_ROUND(ctx_);
        PETIT_OP_SPAN(common::OpCategory::Navigation, "white_line_step");
        if (now() >= deadline_) {
            return cfg_.complete_on_timeout ? finish_ok("已达最长运行时长")
                                            : finish_err("运行时间已到");
        }
        if (cfg_.max_steps > 0 && forward_steps_ >= cfg_.max_steps) {
            return finish_ok("已达最大前进步数上限");
        }
        if (hooks_ != nullptr) {
            const auto hr = hooks_->on_tick_begin();
            if (hr.decision == HookDecision::Complete) return finish_ok(hr.reason);
            if (hr.decision == HookDecision::Abort) return finish_err(hr.reason);
        }

        Image frame = capture();
        if (frame.empty()) {
            return finish_timeout_or_err("截图失败或显示区域已改变");
        }
        if (!ctx_.should_stop() && now() >= deadline_) {
            return finish_timeout_or_err("运行时间已到");
        }

        if (cfg_.auto_jump && (now() - last_auto_jump_s) >= 0.55 &&
            JumpPromptDetector::is_visible(frame.view(), *ctx_.mapper)) {
            (void)joy_.tap_slot("jump_button", 0.04);
            last_auto_jump_s = now();
        }

        if (const auto nr = net_guard_.check_throttled(
                ctx_, frame.view(), &joy_, 2.0, /*require_visual_hint=*/true,
                /*unconditional_ocr_interval_s=*/8.0);
            !nr.ok_to_continue()) {
            return finish_err("网络断线重连失败");
        } else if (nr.recovered()) {
            PETIT_DBG_LOG(ctx_, "[WHITELINE] network_recovered steps=" + std::to_string(forward_steps_));
            prev_frame = {};
            unchanged = 0;
            lost = 0;
            stall_guard_.reset();
            if (hooks_ != nullptr) hooks_->on_network_recovered();
            continue;
        }

        // 画面冻结检测（仅连续完全无变化时触发，不误判慢走）
        if (!prev_frame.empty()) {
            if (!route_frame_changed(prev_frame.view(), frame.view())) {
                if (hooks_ != nullptr) {
                    (void)hooks_->on_frame_motion(prev_frame.view(), frame.view(), false, joy_);
                }
                if (++unchanged >= max_unchanged) {
                    PETIT_DBG_LOG(ctx_, "[WHITELINE] frame_frozen unchanged=" + std::to_string(unchanged) +
                                            " steps=" + std::to_string(forward_steps_));
                    const auto nr = net_guard_.check_and_recover(
                        ctx_, frame.view(), &joy_, /*require_visual_hint=*/false);
                    if (!nr.ok_to_continue()) return finish_err("画面冻结且重连失败");
                    if (nr.recovered()) {
                        prev_frame = {};
                        unchanged = 0;
                        lost = 0;
                        stall_guard_.reset();
                        if (hooks_ != nullptr) hooks_->on_network_recovered();
                        continue;
                    }
                    return finish_err("移动后无法确认画面更新，已停止推杆");
                }
                wait(0.12);
                continue;
            }
            unchanged = 0;
            if (hooks_ != nullptr) {
                const auto hr = hooks_->on_frame_motion(prev_frame.view(), frame.view(), true, joy_);
                if (hr.decision == HookDecision::Complete) return finish_ok(hr.reason);
                if (hr.decision == HookDecision::Abort) return finish_err(hr.reason);
            }
            // 单次移动基准帧已消费，立刻清空避免转角首帧确认或丢线防抖 continue 后重复比对双计 still_/low_texture_steps_。
            prev_frame = {};
        }

        // 在本帧只读感知期间绑定单帧缓存；启动探测与丢线/回退复核控制帧走 line_only 跳过 chop_tile_seg。
        const bool startup_probe =
            (!moved && (live_runtime || cfg_.strict_vertical_align) && !startup_aligned);
        const bool control_probe = (lost > 0 || overshoot_back_steps > 0);
        const bool can_upgrade_line_only =
            (hooks_ != nullptr) ? hooks_->has_distinct_line_only_observe() : cfg_.wood_stations;
        const bool use_line_only = can_upgrade_line_only && (startup_probe || control_probe);
        wl_fp.reset_for_frame(frame.view(), ++wl_frame_seq);
        std::optional<perception::onnx::ScopedFramePerception> wl_fp_scope;
        wl_fp_scope.emplace(wl_fp);
        auto snap = observe_snapshot(frame.view(), /*line_only=*/use_line_only);

        // 状态 0：AlignStart —— 起步自动对齐、70..170px 横移回线、|dy|<=95px 近分支与 +90° 正交试探
        const bool off_line_start =
            snap.rail_x_720.has_value() &&
            std::abs(snap.lateral_offset_720) > 70.0 &&
            std::abs(snap.lateral_offset_720) <= 170.0;
        const bool strict_skew_start =
            cfg_.strict_vertical_align &&
            ((snap.has_rail_angle && snap.leg_rows >= 40 &&
              std::abs(snap.rail_heading_err_deg) >= cfg_.align_trigger_deg) ||
             (snap.route.status == RouteStatus::Follow &&
              std::abs(snap.heading_err_deg) >= cfg_.align_trigger_deg));
        if (startup_probe &&
            (snap.route.status == RouteStatus::Lost || snap.route.status == RouteStatus::End ||
             off_line_start || strict_skew_start ||
             (snap.route.status == RouteStatus::Follow && std::abs(snap.heading_err_deg) >= 38.0))) {
            state_ = WhiteLineNavState::AlignStart;
            startup_aligned = true;
            wl_fp_scope.reset();
            if (run_startup_align(frame, snap)) {
                prev_frame = {};
                lost = 0;
                continue;
            }
            wl_fp.reset_for_frame(frame.view(), ++wl_frame_seq);
            wl_fp_scope.emplace(wl_fp);
        }

        // 若此前走了轻量化 line_only 探测且当前已进入可搜索态（Follow 或可能含末站砍树点的 End），
        // 升级一次完整感知（共享同帧 wl_fp 缓存），避免丢线/回退恢复落到终点行时漏检末站。
        if (use_line_only &&
            (startup_probe || snap.route.status == RouteStatus::Follow ||
             snap.route.status == RouteStatus::End)) {
            snap = observe_snapshot(frame.view(), /*line_only=*/false);
        }

        // 镜头大角度偏斜回正兜底（!branches && line_px >= 600 && (lost || leg_rows < 60) && |est| > 10°）。
        wl_fp_scope.reset();
        if (try_diagonal_yaw_recovery(frame, snap)) {
            prev_frame = {};
            lost = 0;
        }

        // 严格垂直回正模式（巡线直道 + 缓弯平滑跟随）：
        // 1) 直道全局主腿倾斜 >= align_trigger_deg（默认 7°）且避开分支；
        // 2) 缓弯/弧线（>21.8° 脱离竖直 RANSAC 或偏角 >= 12°..46°）主动平滑转镜跟随弯道，保持前方白线 12 点正上方。
        if (cfg_.strict_vertical_align && cfg_.allow_corner_turns && !stopped() &&
            snap.route.status == RouteStatus::Follow && !snap.has_near_branch &&
            snap.left_px < cfg_.corner_arm_min_px && snap.right_px < cfg_.corner_arm_min_px) {
            // 注意：不可用窄扇区正上臂 up_px 做门槛——白线倾斜 >= 20° 时正上臂会自然掉到 0，
            // 恰恰最需要转镜回正；改用主腿行数 leg_rows / 有效白线像素 line_px 判真白线即可。
            const bool straight_drift =
                snap.has_rail_angle && snap.leg_rows >= 50 &&
                std::abs(snap.rail_heading_err_deg) >= cfg_.align_trigger_deg;
            std::optional<double> bend_skew;
            if (!straight_drift && !corner_gate_.in_cooldown(now()) &&
                std::max(snap.line_px, snap.route.line_px) >= 200) {
                bend_skew = measure_line_skew_deg(snap, frame.view());
            }
            const bool curved_bend =
                !straight_drift && bend_skew.has_value() && std::isfinite(*bend_skew) &&
                std::abs(*bend_skew) >= std::max(cfg_.align_trigger_deg, 12.0) &&
                std::abs(*bend_skew) <= 46.0;
            const double skew = straight_drift ? snap.rail_heading_err_deg
                                               : (curved_bend ? *bend_skew : 0.0);
            const double eff_cooldown = (fine_align_fail_streak_ >= 2)
                                            ? std::max(15.0, cfg_.align_cooldown_s * 6.0)
                                            : cfg_.align_cooldown_s;
            if ((straight_drift || curved_bend) &&
                (now() - last_fine_align_s_) >= eff_cooldown) {
                const int sgn = (skew >= 0.0) ? 1 : -1;
                if (sgn == fine_align_tilt_sign_) {
                    ++fine_align_tilt_frames_;
                } else {
                    fine_align_tilt_sign_ = sgn;
                    fine_align_tilt_frames_ = 1;
                }
                if (fine_align_tilt_frames_ >= 2) {
                    const std::string_view phase = curved_bend ? "弯道跟随" : "巡线中";
                    if (try_fine_vertical_align(frame, snap, curved_bend ? 4 : 3, phase)) {
                        prev_frame = {};
                        lost = 0;
                    }
                }
            } else {
                fine_align_tilt_frames_ = 0;
                fine_align_tilt_sign_ = 0;
            }
        } else {
            fine_align_tilt_frames_ = 0;
            fine_align_tilt_sign_ = 0;
        }
        const auto& route = snap.route;

        // 起步首次跟线成功回调（例如采花起点先采一次）
        if (!start_hook_done && route.status == RouteStatus::Follow && hooks_ != nullptr) {
            start_hook_done = true;
            joy_.release_all();
            const auto hr = hooks_->on_start_ready(frame, snap, joy_);
            stall_guard_.mark_non_cruise_event();
            if (hr.decision == HookDecision::Complete) return finish_ok(hr.reason);
            if (hr.decision == HookDecision::Abort) return finish_err(hr.reason);
            prev_frame = {};
        }

        // 每帧感知后前置业务钩子（砍树识别沙土站点 / 鱼塘识别鱼影或保水侧）
        if (hooks_ != nullptr &&
            (route.status == RouteStatus::Follow || route.status == RouteStatus::End)) {
            const auto hr = hooks_->on_frame_observed(frame, forward_steps_, snap, joy_);
            if (hr.decision == HookDecision::Complete) return finish_ok(hr.reason);
            if (hr.decision == HookDecision::Abort) return finish_err(hr.reason);
            if (hr.decision == HookDecision::SkipStep) {
                stall_guard_.mark_non_cruise_event();
                prev_frame = {};
                continue;
            }
            if (hr.decision == HookDecision::PauseAndAct) {
                joy_.release_all();
                ++pause_actions_;
                PETIT_DBG_LOG(ctx_, "[WHITELINE] pause_and_act count=" + std::to_string(pause_actions_) +
                                        " steps=" + std::to_string(forward_steps_));
                const auto act_r = hooks_->on_pause_act(frame, heading_, joy_);
                stall_guard_.mark_non_cruise_event();
                if (act_r.decision == HookDecision::Complete) return finish_ok(act_r.reason);
                if (act_r.decision == HookDecision::Abort) return finish_err(act_r.reason);
                prev_frame = {};
                continue;
            }
        }

        // 状态 1：CruiseStraight / CornerTurn / CornerExit（正常跟线态）
        if (route.status == RouteStatus::Follow) {
            lost = 0;
            offtrack_steps = 0;
            guide_back_steps = 0;
            if (hooks_ != nullptr &&
                (!snap.rail_x_720.has_value() || std::abs(snap.lateral_offset_720) <= 30.0)) {
                hooks_->clear_missing_line_recovery_hint();
            }

            bool corner_candidate = false;
            if (cfg_.allow_corner_turns) {
                const bool in_corner_guard = corner_gate_.in_cooldown(now()) && snap.up_px >= 16;
                const int pref = hooks_ ? hooks_->preferred_turn_sign() : 0;
                const int side_arm_sign =
                    (!in_corner_guard && snap.up_px < cfg_.up_straight_guard_px)
                        ? choose_corner_turn_sign(snap.left_px, snap.right_px,
                                                  std::max(cfg_.corner_arm_min_px, snap.up_px * 2),
                                                  pref)
                        : 0;
                corner_candidate =
                    !in_corner_guard &&
                    (side_arm_sign != 0 ||
                     (std::abs(snap.heading_err_deg) <= 108.0 &&
                      (std::abs(snap.heading_err_deg) >= 52.0 ||
                       (route.bend && std::abs(snap.heading_err_deg) >= 40.0))));

                if (corner_candidate) {
                    const int sign = (side_arm_sign != 0)
                                         ? side_arm_sign
                                         : ((snap.heading_err_deg >= 0.0) ? 1 : -1);
                    const double turn_target_deg =
                        (side_arm_sign != 0) ? (static_cast<double>(side_arm_sign) * 90.0)
                                             : snap.heading_err_deg;
                    const ImageView arm_mask =
                        snap.fused_mask.empty() ? route.mask.view() : snap.fused_mask.view();
                    const int turn_px =
                        (side_arm_sign != 0)
                            ? (side_arm_sign < 0 ? snap.left_px : snap.right_px)
                            : (!arm_mask.empty()
                                   ? count_arm_pixels(arm_mask, route.feet, scale_, route.heading)
                                   : 0);
                    const bool forward_still_straight =
                        (side_arm_sign == 0 && snap.up_px >= cfg_.up_straight_guard_px &&
                         snap.up_px * 2 >= turn_px);
                    const bool bounce_blocked = is_turn_blocked(sign, /*check_repeat_spot=*/true);

                    if (!forward_still_straight && !bounce_blocked) {
                        if (sign == corner_confirm_sign) {
                            ++corner_confirm_frames;
                        } else {
                            corner_confirm_sign = sign;
                            corner_confirm_frames = 1;
                        }
                        if (corner_confirm_frames >= 2) {
                            corner_confirm_frames = 0;
                            corner_confirm_sign = 0;
                            const std::string msg =
                                cfg_.task_label + "：检测到拐弯（偏角 " +
                                std::to_string(static_cast<int>(std::lround(turn_target_deg))) +
                                "°，前臂=" + std::to_string(snap.up_px) +
                                " 弯臂=" + std::to_string(turn_px) + "），主动转镜对齐……";
                            if (auto done_st = execute_corner_turn(
                                    frame, sign, turn_target_deg, msg,
                                    /*invoke_before_turn_hook=*/true, moved)) {
                                return *done_st;
                            }
                            prev_frame = {};
                            continue;
                        }
                        // 首次命中拐角候选时立即松杆刹停并复检，避免持续巡航直接冲过直角顶点脱线
                        joy_.release_all();
                        wait(0.06);
                        continue;
                    }
                    corner_confirm_frames = 0;
                    corner_confirm_sign = 0;
                } else {
                    corner_confirm_frames = 0;
                    corner_confirm_sign = 0;
                }
            }

            // 滑动时间窗真受阻检验（仅在持续推进期间评估）
            if (moved && cfg_.use_stall_guard) {
                double disp_px = -1.0;
                const auto sc = stall_guard_.update(frame.view(), now(), scale_, &disp_px);
                if (sc == StallCheckResult::NeedRecovery) {
                    state_ = WhiteLineNavState::Recover;
                    detail::emit_info(
                        ctx_,
                        cfg_.task_label + "：检测到疑似受阻（窗位移=" +
                            std::to_string(static_cast<int>(std::lround(std::max(0.0, disp_px)))) +
                            "px），尝试轻度脱困……");
                    joy_.release_all();
                    if (cfg_.auto_jump && JumpPromptDetector::is_visible(frame.view(), *ctx_.mapper)) {
                        (void)joy_.tap_slot("jump_button", 0.04);
                    }
                    const double nudge_ang = wrap_angle(kUpHeadingRad + 0.35);
                    (void)joy_.step_move(nudge_ang, 0.85, 0.24, /*release_after=*/true);
                    wait(0.10);
                    prev_frame = {};
                    continue;
                }
                if (sc == StallCheckResult::ConfirmedStalled) {
                    return finish_err("持续推杆后确认受阻（脱困无效）");
                }
            }

            state_ = (corner_gate_.post_turn_forward_steps > 0)
                         ? WhiteLineNavState::CornerExit
                         : WhiteLineNavState::CruiseStraight;

            // 直道摇杆严格贴近正上方（±straight_steer_clamp_deg 居中微调），绝不被单帧噪点或身后来路带偏
            LineObservation step_route = route;
            if (corner_candidate || corner_gate_.post_turn_forward_steps > 0) {
                step_route.bend = true;
            }
            const double angle_err_deg = rad_to_deg(wrap_angle(route.angle - kUpHeadingRad));
            if (cfg_.straight_steer_clamp_deg > 0.0 &&
                (corner_gate_.post_turn_forward_steps > 0 || std::abs(snap.heading_err_deg) > 108.0 ||
                 std::abs(angle_err_deg) > cfg_.straight_steer_clamp_deg)) {
                const double clamped_deg =
                    (std::abs(angle_err_deg) > 108.0)
                        ? 0.0
                        : std::clamp(angle_err_deg, -cfg_.straight_steer_clamp_deg,
                                     cfg_.straight_steer_clamp_deg);
                step_route.angle = kUpHeadingRad + clamped_deg * (kPi / 180.0);
                step_route.heading = kUpHeadingRad;
            }

            // 接近拐角/分支/尽头或业务钩子请求慢步（如接近砍树站点）时自动切换为慢速点步减速，防冲过直角顶点；
            // 非 strict_vertical_align 巡航（如白线跑步模式）在前臂充足 (>=240px) 时不因远处分支噪点提前减速点步。
            const bool hook_gentle = (hooks_ != nullptr && hooks_->request_gentle_step());
            const bool near_branch_slowdown =
                snap.has_near_branch && (cfg_.strict_vertical_align || snap.up_px < 240);
            const bool approaching_corner =
                near_branch_slowdown ||
                (snap.up_px < 160 &&
                 (snap.left_px >= cfg_.corner_arm_min_px || snap.right_px >= cfg_.corner_arm_min_px)) ||
                (cfg_.continuous_cruise && snap.up_px < 240) ||
                hook_gentle;
            if (approaching_corner) {
                step_route.bend = true;
            }

            prev_frame = frame.clone();
            if (!advance_step_or_cruise(step_route, /*force_step=*/approaching_corner)) {
                return finish_timeout_or_err("推杆执行失败或任务已中止");
            }
            if (cfg_.post_step_wait_s > 0.0) {
                wait(cfg_.post_step_wait_s);
            }
            moved = true;
            overshoot_back_steps = 0;
            if (std::max(snap.leg_rows, snap.route.leg_rows) >= 60) {
                diag_yaw_recoveries_ = 0;
            }
            if (corner_gate_.post_turn_forward_steps > 0) {
                corner_gate_.consume_post_turn_step();
                heading_ = kUpHeadingRad;
            } else if (!cfg_.allow_corner_turns || std::abs(snap.heading_err_deg) <= 60.0) {
                heading_ = route.heading;
            } else {
                heading_ = kUpHeadingRad;
            }
            ++forward_steps_;

            if (auto done_st = dispatch_step_progress_hook(snap, prev_frame)) {
                return *done_st;
            }
            continue;
        }

        // 状态 2a：转后离角 / 拐角顶点歧义脱困（正上方仍有清晰直白线 up_px >= 30）
        if (cfg_.allow_corner_turns && snap.up_px >= 30 &&
            (route.status == RouteStatus::Ambiguous || corner_gate_.post_turn_forward_steps > 0 ||
             (moved && route.status == RouteStatus::End))) {
            state_ = WhiteLineNavState::CornerExit;
            offtrack_steps = 0;
            guide_back_steps = 0;
            if (auto err = step_forward_resume(frame, snap, prev_frame, lost, moved, "离角迈步执行失败")) {
                return *err;
            }
            corner_gate_.consume_post_turn_step();
            continue;
        }

        // 状态 2b：前方到头或丢失时，检查 90° 左右垂直白线臂（消除 up_px 处于 [guard, dead_end] 的死区）
        // 若脚旁存在清晰竖直平行白线主腿且无水平近分支，说明角色只是横移偏离白线（例如砍树进站后未完全居中），
        // 必须跳过 90° 转镜，直接交给下方状态 3 横移回线，严禁把旁侧平行白线误判成直角拐弯而甩偏镜头。
        const ImageView mask_view = snap.fused_mask.empty() ? route.mask.view() : snap.fused_mask.view();
        const bool parallel_offline_rail =
            snap.rail_x_720.has_value() &&
            snap.leg_rows >= 35 &&
            !snap.has_near_branch &&
            std::abs(snap.lateral_offset_720) > 30.0 &&
            std::abs(snap.lateral_offset_720) <= 185.0;
        if (failed_side_turn_mask_ != 0 && failed_side_turn_step_ >= 0 &&
            (forward_steps_ - failed_side_turn_step_) >= 2) {
            failed_side_turn_mask_ = 0;
            failed_side_turn_step_ = -1;
        }
        const int eff_left_px = (failed_side_turn_mask_ & 1) ? 0 : snap.left_px;
        const int eff_right_px = (failed_side_turn_mask_ & 2) ? 0 : snap.right_px;
        const bool side_arm_dominant =
            std::max(eff_left_px, eff_right_px) >= std::max(cfg_.corner_arm_min_px * 3, snap.up_px * 4);
        const bool corner_guard_clear = !corner_gate_.in_cooldown(now()) || (snap.up_px < 16);
        if (cfg_.allow_corner_turns && !mask_view.empty() && corner_guard_clear && !parallel_offline_rail &&
            (snap.up_px < cfg_.up_straight_guard_px || side_arm_dominant)) {
            const int min_arm = std::max(cfg_.corner_arm_min_px, snap.up_px * 2);
            const int pref = hooks_ ? hooks_->preferred_turn_sign() : 0;
            const int turn_sign = choose_corner_turn_sign(eff_left_px, eff_right_px, min_arm, pref);
            const bool bounce_blocked = corner_gate_.is_bounce_blocked(turn_sign, now(), forward_steps_);
            const bool repeat_spot_blocked =
                corner_gate_.is_repeat_spot_blocked(turn_sign, now(), forward_steps_);
            const bool forward_rail_locked =
                snap.rail_x_720.has_value() && snap.leg_rows >= 35 && snap.ahead_px_720 >= 60.0 &&
                (!snap.has_rail_angle || std::abs(snap.rail_heading_err_deg) <= 12.0);
            if ((bounce_blocked || repeat_spot_blocked) && snap.up_px < 24 && !forward_rail_locked) {
                // 刚完成转弯且尚未走出新一步时，严禁原地再甩 ±90°（反向乒乓或同向连转 360°）；
                // 优先在前半平面 [-75°, +75°] 寻找真正前向白线补齐残余角度，找不到则落入下方回踩/吸线脱困。
                const auto [fwd_deg, fwd_px] = find_best_arm_deg(
                    mask_view, route.feet, scale_, kForwardCone75AnglesDeg, corner_gate_.last_turn_sign);
                const int fwd_sign = (fwd_deg >= 0.0) ? 1 : -1;
                if (fwd_px >= 24 && std::abs(fwd_deg) >= 15.0 &&
                    !(bounce_blocked && fwd_sign == -corner_gate_.last_turn_sign)) {
                    detail::emit_info(
                        ctx_,
                        cfg_.task_label + "：防原地连转保护，补齐前半平面白线偏角 " +
                            std::to_string(static_cast<int>(std::lround(fwd_deg))) + "°");
                    rotate_camera_to_vertical(fwd_deg);
                    prev_frame = {};
                    continue;
                }
            }
            if (turn_sign != 0 && !bounce_blocked && !repeat_spot_blocked) {
                const std::string msg =
                    cfg_.task_label + "：前方直角拐弯（前臂=" + std::to_string(snap.up_px) +
                    " 左臂=" + std::to_string(snap.left_px) +
                    " 右臂=" + std::to_string(snap.right_px) + "），主动转镜 " +
                    (turn_sign < 0 ? "左转 90°" : "右转 90°");
                if (auto done_st = execute_corner_turn(
                        frame, turn_sign, static_cast<double>(turn_sign) * 90.0, msg,
                        /*invoke_before_turn_hook=*/true, moved)) {
                    return *done_st;
                }
                lost = 0;
                prev_frame = {};
                continue;
            }
        }

        // 白线丢线语义采图：受 10s 节流保护，统一携带脱敏结构化 tag 供后续白线模型迭代。
        if (route.status == RouteStatus::Lost) {
            const std::string_view model_id =
                (inland_ai_ != nullptr && inland_ai_->ready()) ? "inland_seg_v7" : "white_line";
            JsonValue lost_meta = JsonValue::object();
            lost_meta.set("model", std::string(model_id));
            lost_meta.set("reason", std::string("route_lost"));
            lost_meta.set("line_px", snap.line_px);
            lost_meta.set("up_px", snap.up_px);
            lost_meta.set("left_px", snap.left_px);
            lost_meta.set("right_px", snap.right_px);
            lost_meta.set("down_px", snap.down_px);
            lost_meta.set("lost_streak", lost);
            lost_meta.set("steps", forward_steps_);
            (void)emit_white_line_shot(
                ctx_,
                "route_lost",
                format_structured_shot_tag(model_id, "route_lost"),
                &lost_meta,
                &lost_shot_throttle);
        }

        // 状态 3：Recover —— 起步吸线 / 脱线拉回（砍树末端站点存在 station_side 时避让，防止将角色拖离末端站点）
        const bool allow_startup_reacquire = (!moved && live_runtime);
        const bool block_station_reacquire = (cfg_.wood_stations && route.station_side != 0);
        // 严格垂直对齐模式（如白线砍树对准站点）保持 26px 精细居中；常规白线巡航（如跑步模式）放宽至 48px 防直道频繁停步横移。
        const double lat_recenter_min_px = cfg_.strict_vertical_align ? 26.0 : 48.0;
        if ((moved || allow_startup_reacquire) && !block_station_reacquire &&
            offtrack_steps < kMaxOfftrackReacquireSteps &&
            snap.rail_x_720.has_value() && snap.leg_rows >= 30 &&
            std::abs(snap.lateral_offset_720) > lat_recenter_min_px &&
            std::abs(snap.lateral_offset_720) <= 185.0) {
            state_ = WhiteLineNavState::Recover;
            ++offtrack_steps;
            lost = 0;
            stall_guard_.mark_non_cruise_event();
            const double lat = snap.lateral_offset_720;
            const double move_ang = (lat > 0.0) ? 0.0 : kPi;
            const double dur = std::clamp(0.14 + std::max(0.0, std::abs(lat) - 8.0) / 480.0, 0.16, 0.34);
            prev_frame = frame.clone();
            if (stopped() || !joy_.step_move(move_ang, 0.78, dur, /*release_after=*/true)) {
                return finish_timeout_or_err("平行偏线横移回线推杆失败");
            }
            if (hooks_ != nullptr) {
                const auto hr = hooks_->on_recovery_step(lat > 0.0 ? 1 : -1);
                if (hr.decision == HookDecision::Complete) return finish_ok(hr.reason);
                if (hr.decision == HookDecision::Abort) return finish_err(hr.reason);
            }
            wait(0.08);
            continue;
        }
        if ((moved || allow_startup_reacquire) && !block_station_reacquire && !mask_view.empty() &&
            offtrack_steps < kMaxOfftrackReacquireSteps) {
            const int pref = hooks_ ? hooks_->preferred_turn_sign() : 0;
            if (const auto re = check_offtrack_reacquire(
                    mask_view, route.feet, scale_, heading_, pref, ctx_.mapper);
                re.has_value() && re->found &&
                (allow_startup_reacquire || !re->at_dead_end) &&
                (allow_startup_reacquire || std::abs(wrap_angle(re->angle - heading_)) <= 2.35)) {
                state_ = WhiteLineNavState::Recover;
                ++offtrack_steps;
                lost = 0;
                stall_guard_.mark_non_cruise_event();
                prev_frame = frame.clone();
                if (stopped() || !joy_.step_move(re->angle, 0.78, 0.22, /*release_after=*/true)) {
                    return finish_timeout_or_err("脱线拉回推杆失败");
                }
                if (hooks_ != nullptr) {
                    const auto hr = hooks_->on_recovery_step(re->side_sign);
                    if (hr.decision == HookDecision::Complete) return finish_ok(hr.reason);
                    if (hr.decision == HookDecision::Abort) return finish_err(hr.reason);
                }
                wait(0.08);
                continue;
            }
        }

        if ((moved || allow_startup_reacquire) && !block_station_reacquire && !mask_view.empty() &&
            guide_back_steps < kMaxGuideBackSteps) {
            if (const auto gb = guide_back_to_line(
                    frame.view(), *ctx_.mapper, route, heading_, "white_line", {},
                    cfg_.server_minute, cfg_.sunrise, cfg_.sunset, mask_view);
                gb.has_value() && gb->found &&
                (allow_startup_reacquire || std::abs(wrap_angle(gb->angle - heading_)) <= 2.35)) {
                state_ = WhiteLineNavState::Recover;
                ++guide_back_steps;
                lost = 0;
                stall_guard_.mark_non_cruise_event();
                prev_frame = frame.clone();
                if (!advance_step_or_cruise(gb->synthetic, /*force_step=*/true)) {
                    return finish_timeout_or_err("回线引导推杆失败");
                }
                if (hooks_ != nullptr) {
                    const auto hr = hooks_->on_recovery_step(0);
                    if (hr.decision == HookDecision::Complete) return finish_ok(hr.reason);
                    if (hr.decision == HookDecision::Abort) return finish_err(hr.reason);
                }
                wait(0.08);
                continue;
            }
        }

        // 状态 3b：冲过拐角顶点回退（仅当纯丢线且正前/左右均无线、但身后/下方仍有白线时，轻退回踩白线）
        if (moved && live_runtime && route.status == RouteStatus::Lost &&
            snap.up_px < 12 && snap.left_px < 12 && snap.right_px < 12 &&
            overshoot_back_steps < 5 && !mask_view.empty()) {
            const int pref = hooks_ ? hooks_->preferred_turn_sign() : 0;
            const auto re_any = check_offtrack_reacquire(
                mask_view, route.feet, scale_, heading_, pref, ctx_.mapper);
            const bool line_behind = (snap.down_px >= 12) || (re_any.has_value() && re_any->found);
            if (line_behind) {
                state_ = WhiteLineNavState::Recover;
                ++overshoot_back_steps;
                lost = 0;
                stall_guard_.mark_non_cruise_event();
                joy_.release_all();
                const double back_ang =
                    (re_any.has_value() && re_any->found) ? re_any->angle : wrap_angle(kUpHeadingRad + kPi);
                detail::emit_info(
                    ctx_,
                    cfg_.task_label + "：疑似冲过拐角顶点，回退半步重踩白线（第 " +
                        std::to_string(overshoot_back_steps) + "/5 次）");
                prev_frame = frame.clone();
                if (stopped() || !joy_.step_move(back_ang, 0.85, 0.34, /*release_after=*/true)) {
                    return finish_timeout_or_err("回退重踩白线推杆失败");
                }
                if (hooks_ != nullptr) {
                    const auto hr = hooks_->on_recovery_step(0);
                    if (hr.decision == HookDecision::Complete) return finish_ok(hr.reason);
                    if (hr.decision == HookDecision::Abort) return finish_err(hr.reason);
                }
                wait(0.10);
                continue;
            }
        }

        // 状态 3c（#1803）：砍树后若仍偏离白线且当前帧完全看不到白线（树冠遮挡/侧偏出框），
        // 按已知进站对侧执行有界横向找回，而非仅盲目后退或直接触发 line_lost 停止。
        if (moved && route.status == RouteStatus::Lost &&
            offtrack_steps < kMaxOfftrackReacquireSteps && hooks_ != nullptr) {
            const int recovery_side = hooks_->consume_missing_line_recovery_side();
            if (recovery_side != 0) {
                state_ = WhiteLineNavState::Recover;
                ++offtrack_steps;
                lost = 0;
                stall_guard_.mark_non_cruise_event();
                joy_.release_all();
                detail::emit_info(
                    ctx_,
                    cfg_.task_label + "：丢线恢复，按砍树进站对侧提示横向找回白线（方向=" +
                        std::string(recovery_side < 0 ? "左" : "右") + "）");
                const double lat_ang = (recovery_side > 0) ? 0.0 : kPi;
                prev_frame = frame.clone();
                if (stopped() || !joy_.step_move(lat_ang, 0.78, 0.24, /*release_after=*/true)) {
                    return finish_timeout_or_err("丢线横向找回推杆失败");
                }
                const auto hr = hooks_->on_recovery_step(recovery_side);
                if (hr.decision == HookDecision::Complete) return finish_ok(hr.reason);
                if (hr.decision == HookDecision::Abort) return finish_err(hr.reason);
                wait(0.08);
                continue;
            }
        }

        // 状态 4：连续丢失去抖（至少 3 帧）
        if (++lost < 3) {
            joy_.release_all();
            wait(0.14);
            continue;
        }
        if (const auto nr = net_guard_.check_and_recover(
                ctx_, frame.view(), &joy_, /*require_visual_hint=*/false);
            !nr.ok_to_continue()) {
            return finish_err("连续丢线且网络重连失败");
        } else if (nr.recovered()) {
            PETIT_DBG_LOG(ctx_, "[WHITELINE] network_recovered steps=" + std::to_string(forward_steps_));
            prev_frame = {};
            unchanged = 0;
            lost = 0;
            stall_guard_.reset();
            if (hooks_ != nullptr) hooks_->on_network_recovered();
            continue;
        }

        // 起点若正好背对白线（前无后有），自动 180° 掉头
        if (live_runtime && !startup_flipped_180) {
            const auto custom_flip =
                hooks_ ? hooks_->on_startup_flip_180(frame.view(), snap, joy_, heading_) : std::nullopt;
            if (custom_flip.has_value()) {
                if (*custom_flip) {
                    startup_flipped_180 = true;
                    lost = 0;
                    offtrack_steps = 0;
                    guide_back_steps = 0;
                    corner_gate_.start_cooldown(now());
                    stall_guard_.mark_non_cruise_event();
                    if (cfg_.strict_vertical_align && !stopped()) {
                        if (Image post = capture(); !post.empty()) {
                            WhiteLineSnapshot post_snap = observe_snapshot(post.view(), /*line_only=*/true);
                            (void)try_fine_vertical_align(post, post_snap, /*max_iters=*/4, "起步掉头后");
                        }
                    }
                    prev_frame = {};
                    continue;
                }
            } else if (!moved && snap.down_px >= 24 && snap.up_px < cfg_.dead_end_up_max_px) {
                startup_flipped_180 = true;
                detail::emit_info(ctx_, cfg_.task_label + "：起点朝向死路，已自动掉头 180° 对齐身后白线");
                rotate_camera_180();
                lost = 0;
                offtrack_steps = 0;
                guide_back_steps = 0;
                corner_gate_.start_cooldown(now());
                prev_frame = {};
                continue;
            }
        }

        if (!moved && !mask_view.empty() && snap.up_px >= cfg_.dead_end_up_max_px) {
            // 起步对齐后正前方已检测到清晰白线（如靠近尽头折返起步），直接起步前移接入跟线态
            if (auto err = step_forward_resume(
                    frame, snap, prev_frame, lost, moved, "起步前向接入白线推杆失败")) {
                return *err;
            }
            continue;
        }

        if (!moved) {
            return finish_err(route.status == RouteStatus::Ambiguous
                                  ? "起步处白线存在分叉歧义，请微调站位后重试"
                                  : "起步未检测到脚下白线，请站在白线起点或白线上后重试");
        }

        // 状态 5：DeadEnd —— 三向硬核验真尽头（严禁正前或侧向仍有白线臂时误报完成）
        if (cfg_.allow_corner_turns && !mask_view.empty() && snap.up_px >= cfg_.dead_end_up_max_px) {
            if (auto err = step_forward_resume(frame, snap, prev_frame, lost, moved, "前向续走推杆失败")) {
                return *err;
            }
            continue;
        }
        if (cfg_.allow_corner_turns && !mask_view.empty() &&
            (snap.up_px < cfg_.up_straight_guard_px || side_arm_dominant)) {
            const int min_arm = std::max(cfg_.corner_arm_min_px, snap.up_px * 2);
            const int pref = hooks_ ? hooks_->preferred_turn_sign() : 0;
            const int turn_sign = choose_corner_turn_sign(eff_left_px, eff_right_px, min_arm, pref);
            if (turn_sign != 0 && !is_turn_blocked(turn_sign, /*check_repeat_spot=*/true)) {
                const std::string msg =
                    cfg_.task_label + "：前向终止但检测到侧向白线臂（前臂=" +
                    std::to_string(snap.up_px) + " 左臂=" + std::to_string(snap.left_px) +
                    " 右臂=" + std::to_string(snap.right_px) + "），主动转镜 " +
                    (turn_sign < 0 ? "左转 90°" : "右转 90°");
                if (auto done_st = execute_corner_turn(
                        frame, turn_sign, static_cast<double>(turn_sign) * 90.0, msg,
                        /*invoke_before_turn_hook=*/false, moved)) {
                    return *done_st;
                }
                lost = 0;
                prev_frame = {};
                continue;
            }
            const auto [side_deg, side_px] =
                find_best_arm_deg(mask_view, route.feet, scale_, kSideCompassAnglesDeg, pref);
            if (side_px >= std::max(cfg_.corner_arm_min_px * 2, 48) && std::abs(side_deg) >= 25.0) {
                const int s_sign = (side_deg >= 0.0) ? 1 : -1;
                const bool s_masked =
                    ((s_sign < 0) && ((failed_side_turn_mask_ & 1) != 0)) ||
                    ((s_sign > 0) && ((failed_side_turn_mask_ & 2) != 0));
                if (!s_masked && !is_turn_blocked(s_sign, /*check_repeat_spot=*/true)) {
                    const std::string msg =
                        cfg_.task_label + "：宽角罗盘检测到斜向拐角白线（偏角 " +
                        std::to_string(static_cast<int>(std::lround(side_deg))) +
                        "°，臂长=" + std::to_string(side_px) + "），主动转镜对齐……";
                    if (auto done_st = execute_corner_turn(
                            frame, s_sign, side_deg, msg,
                            /*invoke_before_turn_hook=*/false, moved)) {
                        return *done_st;
                    }
                    lost = 0;
                    prev_frame = {};
                    continue;
                }
            }
        }

        joy_.release_all();
        if (diag_yaw_recoveries_ >= 2) {
            return finish_err("白线大角偏斜回正连续未收敛（已前进 " + std::to_string(forward_steps_) +
                              " 步），已停止以避免误判完成");
        }
        if (route.status != RouteStatus::End) {
            return finish_err("巡线途中连续丢线（已前进 " + std::to_string(forward_steps_) +
                              " 步，状态=" + std::to_string(static_cast<int>(route.status)) +
                              "，前臂=" + std::to_string(snap.up_px) +
                              " 左臂=" + std::to_string(snap.left_px) +
                              " 右臂=" + std::to_string(snap.right_px) +
                              "），已停止以避免误判完成");
        }

        state_ = WhiteLineNavState::DeadEnd;
        if (hooks_ != nullptr) {
            const auto hr = hooks_->on_dead_end(uturns_, frame, heading_, joy_);
            if (hr.decision == HookDecision::Complete) return finish_ok(hr.reason);
            if (hr.decision == HookDecision::Abort) return finish_err(hr.reason);
            if (hr.decision == HookDecision::SkipStep) {
                lost = 0;
                offtrack_steps = 0;
                guide_back_steps = 0;
                prev_frame = {};
                continue;
            }
        }

        if (cfg_.dead_end_mode == "stop" || (cfg_.dead_end_mode == "uturn" && uturn_done)) {
            return finish_ok("已到达白线尽头");
        }

        uturn_done = true;
        detail::emit_info(ctx_, cfg_.task_label + "：到达白线尽头，执行 180° 水平转镜掉头继续……");
        rotate_camera_180();
        lost = 0;
        offtrack_steps = 0;
        guide_back_steps = 0;
        corner_gate_.start_cooldown(now());
        prev_frame = {};
    }

    if (!ctx_.should_stop() && now() >= deadline_) {
        return cfg_.complete_on_timeout ? finish_ok("已达自定义最长时长")
                                        : finish_err("运行时间已到");
    }
    return finish_err("任务已外部停止或超时");
}

} // namespace petit::nav
