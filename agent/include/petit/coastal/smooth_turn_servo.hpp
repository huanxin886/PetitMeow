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

} // namespace petit::coastal
