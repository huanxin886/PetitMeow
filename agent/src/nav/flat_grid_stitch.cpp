#include "petit/nav/flat_grid_stitch.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <map>
#include <tuple>
#include <utility>
#include <vector>

#include "petit/coord_mapper.hpp"
#include "petit/nav/spherical_stitch.hpp"

namespace petit::nav {

namespace {

Rect active_16_9_rect(const ImageView& frame_bgr) {
    const int fw = frame_bgr.width();
    const int fh = frame_bgr.height();
    if (fw <= 0 || fh <= 0) return {};
    const Insets ins = CoordMapper::detect_pillarbox_insets(frame_bgr);
    const int x0 = std::clamp(ins.left, 0, fw - 1);
    const int y0 = std::clamp(ins.top, 0, fh - 1);
    const int w = std::max(1, fw - x0 - std::max(0, ins.right));
    const int h = std::max(1, fh - y0 - std::max(0, ins.bottom));
    return {x0, y0, w, h};
}

Rect map_1280_in_active(const Rect& act, int rx, int ry, int rw, int rh, int fw, int fh) {
    if (act.empty()) return {};
    const double sx = static_cast<double>(act.w) / 1280.0;
    const double sy = static_cast<double>(act.h) / 720.0;
    const int x0 = act.x + static_cast<int>(std::lround(rx * sx));
    const int y0 = act.y + static_cast<int>(std::lround(ry * sy));
    const int w = std::max(1, static_cast<int>(std::lround(rw * sx)));
    const int h = std::max(1, static_cast<int>(std::lround(rh * sy)));
    return Rect{x0, y0, w, h}.clamped(fw, fh);
}

// 提取绿色区域负荷网格线的高通增强响应（模糊前保留有符号色差，使海面上的半透明绿网格线同样产生清晰高通脊峰）。
std::vector<float> extract_green_grid_signal(const ImageView& bgr,
                                             std::vector<std::uint8_t>* out_raw_line_mask = nullptr) {
    const int w = bgr.width();
    const int h = bgr.height();
    const int ch = bgr.channels();
    const std::size_t n = static_cast<std::size_t>(w) * static_cast<std::size_t>(h);
    std::vector<float> raw_g(n, 0.0f);
    std::vector<std::uint8_t> valid_px(n, 0);

    for (int y = 0; y < h; ++y) {
        const std::uint8_t* row = bgr.row(y);
        const std::size_t roff = static_cast<std::size_t>(y) * static_cast<std::size_t>(w);
        for (int x = 0; x < w; ++x) {
            const std::uint8_t* p = row + static_cast<std::size_t>(x) * static_cast<std::size_t>(ch);
            const int b = p[0];
            const int g = p[1];
            const int r = p[2];
            const int mx = std::max({b, g, r});
            if (mx <= 10) continue;
            valid_px[roff + static_cast<std::size_t>(x)] = 1;
            raw_g[roff + static_cast<std::size_t>(x)] =
                static_cast<float>(g) + 0.40f * static_cast<float>(r) - 1.40f * static_cast<float>(b);
        }
    }

    const std::vector<float> smooth = detail::gaussian_blur_f32_reflect(raw_g, w, h, 3.6);
    std::vector<float> sig(n, 0.0f);
    if (out_raw_line_mask != nullptr) {
        out_raw_line_mask->assign(n, 0);
    }

    for (int y = 0; y < h; ++y) {
        const std::uint8_t* row = bgr.row(y);
        const std::size_t roff = static_cast<std::size_t>(y) * static_cast<std::size_t>(w);
        const std::size_t ym3 = static_cast<std::size_t>(std::max(0, y - 3)) * static_cast<std::size_t>(w);
        const std::size_t yp3 = static_cast<std::size_t>(std::min(h - 1, y + 3)) * static_cast<std::size_t>(w);
        for (int x = 0; x < w; ++x) {
            const std::size_t idx = roff + static_cast<std::size_t>(x);
            if (valid_px[idx] == 0) continue;
            const std::uint8_t* p = row + static_cast<std::size_t>(x) * static_cast<std::size_t>(ch);
            const int b = p[0];
            const int g = p[1];
            const int r = p[2];
            const float diff2d = raw_g[idx] - smooth[idx];
            // 叠加 1D 细脊线响应（跨 ±3px 正交邻域），大幅增强真机半透明 1.5~2px 区域负荷绿网格线在浅草/广场/海面上的信噪比。
            const float ridge_x =
                raw_g[idx] - 0.5f * (raw_g[roff + static_cast<std::size_t>(std::max(0, x - 3))] +
                                     raw_g[roff + static_cast<std::size_t>(std::min(w - 1, x + 3))]);
            const float ridge_y = raw_g[idx] - 0.5f * (raw_g[ym3 + static_cast<std::size_t>(x)] +
                                                       raw_g[yp3 + static_cast<std::size_t>(x)]);
            const float diff = std::max(diff2d, 0.85f * std::max(ridge_x, ridge_y));
            const bool is_blue_water = (b > r + 24 && b >= g - 4);
            if (!is_blue_water) {
                if (diff > 3.5f && g >= 88 && g >= b + 10 && g >= r - 32) {
                    sig[idx] = diff;
                    if (out_raw_line_mask != nullptr && diff > 11.5f) {
                        (*out_raw_line_mask)[idx] = 255;
                    }
                }
            } else {
                // 海面半透明绿线：仅贡献微弱周期投影而不计入树冠屏蔽掩膜。
                if (diff > 8.5f && g >= 78 && g >= r + 26) {
                    sig[idx] = 0.65f * diff;
                }
            }
        }
    }
    return sig;
}

struct PeriodEstimate {
    bool ok = false;
    double period = 0.0;
    double corr = 0.0;
    double phase = 0.0;
};

PeriodEstimate estimate_1d_grid_period(const std::vector<double>& prof_in,
                                       int min_period,
                                       int max_period) {
    PeriodEstimate out{};
    const int n = static_cast<int>(prof_in.size());
    if (n < min_period * 2 + 8 || min_period < 12 || max_period <= min_period) {
        return out;
    }
    const int max_by_len = std::max(n / 2 - 2, n - std::max(min_period, (n * 3) / 10));
    const int eff_max = std::min(max_period, max_by_len);
    if (eff_max <= min_period) return out;

    // 扣除 25 点局部移动均值基线，突出周期性脉冲峰。
    std::vector<double> prof(static_cast<std::size_t>(n), 0.0);
    constexpr int kWin = 12;
    for (int i = 0; i < n; ++i) {
        const int a = std::max(0, i - kWin);
        const int b = std::min(n - 1, i + kWin);
        double sum = 0.0;
        for (int j = a; j <= b; ++j) sum += prof_in[static_cast<std::size_t>(j)];
        const double v = prof_in[static_cast<std::size_t>(i)] - sum / static_cast<double>(b - a + 1);
        prof[static_cast<std::size_t>(i)] = std::max(0.0, v);
    }

    double energy = 0.0;
    for (double v : prof) energy += v * v;
    if (energy < 1e-6) return out;

    std::vector<double> acf(static_cast<std::size_t>(eff_max + 2), 0.0);
    int best_lag = -1;
    double best_c = 0.0;
    for (int lag = min_period; lag <= eff_max; ++lag) {
        double num = 0.0;
        double e0 = 0.0;
        double e1 = 0.0;
        for (int i = 0; i + lag < n; ++i) {
            const double a = prof[static_cast<std::size_t>(i)];
            const double b = prof[static_cast<std::size_t>(i + lag)];
            num += a * b;
            e0 += a * a;
            e1 += b * b;
        }
        const double denom = std::sqrt(e0 * e1);
        const double c = (denom > 1e-9) ? (num / denom) : 0.0;
        acf[static_cast<std::size_t>(lag)] = c;
        if (c > best_c) {
            best_c = c;
            best_lag = lag;
        }
    }
    if (best_lag < min_period || best_c < 0.20) {
        return out;
    }

    // 谐波消歧：若 T/2 或 T/3 同样具有强自相关峰 (>= 0.78 * best_c)，说明 best_lag 是 2 倍/3 倍谐波，切回基频。
    for (int div : {3, 2}) {
        const int sub = static_cast<int>(std::lround(static_cast<double>(best_lag) / static_cast<double>(div)));
        if (sub >= min_period && sub <= eff_max) {
            double local_best = 0.0;
            int local_lag = sub;
            for (int d = -2; d <= 2; ++d) {
                const int cand = std::clamp(sub + d, min_period, eff_max);
                if (acf[static_cast<std::size_t>(cand)] > local_best) {
                    local_best = acf[static_cast<std::size_t>(cand)];
                    local_lag = cand;
                }
            }
            if (local_best >= std::max(0.20, best_c * 0.76)) {
                best_lag = local_lag;
                best_c = local_best;
                break;
            }
        }
    }

    double sub_shift = 0.0;
    if (best_lag > min_period && best_lag < eff_max) {
        const double l = acf[static_cast<std::size_t>(best_lag - 1)];
        const double c = acf[static_cast<std::size_t>(best_lag)];
        const double r = acf[static_cast<std::size_t>(best_lag + 1)];
        const double denom = l - 2.0 * c + r;
        if (std::abs(denom) > 1e-6) {
            sub_shift = std::clamp(0.5 * (l - r) / denom, -0.5, 0.5);
        }
    }
    const double period = static_cast<double>(best_lag) + sub_shift;

    // 梳状滤波器锁定最佳网格线相位 phase ∈ [0, period)。
    const int p_steps = std::max(16, static_cast<int>(std::lround(period * 2.0)));
    double best_comb = -1.0;
    double best_phase = 0.0;
    for (int s = 0; s < p_steps; ++s) {
        const double ph = (static_cast<double>(s) / static_cast<double>(p_steps)) * period;
        double sum = 0.0;
        int cnt = 0;
        for (double pos = ph; pos < static_cast<double>(n - 1); pos += period) {
            const int i0 = std::clamp(static_cast<int>(std::floor(pos)), 0, n - 2);
            const double frac = pos - static_cast<double>(i0);
            sum += (1.0 - frac) * prof[static_cast<std::size_t>(i0)] +
                   frac * prof[static_cast<std::size_t>(i0 + 1)];
            ++cnt;
        }
        if (cnt > 0 && (sum / cnt) > best_comb) {
            best_comb = sum / cnt;
            best_phase = ph;
        }
    }

    out.ok = true;
    out.period = period;
    out.corr = best_c;
    out.phase = best_phase;
    return out;
}

struct PairShiftConstraint {
    int i = 0; // tile i -> tile j: pos[j] - pos[i] ≈ (dx, dy)
    int j = 0;
    double dx = 0.0;
    double dy = 0.0;
    double weight = 1.0;
    double ncc = 0.0;
    bool is_prior = false;
    bool horizontal = true;
    bool is_row_anchor = false; // turn / boundary 行间锚定边，严禁在 IRLS 跨行离群剔除中误删
};

struct FeaturePlane {
    int w = 0;
    int h = 0;
    std::vector<float> feat;
    std::vector<float> valid;
};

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

struct PreparedFlatTile {
    Image bgr;
    FeaturePlane p1;
    FeaturePlane p2;
    FeaturePlane p4;
    FeaturePlane p8;
    std::vector<std::uint8_t> player_mask;
    std::vector<std::uint8_t> dyn_mask;
    std::vector<std::uint8_t> hud_mask; // 左下角友邻/设施/房屋固定 HUD 排除区
    std::vector<double> gcol_prof;      // 单瓦片 16x16 绿色网格线 1D 列投影（用于跨无纹理广场相位锁）
    std::vector<double> grow_prof;      // 单瓦片 16x16 绿色网格线 1D 行投影
    bool has_phi_x = false;
    double phi_x = 0.0;
    bool has_phi_y = false;
    double phi_y = 0.0;
    int grid_row = 0;
    int grid_col = 0;
};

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

struct RowStrip {
    int grid_row = 0;
    std::vector<int> tile_indices; // 按 grid_col 升序
    std::vector<Vec2d> local_pos;  // 每瓦片在行条带内的局部坐标（min_x=0, min_y=0）
    FeaturePlane p1;
    FeaturePlane p2;
    FeaturePlane p4;
    FeaturePlane p8;
};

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
                      double& out_ncc) {
    const int aw = a.p1.w, ah = a.p1.h;
    const int bw = b.p1.w, bh = b.p1.h;
    if (aw < 64 || ah < 48 || bw < 64 || bh < 48) return false;

    const int tpl_h = std::clamp(static_cast<int>(std::lround(th * 0.30)), 24, std::min({ah, bh, th / 2}));
    const int inset_y = std::min(12, std::max(4, (th - tpl_h) / 10));
    const int min_w = std::min(aw, bw);
    const int patch_w = std::clamp(static_cast<int>(std::lround(min_w * 0.45)), 48, std::max(48, min_w - 24));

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
            const int max_dy = std::max(4, (th - 16) / scale);
            int sy0 = 0, sy1 = ph;
            if (!reverse_dir) {
                // tpl 来自 B 顶部，在 A 中搜：match_y - tr.y = dy ∈ [-4/scale, max_dy]
                sy0 = std::max(0, tr.y - std::max(2, 4 / scale));
                sy1 = std::min(ph, tr.y + max_dy + tr.h);
            } else {
                // tpl 来自 A 底部，在 B 中搜：tr.y - match_y = dy ∈ [-4/scale, max_dy]
                sy0 = std::max(0, tr.y - max_dy);
                sy1 = std::min(ph, tr.y + tr.h + std::max(2, 4 / scale));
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
        if (cand_dy < -4.0 || cand_dy > static_cast<double>(th - 16)) return;
        votes.push_back({cand_dx, cand_dy, ncc1, reverse_dir});
    };

    // 分别在 B 顶带左/中/右（在 A 中搜）与 A 底带左/中/右（在 B 中搜）取 3 个宽重叠窗，保证即使行偏移达 50% 仍有完整落入窗口。
    const std::array<double, 3> fracs = {0.06, 0.50, 0.94};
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
    constexpr int kRad = 52;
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

double median_double(std::vector<double> vals, double fallback) {
    if (vals.empty()) return fallback;
    const std::size_t mid = vals.size() / 2u;
    std::nth_element(vals.begin(), vals.begin() + static_cast<std::ptrdiff_t>(mid), vals.end());
    return vals[mid];
}

} // namespace

Rect FlatGridCropSpec::resolve_crop(const ImageView& frame_bgr) const {
    if (frame_bgr.empty()) return {};
    const Rect act = active_16_9_rect(frame_bgr);
    if (act.w < 64 || act.h < 48) {
        return {0, 0, frame_bgr.width(), frame_bgr.height()};
    }
    const int cx0 = act.x + static_cast<int>(std::lround(act.w * std::clamp(x0_ratio, 0.0, 0.45)));
    const int cy0 = act.y + static_cast<int>(std::lround(act.h * std::clamp(y0_ratio, 0.0, 0.45)));
    const int cx1 = act.x + static_cast<int>(std::lround(act.w * std::clamp(x1_ratio, 0.55, 1.0)));
    const int cy1 = act.y + static_cast<int>(std::lround(act.h * std::clamp(y1_ratio, 0.50, 1.0)));
    return Rect{cx0, cy0, std::max(16, cx1 - cx0), std::max(16, cy1 - cy0)}
        .clamped(frame_bgr.width(), frame_bgr.height());
}

Rect FlatGridCropSpec::resolve_bottom_left_hud_in_crop(const ImageView& frame_bgr,
                                                       const Rect& crop) const {
    if (frame_bgr.empty() || crop.empty()) return {};
    const Rect act = active_16_9_rect(frame_bgr);
    if (act.w < 640 || act.h < 360) return {};
    // 左下角「友邻/设施/房屋」固定胶囊页签条位于活跃 16:9 视口 x ∈ [0, 0.392], y ∈ [0.672, 1.0]。
    const int hx0 = act.x;
    const int hy0 = act.y + static_cast<int>(std::lround(act.h * 0.672));
    const int hx1 = act.x + static_cast<int>(std::lround(act.w * 0.392));
    const int hy1 = act.bottom();
    const int ix0 = std::max(crop.x, hx0) - crop.x;
    const int iy0 = std::max(crop.y, hy0) - crop.y;
    const int ix1 = std::min(crop.right(), hx1) - crop.x;
    const int iy1 = std::min(crop.bottom(), hy1) - crop.y;
    if (ix1 <= ix0 || iy1 <= iy0) return {};
    return {ix0, iy0, ix1 - ix0, iy1 - iy0};
}

bool has_green_chunk_grid_lines(const ImageView& frame_bgr, const FlatGridCropSpec& crop_spec) {
    if (frame_bgr.empty() || frame_bgr.channels() < 3) return false;
    // 拼接裁剪默认 y1_ratio=0.62 仅高 48%（720p 下 345px < 2*Ty=420px）；
    // 检测绿色网格线时向下扩展到 y1=0.84 以覆盖 >=2.4 个垂直 16x16 区块周期（同时仍避开底部 UI 栏）。
    FlatGridCropSpec det_spec = crop_spec;
    det_spec.y0_ratio = std::min(det_spec.y0_ratio, 0.12);
    det_spec.y1_ratio = std::max(det_spec.y1_ratio, 0.84);
    const Rect crop = det_spec.resolve_crop(frame_bgr);
    if (crop.w < 96 || crop.h < 80) return false;
    const ImageView sub = frame_bgr.subview(crop);
    const std::vector<float> sig = extract_green_grid_signal(sub);
    std::vector<double> col_prof(static_cast<std::size_t>(sub.width()), 0.0);
    std::vector<double> row_prof(static_cast<std::size_t>(sub.height()), 0.0);
    for (int y = 0; y < sub.height(); ++y) {
        const std::size_t roff = static_cast<std::size_t>(y) * static_cast<std::size_t>(sub.width());
        for (int x = 0; x < sub.width(); ++x) {
            const double v = static_cast<double>(sig[roff + static_cast<std::size_t>(x)]);
            col_prof[static_cast<std::size_t>(x)] += v;
            row_prof[static_cast<std::size_t>(y)] += v;
        }
    }
    // 720p 最大放大下 16x16 区块周期约 Tx=240px, Ty=210px；1080p 下达 Tx=360px, Ty=314px，放宽上限至 460px。
    const auto px = estimate_1d_grid_period(col_prof, 28, std::min(460, (sub.width() * 7) / 10));
    const auto py = estimate_1d_grid_period(row_prof, 28, std::min(460, (sub.height() * 7) / 10));
    return px.ok && py.ok && px.corr >= 0.24 && py.corr >= 0.24;
}

RegionLoadSwitchState detect_region_load_switch(const ImageView& frame_bgr, Point* out_switch_center) {
    if (frame_bgr.empty() || frame_bgr.channels() < 3) return RegionLoadSwitchState::NotFound;
    const int fw = frame_bgr.width();
    const int fh = frame_bgr.height();
    if (fw < 640 || fh < 360) return RegionLoadSwitchState::NotFound;

    const Rect act = active_16_9_rect(frame_bgr);
    // 1280x720 实测：「区域负荷显示」文字在 (950,32,124,30)，右侧胶囊拨动开关在 (1084,28,70,38)，中心 (1119,47)。
    const Rect label_roi = map_1280_in_active(act, 944, 26, 134, 42, fw, fh);
    const Rect pill_roi = map_1280_in_active(act, 1082, 26, 74, 42, fw, fh);
    if (label_roi.empty() || pill_roi.w < 16 || pill_roi.h < 10) {
        return RegionLoadSwitchState::NotFound;
    }
    if (out_switch_center != nullptr) {
        *out_switch_center = pill_roi.center();
    }

    // 校验文字区存在高亮度白/浅米色笔画 + 深色地图顶栏底，过滤无 UI 的合成测试画布。
    int label_bright = 0;
    int label_dark = 0;
    const int ch = frame_bgr.channels();
    for (int y = label_roi.y; y < label_roi.bottom(); ++y) {
        const std::uint8_t* row = frame_bgr.row(y);
        for (int x = label_roi.x; x < label_roi.right(); ++x) {
            const std::uint8_t* p = row + static_cast<std::size_t>(x) * static_cast<std::size_t>(ch);
            std::uint8_t h = 0, s = 0, v = 0;
            bgr_to_hsv_pixel(p[0], p[1], p[2], h, s, v);
            if (s <= 65 && v >= 165) ++label_bright;
            // 真机大地图顶栏为半透明深色遮罩，当底下恰好是浅青海水或亮黄沙滩时混合后 V≈80..128（合成纯白画布 V>=235 仍为 0）。
            if (v <= 130) ++label_dark;
        }
    }
    const int label_area = std::max(1, label_roi.area());
    if (label_bright < std::max(14, label_area / 28) || label_dark < label_area / 7) {
        return RegionLoadSwitchState::NotFound;
    }

    // 严格仅凭胶囊开关自身像素判定开关态（严禁掺入整图绿线启发式，防止关闭态因草地条纹误判已开启而漏点！）：
    // 关闭态：圆钮（高亮度低饱和白圆）在左半区，底轨为低饱和暗灰棕；
    // 开启态：底轨填充暖黄绿高亮 (active_warm_green)，且白色圆钮移至右半区。
    const int mid_x = pill_roi.x + pill_roi.w / 2;
    int active_warm_green = 0;
    int left_knob_px = 0;
    int right_knob_px = 0;
    const int iy0 = pill_roi.y + pill_roi.h / 5;
    const int iy1 = pill_roi.bottom() - pill_roi.h / 5;
    for (int y = iy0; y < iy1; ++y) {
        const std::uint8_t* row = frame_bgr.row(y);
        for (int x = pill_roi.x + 3; x < pill_roi.right() - 3; ++x) {
            const std::uint8_t* p = row + static_cast<std::size_t>(x) * static_cast<std::size_t>(ch);
            std::uint8_t h = 0, s = 0, v = 0;
            bgr_to_hsv_pixel(p[0], p[1], p[2], h, s, v);
            if (h >= 16 && h <= 85 && s >= 72 && v >= 132) {
                ++active_warm_green;
            }
            if (v >= 165 && s <= 72) {
                if (x < mid_x) ++left_knob_px;
                else ++right_knob_px;
            }
        }
    }
    const int inner_area = std::max(1, (pill_roi.w - 6) * std::max(1, iy1 - iy0));
    const double green_ratio = static_cast<double>(active_warm_green) / static_cast<double>(inner_area);
    if (green_ratio >= 0.14 ||
        (green_ratio >= 0.06 && right_knob_px >= std::max(10, inner_area / 9) &&
         right_knob_px > left_knob_px * 3 / 2)) {
        return RegionLoadSwitchState::On;
    }
    return RegionLoadSwitchState::Off;
}

Image repair_pano_black_holes(const ImageView& pano_bgr, int max_passes) {
    if (pano_bgr.empty() || pano_bgr.channels() < 3) return {};
    Image out = (pano_bgr.channels() == 3) ? Image::from_view(pano_bgr) : to_bgr24(pano_bgr);
    const int w = out.width();
    const int h = out.height();
    const std::size_t n = static_cast<std::size_t>(w) * static_cast<std::size_t>(h);

    auto is_black_at = [&](int x, int y) -> bool {
        const std::uint8_t* p = out.row(y) + static_cast<std::size_t>(x) * 3u;
        return std::max({p[0], p[1], p[2]}) <= 4u;
    };

    // 4-连通标记从画布外边界可达的外部黑背景，仅修补被有效像素包围的内部黑缝/黑洞。
    std::vector<std::uint8_t> ext_black(n, 0);
    std::vector<int> q;
    q.reserve(static_cast<std::size_t>(2 * (w + h)));
    auto seed_if_black = [&](int x, int y) {
        const std::size_t idx = static_cast<std::size_t>(y) * static_cast<std::size_t>(w) + static_cast<std::size_t>(x);
        if (ext_black[idx] == 0 && is_black_at(x, y)) {
            ext_black[idx] = 1;
            q.push_back(static_cast<int>(idx));
        }
    };
    for (int x = 0; x < w; ++x) {
        seed_if_black(x, 0);
        seed_if_black(x, h - 1);
    }
    for (int y = 0; y < h; ++y) {
        seed_if_black(0, y);
        seed_if_black(w - 1, y);
    }
    static constexpr int kDx4[4] = {-1, 1, 0, 0};
    static constexpr int kDy4[4] = {0, 0, -1, 1};
    for (std::size_t head = 0; head < q.size(); ++head) {
        const int cur = q[head];
        const int cx = cur % w;
        const int cy = cur / w;
        for (int d = 0; d < 4; ++d) {
            const int nx = cx + kDx4[d];
            const int ny = cy + kDy4[d];
            if (nx < 0 || ny < 0 || nx >= w || ny >= h) continue;
            const std::size_t nidx = static_cast<std::size_t>(ny) * static_cast<std::size_t>(w) +
                                     static_cast<std::size_t>(nx);
            if (ext_black[nidx] == 0 && is_black_at(nx, ny)) {
                ext_black[nidx] = 1;
                q.push_back(static_cast<int>(nidx));
            }
        }
    }

    for (int pass = 0; pass < std::max(1, max_passes); ++pass) {
        bool any_filled = false;
        Image next = out.clone();
        for (int y = 1; y + 1 < h; ++y) {
            for (int x = 1; x + 1 < w; ++x) {
                const std::size_t idx = static_cast<std::size_t>(y) * static_cast<std::size_t>(w) +
                                        static_cast<std::size_t>(x);
                if (ext_black[idx] != 0 || !is_black_at(x, y)) continue;
                int sb = 0, sg = 0, sr = 0, cnt = 0;
                for (int dy = -1; dy <= 1; ++dy) {
                    for (int dx = -1; dx <= 1; ++dx) {
                        if (dx == 0 && dy == 0) continue;
                        if (!is_black_at(x + dx, y + dy)) {
                            const std::uint8_t* np = out.row(y + dy) + static_cast<std::size_t>(x + dx) * 3u;
                            sb += np[0];
                            sg += np[1];
                            sr += np[2];
                            ++cnt;
                        }
                    }
                }
                if (cnt >= 2) {
                    next.set_bgr(x, y,
                                 static_cast<std::uint8_t>(sb / cnt),
                                 static_cast<std::uint8_t>(sg / cnt),
                                 static_cast<std::uint8_t>(sr / cnt));
                    any_filled = true;
                }
            }
        }
        out = std::move(next);
        if (!any_filled) break;
    }
    return out;
}

Image fill_pano_exterior_black_margins(const ImageView& pano_bgr) {
    if (pano_bgr.empty() || pano_bgr.channels() < 3) return {};
    Image out = (pano_bgr.channels() == 3) ? Image::from_view(pano_bgr) : to_bgr24(pano_bgr);
    const int w = out.width();
    const int h = out.height();
    const std::size_t n = static_cast<std::size_t>(w) * static_cast<std::size_t>(h);

    auto is_ocean_bgr = [](std::uint8_t b, std::uint8_t g, std::uint8_t r) -> bool {
        // 深海/浅海呈青蓝或深蓝色（B 明显高于 R 且不偏黄沙/绿草）。
        return static_cast<int>(b) > static_cast<int>(r) + 14 &&
               static_cast<int>(b) >= static_cast<int>(g) - 10;
    };

    std::vector<int> dist(n, -1);
    std::vector<std::uint8_t> ocean_seed(n, 0);
    std::size_t valid_count = 0;
    std::size_t black_count = 0;
    for (int y = 0; y < h; ++y) {
        const std::size_t roff = static_cast<std::size_t>(y) * static_cast<std::size_t>(w);
        const std::uint8_t* row = out.row(y);
        for (int x = 0; x < w; ++x) {
            const std::uint8_t* p = row + static_cast<std::size_t>(x) * 3u;
            if (std::max({p[0], p[1], p[2]}) > 4u) {
                dist[roff + static_cast<std::size_t>(x)] = 0;
                if (is_ocean_bgr(p[0], p[1], p[2])) {
                    ocean_seed[roff + static_cast<std::size_t>(x)] = 1;
                }
                ++valid_count;
            } else {
                ++black_count;
            }
        }
    }
    if (valid_count == 0 || black_count == 0) return out;

    static constexpr int kDx4[4] = {-1, 1, 0, 0};
    static constexpr int kDy4[4] = {0, 0, -1, 1};

    // 采样紧邻外围黑边的有效像素中位深海色（优先取海洋像素，严禁将海滩黄沙/草地外推到外海黑边）。
    std::vector<int> oc_b, oc_g, oc_r;
    std::vector<int> all_b, all_g, all_r;
    oc_b.reserve(static_cast<std::size_t>(2 * (w + h)));
    oc_g.reserve(static_cast<std::size_t>(2 * (w + h)));
    oc_r.reserve(static_cast<std::size_t>(2 * (w + h)));
    all_b.reserve(static_cast<std::size_t>(2 * (w + h)));
    all_g.reserve(static_cast<std::size_t>(2 * (w + h)));
    all_r.reserve(static_cast<std::size_t>(2 * (w + h)));

    std::vector<int> frontier;
    frontier.reserve(std::min<std::size_t>(black_count, static_cast<std::size_t>(4 * (w + h))));
    for (int y = 0; y < h; ++y) {
        const std::size_t roff = static_cast<std::size_t>(y) * static_cast<std::size_t>(w);
        for (int x = 0; x < w; ++x) {
            const std::size_t idx = roff + static_cast<std::size_t>(x);
            if (dist[idx] == 0) {
                bool on_border = (x == 0 || y == 0 || x + 1 == w || y + 1 == h);
                if (!on_border) {
                    for (int d = 0; d < 4; ++d) {
                        const int nx = x + kDx4[d];
                        const int ny = y + kDy4[d];
                        if (dist[static_cast<std::size_t>(ny) * static_cast<std::size_t>(w) +
                                 static_cast<std::size_t>(nx)] == -1) {
                            on_border = true;
                            break;
                        }
                    }
                }
                if (on_border) {
                    const std::uint8_t* p = out.row(y) + static_cast<std::size_t>(x) * 3u;
                    all_b.push_back(p[0]);
                    all_g.push_back(p[1]);
                    all_r.push_back(p[2]);
                    if (ocean_seed[idx] != 0) {
                        oc_b.push_back(p[0]);
                        oc_g.push_back(p[1]);
                        oc_r.push_back(p[2]);
                    }
                }
                continue;
            }
            bool adj_valid = false;
            for (int d = 0; d < 4; ++d) {
                const int nx = x + kDx4[d];
                const int ny = y + kDy4[d];
                if (nx >= 0 && ny >= 0 && nx < w && ny < h &&
                    dist[static_cast<std::size_t>(ny) * static_cast<std::size_t>(w) +
                         static_cast<std::size_t>(nx)] == 0) {
                    adj_valid = true;
                    break;
                }
            }
            if (adj_valid) {
                dist[idx] = 1;
                frontier.push_back(static_cast<int>(idx));
            }
        }
    }

    auto median_u8 = [](std::vector<int>& v, std::uint8_t fb) -> std::uint8_t {
        if (v.empty()) return fb;
        const std::size_t mid = v.size() / 2u;
        std::nth_element(v.begin(), v.begin() + static_cast<std::ptrdiff_t>(mid), v.end());
        return static_cast<std::uint8_t>(std::clamp(v[mid], 0, 255));
    };
    const bool has_ocean = oc_b.size() >= 16u;
    const std::uint8_t fill_b = has_ocean ? median_u8(oc_b, 85) : median_u8(all_b, 85);
    const std::uint8_t fill_g = has_ocean ? median_u8(oc_g, 55) : median_u8(all_g, 55);
    const std::uint8_t fill_r = has_ocean ? median_u8(oc_r, 15) : median_u8(all_r, 15);

    // 仅从有效海洋像素平滑过渡到统一深海基准色（28px 平滑衰落），彻底杜绝沙滩外推与 45° 对角拼缝。
    constexpr double kFadeDist = 28.0;
    std::vector<int> next_frontier;
    int level = 1;
    while (!frontier.empty()) {
        next_frontier.clear();
        const double t = std::clamp(static_cast<double>(level) / kFadeDist, 0.0, 1.0);
        const double fade = t * t * (3.0 - 2.0 * t); // smoothstep -> 1.0 (纯深海基准色)
        for (const int cur : frontier) {
            const int x = cur % w;
            const int y = cur / w;
            if (fade >= 0.999) {
                out.set_bgr(x, y, fill_b, fill_g, fill_r);
            } else {
                int sb = 0, sg = 0, sr = 0, cnt = 0;
                for (int dy = -1; dy <= 1; ++dy) {
                    const int ny = y + dy;
                    if (ny < 0 || ny >= h) continue;
                    const std::size_t nroff = static_cast<std::size_t>(ny) * static_cast<std::size_t>(w);
                    const std::uint8_t* nrow = out.row(ny);
                    for (int dx = -1; dx <= 1; ++dx) {
                        if (dx == 0 && dy == 0) continue;
                        const int nx = x + dx;
                        if (nx < 0 || nx >= w) continue;
                        const std::size_t nidx = nroff + static_cast<std::size_t>(nx);
                        const int nd = dist[nidx];
                        if (nd >= 0 && nd < level) {
                            if (has_ocean && nd == 0 && ocean_seed[nidx] == 0) {
                                sb += fill_b;
                                sg += fill_g;
                                sr += fill_r;
                            } else {
                                const std::uint8_t* np = nrow + static_cast<std::size_t>(nx) * 3u;
                                sb += np[0];
                                sg += np[1];
                                sr += np[2];
                            }
                            ++cnt;
                        }
                    }
                }
                if (cnt > 0) {
                    const double lb = static_cast<double>(sb) / static_cast<double>(cnt);
                    const double lg = static_cast<double>(sg) / static_cast<double>(cnt);
                    const double lr = static_cast<double>(sr) / static_cast<double>(cnt);
                    const double ob = (1.0 - fade) * lb + fade * static_cast<double>(fill_b);
                    const double og = (1.0 - fade) * lg + fade * static_cast<double>(fill_g);
                    const double or_ = (1.0 - fade) * lr + fade * static_cast<double>(fill_r);
                    out.set_bgr(x, y,
                                static_cast<std::uint8_t>(std::clamp(std::lround(ob), 0L, 255L)),
                                static_cast<std::uint8_t>(std::clamp(std::lround(og), 0L, 255L)),
                                static_cast<std::uint8_t>(std::clamp(std::lround(or_), 0L, 255L)));
                } else {
                    out.set_bgr(x, y, fill_b, fill_g, fill_r);
                }
            }
            for (int d = 0; d < 4; ++d) {
                const int nx = x + kDx4[d];
                const int ny = y + kDy4[d];
                if (nx < 0 || ny < 0 || nx >= w || ny >= h) continue;
                const std::size_t nidx = static_cast<std::size_t>(ny) * static_cast<std::size_t>(w) +
                                         static_cast<std::size_t>(nx);
                if (dist[nidx] == -1) {
                    dist[nidx] = level + 1;
                    next_frontier.push_back(static_cast<int>(nidx));
                }
            }
        }
        frontier.swap(next_frontier);
        ++level;
    }
    return out;
}

namespace {

// 对齐 MaaPetit PR #54 flat_map._prominent_peaks：3 点平滑 + 非极大抑制 + 抛物线亚像素峰值提取。
std::vector<std::pair<double, double>> prominent_peaks_1d(const std::vector<double>& profile,
                                                          int min_dist,
                                                          double min_strength = 0.12) {
    const int n = static_cast<int>(profile.size());
    if (n < 5) return {};
    std::vector<double> base_sub(static_cast<std::size_t>(n), 0.0);
    constexpr int kWin = 12;
    for (int i = 0; i < n; ++i) {
        const int a = std::max(0, i - kWin);
        const int b = std::min(n - 1, i + kWin);
        double sum = 0.0;
        for (int j = a; j <= b; ++j) sum += profile[static_cast<std::size_t>(j)];
        base_sub[static_cast<std::size_t>(i)] =
            std::max(0.0, profile[static_cast<std::size_t>(i)] - sum / static_cast<double>(b - a + 1));
    }
    std::vector<double> smooth(static_cast<std::size_t>(n), 0.0);
    double max_val = 0.0;
    for (int i = 0; i < n; ++i) {
        const double l = (i > 0) ? base_sub[static_cast<std::size_t>(i - 1)] : base_sub[0];
        const double c = base_sub[static_cast<std::size_t>(i)];
        const double r = (i + 1 < n) ? base_sub[static_cast<std::size_t>(i + 1)] : base_sub[static_cast<std::size_t>(n - 1)];
        smooth[static_cast<std::size_t>(i)] = 0.2 * l + 0.6 * c + 0.2 * r;
        max_val = std::max(max_val, smooth[static_cast<std::size_t>(i)]);
    }
    if (max_val < min_strength) return {};
    const double thr = std::max(min_strength, max_val * 0.26);
    std::vector<double> work = smooth;
    std::vector<std::pair<double, double>> peaks;
    const int md = std::max(2, min_dist);
    while (true) {
        int best_idx = -1;
        double best_v = -1.0;
        for (int i = 0; i < n; ++i) {
            if (work[static_cast<std::size_t>(i)] > best_v) {
                best_v = work[static_cast<std::size_t>(i)];
                best_idx = i;
            }
        }
        if (best_idx < 0 || best_v < thr) break;
        double pos = static_cast<double>(best_idx);
        if (best_idx > 0 && best_idx + 1 < n) {
            const double lv = smooth[static_cast<std::size_t>(best_idx - 1)];
            const double cv = smooth[static_cast<std::size_t>(best_idx)];
            const double rv = smooth[static_cast<std::size_t>(best_idx + 1)];
            const double denom = lv + rv - 2.0 * cv;
            if (denom < -1e-9) {
                pos += std::clamp(0.5 * (lv - rv) / denom, -0.5, 0.5);
            }
        }
        peaks.emplace_back(pos, best_v);
        const int z0 = std::max(0, best_idx - md);
        const int z1 = std::min(n - 1, best_idx + md);
        for (int z = z0; z <= z1; ++z) work[static_cast<std::size_t>(z)] = 0.0;
    }
    std::sort(peaks.begin(), peaks.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    return peaks;
}

// 对齐 MaaPetit PR #54 flat_map._detect_axis_lines (commit 308127e)：
// 中位间距/ACF 初值锚定最强峰 + 线性回归补全海面/边角漏检绿线 + 13 区块双端外推限幅。
std::pair<std::vector<double>, double> detect_axis_lines_1d(const std::vector<double>& profile,
                                                            double seed_period,
                                                            double period_min,
                                                            double period_max,
                                                            double margin_lo,
                                                            double margin_hi) {
    const int n = static_cast<int>(profile.size());
    if (n < 16 || period_min <= 8.0 || period_max <= period_min) return {{}, 0.0};
    const int min_dist = std::max(4, static_cast<int>(std::lround(
                                         ((seed_period >= period_min && seed_period <= period_max)
                                              ? seed_period
                                              : period_min) *
                                         0.72)));
    const auto peaks = prominent_peaks_1d(profile, min_dist);
    if (peaks.size() < 3u) return {{}, 0.0};

    std::vector<double> valid_diffs;
    for (std::size_t i = 1; i < peaks.size(); ++i) {
        const double d = peaks[i].first - peaks[i - 1].first;
        if (d >= period_min && d <= period_max) valid_diffs.push_back(d);
    }
    double period = (seed_period >= period_min && seed_period <= period_max) ? seed_period : 0.0;
    if (!valid_diffs.empty()) {
        const double med_d = median_double(valid_diffs, period);
        if (period <= 0.0 || std::abs(med_d - period) <= period * 0.16) {
            period = med_d;
        }
    }
    if (period < period_min || period > period_max) return {{}, 0.0};

    double anchor = peaks[0].first;
    double best_val = peaks[0].second;
    for (const auto& p : peaks) {
        if (p.second > best_val) {
            best_val = p.second;
            anchor = p.first;
        }
    }

    std::map<int, std::pair<double, double>> indexed;
    for (const auto& [pos, val] : peaks) {
        const int k = static_cast<int>(std::lround((pos - anchor) / period));
        if (std::abs((pos - anchor) - static_cast<double>(k) * period) <= period * 0.14) {
            auto it = indexed.find(k);
            if (it == indexed.end() || val > it->second.second) {
                indexed[k] = {pos, val};
            }
        }
    }
    if (indexed.size() < 3u) return {{}, 0.0};

    double sum_k = 0.0, sum_p = 0.0, sum_kk = 0.0, sum_kp = 0.0;
    const double m = static_cast<double>(indexed.size());
    for (const auto& [k, pv] : indexed) {
        const double kf = static_cast<double>(k);
        sum_k += kf;
        sum_p += pv.first;
        sum_kk += kf * kf;
        sum_kp += kf * pv.first;
    }
    const double denom = m * sum_kk - sum_k * sum_k;
    if (std::abs(denom) < 1e-9) return {{}, 0.0};
    const double slope = (m * sum_kp - sum_k * sum_p) / denom;
    const double intercept = (sum_p - slope * sum_k) / m;
    if (slope < period_min * 0.80 || slope > period_max * 1.20) return {{}, 0.0};

    const int k_min = static_cast<int>(std::floor((0.0 - intercept) / slope));
    const int k_max = static_cast<int>(std::ceil((static_cast<double>(n - 1) - intercept) / slope));
    std::vector<double> lines;
    std::vector<int> chosen_ks;
    for (int k = k_min; k <= k_max; ++k) {
        const double pred = slope * static_cast<double>(k) + intercept;
        if (pred < -slope * (1.0 - margin_lo) ||
            pred > static_cast<double>(n - 1) + slope * (1.0 - margin_hi)) {
            continue;
        }
        const auto it = indexed.find(k);
        if (it != indexed.end() && std::abs(it->second.first - pred) <= slope * 0.08) {
            lines.push_back(it->second.first);
        } else {
            lines.push_back(pred);
        }
        chosen_ks.push_back(k);
    }
    // 整岛水平 WorldGrid 为 13 chunk (gx=320..528)，若左右两端同时发生无实测峰外推导致变成 14 chunk (15 条线)，
    // 仅保留东侧第 13 列，与 WorldGrid gx_min=320 零偏移对齐。
    if (margin_hi < margin_lo && lines.size() == 15u && indexed.size() == 13u &&
        indexed.count(chosen_ks.front()) == 0 && indexed.count(chosen_ks.back()) == 0) {
        lines.erase(lines.begin());
    }
    return {std::move(lines), slope};
}

// 构造保留外边缘像素零截断的分段线性逆映射表 src_coord[dst_idx]：
// 每对相邻绿线 [lines[i], lines[i+1]] 严格拉正为 target_chunk_px 宽度，左右/上下外侧余量按平均斜率等比保留，
// 既消除全图各处俯仰非线性压缩，又绝不裁掉任何一格边缘海岛/浅滩像素。
std::vector<float> build_margin_preserving_piecewise_map(const std::vector<double>& raw_lines,
                                                         int src_len,
                                                         double avg_src_period,
                                                         double target_chunk_px,
                                                         double& out_phase_px,
                                                         std::vector<double>& out_rect_lines) {
    out_rect_lines.clear();
    if (raw_lines.size() < 2u || src_len < 8 || avg_src_period <= 1.0 || target_chunk_px <= 1.0) {
        out_phase_px = 0.0;
        return {};
    }
    std::vector<double> lines;
    lines.reserve(raw_lines.size());
    for (double v : raw_lines) {
        if (v < 0.0 || v > static_cast<double>(src_len - 1)) continue;
        if (lines.empty() || v - lines.back() >= 4.0) lines.push_back(v);
    }
    if (lines.size() < 2u) return {};

    const double scale_margin = target_chunk_px / avg_src_period;
    const double left_dst = lines.front() * scale_margin;
    const double right_extra_src = std::max(0.0, static_cast<double>(src_len) - lines.back());
    const double right_dst = right_extra_src * scale_margin;
    const int num_chunks = static_cast<int>(lines.size()) - 1;
    const double total_dst_f = left_dst + static_cast<double>(num_chunks) * target_chunk_px + right_dst;
    const int dst_len = std::clamp(static_cast<int>(std::lround(total_dst_f)), 16, 16384);

    out_phase_px = left_dst;
    out_rect_lines.resize(lines.size());
    for (std::size_t i = 0; i < lines.size(); ++i) {
        out_rect_lines[i] = left_dst + static_cast<double>(i) * target_chunk_px;
    }

    std::vector<float> map_coords(static_cast<std::size_t>(dst_len), 0.0f);
    for (int d = 0; d < dst_len; ++d) {
        const double df = static_cast<double>(d);
        double s = 0.0;
        if (df < left_dst) {
            s = lines.front() - (left_dst - df) / std::max(1e-6, scale_margin);
        } else {
            const double rel = df - left_dst;
            const int ci = static_cast<int>(std::floor(rel / target_chunk_px));
            if (ci < num_chunks) {
                const int idx = std::max(0, ci);
                const double frac = (rel - static_cast<double>(idx) * target_chunk_px) / target_chunk_px;
                s = lines[static_cast<std::size_t>(idx)] +
                    frac * (lines[static_cast<std::size_t>(idx + 1)] - lines[static_cast<std::size_t>(idx)]);
            } else {
                const double over = rel - static_cast<double>(num_chunks) * target_chunk_px;
                s = lines.back() + over / std::max(1e-6, scale_margin);
            }
        }
        map_coords[static_cast<std::size_t>(d)] =
            static_cast<float>(std::clamp(s, 0.0, static_cast<double>(src_len - 1)));
    }
    return map_coords;
}

Image remap_separable_bilinear_replicate(const ImageView& src,
                                         const std::vector<float>& map_x,
                                         const std::vector<float>& map_y) {
    const int sw = src.width();
    const int sh = src.height();
    const int dw = static_cast<int>(map_x.size());
    const int dh = static_cast<int>(map_y.size());
    if (sw <= 0 || sh <= 0 || dw <= 0 || dh <= 0 || src.channels() < 3) return {};
    Image dst(dw, dh, PixelFormat::BGR24, 0);
    std::vector<int> x0s(static_cast<std::size_t>(dw)), x1s(static_cast<std::size_t>(dw));
    std::vector<float> wxs(static_cast<std::size_t>(dw));
    for (int x = 0; x < dw; ++x) {
        const float sx = std::clamp(map_x[static_cast<std::size_t>(x)], 0.0f, static_cast<float>(sw - 1));
        const int x0 = std::clamp(static_cast<int>(std::floor(sx)), 0, sw - 1);
        x0s[static_cast<std::size_t>(x)] = x0;
        x1s[static_cast<std::size_t>(x)] = std::min(sw - 1, x0 + 1);
        wxs[static_cast<std::size_t>(x)] = sx - static_cast<float>(x0);
    }
    for (int y = 0; y < dh; ++y) {
        const float sy = std::clamp(map_y[static_cast<std::size_t>(y)], 0.0f, static_cast<float>(sh - 1));
        const int y0 = std::clamp(static_cast<int>(std::floor(sy)), 0, sh - 1);
        const int y1 = std::min(sh - 1, y0 + 1);
        const float wy = sy - static_cast<float>(y0);
        const float wy0 = 1.0f - wy;
        const std::uint8_t* r0 = src.row(y0);
        const std::uint8_t* r1 = src.row(y1);
        std::uint8_t* drow = dst.row(y);
        for (int x = 0; x < dw; ++x) {
            const std::size_t ux = static_cast<std::size_t>(x);
            const float wx = wxs[ux];
            const float wx0 = 1.0f - wx;
            const std::uint8_t* p00 = r0 + static_cast<std::size_t>(x0s[ux]) * 3u;
            const std::uint8_t* p01 = r0 + static_cast<std::size_t>(x1s[ux]) * 3u;
            const std::uint8_t* p10 = r1 + static_cast<std::size_t>(x0s[ux]) * 3u;
            const std::uint8_t* p11 = r1 + static_cast<std::size_t>(x1s[ux]) * 3u;
            for (int c = 0; c < 3; ++c) {
                const float v0 = wx0 * static_cast<float>(p00[c]) + wx * static_cast<float>(p01[c]);
                const float v1 = wx0 * static_cast<float>(p10[c]) + wx * static_cast<float>(p11[c]);
                drow[ux * 3u + static_cast<std::size_t>(c)] =
                    static_cast<std::uint8_t>(std::clamp(static_cast<int>(std::lround(wy0 * v0 + wy * v1)), 0, 255));
            }
        }
    }
    return dst;
}

// 对齐 BPP / MaaPetit bundle_stitcher.py (estimate_grid_projection + rectify_tiles)：
// 按绿色网格线能量降序选取前 24 张含陆地瓦片（避免西南角起始的前 12 张纯海瓦片无显著绿线导致 k=0 失效！），
// 利用纵向绿色区域负荷网格线拟合相机俯仰消失点斜率 k，在平移拼接前统一消除单瓦片上窄下宽梯形收缩。
std::pair<double, double> estimate_tiles_keystone_projection(const std::vector<Image>& cropped_tiles) {
    if (cropped_tiles.empty()) return {0.0, 0.0};
    const int w = cropped_tiles[0].width();
    const int h = cropped_tiles[0].height();
    if (w < 256 || h < 160) return {0.5 * static_cast<double>(w - 1), 0.0};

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
            for (int x = 4; x < w; x += 8) {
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
        const std::vector<float> sig = extract_green_grid_signal(tv);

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

void unwarp_cropped_tiles_keystone(std::vector<Image>& io_bgrs,
                                   std::vector<std::optional<Rect>>& io_local_pmasks,
                                   std::vector<std::optional<Rect>>& io_local_hud_masks) {
    if (io_bgrs.size() < 2u) return;
    const auto [cx, k] = estimate_tiles_keystone_projection(io_bgrs);
    if (k <= 0.0) return;

    const int w = io_bgrs[0].width();
    const int h = io_bgrs[0].height();
    const double cy = 0.5 * static_cast<double>(h - 1);
    const int margin_x = static_cast<int>(std::ceil(std::max(cx, static_cast<double>(w) - cx) * k * cy)) + 2;
    const int margin_y = static_cast<int>(std::ceil(cy * cy * k)) + 2;
    const int out_w = ((w - 2 * margin_x) / 2) * 2;
    const int out_h = ((h - 2 * margin_y) / 2) * 2;
    if (out_w < 96 || out_h < 80) return;

    std::vector<float> inv_scales(static_cast<std::size_t>(out_h));
    std::vector<float> map_y(static_cast<std::size_t>(out_h));
    for (int oy = 0; oy < out_h; ++oy) {
        const double yy = static_cast<double>(oy + margin_y);
        const double inv_s = 1.0 / (1.0 - k * (yy - cy));
        inv_scales[static_cast<std::size_t>(oy)] = static_cast<float>(inv_s);
        map_y[static_cast<std::size_t>(oy)] =
            static_cast<float>(std::clamp(cy + (yy - cy) * inv_s, 0.0, static_cast<double>(h - 1)));
    }

    for (std::size_t ti = 0; ti < io_bgrs.size(); ++ti) {
        const ImageView src = io_bgrs[ti].view();
        Image dst(out_w, out_h, PixelFormat::BGR24, 0);
        for (int oy = 0; oy < out_h; ++oy) {
            const float sy = map_y[static_cast<std::size_t>(oy)];
            const int y0 = std::clamp(static_cast<int>(std::floor(sy)), 0, h - 1);
            const int y1 = std::min(h - 1, y0 + 1);
            const float wy = sy - static_cast<float>(y0);
            const float wy0 = 1.0f - wy;
            const float inv_s = inv_scales[static_cast<std::size_t>(oy)];
            const std::uint8_t* r0 = src.row(y0);
            const std::uint8_t* r1 = src.row(y1);
            std::uint8_t* drow = dst.row(oy);
            for (int ox = 0; ox < out_w; ++ox) {
                const float sx = std::clamp(
                    static_cast<float>(cx) + (static_cast<float>(ox + margin_x) - static_cast<float>(cx)) * inv_s,
                    0.0f, static_cast<float>(w - 1));
                const int x0 = std::clamp(static_cast<int>(std::floor(sx)), 0, w - 1);
                const int x1 = std::min(w - 1, x0 + 1);
                const float wx = sx - static_cast<float>(x0);
                const float wx0 = 1.0f - wx;
                const std::uint8_t* p00 = r0 + static_cast<std::size_t>(x0) * 3u;
                const std::uint8_t* p01 = r0 + static_cast<std::size_t>(x1) * 3u;
                const std::uint8_t* p10 = r1 + static_cast<std::size_t>(x0) * 3u;
                const std::uint8_t* p11 = r1 + static_cast<std::size_t>(x1) * 3u;
                for (int c = 0; c < 3; ++c) {
                    const float v0 = wx0 * static_cast<float>(p00[c]) + wx * static_cast<float>(p01[c]);
                    const float v1 = wx0 * static_cast<float>(p10[c]) + wx * static_cast<float>(p11[c]);
                    drow[static_cast<std::size_t>(ox) * 3u + static_cast<std::size_t>(c)] =
                        static_cast<std::uint8_t>(std::clamp(static_cast<int>(std::lround(wy0 * v0 + wy * v1)), 0, 255));
                }
            }
        }
        io_bgrs[ti] = std::move(dst);
        auto shift_opt_rect = [&](std::optional<Rect>& r_opt, int pad) {
            if (!r_opt.has_value()) return;
            const Rect r = *r_opt;
            const Rect shifted = Rect{r.x - margin_x - pad, r.y - margin_y - pad, r.w + 2 * pad, r.h + 2 * pad}
                                     .clamped(out_w, out_h);
            if (shifted.w > 0 && shifted.h > 0) r_opt = shifted;
            else r_opt.reset();
        };
        if (ti < io_local_pmasks.size()) shift_opt_rect(io_local_pmasks[ti], 4);
        if (ti < io_local_hud_masks.size()) shift_opt_rect(io_local_hud_masks[ti], 2);
    }
}

PreparedFlatTile build_prepared_tile_from_cropped(Image&& cropped_bgr,
                                                  int grid_row,
                                                  int grid_col,
                                                  const std::optional<Rect>& local_pmask,
                                                  const std::optional<Rect>& local_hud_mask) {
    PreparedFlatTile out{};
    out.bgr = std::move(cropped_bgr);
    out.grid_row = grid_row;
    out.grid_col = grid_col;

    const int cw = out.bgr.width();
    const int ch = out.bgr.height();
    const std::size_t n = static_cast<std::size_t>(cw) * static_cast<std::size_t>(ch);
    out.player_mask.assign(n, 0);
    out.dyn_mask.assign(n, 0);
    out.hud_mask.assign(n, 0);
    if (local_pmask.has_value()) {
        const Rect pm = local_pmask->clamped(cw, ch);
        for (int y = pm.y; y < pm.bottom(); ++y) {
            std::uint8_t* mr = out.player_mask.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(cw);
            for (int x = pm.x; x < pm.right(); ++x) mr[x] = 1;
        }
    }
    Rect hud_feat_guard{};
    if (local_hud_mask.has_value()) {
        const Rect hm = local_hud_mask->clamped(cw, ch);
        for (int y = hm.y; y < hm.bottom(); ++y) {
            std::uint8_t* mr = out.hud_mask.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(cw);
            for (int x = hm.x; x < hm.right(); ++x) mr[x] = 1;
        }
        // 外扩 12px 特征排除带，避开同态高通高斯模糊在左下角胶囊条边缘产生的振铃。
        hud_feat_guard = Rect{hm.x - 12, hm.y - 12, hm.w + 24, hm.h + 24}.clamped(cw, ch);
    }

    out.p1.w = cw;
    out.p1.h = ch;
    out.p1.feat = compute_homomorphic_highpass(out.bgr.view());
    const std::vector<float> gsig = extract_green_grid_signal(out.bgr.view());
    out.gcol_prof.assign(static_cast<std::size_t>(cw), 0.0);
    out.grow_prof.assign(static_cast<std::size_t>(ch), 0.0);
    Image dyn = build_dynamic_label_mask(out.bgr.view());
    if (!dyn.empty()) {
        const Image k5 = make_rect_kernel(5, 5);
        dyn = dilate_binary(dyn.view(), k5.view(), 1);
    }
    out.p1.valid.assign(n, 0.0f);

    for (int y = 0; y < ch; ++y) {
        const std::uint8_t* brow = out.bgr.row(y);
        const std::uint8_t* drow = dyn.empty() ? nullptr : dyn.row(y);
        const std::size_t roff = static_cast<std::size_t>(y) * static_cast<std::size_t>(cw);
        for (int x = 0; x < cw; ++x) {
            const std::size_t idx = roff + static_cast<std::size_t>(x);
            const std::uint8_t* p = brow + static_cast<std::size_t>(x) * 3u;
            const bool non_black = std::max({p[0], p[1], p[2]}) > 6u;
            const bool is_dyn = (drow != nullptr && drow[x] != 0);
            if (is_dyn) out.dyn_mask[idx] = 1;
            const bool in_hud_feat = !hud_feat_guard.empty() &&
                                     x >= hud_feat_guard.x && x < hud_feat_guard.right() &&
                                     y >= hud_feat_guard.y && y < hud_feat_guard.bottom();
            const bool masked = (out.player_mask[idx] != 0) || is_dyn || (out.hud_mask[idx] != 0) || in_hud_feat;
            if (non_black && !masked) {
                out.p1.valid[idx] = 1.0f;
                if (idx < out.p1.feat.size() && idx < gsig.size()) {
                    out.p1.feat[idx] += 0.042f * gsig[idx];
                    out.gcol_prof[static_cast<std::size_t>(x)] += static_cast<double>(gsig[idx]);
                    out.grow_prof[static_cast<std::size_t>(y)] += static_cast<double>(gsig[idx]);
                }
            } else if (idx < out.p1.feat.size()) {
                out.p1.feat[idx] = 0.0f;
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

std::vector<int> unique_linspace_int(int start, int stop, int num) {
    if (stop <= start || num <= 1) return {start};
    std::vector<int> vals;
    vals.reserve(static_cast<std::size_t>(num));
    for (int i = 0; i < num; ++i) {
        const int v = start + static_cast<int>((stop - start) * (static_cast<double>(i) / static_cast<double>(num - 1)));
        if (vals.empty() || vals.back() != v) vals.push_back(v);
    }
    return vals;
}

// 对齐 PC PR #54 bundle_stitcher.py::match_overlap：9 补丁纹理加权投票模板匹配 + 抛物线亚像素精化。
// 自动跳过纯白中央广场/纯外海无纹理子块（std < 0.008 同态高通域，等价线性域 0.85），由上下侧有纹理草地/礁石/建筑子块主导投票！
bool match_overlap_9patch(const FeaturePlane& prev,
                          const FeaturePlane& curr,
                          int min_x_1x,
                          int max_x_1x,
                          int min_y_1x,
                          int max_y_1x,
                          int scale,
                          bool prefer_consistent,
                          double min_score,
                          double& out_dx,
                          double& out_dy,
                          double& out_score) {
    if (prev.w <= 0 || prev.h <= 0 || curr.w != prev.w || curr.h != prev.h) return false;
    const int min_x = static_cast<int>(std::lround(static_cast<double>(min_x_1x) / static_cast<double>(scale)));
    const int max_x = static_cast<int>(std::lround(static_cast<double>(max_x_1x) / static_cast<double>(scale)));
    const int min_y = static_cast<int>(std::lround(static_cast<double>(min_y_1x) / static_cast<double>(scale)));
    const int max_y = static_cast<int>(std::lround(static_cast<double>(max_y_1x) / static_cast<double>(scale)));
    if (max_x < min_x || max_y < min_y) return false;

    const int w = curr.w;
    const int h = curr.h;
    const int pad = std::max(4, 20 / std::max(1, scale));
    const int x1 = pad - std::min(0, min_x);
    const int x2 = w - pad - std::max(0, max_x);
    const int y1 = pad - std::min(0, min_y);
    const int y2 = h - pad - std::max(0, max_y);
    const int patch_w = std::min(w / 4, (x2 - x1) / 2);
    const int patch_h = std::min(h / 3, (y2 - y1) / 2);
    if (patch_w < 16 || patch_h < 12) return false;

    const auto ys = unique_linspace_int(y1, y2 - patch_h, 3);
    const auto xs = unique_linspace_int(x1, x2 - patch_w, 3);

    const int sh = (max_y - min_y) + 1;
    const int sw = (max_x - min_x) + 1;
    std::vector<std::vector<float>> votes;
    std::vector<double> strengths;

    for (int py : ys) {
        for (int px : xs) {
            std::vector<float> patch(static_cast<std::size_t>(patch_w * patch_h));
            double v_cnt = 0.0;
            for (int r = 0; r < patch_h; ++r) {
                const auto off = static_cast<std::size_t>(py + r) * static_cast<std::size_t>(w) +
                                 static_cast<std::size_t>(px);
                std::copy_n(curr.feat.data() + off, static_cast<std::size_t>(patch_w),
                            patch.data() + static_cast<std::size_t>(r * patch_w));
                for (int c = 0; c < patch_w; ++c) v_cnt += curr.valid[off + static_cast<std::size_t>(c)];
            }
            if (v_cnt < 0.92 * static_cast<double>(patch_w * patch_h)) continue;
            // 同态对数高通特征约在 [-0.5, +0.5]（乘 180 对应线性灰度波动），跳过平坦纯白广场块 (std_lin < 0.85)。
            const double tex_lin = detail::buf_std_f32(patch.data(), patch.size()) * 180.0;
            if (tex_lin < 0.85) continue;

            const int roi_x = px + min_x;
            const int roi_y = py + min_y;
            const int roi_w = patch_w + (max_x - min_x);
            const int roi_h = patch_h + (max_y - min_y);
            if (roi_x < 0 || roi_y < 0 || roi_x + roi_w > prev.w || roi_y + roi_h > prev.h) continue;

            std::vector<float> roi(static_cast<std::size_t>(roi_w * roi_h));
            double rv_cnt = 0.0;
            for (int r = 0; r < roi_h; ++r) {
                const auto off = static_cast<std::size_t>(roi_y + r) * static_cast<std::size_t>(prev.w) +
                                 static_cast<std::size_t>(roi_x);
                std::copy_n(prev.feat.data() + off, static_cast<std::size_t>(roi_w),
                            roi.data() + static_cast<std::size_t>(r * roi_w));
                for (int c = 0; c < roi_w; ++c) rv_cnt += prev.valid[off + static_cast<std::size_t>(c)];
            }
            if (rv_cnt < 0.88 * static_cast<double>(roi_w * roi_h)) continue;

            int rw = 0, rh = 0;
            auto resp = detail::match_template_ccoeff_normed_f32(
                roi.data(), roi_w, roi_h, patch.data(), patch_w, patch_h, &rw, &rh);
            if (rw != sw || rh != sh || resp.size() != static_cast<std::size_t>(sw * sh)) continue;
            for (float& val : resp) {
                if (!std::isfinite(val)) val = 0.0f;
            }
            votes.push_back(std::move(resp));
            strengths.push_back(std::pow(std::min(10.0, tex_lin), 1.5));
        }
    }

    if (votes.empty()) return false;
    std::vector<float> score_map(static_cast<std::size_t>(sw * sh), 0.0f);
    if (prefer_consistent && votes.size() >= 3u) {
        const std::size_t cut = votes.size() / 2u;
        std::vector<float> col_vals(votes.size());
        for (std::size_t idx = 0; idx < score_map.size(); ++idx) {
            for (std::size_t vi = 0; vi < votes.size(); ++vi) col_vals[vi] = votes[vi][idx];
            std::sort(col_vals.begin(), col_vals.end());
            double s = 0.0;
            for (std::size_t vi = cut; vi < col_vals.size(); ++vi) s += col_vals[vi];
            score_map[idx] = static_cast<float>(s / static_cast<double>(col_vals.size() - cut));
        }
    } else {
        double tot = 0.0;
        for (double s : strengths) tot += s;
        if (tot <= 1e-9) return false;
        for (std::size_t vi = 0; vi < votes.size(); ++vi) {
            const float wf = static_cast<float>(strengths[vi] / tot);
            for (std::size_t idx = 0; idx < score_map.size(); ++idx) {
                score_map[idx] += votes[vi][idx] * wf;
            }
        }
    }

    int mx = 0, my = 0;
    double best = -2.0;
    for (int y = 0; y < sh; ++y) {
        for (int x = 0; x < sw; ++x) {
            const double v = static_cast<double>(score_map[static_cast<std::size_t>(y * sw + x)]);
            if (v > best) {
                best = v;
                mx = x;
                my = y;
            }
        }
    }
    if (best < min_score) return false;

    double dx = static_cast<double>(mx + min_x);
    double dy = static_cast<double>(my + min_y);
    if (mx > 0 && mx + 1 < sw) {
        const double l = score_map[static_cast<std::size_t>(my * sw + mx - 1)];
        const double c = score_map[static_cast<std::size_t>(my * sw + mx)];
        const double r = score_map[static_cast<std::size_t>(my * sw + mx + 1)];
        if (l + r < 2.0 * c - 1e-6) dx += std::clamp(0.5 * (l - r) / (l + r - 2.0 * c), -0.5, 0.5);
    }
    if (my > 0 && my + 1 < sh) {
        const double u = score_map[static_cast<std::size_t>((my - 1) * sw + mx)];
        const double c = score_map[static_cast<std::size_t>(my * sw + mx)];
        const double d = score_map[static_cast<std::size_t>((my + 1) * sw + mx)];
        if (u + d < 2.0 * c - 1e-6) dy += std::clamp(0.5 * (u - d) / (u + d - 2.0 * c), -0.5, 0.5);
    }

    out_dx = dx * static_cast<double>(scale);
    out_dy = dy * static_cast<double>(scale);
    out_score = best;
    return true;
}

bool measure_9patch_coarse_to_fine(const PreparedFlatTile& prev,
                                   const PreparedFlatTile& curr,
                                   int min_x,
                                   int max_x,
                                   int min_y,
                                   int max_y,
                                   double min_score,
                                   double& out_dx,
                                   double& out_dy,
                                   double& out_score) {
    if (prev.p2.w >= 96 && prev.p2.h >= 64) {
        double cdx = 0.0, cdy = 0.0, csc = 0.0;
        if (!match_overlap_9patch(prev.p2, curr.p2, min_x, max_x, min_y, max_y, 2, false,
                                  std::max(0.18, min_score - 0.10), cdx, cdy, csc)) {
            return false;
        }
        const int rx = static_cast<int>(std::lround(cdx));
        const int ry = static_cast<int>(std::lround(cdy));
        return match_overlap_9patch(prev.p1, curr.p1,
                                    std::max(min_x, rx - 5), std::min(max_x, rx + 5),
                                    std::max(min_y, ry - 5), std::min(max_y, ry + 5),
                                    1, false, min_score, out_dx, out_dy, out_score);
    }
    return match_overlap_9patch(prev.p1, curr.p1, min_x, max_x, min_y, max_y, 1, false,
                                min_score, out_dx, out_dy, out_score);
}

// 对齐 PC PR #54 bundle_stitcher.py::infer_camera_increment：从高置信水平步幅集合反推单步相机平移增量。
std::optional<double> infer_camera_increment_1d(const std::vector<std::pair<double, double>>& dx_scores) {
    std::vector<double> shifts;
    for (const auto& [dx, sc] : dx_scores) {
        if (sc >= 0.60 && std::abs(dx) > 12.0) shifts.push_back(std::abs(dx));
    }
    if (shifts.size() < 8u) return std::nullopt;
    const double typical = median_double(shifts, 0.0);
    if (typical <= 8.0) return std::nullopt;

    std::optional<double> best;
    double best_err = std::numeric_limits<double>::infinity();
    for (int s = 0; s < 256; ++s) {
        const double step = (0.18 + 0.88 * static_cast<double>(s) / 255.0) * typical;
        if (step <= 4.0) continue;
        std::vector<double> errs;
        std::vector<double> ratios;
        std::map<int, int> modes;
        int agree = 0;
        for (double sh : shifts) {
            const int cnt = static_cast<int>(std::lround(sh / step));
            const double err = std::abs(sh - static_cast<double>(cnt) * step);
            errs.push_back(err);
            if (cnt > 0 && err < 0.055 * step) {
                ++agree;
                modes[cnt]++;
                ratios.push_back(sh / static_cast<double>(cnt));
            }
        }
        if (static_cast<double>(agree) / static_cast<double>(shifts.size()) < 0.82) continue;
        bool has_mode = false;
        for (const auto& [k, v] : modes) {
            if (k >= 1 && v >= 5) {
                has_mode = true;
                break;
            }
        }
        if (!has_mode) continue;
        const double med_err = median_double(errs, 1e9);
        if (med_err < best_err && !ratios.empty()) {
            best_err = med_err;
            best = median_double(ratios, step);
        }
    }
    return best;
}

double wrap_signed_period(double delta, double period) noexcept {
    if (period <= 1.0) return delta;
    double r = std::fmod(delta, period);
    if (r > 0.5 * period) r -= period;
    if (r < -0.5 * period) r += period;
    return r;
}

// 估计所有瓦片共享的 16x16 绿色网格线周期 (Tx, Ty) 及每张瓦片的亚像素 1D 相位 (phi_x, phi_y)，
// 从物理几何上彻底锁死无纹理中央白色广场与东海岸的跨瓦片位移 (dx ≡ phi_x[a] - phi_x[b] mod Tx)，杜绝半区块 (+131px) 错位！
void estimate_tiles_green_grid_phases(std::vector<PreparedFlatTile>& prep,
                                      double& out_tx,
                                      double& out_ty) {
    out_tx = 0.0;
    out_ty = 0.0;
    if (prep.empty()) return;
    const int tw = prep[0].p1.w;
    const int th = prep[0].p1.h;
    if (tw < 64 || th < 64) return;

    std::vector<double> txs, tys;
    const int max_px = std::min(480, std::max(40, (tw * 7) / 10));
    const int max_py = std::min(480, std::max(40, (th * 7) / 10));
    for (const auto& t : prep) {
        const auto px = estimate_1d_grid_period(t.gcol_prof, 28, max_px);
        if (px.ok && px.corr >= 0.22) txs.push_back(px.period);
        const auto py = estimate_1d_grid_period(t.grow_prof, 28, max_py);
        if (py.ok && py.corr >= 0.22) tys.push_back(py.period);
    }
    if (txs.size() >= std::max<std::size_t>(2u, prep.size() / 5u)) {
        out_tx = median_double(txs, 0.0);
    }
    if (tys.size() >= std::max<std::size_t>(2u, prep.size() / 5u)) {
        out_ty = median_double(tys, 0.0);
    }

    auto lock_1d_phase = [](const std::vector<double>& prof_in, double period, double& out_phi) -> bool {
        const int n = static_cast<int>(prof_in.size());
        if (period <= 16.0 || n < static_cast<int>(std::ceil(period * 0.85))) return false;
        std::vector<double> prof(static_cast<std::size_t>(n), 0.0);
        constexpr int kWin = 12;
        double mean_p = 0.0;
        for (int i = 0; i < n; ++i) {
            const int a = std::max(0, i - kWin);
            const int b = std::min(n - 1, i + kWin);
            double sum = 0.0;
            for (int j = a; j <= b; ++j) sum += prof_in[static_cast<std::size_t>(j)];
            prof[static_cast<std::size_t>(i)] =
                std::max(0.0, prof_in[static_cast<std::size_t>(i)] - sum / static_cast<double>(b - a + 1));
            mean_p += prof[static_cast<std::size_t>(i)];
        }
        mean_p /= static_cast<double>(std::max(1, n));
        if (mean_p <= 1e-4) return false;

        // 3 点平滑后做亚像素梳状积分响应求峰值相位
        std::vector<double> sm(static_cast<std::size_t>(n), 0.0);
        for (int i = 0; i < n; ++i) {
            const double l = prof[static_cast<std::size_t>(std::max(0, i - 1))];
            const double c = prof[static_cast<std::size_t>(i)];
            const double r = prof[static_cast<std::size_t>(std::min(n - 1, i + 1))];
            sm[static_cast<std::size_t>(i)] = 0.25 * l + 0.50 * c + 0.25 * r;
        }
        const int steps = std::max(64, static_cast<int>(std::lround(period * 2.0)));
        std::vector<double> comb(static_cast<std::size_t>(steps), 0.0);
        int best_s = 0;
        double best_v = -1.0;
        double sum_v = 0.0;
        for (int s = 0; s < steps; ++s) {
            const double ph = (static_cast<double>(s) / static_cast<double>(steps)) * period;
            double acc = 0.0;
            int cnt = 0;
            for (double pos = ph; pos < static_cast<double>(n - 1); pos += period) {
                const int i0 = std::clamp(static_cast<int>(std::floor(pos)), 0, n - 2);
                const double f = pos - static_cast<double>(i0);
                acc += (1.0 - f) * sm[static_cast<std::size_t>(i0)] + f * sm[static_cast<std::size_t>(i0 + 1)];
                ++cnt;
            }
            const double val = (cnt > 0) ? (acc / static_cast<double>(cnt)) : 0.0;
            comb[static_cast<std::size_t>(s)] = val;
            sum_v += val;
            if (val > best_v) {
                best_v = val;
                best_s = s;
            }
        }
        const double avg_comb = sum_v / static_cast<double>(steps);
        if (best_v < std::max(18.0, avg_comb * 2.6)) return false;

        const double lv = comb[static_cast<std::size_t>((best_s + steps - 1) % steps)];
        const double cv = comb[static_cast<std::size_t>(best_s)];
        const double rv = comb[static_cast<std::size_t>((best_s + 1) % steps)];
        double sub = 0.0;
        if (lv + rv < 2.0 * cv - 1e-6) {
            sub = std::clamp(0.5 * (lv - rv) / (lv + rv - 2.0 * cv), -0.5, 0.5);
        }
        double phi = ((static_cast<double>(best_s) + sub) / static_cast<double>(steps)) * period;
        phi = std::fmod(phi, period);
        if (phi < 0.0) phi += period;
        out_phi = phi;
        return true;
    };

    for (auto& t : prep) {
        if (out_tx > 16.0) t.has_phi_x = lock_1d_phase(t.gcol_prof, out_tx, t.phi_x);
        if (out_ty > 16.0) t.has_phi_y = lock_1d_phase(t.grow_prof, out_ty, t.phi_y);
    }
}

} // namespace

Image build_chunk_grid_line_mask(const ImageView& rectified_bgr,
                                 double chunk_px,
                                 double phase_x_px,
                                 double phase_y_px) {
    if (rectified_bgr.empty() || rectified_bgr.channels() < 3) return {};
    const int dst_w = rectified_bgr.width();
    const int dst_h = rectified_bgr.height();
    std::vector<std::uint8_t> rect_raw_u8;
    const std::vector<float> rect_sig = extract_green_grid_signal(rectified_bgr, &rect_raw_u8);
    Image mask(dst_w, dst_h, PixelFormat::Gray8, 0);
    const double T = chunk_px;
    const double band_tol = std::max(2.2, T * 0.035);

    auto near_periodic_line = [&](double coord, double phase) -> bool {
        if (T <= 1.0) return false;
        double d = std::fmod(coord - phase, T);
        if (d < 0.0) d += T;
        return (d <= band_tol) || ((T - d) <= band_tol);
    };

    for (int y = 0; y < dst_h; ++y) {
        const bool on_row_grid = near_periodic_line(static_cast<double>(y), phase_y_px);
        std::uint8_t* mrow = mask.row(y);
        const std::size_t roff = static_cast<std::size_t>(y) * static_cast<std::size_t>(dst_w);
        for (int x = 0; x < dst_w; ++x) {
            const std::size_t idx = roff + static_cast<std::size_t>(x);
            const bool on_col_grid = near_periodic_line(static_cast<double>(x), phase_x_px);
            if (((on_row_grid || on_col_grid) && rect_sig[idx] > 6.5f) || rect_raw_u8[idx] != 0) {
                mrow[x] = 255;
            }
        }
    }
    const Image k3 = make_rect_kernel(3, 3);
    return dilate_binary(mask.view(), k3.view(), 1);
}

ChunkGridRectifyResult rectify_pano_by_chunk_grid(const ImageView& pano_bgr,
                                                  double default_tile_size_px) {
    ChunkGridRectifyResult res{};
    res.tile_size_px = std::max(4.0, default_tile_size_px);
    if (pano_bgr.empty() || pano_bgr.channels() < 3) return res;

    Image src_owned = (pano_bgr.channels() == 3) ? Image::from_view(pano_bgr) : to_bgr24(pano_bgr);
    const int w = src_owned.width();
    const int h = src_owned.height();
    if (w < 96 || h < 96) {
        res.rectified_bgr = std::move(src_owned);
        return res;
    }

    std::vector<std::uint8_t> raw_line_u8;
    const std::vector<float> sig = extract_green_grid_signal(src_owned.view(), &raw_line_u8);
    std::vector<double> col_prof(static_cast<std::size_t>(w), 0.0);
    std::vector<double> row_prof(static_cast<std::size_t>(h), 0.0);
    for (int y = 0; y < h; ++y) {
        const std::size_t roff = static_cast<std::size_t>(y) * static_cast<std::size_t>(w);
        for (int x = 0; x < w; ++x) {
            const double v = static_cast<double>(sig[roff + static_cast<std::size_t>(x)]);
            col_prof[static_cast<std::size_t>(x)] += v;
            row_prof[static_cast<std::size_t>(y)] += v;
        }
    }

    // 放宽最大周期至 750px 以同时兼容 720p (Tx≈240)、1080p (Tx≈360) 与 2K 截图。
    const int max_px = std::min(750, std::max(64, (w * 7) / 10));
    const int max_py = std::min(750, std::max(64, (h * 7) / 10));
    const auto px = estimate_1d_grid_period(col_prof, 32, max_px);
    const auto py = estimate_1d_grid_period(row_prof, 32, max_py);
    if (!px.ok || !py.ok || (px.period / py.period) < 0.52 || (px.period / py.period) > 1.92) {
        res.rectified_bgr = std::move(src_owned);
        return res;
    }

    // 优先执行分段正方形区块网格拉正（对齐 BPP / MaaPetit flat_map.rectify_to_square_chunks + 边缘零截断保留）。
    const double pmin_x = std::max(28.0, px.period * 0.76);
    const double pmax_x = std::min(780.0, px.period * 1.28);
    const double pmin_y = std::max(28.0, py.period * 0.76);
    const double pmax_y = std::min(780.0, py.period * 1.28);
    auto [raw_x_lines, slope_x] = detect_axis_lines_1d(col_prof, px.period, pmin_x, pmax_x, 0.45, 0.30);
    auto [raw_y_lines, slope_y] = detect_axis_lines_1d(row_prof, py.period, pmin_y, pmax_y, 0.45, 0.45);

    res.grid_detected = true;
    int dst_w = w;
    int dst_h = h;

    if (raw_x_lines.size() >= 3u && raw_y_lines.size() >= 3u &&
        slope_x > 16.0 && slope_y > 16.0 &&
        (slope_x / slope_y) >= 0.52 && (slope_x / slope_y) <= 1.92) {
        res.period_x_px = slope_x;
        res.period_y_px = slope_y;
        res.chunk_px = slope_x;
        res.scale_x = 1.0;
        res.scale_y = std::clamp(slope_x / slope_y, 0.65, 1.65);
        res.tile_size_px = std::clamp(res.chunk_px / 16.0, 2.0, 64.0);

        double phase_x_rect = 0.0, phase_y_rect = 0.0;
        std::vector<double> rect_xs, rect_ys;
        const auto map_x = build_margin_preserving_piecewise_map(
            raw_x_lines, w, slope_x, res.chunk_px, phase_x_rect, rect_xs);
        const auto map_y = build_margin_preserving_piecewise_map(
            raw_y_lines, h, slope_y, res.chunk_px, phase_y_rect, rect_ys);
        if (!map_x.empty() && !map_y.empty()) {
            res.rectified_bgr = remap_separable_bilinear_replicate(src_owned.view(), map_x, map_y);
            dst_w = res.rectified_bgr.width();
            dst_h = res.rectified_bgr.height();
            res.phase_x_px = phase_x_rect;
            res.phase_y_px = phase_y_rect;
            res.chunks_x = static_cast<int>(rect_xs.size()) - 1;
            res.chunks_y = static_cast<int>(rect_ys.size()) - 1;
            res.x_lines = std::move(rect_xs);
            res.y_lines = std::move(rect_ys);
            res.scale_x = static_cast<double>(dst_w) / static_cast<double>(std::max(1, w));
            res.scale_y = static_cast<double>(dst_h) / static_cast<double>(std::max(1, h));
        }
    }

    if (res.rectified_bgr.empty()) {
        res.period_x_px = px.period;
        res.period_y_px = py.period;
        res.chunk_px = px.period;
        res.scale_x = 1.0;
        res.scale_y = std::clamp(px.period / py.period, 0.65, 1.65);
        res.tile_size_px = std::clamp(res.chunk_px / 16.0, 2.0, 64.0);
        dst_w = w;
        dst_h = std::max(32, static_cast<int>(std::lround(static_cast<double>(h) * res.scale_y)));
        res.rectified_bgr = (std::abs(res.scale_y - 1.0) > 1e-3)
                                ? resize(src_owned.view(), dst_w, dst_h, InterpMode::Bilinear)
                                : std::move(src_owned);
        res.phase_x_px = px.phase;
        res.phase_y_px = py.phase * res.scale_y;
    }

    // 构建拉正后的绿色区块网格线屏蔽掩膜（仅标记落在周期网格线相位 ±2.5px 且自身呈现黄绿高通响应的像素，绝不误伤树冠）。
    res.grid_line_mask = build_chunk_grid_line_mask(
        res.rectified_bgr.view(), res.chunk_px, res.phase_x_px, res.phase_y_px);
    return res;
}

Result<FlatGridStitchOutput> stitch_flat_grid_rows(const std::vector<StitchTileInput>& tiles,
                                                   const FlatGridStitchConfig& cfg) {
    if (tiles.empty()) {
        return Result<FlatGridStitchOutput>::failure("平面网格拼接失败：输入瓦片为空");
    }
    for (const auto& t : tiles) {
        if (t.bgr.empty()) {
            return Result<FlatGridStitchOutput>::failure("平面网格拼接失败：存在空图像瓦片");
        }
    }

    bool has_real_map_ui = false;
    std::vector<Image> cropped_bgrs;
    std::vector<std::optional<Rect>> local_pmasks;
    std::vector<std::optional<Rect>> local_hud_masks;
    cropped_bgrs.reserve(tiles.size());
    local_pmasks.reserve(tiles.size());
    local_hud_masks.reserve(tiles.size());
    for (std::size_t ti = 0; ti < tiles.size(); ++ti) {
        const auto& t = tiles[ti];
        Image bgr_full = (t.bgr.channels() == 3) ? t.bgr : to_bgr24(t.bgr.view());
        if (ti == 0 && cfg.apply_safe_crop) {
            has_real_map_ui = (detect_region_load_switch(bgr_full.view(), nullptr) != RegionLoadSwitchState::NotFound);
        }
        const Rect crop = cfg.apply_safe_crop
                              ? cfg.crop_spec.resolve_crop(bgr_full.view())
                              : Rect{0, 0, bgr_full.width(), bgr_full.height()};
        cropped_bgrs.push_back(bgr_full.crop(crop));
        std::optional<Rect> lpm;
        if (t.player_mask_rect.has_value()) {
            const Rect pm_global = t.player_mask_rect->clamped(bgr_full.width(), bgr_full.height());
            const int ix0 = std::max(crop.x, pm_global.x) - crop.x;
            const int iy0 = std::max(crop.y, pm_global.y) - crop.y;
            const int ix1 = std::min(crop.right(), pm_global.right()) - crop.x;
            const int iy1 = std::min(crop.bottom(), pm_global.bottom()) - crop.y;
            if (ix1 > ix0 && iy1 > iy0) lpm = Rect{ix0, iy0, ix1 - ix0, iy1 - iy0};
        }
        local_pmasks.push_back(lpm);
        std::optional<Rect> lhm;
        if (cfg.apply_safe_crop && has_real_map_ui) {
            const Rect hm = cfg.crop_spec.resolve_bottom_left_hud_in_crop(bgr_full.view(), crop);
            if (!hm.empty()) lhm = hm;
        }
        local_hud_masks.push_back(lhm);
    }

    const int raw_tw = cropped_bgrs[0].width();
    const int raw_th = cropped_bgrs[0].height();
    for (const auto& cb : cropped_bgrs) {
        if (cb.width() != raw_tw || cb.height() != raw_th) {
            return Result<FlatGridStitchOutput>::failure("平面网格拼接失败：瓦片裁剪尺寸不一致");
        }
    }

    if (cfg.rectify_chunk_grid && cropped_bgrs.size() >= 2u) {
        unwarp_cropped_tiles_keystone(cropped_bgrs, local_pmasks, local_hud_masks);
    }

    std::vector<PreparedFlatTile> prep;
    prep.reserve(tiles.size());
    for (std::size_t i = 0; i < tiles.size(); ++i) {
        prep.push_back(build_prepared_tile_from_cropped(
            std::move(cropped_bgrs[i]), tiles[i].grid_row, tiles[i].grid_col, local_pmasks[i], local_hud_masks[i]));
    }

    const int tw = prep[0].p1.w;
    const int th = prep[0].p1.h;

    if (prep.size() == 1u) {
        FlatGridStitchOutput out{};
        Image pano = prep[0].bgr.clone();
        if (cfg.repair_black_holes) {
            pano = repair_pano_black_holes(pano.view());
            pano = fill_pano_exterior_black_margins(pano.view());
        }
        out.unrectified_pano_bgr = pano.clone();
        out.unrectified_valid_mask = Image(pano.width(), pano.height(), PixelFormat::Gray8, 255);
        if (cfg.rectify_chunk_grid) {
            out.chunk_grid = rectify_pano_by_chunk_grid(pano.view(), cfg.default_tile_size_px);
            pano = std::move(out.chunk_grid.rectified_bgr);
        }
        out.stitch.panorama_bgr = std::move(pano);
        out.stitch.tile_origins_px = {{0.0, 0.0}};
        out.stitch.mean_pair_ncc = 1.0;
        out.stitch.min_pair_ncc = 1.0;
        out.stitch.stitched_count = 1;
        return Result<FlatGridStitchOutput>::success(std::move(out));
    }

    // 估计全套瓦片共享的 16x16 绿色网格线周期 (tile_tx, tile_ty) 与单瓦片 1D 绿线相位 (phi_x, phi_y)。
    double tile_tx = 0.0, tile_ty = 0.0;
    if (cfg.rectify_chunk_grid) {
        estimate_tiles_green_grid_phases(prep, tile_tx, tile_ty);
    }

    // 按 grid_row 分组，每行内部按 grid_col 升序排列（同格重复抓拍保留最新一帧）。
    std::map<int, std::map<int, int>> row_col_map;
    for (std::size_t i = 0; i < prep.size(); ++i) {
        row_col_map[prep[i].grid_row][prep[i].grid_col] = static_cast<int>(i);
    }

    // =========================================================================
    // Phase 1：9 补丁纹理加权投票 + infer_camera_increment 步幅对齐 + 16x16 绿网格 1D 相位硬锁！
    // =========================================================================
    struct HEdgeInfo {
        int ia = 0;
        int ib = 0;
        double dx = 0.0;
        double dy = 0.0;
        double ncc = 0.0;
        bool bidir_ok = false;
        bool phase_locked = false;
        bool valid = false;
    };
    std::map<std::pair<int, int>, HEdgeInfo> h_edges;
    std::vector<double> h_dxs_hi, h_dxs_all;
    std::vector<std::pair<double, double>> h_dx_scores;
    const int max_h_search = std::max(48, static_cast<int>(std::lround(tw * 0.58)));

    for (const auto& [r, cols] : row_col_map) {
        std::vector<int> idxs;
        idxs.reserve(cols.size());
        for (const auto& [c, idx] : cols) idxs.push_back(idx);
        for (std::size_t k = 0; k + 1 < idxs.size(); ++k) {
            const int ia = idxs[k];
            const int ib = idxs[k + 1];
            const auto& ta = prep[static_cast<std::size_t>(ia)];
            const auto& tb = prep[static_cast<std::size_t>(ib)];

            double dx = 0.0, dy = 0.0, ncc = 0.0;
            bool bidir_ok = false;
            bool got = false;

            // 优先使用 9 补丁纹理加权投票（自动忽略纯白中央广场平坦子块），小尺寸瓦片兼容回退经典多尺度条带。
            double dx9 = 0.0, dy9 = 0.0, sc9 = 0.0;
            const bool ok9 = measure_9patch_coarse_to_fine(
                ta, tb, -3, max_h_search, -cfg.max_perp_drift_px, cfg.max_perp_drift_px,
                cfg.min_pair_ncc, dx9, dy9, sc9);
            double dxb = 0.0, dyb = 0.0, scb = 0.0;
            bool bidir_b = false;
            const bool okb = match_horizontal_pair(
                ta, tb, cfg.max_perp_drift_px, cfg.min_pair_ncc, dxb, dyb, scb, bidir_b);

            if (ok9 && okb) {
                if (std::hypot(dx9 - dxb, dy9 - dyb) <= 6.5) {
                    const double w9 = std::max(0.05, sc9 * sc9);
                    const double wb = std::max(0.05, scb * scb);
                    dx = (w9 * dx9 + wb * dxb) / (w9 + wb);
                    dy = (w9 * dy9 + wb * dyb) / (w9 + wb);
                    ncc = std::max(sc9, scb);
                    bidir_ok = true;
                    got = true;
                } else if (tile_tx > 16.0 && ta.has_phi_x && tb.has_phi_x) {
                    const double target_mod = ta.phi_x - tb.phi_x;
                    const double err9 = std::abs(wrap_signed_period(dx9 - target_mod, tile_tx));
                    const double errb = std::abs(wrap_signed_period(dxb - target_mod, tile_tx));
                    if (err9 + 4.0 < errb) {
                        dx = dx9;
                        dy = dy9;
                        ncc = sc9;
                        got = true;
                    } else if (errb + 4.0 < err9) {
                        dx = dxb;
                        dy = dyb;
                        ncc = scb;
                        bidir_ok = bidir_b;
                        got = true;
                    } else if (sc9 >= scb) {
                        dx = dx9;
                        dy = dy9;
                        ncc = sc9;
                        got = true;
                    } else {
                        dx = dxb;
                        dy = dyb;
                        ncc = scb;
                        bidir_ok = bidir_b;
                        got = true;
                    }
                } else if (sc9 >= scb - 0.04) {
                    dx = dx9;
                    dy = dy9;
                    ncc = sc9;
                    got = true;
                } else {
                    dx = dxb;
                    dy = dyb;
                    ncc = scb;
                    bidir_ok = bidir_b;
                    got = true;
                }
            } else if (ok9) {
                dx = dx9;
                dy = dy9;
                ncc = sc9;
                got = true;
            } else if (okb) {
                dx = dxb;
                dy = dyb;
                ncc = scb;
                bidir_ok = bidir_b;
                got = true;
            }

            if (got) {
                const bool phase_ok = !(tile_tx > 16.0 && ta.has_phi_x && tb.has_phi_x) ||
                                      std::abs(wrap_signed_period(dx - (ta.phi_x - tb.phi_x), tile_tx)) <=
                                          std::max(10.0, tile_tx * 0.055);
                h_edges[{ia, ib}] = {ia, ib, dx, dy, ncc, bidir_ok, phase_ok, true};
                if (dx > 20.0 && phase_ok) {
                    h_dxs_all.push_back(dx);
                    h_dx_scores.emplace_back(dx, ncc);
                    if ((bidir_ok || sc9 >= 0.55) && ncc >= 0.48) h_dxs_hi.push_back(dx);
                }
            }
        }
    }
    const double med_dx = median_double(h_dxs_hi.size() >= 2u ? h_dxs_hi : h_dxs_all, tw * 0.48);
    const std::optional<double> cam_inc = infer_camera_increment_1d(h_dx_scores);

    // Phase 1b：对所有违反 16x16 绿网格线周期相位（如中央白色广场 +131px 半区块错配或 +17px 墙线漂移）
    // 或低置信步幅的水平边，用「相机步幅 + 绿网格 1D 精确相位」在 ±8px 窄窗重新精修锁定！
    const double phase_tol_x = (tile_tx > 16.0) ? std::max(9.0, tile_tx * 0.052) : 1e9;
    const double phase_tol_y = (tile_ty > 16.0) ? std::max(8.0, tile_ty * 0.055) : 1e9;

    for (const auto& [r, cols] : row_col_map) {
        std::vector<int> idxs;
        idxs.reserve(cols.size());
        for (const auto& [c, idx] : cols) idxs.push_back(idx);
        for (std::size_t k = 0; k + 1 < idxs.size(); ++k) {
            const int ia = idxs[k];
            const int ib = idxs[k + 1];
            const auto& ta = prep[static_cast<std::size_t>(ia)];
            const auto& tb = prep[static_cast<std::size_t>(ib)];
            auto it = h_edges.find({ia, ib});

            const bool has_pair_phi_x = (tile_tx > 16.0 && ta.has_phi_x && tb.has_phi_x);
            const double target_mod_x = has_pair_phi_x ? (ta.phi_x - tb.phi_x) : 0.0;
            const bool has_pair_phi_y = (tile_ty > 16.0 && ta.has_phi_y && tb.has_phi_y);
            const double lock_dy = has_pair_phi_y ? wrap_signed_period(ta.phi_y - tb.phi_y, tile_ty) : 0.0;

            bool need_relock = (it == h_edges.end());
            if (!need_relock) {
                const auto& e = it->second;
                const bool bad_phase = has_pair_phi_x &&
                                       std::abs(wrap_signed_period(e.dx - target_mod_x, tile_tx)) > phase_tol_x;
                const bool too_big = e.dx > std::min(static_cast<double>(tw - 16), med_dx * 1.42 + 36.0);
                const bool small_unreliable = (e.dx < med_dx * 0.65 - 30.0) && !(e.bidir_ok && e.ncc >= 0.52 && !bad_phase);
                const bool inc_drift = cam_inc.has_value() && e.ncc < 0.72 &&
                                       std::abs(e.dx - std::round(e.dx / *cam_inc) * (*cam_inc)) > 6.5;
                need_relock = bad_phase || too_big || small_unreliable || inc_drift;
            }
            if (!need_relock) continue;

            double nom_dx = med_dx;
            if (it != h_edges.end() && cam_inc.has_value()) {
                const double snapped = std::round(it->second.dx / *cam_inc) * (*cam_inc);
                if (snapped >= 8.0 && snapped <= max_h_search &&
                    std::abs(it->second.dx - snapped) <= (*cam_inc) * 0.30) {
                    nom_dx = snapped;
                }
            }
            if (has_pair_phi_x) {
                // 生成满足 dx ≡ phi_x[a] - phi_x[b] (mod Tx) 的全部候选步幅（含边界截断短步与标准步），取模板得分最高者！
                std::vector<double> cand_dxs;
                const double base_locked = nom_dx - wrap_signed_period(nom_dx - target_mod_x, tile_tx);
                for (int m = -2; m <= 2; ++m) {
                    const double cdx = base_locked + static_cast<double>(m) * tile_tx;
                    if (cdx >= -2.0 && cdx <= static_cast<double>(max_h_search)) cand_dxs.push_back(cdx);
                }
                double best_cdx = base_locked;
                double best_cdy = (std::abs(lock_dy) <= cfg.max_perp_drift_px) ? lock_dy : 0.0;
                double best_csc = -1.0;
                for (double cdx : cand_dxs) {
                    const int rx = static_cast<int>(std::lround(cdx));
                    const int ry = static_cast<int>(std::lround(best_cdy));
                    double fdx = 0.0, fdy = 0.0, fsc = 0.0;
                    if (match_overlap_9patch(ta.p1, tb.p1, rx - 6, rx + 6, ry - 4, ry + 4, 1,
                                             /*prefer_consistent=*/true, 0.16, fdx, fdy, fsc)) {
                        // 微幅向标准步幅 med_dx 加先验偏置，避免纯海/纯白区误选 0 步或 2 倍步
                        const double adj = fsc - 0.08 * std::abs(fdx - nom_dx) / std::max(40.0, tile_tx);
                        if (adj > best_csc) {
                            best_csc = adj;
                            best_cdx = fdx;
                            best_cdy = fdy;
                        }
                    }
                }
                if (best_csc >= cfg.min_pair_ncc - 0.06) {
                    h_edges[{ia, ib}] = {ia, ib, best_cdx, best_cdy, std::max(0.38, best_csc), true, true, true};
                } else if (base_locked >= -2.0 && base_locked <= static_cast<double>(max_h_search)) {
                    // 纯白中央广场内部零纹理时直接由 16x16 绿网格亚像素相位精确锚定！
                    h_edges[{ia, ib}] = {ia, ib, base_locked, best_cdy, 0.42, true, true, true};
                } else if (it != h_edges.end()) {
                    h_edges.erase(it);
                }
            } else if (cam_inc.has_value()) {
                const int rx = static_cast<int>(std::lround(nom_dx));
                double fdx = 0.0, fdy = 0.0, fsc = 0.0;
                if (match_overlap_9patch(ta.p1, tb.p1, rx - 5, rx + 5, -4, 4, 1,
                                         /*prefer_consistent=*/true, cfg.min_pair_ncc, fdx, fdy, fsc)) {
                    h_edges[{ia, ib}] = {ia, ib, fdx, fdy, fsc, true, false, true};
                } else if (it != h_edges.end()) {
                    h_edges.erase(it);
                }
            } else if (it != h_edges.end()) {
                h_edges.erase(it);
            }
        }
    }

    // 组装每一行的全宽特征条带 RowStrip 并记录行总宽度。
    std::vector<RowStrip> strips;
    std::vector<double> row_widths;
    strips.reserve(row_col_map.size());
    row_widths.reserve(row_col_map.size());
    for (const auto& [r, cols] : row_col_map) {
        std::vector<int> idxs;
        idxs.reserve(cols.size());
        for (const auto& [c, idx] : cols) idxs.push_back(idx);
        std::vector<Vec2d> lpos(idxs.size(), {0.0, 0.0});
        double min_lx = 0.0, max_lx = 0.0;
        for (std::size_t k = 0; k + 1 < idxs.size(); ++k) {
            const auto it = h_edges.find({idxs[k], idxs[k + 1]});
            if (it != h_edges.end()) {
                lpos[k + 1].x = lpos[k].x + it->second.dx;
                lpos[k + 1].y = lpos[k].y + it->second.dy;
            } else {
                lpos[k + 1].x = lpos[k].x + med_dx;
                lpos[k + 1].y = lpos[k].y;
            }
            min_lx = std::min(min_lx, lpos[k + 1].x);
            max_lx = std::max(max_lx, lpos[k + 1].x);
        }
        row_widths.push_back(max_lx - min_lx);
        strips.push_back(build_row_strip(r, idxs, lpos, prep, tw, th));
    }

    // =========================================================================
    // Phase 2：整行条带对整行条带垂直配准（全水平搜索自由度，解决蛇形行间大偏移）。
    // =========================================================================
    struct StripPair {
        double dx = 0.0;
        double dy = 0.0;
        double ncc = 0.0;
        bool ok = false;
    };
    std::vector<StripPair> strip_pairs(strips.size() > 1u ? strips.size() - 1u : 0u);
    std::vector<double> v_dys_hi, v_dys_all;
    for (std::size_t r = 0; r + 1 < strips.size(); ++r) {
        double dx = 0.0, dy = 0.0, ncc = 0.0;
        if (match_row_strips(strips[r], strips[r + 1], th, cfg.min_pair_ncc, dx, dy, ncc)) {
            strip_pairs[r] = {dx, dy, ncc, true};
            if (dy > 16.0) {
                v_dys_all.push_back(dy);
                if (ncc >= 0.45) v_dys_hi.push_back(dy);
            }
        }
    }
    const double med_dy = median_double(v_dys_hi.size() >= 2u ? v_dys_hi : v_dys_all, th * 0.55);

    std::vector<Vec2d> row_origin(strips.size(), {0.0, 0.0});
    for (std::size_t r = 0; r + 1 < strips.size(); ++r) {
        if (strip_pairs[r].ok) {
            row_origin[r + 1].x = row_origin[r].x + strip_pairs[r].dx;
            row_origin[r + 1].y = row_origin[r].y + strip_pairs[r].dy;
        } else {
            row_origin[r + 1].x = row_origin[r].x;
            row_origin[r + 1].y = row_origin[r].y + med_dy;
        }
    }

    const int nt = static_cast<int>(prep.size());
    std::vector<Vec2d> pos_init(static_cast<std::size_t>(nt), {0.0, 0.0});
    for (std::size_t r = 0; r < strips.size(); ++r) {
        for (std::size_t k = 0; k < strips[r].tile_indices.size(); ++k) {
            const int ti = strips[r].tile_indices[k];
            pos_init[static_cast<std::size_t>(ti)].x = row_origin[r].x + strips[r].local_pos[k].x;
            pos_init[static_cast<std::size_t>(ti)].y = row_origin[r].y + strips[r].local_pos[k].y;
        }
    }

    // =========================================================================
    // Phase 3：跨行重叠精修（带 16x16 绿线相位一致性校验 + 行间垂直一致性过滤）+ 边界等宽锁 + Huber IRLS。
    // =========================================================================
    std::vector<PairShiftConstraint> edges;
    double ncc_sum = 0.0;
    double min_ncc = 1.0;
    int ncc_cnt = 0;

    // 3a. 行内水平边
    for (const auto& s : strips) {
        for (std::size_t k = 0; k + 1 < s.tile_indices.size(); ++k) {
            const int ia = s.tile_indices[k];
            const int ib = s.tile_indices[k + 1];
            const auto it = h_edges.find({ia, ib});
            if (it != h_edges.end()) {
                const auto& e = it->second;
                const double w = e.phase_locked ? std::max(0.35, 1.15 * e.ncc * e.ncc)
                                                : std::max(0.18, e.ncc * e.ncc);
                edges.push_back({ia, ib, e.dx, e.dy, w, e.ncc, false, true, false});
                ncc_sum += e.ncc;
                min_ncc = std::min(min_ncc, e.ncc);
                ++ncc_cnt;
            } else {
                edges.push_back({ia, ib, med_dx, 0.0, 0.04, 0.0, true, true, false});
            }
        }
    }

    // 3b. 跨行实际重叠瓦片局部精修 + 整行条带锚定边 + 物理止点行宽一致性约束
    for (std::size_t r = 0; r + 1 < strips.size(); ++r) {
        const auto& sa = strips[r];
        const auto& sb = strips[r + 1];
        int cross_ok_cnt = 0;
        int best_anchor_i = sa.tile_indices[0];
        int best_anchor_j = sb.tile_indices[0];
        double best_ov_area = -1.0;
        const double expected_row_dy = strip_pairs[r].ok ? strip_pairs[r].dy : med_dy;

        for (int ia : sa.tile_indices) {
            for (int ib : sb.tile_indices) {
                const auto& ta = prep[static_cast<std::size_t>(ia)];
                const auto& tb = prep[static_cast<std::size_t>(ib)];
                const double pdx = pos_init[static_cast<std::size_t>(ib)].x - pos_init[static_cast<std::size_t>(ia)].x;
                const double pdy = pos_init[static_cast<std::size_t>(ib)].y - pos_init[static_cast<std::size_t>(ia)].y;
                const double ov_w = std::min(static_cast<double>(tw), pdx + tw) - std::max(0.0, pdx);
                const double ov_h = std::min(static_cast<double>(th), pdy + th) - std::max(0.0, pdy);
                if (ov_w > 0.0 && ov_h > 0.0) {
                    const double area = ov_w * ov_h;
                    if (area > best_ov_area) {
                        best_ov_area = area;
                        best_anchor_i = ia;
                        best_anchor_j = ib;
                    }
                }
                double rdx = 0.0, rdy = 0.0, rncc = 0.0;
                if (refine_overlapping_tile_pair(ta, tb, pdx, pdy,
                                                 std::max(cfg.min_pair_ncc, 0.36),
                                                 rdx, rdy, rncc)) {
                    // 校验跨行匹配与行间 dy 及 16x16 绿网格相位严格一致，防止无纹理区伪相关拉歪相邻行。
                    if (strip_pairs[r].ok && std::abs(rdy - expected_row_dy) > 9.5) {
                        continue;
                    }
                    if (tile_tx > 16.0 && ta.has_phi_x && tb.has_phi_x &&
                        std::abs(wrap_signed_period(rdx - (ta.phi_x - tb.phi_x), tile_tx)) > phase_tol_x) {
                        continue;
                    }
                    if (tile_ty > 16.0 && ta.has_phi_y && tb.has_phi_y &&
                        std::abs(wrap_signed_period(rdy - (ta.phi_y - tb.phi_y), tile_ty)) > phase_tol_y) {
                        continue;
                    }
                    edges.push_back({ia, ib, rdx, rdy, std::max(0.45, 2.20 * rncc * rncc), rncc, false, false, false});
                    ncc_sum += rncc;
                    min_ncc = std::min(min_ncc, rncc);
                    ++ncc_cnt;
                    ++cross_ok_cnt;
                }
            }
        }

        // 保留整行条带级锚定边（对齐 bundle_stitcher.py turn/boundary），确保行间刚性连通。
        const double adx = pos_init[static_cast<std::size_t>(best_anchor_j)].x -
                           pos_init[static_cast<std::size_t>(best_anchor_i)].x;
        const double ady = pos_init[static_cast<std::size_t>(best_anchor_j)].y -
                           pos_init[static_cast<std::size_t>(best_anchor_i)].y;
        if (strip_pairs[r].ok) {
            const double aw = (cross_ok_cnt == 0)
                                  ? std::max(0.60, 2.0 * strip_pairs[r].ncc * strip_pairs[r].ncc)
                                  : 0.40;
            edges.push_back({best_anchor_i, best_anchor_j, adx, ady, aw, strip_pairs[r].ncc, false, false, true});
            if (cross_ok_cnt == 0) {
                ncc_sum += strip_pairs[r].ncc;
                min_ncc = std::min(min_ncc, strip_pairs[r].ncc);
                ++ncc_cnt;
            }
            // 对齐 BPP / bundle_stitcher.py:550：若相邻两行扫至相同的东西物理边界（宽度差 <= 28px），给首尾两端施加软等宽约束防止中间行单侧拉伸！
            if (sa.tile_indices.size() >= 3u && sb.tile_indices.size() >= 3u &&
                std::abs(row_widths[r] - row_widths[r + 1]) <= 28.0 &&
                std::abs(strip_pairs[r].dx) <= 28.0) {
                edges.push_back({sa.tile_indices.front(), sb.tile_indices.front(),
                                 0.0, strip_pairs[r].dy, 0.50, 1.0, false, false, true});
                edges.push_back({sa.tile_indices.back(), sb.tile_indices.back(),
                                 0.0, strip_pairs[r].dy, 0.50, 1.0, false, false, true});
            }
        } else if (cross_ok_cnt == 0) {
            edges.push_back({best_anchor_i, best_anchor_j, adx, ady, 0.04, 0.0, true, false, true});
        }
    }

    if (ncc_cnt == 0) {
        return Result<FlatGridStitchOutput>::failure("平面网格拼接失败：行优先配准后无可靠纹理匹配");
    }

    // 全局 2D 平移束平差（对齐 bundle_stitcher.py solve_positions：Huber delta=2.5，仅剔除 cross-row 离群边 > 8.5px，绝不切断行内/行间连通图！）。
    std::vector<Vec2d> pos = pos_init;
    std::vector<double> huber_w(edges.size(), 1.0);
    constexpr double kHuberDelta = 2.5;

    for (int iter = 0; iter < 8; ++iter) {
        const int dim = nt;
        std::vector<double> a_mat(static_cast<std::size_t>(dim * dim), 0.0);
        std::vector<double> b_rhs(static_cast<std::size_t>(dim * 2), 0.0);
        a_mat[0] = 1e6; // 锚定 tile 0
        for (int i = 0; i < dim; ++i) {
            a_mat[static_cast<std::size_t>(i * dim + i)] += 1e-6;
        }
        for (std::size_t ei = 0; ei < edges.size(); ++ei) {
            const auto& e = edges[ei];
            const double w = e.weight * huber_w[ei];
            if (w <= 0.0) continue;
            const auto ii = static_cast<std::size_t>(e.i);
            const auto jj = static_cast<std::size_t>(e.j);
            a_mat[ii * static_cast<std::size_t>(dim) + ii] += w;
            a_mat[jj * static_cast<std::size_t>(dim) + jj] += w;
            a_mat[ii * static_cast<std::size_t>(dim) + jj] -= w;
            a_mat[jj * static_cast<std::size_t>(dim) + ii] -= w;
            b_rhs[ii * 2u + 0u] -= w * e.dx;
            b_rhs[jj * 2u + 0u] += w * e.dx;
            b_rhs[ii * 2u + 1u] -= w * e.dy;
            b_rhs[jj * 2u + 1u] += w * e.dy;
        }
        std::vector<double> sol;
        if (!detail::solve_linear_system(dim, a_mat, b_rhs, 2, sol) ||
            sol.size() < static_cast<std::size_t>(dim * 2)) {
            break;
        }
        for (int i = 0; i < nt; ++i) {
            pos[static_cast<std::size_t>(i)].x = sol[static_cast<std::size_t>(i * 2 + 0)];
            pos[static_cast<std::size_t>(i)].y = sol[static_cast<std::size_t>(i * 2 + 1)];
        }
        for (std::size_t ei = 0; ei < edges.size(); ++ei) {
            const auto& e = edges[ei];
            if (e.is_prior) {
                huber_w[ei] = 1.0;
                continue;
            }
            const double rx = (pos[static_cast<std::size_t>(e.j)].x - pos[static_cast<std::size_t>(e.i)].x) - e.dx;
            const double ry = (pos[static_cast<std::size_t>(e.j)].y - pos[static_cast<std::size_t>(e.i)].y) - e.dy;
            const double err = std::hypot(rx, ry);
            if (iter >= 4 && !e.horizontal && !e.is_row_anchor && err > 8.5) {
                huber_w[ei] = 0.0;
            } else {
                huber_w[ei] = (err <= kHuberDelta) ? 1.0 : (kHuberDelta / err);
            }
        }
    }

    double min_x = pos[0].x, min_y = pos[0].y;
    double max_x = pos[0].x + tw, max_y = pos[0].y + th;
    for (int i = 1; i < nt; ++i) {
        min_x = std::min(min_x, pos[static_cast<std::size_t>(i)].x);
        min_y = std::min(min_y, pos[static_cast<std::size_t>(i)].y);
        max_x = std::max(max_x, pos[static_cast<std::size_t>(i)].x + tw);
        max_y = std::max(max_y, pos[static_cast<std::size_t>(i)].y + th);
    }
    for (auto& p : pos) {
        p.x -= min_x;
        p.y -= min_y;
    }

    const int canvas_w = std::clamp(static_cast<int>(std::ceil(max_x - min_x)), tw, 12288);
    const int canvas_h = std::clamp(static_cast<int>(std::ceil(max_y - min_y)), th, 12288);
    const std::size_t cn = static_cast<std::size_t>(canvas_w) * static_cast<std::size_t>(canvas_h);
    std::vector<float> acc_b(cn, 0.0f), acc_g(cn, 0.0f), acc_r(cn, 0.0f), acc_w(cn, 0.0f);

    // 中心优先 Voronoi + 窄接缝平滑羽化融合（严格排除左下角 hud_mask 页签像素，由相邻瓦片或海面平滑填补，绝不残留 UI 胶囊！）。
    std::vector<float> best_score(cn, 0.0f);
    const float inv_half_w = 2.0f / static_cast<float>(std::max(1, tw));
    const float inv_half_h = 2.0f / static_cast<float>(std::max(1, th));
    const float half_w_c = 0.5f * static_cast<float>(tw - 1);
    const float half_h_c = 0.5f * static_cast<float>(th - 1);

    for (int i = 0; i < nt; ++i) {
        const auto& tile = prep[static_cast<std::size_t>(i)];
        const int ox = static_cast<int>(std::lround(pos[static_cast<std::size_t>(i)].x));
        const int oy = static_cast<int>(std::lround(pos[static_cast<std::size_t>(i)].y));
        for (int y = 0; y < th; ++y) {
            const int cy = oy + y;
            if (cy < 0 || cy >= canvas_h) continue;
            const float dy_edge = std::max(1e-3f, 1.0f - std::abs(static_cast<float>(y) - half_h_c) * inv_half_h);
            const std::uint8_t* srow = tile.bgr.row(y);
            const std::size_t troff = static_cast<std::size_t>(y) * static_cast<std::size_t>(tw);
            const std::size_t croff = static_cast<std::size_t>(cy) * static_cast<std::size_t>(canvas_w);
            for (int x = 0; x < tw; ++x) {
                const int cx = ox + x;
                if (cx < 0 || cx >= canvas_w) continue;
                const std::uint8_t* p = srow + static_cast<std::size_t>(x) * 3u;
                if (std::max({p[0], p[1], p[2]}) <= 3u) continue;
                const std::size_t tidx = troff + static_cast<std::size_t>(x);
                if (tile.hud_mask[tidx] != 0) continue;
                const bool masked = (tile.player_mask[tidx] != 0) || (tile.dyn_mask[tidx] != 0);
                const float dx_edge = std::max(1e-3f, 1.0f - std::abs(static_cast<float>(x) - half_w_c) * inv_half_w);
                const float sc = masked ? 1e-4f : std::min(dx_edge, dy_edge);
                const std::size_t cidx = croff + static_cast<std::size_t>(cx);
                if (sc > best_score[cidx]) {
                    best_score[cidx] = sc;
                }
            }
        }
    }

    constexpr float kSeamBand = 0.08f;
    for (int i = 0; i < nt; ++i) {
        const auto& tile = prep[static_cast<std::size_t>(i)];
        const int ox = static_cast<int>(std::lround(pos[static_cast<std::size_t>(i)].x));
        const int oy = static_cast<int>(std::lround(pos[static_cast<std::size_t>(i)].y));
        for (int y = 0; y < th; ++y) {
            const int cy = oy + y;
            if (cy < 0 || cy >= canvas_h) continue;
            const float dy_edge = std::max(1e-3f, 1.0f - std::abs(static_cast<float>(y) - half_h_c) * inv_half_h);
            const std::uint8_t* srow = tile.bgr.row(y);
            const std::size_t troff = static_cast<std::size_t>(y) * static_cast<std::size_t>(tw);
            const std::size_t croff = static_cast<std::size_t>(cy) * static_cast<std::size_t>(canvas_w);
            for (int x = 0; x < tw; ++x) {
                const int cx = ox + x;
                if (cx < 0 || cx >= canvas_w) continue;
                const std::uint8_t* p = srow + static_cast<std::size_t>(x) * 3u;
                if (std::max({p[0], p[1], p[2]}) <= 3u) continue;
                const std::size_t tidx = troff + static_cast<std::size_t>(x);
                if (tile.hud_mask[tidx] != 0) continue;
                const bool masked = (tile.player_mask[tidx] != 0) || (tile.dyn_mask[tidx] != 0);
                const float dx_edge = std::max(1e-3f, 1.0f - std::abs(static_cast<float>(x) - half_w_c) * inv_half_w);
                const float sc = masked ? 1e-4f : std::min(dx_edge, dy_edge);
                const std::size_t cidx = croff + static_cast<std::size_t>(cx);
                const float bsc = best_score[cidx];
                float w = 0.0f;
                if (bsc <= 0.01f) {
                    w = 1e-4f;
                } else {
                    const float gap = bsc - sc;
                    if (gap >= kSeamBand) continue;
                    const float t = 1.0f - gap / kSeamBand;
                    w = t * t * (3.0f - 2.0f * t);
                }
                acc_b[cidx] += w * static_cast<float>(p[0]);
                acc_g[cidx] += w * static_cast<float>(p[1]);
                acc_r[cidx] += w * static_cast<float>(p[2]);
                acc_w[cidx] += w;
            }
        }
    }

    Image pano(canvas_w, canvas_h, PixelFormat::BGR24, 0);
    Image raw_valid(canvas_w, canvas_h, PixelFormat::Gray8, 0);
    for (int y = 0; y < canvas_h; ++y) {
        std::uint8_t* drow = pano.row(y);
        std::uint8_t* vrow = raw_valid.row(y);
        const std::size_t roff = static_cast<std::size_t>(y) * static_cast<std::size_t>(canvas_w);
        for (int x = 0; x < canvas_w; ++x) {
            const std::size_t idx = roff + static_cast<std::size_t>(x);
            const float w = acc_w[idx];
            if (w > 1e-6f) {
                const float inv = 1.0f / w;
                drow[x * 3 + 0] = static_cast<std::uint8_t>(std::clamp(std::lround(acc_b[idx] * inv), 0L, 255L));
                drow[x * 3 + 1] = static_cast<std::uint8_t>(std::clamp(std::lround(acc_g[idx] * inv), 0L, 255L));
                drow[x * 3 + 2] = static_cast<std::uint8_t>(std::clamp(std::lround(acc_r[idx] * inv), 0L, 255L));
                vrow[x] = 255;
            }
        }
    }

    if (cfg.repair_black_holes) {
        pano = repair_pano_black_holes(pano.view());
        pano = fill_pano_exterior_black_margins(pano.view());
    }

    FlatGridStitchOutput out{};
    out.unrectified_pano_bgr = pano.clone();
    out.unrectified_valid_mask = std::move(raw_valid);
    if (cfg.rectify_chunk_grid) {
        out.chunk_grid = rectify_pano_by_chunk_grid(pano.view(), cfg.default_tile_size_px);
        pano = std::move(out.chunk_grid.rectified_bgr);
        if (std::abs(out.chunk_grid.scale_x - 1.0) > 1e-3 ||
            std::abs(out.chunk_grid.scale_y - 1.0) > 1e-3) {
            for (auto& p : pos) {
                p.x *= out.chunk_grid.scale_x;
                p.y *= out.chunk_grid.scale_y;
            }
        }
    }
    out.stitch.panorama_bgr = std::move(pano);
    out.stitch.tile_origins_px = std::move(pos);
    out.stitch.mean_pair_ncc = ncc_sum / static_cast<double>(std::max(1, ncc_cnt));
    out.stitch.min_pair_ncc = min_ncc;
    out.stitch.stitched_count = nt;
    return Result<FlatGridStitchOutput>::success(std::move(out));
}

} // namespace petit::nav
