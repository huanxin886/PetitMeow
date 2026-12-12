#pragma once

#include <array>
#include <optional>
#include <vector>

#include "petit/coastal_contour.hpp"
#include "petit/virtual_joystick.hpp"
#include "petit/water_vision.hpp"

namespace petit::coastal {

// ---- 1. Tier-1 / Tier-2 Inland Edge Nudge Budget & 3-Stage State Machine ----

struct MainInlandNudgeBudget {
    int max_stages = 0;
    double min_ocean_ratio = 0.12;
};

// Exact MaaPetit main@a326d64 _select_inland_nudge_budget: prevents repeated nudge loops at planet dead-ends.
MainInlandNudgeBudget select_main_inland_nudge_budget(
    bool use_contour_2d,
    int quick_stall_streak,
    double ocean_ratio,
    double walk_time_s,
    double last_inland_nudge_walk_s,
    double ahead_corridor_ratio,
    std::optional<double> player_ocean_dist_px_720 = std::nullopt,
    double cooldown_s = 20.0);

enum class NudgeLegStatus {
    Done,
    Stalled,
    OceanLost,
    FrontOceanReached,
    Stopped,
};

enum class NudgeCommandKind {
    MoveJoystick,
    CameraYaw,
    Completed,
    AbortedFallbackToTurn,
};

struct NudgeCommand {
    NudgeCommandKind kind = NudgeCommandKind::AbortedFallbackToTurn;
    double joystick_angle_rad = -VirtualJoystick::kPi * 0.5;
    double joystick_magnitude = 1.0;
    double duration_s = 0.0;
    int camera_yaw_dx = 0;
    bool stop_if_ocean_lost = true;
    bool stop_on_front_ocean = false;
    bool stop_on_shore_lane = false;
    int cleared_stage = 0; // 1..3 on Completed, 0 on AbortedFallbackToTurn
};

// Deterministic step-driven state machine porting MaaPetit main@a326d64 _try_inland_edge_nudge:
// initial 0.30s peel-off -> stages ((0.35,0.90), (0.65,1.40), (0.75,1.70)) -> yaw unwind & seaward return,
// with automatic abort yaw-unwind + seaward recovery if ocean is lost or inland cliff blocks movement.
class InlandEdgeNudgeMachine {
public:
    InlandEdgeNudgeMachine(OceanSide ocean_side,
                           int max_stages = 3,
                           double min_ocean_ratio = 0.12,
                           double walk_magnitude = 96.0 / VirtualJoystick::kDefaultRadius720);

    NudgeCommand start();

    // Advance after a MoveJoystick or CameraYaw command completes.
    // Pass post_coast on forward clearance so Stage 1 decides whether off-lane seaward return is needed.
    NudgeCommand on_step_finished(NudgeLegStatus status,
                                  double actual_walked_s = 0.0,
                                  const CoastlineAnalysis* post_coast = nullptr);

    int applied_yaw_dx() const noexcept { return applied_yaw_dx_; }
    double inland_walked_s() const noexcept { return inland_walked_s_; }
    int current_stage_index() const noexcept { return stage_idx_; }

private:
    enum class Phase {
        Idle,
        InitialUnhook,
        InterStageUnhook,
        InlandStep,
        ApplyInlandYaw,
        ForwardProbe,
        ClearUnwindYaw,
        ClearSeawardReturn,
        AbortUnwindYaw,
        AbortSeawardReturn,
        Finished,
    };

    NudgeCommand begin_stage_inland();
    NudgeCommand begin_abort_recovery();
    double inland_angle_rad() const noexcept;
    double seaward_angle_rad() const noexcept;
    double back_inland_angle_rad() const noexcept;

    OceanSide ocean_side_ = OceanSide::Right;
    int max_stages_ = 3;
    double min_ocean_ratio_ = 0.12;
    double walk_mag_ = 96.0 / VirtualJoystick::kDefaultRadius720;

    Phase phase_ = Phase::Idle;
    int stage_idx_ = 0;
    int cleared_stage_ = 0;
    int applied_yaw_dx_ = 0;
    double inland_walked_s_ = 0.0;
    bool inland_blocked_deep_ = false;
};

// ---- 2. MaaPetit main@a326d64 Wooden Pier 3-DOF Pose & Mobile Analog Bypass ----

struct PierPose2D {
    double x = 0.0;
    double y = 0.0;
    double yaw_deg = 0.0;
    int inliers = 0;
};

struct AnalogJoystickVector {
    double angle_rad = -VirtualJoystick::kPi * 0.5;
    double magnitude = 0.0;
};

double wrap_angle_deg(double angle_deg) noexcept;

bool is_on_pier_ramp_deck(double x, double y) noexcept;

// Upgraded MaaPetit main@a326d64 pier_yaw_align_dx (gain = 0.65, max_err_deg = 85.0, deadband = 4.5).
int pier_yaw_align_main_dx(OceanSide ocean_side,
                           double yaw_deg,
                           double px_per_deg = 8.0,
                           double gain = 0.65,
                           double deadband_deg = 4.5,
                           double max_err_deg = 85.0,
                           int max_step_dx = 180) noexcept;

// Upgraded MaaPetit main@a326d64 plan_pier_bypass_waypoints with safe sand corridor x = -52.0
// clearing beveled pier inland trim (x ≈ -20) and seaward handoff targets (185,245) / (210,-280).
std::vector<PierWaypoint> plan_main_pier_bypass_waypoints(OceanSide ocean_side,
                                                          const PierPose2D& start_pose);

// Continuous 360-degree mobile analog joystick vector replacing PC 8-way WASD quantization.
AnalogJoystickVector pier_world_delta_to_analog_joystick(
    double dx_w,
    double dy_w,
    double yaw_deg,
    bool keep_forward = false,
    double walk_magnitude = 96.0 / VirtualJoystick::kDefaultRadius720) noexcept;

enum class MaskPierBypassStage {
    InlandClearance,
    SeawardReturn,
    HandedOffToPatrol,
};

struct MaskPierBypassStep {
    MaskPierBypassStage stage = MaskPierBypassStage::InlandClearance;
    AnalogJoystickVector joystick{};
};

// Mask-edge fallback pier bypass step when 3-DOF BEV pose is unavailable on low-texture frames.
MaskPierBypassStep compute_mask_pier_bypass_step(
    OceanSide ocean_side,
    const PierObstacleState& pier,
    const CoastlineAnalysis& coast,
    bool already_passed_apex,
    double walk_magnitude = 96.0 / VirtualJoystick::kDefaultRadius720) noexcept;

// 内陆草地/雪地或丢海越界守卫：绕障期间一旦偏入非沙滩内陆或丢海立即返回 true 中止继续内切。
bool is_inland_boundary_exceeded(const CoastalSceneSegment& scene,
                                 double ocean_ratio,
                                 double min_ocean_ratio = 0.12) noexcept;

} // namespace petit::coastal
