#pragma once

#include <cstdint>

namespace petit::common {

// Rec.601 亮度公式（0.299 R + 0.587 G + 0.114 B），与 OpenCV cvtColor BGR2GRAY 保持一致。
inline double luma_rec601_f(double b, double g, double r) noexcept {
    return 0.114 * b + 0.587 * g + 0.299 * r;
}

inline double luma_rec601(std::uint8_t b, std::uint8_t g, std::uint8_t r) noexcept {
    return luma_rec601_f(static_cast<double>(b), static_cast<double>(g), static_cast<double>(r));
}

inline std::uint8_t luma_rec601_u8(std::uint8_t b, std::uint8_t g, std::uint8_t r) noexcept {
    // 整数定点数近似（29*B + 150*G + 77*R + 128) >> 8，消除逐像素浮点开销。
    const std::uint32_t y = (29u * b + 150u * g + 77u * r + 128u) >> 8;
    return static_cast<std::uint8_t>(y > 255u ? 255u : y);
}

} // namespace petit::common
