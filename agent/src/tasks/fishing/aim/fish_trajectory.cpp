#include "petit/tasks_v2.hpp"
#include "../../task_internal.hpp"
#include "../core/fishing_metrics.hpp"

#include <algorithm>
#include <cmath>
#include <functional>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "petit/virtual_joystick.hpp"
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

void FishTrajectoryTracker::seed_velocity(double vx, double vy, double scale) {
    if (!has_obs_ || !std::isfinite(vx) || !std::isfinite(vy)) {
        return;
    }
    const double s = std::max(0.25, scale);
    const double sp = std::hypot(vx, vy);
    if (sp < 4.0 * s) {
        return;
    }
    const double max_speed = 180.0 * s;
    if (sp > max_speed) {
        vx *= (max_speed / sp);
        vy *= (max_speed / sp);
    }
    vx_ = vx;
    vy_ = vy;
    obs_count_ = std::max(obs_count_, 2);
}

void FishTrajectoryTracker::blend_velocity(double vx, double vy, double alpha, double scale) {
    if (!has_obs_ || obs_count_ < 2 || !std::isfinite(vx) || !std::isfinite(vy)) {
        return;
    }
    const double a = std::clamp(alpha, 0.0, 1.0);
    if (a <= 1e-6) {
        return;
    }
    // 仅在卡尔曼游速与当前局部回归速度同向时融合，避免在鱼影刚刚折返的瞬态拉扯旧动量。
    if ((vx_ * vx + vy_ * vy) < 0.0) {
        return;
    }
    const double s = std::max(0.25, scale);
    double nvx = (1.0 - a) * vx_ + a * vx;
    double nvy = (1.0 - a) * vy_ + a * vy;
    const double max_speed = 180.0 * s;
    const double sp = std::hypot(nvx, nvy);
    if (sp > max_speed) {
        nvx *= (max_speed / sp);
        nvy *= (max_speed / sp);
    }
    vx_ = nvx;
    vy_ = nvy;
}

void FishTrajectoryTracker::note_miss() {
    ++miss_streak_;
    // 仅衰减加速度，不原地缩减 vx_/vy_，避免 last_x_ + vx_*dt 在白圈遮挡鱼影时把预测鱼位倒拉回旧坐标。
    ax_ *= 0.5;
    ay_ *= 0.5;
}

void FishTrajectoryTracker::observe(double now_s, double x, double y, double scale) {
    const double s = std::max(0.25, scale);
    if (!has_obs_ || (now_s - last_t_) > 1.25 || now_s < last_t_) {
        reset(now_s, x, y, s);
        return;
    }
    const double dt = now_s - last_t_;
    if (dt <= 1e-4) {
        last_x_ = x;
        last_y_ = y;
        if (!history_.empty()) {
            history_.back().x = x;
            history_.back().y = y;
        }
        return;
    }
    if (dt < 0.025) {
        // 极短帧间隔不覆写 last_x_/last_y_，避免下一帧 (x - last_x_) / dt 因起点前移而被截半低估。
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
    // 0.75s 窗口覆盖约 5 帧 150ms 采样；1.4s 的旧窗口会把掉头前的速度带进当前截击点。
    while (history_.size() > 6 || (!history_.empty() && (now_s - history_.front().t_s) > 0.75)) {
        history_.erase(history_.begin());
    }

    // 时间指数加权最小二乘速度估计（tau=0.20s），缩短滞后以跟上鱼影变速/转弯。
    double reg_vx = inst_vx;
    double reg_vy = inst_vy;
    if (history_.size() >= 2) {
        double sw = 0.0, st = 0.0, sx = 0.0, sy = 0.0;
        for (const auto& pt : history_) {
            const double age = std::max(0.0, now_s - pt.t_s);
            const double w = std::exp(-age / 0.20);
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
                const double w = std::exp(-age / 0.20);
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
    // 单调非减等效外推时长：0.22s 内线性外推，超过后平滑渐近饱和，绝不因指数衰减令预测位置倒退回旧点。
    const double eff_dt = (dt <= 0.22) ? dt : (0.22 + (1.0 - std::exp(-(dt - 0.22) * 3.0)) / 3.0);
    // 以鱼身中心为基准做纯线性外推，取消二次加速度项避免弧线游动或噪声导致落点冲过鱼头。
    double dx = vx_ * eff_dt;
    double dy = vy_ * eff_dt;
    const double lim = 65.0 * s;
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
    const double d0_720 = std::hypot(fx - static_cast<double>(bobber_xy.x),
                                     fy - static_cast<double>(bobber_xy.y)) / s;
    // 近距前视会直接变成过冲：圈已在鱼身内时落点就是当前鱼心。
    if (d0_720 <= 24.0) {
        return {fx, fy};
    }

    const double v_ret = std::max(120.0, reticle_speed_720);
    // 严格以鱼身中心为锚点：仅做短时延迟补偿（0.06..0.22s，上限 28px 留在鱼身包络内），不再按鱼头大幅超前预判。
    const double max_lead = 28.0 * s;

    const double miss_lead_scale =
        (miss_streak_ >= 3) ? std::pow(0.75, static_cast<double>(std::min(miss_streak_ - 2, 8))) : 1.0;

    auto eval_lead = [&](double t_lead) -> std::pair<double, double> {
        double lx = vx_ * t_lead * miss_lead_scale;
        double ly = vy_ * t_lead * miss_lead_scale;
        const double lm = std::hypot(lx, ly);
        if (lm > max_lead) {
            lx *= (max_lead / lm);
            ly *= (max_lead / lm);
        }
        return {fx + lx, fy + ly};
    };

    const double t0 = std::clamp(0.06 + 0.35 * (d0_720 / v_ret), 0.06, 0.22);
    const auto [px1, py1] = eval_lead(t0);
    const double d1_720 = std::hypot(px1 - static_cast<double>(bobber_xy.x),
                                     py1 - static_cast<double>(bobber_xy.y)) / s;
    const double t1 = std::clamp(0.06 + 0.35 * (d1_720 / v_ret), 0.06, 0.22);
    return eval_lead(t1);
}

LocalFishDetectFn make_coastal_local_fish_detect_fn(const CoordMapper& mapper,
                                                    const OceanSegmentResult& cached_ocean,
                                                    const FishDetectorOnnx* fish_onnx,
                                                    std::string_view target_quality,
                                                    const ImageView& pier_mask_small,
                                                    double water_tol_px_720,
                                                    const ImageView& exclusion_mask_small) {
    if (fish_onnx == nullptr || !fish_onnx->ready() || cached_ocean.mask_small.empty()) {
        return {};
    }
    const CoordMapper mapper_copy = mapper;
    const OceanSegmentResult ocean_copy = cached_ocean;
    const Image pier_copy = pier_mask_small.empty() ? Image{} : Image::from_view(pier_mask_small);
    const Image excl_copy = exclusion_mask_small.empty() ? Image{} : Image::from_view(exclusion_mask_small);
    const std::string quality_copy(target_quality);
    return [mapper_copy, ocean_copy, fish_onnx, quality_copy, pier_copy, excl_copy, water_tol_px_720](
               const ImageView& rf, const Rect& crop_roi) -> std::vector<FishShadow> {
        LocalFishCropFilterOptions fopts{};
        if (!excl_copy.empty()) {
            fopts.non_fish_exclusion_mask = excl_copy.view();
        }
        return detect_fish_shadows_in_local_crop(
            rf, mapper_copy, crop_roi, ocean_copy, *fish_onnx,
            pier_copy.empty() ? ImageView{} : pier_copy.view(),
            std::nullopt, quality_copy, water_tol_px_720, &fopts);
    };
}

LocalFishDetectFn make_water_mask_local_fish_detect_fn(const CoordMapper& mapper,
                                                       const ImageView& water_mask_small,
                                                       const FishDetectorOnnx* fish_onnx,
                                                       std::string_view target_quality,
                                                       const ImageView& pier_mask_small,
                                                       double water_tol_px_720,
                                                       const LocalFishCropFilterOptions& filter_opts) {
    if (fish_onnx == nullptr || !fish_onnx->ready() || water_mask_small.empty()) {
        return {};
    }
    const CoordMapper mapper_copy = mapper;
    OceanSegmentResult wrapped{};
    wrapped.mask_small = Image::from_view(water_mask_small);
    Image pier_copy = pier_mask_small.empty() ? Image{} : Image::from_view(pier_mask_small);
    Image route_excl_copy =
        filter_opts.route_exclusion_mask.empty() ? Image{} : Image::from_view(filter_opts.route_exclusion_mask);
    LocalFishCropFilterOptions opts_copy = filter_opts;
    opts_copy.bypass_ocean_cyan_fallback = true;
    opts_copy.route_exclusion_mask = {};
    std::string quality_copy(target_quality);
    return [mapper_copy, wrapped = std::move(wrapped), fish_onnx, quality_copy = std::move(quality_copy),
            pier_copy = std::move(pier_copy), route_excl_copy = std::move(route_excl_copy),
            opts_copy, water_tol_px_720](const ImageView& rf, const Rect& crop_roi) -> std::vector<FishShadow> {
        LocalFishCropFilterOptions call_opts = opts_copy;
        if (!route_excl_copy.empty()) {
            call_opts.route_exclusion_mask = route_excl_copy.view();
        }
        return detect_fish_shadows_in_local_crop(
            rf, mapper_copy, crop_roi, wrapped, *fish_onnx,
            pier_copy.empty() ? ImageView{} : pier_copy.view(),
            std::nullopt, quality_copy, water_tol_px_720, &call_opts);
    };
}

AimLocalCropMatchResult detect_aim_fish_coarse_to_fine(
    const ImageView& frame_bgr,
    Point pred_xy,
    Point bobber_xy,
    BobberState bobber_state,
    double frame_s,
    double match_radius_px,
    bool allow_local_crop,
    const LocalFishDetectFn& local_detect_fn,
    const std::function<std::vector<FishShadow>(const ImageView&)>& full_detect_fn,
    double window_px_720,
    double edge_margin_px_720) {
    AimLocalCropMatchResult res{};
    const double s = std::max(0.25, frame_s);

    auto pick_nearest = [&](const std::vector<FishShadow>& list) -> std::optional<FishShadow> {
        const FishShadow* best_f = nullptr;
        double best_d = match_radius_px + 1.0;
        for (const auto& f : list) {
            const double d_pred = std::hypot(static_cast<double>(f.cx - pred_xy.x),
                                             static_cast<double>(f.cy - pred_xy.y));
            const double d_bob = std::hypot(static_cast<double>(f.cx - bobber_xy.x),
                                            static_cast<double>(f.cy - bobber_xy.y));
            // 仅当候选明显偏离轨迹且紧贴未命中浮标自身时才剔除，防止在刚追上鱼头时把真鱼误滤掉。
            if (d_bob <= 18.0 * s && d_pred > 35.0 * s && bobber_state == BobberState::Miss) {
                continue;
            }
            if (d_pred <= match_radius_px && d_pred < best_d) {
                best_d = d_pred;
                best_f = &f;
            }
        }
        if (best_f != nullptr) {
            return *best_f;
        }
        return std::nullopt;
    };

    if (allow_local_crop && local_detect_fn && !frame_bgr.empty()) {
        const Rect crop = compute_aim_local_crop_rect(
            pred_xy, frame_bgr.width(), frame_bgr.height(), s, window_px_720);
        if (!crop.empty()) {
            res.crop_roi = crop;
            res.used_local_crop = true;
            const auto local_fishes = local_detect_fn(frame_bgr, crop);
            const auto local_hit = pick_nearest(local_fishes);
            if (local_hit.has_value()) {
                const bool near_edge = is_point_near_local_crop_edge(
                    Point{local_hit->cx, local_hit->cy}, crop,
                    frame_bgr.width(), frame_bgr.height(), s, edge_margin_px_720);
                if (!near_edge) {
                    res.matched = local_hit;
                    return res;
                }
                // 鱼影逼近局部裁窗内缘（触边）：无感回退全海面 ROI 复检防止游出窗外丢锁。
                res.fallback_due_to_edge = true;
                if (full_detect_fn) {
                    res.fell_back_to_full = true;
                    const auto full_hit = pick_nearest(full_detect_fn(frame_bgr));
                    res.matched = full_hit.has_value() ? full_hit : local_hit;
                    return res;
                }
                res.matched = local_hit;
                return res;
            }
            // 局部裁窗失锁：即刻无感回退全海面 ROI 复检。
            if (full_detect_fn) {
                res.fell_back_to_full = true;
                res.matched = pick_nearest(full_detect_fn(frame_bgr));
            }
            return res;
        }
    }

    if (full_detect_fn) {
        res.matched = pick_nearest(full_detect_fn(frame_bgr));
    }
    return res;
}

CastBodyPreAlignOutcome ensure_body_facing_fish_before_cast(
    TaskContext& ctx,
    VirtualJoystick& stick,
    Point fish_xy,
    double body_heading_screen_deg,
    bool mid_oblique_pitch,
    bool adjust_too_close_sector,
    bool force_align) {
    CastBodyPreAlignOutcome out{};
    out.new_body_heading_screen_deg = body_heading_screen_deg;
    if (!ctx.mapper || !ctx.clock || ctx.should_stop()) {
        return out;
    }
    const double s = std::max(0.25, ctx.mapper->scale());
    const Rect safe = ctx.mapper->safe_rect();
    const double player_x = static_cast<double>(safe.x) + static_cast<double>(safe.w) * 0.5;
    const double player_y = static_cast<double>(safe.y) + 420.0 * s;
    const double dx_720 = (static_cast<double>(fish_xy.x) - player_x) / s;
    const double dy_720 = (static_cast<double>(fish_xy.y) - player_y) / s;

    const ReticleSectorAssessment assess =
        assess_cast_sector_and_facing(dx_720, dy_720, body_heading_screen_deg, mid_oblique_pitch);
    out.fish_screen_deg = assess.fish_screen_deg;
    out.heading_diff_deg = assess.heading_diff_deg;
    const bool need_step_back =
        adjust_too_close_sector && (assess.dist_720 > 12.0) && (assess.dist_720 < (kReticleMinDist720 - 28.0));
    if (!assess.needs_body_pre_align && !need_step_back && !force_align) {
        return out;
    }

    if (stick.is_camera_held()) {
        stick.release_camera(TouchReleaseReason::Interact);
    }
    if (need_step_back) {
        const double back_angle = assess.pre_align_stick_angle_rad + VirtualJoystick::kPi;
        if (stick.step_move(back_angle, 0.85, 0.11, /*release_after=*/true)) {
            out.stepped_back_from_near_deadzone = true;
            if (!ctx.should_stop()) {
                // 后退步松手后预留短暂止步缓冲，避免 180° 反向回推与后退惯性粘连导致转不过身。
                ctx.clock->sleep_s(0.06);
            }
        }
    }
    if (ctx.should_stop()) {
        return out;
    }
    // 180° 后退回身需要更长的回推时长 (0.18s) 与转身稳定等待 (0.18s)，避免角色未转正就按下抛竿扔向岸边；
    // 红球早停触发 force_align 或常规大偏角预对准同样预留 0.16s 消化角色物理转身延迟。
    const double push_s = need_step_back
                              ? 0.18
                              : (force_align && !assess.needs_body_pre_align)
                                    ? kCastPreAlignMaxPushS
                                    : std::clamp(assess.pre_align_push_s, kCastPreAlignMinPushS, kCastPreAlignMaxPushS);
    const double settle_s = need_step_back ? 0.18 : 0.16;
    if (stick.step_move(assess.pre_align_stick_angle_rad, 0.85, push_s, /*release_after=*/true)) {
        out.aligned_pushed = true;
        out.push_duration_s = push_s;
        out.new_body_heading_screen_deg = assess.fish_screen_deg;
        if (!ctx.should_stop()) {
            ctx.clock->sleep_s(settle_s);
        }
        if (need_step_back) {
            detail::emit_info(ctx, "鱼影落入近距盲区（d=" +
                                       std::to_string(static_cast<int>(std::lround(assess.dist_720))) +
                                       "px < 145px），略退一步并回身面向鱼影");
        } else if (force_align && !assess.needs_body_pre_align) {
            detail::emit_info(ctx, "红球早停触发强制身体重对准，短推左摇杆 " +
                                       std::to_string(static_cast<int>(std::lround(push_s * 1000.0))) +
                                       "ms 转向面对鱼影");
        } else {
            detail::emit_info(ctx, "按下抛竿前身体偏角 " +
                                       std::to_string(static_cast<int>(std::lround(assess.heading_diff_deg))) +
                                       "° 超出 ±45° 门禁，短推左摇杆 " +
                                       std::to_string(static_cast<int>(std::lround(push_s * 1000.0))) +
                                       "ms 转向面对鱼影");
        }
    }
    return out;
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

} // namespace detail

} // namespace petit
