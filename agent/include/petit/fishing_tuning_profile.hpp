#pragma once

#include <array>
#include <cstddef>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <vector>

#include "petit/bite_detector.hpp"
#include "petit/cast_strategy.hpp"
#include "petit/common/runtime/task_profile.hpp"
#include "petit/json_lite.hpp"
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
    // 轮次自适应张力控线（YellowPreempt + _redLatched + 失线安全松手）参数，默认值对齐实测最优基线。
    double round1_red_min_grace_s = 0.060;
    double round1_red_max_grace_s = 0.220;
    double late_red_min_grace_s = 0.020;
    double late_red_max_grace_s = 0.065;
    double yellow_preempt_s = 0.280;
    double missing_line_release_s = 0.080;
    double approach_min_vel_720 = 12.0;
    double late_pulse_tap_scale = 0.85;
    double yellow_clear_confirm_s = 0.240;
    bool yellow_preempt_enabled = false;
    bool non_red_missing_line_release = false;
    // 对齐电脑端 MaaPetit 的高占空比红线瞬时泄压模式（在 fishing.json:reel 中默认启用）：
    // 安全态（白/黄/橙）100% 持续满拉；真红线抓帧期间保持按住，每 160ms 执行一次 45ms 干脆松指清零 0.80s 断线计时器。
    bool maapetit_red_flush = false;
    double red_flush_hold_s = 0.160;
    double red_flush_release_s = 0.045;
    double red_entry_min_hold_s = 0.080;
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

// Shift Left 配置自检报告：记录每一次超出安全边界的字段钳制，杜绝静默钳制掩盖配置错误。
struct PondTuningClampDiagnostic {
    std::string key;
    double raw_value = 0.0;
    double clamped_value = 0.0;
    double min_value = 0.0;
    double max_value = 0.0;
};

struct PondTuningParseReport {
    int applied_count = 0;
    std::vector<PondTuningClampDiagnostic> clamped;

    void record_applied(std::string_view key,
                        bool was_clamped,
                        const PondTuningClampDiagnostic* diag = nullptr);
    [[nodiscard]] bool has_clamps() const noexcept { return !clamped.empty(); }
    [[nodiscard]] std::string format_clamp_warnings() const;
};

// 全链路鱼塘热调参配置（44 项通用字段：瞄准 / 镜头平移 / 收心放竿 / 白线门控 / 拐角脱困 / 收线拍频）。
// 对应 data/task_profiles/fishing.json:pond_hot_tuning（同时兼容 aim_tuning / gate_tuning / reel_tuning / hot_tuning 嵌套覆盖）；
// 保持纯 POD 布局以支持零开销热路径纯指针 TLS 访问与 MinGW TLS 销毁安全。
struct PondHotTuningProfile {
    // 1. 进瞄首帧、镜头平移重标定与护栏（9 项）
    double first_snap_pred_max_720 = 120.0;
    double camera_shift_pred_max_720 = 260.0;
    double camera_shift_bob_max_720 = 340.0;
    double first_snap_retry_window_s = 0.55;
    double dragged_red_pullback_wait_ms = 75.0;   // 近鱼拖红 3 段内收后等待 >=2 渲染帧再复检红球
    double bobber_jump_filter_px_720 = 300.0;     // 过滤单帧跳入右侧 HUD 区的红圈误检跳变
    double near_clamp_soft_retry_dist_720 = 0.0;  // 0.0 禁用近岸 clamped 二次复瞄，压低无效耗时
    double cast_hold_before_drag_s = 0.22;        // 按下抛竿后首帧检圈前等待时长（秒，严守 Unity 长按与红球早检门控）
    double first_jump_glide_guard_s = 0.50;       // 满幅裁剪首跳物理滑行保护窗（秒），防误触发可达性预判/顶边早退
    double first_jump_frac_override = 0.0;        // 0.0 沿用策略默认首跳阻尼比例；>0 时覆盖 v037/v040 首跳比例 [0.70, 0.99]
    double v040_inflight_fresh_s = 0.0;           // 0.0 沿用默认 0.15s 在途指令防重发窗；>0 时覆盖 [0.05, 0.25]
    double max_stick_radius_720 = 420.0;          // 全屏抛竿拖拽有效半径（720p px；突破视觉蓝球 114px 外圈限制，对齐实测 537px 抛距）
    double min_drag_x_720 = 500.0;                // 全屏拖拽左侧安全边界（720p px；严守实测 x<=412 左移摇杆重置红线并留 +88px 裕量）
    double min_drag_y_720 = 100.0;                // 全屏拖拽顶部安全边界（720p px；避开顶部状态栏）
    double aim_min_loop_period_ms = 0.0;          // 0.0 沿用全局 14 Hz (71.4ms) 节流；>=20ms 时仅在当前作用域放宽瞄准拍频上限
    double cold_gain_prior_cap = 0.0;             // 0.0 沿用默认冷启动增益；>=0.45 时仅在无会话先验的冷启动首竿封顶初始 kx/ky

    // 2. 实线收心微调与松手距离门控（10 项）
    double solid_zero_nudge_max_dist_720 = 46.0;
    double solid_zero_nudge_low_conf_dist_720 = 32.0;
    double solid_zero_nudge_max_dy_720 = 24.0;       // 3/4 俯视角纵向透视压缩护栏：零微调放竿时 |dy|>24px 先纵向收心
    double solid_one_nudge_max_dist_720 = 58.0;
    double solid_wide_max_dist_720 = 62.0;
    double solid_edge_saturated_max_dist_720 = 62.0; // 顶边饱和高置信放行上限（贴合 123x90 椭圆白圈半宽）
    double solid_inner_edge_max_dist_720 = 98.0;     // 贴岸近脚鱼内限饱和高置信实线放行上限
    double solid_dead_center_min_conf = 0.50;        // 死心贴鱼实线最低置信，防误超时
    double solid_confirm_sleep_ms = 34.0;            // 实线 2 帧确认帧间隔（>1 渲染帧 33.3ms）
    bool allow_outer_solid_frame1_seed = true;       // 外层已稳停高置信实线直接计为第 1 帧
    int verify_max_passes = 5;

    // 3. 白线单岸可达包络、预转向物理模型与拐角脱困（21 项）
    double side_level_max_dx_wl_720 = 430.0;
    double upper_bank_min_cy_720 = 175.0;            // 通用上沿补偿带最低 Y（普适各池塘，严守对岸墙根 cy≈176 红叉线）
    double upper_bank_same_side_max_dist_720 = 420.0;
    double upper_bank_default_max_dist_720 = 380.0;
    double lower_bank_max_cy_720 = 630.0;            // 通用下沿补偿带最高 Y（普适各池塘）
    double corner_wrong_side_block_heading_deg = 50.0; // 切向偏角超限时屏蔽异侧鱼，优先停步转正镜头再抛竿
    double opposite_side_max_dx_720 = 55.0;          // 直道保水反侧最大横向偏移，拦截跨堤红球鱼且不误伤近中线水鱼
    double pre_cast_turn_min_mag = 0.54;             // 抛竿前身体原地轻转幅值，防跨步前冲
    double pre_cast_turn_large_dur_s = 0.160;        // 大偏角 (>65°) 抛竿前原地转向脉冲时长（秒）
    double pre_cast_turn_settle_s = 0.025;           // 抛竿前转身后姿态稳定等待时长（秒）
    double pre_cast_turn_skip_deg = 20.0;            // <=该偏角免做抛竿前冗余转向（度，实测 20° 兼顾提速与防红球）
    double shore_approach_trigger_px_720 = 115.0;    // 抛竿前距最近水缘 >115px（明显停在内陆砖道）时先垂直迈步贴坎，0 禁用
    double shore_approach_target_px_720 = 28.0;      // 抛竿前贴岸步进目标距水缘像素（落在最外侧临水石坎）
    double sector_clamp_realign_min_deg = 22.0;      // 限幅后基于实测初始白圈判定扇区偏角错位重试的最小夹角（度）
    double inner_blind_zone_max_dist_720 = 168.0;    // 贴岸内盲环判定阈值（略低于 173px 最小抛距）
    bool enable_sector_clamp_realign = true;         // 限幅后闭环单次朝鱼转正自愈开关（每鱼至多 1 次）
    int corner_bounce_forward_steps = 3;
    double corner_bounce_cooldown_s = 2.0;
    double corner_bounce_escape_step_s = 0.32;
    int corner_turn_post_steps = 2;                  // 保持 >=2 步走出拐角顶点，杜绝 1 步即叠转 180°
    double corner_turn_cooldown_s = 0.65;            // 保持 0.65s 转镜冷却，消除连续 180° 翻转振荡
    double corner_defer_max_heading_err_deg = 55.0;  // 仅切向偏角 <=55° 时允许为前方预警鱼暂缓转镜
    bool clamp_turn_strict_water_side = false;       // 关闭过严法线钳制，防斜角真鱼误扭转
    bool nn_white_line_fast_path = false;            // 低配防卡顿选项：true 时直道优先纯神经白线直通，false 默认走完整 CV+NN 融合保稳

    // 4. 收线确认窗与普通鱼连点拍频（4 项；30 FPS 下单帧 33.3ms，默认 40ms 防帧间丢点）
    double reel_confirm_min_s = 0.09;
    double reel_confirm_fallback_s = 0.13;
    double reel_pulse_hold_ms = 40.0;
    double reel_pulse_gap_ms = 24.0;
};

static_assert(std::is_trivially_copyable_v<PondHotTuningProfile>,
              "PondHotTuningProfile must stay trivially copyable for zero-overhead POD TLS access");
static_assert(std::is_trivially_destructible_v<PondHotTuningProfile>,
              "PondHotTuningProfile must stay trivially destructible for MinGW TLS safety");

using PondHotTuning = PondHotTuningProfile;

// 钓鱼全域热更新配置聚合（对应 data/task_profiles/fishing.json）。
struct FishingTuningProfile {
    int schema_version = 1;
    bool has_data = false;
    PierBypassTuningConfig pier_tuning{};
    PondTuningConfig pond_tuning{};
    PondHotTuningProfile pond_hot_tuning{};
    PondTuningParseReport pond_parse_report{};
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

// 统一鱼塘调优与 44 项热调参单真源解析（支持扁平键与 pond_hot_tuning / aim_tuning / gate_tuning / reel_tuning / hot_tuning 嵌套覆盖，
// 嵌套优先级高于扁平，所有越界字段统一钳制并写入 PondTuningParseReport 诊断报告）。
void apply_pond_tuning_json_object(const JsonValue& obj,
                                   PondTuningConfig& dst,
                                   PondTuningParseReport* report = nullptr,
                                   bool read_tuning_file = false,
                                   bool prefer_legacy_alias_override = false);

void apply_pond_hot_tuning_json(const JsonValue& root,
                                PondHotTuningProfile& dst,
                                PondTuningParseReport* report = nullptr);

void apply_pond_tuning_root_json(const JsonValue& root,
                                 PondTuningConfig& tuning_dst,
                                 PondHotTuningProfile* hot_dst = nullptr,
                                 PondTuningParseReport* report = nullptr,
                                 bool read_tuning_file = false,
                                 bool prefer_legacy_alias_override = false);

// 将越界钳制报告以 WARN 级别写入全局统一日志器（无钳制时零开销空操作）。
void log_pond_tuning_clamp_warnings(const PondTuningParseReport& report,
                                    std::string_view source = "task_profiles/fishing.json");

// 线程局部作用域绑定：供无 TaskContext 的纯函数（observe_route / route_motion_detail / coastal_avoid / 鱼塘热调参）零签名破坏读取热更参数。
[[nodiscard]] bool has_active_line_route_profile() noexcept;
[[nodiscard]] const LineRouteProfile& active_line_route_profile() noexcept;
[[nodiscard]] const CoastalAvoidProfile& active_coastal_avoid_profile() noexcept;
[[nodiscard]] bool has_active_pond_hot_tuning() noexcept;
[[nodiscard]] const PondHotTuningProfile& active_pond_hot_tuning() noexcept;

class ScopedPondHotTuningProfile {
public:
    explicit ScopedPondHotTuningProfile(const PondHotTuningProfile* profile) noexcept;
    explicit ScopedPondHotTuningProfile(const ResourceResolver* resolver);
    ScopedPondHotTuningProfile(const ScopedPondHotTuningProfile&) = delete;
    ScopedPondHotTuningProfile& operator=(const ScopedPondHotTuningProfile&) = delete;
    ~ScopedPondHotTuningProfile() noexcept;

    // 就地更新当前栈顶作用域绑定的热调参指针（跨线程或非栈顶时返回 false 以防破坏内层视图）。
    bool update(const PondHotTuningProfile* profile) noexcept;
    // 会话期热重载触发时刷新已绑定快照与线程局部指针。
    bool refresh(const ResourceResolver* resolver);

private:
    std::shared_ptr<const FishingTuningProfile> owned_;
    const PondHotTuningProfile* installed_ = nullptr;
    const PondHotTuningProfile* prev_ = nullptr;
    ScopedPondHotTuningProfile* prev_scope_ = nullptr;
    ScopedPondHotTuningProfile* child_scope_ = nullptr;
    std::thread::id owner_thread_{};
    bool active_ = false;
};

using ScopedPondHotTuningForTest = ScopedPondHotTuningProfile;
using ScopedPondHotTuningGuard = ScopedPondHotTuningProfile;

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
