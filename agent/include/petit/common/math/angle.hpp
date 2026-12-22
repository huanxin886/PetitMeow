#pragma once

#include <cmath>

namespace petit::common {

inline constexpr double kPi = 3.14159265358979323846;
inline constexpr double kTwoPi = 2.0 * kPi;

// 将任意角度归一化至 [-180, 180) 区间（对 NaN/Inf 返回 0.0 防污染控制回路）。
inline double normalize_deg_180(double deg) noexcept {
    if (!std::isfinite(deg)) {
        return 0.0;
    }
    double r = std::fmod(deg + 180.0, 360.0);
    if (r < 0.0) {
        r += 360.0;
    }
    r -= 180.0;
    // 消除 -0.0 与 180.0 边界抖动，保持半开区间 [-180, 180)。
    if (r >= 180.0) {
        r -= 360.0;
    }
    return (r == 0.0) ? 0.0 : r;
}

// 将任意弧度归一化至 [-pi, pi) 区间（对 NaN/Inf 返回 0.0 防污染控制回路）。
inline double wrap_rad_pi(double rad) noexcept {
    if (!std::isfinite(rad)) {
        return 0.0;
    }
    double r = std::fmod(rad + kPi, kTwoPi);
    if (r < 0.0) {
        r += kTwoPi;
    }
    r -= kPi;
    if (r >= kPi) {
        r -= kTwoPi;
    }
    return (r == 0.0) ? 0.0 : r;
}

// 将任意角度归一化至 [0, 360) 区间。
inline double normalize_deg_360(double deg) noexcept {
    if (!std::isfinite(deg)) {
        return 0.0;
    }
    double r = std::fmod(deg, 360.0);
    if (r < 0.0) {
        r += 360.0;
    }
    if (r >= 360.0) {
        r -= 360.0;
    }
    return (r == 0.0) ? 0.0 : r;
}

// 计算从 from_deg 转到 target_deg 的最短有符号角差，范围 [-180, 180)。
inline double angle_diff_deg(double target_deg, double from_deg) noexcept {
    if (!std::isfinite(target_deg) || !std::isfinite(from_deg)) {
        return 0.0;
    }
    return normalize_deg_180(target_deg - from_deg);
}

} // namespace petit::common
