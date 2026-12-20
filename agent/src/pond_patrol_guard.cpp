#include "pond_patrol_guard.hpp"

#include <algorithm>
#include <cmath>

namespace petit {

int pond_progressive_search_sector_step(int tick_index) noexcept {
    if (tick_index < 0 || tick_index >= kPondMaxNonProgressSearchTicks) {
        return 0;
    }
    return kPondProgressiveSearchSweep[static_cast<std::size_t>(tick_index) %
                                       kPondProgressiveSearchSweep.size()];
}

bool pond_calibration_jump_valid(double prev_dist_px,
                                 double cur_dist_px,
                                 double synth_bearing_deg) noexcept {
    if (std::abs(synth_bearing_deg) > kPondCamCalibMaxSynthBearingDeg) {
        return false;
    }
    if (std::abs(cur_dist_px - prev_dist_px) > kPondCamCalibMaxDistJumpPx) {
        return false;
    }
    return true;
}

void PondPivotEscapeGuard::reset() noexcept {
    last_sign_ = 0;
    flip_streak_ = 0;
    pivot_ticks_ = 0;
}

bool PondPivotEscapeGuard::observe(bool pivot_active, double bearing_deg) noexcept {
    if (!pivot_active) {
        reset();
        return false;
    }
    ++pivot_ticks_;
    const double abs_b = std::abs(bearing_deg);
    const int sign = (bearing_deg > 1e-6) ? 1 : ((bearing_deg < -1e-6) ? -1 : 0);
    if (sign != 0) {
        if (last_sign_ != 0 && sign != last_sign_ && abs_b <= kPondPivotEscapeFlipMaxBearingDeg) {
            ++flip_streak_;
        } else if (abs_b > kPondPivotEscapeFlipMaxBearingDeg) {
            flip_streak_ = 0;
        }
        last_sign_ = sign;
    }

    if (flip_streak_ >= kPondPivotEscapeFlipStreak && abs_b <= kPondPivotEscapeFlipMaxBearingDeg) {
        reset();
        return true;
    }
    if (pivot_ticks_ >= kPondPivotEscapeMaxTicks && abs_b <= kPondPivotEscapeMaxBearingDeg) {
        reset();
        return true;
    }
    return false;
}

void PondMissingLineResetGuard::reset() noexcept {
    missing_streak_ = 0;
    last_follow_bearing_deg_ = 0.0;
    has_follow_bearing_ = false;
}

void PondMissingLineResetGuard::observe_follow(double bearing_deg) noexcept {
    missing_streak_ = 0;
    last_follow_bearing_deg_ = bearing_deg;
    has_follow_bearing_ = true;
}

bool PondMissingLineResetGuard::observe_missing() noexcept {
    ++missing_streak_;
    if (missing_streak_ >= kPondMissingLineResetStreak) {
        return true;
    }
    // 仅在上一帧偏角仍处于稳定直行带内（<=45°）时容忍单帧瞬时丢线；大偏角丢线立即允许重置。
    if (has_follow_bearing_ && std::abs(last_follow_bearing_deg_) <= kPondMissingLineStableBearingDeg) {
        return false;
    }
    return true;
}

std::optional<double> pond_corner_leg_slope(PondCornerPoint near_xy,
                                            PondCornerPoint far_xy,
                                            PondCornerPoint player_xy,
                                            bool found,
                                            bool at_dead_end,
                                            double max_slope) noexcept {
    if (!found || at_dead_end) {
        return std::nullopt;
    }
    const double run = far_xy.x - near_xy.x;
    if (std::abs(run) < kPondCornerMinRunPx || (near_xy.x - player_xy.x) * run < 0.0) {
        return std::nullopt;
    }
    const double slope = (far_xy.y - near_xy.y) / run;
    if (std::abs(slope) > max_slope) {
        return std::nullopt;
    }
    return slope;
}

std::optional<double> pond_corner_ahead_px(PondCornerPoint near_xy,
                                           PondCornerPoint far_xy,
                                           PondCornerPoint player_xy,
                                           bool found,
                                           bool at_dead_end,
                                           std::optional<double> leg_slope_override,
                                           double max_slope) noexcept {
    const auto raw_slope = pond_corner_leg_slope(near_xy, far_xy, player_xy, found, at_dead_end, max_slope);
    if (!raw_slope.has_value()) {
        return std::nullopt;
    }
    const double slope = leg_slope_override.value_or(*raw_slope);
    return player_xy.y - (near_xy.y + (player_xy.x - near_xy.x) * slope);
}

void PondCornerApproachGuard::reset() noexcept {
    slopes_.clear();
    stall_taps_ = 0;
    steps_ = 0;
    skipped_ = false;
}

void PondCornerApproachGuard::observe_slope(std::optional<double> slope) {
    if (!slope.has_value()) {
        return;
    }
    constexpr std::size_t kMaxSlopeHistory = 32;
    if (slopes_.size() >= kMaxSlopeHistory) {
        slopes_.erase(slopes_.begin());
    }
    slopes_.push_back(*slope);
}

double PondCornerApproachGuard::effective_slope() const {
    if (slopes_.empty()) {
        return 0.0;
    }
    std::vector<double> values = slopes_;
    values.push_back(0.0);
    std::sort(values.begin(), values.end());
    const std::size_t n = values.size();
    if (n % 2 == 1) {
        return values[n / 2];
    }
    return 0.5 * (values[n / 2 - 1] + values[n / 2]);
}

bool PondCornerApproachGuard::record_tap_progress(double prev_ahead_px, double cur_ahead_px) noexcept {
    ++steps_;
    const double moved = prev_ahead_px - cur_ahead_px;
    if (moved < kPondCornerMinProgressPx) {
        ++stall_taps_;
        if (stall_taps_ >= kPondCornerStallTaps) {
            skipped_ = true;
        }
    } else {
        stall_taps_ = 0;
    }
    if (steps_ >= kPondCornerMaxSteps) {
        skipped_ = true;
    }
    return !skipped_;
}

void PondReseatProgressGuard::reset() noexcept {
    active_ = false;
    started_s_ = 0.0;
    progress_px_720_ = 0.0;
}

void PondReseatProgressGuard::begin(double now_s) noexcept {
    active_ = true;
    started_s_ = now_s;
    progress_px_720_ = 0.0;
}

bool PondReseatProgressGuard::observe_moved(double vo_norm_px_720) noexcept {
    if (!std::isfinite(vo_norm_px_720) || vo_norm_px_720 < kPondReseatMinStepProgressPx720) {
        return false;
    }
    if (active_) {
        progress_px_720_ += vo_norm_px_720;
    }
    return true;
}

bool PondReseatProgressGuard::confirmed_escaped() const noexcept {
    return active_ && progress_px_720_ >= kPondReseatEscapeProgressPx720;
}

bool PondReseatProgressGuard::should_escalate_to_bypass(double now_s) const noexcept {
    if (!active_) {
        return false;
    }
    return (now_s - started_s_) >= kPondReseatEscalationTimeoutS &&
           progress_px_720_ < kPondReseatEscapeProgressPx720;
}

double compute_pond_water_camera_yaw_dx720(double water_x_720,
                                           double water_y_720,
                                           double feet_x_720,
                                           double feet_y_720,
                                           double deg_per_px_720,
                                           double deadband_deg,
                                           double max_step_dx_720,
                                           double target_bearing_deg) noexcept {
    if (!std::isfinite(water_x_720) || !std::isfinite(water_y_720) ||
        !std::isfinite(feet_x_720) || !std::isfinite(feet_y_720)) {
        return 0.0;
    }
    const double dx = water_x_720 - feet_x_720;
    const double dy_up = feet_y_720 - water_y_720;
    if (std::hypot(dx, dy_up) < 12.0) {
        return 0.0;
    }
    constexpr double kRadToDeg = 180.0 / 3.14159265358979323846;
    const double bearing_deg = std::atan2(dx, dy_up) * kRadToDeg;
    const double eff_target = std::isfinite(target_bearing_deg)
                                  ? std::clamp(target_bearing_deg, -90.0, 90.0)
                                  : 0.0;
    const double error_deg = std::remainder(bearing_deg - eff_target, 360.0);
    if (std::abs(error_deg) <= std::max(0.0, deadband_deg)) {
        return 0.0;
    }
    const double eff_deg_per_px = std::clamp(deg_per_px_720, 0.08, 1.0);
    const double capped_max = std::clamp(max_step_dx_720, 40.0, 280.0);
    const double raw_dx = (error_deg / eff_deg_per_px) * 0.65;
    const double clamped = std::clamp(raw_dx, -capped_max, capped_max);
    if (std::abs(clamped) < 24.0) {
        return 0.0;
    }
    return clamped;
}

int detect_initial_pond_water_side_720(const ImageView& water_mask,
                                       const Rect& geometry,
                                       double scale,
                                       double feet_x_720,
                                       double feet_y_720) noexcept {
    const auto wc = compute_weighted_water_centroid_720(
        water_mask, geometry, scale, feet_x_720, feet_y_720);
    if (!wc.has_value()) {
        return 0;
    }
    const double dx = wc->x - feet_x_720;
    if (std::abs(dx) >= 12.0) {
        return (dx < 0.0) ? -1 : 1;
    }
    // 质心恰在中轴附近时，按左右半屏近岸加权水体面积决胜。
    const int mw = water_mask.width();
    const int mh = water_mask.height();
    const double inv_s = 1.0 / std::max(0.25, scale);
    const double sx_to_720 = (static_cast<double>(geometry.w) / static_cast<double>(mw)) * inv_s;
    const double sy_to_720 = (static_cast<double>(geometry.h) / static_cast<double>(mh)) * inv_s;
    const double ox_720 = static_cast<double>(geometry.x) * inv_s;
    const double oy_720 = static_cast<double>(geometry.y) * inv_s;
    double left_w = 0.0;
    double right_w = 0.0;
    for (int y = 0; y < mh; ++y) {
        const std::uint8_t* row = water_mask.row(y);
        const double py_720 = oy_720 + (static_cast<double>(y) + 0.5) * sy_to_720;
        const double dy = py_720 - feet_y_720;
        for (int x = 0; x < mw; ++x) {
            if (row[x] == 0) continue;
            const double px_720 = ox_720 + (static_cast<double>(x) + 0.5) * sx_to_720;
            const double dist = std::hypot(px_720 - feet_x_720, dy);
            const double w = (dist <= 280.0) ? 3.0 : ((dist <= 460.0) ? 1.5 : 0.4);
            if (px_720 < feet_x_720) {
                left_w += w;
            } else if (px_720 > feet_x_720) {
                right_w += w;
            }
        }
    }
    if (left_w == right_w) return 0;
    return (left_w > right_w) ? -1 : 1;
}

double compute_pond_continuous_water_slew_dx720(double water_x_720,
                                                double water_y_720,
                                                double feet_x_720,
                                                double feet_y_720,
                                                double deg_per_px_720,
                                                double deadband_deg,
                                                double gain,
                                                double max_step_dx_720) noexcept {
    if (!std::isfinite(water_x_720) || !std::isfinite(water_y_720) ||
        !std::isfinite(feet_x_720) || !std::isfinite(feet_y_720)) {
        return 0.0;
    }
    const double dx = water_x_720 - feet_x_720;
    const double dy_up = feet_y_720 - water_y_720;
    if (std::hypot(dx, dy_up) < 12.0) {
        return 0.0;
    }
    constexpr double kRadToDeg = 180.0 / 3.14159265358979323846;
    const double bearing_deg = std::atan2(dx, dy_up) * kRadToDeg;
    if (std::abs(bearing_deg) <= std::max(0.0, deadband_deg)) {
        return 0.0;
    }
    const double eff_deg_per_px = std::clamp(deg_per_px_720, 0.08, 1.0);
    const double eff_gain = std::clamp(gain, 0.10, 1.0);
    const double capped_max = std::clamp(max_step_dx_720, 16.0, 120.0);
    const double raw_dx = (bearing_deg / eff_deg_per_px) * eff_gain;
    const double clamped = std::clamp(raw_dx, -capped_max, capped_max);
    if (std::abs(clamped) < 10.0) {
        return 0.0;
    }
    return clamped;
}

void PondWaterCameraTracker::reset() noexcept {
    deadband_streak_ = 0;
    behind_streak_ = 0;
    missing_water_streak_ = 0;
    slew_since_vo_ = 0;
    last_yaw_sign_ = 0;
}

PondWaterSlewDecision PondWaterCameraTracker::observe_skipped() noexcept {
    slew_since_vo_ = 0;
    behind_streak_ = 0;
    deadband_streak_ = 0;
    missing_water_streak_ = 0;
    PondWaterSlewDecision decision{};
    decision.should_release_camera = true;
    decision.zone = PondWaterZone::None;
    return decision;
}

PondWaterSlewDecision PondWaterCameraTracker::observe_missing_water(int locked_water_side,
                                                                    double deg_per_px_720) noexcept {
    if (locked_water_side == 0) {
        return observe_skipped();
    }
    const int side_sign = (locked_water_side < 0) ? -1 : 1;
    deadband_streak_ = 0;
    ++missing_water_streak_;
    ++behind_streak_;

    PondWaterSlewDecision decision{};
    decision.zone = PondWaterZone::Behind;
    if (missing_water_streak_ >= 2) {
        decision.prefer_stop_realign = true;
    }
    if (slew_since_vo_ >= 6) {
        decision.should_slew = false;
        decision.dx_720 = 0.0;
        slew_since_vo_ = 0;
        return decision;
    }
    const double eff_deg_per_px = std::clamp(deg_per_px_720, 0.08, 1.0);
    const double step_deg = (missing_water_streak_ >= 2) ? 26.0 : 16.0;
    const double raw_dx = static_cast<double>(side_sign) * (step_deg / eff_deg_per_px);
    const double cap = (missing_water_streak_ >= 2) ? 115.0 : 75.0;
    decision.dx_720 = std::clamp(raw_dx, -cap, cap);
    decision.should_slew = true;
    last_yaw_sign_ = side_sign;
    ++slew_since_vo_;
    return decision;
}

PondWaterSlewDecision PondWaterCameraTracker::evaluate(double water_x_720,
                                                       double water_y_720,
                                                       double feet_x_720,
                                                       double feet_y_720,
                                                       double deg_per_px_720,
                                                       int locked_water_side) noexcept {
    return evaluate_with_heading(
        water_x_720, water_y_720, feet_x_720, feet_y_720, std::nullopt, deg_per_px_720, locked_water_side);
}

PondWaterSlewDecision PondWaterCameraTracker::evaluate_with_heading(double water_x_720,
                                                                    double water_y_720,
                                                                    double feet_x_720,
                                                                    double feet_y_720,
                                                                    std::optional<double> route_heading_rad,
                                                                    double deg_per_px_720,
                                                                    int locked_water_side) noexcept {
    if (!std::isfinite(water_x_720) || !std::isfinite(water_y_720) ||
        !std::isfinite(feet_x_720) || !std::isfinite(feet_y_720)) {
        return observe_skipped();
    }
    const double dx = water_x_720 - feet_x_720;
    const double dy_up = feet_y_720 - water_y_720;
    if (std::hypot(dx, dy_up) < 12.0) {
        return observe_skipped();
    }

    missing_water_streak_ = 0;

    constexpr double kPi = 3.14159265358979323846;
    constexpr double kRadToDeg = 180.0 / kPi;
    const double bearing_deg = std::atan2(dx, dy_up) * kRadToDeg;
    const int side_sign = (locked_water_side < 0) ? -1 : ((locked_water_side > 0) ? 1 : 0);
    const double target_bearing_deg = static_cast<double>(side_sign) * kPondWaterSideTargetBearingDeg;
    const double deadband_deg = (side_sign != 0) ? kPondWaterSideDeadbandDeg : 10.0;
    const double error_deg = std::remainder(bearing_deg - target_bearing_deg, 360.0);
    const double abs_error = std::abs(error_deg);
    const double eff_deg_per_px = std::clamp(deg_per_px_720, 0.08, 1.0);

    PondWaterSlewDecision decision{};

    // 固定保水侧模式下，水体只要在锁定侧或前方/后侧拐角安全区（bearing * side_sign ∈ [-20°, 165°]），
    // 完全以白线前进航向（将沿线方向平滑强转正到屏幕正上方 -90°）为主，绝不在 L 形拐角处被水体质心反向拉扯，
    // 也不再设置 prefer_stop_realign 与主拐角前向门控打架；
    // 只有水体彻底越界跑到对侧（signed_bearing < -20°）时，才交由下方保水侧修正逻辑强制拉回锁定侧。
    const double signed_bearing = bearing_deg * static_cast<double>(side_sign);
    const bool water_on_locked_side =
        (side_sign != 0) && (signed_bearing >= -20.0) && (signed_bearing <= 165.0);
    if (side_sign != 0 && water_on_locked_side && route_heading_rad.has_value() &&
        std::isfinite(*route_heading_rad)) {
        double heading_err_deg =
            std::remainder(*route_heading_rad - (-kPi * 0.5), 2.0 * kPi) * kRadToDeg;
        const double abs_h_err = std::abs(heading_err_deg);
        constexpr double kHeadingDeadbandDeg = 10.0;
        if (abs_h_err <= kHeadingDeadbandDeg) {
            decision.zone = PondWaterZone::Ahead;
            decision.should_slew = false;
            decision.dx_720 = 0.0;
            ++deadband_streak_;
            if (deadband_streak_ >= 2) {
                decision.should_release_camera = true;
            }
            behind_streak_ = 0;
            slew_since_vo_ = 0;
            return decision;
        }
        deadband_streak_ = 0;
        behind_streak_ = 0;
        if (slew_since_vo_ >= 18) {
            decision.zone = (abs_h_err >= 45.0) ? PondWaterZone::Behind : PondWaterZone::Side;
            decision.should_slew = false;
            decision.dx_720 = 0.0;
            slew_since_vo_ = 0;
            return decision;
        }
        if (abs_h_err >= 135.0 && last_yaw_sign_ != 0) {
            heading_err_deg = static_cast<double>(last_yaw_sign_) * abs_h_err;
        }
        const double gain = (abs_h_err >= 30.0) ? 0.85 : 0.70;
        const double cap = (abs_h_err >= 30.0) ? 160.0 : 110.0;
        const double raw_dx = (heading_err_deg / eff_deg_per_px) * gain;
        const double clamped = std::clamp(raw_dx, -cap, cap);
        if (std::abs(clamped) >= 12.0) {
            decision.zone = (abs_h_err >= 45.0) ? PondWaterZone::Behind : PondWaterZone::Side;
            decision.dx_720 = clamped;
            decision.should_slew = true;
            last_yaw_sign_ = (clamped > 0.0) ? 1 : -1;
            ++slew_since_vo_;
            return decision;
        }
        return decision;
    }

    if (dy_up > 0.0 && abs_error <= deadband_deg) {
        decision.zone = PondWaterZone::Ahead;
        decision.should_slew = false;
        decision.dx_720 = 0.0;
        ++deadband_streak_;
        if (deadband_streak_ >= 2) {
            decision.should_release_camera = true;
        }
        behind_streak_ = 0;
        slew_since_vo_ = 0;
        return decision;
    }

    const bool side_zone = (side_sign != 0)
                               ? (dy_up > 0.0 && abs_error <= 80.0)
                               : (dy_up > 0.0 && abs_error <= 75.0);
    if (side_zone) {
        decision.zone = PondWaterZone::Side;
        deadband_streak_ = 0;
        behind_streak_ = 0;

        if (slew_since_vo_ >= 6) {
            decision.should_slew = false;
            decision.dx_720 = 0.0;
            slew_since_vo_ = 0;
            return decision;
        }

        const double raw_dx = (error_deg / eff_deg_per_px) * 0.55;
        const double clamped = std::clamp(raw_dx, -75.0, 75.0);
        if (std::abs(clamped) < 10.0) {
            decision.should_slew = false;
            decision.dx_720 = 0.0;
            slew_since_vo_ = 0;
            return decision;
        }

        decision.dx_720 = clamped;
        decision.should_slew = true;
        last_yaw_sign_ = (clamped > 0.0) ? 1 : -1;
        ++slew_since_vo_;
        return decision;
    }

    decision.zone = PondWaterZone::Behind;
    deadband_streak_ = 0;
    ++behind_streak_;
    if (behind_streak_ >= 2) {
        decision.prefer_stop_realign = true;
    }

    if (slew_since_vo_ >= 6) {
        decision.should_slew = false;
        decision.dx_720 = 0.0;
        slew_since_vo_ = 0;
        return decision;
    }

    double eff_error_deg = error_deg;
    if (abs_error >= 150.0) {
        const int dir_sign = (last_yaw_sign_ != 0)
                                 ? last_yaw_sign_
                                 : ((side_sign != 0) ? side_sign : ((dx >= 0.0) ? 1 : -1));
        eff_error_deg = static_cast<double>(dir_sign) * abs_error;
    }

    const double raw_dx = (eff_error_deg / eff_deg_per_px) * 0.75;
    const double clamped = std::clamp(raw_dx, -115.0, 115.0);
    if (std::abs(clamped) < 10.0) {
        decision.should_slew = false;
        decision.dx_720 = 0.0;
        slew_since_vo_ = 0;
        return decision;
    }

    decision.dx_720 = clamped;
    decision.should_slew = true;
    last_yaw_sign_ = (clamped > 0.0) ? 1 : -1;
    ++slew_since_vo_;
    return decision;
}

double rotate_pond_angle_by_camera_yaw(double angle_rad, double yaw_deg) noexcept {
    constexpr double kPi = 3.14159265358979323846;
    if (!std::isfinite(angle_rad)) {
        return angle_rad;
    }
    const double eff_yaw = std::isfinite(yaw_deg) ? yaw_deg : 0.0;
    return std::remainder(angle_rad - eff_yaw * (kPi / 180.0), 2.0 * kPi);
}

std::optional<double> rotate_pond_optional_angle_by_camera_yaw(std::optional<double> angle_rad,
                                                               double yaw_deg) noexcept {
    if (!angle_rad.has_value()) {
        return std::nullopt;
    }
    return rotate_pond_angle_by_camera_yaw(*angle_rad, yaw_deg);
}

std::optional<Vec2d> compute_weighted_water_centroid_720(const ImageView& water_mask,
                                                         const Rect& geometry,
                                                         double scale,
                                                         double feet_x_720,
                                                         double feet_y_720) noexcept {
    if (water_mask.empty() || water_mask.channels() != 1 || geometry.empty() ||
        !std::isfinite(scale) || scale <= 0.0 ||
        !std::isfinite(feet_x_720) || !std::isfinite(feet_y_720)) {
        return std::nullopt;
    }
    const int mw = water_mask.width();
    const int mh = water_mask.height();
    const double inv_s = 1.0 / std::max(0.25, scale);
    const double sx_to_720 = (static_cast<double>(geometry.w) / static_cast<double>(mw)) * inv_s;
    const double sy_to_720 = (static_cast<double>(geometry.h) / static_cast<double>(mh)) * inv_s;
    const double ox_720 = static_cast<double>(geometry.x) * inv_s;
    const double oy_720 = static_cast<double>(geometry.y) * inv_s;

    double w_sum = 0.0;
    double wx_sum = 0.0;
    double wy_sum = 0.0;
    int cnt = 0;

    for (int y = 0; y < mh; ++y) {
        const std::uint8_t* row = water_mask.row(y);
        const double py_720 = oy_720 + (static_cast<double>(y) + 0.5) * sy_to_720;
        const double dy = py_720 - feet_y_720;
        for (int x = 0; x < mw; ++x) {
            if (row[x] == 0) {
                continue;
            }
            const double px_720 = ox_720 + (static_cast<double>(x) + 0.5) * sx_to_720;
            const double dist = std::hypot(px_720 - feet_x_720, dy);
            const double w = (dist <= 280.0) ? 3.0 : ((dist <= 460.0) ? 1.5 : 0.4);
            w_sum += w;
            wx_sum += w * px_720;
            wy_sum += w * py_720;
            ++cnt;
        }
    }

    const int min_cnt = std::max(24, (mw * mh) / 400);
    if (cnt < min_cnt || w_sum <= 1e-9) {
        return std::nullopt;
    }
    return Vec2d{wx_sum / w_sum, wy_sum / w_sum};
}

double enforce_pond_water_side_angle_720(const ImageView& water_mask,
                                         const Rect& geometry,
                                         double scale,
                                         double feet_x_720,
                                         double feet_y_720,
                                         double angle_rad,
                                         int locked_water_side,
                                         bool* out_flipped) noexcept {
    if (out_flipped != nullptr) {
        *out_flipped = false;
    }
    if (water_mask.empty() || water_mask.channels() != 1 || geometry.empty() ||
        !std::isfinite(scale) || scale <= 0.0 ||
        !std::isfinite(feet_x_720) || !std::isfinite(feet_y_720) ||
        !std::isfinite(angle_rad) || locked_water_side == 0) {
        return angle_rad;
    }
    constexpr double kPi = 3.14159265358979323846;
    const int side_sign = (locked_water_side < 0) ? -1 : 1;
    // 屏幕坐标系 (+X 向右, +Y 向下) 下，航向 θ 的右侧单位法向量为 (-sin θ, cos θ)。
    const double rx = -std::sin(angle_rad);
    const double ry = std::cos(angle_rad);

    const int mw = water_mask.width();
    const int mh = water_mask.height();
    const double inv_s = 1.0 / std::max(0.25, scale);
    const double sx_to_720 = (static_cast<double>(geometry.w) / static_cast<double>(mw)) * inv_s;
    const double sy_to_720 = (static_cast<double>(geometry.h) / static_cast<double>(mh)) * inv_s;
    const double ox_720 = static_cast<double>(geometry.x) * inv_s;
    const double oy_720 = static_cast<double>(geometry.y) * inv_s;

    double expected_w = 0.0;
    double wrong_w = 0.0;
    for (int y = 0; y < mh; ++y) {
        const std::uint8_t* row = water_mask.row(y);
        const double py_720 = oy_720 + (static_cast<double>(y) + 0.5) * sy_to_720;
        const double dy = py_720 - feet_y_720;
        for (int x = 0; x < mw; ++x) {
            if (row[x] == 0) continue;
            const double px_720 = ox_720 + (static_cast<double>(x) + 0.5) * sx_to_720;
            const double dx = px_720 - feet_x_720;
            const double dist = std::hypot(dx, dy);
            if (dist < 18.0 || dist > 420.0) continue;
            const double lat = dx * rx + dy * ry;
            if (std::abs(lat) < 12.0 || std::abs(lat) < 0.20 * dist) continue;
            const double w = (dist <= 240.0) ? 3.0 : ((dist <= 360.0) ? 1.5 : 0.5);
            if (lat * static_cast<double>(side_sign) > 0.0) {
                expected_w += w;
            } else {
                wrong_w += w;
            }
        }
    }

    const double total_w = expected_w + wrong_w;
    if (total_w >= 30.0 && wrong_w >= expected_w * 1.35) {
        if (out_flipped != nullptr) {
            *out_flipped = true;
        }
        return std::remainder(angle_rad + kPi, 2.0 * kPi);
    }
    return angle_rad;
}

bool detect_pond_upcoming_corner_720(const ImageView& line_mask,
                                     const Rect& geometry,
                                     double scale,
                                     double feet_x_720,
                                     double feet_y_720,
                                     double angle_rad) noexcept {
    if (line_mask.empty() || line_mask.channels() != 1 || geometry.empty() ||
        !std::isfinite(scale) || scale <= 0.0 ||
        !std::isfinite(feet_x_720) || !std::isfinite(feet_y_720) ||
        !std::isfinite(angle_rad)) {
        return false;
    }
    const int mw = line_mask.width();
    const int mh = line_mask.height();
    const double s = std::max(0.25, scale);
    const double inv_gw = static_cast<double>(mw) / static_cast<double>(geometry.w);
    const double inv_gh = static_cast<double>(mh) / static_cast<double>(geometry.h);

    const double fx = std::cos(angle_rad);
    const double fy = std::sin(angle_rad);
    // 屏幕坐标系 (+X 向右, +Y 向下) 下，航向 θ 的右侧单位法向量为 (-sin θ, cos θ)。
    const double rx = -fy;
    const double ry = fx;

    auto sample_hit = [&](double fwd_720, double lat_720) noexcept -> bool {
        const double px_720 = feet_x_720 + fwd_720 * fx + lat_720 * rx;
        const double py_720 = feet_y_720 + fwd_720 * fy + lat_720 * ry;
        const int mx = static_cast<int>(std::floor((px_720 * s - static_cast<double>(geometry.x)) * inv_gw));
        const int my = static_cast<int>(std::floor((py_720 * s - static_cast<double>(geometry.y)) * inv_gh));
        if (mx < 0 || mx >= mw || my < 0 || my >= mh) {
            return false;
        }
        return line_mask.row(my)[mx] != 0;
    };

    int far_hits = 0;
    for (double f = 140.0; f <= 196.0; f += 8.0) {
        for (double l = -28.0; l <= 28.0; l += 8.0) {
            if (sample_hit(f, l)) {
                ++far_hits;
            }
        }
    }
    if (far_hits > 3) {
        return false;
    }

    int left_hits = 0;
    int right_hits = 0;
    for (double f = 56.0; f <= 144.0; f += 8.0) {
        for (double l = 52.0; l <= 140.0; l += 8.0) {
            if (sample_hit(f, -l)) {
                ++left_hits;
            }
            if (sample_hit(f, l)) {
                ++right_hits;
            }
        }
    }
    return std::max(left_hits, right_hits) >= 10;
}

}  // namespace petit
