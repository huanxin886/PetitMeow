#include "pond_patrol_jump.hpp"

#include <algorithm>
#include <cmath>

#include "../../task_internal.hpp"

namespace petit::pond_internal {

bool is_pond_patrol_jump_enabled(const PondFishingConfig& cfg,
                                 bool inner_bank_enabled,
                                 bool water_edge_enabled) noexcept {
    return cfg.fishing.auto_jump &&
           !inner_bank_enabled &&
           !water_edge_enabled &&
           cfg.patrol_source == "white_line" &&
           cfg.route_material == "white_line";
}

void PondPatrolJumpState::interrupt() noexcept {
    // 暂停或弹窗中断连续观测，但绝不提前重置 consumed/retried 以免常驻提示反复连跳。
    last_advance_at_s.reset();
    missing_count = 0;
    visible_count = 0;
    aligned_count = 0;
}

bool PondPatrolJumpState::can_jump(double now_s) const noexcept {
    return (now_s - last_jump_at_s) >= kPondJumpCooldownS;
}

bool PondPatrolJumpState::in_hud_grace_window(double now_s) const noexcept {
    return enabled && recovering && (now_s - last_jump_at_s) < kPondJumpRejoinTimeoutS;
}

void PondPatrolJumpState::mark_straight_advance(double now_s) noexcept {
    if (enabled && consumed) {
        last_advance_at_s = now_s;
    }
}

bool PondPatrolJumpState::observe(bool prompt_visible,
                                  double now_s,
                                  bool stopped,
                                  std::uint64_t cur_generation) noexcept {
    if (!enabled) {
        return false;
    }
    if (cur_generation != generation) {
        interrupt();
        generation = cur_generation;
    }
    if (stopped) {
        interrupt();
        return false;
    }
    // 每次观测消费 1 次直行推进时间戳：原地等待或终点动画闪烁均不视为离开台地。
    const std::optional<double> advanced_at = last_advance_at_s;
    last_advance_at_s.reset();
    if (recovering) {
        return false;
    }
    if (consumed && (!advanced_at.has_value() || (now_s - *advanced_at) > kPondJumpAdvanceFreshWindowS)) {
        missing_count = 0;
        visible_count = 0;
        return false;
    }
    if (prompt_visible) {
        missing_count = 0;
        if (!consumed) {
            return true;
        }
        if (retried) {
            return false;
        }
        ++visible_count;
        return visible_count >= 2 && (now_s - last_jump_at_s) >= kPondJumpRetryDelayS;
    }
    visible_count = 0;
    if (consumed) {
        ++missing_count;
        if (missing_count >= kPondJumpPromptMisses) {
            consumed = false;
            retried = false;
        }
    }
    return false;
}

PondJumpLandingStatus PondPatrolJumpState::evaluate_landing(bool route_found,
                                                            bool at_dead_end,
                                                            double bearing_deg,
                                                            double now_s) noexcept {
    if (!enabled || !recovering) {
        return PondJumpLandingStatus::Inactive;
    }
    const double elapsed_s = now_s - last_jump_at_s;
    if (elapsed_s >= kPondJumpRejoinTimeoutS) {
        recovering = false;
        aligned_count = 0;
        return PondJumpLandingStatus::TimedOut;
    }
    if (elapsed_s >= kPondJumpLandingS) {
        const bool aligned =
            route_found && !at_dead_end && std::isfinite(bearing_deg) &&
            std::abs(bearing_deg) <= kPondJumpRejoinBearingDeg;
        aligned_count = aligned ? (aligned_count + 1) : 0;
    }
    if (aligned_count < kPondJumpRejoinFrames) {
        return PondJumpLandingStatus::Waiting;
    }
    recovering = false;
    aligned_count = 0;
    return PondJumpLandingStatus::Rejoined;
}

bool PondPatrolJumpState::can_jump_on_route(const PondJumpRouteQuery& q) const noexcept {
    if (!enabled || q.has_fish_candidate) {
        return false;
    }
    if (q.pivoting || q.at_corner || q.corner_deferred || q.guiding_back || q.bypass_active) {
        return false;
    }
    // 已消费过一次跳跃提示时，仅允许沿直道白线前进期间有限补跳一次，禁止在终点或丢线时连跳。
    if (consumed && (q.status != RouteStatus::Follow || q.after_pause)) {
        return false;
    }
    if (q.status == RouteStatus::End) {
        return true;
    }
    if (q.status == RouteStatus::Lost) {
        return q.last_seen_straight && q.lost_frames < kPondJumpBlindWalkTicks && !q.after_pause;
    }
    if (q.status != RouteStatus::Follow) {
        return false;
    }
    return std::isfinite(q.heading_err_deg) && std::isfinite(q.preview_err_deg) &&
           std::abs(q.heading_err_deg) <= kPondJumpMaxStraightHeadingDeg &&
           std::abs(q.preview_err_deg) <= kPondJumpMaxStraightPreviewDeg &&
           !q.upcoming_corner;
}

bool PondPatrolJumpState::execute_jump_forward(TaskContext& ctx,
                                               VirtualJoystick& stick,
                                               double forward_angle_rad) {
    if (!enabled || !ctx.clock || ctx.should_stop()) {
        return false;
    }
    const double now_s = ctx.clock->now_s();
    if (!can_jump(now_s)) {
        return false;
    }

    // 无论中途停止还是点按失败，作用域退出必定松开全部触点与疾跑态。
    struct ReleaseGuard {
        VirtualJoystick& joy;
        ~ReleaseGuard() {
            joy.release_all(TouchReleaseReason::NormalHold);
            joy.set_sprinting_state(false);
        }
    } release_guard{stick};

    stick.set_sprinting_state(false);
    if (!stick.push(forward_angle_rad, 1.0)) {
        return false;
    }
    if (!stick.tap_slot("jump_button", 0.04)) {
        return false;
    }

    const double jumped_at_s = ctx.clock->now_s();
    retried = consumed;
    consumed = true;
    recovering = true;
    last_jump_at_s = jumped_at_s;
    interrupt();

    const double forward_end_s = jumped_at_s + kPondJumpForwardS;
    while (!ctx.should_stop()) {
        const double rem_s = forward_end_s - ctx.clock->now_s();
        if (rem_s <= 0.005) {
            break;
        }
        ctx.clock->sleep_s(std::min(rem_s, 0.07));
    }

    if (retried) {
        detail::emit_info(ctx, "沿白线前进时黄色跳跃提示持续显示，已补跳一次，等待提示消失。");
    } else {
        detail::emit_info(ctx, "检测到黄色跳跃提示，已尝试跳跃接续白线。");
    }
    return true;
}

}  // namespace petit::pond_internal
