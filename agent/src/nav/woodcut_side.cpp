#include "petit/nav/woodcut_side.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <limits>
#include <numbers>
#include <numeric>
#include <random>
#include <set>
#include <sstream>
#include <utility>
#include <vector>

#include "../task_internal.hpp"
#include "petit/axe_probe.hpp"
#include "petit/exploration_vision.hpp"
#include "petit/nav/task_nav_actions.hpp"
#include "petit/nav/woodcutting_vision.hpp"
#include "petit/network_recovery.hpp"
#include "petit/task_recovery.hpp"
#include "petit/virtual_joystick.hpp"
#include "woodcut_hold.hpp"

namespace petit::nav {
namespace {

constexpr double kPi = std::numbers::pi;

// 上游 #763 / #1061 视觉常量（1280x720 俯视坐标系）。
constexpr int kLineHalf = 3;
constexpr int kFlankGap = 6;
constexpr int kFlankW = 14;
constexpr double kContrastMin = 8.0;
constexpr double kChromaGainMin = 8.0;
constexpr double kFlankSameMax = 10.0;
constexpr double kFlankLDiffMax = 30.0;
constexpr double kFlankWarmA = 2.0;
constexpr double kFlankWarmB = 8.0;
constexpr double kFlankGreenMax = -4.0;
constexpr double kFlankRelLMax = 0.75;
constexpr double kFlankDifferMin = 12.0;
constexpr double kFlankRelDark = 0.6;
constexpr double kShadeLMax = 70.0;
constexpr double kShadeHueMax = 35.0;
constexpr double kShadeChromaLo = 0.3;
constexpr double kShadeChromaHi = 0.95;
constexpr double kShadeBMin = 8.0;
constexpr double kShadeLineChroma = 0.8;
constexpr int kCandsPerCol = 3;
constexpr double kFitTol = 4.0;
constexpr double kSlopeMax = 0.25;
constexpr double kFeetRangeLo = -80.0;
constexpr double kFeetRangeHi = 95.0;
constexpr int kMinInliers = 8;
constexpr int kGapEndBins = 4;
constexpr double kBridgePx = 300.0;
constexpr double kBridgeFreePx = 64.0;
constexpr double kBridgeOccFrac = 0.5;
constexpr double kOccludedFrac = 0.4;
constexpr float kTexOcc = 9.0f;
constexpr int kVertSearch = 220;
constexpr double kVertMinFrac = 0.5;
constexpr int kHiddenTurnExtra = 160;
constexpr int kTexRowY0 = 250;
constexpr int kTexRowY1 = 690;

// 沙土砖常量。
constexpr float kTexMax = 9.0f;
constexpr double kColFrac = 0.35;
constexpr int kGapMerge = 8;
constexpr double kRoadMargin = 60.0;
constexpr int kTileWMin = 45;
constexpr int kTileWMax = 135;
constexpr int kTilePartMin = 22;
constexpr int kPartBesideCharMin = 34;
constexpr double kWbLLo = 0.50;
constexpr double kWbLHi = 1.10;
constexpr double kWbAMin = -6.0;
constexpr double kWbBMin = 12.0;

// 帧间位移常量。
constexpr double kVoMinResponse = 0.08;
constexpr int kVoMinSpan = 180;
constexpr double kTileShiftMax = 130.0;
constexpr double kTileShiftTol = 16.0;
constexpr double kTileEdgePad = 50.0;

// LegTrack 常量。
constexpr double kTileMatchPx = 60.0;
constexpr double kTileNewGapPx = 110.0;
constexpr double kFixAgreePx = 20.0;
constexpr double kShiftMaxPx = 95.0;
constexpr double kFixOneMaxPx = 40.0;
constexpr int kTileNMax = 8;
constexpr double kEndMatchPx = 60.0;
constexpr double kBlindFirstPx = 90.0;
constexpr double kBlindBackPx = 420.0;
constexpr double kNearOncePx = 160.0;
constexpr double kCornerNoTilePx = 70.0;
constexpr double kStartIgnorePx = 100.0;
constexpr double kBehindFarPx = 450.0;
constexpr double kBehindOkPx = 100.0;
constexpr double kFeetAbsorbPx = 260.0;
constexpr double kNearObsPx = 120.0;
constexpr double kFeetEndPx = 120.0;
constexpr double kEndTilePx = 60.0;

constexpr double kPitchSlope = (kSidePitchRoad - kSidePitchTile) / kSideTileDy;

// 归一化到 1280x720 的 BGR 缓冲（面积/双线性采样）。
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
        // 顶栏与右上角按钮
        fill(0, 0, kSideNormW, 76);
        // 左侧任务/公告窄条
        fill(0, 76, 175, 290);
        // 左下虚拟摇杆区与底栏提示
        fill(0, 520, 230, kSideNormH);
        // 右下角挥斧/工具/快捷栏区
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

    // 积分图加速 9x9 均值与方差。
    const int stride = w + 1;
    std::vector<double> integ(static_cast<std::size_t>(bh + 1) * stride, 0.0);
    std::vector<double> integ2(static_cast<std::size_t>(bh + 1) * stride, 0.0);
    for (int ry = 0; ry < bh; ++ry) {
        const std::uint8_t* row = bgr.row(a + ry);
        double rs = 0.0;
        double rs2 = 0.0;
        for (int x = 0; x < w; ++x) {
            const double g = 0.114 * row[x * 3 + 0] + 0.587 * row[x * 3 + 1] + 0.299 * row[x * 3 + 2];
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

struct LabPixelF {
    float L = 0.0f;
    float A = 0.0f;
    float B = 0.0f;
};

struct ProfileEval {
    std::vector<double> score;
    std::vector<std::uint8_t> valid;
};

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
                                                              int step = 6) {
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

struct LineFitResult {
    double y0 = 0.0;
    double k = 0.0;
    std::vector<std::pair<double, double>> inliers;
};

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

std::optional<SideRoad> find_side_road_impl(const std::vector<std::uint8_t>& lab,
                                            const std::vector<float>& tex) {
    const auto& hudm = side_hud_mask();
    const auto& bins = side_road_bins();
    const int Y = kSideRoadSearchY1 - kSideRoadSearchY0;
    std::vector<std::pair<double, double>> cands;
    std::vector<LabPixelF> col_prof(static_cast<std::size_t>(Y));
    std::array<std::uint8_t, kSideRoadBin> b_tmp{};

    for (int x0 : bins) {
        for (int ry = 0; ry < Y; ++ry) {
            const int y = kSideRoadSearchY0 + ry;
            const std::size_t row_off = static_cast<std::size_t>(y) * kSideNormW;
            for (int c = 0; c < 3; ++c) {
                for (int k = 0; k < kSideRoadBin; ++k) {
                    b_tmp[k] = lab[(row_off + x0 + k) * 3 + c];
                }
                std::sort(b_tmp.begin(), b_tmp.end());
                const float med = 0.5f * (b_tmp[kSideRoadBin / 2 - 1] + b_tmp[kSideRoadBin / 2]);
                if (c == 0) col_prof[ry].L = med;
                else if (c == 1) col_prof[ry].A = med;
                else col_prof[ry].B = med;
            }
        }
        auto ev = eval_profile_1d(col_prof);
        for (int ry = 0; ry < Y; ++ry) {
            if (!ev.valid[ry]) continue;
            const std::size_t row_off = static_cast<std::size_t>(kSideRoadSearchY0 + ry) * kSideNormW;
            int hud_cnt = 0;
            for (int k = 0; k < kSideRoadBin; ++k) {
                if (hudm[row_off + x0 + k] != 0) ++hud_cnt;
            }
            if (hud_cnt * 2 > kSideRoadBin) {
                ev.valid[ry] = 0;
                ev.score[ry] = -std::numeric_limits<double>::infinity();
            }
        }
        // 取该列前 kCandsPerCol 个 NMS 峰值（间隔 12 行）。
        for (int p = 0; p < kCandsPerCol; ++p) {
            int best_j = -1;
            double best_s = -std::numeric_limits<double>::infinity();
            for (int ry = 0; ry < Y; ++ry) {
                if (ev.valid[ry] && ev.score[ry] > best_s) {
                    best_s = ev.score[ry];
                    best_j = ry;
                }
            }
            if (best_j < 0) break;
            cands.emplace_back(static_cast<double>(x0) + kSideRoadBin * 0.5,
                               static_cast<double>(kSideRoadSearchY0 + best_j));
            for (int ry = std::max(0, best_j - 12); ry <= std::min(Y - 1, best_j + 12); ++ry) {
                ev.valid[ry] = 0;
                ev.score[ry] = -std::numeric_limits<double>::infinity();
            }
        }
    }

    const auto fit = fit_side_road_line(cands);
    if (!fit.has_value()) {
        return std::nullopt;
    }

    std::set<int> road_cols;
    for (const auto& [px, _] : fit->inliers) {
        road_cols.insert(static_cast<int>(std::lround(px - kSideRoadBin * 0.5)));
    }

    SideRoad road;
    road.y = fit->y0;
    road.k = fit->k;
    road.pts = fit->inliers;
    road.left = scan_side_end("left", road.y, road.k, road_cols, tex, hudm);
    road.right = scan_side_end("right", road.y, road.k, road_cols, tex, hudm);

    auto probe_end_turn = [&](SideRoadEnd& e, std::string_view side) {
        if (!e.x.has_value() || (e.reason != "stop" && e.reason != "hidden")) {
            return;
        }
        const double ye = road.y + road.k * (*e.x - kSideOx);
        double lo = *e.x - 60.0;
        double hi = *e.x + 60.0;
        if (e.reason == "hidden") {
            if (side == "right") hi += kHiddenTurnExtra;
            else lo -= kHiddenTurnExtra;
        }
        double best_frac = 0.0;
        std::string best_turn;
        std::optional<double> best_xm;
        const std::array<std::tuple<const char*, double, double>, 2> probes{{
            {"up", ye - 35.0, ye - kVertSearch},
            {"down", ye + 35.0, ye + kVertSearch},
        }};
        for (const auto& [name, y_from, y_to] : probes) {
            const auto [frac, xm] = detect_vertical_road(lab, lo, hi, y_from, y_to);
            if (frac >= kVertMinFrac && xm.has_value() && frac > best_frac) {
                best_frac = frac;
                best_turn = name;
                best_xm = xm;
            }
        }
        if (!best_turn.empty()) {
            e.turn = best_turn;
            e.turn_x = best_xm;
        }
    };
    probe_end_turn(road.left, "left");
    probe_end_turn(road.right, "right");

    // 脚下竖路（正站在拐角上，或刚转完弯的来路）。
    const std::array<std::tuple<const char*, double, double>, 2> feet_probes{{
        {"up", static_cast<double>(kSideCharY0 - 4), static_cast<double>(kSideCharY0 - 164)},
        {"down", static_cast<double>(kSideCharY1 + 4), static_cast<double>(kSideCharY1 + 164)},
    }};
    for (const auto& [name, y_from, y_to] : feet_probes) {
        const auto [frac, xm] = detect_vertical_road(lab, kSideOx - 110.0, kSideOx + 110.0, y_from, y_to);
        if (frac >= kVertMinFrac && xm.has_value()) {
            road.feet_turn.emplace_back(name);
            road.feet_x[name] = *xm;
        }
    }
    return road;
}

std::optional<std::array<float, 3>> sample_line_color(const std::vector<std::uint8_t>& lab,
                                                      const SideRoad& road) {
    std::vector<float> Ls, As, Bs;
    for (const auto& [px, _] : road.pts) {
        const int x = static_cast<int>(px);
        const int y = static_cast<int>(std::lround(road.y_at(px)));
        if (y < 1 || y >= kSideNormH - 1) continue;
        for (int dy = -1; dy <= 1; ++dy) {
            for (int dx : {-2, 0, 2}) {
                const int nx = std::clamp(x + dx, 0, kSideNormW - 1);
                const std::size_t idx = (static_cast<std::size_t>(y + dy) * kSideNormW + nx) * 3;
                Ls.push_back(static_cast<float>(lab[idx + 0]));
                As.push_back(static_cast<float>(lab[idx + 1]));
                Bs.push_back(static_cast<float>(lab[idx + 2]));
            }
        }
    }
    if (Ls.size() < 6 * 9) {
        return std::nullopt;
    }
    auto med = [](std::vector<float>& v) -> float {
        std::sort(v.begin(), v.end());
        const std::size_t n = v.size();
        return (n % 2 == 1) ? v[n / 2] : 0.5f * (v[n / 2 - 1] + v[n / 2]);
    };
    return std::array<float, 3>{med(Ls), med(As), med(Bs)};
}

std::vector<SideTile> find_side_tiles_impl(const SideRoad& road,
                                           const std::vector<std::uint8_t>& lab,
                                           const std::vector<float>& tex) {
    const auto line = sample_line_color(lab, road);
    if (!line.has_value()) {
        return {};
    }
    const int l_lo = std::max(0, static_cast<int>(std::ceil(kWbLLo * (*line)[0])));
    const int l_hi = std::min(255, static_cast<int>(std::floor(kWbLHi * (*line)[0])));
    const int a_lo = std::max(0, static_cast<int>(std::ceil((*line)[1] + kWbAMin)));
    const int b_lo = std::max(0, static_cast<int>(std::ceil((*line)[2] + kWbBMin)));

    const auto& hudm = side_hud_mask();
    const double lo = (road.left.reason == "edge")
                          ? 0.0
                          : (road.left.x.value_or(static_cast<double>(kSideCharX0)) - kRoadMargin);
    const double hi = (road.right.reason == "edge")
                          ? static_cast<double>(kSideNormW)
                          : (road.right.x.value_or(static_cast<double>(kSideCharX1)) + kRoadMargin);
    const double nominal = 0.5 * (kTileWMin + kTileWMax);

    std::vector<SideTile> out;
    for (int side : {1, -1}) {
        std::vector<float> sig(kSideNormW, std::numeric_limits<float>::quiet_NaN());
        std::vector<double> yc_arr(kSideNormW, 0.0);
        for (int x = 0; x < kSideNormW; ++x) {
            const double yc = road.y_at(static_cast<double>(x)) - static_cast<double>(side) * kSideTileDy;
            yc_arr[x] = yc;
            const int yc_i = static_cast<int>(std::lround(yc));
            int seen_cnt = 0;
            int sand_cnt = 0;
            int char_cnt = 0;
            for (int dy = -kSideTileHalfH; dy < kSideTileHalfH; ++dy) {
                const int y = yc_i + dy;
                if (y < 0 || y >= kSideNormH) continue;
                const bool in_char = (x >= kSideCharX0 && x < kSideCharX1 && y >= kSideCharY0 && y < kSideCharY1);
                if (in_char) {
                    ++char_cnt;
                    continue;
                }
                const std::size_t pix = static_cast<std::size_t>(y) * kSideNormW + x;
                if (hudm[pix] != 0) continue;
                ++seen_cnt;
                if (tex[pix] < kTexMax) {
                    const std::uint8_t L = lab[pix * 3 + 0];
                    const std::uint8_t A = lab[pix * 3 + 1];
                    const std::uint8_t B = lab[pix * 3 + 2];
                    if (L >= l_lo && L <= l_hi && A >= a_lo && B >= b_lo) {
                        ++sand_cnt;
                    }
                }
            }
            if (char_cnt <= kSideTileHalfH && seen_cnt >= std::max(4, kSideTileHalfH / 2)) {
                sig[x] = static_cast<float>(sand_cnt) / static_cast<float>(seen_cnt);
            }
        }

        std::vector<std::pair<int, int>> runs;
        int x = 0;
        while (x < kSideNormW) {
            if (std::isnan(sig[x]) || sig[x] < static_cast<float>(kColFrac)) {
                ++x;
                continue;
            }
            const int a = x;
            while (x < kSideNormW && !std::isnan(sig[x]) && sig[x] >= static_cast<float>(kColFrac)) {
                ++x;
            }
            if (!runs.empty() && a - runs.back().second <= kGapMerge) {
                runs.back().second = x;
            } else {
                runs.emplace_back(a, x);
            }
        }

        for (const auto& [a, b] : runs) {
            const int w = b - a;
            double xc = 0.5 * static_cast<double>(a + b);
            if (xc < lo || xc > hi) continue;
            const bool nan_left = (a > 0 && std::isnan(sig[a - 1]));
            const bool nan_right = (b < kSideNormW && std::isnan(sig[std::min(kSideNormW - 1, b)]));
            const bool at_edge = (a <= 1 || b >= kSideNormW - 1);
            std::string kind;
            if (w >= kTileWMin && w <= kTileWMax && !nan_left && !nan_right && !at_edge) {
                kind = "full";
            } else if (w >= kTilePartMin && w < kTileWMax && (nan_left || nan_right || at_edge)) {
                const bool beside_char =
                    (nan_left && std::abs(a - kSideCharX1) <= 3) ||
                    (nan_right && std::abs(b - kSideCharX0) <= 3);
                if (beside_char && w < kPartBesideCharMin) {
                    continue;
                }
                kind = "part";
                if (w < kTileWMin) {
                    if (nan_right || b >= kSideNormW - 1) {
                        xc = static_cast<double>(a) + 0.5 * nominal;
                    } else if (nan_left || a <= 1) {
                        xc = static_cast<double>(b) - 0.5 * nominal;
                    }
                }
            } else {
                continue;
            }
            double sum_f = 0.0;
            int cnt_f = 0;
            for (int col = a; col < b; ++col) {
                if (!std::isnan(sig[col])) {
                    sum_f += sig[col];
                    ++cnt_f;
                }
            }
            const int x_idx = std::clamp(static_cast<int>(xc), 0, kSideNormW - 1);
            out.push_back(SideTile{
                xc,
                yc_arr[x_idx],
                w,
                std::move(kind),
                side,
                cnt_f > 0 ? (sum_f / static_cast<double>(cnt_f)) : 0.0,
            });
        }
    }
    return out;
}

} // namespace

std::vector<SideTile> SideSight::tiles_on(int side) const {
    std::vector<SideTile> out;
    for (const auto& t : tiles) {
        if (t.side == side) {
            out.push_back(t);
        }
    }
    std::sort(out.begin(), out.end(), [](const SideTile& a, const SideTile& b) {
        return a.x < b.x;
    });
    return out;
}

double skew_from_side_slope(double slope) noexcept {
    constexpr double kForeshorten = 0.85;
    const double ang4 = 4.0 * std::atan2(slope / kForeshorten, 1.0);
    return 0.25 * std::atan2(std::sin(ang4), std::cos(ang4)) * (180.0 / kPi);
}

double side_pitch_at(double y) noexcept {
    return kSidePitchRoad + (y - kSideOy) * kPitchSlope;
}

bool detect_side_forward_road(const ImageView& frame) {
    Image norm = resize_to_norm_720(frame);
    if (norm.empty()) {
        return false;
    }
    const auto lab = compute_lab_u8(norm.view());
    const auto [frac, xm] = detect_vertical_road(
        lab, kSideOx - 110.0, kSideOx + 110.0, static_cast<double>(kSideCharY0 - 4), static_cast<double>(kSideCharY0 - 204));
    return frac >= kVertMinFrac && xm.has_value();
}

SideSight see_side_frame(const ImageView& frame) {
    const auto t0 = std::chrono::steady_clock::now();
    SideSight out{};
    Image norm = resize_to_norm_720(frame);
    if (norm.empty()) {
        return out;
    }
    const auto lab = compute_lab_u8(norm.view());
    const auto tex = compute_texture(norm.view());
    out.road = find_side_road_impl(lab, tex);
    if (out.road.has_value()) {
        out.tiles = find_side_tiles_impl(*out.road, lab, tex);
    }
    const auto t1 = std::chrono::steady_clock::now();
    out.ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
    return out;
}

std::optional<double> side_tile_shift(const std::vector<std::pair<double, double>>& prev_tiles,
                                      const std::vector<std::pair<double, double>>& cur_tiles,
                                      int direction) {
    auto usable = [](double x) noexcept -> bool {
        return x > kTileEdgePad && x < (kSideNormW - kTileEdgePad) &&
               !(x > (kSideCharX0 - kTileEdgePad) && x < (kSideCharX1 + kTileEdgePad));
    };
    std::vector<std::pair<double, double>> a;
    for (const auto& p : prev_tiles) {
        if (usable(p.first)) a.push_back(p);
    }
    const int need = (direction != 0) ? 1 : 2;
    if (static_cast<int>(a.size()) < need || cur_tiles.empty()) {
        return std::nullopt;
    }

    std::vector<double> cands;
    for (const auto& [xa, _] : a) {
        for (const auto& [xb, __] : cur_tiles) {
            const double d = xb - xa;
            if (std::abs(d) > kTileShiftMax) continue;
            if (direction != 0 && d * static_cast<double>(direction) > 8.0) continue;
            cands.push_back(std::round(d * 10.0) / 10.0);
        }
    }
    std::sort(cands.begin(), cands.end());
    cands.erase(std::unique(cands.begin(), cands.end()), cands.end());

    bool has_best = false;
    int best_cnt = -1;
    double best_neg_err = -1e18;
    double best_d = 0.0;

    for (double d : cands) {
        int cnt = 0;
        double err_sum = 0.0;
        for (const auto& [xa, _] : a) {
            const double xs = xa + d;
            if (!usable(xs)) continue;
            double min_r = 1e18;
            for (const auto& [xb, __] : cur_tiles) {
                min_r = std::min(min_r, std::abs(xb - xs));
            }
            if (min_r <= kTileShiftTol) {
                ++cnt;
                err_sum += min_r;
            }
        }
        if (cnt < need) continue;
        const double neg_err = -err_sum;
        if (!has_best || cnt > best_cnt || (cnt == best_cnt && neg_err > best_neg_err)) {
            has_best = true;
            best_cnt = cnt;
            best_neg_err = neg_err;
            best_d = d;
        }
    }
    if (!has_best) {
        return std::nullopt;
    }

    double sum_ds = 0.0;
    int cnt_ds = 0;
    for (const auto& [xa, ya] : a) {
        const double xs = xa + best_d;
        if (!usable(xs)) continue;
        double best_xb = 0.0;
        double min_r = 1e18;
        for (const auto& [xb, _] : cur_tiles) {
            const double r = std::abs(xb - xs);
            if (r < min_r) {
                min_r = r;
                best_xb = xb;
            }
        }
        if (min_r <= kTileShiftTol) {
            sum_ds += (best_xb - xa) * (kSidePitchRoad / side_pitch_at(ya));
            ++cnt_ds;
        }
    }
    if (cnt_ds < need) {
        return std::nullopt;
    }
    return sum_ds / static_cast<double>(cnt_ds);
}

SideGroundShift side_ground_shift(const ImageView& prev, const ImageView& cur) {
    Image na = resize_to_norm_720(prev);
    Image nb = resize_to_norm_720(cur);
    if (na.empty() || nb.empty()) {
        return {};
    }
    auto to_gray = [](const ImageView& img) {
        std::vector<float> g(static_cast<std::size_t>(kSideNormW) * kSideNormH, 0.0f);
        for (int y = 0; y < kSideNormH; ++y) {
            const std::uint8_t* r = img.row(y);
            for (int x = 0; x < kSideNormW; ++x) {
                g[static_cast<std::size_t>(y) * kSideNormW + x] =
                    0.114f * r[x * 3 + 0] + 0.587f * r[x * 3 + 1] + 0.299f * r[x * 3 + 2];
            }
        }
        return g;
    };
    const auto ga = to_gray(na.view());
    const auto gb = to_gray(nb.view());
    const auto& hudm = side_hud_mask();

    // 在非角色、非 HUD 的行带内用一维垂直投影归一化互相关估计水平平移 dx（快速且抗纵向微扰）。
    auto band_estimate = [&](int y0, int y1, int x0, int x1) -> std::optional<SideGroundShift> {
        // 跳过含 HUD 的列，找最长连续可用列段。
        int best_a = 0, best_b = 0, cur_a = -1;
        for (int x = x0; x <= x1; ++x) {
            bool bad = (x == x1);
            if (!bad) {
                int hud_cnt = 0;
                for (int y = y0; y < y1; ++y) {
                    if (hudm[static_cast<std::size_t>(y) * kSideNormW + x] != 0) ++hud_cnt;
                }
                bad = (hud_cnt * 100 >= (y1 - y0));
            }
            if (!bad && cur_a < 0) cur_a = x;
            else if (bad && cur_a >= 0) {
                if (x - cur_a > best_b - best_a) {
                    best_a = cur_a;
                    best_b = x;
                }
                cur_a = -1;
            }
        }
        const int span = best_b - best_a;
        if (span < kVoMinSpan) {
            return std::nullopt;
        }
        // 计算列均值特征（去除 DC 分量）并做粗到细 1D NCC（最大位移 ±110px）。
        std::vector<double> pa(static_cast<std::size_t>(span), 0.0);
        std::vector<double> pb(static_cast<std::size_t>(span), 0.0);
        for (int i = 0; i < span; ++i) {
            double sa = 0.0, sb = 0.0;
            for (int y = y0; y < y1; y += 2) {
                const std::size_t off = static_cast<std::size_t>(y) * kSideNormW + (best_a + i);
                sa += ga[off];
                sb += gb[off];
            }
            pa[i] = sa;
            pb[i] = sb;
        }
        const int max_lag = std::min(110, span / 3);
        auto ncc_at = [&](int lag) -> double {
            const int i0 = std::max(0, -lag);
            const int i1 = std::min(span, span - lag);
            const int n = i1 - i0;
            if (n < 60) return -1.0;
            double ma = 0.0, mb = 0.0;
            for (int i = i0; i < i1; ++i) {
                ma += pa[i];
                mb += pb[i + lag];
            }
            ma /= n;
            mb /= n;
            double num = 0.0, da = 0.0, db = 0.0;
            for (int i = i0; i < i1; ++i) {
                const double va = pa[i] - ma;
                const double vb = pb[i + lag] - mb;
                num += va * vb;
                da += va * va;
                db += vb * vb;
            }
            const double denom = std::sqrt(da * db);
            return (denom > 1e-6) ? (num / denom) : 0.0;
        };

        int best_lag = 0;
        double best_r = -1.0;
        for (int lag = -max_lag; lag <= max_lag; lag += 2) {
            const double r = ncc_at(lag);
            if (r > best_r) {
                best_r = r;
                best_lag = lag;
            }
        }
        for (int lag = std::max(-max_lag, best_lag - 2); lag <= std::min(max_lag, best_lag + 2); ++lag) {
            const double r = ncc_at(lag);
            if (r > best_r) {
                best_r = r;
                best_lag = lag;
            }
        }
        if (best_r < kVoMinResponse) {
            return std::nullopt;
        }
        const double scale_k = kSidePitchRoad / side_pitch_at(0.5 * (y0 + y1));
        return SideGroundShift{static_cast<double>(best_lag) * scale_k, 0.0, best_r};
    };

    const std::array<std::pair<int, int>, 2> primary_bands{{{320, 440}, {400, 500}}};
    std::vector<SideGroundShift> est;
    auto run_bands = [&](const auto& bands) {
        for (const auto& [y0, y1] : bands) {
            for (const auto& [x0, x1] : std::array<std::pair<int, int>, 2>{{{0, kSideCharX0}, {kSideCharX1, kSideNormW}}}) {
                if (auto e = band_estimate(y0, y1, x0, x1); e.has_value()) {
                    est.push_back(*e);
                }
            }
        }
    };
    run_bands(primary_bands);
    if (est.empty()) {
        const std::array<std::pair<int, int>, 1> fallback_bands{{{500, 620}}};
        run_bands(fallback_bands);
    }
    if (est.empty()) {
        return {};
    }
    std::sort(est.begin(), est.end(), [](const SideGroundShift& a, const SideGroundShift& b) {
        return a.dx < b.dx;
    });
    double total_w = 0.0;
    for (const auto& e : est) total_w += e.confidence;
    double acc = 0.0;
    double med_dx = est[est.size() / 2].dx;
    for (const auto& e : est) {
        acc += e.confidence;
        if (acc >= 0.5 * total_w) {
            med_dx = e.dx;
            break;
        }
    }
    double max_conf = 0.0;
    for (const auto& e : est) {
        if (std::abs(e.dx - med_dx) <= 3.0) {
            max_conf = std::max(max_conf, e.confidence);
        }
    }
    return SideGroundShift{med_dx, 0.0, max_conf};
}

// --- SideLegTrack ----------------------------------------------------------------------------------------------

void SideLegTrack::moved(double du) noexcept {
    s_ += du;
    walked_ += std::abs(du);
}

SideObserveInfo SideLegTrack::observe(const SideSight& sight, int step) {
    SideObserveInfo info{};
    if (!sight.road.has_value()) {
        return info;
    }
    const SideRoad& road = *sight.road;

    // 1. 砍树点沙土砖：先整体校正 s_，再更新/新增。
    const auto row_tiles = sight.tiles_on(1);
    std::vector<std::pair<double, SideTile>> seen;
    seen.reserve(row_tiles.size());
    for (const auto& t : row_tiles) {
        const double u = s_ + (t.x - kSideOx) * (kSidePitchRoad / side_pitch_at(t.y));
        seen.emplace_back(u, t);
    }
    const double fix = align_tiles(seen);
    if (std::abs(fix) > 1e-6) {
        s_ += fix;
        info.fix = std::round(fix * 10.0) / 10.0;
        info.has_fix = true;
    }
    for (const auto& [u0, t] : seen) {
        const double u = u0 + fix;
        SideTileRec* rec = nearest_tile(u);
        if (rec != nullptr && std::abs(rec->u - u) <= kTileMatchPx) {
            const int n = std::min(rec->n, kTileNMax - 1);
            rec->u = (rec->u * static_cast<double>(n) + u) / static_cast<double>(n + 1);
            rec->n += 1;
            rec->last_step = step;
            const char kc = t.kind.empty() ? 'f' : t.kind[0];
            if (rec->kinds.find(kc) == std::string::npos) {
                rec->kinds.push_back(kc);
            }
        } else if (rec == nullptr || std::abs(rec->u - u) > kTileNewGapPx) {
            const double first_f = (step > 0) ? fwd(u) : std::max(0.0, fwd(u));
            SideTileRec nr{};
            nr.u = u;
            nr.n = 1;
            nr.first_step = step;
            nr.last_step = step;
            nr.kinds.push_back(t.kind.empty() ? 'f' : t.kind[0]);
            nr.first_fwd = first_f;
            tiles_.push_back(std::move(nr));
        }
    }
    std::sort(tiles_.begin(), tiles_.end(), [](const SideTileRec& a, const SideTileRec& b) {
        return a.u < b.u;
    });

    // 2. 前方道路终点/拐角。
    const SideRoadEnd& e = road.end(ahead_ > 0 ? "right" : "left");
    if (e.x.has_value()) {
        const double u_end = s_ + (*e.x - kSideOx);
        if (e.reason == "edge" || e.reason == "hidden") {
            record_passes(u_end);
        }
        if (!e.turn.empty()) {
            const double tx = e.turn_x.value_or(*e.x);
            end_seen(s_ + (tx - kSideOx), e.turn, step);
        } else if (e.reason == "stop") {
            end_seen(u_end, "stop", step);
        }
        info.end_reason = e.reason;
        info.end_turn = e.turn;
        info.end_fwd = std::round(fwd(u_end));
    }

    // 3. 脚下竖路（正站在拐角上）。
    const double near_edge = (ahead_ > 0) ? (kSideCharX1 - kSideOx) : (kSideOx - kSideCharX0);
    const bool end_near = !e.x.has_value() ||
                          ((e.reason == "stop" || e.reason == "hidden" || e.reason == "none") &&
                           std::abs(*e.x - kSideOx) <= near_edge + kFeetEndPx);
    if (road.feet_turn.size() == 1 && end_near) {
        const std::string& kind = road.feet_turn[0];
        double u_feet = s_;
        if (const auto it = road.feet_x.find(kind); it != road.feet_x.end()) {
            u_feet = s_ + (it->second - kSideOx);
        }
        end_seen(u_feet, kind, step);
        info.feet_turn = kind;
        ends_.erase(
            std::remove_if(ends_.begin(), ends_.end(), [&](const SideEndRec& r) {
                if (r.kind != kind) return false;
                const double df = fwd(r.u) - fwd(u_feet);
                if (!(df > 0.0 && df <= kFeetAbsorbPx && std::abs(r.u - u_feet) > kEndMatchPx)) {
                    return false;
                }
                double min_dist = 1e18;
                for (const auto& o : r.obs) min_dist = std::min(min_dist, o.dist);
                return min_dist > kNearObsPx;
            }),
            ends_.end());
    }
    return info;
}

double SideLegTrack::align_tiles(const std::vector<std::pair<double, SideTile>>& seen) const {
    std::vector<const SideTileRec*> recs;
    for (const auto& r : tiles_) {
        if (!(r.kinds == "i" && r.n <= 2)) {
            recs.push_back(&r);
        }
    }
    if (seen.empty() || recs.empty()) {
        return 0.0;
    }
    std::vector<double> cands;
    for (const auto& [u, _] : seen) {
        for (const auto* r : recs) {
            if (std::abs(r->u - u) <= kShiftMaxPx) {
                cands.push_back(std::round((r->u - u) * 10.0) / 10.0);
            }
        }
    }
    std::sort(cands.begin(), cands.end());
    cands.erase(std::unique(cands.begin(), cands.end()), cands.end());

    bool has_best = false;
    std::tuple<int, int, double> best_key{};
    std::vector<std::pair<double, int>> best_res;
    for (double d : cands) {
        std::vector<std::pair<double, int>> res;
        int sum_n = 0;
        for (const auto& [u, _] : seen) {
            const SideTileRec* best_r = nullptr;
            double best_diff = 1e18;
            for (const auto* r : recs) {
                const double diff = std::abs(r->u - (u + d));
                if (diff < best_diff) {
                    best_diff = diff;
                    best_r = r;
                }
            }
            if (best_r != nullptr && best_diff <= kFixAgreePx) {
                res.emplace_back(best_r->u - u, best_r->n);
                sum_n += best_r->n;
            }
        }
        if (res.empty()) continue;
        const auto key = std::make_tuple(static_cast<int>(res.size()), sum_n, -std::abs(d));
        if (!has_best || key > best_key) {
            has_best = true;
            best_key = key;
            best_res = std::move(res);
        }
    }
    if (!has_best || best_res.empty()) {
        return 0.0;
    }
    if (best_res.size() >= 2) {
        double sum = 0.0;
        for (const auto& [r, _] : best_res) sum += r;
        return sum / static_cast<double>(best_res.size());
    }
    const auto [r, n] = best_res[0];
    return (n >= 2 && std::abs(r) <= kFixOneMaxPx) ? (0.5 * r) : 0.0;
}

SideTileRec* SideLegTrack::nearest_tile(double u) {
    SideTileRec* best = nullptr;
    double best_d = 1e18;
    for (auto& r : tiles_) {
        const double d = std::abs(r.u - u);
        if (d < best_d) {
            best_d = d;
            best = &r;
        }
    }
    return best;
}

void SideLegTrack::end_seen(double u, const std::string& kind, int step) {
    for (double v : vetoed_) {
        if (std::abs(u - v) <= kEndMatchPx) return;
    }
    if (std::abs(u) < kStartIgnorePx) return;

    const double dist = std::abs(u - s_);
    for (auto& r : ends_) {
        if (r.kind == kind && std::abs(r.u - u) <= kEndMatchPx + 0.25 * dist) {
            r.obs.push_back(SideEndRec::Obs{u, dist, step});
            std::vector<SideEndRec::Obs> sorted_obs = r.obs;
            std::sort(sorted_obs.begin(), sorted_obs.end(), [](const auto& a, const auto& b) {
                return a.dist < b.dist;
            });
            const std::size_t take = std::min<std::size_t>(3, sorted_obs.size());
            std::vector<double> us;
            us.reserve(take);
            for (std::size_t i = 0; i < take; ++i) us.push_back(sorted_obs[i].u);
            std::sort(us.begin(), us.end());
            r.u = (take % 2 == 1) ? us[take / 2] : 0.5 * (us[take / 2 - 1] + us[take / 2]);
            r.seen += 1;
            r.last_step = step;
            return;
        }
    }
    SideEndRec rec{};
    rec.u = u;
    rec.kind = kind;
    rec.seen = 1;
    rec.passes = 0;
    rec.obs.push_back(SideEndRec::Obs{u, dist, step});
    rec.last_step = step;
    ends_.push_back(std::move(rec));
}

void SideLegTrack::record_passes(double u_road) {
    for (auto& r : ends_) {
        if (fwd(u_road) - fwd(r.u) >= kSidePassMarginPx && fwd(r.u) > -kSidePassBehindPx) {
            r.passes += 1;
        }
    }
}

const SideEndRec* SideLegTrack::stop_at() const {
    std::vector<const SideEndRec*> cands;
    for (const auto& r : ends_) {
        if (r.ok() && fwd(r.u) > -kBehindOkPx) {
            cands.push_back(&r);
        }
    }
    if (cands.empty()) {
        const SideEndRec* best_back = nullptr;
        double best_f = -1e18;
        for (const auto& r : ends_) {
            if (r.ok() && r.kind != "stop" && fwd(r.u) > -kBehindFarPx) {
                if (fwd(r.u) > best_f) {
                    best_f = fwd(r.u);
                    best_back = &r;
                }
            }
        }
        if (best_back != nullptr) {
            cands.push_back(best_back);
        }
    }
    std::vector<const SideEndRec*> turns;
    for (const auto& r : ends_) {
        if (r.kind != "stop" && !r.overruled()) turns.push_back(&r);
    }
    const SideEndRec* best = nullptr;
    double best_f = 1e18;
    for (const auto* r : cands) {
        if (r->kind == "stop") {
            bool near_turn = false;
            for (const auto* t : turns) {
                if (std::abs(t->u - r->u) <= 2.0 * kEndMatchPx) {
                    near_turn = true;
                    break;
                }
            }
            if (near_turn) continue;
        }
        if (fwd(r->u) < best_f) {
            best_f = fwd(r->u);
            best = r;
        }
    }
    return best;
}

SideEndRec* SideLegTrack::stop_at_mut() {
    const SideEndRec* c = stop_at();
    return const_cast<SideEndRec*>(c);
}

std::pair<std::string, std::optional<double>> SideLegTrack::ahead_end(const SideSight& sight) const {
    if (!sight.road.has_value()) {
        return {"none", std::nullopt};
    }
    const SideRoadEnd& e = sight.road->end(ahead_ > 0 ? "right" : "left");
    if (!e.x.has_value()) {
        return {e.reason, std::nullopt};
    }
    return {e.reason, (*e.x - kSideOx) * static_cast<double>(ahead_)};
}

SideTileRec* SideLegTrack::target(const SideEndRec* limit, double back_px) {
    std::vector<double> corners;
    for (const auto& e : ends_) {
        if (e.kind != "stop" && !e.overruled()) corners.push_back(e.u);
    }
    SideTileRec* best = nullptr;
    double best_f = 1e18;
    for (auto& r : tiles_) {
        bool near_corner = false;
        for (double c : corners) {
            if (std::abs(r.u - c) <= kCornerNoTilePx) {
                near_corner = true;
                break;
            }
        }
        if (near_corner) continue;
        const double f = fwd(r.u);
        if (r.chopped || (r.n < 2 && !(f >= -back_px && f <= kNearOncePx))) {
            continue;
        }
        if (f < -back_px && !(r.first_fwd < -kBlindFirstPx && f >= -kBlindBackPx)) {
            continue;
        }
        if (limit != nullptr) {
            const double lim_f = fwd(limit->u) + (limit->kind == "stop" ? kEndTilePx : -30.0);
            if (f > lim_f) continue;
        }
        if (f < best_f) {
            best_f = f;
            best = &r;
        }
    }
    return best;
}

void SideLegTrack::veto(const SideEndRec& rec) {
    vetoed_.push_back(rec.u);
    ends_.erase(
        std::remove_if(ends_.begin(), ends_.end(), [&](const SideEndRec& r) {
            return r.kind == rec.kind && std::abs(r.u - rec.u) < 1e-6;
        }),
        ends_.end());
}

std::string SideLegTrack::summary() const {
    std::ostringstream oss;
    oss << "s=" << static_cast<int>(std::lround(s_)) << " 砖[";
    bool first = true;
    for (const auto& r : tiles_) {
        const double f = fwd(r.u);
        if (f < -400.0 || f > 1400.0) continue;
        if (!first) oss << ",";
        first = false;
        oss << static_cast<int>(std::lround(r.u - s_)) << (r.chopped ? "v" : "") << (r.n >= 2 ? "" : "?");
    }
    if (first) oss << "-";
    oss << "] 前方[";
    first = true;
    for (const auto& r : ends_) {
        if (!first) oss << ",";
        first = false;
        const char* zh = (r.kind == "up") ? "上拐" : (r.kind == "down" ? "下拐" : "尽头");
        oss << zh << static_cast<int>(std::lround(r.u - s_)) << "(见" << r.seen;
        if (r.passes > 0) oss << "越" << r.passes;
        oss << ")";
    }
    if (first) oss << "-";
    oss << "]";
    return oss.str();
}

void SideRouteState::reset_on_network_recovered() noexcept {
    track = SideLegTrack(ahead);
    walk_mark_base = 0.0;
    pending_turn.reset();
    turn_bad = 0;
    turn_d = 0.0;
    no_road = 0;
    last_skew.reset();
    yaw_flips = 0;
    last_rail = 0.0;
    stuck = 0;
    align_tries = 0;
    corner_tries = 0;
    end_waits = 0;
    // 故意保留 yaw_cal：会话级灵敏度标定在重连后继续有效（对齐 PR #1061）。
}

namespace {

// 仅 .cpp 内部使用的决策/步进常量（公共阈值统一复用 woodcut_side.hpp 中的 petit::nav::kSide*）。
constexpr double kSideYawTolDeg = 1.5;
constexpr double kSideYawAlignDeg = 1.0;
constexpr int kSideYawFlipGiveup = 3;
constexpr double kSideRailTolPx = 22.0;
constexpr double kSideRailFlipTolPx = 40.0;
constexpr int kSideAlignTries = 4;
constexpr double kSideCruisePx = 220.0;
constexpr double kSideCreepPx = 70.0;
constexpr double kSideWalkCapPx = 320.0;
constexpr double kSideCornerWalkCapPx = 200.0;
constexpr double kSideCornerShortPx = 60.0;
constexpr double kSideCornerNudgePx = 35.0;
constexpr int kSideCornerTries = 3;
constexpr double kSideBlindCornerPx = 320.0;
constexpr double kSideUnsureLookPx = 110.0;
constexpr double kSideStepFirstS = 0.20;
constexpr double kSideStepFixMinS = 0.22;
constexpr double kSideStepFixMoreS = 0.08;
constexpr double kSideStepOnPx = 60.0;
constexpr double kSideStepOnLoPx = 35.0;
constexpr double kSideStepOnHiPx = 95.0;
constexpr double kSideReturnTolPx = 20.0;
constexpr double kSideWalkDeadS = 0.08;
constexpr double kSideStandGlidePx = 16.0;
constexpr double kSideStuckMinS = 0.10;
constexpr double kSideStuckPx = 4.0;
constexpr int kSideStuckTries = 2;
constexpr double kSideStuckChopPx = 50.0;
constexpr double kSideLearnMinS = 0.35;
constexpr double kSideLearnMinFrac = 0.60;
constexpr double kSideLearnMaxStep = 0.15;

std::optional<double> side_grid_skew_deg(const ImageView& frame, const CoordMapper* mapper) {
    if (const auto est = estimate_route_yaw_deg(frame, mapper, /*clock_free=*/true); est.has_value()) {
        return est;
    }
    const auto sight = see_side_frame(frame);
    if (sight.road.has_value()) {
        return skew_from_side_slope(sight.road->k);
    }
    return std::nullopt;
}

class SideWoodRun {
public:
    SideWoodRun(TaskContext& c, const AutoWoodcuttingConfig& config)
        : ctx(c),
          cfg(config),
          joy(*c.touch, *c.mapper, *c.clock),
          safe(c.mapper->safe_rect()),
          width(c.mapper->frame_width()),
          height(c.mapper->frame_height()),
          scale(safe.h / 720.0),
          deadline(now() + 60.0 * cfg.effective_max_total_minutes()),
          state(config.tree_side == "right" ? -1 : +1) {
        joy.set_external_stop_probe([this] { return stopped(); });
    }

    bool run() {
        const std::string side_zh = (state.ahead > 0) ? "左" : "右";
        const std::string dir_zh = (state.ahead > 0) ? "右移" : "左移";
        petit::detail::emit_info(
            ctx,
            "白线路线 · 侧向平移：树在前进方向" + side_zh + "侧，沿路" + dir_zh +
                "巡走（支持超长直线段与闭环灵敏度自适应转向）。");
        petit::detail::emit_woodcutting_progress(ctx, 0, "confirmed");

        if (!startup()) {
            return finish_stop_if_deadline();
        }

        const int eff_max_steps = cfg.effective_max_steps();
        const int budget =
            cfg.max_steps_without_tree > 0 ? std::max(1, cfg.max_steps_without_tree) : 0;

        while (!stopped()) {
            const StepOutcome st = step();
            if (st == StepOutcome::Completed) {
                joy.release_all();
                return true;
            }
            if (st == StepOutcome::Failed) {
                joy.release_all();
                return false;
            }
            if (eff_max_steps > 0 && state.steps >= eff_max_steps) {
                joy.release_all();
                return complete("已达单趟最大步数保护上限（" + std::to_string(state.steps) + " 步）");
            }
            if (budget > 0 && (state.steps - state.chop_step) >= budget) {
                joy.release_all();
                return fail("连续 " + std::to_string(budget) +
                            " 步没有砍到树，自动砍树停止（共完成 " +
                            std::to_string(state.trees) + " 处砍树点）。");
            }
        }
        joy.release_all();
        return finish_stop_if_deadline();
    }

private:
    enum class StepOutcome { Continue, Completed, Failed };

    double now() const { return ctx.clock->now_s(); }
    bool stopped() const {
        return ctx.should_stop() || now() >= deadline || ctx.mapper->safe_rect() != safe ||
               ctx.mapper->frame_width() != width || ctx.mapper->frame_height() != height;
    }
    bool custom_deadline_reached() const {
        return cfg.custom_stop && !ctx.should_stop() && now() >= deadline &&
               ctx.mapper->safe_rect() == safe && ctx.mapper->frame_width() == width &&
               ctx.mapper->frame_height() == height;
    }
    bool finish_stop_if_deadline() {
        if (custom_deadline_reached()) {
            return complete("已达自定义最长时长");
        }
        return false;
    }
    void wait(double s) {
        if (s > 0.0 && !stopped()) {
            ctx.clock->sleep_s(s);
        }
    }
    Image capture() {
        if (stopped()) return {};
        auto f = ctx.frames->capture();
        if (!f.ok() || stopped() || f.value.width() != width || f.value.height() != height ||
            f.value.channels() < 3) {
            return {};
        }
        return std::move(f.value);
    }
    bool fail(std::string_view what) {
        if (!ctx.should_stop() && !custom_deadline_reached()) {
            petit::detail::emit_err(ctx, "白线砍树（侧向平移）：" + std::string(what));
        }
        return false;
    }
    bool complete(const std::string& reason) {
        if (ctx.should_stop()) return false;
        petit::detail::emit_ok(ctx, "白线砍树（侧向平移）：" + reason + "，完成 " +
                                 std::to_string(state.trees) + " 棵");
        return true;
    }

    void break_vo() {
        prev_frame_ = {};
        prev_sight_.reset();
        has_last_walk_ = false;
        last_walk_px_ = 0.0;
        last_walk_dur_ = 0.0;
    }

    int drag_yaw_deg(double deg, bool damped, std::optional<double> ppd_override = std::nullopt) {
        if (deg == 0.0) return 0;
        const auto ppd = state.yaw_cal.px_per_deg().has_value()
                             ? state.yaw_cal.px_per_deg()
                             : ppd_override;
        int dx = 0;
        if (ppd.has_value()) {
            const double gain = damped ? kYawAlignDamping : 1.0;
            const double step_deg =
                std::clamp(deg * gain, -kYawTurnStepMaxDeg, kYawTurnStepMaxDeg);
            dx = static_cast<int>(std::lround(step_deg * *ppd));
            if (damped) {
                const int cap = std::max(
                    220, static_cast<int>(std::lround(kYawTurnStepMaxDeg * *ppd)));
                dx = std::clamp(dx, -cap, cap);
                const int min_dx = std::clamp(static_cast<int>(std::lround(*ppd)), 6, 16);
                if (std::abs(dx) < min_dx) {
                    dx = (deg >= 0.0) ? min_dx : -min_dx;
                }
            }
        } else {
            dx = static_cast<int>(std::lround(deg * kYawUnscaledAlignPxPerDeg));
            dx = std::clamp(dx, -kYawProbeDx, kYawProbeDx);
            if (damped && std::abs(dx) < 12) {
                dx = (deg >= 0.0) ? 12 : -12;
            }
        }
        if (dx != 0) {
            joy.release_all(TouchReleaseReason::SharpTurn);
            const int chunks = std::clamp(
                static_cast<int>(std::ceil(std::abs(dx) / 140.0)), 1, 6);
            const double chunk_dx = static_cast<double>(dx) / static_cast<double>(chunks);
            for (int i = 0; i < chunks && !stopped(); ++i) {
                (void)joy.drag_camera(chunk_dx, 0.0, 6, 0.018, /*resume_move=*/false);
                wait(0.04);
            }
            wait(kYawCameraSettleS);
        }
        return dx;
    }

    void quarter_turn(int k) {
        auto skew_fn = [this](const ImageView& f) {
            return side_grid_skew_deg(f, ctx.mapper);
        };
        (void)turn_quarter_closed_loop(ctx, joy, k, state.yaw_cal, skew_fn);
        break_vo();
    }

    void align_grid_yaw(int max_iters = 6, double tol_deg = 4.0) {
        auto skew_fn = [this](const ImageView& f) {
            return side_grid_skew_deg(f, ctx.mapper);
        };
        (void)align_camera_to_line_closed_loop(ctx, joy, state.yaw_cal, skew_fn, max_iters, tol_deg);
        break_vo();
    }

    std::optional<double> sight_skew(const SideSight& s) const {
        if (!s.road.has_value()) return std::nullopt;
        return skew_from_side_slope(s.road->k);
    }

    void align_yaw(int max_iters = 5) {
        std::optional<double> prev_sk;
        std::optional<int> last_dx;
        std::optional<double> local_ppd;
        for (int it = 0; it < max_iters && !stopped(); ++it) {
            Image f = capture();
            if (f.empty()) break;
            const auto sg = see_side_frame(f.view());
            const auto sk = sight_skew(sg);
            if (!sk.has_value()) break;
            if (prev_sk.has_value() && last_dx.has_value()) {
                const double step_deg = unwrap_yaw_step_deg(*prev_sk, *sk, *last_dx);
                (void)state.yaw_cal.record(*last_dx, step_deg);
                if (!state.yaw_cal.px_per_deg().has_value() &&
                    static_cast<double>(*last_dx) * step_deg > 0.0 &&
                    std::abs(step_deg) >= kYawLocalSampleMinDeg) {
                    const double est = std::abs(static_cast<double>(*last_dx)) / std::abs(step_deg);
                    if (est >= kYawMinPxPerDeg && est <= kYawMaxPxPerDeg) {
                        local_ppd = est;
                    }
                }
            }
            prev_sk = *sk;
            if (std::abs(*sk) <= kSideYawAlignDeg) break;
            last_dx = drag_yaw_deg(*sk, /*damped=*/true, local_ppd);
            break_vo();
        }
        break_vo();
    }

    bool startup() {
        const bool live_runtime = (ctx.resolver != nullptr || ctx.coastal_ai != nullptr);
        if (live_runtime && !stopped()) {
            (void)lock_top_down_pitch(ctx, joy, 5);
            wait(0.15);
        }
        Image frame = capture();
        if (frame.empty()) {
            return fail("开局截图失败");
        }
        SideSight sight = see_side_frame(frame.view());
        for (int attempt = 0; attempt < 2 && !stopped(); ++attempt) {
            if (sight.road.has_value()) {
                const auto& e = sight.road->end(state.ahead > 0 ? "right" : "left");
                if (e.x.has_value() && (e.reason == "edge" || std::abs(*e.x - kSideOx) >= kSideTurnAheadPx)) {
                    break;
                }
            }
            if (detect_side_forward_road(frame.view())) {
                const int k = -state.ahead;
                petit::detail::emit_info(ctx, "侧向平移：开局检测到白线朝前方延伸，闭环旋转 90° 使镜头面向树侧");
                quarter_turn(k);
                break;
            }
            const auto yaw = estimate_route_yaw_deg(frame.view(), ctx.mapper, /*clock_free=*/true);
            if (!yaw.has_value() || std::abs(*yaw) <= 4.0) {
                break;
            }
            petit::detail::emit_info(ctx, "侧向平移：镜头与路网偏 " +
                                       std::to_string(static_cast<int>(std::lround(*yaw))) + "°，先闭环回正");
            align_grid_yaw(6, 4.0);
            frame = capture();
            if (frame.empty()) return fail("开局回正后截图失败");
            sight = see_side_frame(frame.view());
        }
        align_yaw(6);
        break_vo();
        return !stopped();
    }

    void walk_lateral(double px_screen) {
        auto& tr = state.track;
        if (px_screen * static_cast<double>(state.ahead) > 0.0) {
            double nearest_unsure = std::numeric_limits<double>::infinity();
            for (const auto& r : tr.tiles()) {
                const double f = tr.fwd(r.u);
                if (r.n < 2 && !r.chopped && f > kSideUnsureLookPx + 40.0) {
                    nearest_unsure = std::min(nearest_unsure, f);
                }
            }
            if (std::isfinite(nearest_unsure)) {
                px_screen = static_cast<double>(state.ahead) *
                            std::min(std::abs(px_screen), nearest_unsure - kSideUnsureLookPx);
            }
        }
        const double dist = std::abs(px_screen);
        if (dist < 4.0) return;
        const double angle = (px_screen >= 0.0) ? 0.0 : kPi;
        const double dur = std::clamp(
            kSideWalkDeadS + std::max(0.0, dist - kSideStandGlidePx) / lat_speed_, 0.08, 2.0);
        last_walk_s0_ = tr.s();
        last_walk_px_ = px_screen;
        last_walk_dur_ = dur;
        has_last_walk_ = true;
        (void)joy.step_move(angle, 0.85, dur, true);
        wait(0.08);
    }

    void step_vertical(double dy_up_pos, double lo = 0.10, double hi = 0.45) {
        if (std::abs(dy_up_pos) < 3.0) return;
        const double angle = (dy_up_pos > 0.0) ? (-kPi * 0.5) : (kPi * 0.5);
        const double dur = std::clamp(
            kSideWalkDeadS + std::abs(dy_up_pos) / vert_speed_, lo, hi);
        (void)joy.step_move(angle, 0.80, dur, true);
        wait(0.08);
    }

    void learn_speed(double measured_dx, bool vo_ok) {
        if (!has_last_walk_) return;
        has_last_walk_ = false;
        const double moved = std::abs(measured_dx);
        if (!vo_ok) {
            state.track.moved(last_walk_px_);
            return;
        }
        state.stuck = (last_walk_dur_ >= kSideStuckMinS && moved < kSideStuckPx) ? (state.stuck + 1) : 0;
        if (last_walk_dur_ < kSideLearnMinS || moved < kSideLearnMinFrac * std::abs(last_walk_px_)) {
            return;
        }
        const double sample =
            (moved - kSideStandGlidePx) / std::max(0.05, last_walk_dur_ - kSideWalkDeadS);
        const double old = lat_speed_;
        double next = 0.7 * old + 0.3 * sample;
        next = std::clamp(next, old * (1.0 - kSideLearnMaxStep), old * (1.0 + kSideLearnMaxStep));
        lat_speed_ = std::clamp(next, kSideLatSpeedMin, kSideLatSpeedMax);
    }

    void count_walked() {
        const double w = state.track.walked();
        state.no_tile_px += std::max(0.0, w - state.walk_mark_base);
        state.walk_mark_base = w;
    }

    bool return_to_road() {
        for (int i = 0; i < 6 && !stopped(); ++i) {
            Image f = capture();
            if (f.empty()) return false;
            const auto sg = see_side_frame(f.view());
            if (!sg.road.has_value()) {
                step_vertical(-60.0, 0.18, 0.35);
                wait(0.10);
                continue;
            }
            const double dy = sg.road->dy();
            if (std::abs(dy) <= kSideReturnTolPx) {
                break_vo();
                return true;
            }
            step_vertical(-dy, 0.10, 0.50);
            wait(0.10);
        }
        break_vo();
        return false;
    }

    StepOutcome chop_tile(SideTileRec* tile) {
        state.stuck = 0;
        // 向前靠向砍树砖（屏幕上方 = -kPi/2）
        (void)joy.step_move(-kPi * 0.5, 0.80, kSideStepFirstS, true);
        Image frame;
        double fix_min = kSideStepFixMinS;
        std::optional<double> last_off;
        for (int i = 0; i < 3 && !stopped(); ++i) {
            wait(0.12);
            frame = capture();
            if (frame.empty()) {
                fail("砍树前截图失败");
                return StepOutcome::Failed;
            }
            const auto sg = see_side_frame(frame.view());
            if (!sg.road.has_value()) break;
            const double off = sg.road->dy();
            if ((off >= kSideStepOnLoPx && off <= kSideStepOnHiPx) || i == 2) break;
            if (last_off.has_value() && std::abs(off - *last_off) < 5.0) {
                fix_min += kSideStepFixMoreS;
            }
            last_off = off;
            step_vertical(kSideStepOnPx - off, fix_min, 0.40);
        }
        if (frame.empty()) {
            frame = capture();
            if (frame.empty()) {
                fail("砍树前无法获取画面");
                return StepOutcome::Failed;
            }
        }
        if (cfg.chop_mode == "hold") {
            const int roi_x = std::clamp(width / 2 - static_cast<int>(160.0 * scale), 0, width);
            const int roi_y = std::clamp(height / 2 - static_cast<int>(180.0 * scale), 0, height);
            const Rect feedback_roi{
                roi_x,
                roi_y,
                std::clamp(static_cast<int>(320.0 * scale), 0, width - roi_x),
                std::clamp(static_cast<int>(300.0 * scale), 0, height - roi_y),
            };
            HoldChopOptions hold_opts{};
            hold_opts.duration_s = cfg.hold_chop_seconds;
            hold_opts.auto_eat = cfg.auto_eat;

            HoldChopCallbacks hold_cb{};
            hold_cb.is_stopped = [this]() { return stopped(); };
            hold_cb.capture_frame = [this]() { return capture(); };
            hold_cb.has_trunk = [](const ImageView&) { return true; };
            hold_cb.has_pickup_pill = [this](const ImageView& view) {
                if (!ctx.ocr || stopped()) return false;
                for (const Rect& box : PickupDetector::detect_dark_interact_pills(view, *ctx.mapper)) {
                    const auto hits = petit::detail::ocr_roi(ctx, view, box);
                    if (is_woodcut_interact_pill_allowed(hits, /*shake=*/false)) return true;
                }
                return false;
            };
            hold_cb.is_axe_ready = [](const ImageView&) { return true; };
            hold_cb.has_hit_feedback = [feedback_roi](const ImageView& before, const ImageView& after) {
                return detect_chop_hit_feedback(before, after, feedback_roi, false).hit;
            };
            hold_cb.is_low_stamina = [this](const ImageView& view) {
                if (!ctx.food) return false;
                const auto fs = ctx.food->inspect(view, *ctx.mapper);
                return fs.hunger_zero || fs.low_stamina_toast;
            };
            hold_cb.try_auto_eat = [this](Image& cur) {
                const auto eat = run_auto_eat(ctx, AutoEatConfig{}, true);
                if (eat.outcome != EatOutcome::AteRestored && eat.outcome != EatOutcome::NotNeeded) {
                    return false;
                }
                wait(0.10);
                Image next = capture();
                if (next.empty()) return false;
                cur = std::move(next);
                return true;
            };
            hold_cb.is_bag_full = [this](const ImageView& view) -> bool {
                return ctx.ocr != nullptr &&
                       petit::detail::find_ocr_roi(ctx,
                                                   view,
                                                   ctx.mapper->roi("center_toast"),
                                                   {"背包已满", "背包空间不足", "行囊已满"})
                           .has_value();
            };
            const auto hr = run_woodcut_hold_chop(ctx, joy, frame, hold_opts, hold_cb);
            if (!hr.ok()) {
                fail(hr.reason.empty() ? "长按挥斧中止" : hr.reason);
                return StepOutcome::Failed;
            }
        } else {
            for (int h = 0; h < cfg.hits_per_tree && !stopped(); ++h) {
                if (!joy.tap_slot("action_primary", 0.05)) {
                    fail("挥斧点击失败");
                    return StepOutcome::Failed;
                }
                wait(0.45);
            }
        }
        if (cfg.auto_pickup && ctx.ocr && !stopped()) {
            wait(0.12);
            Image pf = capture();
            if (!pf.empty()) {
                for (int p = 0; p < 3 && !stopped(); ++p) {
                    bool clicked = false;
                    for (const Rect& box : PickupDetector::detect_dark_interact_pills(pf.view(), *ctx.mapper)) {
                        const auto hits = petit::detail::ocr_roi(ctx, pf.view(), box);
                        if (is_woodcut_interact_pill_allowed(hits, /*shake=*/false)) {
                            (void)ctx.touch->click(box.x + box.w / 2, box.y + box.h / 2);
                            clicked = true;
                            wait(0.20);
                            break;
                        }
                    }
                    if (!clicked) break;
                    pf = capture();
                    if (pf.empty()) break;
                }
            }
        }

        if (tile != nullptr) tile->chopped = true;
        state.trees += 1;
        state.chop_step = state.steps;
        state.stuck = 0;
        petit::detail::emit_woodcutting_progress(ctx, state.trees, "confirmed");
        (void)return_to_road();
        const int eff_max_trees = cfg.effective_max_trees();
        if (eff_max_trees > 0 && state.trees >= eff_max_trees) {
            complete(cfg.custom_stop ? "已达到自定义砍树上限" : "已达到采集上限");
            return StepOutcome::Completed;
        }
        return StepOutcome::Continue;
    }

    StepOutcome do_turn(const SideEndRec& corner) {
        const int k = ((corner.kind == "up") ? -1 : +1) * state.ahead;
        state.corners += 1;
        state.stuck = 0;
        state.turn_d = corner.u - state.track.s();
        petit::detail::emit_info(
            ctx,
            "侧向平移：第 " + std::to_string(state.corners) + " 个拐角（" +
                (corner.kind == "up" ? "上拐" : "下拐") + "），闭环旋转 90°");
        state.pending_turn = SidePendingTurn{state.track, corner, k};
        state.turn_bad = 0;
        quarter_turn(k);
        state.track = SideLegTrack(state.ahead);
        state.walk_mark_base = 0.0;
        align_yaw(6);
        return StepOutcome::Continue;
    }

    StepOutcome verify_turn(bool ok) {
        if (ok) {
            state.pending_turn.reset();
            state.turn_bad = 0;
            wait(0.02);
            return StepOutcome::Continue;
        }
        state.turn_bad += 1;
        if (state.turn_bad < kSideTurnVerifyFrames) {
            wait(0.20);
            return StepOutcome::Continue;
        }
        const auto pt = *state.pending_turn;
        state.pending_turn.reset();
        state.turn_bad = 0;
        petit::detail::emit_warn(
            ctx,
            "侧向平移：转弯后连续 " + std::to_string(kSideTurnVerifyFrames) +
                " 帧脚下无前进白线，判定拐角误认，镜头转回 90°");
        state.corners = std::max(0, state.corners - 1);
        state.stuck = 0;
        quarter_turn(-pt.k);
        SideLegTrack restored = pt.old_track;
        if (std::abs(state.turn_d) <= 2.0 * kSideCornerTolPx + 20.0) {
            restored.veto(pt.corner);
        }
        state.track = std::move(restored);
        state.walk_mark_base = state.track.walked();
        align_yaw(6);
        return StepOutcome::Continue;
    }

    StepOutcome step() {
        Image frame = capture();
        if (frame.empty()) {
            fail("截图失败");
            return StepOutcome::Failed;
        }
        if (const auto nr = net_guard_.check_throttled(
                ctx, frame.view(), &joy, 2.0, /*require_visual_hint=*/true, /*unconditional_ocr_interval_s=*/8.0);
            !nr.ok_to_continue()) {
            return StepOutcome::Failed;
        } else if (nr.recovered()) {
            petit::detail::emit_info(ctx, "侧向平移：网络恢复后清理转弯/路线瞬态状态并重新对正镜头");
            (void)lock_top_down_pitch(ctx, joy, 4);
            state.reset_on_network_recovered();
            break_vo();
            align_yaw(6);
            return StepOutcome::Continue;
        }
        if (ctx.food) {
            const auto fs = ctx.food->inspect(frame.view(), *ctx.mapper);
            if (fs.hunger_zero || fs.low_stamina_toast) {
                if (!cfg.auto_eat) {
                    complete("体力不足且未开启自动补食，自动砍树停止");
                    return StepOutcome::Completed;
                }
                const auto eat = run_auto_eat(ctx, AutoEatConfig{}, true);
                if (eat.outcome != EatOutcome::AteRestored && eat.outcome != EatOutcome::NotNeeded) {
                    complete("体力不足且没有可吃的食物，自动砍树停止");
                    return StepOutcome::Completed;
                }
                break_vo();
                wait(0.10);
                frame = capture();
                if (frame.empty()) return StepOutcome::Failed;
            }
        }

        state.steps += 1;
        const SideSight sight = see_side_frame(frame.view());
        if (!prev_frame_.empty()) {
            double shift_x = 0.0;
            bool vo_ok = false;
            const auto gs = side_ground_shift(prev_frame_.view(), frame.view());
            if (gs.confidence > 0.0) {
                shift_x = -gs.dx;
                vo_ok = true;
            } else if (prev_sight_.has_value()) {
                std::vector<std::pair<double, double>> prev_pts;
                for (const auto& t : prev_sight_->tiles_on(1)) prev_pts.emplace_back(t.x, t.y);
                std::vector<std::pair<double, double>> cur_pts;
                for (const auto& t : sight.tiles_on(1)) cur_pts.emplace_back(t.x, t.y);
                const int dir = has_last_walk_ ? ((last_walk_px_ >= 0.0) ? +1 : -1) : 0;
                if (const auto ts = side_tile_shift(prev_pts, cur_pts, dir); ts.has_value()) {
                    shift_x = -(*ts);
                    vo_ok = true;
                }
            }
            if (vo_ok) {
                state.track.moved(shift_x);
            }
            learn_speed(shift_x, vo_ok);
        }
        prev_frame_ = std::move(frame);
        prev_sight_ = sight;

        (void)state.track.observe(sight, state.steps);
        count_walked();
        bool saw_tile_this_step = false;
        for (const auto& t : state.track.tiles()) {
            if (t.last_step == state.steps) {
                saw_tile_this_step = true;
                break;
            }
        }
        if (saw_tile_this_step) {
            state.no_tile_px = 0.0;
        } else if (state.no_tile_px > kSideNoTileStopPx) {
            complete("连续走了超过 32 格未见到砍树点，按路线走完处理");
            return StepOutcome::Completed;
        }

        const bool end_wait_kept_before = false;
        bool end_wait_kept = end_wait_kept_before;
        auto finish_decide = [&](StepOutcome out) {
            if (!end_wait_kept) state.end_waits = 0;
            return out;
        };

        // 0. 脚下无路
        if (!sight.road.has_value()) {
            state.no_road += 1;
            if (state.pending_turn.has_value()) {
                return finish_decide(verify_turn(false));
            }
            const auto* stop = state.track.stop_at();
            if (stop != nullptr && stop->kind != "stop") {
                const double fwd = state.track.fwd(stop->u);
                if (fwd >= -60.0 && fwd <= kSideBlindCornerPx && state.no_road <= kSideLostStop + 2) {
                    const double d = stop->u - state.track.s();
                    if (std::abs(d) <= 2.0 * kSideCornerTolPx) {
                        state.no_road = 0;
                        return finish_decide(do_turn(*stop));
                    }
                    walk_lateral(d);
                    return finish_decide(StepOutcome::Continue);
                }
            }
            if (state.no_road >= kSideLostStop) {
                fail("连续 " + std::to_string(state.no_road) + " 步未识别到脚下白线，已停止");
                return finish_decide(StepOutcome::Failed);
            }
            wait(0.20);
            return finish_decide(StepOutcome::Continue);
        }
        state.no_road = 0;
        const auto& road = *sight.road;

        // 1. 镜头偏角闭环回正
        if (const auto sk = sight_skew(sight); sk.has_value() && std::abs(*sk) > kSideYawTolDeg) {
            const bool flip = state.last_skew.has_value() && ((*sk) * (*state.last_skew) < 0.0);
            state.yaw_flips = flip ? (state.yaw_flips + 1) : 0;
            state.last_skew = *sk;
            if (state.yaw_flips < kSideYawFlipGiveup) {
                (void)drag_yaw_deg((*sk) * (flip ? 0.5 : 1.0), /*damped=*/true);
                break_vo();
                return finish_decide(StepOutcome::Continue);
            }
            state.yaw_flips = 0;
            state.last_skew.reset();
        } else {
            state.last_skew.reset();
            state.yaw_flips = 0;
        }

        // 2. 转弯后验证
        if (state.pending_turn.has_value()) {
            const auto& e = road.end(state.ahead > 0 ? "right" : "left");
            const bool ok =
                (e.x.has_value() && std::abs(*e.x - kSideOx) >= kSideTurnAheadPx) || e.reason == "edge";
            return finish_decide(verify_turn(ok));
        }

        // 3. 上下偏离白线回正（注意：按 PR #1038，不设单段 60 格距离上限）
        const double road_dy = road.dy();
        const double tol =
            (state.last_rail != 0.0 && state.last_rail * road_dy < 0.0) ? kSideRailFlipTolPx : kSideRailTolPx;
        if (std::abs(road_dy) > tol) {
            step_vertical(-road_dy, 0.10, 0.45);
            break_vo();
            state.last_rail = road_dy;
            return finish_decide(StepOutcome::Continue);
        }
        state.last_rail = 0.0;

        // 4. 砍树点对准与挥斧
        const auto* stop = state.track.stop_at();
        auto* tgt = state.track.target(stop, kSideBackPx);
        if (tgt != nullptr) {
            const double d = tgt->u - state.track.s();
            if (std::abs(d) <= kSideAlignTolPx ||
                (state.align_tries >= kSideAlignTries && std::abs(d) <= kSideAlignAcceptPx) ||
                (state.stuck >= kSideStuckTries && std::abs(d) <= kSideStuckChopPx)) {
                state.align_tries = 0;
                state.stuck = 0;
                return finish_decide(chop_tile(tgt));
            }
            if (std::abs(d) <= 2.0 * kSideAlignAcceptPx) {
                state.align_tries += 1;
                if (state.align_tries > kSideAlignTries + 2) {
                    tgt->chopped = true;
                    state.align_tries = 0;
                    return finish_decide(StepOutcome::Continue);
                }
            }
            walk_lateral(std::clamp(d, -kSideWalkCapPx, kSideWalkCapPx));
            return finish_decide(StepOutcome::Continue);
        }
        state.align_tries = 0;

        // 5. 拐角或尽头
        if (stop != nullptr) {
            const double d = stop->u - state.track.s();
            if (stop->kind == "stop") {
                const auto [reason, far] = state.track.ahead_end(sight);
                const bool goes_on =
                    (reason == "edge") ||
                    (far.has_value() && *far > state.track.fwd(stop->u) + kSidePassMarginPx);
                if (state.track.fwd(stop->u) <= kSideEndNearPx &&
                    stop->seen >= kSideEndConfirm && !goes_on) {
                    complete("走到路线尽头");
                    return finish_decide(StepOutcome::Completed);
                }
                if (goes_on && state.track.fwd(stop->u) <= kSideEndNearPx) {
                    walk_lateral(kSideCreepPx * static_cast<double>(state.ahead));
                    return finish_decide(StepOutcome::Continue);
                }
                if (state.track.fwd(stop->u) > kSideEndNearPx - 40.0) {
                    const double step_px =
                        d - (kSideEndNearPx - 60.0) * static_cast<double>(state.ahead);
                    walk_lateral(std::clamp(step_px, -kSideWalkCapPx, kSideWalkCapPx));
                    return finish_decide(StepOutcome::Continue);
                }
                state.end_waits += 1;
                if (state.end_waits > kSideEndWaitMax) {
                    state.end_waits = 0;
                    walk_lateral(kSideCreepPx * static_cast<double>(state.ahead));
                    return finish_decide(StepOutcome::Continue);
                }
                end_wait_kept = true;
                wait(0.15);
                return finish_decide(StepOutcome::Continue);
            }

            const bool feet_has_kind =
                std::find(road.feet_turn.begin(), road.feet_turn.end(), stop->kind) != road.feet_turn.end();
            if (state.stuck >= kSideStuckTries && feet_has_kind &&
                std::abs(d) <= 3.0 * kSideCornerTolPx + 60.0) {
                state.stuck = 0;
                state.corner_tries = 0;
                return finish_decide(do_turn(*stop));
            }
            std::optional<double> fx;
            if (feet_has_kind) {
                if (const auto it = road.feet_x.find(stop->kind); it != road.feet_x.end()) {
                    fx = it->second;
                }
            }
            if (fx.has_value() && std::abs(d) <= 3.0 * kSideCornerTolPx + 60.0) {
                const double dx = *fx - kSideOx;
                if (std::abs(dx) <= kSideCornerTolPx || state.corner_tries >= kSideCornerTries) {
                    state.corner_tries = 0;
                    return finish_decide(do_turn(*stop));
                }
                state.corner_tries += 1;
                walk_lateral(dx);
                return finish_decide(StepOutcome::Continue);
            }
            if (std::abs(d) <= kSideCornerTolPx) {
                if (state.corner_tries >= kSideCornerTries) {
                    state.corner_tries = 0;
                    return finish_decide(do_turn(*stop));
                }
                state.corner_tries += 1;
                walk_lateral(kSideCornerNudgePx * static_cast<double>(state.ahead));
                return finish_decide(StepOutcome::Continue);
            }
            const double go =
                (std::abs(d) > 2.0 * kSideCornerShortPx)
                    ? (d - kSideCornerShortPx * static_cast<double>(state.ahead))
                    : d;
            walk_lateral(std::clamp(go, -kSideCornerWalkCapPx, kSideCornerWalkCapPx));
            return finish_decide(StepOutcome::Continue);
        }
        state.corner_tries = 0;

        // 6. 单次看到的拐角候选：靠过去再看一眼
        SideEndRec* best_unsure = nullptr;
        double best_unsure_dist = std::numeric_limits<double>::infinity();
        for (auto& e : state.track.ends()) {
            if (!e.unsure() || e.kind == "stop" || e.looks >= kSideUnsureLooks) continue;
            const double f = state.track.fwd(e.u);
            if (f >= -150.0 && f <= kSideCruisePx + 100.0 && std::abs(f) < best_unsure_dist) {
                best_unsure_dist = std::abs(f);
                best_unsure = &e;
            }
        }
        if (best_unsure != nullptr) {
            const double d = best_unsure->u - state.track.s();
            if (std::abs(d) <= kSideCornerTolPx) {
                best_unsure->looks += 1;
                wait(0.15);
                return finish_decide(StepOutcome::Continue);
            }
            walk_lateral(std::clamp(d, -kSideWalkCapPx, kSideWalkCapPx));
            return finish_decide(StepOutcome::Continue);
        }

        // 7. 巡航推进
        const auto [reason, far] = state.track.ahead_end(sight);
        if ((reason == "hidden" || reason == "stop" || reason == "none") &&
            (!far.has_value() || *far < kSideCruisePx + 100.0)) {
            const double step_px =
                (!far.has_value() || *far < 160.0) ? kSideCreepPx : std::max(kSideCreepPx, *far - 120.0);
            walk_lateral(step_px * static_cast<double>(state.ahead));
            return finish_decide(StepOutcome::Continue);
        }
        walk_lateral(kSideCruisePx * static_cast<double>(state.ahead));
        return finish_decide(StepOutcome::Continue);
    }

    TaskContext& ctx;
    const AutoWoodcuttingConfig& cfg;
    VirtualJoystick joy;
    Rect safe;
    int width = 0;
    int height = 0;
    double scale = 1.0;
    double deadline = 0.0;
    NetworkReconnectGuard net_guard_{};
    SideRouteState state;
    double lat_speed_ = kSideLatSpeedInit;
    double vert_speed_ = kSideVertSpeedInit;
    Image prev_frame_;
    std::optional<SideSight> prev_sight_;
    bool has_last_walk_ = false;
    double last_walk_s0_ = 0.0;
    double last_walk_px_ = 0.0;
    double last_walk_dur_ = 0.0;
};

} // namespace

bool run_woodcut_side_route(TaskContext& ctx, const AutoWoodcuttingConfig& cfg) {
    if (!ctx.frames || !ctx.touch || !ctx.mapper || !ctx.clock || ctx.should_stop()) {
        return false;
    }
    SideWoodRun runner(ctx, cfg);
    return runner.run();
}

} // namespace petit::nav
