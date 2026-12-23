#pragma once

#include <cstdint>

namespace petit::common {

// 可分离 Q15/Q7 流式 1 行 L1 缓存 + ARM64 NEON 精确面积加权下采样（误差 <= 1 LSB，对齐 cv::INTER_AREA）。
// 仅要求源与目标缓冲区有效且 channels >= 1；若 src/dst 参数非法则直接返回 false。
bool resize_area_u8(const std::uint8_t* src,
                    int src_w,
                    int src_h,
                    int src_stride,
                    int channels,
                    std::uint8_t* dst,
                    int dst_w,
                    int dst_h,
                    int dst_stride);

} // namespace petit::common
