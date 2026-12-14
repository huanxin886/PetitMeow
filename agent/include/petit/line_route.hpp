#pragma once

#include <string_view>

#include "petit/tasks.hpp"
#include "petit/virtual_joystick.hpp"

namespace petit {

enum class RouteStatus { Follow, End, Ambiguous, Lost };

enum class RouteMotionStatus {
    Progress,
    NoProgress,
    Unknown,
};

struct RouteMotionSample {
    RouteMotionStatus status = RouteMotionStatus::Unknown;
    bool frame_changed = false;
    bool low_texture_vo = false;
    double vo_dx_px = 0.0;
    double vo_dy_px = 0.0;
    double texture_score = 0.0;
    int inlier_cells = 0;
};

struct LineObservation {
    RouteStatus status = RouteStatus::Lost;
    Point feet{};
    Point nearest{};
    double angle = 0.0;     // 屏幕弧度，+Y 向下
    bool bend = false;
    int station_side = 0;   // -1 左侧，+1 右侧
    Image mask;             // 全图路面掩膜，不作为追踪器输入
    Point station{};
    double heading = 0.0;   // 路线切向，独立于纠偏摇杆角
};

Point route_feet(const CoordMapper& mapper);

LineObservation observe_route(const ImageView& frame,
                              const CoordMapper& mapper,
                              double heading,
                              std::string_view material = "white_line",
                              std::string_view custom_hsv = {},
                              int server_minute = -1,
                              int sunrise = 420,
                              int sunset = 960,
                              bool wood_stations = true,
                              bool returning = false);

bool route_step(TaskContext& ctx, VirtualJoystick& joy, const LineObservation& route);
bool route_frame_changed(const ImageView& prev, const ImageView& cur);
RouteMotionSample route_motion_detail(const ImageView& prev, const ImageView& cur);
RouteMotionStatus route_motion(const ImageView& prev, const ImageView& cur);

} // namespace petit
