#pragma once

#include <cmath>
#include <numbers>
#include <utility>

#include "petit/nav/white_line_navigator.hpp"

namespace petit::nav::wl_detail {

inline constexpr double kPi = std::numbers::pi;
inline constexpr double kUpHeadingRad = -kPi * 0.5;
inline constexpr int kMaxUnchangedFrames = 4;
inline constexpr int kMaxOfftrackReacquireSteps = 5;
inline constexpr int kMaxGuideBackSteps = 4;

inline double wrap_angle(double a) noexcept {
    return std::remainder(a, 2.0 * kPi);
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

int choose_corner_turn_sign(int left_px, int right_px, int min_arm_px, int preferred_sign = 0);
void erase_water_inplace(Image& mask, const ImageView& water_mask);
void or_mask_inplace(Image& dst, const ImageView& src);
int count_mask_nonzero(const ImageView& m);

std::pair<double, int> find_dominant_arm_deg(const ImageView& mask,
                                             Point feet,
                                             double scale,
                                             int prefer_sign = 0);

std::pair<double, int> find_side_compass_arm_deg(const ImageView& mask,
                                                 Point feet,
                                                 double scale,
                                                 int prefer_sign = 0);

std::pair<double, int> find_forward_cone_arm_deg(const ImageView& mask,
                                                 Point feet,
                                                 double scale,
                                                 double max_abs_deg = 90.0,
                                                 int prefer_sign = 0);

} // namespace petit::nav::wl_detail
