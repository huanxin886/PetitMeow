#include "petit/common/vision/mask_ops.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>

#include "petit/common/vision/color.hpp"

namespace petit::common {

namespace {

inline double sample_luma(const std::uint8_t* row, int x, int channels) noexcept {
    if (channels == 1) {
        return static_cast<double>(row[x]);
    }
    const std::uint8_t* p = row + static_cast<std::size_t>(x) * static_cast<std::size_t>(channels);
    return luma_rec601(p[0], p[1], p[2]);
}

inline bool is_valid_luma_channels(int ch) noexcept {
    return ch == 1 || ch >= 3;
}

} // namespace

bool mask_or_inplace(Image& dst, const ImageView& src, std::uint8_t thresh) noexcept {
    if (dst.empty() || src.empty() || dst.channels() != 1 || src.channels() != 1 ||
        dst.width() != src.width() || dst.height() != src.height()) {
        return false;
    }
    const int w = dst.width();
    const int h = dst.height();
    for (int y = 0; y < h; ++y) {
        std::uint8_t* dr = dst.row(y);
        const std::uint8_t* sr = src.row(y);
        for (int x = 0; x < w; ++x) {
            if (sr[x] > thresh) {
                dr[x] = 255u;
            }
        }
    }
    return true;
}

bool mask_subtract_inplace(Image& dst, const ImageView& sub, std::uint8_t thresh) noexcept {
    if (dst.empty() || sub.empty() || dst.channels() != 1 || sub.channels() != 1 ||
        dst.width() != sub.width() || dst.height() != sub.height()) {
        return false;
    }
    const int w = dst.width();
    const int h = dst.height();
    for (int y = 0; y < h; ++y) {
        std::uint8_t* dr = dst.row(y);
        const std::uint8_t* sr = sub.row(y);
        for (int x = 0; x < w; ++x) {
            if (sr[x] > thresh) {
                dr[x] = 0u;
            }
        }
    }
    return true;
}

int mask_count_nonzero(const ImageView& mask, std::uint8_t thresh, const Rect& roi) noexcept {
    if (mask.empty() || mask.channels() != 1) {
        return 0;
    }
    const Rect r = roi.empty() ? Rect{0, 0, mask.width(), mask.height()}
                               : roi.clamped(mask.width(), mask.height());
    if (r.empty()) {
        return 0;
    }
    int count = 0;
    for (int y = r.y; y < r.bottom(); ++y) {
        const std::uint8_t* row = mask.row(y);
        for (int x = r.x; x < r.right(); ++x) {
            if (row[x] > thresh) {
                ++count;
            }
        }
    }
    return count;
}

MaskCentroid mask_centroid_norm(const ImageView& mask,
                                std::uint8_t thresh,
                                const Rect& roi,
                                double fallback_cx_norm,
                                double fallback_cy_norm) noexcept {
    MaskCentroid out{};
    out.cx_norm = fallback_cx_norm;
    out.cy_norm = fallback_cy_norm;
    if (mask.empty() || mask.channels() != 1) {
        return out;
    }
    const Rect r = roi.empty() ? Rect{0, 0, mask.width(), mask.height()}
                               : roi.clamped(mask.width(), mask.height());
    if (r.empty()) {
        return out;
    }
    double sum_x = 0.0;
    double sum_y = 0.0;
    int count = 0;
    for (int y = r.y; y < r.bottom(); ++y) {
        const std::uint8_t* row = mask.row(y);
        for (int x = r.x; x < r.right(); ++x) {
            if (row[x] > thresh) {
                sum_x += static_cast<double>(x);
                sum_y += static_cast<double>(y);
                ++count;
            }
        }
    }
    if (count <= 0) {
        return out;
    }
    out.valid = true;
    out.count = count;
    out.cx_px = sum_x / static_cast<double>(count);
    out.cy_px = sum_y / static_cast<double>(count);
    out.cx_norm = out.cx_px / static_cast<double>(mask.width());
    out.cy_norm = out.cy_px / static_cast<double>(mask.height());
    return out;
}

double mean_absdiff_roi_gray(const ImageView& a,
                             const ImageView& b,
                             const Rect& roi,
                             int step,
                             double fallback) noexcept {
    if (a.empty() || b.empty() || a.width() != b.width() || a.height() != b.height() ||
        !is_valid_luma_channels(a.channels()) || !is_valid_luma_channels(b.channels())) {
        return fallback;
    }
    const Rect r = roi.empty() ? Rect{0, 0, a.width(), a.height()}
                               : roi.clamped(a.width(), a.height());
    if (r.empty()) {
        return fallback;
    }
    const int stride_step = std::max(1, step);
    const int ca = a.channels();
    const int cb = b.channels();
    double sum = 0.0;
    std::size_t count = 0u;
    for (int y = r.y; y < r.bottom(); y += stride_step) {
        const std::uint8_t* ra = a.row(y);
        const std::uint8_t* rb = b.row(y);
        for (int x = r.x; x < r.right(); x += stride_step) {
            sum += std::abs(sample_luma(ra, x, ca) - sample_luma(rb, x, cb));
            ++count;
        }
    }
    return (count > 0u) ? (sum / static_cast<double>(count)) : fallback;
}

double mean_absdiff_roi_bgr(const ImageView& a,
                            const ImageView& b,
                            const Rect& roi,
                            int step,
                            double fallback) noexcept {
    if (a.empty() || b.empty() || a.width() != b.width() || a.height() != b.height() ||
        a.channels() < 3 || b.channels() < 3) {
        return fallback;
    }
    const Rect r = roi.empty() ? Rect{0, 0, a.width(), a.height()}
                               : roi.clamped(a.width(), a.height());
    if (r.empty()) {
        return fallback;
    }
    const int stride_step = std::max(1, step);
    const int ca = a.channels();
    const int cb = b.channels();
    double sum = 0.0;
    std::size_t samples = 0u;
    for (int y = r.y; y < r.bottom(); y += stride_step) {
        const std::uint8_t* ra = a.row(y);
        const std::uint8_t* rb = b.row(y);
        for (int x = r.x; x < r.right(); x += stride_step) {
            const std::uint8_t* pa = ra + static_cast<std::size_t>(x) * static_cast<std::size_t>(ca);
            const std::uint8_t* pb = rb + static_cast<std::size_t>(x) * static_cast<std::size_t>(cb);
            sum += std::abs(static_cast<int>(pa[0]) - static_cast<int>(pb[0]));
            sum += std::abs(static_cast<int>(pa[1]) - static_cast<int>(pb[1]));
            sum += std::abs(static_cast<int>(pa[2]) - static_cast<int>(pb[2]));
            samples += 3u;
        }
    }
    return (samples > 0u) ? (sum / static_cast<double>(samples)) : fallback;
}

SplashFrameStats sample_splash_frame_stats(const ImageView& frame,
                                           int step_divisor,
                                           std::uint8_t dark_thresh,
                                           std::uint8_t bright_thresh) noexcept {
    SplashFrameStats out{};
    if (frame.empty() || frame.width() <= 0 || frame.height() <= 0) {
        return out;
    }
    const int div = std::max(1, step_divisor);
    const int step = std::max(4, std::min(frame.width(), frame.height()) / div);
    const int ch = frame.channels();
    int total = 0;
    int white_cnt = 0;
    int black_cnt = 0;
    double sum = 0.0;
    double sq = 0.0;
    int center_cnt = 0;
    const int cx0 = frame.width() / 5;
    const int cx1 = (frame.width() * 4) / 5;
    const int cy0 = frame.height() / 5;
    const int cy1 = (frame.height() * 4) / 5;

    for (int y = 0; y < frame.height(); y += step) {
        const std::uint8_t* row = frame.row(y);
        for (int x = 0; x < frame.width(); x += step) {
            const std::uint8_t* p = row + static_cast<std::size_t>(x) * static_cast<std::size_t>(ch);
            double lum = 0.0;
            if (ch >= 3) {
                if (p[0] >= bright_thresh && p[1] >= bright_thresh && p[2] >= bright_thresh) {
                    ++white_cnt;
                }
                if (p[0] <= dark_thresh && p[1] <= dark_thresh && p[2] <= dark_thresh) {
                    ++black_cnt;
                }
                lum = luma_rec601(p[0], p[1], p[2]);
            } else {
                const std::uint8_t v = p[0];
                if (v >= bright_thresh) {
                    ++white_cnt;
                }
                if (v <= dark_thresh) {
                    ++black_cnt;
                }
                lum = static_cast<double>(v);
            }
            ++total;
            if (x >= cx0 && x < cx1 && y >= cy0 && y < cy1) {
                sum += lum;
                sq += lum * lum;
                ++center_cnt;
            }
        }
    }
    out.sampled_pixels = total;
    if (total > 0) {
        out.white_ratio = static_cast<double>(white_cnt) / static_cast<double>(total);
        out.black_ratio = static_cast<double>(black_cnt) / static_cast<double>(total);
    }
    if (center_cnt > 0) {
        const double mean = sum / static_cast<double>(center_cnt);
        out.center_std = std::sqrt(std::max(0.0, sq / static_cast<double>(center_cnt) - mean * mean));
    }
    return out;
}

} // namespace petit::common
