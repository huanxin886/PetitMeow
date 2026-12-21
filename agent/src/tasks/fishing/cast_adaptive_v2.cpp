#include "petit/cast_adaptive_v2.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <numbers>

#include "petit/pond.hpp"

namespace petit {

namespace {

constexpr double kPi = std::numbers::pi;

bool mask_hit_scaled(const ImageView& mask, Size frame_size, Point p) noexcept {
    if (mask.empty() || frame_size.width <= 0 || frame_size.height <= 0) {
        return false;
    }
    const int mx = static_cast<int>(std::clamp<std::int64_t>(
        static_cast<std::int64_t>(p.x) * mask.width() / frame_size.width, 0, mask.width() - 1));
    const int my = static_cast<int>(std::clamp<std::int64_t>(
        static_cast<std::int64_t>(p.y) * mask.height() / frame_size.height, 0, mask.height() - 1));
    return mask.ptr(mx, my)[0] > 0;
}

} // namespace

// ============================================================================
// 0. #1053 独立标定瞄准超时、等咬封顶与提前量探测预算守卫
// ============================================================================

double resolve_aim_window_default_s(CastStrategy strategy) noexcept {
    return (strategy == CastStrategy::IndependentReticle)
               ? kIndependentAimWindowDefaultS
               : kDefaultAimWindowS;
}

double resolve_inland_bite_timeout_s(double configured_bite_timeout_s, CastStrategy strategy) noexcept {
    const double raw = std::isfinite(configured_bite_timeout_s) ? configured_bite_timeout_s : kBiteTimeoutDefaultS;
    const double clamped = std::clamp(raw, kBiteTimeoutMinS, kBiteTimeoutMaxS);
    if (strategy == CastStrategy::IndependentReticle) {
        return std::min(clamped, kIndependentBiteTimeoutCapS);
    }
    return clamped;
}

LeadProbeBudgetGuard LeadProbeBudgetGuard::create(double now_s,
                                                  double budget_s,
                                                  double estimated_frame_s,
                                                  int max_steps,
                                                  int max_frames) noexcept {
    LeadProbeBudgetGuard g{};
    const double safe_now = std::isfinite(now_s) ? now_s : 0.0;
    const double safe_budget = (std::isfinite(budget_s) && budget_s > 0.0) ? budget_s : 0.0;
    const double frame_s = (std::isfinite(estimated_frame_s) && estimated_frame_s > 1e-3) ? estimated_frame_s : 0.12;
    const int est_frames = static_cast<int>(std::floor(safe_budget / frame_s));
    g.max_steps = std::max(0, max_steps);
    g.max_frames = std::max(0, std::min(max_frames, est_frames));
    g.deadline_s = safe_now + safe_budget;
    return g;
}

LeadProbeBudgetDecision LeadProbeBudgetGuard::check(int steps_used, int frames_used, double now_s) const noexcept {
    LeadProbeBudgetDecision out{};
    if (!std::isfinite(now_s) || now_s >= deadline_s) {
        out.allowed = false;
        out.stop_reason = "deadline_exceeded";
        return out;
    }
    if (steps_used >= max_steps) {
        out.allowed = false;
        out.stop_reason = "step_budget_exhausted";
        return out;
    }
    if (frames_used >= max_frames) {
        out.allowed = false;
        out.stop_reason = "frame_budget_exhausted";
        return out;
    }
    out.allowed = true;
    return out;
}

// ============================================================================
// 1. #884 AdaptiveFlickCalibrationStore
// ============================================================================

double AdaptiveFlickCalibrationStore::median_of(const std::deque<double>& dq) {
    if (dq.empty()) return 1.72;
    std::array<double, kWindow> tmp{};
    const std::size_t n = std::min(dq.size(), kWindow);
    for (std::size_t i = 0; i < n; ++i) tmp[i] = dq[i];
    for (std::size_t i = 1; i < n; ++i) {
        const double key = tmp[i];
        std::size_t j = i;
        while (j > 0 && tmp[j - 1] > key) {
            tmp[j] = tmp[j - 1];
            --j;
        }
        tmp[j] = key;
    }
    if (n % 2 == 1) return tmp[n / 2];
    return 0.5 * (tmp[n / 2 - 1] + tmp[n / 2]);
}

bool AdaptiveFlickCalibrationStore::push_filtered(std::deque<double>& dq, int& consecutive_rejects, double val) {
    if (!std::isfinite(val) || val < kMinGain || val > kMaxGain) {
        return false;
    }
    if (dq.size() >= static_cast<std::size_t>(kMinSamplesForCalibrated)) {
        const double med = median_of(dq);
        const double ratio = (val > med) ? (val / std::max(1e-6, med)) : (med / std::max(1e-6, val));
        if (ratio > 2.2) {
            if (++consecutive_rejects < 3) {
                return false;
            }
            // 连续 3 次有效区间样本持续偏离：判定冷启动误锁死或场景物理倍率已切换，重置窗口采信新基线。
            dq.clear();
        }
    }
    consecutive_rejects = 0;
    if (dq.size() >= kWindow) dq.pop_front();
    dq.push_back(val);
    return true;
}

AdaptiveFlickGainSnapshot AdaptiveFlickCalibrationStore::get(const AdaptiveFlickCalibKey& key,
                                                             double fallback_kx,
                                                             double fallback_ky) const {
    AdaptiveFlickGainSnapshot out{};
    out.kx = (std::isfinite(fallback_kx) && fallback_kx >= kMinGain && fallback_kx <= kMaxGain) ? fallback_kx : 1.72;
    out.ky = (std::isfinite(fallback_ky) && fallback_ky >= kMinGain && fallback_ky <= kMaxGain) ? fallback_ky : 1.72;
    const auto it = store_.find(key);
    if (it == store_.end()) {
        return out;
    }
    const Entry& e = it->second;
    out.samples_x = static_cast<int>(e.xs.size());
    out.samples_y = static_cast<int>(e.ys.size());
    if (!e.xs.empty()) {
        out.kx = median_of(e.xs);
        out.calibrated_x = (out.samples_x >= kMinSamplesForCalibrated);
    }
    if (!e.ys.empty()) {
        out.ky = median_of(e.ys);
        out.calibrated_y = (out.samples_y >= kMinSamplesForCalibrated);
    }
    return out;
}

bool AdaptiveFlickCalibrationStore::observe_x(const AdaptiveFlickCalibKey& key, double raw_kx) {
    auto& e = store_[key];
    return push_filtered(e.xs, e.rejects_x, raw_kx);
}

bool AdaptiveFlickCalibrationStore::observe_y(const AdaptiveFlickCalibKey& key, double raw_ky) {
    auto& e = store_[key];
    return push_filtered(e.ys, e.rejects_y, raw_ky);
}

void AdaptiveFlickCalibrationStore::reset_scene(std::string_view scene) {
    for (auto it = store_.begin(); it != store_.end();) {
        if (it->first.scene == scene) {
            it = store_.erase(it);
        } else {
            ++it;
        }
    }
}

void AdaptiveFlickCalibrationStore::reset_all() {
    store_.clear();
}

CameraPanCompensation compensate_camera_pan(double raw_reticle_dx_720,
                                            double raw_reticle_dy_720,
                                            double bg_flow_dx_720,
                                            double bg_flow_dy_720,
                                            bool bg_flow_confident,
                                            double fish_rel_dx_720,
                                            double fish_rel_dy_720,
                                            bool fish_rel_valid) noexcept {
    CameraPanCompensation out{};
    const double rx = std::isfinite(raw_reticle_dx_720) ? raw_reticle_dx_720 : 0.0;
    const double ry = std::isfinite(raw_reticle_dy_720) ? raw_reticle_dy_720 : 0.0;
    if (bg_flow_confident && std::isfinite(bg_flow_dx_720) && std::isfinite(bg_flow_dy_720)) {
        out.net_dx_720 = rx - bg_flow_dx_720;
        out.net_dy_720 = ry - bg_flow_dy_720;
        out.used_background_flow = true;
        return out;
    }
    if (fish_rel_valid && std::isfinite(fish_rel_dx_720) && std::isfinite(fish_rel_dy_720)) {
        out.net_dx_720 = fish_rel_dx_720;
        out.net_dy_720 = fish_rel_dy_720;
        out.used_fish_relative = true;
        return out;
    }
    out.net_dx_720 = rx;
    out.net_dy_720 = ry;
    return out;
}

Point compute_near_shore_inward_offset(const ImageView& water_mask,
                                       Size frame_size,
                                       Point fish_pt,
                                       double scale,
                                       double max_shift_720) noexcept {
    if (water_mask.empty() || water_mask.channels() != 1 ||
        frame_size.width <= 0 || frame_size.height <= 0 ||
        !std::isfinite(scale) || !std::isfinite(max_shift_720) || max_shift_720 <= 0.0) {
        return fish_pt;
    }
    const double s = std::max(0.25, scale);
    const int radius = std::max(8, static_cast<int>(std::lround(44.0 * s)));
    const int step = std::max(1, static_cast<int>(std::lround(4.0 * s)));

    int total = 0;
    int wet = 0;
    double sum_dx = 0.0;
    double sum_dy = 0.0;

    for (int dy = -radius; dy <= radius; dy += step) {
        const int py = fish_pt.y + dy;
        if (py < 0 || py >= frame_size.height) continue;
        for (int dx = -radius; dx <= radius; dx += step) {
            if (dx * dx + dy * dy > radius * radius) continue;
            const int px = fish_pt.x + dx;
            if (px < 0 || px >= frame_size.width) continue;
            ++total;
            if (mask_hit_scaled(water_mask, frame_size, {px, py})) {
                ++wet;
                sum_dx += static_cast<double>(dx);
                sum_dy += static_cast<double>(dy);
            }
        }
    }
    if (total == 0 || wet == 0) {
        return fish_pt;
    }
    const double wet_ratio = static_cast<double>(wet) / static_cast<double>(total);
    // 仅在贴岸区域（周边水域占比在 [0.20, 0.78]）触发向水体内部微偏移；纯开阔水不偏移。
    if (wet_ratio < 0.20 || wet_ratio > 0.78) {
        return fish_pt;
    }
    const double cx = sum_dx / static_cast<double>(wet);
    const double cy = sum_dy / static_cast<double>(wet);
    const double len = std::hypot(cx, cy);
    if (len < 2.0 * s) {
        return fish_pt;
    }
    const double min_shift_720 = std::min(4.0, max_shift_720);
    const double shift_720 = std::clamp(max_shift_720 * (0.85 - wet_ratio) / 0.65, min_shift_720, max_shift_720);
    const int nx = std::clamp(
        fish_pt.x + static_cast<int>(std::lround((cx / len) * shift_720 * s)),
        0, frame_size.width - 1);
    const int ny = std::clamp(
        fish_pt.y + static_cast<int>(std::lround((cy / len) * shift_720 * s)),
        0, frame_size.height - 1);
    // 仅当偏移后的点仍在水中时采纳。
    if (!mask_hit_scaled(water_mask, frame_size, {nx, ny})) {
        return fish_pt;
    }
    return Point{nx, ny};
}

// ============================================================================
// AdaptiveMotionLeadTracker
// ============================================================================

void AdaptiveMotionLeadTracker::reset() noexcept {
    has_prev_ = false;
    prev_t_ = 0.0;
    prev_x_ = 0.0;
    prev_y_ = 0.0;
    vx_ = 0.0;
    vy_ = 0.0;
    speed_px_s_ = 0.0;
    consistent_streak_ = 0;
    sharp_turn_ = false;
}

bool AdaptiveMotionLeadTracker::observe(double now_s, double x_720, double y_720,
                                        double max_match_dist_720) noexcept {
    if (!std::isfinite(now_s) || !std::isfinite(x_720) || !std::isfinite(y_720)) {
        return false;
    }
    if (!has_prev_) {
        has_prev_ = true;
        prev_t_ = now_s;
        prev_x_ = x_720;
        prev_y_ = y_720;
        vx_ = vy_ = speed_px_s_ = 0.0;
        consistent_streak_ = 0;
        sharp_turn_ = false;
        return true;
    }
    const double dt = now_s - prev_t_;
    if (dt < 0.01 || dt > 1.2) {
        reset();
        has_prev_ = true;
        prev_t_ = now_s;
        prev_x_ = x_720;
        prev_y_ = y_720;
        return false;
    }
    const double dx = x_720 - prev_x_;
    const double dy = y_720 - prev_y_;
    const double dist = std::hypot(dx, dy);
    if (dist > std::max(10.0, max_match_dist_720)) {
        reset();
        has_prev_ = true;
        prev_t_ = now_s;
        prev_x_ = x_720;
        prev_y_ = y_720;
        return false;
    }
    const double new_vx = dx / dt;
    const double new_vy = dy / dt;
    const double new_sp = std::hypot(new_vx, new_vy);

    if (speed_px_s_ >= 10.0 && new_sp >= 10.0) {
        const double cos_a = std::clamp((vx_ * new_vx + vy_ * new_vy) / (speed_px_s_ * new_sp), -1.0, 1.0);
        const double ang_deg = std::acos(cos_a) * (180.0 / kPi);
        if (ang_deg > 50.0) {
            sharp_turn_ = true;
            consistent_streak_ = 0;
        } else {
            sharp_turn_ = false;
            ++consistent_streak_;
        }
    } else if (new_sp >= 12.0) {
        sharp_turn_ = false;
        consistent_streak_ = std::max(consistent_streak_, 1);
    } else {
        sharp_turn_ = false;
        consistent_streak_ = 0;
    }

    vx_ = (consistent_streak_ >= 2) ? (0.45 * vx_ + 0.55 * new_vx) : new_vx;
    vy_ = (consistent_streak_ >= 2) ? (0.45 * vy_ + 0.55 * new_vy) : new_vy;
    speed_px_s_ = std::hypot(vx_, vy_);
    prev_t_ = now_s;
    prev_x_ = x_720;
    prev_y_ = y_720;
    return true;
}

bool AdaptiveMotionLeadTracker::continue_after_recheck_miss(double now_s, double x_720, double y_720,
                                                            double max_match_dist_720) noexcept {
    return observe(now_s, x_720, y_720, max_match_dist_720);
}

MotionLeadPrediction AdaptiveMotionLeadTracker::predict(bool enabled,
                                                        bool solid_line_locked,
                                                        bool crowded,
                                                        bool near_shore,
                                                        double feedback_interval_s) const noexcept {
    MotionLeadPrediction out{};
    out.speed_px_s_720 = speed_px_s_;
    if (!enabled) {
        out.skip_reason = "disabled";
        return out;
    }
    if (solid_line_locked) {
        out.skip_reason = "solid_line_locked";
        return out;
    }
    if (crowded) {
        out.skip_reason = "crowded";
        return out;
    }
    if (near_shore) {
        out.skip_reason = "near_shore";
        return out;
    }
    if (!has_prev_ || sharp_turn_) {
        out.skip_reason = sharp_turn_ ? "sharp_turn" : "no_track";
        return out;
    }
    if (speed_px_s_ < 12.0 || consistent_streak_ < 2) {
        out.skip_reason = (speed_px_s_ < 12.0) ? "stopped" : "unconfirmed_motion";
        return out;
    }
    const double safe_interval = std::isfinite(feedback_interval_s) ? feedback_interval_s : 0.12;
    const double dt_lead = std::clamp(safe_interval, 0.06, 0.28);
    double lx = vx_ * dt_lead;
    double ly = vy_ * dt_lead;
    const double mag = std::hypot(lx, ly);
    if (mag > kCastLeadMaxPx720) {
        const double scale = kCastLeadMaxPx720 / mag;
        lx *= scale;
        ly *= scale;
    }
    out.lead_x_720 = lx;
    out.lead_y_720 = ly;
    out.applied = true;
    return out;
}


} // namespace petit
