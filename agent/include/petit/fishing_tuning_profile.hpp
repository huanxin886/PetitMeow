#pragma once

#include <array>
#include <cstddef>
#include <memory>
#include <string>
#include <string_view>

#include "petit/bite_detector.hpp"
#include "petit/cast_strategy.hpp"
#include "petit/common/runtime/task_profile.hpp"
#include "petit/nav/white_line_navigator.hpp"
#include "petit/pond.hpp"
#include "petit/tasks_v2.hpp"

namespace petit {

// 白线寻路热更新配置（对应 fishing.json:white_line / pond_white_line 与 flower.json:white_line）。
struct WhiteLineTuningProfile {
    std::string dead_end_mode = "stop";
    int max_steps = 0;
    bool continuous_cruise = true;
    int corner_arm_min_px = 24;
    int up_straight_guard_px = 40;
    int dead_end_up_max_px = 24;
    double yaw_deadzone_px = 110.0;
    double yaw_deg_per_px = 0.30;
    double corner_cooldown_s = 1.2;
    double opposite_bounce_lock_s = 2.8;
    int post_turn_exit_steps = 2;
    double straight_steer_clamp_deg = 22.0;
    double stall_min_window_s = 1.8;
    double stall_confirm_s = 2.6;
    double stall_min_disp_px_720 = 4.5;
    int stall_max_recovery_attempts = 1;

    [[nodiscard]] static WhiteLineTuningProfile pond_defaults() {
        WhiteLineTuningProfile p{};
        p.dead_end_mode = "uturn";
        return p;
    }
};

// 等咬钩检测与主循环节拍热更新配置（对应 fishing.json:bite_detect）。
struct BiteDetectProfile {
    CastButtonWatchConfig cast_btn{};
    BiteDetectThresholds thresholds{};
    double fast_bite_full_scan_interval_s = 0.20;
    int safety_refine_stride = 6;
    int idle_check_stride_after_grace = 6;
    double calm_baseline_delay_s = 0.20;
    double patrol_calm_baseline_delay_s = 0.15;
    double wait_bite_fast_poll_s = kWaitBiteFastPollS;
};

// 收线、红线脉冲与渔获浮条视觉启发式热更新配置（对应 fishing.json:reel）。
struct ReelTuningProfile {
    double ordinary_tap_down_s = 0.048;
    double ordinary_tap_gap_s = 0.042;
    double ordinary_idle_sleep_s = 0.055;
    double ordinary_ripple_lost_s = 0.90;
    double ordinary_log_delay_s = 0.22;
    double initial_lift_hold_s = 1.10;
    double toast_window_s = 6.0;
    double toast_fresh_cutoff_s = 4.0;
    double bg_red_sample_min_s = 0.35;
    double bg_red_sample_gap_s = 0.20;
    int redline_clear_confirm_frames = 2;
    double redline_event_debounce_s = 0.35;
    double round_lock_pad_x_720 = 96.0;
    double round_lock_pad_y_720 = 64.0;
    int toast_dark_luma_max = 120;
    double toast_dark_ratio_min = 0.10;
    double toast_white_ratio_max = 0.48;
    double toast_diff_mean_l1_min = 12.0;
    int toast_xor_px_min = 12;
    double toast_xor_ratio_min = 0.22;
};

// 瞄准实线复核与微调参数（对应 fishing.json:cast_aim.aim_verify_step）。
struct AimVerifyStepProfile {
    double centered_hit_dist_720 = 24.0;
    double refine_fallback_dist_720 = 36.0;
    double hit_refine_budget_s = 0.35;
    double max_step_720 = 32.0;
    double nudge_gain = 0.78;
};

// 定点钓鱼镜头回正与身体预对准参数（对应 fishing.json:cast_aim.fixed_fishing）。
struct FixedFishingTuningProfile {
    double min_usable_water_ratio = 0.03;
    double min_good_water_ratio_floor = 0.08;
    double max_step_dx_720 = 160.0;
    double max_step_dy_720 = 95.0;
    int max_recenter_iters = 6;
    double camera_settle_sleep_s = 0.15;
    double max_fish_bearing_deg = 65.0;
    double body_align_mag = 0.35;
    double body_align_dur_s = 0.06;
};

// 抛竿与瞄准策略热更新配置（对应 fishing.json:cast_aim）。
struct CastAimProfile {
    AimVerifyStepProfile aim_verify_step{};
    FixedFishingTuningProfile fixed_fishing{};
    std::array<CastStrategyProfile, 8> cast_strategies{};

    CastAimProfile() noexcept {
        for (std::size_t i = 0; i < cast_strategies.size(); ++i) {
            cast_strategies[i] = resolve_cast_strategy_profile(static_cast<CastStrategy>(i));
        }
    }

    [[nodiscard]] const CastStrategyProfile& strategy(CastStrategy s) const noexcept {
        const auto idx = static_cast<std::size_t>(s);
        return (idx < cast_strategies.size()) ? cast_strategies[idx] : cast_strategies[0];
    }
};

// 鱼塘巡逻恢复与红白浮漂视觉核验参数（对应 fishing.json:pond_nav）。
struct PondNavProfile {
    int max_lost_frames = 3;
    int max_guide_back_steps = 6;
    int max_offtrack_reacquire_steps = 6;
    double cast_distance_720 = 360.0;
    double lock_radius_720 = 42.0;
    double top_down_deg_per_px_720 = 0.48;
    double sprint_step_dur_s = 0.18;
    double bend_cruise_step_dur_s = 0.12;
    double sharp_bend_cruise_step_dur_s = 0.08;
    double pivot_exit_deg = 18.0;
    int startup_pitch_passes = 5;
    int post_fish_pitch_passes_cap = 3;
    double area_720_min = 35.0;
    double area_720_max = 380.0;
    double player_excl_r_720 = 78.0;
    double ring_r_720 = 56.0;
    double ring_water_min = 0.52;
    double sector_water_min = 0.22;
    double white_cap_px_720_min = 40.0;
    int water_l1_tol = 95;
    double water_overall_min = 0.65;
};

// 白线识别、身体断口桥接与巡航里程计参数（对应 fishing.json:line_route）。
struct LineRouteProfile {
    int line_v_min = 160;
    int line_shade_v_min = 125;
    int line_white_s_max = 70;
    int line_tophat_kernel_px = 41;
    int line_tophat_min = 60;
    double bridge_max_across_720 = 68.0;
    double bridge_max_ahead_720 = 140.0;
    double bridge_max_behind_720 = 100.0;
    double bridge_max_span_720 = 210.0;
    double bridge_max_foot_dist_720 = 36.0;
    double bridge_max_angle_diff_rad = 0.58;
    double step_dur_mt_straight_s = 0.18;
    double step_dur_mt_bend_s = 0.095;
    double cruise_bend_mag = 0.86;
    double vo_min_texture_score = 0.15;
    double vo_min_disp_divisor = 600.0;
};

// 海岸避障与大码头脱困评分参数（对应 fishing.json:coastal_avoid）。
struct CoastalAvoidProfile {
    double inland_nudge_min_ocean_ratio = 0.12;
    double contour_2d_nudge_min_ocean_ratio = 0.14;
    double contour_2d_land_deadend_dist_px = 95.0;
    double dock_ocean_penalty_weight = 120.0;
    double dock_deep_ocean_penalty_weight = 100.0;
    double dock_inland_grass_cap = 0.45;
};

// 钓鱼全域热更新配置聚合（对应 data/task_profiles/fishing.json）。
struct FishingTuningProfile {
    int schema_version = 1;
    bool has_data = false;
    PierBypassTuningConfig pier_tuning{};
    PondTuningConfig pond_tuning{};
    WhiteLineTuningProfile white_line{};
    WhiteLineTuningProfile pond_white_line = WhiteLineTuningProfile::pond_defaults();
    BiteDetectProfile bite_detect{};
    ReelTuningProfile reel{};
    CastAimProfile cast_aim{};
    PondNavProfile pond_nav{};
    LineRouteProfile line_route{};
    CoastalAvoidProfile coastal_avoid{};

    [[nodiscard]] static FishingTuningProfile from_task_profile(const common::TaskProfile& profile);
};

// 白线自动采花热更新配置（对应 data/task_profiles/flower.json:flower_picking）。
struct FlowerPickingProfile {
    bool patrol_only = false;
    std::string harvest_sides = "both";
    int steps_per_stop = 2;
    double hold_pickup_seconds = 0.85;
    int max_steps = 0;
    int max_harvests = 0;
    std::string dead_end_mode = "stop";
    double side_turn_radius = 0.42;
    double side_turn_duration_s = 0.08;
    double post_pickup_wait_s = 0.35;
    double side_settle_wait_s = 0.18;
    double realign_mag = 0.38;
    double realign_dur_s = 0.06;
    double realign_wait_s = 0.08;
};

// 采花全域热更新配置聚合（对应 data/task_profiles/flower.json）。
struct FlowerTuningProfile {
    int schema_version = 1;
    bool has_data = false;
    FlowerPickingProfile flower_picking{};
    WhiteLineTuningProfile white_line{};

    [[nodiscard]] static FlowerTuningProfile from_task_profile(const common::TaskProfile& profile);
};

// O(1) 指纹缓存加载器：按 TaskProfile::layer_fingerprint 自动感知 hotfix/ 与 overrides/ 热更变更。
[[nodiscard]] std::shared_ptr<const FishingTuningProfile> load_fishing_tuning_profile(const ResourceResolver* resolver);
[[nodiscard]] std::shared_ptr<const FlowerTuningProfile> load_flower_tuning_profile(const ResourceResolver* resolver);

// 结合 task_profiles/fishing.json:cast_aim.cast_strategy 解析有效抛竿策略（resolver 为空时 0 开销返回内置表）。
[[nodiscard]] CastStrategyProfile resolve_effective_cast_strategy_profile(CastStrategy strategy,
                                                                          const ResourceResolver* resolver);

// 解析 AimSession 最终生效抛竿参数：以 cast_aim.cast_strategy 为基底，仅当 pier_tuning.v037_* 发生定制变化时
// 才覆盖对应单字段，避免默认 pier_tuning.v037_* 静默吞噬 cast_aim.cast_strategy.v037_fast_precise 热更项。
[[nodiscard]] CastStrategyProfile resolve_effective_aim_cast_profile(
    CastStrategy strategy,
    const ResourceResolver* resolver,
    const PierBypassTuningConfig* explicit_pier_tuning = nullptr);

// 将白线热更新剖面安全写入 WhiteLineNavConfig（保护显式传入的任务级 dead_end_mode / max_steps）。
void apply_white_line_tuning_profile(const WhiteLineTuningProfile& src,
                                     nav::WhiteLineNavConfig& dst);

// 线程局部作用域绑定：供无 TaskContext 的纯函数（observe_route / route_motion_detail / coastal_avoid）零签名破坏读取热更参数。
[[nodiscard]] bool has_active_line_route_profile() noexcept;
[[nodiscard]] const LineRouteProfile& active_line_route_profile() noexcept;
[[nodiscard]] const CoastalAvoidProfile& active_coastal_avoid_profile() noexcept;

class ScopedLineRouteProfile {
public:
    explicit ScopedLineRouteProfile(const LineRouteProfile* profile) noexcept;
    explicit ScopedLineRouteProfile(const ResourceResolver* resolver);
    ScopedLineRouteProfile(const ScopedLineRouteProfile&) = delete;
    ScopedLineRouteProfile& operator=(const ScopedLineRouteProfile&) = delete;
    ~ScopedLineRouteProfile() noexcept;

    // 会话期热重载触发时刷新已绑定快照与线程局部指针，保持同帧所有白线函数视图一致。
    void refresh(const ResourceResolver* resolver);

private:
    std::shared_ptr<const FishingTuningProfile> owned_;
    const LineRouteProfile* prev_ = nullptr;
};

class ScopedCoastalAvoidProfile {
public:
    explicit ScopedCoastalAvoidProfile(const CoastalAvoidProfile* profile) noexcept;
    explicit ScopedCoastalAvoidProfile(const ResourceResolver* resolver);
    ScopedCoastalAvoidProfile(const ScopedCoastalAvoidProfile&) = delete;
    ScopedCoastalAvoidProfile& operator=(const ScopedCoastalAvoidProfile&) = delete;
    ~ScopedCoastalAvoidProfile() noexcept;

    void refresh(const ResourceResolver* resolver);

private:
    std::shared_ptr<const FishingTuningProfile> owned_;
    const CoastalAvoidProfile* prev_ = nullptr;
};

} // namespace petit
