// 平面网格区块拉正子模块：负责 16x16 绿色区域负荷网格周期估计、峰值/轴线检出、分段双线性正方形拉正与绿线掩膜生成。
#include "flat_grid_stitch_internal.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <map>
#include <utility>
#include <vector>

#include "petit/image.hpp"
#include "petit/nav/flat_grid_stitch.hpp"
#include "petit/types.hpp"

namespace petit::nav {

namespace flat_grid_detail {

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

// 对齐 MaaPetit PR #54 flat_map._prominent_peaks：3 点平滑 + 非极大抑制 + 抛物线亚像素峰值提取。
std::vector<std::pair<double, double>> prominent_peaks_1d(const std::vector<double>& profile,
                                                          int min_dist,
                                                          double min_strength) {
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

} // namespace flat_grid_detail

using namespace flat_grid_detail;

namespace {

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

} // namespace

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
    // 拉正后的 16x16 绿色网格线宽仅约 1.5~2px；将屏蔽带收紧至 <=3.5px，避免削掉贴线生长的真实树冠边缘。
    const double band_tol = std::max(2.0, std::min(3.5, T * 0.014));

    auto near_periodic_line = [&](double coord, double phase) -> bool {
        if (T <= 1.0) return false;
        double d = std::fmod(coord - phase, T);
        if (d < 0.0) d += T;
        return (d <= band_tol) || ((T - d) <= band_tol);
    };

    auto is_dense_canopy_interior = [&](int cx, int cy) -> bool {
        // 细绿网格线宽仅约 1.5~2px；若沿 ±5px 的对角四点均为高绿度且亮度非荧光白线，
        // 说明该像素位于真实 2D 实体树冠内部（即便贴线生长或跨十字交点），不应被网格线掩膜挖除。
        const int rc = rectified_bgr.channels();
        static constexpr int kDiag[4][2] = {{-5, -5}, {5, -5}, {-5, 5}, {5, 5}};
        int hits = 0;
        for (const auto& d : kDiag) {
            const int px = cx + d[0];
            const int py = cy + d[1];
            if (px < 0 || py < 0 || px >= dst_w || py >= dst_h) continue;
            const std::uint8_t* p =
                rectified_bgr.row(py) + static_cast<std::size_t>(px) * static_cast<std::size_t>(rc);
            const int b = static_cast<int>(p[0]);
            const int g = static_cast<int>(p[1]);
            const int r = static_cast<int>(p[2]);
            if (g > b + 20 && g > r + 14 && g >= 55 && g <= 215) {
                ++hits;
            }
        }
        return hits >= 3;
    };

    for (int y = 0; y < dst_h; ++y) {
        const bool on_row_grid = near_periodic_line(static_cast<double>(y), phase_y_px);
        std::uint8_t* mrow = mask.row(y);
        const std::size_t roff = static_cast<std::size_t>(y) * static_cast<std::size_t>(dst_w);
        for (int x = 0; x < dst_w; ++x) {
            const std::size_t idx = roff + static_cast<std::size_t>(x);
            const bool on_col_grid = near_periodic_line(static_cast<double>(x), phase_x_px);
            // 严格仅屏蔽位于 16x16 周期网格带内的细绿线响应，并跳过实体 2D 树冠内部像素。
            if ((on_row_grid || on_col_grid) && rect_sig[idx] > 8.5f &&
                !is_dense_canopy_interior(x, y)) {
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

} // namespace petit::nav
