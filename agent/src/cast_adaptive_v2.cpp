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

// ============================================================================
// 2. #887 + #937 ReticleReachEllipse & DirectionSpeedTiers & 40px Safety Gate
// ============================================================================

int reticle_direction_sector_8(double dx_720, double dy_720) noexcept {
    if (!std::isfinite(dx_720) || !std::isfinite(dy_720)) {
        return 0;
    }
    // 屏幕坐标 +X 向右，+Y 向下；转为数学角（0=E, +45=NE, +90=N, +135=NW, ±180=W, -135=SW, -90=S, -45=SE）。
    double deg = std::atan2(-dy_720, dx_720) * (180.0 / kPi);
    if (deg < 0.0) deg += 360.0;
    const int idx = static_cast<int>(std::floor((deg + 22.5) / 45.0)) % 8;
    return std::clamp(idx, 0, 7);
}

ReticleReachEllipse::ReticleReachEllipse() {
    has_pt_.fill(false);
    px_.fill(0.0);
    py_.fill(0.0);
    dir_dist_.fill(300.0);
}

ReticleReachEllipse ReticleReachEllipse::default_pond_720() {
    // #937 鱼塘 1280x720 实测八方向默认可达快照：锚点 (804, 537) + 8 端点。
    ReticleReachEllipse e;
    e.set_anchor(804.0, 537.0);
    e.set_endpoint(0, 1130.0, 537.0);  // E
    e.set_endpoint(1, 1045.0, 355.0);  // NE
    e.set_endpoint(2, 804.0, 295.0);   // N
    e.set_endpoint(3, 560.0, 355.0);   // NW
    e.set_endpoint(4, 478.0, 537.0);   // W
    e.set_endpoint(5, 575.0, 680.0);   // SW
    e.set_endpoint(6, 804.0, 705.0);   // S
    e.set_endpoint(7, 1030.0, 680.0);  // SE
    return e;
}

void ReticleReachEllipse::set_anchor(double ax_720, double ay_720) noexcept {
    if (std::isfinite(ax_720) && std::isfinite(ay_720)) {
        anchor_x_ = ax_720;
        anchor_y_ = ay_720;
        refit();
    }
}

void ReticleReachEllipse::set_player_center(double px_720, double py_720) noexcept {
    if (std::isfinite(px_720) && std::isfinite(py_720)) {
        player_cx_ = px_720;
        player_cy_ = py_720;
        refit();
    }
}

void ReticleReachEllipse::set_endpoint(int dir_idx, double ex_720, double ey_720) noexcept {
    if (dir_idx < 0 || dir_idx >= kNumDirs || !std::isfinite(ex_720) || !std::isfinite(ey_720)) {
        return;
    }
    has_pt_[static_cast<std::size_t>(dir_idx)] = true;
    px_[static_cast<std::size_t>(dir_idx)] = ex_720;
    py_[static_cast<std::size_t>(dir_idx)] = ey_720;
    refit();
}

void ReticleReachEllipse::clear_endpoints() noexcept {
    has_pt_.fill(false);
    ellipse_valid_ = false;
    fallback_radius_ = 300.0;
    rx_ = fallback_radius_;
    ry_ = fallback_radius_;
    dir_dist_.fill(fallback_radius_);
    inner_radius_ = std::hypot(anchor_x_ - player_cx_, anchor_y_ - player_cy_);
}

int ReticleReachEllipse::valid_endpoint_count() const noexcept {
    int c = 0;
    for (bool b : has_pt_) {
        if (b) ++c;
    }
    return c;
}

bool ReticleReachEllipse::using_ellipse_fit() const noexcept {
    return ellipse_valid_;
}

double ReticleReachEllipse::inner_radius() const noexcept {
    return inner_radius_;
}

void ReticleReachEllipse::refit() noexcept {
    int count = 0;
    double sum_r = 0.0;
    double max_dx = 0.0;
    double max_dy = 0.0;
    double sum_dx2 = 0.0;
    double sum_dy2 = 0.0;
    std::array<bool, kNumDirs> valid_dist{};
    for (int i = 0; i < kNumDirs; ++i) {
        const auto ui = static_cast<std::size_t>(i);
        if (!has_pt_[ui]) continue;
        const double dx = px_[ui] - anchor_x_;
        const double dy = py_[ui] - anchor_y_;
        const double d = std::hypot(dx, dy);
        if (d < 20.0) continue;
        dir_dist_[ui] = d;
        valid_dist[ui] = true;
        sum_r += d;
        max_dx = std::max(max_dx, std::abs(dx));
        max_dy = std::max(max_dy, std::abs(dy));
        sum_dx2 += dx * dx;
        sum_dy2 += dy * dy;
        ++count;
    }
    if (count > 0) {
        fallback_radius_ = std::clamp(sum_r / static_cast<double>(count), 60.0, 650.0);
    } else {
        fallback_radius_ = 300.0;
    }
    for (int i = 0; i < kNumDirs; ++i) {
        const auto ui = static_cast<std::size_t>(i);
        if (!valid_dist[ui]) {
            dir_dist_[ui] = fallback_radius_;
        }
    }
    // #1053 inner_radius = min(锚点到玩家中心距离, 所有实测端点到玩家中心距离)，保证内孔与实测可达点自洽。
    double min_inner = std::hypot(anchor_x_ - player_cx_, anchor_y_ - player_cy_);
    for (int i = 0; i < kNumDirs; ++i) {
        const auto ui = static_cast<std::size_t>(i);
        if (!has_pt_[ui]) continue;
        min_inner = std::min(min_inner, std::hypot(px_[ui] - player_cx_, py_[ui] - player_cy_));
    }
    inner_radius_ = min_inner;
    if (count >= 5) {
        const double rms_x = std::sqrt(2.0 * sum_dx2 / static_cast<double>(count));
        const double rms_y = std::sqrt(2.0 * sum_dy2 / static_cast<double>(count));
        rx_ = std::clamp(0.5 * (max_dx + rms_x), 60.0, 650.0);
        ry_ = std::clamp(0.5 * (max_dy + rms_y), 60.0, 500.0);
        ellipse_valid_ = true;
    } else {
        ellipse_valid_ = false;
        rx_ = fallback_radius_;
        ry_ = fallback_radius_;
    }
}

bool ReticleReachEllipse::is_reachable(double x_720, double y_720, double margin_px_720) const noexcept {
    if (!std::isfinite(x_720) || !std::isfinite(y_720)) return false;
    // 内孔禁区校验：严格位于 inner_radius 以内（排除边界本身）视为不可达。
    if (inner_radius_ > 1e-6) {
        const double dist_to_player = std::hypot(x_720 - player_cx_, y_720 - player_cy_);
        if (dist_to_player + 1e-6 < inner_radius_) {
            return false;
        }
    }
    const double dx = x_720 - anchor_x_;
    const double dy = y_720 - anchor_y_;
    const double m = std::max(0.0, margin_px_720);
    if (ellipse_valid_) {
        const double ex = std::max(1.0, rx_ + m);
        const double ey = std::max(1.0, ry_ + m);
        const double norm2 = (dx * dx) / (ex * ex) + (dy * dy) / (ey * ey);
        return norm2 <= 1.0 + 1e-6;
    }
    const int sec = reticle_direction_sector_8(dx, dy);
    const double limit = has_pt_[static_cast<std::size_t>(sec)] ? dir_dist_[static_cast<std::size_t>(sec)] : fallback_radius_;
    return std::hypot(dx, dy) <= (limit + m);
}

std::pair<double, double> ReticleReachEllipse::clamp_to_reachable(double x_720, double y_720) const noexcept {
    if (is_reachable(x_720, y_720, 0.0)) {
        return {x_720, y_720};
    }
    const double dx = x_720 - anchor_x_;
    const double dy = y_720 - anchor_y_;
    if (ellipse_valid_) {
        const double norm = std::hypot(dx / std::max(1.0, rx_), dy / std::max(1.0, ry_));
        if (norm <= 1e-6) return {anchor_x_, anchor_y_};
        return {anchor_x_ + dx / norm, anchor_y_ + dy / norm};
    }
    const int sec = reticle_direction_sector_8(dx, dy);
    const double limit = has_pt_[static_cast<std::size_t>(sec)] ? dir_dist_[static_cast<std::size_t>(sec)] : fallback_radius_;
    const double d = std::hypot(dx, dy);
    if (d <= 1e-6) return {anchor_x_, anchor_y_};
    return {anchor_x_ + dx * (limit / d), anchor_y_ + dy * (limit / d)};
}

DirectionSpeedTiers::DirectionSpeedTiers() {
    reset();
}

void DirectionSpeedTiers::reset() noexcept {
    for (int i = 0; i < kNumSectors; ++i) {
        sectors_[static_cast<std::size_t>(i)] = SectorState{};
    }
    // #887 内置实测初始快照：NW（扇区 3）直接档 20.4809 px/s，其余方向 38 / 95 px/s。
    sectors_[3].direct_max = kDefaultNwDirectPxS;
}

ReticleSpeedTier DirectionSpeedTiers::classify(int sector, double speed_px_s,
                                               bool motion_lead_enabled) const noexcept {
    const int s = std::clamp(sector, 0, kNumSectors - 1);
    const double sp = std::max(0.0, std::isfinite(speed_px_s) ? speed_px_s : 0.0);
    const auto& st = sectors_[static_cast<std::size_t>(s)];
    if (sp <= st.direct_max) {
        return ReticleSpeedTier::Direct;
    }
    if (motion_lead_enabled && sp <= st.predict_max) {
        return ReticleSpeedTier::Predict;
    }
    return ReticleSpeedTier::FollowWait;
}

void DirectionSpeedTiers::record_outcome(int sector,
                                         ReticleSpeedTier used_tier,
                                         double speed_px_s,
                                         ReticleCastOutcome outcome) noexcept {
    if (outcome == ReticleCastOutcome::EmptyOrCancelled || !std::isfinite(speed_px_s) || speed_px_s < 0.0) {
        return;
    }
    const int s = std::clamp(sector, 0, kNumSectors - 1);
    auto& st = sectors_[static_cast<std::size_t>(s)];

    if (outcome == ReticleCastOutcome::Escaped) {
        if (used_tier == ReticleSpeedTier::Direct) {
            st.direct_clean_streak = 0;
            const double tightened = std::min(st.direct_max * 0.90, speed_px_s * 0.92);
            st.direct_max = std::clamp(tightened, kMinSpeedPxS, kMaxSpeedPxS);
        } else if (used_tier == ReticleSpeedTier::Predict) {
            st.predict_clean_streak = 0;
            const double tightened = std::min(st.predict_max * 0.90, speed_px_s * 0.92);
            st.predict_max = std::clamp(std::max(tightened, st.direct_max), kMinSpeedPxS, kMaxSpeedPxS);
        }
        return;
    }

    // Caught: 仅在接近当前上限（>= 75% 上限）连续 2 次干净钓获时小步放宽。
    if (used_tier == ReticleSpeedTier::Direct) {
        if (speed_px_s >= st.direct_max * 0.75) {
            ++st.direct_clean_streak;
            if (st.direct_clean_streak >= 2) {
                st.direct_clean_streak = 0;
                st.direct_max = std::clamp(st.direct_max + 4.0, kMinSpeedPxS, std::min(st.predict_max, kMaxSpeedPxS));
            }
        }
    } else if (used_tier == ReticleSpeedTier::Predict) {
        if (speed_px_s >= st.predict_max * 0.75) {
            ++st.predict_clean_streak;
            if (st.predict_clean_streak >= 2) {
                st.predict_clean_streak = 0;
                st.predict_max = std::clamp(st.predict_max + 6.0, st.direct_max, kMaxSpeedPxS);
            }
        }
    }
}

double DirectionSpeedTiers::direct_limit(int sector) const noexcept {
    return sectors_[static_cast<std::size_t>(std::clamp(sector, 0, kNumSectors - 1))].direct_max;
}

double DirectionSpeedTiers::predict_limit(int sector) const noexcept {
    return sectors_[static_cast<std::size_t>(std::clamp(sector, 0, kNumSectors - 1))].predict_max;
}

ReleaseSafetyGateDecision evaluate_release_safety_gate(const ReleaseSafetyGateInput& in) noexcept {
    ReleaseSafetyGateDecision out{};
    out.max_recenter_allowed = in.tracked_target ? 1 : 2;

    // 例外：未单独检出鱼影但白实线连续稳定锁定时，允许按实线确认直放。
    if (!in.has_fish) {
        if (in.solid_line_stable) {
            out.action = ReleaseSafetyAction::ReleaseDirect;
            out.reason = "solid_line_no_fish_exception";
        } else {
            out.action = ReleaseSafetyAction::ContinueAimOrCancel;
            out.reason = "no_fish_unstable_line";
        }
        return out;
    }

    const double off = std::isfinite(in.offset_720) ? std::max(0.0, in.offset_720) : 999.0;

    // #937 40px 强制安全门禁：偏移 >= 40px 时绝不直接松手（哪怕处于限幅或直接/预判档）。
    if (off >= kDirectCastSafetyGatePx720) {
        if (in.recenter_count < out.max_recenter_allowed && in.has_time_budget) {
            out.action = ReleaseSafetyAction::Recenter;
            out.reason = "offset_ge_40px_recenter";
        } else {
            out.action = ReleaseSafetyAction::ContinueAimOrCancel;
            out.reason = "offset_ge_40px_block_release";
        }
        return out;
    }

    // 偏移 < 40px：边缘限幅可跳过收心直接放行。
    if (in.clamped_at_edge) {
        out.action = ReleaseSafetyAction::ReleaseDirect;
        out.reason = "clamped_under_40px_release";
        return out;
    }

    // 偏移 < 40px 且处于直接/预判档，或已足够居中，或已达收心上限 -> 直接松手。
    if (in.in_direct_or_predict_tier || off < in.min_offset_720 ||
        in.recenter_count >= out.max_recenter_allowed || !in.has_time_budget) {
        out.action = ReleaseSafetyAction::ReleaseDirect;
        out.reason = in.in_direct_or_predict_tier ? "two_step_direct_release" : "within_tolerance_or_capped";
        return out;
    }

    out.action = ReleaseSafetyAction::Recenter;
    out.reason = "recenter_within_budget";
    return out;
}

// ============================================================================
// 3. #896 + #905 Pond White-Line Corridor & Corner Grab
// ============================================================================

WhiteLineCorridorPlan plan_white_line_corridor_step(double bearing_deg,
                                                    double lateral_err_720,
                                                    bool sharp_corner_90,
                                                    bool legacy_white_line) noexcept {
    WhiteLineCorridorPlan plan{};
    if (legacy_white_line) {
        // #905 white_line_legacy：跳过斜向走廊横移解耦与直角弯单步直转，回退经典 38° 解锁阈值。
        plan.pivot_unlock_deg = kPondPivotUnlockLegacyDeg;
        plan.preferred_side_trigger_deg = 12.0;
        plan.preferred_side_penalty_deg = 95.0;
        return plan;
    }

    plan.pivot_unlock_deg = kPondPivotUnlockAlignedDeg;
    plan.preferred_side_trigger_deg = kPondPreferredSideTriggerDeg;
    plan.preferred_side_penalty_deg = kPondPreferredSidePenaltyDeg;

    const double abs_b = std::abs(std::isfinite(bearing_deg) ? bearing_deg : 0.0);
    if (sharp_corner_90 && abs_b >= 68.0) {
        plan.use_single_step_90_turn = true;
        plan.turn_sign = (bearing_deg >= 0.0) ? 1.0 : -1.0;
        return plan;
    }
    if (abs_b <= 24.0 && std::isfinite(lateral_err_720) && std::abs(lateral_err_720) >= 16.0) {
        plan.use_lateral_strafe = true;
        plan.strafe_sign = (lateral_err_720 >= 0.0) ? 1.0 : -1.0;
    }
    return plan;
}

bool should_grab_outer_corner_fish(double turn_bearing_deg,
                                   Point feet,
                                   Point fish,
                                   const ImageView& water_mask,
                                   Size frame_size,
                                   double scale,
                                   bool legacy_white_line) noexcept {
    if (legacy_white_line || !std::isfinite(turn_bearing_deg) || std::abs(turn_bearing_deg) < 55.0) {
        return false;
    }
    const double s = std::max(0.25, scale);
    const double dx_720 = static_cast<double>(fish.x - feet.x) / s;
    const double dy_720 = static_cast<double>(fish.y - feet.y) / s;
    const double dist_720 = std::hypot(dx_720, dy_720);
    if (dist_720 < 90.0 || dist_720 > 380.0) {
        return false;
    }
    // 拐弯外侧或正前方待离场扇区（转头背离前抢钓）：右转(+bearing)时外侧在左/前，左转(-bearing)时外侧在右/前。
    const bool outer_or_ahead = (dy_720 <= 60.0) &&
                                ((turn_bearing_deg > 0.0 && dx_720 <= 120.0) ||
                                 (turn_bearing_deg < 0.0 && dx_720 >= -120.0));
    if (!outer_or_ahead) {
        return false;
    }
    if (!water_mask.empty()) {
        return detail::pond_has_single_shore(water_mask, frame_size, feet, fish, s);
    }
    return true;
}

// ============================================================================
// 4. #983 Direct-Push Fast Aim & OCR Gating
// ============================================================================

bool should_skip_confirm_stamina_ocr(bool food_vision_ready,
                                     bool toast_ready,
                                     bool has_center_toast_pill,
                                     bool stamina_healthy,
                                     bool rod_active) noexcept {
    if (!food_vision_ready || !toast_ready || has_center_toast_pill) {
        return false;
    }
    return stamina_healthy || rod_active;
}

bool should_run_aim_stamina_ocr(CastStrategy strategy,
                                bool reticle_ever_seen,
                                bool food_vision_ready,
                                bool toast_ready,
                                bool has_center_toast_pill,
                                bool stamina_healthy,
                                int none_streak,
                                int red_streak,
                                double dt_since_last_ocr_s) noexcept {
    if (!std::isfinite(dt_since_last_ocr_s) || dt_since_last_ocr_s < 0.80) {
        return false;
    }
    if (has_center_toast_pill) {
        return true;
    }
    if (strategy == CastStrategy::FlickCast && reticle_ever_seen &&
        food_vision_ready && toast_ready && stamina_healthy) {
        return false;
    }
    return (none_streak >= 1) || (red_streak >= 4);
}

double resolve_recenter_min_offset_720(CastStrategy strategy, int recenter_attempt) noexcept {
    const bool second_or_later = (recenter_attempt >= 1);
    if (strategy == CastStrategy::FlickCast) {
        return second_or_later ? 25.0 : 23.0;
    }
    if (strategy == CastStrategy::AdaptiveFlick || strategy == CastStrategy::IndependentReticle) {
        return second_or_later ? 18.0 : kAdaptiveCenterMinOffset720;
    }
    return second_or_later ? 18.0 : kCastCenterMinOffset720;
}

// ============================================================================
// 5. #793 7-Grid Pond Trial Cast & Crop-Recheck Fix
// ============================================================================

Point PondTrialCastController::next_trial_target(Point feet, Size frame_size, double scale) noexcept {
    const double s = std::isfinite(scale) ? std::max(0.25, scale) : 1.0;
    const int slot = (next_idx_ % kGridCells) - 3;  // -3, -2, -1, 0, +1, +2, +3
    next_idx_ = (next_idx_ + 1) % kGridCells;

    const double dx_720 = static_cast<double>(slot) * 58.0;
    const double dy_720 = -(220.0 - std::abs(static_cast<double>(slot)) * 12.0);
    const int tx = std::clamp(
        feet.x + static_cast<int>(std::lround(dx_720 * s)),
        0, std::max(0, frame_size.width - 1));
    const int ty = std::clamp(
        feet.y + static_cast<int>(std::lround(dy_720 * s)),
        0, std::max(0, frame_size.height - 1));
    return Point{tx, ty};
}

Point PondTrialCastController::remap_crop_recheck_point(const Rect& crop_roi,
                                                        Point local_pt,
                                                        Size frame_size) noexcept {
    const int gx = crop_roi.x + local_pt.x;
    const int gy = crop_roi.y + local_pt.y;
    return Point{
        std::clamp(gx, 0, std::max(0, frame_size.width - 1)),
        std::clamp(gy, 0, std::max(0, frame_size.height - 1)),
    };
}

} // namespace petit
