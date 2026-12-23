#pragma once

#include <array>
#include <cmath>
#include <numbers>
#include <span>
#include <utility>

#include "petit/common/math/angle.hpp"
#include "petit/nav/corner_turn_gate.hpp"
#include "petit/nav/white_line_navigator.hpp"

namespace petit::nav::wl_detail {

inline constexpr double kPi = std::numbers::pi;
inline constexpr double kUpHeadingRad = -kPi * 0.5;
inline constexpr int kMaxOfftrackReacquireSteps = 5;
inline constexpr int kMaxGuideBackSteps = 4;

// 三组标准罗盘探测扇区角度（度，相对屏幕正上方 -PI/2），统一喂给 find_best_arm_deg。
inline constexpr std::array<double, 12> kDominantCompassAnglesDeg = {
    -180.0, -150.0, -120.0, -90.0, -60.0, -30.0, 0.0, 30.0, 60.0, 90.0, 120.0, 150.0,
};
inline constexpr std::array<double, 8> kSideCompassAnglesDeg = {
    -105.0, -90.0, -60.0, -30.0, 30.0, 60.0, 90.0, 105.0,
};
inline constexpr std::array<double, 11> kForwardCone75AnglesDeg = {
    -75.0, -60.0, -45.0, -30.0, -15.0, 0.0, 15.0, 30.0, 45.0, 60.0, 75.0,
};

inline double wrap_angle(double a) noexcept {
    return petit::common::wrap_rad_pi(a);
}

inline double rad_to_deg(double rad) noexcept {
    return rad * (180.0 / kPi);
}

int count_arm_pixels(const ImageView& mask,
                     const Point& feet,
                     double scale,
                     double dir_rad,
                     double min_dist_720 = 36.0,
                     double max_dist_720 = 185.0,
                     double half_cone_rad = 0.45);

void erase_water_inplace(Image& mask, const ImageView& water_mask);

// 统一罗盘臂扫描原语：在给定候选角度集合中择优返回像素最多的白线方向（度）与臂像素数。
std::pair<double, int> find_best_arm_deg(const ImageView& mask,
                                         Point feet,
                                         double scale,
                                         std::span<const double> angles_deg,
                                         int prefer_sign = 0);

} // namespace petit::nav::wl_detail
