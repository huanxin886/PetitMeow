#pragma once

#include <optional>

#include "petit/coastal_ai.hpp"
#include "petit/coastal_contour.hpp"
#include "petit/coord_mapper.hpp"
#include "petit/image.hpp"
#include "petit/virtual_joystick.hpp"
#include "petit/water_vision.hpp"

namespace petit::coastal {

enum class CoastalOceanLostReason {
    None,
    EmptyMask,
    SideUnknown,
    LowOceanRatio,
    HorizonOnlyInlandDrift,
    InlandNoWater,
};

const char* coastal_ocean_lost_reason_to_string(CoastalOceanLostReason reason) noexcept;

enum class CoastalBoundaryAlert {
    None,
    TooCloseToWater,
    DriftedInland,
    PierNoGoZone,
    InlandGrassOrSnow,
    OceanLost,
};

const char* coastal_boundary_alert_to_string(CoastalBoundaryAlert alert) noexcept;

struct PatrolTrackerConfig {
    bool use_contour_2d = true;
    double desired_offset_px_720 = 55.0;
    double legacy_offset_px_720 = 165.0;
    double lookahead_px_720 = 165.0;
    double preview_px_720 = 280.0;
    double player_x_720 = 640.0;
    double player_y_720 = 420.0;
    // Maps VirtualJoystick outer sprint ring (152px -> 1.0) vs inner slow-walk ring (96px -> ~0.6316),
    // replacing PC Shift-toggle 1.8s cooldown and eliminating sprint state inversion bugs.
    double sprint_joystick_mag = 1.0;
    double walk_joystick_mag = 96.0 / VirtualJoystick::kDefaultRadius720;
    // S3 紧贴海边观察与防越界参数（保留默认构造兼容旧测，tight_shore() 启用紧贴 50px + S4 外圈满推）。
    double tight_shore_offset_px_720 = 50.0;
    double min_safe_water_dist_px_720 = 26.0;
    double inland_converge_dist_px_720 = 95.0;
    double max_inland_drift_px_720 = 130.0;
    double min_ocean_ratio = 0.03;
    int ocean_lost_confirm_ticks = 3;
    bool prefer_tight_shore_1d = false;

    // 紧贴海边巡逻预设：2D/1D 统一锁定 50px 贴岸偏移，正常行进采用外圈满推 1.0（与 S4 连续持杆对齐）。
    static PatrolTrackerConfig tight_shore() noexcept {
        PatrolTrackerConfig cfg{};
        cfg.use_contour_2d = true;
        cfg.desired_offset_px_720 = 50.0;
        cfg.legacy_offset_px_720 = 50.0;
        cfg.tight_shore_offset_px_720 = 50.0;
        cfg.prefer_tight_shore_1d = true;
        cfg.sprint_joystick_mag = 1.0;
        cfg.walk_joystick_mag = 1.0;
        return cfg;
    }
};

struct PatrolSprintInput {
    bool walking = true;
    double ocean_ratio = 0.0;
    double ahead_corridor_ratio = 0.0;
    bool has_fish_candidate = false;
    int fish_confirm_streak = 0;
    int pier_seen_ticks = 0;
    bool turn_in_place = false;
    int stall_ticks = 0;
    bool currently_sprinting = false;
    int straight_patrol_ticks = 0;
};

// Exact MaaPetit main@a326d64 2D contour sprint hysteresis with 280px curve preview braking.
bool should_contour_2d_sprint(const PatrolSprintInput& in,
                              const std::optional<Contour2DPlan>& plan);

// Exact MaaPetit main@a326d64 1D coastline sprint hysteresis (95 / 125 px tight straight-lane thresholds).
bool should_legacy_patrol_sprint(const PatrolSprintInput& in,
                                 std::optional<double> err_x_720);

struct CoastalPatrolContext {
    bool walking = true;
    bool has_fish_candidate = false;
    int fish_confirm_streak = 0;
    int pier_seen_ticks = 0;
    int stall_ticks = 0;
};

struct CoastalPatrolDecision {
    OceanSide ocean_side = OceanSide::None;
    double ocean_ratio = 0.0;
    bool ocean_lost = true;
    bool used_contour_2d = false;
    bool need_pivot = false;
    bool turning_seaward = false;
    int camera_yaw_dx = 0;
    double joystick_angle_rad = -VirtualJoystick::kPi * 0.5;
    double joystick_magnitude = 0.0;
    bool sprinting = false;
    int straight_patrol_ticks = 0;
    CoastlineAnalysis coast{};
    std::optional<Contour2DPlan> plan_2d;

    // ---- S3 分割来源标记与紧贴海边观察决策（供 task_patrol.cpp 零重复推理消费） ----
    bool used_coastal_seg_onnx = false;
    CoastalSegFallbackReason seg_fallback_reason = CoastalSegFallbackReason::ModelNotReady;

    double recommended_offset_px_720 = 55.0;
    double target_heading_deg = 0.0;      // [-180, +180]：0=正前，>0 右偏，<0 左偏
    double inland_drift_px_720 = 0.0;     // >0 偏离内陆，<=0 贴岸或偏近水线
    bool should_converge_seaward = false; // 偏离内陆时向海收敛引导
    bool too_close_to_water = false;      // 过近海面防踩水引导
    double recommended_move_angle_rad = -VirtualJoystick::kPi * 0.5;

    double ahead_corridor_water_ratio = 0.0;
    double walkable_corridor_width_px_720 = 0.0;
    bool corridor_blocked_by_water = false;

    PierObstacleState pier{};
    bool pier_in_no_go_zone = false;

    double inland_grass_ratio = 0.0;
    double inland_snow_ratio = 0.0;
    double beach_sand_ratio = 0.0;
    bool inland_boundary_risk = false;

    int ocean_lost_streak = 0;
    bool ocean_lost_confirmed = false;
    bool horizon_ocean_visible = false;
    CoastalOceanLostReason ocean_lost_reason = CoastalOceanLostReason::None;
    CoastalBoundaryAlert boundary_alert = CoastalBoundaryAlert::None;
};

// Stateful mobile coastal contour patrol & analog sprint controller.
// Uses static multi-illuminant ocean segmentation + mobile HUD mask by default (Tier-0 <2ms),
// accepting optional low-frequency neural segmentation masks when provided.
class CoastalContourTracker {
public:
    explicit CoastalContourTracker(PatrolTrackerConfig cfg = {});

    const PatrolTrackerConfig& config() const noexcept { return cfg_; }
    void set_config(PatrolTrackerConfig cfg) noexcept { cfg_ = cfg; }

    void reset(OceanSide active_side = OceanSide::None) noexcept;

    OceanSide active_side() const noexcept { return active_side_; }
    bool currently_sprinting() const noexcept { return sprinting_; }
    int straight_patrol_ticks() const noexcept { return straight_ticks_; }
    int ocean_lost_streak() const noexcept { return ocean_lost_streak_; }

    // Masks out mobile virtual joystick (bottom-left), action buttons (bottom-right), and top bar.
    static Image apply_mobile_hud_mask(const ImageView& raw_mask_small,
                                       const CoordMapper* mapper = nullptr);

    CoastalPatrolDecision step_from_masks(const ImageView& steer_ocean_mask_small,
                                          const ImageView& pier_mask_small = {},
                                          const CoastalPatrolContext& ctx = {});

    // 零重复 ONNX 推理入口：直接消费 segment_coastal_scene 产物与可选转向掩膜。
    // 契约：steer_mask_small 非空时须已施加手机 HUD 遮罩（如 extend_ocean_with_surf + HUD 遮罩）；
    // 若 steer_mask_small 为空，内部自动取 scene.ocean.mask_small 并施加 apply_mobile_hud_mask(..., mapper)。
    CoastalPatrolDecision step_from_scene(const CoastalSceneSegment& scene,
                                          const ImageView& steer_mask_small = {},
                                          const CoastalPatrolContext& ctx = {},
                                          const CoordMapper* mapper = nullptr);

    CoastalPatrolDecision step_from_frame(const ImageView& frame_bgr,
                                          const CoordMapper* mapper = nullptr,
                                          const CoastalPatrolContext& ctx = {},
                                          const CoastalSegmenterAI* optional_seg_ai = nullptr,
                                          bool allow_onnx = true);

private:
    CoastalPatrolDecision evaluate_masks_core(const ImageView& steer_ocean_mask_small,
                                              const ImageView& pier_mask_small,
                                              const CoastalPatrolContext& ctx,
                                              bool used_onnx,
                                              CoastalSegFallbackReason fb_reason,
                                              double inland_grass_ratio,
                                              double inland_snow_ratio,
                                              double beach_sand_ratio);

    PatrolTrackerConfig cfg_{};
    OceanSide active_side_ = OceanSide::None;
    double last_bearing_deg_ = 0.0;
    double last_err_x_720_ = 0.0;
    int straight_ticks_ = 0;
    int ocean_lost_streak_ = 0;
    bool sprinting_ = false;
};

} // namespace petit::coastal
