#pragma once

#include <optional>

#include "petit/coastal_ai.hpp"
#include "petit/coastal_contour.hpp"
#include "petit/coord_mapper.hpp"
#include "petit/image.hpp"
#include "petit/virtual_joystick.hpp"
#include "petit/water_vision.hpp"

namespace petit::coastal {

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

    // Masks out mobile virtual joystick (bottom-left), action buttons (bottom-right), and top bar.
    static Image apply_mobile_hud_mask(const ImageView& raw_mask_small,
                                       const CoordMapper* mapper = nullptr);

    CoastalPatrolDecision step_from_masks(const ImageView& steer_ocean_mask_small,
                                          const ImageView& pier_mask_small = {},
                                          const CoastalPatrolContext& ctx = {});

    CoastalPatrolDecision step_from_frame(const ImageView& frame_bgr,
                                          const CoordMapper* mapper = nullptr,
                                          const CoastalPatrolContext& ctx = {},
                                          const CoastalSegmenterAI* optional_seg_ai = nullptr);

private:
    PatrolTrackerConfig cfg_{};
    OceanSide active_side_ = OceanSide::None;
    double last_bearing_deg_ = 0.0;
    double last_err_x_720_ = 0.0;
    int straight_ticks_ = 0;
    bool sprinting_ = false;
};

} // namespace petit::coastal
