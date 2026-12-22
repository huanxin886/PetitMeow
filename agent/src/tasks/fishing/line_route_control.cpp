#include "line_route_internal.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <vector>

#include "petit/common/vision/mask_ops.hpp"
#include "petit/fishing_tuning_profile.hpp"
#include "petit/nav/pose_estimator.hpp"
#include "petit/paving.hpp"

namespace petit::line_route_detail {

Image align_binary_mask_nearest(const ImageView& mask, int dst_w, int dst_h) {
    if (mask.empty() || mask.channels() != 1 || dst_w <= 0 || dst_h <= 0) {
        return {};
    }
    Image out = (mask.width() == dst_w && mask.height() == dst_h)
                    ? Image::from_view(mask)
                    : resize(mask, dst_w, dst_h, InterpMode::Nearest);
    for (int y = 0; y < out.height(); ++y) {
        std::uint8_t* row = out.row(y);
        for (int x = 0; x < out.width(); ++x) {
            row[x] = (row[x] != 0) ? 255 : 0;
        }
    }
    return out;
}

void or_binary_mask_inplace(Image& dst, const ImageView& src) {
    (void)common::mask_or_inplace(dst, src);
}

void subtract_binary_mask_inplace(Image& dst, const ImageView& excl) {
    (void)common::mask_subtract_inplace(dst, excl);
}

} // namespace petit::line_route_detail

namespace petit {

using namespace line_route_detail;

Point route_feet(const CoordMapper& mapper) {
    return mapper.has_point("route_feet") ? mapper.point("route_feet")
                                          : mapper.map_point({Anchor::Center, 0, 60});
}

std::optional<GuideBackPlan> guide_back_to_line(const ImageView& frame,
                                                const CoordMapper& mapper,
                                                const LineObservation& current_obs,
                                                double current_heading,
                                                std::string_view material,
                                                std::string_view custom_hsv,
                                                int server_minute,
                                                int sunrise,
                                                int sunset,
                                                const ImageView& precomputed_line_mask,
                                                const GuideBackConfig& cfg) {
    // 已有明确跟踪方向或处于分叉歧义态时绝不抢占原始规划器分支。
    if (current_obs.status == RouteStatus::Follow || current_obs.status == RouteStatus::Ambiguous) {
        return std::nullopt;
    }
    if (frame.empty() || frame.channels() < 3 || frame.width() != mapper.frame_width() ||
        frame.height() != mapper.frame_height() || !std::isfinite(current_heading)) {
        return std::nullopt;
    }

    const Point feet = route_feet(mapper);
    const Rect safe = mapper.safe_rect().clamped(frame.width(), frame.height());
    if (safe.w < 64 || safe.h < 64) {
        return std::nullopt;
    }
    const double scale = std::max(0.25, static_cast<double>(safe.h) / 720.0);
    const double max_dist_px = std::max(40.0 * scale, cfg.max_dist_px_720 * scale);
    const double min_off_px = std::max(0.0, cfg.min_off_px_720 * scale);
    const int min_area_px = std::max(16, px(static_cast<double>(cfg.min_area_px_720) * scale * scale));

    Image line_mask;
    Image road_mask;
    if (!precomputed_line_mask.empty() && precomputed_line_mask.channels() == 1 &&
        precomputed_line_mask.width() == frame.width() && precomputed_line_mask.height() == frame.height()) {
        line_mask = Image::from_view(precomputed_line_mask);
    } else {
        const int search_r = px(max_dist_px + 60.0 * scale);
        const int rx0 = std::max(safe.x, feet.x - search_r);
        const int ry0 = std::max(safe.y, feet.y - search_r);
        const Rect wide_roi{
            rx0,
            ry0,
            std::min(safe.right(), feet.x + search_r) - rx0,
            std::min(safe.bottom(), feet.y + search_r) - ry0,
        };
        if (wide_roi.w < 32 || wide_roi.h < 32) {
            return std::nullopt;
        }
        if (material == "white_line") {
            const LineLight light = LineLight::from_clock(server_minute, sunrise, sunset);
            WhiteLineScene scene = extract_white_line_scene(frame, wide_roi, light, scale);
            line_mask = std::move(scene.line_full);
            road_mask = std::move(scene.road_full);
            if (count_nonzero(line_mask.view()) < min_area_px) {
                Image slate = extract_snow_slate_white_line(frame, wide_roi, scale);
                if (count_nonzero(slate.view()) >= min_area_px) {
                    line_mask = std::move(slate);
                }
            }
        } else {
            line_mask = detect_paving(frame, feet, material, custom_hsv, &road_mask, cfg.max_dist_px_720);
        }
    }
    if (line_mask.empty() || count_nonzero(line_mask.view()) < min_area_px) {
        return std::nullopt;
    }

    // 屏蔽四周 HUD 边缘；仅白线模式屏蔽角色白色躯干，铺路模式 line_mask 已是色域过滤后的细化中线，
    // 不应挖出不对称 60x84px 矩形洞导致回线偏向左上角边界。
    const int hud_l = safe.x + px(safe.w * 0.06);
    const int hud_r = safe.right() - px(safe.w * 0.08);
    const int hud_t = safe.y + px(safe.h * 0.08);
    const int hud_b = safe.bottom() - px(safe.h * 0.08);
    const bool mask_body = (material == "white_line");
    const int body_x0 = feet.x - px(30.0 * scale);
    const int body_x1 = feet.x + px(30.0 * scale);
    const int body_y0 = feet.y - px(68.0 * scale);
    const int body_y1 = feet.y + px(16.0 * scale);
    for (int y = 0; y < line_mask.height(); ++y) {
        auto* row = line_mask.row(y);
        if (y < hud_t || y >= hud_b) {
            std::fill_n(row, line_mask.width(), std::uint8_t{0});
            continue;
        }
        for (int x = 0; x < line_mask.width(); ++x) {
            if (x < hud_l || x >= hud_r ||
                (mask_body && x >= body_x0 && x <= body_x1 && y >= body_y0 && y <= body_y1)) {
                row[x] = 0;
            }
        }
    }

    // 8-连通域过滤面积 < min_area_px 的零星反光，寻找最近可信路线像素；
    // 近距离平局时优先顺航向（current_heading）对齐点，消除左上角扫描顺序偏置。
    const int w = line_mask.width();
    const int h = line_mask.height();
    std::vector<std::uint8_t> visited(static_cast<std::size_t>(w) * static_cast<std::size_t>(h), 0);
    std::vector<Point> comp;
    bool found_any = false;
    double best_d = std::numeric_limits<double>::infinity();
    double best_score = std::numeric_limits<double>::infinity();
    Point best_pt{};
    auto point_score = [&](Point pt, double d) {
        const double align_pen = 6.0 * scale * (1.0 - std::cos(diff(angle(feet, pt), current_heading)));
        return d + align_pen;
    };

    for (int y = hud_t; y < hud_b; ++y) {
        for (int x = hud_l; x < hud_r; ++x) {
            const std::size_t idx = static_cast<std::size_t>(y) * static_cast<std::size_t>(w) + x;
            if (!line_mask.row(y)[x] || visited[idx]) continue;
            comp.clear();
            comp.push_back({x, y});
            visited[idx] = 1;
            double comp_best_d = std::numeric_limits<double>::infinity();
            double comp_best_score = std::numeric_limits<double>::infinity();
            Point comp_best_pt{};
            for (std::size_t qi = 0; qi < comp.size(); ++qi) {
                const Point q = comp[qi];
                const double d = distance(feet, q);
                const double sc = point_score(q, d);
                if (sc < comp_best_score) {
                    comp_best_score = sc;
                    comp_best_d = d;
                    comp_best_pt = q;
                }
                for (int dy = -1; dy <= 1; ++dy) {
                    for (int dx = -1; dx <= 1; ++dx) {
                        if (dx == 0 && dy == 0) continue;
                        const int nx = q.x + dx;
                        const int ny = q.y + dy;
                        if (nx < hud_l || nx >= hud_r || ny < hud_t || ny >= hud_b) continue;
                        const std::size_t ni = static_cast<std::size_t>(ny) * static_cast<std::size_t>(w) + nx;
                        if (!line_mask.row(ny)[nx] || visited[ni]) continue;
                        visited[ni] = 1;
                        comp.push_back({nx, ny});
                    }
                }
            }
            if (static_cast<int>(comp.size()) < min_area_px) continue;
            if (comp_best_d <= max_dist_px && comp_best_score < best_score) {
                best_score = comp_best_score;
                best_d = comp_best_d;
                best_pt = comp_best_pt;
                found_any = true;
            }
        }
    }

    if (!found_any || best_d < min_off_px || best_d > max_dist_px) {
        return std::nullopt;
    }

    GuideBackPlan plan{};
    plan.found = true;
    plan.target = best_pt;
    plan.dist_px = best_d;
    plan.angle = angle(feet, best_pt);
    plan.synthetic.status = RouteStatus::Follow;
    plan.synthetic.feet = feet;
    plan.synthetic.nearest = best_pt;
    plan.synthetic.angle = plan.angle;
    plan.synthetic.bend = true;
    // 关键防 180° 死循环约束：回线只调整摇杆走回方向，严禁把主巡逻航向覆盖为横向/反向角。
    plan.synthetic.heading = current_heading;
    plan.synthetic.mask = std::move(road_mask);
    return plan;
}

bool route_step(TaskContext& ctx, VirtualJoystick& joy, const LineObservation& route) {
    if (ctx.should_stop() || route.status != RouteStatus::Follow || !std::isfinite(route.angle)) {
        return false;
    }
    std::shared_ptr<const FishingTuningProfile> fallback_prof;
    const LineRouteProfile* lr_ptr = nullptr;
    if (has_active_line_route_profile()) {
        lr_ptr = &active_line_route_profile();
    } else if (ctx.resolver != nullptr) {
        fallback_prof = load_fishing_tuning_profile(ctx.resolver);
        lr_ptr = (fallback_prof != nullptr && fallback_prof->has_data) ? &fallback_prof->line_route
                                                                       : &active_line_route_profile();
    } else {
        lr_ptr = &active_line_route_profile();
    }
    const LineRouteProfile& lr = *lr_ptr;
    const double duration = joy.is_multitouch()
                                ? (route.bend ? lr.step_dur_mt_bend_s : lr.step_dur_mt_straight_s)
                                : (route.bend ? 0.16 : 0.25);
    const bool moved = joy.step_move(route.angle, route.bend ? 0.72 : 1.0, duration, true);
    joy.release_all(TouchReleaseReason::NormalHold);
    return moved && !ctx.should_stop();
}

bool route_cruise(TaskContext& ctx,
                  VirtualJoystick& joy,
                  const LineObservation& route,
                  bool smooth_bend_mode,
                  bool sprint_requested) {
    if (ctx.should_stop() || route.status != RouteStatus::Follow || !std::isfinite(route.angle)) {
        return false;
    }
    if (!joy.is_multitouch()) {
        return route_step(ctx, joy, route);
    }
    std::shared_ptr<const FishingTuningProfile> fallback_prof;
    const LineRouteProfile* lr_ptr = nullptr;
    if (has_active_line_route_profile()) {
        lr_ptr = &active_line_route_profile();
    } else if (ctx.resolver != nullptr) {
        fallback_prof = load_fishing_tuning_profile(ctx.resolver);
        lr_ptr = (fallback_prof != nullptr && fallback_prof->has_data) ? &fallback_prof->line_route
                                                                       : &active_line_route_profile();
    } else {
        lr_ptr = &active_line_route_profile();
    }
    const LineRouteProfile& lr = *lr_ptr;
    const bool gentle = route.bend || smooth_bend_mode;
    CruiseControlOptions opts{};
    opts.enforce_outer_ring = !gentle;
    opts.min_outer_ratio = VirtualJoystick::kMinOuterRingRatio;
    opts.sprint_requested = sprint_requested && !gentle;
    // 平缓弯道/回线使用 cruise_bend_mag（默认 0.86）持续推杆，避开 <0.75 内圈慢走与 50% 中点驻留，直道满推 1.0 外圈。
    const double mag = gentle ? lr.cruise_bend_mag : 1.0;
    return joy.drive_cruise(route.angle, mag, opts) && !ctx.should_stop();
}

// route_frame_changed 的唯一实现定义在 route_metrics.cpp，避免跨模块 ODR 重复定义。

RouteMotionSample route_motion_detail(const ImageView& prev,
                                      const ImageView& cur,
                                      const ImageView& exclude_mask) {
    RouteMotionSample sample{};
    sample.frame_changed = route_frame_changed(prev, cur);
    if (!sample.frame_changed) {
        sample.status = RouteMotionStatus::Unknown;
        return sample;
    }
    const LineRouteProfile& lr = active_line_route_profile();
    const auto vo = nav::VisualOdometry2D{}.estimate(prev, cur, exclude_mask);
    sample.vo_dx_px = vo.dx_px;
    sample.vo_dy_px = vo.dy_px;
    sample.texture_score = vo.texture_score;
    sample.inlier_cells = vo.inlier_cells;
    if (!vo.valid || vo.match_failed || vo.texture_score < lr.vo_min_texture_score ||
        vo.inlier_cells < std::max(1, vo.required_inlier_cells)) {
        sample.low_texture_vo = true;
        sample.status = RouteMotionStatus::Unknown;
        return sample;
    }
    sample.status = std::hypot(vo.dx_px, vo.dy_px) < std::max(0.6, cur.height() / lr.vo_min_disp_divisor)
                        ? RouteMotionStatus::NoProgress
                        : RouteMotionStatus::Progress;
    return sample;
}

RouteMotionStatus route_motion(const ImageView& prev, const ImageView& cur) {
    return route_motion_detail(prev, cur).status;
}

} // namespace petit
