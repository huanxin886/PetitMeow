// BPP 未拉正全景图与游戏缓存晶格对齐入口：提取 16x16 绿色区块网格线，
// 与完整 WorldGrid 做逐区块晶格锁定、±4 格逐格核验并输出正方形重采样全景图。
#include "bpp_map_rebuild_internal.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <utility>
#include <vector>

#include "petit/common/vision/color.hpp"
#include "petit/nav/bpp_map_tuning_profile.hpp"

namespace petit::nav::bpp {

namespace {

using namespace detail;

} // namespace

Result<AlignedChunkRectifyResult> align_and_rectify_pano_to_cache(
    const ImageView& unrectified_pano_bgr,
    const CacheFusion& fusion,
    const ImageView& unrectified_valid_mask,
    int target_cell_px) {
    if (unrectified_pano_bgr.empty() || unrectified_pano_bgr.channels() < 3) {
        return Result<AlignedChunkRectifyResult>::failure("未拉正全景图为空");
    }
    constexpr int kChunkSize = 16;
    const int gw = fusion.grid.width;
    const int gh = fusion.grid.height;
    if (gw <= 0 || gh <= 0 || (gw % kChunkSize) != 0 || (gh % kChunkSize) != 0 ||
        fusion.nav.empty()) {
        return Result<AlignedChunkRectifyResult>::failure("WorldGrid 非 16x16 整数区块尺寸");
    }
    const BppMapTuningProfile tuning = active_bpp_map_tuning_profile();
    const auto& cl = tuning.chunk_lattice;
    const auto& asf = tuning.adaptive_sea_fallback;
    const int target_cx = gw / kChunkSize;
    const int target_cy = gh / kChunkSize;
    const int w = unrectified_pano_bgr.width();
    const int h = unrectified_pano_bgr.height();
    const double period_min = std::min(220.0, std::max(110.0, static_cast<double>(std::min(h, w)) / 14.0));
    const double period_max = cl.period_max;
    if (h < period_min * 2.0 || w < period_min * 2.0) {
        return Result<AlignedChunkRectifyResult>::failure("全景图尺寸小于最小区块双周期");
    }

    const bool has_vm = (!unrectified_valid_mask.empty() &&
                         unrectified_valid_mask.width() == w &&
                         unrectified_valid_mask.height() == h);
    const std::size_t npix = static_cast<std::size_t>(w) * static_cast<std::size_t>(h);
    std::vector<float> green(npix, 0.0f);
    for (int y = 0; y < h; ++y) {
        const std::uint8_t* row = unrectified_pano_bgr.row(y);
        const std::size_t off = static_cast<std::size_t>(y) * static_cast<std::size_t>(w);
        for (int x = 0; x < w; ++x) {
            const std::uint8_t* p = row + x * 3;
            green[off + static_cast<std::size_t>(x)] =
                static_cast<float>(p[1]) + 0.45f * static_cast<float>(p[2]) -
                1.45f * static_cast<float>(p[0]);
        }
    }
    const std::vector<float> blurred = gaussian_blur_2d_f32(green, w, h, 9.0);
    std::vector<std::uint8_t> gmask(npix, 0u);
    std::vector<float> prof_x(static_cast<std::size_t>(w), 0.0f);
    std::vector<int> cnt_x(static_cast<std::size_t>(w), 0);
    std::vector<float> prof_y(static_cast<std::size_t>(h), 0.0f);
    for (int y = 0; y < h; ++y) {
        const std::uint8_t* row = unrectified_pano_bgr.row(y);
        const std::uint8_t* vm_row = has_vm ? unrectified_valid_mask.row(y) : nullptr;
        const std::size_t off = static_cast<std::size_t>(y) * static_cast<std::size_t>(w);
        int row_hits = 0;
        int row_valid = 0;
        for (int x = 0; x < w; ++x) {
            const std::uint8_t* p = row + x * 3;
            const bool v_ok = (vm_row != nullptr) ? (vm_row[x] > 0) : (std::max({p[0], p[1], p[2]}) > 4u);
            if (!v_ok) continue;
            ++row_valid;
            ++cnt_x[static_cast<std::size_t>(x)];
            const std::size_t idx = off + static_cast<std::size_t>(x);
            if ((green[idx] - blurred[idx]) > 10.0f &&
                static_cast<int>(p[1]) > static_cast<int>(p[0]) + 8 &&
                static_cast<int>(p[1]) > static_cast<int>(p[2]) + 6) {
                gmask[idx] = 1u;
                prof_x[static_cast<std::size_t>(x)] += 1.0f;
                ++row_hits;
            }
        }
        prof_y[static_cast<std::size_t>(y)] =
            (row_valid >= 32) ? (static_cast<float>(row_hits) / static_cast<float>(row_valid)) : 0.0f;
    }
    for (int x = 0; x < w; ++x) {
        const int cx = cnt_x[static_cast<std::size_t>(x)];
        prof_x[static_cast<std::size_t>(x)] =
            (cx >= 32) ? (prof_x[static_cast<std::size_t>(x)] / static_cast<float>(cx)) : 0.0f;
    }

    const AxisLatticeFit fit_x = fit_axis_lattice(prof_x, period_min, period_max, cl);
    const AxisLatticeFit fit_y = fit_axis_lattice(prof_y, period_min, period_max, cl);
    if (!fit_x.ok || !fit_y.ok) {
        return Result<AlignedChunkRectifyResult>::failure("未检出有效 16x16 绿色区块网格晶格");
    }
    const double aspect_ratio = fit_y.slope / std::max(1e-6, fit_x.slope);
    if (std::abs(aspect_ratio - 1.0) > 0.35) {
        return Result<AlignedChunkRectifyResult>::failure("绿色区块网格纵横周期比异常");
    }
    const std::vector<double> base_xs = detect_axis_lines_with_margin(fit_x, w, 0.45, 0.30);
    const std::vector<double> base_ys = detect_axis_lines_with_margin(fit_y, h, 0.45, 0.45);
    if (base_xs.size() < 3u || base_ys.size() < 3u) {
        return Result<AlignedChunkRectifyResult>::failure("绿色区块网格线条数不足");
    }

    const int k_ref = static_cast<int>(std::lround((base_xs.front() - fit_x.intercept) / fit_x.slope));
    const int m_ref = static_cast<int>(std::lround((base_ys.front() - fit_y.intercept) / fit_y.slope));
    constexpr int kPadChunks = 3;
    const std::vector<double> wide_xs =
        materialize_lattice_lines(fit_x, k_ref - kPadChunks, k_ref + target_cx + kPadChunks);
    const std::vector<double> wide_ys =
        materialize_lattice_lines(fit_y, m_ref - kPadChunks, m_ref + target_cy + kPadChunks);
    const int wide_cells_x = (static_cast<int>(wide_xs.size()) - 1) * kChunkSize;
    const int wide_cells_y = (static_cast<int>(wide_ys.size()) - 1) * kChunkSize;

    // 仅在 3x3 膨胀后的荧光绿网格线像素上做 5x5 中值滤波去除伪边缘，耗时 < 2ms。
    Image bgr_clean = (unrectified_pano_bgr.channels() == 3)
                          ? Image(w, h, PixelFormat::BGR24, 0)
                          : to_bgr24(unrectified_pano_bgr);
    if (unrectified_pano_bgr.channels() == 3) {
        for (int y = 0; y < h; ++y) {
            std::memcpy(bgr_clean.row(y), unrectified_pano_bgr.row(y), static_cast<std::size_t>(w) * 3u);
        }
    }
    for (int y = 0; y < h; ++y) {
        std::uint8_t* drow = bgr_clean.row(y);
        for (int x = 0; x < w; ++x) {
            bool near_g = false;
            for (int dy = -1; dy <= 1 && !near_g; ++dy) {
                const int ny = y + dy;
                if (ny < 0 || ny >= h) continue;
                const auto off = static_cast<std::size_t>(ny) * static_cast<std::size_t>(w);
                for (int dx = -1; dx <= 1; ++dx) {
                    const int nx = x + dx;
                    if (nx >= 0 && nx < w && gmask[off + static_cast<std::size_t>(nx)] != 0) {
                        near_g = true;
                        break;
                    }
                }
            }
            if (!near_g) continue;
            std::array<std::uint8_t, 25> mb{}, mg{}, mr{};
            int cnt = 0;
            for (int dy = -2; dy <= 2; ++dy) {
                const int ny = std::clamp(y + dy, 0, h - 1);
                const std::uint8_t* srow = unrectified_pano_bgr.row(ny);
                for (int dx = -2; dx <= 2; ++dx) {
                    const int nx = std::clamp(x + dx, 0, w - 1);
                    const std::uint8_t* p = srow + nx * 3;
                    mb[static_cast<std::size_t>(cnt)] = p[0];
                    mg[static_cast<std::size_t>(cnt)] = p[1];
                    mr[static_cast<std::size_t>(cnt)] = p[2];
                    ++cnt;
                }
            }
            const int mid = cnt / 2;
            std::nth_element(mb.begin(), mb.begin() + mid, mb.begin() + cnt);
            std::nth_element(mg.begin(), mg.begin() + mid, mg.begin() + cnt);
            std::nth_element(mr.begin(), mr.begin() + mid, mr.begin() + cnt);
            drow[x * 3 + 0] = mb[static_cast<std::size_t>(mid)];
            drow[x * 3 + 1] = mg[static_cast<std::size_t>(mid)];
            drow[x * 3 + 2] = mr[static_cast<std::size_t>(mid)];
        }
    }

    Image rect4, val4;
    rectify_to_square_chunks_impl(bgr_clean.view(), unrectified_valid_mask, wide_xs, wide_ys,
                                  /*cell_px=*/4, /*use_cubic=*/false, tuning.edge_sea_sample, rect4, val4);
    const int r4w = rect4.width();
    const int r4h = rect4.height();
    std::vector<float> gray4(static_cast<std::size_t>(r4w * r4h), 0.0f);
    for (int y = 0; y < r4h; ++y) {
        const std::uint8_t* row = rect4.row(y);
        for (int x = 0; x < r4w; ++x) {
            const std::uint8_t* p = row + x * 3;
            gray4[static_cast<std::size_t>(y * r4w + x)] =
                static_cast<float>(::petit::common::luma_rec601(p[0], p[1], p[2]));
        }
    }
    std::vector<float> grad4(gray4.size(), 0.0f);
    for (int y = 1; y + 1 < r4h; ++y) {
        for (int x = 1; x + 1 < r4w; ++x) {
            const auto at = [&](int yy, int xx) { return gray4[static_cast<std::size_t>(yy * r4w + xx)]; };
            const float gx = -at(y - 1, x - 1) + at(y - 1, x + 1) - 2.0f * at(y, x - 1) +
                             2.0f * at(y, x + 1) - at(y + 1, x - 1) + at(y + 1, x + 1);
            const float gy = -at(y - 1, x - 1) - 2.0f * at(y - 1, x) - at(y - 1, x + 1) +
                             at(y + 1, x - 1) + 2.0f * at(y + 1, x) + at(y + 1, x + 1);
            grad4[static_cast<std::size_t>(y * r4w + x)] = std::hypot(gx, gy);
        }
    }

    const std::size_t wtotal = static_cast<std::size_t>(wide_cells_x) * static_cast<std::size_t>(wide_cells_y);
    std::vector<std::array<std::uint8_t, 3>> cell_bgr(wtotal);
    std::vector<std::uint8_t> cell_val(wtotal, 0u);
    std::vector<float> grad_cell(wtotal, 0.0f);
    std::vector<float> valid_grads;
    valid_grads.reserve(wtotal);

    for (int cy = 0; cy < wide_cells_y; ++cy) {
        for (int cx = 0; cx < wide_cells_x; ++cx) {
            int sb = 0, sg = 0, sr = 0, sv = 0;
            float sgrad = 0.0f;
            for (int dy = 0; dy < 4; ++dy) {
                const int py = cy * 4 + dy;
                const std::uint8_t* rptr = rect4.row(py);
                const std::uint8_t* vptr = val4.row(py);
                for (int dx = 0; dx < 4; ++dx) {
                    const int px = cx * 4 + dx;
                    sb += rptr[px * 3 + 0];
                    sg += rptr[px * 3 + 1];
                    sr += rptr[px * 3 + 2];
                    if (vptr[px] > 0) ++sv;
                    sgrad += grad4[static_cast<std::size_t>(py * r4w + px)];
                }
            }
            const std::size_t idx = static_cast<std::size_t>(cy * wide_cells_x + cx);
            cell_bgr[idx] = {static_cast<std::uint8_t>((sb + 8) / 16),
                             static_cast<std::uint8_t>((sg + 8) / 16),
                             static_cast<std::uint8_t>((sr + 8) / 16)};
            cell_val[idx] = (sv >= 8) ? 1u : 0u;
            grad_cell[idx] = sgrad * (1.0f / 16.0f);
            if (cell_val[idx]) valid_grads.push_back(grad_cell[idx]);
        }
    }
    const float p95 = std::max(1e-6f, valid_grads.empty() ? 1.0f : percentile_vec(valid_grads, 95.0));
    std::vector<float> grad_norm(wtotal, 0.0f);
    for (std::size_t i = 0; i < wtotal; ++i) {
        grad_norm[i] = cell_val[i] ? std::clamp(grad_cell[i] / p95, 0.0f, 1.5f) : 0.0f;
    }

    // 自适应外围海面 Lab 采样 + 赶海翡翠青绿浅水 HSV 过滤，使 vis_land 与缓存 gt_island 四边干地边界 1:1 严格同构。
    std::vector<std::array<float, 3>> cell_lab(wtotal);
    for (std::size_t i = 0; i < wtotal; ++i) {
        bgr_to_lab_u8_cv(cell_bgr[i][0], cell_bgr[i][1], cell_bgr[i][2],
                         cell_lab[i][0], cell_lab[i][1], cell_lab[i][2]);
    }
    std::vector<std::size_t> rim_indices;
    for (int cy = 0; cy < wide_cells_y; ++cy) {
        for (int cx = 0; cx < wide_cells_x; ++cx) {
            const std::size_t idx = static_cast<std::size_t>(cy * wide_cells_x + cx);
            if (!cell_val[idx]) continue;
            bool inner = true;
            for (int dy = -6; dy <= 6 && inner; ++dy) {
                const int ny = cy + dy;
                if (ny < 0 || ny >= wide_cells_y) {
                    inner = false;
                    break;
                }
                for (int dx = -6; dx <= 6; ++dx) {
                    const int nx = cx + dx;
                    if (nx < 0 || nx >= wide_cells_x ||
                        !cell_val[static_cast<std::size_t>(ny * wide_cells_x + nx)]) {
                        inner = false;
                        break;
                    }
                }
            }
            if (!inner) rim_indices.push_back(idx);
        }
    }

    std::vector<std::uint8_t> vis_land(wtotal, 0u);
    if (!rim_indices.empty()) {
        std::vector<float> rim_grads;
        rim_grads.reserve(rim_indices.size());
        for (const auto idx : rim_indices) rim_grads.push_back(grad_norm[idx]);
        const float rim_q65 = std::max(cl.rim_q65_min, percentile_vec(rim_grads, 65.0));
        std::vector<float> rl, ra, rb;
        std::vector<std::size_t> flat_rim;
        for (const auto idx : rim_indices) {
            if (grad_norm[idx] <= rim_q65) {
                flat_rim.push_back(idx);
                rl.push_back(cell_lab[idx][0]);
                ra.push_back(cell_lab[idx][1]);
                rb.push_back(cell_lab[idx][2]);
            }
        }
        if (flat_rim.empty()) {
            flat_rim = rim_indices;
            for (const auto idx : flat_rim) {
                rl.push_back(cell_lab[idx][0]);
                ra.push_back(cell_lab[idx][1]);
                rb.push_back(cell_lab[idx][2]);
            }
        }
        const float sea_l = percentile_vec(rl, 50.0);
        const float sea_a = percentile_vec(ra, 50.0);
        const float sea_b = percentile_vec(rb, 50.0);
        std::vector<float> flat_dists;
        flat_dists.reserve(flat_rim.size());
        for (const auto idx : flat_rim) {
            const float dl = cell_lab[idx][0] - sea_l;
            const float da = cell_lab[idx][1] - sea_a;
            const float db = cell_lab[idx][2] - sea_b;
            flat_dists.push_back(std::sqrt(dl * dl + da * da + db * db));
        }
        const float sea_thr =
            std::clamp(percentile_vec(flat_dists, 75.0) * 1.45f + 6.0f, cl.sea_thr_min, cl.sea_thr_max);
        for (std::size_t i = 0; i < wtotal; ++i) {
            if (!cell_val[i]) continue;
            const float dl = cell_lab[i][0] - sea_l;
            const float da = cell_lab[i][1] - sea_a;
            const float db = cell_lab[i][2] - sea_b;
            const float dist = std::sqrt(dl * dl + da * da + db * db);
            int hh = 0, ss = 0, vv = 0;
            bgr_to_hsv_u8(cell_bgr[i][0], cell_bgr[i][1], cell_bgr[i][2], hh, ss, vv);
            const bool is_water =
                ((dist <= sea_thr) && (grad_norm[i] <= 0.35f)) ||
                (hh >= asf.h_min && hh <= asf.h_max && ss >= asf.s_min_strict && vv >= asf.v_min &&
                 static_cast<int>(cell_bgr[i][0]) >= static_cast<int>(cell_bgr[i][2]) + asf.b_minus_r_min);
            vis_land[i] = !is_water ? 1u : 0u;
        }
    } else {
        for (std::size_t i = 0; i < wtotal; ++i) {
            if (!cell_val[i]) continue;
            int hh = 0, ss = 0, vv = 0;
            bgr_to_hsv_u8(cell_bgr[i][0], cell_bgr[i][1], cell_bgr[i][2], hh, ss, vv);
            const bool is_water = (hh >= asf.h_min && hh <= asf.h_max && ss >= asf.s_min_relaxed &&
                                   static_cast<int>(cell_bgr[i][0]) >= static_cast<int>(cell_bgr[i][2]) + asf.b_minus_r_min);
            vis_land[i] = !is_water ? 1u : 0u;
        }
    }

    // 先剥离海面上 1 格宽的 16x16 绿色区块网格线细丝与孤立礁石噪点（保留 >=32 格连通主岛陆块），
    // 防止海面十字绿网格线围成闭合框阻挡外海漫水填充！
    for (int pass = 0; pass < 2; ++pass) {
        std::vector<std::uint8_t> next_vis = vis_land;
        for (int r = 0; r < wide_cells_y; ++r) {
            for (int c = 0; c < wide_cells_x; ++c) {
                const auto idx = static_cast<std::size_t>(r * wide_cells_x + c);
                if (!next_vis[idx]) continue;
                int nb4 = 0, nb8 = 0;
                for (int dr = -1; dr <= 1; ++dr) {
                    const int nr = r + dr;
                    if (nr < 0 || nr >= wide_cells_y) continue;
                    for (int dc = -1; dc <= 1; ++dc) {
                        if (dr == 0 && dc == 0) continue;
                        const int nc = c + dc;
                        if (nc < 0 || nc >= wide_cells_x) continue;
                        if (vis_land[static_cast<std::size_t>(nr * wide_cells_x + nc)]) {
                            ++nb8;
                            if (dr == 0 || dc == 0) ++nb4;
                        }
                    }
                }
                if (nb4 <= 1 || nb8 <= 2) next_vis[idx] = 0u;
            }
        }
        vis_land = std::move(next_vis);
    }
    {
        std::vector<int> comp_id(wtotal, -1);
        std::vector<int> q;
        int cid = 0;
        std::vector<std::size_t> comp_sizes;
        for (int r = 0; r < wide_cells_y; ++r) {
            for (int c = 0; c < wide_cells_x; ++c) {
                const auto sidx = static_cast<std::size_t>(r * wide_cells_x + c);
                if (!vis_land[sidx] || comp_id[sidx] >= 0) continue;
                comp_id[sidx] = cid;
                q.clear();
                q.push_back(static_cast<int>(sidx));
                std::size_t sz = 0;
                while (!q.empty()) {
                    const int cur = q.back();
                    q.pop_back();
                    ++sz;
                    const int cr = cur / wide_cells_x;
                    const int cc = cur % wide_cells_x;
                    constexpr int kD4[4][2] = {{-1, 0}, {1, 0}, {0, -1}, {0, 1}};
                    for (const auto& d : kD4) {
                        const int nr = cr + d[0], nc = cc + d[1];
                        if (nr < 0 || nc < 0 || nr >= wide_cells_y || nc >= wide_cells_x) continue;
                        const auto nidx = static_cast<std::size_t>(nr * wide_cells_x + nc);
                        if (!vis_land[nidx] || comp_id[nidx] >= 0) continue;
                        comp_id[nidx] = cid;
                        q.push_back(static_cast<int>(nidx));
                    }
                }
                comp_sizes.push_back(sz);
                ++cid;
            }
        }
        std::size_t max_comp = 0;
        for (const auto sz : comp_sizes) max_comp = std::max(max_comp, sz);
        const std::size_t min_keep = std::min<std::size_t>(32u, max_comp);
        for (std::size_t i = 0; i < wtotal; ++i) {
            if (vis_land[i] && (comp_id[i] < 0 || comp_sizes[static_cast<std::size_t>(comp_id[i])] < min_keep)) {
                vis_land[i] = 0u;
            }
        }
    }

    // 与下方 gt_island 完全对称：从外边界连通外海做漫水填充，闭合岛内蓝水池塘/河道内湖孔洞，消除波纹/焦散与内湖的不对称偏差。
    {
        const int vpw = wide_cells_x + 2;
        const int vph = wide_cells_y + 2;
        std::vector<std::uint8_t> pad_vis(static_cast<std::size_t>(vpw * vph), 1u);
        for (int r = 0; r < wide_cells_y; ++r) {
            for (int c = 0; c < wide_cells_x; ++c) {
                pad_vis[static_cast<std::size_t>((r + 1) * vpw + (c + 1))] =
                    vis_land[static_cast<std::size_t>(r * wide_cells_x + c)] ? 0u : 1u;
            }
        }
        std::vector<int> vq;
        pad_vis[0] = 2u;
        vq.push_back(0);
        while (!vq.empty()) {
            const int cur = vq.back();
            vq.pop_back();
            const int cr = cur / vpw;
            const int cc = cur % vpw;
            constexpr int kD4[4][2] = {{-1, 0}, {1, 0}, {0, -1}, {0, 1}};
            for (const auto& d : kD4) {
                const int nr = cr + d[0];
                const int nc = cc + d[1];
                if (nr < 0 || nc < 0 || nr >= vph || nc >= vpw) continue;
                const auto nidx = static_cast<std::size_t>(nr * vpw + nc);
                if (pad_vis[nidx] != 1u) continue;
                pad_vis[nidx] = 2u;
                vq.push_back(static_cast<int>(nidx));
            }
        }
        for (int r = 0; r < wide_cells_y; ++r) {
            for (int c = 0; c < wide_cells_x; ++c) {
                const auto idx = static_cast<std::size_t>(r * wide_cells_x + c);
                if (cell_val[idx]) {
                    vis_land[idx] = (pad_vis[static_cast<std::size_t>((r + 1) * vpw + (c + 1))] != 2u) ? 1u : 0u;
                }
            }
        }
    }

    // 构建缓存世界栅格的真值岛屿包络 gt_island 与海岸/悬崖/河岸/池塘结构边 gt_struct。
    const std::size_t gtotal = static_cast<std::size_t>(gw) * static_cast<std::size_t>(gh);
    const auto& raw_beach = fusion.layers.get(Layer::Beach);
    const auto& catching = fusion.layers.get(Layer::SeaCatchingArea);
    const auto& open_area = fusion.layers.get(Layer::OpenArea);
    const auto& river_bank = fusion.layers.get(Layer::RiverBank);
    const auto& cliff = fusion.layers.get(Layer::Cliff);
    const auto& farmland = fusion.layers.get(Layer::Farmland);
    const auto& fishing = fusion.layers.get(Layer::Fishing);

    std::vector<std::uint8_t> gt_land(gtotal, 0u);
    for (int r = 0; r < gh; ++r) {
        for (int c = 0; c < gw; ++c) {
            const float hv = fusion.nav.height_at(c, r);
            const float cov = fusion.nav.coverage_at(c, r);
            const bool beach = raw_beach.at(c, r) && !(catching.at(c, r) && std::isfinite(hv) && hv < -0.22f);
            const bool coast = beach || catching.at(c, r);
            // Fishing 含近海可钓水面、RiverBank 部分延伸入水面，不得无条件膨胀 gt_land 外包络（仍保留在 gt_struct 参与边缘匹配）。
            const bool river_land = river_bank.at(c, r) && std::isfinite(hv) && hv >= -0.05f;
            const bool ev = open_area.at(c, r) || river_land || cliff.at(c, r) || farmland.at(c, r);
            const bool land = beach || (((cov >= 0.35f && std::isfinite(hv) && hv >= -0.05f) || ev) && !coast);
            gt_land[static_cast<std::size_t>(r * gw + c)] = land ? 1u : 0u;
        }
    }
    const int pw = gw + 2;
    const int ph = gh + 2;
    std::vector<std::uint8_t> pad_gt(static_cast<std::size_t>(pw * ph), 1u);
    for (int r = 0; r < gh; ++r) {
        for (int c = 0; c < gw; ++c) {
            pad_gt[static_cast<std::size_t>((r + 1) * pw + (c + 1))] =
                gt_land[static_cast<std::size_t>(r * gw + c)] ? 0u : 1u;
        }
    }
    std::vector<int> q;
    pad_gt[0] = 2u;
    q.push_back(0);
    while (!q.empty()) {
        const int cur = q.back();
        q.pop_back();
        const int cr = cur / pw;
        const int cc = cur % pw;
        constexpr int kD4[4][2] = {{-1, 0}, {1, 0}, {0, -1}, {0, 1}};
        for (const auto& d : kD4) {
            const int nr = cr + d[0];
            const int nc = cc + d[1];
            if (nr < 0 || nc < 0 || nr >= ph || nc >= pw) continue;
            const auto nidx = static_cast<std::size_t>(nr * pw + nc);
            if (pad_gt[nidx] != 1u) continue;
            pad_gt[nidx] = 2u;
            q.push_back(static_cast<int>(nidx));
        }
    }
    std::vector<std::uint8_t> gt_island(gtotal, 0u);
    for (int r = 0; r < gh; ++r) {
        for (int c = 0; c < gw; ++c) {
            gt_island[static_cast<std::size_t>(r * gw + c)] =
                (pad_gt[static_cast<std::size_t>((r + 1) * pw + (c + 1))] != 2u) ? 1u : 0u;
        }
    }
    std::vector<std::uint8_t> gt_struct(gtotal, 0u);
    int struct_cnt = 0;
    for (int r = 0; r < gh; ++r) {
        for (int c = 0; c < gw; ++c) {
            std::uint8_t mn = 1u, mx = 0u;
            for (int dr = -1; dr <= 1; ++dr) {
                const int nr = std::clamp(r + dr, 0, gh - 1);
                for (int dc = -1; dc <= 1; ++dc) {
                    const int nc = std::clamp(c + dc, 0, gw - 1);
                    const std::uint8_t v = gt_island[static_cast<std::size_t>(nr * gw + nc)];
                    mn = std::min(mn, v);
                    mx = std::max(mx, v);
                }
            }
            const bool is_edge = (mx != mn) || cliff.at(c, r) || river_bank.at(c, r) ||
                                 fishing.at(c, r) || farmland.at(c, r);
            if (is_edge) {
                gt_struct[static_cast<std::size_t>(r * gw + c)] = 1u;
                ++struct_cnt;
            }
        }
    }
    const int non_struct_cnt = static_cast<int>(gtotal) - struct_cnt;

    auto eval_window = [&](int r0, int c0, double* out_iou = nullptr) -> double {
        int v_sum = 0, inter = 0, uni = 0;
        double edge_pos = 0.0, edge_neg = 0.0;
        for (int r = 0; r < gh; ++r) {
            const std::size_t woff = static_cast<std::size_t>((r0 + r) * wide_cells_x + c0);
            const std::size_t goff = static_cast<std::size_t>(r * gw);
            for (int c = 0; c < gw; ++c) {
                v_sum += cell_val[woff + static_cast<std::size_t>(c)];
                const bool vl = (vis_land[woff + static_cast<std::size_t>(c)] != 0);
                const bool gl = (gt_island[goff + static_cast<std::size_t>(c)] != 0);
                if (vl && gl) ++inter;
                if (vl || gl) ++uni;
                const float g = grad_norm[woff + static_cast<std::size_t>(c)];
                if (gt_struct[goff + static_cast<std::size_t>(c)]) {
                    edge_pos += g;
                } else {
                    edge_neg += g;
                }
            }
        }
        const double cov = static_cast<double>(v_sum) / static_cast<double>(std::max<std::size_t>(1u, gtotal));
        if (cov < 0.45) return -1.0;
        const double iou = static_cast<double>(inter) / static_cast<double>(std::max(1, uni));
        if (out_iou != nullptr) *out_iou = iou;
        const double ep = (struct_cnt > 0) ? (edge_pos / static_cast<double>(struct_cnt)) : 0.0;
        const double en = (non_struct_cnt > 0) ? (edge_neg / static_cast<double>(non_struct_cnt)) : 0.0;
        return iou + 0.35 * (ep - en) + 0.15 * cov;
    };

    double best_score = -1.0;
    double best_iou = 0.0;
    int best_dk = 0;
    int best_dm = 0;
    for (int dk = -kPadChunks; dk <= kPadChunks; ++dk) {
        const int c0 = (kPadChunks + dk) * kChunkSize;
        if (c0 < 0 || c0 + gw > wide_cells_x) continue;
        for (int dm = -kPadChunks; dm <= kPadChunks; ++dm) {
            const int r0 = (kPadChunks + dm) * kChunkSize;
            if (r0 < 0 || r0 + gh > wide_cells_y) continue;
            double iou = 0.0;
            const double sc = eval_window(r0, c0, &iou);
            if (sc > best_score) {
                best_score = sc;
                best_iou = iou;
                best_dk = dk;
                best_dm = dm;
            }
        }
    }
    if (best_score < 0.0) {
        return Result<AlignedChunkRectifyResult>::failure("16x16 区块晶格与缓存陆地轮廓匹配不足");
    }

    // 在最优整区块位置周围 ±4 格（0.6m/格）做逐格微移核验。
    const int win_c0 = (kPadChunks + best_dk) * kChunkSize;
    const int win_r0 = (kPadChunks + best_dm) * kChunkSize;
    double best_sub_score = -1.0;
    double best_sub_iou = best_iou;
    int res_dc = 0;
    int res_dr = 0;
    for (int dc = -4; dc <= 4; ++dc) {
        const int c0 = win_c0 + dc;
        if (c0 < 0 || c0 + gw > wide_cells_x) continue;
        for (int dr = -4; dr <= 4; ++dr) {
            const int r0 = win_r0 + dr;
            if (r0 < 0 || r0 + gh > wide_cells_y) continue;
            double sub_iou = 0.0;
            const double sc = eval_window(r0, c0, &sub_iou);
            if (sc > best_sub_score) {
                best_sub_score = sc;
                best_sub_iou = sub_iou;
                res_dc = dc;
                res_dr = dr;
            }
        }
    }

    AlignedChunkRectifyResult out{};
    out.aligned = true;
    out.raw_chunk_dx = fit_x.slope;
    out.raw_chunk_dy = fit_y.slope;
    out.chunks_x = target_cx;
    out.chunks_y = target_cy;
    out.residual_col_cells = res_dc;
    out.residual_row_cells = res_dr;
    out.alignment_score = best_score;
    out.iou_island = best_iou;
    out.x_lines = materialize_lattice_lines(fit_x, k_ref + best_dk, k_ref + best_dk + target_cx);
    out.y_lines = materialize_lattice_lines(fit_y, m_ref + best_dm, m_ref + best_dm + target_cy);
    // 若局部 ±3 格微移确凿提升综合对齐分（>+0.008）且同步改善陆地轮廓 IoU（>+0.002），
    // 将残差格自动折算并补偿进重采样晶格线，彻底消除偶发 1~2 格全局对齐偏差（同时保留 residual_* 供诊断审计）。
    if ((res_dc != 0 || res_dr != 0) && std::abs(res_dc) <= 3 && std::abs(res_dr) <= 3 &&
        best_sub_score > best_score + 0.008 && best_sub_iou >= best_iou + 0.002) {
        const double shift_x_px = static_cast<double>(res_dc) * (fit_x.slope / static_cast<double>(kChunkSize));
        const double shift_y_px = static_cast<double>(res_dr) * (fit_y.slope / static_cast<double>(kChunkSize));
        for (double& x : out.x_lines) x += shift_x_px;
        for (double& y : out.y_lines) y += shift_y_px;
        out.alignment_score = best_sub_score;
        out.iou_island = best_sub_iou;
    }

    const int out_cell_px =
        (target_cell_px > 0)
            ? std::clamp(target_cell_px, 4, 64)
            : std::clamp(static_cast<int>(std::lround(0.5 * (fit_x.slope + fit_y.slope) / 16.0)), 8, 32);
    out.tile_size_px = static_cast<double>(out_cell_px);
    rectify_to_square_chunks_impl(unrectified_pano_bgr, unrectified_valid_mask,
                                  out.x_lines, out.y_lines, out_cell_px,
                                  /*use_cubic=*/true, tuning.edge_sea_sample, out.rectified_bgr, out.valid_mask);
    return Result<AlignedChunkRectifyResult>::success(std::move(out));
}

} // namespace petit::nav::bpp
