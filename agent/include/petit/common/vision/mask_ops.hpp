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

// 黑/白屏过场帧步进采样统计（供启动过场、断网重连加载页、巡海黑/白屏过渡三处共用）。
struct SplashFrameStats {
    double white_ratio = 0.0; // 亮像素（BGR 各通道 >= bright_thresh，默认 238）占比
    double black_ratio = 0.0; // 暗像素（BGR 各通道 <= dark_thresh，默认 18）占比
    double center_std = 0.0;  // 中心 [20%, 80%) 区域 Rec.601 亮度标准差
    int sampled_pixels = 0;   // 实际采样像素数（空帧为 0）

    [[nodiscard]] bool is_black_or_white(double ratio_threshold = 0.84,
                                         double max_center_std = 10.0) const noexcept {
        if (sampled_pixels <= 0) {
            return true;
        }
        // 雪地/亮沙滩高曝场景亮像素占比可达 75%~85% 但中心仍具明显景物纹理方差，
        // 必须同时满足极高纯色占比与低纹理方差才判定为黑/白过场屏。
        const bool uniform_white = (white_ratio >= ratio_threshold && center_std < max_center_std);
        const bool uniform_black = (black_ratio >= ratio_threshold && center_std < max_center_std);
        return uniform_white || uniform_black;
    }
};

// 低开销步进采样黑/白屏过场统计（step = max(4, min(w, h) / step_divisor)），内部统一走 common::luma_rec601。
[[nodiscard]] SplashFrameStats sample_splash_frame_stats(const ImageView& frame,
                                                         int step_divisor = 90,
                                                         std::uint8_t dark_thresh = 18,
                                                         std::uint8_t bright_thresh = 238) noexcept;

} // namespace petit::common
