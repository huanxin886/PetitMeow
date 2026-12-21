#include "white_line_internal.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <deque>
#include <vector>

#include "../task_internal.hpp"
#include "petit/exploration_vision.hpp"
#include "petit/network_recovery.hpp"
#include "petit/pitch_control.hpp"
#include "petit/task_recovery.hpp"

namespace petit::nav {

using namespace wl_detail;

WhiteLineRunStats WhiteLineNavigator::run() {
    const bool live_runtime = (ctx_.resolver != nullptr || ctx_.coastal_ai != nullptr);
    if (cfg_.auto_lock_pitch && live_runtime && !stopped()) {
        (void)lock_top_down_pitch(ctx_, joy_, 5);
        if (!stopped()) {
            detail::emit_info(ctx_, cfg_.task_label + "：开局已自动压至俯视角");
            wait(0.15);
        }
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
    int last_corner_turn_sign = 0;
    double last_corner_turn_s = -1e9;
    int last_corner_turn_step = -999;
    int post_turn_forward_steps = 0;
    double last_auto_jump_s = -1e9;
    double corner_cooldown_until_s = -1e9;

    while (!stopped()) {
        if (now() >= deadline_) {
            return finish_ok("已达最长运行时长");
        }
        if (cfg_.max_steps > 0 && forward_steps_ >= cfg_.max_steps) {
            return finish_ok("已达最大前进步数上限");
        }

        Image frame = capture();
        if (frame.empty()) {
            return finish_err("截图失败或显示区域已改变");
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
            prev_frame = {};
            unchanged = 0;
            lost = 0;
            stall_guard_.reset();
            continue;
        }

        // 画面冻结检测（仅连续完全无变化时触发，不误判慢走）
        if (!prev_frame.empty()) {
            if (!route_frame_changed(prev_frame.view(), frame.view())) {
                if (++unchanged >= kMaxUnchangedFrames) {
                    const auto nr = net_guard_.check_and_recover(
                        ctx_, frame.view(), &joy_, /*require_visual_hint=*/false);
                    if (!nr.ok_to_continue()) return finish_err("画面冻结且重连失败");
                    if (nr.recovered()) {
                        prev_frame = {};
                        unchanged = 0;
                        lost = 0;
                        stall_guard_.reset();
                        continue;
                    }
                    return finish_err("移动后无法确认画面更新，已停止推杆");
                }
                wait(0.12);
                continue;
            }
            unchanged = 0;
        }

        auto snap = observe_snapshot(frame.view());
        const auto& route = snap.route;

        // 状态 0：AlignStart —— 起步自动对齐白线朝正上方 (-PI/2)，采用 12 扇区罗盘一次对正任意角度
        if (!moved && live_runtime && !startup_aligned &&
            (route.status == RouteStatus::Lost || route.status == RouteStatus::End ||
             (route.status == RouteStatus::Follow && std::abs(snap.heading_err_deg) >= 38.0))) {
            state_ = WhiteLineNavState::AlignStart;
            startup_aligned = true;
            const int pref = hooks_ ? hooks_->preferred_turn_sign() : 0;
            const ImageView am = snap.fused_mask.empty() ? route.mask.view() : snap.fused_mask.view();
            const auto [best_deg, best_px] = find_dominant_arm_deg(am, route.feet, scale_, pref);
            if (best_px >= 12 && std::abs(best_deg) >= 25.0) {
                detail::emit_info(
                    ctx_,
                    cfg_.task_label + "：起步白线偏离正上方 " +
                        std::to_string(static_cast<int>(std::lround(best_deg))) +
                        "°，主动转镜对齐……");
                rotate_camera_to_vertical(best_deg);
                prev_frame = {};
                continue;
            }
        }

        // 起步首次跟线成功回调（例如采花起点先采一次 / 砍树确认持斧）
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
            if (hr.decision == HookDecision::PauseAndAct) {
                joy_.release_all();
                ++pause_actions_;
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

            const bool in_corner_guard =
                ((post_turn_forward_steps > 0) || (now() < corner_cooldown_until_s)) &&
                snap.up_px >= 16;
            const int pref = hooks_ ? hooks_->preferred_turn_sign() : 0;
            const int side_arm_sign =
                (!in_corner_guard && snap.up_px < cfg_.up_straight_guard_px)
                    ? choose_corner_turn_sign(snap.left_px, snap.right_px,
                                              std::max(cfg_.corner_arm_min_px, snap.up_px * 2),
                                              pref)
                    : 0;
            const bool corner_candidate =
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
                const ImageView arm_mask = snap.fused_mask.empty() ? route.mask.view() : snap.fused_mask.view();
                const int turn_px =
                    (side_arm_sign != 0)
                        ? (side_arm_sign < 0 ? snap.left_px : snap.right_px)
                        : (!arm_mask.empty()
                               ? count_arm_pixels(arm_mask, route.feet, scale_, route.heading)
                               : 0);
                const bool forward_still_straight =
                    (side_arm_sign == 0 && snap.up_px >= cfg_.up_straight_guard_px &&
                     snap.up_px * 2 >= turn_px);
                const bool bounce_blocked =
                    (last_corner_turn_sign != 0 && sign == -last_corner_turn_sign &&
                     ((now() - last_corner_turn_s) < cfg_.opposite_bounce_lock_s ||
                      (forward_steps_ - last_corner_turn_step) < 2));

                if (!forward_still_straight && !bounce_blocked) {
                    if (sign == corner_confirm_sign) {
                        ++corner_confirm_frames;
                    } else {
                        corner_confirm_sign = sign;
                        corner_confirm_frames = 1;
                    }
                    if (corner_confirm_frames >= 2) {
                        state_ = WhiteLineNavState::CornerTurn;
                        corner_confirm_frames = 0;
                        corner_confirm_sign = 0;
                        joy_.release_all();
                        if (hooks_ != nullptr && moved) {
                            const auto hr = hooks_->on_corner_before_turn(frame, heading_, joy_);
                            if (hr.decision == HookDecision::Complete) return finish_ok(hr.reason);
                            if (hr.decision == HookDecision::Abort) return finish_err(hr.reason);
                        }
                        detail::emit_info(
                            ctx_,
                            cfg_.task_label + "：检测到拐弯（偏角 " +
                                std::to_string(static_cast<int>(std::lround(turn_target_deg))) +
                                "°，前臂=" + std::to_string(snap.up_px) +
                                " 弯臂=" + std::to_string(turn_px) + "），主动转镜对齐……");
                        rotate_camera_to_vertical(turn_target_deg);
                        last_corner_turn_sign = sign;
                        last_corner_turn_s = now();
                        last_corner_turn_step = forward_steps_;
                        post_turn_forward_steps = cfg_.post_turn_exit_steps;
                        corner_cooldown_until_s = now() + cfg_.corner_cooldown_s;
                        state_ = WhiteLineNavState::CornerExit;
                        prev_frame = {};
                        continue;
                    }
                    // 首次命中拐角候选时立即松杆刹停并复检，避免持续巡航直接冲过直角顶点脱线
                    joy_.release_all();
                    wait(0.06);
                    continue;
                } else {
                    corner_confirm_frames = 0;
                    corner_confirm_sign = 0;
                }
            } else {
                corner_confirm_frames = 0;
                corner_confirm_sign = 0;
            }

            // 滑动时间窗真受阻检验（仅在持续推进期间评估）
            if (moved) {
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

            state_ = (post_turn_forward_steps > 0)
                         ? WhiteLineNavState::CornerExit
                         : WhiteLineNavState::CruiseStraight;

            // 直道摇杆严格贴近正上方（±straight_steer_clamp_deg 居中微调），绝不被单帧噪点或身后来路带偏
            LineObservation step_route = route;
            if (corner_candidate || post_turn_forward_steps > 0) {
                step_route.bend = true;
            }
            const double angle_err_deg = rad_to_deg(wrap_angle(route.angle - kUpHeadingRad));
            if (post_turn_forward_steps > 0 || std::abs(snap.heading_err_deg) > 108.0 ||
                std::abs(angle_err_deg) > cfg_.straight_steer_clamp_deg) {
                const double clamped_deg =
                    (std::abs(angle_err_deg) > 108.0)
                        ? 0.0
                        : std::clamp(angle_err_deg, -cfg_.straight_steer_clamp_deg,
                                     cfg_.straight_steer_clamp_deg);
                step_route.angle = kUpHeadingRad + clamped_deg * (kPi / 180.0);
                step_route.heading = kUpHeadingRad;
            }

            // 接近拐角/尽头（前臂明显缩短 < 240px）或业务钩子请求慢步（如接近砍树站点）时自动切换为点步减速
            const bool approaching_corner =
                (snap.up_px < 240) || (hooks_ != nullptr && hooks_->request_gentle_step());
            if (approaching_corner) {
                step_route.bend = true;
            }

            prev_frame = frame.clone();
            if (!advance_step_or_cruise(step_route, /*force_step=*/approaching_corner)) {
                return finish_err("推杆执行失败或任务已中止");
            }
            moved = true;
            overshoot_back_steps = 0;
            if (post_turn_forward_steps > 0) {
                --post_turn_forward_steps;
                heading_ = kUpHeadingRad;
            } else if (std::abs(snap.heading_err_deg) <= 60.0) {
                heading_ = route.heading;
            } else {
                heading_ = kUpHeadingRad;
            }
            ++forward_steps_;

            if (hooks_ != nullptr) {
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
            }
            continue;
        }

        // 状态 2a：转后离角 / 拐角顶点歧义脱困（正上方仍有清晰直白线 up_px >= 30）
        if (snap.up_px >= 30 &&
            (route.status == RouteStatus::Ambiguous || post_turn_forward_steps > 0 ||
             (moved && route.status == RouteStatus::End))) {
            state_ = WhiteLineNavState::CornerExit;
            lost = 0;
            offtrack_steps = 0;
            guide_back_steps = 0;
            LineObservation esc = route;
            esc.status = RouteStatus::Follow;
            esc.angle = kUpHeadingRad;
            esc.heading = kUpHeadingRad;
            esc.bend = true;
            prev_frame = frame.clone();
            if (!advance_step_or_cruise(esc, /*force_step=*/true)) {
                return finish_err("离角迈步执行失败");
            }
            moved = true;
            if (post_turn_forward_steps > 0) --post_turn_forward_steps;
            heading_ = kUpHeadingRad;
            ++forward_steps_;
            continue;
        }

        // 状态 2b：前方到头或丢失时，检查 90° 左右垂直白线臂（消除 up_px 处于 [guard, dead_end] 的死区）
        const ImageView mask_view = snap.fused_mask.empty() ? route.mask.view() : snap.fused_mask.view();
        const bool side_arm_dominant =
            std::max(snap.left_px, snap.right_px) >= std::max(cfg_.corner_arm_min_px * 3, snap.up_px * 4);
        const bool corner_guard_clear =
            (post_turn_forward_steps == 0 && now() >= corner_cooldown_until_s) || (snap.up_px < 16);
        if (!mask_view.empty() && corner_guard_clear &&
            (snap.up_px < cfg_.up_straight_guard_px || side_arm_dominant)) {
            const int min_arm = std::max(cfg_.corner_arm_min_px, snap.up_px * 2);
            const int pref = hooks_ ? hooks_->preferred_turn_sign() : 0;
            const int turn_sign = choose_corner_turn_sign(snap.left_px, snap.right_px, min_arm, pref);
            const bool bounce_blocked =
                (turn_sign != 0 && last_corner_turn_sign != 0 &&
                 turn_sign == -last_corner_turn_sign &&
                 ((now() - last_corner_turn_s) < cfg_.opposite_bounce_lock_s ||
                  (forward_steps_ - last_corner_turn_step) < 2));
            const bool repeat_spot_blocked =
                (turn_sign != 0 && last_corner_turn_sign != 0 &&
                 (forward_steps_ - last_corner_turn_step) < 1 &&
                 (now() - last_corner_turn_s) < 2.2);
            if ((bounce_blocked || repeat_spot_blocked) && snap.up_px < 24) {
                // 刚完成转弯且尚未走出新一步时，严禁原地再甩 ±90°（反向乒乓或同向连转 360°）；
                // 优先在前半平面 [-75°, +75°] 寻找真正前向白线补齐残余角度，找不到则落入下方回踩/吸线脱困。
                const auto [fwd_deg, fwd_px] =
                    find_forward_cone_arm_deg(mask_view, route.feet, scale_, 75.0, last_corner_turn_sign);
                const int fwd_sign = (fwd_deg >= 0.0) ? 1 : -1;
                if (fwd_px >= 24 && std::abs(fwd_deg) >= 15.0 &&
                    !(bounce_blocked && fwd_sign == -last_corner_turn_sign)) {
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
                state_ = WhiteLineNavState::CornerTurn;
                joy_.release_all();
                if (hooks_ != nullptr && moved) {
                    const auto hr = hooks_->on_corner_before_turn(frame, heading_, joy_);
                    if (hr.decision == HookDecision::Complete) return finish_ok(hr.reason);
                    if (hr.decision == HookDecision::Abort) return finish_err(hr.reason);
                }
                const double turn_deg = static_cast<double>(turn_sign) * 90.0;
                detail::emit_info(
                    ctx_,
                    cfg_.task_label + "：前方直角拐弯（前臂=" + std::to_string(snap.up_px) +
                        " 左臂=" + std::to_string(snap.left_px) +
                        " 右臂=" + std::to_string(snap.right_px) + "），主动转镜 " +
                        (turn_sign < 0 ? "左转 90°" : "右转 90°"));
                rotate_camera_to_vertical(turn_deg);
                last_corner_turn_sign = turn_sign;
                last_corner_turn_s = now();
                last_corner_turn_step = forward_steps_;
                post_turn_forward_steps = cfg_.post_turn_exit_steps;
                corner_cooldown_until_s = now() + cfg_.corner_cooldown_s;
                lost = 0;
                state_ = WhiteLineNavState::CornerExit;
                prev_frame = {};
                continue;
            }
        }

        // 状态 3：Recover —— 起步吸线 / 脱线拉回
        const bool allow_startup_reacquire = (!moved && live_runtime);
        if ((moved || allow_startup_reacquire) && !mask_view.empty() &&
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
                    return finish_err("脱线拉回推杆失败");
                }
                wait(0.08);
                continue;
            }
        }

        if ((moved || allow_startup_reacquire) && !mask_view.empty() &&
            guide_back_steps < kMaxGuideBackSteps) {
            if (const auto gb = guide_back_to_line(
                    frame.view(), *ctx_.mapper, route, heading_, "white_line", {},
                    -1, 420, 960, mask_view);
                gb.has_value() && gb->found &&
                (allow_startup_reacquire || std::abs(wrap_angle(gb->angle - heading_)) <= 2.35)) {
                state_ = WhiteLineNavState::Recover;
                ++guide_back_steps;
                lost = 0;
                stall_guard_.mark_non_cruise_event();
                prev_frame = frame.clone();
                if (!advance_step_or_cruise(gb->synthetic, /*force_step=*/true)) {
                    return finish_err("回线引导推杆失败");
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
                    return finish_err("回退重踩白线推杆失败");
                }
                wait(0.10);
                continue;
            }
        }

        // 状态 4：连续丢失去抖（至少 3 帧）
        if (++lost < 3) {
            joy_.release_all();
            wait(0.14);
            continue;
        }

        // 起点若正好背对白线（前无后有），自动 180° 掉头
        if (!moved && live_runtime && !startup_flipped_180 && snap.down_px >= 24 &&
            snap.up_px < cfg_.dead_end_up_max_px) {
            startup_flipped_180 = true;
            detail::emit_info(ctx_, cfg_.task_label + "：起点朝向死路，已自动掉头 180° 对齐身后白线");
            rotate_camera_180();
            lost = 0;
            offtrack_steps = 0;
            guide_back_steps = 0;
            corner_cooldown_until_s = now() + cfg_.corner_cooldown_s;
            prev_frame = {};
            continue;
        }

        if (!moved && !mask_view.empty() && snap.up_px >= cfg_.dead_end_up_max_px) {
            // 起步对齐后正前方已检测到清晰白线（如靠近尽头折返起步），直接起步前移接入跟线态
            lost = 0;
            LineObservation fwd = route;
            fwd.status = RouteStatus::Follow;
            fwd.angle = kUpHeadingRad;
            fwd.heading = kUpHeadingRad;
            fwd.bend = true;
            prev_frame = frame.clone();
            if (!advance_step_or_cruise(fwd, /*force_step=*/true)) {
                return finish_err("起步前向接入白线推杆失败");
            }
            moved = true;
            heading_ = kUpHeadingRad;
            ++forward_steps_;
            continue;
        }

        if (!moved) {
            return finish_err(route.status == RouteStatus::Ambiguous
                                  ? "起步处白线存在分叉歧义，请微调站位后重试"
                                  : "起步未检测到脚下白线，请站在白线起点或白线上后重试");
        }

        // 状态 5：DeadEnd —— 三向硬核验真尽头（严禁正前或侧向仍有白线臂时误报完成）
        if (!mask_view.empty() && snap.up_px >= cfg_.dead_end_up_max_px) {
            lost = 0;
            LineObservation fwd = route;
            fwd.status = RouteStatus::Follow;
            fwd.angle = kUpHeadingRad;
            fwd.heading = kUpHeadingRad;
            fwd.bend = true;
            prev_frame = frame.clone();
            if (!advance_step_or_cruise(fwd, /*force_step=*/true)) {
                return finish_err("前向续走推杆失败");
            }
            heading_ = kUpHeadingRad;
            ++forward_steps_;
            continue;
        }
        if (!mask_view.empty() && (snap.up_px < cfg_.up_straight_guard_px || side_arm_dominant)) {
            const int min_arm = std::max(cfg_.corner_arm_min_px, snap.up_px * 2);
            const int pref = hooks_ ? hooks_->preferred_turn_sign() : 0;
            auto is_state5_turn_blocked = [&](int sign) -> bool {
                if (sign == 0 || last_corner_turn_sign == 0) return false;
                const bool bounce_blocked =
                    (sign == -last_corner_turn_sign) &&
                    ((now() - last_corner_turn_s) < cfg_.opposite_bounce_lock_s ||
                     (forward_steps_ - last_corner_turn_step) < 2);
                const bool repeat_spot_blocked =
                    ((forward_steps_ - last_corner_turn_step) < 1) &&
                    ((now() - last_corner_turn_s) < 2.2);
                return bounce_blocked || repeat_spot_blocked;
            };
            const int turn_sign = choose_corner_turn_sign(snap.left_px, snap.right_px, min_arm, pref);
            if (turn_sign != 0 && !is_state5_turn_blocked(turn_sign)) {
                state_ = WhiteLineNavState::CornerTurn;
                joy_.release_all();
                detail::emit_info(
                    ctx_,
                    cfg_.task_label + "：前向终止但检测到侧向白线臂（前臂=" +
                        std::to_string(snap.up_px) + " 左臂=" + std::to_string(snap.left_px) +
                        " 右臂=" + std::to_string(snap.right_px) + "），主动转镜 " +
                        (turn_sign < 0 ? "左转 90°" : "右转 90°"));
                rotate_camera_to_vertical(static_cast<double>(turn_sign) * 90.0);
                last_corner_turn_sign = turn_sign;
                last_corner_turn_s = now();
                last_corner_turn_step = forward_steps_;
                post_turn_forward_steps = cfg_.post_turn_exit_steps;
                corner_cooldown_until_s = now() + cfg_.corner_cooldown_s;
                lost = 0;
                state_ = WhiteLineNavState::CornerExit;
                prev_frame = {};
                continue;
            }
            const auto [side_deg, side_px] =
                find_side_compass_arm_deg(mask_view, route.feet, scale_, pref);
            if (side_px >= std::max(cfg_.corner_arm_min_px * 2, 48) && std::abs(side_deg) >= 25.0) {
                const int s_sign = (side_deg >= 0.0) ? 1 : -1;
                if (!is_state5_turn_blocked(s_sign)) {
                    state_ = WhiteLineNavState::CornerTurn;
                    joy_.release_all();
                    detail::emit_info(
                        ctx_,
                        cfg_.task_label + "：宽角罗盘检测到斜向拐角白线（偏角 " +
                            std::to_string(static_cast<int>(std::lround(side_deg))) +
                            "°，臂长=" + std::to_string(side_px) + "），主动转镜对齐……");
                    rotate_camera_to_vertical(side_deg);
                    last_corner_turn_sign = s_sign;
                    last_corner_turn_s = now();
                    last_corner_turn_step = forward_steps_;
                    post_turn_forward_steps = cfg_.post_turn_exit_steps;
                    corner_cooldown_until_s = now() + cfg_.corner_cooldown_s;
                    lost = 0;
                    state_ = WhiteLineNavState::CornerExit;
                    prev_frame = {};
                    continue;
                }
            }
        }

        joy_.release_all();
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
        corner_cooldown_until_s = now() + cfg_.corner_cooldown_s;
        prev_frame = {};
    }

    return finish_err("任务已外部停止或超时");
}

} // namespace petit::nav
