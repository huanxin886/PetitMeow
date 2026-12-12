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

// Exact MaaPetit main@a326d64 SmoothTurnConfig (including min_ocean_px and max_inland_ocean_ratio).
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

// Candidate orientation scoring ported verbatim from MaaPetit main@a326d64 _score_turn_candidate.
double score_turn_candidate(int ocean_px_720,
                            double ahead_water_ratio,
                            bool has_ahead_coast,
                            std::optional<double> steer_err_x_720) noexcept;

// Pure state-machine S-curve 180-degree camera turnaround servo ported from MaaPetit main@a326d64.
class MainSmoothTurnServo {
public:
    MainSmoothTurnServo(OceanSide old_ocean_side,
                        MainSmoothTurnConfig cfg = {},
                        bool close_to_rock = false,
                        OceanSide prefer_side_override = OceanSide::None);

    void reset(bool close_to_rock = false) noexcept;

    int net_yaw_dx() const noexcept { return net_yaw_dx_; }
    int progress_yaw_dx() const noexcept { return net_yaw_dx_ * turn_sign_; }
    OceanSide target_side() const noexcept { return new_side_; }
    OceanSide locked_side() const noexcept { return locked_side_; }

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

    std::optional<ScoredCandidate> best_target_;
    std::optional<ScoredCandidate> best_any_;
    OceanSide locked_side_ = OceanSide::None;
    std::optional<double> start_at_s_;

    struct RollbackGoal {
        int target_yaw = 0;
        OceanSide side = OceanSide::None;
        std::string reason;
    };
    std::optional<RollbackGoal> rollback_goal_;
};

// ---- 360-deg Scan Helpers & Mobile Multi-Stroke Right-Screen Touch Yaw Splitter ----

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
};

// Splits large PC-equivalent camera yaw deltas (e.g., 600..1600 dx during 180-deg turnaround or unwind)
// into bounded right-screen touch strokes that stay strictly inside the safe camera drag zone,
// avoiding right-edge skill buttons and center character / left joystick regions.
std::vector<MobileCameraStroke> split_mobile_yaw_strokes(int total_yaw_dx_720,
                                                         const CoordMapper* mapper = nullptr,
                                                         int max_stroke_dx_720 = 220);

} // namespace petit::coastal
