#include "petit/six_pond.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <numbers>
#include <numeric>
#include <utility>
#include <vector>

#include "petit/common/math/stats.hpp"
#include "petit/common/vision/color.hpp"
#include "petit/coastal_contour.hpp"
#include "petit/virtual_joystick.hpp"
#include "petit/water_vision.hpp"

namespace petit::six_pond {

namespace {

constexpr double kPi = std::numbers::pi;
constexpr double kRadToDeg = 180.0 / kPi;
constexpr double kDegToRad = kPi / 180.0;
constexpr double kGroundPerspectiveP = 0.00076;
constexpr double kGroundAspectY = 0.78;

struct Frame720View {
    Image owned;
    ImageView view;

    [[nodiscard]] bool empty() const noexcept { return view.empty(); }
};

Frame720View ensure_720_view(const ImageView& frame_bgr) {
    Frame720View out{};
    if (frame_bgr.empty()) {
        return out;
    }
    if (frame_bgr.width() == kRefWidth && frame_bgr.height() == kRefHeight && frame_bgr.channels() == 3) {
        out.view = frame_bgr;
        return out;
    }
    out.owned = normalize_frame_to_720(frame_bgr);
    out.view = out.owned.view();
    return out;
}

// 3x3 可分离高斯平滑（sigma ≈ 0.85），用于掩膜与灰度边线降噪。
std::vector<float> gaussian_blur_3x3(const std::vector<float>& src, int w, int h) {
    static constexpr std::array<float, 3> kK = {0.25f, 0.50f, 0.25f};
    const std::size_t n = static_cast<std::size_t>(w) * static_cast<std::size_t>(h);
    std::vector<float> tmp(n, 0.0f);
    std::vector<float> dst(n, 0.0f);
    for (int y = 0; y < h; ++y) {
        const std::size_t row_off = static_cast<std::size_t>(y) * static_cast<std::size_t>(w);
        for (int x = 0; x < w; ++x) {
            const int xm = std::max(0, x - 1);
            const int xp = std::min(w - 1, x + 1);
            tmp[row_off + static_cast<std::size_t>(x)] =
                kK[0] * src[row_off + static_cast<std::size_t>(xm)] +
                kK[1] * src[row_off + static_cast<std::size_t>(x)] +
                kK[2] * src[row_off + static_cast<std::size_t>(xp)];
        }
    }
    for (int y = 0; y < h; ++y) {
        const int ym = std::max(0, y - 1);
        const int yp = std::min(h - 1, y + 1);
        const std::size_t dst_off = static_cast<std::size_t>(y) * static_cast<std::size_t>(w);
        const std::size_t r0 = static_cast<std::size_t>(ym) * static_cast<std::size_t>(w);
        const std::size_t r1 = static_cast<std::size_t>(y) * static_cast<std::size_t>(w);
        const std::size_t r2 = static_cast<std::size_t>(yp) * static_cast<std::size_t>(w);
        for (int x = 0; x < w; ++x) {
            const std::size_t ux = static_cast<std::size_t>(x);
            dst[dst_off + ux] = kK[0] * tmp[r0 + ux] + kK[1] * tmp[r1 + ux] + kK[2] * tmp[r2 + ux];
        }
    }
    return dst;
}

struct OrthoYawVoteResult {
    bool ok = false;
    double yaw_deg = 0.0;   // (-45°, +45°]
    double confidence = 0.0; // [0, 1] 峰值集中度
};

// 零固定色值正交边线航向估计：
// - is_binary_mask=true（water_mask / white_line_mask）：掩膜值固定在 {0,255}，与光照/季节完全无关；
// - is_binary_mask=false（自适应灰度兜底）：按当前帧梯度的 P85/P95 分位数自适应设门限并归一化权重，
//   彻底消除固定梯度门限 (<28) 在暗夜失效与高白雪地失真的问题。
OrthoYawVoteResult estimate_channel_orthogonal_yaw(const std::vector<float>& chan,
                                                   int w,
                                                   int h,
                                                   bool is_binary_mask) {
    OrthoYawVoteResult out{};
    if (w < 16 || h < 16 || chan.size() != static_cast<std::size_t>(w) * static_cast<std::size_t>(h)) {
        return out;
    }
    const auto smooth = gaussian_blur_3x3(chan, w, h);

    struct RawGrad {
        int x = 0;
        int y = 0;
        double gx = 0.0;
        double gy = 0.0;
        double mag = 0.0;
    };
    std::vector<RawGrad> grads;
    grads.reserve(static_cast<std::size_t>(w) * static_cast<std::size_t>(h) / 4u);
    std::vector<float> nonzero_mags;
    if (!is_binary_mask) {
        nonzero_mags.reserve(static_cast<std::size_t>(w) * static_cast<std::size_t>(h) / 4u);
    }

    for (int y = 2; y + 2 < h; ++y) {
        for (int x = 2; x + 2 < w; ++x) {
            const auto at = [&](int sx, int sy) -> float {
                return smooth[static_cast<std::size_t>(sy) * static_cast<std::size_t>(w) +
                              static_cast<std::size_t>(sx)];
            };
            const double gx =
                (-at(x - 1, y - 1) - 2.0 * at(x - 1, y) - at(x - 1, y + 1)) +
                (at(x + 1, y - 1) + 2.0 * at(x + 1, y) + at(x + 1, y + 1));
            const double gy =
                (-at(x - 1, y - 1) - 2.0 * at(x, y - 1) - at(x + 1, y - 1)) +
                (at(x - 1, y + 1) + 2.0 * at(x, y + 1) + at(x + 1, y + 1));
            const double mag = std::hypot(gx, gy);
            if (is_binary_mask) {
                if (mag < 40.0) continue;
                grads.push_back(RawGrad{x, y, gx, gy, mag});
            } else {
                if (mag < 4.0) continue;
                grads.push_back(RawGrad{x, y, gx, gy, mag});
                nonzero_mags.push_back(static_cast<float>(mag));
            }
        }
    }

    if (grads.size() < 45u) {
        return out;
    }

    double mag_thr = 40.0;
    double mag_scale = 255.0;
    if (!is_binary_mask) {
        if (nonzero_mags.size() < 45u) {
            return out;
        }
        const std::size_t p85_idx = static_cast<std::size_t>(0.85 * static_cast<double>(nonzero_mags.size() - 1u));
        const std::size_t p95_idx = static_cast<std::size_t>(0.95 * static_cast<double>(nonzero_mags.size() - 1u));
        std::nth_element(nonzero_mags.begin(), nonzero_mags.begin() + static_cast<std::ptrdiff_t>(p85_idx),
                         nonzero_mags.end());
        const double p85 = static_cast<double>(nonzero_mags[p85_idx]);
        std::nth_element(nonzero_mags.begin() + static_cast<std::ptrdiff_t>(p85_idx),
                         nonzero_mags.begin() + static_cast<std::ptrdiff_t>(p95_idx), nonzero_mags.end());
        const double p95 = static_cast<double>(nonzero_mags[p95_idx]);
        // 纯平坦纯色画面拒收；只要存在有效结构对比（即使暗夜微弱对比 p95>=8）即可自适应归一化。
        if (p95 < 8.0) {
            return out;
        }
        mag_thr = std::max(8.0, p85);
        mag_scale = std::max(p95, mag_thr * 1.25);
    }

    struct EdgeVote {
        double deg = 0.0;
        double weight = 0.0;
    };
    std::vector<EdgeVote> votes;
    votes.reserve(grads.size());
    double total_weight = 0.0;

    for (const auto& g : grads) {
        if (g.mag < mag_thr) {
            continue;
        }
        const double b = static_cast<double>(g.y) * 2.0;
        const double s = 1.0 + kGroundPerspectiveP * (b - 360.0);
        const double inv_s = 1.0 / std::max(0.25, s);
        const double inv_s2 = inv_s * inv_s;
        const double tx = -g.gy;
        const double ty = g.gx;
        const double a = static_cast<double>(g.x) * 2.0;
        const double fx = tx * inv_s - (a - 468.0) * kGroundPerspectiveP * ty * inv_s2;
        const double fy = (ty / kGroundAspectY) * inv_s2;
        if (std::hypot(fx, fy) < 1e-6) {
            continue;
        }
        const double deg = std::atan2(fy, fx) * kRadToDeg;
        const double wt = std::min(g.mag / mag_scale, 1.5);
        votes.push_back(EdgeVote{deg, wt});
        total_weight += wt;
    }

    if (votes.size() < 45u || total_weight < 24.0) {
        return out;
    }

    std::array<double, 90> hist{};
    for (const auto& v : votes) {
        double norm_deg = std::fmod(v.deg + 45.0, 90.0);
        if (norm_deg < 0.0) norm_deg += 90.0;
        const int center_b = static_cast<int>(std::floor(norm_deg));
        for (int off = -5; off <= 5; ++off) {
            const int b = (center_b + off + 90) % 90;
            double diff = norm_deg - static_cast<double>(b);
            if (diff > 45.0) diff -= 90.0;
            else if (diff < -45.0) diff += 90.0;
            const double ad = std::abs(diff);
            if (ad < 5.0) {
                hist[static_cast<std::size_t>(b)] += (1.0 - ad / 5.0) * v.weight;
            }
        }
    }

    int best_bin = 0;
    double best_score = hist[0];
    for (int b = 1; b < 90; ++b) {
        if (hist[static_cast<std::size_t>(b)] > best_score) {
            best_score = hist[static_cast<std::size_t>(b)];
            best_bin = b;
        }
    }

    const double base_deg = static_cast<double>(best_bin - 45);
    double near_sum = 0.0;
    double weighted_diff = 0.0;
    for (const auto& v : votes) {
        double diff = std::fmod(v.deg - base_deg + 45.0, 90.0);
        if (diff < 0.0) diff += 90.0;
        diff -= 45.0;
        if (std::abs(diff) < 3.2) {
            near_sum += v.weight;
            weighted_diff += diff * v.weight;
        }
    }
    const double ratio = near_sum / std::max(1e-9, total_weight);
    if (ratio < 0.30) {
        return out;
    }

    double angle = base_deg + (weighted_diff / std::max(1e-9, near_sum));
    angle = std::fmod(angle + 45.0, 90.0);
    if (angle < 0.0) angle += 90.0;
    angle -= 45.0;
    out.ok = true;
    out.yaw_deg = angle;
    out.confidence = std::clamp(ratio, 0.0, 1.0);
    return out;
}

// 从任意 16:9 掩膜裁剪 [172..1108, 90..636] 并缩放到 468x273 单通道浮点数组，用于正交边线航向投票。
OrthoYawVoteResult estimate_mask_orthogonal_yaw(const ImageView& mask) {
    if (mask.empty() || !is_supported_aspect(mask.width(), mask.height())) {
        return {};
    }
    const int mw = mask.width();
    const int mh = mask.height();
    const int x0 = std::clamp((172 * mw) / kRefWidth, 0, mw - 1);
    const int y0 = std::clamp((90 * mh) / kRefHeight, 0, mh - 1);
    const int cw = std::clamp((936 * mw) / kRefWidth, 1, mw - x0);
    const int ch_h = std::clamp((546 * mh) / kRefHeight, 1, mh - y0);
    const ImageView crop = mask.subview(Rect{x0, y0, cw, ch_h});
    const Image resampled =
        (cw == 468 && ch_h == 273) ? Image::from_view(crop) : resize(crop, 468, 273, InterpMode::Bilinear);
    if (resampled.empty()) {
        return {};
    }
    const int w = resampled.width();
    const int h = resampled.height();
    const int ch = resampled.channels();
    std::vector<float> buf(static_cast<std::size_t>(w) * static_cast<std::size_t>(h), 0.0f);
    for (int y = 0; y < h; ++y) {
        const std::uint8_t* row = resampled.row(y);
        const std::size_t off = static_cast<std::size_t>(y) * static_cast<std::size_t>(w);
        for (int x = 0; x < w; ++x) {
            buf[off + static_cast<std::size_t>(x)] =
                static_cast<float>(row[static_cast<std::size_t>(x) * static_cast<std::size_t>(ch)]);
        }
    }
    return estimate_channel_orthogonal_yaw(buf, w, h, /*is_binary_mask=*/true);
}

// 计算任意 16:9 水体掩膜在 720p 矩形框内的非零像素占比。
double mask_rect_ratio_720(const ImageView& water_mask, int x0_720, int y0_720, int x1_720, int y1_720) noexcept {
    if (water_mask.empty()) {
        return 0.0;
    }
    const int mw = water_mask.width();
    const int mh = water_mask.height();
    const int mch = water_mask.channels();
    const int x0 = std::clamp((x0_720 * mw) / kRefWidth, 0, mw);
    const int x1 = std::clamp((x1_720 * mw) / kRefWidth, 0, mw);
    const int y0 = std::clamp((y0_720 * mh) / kRefHeight, 0, mh);
    const int y1 = std::clamp((y1_720 * mh) / kRefHeight, 0, mh);
    if (x1 <= x0 || y1 <= y0) {
        return 0.0;
    }
    std::int64_t nz = 0;
    const std::int64_t tot = static_cast<std::int64_t>(x1 - x0) * static_cast<std::int64_t>(y1 - y0);
    for (int y = y0; y < y1; ++y) {
        const std::uint8_t* row = water_mask.row(y);
        for (int x = x0; x < x1; ++x) {
            if (row[static_cast<std::size_t>(x) * static_cast<std::size_t>(mch)] > 0u) {
                ++nz;
            }
        }
    }
    return static_cast<double>(nz) / static_cast<double>(tot);
}

} // namespace

// ============================================================================
// 公开全天候零固定色值视觉与几何算子实现
// ============================================================================

bool is_supported_aspect(int width, int height) noexcept {
    if (width <= 0 || height <= 0) {
        return false;
    }
    const std::int64_t diff = std::abs(9LL * static_cast<std::int64_t>(width) -
                                       16LL * static_cast<std::int64_t>(height));
    return diff <= 16LL;
}

Image normalize_frame_to_720(const ImageView& frame_bgr) {
    if (frame_bgr.empty()) {
        return {};
    }
    if (frame_bgr.width() == kRefWidth && frame_bgr.height() == kRefHeight && frame_bgr.channels() == 3) {
        return Image::from_view(frame_bgr);
    }
    const Image bgr = (frame_bgr.channels() == 3) ? Image::from_view(frame_bgr) : to_bgr24(frame_bgr);
    if (bgr.empty()) {
        return {};
    }
    if (bgr.width() == kRefWidth && bgr.height() == kRefHeight) {
        return bgr;
    }
    const InterpMode mode =
        (bgr.width() > kRefWidth || bgr.height() > kRefHeight) ? InterpMode::Area : InterpMode::Bilinear;
    return resize(bgr.view(), kRefWidth, kRefHeight, mode);
}

bool fish_belongs_to_pond(std::string_view pond_id, double cx_720, double cy_720) noexcept {
    const auto side_opt = target_side_for_pond(pond_id);
    if (!side_opt.has_value() || !std::isfinite(cx_720) || !std::isfinite(cy_720)) {
        return false;
    }
    const int side = *side_opt;
    if (side == 0) {
        return (cy_720 > 85.0 && cy_720 < 390.0 && cx_720 > 85.0 && cx_720 < 729.0);
    }
    if (side < 0) {
        return (cy_720 > 80.0 && cy_720 < 447.0 &&
                cx_720 > (140.0 + 0.37 * (435.0 - cy_720)) && cx_720 < 600.0);
    }
    return (cy_720 > 110.0 && cy_720 < 447.0 &&
            cx_720 >= 600.0 && cx_720 < (1160.0 - 0.36 * (435.0 - cy_720)));
}

bool fish_belongs_to_pond_with_bias(std::string_view pond_id,
                                    double cx_720,
                                    double cy_720,
                                    double yaw_bias_deg) noexcept {
    if (!std::isfinite(cx_720) || !std::isfinite(cy_720) || !std::isfinite(yaw_bias_deg)) {
        return false;
    }
    if (yaw_bias_deg > 5.0 && target_side_for_pond(pond_id) == std::optional<int>(1)) {
        const double t = std::clamp(yaw_bias_deg / 37.0, 0.0, 1.35);
        const double min_x_0 = 600.0;
        const double min_x_37 = 290.0 + 0.82 * std::max(0.0, cy_720 - 140.0);
        const double min_x = min_x_0 + t * (min_x_37 - min_x_0);

        const double max_x_0 = 1160.0 - 0.36 * (435.0 - cy_720);
        const double max_x_37 = std::min(960.0, 740.0 + 1.30 * std::max(0.0, cy_720 - 100.0));
        const double max_x = max_x_0 + t * (max_x_37 - max_x_0);

        return (cy_720 > 100.0 && cy_720 < 455.0 && cx_720 >= min_x && cx_720 < max_x);
    }
    if (yaw_bias_deg < -5.0 && target_side_for_pond(pond_id) == std::optional<int>(-1)) {
        // R37：左池（A3/B3）-37° 逆时针偏镜与右池 +37° 关于 x=640 严格水平镜像，同时严防误收右侧邻池鱼影。
        const double t = std::clamp(-yaw_bias_deg / 37.0, 0.0, 1.35);
        const double min_x_0 = 140.0 + 0.37 * (435.0 - cy_720);
        const double min_x_m37 = std::max(220.0, 500.0 - 1.30 * std::max(0.0, cy_720 - 100.0));
        const double min_x = min_x_0 + t * (min_x_m37 - min_x_0);

        const double max_x_0 = 600.0;
        const double max_x_m37 = 990.0 - 0.82 * std::max(0.0, cy_720 - 140.0);
        const double max_x = max_x_0 + t * (max_x_m37 - max_x_0);

        return (cy_720 > 95.0 && cy_720 < 455.0 && cx_720 >= min_x && cx_720 < max_x);
    }
    return fish_belongs_to_pond(pond_id, cx_720, cy_720);
}

WaterFractions compute_station_water_fractions(const ImageView& water_mask,
                                               const SixPondStation& station) noexcept {
    WaterFractions out{};
    if (water_mask.empty() || !is_supported_aspect(water_mask.width(), water_mask.height())) {
        return out;
    }
    if (station.is_double()) {
        // 兼容抬高池前混凝土墙遮挡：分别在低池带与中上高池带取最大值。
        out.left = std::max(mask_rect_ratio_720(water_mask, 298, 218, 554, 415),
                            mask_rect_ratio_720(water_mask, 298, 108, 554, 308));
        out.right = std::max(mask_rect_ratio_720(water_mask, 726, 218, 982, 415),
                             mask_rect_ratio_720(water_mask, 726, 108, 982, 308));
    } else {
        out.left = mask_rect_ratio_720(water_mask, 220, 150, 670, 336);
        out.right = std::max(mask_rect_ratio_720(water_mask, 854, 218, 982, 415),
                             mask_rect_ratio_720(water_mask, 740, 104, 1000, 250));
    }
    return out;
}

bool is_valid_station_water(const SixPondStation& station, WaterFractions f) noexcept {
    if (station.is_double()) {
        return std::min(f.left, f.right) >= 0.35;
    }
    return (f.left >= 0.20) && (f.right < 0.25);
}

// ============================================================================
// 320x180 水体距离场（EDT/SDF）实现
// ============================================================================

SixPondWaterSdf compute_water_sdf_small(const ImageView& water_mask) noexcept {
    SixPondWaterSdf sdf{};
    if (water_mask.empty() || !is_supported_aspect(water_mask.width(), water_mask.height())) {
        return sdf;
    }
    constexpr int kW = SixPondWaterSdf::kW;
    constexpr int kH = SixPondWaterSdf::kH;
    constexpr float kInf = 1e6f;
    constexpr float kDiag = 1.41421356f;

    sdf.dist_small.assign(static_cast<std::size_t>(kW * kH), 0.0f);
    const int mw = water_mask.width();
    const int mh = water_mask.height();
    const int mch = water_mask.channels();

    for (int y = 0; y < kH; ++y) {
        const int sy = std::clamp((y * mh + mh / 2) / kH, 0, mh - 1);
        const std::uint8_t* row = water_mask.row(sy);
        const std::size_t off = static_cast<std::size_t>(y) * static_cast<std::size_t>(kW);
        for (int x = 0; x < kW; ++x) {
            const int sx = std::clamp((x * mw + mw / 2) / kW, 0, mw - 1);
            const bool is_water = (row[static_cast<std::size_t>(sx) * static_cast<std::size_t>(mch)] > 0u);
            if (is_water && x > 0 && x + 1 < kW && y > 0 && y + 1 < kH) {
                sdf.dist_small[off + static_cast<std::size_t>(x)] = kInf;
            } else if (is_water) {
                // 贴近图像边界的水体至少与画面边保持 1 small-px 边界约束
                sdf.dist_small[off + static_cast<std::size_t>(x)] = 1.0f;
            }
        }
    }

    // 两遍扫描 1-sqrt(2) Chamfer 距离变换（O(W*H)，57.6k 像素，CPU <0.25ms）。
    for (int y = 1; y + 1 < kH; ++y) {
        const std::size_t cur_row = static_cast<std::size_t>(y) * static_cast<std::size_t>(kW);
        const std::size_t prev_row = static_cast<std::size_t>(y - 1) * static_cast<std::size_t>(kW);
        for (int x = 1; x + 1 < kW; ++x) {
            const std::size_t ux = static_cast<std::size_t>(x);
            float d = sdf.dist_small[cur_row + ux];
            if (d == 0.0f) continue;
            d = std::min(d, sdf.dist_small[cur_row + ux - 1u] + 1.0f);
            d = std::min(d, sdf.dist_small[prev_row + ux] + 1.0f);
            d = std::min(d, sdf.dist_small[prev_row + ux - 1u] + kDiag);
            d = std::min(d, sdf.dist_small[prev_row + ux + 1u] + kDiag);
            sdf.dist_small[cur_row + ux] = d;
        }
    }
    for (int y = kH - 2; y >= 1; --y) {
        const std::size_t cur_row = static_cast<std::size_t>(y) * static_cast<std::size_t>(kW);
        const std::size_t next_row = static_cast<std::size_t>(y + 1) * static_cast<std::size_t>(kW);
        for (int x = kW - 2; x >= 1; --x) {
            const std::size_t ux = static_cast<std::size_t>(x);
            float d = sdf.dist_small[cur_row + ux];
            if (d == 0.0f) continue;
            d = std::min(d, sdf.dist_small[cur_row + ux + 1u] + 1.0f);
            d = std::min(d, sdf.dist_small[next_row + ux] + 1.0f);
            d = std::min(d, sdf.dist_small[next_row + ux - 1u] + kDiag);
            d = std::min(d, sdf.dist_small[next_row + ux + 1u] + kDiag);
            sdf.dist_small[cur_row + ux] = d;
        }
    }
    return sdf;
}

SixPondWaterSdf compute_dry_sdf_small(const ImageView& water_mask_small) noexcept {
    SixPondWaterSdf sdf{};
    if (water_mask_small.empty() || !is_supported_aspect(water_mask_small.width(), water_mask_small.height())) {
        return sdf;
    }
    constexpr int kW = SixPondWaterSdf::kW;
    constexpr int kH = SixPondWaterSdf::kH;
    constexpr float kInf = 1e6f;
    constexpr float kDiag = 1.41421356f;
    // 底部 HUD 禁区：y >= 0.88 * kH（对应 720p y >= 634，320x180 下 y >= 158）置距离 0。
    const int hud_y = static_cast<int>(0.88 * static_cast<double>(kH));

    sdf.dist_small.assign(static_cast<std::size_t>(kW * kH), 0.0f);
    const int mw = water_mask_small.width();
    const int mh = water_mask_small.height();
    const int mch = water_mask_small.channels();

    for (int y = 2; y < hud_y && y < kH - 2; ++y) {
        const int sy = std::clamp((y * mh + mh / 2) / kH, 0, mh - 1);
        const std::uint8_t* row = water_mask_small.row(sy);
        const std::size_t off = static_cast<std::size_t>(y) * static_cast<std::size_t>(kW);
        for (int x = 2; x < kW - 2; ++x) {
            const int sx = std::clamp((x * mw + mw / 2) / kW, 0, mw - 1);
            const bool is_water = (row[static_cast<std::size_t>(sx) * static_cast<std::size_t>(mch)] > 0u);
            if (!is_water) {
                sdf.dist_small[off + static_cast<std::size_t>(x)] = kInf;
            }
        }
    }

    // 两遍扫描 1-sqrt(2) Chamfer 距离变换（O(W*H)，CPU <0.25ms）。
    for (int y = 2; y < hud_y && y < kH - 2; ++y) {
        const std::size_t cur_row = static_cast<std::size_t>(y) * static_cast<std::size_t>(kW);
        const std::size_t prev_row = static_cast<std::size_t>(y - 1) * static_cast<std::size_t>(kW);
        for (int x = 2; x < kW - 2; ++x) {
            const std::size_t ux = static_cast<std::size_t>(x);
            float d = sdf.dist_small[cur_row + ux];
            if (d == 0.0f) continue;
            d = std::min(d, sdf.dist_small[cur_row + ux - 1u] + 1.0f);
            d = std::min(d, sdf.dist_small[prev_row + ux] + 1.0f);
            d = std::min(d, sdf.dist_small[prev_row + ux - 1u] + kDiag);
            d = std::min(d, sdf.dist_small[prev_row + ux + 1u] + kDiag);
            sdf.dist_small[cur_row + ux] = d;
        }
    }
    for (int y = std::min(hud_y, kH - 2) - 1; y >= 2; --y) {
        const std::size_t cur_row = static_cast<std::size_t>(y) * static_cast<std::size_t>(kW);
        const std::size_t next_row = static_cast<std::size_t>(y + 1) * static_cast<std::size_t>(kW);
        for (int x = kW - 3; x >= 2; --x) {
            const std::size_t ux = static_cast<std::size_t>(x);
            float d = sdf.dist_small[cur_row + ux];
            if (d == 0.0f) continue;
            d = std::min(d, sdf.dist_small[cur_row + ux + 1u] + 1.0f);
            d = std::min(d, sdf.dist_small[next_row + ux] + 1.0f);
            d = std::min(d, sdf.dist_small[next_row + ux - 1u] + kDiag);
            d = std::min(d, sdf.dist_small[next_row + ux + 1u] + kDiag);
            sdf.dist_small[cur_row + ux] = d;
        }
    }
    return sdf;
}

SixPondDryCancelPlan plan_dry_sdf_cancel_targets(
    const SixPondWaterSdf& dry_sdf,
    Point bobber_720,
    double cur_sx_720,
    double cur_sy_720,
    const SixPondFlickGain& live_gain,
    Point cast_pt,
    int drag_x0,
    int drag_y0,
    int drag_x1,
    int drag_y1,
    double s,
    double max_r_720,
    std::optional<Point> p0_720) noexcept {
    SixPondDryCancelPlan out{};
    if (!dry_sdf.valid() || !std::isfinite(s) || s <= 1e-6 || !std::isfinite(max_r_720) || max_r_720 <= 10.0 ||
        drag_x0 > drag_x1 || drag_y0 > drag_y1) {
        return out;
    }

    constexpr double kPiLocal = 3.14159265358979323846;
    constexpr double kMinClearance720 = 24.0;
    constexpr double kCos40Deg = 0.7660444431189780;

    const double sx0 = std::isfinite(cur_sx_720) ? cur_sx_720 : 0.0;
    const double sy0 = std::isfinite(cur_sy_720) ? cur_sy_720 : 0.0;
    const double kx = std::clamp(std::isfinite(live_gain.kx) ? live_gain.kx : 1.35,
                                 0.35, SixPondFlickGainStore::kMaxGain);
    const double ky_up = std::clamp(std::isfinite(live_gain.ky_up) ? live_gain.ky_up : 0.88,
                                    0.35, SixPondFlickGainStore::kMaxGain);
    const double ky_dn = std::clamp(std::isfinite(live_gain.ky_dn) ? live_gain.ky_dn : 0.98,
                                    0.35, SixPondFlickGainStore::kMaxGain);
    const bool use_p0_anchor = p0_720.has_value() && p0_720->x > 0 && p0_720->y > 0;

    struct EvalCand {
        Point pt{};
        double robust_clr = 0.0;
        double score = -1e9;
        double vx = 0.0;
        double vy = 0.0;
    };

    std::array<EvalCand, 68> cands{};
    std::size_t cand_count = 0;

    auto push_cand = [&](Point raw_pt) noexcept {
        if (cand_count >= cands.size()) return;
        const Point pt{
            std::clamp(raw_pt.x, drag_x0, drag_x1),
            std::clamp(raw_pt.y, drag_y0, drag_y1),
        };
        const double cand_sx = static_cast<double>(pt.x - cast_pt.x) / s;
        const double cand_sy = static_cast<double>(pt.y - cast_pt.y) / s;
        if (std::hypot(cand_sx, cand_sy) > max_r_720 + 1.5) return;

        const double dsx = cand_sx - sx0;
        const double dsy = cand_sy - sy0;
        // R31：优先以出圈点 p0_720 为绝对锚点预测落点，彻底免疫 out_of_range 时 cur_sx 饱和失真；
        // 未传入有效 p0_720 时回退相对 bobber_720 增量预测。
        const double pred_base_x = use_p0_anchor ? static_cast<double>(p0_720->x) : static_cast<double>(bobber_720.x);
        const double pred_base_y = use_p0_anchor ? static_cast<double>(p0_720->y) : static_cast<double>(bobber_720.y);
        const double pred_dx = use_p0_anchor ? cand_sx : dsx;
        const double pred_dy = use_p0_anchor ? cand_sy : dsy;
        const double ky = (pred_dy < 0.0) ? ky_up : ky_dn;

        double robust_clr = 1e9;
        for (const double k_scale : {0.80, 1.00, 1.20}) {
            const double px = pred_base_x + pred_dx * kx * k_scale;
            const double py = pred_base_y + pred_dy * ky * k_scale;
            if (px < 16.0 || px > 1264.0 || py < 16.0 || py > 620.0) {
                robust_clr = 0.0;
                break;
            }
            robust_clr = std::min(robust_clr, dry_sdf.dist_720(px, py));
            if (robust_clr < kMinClearance720) {
                break;
            }
        }
        if (robust_clr < kMinClearance720) return;

        // 零阶跃连续打分：<60px 严格按干地余量排序；>=60px 抬升至 >=82 保证恒优于 <60px，并微弱偏好较短拖距。
        const double move_dist_720 = std::hypot(dsx, dsy);
        const double score =
            (robust_clr >= 60.0)
                ? (100.0 + std::min(robust_clr - 60.0, 120.0) * 0.50 - 0.04 * std::min(move_dist_720, 450.0))
                : robust_clr;
        double vx = dsx;
        double vy = dsy;
        if (std::hypot(vx, vy) < 1e-3) {
            vx = cand_sx;
            vy = cand_sy;
        }
        cands[cand_count++] = EvalCand{pt, robust_clr, score, vx, vy};
    };

    // R31：16 方向 × 4 幅度（0.28 / 0.50 / 0.75 / 1.00 至拖拽边框与 max_r_720 交点），
    // 使正北/正西 -420px 长行程方向能在中短档精准落在屏幕内宽干地，不再因 1.00 冲出边界被计 0。
    for (int di = 0; di < 16; ++di) {
        const double theta = static_cast<double>(di) * (2.0 * kPiLocal / 16.0);
        const double ux = std::cos(theta);
        const double uy = std::sin(theta);
        double t_max = max_r_720 * s;
        if (ux > 1e-6) {
            t_max = std::min(t_max, static_cast<double>(drag_x1 - cast_pt.x) / ux);
        } else if (ux < -1e-6) {
            t_max = std::min(t_max, static_cast<double>(drag_x0 - cast_pt.x) / ux);
        }
        if (uy > 1e-6) {
            t_max = std::min(t_max, static_cast<double>(drag_y1 - cast_pt.y) / uy);
        } else if (uy < -1e-6) {
            t_max = std::min(t_max, static_cast<double>(drag_y0 - cast_pt.y) / uy);
        }
        t_max = std::max(0.0, t_max);
        for (const double frac : {0.28, 0.50, 0.75, 1.00}) {
            push_cand(Point{
                static_cast<int>(std::lround(static_cast<double>(cast_pt.x) + ux * t_max * frac)),
                static_cast<int>(std::lround(static_cast<double>(cast_pt.y) + uy * t_max * frac)),
            });
        }
    }

    // 额外评估 4 个关键锚点（east / south_east / south / origin）
    push_cand(Point{drag_x1, std::clamp(cast_pt.y, drag_y0, drag_y1)});
    push_cand(Point{drag_x1, drag_y1});
    push_cand(Point{std::clamp(cast_pt.x, drag_x0, drag_x1), drag_y1});
    push_cand(Point{std::clamp(cast_pt.x, drag_x0, drag_x1), std::clamp(cast_pt.y, drag_y0, drag_y1)});

    if (cand_count == 0) {
        return out;
    }

    std::size_t best_idx = 0;
    for (std::size_t i = 1; i < cand_count; ++i) {
        if (cands[i].score > cands[best_idx].score) {
            best_idx = i;
        }
    }
    const EvalCand& primary = cands[best_idx];
    out.valid = true;
    out.primary_pt = primary.pt;
    out.primary_clearance_720 = primary.robust_clr;

    const double p_len = std::hypot(primary.vx, primary.vy);
    double best_sec_score = -1e9;
    for (std::size_t i = 0; i < cand_count; ++i) {
        if (i == best_idx) continue;
        const EvalCand& c = cands[i];
        if (std::hypot(static_cast<double>(c.pt.x - primary.pt.x),
                       static_cast<double>(c.pt.y - primary.pt.y)) < 12.0 * s) {
            continue;
        }
        const double c_len = std::hypot(c.vx, c.vy);
        bool angle_ok = true;
        if (p_len > 1e-3 && c_len > 1e-3) {
            const double cos_ang = (primary.vx * c.vx + primary.vy * c.vy) / (p_len * c_len);
            angle_ok = (cos_ang <= kCos40Deg);
        }
        if (angle_ok && c.score > best_sec_score) {
            best_sec_score = c.score;
            out.has_secondary = true;
            out.secondary_pt = c.pt;
        }
    }
    return out;
}

SixPondShoreMargins measure_six_pond_shore_margins(
    const ImageView& water_mask_small,
    int pond_side,
    double yaw_bias_deg,
    std::optional<double> divider_x_720) noexcept {
    (void)pond_side;
    SixPondShoreMargins out{};
    if (water_mask_small.empty() || !is_supported_aspect(water_mask_small.width(), water_mask_small.height())) {
        return out;
    }

    constexpr double kPiLocal = 3.14159265358979323846;
    const int mw = water_mask_small.width();
    const int mh = water_mask_small.height();
    const int mch = water_mask_small.channels();
    auto is_water_720 = [&](double x_720, double y_720) noexcept -> bool {
        if (x_720 < 0.0 || x_720 >= static_cast<double>(kRefWidth) ||
            y_720 < 0.0 || y_720 >= static_cast<double>(kRefHeight)) {
            return false;
        }
        const int mx = std::clamp(
            static_cast<int>(std::lround(x_720 * static_cast<double>(mw) / static_cast<double>(kRefWidth))),
            0, mw - 1);
        const int my = std::clamp(
            static_cast<int>(std::lround(y_720 * static_cast<double>(mh) / static_cast<double>(kRefHeight))),
            0, mh - 1);
        return water_mask_small.row(my)[static_cast<std::size_t>(mx) * static_cast<std::size_t>(mch)] > 0u;
    };

    const bool biased_pos37 = (yaw_bias_deg > 5.0);
    const bool biased_neg37 = (yaw_bias_deg < -5.0);
    const double norm_rad = biased_pos37
                                ? (-118.0 * kPiLocal / 180.0)
                                : (biased_neg37 ? (-62.0 * kPiLocal / 180.0) : (-90.0 * kPiLocal / 180.0));
    const double nx = std::cos(norm_rad);
    const double ny = std::sin(norm_rad);
    const double tx = -ny;
    const double ty = nx;

    // 1. 沿入水法线做 ±16px 平行岸线 3 射线取中位数测距，防止角色帽遮挡单条射线。
    std::array<double, 3> curb_hits{};
    int curb_n = 0;
    for (const double lat : {-16.0, 0.0, 16.0}) {
        const double ox = 640.0 + lat * tx;
        const double oy = 450.0 + lat * ty;
        for (double d = 0.0; d <= 140.0; d += 4.0) {
            if (is_water_720(ox + d * nx, oy + d * ny)) {
                curb_hits[static_cast<std::size_t>(curb_n++)] = d;
                break;
            }
        }
    }
    if (curb_n > 0) {
        for (int i = 1; i < curb_n; ++i) {
            const double key = curb_hits[static_cast<std::size_t>(i)];
            int j = i;
            while (j > 0 && curb_hits[static_cast<std::size_t>(j - 1)] > key) {
                curb_hits[static_cast<std::size_t>(j)] = curb_hits[static_cast<std::size_t>(j - 1)];
                --j;
            }
            curb_hits[static_cast<std::size_t>(j)] = key;
        }
        out.d_curb_720 = (curb_n == 2)
                             ? (0.5 * (curb_hits[0] + curb_hits[1]))
                             : curb_hits[static_cast<std::size_t>(curb_n / 2)];
        out.valid = true;
    }

    // 2. 隔堤横向/沿壁安全余量：0° 用脚位到隔堤有向净距；+37°/-37° 从前水点沿南岸线向隔堤侧探测首遇干地。
    if (!biased_pos37 && !biased_neg37) {
        if (divider_x_720.has_value()) {
            out.div_clear_720 = (pond_side < 0) ? (*divider_x_720 - 640.0) : (640.0 - *divider_x_720);
            out.valid = true;
        }
    } else {
        const double sx = 640.0 + 36.0 * nx;
        const double sy = 450.0 + 36.0 * ny;
        const double div_rad = biased_pos37 ? (-208.0 * kPiLocal / 180.0) : (28.0 * kPiLocal / 180.0);
        const double dx_div = std::cos(div_rad);
        const double dy_div = std::sin(div_rad);
        double found_d = 160.0;
        for (double d = 0.0; d <= 160.0; d += 4.0) {
            if (!is_water_720(sx + d * dx_div, sy + d * dy_div)) {
                found_d = d;
                break;
            }
        }
        out.div_clear_720 = found_d;
        out.valid = true;
    }
    return out;
}

double SixPondWaterSdf::dist_720(double x_720, double y_720) const noexcept {
    if (!valid() || !std::isfinite(x_720) || !std::isfinite(y_720)) {
        return 0.0;
    }
    const double sx = x_720 * (static_cast<double>(kW) / static_cast<double>(kRefWidth)) - 0.5;
    const double sy = y_720 * (static_cast<double>(kH) / static_cast<double>(kRefHeight)) - 0.5;
    if (sx < 0.0 || sy < 0.0 || sx >= static_cast<double>(kW - 1) || sy >= static_cast<double>(kH - 1)) {
        return 0.0;
    }
    const int ix = static_cast<int>(sx);
    const int iy = static_cast<int>(sy);
    const double fx = sx - static_cast<double>(ix);
    const double fy = sy - static_cast<double>(iy);
    const std::size_t r0 = static_cast<std::size_t>(iy) * static_cast<std::size_t>(kW) + static_cast<std::size_t>(ix);
    const std::size_t r1 = r0 + static_cast<std::size_t>(kW);
    const double d00 = static_cast<double>(dist_small[r0]);
    const double d10 = static_cast<double>(dist_small[r0 + 1u]);
    const double d01 = static_cast<double>(dist_small[r1]);
    const double d11 = static_cast<double>(dist_small[r1 + 1u]);
    const double d_small = (d00 * (1.0 - fx) + d10 * fx) * (1.0 - fy) +
                           (d01 * (1.0 - fx) + d11 * fx) * fy;
    return std::max(0.0, d_small * 4.0);
}

std::optional<double> SixPondWaterSdf::find_double_divider_x_720() const noexcept {
    if (!valid()) {
        return std::nullopt;
    }
    // 在 320x180 坐标系中检索 x∈[128..179]（对应 720p x∈[512..716]）, y∈[49..96]（720p y∈[196..384]）。
    int best_sx = -1;
    double best_score = -1e9;
    for (int sx = 128; sx <= 179; ++sx) {
        int strip_w = 0;
        int strip_tot = 0;
        int left_w = 0;
        int right_w = 0;
        int side_tot = 0;
        for (int sy = 49; sy <= 96; ++sy) {
            const std::size_t row_off = static_cast<std::size_t>(sy) * static_cast<std::size_t>(kW);
            for (int dx = -3; dx <= 3; ++dx) {
                const int px = std::clamp(sx + dx, 0, kW - 1);
                if (dist_small[row_off + static_cast<std::size_t>(px)] > 0.0f) ++strip_w;
                ++strip_tot;
            }
            for (int dx = 5; dx <= 15; ++dx) {
                if (dist_small[row_off + static_cast<std::size_t>(std::max(0, sx - dx))] > 0.0f) ++left_w;
                if (dist_small[row_off + static_cast<std::size_t>(std::min(kW - 1, sx + dx))] > 0.0f) ++right_w;
                ++side_tot;
            }
        }
        if (strip_tot <= 0 || side_tot <= 0) continue;
        const double strip_frac = static_cast<double>(strip_w) / static_cast<double>(strip_tot);
        const double side_min = static_cast<double>(std::min(left_w, right_w)) / static_cast<double>(side_tot);
        if (side_min < 0.25) continue;
        const double center_bias = 1.0 - std::abs(static_cast<double>(sx - 150)) / 55.0;
        const double score = (1.0 - strip_frac) * 60.0 + side_min * 25.0 + center_bias * 6.0;
        if (score > best_score) {
            best_score = score;
            best_sx = sx;
        }
    }
    if (best_sx < 0) {
        return std::nullopt;
    }
    return static_cast<double>(best_sx) * 4.0 + 2.0;
}

std::optional<double> SixPondWaterSdf::measure_left_bank_edge_x_720() const noexcept {
    if (!valid()) {
        return std::nullopt;
    }
    // 仅扫描无横向白沫/隔墙断层的上中连续水带 y_720 ∈ [180..320]（small y ∈ [45..80]），
    // 避免跨越 y≈330..460 的双层池横墙导致短边 a1->a2 / b1->b2 误测出假小 x_edge 而向左拉进角坎。
    std::vector<double> edges;
    edges.reserve(38u);
    for (int sy = 45; sy <= 80; ++sy) {
        const std::size_t row_off = static_cast<std::size_t>(sy) * static_cast<std::size_t>(kW);
        int run_water = 0;
        int last_water_x = -1;
        // 仅扫屏幕左半到中线（x_720 ∈ [80..760] -> sx ∈ [20..190]）
        for (int sx = 20; sx <= 190; ++sx) {
            if (dist_small[row_off + static_cast<std::size_t>(sx)] > 0.0f) {
                ++run_water;
                if (run_water >= 6) {
                    last_water_x = sx;
                }
            } else {
                if (last_water_x >= 0) {
                    int dry_run = 0;
                    for (int k = 0; k < 5 && sx + k <= 195; ++k) {
                        if (dist_small[row_off + static_cast<std::size_t>(sx + k)] <= 0.0f) ++dry_run;
                    }
                    if (dry_run >= 4) {
                        edges.push_back(static_cast<double>(last_water_x) * 4.0 + 2.0);
                        break;
                    }
                }
                run_water = 0;
            }
        }
    }
    if (edges.size() < 8u) {
        return std::nullopt;
    }
    return common::median_small(std::move(edges));
}

SixPondPoolBox SixPondWaterSdf::compute_pool_water_box_720(
    int pond_side,
    double yaw_bias_deg,
    std::optional<double> divider_x_720) const noexcept {
    SixPondPoolBox out{};
    if (!valid()) {
        return out;
    }
    const double div_x = divider_x_720.value_or(600.0);
    const std::string_view fake_pond = (pond_side < 0) ? "A3" : ((pond_side > 0) ? "A2" : "A1");

    std::vector<double> xs;
    std::vector<double> ys;
    xs.reserve(2048u);
    ys.reserve(2048u);
    double sum_x = 0.0;
    double sum_y = 0.0;
    double sum_w = 0.0;

    for (int sy = 16; sy < 120; sy += 2) { // y_720 ∈ [64..480]
        const double y720 = static_cast<double>(sy) * 4.0 + 2.0;
        const std::size_t row_off = static_cast<std::size_t>(sy) * static_cast<std::size_t>(kW);
        for (int sx = 16; sx < 304; sx += 2) {
            const float d = dist_small[row_off + static_cast<std::size_t>(sx)];
            if (d <= 0.0f) continue;
            const double x720 = static_cast<double>(sx) * 4.0 + 2.0;
            if (!fish_belongs_to_pond_with_bias(fake_pond, x720, y720, yaw_bias_deg)) {
                continue;
            }
            if (std::abs(yaw_bias_deg) <= 5.0) {
                if (pond_side < 0 && x720 >= div_x) continue;
                if (pond_side > 0 && x720 < div_x) continue;
            }
            xs.push_back(x720);
            ys.push_back(y720);
            // 用 SDF 深度加权求开阔水心，天然远离池岸/隔堤凹角
            const double w = static_cast<double>(d);
            sum_x += x720 * w;
            sum_y += y720 * w;
            sum_w += w;
        }
    }
    if (xs.size() < 24u || sum_w <= 1e-6) {
        return out;
    }
    std::sort(xs.begin(), xs.end());
    std::sort(ys.begin(), ys.end());
    const std::size_t lo_i = xs.size() / 50u;
    const std::size_t hi_i = std::max(lo_i, xs.size() - 1u - lo_i);
    out.valid = true;
    out.x0 = xs[lo_i];
    out.x1 = xs[hi_i];
    out.y0 = ys[lo_i];
    out.y1 = ys[hi_i];
    out.cx = sum_x / sum_w;
    out.cy = sum_y / sum_w;
    return out;
}

Image build_six_pond_cancel_mask_small(const ImageView& water_mask_small,
                                       int pond_side,
                                       double yaw_bias_deg) {
    if (water_mask_small.empty() || !is_supported_aspect(water_mask_small.width(), water_mask_small.height())) {
        return {};
    }
    constexpr int kW = SixPondWaterSdf::kW;
    constexpr int kH = SixPondWaterSdf::kH;
    Image out(kW, kH, PixelFormat::Gray8, 0u);
    const int mw = water_mask_small.width();
    const int mh = water_mask_small.height();
    const int mc = water_mask_small.channels();

    // 1. 先复制到统一 320x180 掩膜并计算每行水域跨度
    std::vector<int> row_min_x(kH, kW);
    std::vector<int> row_max_x(kH, -1);
    int pond_bottom_sy = 0;
    for (int y = 0; y < kH; ++y) {
        const int sy = std::clamp((y * mh + mh / 2) / kH, 0, mh - 1);
        const std::uint8_t* src = water_mask_small.row(sy);
        std::uint8_t* dst = out.row(y);
        int nz_row = 0;
        for (int x = 0; x < kW; ++x) {
            const int sx = std::clamp((x * mw + mw / 2) / kW, 0, mw - 1);
            if (src[static_cast<std::size_t>(sx) * static_cast<std::size_t>(mc)] > 0u) {
                dst[x] = 255u;
                row_min_x[static_cast<std::size_t>(y)] = std::min(row_min_x[static_cast<std::size_t>(y)], x);
                row_max_x[static_cast<std::size_t>(y)] = std::max(row_max_x[static_cast<std::size_t>(y)], x);
                ++nz_row;
            }
        }
        // 在上中池带（y < 118 -> y_720 < 472）记录实心水域最底行，用于识别脚下真实干步道起点
        if (y >= 20 && y < 118 && nz_row >= 32) {
            pond_bottom_sy = std::max(pond_bottom_sy, y);
        }
    }

    // 2. 拓扑闭运算桥接双池间窄干隔堤（凡同一行左右两端均为水面且干缝 <= 36 small-px ≈ 144px@720p，标为不可撤竿），
    //    防止 cancel_cast 把窄中隔堤当干地，拉杆跨堤落进邻池水域造成 act_fish=1 空收竿。
    for (int y = 0; y < 116; ++y) {
        std::uint8_t* row = out.row(y);
        int last_water_x = -1;
        for (int x = 0; x < kW; ++x) {
            if (row[x] > 0u) {
                if (last_water_x >= 0 && (x - last_water_x) <= 38) {
                    for (int fx = last_water_x + 1; fx < x; ++fx) {
                        row[fx] = 255u;
                    }
                }
                last_water_x = x;
            }
        }
    }

    // 3. 按当前池拓扑仅保留真正宽阔可达的干步道区（全由动态水界驱动，无脆弱像素死框）：
    // - 双池 0°（左池 side=-1 或右池 side=+1）：封死池带上半区（y <= pond_bottom_sy + 2）防往后墙/隔堤拖，
    //   引导一步直拉脚下宽干步道（y > pond_bottom_sy + 2）；
    // - 双池 +37° / -37° 偏镜（R38）：严禁把侧方宽阔真实干步道涂成 255u 假水体（R37 视频 02:26.750 实锤：
    //   涂瞎 +37° 右侧干走廊迫使 Dry-SDF 反往左上横穿深水区湿抛！）；仅保留第 2 步窄隔堤桥接，让 Dry-SDF 直见东南/西北真实干地；
    // - 单池（side=0）：右侧大庭院与脚下宽干步道天然为 0，一步直拉右/北干庭院。
    const int seal_y = std::clamp((pond_bottom_sy > 40) ? (pond_bottom_sy + 2) : 108, 70, 114);
    if (pond_side != 0 && std::abs(yaw_bias_deg) <= 5.0) {
        for (int y = 0; y < seal_y; ++y) {
            std::uint8_t* row = out.row(y);
            const int x0 = std::max(0, row_min_x[static_cast<std::size_t>(y)] - 8);
            const int x1 = std::min(kW, row_max_x[static_cast<std::size_t>(y)] + 8);
            for (int x = x0; x < x1; ++x) {
                row[x] = 255u;
            }
        }
    }
    return out;
}

std::optional<Point> SixPondWaterSdf::find_nearest_dry_cancel_target_720(Point origin_720,
                                                                         Point feet_720,
                                                                         int min_dry_margin_720) const noexcept {
    if (!valid()) {
        return std::nullopt;
    }
    const int dry_r_small = std::clamp((min_dry_margin_720 + 3) / 4, 1, 8);
    // 搜索全图非水安全区（避开顶部 HUD、底部边缘与右侧轮盘摇杆极区），优先找离 origin 近且偏向 feet 方向的纯干台面。
    const int sx_min = 32;  // 128px
    const int sx_max = 285; // 1140px
    const int sy_min = 32;  // 128px
    const int sy_max = 158; // 632px

    const double ox = static_cast<double>(origin_720.x);
    const double oy = static_cast<double>(origin_720.y);
    const double fx = static_cast<double>(feet_720.x);
    const double fy = static_cast<double>(feet_720.y);

    double best_cost = 1e18;
    std::optional<Point> best_pt;
    for (int sy = sy_min; sy <= sy_max; sy += 2) {
        for (int sx = sx_min; sx <= sx_max; sx += 2) {
            if (dist_small[static_cast<std::size_t>(sy * kW + sx)] > 0.0f) {
                continue;
            }
            // 校验 (sx, sy) 周围半径 dry_r_small 全为非水干地，确保浮漂拖到此处必出红球绝不落水。
            bool all_dry = true;
            for (int dy = -dry_r_small; dy <= dry_r_small && all_dry; dy += 2) {
                const int ny = std::clamp(sy + dy, 0, kH - 1);
                const std::size_t ro = static_cast<std::size_t>(ny) * static_cast<std::size_t>(kW);
                for (int dx = -dry_r_small; dx <= dry_r_small; dx += 2) {
                    const int nx = std::clamp(sx + dx, 0, kW - 1);
                    if (dist_small[ro + static_cast<std::size_t>(nx)] > 0.0f) {
                        all_dry = false;
                        break;
                    }
                }
            }
            if (!all_dry) continue;

            const double px = static_cast<double>(sx) * 4.0 + 2.0;
            const double py = static_cast<double>(sy) * 4.0 + 2.0;
            const double d_orig = std::hypot(px - ox, py - oy);
            const double d_feet = std::hypot(px - fx, py - fy);
            const double cost = d_orig + 0.35 * d_feet;
            if (cost < best_cost) {
                best_cost = cost;
                best_pt = Point{static_cast<int>(std::lround(px)), static_cast<int>(std::lround(py))};
            }
        }
    }
    return best_pt;
}

std::pair<double, double> SixPondWaterSdf::nudge_point_inward_720(double x_720,
                                                                  double y_720,
                                                                  double min_clearance_720,
                                                                  double max_shift_720) const noexcept {
    if (!valid() || !(min_clearance_720 > 0.0) || !(max_shift_720 > 0.0)) {
        return {x_720, y_720};
    }
    const double cur_d = dist_720(x_720, y_720);
    if (cur_d >= min_clearance_720) {
        return {x_720, y_720};
    }
    const int sx = std::clamp(static_cast<int>(std::lround(x_720 * 0.25)), 0, kW - 1);
    const int sy = std::clamp(static_cast<int>(std::lround(y_720 * 0.25)), 0, kH - 1);
    auto sample = [&](int x, int y) noexcept -> double {
        const int cx = std::clamp(x, 0, kW - 1);
        const int cy = std::clamp(y, 0, kH - 1);
        return static_cast<double>(dist_small[static_cast<std::size_t>(cy * kW + cx)]);
    };
    double gx = sample(sx + 3, sy) - sample(sx - 3, sy);
    double gy = sample(sx, sy + 3) - sample(sx, sy - 3);
    double gnorm = std::hypot(gx, gy);
    if (gnorm < 1e-3) {
        gx = sample(sx + 6, sy) - sample(sx - 6, sy);
        gy = sample(sx, sy + 6) - sample(sx, sy - 6);
        gnorm = std::hypot(gx, gy);
    }
    if (gnorm < 1e-3) {
        return {x_720, y_720};
    }
    const double ux = gx / gnorm;
    const double uy = gy / gnorm;
    const double shift = std::min(max_shift_720, std::max(0.0, min_clearance_720 - cur_d + 2.0));
    const double nx = std::clamp(x_720 + ux * shift, 40.0, static_cast<double>(kRefWidth) - 40.0);
    const double ny = std::clamp(y_720 + uy * shift, 40.0, static_cast<double>(kRefHeight) - 40.0);
    if (dist_720(nx, ny) > cur_d + 1.0) {
        return {nx, ny};
    }
    return {x_720, y_720};
}

// ============================================================================
// 360° 有向水岸法向 + 全天候零色值航向估计
// ============================================================================

DirectedWaterHeading estimate_directed_water_heading(const ImageView& water_mask,
                                                     const ImageView& white_line_mask,
                                                     const ImageView& fallback_bgr_720) {
    DirectedWaterHeading out{};

    // 1. 计算 360° 有向水岸法向 n_water（消除 90° 周期混叠与 ±45° 盲区）
    if (!water_mask.empty() && is_supported_aspect(water_mask.width(), water_mask.height())) {
        const int mw = water_mask.width();
        const int mh = water_mask.height();
        const int mch = water_mask.channels();
        const int step_x = std::max(1, mw / 160);
        const int step_y = std::max(1, mh / 90);
        double sum_gx = 0.0;
        double sum_gy = 0.0;
        double weight_sum = 0.0;
        std::int64_t water_samples = 0;
        std::int64_t total_samples = 0;

        for (int y = 0; y < mh; y += step_y) {
            const double v720 = (static_cast<double>(y) + 0.5) * (static_cast<double>(kRefHeight) / static_cast<double>(mh));
            // 排除顶部 HUD 栏（y<72）与底部操控栏（y>668）
            if (v720 < 72.0 || v720 > 668.0) continue;
            const std::uint8_t* row = water_mask.row(y);
            const double s = std::max(0.25, 1.0 + kGroundPerspectiveP * (v720 - 450.0));
            const double gy = (v720 - 450.0) / (kGroundAspectY * s);
            for (int x = 0; x < mw; x += step_x) {
                const double u720 = (static_cast<double>(x) + 0.5) * (static_cast<double>(kRefWidth) / static_cast<double>(mw));
                if (u720 < 96.0 || u720 > 1184.0) continue;
                ++total_samples;
                if (row[static_cast<std::size_t>(x) * static_cast<std::size_t>(mch)] == 0u) {
                    continue;
                }
                ++water_samples;
                const double gx = (u720 - 640.0) / s;
                const double dist = std::hypot(gx, gy);
                // 中近场水域权重更高，防止远处边角池塘把主方向拉偏
                const double w = 1.0 / (1.0 + (dist / 420.0) * (dist / 420.0));
                sum_gx += gx * w;
                sum_gy += gy * w;
                weight_sum += w;
            }
        }
        if (total_samples > 0) {
            out.water_coverage = static_cast<double>(water_samples) / static_cast<double>(total_samples);
        }
        if (water_samples >= 24 && weight_sum > 1e-6) {
            const double mx = sum_gx / weight_sum;
            const double my = sum_gy / weight_sum;
            if (std::hypot(mx, my) > 12.0) {
                // 正前方(my<0, mx=0) -> 0°；正右侧(mx>0, my=0) -> +90°；正左侧 -> -90°；身后 -> ±180°
                out.water_normal_deg = std::atan2(mx, -my) * kRadToDeg;
            }
        }
    }

    // 2. Priority 1 & 2：语义掩膜正交边线（water_mask 为主，white_line_mask 为游标/补位）
    const OrthoYawVoteResult w_res = estimate_mask_orthogonal_yaw(water_mask);
    const OrthoYawVoteResult l_res = estimate_mask_orthogonal_yaw(white_line_mask);

    if (w_res.ok && l_res.ok) {
        // 两类语义掩膜一致时稳健融合；偏离较大时信 water_mask（防雪地/花纹地砖白线残噪）。
        double diff = l_res.yaw_deg - w_res.yaw_deg;
        if (diff > 45.0) diff -= 90.0;
        else if (diff < -45.0) diff += 90.0;
        if (std::abs(diff) <= 4.0) {
            double fused = w_res.yaw_deg + 0.40 * diff;
            fused = std::fmod(fused + 45.0, 90.0);
            if (fused < 0.0) fused += 90.0;
            fused -= 45.0;
            out.fine_yaw_deg = fused;
            out.confidence = std::max(w_res.confidence, l_res.confidence);
            out.source = HeadingSource::WaterMask;
            return out;
        }
        out.fine_yaw_deg = w_res.yaw_deg;
        out.confidence = w_res.confidence;
        out.source = HeadingSource::WaterMask;
        return out;
    }
    if (w_res.ok) {
        out.fine_yaw_deg = w_res.yaw_deg;
        out.confidence = w_res.confidence;
        out.source = HeadingSource::WaterMask;
        return out;
    }
    if (l_res.ok) {
        out.fine_yaw_deg = l_res.yaw_deg;
        out.confidence = l_res.confidence;
        out.source = HeadingSource::WhiteLine;
        return out;
    }

    // 3. Priority 3：自适应分位数灰度梯度回退（零固定通道差、零固定梯度下限）
    const Frame720View img = ensure_720_view(fallback_bgr_720);
    if (!img.empty()) {
        const ImageView crop = img.view.subview(Rect{172, 90, 936, 546});
        const Image small = resize(crop, 468, 273, InterpMode::Area);
        const int w = small.width();
        const int h = small.height();
        std::vector<float> gray(static_cast<std::size_t>(w) * static_cast<std::size_t>(h), 0.0f);
        for (int y = 0; y < h; ++y) {
            const std::uint8_t* row = small.row(y);
            const std::size_t off = static_cast<std::size_t>(y) * static_cast<std::size_t>(w);
            for (int x = 0; x < w; ++x) {
                const std::uint8_t* p = row + static_cast<std::size_t>(x) * 3u;
                gray[off + static_cast<std::size_t>(x)] =
                    static_cast<float>(common::luma_rec601_u8(p[0], p[1], p[2]));
            }
        }
        const OrthoYawVoteResult g_res = estimate_channel_orthogonal_yaw(gray, w, h, /*is_binary_mask=*/false);
        if (g_res.ok) {
            out.fine_yaw_deg = g_res.yaw_deg;
            out.confidence = g_res.confidence;
            out.source = HeadingSource::AdaptiveLumaGradient;
            return out;
        }
    }
    return out;
}

std::optional<double> estimate_six_pond_yaw(const ImageView& frame_bgr,
                                            const ImageView& water_mask,
                                            const ImageView& white_line_mask) {
    return estimate_directed_water_heading(water_mask, white_line_mask, frame_bgr).fine_yaw_deg;
}

std::optional<int> classify_visible_water_station(const ImageView& water_mask) noexcept {
    if (water_mask.empty() || !is_supported_aspect(water_mask.width(), water_mask.height())) {
        return std::nullopt;
    }
    const WaterFractions dbl = compute_station_water_fractions(water_mask, station_at(0));
    if (std::min(dbl.left, dbl.right) >= 0.35) {
        return 0;
    }
    const WaterFractions sgl = compute_station_water_fractions(water_mask, station_at(1));
    if (sgl.left >= 0.25 && sgl.right < 0.20) {
        return 1;
    }
    return std::nullopt;
}

std::optional<int> detect_water_topology_pose(const SixPondStation& station,
                                              const ImageView& water_mask,
                                              std::optional<double> yaw_deg,
                                              bool allow_station_relaxed,
                                              double double_near_front_min) noexcept {
    if (!yaw_deg.has_value() || std::abs(*yaw_deg) > 5.0) {
        return std::nullopt;
    }
    if (water_mask.empty() || !is_supported_aspect(water_mask.width(), water_mask.height())) {
        return std::nullopt;
    }

    const WaterFractions cov = compute_station_water_fractions(water_mask, station);
    if (!is_valid_station_water(station, cov)) {
        return std::nullopt;
    }

    // 双池站居中站在双池前宽步道，保留宽脚下检测框；单池站左侧紧邻刚路过的下池水角（x∈[460..555]），
    // 仅检测角色真实脚下中带 x∈[560..720]，防止贴岸正位被身后下池水角拉高至 >0.28 误拒。
    const double underfoot_water = station.is_double()
                                       ? mask_rect_ratio_720(water_mask, 460, 515, 820, 660)
                                       : mask_rect_ratio_720(water_mask, 560, 515, 720, 660);
    if (underfoot_water > 0.28) {
        return std::nullopt;
    }

    if (station.is_double()) {
        const double min_lr = allow_station_relaxed ? 0.36 : 0.48;
        if (std::min(cov.left, cov.right) < min_lr) {
            return std::nullopt;
        }
        // 双池站至少一侧为低池且延伸至角色身前（y∈[336..426]），防止走廊中段远望早停。
        const double near_front_water =
            std::max(mask_rect_ratio_720(water_mask, 250, 336, 565, 426),
                     mask_rect_ratio_720(water_mask, 715, 336, 1010, 426));
        const double near_min = allow_station_relaxed ? 0.36 : std::clamp(double_near_front_min, 0.50, 0.65);
        if (near_front_water < near_min) {
            return std::nullopt;
        }

        // 纯水体掩膜列投影干谷搜索中隔堤位置 x∈[512..716]，零 RGB 亮度依赖。
        int best_x = 600;
        double best_score = -1e9;
        for (int x = 512; x <= 716; x += 4) {
            const double strip_water = mask_rect_ratio_720(water_mask, x - 12, 196, x + 12, 384);
            const double left_nb = mask_rect_ratio_720(water_mask, x - 56, 196, x - 16, 384);
            const double right_nb = mask_rect_ratio_720(water_mask, x + 16, 196, x + 56, 384);
            const double side_support = std::min(left_nb, right_nb);
            const double center_bias = 1.0 - std::abs(static_cast<double>(x - 600)) / 220.0;
            const double score = (1.0 - strip_water) * 60.0 + side_support * 25.0 + center_bias * 6.0;
            if (score > best_score) {
                best_score = score;
                best_x = x;
            }
        }
        return std::clamp(best_x, 516, 712);
    }

    // 单池站（a2 / b2）：左侧目标单池（A1/B1）充盈于上中带 y∈[150..336]，右侧中庭干陆（含右上抬高邻池排斥）。
    // 注意真实六池布局中，单池下方 y∈[330..465] 为横向非水池墙/白沫带，再下方 y∈[430..719] 为刚路过的 A2/B2 下池水域；
    // 因此必须自上而下按行投影查找「上池实心水 -> 横向非水池墙带」的真实水陆断层，绝不能从底部倒扫落入下池水体。
    const double min_single_left = allow_station_relaxed ? 0.25 : 0.48;
    const double upper_right_water = mask_rect_ratio_720(water_mask, 726, 96, 1020, 244);
    if (cov.left < min_single_left || cov.right >= 0.20 || upper_right_water >= 0.16) {
        return std::nullopt;
    }

    const int mw = water_mask.width();
    const int mh = water_mask.height();
    const int mch = water_mask.channels();
    const int mx0 = std::clamp((220 * mw) / kRefWidth, 0, mw - 1);
    const int mx1 = std::clamp((560 * mw) / kRefWidth, mx0 + 1, mw);
    const int row_width = std::max(1, mx1 - mx0);
    auto row_water_frac = [&](int y_720) noexcept -> double {
        const int my = std::clamp((y_720 * mh) / kRefHeight, 0, mh - 1);
        const std::uint8_t* row = water_mask.row(my);
        int nz = 0;
        for (int mx = mx0; mx < mx1; ++mx) {
            if (row[static_cast<std::size_t>(mx) * static_cast<std::size_t>(mch)] > 0u) ++nz;
        }
        return static_cast<double>(nz) / static_cast<double>(row_width);
    };

    // 自上而下寻找上池实心水域的最低行（row_water >= 0.45）以及其下方紧接的横向干墙/白沫低谷。
    // 兼顾窄唇宽池（如 a2 cov_left=97%~99% 时 15~30px 横唇在 320x180 掩膜中仅跌至 ~0.40~0.48）与常规宽墙断层。
    int upper_water_last_y = -1;
    double upper_water_peak = 0.0;
    int wall_start_y = -1;
    int wall_min_y = -1;
    double wall_min_frac = 1.0;
    for (int y = 148; y <= 496; y += 4) {
        const double f = row_water_frac(y);
        if (wall_start_y < 0) {
            if (f >= 0.45) {
                upper_water_last_y = y;
                if (y <= 340) {
                    upper_water_peak = std::max(upper_water_peak, f);
                }
            }
            const bool hard_dip = (f <= 0.35);
            const bool rel_dip = (upper_water_peak >= 0.72 && f <= 0.50 && (upper_water_peak - f) >= 0.28);
            if (upper_water_last_y >= 200 && (hard_dip || rel_dip)) {
                wall_start_y = y;
                wall_min_y = y;
                wall_min_frac = f;
            }
        } else {
            if (f < wall_min_frac) {
                wall_min_frac = f;
                wall_min_y = y;
            }
            // 已越过横向干墙带重新进入下池实心水（f >= 0.60）时立即停止扫描，防止被下池干扰
            if (y >= wall_start_y + 16 && f >= 0.60) {
                break;
            }
        }
    }

    if (allow_station_relaxed) {
        if (wall_start_y >= 280) {
            return std::clamp(wall_min_y, 330, 485);
        }
        return 445;
    }

    // 严格到站判据（纯 water_mask 几何）：
    // 1) 上池底沿到达 y >= 316 且横向非水断层到达 y >= 324（防横瀑布墙仍在角色腰部上方早停致 A1 抛竿圈生入下池）；
    // 2) 若宽单池紧贴岸线且窄横唇被 320x180 语义掩膜轻微桥接，
    //    则以「上池北沿外已现足够干道（y∈[20..108] 水覆 <=0.25，即北岸已降过 y>=86px、横墙已落脚位 y=450 以下）
    //    + 角色脚前干台（x∈[608..780], y∈[390..515] <=0.18）」确认到站（Stage A9a 根治 A1 0/6 下池红球）。
    const bool wall_dip_ok =
        (wall_min_frac <= 0.35) ||
        (upper_water_peak >= 0.72 && wall_min_frac <= 0.50 && (upper_water_peak - wall_min_frac) >= 0.28);
    if (upper_water_last_y >= 316 && wall_start_y >= 324 && wall_start_y <= 492 && wall_dip_ok) {
        return std::clamp(wall_min_y, 340, 485);
    }
    if (cov.left >= 0.64 && upper_water_last_y >= 316) {
        const double front_water = mask_rect_ratio_720(water_mask, 220, 260, 520, 360);
        const double north_bank_water = mask_rect_ratio_720(water_mask, 220, 20, 560, 108);
        // 脚前干台右移至 x∈[608..780]，避免 B2 下池东沿（x≈560..585）误拒 b1→b2 完美到站（cov=99%）；
        // 同步支持 a2 窄抬高单池（cov_left≈68%~84%，front_water>=0.55）与 b2 满贴岸正位（cov_left>=0.80 且 front_water>=0.65，
        // 放宽北岸水带至 <=0.34，根治 p3_vid leg10 93% 到位仍白等 0.6s zncc_stall）。
        const double front_apron_water = mask_rect_ratio_720(water_mask, 608, 390, 780, 515);
        const double north_limit = (cov.left >= 0.80 && front_water >= 0.65) ? 0.34 : 0.25;
        if (front_water >= 0.55 && north_bank_water <= north_limit && front_apron_water <= 0.18) {
            return 440;
        }
    }
    return std::nullopt;
}

bool is_pond_water_ok(const SixPondStation& station,
                      std::string_view pond_id,
                      WaterFractions coverage,
                      std::optional<double> yaw_deg,
                      bool reel) noexcept {
    if (!station.has_pond(pond_id)) {
        return false;
    }
    if (!station.is_double()) {
        return is_valid_station_water(station, coverage) && (!reel || coverage.left >= 0.52);
    }
    const double threshold = reel ? 0.52 : 0.35;
    if (std::min(coverage.left, coverage.right) >= threshold) {
        return true;
    }
    if (reel && pond_id == station.ponds[0]) {
        return false;
    }
    const double active = (pond_id == station.ponds[0]) ? coverage.left : coverage.right;
    const double sibling = (pond_id == station.ponds[0]) ? coverage.right : coverage.left;
    if (active < threshold) {
        return false;
    }
    if (sibling >= 0.18) {
        return true;
    }
    return yaw_deg.has_value() && std::abs(*yaw_deg) <= 6.0;
}

// ============================================================================
// 自归一化极坐标透视签名与圆周互相关（对任意线性亮度/对比度变化不变）
// ============================================================================

PolarSignature compute_polar_signature(const ImageView& frame_bgr) {
    PolarSignature sig{};
    const Frame720View img = ensure_720_view(frame_bgr);
    if (img.empty()) {
        return sig;
    }
    constexpr int kR = PolarSignature::kRings;
    constexpr int kA = PolarSignature::kAngles;
    struct PolarSampleLut {
        bool valid = false;
        int ix = 0;
        int iy = 0;
        float w00 = 0.0f;
        float w10 = 0.0f;
        float w01 = 0.0f;
        float w11 = 0.0f;
    };
    static const std::array<PolarSampleLut, kR * kA> kLut = []() {
        std::array<PolarSampleLut, kR * kA> lut{};
        for (int ri = 0; ri < kR; ++ri) {
            const double r = static_cast<double>(160 + ri * 10);
            for (int ai = 0; ai < kA; ++ai) {
                const double rad = static_cast<double>(ai) * kDegToRad;
                const double gx = r * std::cos(rad);
                const double gy = r * std::sin(rad);
                const double s = 1.0 / (1.0 - kGroundPerspectiveP * kGroundAspectY * gy);
                const double u = 640.0 + gx * s;
                const double v = 450.0 + kGroundAspectY * gy * s;
                const bool ok = (v < 712.0 && u > 125.0 && u < 1155.0 &&
                                 (v > 310.0 || std::abs(u - 640.0) > 60.0) &&
                                 u >= 0.0 && v >= 0.0 && u < static_cast<double>(kRefWidth - 1) &&
                                 v < static_cast<double>(kRefHeight - 1));
                auto& entry = lut[static_cast<std::size_t>(ri * kA + ai)];
                entry.valid = ok;
                if (!ok) continue;
                entry.ix = static_cast<int>(u);
                entry.iy = static_cast<int>(v);
                const float fx = static_cast<float>(u - static_cast<double>(entry.ix));
                const float fy = static_cast<float>(v - static_cast<double>(entry.iy));
                entry.w00 = (1.0f - fx) * (1.0f - fy);
                entry.w10 = fx * (1.0f - fy);
                entry.w01 = (1.0f - fx) * fy;
                entry.w11 = fx * fy;
            }
        }
        return lut;
    }();

    sig.data.assign(static_cast<std::size_t>(kR * kA * 3), 0.0f);
    double sq_sum = 0.0;

    for (int ri = 0; ri < kR; ++ri) {
        std::array<float, kA * 3> raw{};
        double mean[3] = {0.0, 0.0, 0.0};
        double m2[3] = {0.0, 0.0, 0.0};
        int valid_cnt = 0;
        const std::size_t lut_ring = static_cast<std::size_t>(ri * kA);
        for (int ai = 0; ai < kA; ++ai) {
            const auto& e = kLut[lut_ring + static_cast<std::size_t>(ai)];
            if (!e.valid) continue;
            const std::uint8_t* p00 = img.view.ptr(e.ix, e.iy);
            const std::uint8_t* p10 = p00 + 3;
            const std::uint8_t* p01 = img.view.ptr(e.ix, e.iy + 1);
            const std::uint8_t* p11 = p01 + 3;
            for (int c = 0; c < 3; ++c) {
                const float val = static_cast<float>(p00[c]) * e.w00 + static_cast<float>(p10[c]) * e.w10 +
                                  static_cast<float>(p01[c]) * e.w01 + static_cast<float>(p11[c]) * e.w11;
                raw[static_cast<std::size_t>(ai * 3 + c)] = val;
                mean[c] += static_cast<double>(val);
            }
            ++valid_cnt;
        }
        if (valid_cnt <= 1) continue;
        for (int c = 0; c < 3; ++c) {
            mean[c] /= static_cast<double>(valid_cnt);
        }
        for (int ai = 0; ai < kA; ++ai) {
            if (!kLut[lut_ring + static_cast<std::size_t>(ai)].valid) continue;
            for (int c = 0; c < 3; ++c) {
                const double d = static_cast<double>(raw[static_cast<std::size_t>(ai * 3 + c)]) - mean[c];
                m2[c] += d * d;
            }
        }
        double inv_std[3] = {1.0, 1.0, 1.0};
        for (int c = 0; c < 3; ++c) {
            const double sd = std::sqrt(m2[c] / static_cast<double>(valid_cnt));
            inv_std[c] = 1.0 / std::max(sd, 4.0);
        }
        const std::size_t ring_base = static_cast<std::size_t>(ri * kA * 3);
        for (int ai = 0; ai < kA; ++ai) {
            if (!kLut[lut_ring + static_cast<std::size_t>(ai)].valid) continue;
            for (int c = 0; c < 3; ++c) {
                const float norm_v = std::clamp(
                    static_cast<float>((static_cast<double>(raw[static_cast<std::size_t>(ai * 3 + c)]) - mean[c]) *
                                       inv_std[c]),
                    -2.2f, 2.2f);
                sig.data[ring_base + static_cast<std::size_t>(ai * 3 + c)] = norm_v;
                sq_sum += static_cast<double>(norm_v) * static_cast<double>(norm_v);
            }
        }
    }
    sig.norm = std::sqrt(sq_sum);
    return sig;
}

PolarShiftResult estimate_polar_rotation_shift(const PolarSignature& prev,
                                               const PolarSignature& now) {
    PolarShiftResult out{};
    if (!prev.valid() || !now.valid()) {
        return out;
    }
    constexpr int kR = PolarSignature::kRings;
    constexpr int kA = PolarSignature::kAngles;

    auto eval_shift = [&](int s) -> double {
        double acc = 0.0;
        for (int ri = 0; ri < kR; ++ri) {
            const float* pa = prev.data.data() + static_cast<std::size_t>(ri * kA * 3);
            const float* pb = now.data.data() + static_cast<std::size_t>(ri * kA * 3);
            for (int ai = 0; ai < kA; ++ai) {
                const int bi = (ai - s + kA) % kA;
                const float* a3 = pa + static_cast<std::size_t>(ai * 3);
                const float* b3 = pb + static_cast<std::size_t>(bi * 3);
                acc += static_cast<double>(a3[0]) * static_cast<double>(b3[0]) +
                       static_cast<double>(a3[1]) * static_cast<double>(b3[1]) +
                       static_cast<double>(a3[2]) * static_cast<double>(b3[2]);
            }
        }
        return acc;
    };

    int best_s = 0;
    double best_val = -1e18;
    for (int s = 0; s < kA; s += 3) {
        const double v = eval_shift(s);
        if (v > best_val) {
            best_val = v;
            best_s = s;
        }
    }
    const int center = best_s;
    for (int off = -4; off <= 4; ++off) {
        const int s = (center + off + kA) % kA;
        const double v = eval_shift(s);
        if (v > best_val) {
            best_val = v;
            best_s = s;
        }
    }
    out.delta_deg = ((best_s + 180) % 360) - 180;
    out.quality = best_val / std::max(1e-8, prev.norm * now.norm);
    return out;
}

double unwrap_grid_angle(double before_deg,
                         double after_deg,
                         double measured_deg,
                         double period_deg) noexcept {
    if (!(period_deg > 0.0)) {
        return before_deg - after_deg;
    }
    const double delta = before_deg - after_deg;
    return delta + period_deg * std::round((measured_deg - delta) / period_deg);
}

// ============================================================================
// 光照无关 ZNCC 进度检测、水域自适应拉伸与相对疾跑判定
// ============================================================================

double compute_roi_zncc(const ImageView& prev_720, const ImageView& cur_720) noexcept {
    if (prev_720.empty() || cur_720.empty() ||
        prev_720.width() < 1080 || prev_720.height() < 440 ||
        prev_720.width() != cur_720.width() || prev_720.height() != cur_720.height() ||
        prev_720.channels() < 3 || cur_720.channels() < 3) {
        return 0.0;
    }
    // 右上无 HUD 纯地面/中景区 x∈[736..908], y∈[168..312]（严格避开右侧跳跃/攀爬按钮与顶部图标）。
    double sum_a = 0.0;
    double sum_b = 0.0;
    double sum_aa = 0.0;
    double sum_bb = 0.0;
    double sum_ab = 0.0;
    int cnt = 0;
    const int ch_a = prev_720.channels();
    const int ch_b = cur_720.channels();

    for (int y = 168; y <= 312; y += 6) {
        const std::uint8_t* ra = prev_720.row(y);
        const std::uint8_t* rb = cur_720.row(y);
        for (int x = 736; x <= 908; x += 6) {
            const std::uint8_t* pa = ra + static_cast<std::size_t>(x) * static_cast<std::size_t>(ch_a);
            const std::uint8_t* pb = rb + static_cast<std::size_t>(x) * static_cast<std::size_t>(ch_b);
            const double la = static_cast<double>(common::luma_rec601_u8(pa[0], pa[1], pa[2]));
            const double lb = static_cast<double>(common::luma_rec601_u8(pb[0], pb[1], pb[2]));
            sum_a += la;
            sum_b += lb;
            sum_aa += la * la;
            sum_bb += lb * lb;
            sum_ab += la * lb;
            ++cnt;
        }
    }
    if (cnt <= 1) {
        return 0.0;
    }
    const double n = static_cast<double>(cnt);
    const double var_a = std::max(0.0, sum_aa - (sum_a * sum_a) / n);
    const double var_b = std::max(0.0, sum_bb - (sum_b * sum_b) / n);
    const double flat_thr = 2.25 * n; // std < 1.5 视为纯平坦无纹理区
    if (var_a < flat_thr && var_b < flat_thr) {
        // 两帧都平坦且亮度均值近乎相同 -> 静止；否则视为变化
        return (std::abs(sum_a - sum_b) / n < 2.0) ? 1.0 : 0.0;
    }
    if (var_a < flat_thr || var_b < flat_thr) {
        return 0.0;
    }
    const double cov = sum_ab - (sum_a * sum_b) / n;
    return std::clamp(cov / std::sqrt(var_a * var_b), -1.0, 1.0);
}

Image normalize_six_pond_frame_adaptive(const ImageView& raw_frame,
                                        const ImageView& water_mask_small) {
    if (raw_frame.empty() || raw_frame.channels() < 3 || water_mask_small.empty()) {
        return {};
    }
    const int fw = raw_frame.width();
    const int fh = raw_frame.height();
    const int fc = raw_frame.channels();
    const int mw = water_mask_small.width();
    const int mh = water_mask_small.height();
    const int mc = water_mask_small.channels();

    // 仅统计水域掩膜内像素亮度分布，得出无硬编码色温阈值的 P5 / P95 动态范围。
    std::array<std::int64_t, 256> hist{};
    std::int64_t total = 0;
    const int step = std::max(1, mw / 160);
    for (int my = 0; my < mh; my += step) {
        const std::uint8_t* mrow = water_mask_small.row(my);
        const int fy = std::clamp((my * fh + mh / 2) / mh, 0, fh - 1);
        const std::uint8_t* frow = raw_frame.row(fy);
        for (int mx = 0; mx < mw; mx += step) {
            if (mrow[static_cast<std::size_t>(mx) * static_cast<std::size_t>(mc)] == 0u) {
                continue;
            }
            const int fx = std::clamp((mx * fw + mw / 2) / mw, 0, fw - 1);
            const std::uint8_t* p = frow + static_cast<std::size_t>(fx) * static_cast<std::size_t>(fc);
            const std::uint8_t luma = common::luma_rec601_u8(p[0], p[1], p[2]);
            ++hist[luma];
            ++total;
        }
    }
    if (total < 120) {
        return {};
    }
    auto find_quantile = [&](double q) -> int {
        const std::int64_t target = static_cast<std::int64_t>(q * static_cast<double>(total));
        std::int64_t acc = 0;
        for (int v = 0; v < 256; ++v) {
            acc += hist[static_cast<std::size_t>(v)];
            if (acc >= target) return v;
        }
        return 255;
    };
    const int p5 = find_quantile(0.05);
    const int p95 = find_quantile(0.95);
    const int span = p95 - p5;
    // 常规明亮清晰水域无需重映射；仅在暗夜低亮度或雾/雪/昏低对比压缩时做单调平滑拉伸。
    if (p95 >= 115 && span >= 55) {
        return {};
    }

    const double lo = static_cast<double>(p5);
    const double eff_span = std::max(18.0, static_cast<double>(span));
    const double gain = std::clamp(185.0 / eff_span, 1.0, 3.2);
    std::array<std::uint8_t, 256> lut{};
    for (int v = 0; v < 256; ++v) {
        const double mapped = 35.0 + (static_cast<double>(v) - lo) * gain;
        lut[static_cast<std::size_t>(v)] = static_cast<std::uint8_t>(std::clamp(std::lround(mapped), 0L, 255L));
    }

    Image out(fw, fh, 3);
    for (int y = 0; y < fh; ++y) {
        const std::uint8_t* src = raw_frame.row(y);
        std::uint8_t* dst = out.row(y);
        for (int x = 0; x < fw; ++x) {
            const std::uint8_t* sp = src + static_cast<std::size_t>(x) * static_cast<std::size_t>(fc);
            std::uint8_t* dp = dst + static_cast<std::size_t>(x) * 3u;
            dp[0] = lut[sp[0]];
            dp[1] = lut[sp[1]];
            dp[2] = lut[sp[2]];
        }
    }
    return out;
}

bool detect_six_pond_sprinting_relative(const ImageView& frame_bgr,
                                        const CoordMapper& mapper) noexcept {
    return petit::detect_sprint_ring_relative(frame_bgr, mapper);
}

Image build_six_pond_hud_valid_mask_small(int w, int h, const CoordMapper* mapper) {
    Image m(w, h, 1, 255);
    if (w <= 0 || h <= 0) {
        return m;
    }
    int top_y = 0;
    int tl_x = 0;
    int tl_y = 0;
    int br_x = 0;
    int br_y = 0;
    int cast_x = 0;
    int cast_y = 0;
    double fw = 1280.0;
    double fh = 720.0;
    double joy_cx_full = 266.0;
    double joy_cy_full = 523.0;
    double joy_r_full = 112.0;

    if (mapper != nullptr) {
        fw = static_cast<double>(std::max(1, mapper->frame_width()));
        fh = static_cast<double>(std::max(1, mapper->frame_height()));
        const double fx = static_cast<double>(w) / fw;
        const double fy = static_cast<double>(h) / fh;
        const Rect safe = mapper->safe_rect();
        const double s = std::max(0.25, mapper->scale());

        // 仅遮挡不透明顶栏与左上任务/图钉实体小方钮（x<205, y<148），释放半透明任务文字覆盖的 A1/B1/A3/B3 开阔水面。
        top_y = static_cast<int>(std::lround((safe.y + 90.0 * s) * fy));
        tl_x = static_cast<int>(std::lround((safe.x + 205.0 * s) * fx));
        tl_y = static_cast<int>(std::lround((safe.y + 148.0 * s) * fy));
        br_x = static_cast<int>(std::lround((safe.right() - 320.0 * s) * fx));
        br_y = static_cast<int>(std::lround((safe.bottom() - 200.0 * s) * fy));
        cast_x = static_cast<int>(std::lround((safe.right() - 245.0 * s) * fx));
        cast_y = static_cast<int>(std::lround((safe.bottom() - 275.0 * s) * fy));
        joy_cx_full = static_cast<double>(safe.x) + 266.0 * s;
        joy_cy_full = static_cast<double>(safe.bottom()) - 197.0 * s;
        joy_r_full = 112.0 * s;
    } else {
        const double sx = static_cast<double>(w) / 1280.0;
        const double sy = static_cast<double>(h) / 720.0;
        top_y = static_cast<int>(std::lround(90.0 * sy));
        tl_x = static_cast<int>(std::lround(205.0 * sx));
        tl_y = static_cast<int>(std::lround(148.0 * sy));
        br_x = static_cast<int>(std::lround(960.0 * sx));
        br_y = static_cast<int>(std::lround(520.0 * sy));
        cast_x = static_cast<int>(std::lround(1035.0 * sx));
        cast_y = static_cast<int>(std::lround(445.0 * sy));
    }

    const double inv_fx = fw / static_cast<double>(w);
    const double inv_fy = fh / static_cast<double>(h);
    const double px_off = (w < static_cast<int>(std::lround(fw))) ? 0.5 : 0.0;
    const double py_off = (h < static_cast<int>(std::lround(fh))) ? 0.5 : 0.0;
    const double joy_r2 = joy_r_full * joy_r_full;

    for (int y = 0; y < h; ++y) {
        std::uint8_t* r = m.row(y);
        const double py_full = (static_cast<double>(y) + py_off) * inv_fy;
        const double dy = py_full - joy_cy_full;
        const double dy2 = dy * dy;
        for (int x = 0; x < w; ++x) {
            if (y < top_y || (y < tl_y && x < tl_x) ||
                (y >= br_y && x >= br_x) || (y >= cast_y && x >= cast_x)) {
                r[x] = 0;
                continue;
            }
            const double px_full = (static_cast<double>(x) + px_off) * inv_fx;
            const double dx = px_full - joy_cx_full;
            if (dx * dx + dy2 <= joy_r2) {
                r[x] = 0;
            }
        }
    }
    return m;
}

std::vector<FishShadow> filter_six_pond_onnx_fish_boxes(const ImageView& frame_bgr,
                                                        const CoordMapper& mapper,
                                                        const std::vector<FishDetBox>& boxes,
                                                        const ImageView& water_mask_small,
                                                        std::string_view target_quality,
                                                        double min_y_720,
                                                        double max_y_720,
                                                        double water_tol_px_720) {
    std::vector<FishShadow> out;
    if (boxes.empty() || frame_bgr.empty() || water_mask_small.empty() || water_mask_small.channels() != 1) {
        return out;
    }
    constexpr int kWorkW = 320;
    constexpr int kWorkH = 180;
    const int fw = frame_bgr.width();
    const int fh = frame_bgr.height();
    const Rect safe = mapper.safe_rect();
    const double ui_s = std::max(0.25, mapper.scale());
    const double rx = static_cast<double>(fw) / static_cast<double>(std::max(1, mapper.frame_width()));
    const double ry = static_cast<double>(fh) / static_cast<double>(std::max(1, mapper.frame_height()));
    const double safe_x0 = static_cast<double>(safe.x) * rx;
    const double safe_y0 = static_cast<double>(safe.y) * ry;
    const double safe_x1 = static_cast<double>(safe.right()) * rx;
    const double frame_s = std::max(0.25, ui_s * ry);
    const Point player_pt{
        static_cast<int>(std::lround(0.5 * (safe_x0 + safe_x1))),
        static_cast<int>(std::lround(safe_y0 + 410.0 * frame_s)),
    };

    const Image hud_valid = build_six_pond_hud_valid_mask_small(kWorkW, kWorkH, &mapper);
    const std::vector<float> dist_to_water = compute_edt_l2(water_mask_small);

    const double min_y = safe_y0 + min_y_720 * frame_s;
    const double max_y = safe_y0 + max_y_720 * frame_s;
    const double min_x = safe_x0 + 12.0 * frame_s;
    const double max_x = safe_x1 - 12.0 * frame_s;

    for (const auto& b : boxes) {
        const double bw = b.x2 - b.x1;
        const double bh = b.y2 - b.y1;
        if (bw <= 1.0 || bh <= 1.0) continue;
        const double fcx = 0.5 * (b.x1 + b.x2);
        const double fcy = 0.5 * (b.y1 + b.y2);
        if (fcy < min_y || fcy > max_y || fcx < min_x || fcx > max_x) {
            continue;
        }
        const int hx = std::clamp(static_cast<int>(std::lround(fcx * kWorkW / std::max(1, fw))), 0, kWorkW - 1);
        const int hy = std::clamp(static_cast<int>(std::lround(fcy * kWorkH / std::max(1, fh))), 0, kWorkH - 1);
        if (hud_valid.row(hy)[hx] == 0) {
            continue;
        }

        const FishWaterGateDetail gate = evaluate_fish_water_gate(
            b, fw, fh, frame_s, water_mask_small, {},
            &dist_to_water, water_tol_px_720, /*strict_water_inside=*/false, /*bazaar_layout=*/false, {});
        if (!gate.passed) {
            continue;
        }

        if (std::abs(fcx - player_pt.x) <= 28.0 * frame_s &&
            fcy >= (player_pt.y - 72.0 * frame_s) &&
            fcy <= (player_pt.y + 24.0 * frame_s) &&
            (!gate.center_in_water || gate.interior_hits < 5) && !gate.rescued_hollow_in_water) {
            continue;
        }

        FishShadow fs{};
        fs.cx = static_cast<int>(std::lround(fcx));
        fs.cy = static_cast<int>(std::lround(fcy));
        fs.box = {static_cast<int>(std::floor(b.x1)),
                  static_cast<int>(std::floor(b.y1)),
                  std::max(1, static_cast<int>(std::ceil(bw))),
                  std::max(1, static_cast<int>(std::ceil(bh)))};
        fs.area_px_720 = std::max(
            1, static_cast<int>(std::lround((bw * bh * 0.55) / (frame_s * frame_s))));
        fs.score = b.score;
        fs.peak_contrast = b.score * 100.0;
        fs.is_gold = b.is_gold;
        fs.from_onnx = true;
        fs.branch = b.is_gold ? "ai_gold" : "ai_fish";
        fs.quality = classify_fish_quality(fs);
        out.push_back(std::move(fs));
    }

    std::erase_if(out, [&](const FishShadow& f) { return !matches_target_quality(f, target_quality); });
    sort_fish_shadows(out, player_pt, target_quality);
    return out;
}

} // namespace petit::six_pond
