#pragma once

#include <cmath>

#include "petit/fishing_tuning_profile.hpp"
#include "petit/tasks.hpp"

namespace petit::fishing_core {

// 首击最短按压护栏（防咬钩瞬间的残影黄波将首击长按截断为 ~9ms 鬼影短点导致掉鱼）。
inline constexpr double kReelFirstHoldGuardS = 0.065;
// 退出空闲过渡或鱼获弹出期间的松手轮询步长。
inline constexpr double kReelIdlePopSleepS = 0.028;
// 普通鱼左侧鱼获吐司暂止连点的防误触参数（多帧确认 + 有界自愈上限，杜绝单帧误触永久松手）。
inline constexpr int kReelToastPauseConfirmFrames = 3;
inline constexpr int kReelToastPauseNoFightBtnFrames = 3;
inline constexpr double kReelToastPauseMaxDurationS = 3.2;
inline constexpr double kReelToastPauseRecoveryCooldownS = 2.0;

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
                                                           double confirm_min_s,
                                                           double confirm_fallback_s) noexcept {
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
                if (!st.logged_ordinary_mode) {
                    st.logged_ordinary_mode = true;
                    return ReelModeLogEvent::SwitchedToOrdinary;
                }
            }
        }
        return ReelModeLogEvent::None;
    }
    st.ordinary_ripple_streak = 0;
    return ReelModeLogEvent::None;
}

struct ReelToastPauseState {
    bool paused = false;
    int toast_pop_streak = 0;
    int no_fight_btn_streak = 0;
    double pause_started_s = -1e9;
    double cooldown_until_s = -1e9;
};

enum class ReelToastPauseEvent {
    None,
    EnteredPause,
    ResumedByFightButton,
    ResumedByTimeout,
};

// 推进「普通鱼连点期鱼获吐司暂止」保护状态机（与结算期 saw_toast_visual_pop_in 证据严格解耦）：
// 1) 拉线鱼（line_pull_confirmed）及未确认模式严禁受左栏 catch_toast 阻断，避免海浪/好友吐司/背景白字导致永久不拉线脱钩；
// 2) 只要右下角仍检出活跃战斗按钮（渔轮或非拉线态黄波），硬否决暂止并立即解除已进入的暂止状态；
// 3) 仅在普通鱼连点模式、达到空闲确认门槛且连续 3 帧无战斗按钮 + 连续 3 帧新吐司弹出时才暂止连点；
// 4) 进入暂止后若超 3.2s 仍未回空闲 HUD，强制解除暂止并冷却 2.0s，彻底杜绝不可逆松手死锁。
[[nodiscard]] inline ReelToastPauseEvent step_reel_toast_pause_state(
    ReelToastPauseState& st,
    const ReelButtonVisual& btn_vis,
    bool ordinary_ripple_mode,
    bool line_pull_confirmed,
    bool toast_pop_this_frame,
    double post_elapsed,
    double post_cap_s,
    double idle_confirm_min_s) noexcept {
    const bool active_fight_btn =
        btn_vis.has_reel_spool || (!line_pull_confirmed && btn_vis.has_yellow_ripple);
    if (line_pull_confirmed || !ordinary_ripple_mode || active_fight_btn) {
        st.no_fight_btn_streak = 0;
        st.toast_pop_streak = 0;
        if (st.paused) {
            st.paused = false;
            return ReelToastPauseEvent::ResumedByFightButton;
        }
        return ReelToastPauseEvent::None;
    }

    ++st.no_fight_btn_streak;
    if (st.paused) {
        if ((post_cap_s - st.pause_started_s) >= kReelToastPauseMaxDurationS) {
            st.paused = false;
            st.no_fight_btn_streak = 0;
            st.toast_pop_streak = 0;
            st.cooldown_until_s = post_cap_s + kReelToastPauseRecoveryCooldownS;
            return ReelToastPauseEvent::ResumedByTimeout;
        }
        return ReelToastPauseEvent::None;
    }

    if (toast_pop_this_frame) {
        ++st.toast_pop_streak;
    } else {
        st.toast_pop_streak = 0;
    }
    if (post_elapsed >= idle_confirm_min_s &&
        post_cap_s >= st.cooldown_until_s &&
        st.toast_pop_streak >= kReelToastPauseConfirmFrames &&
        st.no_fight_btn_streak >= kReelToastPauseNoFightBtnFrames) {
        st.paused = true;
        st.pause_started_s = post_cap_s;
        return ReelToastPauseEvent::EnteredPause;
    }
    return ReelToastPauseEvent::None;
}

} // namespace petit::fishing_core
