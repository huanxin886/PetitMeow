#include "petit/grid_diff_localizer.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <set>
#include <utility>

#include "petit/common/math/stats.hpp"

namespace petit::nav {

namespace {

double positive_mod(double x, double modulus) noexcept {
    const double r = std::fmod(x, modulus);
    return (r < 0.0) ? (r + modulus) : r;
}

double wrap_180_deg(double deg) noexcept {
    double y = positive_mod(deg, 360.0);
    if (std::abs(y - 360.0) < 1e-9 || std::abs(y) < 1e-9) {
        return 0.0;
    }
    return (y > 180.0) ? (y - 360.0) : y;
}

struct Peak1D {
    double pos = 0.0;
    double strength = 0.0;
};

struct BandPoint {
    double y_mid = 0.0;
    double x = 0.0;
    double strength = 0.0;
};

struct FittedVLine {
    double x_mid = 0.0;
    double intercept_norm = 0.0;
    double slope_norm = 0.0;
    double weight_sum = 0.0;
};

double parabolic_subpixel(double a, double b, double c) noexcept {
    const double denom = a - 2.0 * b + c;
    if (std::abs(denom) <= 1e-9) {
        return 0.0;
    }
    return 0.5 * (a - c) / denom;
}

int count_distinct_below(const std::vector<const RowTurnOverlapSample*>& group) {
    std::set<int> ids;
    for (const auto* s : group) {
        ids.insert(s->below_tile_id);
    }
    return static_cast<int>(ids.size());
}

int count_distinct_above(const std::vector<const RowTurnOverlapSample*>& group) {
    std::set<int> ids;
    for (const auto* s : group) {
        ids.insert(s->above_tile_id);
    }
    return static_cast<int>(ids.size());
}

} // namespace

int elevation_tier_to_parallax_layer(int tier) noexcept {
    return std::max(0, tier - 1);
}

GridPoint apply_elevation_parallax(double col, double row, double layer, double coeff) noexcept {
    const double eff_layer = (std::isfinite(layer) && layer > 0.0) ? layer : 0.0;
    const double eff_coeff = std::isfinite(coeff) ? coeff : 0.0;
    return GridPoint{col, row - eff_layer * eff_coeff};
}

GridPoint remove_elevation_parallax(double col, double row, double layer, double coeff) noexcept {
    const double eff_layer = (std::isfinite(layer) && layer > 0.0) ? layer : 0.0;
    const double eff_coeff = std::isfinite(coeff) ? coeff : 0.0;
    return GridPoint{col, row + eff_layer * eff_coeff};
}

std::optional<GridPoint> PerspectiveGridFit::project(UvPoint anchor_uv) const noexcept {
    if (!std::isfinite(anchor_uv.u) || !std::isfinite(anchor_uv.v) ||
        !std::isfinite(col_span) || std::abs(col_span) < 1e-9 ||
        !std::isfinite(y0_norm) || !std::isfinite(y1_norm) ||
        std::abs(y1_norm - y0_norm) < 1e-9) {
        return std::nullopt;
    }
    const double ax = anchor_uv.u;
    const double ay = anchor_uv.v;
    const double x0 = x0_intercept_norm + x0_slope_per_y_norm * ay;
    const double x1 = x1_intercept_norm + x1_slope_per_y_norm * ay;
    const double p_at_y = (x1 - x0) / col_span;
    const double x0_y1 = x0_intercept_norm + x0_slope_per_y_norm * y1_norm;
    const double x1_y1 = x1_intercept_norm + x1_slope_per_y_norm * y1_norm;
    const double p_at_y1 = (x1_y1 - x0_y1) / col_span;
    if (!std::isfinite(p_at_y) || std::abs(p_at_y) < 1e-9 || !std::isfinite(p_at_y1)) {
        return std::nullopt;
    }
    const double col = col0 + (ax - x0) / p_at_y;
    const double row =
        row0 + (row1 - row0) * ((ay - y0_norm) / (y1_norm - y0_norm)) * (p_at_y1 / p_at_y);
    if (!std::isfinite(col) || !std::isfinite(row)) {
        return std::nullopt;
    }
    return GridPoint{col, row};
}

std::optional<PerspectiveGridFit> extract_green_grid_perspective_fit(
    const ImageView& plain,
    const ImageView& grid,
    int chunk_cells,
    std::optional<UvPoint> anchor_uv) {
    if (plain.empty() || grid.empty() ||
        plain.width() != grid.width() || plain.height() != grid.height() ||
        plain.channels() < 3 || grid.channels() < 3 ||
        chunk_cells <= 0) {
        return std::nullopt;
    }
    const int fw = plain.width();
    const int fh = plain.height();
    if (fh < 240 || fw < 320) {
        return std::nullopt;
    }

    const int y_top = std::clamp(static_cast<int>(std::lround(static_cast<double>(fh) * 0.076)), 0, fh);
    const int y_bot = std::clamp(static_cast<int>(std::lround(static_cast<double>(fh) * 0.743)), y_top, fh);
    const int x_l = std::clamp(static_cast<int>(std::lround(static_cast<double>(fw) * 0.090)), 0, fw);
    const int x_r = std::clamp(static_cast<int>(std::lround(static_cast<double>(fw) * 0.973)), x_l, fw);
    // 屏蔽右上角「区域负荷显示」网格开关按钮区域 [0.742..0.973] x [0.076..0.132]。
    const int y_tog = std::clamp(static_cast<int>(std::lround(static_cast<double>(fh) * 0.132)), y_top, y_bot);
    const int x_tog = std::clamp(static_cast<int>(std::lround(static_cast<double>(fw) * 0.742)), x_l, x_r);

    const int roi_w = x_r - x_l;
    const int roi_h = y_bot - y_top;
    if (roi_w < 32 || roi_h < 20) {
        return std::nullopt;
    }

    std::vector<float> roi(static_cast<std::size_t>(roi_w) * static_cast<std::size_t>(roi_h), 0.0f);
    const int ch_p = plain.channels();
    const int ch_g = grid.channels();
    for (int ry = 0; ry < roi_h; ++ry) {
        const int y = y_top + ry;
        const bool in_toggle_y = (y < y_tog);
        const std::uint8_t* rp = plain.row(y);
        const std::uint8_t* rg = grid.row(y);
        float* dst = roi.data() + static_cast<std::size_t>(ry) * static_cast<std::size_t>(roi_w);
        for (int rx = 0; rx < roi_w; ++rx) {
            const int x = x_l + rx;
            if (in_toggle_y && x >= x_tog) {
                continue;
            }
            const std::uint8_t* pp = rp + static_cast<std::size_t>(x) * static_cast<std::size_t>(ch_p);
            const std::uint8_t* pg = rg + static_cast<std::size_t>(x) * static_cast<std::size_t>(ch_g);
            const float db = static_cast<float>(pg[0]) - static_cast<float>(pp[0]);
            const float dg = static_cast<float>(pg[1]) - static_cast<float>(pp[1]);
            const float dr = static_cast<float>(pg[2]) - static_cast<float>(pp[2]);
            const float g_sig = dg - 0.5f * (db + dr);
            if (g_sig > 0.0f) {
                dst[rx] = g_sig;
            }
        }
    }

    // 1. 水平绿线亚像素峰拟合。
    const int hx0 = std::clamp(static_cast<int>(std::lround(static_cast<double>(fw) * 0.10)), x_l, x_r) - x_l;
    const int hx1 = std::clamp(static_cast<int>(std::lround(static_cast<double>(fw) * 0.96)), x_l, x_r) - x_l;
    if (hx1 <= hx0 || roi_h <= 13) {
        return std::nullopt;
    }

    std::vector<double> y_prof(static_cast<std::size_t>(roi_h), 0.0);
    const double inv_hx = 1.0 / static_cast<double>(hx1 - hx0);
    for (int ry = 0; ry < roi_h; ++ry) {
        const float* row_ptr = roi.data() + static_cast<std::size_t>(ry) * static_cast<std::size_t>(roi_w);
        double sum = 0.0;
        for (int rx = hx0; rx < hx1; ++rx) {
            sum += static_cast<double>(row_ptr[rx]);
        }
        y_prof[static_cast<std::size_t>(ry)] = sum * inv_hx;
    }

    std::vector<double> y_prof_copy = y_prof;
    const double y_thr = std::max(0.35, common::median_small(y_prof_copy) * 4.0);
    std::vector<Peak1D> y_peaks;
    for (int i = 6; i < roi_h - 6; ++i) {
        const double cur = y_prof[static_cast<std::size_t>(i)];
        if (cur <= y_thr) {
            continue;
        }
        double win_max = cur;
        for (int k = i - 6; k <= i + 6; ++k) {
            win_max = std::max(win_max, y_prof[static_cast<std::size_t>(k)]);
        }
        if (cur >= win_max) {
            const double sub = parabolic_subpixel(
                y_prof[static_cast<std::size_t>(i - 1)],
                cur,
                y_prof[static_cast<std::size_t>(i + 1)]);
            y_peaks.push_back(Peak1D{static_cast<double>(y_top + i) + sub, cur});
        }
    }
    std::sort(y_peaks.begin(), y_peaks.end(),
              [](const Peak1D& a, const Peak1D& b) { return a.pos < b.pos; });
    const double merge_y_spacing = std::max(16.0, static_cast<double>(fh) * 0.032);
    std::vector<Peak1D> merged_y;
    for (const auto& pk : y_peaks) {
        if (!merged_y.empty() && std::abs(pk.pos - merged_y.back().pos) < merge_y_spacing) {
            if (pk.strength > merged_y.back().strength) {
                merged_y.back() = pk;
            }
        } else {
            merged_y.push_back(pk);
        }
    }

    // 2. 五条水平带跨带聚类拟合透视斜竖线 x(y) = intercept + slope * y。
    const int y_band_start = y_top + static_cast<int>(static_cast<double>(fh) * 0.02);
    const int y_band_end = y_bot - static_cast<int>(static_cast<double>(fh) * 0.02);
    std::array<int, 6> band_edges{};
    for (int k = 0; k < 6; ++k) {
        const double frac = static_cast<double>(k) / 5.0;
        band_edges[static_cast<std::size_t>(k)] = std::clamp(
            static_cast<int>(static_cast<double>(y_band_start) +
                             static_cast<double>(y_band_end - y_band_start) * frac),
            y_top, y_bot);
    }
    const double mid_y_ref = 0.5 * static_cast<double>(y_top + y_bot);
    std::vector<std::vector<BandPoint>> tracks;
    std::vector<double> xp(static_cast<std::size_t>(roi_w), 0.0);

    for (int bi = 0; bi < 5; ++bi) {
        const int by0 = band_edges[static_cast<std::size_t>(bi)];
        const int by1 = band_edges[static_cast<std::size_t>(bi + 1)];
        if (by1 <= by0 + 4) {
            continue;
        }
        const double y_mid = 0.5 * static_cast<double>(by0 + by1);
        std::fill(xp.begin(), xp.end(), 0.0);
        for (int y = by0; y < by1; ++y) {
            const float* row_ptr =
                roi.data() + static_cast<std::size_t>(y - y_top) * static_cast<std::size_t>(roi_w);
            for (int rx = 0; rx < roi_w; ++rx) {
                xp[static_cast<std::size_t>(rx)] += static_cast<double>(row_ptr[rx]);
            }
        }
        const double inv_band_h = 1.0 / static_cast<double>(by1 - by0);
        for (double& v : xp) {
            v *= inv_band_h;
        }

        std::vector<double> xp_copy = xp;
        const double thr = std::max(0.35, common::median_small(xp_copy) * 4.0);
        std::vector<Peak1D> raw_pts;
        for (int i = 12; i < roi_w - 12; ++i) {
            const double cur = xp[static_cast<std::size_t>(i)];
            if (cur <= thr) {
                continue;
            }
            double win_max = cur;
            for (int k = i - 12; k <= i + 12; ++k) {
                win_max = std::max(win_max, xp[static_cast<std::size_t>(k)]);
            }
            if (cur >= win_max) {
                const double sub = parabolic_subpixel(
                    xp[static_cast<std::size_t>(i - 1)],
                    cur,
                    xp[static_cast<std::size_t>(i + 1)]);
                raw_pts.push_back(Peak1D{static_cast<double>(x_l + i) + sub, cur});
            }
        }
        // 同带平顶峰去重：确保每条竖线在单个水平带内只贡献 1 个观测点，避免虚增轨长满足 >=3 条件。
        std::vector<Peak1D> pts;
        for (const auto& pk : raw_pts) {
            if (!pts.empty() && std::abs(pk.pos - pts.back().pos) < 12.0) {
                if (pk.strength > pts.back().strength) {
                    pts.back() = pk;
                }
            } else {
                pts.push_back(pk);
            }
        }
        if (!pts.empty()) {
            double mxs = 0.0;
            for (const auto& pk : pts) {
                mxs = std::max(mxs, pk.strength);
            }
            const double min_keep = std::max(1.0, mxs * 0.28);
            pts.erase(std::remove_if(pts.begin(), pts.end(),
                                     [min_keep](const Peak1D& pk) { return pk.strength < min_keep; }),
                      pts.end());
        }

        const double max_match_dx = std::max(16.0, static_cast<double>(fw) * 0.018);
        for (const auto& pk : pts) {
            std::size_t best_idx = tracks.size();
            double best_dx = max_match_dx;
            for (std::size_t ti = 0; ti < tracks.size(); ++ti) {
                const BandPoint& last = tracks[ti].back();
                if (std::abs(y_mid - last.y_mid) < 1.0) {
                    continue;
                }
                const double lim = std::max(14.0, 0.14 * std::abs(y_mid - last.y_mid));
                const double dx = std::abs(pk.pos - last.x);
                if (dx <= lim && dx < best_dx) {
                    best_dx = dx;
                    best_idx = ti;
                }
            }
            if (best_idx < tracks.size()) {
                tracks[best_idx].push_back(BandPoint{y_mid, pk.pos, pk.strength});
            } else {
                tracks.push_back({BandPoint{y_mid, pk.pos, pk.strength}});
            }
        }
    }

    // 对跨 >=3 个水平带的竖线轨迹执行加权线性最小二乘拟合（与上游 W@A 保持 W_k = w_k^2 权重一致）。
    std::vector<FittedVLine> vlines;
    for (const auto& track : tracks) {
        if (track.size() < 3u) {
            continue;
        }
        double sum_w2 = 0.0;
        double sum_w2_y = 0.0;
        double sum_w2_x = 0.0;
        double sum_w = 0.0;
        for (const auto& pt : track) {
            const double w = std::max(0.0, pt.strength);
            const double w2 = w * w;
            sum_w += w;
            sum_w2 += w2;
            sum_w2_y += w2 * pt.y_mid;
            sum_w2_x += w2 * pt.x;
        }
        if (sum_w2 <= 1e-12) {
            continue;
        }
        const double mean_y = sum_w2_y / sum_w2;
        const double mean_x = sum_w2_x / sum_w2;
        double s_yy = 0.0;
        double s_yx = 0.0;
        for (const auto& pt : track) {
            const double w = std::max(0.0, pt.strength);
            const double w2 = w * w;
            const double dy = pt.y_mid - mean_y;
            const double dx = pt.x - mean_x;
            s_yy += w2 * dy * dy;
            s_yx += w2 * dy * dx;
        }
        if (s_yy <= 1e-9) {
            continue;
        }
        const double b_px = s_yx / s_yy;
        const double a_px = mean_x - b_px * mean_y;
        vlines.push_back(FittedVLine{
            a_px + b_px * mid_y_ref,
            a_px / static_cast<double>(fw),
            b_px * static_cast<double>(fh) / static_cast<double>(fw),
            sum_w,
        });
    }
    std::sort(vlines.begin(), vlines.end(),
              [](const FittedVLine& a, const FittedVLine& b) { return a.x_mid < b.x_mid; });
    if (vlines.size() < 2u) {
        return std::nullopt;
    }

    // 3. 筛选间距位于 [0.165, 0.245]*w 的紧邻 16 格竖线对，优先包住 anchor_uv。
    const double min_dx = static_cast<double>(fw) * 0.165;
    const double max_dx = static_cast<double>(fw) * 0.245;
    const double ax_px = anchor_uv.has_value()
                             ? (anchor_uv->u * static_cast<double>(fw))
                             : (static_cast<double>(fw) * 0.50);
    const double ay_px = anchor_uv.has_value()
                             ? (anchor_uv->v * static_cast<double>(fh))
                             : (static_cast<double>(fh) * 0.43);
    const double ay_norm = ay_px / static_cast<double>(fh);

    auto vline_x_at_anchor = [ay_norm, fw](const FittedVLine& vl) noexcept {
        return (vl.intercept_norm + vl.slope_norm * ay_norm) * static_cast<double>(fw);
    };

    bool has_v_pair = false;
    std::size_t best_vi = 0;
    std::size_t best_vj = 0;
    int best_v_brackets = -1;
    double best_v_neg_dist = -std::numeric_limits<double>::infinity();
    double best_v_strength = -std::numeric_limits<double>::infinity();

    for (std::size_t i = 0; i < vlines.size(); ++i) {
        const double xi_a = vline_x_at_anchor(vlines[i]);
        for (std::size_t j = i + 1u; j < vlines.size(); ++j) {
            const double xj_a = vline_x_at_anchor(vlines[j]);
            const double dx_mid = vlines[j].x_mid - vlines[i].x_mid;
            const double dx_a = xj_a - xi_a;
            if (dx_mid < min_dx || dx_mid > max_dx ||
                dx_a < min_dx * 0.85 || dx_a > max_dx * 1.15) {
                continue;
            }
            const int brackets = (xi_a - 2.0 <= ax_px && ax_px <= xj_a + 2.0) ? 1 : 0;
            const double neg_dist = -std::abs(0.5 * (xi_a + xj_a) - ax_px);
            const double strength = vlines[i].weight_sum + vlines[j].weight_sum;
            const bool better =
                !has_v_pair ||
                (brackets > best_v_brackets) ||
                (brackets == best_v_brackets && neg_dist > best_v_neg_dist) ||
                (brackets == best_v_brackets && neg_dist == best_v_neg_dist && strength > best_v_strength);
            if (better) {
                has_v_pair = true;
                best_vi = i;
                best_vj = j;
                best_v_brackets = brackets;
                best_v_neg_dist = neg_dist;
                best_v_strength = strength;
            }
        }
    }
    if (!has_v_pair) {
        return std::nullopt;
    }

    const FittedVLine& vl0 = vlines[best_vi];
    const FittedVLine& vl1 = vlines[best_vj];
    const double x_step_px = vl1.x_mid - vl0.x_mid;

    // 4. 筛选间距位于 [0.25, 0.40]*h 的水平绿线对，优先包住 anchor_uv.v；单线可见时按 0.895 纵横比推算。
    const double min_dy = static_cast<double>(fh) * 0.25;
    const double max_dy = static_cast<double>(fh) * 0.40;
    bool has_y_pair = false;
    double y0_px = 0.0;
    double y1_px = 0.0;
    int best_y_brackets = -1;
    double best_y_neg_dist = -std::numeric_limits<double>::infinity();

    for (std::size_t i = 0; i < merged_y.size(); ++i) {
        const double yi = merged_y[i].pos;
        for (std::size_t j = i + 1u; j < merged_y.size(); ++j) {
            const double yj = merged_y[j].pos;
            const double dy = yj - yi;
            if (dy < min_dy || dy > max_dy) {
                continue;
            }
            const int brackets = (yi - 2.0 <= ay_px && ay_px <= yj + 2.0) ? 1 : 0;
            const double neg_dist = -std::abs(0.5 * (yi + yj) - ay_px);
            const bool better =
                !has_y_pair ||
                (brackets > best_y_brackets) ||
                (brackets == best_y_brackets && neg_dist > best_y_neg_dist);
            if (better) {
                has_y_pair = true;
                y0_px = yi;
                y1_px = yj;
                best_y_brackets = brackets;
                best_y_neg_dist = neg_dist;
            }
        }
    }
    if (!has_y_pair) {
        if (merged_y.empty()) {
            return std::nullopt;
        }
        double y_main = merged_y.front().pos;
        double min_abs = std::abs(y_main - ay_px);
        for (const auto& pk : merged_y) {
            const double d = std::abs(pk.pos - ay_px);
            if (d < min_abs) {
                min_abs = d;
                y_main = pk.pos;
            }
        }
        const double est_dy = x_step_px * 0.895;
        if (ay_px >= y_main) {
            y0_px = y_main;
            y1_px = y_main + est_dy;
        } else {
            y0_px = y_main - est_dy;
            y1_px = y_main;
        }
    }

    return PerspectiveGridFit{
        0.0,
        static_cast<double>(chunk_cells),
        vl0.intercept_norm,
        vl0.slope_norm,
        vl1.intercept_norm,
        vl1.slope_norm,
        0.0,
        static_cast<double>(chunk_cells),
        y0_px / static_cast<double>(fh),
        y1_px / static_cast<double>(fh),
    };
}

GridPoint green_grid_phase_to_continuous(double col_phase_mod,
                                         double row_phase_mod,
                                         GridPoint prior_cell,
                                         double elevation_m,
                                         double meters_per_cell,
                                         double parallax_cells_per_layer,
                                         double row_offset_cells,
                                         int chunk_cells) noexcept {
    const double cs = (chunk_cells > 0) ? static_cast<double>(chunk_cells) : 16.0;
    const double mpc = (std::isfinite(meters_per_cell) && meters_per_cell > 1e-6)
                           ? meters_per_cell
                           : kLevelM;
    const double elev_layers = std::isfinite(elevation_m) ? (elevation_m / mpc) : 0.0;
    const double pu = positive_mod(col_phase_mod, cs);
    const double pv_cont = positive_mod(
        row_phase_mod + parallax_cells_per_layer * elev_layers + row_offset_cells,
        cs);
    const double u_unwrapped = std::round((prior_cell.col - pu) / cs) * cs + pu;
    const double v_unwrapped = std::round((prior_cell.row - pv_cont) / cs) * cs + pv_cont;
    return GridPoint{u_unwrapped, v_unwrapped};
}

std::optional<PhaseLockResult> resolve_phase_lock_without_atlas(
    const ImageView& plain,
    const ImageView& grid,
    UvPoint anchor_uv,
    GridPoint prior_cell,
    const PhaseLockWorldGrid& world_grid,
    double elevation_m,
    double parallax_cells_per_layer,
    double row_offset_cells) {
    if (!std::isfinite(prior_cell.col) || !std::isfinite(prior_cell.row) ||
        world_grid.chunk_cells <= 0) {
        return std::nullopt;
    }
    const auto fit = extract_green_grid_perspective_fit(
        plain, grid, world_grid.chunk_cells, anchor_uv);
    if (!fit.has_value()) {
        return std::nullopt;
    }
    const auto rel = fit->project(anchor_uv);
    if (!rel.has_value()) {
        return std::nullopt;
    }
    const GridPoint pt = green_grid_phase_to_continuous(
        rel->col,
        rel->row,
        prior_cell,
        elevation_m,
        world_grid.meters_per_cell,
        parallax_cells_per_layer,
        row_offset_cells,
        world_grid.chunk_cells);
    if (!std::isfinite(pt.col) || !std::isfinite(pt.row)) {
        return std::nullopt;
    }
    if (world_grid.width > 0 && (pt.col < 0.0 || pt.col > static_cast<double>(world_grid.width))) {
        return std::nullopt;
    }
    if (world_grid.height > 0 && (pt.row < 0.0 || pt.row > static_cast<double>(world_grid.height))) {
        return std::nullopt;
    }
    return PhaseLockResult{pt, 0.96, 1.0, 0.10, true, *fit};
}

StepTransitionKind classify_step_transition(double delta_height_m) noexcept {
    if (!std::isfinite(delta_height_m)) {
        return StepTransitionKind::Blocked;
    }
    // JUMP_RULES_VERSION = 2：|dh| <= 0.33m 允许免跳平走；单层 0.60m 下落亦必须走显式下跳边。
    if (delta_height_m >= -kStepDownFreeM && delta_height_m <= kWalkStepTolM) {
        return StepTransitionKind::FreeWalk;
    }
    if (delta_height_m > kWalkStepTolM && delta_height_m <= kJumpUpMaxM) {
        return StepTransitionKind::JumpUp;
    }
    if (delta_height_m < -kStepDownFreeM && delta_height_m >= -kJumpDownMaxM) {
        return StepTransitionKind::JumpDown;
    }
    return StepTransitionKind::Blocked;
}

TerrainJumpTable rebuild_terrain_jump_edges(int width,
                                            int height,
                                            const std::vector<float>& height_m,
                                            const std::vector<std::uint8_t>& walkable_mask,
                                            double cell_meters,
                                            bool include_diagonal) {
    TerrainJumpTable table{};
    table.width = width;
    table.height = height;
    table.cell_meters = (std::isfinite(cell_meters) && cell_meters > 0.0) ? cell_meters : kLevelM;
    table.rules_version = kJumpRulesVersion;

    if (width <= 0 || height <= 0) {
        return table;
    }
    const std::size_t total = static_cast<std::size_t>(width) * static_cast<std::size_t>(height);
    if (height_m.size() != total || walkable_mask.size() != total) {
        return table;
    }

    constexpr int kDx[8] = {1, -1, 0, 0, 1, 1, -1, -1};
    constexpr int kDy[8] = {0, 0, 1, -1, 1, -1, 1, -1};
    const int dir_count = include_diagonal ? 8 : 4;
    constexpr double kSqrt2 = 1.4142135623730950488;

    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < width; ++x) {
            const std::size_t idx = static_cast<std::size_t>(y) * static_cast<std::size_t>(width) +
                                    static_cast<std::size_t>(x);
            if (walkable_mask[idx] == 0u) {
                continue;
            }
            const float h0 = height_m[idx];
            if (!std::isfinite(h0)) {
                continue;
            }
            for (int d = 0; d < dir_count; ++d) {
                const int nx = x + kDx[d];
                const int ny = y + kDy[d];
                if (nx < 0 || ny < 0 || nx >= width || ny >= height) {
                    continue;
                }
                const std::size_t nidx = static_cast<std::size_t>(ny) * static_cast<std::size_t>(width) +
                                         static_cast<std::size_t>(nx);
                if (walkable_mask[nidx] == 0u) {
                    continue;
                }
                const float h1 = height_m[nidx];
                if (!std::isfinite(h1)) {
                    continue;
                }
                const double dh = static_cast<double>(h1) - static_cast<double>(h0);
                const StepTransitionKind kind = classify_step_transition(dh);
                if (kind != StepTransitionKind::JumpUp && kind != StepTransitionKind::JumpDown) {
                    continue;
                }
                const double base_step = (d >= 4) ? kSqrt2 : 1.0;
                const double cost =
                    (kind == StepTransitionKind::JumpUp)
                        ? (base_step + 3.0)
                        : (base_step + 2.0 + 0.5 * std::max(0.0, -dh - kLevelM));
                table.edges.push_back(TerrainJumpEdge{x, y, nx, ny, kind, dh, cost});
                if (kind == StepTransitionKind::JumpUp) {
                    ++table.up_count;
                } else {
                    ++table.down_count;
                }
            }
        }
    }
    return table;
}

double chord_turn_overhead_s(double angle_deg, bool from_rest) noexcept {
    if (!std::isfinite(angle_deg)) {
        return from_rest ? 0.070 : 0.0;
    }
    const double abs_deg = std::abs(wrap_180_deg(angle_deg));
    if (!from_rest) {
        if (abs_deg < 20.0) {
            return 0.0;
        }
        if (abs_deg < 65.0) {
            return 0.035;
        }
        if (abs_deg <= 125.0) {
            return 0.065;
        }
        return 0.110;
    }
    if (abs_deg <= 45.0) {
        return 0.070;
    }
    if (abs_deg <= 90.0) {
        return 0.070 + ((abs_deg - 45.0) / 45.0) * (0.260 - 0.070);
    }
    return 0.260 + ((abs_deg - 90.0) / 90.0) * (0.170 - 0.260);
}

double chord_hold_duration_s(double distance_m,
                             double speed_mps,
                             double turn_angle_deg,
                             bool from_rest,
                             double modulator_speed_factor,
                             double min_hold_s) noexcept {
    if (!std::isfinite(distance_m) || distance_m <= 0.0) {
        return 0.0;
    }
    const double clamped_speed = std::isfinite(speed_mps) ? std::max(0.5, speed_mps) : kWalkMps;
    const double clamped_mod =
        std::isfinite(modulator_speed_factor) ? std::clamp(modulator_speed_factor, 0.70, 1.0) : 1.0;
    const double eff_v = clamped_speed * clamped_mod;
    const double loss_s = chord_turn_overhead_s(turn_angle_deg, from_rest);
    const double floor_s = (std::isfinite(min_hold_s) && min_hold_s >= 0.0) ? min_hold_s : 0.0;
    return std::max(floor_s, (distance_m / eff_v) + loss_s);
}

double estimate_chord_distance_m(double elapsed_s,
                                 double speed_mps,
                                 double turn_angle_deg,
                                 bool from_rest,
                                 double modulator_speed_factor) noexcept {
    if (!std::isfinite(elapsed_s) || elapsed_s <= 0.0) {
        return 0.0;
    }
    const double loss_s = chord_turn_overhead_s(turn_angle_deg, from_rest);
    const double eff_t = std::max(0.0, elapsed_s - loss_s);
    const double clamped_speed = std::isfinite(speed_mps) ? std::max(0.5, speed_mps) : kWalkMps;
    const double clamped_mod =
        std::isfinite(modulator_speed_factor) ? std::clamp(modulator_speed_factor, 0.70, 1.0) : 1.0;
    return eff_t * (clamped_speed * clamped_mod);
}

ReprobeBudget adaptive_reprobe_budget(double clearance, bool trimmed) noexcept {
    if (!std::isfinite(clearance)) {
        return ReprobeBudget{14.0, 2.2};
    }
    if (clearance >= 2.5 && trimmed) {
        return ReprobeBudget{28.0, 3.6};
    }
    if (clearance >= 1.5) {
        return ReprobeBudget{trimmed ? 22.0 : 20.0, 3.2};
    }
    return ReprobeBudget{14.0, 2.2};
}

ChordMotionEvidence evaluate_chord_motion_evidence(double end_motion,
                                                   double distance_m,
                                                   int inliers,
                                                   double eta_fwd,
                                                   bool air_wall_free,
                                                   double eta_lat) noexcept {
    ChordMotionEvidence ev{};
    const double eff_motion = std::isfinite(end_motion) ? end_motion : 0.0;
    const double eff_dist = std::isfinite(distance_m) ? distance_m : 0.0;
    const double eff_fwd = std::isfinite(eta_fwd) ? eta_fwd : 0.0;
    const double eff_lat = std::isfinite(eta_lat) ? eta_lat : 0.0;

    const bool lk_wall_slide_or_stop =
        (!air_wall_free) ||
        (inliers >= 6 &&
         ((eff_fwd < 0.25 && eff_lat < 0.25) ||
          (eff_lat >= 0.28 && eff_fwd < 0.65)));
    const bool lk_has_real_motion =
        air_wall_free && !lk_wall_slide_or_stop && (inliers >= 4) && (eff_fwd >= 0.25);

    if (eff_motion < 1.0) {
        ev.static_scene_detected = true;
        // 画面平均像素差 < 1.0 时绝不视为已移动；达到 0.30m 门槛即直接实证受阻。
        if (eff_dist >= 0.30) {
            ev.stalled = true;
            ev.verdict = ChordMotionVerdict::Blocked;
        } else {
            ev.verdict = ChordMotionVerdict::Unverified;
        }
        return ev;
    }

    if (lk_wall_slide_or_stop) {
        ev.stalled = true;
        ev.verdict = ChordMotionVerdict::Blocked;
        return ev;
    }

    if (lk_has_real_motion) {
        ev.observed_free_motion = true;
        ev.verdict = ChordMotionVerdict::VerifiedMotion;
        return ev;
    }

    ev.verdict = ChordMotionVerdict::Unverified;
    return ev;
}

RowTurnConsensusResult evaluate_row_turn_consensus(
    const std::vector<RowTurnOverlapSample>& samples,
    int tile_height_px,
    double min_peak,
    double tolerance_px,
    double max_dy_height_ratio) {
    RowTurnConsensusResult out{};
    const double eff_min_peak = std::isfinite(min_peak) ? min_peak : kRowTurnMinPeak;
    const double eff_tol = (std::isfinite(tolerance_px) && tolerance_px > 0.0)
                               ? tolerance_px
                               : kRowTurnTolerancePx;
    const double eff_ratio = (std::isfinite(max_dy_height_ratio) && max_dy_height_ratio > 0.0)
                                 ? max_dy_height_ratio
                                 : kRowTurnMaxDyHeightRatio;

    std::vector<const RowTurnOverlapSample*> votes;
    votes.reserve(samples.size());
    for (const auto& s : samples) {
        if (!std::isfinite(s.dy_px) || !std::isfinite(s.peak_score)) {
            continue;
        }
        if (s.peak_score >= eff_min_peak && std::abs(s.dy_px) > kRowTurnMinRisePx) {
            votes.push_back(&s);
        }
    }
    if (votes.size() < 2u) {
        out.status = RowTurnConsensusStatus::InsufficientSupport;
        out.reason = "fewer than 2 valid overlap votes above min_peak";
        return out;
    }

    std::vector<std::vector<const RowTurnOverlapSample*>> valid_groups;
    valid_groups.reserve(votes.size());
    for (const auto* center : votes) {
        std::vector<const RowTurnOverlapSample*> grp;
        for (const auto* v : votes) {
            if ((v->dy_px * center->dy_px) > 0.0 &&
                std::abs(v->dy_px - center->dy_px) <= eff_tol) {
                grp.push_back(v);
            }
        }
        if (count_distinct_below(grp) >= 2 && count_distinct_above(grp) >= 2) {
            valid_groups.push_back(std::move(grp));
        }
    }

    if (valid_groups.empty()) {
        // 若双侧各有 >=2 张独立有效瓦片但彼此纵向位移差均超出容差，记为两端纵向重叠冲突。
        if (count_distinct_below(votes) >= 2 && count_distinct_above(votes) >= 2) {
            out.status = RowTurnConsensusStatus::Conflict;
            out.reason = "independent row-turn overlap votes disagree beyond tolerance";
        } else {
            out.status = RowTurnConsensusStatus::InsufficientSupport;
            out.reason = "fewer than 2 distinct tiles on both sides supporting a consensus dy";
        }
        return out;
    }

    std::size_t best_idx = 0;
    double best_score_sq = -1.0;
    for (std::size_t i = 0; i < valid_groups.size(); ++i) {
        double score_sq = 0.0;
        for (const auto* v : valid_groups[i]) {
            score_sq += v->peak_score * v->peak_score;
        }
        if (score_sq > best_score_sq ||
            (score_sq == best_score_sq && valid_groups[i].size() > valid_groups[best_idx].size())) {
            best_score_sq = score_sq;
            best_idx = i;
        }
    }

    const auto& best = valid_groups[best_idx];
    std::vector<double> dys;
    std::vector<double> peaks;
    dys.reserve(best.size());
    peaks.reserve(best.size());
    for (const auto* v : best) {
        dys.push_back(v->dy_px);
        peaks.push_back(v->peak_score);
    }
    const double consensus_dy = common::median_small(dys);
    const double median_peak = common::median_small(peaks);

    // 存在同等规模且全部成员均偏离主共识 > tolerance_px 的独立竞争簇 -> 判冲突。
    for (const auto& grp : valid_groups) {
        if (grp.size() < best.size()) {
            continue;
        }
        bool all_outside = true;
        for (const auto* v : grp) {
            if (std::abs(v->dy_px - consensus_dy) <= eff_tol) {
                all_outside = false;
                break;
            }
        }
        if (all_outside) {
            out.status = RowTurnConsensusStatus::Conflict;
            out.dy_px = consensus_dy;
            out.median_peak = median_peak;
            out.support_count = static_cast<int>(best.size());
            out.distinct_below_tiles = count_distinct_below(best);
            out.distinct_above_tiles = count_distinct_above(best);
            out.reason = "competing row-turn overlap consensus cluster exceeds conflict tolerance";
            return out;
        }
    }

    out.dy_px = consensus_dy;
    out.median_peak = median_peak;
    out.support_count = static_cast<int>(best.size());
    out.distinct_below_tiles = count_distinct_below(best);
    out.distinct_above_tiles = count_distinct_above(best);

    if (tile_height_px > 0 &&
        std::abs(consensus_dy) > eff_ratio * static_cast<double>(tile_height_px) + 1e-9) {
        out.ok = false;
        out.exceeded_max_dy = true;
        out.status = RowTurnConsensusStatus::OvershootAborted;
        out.reason = "row-turn vertical shift exceeds 0.57*h overlap limit";
        return out;
    }

    out.ok = true;
    out.status = RowTurnConsensusStatus::Accepted;
    out.reason = "ok";
    return out;
}

} // namespace petit::nav
