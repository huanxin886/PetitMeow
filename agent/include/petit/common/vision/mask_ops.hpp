#pragma once

#include <cstdint>

#include "petit/image.hpp"
#include "petit/types.hpp"

namespace petit::common {

// 掩膜质心结果：同时提供像素坐标与 [0, 1] 归一化坐标，供巡海/鱼塘/导航等模块直接复用。
struct MaskCentroid {
    bool valid = false;
    int count = 0;
    double cx_px = 0.0;
    double cy_px = 0.0;
    double cx_norm = 0.5;
    double cy_norm = 0.5;
};

// 原地掩膜并集：将 src 中像素值 > thresh 的位置在 dst 中置 255；尺寸或单通道不合法时返回 false。
bool mask_or_inplace(Image& dst, const ImageView& src, std::uint8_t thresh = 0) noexcept;

// 原地掩膜差集：将 sub 中像素值 > thresh 的位置在 dst 中清零；尺寸或单通道不合法时返回 false。
bool mask_subtract_inplace(Image& dst, const ImageView& sub, std::uint8_t thresh = 0) noexcept;

// 统计单通道掩膜在可选 ROI 内像素值 > thresh 的像素总数（roi 为空时统计全图）。
[[nodiscard]] int mask_count_nonzero(const ImageView& mask,
                                     std::uint8_t thresh = 0,
                                     const Rect& roi = {}) noexcept;

// 计算单通道掩膜在可选 ROI 内像素值 > thresh 的质心（输出像素坐标及相对全图宽高的归一化坐标）。
// 若无命中像素，valid == false 且 cx_norm/cy_norm 保留指定回退值。
[[nodiscard]] MaskCentroid mask_centroid_norm(const ImageView& mask,
                                              std::uint8_t thresh = 0,
                                              const Rect& roi = {},
                                              double fallback_cx_norm = 0.5,
                                              double fallback_cy_norm = 0.5) noexcept;

// 计算两帧在可选 ROI 内的 Rec.601 灰度平均绝对差（支持 Gray8 / BGR24 / BGRA32，统一走 luma_rec601）。
// 支持隔点采样步长 step >= 1；尺寸不匹配、通道非法或 ROI 为空时返回 fallback。
[[nodiscard]] double mean_absdiff_roi_gray(const ImageView& a,
                                           const ImageView& b,
                                           const Rect& roi = {},
                                           int step = 1,
                                           double fallback = 0.0) noexcept;

// 计算两帧在可选 ROI 内的 3 通道 BGR 逐通道平均绝对差（避免等亮度色差被灰度化合并漏检）。
// 支持隔点采样步长 step >= 1；尺寸不匹配、通道 < 3 或 ROI 为空时返回 fallback。
[[nodiscard]] double mean_absdiff_roi_bgr(const ImageView& a,
                                          const ImageView& b,
                                          const Rect& roi = {},
                                          int step = 1,
                                          double fallback = 0.0) noexcept;

} // namespace petit::common
