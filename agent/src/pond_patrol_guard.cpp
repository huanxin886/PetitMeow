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

}  // namespace petit
