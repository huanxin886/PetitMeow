#pragma once

#include <algorithm>
#include <cmath>

namespace petit::nav {

// 根据左右白线臂像素数选择 90° 拐角转向符号（-1 左转 / +1 右转 / 0 无有效侧臂）。
// 两侧均达阈值时，若业务侧存在方向偏好（如鱼塘保水侧）且该侧至少达到另一侧 60%，尊重偏好；否则取像素更多一侧。
[[nodiscard]] inline int choose_corner_turn_sign(int left_px,
                                                 int right_px,
                                                 int min_arm_px,
                                                 int preferred_sign = 0) noexcept {
    const bool has_left = left_px >= min_arm_px;
    const bool has_right = right_px >= min_arm_px;
    if (!has_left && !has_right) return 0;
    if (has_left && !has_right) return -1;
    if (has_right && !has_left) return 1;
    if (preferred_sign < 0 && left_px * 10 >= right_px * 6) return -1;
    if (preferred_sign > 0 && right_px * 10 >= left_px * 6) return 1;
    return (right_px > left_px) ? 1 : -1;
}

// 共享拐角转镜门控配置：供 WhiteLineNavigator 与白线鱼塘巡逻（pond_cruise_step）复用同一套防乒乓/防连转契约。
struct CornerTurnGateConfig {
    double cooldown_s = 1.2;             // 转镜完成后冷却时长（秒）
    double opposite_bounce_lock_s = 2.8; // 反向乒乓锁时间窗（秒）
    int opposite_bounce_min_steps = 2;   // 反向乒乓锁最小步数间隔（0 表示仅按时间判断）
    double repeat_spot_lock_s = 2.2;     // 同点防原地 360° 连转时间窗（秒）
    int repeat_spot_min_steps = 1;       // 同点连转最小步数间隔
    int post_turn_exit_steps = 2;        // 转后强制直行离角步数
    double burst_reset_window_s = 4.2;   // 单弯连转突发计数超时清零窗口（秒，<=0 禁用）
    int max_burst_steps = 0;             // 单弯最大连转拍数（0 表示不限）
    double max_burst_deg = 0.0;          // 单弯最大累计转角（<=0 表示不限）
};

// 共享拐角转镜状态机门控：统一管理反向乒乓锁、原地连转锁、单弯连转上限、冷却与离角直行计数。
struct CornerTurnGate {
    CornerTurnGateConfig cfg{};
    int last_turn_sign = 0;
    double last_turn_s = -1e9;
    int last_turn_step = -999;
    int post_turn_forward_steps = 0;
    double cooldown_until_s = -1e9;
    int burst_steps = 0;
    double burst_deg = 0.0;

    explicit CornerTurnGate(CornerTurnGateConfig config = {}) noexcept : cfg(config) {}

    // 长时间未再转弯时衰减单弯连转突发计数与旧转向记忆（用于鱼塘拐角多拍限幅）。
    void expire_burst_if_stale(double now_s) noexcept {
        if (cfg.burst_reset_window_s > 0.0 && (now_s - last_turn_s) > cfg.burst_reset_window_s) {
            last_turn_sign = 0;
            burst_steps = 0;
            burst_deg = 0.0;
        }
    }

    [[nodiscard]] bool in_cooldown(double now_s) const noexcept {
        return (now_s < cooldown_until_s) || (post_turn_forward_steps > 0);
    }

    [[nodiscard]] bool burst_exhausted() const noexcept {
        const bool steps_hit = (cfg.max_burst_steps > 0 && burst_steps >= cfg.max_burst_steps);
        const bool deg_hit = (cfg.max_burst_deg > 0.0 && burst_deg >= cfg.max_burst_deg);
        return steps_hit || deg_hit;
    }

    // 反向乒乓锁：刚转过某一方向后，在时间窗或步数窗内严禁立刻向反方向回甩。
    [[nodiscard]] bool is_bounce_blocked(int turn_sign, double now_s, int current_step) const noexcept {
        if (turn_sign == 0 || last_turn_sign == 0 || turn_sign != -last_turn_sign) {
            return false;
        }
        const bool time_locked = (now_s - last_turn_s) < cfg.opposite_bounce_lock_s;
        const bool step_locked =
            (cfg.opposite_bounce_min_steps > 0) &&
            ((current_step - last_turn_step) < cfg.opposite_bounce_min_steps);
        return time_locked || step_locked;
    }

    // 原地同点连转锁：转弯后尚未向前走出新一步且仍在短窗内，禁止原地再次大角度甩镜。
    [[nodiscard]] bool is_repeat_spot_blocked(int turn_sign, double now_s, int current_step) const noexcept {
        if (turn_sign == 0 || last_turn_sign == 0 || cfg.repeat_spot_min_steps <= 0) {
            return false;
        }
        return ((current_step - last_turn_step) < cfg.repeat_spot_min_steps) &&
               ((now_s - last_turn_s) < cfg.repeat_spot_lock_s);
    }

    [[nodiscard]] bool is_turn_blocked(int turn_sign,
                                       double now_s,
                                       int current_step,
                                       bool check_repeat_spot) const noexcept {
        if (is_bounce_blocked(turn_sign, now_s, current_step)) {
            return true;
        }
        return check_repeat_spot && is_repeat_spot_blocked(turn_sign, now_s, current_step);
    }

    // 记录一次已执行的拐角转镜并开启冷却与离角保护。
    void record_turn(int turn_sign,
                     double now_s,
                     int current_step,
                     double abs_turn_deg = 90.0) noexcept {
        last_turn_sign = turn_sign;
        last_turn_s = now_s;
        last_turn_step = current_step;
        ++burst_steps;
        burst_deg += std::abs(abs_turn_deg);
        post_turn_forward_steps = cfg.post_turn_exit_steps;
        cooldown_until_s = now_s + cfg.cooldown_s;
    }

    // 转镜动作本身有耗时时，在转镜结束后用最新时间戳刷新冷却截止时刻。
    void refresh_cooldown(double post_turn_now_s, double override_cooldown_s = -1.0) noexcept {
        last_turn_s = post_turn_now_s;
        const double cd = (override_cooldown_s >= 0.0) ? override_cooldown_s : cfg.cooldown_s;
        cooldown_until_s = post_turn_now_s + cd;
    }

    // 仅开启冷却窗口（如 180° 掉头后短暂禁止再次触发拐角）。
    void start_cooldown(double now_s, double override_cooldown_s = -1.0) noexcept {
        const double cd = (override_cooldown_s >= 0.0) ? override_cooldown_s : cfg.cooldown_s;
        cooldown_until_s = now_s + cd;
    }

    // 达到单弯连转上限时强制清空突发计数并切入短冷却，逼迫角色正前迈步离角。
    void reset_burst_with_cooldown(double now_s, double cooldown_s, int exit_steps) noexcept {
        burst_steps = 0;
        burst_deg = 0.0;
        last_turn_sign = 0;
        cooldown_until_s = now_s + cooldown_s;
        post_turn_forward_steps = std::max(0, exit_steps);
    }

    // 正常直行一步后递减离角步数；离角完成且航向已基本回正时清零连转突发状态。
    void on_straight_step(double abs_heading_err_deg = 0.0,
                          double clear_burst_err_deg = 25.0,
                          double clear_sign_err_deg = 18.0) noexcept {
        if (post_turn_forward_steps > 0) {
            --post_turn_forward_steps;
        } else if (abs_heading_err_deg <= clear_burst_err_deg) {
            burst_steps = 0;
            burst_deg = 0.0;
            if (abs_heading_err_deg <= clear_sign_err_deg) {
                last_turn_sign = 0;
            }
        }
    }

    void consume_post_turn_step() noexcept {
        if (post_turn_forward_steps > 0) {
            --post_turn_forward_steps;
        }
    }
};

} // namespace petit::nav
