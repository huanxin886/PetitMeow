#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <exception>
#include <optional>
#include <string>
#include <string_view>

#include "petit/harvest_toast_ocr.hpp"
#include "petit/nav/nav_session.hpp"
#include "petit/network_recovery.hpp"
#include "petit/perception/frame_perception.hpp"
#include "petit/services/tool_service.hpp"
#include "petit/tasks_v2.hpp"
#include "petit/virtual_joystick.hpp"
#include "../task_internal.hpp"

namespace petit::explore {

// 与 VirtualJoystick::push 无障碍单指短步 swipe(260ms) 对齐。
inline constexpr double kAccessibilityPushDtS = 0.26;

// 统一探索域网络断线/顶号守卫：0=正常，1=已自动重连恢复，-1=致命止损或已停止。
template <typename ResultT>
inline int check_network_result(TaskContext& ctx,
                                NetworkReconnectGuard& guard,
                                const ImageView& fv,
                                ResultT& res,
                                VirtualJoystick* joy = nullptr,
                                bool throttled = true,
                                bool require_visual_hint = true) {
    const auto nr = throttled
                        ? guard.check_throttled(ctx, fv, joy, 2.0, require_visual_hint, 8.0)
                        : guard.check_and_recover(ctx, fv, joy, require_visual_hint);
    if (nr.outcome == NetworkRecoveryOutcome::Ok) return 0;
    if (nr.recovered()) return 1;
    res.ok = false;
    res.error_code = nr.error_code;
    if (nr.is_fatal()) {
        res.interrupt_reason = "network_fatal";
    }
    res.message = nr.error_code.empty() ? nr.message : ("[" + nr.error_code + "] " + nr.message);
    return -1;
}

// 统一导航会话与虚拟摇杆 RAII 退出守卫：析构必松杆并发布 idle 状态，杜绝空 catch 吞异常。
struct NavSessionExitGuard {
    TaskContext& ctx_ref;
    nav::NavSession& nav_ref;
    std::optional<VirtualJoystick>& joy_ref;
    std::string_view tag;

    ~NavSessionExitGuard() noexcept {
        if (joy_ref.has_value()) joy_ref->release_all();
        if (nav_ref.active()) {
            try {
                nav_ref.publish_state("idle", std::nullopt, {}, true);
            } catch (const std::exception& e) {
                detail::emit_warn(ctx_ref, std::string(tag) + "退出发布导航状态异常: " + e.what());
            } catch (...) {
                detail::emit_warn(ctx_ref, std::string(tag) + "退出发布导航状态发生未知异常");
            }
        }
    }
};

// 统一 NavSession 运动/偏航帧间追踪器（由 coastal_pickup 与 auto_navigate 共享，消除重复状态机）。
class NavMotionTracker {
public:
    explicit NavMotionTracker(nav::NavSession* session, double start_t)
        : session_(session), last_t_(start_t) {}

    [[nodiscard]] bool active() const noexcept { return session_ != nullptr && session_->active(); }
    [[nodiscard]] Image& prev_frame() noexcept { return prev_frame_; }

    void add_cam_dx(double dx) noexcept {
        if (active()) pending_cam_dx_ += dx;
    }

    void flush_pending_yaw() {
        if (active() && pending_cam_dx_ != 0.0) {
            nav::record_cam_drag_yaw(*session_, pending_cam_dx_);
            pending_cam_dx_ = 0.0;
        }
    }

    void reset(double now_s) {
        flush_pending_yaw();
        prev_frame_ = {};
        was_moving_ = false;
        was_pulse_ = false;
        was_sprinting_ = false;
        last_t_ = now_s;
    }

    void clear_after_recovery(double now_s) {
        was_moving_ = false;
        was_pulse_ = false;
        was_sprinting_ = false;
        last_t_ = now_s;
    }

    void flush_pending_motion(double now_s) {
        if (!active()) return;
        if (was_moving_) {
            const double dt_s = was_pulse_ ? kAccessibilityPushDtS : std::clamp(now_s - last_t_, 0.0, 2.0);
            if (dt_s > 0.0) {
                const Image empty;
                nav::MotionCommand cmd{};
                cmd.dt_s = dt_s;
                cmd.moving = true;
                cmd.sprinting = was_sprinting_;
                cmd.move_rel_deg = nav::stick_angle_to_rel_deg(move_angle_);
                cmd.move_magnitude = move_mag_;
                cmd.camera_dx_px = pending_cam_dx_;
                pending_cam_dx_ = 0.0;
                (void)session_->record_motion(empty, empty, cmd);
            }
            was_moving_ = false;
            was_pulse_ = false;
            was_sprinting_ = false;
        }
        flush_pending_yaw();
        prev_frame_ = {};
    }

    // 每拍抓帧后调用：融合上一拍行走位移与视觉里程计。
    void on_frame_captured(const Image& cur_frame, double now_s) {
        if (!active()) return;
        if (was_moving_) {
            const double dt_s = was_pulse_ ? kAccessibilityPushDtS : std::clamp(now_s - last_t_, 0.0, 2.0);
            if (dt_s > 0.0) {
                nav::MotionCommand cmd{};
                cmd.dt_s = dt_s;
                cmd.moving = true;
                cmd.sprinting = was_sprinting_;
                cmd.move_rel_deg = nav::stick_angle_to_rel_deg(move_angle_);
                cmd.move_magnitude = move_mag_;
                cmd.camera_dx_px = pending_cam_dx_;
                pending_cam_dx_ = 0.0;
                (void)session_->record_motion(prev_frame_, cur_frame, cmd);
            } else {
                flush_pending_yaw();
                session_->poll_overrides();
            }
            was_moving_ = false;
            was_pulse_ = false;
            was_sprinting_ = false;
        } else {
            flush_pending_yaw();
            session_->poll_overrides();
        }
        prev_frame_ = {};
        last_t_ = now_s;
    }

    // 无障碍单指脉冲被中断前立即落账。
    void flush_accessibility_pulse(bool is_multitouch,
                                   bool commanded_walk,
                                   double walk_angle,
                                   double walk_mag,
                                   bool sprinting = false) {
        if (!active()) return;
        flush_pending_yaw();
        if (!is_multitouch && commanded_walk) {
            const Image empty;
            nav::MotionCommand pcmd{};
            pcmd.dt_s = kAccessibilityPushDtS;
            pcmd.moving = true;
            pcmd.sprinting = sprinting;
            pcmd.move_rel_deg = nav::stick_angle_to_rel_deg(walk_angle);
            pcmd.move_magnitude = walk_mag;
            (void)session_->record_motion(empty, empty, pcmd);
        }
    }

    void update_after_tick(const VirtualJoystick& stick,
                           bool did_discrete_step,
                           bool commanded_walk,
                           double walk_angle,
                           double walk_mag,
                           Image&& cur_frame,
                           double now_s,
                           bool sprinting = false) {
        if (!active()) return;
        const bool moving_now = stick.is_multitouch() ? stick.is_moving() : commanded_walk;
        if (did_discrete_step || !moving_now) {
            reset(now_s);
            return;
        }
        was_moving_ = true;
        was_pulse_ = !stick.is_multitouch();
        was_sprinting_ = sprinting;
        move_angle_ = stick.is_multitouch() ? stick.current_angle_rad() : walk_angle;
        move_mag_ = stick.is_multitouch() ? stick.current_magnitude() : walk_mag;
        prev_frame_ = std::move(cur_frame);
        last_t_ = now_s;
    }

    void set_moving_from_stick(const VirtualJoystick& stick, double now_s) {
        if (!active()) return;
        prev_frame_ = {};
        was_moving_ = stick.is_multitouch() && stick.is_moving();
        was_pulse_ = false;
        was_sprinting_ = false;
        move_angle_ = stick.current_angle_rad();
        move_mag_ = stick.current_magnitude();
        last_t_ = now_s;
    }

private:
    nav::NavSession* session_ = nullptr;
    Image prev_frame_;
    double last_t_ = 0.0;
    bool was_moving_ = false;
    bool was_pulse_ = false;
    bool was_sprinting_ = false;
    double move_angle_ = -VirtualJoystick::kPi * 0.5;
    double move_mag_ = 0.0;
    double pending_cam_dx_ = 0.0;
};

// 长按捕虫/赶海钳释放后校验捕获反馈（奖励弹窗/捕获提示）或原位置黄标消失，防空挥与停控误计数。
inline bool has_yellow_catch_feedback_ocr(TaskContext& ctx, const ImageView& fv) {
    if (!ctx.ocr || !ctx.mapper || fv.empty()) return false;
    const auto prompt_hits = detail::ocr_roi(ctx, fv, ctx.mapper->roi("reward_prompt"));
    const auto title_hits = detail::ocr_roi(ctx, fv, ctx.mapper->roi("reward_title"));
    if (ClaimVision::is_reward_popup_prompt(prompt_hits) || ClaimVision::is_reward_popup_title(title_hits)) {
        return true;
    }
    const auto toast_hits = detail::ocr_roi(ctx, fv, ctx.mapper->roi("center_toast"));
    return detail::find_ocr_any(toast_hits, {"获得", "捕获", "新收录", "新图鉴", "已存入"}).has_value();
}

inline bool confirm_yellow_catch_after_hold(TaskContext& ctx,
                                            services::ToolService& tool_svc,
                                            const services::ServiceContext& sctx,
                                            std::uint64_t& frame_seq,
                                            services::ToolKind kind,
                                            const Point& pre_center,
                                            bool* out_capture_failed,
                                            Image* out_last_frame = nullptr) {
    if (out_capture_failed) *out_capture_failed = false;
    if (!ctx.frames || !ctx.clock || !ctx.mapper || ctx.should_stop()) return false;
    const double s = std::max(0.25, ctx.mapper->scale());
    const double same_target_tol = 80.0 * s;
    for (int poll = 0; poll < 2 && !ctx.should_stop(); ++poll) {
        ctx.clock->sleep_s(0.15);
        if (ctx.should_stop()) return false;
        auto post_cap = ctx.frames->capture();
        if (!post_cap.ok() || post_cap.value.empty()) {
            if (out_capture_failed) *out_capture_failed = true;
            return false;
        }
        const ImageView pfv = post_cap.value.view();
        if (out_last_frame != nullptr) {
            *out_last_frame = post_cap.value.clone();
        }
        if (ctx.dialogue != nullptr) {
            if (const auto dhit = ctx.dialogue->detect(pfv, *ctx.mapper);
                dhit.has_value() && dhit->kind != DialogueKind::Choice) {
                return true;
            }
        }
        if (has_yellow_catch_feedback_ocr(ctx, pfv)) return true;
        perception::FramePerception post_fp;
        post_fp.reset_for_frame(pfv, ++frame_seq);
        const auto post_hit = tool_svc.detect_yellow_catch(sctx, post_fp, kind);
        if (!post_hit.has_value()) return true;
        const double dist = std::hypot(static_cast<double>(post_hit->center.x - pre_center.x),
                                       static_cast<double>(post_hit->center.y - pre_center.y));
        if (dist > same_target_tol) return true;
    }
    return false;
}

struct YellowCatchExecOutcome {
    bool confirmed = false;
    bool capture_failed = false;
    std::optional<HarvestObservation> observation;
};

// 统一执行捕虫/赶海钳长按捕获 + 领后视觉/OCR 双重确认 + 钓鱼同款生物卡片 OCR/背包模型兜底结算 + 日志与收获上报。
inline YellowCatchExecOutcome execute_yellow_catch_hold(TaskContext& ctx,
                                                        services::ToolService& tool_svc,
                                                        const services::ServiceContext& sctx,
                                                        std::uint64_t& frame_seq,
                                                        bool is_bug,
                                                        const Point& icon_center,
                                                        std::string_view label,
                                                        std::string_view source_tag,
                                                        int& counter,
                                                        double& out_last_t,
                                                        bool warn_on_unconfirmed = false,
                                                        const ImageView& pre_frame = {}) {
    YellowCatchExecOutcome out{};
    Image pre_toast_crop;
    double pre_toast_score = 0.0;
    if (!pre_frame.empty() && ctx.mapper != nullptr) {
        pre_toast_score = HarvestToastOcr::score_left_toast_visual(pre_frame, *ctx.mapper, 411.0);
        if (pre_toast_score > 0.0) {
            const Rect droi = HarvestToastOcr::toast_diff_roi(*ctx.mapper)
                                  .clamped(pre_frame.width(), pre_frame.height());
            if (!droi.empty()) {
                pre_toast_crop = Image(pre_frame.subview(droi).width(), pre_frame.subview(droi).height(),
                                       pre_frame.channels());
                for (int y = 0; y < droi.h; ++y) {
                    const std::uint8_t* src = pre_frame.row(droi.y + y) +
                                              static_cast<std::size_t>(droi.x) * static_cast<std::size_t>(pre_frame.channels());
                    std::uint8_t* dst = pre_toast_crop.row(y);
                    std::copy_n(src, static_cast<std::size_t>(droi.w) * static_cast<std::size_t>(pre_frame.channels()), dst);
                }
            }
        }
    }

    const Point act_pt = ctx.mapper->point("cast_button");
    const bool hold_ok = detail::hold_click_action(ctx, act_pt, 0.42);
    out_last_t = ctx.clock->now_s();
    if (!hold_ok || ctx.should_stop()) return out;

    const services::ToolKind kind = is_bug ? services::ToolKind::BugNet : services::ToolKind::Tongs;
    Image post_frame;
    out.confirmed = confirm_yellow_catch_after_hold(
        ctx, tool_svc, sctx, frame_seq, kind, icon_center, &out.capture_failed, &post_frame);
    if (out.capture_failed) return out;
    if (out.confirmed && !ctx.should_stop()) {
        CatchCardSettleOptions sopts{};
        sopts.kind_hint = is_bug ? "insect" : "shore";
        sopts.session_id = source_tag;
        sopts.max_wait_s = 1.35;
        sopts.poll_interval_s = 0.15;
        sopts.pre_toast_crop = pre_toast_crop.view();
        sopts.pre_toast_score = pre_toast_score;
        const CatchCardSettleResult settled = HarvestToastOcr::settle_catch_event(ctx, post_frame.view(), sopts);
        out.observation = settled.observation;
        ++counter;
        if (out.observation.has_value() && (out.observation->matched || !out.observation->raw_text.empty())) {
            const std::string display = HarvestToastOcr::format_catch_display_name(out.observation);
            detail::emit_ok(ctx, std::string(label) + "长按捕获 +1：" + display + "（图标 " +
                                     std::to_string(icon_center.x) + "," + std::to_string(icon_center.y) +
                                     "，累计 " + std::to_string(counter) + "）");
        } else {
            detail::emit_ok(ctx, std::string(label) + "长按捕获 +1（图标 " + std::to_string(icon_center.x) + "," +
                                     std::to_string(icon_center.y) + "，累计 " + std::to_string(counter) + "）");
        }
    } else if (warn_on_unconfirmed && !ctx.should_stop()) {
        detail::emit_warn(ctx, std::string(label) + "长按后未观察到黄标消失或捕获反馈，未计入成功");
    }
    return out;
}

} // namespace petit::explore
