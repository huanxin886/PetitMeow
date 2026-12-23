// BPP 全景色彩空间与区块晶格拉正原语：地形包围盒提取、HSV/CIE-Lab 像素分类、
// 分位数与二维高斯模糊、16x16 绿色区块网格峰值拟合与分段正方形重采样。
#include "bpp_map_rebuild_internal.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <map>
#include <utility>
#include <vector>

#include "petit/nav/bpp_map_tuning_profile.hpp"

namespace petit::nav::bpp {

namespace {

using namespace detail;

std::vector<std::pair<double, double>> detect_prominent_peaks(const std::vector<float>& profile,
                                                              int min_dist,
                                                              float min_strength = 0.035f,
                                                              float rel_thr = 0.24f) {
    const int n = static_cast<int>(profile.size());
    if (n < 3) return {};
    std::vector<float> smooth(static_cast<std::size_t>(n), 0.0f);
    smooth[0] = 0.8f * profile[0] + 0.2f * profile[1];
    for (int i = 1; i + 1 < n; ++i) {
        smooth[static_cast<std::size_t>(i)] =
            0.2f * profile[static_cast<std::size_t>(i - 1)] +
            0.6f * profile[static_cast<std::size_t>(i)] +
            0.2f * profile[static_cast<std::size_t>(i + 1)];
    }
    smooth[static_cast<std::size_t>(n - 1)] =
        0.2f * profile[static_cast<std::size_t>(n - 2)] +
        0.8f * profile[static_cast<std::size_t>(n - 1)];

    const float max_val = *std::max_element(smooth.begin(), smooth.end());
    if (max_val < min_strength) return {};
    const float thr = std::max(min_strength, max_val * rel_thr);
    std::vector<float> work = smooth;
    std::vector<std::pair<double, double>> peaks;
    const int sup = std::max(2, min_dist);
    while (true) {
        const auto it = std::max_element(work.begin(), work.end());
        const float val = *it;
        if (val < thr) break;
        const int idx = static_cast<int>(it - work.begin());
        double pos = static_cast<double>(idx);
        if (idx > 0 && idx + 1 < n) {
            const double lv = smooth[static_cast<std::size_t>(idx - 1)];
            const double cv = smooth[static_cast<std::size_t>(idx)];
            const double rv = smooth[static_cast<std::size_t>(idx + 1)];
            const double denom = lv + rv - 2.0 * cv;
            if (denom < -1e-9) {
                pos += 0.5 * (lv - rv) / denom;
            }
        }
        peaks.emplace_back(pos, static_cast<double>(val));
        const int lo = std::max(0, idx - sup);
        const int hi = std::min(n, idx + sup + 1);
        std::fill(work.begin() + lo, work.begin() + hi, 0.0f);
    }
    std::sort(peaks.begin(), peaks.end(),
              [](const auto& a, const auto& b) { return a.first < b.first; });
    return peaks;
}

std::vector<float> build_piecewise_axis_map(const std::vector<double>& lines, int chunk_px) {
    const int chunks = static_cast<int>(lines.size()) - 1;
    if (chunks <= 0 || chunk_px <= 0) return {};
    const int out_len = chunks * chunk_px;
    std::vector<float> map(static_cast<std::size_t>(out_len), 0.0f);
    for (int i = 0; i < out_len; ++i) {
        const int idx = std::clamp(i / chunk_px, 0, chunks - 1);
        const double frac = (static_cast<double>(i - idx * chunk_px) + 0.5) / static_cast<double>(chunk_px);
        map[static_cast<std::size_t>(i)] =
            static_cast<float>(lines[static_cast<std::size_t>(idx)] +
                               frac * (lines[static_cast<std::size_t>(idx + 1)] -
                                       lines[static_cast<std::size_t>(idx)]) -
                               0.5);
    }
    return map;
}

inline float cubic_weight(float x) noexcept {
    const float ax = std::abs(x);
    constexpr float a = -0.75f;
    if (ax <= 1.0f) {
        return ((a + 2.0f) * ax - (a + 3.0f)) * ax * ax + 1.0f;
    }
    if (ax < 2.0f) {
        return (((ax - 5.0f) * ax + 8.0f) * ax - 4.0f) * a;
    }
    return 0.0f;
}

} // namespace

namespace detail {

// --------------------------- pano/grid mapping ---------------------------

Rect terrain_land_bbox(const TerrainModel& model) {
    int x0 = model.cols, y0 = model.rows, x1 = -1, y1 = -1;
    for (int r = 0; r < model.rows; ++r) {
        for (int c = 0; c < model.cols; ++c) {
            const int cls = model.at(c, r);
            if (cls < static_cast<int>(TerrainClass::Sand) ||
                cls > static_cast<int>(TerrainClass::CliffWall)) {
                continue;
            }
            x0 = std::min(x0, c);
            y0 = std::min(y0, r);
            x1 = std::max(x1, c + 1);
            y1 = std::max(y1, r + 1);
        }
    }
    if (x1 <= x0 || y1 <= y0) return {};
    return {x0, y0, x1 - x0, y1 - y0};
}

Rect terrain_non_deep_bbox(const TerrainModel& model) {
    int x0 = model.cols, y0 = model.rows, x1 = -1, y1 = -1;
    for (int r = 0; r < model.rows; ++r) {
        for (int c = 0; c < model.cols; ++c) {
            const int cls = model.at(c, r);
            if (cls < static_cast<int>(TerrainClass::ShallowWater) ||
                cls > static_cast<int>(TerrainClass::Obstacle)) {
                continue;
            }
            x0 = std::min(x0, c);
            y0 = std::min(y0, r);
            x1 = std::max(x1, c + 1);
            y1 = std::max(y1, r + 1);
        }
    }
    if (x1 <= x0 || y1 <= y0) return {};
    return {x0, y0, x1 - x0, y1 - y0};
}

void bgr_to_hsv_u8(std::uint8_t b, std::uint8_t g, std::uint8_t r,
                   int& h, int& s, int& v) {
    const int max_c = std::max({b, g, r});
    const int min_c = std::min({b, g, r});
    v = max_c;
    const int delta = max_c - min_c;
    s = (max_c <= 0) ? 0 : (delta * 255 / max_c);
    if (delta <= 0) {
        h = 0;
        return;
    }
    double hue = 0.0;
    if (max_c == r) {
        hue = 60.0 * static_cast<double>(g - b) / static_cast<double>(delta);
    } else if (max_c == g) {
        hue = 60.0 * (2.0 + static_cast<double>(b - r) / static_cast<double>(delta));
    } else {
        hue = 60.0 * (4.0 + static_cast<double>(r - g) / static_cast<double>(delta));
    }
    if (hue < 0.0) hue += 360.0;
    h = static_cast<int>(hue / 2.0);
}

// M 大地图三类地物精确区分：
// - DeepOcean (外海深水): H∈[95,134], S>=45, V>=22 且 B>=G-2, B>R+18
// - ShallowWater / SeaCatchingArea (赶海翡翠青绿浅滩水): H∈[72,97], S>=52, V>=95 且 B>=R+16（干草坪 R>B, 沙滩 H<45）
// - DryLand (沙滩/草坪/广场/山崖): 其余非纯黑像素 (max>10)
bool is_deep_ocean_bgr_hsv(std::uint8_t b,
                           std::uint8_t g,
                           std::uint8_t r,
                           int h,
                           int s,
                           int v,
                           const BppDeepOceanProfile& cfg) noexcept {
    return h >= cfg.h_min && h <= cfg.h_max && s >= cfg.s_min && v >= cfg.v_min &&
           static_cast<int>(b) >= static_cast<int>(g) + cfg.b_minus_g_min &&
           static_cast<int>(b) > static_cast<int>(r) + cfg.b_minus_r_gt;
}

bool is_shallow_water_bgr_hsv(std::uint8_t b,
                              std::uint8_t /*g*/,
                              std::uint8_t r,
                              int h,
                              int s,
                              int v,
                              const BppShallowWaterProfile& cfg) noexcept {
    return h >= cfg.h_min && h <= cfg.h_max && s >= cfg.s_min && v >= cfg.v_min &&
           static_cast<int>(b) >= static_cast<int>(r) + cfg.b_minus_r_min;
}

// OpenCV 8-bit CIE-Lab 转换（D65 sRGB -> L∈[0,255], a∈[0,255], b∈[0,255]）。
void bgr_to_lab_u8_cv(std::uint8_t bb, std::uint8_t gg, std::uint8_t rr,
                      float& out_l, float& out_a, float& out_b) noexcept {
    auto srgb_lin = [](std::uint8_t c) -> float {
        const float u = static_cast<float>(c) * (1.0f / 255.0f);
        return (u <= 0.04045f) ? (u / 12.92f) : std::pow((u + 0.055f) / 1.055f, 2.4f);
    };
    const float r = srgb_lin(rr);
    const float g = srgb_lin(gg);
    const float b = srgb_lin(bb);
    const float x = (0.412453f * r + 0.357580f * g + 0.180423f * b) / 0.950456f;
    const float y = (0.212671f * r + 0.715160f * g + 0.072169f * b);
    const float z = (0.019334f * r + 0.119193f * g + 0.950227f * b) / 1.088754f;
    auto f_lab = [](float t) -> float {
        return (t > 0.008856f) ? std::cbrt(t) : (7.787f * t + 16.0f / 116.0f);
    };
    const float fx = f_lab(x);
    const float fy = f_lab(y);
    const float fz = f_lab(z);
    const float L = (y > 0.008856f) ? (116.0f * fy - 16.0f) : (903.3f * y);
    const float A = 500.0f * (fx - fy);
    const float B = 200.0f * (fy - fz);
    out_l = std::clamp(L * 2.55f, 0.0f, 255.0f);
    out_a = std::clamp(A + 128.0f, 0.0f, 255.0f);
    out_b = std::clamp(B + 128.0f, 0.0f, 255.0f);
}

float percentile_vec(std::vector<float> vals, double q) {
    if (vals.empty()) return 0.0f;
    if (vals.size() == 1u) return vals[0];
    const double cq = std::clamp(q, 0.0, 100.0);
    const double pos = (cq / 100.0) * static_cast<double>(vals.size() - 1u);
    const std::size_t lo = static_cast<std::size_t>(std::floor(pos));
    const std::size_t hi = static_cast<std::size_t>(std::ceil(pos));
    std::nth_element(vals.begin(), vals.begin() + static_cast<std::ptrdiff_t>(lo), vals.end());
    const float vlo = vals[lo];
    if (hi == lo) return vlo;
    const float vhi = *std::min_element(vals.begin() + static_cast<std::ptrdiff_t>(lo + 1u), vals.end());
    return static_cast<float>(vlo + (pos - static_cast<double>(lo)) * (vhi - vlo));
}

std::vector<float> gaussian_blur_2d_f32(const std::vector<float>& src, int w, int h, double sigma) {
    const int rad = std::clamp(static_cast<int>(std::ceil(sigma * 3.0)), 1, 40);
    std::vector<float> k(static_cast<std::size_t>(2 * rad + 1));
    double ksum = 0.0;
    for (int i = -rad; i <= rad; ++i) {
        const double wt = std::exp(-0.5 * static_cast<double>(i * i) / (sigma * sigma));
        k[static_cast<std::size_t>(i + rad)] = static_cast<float>(wt);
        ksum += wt;
    }
    for (float& v : k) v = static_cast<float>(v / std::max(1e-12, ksum));

    std::vector<float> tmp(src.size(), 0.0f);
    for (int y = 0; y < h; ++y) {
        const float* srow = src.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(w);
        float* drow = tmp.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(w);
        for (int x = 0; x < w; ++x) {
            float acc = 0.0f;
            for (int i = -rad; i <= rad; ++i) {
                const int sx = std::clamp(x + i, 0, w - 1);
                acc += srow[sx] * k[static_cast<std::size_t>(i + rad)];
            }
            drow[x] = acc;
        }
    }
    std::vector<float> dst(src.size(), 0.0f);
    for (int y = 0; y < h; ++y) {
        float* drow = dst.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(w);
        for (int x = 0; x < w; ++x) {
            float acc = 0.0f;
            for (int i = -rad; i <= rad; ++i) {
                const int sy = std::clamp(y + i, 0, h - 1);
                acc += tmp[static_cast<std::size_t>(sy) * static_cast<std::size_t>(w) +
                           static_cast<std::size_t>(x)] *
                       k[static_cast<std::size_t>(i + rad)];
            }
            drow[x] = acc;
        }
    }
    return dst;
}

AxisLatticeFit fit_axis_lattice(const std::vector<float>& profile,
                                double period_min,
                                double period_max,
                                const BppChunkLatticeProfile& cl) {
    AxisLatticeFit out{};
    const auto peaks = detect_prominent_peaks(
        profile,
        std::max(2, static_cast<int>(std::lround(period_min * 0.72))),
        cl.peak_min_strength,
        cl.peak_rel_thr);
    if (peaks.size() < 3u) return out;
    std::vector<float> valid_diffs;
    for (std::size_t i = 1; i < peaks.size(); ++i) {
        const double d = peaks[i].first - peaks[i - 1u].first;
        if (d >= period_min && d <= period_max) valid_diffs.push_back(static_cast<float>(d));
    }
    if (valid_diffs.empty()) return out;
    const double period = static_cast<double>(percentile_vec(valid_diffs, 50.0));
    double anchor = peaks.front().first;
    double anchor_val = -1.0;
    for (const auto& [p, v] : peaks) {
        if (v > anchor_val) {
            anchor_val = v;
            anchor = p;
        }
    }
    for (const auto& [pos, val] : peaks) {
        const int k = static_cast<int>(std::lround((pos - anchor) / period));
        if (std::abs((pos - anchor) - static_cast<double>(k) * period) <= period * cl.lattice_phase_tol_ratio) {
            const auto it = out.indexed.find(k);
            if (it == out.indexed.end() || val > it->second.second) {
                out.indexed[k] = {pos, val};
            }
        }
    }
    if (out.indexed.size() < 3u) return out;

    double sum_k = 0.0, sum_p = 0.0;
    for (const auto& [k, pv] : out.indexed) {
        sum_k += static_cast<double>(k);
        sum_p += pv.first;
    }
    const double inv_n = 1.0 / static_cast<double>(out.indexed.size());
    const double mean_k = sum_k * inv_n;
    const double mean_p = sum_p * inv_n;
    double num = 0.0, den = 0.0;
    for (const auto& [k, pv] : out.indexed) {
        const double dk = static_cast<double>(k) - mean_k;
        num += dk * (pv.first - mean_p);
        den += dk * dk;
    }
    if (den <= 1e-9) return out;
    out.slope = num / den;
    out.intercept = mean_p - out.slope * mean_k;
    if (out.slope < period_min * 0.8 || out.slope > period_max * 1.2) return out;
    out.ok = true;
    return out;
}

std::vector<double> materialize_lattice_lines(const AxisLatticeFit& fit,
                                              int k_start,
                                              int k_end) {
    std::vector<double> lines;
    if (k_end < k_start) return lines;
    lines.reserve(static_cast<std::size_t>(k_end - k_start + 1));
    for (int k = k_start; k <= k_end; ++k) {
        const double pred = fit.slope * static_cast<double>(k) + fit.intercept;
        const auto it = fit.indexed.find(k);
        if (it != fit.indexed.end() && std::abs(it->second.first - pred) <= fit.slope * 0.08) {
            lines.push_back(it->second.first);
        } else {
            lines.push_back(pred);
        }
    }
    return lines;
}

std::vector<double> detect_axis_lines_with_margin(const AxisLatticeFit& fit,
                                                  int axis_len,
                                                  double margin_lo,
                                                  double margin_hi) {
    if (!fit.ok || fit.slope <= 1.0 || axis_len <= 2) return {};
    const int k_min = static_cast<int>(std::floor((0.0 - fit.intercept) / fit.slope));
    const int k_max = static_cast<int>(std::ceil((static_cast<double>(axis_len - 1) - fit.intercept) / fit.slope));
    std::vector<double> lines;
    std::vector<int> chosen_ks;
    for (int k = k_min; k <= k_max; ++k) {
        const double pred = fit.slope * static_cast<double>(k) + fit.intercept;
        if (pred < -fit.slope * (1.0 - margin_lo) ||
            pred > static_cast<double>(axis_len - 1) + fit.slope * (1.0 - margin_hi)) {
            continue;
        }
        const auto it = fit.indexed.find(k);
        if (it != fit.indexed.end() && std::abs(it->second.first - pred) <= fit.slope * 0.08) {
            lines.push_back(it->second.first);
        } else {
            lines.push_back(pred);
        }
        chosen_ks.push_back(k);
    }
    if (margin_hi < margin_lo && lines.size() == 15u && fit.indexed.size() == 13u &&
        fit.indexed.find(chosen_ks.front()) == fit.indexed.end() &&
        fit.indexed.find(chosen_ks.back()) == fit.indexed.end()) {
        lines.erase(lines.begin());
    }
    return lines;
}

void rectify_to_square_chunks_impl(const ImageView& src_bgr,
                                   const ImageView& src_valid_mask,
                                   const std::vector<double>& x_lines,
                                   const std::vector<double>& y_lines,
                                   int cell_px,
                                   bool use_cubic,
                                   const BppEdgeSeaSampleProfile& edge_sea_cfg,
                                   Image& out_bgr,
                                   Image& out_valid) {
    const int chunk_px = 16 * std::max(1, cell_px);
    const std::vector<float> map_x = build_piecewise_axis_map(x_lines, chunk_px);
    const std::vector<float> map_y = build_piecewise_axis_map(y_lines, chunk_px);
    const int out_w = static_cast<int>(map_x.size());
    const int out_h = static_cast<int>(map_y.size());
    const int sw = src_bgr.width();
    const int sh = src_bgr.height();
    out_bgr = Image(out_w, out_h, PixelFormat::BGR24, 0);
    out_valid = Image(out_w, out_h, PixelFormat::Gray8, 0);
    if (out_w <= 0 || out_h <= 0 || sw <= 0 || sh <= 0) return;

    const bool has_vm = (!src_valid_mask.empty() && src_valid_mask.width() == sw &&
                         src_valid_mask.height() == sh);
    bool any_oob = false;
    bool any_in = false;

    for (int dy = 0; dy < out_h; ++dy) {
        const float sy = map_y[static_cast<std::size_t>(dy)];
        const int ny = static_cast<int>(std::lround(sy));
        const bool in_y = (sy >= 0.0f && sy <= static_cast<float>(sh - 1));
        std::uint8_t* drow = out_bgr.row(dy);
        std::uint8_t* vrow = out_valid.row(dy);

        if (use_cubic) {
            const int iy = static_cast<int>(std::floor(sy));
            const float fy = sy - static_cast<float>(iy);
            const float wy[4] = {cubic_weight(fy + 1.0f), cubic_weight(fy),
                                 cubic_weight(1.0f - fy), cubic_weight(2.0f - fy)};
            const std::uint8_t* srows[4] = {
                src_bgr.row(std::clamp(iy - 1, 0, sh - 1)),
                src_bgr.row(std::clamp(iy, 0, sh - 1)),
                src_bgr.row(std::clamp(iy + 1, 0, sh - 1)),
                src_bgr.row(std::clamp(iy + 2, 0, sh - 1)),
            };
            for (int dx = 0; dx < out_w; ++dx) {
                const float sx = map_x[static_cast<std::size_t>(dx)];
                const int ix = static_cast<int>(std::floor(sx));
                const float fx = sx - static_cast<float>(ix);
                const float wx[4] = {cubic_weight(fx + 1.0f), cubic_weight(fx),
                                     cubic_weight(1.0f - fx), cubic_weight(2.0f - fx)};
                const int xs[4] = {
                    std::clamp(ix - 1, 0, sw - 1) * 3,
                    std::clamp(ix, 0, sw - 1) * 3,
                    std::clamp(ix + 1, 0, sw - 1) * 3,
                    std::clamp(ix + 2, 0, sw - 1) * 3,
                };
                float b = 0.0f, g = 0.0f, r = 0.0f;
                for (int ky = 0; ky < 4; ++ky) {
                    const std::uint8_t* sr = srows[ky];
                    float rb = 0.0f, rg = 0.0f, rr = 0.0f;
                    for (int kx = 0; kx < 4; ++kx) {
                        const std::uint8_t* p = sr + xs[kx];
                        rb += wx[kx] * static_cast<float>(p[0]);
                        rg += wx[kx] * static_cast<float>(p[1]);
                        rr += wx[kx] * static_cast<float>(p[2]);
                    }
                    b += wy[ky] * rb;
                    g += wy[ky] * rg;
                    r += wy[ky] * rr;
                }
                drow[dx * 3 + 0] = static_cast<std::uint8_t>(std::clamp(std::lround(b), 0L, 255L));
                drow[dx * 3 + 1] = static_cast<std::uint8_t>(std::clamp(std::lround(g), 0L, 255L));
                drow[dx * 3 + 2] = static_cast<std::uint8_t>(std::clamp(std::lround(r), 0L, 255L));

                const int nx = static_cast<int>(std::lround(sx));
                const bool in_b = in_y && sx >= 0.0f && sx <= static_cast<float>(sw - 1) &&
                                  (!has_vm || (nx >= 0 && nx < sw && ny >= 0 && ny < sh &&
                                               src_valid_mask.row(ny)[nx] > 0));
                if (in_b) {
                    vrow[dx] = 255u;
                    any_in = true;
                } else {
                    vrow[dx] = 0u;
                    any_oob = true;
                }
            }
        } else {
            const float cy = std::clamp(sy, 0.0f, static_cast<float>(sh - 1));
            const int y0 = std::clamp(static_cast<int>(std::floor(cy)), 0, sh - 1);
            const int y1 = std::min(sh - 1, y0 + 1);
            const float wy = cy - static_cast<float>(y0);
            const std::uint8_t* r0 = src_bgr.row(y0);
            const std::uint8_t* r1 = src_bgr.row(y1);
            for (int dx = 0; dx < out_w; ++dx) {
                const float sx = map_x[static_cast<std::size_t>(dx)];
                const float cx = std::clamp(sx, 0.0f, static_cast<float>(sw - 1));
                const int x0 = std::clamp(static_cast<int>(std::floor(cx)), 0, sw - 1);
                const int x1 = std::min(sw - 1, x0 + 1);
                const float wx = cx - static_cast<float>(x0);
                const std::uint8_t* p00 = r0 + x0 * 3;
                const std::uint8_t* p01 = r0 + x1 * 3;
                const std::uint8_t* p10 = r1 + x0 * 3;
                const std::uint8_t* p11 = r1 + x1 * 3;
                for (int c = 0; c < 3; ++c) {
                    const float v0 = (1.0f - wx) * p00[c] + wx * p01[c];
                    const float v1 = (1.0f - wx) * p10[c] + wx * p11[c];
                    drow[dx * 3 + c] = static_cast<std::uint8_t>(
                        std::clamp(std::lround((1.0f - wy) * v0 + wy * v1), 0L, 255L));
                }
                const int nx = static_cast<int>(std::lround(sx));
                const bool in_b = in_y && sx >= 0.0f && sx <= static_cast<float>(sw - 1) &&
                                  (!has_vm || (nx >= 0 && nx < sw && ny >= 0 && ny < sh &&
                                               src_valid_mask.row(ny)[nx] > 0));
                if (in_b) {
                    vrow[dx] = 255u;
                    any_in = true;
                } else {
                    vrow[dx] = 0u;
                    any_oob = true;
                }
            }
        }
    }

    // 相机物理止点外侧（东海/北海越界边缘）：二维模糊 + 边缘海面中位色距离平滑过渡，消除 BORDER_REPLICATE 一维条形码纹且无黑晕。
    if (any_oob && any_in && use_cubic) {
        std::vector<float> sea_b, sea_g, sea_r, all_b, all_g, all_r;
        for (int y = 0; y < out_h; y += 2) {
            const std::uint8_t* vrow = out_valid.row(y);
            const std::uint8_t* brow = out_bgr.row(y);
            for (int x = 0; x < out_w; x += 2) {
                if (vrow[x] == 0) continue;
                bool near_oob = false;
                for (int dy = -4; dy <= 4 && !near_oob; dy += 4) {
                    const int ny = std::clamp(y + dy, 0, out_h - 1);
                    for (int dx = -4; dx <= 4; dx += 4) {
                        const int nx = std::clamp(x + dx, 0, out_w - 1);
                        if (out_valid.row(ny)[nx] == 0) {
                            near_oob = true;
                            break;
                        }
                    }
                }
                if (!near_oob) continue;
                const std::uint8_t pb = brow[x * 3 + 0];
                const std::uint8_t pg = brow[x * 3 + 1];
                const std::uint8_t pr = brow[x * 3 + 2];
                all_b.push_back(pb);
                all_g.push_back(pg);
                all_r.push_back(pr);
                int hh = 0, ss = 0, vv = 0;
                bgr_to_hsv_u8(pb, pg, pr, hh, ss, vv);
                if (hh >= edge_sea_cfg.h_min && hh <= edge_sea_cfg.h_max && ss >= edge_sea_cfg.s_min) {
                    sea_b.push_back(pb);
                    sea_g.push_back(pg);
                    sea_r.push_back(pr);
                }
            }
        }
        float ref_b = 120.0f, ref_g = 130.0f, ref_r = 88.0f;
        if (sea_b.size() >= 16u) {
            ref_b = percentile_vec(sea_b, 50.0);
            ref_g = percentile_vec(sea_g, 50.0);
            ref_r = percentile_vec(sea_r, 50.0);
        } else if (all_b.size() >= 3u) {
            ref_b = percentile_vec(all_b, 50.0);
            ref_g = percentile_vec(all_g, 50.0);
            ref_r = percentile_vec(all_r, 50.0);
        }

        const int ds = (std::min(out_w, out_h) >= 256) ? 4 : 1;
        const int sm_w = std::max(8, out_w / ds);
        const int sm_h = std::max(8, out_h / ds);
        Image sm = resize(out_bgr.view(), sm_w, sm_h, InterpMode::Bilinear);
        std::vector<float> ch_b(static_cast<std::size_t>(sm_w * sm_h));
        std::vector<float> ch_g(static_cast<std::size_t>(sm_w * sm_h));
        std::vector<float> ch_r(static_cast<std::size_t>(sm_w * sm_h));
        for (int y = 0; y < sm_h; ++y) {
            const std::uint8_t* rptr = sm.row(y);
            for (int x = 0; x < sm_w; ++x) {
                const auto idx = static_cast<std::size_t>(y * sm_w + x);
                ch_b[idx] = rptr[x * 3 + 0];
                ch_g[idx] = rptr[x * 3 + 1];
                ch_r[idx] = rptr[x * 3 + 2];
            }
        }
        const double sigma = std::max(1.2, std::max(4.0, static_cast<double>(cell_px) * 0.85) / ds);
        ch_b = gaussian_blur_2d_f32(ch_b, sm_w, sm_h, sigma);
        ch_g = gaussian_blur_2d_f32(ch_g, sm_w, sm_h, sigma);
        ch_r = gaussian_blur_2d_f32(ch_r, sm_w, sm_h, sigma);
        for (int y = 0; y < sm_h; ++y) {
            std::uint8_t* rptr = sm.row(y);
            for (int x = 0; x < sm_w; ++x) {
                const auto idx = static_cast<std::size_t>(y * sm_w + x);
                rptr[x * 3 + 0] = static_cast<std::uint8_t>(std::clamp(std::lround(ch_b[idx]), 0L, 255L));
                rptr[x * 3 + 1] = static_cast<std::uint8_t>(std::clamp(std::lround(ch_g[idx]), 0L, 255L));
                rptr[x * 3 + 2] = static_cast<std::uint8_t>(std::clamp(std::lround(ch_r[idx]), 0L, 255L));
            }
        }
        const Image blurred = (ds > 1) ? resize(sm.view(), out_w, out_h, InterpMode::Bilinear) : std::move(sm);
        const float inv_dist_scale = 1.0f / std::max(8.0f, static_cast<float>(cell_px) * 1.5f);
        for (int dy = 0; dy < out_h; ++dy) {
            const float sy = map_y[static_cast<std::size_t>(dy)];
            const float dy_oob = std::max({0.0f, -sy, sy - static_cast<float>(sh - 1)});
            const std::uint8_t* vrow = out_valid.row(dy);
            const std::uint8_t* blrow = blurred.row(dy);
            std::uint8_t* drow = out_bgr.row(dy);
            for (int dx = 0; dx < out_w; ++dx) {
                if (vrow[dx] != 0) continue;
                const float sx = map_x[static_cast<std::size_t>(dx)];
                const float dx_oob = std::max({0.0f, -sx, sx - static_cast<float>(sw - 1)});
                const float alpha = std::clamp(std::hypot(dx_oob, dy_oob) * inv_dist_scale, 0.15f, 0.88f);
                drow[dx * 3 + 0] = static_cast<std::uint8_t>(
                    std::clamp(std::lround(blrow[dx * 3 + 0] * (1.0f - alpha) + ref_b * alpha), 0L, 255L));
                drow[dx * 3 + 1] = static_cast<std::uint8_t>(
                    std::clamp(std::lround(blrow[dx * 3 + 1] * (1.0f - alpha) + ref_g * alpha), 0L, 255L));
                drow[dx * 3 + 2] = static_cast<std::uint8_t>(
                    std::clamp(std::lround(blrow[dx * 3 + 2] * (1.0f - alpha) + ref_r * alpha), 0L, 255L));
            }
        }
    }
}

} // namespace detail

} // namespace petit::nav::bpp
