#include "petit/redline_detector.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <vector>

#include "petit/common/math/angle.hpp"
#include "petit/common/math/stats.hpp"

namespace petit {

namespace {

using common::kPi;

inline int tension_level_rank(LineTensionLevel level) noexcept {
    switch (level) {
    case LineTensionLevel::RedDanger: return 3;
    case LineTensionLevel::YellowCaution: return 2;
    case LineTensionLevel::WhiteSafe: return 1;
    case LineTensionLevel::None: return 0;
    }
    return 0;
}

inline bool is_red_pixel_hsv(std::uint8_t h,
                             std::uint8_t s,
                             std::uint8_t v,
                             IlluminantCast cast,
                             bool is_sunset) {
    if (is_sunset) {
        // 强日落/黄昏收紧阈值：抑制橘红海面与粉紫夕阳沙滩反光，同时保留高饱和红线。
        const bool high_vivid = (h >= 166 && h <= 179 && s >= 115 && v >= 150);
        const bool pure_vivid = (h <= 2 && s >= 130 && v >= 155);
        const bool warm_vivid = (h >= 3 && h <= 8 && s >= 185 && v >= 175);
        return high_vivid || pure_vivid || warm_vivid;
    }
    if (cast == IlluminantCast::DarkNight) {
        // 暗夜放宽低亮度 V 下限，避免深蓝夜水背景上的暗红拉扯线被 V>=140 漏检。
        const bool high_vivid = (h >= 165 && h <= 179 && s >= 105 && v >= 105);
        const bool pure_vivid = (h <= 3 && s >= 120 && v >= 110);
        const bool warm_vivid = (h >= 4 && h <= 8 && s >= 170 && v >= 135);
        const bool high_aa = (h >= 170 && h <= 179 && s >= 75 && v >= 125);
        const bool cool_pink = (h >= 150 && h <= 165 && s >= 85 && v >= 115);
        return high_vivid || pure_vivid || warm_vivid || high_aa || cool_pink;
    }
    if (cast == IlluminantCast::CoolTwilight) {
        // 冷色暮光/拂晓适度下探 V 下限，兼顾蓝灰水面对比度。
        const bool high_vivid = (h >= 166 && h <= 179 && s >= 108 && v >= 125);
        const bool pure_vivid = (h <= 2 && s >= 125 && v >= 135);
        const bool warm_vivid = (h >= 3 && h <= 8 && s >= 180 && v >= 165);
        const bool high_aa = (h >= 170 && h <= 179 && s >= 75 && v >= 150);
        const bool pure_aa = (h <= 2 && s >= 95 && v >= 165);
        const bool cool_pink = (h >= 150 && h <= 165 && s >= 85 && v >= 135);
        return high_vivid || pure_vivid || warm_vivid || high_aa || pure_aa || cool_pink;
    }
    // 早晨/白天：同步电脑端 MaaPetit 双层红线掩膜 + 冷水抗锯齿粉红兼容（S>=85, V>=150 拦截夕阳粉沙滩 S≈73）。
    const bool high_vivid = (h >= 166 && h <= 179 && s >= 110 && v >= 140);
    const bool pure_vivid = (h <= 2 && s >= 130 && v >= 150);
    const bool warm_vivid = (h >= 3 && h <= 8 && s >= 185 && v >= 180);
    const bool high_aa = (h >= 170 && h <= 179 && s >= 75 && v >= 165);
    const bool pure_aa = (h <= 2 && s >= 95 && v >= 180);
    const bool cool_pink = (h >= 150 && h <= 165 && s >= 85 && v >= 150);
    return high_vivid || pure_vivid || warm_vivid || high_aa || pure_aa || cool_pink;
}

// 线程局部可复用工作区：消除 26 FPS 红线检测每帧重复分配大块 int16 / uint8 临时数组。
// Tier 1 与 Tier 2 在同一调用链上顺序执行、不重入，多线程各自持有独立 scratch，零锁零竞态。
struct RedlineScratch {
    std::vector<std::int16_t> morph_row_g;
    std::vector<std::int16_t> morph_row_h;
    std::vector<std::int16_t> morph_g_cur;
    std::vector<std::int16_t> morph_h_cur;
    std::vector<std::int16_t> morph_h_prev;

    std::vector<std::int16_t> r_plane;
    std::vector<std::int16_t> buf_a;
    std::vector<std::int16_t> buf_b;
    std::vector<std::int16_t> buf_c;
    std::vector<std::uint8_t> small_mask_buf;

    std::vector<std::int16_t> redness;
    std::vector<std::int16_t> tophat;
    std::vector<std::uint8_t> red_mask_buf;
    std::vector<Point> red_pts;
};

RedlineScratch& get_redline_scratch() noexcept {
    thread_local RedlineScratch scratch;
    return scratch;
}

inline double median_upto3(const std::array<double, 3>& a, int n) noexcept {
    if (n <= 0) {
        return 0.0;
    }
    if (n == 1) {
        return a[0];
    }
    if (n == 2) {
        return 0.5 * (a[0] + a[1]);
    }
    double x = a[0];
    double y = a[1];
    double z = a[2];
    if (x > y) std::swap(x, y);
    if (y > z) std::swap(y, z);
    if (x > y) std::swap(x, y);
    return y;
}

template <bool IsMax>
inline std::int16_t morph_op_i16(std::int16_t a, std::int16_t b) noexcept {
    if constexpr (IsMax) {
        return a > b ? a : b;
    } else {
        return a < b ? a : b;
    }
}

template <bool IsMax>
inline void morph_combine_row_i16(const std::int16_t* __restrict a,
                                  const std::int16_t* __restrict b,
                                  std::int16_t* __restrict dst,
                                  int w) noexcept {
    for (int x = 0; x < w; ++x) {
        dst[x] = morph_op_i16<IsMax>(a[x], b[x]);
    }
}

// O(W*H) 行主序 Van Herk / Gil-Werman 1D 水平滑动窗口腐蚀/膨胀（复用 scratch 缓冲，零堆分配、无队列分支，
// 与原边界 replicate 单调队列逐像素数学等价）。
template <bool IsMax>
void morph_1d_rows_i16_impl(const std::int16_t* src,
                            std::int16_t* dst,
                            int w,
                            int h,
                            int k,
                            RedlineScratch& scratch) {
    if (w <= 0 || h <= 0) {
        return;
    }
    const int r = k / 2;
    if (r <= 0) {
        std::memcpy(dst, src, static_cast<std::size_t>(w) * static_cast<std::size_t>(h) * sizeof(std::int16_t));
        return;
    }
    const int win = 2 * r + 1;
    const std::size_t uw = static_cast<std::size_t>(w);
    scratch.morph_row_g.resize(uw);
    scratch.morph_row_h.resize(uw);
    std::int16_t* g = scratch.morph_row_g.data();
    std::int16_t* h_arr = scratch.morph_row_h.data();
    const int last_b0 = ((w - 1) / win) * win;
    const int left_end = std::min(w, r + 1);
    const int mid_end = std::max(left_end, w - r);

    for (int y = 0; y < h; ++y) {
        const std::int16_t* srow = src + static_cast<std::size_t>(y) * uw;
        std::int16_t* drow = dst + static_cast<std::size_t>(y) * uw;

        for (int b0 = 0; b0 < w; b0 += win) {
            const int b1 = std::min(w, b0 + win);
            g[b0] = srow[b0];
            for (int x = b0 + 1; x < b1; ++x) {
                g[x] = morph_op_i16<IsMax>(g[x - 1], srow[x]);
            }
            h_arr[b1 - 1] = srow[b1 - 1];
            for (int x = b1 - 2; x >= b0; --x) {
                h_arr[x] = morph_op_i16<IsMax>(h_arr[x + 1], srow[x]);
            }
        }

        // 左边界：lo = 0 恒为块 0 起点，[0, hi] 由前缀 g[hi] 直接给出。
        for (int x = 0; x < left_end; ++x) {
            const int hi = std::min(w - 1, x + r);
            drow[x] = g[hi];
        }
        // 中间完整窗口：[x-r, x+r] 恰长 win；跨块时组合 h[lo] 与 g[hi]，整块对齐时幂等成立，零分支。
        for (int x = left_end; x < mid_end; ++x) {
            drow[x] = morph_op_i16<IsMax>(h_arr[x - r], g[x + r]);
        }
        // 右边界：hi = w - 1 落于末块，按 lo 是否跨越末块起点选择 h[lo] 或 op(h[lo], g[w-1])。
        for (int x = mid_end; x < w; ++x) {
            const int lo = std::max(0, x - r);
            drow[x] = (lo < last_b0) ? morph_op_i16<IsMax>(h_arr[lo], g[w - 1]) : h_arr[lo];
        }
    }
}

// O(W*H) 行主序滚动块 Van Herk / Gil-Werman 1D 垂直滑动窗口腐蚀/膨胀：
// 彻底消灭按列内循环的跨步 Cache 颠簸，全部读写按行连续 stride-1 遍历以触发自动 SIMD 向量化，
// 工作集仅 3 * (2r+1) * w 个 int16 常驻 L1/L2 Cache，并与原边界 replicate 逐像素数学精确等价。
template <bool IsMax>
void morph_1d_cols_i16_impl(const std::int16_t* src,
                            std::int16_t* dst,
                            int w,
                            int h,
                            int k,
                            RedlineScratch& scratch) {
    if (w <= 0 || h <= 0) {
        return;
    }
    const int r = k / 2;
    if (r <= 0) {
        std::memcpy(dst, src, static_cast<std::size_t>(w) * static_cast<std::size_t>(h) * sizeof(std::int16_t));
        return;
    }
    const int win = 2 * r + 1;
    const std::size_t uw = static_cast<std::size_t>(w);
    const std::size_t row_bytes = uw * sizeof(std::int16_t);
    const std::size_t block_elems = static_cast<std::size_t>(win) * uw;
    scratch.morph_g_cur.resize(block_elems);
    scratch.morph_h_cur.resize(block_elems);
    scratch.morph_h_prev.resize(block_elems);

    for (int b0 = 0; b0 < h; b0 += win) {
        const int b1 = std::min(h, b0 + win);
        const int blen = b1 - b0;
        const bool is_last = (b1 == h);

        std::int16_t* g_cur = scratch.morph_g_cur.data();
        std::int16_t* h_cur = scratch.morph_h_cur.data();
        const std::int16_t* h_prev = scratch.morph_h_prev.data();

        // 当前块行主序前缀 g_cur（覆盖 [b0, b0 + j]）。
        std::memcpy(g_cur, src + static_cast<std::size_t>(b0) * uw, row_bytes);
        for (int j = 1; j < blen; ++j) {
            const std::int16_t* prev_row = g_cur + static_cast<std::size_t>(j - 1) * uw;
            const std::int16_t* src_row = src + static_cast<std::size_t>(b0 + j) * uw;
            std::int16_t* cur_row = g_cur + static_cast<std::size_t>(j) * uw;
            morph_combine_row_i16<IsMax>(prev_row, src_row, cur_row, w);
        }

        // 当前块行主序后缀 h_cur（覆盖 [b0 + j, b1 - 1]）。
        std::memcpy(h_cur + static_cast<std::size_t>(blen - 1) * uw,
                    src + static_cast<std::size_t>(b1 - 1) * uw,
                    row_bytes);
        for (int j = blen - 2; j >= 0; --j) {
            const std::int16_t* next_row = h_cur + static_cast<std::size_t>(j + 1) * uw;
            const std::int16_t* src_row = src + static_cast<std::size_t>(b0 + j) * uw;
            std::int16_t* cur_row = h_cur + static_cast<std::size_t>(j) * uw;
            morph_combine_row_i16<IsMax>(next_row, src_row, cur_row, w);
        }

        // 输出全部右端 hi 落入当前块（含末块右端触底 h-1）的行。
        const int y_start = std::max(0, b0 - r);
        const int y_end = is_last ? h : (b1 - r);
        const int prev_b0 = b0 - win;
        for (int y = y_start; y < y_end; ++y) {
            const int lo = std::max(0, y - r);
            const int hi = std::min(h - 1, y + r);
            std::int16_t* drow = dst + static_cast<std::size_t>(y) * uw;
            if (lo < b0) {
                const std::int16_t* suf_row = h_prev + static_cast<std::size_t>(lo - prev_b0) * uw;
                const std::int16_t* pre_row = g_cur + static_cast<std::size_t>(hi - b0) * uw;
                morph_combine_row_i16<IsMax>(suf_row, pre_row, drow, w);
            } else if (lo == b0) {
                std::memcpy(drow, g_cur + static_cast<std::size_t>(hi - b0) * uw, row_bytes);
            } else {
                // 仅末块尾部可能出现 lo > b0，此时必有 hi == b1 - 1 == h - 1。
                std::memcpy(drow, h_cur + static_cast<std::size_t>(lo - b0) * uw, row_bytes);
            }
        }

        if (!is_last) {
            scratch.morph_h_prev.swap(scratch.morph_h_cur);
        }
    }
}

void morph_1d_rows_i16(const std::int16_t* src,
                       std::int16_t* dst,
                       int w,
                       int h,
                       int k,
                       bool is_max,
                       RedlineScratch& scratch) {
    if (is_max) {
        morph_1d_rows_i16_impl<true>(src, dst, w, h, k, scratch);
    } else {
        morph_1d_rows_i16_impl<false>(src, dst, w, h, k, scratch);
    }
}

void morph_1d_cols_i16(const std::int16_t* src,
                       std::int16_t* dst,
                       int w,
                       int h,
                       int k,
                       bool is_max,
                       RedlineScratch& scratch) {
    if (is_max) {
        morph_1d_cols_i16_impl<true>(src, dst, w, h, k, scratch);
    } else {
        morph_1d_cols_i16_impl<false>(src, dst, w, h, k, scratch);
    }
}

void compute_signed_redness_tophat(const ImageView& crop, int ksize, RedlineScratch& scratch) {
    const int rw = crop.width();
    const int rh = crop.height();
    const int sc = crop.channels();
    const std::size_t n = static_cast<std::size_t>(rw) * static_cast<std::size_t>(rh);
    scratch.redness.resize(n);
    scratch.tophat.resize(n);
    for (int y = 0; y < rh; ++y) {
        const std::uint8_t* srow = crop.row(y);
        std::int16_t* rrow = scratch.redness.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(rw);
        for (int x = 0; x < rw; ++x) {
            const std::uint8_t* p = srow + static_cast<std::size_t>(x) * static_cast<std::size_t>(sc);
            const int diff = static_cast<int>(p[2]) - std::max(static_cast<int>(p[0]), static_cast<int>(p[1]));
            rrow[x] = static_cast<std::int16_t>(diff);
        }
    }
    scratch.buf_a.resize(n);
    scratch.buf_b.resize(n);
    scratch.buf_c.resize(n);
    morph_1d_rows_i16(scratch.redness.data(), scratch.buf_a.data(), rw, rh, ksize, /*is_max=*/false, scratch);
    morph_1d_cols_i16(scratch.buf_a.data(), scratch.buf_b.data(), rw, rh, ksize, /*is_max=*/false, scratch);
    morph_1d_rows_i16(scratch.buf_b.data(), scratch.buf_a.data(), rw, rh, ksize, /*is_max=*/true, scratch);
    morph_1d_cols_i16(scratch.buf_a.data(), scratch.buf_c.data(), rw, rh, ksize, /*is_max=*/true, scratch);
    const std::int16_t* red_ptr = scratch.redness.data();
    const std::int16_t* open_ptr = scratch.buf_c.data();
    std::int16_t* th_ptr = scratch.tophat.data();
    for (std::size_t i = 0u; i < n; ++i) {
        const int th = static_cast<int>(red_ptr[i]) - static_cast<int>(open_ptr[i]);
        th_ptr[i] = static_cast<std::int16_t>(th > 0 ? th : 0);
    }
}

bool is_aligned_bg_valid_for_roi(const AlignedReelBackgroundView* aligned_bg, const Rect& rc) noexcept {
    return aligned_bg != nullptr && aligned_bg->valid_for(rc);
}

// Tier 1：亮红通道脊线多级张力检测（对照 FishingTensionDetector.cs:143-286）。
// 白/黄/琥珀/粉/红鱼线在 R 通道上均呈细亮脊线；通过 1D 竖向/横向 Top-Hat + 2x max-pool Hough
// + 法向双侧对比度与中位 RGB 分类，实现纯 CPU 轻量全色级鱼线检测与帧间色相滞回。
TensionLineHit detect_ridge_tension_in_roi(const ImageView& frame,
                                           const Rect& roi,
                                           const IlluminantEstimate& illum,
                                           double scale,
                                           bool from_lock,
                                           const AlignedReelBackgroundView* aligned_bg,
                                           LineTensionLevel prev_level) {
    TensionLineHit best{};
    if (frame.empty() || frame.channels() < 3) {
        return best;
    }
    const Rect rc = roi.clamped(frame.width(), frame.height());
    if (rc.w < 16 || rc.h < 16) {
        return best;
    }
    const double s = std::max(0.25, scale);
    const ImageView crop = frame.subview(rc);
    const int rw = crop.width();
    const int rh = crop.height();
    const int sc = crop.channels();
    const std::size_t n = static_cast<std::size_t>(rw) * static_cast<std::size_t>(rh);

    const int w2 = rw / 2;
    const int h2 = rh / 2;
    if (w2 < 8 || h2 < 8) {
        return best;
    }

    RedlineScratch& scratch = get_redline_scratch();
    scratch.r_plane.resize(n);
    std::int16_t* r_plane = scratch.r_plane.data();
    for (int y = 0; y < rh; ++y) {
        const std::uint8_t* srow = crop.row(y);
        std::int16_t* rrow = r_plane + static_cast<std::size_t>(y) * static_cast<std::size_t>(rw);
        for (int x = 0; x < rw; ++x) {
            rrow[x] = static_cast<std::int16_t>(srow[static_cast<std::size_t>(x) * static_cast<std::size_t>(sc) + 2u]);
        }
    }

    const int k = std::max(7, static_cast<int>(std::lround(11.0 * s)) | 1);
    scratch.buf_a.resize(n);
    scratch.buf_b.resize(n);
    scratch.buf_c.resize(n);
    std::int16_t* eroded = scratch.buf_a.data();
    std::int16_t* open_v = scratch.buf_b.data();
    std::int16_t* open_h = scratch.buf_c.data();
    morph_1d_cols_i16(r_plane, eroded, rw, rh, k, /*is_max=*/false, scratch);
    morph_1d_cols_i16(eroded, open_v, rw, rh, k, /*is_max=*/true, scratch);
    morph_1d_rows_i16(r_plane, eroded, rw, rh, k, /*is_max=*/false, scratch);
    morph_1d_rows_i16(eroded, open_h, rw, rh, k, /*is_max=*/true, scratch);

    const std::size_t small_n = static_cast<std::size_t>(w2) * static_cast<std::size_t>(h2);
    scratch.small_mask_buf.resize(small_n);
    std::memset(scratch.small_mask_buf.data(), 0, small_n);
    std::uint8_t* small_mask_data = scratch.small_mask_buf.data();
    int ridge_count = 0;
    for (int y = 0; y < rh; ++y) {
        const int sy = y / 2;
        std::uint8_t* smrow = (sy < h2) ? (small_mask_data + static_cast<std::size_t>(sy) * static_cast<std::size_t>(w2)) : nullptr;
        const std::size_t row_off = static_cast<std::size_t>(y) * static_cast<std::size_t>(rw);
        for (int x = 0; x < rw; ++x) {
            const std::size_t idx = row_off + static_cast<std::size_t>(x);
            const int rv = static_cast<int>(r_plane[idx]);
            if (rv < 184) {
                continue;
            }
            const int th_v = rv - static_cast<int>(open_v[idx]);
            const int th_h = rv - static_cast<int>(open_h[idx]);
            if (std::max(th_v, th_h) < 21) {
                continue;
            }
            ++ridge_count;
            if (smrow != nullptr) {
                const int sx = x / 2;
                if (sx < w2) {
                    smrow[sx] = 255;
                }
            }
        }
    }

    const int min_ridge_px = std::max(24, static_cast<int>(std::lround(55.0 * s * s)));
    if (ridge_count < min_ridge_px) {
        return best;
    }

    const int hough_thresh = std::max(10, static_cast<int>(std::lround(15.0 * s)));
    const double hough_min_len_small = 35.0 * s;
    const double max_gap_small = 8.0 * s;
    auto lines = hough_lines_p(ImageView(small_mask_data, w2, h2, 1, w2), 1.0, kPi / 180.0,
                               hough_thresh, hough_min_len_small, max_gap_small);
    if (lines.empty()) {
        return best;
    }

    std::sort(lines.begin(), lines.end(),
              [](const Segment& a, const Segment& b) { return a.length() > b.length(); });

    const bool use_aligned_bg = is_aligned_bg_valid_for_roi(aligned_bg, rc);
    const int bg_ox = use_aligned_bg ? (rc.x - aligned_bg->bounds.x) : 0;
    const int bg_oy = use_aligned_bg ? (rc.y - aligned_bg->bounds.y) : 0;
    const int min_delta_red = use_aligned_bg ? aligned_bg->min_delta_red : ReelBackgroundModel::kMinDeltaRed;

    constexpr int kStations = 48;
    constexpr int kMinSupport = 29; // >= 60% 站位连续支撑（对齐 62/96）
    constexpr int kBins = 9;
    constexpr int kMaxCandidates = 8;
    const double min_euclid_len = 75.0 * s;
    const int radius = std::max(2, static_cast<int>(std::lround(3.0 * s)));
    const int near = std::max(3, static_cast<int>(std::lround(4.0 * s)));
    const int far = std::max(near + 2, static_cast<int>(std::lround(10.0 * s)));
    const int max_walk = std::max(6, static_cast<int>(std::lround(10.0 * s)));

    int best_rank = 0;
    int best_support = 0;
    int checked = 0;

    for (const Segment& sseg : lines) {
        if (checked >= kMaxCandidates) {
            break;
        }
        Segment seg{
            std::clamp(sseg.x1 * 2, 0, rw - 1),
            std::clamp(sseg.y1 * 2, 0, rh - 1),
            std::clamp(sseg.x2 * 2, 0, rw - 1),
            std::clamp(sseg.y2 * 2, 0, rh - 1),
        };
        const double len = seg.length();
        if (len < min_euclid_len) {
            break;
        }
        ++checked;

        const double ux = static_cast<double>(seg.x2 - seg.x1) / len;
        const double uy = static_cast<double>(seg.y2 - seg.y1) / len;
        const double nx = -uy;
        const double ny = ux;

        std::array<double, kStations> blues{};
        std::array<double, kStations> greens{};
        std::array<double, kStations> reds{};
        std::array<double, kStations> thicknesses{};
        std::array<Point, kStations> station_pts{};
        std::size_t support_cnt = 0u;
        std::array<int, kBins> bin_hits{};
        int flank_bright_hits = 0;
        int flank_total_samples = 0;

        for (int i = 0; i < kStations; ++i) {
            const double frac = 0.04 + 0.92 * static_cast<double>(i) / static_cast<double>(kStations - 1);
            const double cx = seg.x1 + static_cast<double>(seg.x2 - seg.x1) * frac;
            const double cy = seg.y1 + static_cast<double>(seg.y2 - seg.y1) * frac;

            int peak_r = -1;
            for (int d = -radius; d <= radius; ++d) {
                const int px = static_cast<int>(std::lround(cx + nx * d));
                const int py = static_cast<int>(std::lround(cy + ny * d));
                if (px >= 0 && px < rw && py >= 0 && py < rh) {
                    const int rv = static_cast<int>(crop.row(py)[px * sc + 2]);
                    if (rv > peak_r) {
                        peak_r = rv;
                    }
                }
            }
            if (peak_r < 185) {
                continue;
            }

            int d_sum = 0;
            int d_cnt = 0;
            for (int d = -radius; d <= radius; ++d) {
                const int px = static_cast<int>(std::lround(cx + nx * d));
                const int py = static_cast<int>(std::lround(cy + ny * d));
                if (px >= 0 && px < rw && py >= 0 && py < rh) {
                    if (static_cast<int>(crop.row(py)[px * sc + 2]) >= peak_r - 8) {
                        d_sum += d;
                        ++d_cnt;
                    }
                }
            }
            if (d_cnt <= 0) {
                continue;
            }
            const int center_d = static_cast<int>(std::lround(static_cast<double>(d_sum) / static_cast<double>(d_cnt)));
            const int pcx = static_cast<int>(std::lround(cx + nx * center_d));
            const int pcy = static_cast<int>(std::lround(cy + ny * center_d));
            if (pcx < 0 || pcx >= rw || pcy < 0 || pcy >= rh) {
                continue;
            }
            const std::uint8_t* cp = crop.row(pcy) + pcx * sc;
            const int cb = static_cast<int>(cp[0]);
            const int cg = static_cast<int>(cp[1]);
            const int cr = static_cast<int>(cp[2]);
            if (cr < 185) {
                continue;
            }

            int pos_sum = 0;
            int pos_cnt = 0;
            int neg_sum = 0;
            int neg_cnt = 0;
            for (int d = near; d <= far; ++d) {
                const int px1 = static_cast<int>(std::lround(cx + nx * (center_d + d)));
                const int py1 = static_cast<int>(std::lround(cy + ny * (center_d + d)));
                if (px1 >= 0 && px1 < rw && py1 >= 0 && py1 < rh) {
                    const int rv = static_cast<int>(crop.row(py1)[px1 * sc + 2]);
                    pos_sum += rv;
                    ++pos_cnt;
                    ++flank_total_samples;
                    if (rv >= cr - 18) ++flank_bright_hits;
                }
                const int px2 = static_cast<int>(std::lround(cx + nx * (center_d - d)));
                const int py2 = static_cast<int>(std::lround(cy + ny * (center_d - d)));
                if (px2 >= 0 && px2 < rw && py2 >= 0 && py2 < rh) {
                    const int rv = static_cast<int>(crop.row(py2)[px2 * sc + 2]);
                    neg_sum += rv;
                    ++neg_cnt;
                    ++flank_total_samples;
                    if (rv >= cr - 18) ++flank_bright_hits;
                }
            }
            if (pos_cnt <= 0 || neg_cnt <= 0) {
                continue;
            }
            const double mean_pos = static_cast<double>(pos_sum) / static_cast<double>(pos_cnt);
            const double mean_neg = static_cast<double>(neg_sum) / static_cast<double>(neg_cnt);
            if (static_cast<double>(cr) - std::max(mean_pos, mean_neg) < 18.0) {
                continue;
            }

            const int line_r_floor = std::max(175, cr - 25);
            int width = 1;
            for (int step = 1; step <= max_walk; ++step) {
                const int px = static_cast<int>(std::lround(cx + nx * (center_d + step)));
                const int py = static_cast<int>(std::lround(cy + ny * (center_d + step)));
                if (px >= 0 && px < rw && py >= 0 && py < rh &&
                    static_cast<int>(crop.row(py)[px * sc + 2]) >= line_r_floor) {
                    ++width;
                } else {
                    break;
                }
            }
            for (int step = 1; step <= max_walk; ++step) {
                const int px = static_cast<int>(std::lround(cx + nx * (center_d - step)));
                const int py = static_cast<int>(std::lround(cy + ny * (center_d - step)));
                if (px >= 0 && px < rw && py >= 0 && py < rh &&
                    static_cast<int>(crop.row(py)[px * sc + 2]) >= line_r_floor) {
                    ++width;
                } else {
                    break;
                }
            }

            blues[support_cnt] = static_cast<double>(cb);
            greens[support_cnt] = static_cast<double>(cg);
            reds[support_cnt] = static_cast<double>(cr);
            thicknesses[support_cnt] = static_cast<double>(width);
            station_pts[support_cnt] = {pcx, pcy};
            ++support_cnt;
            const int b = std::clamp(static_cast<int>(frac * kBins), 0, kBins - 1);
            ++bin_hits[static_cast<std::size_t>(b)];
        }

        const int support = static_cast<int>(support_cnt);
        if (support < kMinSupport) {
            continue;
        }
        const double med_thick = common::median_small(thicknesses.data(), support_cnt);
        if (med_thick > 7.0 * s) {
            continue;
        }
        int active_bins = 0;
        for (int cnt : bin_hits) {
            if (cnt >= 2) {
                ++active_bins;
            }
        }
        if (active_bins < 5) {
            continue;
        }

        const double med_b = common::median_small(blues.data(), support_cnt);
        const double med_g = common::median_small(greens.data(), support_cnt);
        const double med_r = common::median_small(reds.data(), support_cnt);
        const double rg = med_r - med_g;
        const double gb = med_g - med_b;

        const LineTensionLevel raw = classify_line_tension_raw(med_r, med_g, med_b);
        if (raw == LineTensionLevel::None) {
            continue;
        }
        LineTensionLevel level = apply_tension_hysteresis(raw, rg, gb, prev_level);
        const bool promoted = (level != raw);

        // 强日落未进入红线滞回时，抑制低饱和橘粉反光误判为原始红线（仅放行 R-G>=95 的高饱和真红线）。
        if (illum.is_strong_sunset && level == LineTensionLevel::RedDanger && !promoted && rg < 95.0) {
            continue;
        }

        // 若启用了相机对齐静态红度背景模型，红线候选必须相对静态红柱/栈桥具备足够正向红度增量。
        if (level == LineTensionLevel::RedDanger && use_aligned_bg) {
            int bg_pass = 0;
            for (std::size_t si = 0u; si < support_cnt; ++si) {
                const Point& pt = station_pts[si];
                const std::uint8_t* sp = crop.row(pt.y) + pt.x * sc;
                const int bv = static_cast<int>(sp[0]);
                const int gv = static_cast<int>(sp[1]);
                const int rv = static_cast<int>(sp[2]);
                const int red_pos = std::max(0, rv - std::max(gv, bv));
                const int bg_r = static_cast<int>(aligned_bg->sample_red(bg_ox + pt.x, bg_oy + pt.y));
                bool ok = (red_pos - bg_r) >= min_delta_red;
                if (!ok && (promoted || (gv - bv) < 0)) {
                    const int rg_pos = std::max(0, rv - gv);
                    const int bg_rg_v = static_cast<int>(aligned_bg->sample_rg(bg_ox + pt.x, bg_oy + pt.y));
                    ok = (rg_pos - bg_rg_v) >= min_delta_red;
                }
                if (ok) {
                    ++bg_pass;
                }
            }
            if (bg_pass * 2 < support) {
                continue;
            }
        }

        if (seg.y1 > seg.y2) {
            std::swap(seg.x1, seg.x2);
            std::swap(seg.y1, seg.y2);
        }

        TensionLineHit cand{};
        cand.level = level;
        cand.raw_level = raw;
        cand.segment = {rc.x + seg.x1, rc.y + seg.y1, rc.x + seg.x2, rc.y + seg.y2};
        cand.length = len;
        cand.median_thickness = med_thick;
        cand.flank_ratio = static_cast<double>(flank_bright_hits) /
                           static_cast<double>(std::max(1, flank_total_samples));
        cand.active_bins = active_bins;
        cand.median_r = med_r;
        cand.median_g = med_g;
        cand.median_b = med_b;
        cand.r_minus_g = rg;
        cand.g_minus_b = gb;
        cand.strong_sunset_mode = illum.is_strong_sunset;
        cand.from_lock_region = from_lock;
        cand.promoted_by_hysteresis = promoted;
        cand.from_strict_red = false;

        const int rank = tension_level_rank(level);
        if (rank > best_rank || (rank == best_rank && (support > best_support || (support == best_support && len > best.length)))) {
            best = cand;
            best_rank = rank;
            best_support = support;
            if (level == LineTensionLevel::RedDanger) {
                break;
            }
        }
    }

    return best;
}

// Tier 2：严格有符号红度 Top-Hat + 光照感知 HSV 安全网（覆盖暗夜低 V 红线与短红线段）。
TensionLineHit detect_strict_red_in_roi(const ImageView& frame,
                                        const Rect& roi,
                                        const IlluminantEstimate& illum,
                                        double scale,
                                        bool from_lock,
                                        const AlignedReelBackgroundView* aligned_bg) {
    TensionLineHit empty_hit{};
    if (frame.empty() || frame.channels() < 3) {
        return empty_hit;
    }
    const Rect orig_rc = roi.clamped(frame.width(), frame.height());
    if (orig_rc.w < 16 || orig_rc.h < 16) {
        return empty_hit;
    }
    const double s = std::max(0.25, scale);
    const int tophat_k = std::max(9, static_cast<int>(std::lround(11.0 * s)) | 1);
    const int min_red_px = std::max(24, static_cast<int>(std::lround(60.0 * s * s)));
    const int min_r_fast = illum.is_strong_sunset
                               ? 150
                               : (illum.cast == IlluminantCast::DarkNight
                                      ? 105
                                      : (illum.cast == IlluminantCast::CoolTwilight ? 125 : 140));
    const int min_rb_span = (illum.cast == IlluminantCast::DarkNight) ? 30 : 36;
    const bool use_aligned_bg = is_aligned_bg_valid_for_roi(aligned_bg, orig_rc);
    const int min_delta_red = use_aligned_bg ? aligned_bg->min_delta_red : ReelBackgroundModel::kMinDeltaRed;

    // 单趟轻量 BGR+背景初筛：无足够红像素时直接 <1.5ms 早退跳过 537k 像素 4×morph_1d，
    // 命中时将 Top-Hat / Dilate / HoughP 收紧至候选包围盒 ±(tophat_k + 14*s) 子区，数学 100% 比特等价且提速 15-30×。
    Rect rc = orig_rc;
    {
        const ImageView orig_crop = frame.subview(orig_rc);
        const int ow = orig_crop.width();
        const int oh = orig_crop.height();
        const int osc = orig_crop.channels();
        const int obg_ox = use_aligned_bg ? (orig_rc.x - aligned_bg->bounds.x) : 0;
        const int obg_oy = use_aligned_bg ? (orig_rc.y - aligned_bg->bounds.y) : 0;
        int fast_cand_cnt = 0;
        int min_cx = ow;
        int max_cx = -1;
        int min_cy = oh;
        int max_cy = -1;
        for (int y = 0; y < oh; ++y) {
            const std::uint8_t* srow = orig_crop.row(y);
            for (int x = 0; x < ow; ++x) {
                const std::uint8_t* p = srow + x * osc;
                const int bv = p[0], gv = p[1], rv = p[2];
                if (rv < min_r_fast || rv < gv || rv < bv || (rv - std::min(gv, bv)) < min_rb_span) {
                    continue;
                }
                if (use_aligned_bg) {
                    const int red_pos = std::max(0, rv - std::max(gv, bv));
                    const int bg_r = static_cast<int>(aligned_bg->sample_red(obg_ox + x, obg_oy + y));
                    if ((red_pos - bg_r) < min_delta_red) {
                        const int rg_pos = std::max(0, rv - gv);
                        const int bg_rg_v = static_cast<int>(aligned_bg->sample_rg(obg_ox + x, obg_oy + y));
                        if ((rg_pos - bg_rg_v) < min_delta_red) {
                            continue;
                        }
                    }
                }
                ++fast_cand_cnt;
                if (x < min_cx) min_cx = x;
                if (x > max_cx) max_cx = x;
                if (y < min_cy) min_cy = y;
                if (y > max_cy) max_cy = y;
            }
        }
        if (fast_cand_cnt < min_red_px) {
            return empty_hit;
        }
        const int pad = tophat_k + std::max(14, static_cast<int>(std::lround(14.0 * s)));
        const int sx0 = std::max(0, min_cx - pad);
        const int sy0 = std::max(0, min_cy - pad);
        const int sx1 = std::min(ow, max_cx + pad + 1);
        const int sy1 = std::min(oh, max_cy + pad + 1);
        rc = Rect{orig_rc.x + sx0, orig_rc.y + sy0, sx1 - sx0, sy1 - sy0};
        if (rc.w < 16 || rc.h < 16) {
            return empty_hit;
        }
    }

    const ImageView crop = frame.subview(rc);
    const int rw = crop.width();
    const int rh = crop.height();
    const int sc = crop.channels();

    RedlineScratch& scratch = get_redline_scratch();
    compute_signed_redness_tophat(crop, tophat_k, scratch);
    constexpr int kMinTophat = 28;

    const int bg_ox = use_aligned_bg ? (rc.x - aligned_bg->bounds.x) : 0;
    const int bg_oy = use_aligned_bg ? (rc.y - aligned_bg->bounds.y) : 0;

    const std::size_t mask_n = static_cast<std::size_t>(rw) * static_cast<std::size_t>(rh);
    scratch.red_mask_buf.resize(mask_n);
    std::memset(scratch.red_mask_buf.data(), 0, mask_n);
    std::uint8_t* red_mask_data = scratch.red_mask_buf.data();
    int red_count = 0;
    scratch.red_pts.clear();
    auto& red_pts = scratch.red_pts;
    for (int y = 0; y < rh; ++y) {
        const std::uint8_t* srow = crop.row(y);
        const std::int16_t* trow = scratch.tophat.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(rw);
        std::uint8_t* mrow = red_mask_data + static_cast<std::size_t>(y) * static_cast<std::size_t>(rw);
        for (int x = 0; x < rw; ++x) {
            if (static_cast<int>(trow[x]) < kMinTophat) {
                continue;
            }
            const std::uint8_t* p = srow + x * sc;
            const int bv = p[0], gv = p[1], rv = p[2];
            if (rv < min_r_fast || rv < gv || rv < bv || (rv - std::min(gv, bv)) < min_rb_span) {
                continue;
            }
            std::uint8_t hv = 0, sv = 0, vv = 0;
            bgr_to_hsv_pixel(p[0], p[1], p[2], hv, sv, vv);
            if (!is_red_pixel_hsv(hv, sv, vv, illum.cast, illum.is_strong_sunset)) {
                continue;
            }
            if (use_aligned_bg) {
                const int red_pos = std::max(0, rv - std::max(gv, bv));
                bool delta_ok = (red_pos - static_cast<int>(aligned_bg->sample_red(bg_ox + x, bg_oy + y))) >= min_delta_red;
                if (!delta_ok && !illum.is_strong_sunset && hv >= 150 && hv <= 165 && sv >= 85 && vv >= 150) {
                    const int rg_pos = std::max(0, rv - gv);
                    delta_ok = (rg_pos - static_cast<int>(aligned_bg->sample_rg(bg_ox + x, bg_oy + y))) >= min_delta_red;
                }
                if (!delta_ok) {
                    continue;
                }
            }
            mrow[x] = 255;
            ++red_count;
            red_pts.push_back({x, y});
        }
    }

    if (red_count < min_red_px) {
        return empty_hit;
    }

    static const Image kKernel3x3 = make_rect_kernel(3, 3);
    const Image dilated = dilate_binary(ImageView(red_mask_data, rw, rh, 1, rw), kKernel3x3.view(), 1);
    const int hough_thresh = std::max(12, static_cast<int>(std::lround(22.0 * s)));
    const double hough_min_len = 55.0 * s;
    const double min_euclid_len = 75.0 * s;
    const double max_line_gap = 16.0 * s;
    auto lines = hough_lines_p(dilated.view(), 1.0, kPi / 180.0,
                               hough_thresh, hough_min_len, max_line_gap);
    if (lines.empty()) {
        return empty_hit;
    }

    std::sort(lines.begin(), lines.end(),
              [](const Segment& a, const Segment& b) { return a.length() > b.length(); });

    auto is_red_at = [&](int x, int y) -> bool {
        return x >= 0 && x < rw && y >= 0 && y < rh &&
               red_mask_data[static_cast<std::size_t>(y) * static_cast<std::size_t>(rw) + static_cast<std::size_t>(x)] != 0u;
    };
    const std::int16_t* redness_data = scratch.redness.data();
    auto redness_at = [&](int x, int y) -> int {
        return static_cast<int>(redness_data[static_cast<std::size_t>(y) * static_cast<std::size_t>(rw) +
                                             static_cast<std::size_t>(x)]);
    };

    constexpr int kSampleCount = 40;
    constexpr int kMaxCandidates = 12;
    const int center_tol = std::max(1, static_cast<int>(std::lround(2.0 * s)));
    const int max_walk = std::max(6, static_cast<int>(std::lround(10.0 * s)));
    static constexpr double kFlankAbsOffsets[3] = {7.0, 9.0, 12.0};
    const double long_thresh = 130.0 * s;

    int checked = 0;
    for (const Segment& cand_seg : lines) {
        const double best_len = cand_seg.length();
        if (best_len < min_euclid_len || checked >= kMaxCandidates) {
            break;
        }
        ++checked;

        const double ux = static_cast<double>(cand_seg.x2 - cand_seg.x1) / best_len;
        const double uy = static_cast<double>(cand_seg.y2 - cand_seg.y1) / best_len;
        const double nx = -uy;
        const double ny = ux;

        std::array<double, kSampleCount> thicknesses{};
        std::array<double, kSampleCount> ridges{};
        std::array<double, kSampleCount> blues{};
        std::array<double, kSampleCount> greens{};
        std::array<double, kSampleCount> reds{};
        std::size_t sample_cnt = 0u;
        std::size_t ridge_cnt = 0u;
        int hit_samples = 0;
        int flank_red_hits = 0;

        for (int i = 0; i < kSampleCount; ++i) {
            const double t = (i + 0.5) / static_cast<double>(kSampleCount);
            const double cx = cand_seg.x1 + (cand_seg.x2 - cand_seg.x1) * t;
            const double cy = cand_seg.y1 + (cand_seg.y2 - cand_seg.y1) * t;
            const int icx = static_cast<int>(std::lround(cx));
            const int icy = static_cast<int>(std::lround(cy));
            if (icx < 0 || icx >= rw || icy < 0 || icy >= rh) {
                continue;
            }

            bool found_center = false;
            int center_red = -999;
            int peak_d = 0;
            for (int d = -center_tol; d <= center_tol; ++d) {
                const int px = static_cast<int>(std::lround(cx + nx * d));
                const int py = static_cast<int>(std::lround(cy + ny * d));
                if (px >= 0 && px < rw && py >= 0 && py < rh) {
                    const int rv = redness_at(px, py);
                    if (rv > center_red) {
                        center_red = rv;
                        peak_d = d;
                    }
                    if (red_mask_data[static_cast<std::size_t>(py) * static_cast<std::size_t>(rw) +
                                      static_cast<std::size_t>(px)] != 0u) {
                        found_center = true;
                    }
                }
            }
            if (!found_center) {
                continue;
            }
            ++hit_samples;

            const double pcx = cx + nx * peak_d;
            const double pcy = cy + ny * peak_d;
            const int ipcx = std::clamp(static_cast<int>(std::lround(pcx)), 0, rw - 1);
            const int ipcy = std::clamp(static_cast<int>(std::lround(pcy)), 0, rh - 1);
            const std::uint8_t* cp = crop.row(ipcy) + ipcx * sc;
            blues[sample_cnt] = static_cast<double>(cp[0]);
            greens[sample_cnt] = static_cast<double>(cp[1]);
            reds[sample_cnt] = static_cast<double>(cp[2]);

            int width = 1;
            for (int step = 1; step <= max_walk; ++step) {
                if (is_red_at(static_cast<int>(std::lround(pcx + nx * step)),
                              static_cast<int>(std::lround(pcy + ny * step)))) {
                    ++width;
                } else {
                    break;
                }
            }
            for (int step = 1; step <= max_walk; ++step) {
                if (is_red_at(static_cast<int>(std::lround(pcx - nx * step)),
                              static_cast<int>(std::lround(pcy - ny * step)))) {
                    ++width;
                } else {
                    break;
                }
            }
            thicknesses[sample_cnt] = static_cast<double>(width);
            ++sample_cnt;

            // 定长栈数组替换 std::vector<double>，消除 12 候选 × 40 站位 × 2 侧 ≈ 960 次/帧堆分配。
            std::array<double, 3> pos_flank{};
            std::array<double, 3> neg_flank{};
            int pos_flank_cnt = 0;
            int neg_flank_cnt = 0;
            for (double off : kFlankAbsOffsets) {
                const int px1 = static_cast<int>(std::lround(pcx + nx * (off * s)));
                const int py1 = static_cast<int>(std::lround(pcy + ny * (off * s)));
                if (px1 >= 0 && px1 < rw && py1 >= 0 && py1 < rh) {
                    if (red_mask_data[static_cast<std::size_t>(py1) * static_cast<std::size_t>(rw) +
                                      static_cast<std::size_t>(px1)] != 0u) {
                        ++flank_red_hits;
                    }
                    pos_flank[static_cast<std::size_t>(pos_flank_cnt++)] = static_cast<double>(redness_at(px1, py1));
                }
                const int px2 = static_cast<int>(std::lround(pcx - nx * (off * s)));
                const int py2 = static_cast<int>(std::lround(pcy - ny * (off * s)));
                if (px2 >= 0 && px2 < rw && py2 >= 0 && py2 < rh) {
                    if (red_mask_data[static_cast<std::size_t>(py2) * static_cast<std::size_t>(rw) +
                                      static_cast<std::size_t>(px2)] != 0u) {
                        ++flank_red_hits;
                    }
                    neg_flank[static_cast<std::size_t>(neg_flank_cnt++)] = static_cast<double>(redness_at(px2, py2));
                }
            }
            if (pos_flank_cnt > 0 && neg_flank_cnt > 0) {
                const double med_pos = median_upto3(pos_flank, pos_flank_cnt);
                const double med_neg = median_upto3(neg_flank, neg_flank_cnt);
                ridges[ridge_cnt++] = std::min(static_cast<double>(center_red) - med_pos,
                                               static_cast<double>(center_red) - med_neg);
            }
        }

        if (hit_samples < 26 || sample_cnt == 0u || ridge_cnt == 0u) {
            continue;
        }
        const double med_thick = common::median_small(thicknesses.data(), sample_cnt);
        if (med_thick > 6.5 * s) {
            continue;
        }
        const double flank_ratio = static_cast<double>(flank_red_hits) /
                                   static_cast<double>(std::max(1, hit_samples * 6));
        if (flank_ratio > 0.18) {
            continue;
        }
        const double med_ridge = common::median_small(ridges.data(), ridge_cnt);
        if (med_ridge < 45.0) {
            continue;
        }

        constexpr int kBins = 9;
        std::array<int, kBins> bin_counts{};
        int near_count = 0;
        const double max_perp = 6.0 * s;
        for (const Point& pt : red_pts) {
            const double dx = static_cast<double>(pt.x - cand_seg.x1);
            const double dy = static_cast<double>(pt.y - cand_seg.y1);
            const double proj = dx * ux + dy * uy;
            const double perp = std::abs(dx * nx + dy * ny);
            if (perp <= max_perp && proj >= 0.0 && proj <= best_len) {
                ++near_count;
                const int b = std::clamp(static_cast<int>(proj / best_len * kBins), 0, kBins - 1);
                ++bin_counts[static_cast<std::size_t>(b)];
            }
        }

        const int min_near = std::max(12, static_cast<int>(std::lround(25.0 * s)));
        if (near_count < min_near) {
            continue;
        }
        const int min_bin_px = std::max(2, static_cast<int>(std::lround((best_len < long_thresh ? 4.0 : 5.0) * s)));
        const int min_active_bins = (best_len < long_thresh) ? 6 : 4;
        int active_bins = 0;
        for (int cnt : bin_counts) {
            if (cnt >= min_bin_px) {
                ++active_bins;
            }
        }
        if (active_bins < min_active_bins) {
            continue;
        }

        Segment out_seg{rc.x + cand_seg.x1, rc.y + cand_seg.y1, rc.x + cand_seg.x2, rc.y + cand_seg.y2};
        if (out_seg.y1 > out_seg.y2) {
            std::swap(out_seg.x1, out_seg.x2);
            std::swap(out_seg.y1, out_seg.y2);
        }

        const double med_b = (sample_cnt == 0u) ? 0.0 : common::median_small(blues.data(), sample_cnt);
        const double med_g = (sample_cnt == 0u) ? 0.0 : common::median_small(greens.data(), sample_cnt);
        const double med_r = (sample_cnt == 0u) ? 0.0 : common::median_small(reds.data(), sample_cnt);

        TensionLineHit hit{};
        hit.level = LineTensionLevel::RedDanger;
        hit.raw_level = LineTensionLevel::RedDanger;
        hit.segment = out_seg;
        hit.length = best_len;
        hit.median_thickness = med_thick;
        hit.flank_ratio = flank_ratio;
        hit.active_bins = active_bins;
        hit.median_r = med_r;
        hit.median_g = med_g;
        hit.median_b = med_b;
        hit.r_minus_g = med_r - med_g;
        hit.g_minus_b = med_g - med_b;
        hit.strong_sunset_mode = illum.is_strong_sunset;
        hit.from_lock_region = from_lock;
        hit.promoted_by_hysteresis = false;
        hit.from_strict_red = true;
        return hit;
    }
    return empty_hit;
}

} // namespace

LineTensionLevel classify_line_tension_raw(double median_r, double median_g, double median_b) noexcept {
    const double r_minus_g = median_r - median_g;
    const double g_minus_b = median_g - median_b;
    if (r_minus_g >= 95.0 || (r_minus_g >= 55.0 && g_minus_b < 25.0)) {
        return LineTensionLevel::RedDanger;
    }
    // 要求 R 与 G 同步高于 B 且 R 不显著低于 G，防止浅绿/青白安全线被误判为黄线。
    if (g_minus_b >= 42.0 && (median_r - median_b) >= 42.0 && median_r >= (median_g - 15.0)) {
        return LineTensionLevel::YellowCaution;
    }
    if (median_g >= 165.0 && median_b >= 155.0) {
        return LineTensionLevel::WhiteSafe;
    }
    return LineTensionLevel::None;
}

LineTensionLevel apply_tension_hysteresis(LineTensionLevel raw_level,
                                          double r_minus_g,
                                          double g_minus_b,
                                          LineTensionLevel prev_level) noexcept {
    if (raw_level == LineTensionLevel::None || raw_level == LineTensionLevel::RedDanger) {
        return raw_level;
    }
    if (prev_level == LineTensionLevel::YellowCaution && r_minus_g >= 85.0) {
        return LineTensionLevel::RedDanger;
    }
    // 维持红线单调滞回：兼顾退色粉红（R-G>=40 && G-B<0）与持续琥珀过渡帧（R-G>=85），杜绝 Red/Yellow 来回振荡。
    if (prev_level == LineTensionLevel::RedDanger &&
        (r_minus_g >= 85.0 || (r_minus_g >= 40.0 && g_minus_b < 0.0))) {
        return LineTensionLevel::RedDanger;
    }
    return raw_level;
}

bool red_lines_compatible(const Segment& a, const Segment& b,
                          double max_angle_deg, double max_perp_px) {
    const double avx = static_cast<double>(a.x2 - a.x1);
    const double avy = static_cast<double>(a.y2 - a.y1);
    const double bvx = static_cast<double>(b.x2 - b.x1);
    const double bvy = static_cast<double>(b.y2 - b.y1);
    const double alen = std::hypot(avx, avy);
    const double blen = std::hypot(bvx, bvy);
    if (alen < 1e-6 || blen < 1e-6) {
        return false;
    }
    const double cos_ang = std::clamp(std::abs(avx * bvx + avy * bvy) / (alen * blen), 0.0, 1.0);
    const double angle_deg = std::acos(cos_ang) * (180.0 / kPi);
    if (angle_deg >= max_angle_deg) {
        return false;
    }
    const double amx = (a.x1 + a.x2) * 0.5;
    const double amy = (a.y1 + a.y2) * 0.5;
    const double bmx = (b.x1 + b.x2) * 0.5;
    const double bmy = (b.y1 + b.y2) * 0.5;
    const double perp = std::abs(avx * (bmy - amy) - avy * (bmx - amx)) / alen;
    return perp <= max_perp_px;
}

RoundLineLock::RoundLineLock(Rect bounds, double scale, double pad_x_720, double pad_y_720)
    : bounds_(bounds),
      scale_(std::max(0.25, scale)),
      pad_x_720_(std::clamp(pad_x_720, 32.0, 240.0)),
      pad_y_720_(std::clamp(pad_y_720, 24.0, 180.0)) {}

void RoundLineLock::set_bounds(Rect bounds, double scale) {
    bounds_ = bounds;
    scale_ = std::max(0.25, scale);
}

void RoundLineLock::reset() {
    region_.reset();
    anchor_.reset();
    union_box_.reset();
    last_level_ = LineTensionLevel::None;
    samples_ = 0;
}

int RoundLineLock::pad_x() const {
    return static_cast<int>(std::lround(pad_x_720_ * scale_));
}

int RoundLineLock::pad_y() const {
    return static_cast<int>(std::lround(pad_y_720_ * scale_));
}

std::optional<Rect> RoundLineLock::build_window_for_box(const Rect& box) const {
    const int px = pad_x();
    const int py = pad_y();
    const int min_w = static_cast<int>(std::lround(140.0 * scale_));
    const int min_h = static_cast<int>(std::lround(60.0 * scale_));
    const int x0 = std::max(bounds_.x, box.x - px);
    const int y0 = std::max(bounds_.y, box.y - py);
    const int x1 = std::min(bounds_.right(), box.right() + px);
    const int y1 = std::min(bounds_.bottom(), box.bottom() + py);
    if ((x1 - x0) >= min_w && (y1 - y0) >= min_h) {
        return Rect{x0, y0, x1 - x0, y1 - y0};
    }
    return std::nullopt;
}

std::optional<Rect> RoundLineLock::observe(const std::optional<Segment>& line) {
    if (!line.has_value()) {
        return region_;
    }
    const int sx0 = std::min(line->x1, line->x2);
    const int sy0 = std::min(line->y1, line->y2);
    const int sx1 = std::max(line->x1, line->x2);
    const int sy1 = std::max(line->y1, line->y2);
    const Rect seg_box{sx0, sy0, sx1 - sx0, sy1 - sy0};

    // 已锁定状态下：围绕当前活跃线段动态重居中 (±96*s, ±64*s)，紧跟鱼线横移而不掉锁。
    if (region_.has_value()) {
        anchor_ = *line;
        union_box_ = seg_box;
        ++samples_;
        if (const auto updated = build_window_for_box(seg_box); updated.has_value()) {
            region_ = updated;
        }
        return region_;
    }

    if (anchor_.has_value() && red_lines_compatible(*anchor_, *line, 18.0, 24.0 * scale_)) {
        const Rect base = union_box_.value_or(seg_box);
        const int ux0 = std::min(base.x, sx0);
        const int uy0 = std::min(base.y, sy0);
        const int ux1 = std::max(base.right(), sx1);
        const int uy1 = std::max(base.bottom(), sy1);
        union_box_ = Rect{ux0, uy0, ux1 - ux0, uy1 - uy0};
        anchor_ = *line;
        ++samples_;
    } else {
        anchor_ = *line;
        union_box_ = seg_box;
        samples_ = 1;
    }

    if (samples_ >= 2 && union_box_.has_value()) {
        region_ = build_window_for_box(*union_box_);
    }
    return region_;
}

TensionLineHit RedLineDetector::detect_tension_in_roi(const ImageView& frame,
                                                      const Rect& roi,
                                                      const IlluminantEstimate& illum,
                                                      double scale,
                                                      bool from_lock,
                                                      const AlignedReelBackground* aligned_bg,
                                                      LineTensionLevel prev_level) {
    std::optional<AlignedReelBackgroundView> bg_view_opt;
    if (aligned_bg != nullptr) {
        bg_view_opt = AlignedReelBackgroundView::from_owned(*aligned_bg);
    }
    const AlignedReelBackgroundView* bg_ptr = bg_view_opt.has_value() ? &(*bg_view_opt) : nullptr;
    TensionLineHit hit = detect_ridge_tension_in_roi(frame, roi, illum, scale, from_lock, bg_ptr, prev_level);
    if (!hit.is_red_danger()) {
        TensionLineHit strict = detect_strict_red_in_roi(frame, roi, illum, scale, from_lock, bg_ptr);
        if (strict.is_red_danger()) {
            return strict;
        }
    }
    return hit;
}

bool has_enough_raw_red_candidates_in_roi(const ImageView& frame,
                                          const Rect& roi,
                                          const IlluminantEstimate& illum,
                                          double scale) noexcept {
    if (frame.empty() || frame.channels() < 3) {
        return false;
    }
    const Rect rc = roi.clamped(frame.width(), frame.height());
    if (rc.w < 16 || rc.h < 16) {
        return false;
    }
    const double s = std::max(0.25, scale);
    const int min_red_px = std::max(24, static_cast<int>(std::lround(60.0 * s * s)));
    const int min_r_fast = illum.is_strong_sunset
                               ? 150
                               : (illum.cast == IlluminantCast::DarkNight
                                      ? 105
                                      : (illum.cast == IlluminantCast::CoolTwilight ? 125 : 140));
    const int min_rb_span = (illum.cast == IlluminantCast::DarkNight) ? 30 : 36;
    const ImageView crop = frame.subview(rc);
    const int ow = crop.width();
    const int oh = crop.height();
    const int osc = crop.channels();
    int cnt = 0;
    for (int y = 0; y < oh; ++y) {
        const std::uint8_t* srow = crop.row(y);
        for (int x = 0; x < ow; ++x) {
            const std::uint8_t* p = srow + x * osc;
            const int bv = p[0], gv = p[1], rv = p[2];
            if (rv < min_r_fast || rv < gv || rv < bv || (rv - std::min(gv, bv)) < min_rb_span) {
                continue;
            }
            if (++cnt >= min_red_px) {
                return true;
            }
        }
    }
    return false;
}

TensionLineHit RedLineDetector::detect_tension(const ImageView& frame,
                                               const CoordMapper& mapper,
                                               const IlluminantEstimate& illum,
                                               RoundLineLock* lock,
                                               ReelBackgroundModel* bg_model,
                                               std::optional<LineTensionLevel> prev_level_override) {
    const Rect full_roi = mapper.roi("red_line").clamped(frame.width(), frame.height());
    const double s = std::max(0.25, mapper.scale());
    const LineTensionLevel effective_prev =
        prev_level_override.value_or(lock != nullptr ? lock->last_level() : LineTensionLevel::None);

    // 惰性背景对齐：仅当画面确有红像素候选或脊线初判 RedDanger 需扣除静态红背景干扰时才执行相位相关 FFT，
    // 白/黄安全拉线帧（占 90%+）零 FFT 开销，且在数学上保持 100% 召回与零误报等价。
    bool bg_evaluated = false;
    std::optional<AlignedReelBackgroundView> aligned_bg;
    if (bg_model != nullptr) {
        bg_model->set_bounds(full_roi, s);
    }
    auto ensure_aligned_bg = [&]() -> const AlignedReelBackgroundView* {
        if (!bg_evaluated) {
            bg_evaluated = true;
            if (bg_model != nullptr && bg_model->has_baseline()) {
                aligned_bg = bg_model->aligned_bg_view(frame);
            }
        }
        return aligned_bg.has_value() ? &(*aligned_bg) : nullptr;
    };

    auto run_ridge_lazy = [&](const Rect& roi_r, bool from_lock_r) -> TensionLineHit {
        const bool need_bg_now = (bg_evaluated && aligned_bg.has_value());
        TensionLineHit hit = detect_ridge_tension_in_roi(
            frame, roi_r, illum, s, from_lock_r, need_bg_now ? &(*aligned_bg) : nullptr, effective_prev);
        if (hit.is_red_danger() && !bg_evaluated && bg_model != nullptr && bg_model->has_baseline()) {
            const AlignedReelBackgroundView* bg_ptr = ensure_aligned_bg();
            if (bg_ptr != nullptr) {
                hit = detect_ridge_tension_in_roi(frame, roi_r, illum, s, from_lock_r, bg_ptr, effective_prev);
            }
        }
        return hit;
    };

    auto run_strict_red_lazy = [&](const Rect& roi_r, bool from_lock_r) -> TensionLineHit {
        // 无 BG 红像素超集早退：若原始红像素不足 min_red_px，任何非负背景减除必然仍不足，免跑相位相关 FFT。
        if (!bg_evaluated && !has_enough_raw_red_candidates_in_roi(frame, roi_r, illum, s)) {
            return TensionLineHit{};
        }
        const AlignedReelBackgroundView* bg_ptr = ensure_aligned_bg();
        return detect_strict_red_in_roi(frame, roi_r, illum, s, from_lock_r, bg_ptr);
    };

    if (lock != nullptr) {
        lock->set_bounds(full_roi, s);
        if (const auto locked = lock->region(); locked.has_value()) {
            TensionLineHit locked_hit = run_ridge_lazy(*locked, /*from_lock_r=*/true);
            if (locked_hit.is_red_danger()) {
                (void)lock->observe(locked_hit.segment);
                lock->set_last_level(locked_hit.level);
                return locked_hit;
            }
            // 锁框内脊线未判红时，仅在锁框存在足够原始红像素时补做锁框严格红线校验（保留 from_lock_region 契约且免全图回退）。
            if (has_enough_raw_red_candidates_in_roi(frame, *locked, illum, s)) {
                TensionLineHit strict_locked = run_strict_red_lazy(*locked, /*from_lock_r=*/true);
                if (strict_locked.is_red_danger()) {
                    (void)lock->observe(strict_locked.segment);
                    lock->set_last_level(strict_locked.level);
                    return strict_locked;
                }
            }
            if (locked_hit.has_line_evidence()) {
                // 锁定区命中白/黄线时，直接单次全 ROI 严格红线安全网校验（天然覆盖锁框与全局，消除重复严红双扫）。
                TensionLineHit strict_full = run_strict_red_lazy(full_roi, /*from_lock_r=*/false);
                if (strict_full.is_red_danger()) {
                    lock->reset();
                    (void)lock->observe(strict_full.segment);
                    lock->set_last_level(strict_full.level);
                    return strict_full;
                }
                (void)lock->observe(locked_hit.segment);
                lock->set_last_level(locked_hit.level);
                return locked_hit;
            }
            // 锁定框内漏检时当帧立即回退全 ROI 并重置几何锁定（保留 effective_prev 供回退帧滞回）。
            lock->reset();
        }
    }

    TensionLineHit hit = run_ridge_lazy(full_roi, /*from_lock_r=*/false);
    if (!hit.is_red_danger()) {
        TensionLineHit strict = run_strict_red_lazy(full_roi, /*from_lock_r=*/false);
        if (strict.is_red_danger()) {
            hit = strict;
        }
    }
    if (lock != nullptr) {
        if (hit.has_line_evidence()) {
            (void)lock->observe(hit.segment);
        }
        lock->set_last_level(hit.level);
    }
    return hit;
}

std::optional<RedLineHit> RedLineDetector::detect_in_roi(const ImageView& frame,
                                                         const Rect& roi,
                                                         const IlluminantEstimate& illum,
                                                         double scale,
                                                         bool from_lock,
                                                         const AlignedReelBackground* aligned_bg,
                                                         LineTensionLevel prev_level) {
    const TensionLineHit hit = detect_tension_in_roi(frame, roi, illum, scale, from_lock, aligned_bg, prev_level);
    if (!hit.is_red_danger()) {
        return std::nullopt;
    }
    return hit.to_red_hit();
}

std::optional<RedLineHit> RedLineDetector::detect(const ImageView& frame,
                                                  const CoordMapper& mapper,
                                                  const IlluminantEstimate& illum,
                                                  RoundLineLock* lock,
                                                  ReelBackgroundModel* bg_model,
                                                  std::optional<LineTensionLevel> prev_level_override) {
    const TensionLineHit hit = detect_tension(frame, mapper, illum, lock, bg_model, prev_level_override);
    if (!hit.is_red_danger()) {
        return std::nullopt;
    }
    return hit.to_red_hit();
}

ReelLineProgressTracker::ReelLineProgressTracker(double min_approach_vel_720) noexcept
    : min_approach_vel_720_(std::clamp(min_approach_vel_720, 2.0, 120.0)) {}

void ReelLineProgressTracker::reset() noexcept {
    count_ = 0;
    has_motion_evidence_ = false;
    is_stalled_ = true;
    approach_vel_720_ = 0.0;
}

bool ReelLineProgressTracker::observe(double now_s, const TensionLineHit& hit, double scale) noexcept {
    const double s = std::max(0.25, scale);
    if (!hit.has_line_evidence()) {
        reset();
        return true;
    }
    const double len_720 = hit.length / s;
    if (len_720 < kMinLineLen720) {
        reset();
        return true;
    }
    if (count_ > 0) {
        const Sample& prev = samples_[count_ - 1];
        if (now_s < prev.ts_s || std::abs(len_720 - prev.length_720) > kMaxStepJump720) {
            reset();
        }
    }

    // 清理滑窗外陈旧样本（保持时间递增顺序）。
    std::size_t drop = 0;
    while (drop < count_ && (now_s - samples_[drop].ts_s) > kWindowS) {
        ++drop;
    }
    if (drop > 0) {
        for (std::size_t i = drop; i < count_; ++i) {
            samples_[i - drop] = samples_[i];
        }
        count_ -= drop;
    }

    if (count_ == kMaxSamples) {
        for (std::size_t i = 1; i < kMaxSamples; ++i) {
            samples_[i - 1] = samples_[i];
        }
        --count_;
    }
    samples_[count_++] = Sample{now_s, len_720};

    const double dt = (count_ >= 2) ? (samples_[count_ - 1].ts_s - samples_[0].ts_s) : 0.0;
    if (count_ >= 2 && dt >= kMinSpanS) {
        approach_vel_720_ = (samples_[0].length_720 - samples_[count_ - 1].length_720) / dt;
        has_motion_evidence_ = true;
        is_stalled_ = (approach_vel_720_ < min_approach_vel_720_);
    } else {
        approach_vel_720_ = 0.0;
        has_motion_evidence_ = false;
        is_stalled_ = true;
    }
    return is_stalled_;
}

RedLinePulser::RedLinePulser(const BackendCapability& cap,
                             int clear_confirm_frames,
                             double event_debounce_s,
                             ReelTensionConfig tension_cfg)
    : cap_(cap),
      clear_confirm_frames_(std::clamp(clear_confirm_frames, 1, 6)),
      event_debounce_s_(std::clamp(event_debounce_s, 0.05, 2.0)),
      tension_cfg_(tension_cfg) {
    tension_cfg_.round1_red_min_grace_s = std::clamp(tension_cfg_.round1_red_min_grace_s, 0.0, 0.25);
    tension_cfg_.round1_red_max_grace_s =
        std::clamp(tension_cfg_.round1_red_max_grace_s, tension_cfg_.round1_red_min_grace_s, 0.40);
    tension_cfg_.late_red_min_grace_s = std::clamp(tension_cfg_.late_red_min_grace_s, 0.0, 0.15);
    tension_cfg_.late_red_max_grace_s =
        std::clamp(tension_cfg_.late_red_max_grace_s, tension_cfg_.late_red_min_grace_s, 0.25);
    tension_cfg_.yellow_preempt_s = std::clamp(tension_cfg_.yellow_preempt_s, 0.08, 1.50);
    tension_cfg_.missing_line_release_s = std::clamp(tension_cfg_.missing_line_release_s, 0.02, 0.40);
    tension_cfg_.late_pulse_tap_scale = std::clamp(tension_cfg_.late_pulse_tap_scale, 0.50, 1.00);
    tension_cfg_.yellow_clear_confirm_s = std::clamp(tension_cfg_.yellow_clear_confirm_s, 0.08, 1.50);
}

void RedLinePulser::reset() {
    in_red_mode_ = false;
    red_latched_ = false;
    yellow_preempt_active_ = false;
    saw_line_evidence_ = false;
    missed_prev_ = false;
    last_evidence_level_ = LineTensionLevel::None;
    clear_streak_ = 0;
    safe_streak_ = 0;
    round_count_ = 1;
    red_since_s_.reset();
    yellow_since_s_.reset();
    recovery_yellow_since_s_.reset();
    last_evidence_s_.reset();
    lost_since_s_.reset();
    lost_next_tap_at_ = 0.0;
    next_tap_at_ = 0.0;
    last_event_s_ = -1e9;
    red_event_count_ = 0;
    yellow_preempt_count_ = 0;
    hold_heartbeat_at_ = 0.0;
}

double RedLinePulser::effective_red_grace_s(bool is_fish_stalled) const noexcept {
    if (round_count_ <= 1) {
        return is_fish_stalled ? tension_cfg_.round1_red_min_grace_s : tension_cfg_.round1_red_max_grace_s;
    }
    return is_fish_stalled ? tension_cfg_.late_red_min_grace_s : tension_cfg_.late_red_max_grace_s;
}

double RedLinePulser::remaining_red_grace_s(double now_s, bool is_fish_stalled) const noexcept {
    if (!red_since_s_.has_value() || in_red_mode_) {
        return 0.0;
    }
    const double target = effective_red_grace_s(is_fish_stalled);
    const double elapsed = std::max(0.0, now_s - *red_since_s_);
    return std::max(0.0, target - elapsed);
}

double RedLinePulser::pulse_duration_s() const {
    const double scale = (round_count_ >= 2) ? tension_cfg_.late_pulse_tap_scale : 1.0;
    return std::max(0.02, cap_.red_tap_pulse_s * scale);
}

void RedLinePulser::enter_red_recovery(double now_s, bool count_red_event) {
    in_red_mode_ = true;
    clear_streak_ = 0;
    safe_streak_ = 0;
    if (count_red_event && (now_s - last_event_s_) >= event_debounce_s_) {
        ++red_event_count_;
        last_event_s_ = now_s;
    }
    next_tap_at_ = now_s + std::max(0.0, cap_.red_initial_delay_s);
}

void RedLinePulser::finish_red_grace(double finish_now_s) {
    if (!in_red_mode_) {
        red_latched_ = true;
        enter_red_recovery(finish_now_s, /*count_red_event=*/true);
    }
}

PulseAction RedLinePulser::update(bool has_red_line, double now_s) {
    if (has_red_line) {
        clear_streak_ = 0;
        safe_streak_ = 0;
        red_latched_ = true;
        if (!in_red_mode_) {
            enter_red_recovery(now_s, /*count_red_event=*/true);
            return PulseAction::ReleaseAndWait;
        }
        if (now_s + 1e-9 >= next_tap_at_) {
            next_tap_at_ = now_s + std::max(0.02, pulse_duration_s()) + std::max(0.02, cap_.red_release_s);
            return PulseAction::PulseTapNow;
        }
        return PulseAction::ReleaseAndWait;
    }

    if (!in_red_mode_) {
        red_latched_ = false;
        return PulseAction::HoldContinuous;
    }
    ++clear_streak_;
    safe_streak_ = clear_streak_;
    if (clear_streak_ >= clear_confirm_frames_) {
        in_red_mode_ = false;
        red_latched_ = false;
        yellow_preempt_active_ = false;
        clear_streak_ = 0;
        safe_streak_ = 0;
        red_since_s_.reset();
        yellow_since_s_.reset();
        ++round_count_;
        return PulseAction::HoldContinuous;
    }
    // 仅 1 帧无红线仍处于确认期，保持松键防抖。
    return PulseAction::ReleaseAndWait;
}

PulseAction RedLinePulser::update_tension(const TensionStepInput& input) {
    const double now_s = input.now_s;
    const bool has_evidence = input.has_line_evidence && input.level != LineTensionLevel::None;

    // 1. 失线/水花遮挡分支（兼顾瞬态保护与防 0% 占空比死锁）：
    //    - 失线绝不可计作安全确认帧（safe_streak 清零），且瞬态失线绝不解除早红宽限计时；
    //    - 移动端画质压缩/水花/暗光下 Tier 1 易掉线，而 Tier 2 严格红线安全网每帧仍在巡检，
    //      因此严禁在任何失线分支陷入永久 0% 占空比纯松手（修复 2c1f74dc「拉半天拉不起来」回归）。
    if (!has_evidence) {
        safe_streak_ = 0;
        clear_streak_ = 0;
        yellow_since_s_.reset();
        recovery_yellow_since_s_.reset();
        const bool lost_after_evidence =
            saw_line_evidence_ &&
            (missed_prev_ || !last_evidence_s_.has_value() ||
             (now_s - *last_evidence_s_) + 1e-9 >= tension_cfg_.missing_line_release_s);
        missed_prev_ = true;
        if (!lost_since_s_.has_value()) {
            lost_since_s_ = now_s;
        }
        const double lost_dur_s = std::max(0.0, now_s - *lost_since_s_);

        // 1a. 红线/预泄压恢复态中失线：首帧瞬态仍松手保护；持续失线到达节拍则照常 PulseTapNow，
        //     若连续 >=0.90s 无任何红线证据则自动解锁恢复满拉，防止暗水花锁死 0% 占空比。
        if (in_red_mode_) {
            if (lost_dur_s >= 0.90) {
                in_red_mode_ = false;
                red_latched_ = false;
                yellow_preempt_active_ = false;
                saw_line_evidence_ = false;
                last_evidence_level_ = LineTensionLevel::None;
                red_since_s_.reset();
                lost_since_s_.reset();
                lost_next_tap_at_ = 0.0;
                ++round_count_;
                return PulseAction::HoldContinuous;
            }
            if (lost_dur_s + 1e-9 >= std::max(0.02, cap_.red_release_s) && now_s + 1e-9 >= next_tap_at_) {
                next_tap_at_ = now_s + std::max(0.02, pulse_duration_s()) + std::max(0.02, cap_.red_release_s);
                return PulseAction::PulseTapNow;
            }
            return PulseAction::ReleaseAndWait;
        }

        // 1b. 早红防抖锁（未入恢复态）遭遇失线：瞬态 (<0.15s) 严守原逻辑松手且不重置 red_since_s_；
        //     持续失线 >=0.45s 且无严格红线命中时自动解陈旧锁，中间窗口按脉冲点放维持拉鱼。
        if (red_latched_) {
            if (lost_dur_s >= 0.45) {
                red_latched_ = false;
                saw_line_evidence_ = false;
                last_evidence_level_ = LineTensionLevel::None;
                red_since_s_.reset();
                lost_since_s_.reset();
                lost_next_tap_at_ = 0.0;
                return PulseAction::HoldContinuous;
            }
            if (lost_dur_s >= 0.15 && now_s + 1e-9 >= next_tap_at_) {
                next_tap_at_ = now_s + std::max(0.02, pulse_duration_s()) + std::max(0.02, cap_.red_release_s);
                return PulseAction::PulseTapNow;
            }
            return PulseAction::ReleaseAndWait;
        }

        // 1c. 非红态失线：默认保持持续满拉（Tier 2 全 ROI 严格红线安全网每帧仍在兜底，避免海浪/水花遮挡白黄线误触发点放）；
        //     仅当显式开启 non_red_missing_line_release 时才走旧短松手/点放逻辑。
        if (!tension_cfg_.non_red_missing_line_release || !lost_after_evidence) {
            return PulseAction::HoldContinuous;
        }
        if (lost_next_tap_at_ <= 0.0) {
            lost_next_tap_at_ = now_s + std::max(0.02, cap_.red_release_s);
            return PulseAction::ReleaseAndWait;
        }
        if (last_evidence_level_ == LineTensionLevel::WhiteSafe && lost_dur_s >= 0.12) {
            return PulseAction::HoldContinuous;
        }
        if (lost_dur_s >= 0.50) {
            return PulseAction::HoldContinuous;
        }
        if (now_s + 1e-9 >= lost_next_tap_at_) {
            lost_next_tap_at_ = now_s + std::max(0.02, pulse_duration_s()) + std::max(0.02, cap_.red_release_s);
            return PulseAction::PulseTapNow;
        }
        return PulseAction::ReleaseAndWait;
    }

    saw_line_evidence_ = true;
    missed_prev_ = false;
    last_evidence_s_ = now_s;
    last_evidence_level_ = input.level;
    lost_since_s_.reset();
    lost_next_tap_at_ = 0.0;

    if (input.level == LineTensionLevel::YellowCaution) {
        if (!yellow_since_s_.has_value()) {
            yellow_since_s_ = now_s;
        }
    } else {
        yellow_since_s_.reset();
    }

    // 2. 安全白/绿态确认计数：仅连续 >= clear_confirm_frames（默认 2 帧）有证据 Safe 才解锁。
    if (input.level == LineTensionLevel::WhiteSafe) {
        ++safe_streak_;
        clear_streak_ = safe_streak_;
    } else {
        safe_streak_ = 0;
        clear_streak_ = 0;
    }
    const bool confirmed_safe = (safe_streak_ >= clear_confirm_frames_);

    // 3. 早红防抖锁置位/解锁（对照 IFishingTensionAlgorithm.cs:69-77）：
    //    一旦检出 RedDanger 立即置位 red_latched，未连续确认 Safe 前若出现单帧跌落，
    //    严禁重置 red_since_s_ 宽限计时或恢复满拉，必须保持松手防断线。
    if (input.level == LineTensionLevel::RedDanger) {
        red_latched_ = true;
    } else if (confirmed_safe) {
        red_latched_ = false;
        red_since_s_.reset();
    }

    if (red_latched_ && !in_red_mode_ && input.level != LineTensionLevel::RedDanger) {
        return PulseAction::ReleaseAndWait;
    }

    // 4. 红线危险态：轮次自适应宽限窗（第 1 轮 60~220ms，第 2+ 轮收紧至 20~65ms）+ 脉冲点放。
    if (input.level == LineTensionLevel::RedDanger) {
        recovery_yellow_since_s_.reset();
        if (!in_red_mode_) {
            if (!red_since_s_.has_value()) {
                red_since_s_ = now_s;
            }
            const double red_elapsed = std::max(0.0, now_s - *red_since_s_);
            const double grace_s = effective_red_grace_s(input.is_fish_stalled);
            if (red_elapsed + 1e-9 >= grace_s) {
                enter_red_recovery(now_s, /*count_red_event=*/true);
                return PulseAction::ReleaseAndWait;
            }
            return PulseAction::RedGraceHold;
        }
        // 已在黄线预泄压中升级为真红线时，补记一次红线事件（受防抖窗保护）。
        if (yellow_preempt_active_) {
            yellow_preempt_active_ = false;
            if ((now_s - last_event_s_) >= event_debounce_s_) {
                ++red_event_count_;
                last_event_s_ = now_s;
            }
        }
        if (now_s + 1e-9 >= next_tap_at_) {
            next_tap_at_ = now_s + std::max(0.02, pulse_duration_s()) + std::max(0.02, cap_.red_release_s);
            return PulseAction::PulseTapNow;
        }
        return PulseAction::ReleaseAndWait;
    }

    // 5. 黄线警告态：默认保持 100% 持续拉线，仅当真正变红（RedDanger）才切入频率松断；
    //    若显式开启 yellow_preempt_enabled，第 2 轮起持续黄线停滞 >= yellow_preempt_s 时提前松手预泄压；
    //    在默认纯红线模式下，若已处于红线恢复态但持续处于纯黄线无红线 >= yellow_clear_confirm_s (0.24s)，
    //    自动解锁恢复 100% 持续满拉，彻底根治巨型海鱼黄线 45s 锁死超时。
    if (input.level == LineTensionLevel::YellowCaution) {
        if (!in_red_mode_) {
            recovery_yellow_since_s_.reset();
            if (tension_cfg_.yellow_preempt_enabled &&
                round_count_ >= 2 && input.is_fish_stalled && yellow_since_s_.has_value() &&
                (now_s - *yellow_since_s_) + 1e-9 >= tension_cfg_.yellow_preempt_s) {
                in_red_mode_ = true;
                yellow_preempt_active_ = true;
                ++yellow_preempt_count_;
                next_tap_at_ = now_s + std::max(0.0, cap_.red_release_s);
                return PulseAction::ReleaseAndWait;
            }
            return PulseAction::HoldContinuous;
        }
        if (!tension_cfg_.yellow_preempt_enabled && !yellow_preempt_active_) {
            if (!recovery_yellow_since_s_.has_value()) {
                recovery_yellow_since_s_ = now_s;
            } else if ((now_s - *recovery_yellow_since_s_) + 1e-9 >= tension_cfg_.yellow_clear_confirm_s) {
                in_red_mode_ = false;
                red_latched_ = false;
                clear_streak_ = 0;
                safe_streak_ = 0;
                red_since_s_.reset();
                recovery_yellow_since_s_.reset();
                ++round_count_;
                return PulseAction::HoldContinuous;
            }
        }
        if (now_s + 1e-9 >= next_tap_at_) {
            next_tap_at_ = now_s + std::max(0.02, pulse_duration_s()) + std::max(0.02, cap_.red_release_s);
            return PulseAction::PulseTapNow;
        }
        return PulseAction::ReleaseAndWait;
    }

    recovery_yellow_since_s_.reset();

    // 6. 安全白/绿态：未进入恢复直接连续拉线；恢复中需连续确认 Safe 才解锁并推进拉扯轮次。
    if (!in_red_mode_) {
        return PulseAction::HoldContinuous;
    }
    if (confirmed_safe) {
        in_red_mode_ = false;
        yellow_preempt_active_ = false;
        clear_streak_ = 0;
        safe_streak_ = 0;
        red_since_s_.reset();
        ++round_count_;
        return PulseAction::HoldContinuous;
    }
    return PulseAction::ReleaseAndWait;
}

void RedLinePulser::mark_pulse_finished(double finish_now_s) {
    next_tap_at_ = finish_now_s + cap_.red_release_s;
}

MaaPetitRedFlushController::MaaPetitRedFlushController(const BackendCapability& cap,
                                                       MaaPetitRedFlushConfig cfg) noexcept
    : cfg_(cfg) {
    cfg_.red_hold_s = std::clamp(cfg_.red_hold_s, 0.06, 0.24);
    cfg_.red_release_s = std::clamp(cfg_.red_release_s, 0.035, 0.12);
    if (cap.mode == BackendMode::Accessibility) {
        cfg_.red_hold_s = std::min(cfg_.red_hold_s, std::max(0.08, cap.red_tap_pulse_s));
        cfg_.red_release_s = std::max(cfg_.red_release_s, cap.red_release_s);
    }
    cfg_.entry_min_hold_s = std::clamp(cfg_.entry_min_hold_s, 0.02, 0.15);
    cfg_.clear_confirm_white_frames = std::clamp(cfg_.clear_confirm_white_frames, 1, 4);
    cfg_.clear_confirm_other_frames = std::clamp(cfg_.clear_confirm_other_frames, 1, 4);
    cfg_.event_debounce_s = std::clamp(cfg_.event_debounce_s, 0.05, 2.0);
    cfg_.hard_max_hold_s = std::clamp(cfg_.hard_max_hold_s, cfg_.red_hold_s + 0.05, 0.55);
}

void MaaPetitRedFlushController::reset() noexcept {
    red_active_ = false;
    clear_streak_ = 0;
    red_event_count_ = 0;
    round_count_ = 1;
    last_event_s_ = -1e9;
    hold_started_s_.reset();
}

void MaaPetitRedFlushController::note_hold_started(double now_s) noexcept {
    if (!hold_started_s_.has_value()) {
        hold_started_s_ = now_s;
    }
}

void MaaPetitRedFlushController::note_released() noexcept {
    hold_started_s_.reset();
}

double MaaPetitRedFlushController::current_held_s(double now_s) const noexcept {
    if (!hold_started_s_.has_value()) {
        return 0.0;
    }
    return std::max(0.0, now_s - *hold_started_s_);
}

MaaPetitFlushAction MaaPetitRedFlushController::step(const TensionLineHit& hit,
                                                     double now_s,
                                                     double frame_overhead_s) noexcept {
    const double held_s = current_held_s(now_s);
    const double lookahead_s = std::clamp(frame_overhead_s, 0.025, 0.090);

    if (hit.is_red_danger()) {
        clear_streak_ = 0;
        if (!red_active_) {
            red_active_ = true;
            if ((now_s - last_event_s_) >= cfg_.event_debounce_s) {
                ++red_event_count_;
                last_event_s_ = now_s;
            }
            if (held_s + 1e-9 >= cfg_.entry_min_hold_s) {
                return MaaPetitFlushAction::FlushAndRehold;
            }
            return MaaPetitFlushAction::HoldContinuous;
        }
        if (held_s + 1e-9 >= cfg_.hard_max_hold_s ||
            held_s + 1e-9 >= cfg_.red_hold_s ||
            (held_s >= 0.110 && (held_s + 0.5 * lookahead_s) + 1e-9 >= cfg_.red_hold_s + 0.015)) {
            return MaaPetitFlushAction::FlushAndRehold;
        }
        return MaaPetitFlushAction::HoldContinuous;
    }

    if (!red_active_) {
        return MaaPetitFlushAction::HoldContinuous;
    }
    ++clear_streak_;
    const int req_clear = (hit.level == LineTensionLevel::WhiteSafe)
                              ? cfg_.clear_confirm_white_frames
                              : cfg_.clear_confirm_other_frames;
    if (clear_streak_ >= req_clear) {
        red_active_ = false;
        clear_streak_ = 0;
        ++round_count_;
        return MaaPetitFlushAction::HoldContinuous;
    }
    if (held_s + 1e-9 >= cfg_.red_hold_s) {
        return MaaPetitFlushAction::FlushAndRehold;
    }
    return MaaPetitFlushAction::HoldContinuous;
}

namespace detail {

void morph_1d_rows_i16(const std::int16_t* src, std::int16_t* dst, int w, int h, int k, bool is_max) {
    petit::morph_1d_rows_i16(src, dst, w, h, k, is_max, get_redline_scratch());
}

void morph_1d_cols_i16(const std::int16_t* src, std::int16_t* dst, int w, int h, int k, bool is_max) {
    petit::morph_1d_cols_i16(src, dst, w, h, k, is_max, get_redline_scratch());
}

} // namespace detail

} // namespace petit
