// 平面网格成对与行带配准子模块：负责多尺度局部滑窗模板匹配、行内双向水平配准、整行条带匹配与跨行局部精修。
#include "flat_grid_stitch_internal.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <initializer_list>
#include <vector>

#include "petit/nav/spherical_stitch.hpp"
#include "petit/types.hpp"

namespace petit::nav::flat_grid_detail {

namespace {

// 通用单尺度模板匹配：在 src_plane[src_rc] 内搜索 tpl_plane[tpl_rc]，输出 pos_tpl_in_src = (x, y) 亚像素坐标。
bool match_patch_on_plane(const FeaturePlane& src_plane,
                          const FeaturePlane& tpl_plane,
                          const Rect& tpl_rc,
                          const Rect& src_rc,
                          double min_ncc,
                          double& out_match_x,
                          double& out_match_y,
                          double& out_ncc) {
    if (src_plane.w <= 0 || src_plane.h <= 0 || tpl_plane.w <= 0 || tpl_plane.h <= 0) return false;
    if (tpl_rc.x < 0 || tpl_rc.y < 0 || tpl_rc.right() > tpl_plane.w || tpl_rc.bottom() > tpl_plane.h) return false;
    if (src_rc.x < 0 || src_rc.y < 0 || src_rc.right() > src_plane.w || src_rc.bottom() > src_plane.h) return false;
    if (src_rc.w < tpl_rc.w || src_rc.h < tpl_rc.h || tpl_rc.w < 8 || tpl_rc.h < 8) return false;

    std::vector<float> tpl_buf(static_cast<std::size_t>(tpl_rc.w * tpl_rc.h));
    double tpl_valid_sum = 0.0;
    for (int y = 0; y < tpl_rc.h; ++y) {
        const auto s_off = static_cast<std::size_t>(tpl_rc.y + y) * static_cast<std::size_t>(tpl_plane.w) +
                           static_cast<std::size_t>(tpl_rc.x);
        const auto d_off = static_cast<std::size_t>(y) * static_cast<std::size_t>(tpl_rc.w);
        std::copy_n(tpl_plane.feat.data() + s_off, static_cast<std::size_t>(tpl_rc.w), tpl_buf.data() + d_off);
        for (int x = 0; x < tpl_rc.w; ++x) tpl_valid_sum += tpl_plane.valid[s_off + static_cast<std::size_t>(x)];
    }
    if (tpl_valid_sum < 0.25 * static_cast<double>(tpl_rc.w * tpl_rc.h) ||
        detail::buf_std_f32(tpl_buf.data(), tpl_buf.size()) < 5e-4) {
        return false;
    }

    std::vector<float> src_buf(static_cast<std::size_t>(src_rc.w * src_rc.h));
    std::vector<float> src_vf(static_cast<std::size_t>(src_rc.w * src_rc.h));
    for (int y = 0; y < src_rc.h; ++y) {
        const auto s_off = static_cast<std::size_t>(src_rc.y + y) * static_cast<std::size_t>(src_plane.w) +
                           static_cast<std::size_t>(src_rc.x);
        const auto d_off = static_cast<std::size_t>(y) * static_cast<std::size_t>(src_rc.w);
        std::copy_n(src_plane.feat.data() + s_off, static_cast<std::size_t>(src_rc.w), src_buf.data() + d_off);
        std::copy_n(src_plane.valid.data() + s_off, static_cast<std::size_t>(src_rc.w), src_vf.data() + d_off);
    }

    int rw = 0, rh = 0;
    const auto resp = detail::match_template_ccoeff_normed_f32(
        src_buf.data(), src_rc.w, src_rc.h, tpl_buf.data(), tpl_rc.w, tpl_rc.h, &rw, &rh);
    if (resp.empty() || rw <= 0 || rh <= 0) return false;

    const auto win_ok = detail::valid_template_window_mask(
        src_buf.data(), src_vf.data(), src_rc.w, src_rc.h, tpl_rc.w, tpl_rc.h, 0.22, 1e-4);
    const bool use_mask = (win_ok.size() == resp.size());

    int bx = -1, by = -1;
    double best = -2.0;
    for (int y = 0; y < rh; ++y) {
        for (int x = 0; x < rw; ++x) {
            const std::size_t idx = static_cast<std::size_t>(y * rw + x);
            if (use_mask && win_ok[idx] == 0) continue;
            const double v = static_cast<double>(resp[idx]);
            if (std::isfinite(v) && v > best) {
                best = v;
                bx = x;
                by = y;
            }
        }
    }
    if (bx < 0 || best < min_ncc) return false;

    double sub_x = 0.0, sub_y = 0.0;
    if (bx > 0 && bx + 1 < rw) {
        const double l = resp[static_cast<std::size_t>(by * rw + bx - 1)];
        const double c = resp[static_cast<std::size_t>(by * rw + bx)];
        const double r = resp[static_cast<std::size_t>(by * rw + bx + 1)];
        const double denom = l - 2.0 * c + r;
        if (std::abs(denom) > 1e-6) sub_x = std::clamp(0.5 * (l - r) / denom, -0.5, 0.5);
    }
    if (by > 0 && by + 1 < rh) {
        const double u = resp[static_cast<std::size_t>((by - 1) * rw + bx)];
        const double c = resp[static_cast<std::size_t>(by * rw + bx)];
        const double d = resp[static_cast<std::size_t>((by + 1) * rw + bx)];
        const double denom = u - 2.0 * c + d;
        if (std::abs(denom) > 1e-6) sub_y = std::clamp(0.5 * (u - d) / denom, -0.5, 0.5);
    }

    out_match_x = static_cast<double>(src_rc.x + bx) + sub_x;
    out_match_y = static_cast<double>(src_rc.y + by) + sub_y;
    out_ncc = best;
    return true;
}

Rect clamped_local_window(int est_x, int est_y, int tw, int th, int rad, int plane_w, int plane_h) {
    const int sx0 = std::clamp(est_x - rad, 0, std::max(0, plane_w - tw));
    const int sy0 = std::clamp(est_y - rad, 0, std::max(0, plane_h - th));
    const int sx1 = std::clamp(est_x + tw + rad, sx0 + tw, plane_w);
    const int sy1 = std::clamp(est_y + th + rad, sy0 + th, plane_h);
    return {sx0, sy0, sx1 - sx0, sy1 - sy0};
}

// 8x -> 4x -> 2x -> 1x 金字塔单向行内水平配准（双候选重叠带防中央白色广场纯色区误配，允许边界截断 dx >= -4）。
bool match_one_way_horizontal_band(const PreparedFlatTile& a,
                                   const PreparedFlatTile& b,
                                   bool reverse_dir,
                                   int band_shift_px,
                                   int max_perp_drift,
                                   double min_ncc,
                                   double& out_dx,
                                   double& out_dy,
                                   double& out_ncc) {
    const int w = a.p1.w;
    const int h = a.p1.h;
    if (w != b.p1.w || h != b.p1.h || w < 32 || h < 32) return false;

    const PreparedFlatTile& tpl_tile = reverse_dir ? a : b;
    const PreparedFlatTile& src_tile = reverse_dir ? b : a;

    const int tw = std::clamp(static_cast<int>(std::lround(w * 0.27)), 16, w / 2);
    const int th = std::clamp(h - 2 * std::min(max_perp_drift, h / 5), 20, h);
    const int ty = (h - th) / 2;
    const int inset = std::clamp(std::min(10, std::max(4, (w - tw) / 10)) + band_shift_px,
                                 0, std::max(0, w - tw));
    const int tx = reverse_dir ? std::max(0, w - tw - inset) : inset;
    const Rect tpl1{tx, ty, tw, th};

    auto make_coarse_src = [&](int pw, int ph, const Rect& tr, int perp) -> Rect {
        const int sy0 = std::max(0, tr.y - perp);
        const int sy1 = std::min(ph, tr.y + tr.h + perp);
        if (reverse_dir) {
            const int sx1 = std::min(pw, tr.x + tr.w + 4);
            return {0, sy0, std::max(tr.w, sx1), sy1 - sy0};
        }
        const int sx0 = std::max(0, tr.x - 4);
        return {sx0, sy0, pw - sx0, sy1 - sy0};
    };

    Rect fine_src1{};
    const bool has_p2 = (src_tile.p2.w > 0 && tpl_tile.p2.w > 0);
    const bool has_p4 = (src_tile.p4.w > 0 && tpl_tile.p4.w > 0);
    const bool has_p8 = (src_tile.p8.w > 0 && tpl_tile.p8.w > 0);

    if (has_p2) {
        const Rect tpl2{tpl1.x / 2, tpl1.y / 2, std::max(8, tpl1.w / 2), std::max(8, tpl1.h / 2)};
        Rect src2{};
        if (has_p4) {
            const Rect tpl4{tpl2.x / 2, tpl2.y / 2, std::max(8, tpl2.w / 2), std::max(8, tpl2.h / 2)};
            Rect src4{};
            if (has_p8 && tpl4.w >= 16 && tpl4.h >= 16) {
                const Rect tpl8{tpl4.x / 2, tpl4.y / 2, std::max(8, tpl4.w / 2), std::max(8, tpl4.h / 2)};
                const int perp8 = std::max(2, (max_perp_drift + 7) / 8);
                const Rect src8 = make_coarse_src(src_tile.p8.w, src_tile.p8.h, tpl8, perp8);
                double mx8 = 0.0, my8 = 0.0, ncc8 = 0.0;
                if (match_patch_on_plane(src_tile.p8, tpl_tile.p8, tpl8, src8,
                                         std::max(0.14, min_ncc - 0.16), mx8, my8, ncc8)) {
                    src4 = clamped_local_window(static_cast<int>(std::lround(mx8 * 2.0)),
                                                static_cast<int>(std::lround(my8 * 2.0)),
                                                tpl4.w, tpl4.h, 4, src_tile.p4.w, src_tile.p4.h);
                }
            }
            if (src4.empty()) {
                const int perp4 = std::max(2, (max_perp_drift + 3) / 4);
                src4 = make_coarse_src(src_tile.p4.w, src_tile.p4.h, tpl4, perp4);
            }
            double mx4 = 0.0, my4 = 0.0, ncc4 = 0.0;
            if (!match_patch_on_plane(src_tile.p4, tpl_tile.p4, tpl4, src4,
                                      std::max(0.16, min_ncc - 0.12), mx4, my4, ncc4)) {
                return false;
            }
            src2 = clamped_local_window(static_cast<int>(std::lround(mx4 * 2.0)),
                                        static_cast<int>(std::lround(my4 * 2.0)),
                                        tpl2.w, tpl2.h, 5, src_tile.p2.w, src_tile.p2.h);
        } else {
            const int perp2 = std::max(2, (max_perp_drift + 1) / 2);
            src2 = make_coarse_src(src_tile.p2.w, src_tile.p2.h, tpl2, perp2);
        }
        double mx2 = 0.0, my2 = 0.0, ncc2 = 0.0;
        if (!match_patch_on_plane(src_tile.p2, tpl_tile.p2, tpl2, src2,
                                  std::max(0.18, min_ncc - 0.08), mx2, my2, ncc2)) {
            return false;
        }
        fine_src1 = clamped_local_window(static_cast<int>(std::lround(mx2 * 2.0)),
                                         static_cast<int>(std::lround(my2 * 2.0)),
                                         tpl1.w, tpl1.h, 5, w, h);
    } else {
        fine_src1 = make_coarse_src(w, h, tpl1, max_perp_drift);
    }

    double mx1 = 0.0, my1 = 0.0, ncc1 = 0.0;
    if (!match_patch_on_plane(src_tile.p1, tpl_tile.p1, tpl1, fine_src1, min_ncc, mx1, my1, ncc1)) {
        return false;
    }
    const double raw_dx = mx1 - static_cast<double>(tpl1.x);
    const double raw_dy = my1 - static_cast<double>(tpl1.y);
    const double cand_dx = reverse_dir ? -raw_dx : raw_dx;
    const double cand_dy = reverse_dir ? -raw_dy : raw_dy;
    if (cand_dx < -4.0 || cand_dx > static_cast<double>(w - 16) ||
        std::abs(cand_dy) > static_cast<double>(max_perp_drift)) {
        return false;
    }
    out_dx = cand_dx;
    out_dy = cand_dy;
    out_ncc = ncc1;
    return true;
}

bool match_one_way_horizontal(const PreparedFlatTile& a,
                              const PreparedFlatTile& b,
                              bool reverse_dir,
                              int max_perp_drift,
                              double min_ncc,
                              double& out_dx,
                              double& out_dy,
                              double& out_ncc) {
    double dx0 = 0.0, dy0 = 0.0, ncc0 = 0.0;
    const bool ok0 = match_one_way_horizontal_band(
        a, b, reverse_dir, 0, max_perp_drift, min_ncc, dx0, dy0, ncc0);
    if (ok0 && ncc0 >= 0.62) {
        out_dx = dx0;
        out_dy = dy0;
        out_ncc = ncc0;
        return true;
    }
    const int shift = std::max(12, a.p1.w / 8);
    double dx1 = 0.0, dy1 = 0.0, ncc1 = 0.0;
    const bool ok1 = match_one_way_horizontal_band(
        a, b, reverse_dir, shift, max_perp_drift, min_ncc, dx1, dy1, ncc1);
    if (ok0 && ok1) {
        if (ncc1 > ncc0 + 0.05) {
            out_dx = dx1;
            out_dy = dy1;
            out_ncc = ncc1;
        } else {
            out_dx = dx0;
            out_dy = dy0;
            out_ncc = ncc0;
        }
        return true;
    }
    if (ok0) {
        out_dx = dx0;
        out_dy = dy0;
        out_ncc = ncc0;
        return true;
    }
    if (ok1) {
        out_dx = dx1;
        out_dy = dy1;
        out_ncc = ncc1;
        return true;
    }
    return false;
}

} // namespace

bool match_horizontal_pair(const PreparedFlatTile& a,
                           const PreparedFlatTile& b,
                           int max_perp_drift,
                           double min_ncc,
                           double& out_dx,
                           double& out_dy,
                           double& out_ncc,
                           bool& out_bidir_ok) {
    out_bidir_ok = false;
    double dx1 = 0.0, dy1 = 0.0, ncc1 = 0.0;
    double dx2 = 0.0, dy2 = 0.0, ncc2 = 0.0;
    const bool ok1 = match_one_way_horizontal(a, b, false, max_perp_drift, min_ncc, dx1, dy1, ncc1);
    const bool ok2 = match_one_way_horizontal(a, b, true, max_perp_drift, min_ncc, dx2, dy2, ncc2);
    if (ok1 && ok2) {
        if (std::hypot(dx1 - dx2, dy1 - dy2) <= 6.5) {
            const double w1 = std::max(0.05, ncc1 * ncc1);
            const double w2 = std::max(0.05, ncc2 * ncc2);
            out_dx = (w1 * dx1 + w2 * dx2) / (w1 + w2);
            out_dy = (w1 * dy1 + w2 * dy2) / (w1 + w2);
            out_ncc = 0.5 * (ncc1 + ncc2);
            out_bidir_ok = true;
            return true;
        }
        return false;
    }
    const double single_min = std::max(min_ncc + 0.14, 0.46);
    if (ok1 && ncc1 >= single_min) {
        out_dx = dx1;
        out_dy = dy1;
        out_ncc = ncc1;
        return true;
    }
    if (ok2 && ncc2 >= single_min) {
        out_dx = dx2;
        out_dy = dy2;
        out_ncc = ncc2;
        return true;
    }
    return false;
}

// 将单行已配准瓦片合成为一整条水平特征带（中心优先选取无掩膜高通特征，供行间全宽度自由水平位移配准）。
RowStrip build_row_strip(int grid_row,
                         const std::vector<int>& tile_indices,
                         const std::vector<Vec2d>& raw_local_pos,
                         const std::vector<PreparedFlatTile>& prep,
                         int tw,
                         int th) {
    RowStrip strip{};
    strip.grid_row = grid_row;
    strip.tile_indices = tile_indices;
    strip.local_pos = raw_local_pos;
    if (tile_indices.empty()) return strip;

    double min_x = raw_local_pos[0].x, min_y = raw_local_pos[0].y;
    double max_x = raw_local_pos[0].x + tw, max_y = raw_local_pos[0].y + th;
    for (std::size_t k = 1; k < raw_local_pos.size(); ++k) {
        min_x = std::min(min_x, raw_local_pos[k].x);
        min_y = std::min(min_y, raw_local_pos[k].y);
        max_x = std::max(max_x, raw_local_pos[k].x + tw);
        max_y = std::max(max_y, raw_local_pos[k].y + th);
    }
    for (auto& p : strip.local_pos) {
        p.x -= min_x;
        p.y -= min_y;
    }

    const int sw = std::clamp(static_cast<int>(std::ceil(max_x - min_x)), tw, 12288);
    const int sh = std::clamp(static_cast<int>(std::ceil(max_y - min_y)), th, 2048);
    strip.p1.w = sw;
    strip.p1.h = sh;
    const std::size_t sn = static_cast<std::size_t>(sw) * static_cast<std::size_t>(sh);
    strip.p1.feat.assign(sn, 0.0f);
    strip.p1.valid.assign(sn, 0.0f);
    std::vector<float> best_sc(sn, -1.0f);

    const float inv_hw = 2.0f / static_cast<float>(std::max(1, tw));
    const float inv_hh = 2.0f / static_cast<float>(std::max(1, th));
    const float hwc = 0.5f * static_cast<float>(tw - 1);
    const float hhc = 0.5f * static_cast<float>(th - 1);

    for (std::size_t k = 0; k < tile_indices.size(); ++k) {
        const auto& tile = prep[static_cast<std::size_t>(tile_indices[k])];
        const int ox = static_cast<int>(std::lround(strip.local_pos[k].x));
        const int oy = static_cast<int>(std::lround(strip.local_pos[k].y));
        for (int y = 0; y < th; ++y) {
            const int sy = oy + y;
            if (sy < 0 || sy >= sh) continue;
            const float dy_e = std::max(1e-3f, 1.0f - std::abs(static_cast<float>(y) - hhc) * inv_hh);
            const std::size_t toff = static_cast<std::size_t>(y) * static_cast<std::size_t>(tw);
            const std::size_t soff = static_cast<std::size_t>(sy) * static_cast<std::size_t>(sw);
            for (int x = 0; x < tw; ++x) {
                const int sx = ox + x;
                if (sx < 0 || sx >= sw) continue;
                const std::size_t tidx = toff + static_cast<std::size_t>(x);
                if (tile.p1.valid[tidx] <= 0.5f) continue;
                const float dx_e = std::max(1e-3f, 1.0f - std::abs(static_cast<float>(x) - hwc) * inv_hw);
                const float sc = std::min(dx_e, dy_e);
                const std::size_t sidx = soff + static_cast<std::size_t>(sx);
                if (sc > best_sc[sidx]) {
                    best_sc[sidx] = sc;
                    strip.p1.feat[sidx] = tile.p1.feat[tidx];
                    strip.p1.valid[sidx] = 1.0f;
                }
            }
        }
    }

    if (sw >= 256 && sh >= 160) {
        strip.p2 = downsample_plane_2x(strip.p1);
        if (strip.p2.w >= 200 && strip.p2.h >= 80) {
            strip.p4 = downsample_plane_2x(strip.p2);
            if (strip.p4.w >= 120 && strip.p4.h >= 36) {
                strip.p8 = downsample_plane_2x(strip.p4);
            }
        }
    }
    return strip;
}

// 整行条带对整行条带垂直配准（全水平搜索自由度：彻底解决蛇形扫图因边界截断或东西滑动不对称导致的行间大偏移）。
bool match_row_strips(const RowStrip& a,
                      const RowStrip& b,
                      int th,
                      double min_ncc,
                      double& out_dx,
                      double& out_dy,
                      double& out_ncc,
                      int min_dy_override,
                      int max_dy_override) {
    const int aw = a.p1.w, ah = a.p1.h;
    const int bw = b.p1.w, bh = b.p1.h;
    if (aw < 64 || ah < 48 || bw < 64 || bh < 48) return false;

    const int tpl_h = std::clamp(static_cast<int>(std::lround(th * 0.30)), 24, std::min({ah, bh, th / 2}));
    const int inset_y = std::min(12, std::max(4, (th - tpl_h) / 10));
    const int min_w = std::min(aw, bw);
    const int patch_w = std::clamp(static_cast<int>(std::lround(min_w * 0.35)), 48, std::max(48, min_w - 24));
    // 相邻两扫图行之间必然存在真实纵向步幅（>= th/8），严禁在 dy≈0 处与周期性水平绿网格线自锁折叠；
    // Phase 2b 相位重锁可显式传入 [min_dy_override, max_dy_override] 将搜索域收敛到单一 16x16 区块相位窗口。
    const int default_min_dy = std::max(16, th / 8);
    const int default_max_dy = std::max(default_min_dy + 2, th - 16);
    const int min_row_dy = (min_dy_override > 0) ? std::clamp(min_dy_override, 1, default_max_dy) : default_min_dy;
    const int max_row_dy =
        (max_dy_override > 0) ? std::clamp(max_dy_override, min_row_dy + 1, std::max(min_row_dy + 1, th - 8))
                              : default_max_dy;

    struct Vote {
        double dx = 0.0;
        double dy = 0.0;
        double ncc = 0.0;
        bool reverse_dir = false;
    };
    std::vector<Vote> votes;

    auto eval_patch = [&](const RowStrip& src_s, const RowStrip& tpl_s, const Rect& tpl1, bool reverse_dir) {
        const bool has_p2 = (src_s.p2.w > 0 && tpl_s.p2.w > 0);
        const bool has_p4 = (src_s.p4.w > 0 && tpl_s.p4.w > 0);
        const bool has_p8 = (src_s.p8.w > 0 && tpl_s.p8.w > 0);

        auto make_v_src = [&](int pw, int ph, const Rect& tr, int scale) -> Rect {
            const int min_dy_s = std::max(1, min_row_dy / scale - 2);
            const int max_dy = std::max(min_dy_s + 2, max_row_dy / scale + 2);
            int sy0 = 0, sy1 = ph;
            if (!reverse_dir) {
                // tpl 来自 B 顶部，在 A 中搜：match_y - tr.y = dy ∈ [min_dy_s, max_dy]
                sy0 = std::clamp(tr.y + min_dy_s, 0, ph);
                sy1 = std::min(ph, tr.y + max_dy + tr.h);
            } else {
                // tpl 来自 A 底部，在 B 中搜：tr.y - match_y = dy ∈ [min_dy_s, max_dy]
                sy0 = std::max(0, tr.y - max_dy);
                sy1 = std::clamp(tr.y - min_dy_s + tr.h, 0, ph);
            }
            if (sy1 - sy0 < tr.h) return {};
            return {0, sy0, pw, sy1 - sy0};
        };

        Rect fine_src1{};
        if (has_p2) {
            const Rect tpl2{tpl1.x / 2, tpl1.y / 2, std::max(8, tpl1.w / 2), std::max(8, tpl1.h / 2)};
            Rect src2{};
            if (has_p4) {
                const Rect tpl4{tpl2.x / 2, tpl2.y / 2, std::max(8, tpl2.w / 2), std::max(8, tpl2.h / 2)};
                Rect src4{};
                if (has_p8 && tpl4.w >= 16 && tpl4.h >= 16) {
                    const Rect tpl8{tpl4.x / 2, tpl4.y / 2, std::max(8, tpl4.w / 2), std::max(8, tpl4.h / 2)};
                    const Rect src8 = make_v_src(src_s.p8.w, src_s.p8.h, tpl8, 8);
                    double mx8 = 0.0, my8 = 0.0, ncc8 = 0.0;
                    if (!src8.empty() &&
                        match_patch_on_plane(src_s.p8, tpl_s.p8, tpl8, src8,
                                             std::max(0.12, min_ncc - 0.16), mx8, my8, ncc8)) {
                        src4 = clamped_local_window(static_cast<int>(std::lround(mx8 * 2.0)),
                                                    static_cast<int>(std::lround(my8 * 2.0)),
                                                    tpl4.w, tpl4.h, 6, src_s.p4.w, src_s.p4.h);
                    }
                }
                if (src4.empty()) {
                    src4 = make_v_src(src_s.p4.w, src_s.p4.h, tpl4, 4);
                }
                if (src4.empty()) return;
                double mx4 = 0.0, my4 = 0.0, ncc4 = 0.0;
                if (!match_patch_on_plane(src_s.p4, tpl_s.p4, tpl4, src4,
                                          std::max(0.14, min_ncc - 0.14), mx4, my4, ncc4)) {
                    return;
                }
                src2 = clamped_local_window(static_cast<int>(std::lround(mx4 * 2.0)),
                                            static_cast<int>(std::lround(my4 * 2.0)),
                                            tpl2.w, tpl2.h, 6, src_s.p2.w, src_s.p2.h);
            } else {
                src2 = make_v_src(src_s.p2.w, src_s.p2.h, tpl2, 2);
                if (src2.empty()) return;
            }
            double mx2 = 0.0, my2 = 0.0, ncc2 = 0.0;
            if (!match_patch_on_plane(src_s.p2, tpl_s.p2, tpl2, src2,
                                      std::max(0.18, min_ncc - 0.08), mx2, my2, ncc2)) {
                return;
            }
            fine_src1 = clamped_local_window(static_cast<int>(std::lround(mx2 * 2.0)),
                                             static_cast<int>(std::lround(my2 * 2.0)),
                                             tpl1.w, tpl1.h, 5, src_s.p1.w, src_s.p1.h);
        } else {
            fine_src1 = make_v_src(src_s.p1.w, src_s.p1.h, tpl1, 1);
            if (fine_src1.empty()) return;
        }

        double mx1 = 0.0, my1 = 0.0, ncc1 = 0.0;
        if (!match_patch_on_plane(src_s.p1, tpl_s.p1, tpl1, fine_src1, min_ncc, mx1, my1, ncc1)) {
            return;
        }
        const double raw_dx = mx1 - static_cast<double>(tpl1.x);
        const double raw_dy = my1 - static_cast<double>(tpl1.y);
        const double cand_dx = reverse_dir ? -raw_dx : raw_dx;
        const double cand_dy = reverse_dir ? -raw_dy : raw_dy;
        if (cand_dy < static_cast<double>(min_row_dy) || cand_dy > static_cast<double>(max_row_dy)) return;
        votes.push_back({cand_dx, cand_dy, ncc1, reverse_dir});
    };

    // 在 B 顶带与 A 底带均匀取 5 个重叠窗，确保跨越中央白色广场时左右两侧海岸/树林纹理高票主导行间配准。
    const std::array<double, 5> fracs = {0.06, 0.28, 0.50, 0.72, 0.94};
    for (double f : fracs) {
        const int bx = std::clamp(static_cast<int>(std::lround(f * (bw - patch_w))), 0, std::max(0, bw - patch_w));
        const int by = std::clamp(inset_y, 0, std::max(0, bh - tpl_h));
        eval_patch(a, b, {bx, by, patch_w, tpl_h}, /*reverse_dir=*/false);

        const int ax = std::clamp(static_cast<int>(std::lround(f * (aw - patch_w))), 0, std::max(0, aw - patch_w));
        const int ay = std::clamp(ah - tpl_h - inset_y, 0, std::max(0, ah - tpl_h));
        eval_patch(b, a, {ax, ay, patch_w, tpl_h}, /*reverse_dir=*/true);
    }

    if (votes.empty()) return false;

    // 聚类共识：选出 8px 邻域内加权得分最高的簇（优先具备双向一致性的簇）。
    int best_idx = -1;
    double best_score = -1.0;
    for (std::size_t i = 0; i < votes.size(); ++i) {
        double sc = 0.0;
        bool has_fwd = false, has_rev = false;
        for (const auto& v : votes) {
            if (std::hypot(v.dx - votes[i].dx, v.dy - votes[i].dy) <= 8.0) {
                sc += v.ncc * v.ncc;
                if (v.reverse_dir) has_rev = true;
                else has_fwd = true;
            }
        }
        if (has_fwd && has_rev) sc *= 1.35;
        if (sc > best_score) {
            best_score = sc;
            best_idx = static_cast<int>(i);
        }
    }
    if (best_idx < 0) return false;

    double wsum = 0.0, dx_sum = 0.0, dy_sum = 0.0, ncc_sum = 0.0;
    int cnt = 0;
    bool has_fwd = false, has_rev = false;
    const auto& center = votes[static_cast<std::size_t>(best_idx)];
    for (const auto& v : votes) {
        if (std::hypot(v.dx - center.dx, v.dy - center.dy) <= 8.0) {
            const double w = std::max(0.05, v.ncc * v.ncc);
            wsum += w;
            dx_sum += w * v.dx;
            dy_sum += w * v.dy;
            ncc_sum += v.ncc;
            ++cnt;
            if (v.reverse_dir) has_rev = true;
            else has_fwd = true;
        }
    }
    const double mean_ncc = ncc_sum / static_cast<double>(std::max(1, cnt));
    if (cnt == 1 && mean_ncc < std::max(min_ncc + 0.10, 0.42)) return false;
    if (!has_fwd && !has_rev) return false;

    out_dx = dx_sum / wsum;
    out_dy = dy_sum / wsum;
    out_ncc = mean_ncc;
    return true;
}

// 局部精修任意两个实际重叠的跨行瓦片（4x->2x->1x 金字塔 ±52px 宽搜索窗，彻底拉回海面/纯白广场行内漂移导致的 ~45px 截断错位）。
bool refine_overlapping_tile_pair(const PreparedFlatTile& a,
                                  const PreparedFlatTile& b,
                                  double pred_dx,
                                  double pred_dy,
                                  double min_ncc,
                                  double& out_dx,
                                  double& out_dy,
                                  double& out_ncc) {
    const int tw = a.p1.w;
    const int th = a.p1.h;
    constexpr int kRad = 96;
    constexpr int kMargin = 16;

    const int ox0 = std::max(0, static_cast<int>(std::ceil(pred_dx)));
    const int oy0 = std::max(0, static_cast<int>(std::ceil(pred_dy)));
    const int ox1 = std::min(tw, static_cast<int>(std::floor(pred_dx + tw)));
    const int oy1 = std::min(th, static_cast<int>(std::floor(pred_dy + th)));
    const int ov_w = ox1 - ox0;
    const int ov_h = oy1 - oy0;
    if (ov_w < std::max(64, static_cast<int>(tw * 0.25)) ||
        ov_h < std::max(44, static_cast<int>(th * 0.18))) {
        return false;
    }

    // 在 b 坐标系下的重叠区内部收缩 kMargin 边距构造模板，兼顾大有效重叠面积与 ±kRad 搜索余量。
    const int bx0 = std::clamp(static_cast<int>(std::lround(ox0 - pred_dx)) + kMargin, 0, tw);
    const int by0 = std::clamp(static_cast<int>(std::lround(oy0 - pred_dy)) + kMargin, 0, th);
    const int bx1 = std::clamp(static_cast<int>(std::lround(ox1 - pred_dx)) - kMargin, bx0, tw);
    const int by1 = std::clamp(static_cast<int>(std::lround(oy1 - pred_dy)) - kMargin, by0, th);
    const int pw = bx1 - bx0;
    const int ph = by1 - by0;
    if (pw < 32 || ph < 20) return false;

    const Rect tpl1{bx0, by0, pw, ph};
    const int est_ax = static_cast<int>(std::lround(bx0 + pred_dx));
    const int est_ay = static_cast<int>(std::lround(by0 + pred_dy));

    Rect fine_src1{};
    if (a.p2.w > 0 && b.p2.w > 0 && pw >= 64 && ph >= 40) {
        const Rect tpl2{tpl1.x / 2, tpl1.y / 2, tpl1.w / 2, tpl1.h / 2};
        Rect src2{};
        if (a.p4.w > 0 && b.p4.w > 0 && tpl2.w >= 24 && tpl2.h >= 16) {
            const Rect tpl4{tpl2.x / 2, tpl2.y / 2, tpl2.w / 2, tpl2.h / 2};
            const Rect src4 = clamped_local_window(est_ax / 4, est_ay / 4, tpl4.w, tpl4.h,
                                                   kRad / 4 + 2, a.p4.w, a.p4.h);
            double mx4 = 0.0, my4 = 0.0, ncc4 = 0.0;
            if (match_patch_on_plane(a.p4, b.p4, tpl4, src4, std::max(0.16, min_ncc - 0.14), mx4, my4, ncc4)) {
                src2 = clamped_local_window(static_cast<int>(std::lround(mx4 * 2.0)),
                                            static_cast<int>(std::lround(my4 * 2.0)),
                                            tpl2.w, tpl2.h, 6, a.p2.w, a.p2.h);
            }
        }
        if (src2.empty()) {
            src2 = clamped_local_window(est_ax / 2, est_ay / 2, tpl2.w, tpl2.h,
                                        kRad / 2 + 1, a.p2.w, a.p2.h);
        }
        double mx2 = 0.0, my2 = 0.0, ncc2 = 0.0;
        if (!match_patch_on_plane(a.p2, b.p2, tpl2, src2, std::max(0.20, min_ncc - 0.08), mx2, my2, ncc2)) {
            return false;
        }
        fine_src1 = clamped_local_window(static_cast<int>(std::lround(mx2 * 2.0)),
                                         static_cast<int>(std::lround(my2 * 2.0)),
                                         tpl1.w, tpl1.h, 5, tw, th);
    } else {
        fine_src1 = clamped_local_window(est_ax, est_ay, tpl1.w, tpl1.h, kRad, tw, th);
    }

    double mx1 = 0.0, my1 = 0.0, ncc1 = 0.0;
    if (!match_patch_on_plane(a.p1, b.p1, tpl1, fine_src1, min_ncc, mx1, my1, ncc1)) {
        return false;
    }
    const double dx = mx1 - static_cast<double>(tpl1.x);
    const double dy = my1 - static_cast<double>(tpl1.y);
    if (std::hypot(dx - pred_dx, dy - pred_dy) > static_cast<double>(kRad)) return false;

    out_dx = dx;
    out_dy = dy;
    out_ncc = ncc1;
    return true;
}

} // namespace petit::nav::flat_grid_detail
