#include "white_line_internal.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <deque>
#include <vector>

#include "petit/common/vision/color.hpp"
#include "petit/common/vision/mask_ops.hpp"
#include "petit/common/vision/motion_observability.hpp"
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

void erase_water_inplace(Image& mask, const ImageView& water_mask) {
    if (mask.empty() || water_mask.empty() || mask.channels() != 1 || water_mask.channels() != 1) {
        return;
    }
    if (mask.width() == water_mask.width() && mask.height() == water_mask.height()) {
        (void)common::mask_subtract_inplace(mask, water_mask);
        return;
    }
    const Image scaled = resize(water_mask, mask.width(), mask.height(), InterpMode::Nearest);
    (void)common::mask_subtract_inplace(mask, scaled.view());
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
            const double l = common::luma_rec601(b, g, r);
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
            luma[idx] = static_cast<float>(common::luma_rec601(b, g, r));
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

    const int base_px = common::mask_count_nonzero(base.view());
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
        const int soil_nz = common::mask_count_nonzero(neural_soil_mask);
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
        (void)common::mask_or_inplace(base, gated.view());
        erase_water_inplace(base, water_mask);
        return base;
    }
    // 极端光照导致神经白线几乎零响应时，直接回退光照不变脊线骨架
    if (!base.empty()) {
        (void)common::mask_or_inplace(ridge, base.view());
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
                    std::clamp(static_cast<int>(common::luma_rec601(p[0], p[1], p[2])), 0, 255));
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
    anchor_bgr_ = {};
    anchor_luma_ = {};
    anchor_time_s_ = 0.0;
    stalled_since_s_ = 0.0;
    has_anchor_ = false;
    in_stall_ = false;
    last_window_completed_ = false;
    last_window_progressed_ = false;
    recovery_attempts_ = 0;
}

StallCheckResult SlidingWindowStallGuard::update(const ImageView& bgr_frame,
                                                 double now_s,
                                                 double scale,
                                                 double* out_disp_px) {
    last_window_completed_ = false;
    last_window_progressed_ = false;
    if (out_disp_px != nullptr) *out_disp_px = -1.0;
    if (bgr_frame.empty()) return StallCheckResult::Ok;
    if (!has_anchor_ || anchor_bgr_.empty() ||
        anchor_bgr_.width() != bgr_frame.width() || anchor_bgr_.height() != bgr_frame.height() ||
        anchor_bgr_.channels() != bgr_frame.channels()) {
        anchor_bgr_ = Image::from_view(bgr_frame);
        anchor_luma_ = normalize_luma_for_motion(bgr_frame);
        anchor_time_s_ = now_s;
        has_anchor_ = true;
        in_stall_ = false;
        return StallCheckResult::Ok;
    }

    const double elapsed_s = now_s - anchor_time_s_;
    if (elapsed_s < cfg_.min_window_s) {
        return StallCheckResult::Ok;
    }

    last_window_completed_ = true;

    // 统一三态运动可观测证据引擎：
    // - 在原始 BGR 上评估（彻底规避 P5-P95 归一化将纯雪微噪放大 10x，也不再使用裸 MAD 误杀纯雪/纯地砖）；
    // - 禁用长滑窗内的 stale_max_abs_diff 短路（长滑窗中静态高纹理同帧即真实静止，纯白无纹理同帧仍由可观测性落入 Unobservable）。
    common::MotionObservabilityConfig mcfg{};
    mcfg.preset = common::MotionMaskPreset::ThirdPersonWorld;
    mcfg.enable_far_band = true;
    mcfg.stale_max_abs_diff = 0.0f;
    const common::MotionEvidence me =
        common::evaluate_motion_evidence(anchor_bgr_.view(), bgr_frame, {}, mcfg);

    if (me.verdict == common::MotionVerdict::Unobservable) {
        // 纯白/冷蓝雪地、仅含 1D 白线的无 2D 纹理场景或无远景严格周期地砖：
        // 冻结锚帧等待边界/地标滚入视野，绝不误判卡死或触发假脱困！
        if (out_disp_px != nullptr) *out_disp_px = -1.0;
        in_stall_ = false;
        return StallCheckResult::Ok;
    }

    Image cur_luma = normalize_luma_for_motion(bgr_frame);
    const double eff_scale = std::max(0.25, scale);
    double disp_720 = 0.0;
    if (me.verdict == common::MotionVerdict::ConfirmedMoving) {
        const auto vo = VisualOdometry2D{}.estimate(anchor_luma_.view(), cur_luma.view());
        const double vo_disp =
            (vo.valid && !vo.match_failed && vo.inlier_cells >= std::max(1, vo.required_inlier_cells))
                ? (std::hypot(vo.dx_px, vo.dy_px) / eff_scale)
                : 0.0;
        const double zncc_disp = std::hypot(me.zncc_dx_720, me.zncc_dy_720) / eff_scale;
        disp_720 = std::max({cfg_.min_disp_px_720, vo_disp, zncc_disp});
    } else {
        // ConfirmedStationary：高通重叠窗 ZNCC 已正向锁定原点且无远景反证。
        disp_720 = std::hypot(me.zncc_dx_720, me.zncc_dy_720) / eff_scale;
    }
    if (out_disp_px != nullptr) *out_disp_px = disp_720;

    if (me.verdict == common::MotionVerdict::ConfirmedMoving || disp_720 >= cfg_.min_disp_px_720) {
        // 确认真实前进，刷新滑动窗并清零脱困计数
        anchor_bgr_ = Image::from_view(bgr_frame);
        anchor_luma_ = std::move(cur_luma);
        anchor_time_s_ = now_s;
        in_stall_ = false;
        last_window_progressed_ = true;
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
            anchor_bgr_ = Image::from_view(bgr_frame);
            anchor_luma_ = std::move(cur_luma);
            anchor_time_s_ = now_s;
            in_stall_ = false;
            return StallCheckResult::NeedRecovery;
        }
        return StallCheckResult::ConfirmedStalled;
    }
    return StallCheckResult::Ok;
}

WhiteLineGeometryMetrics analyze_white_line_geometry(const ImageView& line_mask,
                                                     Point feet,
                                                     double scale) noexcept {
    WhiteLineGeometryMetrics out{};
    if (line_mask.empty() || line_mask.channels() != 1 || !std::isfinite(scale) || scale <= 0.1) {
        return out;
    }
    const int w = line_mask.width();
    const int h = line_mask.height();
    const double inv_scale = 1.0 / scale;
    const double inv_area = inv_scale * inv_scale;
    const double max_leg_run_w = 96.0 * scale;
    const double leg_band_x = 210.0 * scale;
    const double branch_max_dy = 95.0 * scale;
    const double branch_inner_off = 20.0 * scale;
    const double branch_min_span = 55.0 * scale;

    int nonzero_px = 0;
    std::vector<std::pair<int, double>> row_pts;
    row_pts.reserve(static_cast<std::size_t>(h));
    std::vector<int> left_branch_ys;
    std::vector<int> right_branch_ys;

    for (int y = 0; y < h; ++y) {
        const std::uint8_t* row = line_mask.row(y);
        const bool in_branch_y = (std::abs(static_cast<double>(y - feet.y)) <= branch_max_dy);
        int x = 0;
        while (x < w) {
            if (row[x] == 0) {
                ++x;
                continue;
            }
            const int rx0 = x;
            while (x < w && row[x] != 0) {
                ++x;
            }
            const int rx1 = x - 1;
            const int run_w = rx1 - rx0 + 1;
            nonzero_px += run_w;

            if (static_cast<double>(run_w) <= max_leg_run_w) {
                const double cx = 0.5 * static_cast<double>(rx0 + rx1);
                if (std::abs(cx - static_cast<double>(feet.x)) <= leg_band_x) {
                    row_pts.emplace_back(y, cx);
                }
            }
            if (in_branch_y) {
                const double left_end = std::min<double>(rx1, static_cast<double>(feet.x) - branch_inner_off);
                if (left_end - static_cast<double>(rx0) + 1.0 >= branch_min_span) {
                    left_branch_ys.push_back(y);
                }
                const double right_start = std::max<double>(rx0, static_cast<double>(feet.x) + branch_inner_off);
                if (static_cast<double>(rx1) - right_start + 1.0 >= branch_min_span) {
                    right_branch_ys.push_back(y);
                }
            }
        }
    }

    out.line_px_720 = static_cast<int>(std::lround(static_cast<double>(nonzero_px) * inv_area));

    // 竖直主腿 RANSAC 拟合：斜率严格限制 |dx/dy| <= 0.40（约 22°），使 35° 斜线自然落入短桩 (leg_rows < 60)
    // 从而触发任意角偏航回正；同时脚下 ±100px 本腿获得 +1000 加权防平行路抢锁，并兼容 70..170px 偏离起步。
    const double inlier_tol = 7.0 * scale;
    const double near_px = 100.0 * scale;
    const double max_foot_off = 185.0 * scale;
    const double dist_div = 20.0 * scale;
    const std::size_t n = row_pts.size();
    if (n >= 14u) {
        const std::size_t step = std::max<std::size_t>(1u, n / 40u);
        bool has_best = false;
        double best_a = 0.0;
        double best_b = 0.0;
        double best_score = -1e18;
        int best_rows_720 = 0;

        for (std::size_t i = 0; i < n; i += step) {
            const double y1 = static_cast<double>(row_pts[i].first);
            const double x1 = row_pts[i].second;
            for (std::size_t j = i + 1; j < n; j += step) {
                const double y2 = static_cast<double>(row_pts[j].first);
                const double dy = y2 - y1;
                if (std::abs(dy) < 12.0 * scale) continue;
                const double b = (row_pts[j].second - x1) / dy;
                if (std::abs(b) > 0.40) continue;
                const double a = x1 + b * (static_cast<double>(feet.y) - y1);
                const double foot_dist = std::abs(a - static_cast<double>(feet.x));
                if (foot_dist > max_foot_off) continue;

                int uniq_rows = 0;
                int last_y = -1;
                for (const auto& pt : row_pts) {
                    if (pt.first == last_y) continue;
                    const double pred_x = a + b * (static_cast<double>(pt.first - feet.y));
                    if (std::abs(pt.second - pred_x) <= inlier_tol) {
                        ++uniq_rows;
                        last_y = pt.first;
                    }
                }
                const int rows_720 = static_cast<int>(std::lround(static_cast<double>(uniq_rows) * inv_scale));
                if (rows_720 < 14) continue;
                const double score = static_cast<double>(rows_720) - (foot_dist / dist_div) +
                                     (foot_dist <= near_px ? 1000.0 : 0.0);
                if (!has_best || score > best_score) {
                    has_best = true;
                    best_a = a;
                    best_b = b;
                    best_score = score;
                    best_rows_720 = rows_720;
                }
            }
        }

        if (has_best) {
            out.leg_rows_720 = best_rows_720;
            out.rail_x_720 = best_a * inv_scale;
            out.lateral_offset_720 = (best_a - static_cast<double>(feet.x)) * inv_scale;
            int min_y = h;
            int max_y = -1;
            double sum_y = 0.0;
            double sum_x = 0.0;
            int inlier_n = 0;
            for (const auto& pt : row_pts) {
                const double pred_x = best_a + best_b * (static_cast<double>(pt.first - feet.y));
                if (std::abs(pt.second - pred_x) <= inlier_tol) {
                    min_y = std::min(min_y, pt.first);
                    max_y = std::max(max_y, pt.first);
                    sum_y += static_cast<double>(pt.first);
                    sum_x += pt.second;
                    ++inlier_n;
                }
            }
            if (min_y <= max_y) {
                out.ahead_px_720 = std::max(0.0, static_cast<double>(feet.y - min_y) * inv_scale);
                out.behind_px_720 = std::max(0.0, static_cast<double>(max_y - feet.y) * inv_scale);
                // 对所有内点执行最小二乘精修斜率 dx/dy，消除 2 点 RANSAC 量化误差，输出与横向偏移解耦的纯视角偏角。
                const double y_span_720 = static_cast<double>(max_y - min_y) * inv_scale;
                if (inlier_n >= 14 && y_span_720 >= 40.0) {
                    const double mean_y = sum_y / static_cast<double>(inlier_n);
                    const double mean_x = sum_x / static_cast<double>(inlier_n);
                    double s_yy = 0.0;
                    double s_yx = 0.0;
                    for (const auto& pt : row_pts) {
                        const double pred_x = best_a + best_b * (static_cast<double>(pt.first - feet.y));
                        if (std::abs(pt.second - pred_x) <= inlier_tol) {
                            const double dy = static_cast<double>(pt.first) - mean_y;
                            const double dx = pt.second - mean_x;
                            s_yy += dy * dy;
                            s_yx += dy * dx;
                        }
                    }
                    if (s_yy > 1e-6) {
                        const double fit_b = std::clamp(s_yx / s_yy, -0.55, 0.55);
                        out.has_rail_angle = true;
                        out.rail_heading_err_deg = -std::atan(fit_b) * (180.0 / kPi);
                    }
                }
            }
        }
    }

    auto pick_branch = [&](const std::vector<int>& ys, int side) {
        if (ys.size() < 2u) return;
        const int gap_px = std::max(4, static_cast<int>(std::lround(12.0 * scale)));
        std::size_t start = 0;
        while (start < ys.size()) {
            std::size_t end = start + 1;
            while (end < ys.size() && (ys[end] - ys[end - 1]) <= gap_px) {
                ++end;
            }
            const std::size_t cnt = end - start;
            if (cnt >= 2u) {
                double sum_y = 0.0;
                for (std::size_t k = start; k < end; ++k) sum_y += static_cast<double>(ys[k]);
                const double dy_720 = ((sum_y / static_cast<double>(cnt)) - static_cast<double>(feet.y)) * inv_scale;
                if (std::abs(dy_720) <= 95.0 &&
                    (!out.has_near_branch || std::abs(dy_720) < std::abs(out.near_branch_dy_720))) {
                    out.has_near_branch = true;
                    out.near_branch_side = side;
                    out.near_branch_dy_720 = dy_720;
                }
            }
            start = end;
        }
    };
    pick_branch(left_branch_ys, -1);
    pick_branch(right_branch_ys, +1);
    return out;
}

void populate_white_line_snapshot_arms(WhiteLineSnapshot& snap, double scale) {
    const ImageView pm = snap.fused_mask.empty() ? snap.route.mask.view() : snap.fused_mask.view();
    if (!pm.empty()) {
        snap.up_px = count_arm_pixels(pm, snap.route.feet, scale, kUpHeadingRad);
        snap.left_px = count_arm_pixels(pm, snap.route.feet, scale, wrap_angle(kUpHeadingRad - kPi * 0.5));
        snap.right_px = count_arm_pixels(pm, snap.route.feet, scale, wrap_angle(kUpHeadingRad + kPi * 0.5));
        snap.down_px = count_arm_pixels(pm, snap.route.feet, scale, wrap_angle(kUpHeadingRad + kPi));
        const WhiteLineGeometryMetrics geom = analyze_white_line_geometry(pm, snap.route.feet, scale);
        snap.line_px = geom.line_px_720;
        snap.leg_rows = geom.leg_rows_720;
        snap.ahead_px_720 = geom.ahead_px_720;
        snap.behind_px_720 = geom.behind_px_720;
        snap.rail_x_720 = geom.rail_x_720;
        snap.lateral_offset_720 = geom.lateral_offset_720;
        snap.has_rail_angle = geom.has_rail_angle;
        snap.rail_heading_err_deg = geom.rail_heading_err_deg;
        snap.has_near_branch = geom.has_near_branch;
        snap.near_branch_side = geom.near_branch_side;
        snap.near_branch_dy_720 = geom.near_branch_dy_720;
        if (snap.route.line_px <= 0) snap.route.line_px = geom.line_px_720;
        if (snap.route.leg_rows <= 0) snap.route.leg_rows = geom.leg_rows_720;
    }
    snap.heading_err_deg = rad_to_deg(wrap_angle(snap.route.heading - kUpHeadingRad));
}

} // namespace petit::nav
