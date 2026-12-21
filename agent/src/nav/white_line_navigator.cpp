#include "petit/nav/white_line_navigator.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <deque>
#include <fstream>
#include <numbers>
#include <sstream>
#include <vector>

#include "../task_internal.hpp"
#include "petit/coastal_ai.hpp"
#include "petit/exploration_vision.hpp"
#include "petit/json_lite.hpp"
#include "petit/nav/pose_estimator.hpp"
#include "petit/network_recovery.hpp"
#include "petit/pitch_control.hpp"
#include "petit/task_recovery.hpp"

namespace petit::nav {

namespace {

constexpr double kPi = std::numbers::pi;
constexpr double kUpHeadingRad = -kPi * 0.5;
constexpr int kMaxUnchangedFrames = 4;
constexpr int kMaxOfftrackReacquireSteps = 5;
constexpr int kMaxGuideBackSteps = 4;

double wrap_angle(double a) noexcept {
    return std::remainder(a, 2.0 * kPi);
}

double rad_to_deg(double rad) noexcept {
    return rad * (180.0 / kPi);
}

int count_arm_pixels(const ImageView& mask,
                     const Point& feet,
                     double scale,
                     double dir_rad,
                     double min_dist_720 = 36.0,
                     double max_dist_720 = 185.0,
                     double half_cone_rad = 0.45) {
    if (mask.empty()) return 0;
    const int w = mask.width();
    const int h = mask.height();
    const double r_min = min_dist_720 * scale;
    const double r_max = max_dist_720 * scale;
    const int x0 = std::max(0, static_cast<int>(std::floor(feet.x - r_max)));
    const int x1 = std::min(w - 1, static_cast<int>(std::ceil(feet.x + r_max)));
    const int y0 = std::max(0, static_cast<int>(std::floor(feet.y - r_max)));
    const int y1 = std::min(h - 1, static_cast<int>(std::ceil(feet.y + r_max)));
    const double r_min2 = r_min * r_min;
    const double r_max2 = r_max * r_max;
    const double ux = std::cos(dir_rad);
    const double uy = std::sin(dir_rad);
    const double cos_lim = std::cos(half_cone_rad);
    int hits = 0;
    for (int y = y0; y <= y1; y += 2) {
        const std::uint8_t* row = mask.row(y);
        const double dy = static_cast<double>(y - feet.y);
        for (int x = x0; x <= x1; x += 2) {
            if (row[x] == 0) continue;
            const double dx = static_cast<double>(x - feet.x);
            const double d2 = dx * dx + dy * dy;
            if (d2 < r_min2 || d2 > r_max2) continue;
            const double inv_d = 1.0 / std::sqrt(d2);
            if ((dx * ux + dy * uy) * inv_d >= cos_lim) {
                ++hits;
            }
        }
    }
    return hits;
}

int choose_corner_turn_sign(int left_px, int right_px, int min_arm_px, int preferred_sign = 0) {
    const bool has_left = left_px >= min_arm_px;
    const bool has_right = right_px >= min_arm_px;
    if (!has_left && !has_right) return 0;
    if (has_left && !has_right) return -1;
    if (has_right && !has_left) return 1;
    // 两侧均有臂时，若业务侧有偏好且该侧足够强（>= 另一侧 60%），尊重偏好；否则选像素更多的一侧
    if (preferred_sign < 0 && left_px * 10 >= right_px * 6) return -1;
    if (preferred_sign > 0 && right_px * 10 >= left_px * 6) return 1;
    return (right_px > left_px) ? 1 : -1;
}

void erase_water_inplace(Image& mask, const ImageView& water_mask) {
    if (mask.empty() || water_mask.empty() || water_mask.channels() != 1) return;
    const int w = mask.width();
    const int h = mask.height();
    const int ww = water_mask.width();
    const int wh = water_mask.height();
    for (int y = 0; y < h; ++y) {
        const int wy = std::clamp((y * wh) / h, 0, wh - 1);
        const std::uint8_t* wrow = water_mask.row(wy);
        std::uint8_t* mrow = mask.row(y);
        for (int x = 0; x < w; ++x) {
            const int wx = std::clamp((x * ww) / w, 0, ww - 1);
            if (wrow[wx] > 0) mrow[x] = 0;
        }
    }
}

void or_mask_inplace(Image& dst, const ImageView& src) {
    if (dst.empty() || src.empty() || dst.width() != src.width() || dst.height() != src.height()) {
        return;
    }
    const int w = dst.width();
    const int h = dst.height();
    for (int y = 0; y < h; ++y) {
        std::uint8_t* d = dst.row(y);
        const std::uint8_t* s = src.row(y);
        for (int x = 0; x < w; ++x) {
            if (s[x] > 0) d[x] = 255;
        }
    }
}

int count_mask_nonzero(const ImageView& m) {
    if (m.empty() || m.channels() != 1) return 0;
    int cnt = 0;
    for (int y = 0; y < m.height(); ++y) {
        const std::uint8_t* row = m.row(y);
        for (int x = 0; x < m.width(); ++x) {
            if (row[x] > 0) ++cnt;
        }
    }
    return cnt;
}

} // namespace

IlluminationStats estimate_ground_illumination(const ImageView& bgr_frame,
                                               const Rect& safe_rect) {
    IlluminationStats st{};
    if (bgr_frame.empty() || bgr_frame.channels() < 3) return st;
    const Rect roi = safe_rect.empty()
                         ? Rect{0, 0, bgr_frame.width(), bgr_frame.height()}
                         : safe_rect.clamped(bgr_frame.width(), bgr_frame.height());
    const int y0 = roi.y + static_cast<int>(roi.h * 0.22);
    const int y1 = roi.y + static_cast<int>(roi.h * 0.90);
    const int x0 = roi.x + static_cast<int>(roi.w * 0.08);
    const int x1 = roi.x + static_cast<int>(roi.w * 0.92);
    const int cx0 = roi.x + static_cast<int>(roi.w * 0.42);
    const int cx1 = roi.x + static_cast<int>(roi.w * 0.58);
    const int cy0 = roi.y + static_cast<int>(roi.h * 0.35);
    const int cy1 = roi.y + static_cast<int>(roi.h * 0.65);

    std::array<int, 256> hist_b{}, hist_g{}, hist_r{};
    double sum_l = 0.0, sum_l2 = 0.0;
    int count = 0;
    const int ch = bgr_frame.channels();
    for (int y = y0; y < y1; y += 2) {
        const std::uint8_t* row = bgr_frame.row(y);
        for (int x = x0; x < x1; x += 2) {
            if (x >= cx0 && x <= cx1 && y >= cy0 && y <= cy1) continue;
            const std::uint8_t* p = row + static_cast<std::size_t>(x) * static_cast<std::size_t>(ch);
            const std::uint8_t b = p[0], g = p[1], r = p[2];
            ++hist_b[b];
            ++hist_g[g];
            ++hist_r[r];
            const double l = 0.114 * b + 0.587 * g + 0.299 * r;
            sum_l += l;
            sum_l2 += l * l;
            ++count;
        }
    }
    if (count < 32) return st;
    auto percentile = [count](const std::array<int, 256>& h, double q) -> double {
        const int target = std::clamp(static_cast<int>(std::lround(count * q)), 1, count);
        int acc = 0;
        for (int i = 0; i < 256; ++i) {
            acc += h[static_cast<std::size_t>(i)];
            if (acc >= target) return static_cast<double>(i);
        }
        return 255.0;
    };
    // White-Patch 99.5% 分位光源估计：即使画面 98% 为纯绿草地且白线仅占 ~0.6% 面积，也能准确锁定中性白点
    const double pb = std::max(24.0, percentile(hist_b, 0.995));
    const double pg = std::max(24.0, percentile(hist_g, 0.995));
    const double pr = std::max(24.0, percentile(hist_r, 0.995));
    const double p_ref = std::clamp((pb + pg + pr) / 3.0, 90.0, 235.0);
    st.gain_b = std::clamp(p_ref / pb, 0.55, 2.20);
    st.gain_g = std::clamp(p_ref / pg, 0.55, 2.20);
    st.gain_r = std::clamp(p_ref / pr, 0.55, 2.20);
    const double inv = 1.0 / static_cast<double>(count);
    st.mean_luma = sum_l * inv;
    st.luma_std = std::sqrt(std::max(0.0, sum_l2 * inv - st.mean_luma * st.mean_luma));
    return st;
}

Image normalize_ground_white_balance_bgr(const ImageView& bgr_frame,
                                         const Rect& safe_rect,
                                         IlluminationStats* out_stats) {
    if (bgr_frame.empty() || bgr_frame.channels() < 3) return {};
    const IlluminationStats st = estimate_ground_illumination(bgr_frame, safe_rect);
    if (out_stats != nullptr) *out_stats = st;

    std::array<std::uint8_t, 256> lut_b{}, lut_g{}, lut_r{};
    for (int i = 0; i < 256; ++i) {
        lut_b[static_cast<std::size_t>(i)] =
            static_cast<std::uint8_t>(std::clamp(static_cast<int>(std::lround(i * st.gain_b)), 0, 255));
        lut_g[static_cast<std::size_t>(i)] =
            static_cast<std::uint8_t>(std::clamp(static_cast<int>(std::lround(i * st.gain_g)), 0, 255));
        lut_r[static_cast<std::size_t>(i)] =
            static_cast<std::uint8_t>(std::clamp(static_cast<int>(std::lround(i * st.gain_r)), 0, 255));
    }

    const int w = bgr_frame.width();
    const int h = bgr_frame.height();
    const int ch = bgr_frame.channels();
    Image out(w, h, 3, 0);
    for (int y = 0; y < h; ++y) {
        const std::uint8_t* src = bgr_frame.row(y);
        std::uint8_t* dst = out.row(y);
        for (int x = 0; x < w; ++x) {
            const std::uint8_t* sp = src + static_cast<std::size_t>(x) * static_cast<std::size_t>(ch);
            std::uint8_t* dp = dst + static_cast<std::size_t>(x) * 3;
            dp[0] = lut_b[sp[0]];
            dp[1] = lut_g[sp[1]];
            dp[2] = lut_r[sp[2]];
        }
    }
    return out;
}

Image extract_adaptive_white_line_ridge(const ImageView& bgr_frame,
                                        const ImageView& water_mask,
                                        const CoordMapper* mapper) {
    if (bgr_frame.empty() || bgr_frame.channels() < 3) return {};
    const int src_w = bgr_frame.width();
    const int src_h = bgr_frame.height();
    constexpr int kWorkW = 480;
    constexpr int kWorkH = 270;

    Image resized_buf;
    const bool direct_view = (src_w == kWorkW && src_h == kWorkH && bgr_frame.channels() == 3);
    if (!direct_view) {
        resized_buf = resize(bgr_frame, kWorkW, kWorkH, InterpMode::Bilinear);
    }
    const ImageView small_view = direct_view ? bgr_frame : resized_buf.view();
    const Rect small_safe = mapper ? Rect{
        std::clamp(mapper->safe_rect().x * kWorkW / std::max(1, src_w), 0, kWorkW - 1),
        std::clamp(mapper->safe_rect().y * kWorkH / std::max(1, src_h), 0, kWorkH - 1),
        std::clamp(mapper->safe_rect().w * kWorkW / std::max(1, src_w), 1, kWorkW),
        std::clamp(mapper->safe_rect().h * kWorkH / std::max(1, src_h), 1, kWorkH)
    } : Rect{0, 0, kWorkW, kWorkH};

    const Image wb = normalize_ground_white_balance_bgr(small_view, small_safe);
    if (wb.empty()) return {};

    // 计算灰度 L 与去色偏残余色度 C（取原图色度与白平衡后色度的较小值，既抗黄昏/夜晚强色偏，又防纯绿大草地误伤白线）
    std::vector<float> luma(static_cast<std::size_t>(kWorkW * kWorkH), 0.0f);
    std::vector<std::uint8_t> chroma(static_cast<std::size_t>(kWorkW * kWorkH), 0);
    const int src_ch = small_view.channels();
    for (int y = 0; y < kWorkH; ++y) {
        const std::uint8_t* row = wb.row(y);
        const std::uint8_t* raw_row = small_view.row(y);
        for (int x = 0; x < kWorkW; ++x) {
            const std::uint8_t b = row[x * 3 + 0];
            const std::uint8_t g = row[x * 3 + 1];
            const std::uint8_t r = row[x * 3 + 2];
            const int wb_c = std::max({b, g, r}) - std::min({b, g, r});
            const std::uint8_t* rp = raw_row + static_cast<std::size_t>(x) * static_cast<std::size_t>(src_ch);
            const int raw_c = std::max({rp[0], rp[1], rp[2]}) - std::min({rp[0], rp[1], rp[2]});
            const std::size_t idx = static_cast<std::size_t>(y * kWorkW + x);
            luma[idx] = 0.114f * b + 0.587f * g + 0.299f * r;
            chroma[idx] = static_cast<std::uint8_t>(std::min(wb_c, raw_c));
        }
    }

    // 积分图求 19x19 局部均值与方差（O(1)/px，全时段相对亮度 Z-Score）
    const int iw = kWorkW + 1;
    std::vector<double> sat(static_cast<std::size_t>(iw * (kWorkH + 1)), 0.0);
    std::vector<double> sat2(static_cast<std::size_t>(iw * (kWorkH + 1)), 0.0);
    for (int y = 0; y < kWorkH; ++y) {
        double rs = 0.0, rs2 = 0.0;
        for (int x = 0; x < kWorkW; ++x) {
            const double v = luma[static_cast<std::size_t>(y * kWorkW + x)];
            rs += v;
            rs2 += v * v;
            const std::size_t cur = static_cast<std::size_t>((y + 1) * iw + (x + 1));
            const std::size_t up = static_cast<std::size_t>(y * iw + (x + 1));
            sat[cur] = sat[up] + rs;
            sat2[cur] = sat2[up] + rs2;
        }
    }

    constexpr int kRad = 9; // 19x19 窗口，覆盖白线+两侧暗路缘
    constexpr int kFlank = 6; // 480x270 下约 6px 处为白线两侧暗色路缘
    std::vector<std::uint8_t> seed(static_cast<std::size_t>(kWorkW * kWorkH), 0);
    std::vector<std::uint8_t> weak(static_cast<std::size_t>(kWorkW * kWorkH), 0);

    const int top_hud = small_safe.y + static_cast<int>(small_safe.h * 0.14);
    const int bot_hud = small_safe.y + static_cast<int>(small_safe.h * 0.94);
    const int left_hud = small_safe.x + static_cast<int>(small_safe.w * 0.04);
    const int right_hud = small_safe.x + static_cast<int>(small_safe.w * 0.94);

    // 屏蔽角色身体/白色帽子/手持钓竿区域，避免白帽或白竿与脚下白线粘连产生多分支歧义
    const Point feet_src = mapper ? route_feet(*mapper) : Point{src_w / 2, static_cast<int>(std::lround(src_h * 0.635))};
    const double sx_w = static_cast<double>(kWorkW) / static_cast<double>(src_w);
    const double sy_w = static_cast<double>(kWorkH) / static_cast<double>(src_h);
    const double scale_src = mapper ? std::max(0.25, mapper->safe_rect().h / 720.0) : (static_cast<double>(src_h) / 720.0);
    const int char_x0 = std::clamp(static_cast<int>(std::floor((feet_src.x - 58.0 * scale_src) * sx_w)), 0, kWorkW - 1);
    const int char_x1 = std::clamp(static_cast<int>(std::ceil((feet_src.x + 58.0 * scale_src) * sx_w)), char_x0, kWorkW - 1);
    const int char_y0 = std::clamp(static_cast<int>(std::floor((feet_src.y - 168.0 * scale_src) * sy_w)), 0, kWorkH - 1);
    const int char_y1 = std::clamp(static_cast<int>(std::ceil((feet_src.y + 14.0 * scale_src) * sy_w)), char_y0, kWorkH - 1);

    for (int y = top_hud; y < bot_hud; ++y) {
        const int y0 = std::max(0, y - kRad);
        const int y1 = std::min(kWorkH - 1, y + kRad);
        const bool in_char_y = (y >= char_y0 && y <= char_y1);
        for (int x = left_hud; x < right_hud; ++x) {
            if (in_char_y && x >= char_x0 && x <= char_x1) continue;
            const std::size_t idx = static_cast<std::size_t>(y * kWorkW + x);
            const std::uint8_t c = chroma[idx];
            if (c > 42) continue;

            const int x0 = std::max(0, x - kRad);
            const int x1 = std::min(kWorkW - 1, x + kRad);
            const double area = static_cast<double>((y1 - y0 + 1) * (x1 - x0 + 1));
            const double s1 = sat[static_cast<std::size_t>((y1 + 1) * iw + (x1 + 1))]
                            - sat[static_cast<std::size_t>(y0 * iw + (x1 + 1))]
                            - sat[static_cast<std::size_t>((y1 + 1) * iw + x0)]
                            + sat[static_cast<std::size_t>(y0 * iw + x0)];
            const double s2 = sat2[static_cast<std::size_t>((y1 + 1) * iw + (x1 + 1))]
                            - sat2[static_cast<std::size_t>(y0 * iw + (x1 + 1))]
                            - sat2[static_cast<std::size_t>((y1 + 1) * iw + x0)]
                            + sat2[static_cast<std::size_t>(y0 * iw + x0)];
            const double mean = s1 / area;
            const double std_v = std::sqrt(std::max(0.0, s2 / area - mean * mean));
            const double lv = luma[idx];
            const double z = (lv - mean) / std::max(std_v, 10.0);
            if (z < 0.85) continue;

            // 暗边—亮芯—暗边对称脊线检验（水平或垂直或对角任一方向存在双侧暗路缘）
            const double drop_need = std::max(14.0, 0.75 * std_v);
            auto dark_pair = [&](int dx, int dy) -> bool {
                const int ax = std::clamp(x - dx, 0, kWorkW - 1);
                const int ay = std::clamp(y - dy, 0, kWorkH - 1);
                const int bx = std::clamp(x + dx, 0, kWorkW - 1);
                const int by = std::clamp(y + dy, 0, kWorkH - 1);
                const double la = luma[static_cast<std::size_t>(ay * kWorkW + ax)];
                const double lb = luma[static_cast<std::size_t>(by * kWorkW + bx)];
                return (lv - la >= drop_need) && (lv - lb >= drop_need);
            };
            const bool has_flank = dark_pair(kFlank, 0) || dark_pair(0, kFlank) ||
                                   dark_pair(kFlank, kFlank) || dark_pair(kFlank, -kFlank);
            if (!has_flank) continue;

            weak[idx] = 1;
            if (z >= 1.30 && c <= 32) {
                seed[idx] = 1;
            }
        }
    }

    // 滞回生长：仅保留与高置信种子连通的弱脊线，抑制孤立噪点
    Image out_small(kWorkW, kWorkH, 1, 0);
    std::deque<int> q;
    for (int i = 0; i < kWorkW * kWorkH; ++i) {
        if (seed[static_cast<std::size_t>(i)]) {
            out_small.row(i / kWorkW)[i % kWorkW] = 255;
            q.push_back(i);
        }
    }
    constexpr int kDx[8] = {-1, 0, 1, -1, 1, -1, 0, 1};
    constexpr int kDy[8] = {-1, -1, -1, 0, 0, 1, 1, 1};
    while (!q.empty()) {
        const int cur = q.front();
        q.pop_front();
        const int cx = cur % kWorkW;
        const int cy = cur / kWorkW;
        for (int k = 0; k < 8; ++k) {
            const int nx = cx + kDx[k];
            const int ny = cy + kDy[k];
            if (nx < 0 || nx >= kWorkW || ny < 0 || ny >= kWorkH) continue;
            const std::size_t nidx = static_cast<std::size_t>(ny * kWorkW + nx);
            if (weak[nidx] && out_small.row(ny)[nx] == 0) {
                out_small.row(ny)[nx] = 255;
                q.push_back(ny * kWorkW + nx);
            }
        }
    }

    Image out = (src_w == kWorkW && src_h == kWorkH)
                    ? std::move(out_small)
                    : resize(out_small.view(), src_w, src_h, InterpMode::Nearest);
    erase_water_inplace(out, water_mask);
    return out;
}

Image fuse_all_day_white_line_mask(const ImageView& bgr_frame,
                                   const ImageView& neural_white_line_mask,
                                   const ImageView& water_mask,
                                   const CoordMapper* mapper,
                                   const ImageView& neural_soil_mask) {
    if (bgr_frame.empty() || bgr_frame.channels() < 3) return {};
    Image base = fuse_inland_white_line_mask(
        bgr_frame,
        neural_white_line_mask,
        water_mask,
        mapper,
        /*include_soil_sandwich=*/true,
        neural_soil_mask);

    const int base_px = count_mask_nonzero(base.view());
    const double area_scale =
        static_cast<double>(bgr_frame.width() * bgr_frame.height()) / (1280.0 * 720.0);
    const int rich_base_px = std::max(1500, static_cast<int>(std::lround(6000.0 * area_scale)));
    if (base_px >= rich_base_px) {
        // 神经+耕土白线已完整覆盖时直接返回，兼顾零延迟与零装扮/装饰地砖误吸纳
        erase_water_inplace(base, water_mask);
        return base;
    }

    Image ridge = extract_adaptive_white_line_ridge(bgr_frame, water_mask, mapper);
    if (ridge.empty()) return base;

    // 存在耕土语义掩膜时，仅允许在耕土走廊附近吸纳 CV 亮脊，彻底隔离路外浅色方砖与花丛
    if (!neural_soil_mask.empty() && neural_soil_mask.channels() == 1) {
        const int soil_nz = count_mask_nonzero(neural_soil_mask);
        const double soil_scale =
            static_cast<double>(neural_soil_mask.width() * neural_soil_mask.height()) / (1280.0 * 720.0);
        if (soil_nz >= std::max(150, static_cast<int>(std::lround(1200.0 * soil_scale)))) {
            Image soil_full = (neural_soil_mask.width() == ridge.width() &&
                               neural_soil_mask.height() == ridge.height())
                                  ? Image::from_view(neural_soil_mask)
                                  : resize(neural_soil_mask, ridge.width(), ridge.height(), InterpMode::Nearest);
            const int rw = ridge.width();
            const int rh = ridge.height();
            for (int y = 0; y < rh; ++y) {
                std::uint8_t* rrow = ridge.row(y);
                const std::uint8_t* srow = soil_full.row(y);
                for (int x = 0; x < rw; ++x) {
                    if (rrow[x] != 0 && srow[x] == 0) {
                        rrow[x] = 0;
                    }
                }
            }
        }
    }

    const int min_seed_px = std::max(80, static_cast<int>(std::lround(200.0 * area_scale)));

    if (base_px >= min_seed_px) {
        // 用神经/耕土白线做空间门控，仅吸纳与之相连的光照不变脊线，补全黄昏/夜晚断口且零花丛误检
        Image gated = gate_cv_components_by_neural_seed(ridge.view(), base.view());
        or_mask_inplace(base, gated.view());
        erase_water_inplace(base, water_mask);
        return base;
    }
    // 极端光照导致神经白线几乎零响应时，直接回退光照不变脊线骨架
    if (!base.empty()) {
        or_mask_inplace(ridge, base.view());
    }
    erase_water_inplace(ridge, water_mask);
    return ridge;
}

Image normalize_luma_for_motion(const ImageView& bgr_frame) {
    if (bgr_frame.empty()) return {};
    const int w = bgr_frame.width();
    const int h = bgr_frame.height();
    const int ch = bgr_frame.channels();
    Image gray(w, h, 1, 0);
    for (int y = 0; y < h; ++y) {
        const std::uint8_t* s = bgr_frame.row(y);
        std::uint8_t* d = gray.row(y);
        if (ch == 1) {
            std::copy(s, s + w, d);
        } else {
            for (int x = 0; x < w; ++x) {
                const std::uint8_t* p = s + static_cast<std::size_t>(x) * static_cast<std::size_t>(ch);
                d[x] = static_cast<std::uint8_t>(
                    std::clamp(static_cast<int>(0.114 * p[0] + 0.587 * p[1] + 0.299 * p[2]), 0, 255));
            }
        }
    }

    // 无块边界的全局百分位线性对比度拉伸（P5..P95 -> 0..255），
    // 100% 平移不变（零网格接缝，彻底消除 VO (0,0) 假锁死），同时在黄昏/夜晚低对比度下保留全频段地面纹理
    std::array<int, 256> hist{};
    int total = 0;
    for (int y = 0; y < h; y += 2) {
        const std::uint8_t* r = gray.row(y);
        for (int x = 0; x < w; x += 2) {
            ++hist[r[x]];
            ++total;
        }
    }
    int p5 = 0;
    int p95 = 255;
    if (total > 0) {
        const int t5 = std::max(1, total * 5 / 100);
        const int t95 = std::max(1, total * 95 / 100);
        int acc = 0;
        bool got5 = false;
        for (int i = 0; i < 256; ++i) {
            acc += hist[static_cast<std::size_t>(i)];
            if (!got5 && acc >= t5) {
                p5 = i;
                got5 = true;
            }
            if (acc >= t95) {
                p95 = i;
                break;
            }
        }
    }
    const double span = std::max(24.0, static_cast<double>(p95 - p5));
    const double inv_span = 255.0 / span;

    Image norm(w, h, 1, 0);
    for (int y = 0; y < h; ++y) {
        const std::uint8_t* r = gray.row(y);
        std::uint8_t* o = norm.row(y);
        for (int x = 0; x < w; ++x) {
            const int v = static_cast<int>(std::lround((static_cast<double>(r[x]) - p5) * inv_span));
            o[x] = static_cast<std::uint8_t>(std::clamp(v, 0, 255));
        }
    }
    return norm;
}

void SlidingWindowStallGuard::reset() noexcept {
    anchor_luma_ = {};
    anchor_time_s_ = 0.0;
    stalled_since_s_ = 0.0;
    has_anchor_ = false;
    in_stall_ = false;
}

StallCheckResult SlidingWindowStallGuard::update(const ImageView& bgr_frame,
                                                 double now_s,
                                                 double scale,
                                                 double* out_disp_px) {
    if (out_disp_px != nullptr) *out_disp_px = -1.0;
    if (bgr_frame.empty()) return StallCheckResult::Ok;
    Image cur_luma = normalize_luma_for_motion(bgr_frame);
    if (!has_anchor_ || anchor_luma_.empty() ||
        anchor_luma_.width() != cur_luma.width() || anchor_luma_.height() != cur_luma.height()) {
        anchor_luma_ = std::move(cur_luma);
        anchor_time_s_ = now_s;
        has_anchor_ = true;
        in_stall_ = false;
        return StallCheckResult::Ok;
    }

    const double elapsed_s = now_s - anchor_time_s_;
    if (elapsed_s < cfg_.min_window_s) {
        return StallCheckResult::Ok;
    }

    // 先计算地面 ROI 帧差 MAD：画面几乎完全静止时直接判 0 位移（避免周期性花丛产生相位混叠假位移）
    const int w = cur_luma.width();
    const int h = cur_luma.height();
    const int x0 = w * 18 / 100;
    const int x1 = w * 82 / 100;
    const int y0 = h * 18 / 100;
    const int y1 = h * 84 / 100;
    double diff_sum = 0.0;
    int cnt = 0;
    for (int y = y0; y < y1; y += 4) {
        const std::uint8_t* a = anchor_luma_.row(y);
        const std::uint8_t* b = cur_luma.row(y);
        for (int x = x0; x < x1; x += 4) {
            diff_sum += std::abs(static_cast<int>(a[x]) - static_cast<int>(b[x]));
            ++cnt;
        }
    }
    const double mad = diff_sum / std::max(1, cnt);

    double disp_720 = 0.0;
    if (mad >= 1.5) {
        const auto vo = VisualOdometry2D{}.estimate(anchor_luma_.view(), cur_luma.view());
        if (!vo.valid || vo.match_failed || vo.inlier_cells < std::max(1, vo.required_inlier_cells)) {
            // 低纹理草地 VO 无法匹配时，若地面 ROI 确有明显变化则判定仍在推进
            if (mad >= 2.5) {
                anchor_luma_ = std::move(cur_luma);
                anchor_time_s_ = now_s;
                in_stall_ = false;
                recovery_attempts_ = 0;
                return StallCheckResult::Ok;
            }
            disp_720 = 0.0;
        } else {
            disp_720 = std::hypot(vo.dx_px, vo.dy_px) / std::max(0.25, scale);
        }
    }
    if (out_disp_px != nullptr) *out_disp_px = disp_720;

    if (disp_720 >= cfg_.min_disp_px_720) {
        // 确认真实前进，刷新滑动窗并清零脱困计数
        anchor_luma_ = std::move(cur_luma);
        anchor_time_s_ = now_s;
        in_stall_ = false;
        recovery_attempts_ = 0;
        return StallCheckResult::Ok;
    }

    if (!in_stall_) {
        in_stall_ = true;
        stalled_since_s_ = anchor_time_s_;
    }
    if (now_s - stalled_since_s_ >= cfg_.stall_confirm_s) {
        if (recovery_attempts_ < cfg_.max_recovery_attempts) {
            ++recovery_attempts_;
            anchor_luma_ = std::move(cur_luma);
            anchor_time_s_ = now_s;
            in_stall_ = false;
            return StallCheckResult::NeedRecovery;
        }
        return StallCheckResult::ConfirmedStalled;
    }
    return StallCheckResult::Ok;
}

WhiteLineNavigator::WhiteLineNavigator(TaskContext& ctx,
                                       WhiteLineNavConfig cfg,
                                       IWhiteLineTaskHooks* hooks)
    : ctx_(ctx),
      cfg_(std::move(cfg)),
      hooks_(hooks),
      joy_(*ctx.touch, *ctx.mapper, *ctx.clock),
      safe_(ctx.mapper->safe_rect()),
      width_(ctx.mapper->frame_width()),
      height_(ctx.mapper->frame_height()),
      scale_(ctx.mapper->scale()),
      deadline_(ctx.clock->now_s() + cfg_.max_total_minutes * 60.0),
      stall_guard_(cfg_.stall_cfg) {
    joy_.set_external_stop_probe([this] { return stopped(); });
    load_hot_reload_tuning();
    if (cfg_.line_detector == "ai" && ctx_.coastal_ai != nullptr) {
        inland_ai_ = ctx_.coastal_ai->resolve_inland_segmenter("v7", ctx_.resolver);
    }
}

double WhiteLineNavigator::now() const { return ctx_.clock->now_s(); }
bool WhiteLineNavigator::stopped() const { return ctx_.should_stop() || now() >= deadline_; }
void WhiteLineNavigator::wait(double s) { ctx_.clock->sleep_s(s); }

Image WhiteLineNavigator::capture() {
    auto f = ctx_.frames->capture();
    if (!f.ok() || f.value.empty() || f.value.width() != width_ || f.value.height() != height_) {
        return {};
    }
    return std::move(f.value);
}

WhiteLineSnapshot WhiteLineNavigator::observe_snapshot(const ImageView& frame) {
    WhiteLineSnapshot snap{};
    snap.illum = estimate_ground_illumination(frame, safe_);

    Image nn_wl;
    Image nn_water;
    Image nn_soil;
    if (inland_ai_ != nullptr) {
        if (const auto seg = inland_ai_->segment(frame, frame.width(), frame.height());
            seg.has_value()) {
            if (!seg->white_line_mask.empty()) nn_wl = seg->white_line_mask.clone();
            if (!seg->water_mask_small.empty()) nn_water = seg->water_mask_small.clone();
            if (!seg->soil_mask.empty()) nn_soil = seg->soil_mask.clone();
        }
    }

    // 全时段融合掩膜（AI 语义 + 光照不变脊线 + 神经种子门控，完全不依赖时钟）
    snap.fused_mask = fuse_all_day_white_line_mask(
        frame, nn_wl.view(), nn_water.view(), ctx_.mapper, nn_soil.view());
    snap.water_mask = std::move(nn_water);
    snap.soil_mask = std::move(nn_soil);

    // 将全时段融合掩膜直接作为 neural_white_line_mask 喂给 observe_route（prefer_neural=true），
    // 这样 observe_route 复用统一的骨架追踪、躯干自遮挡桥接、弯道判定；
    // 同时以画面实时亮度（而非系统时钟）驱动 observe_route 内部沙土站点光照分支，彻底消除对系统时间的依赖。
    const int pixel_light_minute = (snap.illum.mean_luma >= 95.0) ? 720 : 1320;
    auto obs = observe_route(frame,
                             *ctx_.mapper,
                             heading_,
                             "white_line",
                             {},
                             /*server_minute=*/pixel_light_minute,
                             420,
                             960,
                             cfg_.wood_stations,
                             /*returning=*/false,
                             snap.fused_mask.view(),
                             snap.water_mask.view(),
                             snap.soil_mask.view(),
                             /*prefer_neural_white_line=*/!snap.fused_mask.empty());
    if (obs.status == RouteStatus::Lost && !snap.fused_mask.empty()) {
        const auto wide_obs = observe_route(frame,
                                            *ctx_.mapper,
                                            heading_,
                                            "white_line",
                                            {},
                                            /*server_minute=*/pixel_light_minute,
                                            420,
                                            960,
                                            cfg_.wood_stations,
                                            /*returning=*/true,
                                            snap.fused_mask.view(),
                                            snap.water_mask.view(),
                                            snap.soil_mask.view(),
                                            /*prefer_neural_white_line=*/true);
        if (wide_obs.status == RouteStatus::Follow || wide_obs.status == RouteStatus::End) {
            obs = wide_obs;
        }
    }

    snap.route = std::move(obs);
    const ImageView pm = snap.fused_mask.empty() ? snap.route.mask.view() : snap.fused_mask.view();
    if (!pm.empty()) {
        snap.up_px = count_arm_pixels(pm, snap.route.feet, scale_, kUpHeadingRad);
        snap.left_px = count_arm_pixels(pm, snap.route.feet, scale_, wrap_angle(kUpHeadingRad - kPi * 0.5));
        snap.right_px = count_arm_pixels(pm, snap.route.feet, scale_, wrap_angle(kUpHeadingRad + kPi * 0.5));
        snap.down_px = count_arm_pixels(pm, snap.route.feet, scale_, wrap_angle(kUpHeadingRad + kPi));
    }
    snap.heading_err_deg = rad_to_deg(wrap_angle(snap.route.heading - kUpHeadingRad));
    return snap;
}

void drag_camera_yaw_calibrated(VirtualJoystick& joy,
                                double yaw_deg,
                                double deadzone_px,
                                double px_per_deg,
                                const std::function<bool()>& stop_probe,
                                const std::function<void(double)>& wait_fn) {
    if (!std::isfinite(yaw_deg) || std::abs(yaw_deg) < 12.0) return;
    const double sign = (yaw_deg >= 0.0) ? 1.0 : -1.0;
    const double abs_deg = std::abs(yaw_deg);
    const double dz = std::clamp(deadzone_px, 80.0, 230.0);
    const double k = std::clamp(px_per_deg, 0.45, 2.50);
    // 自适应镜头水平转镜曲线：dx = eff_dz + |deg| * k（小角 <45° 平滑收紧死区防止微调过冲；>120° 才拆多拍，
    // 单拍 dx 严格 <= 275px < kMaxCameraSegDx720(280)，避免 drag_camera 内部静默拆成 2 段导致过转与双倍耗时）。
    const int chunks = (abs_deg > 120.0)
                           ? std::clamp(static_cast<int>(std::ceil(abs_deg / 95.0)), 2, 4)
                           : 1;
    const double per_chunk_deg = abs_deg / static_cast<double>(chunks);
    const double eff_dz = (per_chunk_deg < 45.0)
                              ? (dz * (0.82 + 0.18 * (per_chunk_deg / 45.0)))
                              : dz;
    const double chunk_dx = sign * std::clamp(eff_dz + per_chunk_deg * k, 130.0, 275.0);
    joy.release_all(TouchReleaseReason::SharpTurn);
    for (int ci = 0; ci < chunks && (!stop_probe || !stop_probe()); ++ci) {
        (void)joy.drag_camera(chunk_dx, 0.0, 8, 0.012, /*resume_move=*/false);
        if (wait_fn) wait_fn(0.08);
    }
}

void WhiteLineNavigator::drag_yaw_calibrated(double yaw_deg) {
    drag_camera_yaw_calibrated(
        joy_, yaw_deg, adaptive_yaw_deadzone_px_, adaptive_yaw_px_per_deg_,
        [this]() { return stopped(); },
        [this](double s) { wait(s); });
}

namespace {

// 12 扇区（30° 步进）罗盘臂探测：在拐角/歧义/丢线态仍能精准读出最强白线延伸方向
std::pair<double, int> find_dominant_arm_deg(const ImageView& mask,
                                             Point feet,
                                             double scale,
                                             int prefer_sign = 0) {
    if (mask.empty()) return {0.0, 0};
    int best_px = -1;
    double best_deg = 0.0;
    for (int k = 0; k < 12; ++k) {
        const double deg = -180.0 + static_cast<double>(k) * 30.0;
        const double ang = wrap_angle(kUpHeadingRad + deg * (kPi / 180.0));
        const int px = count_arm_pixels(mask, feet, scale, ang);
        const bool tie_prefer =
            (px == best_px && prefer_sign != 0 &&
             ((prefer_sign < 0 && deg < 0.0) || (prefer_sign > 0 && deg > 0.0)));
        if (px > best_px || tie_prefer) {
            best_px = px;
            best_deg = deg;
        }
    }
    return {best_deg, std::max(0, best_px)};
}

// 非后向宽角罗盘探测：扫描 [-105°, -30°] 与 [+30°, +105°]（排除 ±120°~180° 身后来路），
// 防止因相机残余偏角导致 90° 拐角落在 ±100°~±110° 时被狭角 left_px/right_px 漏检，同时不把真尽头的来路误判为拐角
std::pair<double, int> find_side_compass_arm_deg(const ImageView& mask,
                                                 Point feet,
                                                 double scale,
                                                 int prefer_sign = 0) {
    if (mask.empty()) return {0.0, 0};
    constexpr double kAnglesDeg[] = {-105.0, -90.0, -60.0, -30.0, 30.0, 60.0, 90.0, 105.0};
    int best_px = 0;
    double best_deg = 0.0;
    for (double deg : kAnglesDeg) {
        const double ang = wrap_angle(kUpHeadingRad + deg * (kPi / 180.0));
        const int px = count_arm_pixels(mask, feet, scale, ang);
        const bool tie_prefer =
            (px == best_px && px > 0 && prefer_sign != 0 &&
             ((prefer_sign < 0 && deg < 0.0) || (prefer_sign > 0 && deg > 0.0)));
        if (px > best_px || tie_prefer) {
            best_px = px;
            best_deg = deg;
        }
    }
    return {best_deg, best_px};
}

// 前半平面罗盘臂探测（仅扫描 [-max_abs_deg, +max_abs_deg]，步进 15°，绝不看身后来路 ±120°~180°）：
// 防止转镜未转满 90° 时因透视下身后来路像素面积更大而误选 ±150° 提前放弃校准。
std::pair<double, int> find_forward_cone_arm_deg(const ImageView& mask,
                                                 Point feet,
                                                 double scale,
                                                 double max_abs_deg = 90.0,
                                                 int prefer_sign = 0) {
    if (mask.empty()) return {0.0, 0};
    int best_px = 0;
    double best_deg = 0.0;
    const int steps = std::max(1, static_cast<int>(std::floor(max_abs_deg / 15.0)));
    for (int k = -steps; k <= steps; ++k) {
        const double deg = static_cast<double>(k) * 15.0;
        const double ang = wrap_angle(kUpHeadingRad + deg * (kPi / 180.0));
        const int px = count_arm_pixels(mask, feet, scale, ang);
        const bool tie_prefer =
            (px == best_px && px > 0 && prefer_sign != 0 &&
             ((prefer_sign < 0 && deg < 0.0) || (prefer_sign > 0 && deg > 0.0)));
        if (px > best_px || tie_prefer) {
            best_px = px;
            best_deg = deg;
        }
    }
    return {best_deg, best_px};
}

} // namespace

void WhiteLineNavigator::rotate_camera_to_vertical(double initial_turn_deg) {
    double turn_deg = initial_turn_deg;
    const int init_sign = (initial_turn_deg >= 0.0) ? 1 : -1;
    int final_up_px = 0;
    int final_status = -1;
    int final_rem_deg = 0;
    for (int iter = 0; iter < 3 && !stopped(); ++iter) {
        if (!std::isfinite(turn_deg) || std::abs(turn_deg) < 15.0) break;
        drag_yaw_calibrated(turn_deg);
        heading_ = kUpHeadingRad;
        wait(0.16);
        if (stopped()) break;

        Image f = capture();
        if (f.empty()) break;
        const auto snap = observe_snapshot(f.view());
        final_up_px = snap.up_px;
        final_status = static_cast<int>(snap.route.status);
        const ImageView pm = snap.fused_mask.empty() ? snap.route.mask.view() : snap.fused_mask.view();

        // 在线自适应灵敏度标定（抗发散保护）：
        // 仅在首拍 70°~105° 转镜后处于清晰 Follow 态（up_px >= 40 且 |残余偏角| <= 35°）时更新，
        // 严禁在 Ambiguous/Lost 态或粗分箱罗盘上更新导致正反馈发散；|残余偏角| <= 8° 视为已精准落入死区不抖动。
        if (iter == 0 && std::abs(initial_turn_deg) >= 70.0 && std::abs(initial_turn_deg) <= 105.0 &&
            snap.route.status == RouteStatus::Follow && snap.up_px >= 40 &&
            std::abs(snap.heading_err_deg) >= 8.0 && std::abs(snap.heading_err_deg) <= 35.0) {
            const double target_abs = std::abs(initial_turn_deg);
            const double actual_deg =
                target_abs - static_cast<double>(init_sign) * snap.heading_err_deg;
            if (actual_deg >= 55.0 && actual_deg <= 125.0) {
                const double ratio = std::clamp(target_abs / actual_deg, 0.82, 1.22);
                const double alpha_k = (adaptive_yaw_samples_ < 3) ? 0.28 : 0.18;
                const double alpha_dz = (adaptive_yaw_samples_ < 3) ? 0.08 : 0.05;
                adaptive_yaw_px_per_deg_ = std::clamp(
                    adaptive_yaw_px_per_deg_ * (1.0 - alpha_k + alpha_k * ratio), 0.65, 1.65);
                adaptive_yaw_deadzone_px_ = std::clamp(
                    adaptive_yaw_deadzone_px_ * (1.0 - alpha_dz + alpha_dz * ratio), 140.0, 210.0);
                ++adaptive_yaw_samples_;
            }
        }

        // 正上方直臂强劲且不弱于左右侧臂时立即结束，无需多拍补转
        if (snap.up_px >= 90 && snap.up_px >= std::max(snap.left_px, snap.right_px)) {
            final_rem_deg = (snap.route.status == RouteStatus::Follow)
                                ? static_cast<int>(std::lround(snap.heading_err_deg))
                                : 0;
            heading_ = (snap.route.status == RouteStatus::Follow && std::abs(snap.heading_err_deg) <= 26.0)
                           ? snap.route.heading
                           : kUpHeadingRad;
            break;
        }
        if (snap.route.status == RouteStatus::Follow) {
            final_rem_deg = static_cast<int>(std::lround(snap.heading_err_deg));
            // 残余偏角 <= 26° 且前臂清晰时直接交由连续直行摇杆边走边纠偏，避免停步二次微调过冲
            if (std::abs(snap.heading_err_deg) <= 26.0 && snap.up_px >= 45) {
                heading_ = snap.route.heading;
                break;
            }
            if (std::abs(snap.heading_err_deg) <= 65.0 && iter < 2) {
                const double damp = (std::abs(snap.heading_err_deg) < 45.0) ? 0.80 : 0.92;
                turn_deg = snap.heading_err_deg * damp;
                continue;
            }
        }
        // 非 Follow 态或偏角仍大时，仅在前半平面 [-75°, +75°] 闭环微调至正上方 12 点钟，
        // 严禁扫到身后 ±120°~180° 旧来路导致过早退出或反向回转。
        if (iter < 2 && !pm.empty()) {
            const auto [fwd_deg, fwd_px] =
                find_forward_cone_arm_deg(pm, snap.route.feet, scale_, 75.0, init_sign);
            if (fwd_px >= 24 && std::abs(fwd_deg) >= 18.0) {
                final_rem_deg = static_cast<int>(std::lround(fwd_deg));
                const double damp = (std::abs(fwd_deg) < 45.0) ? 0.80 : 0.92;
                turn_deg = fwd_deg * damp;
                continue;
            }
        }
        if (snap.up_px >= 45 && snap.up_px >= std::max(snap.left_px, snap.right_px)) {
            heading_ = kUpHeadingRad;
            break;
        }
        break;
    }
    ++corner_turns_;
    stall_guard_.mark_non_cruise_event();
    const int k_x100 = static_cast<int>(std::lround(adaptive_yaw_px_per_deg_ * 100.0));
    detail::emit_info(
        ctx_,
        cfg_.task_label + "：转镜校准完成（初角=" +
            std::to_string(static_cast<int>(std::lround(initial_turn_deg))) +
            "°，转后状态=" + std::to_string(final_status) +
            " 前臂=" + std::to_string(final_up_px) +
            " 残余偏角=" + std::to_string(final_rem_deg) +
            "° 自适应dz=" + std::to_string(static_cast<int>(std::lround(adaptive_yaw_deadzone_px_))) +
            "px k=" + std::to_string(k_x100 / 100) + "." +
            (k_x100 % 100 < 10 ? "0" : "") + std::to_string(k_x100 % 100) + "）");
}

void WhiteLineNavigator::rotate_camera_180() {
    drag_yaw_calibrated(180.0);
    wait(0.18);
    heading_ = kUpHeadingRad;
    ++uturns_;
    stall_guard_.mark_non_cruise_event();
}

bool WhiteLineNavigator::advance_step_or_cruise(const LineObservation& step_route, bool force_step) {
    if (stopped()) return false;
    if (cfg_.continuous_cruise && joy_.is_multitouch() && !force_step) {
        // 持续持杆巡航：不松手、不重复吃 65ms 落指驻留，彻底消除微步停顿与受阻误报
        if (!route_cruise(ctx_, joy_, step_route, /*smooth_bend_mode=*/step_route.bend,
                          /*sprint_requested=*/false)) {
            return false;
        }
        wait(step_route.bend ? 0.16 : 0.22);
        return !stopped();
    }
    // 无障碍单指或显式步进模式：加长单步推杆时长 (>= 0.26s)，避免 < 0.1s 微步
    const double dur = step_route.bend ? 0.26 : 0.34;
    const double mag = step_route.bend ? 0.84 : 1.0;
    const bool moved = joy_.step_move(step_route.angle, mag, dur, /*release_after=*/true);
    return moved && !stopped();
}

void WhiteLineNavigator::load_hot_reload_tuning() {
    if (cfg_.hot_reload_path.empty()) return;
    std::ifstream in(cfg_.hot_reload_path);
    if (!in.is_open()) return;
    std::ostringstream ss;
    ss << in.rdbuf();
    const auto parsed = parse_json(ss.str());
    if (!parsed.ok() || !parsed.value.is_object()) return;
    const JsonValue& o = parsed.value;
    if (const auto* v = o.find("dead_end_mode")) cfg_.dead_end_mode = v->as_string_or(cfg_.dead_end_mode);
    if (const auto* v = o.find("max_steps")) cfg_.max_steps = std::max(0, v->as_int(cfg_.max_steps));
    if (const auto* v = o.find("continuous_cruise")) cfg_.continuous_cruise = v->as_bool(cfg_.continuous_cruise);
    if (const auto* v = o.find("corner_arm_min_px")) {
        cfg_.corner_arm_min_px = std::clamp(v->as_int(cfg_.corner_arm_min_px), 8, 80);
    }
    if (const auto* v = o.find("up_straight_guard_px")) {
        cfg_.up_straight_guard_px = std::clamp(v->as_int(cfg_.up_straight_guard_px), 6, 80);
    }
    if (const auto* v = o.find("yaw_deadzone_px")) {
        cfg_.yaw_deadzone_px = std::clamp(v->as_double(cfg_.yaw_deadzone_px), 0.0, 200.0);
    }
    if (const auto* v = o.find("yaw_deg_per_px")) {
        cfg_.yaw_deg_per_px = std::clamp(v->as_double(cfg_.yaw_deg_per_px), 0.10, 1.00);
    }
    if (const auto* v = o.find("stall_min_window_s")) {
        cfg_.stall_cfg.min_window_s = std::clamp(v->as_double(cfg_.stall_cfg.min_window_s), 0.8, 5.0);
        stall_guard_ = SlidingWindowStallGuard(cfg_.stall_cfg);
    }
    if (const auto* v = o.find("stall_confirm_s")) {
        cfg_.stall_cfg.stall_confirm_s = std::clamp(v->as_double(cfg_.stall_cfg.stall_confirm_s), 1.5, 8.0);
        stall_guard_ = SlidingWindowStallGuard(cfg_.stall_cfg);
    }
}

WhiteLineRunStats WhiteLineNavigator::finish_ok(std::string_view reason) {
    joy_.release_all();
    WhiteLineRunStats st{};
    st.completed = true;
    st.reason = std::string(reason);
    st.forward_steps = forward_steps_;
    st.corner_turns = corner_turns_;
    st.uturns = uturns_;
    st.pause_actions = pause_actions_;
    return st;
}

WhiteLineRunStats WhiteLineNavigator::finish_err(std::string_view reason) {
    joy_.release_all();
    detail::emit_err(ctx_, cfg_.task_label + "中止：" + std::string(reason));
    WhiteLineRunStats st{};
    st.completed = false;
    st.reason = std::string(reason);
    st.forward_steps = forward_steps_;
    st.corner_turns = corner_turns_;
    st.uturns = uturns_;
    st.pause_actions = pause_actions_;
    return st;
}

WhiteLineRunStats WhiteLineNavigator::run() {
    const bool live_runtime = (ctx_.resolver != nullptr || ctx_.coastal_ai != nullptr);
    if (cfg_.auto_lock_pitch && live_runtime && !stopped()) {
        (void)lock_top_down_pitch(ctx_, joy_, 5);
        if (!stopped()) {
            detail::emit_info(ctx_, cfg_.task_label + "：开局已自动压至俯视角");
            wait(0.15);
        }
    }

    Image prev_frame;
    int unchanged = 0;
    int lost = 0;
    int offtrack_steps = 0;
    int guide_back_steps = 0;
    int overshoot_back_steps = 0;
    bool moved = false;
    bool startup_aligned = false;
    bool startup_flipped_180 = false;
    bool start_hook_done = false;
    bool uturn_done = false;
    int corner_confirm_frames = 0;
    int corner_confirm_sign = 0;
    int last_corner_turn_sign = 0;
    double last_corner_turn_s = -1e9;
    int last_corner_turn_step = -999;
    int post_turn_forward_steps = 0;
    double last_auto_jump_s = -1e9;
    double corner_cooldown_until_s = -1e9;

    while (!stopped()) {
        if (now() >= deadline_) {
            return finish_ok("已达最长运行时长");
        }
        if (cfg_.max_steps > 0 && forward_steps_ >= cfg_.max_steps) {
            return finish_ok("已达最大前进步数上限");
        }

        Image frame = capture();
        if (frame.empty()) {
            return finish_err("截图失败或显示区域已改变");
        }

        if (cfg_.auto_jump && (now() - last_auto_jump_s) >= 0.55 &&
            JumpPromptDetector::is_visible(frame.view(), *ctx_.mapper)) {
            (void)joy_.tap_slot("jump_button", 0.04);
            last_auto_jump_s = now();
        }

        if (const auto nr = net_guard_.check_throttled(
                ctx_, frame.view(), &joy_, 2.0, /*require_visual_hint=*/true,
                /*unconditional_ocr_interval_s=*/8.0);
            !nr.ok_to_continue()) {
            return finish_err("网络断线重连失败");
        } else if (nr.recovered()) {
            prev_frame = {};
            unchanged = 0;
            lost = 0;
            stall_guard_.reset();
            continue;
        }

        // 画面冻结检测（仅连续完全无变化时触发，不误判慢走）
        if (!prev_frame.empty()) {
            if (!route_frame_changed(prev_frame.view(), frame.view())) {
                if (++unchanged >= kMaxUnchangedFrames) {
                    const auto nr = net_guard_.check_and_recover(
                        ctx_, frame.view(), &joy_, /*require_visual_hint=*/false);
                    if (!nr.ok_to_continue()) return finish_err("画面冻结且重连失败");
                    if (nr.recovered()) {
                        prev_frame = {};
                        unchanged = 0;
                        lost = 0;
                        stall_guard_.reset();
                        continue;
                    }
                    return finish_err("移动后无法确认画面更新，已停止推杆");
                }
                wait(0.12);
                continue;
            }
            unchanged = 0;
        }

        auto snap = observe_snapshot(frame.view());
        const auto& route = snap.route;

        // 状态 0：AlignStart —— 起步自动对齐白线朝正上方 (-PI/2)，采用 12 扇区罗盘一次对正任意角度
        if (!moved && live_runtime && !startup_aligned &&
            (route.status == RouteStatus::Lost || route.status == RouteStatus::End ||
             (route.status == RouteStatus::Follow && std::abs(snap.heading_err_deg) >= 38.0))) {
            state_ = WhiteLineNavState::AlignStart;
            startup_aligned = true;
            const int pref = hooks_ ? hooks_->preferred_turn_sign() : 0;
            const ImageView am = snap.fused_mask.empty() ? route.mask.view() : snap.fused_mask.view();
            const auto [best_deg, best_px] = find_dominant_arm_deg(am, route.feet, scale_, pref);
            if (best_px >= 12 && std::abs(best_deg) >= 25.0) {
                detail::emit_info(
                    ctx_,
                    cfg_.task_label + "：起步白线偏离正上方 " +
                        std::to_string(static_cast<int>(std::lround(best_deg))) +
                        "°，主动转镜对齐……");
                rotate_camera_to_vertical(best_deg);
                prev_frame = {};
                continue;
            }
        }

        // 起步首次跟线成功回调（例如采花起点先采一次 / 砍树确认持斧）
        if (!start_hook_done && route.status == RouteStatus::Follow && hooks_ != nullptr) {
            start_hook_done = true;
            joy_.release_all();
            const auto hr = hooks_->on_start_ready(frame, snap, joy_);
            stall_guard_.mark_non_cruise_event();
            if (hr.decision == HookDecision::Complete) return finish_ok(hr.reason);
            if (hr.decision == HookDecision::Abort) return finish_err(hr.reason);
            prev_frame = {};
        }

        // 每帧感知后前置业务钩子（砍树识别沙土站点 / 鱼塘识别鱼影或保水侧）
        if (hooks_ != nullptr &&
            (route.status == RouteStatus::Follow || route.status == RouteStatus::End)) {
            const auto hr = hooks_->on_frame_observed(frame, forward_steps_, snap, joy_);
            if (hr.decision == HookDecision::Complete) return finish_ok(hr.reason);
            if (hr.decision == HookDecision::Abort) return finish_err(hr.reason);
            if (hr.decision == HookDecision::PauseAndAct) {
                joy_.release_all();
                ++pause_actions_;
                const auto act_r = hooks_->on_pause_act(frame, heading_, joy_);
                stall_guard_.mark_non_cruise_event();
                if (act_r.decision == HookDecision::Complete) return finish_ok(act_r.reason);
                if (act_r.decision == HookDecision::Abort) return finish_err(act_r.reason);
                prev_frame = {};
                continue;
            }
        }

        // 状态 1：CruiseStraight / CornerTurn / CornerExit（正常跟线态）
        if (route.status == RouteStatus::Follow) {
            lost = 0;
            offtrack_steps = 0;
            guide_back_steps = 0;

            const bool in_corner_guard =
                ((post_turn_forward_steps > 0) || (now() < corner_cooldown_until_s)) &&
                snap.up_px >= 16;
            const int pref = hooks_ ? hooks_->preferred_turn_sign() : 0;
            const int side_arm_sign =
                (!in_corner_guard && snap.up_px < cfg_.up_straight_guard_px)
                    ? choose_corner_turn_sign(snap.left_px, snap.right_px,
                                              std::max(cfg_.corner_arm_min_px, snap.up_px * 2),
                                              pref)
                    : 0;
            const bool corner_candidate =
                !in_corner_guard &&
                (side_arm_sign != 0 ||
                 (std::abs(snap.heading_err_deg) <= 108.0 &&
                  (std::abs(snap.heading_err_deg) >= 52.0 ||
                   (route.bend && std::abs(snap.heading_err_deg) >= 40.0))));

            if (corner_candidate) {
                const int sign = (side_arm_sign != 0)
                                     ? side_arm_sign
                                     : ((snap.heading_err_deg >= 0.0) ? 1 : -1);
                const double turn_target_deg =
                    (side_arm_sign != 0) ? (static_cast<double>(side_arm_sign) * 90.0)
                                         : snap.heading_err_deg;
                const ImageView arm_mask = snap.fused_mask.empty() ? route.mask.view() : snap.fused_mask.view();
                const int turn_px =
                    (side_arm_sign != 0)
                        ? (side_arm_sign < 0 ? snap.left_px : snap.right_px)
                        : (!arm_mask.empty()
                               ? count_arm_pixels(arm_mask, route.feet, scale_, route.heading)
                               : 0);
                const bool forward_still_straight =
                    (side_arm_sign == 0 && snap.up_px >= cfg_.up_straight_guard_px &&
                     snap.up_px * 2 >= turn_px);
                const bool bounce_blocked =
                    (last_corner_turn_sign != 0 && sign == -last_corner_turn_sign &&
                     ((now() - last_corner_turn_s) < cfg_.opposite_bounce_lock_s ||
                      (forward_steps_ - last_corner_turn_step) < 2));

                if (!forward_still_straight && !bounce_blocked) {
                    if (sign == corner_confirm_sign) {
                        ++corner_confirm_frames;
                    } else {
                        corner_confirm_sign = sign;
                        corner_confirm_frames = 1;
                    }
                    if (corner_confirm_frames >= 2) {
                        state_ = WhiteLineNavState::CornerTurn;
                        corner_confirm_frames = 0;
                        corner_confirm_sign = 0;
                        joy_.release_all();
                        if (hooks_ != nullptr && moved) {
                            const auto hr = hooks_->on_corner_before_turn(frame, heading_, joy_);
                            if (hr.decision == HookDecision::Complete) return finish_ok(hr.reason);
                            if (hr.decision == HookDecision::Abort) return finish_err(hr.reason);
                        }
                        detail::emit_info(
                            ctx_,
                            cfg_.task_label + "：检测到拐弯（偏角 " +
                                std::to_string(static_cast<int>(std::lround(turn_target_deg))) +
                                "°，前臂=" + std::to_string(snap.up_px) +
                                " 弯臂=" + std::to_string(turn_px) + "），主动转镜对齐……");
                        rotate_camera_to_vertical(turn_target_deg);
                        last_corner_turn_sign = sign;
                        last_corner_turn_s = now();
                        last_corner_turn_step = forward_steps_;
                        post_turn_forward_steps = cfg_.post_turn_exit_steps;
                        corner_cooldown_until_s = now() + cfg_.corner_cooldown_s;
                        state_ = WhiteLineNavState::CornerExit;
                        prev_frame = {};
                        continue;
                    }
                    // 首次命中拐角候选时立即松杆刹停并复检，避免持续巡航直接冲过直角顶点脱线
                    joy_.release_all();
                    wait(0.06);
                    continue;
                } else {
                    corner_confirm_frames = 0;
                    corner_confirm_sign = 0;
                }
            } else {
                corner_confirm_frames = 0;
                corner_confirm_sign = 0;
            }

            // 滑动时间窗真受阻检验（仅在持续推进期间评估）
            if (moved) {
                double disp_px = -1.0;
                const auto sc = stall_guard_.update(frame.view(), now(), scale_, &disp_px);
                if (sc == StallCheckResult::NeedRecovery) {
                    state_ = WhiteLineNavState::Recover;
                    detail::emit_info(
                        ctx_,
                        cfg_.task_label + "：检测到疑似受阻（窗位移=" +
                            std::to_string(static_cast<int>(std::lround(std::max(0.0, disp_px)))) +
                            "px），尝试轻度脱困……");
                    joy_.release_all();
                    if (cfg_.auto_jump && JumpPromptDetector::is_visible(frame.view(), *ctx_.mapper)) {
                        (void)joy_.tap_slot("jump_button", 0.04);
                    }
                    const double nudge_ang = wrap_angle(kUpHeadingRad + 0.35);
                    (void)joy_.step_move(nudge_ang, 0.85, 0.24, /*release_after=*/true);
                    wait(0.10);
                    prev_frame = {};
                    continue;
                }
                if (sc == StallCheckResult::ConfirmedStalled) {
                    return finish_err("持续推杆后确认受阻（脱困无效）");
                }
            }

            state_ = (post_turn_forward_steps > 0)
                         ? WhiteLineNavState::CornerExit
                         : WhiteLineNavState::CruiseStraight;

            // 直道摇杆严格贴近正上方（±straight_steer_clamp_deg 居中微调），绝不被单帧噪点或身后来路带偏
            LineObservation step_route = route;
            if (corner_candidate || post_turn_forward_steps > 0) {
                step_route.bend = true;
            }
            const double angle_err_deg = rad_to_deg(wrap_angle(route.angle - kUpHeadingRad));
            if (post_turn_forward_steps > 0 || std::abs(snap.heading_err_deg) > 108.0 ||
                std::abs(angle_err_deg) > cfg_.straight_steer_clamp_deg) {
                const double clamped_deg =
                    (std::abs(angle_err_deg) > 108.0)
                        ? 0.0
                        : std::clamp(angle_err_deg, -cfg_.straight_steer_clamp_deg,
                                     cfg_.straight_steer_clamp_deg);
                step_route.angle = kUpHeadingRad + clamped_deg * (kPi / 180.0);
                step_route.heading = kUpHeadingRad;
            }

            // 接近拐角/尽头（前臂明显缩短 < 240px）或业务钩子请求慢步（如接近砍树站点）时自动切换为点步减速
            const bool approaching_corner =
                (snap.up_px < 240) || (hooks_ != nullptr && hooks_->request_gentle_step());
            if (approaching_corner) {
                step_route.bend = true;
            }

            prev_frame = frame.clone();
            if (!advance_step_or_cruise(step_route, /*force_step=*/approaching_corner)) {
                return finish_err("推杆执行失败或任务已中止");
            }
            moved = true;
            overshoot_back_steps = 0;
            if (post_turn_forward_steps > 0) {
                --post_turn_forward_steps;
                heading_ = kUpHeadingRad;
            } else if (std::abs(snap.heading_err_deg) <= 60.0) {
                heading_ = route.heading;
            } else {
                heading_ = kUpHeadingRad;
            }
            ++forward_steps_;

            if (hooks_ != nullptr) {
                const auto hr = hooks_->on_step_progress(forward_steps_, snap);
                if (hr.decision == HookDecision::Complete) return finish_ok(hr.reason);
                if (hr.decision == HookDecision::Abort) return finish_err(hr.reason);
                if (hr.decision == HookDecision::PauseAndAct) {
                    joy_.release_all();
                    wait(0.10);
                    Image stop_frame = capture();
                    if (!stop_frame.empty()) {
                        ++pause_actions_;
                        const auto act_r = hooks_->on_pause_act(stop_frame, heading_, joy_);
                        stall_guard_.mark_non_cruise_event();
                        if (act_r.decision == HookDecision::Complete) return finish_ok(act_r.reason);
                        if (act_r.decision == HookDecision::Abort) return finish_err(act_r.reason);
                    }
                    prev_frame = {};
                }
            }
            continue;
        }

        // 状态 2a：转后离角 / 拐角顶点歧义脱困（正上方仍有清晰直白线 up_px >= 30）
        if (snap.up_px >= 30 &&
            (route.status == RouteStatus::Ambiguous || post_turn_forward_steps > 0 ||
             (moved && route.status == RouteStatus::End))) {
            state_ = WhiteLineNavState::CornerExit;
            lost = 0;
            offtrack_steps = 0;
            guide_back_steps = 0;
            LineObservation esc = route;
            esc.status = RouteStatus::Follow;
            esc.angle = kUpHeadingRad;
            esc.heading = kUpHeadingRad;
            esc.bend = true;
            prev_frame = frame.clone();
            if (!advance_step_or_cruise(esc, /*force_step=*/true)) {
                return finish_err("离角迈步执行失败");
            }
            moved = true;
            if (post_turn_forward_steps > 0) --post_turn_forward_steps;
            heading_ = kUpHeadingRad;
            ++forward_steps_;
            continue;
        }

        // 状态 2b：前方到头或丢失时，检查 90° 左右垂直白线臂（消除 up_px 处于 [guard, dead_end] 的死区）
        const ImageView mask_view = snap.fused_mask.empty() ? route.mask.view() : snap.fused_mask.view();
        const bool side_arm_dominant =
            std::max(snap.left_px, snap.right_px) >= std::max(cfg_.corner_arm_min_px * 3, snap.up_px * 4);
        const bool corner_guard_clear =
            (post_turn_forward_steps == 0 && now() >= corner_cooldown_until_s) || (snap.up_px < 16);
        if (!mask_view.empty() && corner_guard_clear &&
            (snap.up_px < cfg_.up_straight_guard_px || side_arm_dominant)) {
            const int min_arm = std::max(cfg_.corner_arm_min_px, snap.up_px * 2);
            const int pref = hooks_ ? hooks_->preferred_turn_sign() : 0;
            const int turn_sign = choose_corner_turn_sign(snap.left_px, snap.right_px, min_arm, pref);
            const bool bounce_blocked =
                (turn_sign != 0 && last_corner_turn_sign != 0 &&
                 turn_sign == -last_corner_turn_sign &&
                 ((now() - last_corner_turn_s) < cfg_.opposite_bounce_lock_s ||
                  (forward_steps_ - last_corner_turn_step) < 2));
            const bool repeat_spot_blocked =
                (turn_sign != 0 && last_corner_turn_sign != 0 &&
                 (forward_steps_ - last_corner_turn_step) < 1 &&
                 (now() - last_corner_turn_s) < 2.2);
            if ((bounce_blocked || repeat_spot_blocked) && snap.up_px < 24) {
                // 刚完成转弯且尚未走出新一步时，严禁原地再甩 ±90°（反向乒乓或同向连转 360°）；
                // 优先在前半平面 [-75°, +75°] 寻找真正前向白线补齐残余角度，找不到则落入下方回踩/吸线脱困。
                const auto [fwd_deg, fwd_px] =
                    find_forward_cone_arm_deg(mask_view, route.feet, scale_, 75.0, last_corner_turn_sign);
                if (fwd_px >= 24 && std::abs(fwd_deg) >= 15.0) {
                    detail::emit_info(
                        ctx_,
                        cfg_.task_label + "：防原地连转保护，补齐前半平面白线偏角 " +
                            std::to_string(static_cast<int>(std::lround(fwd_deg))) + "°");
                    rotate_camera_to_vertical(fwd_deg);
                    prev_frame = {};
                    continue;
                }
            }
            if (turn_sign != 0 && !bounce_blocked && !repeat_spot_blocked) {
                state_ = WhiteLineNavState::CornerTurn;
                joy_.release_all();
                if (hooks_ != nullptr && moved) {
                    const auto hr = hooks_->on_corner_before_turn(frame, heading_, joy_);
                    if (hr.decision == HookDecision::Complete) return finish_ok(hr.reason);
                    if (hr.decision == HookDecision::Abort) return finish_err(hr.reason);
                }
                const double turn_deg = static_cast<double>(turn_sign) * 90.0;
                detail::emit_info(
                    ctx_,
                    cfg_.task_label + "：前方直角拐弯（前臂=" + std::to_string(snap.up_px) +
                        " 左臂=" + std::to_string(snap.left_px) +
                        " 右臂=" + std::to_string(snap.right_px) + "），主动转镜 " +
                        (turn_sign < 0 ? "左转 90°" : "右转 90°"));
                rotate_camera_to_vertical(turn_deg);
                last_corner_turn_sign = turn_sign;
                last_corner_turn_s = now();
                last_corner_turn_step = forward_steps_;
                post_turn_forward_steps = cfg_.post_turn_exit_steps;
                corner_cooldown_until_s = now() + cfg_.corner_cooldown_s;
                lost = 0;
                state_ = WhiteLineNavState::CornerExit;
                prev_frame = {};
                continue;
            }
        }

        // 状态 3：Recover —— 起步吸线 / 脱线拉回
        const bool allow_startup_reacquire = (!moved && live_runtime);
        if ((moved || allow_startup_reacquire) && !mask_view.empty() &&
            offtrack_steps < kMaxOfftrackReacquireSteps) {
            const int pref = hooks_ ? hooks_->preferred_turn_sign() : 0;
            if (const auto re = check_offtrack_reacquire(
                    mask_view, route.feet, scale_, heading_, pref, ctx_.mapper);
                re.has_value() && re->found &&
                (allow_startup_reacquire || !re->at_dead_end) &&
                (allow_startup_reacquire || std::abs(wrap_angle(re->angle - heading_)) <= 2.35)) {
                state_ = WhiteLineNavState::Recover;
                ++offtrack_steps;
                lost = 0;
                stall_guard_.mark_non_cruise_event();
                prev_frame = frame.clone();
                if (stopped() || !joy_.step_move(re->angle, 0.78, 0.22, /*release_after=*/true)) {
                    return finish_err("脱线拉回推杆失败");
                }
                wait(0.08);
                continue;
            }
        }

        if ((moved || allow_startup_reacquire) && !mask_view.empty() &&
            guide_back_steps < kMaxGuideBackSteps) {
            if (const auto gb = guide_back_to_line(
                    frame.view(), *ctx_.mapper, route, heading_, "white_line", {},
                    -1, 420, 960, mask_view);
                gb.has_value() && gb->found &&
                (allow_startup_reacquire || std::abs(wrap_angle(gb->angle - heading_)) <= 2.35)) {
                state_ = WhiteLineNavState::Recover;
                ++guide_back_steps;
                lost = 0;
                stall_guard_.mark_non_cruise_event();
                prev_frame = frame.clone();
                if (!advance_step_or_cruise(gb->synthetic, /*force_step=*/true)) {
                    return finish_err("回线引导推杆失败");
                }
                wait(0.08);
                continue;
            }
        }

        // 状态 3b：冲过拐角顶点回退（仅当纯丢线且正前/左右均无线、但身后/下方仍有白线时，轻退回踩白线）
        if (moved && live_runtime && route.status == RouteStatus::Lost &&
            snap.up_px < 12 && snap.left_px < 12 && snap.right_px < 12 &&
            overshoot_back_steps < 5 && !mask_view.empty()) {
            const int pref = hooks_ ? hooks_->preferred_turn_sign() : 0;
            const auto re_any = check_offtrack_reacquire(
                mask_view, route.feet, scale_, heading_, pref, ctx_.mapper);
            const bool line_behind = (snap.down_px >= 12) || (re_any.has_value() && re_any->found);
            if (line_behind) {
                state_ = WhiteLineNavState::Recover;
                ++overshoot_back_steps;
                lost = 0;
                stall_guard_.mark_non_cruise_event();
                joy_.release_all();
                const double back_ang =
                    (re_any.has_value() && re_any->found) ? re_any->angle : wrap_angle(kUpHeadingRad + kPi);
                detail::emit_info(
                    ctx_,
                    cfg_.task_label + "：疑似冲过拐角顶点，回退半步重踩白线（第 " +
                        std::to_string(overshoot_back_steps) + "/5 次）");
                prev_frame = frame.clone();
                if (stopped() || !joy_.step_move(back_ang, 0.85, 0.34, /*release_after=*/true)) {
                    return finish_err("回退重踩白线推杆失败");
                }
                wait(0.10);
                continue;
            }
        }

        // 状态 4：连续丢失去抖（至少 3 帧）
        if (++lost < 3) {
            joy_.release_all();
            wait(0.14);
            continue;
        }

        // 起点若正好背对白线（前无后有），自动 180° 掉头
        if (!moved && live_runtime && !startup_flipped_180 && snap.down_px >= 24 &&
            snap.up_px < cfg_.dead_end_up_max_px) {
            startup_flipped_180 = true;
            detail::emit_info(ctx_, cfg_.task_label + "：起点朝向死路，已自动掉头 180° 对齐身后白线");
            rotate_camera_180();
            lost = 0;
            offtrack_steps = 0;
            guide_back_steps = 0;
            corner_cooldown_until_s = now() + cfg_.corner_cooldown_s;
            prev_frame = {};
            continue;
        }

        if (!moved && !mask_view.empty() && snap.up_px >= cfg_.dead_end_up_max_px) {
            // 起步对齐后正前方已检测到清晰白线（如靠近尽头折返起步），直接起步前移接入跟线态
            lost = 0;
            LineObservation fwd = route;
            fwd.status = RouteStatus::Follow;
            fwd.angle = kUpHeadingRad;
            fwd.heading = kUpHeadingRad;
            fwd.bend = true;
            prev_frame = frame.clone();
            if (!advance_step_or_cruise(fwd, /*force_step=*/true)) {
                return finish_err("起步前向接入白线推杆失败");
            }
            moved = true;
            heading_ = kUpHeadingRad;
            ++forward_steps_;
            continue;
        }

        if (!moved) {
            return finish_err(route.status == RouteStatus::Ambiguous
                                  ? "起步处白线存在分叉歧义，请微调站位后重试"
                                  : "起步未检测到脚下白线，请站在白线起点或白线上后重试");
        }

        // 状态 5：DeadEnd —— 三向硬核验真尽头（严禁正前或侧向仍有白线臂时误报完成）
        if (!mask_view.empty() && snap.up_px >= cfg_.dead_end_up_max_px) {
            lost = 0;
            LineObservation fwd = route;
            fwd.status = RouteStatus::Follow;
            fwd.angle = kUpHeadingRad;
            fwd.heading = kUpHeadingRad;
            fwd.bend = true;
            prev_frame = frame.clone();
            if (!advance_step_or_cruise(fwd, /*force_step=*/true)) {
                return finish_err("前向续走推杆失败");
            }
            heading_ = kUpHeadingRad;
            ++forward_steps_;
            continue;
        }
        if (!mask_view.empty() && (snap.up_px < cfg_.up_straight_guard_px || side_arm_dominant)) {
            const int min_arm = std::max(cfg_.corner_arm_min_px, snap.up_px * 2);
            const int pref = hooks_ ? hooks_->preferred_turn_sign() : 0;
            const int turn_sign = choose_corner_turn_sign(snap.left_px, snap.right_px, min_arm, pref);
            if (turn_sign != 0) {
                state_ = WhiteLineNavState::CornerTurn;
                joy_.release_all();
                detail::emit_info(
                    ctx_,
                    cfg_.task_label + "：前向终止但检测到侧向白线臂（前臂=" +
                        std::to_string(snap.up_px) + " 左臂=" + std::to_string(snap.left_px) +
                        " 右臂=" + std::to_string(snap.right_px) + "），主动转镜 " +
                        (turn_sign < 0 ? "左转 90°" : "右转 90°"));
                rotate_camera_to_vertical(static_cast<double>(turn_sign) * 90.0);
                last_corner_turn_sign = turn_sign;
                last_corner_turn_s = now();
                post_turn_forward_steps = cfg_.post_turn_exit_steps;
                corner_cooldown_until_s = now() + cfg_.corner_cooldown_s;
                lost = 0;
                state_ = WhiteLineNavState::CornerExit;
                prev_frame = {};
                continue;
            }
            const auto [side_deg, side_px] =
                find_side_compass_arm_deg(mask_view, route.feet, scale_, pref);
            if (side_px >= std::max(cfg_.corner_arm_min_px * 2, 48) && std::abs(side_deg) >= 25.0) {
                const int s_sign = (side_deg >= 0.0) ? 1 : -1;
                state_ = WhiteLineNavState::CornerTurn;
                joy_.release_all();
                detail::emit_info(
                    ctx_,
                    cfg_.task_label + "：宽角罗盘检测到斜向拐角白线（偏角 " +
                        std::to_string(static_cast<int>(std::lround(side_deg))) +
                        "°，臂长=" + std::to_string(side_px) + "），主动转镜对齐……");
                rotate_camera_to_vertical(side_deg);
                last_corner_turn_sign = s_sign;
                last_corner_turn_s = now();
                post_turn_forward_steps = cfg_.post_turn_exit_steps;
                corner_cooldown_until_s = now() + cfg_.corner_cooldown_s;
                lost = 0;
                state_ = WhiteLineNavState::CornerExit;
                prev_frame = {};
                continue;
            }
        }

        joy_.release_all();
        if (route.status != RouteStatus::End) {
            return finish_err("巡线途中连续丢线（已前进 " + std::to_string(forward_steps_) +
                              " 步，状态=" + std::to_string(static_cast<int>(route.status)) +
                              "，前臂=" + std::to_string(snap.up_px) +
                              " 左臂=" + std::to_string(snap.left_px) +
                              " 右臂=" + std::to_string(snap.right_px) +
                              "），已停止以避免误判完成");
        }

        state_ = WhiteLineNavState::DeadEnd;
        if (hooks_ != nullptr) {
            const auto hr = hooks_->on_dead_end(uturns_, frame, heading_, joy_);
            if (hr.decision == HookDecision::Complete) return finish_ok(hr.reason);
            if (hr.decision == HookDecision::Abort) return finish_err(hr.reason);
        }

        if (cfg_.dead_end_mode == "stop" || (cfg_.dead_end_mode == "uturn" && uturn_done)) {
            return finish_ok("已到达白线尽头");
        }

        uturn_done = true;
        detail::emit_info(ctx_, cfg_.task_label + "：到达白线尽头，执行 180° 水平转镜掉头继续……");
        rotate_camera_180();
        lost = 0;
        offtrack_steps = 0;
        guide_back_steps = 0;
        corner_cooldown_until_s = now() + cfg_.corner_cooldown_s;
        prev_frame = {};
    }

    return finish_err("任务已外部停止或超时");
}

} // namespace petit::nav
