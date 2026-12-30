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
#include "petit/common/vision/connected_components.hpp"

namespace petit::six_pond {

namespace {

constexpr double kPi = std::numbers::pi;
constexpr double kRadToDeg = 180.0 / kPi;
constexpr double kDegToRad = kPi / 180.0;

inline bool is_foam_hsv(std::uint8_t h, std::uint8_t s, std::uint8_t v) noexcept {
    return (v > 137u) && (((h >= 76u && h <= 125u) && s < 186u) || (s < 58u));
}

inline int median_int_sorted(const std::vector<int>& sorted) noexcept {
    if (sorted.empty()) {
        return 0;
    }
    const std::size_t n = sorted.size();
    if ((n & 1u) != 0u) {
        return sorted[n / 2u];
    }
    return static_cast<int>((sorted[n / 2u - 1u] + sorted[n / 2u]) / 2);
}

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

Image flip_horizontal_bgr(const ImageView& src) {
    if (src.empty() || src.channels() < 3) {
        return {};
    }
    const int w = src.width();
    const int h = src.height();
    const int c = src.channels();
    Image dst(w, h, 3);
    for (int y = 0; y < h; ++y) {
        const std::uint8_t* srow = src.row(y);
        std::uint8_t* drow = dst.row(y);
        for (int x = 0; x < w; ++x) {
            const int sx = w - 1 - x;
            const std::uint8_t* sp = srow + static_cast<std::size_t>(sx) * static_cast<std::size_t>(c);
            std::uint8_t* dp = drow + static_cast<std::size_t>(x) * 3u;
            dp[0] = sp[0];
            dp[1] = sp[1];
            dp[2] = sp[2];
        }
    }
    return dst;
}

// 将 320x180 或任意尺寸水体掩膜映射到 1280x720 坐标系下查询单像素是否非零。
inline bool water_mask_nonzero_at_720(const ImageView& mask, int x720, int y720) noexcept {
    if (mask.empty()) {
        return false;
    }
    const int mw = mask.width();
    const int mh = mask.height();
    const int mx = std::clamp((x720 * mw) / kRefWidth, 0, mw - 1);
    const int my = std::clamp((y720 * mh) / kRefHeight, 0, mh - 1);
    return mask.row(my)[mx * mask.channels()] > 0u;
}

// 5x5 高斯模糊（sigma=1.05）用于路面双边缘条纹提取，零 OpenCV 依赖。
std::vector<float> gaussian_blur_5x5(const std::vector<float>& src, int w, int h) {
    static constexpr std::array<float, 5> kK = {0.068f, 0.242f, 0.380f, 0.242f, 0.068f};
    std::vector<float> tmp(static_cast<std::size_t>(w) * static_cast<std::size_t>(h), 0.0f);
    std::vector<float> dst(static_cast<std::size_t>(w) * static_cast<std::size_t>(h), 0.0f);
    for (int y = 0; y < h; ++y) {
        const std::size_t row_off = static_cast<std::size_t>(y) * static_cast<std::size_t>(w);
        for (int x = 0; x < w; ++x) {
            float acc = 0.0f;
            for (int k = -2; k <= 2; ++k) {
                const int sx = std::clamp(x + k, 0, w - 1);
                acc += kK[static_cast<std::size_t>(k + 2)] * src[row_off + static_cast<std::size_t>(sx)];
            }
            tmp[row_off + static_cast<std::size_t>(x)] = acc;
        }
    }
    for (int y = 0; y < h; ++y) {
        const std::size_t dst_off = static_cast<std::size_t>(y) * static_cast<std::size_t>(w);
        for (int x = 0; x < w; ++x) {
            float acc = 0.0f;
            for (int k = -2; k <= 2; ++k) {
                const int sy = std::clamp(y + k, 0, h - 1);
                acc += kK[static_cast<std::size_t>(k + 2)] *
                       tmp[static_cast<std::size_t>(sy) * static_cast<std::size_t>(w) + static_cast<std::size_t>(x)];
            }
            dst[dst_off + static_cast<std::size_t>(x)] = acc;
        }
    }
    return dst;
}

// 3x3 高斯模糊（sigma=0.85），用于 Canny 双岸边检测。
std::vector<float> gaussian_blur_3x3(const std::vector<float>& src, int w, int h) {
    static constexpr std::array<float, 3> kK = {0.25f, 0.50f, 0.25f};
    std::vector<float> tmp(static_cast<std::size_t>(w) * static_cast<std::size_t>(h), 0.0f);
    std::vector<float> dst(static_cast<std::size_t>(w) * static_cast<std::size_t>(h), 0.0f);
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

// 1D 滑动窗口最大值膨胀（沿 X 或沿 Y，半宽 r）。
std::vector<float> dilate_1d_max(const std::vector<float>& src, int w, int h, int radius, bool along_x) {
    std::vector<float> dst(static_cast<std::size_t>(w) * static_cast<std::size_t>(h), 0.0f);
    if (along_x) {
        for (int y = 0; y < h; ++y) {
            const std::size_t row_off = static_cast<std::size_t>(y) * static_cast<std::size_t>(w);
            for (int x = 0; x < w; ++x) {
                float mx = src[row_off + static_cast<std::size_t>(x)];
                const int x0 = std::max(0, x - radius);
                const int x1 = std::min(w - 1, x + radius);
                for (int k = x0; k <= x1; ++k) {
                    mx = std::max(mx, src[row_off + static_cast<std::size_t>(k)]);
                }
                dst[row_off + static_cast<std::size_t>(x)] = mx;
            }
        }
    } else {
        for (int y = 0; y < h; ++y) {
            const int y0 = std::max(0, y - radius);
            const int y1 = std::min(h - 1, y + radius);
            const std::size_t dst_off = static_cast<std::size_t>(y) * static_cast<std::size_t>(w);
            for (int x = 0; x < w; ++x) {
                float mx = src[static_cast<std::size_t>(y) * static_cast<std::size_t>(w) + static_cast<std::size_t>(x)];
                for (int k = y0; k <= y1; ++k) {
                    mx = std::max(mx, src[static_cast<std::size_t>(k) * static_cast<std::size_t>(w) +
                                          static_cast<std::size_t>(x)]);
                }
                dst[dst_off + static_cast<std::size_t>(x)] = mx;
            }
        }
    }
    return dst;
}

// 对齐上游 edge_stripes：通过有符号 Sobel 正负梯度对定位白色亮条纹的双侧边界。
void compute_edge_stripes(const ImageView& region_bgr,
                          std::vector<std::uint8_t>& out_across,
                          std::vector<std::uint8_t>& out_down) {
    const int w = region_bgr.width();
    const int h = region_bgr.height();
    const std::size_t n = static_cast<std::size_t>(w) * static_cast<std::size_t>(h);
    std::vector<float> gray(n, 0.0f);
    const int ch = region_bgr.channels();
    for (int y = 0; y < h; ++y) {
        const std::uint8_t* row = region_bgr.row(y);
        const std::size_t off = static_cast<std::size_t>(y) * static_cast<std::size_t>(w);
        for (int x = 0; x < w; ++x) {
            const std::uint8_t* p = row + static_cast<std::size_t>(x) * static_cast<std::size_t>(ch);
            gray[off + static_cast<std::size_t>(x)] =
                static_cast<float>(common::luma_rec601_u8(p[0], p[1], p[2]));
        }
    }
    const auto blurred = gaussian_blur_5x5(gray, w, h);

    auto build_pair = [&](bool horizontal_arm, int shift_d) -> std::vector<std::uint8_t> {
        // horizontal_arm=true -> Sobel Y (dx=0, dy=1)，沿 Y 膨胀 7x1，沿 Y 平移 d=8。
        // horizontal_arm=false -> Sobel X (dx=1, dy=0)，沿 X 膨胀 1x7，沿 X 平移 d=9。
        std::vector<float> pos(n, 0.0f);
        std::vector<float> neg(n, 0.0f);
        for (int y = 1; y + 1 < h; ++y) {
            for (int x = 1; x + 1 < w; ++x) {
                const auto at = [&](int sx, int sy) -> float {
                    return blurred[static_cast<std::size_t>(sy) * static_cast<std::size_t>(w) +
                                   static_cast<std::size_t>(sx)];
                };
                float g = 0.0f;
                if (horizontal_arm) {
                    g = (-at(x - 1, y - 1) - 2.0f * at(x, y - 1) - at(x + 1, y - 1)) +
                        (at(x - 1, y + 1) + 2.0f * at(x, y + 1) + at(x + 1, y + 1));
                } else {
                    g = (-at(x - 1, y - 1) - 2.0f * at(x - 1, y) - at(x - 1, y + 1)) +
                        (at(x + 1, y - 1) + 2.0f * at(x + 1, y) + at(x + 1, y + 1));
                }
                const std::size_t idx = static_cast<std::size_t>(y) * static_cast<std::size_t>(w) +
                                        static_cast<std::size_t>(x);
                pos[idx] = g;
                neg[idx] = -g;
            }
        }
        const auto rise = dilate_1d_max(pos, w, h, 3, !horizontal_arm);
        const auto fall = dilate_1d_max(neg, w, h, 3, !horizontal_arm);
        std::vector<std::uint8_t> res(n, 0u);
        for (int y = 0; y < h; ++y) {
            for (int x = 0; x < w; ++x) {
                float r_val = 0.0f;
                float f_val = 0.0f;
                if (horizontal_arm) {
                    const int yr = ((y - shift_d) % h + h) % h;
                    const int yf = ((y + shift_d) % h + h) % h;
                    r_val = rise[static_cast<std::size_t>(yr) * static_cast<std::size_t>(w) + static_cast<std::size_t>(x)];
                    f_val = fall[static_cast<std::size_t>(yf) * static_cast<std::size_t>(w) + static_cast<std::size_t>(x)];
                } else {
                    const int xr = ((x - shift_d) % w + w) % w;
                    const int xf = ((x + shift_d) % w + w) % w;
                    r_val = rise[static_cast<std::size_t>(y) * static_cast<std::size_t>(w) + static_cast<std::size_t>(xr)];
                    f_val = fall[static_cast<std::size_t>(y) * static_cast<std::size_t>(w) + static_cast<std::size_t>(xf)];
                }
                const float mn = std::clamp(std::min(r_val, f_val), 0.0f, 55.0f);
                res[static_cast<std::size_t>(y) * static_cast<std::size_t>(w) + static_cast<std::size_t>(x)] =
                    static_cast<std::uint8_t>(mn);
            }
        }
        return res;
    };

    out_across = build_pair(/*horizontal_arm=*/true, 8);
    out_down = build_pair(/*horizontal_arm=*/false, 9);
}

// 对齐上游 edge_yaw：使用梯度切向透视反平化加权投票估计正交路面网格角（(-45, 45] 度）。
std::optional<double> estimate_channel_orthogonal_yaw(const std::vector<float>& chan, int w, int h) {
    if (w < 16 || h < 16) {
        return std::nullopt;
    }
    // 1. 3x3 高斯降噪 + Sobel 梯度提取强边缘像素
    const auto smooth = gaussian_blur_3x3(chan, w, h);
    struct EdgeVote {
        double deg = 0.0;
        double weight = 0.0;
    };
    std::vector<EdgeVote> votes;
    votes.reserve(static_cast<std::size_t>(w) * static_cast<std::size_t>(h) / 6u);

    // 透视反平化：将局部切向量 (tx, ty) 经 flat(a, b) 雅可比矩阵映射回地面平面，
    // 确保斜向透视收敛边还原为真实正交角度。
    constexpr double kP = 0.00076;
    double total_weight = 0.0;
    for (int y = 2; y + 2 < h; ++y) {
        const double b = static_cast<double>(y) * 2.0;
        const double s = 1.0 + kP * (b - 360.0);
        const double inv_s = 1.0 / std::max(0.25, s);
        const double inv_s2 = inv_s * inv_s;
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
            if (mag < 28.0) {
                continue;
            }
            // 图像边切向量为 (-gy, gx)
            const double tx = -gy;
            const double ty = gx;
            const double a = static_cast<double>(x) * 2.0;
            // d/dt [ (a - 468)/s ] = tx/s - (a - 468)*kP*ty/s^2
            // d/dt [ (b - 360)/(0.78*s) ] = (ty / 0.78) * (1/s - (b - 360)*kP/s^2) = ty / (0.78 * s^2)
            const double fx = tx * inv_s - (a - 468.0) * kP * ty * inv_s2;
            const double fy = (ty / 0.78) * inv_s2;
            const double fmag = std::hypot(fx, fy);
            if (fmag < 1e-6) {
                continue;
            }
            const double deg = std::atan2(fy, fx) * kRadToDeg;
            const double wt = std::min(mag, 220.0);
            votes.push_back(EdgeVote{deg, wt});
            total_weight += wt;
        }
    }
    // 对齐上游 275px 强线段最低总权重门限（按像素梯度折算）
    if (votes.size() < 45u || total_weight < 2400.0) {
        return std::nullopt;
    }

    // 2. 90° 正交周期 1° 桶三角核投票（O(1) 仅更新 ±5 邻近桶，与全桶 fmod 严格等价）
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
    if (near_sum < total_weight * 0.30) {
        return std::nullopt;
    }
    double angle = base_deg + (weighted_diff / std::max(1e-9, near_sum));
    angle = std::fmod(angle + 45.0, 90.0);
    if (angle < 0.0) angle += 90.0;
    angle -= 45.0;
    return angle;
}

// 纯 C++ Canny 边缘检测（3x3 高斯 + Sobel + 非极大抑制 + 24/58 滞后阈值）。
double canny_axis_coverage(const ImageView& roi_bgr, bool check_rows_have_edge) {
    const int w = roi_bgr.width();
    const int h = roi_bgr.height();
    if (w < 3 || h < 3 || roi_bgr.channels() < 3) {
        return 0.0;
    }
    const std::size_t n = static_cast<std::size_t>(w) * static_cast<std::size_t>(h);
    std::vector<float> gray(n, 0.0f);
    const int ch = roi_bgr.channels();
    for (int y = 0; y < h; ++y) {
        const std::uint8_t* row = roi_bgr.row(y);
        const std::size_t off = static_cast<std::size_t>(y) * static_cast<std::size_t>(w);
        for (int x = 0; x < w; ++x) {
            const std::uint8_t* p = row + static_cast<std::size_t>(x) * static_cast<std::size_t>(ch);
            gray[off + static_cast<std::size_t>(x)] =
                static_cast<float>(common::luma_rec601_u8(p[0], p[1], p[2]));
        }
    }
    const auto sm = gaussian_blur_3x3(gray, w, h);
    std::vector<float> mag(n, 0.0f);
    std::vector<std::uint8_t> dir_q(n, 0u);
    for (int y = 1; y + 1 < h; ++y) {
        for (int x = 1; x + 1 < w; ++x) {
            const auto at = [&](int sx, int sy) -> float {
                return sm[static_cast<std::size_t>(sy) * static_cast<std::size_t>(w) +
                          static_cast<std::size_t>(sx)];
            };
            const float gx =
                (-at(x - 1, y - 1) - 2.0f * at(x - 1, y) - at(x - 1, y + 1)) +
                (at(x + 1, y - 1) + 2.0f * at(x + 1, y) + at(x + 1, y + 1));
            const float gy =
                (-at(x - 1, y - 1) - 2.0f * at(x, y - 1) - at(x + 1, y - 1)) +
                (at(x - 1, y + 1) + 2.0f * at(x, y + 1) + at(x + 1, y + 1));
            const std::size_t idx = static_cast<std::size_t>(y) * static_cast<std::size_t>(w) +
                                    static_cast<std::size_t>(x);
            mag[idx] = std::abs(gx) + std::abs(gy); // OpenCV 默认 Canny L1 范数
            double ang = std::atan2(gy, gx) * kRadToDeg;
            if (ang < 0.0) ang += 180.0;
            if (ang < 22.5 || ang >= 157.5) dir_q[idx] = 0u;
            else if (ang < 67.5) dir_q[idx] = 1u;
            else if (ang < 112.5) dir_q[idx] = 2u;
            else dir_q[idx] = 3u;
        }
    }

    // 非极大抑制 + 强/弱边缘分类
    std::vector<std::uint8_t> state(n, 0u); // 0=无, 1=弱(>=24), 2=强(>=58)
    std::vector<int> stack;
    stack.reserve(n / 8u);
    for (int y = 1; y + 1 < h; ++y) {
        for (int x = 1; x + 1 < w; ++x) {
            const std::size_t idx = static_cast<std::size_t>(y) * static_cast<std::size_t>(w) +
                                    static_cast<std::size_t>(x);
            const float m = mag[idx];
            if (m < 24.0f) continue;
            float n1 = 0.0f;
            float n2 = 0.0f;
            const auto at_m = [&](int sx, int sy) -> float {
                return mag[static_cast<std::size_t>(sy) * static_cast<std::size_t>(w) +
                           static_cast<std::size_t>(sx)];
            };
            switch (dir_q[idx]) {
            case 0u: n1 = at_m(x - 1, y); n2 = at_m(x + 1, y); break;
            case 1u: n1 = at_m(x - 1, y - 1); n2 = at_m(x + 1, y + 1); break;
            case 2u: n1 = at_m(x, y - 1); n2 = at_m(x, y + 1); break;
            default: n1 = at_m(x + 1, y - 1); n2 = at_m(x - 1, y + 1); break;
            }
            if (m < n1 || m < n2) continue;
            if (m >= 58.0f) {
                state[idx] = 2u;
                stack.push_back(static_cast<int>(idx));
            } else {
                state[idx] = 1u;
            }
        }
    }

    // 滞后连通传播
    while (!stack.empty()) {
        const int cur = stack.back();
        stack.pop_back();
        const int cy = cur / w;
        const int cx = cur % w;
        for (int dy = -1; dy <= 1; ++dy) {
            for (int dx = -1; dx <= 1; ++dx) {
                if (dx == 0 && dy == 0) continue;
                const int nx = cx + dx;
                const int ny = cy + dy;
                if (nx <= 0 || nx + 1 >= w || ny <= 0 || ny + 1 >= h) continue;
                const std::size_t ni = static_cast<std::size_t>(ny) * static_cast<std::size_t>(w) +
                                       static_cast<std::size_t>(nx);
                if (state[ni] == 1u) {
                    state[ni] = 2u;
                    stack.push_back(static_cast<int>(ni));
                }
            }
        }
    }

    if (check_rows_have_edge) {
        int hit_rows = 0;
        for (int y = 0; y < h; ++y) {
            const std::size_t row_off = static_cast<std::size_t>(y) * static_cast<std::size_t>(w);
            for (int x = 0; x < w; ++x) {
                if (state[row_off + static_cast<std::size_t>(x)] == 2u) {
                    ++hit_rows;
                    break;
                }
            }
        }
        return static_cast<double>(hit_rows) / static_cast<double>(h);
    }
    int hit_cols = 0;
    for (int x = 0; x < w; ++x) {
        for (int y = 0; y < h; ++y) {
            if (state[static_cast<std::size_t>(y) * static_cast<std::size_t>(w) + static_cast<std::size_t>(x)] == 2u) {
                ++hit_cols;
                break;
            }
        }
    }
    return static_cast<double>(hit_cols) / static_cast<double>(w);
}

// 二值掩膜 L2 近似距离变换（两次 3x3 倒角扫描，精度足够选点且耗时 < 1.5ms）。
std::vector<float> chamfer_distance_l2(const ImageView& mask) {
    const int w = mask.width();
    const int h = mask.height();
    const std::size_t n = static_cast<std::size_t>(w) * static_cast<std::size_t>(h);
    constexpr float kInf = 1e6f;
    constexpr float kDiag = 1.41421356f;
    std::vector<float> dist(n, 0.0f);
    const int ch = mask.channels();
    for (int y = 0; y < h; ++y) {
        const std::uint8_t* row = mask.row(y);
        const std::size_t off = static_cast<std::size_t>(y) * static_cast<std::size_t>(w);
        for (int x = 0; x < w; ++x) {
            const bool inside = row[static_cast<std::size_t>(x) * static_cast<std::size_t>(ch)] > 0u;
            const bool on_border = (x == 0 || y == 0 || x == w - 1 || y == h - 1);
            dist[off + static_cast<std::size_t>(x)] = (inside && !on_border) ? kInf : 0.0f;
        }
    }
    for (int y = 1; y < h - 1; ++y) {
        const std::size_t r = static_cast<std::size_t>(y) * static_cast<std::size_t>(w);
        const std::size_t rm = static_cast<std::size_t>(y - 1) * static_cast<std::size_t>(w);
        for (int x = 1; x < w - 1; ++x) {
            const std::size_t ux = static_cast<std::size_t>(x);
            float d = dist[r + ux];
            if (d <= 0.0f) continue;
            d = std::min(d, dist[rm + ux] + 1.0f);
            d = std::min(d, dist[r + ux - 1u] + 1.0f);
            d = std::min(d, dist[rm + ux - 1u] + kDiag);
            d = std::min(d, dist[rm + ux + 1u] + kDiag);
            dist[r + ux] = d;
        }
    }
    for (int y = h - 2; y >= 1; --y) {
        const std::size_t r = static_cast<std::size_t>(y) * static_cast<std::size_t>(w);
        const std::size_t rp = static_cast<std::size_t>(y + 1) * static_cast<std::size_t>(w);
        for (int x = w - 2; x >= 1; --x) {
            const std::size_t ux = static_cast<std::size_t>(x);
            float d = dist[r + ux];
            if (d <= 0.0f) continue;
            d = std::min(d, dist[rp + ux] + 1.0f);
            d = std::min(d, dist[r + ux + 1u] + 1.0f);
            d = std::min(d, dist[rp + ux - 1u] + kDiag);
            d = std::min(d, dist[rp + ux + 1u] + kDiag);
            dist[r + ux] = d;
        }
    }
    return dist;
}

// 320x180 双通道（Sobel X / Sobel Y）岸线边缘图，供校准期 scene_shift 使用。
struct BankEdgeMap {
    static constexpr int kW = 320;
    static constexpr int kH = 180;
    std::vector<float> ex;
    std::vector<float> ey;
};

BankEdgeMap build_bank_edge_map(const ImageView& frame_720, std::optional<Point> ring_720) {
    BankEdgeMap map{};
    constexpr int kW = BankEdgeMap::kW;
    constexpr int kH = BankEdgeMap::kH;
    const Image small = resize(frame_720, kW, kH, InterpMode::Area);
    const std::size_t n = static_cast<std::size_t>(kW) * static_cast<std::size_t>(kH);
    std::vector<float> gray(n, 0.0f);
    for (int y = 0; y < kH; ++y) {
        const std::uint8_t* row = small.row(y);
        const std::size_t off = static_cast<std::size_t>(y) * static_cast<std::size_t>(kW);
        for (int x = 0; x < kW; ++x) {
            const std::uint8_t* p = row + static_cast<std::size_t>(x) * 3u;
            gray[off + static_cast<std::size_t>(x)] =
                static_cast<float>(common::luma_rec601_u8(p[0], p[1], p[2]));
        }
    }
    const auto blurred = gaussian_blur_5x5(gray, kW, kH);

    auto build_axis = [&](bool is_x) {
        std::vector<float> raw(n, 0.0f);
        for (int y = 1; y + 1 < kH; ++y) {
            for (int x = 1; x + 1 < kW; ++x) {
                const auto at = [&](int sx, int sy) -> float {
                    return blurred[static_cast<std::size_t>(sy) * static_cast<std::size_t>(kW) +
                                   static_cast<std::size_t>(sx)];
                };
                const float g = is_x
                                    ? ((-at(x - 1, y - 1) - 2.0f * at(x - 1, y) - at(x - 1, y + 1)) +
                                       (at(x + 1, y - 1) + 2.0f * at(x + 1, y) + at(x + 1, y + 1)))
                                    : ((-at(x - 1, y - 1) - 2.0f * at(x, y - 1) - at(x + 1, y - 1)) +
                                       (at(x - 1, y + 1) + 2.0f * at(x, y + 1) + at(x + 1, y + 1)));
                raw[static_cast<std::size_t>(y) * static_cast<std::size_t>(kW) + static_cast<std::size_t>(x)] = g;
            }
        }
        // 沿边方向平滑增强长直岸线：Sobel X 沿 Y(1x7)，Sobel Y 沿 X(9x1)
        std::vector<float> out(n, 0.0f);
        for (int y = 0; y < kH; ++y) {
            for (int x = 0; x < kW; ++x) {
                float sum = 0.0f;
                int cnt = 0;
                if (is_x) {
                    const int y0 = std::max(0, y - 3);
                    const int y1 = std::min(kH - 1, y + 3);
                    for (int sy = y0; sy <= y1; ++sy) {
                        sum += raw[static_cast<std::size_t>(sy) * static_cast<std::size_t>(kW) +
                                   static_cast<std::size_t>(x)];
                        ++cnt;
                    }
                } else {
                    const int x0 = std::max(0, x - 4);
                    const int x1 = std::min(kW - 1, x + 4);
                    const std::size_t row_off = static_cast<std::size_t>(y) * static_cast<std::size_t>(kW);
                    for (int sx = x0; sx <= x1; ++sx) {
                        sum += raw[row_off + static_cast<std::size_t>(sx)];
                        ++cnt;
                    }
                }
                const float avg = (cnt > 0) ? (sum / static_cast<float>(cnt)) : 0.0f;
                const float mag = std::clamp(std::abs(avg) - 15.0f, 0.0f, 110.0f);
                const float signed_val = (avg >= 0.0f) ? mag : -mag;
                out[static_cast<std::size_t>(y) * static_cast<std::size_t>(kW) + static_cast<std::size_t>(x)] =
                    signed_val;
            }
        }
        // 屏蔽 HUD、角色区与浮标圆盘，避免动画干扰岸线配准
        for (int y = 0; y < kH; ++y) {
            const std::size_t row_off = static_cast<std::size_t>(y) * static_cast<std::size_t>(kW);
            for (int x = 0; x < kW; ++x) {
                const bool masked =
                    (y < 25) || (y < 53 && x < 70) || (y >= 137 && x < 54) ||
                    (y >= 129 && x >= 266) || (y >= 96 && x >= 94 && x < 193) || (y >= 167);
                if (masked) {
                    out[row_off + static_cast<std::size_t>(x)] = 0.0f;
                }
            }
        }
        if (ring_720.has_value()) {
            const int rx = static_cast<int>(std::lround(static_cast<double>(ring_720->x) / 4.0));
            const int ry = static_cast<int>(std::lround(static_cast<double>(ring_720->y) / 4.0));
            constexpr int kRad = 22;
            const int y0 = std::max(0, ry - kRad);
            const int y1 = std::min(kH - 1, ry + kRad);
            const int x0 = std::max(0, rx - kRad);
            const int x1 = std::min(kW - 1, rx + kRad);
            for (int y = y0; y <= y1; ++y) {
                const std::size_t row_off = static_cast<std::size_t>(y) * static_cast<std::size_t>(kW);
                for (int x = x0; x <= x1; ++x) {
                    const int dx = x - rx;
                    const int dy = y - ry;
                    if (dx * dx + dy * dy <= kRad * kRad) {
                        out[row_off + static_cast<std::size_t>(x)] = 0.0f;
                    }
                }
            }
        }
        return out;
    };

    map.ex = build_axis(true);
    map.ey = build_axis(false);
    return map;
}

struct BankFitCandidate {
    double peak = 0.0;
    double min_axis_corr = 0.0;
    double margin = 0.0;
    double scale = 1.0;
    double dx_720 = 0.0;
    double dy_720 = 0.0;
};

// 双通道归一化互相关匹配（320x180 尺度：模板裁剪 [29:151, 38:282] = 244x122，搜索偏移 u∈[0..76], v∈[0..58]）。
std::optional<BankFitCandidate> fit_bank_map(const BankEdgeMap& src,
                                             const BankEdgeMap& dst,
                                             Point center_720,
                                             const std::vector<double>& scales) {
    constexpr int kW = BankEdgeMap::kW;
    constexpr int kH = BankEdgeMap::kH;
    constexpr int kCropX = 38;
    constexpr int kCropY = 29;
    constexpr int kCropW = 244;
    constexpr int kCropH = 122;
    constexpr int kSearchW = kW - kCropW + 1; // 77
    constexpr int kSearchH = kH - kCropH + 1; // 59

    // 为加速搜索，在 2px 粗栅格上全扫，再在 Top 邻域 1px 精扫。
    const double cx = static_cast<double>(center_720.x) * 0.25;
    const double cy = static_cast<double>(center_720.y) * 0.25;

    std::optional<BankFitCandidate> best;
    std::vector<double> scores(static_cast<std::size_t>(kSearchW) * static_cast<std::size_t>(kSearchH), -1.0);

    // 预计算目标图两通道平方积分图，使每次滑窗归一化分母 O(1)。
    std::vector<double> dst_sq_x(static_cast<std::size_t>(kW + 1) * static_cast<std::size_t>(kH + 1), 0.0);
    std::vector<double> dst_sq_y(static_cast<std::size_t>(kW + 1) * static_cast<std::size_t>(kH + 1), 0.0);
    for (int y = 0; y < kH; ++y) {
        double rx = 0.0;
        double ry = 0.0;
        for (int x = 0; x < kW; ++x) {
            const std::size_t si = static_cast<std::size_t>(y) * static_cast<std::size_t>(kW) +
                                   static_cast<std::size_t>(x);
            rx += static_cast<double>(dst.ex[si]) * static_cast<double>(dst.ex[si]);
            ry += static_cast<double>(dst.ey[si]) * static_cast<double>(dst.ey[si]);
            const std::size_t ii = static_cast<std::size_t>(y + 1) * static_cast<std::size_t>(kW + 1) +
                                   static_cast<std::size_t>(x + 1);
            const std::size_t up = static_cast<std::size_t>(y) * static_cast<std::size_t>(kW + 1) +
                                   static_cast<std::size_t>(x + 1);
            dst_sq_x[ii] = dst_sq_x[up] + rx;
            dst_sq_y[ii] = dst_sq_y[up] + ry;
        }
    }
    auto box_sum = [&](const std::vector<double>& integ, int x0, int y0, int bw, int bh) -> double {
        const int x1 = x0 + bw;
        const int y1 = y0 + bh;
        const auto at = [&](int x, int y) {
            return integ[static_cast<std::size_t>(y) * static_cast<std::size_t>(kW + 1) +
                         static_cast<std::size_t>(x)];
        };
        return at(x1, y1) - at(x0, y1) - at(x1, y0) + at(x0, y0);
    };

    auto bilinear_sample = [&](const std::vector<float>& img, double sx, double sy) -> float {
        if (sx < 0.0 || sy < 0.0 || sx >= static_cast<double>(kW - 1) || sy >= static_cast<double>(kH - 1)) {
            return 0.0f;
        }
        const int ix = static_cast<int>(sx);
        const int iy = static_cast<int>(sy);
        const float fx = static_cast<float>(sx - static_cast<double>(ix));
        const float fy = static_cast<float>(sy - static_cast<double>(iy));
        const std::size_t r0 = static_cast<std::size_t>(iy) * static_cast<std::size_t>(kW);
        const std::size_t r1 = static_cast<std::size_t>(iy + 1) * static_cast<std::size_t>(kW);
        const float v00 = img[r0 + static_cast<std::size_t>(ix)];
        const float v10 = img[r0 + static_cast<std::size_t>(ix + 1)];
        const float v01 = img[r1 + static_cast<std::size_t>(ix)];
        const float v11 = img[r1 + static_cast<std::size_t>(ix + 1)];
        return (v00 * (1.0f - fx) + v10 * fx) * (1.0f - fy) + (v01 * (1.0f - fx) + v11 * fx) * fy;
    };

    for (double scale : scales) {
        if (!(scale > 0.5 && scale < 2.0)) continue;
        const double inv_scale = 1.0 / scale;
        double obj_norm_x = 0.0;
        double obj_norm_y = 0.0;
        // 仅记录非零模板像素用于稀疏点积，通常可省去 >75% 乘加
        struct SparseTap {
            int ox = 0;
            int oy = 0;
            float vx = 0.0f;
            float vy = 0.0f;
        };
        std::vector<SparseTap> taps;
        taps.reserve(static_cast<std::size_t>(kCropW) * static_cast<std::size_t>(kCropH) / 4u);
        for (int oy = 0; oy < kCropH; ++oy) {
            const double dy_coord = static_cast<double>(oy + kCropY);
            const double sy = (dy_coord - cy) * inv_scale + cy;
            for (int ox = 0; ox < kCropW; ++ox) {
                const double dx_coord = static_cast<double>(ox + kCropX);
                const double sx = (dx_coord - cx) * inv_scale + cx;
                const float vx = bilinear_sample(src.ex, sx, sy);
                const float vy = bilinear_sample(src.ey, sx, sy);
                obj_norm_x += static_cast<double>(vx) * static_cast<double>(vx);
                obj_norm_y += static_cast<double>(vy) * static_cast<double>(vy);
                if (std::abs(vx) > 0.5f || std::abs(vy) > 0.5f) {
                    taps.push_back(SparseTap{ox, oy, vx, vy});
                }
            }
        }
        const double obj_norm_all = obj_norm_x + obj_norm_y;
        if (obj_norm_all < 100.0 || taps.size() < 40u) {
            continue;
        }

        auto eval_uv = [&](int u, int v, double* out_min_both = nullptr) -> double {
            double dot_x = 0.0;
            double dot_y = 0.0;
            for (const auto& t : taps) {
                const std::size_t di = static_cast<std::size_t>(v + t.oy) * static_cast<std::size_t>(kW) +
                                       static_cast<std::size_t>(u + t.ox);
                dot_x += static_cast<double>(t.vx) * static_cast<double>(dst.ex[di]);
                dot_y += static_cast<double>(t.vy) * static_cast<double>(dst.ey[di]);
            }
            const double tx = box_sum(dst_sq_x, u, v, kCropW, kCropH);
            const double ty = box_sum(dst_sq_y, u, v, kCropW, kCropH);
            const double denom = std::sqrt(std::max(1.0, obj_norm_all * (tx + ty)));
            if (out_min_both != nullptr) {
                const double cx_corr = dot_x / std::sqrt(std::max(1.0, obj_norm_x * tx));
                const double cy_corr = dot_y / std::sqrt(std::max(1.0, obj_norm_y * ty));
                *out_min_both = std::min(cx_corr, cy_corr);
            }
            return (dot_x + dot_y) / denom;
        };

        // 粗扫（步长 2）找峰值与次峰，再在最佳峰值 3x3 邻域做精确评估
        std::fill(scores.begin(), scores.end(), -1.0);
        int coarse_u = -1;
        int coarse_v = -1;
        double coarse_peak = -1.0;
        for (int v = 0; v < kSearchH; v += 2) {
            for (int u = 0; u < kSearchW; u += 2) {
                const double s = eval_uv(u, v);
                scores[static_cast<std::size_t>(v) * static_cast<std::size_t>(kSearchW) +
                       static_cast<std::size_t>(u)] = s;
                if (s > coarse_peak) {
                    coarse_peak = s;
                    coarse_u = u;
                    coarse_v = v;
                }
            }
        }
        if (coarse_u < 0 || coarse_v < 0) {
            continue;
        }
        int best_u = coarse_u;
        int best_v = coarse_v;
        double peak = coarse_peak;
        for (int v = std::max(0, coarse_v - 2); v <= std::min(kSearchH - 1, coarse_v + 2); ++v) {
            for (int u = std::max(0, coarse_u - 2); u <= std::min(kSearchW - 1, coarse_u + 2); ++u) {
                const std::size_t idx = static_cast<std::size_t>(v) * static_cast<std::size_t>(kSearchW) +
                                        static_cast<std::size_t>(u);
                if (scores[idx] < -0.5) {
                    scores[idx] = eval_uv(u, v);
                }
                if (scores[idx] > peak) {
                    peak = scores[idx];
                    best_u = u;
                    best_v = v;
                }
            }
        }
        if (best_u <= 0 || best_u >= kSearchW - 1 || best_v <= 0 || best_v >= kSearchH - 1) {
            continue;
        }
        // 确保亚像素邻域 4 个点已求值
        for (const auto [du, dv] : std::array<std::pair<int, int>, 4>{{{-1, 0}, {1, 0}, {0, -1}, {0, 1}}}) {
            const std::size_t ni = static_cast<std::size_t>(best_v + dv) * static_cast<std::size_t>(kSearchW) +
                                   static_cast<std::size_t>(best_u + du);
            if (scores[ni] < -0.5) {
                scores[ni] = eval_uv(best_u + du, best_v + dv);
            }
        }
        double min_both = 0.0;
        (void)eval_uv(best_u, best_v, &min_both);

        double second_peak = 0.0;
        for (int v = 0; v < kSearchH; ++v) {
            for (int u = 0; u < kSearchW; ++u) {
                if (std::abs(u - best_u) <= 3 && std::abs(v - best_v) <= 3) {
                    continue;
                }
                const double s = scores[static_cast<std::size_t>(v) * static_cast<std::size_t>(kSearchW) +
                                        static_cast<std::size_t>(u)];
                if (s > second_peak) {
                    second_peak = s;
                }
            }
        }
        const double margin = peak - second_peak;
        if (peak < 0.52 || min_both < 0.39 || margin < 0.075) {
            continue;
        }

        auto subpixel = [](double left, double mid, double right) noexcept -> double {
            const double d = 2.0 * mid - left - right;
            return (d > 1e-6) ? (0.5 * (right - left) / d) : 0.0;
        };
        const auto sc = [&](int u, int v) {
            return scores[static_cast<std::size_t>(v) * static_cast<std::size_t>(kSearchW) +
                          static_cast<std::size_t>(u)];
        };
        const double dx = 4.0 * (static_cast<double>(best_u - kCropX) +
                                 subpixel(sc(best_u - 1, best_v), peak, sc(best_u + 1, best_v)));
        const double dy = 4.0 * (static_cast<double>(best_v - kCropY) +
                                 subpixel(sc(best_u, best_v - 1), peak, sc(best_u, best_v + 1)));
        BankFitCandidate cand{peak, min_both, margin, scale, dx, dy};
        if (!best.has_value() || cand.peak > best->peak) {
            best = cand;
        }
    }
    return best;
}

} // namespace

// ============================================================================
// 公开视觉与几何算子实现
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
        // 标定自 MuMu 1280x720 +37° 预偏实拍（a1/b1 右池 A2/B2）：
        // 左分界隔堤沿 (290,140)->(528,430) 右斜，右瀑布沿 (740,100)->(960,270) 右斜；按偏角平滑插值，
        // 既完整覆盖左上角有效鱼影（如 (415,159)/(563,108)），又严格拦截左下 3 号池暗影与右上邻池 1 号池鱼影。
        const double t = std::clamp(yaw_bias_deg / 37.0, 0.0, 1.35);
        const double min_x_0 = 600.0;
        const double min_x_37 = 290.0 + 0.82 * std::max(0.0, cy_720 - 140.0);
        const double min_x = min_x_0 + t * (min_x_37 - min_x_0);

        const double max_x_0 = 1160.0 - 0.36 * (435.0 - cy_720);
        const double max_x_37 = std::min(960.0, 740.0 + 1.30 * std::max(0.0, cy_720 - 100.0));
        const double max_x = max_x_0 + t * (max_x_37 - max_x_0);

        return (cy_720 > 100.0 && cy_720 < 455.0 && cx_720 >= min_x && cx_720 < max_x);
    }
    return fish_belongs_to_pond(pond_id, cx_720, cy_720);
}

WaterFractions compute_station_water_fractions(const ImageView& water_mask,
                                               const SixPondStation& station) noexcept {
    WaterFractions out{};
    if (water_mask.empty()) {
        return out;
    }
    const int mw = water_mask.width();
    const int mh = water_mask.height();
    // 仅接受 1280x720 原图掩膜或 320x180 小图掩膜（其他非 16:9 尺寸拒绝）
    if (!is_supported_aspect(mw, mh)) {
        return out;
    }
    auto region_mean = [&](int x0_720, int y0_720, int x1_720, int y1_720) noexcept -> double {
        const int x0 = std::clamp((x0_720 * mw) / kRefWidth, 0, mw);
        const int x1 = std::clamp((x1_720 * mw) / kRefWidth, 0, mw);
        const int y0 = std::clamp((y0_720 * mh) / kRefHeight, 0, mh);
        const int y1 = std::clamp((y1_720 * mh) / kRefHeight, 0, mh);
        if (x1 <= x0 || y1 <= y0) {
            return 0.0;
        }
        std::int64_t nz = 0;
        const std::int64_t total = static_cast<std::int64_t>(x1 - x0) * static_cast<std::int64_t>(y1 - y0);
        const int ch = water_mask.channels();
        for (int y = y0; y < y1; ++y) {
            const std::uint8_t* row = water_mask.row(y);
            for (int x = x0; x < x1; ++x) {
                if (row[static_cast<std::size_t>(x) * static_cast<std::size_t>(ch)] > 0u) {
                    ++nz;
                }
            }
        }
        return static_cast<double>(nz) / static_cast<double>(total);
    };

    if (station.is_double()) {
        out.left = region_mean(298, 218, 554, 415);
        out.right = region_mean(726, 218, 982, 415);
    } else {
        out.left = region_mean(220, 150, 670, 336);
        out.right = region_mean(854, 218, 982, 415);
    }
    return out;
}

bool is_valid_station_water(const SixPondStation& station, WaterFractions f) noexcept {
    if (station.is_double()) {
        return std::min(f.left, f.right) >= 0.35;
    }
    return (f.left >= 0.20) && (f.right < 0.25);
}

std::optional<int> detect_waterfall_landmark(const ImageView& frame_bgr,
                                             const SixPondStation& station) {
    const Frame720View img = ensure_720_view(frame_bgr);
    if (img.empty()) {
        return std::nullopt;
    }
    // 仅对当前站位真实读取的子条带执行 HSV 判定，避免 81% 无效像素转换
    constexpr int kRx = 260;
    constexpr int kRy = 180;
    constexpr int kRw = 480;
    auto is_foam_at = [&](int r, int c) noexcept -> int {
        const std::uint8_t* p = img.view.row(kRy + r) + static_cast<std::size_t>(kRx + c) * 3u;
        std::uint8_t h = 0, s = 0, v = 0;
        bgr_to_hsv_pixel(p[0], p[1], p[2], h, s, v);
        return is_foam_hsv(h, s, v) ? 1 : 0;
    };

    if (station.is_double()) {
        std::vector<int> cols;
        // foam[15:127, 250:457]
        for (int c = 250; c < 457; ++c) {
            int sum = 0;
            for (int r = 15; r < 127; ++r) {
                sum += is_foam_at(r, c);
            }
            if (static_cast<double>(sum) / 112.0 > 0.47) {
                cols.push_back(c - 250);
            }
        }
        if (cols.size() < 8u || cols.size() > 76u) {
            return std::nullopt;
        }
        const int x = 510 + median_int_sorted(cols);
        if (x < 538 || x > 661) {
            return std::nullopt;
        }
        // 连续性校验：foam[128:240, x-295 : x-248]
        const int c0 = std::clamp(x - 295, 0, kRw);
        const int c1 = std::clamp(x - 248, 0, kRw);
        if (c1 <= c0) {
            return std::nullopt;
        }
        int ok_all = 0;
        int ok_tail = 0;
        constexpr int kRows = 240 - 128; // 112
        for (int r = 128; r < 240; ++r) {
            int sum = 0;
            for (int c = c0; c < c1; ++c) {
                sum += is_foam_at(r, c);
            }
            const bool active = (static_cast<double>(sum) / static_cast<double>(c1 - c0)) > 0.14;
            if (active) {
                ++ok_all;
                if (r >= 240 - 16) {
                    ++ok_tail;
                }
            }
        }
        if (static_cast<double>(ok_all) / static_cast<double>(kRows) < 0.68 ||
            static_cast<double>(ok_tail) / 16.0 < 0.50) {
            return std::nullopt;
        }
        return x;
    }

    // 单池横向瀑布：foam[210:317, 22:284]
    std::vector<int> rows;
    for (int r = 210; r < 317; ++r) {
        int sum = 0;
        for (int c = 22; c < 284; ++c) {
            sum += is_foam_at(r, c);
        }
        if (static_cast<double>(sum) / 262.0 > 0.40) {
            rows.push_back(r - 210);
        }
    }
    if (rows.size() < 4u || rows.size() > 60u) {
        return std::nullopt;
    }
    const int y = 390 + median_int_sorted(rows);
    if (y < 425 || y > 483) {
        return std::nullopt;
    }
    return y;
}

namespace {

std::optional<PavementCorner> detect_white_pavement_corner_in_region(const ImageView& region) {
    constexpr int kRx = 492;
    constexpr int kRy = 520;
    constexpr int kRw = 636;
    constexpr int kRh = 200;
    if (region.empty() || region.width() != kRw || region.height() != kRh) {
        return std::nullopt;
    }
    std::vector<std::uint8_t> across;
    std::vector<std::uint8_t> down;
    compute_edge_stripes(region, across, down);

    // 对齐上游 cv2.blur(across, (99, 1), anchor=(0, 0)) 与 cv2.blur(down, (1, 36), anchor=(0, 0))
    // 搜索窗口：j ∈ [0, 107) -> y = j + 42 ∈ [42, 149)，i ∈ [0, 436) -> x = i + 80 ∈ [80, 516)
    double best = -1.0;
    int best_i = -1;
    int best_j = -1;
    for (int j = 0; j < 107; ++j) {
        const int y_right = j + 42;
        const int y_down = j + 58;
        // 前缀和加速水平 99 宽均值
        std::array<int, kRw + 1> row_ps{};
        const std::size_t roff = static_cast<std::size_t>(y_right) * static_cast<std::size_t>(kRw);
        for (int x = 0; x < kRw; ++x) {
            row_ps[static_cast<std::size_t>(x + 1)] =
                row_ps[static_cast<std::size_t>(x)] + across[roff + static_cast<std::size_t>(x)];
        }
        for (int i = 0; i < 436; ++i) {
            const int x_right = i + 96;
            const int x_down = i + 80;
            const double r_mean =
                static_cast<double>(row_ps[static_cast<std::size_t>(x_right + 99)] -
                                    row_ps[static_cast<std::size_t>(x_right)]) /
                99.0;
            if (r_mean <= best) {
                continue;
            }
            int d_sum = 0;
            for (int dy = 0; dy < 36; ++dy) {
                d_sum += down[static_cast<std::size_t>(y_down + dy) * static_cast<std::size_t>(kRw) +
                              static_cast<std::size_t>(x_down)];
            }
            const double d_mean = static_cast<double>(d_sum) / 36.0;
            const double sc = std::min(r_mean, d_mean);
            if (sc > best) {
                best = sc;
                best_i = i;
                best_j = j;
            }
        }
    }
    if (best < 23.0 || best_i < 0 || best_j < 0) {
        return std::nullopt;
    }

    const int x0 = best_i + 80;
    const int y0 = best_j + 42;

    auto weighted_center = [](const std::vector<double>& profile) -> std::optional<double> {
        double sum_w = 0.0;
        double sum_idx = 0.0;
        for (std::size_t k = 0; k < profile.size(); ++k) {
            sum_w += profile[k];
            sum_idx += static_cast<double>(k) * profile[k];
        }
        if (sum_w <= 0.0) {
            return std::nullopt;
        }
        return sum_idx / sum_w;
    };

    // 水平臂 3 点共线采样：dx ∈ {21, 66, 109}
    std::array<double, 3> pos{};
    constexpr std::array<int, 3> kDxs = {21, 66, 109};
    for (std::size_t idx = 0; idx < kDxs.size(); ++idx) {
        const int dx = kDxs[idx];
        const int sy0 = y0 - 13;
        const int sy1 = y0 + 14;
        const int sx0 = x0 + dx - 5;
        const int sx1 = x0 + dx + 6;
        if (sy0 < 0 || sy1 > kRh || sx0 < 0 || sx1 > kRw) {
            return std::nullopt;
        }
        std::vector<double> row_means(static_cast<std::size_t>(sy1 - sy0), 0.0);
        double total = 0.0;
        for (int sy = sy0; sy < sy1; ++sy) {
            int rs = 0;
            const std::size_t roff = static_cast<std::size_t>(sy) * static_cast<std::size_t>(kRw);
            for (int sx = sx0; sx < sx1; ++sx) {
                rs += across[roff + static_cast<std::size_t>(sx)];
            }
            const double m = static_cast<double>(rs) / static_cast<double>(sx1 - sx0);
            row_means[static_cast<std::size_t>(sy - sy0)] = m;
            total += m;
        }
        if (total / static_cast<double>(sy1 - sy0) < 9.0) {
            return std::nullopt;
        }
        const auto c = weighted_center(row_means);
        if (!c.has_value()) {
            return std::nullopt;
        }
        pos[idx] = static_cast<double>(sy0) + *c;
    }
    if (std::abs(pos[0] + pos[2] - 2.0 * pos[1]) > 3.5) {
        return std::nullopt;
    }

    // 竖直臂支撑检验：down[y0+16 : y0+49, x0-14 : x0+15]
    const int vy0 = y0 + 16;
    const int vy1 = y0 + 49;
    const int vx0 = x0 - 14;
    const int vx1 = x0 + 15;
    if (vy0 < 0 || vy1 > kRh || vx0 < 0 || vx1 > kRw) {
        return std::nullopt;
    }
    const int vw = vx1 - vx0; // 29
    const int vh = vy1 - vy0; // 33
    std::vector<double> col_means(static_cast<std::size_t>(vw), 0.0);
    double slab_sum = 0.0;
    double max_center_col_strong = 0.0;
    for (int sx = vx0; sx < vx1; ++sx) {
        int cs = 0;
        int strong_cnt = 0;
        for (int sy = vy0; sy < vy1; ++sy) {
            const std::uint8_t v = down[static_cast<std::size_t>(sy) * static_cast<std::size_t>(kRw) +
                                        static_cast<std::size_t>(sx)];
            cs += v;
            if (v >= 40u) {
                ++strong_cnt;
            }
        }
        const int col_local = sx - vx0;
        col_means[static_cast<std::size_t>(col_local)] = static_cast<double>(cs) / static_cast<double>(vh);
        slab_sum += static_cast<double>(cs);
        if (col_local >= 11 && col_local < 18) {
            max_center_col_strong = std::max(
                max_center_col_strong, static_cast<double>(strong_cnt) / static_cast<double>(vh));
        }
    }
    const double strength = slab_sum / static_cast<double>(vw * vh);
    if (strength < 12.0 && (best < 40.0 || strength < 9.0 || max_center_col_strong < 0.90)) {
        return std::nullopt;
    }
    const auto cx_opt = weighted_center(col_means);
    if (!cx_opt.has_value()) {
        return std::nullopt;
    }

    double x = static_cast<double>(vx0) + *cx_opt + static_cast<double>(kRx);
    const double y = static_cast<double>(kRy) + pos[0] - (pos[2] - pos[0]) * 21.0 / 88.0;
    x = x - (x - 640.0) * 0.00076 * 32.0 / (1.0 + 0.00076 * (y - 450.0));

    auto flat = [&](double dx_arm, double py_local) -> std::pair<double, double> {
        const double py = py_local + static_cast<double>(kRy);
        const double z = 1.0 + 0.00076 * (py - 450.0);
        return {(x + dx_arm - 640.0) / z, (py - 450.0) / (0.78 * z)};
    };
    const auto [lx, ly] = flat(21.0, pos[0]);
    const auto [rx, ry] = flat(109.0, pos[2]);
    const double yaw = std::atan2(ry - ly, rx - lx) * kRadToDeg;
    if (std::abs(yaw) > 7.0) {
        return std::nullopt;
    }
    return PavementCorner{
        static_cast<int>(std::lround(x)),
        static_cast<int>(std::lround(y)),
        std::round(yaw * 100.0) / 100.0,
    };
}

} // namespace

std::optional<PavementCorner> detect_white_pavement_corner(const ImageView& frame_bgr) {
    const Frame720View img = ensure_720_view(frame_bgr);
    if (img.empty()) {
        return std::nullopt;
    }
    return detect_white_pavement_corner_in_region(img.view.subview(Rect{492, 520, 636, 200}));
}

std::optional<PavementCorner> detect_left_pavement_corner(const ImageView& frame_bgr) {
    const Frame720View img = ensure_720_view(frame_bgr);
    if (img.empty()) {
        return std::nullopt;
    }
    // 镜像对称 ROI [152:788, 520:720] 原地水平翻转，与整图翻转后裁 [492:1128, 520:720] 逐像素等价，少搬运 7.2x 像素
    const Image flipped_roi = flip_horizontal_bgr(img.view.subview(Rect{152, 520, 636, 200}));
    return detect_white_pavement_corner_in_region(flipped_roi.view());
}

bool is_corner_centered(const SixPondStation& station,
                        const std::optional<PavementCorner>& corner) noexcept {
    if (!corner.has_value()) {
        return false;
    }
    const int target_x = station.is_double() ? 794 : 806;
    return std::abs(corner->x - target_x) <= 36 &&
           std::abs(corner->y - 647) <= 20 &&
           std::abs(corner->yaw) < 4.5;
}

bool check_bank_edges(const ImageView& frame_bgr,
                      const SixPondStation& station,
                      int mark_720) {
    const Frame720View img = ensure_720_view(frame_bgr);
    if (img.empty()) {
        return false;
    }
    double a = 0.0;
    double b = 0.0;
    if (station.is_double()) {
        const Rect ra = Rect{mark_720 - 38, 194, 76, 310 - 194}.clamped(kRefWidth, kRefHeight);
        const Rect rb = Rect{980, 200, 1170 - 980, 322 - 200}.clamped(kRefWidth, kRefHeight);
        a = canny_axis_coverage(img.view.subview(ra), true);
        b = canny_axis_coverage(img.view.subview(rb), true);
    } else {
        const Rect ra = Rect{250, mark_720 - 35, 553 - 250, 70}.clamped(kRefWidth, kRefHeight);
        const Rect rb = Rect{665, 182, 769 - 665, 350 - 182}.clamped(kRefWidth, kRefHeight);
        a = canny_axis_coverage(img.view.subview(ra), false);
        b = canny_axis_coverage(img.view.subview(rb), true);
    }
    return std::min(a, b) >= 0.80;
}

std::optional<double> estimate_pair_grid_yaw(const ImageView& frame_bgr) {
    const Frame720View img = ensure_720_view(frame_bgr);
    if (img.empty()) {
        return std::nullopt;
    }
    // 裁剪 [90:636, 172:1108] (936x546) 并 Area 下采样至 468x273
    const ImageView crop = img.view.subview(Rect{172, 90, 936, 546});
    const Image small = resize(crop, 468, 273, InterpMode::Area);
    const int w = small.width();
    const int h = small.height();
    const std::size_t n = static_cast<std::size_t>(w) * static_cast<std::size_t>(h);

    std::vector<float> gray(n, 0.0f);
    for (int y = 0; y < h; ++y) {
        const std::uint8_t* row = small.row(y);
        const std::size_t off = static_cast<std::size_t>(y) * static_cast<std::size_t>(w);
        for (int x = 0; x < w; ++x) {
            const std::uint8_t* p = row + static_cast<std::size_t>(x) * 3u;
            gray[off + static_cast<std::size_t>(x)] =
                static_cast<float>(common::luma_rec601_u8(p[0], p[1], p[2]));
        }
    }
    if (auto yaw = estimate_channel_orthogonal_yaw(gray, w, h); yaw.has_value()) {
        return yaw;
    }

    // 色温偏色场景下使用 1.5*B - 1.5*G + 128 蓝绿差分通道
    std::vector<float> chroma(n, 0.0f);
    for (int y = 0; y < h; ++y) {
        const std::uint8_t* row = small.row(y);
        const std::size_t off = static_cast<std::size_t>(y) * static_cast<std::size_t>(w);
        for (int x = 0; x < w; ++x) {
            const std::uint8_t* p = row + static_cast<std::size_t>(x) * 3u;
            const float v = std::clamp(1.5f * static_cast<float>(p[0]) - 1.5f * static_cast<float>(p[1]) + 128.0f,
                                       0.0f, 255.0f);
            chroma[off + static_cast<std::size_t>(x)] = v;
        }
    }
    return estimate_channel_orthogonal_yaw(chroma, w, h);
}

std::optional<int> detect_bank_pose(const SixPondStation& station,
                                    const ImageView& frame_bgr,
                                    std::optional<double> yaw_deg,
                                    std::optional<PavementCorner>* io_corner) {
    if (!yaw_deg.has_value() || std::abs(*yaw_deg) > 5.0) {
        return std::nullopt;
    }
    const Frame720View img = ensure_720_view(frame_bgr);
    if (img.empty()) {
        return std::nullopt;
    }

    std::optional<PavementCorner> local_corner;
    auto get_corner = [&]() -> const std::optional<PavementCorner>& {
        if (io_corner != nullptr) {
            if (!io_corner->has_value()) {
                *io_corner = detect_white_pavement_corner(img.view);
            }
            return *io_corner;
        }
        if (!local_corner.has_value()) {
            local_corner = detect_white_pavement_corner(img.view);
        }
        return local_corner;
    };

    if (const auto mark = detect_waterfall_landmark(img.view, station); mark.has_value()) {
        if (station.is_double() && std::abs(*mark - 600) >= 40) {
            const auto& corner = get_corner();
            if (corner.has_value() &&
                std::abs(corner->y - 647) <= 14 &&
                std::abs(corner->yaw - *yaw_deg) <= 1.6 &&
                std::abs(corner->x - 794) >= 56 &&
                std::abs(static_cast<double>(*mark - 600) - 0.8 * static_cast<double>(corner->x - 794)) <= 24.0) {
                return std::nullopt;
            }
            if (*mark >= 640 && is_corner_centered(station, detect_left_pavement_corner(img.view))) {
                return std::nullopt;
            }
        }
        return mark;
    }

    const auto& corner = get_corner();
    if (!is_corner_centered(station, corner) || std::abs(corner->yaw - *yaw_deg) > 2.5) {
        return std::nullopt;
    }

    // 瀑布近端被角色短暂遮挡时，结合已居中的白线角点与上方泡沫区间互证
    if (station.is_double()) {
        // roi = frame[193:305, 535:665]
        std::vector<int> cols;
        for (int x = 535; x < 665; ++x) {
            int cnt = 0;
            for (int y = 193; y < 305; ++y) {
                const std::uint8_t* p = img.view.ptr(x, y);
                std::uint8_t h = 0, s = 0, v = 0;
                bgr_to_hsv_pixel(p[0], p[1], p[2], h, s, v);
                if (is_foam_hsv(h, s, v)) ++cnt;
            }
            if (static_cast<double>(cnt) / 112.0 > 0.40) {
                cols.push_back(x - 535);
            }
        }
        if (cols.size() >= 7u) {
            return median_int_sorted(cols) + 535;
        }
    } else {
        // roi = frame[422:484, 280:545]
        std::vector<int> rows;
        for (int y = 422; y < 484; ++y) {
            int cnt = 0;
            for (int x = 280; x < 545; ++x) {
                const std::uint8_t* p = img.view.ptr(x, y);
                std::uint8_t h = 0, s = 0, v = 0;
                bgr_to_hsv_pixel(p[0], p[1], p[2], h, s, v);
                if (is_foam_hsv(h, s, v)) ++cnt;
            }
            if (static_cast<double>(cnt) / 265.0 > 0.32) {
                rows.push_back(y - 422);
            }
        }
        if (rows.size() >= 4u) {
            return median_int_sorted(rows) + 422;
        }
    }
    return std::nullopt;
}

bool is_pond_water_ok(const ImageView& frame_bgr,
                      const SixPondStation& station,
                      std::string_view pond_id,
                      WaterFractions coverage,
                      bool reel) {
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
    // 3 号池提前离场同时依赖右侧 2 号池水面可见
    if (reel && pond_id == station.ponds[0]) {
        return false;
    }
    const double active = (pond_id == station.ponds[0]) ? coverage.left : coverage.right;
    if (active < threshold) {
        return false;
    }
    auto corner = detect_white_pavement_corner(frame_bgr);
    if (!is_corner_centered(station, corner)) {
        return false;
    }
    const auto yaw = estimate_pair_grid_yaw(frame_bgr);
    if (!yaw.has_value() || std::abs(corner->yaw - *yaw) >= 1.8) {
        return false;
    }
    const auto mark = detect_bank_pose(station, frame_bgr, yaw, &corner);
    return mark.has_value() && check_bank_edges(frame_bgr, station, *mark);
}

PolarSignature compute_polar_signature(const ImageView& frame_bgr) {
    PolarSignature sig{};
    const Frame720View img = ensure_720_view(frame_bgr);
    if (img.empty()) {
        return sig;
    }
    constexpr int kR = PolarSignature::kRings;
    constexpr int kA = PolarSignature::kAngles;
    // 静态预计算极坐标采样表，消除每帧 11,160 次三角函数开销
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
                const double s = 1.0 / (1.0 - 0.00076 * 0.78 * gy);
                const double u = 640.0 + gx * s;
                const double v = 450.0 + 0.78 * gy * s;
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
        int valid_cnt = 0;
        const std::size_t lut_ring = static_cast<std::size_t>(ri * kA);
        for (int ai = 0; ai < kA; ++ai) {
            const auto& e = kLut[lut_ring + static_cast<std::size_t>(ai)];
            if (!e.valid) {
                continue;
            }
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
        if (valid_cnt <= 0) {
            continue;
        }
        for (int c = 0; c < 3; ++c) {
            mean[c] /= static_cast<double>(valid_cnt);
        }
        const std::size_t ring_base = static_cast<std::size_t>(ri * kA * 3);
        for (int ai = 0; ai < kA; ++ai) {
            if (!kLut[lut_ring + static_cast<std::size_t>(ai)].valid) {
                continue;
            }
            for (int c = 0; c < 3; ++c) {
                const float norm_v = std::clamp(
                    static_cast<float>((static_cast<double>(raw[static_cast<std::size_t>(ai * 3 + c)]) - mean[c]) / 45.0),
                    -1.6f, 1.6f);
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

    // 步长 3 粗搜后在最优角度 ±4° 精搜，兼顾实时性与全 360° 无遗漏。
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

std::vector<int> detect_divider_candidates(const ImageView& frame_bgr,
                                           std::map<int, double>* out_strength) {
    if (out_strength != nullptr) {
        out_strength->clear();
    }
    const Frame720View img = ensure_720_view(frame_bgr);
    if (img.empty()) {
        return {};
    }
    // 瀑布区域 [172..452 step 3, 340..900]
    constexpr int kRows = 94;
    constexpr int kCols = 561;
    std::vector<std::uint8_t> foam(static_cast<std::size_t>(kRows * kCols), 0u);
    std::vector<std::uint8_t> val_v(static_cast<std::size_t>(kRows * kCols), 0u);
    std::vector<double> profile(static_cast<std::size_t>(kCols), 0.0);

    for (int ri = 0; ri < kRows; ++ri) {
        const int y = 172 + ri * 3;
        const double persp = 1.0 + 0.00076 * static_cast<double>(y - 285);
        const std::size_t row_off = static_cast<std::size_t>(ri) * static_cast<std::size_t>(kCols);
        for (int ci = 0; ci < kCols; ++ci) {
            const int x_base = 340 + ci;
            const int sx = std::clamp(
                static_cast<int>(std::lround(640.0 + static_cast<double>(x_base - 640) * persp)),
                0, kRefWidth - 1);
            const std::uint8_t* p = img.view.ptr(sx, y);
            std::uint8_t h = 0, s = 0, v = 0;
            bgr_to_hsv_pixel(p[0], p[1], p[2], h, s, v);
            const std::uint8_t is_f = is_foam_hsv(h, s, v) ? 1u : 0u;
            foam[row_off + static_cast<std::size_t>(ci)] = is_f;
            val_v[row_off + static_cast<std::size_t>(ci)] = v;
            profile[static_cast<std::size_t>(ci)] += static_cast<double>(is_f);
        }
    }

    std::vector<int> peaks;
    for (int ci = 0; ci < kCols; ++ci) {
        if (profile[static_cast<std::size_t>(ci)] / static_cast<double>(kRows) >= 0.43) {
            peaks.push_back(ci);
        }
    }
    if (peaks.empty()) {
        return {};
    }

    std::vector<int> candidates;
    std::size_t start = 0;
    while (start < peaks.size()) {
        std::size_t end = start + 1;
        while (end < peaks.size() && (peaks[end] - peaks[end - 1]) <= 14) {
            ++end;
        }
        const int first_col = peaks[start];
        const int last_col = peaks[end - 1];
        const std::size_t part_len = end - start;
        const int span = last_col - first_col;
        if (first_col > 0 && last_col < kCols - 1 && part_len >= 8u && span <= 73) {
            std::vector<int> part(peaks.begin() + static_cast<std::ptrdiff_t>(start),
                                  peaks.begin() + static_cast<std::ptrdiff_t>(end));
            const int mid = median_int_sorted(part);
            const int b0 = std::max(0, mid - 17);
            const int b1 = std::min(kCols, mid + 18);
            int seen_cnt = 0;
            int first_seen = -1;
            int last_seen = -1;
            int bright_rows = 0;
            for (int ri = 0; ri < kRows; ++ri) {
                const std::size_t row_off = static_cast<std::size_t>(ri) * static_cast<std::size_t>(kCols);
                int f_sum = 0;
                int b_sum = 0;
                for (int c = b0; c < b1; ++c) {
                    const std::size_t idx = row_off + static_cast<std::size_t>(c);
                    if (foam[idx] != 0u) {
                        ++f_sum;
                        if (val_v[idx] >= 190u) {
                            ++b_sum;
                        }
                    }
                }
                if (f_sum >= 5) {
                    ++seen_cnt;
                    if (first_seen < 0) first_seen = ri;
                    last_seen = ri;
                }
                if (b_sum >= 6) {
                    ++bright_rows;
                }
            }
            if (static_cast<double>(seen_cnt) / static_cast<double>(kRows) >= 0.52 &&
                first_seen >= 0 &&
                static_cast<double>(last_seen - first_seen) >= static_cast<double>(kRows) * 0.56) {
                const int mark = 340 + mid;
                candidates.push_back(mark);
                if (out_strength != nullptr) {
                    (*out_strength)[mark] = static_cast<double>(bright_rows) / static_cast<double>(kRows);
                }
            }
        }
        start = end;
    }
    return candidates;
}

std::optional<int> detect_divider_x(const ImageView& frame_bgr,
                                    const ImageView& water_mask,
                                    std::optional<int> previous,
                                    DividerDetectInfo* out_info) {
    if (out_info != nullptr) {
        *out_info = DividerDetectInfo{};
    }
    std::map<int, double> strength;
    const auto marks = detect_divider_candidates(frame_bgr, &strength);
    if (out_info != nullptr) {
        out_info->candidates = marks;
        if (marks.size() > 1u) {
            out_info->bright_rows = strength;
        }
    }
    if (marks.empty()) {
        return std::nullopt;
    }
    if (water_mask.empty() || !is_supported_aspect(water_mask.width(), water_mask.height())) {
        if (marks.size() == 1u) {
            if (out_info != nullptr) out_info->selected = marks.front();
            return marks.front();
        }
        return std::nullopt;
    }

    // 校验每个候选分界线左右两侧（偏移 74..166px, 行 212..397）的水体覆盖率
    std::map<int, std::pair<double, double>> scores;
    for (int mark : marks) {
        double side_val[2] = {0.0, 0.0};
        for (int si = 0; si < 2; ++si) {
            const int sign = (si == 0) ? -1 : 1;
            int hits = 0;
            int total = 0;
            for (int row = 212; row < 398; row += 4) {
                const double mid = 640.0 + static_cast<double>(mark - 640) *
                                               (1.0 + 0.00076 * static_cast<double>(row - 285));
                for (int off = 74; off < 167; off += 4) {
                    const int col = static_cast<int>(std::lround(mid + static_cast<double>(sign * off)));
                    if (col >= 0 && col < kRefWidth && water_mask_nonzero_at_720(water_mask, col, row)) {
                        ++hits;
                    }
                    ++total;
                }
            }
            side_val[si] = (total > 0) ? (static_cast<double>(hits) / static_cast<double>(total)) : 0.0;
        }
        scores[mark] = {side_val[0], side_val[1]};
    }
    if (out_info != nullptr) {
        out_info->water_sides = scores;
    }

    auto min_side = [&](int m) -> double {
        const auto& p = scores[m];
        return std::min(p.first, p.second);
    };

    std::vector<int> supported;
    for (int m : marks) {
        if (min_side(m) >= 0.58) {
            supported.push_back(m);
        }
    }

    if (previous.has_value()) {
        // 排斥相邻白圈反光：仅当双候选近距（<=120px）且亮行连续性一强(>=0.70)一弱(<=0.25)且靠近历史分界时才消歧
        if (marks.size() == 2u && supported.size() == 2u && std::abs(marks[0] - marks[1]) <= 120) {
            int bright = marks[0];
            int dim = marks[1];
            if (strength[dim] > strength[bright]) {
                std::swap(bright, dim);
            }
            if (strength[bright] >= 0.70 && strength[dim] <= 0.25 &&
                std::abs(bright - *previous) <= 100 &&
                std::abs(bright - *previous) + 15 <= std::abs(dim - *previous)) {
                if (out_info != nullptr) {
                    out_info->method = "foam_continuity";
                    out_info->selected = bright;
                }
                return bright;
            }
        }
        std::vector<int> near;
        for (int m : supported) {
            if (std::abs(m - *previous) <= 145) {
                near.push_back(m);
            }
        }
        if (near.size() == 1u) {
            const int chosen = near.front();
            const bool clean = std::all_of(marks.begin(), marks.end(), [&](int m) {
                return m == chosen || std::abs(m - *previous) >= 230 || min_side(m) <= 0.20;
            });
            if (clean) {
                if (out_info != nullptr) out_info->selected = chosen;
                return chosen;
            }
        }
    }

    if (supported.size() == 1u) {
        const int only = supported.front();
        const bool clean = std::all_of(marks.begin(), marks.end(), [&](int m) {
            return m == only || min_side(m) <= 0.20;
        });
        if (clean && (!previous.has_value() || std::abs(only - *previous) <= 175)) {
            if (out_info != nullptr) out_info->selected = only;
            return only;
        }
    }
    return std::nullopt;
}

Image build_pool_zone_mask(const ImageView& frame_bgr,
                           int pool_number,
                           const ImageView& water_mask,
                           std::optional<int> previous,
                           DividerDetectInfo* out_info) {
    if (pool_number < 1 || pool_number > 3) {
        return {};
    }
    Image zone(kRefWidth, kRefHeight, PixelFormat::Gray8, 0u);
    if (pool_number == 1) {
        for (int y = 0; y < 403; ++y) {
            std::uint8_t* row = zone.row(y);
            std::fill(row, row + 724, std::uint8_t{255u});
        }
        return zone;
    }

    const auto mark = detect_divider_x(frame_bgr, water_mask, previous, out_info);
    if (!mark.has_value()) {
        return {};
    }
    for (int y = 0; y < kRefHeight; ++y) {
        const double persp = 1.0 + 0.00076 * static_cast<double>(y - 285);
        const double cutoff = 640.0 + static_cast<double>(*mark - 640) * persp;
        int x0 = 0;
        int x1 = 0;
        if (pool_number == 3) {
            x0 = std::clamp(static_cast<int>(std::floor(cutoff - 345.0 * persp)) + 1, 0, kRefWidth);
            x1 = std::clamp(static_cast<int>(std::ceil(cutoff - 44.0)), 0, kRefWidth);
        } else {
            x0 = std::clamp(static_cast<int>(std::floor(cutoff + 32.0)) + 1, 0, kRefWidth);
            x1 = std::clamp(static_cast<int>(std::ceil(cutoff + 445.0 * persp)), 0, kRefWidth);
        }
        if (x1 > x0) {
            std::uint8_t* row = zone.row(y);
            std::fill(row + x0, row + x1, std::uint8_t{255u});
        }
    }
    return zone;
}

std::optional<Point> choose_calibration_target(const ImageView& water_mask_720,
                                               Point reticle_720,
                                               int step,
                                               bool weak,
                                               int pool_number) {
    if (water_mask_720.empty() || water_mask_720.width() != kRefWidth || water_mask_720.height() != kRefHeight) {
        return std::nullopt;
    }
    const auto clear = chamfer_distance_l2(water_mask_720);
    static constexpr std::array<std::pair<int, int>, 6> kSpans = {{
        {148, 80}, {105, 126}, {175, 105}, {130, 65}, {155, 108}, {118, 120},
    }};
    static constexpr std::array<std::pair<int, int>, 4> kPrefers = {{
        {1, -1}, {-1, 1}, {-1, -1}, {1, 1},
    }};
    const int safe_step = std::max(0, step);
    const auto [span_x, span_y] = weak ? std::pair<int, int>{88, 64}
                                       : kSpans[static_cast<std::size_t>(safe_step % 6)];
    const auto [prefer_x, prefer_y] = kPrefers[static_cast<std::size_t>(safe_step % 4)];
    const double minimum = (pool_number == 3) ? 64.0 : 54.0;
    const double ideal_y = (pool_number == 3) ? 321.0 : 286.0;

    const std::array<int, 14> dxs = {
        span_x, -span_x, 175, -175, 148, -148, 105, -105, 88, -88, 66, -66, 48, -48,
    };
    const std::array<int, 12> dys = {
        span_y, -span_y, 126, -126, 105, -105, 80, -80, 64, -64, 48, -48,
    };

    bool found = false;
    double best_score = 1e18;
    Point best_pt{};
    for (int dx : dxs) {
        for (int dy : dys) {
            const int x = reticle_720.x + dx;
            const int y = reticle_720.y + dy;
            if (x < 166 || x > 1114 || y < 115 || y > 455) {
                continue;
            }
            const double clr = static_cast<double>(
                clear[static_cast<std::size_t>(y) * static_cast<std::size_t>(kRefWidth) +
                      static_cast<std::size_t>(x)]);
            if (clr < minimum) {
                continue;
            }
            double score =
                static_cast<double>(std::abs(std::abs(dx) - span_x) + std::abs(std::abs(dy) - span_y)) +
                0.10 * std::abs(static_cast<double>(x - 640)) +
                0.22 * std::abs(static_cast<double>(y) - ideal_y) +
                0.62 * std::max(0.0, 95.0 - clr);
            if (dx * prefer_x < 0) score += 32.0;
            if (dy * prefer_y < 0) score += 32.0;
            if (!found || score < best_score) {
                found = true;
                best_score = score;
                best_pt = Point{x, y};
            }
        }
    }
    return found ? std::optional<Point>(best_pt) : std::nullopt;
}

std::optional<Point> choose_recovery_target(const ImageView& water_mask_720,
                                            bool is_double,
                                            const std::optional<BobberHit>& red_720,
                                            int attempt,
                                            int pool_number) {
    if (water_mask_720.empty() || water_mask_720.width() != kRefWidth || water_mask_720.height() != kRefHeight) {
        return std::nullopt;
    }
    const auto clear = chamfer_distance_l2(water_mask_720);
    int x0 = 640;
    int y0 = 300;
    int side = -1;
    double prefer_x = 456.0;
    double prefer_y = 268.0;
    const bool has_red = red_720.has_value();
    const bool is_red_state = has_red && (red_720->state == BobberState::Red);
    if (!has_red) {
        side = (pool_number == 3) ? -1 : (is_double ? 1 : -1);
        static constexpr std::array<std::pair<int, int>, 3> kProbes = {{{86, -30}, {48, -58}, {98, 0}}};
        const auto [dx, dy] = kProbes[static_cast<std::size_t>(std::clamp(attempt, 0, 2))];
        if (attempt >= 2 && is_double && pool_number == 0) {
            side = -1;
        }
        prefer_x = static_cast<double>(x0 + side * dx);
        prefer_y = static_cast<double>(y0 + dy);
    } else {
        x0 = red_720->center.x;
        y0 = red_720->center.y;
        if (x0 < 95 || x0 > 1185 || y0 < 75 || y0 > 595) {
            return std::nullopt;
        }
        side = (pool_number == 2 || (pool_number == 0 && is_double && x0 >= 550)) ? 1 : -1;
        prefer_x = (side == 1) ? 806.0 : 456.0;
        prefer_y = is_red_state ? ((pool_number == 3) ? 330.0 : 302.0) : 268.0;
    }

    const double min_interior = (pool_number == 3) ? 68.0 : 54.0;
    const double max_dist = !has_red ? ((pool_number != 0) ? 285.0 : 152.0)
                                     : ((pool_number != 0) ? 565.0 : 315.0);

    bool found = false;
    double best_score = 1e18;
    Point best_pt{};
    for (int y = 142; y < 427; y += 6) {
        for (int x = 185; x < 1096; x += 6) {
            if (!is_double && x >= 690) {
                continue;
            }
            if (std::abs(x - 640) <= 60 && y >= 327) {
                continue;
            }
            const double dist = std::hypot(static_cast<double>(x - x0), static_cast<double>(y - y0));
            if (dist < 60.0 || dist > max_dist) {
                continue;
            }
            if (!has_red && (x - x0) * side < 40) {
                continue;
            }
            const double interior = static_cast<double>(
                clear[static_cast<std::size_t>(y) * static_cast<std::size_t>(kRefWidth) +
                      static_cast<std::size_t>(x)]);
            if (interior < min_interior) {
                continue;
            }
            double score = std::hypot(static_cast<double>(x) - prefer_x,
                                      static_cast<double>(y) - prefer_y) -
                           0.32 * std::min(interior, 110.0);
            if (has_red) {
                if (is_red_state) {
                    score += 0.20 * dist - (0.60 + 0.30 * static_cast<double>(attempt)) * std::min(interior, 145.0);
                } else {
                    score += 0.60 * dist;
                }
            }
            if (!found || score < best_score) {
                found = true;
                best_score = score;
                best_pt = Point{x, y};
            }
        }
    }
    return found ? std::optional<Point>(best_pt) : std::nullopt;
}

std::optional<std::pair<double, double>> estimate_scene_shift(const ImageView& before_bgr,
                                                              const ImageView& after_bgr,
                                                              Point before_reticle_720,
                                                              std::optional<Point> after_reticle_720,
                                                              SceneShiftInfo* out_info) {
    if (out_info != nullptr) {
        *out_info = SceneShiftInfo{};
    }
    if (before_bgr.empty() || after_bgr.empty() ||
        before_bgr.width() != after_bgr.width() || before_bgr.height() != after_bgr.height() ||
        !is_supported_aspect(before_bgr.width(), before_bgr.height())) {
        if (out_info != nullptr) out_info->method = "size_mismatch";
        return std::nullopt;
    }
    const Frame720View b720 = ensure_720_view(before_bgr);
    const Frame720View a720 = ensure_720_view(after_bgr);
    const BankEdgeMap src = build_bank_edge_map(b720.view, before_reticle_720);
    const BankEdgeMap dst = build_bank_edge_map(a720.view, after_reticle_720);

    static const std::vector<double> kScales = {1.0, 0.98, 1.02, 0.96, 1.04, 0.94, 1.06};
    const auto fwd = fit_bank_map(src, dst, before_reticle_720, kScales);
    const auto rev = fit_bank_map(dst, src, before_reticle_720, kScales);
    if (fwd.has_value() && rev.has_value()) {
        const double err = std::hypot(fwd->dx_720 * rev->scale + rev->dx_720,
                                      fwd->dy_720 * rev->scale + rev->dy_720);
        const double scale_err = std::abs(fwd->scale * rev->scale - 1.0);
        if (out_info != nullptr) {
            out_info->method = "bank";
            out_info->score = std::round(std::min(fwd->peak, rev->peak) * 1000.0) / 1000.0;
            out_info->reverse_error = std::round(err * 100.0) / 100.0;
        }
        if (scale_err <= 0.036 && err <= 5.5 && std::hypot(fwd->dx_720, fwd->dy_720) <= 150.0) {
            return std::pair<double, double>{
                (fwd->dx_720 - rev->dx_720 / rev->scale) * 0.5,
                (fwd->dy_720 - rev->dy_720 / rev->scale) * 0.5,
            };
        }
        if (scale_err >= 0.005 && scale_err <= 0.036 && err > 5.5 && err <= 10.0) {
            const double mid = (fwd->scale + 1.0 / rev->scale) * 0.5;
            const auto f2 = fit_bank_map(src, dst, before_reticle_720, {mid});
            const auto r2 = fit_bank_map(dst, src, before_reticle_720, {1.0 / mid});
            if (f2.has_value() && r2.has_value()) {
                const double refined = std::hypot(f2->dx_720 / mid + r2->dx_720,
                                                  f2->dy_720 / mid + r2->dy_720);
                if (refined <= 2.0 &&
                    std::min(f2->peak, r2->peak) >= std::min(fwd->peak, rev->peak) &&
                    std::hypot(f2->dx_720 - fwd->dx_720, f2->dy_720 - fwd->dy_720) <= 5.5 &&
                    std::hypot(r2->dx_720 - rev->dx_720, r2->dy_720 - rev->dy_720) <= 5.5 &&
                    std::hypot(f2->dx_720, f2->dy_720) <= 150.0) {
                    if (out_info != nullptr) {
                        out_info->method = "bank_refined";
                        out_info->score = std::round(std::min(f2->peak, r2->peak) * 1000.0) / 1000.0;
                        out_info->reverse_error = std::round(refined * 100.0) / 100.0;
                    }
                    return std::pair<double, double>{
                        (f2->dx_720 - r2->dx_720 * mid) * 0.5,
                        (f2->dy_720 - r2->dy_720 * mid) * 0.5,
                    };
                }
            }
        }
        if (out_info != nullptr) out_info->method = "bank_disagreement";
        return std::nullopt;
    }

    if (out_info != nullptr) out_info->method = "no_alignment";
    return std::nullopt;
}

std::optional<BobberHit> detect_partial_red_reticle(const ImageView& frame_bgr,
                                                    double vertical_scale,
                                                    const ReticleClassifierAI* reticle_ai) {
    if (frame_bgr.empty() || !std::isfinite(vertical_scale) ||
        vertical_scale < 0.65 || vertical_scale > 1.50 || reticle_ai == nullptr || !reticle_ai->ready()) {
        return std::nullopt;
    }
    const Frame720View img = ensure_720_view(frame_bgr);
    if (img.empty()) {
        return std::nullopt;
    }
    // ROI: [86:605, 105:1175] -> w=1070, h=519
    constexpr int kRx = 105;
    constexpr int kRy = 86;
    constexpr int kRw = 1070;
    constexpr int kRh = 519;
    common::GrayBuffer red(kRw, kRh, 0u);
    for (int y = 0; y < kRh; ++y) {
        const std::uint8_t* src_row = img.view.row(kRy + y);
        std::uint8_t* dst_row = red.row(y);
        for (int x = 0; x < kRw; ++x) {
            const std::uint8_t* p = src_row + static_cast<std::size_t>(kRx + x) * 3u;
            std::uint8_t h = 0, s = 0, v = 0;
            bgr_to_hsv_pixel(p[0], p[1], p[2], h, s, v);
            const int r_minus_g = static_cast<int>(p[2]) - static_cast<int>(p[1]);
            if ((h <= 9u || h >= 160u) && s >= 88u && v >= 148u && r_minus_g > 45) {
                dst_row[x] = 255u;
            }
        }
    }

    const auto comps = common::find_connected_components(red.view(), common::Connectivity::Eight);
    struct RedCand {
        int sectors = 0;
        int cx = 0;
        int cy = 0;
    };
    std::vector<RedCand> hits;
    for (const auto& c : comps) {
        const double h_norm = static_cast<double>(c.h) / vertical_scale;
        const double area_norm = static_cast<double>(c.area) / vertical_scale;
        if (c.w < 9 || c.w > 26 || h_norm < 6.0 || h_norm > 24.0 || area_norm < 48.0 || area_norm > 370.0) {
            continue;
        }
        const int x = static_cast<int>(std::lround(c.cx));
        const int y = static_cast<int>(std::lround(c.cy));
        if (x < 48 || y < 45 || x + 48 >= kRw || y + 45 >= kRh) {
            continue;
        }
        if (x < 175 && y < 145) {
            continue;
        }
        std::array<int, 16> bins{};
        int arc_cnt = 0;
        int inner_cnt = 0;
        double min_u = 1e9, max_u = -1e9, min_v = 1e9, max_v = -1e9;
        for (int dy = -45; dy <= 45; ++dy) {
            const std::uint8_t* rrow = red.row(y + dy);
            const double nv = static_cast<double>(dy) / (24.0 * vertical_scale);
            for (int dx = -48; dx <= 48; ++dx) {
                if (rrow[x + dx] == 0u) continue;
                const double nu = static_cast<double>(dx) / 32.0;
                const double rad = std::hypot(nu, nv);
                if (rad >= 0.76 && rad <= 1.24) {
                    ++arc_cnt;
                    min_u = std::min(min_u, nu);
                    max_u = std::max(max_u, nu);
                    min_v = std::min(min_v, nv);
                    max_v = std::max(max_v, nv);
                    int b = static_cast<int>(std::floor(std::atan2(nv, nu) * 8.0 / kPi + 8.0)) % 16;
                    if (b < 0) b += 16;
                    ++bins[static_cast<std::size_t>(b)];
                } else if (rad > 0.44 && rad < 0.70) {
                    ++inner_cnt;
                }
            }
        }
        if (arc_cnt < 65 || static_cast<double>(inner_cnt) > 0.25 * static_cast<double>(arc_cnt)) {
            continue;
        }
        int occupied = 0;
        for (int cnt : bins) {
            if (cnt >= 3) ++occupied;
        }
        if (occupied < 5 || (max_v - min_v) < 1.15 || (max_u - min_u) < 0.65) {
            continue;
        }
        hits.push_back(RedCand{occupied, x + kRx, y + kRy});
    }
    if (hits.empty()) {
        return std::nullopt;
    }
    std::sort(hits.begin(), hits.end(), [](const RedCand& a, const RedCand& b) {
        return a.sectors > b.sectors;
    });
    const std::size_t limit = std::min<std::size_t>(3u, hits.size());
    for (std::size_t i = 0; i < limit; ++i) {
        const auto& cand = hits[i];
        const auto cls = reticle_ai->classify(img.view, cand.cx, cand.cy, 1.0, vertical_scale);
        if (cls.has_value() && cls->label == ReticleClass::Red && cls->confidence >= 0.75) {
            BobberHit out{};
            out.state = BobberState::Red;
            out.center = Point{cand.cx, cand.cy};
            out.score = cls->confidence;
            out.scale = 1.0;
            out.ring_cov = static_cast<double>(cand.sectors) / 16.0;
            out.ai_used = true;
            out.ai_label = cls->label;
            out.ai_confidence = cls->confidence;
            out.ai_probs = cls->probs;
            return out;
        }
    }
    return std::nullopt;
}

} // namespace petit::six_pond
