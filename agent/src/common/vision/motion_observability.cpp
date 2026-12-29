#include "petit/common/vision/motion_observability.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>

#include "petit/common/vision/color.hpp"

namespace petit::common {

namespace {

constexpr int kWorkW = 320;
constexpr int kWorkH = 180;
constexpr int kWorkPixels = kWorkW * kWorkH;
constexpr int kBucketCols = 8;
constexpr int kBucketRows = 6;
constexpr int kNumBuckets = kBucketCols * kBucketRows;
constexpr int kBucketMinSamples = 6;

// 线程局部定长缓冲区，保证单帧评测热路径全程零堆分配。
struct MotionWorkspace {
    std::array<float, kWorkPixels> ga{};
    std::array<float, kWorkPixels> gb{};
    std::array<float, kWorkPixels> blur_tmp{};
    std::array<float, kWorkPixels> ha{};
    std::array<float, kWorkPixels> hb{};
    std::array<std::uint8_t, kWorkPixels> mask_main{};
    std::array<std::uint8_t, kWorkPixels> mask_far{};
    std::array<std::uint8_t, kWorkPixels> cursor_raw{};
    std::array<std::uint8_t, kWorkPixels> cursor_dil{};
    std::array<float, kWorkPixels> global_ratios{};
    // 桶内中位数直方图分箱（[0, 2.55] 按 0.01 步进分 256 桶，零排序零分配且误差 <= 0.005）。
    std::array<std::array<std::uint16_t, 256>, kNumBuckets> bucket_hist{};
    std::array<int, kNumBuckets> bucket_cnt{};
};

MotionWorkspace& workspace() noexcept {
    thread_local MotionWorkspace ws{};
    return ws;
}

inline float sample_luma_f(const std::uint8_t* p, int ch) noexcept {
    if (ch == 1) {
        return static_cast<float>(p[0]);
    }
    return static_cast<float>((29u * p[0] + 150u * p[1] + 77u * p[2] + 128u) >> 8);
}

// 区域均值降采样至 320x180 浮点灰度（4x4 / 2x2 快路径抑制压缩噪点，任意分辨率自动适配）。
void downsample_area_gray_320x180(const ImageView& src, std::array<float, kWorkPixels>& dst) noexcept {
    const int fw = src.width();
    const int fh = src.height();
    const int ch = src.channels();
    if (fw == kWorkW * 4 && fh == kWorkH * 4) {
        for (int gy = 0; gy < kWorkH; ++gy) {
            const int sy0 = gy * 4;
            const std::uint8_t* r0 = src.row(sy0 + 0);
            const std::uint8_t* r1 = src.row(sy0 + 1);
            const std::uint8_t* r2 = src.row(sy0 + 2);
            const std::uint8_t* r3 = src.row(sy0 + 3);
            float* out = dst.data() + gy * kWorkW;
            for (int gx = 0; gx < kWorkW; ++gx) {
                const int sx0 = gx * 4 * ch;
                float sum = 0.0f;
                for (int k = 0; k < 4; ++k) {
                    const int off = sx0 + k * ch;
                    sum += sample_luma_f(r0 + off, ch) + sample_luma_f(r1 + off, ch) +
                           sample_luma_f(r2 + off, ch) + sample_luma_f(r3 + off, ch);
                }
                out[gx] = sum * (1.0f / 16.0f);
            }
        }
        return;
    }
    if (fw == kWorkW * 2 && fh == kWorkH * 2) {
        for (int gy = 0; gy < kWorkH; ++gy) {
            const int sy0 = gy * 2;
            const std::uint8_t* r0 = src.row(sy0 + 0);
            const std::uint8_t* r1 = src.row(sy0 + 1);
            float* out = dst.data() + gy * kWorkW;
            for (int gx = 0; gx < kWorkW; ++gx) {
                const int off0 = (gx * 2) * ch;
                const int off1 = off0 + ch;
                out[gx] = 0.25f * (sample_luma_f(r0 + off0, ch) + sample_luma_f(r0 + off1, ch) +
                                   sample_luma_f(r1 + off0, ch) + sample_luma_f(r1 + off1, ch));
            }
        }
        return;
    }
    if (fw == kWorkW && fh == kWorkH) {
        for (int gy = 0; gy < kWorkH; ++gy) {
            const std::uint8_t* row = src.row(gy);
            float* out = dst.data() + gy * kWorkW;
            for (int gx = 0; gx < kWorkW; ++gx) {
                out[gx] = sample_luma_f(row + gx * ch, ch);
            }
        }
        return;
    }

    // 通用任意分辨率 2x2 盒采样。
    for (int gy = 0; gy < kWorkH; ++gy) {
        const int sy0 = std::clamp((gy * 4 + 1) * fh / (kWorkH * 4), 0, fh - 1);
        const int sy1 = std::clamp((gy * 4 + 3) * fh / (kWorkH * 4), 0, fh - 1);
        const std::uint8_t* r0 = src.row(sy0);
        const std::uint8_t* r1 = src.row(sy1);
        float* out = dst.data() + gy * kWorkW;
        for (int gx = 0; gx < kWorkW; ++gx) {
            const int sx0 = std::clamp((gx * 4 + 1) * fw / (kWorkW * 4), 0, fw - 1) * ch;
            const int sx1 = std::clamp((gx * 4 + 3) * fw / (kWorkW * 4), 0, fw - 1) * ch;
            out[gx] = 0.25f * (sample_luma_f(r0 + sx0, ch) + sample_luma_f(r0 + sx1, ch) +
                               sample_luma_f(r1 + sx0, ch) + sample_luma_f(r1 + sx1, ch));
        }
    }
}

inline bool is_blueprint_cursor_bgr(const std::uint8_t* p) noexcept {
    std::uint8_t h = 0, s = 0, v = 0;
    bgr_to_hsv_pixel(p[0], p[1], p[2], h, s, v);
    const bool green_preview = (h >= 38 && h <= 85 && s >= 95 && v >= 192);
    const bool red_blocked = ((h <= 8 || h >= 170) && s >= 135 && v >= 165);
    return green_preview || red_blocked;
}

void build_blueprint_cursor_mask(const ImageView& a,
                                 const ImageView& b,
                                 std::array<std::uint8_t, kWorkPixels>& raw,
                                 std::array<std::uint8_t, kWorkPixels>& dil) noexcept {
    raw.fill(0u);
    dil.fill(0u);
    if (a.channels() < 3 || b.channels() < 3) {
        return;
    }
    const int aw = a.width(), ah = a.height(), ach = a.channels();
    const int bw = b.width(), bh = b.height(), bch = b.channels();
    for (int gy = 0; gy < kWorkH; ++gy) {
        const int ay = std::clamp((gy * 2 + 1) * ah / (kWorkH * 2), 0, ah - 1);
        const int by = std::clamp((gy * 2 + 1) * bh / (kWorkH * 2), 0, bh - 1);
        const std::uint8_t* ar = a.row(ay);
        const std::uint8_t* br = b.row(by);
        const int base = gy * kWorkW;
        for (int gx = 0; gx < kWorkW; ++gx) {
            const int ax = std::clamp((gx * 2 + 1) * aw / (kWorkW * 2), 0, aw - 1);
            const int bx = std::clamp((gx * 2 + 1) * bw / (kWorkW * 2), 0, bw - 1);
            if (is_blueprint_cursor_bgr(ar + ax * ach) || is_blueprint_cursor_bgr(br + bx * bch)) {
                raw[static_cast<std::size_t>(base + gx)] = 1u;
            }
        }
    }
    // 5x5 (±2px @ 320x180 ≈ ±8px @ 720p) 膨胀，彻底隔绝绿/红预览框描边光晕。
    for (int gy = 0; gy < kWorkH; ++gy) {
        const int y0 = std::max(0, gy - 2);
        const int y1 = std::min(kWorkH - 1, gy + 2);
        const int base = gy * kWorkW;
        for (int gx = 0; gx < kWorkW; ++gx) {
            const int x0 = std::max(0, gx - 2);
            const int x1 = std::min(kWorkW - 1, gx + 2);
            std::uint8_t hit = 0u;
            for (int ny = y0; ny <= y1 && !hit; ++ny) {
                const int nbase = ny * kWorkW;
                for (int nx = x0; nx <= x1; ++nx) {
                    if (raw[static_cast<std::size_t>(nbase + nx)] != 0u) {
                        hit = 1u;
                        break;
                    }
                }
            }
            dil[static_cast<std::size_t>(base + gx)] = hit;
        }
    }
}

void build_masks(const ImageView& anchor,
                 const ImageView& cur,
                 const ImageView& exclude_mask,
                 const MotionObservabilityConfig& cfg,
                 MotionWorkspace& ws) noexcept {
    ws.mask_main.fill(0u);
    ws.mask_far.fill(0u);

    if (cfg.preset == MotionMaskPreset::BlueprintBuild) {
        build_blueprint_cursor_mask(anchor, cur, ws.cursor_raw, ws.cursor_dil);
        for (int y = 26; y < 106; ++y) {
            const int base = y * kWorkW;
            for (int x = 68; x < 268; ++x) {
                if (ws.cursor_dil[static_cast<std::size_t>(base + x)] == 0u) {
                    ws.mask_main[static_cast<std::size_t>(base + x)] = 1u;
                }
            }
        }
        if (cfg.enable_far_band) {
            for (int y = 18; y < 44; ++y) {
                const int base = y * kWorkW;
                for (int x = 60; x < 260; ++x) {
                    if (ws.cursor_dil[static_cast<std::size_t>(base + x)] == 0u) {
                        ws.mask_far[static_cast<std::size_t>(base + x)] = 1u;
                    }
                }
            }
        }
    } else if (cfg.preset == MotionMaskPreset::ThirdPersonWorld) {
        for (int y = 26; y < 152; ++y) {
            const int base = y * kWorkW;
            const bool in_char_y = (y >= 64 && y < 132);
            const bool in_bottom_hud_y = (y >= 100);
            for (int x = 38; x < 282; ++x) {
                if (in_char_y && x >= 132 && x < 188) continue;
                if (in_bottom_hud_y && (x < 95 || x >= 225)) continue;
                ws.mask_main[static_cast<std::size_t>(base + x)] = 1u;
            }
        }
        if (cfg.enable_far_band) {
            for (int y = 18; y < 44; ++y) {
                const int base = y * kWorkW;
                for (int x = 60; x < 260; ++x) {
                    ws.mask_far[static_cast<std::size_t>(base + x)] = 1u;
                }
            }
        }
    } else {
        const bool has_custom = (cfg.custom_x1 > cfg.custom_x0) && (cfg.custom_y1 > cfg.custom_y0);
        const int x0 = has_custom ? std::clamp(static_cast<int>(std::lround(cfg.custom_x0 * kWorkW)), 1, kWorkW - 2) : 8;
        const int x1 = has_custom ? std::clamp(static_cast<int>(std::lround(cfg.custom_x1 * kWorkW)), x0 + 1, kWorkW - 1) : (kWorkW - 8);
        const int y0 = has_custom ? std::clamp(static_cast<int>(std::lround(cfg.custom_y0 * kWorkH)), 1, kWorkH - 2) : 8;
        const int y1 = has_custom ? std::clamp(static_cast<int>(std::lround(cfg.custom_y1 * kWorkH)), y0 + 1, kWorkH - 1) : (kWorkH - 8);
        for (int y = y0; y < y1; ++y) {
            const int base = y * kWorkW;
            for (int x = x0; x < x1; ++x) {
                ws.mask_main[static_cast<std::size_t>(base + x)] = 1u;
            }
        }
        if (cfg.enable_far_band) {
            for (int y = 18; y < 44; ++y) {
                const int base = y * kWorkW;
                for (int x = 60; x < 260; ++x) {
                    ws.mask_far[static_cast<std::size_t>(base + x)] = 1u;
                }
            }
        }
    }

    if (!exclude_mask.empty() && exclude_mask.width() > 0 && exclude_mask.height() > 0) {
        const int ew = exclude_mask.width();
        const int eh = exclude_mask.height();
        const int ech = std::max(1, exclude_mask.channels());
        for (int y = 0; y < kWorkH; ++y) {
            const int ey = std::clamp((y * 2 + 1) * eh / (kWorkH * 2), 0, eh - 1);
            const std::uint8_t* er = exclude_mask.row(ey);
            const int base = y * kWorkW;
            for (int x = 0; x < kWorkW; ++x) {
                const int ex = std::clamp((x * 2 + 1) * ew / (kWorkW * 2), 0, ew - 1);
                if (er[ex * ech] != 0u) {
                    ws.mask_main[static_cast<std::size_t>(base + x)] = 0u;
                    ws.mask_far[static_cast<std::size_t>(base + x)] = 0u;
                }
            }
        }
    }
}

struct ChannelStats {
    bool observable = false;
    int n_supp_a = 0;
    int n_supp_b = 0;
    int n_new_edge_changed = 0;
    int buckets_a = 0;
    int buckets_b = 0;
    int active_buckets = 0;
    int moving_buckets = 0;
    double span_px = 0.0;
    double lambda_min = 0.0;
    double r_edge = 0.0;
    double r_edge_global = 0.0;
};

double hist_median_001(const std::array<std::uint16_t, 256>& hist, int total) noexcept {
    if (total <= 0) return 0.0;
    const int target = (total - 1) / 2;
    int acc = 0;
    for (int i = 0; i < 256; ++i) {
        acc += hist[static_cast<std::size_t>(i)];
        if (acc > target) {
            return static_cast<double>(i) * 0.01;
        }
    }
    return 2.55;
}

ChannelStats extract_channel_stats(const std::array<float, kWorkPixels>& ga,
                                   const std::array<float, kWorkPixels>& gb,
                                   const std::array<std::uint8_t, kWorkPixels>& mask,
                                   const MotionObservabilityConfig& cfg,
                                   MotionWorkspace& ws) noexcept {
    ChannelStats st{};
    for (int b = 0; b < kNumBuckets; ++b) {
        ws.bucket_hist[static_cast<std::size_t>(b)].fill(0u);
        ws.bucket_cnt[static_cast<std::size_t>(b)] = 0;
    }
    std::array<std::uint8_t, kNumBuckets> bucket_has_a{};
    std::array<std::uint8_t, kNumBuckets> bucket_has_b{};

    double sum_jxx = 0.0, sum_jyy = 0.0, sum_jxy = 0.0;
    int min_x = kWorkW, max_x = -1, min_y = kWorkH, max_y = -1;
    int n_ab = 0;
    const float g_min = std::max(1.0f, cfg.grad_min);

    for (int y = 1; y < kWorkH - 1; ++y) {
        const int row_m = (y - 1) * kWorkW;
        const int row_0 = y * kWorkW;
        const int row_p = (y + 1) * kWorkW;
        const int by = std::clamp((y - 1) * kBucketRows / (kWorkH - 2), 0, kBucketRows - 1);
        for (int x = 1; x < kWorkW - 1; ++x) {
            const std::size_t idx = static_cast<std::size_t>(row_0 + x);
            if (mask[idx] == 0u) continue;

            const float gxa = 0.5f * (ga[static_cast<std::size_t>(row_0 + x + 1)] -
                                      ga[static_cast<std::size_t>(row_0 + x - 1)]);
            const float gya = 0.5f * (ga[static_cast<std::size_t>(row_p + x)] -
                                      ga[static_cast<std::size_t>(row_m + x)]);
            const float gm_a = std::hypot(gxa, gya);

            const float gxb = 0.5f * (gb[static_cast<std::size_t>(row_0 + x + 1)] -
                                      gb[static_cast<std::size_t>(row_0 + x - 1)]);
            const float gyb = 0.5f * (gb[static_cast<std::size_t>(row_p + x)] -
                                      gb[static_cast<std::size_t>(row_m + x)]);
            const float gm_b = std::hypot(gxb, gyb);
            const float gm_ab = std::max(gm_a, gm_b);

            const int bx = std::clamp((x - 1) * kBucketCols / (kWorkW - 2), 0, kBucketCols - 1);
            const int bid = by * kBucketCols + bx;

            if (gm_b >= g_min) {
                ++st.n_supp_b;
                bucket_has_b[static_cast<std::size_t>(bid)] = 1u;
            }

            if (gm_a >= g_min) {
                ++st.n_supp_a;
                sum_jxx += static_cast<double>(gxa) * static_cast<double>(gxa);
                sum_jyy += static_cast<double>(gya) * static_cast<double>(gya);
                sum_jxy += static_cast<double>(gxa) * static_cast<double>(gya);
                if (x < min_x) min_x = x;
                if (x > max_x) max_x = x;
                if (y < min_y) min_y = y;
                if (y > max_y) max_y = y;
                bucket_has_a[static_cast<std::size_t>(bid)] = 1u;
            }

            if (gm_ab >= g_min) {
                const float dt = std::abs(gb[idx] - ga[idx]);
                const float ratio = dt / std::max(gm_ab, g_min);
                if (gm_a < g_min && gm_b >= g_min && ratio >= 0.35f) {
                    ++st.n_new_edge_changed;
                }
                ws.global_ratios[static_cast<std::size_t>(n_ab++)] = ratio;
                const int bin = std::clamp(static_cast<int>(std::lround(ratio * 100.0f)), 0, 255);
                auto& cnt = ws.bucket_cnt[static_cast<std::size_t>(bid)];
                if (cnt < 65000) {
                    ++ws.bucket_hist[static_cast<std::size_t>(bid)][static_cast<std::size_t>(bin)];
                    ++cnt;
                }
            }
        }
    }

    if (st.n_supp_a < 24 && n_ab < 24) {
        return st;
    }

    if (st.n_supp_a >= 16) {
        const double inv_n = 1.0 / static_cast<double>(st.n_supp_a);
        const double jxx = sum_jxx * inv_n;
        const double jyy = sum_jyy * inv_n;
        const double jxy = sum_jxy * inv_n;
        const double tr = jxx + jyy;
        const double disc = std::sqrt(std::max(0.0, (jxx - jyy) * (jxx - jyy) + 4.0 * jxy * jxy));
        st.lambda_min = 0.5 * (tr - disc);
        st.span_px = std::hypot(static_cast<double>(max_x - min_x), static_cast<double>(max_y - min_y));
        for (int b = 0; b < kNumBuckets; ++b) {
            if (bucket_has_a[static_cast<std::size_t>(b)] != 0u) ++st.buckets_a;
        }
    }
    for (int b = 0; b < kNumBuckets; ++b) {
        if (bucket_has_b[static_cast<std::size_t>(b)] != 0u) ++st.buckets_b;
    }

    if (n_ab > 0) {
        const int mid = n_ab / 2;
        std::nth_element(ws.global_ratios.begin(), ws.global_ratios.begin() + mid,
                         ws.global_ratios.begin() + n_ab);
        st.r_edge_global = static_cast<double>(ws.global_ratios[static_cast<std::size_t>(mid)]);
    }

    std::array<double, kNumBuckets> bucket_meds{};
    int nb = 0;
    for (int b = 0; b < kNumBuckets; ++b) {
        const int cnt = ws.bucket_cnt[static_cast<std::size_t>(b)];
        if (cnt >= kBucketMinSamples) {
            const double med = hist_median_001(ws.bucket_hist[static_cast<std::size_t>(b)], cnt);
            bucket_meds[static_cast<std::size_t>(nb++)] = med;
            if (med >= cfg.moving_bucket_thresh) {
                ++st.moving_buckets;
            }
        }
    }
    st.active_buckets = nb;
    if (nb > 0) {
        std::sort(bucket_meds.begin(), bucket_meds.begin() + nb);
        st.r_edge = (nb % 2 == 1)
                        ? bucket_meds[static_cast<std::size_t>(nb / 2)]
                        : 0.5 * (bucket_meds[static_cast<std::size_t>(nb / 2 - 1)] +
                                 bucket_meds[static_cast<std::size_t>(nb / 2)]);
    } else {
        st.r_edge = st.r_edge_global;
    }

    st.observable = (st.n_supp_a >= cfg.min_support_pixels) &&
                    (st.buckets_a >= cfg.min_support_buckets) &&
                    (st.span_px >= cfg.min_span_px_320) &&
                    (st.lambda_min >= cfg.min_lambda_min);
    return st;
}

// 可分离 5x5 盒滤波高通残差 H = I - BoxBlur5x5(I)，剥离镜头暗角与全局光照渐变。
void compute_highpass_5x5(const std::array<float, kWorkPixels>& src,
                          std::array<float, kWorkPixels>& tmp,
                          std::array<float, kWorkPixels>& out) noexcept {
    for (int y = 0; y < kWorkH; ++y) {
        const float* sr = src.data() + y * kWorkW;
        float* tr = tmp.data() + y * kWorkW;
        for (int x = 0; x < kWorkW; ++x) {
            const float v0 = sr[std::max(0, x - 2)];
            const float v1 = sr[std::max(0, x - 1)];
            const float v2 = sr[x];
            const float v3 = sr[std::min(kWorkW - 1, x + 1)];
            const float v4 = sr[std::min(kWorkW - 1, x + 2)];
            tr[x] = 0.2f * (v0 + v1 + v2 + v3 + v4);
        }
    }
    for (int y = 0; y < kWorkH; ++y) {
        const float* r0 = tmp.data() + std::max(0, y - 2) * kWorkW;
        const float* r1 = tmp.data() + std::max(0, y - 1) * kWorkW;
        const float* r2 = tmp.data() + y * kWorkW;
        const float* r3 = tmp.data() + std::min(kWorkH - 1, y + 1) * kWorkW;
        const float* r4 = tmp.data() + std::min(kWorkH - 1, y + 2) * kWorkW;
        const float* sr = src.data() + y * kWorkW;
        float* dr = out.data() + y * kWorkW;
        for (int x = 0; x < kWorkW; ++x) {
            const float blur = 0.2f * (r0[x] + r1[x] + r2[x] + r3[x] + r4[x]);
            dr[x] = sr[x] - blur;
        }
    }
}

// 精确重叠窗零均值归一化互相关（在高通纹理图上求值，消除整图均值偏差与暗角锁死）。
double eval_overlap_zncc(const std::array<float, kWorkPixels>& a,
                         const std::array<float, kWorkPixels>& b,
                         const std::array<std::uint8_t, kWorkPixels>& mask,
                         int x0, int y0, int x1, int y1,
                         int dx, int dy, int stride, int min_pts) noexcept {
    const int ya0 = std::max(y0, y0 - dy);
    const int ya1 = std::min(y1, y1 - dy);
    const int xa0 = std::max(x0, x0 - dx);
    const int xa1 = std::min(x1, x1 - dx);
    if (ya1 - ya0 < stride * 4 || xa1 - xa0 < stride * 4) {
        return -2.0;
    }
    double sa = 0.0, sb = 0.0, saa = 0.0, sbb = 0.0, sab = 0.0;
    int cnt = 0;
    for (int ya = ya0; ya < ya1; ya += stride) {
        const int yb = ya + dy;
        const int row_a = ya * kWorkW;
        const int row_b = yb * kWorkW;
        for (int xa = xa0; xa < xa1; xa += stride) {
            const std::size_t ia = static_cast<std::size_t>(row_a + xa);
            const std::size_t ib = static_cast<std::size_t>(row_b + xa + dx);
            if (mask[ia] == 0u || mask[ib] == 0u) continue;
            const double va = static_cast<double>(a[ia]);
            const double vb = static_cast<double>(b[ib]);
            sa += va;
            sb += vb;
            saa += va * va;
            sbb += vb * vb;
            sab += va * vb;
            ++cnt;
        }
    }
    if (cnt < min_pts) return -2.0;
    const double n = static_cast<double>(cnt);
    const double daa = saa - (sa * sa) / n;
    const double dbb = sbb - (sb * sb) / n;
    if (daa < 120.0 || dbb < 120.0) return -2.0;
    return std::clamp((sab - (sa * sb) / n) / std::sqrt(daa * dbb), -1.0, 1.0);
}

// 锚帧高通纹理自相关反周期检验：检测严格重复地砖（偏移 >= 6px @ 320x180 处出现高自相关旁瓣）。
double check_self_periodicity(const std::array<float, kWorkPixels>& ha,
                              const std::array<std::uint8_t, kWorkPixels>& mask,
                              int x0, int y0, int x1, int y1,
                              int min_pts) noexcept {
    double best_r = 0.0;
    auto probe = [&](int dx, int dy) noexcept {
        const double r = eval_overlap_zncc(ha, ha, mask, x0, y0, x1, y1, dx, dy, /*stride=*/2, min_pts);
        if (r > best_r) best_r = r;
    };
    // 沿主轴密扫（规则地砖最常与坐标轴或对角线对齐），覆盖 24..128px @ 720p。
    for (int d = 6; d <= 32; d += 2) {
        probe(d, 0);
        probe(-d, 0);
        probe(0, d);
        probe(0, -d);
    }
    // 2D 粗扫覆盖斜向棋盘/菱形周期砖。
    for (int dy = -20; dy <= 20; dy += 4) {
        for (int dx = -24; dx <= 24; dx += 4) {
            if (dx == 0 || dy == 0) continue;
            if (std::max(std::abs(dx), std::abs(dy)) < 6) continue;
            probe(dx, dy);
        }
    }
    return best_r;
}

struct ZnccPeakResult {
    double dx_720 = 0.0;
    double dy_720 = 0.0;
    double r0 = -2.0;
    double r1 = -2.0;
    double r2 = -2.0;
};

ZnccPeakResult search_highpass_zncc_roi(const std::array<float, kWorkPixels>& ha,
                                        const std::array<float, kWorkPixels>& hb,
                                        const std::array<std::uint8_t, kWorkPixels>& mask,
                                        int x0, int y0, int x1, int y1,
                                        int max_shift_x, int max_shift_y, int min_pts) noexcept {
    ZnccPeakResult out{};
    const int msx = std::clamp(max_shift_x, 4, 28);
    const int msy = std::clamp(max_shift_y, 2, 28);

    out.r0 = eval_overlap_zncc(ha, hb, mask, x0, y0, x1, y1, 0, 0, 2, min_pts);
    struct Cand {
        double r = -2.0;
        int dx = 0;
        int dy = 0;
    };
    std::array<Cand, 6> top{};
    int top_n = 0;
    auto push_cand = [&](double r, int dx, int dy) noexcept {
        if (r <= -1.5) return;
        for (int i = 0; i < top_n; ++i) {
            if (std::max(std::abs(top[static_cast<std::size_t>(i)].dx - dx),
                         std::abs(top[static_cast<std::size_t>(i)].dy - dy)) < 4) {
                if (r > top[static_cast<std::size_t>(i)].r) {
                    top[static_cast<std::size_t>(i)] = {r, dx, dy};
                }
                return;
            }
        }
        if (top_n < static_cast<int>(top.size())) {
            top[static_cast<std::size_t>(top_n++)] = {r, dx, dy};
        } else {
            int min_idx = 0;
            for (int i = 1; i < top_n; ++i) {
                if (top[static_cast<std::size_t>(i)].r < top[static_cast<std::size_t>(min_idx)].r) {
                    min_idx = i;
                }
            }
            if (r > top[static_cast<std::size_t>(min_idx)].r) {
                top[static_cast<std::size_t>(min_idx)] = {r, dx, dy};
            }
        }
    };

    push_cand(out.r0, 0, 0);

    // 阶段 1：步长 4 粗扫全窗口，快速定位所有竞争峰。
    for (int dy = -msy; dy <= msy; dy += 4) {
        for (int dx = -msx; dx <= msx; dx += 4) {
            if (dx == 0 && dy == 0) continue;
            const double r = eval_overlap_zncc(ha, hb, mask, x0, y0, x1, y1, dx, dy, 2, min_pts);
            push_cand(r, dx, dy);
        }
    }

    // 阶段 2：在各粗搜候选峰及原点 ±2 邻域以步长 2 精修，确保主峰与竞争次峰同口径。
    double best_r = out.r0;
    int best_dx = 0, best_dy = 0;
    std::array<Cand, 64> refined{};
    int ref_n = 0;
    auto record_ref = [&](double r, int dx, int dy) noexcept {
        if (r <= -1.5) return;
        if (r > best_r) {
            best_r = r;
            best_dx = dx;
            best_dy = dy;
        }
        if (ref_n < static_cast<int>(refined.size())) {
            refined[static_cast<std::size_t>(ref_n++)] = {r, dx, dy};
        }
    };
    record_ref(out.r0, 0, 0);

    for (int i = 0; i < top_n; ++i) {
        const int cdx = top[static_cast<std::size_t>(i)].dx;
        const int cdy = top[static_cast<std::size_t>(i)].dy;
        record_ref(top[static_cast<std::size_t>(i)].r, cdx, cdy);
        for (int oy = -2; oy <= 2; oy += 2) {
            for (int ox = -2; ox <= 2; ox += 2) {
                if (ox == 0 && oy == 0) continue;
                const int ndx = cdx + ox;
                const int ndy = cdy + oy;
                if (ndx < -msx || ndx > msx || ndy < -msy || ndy > msy) continue;
                const double r = eval_overlap_zncc(ha, hb, mask, x0, y0, x1, y1, ndx, ndy, 2, min_pts);
                record_ref(r, ndx, ndy);
            }
        }
    }

    double second_r = -2.0;
    for (int i = 0; i < ref_n; ++i) {
        const auto& c = refined[static_cast<std::size_t>(i)];
        if (std::max(std::abs(c.dx - best_dx), std::abs(c.dy - best_dy)) >= 4 && c.r > second_r) {
            second_r = c.r;
        }
    }

    out.dx_720 = static_cast<double>(best_dx) * 4.0;
    out.dy_720 = static_cast<double>(best_dy) * 4.0;
    out.r1 = best_r;
    out.r2 = second_r;
    return out;
}

ZnccPeakResult search_highpass_zncc(const std::array<float, kWorkPixels>& ha,
                                    const std::array<float, kWorkPixels>& hb,
                                    const std::array<std::uint8_t, kWorkPixels>& mask,
                                    int max_shift) noexcept {
    return search_highpass_zncc_roi(ha, hb, mask, 48, 32, 272, 148, max_shift, max_shift, 140);
}

} // namespace

MotionEvidence evaluate_motion_evidence(const ImageView& anchor_frame,
                                        const ImageView& cur_frame,
                                        const ImageView& exclude_mask,
                                        const MotionObservabilityConfig& cfg) noexcept {
    MotionEvidence out{};
    if (anchor_frame.empty() || cur_frame.empty() ||
        anchor_frame.width() < 32 || anchor_frame.height() < 32 ||
        cur_frame.width() < 32 || cur_frame.height() < 32 ||
        (anchor_frame.channels() != 1 && anchor_frame.channels() < 3) ||
        (cur_frame.channels() != 1 && cur_frame.channels() < 3)) {
        out.verdict = MotionVerdict::Unobservable;
        return out;
    }

    MotionWorkspace& ws = workspace();
    downsample_area_gray_320x180(anchor_frame, ws.ga);
    downsample_area_gray_320x180(cur_frame, ws.gb);

    build_masks(anchor_frame, cur_frame, exclude_mask, cfg, ws);

    // Layer 0：有效掩膜内帧缓冲未更新拦截（CaptureStale）。
    // 置于 build_masks 之后以自动穿透蓝图绿/红预览框跳位、角色自身动画与 HUD 跳字；
    // 仅在启用 stale_max_abs_diff > 0 且掩膜内存在显著对比度（动态范围 >= 6）时生效，
    // 纯白/纯色无纹理平场绝不归因为卡帧，必落入 Unobservable。
    if (cfg.stale_max_abs_diff > 0.0f) {
        float max_core_diff = 0.0f;
        float min_core_val = 255.0f;
        float max_core_val = 0.0f;
        int core_samples = 0;
        for (int y = 18; y < 156; y += 2) {
            const int base = y * kWorkW;
            for (int x = 36; x < 284; x += 2) {
                const std::size_t idx = static_cast<std::size_t>(base + x);
                if (ws.mask_main[idx] == 0u) continue;
                const float va = ws.ga[idx];
                const float vb = ws.gb[idx];
                if (va < min_core_val) min_core_val = va;
                if (va > max_core_val) max_core_val = va;
                const float d = std::abs(va - vb);
                if (d > max_core_diff) max_core_diff = d;
                ++core_samples;
            }
        }
        if (core_samples >= 80 && (max_core_val - min_core_val) >= 6.0f &&
            max_core_diff < cfg.stale_max_abs_diff) {
            out.verdict = MotionVerdict::CaptureStale;
            out.frame_changed = false;
            return out;
        }
    }
    out.frame_changed = true;

    // Layer 1：主地面通道 + 外围远景非周期参照带（无 HSV 蓝水误挖）。
    const ChannelStats main_st = extract_channel_stats(ws.ga, ws.gb, ws.mask_main, cfg, ws);
    out.main_observable = main_st.observable;
    out.support_pixels = main_st.n_supp_a;
    out.active_buckets = main_st.active_buckets;
    out.moving_buckets = main_st.moving_buckets;
    out.lambda_min = main_st.lambda_min;
    out.span_px_320 = main_st.span_px;
    out.r_edge = main_st.r_edge;
    out.r_edge_global = main_st.r_edge_global;

    ChannelStats far_st{};
    if (cfg.enable_far_band) {
        far_st = extract_channel_stats(ws.ga, ws.gb, ws.mask_far, cfg, ws);
        out.far_r_edge = far_st.r_edge;
        out.far_support_pixels = far_st.n_supp_a;
    }

    const int min_moving_buckets =
        std::max(3, static_cast<int>(std::ceil(static_cast<double>(main_st.active_buckets) * 0.45)));
    const bool main_moving = (main_st.active_buckets >= 3) &&
                             (main_st.r_edge >= cfg.moving_r_edge_thresh) &&
                             (main_st.moving_buckets >= min_moving_buckets);
    // 空白雪地锚帧解冻规则：仅当锚帧本身完全不可观测时，若当前帧新滚入多处成片地标（>=2 桶、且 >=25% 新边缘像素显著跳变）
    // 即可确认前进（锐边凸块外缘占 >50% 时桶中位数会跌至 0，但内缘跳变占比恒 >=35%）。
    const bool blind_anchor_entered_landmarks =
        !main_st.observable &&
        (main_st.n_supp_a < 40) &&
        (main_st.n_supp_b >= 60) &&
        (main_st.buckets_b >= 2) &&
        (main_st.n_new_edge_changed * 4 >= main_st.n_supp_b);
    const bool far_has_support =
        (far_st.n_supp_a >= 40 && far_st.buckets_a >= 2) ||
        (!main_st.observable && main_st.n_supp_a < 40 && far_st.n_supp_b >= 40 && far_st.buckets_b >= 2);
    const bool far_moving = cfg.enable_far_band &&
                            far_has_support &&
                            (far_st.r_edge >= cfg.far_moving_r_edge) &&
                            (far_st.r_edge_global >= 0.40);
    if (main_moving || blind_anchor_entered_landmarks || far_moving) {
        out.verdict = MotionVerdict::ConfirmedMoving;
        out.used_far_band_veto = !main_moving && !blind_anchor_entered_landmarks && far_moving;
        return out;
    }

    // 主通道未满足双轴结构张量与空间覆盖门槛：绝不强判静止。
    if (!main_st.observable) {
        out.verdict = MotionVerdict::Unobservable;
        return out;
    }

    // Layer 2：仅疑似静止时执行 5x5 高通残差去暗角 + 重叠窗高通 ZNCC + 锚帧自相关反周期检验。
    compute_highpass_5x5(ws.ga, ws.blur_tmp, ws.ha);
    compute_highpass_5x5(ws.gb, ws.blur_tmp, ws.hb);

    const ZnccPeakResult zncc = search_highpass_zncc(ws.ha, ws.hb, ws.mask_main, cfg.zncc_max_shift_320);
    out.zncc_dx_720 = zncc.dx_720;
    out.zncc_dy_720 = zncc.dy_720;
    out.zncc_r0 = zncc.r0;
    out.zncc_r1 = zncc.r1;
    out.zncc_r2 = zncc.r2;

    const double disp = std::hypot(zncc.dx_720, zncc.dy_720);
    const double margin = zncc.r1 - std::max(0.0, zncc.r2);
    if (disp >= 6.0 && zncc.r1 >= 0.55 &&
        (margin >= 0.12 || (zncc.r1 - std::max(0.0, zncc.r0)) >= 0.06)) {
        out.verdict = MotionVerdict::ConfirmedMoving;
        return out;
    }

    bool far_vouched_stationary = false;
    const double self_r = check_self_periodicity(ws.ha, ws.mask_main, 56, 36, 264, 144, 140);
    out.self_periodicity_r = self_r;
    if (self_r >= cfg.self_periodic_thresh) {
        double far_self_r = 1.0;
        if (cfg.enable_far_band && far_st.n_supp_a >= 60) {
            far_self_r = check_self_periodicity(ws.ha, ws.mask_far, 60, 18, 260, 44, 60);
        }
        out.far_self_periodicity_r = far_self_r;
        if (cfg.enable_far_band && far_st.n_supp_a >= 60 &&
            far_st.lambda_min >= cfg.min_lambda_min && far_self_r < 0.70 && far_st.r_edge < 0.16) {
            // 主地面呈周期性时，独立对非周期远景带求高通重叠窗 ZNCC：
            // 既能揪出远景微小慢滑（ConfirmedMoving），也能在远景唯一锁原点时合法担保 ConfirmedStationary
            // （避免周期主地面必然出现的 r2 ≈ r1 旁瓣把已获远景担保的真静止误杀成 Unobservable）。
            const ZnccPeakResult far_zncc = search_highpass_zncc_roi(
                ws.ha, ws.hb, ws.mask_far, 60, 18, 260, 44, cfg.zncc_max_shift_320, 8, 60);
            const double far_disp = std::hypot(far_zncc.dx_720, far_zncc.dy_720);
            const double far_margin = far_zncc.r1 - std::max(0.0, far_zncc.r2);
            if (far_disp >= 6.0 && far_zncc.r1 >= 0.55 &&
                (far_margin >= 0.10 || (far_zncc.r1 - std::max(0.0, far_zncc.r0)) >= 0.06)) {
                out.verdict = MotionVerdict::ConfirmedMoving;
                out.used_far_band_veto = true;
                return out;
            }
            if (far_disp <= 4.0 && far_zncc.r0 >= cfg.zncc_origin_r0_min &&
                far_margin >= cfg.zncc_origin_margin_min) {
                far_vouched_stationary = true;
            }
        }
        if (!far_vouched_stationary) {
            out.periodic_ambiguous = true;
            out.verdict = MotionVerdict::Unobservable;
            return out;
        }
    }

    const bool origin_locked = (disp <= 4.0) &&
                               (zncc.r0 >= cfg.zncc_origin_r0_min) &&
                               (margin >= cfg.zncc_origin_margin_min || far_vouched_stationary) &&
                               (main_st.r_edge < cfg.still_r_edge_max);
    const bool far_contradicts = cfg.enable_far_band && (far_st.n_supp_a >= 40) && (far_st.r_edge >= 0.35);
    if (origin_locked && !far_contradicts) {
        out.verdict = MotionVerdict::ConfirmedStationary;
        return out;
    }

    out.used_far_band_veto = origin_locked && far_contradicts;
    out.verdict = MotionVerdict::Unobservable;
    return out;
}

double masked_laplacian_abs_percentile(const ImageView& gray,
                                       const ImageView& mask,
                                       double quantile) noexcept {
    if (gray.empty() || gray.channels() != 1 || gray.width() < 3 || gray.height() < 3) {
        return 0.0;
    }
    const bool has_mask = !mask.empty() && mask.channels() == 1 &&
                          mask.width() == gray.width() && mask.height() == gray.height();
    std::array<int, 256> hist{};
    int total = 0;
    const int w = gray.width();
    const int h = gray.height();
    for (int y = 1; y < h - 1; ++y) {
        const std::uint8_t* rm = gray.row(y - 1);
        const std::uint8_t* r0 = gray.row(y);
        const std::uint8_t* rp = gray.row(y + 1);
        const std::uint8_t* mr = has_mask ? mask.row(y) : nullptr;
        for (int x = 1; x < w - 1; ++x) {
            if (has_mask && mr[x] == 0u) continue;
            const int lap = std::abs(4 * static_cast<int>(r0[x]) - static_cast<int>(rm[x]) -
                                     static_cast<int>(rp[x]) - static_cast<int>(r0[x - 1]) -
                                     static_cast<int>(r0[x + 1]));
            ++hist[static_cast<std::size_t>(std::clamp(lap, 0, 255))];
            ++total;
        }
    }
    if (total <= 0) return 0.0;
    const double q = std::clamp(quantile, 0.0, 1.0);
    const int target = std::clamp(static_cast<int>(std::floor(q * static_cast<double>(total - 1))), 0, total - 1);
    int acc = 0;
    for (int i = 0; i < 256; ++i) {
        acc += hist[static_cast<std::size_t>(i)];
        if (acc > target) {
            return static_cast<double>(i);
        }
    }
    return 255.0;
}

bool SequentialMotionGuard::observe(bool commanding_move,
                                    const ImageView& frame,
                                    double now_s,
                                    const ImageView& exclude_mask) noexcept {
    if (!commanding_move || frame.empty()) {
        reset();
        return false;
    }
    if (!has_anchor_ || anchor_.empty() ||
        anchor_.width() != frame.width() || anchor_.height() != frame.height() ||
        anchor_.channels() != frame.channels()) {
        anchor_ = Image::from_view(frame);
        anchor_time_s_ = now_s;
        has_anchor_ = true;
        stationary_streak_ = 0;
        unobservable_elapsed_s_ = 0.0;
        last_evidence_ = {};
        return false;
    }

    const double elapsed = now_s - anchor_time_s_;
    if (elapsed < min_sample_dt_s_) {
        return is_stalled();
    }

    last_evidence_ = evaluate_motion_evidence(anchor_.view(), frame, exclude_mask, cfg_);
    switch (last_evidence_.verdict) {
    case MotionVerdict::CaptureStale:
        // 帧缓冲未更新：绝不累加静止计数，亦不刷新起始 anchor_（等待迟到帧到来后一次性吸收）。
        return is_stalled();

    case MotionVerdict::ConfirmedMoving:
        anchor_ = Image::from_view(frame);
        anchor_time_s_ = now_s;
        stationary_streak_ = 0;
        unobservable_elapsed_s_ = 0.0;
        return false;

    case MotionVerdict::ConfirmedStationary:
        anchor_ = Image::from_view(frame);
        anchor_time_s_ = now_s;
        ++stationary_streak_;
        unobservable_elapsed_s_ = 0.0;
        return is_stalled();

    case MotionVerdict::Unobservable:
        // 关键抗误判机制：遇到纯雪地/严格周期砖时严禁刷新 anchor_，拉长基线等待非周期边界进入视野；
        // 仅记录不可观测持续时长，供上层超时后走 M 图重定位等低频兜底。
        unobservable_elapsed_s_ = std::max(0.0, elapsed);
        return is_stalled();
    }
    return is_stalled();
}

} // namespace petit::common
