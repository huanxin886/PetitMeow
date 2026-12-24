// 平面网格去梯形与瓦片预处理子模块：负责俯仰梯形投影拟合、Catmull-Rom 双三次矫正及多尺度特征金字塔构建。
#include "flat_grid_stitch_internal.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <limits>
#include <utility>
#include <vector>

#include "petit/image.hpp"
#include "petit/nav/homography_stitch.hpp"
#include "petit/nav/spherical_stitch.hpp"

namespace petit::nav::flat_grid_detail {

FeaturePlane downsample_plane_2x(const FeaturePlane& src) {
    FeaturePlane out{};
    out.w = src.w / 2;
    out.h = src.h / 2;
    if (out.w < 8 || out.h < 8) {
        out.w = 0;
        out.h = 0;
        return out;
    }
    const std::size_t dn = static_cast<std::size_t>(out.w) * static_cast<std::size_t>(out.h);
    out.feat.assign(dn, 0.0f);
    out.valid.assign(dn, 0.0f);
    for (int y = 0; y < out.h; ++y) {
        const std::size_t r0 = static_cast<std::size_t>(y * 2) * static_cast<std::size_t>(src.w);
        const std::size_t r1 = static_cast<std::size_t>(y * 2 + 1) * static_cast<std::size_t>(src.w);
        const std::size_t dr = static_cast<std::size_t>(y) * static_cast<std::size_t>(out.w);
        for (int x = 0; x < out.w; ++x) {
            const std::size_t x0 = static_cast<std::size_t>(x * 2);
            const float vsum = src.valid[r0 + x0] + src.valid[r0 + x0 + 1] +
                               src.valid[r1 + x0] + src.valid[r1 + x0 + 1];
            if (vsum >= 2.0f) {
                const float fsum = src.feat[r0 + x0] + src.feat[r0 + x0 + 1] +
                                   src.feat[r1 + x0] + src.feat[r1 + x0 + 1];
                out.feat[dr + static_cast<std::size_t>(x)] = fsum / vsum;
                out.valid[dr + static_cast<std::size_t>(x)] = 1.0f;
            }
        }
    }
    return out;
}

namespace {

// 对齐 BPP / MaaPetit bundle_stitcher.py (estimate_grid_projection + rectify_tiles)：
// 按绿色网格线能量降序选取前 24 张含陆地瓦片（避免西南角起始的前 12 张纯海瓦片无显著绿线导致 k=0 失效！），
// 利用纵向绿色区域负荷网格线拟合相机俯仰消失点斜率 k，在平移拼接前统一消除单瓦片上窄下宽梯形收缩。
std::pair<double, double> estimate_tiles_keystone_projection(
    const std::vector<Image>& cropped_tiles,
    const std::vector<std::uint8_t>* shared_hud_mask = nullptr) {
    if (cropped_tiles.empty()) return {0.0, 0.0};
    const int w = cropped_tiles[0].width();
    const int h = cropped_tiles[0].height();
    if (w < 256 || h < 160) return {0.5 * static_cast<double>(w - 1), 0.0};
    const bool use_hud = (shared_hud_mask != nullptr &&
                          shared_hud_mask->size() == static_cast<std::size_t>(w) * static_cast<std::size_t>(h));

    // 轻量 8px 步长预评估每张瓦片的陆地/绿线丰富度，优先抽样绿线最清晰的中央陆地瓦片
    std::vector<std::pair<double, std::size_t>> ranked;
    ranked.reserve(cropped_tiles.size());
    for (std::size_t ti = 0; ti < cropped_tiles.size(); ++ti) {
        const ImageView tv = cropped_tiles[ti].view();
        if (tv.width() != w || tv.height() != h) continue;
        double g_energy = 0.0;
        const int ch = tv.channels();
        for (int y = 4; y < h; y += 8) {
            const std::uint8_t* row = tv.row(y);
            const std::size_t roff = static_cast<std::size_t>(y) * static_cast<std::size_t>(w);
            for (int x = 4; x < w; x += 8) {
                if (use_hud && (*shared_hud_mask)[roff + static_cast<std::size_t>(x)] != 0) continue;
                const std::uint8_t* p = row + static_cast<std::size_t>(x) * static_cast<std::size_t>(ch);
                if (p[1] > p[0] + 12 && p[1] >= 85) {
                    g_energy += static_cast<double>(p[1] - p[0]);
                }
            }
        }
        ranked.emplace_back(g_energy, ti);
    }
    std::sort(ranked.begin(), ranked.end(),
              [](const auto& a, const auto& b) { return a.first > b.first; });

    constexpr int kSlices = 8;
    const double cy = 0.5 * static_cast<double>(h - 1);
    std::vector<std::pair<double, double>> seg_lines; // (mid_x, dx/dy)
    const std::size_t max_sample = std::min<std::size_t>(24u, ranked.size());

    for (std::size_t ri = 0; ri < max_sample; ++ri) {
        const ImageView tv = cropped_tiles[ranked[ri].second].view();
        std::vector<float> sig = extract_green_grid_signal(tv);
        if (use_hud) {
            for (std::size_t idx = 0; idx < sig.size(); ++idx) {
                if ((*shared_hud_mask)[idx] != 0) sig[idx] = 0.0f;
            }
        }

        std::array<std::vector<double>, kSlices> slice_peaks;
        std::array<double, kSlices> slice_yc{};
        for (int s = 0; s < kSlices; ++s) {
            const int y0 = (s * h) / kSlices;
            const int y1 = std::max(y0 + 1, ((s + 1) * h) / kSlices);
            slice_yc[static_cast<std::size_t>(s)] = 0.5 * static_cast<double>(y0 + y1 - 1);
            std::vector<double> prof(static_cast<std::size_t>(w), 0.0);
            for (int y = y0; y < y1; ++y) {
                const std::size_t roff = static_cast<std::size_t>(y) * static_cast<std::size_t>(w);
                for (int x = 0; x < w; ++x) {
                    prof[static_cast<std::size_t>(x)] += static_cast<double>(sig[roff + static_cast<std::size_t>(x)]);
                }
            }
            const auto pks = prominent_peaks_1d(prof, 48, 6.0);
            for (const auto& pk : pks) slice_peaks[static_cast<std::size_t>(s)].push_back(pk.first);
        }

        // 从前 3 层切片向底部追踪近似竖直的绿网格线链 (|dx/dy| < 0.16, 跨越 >= 4 层且 dy >= 0.46*h)
        std::array<std::vector<bool>, kSlices> used;
        for (int s = 0; s < kSlices; ++s) {
            used[static_cast<std::size_t>(s)].assign(slice_peaks[static_cast<std::size_t>(s)].size(), false);
        }
        for (int s0 = 0; s0 <= 3; ++s0) {
            for (std::size_t pi = 0; pi < slice_peaks[static_cast<std::size_t>(s0)].size(); ++pi) {
                if (used[static_cast<std::size_t>(s0)][pi]) continue;
                std::vector<std::pair<double, double>> pts; // (y, x)
                std::vector<std::pair<int, std::size_t>> chain;
                double last_y = slice_yc[static_cast<std::size_t>(s0)];
                double last_x = slice_peaks[static_cast<std::size_t>(s0)][pi];
                double cur_slope = 0.0;
                pts.emplace_back(last_y, last_x);
                chain.emplace_back(s0, pi);

                for (int s1 = s0 + 1; s1 < kSlices; ++s1) {
                    const double ny = slice_yc[static_cast<std::size_t>(s1)];
                    const double pred_x = last_x + cur_slope * (ny - last_y);
                    const double tol = (pts.size() == 1u) ? (0.16 * (ny - last_y) + 3.0) : 4.2;
                    double best_d = tol + 1.0;
                    int best_j = -1;
                    for (std::size_t pj = 0; pj < slice_peaks[static_cast<std::size_t>(s1)].size(); ++pj) {
                        if (used[static_cast<std::size_t>(s1)][pj]) continue;
                        const double cand_x = slice_peaks[static_cast<std::size_t>(s1)][pj];
                        const double d = std::abs(cand_x - pred_x);
                        if (d <= tol && d < best_d &&
                            std::abs((cand_x - pts.front().second) / std::max(1.0, ny - pts.front().first)) < 0.16) {
                            best_d = d;
                            best_j = static_cast<int>(pj);
                        }
                    }
                    if (best_j >= 0) {
                        const double cx_hit = slice_peaks[static_cast<std::size_t>(s1)][static_cast<std::size_t>(best_j)];
                        pts.emplace_back(ny, cx_hit);
                        chain.emplace_back(s1, static_cast<std::size_t>(best_j));
                        cur_slope = (cx_hit - pts.front().second) / std::max(1.0, ny - pts.front().first);
                        last_y = ny;
                        last_x = cx_hit;
                    }
                }
                if (pts.size() < 4u || (pts.back().first - pts.front().first) < 0.46 * static_cast<double>(h)) {
                    continue;
                }
                // 最小二乘拟合 x(y) = mid_x + seg_slope * (y - cy)
                double sy = 0.0, sx = 0.0, syy = 0.0, syx = 0.0;
                for (const auto& [yv, xv] : pts) {
                    const double dyc = yv - cy;
                    sy += dyc;
                    sx += xv;
                    syy += dyc * dyc;
                    syx += dyc * xv;
                }
                const double m = static_cast<double>(pts.size());
                const double den = m * syy - sy * sy;
                if (std::abs(den) < 1e-6) continue;
                const double seg_slope = (m * syx - sy * sx) / den;
                const double mid_x = (sx - seg_slope * sy) / m;
                double max_res = 0.0;
                for (const auto& [yv, xv] : pts) {
                    max_res = std::max(max_res, std::abs(xv - (mid_x + seg_slope * (yv - cy))));
                }
                if (max_res <= 2.2 && std::abs(seg_slope) < 0.16) {
                    seg_lines.emplace_back(mid_x, seg_slope);
                    for (const auto& [si, idx] : chain) used[static_cast<std::size_t>(si)][idx] = true;
                }
            }
        }
    }

    if (seg_lines.size() < 6u) return {0.5 * static_cast<double>(w - 1), 0.0};
    double min_x = seg_lines[0].first, max_x = seg_lines[0].first;
    for (const auto& p : seg_lines) {
        min_x = std::min(min_x, p.first);
        max_x = std::max(max_x, p.first);
    }
    if (max_x - min_x < 0.36 * static_cast<double>(w)) {
        return {0.5 * static_cast<double>(w - 1), 0.0};
    }

    std::vector<bool> keep(seg_lines.size(), true);
    double slope = 0.0, intercept = 0.0;
    for (double limit : {0.015, 0.007, 0.005}) {
        double sx = 0.0, ss = 0.0, sxx = 0.0, sxs = 0.0;
        int cnt = 0;
        for (std::size_t i = 0; i < seg_lines.size(); ++i) {
            if (!keep[i]) continue;
            sx += seg_lines[i].first;
            ss += seg_lines[i].second;
            sxx += seg_lines[i].first * seg_lines[i].first;
            sxs += seg_lines[i].first * seg_lines[i].second;
            ++cnt;
        }
        if (cnt < 6) return {0.5 * static_cast<double>(w - 1), 0.0};
        const double den = static_cast<double>(cnt) * sxx - sx * sx;
        if (std::abs(den) < 1e-9) return {0.5 * static_cast<double>(w - 1), 0.0};
        slope = (static_cast<double>(cnt) * sxs - sx * ss) / den;
        intercept = (ss - slope * sx) / static_cast<double>(cnt);

        int kept = 0;
        double kmin = std::numeric_limits<double>::infinity();
        double kmax = -std::numeric_limits<double>::infinity();
        for (std::size_t i = 0; i < seg_lines.size(); ++i) {
            const bool ok = std::abs(seg_lines[i].second - (slope * seg_lines[i].first + intercept)) < limit;
            keep[i] = ok;
            if (ok) {
                ++kept;
                kmin = std::min(kmin, seg_lines[i].first);
                kmax = std::max(kmax, seg_lines[i].first);
            }
        }
        if (kept < 6 || (kmax - kmin) < 0.36 * static_cast<double>(w)) {
            return {0.5 * static_cast<double>(w - 1), 0.0};
        }
    }

    const double cx = -intercept / slope;
    // 注意：此处 h 为安全裁剪区高度（约为全屏高度的 0.48），因此 slope*h 下限由全屏 0.020 按比例放宽至 0.008。
    if (slope <= 0.0 || !(0.008 < slope * static_cast<double>(h) && slope * static_cast<double>(h) < 0.22) ||
        std::abs(cx - 0.5 * static_cast<double>(w)) > 0.22 * static_cast<double>(w)) {
        return {0.5 * static_cast<double>(w - 1), 0.0};
    }
    return {cx, slope};
}

} // namespace

// Catmull-Rom 双三次插值单瓦片梯形拉正 + 2D 逐像素掩膜同步最近邻逆映射（越界梯形边缘自动标记为屏蔽）。
void unwarp_cropped_tiles_keystone(MapGridProjection& projection, std::vector<Image>& io_bgrs,
                                   std::vector<std::vector<std::uint8_t>>& io_pmasks,
                                   std::vector<std::vector<std::uint8_t>>& io_hud_masks) {
    if (io_bgrs.size() < 2u) return;
    const std::vector<std::uint8_t>* hud_ptr =
        (!io_hud_masks.empty() && !io_hud_masks[0].empty()) ? &io_hud_masks[0] : nullptr;
    const auto [cx, k] = estimate_tiles_keystone_projection(io_bgrs, hud_ptr);
    if (k <= 0.0) return;

    const int w = io_bgrs[0].width();
    const int h = io_bgrs[0].height();
    const double cy = 0.5 * static_cast<double>(h - 1);
    const int margin_x = static_cast<int>(std::ceil(std::max(cx, static_cast<double>(w) - cx) * k * cy)) + 2;
    const int margin_y = static_cast<int>(std::ceil(cy * cy * k)) + 2;
    const int out_w = ((w - 2 * margin_x) / 2) * 2;
    const int out_h = ((h - 2 * margin_y) / 2) * 2;
    if (out_w < 96 || out_h < 80) return;
    projection.cx = cx;
    projection.k = k;

    std::vector<float> inv_scales(static_cast<std::size_t>(out_h));
    std::vector<float> raw_map_y(static_cast<std::size_t>(out_h));
    std::vector<std::array<int, 4>> iy_lut(static_cast<std::size_t>(out_h));
    std::vector<std::array<float, 4>> wy_lut(static_cast<std::size_t>(out_h));
    for (int oy = 0; oy < out_h; ++oy) {
        const double yy = static_cast<double>(oy + margin_y);
        const double inv_s = 1.0 / (1.0 - k * (yy - cy));
        inv_scales[static_cast<std::size_t>(oy)] = static_cast<float>(inv_s);
        const float sy = static_cast<float>(cy + (yy - cy) * inv_s);
        raw_map_y[static_cast<std::size_t>(oy)] = sy;
        const int y_base = static_cast<int>(std::floor(sy));
        float wy[4];
        catmull_rom_weights(sy - static_cast<float>(y_base), wy);
        for (int m = 0; m < 4; ++m) {
            iy_lut[static_cast<std::size_t>(oy)][static_cast<std::size_t>(m)] =
                std::clamp(y_base - 1 + m, 0, h - 1);
            wy_lut[static_cast<std::size_t>(oy)][static_cast<std::size_t>(m)] = wy[m];
        }
    }

    const std::size_t src_n = static_cast<std::size_t>(w) * static_cast<std::size_t>(h);
    const std::size_t dst_n = static_cast<std::size_t>(out_w) * static_cast<std::size_t>(out_h);
    const float cx_f = static_cast<float>(cx);

    for (std::size_t ti = 0; ti < io_bgrs.size(); ++ti) {
        const ImageView src = io_bgrs[ti].view();
        const bool has_pm = (ti < io_pmasks.size() && io_pmasks[ti].size() == src_n);
        const bool has_hm = (ti < io_hud_masks.size() && io_hud_masks[ti].size() == src_n);
        Image dst(out_w, out_h, PixelFormat::BGR24, 0);
        std::vector<std::uint8_t> dst_pm(dst_n, 0);
        std::vector<std::uint8_t> dst_hm(dst_n, 0);

        for (int oy = 0; oy < out_h; ++oy) {
            const float sy = raw_map_y[static_cast<std::size_t>(oy)];
            const float inv_s = inv_scales[static_cast<std::size_t>(oy)];
            const auto& iys = iy_lut[static_cast<std::size_t>(oy)];
            const auto& wys = wy_lut[static_cast<std::size_t>(oy)];
            const std::uint8_t* r_ptrs[4] = {
                src.row(iys[0]), src.row(iys[1]), src.row(iys[2]), src.row(iys[3])};
            std::uint8_t* drow = dst.row(oy);
            const std::size_t droff = static_cast<std::size_t>(oy) * static_cast<std::size_t>(out_w);

            for (int ox = 0; ox < out_w; ++ox) {
                const float sx = cx_f + (static_cast<float>(ox + margin_x) - cx_f) * inv_s;
                const std::size_t didx = droff + static_cast<std::size_t>(ox);
                if (sx < 0.0f || sx > static_cast<float>(w - 1) ||
                    sy < 0.0f || sy > static_cast<float>(h - 1)) {
                    dst_hm[didx] = 1;
                    continue;
                }
                const int nx = std::clamp(static_cast<int>(std::lround(sx)), 0, w - 1);
                const int ny = std::clamp(static_cast<int>(std::lround(sy)), 0, h - 1);
                const std::size_t sidx = static_cast<std::size_t>(ny) * static_cast<std::size_t>(w) +
                                         static_cast<std::size_t>(nx);
                if (has_hm && io_hud_masks[ti][sidx] != 0) dst_hm[didx] = 1;
                if (has_pm && io_pmasks[ti][sidx] != 0) dst_pm[didx] = 1;

                const int x_base = static_cast<int>(std::floor(sx));
                float wx[4];
                catmull_rom_weights(sx - static_cast<float>(x_base), wx);
                const int ix0 = std::clamp(x_base - 1, 0, w - 1) * 3;
                const int ix1 = std::clamp(x_base + 0, 0, w - 1) * 3;
                const int ix2 = std::clamp(x_base + 1, 0, w - 1) * 3;
                const int ix3 = std::clamp(x_base + 2, 0, w - 1) * 3;

                for (int c = 0; c < 3; ++c) {
                    float acc = 0.0f;
                    for (int m = 0; m < 4; ++m) {
                        const std::uint8_t* rp = r_ptrs[m];
                        const float row_v = wx[0] * static_cast<float>(rp[ix0 + c]) +
                                            wx[1] * static_cast<float>(rp[ix1 + c]) +
                                            wx[2] * static_cast<float>(rp[ix2 + c]) +
                                            wx[3] * static_cast<float>(rp[ix3 + c]);
                        acc += wys[static_cast<std::size_t>(m)] * row_v;
                    }
                    drow[static_cast<std::size_t>(ox) * 3u + static_cast<std::size_t>(c)] =
                        static_cast<std::uint8_t>(std::clamp(static_cast<int>(std::lround(acc)), 0, 255));
                }
            }
        }
        io_bgrs[ti] = std::move(dst);
        if (ti < io_pmasks.size()) io_pmasks[ti] = std::move(dst_pm);
        if (ti < io_hud_masks.size()) io_hud_masks[ti] = std::move(dst_hm);
    }
}

PreparedFlatTile build_prepared_tile_from_cropped(Image&& cropped_bgr,
                                                  int grid_row,
                                                  int grid_col,
                                                  std::vector<std::uint8_t>&& pmask_u8,
                                                  std::vector<std::uint8_t>&& hud_u8) {
    PreparedFlatTile out{};
    out.bgr = std::move(cropped_bgr);
    out.grid_row = grid_row;
    out.grid_col = grid_col;

    const int cw = out.bgr.width();
    const int ch = out.bgr.height();
    const std::size_t n = static_cast<std::size_t>(cw) * static_cast<std::size_t>(ch);
    out.player_mask = (pmask_u8.size() == n) ? std::move(pmask_u8) : std::vector<std::uint8_t>(n, 0);
    out.hud_mask = (hud_u8.size() == n) ? std::move(hud_u8) : std::vector<std::uint8_t>(n, 0);
    out.dyn_mask.assign(n, 0);

    Image dyn = build_dynamic_label_mask(out.bgr.view());
    if (!dyn.empty()) {
        const Image k5 = make_rect_kernel(5, 5);
        dyn = dilate_binary(dyn.view(), k5.view(), 1);
    }

    out.compose_valid.assign(n, 0);
    std::size_t valid_cnt = 0;
    std::size_t ocean_cnt = 0;
    std::uint64_t sum_b = 0, sum_g = 0, sum_r = 0;

    for (int y = 0; y < ch; ++y) {
        const std::uint8_t* brow = out.bgr.row(y);
        const std::uint8_t* drow = dyn.empty() ? nullptr : dyn.row(y);
        const std::size_t roff = static_cast<std::size_t>(y) * static_cast<std::size_t>(cw);
        for (int x = 0; x < cw; ++x) {
            const std::size_t idx = roff + static_cast<std::size_t>(x);
            const std::uint8_t* p = brow + static_cast<std::size_t>(x) * 3u;
            const bool non_black = std::max({p[0], p[1], p[2]}) > 4u;
            const bool is_dyn = (drow != nullptr && drow[x] != 0);
            if (is_dyn) out.dyn_mask[idx] = 1;
            if (!non_black || out.hud_mask[idx] != 0) {
                out.compose_valid[idx] = 0;
            } else if (out.player_mask[idx] != 0 || is_dyn) {
                // 软屏蔽：配准与明暗场拟合严格排除，合成阶段若有干净瓦片则自动覆盖，否则兜底保留原地像素防止挖出暗洞。
                out.compose_valid[idx] = 128;
            } else {
                out.compose_valid[idx] = 255;
                ++valid_cnt;
                sum_b += p[0];
                sum_g += p[1];
                sum_r += p[2];
                std::uint8_t hh = 0, ss = 0, vv = 0;
                bgr_to_hsv_pixel(p[0], p[1], p[2], hh, ss, vv);
                if (hh >= 92 && hh <= 136 && ss >= 85 &&
                    static_cast<int>(p[0]) > static_cast<int>(p[1]) + std::max(3, static_cast<int>(p[0]) / 7)) {
                    ++ocean_cnt;
                }
            }
        }
    }
    if (valid_cnt > 0) {
        out.ocean_ratio = static_cast<double>(ocean_cnt) / static_cast<double>(valid_cnt);
        out.is_pure_ocean = (out.ocean_ratio >= 0.80);
    }

    // 在计算线性高通前用有效区域均色预填屏蔽像素，彻底消除 UI 胶囊条和亮橙角色标在高斯模糊下的边缘振铃光晕！
    Image feat_src = out.bgr.clone();
    const std::uint8_t fb = (valid_cnt > 0) ? static_cast<std::uint8_t>(sum_b / valid_cnt) : 64;
    const std::uint8_t fg = (valid_cnt > 0) ? static_cast<std::uint8_t>(sum_g / valid_cnt) : 96;
    const std::uint8_t fr = (valid_cnt > 0) ? static_cast<std::uint8_t>(sum_r / valid_cnt) : 64;
    for (int y = 0; y < ch; ++y) {
        std::uint8_t* frow = feat_src.row(y);
        const std::size_t roff = static_cast<std::size_t>(y) * static_cast<std::size_t>(cw);
        for (int x = 0; x < cw; ++x) {
            if (out.compose_valid[roff + static_cast<std::size_t>(x)] != 255) {
                frow[static_cast<std::size_t>(x) * 3u + 0u] = fb;
                frow[static_cast<std::size_t>(x) * 3u + 1u] = fg;
                frow[static_cast<std::size_t>(x) * 3u + 2u] = fr;
            }
        }
    }

    const int er_rad = (std::min(cw, ch) >= 240) ? 10 : 3;
    std::vector<std::uint8_t> clean_valid_u8(n, 0);
    for (std::size_t i = 0; i < n; ++i) {
        clean_valid_u8[i] = (out.compose_valid[i] == 255) ? 255 : 0;
    }
    const std::vector<std::uint8_t> feat_valid_u8 = erode_binary_box_u8(clean_valid_u8, cw, ch, er_rad);

    // 对齐 BPP / MaaPetit bundle_stitcher.py::extract_features：
    // 线性绿红高通 0.60*G + 0.60*R - 0.20*B - GaussianBlur(sigma=11.0)，保持亮白中央广场与亮黄东岸沙滩完整边缘对比度！
    std::vector<float> lin_sig(n, 0.0f);
    for (int y = 0; y < ch; ++y) {
        const std::uint8_t* frow = feat_src.row(y);
        const std::size_t roff = static_cast<std::size_t>(y) * static_cast<std::size_t>(cw);
        for (int x = 0; x < cw; ++x) {
            const std::uint8_t* p = frow + static_cast<std::size_t>(x) * 3u;
            lin_sig[roff + static_cast<std::size_t>(x)] =
                0.60f * static_cast<float>(p[1]) + 0.60f * static_cast<float>(p[2]) -
                0.20f * static_cast<float>(p[0]);
        }
    }
    const std::vector<float> lin_low = detail::gaussian_blur_f32_reflect(lin_sig, cw, ch, 11.0);

    out.p1.w = cw;
    out.p1.h = ch;
    out.p1.feat.assign(n, 0.0f);
    const std::vector<float> gsig = extract_green_grid_signal(feat_src.view());
    out.gcol_prof.assign(static_cast<std::size_t>(cw), 0.0);
    out.grow_prof.assign(static_cast<std::size_t>(ch), 0.0);
    out.p1.valid.assign(n, 0.0f);

    for (int y = 0; y < ch; ++y) {
        const std::size_t roff = static_cast<std::size_t>(y) * static_cast<std::size_t>(cw);
        for (int x = 0; x < cw; ++x) {
            const std::size_t idx = roff + static_cast<std::size_t>(x);
            if (feat_valid_u8[idx] != 0) {
                out.p1.valid[idx] = 1.0f;
                out.p1.feat[idx] = lin_sig[idx] - lin_low[idx];
                if (idx < gsig.size()) {
                    out.gcol_prof[static_cast<std::size_t>(x)] += static_cast<double>(gsig[idx]);
                    out.grow_prof[static_cast<std::size_t>(y)] += static_cast<double>(gsig[idx]);
                }
            }
        }
    }

    if (cw >= 256 && ch >= 160) {
        out.p2 = downsample_plane_2x(out.p1);
        if (out.p2.w >= 200 && out.p2.h >= 100) {
            out.p4 = downsample_plane_2x(out.p2);
            if (out.p4.w >= 120 && out.p4.h >= 40) {
                out.p8 = downsample_plane_2x(out.p4);
            }
        }
    }
    return out;
}

} // namespace petit::nav::flat_grid_detail
