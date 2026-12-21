#include "white_line_internal.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <vector>

#include "petit/nav/pose_estimator.hpp"

namespace petit::nav {

namespace wl_detail {
int count_arm_pixels(const ImageView& mask,
                     const Point& feet,
                     double scale,
                     double dir_rad,
                     double min_dist_720,
                     double max_dist_720,
                     double half_cone_rad) {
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

int choose_corner_turn_sign(int left_px, int right_px, int min_arm_px, int preferred_sign) {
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

} // namespace wl_detail

using namespace wl_detail;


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


} // namespace petit::nav
