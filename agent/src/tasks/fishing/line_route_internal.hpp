#pragma once

#include <algorithm>
#include <cmath>
#include <numbers>
#include <vector>

#include "petit/image.hpp"
#include "petit/line_route.hpp"
#include "petit/types.hpp"

namespace petit::line_route_detail {

inline constexpr double kPi = std::numbers::pi;
inline constexpr int kBins = 48;

inline constexpr int kLineWhiteSMax = 70;
inline constexpr int kLineBlueHMin = 96;
inline constexpr int kLineBlueHMax = 116;
inline constexpr int kSoilBrownVMax = 170;
inline constexpr int kTaskDayHMin = 7;
inline constexpr int kTaskDayHMax = 25;
inline constexpr int kTaskDaySMax = 155;
inline constexpr int kTaskDayVMin = 130;

inline int px(double v) noexcept { return static_cast<int>(std::lround(v)); }
inline double distance(Point a, Point b) noexcept { return std::hypot(b.x - a.x, b.y - a.y); }
inline double angle(Point a, Point b) noexcept { return std::atan2(b.y - a.y, b.x - a.x); }
inline double diff(double a, double b) noexcept { return std::abs(std::remainder(a - b, 2.0 * kPi)); }

// 将 1280x720 基准像素面积阈值按当前掩膜总面积等比归一化（下限 1px），
// 确保 720P / 1080P (2.25x) / 1440P (4x) 与 480x288 (0.15x) 小图掩膜门控严格尺度一致。
inline int scale_mask_px_threshold_720(const ImageView& mask, int threshold_720) noexcept {
    if (mask.empty() || threshold_720 <= 0) {
        return std::max(1, threshold_720);
    }
    const double ratio =
        (static_cast<double>(mask.width()) * static_cast<double>(mask.height())) / (1280.0 * 720.0);
    return std::max(1, static_cast<int>(std::lround(static_cast<double>(threshold_720) * ratio)));
}

struct LineLight {
    int soil_brown_v_max = kSoilBrownVMax;
    int task_day_v_min = kTaskDayVMin;
    int task_day_s_max = kTaskDaySMax;
    int task_day_h_lo = kTaskDayHMin;
    int task_day_h_hi = kTaskDayHMax;
    double sun = -1.0; // <0 表示未知时段；0.0 表示夜间
    bool dusk = false;

    static LineLight from_clock(int server_minute, int sunrise_min, int sunset_min);
};

struct WhiteLineScene {
    Image line_full;
    Image road_full;
    Image roi_hsv_720; // 720P 等效尺度 ROI 的 HSV (3通道 H/S/V)
    Image line_720;    // 720P 等效尺度 ROI 的白线掩膜
    Image soil_720;    // 720P 等效尺度 ROI 的土路掩膜
    Rect roi{};
    double sx = 1.0;   // roi.w / w720
    double sy = 1.0;   // roi.h / h720
};

// 量化占用格而非 RGB 像素，确保细骨架在各分辨率下可稳定连通；仅采用脚下连通分量。
struct ArmRing {
    std::vector<Point> points;
    bool saturated = false;
};

struct Track {
    Point nearest{};
    std::vector<Point> points;
    std::vector<int> exterior;
    Rect cells_roi{};
    int cell_size = 1;
    int cols = 0;

    explicit Track(const ImageView& line,
                   Rect roi,
                   Point feet,
                   double scale,
                   double heading,
                   bool returning);

    ArmRing arms(double radius, double scale) const;
    int arm_component(Point arm) const;
};

// ---- 跨子模块内部接口（L3 petit_tasks 私有，零改动公开 line_route.hpp） ----
WhiteLineScene extract_white_line_scene(const ImageView& frame,
                                        Rect roi,
                                        const LineLight& light,
                                        double scale);

Image extract_snow_slate_white_line(const ImageView& frame, Rect roi, double scale);

void find_station(LineObservation& out,
                  const WhiteLineScene& scene,
                  double heading,
                  const LineLight& light);

Image align_binary_mask_nearest(const ImageView& mask, int dst_w, int dst_h);
void or_binary_mask_inplace(Image& dst, const ImageView& src);
void subtract_binary_mask_inplace(Image& dst, const ImageView& excl);

} // namespace petit::line_route_detail
