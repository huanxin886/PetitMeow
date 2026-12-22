#include "chop_tile_ai.hpp"

#include <algorithm>
#include <cmath>
#include <limits>

#include "petit/woodcutting_tuning_profile.hpp"

namespace petit {
namespace {

// 5x5 椭圆结构元（与 cv2.getStructuringElement(cv2.MORPH_ELLIPSE, (5, 5)) 一致）。
constexpr int kEllipse5x5[21][2] = {
    {-1, -2}, {0, -2}, {1, -2},
    {-2, -1}, {-1, -1}, {0, -1}, {1, -1}, {2, -1},
    {-2, 0},  {-1, 0},  {0, 0},  {1, 0},  {2, 0},
    {-2, 1},  {-1, 1},  {0, 1},  {1, 1},  {2, 1},
    {-1, 2},  {0, 2},  {1, 2},
};

void erode_ellipse_5x5(const std::vector<std::uint8_t>& src,
                       int w,
                       int h,
                       std::vector<std::uint8_t>& dst) {
    dst.assign(static_cast<std::size_t>(w) * static_cast<std::size_t>(h), 0);
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            if (src[static_cast<std::size_t>(y) * static_cast<std::size_t>(w) + static_cast<std::size_t>(x)] == 0) {
                continue;
            }
            bool ok = true;
            for (const auto& off : kEllipse5x5) {
                const int nx = x + off[0];
                const int ny = y + off[1];
                if (nx < 0 || nx >= w || ny < 0 || ny >= h ||
                    src[static_cast<std::size_t>(ny) * static_cast<std::size_t>(w) + static_cast<std::size_t>(nx)] == 0) {
                    ok = false;
                    break;
                }
            }
            if (ok) {
                dst[static_cast<std::size_t>(y) * static_cast<std::size_t>(w) + static_cast<std::size_t>(x)] = 255;
            }
        }
    }
}

struct SubCompStats {
    int area = 0;
    int bw = 0;
    int bh = 0;
};

std::vector<SubCompStats> scan_binary_components(const std::vector<std::uint8_t>& buf, int w, int h) {
    std::vector<std::uint8_t> vis(buf.size(), 0);
    std::vector<SubCompStats> stats;
    std::vector<int> qx;
    std::vector<int> qy;
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            const std::size_t idx = static_cast<std::size_t>(y) * static_cast<std::size_t>(w) + static_cast<std::size_t>(x);
            if (buf[idx] == 0 || vis[idx]) continue;
            vis[idx] = 1;
            qx.clear();
            qy.clear();
            qx.push_back(x);
            qy.push_back(y);
            int bx0 = x, bx1 = x, by0 = y, by1 = y;
            for (std::size_t qi = 0; qi < qx.size(); ++qi) {
                const int cx = qx[qi];
                const int cy = qy[qi];
                if (cx < bx0) bx0 = cx;
                if (cx > bx1) bx1 = cx;
                if (cy < by0) by0 = cy;
                if (cy > by1) by1 = cy;
                for (int dy = -1; dy <= 1; ++dy) {
                    const int ny = cy + dy;
                    if (ny < 0 || ny >= h) continue;
                    for (int dx = -1; dx <= 1; ++dx) {
                        if (dx == 0 && dy == 0) continue;
                        const int nx = cx + dx;
                        if (nx < 0 || nx >= w) continue;
                        const std::size_t ni =
                            static_cast<std::size_t>(ny) * static_cast<std::size_t>(w) + static_cast<std::size_t>(nx);
                        if (buf[ni] == 0 || vis[ni]) continue;
                        vis[ni] = 1;
                        qx.push_back(nx);
                        qy.push_back(ny);
                    }
                }
            }
            stats.push_back(SubCompStats{static_cast<int>(qx.size()), bx1 - bx0 + 1, by1 - by0 + 1});
        }
    }
    return stats;
}

} // namespace

Image split_oversized_ai_blobs(const ImageView& tile_mask, double scale) {
    if (tile_mask.empty() || tile_mask.channels() != 1) {
        return {};
    }
    Image out = Image::from_view(tile_mask);
    if (!std::isfinite(scale) || scale <= 0.1) {
        return out;
    }
    const auto& cfg = active_chop_tile_profile();
    const int w = out.width();
    const int h = out.height();
    const double inv_scale = 1.0 / scale;
    const double inv_area = inv_scale * inv_scale;
    std::vector<std::uint8_t> visited(static_cast<std::size_t>(w) * static_cast<std::size_t>(h), 0);
    std::vector<Point> comp;

    for (int y = 0; y < h; ++y) {
        const std::uint8_t* row = tile_mask.row(y);
        for (int x = 0; x < w; ++x) {
            const std::size_t idx = static_cast<std::size_t>(y) * static_cast<std::size_t>(w) + static_cast<std::size_t>(x);
            if (row[x] == 0 || visited[idx]) continue;
            comp.clear();
            comp.push_back({x, y});
            visited[idx] = 1;
            int bx0 = x, bx1 = x, by0 = y, by1 = y;
            for (std::size_t qi = 0; qi < comp.size(); ++qi) {
                const Point q = comp[qi];
                if (q.x < bx0) bx0 = q.x;
                if (q.x > bx1) bx1 = q.x;
                if (q.y < by0) by0 = q.y;
                if (q.y > by1) by1 = q.y;
                for (int dy = -1; dy <= 1; ++dy) {
                    const int ny = q.y + dy;
                    if (ny < 0 || ny >= h) continue;
                    const std::uint8_t* nrow = tile_mask.row(ny);
                    for (int dx = -1; dx <= 1; ++dx) {
                        if (dx == 0 && dy == 0) continue;
                        const int nx = q.x + dx;
                        if (nx < 0 || nx >= w) continue;
                        const std::size_t ni =
                            static_cast<std::size_t>(ny) * static_cast<std::size_t>(w) + static_cast<std::size_t>(nx);
                        if (nrow[nx] == 0 || visited[ni]) continue;
                        visited[ni] = 1;
                        comp.push_back({nx, ny});
                    }
                }
            }

            const int bw = bx1 - bx0 + 1;
            const int bh = by1 - by0 + 1;
            const double bw_720 = static_cast<double>(bw) * inv_scale;
            const double bh_720 = static_cast<double>(bh) * inv_scale;
            const bool oversized =
                (bw_720 > cfg.task_max_box_w_720 || bh_720 > cfg.task_max_box_h_720) &&
                bw_720 <= 2.0 * cfg.task_max_box_w_720 &&
                bh_720 <= 2.0 * cfg.task_max_box_h_720;
            if (!oversized) continue;

            std::vector<std::uint8_t> cur(static_cast<std::size_t>(bw) * static_cast<std::size_t>(bh), 0);
            for (const Point& p : comp) {
                cur[static_cast<std::size_t>(p.y - by0) * static_cast<std::size_t>(bw) +
                    static_cast<std::size_t>(p.x - bx0)] = 255;
            }
            std::vector<std::uint8_t> next;
            for (int iter = 0; iter < 3; ++iter) {
                erode_ellipse_5x5(cur, bw, bh, next);
                cur.swap(next);
                const auto subs = scan_binary_components(cur, bw, bh);
                int valid_subs = 0;
                for (const auto& sc : subs) {
                    const double sa = static_cast<double>(sc.area) * inv_area;
                    const double sbw = static_cast<double>(sc.bw) * inv_scale;
                    const double sbh = static_cast<double>(sc.bh) * inv_scale;
                    if (sa >= static_cast<double>(cfg.task_ai_partial_min_area_px_720) &&
                        sbw <= cfg.task_max_box_w_720 &&
                        sbh <= cfg.task_max_box_h_720) {
                        ++valid_subs;
                    }
                }
                if (valid_subs >= 2) {
                    for (const Point& p : comp) {
                        out.row(p.y)[p.x] = 0;
                    }
                    for (int ly = 0; ly < bh; ++ly) {
                        std::uint8_t* dst_row = out.row(by0 + ly);
                        const std::size_t loff = static_cast<std::size_t>(ly) * static_cast<std::size_t>(bw);
                        for (int lx = 0; lx < bw; ++lx) {
                            if (cur[loff + static_cast<std::size_t>(lx)] > 0) {
                                dst_row[bx0 + lx] = 255;
                            }
                        }
                    }
                    break;
                }
            }
        }
    }
    return out;
}

std::vector<ChopTileCandidate> extract_chop_tile_candidates(const ImageView& tile_mask,
                                                            Point feet,
                                                            double heading,
                                                            double scale,
                                                            bool using_ai) {
    std::vector<ChopTileCandidate> out;
    if (tile_mask.empty() || tile_mask.channels() != 1 || !std::isfinite(heading) ||
        !std::isfinite(scale) || scale <= 0.1) {
        return out;
    }

    Image split_buf;
    ImageView scan_view = tile_mask;
    if (using_ai) {
        split_buf = split_oversized_ai_blobs(tile_mask, scale);
        if (!split_buf.empty()) {
            scan_view = split_buf.view();
        }
    }

    const auto& cfg = active_chop_tile_profile();
    const int w = scan_view.width();
    const int h = scan_view.height();
    const double inv_scale = 1.0 / scale;
    const double inv_area_scale = inv_scale * inv_scale;
    const double ux = std::cos(heading);
    const double uy = std::sin(heading);

    // 扫描窗口覆盖前方路侧及身后 260px（#762 晚露点位回退窗口）。
    const int win_r = static_cast<int>(std::ceil(cfg.scan_win_radius_720 * scale));
    const int x0 = std::max(0, feet.x - win_r);
    const int y0 = std::max(0, feet.y - win_r);
    const int x1 = std::min(w, feet.x + win_r);
    const int y1 = std::min(h, feet.y + win_r);
    const int rw = x1 - x0;
    const int rh = y1 - y0;
    if (rw <= 0 || rh <= 0) {
        return out;
    }

    const double min_partial_area = static_cast<double>(
        using_ai ? cfg.task_ai_partial_min_area_px_720 : cfg.task_partial_min_area_px_720);
    const double min_partial_side = static_cast<double>(
        using_ai ? cfg.task_ai_partial_min_side_px_720 : cfg.task_partial_min_side_px_720);
    const double min_partial_fill =
        using_ai ? cfg.task_ai_partial_min_fill : cfg.task_partial_min_fill;
    const double trust_area = static_cast<double>(
        using_ai ? cfg.task_ai_trust_area_px_720 : cfg.task_min_area_px_720);

    std::vector<std::uint8_t> visited(static_cast<std::size_t>(rw) * static_cast<std::size_t>(rh), 0);
    std::vector<Point> comp;
    for (int y = y0; y < y1; ++y) {
        const std::uint8_t* row = scan_view.row(y);
        for (int x = x0; x < x1; ++x) {
            const std::size_t idx =
                static_cast<std::size_t>(y - y0) * static_cast<std::size_t>(rw) + static_cast<std::size_t>(x - x0);
            if (row[x] == 0 || visited[idx]) continue;
            comp.clear();
            comp.push_back({x, y});
            visited[idx] = 1;
            int bx0 = x, bx1 = x, by0 = y, by1 = y;
            double sum_x = 0.0;
            double sum_y = 0.0;
            for (std::size_t qi = 0; qi < comp.size(); ++qi) {
                const Point q = comp[qi];
                sum_x += static_cast<double>(q.x);
                sum_y += static_cast<double>(q.y);
                if (q.x < bx0) bx0 = q.x;
                if (q.x > bx1) bx1 = q.x;
                if (q.y < by0) by0 = q.y;
                if (q.y > by1) by1 = q.y;
                for (int dy8 = -1; dy8 <= 1; ++dy8) {
                    const int ny = q.y + dy8;
                    if (ny < y0 || ny >= y1) continue;
                    const std::uint8_t* nrow = scan_view.row(ny);
                    for (int dx8 = -1; dx8 <= 1; ++dx8) {
                        if (dx8 == 0 && dy8 == 0) continue;
                        const int nx = q.x + dx8;
                        if (nx < x0 || nx >= x1) continue;
                        const std::size_t ni =
                            static_cast<std::size_t>(ny - y0) * static_cast<std::size_t>(rw) +
                            static_cast<std::size_t>(nx - x0);
                        if (nrow[nx] == 0 || visited[ni]) continue;
                        visited[ni] = 1;
                        comp.push_back({nx, ny});
                    }
                }
            }

            const double area_720 = static_cast<double>(comp.size()) * inv_area_scale;
            const double bw_720 = static_cast<double>(bx1 - bx0 + 1) * inv_scale;
            const double bh_720 = static_cast<double>(by1 - by0 + 1) * inv_scale;
            const double fill = area_720 / std::max(1.0, bw_720 * bh_720);
            if (bw_720 > cfg.task_max_box_w_720 ||
                bh_720 > cfg.task_max_box_h_720) {
                continue;
            }

            const bool is_whole = (area_720 >= static_cast<double>(cfg.task_min_area_px_720));
            const bool is_small_valid =
                !is_whole &&
                area_720 >= min_partial_area &&
                std::min(bw_720, bh_720) >= min_partial_side &&
                fill >= min_partial_fill;
            if (!is_whole && !is_small_valid) continue;
            if (is_whole && fill < cfg.whole_min_fill) continue;

            const double cx = sum_x / static_cast<double>(comp.size());
            const double cy = sum_y / static_cast<double>(comp.size());
            const double dx_720 = (cx - static_cast<double>(feet.x)) * inv_scale;
            const double dy_720 = (cy - static_cast<double>(feet.y)) * inv_scale;
            const double along_720 = ux * dx_720 + uy * dy_720;
            const double across_720 = -uy * dx_720 + ux * dy_720;

            const double abs_across = std::abs(across_720);
            if (abs_across < cfg.task_side_dx_min_720 ||
                abs_across > cfg.task_side_dx_max_720) {
                continue;
            }
            const bool is_partial = (area_720 < trust_area);
            if (is_partial && std::abs(along_720) > cfg.task_partial_max_dy_720) {
                continue;
            }

            ChopTileCandidate cand{};
            cand.side = (across_720 < 0.0) ? -1 : 1;
            cand.center = {static_cast<int>(std::lround(cx)), static_cast<int>(std::lround(cy))};
            cand.along_720 = along_720;
            cand.across_720 = across_720;
            cand.area_px_720 = area_720;
            cand.bbox_w_720 = bw_720;
            cand.bbox_h_720 = bh_720;
            cand.fill_ratio = fill;
            cand.is_partial = is_partial;
            out.push_back(cand);
        }
    }
    return out;
}

std::vector<ChopTileCandidate> ChopTileTrustTracker::update_and_filter(
    const std::vector<ChopTileCandidate>& fresh,
    double step_along_720,
    double step_across_720,
    int trust_min_area_px_720) {
    const auto& cfg = active_chop_tile_profile();
    const double match_tol_720 = cfg.track_match_tol_720;
    const int max_misses = cfg.track_max_misses;
    const int eff_trust_min_area =
        (trust_min_area_px_720 > 0) ? trust_min_area_px_720 : cfg.task_min_area_px_720;

    for (auto& s : seen_) {
        s.pred_along_720 -= step_along_720;
        s.pred_across_720 -= step_across_720;
        ++s.misses;
    }

    std::vector<bool> track_matched(seen_.size(), false);
    std::vector<ChopTileCandidate> trusted;
    trusted.reserve(fresh.size());

    for (const auto& t : fresh) {
        int best_idx = -1;
        double best_dist = match_tol_720;
        for (std::size_t i = 0; i < seen_.size(); ++i) {
            if (track_matched[i] || seen_[i].side != t.side) continue;
            const double d = std::hypot(seen_[i].pred_along_720 - t.along_720,
                                        seen_[i].pred_across_720 - t.across_720);
            if (d <= best_dist) {
                best_dist = d;
                best_idx = static_cast<int>(i);
            }
        }
        int hits = 1;
        if (best_idx >= 0) {
            auto& s = seen_[static_cast<std::size_t>(best_idx)];
            track_matched[static_cast<std::size_t>(best_idx)] = true;
            s.pred_along_720 = t.along_720;
            s.pred_across_720 = t.across_720;
            s.misses = 0;
            ++s.hits;
            hits = s.hits;
        } else {
            seen_.push_back(SeenTile{t.side, t.along_720, t.across_720, 1, 0});
            track_matched.push_back(true);
            hits = 1;
        }

        const bool single_frame_ok =
            (!t.is_partial) || (t.area_px_720 >= static_cast<double>(eff_trust_min_area));
        if (single_frame_ok || hits >= cfg.seen_tile_min_hits) {
            trusted.push_back(t);
        }
    }

    seen_.erase(std::remove_if(seen_.begin(), seen_.end(),
                               [max_misses](const SeenTile& s) { return s.misses > max_misses; }),
                seen_.end());
    return trusted;
}

void ChopTileTrustTracker::rotate_quarter_turns(int quarter_turns) {
    if (quarter_turns == 0) return;
    constexpr double kForeshorten = 0.72;
    std::vector<SeenTile> rotated;
    rotated.reserve(seen_.size());
    for (const auto& s : seen_) {
        double gx = s.pred_across_720;
        double gy = s.pred_along_720 / kForeshorten;
        for (int k = 0; k < std::abs(quarter_turns); ++k) {
            const double nx = (quarter_turns > 0) ? gy : -gy;
            const double ny = (quarter_turns > 0) ? -gx : gx;
            gx = nx;
            gy = ny;
        }
        const double along = gy * kForeshorten;
        if (std::abs(gx) <= 260.0 && along >= -80.0 && along <= 260.0) {
            rotated.push_back(SeenTile{gx > 0.0 ? 1 : -1, along, gx, s.hits, s.misses});
        }
    }
    seen_ = std::move(rotated);
}

ChopStationPick pick_trusted_chop_station(const std::vector<ChopTileCandidate>& trusted,
                                          double max_abs_along_720,
                                          bool allow_opposite_pair) {
    bool has_left = false;
    bool has_right = false;
    double best_left_abs = std::numeric_limits<double>::infinity();
    double best_right_abs = std::numeric_limits<double>::infinity();
    double best_left_along = 0.0;
    double best_right_along = 0.0;
    Point left_pt{};
    Point right_pt{};

    for (const auto& t : trusted) {
        const double abs_a = std::abs(t.along_720);
        if (abs_a > max_abs_along_720) continue;
        if (t.side < 0) {
            if (!has_left || abs_a < best_left_abs) {
                has_left = true;
                best_left_abs = abs_a;
                best_left_along = t.along_720;
                left_pt = t.center;
            }
        } else if (t.side > 0) {
            if (!has_right || abs_a < best_right_abs) {
                has_right = true;
                best_right_abs = abs_a;
                best_right_along = t.along_720;
                right_pt = t.center;
            }
        }
    }

    const auto& cfg = active_chop_tile_profile();
    ChopStationPick pick{};
    if (has_left && has_right) {
        if (allow_opposite_pair &&
            std::abs(best_left_along - best_right_along) <= cfg.opposite_pair_tol_720) {
            pick.found = true;
            pick.has_opposite_pair = true;
            if (best_left_abs <= best_right_abs) {
                pick.side = -1;
                pick.station = left_pt;
            } else {
                pick.side = 1;
                pick.station = right_pt;
            }
            return pick;
        }
        pick.ambiguous = true;
        return pick;
    }
    if (has_left) {
        pick.found = true;
        pick.side = -1;
        pick.station = left_pt;
    } else if (has_right) {
        pick.found = true;
        pick.side = 1;
        pick.station = right_pt;
    }
    return pick;
}

BehindRevealPick pick_behind_reveal_station(const std::vector<ChopTileCandidate>& trusted,
                                            bool recently_chopped_behind) {
    const auto& cfg = active_chop_tile_profile();
    BehindRevealPick pick{};
    double best_back = std::numeric_limits<double>::infinity();
    for (const auto& t : trusted) {
        if (t.area_px_720 < static_cast<double>(cfg.task_min_area_px_720)) continue;
        // along_720 < 0 表示在角色脚下后方。
        const double back_dist = -t.along_720;
        if (back_dist < cfg.behind_reveal_min_dy_720 ||
            back_dist > cfg.behind_reveal_max_dy_720) {
            continue;
        }
        if (recently_chopped_behind && back_dist <= cfg.behind_reveal_memory_guard_dy_720) {
            continue;
        }
        if (back_dist < best_back) {
            best_back = back_dist;
            pick.found = true;
            pick.side = t.side;
            pick.station = t.center;
            pick.back_dist_720 = back_dist;
        }
    }
    return pick;
}

std::optional<CornerLegFit> fit_corner_anchored_leg(const std::vector<std::pair<int, double>>& row_points,
                                                    double ox,
                                                    double oy,
                                                    double scale) {
    const auto& cfg = active_chop_tile_profile();
    if (static_cast<int>(row_points.size()) < cfg.leg_min_inlier_rows ||
        !std::isfinite(ox) || !std::isfinite(oy) || !std::isfinite(scale) || scale <= 0.1) {
        return std::nullopt;
    }

    const double inlier_tol = cfg.leg_inlier_px_720 * scale;
    const double near_px = cfg.leg_near_px_720 * scale;
    const double dist_div = 20.0 * scale;

    const std::size_t n = row_points.size();
    const std::size_t step = std::max<std::size_t>(1, n / 40);
    std::optional<CornerLegFit> best;

    for (std::size_t i = 0; i < n; i += step) {
        const double y1 = static_cast<double>(row_points[i].first);
        const double x1 = row_points[i].second;
        for (std::size_t j = i + 1; j < n; j += step) {
            const double y2 = static_cast<double>(row_points[j].first);
            const double dy = y2 - y1;
            if (std::abs(dy) < 12.0 * scale) continue;
            const double x2 = row_points[j].second;
            const double b = (x2 - x1) / dy;
            if (std::abs(b) > 0.75) continue;
            const double a = x1 + b * (oy - y1);
            int cnt = 0;
            for (const auto& pt : row_points) {
                const double pred_x = a + b * (static_cast<double>(pt.first) - oy);
                if (std::abs(pt.second - pred_x) <= inlier_tol) ++cnt;
            }
            if (cnt < cfg.leg_min_inlier_rows) continue;
            const double foot_dist = std::abs(a - ox);
            const bool is_near = (foot_dist <= near_px);
            const double score = static_cast<double>(cnt) - (foot_dist / dist_div) + (is_near ? 1000.0 : 0.0);
            if (!best.has_value() || score > best->score) {
                best = CornerLegFit{a, b, cnt, score, is_near};
            }
        }
    }
    return best;
}

} // namespace petit
