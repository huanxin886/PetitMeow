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
    std::array<float, kWorkPixels> far_global_ratios{};
    // 桶内中位数直方图分箱（[0, 2.55] 按 0.01 步进分 256 桶，零排序零分配且误差 <= 0.005）。
    std::array<std::array<std::uint16_t, 256>, kNumBuckets> bucket_hist{};
    std::array<int, kNumBuckets> bucket_cnt{};
    std::array<std::array<std::uint16_t, 256>, kNumBuckets> far_bucket_hist{};
    std::array<int, kNumBuckets> far_bucket_cnt{};
    // 无裸指针内容指纹 2-槽 320x180 灰度缓存：供锚帧复用（滚动巡逻 prev=last_cur 或雪地冻结锚帧免重复降采样）。
    std::array<std::uint64_t, 2> gray_cache_hash{0u, 0u};
    std::array<std::array<float, kWorkPixels>, 2> gray_cache_buf{};
    int gray_cache_next = 0;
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

inline float sample_luma_bgr(const std::uint8_t* p) noexcept {
    return static_cast<float>((29u * p[0] + 150u * p[1] + 77u * p[2] + 128u) >> 8);
}

// 16x9 均匀网格 64-bit FNV-1a 内容指纹（零裸指针依赖，杜绝堆地址复用脏缓存；耗时 < 0.002ms）。
std::uint64_t compute_frame_luma_cache_hash(const ImageView& src) noexcept {
    if (src.empty() || src.width() <= 0 || src.height() <= 0 || src.channels() <= 0) {
        return 0u;
    }
    std::uint64_t h = 14695981039346656037ULL;
    auto mix = [&](std::uint64_t v) noexcept {
        h ^= v;
        h *= 1099511628211ULL;
    };
    const int w = src.width();
    const int fh = src.height();
    const int ch = src.channels();
    mix(static_cast<std::uint64_t>(w));
    mix(static_cast<std::uint64_t>(fh));
    mix(static_cast<std::uint64_t>(ch));
    constexpr int kGx = 16;
    constexpr int kGy = 9;
    for (int gy = 0; gy < kGy; ++gy) {
        const int y = (gy * (fh - 1)) / (kGy - 1);
        const std::uint8_t* row = src.row(y);
        for (int gx = 0; gx < kGx; ++gx) {
            const int x = (gx * (w - 1)) / (kGx - 1);
            const std::uint8_t* p = row + static_cast<std::size_t>(x) * static_cast<std::size_t>(ch);
            std::uint64_t px = static_cast<std::uint64_t>(p[0]);
            if (ch >= 3) {
                px |= (static_cast<std::uint64_t>(p[1]) << 8) | (static_cast<std::uint64_t>(p[2]) << 16);
            }
            mix(px);
        }
    }
    return (h == 0u) ? 1u : h;
}

// 区域均值降采样至 320x180 浮点灰度：
// 1280x720 快路径在每个 4x4 块内做对称 2x2 隔行采样 ((1,1),(1,3),(3,1),(3,3))，
// 内存读带宽降为 1/4（2.76MB -> 0.69MB）且保留 4 点均值低通抗噪特性。
void downsample_area_gray_320x180(const ImageView& src, std::array<float, kWorkPixels>& dst) noexcept {
    const int fw = src.width();
    const int fh = src.height();
    const int ch = src.channels();
    if (fw == kWorkW * 4 && fh == kWorkH * 4) {
        if (ch == 3) {
            for (int gy = 0; gy < kWorkH; ++gy) {
                const int sy0 = gy * 4;
                const std::uint8_t* r0 = src.row(sy0 + 1);
                const std::uint8_t* r1 = src.row(sy0 + 3);
                float* out = dst.data() + gy * kWorkW;
                for (int gx = 0; gx < kWorkW; ++gx) {
                    const int off0 = (gx * 4 + 1) * 3;
                    const int off1 = off0 + 6;
                    out[gx] = 0.25f * (sample_luma_bgr(r0 + off0) + sample_luma_bgr(r0 + off1) +
                                       sample_luma_bgr(r1 + off0) + sample_luma_bgr(r1 + off1));
                }
            }
        } else {
            for (int gy = 0; gy < kWorkH; ++gy) {
                const int sy0 = gy * 4;
                const std::uint8_t* r0 = src.row(sy0 + 1);
                const std::uint8_t* r1 = src.row(sy0 + 3);
                float* out = dst.data() + gy * kWorkW;
                for (int gx = 0; gx < kWorkW; ++gx) {
                    const int off0 = (gx * 4 + 1) * ch;
                    const int off1 = off0 + 2 * ch;
                    out[gx] = 0.25f * (sample_luma_f(r0 + off0, ch) + sample_luma_f(r0 + off1, ch) +
                                       sample_luma_f(r1 + off0, ch) + sample_luma_f(r1 + off1, ch));
                }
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
        // 蓝图有效画布：精确扣除左上页签 (x<118,y<34)、左下隐藏摇杆 (x<68,y>=52)、右操作钮 (x>=276) 与底抽屉 (y>=112)，
        // 同时保留左上角、右侧边带与顶部中右远景，不再白白丢弃周边非脚下参照物。
        for (int y = 22; y < 112; ++y) {
            const int base = y * kWorkW;
            for (int x = 16; x < 276; ++x) {
                if (x < 118 && y < 34) continue;
                if (x < 68 && y >= 52) continue;
                if (ws.cursor_dil[static_cast<std::size_t>(base + x)] == 0u) {
                    ws.mask_main[static_cast<std::size_t>(base + x)] = 1u;
                }
            }
        }
        if (cfg.enable_far_band) {
            // 蓝图四向周边参照环：顶部中右远景 + 左上安全区 + 右侧外围带
            for (int y = 14; y < 110; ++y) {
                const int base = y * kWorkW;
                for (int x = 16; x < 276; ++x) {
                    if (x < 118 && y < 34) continue;
                    if (x < 68 && y >= 52) continue;
                    const bool in_ring = (y < 44) || (x < 68) || (x >= 244);
                    if (!in_ring) continue;
                    if (ws.cursor_dil[static_cast<std::size_t>(base + x)] == 0u) {
                        ws.mask_far[static_cast<std::size_t>(base + x)] = 1u;
                    }
                }
            }
        }
    } else if (cfg.preset == MotionMaskPreset::ThirdPersonWorld) {
        // 全视场精确 HUD 掩膜（严格对齐 coord_mapper.cpp & water_vision.cpp 真实手游按钮坐标 @320x180）：
        // - 顶部图标栏 (y<24)、左上任务卡 (x<86,y<62)、左下摇杆 (x<=99,y>=100)、底栏 UID 细条 (y>=172)；
        // - 右侧全簇常驻按钮：快捷食物/工具轮 (x>=266,y>=50)、跳跃/抛竿主钮 (x>=228,y>=83)、疾跑圆钮 (x>=220,y>=123)；
        // - 中心角色安全框 (x∈[124,196), y∈[56,138))。
        // 完整开放顶/左/右上/底中四向非脚下世界视野，且彻底零静态 UI 按钮漏网！
        for (int y = 24; y < 172; ++y) {
            const int base = y * kWorkW;
            const bool in_char_y = (y >= 56 && y < 138);
            for (int x = 6; x < 314; ++x) {
                if (y < 62 && x < 86) continue;
                if (y >= 100 && x <= 99) continue;
                if (y >= 50 && x >= 266) continue;
                if (y >= 83 && x >= 228) continue;
                if (y >= 123 && x >= 220) continue;
                if (in_char_y && x >= 124 && x < 196) continue;
                ws.mask_main[static_cast<std::size_t>(base + x)] = 1u;
                if (cfg.enable_far_band && (y < 50 || x < 64 || x >= 228 || y >= 144)) {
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
    int supp_x0 = kWorkW;
    int supp_y0 = kWorkH;
    int supp_x1 = -1;
    int supp_y1 = -1;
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

struct ChannelAccum {
    ChannelStats st{};
    std::array<std::uint8_t, kNumBuckets> bucket_has_a{};
    std::array<std::uint8_t, kNumBuckets> bucket_has_b{};
    double sum_jxx = 0.0;
    double sum_jyy = 0.0;
    double sum_jxy = 0.0;
    int min_x = kWorkW;
    int max_x = -1;
    int min_y = kWorkH;
    int max_y = -1;
    int n_ab = 0;
};

void finalize_channel_stats(ChannelAccum& ac,
                            std::array<float, kWorkPixels>& global_ratios,
                            const std::array<std::array<std::uint16_t, 256>, kNumBuckets>& bucket_hist,
                            const std::array<int, kNumBuckets>& bucket_cnt,
                            const MotionObservabilityConfig& cfg) noexcept {
    ChannelStats& st = ac.st;
    if (st.n_supp_a < 24 && ac.n_ab < 24) {
        return;
    }
    if (st.n_supp_a >= 16) {
        const double inv_n = 1.0 / static_cast<double>(st.n_supp_a);
        const double jxx = ac.sum_jxx * inv_n;
        const double jyy = ac.sum_jyy * inv_n;
        const double jxy = ac.sum_jxy * inv_n;
        const double tr = jxx + jyy;
        const double disc = std::sqrt(std::max(0.0, (jxx - jyy) * (jxx - jyy) + 4.0 * jxy * jxy));
        st.lambda_min = 0.5 * (tr - disc);
        st.supp_x0 = ac.min_x;
        st.supp_y0 = ac.min_y;
        st.supp_x1 = ac.max_x;
        st.supp_y1 = ac.max_y;
        st.span_px = std::hypot(static_cast<double>(ac.max_x - ac.min_x), static_cast<double>(ac.max_y - ac.min_y));
        for (int b = 0; b < kNumBuckets; ++b) {
            if (ac.bucket_has_a[static_cast<std::size_t>(b)] != 0u) ++st.buckets_a;
        }
    }
    for (int b = 0; b < kNumBuckets; ++b) {
        if (ac.bucket_has_b[static_cast<std::size_t>(b)] != 0u) ++st.buckets_b;
    }
    if (ac.n_ab > 0) {
        const int mid = ac.n_ab / 2;
        std::nth_element(global_ratios.begin(), global_ratios.begin() + mid,
                         global_ratios.begin() + ac.n_ab);
        st.r_edge_global = static_cast<double>(global_ratios[static_cast<std::size_t>(mid)]);
    }
    std::array<double, kNumBuckets> bucket_meds{};
    int nb = 0;
    for (int b = 0; b < kNumBuckets; ++b) {
        const int cnt = bucket_cnt[static_cast<std::size_t>(b)];
        if (cnt >= kBucketMinSamples) {
            const double med = hist_median_001(bucket_hist[static_cast<std::size_t>(b)], cnt);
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
}

// 单趟融合提取主视场与四向周边参照环统计（零重复梯度计算，sqrt 替代 hypot 大幅降耗）。
void extract_dual_channel_stats(const std::array<float, kWorkPixels>& ga,
                                const std::array<float, kWorkPixels>& gb,
                                const std::array<std::uint8_t, kWorkPixels>& mask_main,
                                const std::array<std::uint8_t, kWorkPixels>& mask_far,
                                bool compute_far,
                                const MotionObservabilityConfig& cfg,
                                MotionWorkspace& ws,
                                ChannelStats& out_main,
                                ChannelStats& out_far) noexcept {
    ChannelAccum ac_main{};
    ChannelAccum ac_far{};
    for (int b = 0; b < kNumBuckets; ++b) {
        ws.bucket_hist[static_cast<std::size_t>(b)].fill(0u);
        ws.bucket_cnt[static_cast<std::size_t>(b)] = 0;
        if (compute_far) {
            ws.far_bucket_hist[static_cast<std::size_t>(b)].fill(0u);
            ws.far_bucket_cnt[static_cast<std::size_t>(b)] = 0;
        }
    }

    const float g_min = std::max(1.0f, cfg.grad_min);
    const float g_min_sq = g_min * g_min;

    auto push_sample = [&](ChannelAccum& ac,
                           std::array<float, kWorkPixels>& ratios,
                           std::array<std::array<std::uint16_t, 256>, kNumBuckets>& bhist,
                           std::array<int, kNumBuckets>& bcnt,
                           int x, int y, int bid,
                           float gxa, float gya, float gm_a, float gm_b, float gm_ab,
                           float dt) noexcept {
        if (gm_b >= g_min) {
            ++ac.st.n_supp_b;
            ac.bucket_has_b[static_cast<std::size_t>(bid)] = 1u;
        }
        if (gm_a >= g_min) {
            ++ac.st.n_supp_a;
            ac.sum_jxx += static_cast<double>(gxa) * static_cast<double>(gxa);
            ac.sum_jyy += static_cast<double>(gya) * static_cast<double>(gya);
            ac.sum_jxy += static_cast<double>(gxa) * static_cast<double>(gya);
            if (x < ac.min_x) ac.min_x = x;
            if (x > ac.max_x) ac.max_x = x;
            if (y < ac.min_y) ac.min_y = y;
            if (y > ac.max_y) ac.max_y = y;
            ac.bucket_has_a[static_cast<std::size_t>(bid)] = 1u;
        }
        if (gm_ab >= g_min) {
            const float ratio = dt / gm_ab;
            if (gm_a < g_min && gm_b >= g_min && ratio >= 0.35f) {
                ++ac.st.n_new_edge_changed;
            }
            ratios[static_cast<std::size_t>(ac.n_ab++)] = ratio;
            const int bin = std::clamp(static_cast<int>(ratio * 100.0f + 0.5f), 0, 255);
            auto& cnt = bcnt[static_cast<std::size_t>(bid)];
            if (cnt < 65000) {
                ++bhist[static_cast<std::size_t>(bid)][static_cast<std::size_t>(bin)];
                ++cnt;
            }
        }
    };

    for (int y = 1; y < kWorkH - 1; ++y) {
        const int row_m = (y - 1) * kWorkW;
        const int row_0 = y * kWorkW;
        const int row_p = (y + 1) * kWorkW;
        const int by = std::clamp((y - 1) * kBucketRows / (kWorkH - 2), 0, kBucketRows - 1);
        for (int x = 1; x < kWorkW - 1; ++x) {
            const std::size_t idx = static_cast<std::size_t>(row_0 + x);
            const bool in_main = (mask_main[idx] != 0u);
            const bool in_far = compute_far && (mask_far[idx] != 0u);
            if (!in_main && !in_far) continue;

            const float gxa = 0.5f * (ga[static_cast<std::size_t>(row_0 + x + 1)] -
                                      ga[static_cast<std::size_t>(row_0 + x - 1)]);
            const float gya = 0.5f * (ga[static_cast<std::size_t>(row_p + x)] -
                                      ga[static_cast<std::size_t>(row_m + x)]);
            const float gxb = 0.5f * (gb[static_cast<std::size_t>(row_0 + x + 1)] -
                                      gb[static_cast<std::size_t>(row_0 + x - 1)]);
            const float gyb = 0.5f * (gb[static_cast<std::size_t>(row_p + x)] -
                                      gb[static_cast<std::size_t>(row_m + x)]);
            const float sq_a = gxa * gxa + gya * gya;
            const float sq_b = gxb * gxb + gyb * gyb;
            if (sq_a < g_min_sq && sq_b < g_min_sq) continue;

            const float gm_a = (sq_a >= g_min_sq) ? std::sqrt(sq_a) : 0.0f;
            const float gm_b = (sq_b >= g_min_sq) ? std::sqrt(sq_b) : 0.0f;
            const float gm_ab = std::max(gm_a, gm_b);
            const float dt = std::abs(gb[idx] - ga[idx]);
            const int bx = std::clamp((x - 1) * kBucketCols / (kWorkW - 2), 0, kBucketCols - 1);
            const int bid = by * kBucketCols + bx;

            if (in_main) {
                push_sample(ac_main, ws.global_ratios, ws.bucket_hist, ws.bucket_cnt,
                            x, y, bid, gxa, gya, gm_a, gm_b, gm_ab, dt);
            }
            if (in_far) {
                push_sample(ac_far, ws.far_global_ratios, ws.far_bucket_hist, ws.far_bucket_cnt,
                            x, y, bid, gxa, gya, gm_a, gm_b, gm_ab, dt);
            }
        }
    }

    finalize_channel_stats(ac_main, ws.global_ratios, ws.bucket_hist, ws.bucket_cnt, cfg);
    out_main = ac_main.st;
    if (compute_far) {
        finalize_channel_stats(ac_far, ws.far_global_ratios, ws.far_bucket_hist, ws.far_bucket_cnt, cfg);
        out_far = ac_far.st;
    } else {
        out_far = {};
    }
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
    return search_highpass_zncc_roi(ha, hb, mask, 12, 20, 308, 170, max_shift, max_shift, 140);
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
    // Anchor 内容哈希缓存复用：仅当两帧指纹不同 (ah != ch) 且锚帧命中 2-槽缓存时跳过锚帧重复降采样；
    // 当前帧 cur_frame 永远实时降采样并顺手写入另一缓存槽供下一拍滚动复用，彻底杜绝局部微小变化漏检！
    const std::uint64_t anchor_hash = compute_frame_luma_cache_hash(anchor_frame);
    const std::uint64_t cur_hash = compute_frame_luma_cache_hash(cur_frame);
    int anchor_slot = -1;
    if (anchor_hash != 0u && anchor_hash != cur_hash) {
        if (ws.gray_cache_hash[0] == anchor_hash) {
            anchor_slot = 0;
        } else if (ws.gray_cache_hash[1] == anchor_hash) {
            anchor_slot = 1;
        }
    }
    if (anchor_slot >= 0) {
        ws.ga = ws.gray_cache_buf[static_cast<std::size_t>(anchor_slot)];
    } else {
        downsample_area_gray_320x180(anchor_frame, ws.ga);
        if (anchor_hash != 0u) {
            anchor_slot = ws.gray_cache_next & 1;
            ws.gray_cache_next ^= 1;
            ws.gray_cache_hash[static_cast<std::size_t>(anchor_slot)] = anchor_hash;
            ws.gray_cache_buf[static_cast<std::size_t>(anchor_slot)] = ws.ga;
        }
    }
    downsample_area_gray_320x180(cur_frame, ws.gb);
    if (cur_hash != 0u && cur_hash != anchor_hash) {
        const int cur_slot = (anchor_slot >= 0) ? (anchor_slot ^ 1) : (ws.gray_cache_next & 1);
        ws.gray_cache_hash[static_cast<std::size_t>(cur_slot)] = cur_hash;
        ws.gray_cache_buf[static_cast<std::size_t>(cur_slot)] = ws.gb;
        ws.gray_cache_next = cur_slot ^ 1;
    }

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
        for (int y = 14; y < 172; y += 2) {
            const int base = y * kWorkW;
            for (int x = 10; x < 310; x += 2) {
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

    // Layer 1：单趟融合提取全视场主通道 + 四向周边参照环统计（零重复梯度计算，无 HSV 蓝水误挖）。
    ChannelStats main_st{};
    ChannelStats far_st{};
    extract_dual_channel_stats(
        ws.ga, ws.gb, ws.mask_main, ws.mask_far, cfg.enable_far_band, cfg, ws, main_st, far_st);
    out.main_observable = main_st.observable;
    out.support_pixels = main_st.n_supp_a;
    out.active_buckets = main_st.active_buckets;
    out.moving_buckets = main_st.moving_buckets;
    out.lambda_min = main_st.lambda_min;
    out.span_px_320 = main_st.span_px;
    out.r_edge = main_st.r_edge;
    out.r_edge_global = main_st.r_edge_global;
    if (cfg.enable_far_band) {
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

    // 主通道未满足全屏分布式门槛时：在不动视角前提下，尝试追踪屏幕任意非 HUD 角落里的稀疏 2D 刚体地标
    // （如纯白雪地仅在画面左/右/上/下边缘露出的 1 棵树、屋檐、石头、灯柱或路缘拐角）。
    if (!main_st.observable) {
        const int bbox_w = main_st.supp_x1 - main_st.supp_x0;
        const int bbox_h = main_st.supp_y1 - main_st.supp_y0;
        if (main_st.n_supp_a >= 28 && main_st.lambda_min >= cfg.min_lambda_min &&
            bbox_w >= 6 && bbox_h >= 6) {
            compute_highpass_5x5(ws.ga, ws.blur_tmp, ws.ha);
            compute_highpass_5x5(ws.gb, ws.blur_tmp, ws.hb);
            const int pad = std::clamp(cfg.zncc_max_shift_320, 12, 24);
            const int lx0 = std::clamp(main_st.supp_x0 - pad, 4, kWorkW - 24);
            const int ly0 = std::clamp(main_st.supp_y0 - pad, 4, kWorkH - 24);
            const int lx1 = std::clamp(main_st.supp_x1 + pad + 1, lx0 + 20, kWorkW - 4);
            const int ly1 = std::clamp(main_st.supp_y1 + pad + 1, ly0 + 20, kWorkH - 4);
            const ZnccPeakResult lzncc = search_highpass_zncc_roi(
                ws.ha, ws.hb, ws.mask_main, lx0, ly0, lx1, ly1, cfg.zncc_max_shift_320, cfg.zncc_max_shift_320, 36);
            out.zncc_dx_720 = lzncc.dx_720;
            out.zncc_dy_720 = lzncc.dy_720;
            out.zncc_r0 = lzncc.r0;
            out.zncc_r1 = lzncc.r1;
            out.zncc_r2 = lzncc.r2;
            const double ldisp = std::hypot(lzncc.dx_720, lzncc.dy_720);
            const double lmargin = lzncc.r1 - std::max(0.0, lzncc.r2);
            if (ldisp >= 6.0 && lzncc.r1 >= 0.60 &&
                (lmargin >= 0.12 || (lzncc.r1 - std::max(0.0, lzncc.r0)) >= 0.08)) {
                out.verdict = MotionVerdict::ConfirmedMoving;
                out.used_sparse_landmark = true;
                return out;
            }
            const double local_self_r =
                check_self_periodicity(ws.ha, ws.mask_main, lx0, ly0, lx1, ly1, 36);
            out.self_periodicity_r = local_self_r;
            const bool far_contradicts_sparse =
                cfg.enable_far_band && (far_st.n_supp_a >= 32) && (far_st.r_edge >= 0.35);
            if (local_self_r < 0.68 && ldisp <= 4.0 && lzncc.r0 >= 0.78 &&
                lmargin >= 0.14 && main_st.r_edge_global < 0.16 && !far_contradicts_sparse) {
                out.verdict = MotionVerdict::ConfirmedStationary;
                out.used_sparse_landmark = true;
                return out;
            }
        }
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
    const double self_r = check_self_periodicity(ws.ha, ws.mask_main, 16, 24, 304, 168, 140);
    out.self_periodicity_r = self_r;
    if (self_r >= cfg.self_periodic_thresh) {
        double best_non_periodic_self = 1.0;
        if (cfg.enable_far_band && far_st.n_supp_a >= 40) {
            // 四向周边带（顶 / 左 / 右 / 底前景）各自独立核验非周期性：
            // 只要任意 1 条边带存在非周期刚体地标，就不被其余 3 条周期地砖边稀释！
            struct PeriphZone {
                int x0, y0, x1, y1, msx, msy;
            };
            const int ms = cfg.zncc_max_shift_320;
            const std::array<PeriphZone, 4> zones = {{
                {6, 14, 314, 50, ms, 8},
                {6, 22, 68, 168, 12, ms},
                {226, 22, 314, 168, 12, ms},
                {80, 140, 240, 174, ms, 8},
            }};
            for (const auto& z : zones) {
                const double z_self = check_self_periodicity(ws.ha, ws.mask_far, z.x0, z.y0, z.x1, z.y1, 40);
                if (z_self < -1.5) continue; // 该边带有效采样点不足
                if (z_self < best_non_periodic_self) best_non_periodic_self = z_self;
                if (z_self >= 0.70) continue; // 该边带本身呈强周期，不可作为非周期参照
                const ZnccPeakResult z_zncc = search_highpass_zncc_roi(
                    ws.ha, ws.hb, ws.mask_far, z.x0, z.y0, z.x1, z.y1, z.msx, z.msy, 40);
                if (z_zncc.r1 <= -1.5) continue;
                const double z_disp = std::hypot(z_zncc.dx_720, z_zncc.dy_720);
                const double z_margin = z_zncc.r1 - std::max(0.0, z_zncc.r2);
                if (z_disp >= 6.0 && z_zncc.r1 >= 0.55 &&
                    (z_margin >= 0.10 || (z_zncc.r1 - std::max(0.0, z_zncc.r0)) >= 0.06)) {
                    out.far_self_periodicity_r = z_self;
                    out.verdict = MotionVerdict::ConfirmedMoving;
                    out.used_far_band_veto = true;
                    return out;
                }
                if (z_disp <= 4.0 && z_zncc.r0 >= cfg.zncc_origin_r0_min &&
                    z_margin >= cfg.zncc_origin_margin_min && far_st.r_edge < 0.16) {
                    far_vouched_stationary = true;
                }
            }
        }
        out.far_self_periodicity_r = best_non_periodic_self;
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
