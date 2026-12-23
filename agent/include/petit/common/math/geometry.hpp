#pragma once

#include <algorithm>
#include <cmath>

namespace petit::common {

// 通用轴对齐矩形交并比（xywh 形式），兼容 int/float/double 矩形类型。
template <typename RectA, typename RectB>
inline double rect_iou(const RectA& a, const RectB& b) noexcept {
    const double ax1 = static_cast<double>(a.x);
    const double ay1 = static_cast<double>(a.y);
    const double ax2 = ax1 + std::max(0.0, static_cast<double>(a.w));
    const double ay2 = ay1 + std::max(0.0, static_cast<double>(a.h));

    const double bx1 = static_cast<double>(b.x);
    const double by1 = static_cast<double>(b.y);
    const double bx2 = bx1 + std::max(0.0, static_cast<double>(b.w));
    const double by2 = by1 + std::max(0.0, static_cast<double>(b.h));

    const double ix1 = std::max(ax1, bx1);
    const double iy1 = std::max(ay1, by1);
    const double ix2 = std::min(ax2, bx2);
    const double iy2 = std::min(ay2, by2);

    const double iw = std::max(0.0, ix2 - ix1);
    const double ih = std::max(0.0, iy2 - iy1);
    const double inter = iw * ih;
    if (inter <= 0.0) {
        return 0.0;
    }
    const double area_a = (ax2 - ax1) * (ay2 - ay1);
    const double area_b = (bx2 - bx1) * (by2 - by1);
    const double uni = area_a + area_b - inter;
    return (uni > 0.0) ? (inter / uni) : 0.0;
}

// 通用边界框交并比（x1/y1/x2/y2 形式），供目标检测 NMS 与多帧跟踪复用。
template <typename BoxA, typename BoxB>
inline double box_iou(const BoxA& a, const BoxB& b) noexcept {
    const double ax1 = static_cast<double>(a.x1);
    const double ay1 = static_cast<double>(a.y1);
    const double ax2 = static_cast<double>(a.x2);
    const double ay2 = static_cast<double>(a.y2);

    const double bx1 = static_cast<double>(b.x1);
    const double by1 = static_cast<double>(b.y1);
    const double bx2 = static_cast<double>(b.x2);
    const double by2 = static_cast<double>(b.y2);

    const double aw = std::max(0.0, ax2 - ax1);
    const double ah = std::max(0.0, ay2 - ay1);
    const double bw = std::max(0.0, bx2 - bx1);
    const double bh = std::max(0.0, by2 - by1);
    if (aw <= 0.0 || ah <= 0.0 || bw <= 0.0 || bh <= 0.0) {
        return 0.0;
    }
    const double iw = std::max(0.0, std::min(ax2, bx2) - std::max(ax1, bx1));
    const double ih = std::max(0.0, std::min(ay2, by2) - std::max(ay1, by1));
    const double inter = iw * ih;
    if (inter <= 0.0) {
        return 0.0;
    }
    const double uni = aw * ah + bw * bh - inter;
    return (uni > 0.0) ? (inter / uni) : 0.0;
}

} // namespace petit::common
