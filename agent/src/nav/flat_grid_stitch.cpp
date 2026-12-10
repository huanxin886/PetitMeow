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

// 提取绿色区域负荷网格线的高通增强响应（仅在陆地/浅滩有效区响应亮黄绿细线，排除深蓝海面与大块均匀绿草）。
std::vector<float> extract_green_grid_signal(const ImageView& bgr,
                                             std::vector<std::uint8_t>* out_raw_line_mask = nullptr) {
    const int w = bgr.width();
    const int h = bgr.height();
    const int ch = bgr.channels();
    const std::size_t n = static_cast<std::size_t>(w) * static_cast<std::size_t>(h);
    std::vector<float> raw_g(n, 0.0f);
    std::vector<std::uint8_t> valid_land(n, 0);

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
            // 排除深蓝/青蓝外海（B 显著高于 R 且 B >= G - 6）。
            if (b > r + 24 && b >= g - 4) continue;
            valid_land[roff + static_cast<std::size_t>(x)] = 1;
            const float lime = static_cast<float>(g) + 0.35f * static_cast<float>(r) - 1.35f * static_cast<float>(b);
            raw_g[roff + static_cast<std::size_t>(x)] = std::max(0.0f, lime);
        }
    }

    const std::vector<float> smooth = detail::gaussian_blur_f32_reflect(raw_g, w, h, 3.2);
    std::vector<float> sig(n, 0.0f);
    if (out_raw_line_mask != nullptr) {
        out_raw_line_mask->assign(n, 0);
    }

    for (int y = 0; y < h; ++y) {
        const std::uint8_t* row = bgr.row(y);
        const std::size_t roff = static_cast<std::size_t>(y) * static_cast<std::size_t>(w);
        for (int x = 0; x < w; ++x) {
            const std::size_t idx = roff + static_cast<std::size_t>(x);
            if (valid_land[idx] == 0) continue;
            const std::uint8_t* p = row + static_cast<std::size_t>(x) * static_cast<std::size_t>(ch);
            const int b = p[0];
            const int g = p[1];
            const int r = p[2];
            const float diff = raw_g[idx] - smooth[idx];
            if (diff > 6.5f && g >= 95 && g >= b + 24 && g >= r - 25) {
                sig[idx] = diff;
                if (out_raw_line_mask != nullptr && diff > 11.5f) {
                    (*out_raw_line_mask)[idx] = 255;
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
    const int eff_max = std::min(max_period, n / 2 - 2);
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
    std::vector<std::uint8_t> player_mask;
    std::vector<std::uint8_t> dyn_mask;
    int grid_row = 0;
    int grid_col = 0;
};

PreparedFlatTile prepare_flat_tile(const StitchTileInput& in,
                                   const FlatGridStitchConfig& cfg) {
    Image bgr_full = (in.bgr.channels() == 3) ? in.bgr : to_bgr24(in.bgr.view());
    const Rect crop = cfg.apply_safe_crop
                          ? cfg.crop_spec.resolve_crop(bgr_full.view())
                          : Rect{0, 0, bgr_full.width(), bgr_full.height()};
    PreparedFlatTile out{};
    out.bgr = bgr_full.crop(crop);
    out.grid_row = in.grid_row;
    out.grid_col = in.grid_col;

    const int cw = out.bgr.width();
    const int ch = out.bgr.height();
    const std::size_t n = static_cast<std::size_t>(cw) * static_cast<std::size_t>(ch);
    out.player_mask.assign(n, 0);
    out.dyn_mask.assign(n, 0);
    if (in.player_mask_rect.has_value()) {
        const Rect pm_global = in.player_mask_rect->clamped(bgr_full.width(), bgr_full.height());
        const int ix0 = std::max(crop.x, pm_global.x) - crop.x;
        const int iy0 = std::max(crop.y, pm_global.y) - crop.y;
        const int ix1 = std::min(crop.right(), pm_global.right()) - crop.x;
        const int iy1 = std::min(crop.bottom(), pm_global.bottom()) - crop.y;
        if (ix1 > ix0 && iy1 > iy0) {
            for (int y = iy0; y < iy1; ++y) {
                std::uint8_t* mr = out.player_mask.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(cw);
                for (int x = ix0; x < ix1; ++x) mr[x] = 1;
            }
        }
    }

    out.p1.w = cw;
    out.p1.h = ch;
    out.p1.feat = compute_homomorphic_highpass(out.bgr.view());
    const std::vector<float> gsig = extract_green_grid_signal(out.bgr.view());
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
            if (is_dyn) {
                out.dyn_mask[idx] = 1;
            }
            const bool masked = (out.player_mask[idx] != 0) || is_dyn;
            if (non_black && !masked) {
                out.p1.valid[idx] = 1.0f;
                if (idx < out.p1.feat.size() && idx < gsig.size()) {
                    out.p1.feat[idx] += 0.012f * gsig[idx];
                }
            } else if (idx < out.p1.feat.size()) {
                out.p1.feat[idx] = 0.0f;
            }
        }
    }

    // 预计算 2x / 4x 盒式下采样金字塔（4x -> 2x -> 1x 粗到精配准，提速 >100x 且保留亚像素精度）。
    if (cw >= 256 && ch >= 160) {
        out.p2 = downsample_plane_2x(out.p1);
        if (out.p2.w >= 200 && out.p2.h >= 100) {
            out.p4 = downsample_plane_2x(out.p2);
        }
    }
    return out;
}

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

// 4x -> 2x -> 1x 金字塔单向行内水平配准（允许边界截断 dx >= -4，不再误杀靠岛边缘的小步幅）。
bool match_one_way_horizontal(const PreparedFlatTile& a,
                              const PreparedFlatTile& b,
                              bool reverse_dir, // false: b左带在a中搜；true: a右带在b中搜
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

    const int tw = std::clamp(static_cast<int>(std::lround(w * 0.28)), 16, w / 2);
    const int th = std::clamp(h - 2 * std::min(max_perp_drift, h / 5), 20, h);
    const int ty = (h - th) / 2;
    const int inset = std::min(10, std::max(4, (w - tw) / 10));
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

    if (has_p2) {
        const Rect tpl2{tpl1.x / 2, tpl1.y / 2, std::max(8, tpl1.w / 2), std::max(8, tpl1.h / 2)};
        Rect src2{};
        if (has_p4) {
            const Rect tpl4{tpl2.x / 2, tpl2.y / 2, std::max(8, tpl2.w / 2), std::max(8, tpl2.h / 2)};
            const int perp4 = std::max(2, (max_perp_drift + 3) / 4);
            const Rect src4 = make_coarse_src(src_tile.p4.w, src_tile.p4.h, tpl4, perp4);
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
                const Rect src4 = make_v_src(src_s.p4.w, src_s.p4.h, tpl4, 4);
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

// 局部精修任意两个实际重叠的跨行瓦片（在预测位移 pred_dx, pred_dy 附近 ±16px 窗口内亚像素精修）。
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
    constexpr int kRad = 16;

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

    // 在 b 坐标系下的重叠区内部收缩 kRad 边距构造模板，避免搜出 a 边界。
    const int bx0 = std::clamp(static_cast<int>(std::lround(ox0 - pred_dx)) + kRad, 0, tw);
    const int by0 = std::clamp(static_cast<int>(std::lround(oy0 - pred_dy)) + kRad, 0, th);
    const int bx1 = std::clamp(static_cast<int>(std::lround(ox1 - pred_dx)) - kRad, bx0, tw);
    const int by1 = std::clamp(static_cast<int>(std::lround(oy1 - pred_dy)) - kRad, by0, th);
    const int pw = bx1 - bx0;
    const int ph = by1 - by0;
    if (pw < 32 || ph < 20) return false;

    const Rect tpl1{bx0, by0, pw, ph};
    const int est_ax = static_cast<int>(std::lround(bx0 + pred_dx));
    const int est_ay = static_cast<int>(std::lround(by0 + pred_dy));

    Rect fine_src1{};
    if (a.p2.w > 0 && b.p2.w > 0 && pw >= 64 && ph >= 40) {
        const Rect tpl2{tpl1.x / 2, tpl1.y / 2, tpl1.w / 2, tpl1.h / 2};
        const Rect src2 = clamped_local_window(est_ax / 2, est_ay / 2, tpl2.w, tpl2.h, kRad / 2 + 1, a.p2.w, a.p2.h);
        double mx2 = 0.0, my2 = 0.0, ncc2 = 0.0;
        if (!match_patch_on_plane(a.p2, b.p2, tpl2, src2, std::max(0.20, min_ncc - 0.08), mx2, my2, ncc2)) {
            return false;
        }
        fine_src1 = clamped_local_window(static_cast<int>(std::lround(mx2 * 2.0)),
                                         static_cast<int>(std::lround(my2 * 2.0)),
                                         tpl1.w, tpl1.h, 4, tw, th);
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

bool has_green_chunk_grid_lines(const ImageView& frame_bgr, const FlatGridCropSpec& crop_spec) {
    if (frame_bgr.empty() || frame_bgr.channels() < 3) return false;
    const Rect crop = crop_spec.resolve_crop(frame_bgr);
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
    const auto px = estimate_1d_grid_period(col_prof, 28, std::min(280, sub.width() / 2 - 2));
    const auto py = estimate_1d_grid_period(row_prof, 28, std::min(280, sub.height() / 2 - 2));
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
            if (v <= 85) ++label_dark;
        }
    }
    const int label_area = std::max(1, label_roi.area());
    if (label_bright < std::max(14, label_area / 28) || label_dark < label_area / 5) {
        return RegionLoadSwitchState::NotFound;
    }

    // 检查胶囊开关内部：关闭态圆钮靠左且整体低饱和暗棕；开启态圆钮右移且底轨呈暖黄绿高亮或地图已出现绿网格。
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
            if (h >= 16 && h <= 82 && s >= 78 && v >= 138) {
                ++active_warm_green;
            }
            if (v >= 96) {
                if (x < mid_x) ++left_knob_px;
                else ++right_knob_px;
            }
        }
    }
    const int inner_area = std::max(1, (pill_roi.w - 6) * std::max(1, iy1 - iy0));
    if (static_cast<double>(active_warm_green) / static_cast<double>(inner_area) >= 0.12 ||
        (right_knob_px >= std::max(12, inner_area / 8) && right_knob_px > left_knob_px * 3 / 2) ||
        has_green_chunk_grid_lines(frame_bgr)) {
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

    const auto px = estimate_1d_grid_period(col_prof, 32, std::min(320, w / 2 - 2));
    const auto py = estimate_1d_grid_period(row_prof, 32, std::min(320, h / 2 - 2));
    if (!px.ok || !py.ok || (px.period / py.period) < 0.52 || (px.period / py.period) > 1.92) {
        res.rectified_bgr = std::move(src_owned);
        return res;
    }

    res.grid_detected = true;
    res.period_x_px = px.period;
    res.period_y_px = py.period;
    // M 图视角存在轻微俯仰透视导致 Y 周期略小于 X 周期（Ty < Tx）；以水平正交周期 Tx 为基准将 Y 等比拉伸为严格 1:1 正方形 16x16 区块。
    res.chunk_px = px.period;
    res.scale_x = 1.0;
    res.scale_y = std::clamp(px.period / py.period, 0.65, 1.65);
    res.tile_size_px = std::clamp(res.chunk_px / 16.0, 4.0, 64.0);

    const int dst_w = w;
    const int dst_h = std::max(32, static_cast<int>(std::lround(static_cast<double>(h) * res.scale_y)));
    res.rectified_bgr = (std::abs(res.scale_y - 1.0) > 1e-3)
                            ? resize(src_owned.view(), dst_w, dst_h, InterpMode::Bilinear)
                            : std::move(src_owned);

    // 构建拉正后的绿色区块网格线屏蔽掩膜（仅标记落在周期网格线相位 ±2.5px 且自身呈现黄绿高通响应的像素，绝不误伤树冠）。
    std::vector<std::uint8_t> rect_raw_u8;
    const std::vector<float> rect_sig = extract_green_grid_signal(res.rectified_bgr.view(), &rect_raw_u8);
    res.grid_line_mask = Image(dst_w, dst_h, PixelFormat::Gray8, 0);
    const double phase_x = px.phase;
    const double phase_y = py.phase * res.scale_y;
    const double T = res.chunk_px;
    const double band_tol = std::max(2.2, T * 0.035);

    auto near_periodic_line = [&](double coord, double phase) -> bool {
        if (T <= 1.0) return false;
        double d = std::fmod(coord - phase, T);
        if (d < 0.0) d += T;
        return (d <= band_tol) || ((T - d) <= band_tol);
    };

    for (int y = 0; y < dst_h; ++y) {
        const bool on_row_grid = near_periodic_line(static_cast<double>(y), phase_y);
        std::uint8_t* mrow = res.grid_line_mask.row(y);
        const std::size_t roff = static_cast<std::size_t>(y) * static_cast<std::size_t>(dst_w);
        for (int x = 0; x < dst_w; ++x) {
            const std::size_t idx = roff + static_cast<std::size_t>(x);
            const bool on_col_grid = near_periodic_line(static_cast<double>(x), phase_x);
            if (((on_row_grid || on_col_grid) && rect_sig[idx] > 6.5f) || rect_raw_u8[idx] != 0) {
                mrow[x] = 255;
            }
        }
    }
    const Image k3 = make_rect_kernel(3, 3);
    res.grid_line_mask = dilate_binary(res.grid_line_mask.view(), k3.view(), 1);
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

    std::vector<PreparedFlatTile> prep;
    prep.reserve(tiles.size());
    for (const auto& t : tiles) {
        prep.push_back(prepare_flat_tile(t, cfg));
    }

    const int tw = prep[0].p1.w;
    const int th = prep[0].p1.h;
    for (const auto& p : prep) {
        if (p.p1.w != tw || p.p1.h != th) {
            return Result<FlatGridStitchOutput>::failure("平面网格拼接失败：瓦片裁剪尺寸不一致");
        }
    }

    if (prep.size() == 1u) {
        FlatGridStitchOutput out{};
        Image pano = prep[0].bgr.clone();
        if (cfg.repair_black_holes) {
            pano = repair_pano_black_holes(pano.view());
            pano = fill_pano_exterior_black_margins(pano.view());
        }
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

    // 按 grid_row 分组，每行内部按 grid_col 升序排列（同格重复抓拍保留最新一帧）。
    std::map<int, std::map<int, int>> row_col_map;
    for (std::size_t i = 0; i < prep.size(); ++i) {
        row_col_map[prep[i].grid_row][prep[i].grid_col] = static_cast<int>(i);
    }

    // =========================================================================
    // Phase 1：真·行优先水平配准（4x -> 2x -> 1x 金字塔，保留靠边界截断的小步幅，不误杀）。
    // =========================================================================
    struct HEdgeInfo {
        int ia = 0;
        int ib = 0;
        double dx = 0.0;
        double dy = 0.0;
        double ncc = 0.0;
        bool bidir_ok = false;
        bool valid = false;
    };
    std::map<std::pair<int, int>, HEdgeInfo> h_edges;
    std::vector<double> h_dxs_hi, h_dxs_all;

    for (const auto& [r, cols] : row_col_map) {
        std::vector<int> idxs;
        idxs.reserve(cols.size());
        for (const auto& [c, idx] : cols) idxs.push_back(idx);
        for (std::size_t k = 0; k + 1 < idxs.size(); ++k) {
            const int ia = idxs[k];
            const int ib = idxs[k + 1];
            double dx = 0.0, dy = 0.0, ncc = 0.0;
            bool bidir_ok = false;
            if (match_horizontal_pair(prep[static_cast<std::size_t>(ia)],
                                      prep[static_cast<std::size_t>(ib)],
                                      cfg.max_perp_drift_px,
                                      cfg.min_pair_ncc,
                                      dx, dy, ncc, bidir_ok)) {
                h_edges[{ia, ib}] = {ia, ib, dx, dy, ncc, bidir_ok, true};
                if (dx > 20.0) {
                    h_dxs_all.push_back(dx);
                    if (bidir_ok && ncc >= 0.48) h_dxs_hi.push_back(dx);
                }
            }
        }
    }
    const double med_dx = median_double(h_dxs_hi.size() >= 2u ? h_dxs_hi : h_dxs_all, tw * 0.52);

    // 过滤低置信的异常大/小水平步幅（但保留高置信双向一致的边界截断小步幅 dx ∈ [-4, med_dx]）。
    for (auto it = h_edges.begin(); it != h_edges.end();) {
        const auto& e = it->second;
        const bool too_big = e.dx > std::min(static_cast<double>(tw - 16), med_dx * 1.45 + 40.0);
        const bool small_unreliable = (e.dx < med_dx * 0.65 - 30.0) && !(e.bidir_ok && e.ncc >= 0.44);
        if (too_big || small_unreliable) {
            it = h_edges.erase(it);
        } else {
            ++it;
        }
    }

    // 组装每一行的全宽特征条带 RowStrip。
    std::vector<RowStrip> strips;
    strips.reserve(row_col_map.size());
    for (const auto& [r, cols] : row_col_map) {
        std::vector<int> idxs;
        idxs.reserve(cols.size());
        for (const auto& [c, idx] : cols) idxs.push_back(idx);
        std::vector<Vec2d> lpos(idxs.size(), {0.0, 0.0});
        for (std::size_t k = 0; k + 1 < idxs.size(); ++k) {
            const auto it = h_edges.find({idxs[k], idxs[k + 1]});
            if (it != h_edges.end()) {
                lpos[k + 1].x = lpos[k].x + it->second.dx;
                lpos[k + 1].y = lpos[k].y + it->second.dy;
            } else {
                lpos[k + 1].x = lpos[k].x + med_dx;
                lpos[k + 1].y = lpos[k].y;
            }
        }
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
    // Phase 3：基于初始全局位姿，对所有实际重叠的跨行瓦片对做 ±16px 局部精修 + 全局 Huber IRLS 束平差。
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
                edges.push_back({ia, ib, e.dx, e.dy, std::max(0.25, e.ncc * e.ncc), e.ncc, false, true});
                ncc_sum += e.ncc;
                min_ncc = std::min(min_ncc, e.ncc);
                ++ncc_cnt;
            } else {
                edges.push_back({ia, ib, med_dx, 0.0, 0.04, 0.0, true, true});
            }
        }
    }

    // 3b. 跨行实际重叠瓦片局部精修 + 整行条带锚定边
    for (std::size_t r = 0; r + 1 < strips.size(); ++r) {
        const auto& sa = strips[r];
        const auto& sb = strips[r + 1];
        int cross_ok_cnt = 0;
        int best_anchor_i = sa.tile_indices[0];
        int best_anchor_j = sb.tile_indices[0];
        double best_ov_area = -1.0;

        for (int ia : sa.tile_indices) {
            for (int ib : sb.tile_indices) {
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
                if (refine_overlapping_tile_pair(prep[static_cast<std::size_t>(ia)],
                                                 prep[static_cast<std::size_t>(ib)],
                                                 pdx, pdy,
                                                 std::max(cfg.min_pair_ncc, 0.36),
                                                 rdx, rdy, rncc)) {
                    edges.push_back({ia, ib, rdx, rdy, std::max(0.25, rncc * rncc), rncc, false, false});
                    ncc_sum += rncc;
                    min_ncc = std::min(min_ncc, rncc);
                    ++ncc_cnt;
                    ++cross_ok_cnt;
                }
            }
        }

        // 无论跨行单瓦片精修数量多少，均保留一条整行条带级软锚定边确保行间连通性。
        const double adx = pos_init[static_cast<std::size_t>(best_anchor_j)].x -
                           pos_init[static_cast<std::size_t>(best_anchor_i)].x;
        const double ady = pos_init[static_cast<std::size_t>(best_anchor_j)].y -
                           pos_init[static_cast<std::size_t>(best_anchor_i)].y;
        if (strip_pairs[r].ok) {
            const double aw = (cross_ok_cnt == 0)
                                  ? std::max(0.35, strip_pairs[r].ncc * strip_pairs[r].ncc)
                                  : 0.15;
            edges.push_back({best_anchor_i, best_anchor_j, adx, ady, aw, strip_pairs[r].ncc, false, false});
            if (cross_ok_cnt == 0) {
                ncc_sum += strip_pairs[r].ncc;
                min_ncc = std::min(min_ncc, strip_pairs[r].ncc);
                ++ncc_cnt;
            }
        } else if (cross_ok_cnt == 0) {
            edges.push_back({best_anchor_i, best_anchor_j, adx, ady, 0.04, 0.0, true, false});
        }
    }

    if (ncc_cnt == 0) {
        return Result<FlatGridStitchOutput>::failure("平面网格拼接失败：行优先配准后无可靠纹理匹配");
    }

    // 全局 2D 平移束平差（5 轮 Huber IRLS + 第 3 轮后硬剔除残差 > 10px 的离群匹配边，锚定瓦片 0 在原点）。
    std::vector<Vec2d> pos = pos_init;
    std::vector<double> huber_w(edges.size(), 1.0);
    constexpr double kHuberDelta = 3.5;

    for (int iter = 0; iter < 5; ++iter) {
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
            if (iter >= 2 && err > 10.0) {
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

    // 中心优先 Voronoi + 窄接缝平滑羽化融合：
    // 每个像素优先取距瓦片中心最近（透视畸变最小）的干净像素，仅在距 Voronoi 中线 ±0.08 归一化距离的窄带内平滑过渡，
    // 彻底消除 3D 视差重影，同时自动抹除 player_mask 与动态浮动名牌/箭头 dyn_mask 噪声。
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
    for (int y = 0; y < canvas_h; ++y) {
        std::uint8_t* drow = pano.row(y);
        const std::size_t roff = static_cast<std::size_t>(y) * static_cast<std::size_t>(canvas_w);
        for (int x = 0; x < canvas_w; ++x) {
            const std::size_t idx = roff + static_cast<std::size_t>(x);
            const float w = acc_w[idx];
            if (w > 1e-6f) {
                const float inv = 1.0f / w;
                drow[x * 3 + 0] = static_cast<std::uint8_t>(std::clamp(std::lround(acc_b[idx] * inv), 0L, 255L));
                drow[x * 3 + 1] = static_cast<std::uint8_t>(std::clamp(std::lround(acc_g[idx] * inv), 0L, 255L));
                drow[x * 3 + 2] = static_cast<std::uint8_t>(std::clamp(std::lround(acc_r[idx] * inv), 0L, 255L));
            }
        }
    }

    if (cfg.repair_black_holes) {
        pano = repair_pano_black_holes(pano.view());
        pano = fill_pano_exterior_black_margins(pano.view());
    }

    FlatGridStitchOutput out{};
    if (cfg.rectify_chunk_grid) {
        out.chunk_grid = rectify_pano_by_chunk_grid(pano.view(), cfg.default_tile_size_px);
        pano = std::move(out.chunk_grid.rectified_bgr);
        if (std::abs(out.chunk_grid.scale_y - 1.0) > 1e-3) {
            for (auto& p : pos) p.y *= out.chunk_grid.scale_y;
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
