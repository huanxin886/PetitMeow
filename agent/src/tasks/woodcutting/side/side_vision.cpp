#include "side_internal.hpp"
#include "petit/common/vision/color.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <functional>
#include <limits>
#include <random>
#include <set>
#include <utility>
#include <vector>

namespace petit::nav::side_detail {

// 归一化到 1280x720 的 BGR 缓冲（双线性采样）。
Image resize_to_norm_720(const ImageView& src) {
    if (src.empty() || src.channels() != 3) {
        return {};
    }
    if (src.width() == kSideNormW && src.height() == kSideNormH) {
        Image copy(kSideNormW, kSideNormH, 3);
        for (int y = 0; y < kSideNormH; ++y) {
            std::copy_n(src.row(y), static_cast<std::size_t>(kSideNormW) * 3, copy.row(y));
        }
        return copy;
    }
    Image dst(kSideNormW, kSideNormH, 3);
    const double sx = static_cast<double>(src.width()) / static_cast<double>(kSideNormW);
    const double sy = static_cast<double>(src.height()) / static_cast<double>(kSideNormH);
    for (int y = 0; y < kSideNormH; ++y) {
        const double fy = (static_cast<double>(y) + 0.5) * sy - 0.5;
        const int y0 = std::clamp(static_cast<int>(std::floor(fy)), 0, src.height() - 1);
        const int y1 = std::min(src.height() - 1, y0 + 1);
        const double wy = std::clamp(fy - y0, 0.0, 1.0);
        std::uint8_t* drow = dst.row(y);
        const std::uint8_t* r0 = src.row(y0);
        const std::uint8_t* r1 = src.row(y1);
        for (int x = 0; x < kSideNormW; ++x) {
            const double fx = (static_cast<double>(x) + 0.5) * sx - 0.5;
            const int x0 = std::clamp(static_cast<int>(std::floor(fx)), 0, src.width() - 1);
            const int x1 = std::min(src.width() - 1, x0 + 1);
            const double wx = std::clamp(fx - x0, 0.0, 1.0);
            for (int c = 0; c < 3; ++c) {
                const double v00 = r0[x0 * 3 + c];
                const double v01 = r0[x1 * 3 + c];
                const double v10 = r1[x0 * 3 + c];
                const double v11 = r1[x1 * 3 + c];
                const double v = (1.0 - wy) * ((1.0 - wx) * v00 + wx * v01) +
                                 wy * ((1.0 - wx) * v10 + wx * v11);
                drow[x * 3 + c] = static_cast<std::uint8_t>(std::clamp(static_cast<int>(std::lround(v)), 0, 255));
            }
        }
    }
    return dst;
}

// 1280x720 砍树界面 HUD 遮罩（顶栏、任务栏、左下虚拟摇杆、右下工具/按钮区）。
const std::vector<std::uint8_t>& side_hud_mask() {
    static const std::vector<std::uint8_t> mask = [] {
        std::vector<std::uint8_t> m(static_cast<std::size_t>(kSideNormW) * kSideNormH, 0);
        auto fill = [&](int x0, int y0, int x1, int y1) {
            x0 = std::clamp(x0, 0, kSideNormW);
            x1 = std::clamp(x1, 0, kSideNormW);
            y0 = std::clamp(y0, 0, kSideNormH);
            y1 = std::clamp(y1, 0, kSideNormH);
            for (int y = y0; y < y1; ++y) {
                std::fill(m.begin() + y * kSideNormW + x0,
                          m.begin() + y * kSideNormW + x1,
                          static_cast<std::uint8_t>(1));
            }
        };
        fill(0, 0, kSideNormW, 76);
        fill(0, 76, 175, 290);
        fill(0, 520, 230, kSideNormH);
        fill(1020, 500, kSideNormW, kSideNormH);
        return m;
    }();
    return mask;
}

const std::vector<int>& side_road_bins() {
    static const std::vector<int> bins = [] {
        std::vector<int> out;
        for (int x0 = 0; x0 <= kSideNormW - kSideRoadBin; x0 += kSideRoadBin) {
            if (!(x0 + kSideRoadBin > kSideCharX0 && x0 < kSideCharX1)) {
                out.push_back(x0);
            }
        }
        return out;
    }();
    return bins;
}

// 3x3 近似高斯平滑 + OpenCV 兼容 CIE Lab（uint8：L=L*255/100, a=a+128, b=b+128）。
std::vector<std::uint8_t> compute_lab_u8(const ImageView& bgr) {
    static const std::array<float, 256> srgb_lut = [] {
        std::array<float, 256> lut{};
        for (int i = 0; i < 256; ++i) {
            const float c = static_cast<float>(i) / 255.0f;
            lut[static_cast<std::size_t>(i)] =
                (c <= 0.04045f) ? (c / 12.92f) : std::pow((c + 0.055f) / 1.055f, 2.4f);
        }
        return lut;
    }();

    auto lab_f = [](float t) noexcept -> float {
        return (t > 0.008856f) ? std::cbrt(t) : (7.787f * t + 16.0f / 116.0f);
    };

    const int w = bgr.width();
    const int h = bgr.height();
    std::vector<std::uint8_t> lab(static_cast<std::size_t>(w) * h * 3, 0);
    for (int y = 0; y < h; ++y) {
        const int ym = std::max(0, y - 1);
        const int yp = std::min(h - 1, y + 1);
        const std::uint8_t* rm = bgr.row(ym);
        const std::uint8_t* rc = bgr.row(y);
        const std::uint8_t* rp = bgr.row(yp);
        std::uint8_t* dst = lab.data() + static_cast<std::size_t>(y) * w * 3;
        for (int x = 0; x < w; ++x) {
            const int xm = std::max(0, x - 1);
            const int xp = std::min(w - 1, x + 1);
            int b_sum = rm[xm * 3 + 0] + 2 * rm[x * 3 + 0] + rm[xp * 3 + 0] +
                        2 * rc[xm * 3 + 0] + 4 * rc[x * 3 + 0] + 2 * rc[xp * 3 + 0] +
                        rp[xm * 3 + 0] + 2 * rp[x * 3 + 0] + rp[xp * 3 + 0];
            int g_sum = rm[xm * 3 + 1] + 2 * rm[x * 3 + 1] + rm[xp * 3 + 1] +
                        2 * rc[xm * 3 + 1] + 4 * rc[x * 3 + 1] + 2 * rc[xp * 3 + 1] +
                        rp[xm * 3 + 1] + 2 * rp[x * 3 + 1] + rp[xp * 3 + 1];
            int r_sum = rm[xm * 3 + 2] + 2 * rm[x * 3 + 2] + rm[xp * 3 + 2] +
                        2 * rc[xm * 3 + 2] + 4 * rc[x * 3 + 2] + 2 * rc[xp * 3 + 2] +
                        rp[xm * 3 + 2] + 2 * rp[x * 3 + 2] + rp[xp * 3 + 2];
            const float b_lin = srgb_lut[static_cast<std::size_t>((b_sum + 8) >> 4)];
            const float g_lin = srgb_lut[static_cast<std::size_t>((g_sum + 8) >> 4)];
            const float r_lin = srgb_lut[static_cast<std::size_t>((r_sum + 8) >> 4)];

            // D65 XYZ (OpenCV BGR2Lab 系数)
            const float X = (0.412453f * r_lin + 0.357580f * g_lin + 0.180423f * b_lin) / 0.950456f;
            const float Y = (0.212671f * r_lin + 0.715160f * g_lin + 0.072169f * b_lin);
            const float Z = (0.019334f * r_lin + 0.119193f * g_lin + 0.950227f * b_lin) / 1.088754f;

            const float fx = lab_f(X);
            const float fy = lab_f(Y);
            const float fz = lab_f(Z);
            const float L = (Y > 0.008856f) ? (116.0f * fy - 16.0f) : (903.3f * Y);
            const float a = 500.0f * (fx - fy);
            const float b = 200.0f * (fy - fz);

            dst[x * 3 + 0] = static_cast<std::uint8_t>(std::clamp(static_cast<int>(std::lround(L * 2.55f)), 0, 255));
            dst[x * 3 + 1] = static_cast<std::uint8_t>(std::clamp(static_cast<int>(std::lround(a + 128.0f)), 0, 255));
            dst[x * 3 + 2] = static_cast<std::uint8_t>(std::clamp(static_cast<int>(std::lround(b + 128.0f)), 0, 255));
        }
    }
    return lab;
}

// 9x9 灰度局部标准差（仅覆盖 [kTexRowY0, kTexRowY1)）。
std::vector<float> compute_texture(const ImageView& bgr) {
    const int w = bgr.width();
    const int h = bgr.height();
    std::vector<float> out(static_cast<std::size_t>(w) * h, 0.0f);
    const int a = std::max(0, kTexRowY0 - 4);
    const int b = std::min(h, kTexRowY1 + 4);
    const int bh = b - a;
    if (bh <= 0 || w <= 0) {
        return out;
    }

    const int stride = w + 1;
    std::vector<double> integ(static_cast<std::size_t>(bh + 1) * stride, 0.0);
    std::vector<double> integ2(static_cast<std::size_t>(bh + 1) * stride, 0.0);
    for (int ry = 0; ry < bh; ++ry) {
        const std::uint8_t* row = bgr.row(a + ry);
        double rs = 0.0;
        double rs2 = 0.0;
        for (int x = 0; x < w; ++x) {
            const double g = common::luma_rec601(row[x * 3 + 0], row[x * 3 + 1], row[x * 3 + 2]);
            rs += g;
            rs2 += g * g;
            const std::size_t idx = static_cast<std::size_t>(ry + 1) * stride + (x + 1);
            const std::size_t up = static_cast<std::size_t>(ry) * stride + (x + 1);
            integ[idx] = integ[up] + rs;
            integ2[idx] = integ2[up] + rs2;
        }
    }

    for (int y = kTexRowY0; y < kTexRowY1 && y < h; ++y) {
        const int ry = y - a;
        const int y0 = std::max(0, ry - 4);
        const int y1 = std::min(bh, ry + 5);
        for (int x = 0; x < w; ++x) {
            const int x0 = std::max(0, x - 4);
            const int x1 = std::min(w, x + 5);
            const double area = static_cast<double>((y1 - y0) * (x1 - x0));
            const double s1 = integ[y1 * stride + x1] - integ[y0 * stride + x1] -
                              integ[y1 * stride + x0] + integ[y0 * stride + x0];
            const double s2 = integ2[y1 * stride + x1] - integ2[y0 * stride + x1] -
                              integ2[y1 * stride + x0] + integ2[y0 * stride + x0];
            const double mu = s1 / area;
            const double var = std::max(0.0, s2 / area - mu * mu);
            out[static_cast<std::size_t>(y) * w + x] = static_cast<float>(std::sqrt(var));
        }
    }
    return out;
}

// 单条长度 Y 的 Lab 剖面打分（“土 - 白线 - 土” + 单侧阴影兜底）。
ProfileEval eval_profile_1d(const std::vector<LabPixelF>& prof) {
    const int Y = static_cast<int>(prof.size());
    ProfileEval out;
    out.score.assign(static_cast<std::size_t>(Y), -std::numeric_limits<double>::infinity());
    out.valid.assign(static_cast<std::size_t>(Y), 0);
    const int pad = kFlankGap + kFlankW + 1;
    if (Y <= 2 * pad) {
        return out;
    }

    std::vector<double> csL(static_cast<std::size_t>(Y) + 1, 0.0);
    std::vector<double> csA(static_cast<std::size_t>(Y) + 1, 0.0);
    std::vector<double> csB(static_cast<std::size_t>(Y) + 1, 0.0);
    for (int i = 0; i < Y; ++i) {
        csL[i + 1] = csL[i] + prof[i].L;
        csA[i + 1] = csA[i] + (prof[i].A - 128.0);
        csB[i + 1] = csB[i] + (prof[i].B - 128.0);
    }

    auto box_mean = [&](const std::vector<double>& cs, int c, int a_off, int b_off) -> double {
        const int lo = std::clamp(c + a_off, 0, Y);
        const int hi = std::clamp(c + b_off, 0, Y);
        const int cnt = std::max(1, hi - lo);
        return (cs[hi] - cs[lo]) / static_cast<double>(cnt);
    };

    for (int c = pad; c < Y - pad; ++c) {
        const double lineL = box_mean(csL, c, -kLineHalf, kLineHalf + 1);
        const double lineA = box_mean(csA, c, -kLineHalf, kLineHalf + 1);
        const double lineB = box_mean(csB, c, -kLineHalf, kLineHalf + 1);
        const double uL = box_mean(csL, c, -kFlankGap - kFlankW, -kFlankGap);
        const double uA = box_mean(csA, c, -kFlankGap - kFlankW, -kFlankGap);
        const double uB = box_mean(csB, c, -kFlankGap - kFlankW, -kFlankGap);
        const double dL = box_mean(csL, c, kFlankGap + 1, kFlankGap + 1 + kFlankW);
        const double dA = box_mean(csA, c, kFlankGap + 1, kFlankGap + 1 + kFlankW);
        const double dB = box_mean(csB, c, kFlankGap + 1, kFlankGap + 1 + kFlankW);

        const double contrast = std::min(lineL - uL, lineL - dL);
        const double cl = std::hypot(lineA, lineB);
        const double same = std::hypot(uA - dA, uB - dB);
        const double rel = std::max(uL, dL) / std::max(lineL, 1.0);
        const bool not_green = (std::min(uA, dA) - lineA) > kFlankGreenMax;
        const double differ =
            std::min(std::hypot(uA - lineA, uB - lineB), std::hypot(dA - lineA, dB - lineB));

        bool ok = (contrast > kContrastMin) &&
                  (same < kFlankSameMax) &&
                  (std::abs(uL - dL) < kFlankLDiffMax) &&
                  not_green &&
                  (rel < kFlankRelLMax) &&
                  ((differ > kFlankDifferMin) || (rel < kFlankRelDark));

        if (!ok && contrast > kContrastMin && std::abs(uL - dL) < kShadeLMax) {
            const bool up_bright = (uL >= dL);
            const double bA = up_bright ? uA : dA;
            const double bB = up_bright ? uB : dB;
            const double sA = up_bright ? dA : uA;
            const double sB = up_bright ? dB : uB;
            const double cb = std::hypot(bA, bB);
            const double cs_ = std::hypot(sA, sB);
            double dh = std::abs((std::atan2(bB, bA) - std::atan2(sB, sA)) * (180.0 / kPi));
            dh = std::min(dh, 360.0 - dh);
            if (bA > kFlankWarmA && bB > kFlankWarmB && sB > kShadeBMin &&
                dh < kShadeHueMax && cs_ > kShadeChromaLo * cb && cs_ < kShadeChromaHi * cb &&
                (cb - cl) > kChromaGainMin && cl < kShadeLineChroma * cs_) {
                ok = true;
            }
        }

        if (ok) {
            out.valid[c] = 1;
            out.score[c] = contrast + 0.6 * std::min(differ, 40.0) - 1.5 * same;
        }
    }
    return out;
}

bool is_occluded_bin(const std::vector<float>& tex,
                     const std::vector<std::uint8_t>& hudm,
                     int x0,
                     int x1,
                     double yc) {
    const int y0 = std::max(0, static_cast<int>(yc - 30.0));
    const int y1 = std::min(kSideNormH, static_cast<int>(yc + 30.0));
    if (y1 <= y0 || x1 <= x0) {
        return true;
    }
    int total = 0;
    int occ = 0;
    for (int y = y0; y < y1; ++y) {
        const std::size_t row_off = static_cast<std::size_t>(y) * kSideNormW;
        for (int x = x0; x < x1; ++x) {
            ++total;
            if (tex[row_off + x] >= kTexOcc || hudm[row_off + x] != 0) {
                ++occ;
            }
        }
    }
    return total == 0 || (static_cast<double>(occ) / static_cast<double>(total)) >= kOccludedFrac;
}

std::pair<double, std::optional<double>> detect_vertical_road(const std::vector<std::uint8_t>& lab,
                                                              double x_lo_f,
                                                              double x_hi_f,
                                                              double y_from,
                                                              double y_to,
                                                              int step) {
    const int x_lo = std::max(0, static_cast<int>(x_lo_f));
    const int x_hi = std::min(kSideNormW, static_cast<int>(x_hi_f));
    if (x_hi - x_lo < 2 * (kFlankGap + kFlankW) + 4) {
        return {0.0, std::nullopt};
    }
    const int sgn = (y_to > y_from) ? 1 : -1;
    const auto& hudm = side_hud_mask();
    std::vector<int> keep;
    for (int y = static_cast<int>(y_from);
         sgn > 0 ? (y < static_cast<int>(y_to)) : (y > static_cast<int>(y_to));
         y += sgn * step) {
        if (y < 0 || y >= kSideNormH - step) continue;
        if (kSideCharY0 <= y && y <= kSideCharY1 && x_lo < kSideCharX1 && x_hi > kSideCharX0) {
            continue;
        }
        int hud_cnt = 0;
        const int span_px = step * (x_hi - x_lo);
        for (int yy = y; yy < y + step; ++yy) {
            const std::size_t off = static_cast<std::size_t>(yy) * kSideNormW;
            for (int x = x_lo; x < x_hi; ++x) {
                if (hudm[off + x] != 0) ++hud_cnt;
            }
        }
        if (static_cast<double>(hud_cnt) / static_cast<double>(std::max(1, span_px)) <= 0.3) {
            keep.push_back(y);
        }
    }
    if (keep.empty()) {
        return {0.0, std::nullopt};
    }

    const int width = x_hi - x_lo;
    std::vector<double> hits;
    std::vector<LabPixelF> prof(static_cast<std::size_t>(width));
    std::vector<std::uint8_t> buf(static_cast<std::size_t>(step));

    for (int y : keep) {
        for (int i = 0; i < width; ++i) {
            const int x = x_lo + i;
            for (int c = 0; c < 3; ++c) {
                for (int k = 0; k < step; ++k) {
                    buf[k] = lab[(static_cast<std::size_t>(y + k) * kSideNormW + x) * 3 + c];
                }
                std::sort(buf.begin(), buf.end());
                const float med = (step % 2 == 1)
                                      ? static_cast<float>(buf[step / 2])
                                      : 0.5f * (buf[step / 2 - 1] + buf[step / 2]);
                if (c == 0) prof[i].L = med;
                else if (c == 1) prof[i].A = med;
                else prof[i].B = med;
            }
        }
        const auto ev = eval_profile_1d(prof);
        int best_idx = -1;
        double best_sc = -std::numeric_limits<double>::infinity();
        for (int i = 0; i < width; ++i) {
            if (ev.valid[i] && ev.score[i] > best_sc) {
                best_sc = ev.score[i];
                best_idx = i;
            }
        }
        if (best_idx >= 0) {
            hits.push_back(static_cast<double>(x_lo + best_idx));
        }
    }
    if (hits.empty()) {
        return {0.0, std::nullopt};
    }
    std::vector<double> sorted = hits;
    std::sort(sorted.begin(), sorted.end());
    const std::size_t n = sorted.size();
    const double med = (n % 2 == 1) ? sorted[n / 2] : 0.5 * (sorted[n / 2 - 1] + sorted[n / 2]);
    int agree = 0;
    for (double h : hits) {
        if (std::abs(h - med) <= 10.0) ++agree;
    }
    return {static_cast<double>(agree) / static_cast<double>(keep.size()), med};
}

namespace {

void lstsq_line(const std::vector<std::pair<double, double>>& pts, double& out_y0, double& out_k) {
    double sx = 0.0, sy = 0.0, sxx = 0.0, sxy = 0.0;
    const double n = static_cast<double>(pts.size());
    for (const auto& [px, py] : pts) {
        const double x = px - kSideOx;
        sx += x;
        sy += py;
        sxx += x * x;
        sxy += x * py;
    }
    const double denom = n * sxx - sx * sx;
    if (std::abs(denom) < 1e-9) {
        out_k = 0.0;
        out_y0 = sy / std::max(1.0, n);
        return;
    }
    out_k = (n * sxy - sx * sy) / denom;
    out_y0 = (sy - out_k * sx) / n;
}

} // namespace

std::optional<LineFitResult> fit_side_road_line(const std::vector<std::pair<double, double>>& pts) {
    if (static_cast<int>(pts.size()) < kMinInliers) {
        return std::nullopt;
    }
    std::mt19937 rng(1);
    std::uniform_int_distribution<std::size_t> dist(0, pts.size() - 1);

    int best_cnt = -1;
    double best_score = -1e18;
    double best_y0 = 0.0;
    double best_k = 0.0;

    for (int t = 0; t < 400; ++t) {
        const std::size_t i = dist(rng);
        const std::size_t j = dist(rng);
        const double dxp = pts[j].first - pts[i].first;
        if (std::abs(dxp) < 40.0) continue;
        const double k = (pts[j].second - pts[i].second) / dxp;
        if (std::abs(k) > kSlopeMax) continue;
        const double y0 = pts[i].second + k * (kSideOx - pts[i].first);
        if (y0 - kSideOy < kFeetRangeLo || y0 - kSideOy > kFeetRangeHi) continue;

        int cnt = 0;
        for (const auto& [px, py] : pts) {
            if (std::abs(py - (y0 + k * (px - kSideOx))) < kFitTol) {
                ++cnt;
            }
        }
        const double sc = static_cast<double>(cnt) - 1e-3 * std::abs(y0 - kSideOy);
        if (cnt >= kMinInliers && sc > best_score) {
            best_score = sc;
            best_cnt = cnt;
            best_y0 = y0;
            best_k = k;
        }
    }
    if (best_cnt < kMinInliers) {
        return std::nullopt;
    }

    std::vector<std::pair<double, double>> q;
    for (const auto& [px, py] : pts) {
        if (std::abs(py - (best_y0 + best_k * (px - kSideOx))) < kFitTol) {
            q.emplace_back(px, py);
        }
    }
    double yy = best_y0;
    double kk = best_k;
    lstsq_line(q, yy, kk);

    // 每列仅保留离拟合线最近的一个点，再做一次最小二乘。
    std::sort(q.begin(), q.end(), [&](const auto& a, const auto& b) {
        if (a.first != b.first) return a.first < b.first;
        const double ra = std::abs(a.second - (yy + kk * (a.first - kSideOx)));
        const double rb = std::abs(b.second - (yy + kk * (b.first - kSideOx)));
        return ra < rb;
    });
    std::vector<std::pair<double, double>> dedup;
    for (const auto& p : q) {
        if (dedup.empty() || dedup.back().first != p.first) {
            dedup.push_back(p);
        }
    }
    if (static_cast<int>(dedup.size()) < kMinInliers) {
        return std::nullopt;
    }
    lstsq_line(dedup, yy, kk);
    return LineFitResult{yy, kk, std::move(dedup)};
}

SideRoadEnd scan_side_end(std::string_view side,
                          double y0,
                          double k,
                          const std::set<int>& road_cols,
                          const std::vector<float>& tex,
                          const std::vector<std::uint8_t>& hudm) {
    std::vector<int> xs;
    for (int x : side_road_bins()) {
        if (side == "left" ? (x + kSideRoadBin <= kSideCharX0) : (x >= kSideCharX1)) {
            xs.push_back(x);
        }
    }
    if (side == "left") {
        std::sort(xs.begin(), xs.end(), std::greater<int>());
    } else {
        std::sort(xs.begin(), xs.end());
    }

    std::vector<int> road_x;
    for (int x : xs) {
        if (road_cols.count(x)) {
            road_x.push_back(x);
        }
    }
    if (road_x.empty()) {
        bool occ = false;
        const std::size_t lim = std::min<std::size_t>(6, xs.size());
        for (std::size_t i = 0; i < lim; ++i) {
            const int x = xs[i];
            if (is_occluded_bin(tex, hudm, x, x + kSideRoadBin, y0 + k * (x + kSideRoadBin * 0.5 - kSideOx))) {
                occ = true;
                break;
            }
        }
        return SideRoadEnd{std::nullopt, occ ? "hidden" : "none", "", std::nullopt};
    }

    const double near_edge = (side == "left") ? static_cast<double>(kSideCharX0) : static_cast<double>(kSideCharX1);
    std::optional<double> last;
    for (int x : road_x) {
        const double xc = static_cast<double>(x) + kSideRoadBin * 0.5;
        const double ref = last.value_or(near_edge);
        const double gap = std::abs(xc - ref);
        if (gap > kBridgePx) {
            break;
        }
        if (gap > kBridgeFreePx) {
            const double lo = std::min(ref, xc);
            const double hi = std::max(ref, xc);
            int mid_total = 0;
            int mid_occ = 0;
            for (int b : xs) {
                const double bc = static_cast<double>(b) + kSideRoadBin * 0.5;
                if (bc > lo && bc < hi) {
                    ++mid_total;
                    if (is_occluded_bin(tex, hudm, b, b + kSideRoadBin, y0 + k * (bc - kSideOx))) {
                        ++mid_occ;
                    }
                }
            }
            if (mid_total > 0 && static_cast<double>(mid_occ) < kBridgeOccFrac * static_cast<double>(mid_total)) {
                break;
            }
        }
        last = xc;
    }
    if (!last.has_value()) {
        return SideRoadEnd{std::nullopt, "none", "", std::nullopt};
    }
    if ((side == "left" && *last < 40.0) || (side == "right" && *last > kSideNormW - 40.0)) {
        return SideRoadEnd{last, "edge", "", std::nullopt};
    }

    std::vector<int> after;
    for (int x : xs) {
        const double xc = static_cast<double>(x) + kSideRoadBin * 0.5;
        if ((side == "left" && xc < *last) || (side == "right" && xc > *last)) {
            after.push_back(x);
            if (static_cast<int>(after.size()) >= kGapEndBins + 2) {
                break;
            }
        }
    }
    int occ = 0;
    for (int x : after) {
        const double xc = static_cast<double>(x) + kSideRoadBin * 0.5;
        if (is_occluded_bin(tex, hudm, x, x + kSideRoadBin, y0 + k * (xc - kSideOx))) {
            ++occ;
        }
    }
    // PR #1061：9x9 纹理窗在开放路尽头 1px 土路-草地边界上最多跨 2 个 8px 桶，
    // 要求至少 3 桶遮挡（6 桶窗的一半，与 BRIDGE_OCC_FRAC=0.5 一致）才判 hidden。
    return SideRoadEnd{last, (occ >= 3) ? "hidden" : "stop", "", std::nullopt};
}

} // namespace petit::nav::side_detail
