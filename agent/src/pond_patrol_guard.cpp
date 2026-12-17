#include "pond_patrol_guard.hpp"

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

}  // namespace petit
