#include "pond_session.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <numbers>
#include <optional>
#include <vector>

namespace petit {

int detail::filter_decorative_tiled_water_mask(const ImageView& frame,
                                               Image& water_mask_small,
                                               int& water_px) {
    if (frame.empty() || frame.channels() < 3 ||
        water_mask_small.empty() || water_mask_small.channels() != 1) {
        return 0;
    }
    const int sw = water_mask_small.width();
    const int sh = water_mask_small.height();
    const int fw = frame.width();
    const int fh = frame.height();
    if (sw <= 0 || sh <= 0 || fw <= 0 || fh <= 0) return 0;

    const int n = sw * sh;
    std::vector<int> labels(static_cast<std::size_t>(n), 0);
    struct CompStats {
        int area = 0;
        int pale_tile = 0;
        int glow_dot = 0;
        int grid_step = 0;
        bool reject = false;
        bool strong_reject = false;
    };
    std::vector<CompStats> comps;
    comps.emplace_back(); // 1-based label

    const int edge_step = std::max(4, static_cast<int>(std::lround(6.0 * static_cast<double>(fw) / 1024.0)));
    std::vector<int> q;
    q.reserve(1024);

    auto luma_at = [&](int x, int y) -> int {
        const std::uint8_t* p = frame.ptr(x, y);
        return (static_cast<int>(p[0]) * 29 + static_cast<int>(p[1]) * 150 + static_cast<int>(p[2]) * 77) >> 8;
    };

    int total_water_small = 0;
    for (int sy = 0; sy < sh; ++sy) {
        const std::uint8_t* mrow = water_mask_small.ptr(0, sy);
        for (int sx = 0; sx < sw; ++sx) {
            const int idx = sy * sw + sx;
            if (mrow[sx] == 0 || labels[static_cast<std::size_t>(idx)] != 0) continue;
            const int cid = static_cast<int>(comps.size());
            comps.emplace_back();
            CompStats& st = comps.back();
            q.clear();
            q.push_back(idx);
            labels[static_cast<std::size_t>(idx)] = cid;
            for (std::size_t qi = 0; qi < q.size(); ++qi) {
                const int cur = q[qi];
                const int cx = cur % sw;
                const int cy = cur / sw;
                ++st.area;
                ++total_water_small;

                const int fx = std::clamp((cx * fw + fw / 2) / sw, 0, fw - 1);
                const int fy = std::clamp((cy * fh + fh / 2) / sh, 0, fh - 1);
                const std::uint8_t* px = frame.ptr(fx, fy);
                const int b = px[0];
                const int g = px[1];
                const int r = px[2];
                const int vmax = std::max({b, g, r});
                const int vmin = std::min({b, g, r});
                const int sat = (vmax > 0) ? ((vmax - vmin) * 255 / vmax) : 0;

                if (vmax >= 145 && sat <= 62) {
                    ++st.glow_dot;
                }
                if (vmax >= 125 && sat <= 95 && b >= 95 && r >= 85) {
                    ++st.pale_tile;
                }
                if (fx + edge_step < fw && fy + edge_step < fh) {
                    const int c0 = luma_at(fx, fy);
                    const int dx = std::abs(luma_at(fx + edge_step, fy) - c0);
                    const int dy = std::abs(luma_at(fx, fy + edge_step) - c0);
                    if (dx + dy >= 24) {
                        ++st.grid_step;
                    }
                }

                constexpr int kDx[4] = {-1, 1, 0, 0};
                constexpr int kDy[4] = {0, 0, -1, 1};
                for (int d = 0; d < 4; ++d) {
                    const int nx = cx + kDx[d];
                    const int ny = cy + kDy[d];
                    if (nx < 0 || nx >= sw || ny < 0 || ny >= sh) continue;
                    const int nidx = ny * sw + nx;
                    if (labels[static_cast<std::size_t>(nidx)] != 0) continue;
                    if (*water_mask_small.ptr(nx, ny) == 0) continue;
                    labels[static_cast<std::size_t>(nidx)] = cid;
                    q.push_back(nidx);
                }
            }
        }
    }

    int kept_real_area = 0;
    int any_rejected = 0;
    for (std::size_t cid = 1; cid < comps.size(); ++cid) {
        CompStats& st = comps[cid];
        if (st.area < 40) {
            kept_real_area += st.area;
            continue;
        }
        const double pale_ratio = static_cast<double>(st.pale_tile) / st.area;
        const double glow_ratio = static_cast<double>(st.glow_dot) / st.area;
        const double grid_ratio = static_cast<double>(st.grid_step) / st.area;
        if (pale_ratio >= 0.42 && glow_ratio >= 0.11 && (grid_ratio >= 0.10 || glow_ratio >= 0.16)) {
            st.reject = true;
            st.strong_reject = (pale_ratio >= 0.50 && glow_ratio >= 0.15 && grid_ratio >= 0.11);
            ++any_rejected;
        } else {
            kept_real_area += st.area;
        }
    }
    if (any_rejected == 0) return 0;

    // 安全护栏：若剔除后剩余真实水域极少，仅剔除确凿无疑的强发光蓝灯瓷砖块，避免极端强反光整帧清空。
    const bool allow_soft_reject = (kept_real_area >= 120);
    int removed_small = 0;
    for (int sy = 0; sy < sh; ++sy) {
        std::uint8_t* mrow = water_mask_small.ptr(0, sy);
        for (int sx = 0; sx < sw; ++sx) {
            const int cid = labels[static_cast<std::size_t>(sy * sw + sx)];
            if (cid <= 0) continue;
            const CompStats& st = comps[static_cast<std::size_t>(cid)];
            if (st.reject && (allow_soft_reject || st.strong_reject)) {
                mrow[sx] = 0;
                ++removed_small;
            }
        }
    }
    if (removed_small > 0) {
        const int remain_small = std::max(0, total_water_small - removed_small);
        const double scale_area =
            (static_cast<double>(fw) * static_cast<double>(fh)) /
            std::max(1.0, static_cast<double>(sw) * static_cast<double>(sh));
        water_px = static_cast<int>(std::lround(static_cast<double>(remain_small) * scale_area));
    }
    return removed_small;
}

detail::PondShoreFaceTurnPlan detail::plan_pond_shore_face_turn(Point feet,
                                                                Point fish,
                                                                const ImageView& water_mask,
                                                                Size frame_size,
                                                                double scale) noexcept {
    PondShoreFaceTurnPlan plan{};
    plan.approach = choose_pond_shore_approach(feet, fish, scale);
    const double s = std::max(0.25, scale);
    const double inv_s = 1.0 / s;

    const bool has_mask = !water_mask.empty() && water_mask.channels() == 1 && !frame_size.empty();
    if (has_mask) {
        // 沿靠岸移动方向与鱼影方向两条射线取较近水缘距离（对齐上游 _effective_shore_distance_px）。
        auto ray_shore_dist_720 = [&](double angle_rad) -> std::optional<double> {
            constexpr double kStep720 = 4.0;
            constexpr double kMaxScan720 = 260.0;
            const double ux = std::cos(angle_rad);
            const double uy = std::sin(angle_rad);
            for (double d = 4.0; d <= kMaxScan720; d += kStep720) {
                const Point pt{
                    feet.x + static_cast<int>(std::lround(ux * d * s)),
                    feet.y + static_cast<int>(std::lround(uy * d * s)),
                };
                if (pt.x < 0 || pt.x >= frame_size.width || pt.y < 0 || pt.y >= frame_size.height) {
                    break;
                }
                if (pond_internal::mask_at(water_mask, frame_size, pt)) {
                    return d;
                }
            }
            return std::nullopt;
        };
        const auto d_move = ray_shore_dist_720(plan.approach.move_angle);
        const double fish_ang =
            std::atan2(static_cast<double>(fish.y - feet.y), static_cast<double>(fish.x - feet.x));
        const auto d_fish = ray_shore_dist_720(fish_ang);
        auto take_min = [&](std::optional<double> cand) {
            if (!cand.has_value()) return;
            if (!plan.init_shore_dist_px_720.has_value() || *cand < *plan.init_shore_dist_px_720) {
                plan.init_shore_dist_px_720 = cand;
            }
        };
        take_min(d_move);
        take_min(d_fish);
        if (plan.approach.right) take_min(ray_shore_dist_720(0.0));
        if (plan.approach.left) take_min(ray_shore_dist_720(std::numbers::pi));
        if (plan.approach.forward) take_min(ray_shore_dist_720(-std::numbers::pi * 0.5));
        if (plan.approach.backward) take_min(ray_shore_dist_720(std::numbers::pi * 0.5));
    }

    const double fish_dist_720 =
        std::hypot(static_cast<double>(fish.x - feet.x), static_cast<double>(fish.y - feet.y)) * inv_s;
    plan.already_at_edge =
        plan.init_shore_dist_px_720.has_value() && *plan.init_shore_dist_px_720 <= kShoreAlreadyAtEdgePx720;
    plan.already_close_no_mask = !has_mask && fish_dist_720 <= kShoreApproachCloseFishPx720;

    if (plan.already_at_edge || plan.already_close_no_mask) {
        if (plan.approach.left || plan.approach.right || plan.approach.backward) {
            plan.needs_face_turn = true;
            plan.turn_pulse_s = kShoreFaceTurnPulseS;
            plan.turn_angle = plan.approach.move_angle;
        }
    }
    return plan;
}

detail::PondPreCastShoreApproachPlan detail::plan_pond_pre_cast_shore_approach(
    Point feet,
    Point fish,
    const ImageView& water_mask,
    Size frame_size,
    double scale,
    std::optional<double> water_normal_ang,
    double trigger_px_720,
    double target_px_720) noexcept {
    PondPreCastShoreApproachPlan plan{};
    if (water_mask.empty() || water_mask.channels() != 1 || frame_size.empty() || trigger_px_720 <= 0.0) {
        return plan;
    }
    const double s = std::max(0.25, scale);
    const double fish_ang =
        std::atan2(static_cast<double>(fish.y - feet.y), static_cast<double>(fish.x - feet.x));
    auto ray_dist_720 = [&](double angle_rad) -> std::optional<double> {
        constexpr double kStep720 = 4.0;
        constexpr double kMaxScan720 = 260.0;
        const double ux = std::cos(angle_rad);
        const double uy = std::sin(angle_rad);
        for (double d = 4.0; d <= kMaxScan720; d += kStep720) {
            const Point pt{
                feet.x + static_cast<int>(std::lround(ux * d * s)),
                feet.y + static_cast<int>(std::lround(uy * d * s)),
            };
            if (pt.x < 0 || pt.x >= frame_size.width || pt.y < 0 || pt.y >= frame_size.height) {
                break;
            }
            if (pond_internal::mask_at(water_mask, frame_size, pt)) {
                return d;
            }
        }
        return std::nullopt;
    };

    double best_d = 1e9;
    double best_ang = fish_ang;
    auto consider_ray = [&](double cand_ang, double bias_px) {
        if (std::cos(cand_ang - fish_ang) < -0.15) return;
        if (const auto d = ray_dist_720(cand_ang); d.has_value()) {
            const double eff = *d + bias_px;
            if (eff < best_d) {
                best_d = eff;
                best_ang = cand_ang;
                plan.shore_dist_px_720 = *d;
            }
        }
    };
    if (water_normal_ang.has_value()) {
        consider_ray(*water_normal_ang, -2.0);
    }
    consider_ray(fish_ang, 0.0);
    constexpr double kDeg25 = 25.0 * (std::numbers::pi / 180.0);
    constexpr double kDeg50 = 50.0 * (std::numbers::pi / 180.0);
    consider_ray(fish_ang + kDeg25, 1.0);
    consider_ray(fish_ang - kDeg25, 1.0);
    consider_ray(fish_ang + kDeg50, 2.0);
    consider_ray(fish_ang - kDeg50, 2.0);
    for (double card : {0.0, std::numbers::pi, -std::numbers::pi * 0.5, std::numbers::pi * 0.5}) {
        consider_ray(card, 2.0);
    }
    if (!plan.shore_dist_px_720.has_value()) {
        return plan;
    }
    const double d720 = *plan.shore_dist_px_720;
    if (d720 > trigger_px_720 && d720 <= 210.0) {
        const double delta = std::max(0.0, d720 - target_px_720);
        plan.needs_step = true;
        plan.step_angle = best_ang;
        // Run 109 实测：0.74 档起步含转身惯性有效移速仅 ~100-130px/s，0.36-0.44s 仅移 32-40px 致连续起手红球；
        // 提升至 0.92 档并按 ~185px/s + 0.11s 起步惯性标定，一步直抵临水石坎（防落水空气墙天然限位）。
        plan.step_mag = 0.92;
        plan.step_dur_s = std::clamp(delta / 200.0 + 0.10, 0.16, 0.72);
    }
    return plan;
}

} // namespace petit
