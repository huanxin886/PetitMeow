#include "petit/coastal/coastal_contour_tracker.hpp"

#include <algorithm>
#include <cmath>
#include <vector>

namespace petit::coastal {

const char* coastal_ocean_lost_reason_to_string(CoastalOceanLostReason reason) noexcept {
    switch (reason) {
    case CoastalOceanLostReason::None: return "none";
    case CoastalOceanLostReason::EmptyMask: return "empty_mask";
    case CoastalOceanLostReason::SideUnknown: return "side_unknown";
    case CoastalOceanLostReason::LowOceanRatio: return "low_ocean_ratio";
    case CoastalOceanLostReason::HorizonOnlyInlandDrift: return "horizon_only_inland_drift";
    case CoastalOceanLostReason::InlandNoWater: return "inland_no_water";
    }
    return "none";
}

const char* coastal_boundary_alert_to_string(CoastalBoundaryAlert alert) noexcept {
    switch (alert) {
    case CoastalBoundaryAlert::None: return "none";
    case CoastalBoundaryAlert::TooCloseToWater: return "too_close_to_water";
    case CoastalBoundaryAlert::DriftedInland: return "drifted_inland";
    case CoastalBoundaryAlert::PierNoGoZone: return "pier_no_go_zone";
    case CoastalBoundaryAlert::InlandGrassOrSnow: return "inland_grass_or_snow";
    case CoastalBoundaryAlert::OceanLost: return "ocean_lost";
    }
    return "none";
}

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
    ocean_lost_streak_ = 0;
    sprinting_ = false;
}

namespace {

// 将完全被海面包围的移动端 HUD 挖空矩形（左上备忘录、左下摇杆、右下动作钮）还原为海面，
// 使左右对称宽度的海面在 analyze_coastline 下得到一致的 ocean_ratio 与回轨归岸判定；
// 若 HUD 位于干沙滩/陆地上（邻边无海面），严格保持为 0，零假海面回渗。
Image restore_ocean_hud_cutouts(const ImageView& ocean_mask) {
    if (ocean_mask.empty() || ocean_mask.channels() != 1) {
        return {};
    }
    const int w = ocean_mask.width();
    const int h = ocean_mask.height();
    if (w < 64 || h < 48) {
        return {};
    }
    const double sx = static_cast<double>(w) / 1280.0;
    const double sy = static_cast<double>(h) / 720.0;
    const int top_y = std::clamp(static_cast<int>(std::lround(90.0 * sy)), 0, h - 1);
    const int tl_x = std::clamp(static_cast<int>(std::lround(335.0 * sx)), 1, w - 1);
    const int tl_y = std::clamp(static_cast<int>(std::lround(245.0 * sy)), top_y + 1, h - 1);
    const int bl_x = std::clamp(static_cast<int>(std::lround(390.0 * sx)), 1, w - 1);
    const int bl_y = std::clamp(static_cast<int>(std::lround(405.0 * sy)), 1, h - 1);
    const int br_x = std::clamp(static_cast<int>(std::lround(960.0 * sx)), 1, w - 1);
    const int br_y = std::clamp(static_cast<int>(std::lround(520.0 * sy)), 1, h - 1);

    Image out;
    auto maybe_fill = [&](int rx0, int ry0, int rx1, int ry1, bool check_l, bool check_r, bool check_t, bool check_b) {
        if (rx1 <= rx0 || ry1 <= ry0) {
            return;
        }
        const ImageView cur = out.empty() ? ocean_mask : out.view();
        const Rect box{rx0, ry0, rx1 - rx0, ry1 - ry0};
        const int area = box.area();
        if (area <= 0 || count_nonzero(cur, box) * 50 > area) {
            return;
        }
        int total = 0;
        int hit = 0;
        if (check_r && rx1 < w) {
            const int x_end = std::min(w, rx1 + 2);
            for (int y = ry0; y < ry1; ++y) {
                ++total;
                const std::uint8_t* r = cur.row(y);
                for (int x = rx1; x < x_end; ++x) {
                    if (r[x] != 0) {
                        ++hit;
                        break;
                    }
                }
            }
        }
        if (check_l && rx0 > 0) {
            const int x_beg = std::max(0, rx0 - 2);
            for (int y = ry0; y < ry1; ++y) {
                ++total;
                const std::uint8_t* r = cur.row(y);
                for (int x = x_beg; x < rx0; ++x) {
                    if (r[x] != 0) {
                        ++hit;
                        break;
                    }
                }
            }
        }
        if (check_b && ry1 < h) {
            const int y_end = std::min(h, ry1 + 2);
            for (int x = rx0; x < rx1; ++x) {
                ++total;
                for (int y = ry1; y < y_end; ++y) {
                    if (cur.row(y)[x] != 0) {
                        ++hit;
                        break;
                    }
                }
            }
        }
        if (check_t && ry0 > 0) {
            const int y_beg = std::max(0, ry0 - 2);
            for (int x = rx0; x < rx1; ++x) {
                ++total;
                for (int y = y_beg; y < ry0; ++y) {
                    if (cur.row(y)[x] != 0) {
                        ++hit;
                        break;
                    }
                }
            }
        }
        if (total > 0 && hit * 100 >= total * 55) {
            if (out.empty()) {
                out = Image::from_view(ocean_mask);
            }
            for (int y = ry0; y < ry1; ++y) {
                std::uint8_t* r = out.row(y);
                for (int x = rx0; x < rx1; ++x) {
                    r[x] = 255;
                }
            }
        }
    };

    maybe_fill(0, top_y, tl_x, tl_y, false, true, false, true);
    maybe_fill(0, bl_y, std::min(w, bl_x + 1), h, false, true, true, false);
    maybe_fill(br_x, br_y, w, h, true, false, true, false);
    return out;
}

// 计算含已验证连通赶海浅滩的近岸有效水线距（扣除角色中心对称圆盘，L/R 严格镜像对称），
// 防止海葵浅滩上 raw_ocean_dist_px 虚高掩盖紧贴深水落差 (gdist<=50px) 的真实水线距。
double compute_tidal_water_dist_px(const ImageView& ocean_mask,
                                   const ImageView& tidal_mask,
                                   double fallback_dist_px) {
    if (ocean_mask.empty() || ocean_mask.channels() != 1 ||
        tidal_mask.empty() || tidal_mask.channels() != 1) {
        return fallback_dist_px;
    }
    const int w = ocean_mask.width();
    const int h = ocean_mask.height();
    if (w < 16 || h < 16 || tidal_mask.width() != w || tidal_mask.height() != h) {
        return fallback_dist_px;
    }
    const double sx = static_cast<double>(w) / 1280.0;
    const double sy = static_cast<double>(h) / 720.0;
    const double scale = 0.5 * (sx + sy);
    if (scale <= 1e-6) {
        return fallback_dist_px;
    }

    Image merged(w, h, 1, 0);
    int nz = 0;
    for (int y = 0; y < h; ++y) {
        const std::uint8_t* orow = ocean_mask.row(y);
        const std::uint8_t* trow = tidal_mask.row(y);
        std::uint8_t* drow = merged.row(y);
        for (int x = 0; x < w; ++x) {
            if (orow[x] != 0 || trow[x] != 0) {
                drow[x] = 255;
                ++nz;
            }
        }
    }
    if (nz <= 0) {
        return fallback_dist_px;
    }

    // scene.tidal_mask_small 已完成 8-连通浅滩校验，仅扣除角色躯干核心小圆避免误抹紧贴脚边的窄浅滩带（L/R 对称）。
    const int avatar_cx = w / 2;
    const int avatar_cy = static_cast<int>(static_cast<double>(h) * 0.58);
    const int avatar_r = std::max(4, static_cast<int>(static_cast<double>(w) * 0.022));
    const int avatar_r2 = avatar_r * avatar_r;
    const int y0 = std::max(0, avatar_cy - avatar_r);
    const int y1 = std::min(h - 1, avatar_cy + avatar_r);
    const int x0 = std::max(0, avatar_cx - avatar_r);
    const int x1 = std::min(w - 1, avatar_cx + avatar_r);
    for (int y = y0; y <= y1; ++y) {
        const int dy = y - avatar_cy;
        std::uint8_t* mr = merged.row(y);
        for (int x = x0; x <= x1; ++x) {
            const int dx = x - avatar_cx;
            if (dx * dx + dy * dy <= avatar_r2) {
                mr[x] = 0;
            }
        }
    }

    const std::vector<float> edt = compute_edt_l2(merged.view());
    if (edt.size() != static_cast<std::size_t>(w * h)) {
        return fallback_dist_px;
    }
    const int p_ix = std::clamp(static_cast<int>(std::lround(640.0 * sx)), 0, w - 1);
    const int p_iy = std::clamp(static_cast<int>(std::lround(420.0 * sy)), 0, h - 1);
    const int feet_iy = std::clamp(static_cast<int>(std::lround(472.0 * sy)), 0, h - 1);
    const double chest_dist_px = static_cast<double>(edt[static_cast<std::size_t>(p_iy * w + p_ix)]) / scale;
    const double feet_dist_px = static_cast<double>(edt[static_cast<std::size_t>(feet_iy * w + p_ix)]) / scale;
    return std::min(fallback_dist_px, std::min(chest_dist_px, feet_dist_px));
}

} // namespace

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

CoastalPatrolDecision CoastalContourTracker::evaluate_masks_core(
    const ImageView& steer_ocean_mask_small,
    const ImageView& pier_mask_small,
    const CoastalPatrolContext& ctx,
    bool used_onnx,
    CoastalSegFallbackReason fb_reason,
    double inland_grass_ratio,
    double inland_snow_ratio,
    double beach_sand_ratio) {
    CoastalPatrolDecision out{};
    out.used_coastal_seg_onnx = used_onnx;
    out.seg_fallback_reason = fb_reason;
    out.inland_grass_ratio = inland_grass_ratio;
    out.inland_snow_ratio = inland_snow_ratio;
    out.beach_sand_ratio = beach_sand_ratio;

    const double effective_offset_px =
        cfg_.prefer_tight_shore_1d
            ? std::clamp(cfg_.desired_offset_px_720, 40.0, 75.0)
            : cfg_.desired_offset_px_720;
    const double analyze_1d_offset_px =
        cfg_.prefer_tight_shore_1d ? effective_offset_px : cfg_.legacy_offset_px_720;
    out.recommended_offset_px_720 = effective_offset_px;

    if (steer_ocean_mask_small.empty() || steer_ocean_mask_small.channels() != 1) {
        sprinting_ = false;
        straight_ticks_ = 0;
        ++ocean_lost_streak_;
        out.ocean_lost = true;
        out.ocean_lost_streak = ocean_lost_streak_;
        out.ocean_lost_confirmed = (ocean_lost_streak_ >= std::max(1, cfg_.ocean_lost_confirm_ticks));
        out.ocean_lost_reason = CoastalOceanLostReason::EmptyMask;
        out.inland_boundary_risk = (inland_grass_ratio >= 0.22 || inland_snow_ratio >= 0.28);
        out.boundary_alert = CoastalBoundaryAlert::OceanLost;
        return out;
    }

    const Image restored_ocean = restore_ocean_hud_cutouts(steer_ocean_mask_small);
    const ImageView eval_ocean_mask = restored_ocean.empty() ? steer_ocean_mask_small : restored_ocean.view();

    if (active_side_ == OceanSide::None) {
        active_side_ = detect_ocean_side(eval_ocean_mask);
    }
    out.coast = analyze_coastline(eval_ocean_mask, active_side_, analyze_1d_offset_px);
    if (active_side_ == OceanSide::None && out.coast.side != OceanSide::None) {
        active_side_ = out.coast.side;
    }
    out.ocean_side = active_side_;
    out.ocean_ratio = out.coast.ocean_ratio;
    out.ahead_corridor_water_ratio = out.coast.ahead_corridor_water_ratio;
    out.horizon_ocean_visible = (out.coast.horizon_ocean_ratio >= 0.08);
    out.pier = analyze_pier_obstacle(pier_mask_small);
    out.pier_in_no_go_zone = out.pier.in_no_go_zone;

    const double min_ocean_ratio = std::max(0.005, cfg_.min_ocean_ratio);
    out.ocean_lost = (active_side_ == OceanSide::None || out.ocean_ratio < min_ocean_ratio);
    if (out.ocean_lost) {
        sprinting_ = false;
        straight_ticks_ = 0;
        ++ocean_lost_streak_;
        out.ocean_lost_streak = ocean_lost_streak_;
        out.ocean_lost_confirmed = (ocean_lost_streak_ >= std::max(1, cfg_.ocean_lost_confirm_ticks));
        out.inland_boundary_risk = (inland_grass_ratio >= 0.22 || inland_snow_ratio >= 0.28);
        if (out.horizon_ocean_visible) {
            out.ocean_lost_reason = CoastalOceanLostReason::HorizonOnlyInlandDrift;
        } else if (active_side_ == OceanSide::None && out.ocean_ratio >= min_ocean_ratio) {
            out.ocean_lost_reason = CoastalOceanLostReason::SideUnknown;
        } else if ((out.ocean_ratio < 0.03 &&
                    (inland_grass_ratio >= 0.25 || inland_snow_ratio >= 0.30)) ||
                   (out.ocean_ratio < 0.015 &&
                    (inland_grass_ratio >= 0.20 || inland_snow_ratio >= 0.25 || beach_sand_ratio < 0.25))) {
            out.ocean_lost_reason = CoastalOceanLostReason::InlandNoWater;
        } else {
            out.ocean_lost_reason = CoastalOceanLostReason::LowOceanRatio;
        }
        out.boundary_alert = CoastalBoundaryAlert::OceanLost;
        return out;
    }

    ocean_lost_streak_ = 0;
    out.ocean_lost_streak = 0;
    out.ocean_lost_confirmed = false;
    out.ocean_lost_reason = CoastalOceanLostReason::None;

    // 凹湾门控：仅在脚前直行走廊与前方海面同时被深水封死时强制退回内陆原地过弯，防止直冲入海。
    const bool concave_corridor_blocked =
        (out.coast.ahead_corridor_water_ratio >= 0.45 && out.coast.front_ocean_ratio >= 0.58) ||
        (out.coast.ahead_corridor_water_ratio >= 0.35 && out.coast.front_ocean_ratio >= 0.58 &&
         out.coast.inward_bend_px >= 240.0);
    out.corridor_blocked_by_water =
        concave_corridor_blocked || (out.coast.ahead_corridor_water_ratio >= 0.45);

    if (cfg_.use_contour_2d && !concave_corridor_blocked) {
        out.plan_2d = plan_coastal_contour_2d(steer_ocean_mask_small,
                                              active_side_,
                                              pier_mask_small,
                                              effective_offset_px,
                                              cfg_.lookahead_px_720,
                                              cfg_.preview_px_720,
                                              cfg_.player_x_720,
                                              cfg_.player_y_720);
    }

    const int eff_pier_ticks = std::max(ctx.pier_seen_ticks, out.pier_in_no_go_zone ? 1 : 0);
    if (out.plan_2d.has_value()) {
        out.used_contour_2d = true;
        const Contour2DSteerStep st =
            contour_2d_steer_step(active_side_, out.plan_2d->bearing_deg, last_bearing_deg_);
        last_bearing_deg_ = out.plan_2d->bearing_deg;
        out.need_pivot = st.need_pivot;
        out.turning_seaward = st.turning_seaward;
        out.camera_yaw_dx = st.dx;

        out.target_heading_deg = out.plan_2d->bearing_deg;
        out.inland_drift_px_720 = out.plan_2d->signed_offset_err_px_720;
        out.walkable_corridor_width_px_720 = out.plan_2d->ahead_walkable_width_px_720;
        out.too_close_to_water =
            (out.plan_2d->player_ocean_dist_px < cfg_.min_safe_water_dist_px_720) ||
            (out.coast.feet_water_ratio >= 0.35);
        // 76px 内禁止触发向海收敛压弯，避免贴岸或浅滩边缘把角色顶进深水空气墙。
        const double eff_converge_dist_px =
            std::max(76.0, std::min(cfg_.inland_converge_dist_px_720, effective_offset_px + 28.0));
        out.should_converge_seaward =
            !out.pier_in_no_go_zone && !out.too_close_to_water &&
            (out.plan_2d->player_ocean_dist_px > eff_converge_dist_px);

        const bool straight_now = !st.need_pivot && ctx.stall_ticks == 0 &&
                                  !out.pier_in_no_go_zone &&
                                  std::abs(out.plan_2d->bearing_deg) <= 14.0 &&
                                  std::abs(out.plan_2d->preview_bearing_deg) <= 20.0;
        straight_ticks_ = straight_now ? (straight_ticks_ + 1) : 0;

        PatrolSprintInput sp_in{};
        sp_in.walking = ctx.walking && !st.need_pivot;
        sp_in.ocean_ratio = out.ocean_ratio;
        sp_in.ahead_corridor_ratio = out.coast.ahead_corridor_water_ratio;
        sp_in.has_fish_candidate = ctx.has_fish_candidate;
        sp_in.fish_confirm_streak = ctx.fish_confirm_streak;
        sp_in.pier_seen_ticks = eff_pier_ticks;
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

        // analyze_coastline 约定：左海偏内陆时 err<0，右海偏内陆时 err>0，乘以 seaward_sign 后 >0 恒表示偏离内陆。
        const double seaward_sign = (active_side_ == OceanSide::Left) ? -1.0 : 1.0;
        out.inland_drift_px_720 = adj_err * seaward_sign;
        out.target_heading_deg = std::clamp(
            std::atan2(adj_err, std::max(40.0, cfg_.lookahead_px_720)) * (180.0 / VirtualJoystick::kPi),
            -90.0,
            90.0);
        out.walkable_corridor_width_px_720 =
            out.corridor_blocked_by_water
                ? 0.0
                : std::max(0.0, analyze_1d_offset_px + out.inland_drift_px_720);
        out.too_close_to_water =
            (out.coast.feet_water_ratio >= 0.35) ||
            (out.coast.ahead_corridor_water_ratio >= 0.35) ||
            (out.inland_drift_px_720 < -(analyze_1d_offset_px - cfg_.min_safe_water_dist_px_720));
        out.should_converge_seaward =
            !out.pier_in_no_go_zone && !out.too_close_to_water && !out.corridor_blocked_by_water &&
            (out.inland_drift_px_720 > std::max(35.0, cfg_.inland_converge_dist_px_720 - analyze_1d_offset_px));

        const bool straight_now =
            !st.need_pivot && ctx.stall_ticks == 0 && !out.pier_in_no_go_zone && std::abs(adj_err) <= 95.0;
        straight_ticks_ = straight_now ? (straight_ticks_ + 1) : 0;

        PatrolSprintInput sp_in{};
        sp_in.walking = ctx.walking && !st.need_pivot;
        sp_in.ocean_ratio = out.ocean_ratio;
        sp_in.ahead_corridor_ratio = out.coast.ahead_corridor_water_ratio;
        sp_in.has_fish_candidate = ctx.has_fish_candidate;
        sp_in.fish_confirm_streak = ctx.fish_confirm_streak;
        sp_in.pier_seen_ticks = eff_pier_ticks;
        sp_in.turn_in_place = st.need_pivot;
        sp_in.stall_ticks = ctx.stall_ticks;
        sp_in.currently_sprinting = sprinting_;
        sp_in.straight_patrol_ticks = straight_ticks_;
        sprinting_ = should_legacy_patrol_sprint(sp_in, adj_err);
    }

    // 推荐贴岸移动方向角（保留 joystick_angle_rad=-PI/2 兼容旧测，推荐角供主巡逻闭环平滑收海/避水/绕码头）。
    constexpr double kFwdAngle = -VirtualJoystick::kPi * 0.5;
    out.recommended_move_angle_rad = kFwdAngle;
    if (out.pier_in_no_go_zone) {
        const bool hard_pier = out.pier.blocking_center || out.pier.near_feet_px >= 2500;
        if (active_side_ == OceanSide::Left) {
            out.recommended_move_angle_rad = hard_pier ? 0.0 : (-VirtualJoystick::kPi * 0.25);
        } else {
            out.recommended_move_angle_rad = hard_pier ? VirtualJoystick::kPi : (-VirtualJoystick::kPi * 0.75);
        }
    } else if (out.too_close_to_water) {
        constexpr double kAvoidWaterRad = 0.4363323129985824; // 25° 温和向陆避踩水
        out.recommended_move_angle_rad =
            (active_side_ == OceanSide::Left) ? (kFwdAngle + kAvoidWaterRad) : (kFwdAngle - kAvoidWaterRad);
    } else if (out.should_converge_seaward) {
        // 偏离贴海轨或遇向海侧外拐凸弯时同步加大向海收敛角（上限 44°），防止高速巡逻沿切线甩上干沙滩。
        const double seaward_b =
            (active_side_ == OceanSide::Left) ? (-out.target_heading_deg) : out.target_heading_deg;
        const double bend_boost_rad =
            (seaward_b > 16.0) ? std::clamp((seaward_b - 16.0) * 0.0085, 0.0, 0.24) : 0.0;
        const double pull_rad = std::clamp(
            0.22 + std::max(0.0, out.inland_drift_px_720) / 220.0 + bend_boost_rad,
            0.24, 0.768);
        out.recommended_move_angle_rad =
            (active_side_ == OceanSide::Left) ? (kFwdAngle - pull_rad) : (kFwdAngle + pull_rad);
    }

    const double est_ocean_dist_px =
        out.plan_2d.has_value() ? out.plan_2d->player_ocean_dist_px
                                : std::max(0.0, analyze_1d_offset_px + out.inland_drift_px_720);
    const bool grass_risk =
        (inland_grass_ratio >= 0.25) &&
        (out.inland_drift_px_720 > 25.0 || out.ocean_ratio < 0.14 ||
         est_ocean_dist_px > cfg_.inland_converge_dist_px_720);
    const bool snow_risk =
        (inland_snow_ratio >= 0.32) &&
        (out.inland_drift_px_720 > 25.0 || out.ocean_ratio < 0.14 ||
         est_ocean_dist_px > cfg_.inland_converge_dist_px_720);
    const bool deep_inland_risk =
        (est_ocean_dist_px > cfg_.max_inland_drift_px_720) && (beach_sand_ratio < 0.25) &&
        (inland_grass_ratio >= 0.15 || inland_snow_ratio >= 0.20);
    out.inland_boundary_risk = grass_risk || snow_risk || deep_inland_risk;

    if (out.pier_in_no_go_zone) {
        out.boundary_alert = CoastalBoundaryAlert::PierNoGoZone;
    } else if (out.too_close_to_water) {
        out.boundary_alert = CoastalBoundaryAlert::TooCloseToWater;
    } else if (out.inland_boundary_risk) {
        out.boundary_alert = CoastalBoundaryAlert::InlandGrassOrSnow;
    } else if (out.should_converge_seaward) {
        out.boundary_alert = CoastalBoundaryAlert::DriftedInland;
    } else {
        out.boundary_alert = CoastalBoundaryAlert::None;
    }

    out.sprinting = sprinting_;
    out.straight_patrol_ticks = straight_ticks_;
    out.joystick_angle_rad = kFwdAngle;
    if (!ctx.walking || out.need_pivot) {
        out.joystick_magnitude = 0.0;
    } else {
        out.joystick_magnitude = sprinting_ ? cfg_.sprint_joystick_mag : cfg_.walk_joystick_mag;
    }
    return out;
}

CoastalPatrolDecision CoastalContourTracker::step_from_masks(
    const ImageView& steer_ocean_mask_small,
    const ImageView& pier_mask_small,
    const CoastalPatrolContext& ctx) {
    return evaluate_masks_core(steer_ocean_mask_small,
                               pier_mask_small,
                               ctx,
                               /*used_onnx=*/false,
                               CoastalSegFallbackReason::ModelNotReady,
                               /*inland_grass_ratio=*/0.0,
                               /*inland_snow_ratio=*/0.0,
                               /*beach_sand_ratio=*/0.0);
}

CoastalPatrolDecision CoastalContourTracker::step_from_scene(
    const CoastalSceneSegment& scene,
    const ImageView& steer_mask_small,
    const CoastalPatrolContext& ctx,
    const CoordMapper* mapper) {
    Image masked_ocean_owned;
    Image masked_pier_owned;
    ImageView steer_v = steer_mask_small;
    ImageView pier_v = scene.pier_mask_small.view();

    if (steer_v.empty()) {
        masked_ocean_owned = apply_mobile_hud_mask(scene.ocean.mask_small.view(), mapper);
        steer_v = masked_ocean_owned.view();
        if (!pier_v.empty() && mapper != nullptr) {
            masked_pier_owned = apply_mobile_hud_mask(pier_v, mapper);
            pier_v = masked_pier_owned.view();
        }
    }

    const bool used_onnx = scene.used_coastal_seg_onnx || scene.from_onnx;
    const CoastalSegFallbackReason fb_reason =
        used_onnx ? CoastalSegFallbackReason::None : scene.fallback_reason;
    CoastalPatrolDecision dec = evaluate_masks_core(steer_v,
                                                    pier_v,
                                                    ctx,
                                                    used_onnx,
                                                    fb_reason,
                                                    scene.inland_grass_ratio,
                                                    scene.inland_snow_ratio,
                                                    scene.beach_sand_ratio);
    // 站在已确认的连通赶海浅滩上（且非高草/高雪内陆）时，深海暂出视野属低占比失海而非误入内陆。
    if (dec.ocean_lost &&
        dec.ocean_lost_reason == CoastalOceanLostReason::InlandNoWater &&
        scene.inland_grass_ratio < 0.20 && scene.inland_snow_ratio < 0.25 &&
        (scene.on_tidal_flat || scene.tidal_ratio >= 0.05)) {
        dec.ocean_lost_reason = CoastalOceanLostReason::LowOceanRatio;
    }
    // 海葵连通浅滩保护：统一取含浅水带的有效水线距 eff_tidal_dist <= 84px 时严禁向海收敛压弯，
    // 紧贴深水落差 (<=50px) 时保持直行或温和向陆保通（L/R 严格镜像对称），根治浅滩顶死深水空气墙。
    if (!dec.ocean_lost && scene.on_tidal_flat && !dec.pier_in_no_go_zone && !dec.too_close_to_water) {
        const double raw_dist_px =
            dec.plan_2d.has_value()
                ? dec.plan_2d->player_ocean_dist_px
                : std::max(0.0, dec.recommended_offset_px_720 + dec.inland_drift_px_720);
        const double eff_tidal_dist =
            compute_tidal_water_dist_px(steer_v, scene.tidal_mask_small.view(), raw_dist_px);
        if (eff_tidal_dist <= 84.0) {
            constexpr double kFwdAngle = -VirtualJoystick::kPi * 0.5;
            dec.should_converge_seaward = false;
            if (dec.boundary_alert == CoastalBoundaryAlert::DriftedInland) {
                dec.boundary_alert = CoastalBoundaryAlert::None;
            }
            dec.recommended_move_angle_rad = kFwdAngle;
            if (eff_tidal_dist <= 50.0 && dec.ocean_side != OceanSide::None && raw_dist_px >= 110.0) {
                constexpr double kTidalWallClearanceRad = 0.08726646259971647; // 5° 微向陆保通角
                dec.recommended_move_angle_rad =
                    (dec.ocean_side == OceanSide::Left)
                        ? (kFwdAngle + kTidalWallClearanceRad)
                        : (kFwdAngle - kTidalWallClearanceRad);
            }
        }
    }
    return dec;
}

CoastalPatrolDecision CoastalContourTracker::step_from_frame(
    const ImageView& frame_bgr,
    const CoordMapper* mapper,
    const CoastalPatrolContext& ctx,
    const CoastalSegmenterAI* optional_seg_ai,
    bool allow_onnx) {
    if (frame_bgr.empty()) {
        sprinting_ = false;
        straight_ticks_ = 0;
        CoastalPatrolDecision empty_out{};
        empty_out.seg_fallback_reason = allow_onnx ? CoastalSegFallbackReason::ModelNotReady
                                                   : CoastalSegFallbackReason::OnnxDisabled;
        empty_out.ocean_lost_reason = CoastalOceanLostReason::EmptyMask;
        empty_out.boundary_alert = CoastalBoundaryAlert::OceanLost;
        return empty_out;
    }

    // 统一经由 segment_coastal_scene，杜绝 ONNX 与无 ONNX 路径分叉；白浪扩展后再做一次 HUD 遮罩防边缘回渗。
    const CoastalSceneSegment scene = segment_coastal_scene(frame_bgr, optional_seg_ai, mapper, allow_onnx);
    Image steer_mask;
    if (scene.ocean.ocean_ratio >= cfg_.min_ocean_ratio) {
        const Image surf = extend_ocean_with_surf(
            frame_bgr, scene.ocean.mask_small.view(), scene.pier_mask_small.view());
        steer_mask = apply_mobile_hud_mask(surf.view(), mapper);
    } else {
        steer_mask = apply_mobile_hud_mask(scene.ocean.mask_small.view(), mapper);
    }
    return step_from_scene(scene, steer_mask.view(), ctx, mapper);
}

} // namespace petit::coastal
