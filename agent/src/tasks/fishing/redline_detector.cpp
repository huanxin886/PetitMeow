#include "petit/redline_detector.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <deque>
#include <vector>

#include "petit/common/math/angle.hpp"

namespace petit {

namespace {

using common::kPi;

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

// O(W*H) 可分离 1D 滑动单调队列有符号红度腐蚀/膨胀（对齐 MaaPetit 11x11 连续有符号红度 Top-Hat，
// 使用 int16 避免正红度+128 截断，彻底扣除夕阳粉沙滩/红礁石大块背景红度，仅保留细红线峰值）。
void morph_1d_rows_i16(const std::int16_t* src, std::int16_t* dst, int w, int h, int k, bool is_max) {
    const int r = k / 2;
    std::vector<int> q(static_cast<std::size_t>(w + k + 2));
    for (int y = 0; y < h; ++y) {
        const std::int16_t* srow = src + static_cast<std::size_t>(y) * static_cast<std::size_t>(w);
        std::int16_t* drow = dst + static_cast<std::size_t>(y) * static_cast<std::size_t>(w);
        int head = 0;
        int tail = 0;
        auto push_idx = [&](int idx) {
            const int clamped = std::clamp(idx, 0, w - 1);
            const std::int16_t val = srow[clamped];
            while (tail > head) {
                const std::int16_t back_v = srow[std::clamp(q[static_cast<std::size_t>(tail - 1)], 0, w - 1)];
                if (is_max ? (back_v <= val) : (back_v >= val)) {
                    --tail;
                } else {
                    break;
                }
            }
            q[static_cast<std::size_t>(tail++)] = idx;
        };
        for (int i = -r; i < r; ++i) {
            push_idx(i);
        }
        for (int x = 0; x < w; ++x) {
            push_idx(x + r);
            while (head < tail && q[static_cast<std::size_t>(head)] < x - r) {
                ++head;
            }
            drow[x] = srow[std::clamp(q[static_cast<std::size_t>(head)], 0, w - 1)];
        }
    }
}

void morph_1d_cols_i16(const std::int16_t* src, std::int16_t* dst, int w, int h, int k, bool is_max) {
    const int r = k / 2;
    std::vector<int> q(static_cast<std::size_t>(h + k + 2));
    for (int x = 0; x < w; ++x) {
        int head = 0;
        int tail = 0;
        auto val_at = [&](int y) -> std::int16_t {
            const int cy = std::clamp(y, 0, h - 1);
            return src[static_cast<std::size_t>(cy) * static_cast<std::size_t>(w) + static_cast<std::size_t>(x)];
        };
        auto push_idx = [&](int idx) {
            const std::int16_t val = val_at(idx);
            while (tail > head) {
                const std::int16_t back_v = val_at(q[static_cast<std::size_t>(tail - 1)]);
                if (is_max ? (back_v <= val) : (back_v >= val)) {
                    --tail;
                } else {
                    break;
                }
            }
            q[static_cast<std::size_t>(tail++)] = idx;
        };
        for (int i = -r; i < r; ++i) {
            push_idx(i);
        }
        for (int y = 0; y < h; ++y) {
            push_idx(y + r);
            while (head < tail && q[static_cast<std::size_t>(head)] < y - r) {
                ++head;
            }
            dst[static_cast<std::size_t>(y) * static_cast<std::size_t>(w) + static_cast<std::size_t>(x)] =
                val_at(q[static_cast<std::size_t>(head)]);
        }
    }
}

struct RednessMaps {
    std::vector<std::int16_t> redness;
    std::vector<std::int16_t> tophat;
};

RednessMaps compute_signed_redness_tophat(const ImageView& crop, int ksize) {
    const int rw = crop.width();
    const int rh = crop.height();
    const int sc = crop.channels();
    const std::size_t n = static_cast<std::size_t>(rw) * static_cast<std::size_t>(rh);
    RednessMaps out;
    out.redness.resize(n, 0);
    out.tophat.resize(n, 0);
    for (int y = 0; y < rh; ++y) {
        const std::uint8_t* srow = crop.row(y);
        std::int16_t* rrow = out.redness.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(rw);
        for (int x = 0; x < rw; ++x) {
            const std::uint8_t* p = srow + x * sc;
            const int diff = static_cast<int>(p[2]) - std::max(static_cast<int>(p[0]), static_cast<int>(p[1]));
            rrow[x] = static_cast<std::int16_t>(diff);
        }
    }
    std::vector<std::int16_t> tmp(n, 0);
    std::vector<std::int16_t> eroded(n, 0);
    std::vector<std::int16_t> opened(n, 0);
    morph_1d_rows_i16(out.redness.data(), tmp.data(), rw, rh, ksize, /*is_max=*/false);
    morph_1d_cols_i16(tmp.data(), eroded.data(), rw, rh, ksize, /*is_max=*/false);
    morph_1d_rows_i16(eroded.data(), tmp.data(), rw, rh, ksize, /*is_max=*/true);
    morph_1d_cols_i16(tmp.data(), opened.data(), rw, rh, ksize, /*is_max=*/true);
    for (std::size_t i = 0; i < n; ++i) {
        const int th = static_cast<int>(out.redness[i]) - static_cast<int>(opened[i]);
        out.tophat[i] = static_cast<std::int16_t>(std::max(0, th));
    }
    return out;
}

} // namespace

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

    // 已锁定状态下：围绕当前活跃红线动态重居中 (±96*s, ±64*s)，紧跟鱼线横移而不掉锁。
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

std::optional<RedLineHit> RedLineDetector::detect_in_roi(const ImageView& frame,
                                                         const Rect& roi,
                                                         const IlluminantEstimate& illum,
                                                         double scale,
                                                         bool from_lock,
                                                         const AlignedReelBackground* aligned_bg) {
    if (frame.empty() || frame.channels() < 3) {
        return std::nullopt;
    }
    const Rect rc = roi.clamped(frame.width(), frame.height());
    if (rc.w < 16 || rc.h < 16) {
        return std::nullopt;
    }
    const double s = std::max(0.25, scale);
    const ImageView crop = frame.subview(rc);
    const int rw = crop.width();
    const int rh = crop.height();
    const int sc = crop.channels();

    // 同步电脑端 MaaPetit：11x11 有符号红度 Top-Hat (>=28) + 双侧连续红度脊对比度 (>=45) + Top-12 候选校验，
    // 彻底杜绝夕阳粉红沙滩白线被误判为红线脉冲连点，同时满检真实紧绷细红线。
    const int tophat_k = std::max(9, static_cast<int>(std::lround(11.0 * s)) | 1);
    const RednessMaps rmaps = compute_signed_redness_tophat(crop, tophat_k);
    constexpr int kMinTophat = 28;

    const bool use_aligned_bg =
        aligned_bg != nullptr && !aligned_bg->bg_red.empty() && !aligned_bg->bg_rg.empty() &&
        rc.x >= aligned_bg->bounds.x && rc.y >= aligned_bg->bounds.y &&
        rc.right() <= aligned_bg->bounds.right() && rc.bottom() <= aligned_bg->bounds.bottom() &&
        aligned_bg->bg_red.width() == aligned_bg->bounds.w &&
        aligned_bg->bg_red.height() == aligned_bg->bounds.h &&
        aligned_bg->bg_rg.width() == aligned_bg->bounds.w &&
        aligned_bg->bg_rg.height() == aligned_bg->bounds.h;
    const int bg_ox = use_aligned_bg ? (rc.x - aligned_bg->bounds.x) : 0;
    const int bg_oy = use_aligned_bg ? (rc.y - aligned_bg->bounds.y) : 0;
    const int min_delta_red = use_aligned_bg ? aligned_bg->min_delta_red : ReelBackgroundModel::kMinDeltaRed;

    Image red_mask(rw, rh, 1, 0);
    int red_count = 0;
    std::vector<Point> red_pts;
    const int min_r_fast = illum.is_strong_sunset
                               ? 150
                               : (illum.cast == IlluminantCast::DarkNight
                                      ? 105
                                      : (illum.cast == IlluminantCast::CoolTwilight ? 125 : 140));
    const int min_rb_span = (illum.cast == IlluminantCast::DarkNight) ? 30 : 36;
    for (int y = 0; y < rh; ++y) {
        const std::uint8_t* srow = crop.row(y);
        const std::int16_t* trow = rmaps.tophat.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(rw);
        std::uint8_t* mrow = red_mask.row(y);
        const std::uint8_t* bg_red_row = use_aligned_bg ? (aligned_bg->bg_red.row(bg_oy + y) + bg_ox) : nullptr;
        const std::uint8_t* bg_rg_row = use_aligned_bg ? (aligned_bg->bg_rg.row(bg_oy + y) + bg_ox) : nullptr;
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
                bool delta_ok = (red_pos - static_cast<int>(bg_red_row[x])) >= min_delta_red;
                if (!delta_ok && !illum.is_strong_sunset && hv >= 150 && hv <= 165 && sv >= 85 && vv >= 150) {
                    const int rg_pos = std::max(0, rv - gv);
                    delta_ok = (rg_pos - static_cast<int>(bg_rg_row[x])) >= min_delta_red;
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

    const int min_red_px = std::max(24, static_cast<int>(std::lround(60.0 * s * s)));
    if (red_count < min_red_px) {
        return std::nullopt;
    }

    static const Image kKernel3x3 = make_rect_kernel(3, 3);
    const Image dilated = dilate_binary(red_mask.view(), kKernel3x3.view(), 1);
    const int hough_thresh = std::max(12, static_cast<int>(std::lround(22.0 * s)));
    const double hough_min_len = 55.0 * s;
    const double min_euclid_len = 75.0 * s;
    const double max_line_gap = 16.0 * s;
    auto lines = hough_lines_p(dilated.view(), 1.0, kPi / 180.0,
                               hough_thresh, hough_min_len, max_line_gap);
    if (lines.empty()) {
        return std::nullopt;
    }

    std::sort(lines.begin(), lines.end(),
              [](const Segment& a, const Segment& b) { return a.length() > b.length(); });

    auto is_red_at = [&](int x, int y) -> bool {
        return x >= 0 && x < rw && y >= 0 && y < rh && red_mask.row(y)[x] != 0;
    };
    auto redness_at = [&](int x, int y) -> int {
        return static_cast<int>(rmaps.redness[static_cast<std::size_t>(y) * static_cast<std::size_t>(rw) +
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

        std::vector<double> thicknesses;
        std::vector<double> ridges;
        thicknesses.reserve(kSampleCount);
        ridges.reserve(kSampleCount);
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
                    if (red_mask.row(py)[px] != 0) {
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
            thicknesses.push_back(static_cast<double>(width));

            std::vector<double> pos_flank;
            std::vector<double> neg_flank;
            pos_flank.reserve(3);
            neg_flank.reserve(3);
            for (double off : kFlankAbsOffsets) {
                const int px1 = static_cast<int>(std::lround(pcx + nx * (off * s)));
                const int py1 = static_cast<int>(std::lround(pcy + ny * (off * s)));
                if (px1 >= 0 && px1 < rw && py1 >= 0 && py1 < rh) {
                    if (red_mask.row(py1)[px1] != 0) ++flank_red_hits;
                    pos_flank.push_back(static_cast<double>(redness_at(px1, py1)));
                }
                const int px2 = static_cast<int>(std::lround(pcx - nx * (off * s)));
                const int py2 = static_cast<int>(std::lround(pcy - ny * (off * s)));
                if (px2 >= 0 && px2 < rw && py2 >= 0 && py2 < rh) {
                    if (red_mask.row(py2)[px2] != 0) ++flank_red_hits;
                    neg_flank.push_back(static_cast<double>(redness_at(px2, py2)));
                }
            }
            if (!pos_flank.empty() && !neg_flank.empty()) {
                const double med_pos = median(std::move(pos_flank));
                const double med_neg = median(std::move(neg_flank));
                ridges.push_back(std::min(static_cast<double>(center_red) - med_pos,
                                          static_cast<double>(center_red) - med_neg));
            }
        }

        if (hit_samples < 26 || thicknesses.empty() || ridges.empty()) {
            continue;
        }
        const double med_thick = median(std::move(thicknesses));
        if (med_thick > 6.5 * s) {
            continue;
        }
        const double flank_ratio = static_cast<double>(flank_red_hits) /
                                   static_cast<double>(std::max(1, hit_samples * 6));
        if (flank_ratio > 0.18) {
            continue;
        }
        const double med_ridge = median(std::move(ridges));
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

        RedLineHit hit{};
        hit.segment = {rc.x + cand_seg.x1, rc.y + cand_seg.y1, rc.x + cand_seg.x2, rc.y + cand_seg.y2};
        hit.length = best_len;
        hit.median_thickness = med_thick;
        hit.flank_ratio = flank_ratio;
        hit.active_bins = active_bins;
        hit.strong_sunset_mode = illum.is_strong_sunset;
        hit.from_lock_region = from_lock;
        return hit;
    }
    return std::nullopt;
}

std::optional<RedLineHit> RedLineDetector::detect(const ImageView& frame,
                                                  const CoordMapper& mapper,
                                                  const IlluminantEstimate& illum,
                                                  RoundLineLock* lock,
                                                  ReelBackgroundModel* bg_model) {
    const Rect full_roi = mapper.roi("red_line").clamped(frame.width(), frame.height());
    const double s = std::max(0.25, mapper.scale());
    std::optional<AlignedReelBackground> aligned_bg;
    if (bg_model != nullptr) {
        bg_model->set_bounds(full_roi, s);
        aligned_bg = bg_model->aligned_bg(frame);
    }
    const AlignedReelBackground* bg_ptr = aligned_bg.has_value() ? &(*aligned_bg) : nullptr;
    if (lock != nullptr) {
        lock->set_bounds(full_roi, s);
        if (const auto locked = lock->region(); locked.has_value()) {
            if (auto hit = detect_in_roi(frame, *locked, illum, s, true, bg_ptr); hit.has_value()) {
                // 锁定命中后随活跃线段动态平移窗口，持续跟踪移动鱼线。
                (void)lock->observe(hit->segment);
                return hit;
            }
            // 锁定框内漏检时当帧立即回退全 ROI 并重置锁定，避免鱼大幅横移后漏防断线。
            lock->reset();
        }
    }
    auto hit = detect_in_roi(frame, full_roi, illum, s, false, bg_ptr);
    if (lock != nullptr && hit.has_value()) {
        (void)lock->observe(hit->segment);
    }
    return hit;
}

RedLinePulser::RedLinePulser(const BackendCapability& cap,
                             int clear_confirm_frames,
                             double event_debounce_s)
    : cap_(cap),
      clear_confirm_frames_(std::clamp(clear_confirm_frames, 1, 6)),
      event_debounce_s_(std::clamp(event_debounce_s, 0.05, 2.0)) {}

void RedLinePulser::reset() {
    in_red_mode_ = false;
    clear_streak_ = 0;
    next_tap_at_ = 0.0;
    last_event_s_ = -1e9;
    red_event_count_ = 0;
    hold_heartbeat_at_ = 0.0;
}

PulseAction RedLinePulser::update(bool has_red_line, double now_s) {
    if (has_red_line) {
        clear_streak_ = 0;
        if (!in_red_mode_) {
            in_red_mode_ = true;
            if ((now_s - last_event_s_) >= event_debounce_s_) {
                ++red_event_count_;
                last_event_s_ = now_s;
            }
            // 初见红线首帧立即松线卸除瞬时尖峰张力，经过 red_initial_delay_s (~60ms) 后进入
            // 同步电脑端的「一收一顿」脉冲点拉（~155ms 稳拉 + ~45ms 松线），既不断线也不因纯松手被鱼拖远。
            next_tap_at_ = now_s + std::max(0.0, cap_.red_initial_delay_s);
            return PulseAction::ReleaseAndWait;
        }
        if (now_s + 1e-9 >= next_tap_at_) {
            next_tap_at_ = now_s + std::max(0.02, cap_.red_tap_pulse_s) + std::max(0.02, cap_.red_release_s);
            return PulseAction::PulseTapNow;
        }
        return PulseAction::ReleaseAndWait;
    }

    if (!in_red_mode_) {
        return PulseAction::HoldContinuous;
    }
    ++clear_streak_;
    if (clear_streak_ >= clear_confirm_frames_) {
        in_red_mode_ = false;
        clear_streak_ = 0;
        return PulseAction::HoldContinuous;
    }
    // 仅 1 帧无红线仍处于确认期，保持松键防抖。
    return PulseAction::ReleaseAndWait;
}

void RedLinePulser::mark_pulse_finished(double finish_now_s) {
    next_tap_at_ = finish_now_s + cap_.red_release_s;
}

} // namespace petit
