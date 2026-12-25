#include "petit/frame_motion_gate.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>

namespace petit {

namespace {

// 64x36 核心游戏视野（避开顶栏状态条与底部左右摇杆/按键 HUD）。
constexpr int kCoreX0 = 6;
constexpr int kCoreX1 = 58;
constexpr int kCoreY0 = 5;
constexpr int kCoreY1 = 31;
constexpr int kCoreW = kCoreX1 - kCoreX0; // 52
constexpr int kCoreH = kCoreY1 - kCoreY0; // 26
constexpr int kMaxProjShift = 6;

// 160x90 鱼影初筛工作网格（与 320x180 水域掩膜严格 2:1 对齐，单像素对应 8x8@720p）。
constexpr int kFishGridW = 160;
constexpr int kFishGridH = 90;
constexpr int kFishGridPixels = kFishGridW * kFishGridH;
constexpr int kIntW = kFishGridW + 1;
constexpr int kIntH = kFishGridH + 1;
constexpr int kIntPixels = kIntW * kIntH;

inline std::uint8_t sample_pixel_luma(const std::uint8_t* p, int channels) noexcept {
    if (channels == 1) {
        return p[0];
    }
    return static_cast<std::uint8_t>((p[0] * 29 + p[1] * 150 + p[2] * 77) >> 8);
}

// 对 1D 投影序列在 [-kMaxProjShift, +kMaxProjShift] 内寻找最小 L1 匹配偏移并做三点抛物线亚像素细化。
double estimate_1d_shift(const double* a, const double* b, int len) noexcept {
    if (len <= 2 * kMaxProjShift + 4) {
        return 0.0;
    }
    double mean_a = 0.0;
    double mean_b = 0.0;
    for (int i = 0; i < len; ++i) {
        mean_a += a[i];
        mean_b += b[i];
    }
    mean_a /= static_cast<double>(len);
    mean_b /= static_cast<double>(len);

    double var_a = 0.0;
    double var_b = 0.0;
    for (int i = 0; i < len; ++i) {
        const double da = a[i] - mean_a;
        const double db = b[i] - mean_b;
        var_a += da * da;
        var_b += db * db;
    }
    // 平坦无纹理场景不强行拟合虚假位移。
    if (var_a < 4.0 * static_cast<double>(len) || var_b < 4.0 * static_cast<double>(len)) {
        return 0.0;
    }

    constexpr int kNumShifts = 2 * kMaxProjShift + 1;
    std::array<double, kNumShifts> costs{};
    int best_idx = kMaxProjShift;
    double best_cost = 1e18;
    for (int s = -kMaxProjShift; s <= kMaxProjShift; ++s) {
        const int i0 = std::max(0, -s);
        const int i1 = std::min(len, len - s);
        double sad = 0.0;
        const int overlap = std::max(1, i1 - i0);
        for (int i = i0; i < i1; ++i) {
            const double va = a[i] - mean_a;
            const double vb = b[i + s] - mean_b;
            sad += std::abs(va - vb);
        }
        const double cost = sad / static_cast<double>(overlap);
        const int idx = s + kMaxProjShift;
        costs[static_cast<std::size_t>(idx)] = cost;
        // 成本接近时优先保留较小位移，避免低频周期纹理引发跳变。
        if (cost < best_cost - 1e-6 ||
            (std::abs(cost - best_cost) <= 1e-6 && std::abs(s) < std::abs(best_idx - kMaxProjShift))) {
            best_cost = cost;
            best_idx = idx;
        }
    }

    double shift = static_cast<double>(best_idx - kMaxProjShift);
    if (best_idx > 0 && best_idx + 1 < kNumShifts) {
        const double c_l = costs[static_cast<std::size_t>(best_idx - 1)];
        const double c_0 = costs[static_cast<std::size_t>(best_idx)];
        const double c_r = costs[static_cast<std::size_t>(best_idx + 1)];
        const double denom = c_l - 2.0 * c_0 + c_r;
        if (denom > 1e-6) {
            const double delta = std::clamp(0.5 * (c_l - c_r) / denom, -0.5, 0.5);
            shift += delta;
        }
    }
    return shift;
}

inline int box_sum(const int* integral, int x0, int y0, int x1, int y1) noexcept {
    // 输入区间为闭区间 [x0, x1], [y0, y1]，已预先夹紧至 [0, kFishGridW-1] / [0, kFishGridH-1]。
    const int rx0 = x0;
    const int ry0 = y0;
    const int rx1 = x1 + 1;
    const int ry1 = y1 + 1;
    return integral[ry1 * kIntW + rx1] - integral[ry0 * kIntW + rx1] -
           integral[ry1 * kIntW + rx0] + integral[ry0 * kIntW + rx0];
}

// 将水域掩膜映射至 160x90 工作网格：
// 320x180 输入严格采用 2x2 AND（4 子像素全为水），杜绝将岸边陆地/木桥/石壁渗边像素纳入水域对比计算。
void map_water_mask_to_grid(const ImageView& water_mask_small,
                            std::array<std::uint8_t, kFishGridPixels>& out_mask,
                            int& out_water_pixels) noexcept {
    out_mask.fill(0u);
    out_water_pixels = 0;
    if (water_mask_small.empty() || water_mask_small.channels() != 1) {
        return;
    }
    const int mw = water_mask_small.width();
    const int mh = water_mask_small.height();
    // 避开最顶部 8% HUD 条与底部 7% 边缘 UI，同时完整覆盖 [55..650]@720p 的全部海面与鱼塘钓区。
    const int y_start = std::max(0, kFishGridH * 8 / 100);
    const int y_end = std::min(kFishGridH, kFishGridH * 92 / 100);

    if (mw == kFishGridW * 2 && mh == kFishGridH * 2) {
        for (int gy = y_start; gy < y_end; ++gy) {
            const std::uint8_t* r0 = water_mask_small.row(gy * 2);
            const std::uint8_t* r1 = water_mask_small.row(gy * 2 + 1);
            const int base = gy * kFishGridW;
            for (int gx = 0; gx < kFishGridW; ++gx) {
                const int mx = gx * 2;
                if (r0[mx] != 0u && r0[mx + 1] != 0u && r1[mx] != 0u && r1[mx + 1] != 0u) {
                    out_mask[static_cast<std::size_t>(base + gx)] = 1u;
                    ++out_water_pixels;
                }
            }
        }
        return;
    }

    for (int gy = y_start; gy < y_end; ++gy) {
        const int my = std::clamp((gy * 2 + 1) * mh / (kFishGridH * 2), 0, mh - 1);
        const std::uint8_t* mr = water_mask_small.row(my);
        const int base = gy * kFishGridW;
        for (int gx = 0; gx < kFishGridW; ++gx) {
            const int mx = std::clamp((gx * 2 + 1) * mw / (kFishGridW * 2), 0, mw - 1);
            if (mr[mx] != 0u) {
                out_mask[static_cast<std::size_t>(base + gx)] = 1u;
                ++out_water_pixels;
            }
        }
    }
}

} // namespace

double FrameMotionSample::shift_mag_thumb() const noexcept {
    return std::hypot(shift_x_thumb, shift_y_thumb);
}

FrameThumb64x36 FrameMotionGate::extract_thumb_64x36(const ImageView& frame_bgr) noexcept {
    FrameThumb64x36 out{};
    if (frame_bgr.empty() || frame_bgr.width() <= 0 || frame_bgr.height() <= 0 ||
        (frame_bgr.channels() != 1 && frame_bgr.channels() < 3)) {
        return out;
    }
    const int fw = frame_bgr.width();
    const int fh = frame_bgr.height();
    const int ch = frame_bgr.channels();

    // 预计算每行/列 2 点对角采样坐标（总计 4608 次整数访存，无浮点运算，实测 < 0.05ms）。
    std::array<int, FrameThumb64x36::kWidth> sx0{};
    std::array<int, FrameThumb64x36::kWidth> sx1{};
    for (int gx = 0; gx < FrameThumb64x36::kWidth; ++gx) {
        sx0[static_cast<std::size_t>(gx)] =
            std::clamp((gx * 4 + 1) * fw / (FrameThumb64x36::kWidth * 4), 0, fw - 1) * ch;
        sx1[static_cast<std::size_t>(gx)] =
            std::clamp((gx * 4 + 3) * fw / (FrameThumb64x36::kWidth * 4), 0, fw - 1) * ch;
    }

    for (int gy = 0; gy < FrameThumb64x36::kHeight; ++gy) {
        const int sy0 = std::clamp((gy * 4 + 1) * fh / (FrameThumb64x36::kHeight * 4), 0, fh - 1);
        const int sy1 = std::clamp((gy * 4 + 3) * fh / (FrameThumb64x36::kHeight * 4), 0, fh - 1);
        const std::uint8_t* r0 = frame_bgr.row(sy0);
        const std::uint8_t* r1 = frame_bgr.row(sy1);
        const int row_base = gy * FrameThumb64x36::kWidth;
        for (int gx = 0; gx < FrameThumb64x36::kWidth; ++gx) {
            const int l0 = sample_pixel_luma(r0 + sx0[static_cast<std::size_t>(gx)], ch);
            const int l1 = sample_pixel_luma(r1 + sx1[static_cast<std::size_t>(gx)], ch);
            out.luma[static_cast<std::size_t>(row_base + gx)] = static_cast<std::uint8_t>((l0 + l1) >> 1);
        }
    }
    out.valid = true;
    return out;
}

FrameMotionSample FrameMotionGate::compare_thumbs(const FrameThumb64x36& prev,
                                                  const FrameThumb64x36& cur) noexcept {
    FrameMotionSample out{};
    if (!prev.valid || !cur.valid) {
        return out;
    }

    std::array<double, kCoreW> prev_col{};
    std::array<double, kCoreW> cur_col{};
    std::array<double, kCoreH> prev_row{};
    std::array<double, kCoreH> cur_row{};

    int diff_sum = 0;
    for (int y = 0; y < kCoreH; ++y) {
        const int gy = kCoreY0 + y;
        const int base = gy * FrameThumb64x36::kWidth + kCoreX0;
        int pr_sum = 0;
        int cr_sum = 0;
        for (int x = 0; x < kCoreW; ++x) {
            const std::size_t idx = static_cast<std::size_t>(base + x);
            const int pv = prev.luma[idx];
            const int cv = cur.luma[idx];
            diff_sum += std::abs(cv - pv);
            pr_sum += pv;
            cr_sum += cv;
            prev_col[static_cast<std::size_t>(x)] += static_cast<double>(pv);
            cur_col[static_cast<std::size_t>(x)] += static_cast<double>(cv);
        }
        prev_row[static_cast<std::size_t>(y)] = static_cast<double>(pr_sum) / static_cast<double>(kCoreW);
        cur_row[static_cast<std::size_t>(y)] = static_cast<double>(cr_sum) / static_cast<double>(kCoreW);
    }
    for (int x = 0; x < kCoreW; ++x) {
        prev_col[static_cast<std::size_t>(x)] /= static_cast<double>(kCoreH);
        cur_col[static_cast<std::size_t>(x)] /= static_cast<double>(kCoreH);
    }

    out.valid = true;
    out.mad = static_cast<double>(diff_sum) / static_cast<double>(kCoreW * kCoreH);
    out.shift_x_thumb = estimate_1d_shift(prev_col.data(), cur_col.data(), kCoreW);
    out.shift_y_thumb = estimate_1d_shift(prev_row.data(), cur_row.data(), kCoreH);
    return out;
}

double FrameMotionGate::masked_thumb_mad(const FrameThumb64x36& prev,
                                         const FrameThumb64x36& cur,
                                         const ImageView& region_mask_small,
                                         int* out_masked_cells) noexcept {
    if (out_masked_cells != nullptr) {
        *out_masked_cells = 0;
    }
    if (!prev.valid || !cur.valid || region_mask_small.empty() || region_mask_small.channels() != 1) {
        return 255.0;
    }
    const int mw = region_mask_small.width();
    const int mh = region_mask_small.height();
    int diff_sum = 0;
    int cnt = 0;
    for (int gy = kCoreY0; gy < kCoreY1; ++gy) {
        const int my = std::clamp((gy * 2 + 1) * mh / (FrameThumb64x36::kHeight * 2), 0, mh - 1);
        const std::uint8_t* mrow = region_mask_small.row(my);
        const int base = gy * FrameThumb64x36::kWidth;
        for (int gx = kCoreX0; gx < kCoreX1; ++gx) {
            const int mx = std::clamp((gx * 2 + 1) * mw / (FrameThumb64x36::kWidth * 2), 0, mw - 1);
            if (mrow[mx] == 0u) {
                continue;
            }
            const std::size_t idx = static_cast<std::size_t>(base + gx);
            diff_sum += std::abs(static_cast<int>(cur.luma[idx]) - static_cast<int>(prev.luma[idx]));
            ++cnt;
        }
    }
    if (out_masked_cells != nullptr) {
        *out_masked_cells = cnt;
    }
    return (cnt > 0) ? (static_cast<double>(diff_sum) / static_cast<double>(cnt)) : 255.0;
}

WaterFishCandidateResult FrameMotionGate::check_water_fish_candidate(
    const ImageView& frame_bgr,
    const ImageView& water_mask_small,
    const ImageView* prev_frame_bgr,
    const WaterFishCandidateConfig& cfg) noexcept {
    WaterFishCandidateResult out{};
    // 异常非法输入保守放行（宁保守不漏鱼）；正常帧但无有效水域时返回 false。
    if (frame_bgr.empty() || frame_bgr.channels() < 3) {
        out.has_candidate = true;
        return out;
    }
    if (water_mask_small.empty() || water_mask_small.channels() != 1) {
        out.has_candidate = false;
        return out;
    }

    // 复用线程局部静态缓冲区实现热路径零堆分配（单线程/多线程均安全）。
    struct Workspace {
        std::array<std::uint8_t, kFishGridPixels> wmask{};
        std::array<std::uint8_t, kFishGridPixels> luma{};
        std::array<std::int16_t, kFishGridPixels> warm{};
        std::array<std::uint8_t, kFishGridPixels> chroma{};
        std::array<std::uint8_t, kFishGridPixels> diff{};
        std::array<int, kIntPixels> sum_cnt{};
        std::array<int, kIntPixels> sum_luma{};
        std::array<int, kIntPixels> sum_warm{};
        std::array<std::uint8_t, kFishGridPixels> resp_mask{};
        std::array<float, kFishGridPixels> resp_strength{};
        std::array<std::uint8_t, kFishGridPixels> visited{};
        std::array<int, kFishGridPixels> bfs_q{};
    };
    static thread_local Workspace ws;

    map_water_mask_to_grid(water_mask_small, ws.wmask, out.water_pixels);
    if (out.water_pixels < std::max(1, cfg.min_water_pixels)) {
        out.has_candidate = false;
        return out;
    }
    // 极窄水域（如仅剩 <1% 画面的狭长水缝）跳过粗筛保守放行，防止狭窄边缘漏鱼。
    if (out.water_pixels < cfg.narrow_water_passthrough_px) {
        out.has_candidate = true;
        return out;
    }

    const int fw = frame_bgr.width();
    const int fh = frame_bgr.height();
    const int ch = frame_bgr.channels();
    const bool has_prev = (prev_frame_bgr != nullptr && !prev_frame_bgr->empty() &&
                           prev_frame_bgr->width() == fw && prev_frame_bgr->height() == fh &&
                           prev_frame_bgr->channels() >= 3);
    const int prev_ch = has_prev ? prev_frame_bgr->channels() : 0;

    std::array<int, kFishGridW> sx0_off{};
    std::array<int, kFishGridW> sx1_off{};
    std::array<int, kFishGridW> psx_off{};
    for (int gx = 0; gx < kFishGridW; ++gx) {
        const int sx0 = std::clamp((gx * 4 + 1) * fw / (kFishGridW * 4), 0, fw - 1);
        const int sx1 = std::clamp((gx * 4 + 3) * fw / (kFishGridW * 4), 0, fw - 1);
        const int sxm = std::clamp((gx * 2 + 1) * fw / (kFishGridW * 2), 0, fw - 1);
        sx0_off[static_cast<std::size_t>(gx)] = sx0 * ch;
        sx1_off[static_cast<std::size_t>(gx)] = sx1 * ch;
        psx_off[static_cast<std::size_t>(gx)] = sxm * prev_ch;
    }

    // Step 1：仅在水域掩膜像素上做 2 点对角抗混叠采样（每格对应 8x8@720p），
    // 计算亮度、暖色度 (R-B) 与色度跨度，并同步构建 3 张带掩膜积分图。
    ws.sum_cnt.fill(0);
    ws.sum_luma.fill(0);
    ws.sum_warm.fill(0);
    int total_diff = 0;
    for (int gy = 0; gy < kFishGridH; ++gy) {
        const int sy0 = std::clamp((gy * 4 + 1) * fh / (kFishGridH * 4), 0, fh - 1);
        const int sy1 = std::clamp((gy * 4 + 3) * fh / (kFishGridH * 4), 0, fh - 1);
        const int sym = std::clamp((gy * 2 + 1) * fh / (kFishGridH * 2), 0, fh - 1);
        const std::uint8_t* frow0 = frame_bgr.row(sy0);
        const std::uint8_t* frow1 = frame_bgr.row(sy1);
        const std::uint8_t* prow = has_prev ? prev_frame_bgr->row(sym) : nullptr;
        const int gbase = gy * kFishGridW;
        const int prev_ibase = gy * kIntW;
        const int cur_ibase = (gy + 1) * kIntW;
        int row_cnt = 0;
        int row_luma = 0;
        int row_warm = 0;
        for (int gx = 0; gx < kFishGridW; ++gx) {
            const std::size_t idx = static_cast<std::size_t>(gbase + gx);
            if (ws.wmask[idx] != 0u) {
                const std::uint8_t* p0 = frow0 + sx0_off[static_cast<std::size_t>(gx)];
                const std::uint8_t* p1 = frow1 + sx1_off[static_cast<std::size_t>(gx)];
                const int b = (static_cast<int>(p0[0]) + static_cast<int>(p1[0])) >> 1;
                const int g = (static_cast<int>(p0[1]) + static_cast<int>(p1[1])) >> 1;
                const int r = (static_cast<int>(p0[2]) + static_cast<int>(p1[2])) >> 1;
                const int lum = (b * 29 + g * 150 + r * 77) >> 8;
                const int wrm = r - b;
                const int cspan = std::max({b, g, r}) - std::min({b, g, r});
                ws.luma[idx] = static_cast<std::uint8_t>(lum);
                ws.warm[idx] = static_cast<std::int16_t>(wrm);
                ws.chroma[idx] = static_cast<std::uint8_t>(cspan);
                ++row_cnt;
                row_luma += lum;
                row_warm += wrm;
                if (has_prev) {
                    const std::uint8_t* pp = prow + psx_off[static_cast<std::size_t>(gx)];
                    const int plum = (pp[0] * 29 + pp[1] * 150 + pp[2] * 77) >> 8;
                    const int d = std::abs(lum - plum);
                    ws.diff[idx] = static_cast<std::uint8_t>(d);
                    total_diff += d;
                }
            }
            const int ci = cur_ibase + gx + 1;
            const int pi = prev_ibase + gx + 1;
            ws.sum_cnt[static_cast<std::size_t>(ci)] = ws.sum_cnt[static_cast<std::size_t>(pi)] + row_cnt;
            ws.sum_luma[static_cast<std::size_t>(ci)] = ws.sum_luma[static_cast<std::size_t>(pi)] + row_luma;
            ws.sum_warm[static_cast<std::size_t>(ci)] = ws.sum_warm[static_cast<std::size_t>(pi)] + row_warm;
        }
    }

    const double mean_water_diff =
        (has_prev && out.water_pixels > 0)
            ? (static_cast<double>(total_diff) / static_cast<double>(out.water_pixels))
            : 255.0;
    const bool use_motion_boost = has_prev && (mean_water_diff <= cfg.max_global_motion_mad);

    // Step 2：O(1) 积分图双尺度局部对比度（用单格 8x8@720p 中心值对比 7x7 / 11x11 外环水域均值，
    // 避免 3x3 盒平均稀释细长鱼影，并结合暗夜水面自适应亮度缩放与纯白浪花排斥）。
    ws.resp_mask.fill(0u);
    const double safe_dark_thr = std::max(1.0, cfg.dark_contrast_thr);
    const double safe_bright_thr = std::max(1.0, cfg.bright_contrast_thr);
    const double safe_warm_thr = std::max(1.0, cfg.warm_contrast_thr);
    const double safe_mot_thr = std::max(1.0, cfg.motion_contrast_thr);

    for (int gy = 0; gy < kFishGridH; ++gy) {
        const int gbase = gy * kFishGridW;
        const bool in_avatar_y = (gy >= 34 && gy <= 56);
        const int y_m0 = std::max(0, gy - 3);
        const int y_m1 = std::min(kFishGridH - 1, gy + 3);
        const int y_o0 = std::max(0, gy - 5);
        const int y_o1 = std::min(kFishGridH - 1, gy + 5);
        for (int gx = 0; gx < kFishGridW; ++gx) {
            if (in_avatar_y && gx >= 74 && gx <= 86) {
                continue;
            }
            const std::size_t idx = static_cast<std::size_t>(gbase + gx);
            // map_water_mask_to_grid 已通过 2x2 AND 剔除岸线渗边，此处不再额外内缩避免漏检近岸鱼影。
            if (ws.wmask[idx] == 0u) {
                continue;
            }
            const double cur_luma = static_cast<double>(ws.luma[idx]);
            const double cur_warm = static_cast<double>(ws.warm[idx]);
            const bool is_white_foam = (ws.luma[idx] >= 188u && ws.chroma[idx] <= 34u);

            double dark_c = 0.0;
            double bright_c = 0.0;
            double warm_c = 0.0;
            double ref_bg_luma = cur_luma;

            // 中环 7x7 减去自身 1 格（对中小型细长鱼影最敏感）
            const int x_m0 = std::max(0, gx - 3);
            const int x_m1 = std::min(kFishGridW - 1, gx + 3);
            const int m_tot = box_sum(ws.sum_cnt.data(), x_m0, y_m0, x_m1, y_m1);
            const int m_ring_cnt = m_tot - 1;
            if (m_ring_cnt >= 16) {
                const double m_luma =
                    static_cast<double>(box_sum(ws.sum_luma.data(), x_m0, y_m0, x_m1, y_m1) - ws.luma[idx]) /
                    static_cast<double>(m_ring_cnt);
                const double m_warm =
                    static_cast<double>(box_sum(ws.sum_warm.data(), x_m0, y_m0, x_m1, y_m1) - ws.warm[idx]) /
                    static_cast<double>(m_ring_cnt);
                ref_bg_luma = m_luma;
                dark_c = std::max(dark_c, m_luma - cur_luma);
                if (!is_white_foam && ws.chroma[idx] >= 26u) {
                    bright_c = std::max(bright_c, cur_luma - m_luma);
                }
                if (!is_white_foam && cur_luma >= m_luma - 12.0) {
                    warm_c = std::max(warm_c, cur_warm - m_warm);
                }
            }

            // 外环 11x11 减去内 3x3（捕获中大型鱼影，防止大鱼身占满 7x7 时自我抵消）
            const int x_o0 = std::max(0, gx - 5);
            const int x_o1 = std::min(kFishGridW - 1, gx + 5);
            const int x_i0 = std::max(0, gx - 1);
            const int x_i1 = std::min(kFishGridW - 1, gx + 1);
            const int y_i0 = std::max(0, gy - 1);
            const int y_i1 = std::min(kFishGridH - 1, gy + 1);
            const int in_cnt = box_sum(ws.sum_cnt.data(), x_i0, y_i0, x_i1, y_i1);
            const int o_tot = box_sum(ws.sum_cnt.data(), x_o0, y_o0, x_o1, y_o1);
            const int o_ring_cnt = o_tot - in_cnt;
            if (o_ring_cnt >= 40) {
                const int in_l_sum = box_sum(ws.sum_luma.data(), x_i0, y_i0, x_i1, y_i1);
                const int in_w_sum = box_sum(ws.sum_warm.data(), x_i0, y_i0, x_i1, y_i1);
                const double o_luma =
                    static_cast<double>(box_sum(ws.sum_luma.data(), x_o0, y_o0, x_o1, y_o1) - in_l_sum) /
                    static_cast<double>(o_ring_cnt);
                const double o_warm =
                    static_cast<double>(box_sum(ws.sum_warm.data(), x_o0, y_o0, x_o1, y_o1) - in_w_sum) /
                    static_cast<double>(o_ring_cnt);
                ref_bg_luma = std::max(ref_bg_luma, o_luma);
                dark_c = std::max(dark_c, o_luma - cur_luma);
                if (!is_white_foam && ws.chroma[idx] >= 26u) {
                    bright_c = std::max(bright_c, cur_luma - o_luma);
                }
                if (!is_white_foam && cur_luma >= o_luma - 12.0) {
                    warm_c = std::max(warm_c, cur_warm - o_warm);
                }
            }

            // 按局部水面背景亮度自适应缩放暗鱼门槛（暗夜低照度水面 V≈40 时自动下调绝对门槛，避免漏掉暗夜低对比鱼影）。
            const double dark_scale = std::clamp(ref_bg_luma / 110.0, 0.45, 1.15);
            const double eff_dark_thr = std::max(5.5, safe_dark_thr * dark_scale);

            double mot_c = 0.0;
            if (use_motion_boost) {
                mot_c = std::max(0.0, static_cast<double>(ws.diff[idx]) - mean_water_diff);
            }

            const double norm_dark = dark_c / eff_dark_thr;
            const double norm_bright = bright_c / safe_bright_thr;
            const double norm_warm = warm_c / safe_warm_thr;
            const double norm_mot = use_motion_boost ? (mot_c / safe_mot_thr) : 0.0;

            out.peak_dark_contrast = std::max(out.peak_dark_contrast, dark_c / dark_scale);
            out.peak_bright_contrast = std::max(out.peak_bright_contrast, bright_c);
            out.peak_warm_contrast = std::max(out.peak_warm_contrast, warm_c);
            out.peak_motion_contrast = std::max(out.peak_motion_contrast, mot_c);

            const double norm_score = std::max({norm_dark, norm_bright, norm_warm, norm_mot});
            if (norm_score >= 1.0) {
                ws.resp_mask[idx] = 1u;
                ws.resp_strength[idx] = static_cast<float>(norm_score);
                ++out.candidate_pixels;
            }
        }
    }

    if (out.candidate_pixels < std::max(1, cfg.min_blob_pixels)) {
        out.has_candidate = false;
        return out;
    }

    // Step 3：4 邻域连通团块验证，保留全部紧凑鱼影及多鱼聚合团块（不误杀大鱼群）。
    ws.visited.fill(0u);
    const int min_blob = std::max(1, cfg.min_blob_pixels);
    const float peak_req = static_cast<float>(std::max(1.0, cfg.strong_peak_scale));
    for (int i = 0; i < kFishGridPixels; ++i) {
        const std::size_t ui = static_cast<std::size_t>(i);
        if (ws.resp_mask[ui] == 0u || ws.visited[ui] != 0u) {
            continue;
        }
        int head = 0;
        int tail = 0;
        ws.visited[ui] = 1u;
        ws.bfs_q[static_cast<std::size_t>(tail++)] = i;
        float blob_peak = ws.resp_strength[ui];
        while (head < tail) {
            const int cur = ws.bfs_q[static_cast<std::size_t>(head++)];
            const int cx = cur % kFishGridW;
            const int cy = cur / kFishGridW;
            constexpr int kDx[4] = {1, -1, 0, 0};
            constexpr int kDy[4] = {0, 0, 1, -1};
            for (int d = 0; d < 4; ++d) {
                const int nx = cx + kDx[d];
                const int ny = cy + kDy[d];
                if (nx < 0 || nx >= kFishGridW || ny < 0 || ny >= kFishGridH) {
                    continue;
                }
                const int nidx = ny * kFishGridW + nx;
                const std::size_t un = static_cast<std::size_t>(nidx);
                if (ws.resp_mask[un] != 0u && ws.visited[un] == 0u) {
                    ws.visited[un] = 1u;
                    ws.bfs_q[static_cast<std::size_t>(tail++)] = nidx;
                    blob_peak = std::max(blob_peak, ws.resp_strength[un]);
                }
            }
        }
        out.max_blob_pixels = std::max(out.max_blob_pixels, tail);
        if (tail >= min_blob && (blob_peak >= peak_req || tail >= min_blob * 2)) {
            out.has_candidate = true;
            return out;
        }
    }

    out.has_candidate = false;
    return out;
}

void FrameMotionGate::invalidate() noexcept {
    has_anchor_ = false;
    anchor_thumb_.valid = false;
    anchor_time_s_ = -1e9;
    consecutive_reuses_ = 0;
}

SegReuseDecision FrameMotionGate::evaluate_seg_reuse(const FrameThumb64x36& cur_thumb,
                                                     double now_s,
                                                     bool allow_reuse_this_tick,
                                                     const SegReuseConfig& cfg) noexcept {
    SegReuseDecision out{};
    out.consecutive_reuses = consecutive_reuses_;

    if (!allow_reuse_this_tick) {
        invalidate();
        out.reason = "action_changed";
        return out;
    }
    if (!has_anchor_ || !anchor_thumb_.valid || !cur_thumb.valid) {
        out.reason = "no_anchor";
        return out;
    }
    const int hard_limit = std::clamp(cfg.max_consecutive_reuses, 1, SegReuseConfig::kHardMaxConsecutiveReuses);
    if (consecutive_reuses_ >= hard_limit) {
        out.reason = "streak_limit";
        return out;
    }
    const double age_s = now_s - anchor_time_s_;
    if (age_s < 0.0 || (cfg.max_age_s > 0.0 && age_s > cfg.max_age_s)) {
        out.reason = "age_limit";
        return out;
    }

    const FrameMotionSample motion = compare_thumbs(anchor_thumb_, cur_thumb);
    if (!motion.valid) {
        out.reason = "motion_invalid";
        return out;
    }
    out.mad_vs_anchor = motion.mad;
    out.shift_vs_anchor = motion.shift_mag_thumb();
    if (motion.mad >= cfg.max_mad) {
        out.reason = "mad_exceeded";
        return out;
    }
    if (out.shift_vs_anchor > cfg.max_shift_thumb_px) {
        out.reason = "shift_exceeded";
        return out;
    }

    out.can_reuse = true;
    out.reason = "reused";
    return out;
}

void FrameMotionGate::commit_fresh_seg(const FrameThumb64x36& anchor_thumb, double now_s) noexcept {
    if (!anchor_thumb.valid) {
        invalidate();
        return;
    }
    anchor_thumb_ = anchor_thumb;
    has_anchor_ = true;
    anchor_time_s_ = now_s;
    consecutive_reuses_ = 0;
}

void FrameMotionGate::record_reused_tick() noexcept {
    if (has_anchor_) {
        ++consecutive_reuses_;
    }
}

bool FrameMotionGate::is_full_detect_due(double now_s, double fallback_interval_s) const noexcept {
    if (!std::isfinite(now_s) || fallback_interval_s <= 0.0) {
        return true;
    }
    // 首次或时钟回拨均立即触发全量检测，严禁长期跳过。
    return last_full_detect_s_ < -1e8 || now_s < last_full_detect_s_ ||
           (now_s - last_full_detect_s_) >= fallback_interval_s;
}

void FrameMotionGate::mark_full_detect_ran(double now_s) noexcept {
    last_full_detect_s_ = now_s;
}

void FrameMotionGate::reset_full_detect_timer() noexcept {
    last_full_detect_s_ = -1e9;
}

} // namespace petit
