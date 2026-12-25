#include "pond_stall_watchdog.hpp"

#include <cmath>
#include <sstream>

namespace petit {

double pond_watchdog_motion_px_from_sample(bool has_anchor,
                                           bool frame_changed,
                                           bool low_texture_vo,
                                           bool is_progress,
                                           double vo_dx_px,
                                           double vo_dy_px) noexcept {
    if (!has_anchor || !frame_changed || low_texture_vo || !is_progress) {
        return 0.0;
    }
    if (!std::isfinite(vo_dx_px) || !std::isfinite(vo_dy_px)) {
        return 0.0;
    }
    const double disp = std::hypot(vo_dx_px, vo_dy_px);
    return (std::isfinite(disp) && disp > 0.0) ? disp : 0.0;
}

std::string PondStallWatchdogStats::format_summary_cn() const {
    if (short_reseat_count == 0 && short_bypass_steps == 0 && long_rescue_count == 0) {
        return {};
    }
    std::ostringstream oss;
    oss << "防卡自愈:";
    if (short_reseat_count > 0) {
        oss << " reseat=" << short_reseat_count;
    }
    oss << " 绕障步=" << short_bypass_steps
        << " 长卡脱困=" << long_rescue_count
        << " 脱困恢复=" << long_rescue_recovered
        << " 结果=" << last_outcome;
    return oss.str();
}

void PondStallWatchdog::init(double now_s, int initial_casts, int initial_catches) noexcept {
    last_progress_s_ = now_s;
    last_rescue_s_ = -999.0;
    last_action_s_ = -999.0;
    last_casts_ = initial_casts;
    last_catches_ = initial_catches;
    episode_rescues_ = 0;
    initialized_ = true;
}

PondWatchdogAction PondStallWatchdog::observe(double now_s,
                                              double ground_motion_px,
                                              int casts,
                                              int catches,
                                              bool gold_only,
                                              bool short_heal_active) noexcept {
    if (!initialized_) {
        init(now_s, casts, catches);
    }

    const bool moving = std::isfinite(ground_motion_px) && (ground_motion_px >= cfg_.min_motion_px);
    const bool counters_changed = (casts != last_casts_) || (catches != last_catches_);
    if (moving || counters_changed) {
        last_progress_s_ = now_s;
        episode_rescues_ = 0;
        if (stats_.last_rescue_pending_recovery) {
            ++stats_.long_rescue_recovered;
            stats_.last_rescue_pending_recovery = false;
            stats_.last_outcome = "recovered";
        }
    }
    if (counters_changed) {
        last_casts_ = casts;
        last_catches_ = catches;
    }

    // 正常巡逻（含移动中）、只钓金鱼模式、或短周期物理停滞自愈正在执行期间，绝不触发长周期脱困。
    if (moving || gold_only || short_heal_active) {
        return PondWatchdogAction::None;
    }
    if ((now_s - last_action_s_) < cfg_.min_gap_s) {
        return PondWatchdogAction::None;
    }
    if (episode_rescues_ >= cfg_.max_rescues_per_episode) {
        return PondWatchdogAction::None;
    }
    if (episode_rescues_ > 0 && (now_s - last_rescue_s_) < cfg_.no_progress_rescue_s) {
        return PondWatchdogAction::None;
    }
    if ((now_s - last_progress_s_) >= cfg_.no_progress_rescue_s) {
        return PondWatchdogAction::LongStallRescue;
    }
    return PondWatchdogAction::None;
}

void PondStallWatchdog::mark_rescue_executed(double now_s) noexcept {
    ++episode_rescues_;
    ++stats_.long_rescue_count;
    stats_.last_rescue_pending_recovery = true;
    stats_.last_outcome = "rescued";
    last_rescue_s_ = now_s;
    last_action_s_ = now_s;
}

}  // namespace petit
