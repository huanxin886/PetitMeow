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
// 普通鱼连点看门狗与低帧率按压护栏：
// 实测正常普通鱼均在 4.5–7.5s 内结算；若超 9.5s 且连续无黄波 >= 4.5s，
// 执行 1.6s 停点静默探查（兼容收竿回空闲自愈、漏检渔轮切拉线、以及空线死循环 11.5s 极速止损，杜绝 60s 空转）。
inline constexpr double kReelOrdinaryLowFpsBoostAfterS = 6.5;
inline constexpr double kReelOrdinaryLowFpsCapMs = 38.0;
inline constexpr double kReelOrdinaryBoostedHoldS = 0.052;
inline constexpr double kReelOrdinarySilenceProbeMinElapsedS = 9.5;
inline constexpr double kReelOrdinarySilenceProbeNoYellowS = 4.5;
inline constexpr double kReelOrdinarySilenceProbeDurationS = 1.6;
inline constexpr double kReelOrdinarySilenceProbeCooldownS = 4.0;
inline constexpr int kReelOrdinarySilenceProbeResumeYellowFrames = 2;
inline constexpr int kReelOrdinarySilenceProbeTensionFrames = 2;
// 拉线鱼结算庆祝期防误复抛护栏：
// 确认拉线鱼且当前已抬指后，若未按压态下白色渔轮连续消失 >=0.14s 且 >=2 帧（排除按压变暗与单帧抖动）
// 且画面已无任何张力鱼线证据，则说明拉线战斗已结束、正等待空闲 HUD 淡入，严禁再向 cast_button 发起新按压/点按，
// 杜绝庆祝动画结束瞬间 1 帧空窗触发短点反向快抛入水（同时兼容 26Hz 常规拍与 ~0.28s 脉冲点放节拍）。
inline constexpr double kReelPostFightUnheldNoSpoolMinS = 0.14;
inline constexpr int kReelPostFightUnheldNoSpoolFrames = 2;

[[nodiscard]] inline bool should_suppress_post_fight_rehold(bool line_pull_confirmed,
                                                            bool currently_holding,
                                                            double unheld_no_spool_duration_s,
                                                            int pull_unheld_no_spool_streak,
                                                            bool has_line_evidence) noexcept {
    return line_pull_confirmed &&
           !currently_holding &&
           unheld_no_spool_duration_s >= kReelPostFightUnheldNoSpoolMinS &&
           pull_unheld_no_spool_streak >= kReelPostFightUnheldNoSpoolFrames &&
           !has_line_evidence;
}

// 拉线鱼死按瞄准态 / 结算空窗双看门狗（Run 16 10:44:40 23.4s 死按 60s 超时根因修复）：
// 1) holding==true 下若连续 >=3.5s 既无白色渔轮又无任何张力鱼线证据，短暂抬指自检（4.0s 冷却）：
//    真鱼仅按压变暗时 60ms 内复现渔轮无缝续拉；误入抛竿瞄准态死锁时立即破除 60s 死按；
// 2) holding==false 下若连续 >=4.2s（高于 ~2.6s 庆祝动画 +1.6s 裕度）仍无渔轮/无鱼线/未回空闲 HUD，
//    提前退环交由外层立刻 retract_if_line_still_active 收线返场，将 60s 死锁压缩至 ~7.7s 止损。
inline constexpr double kReelPullDeadHoldProbeMinS = 3.5;
inline constexpr double kReelPullDeadHoldProbeCooldownS = 4.0;
inline constexpr double kReelPullUnheldDeadLoopMinElapsedS = 4.0;
inline constexpr double kReelPullUnheldDeadLoopAbortS = 4.2;

[[nodiscard]] inline bool should_probe_release_pull_dead_hold(bool line_pull_confirmed,
                                                              bool currently_holding,
                                                              double held_silent_dur_s,
                                                              double now_s,
                                                              double cooldown_until_s) noexcept {
    return line_pull_confirmed &&
           currently_holding &&
           held_silent_dur_s >= kReelPullDeadHoldProbeMinS &&
           now_s >= cooldown_until_s;
}

[[nodiscard]] inline bool should_abort_pull_unheld_dead_loop(bool line_pull_confirmed,
                                                             bool currently_holding,
                                                             double unheld_silent_dur_s,
                                                             double post_elapsed) noexcept {
    return line_pull_confirmed &&
           !currently_holding &&
           post_elapsed >= kReelPullUnheldDeadLoopMinElapsedS &&
           unheld_silent_dur_s >= kReelPullUnheldDeadLoopAbortS;
}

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
    int soft_spool_streak = 0;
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
// 1) 检出强渔轮 has_reel_spool 立即单向锁定拉线模式；中等置信 soft_reel_spool 连续 2 帧同样锁拉线且阻断黄波累加；
// 2) 仅在 post_elapsed >= confirm_min_s 后采信按钮黄波，并需连续 2 帧（海钓严格 2 帧）或 >= confirm_fallback_s 确认；
// 3) 一旦确认普通鱼连点模式（logged_ordinary_mode），严禁因暗态漏检黄波超时回退死按长按，仅允许渔轮或早期张力反证切回。
[[nodiscard]] inline ReelModeLogEvent step_reel_mode_state(ReelModeState& st,
                                                           const ReelButtonVisual& btn_vis,
                                                           double post_elapsed,
                                                           double confirm_min_s,
                                                           double confirm_fallback_s,
                                                           bool require_two_frame_ordinary = false) noexcept {
    if (btn_vis.has_reel_spool) {
        st.line_pull_confirmed = true;
        st.ordinary_ripple_mode = false;
        st.ordinary_ripple_streak = 0;
        st.soft_spool_streak = 0;
        if (!st.logged_pull_mode) {
            st.logged_pull_mode = true;
            return ReelModeLogEvent::SwitchedToPull;
        }
        return ReelModeLogEvent::None;
    }
    if (btn_vis.soft_reel_spool) {
        st.ordinary_ripple_streak = 0;
        ++st.soft_spool_streak;
        if (st.soft_spool_streak >= 2) {
            st.line_pull_confirmed = true;
            st.ordinary_ripple_mode = false;
            if (!st.logged_pull_mode) {
                st.logged_pull_mode = true;
                return ReelModeLogEvent::SwitchedToPull;
            }
        }
        return ReelModeLogEvent::None;
    }
    st.soft_spool_streak = 0;
    if (!st.line_pull_confirmed && btn_vis.has_yellow_ripple) {
        if (post_elapsed >= confirm_min_s) {
            ++st.ordinary_ripple_streak;
            const bool confirmed =
                (st.ordinary_ripple_streak >= 2) ||
                (!require_two_frame_ordinary && post_elapsed >= confirm_fallback_s);
            if (confirmed) {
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

// 普通鱼连点早期反证自愈护栏（防极端场景误锁普通鱼后傻点 9.5 秒）：
// 进入普通鱼连点 [0.75s, 4.5s] 早期窗口且连续 >=3 帧无黄环（含模型黄环概率 <0.35）时按需触发轻量张力线探查，
// 连续 2 帧检出活跃拉扯鱼线（黄/红张力或白线+轮盘迹象）立即抢占切回持续拉线；
// 超过 4.5s 后零开销退让给 9.5s 普通鱼静默探针看门狗统一兜底。
inline constexpr double kReelEarlyPullRecoveryMinOrdinaryS = 0.75;
inline constexpr double kReelEarlyPullRecoveryMaxOrdinaryS = 4.50;
inline constexpr int kReelEarlyPullRecoveryNoYellowFrames = 3;
inline constexpr int kReelEarlyPullRecoveryConfirmFrames = 2;

struct ReelEarlyPullRecoveryState {
    int no_yellow_streak = 0;
    int tension_streak = 0;
};

[[nodiscard]] inline bool should_probe_early_pull_recovery(ReelEarlyPullRecoveryState& st,
                                                           const ReelButtonVisual& btn_vis,
                                                           bool ordinary_ripple_mode,
                                                           bool line_pull_confirmed,
                                                           bool toast_paused,
                                                           double post_cap_s,
                                                           double ordinary_entered_s) noexcept {
    if (!ordinary_ripple_mode || line_pull_confirmed || toast_paused || btn_vis.has_reel_spool) {
        st.no_yellow_streak = 0;
        st.tension_streak = 0;
        return false;
    }
    const double ordinary_elapsed_s = post_cap_s - ordinary_entered_s;
    if (ordinary_elapsed_s > kReelEarlyPullRecoveryMaxOrdinaryS) {
        st.tension_streak = 0;
        return false;
    }
    if (btn_vis.has_yellow_ripple || btn_vis.ml_yellow_prob >= 0.35f) {
        st.no_yellow_streak = 0;
        st.tension_streak = 0;
        return false;
    }
    ++st.no_yellow_streak;
    return ordinary_elapsed_s >= kReelEarlyPullRecoveryMinOrdinaryS &&
           st.no_yellow_streak >= kReelEarlyPullRecoveryNoYellowFrames;
}

[[nodiscard]] inline bool observe_early_pull_recovery_tension(ReelEarlyPullRecoveryState& st,
                                                              bool has_pull_tension_evidence) noexcept {
    if (!has_pull_tension_evidence) {
        st.tension_streak = 0;
        return false;
    }
    ++st.tension_streak;
    return st.tension_streak >= kReelEarlyPullRecoveryConfirmFrames;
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

// 计算普通鱼单次连点有效按压时长：
// 正常 30 FPS 且 6.5s 内保持原极速拍频（40ms）；若进入低帧率卡顿（抓帧 >= 38ms）或普通鱼超 6.5s 仍未结束，
// 自动抬高至 >= 52ms 防止低帧率吞点。
[[nodiscard]] inline double resolve_ordinary_tap_hold_s(double base_pulse_hold_s,
                                                        double post_elapsed,
                                                        double raw_cap_ms) noexcept {
    if (post_elapsed >= kReelOrdinaryLowFpsBoostAfterS || raw_cap_ms >= kReelOrdinaryLowFpsCapMs) {
        return std::max(base_pulse_hold_s, kReelOrdinaryBoostedHoldS);
    }
    return base_pulse_hold_s;
}

struct ReelOrdinaryWatchdogState {
    bool probing = false;
    double last_yellow_seen_s = -1e9;
    double probe_started_s = -1e9;
    double cooldown_until_s = -1e9;
    int probe_yellow_streak = 0;
    int probe_tension_streak = 0;
    int probes_completed = 0;
};

enum class ReelOrdinaryWatchdogEvent {
    None,
    EnteredProbe,
    ResumedByYellow,
    SwitchedToPullByTension,
    AbortedDeadLoop,
};

// 推进「普通鱼连点无黄波超时静默探针」看门狗状态机：
// 1) 正常普通鱼 4.5–7.5s 即结算；仅在 ordinary_ripple_mode 且 post_elapsed >= 9.5s 且连续无黄波 >= 4.5s 时启动；
// 2) 停点静默探查 1.6s：
//    - 若期间 is_idle_hud 连续 2 帧成立，外层循环直接按 Caught 结算（破除吐司漏检后的抛竿↔收竿死循环）；
//    - 若期间出现白色渔轮，step_reel_mode_state 立即接管拉线；若无渔轮但连续 2 帧检出黄/红活跃张力鱼线，切回拉线控线；
//    - 若期间连续 2 帧复现黄波，视为真实慢普通鱼并带 4s 冷却恢复连点；
//    - 若 1.6s 结束仍无任何战斗/空闲信号，立即返回 AbortedDeadLoop 提前退环（~11.5s 止损而非白烧 60s）。
[[nodiscard]] inline ReelOrdinaryWatchdogEvent step_reel_ordinary_watchdog(
    ReelOrdinaryWatchdogState& st,
    const ReelButtonVisual& btn_vis,
    bool ordinary_ripple_mode,
    bool line_pull_confirmed,
    bool toast_paused,
    bool probe_active_tension,
    double post_elapsed,
    double post_cap_s,
    double ordinary_entered_s) noexcept {
    if (!ordinary_ripple_mode || line_pull_confirmed || btn_vis.has_reel_spool) {
        st.probing = false;
        st.probe_yellow_streak = 0;
        st.probe_tension_streak = 0;
        return ReelOrdinaryWatchdogEvent::None;
    }

    if (btn_vis.has_yellow_ripple) {
        st.last_yellow_seen_s = post_cap_s;
        st.probe_tension_streak = 0;
        if (st.probing) {
            ++st.probe_yellow_streak;
            if (st.probe_yellow_streak >= kReelOrdinarySilenceProbeResumeYellowFrames) {
                st.probing = false;
                st.probe_yellow_streak = 0;
                st.cooldown_until_s = post_cap_s + kReelOrdinarySilenceProbeCooldownS;
                return ReelOrdinaryWatchdogEvent::ResumedByYellow;
            }
        }
        return ReelOrdinaryWatchdogEvent::None;
    }

    st.probe_yellow_streak = 0;
    if (toast_paused) {
        st.probing = false;
        st.probe_tension_streak = 0;
        return ReelOrdinaryWatchdogEvent::None;
    }

    if (st.probing) {
        if (probe_active_tension) {
            ++st.probe_tension_streak;
            if (st.probe_tension_streak >= kReelOrdinarySilenceProbeTensionFrames) {
                st.probing = false;
                st.probe_tension_streak = 0;
                return ReelOrdinaryWatchdogEvent::SwitchedToPullByTension;
            }
        } else {
            st.probe_tension_streak = 0;
        }
        if ((post_cap_s - st.probe_started_s) >= kReelOrdinarySilenceProbeDurationS) {
            st.probing = false;
            st.probe_tension_streak = 0;
            ++st.probes_completed;
            return ReelOrdinaryWatchdogEvent::AbortedDeadLoop;
        }
        return ReelOrdinaryWatchdogEvent::None;
    }

    const double yellow_ref_s = (st.last_yellow_seen_s > -1e8) ? st.last_yellow_seen_s : ordinary_entered_s;
    const double silent_s = std::max(0.0, post_cap_s - yellow_ref_s);
    if (post_elapsed >= kReelOrdinarySilenceProbeMinElapsedS &&
        silent_s >= kReelOrdinarySilenceProbeNoYellowS &&
        post_cap_s >= st.cooldown_until_s) {
        st.probing = true;
        st.probe_started_s = post_cap_s;
        st.probe_yellow_streak = 0;
        st.probe_tension_streak = 0;
        return ReelOrdinaryWatchdogEvent::EnteredProbe;
    }
    return ReelOrdinaryWatchdogEvent::None;
}

} // namespace petit::fishing_core
