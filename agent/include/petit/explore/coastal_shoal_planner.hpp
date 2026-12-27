#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <vector>

#include "petit/nav/dock_departure.hpp"
#include "petit/nav/nav_types.hpp"
#include "petit/nav/route_planner.hpp"
#include "petit/nav/terrain_zones.hpp"
#include "petit/types.hpp"
#include "petit/water_vision.hpp"

namespace petit::explore {

struct ShoalSweepPlanConfig {
    double lane_spacing_cells = 5.5;
    double waypoint_step_cells = 3.0;
    double vis_radius_cells = 4.0;
    double target_coverage_ratio = 0.93;
    int max_detour_waypoints = 10;
};

struct ShoalSweepWaypoint {
    Point cell{};
    int lane_index = 0;
    bool is_detour = false;
};

struct ShoalSerpentinePlan {
    int shoal_id = 0;
    int lane_count = 0;
    nav::Vec2d pca_major_axis{1.0, 0.0};
    nav::Vec2d pca_minor_axis{0.0, 1.0};
    double estimated_coverage_ratio = 0.0;
    std::vector<ShoalSweepWaypoint> waypoints;
    std::vector<Point> reachable_safe_cells;

    bool empty() const noexcept { return waypoints.empty(); }
};

// 基于 PCA 主轴为单片真浅滩生成弓字形多趟往返扫滩折线航点：
// - 全部航点严格落于 S_safe（safe_wade_mask）内且经连通性验证，绝不穿越外海 D_sea；
// - 根据 entry_xy 自动选择就近切入端，减少无谓折返；
// - 内置视野半径覆盖校验与局部遗漏补点，保障异形浅滩覆盖率 >= 93%。
ShoalSerpentinePlan plan_shoal_serpentine_sweep(
    const nav::ShoalRegion& region,
    const nav::ShoalExtractionResult& extraction,
    const ShoalSweepPlanConfig& cfg = {},
    std::optional<nav::Vec2d> entry_xy = std::nullopt,
    const nav::WeightedTraversableGrid* bridge_grid = nullptr);

// 单片真浅滩实时已扫位图追踪器：支持捕捉生物偏移后的就近未扫条带断点续扫，杜绝回头重扫已扫区域。
class ShoalSweepTracker {
public:
    ShoalSweepTracker() = default;
    explicit ShoalSweepTracker(ShoalSerpentinePlan plan,
                               double vis_radius_cells = 4.0,
                               double resume_jump_threshold_cells = 6.5);

    bool empty() const noexcept { return plan_.waypoints.empty(); }
    const ShoalSerpentinePlan& plan() const noexcept { return plan_; }
    double vis_radius_cells() const noexcept { return vis_radius_cells_; }

    void mark_visited(nav::Vec2d pos_xy, double vis_radius_override = 0.0);
    void mark_segment_visited(nav::Vec2d from_xy, nav::Vec2d to_xy, double vis_radius_override = 0.0);
    void mark_waypoint_reached(std::size_t wp_index);

    int covered_count() const noexcept { return covered_count_; }
    int total_safe_cells() const noexcept {
        return static_cast<int>(plan_.reachable_safe_cells.size());
    }
    double coverage_ratio() const noexcept;
    bool is_complete(double min_coverage = 0.92) const noexcept;

    // 选择下一待扫航点下标（支持偏移后就近切入未扫条带，不回头重扫已覆盖航点）。
    std::optional<std::size_t> select_next_waypoint_index(nav::Vec2d current_pos_xy);
    std::optional<ShoalSweepWaypoint> select_next_waypoint(nav::Vec2d current_pos_xy);
    std::vector<Point> uncovered_safe_cells() const;

private:
    bool is_waypoint_still_needed(std::size_t idx) const noexcept;

    ShoalSerpentinePlan plan_{};
    double vis_radius_cells_ = 4.0;
    double resume_jump_threshold_cells_ = 6.5;
    std::vector<std::uint8_t> covered_;
    std::vector<std::uint8_t> wp_reached_;
    int covered_count_ = 0;
    std::optional<std::size_t> active_wp_index_;
};

// 赶海专属沙滩车道与内陆软代价配置（仅用于内存临时网格副本，绝不回写磁盘 soft_cost.bin）。
struct CoastalBeachWeightConfig {
    bool shell_coral_pickup_enabled = true;
    double beach_non_preferred_half_penalty = 0.6;
    double beach_midline_tiebreak_penalty = 0.12;
    double grass_near_penalty_no_pickup = 2.2;
    double grass_deep_penalty_no_pickup = 4.0;
    double grass_near_penalty_with_pickup = 1.8;
    double grass_deep_penalty_with_pickup = 3.8;
    double grass_near_dist_cells = 3.0;
    double dock_apron_penalty = 4.0;
};

// 基于 base_grid 构造赶海专属内存临时规划栅格副本：
// - shell_coral_pickup_enabled == false：沙滩靠海半侧最低代价 0.0，靠内陆半侧 +0.6，草地 +2.2/+4.0；
// - shell_coral_pickup_enabled == true ：沙滩靠内陆半侧最低代价 0.0，靠海半侧 +0.6，草地 +1.8/+3.8；
// - 码头核心与 4 格围裙附加 +4.0 软惩罚；草地保持软惩罚而非硬阻断，确保海岸封死时可短程绕行不死锁。
nav::WeightedTraversableGrid build_coastal_beach_weighted_grid(
    const nav::WeightedTraversableGrid& base_grid,
    const nav::TerrainZonesData& zones,
    const CoastalBeachWeightConfig& cfg = {},
    const nav::DockDepartureResult* dock = nullptr);

// 赶海专用代价守恒 8-邻域寻路：仅在拉直段总代价不高于原最优子段时执行视线拉直，
// 避免通用 string-pulling 撤销「靠海/靠内陆沙滩车道」切线或误穿高惩罚草地。
nav::AStarResult plan_coastal_path(const nav::WeightedTraversableGrid& coastal_grid,
                                   Point start,
                                   Point goal,
                                   bool allow_cliff_jump = true,
                                   int snap_radius = 14);

// 从 A* 路径中挑选真正前方的导航前瞻格（Shift-Left 杜绝选中脚下 cur_cell 导致原地绕单格打转）：
// 严格跳过 waypoints[0]（起步格）及与 cur_pos 欧氏距离 < min_lookahead_cells 的前缀航点，均近时直指终格。
Point select_coastal_lookahead_cell(const std::vector<nav::Waypoint>& waypoints,
                                    nav::Vec2d cur_pos,
                                    Point fallback_goal,
                                    double min_lookahead_cells = 2.2) noexcept;

// 零开图几何解算真实镜头航向（消除 flat_max_zoom 身体箭头与镜头朝向差 180° 导致的反向冲入内陆）：
// 统计当前点周围外海深水（DeepSeaExt）加权主方位角 ocean_bearing_deg，再按视觉海面左右侧解算：
//   OceanSide::Left  -> cam_yaw = normalize(ocean_bearing_deg + 90°)
//   OceanSide::Right -> cam_yaw = normalize(ocean_bearing_deg - 90°)
std::optional<double> infer_camera_yaw_from_coast_side(const nav::TerrainZonesData& zones,
                                                       nav::Vec2d cur_pos,
                                                       OceanSide ocean_side,
                                                       int search_radius_cells = 14) noexcept;

struct HybridShoalTourConfig {
    bool closed_cycle = true;
    double meters_per_cell = 0.6;
    double walk_mps = 2.895;
};

struct HybridShoalTourStop {
    std::size_t region_index = 0;
    int shoal_id = 0;
    Point entry_cell{};
};

struct HybridShoalTourResult {
    std::vector<HybridShoalTourStop> stops;
    int unreachable_gaps = 0;
    double estimated_loop_seconds = 0.0;
};

// 环岛真浅滩混合访问序规划器：复用 SpotTour 有向闭环优化器，在赶海沙滩加权网格上排出沿沙滩连通的最优浅滩序列。
HybridShoalTourResult plan_hybrid_shoal_tour(
    const nav::WeightedTraversableGrid& coastal_grid,
    const nav::TerrainZonesData& zones,
    nav::Vec2d start_xy,
    const std::vector<nav::ShoalRegion>& regions,
    const HybridShoalTourConfig& cfg = {});

struct GrassReturnConfig {
    double lookahead_cells = 3.5;
    double pending_shoal_bonus = 0.8; // 距待扫真浅滩入口等距时轻微倾向直接对准待扫浅滩
    bool allow_cliff_jump = false;
};

struct GrassReturnResult {
    bool found = false;
    Point start_cell{};
    Point target_cell{};
    nav::Vec2d lookahead_xy{};
    double target_yaw_deg = 0.0; // 地图坐标系航向角（0°=正北 -y，+90°=正东 +x）
    double total_cost = nav::kInfCost;
    std::vector<Point> path;
};

// 判断角色是否处于内陆草地（Grass 格且距任意 Beach / TrueShoal 欧氏距离 > min_dist_from_coast_cells）。
bool is_map_grass_interior(const nav::TerrainZonesData& zones,
                           nav::Vec2d pos_xy,
                           double min_dist_from_coast_cells = 1.5);

// 站上草地时基于赶海网格 Dijkstra 寻找最近可达沙滩或待扫真浅滩入口及平滑前瞻偏航角（自动绕开河道/建筑/悬崖）。
GrassReturnResult plan_grass_return_target(
    const nav::WeightedTraversableGrid& coastal_grid,
    const nav::TerrainZonesData& zones,
    nav::Vec2d current_pos_xy,
    const std::vector<Point>* pending_shoal_cells = nullptr,
    const GrassReturnConfig& cfg = {});

// 纯视觉宽浅滩单遍弓字形折返所需相机横移量（720p px）：按灵敏度换算约 160° 真折返并交替正反方向，
// 替代旧版固定 ±195px（仅约 ±47° 小幅抖动）。
double compute_visual_shoal_uturn_dx_720(int leg_idx,
                                         double deg_per_camera_px_720,
                                         double target_turn_deg = 160.0) noexcept;

// 视觉宽浅滩扫滩退出后同步海面侧：优先采信实时视觉检测到的海面侧，未检出且退出于奇数趟时自动翻转旧侧防反向撞湾掉头。
OceanSide resolve_ocean_side_after_visual_shoal(OceanSide prev_side,
                                                OceanSide detected_side,
                                                int completed_legs) noexcept;

} // namespace petit::explore
