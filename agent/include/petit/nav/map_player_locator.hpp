#pragma once

#include <array>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "petit/image.hpp"
#include "petit/nav/nav_types.hpp"
#include "petit/tasks.hpp"
#include "petit/types.hpp"

namespace petit::nav {

// PR #303 + PR #54 分辨率无关 M 大地图角色定位与朝向解算常量（1080p 基准缩放）。
inline constexpr double kMapLocatorRefHeight = 1080.0;
inline constexpr double kMapTargetCenterX = 0.50;
inline constexpr double kMapTargetCenterY = 0.42;
inline constexpr double kMapClearTolX = 0.22;
inline constexpr double kMapClearTolY = 0.14;
inline constexpr double kMapBlurTolX = 0.14;
inline constexpr double kMapBlurTolY = 0.10;
inline constexpr double kMapStallMadThreshold = 2.2;
inline constexpr int kMapMaxLocateSteps = 28;
inline constexpr double kMapPostPanSettleS = 0.26;

enum class MapPlayerLocateState {
    NotFound,
    OffScreen,
    InView,
};

struct MapOrangeArrowInfo {
    Rect bbox{};
    Vec2d centroid{};
    Vec2d tip{};
    Vec2d facing_vec{};          // 屏幕空间单位朝向向量 (+x=右, +y=下)
    double facing_angle_deg = 0.0;
    double compass_heading_deg = 0.0; // 罗盘航向 [0, 360): N=0, E=90, S=180, W=270
    int area = 0;
    double base_len = 0.0;
    double height_len = 0.0;
    double solidity = 0.0;
    double mean_h = 0.0;
    double mean_s = 0.0;
    double mean_v = 0.0;
    double mean_lab_a = 0.0;
    double edge_sharpness = 0.0;
    bool is_blurred = false;
    double confidence = 0.0;
};

struct MapWhiteArrowInfo {
    Rect bbox{};
    Vec2d centroid{};
    Vec2d direction_vec{};
    double direction_angle_deg = 0.0;
    std::string cardinal_direction;
    int area = 0;
    double solidity = 0.0;
    double stroke_ratio = 0.0;
    double confidence = 0.0;
};

struct MapPlayerDetection {
    MapPlayerLocateState state = MapPlayerLocateState::NotFound;
    Vec2d player_pos{};
    std::optional<Rect> nameplate_bbox;
    std::string name_text;
    std::optional<MapOrangeArrowInfo> orange_arrow;
    std::optional<MapWhiteArrowInfo> white_arrow;
    double confidence = 0.0;
    std::string source = "nameplate_anchor";
    bool is_near_viewport_edge = false;
    bool has_character_cube = false;
    bool identity_confirmed = false;
};

struct MapPlayerLocateFrameResult {
    MapPlayerLocateState state = MapPlayerLocateState::NotFound;
    std::optional<MapPlayerDetection> primary;
    std::vector<MapPlayerDetection> all_detections;
    int candidate_plate_count = 0;
    int frame_width = 0;
    int frame_height = 0;
};

struct MapPanPlan {
    std::string direction; // "" (已居中或触界停滞) / "north" / "south" / "east" / "west"
    int hold_ms = 0;
    std::string reason;
};

struct MapPlayerLocateSummary {
    bool succeeded = false;
    MapPlayerLocateState final_state = MapPlayerLocateState::NotFound;
    std::string message;
    std::optional<MapPlayerDetection> detection;
    int pan_steps = 0;
    double elapsed_seconds = 0.0;
    bool reached_boundary = false;
    Image frame;
};

using MapCropOcrReader = std::function<std::string(const ImageView& frame_bgr, const Rect& roi)>;

// 屏幕角 (0=RIGHT, 90=DOWN) 转 8 向方位标签 ("RIGHT", "DOWN_RIGHT", ...)。
std::string angle_to_cardinal8(double angle_deg);

// 屏幕单位向量转罗盘航向角 [0, 360): N=0, E=90, S=180, W=270。
double compass_heading_from_vec(double vx, double vy);

// 原生像素坐标归一化至 1280x720 基准空间（若存在超宽屏左右黑边，自动按中央 16:9 活跃视口映射）。
Vec2d to_normalized_1280x720(Vec2d pos, int frame_width, int frame_height, Rect active_rect = {});

// 单帧 M 大地图角色与朝向定位（PR #303 + PR #54：2D 米白描边铭牌锚定 + 抗暗角 Lab/HSV 橙三角 +
// 解析式 2x2 PCA 双轴三阶偏度 + player_hint 轨道射线消歧 + 棕橙小方块落脚点 + 纯视觉离屏白三角）。
MapPlayerLocateFrameResult locate_map_player(
    const ImageView& frame_bgr,
    std::string_view target_name = {},
    const MapCropOcrReader& ocr_reader = {},
    bool enable_global_fallback = true,
    std::optional<bool> apply_hud_mask = std::nullopt,
    std::string_view planet_name = {});

// 单轴推图方向选择（支持对角交替收敛与单侧边界停滞规避）。
std::pair<std::string, double> choose_pan_axis(
    double ex,
    double ey,
    const std::map<std::string, bool>& stalled = {},
    std::string_view last_dir = {},
    double threshold_x = 0.08,
    double threshold_y = 0.08,
    double alt_floor = 0.08);

// 根据单帧定位结果规划下一步推图方向与时长。
MapPanPlan plan_pan_direction(
    const MapPlayerLocateFrameResult& result,
    const std::map<std::string, bool>& stalled = {},
    std::string_view last_dir = {},
    int not_found_step = 0);

// 计算安全中心视口 SAFE_MAP_RECT 内的帧间平均绝对像素差（用于检测地图物理边界停滞）。
double compute_safe_map_mad(const ImageView& frame_a, const ImageView& frame_b);

// 移动端闭环推图居中角色（支持 zoom_max_after_found：先在宽视野下找到并居中角色，再连点 '+' 放大至最大平面倍率二次微调；
// 可选传入单调 deadline_s > 0 统一约束前置闭环与放大阶段总耗时）。
MapPlayerLocateSummary locate_player_on_map_closed_loop(
    TaskContext& ctx,
    std::string_view target_name = {},
    int max_steps = kMapMaxLocateSteps,
    bool ensure_map_open = false,
    bool close_on_finish = false,
    bool enable_ocr = false,
    double settle_s = kMapPostPanSettleS,
    bool zoom_max_after_found = false,
    std::string_view planet_name = {},
    double deadline_s = 0.0);

} // namespace petit::nav
