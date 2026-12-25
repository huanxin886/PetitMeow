#pragma once

#include <string>

namespace petit {

// 上游 #727 (b706fb1e) 运动感知防卡看门狗常量：
// 绝不因单纯 35s 未抛竿而强停；仅在无抛竿/渔获进展且持续无地面位移 >= 85s 时执行一次无破坏脱困。
inline constexpr double kPondWatchdogNoProgressRescueS = 85.0;
inline constexpr int kPondWatchdogMaxRescuesPerEpisode = 1;
inline constexpr double kPondWatchdogMinGapS = 8.0;
inline constexpr double kPondWatchdogMinMotionPx = 2.5;

enum class PondWatchdogAction {
    None,
    LongStallRescue,
};

struct PondStallWatchdogConfig {
    double no_progress_rescue_s = kPondWatchdogNoProgressRescueS;
    int max_rescues_per_episode = kPondWatchdogMaxRescuesPerEpisode;
    double min_gap_s = kPondWatchdogMinGapS;
    double min_motion_px = kPondWatchdogMinMotionPx;
};

struct PondStallWatchdogStats {
    int short_reseat_count = 0;
    int short_bypass_steps = 0;
    int long_rescue_count = 0;
    int long_rescue_recovered = 0;
    bool last_rescue_pending_recovery = false;
    std::string last_outcome = "none";

    std::string format_summary_cn() const;
};

// 从本拍运动观测提取看门狗有效地面位移（px）：
// 仅在存在运动锚帧、画面确有刷新、非低纹理未知 VO 且本拍确认推进时返回有效位移，
// 防止冻帧、低纹理或空锚场景复用旧步位移导致 85s 防卡看门狗永不触发。
[[nodiscard]] double pond_watchdog_motion_px_from_sample(bool has_anchor,
                                                         bool frame_changed,
                                                         bool low_texture_vo,
                                                         bool is_progress,
                                                         double vo_dx_px,
                                                         double vo_dy_px) noexcept;

// 统一鱼塘真卡顿看门狗：
// 协调短周期物理停滞自愈（reseat -> 正交绕障）与长周期运动感知 85s 脱困（仅唯一状态机，杜绝双看门狗互抢）。
class PondStallWatchdog {
public:
    explicit PondStallWatchdog(PondStallWatchdogConfig cfg = {}) noexcept : cfg_(cfg) {}

    void init(double now_s, int initial_casts, int initial_catches) noexcept;

    // 每轮巡逻观测一次：更新运动/抛竿/渔获进度，并决定是否触发 85s 真卡顿脱困。
    PondWatchdogAction observe(double now_s,
                               double ground_motion_px,
                               int casts,
                               int catches,
                               bool gold_only,
                               bool short_heal_active) noexcept;

    void mark_rescue_executed(double now_s) noexcept;
    void record_short_reseat() noexcept { ++stats_.short_reseat_count; }
    void record_short_bypass_step() noexcept { ++stats_.short_bypass_steps; }
    void mark_exhausted_stop() noexcept { stats_.last_outcome = "exhausted_stop"; }

    double idle_seconds(double now_s) const noexcept { return now_s - last_progress_s_; }
    int episode_rescues() const noexcept { return episode_rescues_; }
    const PondStallWatchdogStats& stats() const noexcept { return stats_; }

private:
    PondStallWatchdogConfig cfg_{};
    PondStallWatchdogStats stats_{};
    double last_progress_s_ = 0.0;
    double last_rescue_s_ = -999.0;
    double last_action_s_ = -999.0;
    int last_casts_ = 0;
    int last_catches_ = 0;
    int episode_rescues_ = 0;
    bool initialized_ = false;
};

}  // namespace petit
