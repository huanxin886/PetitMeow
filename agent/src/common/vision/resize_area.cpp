#include "petit/common/vision/resize_area.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <utility>
#include <vector>

#if defined(__ARM_NEON) || defined(__aarch64__)
#include <arm_neon.h>
#define PETIT_HAS_NEON 1
#else
#define PETIT_HAS_NEON 0
#endif

namespace petit::common {

namespace {

struct AreaSpansQ15 {
    std::vector<int> start;
    std::vector<int> offset;
    std::vector<std::uint16_t> weights;
};

constexpr std::uint32_t kAreaQ15Scale = 32768u;

// 预计算扁平 Q15 覆盖权重表：使用累积误差扩散量化，保证任意缩比下每段权重严格非负且总和恒等于 32768。
AreaSpansQ15 build_area_spans_q15(int src_len, int dst_len, double scale) {
    AreaSpansQ15 table;
    table.start.resize(static_cast<std::size_t>(dst_len));
    table.offset.resize(static_cast<std::size_t>(dst_len + 1));
    table.weights.reserve(static_cast<std::size_t>(dst_len) *
                          static_cast<std::size_t>(std::max(2, static_cast<int>(std::ceil(scale)) + 2)));

    std::vector<double> tmp_w;
    int running_off = 0;
    for (int i = 0; i < dst_len; ++i) {
        const double f0 = static_cast<double>(i) * scale;
        const double f1 = std::min(static_cast<double>(src_len), static_cast<double>(i + 1) * scale);
        const int s0 = std::clamp(static_cast<int>(std::floor(f0)), 0, src_len - 1);
        const int s1 = std::clamp(static_cast<int>(std::ceil(f1)), s0 + 1, src_len);

        table.start[static_cast<std::size_t>(i)] = s0;
        table.offset[static_cast<std::size_t>(i)] = running_off;

        const int count = s1 - s0;
        tmp_w.resize(static_cast<std::size_t>(count));
        double wsum = 0.0;
        for (int j = 0; j < count; ++j) {
            const double s = static_cast<double>(s0 + j);
            const double ov = std::min(f1, s + 1.0) - std::max(f0, s);
            const double w = std::max(0.0, ov);
            tmp_w[static_cast<std::size_t>(j)] = w;
            wsum += w;
        }
        if (wsum > 0.0) {
            const double inv_wsum = static_cast<double>(kAreaQ15Scale) / wsum;
            double cum = 0.0;
            int prev_q = 0;
            for (int j = 0; j < count; ++j) {
                cum += tmp_w[static_cast<std::size_t>(j)] * inv_wsum;
                const int cur_q = (j + 1 == count)
                                      ? static_cast<int>(kAreaQ15Scale)
                                      : std::clamp(static_cast<int>(std::lround(cum)), prev_q,
                                                   static_cast<int>(kAreaQ15Scale));
                table.weights.push_back(static_cast<std::uint16_t>(cur_q - prev_q));
                prev_q = cur_q;
            }
        } else {
            table.weights.push_back(static_cast<std::uint16_t>(kAreaQ15Scale));
            for (int j = 1; j < count; ++j) {
                table.weights.push_back(0u);
            }
        }
        running_off += count;
    }
    table.offset[static_cast<std::size_t>(dst_len)] = running_off;
    return table;
}

void area_horiz_1x_q7(const std::uint8_t* src, std::uint16_t* dst, int elems) {
    int i = 0;
#if PETIT_HAS_NEON
    for (; i + 16 <= elems; i += 16) {
        const uint8x16_t v = vld1q_u8(src + i);
        const uint16x8_t lo = vshlq_n_u16(vmovl_u8(vget_low_u8(v)), 7);
        const uint16x8_t hi = vshlq_n_u16(vmovl_u8(vget_high_u8(v)), 7);
        vst1q_u16(dst + i, lo);
        vst1q_u16(dst + i + 8, hi);
    }
#endif
    for (; i < elems; ++i) {
        dst[i] = static_cast<std::uint16_t>(static_cast<std::uint16_t>(src[i]) << 7);
    }
}

// 水平精确 2x 面积均值到 Q7：(p0 + p1) << 6 == ((p0 + p1) / 2) * 128，零乘法零除法。
void area_horiz_2x_q7(const std::uint8_t* src, std::uint16_t* dst, int dst_w, int c) {
    int x = 0;
    if (c == 3) {
#if PETIT_HAS_NEON
        for (; x + 8 <= dst_w; x += 8) {
            const uint8x16x3_t v = vld3q_u8(src + x * 6);
            uint16x8x3_t out;
            out.val[0] = vshlq_n_u16(vpaddlq_u8(v.val[0]), 6);
            out.val[1] = vshlq_n_u16(vpaddlq_u8(v.val[1]), 6);
            out.val[2] = vshlq_n_u16(vpaddlq_u8(v.val[2]), 6);
            vst3q_u16(dst + x * 3, out);
        }
#endif
        for (; x < dst_w; ++x) {
            const std::uint8_t* p = src + x * 6;
            std::uint16_t* d = dst + x * 3;
            d[0] = static_cast<std::uint16_t>((static_cast<std::uint32_t>(p[0]) + p[3]) << 6);
            d[1] = static_cast<std::uint16_t>((static_cast<std::uint32_t>(p[1]) + p[4]) << 6);
            d[2] = static_cast<std::uint16_t>((static_cast<std::uint32_t>(p[2]) + p[5]) << 6);
        }
        return;
    }
    if (c == 1) {
#if PETIT_HAS_NEON
        for (; x + 8 <= dst_w; x += 8) {
            const uint8x16_t v = vld1q_u8(src + x * 2);
            vst1q_u16(dst + x, vshlq_n_u16(vpaddlq_u8(v), 6));
        }
#endif
        for (; x < dst_w; ++x) {
            dst[x] = static_cast<std::uint16_t>(
                (static_cast<std::uint32_t>(src[x * 2]) + src[x * 2 + 1]) << 6);
        }
        return;
    }
    if (c == 4) {
#if PETIT_HAS_NEON
        for (; x + 8 <= dst_w; x += 8) {
            const uint8x16x4_t v = vld4q_u8(src + x * 8);
            uint16x8x4_t out;
            out.val[0] = vshlq_n_u16(vpaddlq_u8(v.val[0]), 6);
            out.val[1] = vshlq_n_u16(vpaddlq_u8(v.val[1]), 6);
            out.val[2] = vshlq_n_u16(vpaddlq_u8(v.val[2]), 6);
            out.val[3] = vshlq_n_u16(vpaddlq_u8(v.val[3]), 6);
            vst4q_u16(dst + x * 4, out);
        }
#endif
        for (; x < dst_w; ++x) {
            const std::uint8_t* p = src + x * 8;
            std::uint16_t* d = dst + x * 4;
            d[0] = static_cast<std::uint16_t>((static_cast<std::uint32_t>(p[0]) + p[4]) << 6);
            d[1] = static_cast<std::uint16_t>((static_cast<std::uint32_t>(p[1]) + p[5]) << 6);
            d[2] = static_cast<std::uint16_t>((static_cast<std::uint32_t>(p[2]) + p[6]) << 6);
            d[3] = static_cast<std::uint16_t>((static_cast<std::uint32_t>(p[3]) + p[7]) << 6);
        }
        return;
    }
    for (; x < dst_w; ++x) {
        const std::uint8_t* p = src + x * 2 * c;
        std::uint16_t* d = dst + x * c;
        for (int k = 0; k < c; ++k) {
            d[k] = static_cast<std::uint16_t>((static_cast<std::uint32_t>(p[k]) + p[c + k]) << 6);
        }
    }
}

// 水平精确 4x 面积均值到 Q7（命中 1280->320 分割模型预处理）：(sum4) << 5 零乘零除。
void area_horiz_4x_q7(const std::uint8_t* src, std::uint16_t* dst, int dst_w, int c) {
    int x = 0;
    if (c == 3) {
#if PETIT_HAS_NEON
        for (; x + 4 <= dst_w; x += 4) {
            const uint8x16x3_t v = vld3q_u8(src + x * 12);
            uint16x4x3_t out;
            out.val[0] = vshl_n_u16(vmovn_u32(vpaddlq_u16(vpaddlq_u8(v.val[0]))), 5);
            out.val[1] = vshl_n_u16(vmovn_u32(vpaddlq_u16(vpaddlq_u8(v.val[1]))), 5);
            out.val[2] = vshl_n_u16(vmovn_u32(vpaddlq_u16(vpaddlq_u8(v.val[2]))), 5);
            vst3_u16(dst + x * 3, out);
        }
#endif
        for (; x < dst_w; ++x) {
            const std::uint8_t* p = src + x * 12;
            std::uint16_t* d = dst + x * 3;
            d[0] = static_cast<std::uint16_t>(
                (static_cast<std::uint32_t>(p[0]) + p[3] + p[6] + p[9]) << 5);
            d[1] = static_cast<std::uint16_t>(
                (static_cast<std::uint32_t>(p[1]) + p[4] + p[7] + p[10]) << 5);
            d[2] = static_cast<std::uint16_t>(
                (static_cast<std::uint32_t>(p[2]) + p[5] + p[8] + p[11]) << 5);
        }
        return;
    }
    if (c == 1) {
#if PETIT_HAS_NEON
        for (; x + 4 <= dst_w; x += 4) {
            const uint8x16_t v = vld1q_u8(src + x * 4);
            vst1_u16(dst + x, vshl_n_u16(vmovn_u32(vpaddlq_u16(vpaddlq_u8(v))), 5));
        }
#endif
        for (; x < dst_w; ++x) {
            const std::uint8_t* p = src + x * 4;
            dst[x] = static_cast<std::uint16_t>(
                (static_cast<std::uint32_t>(p[0]) + p[1] + p[2] + p[3]) << 5);
        }
        return;
    }
    if (c == 4) {
#if PETIT_HAS_NEON
        for (; x + 4 <= dst_w; x += 4) {
            const uint8x16x4_t v = vld4q_u8(src + x * 16);
            uint16x4x4_t out;
            out.val[0] = vshl_n_u16(vmovn_u32(vpaddlq_u16(vpaddlq_u8(v.val[0]))), 5);
            out.val[1] = vshl_n_u16(vmovn_u32(vpaddlq_u16(vpaddlq_u8(v.val[1]))), 5);
            out.val[2] = vshl_n_u16(vmovn_u32(vpaddlq_u16(vpaddlq_u8(v.val[2]))), 5);
            out.val[3] = vshl_n_u16(vmovn_u32(vpaddlq_u16(vpaddlq_u8(v.val[3]))), 5);
            vst4_u16(dst + x * 4, out);
        }
#endif
        for (; x < dst_w; ++x) {
            const std::uint8_t* p = src + x * 16;
            std::uint16_t* d = dst + x * 4;
            d[0] = static_cast<std::uint16_t>(
                (static_cast<std::uint32_t>(p[0]) + p[4] + p[8] + p[12]) << 5);
            d[1] = static_cast<std::uint16_t>(
                (static_cast<std::uint32_t>(p[1]) + p[5] + p[9] + p[13]) << 5);
            d[2] = static_cast<std::uint16_t>(
                (static_cast<std::uint32_t>(p[2]) + p[6] + p[10] + p[14]) << 5);
            d[3] = static_cast<std::uint16_t>(
                (static_cast<std::uint32_t>(p[3]) + p[7] + p[11] + p[15]) << 5);
        }
        return;
    }
    for (; x < dst_w; ++x) {
        const std::uint8_t* p = src + x * 4 * c;
        std::uint16_t* d = dst + x * c;
        for (int k = 0; k < c; ++k) {
            d[k] = static_cast<std::uint16_t>(
                (static_cast<std::uint32_t>(p[k]) + p[c + k] + p[2 * c + k] + p[3 * c + k]) << 5);
        }
    }
}

void area_horiz_general_q7(const std::uint8_t* src,
                           std::uint16_t* dst,
                           int dst_w,
                           int c,
                           const AreaSpansQ15& x_spans) {
    const int* starts = x_spans.start.data();
    const int* offsets = x_spans.offset.data();
    const std::uint16_t* weights = x_spans.weights.data();
    if (c == 3) {
        for (int x = 0; x < dst_w; ++x) {
            const int off0 = offsets[x];
            const int off1 = offsets[x + 1];
            const std::uint8_t* p = src + starts[x] * 3;
            std::uint32_t b = 128u;
            std::uint32_t g = 128u;
            std::uint32_t r = 128u;
            for (int j = off0; j < off1; ++j) {
                const std::uint32_t w = weights[j];
                b += static_cast<std::uint32_t>(p[0]) * w;
                g += static_cast<std::uint32_t>(p[1]) * w;
                r += static_cast<std::uint32_t>(p[2]) * w;
                p += 3;
            }
            dst[x * 3 + 0] = static_cast<std::uint16_t>(b >> 8);
            dst[x * 3 + 1] = static_cast<std::uint16_t>(g >> 8);
            dst[x * 3 + 2] = static_cast<std::uint16_t>(r >> 8);
        }
        return;
    }
    if (c == 1) {
        for (int x = 0; x < dst_w; ++x) {
            const int off0 = offsets[x];
            const int off1 = offsets[x + 1];
            const std::uint8_t* p = src + starts[x];
            std::uint32_t acc = 128u;
            for (int j = off0; j < off1; ++j) {
                acc += static_cast<std::uint32_t>(*p++) * weights[j];
            }
            dst[x] = static_cast<std::uint16_t>(acc >> 8);
        }
        return;
    }
    if (c == 4) {
        for (int x = 0; x < dst_w; ++x) {
            const int off0 = offsets[x];
            const int off1 = offsets[x + 1];
            const std::uint8_t* p = src + starts[x] * 4;
            std::uint32_t a0 = 128u, a1 = 128u, a2 = 128u, a3 = 128u;
            for (int j = off0; j < off1; ++j) {
                const std::uint32_t w = weights[j];
                a0 += static_cast<std::uint32_t>(p[0]) * w;
                a1 += static_cast<std::uint32_t>(p[1]) * w;
                a2 += static_cast<std::uint32_t>(p[2]) * w;
                a3 += static_cast<std::uint32_t>(p[3]) * w;
                p += 4;
            }
            dst[x * 4 + 0] = static_cast<std::uint16_t>(a0 >> 8);
            dst[x * 4 + 1] = static_cast<std::uint16_t>(a1 >> 8);
            dst[x * 4 + 2] = static_cast<std::uint16_t>(a2 >> 8);
            dst[x * 4 + 3] = static_cast<std::uint16_t>(a3 >> 8);
        }
        return;
    }
    std::vector<std::uint32_t> acc(static_cast<std::size_t>(c), 128u);
    for (int x = 0; x < dst_w; ++x) {
        const int off0 = offsets[x];
        const int off1 = offsets[x + 1];
        const std::uint8_t* p = src + starts[x] * c;
        std::fill(acc.begin(), acc.end(), 128u);
        for (int j = off0; j < off1; ++j) {
            const std::uint32_t w = weights[j];
            for (int k = 0; k < c; ++k) {
                acc[static_cast<std::size_t>(k)] += static_cast<std::uint32_t>(p[k]) * w;
            }
            p += c;
        }
        for (int k = 0; k < c; ++k) {
            dst[x * c + k] = static_cast<std::uint16_t>(acc[static_cast<std::size_t>(k)] >> 8);
        }
    }
}

void area_vert_init_q22(std::uint32_t* acc, const std::uint16_t* hrow, std::uint16_t wy, int elems) {
    constexpr std::uint32_t kRoundHalf = 1u << 21;
    int i = 0;
#if PETIT_HAS_NEON
    const uint32x4_t vround = vdupq_n_u32(kRoundHalf);
    for (; i + 8 <= elems; i += 8) {
        const uint16x8_t h = vld1q_u16(hrow + i);
        const uint32x4_t lo = vmlal_n_u16(vround, vget_low_u16(h), wy);
        const uint32x4_t hi = vmlal_n_u16(vround, vget_high_u16(h), wy);
        vst1q_u32(acc + i, lo);
        vst1q_u32(acc + i + 4, hi);
    }
#endif
    const std::uint32_t w32 = wy;
    for (; i < elems; ++i) {
        acc[i] = kRoundHalf + static_cast<std::uint32_t>(hrow[i]) * w32;
    }
}

void area_vert_accum_q22(std::uint32_t* acc, const std::uint16_t* hrow, std::uint16_t wy, int elems) {
    int i = 0;
#if PETIT_HAS_NEON
    for (; i + 8 <= elems; i += 8) {
        const uint16x8_t h = vld1q_u16(hrow + i);
        uint32x4_t lo = vld1q_u32(acc + i);
        uint32x4_t hi = vld1q_u32(acc + i + 4);
        lo = vmlal_n_u16(lo, vget_low_u16(h), wy);
        hi = vmlal_n_u16(hi, vget_high_u16(h), wy);
        vst1q_u32(acc + i, lo);
        vst1q_u32(acc + i + 4, hi);
    }
#endif
    const std::uint32_t w32 = wy;
    for (; i < elems; ++i) {
        acc[i] += static_cast<std::uint32_t>(hrow[i]) * w32;
    }
}

void area_vert_pack_u8(const std::uint32_t* acc, std::uint8_t* dst, int elems) {
    int i = 0;
#if PETIT_HAS_NEON
    for (; i + 8 <= elems; i += 8) {
        const uint32x4_t lo32 = vld1q_u32(acc + i);
        const uint32x4_t hi32 = vld1q_u32(acc + i + 4);
        const uint16x8_t packed16 = vcombine_u16(vshrn_n_u32(lo32, 16), vshrn_n_u32(hi32, 16));
        const uint16x8_t shifted = vshrq_n_u16(packed16, 6);
        vst1_u8(dst + i, vqmovn_u16(shifted));
    }
#endif
    for (; i < elems; ++i) {
        const std::uint32_t v = acc[i] >> 22;
        dst[i] = static_cast<std::uint8_t>(v > 255u ? 255u : v);
    }
}

} // namespace

bool resize_area_u8(const std::uint8_t* src,
                    int src_w,
                    int src_h,
                    int src_stride,
                    int channels,
                    std::uint8_t* dst,
                    int dst_w,
                    int dst_h,
                    int dst_stride) {
    if (src == nullptr || dst == nullptr || src_w <= 0 || src_h <= 0 ||
        dst_w <= 0 || dst_h <= 0 || channels <= 0) {
        return false;
    }
    const std::int64_t src_row_min = static_cast<std::int64_t>(src_w) * static_cast<std::int64_t>(channels);
    const std::int64_t dst_row_min = static_cast<std::int64_t>(dst_w) * static_cast<std::int64_t>(channels);
    const std::int64_t int_max64 = static_cast<std::int64_t>(std::numeric_limits<int>::max());
    if (src_row_min > int_max64 || dst_row_min > int_max64 ||
        static_cast<std::int64_t>(src_stride) < src_row_min ||
        static_cast<std::int64_t>(dst_stride) < dst_row_min) {
        return false;
    }

    const double sx = static_cast<double>(src_w) / static_cast<double>(dst_w);
    const double sy = static_cast<double>(src_h) / static_cast<double>(dst_h);

    enum class HorizMode { General, Exact1x, Exact2x, Exact4x };
    HorizMode hmode = HorizMode::General;
    const std::int64_t src_w64 = static_cast<std::int64_t>(src_w);
    const std::int64_t dst_w64 = static_cast<std::int64_t>(dst_w);
    if (src_w64 == dst_w64) {
        hmode = HorizMode::Exact1x;
    } else if (src_w64 == dst_w64 * 2LL) {
        hmode = HorizMode::Exact2x;
    } else if (src_w64 == dst_w64 * 4LL) {
        hmode = HorizMode::Exact4x;
    }

    AreaSpansQ15 x_spans;
    if (hmode == HorizMode::General) {
        x_spans = build_area_spans_q15(src_w, dst_w, sx);
    }
    const AreaSpansQ15 y_spans = build_area_spans_q15(src_h, dst_h, sy);

    const int row_elems = static_cast<int>(dst_row_min);
    std::vector<std::uint16_t> hrow_a(static_cast<std::size_t>(row_elems));
    std::vector<std::uint16_t> hrow_b(static_cast<std::size_t>(row_elems));
    std::vector<std::uint32_t> acc_row(static_cast<std::size_t>(row_elems));

    std::uint16_t* cached_buf = hrow_a.data();
    std::uint16_t* work_buf = hrow_b.data();
    int cached_sy = -1;

    auto compute_horiz = [&](int sy_idx, std::uint16_t* out_buf) {
        const std::uint8_t* srow = src + static_cast<std::size_t>(sy_idx) * static_cast<std::size_t>(src_stride);
        switch (hmode) {
        case HorizMode::Exact1x:
            area_horiz_1x_q7(srow, out_buf, row_elems);
            break;
        case HorizMode::Exact2x:
            area_horiz_2x_q7(srow, out_buf, dst_w, channels);
            break;
        case HorizMode::Exact4x:
            area_horiz_4x_q7(srow, out_buf, dst_w, channels);
            break;
        case HorizMode::General:
            area_horiz_general_q7(srow, out_buf, dst_w, channels, x_spans);
            break;
        }
    };

    for (int y = 0; y < dst_h; ++y) {
        const int sy0 = y_spans.start[static_cast<std::size_t>(y)];
        const int off0 = y_spans.offset[static_cast<std::size_t>(y)];
        const int off1 = y_spans.offset[static_cast<std::size_t>(y + 1)];
        const int span_len = off1 - off0;

        bool first_term = true;
        for (int j = 0; j < span_len; ++j) {
            const std::uint16_t wy = y_spans.weights[static_cast<std::size_t>(off0 + j)];
            if (wy == 0u) {
                continue;
            }
            const int sy_idx = sy0 + j;
            const std::uint16_t* hptr = nullptr;
            if (sy_idx == cached_sy) {
                hptr = cached_buf;
            } else {
                compute_horiz(sy_idx, work_buf);
                hptr = work_buf;
                // 末行最可能被下一输出行共享，O(1) 交换指针保留单行 L1 缓存。
                if (j + 1 == span_len) {
                    std::swap(cached_buf, work_buf);
                    cached_sy = sy_idx;
                }
            }
            if (first_term) {
                area_vert_init_q22(acc_row.data(), hptr, wy, row_elems);
                first_term = false;
            } else {
                area_vert_accum_q22(acc_row.data(), hptr, wy, row_elems);
            }
        }
        std::uint8_t* drow = dst + static_cast<std::size_t>(y) * static_cast<std::size_t>(dst_stride);
        area_vert_pack_u8(acc_row.data(), drow, row_elems);
    }
    return true;
}

} // namespace petit::common
