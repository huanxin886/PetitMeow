#include "petit/tasks_v2.hpp"
#include "task_internal.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <optional>
#include <string>

#include "petit/json_lite.hpp"
#include "petit/water_vision.hpp"

namespace petit {

void FishTrajectoryTracker::reset(double now_s, double x, double y, double /*scale*/) {
    history_.clear();
    history_.push_back({now_s, x, y});
    has_obs_ = true;
    obs_count_ = 1;
    miss_streak_ = 0;
    last_t_ = now_s;
    last_x_ = x;
    last_y_ = y;
    vx_ = 0.0;
    vy_ = 0.0;
    ax_ = 0.0;
    ay_ = 0.0;
}

void FishTrajectoryTracker::note_miss() {
    ++miss_streak_;
    // 连续丢检时缓慢衰减加速度与动量，避免鱼停住或游离后越推越远。
    ax_ *= 0.5;
    ay_ *= 0.5;
    if (miss_streak_ >= 3) {
        vx_ *= 0.80;
        vy_ *= 0.80;
    }
}

void FishTrajectoryTracker::observe(double now_s, double x, double y, double scale) {
    const double s = std::max(0.25, scale);
    if (!has_obs_ || (now_s - last_t_) > 1.25 || now_s < last_t_) {
        reset(now_s, x, y, s);
        return;
    }
    const double dt = now_s - last_t_;
    if (dt < 0.03) {
        last_x_ = x;
        last_y_ = y;
        if (!history_.empty()) {
            history_.back().x = x;
            history_.back().y = y;
        }
        return;
    }

    const double inst_vx = (x - last_x_) / dt;
    const double inst_vy = (y - last_y_) / dt;
    const double prev_speed = std::hypot(vx_, vy_);
    const double inst_speed = std::hypot(inst_vx, inst_vy);
    const double max_speed = 180.0 * s;
    const double max_accel = 220.0 * s;

    // 检测到明显折返（速度夹角 > 90°）：立即清空陈旧轨迹动量，防止沿旧方向继续过冲。
    const bool reversed =
        (prev_speed >= 20.0 * s) && (inst_speed >= 20.0 * s) && ((vx_ * inst_vx + vy_ * inst_vy) < 0.0);
    if (reversed) {
        history_.clear();
        history_.push_back({last_t_, last_x_, last_y_});
        history_.push_back({now_s, x, y});
        double nvx = inst_vx;
        double nvy = inst_vy;
        const double sp = std::hypot(nvx, nvy);
        if (sp > max_speed) {
            nvx *= (max_speed / sp);
            nvy *= (max_speed / sp);
        }
        vx_ = nvx;
        vy_ = nvy;
        ax_ = 0.0;
        ay_ = 0.0;
        last_t_ = now_s;
        last_x_ = x;
        last_y_ = y;
        obs_count_ = 2;
        miss_streak_ = 0;
        return;
    }

    history_.push_back({now_s, x, y});
    while (history_.size() > 6 || (!history_.empty() && (now_s - history_.front().t_s) > 1.40)) {
        history_.erase(history_.begin());
    }

    // 时间指数加权最小二乘速度估计（tau=0.35s），兼顾低抖动与快速响应变速/转弯。
    double reg_vx = inst_vx;
    double reg_vy = inst_vy;
    if (history_.size() >= 2) {
        double sw = 0.0, st = 0.0, sx = 0.0, sy = 0.0;
        for (const auto& pt : history_) {
            const double age = std::max(0.0, now_s - pt.t_s);
            const double w = std::exp(-age / 0.35);
            sw += w;
            st += w * pt.t_s;
            sx += w * pt.x;
            sy += w * pt.y;
        }
        if (sw > 1e-6) {
            const double mt = st / sw;
            const double mx = sx / sw;
            const double my = sy / sw;
            double denom = 0.0, num_x = 0.0, num_y = 0.0;
            for (const auto& pt : history_) {
                const double age = std::max(0.0, now_s - pt.t_s);
                const double w = std::exp(-age / 0.35);
                const double dt_m = pt.t_s - mt;
                denom += w * dt_m * dt_m;
                num_x += w * dt_m * (pt.x - mx);
                num_y += w * dt_m * (pt.y - my);
            }
            if (denom > 1e-5) {
                reg_vx = num_x / denom;
                reg_vy = num_y / denom;
            }
        }
    }

    double new_vx = (obs_count_ >= 2) ? (0.65 * reg_vx + 0.35 * inst_vx) : inst_vx;
    double new_vy = (obs_count_ >= 2) ? (0.65 * reg_vy + 0.35 * inst_vy) : inst_vy;
    const double new_sp = std::hypot(new_vx, new_vy);
    if (new_sp > max_speed) {
        new_vx *= (max_speed / new_sp);
        new_vy *= (max_speed / new_sp);
    }

    if (obs_count_ >= 2) {
        const double raw_ax = (new_vx - vx_) / dt;
        const double raw_ay = (new_vy - vy_) / dt;
        ax_ = 0.65 * ax_ + 0.35 * raw_ax;
        ay_ = 0.65 * ay_ + 0.35 * raw_ay;
        if (new_sp < 12.0 * s) {
            ax_ *= 0.35;
            ay_ *= 0.35;
        }
        const double amag = std::hypot(ax_, ay_);
        if (amag > max_accel) {
            ax_ *= (max_accel / amag);
            ay_ *= (max_accel / amag);
        }
    } else {
        ax_ = 0.0;
        ay_ = 0.0;
    }

    vx_ = new_vx;
    vy_ = new_vy;
    last_t_ = now_s;
    last_x_ = x;
    last_y_ = y;
    ++obs_count_;
    miss_streak_ = 0;
}

std::pair<double, double> FishTrajectoryTracker::predict_position(double now_s, double scale) const {
    if (!has_obs_) {
        return {last_x_, last_y_};
    }
    const double s = std::max(0.25, scale);
    const double dt = std::clamp(now_s - last_t_, 0.0, 0.65);
    if (dt <= 1e-4) {
        return {last_x_, last_y_};
    }
    const double damp = (dt > 0.25) ? std::exp(-(dt - 0.25) * 1.8) : 1.0;
    const double curv = (obs_count_ >= 3) ? 0.30 : 0.0;
    double dx = vx_ * dt * damp + curv * 0.5 * ax_ * dt * dt * damp;
    double dy = vy_ * dt * damp + curv * 0.5 * ay_ * dt * dt * damp;
    const double lim = 110.0 * s;
    const double dmag = std::hypot(dx, dy);
    if (dmag > lim) {
        dx *= (lim / dmag);
        dy *= (lim / dmag);
    }
    return {last_x_ + dx, last_y_ + dy};
}

std::pair<double, double> FishTrajectoryTracker::predict_intercept(double now_s,
                                                                   Point bobber_xy,
                                                                   double scale,
                                                                   double reticle_speed_720) const {
    const double s = std::max(0.25, scale);
    const auto [fx, fy] = predict_position(now_s, s);
    if (!has_obs_ || obs_count_ < 2) {
        return {fx, fy};
    }
    const double v_ret = std::max(120.0, reticle_speed_720);
    const double curv = (obs_count_ >= 3) ? 0.30 : 0.0;
    const double max_lead = 95.0 * s;

    auto eval_lead = [&](double t_lead) -> std::pair<double, double> {
        double lx = vx_ * t_lead + curv * 0.5 * ax_ * t_lead * t_lead;
        double ly = vy_ * t_lead + curv * 0.5 * ay_ * t_lead * t_lead;
        const double lm = std::hypot(lx, ly);
        if (lm > max_lead) {
            lx *= (max_lead / lm);
            ly *= (max_lead / lm);
        }
        return {fx + lx, fy + ly};
    };

    // 二步迭代动态拦截时间：远距鱼/游离鱼自动加长提前量抄近道，迎面鱼/近距鱼自动收敛至精准压头。
    const double d0_720 = std::hypot(fx - static_cast<double>(bobber_xy.x),
                                     fy - static_cast<double>(bobber_xy.y)) / s;
    const double t0 = std::clamp(0.18 + d0_720 / v_ret, 0.18, 0.65);
    const auto [px1, py1] = eval_lead(t0);
    const double d1_720 = std::hypot(px1 - static_cast<double>(bobber_xy.x),
                                     py1 - static_cast<double>(bobber_xy.y)) / s;
    const double t1 = std::clamp(0.18 + d1_720 / v_ret, 0.18, 0.65);
    return eval_lead(t1);
}

AimCastOutcome aim_and_cast_reticle_guarded(
    TaskContext& ctx,
    Point target_xy,
    double fallback_hold_s,
    double timeout_s,
    bool strict_hit,
    bool cancel_down,
    OceanSide coast_side,
    bool guard_competitor,
    const ImageView& canal_mask_small,
    const std::function<std::vector<FishShadow>(const ImageView&)>& live_fish_detect_fn) {
    AimCastOutcome res{};
    if (!ctx.frames || !ctx.touch || !ctx.clock || !ctx.mapper) return res;

    (void)cancel_down;
    (void)coast_side;

    const Point cast_pt = ctx.mapper->point("cast_button");
    const double s = std::max(0.25, ctx.mapper->scale());
    const int frame_w = std::max(1, ctx.mapper->frame_width());
    const int frame_h = std::max(1, ctx.mapper->frame_height());
    const Rect safe = ctx.mapper->safe_rect();
    const int safe_x0 = std::clamp(safe.x, 0, frame_w - 1);
    const int safe_y0 = std::clamp(safe.y, 0, frame_h - 1);
    const int safe_x1 = std::clamp(safe.right() - 1, safe_x0, frame_w - 1);
    const int safe_y1 = std::clamp(safe.bottom() - 1, safe_y0, frame_h - 1);
    const ReticleClassifierAI* reticle_ai =
        (ctx.coastal_ai != nullptr && ctx.coastal_ai->reticle.ready()) ? &ctx.coastal_ai->reticle : nullptr;

    auto check_stamina_toast = [&](const ImageView& fv, bool allow_ocr) -> bool {
        if (ctx.food != nullptr && ctx.food->inspect(fv, *ctx.mapper).low_stamina_toast) {
            return true;
        }
        if (allow_ocr && ctx.ocr != nullptr) {
            std::vector<std::string> texts;
            for (const auto& h : detail::ocr_roi(ctx, fv, ctx.mapper->roi("center_toast"))) {
                texts.push_back(h.text);
            }
            if (is_no_stamina_texts(texts)) {
                return true;
            }
        }
        return false;
    };

    // 无浮标模板时退回稳定蓄力直抛；单指浮标摇杆仅占 contact 0，原生与无障碍模式均可闭环瞄准。
    if (!ctx.vision || !ctx.vision->bobber.has_templates()) {
        (void)ctx.touch->down(0, cast_pt.x, cast_pt.y);
        ctx.clock->sleep_s(std::clamp(fallback_hold_s, 0.12, 1.2));
        (void)ctx.touch->up(0);
        res.cast_released = true;
        res.status = AimCastStatus::Released;
        return res;
    }

    // 手机端长按 (1136,546) 后该按钮直接变为单指浮标瞄准摇杆（非双指 drag_camera）：
    // 在安全半径 <= 85*s 内 move(0, ax, ay) 同向微调浮标落点，下滑取消松手后强制复检 is_idle_hud，
    // 若手游未响应下滑取消而实际甩竿落水，自动点主按钮收竿归位。
    constexpr double kMaxStickRadius720 = 85.0;
    constexpr double kMaxStep720 = 28.0;
    constexpr double kCancelOffsetY720 = 115.0;
    constexpr double kInitialStickGain = 1.0 / 3.2; // 实测手机端浮标位移灵敏度较低，提高初值加速跟靶

    if (!ctx.touch->down(0, cast_pt.x, cast_pt.y)) return res;
    ctx.clock->sleep_s(std::clamp(fallback_hold_s, 0.18, 0.25));

    const double started = ctx.clock->now_s();
    double last_stamina_ocr_t = started - 1.0;
    double gain_x = kInitialStickGain;
    double gain_y = kInitialStickGain;
    double stick_x = 0.0; // 相对 cast_pt 的 720p 归一化偏移
    double stick_y = 0.0;
    int cur_ax = std::clamp(cast_pt.x, safe_x0, safe_x1);
    int cur_ay = std::clamp(cast_pt.y, safe_y0, safe_y1);
    std::optional<Point> prev_bobber;
    double last_sent_dx = 0.0;
    double last_sent_dy = 0.0;
    int clamp_streak = 0;
    int hit_confirm_streak = 0;
    int none_streak = 0;
    int micro_idx = 0;
    BobberState last_logged_state = BobberState::None;
    double last_ai_log_t = started - 1.0;
    // 轨迹追踪 + 动态拦截预判：首帧即时对齐，随后每 0.12s 同步鱼影并维护滑动轨迹速度/转向加速度，
    // 在帧间与短暂遮挡期持续外推鱼影位置，按浮标距离动态计算截击提前量。
    bool first_live_snap = true;
    double last_fish_sync_t = started - 1.0;
    FishTrajectoryTracker tracker;
    tracker.reset(started, static_cast<double>(target_xy.x), static_cast<double>(target_xy.y), s);
    res.final_fish = target_xy;
    constexpr std::array<std::pair<double, double>, 6> kHexOffsets = {{
        {22, 0}, {11, 19}, {-11, 19}, {-22, 0}, {-11, -19}, {11, -19},
    }};

    auto cancel_cast = [&]() {
        // 下滑至取消区 (cast_pt.x, min(safe_bottom-10, cast_pt.y+115*s)) 等待 0.20s 后松手取消抛竿，避开底部手势条。
        if (!ctx.should_stop()) {
            const int cancel_x = std::clamp(cast_pt.x, safe_x0, safe_x1);
            const int cancel_y_max = std::max(cur_ay, std::min(std::max(0, frame_h - 10), std::max(0, safe.bottom() - 10)));
            const int cancel_y = std::clamp(
                static_cast<int>(std::lround(cast_pt.y + kCancelOffsetY720 * s)),
                safe_y0,
                cancel_y_max);
            const int mid_x = (cur_ax + cancel_x) / 2;
            const int mid_y = (cur_ay + cancel_y) / 2;
            (void)ctx.touch->move(0, mid_x, mid_y);
            ctx.clock->sleep_s(0.02);
            (void)ctx.touch->move(0, cancel_x, cancel_y);
            cur_ax = cancel_x;
            cur_ay = cancel_y;
            ctx.clock->sleep_s(0.20);
        }
        (void)ctx.touch->up(0);
        if (!ctx.should_stop()) {
            ctx.clock->sleep_s(0.45);
            // 实机防护：手游在瞄准取消滑区失效时会直接举竿落水并隐藏工具槽/摇杆，若未回到空闲 HUD 则立即点按收竿。
            if (ctx.frames && ctx.hud_probe) {
                if (auto after_cap = ctx.frames->capture();
                    after_cap.ok() && !after_cap.value.empty() &&
                    !ctx.hud_probe->is_idle_hud(after_cap.value.view(), *ctx.mapper)) {
                    (void)retract_if_line_still_active(ctx, after_cap.value.view(), 0.10);
                }
            }
        }
        res.cancelled = true;
        res.cast_released = false;
    };

    bool capture_aborted = false;
    while ((ctx.clock->now_s() - started) < timeout_s && !ctx.should_stop()) {
        auto cap = ctx.frames->capture();
        if (!cap.ok()) { capture_aborted = true; break; }
        const ImageView fv = cap.value.view();
        const double now = ctx.clock->now_s();

        const BobberHit bh = ctx.vision->bobber.detect(fv, *ctx.mapper, prev_bobber, reticle_ai);
        // 仅在浮标连续未出现（可能因零体力被游戏拦截抛竿）时才做节流 OCR；浮标正常跟鱼期间绝不跑 385ms OCR 拖慢瞄准/松手。
        const bool allow_ocr = (bh.state == BobberState::None && none_streak >= 1 && (now - last_stamina_ocr_t) >= 0.80);
        if (allow_ocr) {
            last_stamina_ocr_t = now;
        }
        if (check_stamina_toast(fv, allow_ocr)) {
            res.stamina_exhausted = true;
            res.status = AimCastStatus::StaminaExhausted;
            res.last_frame = cap.value.clone();
            (void)ctx.touch->up(0);
            res.cancelled = true;
            res.cast_released = false;
            return res;
        }

        if (guard_competitor && !canal_mask_small.empty()) {
            const std::optional<Point> self_pt =
                (bh.state != BobberState::None) ? std::optional<Point>(bh.center) : std::nullopt;
            if (detail::two_frame_competitor_check(ctx, fv, canal_mask_small, 0.09, self_pt)) {
                res.competitor_aborted = true;
                res.status = AimCastStatus::CompetitorAborted;
                cancel_cast();
                return res;
            }
        }

        if (bh.state == BobberState::Hit) {
            none_streak = 0;
            const double p_solid = bh.ai_probs[static_cast<std::size_t>(ReticleClass::Solid)];
            const bool ai_solid_confirmed = bh.ai_used && (p_solid >= 0.72);
            if (ai_solid_confirmed || ++hit_confirm_streak >= 2) {
                if (bh.ai_used) {
                    detail::emit_info(ctx, "抛竿圈锁定命中 [reticle_cls=" +
                                               std::string(reticle_class_to_string(bh.ai_label)) +
                                               " solid=" + std::to_string(static_cast<int>(std::lround(p_solid * 100.0))) +
                                               "% conf=" + std::to_string(static_cast<int>(std::lround(bh.ai_confidence * 100.0))) +
                                               "%]，松手抛竿");
                } else {
                    detail::emit_info(ctx, "抛竿圈连续 2 帧视觉确认实线命中，松手抛竿");
                }
                (void)ctx.touch->up(0);
                res.cast_released = true;
                res.hit_fish = true;
                res.status = AimCastStatus::HitCast;
                res.final_bobber = bh.center;
                res.last_frame = std::move(cap.value);
                return res;
            }
            // 无 ONNX 分类器时稳杆等待第 2 帧复核，防单帧浪花反光误抛空水。
            prev_bobber = bh.center;
            res.final_bobber = bh.center;
            last_sent_dx = 0.0;
            last_sent_dy = 0.0;
            ctx.clock->sleep_s(0.05);
            continue;
        }
        hit_confirm_streak = 0;
        if (bh.state == BobberState::None) {
            last_sent_dx = 0.0;
            last_sent_dy = 0.0;
            if (++none_streak >= 2) {
                prev_bobber.reset();
            }
            ctx.clock->sleep_s(0.06);
            continue;
        }
        none_streak = 0;
        if (bh.ai_used && (bh.state != last_logged_state || (now - last_ai_log_t) >= 0.60)) {
            last_logged_state = bh.state;
            last_ai_log_t = now;
            detail::emit_info(ctx, "抛竿圈瞄准中 [reticle_cls=" +
                                       std::string(reticle_class_to_string(bh.ai_label)) +
                                       " conf=" + std::to_string(static_cast<int>(std::lround(bh.ai_confidence * 100.0))) +
                                       "% pos=(" + std::to_string(bh.center.x) + "," + std::to_string(bh.center.y) + ")]");
        }

        // 自校准单指摇杆增益（仅在水面非限位态接受同号响应，防红圈边缘/限位态把增益拉飞）与卡限位检测。
        if (prev_bobber.has_value()) {
            const double drx = (bh.center.x - prev_bobber->x) / s;
            const double dry = (bh.center.y - prev_bobber->y) / s;
            const bool allow_gain_cal =
                (bh.state != BobberState::Red) && (std::hypot(stick_x, stick_y) < kMaxStickRadius720 * 0.92);
            if (allow_gain_cal && std::abs(last_sent_dx) >= 6.0 && std::abs(drx) >= 12.0 &&
                (last_sent_dx * drx) > 0.0) {
                const double obs_gx = std::clamp(last_sent_dx / drx, 0.12, 0.85);
                gain_x = std::clamp(0.65 * gain_x + 0.35 * obs_gx, 0.12, 0.85);
            }
            if (allow_gain_cal && std::abs(last_sent_dy) >= 6.0 && std::abs(dry) >= 12.0 &&
                (last_sent_dy * dry) > 0.0) {
                const double obs_gy = std::clamp(last_sent_dy / dry, 0.12, 0.85);
                gain_y = std::clamp(0.65 * gain_y + 0.35 * obs_gy, 0.12, 0.85);
            }
            const double sent = std::hypot(last_sent_dx, last_sent_dy);
            const double moved = std::hypot(drx, dry);
            const bool pinned_on_edge =
                (std::hypot(stick_x, stick_y) >= kMaxStickRadius720 * 0.96) && (moved < 10.0);
            if ((sent >= 12.0 && moved < 6.0) || pinned_on_edge) {
                if (++clamp_streak >= 3) {
                    res.clamped = true;
                    break;
                }
            } else {
                clamp_streak = 0;
            }
        }
        prev_bobber = bh.center;
        res.final_bobber = bh.center;

        if (live_fish_detect_fn && (first_live_snap || (now - last_fish_sync_t) >= 0.12)) {
            const auto live_fishes = live_fish_detect_fn(fv);
            const auto [pred_now_x, pred_now_y] = tracker.predict_position(now, s);
            const FishShadow* best_f = nullptr;
            if (!live_fishes.empty()) {
                const double match_r = (first_live_snap ? 250.0 : 165.0) * s;
                double best_d = match_r + 1.0;
                for (const auto& f : live_fishes) {
                    const double d_pred = std::hypot(static_cast<double>(f.cx) - pred_now_x,
                                                     static_cast<double>(f.cy) - pred_now_y);
                    const double d_bob = std::hypot(static_cast<double>(f.cx - bh.center.x),
                                                    static_cast<double>(f.cy - bh.center.y));
                    // 仅当候选明显偏离轨迹且紧贴未命中浮标自身时才剔除，防止在刚追上鱼头时把真鱼误滤掉。
                    if (d_bob <= 18.0 * s && d_pred > 35.0 * s && bh.state == BobberState::Miss) {
                        continue;
                    }
                    if (d_pred <= match_r && d_pred < best_d) {
                        best_d = d_pred;
                        best_f = &f;
                    }
                }
            }
            if (best_f != nullptr) {
                if (first_live_snap) {
                    tracker.reset(now, static_cast<double>(best_f->cx), static_cast<double>(best_f->cy), s);
                    first_live_snap = false;
                } else {
                    tracker.observe(now, static_cast<double>(best_f->cx), static_cast<double>(best_f->cy), s);
                }
                res.final_fish = Point{best_f->cx, best_f->cy};
            } else {
                tracker.note_miss();
            }
            last_fish_sync_t = now;
        }
        const auto [cur_fx, cur_fy] = tracker.predict_position(now, s);
        res.final_fish = Point{
            std::clamp(static_cast<int>(std::lround(cur_fx)), safe_x0, safe_x1),
            std::clamp(static_cast<int>(std::lround(cur_fy)), safe_y0, safe_y1),
        };
        const auto [raw_aim_x, raw_aim_y] = tracker.predict_intercept(now, bh.center, s, 260.0);
        const double aim_tx = std::clamp(raw_aim_x, static_cast<double>(safe_x0), static_cast<double>(safe_x1));
        const double aim_ty = std::clamp(raw_aim_y, static_cast<double>(safe_y0), static_cast<double>(safe_y1));

        double ex = (aim_tx - bh.center.x) / s;
        double ey = (aim_ty - bh.center.y) / s;
        const double dist = std::hypot(ex, ey);
        if (dist <= 34.0 && bh.state == BobberState::Miss) {
            // 近距微扫锁鱼：鱼影在游动时优先沿鱼游方向正前方与侧前方展开搜索，静止鱼用六边形微扫。
            const double fsp_720 = tracker.speed() / s;
            if (fsp_720 >= 15.0) {
                const double ux = (tracker.vx() / s) / fsp_720;
                const double uy = (tracker.vy() / s) / fsp_720;
                const double px_u = -uy;
                const double py_u = ux;
                constexpr std::array<std::pair<double, double>, 6> kFwdPattern = {{
                    {18.0, 0.0}, {16.0, 14.0}, {16.0, -14.0}, {26.0, 0.0}, {6.0, 18.0}, {6.0, -18.0},
                }};
                const auto [fwd, lat] = kFwdPattern[static_cast<std::size_t>(micro_idx++ % 6)];
                ex += ux * fwd + px_u * lat;
                ey += uy * fwd + py_u * lat;
            } else {
                const auto [ox, oy] = kHexOffsets[static_cast<std::size_t>(micro_idx++ % 6)];
                ex += ox;
                ey += oy;
            }
        }

        const bool on_red = (bh.state == BobberState::Red);
        const double damping = on_red ? 0.90 : 0.78;
        double step_x = std::clamp(ex * gain_x * damping, -kMaxStep720, kMaxStep720);
        double step_y = std::clamp(ey * gain_y * damping, -kMaxStep720, kMaxStep720);
        if (std::abs(ex) >= 8.0 && std::abs(step_x) < 2.5) step_x = std::copysign(2.5, ex);
        if (std::abs(ey) >= 8.0 && std::abs(step_y) < 2.5) step_y = std::copysign(2.5, ey);

        double next_sx = stick_x + step_x;
        double next_sy = stick_y + step_y;
        const double nr = std::hypot(next_sx, next_sy);
        if (nr > kMaxStickRadius720) {
            const double k = kMaxStickRadius720 / nr;
            next_sx *= k;
            next_sy *= k;
        }
        const double actual_dx = next_sx - stick_x;
        const double actual_dy = next_sy - stick_y;
        if (std::hypot(step_x, step_y) >= 8.0 && std::hypot(actual_dx, actual_dy) < 1.5) {
            if (++clamp_streak >= 3) {
                res.clamped = true;
                break;
            }
        }

        stick_x = next_sx;
        stick_y = next_sy;
        last_sent_dx = actual_dx;
        last_sent_dy = actual_dy;

        const int ax = std::clamp(static_cast<int>(std::lround(cast_pt.x + stick_x * s)), safe_x0, safe_x1);
        const int ay = std::clamp(static_cast<int>(std::lround(cast_pt.y + stick_y * s)), safe_y0, safe_y1);
        if (std::hypot(actual_dx, actual_dy) > 12.0) {
            (void)ctx.touch->move(0, (cur_ax + ax) / 2, (cur_ay + ay) / 2);
            ctx.clock->sleep_s(0.012);
        }
        (void)ctx.touch->move(0, ax, ay);
        cur_ax = ax;
        cur_ay = ay;
        ctx.clock->sleep_s(0.05);
    }

    if (ctx.should_stop()) {
        (void)ctx.touch->up(0);
        res.cancelled = true;
        res.cast_released = false;
        res.status = AimCastStatus::Stopped;
    } else if (capture_aborted) {
        (void)ctx.touch->up(0);
        res.cancelled = true;
        res.cast_released = false;
        res.status = AimCastStatus::CaptureFailed;
    } else if (strict_hit) {
        cancel_cast();
        res.status = res.clamped ? AimCastStatus::Clamped : AimCastStatus::Cancelled;
    } else {
        (void)ctx.touch->up(0);
        res.cast_released = true;
        res.status = AimCastStatus::Released;
    }
    return res;
}

std::optional<ReacquiredFish> reacquire_nearby_fish(
    TaskContext& ctx,
    const FishShadow& original_target,
    const std::function<std::vector<FishShadow>(const ImageView&)>& detect_fn,
    const Image* first_frame,
    double search_radius_px_720,
    int max_frames,
    double interval_s) {
    if (!ctx.frames || !ctx.clock || !ctx.mapper || !detect_fn) {
        return std::nullopt;
    }
    const double s = std::max(0.25, ctx.mapper->scale());
    const int attempts = std::max(1, max_frames);

    for (int attempt = 0; attempt < attempts; ++attempt) {
        if (attempt > 0 && interval_s > 0.0) {
            ctx.clock->sleep_s(interval_s);
        }
        if (ctx.should_stop()) {
            return std::nullopt;
        }
        Image frame;
        if (attempt == 0 && first_frame != nullptr && !first_frame->empty()) {
            frame = first_frame->clone();
        } else {
            auto cap = ctx.frames->capture();
            if (!cap.ok()) return std::nullopt;
            frame = std::move(cap.value);
        }

        const auto cands = detect_fn(frame.view());
        const FishShadow* best = nullptr;
        double best_dist = search_radius_px_720 + 1.0;
        for (const auto& f : cands) {
            if (f.is_gold != original_target.is_gold) {
                continue;
            }
            const double d_720 = std::hypot(static_cast<double>(f.cx - original_target.cx),
                                            static_cast<double>(f.cy - original_target.cy)) / s;
            if (d_720 <= search_radius_px_720 && d_720 < best_dist) {
                best_dist = d_720;
                best = &f;
            }
        }
        if (best != nullptr) {
            return ReacquiredFish{*best, std::move(frame)};
        }
    }
    return std::nullopt;
}

namespace detail {

bool two_frame_competitor_check(TaskContext& ctx,
                                const ImageView& frame1,
                                const ImageView& canal_small,
                                double interval_s,
                                std::optional<Point> self_bobber) {
    const auto h1 = detect_bazaar_competitor(frame1, canal_small, self_bobber);
    if (!h1.detected) return false;
    ctx.clock->sleep_s(interval_s);
    auto c2 = ctx.frames->capture();
    if (!c2.ok()) return false;
    const auto h2 = detect_bazaar_competitor(c2.value.view(), canal_small, self_bobber);
    if (!h2.detected || h2.is_bobber != h1.is_bobber) return false;
    const double s = std::max(0.25, ctx.mapper->scale());
    return std::hypot(h2.center.x - h1.center.x, h2.center.y - h1.center.y) <= 120.0 * s;
}

AimCastResult aim_and_cast_reticle(TaskContext& ctx,
                                   Point target_xy,
                                   double fallback_hold_s,
                                   double timeout_s,
                                   bool strict_hit,
                                   bool cancel_down,
                                   OceanSide coast_side,
                                   bool guard_competitor,
                                   const ImageView& canal_mask_small) {
    const AimCastOutcome o = aim_and_cast_reticle_guarded(
        ctx, target_xy, fallback_hold_s, timeout_s, strict_hit, cancel_down,
        coast_side, guard_competitor, canal_mask_small);
    AimCastResult r{};
    r.cast_released = o.cast_released;
    r.hit_fish = o.hit_fish;
    r.clamped = o.clamped;
    r.cancelled = o.cancelled;
    r.competitor_aborted = o.competitor_aborted;
    r.final_bobber = o.final_bobber;
    return r;
}

} // namespace detail

// ---- AutoReel（手动抛竿·自动提竿收线） ----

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
    if (const auto* v = obj.find("ocr_catch_name"); v && v->is_bool()) cfg.ocr_catch_name = v->as_bool();
    if (const auto* v = obj.find("gentle_redline"); v && v->is_bool()) cfg.gentle_redline = v->as_bool();
    if (const auto* v = obj.find("reel_timeout_s"); v && v->is_number()) {
        cfg.reel_timeout_s = std::clamp(v->as_double(45.0), 15.0, 60.0);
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
    int wait_frame_idx = 0;
    int radiant_catches = 0;
    const Point cont_pt = ctx.mapper->point("dialogue_continue");
    constexpr int kSafetyRefineStride = 6;
    detail::emit_info(ctx, "开始自动提竿收线监听（目标=" +
                               (cfg.max_catches > 0 ? (std::to_string(cfg.max_catches) + " 条") : std::string("持续")) +
                               "，请手动抛竿）");

    while (!ctx.should_stop()) {
        if (detail::poll_thermal_and_check_pause(ctx)) {
            res.reason = FishingStopReason::ThermalPaused;
            res.message = "温控暂停";
            break;
        }
        if (cfg.max_catches > 0 && res.total_catches >= cfg.max_catches) {
            res.reason = FishingStopReason::CompletedMaxCasts;
            res.message = "已达目标上鱼数";
            break;
        }
        const double now_t = ctx.clock->now_s();
        if (cfg.max_idle_s > 0.0 && (now_t - last_activity) >= cfg.max_idle_s) {
            res.reason = FishingStopReason::Stopped;
            res.message = "长时间未检测到咬钩，空闲自动结束";
            break;
        }
        if (now_t - last_hb >= 20.0) {
            last_hb = now_t;
            detail::emit_info(ctx, "等待咬钩中（已上鱼 " + std::to_string(res.total_catches) +
                                       " 条，脱钩超时 " + std::to_string(res.reel_timeouts) + " 次）……");
        }
        auto cap = ctx.frames->capture();
        if (!cap.ok()) {
            res.reason = FishingStopReason::CaptureFailed;
            res.message = cap.error;
            break;
        }
        const ImageView fv = cap.value.view();
        // 咬钩检测优先于补食，避免鱼已上钩时强行点食物槽既吞食又错过提竿；
        // 与定点/巡海统一：主按钮外圈金环优先毫秒级短路 + HSV 门控精搜。
        const BiteGateResult gate = BiteDetector::evaluate_bite_gate(fv, *ctx.mapper);
        const bool safety_refine = ((wait_frame_idx % kSafetyRefineStride) == 0);
        ++wait_frame_idx;
        const bool idle_now = (ctx.hud_probe != nullptr && ctx.hud_probe->is_idle_hud(fv, *ctx.mapper));
        const bool bite_by_ring = gate.ring_confirmed && !idle_now;
        const bool bite_by_icon =
            !bite_by_ring && (gate.triggered || safety_refine) && ctx.bite->detect(fv, *ctx.mapper).has_value();
        if (bite_by_ring || bite_by_icon) {
            last_activity = ctx.clock->now_s();
            last_hb = last_activity;
            detail::emit_info(ctx, bite_by_ring ? "主按钮外圈金环命中咬钩！开始自动收线控线……"
                                                : "检测到咬钩！开始自动收线控线……");
            FixedFishingConfig fcfg{};
            fcfg.reel_timeout_s = cfg.reel_timeout_s;
            fcfg.gentle_redline = cfg.gentle_redline;
            fcfg.ocr_catch_name = cfg.ocr_catch_name;
            ReelResult rr = run_reel_loop(ctx, fcfg, illum);
            res.red_events += rr.red_events;
            res.pulse_taps += rr.pulse_taps;
            if (rr.outcome == ReelOutcome::Caught || rr.outcome == ReelOutcome::NewCatch) {
                ++res.total_catches;
                std::optional<std::string> fish_name;
                bool caught_radiant = false;
                if (rr.outcome == ReelOutcome::NewCatch) {
                    ++res.new_catches;
                    if (cfg.ocr_catch_name && !rr.dialogue_frame.empty()) {
                        std::vector<std::string> texts;
                        for (const auto& h : detail::ocr_roi(ctx,
                                                             rr.dialogue_frame.view(),
                                                             ctx.mapper->bottom_anchored_roi("dialogue_text", 4))) {
                            texts.push_back(h.text);
                        }
                        const auto info = extract_catch_info(texts, /*dialogue_only=*/true);
                        fish_name = info.name;
                        caught_radiant = caught_radiant || info.is_radiant;
                    }
                    for (int k = 0; k < 6 && !ctx.should_stop(); ++k) {
                        (void)ctx.touch->click(cont_pt.x, cont_pt.y);
                        ctx.clock->sleep_s(0.4);
                        auto cc = ctx.frames->capture();
                        if (cc.ok() && ctx.hud_probe && ctx.hud_probe->is_idle_hud(cc.value.view(), *ctx.mapper)) break;
                    }
                } else if (cfg.ocr_catch_name) {
                    ctx.clock->sleep_s(0.25);
                    if (auto cc = ctx.frames->capture(); cc.ok()) {
                        std::vector<std::string> texts;
                        for (const auto& h : detail::ocr_roi(ctx, cc.value.view(), ctx.mapper->roi("catch_toast"))) {
                            texts.push_back(h.text);
                        }
                        const auto info = extract_catch_info(texts, /*dialogue_only=*/false);
                        fish_name = info.name;
                        caught_radiant = caught_radiant || info.is_radiant;
                    }
                }
                if (fish_name.has_value()) res.harvest_counts[*fish_name] += 1;
                if (caught_radiant) ++radiant_catches;
                detail::emit_ok(ctx, "上鱼：" + fish_name.value_or("未知渔获") +
                                         (caught_radiant ? "【焕彩】" : "") +
                                         (rr.outcome == ReelOutcome::NewCatch ? "（新图鉴！）" : "") +
                                         "｜累计 " + std::to_string(res.total_catches) + " 条（红线 " +
                                         std::to_string(res.red_events) + "）");
            } else if (rr.outcome == ReelOutcome::Stopped) {
                res.reason = FishingStopReason::Stopped;
                res.message = "已手动停止";
                break;
            } else if (rr.outcome == ReelOutcome::ThermalPaused) {
                res.reason = FishingStopReason::ThermalPaused;
                res.message = "温控暂停";
                break;
            } else if (rr.outcome == ReelOutcome::CaptureFailed) {
                res.reason = FishingStopReason::CaptureFailed;
                res.message = "收线过程中截屏失败";
                break;
            } else if (rr.outcome == ReelOutcome::Timeout) {
                ++res.reel_timeouts;
                detail::emit_warn(ctx, "收线超时脱钩（累计脱钩 " + std::to_string(res.reel_timeouts) + " 次）");
            }
            ctx.clock->sleep_s(0.35);
            continue;
        }
        if (cfg.auto_eat && ctx.food && is_pre_eat_hud_ready(ctx, fv, /*require_idle_hud=*/true)) {
            const auto fst = ctx.food->inspect(fv, *ctx.mapper);
            if (fst.hunger_zero || fst.low_stamina_toast) {
                bool pre_blocked = false;
                const auto er = run_safe_eat_guarded(ctx, AutoEatConfig{}, false, 2.6, 0.12, &pre_blocked);
                res.eat_attempts += er.attempts;
                if (!pre_blocked) {
                    if (er.outcome == EatOutcome::Stopped) {
                        res.reason = FishingStopReason::Stopped;
                        res.message = er.message;
                        break;
                    }
                    if (er.outcome == EatOutcome::ThermalPaused) {
                        res.reason = FishingStopReason::ThermalPaused;
                        res.message = er.message;
                        break;
                    }
                    if (er.outcome == EatOutcome::NoFoodConfigured) {
                        res.reason = FishingStopReason::OutOfStaminaNoFood;
                        res.message = er.message;
                        break;
                    }
                    if (er.outcome == EatOutcome::CircuitBroken) {
                        res.reason = FishingStopReason::EatCircuitBroken;
                        res.message = er.message;
                        break;
                    }
                    if (er.outcome == EatOutcome::CaptureFailed) {
                        res.reason = FishingStopReason::CaptureFailed;
                        res.message = er.message;
                        break;
                    }
                }
            }
        }
        const double poll_s = ctx.thermal ? ctx.thermal->frame_interval_s(ActivityPhase::WaitBite) : 0.06;
        ctx.clock->sleep_s(std::max(0.02, poll_s));
    }
    if (ctx.should_stop()) {
        res.reason = FishingStopReason::Stopped;
        res.message = "已手动停止";
    }
    if (res.message.empty()) {
        res.message = detail::fishing_stop_reason_cn(res.reason);
    }
    ctx.touch->release_all();
    res.summary = format_harvest_summary(res.harvest_counts, res.total_catches);
    if (radiant_catches > 0) {
        if (!res.summary.empty()) res.summary += "｜";
        res.summary += "【焕彩】×" + std::to_string(radiant_catches);
    }
    return res;
}

// ---- PatrolFishingConfig ----

PatrolFishingConfig PatrolFishingConfig::from_json(std::string_view json_text, double default_offset) {
    PatrolFishingConfig cfg{};
    cfg.offset_px_720 = default_offset;
    if (json_text.empty()) return cfg;
    auto parsed = parse_json(json_text);
    if (!parsed.ok() || !parsed.value.is_object()) return cfg;
    const auto& obj = parsed.value;
    if (const auto* v = obj.find("max_catches"); v && v->is_number()) {
        cfg.max_catches = std::clamp(v->as_int(20), 0, 200);
    }
    if (const auto* v = obj.find("patrol_minutes"); v && v->is_number()) {
        cfg.patrol_minutes = std::clamp(v->as_double(15.0), 0.1, 180.0);
    }
    if (const auto* v = obj.find("patrol_mode"); v && v->is_string() && !v->as_string().empty()) {
        cfg.patrol_mode = v->as_string();
    }
    auto normalize_shore = [](std::string_view raw) -> std::string {
        if (raw == "legacy_1d" || raw == "current" || raw == "no_sprint" ||
            raw == "v0118" || raw == "v0117") {
            return "legacy_1d";
        }
        return "contour_2d";
    };
    if (const auto* v = obj.find("shore_mode"); v && v->is_string() && !v->as_string().empty()) {
        cfg.shore_mode = normalize_shore(v->as_string());
    } else if (const auto* v2 = obj.find("contour_mode"); v2 && v2->is_string() && !v2->as_string().empty()) {
        cfg.shore_mode = normalize_shore(v2->as_string());
    } else if (const auto* v3 = obj.find("patrol_profile"); v3 && v3->is_string() && !v3->as_string().empty()) {
        cfg.shore_mode = normalize_shore(v3->as_string());
    }
    if (const auto* v = obj.find("contour_offset_px"); v && v->is_number()) {
        cfg.contour_offset_px_720 = std::clamp(v->as_double(55.0), 45.0, 220.0);
    }
    if (const auto* v = obj.find("target_quality"); v && v->is_string() && !v->as_string().empty()) {
        cfg.target_quality = v->as_string();
    }
    if (const auto* v = obj.find("avoid_competition"); v && v->is_bool()) cfg.avoid_competition = v->as_bool();
    if (const auto* v = obj.find("auto_eat"); v && v->is_bool()) cfg.auto_eat = v->as_bool();
    if (const auto* v = obj.find("auto_claim_footprints"); v && v->is_bool()) cfg.auto_claim_footprints = v->as_bool();
    if (const auto* v = obj.find("custom_stop"); v && v->is_bool()) cfg.custom_stop = v->as_bool();
    auto parse_non_neg_double = [](const JsonValue* v) -> double {
        if (!v) return 0.0;
        if (v->is_number()) return std::max(0.0, v->as_double(0.0));
        if (v->is_string() && !v->as_string().empty()) {
            try { return std::max(0.0, std::stod(v->as_string())); } catch (...) { return 0.0; }
        }
        return 0.0;
    };
    if (const auto* v = obj.find("custom_target_catches")) {
        cfg.custom_target_catches = std::clamp(static_cast<int>(std::lround(parse_non_neg_double(v))), 0, 999);
    }
    if (const auto* v = obj.find("custom_max_duration_minutes")) {
        cfg.custom_max_duration_minutes = std::clamp(parse_non_neg_double(v), 0.0, 1440.0);
    }
    if (const auto* v = obj.find("ocr_catch_name"); v && v->is_bool()) cfg.ocr_catch_name = v->as_bool();
    if (const auto* v = obj.find("gentle_redline"); v && v->is_bool()) cfg.gentle_redline = v->as_bool();
    if (const auto* v = obj.find("use_onnx"); v && v->is_bool()) cfg.use_onnx = v->as_bool();
    if (const auto* v = obj.find("use_cached_map"); v && v->is_bool()) cfg.use_cached_map = v->as_bool();
    if (const auto* v = obj.find("island_id"); v && v->is_string()) cfg.island_id = v->as_string();
    if (const auto* v = obj.find("auto_nav_to_coast"); v && v->is_bool()) cfg.auto_nav_to_coast = v->as_bool();
    return cfg;
}

} // namespace petit
