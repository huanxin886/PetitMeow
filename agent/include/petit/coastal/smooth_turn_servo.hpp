#pragma once

#include <optional>
#include <string>
#include <vector>

#include "petit/coord_mapper.hpp"
#include "petit/image.hpp"
#include "petit/types.hpp"
#include "petit/water_vision.hpp"

namespace petit::coastal {

enum class MainSmoothTurnAction {
    Backoff,
    Yaw,
    Rollback,
    Locked,
    Fallback,
};

// S-curve 平滑 180° 转镜掉头参数配置（含 min_ocean_px 与 max_inland_ocean_ratio 门控）。
struct MainSmoothTurnConfig {
    double backoff_s = 0.48;
    int ramp_end_dx = 180;
    int ramp_min_dx = 75;
    int ramp_max_dx = 95;
    int cruise_end_dx = 620;
    int cruise_dx = 130;
    int late_search_dx = 110;
    int converge_start_dx = 560;
    int fine_min_dx = 35;
    int fine_max_dx = 85;
    double fine_kp = 0.30;
    int reverse_min_dx = 35;
    int reverse_max_dx = 55;
    int max_reverse_adjusts = 3;
    int min_turn_dx = 580;
    int max_total_dx = 2100;
    double max_duration_s = 4.8;
    int min_ocean_px = 20000;
    double min_verify_ocean_ratio = 0.04;
    double tight_err_px = 95.0;
    double edge_err_px = 125.0;
    int edge_confirm_frames = 2;
    double max_ahead_water = 0.28;
    double max_inland_ocean_ratio = 0.14;
    int rollback_max_step_dx = 105;
    double deg_per_px_720 = 0.24;
};

struct MainSmoothTurnStep {
    MainSmoothTurnAction action = MainSmoothTurnAction::Fallback;
    int yaw_dx = 0;
    double backoff_s = 0.0;
    OceanSide target_side = OceanSide::None;
    int total_yaw_dx = 0;
    std::string reason;

    int net_yaw_dx() const noexcept { return total_yaw_dx; }
};

struct MainSmoothTurnObservation {
    double now_s = 0.0;
    OceanSide obs_side = OceanSide::None;
    int ocean_px_720 = 0;
    bool has_ahead_coast = false;
    std::optional<double> steer_err_x_720;
    double ahead_water_ratio = 0.0;
    double inland_ocean_ratio = 0.0;
    std::optional<bool> any_has_ahead_coast;
    std::optional<double> any_steer_err_x_720;
};

// 转镜伺服结构化时间线遥测：记录期望角、累计段耗时、短转拒绝与内陆门控统计。
struct SmoothTurnTelemetry {
    int step_count = 0;
    int net_yaw_dx = 0;
    int progress_yaw_dx = 0;
    double expected_yaw_deg = 0.0;
    double total_elapsed_s = 0.0;
    double last_step_dt_s = 0.0;
    int short_turn_rejections = 0;
    int inland_gate_rejections = 0;
    int reverse_adjusts = 0;
    bool locked = false;
    std::string last_reason;
};

// 移动触控转镜保护边界与速度/加速度限幅参数（强制保留 25ms/20ms/120ms 防吞手势下限）。
struct CameraTurnTimingProfile {
    static constexpr double kMinStartDwellMs = 25.0;
    static constexpr double kMinEndDwellMs = 20.0;
    static constexpr double kMinSegmentGapMs = 120.0;

    double start_dwell_ms = kMinStartDwellMs;
    double end_dwell_ms = kMinEndDwellMs;
    double segment_gap_ms = kMinSegmentGapMs;
    double max_yaw_rate_px720_s = 1100.0;
    double max_yaw_accel_px720_s2 = 4200.0;
    double deg_per_px_720 = 0.24;
    double max_stroke_dx_720 = 220.0;

    bool validate_protection_guards() const noexcept {
        return start_dwell_ms >= kMinStartDwellMs &&
               end_dwell_ms >= kMinEndDwellMs &&
               segment_gap_ms >= kMinSegmentGapMs;
    }
};

// 小幅同向转镜合并与速度/加速度限幅输出命令。
struct SmallYawMergeCommand {
    double clamped_dx_720 = 0.0;
    double expected_yaw_deg = 0.0;
    double planned_duration_ms = 0.0;
    bool merge_in_same_contact = true;
    bool need_boundary_reset = false;
    double remaining_contact_budget_720 = 0.0;
};

// 同向小幅镜头修正合并与角速度/加速度限幅规划器（零 I/O，供触控执行层与离线测试共用）。
class SmoothYawCoalescer {
public:
    explicit SmoothYawCoalescer(CameraTurnTimingProfile profile = {}) noexcept;

    const CameraTurnTimingProfile& profile() const noexcept { return profile_; }
    SmallYawMergeCommand plan(double requested_dx_720, double dt_s) noexcept;
    void notify_boundary_reset() noexcept;
    void reset() noexcept;

    double accumulated_dx_720() const noexcept { return accum_dx_720_; }
    double current_rate_px720_s() const noexcept { return current_rate_px720_s_; }

private:
    CameraTurnTimingProfile profile_{};
    double accum_dx_720_ = 0.0;
    double current_rate_px720_s_ = 0.0;
    bool contact_active_ = false;
};

// 候选掉头朝向质量评分（与参考 S-curve 状态机权重一致）。
double score_turn_candidate(int ocean_px_720,
                            double ahead_water_ratio,
                            bool has_ahead_coast,
                            std::optional<double> steer_err_x_720) noexcept;

// 纯状态机 S-curve 平滑 180° 转镜掉头伺服。
class MainSmoothTurnServo {
public:
    MainSmoothTurnServo(OceanSide old_ocean_side,
                        MainSmoothTurnConfig cfg = {},
                        bool close_to_rock = false,
                        OceanSide prefer_side_override = OceanSide::None);

    void reset(bool close_to_rock = false) noexcept;

    int net_yaw_dx() const noexcept { return net_yaw_dx_; }
    int progress_yaw_dx() const noexcept { return net_yaw_dx_ * turn_sign_; }
    bool can_lock_at_progress() const noexcept;
    OceanSide target_side() const noexcept { return new_side_; }
    OceanSide locked_side() const noexcept { return locked_side_; }
    SmoothTurnTelemetry telemetry() const noexcept;

    MainSmoothTurnStep invalidate_lock(std::string reason = "post_pitch_verify_failed");
    MainSmoothTurnStep step(const MainSmoothTurnObservation& obs);

private:
    struct ScoredCandidate {
        double score = -1e18;
        int yaw_dx = 0;
        OceanSide side = OceanSide::None;
    };

    MainSmoothTurnStep enter_rollback();
    MainSmoothTurnStep step_rollback();
    std::optional<std::pair<int, std::string>> compute_s_curve_dx(
        OceanSide obs_side,
        bool has_ahead_coast,
        std::optional<double> steer_err_x_720,
        double inland_ocean_ratio);

    OceanSide old_side_ = OceanSide::Right;
    OceanSide new_side_ = OceanSide::Left;
    int turn_sign_ = 1;
    MainSmoothTurnConfig cfg_{};

    MainSmoothTurnAction stage_ = MainSmoothTurnAction::Yaw;
    int net_yaw_dx_ = 0;
    int max_progress_yaw_dx_ = 0;
    int total_abs_dx_ = 0;
    int step_count_ = 0;
    int reverse_adjusts_ = 0;
    int edge_confirm_streak_ = 0;
    int short_turn_rejections_ = 0;
    int inland_gate_rejections_ = 0;

    std::optional<ScoredCandidate> best_target_;
    std::optional<ScoredCandidate> best_any_;
    OceanSide locked_side_ = OceanSide::None;
    std::optional<double> start_at_s_;
    std::optional<double> last_obs_s_;
    double last_step_dt_s_ = 0.0;
    std::string last_reason_;

    struct RollbackGoal {
        int target_yaw = 0;
        OceanSide side = OceanSide::None;
        std::string reason;
    };
    std::optional<RollbackGoal> rollback_goal_;
};

// ---- 360° 扫海辅助与右屏安全区分段转镜拆段器 ----

double compute_sky_filtered_ocean_ratio(const ImageView& frame_bgr,
                                        const ImageView& ocean_mask,
                                        double exclude_top_frac = 0.0,
                                        bool filter_sky = true);

int rewind_scan_steps(int best_step, int total_steps) noexcept;

struct MobileCameraStroke {
    Point start_px{};
    Point end_px{};
    int yaw_dx_720 = 0;
    int interp_steps = 8;
    double expected_yaw_deg = 0.0;
    double start_dwell_ms = CameraTurnTimingProfile::kMinStartDwellMs;
    double move_duration_ms = 140.0;
    double end_dwell_ms = CameraTurnTimingProfile::kMinEndDwellMs;
    double post_segment_gap_ms = 0.0;
    bool triggers_boundary_reset = false;
};

// 将大角度转镜增量（如 600..1600 dx）拆分为位于右屏安全区内的受限触控段，
// 附带 25ms 起手、20ms 尾驻留与 120ms 段间保护元信息，保证多段求和零漂移。
std::vector<MobileCameraStroke> split_mobile_yaw_strokes(int total_yaw_dx_720,
                                                         const CoordMapper* mapper = nullptr,
                                                         int max_stroke_dx_720 = 220);


// ---- 平滑连续巡航偏航与前向解耦控制器 ----
//
// 实机铁律：本作无蟹行步态，左摇杆一旦偏推 30..45 度角色躯干立刻扭头、斜推占比 87%、疾跑断档。
// 因此把「贴边纠偏 + 凸湾前馈」全部吸收进右手指连续偏航（dx），左摇杆常规帧保持纯前推 N，
// 仅在真踩水时叠加温和向陆辅助角，从根上消灭蟹行与无端停步。
struct CoastalCruiseYawConfig {
    // 自适应 EMA：同向稳态温和跟线，大幅突变/凸湾紧急期抬 alpha 降相位滞后。
    double alpha_steady = 0.36;
    double alpha_urgent = 0.58;
    double urgent_switch_deg = 34.0;
    double urgent_jump_deg = 22.0;
    // 温和贴边距离偏航项（消灭蟹行的核心）：远离水线时改由偏航拉回，不再斜推左摇杆。
    double lane_deadband_px = 16.0;
    double dist_yaw_gain = 0.20;
    double dist_yaw_max_deg = 24.0;
    // 近水/踩水改叠加向陆温和偏航偏置，防踩水。
    double min_safe_dist_px = 64.0;
    double feet_water_safe = 0.18;
    double inland_bias_min_deg = 4.0;
    double inland_bias_max_deg = 14.0;
    // 凸湾/弯道曲率前馈：提前把大曲率吸收进偏航，防凸湾滞后冲入浅海。
    double preview_ff_gain = 0.30;
    double preview_ff_max_deg = 18.0;
    double preview_ff_min_abs_deg = 18.0;
    // 前方走廊水体偏高时叠加向陆偏航，防直冲深水凹湾。
    double corridor_water_threshold = 0.18;
    double corridor_inland_gain = 55.0;
    double corridor_inland_max_deg = 18.0;
    // 死区收细且柔和渐衰减，替代旧大死区硬截断后的骤跳。
    double deadband_deg = 3.0;
    // 比例系数平滑标定（px/deg）：正常巡航 / 同向持续弯道 / 反向收敛防过冲。
    double kp_cruise_px_per_deg = 1.9;
    double kp_curve_px_per_deg = 2.4;
    double kp_converge_px_per_deg = 1.3;
    // 单拍上限与步间变化率限幅（Slew-Rate Limiter），彻底消除画面阶跃顿挫与把海面甩出视野。
    double max_step_px = 68.0;
    double max_step_urgent_px = 96.0;
    double max_delta_px = 28.0;
    double max_delta_urgent_px = 46.0;
    // 左摇杆前向解耦限幅：常规辅助偏角 <= 0.10rad（≈5.7°），仅实测踩水才允许温和向陆避水 <= 0.30rad。
    double walk_clamp_rad = 0.10;
    double walk_water_escape_rad = 0.30;
    double walk_assist_gain = 0.18;
    double walk_assist_min_deg = 10.0;
    double extreme_feet_water_ratio = 0.25;
    double extreme_water_dist_px = 52.0;
    // 连续镜头指保活：1..5 拍微小波动期严禁抬指，>= 6 拍持续无需转向才释放。
    int hold_keep_ticks = 6;
    double keep_dx_threshold_px = 4.0;
    double eff_yaw_err_clamp_deg = 120.0;
    // 贴海碰撞体切向侧滑模式（撤除防踩水向陆推，改以视野海面占比 + 前方走廊水墙双闭环实现满顶拉杆高速贴海侧滑）。
    bool collider_slide_mode = false;
    double slide_target_dist_px = 36.0;         // 理想贴水线滑行距（px）：超过则轻靠海面，低于不往陆地推
    double slide_grazing_max_rad = 0.14;        // 左摇杆向海侧滑微偏角上限（≈8.0°，cos8°=0.99 零掉速）
    double slide_inland_relief_max_rad = 0.14;  // 正前方水墙快怼上时左摇杆微向陆顺开上限（≈8.0°）
    double slide_corridor_relief_thr = 0.28;    // 前方走廊水占比达到该值即启动切向向陆顺开防怼墙
    // 视野海面占比（ocean_ratio）强闭环：视角内必须有海面（目标 30% ~ 48%）以便高速找鱼防丢海。
    double ocean_ratio_min_target = 0.30;       // 低于 30% 叠加向海偏航拉回海面
    double ocean_ratio_max_target = 0.48;       // 高于 48% 叠加温和向陆切线偏航防正对海墙
    double ocean_ratio_low_gain = 115.0;        // 海面偏少时的偏航增益（deg / ratio）
    double ocean_ratio_low_max_deg = 32.0;      // 海面偏少向海偏航上限
    double ocean_ratio_high_gain = 55.0;        // 海面过满时的向陆切线增益（deg / ratio）
    double ocean_ratio_high_max_deg = 16.0;     // 海面过满向陆偏航上限
    // 视野保海硬限幅：当海面占比已低于目标带且前方非水墙时，严格限制单拍向陆甩镜，防止一拍把海甩出画面。
    double ocean_guard_low_ratio = 0.22;        // 低于此占比严格锁死向陆甩镜
    double ocean_guard_hard_inland_px = 14.0;   // oc < ocean_guard_low_ratio 时的最大单拍向陆偏航（px）
    double ocean_guard_soft_inland_px = 26.0;   // oc < ocean_ratio_min_target 时的最大单拍向陆偏航（px）
};

struct CoastalCruiseYawInput {
    OceanSide ocean_side = OceanSide::None;
    double bearing_deg = 0.0;                // 2D 等高线跟踪角（>0 右转）
    double preview_bearing_deg = 0.0;        // 远处 280px 弯道前瞻偏角
    double target_lane_px = 0.0;             // 目标巡逻轨到水线距离
    double eff_water_dist_px = 0.0;          // 有效到水线距离
    double feet_water_ratio = 0.0;           // 脚下水体占比
    double ahead_corridor_water_ratio = 0.0; // 前方走廊水体占比
    double ocean_ratio = -1.0;               // 当前视野海面占比（<0 表示未提供）
    bool pier_nearby = false;
    bool pier_early_warning = false;
    bool boulder_ahead = false;
    bool too_close_to_water = false;
    bool pier_first_tick_evade = false;
    bool deep_bay_inland_carve = false;
    bool on_tidal_flat = false;
    double dt_s = 0.24;
    // 既有安全避让角直通入口（绕码头/深水凹湾切弯时原样透传，绝不被新律覆盖）。
    double safe_walk_angle_rad = -1.5707963267948966;
};

struct CoastalCruiseYawOutput {
    double effective_yaw_err_deg = 0.0;   // 融合切线 + 贴边偏置 + 视野海面占比 + 前馈后的目标偏航角
    double smoothed_bearing_deg = 0.0;
    double dist_bias_deg = 0.0;
    double ocean_area_bias_deg = 0.0;
    double feedforward_deg = 0.0;
    double kp_used = 0.0;
    double yaw_dx_px = 0.0;
    double walk_angle_rad = -1.5707963267948966;
    bool keep_camera_held = false;
    bool hold_release = false;
    bool urgent = false;
    bool safety_pass_through = false; // 绕码头/深水凹湾切弯沿用既有安全避让角
};

class CoastalCruiseYawController {
public:
    explicit CoastalCruiseYawController(CoastalCruiseYawConfig cfg = {}) noexcept;

    const CoastalCruiseYawConfig& config() const noexcept { return cfg_; }
    void set_config(CoastalCruiseYawConfig cfg) noexcept { cfg_ = cfg; }

    // 掉头 / 重置 / 丢海恢复后必须清状态，防止旧相位滞后污染新航向。
    void reset() noexcept;

    CoastalCruiseYawOutput step(const CoastalCruiseYawInput& in) noexcept;

private:
    CoastalCruiseYawConfig cfg_{};
    std::optional<double> smoothed_bearing_deg_;
    std::optional<double> prev_dx_px_;
    int held_streak_ = 0;
    CoastalCruiseYawOutput last_out_{};
};

// ---- 假丢海抬头复核（防浅滩绿海误判 180 度掉头）----

struct FalseLostSeaRecheckInput {
    double raw_deep_ocean_ratio = 0.0;
    double ocean_ratio = 0.0;
    bool on_tidal_flat = false;
    double horizon_ocean_ratio = 0.0;
    double inland_grass_ratio = 0.0;
    double inland_snow_ratio = 0.0;
};

// 非明显高占比草/雪内陆时才允许轻抬头远海复核（真内陆不白等 0.12s）。
bool should_recheck_false_lost_sea(const FalseLostSeaRecheckInput& in) noexcept;

// 抬头后见到海面即判定「低俯角/浅绿海假丢海」，必须跳过 180 度掉头继续沿原方向巡海。
bool false_lost_sea_confirmed_sea(const FalseLostSeaRecheckInput& in) noexcept;

// 抬头复核仍彻底无海时，要求连续 2 拍确认后才允许 180 度掉头。
struct FalseLostSeaConfirmGate {
    int confirm_ticks = 2;
    int streak = 0;
    void reset() noexcept { streak = 0; }
    // 返回值：true 表示已达到连续确认拍数（可执行掉头）。
    bool note(bool still_no_sea) noexcept;
};

// ---- 沙滩守护触发门槛（防高频回切死锁）----

struct BeachGuardGateConfig {
    double shoal_far_drift_px = 165.0;
    double hard_inland_risk_px = 135.0;
    double inland_grass_min_ratio = 0.22;
    double inland_snow_min_ratio = 0.25;
    double deep_shore_loss_px = 225.0;
    double deep_shore_loss_bump_px = 250.0;
    double deep_shore_loss_low_ocean_px = 195.0;
    double deep_shore_loss_low_ocean_ratio = 0.07;
    int need_ticks = 4;
    double cooldown_s = 12.0;
    double deadlock_recheck_min_s = 6.0;
    std::size_t deadlock_history_min = 3;
};

struct BeachGuardGateInput {
    double guard_ocean_dist_px = 0.0;
    bool dry_sand_beside_shoal = false;
    bool inland_boundary_risk = false;
    double inland_grass_ratio = 0.0;
    double inland_snow_ratio = 0.0;
    bool contour_bump_boost_active = false;
    double ocean_ratio = 0.0;
    bool boulder_pressure_recent = false;
};

struct BeachGuardGateOutput {
    bool shoal_far_drift = false;
    bool hard_inland_risk = false;
    bool deep_shore_loss = false;
    bool trigger = false;
};

BeachGuardGateOutput evaluate_beach_guard_gate(const BeachGuardGateConfig& cfg,
                                               const BeachGuardGateInput& in) noexcept;

// 真实死锁才允许抢跑冷却执行掉头：>= 6s 且历史 >= 3 且确实同点复核且无前进进展。
bool beach_guard_deadlock_ready(const BeachGuardGateConfig& cfg,
                                double since_last_guard_s,
                                std::size_t history_size,
                                bool same_spot_revisit,
                                bool progress_since_last_guard) noexcept;

// ---- 绕码头交回盲区（post_pier_return）水体迹象判定 ----
// 有水线/白浪/浅滩迹象时只轻偏视角重锁，绝不纯横移盲推入海。
bool post_pier_return_has_water_sign(bool on_tidal_flat,
                                    double tidal_ratio,
                                    double feet_water_ratio,
                                    double ahead_corridor_water_ratio) noexcept;

// ---- 起步空圈 / drive_cruise 失败最小安全防护 ----

struct CruiseFailGuardConfig {
    int fail_grace_ticks = 5;   // 连续 5 拍失败才判定触控异常退出
    double retry_wait_s = 0.15; // 失败后等待重试，绝不静默假活
};

struct CruiseFailGuard {
    CruiseFailGuardConfig cfg{};
    int consecutive_fails = 0;
    bool exhausted = false;
    void reset() noexcept {
        consecutive_fails = 0;
        exhausted = false;
    }
    // 返回值：true 表示已连续失败达上限，调用方应输出明确触控异常日志并优雅退出。
    bool note(bool ok) noexcept;
};

// joy_vis_idle 检出与 stall_grace_until 解耦：要求摇杆已持指 >= 0.25s 且当前确未疾跑。
bool should_reseat_idle_joystick(double hold_age_s, bool joy_vis_idle, bool vis_sprinting_now) noexcept;

// 连续 reseat 2 次仍空圈时不再误转 180 度掉头，只做重校准复核。
bool should_skip_stall_turn_after_reseat_fail(int reseat_attempts, bool recalibrated_ok) noexcept;

// ---- 内陆草地/雪地反向自修复返海向量 ----

struct InlandEscapeDecision {
    bool valid = false;
    double walk_angle_rad = -1.5707963267948966; // 屏幕坐标系 atan2(dy, dx)，-pi/2 为前推
    bool used_inland_opposite = false;
    bool used_open_centroid = false;
    bool used_seaward_bias = false;
};

// 根据相对角色的草地+雪地质心 (inland_dx, inland_dy) 与开阔非草雪区质心 (open_dx, open_dy)，
// 结合已知海侧方向 last_known_side，计算背离草地/雪地、朝向海滩/海面的自修复逃离摇杆角（严格 L/R 镜像对称）。
InlandEscapeDecision compute_inland_away_walk_angle(double inland_ratio,
                                                    double inland_dx,
                                                    double inland_dy,
                                                    double open_ratio,
                                                    double open_dx,
                                                    double open_dy,
                                                    double fallback_angle_rad = -1.5707963267948966,
                                                    OceanSide last_known_side = OceanSide::None) noexcept;

// ---- 俯视角净抬升限幅与周期回压护栏 ----
// 防止连续触发轻抬头复核（-135px / +70px）造成净抬头累积、俯视角越抬越平导致鱼影识别退化。
struct TopDownPitchGuard {
    double max_net_lift_px = 65.0;   // 允许保留的最大净抬升（约 1 次轻抬头余量）
    double relock_interval_s = 18.0; // 净抬升 > 0 时，稳态巡航超过该间隔且未持镜头指即补压归零
    double net_lift_px = 0.0;
    double last_lift_t = -1e9;

    void reset() noexcept {
        net_lift_px = 0.0;
        last_lift_t = -1e9;
    }

    // 抬头 lift_px (>0) 且基准回压 base_press_px 后，返回实际应执行的回压像素（保证净抬升 <= max_net_lift_px）。
    double compute_return_press_px(double lift_px, double base_press_px, double now_s) noexcept;

    // 稳态巡航且右手未按住镜头时，若净抬升尚未归零且已过 relock_interval_s，返回应补压的像素并清零。
    double poll_periodic_relock_px(double now_s, bool camera_held, bool in_cruise) noexcept;
};

// ---- R142: 统一连续 P/PD 边缘碰撞贴岸控制器（对齐 MaaPetit 2D 等高线 + 消除布尔抢权补丁）----
// 常规巡航左摇杆保持正前 0° 不断触且不疾跑；单一连续公式叠加四项物理势场：
//   u = u_heading(P+D, 含远距预瞄) + u_collide(正前方深海边缘碰撞排斥 P+D) + u_edge(离岸/低海回归 P) + u_grass_soft(碰撞衰减软势场)
// - 直道舒适带：严格 0 滑屏释放右手触点，零 S 形；
// - 极端贴脸 90° 深海墙（连续 2 拍 aw>=0.55 且急内弯）：置位 need_pivot=true（对齐 PC _contour_2d_steer_step），短暂停步转出直角。
struct PureYawEdgePDConfig {
    double bearing_deadband_deg = 6.5;    // 直道/缓弯零滑屏死区（度）
    double lane_comfort_hi_px = 85.0;     // 轨道舒适带上限 (720p px)
    double target_dist_px = 36.0;         // 目标贴白浪/浅水缘距离 (720p px)
    double dist_deadband_px = 24.0;       // 干沙离岸允许自由带 (+24px 内不主动拉海)
    double aw_safe = 0.18;                // 正前方深海碰撞安全门槛（超过则产生连续向陆排斥）
    double kp_heading = 0.62;             // 航向跟踪比例增益 (px/deg，向海/向陆对称)
    double kp_reverse = 0.42;             // 过零反号防画龙降增益 (px/deg)
    double kd_heading = 0.055;            // 航向变化率阻尼微分增益 (px/(deg/s))
    double kp_collide = 58.0;             // 深海边缘碰撞排斥比例增益 (px/ratio)
    double kd_collide = 14.0;             // 深海边缘碰撞逼近率微分增益 (px/(ratio/s))
    double kp_dist = 0.45;                // 干沙离岸回归比例增益 (px/px)
    double max_collide_px = 44.0;         // 碰撞排斥项上限 (720p px)
    double max_step_px = 48.0;            // 单拍总输出上限 (720p px)
    double deadband_px = 3.0;             // 输出死区，带内严格归零释放右手触点
    double pivot_aw_thr = 0.55;           // 触发极端贴墙原地转出的前方深海阈值
    double pivot_bearing_deg = 52.0;      // 触发极端贴墙原地转出的急内弯角阈值
    int pivot_confirm_ticks = 2;          // 连续确认拍数（常规 90° 弯预瞄即可滑过，仅真贴墙才停步）
    double preview_inland_min_deg = 22.0; // 内弯远距预瞄起混角（度）
    double preview_inland_max_weight = 0.42; // 内弯远距预瞄最大权重
    double preview_seaward_min_deg = 22.0;   // 外弯凸角远距预瞄起混角（度），防高速外飘上干沙
    double preview_seaward_max_weight = 0.34; // 外弯凸角远距预瞄最大权重
    double bearing_filter_tau_s = 0.08;   // 航向角一阶低通时间常数（秒，按 dt_s 归一化）
    double deriv_filter_tau_s = 0.09;     // 微分项一阶低通时间常数（秒，按 dt_s 归一化）
    double env_filter_tau_s = 0.12;       // 深海/前水占比 EMA 时间常数（秒）
    double fresh_window_s = 0.65;         // 超时重置滤波记忆的帧间阈值（秒，覆盖偶发慢帧）
    double wall_escape_hold_s = 1.60;     // 刚排斥开前方深海墙后的向海回弹阻尼窗（秒），防凸角往复极限环
};

struct PureYawEdgePDInput {
    OceanSide ocean_side = OceanSide::None;
    double contour_bearing_deg = 0.0;     // 2D 等高线纯追踪前瞻夹角 (正=右转, 负=左转)
    double preview_bearing_deg = 0.0;     // 远距预瞄前瞻夹角 (用于提前识别 90° 内弯入弯)
    double dist_to_lane_px = 0.0;         // 角色到目标等高线轨道的垂直距离 (720p px)
    double raw_deep_ocean_ratio = 0.0;
    double tidal_ratio = 0.0;
    double raw_ahead_water_ratio = 0.0;
    double feet_water_ratio = 0.0;
    double ctrl_ocean_dist_px = 48.0;
    double line_bearing_deg = 0.0;
    double inland_grass_ratio = 0.0;
    double inland_snow_ratio = 0.0;
    double dt_s = 0.10;
};

struct PureYawEdgePDOutput {
    double yaw_dx_px = 0.0;               // 最终镜头横移指令 (720p px，0 表示释放右手零滑屏)
    double composite_err_px = 0.0;        // 当前有效前瞻角 b_eff (deg)
    double d_term_px = 0.0;               // 本拍微分阻尼总贡献 (航向 D + 碰撞逼近 D, 720p px)
    double ema_deep_oc = 0.0;
    double ema_aw = 0.0;
    bool urgent = false;
    bool need_pivot = false;              // 极端 90° 贴墙需短暂停步原地转出（对齐 PC need_pivot）
};

class PureYawEdgePDController {
public:
    explicit PureYawEdgePDController(PureYawEdgePDConfig cfg = {}) noexcept : cfg_(cfg) {}

    void reset() noexcept;
    void notify_wall_escape(double hold_s = 1.60) noexcept {
        wall_escape_hold_s_ = std::max(wall_escape_hold_s_, std::max(0.0, hold_s));
    }
    const PureYawEdgePDConfig& config() const noexcept { return cfg_; }
    PureYawEdgePDOutput step(const PureYawEdgePDInput& in) noexcept;

private:
    PureYawEdgePDConfig cfg_{};
    OceanSide prev_side_ = OceanSide::None;
    bool initialized_ = false;
    double ema_deep_oc_ = 0.0;
    double ema_aw_ = 0.0;
    double prev_aw_ = 0.0;
    double prev_bearing_deg_ = 0.0;
    double filt_bearing_deg_ = 0.0;
    double prev_db_dt_ = 0.0;
    double prev_yaw_dx_ = 0.0;
    int wall_pivot_streak_ = 0;
    double wall_escape_hold_s_ = 0.0;
};

} // namespace petit::coastal
