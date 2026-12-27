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

// 失海几何恢复三段决策：
// 1) CurveTowardOcean：刚失海时用低耗时 slew 向已知海面侧缓弯，0.8-1.5s 贴回凸岬/轻微内陆偏移，零掉头；
// 2) ScanInPlace：未找回海面时原地无盲走 3×90° 环扫（初始 0° 已检，覆盖 90°/180°/270° 全 360° 地平线）；
// 3) BreakoutWalk：360° 均无海（深陷内陆/护城河）时先转向背离初始阻挡方向再直线推进 2.2s，彻底杜绝原地绕圈与顶回原墙。
enum class LostCoastActionKind : std::uint8_t {
    CurveTowardOcean = 0,
    ScanInPlace = 1,
    BreakoutWalk = 2,
};

struct LostCoastRecoveryStep {
    LostCoastActionKind kind = LostCoastActionKind::CurveTowardOcean;
    double yaw_dx_px_720 = 0.0;
    double walk_duration_s = 0.0;
    bool walk_forward = true;
    bool clear_ocean_side = false;
    bool reset_lost_streak = false;
    bool count_as_turnaround = false;
};

LostCoastRecoveryStep plan_lost_coast_recovery_step(int lost_streak,
                                                    OceanSide last_known_side,
                                                    bool ever_saw_coast,
                                                    int scan_steps_done,
                                                    double deg_per_camera_px_720) noexcept;

// 海岸推进看门狗（防顶崖/护城河/木码头引桥 L 角原地摆头或浪花欺骗画面光流）：
// 监控 12s 滚动窗内的累计转镜量、净偏航量、持续低海、持续顶码头以及长窗 4.5s 锚帧静态画面。
enum class CoastalStuckReason : std::uint8_t {
    None = 0,
    YawOscillation = 1,    // 累计大幅来回摆头但净转角极小（顶崖 L 角典型特征）
    SpinInPlace = 2,       // 单向连续打转超过 400° 未脱出
    SustainedLowOcean = 3, // 持续 >11s 画面几乎无真海面且非宽浅滩（护城河/码头底窄浪沫死角）
    PierBlocked = 4,       // 前方持续被木码头/斜坡引桥挡住 >=5s（顶入引桥桥墩死角）
    VisualAnchorStall = 5, // 连续 2 个 4.5s 窗口相对锚帧几乎无场景位移（免疫浪花/雪花）
    NoForwardFlow = 6,     // 持续推摇杆且水平转镜拉扯(>=65°)但纵向地面前行流近零 >=8s（专治慢摆顶礁）
};

struct CoastalProgressWatchdogConfig {
    double window_s = 12.0;
    double yaw_osc_cum_deg = 240.0;
    double yaw_osc_max_net_deg = 80.0;
    double spin_net_deg = 400.0;
    double low_ocean_threshold = 0.020;
    double wide_shoal_exempt_tidal = 0.25;
    double low_ocean_max_s = 11.0;
    double pier_block_threshold = 0.06;
    double pier_block_max_s = 5.0;
    double visual_anchor_interval_s = 4.5;
    double visual_anchor_max_mad = 6.5;
    double visual_anchor_max_shift = 2.2;
    int visual_anchor_confirm_windows = 2;
    double no_forward_flow_min_shift_y = 0.35;
    double no_forward_flow_min_cum_yaw_deg = 65.0;
    double no_forward_flow_max_s = 8.0;
};

struct CoastalProgressWatchdog {
    double window_start_s = -1e9;
    double cum_abs_yaw_deg = 0.0;
    double net_yaw_deg = 0.0;
    double low_ocean_elapsed_s = 0.0;
    double pier_blocked_elapsed_s = 0.0;
    double no_forward_flow_elapsed_s = 0.0;
    double anchor_set_s = -1e9;
    int static_anchor_windows = 0;

    void reset(double now_s) noexcept {
        window_start_s = now_s;
        cum_abs_yaw_deg = 0.0;
        net_yaw_deg = 0.0;
        low_ocean_elapsed_s = 0.0;
        pier_blocked_elapsed_s = 0.0;
        no_forward_flow_elapsed_s = 0.0;
        anchor_set_s = now_s;
        static_anchor_windows = 0;
    }

    CoastalStuckReason update(double now_s,
                              double dt_s,
                              double applied_yaw_deg,
                              double ocean_ratio,
                              double tidal_ratio,
                              double pier_ahead_ratio,
                              bool on_tidal_flat,
                              bool harvesting_or_sweeping,
                              double anchor_mad = 99.0,
                              double anchor_shift = 99.0,
                              bool* out_refresh_anchor = nullptr,
                              const CoastalProgressWatchdogConfig& cfg = {},
                              bool suppress_low_ocean = false,
                              double step_abs_shift_y = 99.0) noexcept;
};

} // namespace petit::explore
