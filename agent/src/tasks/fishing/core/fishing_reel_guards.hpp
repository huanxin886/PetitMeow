#pragma once

#include <cmath>

#include "petit/fishing_tuning_profile.hpp"
#include "petit/tasks.hpp"

namespace petit::fishing_core {

// 首击最短按压护栏（防咬钩瞬间的残影黄波将首击长按截断为 ~9ms 鬼影短点导致掉鱼）。
inline constexpr double kReelFirstHoldGuardS = 0.065;
// 退出空闲过渡或鱼获弹出期间的松手轮询步长。
inline constexpr double kReelIdlePopSleepS = 0.028;

// 收线确认窗与普通鱼连点拍频有效参数（热调参作用域优先，兼顾 fishing.json 覆写兼容）。
struct EffectiveReelHotParams {
    double confirm_min_s = 0.09;
    double confirm_fallback_s = 0.13;
    double pulse_hold_s = 0.034;
    double pulse_gap_s = 0.028;
};

[[nodiscard]] inline EffectiveReelHotParams resolve_effective_reel_hot_params(
    const FishingTuningProfile& fishing_prof) noexcept {
    if (has_active_pond_hot_tuning()) {
        const PondHotTuningProfile& hot = active_pond_hot_tuning();
        return EffectiveReelHotParams{
            hot.reel_confirm_min_s,
            hot.reel_confirm_fallback_s,
            hot.reel_pulse_hold_ms / 1000.0,
            hot.reel_pulse_gap_ms / 1000.0,
        };
    }

    static constexpr PondHotTuningProfile kDefHot{};
    static constexpr ReelTuningProfile kDefReel{};
    const PondHotTuningProfile& hot = fishing_prof.pond_hot_tuning;
    const ReelTuningProfile& rp = fishing_prof.reel;

    EffectiveReelHotParams out{
        hot.reel_confirm_min_s,
        hot.reel_confirm_fallback_s,
        hot.reel_pulse_hold_ms / 1000.0,
        hot.reel_pulse_gap_ms / 1000.0,
    };
    // 当无活跃热调参作用域且 pond_hot_tuning 保持默认时，允许 fishing.json:reel 中的显式定制继续生效。
    if (std::abs(hot.reel_pulse_hold_ms - kDefHot.reel_pulse_hold_ms) < 1e-9 &&
        std::abs(rp.ordinary_tap_down_s - kDefReel.ordinary_tap_down_s) > 1e-9) {
        out.pulse_hold_s = rp.ordinary_tap_down_s;
    }
    if (std::abs(hot.reel_pulse_gap_ms - kDefHot.reel_pulse_gap_ms) < 1e-9 &&
        std::abs(rp.ordinary_tap_gap_s - kDefReel.ordinary_tap_gap_s) > 1e-9) {
        out.pulse_gap_s = rp.ordinary_tap_gap_s;
    }
    return out;
}

[[nodiscard]] inline bool is_in_reel_first_hold_guard(bool immediate_hold_on_bite,
                                                      double first_hold_down_s,
                                                      double post_cap_s) noexcept {
    return immediate_hold_on_bite && first_hold_down_s >= 0.0 &&
           (post_cap_s - first_hold_down_s) < kReelFirstHoldGuardS;
}

struct ReelModeState {
    bool ordinary_ripple_mode = false;
    int ordinary_ripple_streak = 0;
    bool line_pull_confirmed = false;
    bool logged_ordinary_mode = false;
    bool logged_pull_mode = false;
    double last_yellow_ripple_t = 0.0;
};

enum class ReelModeLogEvent {
    None,
    SwitchedToPull,
    SwitchedToOrdinary,
};

// 推进「普通鱼黄色波动连点」与「拉线鱼渔轮持续拉线」模式状态机：
// 1) 检出白色渔轮 has_reel_spool 立即单向锁定拉线模式；
// 2) 仅在 post_elapsed >= confirm_min_s 后采信按钮黄波，并需连续 2 帧或 >= confirm_fallback_s 确认；
// 3) 一旦确认普通鱼连点模式（logged_ordinary_mode），严禁因暗态漏检黄波超时回退死按长按，仅允许 has_reel_spool 切回。
[[nodiscard]] inline ReelModeLogEvent step_reel_mode_state(ReelModeState& st,
                                                           const ReelButtonVisual& btn_vis,
                                                           double post_elapsed,
                                                           double post_cap_s,
                                                           double confirm_min_s,
                                                           double confirm_fallback_s,
                                                           double ordinary_ripple_lost_s) noexcept {
    if (btn_vis.has_reel_spool) {
        st.line_pull_confirmed = true;
        st.ordinary_ripple_mode = false;
        st.ordinary_ripple_streak = 0;
        if (!st.logged_pull_mode) {
            st.logged_pull_mode = true;
            return ReelModeLogEvent::SwitchedToPull;
        }
        return ReelModeLogEvent::None;
    }
    if (!st.line_pull_confirmed && btn_vis.has_yellow_ripple) {
        if (post_elapsed >= confirm_min_s) {
            ++st.ordinary_ripple_streak;
            if (st.ordinary_ripple_streak >= 2 || post_elapsed >= confirm_fallback_s) {
                st.ordinary_ripple_mode = true;
                st.last_yellow_ripple_t = post_cap_s;
                if (!st.logged_ordinary_mode) {
                    st.logged_ordinary_mode = true;
                    return ReelModeLogEvent::SwitchedToOrdinary;
                }
            }
        }
        return ReelModeLogEvent::None;
    }
    st.ordinary_ripple_streak = 0;
    if (!st.logged_ordinary_mode && st.ordinary_ripple_mode &&
        (post_cap_s - st.last_yellow_ripple_t) > ordinary_ripple_lost_s) {
        st.ordinary_ripple_mode = false;
    }
    return ReelModeLogEvent::None;
}

} // namespace petit::fishing_core
