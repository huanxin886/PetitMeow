#include "petit/coastal/coastal_contour_tracker.hpp"

#include <algorithm>
#include <cmath>

namespace petit::coastal {

bool should_contour_2d_sprint(const PatrolSprintInput& in,
                              const std::optional<Contour2DPlan>& plan) {
    if (!in.walking || !plan.has_value() || in.has_fish_candidate ||
        in.fish_confirm_streak > 0 || in.pier_seen_ticks > 0 ||
        in.turn_in_place || in.stall_ticks > 0) {
        return false;
    }
    const double min_ocean = in.currently_sprinting ? 0.14 : 0.18;
    const double max_corridor = in.currently_sprinting ? 0.28 : 0.18;
    if (in.ocean_ratio < min_ocean || in.ahead_corridor_ratio >= max_corridor) {
        return false;
    }
    const double max_dist = in.currently_sprinting ? 150.0 : 110.0;
    if (plan->dist_to_lane_px > max_dist) {
        return false;
    }
    const double max_bearing = in.currently_sprinting ? 18.0 : 12.0;
    const double max_preview = in.currently_sprinting ? 25.0 : 18.0;
    if (std::abs(plan->bearing_deg) > max_bearing ||
        std::abs(plan->preview_bearing_deg) > max_preview) {
        return false;
    }
    if (!in.currently_sprinting && in.straight_patrol_ticks < 5) {
        return false;
    }
    return true;
}

bool should_legacy_patrol_sprint(const PatrolSprintInput& in,
                                 std::optional<double> err_x_720) {
    if (!in.walking || in.has_fish_candidate || in.fish_confirm_streak > 0 ||
        in.pier_seen_ticks > 0 || in.turn_in_place || in.stall_ticks > 0) {
        return false;
    }
    const double min_ocean = in.currently_sprinting ? 0.14 : 0.18;
    const double max_corridor = in.currently_sprinting ? 0.28 : 0.18;
    if (in.ocean_ratio < min_ocean || in.ahead_corridor_ratio >= max_corridor) {
        return false;
    }
    if (!in.currently_sprinting && in.straight_patrol_ticks < 3) {
        return false;
    }
    if (!err_x_720.has_value()) {
        return true;
    }
    const double err_limit = in.currently_sprinting ? 125.0 : 95.0;
    return std::abs(*err_x_720) <= err_limit;
}

CoastalContourTracker::CoastalContourTracker(PatrolTrackerConfig cfg) : cfg_(cfg) {}

void CoastalContourTracker::reset(OceanSide active_side) noexcept {
    active_side_ = active_side;
    last_bearing_deg_ = 0.0;
    last_err_x_720_ = 0.0;
    straight_ticks_ = 0;
    sprinting_ = false;
}

Image CoastalContourTracker::apply_mobile_hud_mask(const ImageView& raw_mask_small,
                                                   const CoordMapper* mapper) {
    if (raw_mask_small.empty() || raw_mask_small.channels() != 1) {
        return Image::from_view(raw_mask_small);
    }
    const Image valid_hud = build_hud_valid_mask_small(
        raw_mask_small.width(), raw_mask_small.height(), /*bazaar_layout=*/false, mapper);
    Image out = Image::from_view(raw_mask_small);
    if (valid_hud.empty()) {
        return out;
    }
    for (int y = 0; y < out.height(); ++y) {
        std::uint8_t* dst = out.row(y);
        const std::uint8_t* hud = valid_hud.row(y);
        for (int x = 0; x < out.width(); ++x) {
            if (hud[x] == 0) {
                dst[x] = 0;
            }
        }
    }
    return out;
}

CoastalPatrolDecision CoastalContourTracker::step_from_masks(
    const ImageView& steer_ocean_mask_small,
    const ImageView& pier_mask_small,
    const CoastalPatrolContext& ctx) {
    CoastalPatrolDecision out{};
    if (steer_ocean_mask_small.empty() || steer_ocean_mask_small.channels() != 1) {
        sprinting_ = false;
        straight_ticks_ = 0;
        return out;
    }

    if (active_side_ == OceanSide::None) {
        active_side_ = detect_ocean_side(steer_ocean_mask_small);
    }
    out.coast = analyze_coastline(steer_ocean_mask_small, active_side_, cfg_.legacy_offset_px_720);
    if (active_side_ == OceanSide::None && out.coast.side != OceanSide::None) {
        active_side_ = out.coast.side;
    }
    out.ocean_side = active_side_;
    out.ocean_ratio = out.coast.ocean_ratio;
    out.ocean_lost = (active_side_ == OceanSide::None || out.ocean_ratio < 0.03);
    if (out.ocean_lost) {
        sprinting_ = false;
        straight_ticks_ = 0;
        return out;
    }

    // Concave-bay override takes precedence only when the immediate forward corridor is blocked
    // by 90-degree deep water, forcing an inland pivot before the player walks into surf.
    const bool concave_corridor_blocked =
        (out.coast.ahead_corridor_water_ratio >= 0.45 && out.coast.front_ocean_ratio >= 0.58) ||
        (out.coast.ahead_corridor_water_ratio >= 0.35 && out.coast.front_ocean_ratio >= 0.58 &&
         out.coast.inward_bend_px >= 240.0);

    if (cfg_.use_contour_2d && !concave_corridor_blocked) {
        out.plan_2d = plan_coastal_contour_2d(steer_ocean_mask_small,
                                              active_side_,
                                              pier_mask_small,
                                              cfg_.desired_offset_px_720,
                                              cfg_.lookahead_px_720,
                                              cfg_.preview_px_720,
                                              cfg_.player_x_720,
                                              cfg_.player_y_720);
    }

    if (out.plan_2d.has_value()) {
        out.used_contour_2d = true;
        const Contour2DSteerStep st =
            contour_2d_steer_step(active_side_, out.plan_2d->bearing_deg, last_bearing_deg_);
        last_bearing_deg_ = out.plan_2d->bearing_deg;
        out.need_pivot = st.need_pivot;
        out.turning_seaward = st.turning_seaward;
        out.camera_yaw_dx = st.dx;

        const bool straight_now = !st.need_pivot && ctx.stall_ticks == 0 &&
                                  std::abs(out.plan_2d->bearing_deg) <= 14.0 &&
                                  std::abs(out.plan_2d->preview_bearing_deg) <= 20.0;
        straight_ticks_ = straight_now ? (straight_ticks_ + 1) : 0;

        PatrolSprintInput sp_in{};
        sp_in.walking = ctx.walking && !st.need_pivot;
        sp_in.ocean_ratio = out.ocean_ratio;
        sp_in.ahead_corridor_ratio = out.coast.ahead_corridor_water_ratio;
        sp_in.has_fish_candidate = ctx.has_fish_candidate;
        sp_in.fish_confirm_streak = ctx.fish_confirm_streak;
        sp_in.pier_seen_ticks = ctx.pier_seen_ticks;
        sp_in.turn_in_place = st.need_pivot;
        sp_in.stall_ticks = ctx.stall_ticks;
        sp_in.currently_sprinting = sprinting_;
        sp_in.straight_patrol_ticks = straight_ticks_;
        sprinting_ = should_contour_2d_sprint(sp_in, out.plan_2d);
    } else {
        const double raw_err = out.coast.steer_err_x_720.value_or(0.0);
        const double adj_err = apply_concave_bay_steering(active_side_,
                                                          raw_err,
                                                          out.coast.front_ocean_ratio,
                                                          out.coast.ahead_corridor_water_ratio,
                                                          out.coast.inward_bend_px);
        const Contour2DSteerStep st = legacy_1d_steer_step(active_side_, adj_err, last_err_x_720_);
        last_err_x_720_ = adj_err;
        out.need_pivot = st.need_pivot;
        out.turning_seaward = st.turning_seaward;
        out.camera_yaw_dx = st.dx;

        const bool straight_now = !st.need_pivot && ctx.stall_ticks == 0 && std::abs(adj_err) <= 95.0;
        straight_ticks_ = straight_now ? (straight_ticks_ + 1) : 0;

        PatrolSprintInput sp_in{};
        sp_in.walking = ctx.walking && !st.need_pivot;
        sp_in.ocean_ratio = out.ocean_ratio;
        sp_in.ahead_corridor_ratio = out.coast.ahead_corridor_water_ratio;
        sp_in.has_fish_candidate = ctx.has_fish_candidate;
        sp_in.fish_confirm_streak = ctx.fish_confirm_streak;
        sp_in.pier_seen_ticks = ctx.pier_seen_ticks;
        sp_in.turn_in_place = st.need_pivot;
        sp_in.stall_ticks = ctx.stall_ticks;
        sp_in.currently_sprinting = sprinting_;
        sp_in.straight_patrol_ticks = straight_ticks_;
        sprinting_ = should_legacy_patrol_sprint(sp_in, adj_err);
    }

    out.sprinting = sprinting_;
    out.straight_patrol_ticks = straight_ticks_;
    out.joystick_angle_rad = -VirtualJoystick::kPi * 0.5;
    if (!ctx.walking || out.need_pivot) {
        out.joystick_magnitude = 0.0;
    } else {
        out.joystick_magnitude = sprinting_ ? cfg_.sprint_joystick_mag : cfg_.walk_joystick_mag;
    }
    return out;
}

CoastalPatrolDecision CoastalContourTracker::step_from_frame(
    const ImageView& frame_bgr,
    const CoordMapper* mapper,
    const CoastalPatrolContext& ctx,
    const CoastalSegmenterAI* optional_seg_ai) {
    if (frame_bgr.empty()) {
        sprinting_ = false;
        straight_ticks_ = 0;
        return {};
    }

    Image ocean_small;
    Image pier_small;
    if (optional_seg_ai != nullptr && optional_seg_ai->ready()) {
        const CoastalSceneSegment seg = segment_coastal_scene(frame_bgr, optional_seg_ai, mapper);
        ocean_small = apply_mobile_hud_mask(seg.ocean.mask_small.view(), mapper);
        pier_small = seg.pier_mask_small;
    } else {
        const OceanSegmentResult static_ocean = segment_open_ocean(frame_bgr, mapper);
        ocean_small = apply_mobile_hud_mask(static_ocean.mask_small.view(), mapper);
        pier_small = segment_wooden_pier(frame_bgr, ocean_small.view());
    }

    const Image steer_mask = extend_ocean_with_surf(frame_bgr, ocean_small.view(), pier_small.view());
    return step_from_masks(steer_mask.view(), pier_small.view(), ctx);
}

} // namespace petit::coastal
