#include "petit/tasks_v2.hpp"
#include "task_internal.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "petit/coastal_contour.hpp"
#include "petit/json_lite.hpp"
#include "petit/nav/nav_session.hpp"
#include "petit/task_recovery.hpp"
#include "petit/virtual_joystick.hpp"
#include "petit/water_vision.hpp"

namespace petit {

namespace {

// 与 VirtualJoystick::push 无障碍单指短步 swipe(260ms) 对齐。
constexpr double kAccessibilityPushDtS = 0.26;

enum class CastReelOutcome {
    Caught,
    Miss,
    StaminaExhausted,
    Stopped,
    CaptureFailed,
};

enum class GuardWalkStatus {
    Done,
    Ocean,
    OceanLost,
    Stalled,
    Pier,
    Stopped,
};

struct NavMotionTracker {
    nav::NavSession* nav = nullptr;
    Image prev_frame;
    double last_t = 0.0;
    bool was_moving = false;
    bool was_pulse = false;
    double move_angle = -VirtualJoystick::kPi * 0.5;
    double move_mag = 0.0;
    double pending_cam_dx = 0.0;
    int recovery_stalls = 0;
    double recovery_cooldown_until = -1e9;
    std::int64_t override_rev = 0;
    bool prev_out_of_zone = false;

    void init(nav::NavSession& session, double start_t) {
        nav = &session;
        last_t = start_t;
        override_rev = session.active() ? session.overrides().revision : 0;
    }

    void flush_yaw() {
        if (nav && nav->active() && pending_cam_dx != 0.0) {
            nav::record_cam_drag_yaw(*nav, pending_cam_dx);
            pending_cam_dx = 0.0;
        }
    }

    void reset(double now_s) {
        flush_yaw();
        prev_frame = {};
        was_moving = false;
        was_pulse = false;
        last_t = now_s;
    }

    void begin_tick(const Image& cur_frame, double now_s) {
        if (!nav || !nav->active()) return;
        if (was_moving) {
            const double dt_s = was_pulse ? kAccessibilityPushDtS : std::clamp(now_s - last_t, 0.0, 2.0);
            if (dt_s > 0.0) {
                nav::MotionCommand cmd{};
                cmd.dt_s = dt_s;
                cmd.moving = true;
                cmd.move_rel_deg = nav::stick_angle_to_rel_deg(move_angle);
                cmd.move_magnitude = move_mag;
                cmd.camera_dx_px = pending_cam_dx;
                pending_cam_dx = 0.0;
                (void)nav->record_motion(prev_frame, cur_frame, cmd);
            } else {
                flush_yaw();
                nav->poll_overrides();
            }
            was_moving = false;
            was_pulse = false;
        } else {
            flush_yaw();
            nav->poll_overrides();
        }
        prev_frame = {};
        if (nav->overrides().revision != override_rev) {
            override_rev = nav->overrides().revision;
            recovery_cooldown_until = -1e9;
            recovery_stalls = 0;
        }
        last_t = now_s;
    }

    void end_tick(const VirtualJoystick& stick,
                  bool discrete_step,
                  bool commanded_walk,
                  double walk_angle,
                  double walk_mag,
                  Image&& cur_frame,
                  double now_s) {
        if (!nav || !nav->active()) return;
        const bool moving_now = stick.is_multitouch() ? stick.is_moving() : commanded_walk;
        if (discrete_step || !moving_now) {
            reset(now_s);
            return;
        }
        was_moving = true;
        was_pulse = !stick.is_multitouch();
        move_angle = stick.is_multitouch() ? stick.current_angle_rad() : walk_angle;
        move_mag = stick.is_multitouch() ? stick.current_magnitude() : walk_mag;
        prev_frame = std::move(cur_frame);
        last_t = now_s;
    }

    void flush_final(double now_s) {
        if (!nav || !nav->active()) return;
        if (was_moving) {
            const double dt_s = was_pulse ? kAccessibilityPushDtS : std::clamp(now_s - last_t, 0.0, 2.0);
            if (dt_s > 0.0) {
                const Image empty;
                nav::MotionCommand cmd{};
                cmd.dt_s = dt_s;
                cmd.moving = true;
                cmd.move_rel_deg = nav::stick_angle_to_rel_deg(move_angle);
                cmd.move_magnitude = move_mag;
                cmd.camera_dx_px = pending_cam_dx;
                pending_cam_dx = 0.0;
                (void)nav->record_motion(empty, empty, cmd);
            }
            was_moving = false;
            was_pulse = false;
        }
        flush_yaw();
        prev_frame = {};
    }
};

// 在背海陆地低纹理区估计 1/8 尺度 2D 视觉平移 (dx, dy)（±6 小像素 SAD，耗时 <0.05ms，零外部依赖）。
std::pair<double, double> estimate_inland_shift_720(const ImageView& prev_bgr,
                                                    const ImageView& cur_bgr,
                                                    OceanSide side) {
    if (prev_bgr.empty() || cur_bgr.empty() || prev_bgr.width() != cur_bgr.width() ||
        prev_bgr.height() != cur_bgr.height() || prev_bgr.channels() < 3 || cur_bgr.channels() < 3) {
        return {0.0, 0.0};
    }
    constexpr int kW = 160;
    constexpr int kH = 90;
    const int src_w = prev_bgr.width();
    const int src_h = prev_bgr.height();
    auto sample_gray = [&](const ImageView& src, std::vector<std::uint8_t>& dst) {
        dst.resize(static_cast<std::size_t>(kW * kH));
        for (int y = 0; y < kH; ++y) {
            const int sy = std::clamp((y * src_h) / kH, 0, src_h - 1);
            const std::uint8_t* row = src.row(sy);
            for (int x = 0; x < kW; ++x) {
                const int sx = std::clamp((x * src_w) / kW, 0, src_w - 1);
                const std::uint8_t* p = row + sx * src.channels();
                dst[static_cast<std::size_t>(y * kW + x)] =
                    static_cast<std::uint8_t>((p[0] * 29 + p[1] * 150 + p[2] * 77) >> 8);
            }
        }
    };
    std::vector<std::uint8_t> gp, gc;
    sample_gray(prev_bgr, gp);
    sample_gray(cur_bgr, gc);

    const int x0 = (side == OceanSide::Left) ? 88 : 16;
    const int x1 = (side == OceanSide::Left) ? 144 : 72;
    const int y0 = 20;
    const int y1 = 70;
    constexpr int kR = 6;

    double best_sad = 1e18;
    int best_dx = 0;
    int best_dy = 0;
    for (int dy = -kR; dy <= kR; ++dy) {
        for (int dx = -kR; dx <= kR; ++dx) {
            double sad = 0.0;
            for (int y = y0; y < y1; y += 2) {
                const std::uint8_t* rp = gp.data() + static_cast<std::size_t>(y * kW);
                const std::uint8_t* rc = gc.data() + static_cast<std::size_t>((y + dy) * kW);
                for (int x = x0; x < x1; x += 2) {
                    sad += std::abs(static_cast<int>(rc[x + dx]) - static_cast<int>(rp[x]));
                }
            }
            if (sad < best_sad) {
                best_sad = sad;
                best_dx = dx;
                best_dy = dy;
            }
        }
    }
    // 160x90 -> 1280x720 缩放倍率 8.0。
    return {static_cast<double>(best_dx) * 8.0, static_cast<double>(best_dy) * 8.0};
}

void append_radiant_summary(PatrolFishingResult& res) {
    res.summary = format_harvest_summary(res.harvest_counts, res.total_catches);
    if (res.radiant_catches > 0) {
        if (!res.summary.empty()) res.summary += "｜";
        res.summary += "【焕彩】×" + std::to_string(res.radiant_catches);
    }
    if (res.footprints_claimed > 0) {
        if (!res.summary.empty()) res.summary += "｜";
        res.summary += "顺手领足迹 " + std::to_string(res.footprints_claimed) + " 项";
    }
}

bool has_no_stamina_toast(TaskContext& ctx, const ImageView& fv, bool allow_ocr = true) {
    if (ctx.food != nullptr && ctx.food->inspect(fv, *ctx.mapper).low_stamina_toast) {
        return true;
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

CastReelOutcome run_one_bite_and_reel(TaskContext& ctx,
                                      const PatrolFishingConfig& cfg,
                                      IlluminantCache& illum_cache,
                                      PatrolFishingResult& out,
                                      double& last_call_check_t,
                                      Image* out_stamina_frame = nullptr,
                                      double deadline_s = 1e18,
                                      std::optional<Point> bobber_hint = std::nullopt) {
    if (!ctx.bite || !ctx.frames || !ctx.clock || !ctx.mapper || !ctx.touch) {
        return CastReelOutcome::CaptureFailed;
    }
    constexpr int kSafetyRefineStride = 6;
    const double wait_start = ctx.clock->now_s();
    double last_stamina_check_t = wait_start - 1.0;
    double last_stamina_ocr_t = wait_start;
    double last_friend_popup_t = wait_start;
    int wait_frame_idx = 0;
    bool got_bite = false;
    bool got_early_dialogue = false;
    bool duration_expired = false;
    Image early_frame;
    int idle_streak = 0;

    while ((ctx.clock->now_s() - wait_start) < cfg.bite_timeout_s) {
        if (ctx.should_stop() || detail::poll_thermal_and_check_pause(ctx)) {
            return CastReelOutcome::Stopped;
        }
        if (ctx.clock->now_s() >= deadline_s) {
            duration_expired = true;
            break;
        }
        auto cap = ctx.frames->capture();
        if (!cap.ok()) {
            out.ok = false;
            out.message = "等咬钩期间截屏失败";
            return CastReelOutcome::CaptureFailed;
        }
        const ImageView fv = cap.value.view();
        const double now_t = ctx.clock->now_s();
        const BiteGateResult gate = BiteDetector::evaluate_bite_gate(fv, *ctx.mapper, bobber_hint);
        const bool safety_refine = ((wait_frame_idx % kSafetyRefineStride) == 0);
        ++wait_frame_idx;
        const bool idle_now = (ctx.hud_probe != nullptr && ctx.hud_probe->is_idle_hud(fv, *ctx.mapper));
        // 钓鱼按钮外圈金环亮起且非空闲态时毫秒级短路提竿，严禁先做 350ms 模板匹配或 OCR 拖慢响应。
        const bool bite_by_ring = gate.ring_confirmed && !idle_now;
        const bool bite_by_icon =
            !bite_by_ring && (gate.triggered || safety_refine) && ctx.bite->detect(fv, *ctx.mapper).has_value();
        if (bite_by_ring || bite_by_icon) {
            if (bite_by_ring) {
                detail::emit_info(ctx, "由主按钮外圈金环极速命中咬钩");
            }
            got_bite = true;
            break;
        }
        if (ctx.dialogue && ctx.dialogue->detect(fv, *ctx.mapper).has_value()) {
            got_early_dialogue = true;
            early_frame = std::move(cap.value);
            break;
        }
        // 热循环内仅跑 <0.5ms 的低体力颜色检测；严禁每 0.45s 跑 350~580ms 全区 OCR 导致等咬钩跌至 1 FPS 错过咬钩窗口。
        if ((now_t - last_stamina_check_t) >= 0.45) {
            last_stamina_check_t = now_t;
            const bool allow_fallback_ocr = (ctx.food == nullptr && (now_t - last_stamina_ocr_t) >= 2.5);
            if (allow_fallback_ocr) {
                last_stamina_ocr_t = now_t;
            }
            if (has_no_stamina_toast(ctx, fv, allow_fallback_ocr)) {
                if (out_stamina_frame) *out_stamina_frame = std::move(cap.value);
                return CastReelOutcome::StaminaExhausted;
            }
        }
        (void)detail::dismiss_incoming_call_if_present(ctx, fv, last_call_check_t, 1.5);
        if (detail::dismiss_friend_summary_if_present(ctx, fv, last_friend_popup_t, 1.2)) {
            idle_streak = 0;
            continue;
        }
        if ((now_t - wait_start) >= 1.8 && idle_now) {
            if (++idle_streak >= 3) {
                if (has_no_stamina_toast(ctx, fv, /*allow_ocr=*/true)) {
                    if (out_stamina_frame) *out_stamina_frame = std::move(cap.value);
                    return CastReelOutcome::StaminaExhausted;
                }
                return CastReelOutcome::Miss;
            }
        } else {
            idle_streak = 0;
        }
        const double poll_s = ctx.thermal ? ctx.thermal->frame_interval_s(ActivityPhase::WaitBite) : 0.055;
        ctx.clock->sleep_s(std::max(0.02, poll_s));
    }

    ReelResult rr{};
    if (got_early_dialogue) {
        rr.outcome = ReelOutcome::NewCatch;
        rr.dialogue_frame = std::move(early_frame);
    } else if (got_bite) {
        detail::emit_info(ctx, "检测到咬钩！开始收线控线……");
        FixedFishingConfig fcfg{};
        fcfg.reel_timeout_s = cfg.reel_timeout_s;
        fcfg.gentle_redline = cfg.gentle_redline;
        fcfg.ocr_catch_name = cfg.ocr_catch_name;
        rr = run_reel_loop(ctx, fcfg, illum_cache);
        out.red_events += rr.red_events;
        if (rr.outcome != ReelOutcome::Caught && rr.outcome != ReelOutcome::NewCatch) {
            if (rr.outcome == ReelOutcome::Timeout) {
                detail::emit_warn(ctx, "收线超时脱钩（累计上鱼 " + std::to_string(out.total_catches) + " 条）");
                return CastReelOutcome::Miss;
            }
            if (rr.outcome == ReelOutcome::CaptureFailed) {
                out.ok = false;
                out.message = "收线过程中截屏失败";
                return CastReelOutcome::CaptureFailed;
            }
            return CastReelOutcome::Stopped;
        }
    } else if (duration_expired) {
        detail::emit_info(ctx, "等待咬钩期间达到巡海/自定义时长上限，收竿安全收尾");
        const Point cp = ctx.mapper->point("cast_button");
        (void)ctx.touch->click(cp.x, cp.y);
        ctx.clock->sleep_s(0.6);
        return CastReelOutcome::Stopped;
    } else {
        detail::emit_warn(ctx, "等待咬钩超时，收竿继续巡逻");
        const Point cp = ctx.mapper->point("cast_button");
        (void)ctx.touch->click(cp.x, cp.y);
        ctx.clock->sleep_s(0.6);
        return CastReelOutcome::Miss;
    }

    std::optional<std::string> fish_name;
    bool caught_radiant = false;
    if (rr.outcome == ReelOutcome::NewCatch) {
        ++out.total_catches;
        ++out.new_catches;
        if (cfg.ocr_catch_name && !rr.dialogue_frame.empty()) {
            std::vector<std::string> texts;
            for (const auto& h : detail::ocr_roi(ctx, rr.dialogue_frame.view(),
                                                 ctx.mapper->bottom_anchored_roi("dialogue_text", 4))) {
                texts.push_back(h.text);
            }
            const auto info = extract_catch_info(texts, /*dialogue_only=*/true);
            fish_name = info.name;
            caught_radiant = caught_radiant || info.is_radiant;
        }
        const Point cont = ctx.mapper->point("dialogue_continue");
        for (int k = 0; k < 6 && !ctx.should_stop(); ++k) {
            (void)ctx.touch->click(cont.x, cont.y);
            ctx.clock->sleep_s(0.4);
            auto c = ctx.frames->capture();
            if (c.ok() && ctx.hud_probe && ctx.hud_probe->is_idle_hud(c.value.view(), *ctx.mapper)) break;
        }
        if (cfg.ocr_catch_name && !fish_name.has_value()) {
            if (auto c = ctx.frames->capture(); c.ok()) {
                std::vector<std::string> texts;
                for (const auto& h : detail::ocr_roi(ctx, c.value.view(), ctx.mapper->roi("catch_toast"))) {
                    texts.push_back(h.text);
                }
                const auto info = extract_catch_info(texts, /*dialogue_only=*/false);
                fish_name = info.name;
                caught_radiant = caught_radiant || info.is_radiant;
            }
        }
    } else {
        ctx.clock->sleep_s(0.25);
        if (cfg.ocr_catch_name) {
            for (int attempt = 0; attempt < 2 && !fish_name.has_value() && !ctx.should_stop(); ++attempt) {
                if (attempt > 0) ctx.clock->sleep_s(0.30);
                if (auto c = ctx.frames->capture(); c.ok()) {
                    std::vector<std::string> texts;
                    for (const auto& h : detail::ocr_roi(ctx, c.value.view(), ctx.mapper->roi("catch_toast"))) {
                        texts.push_back(h.text);
                    }
                    const auto info = extract_catch_info(texts, /*dialogue_only=*/false);
                    fish_name = info.name;
                    caught_radiant = caught_radiant || info.is_radiant;
                }
            }
        }
        // 断线/脱钩防误计（对齐上游 d70ea9e）：未见真实渔获名时核查中央断线提示。
        if (!fish_name.has_value() && detail::is_line_snap_after_reel(ctx)) {
            detail::emit_warn(ctx, "检测到断线/脱钩提示，不计入钓获条数");
            return CastReelOutcome::Miss;
        }
        ++out.total_catches;
    }
    if (fish_name.has_value()) {
        out.harvest_counts[*fish_name] += 1;
    }
    if (caught_radiant) {
        ++out.radiant_catches;
    }
    detail::emit_ok(ctx, "巡逻上鱼：" + fish_name.value_or("未知渔获") +
                             (caught_radiant ? "【焕彩】" : "") +
                             (rr.outcome == ReelOutcome::NewCatch ? "（新图鉴！）" : "") +
                             "｜累计上鱼 " + std::to_string(out.total_catches) +
                             " / 抛竿 " + std::to_string(out.casts_attempted) +
                             " / 鱼影 " + std::to_string(out.fish_sighted) +
                             " / 红线 " + std::to_string(out.red_events));
    return CastReelOutcome::Caught;
}

bool ensure_stamina_ok(TaskContext& ctx,
                       VirtualJoystick& stick,
                       const ImageView& fv,
                       bool auto_eat,
                       int& eat_attempts) {
    if (!ctx.food) return true;
    const FoodStatus st = ctx.food->inspect(fv, *ctx.mapper);
    if (!st.hunger_zero && !st.low_stamina_toast) return true;
    if (!auto_eat) return false;
    stick.release_move();
    bool pre_blocked = false;
    const auto er = run_safe_eat_guarded(ctx, AutoEatConfig{}, /*force_attempt=*/false, 2.6, 0.12, &pre_blocked);
    eat_attempts += er.attempts;
    if (pre_blocked) {
        // 界面/弹窗短暂遮挡导致跳过吃食，不下发停机，留待下拍空闲重检。
        return true;
    }
    return er.outcome == EatOutcome::AteRestored ||
           er.outcome == EatOutcome::OvereatDismissed ||
           er.outcome == EatOutcome::NotNeeded;
}

bool check_bag_full(TaskContext& ctx, const ImageView& fv) {
    std::vector<std::string> texts;
    for (const auto& h : detail::ocr_roi(ctx, fv, ctx.mapper->roi("center_toast"))) {
        texts.push_back(h.text);
    }
    return is_bag_full_texts(texts);
}

// #53 瞄准/抛竿/等咬中体力耗尽时：收竿 -> 安全补食 -> 原地 3 帧 @150ms 重锁 145px 内同品质鱼影并补抛一次。
enum class FishAttemptResult {
    Caught,
    Missed,
    CompetitorAborted,
    StaminaStop,
    Aborted,
};

// 闭环屏幕转向居中对准鱼影：手机端长按抛竿圈仅在角色面朝方向 ±85px 内可调，且 drag_camera 只转视角不转角色。
// 先按真实方位角 atan2(dx, dy_up) 闭环转屏把鱼影拉到画面水平正中正前方（|dx|<=60px, dy_up>=40px），
// 再向正前方轻推摇杆 0.11s 对齐角色朝向，确保抛竿圈出生点紧邻鱼影中心；累计转角记入 out_total_cam_dx 供钓后回正。
void center_camera_on_fish(TaskContext& ctx,
                           VirtualJoystick& stick,
                           FishShadow& target,
                           const std::function<std::vector<FishShadow>(const ImageView&)>& detect_fn,
                           double& out_total_cam_dx,
                           double max_total_cam_dx = 520.0,
                           int max_iters = 3) {
    if (!ctx.mapper || !ctx.clock || ctx.should_stop()) return;
    const double s = std::max(0.25, ctx.mapper->scale());
    const Rect safe = ctx.mapper->safe_rect();
    const double center_x = static_cast<double>(safe.x) + static_cast<double>(safe.w) * 0.5;
    const double player_y = static_cast<double>(safe.y) + 420.0 * s;
    constexpr double kPxPerDeg = 3.55; // 实机 ~0.24°/px (4.17 px/°)，取 0.85 保守阻尼防过冲
    constexpr double kDegPerPx = 0.24;
    constexpr double kRadToDeg = 180.0 / VirtualJoystick::kPi;
    constexpr double kDegToRad = VirtualJoystick::kPi / 180.0;

    bool rotated_any = false;
    const double init_dx_720 = (static_cast<double>(target.cx) - center_x) / s;
    const double init_dy_up_720 = (player_y - static_cast<double>(target.cy)) / s;
    const bool originally_off_axis = (std::abs(init_dx_720) > 60.0 || init_dy_up_720 < 40.0);

    for (int iter = 0; iter < max_iters && !ctx.should_stop(); ++iter) {
        const double dx_720 = (static_cast<double>(target.cx) - center_x) / s;
        const double dy_up_720 = (player_y - static_cast<double>(target.cy)) / s;
        if (std::abs(dx_720) <= 60.0 && dy_up_720 >= 40.0) {
            break;
        }
        const double bearing_deg = std::atan2(dx_720, dy_up_720) * kRadToDeg;
        double step_dx = std::clamp(bearing_deg * kPxPerDeg, -240.0, 240.0);
        const double remain_pos = max_total_cam_dx - out_total_cam_dx;
        const double remain_neg = -max_total_cam_dx - out_total_cam_dx;
        step_dx = std::clamp(step_dx, remain_neg, remain_pos);
        if (std::abs(step_dx) < 18.0) {
            break;
        }
        if (iter == 0) {
            detail::emit_info(ctx, "转屏对准鱼影中心（方位角 " +
                                       std::to_string(static_cast<int>(std::lround(bearing_deg))) +
                                       "°，drag_dx=" + std::to_string(static_cast<int>(std::lround(step_dx))) + "）");
        }
        (void)stick.drag_camera(step_dx, 0.0, 6, 0.022, /*resume_move=*/false);
        out_total_cam_dx += step_dx;
        rotated_any = true;
        ctx.clock->sleep_s(0.14);

        if (!detect_fn || !ctx.frames || ctx.should_stop()) break;
        auto cap = ctx.frames->capture();
        if (!cap.ok() || cap.value.empty()) break;
        const auto fresh = detect_fn(cap.value.view());
        if (fresh.empty()) break;

        // 按旋转后的预测坐标优先匹配原鱼影，未命中则选最靠近屏幕正中前方的鱼影。
        const double rot_rad = -step_dx * kDegPerPx * kDegToRad;
        const double cr = std::cos(rot_rad);
        const double sr = std::sin(rot_rad);
        const double pred_x = center_x + (dx_720 * cr - dy_up_720 * sr) * s;
        const double pred_y = player_y - (dx_720 * sr + dy_up_720 * cr) * s;
        const FishShadow* best_f = nullptr;
        double best_score = 1e18;
        for (const auto& f : fresh) {
            const double d_pred = std::hypot(static_cast<double>(f.cx) - pred_x, static_cast<double>(f.cy) - pred_y);
            const double d_mid = std::hypot(static_cast<double>(f.cx) - center_x,
                                            static_cast<double>(f.cy) - (safe.y + 260.0 * s));
            double sc = (d_pred <= 260.0 * s) ? d_pred : (300.0 * s + d_mid);
            if (f.is_gold != target.is_gold) sc += 200.0 * s;
            if (sc < best_score) {
                best_score = sc;
                best_f = &f;
            }
        }
        if (best_f == nullptr) break;
        const double new_dx_720 = (static_cast<double>(best_f->cx) - center_x) / s;
        const double new_dy_up_720 = (player_y - static_cast<double>(best_f->cy)) / s;
        const double prev_abs_bearing = std::abs(bearing_deg);
        const double new_abs_bearing = std::abs(std::atan2(new_dx_720, new_dy_up_720) * kRadToDeg);
        target = *best_f;
        // 画面未随转屏变化（例如静态合成帧或镜头受限）时立即退出，避免空转。
        if ((prev_abs_bearing - new_abs_bearing) < 6.0 && (std::abs(dx_720) - std::abs(new_dx_720)) < 15.0) {
            break;
        }
    }

    // 转屏居中后轻推左摇杆让角色正面朝向鱼影（仅 0.11s 微调，不冲进水里），随后重捕一帧锁定精准鱼影坐标。
    if ((rotated_any || originally_off_axis) && !ctx.should_stop()) {
        const double face_angle = std::atan2(static_cast<double>(target.cy) - player_y,
                                             static_cast<double>(target.cx) - center_x);
        (void)stick.step_move(face_angle, 0.48, 0.11, /*release_after=*/true);
        ctx.clock->sleep_s(0.10);
        if (detect_fn && ctx.frames && !ctx.should_stop()) {
            if (auto fc = ctx.frames->capture(); fc.ok() && !fc.value.empty()) {
                const auto fresh = detect_fn(fc.value.view());
                if (!fresh.empty()) {
                    const FishShadow* best_f = nullptr;
                    double best_d = 1e18;
                    for (const auto& f : fresh) {
                        const double d = std::hypot(static_cast<double>(f.cx - target.cx),
                                                    static_cast<double>(f.cy - target.cy));
                        if (d < best_d) {
                            best_d = d;
                            best_f = &f;
                        }
                    }
                    if (best_f != nullptr && best_d <= 220.0 * s) {
                        target = *best_f;
                    }
                }
            }
        }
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
    bool guard_competitor = false,
    const ImageView& canal_mask_small = {},
    double deadline_s = 1e18,
    double* io_aim_cam_dx = nullptr) {
    bool stamina_retried = false;
    bool clamped_turn_retried = false;
    while (!ctx.should_stop()) {
        if (ctx.clock->now_s() >= deadline_s) {
            return FishAttemptResult::Aborted;
        }
        const AimCastOutcome ar = aim_and_cast_reticle_guarded(
            ctx, {target.cx, target.cy}, 0.35, 5.5, strict_hit, cancel_down,
            side, guard_competitor, canal_mask_small, detect_fn);
        if (ar.status == AimCastStatus::Stopped || ctx.should_stop()) {
            return FishAttemptResult::Aborted;
        }
        if (ar.status == AimCastStatus::CaptureFailed) {
            res.ok = false;
            res.message = "瞄准期间截屏失败";
            return FishAttemptResult::Aborted;
        }
        if (ar.competitor_aborted) {
            return FishAttemptResult::CompetitorAborted;
        }

        // 手机端单指抛竿摇杆半径受角色朝向限制（约 ±85px）：首次触限时接续鱼影最新轨迹坐标再次转屏居中并微调朝向重瞄一次。
        if (ar.status == AimCastStatus::Clamped && !clamped_turn_retried && !ctx.should_stop()) {
            clamped_turn_retried = true;
            if (ar.final_fish.x > 0 || ar.final_fish.y > 0) {
                target.cx = ar.final_fish.x;
                target.cy = ar.final_fish.y;
            }
            detail::emit_info(ctx, "浮标触及限位，按鱼影最新轨迹 (" + std::to_string(target.cx) + "," +
                                       std::to_string(target.cy) + ") 重新转屏居中并重瞄一次……");
            double extra_cam_dx = (io_aim_cam_dx != nullptr) ? *io_aim_cam_dx : 0.0;
            center_camera_on_fish(ctx, stick, target, detect_fn, extra_cam_dx, /*max_total_cam_dx=*/560.0, /*max_iters=*/2);
            if (io_aim_cam_dx != nullptr) {
                *io_aim_cam_dx = extra_cam_dx;
            }
            continue;
        }

        bool hit_stamina = ar.stamina_exhausted;
        Image stamina_frame = ar.last_frame;
        if (!hit_stamina) {
            if (!ar.cast_released) {
                return FishAttemptResult::Missed;
            }
            ++res.casts_attempted;
            const std::optional<Point> b_hint =
                (ar.final_bobber.x > 0 || ar.final_bobber.y > 0) ? std::optional<Point>(ar.final_bobber) : std::nullopt;
            const CastReelOutcome co =
                run_one_bite_and_reel(ctx, cfg, illum, res, last_call_check_t, &stamina_frame, deadline_s, b_hint);
            if (co == CastReelOutcome::Caught) return FishAttemptResult::Caught;
            if (co == CastReelOutcome::Stopped || co == CastReelOutcome::CaptureFailed) {
                return FishAttemptResult::Aborted;
            }
            if (co == CastReelOutcome::Miss) return FishAttemptResult::Missed;
            hit_stamina = (co == CastReelOutcome::StaminaExhausted);
        }

        // 命中体力耗尽：收竿 -> 安全补食 -> 原地重锁同品质鱼影补抛一次。
        stick.release_move();
        if (!cfg.auto_eat || ctx.food == nullptr) {
            return FishAttemptResult::StaminaStop;
        }
        (void)retract_if_line_still_active(ctx, stamina_frame.view(), 0.18);
        bool pre_blocked = false;
        const auto er = run_safe_eat_guarded(ctx, AutoEatConfig{}, /*force_attempt=*/true, 2.6, 0.12, &pre_blocked);
        res.eat_attempts += er.attempts;
        const bool eat_ok = !pre_blocked && (er.outcome == EatOutcome::AteRestored ||
                                             er.outcome == EatOutcome::OvereatDismissed ||
                                             er.outcome == EatOutcome::NotNeeded);
        if (!eat_ok) {
            return FishAttemptResult::StaminaStop;
        }
        if (stamina_retried || !detect_fn) {
            return FishAttemptResult::Missed;
        }
        stamina_retried = true;
        detail::emit_info(ctx, "体力已恢复，原地重锁原鱼影并补抛一次……");
        const auto refreshed = reacquire_nearby_fish(
            ctx, target, detect_fn, nullptr, kReacquireFishRadiusPx720, /*max_frames=*/3, /*interval_s=*/0.15);
        if (!refreshed.has_value()) {
            detail::emit_info(ctx, "补食后原鱼影已游离，恢复巡逻");
            return FishAttemptResult::Missed;
        }
        target = refreshed->fish;
    }
    return FishAttemptResult::Aborted;
}

// 守卫式海岸移动：每 step_s 检查前方海面/岸道/丢海/木码头/卡顿，防止绕障冲进深海、退回木坡道或远离岸线。
GuardWalkStatus walk_coastal_guarded(TaskContext& ctx,
                                     VirtualJoystick& stick,
                                     nav::NavSession& nav,
                                     double angle_rad,
                                     double duration_s,
                                     OceanSide side,
                                     double desired_offset_px,
                                     bool stop_on_ocean,
                                     bool stop_on_front_ocean,
                                     bool stop_on_shore_lane,
                                     bool stop_if_ocean_lost,
                                     double min_ocean_ratio = 0.075,
                                     double step_s = 0.12,
                                     int stall_confirm_ticks = 3,
                                     double* out_elapsed_s = nullptr,
                                     bool stop_on_pier = false,
                                     const CoastalSegmenterAI* seg_ai = nullptr) {
    struct StickGuard {
        VirtualJoystick& stick_ref;
        ~StickGuard() noexcept { stick_ref.release_move(); }
    } stick_guard{stick};

    const double t0 = ctx.clock->now_s();
    double elapsed = 0.0;
    int stall_cnt = 0;
    Image prev_f;
    while (elapsed < duration_s && !ctx.should_stop()) {
        if (detail::poll_thermal_and_check_pause(ctx)) {
            if (out_elapsed_s) *out_elapsed_s = elapsed;
            return GuardWalkStatus::Stopped;
        }
        const double seg = std::min(step_s, duration_s - elapsed);
        (void)stick.step_move(angle_rad, 1.0, seg, /*release_after=*/false);
        nav::record_kinematic_step(nav, angle_rad, 1.0, seg);
        elapsed = ctx.clock->now_s() - t0;

        auto cap = ctx.frames->capture();
        if (!cap.ok()) {
            if (out_elapsed_s) *out_elapsed_s = elapsed;
            return GuardWalkStatus::Stopped;
        }
        const ImageView fv = cap.value.view();
        if (stop_on_ocean || stop_on_front_ocean || stop_on_shore_lane || stop_if_ocean_lost || stop_on_pier) {
            const CoastalSceneSegment scene = segment_coastal_scene(fv, seg_ai, ctx.mapper);
            const OceanSegmentResult& oc = scene.ocean;
            const Image& pier_mask = scene.pier_mask_small;
            if (stop_on_pier) {
                const PierObstacleState pst = analyze_pier_obstacle(pier_mask.view());
                if (pst.near_feet_px >= 2500 || pst.blocking_center) {
                    if (out_elapsed_s) *out_elapsed_s = elapsed;
                    return GuardWalkStatus::Pier;
                }
            }
            Image surf_mask;
            ImageView mask_v = oc.mask_small.view();
            if (oc.ocean_ratio >= 0.02) {
                surf_mask = extend_ocean_with_surf(fv, oc.mask_small.view(), pier_mask.view());
                if (!surf_mask.empty()) mask_v = surf_mask.view();
            }
            const auto ca = analyze_coastline(mask_v, side, desired_offset_px);
            if (stop_on_front_ocean && ca.ahead_corridor_water_ratio >= 0.22) {
                if (out_elapsed_s) *out_elapsed_s = elapsed;
                return GuardWalkStatus::Ocean;
            }
            if (stop_on_shore_lane && side != OceanSide::None && ca.ocean_ratio >= 0.14 &&
                ca.steer_err_x_720.has_value()) {
                const bool on_lane = (side == OceanSide::Left && *ca.steer_err_x_720 >= -85.0) ||
                                     (side == OceanSide::Right && *ca.steer_err_x_720 <= 85.0);
                if (on_lane) {
                    if (out_elapsed_s) *out_elapsed_s = elapsed;
                    return GuardWalkStatus::Ocean;
                }
            }
            if (stop_on_ocean && ca.ocean_ratio >= 0.10) {
                if (out_elapsed_s) *out_elapsed_s = elapsed;
                return GuardWalkStatus::Ocean;
            }
            if (stop_if_ocean_lost && ca.ocean_ratio < min_ocean_ratio) {
                if (out_elapsed_s) *out_elapsed_s = elapsed;
                return GuardWalkStatus::OceanLost;
            }
        }
        if (!prev_f.empty()) {
            if (coastal_scene_motion(prev_f.view(), fv, side) < 1.25) {
                if (++stall_cnt >= stall_confirm_ticks) {
                    if (out_elapsed_s) *out_elapsed_s = elapsed;
                    return GuardWalkStatus::Stalled;
                }
            } else {
                stall_cnt = 0;
            }
        }
        prev_f = std::move(cap.value);
    }
    if (out_elapsed_s) *out_elapsed_s = elapsed;
    return ctx.should_stop() ? GuardWalkStatus::Stopped : GuardWalkStatus::Done;
}

// 原地 360° 扫海定位（对齐上游 v0.2.1 8599d72 / e702b34 / be63292 / d222ea0 / c7db97f）：
// - 真机实测极性：+dy 压向顶部全俯视，-dy 抬向天空；故抬头望远用负 dy、恢复俯视用正 dy。
// - 单步 step_dx = 220px 贴合 VirtualJoystick::drag_camera 单段限幅，移动触控零多余抬指。
// - 柔化 3 级渐进抬头（-90 -> -180 -> -270，看清海平线且绝不仰天看星空）+ 天空过滤 + 精确步数回退 + RAII 补压回俯视。
bool scan_360_in_place(TaskContext& ctx,
                       VirtualJoystick& stick,
                       nav::NavSession& nav,
                       double deadline,
                       bool raised,
                       OceanSide& out_side,
                       double desired_offset_px = 165.0,
                       const CoastalSegmenterAI* seg_ai = nullptr) {
    if (ctx.should_stop() || ctx.clock->now_s() >= deadline) {
        return false;
    }
    stick.release_move();

    double raised_dy_total = 0.0;
    struct ScanExitGuard {
        TaskContext& ctx_ref;
        VirtualJoystick& stick_ref;
        double& raised_ref;

        void restore_pitch_now() noexcept {
            if (raised_ref <= 1e-3) return;
            // 下压等量 +dy 后再补压 +90.0 确保稳回顶部全俯视。
            const double to_restore = raised_ref + 90.0;
            raised_ref = 0.0;
            if (ctx_ref.should_stop()) return;
            try {
                double rem = to_restore;
                while (rem > 1e-3 && !ctx_ref.should_stop()) {
                    const double seg = std::min(130.0, rem);
                    (void)stick_ref.drag_camera(0.0, seg, 4, 0.015, false);
                    rem -= seg;
                }
                if (!ctx_ref.should_stop()) {
                    ctx_ref.clock->sleep_s(0.06);
                }
            } catch (...) {
            }
        }

        ~ScanExitGuard() noexcept {
            restore_pitch_now();
            stick_ref.release_move();
        }
    } exit_guard{ctx, stick, raised_dy_total};

    constexpr double kStepDx = 220.0;
    int total_steps = 18;
    if (nav.active()) {
        const double dpp = nav.calibration().deg_per_camera_px;
        if (std::isfinite(dpp) && dpp > 1e-6) {
            total_steps = std::clamp(
                static_cast<int>(std::ceil(360.0 / (kStepDx * dpp))) + 2, 16, 24);
        }
    }
    const double scan_sign = (out_side == OceanSide::Left) ? -1.0 : 1.0;

    struct PitchStage {
        double raise_dy = 0.0;
        double exclude_top = 0.0;
    };
    std::vector<PitchStage> stage_specs;
    double immediate_min = 0.05;
    constexpr double kSliverMin = 0.015;
    if (raised) {
        stage_specs = {{90.0, 0.22}, {90.0, 0.30}, {90.0, 0.38}};
        immediate_min = 0.08;
    } else {
        stage_specs = {{0.0, 0.0}};
        immediate_min = 0.05;
    }

    bool found = false;
    bool locked_early = false;
    double best_ratio = 0.0;
    Image locked_ext_mask;
    Image locked_raw_mask;

    for (const auto& stage : stage_specs) {
        if (ctx.should_stop() || ctx.clock->now_s() >= deadline) {
            return false;
        }
        if (stage.raise_dy > 1e-3) {
            double rem = stage.raise_dy;
            while (rem > 1e-3 && !ctx.should_stop() && ctx.clock->now_s() < deadline) {
                const double seg = std::min(120.0, rem);
                (void)stick.drag_camera(0.0, -seg, 4, 0.015, false);
                raised_dy_total += seg;
                rem -= seg;
            }
            if (ctx.should_stop() || ctx.clock->now_s() >= deadline) {
                return false;
            }
            ctx.clock->sleep_s(0.06);
            if (auto pre = ctx.frames->capture(); pre.ok() && !pre.value.empty()) {
                const ImageView pfv = pre.value.view();
                const CoastalSceneSegment psc = segment_coastal_scene(pfv, seg_ai, ctx.mapper);
                const OceanSegmentResult& poc = psc.ocean;
                Image pext = extend_ocean_with_surf(pfv, poc.mask_small.view(), psc.pier_mask_small.view());
                const double pr = compute_ocean_scan_ratio(pfv, pext.view(), stage.exclude_top, raised);
                if (pr >= immediate_min) {
                    found = true;
                    locked_early = true;
                    best_ratio = pr;
                    locked_ext_mask = std::move(pext);
                    locked_raw_mask = poc.mask_small;
                    break;
                }
            }
        }

        double stage_best_ratio = 0.0;
        int stage_best_step = 0;
        int steps_done = 0;
        for (int step = 1; step <= total_steps; ++step) {
            if (ctx.should_stop() || ctx.clock->now_s() >= deadline) {
                break;
            }
            (void)stick.drag_camera(scan_sign * kStepDx, 0.0, 4, 0.015, false);
            nav::record_cam_drag_yaw(nav, scan_sign * kStepDx);
            steps_done = step;
            ctx.clock->sleep_s(0.06);
            if (ctx.should_stop()) {
                return false;
            }
            auto cap = ctx.frames->capture();
            if (!cap.ok() || cap.value.empty()) {
                return false;
            }
            const ImageView fv = cap.value.view();
            const CoastalSceneSegment sc = segment_coastal_scene(fv, seg_ai, ctx.mapper);
            const OceanSegmentResult& oc = sc.ocean;
            Image ext = extend_ocean_with_surf(fv, oc.mask_small.view(), sc.pier_mask_small.view());
            const double oc_r = compute_ocean_scan_ratio(fv, ext.view(), stage.exclude_top, raised);
            if (oc_r > stage_best_ratio) {
                stage_best_ratio = oc_r;
                stage_best_step = step;
                locked_ext_mask = std::move(ext);
                locked_raw_mask = oc.mask_small;
            }
            if (oc_r >= immediate_min) {
                locked_early = true;
                best_ratio = oc_r;
                found = true;
                break;
            }
        }
        if (found) {
            break;
        }
        if (ctx.should_stop()) {
            return false;
        }
        if (stage_best_ratio >= kSliverMin && stage_best_step > 0 && steps_done > 0) {
            const int rewind_steps = compute_rewind_scan_steps(stage_best_step, steps_done);
            for (int r = 0; r < rewind_steps && !ctx.should_stop() && ctx.clock->now_s() < deadline; ++r) {
                (void)stick.drag_camera(-scan_sign * kStepDx, 0.0, 4, 0.015, false);
                nav::record_cam_drag_yaw(nav, -scan_sign * kStepDx);
                ctx.clock->sleep_s(0.05);
            }
            if (ctx.should_stop()) {
                return false;
            }
            best_ratio = stage_best_ratio;
            found = true;
            break;
        }
    }

    if (!found || ctx.should_stop()) {
        return false;
    }

    auto lock_side_from_masks = [&](const ImageView& ext_v, const ImageView& raw_v) {
        const OceanSide det_ext = detect_ocean_side(ext_v);
        if (det_ext != OceanSide::None) {
            out_side = det_ext;
            return;
        }
        const OceanSide det_raw = detect_ocean_side(raw_v);
        if (det_raw != OceanSide::None) {
            out_side = det_raw;
            return;
        }
        if (out_side == OceanSide::None) {
            out_side = (scan_sign > 0.0) ? OceanSide::Left : OceanSide::Right;
        }
    };

    if (raised) {
        // 抬头锁定远海后先压回俯视，再守卫前走最多 4.5s 贴岸并确认见海锁侧向。
        exit_guard.restore_pitch_now();
        if (ctx.should_stop()) {
            return false;
        }
        const double walk_lim = std::min(4.5, std::max(0.0, deadline - ctx.clock->now_s()));
        if (walk_lim > 0.05) {
            const auto wr = walk_coastal_guarded(
                ctx, stick, nav, -VirtualJoystick::kPi * 0.5, walk_lim,
                OceanSide::None, desired_offset_px,
                /*stop_on_ocean=*/true, /*stop_on_front_ocean=*/true,
                /*stop_on_shore_lane=*/false, /*stop_if_ocean_lost=*/false,
                0.075, 0.12, 3, nullptr, false, seg_ai);
            if (wr == GuardWalkStatus::Stopped) {
                return false;
            }
        }
        auto post = ctx.frames->capture();
        if (!post.ok() || post.value.empty()) {
            return false;
        }
        const ImageView pfv = post.value.view();
        const CoastalSceneSegment post_sc = segment_coastal_scene(pfv, seg_ai, ctx.mapper);
        const OceanSegmentResult& post_oc = post_sc.ocean;
        const Image post_ext = extend_ocean_with_surf(pfv, post_oc.mask_small.view(), post_sc.pier_mask_small.view());
        const double post_r = compute_ocean_scan_ratio(pfv, post_ext.view(), 0.0, false);
        if (std::max(post_oc.ocean_ratio, post_r) < 0.04) {
            return false;
        }
        lock_side_from_masks(post_ext.view(), post_oc.mask_small.view());
        return true;
    }

    if (locked_early && best_ratio >= 0.14) {
        lock_side_from_masks(locked_ext_mask.view(), locked_raw_mask.view());
        return true;
    }

    const double approach_s = std::min(locked_early ? 2.2 : 2.8, std::max(0.0, deadline - ctx.clock->now_s()));
    if (approach_s > 0.05) {
        const auto wr = walk_coastal_guarded(
            ctx, stick, nav, -VirtualJoystick::kPi * 0.5, approach_s,
            OceanSide::None, desired_offset_px,
            /*stop_on_ocean=*/true, /*stop_on_front_ocean=*/true,
            /*stop_on_shore_lane=*/false, /*stop_if_ocean_lost=*/false,
            0.075, 0.12, 3, nullptr, false, seg_ai);
        if (wr == GuardWalkStatus::Stopped) {
            return false;
        }
    }
    if (auto post = ctx.frames->capture(); post.ok() && !post.value.empty()) {
        const ImageView pfv = post.value.view();
        const CoastalSceneSegment post_sc = segment_coastal_scene(pfv, seg_ai, ctx.mapper);
        const OceanSegmentResult& post_oc = post_sc.ocean;
        const Image post_ext = extend_ocean_with_surf(pfv, post_oc.mask_small.view(), post_sc.pier_mask_small.view());
        const double post_r = compute_ocean_scan_ratio(pfv, post_ext.view(), 0.0, false);
        if (std::max(post_oc.ocean_ratio, post_r) >= 0.03) {
            lock_side_from_masks(post_ext.view(), post_oc.mask_small.view());
            return true;
        }
    }
    if (locked_early) {
        lock_side_from_masks(locked_ext_mask.view(), locked_raw_mask.view());
        return true;
    }
    return false;
}

// 斜前绕木码头状态机（对齐上游 coastal_fishing.py）：
// - 阶段 0（下坡脱困）：若进入时脚下已踩上木坡道（initial_near_feet_px >= 12000），先沿「后+内陆」斜退下坡至脚下 < 4000 再绕行。
// - 阶段 1（绕障）：严禁因距离近而停前；侧隙 < 50px（或内陆偏行中 < 75px）走「前+内陆」斜向，
//   仅在真实移动（mot >= 1.3）且内陆侧行时按 dt * (0.7 if forward else 1.0) 累计 inland_moved_s；
//   仅当仍在内陆侧行、inland_moved_s >= 4.0 且 ocean_ratio < 0.04 时中止并带 stop_on_pier 斜退归岸。
// - 阶段 2（归岸移交）：只要 is_pier_in_side_front(p_st) 为真强制纯直行禁止过早切海；一旦清离脚侧前方立即切海，
//   码头退出视野（total_px < 3500）时叠加 extend_ocean_with_surf，满足 pier_return_shoreline_reacquired 即交回巡海。
bool bypass_pier_obstacle(TaskContext& ctx,
                          VirtualJoystick& stick,
                          nav::NavSession& nav,
                          OceanSide side,
                          double desired_offset_px,
                          double deadline,
                          int initial_near_feet_px = 0,
                          const CoastalSegmenterAI* seg_ai = nullptr) {
    if (side == OceanSide::None || ctx.should_stop() || ctx.clock->now_s() >= deadline) {
        return false;
    }

    struct StickReleaseGuard {
        VirtualJoystick& stick_ref;
        ~StickReleaseGuard() noexcept { stick_ref.release_move(); }
    } exit_guard{stick};

    const double fwd_angle = -VirtualJoystick::kPi * 0.5;
    const double seaward_angle = (side == OceanSide::Left) ? VirtualJoystick::kPi : 0.0;
    const double fwd_inland_angle = (side == OceanSide::Left)
                                        ? (-VirtualJoystick::kPi * 0.25)
                                        : (-VirtualJoystick::kPi * 0.75);
    const double fwd_seaward_angle = (side == OceanSide::Left)
                                         ? (-VirtualJoystick::kPi * 0.75)
                                         : (-VirtualJoystick::kPi * 0.25);
    const double back_inland_angle = (side == OceanSide::Left)
                                         ? (VirtualJoystick::kPi * 0.25)
                                         : (VirtualJoystick::kPi * 0.75);
    const double back_seaward_angle = (side == OceanSide::Left)
                                          ? (VirtualJoystick::kPi * 0.75)
                                          : (VirtualJoystick::kPi * 0.25);

    constexpr double kA11yStepS = 0.14;
    constexpr double kMultiHoldS = 0.18;
    const double inland_cam_sign = (side == OceanSide::Left) ? 1.0 : -1.0;
    double cam_bias_dx = 0.0;

    // 多指模式下持续推杆不抬指 + 并发轻柔微调镜头朝向绕行方向；单指模式降级短步滑动。
    auto advance_bypass_step = [&](double move_angle, double desired_cam_delta) {
        if (stick.is_multitouch()) {
            (void)stick.push(move_angle, 1.0);
            double slept_s = 0.0;
            if (std::abs(desired_cam_delta) >= 1.0) {
                const double next_bias = std::clamp(cam_bias_dx + desired_cam_delta, -55.0, 55.0);
                const double actual_dx = next_bias - cam_bias_dx;
                if (std::abs(actual_dx) >= 2.0) {
                    const double ct0 = ctx.clock->now_s();
                    (void)stick.drag_camera(actual_dx, 0.0, 3, 0.010, /*resume_move=*/true);
                    nav::record_cam_drag_yaw(nav, actual_dx);
                    cam_bias_dx = next_bias;
                    slept_s = std::max(0.0, ctx.clock->now_s() - ct0);
                }
            }
            const double rem = std::max(0.02, kMultiHoldS - slept_s);
            if (!ctx.should_stop()) {
                ctx.clock->sleep_s(rem);
            }
            nav::record_kinematic_step(nav, move_angle, 1.0, kMultiHoldS);
        } else {
            (void)stick.step_move(move_angle, 1.0, kA11yStepS, /*release_after=*/false);
            nav::record_kinematic_step(nav, move_angle, 1.0, kA11yStepS);
        }
    };

    // 阶段 0：已踩上木码头坡道/甲板时先斜退下坡直至脚底离开码头，防止在侧沿台阶处卡死。
    if (initial_near_feet_px >= 12000) {
        detail::emit_info(ctx, "检测到已踩上木码头坡道（脚下像素 " +
                                   std::to_string(initial_near_feet_px / 1000) +
                                   "k），先斜退下坡再沿内陆走廊绕行……");
        const double back_deadline = std::min(deadline, ctx.clock->now_s() + 1.4);
        int back_stalls = 0;
        Image prev_b;
        while (!ctx.should_stop() && ctx.clock->now_s() < back_deadline) {
            if (detail::poll_thermal_and_check_pause(ctx)) {
                return false;
            }
            advance_bypass_step(back_inland_angle, 0.0);
            auto cap_b = ctx.frames->capture();
            if (!cap_b.ok() || cap_b.value.empty()) {
                return false;
            }
            const ImageView bv = cap_b.value.view();
            const CoastalSceneSegment sc_b = segment_coastal_scene(bv, seg_ai, ctx.mapper);
            const PierObstacleState pst_b = analyze_pier_obstacle(sc_b.pier_mask_small.view());
            if (pst_b.near_feet_px < 4000) {
                break;
            }
            if (!prev_b.empty()) {
                if (coastal_scene_motion(prev_b.view(), bv, side) < 1.1) {
                    if (++back_stalls >= 3) {
                        break;
                    }
                } else {
                    back_stalls = 0;
                }
            }
            prev_b = std::move(cap_b.value);
        }
        if (!stick.is_multitouch()) {
            stick.release_move();
        }
        if (ctx.should_stop() || ctx.clock->now_s() >= deadline) {
            return false;
        }
    } else if (initial_near_feet_px >= 2500) {
        const double graze_s = std::min(0.28, std::max(0.0, deadline - ctx.clock->now_s()));
        if (graze_s > 0.05) {
            (void)stick.step_move(back_inland_angle, 1.0, graze_s, /*release_after=*/!stick.is_multitouch());
            nav::record_kinematic_step(nav, back_inland_angle, 1.0, graze_s);
        }
        if (ctx.should_stop() || ctx.clock->now_s() >= deadline) {
            return false;
        }
    }

    const double phase1_deadline = std::min(deadline, ctx.clock->now_s() + 14.0);

    bool shifting_inland = false;
    bool prev_shifting_inland = false;
    bool prev_moving_forward = true;
    double inland_moved_s = 0.0;
    int stall_cnt = 0;
    bool cleared_pier = false;
    Image prev_f;
    Image handoff_seed_frame;
    double prev_t = ctx.clock->now_s();

    auto abort_backoff = [&]() -> bool {
        stick.release_move();
        detail::emit_warn(ctx, "木码头绕行深入内陆或受阻中止，执行带码头保护的斜退归岸……");
        const double ret_dur = std::min(std::clamp(inland_moved_s * 0.65, 0.45, 2.0),
                                        std::max(0.0, deadline - ctx.clock->now_s()));
        if (ret_dur > 0.05 && !ctx.should_stop()) {
            (void)walk_coastal_guarded(ctx, stick, nav, back_seaward_angle, ret_dur, side, desired_offset_px,
                                       /*stop_on_ocean=*/false, /*stop_on_front_ocean=*/true,
                                       /*stop_on_shore_lane=*/true, /*stop_if_ocean_lost=*/false,
                                       /*min_ocean_ratio=*/0.075, /*step_s=*/0.12,
                                       /*stall_confirm_ticks=*/3, /*out_elapsed_s=*/nullptr,
                                       /*stop_on_pier=*/true, seg_ai);
        }
        return false;
    };

    while (!ctx.should_stop() && ctx.clock->now_s() < phase1_deadline) {
        if (detail::poll_thermal_and_check_pause(ctx)) {
            return false;
        }
        auto cap = ctx.frames->capture();
        if (!cap.ok() || cap.value.empty()) {
            return false;
        }
        const ImageView fv = cap.value.view();
        const double now_t = ctx.clock->now_s();
        const double dt = std::clamp(now_t - prev_t, 0.0, 0.5);

        const CoastalSceneSegment sc = segment_coastal_scene(fv, seg_ai, ctx.mapper);
        const OceanSegmentResult& oc = sc.ocean;
        const PierObstacleState p_st = analyze_pier_obstacle(sc.pier_mask_small.view());

        if (!prev_f.empty()) {
            const double mot = coastal_scene_motion(prev_f.view(), fv, side);
            if (prev_shifting_inland && mot >= 1.3) {
                inland_moved_s += dt * (prev_moving_forward ? 0.7 : 1.0);
            }
            if (mot < 1.1) {
                ++stall_cnt;
            } else {
                stall_cnt = 0;
            }
        }

        // 先校验深入内陆丢海中止，避免 ocean_ratio < 0.03 时木码头分割置空误判为已越过码头；
        // 放宽内陆绕桥预算至 6.0s，确保已踩上宽木码头坡道时有足够空间彻底绕过桥基。
        if ((prev_shifting_inland && inland_moved_s >= 6.0 && oc.ocean_ratio < 0.03) || stall_cnt >= 14) {
            return abort_backoff();
        }

        const bool pier_visibly_behind =
            (p_st.total_px >= 3500 && !is_pier_in_side_front(p_st) &&
             p_st.pier_top_y_720.value_or(0.0) >= 420.0);
        if (!is_pier_in_side_front(p_st) || pier_visibly_behind) {
            cleared_pier = true;
            handoff_seed_frame = std::move(cap.value);
            break;
        }

        double clearance_px = 999.0;
        if (side == OceanSide::Left && p_st.pier_right_x_720.has_value()) {
            clearance_px = 640.0 - *p_st.pier_right_x_720;
        } else if (side == OceanSide::Right && p_st.pier_left_x_720.has_value()) {
            clearance_px = *p_st.pier_left_x_720 - 640.0;
        }
        shifting_inland = (clearance_px < 50.0) || (shifting_inland && clearance_px < 75.0);
        // 对齐上游 b414e5a：宽木坡道横亘前方（clearance <= -220 且底部 y >= 240）或斜绕连续卡顿 >=2 拍时，
        // 放弃 45° 斜前走，改为纯内陆横移脱开桥体后再直行越过码头。
        const bool wide_wall_ahead =
            (clearance_px <= -220.0 && p_st.pier_bottom_y_720.value_or(0.0) >= 240.0);
        const bool stalled_against_pier = (stall_cnt >= 2 && clearance_px < 50.0);
        const bool pure_inland_step = shifting_inland && (wide_wall_ahead || stalled_against_pier);
        const double inland_angle = (side == OceanSide::Left) ? 0.0 : VirtualJoystick::kPi;
        const bool moving_forward = !pure_inland_step;
        const double move_angle = pure_inland_step
                                      ? inland_angle
                                      : (shifting_inland ? fwd_inland_angle : fwd_angle);

        if (shifting_inland && inland_moved_s >= 6.0 && oc.ocean_ratio < 0.03) {
            return abort_backoff();
        }

        advance_bypass_step(move_angle, shifting_inland ? (inland_cam_sign * 16.0) : (-cam_bias_dx * 0.35));
        prev_shifting_inland = shifting_inland;
        prev_moving_forward = moving_forward;
        prev_t = now_t;
        prev_f = std::move(cap.value);
    }

    if (!cleared_pier || ctx.should_stop()) {
        return false;
    }

    const double phase2_start = ctx.clock->now_s();
    const double phase2_deadline = std::min(deadline, phase2_start + 6.5);
    int ret_stall = 0;
    double last_ocean_ratio = 0.0;
    prev_f = {};

    while (!ctx.should_stop() && ctx.clock->now_s() < phase2_deadline) {
        if (detail::poll_thermal_and_check_pause(ctx)) {
            return false;
        }
        Image cur_frame;
        if (!handoff_seed_frame.empty()) {
            cur_frame = std::move(handoff_seed_frame);
        } else {
            auto cap = ctx.frames->capture();
            if (!cap.ok() || cap.value.empty()) {
                return false;
            }
            cur_frame = std::move(cap.value);
        }
        const ImageView fv = cur_frame.view();
        const CoastalSceneSegment sc = segment_coastal_scene(fv, seg_ai, ctx.mapper);
        const OceanSegmentResult& oc = sc.ocean;
        const Image& pm = sc.pier_mask_small;
        const PierObstacleState p_st = analyze_pier_obstacle(pm.view());
        const bool pier_sf = is_pier_in_side_front(p_st);

        Image surf_mask;
        ImageView ret_mask_v = oc.mask_small.view();
        if (p_st.total_px < 3500) {
            surf_mask = extend_ocean_with_surf(fv, oc.mask_small.view(), pm.view());
            if (!surf_mask.empty()) {
                ret_mask_v = surf_mask.view();
            }
        }
        const CoastlineAnalysis ca = analyze_coastline(ret_mask_v, side, desired_offset_px);
        last_ocean_ratio = ca.ocean_ratio;

        if (pier_return_shoreline_reacquired(ca, side, pier_sf, p_st.total_px) ||
            (!pier_sf && ca.ahead_corridor_water_ratio >= 0.22)) {
            detail::emit_info(ctx, "木码头绕行完成并重新锁定海岸线，交回巡海");
            return true;
        }

        double move_angle = fwd_angle;
        double cam_nudge = 0.0;
        if (!pier_sf) {
            move_angle = (ca.ocean_ratio < 0.05) ? seaward_angle : fwd_seaward_angle;
            cam_nudge = -inland_cam_sign * 16.0;
        }
        advance_bypass_step(move_angle, cam_nudge);

        if (!prev_f.empty() && (ctx.clock->now_s() - phase2_start) >= 0.30) {
            if (coastal_scene_motion(prev_f.view(), fv, side) < 1.25) {
                if (++ret_stall >= 5) {
                    return last_ocean_ratio >= 0.08;
                }
            } else {
                ret_stall = 0;
            }
        }
        prev_f = std::move(cur_frame);
    }

    return !ctx.should_stop() && (last_ocean_ratio >= 0.08);
}

// 绕障成功后斜向/纯向海贴回海岸线（零转镜避免回撞弯壁，深内陆短时丢海时切纯向海走回）。
void return_seaward_after_bypass(TaskContext& ctx,
                                 VirtualJoystick& stick,
                                 nav::NavSession& nav,
                                 OceanSide side,
                                 double desired_offset_px,
                                 double max_duration_s,
                                 const CoastalSegmenterAI* seg_ai = nullptr) {
    if (side == OceanSide::None || max_duration_s <= 0.0) return;
    const double seaward_angle = (side == OceanSide::Left) ? VirtualJoystick::kPi : 0.0;
    const double diag_angle = (side == OceanSide::Left) ? (-VirtualJoystick::kPi * 0.75) : (-VirtualJoystick::kPi * 0.25);
    const double t0 = ctx.clock->now_s();
    int stall_cnt = 0;
    Image prev_f;

    while ((ctx.clock->now_s() - t0) < max_duration_s && !ctx.should_stop()) {
        auto cap = ctx.frames->capture();
        if (!cap.ok()) break;
        const ImageView fv = cap.value.view();
        const CoastalSceneSegment sc = segment_coastal_scene(fv, seg_ai, ctx.mapper);
        const auto ca = analyze_coastline(sc.ocean.mask_small.view(), side, desired_offset_px);
        const bool on_lane = ca.steer_err_x_720.has_value() &&
                             ((side == OceanSide::Left && *ca.steer_err_x_720 >= -85.0) ||
                              (side == OceanSide::Right && *ca.steer_err_x_720 <= 85.0));
        if ((ca.ocean_ratio >= 0.14 && on_lane) || ca.front_ocean_ratio >= 0.28 ||
            ca.ahead_corridor_water_ratio >= 0.22) {
            break;
        }
        const double move_ang = (ca.ocean_ratio < 0.05) ? seaward_angle : diag_angle;
        (void)stick.step_move(move_ang, 1.0, 0.12, /*release_after=*/false);
        nav::record_kinematic_step(nav, move_ang, 1.0, 0.12);
        if (!prev_f.empty() && (ctx.clock->now_s() - t0) >= 0.25) {
            if (coastal_scene_motion(prev_f.view(), fv, side) < 1.25) {
                if (++stall_cnt >= 3) break;
            } else {
                stall_cnt = 0;
            }
        }
        prev_f = std::move(cap.value);
    }
    stick.release_move();
}

// 三阶内陆绕障 + 任意中止回退海侧恢复（d9a6185 / a2acbf1 / 686881e）：
// 全程记录 inland_walked_s 与 applied_yaw_dx；任何失败中止时先回正偏航再按 clamp(inland_walked_s, 0.35, 1.6) 退回海侧；
// 成功过障后一律回正偏航，Stage 1 偏离岸线 >85px 时贴岸回归 <=1.2s，Stage>=2 回归 <=2.8s。
int try_inland_bypass_with_recovery(TaskContext& ctx,
                                    VirtualJoystick& stick,
                                    nav::NavSession& nav,
                                    OceanSide side,
                                    double desired_offset_px,
                                    int max_stages = 3,
                                    double min_ocean_ratio = 0.12,
                                    const CoastalSegmenterAI* seg_ai = nullptr) {
    const int stage_limit = std::clamp(max_stages, 0, 3);
    if (side == OceanSide::None || stage_limit <= 0) return 0;
    struct StickReleaseGuard {
        VirtualJoystick& stick_ref;
        ~StickReleaseGuard() noexcept { stick_ref.release_move(); }
    } exit_guard{stick};
    stick.release_move();
    const double inland_angle = (side == OceanSide::Left) ? 0.0 : VirtualJoystick::kPi;
    const double seaward_angle = (side == OceanSide::Left) ? VirtualJoystick::kPi : 0.0;
    const double back_inland_angle = (side == OceanSide::Left) ? (VirtualJoystick::kPi * 0.25) : (VirtualJoystick::kPi * 0.75);
    const double fwd_angle = -VirtualJoystick::kPi * 0.5;
    const double inland_yaw = (side == OceanSide::Left) ? 55.0 : -55.0;

    double applied_yaw_dx = 0.0;
    double inland_walked_s = 0.0;

    auto unwind_yaw = [&]() {
        if (std::abs(applied_yaw_dx) > 1e-3 && !ctx.should_stop()) {
            (void)stick.drag_camera(-applied_yaw_dx, 0.0, 3, 0.015, false);
            nav::record_cam_drag_yaw(nav, -applied_yaw_dx);
            applied_yaw_dx = 0.0;
        }
    };

    auto abort_and_recover = [&]() -> int {
        if (ctx.should_stop()) return 0;
        unwind_yaw();
        if (inland_walked_s > 0.0 && !ctx.should_stop()) {
            const double ret_dur = std::clamp(inland_walked_s, 0.35, 1.6);
            (void)walk_coastal_guarded(ctx, stick, nav, seaward_angle, ret_dur, side, desired_offset_px,
                                       /*stop_on_ocean=*/false, /*stop_on_front_ocean=*/true,
                                       /*stop_on_shore_lane=*/true, /*stop_if_ocean_lost=*/false,
                                       0.075, 0.12, 3, nullptr, false, seg_ai);
        }
        return 0;
    };

    // 初始斜退脱钩。
    double dt_init = 0.0;
    const auto r_init = walk_coastal_guarded(ctx, stick, nav, back_inland_angle, 0.30, side, desired_offset_px,
                                             false, false, false, true, min_ocean_ratio, 0.10, 3, &dt_init, false, seg_ai);
    if (r_init == GuardWalkStatus::Stopped) return 0;
    if (r_init == GuardWalkStatus::OceanLost) {
        inland_walked_s += std::clamp(dt_init, 0.15, 0.30);
        return abort_and_recover();
    }
    if (r_init != GuardWalkStatus::Done) return 0;
    inland_walked_s += 0.30;

    constexpr std::array<std::pair<double, double>, 3> kStages = {{{0.35, 0.90}, {0.65, 1.40}, {0.75, 1.70}}};
    for (int idx = 0; idx < stage_limit; ++idx) {
        const auto [inland_dur, fwd_dur] = kStages[static_cast<std::size_t>(idx)];
        if (idx > 0) {
            double dt_b = 0.0;
            const auto rb = walk_coastal_guarded(ctx, stick, nav, back_inland_angle, 0.25, side, desired_offset_px,
                                                 false, false, false, true, min_ocean_ratio, 0.10, 3, &dt_b, false, seg_ai);
            if (rb == GuardWalkStatus::Done) inland_walked_s += 0.25;
            else if (rb == GuardWalkStatus::OceanLost) inland_walked_s += std::clamp(dt_b, 0.10, 0.25);
            else if (rb == GuardWalkStatus::Stalled) inland_walked_s += std::clamp(dt_b, 0.0, 0.25);
            if (rb == GuardWalkStatus::Stopped || rb == GuardWalkStatus::OceanLost) return abort_and_recover();
        }

        double dt_in = 0.0;
        const auto rin = walk_coastal_guarded(ctx, stick, nav, inland_angle, inland_dur, side, desired_offset_px,
                                              false, false, false, true, min_ocean_ratio, 0.10, 3, &dt_in, false, seg_ai);
        if (rin == GuardWalkStatus::OceanLost) {
            inland_walked_s += std::clamp(dt_in, 0.35 * inland_dur, inland_dur);
            return abort_and_recover();
        }
        if (rin == GuardWalkStatus::Stopped) return abort_and_recover();

        bool inland_blocked_deep = false;
        if (rin != GuardWalkStatus::Done) {
            inland_walked_s += std::clamp(dt_in, 0.0, inland_dur);
            if (idx == 0) return abort_and_recover();
            inland_blocked_deep = true;
        } else {
            inland_walked_s += inland_dur;
        }

        if (idx <= 1) {
            (void)stick.drag_camera(inland_yaw, 0.0, 3, 0.015, false);
            nav::record_cam_drag_yaw(nav, inland_yaw);
            applied_yaw_dx += inland_yaw;
            ctx.clock->sleep_s(0.06);
            if (ctx.should_stop()) return 0;
        }

        const auto rf = walk_coastal_guarded(ctx, stick, nav, fwd_angle, fwd_dur, side, desired_offset_px,
                                             false, true, false, true, min_ocean_ratio, 0.12, 3, nullptr, false, seg_ai);
        if (rf == GuardWalkStatus::Stopped || rf == GuardWalkStatus::OceanLost) return abort_and_recover();
        if (rf == GuardWalkStatus::Done) {
            unwind_yaw();
            if (ctx.should_stop()) return 0;
            bool need_seaward = (idx >= 1);
            if (!need_seaward) {
                if (auto chk = ctx.frames->capture(); chk.ok()) {
                    const CoastalSceneSegment sc_chk = segment_coastal_scene(chk.value.view(), seg_ai, ctx.mapper);
                    const auto ca_chk = analyze_coastline(sc_chk.ocean.mask_small.view(), side, desired_offset_px);
                    const bool off_lane_inland =
                        ca_chk.ocean_ratio < 0.14 || !ca_chk.steer_err_x_720.has_value() ||
                        (side == OceanSide::Left && *ca_chk.steer_err_x_720 < -85.0) ||
                        (side == OceanSide::Right && *ca_chk.steer_err_x_720 > 85.0);
                    if (off_lane_inland) need_seaward = true;
                }
            }
            if (need_seaward) {
                return_seaward_after_bypass(ctx, stick, nav, side, desired_offset_px,
                                            (idx >= 1) ? 2.8 : 1.2, seg_ai);
            }
            return idx + 1;
        }
        if (inland_blocked_deep) return abort_and_recover();
    }
    return abort_and_recover();
}

} // namespace

// ---- PetitCoastalFishing（2D 距离场等高线纯追踪 + 凹湾门控 + 远海返岸 + S-curve 掉头） ----

PatrolFishingResult run_coastal_fishing(TaskContext& ctx, const PatrolFishingConfig& cfg) {
    PatrolFishingResult res{};
    if (!ctx.frames || !ctx.touch || !ctx.clock || !ctx.mapper) {
        res.ok = false;
        res.message = "缺少必要依赖";
        return res;
    }

    if (cfg.custom_stop && cfg.custom_target_catches <= 0 && cfg.custom_max_duration_minutes <= 0.0) {
        res.ok = false;
        res.message = "已启用自定义停止条件，但未设置有效的钓获条数或最长执行时长，海岸巡逻自动钓鱼安全停止";
        detail::emit_warn(ctx, res.message);
        return res;
    }

    VirtualJoystick stick(*ctx.touch, *ctx.mapper, *ctx.clock);
    nav::NavSession nav;
    nav::NavSessionOptions nav_opt{};
    nav_opt.use_cached_map = cfg.use_cached_map;
    nav_opt.island_id = cfg.island_id;
    (void)nav.try_attach(ctx, "coastal_fishing", nav_opt);
    nav::NavIdleGuard nav_idle_guard{&nav};
    // 对齐上游 b414e5a：开局加深俯视角锁定，避免手机低灵敏度压不到最俯视。
    (void)lock_top_down_pitch(ctx, stick, 6);

    IlluminantCache illum(IlluminantCache::kDefaultRefreshIntervalS);
    detail::HudFootprintsClaimState fp_state{};
    const double start_t = ctx.clock->now_s();
    const bool use_custom_stop = cfg.custom_stop;
    const int eff_max_catches = use_custom_stop ? cfg.custom_target_catches : cfg.max_catches;
    const double eff_patrol_minutes =
        use_custom_stop
            ? ((cfg.custom_max_duration_minutes > 0.0) ? cfg.custom_max_duration_minutes : 1440.0)
            : cfg.patrol_minutes;
    const double deadline = start_t + std::max(1.0, eff_patrol_minutes * 60.0);
    const bool one_way = (cfg.patrol_mode == "one_way" || cfg.patrol_mode == "single_pass");
    const bool use_contour_2d = (cfg.shore_mode != "legacy_1d");
    const double base_contour_offset = std::clamp(cfg.contour_offset_px_720, 45.0, 220.0);
    // 地图寻路仅用于开局从内陆走到海边；一旦抵达海岸立即停用地图干预，全程交给电脑端纯视觉+ONNX 算法巡海。
    bool coast_patrol_use_map_nav = nav.active();
    double last_hb_t = start_t;
    double last_water_log_t = -1e9;
    double last_call_check_t = -1e9;
    double last_friend_popup_t = -1e9;
    double last_dlg_check_t = -1e9;
    double last_pitch_t = start_t;
    bool auto_map_init_tried = false;
    auto side_cn = [](OceanSide sd) -> const char* {
        if (sd == OceanSide::Left) return "左侧";
        if (sd == OceanSide::Right) return "右侧";
        return "探测中";
    };
    const CoastalSegmenterAI* seg_ai =
        (cfg.use_onnx && ctx.coastal_ai != nullptr && ctx.coastal_ai->segmenter.ready())
            ? &ctx.coastal_ai->segmenter
            : nullptr;
    const FishDetectorOnnx* fish_ai =
        (cfg.use_onnx && ctx.coastal_ai != nullptr && ctx.coastal_ai->fish.ready())
            ? &ctx.coastal_ai->fish
            : nullptr;
    const bool has_reticle_ai =
        (cfg.use_onnx && ctx.coastal_ai != nullptr && ctx.coastal_ai->reticle.ready());
    const bool has_any_onnx = (seg_ai != nullptr || fish_ai != nullptr || has_reticle_ai ||
                               (cfg.use_onnx && ctx.nn_detect != nullptr));

    const std::string dur_note =
        (use_custom_stop && cfg.custom_max_duration_minutes <= 0.0)
            ? std::string("不限")
            : (std::to_string(static_cast<int>(std::lround(eff_patrol_minutes))) + "分钟");
    detail::emit_info(ctx, "开始海岸巡海钓鱼：模式=" + std::string(one_way ? "单程" : "往返") +
                               "，岸线=" + std::string(use_contour_2d ? "2D等高线" : "1D扫描线") +
                               "，时长=" + dur_note +
                               "，目标=" + (eff_max_catches > 0 ? (std::to_string(eff_max_catches) + "条") : std::string("不限")) +
                               "，ONNX=" + std::string(has_any_onnx ? "就绪" : "纯视觉") +
                               (has_any_onnx
                                    ? ("(seg=" + std::string(seg_ai ? "1" : "0") +
                                       ",fish=" + std::string(fish_ai ? "1" : "0") +
                                       ",reticle=" + std::string(has_reticle_ai ? "1" : "0") + ")")
                                    : std::string()) +
                               (cfg.auto_claim_footprints ? " + 自动领足迹" : ""));

    OceanSide side = OceanSide::None;
    bool startup_coast_checked = false;
    bool startup_rod_checked = false;
    double last_rod_equip_t = -1e9;
    std::optional<double> prev_ahead_x;
    double last_steer_input = 0.0;
    double contour_bump_boost_until = -1e9;
    double glide_until = -1e9;
    int lost_coast_streak = 0;
    int boulder_streak = 0;
    int pier_seen_ticks = 0;
    double pier_bypass_cooldown_until = -1e9;
    int stall_ticks = 0;
    int bypass_stage = 0;
    double last_motion_t = start_t;
    double last_turn_t = -1e9;
    double walk_yaw_accum_dx = 0.0;
    double walk_time_s = 0.0;
    double last_inland_nudge_walk_s = -1e9;
    int quick_stall_streak = 0;
    double last_stall_walk_s = -1e9;
    bool prev_tick_walked = false;
    double prev_tick_t = start_t;
    int short_turns = 0;
    struct PlaceHistorySample {
        double walk_time = 0.0;
        ShoreFeatures feat;
    };
    std::vector<PlaceHistorySample> place_history;
    double last_place_sample_walk = -1e9;
    bool place_warned = false;
    double stall_grace_until = start_t;
    Image prev_frame;
    NavMotionTracker nav_trk;
    nav_trk.init(nav, start_t);
    std::optional<Point> exclude_xy;

    auto do_turn_around = [&]() {
        stick.release_move();
        nav_trk.flush_yaw();
        const double now = ctx.clock->now_s();
        if (now - last_turn_t < 11.0 && ++short_turns >= 2) {
            detail::emit_warn(ctx, "连续短距掉头，执行内陆乒乓脱困……");
            const double inland_angle = (side == OceanSide::Left) ? 0.0 : VirtualJoystick::kPi;
            if (!ctx.should_stop()) {
                (void)stick.step_move(VirtualJoystick::kPi * 0.5, 1.0, 0.95);
                nav::record_kinematic_step(nav, VirtualJoystick::kPi * 0.5, 1.0, 0.95);
            }
            if (!ctx.should_stop()) {
                (void)stick.step_move(inland_angle, 1.0, 0.55);
                nav::record_kinematic_step(nav, inland_angle, 1.0, 0.55);
            }
            if (!ctx.should_stop()) {
                const double yaw_dx = (side == OceanSide::Left) ? 260.0 : -260.0;
                (void)stick.drag_camera(yaw_dx, 0.0, 4, 0.015, false);
                nav::record_cam_drag_yaw(nav, yaw_dx);
            }
            if (!ctx.should_stop()) {
                (void)stick.step_move(-VirtualJoystick::kPi * 0.5, 1.0, 1.1);
                nav::record_kinematic_step(nav, -VirtualJoystick::kPi * 0.5, 1.0, 1.1);
            }
            short_turns = 0;
        } else if (side != OceanSide::None) {
            // 手机触控水平转镜灵敏度 ~0.24 deg/px（约为电脑鼠标 2.2 倍）：按移动端缩放 S-curve 步长，
            // 避免掉头过冲 210° 朝向内陆或在 4.8s 提前超时。
            SmoothTurnConfig tcfg{};
            tcfg.ramp_end_dx = 120;
            tcfg.ramp_min_dx = 55;
            tcfg.ramp_max_dx = 75;
            tcfg.cruise_end_dx = 420;
            tcfg.cruise_dx = 85;
            tcfg.late_search_dx = 70;
            tcfg.converge_start_dx = 360;
            tcfg.min_turn_dx = 340;
            tcfg.max_total_dx = 1350;
            tcfg.max_duration_s = 10.0;
            tcfg.max_ahead_water = 0.35;
            SmoothTurnServo servo(side, tcfg, /*close_to_rock=*/true);
            OceanSide locked = OceanSide::None;
            for (int iter = 0; iter < 24 && !ctx.should_stop(); ++iter) {
                OceanSide obs_side = OceanSide::None;
                double oc_ratio = 0.0;
                bool has_ahead = false;
                std::optional<double> steer_err;
                double ahead_w = 0.0;
                if (iter > 0) {
                    if (auto c = ctx.frames->capture(); c.ok()) {
                        const CoastalSceneSegment sc_t = segment_coastal_scene(c.value.view(), seg_ai, ctx.mapper);
                        const OceanSegmentResult& oc = sc_t.ocean;
                        obs_side = detect_ocean_side(oc.mask_small.view());
                        const auto ca = analyze_coastline(oc.mask_small.view(), servo.target_side(), cfg.offset_px_720);
                        oc_ratio = ca.ocean_ratio;
                        has_ahead = ca.has_ahead_coast;
                        steer_err = ca.steer_err_x_720;
                        ahead_w = ca.ahead_corridor_water_ratio;
                    }
                }
                const auto step = servo.step(ctx.clock->now_s(), obs_side, oc_ratio, has_ahead, steer_err, ahead_w);
                if (step.action == SmoothTurnAction::Backoff) {
                    (void)stick.step_move(VirtualJoystick::kPi * 0.5, 1.0, step.backoff_s);
                    if (coast_patrol_use_map_nav) {
                        nav::record_kinematic_step(nav, VirtualJoystick::kPi * 0.5, 1.0, step.backoff_s);
                    }
                    continue;
                }
                if (step.action == SmoothTurnAction::Yaw || step.action == SmoothTurnAction::Rollback) {
                    if (step.yaw_dx != 0) {
                        (void)stick.drag_camera(static_cast<double>(step.yaw_dx), 0.0, 3, 0.014, false);
                        if (coast_patrol_use_map_nav) {
                            nav::record_cam_drag_yaw(nav, static_cast<double>(step.yaw_dx));
                        }
                    }
                    ctx.clock->sleep_s(0.08);
                    continue;
                }
                if (step.action == SmoothTurnAction::Locked) {
                    locked = step.target_side;
                }
                break;
            }
            if (locked != OceanSide::None) {
                side = locked;
            } else if (!ctx.should_stop() && (deadline - ctx.clock->now_s()) >= 3.5) {
                // 对齐电脑端 coastal_fishing.py:4068：掉头未锁到对岸海面时严禁盲走，立即在原地 360° 扫海定位海岸。
                detail::emit_info(ctx, "S-curve 掉头未直接锁到对岸，立即原地 360° 扫海定位海岸……");
                OceanSide scanned_side = (side == OceanSide::Left) ? OceanSide::Right : OceanSide::Left;
                bool found_coast = scan_360_in_place(ctx, stick, nav, deadline, /*raised=*/false, scanned_side,
                                                     cfg.offset_px_720, seg_ai);
                if (!found_coast && !ctx.should_stop() && ctx.clock->now_s() < deadline) {
                    found_coast = scan_360_in_place(ctx, stick, nav, deadline, /*raised=*/true, scanned_side,
                                                    cfg.offset_px_720, seg_ai);
                }
                side = found_coast ? scanned_side
                                   : ((side == OceanSide::Left) ? OceanSide::Right : OceanSide::Left);
            } else {
                side = (side == OceanSide::Left) ? OceanSide::Right : OceanSide::Left;
            }
        }
        ++res.turnarounds;
        detail::emit_info(ctx, "海岸掉头完成（累计 " + std::to_string(res.turnarounds) +
                                   " 次），当前海面在" + side_cn(side));
        last_turn_t = ctx.clock->now_s();
        lost_coast_streak = 0;
        stall_ticks = 0;
        bypass_stage = 0;
        boulder_streak = 0;
        pier_seen_ticks = 0;
        walk_yaw_accum_dx = 0.0;
        quick_stall_streak = 0;
        last_stall_walk_s = -1e9;
        nav_trk.recovery_stalls = 0;
        nav_trk.recovery_cooldown_until = -1e9;
        place_history.clear();
        place_warned = false;
        last_place_sample_walk = walk_time_s;
        stall_grace_until = ctx.clock->now_s() + 2.0;
        prev_ahead_x.reset();
        nav_trk.reset(ctx.clock->now_s());
    };

    while (ctx.clock->now_s() < deadline && !ctx.should_stop()) {
        if (detail::poll_thermal_and_check_pause(ctx)) {
            res.ok = false;
            res.message = "温控暂停，停止海岸巡海钓鱼";
            break;
        }
        if (eff_max_catches > 0 && res.total_catches >= eff_max_catches) {
            res.message = "已达目标上鱼数（" + std::to_string(res.total_catches) + " 条）";
            detail::emit_info(ctx, "已满足停止条件（" + res.message + "），海岸巡海钓鱼安全收尾");
            break;
        }

        auto cap = ctx.frames->capture();
        if (!cap.ok()) { res.ok = false; res.message = "截屏失败: " + cap.error; break; }
        const ImageView fv = cap.value.view();
        const double now = ctx.clock->now_s();
        if (prev_tick_walked) {
            walk_time_s += std::clamp(now - prev_tick_t, 0.0, 1.0);
        }
        prev_tick_t = now;
        prev_tick_walked = false;
        bool did_nav_recovery = false;
        bool nav_did_discrete_step = false;
        bool commanded_walk = false;
        double walk_angle = -VirtualJoystick::kPi * 0.5;
        double walk_mag = 0.0;
        if (coast_patrol_use_map_nav) {
            nav_trk.begin_tick(cap.value, now);
        }

        if (detail::dismiss_incoming_call_if_present(ctx, fv, last_call_check_t, 1.5) && !stick.is_multitouch()) {
            stick.release_move();
        }
        if (detail::dismiss_friend_summary_if_present(ctx, fv, last_friend_popup_t, 1.2)) {
            stick.release_move();
            (void)lock_top_down_pitch(ctx, stick, 4);
            last_pitch_t = ctx.clock->now_s();
            prev_frame = {};
            if (coast_patrol_use_map_nav) nav_trk.reset(last_pitch_t);
            continue;
        }
        if ((now - last_dlg_check_t) >= 3.0) {
            last_dlg_check_t = now;
            const auto rec = recover_from_accidental_dialogue(ctx, &stick, 12.0, /*relock_pitch_after=*/true, &fv);
            if (rec.was_blocked) {
                last_pitch_t = ctx.clock->now_s();
                prev_frame = {};
                nav_trk.reset(last_pitch_t);
                continue;
            }
        }
        if ((now - last_pitch_t) >= 12.0) {
            (void)stick.drag_camera(0.0, 110.0, 3, 0.012, /*resume_move=*/true);
            last_pitch_t = now;
        }
        if (check_bag_full(ctx, fv)) {
            res.message = "背包已满或工具损坏，停止海岸巡海钓鱼";
            detail::emit_warn(ctx, res.message);
            break;
        }
        if (!ensure_stamina_ok(ctx, stick, fv, cfg.auto_eat, res.eat_attempts)) {
            res.message = "体力不足且无法自动补食，停止海岸巡海";
            detail::emit_warn(ctx, res.message);
            break;
        }
        // 开局自动确认手持钓竿（手机端长按工具钮 0.65s 展开切换），并按配置先顺手领取右上角「络米足迹」奖励。
        if (!startup_rod_checked) {
            startup_rod_checked = true;
            if (ctx.hud_probe && !ctx.hud_probe->is_rod_equipped(fv, *ctx.mapper)) {
                stick.release_move();
                detail::ensure_rod_equipped(ctx, fv);
                prev_frame = {};
                if (coast_patrol_use_map_nav) nav_trk.reset(ctx.clock->now_s());
                continue;
            }
            if (cfg.auto_claim_footprints && !ctx.should_stop()) {
                stick.release_move();
                const auto fp_r = detail::maybe_claim_hud_footprints(ctx, fv, fp_state);
                res.footprints_claimed = fp_state.total_claimed;
                if (fp_r.triggered && !ctx.should_stop()) {
                    (void)lock_top_down_pitch(ctx, stick, 4);
                    last_pitch_t = ctx.clock->now_s();
                    prev_frame = {};
                    if (coast_patrol_use_map_nav) nav_trk.reset(last_pitch_t);
                    continue;
                }
            }
        }

        const CoastalSceneSegment scene = segment_coastal_scene(fv, seg_ai, ctx.mapper);
        const OceanSegmentResult& ocean = scene.ocean;
        const Image& pier_mask = scene.pier_mask_small;
        // 首帧若位于内陆（无明显海面）：优先执行 auto_nav_to_coast 走到海边；
        // 一旦抵达海边（或开局已在海边），立即停用离线地图寻路干预，全程使用电脑端纯视觉+ONNX 巡海算法。
        if (!startup_coast_checked) {
            startup_coast_checked = true;
            double startup_ocean_ratio = ocean.ocean_ratio;
            bool ran_auto_nav = false;
            bool arrived_via_nav = false;
            if (cfg.auto_nav_to_coast && startup_ocean_ratio < 0.10) {
                const double rem_s = std::max(0.0, deadline - ctx.clock->now_s());
                const double coast_timeout_s = std::min(60.0, std::max(1.5, rem_s * 0.55));
                if (cfg.use_cached_map && cfg.patrol_minutes >= 0.10) {
                    (void)ensure_island_map_ready(
                        ctx, nav, "coastal_fishing", nav_opt, /*require_valid_ocean=*/true, &auto_map_init_tried);
                }
                if (nav.active() && cfg.patrol_minutes >= 0.10) {
                    ran_auto_nav = true;
                    detail::emit_info(ctx, "开局未检测到海面，先使用离线地图自动寻路前往海边……");
                    const auto cn = nav.navigate_to_coast(
                        ctx, stick, coast_timeout_s,
                        /*allow_uncached_map_fallback=*/(cfg.patrol_minutes >= 0.50));
                    arrived_via_nav = cn.arrived;
                    detail::emit_info(ctx, cn.arrived ? "已抵达海岸，切回电脑端纯视觉+ONNX 巡海算法（停用地图寻路干预）"
                                                      : ("自动前往海边未完全抵达，继续巡海：" + cn.message));
                    (void)lock_top_down_pitch(ctx, stick, 4);
                    last_pitch_t = ctx.clock->now_s();
                    prev_frame = {};
                    side = OceanSide::None;
                    nav_trk.reset(ctx.clock->now_s());
                } else if (!nav.active() && cfg.patrol_minutes >= 0.50) {
                    ran_auto_nav = true;
                    detail::emit_info(ctx, "开局未检测到海面且无地图缓存，先按大地图朝向自动前往海边……");
                    const auto cn = nav.navigate_to_coast(
                        ctx, stick, coast_timeout_s, /*allow_uncached_map_fallback=*/true);
                    arrived_via_nav = cn.arrived;
                    detail::emit_info(ctx, cn.arrived ? "已抵达海岸，切回电脑端纯视觉+ONNX 巡海算法（停用地图寻路干预）"
                                                      : ("自动前往海边未完全抵达，继续巡海：" + cn.message));
                    (void)lock_top_down_pitch(ctx, stick, 4);
                    last_pitch_t = ctx.clock->now_s();
                    prev_frame = {};
                    side = OceanSide::None;
                    nav_trk.reset(ctx.clock->now_s());
                }
                if (ran_auto_nav && !ctx.should_stop() && ctx.clock->now_s() < deadline) {
                    if (auto post_cap = ctx.frames->capture(); post_cap.ok() && !post_cap.value.empty()) {
                        startup_ocean_ratio =
                            segment_coastal_scene(post_cap.value.view(), seg_ai, ctx.mapper).ocean.ocean_ratio;
                    }
                }
            }
            if (arrived_via_nav || startup_ocean_ratio >= 0.06) {
                if (coast_patrol_use_map_nav && !arrived_via_nav) {
                    detail::emit_info(ctx, "开局已处于海岸视野，使用电脑端纯视觉+ONNX 算法巡海（不启用地图寻路干预）");
                }
                coast_patrol_use_map_nav = false;
            }
            const bool skip_short_nav_startup =
                nav.active() && cfg.auto_nav_to_coast && (cfg.patrol_minutes < 0.10);
            if (!ctx.should_stop() && !skip_short_nav_startup &&
                startup_ocean_ratio < 0.06 && (deadline - ctx.clock->now_s() >= 3.5)) {
                detail::emit_info(ctx, "开局视野未见海面，执行原地 360° 扫海定位海岸……");
                bool locked = scan_360_in_place(ctx, stick, nav, deadline, /*raised=*/false, side, cfg.offset_px_720, seg_ai);
                if (!locked && !ctx.should_stop() && ctx.clock->now_s() < deadline) {
                    detail::emit_info(ctx, "常规视角未见海面，抬头分级 360° 扫海定位远海……");
                    locked = scan_360_in_place(ctx, stick, nav, deadline, /*raised=*/true, side, cfg.offset_px_720, seg_ai);
                }
                if (locked) {
                    coast_patrol_use_map_nav = false;
                    detail::emit_info(ctx, std::string("开局 360° 扫海锁定海岸：海面在") + side_cn(side) +
                                               "，切回电脑端纯视觉+ONNX 算法巡海");
                }
                prev_frame = {};
                if (coast_patrol_use_map_nav) nav_trk.reset(ctx.clock->now_s());
                continue;
            }
            if (ran_auto_nav) {
                continue;
            }
        }

        // 木码头障碍分析与近海白浪扩展：steer_ocean_mask 仅喂给岸线/等高线转向与码头绕行，严禁污染鱼影检测。
        const PierObstacleState pier_state = analyze_pier_obstacle(pier_mask.view());
        Image steer_ocean_mask;
        if (ocean.ocean_ratio >= 0.03) {
            steer_ocean_mask = extend_ocean_with_surf(fv, ocean.mask_small.view(), pier_mask.view());
        }
        const ImageView steer_mask_view =
            steer_ocean_mask.empty() ? ocean.mask_small.view() : steer_ocean_mask.view();

        if (side == OceanSide::None) {
            side = detect_ocean_side(steer_mask_view);
            if (side != OceanSide::None) {
                if (coast_patrol_use_map_nav && ocean.ocean_ratio >= 0.06) {
                    coast_patrol_use_map_nav = false;
                }
                detail::emit_info(ctx, std::string("锁定海岸方向：海面在") + side_cn(side));
            }
        }
        if (now - last_hb_t >= 15.0) {
            last_hb_t = now;
            detail::emit_info(ctx, "巡海推进中（" + std::to_string(static_cast<int>(std::lround(now - start_t))) +
                                       "s｜海面在" + side_cn(side) + "）：上鱼 " + std::to_string(res.total_catches) +
                                       " / 抛竿 " + std::to_string(res.casts_attempted) +
                                       " / 鱼影 " + std::to_string(res.fish_sighted) +
                                       " / 掉头 " + std::to_string(res.turnarounds) +
                                       " / 绕障 " + std::to_string(res.obstacle_bypasses) +
                                       (res.footprints_claimed > 0
                                            ? (" / 足迹 " + std::to_string(res.footprints_claimed))
                                            : std::string()));
        }
        const auto coast = analyze_coastline(steer_mask_view, side, cfg.offset_px_720);

        // 0. 仅在尚未抵达海岸、仍处于地图返海过渡态时允许地图区域检查；抵达海边后全程使用电脑端纯视觉+ONNX 巡海。
        bool out_of_zone = false;
        if (coast_patrol_use_map_nav && nav.active()) {
            const nav::Pose2D pose = nav.pose();
            out_of_zone = nav.has_zone_constraints("coastal_fishing") &&
                          !nav.is_point_allowed(static_cast<float>(pose.x), static_cast<float>(pose.y), "coastal_fishing");
            if (out_of_zone && !nav_trk.prev_out_of_zone) {
                nav_trk.recovery_cooldown_until = -1e9;
                nav_trk.recovery_stalls = 0;
            }
            nav_trk.prev_out_of_zone = out_of_zone;
            if (out_of_zone && now >= nav_trk.recovery_cooldown_until) {
                did_nav_recovery = true;
                bool arrived = false;
                if (nav::try_nav_shore_recovery(ctx, stick, nav, cap.value, nav_trk.prev_frame, "coastal_fishing",
                                                nav.is_stalled(), lost_coast_streak >= 6,
                                                (lost_coast_streak < 6 && bypass_stage == 0),
                                                nav_trk.recovery_stalls, arrived)) {
                    if (arrived) {
                        lost_coast_streak = 0;
                        bypass_stage = 0;
                        stall_ticks = 0;
                        glide_until = -1e9;
                    }
                    prev_frame = {};
                    nav_trk.reset(ctx.clock->now_s());
                    continue;
                }
                const nav::Pose2D post_p = nav.pose();
                out_of_zone = nav.has_zone_constraints("coastal_fishing") &&
                              !nav.is_point_allowed(static_cast<float>(post_p.x), static_cast<float>(post_p.y), "coastal_fishing");
                if (out_of_zone) nav_trk.recovery_cooldown_until = now + 1.0;
            }
        }

        // 1. 鱼影检测 + 瞄准抛竿（含 #53 体力中断收竿补食原地重锁，接入 FishDetectorOnnx 与码头掩膜剔除）。
        // 启用 fish_det.onnx 时，由 detect_fish_shadows 内部按「深海 ∪ 亮青绿赶海浅滩」门控过滤内陆，
        // 避免站在南部赶海浅滩、远海占比 < 0.04 时漏检脚边浅水鱼影。
        if (!out_of_zone && (ocean.ocean_ratio >= 0.03 || fish_ai != nullptr)) {
            const auto fishes = detect_fish_shadows(fv, *ctx.mapper, &ocean, ctx.nn_detect,
                                                    ctx.fish_detector, cfg.use_onnx,
                                                    exclude_xy, cfg.target_quality,
                                                    fish_ai, pier_mask.view());
            if (!fishes.empty()) {
                res.fish_sighted += static_cast<int>(fishes.size());
                pier_seen_ticks = 0;
                stick.release_move();
                if (ctx.hud_probe && !ctx.hud_probe->is_rod_equipped(fv, *ctx.mapper)) {
                    // 先排查是否因上一次抛竿未收线导致右侧工具栏隐藏，再在 15s 冷却外补掏钓竿（防死循环）。
                    if (retract_if_line_still_active(ctx, fv, 0.12)) {
                        prev_frame = {};
                        nav_trk.reset(ctx.clock->now_s());
                        continue;
                    }
                    if ((ctx.clock->now_s() - last_rod_equip_t) >= 15.0) {
                        last_rod_equip_t = ctx.clock->now_s();
                        detail::ensure_rod_equipped(ctx, fv);
                        prev_frame = {};
                        nav_trk.reset(ctx.clock->now_s());
                        continue;
                    }
                }
                if (nav.active()) nav.publish_state("fishing", std::nullopt, {}, false);
                FishShadow target = fishes.front();
                auto reacquire_fn = [&](const ImageView& rf) {
                    const CoastalSceneSegment rsc = segment_coastal_scene(rf, seg_ai, ctx.mapper);
                    return detect_fish_shadows(rf, *ctx.mapper, &rsc.ocean, ctx.nn_detect,
                                               ctx.fish_detector, cfg.use_onnx,
                                               std::nullopt, cfg.target_quality,
                                               fish_ai, rsc.pier_mask_small.view());
                };
                // 闭环转屏使画面中心对准鱼影正前方，并轻推左摇杆让角色面向鱼影；钓完按累计转角原路回正。
                double pre_aim_cam_dx = 0.0;
                center_camera_on_fish(ctx, stick, target, reacquire_fn, pre_aim_cam_dx,
                                      /*max_total_cam_dx=*/520.0, /*max_iters=*/3);
                if (coast_patrol_use_map_nav && std::abs(pre_aim_cam_dx) >= 1.0) {
                    nav::record_cam_drag_yaw(nav, pre_aim_cam_dx);
                }
                detail::emit_info(ctx, "发现 " + std::to_string(fishes.size()) + " 条海鱼影，停步瞄准 (" +
                                           std::to_string(target.cx) + "," + std::to_string(target.cy) + ")……");
                const double cam_before_attempt = pre_aim_cam_dx;
                const auto f_res = attempt_fish_with_stamina_retry(
                    ctx, stick, cfg, illum, res, last_call_check_t, target,
                    /*strict_hit=*/(ctx.vision && ctx.vision->bobber.has_templates()),
                    /*cancel_down=*/false, side, reacquire_fn,
                    /*guard_competitor=*/false, {}, deadline, &pre_aim_cam_dx);
                if (coast_patrol_use_map_nav && std::abs(pre_aim_cam_dx - cam_before_attempt) >= 1.0) {
                    nav::record_cam_drag_yaw(nav, pre_aim_cam_dx - cam_before_attempt);
                }
                if (f_res == FishAttemptResult::StaminaStop) {
                    res.message = "抛竿中体力耗尽且无法自动补食，停止海岸巡海";
                    detail::emit_warn(ctx, res.message);
                    break;
                }
                if (f_res == FishAttemptResult::Aborted) {
                    if (!res.ok) break;
                    break;
                }
                if (f_res == FishAttemptResult::Caught) {
                    exclude_xy.reset();
                    if (coast_patrol_use_map_nav && nav.active()) nav.notify_event_completed();
                } else {
                    exclude_xy = Point{target.cx, target.cy};
                }
                if (!ctx.should_stop()) {
                    if (std::abs(pre_aim_cam_dx) >= 15.0) {
                        (void)stick.drag_camera(-pre_aim_cam_dx, 0.0, 6, 0.025, /*resume_move=*/false);
                        if (coast_patrol_use_map_nav) nav::record_cam_drag_yaw(nav, -pre_aim_cam_dx);
                    }
                    (void)recover_from_accidental_dialogue(ctx, &stick, 6.0, /*relock_pitch_after=*/false);
                    (void)lock_top_down_pitch(ctx, stick, 4);
                    last_pitch_t = ctx.clock->now_s();
                    // 对齐上游 4abccee：成功收竿回到主界面后检查右上角「络米足迹」角标并顺手领奖。
                    if (f_res == FishAttemptResult::Caught && cfg.auto_claim_footprints &&
                        !ctx.should_stop() && ctx.clock->now_s() < deadline &&
                        (eff_max_catches <= 0 || res.total_catches < eff_max_catches)) {
                        if (auto fc = ctx.frames->capture(); fc.ok() && !fc.value.empty()) {
                            const auto fp_r = detail::maybe_claim_hud_footprints(ctx, fc.value.view(), fp_state);
                            res.footprints_claimed = fp_state.total_claimed;
                            if (fp_r.triggered && !ctx.should_stop()) {
                                (void)lock_top_down_pitch(ctx, stick, 4);
                                last_pitch_t = ctx.clock->now_s();
                            }
                        }
                    }
                }
                last_hb_t = ctx.clock->now_s();
                place_history.clear();
                place_warned = false;
                stall_grace_until = last_hb_t + 2.2;
                prev_frame = {};
                if (coast_patrol_use_map_nav) nav_trk.reset(ctx.clock->now_s());
                continue;
            }
        }

        // 2. 跳跃提示即时响应。
        if (JumpPromptDetector::is_visible(fv, *ctx.mapper)) {
            (void)stick.tap_slot("jump_button", 0.04);
        }

        // 2b. 木码头主动斜前绕障与浅水安全移交（参照上游 coastal_fishing.py 连续 2 帧确认，并支持已踩坡道先斜退下坡）。
        if (pier_state.detected && side != OceanSide::None && now >= pier_bypass_cooldown_until) {
            if (++pier_seen_ticks >= 2) {
                pier_seen_ticks = 0;
                stick.release_move();
                nav_trk.flush_yaw();
                detail::emit_info(ctx, "连续 2 帧检测到前方木码头障碍（前方 " +
                                           std::to_string(pier_state.ahead_px / 1000) + "k，脚下 " +
                                           std::to_string(pier_state.near_feet_px / 1000) +
                                           "k），启动斜前绕码头状态机……");
                const bool bypassed = bypass_pier_obstacle(
                    ctx, stick, nav, side, cfg.offset_px_720, deadline, pier_state.near_feet_px, seg_ai);
                pier_bypass_cooldown_until = ctx.clock->now_s() + 10.0;
                if (ctx.should_stop()) break;
                if (bypassed) {
                    ++res.obstacle_bypasses;
                    if (use_contour_2d) {
                        contour_bump_boost_until = ctx.clock->now_s() + 3.5;
                    }
                    stall_ticks = 0;
                    boulder_streak = 0;
                    lost_coast_streak = 0;
                    glide_until = -1e9;
                    prev_ahead_x.reset();
                    prev_frame = {};
                    nav_trk.reset(ctx.clock->now_s());
                    continue;
                }
                if (ctx.clock->now_s() >= deadline) break;
                if (one_way) {
                    res.message = "单程遇木码头绕行受阻结束";
                    break;
                }
                // 绕桥/木码头受阻时严禁直接原地掉头：先尝试深内陆 3 阶绕行跨过桥体（允许桥基短暂遮海），仍无法通过再掉头。
                detail::emit_info(ctx, "木码头直绕未完全通过，改走深内陆绕桥走廊……");
                const int bridge_inland = try_inland_bypass_with_recovery(
                    ctx, stick, nav, side, cfg.offset_px_720, /*max_stages=*/3, /*min_ocean_ratio=*/0.0, seg_ai);
                if (bridge_inland > 0) {
                    ++res.obstacle_bypasses;
                    bypass_stage = bridge_inland;
                    if (use_contour_2d) contour_bump_boost_until = ctx.clock->now_s() + 4.0;
                    stall_ticks = 0;
                    boulder_streak = 0;
                    lost_coast_streak = 0;
                    glide_until = -1e9;
                    prev_ahead_x.reset();
                    prev_frame = {};
                    nav_trk.reset(ctx.clock->now_s());
                    detail::emit_info(ctx, "深内陆绕桥成功（第 " + std::to_string(bridge_inland) + " 阶），继续巡海");
                    continue;
                }
                detail::emit_warn(ctx, "木码头绕行与深内陆绕桥均受阻，执行 S-curve 掉头远离障碍");
                do_turn_around();
                prev_frame = {};
                continue;
            }
        } else {
            pier_seen_ticks = 0;
        }

        // 3. 巨型礁石墙旧版启发式仅保留给纯 1D 无 ONNX 兼容回退；
        // 电脑端 2D 等高线 / ONNX 模式完全由等高线追踪 + 木码头状态机 + 陆地帧差卡死检测驱动，避免浅滩误判掉头。
        if (!use_contour_2d && !scene.from_onnx && pier_state.total_px < 2500 &&
            has_ahead_boulder_wall(fv, steer_mask_view)) {
            if (++boulder_streak >= 4) {
                if (one_way) { res.message = "单程到达礁石尽头"; break; }
                detail::emit_info(ctx, "1D 兼容模式连续 4 拍检测到前方礁石墙，执行 S-curve 掉头");
                do_turn_around();
                prev_frame = {};
                continue;
            }
        } else {
            boulder_streak = 0;
        }

        // 4. 2D 距离场等高线规划 + 丢海远海返岸 / 过桥盲走。
        const double contour_offset = base_contour_offset + ((now < contour_bump_boost_until) ? 65.0 : 0.0);
        const std::optional<Contour2DPlan> contour_plan =
            (use_contour_2d && coast.ocean_ratio >= 0.03 && side != OceanSide::None)
                ? plan_coastal_contour_2d(steer_mask_view, side, pier_mask.view(), contour_offset)
                : std::nullopt;

        const auto glide = evaluate_bridge_glide(coast, prev_ahead_x);
        const bool contour_or_1d_lost =
            (coast.ocean_ratio < 0.03) || (!contour_plan.has_value() && glide.should_glide);

        if (glide.abort_water_ahead && !contour_plan.has_value()) {
            glide_until = -1e9;
            const double away = (side == OceanSide::Left) ? 185.0 : -185.0;
            (void)stick.drag_camera(away, 0.0, 3, 0.015);
            if (nav.active()) nav_trk.pending_cam_dx += away;
            if (now - last_water_log_t >= 5.0) {
                last_water_log_t = now;
                detail::emit_info(ctx, "前方涉水风险，自动向内陆修正航向");
            }
        } else if (contour_or_1d_lost) {
            ++lost_coast_streak;
            // 远海地平线返岸（686881e / 295341d）：首拍丢失巡逻带海面但顶部远海 >=0.08 时直行贴海，不盲转。
            if (lost_coast_streak == 1 && coast.horizon_ocean_ratio >= 0.08) {
                stick.release_move();
                const auto hr = walk_coastal_guarded(ctx, stick, nav, -VirtualJoystick::kPi * 0.5, 2.2,
                                                     side, cfg.offset_px_720,
                                                     /*stop_on_ocean=*/true, /*stop_on_front_ocean=*/true,
                                                     /*stop_on_shore_lane=*/false, /*stop_if_ocean_lost=*/false,
                                                     0.075, 0.12, 3, nullptr, false, seg_ai);
                if (hr == GuardWalkStatus::Stopped) break;
                if (hr == GuardWalkStatus::Ocean) {
                    lost_coast_streak = 0;
                    glide_until = -1e9;
                    prev_frame = {};
                    const double align_dx = (side == OceanSide::Left) ? 260.0 : -260.0;
                    (void)stick.drag_camera(align_dx, 0.0, 4, 0.015, false);
                    nav::record_cam_drag_yaw(nav, align_dx);
                    detail::emit_info(ctx, "检测到前方远处海面，已直行贴回海岸线继续巡逻");
                    nav_trk.reset(ctx.clock->now_s());
                    continue;
                }
            }
            // 仅在真正过窄桥且仍有边缘水色时短时滑行 1.2s；彻底无海（ocean_ratio < 0.03）时立刻停步，严禁盲走冲入内陆！
            if (glide.should_glide && coast.ocean_ratio >= 0.015) {
                if (glide_until < now) glide_until = now + 1.2;
            } else {
                glide_until = -1e9;
                stick.release_move();
            }
            if (coast_patrol_use_map_nav && nav.active() && !did_nav_recovery && lost_coast_streak >= 6 &&
                now >= nav_trk.recovery_cooldown_until) {
                did_nav_recovery = true;
                nav_trk.flush_yaw();
                bool arrived = false;
                if (nav::try_nav_shore_recovery(ctx, stick, nav, cap.value, nav_trk.prev_frame, "coastal_fishing",
                                                nav.is_stalled(), /*target_missing=*/true,
                                                /*out_of_zone_only=*/false, nav_trk.recovery_stalls, arrived)) {
                    if (arrived) {
                        lost_coast_streak = 0;
                        bypass_stage = 0;
                        stall_ticks = 0;
                        glide_until = -1e9;
                    }
                    prev_frame = {};
                    nav_trk.reset(ctx.clock->now_s());
                    continue;
                }
                nav_trk.recovery_cooldown_until = now + 1.0;
            }
            if (lost_coast_streak == 3 && (deadline - ctx.clock->now_s() >= 3.5)) {
                stick.release_move();
                nav_trk.flush_yaw();
                detail::emit_info(ctx, "连续 3 拍视野无海面，原地停步执行 360° 扫海重新寻海……");
                bool locked = scan_360_in_place(ctx, stick, nav, deadline, /*raised=*/false, side, cfg.offset_px_720, seg_ai);
                if (!locked && !ctx.should_stop() && ctx.clock->now_s() < deadline) {
                    detail::emit_info(ctx, "常规扫海未见海面，尝试抬头分级 360° 扫海……");
                    locked = scan_360_in_place(ctx, stick, nav, deadline, /*raised=*/true, side, cfg.offset_px_720, seg_ai);
                }
                if (ctx.should_stop()) break;
                if (locked) {
                    lost_coast_streak = 0;
                    glide_until = -1e9;
                    stall_ticks = 0;
                    boulder_streak = 0;
                    place_history.clear();
                    place_warned = false;
                    stall_grace_until = ctx.clock->now_s() + 2.0;
                    prev_ahead_x.reset();
                    prev_frame = {};
                    detail::emit_info(ctx, std::string("丢海 360° 扫海重新锁定海岸：海面在") + side_cn(side));
                    if (coast_patrol_use_map_nav) nav_trk.reset(ctx.clock->now_s());
                    continue;
                }
                prev_frame = {};
                if (coast_patrol_use_map_nav) nav_trk.reset(ctx.clock->now_s());
            }
            if (lost_coast_streak >= 14) {
                if (one_way) { res.message = "单程海岸线结束"; break; }
                detail::emit_info(ctx, "连续 14 拍丢失海岸线，执行 S-curve 掉头返回海岸");
                do_turn_around();
                prev_frame = {};
                continue;
            }
        } else {
            lost_coast_streak = 0;
            glide_until = -1e9;
            prev_ahead_x = coast.ahead_edge_x_720;
            if (bypass_stage == 0 && !out_of_zone) {
                nav_trk.recovery_stalls = 0;
                nav_trk.recovery_cooldown_until = -1e9;
            }
        }

        if (coast_patrol_use_map_nav && nav.active() && !did_nav_recovery && bypass_stage >= 1 &&
            now >= nav_trk.recovery_cooldown_until) {
            did_nav_recovery = true;
            nav_trk.flush_yaw();
            bool arrived = false;
            if (nav::try_nav_shore_recovery(ctx, stick, nav, cap.value, nav_trk.prev_frame, "coastal_fishing",
                                            nav.is_stalled(), lost_coast_streak >= 6,
                                            /*out_of_zone_only=*/false, nav_trk.recovery_stalls, arrived)) {
                if (arrived) {
                    bypass_stage = 0;
                    stall_ticks = 0;
                    lost_coast_streak = 0;
                    glide_until = -1e9;
                }
                prev_frame = {};
                nav_trk.reset(ctx.clock->now_s());
                continue;
            }
            nav_trk.recovery_cooldown_until = now + 1.0;
        }

        if (nav.active()) nav.publish_state("patrol_coast", std::nullopt, {}, false);

        // 5. 2D 距离场等高线纯追踪转向（多指模式下提高原地停步门槛至 |bearing|>72°，其余全部边走边并发转镜）。
        if (now >= glide_until && contour_plan.has_value()) {
            const auto st = contour_2d_steer_step(side, contour_plan->bearing_deg, last_steer_input);
            const bool force_pivot =
                st.need_pivot && (!stick.is_multitouch() || std::abs(contour_plan->bearing_deg) > 72.0);
            if (force_pivot) {
                stick.release_move();
                commanded_walk = false;
                if (st.dx != 0) {
                    (void)stick.drag_camera(static_cast<double>(st.dx), 0.0, 4, 0.015, false);
                    if (nav.active()) nav_trk.pending_cam_dx += static_cast<double>(st.dx);
                }
            } else {
                if (stick.walk_forward(1.0)) {
                    commanded_walk = true;
                    walk_angle = -VirtualJoystick::kPi * 0.5;
                    walk_mag = 1.0;
                }
                if (st.dx != 0) {
                    const double smooth_dx =
                        stick.is_multitouch()
                            ? std::clamp(static_cast<double>(st.dx), -140.0, 140.0)
                            : static_cast<double>(st.dx);
                    (void)stick.drag_camera(smooth_dx, 0.0, 4, 0.012, true);
                    if (nav.active()) nav_trk.pending_cam_dx += smooth_dx;
                    walk_yaw_accum_dx += smooth_dx;
                }
            }
            last_steer_input = contour_plan->bearing_deg;
        } else if (now >= glide_until && coast.steer_err_x_720.has_value()) {
            const double eff_err = apply_concave_bay_steering(
                side, *coast.steer_err_x_720,
                coast.front_ocean_ratio, coast.ahead_corridor_water_ratio, coast.inward_bend_px);
            const auto st = legacy_1d_steer_step(side, eff_err, last_steer_input);
            const bool force_pivot =
                st.need_pivot &&
                (!stick.is_multitouch() || std::abs(eff_err) > 220.0 || coast.ahead_corridor_water_ratio >= 0.28);
            if (force_pivot) {
                stick.release_move();
                commanded_walk = false;
                if (st.dx != 0) {
                    (void)stick.drag_camera(static_cast<double>(st.dx), 0.0, 4, 0.015, false);
                    if (nav.active()) nav_trk.pending_cam_dx += static_cast<double>(st.dx);
                }
            } else {
                if (stick.walk_forward(1.0)) {
                    commanded_walk = true;
                    walk_angle = -VirtualJoystick::kPi * 0.5;
                    walk_mag = 1.0;
                }
                if (st.dx != 0) {
                    const double smooth_dx =
                        stick.is_multitouch()
                            ? std::clamp(static_cast<double>(st.dx), -140.0, 140.0)
                            : static_cast<double>(st.dx);
                    (void)stick.drag_camera(smooth_dx, 0.0, 4, 0.012, true);
                    if (nav.active()) nav_trk.pending_cam_dx += smooth_dx;
                    walk_yaw_accum_dx += smooth_dx;
                }
            }
            last_steer_input = eff_err;
        } else if (coast.ocean_ratio >= 0.03 || now < glide_until || (coast_patrol_use_map_nav && nav.active())) {
            if (stick.walk_forward(1.0)) {
                commanded_walk = true;
                walk_angle = -VirtualJoystick::kPi * 0.5;
                walk_mag = 1.0;
            }
        } else {
            // 已在海岸纯视觉模式下视野彻底无海面且不在过桥短滑期内：原地保持松杆，绝不盲走冲入内陆。
            stick.release_move();
            commanded_walk = false;
        }

        // 6. 双层防卡死检测（1:1 对齐电脑端 coastal_fishing.py）：
        //    - 主层：抗旋转/抗侧滑 4-DOF 陆地地标里程计 place_history（按纯步行时间 0.65s 采样，
        //      比对 1.8..7.5s 前帧的弧线净前向位移，专治顶巨石斜向磨蹭与原地左右摆动）；
        //    - 兜底层：0.40s 短时屏蔽摇杆陆地帧差（兜底平滑木码头与无纹理纯滩面）。
        bool trigger_stall = false;
        if (now < stall_grace_until) {
            place_history.clear();
            place_warned = false;
            last_place_sample_walk = walk_time_s;
            stall_ticks = 0;
            prev_frame = cap.value.clone();
            last_motion_t = now;
        } else {
            if (commanded_walk &&
                (place_history.empty() || (walk_time_s - last_place_sample_walk) >= 0.65)) {
                ShoreFeatures curr_feat = extract_shore_features(fv, steer_mask_view);
                bool found_stagnant = false;
                double stag_dt = 0.0;
                ShoreMatchResult stag_m{};
                for (const auto& old_s : place_history) {
                    const double dt_w = walk_time_s - old_s.walk_time;
                    if (dt_w < 1.8) continue;
                    const ShoreMatchResult sm = match_shore_progress(old_s.feat, curr_feat);
                    if (!sm.matched) continue;
                    const double fwd_px =
                        use_contour_2d ? curved_forward_progress_px(sm.dx_1280, sm.dy_1280, sm.angle_deg)
                                       : sm.dy_1280;
                    if ((fwd_px / dt_w) <= 20.0) {
                        found_stagnant = true;
                        stag_dt = dt_w;
                        stag_m = sm;
                        break;
                    }
                }
                if (found_stagnant) {
                    const bool hard_pinned =
                        (stag_m.inliers >= 20 && stag_m.dy_1280 <= 12.0 && std::abs(stag_m.dx_1280) <= 18.0);
                    if (place_warned || hard_pinned) {
                        detail::emit_info(
                            ctx, "视觉地标持续未前进（" + std::to_string(static_cast<int>(std::lround(stag_dt * 10.0)) / 10) +
                                     "." + std::to_string(static_cast<int>(std::lround(stag_dt * 10.0)) % 10) +
                                     "s 内纵向位移 " + std::to_string(static_cast<int>(std::lround(stag_m.dy_1280))) +
                                     "px，横向 " + std::to_string(static_cast<int>(std::lround(stag_m.dx_1280))) +
                                     "px，匹配 " + std::to_string(stag_m.inliers) + " 点），触发绕障/掉头");
                        trigger_stall = true;
                    } else {
                        place_warned = true;
                    }
                } else {
                    place_warned = false;
                }
                place_history.push_back({walk_time_s, std::move(curr_feat)});
                std::erase_if(place_history, [&](const PlaceHistorySample& item) {
                    return (walk_time_s - item.walk_time) > 7.5;
                });
                last_place_sample_walk = walk_time_s;
            }

            if (!trigger_stall && !prev_frame.empty() && (now - last_motion_t) >= 0.40) {
                const double mot = coastal_scene_motion(prev_frame.view(), fv, side);
                double curved_prog_px = 0.0;
                if (mot >= 0.5 && std::abs(walk_yaw_accum_dx) >= 12.0) {
                    const auto [sdx, sdy] = estimate_inland_shift_720(prev_frame.view(), fv, side);
                    const double deg_per_px = nav.active() ? std::max(0.05, nav.calibration().deg_per_camera_px) : 0.25;
                    curved_prog_px = curved_forward_progress_px(sdx, sdy, walk_yaw_accum_dx * deg_per_px);
                }
                walk_yaw_accum_dx = 0.0;
                const double thr = coast.has_ahead_coast ? 1.8 : 2.8;
                const bool curved_moving = (mot >= 0.5 && curved_prog_px >= 6.0);
                if (mot < thr && !curved_moving) {
                    if (++stall_ticks >= 5) {
                        trigger_stall = true;
                    }
                } else {
                    stall_ticks = 0;
                    if (mot > 4.0) bypass_stage = 0;
                }
                prev_frame = cap.value.clone();
                last_motion_t = now;
            } else if (prev_frame.empty()) {
                prev_frame = cap.value.clone();
                last_motion_t = now;
            }
        }

        if (trigger_stall) {
            const auto rec = recover_from_accidental_dialogue(
                ctx, &stick, 12.0, /*relock_pitch_after=*/true, &fv);
            if (rec.was_blocked) {
                last_dlg_check_t = ctx.clock->now_s();
                last_pitch_t = last_dlg_check_t;
                stall_ticks = 0;
                place_history.clear();
                place_warned = false;
                stall_grace_until = last_dlg_check_t + 2.0;
                prev_frame = {};
                if (coast_patrol_use_map_nav) nav_trk.reset(last_dlg_check_t);
                continue;
            }
            if (coast_patrol_use_map_nav && nav.active()) {
                nav_trk.flush_yaw();
                if (!stick.is_multitouch() && commanded_walk) {
                    nav::record_kinematic_step(nav, walk_angle, walk_mag, kAccessibilityPushDtS);
                }
            }
            commanded_walk = false;
            if ((walk_time_s - last_stall_walk_s) < 6.0) {
                ++quick_stall_streak;
            } else {
                quick_stall_streak = 0;
            }
            last_stall_walk_s = walk_time_s;

            // 对齐电脑端 coastal_fishing.py:4672：卡死瞬间前方检测到木码头优先走绕码头状态机。
            if (use_contour_2d && pier_state.detected && side != OceanSide::None && now >= pier_bypass_cooldown_until) {
                stick.release_move();
                detail::emit_info(ctx, "2D 贴岸绕行木码头受阻（前方像素 " +
                                           std::to_string(pier_state.ahead_px / 1000) + "k），切换内陆绕码头避让");
                const bool bypassed = bypass_pier_obstacle(
                    ctx, stick, nav, side, cfg.offset_px_720, deadline, pier_state.near_feet_px, seg_ai);
                pier_bypass_cooldown_until = ctx.clock->now_s() + 10.0;
                place_history.clear();
                place_warned = false;
                stall_ticks = 0;
                stall_grace_until = ctx.clock->now_s() + 2.0;
                prev_frame = {};
                if (ctx.should_stop()) break;
                if (bypassed) {
                    ++res.obstacle_bypasses;
                    contour_bump_boost_until = ctx.clock->now_s() + 3.5;
                    continue;
                }
            }

            const InlandNudgeBudget budget = select_inland_nudge_budget(
                use_contour_2d,
                quick_stall_streak,
                coast.ocean_ratio,
                walk_time_s,
                last_inland_nudge_walk_s,
                coast.ahead_corridor_water_ratio,
                contour_plan.has_value()
                    ? std::optional<double>(contour_plan->player_ocean_dist_px)
                    : std::nullopt);
            // 遵循电脑端 select_inland_nudge_budget：实心死角/峭壁 max_stages==0 时不浪费时间轻绕，直接 S-curve 掉头；
            // 仅在允许内陆轻绕（且非木码头，木码头已由上方状态机接管）时试跳 + 阶梯绕障。
            if (budget.max_stages > 0 && quick_stall_streak == 0 && !ctx.should_stop()) {
                (void)stick.tap_slot("jump_button", 0.04, stick.is_multitouch());
            }
            int cleared = 0;
            if (budget.max_stages > 0 && side != OceanSide::None) {
                last_inland_nudge_walk_s = walk_time_s;
                cleared = try_inland_bypass_with_recovery(
                    ctx, stick, nav, side, cfg.offset_px_720,
                    budget.max_stages, std::min(budget.min_ocean_ratio, 0.04), seg_ai);
            }
            if (cleared > 0) {
                ++res.obstacle_bypasses;
                bypass_stage = cleared;
                if (use_contour_2d) {
                    contour_bump_boost_until = ctx.clock->now_s() + 3.5;
                }
                nav_trk.recovery_cooldown_until = -1e9;
                detail::emit_info(ctx, "阶梯内陆绕障成功（第 " + std::to_string(cleared) + " 阶），继续巡海");
                nav_did_discrete_step = true;
            } else {
                if (one_way) { res.message = "单程遇阻绕障失败结束"; break; }
                if (budget.max_stages == 0) {
                    detail::emit_info(ctx, "当前卡死不满足内陆轻绕预算，直接执行 S-curve 掉头");
                } else {
                    detail::emit_warn(ctx, "阶梯绕障受阻，已退回海侧并执行 S-curve 掉头");
                }
                do_turn_around();
                nav_did_discrete_step = true;
            }
            place_history.clear();
            place_warned = false;
            last_place_sample_walk = walk_time_s;
            stall_grace_until = ctx.clock->now_s() + 1.8;
            stall_ticks = 0;
            prev_frame = {};
        }

        prev_tick_walked = commanded_walk;
        if (coast_patrol_use_map_nav) {
            nav_trk.end_tick(stick, nav_did_discrete_step, commanded_walk, walk_angle, walk_mag,
                             std::move(cap.value), ctx.clock->now_s());
        }
        ctx.clock->sleep_s(0.12);
    }

    if (coast_patrol_use_map_nav) {
        nav_trk.flush_final(ctx.clock->now_s());
    }
    stick.release_all();
    res.footprints_claimed = fp_state.total_claimed;
    append_radiant_summary(res);
    if (ctx.should_stop()) {
        res.ok = false;
        res.message = "已手动停止";
    } else if (res.message.empty()) {
        res.message = use_custom_stop ? "已达自定义最长时长" : "巡海时长到期";
    }
    return res;
}

// ---- PetitRiverFishing（河流巡逻钓鱼，统一接入 NavSession + 全程步行禁疾跑） ----

PatrolFishingResult run_river_fishing(TaskContext& ctx, const PatrolFishingConfig& cfg) {
    PatrolFishingResult res{};
    if (!ctx.frames || !ctx.touch || !ctx.clock || !ctx.mapper) {
        res.ok = false;
        res.message = "缺少必要依赖";
        return res;
    }

    VirtualJoystick stick(*ctx.touch, *ctx.mapper, *ctx.clock);
    nav::NavSession nav;
    nav::NavSessionOptions nav_opt{};
    nav_opt.use_cached_map = cfg.use_cached_map;
    nav_opt.island_id = cfg.island_id;
    (void)nav.try_attach(ctx, "river_fishing", nav_opt);
    nav::NavIdleGuard nav_idle_guard{&nav};
    (void)lock_top_down_pitch(ctx, stick);

    IlluminantCache illum(IlluminantCache::kDefaultRefreshIntervalS);
    TemporalIlluminantEMA ema(0.08, 0.15);
    const double start_t = ctx.clock->now_s();
    const double deadline = start_t + std::max(1.0, cfg.patrol_minutes * 60.0);
    const bool one_way = (cfg.patrol_mode == "one_way" || cfg.patrol_mode == "single_pass");
    double last_hb_t = start_t;
    double last_call_check_t = -1e9;
    double last_friend_popup_t = -1e9;
    double last_dlg_check_t = -1e9;
    bool river_rod_checked = false;
    detail::emit_info(ctx, "开始河流巡逻钓鱼（步行禁疾跑）：模式=" + std::string(one_way ? "单程" : "往返") +
                               "，时长=" + std::to_string(static_cast<int>(std::lround(cfg.patrol_minutes))) +
                               "分钟，目标=" + (cfg.max_catches > 0 ? (std::to_string(cfg.max_catches) + "条") : std::string("不限")));

    OceanSide side = OceanSide::None;
    int lost_streak = 0;
    int beach_streak = 0;
    int stall_ticks = 0;
    int fish_confirm_streak = 0;
    double last_pitch_t = start_t;
    double last_motion_t = start_t;
    Image prev_frame;
    NavMotionTracker nav_trk;
    nav_trk.init(nav, start_t);

    while (ctx.clock->now_s() < deadline && !ctx.should_stop()) {
        if (detail::poll_thermal_and_check_pause(ctx)) {
            res.ok = false;
            res.message = "温控暂停";
            break;
        }
        if (cfg.max_catches > 0 && res.total_catches >= cfg.max_catches) {
            res.message = "已达目标上鱼数（" + std::to_string(res.total_catches) + " 条）";
            break;
        }

        auto cap = ctx.frames->capture();
        if (!cap.ok()) { res.ok = false; res.message = "截屏失败: " + cap.error; break; }
        const ImageView fv = cap.value.view();
        const double now = ctx.clock->now_s();
        bool did_nav_recovery = false;
        bool nav_did_discrete_step = false;
        bool commanded_walk = false;
        double walk_angle = -VirtualJoystick::kPi * 0.5;
        double walk_mag = 0.0;
        nav_trk.begin_tick(cap.value, now);

        if (detail::dismiss_incoming_call_if_present(ctx, fv, last_call_check_t, 1.5) && !stick.is_multitouch()) {
            stick.release_move();
        }
        if (detail::dismiss_friend_summary_if_present(ctx, fv, last_friend_popup_t, 1.2)) {
            stick.release_move();
            (void)lock_top_down_pitch(ctx, stick, 3);
            last_pitch_t = ctx.clock->now_s();
            prev_frame = {};
            nav_trk.reset(last_pitch_t);
            continue;
        }
        if ((now - last_dlg_check_t) >= 3.0) {
            last_dlg_check_t = now;
            const auto rec = recover_from_accidental_dialogue(ctx, &stick, 12.0, /*relock_pitch_after=*/true, &fv);
            if (rec.was_blocked) {
                last_pitch_t = ctx.clock->now_s();
                prev_frame = {};
                nav_trk.reset(last_pitch_t);
                continue;
            }
        }
        (void)ema.update(fv);

        if (check_bag_full(ctx, fv)) {
            res.message = "背包已满或工具损坏，停止河流巡逻";
            detail::emit_warn(ctx, res.message);
            break;
        }
        if (!ensure_stamina_ok(ctx, stick, fv, cfg.auto_eat, res.eat_attempts)) {
            res.message = "体力不足且无法自动补食，停止河流巡逻";
            detail::emit_warn(ctx, res.message);
            break;
        }
        if (!river_rod_checked) {
            river_rod_checked = true;
            if (ctx.hud_probe && !ctx.hud_probe->is_rod_equipped(fv, *ctx.mapper)) {
                stick.release_move();
                detail::ensure_rod_equipped(ctx, fv);
                prev_frame = {};
                continue;
            }
        }
        if (now - last_hb_t >= 15.0) {
            last_hb_t = now;
            detail::emit_info(ctx, "沿河巡逻中（" + std::to_string(static_cast<int>(std::lround(now - start_t))) +
                                       "s）：上鱼 " + std::to_string(res.total_catches) +
                                       " / 抛竿 " + std::to_string(res.casts_attempted) +
                                       " / 鱼影 " + std::to_string(res.fish_sighted) +
                                       " / 掉头 " + std::to_string(res.turnarounds));
        }

        // 0. NavSession 区域护栏（#166）：漂出 river_fishing 允许区时优先 A* 回位。
        bool out_of_zone = false;
        if (nav.active()) {
            const nav::Pose2D pose = nav.pose();
            out_of_zone = nav.has_zone_constraints("river_fishing") &&
                          !nav.is_point_allowed(static_cast<float>(pose.x), static_cast<float>(pose.y), "river_fishing");
            if (out_of_zone && !nav_trk.prev_out_of_zone) {
                nav_trk.recovery_cooldown_until = -1e9;
                nav_trk.recovery_stalls = 0;
            }
            nav_trk.prev_out_of_zone = out_of_zone;
            if (out_of_zone && now >= nav_trk.recovery_cooldown_until) {
                did_nav_recovery = true;
                bool arrived = false;
                if (nav::try_nav_shore_recovery(ctx, stick, nav, cap.value, nav_trk.prev_frame, "river_fishing",
                                                nav.is_stalled(), lost_streak >= 6,
                                                /*out_of_zone_only=*/(lost_streak < 6),
                                                nav_trk.recovery_stalls, arrived)) {
                    if (arrived) {
                        lost_streak = 0;
                        stall_ticks = 0;
                    }
                    prev_frame = {};
                    nav_trk.reset(ctx.clock->now_s());
                    continue;
                }
                nav_trk.recovery_cooldown_until = now + 1.0;
            }
        }

        // 每 12s 轻压俯角保持清晰河面视野（并发不打断行走）。
        if (now - last_pitch_t >= 12.0) {
            (void)stick.drag_camera(0.0, 110.0, 3, 0.012, /*resume_move=*/true);
            last_pitch_t = now;
        }

        const Vec3f* ref_ptr = ema.has_ref() ? &ema.ref_bgr() : nullptr;
        const auto rv = segment_river_water(fv, ref_ptr);
        if (rv.rejected_map_overlay) {
            ctx.clock->sleep_s(0.4);
            continue;
        }
        if (rv.rejected_coastal_beach) {
            if (++beach_streak >= 4) {
                detail::emit_info(ctx, "检测到前方偏向海滩水域，转向回找河岸");
                (void)stick.drag_camera(220.0, 0.0, 4, 0.015, false);
                nav::record_cam_drag_yaw(nav, 220.0);
                beach_streak = 0;
            }
            ctx.clock->sleep_s(0.15);
            continue;
        }
        beach_streak = 0;

        if (rv.river_ratio >= 0.025) {
            lost_streak = 0;
            if (side == OceanSide::None) side = detect_ocean_side(rv.mask_small.view());
            const FishDetectorOnnx* river_fish_ai =
                (cfg.use_onnx && ctx.coastal_ai != nullptr && ctx.coastal_ai->fish.ready())
                    ? &ctx.coastal_ai->fish
                    : nullptr;
            const auto fishes = !out_of_zone
                                    ? detect_river_fish_shadows(fv, *ctx.mapper, &rv, ctx.nn_detect,
                                                                ctx.fish_detector, cfg.use_onnx,
                                                                cfg.target_quality, river_fish_ai)
                                    : std::vector<FishShadow>{};
            if (!fishes.empty()) {
                if (++fish_confirm_streak >= 2) {
                    res.fish_sighted += static_cast<int>(fishes.size());
                    fish_confirm_streak = 0;
                    stick.release_move();
                    if (nav.active()) nav.publish_state("fishing", std::nullopt, {}, false);
                    FishShadow river_target = fishes.front();
                    auto reacquire_fn = [&](const ImageView& rf) {
                        return detect_river_fish_shadows(rf, *ctx.mapper, nullptr, ctx.nn_detect,
                                                         ctx.fish_detector, cfg.use_onnx, cfg.target_quality,
                                                         river_fish_ai);
                    };
                    double river_aim_cam_dx = 0.0;
                    center_camera_on_fish(ctx, stick, river_target, reacquire_fn, river_aim_cam_dx,
                                          /*max_total_cam_dx=*/460.0, /*max_iters=*/3);
                    detail::emit_info(ctx, "两帧确认 " + std::to_string(fishes.size()) + " 条河鱼影，瞄准 (" +
                                               std::to_string(river_target.cx) + "," +
                                               std::to_string(river_target.cy) + ")……");
                    const auto f_res = attempt_fish_with_stamina_retry(
                        ctx, stick, cfg, illum, res, last_call_check_t, river_target,
                        /*strict_hit=*/(ctx.vision && ctx.vision->bobber.has_templates()),
                        /*cancel_down=*/false, side, reacquire_fn,
                        /*guard_competitor=*/false, {}, 1e18, &river_aim_cam_dx);
                    if (f_res == FishAttemptResult::StaminaStop) {
                        res.message = "河钓体力耗尽且无法自动补食，安全停止";
                        detail::emit_warn(ctx, res.message);
                        break;
                    }
                    if (f_res == FishAttemptResult::Aborted) {
                        if (!res.ok) break;
                        break;
                    }
                    if (f_res == FishAttemptResult::Caught && nav.active()) {
                        nav.notify_event_completed();
                    }
                    if (!ctx.should_stop()) {
                        if (std::abs(river_aim_cam_dx) >= 15.0) {
                            (void)stick.drag_camera(-river_aim_cam_dx, 0.0, 6, 0.022, /*resume_move=*/false);
                        }
                        (void)recover_from_accidental_dialogue(ctx, &stick, 6.0, /*relock_pitch_after=*/false);
                        (void)lock_top_down_pitch(ctx, stick, 3);
                        last_pitch_t = ctx.clock->now_s();
                    }
                    last_hb_t = ctx.clock->now_s();
                    prev_frame = {};
                    nav_trk.reset(ctx.clock->now_s());
                    continue;
                }
            } else {
                fish_confirm_streak = 0;
            }

            if (nav.active()) nav.publish_state("patrol_river", std::nullopt, {}, false);
            const auto bank = analyze_coastline(rv.mask_small.view(), side, cfg.offset_px_720);
            if (bank.steer_err_x_720.has_value()) {
                const double err = *bank.steer_err_x_720;
                const double pivot_thresh = stick.is_multitouch() ? 240.0 : 195.0;
                if (std::abs(err) > pivot_thresh) {
                    stick.release_move();
                    const double dx = std::clamp(err * 0.42, -260.0, 260.0);
                    (void)stick.drag_camera(dx, 0.0, 4, 0.015, false);
                    if (nav.active()) nav_trk.pending_cam_dx += dx;
                } else {
                    if (stick.walk_forward(0.85)) {
                        commanded_walk = true;
                        walk_angle = -VirtualJoystick::kPi * 0.5;
                        walk_mag = 0.85;
                    }
                    if (std::abs(err) > 34.0) {
                        const double dx = std::clamp(err * 0.28, -145.0, 145.0);
                        (void)stick.drag_camera(dx, 0.0, 3, 0.012, true);
                        if (nav.active()) nav_trk.pending_cam_dx += dx;
                    }
                }
            } else if (stick.walk_forward(0.85)) {
                commanded_walk = true;
                walk_angle = -VirtualJoystick::kPi * 0.5;
                walk_mag = 0.85;
            }
        } else {
            ++lost_streak;
            if (nav.active() && !did_nav_recovery && lost_streak >= 6 &&
                now >= nav_trk.recovery_cooldown_until) {
                did_nav_recovery = true;
                nav_trk.flush_yaw();
                bool arrived = false;
                if (nav::try_nav_shore_recovery(ctx, stick, nav, cap.value, nav_trk.prev_frame, "river_fishing",
                                                nav.is_stalled(), /*target_missing=*/true,
                                                /*out_of_zone_only=*/false, nav_trk.recovery_stalls, arrived)) {
                    if (arrived) {
                        lost_streak = 0;
                        stall_ticks = 0;
                    }
                    prev_frame = {};
                    nav_trk.reset(ctx.clock->now_s());
                    continue;
                }
                nav_trk.recovery_cooldown_until = now + 1.0;
            }
            if (lost_streak >= 10) {
                if (one_way) { res.message = "单程河道结束"; break; }
                stick.release_move();
                (void)stick.drag_camera(220.0, 0.0, 4, 0.015, false);
                nav::record_cam_drag_yaw(nav, 220.0);
                ++res.turnarounds;
                detail::emit_info(ctx, "丢失河面视野，掉头寻河（累计 " + std::to_string(res.turnarounds) + " 次）");
                lost_streak = 0;
                nav_did_discrete_step = true;
            } else if (stick.walk_forward(0.75)) {
                commanded_walk = true;
                walk_angle = -VirtualJoystick::kPi * 0.5;
                walk_mag = 0.75;
            }
        }

        if (JumpPromptDetector::is_visible(fv, *ctx.mapper)) {
            (void)stick.tap_slot("jump_button", 0.04);
        }

        if (!prev_frame.empty() && (now - last_motion_t) >= 0.40) {
            if (coastal_scene_motion(prev_frame.view(), fv, side) < 1.8) {
                if (++stall_ticks >= 5) {
                    const auto rec = recover_from_accidental_dialogue(
                        ctx, &stick, 12.0, /*relock_pitch_after=*/true, &fv);
                    if (rec.was_blocked) {
                        last_dlg_check_t = ctx.clock->now_s();
                        last_pitch_t = last_dlg_check_t;
                        stall_ticks = 0;
                        prev_frame = {};
                        nav_trk.reset(last_dlg_check_t);
                        continue;
                    }
                    if (one_way) { res.message = "单程遇阻结束"; break; }
                    (void)stick.step_move(VirtualJoystick::kPi * 0.5, 0.9, 0.65);
                    nav::record_kinematic_step(nav, VirtualJoystick::kPi * 0.5, 0.9, 0.65);
                    const double turn_dx = (side == OceanSide::Left) ? -240.0 : 240.0;
                    (void)stick.drag_camera(turn_dx, 0.0, 4, 0.015, false);
                    nav::record_cam_drag_yaw(nav, turn_dx);
                    side = (side == OceanSide::Left) ? OceanSide::Right : OceanSide::Left;
                    ++res.turnarounds;
                    detail::emit_info(ctx, "河岸遇阻掉头（累计 " + std::to_string(res.turnarounds) + " 次）");
                    stall_ticks = 0;
                    nav_did_discrete_step = true;
                }
            } else {
                stall_ticks = 0;
            }
            prev_frame = cap.value.clone();
            last_motion_t = now;
        } else if (prev_frame.empty()) {
            prev_frame = cap.value.clone();
            last_motion_t = now;
        }

        nav_trk.end_tick(stick, nav_did_discrete_step, commanded_walk, walk_angle, walk_mag,
                         std::move(cap.value), ctx.clock->now_s());
        ctx.clock->sleep_s(0.12);
    }

    nav_trk.flush_final(ctx.clock->now_s());
    stick.release_all();
    append_radiant_summary(res);
    if (ctx.should_stop()) {
        res.ok = false;
        res.message = "已手动停止";
    } else if (res.message.empty()) {
        res.message = "河流巡逻时长到期";
    }
    return res;
}

// ---- PetitBazaarBridgeFishing（星空街市绕桥钓鱼 + 被动 NavSession 接入 + 两帧竞争避让） ----

PatrolFishingResult run_bazaar_bridge_fishing(TaskContext& ctx, const PatrolFishingConfig& cfg) {
    PatrolFishingResult res{};
    if (!ctx.frames || !ctx.touch || !ctx.clock || !ctx.mapper) {
        res.ok = false;
        res.message = "缺少必要依赖";
        return res;
    }

    VirtualJoystick stick(*ctx.touch, *ctx.mapper, *ctx.clock);
    // 星空街市采用被动接入（allow_initial_map_open=false），绝不误开/污染家园岛缓存地图。
    nav::NavSession nav;
    nav::NavSessionOptions nav_opt{};
    nav_opt.use_cached_map = cfg.use_cached_map;
    nav_opt.island_id = cfg.island_id;
    nav_opt.allow_initial_map_open = false;
    (void)nav.try_attach(ctx, "bazaar_fishing", nav_opt);
    nav::NavIdleGuard nav_idle_guard{&nav};

    IlluminantCache illum(IlluminantCache::kDefaultRefreshIntervalS);
    const double start_t = ctx.clock->now_s();
    const double deadline = start_t + std::max(1.0, cfg.patrol_minutes * 60.0);
    const double s = std::max(0.25, ctx.mapper->scale());
    const Rect safe = ctx.mapper->safe_rect();
    const double center_x720 = (static_cast<double>(safe.w) * 0.5) / s;
    detail::emit_info(ctx, "开始星空街市绕桥钓鱼：时长=" +
                               std::to_string(static_cast<int>(std::lround(cfg.patrol_minutes))) +
                               "分钟，竞争避让=" + std::string(cfg.avoid_competition ? "开" : "关"));

    int spot_idx = 0;
    int catches_at_spot = 0;
    int misses_at_spot = 0;
    double last_call_check_t = -1e9;
    double last_friend_popup_t = -1e9;
    double last_dlg_check_t = start_t;
    bool bazaar_rod_checked = false;

    auto step_and_rec = [&](double angle, double mag, double dur) {
        (void)stick.step_move(angle, mag, dur);
        nav::record_kinematic_step(nav, angle, mag, dur);
    };

    auto advance_spot = [&]() {
        stick.release_move();
        if (spot_idx == 0) {
            step_and_rec(0.0, 1.0, 1.8);
        } else if (spot_idx == 1) {
            step_and_rec(VirtualJoystick::kPi, 1.0, 0.9);
            step_and_rec(-VirtualJoystick::kPi * 0.5, 1.0, 2.2);
            (void)stick.drag_camera(360.0, 0.0, 6, 0.015, false);
            nav::record_cam_drag_yaw(nav, 360.0);
            step_and_rec(0.0, 1.0, 0.9);
        } else if (spot_idx == 2) {
            step_and_rec(VirtualJoystick::kPi, 1.0, 1.8);
        } else {
            step_and_rec(0.0, 1.0, 0.9);
            step_and_rec(-VirtualJoystick::kPi * 0.5, 1.0, 2.2);
            (void)stick.drag_camera(360.0, 0.0, 6, 0.015, false);
            nav::record_cam_drag_yaw(nav, 360.0);
            step_and_rec(VirtualJoystick::kPi, 1.0, 0.9);
        }
        spot_idx = (spot_idx + 1) % 4;
        catches_at_spot = 0;
        misses_at_spot = 0;
        ++res.turnarounds;
        if (nav.active()) nav.publish_state("bazaar_fishing", std::nullopt, {}, false);
        detail::emit_info(ctx, "切换至街市桥角点位 " + std::to_string(spot_idx + 1) + "/4（累计换点 " +
                                   std::to_string(res.turnarounds) + " 次）");
    };

    while (ctx.clock->now_s() < deadline && !ctx.should_stop()) {
        if (detail::poll_thermal_and_check_pause(ctx)) {
            res.ok = false;
            res.message = "温控暂停";
            break;
        }
        if (cfg.max_catches > 0 && res.total_catches >= cfg.max_catches) {
            res.message = "已达目标上鱼数（" + std::to_string(res.total_catches) + " 条）";
            break;
        }
        if (nav.active()) {
            nav.poll_overrides();
            nav.publish_state("bazaar_fishing", std::nullopt, {}, false);
        }

        auto cap = ctx.frames->capture();
        if (!cap.ok()) { res.ok = false; res.message = "截屏失败: " + cap.error; break; }
        const ImageView fv = cap.value.view();
        const double now = ctx.clock->now_s();
        if (detail::dismiss_incoming_call_if_present(ctx, fv, last_call_check_t, 1.5) && !stick.is_multitouch()) {
            stick.release_move();
        }
        if (detail::dismiss_friend_summary_if_present(ctx, fv, last_friend_popup_t, 1.2)) {
            stick.release_move();
            (void)lock_top_down_pitch(ctx, stick, 3);
            continue;
        }
        if ((now - last_dlg_check_t) >= 3.0) {
            last_dlg_check_t = now;
            const auto rec = recover_from_accidental_dialogue(ctx, &stick, 12.0, /*relock_pitch_after=*/true, &fv);
            if (rec.was_blocked) {
                continue;
            }
        }
        if (check_bag_full(ctx, fv)) {
            res.message = "背包已满或工具损坏，停止街市钓鱼";
            detail::emit_warn(ctx, res.message);
            break;
        }
        if (!ensure_stamina_ok(ctx, stick, fv, cfg.auto_eat, res.eat_attempts)) {
            res.message = "体力不足且无法自动补食，停止街市钓鱼";
            detail::emit_warn(ctx, res.message);
            break;
        }
        if (!bazaar_rod_checked) {
            bazaar_rod_checked = true;
            if (ctx.hud_probe && !ctx.hud_probe->is_rod_equipped(fv, *ctx.mapper)) {
                stick.release_move();
                detail::ensure_rod_equipped(ctx, fv);
                continue;
            }
        }

        double ratio = 0.0;
        const Image canal = segment_bazaar_canal(fv, &ratio);
        if (ratio < 0.04) {
            advance_spot();
            continue;
        }

        if (cfg.avoid_competition && detail::two_frame_competitor_check(ctx, fv, canal.view(), 0.11)) {
            ++res.competitor_switches;
            detail::emit_warn(ctx, "检测到同侧河道有其他玩家下竿，换点避让（累计 " +
                                       std::to_string(res.competitor_switches) + " 次）");
            advance_spot();
            continue;
        }

        const FishDetectorOnnx* bazaar_fish_ai =
            (cfg.use_onnx && ctx.coastal_ai != nullptr && ctx.coastal_ai->fish.ready())
                ? &ctx.coastal_ai->fish
                : nullptr;
        const auto fishes = detect_bazaar_canal_fish(fv, *ctx.mapper, ctx.nn_detect,
                                                     ctx.fish_detector, cfg.use_onnx, bazaar_fish_ai);
        std::optional<FishShadow> chosen;
        for (const auto& f : fishes) {
            const double x720 = 640.0 + ((f.cx - safe.x) / s - center_x720);
            const double y720 = (f.cy - safe.y) / s;
            if (bazaar_cast_ellipse_ratio(x720, y720) <= 1.12 &&
                std::hypot(x720 - 640.0, y720 - 445.0) <= 540.0) {
                chosen = f;
                break;
            }
        }
        if (!chosen.has_value()) {
            if (++misses_at_spot >= 3) advance_spot();
            else ctx.clock->sleep_s(0.25);
            continue;
        }

        res.fish_sighted += static_cast<int>(fishes.size());
        const double x720 = 640.0 + ((chosen->cx - safe.x) / s - center_x720);
        const double y720 = (chosen->cy - safe.y) / s;
        if (bazaar_cast_ellipse_ratio(x720, y720) > 0.95 && std::abs(x720 - 640.0) > 165.0) {
            step_and_rec((x720 > 640.0) ? 0.0 : VirtualJoystick::kPi, 0.8, 0.30);
        }
        if (nav.active()) nav.publish_state("fishing", std::nullopt, {}, false);

        FishShadow bazaar_target = *chosen;
        auto reacquire_fn = [&](const ImageView& rf) {
            return detect_bazaar_canal_fish(rf, *ctx.mapper, ctx.nn_detect, ctx.fish_detector, cfg.use_onnx,
                                            bazaar_fish_ai);
        };
        double bazaar_aim_cam_dx = 0.0;
        center_camera_on_fish(ctx, stick, bazaar_target, reacquire_fn, bazaar_aim_cam_dx,
                              /*max_total_cam_dx=*/280.0, /*max_iters=*/2);
        const auto f_res = attempt_fish_with_stamina_retry(
            ctx, stick, cfg, illum, res, last_call_check_t, bazaar_target,
            /*strict_hit=*/(ctx.vision && ctx.vision->bobber.has_templates()),
            /*cancel_down=*/true, OceanSide::None, reacquire_fn,
            cfg.avoid_competition, canal.view(), 1e18, &bazaar_aim_cam_dx);
        if (!ctx.should_stop() && std::abs(bazaar_aim_cam_dx) >= 15.0) {
            (void)stick.drag_camera(-bazaar_aim_cam_dx, 0.0, 6, 0.022, /*resume_move=*/false);
        }
        if (f_res == FishAttemptResult::CompetitorAborted) {
            ++res.competitor_switches;
            detail::emit_warn(ctx, "瞄准中检测到竞争玩家浮漂，已取消抛竿并换点（累计 " +
                                       std::to_string(res.competitor_switches) + " 次）");
            advance_spot();
            continue;
        }
        if (f_res == FishAttemptResult::StaminaStop) {
            res.message = "街市钓鱼体力耗尽且无法自动补食，安全停止";
            detail::emit_warn(ctx, res.message);
            break;
        }
        if (f_res == FishAttemptResult::Aborted) {
            if (!res.ok) break;
            break;
        }
        if (f_res == FishAttemptResult::Caught) {
            ++catches_at_spot;
            misses_at_spot = 0;
            if (nav.active()) nav.notify_event_completed();
        } else {
            ++misses_at_spot;
        }

        if (catches_at_spot >= 8 || misses_at_spot >= 3) {
            advance_spot();
        }
    }

    stick.release_all();
    append_radiant_summary(res);
    if (ctx.should_stop()) {
        res.ok = false;
        res.message = "已手动停止";
    } else if (res.message.empty()) {
        res.message = "街市绕桥钓鱼时长到期";
    }
    return res;
}

} // namespace petit
