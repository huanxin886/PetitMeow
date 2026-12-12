#include "petit/coastal/coastal_obstacle_avoidance.hpp"

#include <algorithm>
#include <array>
#include <cmath>

namespace petit::coastal {

namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr double kDegToRad = kPi / 180.0;
constexpr double kRadToDeg = 180.0 / kPi;

constexpr double kInlandNudgeMinOceanRatio = 0.12;
constexpr double kContour2DNudgeMinOceanRatio = 0.14;
constexpr double kContour2DLandDeadendDistPx = 95.0;

constexpr double kRampDeckXMin = -10.0;
constexpr double kRampDeckYMin = -115.0;
constexpr double kRampDeckYMax = 145.0;

struct StageDurationSpec {
    double inland_s = 0.0;
    double forward_s = 0.0;
};

constexpr std::array<StageDurationSpec, 3> kNudgeStages{{
    {0.35, 0.90},
    {0.65, 1.40},
    {0.75, 1.70},
}};

} // namespace

MainInlandNudgeBudget select_main_inland_nudge_budget(
    bool use_contour_2d,
    int quick_stall_streak,
    double ocean_ratio,
    double walk_time_s,
    double last_inland_nudge_walk_s,
    double ahead_corridor_ratio,
    std::optional<double> player_ocean_dist_px_720,
    double cooldown_s) {
    if (quick_stall_streak != 0 || (walk_time_s - last_inland_nudge_walk_s) < cooldown_s) {
        return {0, kInlandNudgeMinOceanRatio};
    }
    if (use_contour_2d) {
        if (ocean_ratio < kContour2DNudgeMinOceanRatio) {
            return {0, kContour2DNudgeMinOceanRatio};
        }
        const bool solid_land_barrier =
            ahead_corridor_ratio < 0.15 &&
            player_ocean_dist_px_720.has_value() &&
            *player_ocean_dist_px_720 >= kContour2DLandDeadendDistPx;
        if (solid_land_barrier) {
            return {0, kContour2DNudgeMinOceanRatio};
        }
        return {1, kContour2DNudgeMinOceanRatio};
    }
    if (ocean_ratio < 0.10) {
        return {0, kInlandNudgeMinOceanRatio};
    }
    return {3, kInlandNudgeMinOceanRatio};
}

InlandEdgeNudgeMachine::InlandEdgeNudgeMachine(OceanSide ocean_side,
                                               int max_stages,
                                               double min_ocean_ratio,
                                               double walk_magnitude)
    : ocean_side_(ocean_side),
      max_stages_(std::clamp(max_stages, 0, 3)),
      min_ocean_ratio_(min_ocean_ratio),
      walk_mag_(std::clamp(walk_magnitude, 0.2, 1.0)) {}

double InlandEdgeNudgeMachine::inland_angle_rad() const noexcept {
    return (ocean_side_ == OceanSide::Left) ? 0.0 : kPi;
}

double InlandEdgeNudgeMachine::seaward_angle_rad() const noexcept {
    return (ocean_side_ == OceanSide::Left) ? kPi : 0.0;
}

double InlandEdgeNudgeMachine::back_inland_angle_rad() const noexcept {
    return (ocean_side_ == OceanSide::Left) ? (kPi * 0.25) : (kPi * 0.75);
}

NudgeCommand InlandEdgeNudgeMachine::start() {
    if (max_stages_ <= 0 || ocean_side_ == OceanSide::None) {
        phase_ = Phase::Finished;
        return NudgeCommand{NudgeCommandKind::AbortedFallbackToTurn};
    }
    phase_ = Phase::InitialUnhook;
    stage_idx_ = 0;
    cleared_stage_ = 0;
    applied_yaw_dx_ = 0;
    inland_walked_s_ = 0.0;
    inland_blocked_deep_ = false;

    NudgeCommand cmd{};
    cmd.kind = NudgeCommandKind::MoveJoystick;
    cmd.joystick_angle_rad = back_inland_angle_rad();
    cmd.joystick_magnitude = walk_mag_;
    cmd.duration_s = 0.30;
    cmd.stop_if_ocean_lost = true;
    return cmd;
}

NudgeCommand InlandEdgeNudgeMachine::begin_stage_inland() {
    phase_ = Phase::InlandStep;
    inland_blocked_deep_ = false;
    NudgeCommand cmd{};
    cmd.kind = NudgeCommandKind::MoveJoystick;
    cmd.joystick_angle_rad = inland_angle_rad();
    cmd.joystick_magnitude = walk_mag_;
    cmd.duration_s = kNudgeStages[static_cast<std::size_t>(stage_idx_)].inland_s;
    cmd.stop_if_ocean_lost = true;
    return cmd;
}

NudgeCommand InlandEdgeNudgeMachine::begin_abort_recovery() {
    if (applied_yaw_dx_ != 0) {
        phase_ = Phase::AbortUnwindYaw;
        NudgeCommand cmd{};
        cmd.kind = NudgeCommandKind::CameraYaw;
        cmd.camera_yaw_dx = -applied_yaw_dx_;
        applied_yaw_dx_ = 0;
        return cmd;
    }
    if (inland_walked_s_ > 0.0) {
        phase_ = Phase::AbortSeawardReturn;
        NudgeCommand cmd{};
        cmd.kind = NudgeCommandKind::MoveJoystick;
        cmd.joystick_angle_rad = seaward_angle_rad();
        cmd.joystick_magnitude = walk_mag_;
        cmd.duration_s = std::clamp(inland_walked_s_, 0.35, 1.60);
        cmd.stop_if_ocean_lost = false;
        cmd.stop_on_front_ocean = true;
        cmd.stop_on_shore_lane = true;
        return cmd;
    }
    phase_ = Phase::Finished;
    return NudgeCommand{NudgeCommandKind::AbortedFallbackToTurn};
}

NudgeCommand InlandEdgeNudgeMachine::on_step_finished(NudgeLegStatus status,
                                                      double actual_walked_s,
                                                      const CoastlineAnalysis* post_coast) {
    if (status == NudgeLegStatus::Stopped) {
        phase_ = Phase::Finished;
        return NudgeCommand{NudgeCommandKind::AbortedFallbackToTurn};
    }

    switch (phase_) {
    case Phase::InitialUnhook: {
        if (status == NudgeLegStatus::OceanLost) {
            inland_walked_s_ += std::clamp(actual_walked_s > 0.0 ? actual_walked_s : 0.15, 0.15, 0.30);
            return begin_abort_recovery();
        }
        if (status != NudgeLegStatus::Done) {
            phase_ = Phase::Finished;
            return NudgeCommand{NudgeCommandKind::AbortedFallbackToTurn};
        }
        inland_walked_s_ += 0.30;
        return begin_stage_inland();
    }

    case Phase::InterStageUnhook: {
        if (status == NudgeLegStatus::Done) {
            inland_walked_s_ += 0.25;
        } else if (status == NudgeLegStatus::OceanLost) {
            inland_walked_s_ += std::clamp(actual_walked_s > 0.0 ? actual_walked_s : 0.10, 0.10, 0.25);
            return begin_abort_recovery();
        } else {
            inland_walked_s_ += std::clamp(actual_walked_s, 0.0, 0.25);
        }
        return begin_stage_inland();
    }

    case Phase::InlandStep: {
        const double target_in_s = kNudgeStages[static_cast<std::size_t>(stage_idx_)].inland_s;
        if (status == NudgeLegStatus::OceanLost) {
            inland_walked_s_ += std::clamp(actual_walked_s > 0.0 ? actual_walked_s : 0.35 * target_in_s,
                                           0.35 * target_in_s,
                                           target_in_s);
            return begin_abort_recovery();
        }
        if (status != NudgeLegStatus::Done) {
            inland_walked_s_ += std::clamp(actual_walked_s, 0.0, target_in_s);
            if (stage_idx_ == 0) {
                return begin_abort_recovery();
            }
            inland_blocked_deep_ = true;
        } else {
            inland_walked_s_ += target_in_s;
        }

        if (stage_idx_ <= 1) {
            phase_ = Phase::ApplyInlandYaw;
            const int yaw_step = (ocean_side_ == OceanSide::Left) ? 55 : -55;
            applied_yaw_dx_ += yaw_step;
            NudgeCommand cmd{};
            cmd.kind = NudgeCommandKind::CameraYaw;
            cmd.camera_yaw_dx = yaw_step;
            return cmd;
        }

        phase_ = Phase::ForwardProbe;
        NudgeCommand cmd{};
        cmd.kind = NudgeCommandKind::MoveJoystick;
        cmd.joystick_angle_rad = -kPi * 0.5;
        cmd.joystick_magnitude = walk_mag_;
        cmd.duration_s = kNudgeStages[static_cast<std::size_t>(stage_idx_)].forward_s;
        cmd.stop_if_ocean_lost = true;
        cmd.stop_on_front_ocean = true;
        return cmd;
    }

    case Phase::ApplyInlandYaw: {
        phase_ = Phase::ForwardProbe;
        NudgeCommand cmd{};
        cmd.kind = NudgeCommandKind::MoveJoystick;
        cmd.joystick_angle_rad = -kPi * 0.5;
        cmd.joystick_magnitude = walk_mag_;
        cmd.duration_s = kNudgeStages[static_cast<std::size_t>(stage_idx_)].forward_s;
        cmd.stop_if_ocean_lost = true;
        cmd.stop_on_front_ocean = true;
        return cmd;
    }

    case Phase::ForwardProbe: {
        if (status == NudgeLegStatus::OceanLost) {
            return begin_abort_recovery();
        }
        if (status == NudgeLegStatus::Done || status == NudgeLegStatus::FrontOceanReached) {
            cleared_stage_ = stage_idx_ + 1;
            if (applied_yaw_dx_ != 0) {
                phase_ = Phase::ClearUnwindYaw;
                NudgeCommand cmd{};
                cmd.kind = NudgeCommandKind::CameraYaw;
                cmd.camera_yaw_dx = -applied_yaw_dx_;
                applied_yaw_dx_ = 0;
                return cmd;
            }
            return on_step_finished(NudgeLegStatus::Done, 0.0, post_coast);
        }
        if (inland_blocked_deep_ || (stage_idx_ + 1) >= max_stages_) {
            return begin_abort_recovery();
        }
        ++stage_idx_;
        phase_ = Phase::InterStageUnhook;
        NudgeCommand cmd{};
        cmd.kind = NudgeCommandKind::MoveJoystick;
        cmd.joystick_angle_rad = back_inland_angle_rad();
        cmd.joystick_magnitude = walk_mag_;
        cmd.duration_s = 0.25;
        cmd.stop_if_ocean_lost = true;
        return cmd;
    }

    case Phase::ClearUnwindYaw: {
        bool need_seaward_return = (stage_idx_ >= 1);
        if (!need_seaward_return && post_coast != nullptr) {
            const bool off_lane_inland =
                post_coast->ocean_ratio < std::max(0.14, min_ocean_ratio_) ||
                !post_coast->steer_err_x_720.has_value() ||
                (ocean_side_ == OceanSide::Left && *post_coast->steer_err_x_720 < -85.0) ||
                (ocean_side_ == OceanSide::Right && *post_coast->steer_err_x_720 > 85.0);
            need_seaward_return = off_lane_inland;
        }
        if (need_seaward_return) {
            phase_ = Phase::ClearSeawardReturn;
            NudgeCommand cmd{};
            cmd.kind = NudgeCommandKind::MoveJoystick;
            cmd.joystick_angle_rad = (ocean_side_ == OceanSide::Left) ? (-kPi * 0.75) : (-kPi * 0.25);
            cmd.joystick_magnitude = walk_mag_;
            cmd.duration_s = (stage_idx_ >= 1) ? 1.80 : 1.20;
            cmd.stop_if_ocean_lost = false;
            cmd.stop_on_front_ocean = true;
            cmd.stop_on_shore_lane = true;
            return cmd;
        }
        phase_ = Phase::Finished;
        NudgeCommand done{};
        done.kind = NudgeCommandKind::Completed;
        done.cleared_stage = cleared_stage_;
        return done;
    }

    case Phase::ClearSeawardReturn: {
        phase_ = Phase::Finished;
        NudgeCommand done{};
        done.kind = NudgeCommandKind::Completed;
        done.cleared_stage = cleared_stage_;
        return done;
    }

    case Phase::AbortUnwindYaw: {
        if (inland_walked_s_ > 0.0) {
            phase_ = Phase::AbortSeawardReturn;
            NudgeCommand cmd{};
            cmd.kind = NudgeCommandKind::MoveJoystick;
            cmd.joystick_angle_rad = seaward_angle_rad();
            cmd.joystick_magnitude = walk_mag_;
            cmd.duration_s = std::clamp(inland_walked_s_, 0.35, 1.60);
            cmd.stop_if_ocean_lost = false;
            cmd.stop_on_front_ocean = true;
            cmd.stop_on_shore_lane = true;
            return cmd;
        }
        phase_ = Phase::Finished;
        return NudgeCommand{NudgeCommandKind::AbortedFallbackToTurn};
    }

    case Phase::AbortSeawardReturn:
    case Phase::Idle:
    case Phase::Finished:
    default:
        phase_ = Phase::Finished;
        return NudgeCommand{NudgeCommandKind::AbortedFallbackToTurn};
    }
}

double wrap_angle_deg(double angle_deg) noexcept {
    double wrapped = std::fmod(angle_deg + 180.0, 360.0);
    if (wrapped < 0.0) {
        wrapped += 360.0;
    }
    return wrapped - 180.0;
}

bool is_on_pier_ramp_deck(double x, double y) noexcept {
    return x >= kRampDeckXMin && y >= kRampDeckYMin && y <= kRampDeckYMax;
}

int pier_yaw_align_main_dx(OceanSide ocean_side,
                           double yaw_deg,
                           double px_per_deg,
                           double gain,
                           double deadband_deg,
                           double max_err_deg,
                           int max_step_dx) noexcept {
    if (ocean_side == OceanSide::None || max_step_dx <= 0) {
        return 0;
    }
    const double target_yaw = (ocean_side == OceanSide::Right) ? 0.0 : 180.0;
    const double err_deg = wrap_angle_deg(target_yaw - yaw_deg);
    if (std::abs(err_deg) <= deadband_deg || std::abs(err_deg) > max_err_deg) {
        return 0;
    }
    const int raw_dx = static_cast<int>(std::lround(err_deg * px_per_deg * gain));
    return std::clamp(raw_dx, -max_step_dx, max_step_dx);
}

std::vector<PierWaypoint> plan_main_pier_bypass_waypoints(OceanSide ocean_side,
                                                          const PierPose2D& start_pose) {
    std::vector<PierWaypoint> wps;
    const bool on_deck = is_on_pier_ramp_deck(start_pose.x, start_pose.y);
    if (on_deck) {
        wps.push_back({-50.0, 10.0});
    }

    if (ocean_side == OceanSide::Right) {
        if (start_pose.y < 110.0) {
            if (!(start_pose.y >= -95.0 && start_pose.x <= -28.0) && !on_deck) {
                wps.push_back({-52.0, -105.0});
            }
            wps.push_back({-52.0, 115.0});
        }
        wps.push_back({185.0, 245.0});
    } else if (ocean_side == OceanSide::Left) {
        if (start_pose.y > -105.0) {
            if (!(start_pose.y <= 110.0 && start_pose.x <= -28.0) && !on_deck) {
                wps.push_back({-52.0, 120.0});
            }
            wps.push_back({-52.0, -110.0});
        }
        wps.push_back({210.0, -280.0});
    }
    return wps;
}

AnalogJoystickVector pier_world_delta_to_analog_joystick(double dx_w,
                                                         double dy_w,
                                                         double yaw_deg,
                                                         bool keep_forward,
                                                         double walk_magnitude) noexcept {
    const double rad = yaw_deg * kDegToRad;
    const double c = std::cos(rad);
    const double s = std::sin(rad);
    double move_right = dx_w * c - dy_w * s;
    double move_forward = dx_w * s + dy_w * c;

    if (std::hypot(move_right, move_forward) < 1e-3) {
        return {-kPi * 0.5, 0.0};
    }

    if (keep_forward) {
        // Prevent mild yaw jitter around +-75..92 deg from collapsing diagonal bypass legs
        // into pure sideways inland marching, while keeping continuous analog steering elsewhere.
        const double heading_deg = std::atan2(move_right, move_forward) * kRadToDeg;
        const double abs_h = std::abs(heading_deg);
        if (abs_h > 67.5 && abs_h <= 92.0) {
            const double clamped_rad = ((heading_deg >= 0.0) ? 67.5 : -67.5) * kDegToRad;
            move_right = std::sin(clamped_rad);
            move_forward = std::cos(clamped_rad);
        }
    }

    const double screen_angle = std::atan2(-move_forward, move_right);
    return {screen_angle, std::clamp(walk_magnitude, 0.0, 1.0)};
}

MaskPierBypassStep compute_mask_pier_bypass_step(OceanSide ocean_side,
                                                 const PierObstacleState& pier,
                                                 const CoastlineAnalysis& coast,
                                                 bool already_passed_apex,
                                                 double walk_magnitude) noexcept {
    const double mag = std::clamp(walk_magnitude, 0.2, 1.0);
    const bool side_front = is_pier_in_side_front(pier);
    const bool in_no_go =
        pier.in_no_go_zone || pier.detected || pier.blocking_center || pier.near_feet_px >= 2500;
    // 仍在码头栈桥禁区内时严禁提前交回常规贴岸巡逻，防止放宽边界导致踩上栈桥。
    if (!in_no_go && already_passed_apex &&
        pier_return_shoreline_reacquired(coast, ocean_side, side_front, pier.total_px)) {
        return {MaskPierBypassStage::HandedOffToPatrol, {-kPi * 0.5, mag}};
    }

    if (in_no_go || !already_passed_apex || side_front) {
        // Drop forward component into pure inland strafe if the pier deck directly blocks center/feet.
        const bool hard_blocked = pier.blocking_center || pier.near_feet_px >= 2500;
        double angle = -kPi * 0.5;
        if (ocean_side == OceanSide::Left) {
            angle = hard_blocked ? 0.0 : (-kPi * 0.25);
        } else {
            angle = hard_blocked ? kPi : (-kPi * 0.75);
        }
        return {MaskPierBypassStage::InlandClearance, {angle, mag}};
    }

    const double return_angle = (ocean_side == OceanSide::Left) ? (-kPi * 0.75) : (-kPi * 0.25);
    return {MaskPierBypassStage::SeawardReturn, {return_angle, mag}};
}

bool is_inland_boundary_exceeded(const CoastalSceneSegment& scene,
                                 double ocean_ratio,
                                 double min_ocean_ratio) noexcept {
    if (ocean_ratio < min_ocean_ratio) {
        return true;
    }
    const bool grass_or_snow_wall =
        (scene.inland_grass_ratio >= 0.30 || scene.inland_snow_ratio >= 0.35) &&
        scene.beach_sand_ratio < 0.25 &&
        ocean_ratio < 0.16;
    return grass_or_snow_wall;
}

} // namespace petit::coastal
