#include "pond_inner_bank_internal.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <vector>

#include "petit/pond.hpp"
#include "../pond_cast_recovery_guards.hpp"

namespace petit {

namespace inner_bank_detail {

bool fish_matches_quality(const FishShadow& f, std::string_view quality) noexcept {
    if (is_gold_only_quality(quality)) return f.is_gold;
    return true;
}

double fish_dist_720(const FishShadow& f, double scale) noexcept {
    const double inv_s = 1.0 / std::max(0.25, scale);
    const double fx = static_cast<double>(f.cx) * inv_s;
    const double fy = static_cast<double>(f.cy) * inv_s;
    return std::hypot(fx - 640.0, fy - 450.0);
}

bool close_ahead_720(const FishShadow& f, double scale) noexcept {
    const double inv_s = 1.0 / std::max(0.25, scale);
    return static_cast<double>(f.cy) * inv_s >= 185.0 &&
           fish_dist_720(f, scale) <= kInnerBankReadyMaxDistPx720;
}

std::optional<BankLane> build_bank_lane(const ImageView& water_mask, int inward_sign) {
    if (inward_sign != 1 && inward_sign != -1) return std::nullopt;
    auto bank = InnerBankGeometry::build(water_mask, inward_sign);
    if (!bank) return std::nullopt;
    const std::vector<Point> path = bank->trace(450.0 / kInnerBankScale, kInnerBankCastOffsetPx720);
    if (path.size() < 4) return std::nullopt;

    auto sample_arc = [&](const std::vector<Point>& raw) -> std::vector<Point> {
        const auto vis = InnerBankGeometry::visible_arc(raw);
        if (vis.empty()) return {};
        std::vector<double> cum(vis.size(), 0.0);
        for (std::size_t i = 1; i < vis.size(); ++i) {
            cum[i] = cum[i - 1] + std::hypot(static_cast<double>(vis[i].x - vis[i - 1].x),
                                             static_cast<double>(vis[i].y - vis[i - 1].y));
        }
        std::size_t end = vis.size() - 1;
        for (std::size_t i = 0; i < vis.size(); ++i) {
            if (cum[i] >= 100.0) {
                end = std::min(vis.size() - 1, i + 1);
                break;
            }
        }
        std::vector<Point> out;
        for (std::size_t i = 0; i < end; i += 3) {
            out.push_back(bank->screen_xy_720(vis[i]));
        }
        out.push_back(bank->screen_xy_720(vis[end]));
        return out;
    };

    std::vector<Point> rev = path;
    std::reverse(rev.begin(), rev.end());
    std::rotate(rev.rbegin(), rev.rbegin() + 1, rev.rend());

    const auto forward = sample_arc(path);
    const auto backward = sample_arc(rev);
    if (forward.empty() || backward.empty()) return std::nullopt;

    BankLane lane;
    lane.sign = bank->inward;
    lane.ground_small = (bank->inward > 0) ? bank->raw_water.clone() : flip_horizontal(bank->raw_water.view());
    const Image blocked = (bank->inward > 0) ? bank->steering.clone() : flip_horizontal(bank->steering.view());
    for (int y = 0; y < kGridH; ++y) {
        std::uint8_t* grow = lane.ground_small.row(y);
        const std::uint8_t* brow = blocked.row(y);
        for (int x = 0; x < kGridW; ++x) {
            if (brow[x] != 0) grow[x] = 255;
        }
    }

    // backward[:0:-1] + forward
    lane.pts_720.reserve(backward.size() - 1 + forward.size());
    for (std::size_t i = backward.size(); i-- > 1;) {
        lane.pts_720.push_back(backward[i]);
    }
    lane.start_idx = lane.pts_720.size();
    lane.pts_720.insert(lane.pts_720.end(), forward.begin(), forward.end());
    return lane;
}

bool ground_at_720(const Image& ground_small, Point pt_720) noexcept {
    const int sx = std::clamp(pt_720.x / kInnerBankScale, 0, kGridW - 1);
    const int sy = std::clamp(pt_720.y / kInnerBankScale, 0, kGridH - 1);
    return ground_small.row(sy)[sx] != 0;
}

std::optional<std::size_t> bank_index_for_fish(const FishShadow& fish,
                                               const ImageView& water_mask,
                                               Size frame_size,
                                               const BankLane& lane,
                                               double vx_720,
                                               double vy_720,
                                               double scale) {
    const double inv_s = 1.0 / std::max(0.25, scale);
    const double fish_x720 = static_cast<double>(fish.cx) * inv_s;
    const double fish_y720 = static_cast<double>(fish.cy) * inv_s;

    const auto& pts = lane.pts_720;
    const std::size_t start = lane.start_idx;
    if (pts.size() < 2 || start >= pts.size()) return std::nullopt;

    const Point sp = pts[start];
    const Point ahead = pts[std::min(pts.size() - 1, start + 9)];
    const double ux = static_cast<double>(ahead.x - sp.x);
    const double uy = static_cast<double>(ahead.y - sp.y);
    const double tol = 16.0 * std::hypot(ux, uy);

    std::vector<std::pair<double, std::size_t>> options;
    options.reserve(pts.size());
    for (std::size_t i = 0; i < pts.size(); ++i) {
        const Point p = pts[i];
        const Point a = pts[i > 4 ? i - 4 : 0];
        const Point b = pts[std::min(pts.size() - 1, i + 4)];
        const double tx = static_cast<double>(b.x - a.x);
        const double ty = static_cast<double>(b.y - a.y);
        const double span = std::hypot(tx, ty);
        if (span < 32.0 || p.x < 45 || p.x >= 1235 || p.y < 75 || p.y >= 660) continue;
        if (static_cast<double>(lane.sign) *
                (static_cast<double>(p.x - sp.x) * uy - static_cast<double>(p.y - sp.y) * ux) >
            tol) {
            continue;
        }
        const double travel = std::hypot(static_cast<double>(p.x - lane.origin_720.x),
                                         static_cast<double>(p.y - lane.origin_720.y));
        const double arrival = std::min(0.72, travel / kInnerBankWalkPxPerSec);
        const double fx = fish_x720 + vx_720 * arrival - static_cast<double>(p.x);
        const double fy = fish_y720 + vy_720 * arrival - static_cast<double>(p.y);
        const double normal = static_cast<double>(lane.sign) * (fx * ty - fy * tx) / span;
        const double along = std::abs(fx * tx + fy * ty) / span;
        const double dist = std::hypot(fx, fy);
        if (normal < 36.0 || dist > 550.0 || ground_at_720(lane.ground_small, p)) continue;
        const double score = dist + 0.22 * along + 0.035 * travel;
        options.emplace_back(score, i);
    }
    std::sort(options.begin(), options.end());
    for (const auto& [score, idx] : options) {
        (void)score;
        const Point p_frame{
            static_cast<int>(std::lround(pts[idx].x * scale)),
            static_cast<int>(std::lround(pts[idx].y * scale)),
        };
        if (detail::pond_has_single_shore(water_mask, frame_size, p_frame, Point{fish.cx, fish.cy}, scale)) {
            return idx;
        }
    }
    return std::nullopt;
}

BankPosition compute_safe_stride(const std::vector<Point>& path_720,
                                 const Image& ground_small,
                                 const FishShadow* approach_fish,
                                 double scale) {
    BankPosition best;
    best.path_720 = path_720;
    if (path_720.size() < 2) return best;

    const Point origin = path_720.front();
    const Image k3 = make_ellipse_kernel(3, 3);
    const Image obstacle = dilate_binary(erode_binary(ground_small.view(), k3.view()).view(), k3.view());
    Image free_bin(kGridW, kGridH, 1);
    for (int y = 0; y < kGridH; ++y) {
        const std::uint8_t* orow = obstacle.row(y);
        std::uint8_t* frow = free_bin.row(y);
        for (int x = 0; x < kGridW; ++x) {
            frow[x] = (orow[x] == 0) ? 255 : 0;
        }
    }
    const std::vector<float> free_dist = chamfer_dist_to_zero(free_bin.view());
    auto free_px_at = [&](int x720, int y720) -> double {
        const int sx = std::clamp(x720 / kInnerBankScale, 0, kGridW - 1);
        const int sy = std::clamp(y720 / kInnerBankScale, 0, kGridH - 1);
        return static_cast<double>(free_dist[static_cast<std::size_t>(sy) * kGridW + sx]) * kInnerBankScale;
    };

    const double margin = std::min(approach_fish != nullptr ? 14.0 : 26.0, free_px_at(origin.x, origin.y));
    Point waypoint = path_720.back();
    const Point anchor = (approach_fish != nullptr && path_720.size() > 1) ? path_720[1] : path_720[0];
    for (std::size_t i = 1; i < path_720.size(); ++i) {
        const Point p = path_720[i];
        const double dist = std::hypot(static_cast<double>(p.x - origin.x), static_cast<double>(p.y - origin.y));
        bool bent = false;
        if (dist >= 65.0) {
            const double seg_len = std::hypot(static_cast<double>(p.x - anchor.x), static_cast<double>(p.y - anchor.y));
            for (std::size_t k = 1; k < i; ++k) {
                const double cross = std::abs(
                    static_cast<double>(path_720[k].x - anchor.x) * static_cast<double>(p.y - anchor.y) -
                    static_cast<double>(path_720[k].y - anchor.y) * static_cast<double>(p.x - anchor.x));
                if (cross > 34.0 * seg_len) {
                    bent = true;
                    break;
                }
            }
        }
        if (dist >= 132.0 || bent) {
            waypoint = p;
            break;
        }
    }

    const double tx = static_cast<double>(waypoint.x - origin.x);
    const double ty = static_cast<double>(waypoint.y - origin.y);
    double best_err = std::hypot(tx, ty);
    const double inv_s = 1.0 / std::max(0.25, scale);
    const double afx = approach_fish ? static_cast<double>(approach_fish->cx) * inv_s : 0.0;
    const double afy = approach_fish ? static_cast<double>(approach_fish->cy) * inv_s : 0.0;

    static constexpr std::array<std::pair<int, int>, 8> kDirs = {{
        {0, -1}, {-1, 0}, {1, 0}, {0, 1}, {-1, -1}, {1, -1}, {-1, 1}, {1, 1},
    }};
    for (const auto [sx, sy] : kDirs) {
        const double norm = std::hypot(static_cast<double>(sx), static_cast<double>(sy));
        const int reach = std::min(144, static_cast<int>(std::lround((tx * sx + ty * sy) / norm)));
        for (int len = 6; len <= reach; len += 6) {
            const int dx = static_cast<int>(std::lround(len * sx / norm));
            const int dy = static_cast<int>(std::lround(len * sy / norm));
            const int nx = origin.x + dx;
            const int ny = origin.y + dy;
            if (nx < 0 || nx >= 1280 || ny < 0 || ny >= 720) break;
            if (free_px_at(nx, ny) < margin) break;
            if (approach_fish != nullptr) {
                if (2.0 * ((afx - origin.x) * dx + (afy - origin.y) * dy) <=
                    static_cast<double>(dx * dx + dy * dy)) {
                    continue;
                }
            }
            const double rem = std::hypot(tx - dx, ty - dy);
            if (len >= 36 && rem < best_err && free_px_at(nx, ny) >= 14.0) {
                best.dx_720 = dx;
                best.dy_720 = dy;
                best.move_angle = std::atan2(static_cast<double>(dy), static_cast<double>(dx));
                best.needs_move = true;
                best.is_backward = (sy > 0);
                best_err = rem;
            }
        }
    }
    return best;
}

} // namespace inner_bank_detail

using namespace inner_bank_detail;

int initial_bank_inward(const ImageView& water_mask) noexcept {
    if (water_mask.empty() || water_mask.channels() != 1) return 0;
    Image resized;
    ImageView small = water_mask;
    if (water_mask.width() != kGridW || water_mask.height() != kGridH) {
        resized = resize(water_mask, kGridW, kGridH, InterpMode::Nearest);
        small = resized.view();
    }
    int left_cnt = 0;
    int right_cnt = 0;
    for (int y = 71; y < 150; ++y) {
        const std::uint8_t* row = small.row(y);
        for (int x = 67; x < 156; ++x) {
            if (row[x] != 0) ++left_cnt;
        }
        for (int x = 164; x < 253; ++x) {
            if (row[x] != 0) ++right_cnt;
        }
    }
    const int mx = std::max(left_cnt, right_cnt);
    if (mx < 400 || static_cast<double>(std::abs(left_cnt - right_cnt)) < 0.15 * static_cast<double>(mx)) {
        return 0;
    }
    return (left_cnt > right_cnt) ? 1 : -1;
}

bool is_inner_bank_feet_under_water(const ImageView& water_mask) noexcept {
    if (water_mask.empty() || water_mask.channels() != 1) return false;
    const int w = water_mask.width();
    const int h = water_mask.height();
    if (w <= 0 || h <= 0) return false;
    const int y0 = std::clamp(static_cast<int>(std::lround(424.0 * static_cast<double>(h) / 720.0)), 0, h);
    const int y1 = std::clamp(static_cast<int>(std::lround(464.0 * static_cast<double>(h) / 720.0)), 0, h);
    const int x0 = std::clamp(static_cast<int>(std::lround(624.0 * static_cast<double>(w) / 1280.0)), 0, w);
    const int x1 = std::clamp(static_cast<int>(std::lround(656.0 * static_cast<double>(w) / 1280.0)), 0, w);
    if (y0 >= y1 || x0 >= x1) return false;
    int nz = 0;
    const int total = (y1 - y0) * (x1 - x0);
    for (int y = y0; y < y1; ++y) {
        const std::uint8_t* row = water_mask.row(y);
        for (int x = x0; x < x1; ++x) {
            if (row[x] != 0) ++nz;
        }
    }
    return static_cast<double>(nz) >= 0.9 * static_cast<double>(total);
}

bool is_inner_bank_island_side_dry(const ImageView& water_mask, int inward) noexcept {
    if (water_mask.empty() || water_mask.channels() != 1 || (inward != 1 && inward != -1)) {
        return false;
    }
    const int w = water_mask.width();
    const int h = water_mask.height();
    if (w <= 0 || h <= 0) return false;
    const int y0 = std::clamp(static_cast<int>(std::lround(424.0 * static_cast<double>(h) / 720.0)), 0, h);
    const int y1 = std::clamp(static_cast<int>(std::lround(472.0 * static_cast<double>(h) / 720.0)), 0, h);
    const int x0 = std::clamp(static_cast<int>(std::lround(672.0 * static_cast<double>(w) / 1280.0)), 0, w);
    const int x1 = std::clamp(static_cast<int>(std::lround(736.0 * static_cast<double>(w) / 1280.0)), 0, w);
    if (y0 >= y1 || x0 >= x1) return false;
    for (int y = y0; y < y1; ++y) {
        const std::uint8_t* row = water_mask.row(y);
        for (int x = x0; x < x1; ++x) {
            const int sx = (inward > 0) ? x : (w - 1 - x);
            if (row[sx] != 0) return false;
        }
    }
    return true;
}

std::optional<InnerBankGeometry> InnerBankGeometry::build(const ImageView& water_mask,
                                                          int preferred_inward,
                                                          bool focus_side) {
    if (water_mask.empty() || water_mask.channels() != 1) return std::nullopt;
    Image small = (water_mask.width() == kGridW && water_mask.height() == kGridH)
                      ? Image::from_view(water_mask)
                      : resize(water_mask, kGridW, kGridH, InterpMode::Nearest);
    for (int y = 0; y < kGridH; ++y) {
        std::uint8_t* row = small.row(y);
        for (int x = 0; x < kGridW; ++x) {
            row[x] = (row[x] != 0) ? 255 : 0;
        }
    }

    if (preferred_inward == 1 || preferred_inward == -1) {
        small = repair_pond_walking_mask_small(small.view(), preferred_inward);
    }

    // 裁切 HUD 覆盖角。
    for (int y = 0; y < 14; ++y) std::fill(small.row(y), small.row(y) + kGridW, std::uint8_t{0});
    for (int y = 0; y < 26; ++y) {
        std::fill(small.row(y), small.row(y) + 48, std::uint8_t{0});
        std::fill(small.row(y) + 188, small.row(y) + kGridW, std::uint8_t{0});
    }
    for (int y = 149; y < kGridH; ++y) std::fill(small.row(y), small.row(y) + 60, std::uint8_t{0});
    for (int y = 134; y < kGridH; ++y) std::fill(small.row(y) + 276, small.row(y) + kGridW, std::uint8_t{0});

    const int inward =
        (preferred_inward == 1 || preferred_inward == -1) ? preferred_inward : initial_bank_inward(small.view());
    if (inward == 0) {
        return std::nullopt;
    }

    Image oriented = (inward > 0) ? small.clone() : flip_horizontal(small.view());
    std::vector<InnerCompStat> stats;
    const std::vector<int> labels = connected_components_with_stats(oriented.view(), stats);

    std::vector<std::uint8_t> keep(stats.size(), 0);
    for (std::size_t i = 1; i < stats.size(); ++i) {
        if (stats[i].area >= 180) {
            keep[i] = 1;
        }
    }
    if (focus_side) {
        // 仅在连续反向震荡恢复期忽略完全位于岛侧（x >= kInnerBankCenterX）的孤立水斑/树影，
        // 原始水面 raw_water 保持不变以维持跨水安全校验。
        for (std::size_t i = 1; i < stats.size(); ++i) {
            if (keep[i] != 0 && stats[i].min_x >= kInnerBankCenterX) {
                keep[i] = 0;
            }
        }
    }

    Image steering(kGridW, kGridH, 1);
    int kept_px = 0;
    for (int y = 0; y < kGridH; ++y) {
        std::uint8_t* srow = steering.row(y);
        const std::size_t off = static_cast<std::size_t>(y) * kGridW;
        for (int x = 0; x < kGridW; ++x) {
            const int lbl = labels[off + x];
            if (lbl > 0 && keep[static_cast<std::size_t>(lbl)] != 0) {
                srow[x] = 255;
                ++kept_px;
            } else {
                srow[x] = 0;
            }
        }
    }
    if (kept_px < 950) return std::nullopt;

    apply_inner_bank_envelope(steering);
    const auto div = find_divider(labels, stats, keep);
    if (div.has_value() && (div->bottom >= 96 || (div->bottom - div->top) > 64)) {
        div->bridge(steering);
    }

    InnerBankGeometry geom;
    geom.inward = inward;
    geom.raw_water = std::move(oriented);
    geom.steering = std::move(steering);
    geom.divider = div;
    return geom;
}

std::vector<Point> InnerBankGeometry::trace(double origin_y_small, double clearance_px_720) const {
    Image land(kGridW, kGridH, 1);
    for (int y = 0; y < kGridH; ++y) {
        const std::uint8_t* srow = steering.row(y);
        std::uint8_t* lrow = land.row(y);
        for (int x = 0; x < kGridW; ++x) {
            lrow[x] = (srow[x] == 0) ? 255 : 0;
        }
    }
    const std::vector<float> dist = chamfer_dist_to_zero(land.view());
    const float thresh = static_cast<float>(clearance_px_720 / static_cast<double>(kInnerBankScale));
    Image walkable(kGridW, kGridH, 1);
    for (int y = 0; y < kGridH; ++y) {
        std::uint8_t* wrow = walkable.row(y);
        const std::size_t off = static_cast<std::size_t>(y) * kGridW;
        for (int x = 0; x < kGridW; ++x) {
            wrow[x] = (dist[off + x] >= thresh) ? 255 : 0;
        }
    }

    const auto contours = trace_binary_contours(walkable.view());
    double closest = 55.0;
    std::vector<Point> best_path;
    for (const auto& raw_contour : contours) {
        if (raw_contour.size() < 24) continue;
        // trace_binary_contours 已按顺时针围绕可走陆地追踪：
        // 靠左侧水面的内岸边缘自然沿屏幕向上（前进方向）单调推进，与上游 cv2.findContours[::-1] 一致。
        std::vector<Point> pts = raw_contour;
        std::size_t start_i = 0;
        double min_d = std::numeric_limits<double>::infinity();
        for (std::size_t i = 0; i < pts.size(); ++i) {
            const double d = std::hypot(static_cast<double>(pts[i].x - kInnerBankCenterX),
                                        static_cast<double>(pts[i].y) - origin_y_small);
            if (d < min_d) {
                min_d = d;
                start_i = i;
            }
        }
        if (min_d > closest) continue;

        // 禁止跨真实水面附着到对岸（允许角色脚下极短涉水前缀，禁止二次入水）。
        constexpr int kSamples = 57;
        std::array<std::uint8_t, kSamples> crossing{};
        int wet_sum = 0;
        for (int k = 0; k < kSamples; ++k) {
            const double t = static_cast<double>(k) / static_cast<double>(kSamples - 1);
            const int sx = std::clamp(
                static_cast<int>(std::lround(kInnerBankCenterX + t * (pts[start_i].x - kInnerBankCenterX))),
                0, kGridW - 1);
            const int sy = std::clamp(
                static_cast<int>(std::lround(origin_y_small + t * (pts[start_i].y - origin_y_small))),
                0, kGridH - 1);
            crossing[static_cast<std::size_t>(k)] = (raw_water.row(sy)[sx] != 0) ? 1 : 0;
            wet_sum += crossing[static_cast<std::size_t>(k)];
        }
        bool blocked_by_water = false;
        if (crossing[0] != 0) {
            for (int k = 1; k < kSamples; ++k) {
                if (crossing[static_cast<std::size_t>(k)] == 1 && crossing[static_cast<std::size_t>(k - 1)] == 0) {
                    blocked_by_water = true;
                    break;
                }
            }
            if (static_cast<double>(wet_sum) * min_d > 10.0 * kSamples) {
                blocked_by_water = true;
            }
        } else {
            for (int k = 4; k < kSamples; ++k) {
                if (crossing[static_cast<std::size_t>(k)] != 0) {
                    blocked_by_water = true;
                    break;
                }
            }
        }
        if (blocked_by_water) continue;

        std::rotate(pts.begin(), pts.begin() + static_cast<std::ptrdiff_t>(start_i), pts.end());
        best_path = std::move(pts);
        closest = min_d;
    }
    return best_path;
}

std::vector<Point> InnerBankGeometry::visible_arc(const std::vector<Point>& pts) {
    for (std::size_t i = 0; i < pts.size(); ++i) {
        if (pts[i].x < 3 || pts[i].x >= 317 || pts[i].y < 3 || pts[i].y >= 177) {
            return std::vector<Point>(pts.begin(), pts.begin() + static_cast<std::ptrdiff_t>(i));
        }
    }
    return pts;
}

Point InnerBankGeometry::screen_xy_720(Point small_pt) const noexcept {
    const int sx = (inward < 0) ? (kGridW - 1 - small_pt.x) : small_pt.x;
    return Point{sx * kInnerBankScale, small_pt.y * kInnerBankScale};
}

void BankSightings::clear() noexcept {
    pair.reset();
    previous.reset();
    pending.reset();
    previous_at = -std::numeric_limits<double>::infinity();
    seen_at = -std::numeric_limits<double>::infinity();
    lost_lock = false;
}

void BankSightings::observe(const std::vector<FishShadow>& fishes,
                            const FishShadow& active,
                            double now_s,
                            std::string_view quality,
                            double scale) {
    const double s = std::max(0.25, scale);
    const double inv_s = 1.0 / s;
    const double active_max_dim = std::max(active.box.w, active.box.h) * inv_s;
    std::vector<FishShadow> others;
    for (const auto& f : fishes) {
        if (!fish_matches_quality(f, quality)) continue;
        const double max_dim = std::max(f.box.w, f.box.h) * inv_s;
        if (f.peak_contrast < 48.0 || max_dim > 155.0) continue;
        const double dist = std::hypot(static_cast<double>(f.cx - active.cx),
                                       static_cast<double>(f.cy - active.cy)) *
                            inv_s;
        if (dist >= std::max(76.0, 0.5 * (active_max_dim + max_dim))) {
            others.push_back(f);
        }
    }
    if (others.size() == 1 && others.front().is_gold == active.is_gold) {
        pair = std::make_pair(active, others.front());
    } else {
        pair.reset();
    }
    if (others.empty() || now_s < previous_at + 0.10) return;
    if (previous.has_value() && (now_s - previous_at) <= 1.4) {
        const FishShadow* best = nullptr;
        double best_d = 104.0 * s;
        for (const auto& o : others) {
            if (o.is_gold != previous->is_gold) continue;
            const double d = std::hypot(static_cast<double>(o.cx - previous->cx),
                                        static_cast<double>(o.cy - previous->cy));
            if (d <= best_d) {
                best_d = d;
                best = &o;
            }
        }
        if (best != nullptr) {
            pending = *best;
            seen_at = now_s;
            lost_lock = false;
        }
    }
    previous = *std::max_element(others.begin(), others.end(),
                                 [](const FishShadow& a, const FishShadow& b) { return a.cy < b.cy; });
    previous_at = now_s;
}

std::optional<FishShadow> BankSightings::take(double now_s) noexcept {
    std::optional<FishShadow> fish;
    if (pending.has_value() && (now_s - seen_at) >= 0.0 && (now_s - seen_at) < 15.0) {
        fish = pending;
    }
    clear();
    return fish;
}

bool BankSightings::can_recheck(const FishShadow& fish, bool moving, double scale) noexcept {
    const double inv_s = 1.0 / std::max(0.25, scale);
    const double cy720 = static_cast<double>(fish.cy) * inv_s;
    const double max_dim = std::max(fish.box.w, fish.box.h) * inv_s;
    return cy720 >= (moving ? 360.0 : 510.0) && fish.peak_contrast >= 48.0 && max_dim <= 180.0;
}

bool BankSightings::remember_passed(const FishShadow& fish,
                                    double now_s,
                                    bool moving,
                                    double scale) noexcept {
    if (!can_recheck(fish, moving, scale)) return false;
    pending = fish;
    seen_at = now_s;
    lost_lock = true;
    return true;
}

} // namespace petit
